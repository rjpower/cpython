"""The tracing JIT's templates (pyjit/design/jit.md §6.3).

A template is an arm's body with its visible macros expanded
(`rop_expand.flatten`, the C lowering's own expansion), written as read-only
data that the log compiler's expansion (`Python/trace_expand.c`) walks: once
with abstract values to compile a trace from a path log, once with concrete
words to evaluate the arm (the template evaluation mode, jit.md §7).
`write_templates` writes `Python/generated_trace_templates.h`.

Each op names the trace op it stands for by the backend's op and field ids
(`rop_jit_ops`), so that the walker emits the op as written: the trace
lowering of a body op is the op itself, except for `frame.Use`, `own.Take`,
`frame.Publish` and the `cf` terminators (jit.md 4.3), which become codes
of the walker's own, and the typed views (`obj.InlineValues`, the slot
views), whose trace lowering is the field operations their declarations in
`rop_layouts` state.

The generator also checks the log contract (§6.3): every case edge of a
traceable arm's hot paths is settled by folding, by its frequency, by a
case trail, by the log's edge, or by the logged facts.  An arm that fails it
is not traceable, and the recorder aborts at its word.
"""

from __future__ import annotations

import enum
from collections.abc import Mapping
from dataclasses import dataclass, field, replace
from typing import TextIO

import rop_bind
import rop_check
import rop_layouts
import rop_record
import rop_rules
import rop_jit_ops
from generators_common import write_header
from rop_catalog import (AccessMode, BuiltinType, DebtKind, Effect, ExitKind, FieldKind, Handle,
                         Wrap, PcRole, RowKind, Scalar, SchemaCtor, Select)
from rop_cgen import (ArmLowerer, Unsupported, acquired_on_entry, c_type,
                      find_spent_retire_pairs)
from rop_check import Program, expand_debts, expand_group
from rop_expand import FlatGraph, c_name
from rop_facts import (IS_EXACT, IS_INLINE_FLOAT, IS_INLINE_INT, IS_INLINE_NUMBER, IS_OBJECT,
                       IS_TAGGED_INDEX, PRESENT, EXACT_ANY_DICT, EXACT_ANY_SET,
                       HAS_ITERNEXT_VALUE, ITER_BY_INDEX, ITER_SELF, FactT)
from rop_model import (ADAPTS_COUNTER, ALLOC_FAILED, DISCARD, RESULT_CASE, Arm, Binding, Block, BoolLit, Branch, Call, CallTerm,
                       Cases, Each, Edge, EngineRule, Exit, Extern, FieldRef, Freq, GuardedKind, Goto, Guard,
                       HandleType, InlineKind, Let, Macro, Name, Nat, Null, Operand, Publish,
                       Resume, ScalarType, SchemaType, SpanLit, Target, Type, WrapType, flat_stmts,
                       successors, term_edges)


class Code(enum.IntEnum):
    """What a template op does (_PyJIT_TPL_*)"""
    OP = 0          # a body op by its op id: emitted as written
    CONST = 1       # dst = a constant of the pool (args[0])
    VIEW = 2        # dst = args[0], a typed view of it
    USE = 3         # dst = the value of home aux (frame.Use)
    TAKE = 4        # dst = the owner of home aux (own.Take): a count of its own for a local
    FB_LOAD = 5     # dst = field aux of the entry or recipe args[0] (fb.Load); flags FB_GUARDED
    RECIPE = 6      # dst = a record of (field id, value) pairs (fb.MakeRecipe)
    HOME_WRITE = 7  # home aux = args[0], dirty
    HOME_TAKE = 8   # dst = the owner in temporary home aux, which is cleared
    HOME_CLEAR = 9  # temporary home aux is cleared (an uncounted value)
    HOME_OLD = 10   # dst = the value in home aux, before a write
    CLOSE = 11      # own.Close args[0]: a retired owner of the publish
    POINT = 12      # the publish's homes are written: closes after it are at its point
    UNSUPPORTED = 13  # compilation fails if it reaches this op: aux is the reason
    COUNT = 14      # dst = the count of span operand aux (val.Count), a Size
    # own.TakeRange args[0], field aux [args[1] + i] <- the owner of element
    # args[2] + i of span operand flags, for i < args[3] (all constants);
    # flags NO_OPERAND: of the call's operands (an Args)
    TAKE_RANGE = 15
    # frame.Publish {d[] = args[0]}: for each element i of span operand aux,
    # in order, its old value, then the home written with item i of the
    # Span<O> args[0], a count of its own
    PUBLISH_ITEMS = 22
    # The values that PUBLISH_ITEMS (the old values of the homes it wrote) or
    # TAKE_HOMES (the owners it took) kept, closed in order; aux is the span operand
    CLOSE_ITEMS = 23
    # The call's argument temporaries are taken and closed, last first, all
    # but the home of operand aux (_PyRop_SpendArgs; NO_VALUE: none kept)
    ARGS_SPEND = 24
    # The listed homes (HOME arguments) of a failed call: each temporary is
    # taken and closed, in order, with the exception set aside
    # (retire_failed_call over a list of operands)
    RETIRE = 25
    EVICT = 26      # dst = the owner of home aux (own.Evict), which is left vacant: a local too
    SLOT = 27       # dst = the frame index of home operand aux (frame.Slot), a constant of the word
    # frame.Publish {d[] = s[]}: for each element i of span operand aux (d), in
    # order, home i takes the owner of home i of span operand flags (s), which
    # is cleared (_PyRop_MoveInOrder); a destination is vacant when its pair runs
    MOVE_HOMES = 28
    # frame.Publish {d[] = own.Dup s[]}: the same, with a second owner of
    # the source, which keeps its own (_PyRop_CopyHomes)
    COPY_HOMES = 29
    # The owners of the homes of span operand aux, taken in order and every
    # home cleared before CLOSE_ITEMS closes them (_PyRop_CloseSpan)
    TAKE_HOMES = 30
    # dst = the frame index of the running code's discard slot
    # (frame.DiscardSlot), a constant of the code
    DISCARD = 31
    # dst = PTR to a temporary buffer holding the owners taken from span
    # operand aux (or NULL when empty), for a row taking Span<O>
    TAKE_SPAN = 32
    # The temporary homes of span operand aux are taken, cleared, and closed
    # without draining finalizers (own.RetireSources: flags=0;
    # own.RetireFailedCall: flags=1, preserving active exception in eval.c)
    RETIRE_SPAN = 33
    # Terminators
    CHECK = 16      # cf.Check args[0]: continue, else restart (a guard before the word)
    BRANCH = 17     # cf.Branch args[0]: edges aux (true), aux + 1 (false)
    CASES = 18      # an op with cases: op, args; edges aux .. aux + nedges - 1 in case order
    GOTO = 19       # edge aux
    # The word ends: aux 0 next, 1 a target exit (args[0]), 2 any other, 3 a
    # raise at the point whose checkpoint is args[0] (the origin is the
    # word, or frame->instr_ptr if args[1] is 1), 4 a redirect (return_pc)
    EXIT = 20
    MISS = 21       # cf.Miss: restart in the generic arm


# FB_LOAD's flag: the field is a guarded word (GuardedKind)
FB_GUARDED = 1


class Arg(enum.IntEnum):
    """An operand of a template op (_PyJIT_TPLARG_*)"""
    VALUE = 0       # a value of the template
    CONST = 1       # a constant of the shared pool
    IMM = 2         # an immediate family operand, decoded from the word
    TARGET = 3      # a target family operand: the word it names
    FB = 4          # the word's feedback entry
    THREAD = 5
    FRAME = 6
    SITE = 7        # the word's address
    NULL = 8
    NOINDEX = 9     # a field op of an array field without an index: the member itself
    HOME = 10       # the address of home operand index: a retiring extern's home or
                    # a callee taker's callable (continuations only)
    NEXT = 11       # the next word's address (next_head)
    NAME = 12       # the code's name at immediate operand index (a Name, _PyRop_NameAt)


class Exits(enum.IntFlag):
    """The arm exits an edge reaches"""
    NEXT = 1
    TARGET = 2
    MISS = 4
    OTHER = 8



# The facts that a kind guard at a home's first read establishes, by the
# logged tag class (_PyTrace_TAG_*): the guard is the row whose `test`
# facts are exactly that fact of each of its operands
KIND_GUARD_FACTS = (("INT", IS_INLINE_INT), ("FLOAT", IS_INLINE_FLOAT),
                    ("INDEX", IS_TAGGED_INDEX), ("OBJECT", IS_OBJECT))

FREQ = {Freq.normal: 0, Freq.likely: 1, Freq.cold: 2}
NO_BLOCK = 0xFFFF
NO_TRAIL = 0xFF
NO_VALUE = 0xFFFF
NO_OPERAND = 0xFF
# CALL_HOME: an element of a refined Args (`args: [obj: Src]`), whose place
# among the call's operands follows the self slot when the word has one
OPERAND_KINDS = ("HOME", "IMM", "FLAG", "TARGET", "FB", "SPAN", "CALL_HOME")

# The byte offset of InlineValues.values in its C struct: a slot view's word
# at byte offset k of an object is element 0 of the values of a struct that
# starts k - VALUES_OFFSET bytes in (rop_layouts.SLOT_VIEWS)
VALUES_FIELD = ("InlineValues", "values")
MANAGED_DICT_FIELD = ("ManagedDictPointer", "dict")


# The rows whose span is a container's own items: (layout, items field)
SPAN_VIEWS = {"obj.ListSpan": ("List", "items"), "obj.TupleSpan": ("Tuple", "items")}

EXIT_RAISE = 3
EXIT_REDIRECT = 4
# frame.Enter %c: the word enters the new frame args[0] (an inlined call);
# args[1] is the HOME of the resume point's definition (the return slot)
EXIT_ENTER = 5
# cf.Exit return(%caller, %h): the frame returns to args[0] at head args[1]
EXIT_RETURN = 6


class Untraceable(Exception):
    """Why an arm has no template"""


class Settle(enum.IntEnum):
    """What settles which edge of a terminator on a hot path the log took
    (jit.md §6.3), declared on each of its edges by check_contract and
    followed by the compiler after its proofs (a constant, a guarded
    condition, the condition's facts)"""
    NONE = 0        # not a terminator of a hot path
    LIVE = 1        # one edge is neither cold nor a miss
    FOLD = 2        # constants, immediates and feedback fold it
    CHECKED = 3     # a check before it made its condition true
    TRAIL = 4       # the case trail the word logged
    EXIT = 5        # the arm exits it reaches, by the following word
    FACTS = 6       # a test declared `decides`, or a type test, of logged operands


@dataclass
class Op:
    code: Code
    op: str | None = None        # the op id's C name
    dst: int = NO_VALUE
    args: list[tuple[Arg, int]] = field(default_factory=list)
    aux: str | int = 0           # a field id's C name, a home, an edge, a string
    flags: int = 0
    rep: str = "NONE"
    loc: int = 0
    consume: int = 0             # OP: the operands whose owner the op takes (an O param)


@dataclass
class TplEdge:
    block: int
    args: list[tuple[Arg, int]]
    freq: int
    resume: int                  # 0 restartable, 1 post-action
    trail: int
    exits: int
    implicit: bool = False       # the generated allocation-failure edge
    settle: Settle = Settle.NONE  # what settles it (check_contract)


@dataclass
class TplBlock:
    label: str
    params: list[int]
    ops: list[Op]


@dataclass
class Operand:
    """A family operand that the template reads, decoded from the word"""
    kind: str                    # HOME, IMM, FLAG, TARGET, FB, SPAN, CALL_HOME
    position: int                # its position in the family's placements
    offset: int                  # bit offset of its field in the word image
    bits: int
    part: int = 0                # a group projection's place after the slot
    local: int = 0               # HOME: 1 a local, 2 a temporary, 0 the word's flag says
    flag: int = 0                # HOME in a head field: its IR_F_LOCAL_* bit's number
    # SPAN (its field is the count): the layout's constant geometry
    # (_PyIR_SpanElementAt) and the span operand before it among the
    # word's spans, whose elements come first
    nhead: int = 0
    fixed: int = 0
    prior: int = NO_OPERAND


@dataclass
class Template:
    arm: str
    handler: str
    traceable: bool = False
    reason: str = ""
    backedge: bool = False       # a backward jump that polls (select(interruptible))
    size: int = 0                # the words of the instruction, 0 if it has a payload
    calls: bool = False          # it calls a row that runs Python or switches frames
    # It declares an enter exit: its word is a call word, where a caller
    # waits while the frame it pushed runs
    enters: bool = False
    # The completion arm of the plain frame that its enter exit pushes
    # (`complete`): its name, then the index of its template ("0": none).
    # The compiler expands that arm's template where the callee returns
    completion: str = "0"
    # The template of a completion arm, which follows the bound arms'
    tail: bool = False
    # A member arm of an `over(op: ...)` set: the operand (an index into
    # operands) and the pool constant of its member, which a generic word
    # must hold for the arm to stand in for it
    member: int = 0xFF
    member_value: int = 0
    blocks: list[TplBlock] = field(default_factory=list)
    edges: list[TplEdge] = field(default_factory=list)
    reps: list[str] = field(default_factory=list)
    owned: list[int] = field(default_factory=list)
    kinds: list[int] = field(default_factory=list)     # _PyJitKind a row ensures
    operands: list[Operand] = field(default_factory=list)
    locs: list[tuple[str, int]] = field(default_factory=list)   # (chain, parent loc)
    candidates: list[str] = field(default_factory=list)          # handler C names
    # A candidate's admission: (Fact, operand position, the exact type's C
    # symbol or None, group, alternative), from rop_record.admission_facts
    # (group 0: every one must hold) and admission_alternatives (group g > 0:
    # every fact of one alternative of the group must hold)
    admits: list[tuple] = field(default_factory=list)
    # Whether the admission facts decide the candidate's guards
    # (admission_decided): only then do logged facts select it
    decided: bool = False
    # The witness of each witnessed requirement of a row op (rop_jit_ops
    # .Entry.witnessed): (the op, its index among the template's ops; the
    # Bool the check tested, an arg; the truth the check established)
    witnesses: list[tuple] = field(default_factory=list)
    # The witnessed requirements of rows on hot paths that no check in the
    # arm establishes (Builder.find_witnesses): the generator refuses them
    unwitnessed: list[str] = field(default_factory=list)
    # A bound arm's template for one binding (rop_bind): the binding's id,
    # and the template's index past the arms'
    binding: int | None = None
    index: int | None = None


class Pool:
    """The constants and strings that templates share"""

    def __init__(self) -> None:
        self.consts: dict[str, int] = {}
        self.strings: dict[str, int] = {"": 0}

    def const(self, expr: str) -> int:
        return self.consts.setdefault(expr, len(self.consts))

    def string(self, s: str) -> int:
        return self.strings.setdefault(s, len(self.strings))


def span_source(b: Binding) -> Name:
    """The span operand s of a vector binding `d[] = s[]` or `d[] = own.Dup s[]`"""
    return b.value.args[0] if isinstance(b.value, Call) else b.value


def is_owner(t: Type | None) -> bool:
    return t == HandleType(Handle.O) or t == WrapType(Wrap.Maybe, HandleType(Handle.O))


# The kind (_PyJitKind) of a value that a row's `ensures` fact states
ENSURED_KINDS = {IS_INLINE_INT: 1, IS_INLINE_FLOAT: 2, IS_TAGGED_INDEX: 3, IS_OBJECT: 4}


def result_kinds(x) -> dict[str, int]:
    """The kind of each case's payload (RESULT_CASE: the result) that the
    row's `ensures` facts state"""
    out = {}
    payload = {}
    if isinstance(x.result, Cases):
        for c in x.result.cases:
            if len(c.params) == 1:
                payload[c.name] = c.params[0].name
    for ef in x.contract.ensures:
        f = ef.fact
        if f.fact not in ENSURED_KINDS or len(f.subjects) != 1:
            continue
        if ef.edge == RESULT_CASE and f.subjects[0] == "result" or \
                payload.get(ef.edge) == f.subjects[0]:
            out[ef.edge] = ENSURED_KINDS[f.fact]
    return out


def counter_only(program: Program, callee: str) -> bool:
    """Whether an extern declares `adapts(counter)` (@tick): it schedules
    adaptation and adapts nothing"""
    x = program.externs.get(callee)
    return x is not None and x.contract.adapts == ADAPTS_COUNTER


def adaptation_ticks(program: Program, fg: FlatGraph) -> set[str]:
    """The flat blocks of an adaptation macro's expansion that end in a call
    of a counter-only extern.  A trace keeps the word's schedule: it ticks
    the counter as the interpreter does, and the extern's cold case (due)
    leaves before the word, whose generic arm then samples and may adapt.
    The adaptation itself is never compiled (jit.md §6.3)"""
    out: set[str] = set()
    for label, b in fg.blocks.items():
        o = fg.origin.get(label)
        t = b.term
        if o is None or not o.chain or not isinstance(t, CallTerm):
            continue
        if any(rop_record.is_adaptation(program.macros.get(name)) is not None
               for name, _ in o.chain) and counter_only(program, t.callee):
            out.add(label)
    return out


class Builder:
    def __init__(self, products, table: Mapping[str, rop_jit_ops.Entry], pool: Pool,
                 arm: Arm) -> None:
        self.program: Program = products.program
        self.table = table
        self.pool = pool
        self.arm = arm
        generic = {f: c_name(a) if a else None for f, a in products.generic.items()}
        self.low = ArmLowerer(self.program, arm, products.numbers, products.points, generic)
        self.fg = self.low.info
        self.tpl = Template(arm.name, f"ROP_HANDLER_{arm.name.replace('.', '_')}",
                            enters=ExitKind.enter.value in arm.contract.exits)
        self.values: dict[str, int] = {}
        self.operand_index: dict[tuple, int] = {}
        self.loc_index: dict[tuple, int] = {(): 0}
        self.tpl.locs.append(("", 0))
        self.trails = self.low.trails
        self.ticks = adaptation_ticks(self.program, self.fg)
        self.block_index: dict[str, int] = {}
        # The flat points of the rows with witnessed requirements, and the
        # arg each cf.Check tests, by flat point (find_witnesses)
        self.witnessed_rows: list[tuple[Op, str, int, object, tuple]] = []
        self.checks: dict[tuple[str, int], tuple[Arg, int]] = {}
        # Span<O> value name -> value id of its element count (Code.COUNT)
        self.span_counts: dict[str, int] = {}
        # Pre-publish spent-operand retire pairs in the current block
        self.spent_retire_pairs: dict[str, str] = {}
        self.spent_retire_pending: dict[str, tuple[str, object]] = {}

    # Values and operands

    def value(self, name: str, t: Type | None) -> int:
        if name in self.values:
            return self.values[name]
        k = len(self.tpl.reps)
        self.values[name] = k
        self.tpl.reps.append(self.rep_of(t))
        self.tpl.owned.append(int(is_owner(t)))
        self.tpl.kinds.append(0)
        return k

    def temp(self, rep: str) -> int:
        k = len(self.tpl.reps)
        self.tpl.reps.append(rep)
        self.tpl.owned.append(0)
        self.tpl.kinds.append(0)
        return k

    def rep_of(self, t: Type | None) -> str:
        if t is None:
            return "NONE"
        if isinstance(t, ScalarType) and t.scalar is Scalar.Unit:
            return "NONE"
        if isinstance(t, SchemaType):
            return "NONE"
        if t == rop_jit_ops.SPAN_O:
            # Its items, as the row's copy returns them
            return "PTR"
        try:
            return rop_jit_ops.type_rep(t, c_type(t, self.program.layouts)).name
        except (Unsupported, KeyError, AssertionError):
            return "NONE"

    def operand(self, name: str) -> int:
        """The index of a family operand (or a group projection) in the
        template's operand table"""
        if name in self.low.elements:
            return self.element_operand(name)
        group, part = self.low.parts.get(name, (name, 0))
        p = self.low.placements[group]
        position = list(self.low.placements).index(group)
        key = (group, part)
        if key in self.operand_index:
            return self.operand_index[key]
        if p.kind is FieldKind.home:
            kind = "HOME"
        elif p.kind in (FieldKind.imm, FieldKind.name):
            # A name field is the index of the code's name (Arg.NAME)
            kind = "IMM"
        elif p.kind is FieldKind.flag:
            kind = "FLAG"
        elif p.kind is FieldKind.target:
            kind = "TARGET"
        elif p.kind is FieldKind.feedback:
            kind = "FB"
        elif self.low.is_span_operand(group):
            return self.span_operand(group)
        else:
            raise Untraceable(f"the operand {name} is a {p.kind.value} field")
        if p.kind is FieldKind.flag:
            offset, bits = p.shift, 1
        else:
            if not p.slots:
                raise Untraceable(f"the operand {name} has no field")
            offset, bits = p.slots[0].offset + p.shift, p.bits
        local, flag = 0, 0
        if kind == "HOME":
            fixed = self.low.is_local(name)
            if fixed is not None:
                local = 1 if fixed else 2
            # The word's IR_F_LOCAL_* bit of the head field: it decides a
            # home's class, or must agree with a member arm's fixed class
            slot = self.low.slot(group)
            if part == 0 and slot.word == 0:
                flag = {"A": 9, "B": 10, "C": 11, "D": 12}.get(slot.name, 0)
        self.operand_index[key] = len(self.tpl.operands)
        self.tpl.operands.append(Operand(kind, position, offset, bits, part, local, flag))
        return self.operand_index[key]

    def span_operand(self, name: str) -> int:
        """A span operand's index in the operand table, after the spans
        before it, as rop_cgen.span lays them out"""
        key = (name, 0)
        if key in self.operand_index:
            return self.operand_index[key]
        prior = NO_OPERAND
        for other in self.low.placements:
            if other == name:
                break
            if self.low.is_span_operand(other):
                prior = self.span_operand(other)
        p = self.low.placements[name]
        enc = self.low.enc
        self.operand_index[key] = len(self.tpl.operands)
        self.tpl.operands.append(Operand(
            "SPAN", list(self.low.placements).index(name), p.slots[0].offset + p.shift,
            p.bits, nhead=len(enc.elements), fixed=enc.words, prior=prior))
        return self.operand_index[key]

    def element_operand(self, name: str) -> int:
        """The index of an element of a refined list, decoded like a family
        operand: its home from the word.  A span's element sits at a fixed
        field when no span comes before it (_PyIR_SpanElementAt); an Args's
        is CALL_HOME, the operand after the self slot if the word has one.
        An element is borrowed only (rop_check), so its slot class, which
        only a take or a write reads, is left as a temporary's."""
        if (name, 0) in self.operand_index:
            return self.operand_index[(name, 0)]
        e = self.low.elements[name]
        names = list(self.low.placements)
        position = names.index(e.operand)
        if self.low.is_span_operand(e.operand):
            if any(self.low.is_span_operand(n) for n in names[:position]):
                raise Untraceable(f"the operand {name} is an element after another span")
            nhead, j = len(self.low.enc.elements), e.index
            if j < nhead:
                offset = 16 + 12 * (4 - nhead + j)
            else:
                j -= nhead
                offset = 64 * (1 + self.low.enc.words + j // 4) + 16 + 12 * (j % 4)
            op = Operand("HOME", position, offset, 12, 0, 2, 0)
        else:
            # Its position is the logged one (rop_record.CALL_ELEMENT): the
            # elements of one list are distinct operands of the log
            # The offset counts the self slot as element 0
            op = Operand("CALL_HOME", rop_record.CALL_ELEMENT + e.index, e.index + 1, 12, 0, 2, 0)
        self.operand_index[(name, 0)] = len(self.tpl.operands)
        self.tpl.operands.append(op)
        return self.operand_index[(name, 0)]

    def is_home(self, e: Operand) -> bool:
        """Whether e names a home operand of the family (not a value)"""
        if not isinstance(e, Name) or e.name in self.values or e.name in self.low.elements:
            return False
        p = self.low.placements.get(e.name)
        return p is not None and p.kind is FieldKind.home and e.name not in self.low.parts

    def const(self, expr: str) -> tuple[Arg, int]:
        return (Arg.CONST, self.pool.const(expr))

    def arg(self, e: Operand) -> tuple[Arg, int]:
        if isinstance(e, Nat):
            return self.const(str(e.value))
        if isinstance(e, BoolLit):
            return self.const("1" if e.value else "0")
        if isinstance(e, Null):
            return (Arg.NULL, 0)
        if not isinstance(e, Name):
            raise Untraceable(f"the operand {e}")
        n = e.name
        if n in self.values:
            return (Arg.VALUE, self.values[n])
        if n in self.low.elements:
            raise Untraceable(f"a row reads the home {n} by address")
        if n in self.fg.types and n not in self.low.placements and n not in self.low.parts \
                and n not in ("thread", "frame", "site", "next_head"):
            # A value defined later in block order: number it now
            return (Arg.VALUE, self.value(n, self.fg.types[n]))
        if n == "thread":
            return (Arg.THREAD, 0)
        if n == "frame":
            return (Arg.FRAME, 0)
        if n == "site":
            return (Arg.SITE, 0)
        if n == "next_head":
            return (Arg.NEXT, 0)
        if n in self.low.parts:
            raise Untraceable(f"a row reads the home {n} by address")
        if n in self.low.placements:
            p = self.low.placements[n]
            if p.kind is FieldKind.home:
                raise Untraceable(f"a row reads the home {n} by address")
            if p.kind in (FieldKind.imm, FieldKind.flag):
                text = self.low.expr_text(e)
                if "ir_word" not in text and "this_instr" not in text:
                    return self.const(f"(int64_t)({text})")
                return (Arg.IMM, self.operand(n))
            if p.kind is FieldKind.target:
                return (Arg.TARGET, self.operand(n))
            if p.kind is FieldKind.name:
                return (Arg.NAME, self.operand(n))
            if p.kind is FieldKind.feedback:
                self.operand(n)
                return (Arg.FB, 0)
            raise Untraceable(f"the operand {n} is a {p.kind.value} field")
        # An enum member or a named constant: the C lowering's text
        return self.const(f"(int64_t)({self.low.expr_text(e)})")

    def loc(self, label: str) -> int:
        o = self.fg.origin.get(label)
        chain = o.chain if o is not None else ()
        if chain in self.loc_index:
            return self.loc_index[chain]
        parent = self.loc_index.get(chain[:-1])
        if parent is None:
            parent = self.loc_for(chain[:-1])
        return self.loc_for(chain)

    def loc_for(self, chain: tuple) -> int:
        if chain in self.loc_index:
            return self.loc_index[chain]
        parent = self.loc_for(chain[:-1])
        k = len(self.tpl.locs)
        self.loc_index[chain] = k
        self.tpl.locs.append((" > ".join(name for name, _ in chain), parent))
        return k

    def unsupported(self, why: str) -> Op:
        return Op(Code.UNSUPPORTED, aux=self.pool.string(why))

    # Statements

    def lower_let(self, s: Let, label: str = "", index: int = 0) -> list[Op]:
        c = s.value
        callee, args = c.callee, c.args
        if callee == rop_check.TAKE and s.name in self.spent_retire_pairs:
            x = self.spent_retire_pairs[s.name]
            self.low.acquired.add(x)
            self.spent_retire_pending[s.name] = (x, self.fg.facts_at((label, (index,))))
            return []
        if (callee == "own.Close" and len(args) == 1
                and isinstance(args[0], Name)
                and args[0].name in self.spent_retire_pending):
            x, take_facts = self.spent_retire_pending.pop(args[0].name)
            if self.low.is_local(x) is True:
                return []
            h = self.operand(x)
            if take_facts.uncounted(x):
                return [Op(Code.HOME_CLEAR, aux=h)]
            k = self.temp("WORD")
            self.tpl.owned[k] = 1
            return [
                Op(Code.HOME_TAKE, dst=k, aux=h, rep="WORD"),
                Op(Code.CLOSE, args=[(Arg.VALUE, k)]),
            ]
        if (callee == rop_check.TAKE and isinstance(args[0], Name)
                and self.low.is_span_operand(args[0].name)):
            dst = NO_VALUE if s.name == DISCARD else self.value(s.name, s.type)
            opd_idx = self.operand(args[0].name)
            cnt = self.temp("SIZE")
            self.span_counts[s.name] = cnt
            return [
                Op(Code.COUNT, dst=cnt, aux=opd_idx, rep="SIZE"),
                Op(Code.TAKE_SPAN, dst=dst, aux=opd_idx, rep="PTR"),
            ]
        if (callee == "frame.Use" and isinstance(args[0], Name)
                and self.low.is_span_operand(args[0].name)):
            return [self.unsupported("a value span: the compiler does not gather one yet")]
        dst = NO_VALUE if s.name == DISCARD else self.value(s.name, s.type)
        rep = self.rep_of(s.type)
        if callee == "frame.Use":
            return [Op(Code.USE, dst=dst, aux=self.operand(args[0].name), rep=rep)]
        if callee == rop_check.TAKE:
            if isinstance(args[0], Name):
                self.low.acquired.add(args[0].name)
            return [Op(Code.TAKE, dst=dst, aux=self.operand(args[0].name), rep=rep)]
        if callee == rop_check.EVICT:
            if isinstance(args[0], Name):
                self.low.acquired.add(args[0].name)
            return [Op(Code.EVICT, dst=dst, aux=self.operand(args[0].name), rep=rep)]
        if callee == rop_check.COUNT:
            name = args[0].name
            if not self.low.is_span_operand(name):
                return [self.unsupported(f"val.Count of {name}, which is not a span operand")]
            return [Op(Code.COUNT, dst=dst, aux=self.operand(name), rep="SIZE")]
        if callee == "frame.Slot":
            return [Op(Code.SLOT, dst=dst, aux=self.operand(args[0].name), rep=rep)]
        if callee == "frame.DiscardSlot":
            return [Op(Code.DISCARD, dst=dst, rep=rep)]
        if callee == rop_check.FRAME_DEPARTED:
            # The departing frame's own value: the trace's frame of the level
            return [Op(Code.VIEW, dst=dst, args=[self.arg(args[0])], rep=rep)]
        if callee == rop_check.FRAME_ALLOCATE:
            # The new frame of an inlined call (rop_jit_ops.BUILTIN_CALLS)
            return [Op(Code.OP, rop_jit_ops.op_id(callee), dst,
                       [self.arg(a) for a in args], rep="PTR")]
        if callee == rop_check.TAKE_RANGE:
            base, ref, span, first, n = args
            assert isinstance(ref, FieldRef) and isinstance(span, Name)
            if rop_check.is_args(self.low.type_of(span)):
                # The call's operands (_PyRop_TakeRange): the compiler reads
                # their homes from the word, as ARGS_SPEND does
                return [Op(Code.TAKE_RANGE, args=[self.arg(base), self.arg(ref.index),
                                                  self.arg(first), self.arg(n)],
                           aux=rop_jit_ops.field_id(ref.layout, ref.field),
                           flags=NO_OPERAND)]
            if not self.low.is_span_operand(span.name):
                return [self.unsupported(f"own.TakeRange of {span.name}, which is not a span "
                                         "operand")]
            return [Op(Code.TAKE_RANGE, args=[self.arg(base), self.arg(ref.index),
                                              self.arg(first), self.arg(n)],
                       aux=rop_jit_ops.field_id(ref.layout, ref.field),
                       flags=self.operand(span.name))]
        if callee in ("own.Dup", "own.Close"):
            return [Op(Code.OP, rop_jit_ops.op_id(callee), dst, [self.arg(args[0])], rep=rep,
                       consume=int(callee == "own.Close"))]
        if callee in (rop_layouts.LOAD_FIELD, rop_layouts.STORE_FIELD, rop_layouts.INIT_FIELD):
            ref = args[1]
            assert isinstance(ref, FieldRef)
            lay = self.program.layouts.by_name[ref.layout]
            f = self.program.layouts.field(ref.layout, ref.field)
            dom = rop_jit_ops.field_domain(lay, f)
            kind = ("load" if callee == rop_layouts.LOAD_FIELD
                    else "store" if callee == rop_layouts.STORE_FIELD
                    else "init")
            is_addr = (kind == "load" and ref.index is None
                       and dom is rop_jit_ops.FieldDomain.FRAME_SLOT)
            jit_op = rop_jit_ops.domain_field_op(dom, kind, is_addr=is_addr)
            if is_addr:
                return [Op(Code.OP, rop_jit_ops.op_id(jit_op), dst,
                           [self.arg(args[0])], rep="PTR")]
            index = self.arg(ref.index) if ref.index is not None else (Arg.NOINDEX, 0)
            ops = [self.arg(args[0]), index] + [self.arg(a) for a in args[2:]]
            # A store to an owned field takes the stored value's owner
            consume = (1 << 2 if callee != rop_layouts.LOAD_FIELD
                       and rop_jit_ops.owns_elements(f.kind) else 0)
            return [Op(Code.OP, rop_jit_ops.op_id(jit_op), dst, ops,
                       rop_jit_ops.field_id(ref.layout, ref.field), rep=rep,
                       consume=consume)]
        if callee in rop_layouts.ARITH or callee in rop_layouts.COMPARES:
            return [Op(Code.OP, rop_jit_ops.op_id(callee), dst,
                       [self.arg(a) for a in args], rep=rep)]
        if callee in (rop_layouts.AS, "val.Unwrap"):
            return [Op(Code.VIEW, dst=dst, args=[self.arg(args[0])], rep=rep)]
        if callee == rop_layouts.CAST:
            a = self.arg(args[0])
            code = Code.VIEW if a[0] is Arg.VALUE else Code.CONST
            return [Op(code, dst=dst, args=[a], rep=rep)]
        if callee in rop_layouts.MEM_OPS:
            return self.mem_op(callee, args, dst, rep)
        if callee == rop_layouts.FB_LOAD:
            return [self.fb_load(s, dst, rep)]
        if callee == rop_layouts.MAKE_RECIPE:
            pairs = []
            for r, v in zip(args[0::2], args[1::2]):
                assert isinstance(r, FieldRef)
                pairs.append(self.const(rop_jit_ops.field_id(r.layout, r.field)))
                pairs.append(self.arg(v))
            return [Op(Code.RECIPE, dst=dst, args=pairs)]
        if callee == rop_layouts.TYPE_OBJECT:
            return [Op(Code.CONST, dst=dst, args=[self.const(
                f"(int64_t)(uintptr_t)&{BuiltinType[args[0].name].value}")], rep=rep)]
        if callee == rop_layouts.INLINE_VALUES:
            return self.inline_values(args[0], dst)
        if callee in SPAN_VIEWS:
            return self.span_view(callee, args[0], dst)
        if callee == rop_layouts.MANAGED_DICT:
            return self.managed_dict(args[0], dst, rep)
        if callee == rop_layouts.UNICODE_ENTRY:
            return self.dict_entry(args[0], args[1], dst, "PyDictUnicodeEntry")
        if callee == rop_layouts.GENERAL_ENTRY:
            return self.dict_entry(args[0], args[1], dst, "PyDictKeyEntry")
        if callee in rop_layouts.SLOT_VIEWS:
            return self.slot_view(callee, args, dst, rep)
        if callee in rop_layouts.SLOT_STORES:
            return self.slot_store(callee, args, dst, rep)
        if callee == "obj.Lock":
            # The critical section is the free-threaded build's: with the GIL
            # the lock is always taken (jit.md §6.12)
            return [Op(Code.CONST, dst=dst, args=[self.const("1")], rep=rep)]
        if callee == "obj.Unlock":
            return []
        if (callee == "own.RetireFailedCall" and isinstance(args[0], SpanLit)
                and all(self.is_home(a) for a in args[0].items)):
            ops = [Op(Code.RETIRE, args=[(Arg.HOME, self.operand(a.name)) for a in args[0].items])]
            assert all(op.code in (Code.RETIRE, Code.RETIRE_SPAN) for op in ops)
            return ops
        if (callee in ("own.RetireSources", "own.RetireFailedCall")
                and isinstance(args[0], Name)
                and self.low.is_span_operand(args[0].name)):
            ops = [Op(Code.RETIRE_SPAN, aux=self.operand(args[0].name),
                      flags=1 if callee == "own.RetireFailedCall" else 0)]
            assert all(op.code in (Code.RETIRE, Code.RETIRE_SPAN) for op in ops)
            return ops
        if callee == "own.RetireFailedOperand" and len(args) >= 2 and self.is_home(args[1]):
            ops = [Op(Code.RETIRE, args=[(Arg.HOME, self.operand(args[1].name))])]
            assert all(op.code in (Code.RETIRE, Code.RETIRE_SPAN) for op in ops)
            return ops
        if callee == "frame.RecursionClear":
            return [Op(Code.OP, rop_jit_ops.op_id("core.CStackOk"), dst, [], rep="BOOL")]
        x = self.program.externs.get(callee)
        if x is None:
            return [self.unsupported(f"{callee} has no trace lowering")]
        if x.kind is RowKind.constant:
            return [Op(Code.CONST, dst=dst, args=[self.const(f"(int64_t)({x.c.symbol})")],
                       rep=rep)]
        return [self.row_op(Code.OP, x, args, dst, rep)]

    def row_op(self, code: Code, x, args, dst: int, rep: str) -> Op:
        name = x.name
        entry = self.table.get(name)
        if entry is None or entry.lowering is rop_jit_ops.Lowering.NONE:
            return self.unsupported(f"{name} has no lowering")
        effects = x.contract.effect_set
        if Effect.switches_frame in effects:
            return self.unsupported(f"{name} switches frames")
        wired = {p.name for p in rop_jit_ops.wired_params(x)}
        frame_args = any(rop_check.is_args(p.type) for p in x.params if p.name in wired)
        ops = []
        consume = 0
        try:
            for p, a in zip(x.params, args):
                if p.name not in wired:
                    continue
                if is_owner(p.type) and p.name not in x.contract.borrows:
                    consume |= 1 << len(ops)
                if rop_check.is_args(p.type):
                    # The call's head: the row reads the homes it names
                    # through the frame (_PyJitOpInfo.frame_args)
                    ops.append((Arg.SITE, 0))
                elif frame_args and self.is_home(a):
                    # The callable of an extern that spends its home
                    # (rop_catalog.CALLEE_TAKERS, RETIRING_EXTERNS)
                    ops.append((Arg.HOME, self.operand(a.name)))
                elif (p.type == rop_jit_ops.SPAN_O and isinstance(a, Name)
                      and a.name in self.span_counts):
                    ops.append(self.arg(a))
                    ops.append((Arg.VALUE, self.span_counts[a.name]))
                else:
                    ops.append(self.arg(a))
        except Untraceable as e:
            return self.unsupported(str(e))
        if dst != NO_VALUE:
            self.tpl.kinds[dst] = result_kinds(x).get(RESULT_CASE, 0)
        return Op(code, rop_jit_ops.op_id(name), dst, ops, rep=rep, consume=consume)

    def fb_load(self, s: Let, dst: int, rep: str) -> Op:
        base, name = s.value.args
        t = self.low.type_of(base)
        lay = self.program.layouts.of_schema_type(t) if isinstance(t, SchemaType) else None
        if lay is None:
            return self.unsupported(f"fb.Load of {t}")
        f = self.program.layouts.field(lay.name, name.name)
        # An inline field is its address (the field table's INLINE shape);
        # a guarded field is the word in the guarded struct it holds, which
        # a recipe holds as the address of the entry's (fb.MakeRecipe)
        flags = FB_GUARDED if isinstance(f.kind, GuardedKind) else 0
        return Op(Code.FB_LOAD, dst=dst, args=[self.arg(base)],
                  aux=rop_jit_ops.field_id(lay.name, f.name), rep=rep, flags=flags)

    def dict_entry(self, keys: Operand, index: Operand, dst: int,
                   entry_ctype: str) -> list[Op]:
        """obj.UnicodeEntry / obj.GeneralEntry %k, %i: entry i after the keys'
        index table, as DK_UNICODE_ENTRIES / DK_ENTRIES computes it"""
        log2, table, at, scaled, off = (self.temp("I64") for _ in range(5))
        k = self.arg(keys)

        def arith(name, dst, a, b):
            return Op(Code.OP, rop_jit_ops.op_id(name), dst, [a, b], rep="I64")
        return [
            Op(Code.OP, rop_jit_ops.op_id(rop_layouts.LOAD_FIELD), log2, [k, (Arg.NOINDEX, 0)],
               rop_jit_ops.field_id("DictKeys", "index_bytes"), rep="I64"),
            arith("arith.Shl", table, self.const("1"), (Arg.VALUE, log2)),
            arith("arith.Add", at, (Arg.VALUE, table),
                  self.const("(int64_t)offsetof(PyDictKeysObject, dk_indices)")),
            arith("arith.Mul", scaled, self.arg(index),
                  self.const(f"(int64_t)sizeof({entry_ctype})")),
            arith("arith.Add", off, (Arg.VALUE, at), (Arg.VALUE, scaled)),
            Op(Code.OP, rop_jit_ops.op_id("obj.AddressAt"), dst, [k, (Arg.VALUE, off)],
               rep="PTR"),
        ]

    def span_view(self, callee: str, base: Operand, dst: int) -> list[Op]:
        """obj.ListSpan, obj.TupleSpan: the span is the address of the
        container's items, which the publish reads word by word
        (PUBLISH_ITEMS); its count is the word's"""
        layout, field = SPAN_VIEWS[callee]
        o = self.arg(base)
        if layout == "List":
            return [Op(Code.OP, rop_jit_ops.op_id(rop_layouts.LOAD_FIELD), dst,
                       [o, (Arg.NOINDEX, 0)], rop_jit_ops.field_id(layout, field),
                       rep="PTR")]
        return [Op(Code.OP, rop_jit_ops.op_id("obj.AddressAt"), dst, [o, self.const(
            "(int64_t)offsetof(PyTupleObject, ob_item)")], rep="PTR")]

    def inline_values(self, base: Operand, dst: int) -> list[Op]:
        """obj.InlineValues %o: the object's address plus its type's basic
        size, as _PyObject_InlineValues computes it (jit.md 4.3)"""
        t, n = self.temp("PTR"), self.temp("SIZE")
        o = self.arg(base)
        return [
            Op(Code.OP, rop_jit_ops.op_id(rop_layouts.LOAD_FIELD), t, [o, (Arg.NOINDEX, 0)],
               rop_jit_ops.field_id("Object", "type"), rep="PTR"),
            Op(Code.OP, rop_jit_ops.op_id(rop_layouts.LOAD_FIELD), n, [(Arg.VALUE, t),
               (Arg.NOINDEX, 0)], rop_jit_ops.field_id("Type", "basicsize"), rep="SIZE"),
            Op(Code.OP, rop_jit_ops.op_id("obj.AddressAt"), dst, [o, (Arg.VALUE, n)],
               rep="PTR"),
        ]

    def managed_dict(self, base: Operand, dst: int, rep: str) -> list[Op]:
        """obj.ManagedDict %o: the dictionary in the managed dictionary
        pointer that lies MANAGED_DICT_OFFSET bytes before the object, 0
        when it has none"""
        addr = self.temp("PTR")
        return [
            Op(Code.OP, rop_jit_ops.op_id("obj.AddressAt"), addr, [self.arg(base), self.const(
                "(int64_t)MANAGED_DICT_OFFSET")], rep="PTR"),
            Op(Code.OP, rop_jit_ops.op_id(rop_layouts.LOAD_FIELD), dst,
               [(Arg.VALUE, addr), (Arg.NOINDEX, 0)],
               rop_jit_ops.field_id(*MANAGED_DICT_FIELD), rep=rep),
        ]

    def mem_op(self, callee: str, args, dst: int, rep: str) -> list[Op]:
        """Lower mem.Load{8,16,32,64} / mem.Store{8,16,32,64} / mem.Prefetch
        into obj.AddressAt (when offset != 0) + machine mem op."""
        base, off = args[0], args[1]
        ops: list[Op] = []
        if isinstance(off, Nat) and off.value == 0:
            addr = self.arg(base)
        else:
            a = self.temp("PTR")
            ops.append(Op(Code.OP, rop_jit_ops.op_id("obj.AddressAt"), a,
                          [self.arg(base), self.arg(off)], rep="PTR"))
            addr = (Arg.VALUE, a)
        if callee in rop_layouts.MEM_LOADS:
            width = rop_layouts.MEM_LOADS[callee][0]
            if width < 8:
                ops.append(Op(Code.OP, rop_jit_ops.op_id(callee), dst, [addr], rep="I64"))
            elif rep == "PTR":
                ops.append(Op(Code.OP, rop_jit_ops.op_id("mem.Load64"), dst, [addr], rep="PTR"))
            elif rep == "WORD":
                ops.append(Op(Code.OP, rop_jit_ops.op_id(rop_layouts.LOAD_FIELD), dst,
                              [addr, (Arg.NOINDEX, 0)],
                              rop_jit_ops.field_id("ValueSlot", "value"), rep="WORD"))
            else:
                ops.append(Op(Code.OP, rop_jit_ops.op_id(rop_layouts.LOAD_FIELD), dst,
                              [addr, (Arg.NOINDEX, 0)],
                              rop_jit_ops.field_id("I64Slot", "value"), rep=rep))
            return ops
        if callee in rop_layouts.MEM_STORES:
            ops.append(Op(Code.OP, rop_jit_ops.op_id(callee), NO_VALUE,
                          [addr, self.arg(args[2])], rep="NONE"))
            return ops
        ops.append(Op(Code.OP, rop_jit_ops.op_id("mem.Prefetch"), NO_VALUE, [addr], rep="NONE"))
        return ops

    def slot_address(self, base: Operand, recipe: Operand) -> tuple[list[Op], int]:
        """The address of a struct whose InlineValues.values[0] is the
        object's word at the recipe's byte offset (_PyObject_ValueSlot)"""
        off, at, addr = self.temp("I64"), self.temp("I64"), self.temp("PTR")
        r = self.arg(recipe)
        t = self.low.type_of(recipe)
        lay = self.program.layouts.of_schema_type(t)
        ops = [
            Op(Code.FB_LOAD, dst=off, args=[r], aux=rop_jit_ops.field_id(lay.name, "offset"),
               rep="I64"),
            Op(Code.OP, rop_jit_ops.op_id("arith.Sub"), at, [(Arg.VALUE, off), self.const(
                "(int64_t)offsetof(PyDictValues, values)")], rep="I64"),
            Op(Code.OP, rop_jit_ops.op_id("obj.AddressAt"), addr, [self.arg(base),
               (Arg.VALUE, at)], rep="PTR"),
        ]
        return ops, addr

    def slot_view(self, callee: str, args, dst: int, rep: str) -> list[Op]:
        view = rop_layouts.SLOT_VIEWS[callee]
        if view.c == rop_layouts._POINTER:
            off, addr = self.temp("I64"), self.temp("PTR")
            r = self.arg(args[1])
            t = self.low.type_of(args[1])
            lay = self.program.layouts.of_schema_type(t)
            return [
                Op(Code.FB_LOAD, dst=off, args=[r],
                   aux=rop_jit_ops.field_id(lay.name, "offset"), rep="I64"),
                Op(Code.OP, rop_jit_ops.op_id("obj.AddressAt"), addr,
                   [self.arg(args[0]), (Arg.VALUE, off)], rep="PTR"),
                Op(Code.OP, rop_jit_ops.op_id(rop_layouts.LOAD_FIELD), dst,
                   [(Arg.VALUE, addr), (Arg.NOINDEX, 0)],
                   rop_jit_ops.field_id("PointerSlot", "value"), rep="PTR"),
            ]
        if callee == "obj.DictPointer":
            off, at, addr = self.temp("I64"), self.temp("I64"), self.temp("PTR")
            r = self.arg(args[1])
            t = self.low.type_of(args[1])
            lay = self.program.layouts.of_schema_type(t)
            return [
                Op(Code.FB_LOAD, dst=off, args=[r],
                   aux=rop_jit_ops.field_id(lay.name, "offset"), rep="I64"),
                Op(Code.OP, rop_jit_ops.op_id("arith.Add"), at,
                   [(Arg.VALUE, off), self.const("(int64_t)MANAGED_DICT_OFFSET")], rep="I64"),
                Op(Code.OP, rop_jit_ops.op_id("obj.AddressAt"), addr,
                   [self.arg(args[0]), (Arg.VALUE, at)], rep="PTR"),
                Op(Code.OP, rop_jit_ops.op_id(rop_layouts.LOAD_FIELD), dst,
                   [(Arg.VALUE, addr), (Arg.NOINDEX, 0)],
                   rop_jit_ops.field_id(*MANAGED_DICT_FIELD), rep="PTR"),
            ]
        if view.c != rop_layouts._WORD:
            return [self.unsupported(f"{callee} has no trace lowering")]
        ops, addr = self.slot_address(args[0], args[1])
        ops.append(Op(Code.OP, rop_jit_ops.op_id(rop_layouts.LOAD_FIELD), dst,
                      [(Arg.VALUE, addr), self.const("0")],
                      rop_jit_ops.field_id(*VALUES_FIELD), rep="WORD"))
        return ops

    def slot_store(self, callee: str, args, dst: int, rep: str) -> list[Op]:
        ops, addr = self.slot_address(args[0], args[1])
        # A store to an owned field takes the stored value's owner, as
        # lower_let's field stores do
        f = self.program.layouts.field(*VALUES_FIELD)
        consume = 1 << 2 if rop_jit_ops.owns_elements(f.kind) else 0
        ops.append(Op(Code.OP, rop_jit_ops.op_id(rop_layouts.STORE_FIELD), dst,
                      [(Arg.VALUE, addr), self.const("0"), self.arg(args[2])],
                      rop_jit_ops.field_id(*VALUES_FIELD), rep="WORD", consume=consume))
        return ops

    def lower_publish(self, s: Publish, label: str, index: int) -> list[Op]:
        """frame.Publish by the rules of rop_cgen.lower_publish: spent
        temporaries are taken (or cleared, if uncounted), the old values of
        written homes are read, the homes are written, then the retired
        owners close in the debts' order"""
        low = self.low
        operands = {p.name: p.type for p in low.family.params}
        s_debts = expand_debts(s.debts, operands)
        # d[] = v: the items of a Span<O> into the homes of span d, which
        # discharges old(d) (rop_cgen.lower_publish)
        stored = {b.target: b.value for b in s.bindings if b.owners}
        # d[] = s[] and d[] = own.Dup s[]: the pairs in order, before any
        # spent source is closed (rop_cgen.lower_publish)
        moves = [b for b in s.bindings if b.vector and not b.owners]
        moved = {span_source(b).name for b in moves if not b.dup}
        facts = self.fg.facts_at((label, (index,)))
        # Preserve declared `retire [...]` order so Trace side-exit snapshots
        # close remaining pending owners in exact CPython/ROP order.
        spent = [d for d in s_debts if d.kind is DebtKind.spent]
        if any(low.is_vector(d.subject) for d in spent):
            # Call-shaped publish: mirror rop_cgen.lower_publish by retiring
            # spent call args (kept = NO_VALUE) and spent callable BEFORE
            # HOME_OLD / HOME_WRITE so operand finalizers see the pre-call dst.
            # Statically finalizer-free callables (e.g. call.CalleeBound) are
            # taken before HOME_OLD and closed after POINT so PEA sees no
            # pre-publish own.Close.
            if moves or stored:
                return [self.unsupported("a vector-retiring publish with span bindings")]
            safe_ops = rop_check.proven_finalizer_free_at_publish(self.arm, label)
            post_spent: list[int] = []
            ops: list[Op] = []
            for d in s_debts:
                if d.kind is not DebtKind.spent:
                    continue
                if low.is_vector(d.subject):
                    ops.append(Op(Code.ARGS_SPEND, aux=NO_VALUE))
                elif low.is_span_operand(d.subject):
                    return [self.unsupported("a vector-retiring publish that also spends a span")]
                elif d.subject in low.acquired or low.is_local(d.subject) is True:
                    continue
                else:
                    h = self.operand(d.subject)
                    if facts.uncounted(d.subject):
                        ops.append(Op(Code.HOME_CLEAR, aux=h))
                    else:
                        k = self.temp("WORD")
                        self.tpl.owned[k] = 1
                        ops.append(Op(Code.HOME_TAKE, dst=k, aux=h, rep="WORD"))
                        if d.subject in safe_ops:
                            post_spent.append(k)
                        else:
                            ops.append(Op(Code.CLOSE, args=[(Arg.VALUE, k)]))
            olds: dict[str, int] = {}
            for d in s_debts:
                if d.kind is not DebtKind.old or low.is_vacant(d.subject):
                    continue
                k = self.temp("WORD")
                self.tpl.owned[k] = 1
                olds[d.subject] = k
                ops.append(Op(Code.HOME_OLD, dst=k, aux=self.operand(d.subject), rep="WORD"))
            for b in s.bindings:
                if b.owners or b.vector:
                    continue
                v = (Arg.NULL, 0) if isinstance(b.value, Null) else self.arg(b.value)
                ops.append(Op(Code.HOME_WRITE, args=[v], aux=self.operand(b.target)))
            ops.append(Op(Code.POINT, aux=self.pool.string(s.point)))
            for k in post_spent:
                ops.append(Op(Code.CLOSE, args=[(Arg.VALUE, k)]))
            for d in s_debts:
                if d.kind is DebtKind.owned:
                    ops.append(Op(Code.CLOSE, args=[self.arg(Name(d.subject))]))
                elif d.kind is DebtKind.old and d.subject in olds:
                    ops.append(Op(Code.CLOSE, args=[(Arg.VALUE, olds[d.subject])]))
            return ops
        ops: list[Op] = []
        for b in moves:
            ops.append(Op(Code.COPY_HOMES if b.dup else Code.MOVE_HOMES,
                          aux=self.operand(b.target), flags=self.operand(span_source(b).name)))
        owners: dict[str, int | None] = {}
        for d in spent:
            if d.subject in moved:
                continue
            if low.is_vector(d.subject):
                # Spent after the bindings, as rop_cgen does (ARGS_SPEND)
                continue
            if low.is_span_operand(d.subject):
                if stored:
                    return [self.unsupported("a publish that stores items and spends a span")]
                ops.append(Op(Code.TAKE_HOMES, aux=self.operand(d.subject)))
                continue
            if d.subject in low.acquired:
                owners[d.subject] = None
                continue
            if low.is_local(d.subject):
                owners[d.subject] = None
                continue
            h = self.operand(d.subject)
            if facts.uncounted(d.subject):
                owners[d.subject] = None
                ops.append(Op(Code.HOME_CLEAR, aux=h))
                continue
            k = self.temp("WORD")
            self.tpl.owned[k] = 1
            owners[d.subject] = k
            ops.append(Op(Code.HOME_TAKE, dst=k, aux=h, rep="WORD"))
        olds: dict[str, int] = {}
        for d in s_debts:
            if d.kind is not DebtKind.old or low.is_vacant(d.subject) or d.subject in stored:
                continue
            k = self.temp("WORD")
            self.tpl.owned[k] = 1
            olds[d.subject] = k
            ops.append(Op(Code.HOME_OLD, dst=k, aux=self.operand(d.subject), rep="WORD"))
        consumed_spent: set[str] = set()
        for target, value in stored.items():
            pargs = [self.arg(value)]
            for d in s_debts:
                if (d.kind is DebtKind.spent and d.subject not in moved and
                        d.subject not in consumed_spent and
                        owners.get(d.subject) is not None):
                    pargs.append((Arg.VALUE, owners[d.subject]))
                    consumed_spent.add(d.subject)
                    break
            ops.append(Op(Code.PUBLISH_ITEMS, args=pargs,
                          aux=self.operand(target)))
        for b in s.bindings:
            if b.owners or b.vector:
                continue
            v = (Arg.NULL, 0) if isinstance(b.value, Null) else self.arg(b.value)
            ops.append(Op(Code.HOME_WRITE, args=[v], aux=self.operand(b.target)))
        ops.append(Op(Code.POINT, aux=self.pool.string(s.point)))
        # The home a binding now holds is not an argument the call spends
        scalar = [b for b in s.bindings if not b.vector]
        kept = (self.operand(scalar[0].target) if len(s.bindings) == 1 and scalar
                else NO_VALUE)
        for d in s_debts:
            if d.kind is DebtKind.spent and low.is_vector(d.subject):
                ops.append(Op(Code.ARGS_SPEND, aux=kept))
            elif d.kind is DebtKind.owned:
                ops.append(Op(Code.CLOSE, args=[self.arg(Name(d.subject))]))
            elif d.kind is DebtKind.spent and low.is_span_operand(d.subject):
                ops.append(Op(Code.CLOSE_ITEMS, aux=self.operand(d.subject)))
            elif (d.kind is DebtKind.spent and d.subject not in consumed_spent and
                  owners.get(d.subject) is not None):
                ops.append(Op(Code.CLOSE, args=[(Arg.VALUE, owners[d.subject])]))
            elif d.kind is DebtKind.old and d.subject in olds:
                ops.append(Op(Code.CLOSE, args=[(Arg.VALUE, olds[d.subject])]))
            elif d.kind is DebtKind.old and d.subject in stored:
                ops.append(Op(Code.CLOSE_ITEMS, aux=self.operand(d.subject)))
        return ops

    # Terminators

    def edge(self, e: Edge, payload: int = 0, implicit: bool = False) -> int:
        if e.target is None:
            block, args = NO_BLOCK, []
        else:
            block = self.block_index[e.target.label]
            args = [self.arg(a) for a in e.target.args]
        resume = 1 if e.label is not None and e.label.resume is Resume.post_action else 0
        trail = self.trails.get((self.cur, e.case), NO_TRAIL)
        freq = FREQ[e.freq or Freq.normal]
        if e.target is not None and e.target.label in self.fg.cold_gotos:
            freq = FREQ[Freq.cold]
        k = len(self.tpl.edges)
        self.tpl.edges.append(TplEdge(block, args, freq, resume, trail,
                                      int(self.exits_of(e)), implicit))
        return k

    def goto_edge(self, t: Target) -> int:
        k = len(self.tpl.edges)
        self.tpl.edges.append(TplEdge(self.block_index[t.label], [self.arg(a) for a in t.args],
                                      0, 0, NO_TRAIL, 0))
        return k

    def exits_of(self, e: Edge) -> Exits:
        if e.target is None:
            return Exits.MISS
        out = Exits(0)
        seen, todo = set(), [e.target]
        while todo:
            target = todo.pop()
            if self.fails_check(target):
                out |= Exits.MISS
                continue
            lab = target.label
            if lab in seen:
                continue
            seen.add(lab)
            t = self.term_of(lab)
            if isinstance(t, Exit):
                out |= self.exit_kind(t)[0]
            for x in term_edges(t):
                if x.target is None:
                    out |= Exits.MISS
            todo.extend([t.target] if isinstance(t, Goto) else
                        [x.target for x in term_edges(t) if x.target is not None])
        return out

    def fails_check(self, target: Target) -> bool:
        """Whether a jump to target passes false to the cf.Check that the
        block starts with: a macro's `cf.Exit false` before its caller's
        check, which misses"""
        b = self.fg.blocks[target.label]
        if not b.stmts or not isinstance(b.stmts[0], Guard):
            return False
        cond = b.stmts[0].cond
        for p, a in zip(b.params, target.args):
            if isinstance(cond, Name) and p.name == cond.name:
                return isinstance(a, BoolLit) and not a.value
        return False

    def term_of(self, label: str):
        t = self.fg.blocks[label].term
        if label in self.ticks:
            # The cold case (due) misses: the word runs again in the
            # interpreter, which samples
            return CallTerm(t.callee, t.args, tuple(
                Edge(e.case, None, e.span, Freq.cold) if e.freq is Freq.cold else e
                for e in t.edges), t.span)
        return t

    def exit_kind(self, t: Exit) -> tuple[Exits, int]:
        if t.kind == "next":
            return Exits.NEXT, 0
        if t.kind == rop_model_miss():
            return Exits.MISS, 0
        if (len(t.args) == 1 and isinstance(t.args[0], Name)
                and t.args[0].name in self.low.placements
                and self.low.placements[t.args[0].name].kind is FieldKind.target):
            return Exits.TARGET, 1
        if t.kind == "raise":
            return Exits.OTHER, EXIT_RAISE
        if t.kind == "redirect":
            return Exits.OTHER, EXIT_REDIRECT
        if t.kind == "enter" and len(t.args) == 1:
            return Exits.OTHER, EXIT_ENTER
        if t.kind == "return" and len(t.args) == 2:
            return Exits.OTHER, EXIT_RETURN
        return Exits.OTHER, 2

    def lower_term(self, label: str) -> list[Op]:
        t = self.term_of(label)
        if isinstance(t, Goto):
            return [Op(Code.GOTO, aux=self.goto_edge(t.target))]
        if isinstance(t, Branch):
            a = self.edge(t.if_true)
            self.edge(t.if_false)
            return [Op(Code.BRANCH, args=[self.arg(t.cond)], aux=a)]
        if isinstance(t, CallTerm):
            x = self.program.externs.get(t.callee)
            if x is None:
                return [self.unsupported(f"{t.callee} has no row")]
            op = self.row_op(Code.CASES, x, t.args, NO_VALUE, "NONE")
            if op.code is Code.UNSUPPORTED:
                return [op]
            edges = {e.case: e for e in t.edges}
            names = ([c.name for c in x.result.cases] if isinstance(x.result, Cases)
                     else [rop_model_result()])
            first = len(self.tpl.edges)
            kinds = result_kinds(x)
            for n in names:
                self.edge(edges[n], implicit=n == ALLOC_FAILED)
                e = edges[n]
                if e.target is not None and n in kinds:
                    b = self.tpl.blocks[self.block_index[e.target.label]]
                    if len(b.params) > len(e.target.args):
                        self.tpl.kinds[b.params[0]] = kinds[n]
            if ALLOC_FAILED in edges and ALLOC_FAILED not in names:
                self.edge(edges[ALLOC_FAILED], implicit=True)
            op.aux = first
            op.flags = len(self.tpl.edges) - first
            return [op]
        if isinstance(t, Exit):
            if t.kind == rop_model_miss():
                return [Op(Code.MISS)]
            kind, aux = self.exit_kind(t)
            args = [self.arg(t.args[0])] if aux == 1 else []
            if aux in (EXIT_ENTER, EXIT_RETURN):
                args = [self.arg(a) for a in t.args]
            if aux == EXIT_ENTER and t.complete is not None:
                # The callee's result waits in the frame's discard slot for
                # the completion arm, which the template of the word names
                defs = self.program.points[t.resume].defs if t.resume else ()
                if defs:
                    return [self.unsupported("a completing enter whose resume point defines a home")]
                self.tpl.completion = t.complete
            elif aux == EXIT_ENTER:
                # The home the callee's result goes to: the resume point's
                # definition (rop_cgen.resume_slot)
                defs = self.program.points[t.resume].defs if t.resume else ()
                if len(defs) != 1:
                    return [self.unsupported("an enter whose resume point defines no home")]
                args.append((Arg.HOME, self.operand(defs[0])))
            if aux == EXIT_RAISE:
                # The error entry's checkpoint, as PROCESS_ERROR_AT names it;
                # its ingress, RAISE, is 0 (_PyIR_ERROR_ENTRY)
                point = t.args[0]
                assert isinstance(point, Name)
                left = self.program.points[point.name].pc is PcRole.left
                args = [self.const(str(self.low.points[point.name])),
                        self.const("1" if left else "0")]
            op = Op(Code.EXIT, args=args, aux=aux)
            if aux in (2, EXIT_ENTER, EXIT_RETURN):
                op.flags = self.pool.string(f"the exit {t.kind}")
            return [op]
        return [self.unsupported(f"the terminator {type(t).__name__}")]

    # The template

    def member_condition(self) -> None:
        arm = self.arm
        if arm.member is None:
            return
        for ms in self.program.member_sets.values():
            if ms.arms.get(arm.member) is not None and (
                    arm.name == ms.arms[arm.member]
                    or arm.name.startswith(ms.arms[arm.member] + "_")):
                self.tpl.member = self.operand(ms.operand)
                self.tpl.member_value = self.pool.const(
                    f"(int64_t)({rop_check.enum_c_name(ms.enum, arm.member)})")
                return

    def build(self) -> Template:
        tpl = self.tpl
        try:
            self.member_condition()
        except (Untraceable, Unsupported):
            pass
        labels = self.reachable()
        for i, label in enumerate(labels):
            self.block_index[label] = i
        # Whether the arm calls Python, whatever else stops its template:
        # the recorder logs such a word's callee as frame events (§6.6)
        for label in labels:
            names = [st.value.callee for st in self.fg.blocks[label].stmts if isinstance(st, Let)]
            t = self.term_of(label)
            if isinstance(t, CallTerm):
                names.append(t.callee)
            for name in names:
                if name == rop_check.FRAME_ALLOCATE:
                    # The callee's frame, which the word enters
                    tpl.calls = True
                x = self.program.externs.get(name)
                if x is not None and (x.contract.effect_set & {Effect.runs_python,
                                                               Effect.switches_frame}
                                      or rop_jit_ops.row_new_frame(x)):
                    # A binder's frame (push_plan) is entered too
                    tpl.calls = True
        for label in labels:
            b = self.fg.blocks[label]
            params = [self.value(p.name, p.type) for p in b.params]
            tpl.blocks.append(TplBlock(label, params, []))
        try:
            acquired_in = acquired_on_entry(self.program, self.fg.blocks)
        except Unsupported:
            acquired_in = {}
        for label in labels:
            self.cur = label
            self.low.acquired = set(acquired_in.get(label, ()))
            b = self.fg.blocks[label]
            operands = {p.name: p.type for p in self.low.family.params}
            self.spent_retire_pairs = find_spent_retire_pairs(
                self.fg.blocks, b, operands,
                lambda n: self.low.is_span_operand(n) or self.low.is_vector(n))
            self.spent_retire_pending = {}
            loc = self.loc(label)
            ops: list[Op] = []
            for i, st in enumerate(b.stmts):
                try:
                    if isinstance(st, Let):
                        new = self.lower_let(st, label, i)
                    elif isinstance(st, Guard):
                        new = [Op(Code.CHECK, args=[self.arg(st.cond)])]
                        self.checks[(label, i)] = new[0].args[0]
                    elif isinstance(st, Publish):
                        new = self.lower_publish(st, label, i)
                    elif isinstance(st, Each):
                        new = [self.unsupported("cf.Each")]
                    else:
                        new = [self.unsupported(type(st).__name__)]
                except (Untraceable, Unsupported) as e:
                    new = [self.unsupported(str(e))]
                for op in new:
                    op.loc = loc
                ops.extend(new)
                if isinstance(st, Let) and new and new[-1].code is Code.OP:
                    self.note_row(new[-1], label, i, st.value.callee, st.value.args)
            try:
                term = self.lower_term(label)
            except (Untraceable, Unsupported) as e:
                term = [self.unsupported(str(e))]
            t = self.term_of(label)
            if term and term[-1].code is Code.CASES and isinstance(t, CallTerm):
                self.note_row(term[-1], label, len(b.stmts), t.callee, t.args)
            for op in term:
                op.loc = loc
            ops.extend(term)
            tpl.blocks[self.block_index[label]].ops = ops
        self.find_witnesses()
        return tpl

    # Witnesses (jit.md 3.2): the check that establishes each requirement
    # of a row that no value's facts state

    def note_row(self, op: Op, label: str, index: int, callee: str, args) -> None:
        x = self.program.externs.get(callee)
        if x is None or op.op != rop_jit_ops.op_id(x.name):
            return
        facts = [f for f in x.contract.requires if f.fact not in rop_jit_ops.FACTS]
        if facts:
            self.witnessed_rows.append((op, label, index, x, tuple(args)))

    def find_witnesses(self) -> None:
        """For each witnessed requirement of a row, the check that
        establishes it: walking back from the row along the flat graph's
        dominating points (one predecessor at a time), the statement or
        edge after which the verifier first proves the fact of the row's
        operands.  A cf.Check gives its Bool, true; a cf.Branch's edge its
        condition and the edge's truth; a multi-case CallTerm edge its
        CASES template op and case index.  Anything else (a select item, a
        join) is no witness the trace can carry."""
        if not self.witnessed_rows:
            return
        preds: dict[str, list[str]] = {}
        for lab in self.block_index:
            for succ in successors(self.term_of(lab)):
                preds.setdefault(succ, []).append(lab)
        index = {}
        for b in self.tpl.blocks:
            for op in b.ops:
                index[id(op)] = len(index)
        for op, label, at, x, args in self.witnessed_rows:
            names = {p.name: a.name for p, a in zip(x.params, args) if isinstance(a, Name)}
            for f in x.contract.requires:
                if f.fact in rop_jit_ops.FACTS:
                    continue
                text = f"{x.name}: requires {rop_jit_ops.fact_text(f)}"
                if not all(s in names for s in f.subjects):
                    self.tpl.unwitnessed.append(f"{text}, of a value that is not a name")
                    continue
                found = self.witness_of(f, [names[s] for s in f.subjects], label, at, preds, index)
                if found is None:
                    self.tpl.unwitnessed.append(f"{text} at ^{label}: no check in the arm "
                                                "establishes it")
                    continue
                self.tpl.witnesses.append((index[id(op)], found[0], found[1], found[2]))

    def witness_of(self, f, subjects: list[str], label: str, at: int,
                   preds: Mapping[str, list[str]],
                   index: Mapping[int, int]) -> tuple[tuple[Arg, int], int, int] | None:
        pf_at = self.fg.facts_at((label, (at,)))
        canon_at = tuple(pf_at.canonical(s) for s in subjects)

        def holds(lab: str, j: int) -> bool:
            pf = self.fg.facts_at((lab, (j,)))
            return (FactT(f.fact, f.type_arg,
                          tuple(pf.canonical(s) for s in subjects)) in pf.facts
                    or FactT(f.fact, f.type_arg,
                             tuple(pf.canonical(s) for s in canon_at)) in pf.facts)

        if not holds(label, at):
            return None
        lab, j = label, at
        while True:
            for k in range(j - 1, -1, -1):
                if not holds(lab, k):
                    check = self.checks.get((lab, k))
                    return None if check is None else (check, 1, 0)
            ps = preds.get(lab, [])
            if len(ps) != 1:
                return None
            p = ps[0]
            n = len(self.fg.blocks[p].stmts)
            if not holds(p, n):
                t = self.term_of(p)
                if isinstance(t, Branch):
                    if t.if_true.target is None or t.if_false.target is None or \
                            t.if_true.target.label == t.if_false.target.label:
                        return None
                    return (self.arg(t.cond), int(t.if_true.target.label == lab), 0)
                if isinstance(t, CallTerm):
                    pb = self.tpl.blocks[self.block_index[p]]
                    if not pb.ops:
                        return None
                    term_op = pb.ops[-1]
                    if term_op.code is not Code.CASES or term_op.flags <= 1:
                        return None
                    target_blk = self.block_index[lab]
                    matches = [ci for ci in range(term_op.flags)
                               if self.tpl.edges[term_op.aux + ci].block == target_blk]
                    if len(matches) != 1:
                        return None
                    return ((Arg.VALUE, index[id(term_op)]), matches[0], 1)
                return None
            lab, j = p, n

    def reachable(self) -> list[str]:
        seen: set[str] = set()
        out: list[str] = []
        todo = ["entry"]
        while todo:
            lab = todo.pop()
            if lab in seen:
                continue
            seen.add(lab)
            out.append(lab)
            todo.extend(reversed(successors(self.term_of(lab))))
        order = {lab: i for i, lab in enumerate(self.fg.order)}
        return sorted(out, key=lambda lab: order.get(lab, len(order)))


def rop_model_miss() -> str:
    from rop_model import MISS
    return MISS


def rop_model_result() -> str:
    from rop_model import RESULT_CASE
    return RESULT_CASE


# Traceability and the log contract

def hot_blocks(tpl: Template) -> list[int]:
    """The blocks reachable from the entry along edges that are neither
    cold nor a miss"""
    seen, todo = set(), [0]
    while todo:
        b = todo.pop()
        if b in seen or b == NO_BLOCK:
            continue
        seen.add(b)
        term = tpl.blocks[b].ops[-1]
        for e in term_edges_of(tpl, term):
            if e.freq != FREQ[Freq.cold] and e.block != NO_BLOCK:
                todo.append(e.block)
    return sorted(seen)


def term_edges_of(tpl: Template, op: Op) -> list[TplEdge]:
    if op.code is Code.GOTO:
        return [tpl.edges[op.aux]]
    if op.code is Code.BRANCH:
        return tpl.edges[op.aux:op.aux + 2]
    if op.code is Code.CASES:
        return tpl.edges[op.aux:op.aux + op.flags]
    return []


@dataclass
class ContractInput:
    program: Program
    logged: frozenset[int]            # the positions of the logged operands
    tests: Mapping[str, tuple]        # op id -> its test facts, of a row declared `decides`
    pure: frozenset[str]              # op ids that fold on constants
    python: frozenset[str] = frozenset()  # op ids of rows that run Python, poll or bind a frame
    calls: frozenset[str] = frozenset()   # op ids of the rows the backend calls
    constant: frozenset[str] = frozenset()  # op ids whose mandatory rule always answers a constant


def static_values(tpl: Template, inp: ContractInput) -> set[int]:
    """The values that depend only on constants, immediates and feedback:
    folding settles a branch on one of them"""
    static: set[int] = set()

    def is_static(a: tuple[Arg, int]) -> bool:
        kind, k = a
        if kind is Arg.VALUE:
            return k in static
        # The word's address is a constant of the trace: a test of the word
        # (frame.HasSelf) folds
        return kind in (Arg.CONST, Arg.IMM, Arg.TARGET, Arg.FB, Arg.NULL, Arg.NOINDEX,
                        Arg.SITE, Arg.NEXT, Arg.NAME)

    changed = True
    while changed:
        changed = False
        for b in tpl.blocks:
            for op in b.ops:
                if op.dst == NO_VALUE or op.dst in static:
                    continue
                ok = False
                if op.code in (Code.CONST, Code.VIEW, Code.RECIPE, Code.FB_LOAD, Code.COUNT,
                               Code.SLOT, Code.DISCARD):
                    ok = all(is_static(a) for a in op.args)
                elif op.code is Code.OP and op.op in inp.pure:
                    ok = all(is_static(a) for a in op.args)
                if ok:
                    static.add(op.dst)
                    changed = True
        for bi, b in enumerate(tpl.blocks):
            for i, p in enumerate(b.params):
                if p in static:
                    continue
                ins = incoming(tpl, bi, i)
                if ins and all(is_static(a) for _, a in ins):
                    static.add(p)
                    changed = True
    return static


def incoming(tpl: Template, block: int, index: int) -> list[tuple[TplEdge, tuple[Arg, int]]]:
    out = []
    for b in tpl.blocks:
        term = b.ops[-1]
        for e in term_edges_of(tpl, term):
            if e.block != block:
                continue
            npayload = len(tpl.blocks[block].params) - len(e.args)
            if index < npayload:
                out.append((e, (Arg.VALUE, -1)))
            else:
                out.append((e, e.args[index - npayload]))
    return out


def roots(tpl: Template) -> dict[int, int]:
    """The home operand each value is a use or a view of"""
    out: dict[int, int] = {}
    changed = True
    while changed:
        changed = False
        for b in tpl.blocks:
            for op in b.ops:
                if op.dst == NO_VALUE or op.dst in out:
                    continue
                if op.code is Code.USE:
                    out[op.dst] = tpl.operands[op.aux].position
                    changed = True
                elif op.code is Code.VIEW or (op.code is Code.OP and op.op == rop_jit_ops.op_id(
                        "val.AsObject")):
                    a = op.args[0]
                    if a[0] is Arg.VALUE and a[1] in out:
                        out[op.dst] = out[a[1]]
                        changed = True
    return out


def definitions(tpl: Template) -> dict[int, Op]:
    return {op.dst: op for b in tpl.blocks for op in b.ops if op.dst != NO_VALUE}


def folds(term: Op, static: set[int], inp: ContractInput) -> bool:
    """Whether folding settles the branch or case terminator term"""
    if term.code is Code.BRANCH:
        return term.args[0][0] is not Arg.VALUE or term.args[0][1] in static
    return term.code is Code.CASES and term.op in inp.pure and all(
        a[0] is not Arg.VALUE or a[1] in static for a in term.args)


def value_keys(tpl: Template) -> dict[int, tuple]:
    """Each value's structure: its op and its operands' structures, so that
    two computations of one test from the same operands are equal"""
    defs = definitions(tpl)
    # A block parameter that every edge into its block binds to one value
    # (a macro's result) is that value
    bound: dict[int, set] = {}
    for b in tpl.blocks:
        for e in term_edges_of(tpl, b.ops[-1]) if b.ops else ():
            if e.block == NO_BLOCK:
                continue
            params = tpl.blocks[e.block].params
            for p, a in zip(params[len(params) - len(e.args):], e.args):
                bound.setdefault(p, set()).add(a)
    keys: dict[int, tuple] = {}

    def key(v: int, depth: int = 0) -> tuple:
        if v in keys:
            return keys[v]
        src = bound.get(v)
        if v not in defs and src is not None and len(src) == 1 and depth < 32:
            a = next(iter(src))
            if a[0] is Arg.VALUE:
                keys[v] = key(a[1], depth + 1)
                return keys[v]
        op = defs.get(v)
        if op is None or depth > 32 or op.code not in (Code.OP, Code.USE, Code.VIEW,
                                                        Code.FB_LOAD, Code.CONST):
            k = ("value", v)
        else:
            k = (op.code, op.op, op.aux, tuple(
                key(a[1], depth + 1) if a[0] is Arg.VALUE else a for a in op.args))
        keys[v] = k
        return k
    for v in (*defs, *bound):
        key(v)
    return keys


def dominators(tpl: Template, blocks: list[int]) -> dict[int, set[int]]:
    """The hot blocks that dominate each hot block, itself included"""
    preds: dict[int, set[int]] = {b: set() for b in blocks}
    for b in blocks:
        for e in term_edges_of(tpl, tpl.blocks[b].ops[-1]):
            if e.block in preds:
                preds[e.block].add(b)
    dom = {b: set(blocks) for b in blocks}
    dom[0] = {0}
    changed = True
    while changed:
        changed = False
        for b in blocks:
            if b == 0:
                continue
            new = set.intersection(*(dom[p] for p in preds[b])) if preds[b] else set()
            new = new | {b}
            if new != dom[b]:
                dom[b], changed = new, True
    return dom


def checked_tests(tpl: Template, blocks: list[int], keys: dict[int, tuple]
                  ) -> dict[int, set[tuple]]:
    """The structures of the conditions that the trace has guarded before
    each hot block's terminator: a cf.Check made one true in the block or
    one that dominates it, or a branch on one chose an edge in a block that
    strictly dominates it.  The compiler's guard rule settles a branch on
    one of them"""
    own = {b: {keys[op.args[0][1]] for op in tpl.blocks[b].ops
               if op.code is Code.CHECK and op.args[0][0] is Arg.VALUE
               and op.args[0][1] in keys} for b in blocks}
    branched: dict[int, set[tuple]] = {}
    for b in blocks:
        term = tpl.blocks[b].ops[-1]
        if term.code is Code.BRANCH and term.args[0][0] is Arg.VALUE \
                and term.args[0][1] in keys:
            branched[b] = {keys[term.args[0][1]]}
    dom = dominators(tpl, blocks)
    return {b: set().union(*(own[d] for d in dom[b]),
                           *(branched.get(d, set()) for d in dom[b] if d != b))
            for b in blocks}


def check_contract(tpl: Template, inp: ContractInput) -> str | None:
    """Declare what settles each edge of the template's hot paths (Settle,
    on the edge), or say why one is not settled: the log contract"""
    static = static_values(tpl, inp)
    root = roots(tpl)
    defs = definitions(tpl)
    hot = hot_blocks(tpl)
    keys = value_keys(tpl)
    checked = checked_tests(tpl, hot, keys)
    for b in hot:
        term = tpl.blocks[b].ops[-1]
        if term.code not in (Code.BRANCH, Code.CASES):
            continue
        edges = term_edges_of(tpl, term)
        source = settle_source(tpl, term, edges, b, inp, static, root, defs, keys, checked)
        if source is Settle.NONE:
            return f"the case edge at ^{tpl.blocks[b].label} is not settled by the log"
        for e in edges:
            e.settle = source
    return None


def settle_source(tpl, term, edges, b, inp, static, root, defs, keys, checked) -> Settle:
    """What settles the edges of hot terminator term in block b"""
    # An edge whose every path misses is not the logged path of a word
    # that went on: the trace guards against it
    live = [e for e in edges if e.freq != FREQ[Freq.cold] and e.block != NO_BLOCK
            and not e.implicit and e.exits != int(Exits.MISS)]
    if len(live) < 2:
        return Settle.LIVE
    if folds(term, static, inp):
        return Settle.FOLD
    if term.code is Code.BRANCH and term.args[0][0] is Arg.VALUE:
        # A test that a mandatory rule answers with a constant, whatever its
        # operands: the emitter's fold takes the edge (rules.rop `constant`)
        answer = defs.get(term.args[0][1])
        if answer is not None and answer.code is Code.OP and answer.op in inp.constant:
            return Settle.FOLD
    if all(e.trail != NO_TRAIL for e in live):
        return Settle.TRAIL
    if term.code is Code.BRANCH and term.args[0][0] is Arg.VALUE and \
            keys.get(term.args[0][1]) in checked[b]:
        # A test that a check before it made true: the guard rule's
        return Settle.CHECKED
    sets = [e.exits & ~int(Exits.MISS) for e in live]
    if all(s and s & t == 0 for i, s in enumerate(sets) for t in sets[i + 1:]):
        return Settle.EXIT
    # A test whose declared facts decide it, of operands the log records:
    # necessary facts alone would choose a path that may exit every time
    if term.code is Code.BRANCH and term.args[0][0] is Arg.VALUE and \
            type_tested(tpl, term.args[0][1], defs, root, inp):
        return Settle.FACTS
    cond = defs.get(term.args[0][1]) if term.code is Code.BRANCH else term
    if cond is not None and cond.code in (Code.OP, Code.CASES) and cond.op in inp.tests:
        facts = inp.tests[cond.op]
        subjects = [cond.args[i] for _, i, _ in facts if i < len(cond.args)]
        if facts and all(a[0] is Arg.VALUE and root.get(a[1]) in inp.logged
                         for a in subjects):
            return Settle.FACTS
    return Settle.NONE


def type_tested(tpl: Template, v: int, defs: dict[int, Op], root: dict[int, int],
                inp: ContractInput) -> bool:
    """Whether Bool v is a type test of a logged operand (an exact-type test
    macro's result: `arith.Eq` of the operand's Object.type and a constant
    type), or false where the macro found no object: the logged type decides
    it (trace_expand.c logged_test)"""
    eq, load = rop_jit_ops.op_id("arith.Eq"), rop_jit_ops.op_id("obj.LoadField")
    sources = {(Arg.VALUE, v)}
    if v not in defs:
        # A macro's result: the values that the edges into its block bind
        sources = set()
        for b in tpl.blocks:
            for e in term_edges_of(tpl, b.ops[-1]) if b.ops else ():
                if e.block == NO_BLOCK:
                    continue
                params = tpl.blocks[e.block].params
                for p, a in zip(params[len(params) - len(e.args):], e.args):
                    if p == v:
                        sources.add(a)
        if not sources:
            return False
    tested = False
    for kind, x in sources:
        if kind is Arg.CONST:
            continue
        op = defs.get(x) if kind is Arg.VALUE else None
        if op is None or op.code is not Code.OP or op.op != eq:
            return False
        (k0, a), (k1, c) = op.args[0], op.args[1]
        field = defs.get(a) if k0 is Arg.VALUE else None
        const = defs.get(c) if k1 is Arg.VALUE else None
        if (field is None or field.op != load or field.aux != "_PyJIT_FIELD_Object_type"
                or const is None or const.code is not Code.CONST
                or field.args[0][0] is not Arg.VALUE
                or root.get(field.args[0][1]) not in inp.logged):
            return False
        tested = True
    return tested


def after_python(tpl: Template, inp: ContractInput) -> set[int]:
    """The blocks a row that runs Python, polls or binds a frame (a
    push_plan, whose failure follows its closes) may precede: their
    post-action edges leave the trace through a continuation, which runs the
    rest of the template in the exit (jit.md 6.5, Python/trace_expand.c)"""
    todo = []
    for i, b in enumerate(tpl.blocks):
        for op in b.ops:
            if op.code is Code.OP and op.op in inp.python:
                todo.append(i)
            elif op.code is Code.CASES and op.op in inp.python:
                todo.extend(e.block for e in term_edges_of(tpl, op))
    seen: set[int] = set()
    while todo:
        b = todo.pop()
        if b in seen or b == NO_BLOCK:
            continue
        seen.add(b)
        todo.extend(e.block for e in term_edges_of(tpl, tpl.blocks[b].ops[-1]))
    return seen


def check_traceable(tpl: Template, inp: ContractInput, strings: Mapping[int, str]) -> str | None:
    python = after_python(tpl, inp)
    static = static_values(tpl, inp)
    for b in hot_blocks(tpl):
        for op in tpl.blocks[b].ops:
            if op.code is Code.UNSUPPORTED:
                return strings[op.aux]
            if op.code is Code.EXIT and op.aux == 2:
                return strings[op.flags]
        term = tpl.blocks[b].ops[-1]
        # A call's cases, and every edge after Python, leave through a
        # continuation (Python/trace_expand.c expand_cases)
        from_python = b in python or (term.code is Code.CASES and
                                      term.op in inp.python | inp.calls)
        # A cold post-action edge needs a path out of line, unless folding
        # settles its terminator (the GIL build's obj.Lock is the constant 1)
        if folds(term, static, inp):
            continue
        for e in term_edges_of(tpl, term):
            # A completion runs after its callee returned: every edge of it
            # is a post-action one, and its exit resumes the completion
            if (e.freq == FREQ[Freq.cold] and e.resume and not e.implicit
                    and e.block != NO_BLOCK and not from_python and not tpl.tail):
                return (f"a cold post-action edge at ^{tpl.blocks[b].label} needs an "
                        "out-of-line path")
    return check_contract(tpl, inp)


# Inputs from the declarations

def test_facts(entries) -> dict[str, tuple]:
    """For each op declared `test(...) decides`, its facts
    (rop_jit_ops.test_facts): what settles a branch on it from the log"""
    return {rop_jit_ops.op_id(e.name): e.tests for e in entries
            if e.tests and e.tests_decide}


def pure_ops(program: Program, table) -> frozenset[str]:
    """The ops that fold when every operand is a constant: the op table's
    pure column (jit.md 3.7's pure rule), which the log compiler reads"""
    return frozenset(rop_jit_ops.op_id(n) for n, e in table.items() if e.pure)


def kind_guards(program: Program, table) -> dict[str, tuple[str, int]]:
    """The row a kind guard uses for each tag class, and its arity: a row
    whose facts decide it, so that the guard passes on every word of the
    class"""
    out = {}
    for tag, fact in KIND_GUARD_FACTS:
        best = None
        for x in program.externs.values():
            name = x.name
            if (not x.test_decides or name not in table
                    or table[name].lowering is not rop_jit_ops.Lowering.MACHINE):
                continue
            wired = [p.name for p in rop_jit_ops.wired_params(x)]
            if sorted(f.subjects[0] for f in x.test if f.fact == fact) != sorted(wired) or \
                    any(f.fact != fact for f in x.test):
                continue
            if best is None or len(wired) < best[1]:
                best = (rop_jit_ops.op_id(name), len(wired))
        # A tag class with no such row is not guarded at a first read
        out[tag] = best or ("0", 0)
    return out


def build_all(products) -> tuple[list[Template], Pool, dict]:
    program: Program = products.program
    entries, _, _ = rop_jit_ops.table(program)
    table = {e.name: e for e in entries}
    pool = Pool()
    tests = test_facts(entries)
    pure = pure_ops(program, table)
    python = frozenset(rop_jit_ops.op_id(n) for n, e in table.items()
                       if e.effects & {Effect.runs_python, Effect.polls} or
                       e.new_frame and n != rop_check.FRAME_ALLOCATE)
    calls = frozenset(rop_jit_ops.op_id(n) for n, e in table.items()
                      if e.lowering is rop_jit_ops.Lowering.CALL)
    out: list[Template] = []
    constant = frozenset(rop_jit_ops.op_id(r.selector) for r in rop_rules.rules_of(program)
                         if isinstance(r, EngineRule) and r.constant is not None)
    inp = ContractInput(program, frozenset(), tests, pure, python, calls, constant)

    def build(arm: Arm, built: Arm, tail: bool = False) -> Template:
        """The template of built, which is arm or its binding variant; tail:
        a completion arm's"""
        tpl = Builder(products, table, pool, built).build()
        tpl.tail = tail
        tpl.backedge = Select.interruptible in arm.select
        low = (products.lowered[arm.name] if arm.name in products.lowered
               else products.completions[arm.name])
        # A completion's words are its site's, which it decodes
        tpl.size = (1 + low.words if low.payload is None and low.spans is None
                    and arm.completion is None else 0)
        logged = frozenset(o.position for o in rop_record.logged_operands(program, arm))
        if arm.observes:
            tpl.reason = "an observer arm"
        elif tpl.backedge:
            # A loop's backedge closes the trace: its poll is trace.PollGuard
            # and its counter belongs to the copy (jit.md §6.4, §6.12), so
            # its template is not expanded
            tpl.reason = ""
        else:
            strings = {v: k for k, v in pool.strings.items()}
            why = check_traceable(tpl, replace(inp, logged=logged), strings)
            tpl.reason = why or ""
        tpl.traceable = not tpl.reason
        if tpl.traceable and tpl.unwitnessed:
            raise rop_jit_ops.ContractError("; ".join(tpl.unwitnessed))
        return tpl

    for name in products.lowered:
        arm = program.arms[name]
        tpl = build(arm, arm)
        if arm.inlines and not (tpl.traceable and tpl.enters):
            # The trace compiler expands an inlined call's own template,
            # which pushes and enters the callee
            why = "it does not enter a frame" if tpl.traceable else (
                f"its template is not traceable ({tpl.reason})")
            raise rop_jit_ops.ContractError(f"{arm.name}: declared inlines, but {why}")
        tpl.candidates = [f"ROP_HANDLER_{c.replace('.', '_')}"
                          for c in rop_record.candidate_arms(program, arm, products.lowered)]
        out.append(tpl)
    # Each bound arm's template for each binding of its arity: the arm with
    # the binding macro in place of its call.Bound<n>
    variants = []
    for name in products.lowered:
        arm = program.arms[name]
        for b in program.bound:
            variant = rop_bind.bound_variant(arm, b)
            if variant is None:
                continue
            tpl = build(arm, variant)
            tpl.arm = f"{arm.name}.{b.bind.function}"
            tpl.binding = b.index
            tpl.index = len(variants)
            variants.append(tpl)
    # The plain completion arms' templates, which the compiler expands where
    # a callee returns into the word that entered it
    tails = {}
    for name in products.completions:
        arm = program.completions[name]
        if arm.observes:
            continue
        tpl = build(arm, arm, tail=True)
        tpl.index = len(variants) + len(tails)
        tails[name] = tpl
    for tpl in out:
        if tpl.completion != "0":
            done = tails.get(tpl.completion)
            if done is None:
                raise rop_jit_ops.ContractError(
                    f"{tpl.arm}: completes at {tpl.completion}, which has no template")
            if not done.traceable and tpl.traceable:
                tpl.traceable = False
                tpl.reason = f"its completion is not traceable ({done.reason})"
            tpl.completion = f"ROP_NUM_ARMS + {done.index}"
    # A candidate's admission facts, which the log compiler checks against
    # the generic word's logged facts
    named = {c for t in out for c in t.candidates}
    out += variants + list(tails.values())
    for tpl in out:
        if tpl.binding is not None or tpl.tail:
            continue
        if f"ROP_HANDLER_{tpl.arm.replace('.', '_')}" not in named:
            continue
        arm = program.arms[tpl.arm]
        # A generic word's log holds the generic arm's case trail, never a
        # candidate's: a candidate that settles an edge from the trail is
        # not selectable by facts
        tpl.decided = (admission_decided(program, arm)
                       and all(e.settle is not Settle.TRAIL for e in tpl.edges))
        for fact, ty, position in rop_record.admission_facts(program, arm):
            if fact in LOGGED_FACTS:
                tpl.admits.append((rop_jit_ops.FACTS[fact], position,
                                   ty.value if ty is not None else None, 0, 0))
        for g, alternatives in enumerate(admission_alternatives(program, arm) or (), 1):
            for k, facts in enumerate(alternatives):
                tpl.admits.extend((rop_jit_ops.FACTS[fact], position,
                                   ty.value if ty is not None else None, g, k)
                                  for fact, ty, position in facts)
    info = {"tests": tests, "pure": pure, "kind_guards": kind_guards(program, table)}
    return out, pool, info


def admission_decided(program: Program, arm: Arm) -> bool:
    """Whether a candidate's admission is decided by declared facts (jit.md
    §6.3): every cf.Check of its entry block tests the result of a row or
    macro declared `test(...) decides`, or of a row whose `sufficient(...)`
    sets decide it, each set of logged facts of the word's operands
    (admission_alternatives).  The facts the log records among them
    (LOGGED_FACTS, the template's admits) select the candidate; the others
    (a bound, a str's layout) stay its runtime guards, as does a check of a
    computed value that declares no fact.  A check of an operand with no
    deciding facts (an extern type test that declares none, or facts only
    necessary) leaves the candidate unselectable by facts, and the generic
    word stays."""
    if admission_alternatives(program, arm) is None:
        return False
    entry = arm.graph.blocks[0]
    lets = {st.name: st.value for st in entry.stmts if isinstance(st, Let)}
    operand_of = rop_record.operand_roots(arm)
    homes = {o.operand for o in rop_record.read_operands(program, arm)}
    for st in entry.stmts:
        if not isinstance(st, Guard):
            continue
        call = lets.get(st.cond.name) if isinstance(st.cond, Name) else None
        if call is None:
            return False
        callee = program.macros.get(call.callee) or program.externs.get(call.callee)
        if callee is None:
            return False
        if callee.test:
            if not (callee.test_decides or
                    isinstance(callee, Extern) and callee.sufficient_decides):
                return False
            continue
        # A check that declares no fact: a test of the word's operand that
        # says nothing of it (an extern type test) leaves the admission
        # undecided; one of a value it computed (a divisor's range) is a
        # runtime guard
        if any(isinstance(a, Name) and operand_of(a.name) in homes for a in call.args):
            return False
    return True


def admission_alternatives(program: Program, arm: Arm) -> list | None:
    """The disjunctive admissions of a candidate's entry block: for each
    cf.Check of a row whose `sufficient(...)` sets decide it
    (val.FloatOperands), its sets as alternatives, each a list of (fact,
    type, operand position) of logged facts of the word's operands.  None
    when a set states a fact the log does not record or of a value that is
    not one of the word's read operands: no log decides that check."""
    entry = arm.graph.blocks[0]
    lets = {st.name: st.value for st in entry.stmts if isinstance(st, Let)}
    operand_of = rop_record.operand_roots(arm)
    positions = {pl.operand: i for i, pl in
                 enumerate(program.encodings[arm.family].placements)
                 if pl.kind is FieldKind.home and pl.slots}
    homes = {o.operand for o in rop_record.read_operands(program, arm)}
    out = []
    for st in entry.stmts:
        if not isinstance(st, Guard) or not isinstance(st.cond, Name):
            continue
        call = lets.get(st.cond.name)
        callee = program.externs.get(call.callee) if call is not None else None
        if callee is None or not callee.sufficient_decides:
            continue
        bound = {p.name: a for p, a in zip(callee.params, call.args)}
        alternatives = []
        for facts in callee.sufficient:
            alternative = []
            for f in facts:
                a = bound.get(f.subjects[0]) if len(f.subjects) == 1 else None
                op = operand_of(a.name) if isinstance(a, Name) else None
                if f.fact not in LOGGED_FACTS or op not in homes or op not in positions:
                    return None
                alternative.append((f.fact, f.type_arg, positions[op]))
            alternatives.append(alternative)
        out.append(alternatives)
    return out


# The facts of a value that a log entry records of an operand (its tag
# class, an object's type, and the versioned facts of the type at its
# version; trace_build.h fact_holds)
LOGGED_FACTS = frozenset({IS_INLINE_INT, IS_INLINE_FLOAT, IS_INLINE_NUMBER, IS_OBJECT,
                          IS_TAGGED_INDEX, PRESENT, IS_EXACT, EXACT_ANY_SET, EXACT_ANY_DICT,
                          ITER_SELF, ITER_BY_INDEX, HAS_ITERNEXT_VALUE})


# The product

def arg_text(a: tuple[Arg, int]) -> str:
    return f"{{{int(a[0])}, 0, {a[1]}}}"


TYPES = """\
/* The template of an arm (jit.md §6.3): its blocks of ops in the order
 * rop_expand.flatten gives, its edges and its values.  Indices of ops,
 * args, edges, blocks, params, values, operands, locs, candidates and
 * admits are relative to the template's first of each. */
typedef struct {
    uint16_t op;            // _PyJitOpId of OP and CASES
    uint8_t code;           // _PyJIT_TPL_*
    uint8_t nargs;
    uint16_t flags;         // CASES: its edges; EXIT other: the string naming it
    uint8_t rep;            // _PyJitRep of dst
    uint8_t consume;        // OP, CASES: the operands whose owner the op takes
    uint16_t dst;           // the value defined, or _PyJIT_TPL_NO_VALUE
    uint16_t args;
    uint16_t aux;           // a field, a home operand, an edge, a string, an exit kind
    uint16_t loc;
} _PyJitTplOp;

typedef struct {
    uint8_t kind;           // _PyJIT_TPLARG_*
    uint8_t pad;
    uint16_t index;
} _PyJitTplArg;

typedef struct {
    uint16_t block;         // or _PyJIT_TPL_NO_BLOCK: the generic arm (a miss)
    uint16_t args;          // the target's params after the payload
    uint8_t nargs;
    uint8_t freq;           // 0 normal, 1 likely, 2 cold
    uint8_t resume;         // 0 restartable, 1 post-action
    uint8_t trail;          // the case trail's number, or _PyJIT_TPL_NO_TRAIL
    uint8_t exits;          // _PyJIT_TPLEXIT_* that the edge reaches
    uint8_t implicit;       // the generated allocation-failure edge
    uint8_t settle;         // _PyJIT_SETTLE_*: what settles its terminator
} _PyJitTplEdge;

typedef struct {
    uint16_t ops, nops;
    uint16_t params, nparams;
} _PyJitTplBlock;

typedef struct {
    uint8_t kind;           // _PyJIT_TPLOPD_*
    uint8_t position;       // in the family's placements
    uint16_t offset;        // bit offset of its field in the word image
    uint8_t bits;
    uint8_t part;           // a group projection's slot after the field's
    uint8_t local;          // a home: 1 a local, 2 a temporary, 0 the word's flag says
    uint8_t flag;           // a head field's home: its IR_F_LOCAL_* bit's number, else 0
    /* SPAN, whose field is its count: the head's element fields and the
     * fixed operand words (_PyIR_SpanElementAt), and the span operand
     * before it among the word's spans, or _PyJIT_TPL_NO_OPERAND */
    uint8_t nhead;
    uint8_t fixed;
    uint8_t prior;
} _PyJitTplOperand;

/* A value of a template (_PyJit_TplValues): its _PyJitRep, whether it is an
 * owner, and the _PyJitKind its row ensures */
#define _PyJIT_TPLV_REP(v) ((v) & 15)
#define _PyJIT_TPLV_OWNED(v) (((v) >> 4) & 1)
#define _PyJIT_TPLV_KIND(v) ((v) >> 5)

typedef struct {
    uint16_t chain;         // the string of the macro chain, outermost first
    uint16_t parent;
} _PyJitTplLoc;

/* The witness of a witnessed requirement of row op `op` (an index among the
 * template's ops): when `by_case == 0`, the Bool `by` that a check established
 * with truth `want`; when `by_case == 1`, the CASES template op `by.index`
 * whose case `want` established the fact (_PyTraceDep). */
typedef struct {
    uint16_t op;
    uint8_t want;
    uint8_t by_case;
    _PyJitTplArg by;
} _PyJitTplWitness;

/* A fact that a candidate arm's guards require of a logged operand before
 * the arm goes on (rop_record.admission_facts): a generic word's candidate
 * is admitted only if the word's logged facts satisfy it.  group 0: the
 * fact is required.  group g > 0: one check whose sufficient(...) sets
 * decide it (rop_templates.admission_alternatives); the candidate needs
 * every fact of one alternative `alt` of each group. */
typedef struct {
    uint8_t fact;           // _PyJIT_FACT_*
    uint8_t position;       // the operand's position in the family's placements
    const void *type;       // EXACT: the type object
    uint8_t group;
    uint8_t alt;
} _PyJitTplAdmit;

typedef struct {
    const char *name;
    uint8_t traceable;
    uint8_t backedge;
    uint8_t calls;          // it calls a row that runs Python or switches frames
    uint8_t enters;         // it declares an enter exit: a call word
    uint8_t decided;        // its admits decide its guards (admission_decided)
    uint8_t member;         // a member arm: the operand its member fixes, else 0xFF
    uint16_t member_value;  // the constant of that member
    uint16_t reason;        // the string saying why it is not traceable
    uint16_t size;          // words of the instruction, 0 if variable
    uint16_t completion;    // the completion arm of the plain frame it enters, else 0
    uint16_t nblocks, nvalues, noperands, ncands, nadmits, nwitnesses;
    uint32_t ops, args, edges, blocks, params, values, operands, locs, cands, admits,
             witnesses;
} _PyJitTpl;
"""


def write_enum(out: TextIO, prefix: str, members) -> None:
    out.write("enum {\n")
    for m in members:
        out.write(f"    {prefix}{m.name} = {int(m.value)},\n")
    out.write("};\n\n")


def check_template_field_domains(program: Program, tpls: list[Template]) -> None:
    """Build-time guardrail: every template field op must match its field's
    canonical FieldDomain, and frame.LoadSlot must never carry NOINDEX."""
    op_domain = {rop_jit_ops.op_id(name): dom
                 for name, dom in rop_jit_ops.FIELD_OP_DOMAIN.items()}
    field_dom = {rop_jit_ops.field_id(lay.name, f.name): rop_jit_ops.field_domain(lay, f)
                 for lay, f in rop_jit_ops.fields(program)}
    load_slot_id = rop_jit_ops.op_id("frame.LoadSlot")
    for t in tpls:
        if not walked_template(t):
            continue
        for b in t.blocks:
            for op in b.ops:
                if op.code is not Code.OP:
                    continue
                want_dom = op_domain.get(op.op)
                if want_dom is None:
                    continue
                have_dom = field_dom.get(op.aux)
                if have_dom is not want_dom:
                    raise ValueError(
                        f"template {t.arm}: {op.op} (domain {want_dom.name}) "
                        f"cannot access field {op.aux} (domain {have_dom})"
                    )
                if op.op == load_slot_id and len(op.args) >= 2 and op.args[1][0] is Arg.NOINDEX:
                    raise ValueError(
                        f"template {t.arm}: frame.LoadSlot with NOINDEX must use frame.SlotAddr"
                    )


def check_retire_lowering_no_draining_close(program: Program, tpls: list[Template]) -> None:
    """Build-time F1 guardrail: own.RetireSources and own.RetireFailedCall must
    never lower to draining own.Close (must lower to nodrain Code.RETIRE /
    Code.RETIRE_SPAN). Also verifies that RETIRE_SPAN flags are strictly 0 or 1."""
    own_close_id = rop_jit_ops.op_id("own.Close")
    retire_sources_arms = {
        a.name for a in program.arms.values()
        if any(isinstance(st, Let) and isinstance(st.value, Call)
               and st.value.callee in ("own.RetireSources", "own.RetireFailedCall")
               for b in a.graph.blocks for st in flat_stmts(b.stmts))
    }
    for t in tpls:
        if not walked_template(t):
            continue
        saw_retire = False
        for b in t.blocks:
            for op in b.ops:
                if op.code is Code.RETIRE_SPAN:
                    if op.flags not in (0, 1):
                        raise ValueError(
                            f"template {t.arm}: RETIRE_SPAN has invalid flags {op.flags}"
                        )
                    saw_retire = True
                elif op.code is Code.RETIRE:
                    saw_retire = True
                elif op.code is Code.OP and op.op == own_close_id:
                    # Any direct own.Close inside a retire template must not come
                    # from own.RetireSources / own.RetireFailedCall.
                    if t.arm in retire_sources_arms and not saw_retire:
                        raise ValueError(
                            f"template {t.arm}: retire lowering emitted draining "
                            f"own.Close instead of Code.RETIRE / Code.RETIRE_SPAN"
                        )


def write_templates(out: TextIO, products, sources: list[str]) -> None:
    write_header(__file__, sources, out)
    tpls, pool, info = build_all(products)
    check_template_field_domains(products.program, tpls)
    check_retire_lowering_no_draining_close(products.program, tpls)
    ops, args, edges, blocks, params, values, operands, locs, cands, admits, witnesses = (
        [] for _ in range(11))
    heads = []
    for t in tpls:
        head = {"ops": len(ops), "args": len(args), "edges": len(edges), "blocks": len(blocks),
                "params": len(params), "values": len(values), "operands": len(operands),
                "locs": len(locs), "cands": len(cands), "admits": len(admits),
                "witnesses": len(witnesses)}
        heads.append((t, head))
        cands.extend(t.candidates)
        admits.extend(f"{{_PyJIT_FACT_{f.name}, {pos}, "
                      f"{f'(const void *)&{ty}' if ty else 'NULL'}, {g}, {k}}}"
                      for f, pos, ty, g, k in t.admits)
        # Only a traceable arm's template is walked (an arm that is not
        # aborts the recording at its word), and a generic arm's block that
        # runs a call residually (trace_reduce.c's residual calls)
        if not walked_template(t):
            continue
        witnesses.extend(f"{{{op}, {want}, {by_case}, {arg_text(by)}}}"
                         for op, by, want, by_case in t.witnesses)
        for e in t.edges:
            first = len(args) - head["args"]
            args.extend(e.args)
            edges.append(f"{{{e.block}, {first}, {len(e.args)}, {e.freq}, {e.resume}, "
                         f"{e.trail}, {e.exits}, {int(e.implicit)}, {int(e.settle)}}}")
        for b in t.blocks:
            first_op = len(ops) - head["ops"]
            first_param = len(params) - head["params"]
            params.extend(b.params)
            for op in b.ops:
                first = len(args) - head["args"]
                args.extend(op.args)
                ops.append(f"{{{op.op or 0}, {int(op.code)}, {len(op.args)}, {op.flags}, "
                           f"_PyJIT_REP_{op.rep}, {op.consume}, {op.dst}, {first}, "
                           f"{op.aux}, {op.loc}}}")
            blocks.append(f"{{{first_op}, {len(b.ops)}, {first_param}, {len(b.params)}}}")
        for rep, owned, kind in zip(t.reps, t.owned, t.kinds):
            values.append(f"_PyJIT_REP_{rep} | {owned << 4} | {kind << 5}")
        for o in t.operands:
            operands.append(f"{{_PyJIT_TPLOPD_{o.kind}, {o.position}, {o.offset}, {o.bits}, "
                            f"{o.part}, {o.local}, {o.flag}, {o.nhead}, {o.fixed}, "
                            f"{o.prior}}}")
        # A trace instruction's location holds the macro instance in 12 bits
        assert len(t.locs) <= 1 << 12, t.arm
        for chain, parent in t.locs:
            locs.append(f"{{{pool.string(chain)}, {parent}}}")
    out.write("\n/* The templates of the arms (Tools/cases_generator/rop_templates.py) */\n\n")
    write_enum(out, "_PyJIT_TPL_", Code)
    write_enum(out, "_PyJIT_TPLARG_", Arg)
    write_enum(out, "_PyJIT_TPLEXIT_", Exits)
    write_enum(out, "_PyJIT_SETTLE_", Settle)
    out.write("enum {\n" + "".join(f"    _PyJIT_TPLOPD_{k} = {i},\n" for i, k in
                                   enumerate(OPERAND_KINDS)) + "};\n\n")
    out.write(f"#define _PyJIT_TPL_EXIT_RAISE {EXIT_RAISE}\n"
              f"#define _PyJIT_TPL_EXIT_REDIRECT {EXIT_REDIRECT}\n"
              f"#define _PyJIT_TPL_EXIT_ENTER {EXIT_ENTER}\n"
              f"#define _PyJIT_TPL_EXIT_RETURN {EXIT_RETURN}\n")
    out.write(f"#define _PyJIT_TPL_NO_VALUE {NO_VALUE:#x}\n"
              f"#define _PyJIT_TPL_NO_BLOCK {NO_BLOCK:#x}\n"
              f"#define _PyJIT_TPL_NO_TRAIL {NO_TRAIL:#x}\n"
              f"#define _PyJIT_TPL_FB_GUARDED {FB_GUARDED}\n"
              f"#define _PyJIT_TPL_NO_OPERAND {NO_OPERAND:#x}\n")
    walked = [t for t in tpls if walked_template(t)]
    out.write(f"#define _PyJIT_TPL_MAX_VALUES {max(len(t.reps) for t in walked)}\n"
              f"#define _PyJIT_TPL_MAX_OPERANDS {max(len(t.operands) for t in walked)}\n\n")
    out.write(TYPES)
    out.write(f"\n#define _PyJIT_TPL_NCONSTS {max(1, len(pool.consts))}\n")
    # Only the constants that a walked template names: the others need
    # headers that the compiler does not include
    used = {a[1] for a in args if a[0] is Arg.CONST}
    used |= {t.member_value for t in tpls if t.traceable and t.member != 0xFF}
    out.write("static inline void\ntpl_init_consts(int64_t *c)\n{\n")
    for expr, k in pool.consts.items():
        if k in used:
            out.write(f"    c[{k}] = (int64_t)({expr});\n")
    out.write("}\n\n")
    for t in tpls:
        # The reasons join the strings before they are written
        pool.string(t.reason)
    # The tables are declared here and defined in the one file that defines
    # _PyJIT_TPL_TABLES (Python/trace_expand.c); the evaluation mode
    # (Python/trace_eval.c) reads them too
    tables = [("char *const", "_PyJit_TplStrings"),
              ("_PyJitTplOp", "_PyJit_TplOps"), ("_PyJitTplArg", "_PyJit_TplArgs"),
              ("_PyJitTplEdge", "_PyJit_TplEdges"),
              ("_PyJitTplBlock", "_PyJit_TplBlocks"), ("uint16_t", "_PyJit_TplParams"),
              ("uint16_t", "_PyJit_TplValues"),
              ("_PyJitTplOperand", "_PyJit_TplOperands"),
              ("_PyJitTplLoc", "_PyJit_TplLocs"), ("uint16_t", "_PyJit_TplCandidates"),
              ("_PyJitTplAdmit", "_PyJit_TplAdmits"),
              ("_PyJitTplWitness", "_PyJit_TplWitnesses")]
    for ctype, name in tables:
        out.write(f"extern const {ctype} {name}[];\n")
    # The bound arms' templates for each binding follow the arms'
    # (rop_bind.bound_variant); _PyJit_BoundTemplates names each by its
    # arm and binding
    bound = [t for t in tpls if t.binding is not None]
    tails = [t for t in tpls if t.tail]
    out.write(f"#define _PyJIT_TPL_NBOUND {len(bound)}\n"
              f"#define _PyJIT_TPL_NTAIL {len(tails)}\n"
              "#define _PyJIT_TPL_NTEMPLATES "
              "(ROP_NUM_ARMS + _PyJIT_TPL_NBOUND + _PyJIT_TPL_NTAIL)\n\n"
              "/* A bound arm's template for one binding */\n"
              "typedef struct {\n    uint16_t handler;\n    uint16_t binding;\n"
              "    uint16_t slot;\n} _PyJitBoundTpl;\n\n")
    logged = [rop_record.logged_callees(products.program, a) for a in products.program.arms.values()]
    logged = [x for x in logged if x is not None]
    rows = [(x.generic, case, arm, x.classify) for x in logged for case, arm in x.cases]
    out.write("/* The callee a generic call word's log entered, inlined as the arm of the\n"
              " * classifier's case (`inlines(...)`, rop_record.logged_callees): classify is\n"
              " * the classifier row's C function, int (*)(_PyInstr *site, _PyFbCall *fb,\n"
              " * PyValueBorrow fn, const _PyIRWord *head) */\n"
              "typedef struct {\n    uint16_t generic;\n    uint16_t handler;\n"
              "    uint8_t case_index;\n    const void *classify;\n} _PyJitTplLogged;\n"
              f"#define _PyJIT_TPL_NLOGGED {len(rows)}\n"
              "extern const _PyJitTplLogged _PyJit_TplLogged[_PyJIT_TPL_NLOGGED];\n\n")
    out.write("extern const _PyJitTpl _PyJit_Templates[_PyJIT_TPL_NTEMPLATES];\n"
              "extern const _PyJitBoundTpl _PyJit_BoundTemplates[];\n\n"
              "#ifdef _PyJIT_TPL_TABLES\n\n")
    out.write("const _PyJitTplLogged _PyJit_TplLogged[_PyJIT_TPL_NLOGGED] = {\n")
    for generic, case, arm, classify in rows:
        out.write(f"    {{ROP_HANDLER_{generic.replace('.', '_')}, "
                  f"ROP_HANDLER_{arm.replace('.', '_')}, {case}, (const void *){classify}}},\n")
    out.write("};\n\n")
    out.write("const char *const _PyJit_TplStrings[] = {\n")
    for s in pool.strings:
        out.write(f'    "{s}",\n')
    out.write("};\n\n")

    def table_of(ctype: str, name: str, rows: list[str]) -> None:
        out.write(f"const {ctype} {name}[] = {{\n")
        for r in rows or ["{0}"]:
            out.write(f"    {r},\n")
        out.write("};\n\n")

    table_of("_PyJitTplOp", "_PyJit_TplOps", ops)
    table_of("_PyJitTplArg", "_PyJit_TplArgs", [arg_text(a) for a in args])
    table_of("_PyJitTplEdge", "_PyJit_TplEdges", edges)
    table_of("_PyJitTplBlock", "_PyJit_TplBlocks", blocks)
    table_of("uint16_t", "_PyJit_TplParams", [str(p) for p in params])
    table_of("uint16_t", "_PyJit_TplValues", values)
    table_of("_PyJitTplOperand", "_PyJit_TplOperands", operands)
    table_of("_PyJitTplLoc", "_PyJit_TplLocs", locs)
    table_of("uint16_t", "_PyJit_TplCandidates", cands)
    table_of("_PyJitTplAdmit", "_PyJit_TplAdmits", admits)
    table_of("_PyJitTplWitness", "_PyJit_TplWitnesses", witnesses)
    table_of("_PyJitBoundTpl", "_PyJit_BoundTemplates",
             [f"{{{t.handler}, {t.binding}, ROP_NUM_ARMS + {t.index}}}" for t in bound])
    out.write("const _PyJitTpl _PyJit_Templates[_PyJIT_TPL_NTEMPLATES] = {\n")
    for t, h in heads:
        walked = walked_template(t)
        slot = (f"{t.handler} - ROP_FIRST_HANDLER" if t.binding is None and not t.tail
                else f"ROP_NUM_ARMS + {t.index}")
        out.write(f"    [{slot}] = {{\"{t.arm}\", {int(t.traceable)}, "
                  f"{int(t.backedge)}, {int(t.calls)}, {int(t.enters)}, {int(t.decided)}, "
                  f"{t.member if walked else 0xFF}, "
                  f"{t.member_value}, {pool.string(t.reason)}, {t.size}, {t.completion}, "
                  f"{len(t.blocks) if walked else 0}, {len(t.reps) if walked else 0}, "
                  f"{len(t.operands) if walked else 0}, {len(t.candidates)}, "
                  f"{len(t.admits)}, {len(t.witnesses) if walked else 0}, "
                  f"{h['ops']}, {h['args']}, {h['edges']}, {h['blocks']}, {h['params']}, "
                  f"{h['values']}, {h['operands']}, {h['locs']}, {h['cands']}, "
                  f"{h['admits']}, {h['witnesses']}}},\n")
    out.write("};\n\n#endif  // _PyJIT_TPL_TABLES\n\n")
    out.write("/* The kind guard of each tag class: the row and its arity */\n")
    for tag, (op, n) in info["kind_guards"].items():
        out.write(f"#define _PyJIT_TPL_GUARD_{tag} {op}\n"
                  f"#define _PyJIT_TPL_GUARD_{tag}_ARGS {n}\n")
    n = sum(t.traceable for t in tpls if t.binding is None and not t.tail)
    out.write(f"\n/* {n} of {len(tpls) - len(bound) - len(tails)} arms are traceable */\n")
    out.write(f"#define _PyJIT_TPL_TRACEABLE {n}\n")


# The row of the block that runs a call of any callable as a nested
# activation: a residual call (trace_reduce.c) starts there
RESIDUAL_ROW = "_PyJIT_OP_call_Native"

# Non-traceable arms whose full CFG templates are emitted for the direct
# method JIT (Python/method_plan.c).  Their `traceable` flag remains 0 so
# the tracing JIT still treats them as untraceable.  `Binary.Generic` stays
# excluded so test_jit.py::test_rare_case_rejoins_the_unit exercises rejoin.
METHOD_JIT_ARMS = frozenset({
    "GetAttr.Generic",
    "GetItem.Generic",
    "CellStore.Set",
    "CellDelete.Unbind",
    "CallEx.Py",
    "CallEx.NonPy",
    "CallEx.Generic",
    "Build.List",
    "Build.Set",
    "Build.Map",
    "Function.Make",
    "BuildSlice.Generic",
    "BuildText.Join",
    "BuildText.Interpolation",
    "BuildText.InterpolationFormat",
    "BuildText.Template",
    "PatternClass.Match",
    "SuperAttr.Generic",
    "SuperAttr.Builtin",
    "SuperAttrExplicit.Generic",
    "SuperAttrExplicit.Builtin",
    "SuperMethod.Generic",
    "SuperMethod.Builtin",
    "SuperMethodExplicit.Generic",
    "SuperMethodExplicit.Builtin",
    "Awaitable.Await",
})


def walked_template(t: Template) -> bool:
    """Whether the compiler walks t: a traceable arm's, a generic arm's
    with a residual call's block, or a non-traceable arm lowered directly
    by the method JIT."""
    if t.backedge:
        return False
    if t.traceable:
        return True
    if t.binding is None and not t.tail and t.arm in METHOD_JIT_ARMS:
        return True
    return any(op.code is Code.CASES and op.op == RESIDUAL_ROW
               for b in t.blocks for op in b.ops)


def traceable_table(products) -> list[tuple[str, bool, str]]:
    """(arm, traceable, reason) of each lowered arm, for the metadata"""
    tpls, _, _ = build_all(products)
    return [(t.arm, t.traceable, t.reason) for t in tpls if t.binding is None and not t.tail]
