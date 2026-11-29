"""The reference evaluator: runs `rop_model` graphs on a modelled state.

The evaluator runs an arm's graph, with the macros expanded as the C
lowering expands them (rop_expand.flatten), over a `WordState`: the word's
operands, its homes and its feedback entry.  It has three parts.

- Models: `MODELS` maps a `.rop` row name to the Python statement of what
  that primitive computes.  Signatures, types and effects are the checked
  program's; a model states only the computation.  A primitive with no
  model, and every leaf (`call.Leaf @row`), is called in the build
  through a `Leaves` implementation.
- Memory: `RealMemory` reads and writes the process's memory with ctypes,
  `Overlay` keeps writes apart.  An object's reference count is the real
  count: `own.Dup` and `own.Close` change it.
- The graph interpreter, `Interpreter`, whose result is an `Outcome`.

The numbers that the models name (constants, the layouts' member offsets,
enum values and the addresses of static objects) come from the build, as a
`Build` (the generated table of Modules/_testinternalcapi/rop_eval.c).
"""

from __future__ import annotations

import ctypes
import math
import struct
from collections.abc import Callable, Mapping
from dataclasses import dataclass, field
from typing import Protocol

import rop_cgen
import rop_expand
import rop_layouts
import rop_facts
from rop_catalog import CONVENTIONS, BuiltinType, DebtKind, RowKind, Scalar, SchemaCtor
from rop_check import Program, enum_of_member, fixed_locals
from rop_model import (DISCARD, Branch, BoolLit, Call, CallTerm, Cases, Exit, Operand, Extern,
                       FieldRef, Goto, Guard, HandleType, InlineKind, Let, Name, Nat, Null, Publish,
                       PtrKind, ScalarType, SchemaType, SpanLit, WordKind)

MASK64 = (1 << 64) - 1


def u64(x: int) -> int:
    return x & MASK64


def s64(x: int) -> int:
    x &= MASK64
    return x - (1 << 64) if x >> 63 else x


def f64_bits(d: float) -> int:
    return struct.unpack("<Q", struct.pack("<d", d))[0]


def bits_f64(w: int) -> float:
    return struct.unpack("<d", struct.pack("<Q", u64(w)))[0]


class Precondition(Exception):
    """A row was called with arguments outside its `requires`: the build's C
    asserts it (an assertion build aborts), so the input is not one that the
    arm admits"""


class NotModelled(Exception):
    """The evaluator has no model of an op, a row or an exit; the message
    names it"""


# Memory

_CTYPES = {
    "bool": ctypes.c_bool, "i8": ctypes.c_int8, "u8": ctypes.c_uint8,
    "i16": ctypes.c_int16, "u16": ctypes.c_uint16, "i32": ctypes.c_int32,
    "u32": ctypes.c_uint32, "i64": ctypes.c_int64, "u64": ctypes.c_uint64,
    "f64": ctypes.c_double,
}


class RealMemory:
    "The process's memory"

    def load(self, addr: int, t: str):
        if addr < 4096:
            raise MemoryError(f"load of {t} at {addr:#x}")
        return _CTYPES[t].from_address(addr).value

    def store(self, addr: int, t: str, x) -> None:
        if addr < 4096:
            raise MemoryError(f"store of {t} at {addr:#x}")
        _CTYPES[t].from_address(addr).value = x


class Overlay:
    """Copy on write over another memory: writes stay here, and reads see
    them.  writes() lists each written location with its value before the
    first write and after the last."""

    def __init__(self, base) -> None:
        self.base = base
        self.cells: dict[int, tuple[str, object]] = {}
        self.before: dict[int, object] = {}

    def load(self, addr: int, t: str):
        if addr in self.cells:
            ct, x = self.cells[addr]
            if ct != t:
                raise MemoryError(f"load of {t} at {addr:#x}, stored as {ct}")
            return x
        return self.base.load(addr, t)

    def store(self, addr: int, t: str, x) -> None:
        if addr not in self.before:
            self.before[addr] = self.base.load(addr, t)
        self.cells[addr] = (t, x)

    def writes(self) -> list[tuple[int, str, object, object]]:
        return [(addr, t, self.before[addr], x)
                for addr, (t, x) in sorted(self.cells.items())]


# The build

@dataclass(frozen=True)
class Build:
    """The numbers the build supplies: constants (`Py_INT_SHIFT`), enum
    members (`Numeric.NB_ADD`), static objects' addresses, and the member
    offsets and sizes of every declared layout field (`List.items`)"""
    constants: Mapping[str, int]
    enums: Mapping[str, int]
    symbols: Mapping[str, int]
    offsets: Mapping[str, int]
    sizes: Mapping[str, int]

    @classmethod
    def from_c(cls, capi) -> "Build":
        return cls(*capi.rop_build())


@dataclass
class Context:
    "What a model reads: the build and a memory"
    build: Build
    mem: object = field(default_factory=RealMemory)

    def k(self, name: str) -> int:
        return self.build.constants[name]

    def enum(self, enum: str, member: str) -> int:
        return self.build.enums[f"{enum}.{member}"]

    def addr(self, name: str) -> int:
        return self.build.symbols[name]

    def off(self, path: str) -> int:
        return self.build.offsets[path]

    def load(self, addr: int, t: str):
        return self.mem.load(addr, t)

    def store(self, addr: int, t: str, x) -> None:
        self.mem.store(addr, t, x)


# Words (jit.md §2.1)

def is_null(cx, w):
    return w == 0


def is_pointer_space(cx, w):
    return u64(w) < cx.k("Py_PTR_LIMIT")


def is_inline_int(cx, w):
    return u64(w) >= u64(cx.k("Py_INT_BASE"))


def is_inline_float(cx, w):
    return (u64(w - cx.k("Py_DOUBLE_OFFSET")) <
            u64(cx.k("Py_INT_BASE")) - cx.k("Py_DOUBLE_OFFSET"))


def is_tagged_index(cx, w):
    return (u64(w - cx.k("Py_INDEX_BASE")) <
            cx.k("Py_DOUBLE_OFFSET") - cx.k("Py_INDEX_BASE"))


def object_of(cx, w):
    "The object of a pointer-space word: the no-count tag cleared"
    return u64(w) & ~cx.k("Py_TAG_REFCNT")


def type_of(cx, w):
    return cx.load(object_of(cx, w) + cx.off("Object.type"), "u64")


def int_scaled(cx, w):
    return s64(w << cx.k("Py_INT_SHIFT"))


def inline_int64(cx, w):
    return int_scaled(cx, w) >> cx.k("Py_INT_SHIFT")


def inline_float(cx, w):
    return bits_f64(w - cx.k("Py_DOUBLE_OFFSET"))


def owns_count(cx, w):
    "Whether the word is an object that it holds a count of"
    return w != 0 and (u64(w) & cx.k("Py_OWNED_MASK")) == 0


def dup(cx, w):
    if owns_count(cx, w):
        addr = u64(w) + cx.off("Object.refcnt")
        cx.store(addr, "i64", cx.load(addr, "i64") + 1)
    return w


def close(cx, w, dealloc: Callable[[int], None]) -> None:
    "own.Close: drop a count; the last one calls the deallocator"
    if not owns_count(cx, w):
        return
    addr = u64(w) + cx.off("Object.refcnt")
    count = cx.load(addr, "i64") - 1
    cx.store(addr, "i64", count)
    if count == 0:
        dealloc(u64(w))


def exact_type(symbol: str):
    "val.Exact*: pointer space, an object, of exactly this type"
    def model(cx, w):
        return (is_pointer_space(cx, w) and w != 0
                and type_of(cx, w) == cx.addr(symbol))
    return model


def holds(cx, fact: str, w: int, type_arg=None) -> bool:
    "Whether the one-word fact holds of a word"
    if fact == rop_facts.PRESENT:
        return w != 0
    if fact == rop_facts.IS_OBJECT:
        return w != 0 and is_pointer_space(cx, w)
    if fact == rop_facts.IS_INLINE_INT:
        return is_inline_int(cx, w)
    if fact == rop_facts.IS_INLINE_FLOAT:
        return is_inline_float(cx, w)
    if fact == rop_facts.IS_INLINE_NUMBER:
        return is_inline_int(cx, w) or is_inline_float(cx, w)
    if fact == rop_facts.IS_TAGGED_INDEX:
        return is_tagged_index(cx, w)
    if fact == rop_facts.INT_OUTSIDE_INLINE:
        return not (-(1 << 50) <= s64(w) < (1 << 50))
    if fact == rop_facts.IS_EXACT:
        return exact_type(type_arg.value)(cx, w)
    raise NotModelled(f"the fact {fact}")


def requires_hold(cx, x: Extern, args: list) -> bool:
    "Whether the arguments meet the row's `requires` (a precondition of its C body)"
    names = [p.name for p in x.params]
    return all(holds(cx, r.fact, args[names.index(r.subjects[0])], r.type_arg)
               for r in x.contract.requires)


# The models, by row name.  A single-result row returns its value; a row
# with cases returns (case, payload).

MODELS: dict[str, Callable] = {}


def model(name: str):
    def register(fn):
        MODELS[name] = fn
        return fn
    return register


MODELS.update({
    "val.IsObject": is_pointer_space,
    "val.BothInlineInt": lambda cx, a, b: u64(a & b) >= u64(cx.k("Py_INT_BASE")),
    "val.IntScaled": int_scaled,
    "val.IntIndex": inline_int64,
    "val.FromIntScaled":
        lambda cx, s: (u64(s) >> cx.k("Py_INT_SHIFT")) | u64(cx.k("Py_INT_BASE")),
    "val.AsObject": object_of,
    "val.Present": lambda cx, w: w != 0,
    "val.Same":
        lambda cx, a, b: ((a ^ b) & ~int(is_pointer_space(cx, a)) & MASK64) == 0,
    "val.NotNone": lambda cx, w: w != cx.addr("_Py_NoneStruct") | cx.k("Py_TAG_REFCNT"),
    "val.ExactNone": lambda cx, w: w == cx.addr("_Py_NoneStruct") | cx.k("Py_TAG_REFCNT"),
    "val.BoolIsTrue": lambda cx, w: w == cx.addr("_Py_TrueStruct") | cx.k("Py_TAG_REFCNT"),
    "val.ExactBool": exact_type("PyBool_Type"),
    "val.InlineIntKey": is_inline_int,
    "val.IsTaggedIndex": is_tagged_index,
    "val.CursorIsVacant": is_null,
    "val.BothInlineFloat":
        lambda cx, a, b: is_inline_float(cx, a) and is_inline_float(cx, b),
    "val.TruthObject":
        lambda cx, test, invert: (cx.addr("_Py_TrueStruct") if test != invert
                                  else cx.addr("_Py_FalseStruct")) | cx.k("Py_TAG_REFCNT"),
    "arith.SameBool": lambda cx, a, b: a == b,
    "arith.AddDoubles": lambda cx, a, b: a + b,
    "arith.FoldFromEnd": lambda cx, i, n: i + n if i < 0 else i,
})


@model("val.AsDouble")
def _as_double(cx, w):
    if is_inline_float(cx, w):
        return inline_float(cx, w)
    return float(inline_int64(cx, w))


@model("val.FloatWord")
def _float_word(cx, d):
    if math.isnan(d):
        return "absent", ()
    return "hit", (u64(f64_bits(d) + cx.k("Py_DOUBLE_OFFSET")),)


@model("arith.AddChecked")
def _add_checked(cx, a, b):
    "The scaled sum, or on 64-bit overflow the exact sum of the int51s"
    exact = a + b
    if -(1 << 63) <= exact < (1 << 63):
        return "fits", (exact,)
    shift = cx.k("Py_INT_SHIFT")
    return "overflow", ((a >> shift) + (b >> shift),)


# The graph interpreter

class Leaves(Protocol):
    "The build's C functions of rows, called with words and decoded by convention"

    def call(self, x: Extern, args: list) -> tuple[str, tuple]:
        """The (case, payload) of calling row x's C function; a row with a
        single result has the case `result`"""


class CLeaves:
    """`Leaves` over the build: `rop_leaf` of the generated table, with words
    encoded and decoded by the row's declared types"""

    def __init__(self, capi) -> None:
        self.capi = capi
        self.names = frozenset(capi.rop_leaf_names())

    def has(self, x: Extern) -> bool:
        return x.name in self.names

    def call(self, x: Extern, args: list) -> tuple[str, tuple]:
        if x.name not in self.names:
            raise NotModelled(f"{x.name}: the build has no wrapper for this row")
        wired = [p.type for p in x.params if not is_unwired(p.type)]
        words = tuple(to_word(t, a) for t, a in zip(wired, args, strict=True))
        index, payload = self.capi.rop_leaf(x.name, words)
        if isinstance(x.result, Cases):
            case = x.result.cases[index]
            return case.name, tuple(from_word(p.type, w) for p, w in zip(case.params, payload))
        return "result", (from_word(x.result.type, payload[0]),)


def is_unwired(t) -> bool:
    "A token or a ticket: no C value"
    return ((isinstance(t, HandleType) and t.handle in rop_cgen.TOKENS)
            or (isinstance(t, SchemaType) and t.ctor is SchemaCtor.Ticket))


def to_word(t, v) -> int:
    if isinstance(t, ScalarType) and t.scalar is Scalar.F64:
        return f64_bits(v)
    return u64(int(v))


def from_word(t, w: int):
    if isinstance(t, ScalarType):
        s = t.scalar
        if s is Scalar.F64:
            return bits_f64(w)
        if s is Scalar.Bool:
            return bool(w & 0xFF)
        if s in (Scalar.Size, Scalar.I64, Scalar.Scaled51):
            return s64(w)
        if s is Scalar.I32:
            return ((w & 0xFFFFFFFF) ^ 0x80000000) - 0x80000000
    return w


@dataclass
class WordState:
    """The operands of one word and the frame's homes.  `homes` maps a home
    operand to its slot index, `local` a home operand to whether its slot is a
    local's (the word's flags); an arm that fixes the class ignores `local`.
    `imms` holds immediates and enum members (member name as a string), `fb`
    the address of the feedback entry."""
    slots: "ctypes.Array"
    homes: dict[str, int] = field(default_factory=dict)
    local: dict[str, bool] = field(default_factory=dict)
    imms: dict[str, object] = field(default_factory=dict)
    fb: int = 0

    def addr(self, index: int) -> int:
        return ctypes.addressof(self.slots) + 8 * index


@dataclass(frozen=True)
class Outcome:
    """How an arm's graph ended: the exit (`next`, `miss`, `raise`, ...), the
    exit's arguments evaluated and the raise's point; the pending exception
    is in the thread state, the homes in the word's state"""
    exit: str
    args: tuple = ()
    point: str | None = None


class Interpreter:
    def __init__(self, program: Program, cx: Context, leaves: Leaves,
                 dealloc: Callable[[int], None],
                 handlers: Mapping[str, int] | None = None) -> None:
        self.handlers = handlers or {}
        self.program = program
        self.cx = cx
        self.leaves = leaves
        self.dealloc = dealloc

    def is_local(self, operand: str) -> bool:
        fixed = fixed_locals(self.program, self.arm)
        if operand in fixed:
            return fixed[operand]
        return self.ws.local[operand]

    def run(self, arm, ws: WordState) -> Outcome:
        flat = rop_expand.flatten(self.program, arm)
        self.arm, self.ws = arm, ws
        self.env: dict[str, object] = {}
        self.acquired: set[str] = set()
        label = "entry"
        payload: tuple = ()
        while True:
            block = flat.blocks[label]
            for p, v in zip(block.params, payload):
                self.env[p.name] = v
            for st in block.stmts:
                if isinstance(st, Let):
                    v = self.eval(st.value)
                    if st.name != DISCARD:
                        self.env[st.name] = v
                elif isinstance(st, Guard):
                    if not self.eval(st.cond):
                        return Outcome("miss")
                elif isinstance(st, Publish):
                    self.publish(st)
            t = block.term
            if isinstance(t, Goto):
                label, payload = t.target.label, tuple(self.eval(a) for a in t.target.args)
            elif isinstance(t, Branch):
                edge = t.if_true if self.eval(t.cond) else t.if_false
                if edge.target is None:
                    return Outcome("miss")
                label, payload = edge.target.label, tuple(
                    self.eval(a) for a in edge.target.args)
            elif isinstance(t, CallTerm):
                x = self.program.externs[t.callee]
                case, values = self.call_row(x, [self.eval(a) for a in t.args])
                edge = next(e for e in t.edges if e.case == case)
                if edge.target is None:
                    return Outcome("miss")
                label = edge.target.label
                payload = tuple(values) + tuple(self.eval(a) for a in edge.target.args)
            elif isinstance(t, Exit):
                return self.exit(t)
            else:
                raise NotModelled(f"{self.arm.name}: {type(t).__name__}")

    def exit(self, t: Exit) -> Outcome:
        if t.kind in ("next", "miss", "redirect", "again"):
            return Outcome(t.kind)
        if t.kind in ("branch", "jump"):
            return Outcome(t.kind, (self.ws.imms[t.args[0].name],))
        if t.kind in ("raise", "unwind"):
            return Outcome(t.kind, point=t.args[0].name)
        raise NotModelled(f"{self.arm.name}: exit {t.kind}")

    def call_row(self, x: Extern, args: list) -> tuple[str, tuple]:
        if x.c is not None and CONVENTIONS[x.c.convention].transfer:
            raise NotModelled(f"{x.name}: a transfer row")
        if x.contract.requires and not requires_hold(self.cx, x, args):
            raise Precondition(f"{self.arm.name}: {x.name} requires "
                               + ", ".join(rop_facts.fact_text(r.fact, r.type_arg, r.subjects)
                                           for r in x.contract.requires))
        fn = MODELS.get(x.name)
        if fn is not None:
            result = fn(self.cx, *args)
            if isinstance(x.result, Cases):
                return result
            return "result", (result,)
        if x.c is None:
            raise NotModelled(f"{x.name}: pending, no C body")
        return self.leaves.call(x, args)

    def eval(self, e: Operand | Call):
        if isinstance(e, (Nat, BoolLit)):
            return e.value
        if isinstance(e, Null):
            return 0
        if isinstance(e, Name):
            return self.name(e.name)
        if isinstance(e, Call):
            return self.call(e)
        if isinstance(e, SpanLit):
            raise NotModelled(f"{self.arm.name}: a span of homes")
        raise NotModelled(f"{self.arm.name}: expression {e}")

    def name(self, n: str):
        if n in self.env:
            return self.env[n]
        ws = self.ws
        if n in ws.homes:
            return ws.addr(ws.homes[n])
        if n in ws.imms:
            v = ws.imms[n]
            if isinstance(v, str):
                return self.cx.enum(*enum_of_member(self.program.enums, v))
            return v
        if n == "fb":
            return ws.fb
        found = enum_of_member(self.program.enums, n)
        if found is not None:
            return self.cx.enum(*found)
        raise NotModelled(f"{self.arm.name}: the name {n}")

    def call(self, e: Call):
        cx, ws = self.cx, self.ws
        c = e.callee
        if c == "frame.Use":
            return ws.slots[ws.homes[e.args[0].name]]
        if c == "own.Dup":
            return dup(cx, self.eval(e.args[0]))
        if c == "own.Take":
            operand = e.args[0].name
            self.acquired.add(operand)
            i = ws.homes[operand]
            if self.is_local(operand):
                return dup(cx, ws.slots[i])
            w, ws.slots[i] = ws.slots[i], 0
            return w
        if c == "val.Unwrap":
            return self.eval(e.args[0])
        if c == rop_expand.LOCK:
            # The GIL build's critical section always succeeds
            return True
        if c == rop_expand.UNLOCK:
            return None
        if c == "fb.Candidate":
            return self.candidate(e.args[0].name)
        if c in rop_layouts.FIELD_OPS:
            return self.field_op(e)
        x = self.program.externs.get(c)
        if x is None:
            raise NotModelled(f"{self.arm.name}: the operation {c}")
        _, values = self.call_row(x, [self.eval(a) for a in e.args])
        return values[0] if values else None

    def candidate(self, name: str) -> int:
        "The handler id of the arm that a specialisation installs: the arm, or the word's member"
        members = self.program.member_sets.get(name)
        if members is None:
            return self.handlers[name]
        return self.handlers[members.arms.get(self.ws.imms[members.operand], members.rest)]

    def field_op(self, e: Call):
        cx = self.cx
        lays = self.program.layouts
        c = e.callee
        if c in (rop_layouts.LOAD_FIELD, rop_layouts.STORE_FIELD):
            base = self.eval(e.args[0])
            ref = e.args[1]
            assert isinstance(ref, FieldRef)
            f = lays.field(ref.layout, ref.field)
            kind = rop_layouts.element_kind(f.kind, ref.index is not None)
            addr = u64(base) + cx.off(ref.path)
            if ref.index is not None:
                if isinstance(f.kind, PtrKind):
                    addr = cx.load(addr, "u64")
                addr += self.eval(ref.index) * element_size(kind)
            elif isinstance(f.kind, InlineKind):
                return addr
            t = access_name(kind)
            if c == rop_layouts.LOAD_FIELD:
                return cx.load(addr, t)
            old = cx.load(addr, t)
            cx.store(addr, t, self.eval(e.args[2]))
            return old
        if c == rop_layouts.AS:
            return self.eval(e.args[0])
        if c == rop_layouts.TYPE_OBJECT:
            return cx.addr(BuiltinType[e.args[0].name].value)
        if c == rop_layouts.FB_LOAD:
            raise NotModelled(f"{self.arm.name}: fb.Load")
        if c in (rop_layouts.INIT_FIELD, rop_layouts.MAKE_RECIPE):
            raise NotModelled(f"{self.arm.name}: {c}")
        a, b = (self.eval(x) for x in e.args)
        if c == "arith.Eq":
            return a == b
        if c == "arith.Ne":
            return a != b
        if c == "arith.Lt":
            return s64(a) < s64(b)
        if c == "arith.LtU":
            return u64(a) < u64(b)
        ops = {"arith.Add": lambda: a + b, "arith.Sub": lambda: a - b,
               "arith.Mul": lambda: a * b, "arith.And": lambda: a & b,
               "arith.Or": lambda: a | b, "arith.Shl": lambda: a << b,
               "arith.Shr": lambda: s64(a) >> b}
        if c in ops:
            return s64(ops[c]())
        raise NotModelled(f"{self.arm.name}: the operation {c}")

    def publish(self, s: Publish) -> None:
        "rop_cgen.ArmLowerer.lower_publish: clear and read, write, then close in order"
        ws, cx = self.ws, self.cx
        if any(b.vector or b.owners for b in s.bindings):
            raise NotModelled(f"{self.arm.name}: a vector binding")
        spent: dict[str, int] = {}
        olds: dict[str, int] = {}
        for d in s.debts:
            if d.kind in (DebtKind.spent, DebtKind.old) and d.subject not in ws.homes:
                raise NotModelled(f"{self.arm.name}: {d.kind.value} {d.subject}")
            if d.kind is DebtKind.spent:
                if d.subject in self.acquired or self.is_local(d.subject):
                    spent[d.subject] = 0
                else:
                    i = ws.homes[d.subject]
                    spent[d.subject], ws.slots[i] = ws.slots[i], 0
            elif d.kind is DebtKind.old:
                olds[d.subject] = ws.slots[ws.homes[d.subject]]
        values = [(b.target, 0 if isinstance(b.value, Null) else self.eval(b.value))
                  for b in s.bindings]
        for target, v in values:
            ws.slots[ws.homes[target]] = v
        for d in s.debts:
            if d.kind is DebtKind.spent:
                close(cx, spent[d.subject], self.dealloc)
            elif d.kind is DebtKind.owned:
                close(cx, self.env[d.subject], self.dealloc)
            elif d.kind is DebtKind.old and not self.vacant(d.subject):
                close(cx, olds[d.subject], self.dealloc)

    def vacant(self, operand: str) -> bool:
        return fixed_locals(self.program, self.arm).get(operand) is False


def access_name(kind) -> str:
    "The memory type name of a field element"
    if isinstance(kind, (WordKind, PtrKind, InlineKind)):
        return "u64"
    return {
        Scalar.Bool: "bool", Scalar.U8: "u8", Scalar.U16: "u16", Scalar.U32: "u32",
        Scalar.U64: "u64", Scalar.I32: "i32", Scalar.I64: "i64", Scalar.F64: "f64",
        Scalar.Size: "i64",
    }[kind.scalar]


def element_size(kind) -> int:
    return {"bool": 1, "u8": 1, "u16": 2, "u32": 4, "i32": 4}.get(access_name(kind), 8)


def check_models(program: Program) -> list[str]:
    "Models that name no primitive row"
    return [f"model {n} names no primitive row" for n in MODELS
            if n not in program.externs or program.externs[n].kind is not RowKind.primitive]


def unmodelled_primitives(program: Program) -> list[str]:
    "The primitive rows that the build's C function computes"
    return sorted(n for n, x in program.externs.items()
                  if x.kind is RowKind.primitive and n not in MODELS)
