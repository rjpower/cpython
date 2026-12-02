"""The tracing JIT's op table, written from the checked `Program`.

A trace holds body ops and `trace` ops (pyjit/design/jit.md 4.3).  This
module states which: the built-in body ops of the language, every
`extern` row of the `.rop` sources, and the `trace`
dialect, a closed catalog here.  It writes three products:

- `write_header`: `Include/internal/pycore_trace_ops.h`, the op ids
  (`_PyTRACE_OP_<dialect>_<Name>`) and the
  field ids (`_PyTRACE_FIELD_<Layout>_<field>`).
- `write_views`: `Include/internal/pycore_trace_views.h`, which
  pycore_trace_ir.h includes after the IR's types: for each op a view (a
  struct of its named operands and its named immediate, read from an
  instruction, with an assert-build check of the op) and a builder (the
  instruction and operands of a named emission).  Every op names its
  operands: a row's by its signature, the others in `BUILTIN_OPS` and
  `TRACE_OPS`; `check_names` refuses a missing or repeated name.
- `write_table`: `Python/generated_trace_ops.c.h`, which Python/trace_ir.c
  includes: a descriptor per op (operand and result representations, the
  cases' payload representations, effects, lowering, and what the optimizer
  reads of the contract: the fields it writes, the operands it spends,
  whether its result is a new object), its facts (what it requires of its
  operands, what each case ensures of its payload or its operands, and what
  a `test` row's true result establishes), the facts' implications, a
  descriptor per
  field (offset, width, signedness, shape), and the out-of-line copy of
  each row, MACHINE rows included (the backend calls the others; the log
  compiler folds and evaluates through all of them): a C function of the
  row's C parameters that makes the row's C call and returns `{case,
  payload}` (`_PyTraceRet`).  Each op that is called has the copy's C
  signature (`_PyTraceCSig`, `copy_csig`), printed from the parameter list
  that the copy's C text is printed from, through one table of C types
  (`C_SCALARS`, `BY_VALUE`); the backend's classifier
  (Python/trace_abi.c) places its arguments and results by it.

`MACHINE` declares the ops that the backend lowers to machine code
(Python/trace_x64.c has a case for exactly those); every other row with a C
body is called out of line.  A row whose copy cannot be written (a transfer
row, a value span, a parameter with no C type) has no lowering, and the
product lists it.

How a copy passes what is more than a word:

- A struct (a `Recipe<S>`, its layout's C struct) passes by pointer to a
  slot that the trace owns (`trace.Slot`, bytes of the trace's machine
  frame, zeroed where it is defined).  A struct operand is `const T *` in
  the copy, which passes `*a` to the row's C function; the op's `structs`
  has its bit, and `struct_size` is sizeof(T), the slot the log compiler
  fills from a recipe the word made (fb.MakeRecipe).  A struct payload is
  written to the op's out slot, its last operand (`out_slot`, `out_size`
  bytes): the copy passes the slot as the C function's out parameter, the
  case's payload is the slot's address, and the op writes the layout's
  fields.  fb.Load of a recipe that is a slot loads the field from it.
- A span of owners (`Span<O>`, C `_PyRopItems`) is its items: the payload
  is the items' address when the span holds nothing; a span that holds its
  container (a count of it, or a staged copy) is one more case after the
  declared ones, whose payload is the owner of the hold.
- A case's second payload word is written to the op's out slot (8 bytes),
  the first is in rdx; the log compiler loads the second from the slot
  after the call (`out_size` 8, no struct).  Only a followed case reads
  it: a case not followed whose second word is an owner leaves the trace
  through a path the compiler refuses.

The log compiler's fold and evaluation mode never call a copy through a
function-pointer cast.  Each row with a copy has an evaluation adapter,
`_PyTraceRet _PyTraceEval_N(const uint64_t *args)`, which the op table names
(`_PyTraceOpInfo.eval`) and which converts operand k, a word `args[k]`, to the
copy's parameter k and calls the copy with its real signature
(adapter_lines).  Its operand k has the rep of the table's `args[k]`:

- an integer: a cast of the word to the parameter's C type;
- a pointer: the word as an address, cast to the parameter's pointer type;
- a double: the word's bits as a double (`_PyTrace_BitsDouble`);
- a PyValue or PyValueBorrow: the word as `bits`;
- a struct: the word is the address of its slot, passed as the copy's
  `const T *`;
- the out slot, the last operand: the word is the slot's address, passed as
  the copy's `T *out_slot`;
- a span is a result only: its adapter returns what the copy returns.
"""

import enum
from dataclasses import dataclass
from typing import TextIO

from generators_common import write_header as write_generated_header
from rop_catalog import (CONVENTIONS, BuiltinType, CReturn, CSource, Effect, Handle, RowKind,
                         Scalar, SchemaCtor, Wrap)
from rop_cgen import TOKENS, Unsupported, c_type, c_signature, value_span
from rop_check import FRAME_ALLOCATE, Program, allocator_name, is_args
from rop_eval_table import INTEGERS, test_c
from rop_model import (RESULT_CASE, Build, ArrayKind, Cases, Extern, FactUse, GuardedKind, HandleType,
                       InlineKind, Layout, LayoutField, LayoutRef, LayoutType, PtrKind, ScalarType,
                       SchemaType, Type, WordKind, WrapType)
import rop_layouts
from rop_facts import (COMPACT_ASCII, EXACT_ANY_DICT, EXACT_ANY_SET, HAS_ITERNEXT_VALUE,
                       ITER_BY_INDEX, ITER_SELF, INT_OUTSIDE_INLINE, IS_EXACT, IS_INLINE_FLOAT, IS_INLINE_INT,
                       IS_INLINE_NUMBER, IS_OBJECT, IS_TAGGED_INDEX, NOT_NAN, PRESENT,
                       UNCOUNTED, FactT, implied)


class Rep(enum.Enum):
    """The machine form of a value (_PyTraceRep): a word, a pointer, an
    integer, a Bool, a Scaled51, a Size and a double.  ANY: a built-in op
    that takes whatever its operands are."""
    NONE = 0
    WORD = 1
    PTR = 2
    I64 = 3
    BOOL = 4
    SCALED = 5
    SIZE = 6
    F64 = 7
    ANY = 8


class Lowering(enum.Enum):
    NONE = 0        # not lowered: a trace that holds it does not compile
    MACHINE = 1     # machine code (Python/trace_x64.c)
    CALL = 2        # the row's out-of-line copy, called in the SysV convention


EFFECT_BITS = {e: 1 << i for i, e in enumerate(Effect)}


@dataclass(frozen=True)
class TraceOp:
    """One op of the `trace` dialect or a built-in body op.  names: its
    operands' names, one per operand (a field op's index operand, which
    follows the object, has no entry: it is named `index`).  imm: the
    name of its immediate.  test_only: an op of the frameless kernel form
    that only tests compile."""
    name: str
    args: tuple[Rep, ...]
    names: tuple[str, ...]
    result: Rep
    effects: frozenset[Effect] = frozenset()
    test_only: bool = False
    imm: str | None = None


A = Rep.ANY
# The built-in body ops that a trace may hold (rop_check.PRIMITIVES,
# rop_layouts); the others (frame.Use, own.Take, ...) lower away (jit.md 4.3).
# obj.AddressAt is the address n bytes into an object, which the fold of
# obj.InlineValues leaves (jit.md 4.4).
BUILTIN_OPS = (
    # A field op's operands are the object, the value it stores, and an
    # index after the object for an element of an array field that has no
    # constant index; its immediate is the constant index, or -1 for the
    # member itself (an inline field's address, an array's pointer)
    TraceOp(rop_layouts.LOAD_FIELD, (Rep.PTR,), ("obj",), A, frozenset({Effect.reads}), imm="at"),
    TraceOp(rop_layouts.STORE_FIELD, (Rep.PTR, A), ("obj", "value"), A,
            frozenset({Effect.writes}), imm="at"),
    TraceOp(rop_layouts.INIT_FIELD, (Rep.PTR, A), ("obj", "value"), Rep.NONE,
            frozenset({Effect.writes}), imm="at"),
    TraceOp("obj.AddressAt", (Rep.PTR, A), ("obj", "offset"), Rep.PTR),
    TraceOp("own.Dup", (Rep.WORD,), ("value",), Rep.WORD),
    TraceOp("own.Close", (Rep.WORD,), ("value",), Rep.NONE, frozenset({Effect.releases})),
    # A frame of n slots on the thread's arena (rop_check.FRAME_ALLOCATE),
    # whose room a dominating frame.Space proved: no failure
    TraceOp(FRAME_ALLOCATE, (Rep.PTR, Rep.I64), ("thread", "nslots"), Rep.PTR,
            frozenset({Effect.writes})),
    *(TraceOp(name, (A, A), ("a", "b"), A) for name in rop_layouts.ARITH),
    *(TraceOp(name, (A, A), ("a", "b"), Rep.BOOL) for name in sorted(rop_layouts.COMPARES)),
)

# The ops of the field kind: their instruction names a field (`field`) and
# may take an index operand
FIELD_OPS = frozenset((rop_layouts.LOAD_FIELD, rop_layouts.STORE_FIELD, rop_layouts.INIT_FIELD))

# The trace dialect (jit.md 4.3): constants and the entry's values, loop
# structure, guards and exits.  Arg, Result and Return make the frameless
# kernel form that tests compile (a frame trace refuses them).
TRACE_OPS = (
    TraceOp("trace.Const", (), (), A, imm="value"),
    TraceOp("trace.Thread", (), (), Rep.PTR),
    TraceOp("trace.Frame", (), (), Rep.PTR),
    TraceOp("trace.Guard", (Rep.BOOL,), ("cond",), Rep.NONE),
    TraceOp("trace.Loop", (), (), Rep.NONE),
    TraceOp("trace.Phi", (A, A), ("entry", "back"), A, imm="not_nan"),
    TraceOp("trace.PollGuard", (), (), Rep.NONE, frozenset({Effect.polls})),
    TraceOp("trace.Exit", (), (), Rep.NONE),
    # window (_PyTraceFlushKind): 0 stores every frame's dirty homes, 1 only
    # those of a FRAME row's call window, 2 only the innermost frame's,
    # before its retirement
    TraceOp("trace.Flush", (), (), Rep.NONE, frozenset({Effect.writes}), imm="window"),
    TraceOp("trace.CStackOk", (), (), Rep.BOOL),
    TraceOp("trace.Link", (), (), Rep.NONE),
    # size bytes of the trace's machine frame, zeroed here: a struct that a
    # row's copy reads or writes (the module docstring)
    TraceOp("trace.Slot", (), (), Rep.PTR, imm="size"),
    TraceOp("trace.Arg", (), (), A, test_only=True, imm="index"),
    TraceOp("trace.Result", (A,), ("value",), Rep.NONE, test_only=True, imm="index"),
    TraceOp("trace.Return", (), (), Rep.NONE, test_only=True),
    # The test externs (Python/trace_abi.c): calls of more than six integer
    # arguments, a double among them, and structs by value, which
    # test_trace_abi compiles kernels against
    TraceOp("trace.TestArgs7", (Rep.I64,) * 7, tuple(f"a{k}" for k in range(7)), Rep.I64,
            test_only=True),
    TraceOp("trace.TestArgs8", (Rep.I64,) * 8, tuple(f"a{k}" for k in range(8)), Rep.I64,
            test_only=True),
    TraceOp("trace.TestMixed", (Rep.I64, Rep.F64, *(Rep.I64,) * 6),
            ("a0", "x", *(f"a{k}" for k in range(1, 7))), Rep.F64, test_only=True),
    TraceOp("trace.TestStructs", (Rep.PTR, Rep.PTR, *(Rep.I64,) * 6),
            ("pair", "quad", *(f"a{k}" for k in range(6))), Rep.I64, test_only=True),
)

# What the trace ops' contracts say beyond their effects: trace.Flush
# stores the dirty homes (jit.md 6.5); own.Close takes its operand's owner
TRACE_WRITES = {"trace.Flush": ("Frame.slots",),
                FRAME_ALLOCATE: ("Thread.datastack_top", "Thread.datastack_limit")}
TRACE_SPENDS = {"own.Close": 1}
PURE_BUILTINS = frozenset((*rop_layouts.ARITH, *rop_layouts.COMPARES, "obj.AddressAt"))

# The ops lowered to machine code (jit.md 6.10)
MACHINE = frozenset((
    "trace.Const", "trace.Thread", "trace.Frame", "trace.Guard", "trace.Loop", "trace.Phi",
    "trace.PollGuard", "trace.Exit", "trace.Link", "trace.Flush", "trace.CStackOk", "trace.Arg",
    "trace.Slot",
    "trace.Result", "trace.Return", rop_layouts.LOAD_FIELD, rop_layouts.STORE_FIELD,
    rop_layouts.INIT_FIELD, "obj.AddressAt",
    "own.Dup", "own.Close", *rop_layouts.ARITH, *rop_layouts.COMPARES,
    "arith.AddChecked", "arith.AddDoubles", "arith.SameBool",
    "val.BothInlineInt", "val.BothInlineFloat", "val.IsObject", "val.IsTaggedIndex",
    "val.Present", "val.OwnerPresent", "val.Same", "val.AsObject",
    "val.IntScaled", "val.FromIntScaled", "val.IntIndex", "val.AsDouble", "val.FloatWord",
    "val.DoubleWord",
    "val.UntagIndex", "val.TagIndex", "val.None",
    # Python's numeric fast paths (lib/arith.rop)
    "arith.SubChecked", "arith.MulChecked", "arith.NegChecked", "arith.IntToDouble",
    "arith.SubDoubles", "arith.MulDoubles", "arith.DivDoubles", "arith.NegDouble",
    "arith.EqDoubles", "arith.LtDoubles", "arith.LeDoubles", "arith.DoubleNonzero",
    "val.FloatOperands", "arith.FoldFromEnd", "val.CursorIsVacant", "arith.FloorDivChecked",
    "arith.ModScaled", "arith.LshiftChecked", "arith.RshiftScaled",
    # The truth tests and the bool a test makes (truth.rop, lib/val.rop)
    "val.ExactBool", "val.BoolIsTrue", "val.ExactNone", "val.NotNone", "val.TruthObject",
))


def type_rep(t: Type, ctype: str | None) -> Rep:
    """The machine form of a value of logical type t whose C type is ctype"""
    if isinstance(t, WrapType):
        return type_rep(t.arg, ctype)
    if isinstance(t, ScalarType):
        if t.scalar is Scalar.Scaled51:
            return Rep.SCALED
        if t.scalar is Scalar.Size:
            return Rep.SIZE
        if t.scalar is Scalar.F64:
            return Rep.F64
        if t.scalar is Scalar.Bool:
            return Rep.BOOL
        return Rep.I64
    if ctype in ("PyValue", "PyValueBorrow"):
        return Rep.WORD
    if ctype is None:
        raise Unsupported(f"no C type for {t}")
    if ctype.endswith("*"):
        return Rep.PTR
    if ctype == "double":
        return Rep.F64
    if ctype == "bool":
        return Rep.BOOL
    if ctype in INTEGERS:
        return Rep.I64
    raise Unsupported(f"a struct operand ({ctype})")


def op_id(name: str) -> str:
    return "_PyTRACE_OP_" + name.replace(".", "_")


def field_id(layout: str, field: str) -> str:
    return f"_PyTRACE_FIELD_{layout}_{field}"


@dataclass(frozen=True)
class BuiltinCopy:
    """The out-of-line copy of a built-in body op that the backend calls:
    its C function, the C types of its operands and of its result"""
    name: str
    symbol: str
    ctypes: tuple[str, ...]
    ret: str


# The built-in ops lowered to a call of their copy: the interpreter's
# statement of the op (rop_cgen.call_expr), with the same C function; and
# the test externs
I64 = "int64_t"
BUILTIN_COPIES = {
    FRAME_ALLOCATE: BuiltinCopy(FRAME_ALLOCATE, "_PyThreadState_PushFrameUnchecked",
                                ("PyThreadState *", "int64_t"), "_PyInterpreterFrame *"),
    "trace.TestArgs7": BuiltinCopy("trace.TestArgs7", "_PyTraceTest_Args7", (I64,) * 7, I64),
    "trace.TestArgs8": BuiltinCopy("trace.TestArgs8", "_PyTraceTest_Args8", (I64,) * 8, I64),
    "trace.TestMixed": BuiltinCopy("trace.TestMixed", "_PyTraceTest_Mixed",
                                   (I64, "double", *(I64,) * 6), "double"),
    "trace.TestStructs": BuiltinCopy("trace.TestStructs", "_PyTraceTest_Structs",
                                     ("_PyTraceTestPair", "_PyTraceTestQuad", *(I64,) * 6), I64),
}


# The structs a copy takes by value: their C members, each a word, in order
BY_VALUE = {
    "_PyTraceTestPair": (("i", "int64_t"), ("x", "double")),
    "_PyTraceTestQuad": (("w[0]", "int64_t"), ("w[1]", "int64_t"), ("w[2]", "int64_t"),
                         ("w[3]", "int64_t")),
}

# The C types of scalars in call signatures: (kind, width, signed); a
# PyValue is a struct of one word
C_SCALARS = {
    **{t: ("INT", 8, True) for t in ("int64_t", "Py_ssize_t", "intptr_t", "ssize_t")},
    **{t: ("INT", 8, False) for t in ("uint64_t", "size_t", "uintptr_t", "PyValue",
                                      "PyValueBorrow")},
    **{t: ("INT", 4, True) for t in ("int", "int32_t")},
    **{t: ("INT", 4, False) for t in ("uint32_t", "unsigned int")},
    "int16_t": ("INT", 2, True), "uint16_t": ("INT", 2, False),
    "int8_t": ("INT", 1, True), "uint8_t": ("INT", 1, False), "bool": ("INT", 1, False),
    "double": ("F64", 8, True),
}


def c_scalar(ctype: str) -> str:
    """A C type's _PyTraceCScalar, as C"""
    if ctype.endswith("*"):
        return "_PyTRACE_CS_PTR"
    if ctype in BY_VALUE:
        members = BY_VALUE[ctype]
        f64 = sum(1 << k for k, (_, t) in enumerate(members) if t == "double")
        return f"_PyTRACE_CS_AGG(sizeof({ctype}), {f64:#x})"
    if ctype not in C_SCALARS:
        raise Unsupported(f"no C call class for {ctype}")
    kind, width, signed = C_SCALARS[ctype]
    if kind == "F64":
        return "_PyTRACE_CS_F64"
    return f"_PyTRACE_CS_INT({width}, {int(signed)})"


# _PyTRACE_MAX_C_ARGS
MAX_C_ARGS = 8


def csig_text(params: list[str], results: list[str]) -> str:
    """The _PyTraceCSig of a C function, as C: its parameters' types and
    its result's (none for void; a struct's words)"""
    if len(params) > MAX_C_ARGS:
        raise Unsupported(f"{len(params)} C arguments, over {MAX_C_ARGS}")
    res = ", ".join(c_scalar(t) for t in results) or "{0}"
    args = ", ".join(c_scalar(t) for t in params) or "{0}"
    return f"{{{len(params)}, {len(results)}, {{{res}}}, {{{args}}}}}"


# What every copy returns: _PyTraceRet {int64_t index; uint64_t payload;}
COPY_RESULT = ["int64_t", "uint64_t"]


def by_value_checks() -> list[str]:
    """Static asserts that each by-value struct is its members, a word
    each, in order: the classifier reads its words' classes from them"""
    lines = []
    for ctype, members in BY_VALUE.items():
        lines.append(f"static_assert(sizeof({ctype}) == {8 * len(members)}, "
                     f"\"{ctype}: not {len(members)} words\");")
        for k, (m, t) in enumerate(members):
            lines.append(f"static_assert(offsetof({ctype}, {m}) == {8 * k} && "
                         f"sizeof((({ctype} *)0)->{m}) == 8, \"{ctype}.{m}: not word {k}\");")
    return lines


def builtin_copy_lines(copy: BuiltinCopy, index: int) -> list[str]:
    """The C of a built-in op's out-of-line copy: case 0, the result"""
    params = [f"{c} a{k}" for k, c in enumerate(copy.ctypes)]
    args = [f"a{k}" for k in range(len(copy.ctypes))]
    return ["Py_NO_INLINE static _PyTraceRet",
            f"_PyTraceRow_{index}({', '.join(params)})", "{",
            f"    {copy.ret} r = {copy.symbol}({', '.join(args)});",
            f"    return (_PyTraceRet){{0, {payload_c(copy.ret, 'r')}}};", "}"]


def adapter_operand(ctype: str, k: int, is_struct: bool) -> str:
    """The C of the copy's parameter k, from the word args[k]"""
    word = f"args[{k}]"
    if is_struct:
        return f"(const {ctype} *)(uintptr_t){word}"
    if ctype in BY_VALUE:
        return f"*(const {ctype} *)(uintptr_t){word}"
    if ctype in ("PyValue", "PyValueBorrow"):
        return f"({ctype}){{{word}}}"
    if ctype == "double":
        return f"_PyTrace_BitsDouble({word})"
    if ctype.endswith("*"):
        return f"({ctype})(uintptr_t){word}"
    return f"({ctype}){word}"


def adapter_lines(copy: RowCopy | BuiltinCopy, index: int) -> list[str]:
    """The C of the evaluation adapter of copy `index` (the module docstring)"""
    if isinstance(copy, BuiltinCopy):
        operands = [adapter_operand(c, k, False) for k, c in enumerate(copy.ctypes)]
    else:
        operands = [adapter_operand(c, k, bool(copy.structs & (1 << k)))
                    for k, c in enumerate(copy.ctypes)]
        if copy.slot is not None:
            operands.append(f"({copy.slot} *)(uintptr_t)args[{len(copy.ctypes)}]")
    body = ", ".join(operands)
    return ["static _PyTraceRet", f"_PyTraceEval_{index}(const uint64_t *args)", "{",
            f"    return _PyTraceRow_{index}({body});", "}"]


@dataclass(frozen=True)
class RowCopy:
    """A row's out-of-line copy: its operand reps and C types, the payload
    rep of each case (NONE for a case without a payload word), and the cases
    whose payload is an owner (bit i: case i).  structs: bit i, operand i is
    a struct by pointer (the module docstring); slot: the C type that the
    copy writes to its out slot, its last operand, or None; second: the
    case whose second payload word the slot holds, or -1; held: the case
    that is a span holding its container, or -1."""
    x: Extern
    args: tuple[Rep, ...]
    ctypes: tuple[str, ...]
    cases: tuple[Rep, ...]
    owned: int
    structs: int = 0
    slot: str | None = None
    second: int = -1
    held: int = -1


def wired_params(x: Extern):
    """The row's parameters that a C call passes (a token and a ticket have
    no C value)"""
    for p in x.params:
        t = p.type
        if isinstance(t, HandleType) and t.handle in TOKENS:
            continue
        if isinstance(t, SchemaType) and t.ctor is SchemaCtor.Ticket:
            continue
        yield p


def payload_words(payload: tuple[CSource, ...]) -> list[CSource]:
    return [s for s in payload if s not in (CSource.exception, CSource.token)]


def is_owner(t: Type) -> bool:
    return isinstance(t, HandleType) and t.handle is Handle.O


def struct_layout(t: Type, program: Program) -> Layout | None:
    """The layout of a value that a copy passes by pointer to a slot: a
    Recipe<S>'s"""
    if isinstance(t, SchemaType) and t.ctor is SchemaCtor.Recipe:
        return program.layouts.of_schema_type(t)
    return None


def case_words(case) -> list:
    """A case's parameters that are payload words (a token, a ticket and a
    pending exception are none)"""
    return [p for p in case.params
            if not (isinstance(p.type, HandleType) and p.type.handle in TOKENS)
            and not (isinstance(p.type, SchemaType) and p.type.ctor is SchemaCtor.Ticket)]


def held_case(copy: RowCopy) -> tuple[int, int]:
    """The case of a span that holds its container and the span's case it
    stands for, or (0, 0)"""
    if copy.held >= 0:
        return len(copy.cases) - 1, copy.held
    if not isinstance(copy.x.result, Cases) and copy.x.result.type == SPAN_O:
        return 1, 0
    return 0, 0


def outcome_of(conv, result: Cases, i: int):
    """The convention's outcome of case i: the one that names it, else the
    one at its position"""
    name = result.cases[i].name
    return next((o for o in conv.outcomes if o.case == name), conv.outcomes[i])


def row_copy(x: Extern, program: Program) -> RowCopy:
    """The descriptor of row x's copy, or raises Unsupported"""
    if x.c is None:
        raise Unsupported("no C body")
    conv = CONVENTIONS[x.c.convention]
    if conv.transfer:
        raise Unsupported("a transfer row")
    if any(value_span(p.type) is not None for p in x.params):
        raise Unsupported("a value span: the compiler does not gather one yet")
    ret, ctypes = c_signature(x, program.layouts)
    params = list(wired_params(x))
    args: list[Rep] = []
    structs = 0
    slot: list[str] = []
    for i, (p, c) in enumerate(zip(params, ctypes)):
        if struct_layout(p.type, program) is not None:
            structs |= 1 << i
            slot.append(c)
            args.append(Rep.PTR)
        else:
            args.append(type_rep(p.type, c))
    out: list[str] = []

    def payload_rep(t: Type) -> Rep:
        lay = struct_layout(t, program)
        if lay is not None:
            out.append(lay.ctype)
            return Rep.PTR
        return type_rep(t, c_type(t, program.layouts))

    cases: list[Rep] = []
    owned = 0
    second = held = -1
    if isinstance(x.result, Cases):
        for i, case in enumerate(x.result.cases):
            words = case_words(case) if not conv.indexed else case.params
            if not conv.indexed and len(payload_words(outcome_of(conv, x.result, i).payload)) \
                    != len(words):
                raise Unsupported(f"case {case.name}: its payload words are not its outcome's")
            if len(words) > 2 or (len(words) == 2 and (conv.indexed or second >= 0)):
                raise Unsupported("two payload words")
            if words and is_owner(words[0].type):
                owned |= 1 << i
            if not words:
                cases.append(Rep.NONE)
            elif words[0].type == SPAN_O:
                cases.append(Rep.PTR)
                held = i
            else:
                cases.append(payload_rep(words[0].type))
            if len(words) == 2:
                if struct_layout(words[1].type, program) is not None:
                    raise Unsupported("a struct as a second payload word")
                type_rep(words[1].type, c_type(words[1].type, program.layouts))
                second = i
                out.append("uint64_t")
        if held >= 0:
            # The span that holds its container
            owned |= 1 << len(cases)
            cases.append(Rep.WORD)
    elif conv.returns is CReturn.void:
        cases.append(Rep.NONE)
    elif x.result.type == SPAN_O:
        # A span of owners (_PyRopItems): its items, borrowed from the
        # container, when it holds nothing; a span that holds its container
        # (a count of it, or a staged copy) is a second case with the hold
        cases += [Rep.PTR, Rep.WORD]
        owned = 0b10
    else:
        rt = x.result.type
        owned = int(is_owner(rt))
        # A Unit, or an Err token of a row called for its effect, is no value
        cases.append(Rep.NONE if (isinstance(rt, ScalarType) and rt.scalar is Scalar.Unit)
                     or ret == "void"
                     else type_rep(rt, ret))
    if len(set(out)) > 1 or len(set(slot + [o for o in out if o != "uint64_t"])) > 1:
        raise Unsupported("structs of two types, or a struct and a second payload word")
    return RowCopy(x, tuple(args), tuple(ctypes[:len(params)]), tuple(cases), owned,
                   structs, out[0] if out else None, second, held)


def copy_params(copy: RowCopy) -> list[str]:
    """The C types of a row copy's parameters, one per operand: a struct
    by pointer, then the out slot"""
    params = [f"const {c} *" if copy.structs & (1 << k) else c
              for k, c in enumerate(copy.ctypes)]
    if copy.slot is not None:
        params.append(f"{copy.slot} *")
    return params


def copy_csig(copy: RowCopy | BuiltinCopy) -> str:
    """The _PyTraceCSig of a copy, which is what the backend calls"""
    params = list(copy.ctypes) if isinstance(copy, BuiltinCopy) else copy_params(copy)
    return csig_text(params, COPY_RESULT)


def payload_c(ctype: str, expr: str) -> str:
    """A payload word from a C value"""
    if ctype in ("PyValue", "PyValueBorrow"):
        return f"(uint64_t)({expr}).bits"
    if ctype == "double":
        return f"_PyTrace_DoubleBits({expr})"
    if ctype.endswith("*"):
        return f"(uint64_t)(uintptr_t)({expr})"
    if ctype not in INTEGERS:
        raise Unsupported(f"a struct payload ({ctype})")
    return f"(uint64_t)({expr})"


def copy_lines(copy: RowCopy, program: Program, index: int) -> list[str]:
    """The C of a row's out-of-line copy"""
    x = copy.x
    conv = CONVENTIONS[x.c.convention]
    ret, all_params = c_signature(x, program.layouts)
    ctypes = copy_params(copy)
    params, args = [], []
    for k, c in enumerate(copy.ctypes):
        if copy.structs & (1 << k):
            params.append(f"{ctypes[k]}a{k}")
            args.append(f"*a{k}")
        else:
            params.append(f"{c} a{k}")
            # A pointer passes as void *: the model's types do not say which
            # pointers the C functions take as const
            args.append(f"(void *)a{k}" if c.endswith("*") else f"a{k}")
    if copy.slot is not None:
        params.append(f"{ctypes[-1]}out_slot")
    cases = x.result.cases if isinstance(x.result, Cases) else None
    out_ctype = None
    if len(all_params) > len(copy.ctypes):
        out_ctype = all_params[-1][:-1].strip()
    lines = ["Py_NO_INLINE static _PyTraceRet",
             f"_PyTraceRow_{index}({', '.join(params) or 'void'})", "{"]
    # The out parameter: the slot for a struct or a second payload word,
    # else a local
    out = "o"
    if out_ctype is not None and copy.slot is not None and copy.second < 0:
        out = "(*out_slot)"
        args.append("out_slot")
    elif out_ctype is not None:
        lines.append(f"    {out_ctype} o;")
        args.append("&o")
    if x.kind is RowKind.constant:
        call = f"(({ret})({x.c.symbol}))"
    else:
        call = f"{x.c.symbol}({', '.join(args)})"
    if conv.returns is CReturn.void or ret == "void":
        lines += [f"    {call};", "    return (_PyTraceRet){0, 0};", "}"]
        return lines
    lines.append(f"    {ret} r = {call};")
    if not isinstance(x.result, Cases) and x.result.type == SPAN_O:
        lines += ["    if (r.hold == NULL) {",
                  "        return (_PyTraceRet){0, (uint64_t)(uintptr_t)r.items};",
                  "    }",
                  "    return (_PyTraceRet){1, (uint64_t)PyValue_FromObjectSteal(r.hold).bits};",
                  "}"]
        return lines

    def word(ctype: str, expr: str) -> str:
        if out == "(*out_slot)" and expr == out:
            return "(uint64_t)(uintptr_t)out_slot"
        return payload_c(ctype, expr)

    if conv.indexed:
        payload = word(out_ctype, out) if out_ctype is not None else "0"
        lines += [f"    return (_PyTraceRet){{(int64_t)r, {payload}}};", "}"]
        return lines
    value_ret = conv.returns in (CReturn.value, CReturn.borrow)
    subject = "r.status" if conv.returns is CReturn.status_value else "r"

    def source(s: CSource) -> str:
        if s is CSource.result:
            return payload_c(ret, "r")
        if s is CSource.value:
            return "(uint64_t)r.value.bits"
        if s is CSource.nonzero:
            return "(uint64_t)(r != 0)"
        if s is CSource.out:
            return word(out_ctype, out)
        raise AssertionError(s)

    for i, o in enumerate(conv.outcomes):
        name = o.case or (cases[i].name if cases is not None else "result")
        position = 0 if cases is None else [c.name for c in cases].index(name)
        cond = test_c(o.test, subject, value_ret)
        words = payload_words(o.payload)
        lines.append(f"    if ({cond}) {{")
        if position == copy.held:
            # A span that holds its container is the case after the declared ones
            lines += ["        if (o.hold != NULL) {",
                      f"            return (_PyTraceRet){{{len(cases)}, "
                      "(uint64_t)PyValue_FromObjectSteal(o.hold).bits};",
                      "        }",
                      f"        return (_PyTraceRet){{{position}, "
                      "(uint64_t)(uintptr_t)o.items};"]
        else:
            if len(words) == 2:
                lines.append(f"        *out_slot = {source(words[1])};")
            payload = source(words[0]) if words else "0"
            lines.append(f"        return (_PyTraceRet){{{position}, {payload}}};")
        lines.append("    }")
    lines += ["    Py_UNREACHABLE();", "}"]
    return lines


# A row's span of owners (Span<O>, C _PyRopItems)
SPAN_O = WrapType(Wrap.Span, HandleType(Handle.O))

# The writes of every field: a bare `writes`, or `runs_python`
ALL_FIELDS = None


class Reentry(enum.Enum):
    """What a call may do to a trace's state, from its declared effects
    (_PyTraceReentry; pyjit/design/externs-and-call-backend.md 5.2), in
    increasing order: the log compiler materializes by it alone."""
    NONE = 0        # pure, reads, writes, allocates, raises, releases(nodrain)
    FRAME = 1       # reads the call's operands through the frame (an Args)
    DRAINS = 2      # a release whose finalizers are queued: a queue test after
    PYTHON = 3      # runs Python, polls or switches frames


def reentry_class(effects: frozenset[Effect], frame_args: bool, nodrain: bool) -> Reentry:
    """The highest class that a row's declarations give it.  A frame
    reader that also releases would need both materializations; no row
    declares one."""
    if effects & {Effect.runs_python, Effect.polls, Effect.switches_frame}:
        return Reentry.PYTHON
    drains = Effect.releases in effects and not nodrain
    if frame_args and drains:
        raise ValueError("a row that reads the frame and releases")
    if drains:
        return Reentry.DRAINS
    if frame_args:
        return Reentry.FRAME
    return Reentry.NONE


@dataclass(frozen=True)
class Entry:
    """One op of the table"""
    name: str
    args: tuple[Rep, ...]
    names: tuple[str, ...]      # one per operand (a field op's index operand has none)
    imm: str | None             # the name of its immediate, if it has one
    cases: tuple[Rep, ...]      # one: the result; more: the payload of each case
    effects: frozenset[Effect]
    lowering: Lowering
    test_only: bool = False
    copy: int | None = None     # the index of its out-of-line copy
    csig: str = "{0}"           # its copy's _PyTraceCSig, as C (copy_csig)
    owned: int = 0              # bit i: case i's payload is an owner
    # The fields it writes, by their index in `fields`, or ALL_FIELDS.  A
    # field op writes its instruction's field, which the table leaves out.
    writes: frozenset[int] | None = frozenset()
    spends: int = 0             # bit i: it takes the owner of operand i
    fresh: bool = False         # case 0's payload is a new object (obj.Allocate)
    tests: tuple = ()           # its declared test facts (test_facts)
    tests_decide: bool = False  # the facts decide it: `test(...) decides`
    # Its `sufficient(...)` sets (sufficient_facts): (the set's index, the
    # operand's index, the facts of that operand)
    sufficient: tuple[tuple[int, int, frozenset[Fact]], ...] = ()
    # `decides` after its last set: the row is true exactly when one holds
    sufficient_decides: bool = False
    # Its declared `inverse(...)` (row_inverses): (the producer's op, the
    # case it follows or None, the op the fold applies or None)
    inverses: tuple[tuple[str, int | None, str | None], ...] = ()
    requires: tuple = ()        # its required facts of operands (row_requires)
    # Its required facts of the values in homes it takes by address
    # (row_requires), which pass 7 proves of what the slot holds
    home_requires: tuple = ()
    # Its required facts that no value's facts state: relational, heap and
    # context facts, each carried by a witness, the check that establishes
    # it (fact texts, in declaration order: the template's witnesses)
    witnessed: tuple[str, ...] = ()
    ensures: tuple = ()         # its result and case facts (row_ensures)
    # Its ensured facts that no value's facts state: what a case's guard
    # establishes, which a witness may name (fact texts)
    provides: tuple[str, ...] = ()
    # No effects and no feedback, and `pure`: equal
    # operands give an equal result (jit.md 3.7), so it folds and CSEs
    pure: bool = False
    # It takes a call's Args: it reads the homes the call names through the
    # frame, which a trace flushes before it (jit.md 6.5)
    frame_args: bool = False
    # Its declared result is a NewFrame: a frame it pushes, which a
    # snapshot may name as a callee frame
    new_frame: bool = False
    # The wired operand, counting from 1, of declared type DeadFrame that it
    # does not borrow: the frame it retires, closing every owner in its
    # slots; 0 if none
    dead_frame: int = 0
    # It releases with no drain (`releases(nodrain)`): the finalizers its
    # closes queue wait for a later drain point
    nodrain: bool = False
    # The wired operand, counting from 1, whose object its writes are of: a
    # row that declares `inits` of every field it writes, on the frame it is
    # passed new (NewFrame); 0: its writes may reach any object
    writes_through: int = 0
    # An allocator row: the init field ("Layout.field") that it sets from
    # its size operand, its layout's `alloc(SYM sets(f))`
    sets: str | None = None
    # Bit i: operand i is a struct by pointer, of C type `struct`; out: the
    # C type of its out slot, its last operand (the module docstring)
    structs: int = 0
    struct: str | None = None
    out: str | None = None
    # The case that is a span holding its container, and the case it stands
    # for (0, 0: none)
    held: tuple[int, int] = (0, 0)
    # What a call of it may do to the trace's state: from the effects above
    reentry: Reentry | None = None

    def __post_init__(self) -> None:
        if self.reentry is None:
            object.__setattr__(self, "reentry",
                               reentry_class(self.effects, self.frame_args, self.nodrain))


def field_index(program: Program) -> dict[str, int]:
    """Each field's index ("Layout.field") in the field table"""
    return {f"{lay.name}.{f.name}": i for i, (lay, f) in enumerate(fields(program))}


def written_fields(effects, index: dict[str, int]) -> frozenset[int] | None:
    """The fields that `writes(...)` effects name, as `L.f` or `L.*`;
    ALL_FIELDS for `writes(*)`, a bare `writes` or `runs_python`.  A
    release writes Thread.eval_breaker: a deallocation may queue a
    finalizer, which sets the queue's pending bit, so a queue test after it
    (frame.FinalizersPending) reads the field again"""
    out: set[int] = set()
    for e in effects:
        if e.effect is Effect.runs_python or (e.effect is Effect.writes and not e.fields):
            return ALL_FIELDS
        if e.effect is Effect.releases:
            out.add(index["Thread.eval_breaker"])
        if e.effect is not Effect.writes:
            continue
        for name in e.fields:
            if name == "*":
                return ALL_FIELDS
            lay, _, field = name.partition(".")
            if field == "*":
                out |= {i for n, i in index.items() if n.partition(".")[0] == lay}
            else:
                out.add(index[name])
    return frozenset(out)


def row_new_frame(x: Extern) -> bool:
    """Whether the row's result is a frame it pushed (NewFrame), or its
    first case's one payload is the frame it bound a call's operands (Args)
    into (push_plan's entered(c)); a generator's frame is not new"""
    if isinstance(x.result, Cases):
        params = x.result.cases[0].params
        return (len(params) == 1 and params[0].type == HandleType(Handle.NewFrame)
                and any(is_args(p.type) for p in wired_params(x)))
    return x.result.type == HandleType(Handle.NewFrame)


def row_writes_through(x: Extern, writes, index: dict[str, int]) -> int:
    """The wired operand, counting from 1, that the row's writes are of: its
    one NewFrame parameter, when its declared `inits` cover every field it
    writes (they are fields of that new frame, jit.md 3.9); else 0"""
    if not x.contract.inits or writes is ALL_FIELDS or not writes:
        return 0
    if not writes <= {index[name] for name in x.contract.inits}:
        return 0
    frames = [k for k, p in enumerate(wired_params(x))
              if p.type == HandleType(Handle.NewFrame)]
    return frames[0] + 1 if len(frames) == 1 else 0


def row_dead_frame(x: Extern) -> int:
    """The wired operand, counting from 1, of declared type DeadFrame that
    `borrows` does not list (the frame the row retires), or 0; a row
    retires one frame at most"""
    dead = [i + 1 for i, p in enumerate(wired_params(x))
            if p.type == HandleType(Handle.DeadFrame) and p.name not in x.contract.borrows]
    if len(dead) > 1:
        raise ValueError(f"{x.name}: retires {len(dead)} frames")
    return dead[0] if dead else 0


def row_spends(x: Extern) -> int:
    """The wired operands whose owner the row takes: an `O` parameter that
    `borrows` does not list"""
    out = 0
    for i, p in enumerate(wired_params(x)):
        if is_owner(p.type) and p.name not in x.contract.borrows:
            out |= 1 << i
    return out


class Fact(enum.IntEnum):
    """The facts of a value that a trace states (_PyTRACE_FACT_*): facts of
    the value itself, never of memory, so none is killed once it holds.
    IMMORTAL is no declared fact: a word that owns no count and is no
    number, what an exact type in rop_facts.UNCOUNTED implies, and NULL.
    COUNTED is none either: an object word whose tag bits are clear, so
    that it owns a count where it is an owner, which a constant's bits and
    the word of a new object (case 0 of an allocator) prove; own.Dup and
    own.Close of it are a bare increment and decrement.
    The versioned facts (versioned_facts: a fact of the type at its
    version, which declares `reads(...)`) are the exception: a log records
    them, and no trace carries them (trace_facts.c establish)."""
    INLINE_INT = 1
    INLINE_FLOAT = 2
    INLINE_NUMBER = 3
    OBJECT = 4
    TAGGED_INDEX = 5
    PRESENT = 6
    EXACT = 7
    INT_OUTSIDE = 8
    NOT_NAN = 9
    IMMORTAL = 10
    COMPACT_ASCII = 11
    EXACT_ANY_SET = 12
    EXACT_ANY_DICT = 13
    ITER_SELF = 14
    ITER_BY_INDEX = 15
    HAS_ITERNEXT_VALUE = 16
    COUNTED = 17


FACTS = {IS_INLINE_INT: Fact.INLINE_INT, IS_INLINE_FLOAT: Fact.INLINE_FLOAT,
         IS_INLINE_NUMBER: Fact.INLINE_NUMBER, IS_OBJECT: Fact.OBJECT,
         IS_TAGGED_INDEX: Fact.TAGGED_INDEX, PRESENT: Fact.PRESENT, IS_EXACT: Fact.EXACT,
         INT_OUTSIDE_INLINE: Fact.INT_OUTSIDE, NOT_NAN: Fact.NOT_NAN,
         COMPACT_ASCII: Fact.COMPACT_ASCII, EXACT_ANY_SET: Fact.EXACT_ANY_SET,
         EXACT_ANY_DICT: Fact.EXACT_ANY_DICT, ITER_SELF: Fact.ITER_SELF,
         ITER_BY_INDEX: Fact.ITER_BY_INDEX, HAS_ITERNEXT_VALUE: Fact.HAS_ITERNEXT_VALUE}
NAMES = {f: n for n, f in FACTS.items()}

# The subject of a case's fact that is the case's payload
RESULT = 0xFF


def fact_text(f: FactUse) -> str:
    return f"{f.fact}({', '.join(f.subjects)}{', ' + f.type_arg.name if f.type_arg else ''})"


def type_symbol(f: FactUse) -> str | None:
    return f.type_arg.value if f.type_arg is not None else None


HOME_TYPES = (HandleType(Handle.Src), HandleType(Handle.Local))


class ContractError(ValueError):
    """A row's declared fact that neither the trace's facts nor a witness
    carries: the generator refuses it"""


def row_requires(x: Extern) -> tuple[tuple, tuple, tuple[str, ...]]:
    """Row x's `requires(...)`, each fact in one of three forms: a fact of a
    value of one operand, (fact, the operand's index among the copy's
    operands, the exact type's C symbol or None); the same of a home the
    row takes by address, which pass 7 proves of the value the slot holds;
    or a witnessed fact (its text): one the trace's facts cannot state, a
    relation, a fact of the heap or of the context, which the template
    carries as a dependence on the check that establishes it.  A fact that
    fits none is refused (ContractError)."""
    params = list(wired_params(x))
    wired = [p.name for p in params]
    # A row that reads the frame takes a callable's home by its address
    # (rop_templates' Arg.HOME): a fact of the value is not one of an operand
    frame_args = any(is_args(p.type) for p in params)
    by_address = {p.name for p in params if frame_args and p.type in HOME_TYPES}
    out, homes, witnessed = [], [], []
    for f in x.contract.requires:
        if f.fact in FACTS and len(f.subjects) == 1 and f.subjects[0] in wired:
            entry = (FACTS[f.fact], wired.index(f.subjects[0]), type_symbol(f))
            (homes if f.subjects[0] in by_address else out).append(entry)
        elif f.fact in FACTS:
            raise ContractError(f"{x.name}: requires {fact_text(f)}, a fact of a value that "
                                "is not one of its operands")
        else:
            witnessed.append(fact_text(f))
    return tuple(out), tuple(homes), tuple(witnessed)


def case_names(x: Extern) -> list[str]:
    """The row's cases by their position in the table (rop_trace_ops.copy_lines)"""
    if isinstance(x.result, Cases):
        return [c.name for c in x.result.cases]
    return [RESULT_CASE]


def row_ensures(x: Extern) -> tuple[tuple, tuple[str, ...]]:
    """Row x's `ensures(...)` as (case, fact, subject, the exact type's C
    symbol or None): the subject RESULT is the case's payload, which the
    fact holds of whenever the row gives it; an operand's index is a fact
    the case's guard establishes of the operand.  With the texts of those
    the trace's facts cannot state: the case is their witness (a relation,
    a heap or context fact).  A fact of a value that is neither the
    payload nor an operand is refused (ContractError)."""
    wired = [p.name for p in wired_params(x)]
    names = case_names(x)
    payload = {RESULT_CASE: RESULT_CASE}
    if isinstance(x.result, Cases):
        payload = {c.name: c.params[0].name for c in x.result.cases if len(c.params) == 1}
    out, unchecked = [], []
    for ef in x.contract.ensures:
        f = ef.fact
        subject = None
        if len(f.subjects) == 1 and ef.edge in names:
            if payload.get(ef.edge) == f.subjects[0]:
                subject = RESULT
            elif f.subjects[0] in wired:
                subject = wired.index(f.subjects[0])
        if f.fact not in FACTS:
            unchecked.append(f"{ef.edge}.{fact_text(f)}")
            continue
        if subject is None:
            raise ContractError(f"{x.name}: ensures {ef.edge}.{fact_text(f)}, a fact of a "
                                "value that is neither the case's payload nor an operand")
        out.append((names.index(ef.edge), FACTS[f.fact], subject, type_symbol(f)))
    return tuple(out), tuple(unchecked)


def fact_implies(program: Program, fact: Fact) -> tuple[frozenset[Fact], BuiltinType | None]:
    """The facts a fact of a value implies (lib/facts.rop), itself
    included, and the exact type it implies; for EXACT, those of every
    exact type (exact_implies adds the type's own).  A fact that implies
    one in UNCOUNTED implies IMMORTAL unless it is an inline number's."""
    if fact is Fact.IMMORTAL:
        return frozenset({Fact.IMMORTAL}), None
    if fact is Fact.COUNTED:
        return frozenset({Fact.COUNTED, Fact.OBJECT, Fact.PRESENT}), None
    if fact is Fact.EXACT:
        return frozenset({Fact.EXACT, Fact.PRESENT}), None
    out, exact = {fact}, None
    for g in implied(program.layouts.facts, FactT(NAMES[fact], None, ("v",))):
        if g.subjects != ("v",) or g.fact not in FACTS:
            continue
        if g.fact == IS_EXACT:
            out.add(Fact.EXACT)
            exact = g.type_arg
        else:
            out.add(FACTS[g.fact])
    return frozenset(out), exact


def versioned_deciders(program: Program) -> dict[Fact, str]:
    """For each versioned fact (one with no body that declares `reads(...)`:
    a fact of an object's type at its version), the row whose one deciding
    test is it, by op name: what the recorder runs to log it"""
    out = {}
    for f in Fact:
        decls = program.layouts.facts.get(NAMES.get(f, ""), ())
        if not any(d.reads for d in decls):
            continue
        rows = [x.name for x in program.externs.values()
                if x.test_decides and len(x.test) == 1 and x.test[0].fact == NAMES[f]]
        if len(rows) != 1:
            raise ContractError(f"versioned fact {NAMES[f]} is decided by {len(rows)} rows; "
                                "the log needs exactly one")
        out[f] = rows[0]
    return out


def exact_implies(program: Program, t: BuiltinType) -> frozenset[Fact]:
    """What obj.IsExact(v, t) implies (lib/facts.rop: an object unless t is
    inline), and IMMORTAL for a type in rop_facts.UNCOUNTED"""
    out = {Fact.EXACT}
    for g in implied(program.layouts.facts, FactT(IS_EXACT, t, ("v",))):
        if g.subjects == ("v",) and g.fact in FACTS and g.fact != IS_EXACT:
            out.add(FACTS[g.fact])
    if (IS_EXACT, t) in UNCOUNTED:
        out.add(Fact.IMMORTAL)
    return frozenset(out)


def uncounted_facts() -> frozenset[Fact]:
    """The facts of a value that owns no count: rop_facts.UNCOUNTED's
    untyped facts, IMMORTAL for its exact types, and a tagged index, a word
    with no object"""
    return frozenset({FACTS[f] for f, t in UNCOUNTED if t is None}
                     | {Fact.IMMORTAL, Fact.TAGGED_INDEX})


def test_facts(x: Extern) -> tuple[tuple[Fact, int, str | None], ...]:
    """The facts of row x's declared `test(...)`, each (fact, the operand's
    index among the copy's operands, the exact type's C symbol or None);
    empty unless a log decides every one"""
    if not x.test:
        return ()
    wired = [p.name for p in wired_params(x)]
    facts = []
    for f in x.test:
        if f.fact not in FACTS or len(f.subjects) != 1 or f.subjects[0] not in wired:
            return ()
        ty = f.type_arg.value if f.type_arg is not None else None
        facts.append((FACTS[f.fact], wired.index(f.subjects[0]), ty))
    return tuple(facts)


def sufficient_facts(x: Extern) -> tuple[tuple[int, int, frozenset[Fact]], ...]:
    """Row x's `sufficient(...)` sets, each (its index, an operand's index
    among the copy's operands, the facts of that operand); a set with a
    fact the trace's facts cannot state, or of a type, is left out"""
    wired = [p.name for p in wired_params(x)]
    out = []
    for k, facts in enumerate(x.sufficient):
        of: dict[int, set[Fact]] = {}
        if any(f.fact not in FACTS or len(f.subjects) != 1 or f.subjects[0] not in wired
               or f.type_arg is not None for f in facts):
            continue
        for f in facts:
            of.setdefault(wired.index(f.subjects[0]), set()).add(FACTS[f.fact])
        out += [(k, i, frozenset(fs)) for i, fs in sorted(of.items())]
    return tuple(out)


def row_inverses(x: Extern, program: Program) -> tuple[tuple[str, int | None, str | None], ...]:
    """Row x's `inverse(...)` as (the producer's op, the index of the case
    it follows or None, the op that x(P(v)) is of v or None: v itself)"""
    out = []
    for inv in x.inverses:
        of = program.externs[inv.of]
        ncase = case_names(of).index(inv.case) if inv.case is not None else None
        via = program.externs[inv.via].name if inv.via is not None else None
        out.append((of.name, ncase, via))
    return tuple(out)


def inverses_text(inverses) -> str:
    if not inverses:
        return "{{0}}"
    return "{" + ", ".join(
        f"{{{op_id(of)}, {0xFF if ncase is None else ncase:#x}, "
        f"{op_id(via) if via is not None else '_PyTRACE_OP_COUNT'}}}"
        for of, ncase, via in inverses) + "}"


def table(program: Program) -> tuple[list[Entry], list[RowCopy | BuiltinCopy], list[str]]:
    """The ops, the out-of-line copies, and the rows that have no lowering"""
    entries: list[Entry] = []
    copies: list[RowCopy | BuiltinCopy] = []
    refused: list[str] = []
    index = field_index(program)
    allocators = {allocator_name(lay.name): lay for lay in program.layouts.by_name.values()
                  if lay.alloc is not None}
    for op in (*BUILTIN_OPS, *TRACE_OPS):
        lowering = Lowering.MACHINE if op.name in MACHINE else Lowering.NONE
        copy = None
        csig = "{0}"
        if op.name in BUILTIN_COPIES:
            lowering = Lowering.CALL
            copy = len(copies)
            copies.append(BUILTIN_COPIES[op.name])
            csig = copy_csig(BUILTIN_COPIES[op.name])
        writes = ALL_FIELDS if Effect.runs_python in op.effects else frozenset(
            index[f] for f in TRACE_WRITES.get(op.name, ()))
        entries.append(Entry(op.name, op.args, op.names, op.imm, (op.result,), op.effects,
                             lowering, op.test_only, copy=copy, csig=csig, writes=writes,
                             spends=TRACE_SPENDS.get(op.name, 0),
                             pure=op.name in PURE_BUILTINS,
                             new_frame=op.name == FRAME_ALLOCATE))
    for x in program.externs.values():
        # The free-threaded build compiles tracing out
        if x.kind is RowKind.constant or x.build is Build.free_threaded:
            continue
        name = x.name
        effects = x.contract.effect_set
        contract = dict(writes=written_fields(x.contract.effects, index))
        try:
            copy = row_copy(x, program)
            csig = copy_csig(copy)
        except (Unsupported, KeyError) as e:
            refused.append(f"{name}: {e}")
            entries.append(Entry(name, (), (), None, (Rep.NONE,), effects, Lowering.NONE,
                                 **contract))
            continue
        requires, home_requires, witnessed = row_requires(x)
        ensures, provides = row_ensures(x)
        contract.update(spends=row_spends(x), fresh=x.name in allocators, tests=test_facts(x),
                        tests_decide=x.test_decides, sufficient=sufficient_facts(x),
                        sufficient_decides=x.sufficient_decides,
                        inverses=row_inverses(x, program),
                        requires=requires, home_requires=home_requires,
                        witnessed=witnessed, ensures=ensures, provides=provides,
                        sets=allocator_set(program, allocators.get(x.name)),
                        pure=not effects and not x.contract.feedback
                        and x.pure,
                        frame_args=any(is_args(p.type) for p in wired_params(x)),
                        new_frame=row_new_frame(x),
                        dead_frame=row_dead_frame(x),
                        writes_through=row_writes_through(x, contract["writes"], index),
                        nodrain=any(d.effect is Effect.releases and d.nodrain
                                    for d in x.contract.effects))
        # A row lowered to machine code keeps its copy: the log compiler
        # folds constant operands and evaluates templates through it
        lowering = Lowering.MACHINE if name in MACHINE else Lowering.CALL
        names = tuple(p.name for p in wired_params(x))
        args = copy.args
        struct = next((c for k, c in enumerate(copy.ctypes) if copy.structs & (1 << k)), None)
        if copy.slot is not None:
            # The out slot: the copy writes its struct's fields there
            args, names = args + (Rep.PTR,), names + ("out_slot",)
            if copy.slot != "uint64_t":
                struct = copy.slot
                lay = next(lay for lay in program.layouts.by_name.values()
                           if lay.ctype == copy.slot)
                if contract["writes"] is not ALL_FIELDS:
                    contract["writes"] = contract["writes"] | {
                        i for n, i in index.items() if n.partition(".")[0] == lay.name}
        entries.append(Entry(name, args, names, "ncase" if len(copy.cases) > 1 else None,
                             copy.cases, effects, lowering, copy=len(copies), csig=csig,
                             owned=copy.owned,
                             structs=copy.structs, struct=struct, out=copy.slot,
                             held=held_case(copy), **contract))
        copies.append(copy)
    check_names(entries)
    return entries, copies, refused


@dataclass(frozen=True)
class ContractTest:
    """A row whose declared contract a test checks by running the row
    (test_trace_contracts): an extern or primitive with `test(...) decides`, or
    one that `ensures` facts.  tests: (fact, operand, type) whose
    conjunction its true result implies, and when decides, is implied by;
    ensures: (case, fact, subject, type), subject an operand or RESULT.
    sufficient: its `sufficient(...)` sets, each a tuple of (fact, operand,
    type), each of which implies true; sufficient_decides, true implies one.
    maybe: bit i, operand i is a Maybe word, which may be NULL (any other
    word holds a value).  excluded: why the test cannot run it on borrowed
    operands, or None."""
    name: str
    args: tuple[Rep, ...]
    maybe: int
    cases: tuple[Rep, ...]
    owned: int
    tests: tuple
    decides: bool
    requires: tuple
    ensures: tuple
    excluded: str | None
    sufficient: tuple = ()
    sufficient_decides: bool = False


def contract_tests(program: Program) -> list[ContractTest]:
    """The test table of the declarations the trace compiler trusts"""
    entries = {e.name: e for e in table(program)[0]}
    rows = []
    for x in program.externs.values():
        if x.kind is RowKind.constant:
            continue
        e = entries.get(x.name)
        if e is None or e.copy is None or not ((e.tests and e.tests_decide) or e.sufficient or e.ensures):
            continue
        excluded = None
        if e.spends:
            excluded = "it takes the owner of an operand"
        elif Effect.runs_python in e.effects or Effect.writes in e.effects:
            excluded = "it writes or runs Python"
        elif e.structs or e.out:
            excluded = "it passes a struct by pointer"
        elif e.fresh or e.sets:
            excluded = "its payload is an object its caller initializes"
        elif e.witnessed or e.home_requires:
            excluded = "it requires a fact no operand word states"
        maybe = sum(1 << i for i, p in enumerate(wired_params(x))
                    if isinstance(p.type, WrapType) and p.type.wrap is Wrap.Maybe)
        rows.append(ContractTest(e.name, e.args, maybe, e.cases, e.owned, e.tests, e.tests_decide,
                                 e.requires, e.ensures, excluded, contract_sets(e),
                                 e.sufficient_decides))
    return rows


def contract_sets(e: Entry) -> tuple:
    """Entry e's sufficient(...) sets as tuples of (fact, operand, None)"""
    sets: dict[int, list] = {}
    for k, i, facts in e.sufficient:
        sets.setdefault(k, []).extend((f, i, None) for f in sorted(facts))
    return tuple(tuple(v) for _, v in sorted(sets.items()))


class OpNamesError(Exception):
    """An op of the table whose operand names are missing or repeated"""


C_KEYWORDS = frozenset((
    "auto", "break", "case", "char", "const", "continue", "default", "do", "double", "else",
    "enum", "extern", "float", "for", "goto", "if", "inline", "int", "long", "register",
    "restrict", "return", "short", "signed", "sizeof", "static", "struct", "switch", "typedef",
    "union", "unsigned", "void", "volatile", "while", "bool"))


def check_names(entries: list[Entry]) -> None:
    """Every operand of every op has a name; a name is a C identifier; no
    name is used twice in an op, its immediate and a field op's index and
    field included"""
    for e in entries:
        if len(e.names) != len(e.args):
            raise OpNamesError(f"{e.name}: {len(e.args)} operands, {len(e.names)} names")
        extra = ["index", "field"] if e.name in FIELD_OPS else []
        every = [*e.names, *extra, *([e.imm] if e.imm else [])]
        for name in every:
            if not name.isidentifier() or name in C_KEYWORDS:
                raise OpNamesError(f"{e.name}: {name!r} is no name a view can hold")
            if every.count(name) > 1:
                raise OpNamesError(f"{e.name}: the name {name!r} is used twice")


def allocator_set(program: Program, lay: Layout | None) -> str | None:
    """The init field ("Layout.field") that layout lay's allocator sets from
    its size operand (rop_layouts.allocator_sets), or None"""
    if lay is None:
        return None
    sets = sorted(rop_layouts.allocator_sets(program.layouts, lay.name))
    if len(sets) > 1:
        raise Unsupported(f"layout {lay.name}: the op table names one field an allocator sets")
    return sets[0] if sets else None


def check(program: Program) -> list[str]:
    """Every op that MACHINE names is in the table"""
    names = {e.name for e in table(program)[0]}
    return sorted(f"{n}: MACHINE names an op that no row or catalog defines"
                  for n in MACHINE - names)


# Fields

class FieldShape(enum.Enum):
    """How a field is reached (_PyTraceFieldShape)"""
    SCALAR = 0      # a scalar, a word or a pointer in the struct
    INLINE = 1      # Inline<...>: its address, or element i of an inline array
    POINTED = 2     # Ptr<Array<K>>: element i of the array the member points to


def field_shape(kind) -> FieldShape:
    if isinstance(kind, InlineKind):
        return FieldShape.INLINE
    if isinstance(kind, PtrKind) and isinstance(kind.to, ArrayKind):
        return FieldShape.POINTED
    return FieldShape.SCALAR


def element_of(kind):
    """The element kind of an array field, else the field's own"""
    if isinstance(kind, InlineKind):
        return kind.of.element if isinstance(kind.of, ArrayKind) else None
    if isinstance(kind, PtrKind) and isinstance(kind.to, ArrayKind):
        return kind.to.element
    return kind


def owns_elements(kind) -> bool:
    """Whether the field's elements are owners (V, or Own<Ptr<L>>, whose
    store of an owner word is _PyValue_ObjectOwnerSteal): a store takes
    the stored value's owner and gives back the one it replaces"""
    element = element_of(kind)
    if isinstance(element, PtrKind):
        return element.own and isinstance(element.to, LayoutRef)
    return isinstance(element, WordKind) and element.owned


def kind_rep(kind) -> Rep:
    """The rep a load of an element of this kind yields"""
    if kind is None:
        return Rep.PTR
    if isinstance(kind, (WordKind, GuardedKind)):
        return Rep.WORD
    if isinstance(kind, ScalarType):
        return type_rep(kind, None) if kind.scalar is not Scalar.Unit else Rep.NONE
    return Rep.PTR


SIGNED = frozenset((Scalar.I8, Scalar.I32, Scalar.I64, Scalar.I51, Scalar.Scaled51))


def fields(program: Program) -> list[tuple[Layout, LayoutField]]:
    return [(lay, f) for lay in program.layouts.by_name.values() for f in lay.fields]


def write_header(out: TextIO, program: Program, sources: list[str]) -> None:
    write_generated_header(__file__, sources, out)
    entries, _, _ = table(program)
    out.write("#ifndef Py_INTERNAL_TRACE_OPS_H\n#define Py_INTERNAL_TRACE_OPS_H\n\n"
              "/* The ops a trace may hold and the fields its field ops name\n"
              " * (Tools/cases_generator/rop_trace_ops.py) */\n\n"
              "typedef enum {\n")
    for e in entries:
        out.write(f"    {op_id(e.name)},\n")
    out.write("    _PyTRACE_OP_COUNT\n} _PyTraceOpId;\n\ntypedef enum {\n")
    for lay, f in fields(program):
        out.write(f"    {field_id(lay.name, f.name)},\n")
    out.write("    _PyTRACE_FIELD_COUNT\n} _PyTraceFieldId;\n\n")
    out.write("/* The facts of a value that a trace states (rop_trace_ops.Fact), and\n"
              " * their bits in a fact set; the subject of a case's fact that is its\n"
              " * payload; the facts of a value that owns no count */\n"
              "enum {\n" + "".join(f"    _PyTRACE_FACT_{f.name} = {int(f)},\n" for f in Fact)
              + f"    _PyTRACE_FACT_COUNT = {max(Fact) + 1},\n"
              + f"    _PyTRACE_FACT_RESULT = {RESULT:#x},\n"
              + "};\n"
              + f"#define _PyTRACE_FACTS_UNCOUNTED ({facts_mask(uncounted_facts())})\n\n")
    out.write("/* The most operands, cases and test facts of any op, and the words of\n"
              " * a field bitset */\n"
              f"#define _PyTRACE_MAX_ARGS {max(len(e.args) for e in entries)}\n"
              f"#define _PyTRACE_MAX_CASES {max(len(e.cases) for e in entries)}\n"
              f"#define _PyTRACE_MAX_TESTS {max(1, *(len(e.tests) for e in entries))}\n"
              f"#define _PyTRACE_MAX_REQUIRES "
              f"{max(1, *(len(e.requires) + len(e.home_requires) for e in entries))}\n"
              f"#define _PyTRACE_MAX_ENSURES {max(1, *(len(e.ensures) for e in entries))}\n"
              f"#define _PyTRACE_MAX_INVERSES {max(1, *(len(e.inverses) for e in entries))}\n"
              f"#define _PyTRACE_MAX_SUFFICIENT {max(1, *(len(e.sufficient) for e in entries))}\n"
              f"#define _PyTRACE_FIELD_WORDS {field_words(program)}\n"
              f"#define _PyTRACE_EXACT_TYPES {len(exact_types(program))}\n\n"
              "#endif  /* !Py_INTERNAL_TRACE_OPS_H */\n")


def view_id(name: str) -> str:
    return "_PyTraceV_" + name.replace(".", "_")


def builder_id(name: str) -> str:
    return "_PyTraceB_" + name.replace(".", "_")


def view_members(e: Entry) -> list[tuple[str, str]]:
    """The members of op e's view (C type, name): its operands, a field
    op's index and field, and its immediate"""
    out = [("_PyTraceRef", n) for n in e.names]
    if e.name in FIELD_OPS:
        out.insert(1, ("_PyTraceRef", "index"))
        out.append(("uint16_t", "field"))
    if e.imm:
        out.append(("int64_t", e.imm))
    return out


def view_lines(e: Entry) -> list[str]:
    """The view of op e: a struct of its named operands and immediate, and
    the functions that read an instruction as it: `from` (an instruction and
    its operands, as an emitter's rule has them), `in` (instruction ins of a
    trace) and `of` (instruction k of a trace)"""
    members = view_members(e)
    v, op = view_id(e.name), op_id(e.name)
    if not members:
        return []
    n = len(e.names)
    is_field = e.name in FIELD_OPS
    lo, hi = (n, n + 1) if is_field else (n, n)
    out = [f"typedef struct {{ {' '.join(f'{t} {m};' for t, m in members)} }} {v};",
           f"static inline {v}", f"{v}_from(const _PyTraceIns *ins, const _PyTraceRef *x)", "{",
           f"    _PyTraceView_Check(ins, {op}, {lo}, {hi});"]
    if is_field:
        out.append(f"    _PyTraceRef index = ins->nargs == {n + 1} ? x[1] : _PyTRACE_NO_REF;")
        init = ["x[0]", "index"]
        if e.name != rop_layouts.LOAD_FIELD:
            init.append("x[ins->nargs - 1]")
        init += ["ins->field", "ins->imm"]
    else:
        init = [f"x[{i}]" for i in range(n)] + (["ins->imm"] if e.imm else [])
    out += [f"    return ({v}){{{', '.join(init)}}};", "}",
            f"static inline {v}", f"{v}_in(const _PyTraceIR *ir, const _PyTraceIns *ins)", "{",
            f"    return {v}_from(ins, &ir->operands[ins->args]);", "}",
            f"static inline {v}", f"{v}_of(const _PyTraceIR *ir, uint32_t k)", "{",
            f"    return {v}_in(ir, &ir->ins[k]);", "}"]
    return out


def builder_lines(e: Entry) -> list[str]:
    """The builder of op e: its named operands, a field op's field, and its
    immediate in; an instruction, with its snapshot and keeper unset, out.
    The caller sets rep, own, snap and keeper in the result's `ins`."""
    b, op = builder_id(e.name), op_id(e.name)
    params = [f"_PyTraceRef {n}" for n in e.names]
    if e.name in FIELD_OPS:
        params.insert(1, "_PyTraceRef index")
        params.append("uint16_t field")
    if e.imm:
        params.append(f"int64_t {e.imm}")
    out = ["static inline _PyTraceNode", f"{b}({', '.join(params) or 'void'})", "{"]
    meta = f".op = {op}, .snap = _PyTRACE_NO_SNAP, .keeper = _PyTRACE_NO_REF"
    if e.imm:
        meta += f", .imm = {e.imm}"
    if e.name in FIELD_OPS:
        stores = e.name != rop_layouts.LOAD_FIELD
        meta += ", .field = field"
        out += [f"    _PyTraceNode n = {{.ins = {{{meta}}}}};",
                "    int i = 0;",
                "    n.args[i++] = obj;",
                "    if (index != _PyTRACE_NO_REF) {",
                "        n.args[i++] = index;",
                "    }"]
        if stores:
            out.append("    n.args[i++] = value;")
        out += ["    n.ins.nargs = (uint8_t)i;", "    return n;", "}"]
        return out
    n = len(e.names)
    out.append(f"    return (_PyTraceNode){{.ins = {{{meta}, .nargs = {n}}}"
               + (f", .args = {{{', '.join(e.names)}}}" if n else "") + "};")
    out.append("}")
    return out


def write_views(out: TextIO, program: Program, sources: list[str]) -> None:
    write_generated_header(__file__, sources, out)
    entries, _, _ = table(program)
    out.write("#ifndef Py_INTERNAL_TRACE_VIEWS_H\n#define Py_INTERNAL_TRACE_VIEWS_H\n\n"
              "/* The views and builders of the trace ops, which pycore_trace_ir.h\n"
              " * includes after the IR's types (rop_trace_ops.write_views).\n"
              " *\n"
              " * _PyTraceV_<op>_of(ir, k), _in(ir, ins) and _from(ins, operands) read an\n"
              " * instruction as that op: its operands and its immediate by name, and\n"
              " * in an assert build a check that the instruction is that op.  An op\n"
              " * with neither has no view.  A field op's `index` is _PyTRACE_NO_REF\n"
              " * when it has no index operand; its immediate `at` is the constant\n"
              " * index, or -1 for the member itself.\n"
              " *\n"
              " * _PyTraceB_<op>(operands, [field,] [immediate]) makes the instruction\n"
              " * and its operands; the caller sets rep, own, snap and keeper. */\n\n"
              "typedef struct {\n    _PyTraceIns ins;\n"
              "    _PyTraceRef args[_PyTRACE_MAX_ARGS + 1];\n} _PyTraceNode;\n\n"
              "static inline void\n"
              "_PyTraceView_Check(const _PyTraceIns *ins, _PyTraceOpId op, int min_nargs,\n"
              "                   int max_nargs)\n{\n"
              "    assert(ins->op == op);\n"
              "    assert(ins->nargs >= min_nargs && ins->nargs <= max_nargs);\n"
              "    (void)ins; (void)op; (void)min_nargs; (void)max_nargs;\n}\n\n")
    for e in entries:
        lines = [*view_lines(e), *builder_lines(e)]
        out.write("\n".join(lines) + "\n\n")
    out.write("#endif  /* !Py_INTERNAL_TRACE_VIEWS_H */\n")


def exact_types(program: Program) -> list[BuiltinType]:
    """The builtin types whose obj.IsExact implies more or less than an
    object: the inline ones and those in rop_facts.UNCOUNTED"""
    return [t for t in BuiltinType
            if exact_implies(program, t) != {Fact.EXACT, Fact.PRESENT, Fact.OBJECT}]


def field_words(program: Program) -> int:
    return (len(fields(program)) + 63) // 64


def writes_text(writes: frozenset[int] | None, nwords: int) -> str:
    """A field bitset, every bit for ALL_FIELDS"""
    words = [0] * nwords
    for i in range(64 * nwords) if writes is ALL_FIELDS else writes:
        words[i // 64] |= 1 << (i % 64)
    return "{" + ", ".join(f"{w:#x}" for w in words) + "}"


def reps_text(reps: tuple[Rep, ...]) -> str:
    return "{" + ", ".join(f"_PyTRACE_REP_{r.name}" for r in reps) + "}" if reps else "{0}"


def facts_mask(facts) -> str:
    return " | ".join(f"(1 << _PyTRACE_FACT_{f.name})" for f in sorted(facts)) or "0"


def requires_text(requires, homes=()) -> str:
    """The required facts of operands, then those of homes by address"""
    rows = [(r, 0) for r in requires] + [(r, 1) for r in homes]
    if not rows:
        return "{{0}}"
    return "{" + ", ".join(
        f"{{_PyTRACE_FACT_{f.name}, {i}, {f'(const void *)&{ty}' if ty else 'NULL'}, {home}}}"
        for (f, i, ty), home in rows) + "}"


def ensures_text(ensures) -> str:
    if not ensures:
        return "{{0}}"
    return "{" + ", ".join(
        f"{{{case}, _PyTRACE_FACT_{f.name}, {subject:#x}, "
        f"{f'(const void *)&{ty}' if ty else 'NULL'}}}"
        for case, f, subject, ty in ensures) + "}"


def tests_text(tests) -> str:
    if not tests:
        return "{{0}}"
    return "{" + ", ".join(
        f"{{_PyTRACE_FACT_{f.name}, {i}, {f'(const void *)&{ty}' if ty else 'NULL'}}}"
        for f, i, ty in tests) + "}"


def sufficient_text(sufficient) -> str:
    if not sufficient:
        return "{{0}}"
    return "{" + ", ".join(f"{{{k}, {i}, {facts_mask(fs)}}}" for k, i, fs in sufficient) + "}"


def effects_text(effects: frozenset[Effect]) -> str:
    bits = [f"_PyTRACE_EFFECT_{e.name}" for e in Effect if e in effects]
    return " | ".join(bits) if bits else "0"


def size_text(ctype: str | None) -> str:
    return f"sizeof({ctype})" if ctype is not None else "0"


def sets_text(sets: str | None) -> str:
    if sets is None:
        return "_PyTRACE_FIELD_COUNT"
    return field_id(*sets.split("."))


def write_table(out: TextIO, program: Program, sources: list[str]) -> None:
    write_generated_header(__file__, sources, out)
    entries, copies, refused = table(program)
    out.write("\n/* The structs a copy takes by value: a word per member, whose classes\n"
              " * the call's signature states (rop_trace_ops.BY_VALUE) */\n")
    out.write("\n".join(by_value_checks()) + "\n")
    out.write("\n/* The out-of-line copies of the rows (rop_trace_ops.copy_lines) */\n\n")
    for i, copy in enumerate(copies):
        lines = (builtin_copy_lines(copy, i) if isinstance(copy, BuiltinCopy)
                 else copy_lines(copy, program, i))
        out.write("\n".join(lines) + "\n\n")
        out.write("\n".join(adapter_lines(copy, i)) + "\n\n")
    out.write("const _PyTraceOpInfo _PyTrace_Ops[_PyTRACE_OP_COUNT] = {\n")
    nwords = field_words(program)
    for e in entries:
        call = f"(const void *)_PyTraceRow_{e.copy}" if e.copy is not None else "NULL"
        eval_ = f"_PyTraceEval_{e.copy}" if e.copy is not None else "NULL"
        out.write(f'    [{op_id(e.name)}] = {{"{e.name}", _PyTRACE_LOWER_{e.lowering.name}, '
                  f'{int(e.test_only)}, {len(e.args)}, {len(e.cases)}, {reps_text(e.args)}, '
                  f'{reps_text(e.cases)}, {e.owned:#x}, {effects_text(e.effects)}, '
                  f'{call}, {eval_}, {e.csig}, '
                  f'{len(e.tests)}, {tests_text(e.tests)}, {int(e.tests_decide)}, '
                  f'{writes_text(e.writes, nwords)}, {e.spends:#x}, {int(e.fresh)}, '
                  f'{int(e.pure)}, {int(e.frame_args)}, {int(e.new_frame)}, {e.dead_frame}, {int(e.nodrain)}, '
                  f'{e.writes_through}, '
                  f'{sets_text(e.sets)}, '
                  f'{len(e.requires) + len(e.home_requires)}, '
                  f'{requires_text(e.requires, e.home_requires)}, {len(e.witnessed)}, '
                  f'{len(e.ensures)}, {ensures_text(e.ensures)}, '
                  f'{e.structs:#x}, {size_text(e.struct)}, {size_text(e.out)}, '
                  f'{e.held[0]}, {e.held[1]}, '
                  f'{len(e.inverses)}, {inverses_text(e.inverses)}, '
                  f'{len(e.sufficient)}, {sufficient_text(e.sufficient)}, '
                  f'{int(e.sufficient_decides)}, _PyTRACE_REENTRY_{e.reentry.name}}},\n')
    out.write("};\n\n/* What each fact of a value implies (lib/facts.rop), itself included,\n"
              " * and the exact type it implies (rop_trace_ops.fact_implies) */\n"
              "const _PyTraceFactInfo _PyTrace_Facts[_PyTRACE_FACT_COUNT] = {\n")
    deciders = versioned_deciders(program)
    for f in Fact:
        facts, exact = fact_implies(program, f)
        ty = f"(const void *)&{exact.value}" if exact is not None else "NULL"
        name = NAMES.get(f, f.name.lower())
        decider = f"1, {op_id(deciders[f])}" if f in deciders else "0, 0"
        out.write(f'    [_PyTRACE_FACT_{f.name}] = {{"{name}", {facts_mask(facts)}, {ty}, '
                  f'{decider}}},\n')
    out.write("};\n\n/* What obj.IsExact(v, T) implies of the types where it is more than\n"
              " * an object (rop_trace_ops.exact_implies); every other type: an object */\n"
              "const _PyTraceExactInfo _PyTrace_ExactTypes[_PyTRACE_EXACT_TYPES] = {\n")
    for t in exact_types(program):
        out.write(f"    {{(const void *)&{t.value}, {facts_mask(exact_implies(program, t))}}},\n")
    out.write("};\n\nconst _PyTraceFieldInfo _PyTrace_Fields[_PyTRACE_FIELD_COUNT] = {\n")
    for lay, f in fields(program):
        shape = field_shape(f.kind)
        element = element_of(f.kind)
        rep = kind_rep(element)
        member = f"(({lay.ctype} *)0)->{f.member}"
        if shape is FieldShape.SCALAR:
            size = f"sizeof({member})"
        elif element is None:
            size = "0"
        elif isinstance(element, ScalarType):
            size = f"sizeof({c_type(element)})"
        else:
            size = "sizeof(PyValue)"
        signed = int(isinstance(element, ScalarType) and element.scalar in SIGNED)
        out.write(f'    [{field_id(lay.name, f.name)}] = {{"{lay.name}.{f.name}", '
                  f'offsetof({lay.ctype}, {f.member}), {size}, _PyTRACE_SHAPE_{shape.name}, '
                  f'_PyTRACE_REP_{rep.name}, {signed}, {int(owns_elements(f.kind))}}},\n')
    out.write("};\n")
    if refused:
        out.write("\n/* Rows with no lowering:\n" + "\n".join(f" * {s}" for s in refused)
                  + "\n */\n")
    witnessed = [f"{e.name}: requires {w}" for e in entries
                 if e.lowering is not Lowering.NONE for w in e.witnessed]
    if witnessed:
        out.write("\n/* Requirements of lowered rows that no value's facts state: the\n"
                  " * template names the check that establishes each (its witness),\n"
                  " * and pass 7 proves that check before the row:\n"
                  + "\n".join(f" * {s}" for s in witnessed) + "\n */\n")
