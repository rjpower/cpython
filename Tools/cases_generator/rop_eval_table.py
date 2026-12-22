"""The C tables that the reference evaluator (rop_eval.py) reads from the build.

One product, written from the checked `Program`:

- `write_eval_table`: the build's numbers (constants, enum members, static
  objects, the offset and size of each declared layout member) and one
  wrapper per row that has a C body, all with one ABI:
  `int wrapper(const uint64_t *in, uint64_t *out)`.  The wrapper decodes
  `in` by the row's parameter types, calls the C function and encodes the
  result by the row's convention: it returns the position of the case among
  the row's cases (0 for a row with one result) and writes the case's
  payload, one word each, to `out`.
"""

import re
from dataclasses import dataclass, replace
from pathlib import Path
from typing import TextIO

from generators_common import write_header
from rop_catalog import (CONVENTIONS, BuiltinType, CReturn, CSource, CTest, Handle, RowKind,
                         SchemaCtor, Scalar)
from rop_cgen import TOKENS, Unsupported, c_type, c_signature, scoped_call, value_span
from rop_check import Program, enum_c_name
from rop_model import (ArrayKind, Build, Cases, Extern, HandleType, InlineKind, Param,
                       ScalarType, SchemaType, Type, WrapType)

ROOT = Path(__file__).resolve().parents[2]

# The numbers the evaluator's models name
CONSTANTS = (
    "Py_PTR_LIMIT", "Py_INDEX_BASE", "Py_DOUBLE_OFFSET", "Py_INT_SHIFT", "Py_INT_BASE",
    "Py_INT_MIN", "Py_INT_MAX", "Py_OWNED_MASK", "Py_TAG_REFCNT", "_PY_EVAL_EVENTS_MASK", "UNREACHABLE_BACKOFF",
    "MANAGED_DICT_OFFSET", "IR_OPERANDS",
)
# Static objects whose addresses the models compare words with
SYMBOLS = (
    "_Py_TrueStruct", "_Py_FalseStruct", "_Py_NoneStruct", "PyLong_Type", "PyFloat_Type",
    "PyBool_Type", "PyList_Type", "PyTuple_Type", "PyDict_Type", "PyModule_Type",
    "PyFunction_Type", "PyUnicode_Type", "PyRangeIter_Type", "PyType_Type",
)
# Members that no layout declares and the models read: (name, C struct, member)
EXTRA_MEMBERS = (("Object.refcnt", "PyObject", "ob_refcnt"),
                 ("RopSpan", "_PyRopSpan", None), ("RopSrcs", "_PyRopSrcs", None),
                 ("FbHeader.counter", "_PyFbHeader", "counter"))
# The C type of a parameter that has none of its own (a name, a site, a span of homes): the
# wrapper passes the address that the evaluator holds
OPAQUE = "void *"
# Where definitions of out-of-line rows are looked for
SOURCE_DIRS = ("Python", "Objects")


class TableError(Exception):
    pass


# Rows whose C symbol is a type-dispatching macro, with the function it picks for the row's operand
MACRO_PICKS = {"_PyRop_RetireFailedCall": "_PyRop_RetireFailedSpan"}
LISTED_PICKS = {"_PyRop_RetireFailedCall": "_PyRop_RetireFailedSrcs"}


def callee(x: Extern) -> str:
    return MACRO_PICKS.get(x.c.symbol, x.c.symbol)


def linkable_symbols() -> set[str]:
    """The functions that the test module can call: those that a header of Include/ (or
    the evaluator's ceval headers) declares PyAPI_FUNC / PYJIT_EXTERN and those it defines
    static inline"""
    decl = re.compile(r"(?:(?:PyAPI_FUNC|PYJIT_EXTERN)\([^)]*\)|static\s+(?:inline|Py_ALWAYS_INLINE))[\w\s*]*?\b(\w+)\s*\(")
    found: set[str] = set()
    for header in (*(ROOT / "Include").rglob("*.h"), *(ROOT / "Python").glob("ceval*.h")):
        text = header.read_text()
        found.update(decl.findall(text))
        # pycore_value.h defines the type checks through a macro of static inline functions
        found.update(f"PyValue_{t}Check" for t in re.findall(r"^VALUE_CHECK_FUNC\((\w+)\)", text, re.M))
    return found


@dataclass(frozen=True)
class Wire:
    "One parameter of the wrapper ABI: its index among the row's params"
    param: Param
    ctype: str


def wired(x: Extern, program: Program) -> list[Wire]:
    """The row's parameters that a call passes, with their C types, in order;
    a token and a ticket have no C value"""
    out = []
    for p in x.params:
        t = p.type
        if isinstance(t, HandleType) and t.handle in TOKENS:
            continue
        if isinstance(t, SchemaType) and t.ctor is SchemaCtor.Ticket:
            continue
        out.append(p)
    ret, ctypes_ = c_signature(x, program.layouts, OPAQUE)
    wires, k = [], 0
    for p in out:
        if value_span(p.type) is not None:
            # The values and their count: the word is the address of the block
            # `{count, values...}` that the evaluator builds
            wires.append(Wire(p, "span"))
            k += 2
        else:
            wires.append(Wire(p, ctypes_[k]))
            k += 1
    return wires


INTEGERS = frozenset(("bool", "int", "unsigned int", "size_t", "ssize_t", "Py_ssize_t", "uint8_t",
                      "uint16_t", "uint32_t", "uint64_t", "int8_t", "int16_t", "int32_t",
                      "int64_t", "uintptr_t", "intptr_t"))


def decode(ctype: str, k: int) -> str:
    if ctype in ("PyValue", "PyValueBorrow"):
        return f"({ctype}){{.bits = in[{k}]}}"
    if ctype == "double":
        return f"rop_double(in[{k}])"
    if ctype.endswith("*"):
        return f"({ctype})(uintptr_t)in[{k}]"
    if ctype not in INTEGERS:
        # A struct by value (a recipe): the word is its address
        return f"*(const {ctype} *)(uintptr_t)in[{k}]"
    return f"({ctype})in[{k}]"


def encode(ctype: str, expr: str) -> str:
    if ctype in ("PyValue", "PyValueBorrow"):
        return f"(uint64_t)({expr}).bits"
    if ctype == "double":
        return f"rop_bits({expr})"
    if ctype.endswith("*"):
        return f"(uint64_t)(uintptr_t)({expr})"
    if ctype not in INTEGERS:
        # A struct by value (a recipe, items): its bytes, which only a
        # payload that the evaluator hands on unread carries
        return f"rop_struct_word(&{expr}, sizeof({expr}))"
    return f"(uint64_t)({expr})"


def test_c(test: CTest, subject: str, value: bool) -> str:
    return {
        CTest.always: "1", CTest.true: subject, CTest.false: f"!{subject}",
        CTest.nonnull: (f"({subject}).bits != 0" if value else f"{subject} != NULL"),
        CTest.null: (f"({subject}).bits == 0" if value else f"{subject} == NULL"),
        CTest.zero: f"{subject} == 0", CTest.nonzero: f"{subject} != 0",
        CTest.negative: f"{subject} < 0", CTest.positive: f"{subject} > 0",
        CTest.nonnegative: f"{subject} >= 0",
    }[test]


# The payload's C type of each case_payload result struct
RESULT_PAYLOAD_C = {"_PyRopCaseDouble": "double", "_PyRopCaseInt": "int64_t"}


def wrapper(x: Extern, program: Program, index: int) -> list[str]:
    """The C wrapper of row x, or raises Unsupported"""
    conv = CONVENTIONS[x.c.convention]
    if conv.transfer:
        raise Unsupported(f"{x.name}: a transfer row")
    ret, params = c_signature(x, program.layouts, OPAQUE)
    wires = wired(x, program)
    args = []
    position = 0
    for k, w in enumerate(wires):
        if w.ctype == "span":
            # The items follow the count, in the type the row takes them in
            args += [f"({params[position]})((uintptr_t)in[{k}] + sizeof(int64_t))",
                     f"*(const Py_ssize_t *)(uintptr_t)in[{k}]"]
            position += 2
        else:
            args.append(decode(w.ctype, k))
            position += 1
    cases = x.result.cases if isinstance(x.result, Cases) else None
    out_ctype = None
    if len(params) > sum(2 if w.ctype == "span" else 1 for w in wires):
        out_ctype = params[-1][:-1].strip()
    lines = [f"static int rop_leaf_{index}(const uint64_t *in, uint64_t *out)", "{"]
    if out_ctype is not None:
        lines.append(f"    {out_ctype} o;")
        lines.append("    memset(&o, 0, sizeof o);")
        args.append("&o")
    if x.kind is RowKind.constant:
        # a `const` row names a C constant expression, not a function
        call = f"(({ret})({x.c.symbol}))"
    else:
        call = scoped_call(x, f"{callee(x)}({', '.join(args)})")
    if conv.returns is CReturn.void:
        lines.append(f"    {call};")
        subject = None
    elif ret == "void":
        # A handle that only tokens a failure (Err): the call runs for its effect
        lines.append(f"    {call};")
        lines.append("    int r = 0;")
        ret = "int"
        subject = "r"
    else:
        lines.append(f"    {ret} r = {call};")
        subject = "r"
    value_ret = conv.returns in (CReturn.value, CReturn.borrow)
    status = conv.returns is CReturn.status_value

    def source(s: CSource) -> str:
        if s is CSource.result:
            return encode(ret, "r")
        if s is CSource.value:
            return "(uint64_t)r.value.bits"
        if s is CSource.nonzero:
            return "(uint64_t)(r != 0)"
        if s is CSource.out:
            return encode(out_ctype, "o")
        return "0"
    if conv.returns is CReturn.case_payload:
        payload = RESULT_PAYLOAD_C[ret]
        lines.append("    out[0] = " + encode(payload, "r.payload") + ";")
        lines.append("    return (int)r.index;")
        lines.append("}")
        return lines
    if conv.indexed:
        if out_ctype is not None:
            lines.append("    out[0] = " + encode(out_ctype, "o") + ";")
        lines.append("    return (int)r;")
        lines.append("}")
        return lines
    if subject is not None and status:
        subject = "r.status"
    for i, o in enumerate(conv.outcomes):
        name = o.case or (cases[i].name if cases is not None else "result")
        position = 0 if cases is None else [c.name for c in cases].index(name)
        cond = "1" if subject is None else test_c(o.test, subject, value_ret)
        lines.append(f"    if ({cond}) {{")
        for j, s in enumerate(o.payload):
            lines.append(f"        out[{j}] = {source(s)};")
        lines.append(f"        return {position};")
        lines.append("    }")
    lines.append("    return -1;")
    lines.append("}")
    return lines


def layout_members(program: Program) -> list[tuple[str, str, str | None]]:
    "(`Layout.field`, C struct, C member path) of each declared layout member, and (`Layout`, C struct, None) of each layout"
    out = []
    for lay in program.layouts.by_name.values():
        for f in lay.fields:
            out.append((f"{lay.name}.{f.name}", lay.ctype, f.member))
    # A layout's own size, keyed by its name, from offset 0
    return [*out, *((lay.name, lay.ctype, None) for lay in program.layouts.by_name.values()),
            *EXTRA_MEMBERS]


def wrapper_rows(program: Program) -> tuple[list[Extern], list[list[str]], list[tuple[str, str]]]:
    """The externs that get a wrapper, the wrappers' C lines in order, and
    (name, reason) of each row that has none"""
    entries: list[Extern] = []
    bodies: list[list[str]] = []
    skipped: list[tuple[str, str]] = []
    linkable = linkable_symbols()
    for x in program.externs.values():
        # A free-threaded row runs in no GIL build, which the evaluator's
        # tests run in
        if x.c is None or x.c.symbol in ("",) or x.build is Build.free_threaded:
            continue
        if x.kind is not RowKind.constant and callee(x) not in linkable:
            skipped.append((x.name, f"{callee(x)} is neither declared PyAPI_FUNC nor defined "
                            "static inline in a header"))
            continue
        try:
            body = wrapper(x, program, len(entries))
        except (Unsupported, KeyError) as e:
            skipped.append((x.name, str(e)))
            continue
        bodies.append(body)
        entries.append(x)
        if x.c.symbol in MACRO_PICKS:
            # The macro's other function, for the listed operands (a `_PyRopSrcs`)
            other = replace(x, name=x.name + ".srcs", c=replace(x.c, symbol=LISTED_PICKS[x.c.symbol]))
            bodies.append(wrapper(other, program, len(entries)))
            entries.append(other)
    return entries, bodies, skipped


def write_eval_table(out: TextIO, program: Program, sources: list[str]) -> None:
    write_header(__file__, sources, out)
    out.write("\ntypedef struct { const char *name; int64_t value; } _RopNumber;\n"
              "typedef struct { const char *name; int64_t offset; int64_t size; } _RopMember;\n"
              "typedef int (*_RopLeafFn)(const uint64_t *in, uint64_t *out);\n"
              "typedef struct { const char *row; _RopLeafFn fn; int nin; } _RopLeaf;\n\n")
    out.write("static const _RopNumber rop_constants[] = {\n")
    for k in CONSTANTS:
        out.write(f'    {{"{k}", (int64_t)({k})}},\n')
    out.write("};\n\nstatic const _RopNumber rop_enum_members[] = {\n")
    for e in program.enums.values():
        for m in e.members:
            out.write(f'    {{"{e.name}.{m}", (int64_t){enum_c_name(e.name, m)}}},\n')
    out.write("};\n\nstatic const _RopNumber rop_symbols[] = {\n")
    for s in dict.fromkeys((*SYMBOLS, *(b.value for b in BuiltinType))):
        out.write(f'    {{"{s}", (int64_t)(uintptr_t)&{s}}},\n')
    out.write("};\n\nstatic const _RopMember rop_members[] = {\n")
    inline_arrays = {
        f"{lay.name}.{f.name}"
        for lay in program.layouts.by_name.values()
        for f in lay.fields
        if isinstance(f.kind, InlineKind) and isinstance(f.kind.of, ArrayKind)
    }
    for path, ctype, member in layout_members(program):
        if member is None:
            out.write(f'    {{"{path}", 0, (int64_t)sizeof({ctype})}},\n')
            continue
        sz_expr = (f"(({ctype} *)0)->{member}[0]" if path in inline_arrays
                   else f"(({ctype} *)0)->{member}")
        out.write(f'    {{"{path}", (int64_t)offsetof({ctype}, {member}), '
                  f'(int64_t)sizeof({sz_expr})}},\n')
    out.write("};\n\n")
    entries, bodies, skipped = wrapper_rows(program)
    for body in bodies:
        out.write("\n".join(body) + "\n\n")
    out.write("static const _RopLeaf rop_leaves[] = {\n")
    for i, x in enumerate(entries):
        out.write(f'    {{"{x.name}", rop_leaf_{i}, {len(wired(x, program))}}},\n')
    out.write("};\n")
    if skipped:
        out.write("\n/* Rows with no wrapper:\n" + "\n".join(f" * {n}: {why}" for n, why in skipped)
                  + "\n */\n")
