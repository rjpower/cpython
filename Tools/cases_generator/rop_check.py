"""Resolution and structural checks of register instruction definitions.

`load(paths)` parses `.rop` files and checks them; `check(files)` checks
parsed files.  Both return a `Program`: the declarations by name, a
`GraphInfo` per arm and macro (the types of its names, block order,
predecessors and dominators) and the diagnostics.  F0 checks names, types,
graph shape, edges, exits and encodings; ownership, facts and effect
coverage are F1's, on the same Program.

Run as a script: `rop_check.py [FILE.rop ...]` (default: every file in
Python/register_ops) prints the diagnostics and the pending rows and
macros, and exits 1 on any diagnostic.
"""

import argparse
import itertools
import math
import sys
from collections.abc import Iterable, Iterator, Mapping
from dataclasses import dataclass, field, replace
from pathlib import Path
from typing import Any

from rop_catalog import (CALLEE_TAKERS, HEAD_FLAG_ENUMS, HOME_HANDLES, HOME_PERMUTATIONS, RETIRING_EXTERNS, CONVENTIONS, ENVIRONMENT, Convention, EVIDENCE_KEYS,
                         FEEDBACK_ROOTS, HOME_GROUP_PARTS, HOME_GROUPS, INDEX_BITS, HomePart,
                         TARGET_BITS, TRANSFER_EXITS, AccessMode,
                         READ_ONLY_EFFECTS, BuiltinType, LayoutRole,
                         Mutability,
                         SELECT_DIMENSIONS, SLOT_ORDER,
                         WIDEST_IMMEDIATE, DebtKind,
                         Effect, ExcRole, ExitKind, FieldKind, FrameRole, Handle, PcRole,
                         Region, RowKind, Scalar, Schema, SchemaCtor, Select, Slot, TestKind,
                         Wrap)
from rop_model import (ADAPTS_COUNTER, SELF_ELEMENT, EngineRule, LowerRow, MachineRow, RewriteRule, Bind, ModuleDecl, Element, OperandTest, Refinement, GuardedKind, LOCALS, RESULT_CASE, Arm, flat_stmts, Binding, Block, BoolLit, Branch, Call,
                       CallTerm, Cases, Contract, Debt, Decl, Diagnostic, Each, Edge, Encoding,
                       EnumDecl, Placement,
                       EnumType, Exit, Operand, Extern, FactUse, Family, Goto, Graph,
                       Guard, HandleType, Let, Macro, Match, MATCH_OTHER, Name, Nat, Null, PairType, Param,
                       Point, Publish, Result, Returns, RopError, ScalarType,
                       SchemaRef, SchemaType, SchemaVar, SourceFile, SpanLit, SrcSpan,
                       Stmt, Target, Term, Type, WordKind, WrapType, DISCARD, ENTRY, Build, free_threaded_entry, NOWHERE, Freq,
                       BRANCH_FALSE, BRANCH_TRUE,
                       rename_stmt, rename_term, successors, term_edges, with_edges, is_linear, FactDecl, FieldRef, Layout,
                       LayoutType, EffectDecl, InlineKind, LayoutRef, PtrKind, ALLOC_FAILED)
import rop_facts
import rop_layouts
from rop_facts import OPTIONAL, SELECT_FACTS
from rop_layouts import (AS, COMPARES, FB_LOAD, INIT_FIELD, LOAD_FIELD, MAKE_RECIPE,
                         STORE_FIELD, TYPE_OBJECT, INLINE_VALUES, FIELD_OPS, Layouts)
from rop_print import element_params, exit_label, expr_text, test_text, type_text
import rop_alloc
import rop_bind
from rop_alloc import ALLOC_PENDING, allocation_only
import rop_syntax

ROOT = Path(__file__).resolve().parents[2]
ROP_DIR = ROOT / "Python" / "register_ops"
# The files that declare the facts and the rows and enums the fact
# definitions use: a program that names a fact, a test's included, is
# checked with them (and lib/layouts.rop, which the definitions read)
FACT_FILES = tuple(ROP_DIR / "lib" / f"{name}.rop"
                   for name in ("facts", "val", "arith", "obj", "thread", "fb", "dict"))


# The module files, each beside its module's C (rop_bind)
MODULE_FILES = (ROOT / "Python" / "bltinmodule.rop", ROOT / "Modules" / "mathmodule.rop",
                ROOT / "Objects" / "listobject.rop")


def source_files(root: Path = ROP_DIR) -> list[Path]:
    """Every `.rop` file under `root` (the families' files and lib/) and the
    module files, sorted"""
    return sorted([*root.rglob("*.rop"), *MODULE_FILES])


def T(h: Handle) -> HandleType:
    return HandleType(h)


def S(s: Scalar) -> ScalarType:
    return ScalarType(s)


BOOL, UNIT, SIZE = S(Scalar.Bool), S(Scalar.Unit), S(Scalar.Size)
INDEX_TYPES = frozenset(S(x) for x in (Scalar.Size, Scalar.U8, Scalar.U12, Scalar.U16, Scalar.U24, Scalar.U32,
                                       Scalar.U64))
SRC, DST, B, O = T(Handle.Src), T(Handle.Dst), T(Handle.B), T(Handle.O)

# The payload types of each arm exit.  None stands for the family's own
# feedback schema (`again(Ticket<K>)`).
EXIT_PAYLOAD: dict[ExitKind, tuple[Type | None, ...]] = {
    ExitKind.next: (),
    ExitKind.branch: (T(Handle.Head),),
    ExitKind.jump: (T(Handle.Head),),
    ExitKind.miss: (),
    ExitKind.again: (None,),
    ExitKind.raise_: (T(Handle.Point), T(Handle.Err)),
    ExitKind.unwind: (T(Handle.Point), T(Handle.Err)),
    # The new frame; `resume P` names the caller's point at the return
    ExitKind.enter: (T(Handle.NewFrame),),
    ExitKind.return_: (T(Handle.Frame), T(Handle.Head)),
    ExitKind.yield_: (O,),
    ExitKind.exit: (O,),
    ExitKind.redirect: (T(Handle.Route),),
}
EXIT_NAMES = {e.value: e for e in ExitKind}

# Operand roles: the types a point may list as kept or spent sources, and
# as definitions
SOURCE_HANDLES = frozenset({Handle.Src, Handle.Local, Handle.Cell, Handle.Free,
                            *HOME_GROUPS, Handle.Part, Handle.Args})
DEST_HANDLES = frozenset({Handle.Dst, Handle.Local, *HOME_GROUPS, Handle.Part})
PART = T(Handle.Part)


def group_parts(t: Type | None) -> tuple[str, ...]:
    """The projections of a home group type, or of Out<G>; () for any other
    type"""
    if is_out(t):
        t = t.arg
    return HOME_GROUPS.get(t.handle, ()) if isinstance(t, HandleType) else ()


def group_part_decls(t: Type | None) -> tuple[HomePart, ...]:
    """The declared projections of a home group type, or of Out<G>"""
    if is_out(t):
        t = t.arg
    return HOME_GROUP_PARTS.get(t.handle, ()) if isinstance(t, HandleType) else ()


def is_out(t: Type | None) -> bool:
    """Out<G>: a home group the word defines and does not read"""
    return isinstance(t, WrapType) and t.wrap is Wrap.Out


def out_groups(params: Iterable[Param]) -> tuple[str, ...]:
    """The operands of type Out<G>"""
    return tuple(p.name for p in params if is_out(p.type))


def vacant_homes(fam: Family) -> tuple[str, ...]:
    """The homes that may hold nothing when the family's word starts: the
    names of `vacant(...)`, a group standing for its projections, and every
    optional source (Maybe<Src>)"""
    operands = {p.name: p.type for p in fam.params}
    named = [h for n in fam.vacant
             if not (isinstance(operands.get(n), WrapType) and operands[n].wrap is Wrap.Span)
             for h in expand_group(n, operands)]
    return tuple(dict.fromkeys(named + optional_sources(fam)))


def home_params(params: Iterable[Param]) -> tuple[Param, ...]:
    """The operands as homes: each home group stands for its projections
    `g.p`, which are temporaries the instruction reads and writes"""
    out: list[Param] = []
    for p in params:
        parts = group_parts(p.type)
        if parts:
            out.extend(Param(f"{p.name}.{q}", PART, p.span) for q in parts)
        else:
            out.append(p)
    return tuple(out)


def expand_group(name: str, operands: Mapping[str, Type]) -> tuple[str, ...]:
    """A name in a point list or a spent debt: a group is its projections"""
    parts = group_parts(operands.get(name))
    return tuple(f"{name}.{q}" for q in parts) if parts else (name,)


def expand_debts(debts: Iterable[Debt], operands: Mapping[str, Type]) -> tuple[Debt, ...]:
    """spent(g) of a home group is spent(g.p) of each projection, in order"""
    return tuple(replace(d, subject=n) for d in debts
                 for n in (expand_group(d.subject, operands)
                           if d.kind == DebtKind.spent else (d.subject,)))


# Language primitives (operation dictionary, P)
@dataclass(frozen=True, slots=True)
class Primitive:
    name: str
    params: tuple[Type, ...]
    result: Type


PRIMITIVES = {p.name: p for p in (
    Primitive("frame.Use", (SRC,), B),
    # The frame index of a home: a constant of the word, for a row that names
    # the variable the home stands for
    Primitive("frame.Slot", (SRC,), S(Scalar.U16)),
    # The frame index of the running code's discard slot, where a result
    # that no word reads goes (_PyFrame_DiscardSlot): a constant of the code
    Primitive("frame.DiscardSlot", (), S(Scalar.U16)),
    Primitive("own.Dup", (B,), O),
    Primitive("own.Move", (WrapType(Wrap.InOut, O),), O),
    Primitive("own.Take", (SRC,), O),
    # The binding of a local moves out and the local is left vacant, where
    # own.Take counts it: for a row that needs the one reference
    Primitive("own.Evict", (SRC,), O),
    # own.Close %v: the owner's decrement; at zero the deallocator, and a
    # drain of the finalizers it queued (jit.md §6.5)
    Primitive("own.Close", (O,), UNIT),
)}
TAKE = "own.Take"
EVICT = "own.Evict"
TAKES = frozenset((TAKE, EVICT))
# own.TakeRange %o, L.f[%d], a[%first], %n: the owners of a[first ..
# first + n - 1] move into elements d .. d + n - 1 of the array field L.f of
# an unescaped allocation (rop_verify.take_range)
TAKE_RANGE = "own.TakeRange"
# frame.Use x : Maybe<B> and own.Take x : Maybe<O> read or take a home that
# may be vacant
MAYBE_HOME_OPS = frozenset(("frame.Use", TAKE, EVICT))
# unwrap(Maybe<T>) -> T, given `present` (F1); candidate(Family.Arm[, recipe]);
# count(Span<T>) -> Size, the number of items, which neither reads nor
# spends them
UNWRAP = "val.Unwrap"
CANDIDATE = "fb.Candidate"
COUNT = "val.Count"
# frame.Allocate %t, %n: a frame of n slots on thread t's arena, whose
# space a dominating frame.Space proved (rop_verify)
FRAME_ALLOCATE = "frame.Allocate"
# frame.Departed %f: the frame, which has left the thread's chain, as the
# DeadFrame its retirement spends (frame.Depart's result); its C binding
# marks a baseline unit's departure (IR_DEPARTED)
FRAME_DEPARTED = "frame.Departed"
# The macro of an enter's links, which rop_expand.flatten expands before
# every `frame.Enter` (lib/thread.rop)
ENTER_LINKS = "frame.EnterLinks"
# The links of an enter that names a completion and defines no home: the
# plain frame's value goes to the caller's discard slot and the caller goes
# on at the static completion word
ENTER_LINKS_COMPLETING = "frame.EnterLinksCompleting"
# The frame transitions, the only definitions that store a frame link: the
# caller's continuation and the thread's frame
FRAME_TRANSITIONS = (ENTER_LINKS, ENTER_LINKS_COMPLETING, "frame.Depart")
FRAME_LINKS = frozenset((("Frame", "return_slot"), ("Frame", "return_pc"),
                         ("Thread", "current_frame")))
SPECIAL_PRIMITIVES = frozenset((UNWRAP, CANDIDATE, COUNT, FRAME_ALLOCATE, FRAME_DEPARTED))

# Dynamic heap-layout / value-tag sources whose derived cf.Branch conditions
# receive case-trail bytes (IR_LOG_CASE) during trace recording (rop_record.py).
TRAIL_LOAD_FIELDS = frozenset({"DictKeys.kind", "Enumerate.sit"})
TRAIL_OPS = frozenset({
    "mem.Load8", "mem.Load16", "mem.Load32", "mem.Load64",
    "val.IsUncounted", "val.IntOutsideInline",
})


@dataclass(frozen=True, slots=True)
class GraphInfo:
    """What the checks computed of one arm or macro graph.  `types` maps
    every name the graph can read (operands, environment, block parameters
    and lets) to its type; `order` lists reachable blocks in reverse
    postorder; `idom` gives each reachable block's immediate dominator
    (None for entry), computed without `advance` backedges."""
    definition: str
    types: Mapping[str, Type]
    order: tuple[str, ...]
    preds: Mapping[str, tuple[str, ...]]
    idom: Mapping[str, str | None]
    exits_used: frozenset[str]


@dataclass(frozen=True)
class MemberSet:
    """An arm stated over the members of an enum operand (`over(...)`): the
    arm of each listed member, and the rest arm, which reads the operand from
    the word, when the set declares one."""
    name: str                       # the declared arm, Family.Arm
    operand: str
    enum: str
    arms: Mapping[str, str]         # member -> its arm
    rest: str | None

    @property
    def family(self) -> str:
        return self.name.split(".")[0]

    def arm_of(self, member: str) -> str | None:
        return self.arms.get(member, self.rest)


def member_arm_name(name: str, member: str) -> str:
    return f"{name}_{member}"


@dataclass(frozen=True)
class LocalsSet:
    """The slot-class members of an arm (`over(locals: ...)`): the arm of
    each member, by its letters, and the arm itself, which tests the word's
    flags at run time, for every other combination."""
    name: str                       # the arm the members are of
    operands: tuple[tuple[str, Slot], ...]   # rop_check.locals_operands
    arms: Mapping[str, str]         # letters -> member arm

    def row(self) -> tuple[str, ...]:
        """The arm for each value of the head's four slot-class flags
        (IR_F_LOCAL_A .. D, bits 9-12 of the word): the member whose
        letters match the flags of its operands' fields, else the arm"""
        return tuple(self.arms.get(locals_letters(self.operands, nibble), self.name)
                     for nibble in range(16))


def fixed_locals(program: "Program", arm: Arm) -> dict[str, bool]:
    """The slot class of each locals operand of a member arm
    (`over(locals: ...)`), True for a local; empty for any other arm"""
    if arm.locals is None:
        return {}
    ls = program.locals_sets[arm.name[:-len(arm.locals) - 1]]
    return {name: letter == "L" for (name, _), letter in zip(ls.operands, arm.locals)}


def locals_letters(operands: tuple[tuple[str, Slot], ...], nibble: int) -> str:
    return "".join("L" if nibble >> "ABCD".index(slot.name) & 1 else "T"
                   for _, slot in operands)


def locals_operands(fam: Family, enc: Encoding) -> tuple[tuple[str, Slot], ...]:
    """The operands of a family's implicit `locals` operand, in operand
    order: each scalar home of type Src or Dst (or their Maybe) in a field of
    the head word, whose slot-class flag the executing copy sets
    (_PyIR_ExecLocalFlags).  A Local or Cell home is always a local and a
    projection always a temporary, so neither is one."""
    types = {p.name: p.type for p in fam.params}
    found = []
    for pl in enc.placements:
        if pl.kind is not FieldKind.home or not pl.slots or pl.slots[0].word != 0:
            continue
        t = types[pl.operand]
        if isinstance(t, WrapType) and t.wrap == Wrap.Maybe:
            t = t.arg
        if isinstance(t, HandleType) and t.handle in (Handle.Src, Handle.Dst):
            found.append((pl.operand, pl.slots[0]))
    return tuple(found)


def enum_c_name(enum: str, member: str) -> str:
    """The C name of an enum member, which the generated metadata declares"""
    return f"ROP_{enum.upper()}_{member}"


def enum_of_member(enums: Mapping[str, EnumDecl], name: str) -> tuple[str, str] | None:
    """The enum and member that a (possibly qualified) member name names"""
    enum, _, member = name.rpartition(".")
    for e in enums.values():
        if member in e.members and enum in ("", e.name):
            return e.name, member
    return None


@dataclass(frozen=True)
class Program:
    files: tuple[SourceFile, ...]
    enums: Mapping[str, EnumDecl]
    families: Mapping[str, Family]
    points: Mapping[str, Point]
    arms: Mapping[str, Arm]
    macros: Mapping[str, Macro]
    externs: Mapping[str, Extern]
    graphs: Mapping[str, GraphInfo]
    encodings: Mapping[str, Encoding]
    diagnostics: tuple[Diagnostic, ...]
    # Completion arms (`completion(P)`), which have no word and no handler
    completions: Mapping[str, Arm] = field(default_factory=dict)
    # Each arm's (edge, point) pairs: the point in force on each normal edge
    # it takes (rop_verify.load fills it)
    exit_points: Mapping[str, frozenset[tuple[int, str | None]]] = field(
        default_factory=dict)
    # The member sets (`over(...)`), by the declared arm name
    member_sets: Mapping[str, "MemberSet"] = field(default_factory=dict)
    # The slot-class member sets (`over(locals: ...)`), by the arm they are
    # of (a declared arm or a member arm of `over(...)`)
    locals_sets: Mapping[str, "LocalsSet"] = field(default_factory=dict)
    # The declared layouts and fact definitions (lib/layouts.rop, lib/facts.rop)
    layouts: Layouts = field(default_factory=lambda: Layouts({}))
    # The facts at each point of each arm's and macro's graph, as the
    # verifier proved them (rop_verify.load fills it); the lowering reads them
    facts: Mapping[str, rop_facts.GraphFacts] = field(default_factory=dict)
    # The module files' bound functions (rop_bind), in binding id order
    bound: tuple["rop_bind.BoundFunction", ...] = ()

    @property
    def pending(self) -> tuple[str, ...]:
        """Rows without a C body and macros without a graph."""
        rows = [n for n, e in self.externs.items() if e.c is None]
        macros = [n for n, m in self.macros.items() if m.graph is None]
        return tuple(sorted(rows) + sorted(macros))

    def arms_of(self, family: str) -> tuple[Arm, ...]:
        return tuple(a for a in self.arms.values() if a.family == family)


# Helpers


def is_source(t: Type) -> bool:
    """Whether t names source homes: a source operand type, or a Maybe or
    Span of one."""
    if isinstance(t, WrapType) and t.wrap in (Wrap.Maybe, Wrap.Span):
        return is_source(t.arg)
    return isinstance(t, HandleType) and t.handle in SOURCE_HANDLES


def optional_sources(fam: Family) -> list[str]:
    """The family's optional source operands (Maybe<Src>)"""
    return [p.name for p in fam.params
            if isinstance(p.type, WrapType) and p.type.wrap is Wrap.Maybe
            and is_source(p.type)]


def select_facts(fam: Family, a: Arm) -> list[tuple[str, str]]:
    """The facts an arm's select items state at its entry (SELECT_FACTS),
    with OPTIONAL expanded to each of the family's optional operands"""
    out = []
    for m in a.select:
        for fact, subject in SELECT_FACTS.get(m, ()):
            subjects = optional_sources(fam) if subject == OPTIONAL else [subject]
            out.extend((fact, s) for s in subjects)
    return out


def substitute(t: Type, binding: Mapping[str, Schema]) -> Type:
    if isinstance(t, SchemaType) and isinstance(t.schema, SchemaVar):
        bound = binding.get(t.schema.name)
        return SchemaType(t.ctor, bound) if bound else t
    if isinstance(t, WrapType):
        return WrapType(t.wrap, substitute(t.arg, binding))
    if isinstance(t, PairType):
        return PairType(substitute(t.first, binding), substitute(t.second, binding))
    return t


def unify(param: Type, arg: Type, binding: dict[str, Schema]) -> bool:
    """Whether `arg` has type `param`, binding the schema variables."""
    if isinstance(param, SchemaType) and isinstance(param.schema, SchemaVar):
        if not isinstance(arg, SchemaType) or arg.ctor != param.ctor:
            return False
        if isinstance(arg.schema, SchemaVar):
            return False
        bound = binding.setdefault(param.schema.name, arg.schema)
        return bound == arg.schema
    if isinstance(param, WrapType):
        return (isinstance(arg, WrapType) and arg.wrap == param.wrap
                and unify(param.arg, arg.arg, binding))
    if isinstance(param, PairType):
        return (isinstance(arg, PairType) and unify(param.first, arg.first, binding)
                and unify(param.second, arg.second, binding))
    return param == arg


def feedback_schemas(params: Iterable[Param]) -> list[SchemaRef]:
    return [p.type.schema for p in params
            if isinstance(p.type, SchemaType) and p.type.ctor == SchemaCtor.Fb]


def result_cases(result: Result) -> dict[str, tuple[Param, ...]]:
    if isinstance(result, Returns):
        return {RESULT_CASE: (Param(RESULT_CASE, result.type, result.span),)}
    return {c.name: c.params for c in result.cases}


def imm_bits(t: Type, enums: Mapping[str, EnumDecl]) -> int | None:
    """The bits an immediate of type t needs, or None if t is no immediate."""
    if isinstance(t, ScalarType):
        return t.scalar.bits if t.scalar != Scalar.Unit else None
    if isinstance(t, EnumType):
        members = len(enums[t.name].members) if t.name in enums else 1
        return max(1, math.ceil(math.log2(members)))
    if isinstance(t, WrapType) and t.wrap == Wrap.Maybe:
        inner = imm_bits(t.arg, enums)
        return None if inner is None else inner + 1
    return None


HOME_HANDLES = frozenset({Handle.Src, Handle.Dst, Handle.Local, Handle.Cell,
                          Handle.Free, *HOME_GROUPS})


def field_kind(t: Type) -> FieldKind | None:
    """The kind of field an operand of type t takes, or None if t is no
    operand type."""
    if is_out(t):
        return FieldKind.home if group_parts(t) else None
    inner = t.arg if isinstance(t, WrapType) and t.wrap == Wrap.Maybe else t
    if isinstance(inner, HandleType):
        h = inner.handle
        if h in HOME_HANDLES:
            return FieldKind.home
        if h == Handle.Name:
            return FieldKind.name
        if h == Handle.Const:
            return FieldKind.const
        if h in TARGET_BITS and inner is t:
            return FieldKind.target
        if h == Handle.Args and inner is t:
            return FieldKind.vector
        return None
    if isinstance(t, SchemaType) and t.ctor == SchemaCtor.Fb:
        return FieldKind.feedback
    if (isinstance(t, WrapType) and t.wrap == Wrap.Span and isinstance(t.arg, HandleType)
            and t.arg.handle in HOME_HANDLES):
        return FieldKind.vector
    if isinstance(t, EnumType) and t.name in HEAD_FLAG_ENUMS:
        return FieldKind.flag
    if isinstance(inner, (ScalarType, EnumType)) and imm_bits(inner, {}) is not None:
        return FieldKind.imm
    return None


def is_args(t: Type) -> bool:
    return isinstance(t, HandleType) and t.handle == Handle.Args


def operand_bits(t: Type, kind: FieldKind, enums: Mapping[str, EnumDecl]) -> int:
    if kind == FieldKind.imm:
        bits = imm_bits(t, enums)
        assert bits is not None
        return bits
    if kind == FieldKind.target:
        assert isinstance(t, HandleType)
        return TARGET_BITS[t.handle]
    return INDEX_BITS


def pack(family: str, params: Iterable[Param], enums: Mapping[str, EnumDecl]
         ) -> tuple[Encoding, list[tuple[Param, str]]]:
    """The packing rule.  Operands take the fixed fields A, B, C, D, then
    the operand words' P0..P7, in declaration order; an immediate wider
    than the next field takes it and the one after, if both are in the same
    word.  An immediate that fits in the unused high bits of the field the
    immediate before it took shares that field, low bits first.  A span and an argument descriptor (Args) take one field for
    their count.  A span's elements, the spans in declaration order, fill
    the head's fields that no operand takes, then follow in operand words
    of four fields each; Args's homes follow in the payload.  Returns the
    encoding and the operands that cannot be packed, with the reason."""
    placements: list[Placement] = []
    problems: list[tuple[Param, str]] = []
    i = 0
    used = 0        # bits taken by immediates in field i - 1
    spans = False
    for p in params:
        kind = field_kind(p.type)
        spans |= kind == FieldKind.vector and not is_args(p.type)
        if kind is None:
            problems.append((p, f"operand {p.name}:{type_text(p.type)} has no field "
                             "kind"))
            continue
        if kind == FieldKind.flag:
            # A flag of the handler field takes no field of the word
            if len(enums[p.type.name].members) != 2:
                problems.append((p, f"operand {p.name}: a flag enum has two members"))
                continue
            placements.append(Placement(p.name, kind, 1, (), shift=HEAD_FLAG_ENUMS[p.type.name]))
            continue
        bits = operand_bits(p.type, kind, enums)
        if bits > WIDEST_IMMEDIATE:
            problems.append((p, f"operand {p.name}:{type_text(p.type)} needs {bits} "
                             f"bits; an immediate has at most {WIDEST_IMMEDIATE}"))
            continue
        if i >= len(SLOT_ORDER):
            problems.append((p, f"operand {p.name}: every field is taken"))
            continue
        if (kind == FieldKind.imm and used and placements
                and placements[-1].kind == FieldKind.imm
                and len(placements[-1].slots) == 1
                and used + bits <= placements[-1].slots[0].width):
            before = placements[-1]
            placements[-1] = replace(before, shared=True)
            placements.append(Placement(p.name, kind, bits, before.slots,
                                        shift=used, shared=True))
            used += bits
            continue
        first = SLOT_ORDER[i]
        used = 0
        if bits <= first.width:
            placements.append(Placement(p.name, kind, bits, (first,)))
            used = bits if kind == FieldKind.imm else 0
            i += 1
            continue
        second = SLOT_ORDER[i + 1] if i + 1 < len(SLOT_ORDER) else None
        if second is not None and second.word == first.word and (
                first.width + second.width >= bits):
            placements.append(Placement(p.name, kind, bits, (first, second)))
            i += 2
            continue
        third = SLOT_ORDER[i + 2] if i + 2 < len(SLOT_ORDER) else None
        if (second is not None and third is not None
                and second.word == first.word and third.word == first.word
                and first.width + second.width + third.width >= bits):
            placements.append(Placement(p.name, kind, bits, (first, second, third)))
            i += 3
            continue
        problems.append((p, f"operand {p.name}:{type_text(p.type)} needs {bits} "
                         f"bits; field {first.name} and the next field of its word "
                         "cannot hold it"))
        continue
    words = max((s.word for pl in placements for s in pl.slots), default=0)
    elements = tuple(s for s in SLOT_ORDER[i:] if s.word == 0) if spans else ()
    return Encoding(family, tuple(placements), words, elements), problems


# The checker

@dataclass
class Checker:
    """Accumulates diagnostics while the checks walk the declarations."""
    files: tuple[SourceFile, ...]
    diagnostics: list[Diagnostic] = field(default_factory=list)
    enums: dict[str, EnumDecl] = field(default_factory=dict)
    members: dict[str, list[str]] = field(default_factory=dict)
    families: dict[str, Family] = field(default_factory=dict)
    points: dict[str, Point] = field(default_factory=dict)
    arms: dict[str, Arm] = field(default_factory=dict)
    macros: dict[str, Macro] = field(default_factory=dict)
    externs: dict[str, Extern] = field(default_factory=dict)
    graphs: dict[str, GraphInfo] = field(default_factory=dict)
    callees: dict[str, frozenset[str]] = field(default_factory=dict)
    encodings: dict[str, Encoding] = field(default_factory=dict)
    completions: dict[str, Arm] = field(default_factory=dict)
    member_sets: dict[str, MemberSet] = field(default_factory=dict)
    locals_sets: dict[str, LocalsSet] = field(default_factory=dict)
    layouts: Layouts = field(default_factory=lambda: Layouts({}))

    def arm(self, name: str) -> Arm:
        """A word arm or a completion arm"""
        return self.arms[name] if name in self.arms else self.completions[name]

    def report(self, span: SrcSpan, definition: str, message: str) -> None:
        self.diagnostics.append(Diagnostic(span, definition, message))


def check(files: Iterable[SourceFile]) -> Program:
    c = Checker(tuple(files))
    collect(c)
    add_allocators(c)
    for e in c.enums.values():
        check_enum(c, e)
    for fam in c.families.values():
        check_family(c, fam)
    expand_locals_sets(c)
    for p in c.points.values():
        check_point(c, p)
    for x in c.externs.values():
        check_extern(c, x)
    for m in c.macros.values():
        check_declared_cases(c, m.name, m.result)
    add_alloc_edges(c)
    for m in c.macros.values():
        check_macro(c, m)
    for a in c.arms.values():
        check_arm(c, a)
    self_slot = macro_self_slot_params(c)
    for a in c.arms.values():
        check_list_passing(c, a, self_slot)
    check_chain_roles(c)
    for a in c.completions.values():
        check_completion_arm(c, a)
    check_observer_invariants(c)
    for fam in c.families.values():
        check_selection(c, fam)
    check_macro_recursion(c)
    check_builds(c)
    for m in c.macros.values():
        if m.locked is not None:
            check_locked(c, m)
    for decls in c.layouts.facts.values():
        for d in decls:
            check_fact_decl(c, d)
    resolve_frequencies(c)
    check_macro_case_trails(c)
    check_publish_retire_parity(c)
    check_wave2_schema_invariants(c)
    return Program(c.files, dict(c.enums), dict(c.families), dict(c.points),
                   dict(c.arms), dict(c.macros), dict(c.externs), dict(c.graphs),
                   dict(c.encodings),
                   tuple(sorted(without_member_repeats(c.diagnostics, c.locals_sets),
                                key=diagnostic_order)),
                   dict(c.completions), member_sets=dict(c.member_sets),
                   locals_sets=dict(c.locals_sets), layouts=c.layouts)


def resolve_frequencies(c: Checker) -> None:
    """Give every edge its frequency: as written, else the case's declared
    default (normal for cf.Branch); a miss edge is cold"""
    def edge_freq(t: Term, e: Edge) -> Freq:
        if e.target is None:
            return Freq.cold
        if e.freq is not None:
            return e.freq
        callee = (c.externs.get(t.callee) or c.macros.get(t.callee)
                  if isinstance(t, CallTerm) else None)
        if callee is not None and isinstance(callee.result, Cases):
            return next((d.freq for d in callee.result.cases if d.name == e.case),
                        Freq.normal)
        return Freq.normal

    def graph(g: Graph) -> Graph:
        return replace(g, blocks=tuple(
            replace(b, term=with_edges(b.term, tuple(replace(e, freq=edge_freq(b.term, e))
                                                     for e in term_edges(b.term))))
            for b in g.blocks))

    for table in (c.arms, c.completions):
        for name, a in table.items():
            table[name] = replace(a, graph=graph(a.graph))
    for name, m in c.macros.items():
        if m.graph is not None:
            c.macros[name] = replace(m, graph=graph(m.graph))


def without_member_repeats(diagnostics: Iterable[Diagnostic],
                           locals_sets: Mapping[str, "LocalsSet"]) -> tuple[Diagnostic, ...]:
    """The diagnostics less a slot-class member's that its arm has too: a
    member's body is its arm's, so a finding in it is reported once, at
    the arm"""
    arm_of = {member: ls.name for ls in locals_sets.values() for member in ls.arms.values()}
    found = list(diagnostics)
    seen = {(d.span, d.definition, d.message) for d in found}
    return tuple(d for d in found if d.definition not in arm_of
                 or (d.span, arm_of[d.definition], d.message) not in seen)


def diagnostic_order(d: Diagnostic) -> tuple[str, int, int]:
    return (d.span.filename, d.span.line, d.span.column)


def load(paths: Iterable[Path]) -> Program:
    """Parse and check.  A syntax error is the one diagnostic of an empty
    program."""
    files = []
    for path in paths:
        try:
            files.append(rop_syntax.parse_file(path))
        except RopError as e:
            return Program((), {}, {}, {}, {}, {}, {}, {}, {}, (e.diagnostic,))
    return load_files(files)


def load_files(files: list[SourceFile]) -> Program:
    """Check parsed files, with the binding macros of their module files"""
    # The module files' binding macros join the program as parsed source
    try:
        bound, texts = rop_bind.binding_source(tuple(files))
        bindings = [rop_syntax.parse(text, name) for name, text in texts]
    except RopError as e:
        return Program((), {}, {}, {}, {}, {}, {}, {}, {}, (e.diagnostic,))
    program = check(files + bindings)
    return replace(program, bound=bound,
                   diagnostics=program.diagnostics + rop_bind.effects_within(program, bound))


def collect(c: Checker) -> None:
    callables: dict[str, Decl] = {}
    layouts: dict[str, Layout] = {}
    for f in c.files:
        for d in f.decls:
            if isinstance(d, Layout):
                if d.name in layouts:
                    c.report(d.span, d.name, f"layout {d.name} is declared twice; first "
                             f"at {layouts[d.name].span}")
                layouts.setdefault(d.name, d)
                continue
            if isinstance(d, (FactDecl, ModuleDecl, Bind, RewriteRule, EngineRule, MachineRow,
                              LowerRow)):
                continue
            if isinstance(d, EnumDecl):
                table: dict[str, Any] = c.enums
            elif isinstance(d, Family):
                table = c.families
            elif isinstance(d, Point):
                table = c.points
            elif isinstance(d, Arm):
                table = c.arms if d.completion is None else c.completions
                if d.name in c.arms or d.name in c.completions:
                    first = c.arm(d.name)
                    c.report(d.span, d.name, f"{d.name} is declared twice; first at "
                             f"{first.span}")
                    continue
            elif isinstance(d, Macro):
                table = c.macros
            else:
                table = c.externs
            if d.name in table:
                c.report(d.span, d.name, f"{d.name} is declared twice; first at "
                         f"{table[d.name].span}")
                continue
            if isinstance(d, (Macro, Extern)):
                if d.name in PRIMITIVES or d.name in SPECIAL_PRIMITIVES:
                    c.report(d.span, d.name, f"{d.name} is a language primitive")
                    continue
                if d.name in callables:
                    c.report(d.span, d.name, f"{d.name} is declared twice; first at "
                             f"{callables[d.name].span}")
                    continue
                callables[d.name] = d
            if isinstance(d, Macro) and d.free_threaded is not None:
                # Each build's body is a macro of its own for every check;
                # flatten picks the free-threaded one for that build's C
                ft = free_threaded_entry(d.name)
                table[ft] = replace(d, name=ft, graph=d.free_threaded, free_threaded=None,
                                    build=Build.free_threaded)
                d = replace(d, free_threaded=None, build=Build.gil)
            table[d.name] = d
    for e in c.enums.values():
        for m in e.members:
            c.members.setdefault(m, []).append(e.name)
    c.layouts = rop_layouts.layouts_of(d for f in c.files for d in f.decls)
    rop_layouts.check_layouts(c.layouts, c.report)
    desugar_matches(c)
    expand_member_sets(c)


# cf.Match (rop_model.Match) lowers to a chain of `arith.Eq` and cf.Branch
# here, before member sets substitute their operand, so that every later
# pass reads ordinary branches.  The chain compares in the written order;
# rop_expand.flatten folds it where the subject is a constant (a member
# arm's operand, or a macro's argument), and the C compiler sees a chain of
# equality tests on one value, which it turns into a switch.

def desugar_matches(c: Checker) -> None:
    for table in (c.arms, c.completions, c.macros):
        for name, d in table.items():
            if d.graph is not None and any(isinstance(b.term, Match) for b in d.graph.blocks):
                table[name] = replace(d, graph=replace(d.graph, blocks=tuple(
                    nb for b in d.graph.blocks for nb in desugar_match(c, name, d.graph, b))))


def match_enum(c: Checker, definition: str, t: Match) -> tuple[str, list[str]] | None:
    """The enum of a cf.Match's members, and each member's bare name"""
    candidates: set[str] | None = None
    for e in t.edges:
        if e.case == MATCH_OTHER:
            continue
        enum, _, member = e.case.rpartition(".")
        found = {x for x in c.members.get(member, ()) if enum in ("", x)}
        if not found:
            c.report(e.span, definition, f"cf.Match: {e.case} is no enum's member")
            return None
        candidates = found if candidates is None else candidates & found
    if not candidates:
        c.report(t.span, definition, "cf.Match: the members are of no one enum")
        return None
    if len(candidates) > 1:
        c.report(t.span, definition, "cf.Match: the members are of enums "
                 f"{', '.join(sorted(candidates))}; qualify one")
        return None
    (enum,) = candidates
    return enum, [e.case.rpartition(".")[2] for e in t.edges if e.case != MATCH_OTHER]


def desugar_match(c: Checker, definition: str, g: Graph, b: Block) -> list[Block]:
    t = b.term
    if not isinstance(t, Match):
        return [b]
    found = match_enum(c, definition, t)
    if found is None:
        return [replace(b, term=Exit("miss", (), t.span))]
    enum, members = found
    listed = [e for e in t.edges if e.case != MATCH_OTHER]
    others = [e for e in t.edges if e.case == MATCH_OTHER]
    dups = sorted({m for m in members if members.count(m) > 1})
    missing = [m for m in c.enums[enum].members if m not in members]
    if dups:
        c.report(t.span, definition, f"cf.Match: {', '.join(dups)} listed twice")
    if len(others) > 1 or (others and t.edges[-1].case != MATCH_OTHER):
        c.report(t.span, definition, "cf.Match: other is the last edge, and only one")
    if not others and missing:
        c.report(t.span, definition, f"cf.Match: {', '.join(missing)} of {enum} have no "
                 "edge and there is no other")
    if others and not missing:
        c.report(others[0].span, definition, f"cf.Match: every member of {enum} is "
                 "listed, so other is never taken")
    if not others:
        # An exhaustive match tests every member but the last, whose edge is
        # the last test's false edge
        *listed, last = listed
        default = replace(last, case=BRANCH_FALSE)
    else:
        default = replace(others[0], case=BRANCH_FALSE)
    if not listed:
        term: Term = (Goto(default.target, t.span) if default.target is not None
                      else Exit("miss", (), t.span))
        return [replace(b, term=term)]
    labels = {x.label for x in g.blocks}
    out: list[Block] = []
    stmts, label, params = b.stmts, b.label, b.params
    for i, e in enumerate(listed):
        nxt = f"{b.label}_match{i + 1}"
        while nxt in labels:
            nxt += "_"
        test = f"match_{b.label}_{i}"
        member = Name(f"{enum}.{members[i]}", e.span)
        stmts = stmts + (Let(test, BOOL, Call("arith.Eq", (t.subject, member), e.span),
                             e.span),)
        no = (default if i == len(listed) - 1
              else Edge(BRANCH_FALSE, Target(nxt, (), t.span), t.span))
        term = Branch(Name(test, e.span), replace(e, case=BRANCH_TRUE), no, t.span, t.comments)
        if i == 0:
            out.append(replace(b, stmts=stmts, term=term))
        else:
            out.append(Block(label, params, stmts, term, t.span))
        stmts, label, params = (), nxt, ()
    return out


# `%o = obj.Allocate L[, %n] : O` (jit.md §3.3): a new object of layout L
# from the allocator its `alloc(SYM)` names, n items for a variable-size one
ALLOCATE = "obj.Allocate"


def allocator_name(layout: str) -> str:
    return f"obj.Alloc{layout}"


def allocator_row(lay: Layout) -> Extern:
    """The row of a layout's allocator: allocation-only (its failure is
    AF's implicit edge), a value of the layout's exact type"""
    ensures = f"  ensures(result.obj.IsExact(result, {lay.exact.name}))\n" if lay.exact else ""
    src = (f"extern {allocator_name(lay.name)}(%n: Size)\n"
           "  -> O\n"
           "  effects(allocates)\n"
           f"{ensures}"
           f"  c {lay.alloc} as value_or_null\n"
           "  evidence(\n"
           f"    review: \"layouts.rop: layout {lay.name} alloc({lay.alloc}).\",\n"
           f"    contract: \"A new {lay.name}, its init fields unset; PyValue_NULL with\"\n"
           "              \"MemoryError when the allocation fails.\");\n")
    (x,) = rop_syntax.parse(src, f"<{ALLOCATE} {lay.name}>").decls
    assert isinstance(x, Extern)
    return replace(x, span=lay.span)


def add_allocators(c: Checker) -> None:
    """Each layout's allocator row, and every `obj.Allocate L[, %n]` as a
    use of it (n is 0 for a fixed-size layout)"""
    for lay in c.layouts.by_name.values():
        if lay.alloc is not None:
            c.externs[allocator_name(lay.name)] = allocator_row(lay)

    def stmt(s: Stmt, where: str) -> Stmt:
        if isinstance(s, Each):
            return replace(s, body=tuple(stmt(b, where) for b in s.body))
        if not (isinstance(s, Let) and isinstance(s.value, Call)
                and s.value.callee == ALLOCATE):
            return s
        e = s.value
        target = e.args[0] if e.args else None
        lay = c.layouts.by_name.get(target.name) if isinstance(target, Name) else None
        if lay is None or lay.alloc is None or len(e.args) > 2:
            c.report(e.span, where, f"{ALLOCATE} L[, %n]: L is a layout that names its "
                     "allocator, alloc(SYM)")
            return s
        n = e.args[1] if len(e.args) == 2 else Nat(0, e.span)
        return replace(s, value=Call(allocator_name(lay.name), (n,), e.span))

    def graph(g: Graph | None, where: str) -> Graph | None:
        if g is None:
            return g
        return replace(g, blocks=tuple(
            replace(b, stmts=tuple(stmt(s, where) for s in b.stmts)) for b in g.blocks))

    for table in (c.arms, c.completions, c.macros):
        for name, d in table.items():
            table[name] = replace(d, graph=graph(d.graph, name))


def expand_member_sets(c: Checker) -> None:
    """Replace each arm stated `over(op: ...)` by one arm per member, in which
    every use of op is the member, and by the rest arm when the set has one.
    The arms keep the declared arm's place, so handler ids stay in definition
    order."""
    arms: dict[str, Arm] = {}
    for a in c.arms.values():
        if a.over is None:
            arms[a.name] = a
            continue
        enum = over_enum(c, a)
        if enum is None:
            arms[a.name] = replace(a, over=None)
            continue
        by_member: dict[str, str] = {}
        for m in a.over.members:
            name = member_arm_name(a.name, m)
            if name in c.arms or name in c.completions:
                c.report(a.over.span, a.name, f"member arm {name} is also declared")
                continue
            by_member[m] = name
            graph = substitute_graph(a.graph, a.over.operand, Name(m, a.over.span))
            arms[name] = replace(a, name=name, graph=graph, over=None, member=m)
        rest = None
        if a.over.rest:
            rest = a.name
            arms[a.name] = replace(a, over=None)
        c.member_sets[a.name] = MemberSet(a.name, a.over.operand, enum, by_member, rest)
    c.arms = arms


def expand_locals_sets(c: Checker) -> None:
    """Add, before each arm stated `over(locals: ...)`, one arm per listed
    member, whose `locals` is the member's letters: the products read each
    of its locals operands' slot classes as that constant.  A member
    qualified by a member of the arm's `over(...)` belongs to that member's
    arm only; an unqualified one to every arm of the declaration.  Run after
    the families' encodings, which give the locals operands."""
    declared: dict[str, list[tuple[str | None, str]] | None] = {}
    arms: dict[str, Arm] = {}
    for a in c.arms.values():
        if a.locals_over is None:
            arms[a.name] = a
            continue
        base = a.name[:-len(a.member) - 1] if a.member is not None else a.name
        if base not in declared:
            declared[base] = check_locals_over(c, a, base)
        members = declared[base]
        enc = c.encodings.get(a.family)
        if members is None or enc is None:
            arms[a.name] = replace(a, locals_over=None)
            continue
        operands = locals_operands(c.families[a.family], enc)
        mine = [letters for q, letters in members if q is None or q == a.member]
        if len(set(mine)) != len(mine):
            c.report(a.locals_over.span, a.name, "over(locals): a member is listed "
                     "twice for one arm")
            arms[a.name] = replace(a, locals_over=None)
            continue
        if mine and not a.locals_over.rest and len(mine) != 2 ** len(operands):
            c.report(a.locals_over.span, a.name, "over(locals): without rest, every "
                     f"combination of {', '.join(n for n, _ in operands)} is a member: "
                     "an install meets any word")
        by_letters: dict[str, str] = {}
        for letters in mine:
            name = member_arm_name(a.name, letters)
            if name in c.arms or name in c.completions:
                c.report(a.locals_over.span, a.name, f"member arm {name} is also "
                         "declared")
                continue
            by_letters[letters] = name
            arms[name] = replace(a, name=name, locals_over=None, locals=letters,
                                 select=())
        arms[a.name] = replace(a, locals_over=None)
        if by_letters:
            c.locals_sets[a.name] = LocalsSet(a.name, operands, by_letters)
    c.arms = arms


def check_locals_over(c: Checker, a: Arm, base: str) -> list[tuple[str | None, str]] | None:
    """The (qualifier, letters) members of a declaration's `over(locals:
    ...)`, or None with a diagnostic"""
    o = a.locals_over
    assert o is not None
    if o.operand != LOCALS:
        c.report(o.span, base, f"over({o.operand}): an arm states one set over an "
                 "enum operand; a second one is over locals")
        return None
    fam = c.families.get(a.family)
    enc = c.encodings.get(a.family)
    if fam is None or enc is None:
        return None
    operands = locals_operands(fam, enc)
    if not operands:
        c.report(o.span, base, f"over(locals): {fam.name} has no home operand of "
                 "type Src or Dst in its head word")
        return None
    if a.observes or a.completion is not None or a.trailing:
        c.report(o.span, base, "over(locals): not an observed, completion or "
                 "trailing arm")
        return None
    if fam.generic is not None and base == f"{fam.name}.{fam.generic}":
        c.report(o.span, base, "over(locals): the generic arm is what a miss and "
                 "a deopt install; it has no members")
        return None
    first = c.member_sets.get(base)
    want = len(operands)
    names = ", ".join(n for n, _ in operands)
    members: list[tuple[str | None, str]] = []
    ok = True
    for m in o.members:
        q, _, letters = m.rpartition(".")
        if q and (first is None or q not in first.arms):
            listed = "" if first is None else f" (one of {', '.join(first.arms)})"
            c.report(o.span, base, f"over(locals): {q} in {m} is not a member of the "
                     f"arm's over(...){listed}")
            ok = False
            continue
        if len(letters) != want or set(letters) - {"T", "L"}:
            c.report(o.span, base, f"over(locals): member {letters} does not match "
                     f"{fam.name}'s locals operands ({names}): {want} letters, each "
                     "T or L")
            ok = False
            continue
        members.append((q or None, letters))
    return members if ok else None


def over_enum(c: Checker, a: Arm) -> str | None:
    """The enum of an `over` operand, or None with a diagnostic"""
    assert a.over is not None
    fam = c.families.get(a.family)
    param = next((p for p in fam.params if p.name == a.over.operand), None) if fam else None
    if param is None or not isinstance(param.type, EnumType):
        c.report(a.over.span, a.name, f"over({a.over.operand}): not an Enum<E> operand "
                 f"of family {a.family}")
        return None
    enum = c.enums.get(param.type.name)
    if enum is None:
        return None
    unknown = [m for m in a.over.members if m not in enum.members]
    if unknown:
        c.report(a.over.span, a.name, f"over({a.over.operand}): {', '.join(unknown)} "
                 f"not a member of {enum.name}")
        return None
    if len(set(a.over.members)) != len(a.over.members):
        c.report(a.over.span, a.name, f"over({a.over.operand}): a member is listed twice")
        return None
    if a.over.rest and len(a.over.members) == len(enum.members):
        c.report(a.over.span, a.name, f"over({a.over.operand}): rest, but every member "
                 f"of {enum.name} is listed")
    if a.observes or a.select or a.completion is not None or a.trailing:
        c.report(a.over.span, a.name, "only an adaptive arm is stated over members: not "
                 "an observed, selected, completion or trailing arm")
        return None
    if fam.generic is not None and a.name == f"{fam.name}.{fam.generic}":
        c.report(a.over.span, a.name, "the generic arm reads the operand: it is not "
                 "stated over members")
        return None
    return enum.name


def substitute_graph(g: Graph, operand: str, member: Name) -> Graph:
    """The graph with every use of the operand replaced by the member"""
    names = {operand: member}
    return replace(g, blocks=tuple(
        replace(b, stmts=tuple(rename_stmt(st, names) for st in b.stmts),
                term=rename_term(b.term, names))
        for b in g.blocks))


def check_enum(c: Checker, e: EnumDecl) -> None:
    if len(set(e.members)) != len(e.members):
        c.report(e.span, e.name, "an enum member is listed twice")


def check_type(c: Checker, t: Type, span: SrcSpan, definition: str) -> None:
    if isinstance(t, EnumType) and t.name not in c.enums:
        c.report(span, definition, f"Enum<{t.name}>: no enum {t.name} is declared")
    elif isinstance(t, LayoutType) and t.layout not in c.layouts.by_name:
        c.report(span, definition, f"Obj<{t.layout}>: no layout {t.layout} is declared")
    elif isinstance(t, WrapType):
        check_type(c, t.arg, span, definition)
    elif isinstance(t, PairType):
        check_type(c, t.first, span, definition)
        check_type(c, t.second, span, definition)


def check_params(c: Checker, params: Iterable[Param], definition: str,
                 taken: Iterable[str] = ()) -> None:
    seen = set(taken)
    for p in params:
        check_type(c, p.type, p.span, definition)
        if p.name in seen or p.name in ENVIRONMENT:
            c.report(p.span, definition, f"parameter {p.name} is defined twice")
        seen.add(p.name)


def check_family(c: Checker, fam: Family) -> None:
    check_params(c, fam.params, fam.name)
    if "." in fam.name:
        c.report(fam.span, fam.name, "a family name is not qualified")
    for name in fam.exits:
        if name not in EXIT_NAMES:
            c.report(fam.span, fam.name, f"exit {name} is not an arm exit (one of: "
                     f"{', '.join(EXIT_NAMES)})")
    if len(set(fam.exits)) != len(fam.exits):
        c.report(fam.span, fam.name, "an exit is listed twice")
    if len(set(fam.events)) != len(fam.events):
        c.report(fam.span, fam.name, "an event is listed twice")
    check_generic(c, fam)
    check_homes(c, fam)
    schemas = feedback_schemas(fam.params)
    if len(schemas) > 1:
        c.report(fam.span, fam.name, "a family has at most one feedback operand")
    if "again" in fam.exits and not schemas:
        c.report(fam.span, fam.name, "exit again needs a feedback operand: its ticket "
                 "is over the family's schema")
    encoding, problems = pack(fam.name, fam.params, c.enums)
    for p, message in problems:
        c.report(p.span, fam.name, message)
    if not problems:
        c.encodings[fam.name] = encoding


def check_homes(c: Checker, fam: Family) -> None:
    """At most one home group, the six homes a word format describes (four
    fields and two more projections); `vacant(...)` names source homes of
    the family; Out<G> wraps a home group."""
    groups = [p for p in fam.params if group_parts(p.type)]
    if len(groups) > 1:
        c.report(fam.span, fam.name, f"a family has at most one home group: "
                 f"{', '.join(p.name for p in groups)}")
    for p in fam.params:
        if is_out(p.type) and not group_parts(p.type):
            c.report(p.span, fam.name, f"operand {p.name}:{type_text(p.type)}: Out "
                     "wraps a home group")
    operands = {q.name: q.type for q in fam.params + home_params(fam.params)}
    if len(set(fam.vacant)) != len(fam.vacant):
        c.report(fam.span, fam.name, "a vacant home is listed twice")
    for n in fam.vacant:
        t = operands.get(n)
        if t is None:
            c.report(fam.span, fam.name, f"vacant({n}): {fam.name} has no operand {n}")
            continue
        root = n.split(".")[0]
        if is_out(operands.get(root)):
            c.report(fam.span, fam.name, f"vacant({n}): {root} is defined, not read")
            continue
        # A span's elements are vacant by the format's flag, not by a home
        inner = t.arg if isinstance(t, WrapType) and t.wrap in (Wrap.Maybe, Wrap.Span) else t
        if not (isinstance(inner, HandleType) and inner.handle in SOURCE_HANDLES
                and inner.handle is not Handle.Args):
            c.report(fam.span, fam.name, f"vacant({n}): operand {n} is "
                     f"{type_text(t)}, not a source home")


def check_generic(c: Checker, fam: Family) -> None:
    """`generic(Arm)`: the shared arm a miss restarts in, which itself does
    not miss.  A family whose arms miss declares one."""
    if fam.generic is None:
        return
    name = f"{fam.name}.{fam.generic}"
    arm = c.arms.get(name)
    if arm is None:
        c.report(fam.span, fam.name, f"generic({fam.generic}): no arm {name}")
        return
    if arm.region is Region.inline:
        c.report(fam.span, fam.name, f"generic({fam.generic}): {name} is inline; "
                 "the generic arm is shared, or split when it leaves the frame")
    if "miss" in arm.contract.exits:
        c.report(fam.span, fam.name, f"generic({fam.generic}): {name} misses; the "
                 "generic arm is where a miss restarts")
    if arm.observes or arm.select:
        c.report(fam.span, fam.name, f"generic({fam.generic}): {name} is selected "
                 "or observes; the generic arm is reached by a miss")


def check_point(c: Checker, p: Point) -> None:
    parts = p.name.split(".")
    fam = c.families.get(parts[0])
    if len(parts) != 2 or fam is None:
        c.report(p.span, p.name, f"point {p.name} does not name a family's point "
                 "(Family.Point)")
        return
    # A point may list a whole group or any of its projections
    operands = {q.name: q.type for q in fam.params + home_params(fam.params)}

    def role(names: tuple[str, ...], what: str, handles: frozenset[Handle]) -> None:
        for n in names:
            t = operands.get(n)
            if t is None:
                c.report(p.span, p.name, f"{what}({n}): {fam.name} has no operand {n}")
                continue
            inner = t.arg if isinstance(t, WrapType) else t
            if handles and not (isinstance(inner, HandleType) and inner.handle in handles):
                c.report(p.span, p.name, f"{what}({n}): operand {n} is "
                         f"{type_text(t)}, not a {what} role")

    role(p.keep, "keep", SOURCE_HANDLES)
    role(p.spent, "spent", SOURCE_HANDLES)
    role(p.defs, "defs", DEST_HANDLES)


def check_contract(c: Checker, contract: Contract, definition: str,
                   params: tuple[Param, ...], edges: Mapping[str, tuple[Param, ...]],
                   exits_allowed: bool, opaque: bool = False) -> None:
    effects = [e.effect for e in contract.effects]
    if len(set(effects)) != len(effects):
        c.report(contract.span, definition, "an effect is listed twice")
    # `releases on (d)` of a destination is the release of d's displaced
    # owner when d names a local's home, which may run Python; when d is a
    # temporary its old owner is vacant by construction.  So the arm's own
    # effect list states the temporary class, and the `on` the local one.
    # A release on any other operand closes a binding on every word.
    types = {p.name: p.type for p in params}
    on_other = [n for e in contract.effects if e.effect is Effect.releases
                for n in e.on if n in types and not is_dst(types[n])]
    if on_other and Effect.runs_python not in effects:
        c.report(contract.span, definition, f"releases on ({', '.join(on_other)}) "
                 "closes an operand's binding, which may run Python: declare "
                 "runs_python")
    # `releases(nodrain)` states, with the row's evidence, that its closes
    # drain nothing (rop_model.EffectDecl): not a row that runs Python, which
    # drains where it returns, nor the release of a local's binding
    for e in contract.effects:
        if not e.nodrain:
            continue
        if Effect.runs_python in effects:
            c.report(e.span, definition, "releases(nodrain) beside runs_python: a row "
                     "that runs Python drains the finalizer queue")
        if e.on:
            c.report(e.span, definition, f"releases(nodrain) on ({', '.join(e.on)}): "
                     "the release of a local's binding may drain")
    # An arm that switches frames (pushes a frame or suspends) runs Python: running the frame
    # is an escape.  The checker verifies the declaration, it never adds it.
    if Effect.switches_frame in effects and Effect.runs_python not in effects:
        c.report(contract.span, definition, "switches_frame pushes or "
                 "suspends a frame, which runs Python: declare runs_python")
    # A row that runs Python writes every field already; any other row names
    # the fields it writes.  The generator computes the set for a visible
    # body, so a bare `writes` states nothing; a body that calls a
    # `writes(*)` row declares `writes(*)` itself.
    if not set(effects) & {Effect.runs_python, Effect.polls, Effect.switches_frame}:
        for e in contract.effects:
            if e.effect is Effect.writes and not e.fields:
                how = ("name the fields it writes, or declare writes(*) with the reason in "
                       "its contract evidence" if opaque else
                       "name the fields its body and callees write")
                c.report(e.span, definition, f"a bare writes means every field: {how}")
    names = {p.name for p in params}
    for e in contract.effects:
        for n in e.on:
            if n not in names:
                c.report(e.span, definition, f"{e.effect.value} on ({n}): no operand {n}")
        check_alias_classes(c, e, definition)
    schemas = feedback_schemas(params)
    for a in contract.feedback:
        root, _, rest = a.field.partition(".")
        if not schemas:
            c.report(a.span, definition, f"{a.mode.value}({a.field}): no feedback "
                     "operand")
        elif root not in FEEDBACK_ROOTS or (rest and root != "entry"):
            c.report(a.span, definition, f"{a.mode.value}({a.field}): not counter, "
                     "entry, handler or entry.<field>")
        elif rest and not any(rest in entry_fields(c, s) for s in schemas):
            known = sorted({f for s in schemas for f in entry_fields(c, s)})
            c.report(a.span, definition, f"{a.mode.value}({a.field}): the schema has no "
                     f"field {rest} (fields: {', '.join(known)})")
    for n in contract.borrows:
        if n not in types or not is_linear(types[n]):
            c.report(contract.span, definition, f"borrows({n}): {n} is not a linear "
                     "parameter")
    for n in contract.spends:
        if n not in types or not is_source(types[n]):
            c.report(contract.span, definition, f"spends({n}): {n} is not a source "
                     "parameter")
    if contract.spends and Effect.writes not in contract.effect_set:
        c.report(contract.span, definition, f"spends({', '.join(contract.spends)}): "
                 "spending a source takes it out of its home; declare writes")
    if (any(a.mode is AccessMode.write for a in contract.feedback)
            and not contract.effect_set & {Effect.writes, Effect.runs_python,
                                            Effect.polls, Effect.switches_frame}):
        c.report(contract.span, definition, "a feedback write writes memory: "
                 "declare writes")
    if contract.exits and not exits_allowed:
        c.report(contract.span, definition, "only an arm declares exits")
    for n in contract.exits:
        if n not in EXIT_NAMES:
            c.report(contract.span, definition, f"exit {n} is not an arm exit")
    # A row runs in the word's environment, so its requires may name it
    for f in contract.requires:
        check_fact(c, f, definition, names | set(ENVIRONMENT))
    for ef in contract.ensures:
        if ef.edge not in edges:
            c.report(ef.span, definition, f"ensures {ef.edge}.{ef.fact.fact}: "
                     f"{ef.edge} is not an exit or case of {definition}")
            continue
        check_fact(c, ef.fact, definition, names | {p.name for p in edges[ef.edge]})


def entry_fields(c: Checker, s: SchemaRef) -> tuple[str, ...]:
    """The fields of a schema's entry layout (`layout ... entry(S)`)"""
    lay = c.layouts.role(s, LayoutRole.entry) if isinstance(s, Schema) else None
    return tuple(f.name for f in lay.fields) if lay is not None else ()


def check_alias_classes(c: Checker, e: EffectDecl, definition: str) -> None:
    """`reads(L.f, L.*)`, `writes(...)`: declared fields and layouts"""
    if e.fields and e.effect not in (Effect.reads, Effect.writes):
        c.report(e.span, definition, f"{e.effect.value}(...): only reads and writes "
                 "name fields")
    for path in e.fields:
        if path == rop_layouts.ANY_FIELD:
            continue
        layout, _, name = path.partition(".")
        if layout not in c.layouts.by_name:
            c.report(e.span, definition, f"{e.effect.value}({path}): no layout {layout}")
        elif name != "*" and c.layouts.field(layout, name) is None:
            c.report(e.span, definition, f"{e.effect.value}({path}): layout {layout} "
                     f"declares no field {name}")


def check_fact(c: Checker, f: FactUse, definition: str, names: set[str]) -> None:
    """A use of a declared fact: its subjects and type argument as the
    declaration states them, each subject an operand in scope"""
    for _, why in rop_facts.check_uses(c.layouts.facts, (f,)):
        c.report(f.span, definition, f"fact {why}")
    for s in f.subjects:
        if s not in names:
            c.report(f.span, definition, f"fact {f.fact}({', '.join(f.subjects)}): "
                     f"no operand {s}")


def check_result(c: Checker, result: Result, definition: str,
                 params: tuple[Param, ...]) -> None:
    if isinstance(result, Returns):
        check_type(c, result.type, result.span, definition)
        return
    seen: set[str] = set()
    for case in result.cases:
        if case.name in seen:
            c.report(case.span, definition, f"case {case.name} is declared twice")
        seen.add(case.name)
        check_params(c, case.params, definition, (p.name for p in params))


def check_constant(c: Checker, x: Extern) -> None:
    """A `const`: a Bool or integer scalar, or a Head, the address of a word
    that no code object holds; a fixed value fits its type"""
    assert isinstance(x.result, Returns) and x.c is not None
    t = x.result.type
    if t == HandleType(Handle.Head):
        return
    if not (isinstance(t, ScalarType) and (t.scalar in INTEGERS or t == BOOL)):
        c.report(x.span, x.name, f"const {x.name}: {type_text(t)} is not Bool, an "
                 "integer or a Head")
        return
    v = x.c.value
    if v is None:
        return
    bits = t.scalar.bits
    signed = t.scalar in SIGNED
    lo, hi = (-(1 << (bits - 1)), (1 << (bits - 1)) - 1) if signed else (0, (1 << bits) - 1)
    if not lo <= v <= hi:
        c.report(x.c.span, x.name, f"const {x.name}: {v} does not fit {type_text(t)}")


def adaptation_shape(result: Result, contract: Contract) -> str | None:
    """The quiet case of a definition shaped as an adaptation: it writes the
    word's feedback and has one case that is not cold and has no payload"""
    if not isinstance(result, Cases):
        return None
    if not any(a.mode is AccessMode.write for a in contract.feedback):
        return None
    quiet = [k for k in result.cases if k.freq is not Freq.cold and not k.params]
    return quiet[0].name if len(quiet) == 1 else None


def counter_shape(contract: Contract) -> bool:
    """Whether a definition's feedback is the word's counter alone"""
    return bool(contract.feedback) and all(a.field == "counter" for a in contract.feedback)


def check_adapts(c: Checker, definition: str, result: Result, contract: Contract,
                 extern: bool) -> None:
    """The declared adaptation role against the body's shape (jit.md §6.3):
    the record and the trace compiler read the declaration, so a definition
    of the shape declares it and a declaration states the shape"""
    role = contract.adapts
    if role == ADAPTS_COUNTER:
        if not extern or not counter_shape(contract):
            c.report(contract.span, definition, "adapts(counter) is an extern's whose feedback "
                     "is the word's counter alone")
        return
    if role is not None:
        shape = adaptation_shape(result, contract)
        if extern:
            c.report(contract.span, definition, "adapts(quiet: ...) is an adaptation macro's")
        elif shape != role:
            c.report(contract.span, definition, f"adapts(quiet: {role}): an adaptation "
                     "writes the word's feedback and leaves by one case that is not cold "
                     f"and has no payload, its quiet case ({shape or 'none here'})")
        return
    if extern and counter_shape(contract):
        c.report(contract.span, definition, "an extern whose feedback is the word's counter "
                 "alone schedules adaptation: declare adapts(counter)")
    elif not extern and (shape := adaptation_shape(result, contract)) is not None:
        c.report(contract.span, definition, "a macro that writes the word's feedback and "
                 f"leaves quietly by {shape} adapts: declare adapts(quiet: {shape})")


def same_kind(a: Type, b: Type) -> bool:
    """Whether a value of type a stands for one of type b: equal types, or
    two handles (an owner passes where a borrow is wanted)"""
    return a == b or isinstance(a, HandleType) and isinstance(b, HandleType)


def check_commutative(c: Checker, x: Extern) -> None:
    """`commutative`: a pure row of two operands of one type, which a rule's
    pattern may match in either order"""
    if not x.pure or len(x.params) != 2 or x.params[0].type != x.params[1].type:
        c.report(x.span, x.name, "commutative is on a pure row of two operands of one type")


_NON_RESTARTABLE_EFFECTS = frozenset((
    Effect.runs_python, Effect.raises, Effect.releases,
    Effect.polls, Effect.switches_frame,
))


def check_restartable(c: Checker, x: Extern) -> None:
    """`restartable`: internal backing-storage mutation only (no Python,
    exceptions, releases, polls, or frame switches), so the enclosing word
    remains cleanly restartable across it."""
    bad = x.contract.effect_set & _NON_RESTARTABLE_EFFECTS
    if bad:
        names = ", ".join(sorted(e.value for e in bad))
        c.report(x.span, x.name, f"restartable extern cannot declare {names}")


_CALL_HOMES_MODES = frozenset((
    "borrow", "transfer", "push_init", "transfer_init", "borrow_retire_error",
))


def check_call_homes(c: Checker, x: Extern) -> None:
    """Validate `call_homes(...)` declarations and enforce that every
    Args-taking `runs_python` call extern without `spends(..., a)` declares
    its caller-home protocol (and a precondition when borrowing across a
    callable dispatch)."""
    args_params = [p for p in x.params if is_args(p.type)]
    has_args = bool(args_params)
    has_frame = any(p.type == HandleType(Handle.Frame) for p in x.params)
    has_thread = any(p.type == HandleType(Handle.Thread) for p in x.params)
    spends_args = any(p.name in x.contract.spends for p in args_params)
    mode = x.call_homes
    if mode is not None:
        if mode not in _CALL_HOMES_MODES:
            c.report(x.span, x.name, f"call_homes({mode}): unknown protocol "
                     f"(expected one of {', '.join(sorted(_CALL_HOMES_MODES))})")
            return
        if not has_args:
            c.report(x.span, x.name, f"call_homes({mode}) requires an Args parameter")
        if mode in ("transfer", "push_init", "transfer_init"):
            if not has_frame:
                c.report(x.span, x.name, f"call_homes({mode}) requires a Frame parameter")
            if x.pure:
                c.report(x.span, x.name, f"call_homes({mode}) cannot be pure")
        if mode == "push_init":
            has_new_frame = (
                (isinstance(x.result, Returns) and x.result.type == HandleType(Handle.NewFrame))
                or (isinstance(x.result, Cases) and any(
                    p.type == HandleType(Handle.NewFrame)
                    for case in x.result.cases for p in case.params))
            )
            if not has_new_frame:
                c.report(x.span, x.name, "call_homes(push_init) must return NewFrame")
    if (x.name.startswith("call.") and has_args
            and Effect.runs_python in x.contract.effect_set and not spends_args):
        if mode is None:
            c.report(x.span, x.name, "Args-taking runs_python call extern without "
                     "spends(..., a) must declare call_homes(...)")
            return
        if mode in ("borrow", "borrow_retire_error"):
            # Callable-dispatch borrowing externs (taking Thread + Frame, excluding
            # call.StarTuple which only materializes *args without invoking fn) must
            # declare a verified precondition proving the target cannot run Python
            # with borrowed caller temporaries (e.g., requires(call.NativeTarget(fn))).
            if has_thread and has_frame and x.name != "call.StarTuple":
                if not x.contract.requires:
                    c.report(x.span, x.name, f"call_homes({mode}) callable-dispatch extern "
                             "must declare a witnessed/verified requires(...) precondition")


def check_extern(c: Checker, x: Extern) -> None:
    if x.kind is RowKind.constant:
        check_constant(c, x)
        return
    check_adapts(c, x.name, x.result, x.contract, True)
    check_params(c, x.params, x.name)
    check_result(c, x.result, x.name, x.params)
    edges = result_cases(x.result)
    if isinstance(x.result, Returns) and x.result.type == BOOL:
        edges = {**edges, "true": (), "false": ()}
    check_contract(c, x.contract, x.name, x.params, edges, False,
                   opaque=True)
    check_no_dst(c, x.params, x.name)
    check_extern_homes(c, x)
    check_call_homes(c, x)
    check_declared_cases(c, x.name, x.result)
    if x.pure:
        check_pure_extern(c, x)
    for why in rop_alloc.declaration_errors(x):
        if not rop_alloc.allocation_only(x.contract):
            c.report(x.span, x.name, f"{x.name} {why}")
    if isinstance(x.result, Returns) and Effect.raises in x.contract.effect_set:
        c.report(x.span, x.name, "a row with one outcome cannot raise: declare its "
                 "error as a case")
    if x.test:
        if not (isinstance(x.result, Returns) and x.result.type == BOOL):
            c.report(x.span, x.name, "test(...) is the true edge of a -> Bool row")
        for f in x.test:
            check_fact(c, f, x.name, {p.name for p in x.params})
    if x.sufficient and (not x.test or x.test_decides):
        c.report(x.span, x.name, "sufficient(...) adds to a test(...) that does not decide")
    for facts in x.sufficient:
        for f in facts:
            check_fact(c, f, x.name, {p.name for p in x.params})
    if x.commutative:
        check_commutative(c, x)
    if x.restartable:
        check_restartable(c, x)
    if x.c is None:
        return
    conv = CONVENTIONS.get(x.c.convention)
    if conv is None:
        c.report(x.c.span, x.name, f"convention {x.c.convention} is not in the "
                 f"catalog (one of: {', '.join(CONVENTIONS)})")
    elif rop_alloc.allocation_only(x.contract):
        for why in rop_alloc.declaration_errors(x):
            c.report(x.c.span, x.name, f"{x.name} {why}")
    elif conv.single != isinstance(x.result, Returns):
        shape = "-> T" if conv.single else "cases(...)"
        c.report(x.c.span, x.name, f"convention {conv.name} maps onto a {shape} row")
    elif isinstance(x.result, Cases) and conv.transfer:
        check_transfer_row(c, x)
    elif isinstance(x.result, Cases) and conv.indexed:
        for case in x.result.cases:
            if len(case.params) > 1:
                c.report(case.span, x.name, f"case {case.name} has {len(case.params)} "
                         f"payload values; {conv.name} gives at most one")
    elif isinstance(x.result, Cases):
        if len(x.result.cases) != len(conv.outcomes):
            c.report(x.c.span, x.name, f"convention {conv.name} has "
                     f"{len(conv.outcomes)} outcomes; the row declares "
                     f"{len(x.result.cases)} cases")
        for case, outcome in zip(x.result.cases, conv.outcomes):
            if len(case.params) != len(outcome.payload):
                c.report(case.span, x.name, f"case {case.name} has {len(case.params)} "
                         f"payload values; outcome {outcome.test.value} of "
                         f"{conv.name} gives {len(outcome.payload)}")
            elif outcome.raised and case.params[-1].type != T(Handle.Err):
                c.report(case.span, x.name, f"case {case.name} is the raised outcome "
                         f"of {conv.name}: its payload is Err")
    if x.c.inline and conv is not None:
        why = inline_refusal(x, conv)
        if why:
            c.report(x.c.span, x.name, f"c {x.c.symbol} cannot be inline: {why}")
    keys = [e.key for e in x.c.evidence]
    for e in x.c.evidence:
        if e.key not in EVIDENCE_KEYS:
            c.report(e.span, x.name, f"evidence {e.key} is not one of: "
                     f"{', '.join(EVIDENCE_KEYS)}")
    if len(set(keys)) != len(keys):
        c.report(x.c.span, x.name, "an evidence item is given twice")
    wild = rop_layouts.ANY_FIELD in [f for e in x.contract.effects
                                     if e.effect is Effect.writes for f in e.fields]
    if wild and not any(e.key == "contract" and "writes(*)" in e.text for e in x.c.evidence):
        c.report(x.c.span, x.name, "writes(*) needs its reason in the contract evidence, "
                 "as `writes(*): <why the fields cannot be named>`")
    missing = [k for k in EVIDENCE_KEYS if k not in keys]
    if missing:
        c.report(x.c.span, x.name, f"c {x.c.symbol} needs evidence: "
                 f"{', '.join(missing)}")


PURE_REFUSED = (Effect.runs_python, Effect.polls, Effect.switches_frame, Effect.releases,
                Effect.writes)


def home_parameter(t: Type) -> bool:
    """Whether a parameter type names homes: a home handle, or a Maybe or
    Span of one"""
    if isinstance(t, WrapType) and t.wrap in (Wrap.Maybe, Wrap.Span):
        return home_parameter(t.arg)
    return isinstance(t, HandleType) and t.handle in HOME_HANDLES


def check_extern_homes(c: Checker, x: Extern) -> None:
    """An extern takes values, never homes (jit.md 3.7): the arm reads a home
    with frame.Use, takes its owner with own.Take or own.Evict, and passes a
    span as a value span (`Span<B>`, `Span<O>`).  The exceptions are
    RETIRING_EXTERNS, HOME_PERMUTATIONS, an Args parameter and the callable
    of CALLEE_TAKERS, which spend it"""
    if x.name in (RETIRING_EXTERNS | HOME_PERMUTATIONS):
        return
    for p in x.params:
        if x.name in CALLEE_TAKERS and p.name == "fn" and p.name in x.contract.spends:
            continue
        t = p.type
        while isinstance(t, WrapType):
            t = t.arg
        # check_no_dst refuses a destination or a group already
        if group_parts(t) or t == PART or t == HandleType(Handle.Dst):
            continue
        if home_parameter(p.type):
            c.report(p.span, x.name, f"extern {x.name}: parameter {p.name} is "
                     f"{type_text(p.type)}, a home: take its value in the arm "
                     "(frame.Use, own.Take, own.Evict; a span as Span<B> or "
                     "Span<O>)")


def check_value_spans(c: Checker, definition: str, graph: Graph) -> None:
    """A value span (`own.Take s : Span<O>`, `frame.Use s : Span<B>`) is
    gathered where the extern that takes it is called, so the call is the
    statement or the terminator right after it, and it is used there only"""
    for b in graph.blocks:
        stmts = list(b.stmts)
        for i, s in enumerate(stmts):
            if not (isinstance(s, Let) and s.value.callee in (TAKE, "frame.Use")
                    and isinstance(s.type, WrapType) and s.type.wrap == Wrap.Span):
                continue
            nxt = stmts[i + 1] if i + 1 < len(stmts) else b.term
            call = nxt.value if isinstance(nxt, Let) else nxt
            uses = sum(isinstance(a, Name) and a.name == s.name
                       for st in graph.blocks for x in (*st.stmts, st.term)
                       for a in (getattr(getattr(x, "value", x), "args", ()) or ()))
            ext = c.externs.get(getattr(call, "callee", ""))
            if (uses != 1 or ext is None or ext.kind is not RowKind.extern
                    or not any(isinstance(a, Name) and a.name == s.name
                               for a in call.args)):
                c.report(s.span, definition, f"{s.name} is a value span: it is "
                         "passed to an extern by the very next statement, once")


def check_pure_extern(c: Checker, x: Extern) -> None:
    """A `pure extern` folds on constants (jit.md 3.7): it may allocate and
    read `init` fields, which no other code changes once the object is
    published, and does nothing else that another operation could see"""
    for e in x.contract.effects:
        if e.effect in PURE_REFUSED:
            c.report(e.span, x.name, f"a pure extern cannot declare {e.effect.value}")
        elif e.effect is Effect.reads:
            if not e.fields:
                c.report(e.span, x.name, "a pure extern reads init fields only: name them "
                         "in reads(...)")
            for path in e.fields:
                f = c.layouts.field_of(path)
                if f is None or f.mutability is not Mutability.init:
                    c.report(e.span, x.name, f"a pure extern reads init fields only; "
                             f"{path} is not one")
    for a in x.contract.feedback:
        if a.mode is AccessMode.write:
            c.report(a.span, x.name, f"a pure extern cannot write feedback ({a.field})")


def check_declared_cases(c: Checker, definition: str, result: Result) -> None:
    for case in result.cases if isinstance(result, Cases) else ():
        if case.name == ALLOC_FAILED:
            c.report(case.span, definition, f"case {ALLOC_FAILED} is the generated "
                     "failure of an allocation-only row or macro; declare allocates")


def add_alloc_edges(c: Checker) -> None:
    """The effective declarations of the allocation-only rows and macros,
    and the edge to a generated failure block at every use (rop_alloc).  A
    macro declared allocates allocates in its body; an arm's generated
    raise is an exit of its family."""
    for name, x in c.externs.items():
        c.externs[name] = replace(x, result=rop_alloc.effective_result(x))
    for name, m in c.macros.items():
        c.macros[name] = replace(m, result=rop_alloc.effective_result(m))

    def callee_of(name: str) -> Extern | Macro | None:
        return c.externs.get(name) or c.macros.get(name)

    for name, m in c.macros.items():
        if m.graph is None:
            continue
        graph, errors = rop_alloc.desugar(m.graph, callee_of, in_macro=True)
        for span, message in errors:
            c.report(span, name, message)
        c.macros[name] = replace(m, graph=graph)
        # A free-threaded body has the contract of the macro; it may leave
        # the allocation to the generic path
        if (allocation_only(m.contract) and m.build is not Build.free_threaded
                and not rop_alloc.has_implicit_edge(graph)):
            c.report(m.contract.span, name, f"{name} declares allocates, but nothing in "
                     "its body can fail to allocate")
    for table in (c.arms, c.completions):
        for name, a in table.items():
            graph, errors = rop_alloc.desugar(a.graph, callee_of, in_macro=False)
            for span, message in errors:
                c.report(span, name, message)
            table[name] = replace(a, graph=graph)
            fam = c.families.get(a.family)
            if (rop_alloc.has_implicit_edge(graph) and fam is not None
                    and "raise" not in fam.exits):
                c.report(a.span, name, f"{name} can fail to allocate, but family "
                         f"{fam.name} has no exit raise")


def arm_exits(arm: Arm) -> frozenset[str]:
    """An arm's declared exits, and raise if an allocation in it can fail"""
    exits = frozenset(arm.contract.exits)
    return exits | {"raise"} if rop_alloc.has_implicit_edge(arm.graph) else exits


def inline_refusal(x: Extern, conv: Convention) -> str | None:
    """Why a row cannot be declared inline: the generator writes its
    out-of-line copy from the declared signature, so the call must be a
    plain C call whose arguments are the declared parameters, then the out
    parameter of its convention, if it has one"""
    if conv.transfer or conv.indexed:
        return f"convention {conv.name} leaves the word or indexes its result"
    return None


def check_no_dst(c: Checker, params: tuple[Param, ...], definition: str) -> None:
    """Only `publish` writes homes: no row or macro takes a destination.
    A row takes a projection of a home group as a Src, never the group."""
    for p in params:
        t = p.type
        while isinstance(t, WrapType):
            t = t.arg
        if group_parts(t) or t == PART:
            c.report(p.span, definition, f"parameter {p.name}:{type_text(p.type)}: a "
                     "row takes one home of a group, a projection g.p, as a Src")
            continue
        if t == DST:
            c.report(p.span, definition, f"parameter {p.name}:{type_text(p.type)}: a "
                     "row cannot write a home; return the value and publish it")


def check_transfer_row(c: Checker, x: Extern) -> None:
    """A transfer row's cases are the exits its callee performs, each with
    that exit's payload; a raise's point is the arm's."""
    assert isinstance(x.result, Cases)
    for case in x.result.cases:
        kind = TRANSFER_EXITS.get(case.name)
        if kind is None:
            c.report(case.span, x.name, f"case {case.name} of a transfer row names "
                     f"the exit its callee performs (one of: "
                     f"{', '.join(TRANSFER_EXITS)})")
            continue
        want = tuple(w for w in EXIT_PAYLOAD[EXIT_NAMES[kind]] if w != T(Handle.Point))
        have = tuple(p.type for p in case.params)
        if have != want:
            c.report(case.span, x.name, f"case {case.name}: {exit_label(kind)} carries "
                     f"({', '.join(type_text(w) for w in want if w is not None)})")


def check_macro(c: Checker, m: Macro) -> None:
    check_params(c, m.params, m.name)
    check_no_dst(c, m.params, m.name)
    check_result(c, m.result, m.name, m.params)
    edges = result_cases(m.result)
    if isinstance(m.result, Returns) and m.result.type == BOOL:
        edges = {**edges, "true": (), "false": ()}
    check_contract(c, m.contract, m.name, m.params, edges, False)
    check_adapts(c, m.name, m.result, m.contract, False)
    if m.test:
        if not (isinstance(m.result, Returns) and m.result.type == BOOL):
            c.report(m.span, m.name, "test(...) is the true result of a -> Bool macro")
        for f in m.test:
            check_fact(c, f, m.name, {p.name for p in m.params})
    if m.graph is not None:
        check_graph(c, m.name, m.graph, m.params, None, m)
        for b in m.graph.blocks:
            if b.outline:
                c.report(b.span, m.name, f"{b.label} outline: a macro's blocks are "
                         "its consumers'; outline the consumer's block")


# What a critical section must not do: LOCK_OBJECT is a try-lock that the
# thread holds until the body's exit, so the body neither leaves the
# instruction nor lets anything run that could wait for the lock
LOCKED_FORBIDDEN = frozenset((Effect.runs_python, Effect.polls, Effect.switches_frame,
                              Effect.releases, Effect.allocates, Effect.raises))


def check_locked(c: Checker, m: Macro) -> None:
    """`locked(p) else CASE` (jit.md §3.7): p is an object parameter, CASE
    a case with no values, and the body is straight-line work on fields
    with branches and cases only"""
    assert m.locked is not None
    lk = m.locked
    param = next((p for p in m.params if p.name == lk.param), None)
    if param is None:
        c.report(lk.span, m.name, f"locked({lk.param}): no parameter %{lk.param}")
    elif not (isinstance(param.type, LayoutType)
              or param.type in (HandleType(Handle.B), HandleType(Handle.O))):
        c.report(lk.span, m.name, f"locked({lk.param}): the lock is an object's, and "
                 f"%{lk.param} is {type_text(param.type)}")
    if not isinstance(m.result, Cases):
        c.report(lk.span, m.name, "locked(...) is a clause of a macro with cases")
    else:
        busy = next((k for k in m.result.cases if k.name == lk.busy), None)
        if busy is None:
            c.report(lk.span, m.name, f"locked(...) else {lk.busy}: no case {lk.busy}")
        elif busy.params:
            c.report(lk.span, m.name, f"locked(...) else {lk.busy}: the case taken when "
                     "the lock is not has no values")
    if m.c_symbol is not None:
        c.report(lk.span, m.name, "locked(...): a locked macro has no C function; "
                 "its uses take the lock")
    # The macros the body expands, whose blocks run under the lock too
    bodies, work = [], [m.name]
    while work:
        name = work.pop()
        if name in bodies:
            continue
        bodies.append(name)
        work.extend(sorted(c.callees.get(name, ())))
    for name in bodies:
        if c.macros[name].graph is not None:
            check_locked_body(c, m, c.macros[name].graph)


def graph_calls(graph: Graph) -> Iterator[tuple[str, SrcSpan]]:
    """The callee and span of every call of a graph, in a let or a status
    call"""
    for b in graph.blocks:
        for s in flat_stmts(b.stmts):
            if isinstance(s, Let) and isinstance(s.value, Call):
                yield s.value.callee, s.span
        if isinstance(b.term, CallTerm):
            yield b.term.callee, b.term.span


def check_builds(c: Checker) -> None:
    """A row that exists only in the free-threaded build is called only
    from a macro's free_threaded body, and no body calls such a body by its
    table entry: a use names the macro, and flatten picks the body for the
    build it lowers for (jit.md §3.7)"""
    for m in c.macros.values():
        ft = c.macros.get(free_threaded_entry(m.name))
        if m.build is not Build.gil or ft is None or not isinstance(m.result, Cases):
            continue
        used = set()
        for name in (m.name, ft.name):
            if name in c.graphs:
                used |= c.graphs[name].exits_used
        for n in sorted({k.name for k in m.result.cases} - used):
            c.report(m.span, m.name, f"declared case {n} is reached by neither build's body")
    for table in (c.arms, c.completions, c.macros):
        for name, d in table.items():
            if d.graph is None:
                continue
            ft = isinstance(d, Macro) and d.build is Build.free_threaded
            for callee, span in graph_calls(d.graph):
                x = c.externs.get(callee)
                if x is not None and x.build is Build.free_threaded and not ft:
                    c.report(span, name, f"{callee} exists only in the "
                             "free-threaded build: only a free_threaded body calls it")
                m = c.macros.get(callee)
                if m is not None and m.build is Build.free_threaded:
                    c.report(span, name, f"{callee} is a free-threaded body: call "
                             f"{callee.removesuffix('.' + Build.free_threaded.value)}")


def check_locked_body(c: Checker, m: Macro, graph: Graph) -> None:
    for b in graph.blocks:
        for s in flat_stmts(b.stmts):
            if isinstance(s, Guard):
                c.report(s.span, m.name, "cf.Check in a locked macro: a miss would leave "
                         "with the lock held; branch to a case")
            elif isinstance(s, Let) and isinstance(s.value, Call):
                check_locked_call(c, m, s.value.callee, s.span)
        t = b.term
        if isinstance(t, CallTerm):
            check_locked_call(c, m, t.callee, t.span)
        for e in term_edges(t):
            if e.miss:
                c.report(e.span, m.name, "a miss in a locked macro would leave with the "
                         "lock held; branch to a case")


def check_locked_call(c: Checker, m: Macro, callee: str, span: SrcSpan) -> None:
    if callee == "own.Close":
        c.report(span, m.name, "own.Close in a locked macro: a deallocation can run "
                 "Python; close after the use")
        return
    target = c.externs.get(callee) or c.macros.get(callee)
    if target is None:
        return
    bad = target.contract.effect_set & LOCKED_FORBIDDEN
    if bad:
        c.report(span, m.name, f"{callee} in a locked macro "
                 f"({', '.join(sorted(x.value for x in bad))}): the body runs while "
                 "the lock is held")
    if isinstance(target, Macro) and target.locked is not None and target is not m:
        c.report(span, m.name, f"{callee} in a locked macro: one lock at "
                 "a time")


def check_fact_decl(c: Checker, d: FactDecl) -> None:
    """A fact declaration: its subjects as parameters, at most one type
    parameter, the same subjects and type parameters as the fact's first
    declaration, implications of declared facts, and a body, if any, that
    reads and yields a Bool"""
    alternatives = c.layouts.facts[d.fact]
    first = alternatives[0]
    where = f"fact {d.fact}" + (
        f"#{alternatives.index(d) + 1}" if len(alternatives) > 1 else "")
    check_params(c, d.params, where)
    if len(d.type_params) > 1:
        c.report(d.span, where, f"fact {d.fact} takes at most one type parameter")
    if len(d.params) != len(first.params) or len(d.type_params) != len(first.type_params):
        c.report(d.span, where, f"fact {d.fact} has the subjects and type parameters of "
                 f"its first declaration at {first.span}")
    if d.graph is None and len(alternatives) > 1:
        c.report(d.span, where, f"fact {d.fact} has no body, so it has one declaration")
    names = {p.name for p in d.params}
    for i in d.implies:
        check_fact(c, i.fact, where, names)
        if i.unless_inline is not None and i.unless_inline not in d.type_params:
            c.report(i.fact.span, where, f"unless inline({i.unless_inline}): "
                     f"{i.unless_inline} is not a type parameter of {d.fact}")
    for path in d.reads:
        if c.layouts.field_of(path) is None:
            c.report(d.span, where, f"reads({path}): no such field")
    if d.graph is None:
        return
    m = Macro(where, (), d.params, Returns(BOOL, d.span),
              Contract((EffectDecl(Effect.reads),)), d.graph, d.span)
    check_graph(c, where, d.graph, d.params, None, m, frozenset(d.type_params))
    for b in d.graph.blocks:
        for s in flat_stmts(b.stmts):
            if isinstance(s, Let) and isinstance(s.value, Call):
                check_pure(c, where, s.value)
        if isinstance(b.term, (Branch, Goto)) or (isinstance(b.term, Exit)
                                                   and b.term.kind == RESULT_CASE):
            continue
        c.report(b.term.span, where, "a fact definition branches and exits with a Bool")


def check_pure(c: Checker, where: str, e: Call) -> None:
    """A fact definition reads: field loads, feedback loads, compares and
    the rows and macros that only read"""
    if e.callee in FIELD_OPS:
        if e.callee in (STORE_FIELD, INIT_FIELD, *rop_layouts.SLOT_STORES):
            c.report(e.span, where, f"{e.callee} in a fact definition, which only reads")
        return
    callee = c.externs.get(e.callee) or c.macros.get(e.callee)
    if callee is not None and not callee.contract.effect_set <= READ_ONLY_EFFECTS:
        c.report(e.span, where, f"{e.callee} in a fact definition, which only "
                 "reads")


# The roles of a delegation chain (`chain(...)`, rop_model.Arm.chain) and the
# row whose entry a chain entry runs for each level
CHAIN_ROLES = {"resume": "YieldFrom", "send": "Send"}
CHAIN_ENTRY_ROW = "frame.EnterGenerator"


def arm_terms(a: Arm) -> Iterable[Any]:
    for b in a.graph.blocks:
        yield b.term


def arm_callees(a: Arm) -> set[str]:
    """The rows and macros that the arm calls, by status call or in a let"""
    callees = {t.callee for t in arm_terms(a) if isinstance(t, CallTerm)}
    for b in a.graph.blocks:
        for s in flat_stmts(b.stmts):
            if isinstance(s, Let) and isinstance(s.value, Call):
                callees.add(s.value.callee)
    return callees


def check_chain_role(c: Checker, a: Arm) -> None:
    """A `resume` arm suspends its generator by `exit yield`; a `send` arm
    enters a generator by CHAIN_ENTRY_ROW, whose child returns through the
    family's completion.  Neither observes: an observed level runs its own
    words."""
    if a.chain not in CHAIN_ROLES:
        c.report(a.span, a.name, f"chain({a.chain}): a chain role is one of "
                 f"{', '.join(CHAIN_ROLES)}")
        return
    if a.family != CHAIN_ROLES[a.chain]:
        c.report(a.span, a.name, f"chain({a.chain}) is an arm of family "
                 f"{CHAIN_ROLES[a.chain]}")
    if a.observes:
        c.report(a.span, a.name, "an observer is not part of a chain: an observed "
                 "level runs its own words")
    exits = [t for t in arm_terms(a) if isinstance(t, Exit)]
    if a.chain == "resume" and not any(t.kind == "yield" for t in exits):
        c.report(a.span, a.name, "chain(resume): the arm suspends its generator "
                 "(exit yield)")
    if a.chain == "send" and (
            not any(t.kind == "enter" and t.complete is not None for t in exits)
            or CHAIN_ENTRY_ROW not in arm_callees(a)):
        c.report(a.span, a.name, f"chain(send): the arm enters a generator by "
                 f"{CHAIN_ENTRY_ROW} (exit enter ... complete)")


def check_chain_roles(c: Checker) -> None:
    """At most one arm plays each role: the chain entry and the suspension
    read the roles as single handler ids"""
    for role in CHAIN_ROLES:
        arms = [a for a in c.arms.values() if a.chain == role]
        for a in arms[1:]:
            c.report(a.span, a.name, f"chain({role}) is {arms[0].name}'s already")


# Signatures (`arm F.A(args: [obj: Src], container: Src<list>)`)

# The rows that read only a call's self slot, to which an arm that refines
# its Args may pass them whole (Python/register_ops/lib/call.rop)
SELF_SLOT_ROWS = frozenset(("frame.HasSelf", "frame.SelfOperand"))


@dataclass(frozen=True)
class ElementRef:
    """Element `index` of the refined list `operand`"""
    operand: str
    index: int
    test: OperandTest | None


def arm_elements(a: Arm) -> dict[str, ElementRef]:
    """The elements of an arm's refined lists, by name; a refined `args` also
    names its call's self slot"""
    out = {e.name: ElementRef(r.operand, i, e.test)
           for r in a.signature if r.elements for i, e in enumerate(r.elements)}
    if any(r.operand == "args" and r.elements is not None for r in a.signature):
        out[SELF_ELEMENT] = ElementRef("args", -1, None)
    return out


def refined_lists(a: Arm) -> dict[str, int]:
    """Each list an arm refines, with its declared length"""
    return {r.operand: len(r.elements) for r in a.signature if r.elements is not None}


def operand_tests(a: Arm) -> list[tuple[str, OperandTest]]:
    """Each declared type of an arm, on a family operand or an element, with
    the home it types"""
    out = [(r.operand, r.test) for r in a.signature if r.test is not None]
    out += [(e.name, e.test) for r in a.signature if r.elements
            for e in r.elements if e.test is not None]
    return out


def test_facts(subject: str, t: OperandTest) -> list[tuple[str, BuiltinType | None, str]]:
    """The facts a declared type grants at the arm's entry (TestKind)"""
    if t.kind is TestKind.exact:
        return [(rop_facts.IS_EXACT, t.builtin, subject)]
    if t.kind is TestKind.index:
        return [(rop_facts.IS_TAGGED_INDEX, None, subject)]
    if t.kind is TestKind.exception:
        return [(rop_facts.IS_EXCEPTION, None, subject)]
    return []


def list_capacity(enc: Encoding, operand: str) -> int:
    """The most elements a list operand's count field can hold"""
    p = next(p for p in enc.placements if p.operand == operand)
    return (1 << sum(s.width for s in p.slots)) - 1


def check_signature(c: Checker, a: Arm, fam: Family) -> None:
    operands = {p.name: p.type for p in fam.params}
    seen: set[str] = set()
    names: set[str] = set()
    for r in a.signature:
        t = operands.get(r.operand)
        if t is None:
            c.report(r.span, a.name, f"{r.operand} is not an operand of {fam.name}")
            continue
        if r.operand in seen:
            c.report(r.span, a.name, f"the signature refines {r.operand} twice")
        seen.add(r.operand)
        if r.elements is not None:
            if not (is_args(t) or is_span_of_sources(t)):
                c.report(r.span, a.name, f"{r.operand}: {type_text(t)} is not a list: only "
                         "an Args or Span<Src> operand has elements")
                continue
            enc = c.encodings.get(fam.name)
            capacity = list_capacity(enc, r.operand) if enc else None
            if capacity is not None and len(r.elements) > capacity:
                c.report(r.span, a.name, f"{r.operand} names {len(r.elements)} elements, "
                         f"but its count field holds at most {capacity}")
            for e in r.elements:
                if e.name in operands or e.name in names or e.name in ENVIRONMENT:
                    c.report(e.span, a.name, f"element {e.name} is already a name of the "
                             "arm: an element needs a name of its own")
                names.add(e.name)
                if e.test is not None:
                    check_test(c, a, e.name, SRC, e.test, e.span)
            continue
        assert r.test is not None
        check_test(c, a, r.operand, t, r.test, r.span)


def is_span_of_sources(t: Type) -> bool:
    return (isinstance(t, WrapType) and t.wrap is Wrap.Span
            and isinstance(t.arg, HandleType) and t.arg.handle is Handle.Src)


def check_test(c: Checker, a: Arm, name: str, t: Type, test: OperandTest,
               span: SrcSpan) -> None:
    """A declared type fits its operand: a value type on a source home, a
    member set on an enum operand"""
    inner = t.arg if isinstance(t, WrapType) and t.wrap is Wrap.Maybe else t
    if test.kind is TestKind.members:
        if inner != EnumType(test.enum or ""):
            c.report(span, a.name, f"{name}: {test_text(test)} refines an "
                     f"Enum<{test.enum}> operand, not {type_text(t)}")
            return
        known = c.enums.get(test.enum or "")
        unknown = [m for m in test.members if known is None or m not in known.members]
        if unknown:
            c.report(span, a.name, f"{name}: {', '.join(unknown)} is not a member of "
                     f"{test.enum}")
        return
    # A Maybe<Src> may be vacant, so a value type, asserted at the entry,
    # names only a source that always holds a value
    if t != SRC:
        c.report(span, a.name, f"{name}: {test_text(test)} types a source home, not "
                 f"{type_text(t)}")
        return
    if test.kind is TestKind.exact and test.builtin is not None and test.builtin.inline:
        c.report(span, a.name, f"{name}: Src<{test.builtin.name}> may be an inline word; a "
                 "declared type names an object type")


def macro_self_slot_params(c: Checker) -> dict[str, frozenset[str]]:
    """Each macro's Args parameters that it passes only to the self-slot rows
    (SELF_SLOT_ROWS), directly or through such macros"""
    out: dict[str, frozenset[str]] = {}
    changed = True
    while changed:
        changed = False
        for m in c.macros.values():
            if m.graph is None:
                continue
            ok = frozenset(p.name for p in m.params if is_args(p.type)
                           and not list_uses(c, m.graph, p.name, out))
            if out.get(m.name) != ok:
                out[m.name] = ok
                changed = True
    return out


def list_uses(c: Checker, graph: Graph, name: str,
              self_slot: Mapping[str, frozenset[str]]) -> list[tuple[SrcSpan, str]]:
    """The calls that receive the list `name` whole and may read its
    elements: every call but a self-slot row's, a self-slot macro's, the
    count, a range move and a row that spends it"""
    found = []
    for b in graph.blocks:
        calls = [s.value for s in flat_stmts(b.stmts)
                 if isinstance(s, Let) and isinstance(s.value, Call)]
        if isinstance(b.term, CallTerm):
            calls.append(b.term)
        for call in calls:
            callee, args = call.callee, call.args
            for i, arg in enumerate(args):
                if not (isinstance(arg, Name) and arg.name == name):
                    continue
                if callee in SELF_SLOT_ROWS or callee in ("val.Count", TAKE_RANGE):
                    continue
                row = c.externs.get(callee) or c.macros.get(callee)
                if row is None or i >= len(row.params):
                    found.append((call.span, callee))
                    continue
                param = row.params[i].name
                if param in row.contract.spends or param in self_slot.get(callee, ()):
                    continue
                found.append((call.span, callee))
    return found


def check_list_passing(c: Checker, a: Arm, self_slot: Mapping[str, frozenset[str]]) -> None:
    """An arm that refines a list passes it whole only to the rows that spend
    it and to the self-slot rows; the rows that use its elements take their
    values"""
    for operand in refined_lists(a):
        for span, callee in list_uses(c, a.graph, operand, self_slot):
            c.report(span, a.name, f"{callee} receives {operand}, which the arm refines: "
                     f"pass the element values it reads, not the list")


def check_element_use(c: Checker, a: Arm) -> None:
    """An element is borrowed in its home (frame.Use); the list's retirement
    covers its owner, so it is not taken or retired by itself"""
    elements = arm_elements(a)
    if not elements:
        return
    for b in a.graph.blocks:
        for st in flat_stmts(b.stmts):
            if (isinstance(st, Let) and isinstance(st.value, Call)
                    and st.value.callee in TAKES and st.value.args
                    and isinstance(st.value.args[0], Name)
                    and st.value.args[0].name in elements):
                c.report(st.value.span, a.name, f"own.Take {st.value.args[0].name}: an "
                         f"element's owner is retired with its list "
                         f"({elements[st.value.args[0].name].operand})")
            if isinstance(st, Publish):
                for d in st.debts:
                    if d.subject in elements:
                        c.report(d.span, a.name, f"retire {d.kind.value} {d.subject}: an "
                                 f"element is retired with its list "
                                 f"({elements[d.subject].operand})")
                for bd in st.bindings:
                    if bd.target in elements:
                        c.report(bd.span, a.name, f"{bd.target} is an element, a source: "
                                 "the arm does not write it")


def check_arm(c: Checker, a: Arm) -> None:
    parts = a.name.split(".")
    fam = c.families.get(parts[0])
    if len(parts) != 2 or fam is None:
        c.report(a.span, a.name, f"arm {a.name} does not name a family's arm "
                 "(Family.Arm)")
        return
    if a.gates and not a.observes:
        c.report(a.span, a.name, "only an observer (observes) gates its family")
    if a.trailing and (a.observes or a.select or a.entry is not None):
        c.report(a.span, a.name, "a trailing arm belongs to the instruction before "
                 "it: it is not selected, observed or adaptive, and fires no event")
    if a.chain is not None:
        check_chain_role(c, a)
    check_in_place(c, a, fam)
    check_poly(c, a, fam)
    edges = {n: () for n in a.contract.exits}
    check_contract(c, a.contract, a.name, fam.params, edges, True)
    for n in a.contract.exits:
        if n not in fam.exits:
            c.report(a.contract.span, a.name, f"exit {n} is not an exit of family "
                     f"{fam.name} ({', '.join(fam.exits)})")
    frame_exits = sorted(set(a.contract.exits) & FRAME_EXITS)
    if a.region is Region.shared and frame_exits:
        c.report(a.contract.span, a.name, f"a shared arm completes the word in a stub, "
                 f"which cannot leave the frame ({', '.join(frame_exits)}): make it "
                 "split")
    dimensions = [select_dimension(m) for m in a.select]
    for d in sorted({d for d in dimensions if dimensions.count(d) > 1}):
        c.report(a.span, a.name, f"select names two members of dimension {d}; one "
                 "holds")
    if {Select.present, Select.absent} & set(a.select) and not optional_sources(fam):
        c.report(a.span, a.name, f"select names an optional operand's presence, but "
                 f"{fam.name} has no Maybe<Src> operand")
    if a.observes:
        check_observer(c, a, fam)
    check_signature(c, a, fam)
    check_element_use(c, a)
    check_graph(c, a.name, a.graph, fam.params + element_params(a), fam, None)


def check_in_place(c: Checker, a: Arm, fam: Family) -> None:
    """`in_place`: a specialized arm that runs a Python frame in this
    evaluator, with no test of a PEP 523 hook.  Installing a hook rewrites its
    words to the family's generic arm, so it misses to one."""
    generic = fam.generic is not None and a.name == f"{fam.name}.{fam.generic}"
    if a.in_place and (generic or a.observes or "miss" not in a.contract.exits):
        c.report(a.span, a.name, "in_place: only a specialized arm that misses to "
                 "its family's generic arm enters a frame in place")


def check_poly(c: Checker, a: Arm, fam: Family) -> None:
    """`poly`: a specialized polymorphic dispatch arm that reads the site's
    _PyFbPoly table instead of appending itself as a feedback observation."""
    generic = fam.generic is not None and a.name == f"{fam.name}.{fam.generic}"
    if a.poly and (generic or a.observes or not a.contract.feedback):
        c.report(a.span, a.name, "poly: only a specialized arm with feedback "
                 "reads the site's poly table")


def observer_of(arms: Iterable[Arm], family: str) -> Arm | None:
    """The family's observer arm (`observes`): the observing evaluator runs
    it for the words of the family's other arms"""
    return next((a for a in arms if a.family == family and a.observes), None)


def check_observer(c: Checker, a: Arm, fam: Family) -> None:
    """An observer arm runs, in the observing evaluator, for the words of a
    family that has events; nothing selects or installs it, and it adapts
    nothing.  A family has one."""
    others = [b.name for b in c.arms.values()
              if b.family == fam.name and b.observes and b.name != a.name]
    if others and others[0] < a.name:
        c.report(a.span, a.name, f"{fam.name} has two observed wrappers "
                 f"({others[0]}, {a.name})")
    if not fam.events:
        c.report(a.span, a.name, f"an observed wrapper needs its family's events: "
                 f"{fam.name} declares no events(...)")
    if a.select:
        c.report(a.span, a.name, "an observed wrapper is not selected statically")
    adapting = sorted(set(a.contract.exits) & {"miss", "again"})
    if adapting:
        c.report(a.contract.span, a.name, f"an observed wrapper adapts nothing "
                 f"({', '.join(adapting)})")


# Exits that leave the word's frame, which a completion stub's status
# (g1a/abi.md) cannot report
FRAME_EXITS = frozenset({"enter", "return", "yield", "exit"})
# A completion arm runs after its child finished, from inside a transfer: it
# neither leaves the frame nor restarts the word
COMPLETION_EXITS = frozenset({"next", "branch", "jump", "raise", "unwind", "redirect"})


def check_completion_arm(c: Checker, a: Arm) -> None:
    """`arm F.A completion(P)`: runs in the consumer's frame when a
    generator that F's word entered returns, with the child's value, from
    the homes of P, the resume point of that enter.  A family has at most
    one plain completion and one observed one, which the observing
    evaluator runs."""
    assert a.completion is not None
    for b in a.graph.blocks:
        if b.outline:
            c.report(b.span, a.name, f"{b.label} outline: a completion returns to "
                     "its caller and has no function of its own to tail-call")
    parts = a.name.split(".")
    fam = c.families.get(parts[0])
    if len(parts) != 2 or fam is None:
        c.report(a.span, a.name, f"arm {a.name} does not name a family's arm "
                 "(Family.Arm)")
        return
    edges = {n: () for n in a.contract.exits}
    check_contract(c, a.contract, a.name, fam.params, edges, True)
    for n in a.contract.exits:
        if n not in fam.exits:
            c.report(a.contract.span, a.name, f"exit {n} is not an exit of family "
                     f"{fam.name} ({', '.join(fam.exits)})")
    refused = sorted(set(a.contract.exits) - COMPLETION_EXITS)
    if refused:
        c.report(a.contract.span, a.name, f"a completion runs after its child "
                 f"returned; it cannot leave the frame or restart the word "
                 f"({', '.join(refused)})")
    if a.select or a.entry is not None:
        c.report(a.span, a.name, "a completion is not selected and holds no recipe")
    p = c.points.get(a.completion)
    if p is None or p.family != fam.name:
        c.report(a.span, a.name, f"completion({a.completion}): no point "
                 f"{a.completion} of {fam.name}")
    elif p.frame != FrameRole.caller or p.pc != PcRole.next_head or len(p.defs) > 1:
        c.report(a.span, a.name, f"completion({p.name}): the point is "
                 f"({p.frame.value}, {p.pc.value}) with {len(p.defs)} definitions; a "
                 "resume point is (caller, next_head) with at most one")
    same = [b for b in c.completions.values()
            if b.family == fam.name and b.observes == a.observes]
    if same[0] is not a:
        kind = "observed" if a.observes else "plain"
        c.report(a.span, a.name, f"{fam.name} has two {kind} completions "
                 f"({same[0].name}, {a.name})")
    if a.observes:
        if not fam.events:
            c.report(a.span, a.name, f"an observed completion needs its family's "
                     f"events: {fam.name} declares no events(...)")
        if not any(b.family == fam.name and not b.observes
                   for b in c.completions.values()):
            c.report(a.span, a.name, f"an observed completion needs a plain one: "
                     f"{fam.name} has none")
    check_graph(c, a.name, a.graph, fam.params, fam, None)


def completion_of(program: "Program", family: str, observes: bool = False) -> Arm | None:
    """The family's plain completion, or its observed one"""
    return next((a for a in program.completions.values()
                 if a.family == family and a.observes == observes), None)


def select_dimension(m: Select) -> str:
    return next(d for d, members in SELECT_DIMENSIONS.items() if m in members)


def check_selection(c: Checker, fam: Family) -> None:
    """Arms chosen by static evidence: every combination of the dimensions
    the family's arms name is admitted by exactly one arm.  A trailing arm
    is the assembler's, and no lowering selects it; nor a slot-class member,
    which the executing copy chooses for its declared arm."""
    arms = [a for a in c.arms.values()
            if a.name.split(".")[0] == fam.name and not a.observes
            and not a.trailing and a.locals is None]
    if not any(a.select for a in arms):
        return
    if "miss" in fam.exits:
        c.report(fam.span, fam.name, "a family whose arms are selected statically "
                 "has no miss")
    named = sorted({select_dimension(m) for a in arms for m in a.select})
    for combo in itertools.product(*(SELECT_DIMENSIONS[d] for d in named)):
        admitting = [a.name for a in arms
                     if all(m in combo for m in a.select)]
        if len(admitting) != 1:
            which = ", ".join(m.value for m in combo)
            c.report(fam.span, fam.name, f"selection ({which}) is admitted by "
                     f"{len(admitting)} arms" + (f" ({', '.join(admitting)})"
                                                  if admitting else "") +
                     "; exactly one admits it")


# Graphs

@dataclass
class Scope:
    """One graph's names and what the walk has found."""
    definition: str
    family: Family | None
    macro: Macro | None
    exits: frozenset[str]
    types: dict[str, Type]
    defs: dict[str, tuple[str, int]]      # name -> (block, statement index)
    blocks: dict[str, Block]
    used_exits: set[str] = field(default_factory=set)
    idom: dict[str, str | None] = field(default_factory=dict)
    callees: set[str] = field(default_factory=set)
    # A fact definition's type parameters (`fact obj.IsExact<T>`): obj.TypeObject T
    type_params: frozenset[str] = frozenset()


# The exits that leave an arm by a tail call of a cold routine (the miss
# adapter, process_error, the redirect and again dispatches): an edge whose
# every path ends in one is cold (rop_verify.check_cold_edges)
COLD_EXITS = frozenset({"miss", "redirect", "again", "raise", "unwind"})

OPERAND = -1        # the definition index of operands, environment and params


def check_graph(c: Checker, definition: str, graph: Graph, operands: tuple[Param, ...],
                family: Family | None, macro: Macro | None,
                type_params: frozenset[str] = frozenset()) -> None:
    if family is not None:
        arm = c.arm(definition)
        exits = frozenset(arm.contract.exits)
        declared = arm.contract.span
    else:
        assert macro is not None
        exits = frozenset(result_cases(macro.result))
        declared = macro.result.span
    blocks: dict[str, Block] = {}
    for b in graph.blocks:
        if b.label in blocks:
            c.report(b.span, definition, f"block {b.label} is defined twice; first at "
                     f"{blocks[b.label].span}")
        else:
            blocks[b.label] = b
    first = graph.blocks[0]
    if family is not None and c.arm(definition).completion is not None:
        # A completion starts with the child's final value
        if first.label != ENTRY or [p.type for p in first.params] != [O]:
            c.report(first.span, definition, "a completion's first block is "
                     "entry(v:O), the child's final value")
    elif first.label != ENTRY or first.params:
        c.report(first.span, definition, "the first block is entry()")
    check_value_spans(c, definition, graph)
    names = list(ENVIRONMENT)
    types: dict[str, Type] = {n: ENVIRONMENT_TYPES[n] for n in names}
    defs: dict[str, tuple[str, int]] = {n: ("", OPERAND) for n in names}
    for p in operands + home_params(operands):
        types[p.name] = operand_value_type(p.type)
        defs[p.name] = ("", OPERAND)
    scope = Scope(definition, family, macro, exits, types, defs, blocks,
                  type_params=type_params)
    order, preds = graph_shape(c, scope, graph)
    scope.idom = dominators(order, preds)
    for b in graph.blocks:
        define_block(c, scope, b)
    for label in order:
        check_block(c, scope, blocks[label])
    # A macro with a body for each build reaches each case in one of them
    # (check_builds)
    for n in sorted(exits - scope.used_exits) if macro is None or macro.build is None else ():
        c.report(declared, definition, f"declared {'exit' if family else 'case'} {n} "
                 "is not reached")
    c.graphs[definition] = GraphInfo(definition, dict(types), tuple(order),
                                     {k: tuple(v) for k, v in preds.items()},
                                     dict(scope.idom), frozenset(scope.used_exits))
    if macro is not None:
        c.callees[definition] = frozenset(scope.callees)


ENVIRONMENT_TYPES = {n: HandleType(h) for n, h in ENVIRONMENT.items()}


def operand_value_type(t: Type) -> Type:
    """The type a graph reads an operand as: a target operand, near or
    far, names a Head; every other operand reads as declared."""
    if isinstance(t, HandleType) and t.handle in TARGET_BITS:
        return T(Handle.Head)
    return t


def graph_shape(c: Checker, scope: Scope, graph: Graph
                ) -> tuple[list[str], dict[str, list[str]]]:
    """Reverse postorder of the reachable blocks without backedges, and
    their predecessors.  Reports unknown labels, cycles other than
    and unreachable blocks; a loop is a cf.Each statement."""
    blocks = scope.blocks
    for b in graph.blocks:
        for label in successors(b.term):
            if label not in blocks:
                c.report(b.term.span, scope.definition, f"no block {label}")
    order: list[str] = []
    preds: dict[str, list[str]] = {}
    state: dict[str, int] = {}          # 1 on the DFS stack, 2 done

    def visit(label: str) -> None:
        state[label] = 1
        for succ in successors(blocks[label].term):
            if succ not in blocks:
                continue
            preds.setdefault(succ, []).append(label)
            if state.get(succ) == 1:
                c.report(blocks[label].term.span, scope.definition,
                         f"edge {label} -> {succ} closes a cycle; only a cf.Each "
                         "statement loops")
            elif succ not in state:
                visit(succ)
        state[label] = 2
        order.append(label)

    first = graph.blocks[0].label
    preds[first] = []
    visit(first)
    order.reverse()
    for b in graph.blocks:
        if b.label not in state and blocks.get(b.label) is b:
            c.report(b.span, scope.definition, f"block {b.label} is unreachable")
    return order, preds


def dominators(order: list[str], preds: Mapping[str, list[str]]) -> dict[str, str | None]:
    """Immediate dominators of an acyclic graph given in reverse postorder."""
    index = {label: i for i, label in enumerate(order)}
    idom: dict[str, str | None] = {}
    for label in order:
        ps = [p for p in preds.get(label, []) if p in idom or p == label]
        if not ps:
            idom[label] = None
            continue
        common = ps[0]
        for p in ps[1:]:
            common = meet(idom, index, common, p)
        idom[label] = common
    return idom


def meet(idom: Mapping[str, str | None], index: Mapping[str, int], a: str, b: str
         ) -> str:
    """The nearest common dominator of a and b."""
    while a != b:
        while index[a] > index[b]:
            up = idom[a]
            assert up is not None
            a = up
        while index[b] > index[a]:
            up = idom[b]
            assert up is not None
            b = up
    return a


def dominates(idom: Mapping[str, str | None], a: str, b: str) -> bool:
    node: str | None = b
    while node is not None:
        if node == a:
            return True
        node = idom.get(node)
    return False


def define(c: Checker, scope: Scope, name: str, t: Type, block: str, index: int,
           span: SrcSpan) -> None:
    if name == DISCARD:
        return
    if name in scope.defs:
        where, _ = scope.defs[name]
        first = f"block {where}" if where else "the operands"
        c.report(span, scope.definition, f"{name} is assigned twice; first in {first}")
        return
    scope.defs[name] = (block, index)
    scope.types[name] = t


def define_block(c: Checker, scope: Scope, b: Block) -> None:
    for p in b.params:
        check_type(c, p.type, p.span, scope.definition)
        if field_kind(p.type) in (FieldKind.home, FieldKind.vector):
            # A home has one name, the operand's: facts about it and the
            # reentry that kills them follow that name only
            c.report(p.span, scope.definition, f"block parameter {p.name}: "
                     f"{type_text(p.type)} is a home; a block takes values")
        define(c, scope, p.name, p.type, b.label, OPERAND, p.span)
    for i, s in enumerate(b.stmts):
        if isinstance(s, Let):
            check_type(c, s.type, s.span, scope.definition)
            define(c, scope, s.name, s.type, b.label, i, s.span)
        elif isinstance(s, Each):
            define_each(c, scope, s, b.label, i)


def check_block(c: Checker, scope: Scope, b: Block) -> None:
    for i, s in enumerate(b.stmts):
        if isinstance(s, Guard):
            if scope.family is None:
                c.report(s.span, scope.definition, "cf.Check in a macro, "
                         "whose exits are its cases")
            elif "miss" not in scope.exits:
                c.report(s.span, scope.definition, "cf.Check where miss is "
                         "not a declared exit")
            scope.used_exits.add("miss")
            expect(c, scope, s.cond, BOOL, b.label, i)
        elif isinstance(s, Let):
            check_let(c, scope, s, b.label, i)
        elif isinstance(s, Each):
            check_each(c, scope, s, b.label, i)
        else:
            check_publish(c, scope, s, b.label, i)
    check_term(c, scope, b, len(b.stmts))


def check_let(c: Checker, scope: Scope, s: Let, block: str, i: int) -> None:
    if s.name == DISCARD and not (isinstance(s.type, ScalarType)):
        c.report(s.span, scope.definition, f"_ discards only Unit or a scalar, "
                 f"not {type_text(s.type)}")
    expect(c, scope, s.value, s.type, block, i)


def check_publish(c: Checker, scope: Scope, s: Publish, block: str, i: int) -> None:
    if scope.macro is not None:
        # A point belongs to a family: arms publish, macros return cases
        c.report(s.span, scope.definition, "a macro does not publish; it returns a "
                 "case and its arm publishes")
        return
    seen: set[str] = set()
    vectors: set[str] = set()
    for bind in s.bindings:
        t = operand_type(scope, bind.target)
        if bind.target in seen:
            c.report(bind.span, scope.definition, f"frame.Publish binds {bind.target} twice")
        seen.add(bind.target)
        if bind.owners:
            check_owners_binding(c, scope, bind, t, block, i)
            continue
        if bind.vector:
            vectors.add(bind.target)
            check_vector_binding(c, scope, bind, t)
            continue
        if t is None or not is_dst(t):
            c.report(bind.span, scope.definition, f"frame.Publish {{{bind.target} = ...}}: "
                     f"{bind.target} is not a destination operand")
        if isinstance(bind.value, Null):
            continue
        # The publish reads every input before it writes a home, so an input
        # is a value already made: a let name, never an expression
        if not isinstance(bind.value, Name) or operand_type(scope, bind.value.name):
            c.report(bind.value.span, scope.definition,
                     f"frame.Publish {{{bind.target} = {expr_text(bind.value)}}}: a binding's "
                     "value is a let name or null")
            continue
        # A destination takes an owner, or an optional owner whose absence
        # leaves the home vacant
        have = type_of(c, scope, bind.value, O, block, i)
        if have is not None and have not in (O, WrapType(Wrap.Maybe, O)):
            c.report(bind.value.span, scope.definition,
                     f"{expr_text(bind.value)} is {type_text(have)}, "
                     f"expected {type_text(O)}")
    for d in s.debts:
        if d.kind == DebtKind.old and d.subject in vectors:
            c.report(d.span, scope.definition, f"old({d.subject}): a vector binding "
                     "writes vacant destinations; it displaces no owner")
        elif d.kind == DebtKind.old and is_span_of(operand_type(scope, d.subject), DST):
            pass
        elif d.kind == DebtKind.spent:
            t = operand_type(scope, d.subject)
            if not (t is not None and (is_source(t) or is_args(t) or is_span_of(t, SRC))):
                c.report(d.span, scope.definition, f"spent({d.subject}): {d.subject} "
                         "is not a source operand")
        elif d.kind == DebtKind.old:
            t = operand_type(scope, d.subject)
            if t is None or not is_dst(t):
                c.report(d.span, scope.definition, f"old({d.subject}): {d.subject} is "
                         "not a destination operand")
        else:
            # An owner, or an optional owner whose absence closes nothing
            have = type_of(c, scope, Name(d.subject, d.span), O, block, i)
            if have is not None and have not in (O, WrapType(Wrap.Maybe, O)):
                c.report(d.span, scope.definition, f"owned({d.subject}): {d.subject} "
                         f"is {type_text(have)}, expected {type_text(O)}")
    check_point_ref(c, scope, s.point, s.span, block, i)


def is_dst(t: Type) -> bool:
    """A scalar destination home: Dst, Local or a group's projection, or
    their Maybe"""
    if isinstance(t, WrapType) and t.wrap == Wrap.Maybe:
        t = t.arg
    return t in (DST, T(Handle.Local), PART)


def is_span_of(t: Type | None, element: Type) -> bool:
    return t == WrapType(Wrap.Span, element)


def check_vector_binding(c: Checker, scope: Scope, bind: Binding, t: Type | None) -> None:
    """`d[] = s[]` or `d[] = own.Dup s[]`: span operands, element by element"""
    if not is_span_of(t, DST):
        c.report(bind.span, scope.definition, f"frame.Publish {{{bind.target}[] = ...}}: "
                 f"{bind.target} is not a Span<Dst> operand")
    value = bind.value
    assert isinstance(value, Name)
    if not is_span_of(operand_type(scope, value.name), SRC):
        c.report(value.span, scope.definition, f"frame.Publish {{{bind.target}[] = "
                 f"{value.name}[]}}: {value.name} is not a Span<Src> operand")


def check_owners_binding(c: Checker, scope: Scope, bind: Binding, t: Type | None,
                         block: str, i: int) -> None:
    """`d[] = v`: v is a value the arm made, a Span<O> of count(d) owners"""
    if not is_span_of(t, DST):
        c.report(bind.span, scope.definition, f"frame.Publish {{{bind.target}[] = ...}}: "
                 f"{bind.target} is not a Span<Dst> operand")
    value = bind.value
    assert isinstance(value, Name)
    if operand_type(scope, value.name) is not None:
        c.report(value.span, scope.definition, f"frame.Publish {{{bind.target}[] = "
                 f"{value.name}}}: an operand span binds as {value.name}[]")
        return
    have = type_of(c, scope, value, None, block, i)
    if have is not None and not is_span_of(have, O):
        c.report(value.span, scope.definition, f"frame.Publish {{{bind.target}[] = "
                 f"{value.name}}}: {value.name} is {type_text(have)}, expected Span<O>")


def operand_type(scope: Scope, name: str) -> Type | None:
    where = scope.defs.get(name)
    if where is None or where[1] != OPERAND or where[0]:
        return None
    return scope.types.get(name)


def check_point_ref(c: Checker, scope: Scope, name: str, span: SrcSpan, block: str,
                    i: int) -> None:
    if scope.family is None:
        expect(c, scope, Name(name, span), T(Handle.Point), block, i)
        return
    p = c.points.get(name)
    if p is None:
        c.report(span, scope.definition, f"no point {name}")
    elif p.family != scope.family.name:
        c.report(span, scope.definition, f"point {name} is not a point of "
                 f"{scope.family.name}")


def check_target(c: Checker, scope: Scope, t: Target, prefix: tuple[Type, ...],
                 block: str, i: int, what: str) -> None:
    target = scope.blocks.get(t.label)
    if target is None:
        return
    want = [p.type for p in target.params]
    if len(prefix) + len(t.args) != len(want):
        payload = f" (payload {len(prefix)} + {len(t.args)} given)" if prefix else ""
        c.report(t.span, scope.definition, f"{what} {t.label} takes {len(want)} "
                 f"arguments, not {len(prefix) + len(t.args)}{payload}")
        return
    for k, (have, need) in enumerate(zip(prefix, want)):
        if have != need:
            c.report(t.span, scope.definition, f"{what} {t.label}: payload value {k} "
                     f"is {type_text(have)}; parameter {target.params[k].name} is "
                     f"{type_text(need)}")
    for arg, need in zip(t.args, want[len(prefix):]):
        expect(c, scope, arg, need, block, i)


def check_term(c: Checker, scope: Scope, b: Block, i: int) -> None:
    t = b.term
    if isinstance(t, Goto):
        check_target(c, scope, t.target, (), b.label, i, "goto")
    elif isinstance(t, Branch):
        expect(c, scope, t.cond, BOOL, b.label, i)
        for e in term_edges(t):
            if e.target is None:
                check_miss_edge(c, scope, e)
            else:
                check_target(c, scope, e.target, (), b.label, i, "branch to")
        check_likely(c, scope, t)
    elif isinstance(t, CallTerm):
        check_status_call(c, scope, t, b.label, i)
    else:
        check_exit(c, scope, t, b.label, i, b.implicit)


def check_status_call(c: Checker, scope: Scope, t: CallTerm, block: str, i: int) -> None:
    where = f"{t.callee} at {t.span}"
    callee = c.externs.get(t.callee) or c.macros.get(t.callee)
    if callee is None:
        known = t.callee in PRIMITIVES or t.callee in SPECIAL_PRIMITIVES
        c.report(t.span, scope.definition, f"{where}: " + (
            f"{t.callee} is a language primitive with one result: use let" if known
            else f"no row or macro {t.callee}"))
        return
    if isinstance(callee, Macro):
        scope.callees.add(callee.name)
    if isinstance(callee.result, Returns):
        c.report(t.span, scope.definition, f"{where}: {t.callee} has one result: use "
                 "let")
        return
    binding = check_args(c, scope, t.callee, callee.params, t.args, t.span, block, i)
    cases = {case.name: case for case in callee.result.cases}
    seen: set[str] = set()
    for e in t.edges:
        case = cases.get(e.case)
        if case is None:
            c.report(e.span, scope.definition, f"{where}: {t.callee} has no case "
                     f"{e.case} (cases: {', '.join(cases)})")
            continue
        if e.case in seen:
            c.report(e.span, scope.definition, f"{where} has two edges for {e.case}")
        seen.add(e.case)
        payload = tuple(substitute(p.type, binding) for p in case.params)
        transfer = (isinstance(callee, Extern) and callee.c is not None
                    and CONVENTIONS.get(callee.c.convention, None) is not None
                    and CONVENTIONS[callee.c.convention].transfer)
        if e.target is None:
            if transfer:
                c.report(e.span, scope.definition, f"{where}: edge {e.case} of a "
                         "transfer row goes to the exit block of its case, not to miss")
            check_miss_edge(c, scope, e)
            continue
        check_target(c, scope, e.target, payload, block, i, f"edge {e.case} ->")
        if transfer:
            check_transfer_edge(c, scope, t, e, block)
    for name in cases:
        if name not in seen:
            c.report(t.span, scope.definition, f"{where} has no edge for {name}")
    check_likely(c, scope, t)


def check_miss_edge(c: Checker, scope: Scope, e: Edge) -> None:
    """An edge to miss takes the arm's miss exit"""
    if scope.family is None:
        c.report(e.span, scope.definition, f"edge {e.case} -> miss in a macro, whose "
                 "exits are its cases")
    elif "miss" not in scope.exits:
        c.report(e.span, scope.definition, f"edge {e.case} -> miss where miss is not "
                 "a declared exit")
    scope.used_exits.add("miss")


def check_likely(c: Checker, scope: Scope, t: Branch | CallTerm) -> None:
    """A terminator has at most one likely successor"""
    likely = [e.case for e in term_edges(t) if e.freq is Freq.likely]
    if len(likely) > 1:
        op = t.callee if isinstance(t, CallTerm) else "cf.Branch"
        c.report(t.span, scope.definition, f"{op} at {t.span} has more than one likely "
                 f"edge ({', '.join(likely)})")


def check_transfer_edge(c: Checker, scope: Scope, t: CallTerm, e: Edge,
                        block: str) -> None:
    """The callee of a transfer row performs the exit its case names, so the
    edge's block is entered by that edge only and is exactly that exit, of
    the case's payload in order."""
    where = f"{t.callee} at {t.span}: edge {e.case}"
    kind = TRANSFER_EXITS.get(e.case)
    target = scope.blocks.get(e.target.label)
    if kind is None or target is None:
        return
    if scope.family is None:
        c.report(e.span, scope.definition, f"{where}: only an arm calls a transfer row")
        return
    entering = [b.label for b in scope.blocks.values()
                for label in successors(b.term) if label == target.label]
    names = [p.name for p in target.params]
    term = target.term
    args = list(term.args) if isinstance(term, Exit) else []
    if kind == ExitKind.raise_.value and args:
        args = args[1:]
    if (e.target.args or target.stmts or not isinstance(term, Exit)
            or term.kind != kind or len(entering) != 1
            or [a.name if isinstance(a, Name) else None for a in args] != names):
        c.report(e.span, scope.definition, f"{where}: the callee performs exit {kind}, "
                 f"so {target.label} is entered by this edge only and is exactly "
                 f"`cf.Exit {kind}(...)` of the case's payload")


def each_label(block: str, i: int) -> str:
    """The scope of the body of the cf.Each that is statement i of a block:
    its names are defined there, dominated by the block, and not visible
    after the loop"""
    return f"{block}#each{i}"


def define_each(c: Checker, scope: Scope, s: Each, block: str, i: int) -> None:
    body = each_label(block, i)
    scope.idom[body] = block
    define(c, scope, s.index, SIZE, body, OPERAND, s.span)
    for j, st in enumerate(s.body):
        if isinstance(st, Let):
            check_type(c, st.type, st.span, scope.definition)
            define(c, scope, st.name, st.type, body, j, st.span)
        elif isinstance(st, Each):
            define_each(c, scope, st, body, j)


def check_each(c: Checker, scope: Scope, s: Each, block: str, i: int) -> None:
    """The bounds are Size values or immediates, read in the block; the
    body's statements are checked in the loop's own scope"""
    for bound in (s.lo, s.hi):
        t = type_of(c, scope, bound, SIZE, block, i)
        if t is not None and not (isinstance(t, ScalarType) and t.scalar in INTEGERS):
            c.report(bound.span, scope.definition, f"cf.Each %{s.index}: the bound "
                     f"{expr_text(bound)} is {type_text(t)}, not an integer")
    body = each_label(block, i)
    for j, st in enumerate(s.body):
        if isinstance(st, Let):
            check_let(c, scope, st, body, j)
        else:
            assert isinstance(st, Each)
            check_each(c, scope, st, body, j)


def check_exit(c: Checker, scope: Scope, t: Exit, block: str, i: int,
               implicit: bool = False) -> None:
    if implicit and scope.family is not None and t.kind == ExitKind.raise_.value:
        # The generated raise of an allocation failure, at the point that
        # rop_verify derives
        scope.used_exits.add(t.kind)
        return
    if t.kind not in scope.exits:
        what = "exit" if scope.family else "case"
        c.report(t.span, scope.definition, f"{exit_label(t.kind)}: {t.kind} is not a declared "
                 f"{what} of {scope.definition} ({', '.join(sorted(scope.exits))})")
        return
    scope.used_exits.add(t.kind)
    resumes = (ExitKind.enter.value, ExitKind.yield_.value)
    if (t.resume is not None) != (t.kind in resumes and scope.family is not None):
        c.report(t.span, scope.definition, "an arm's exit enter or yield names its "
                 "resume point (exit enter(c) resume P, exit yield(v) resume P), and "
                 "no other exit does")
    if t.complete is not None and t.kind != ExitKind.enter.value:
        c.report(t.span, scope.definition, "only an enter names a completion")
    if t.resume is not None and scope.family is not None:
        check_resume(c, scope, t)
    if t.complete is not None and scope.family is not None:
        check_complete(c, scope, t)
    if scope.family is None:
        assert scope.macro is not None
        want = tuple(p.type for p in result_cases(scope.macro.result)[t.kind])
    else:
        schemas = feedback_schemas(scope.family.params)
        family_ticket = SchemaType(SchemaCtor.Ticket, schemas[0]) if schemas else None
        want = tuple(family_ticket if w is None else w
                     for w in EXIT_PAYLOAD[EXIT_NAMES[t.kind]])
    if len(t.args) != len(want):
        c.report(t.span, scope.definition, f"{exit_label(t.kind)} takes {len(want)} "
                 f"arguments, not {len(t.args)}")
        return
    for k, (arg, need) in enumerate(zip(t.args, want)):
        if need == T(Handle.Point) and scope.family is not None:
            if isinstance(arg, Name):
                check_point_ref(c, scope, arg.name, arg.span, block, i)
                p = c.points.get(arg.name)
                if (t.kind == ExitKind.unwind.value and p is not None
                        and p.exc is not ExcRole.pending):
                    c.report(t.span, scope.definition, f"exit unwind({arg.name}, ...): "
                             f"the exception is pending as the frame unwinds, but "
                             f"{arg.name}'s exception role is {p.exc.value}")
            else:
                c.report(t.span, scope.definition, f"{exit_label(t.kind)}: argument {k} names "
                         "a point")
            continue
        if need is None:
            continue
        expect(c, scope, arg, need, block, i)


def check_resume(c: Checker, scope: Scope, t: Exit) -> None:
    """The point where the caller resumes when the child returns: the child's
    value becomes its one definition."""
    assert t.resume is not None and scope.family is not None
    check_point_ref(c, scope, t.resume, t.span, "", 0)
    p = c.points.get(t.resume)
    if p is None or p.family != scope.family.name:
        return
    if t.kind == ExitKind.yield_.value:
        # The generator itself resumes there, the sent value its definition
        if p.frame != FrameRole.current or p.pc != PcRole.next_head or len(p.defs) != 1:
            c.report(t.span, scope.definition, f"yield resume {p.name}: the point is "
                     f"({p.frame.value}, {p.pc.value}) with {len(p.defs)} definitions; "
                     "a generator resumes at (current, next_head) with one, the sent "
                     "value")
        return
    if p.frame != FrameRole.caller or p.pc != PcRole.next_head:
        c.report(t.span, scope.definition, f"resume {p.name}: the point is "
                 f"({p.frame.value}, {p.pc.value}); a resume point is (caller, "
                 "next_head)")
    if len(p.defs) > 1:
        c.report(t.span, scope.definition, f"resume {p.name}: the child's value is "
                 f"one definition, not {len(p.defs)}")


def check_complete(c: Checker, scope: Scope, t: Exit) -> None:
    """`complete A`: A is the family's plain completion, and it completes
    the point the enter resumes at"""
    assert t.complete is not None and scope.family is not None
    a = c.completions.get(t.complete)
    if a is None or a.family != scope.family.name or a.observes:
        c.report(t.span, scope.definition, f"complete {t.complete}: not a plain "
                 f"completion arm of {scope.family.name}")
    elif a.completion != t.resume:
        c.report(t.span, scope.definition, f"complete {t.complete}: it completes "
                 f"{a.completion}, but the enter resumes at {t.resume}")


# Expressions

def is_optional_source(scope: Scope, e: Operand, want: Type, have: Type | None) -> bool:
    """An optional source operand (Maybe<Src>) stands for its source where
    the fact val.Present(x) holds, which rop_verify checks"""
    return (want == SRC and have == WrapType(Wrap.Maybe, SRC) and isinstance(e, Name)
            and operand_type(scope, e.name) is not None)


def expect(c: Checker, scope: Scope, e: Operand | Call, want: Type, block: str, i: int
           ) -> None:
    have = (type_of_op if isinstance(e, Call) else type_of)(c, scope, e, want, block, i)
    if is_optional_source(scope, e, want, have):
        return
    if want == SRC and have == PART:
        # A projection is a source home the instruction also writes
        return
    if want == SRC and have == T(Handle.Cell):
        # A cell home is a source home that holds a cell object
        return
    if want == SRC and have == T(Handle.Local):
        # A local is a source home that its word may also write
        return
    if isinstance(want, LayoutType) and c.layouts.proves(have, want.layout):
        # A pointer to a layout is a pointer to each of its ancestors
        return
    if have is not None and have != want:
        c.report(e.span, scope.definition, f"{expr_text(e)} is {type_text(have)}, "
                 f"expected {type_text(want)}")


def resolve_name(c: Checker, scope: Scope, e: Name, block: str, i: int) -> Type | None:
    if e.name in scope.defs:
        where, at = scope.defs[e.name]
        if where:
            if where == block and at >= i and at != OPERAND:
                c.report(e.span, scope.definition, f"{e.name} is used before its let "
                         f"in block {block}")
            elif where != block and not dominates(scope.idom, where, block):
                if "#each" in where:
                    c.report(e.span, scope.definition, f"{e.name} is used in block "
                             f"{block.split('#')[0]}, outside the cf.Each that defines it")
                else:
                    c.report(e.span, scope.definition, f"{e.name} is used in block {block}, "
                             f"which block {where} (its definition) does not dominate")
        return scope.types[e.name]
    enum, _, member = e.name.rpartition(".")
    if enum and enum in c.enums and member in c.enums[enum].members:
        return EnumType(enum)
    owners = c.members.get(e.name, [])
    if len(owners) == 1:
        return EnumType(owners[0])
    if len(owners) > 1:
        c.report(e.span, scope.definition, f"{e.name} is a member of "
                 f"{', '.join(owners)}: qualify it")
        return None
    if e.name in c.points:
        return T(Handle.Point)
    c.report(e.span, scope.definition, f"unknown name {e.name}")
    return None


def type_of(c: Checker, scope: Scope, e: Operand, want: Type | None, block: str, i: int) -> Type | None:
    if isinstance(e, Name):
        return resolve_name(c, scope, e, block, i)
    if isinstance(e, BoolLit):
        return BOOL
    if isinstance(e, Null):
        c.report(e.span, scope.definition, "null is the vacancy a publish binding "
                 "writes; it is not a value")
        return None
    if isinstance(e, Nat):
        if not isinstance(want, ScalarType) or want.scalar in (Scalar.Unit, Scalar.Bool):
            c.report(e.span, scope.definition, f"number {e.value} needs a numeric "
                     "context")
            return None
        bits = want.scalar.bits - (want.scalar in SIGNED and want.scalar is not Scalar.Size)
        if e.value >= 2 ** bits:
            c.report(e.span, scope.definition, f"{e.value} does not fit "
                     f"{type_text(want)}")
        return want
    if isinstance(e, FieldRef):
        c.report(e.span, scope.definition, f"field {e.path} is an operand of "
                 "obj.LoadField, obj.StoreField and obj.InitField only")
        return None
    if isinstance(e, SpanLit):
        element = want.arg if isinstance(want, WrapType) and want.wrap == Wrap.Span else None
        items = e.items
        if element is None and want is None and items:
            element = type_of(c, scope, items[0], None, block, i)
            items = items[1:]
            if element is None:
                return None
        if element is None:
            c.report(e.span, scope.definition, "a [...] list needs a Span context")
            return None
        for item in items:
            expect(c, scope, item, element, block, i)
        return WrapType(Wrap.Span, element)
    raise AssertionError(e)


def type_of_op(c: Checker, scope: Scope, e: Call, want: Type | None, block: str, i: int
               ) -> Type | None:
    """The type of a let's operation"""
    if e.callee in rop_layouts.ARITH:
        return type_of_arith(c, scope, e, want, block, i)
    if e.callee == rop_layouts.CAST:
        return type_of_cast(c, scope, e, want, block, i)
    if e.callee in rop_layouts.MEM_OPS:
        return type_of_mem(c, scope, e, want, block, i)
    return type_of_call(c, scope, e, block, i, want)


def type_of_cast(c: Checker, scope: Scope, e: Call, want: Type | None, block: str, i: int
                 ) -> Type | None:
    """arith.Cast %x : T — zero-cost scalar integer width/signedness conversion."""
    if len(e.args) != 1:
        c.report(e.span, scope.definition, f"{e.callee} takes 1 operand, not {len(e.args)}")
        return None
    kinds = INTEGERS | {Scalar.Scaled51}
    t = type_of(c, scope, e.args[0], None, block, i)
    if t is not None and not (isinstance(t, ScalarType) and t.scalar in kinds):
        c.report(e.args[0].span, scope.definition,
                 f"{e.callee}: {expr_text(e.args[0])} is {type_text(t)}, not an integer scalar")
    if want is not None and not (isinstance(want, ScalarType) and want.scalar in kinds):
        c.report(e.span, scope.definition,
                 f"{e.callee}: target type {type_text(want)} is not an integer scalar")
        return None
    return want or t or SIZE


def _is_mem_base(t: Type | None) -> bool:
    if t is None:
        return True
    if isinstance(t, LayoutType):
        return True
    if isinstance(t, HandleType) and t.handle in rop_layouts.HANDLE_LAYOUTS:
        return True
    return False


def type_of_mem(c: Checker, scope: Scope, e: Call, want: Type | None, block: str, i: int
                ) -> Type | None:
    """mem.Load{8,16,32,64}(%base, %off), mem.Store{8,16,32,64}(%base, %off, %val),
    mem.Prefetch(%base, %off)."""
    d = scope.definition
    if e.callee in rop_layouts.MEM_LOADS:
        if len(e.args) != 2:
            c.report(e.span, d, f"{e.callee} takes 2 operands, not {len(e.args)}")
            return None
        bt = type_of(c, scope, e.args[0], None, block, i)
        if not _is_mem_base(bt):
            c.report(e.args[0].span, d,
                     f"{e.callee}: {expr_text(e.args[0])} is {type_text(bt)}, not a pointer")
        ot = type_of(c, scope, e.args[1], SIZE, block, i)
        if ot is not None and not (isinstance(ot, ScalarType) and ot.scalar in INTEGERS):
            c.report(e.args[1].span, d,
                     f"{e.callee}: offset {expr_text(e.args[1])} is {type_text(ot)}, not an integer")
        width = rop_layouts.MEM_LOADS[e.callee][0]
        if width < 8:
            if want is not None and not (isinstance(want, ScalarType) and want.scalar in INTEGERS):
                c.report(e.span, d,
                         f"{e.callee}: result type {type_text(want)} is not an integer scalar")
                return None
            return want or ScalarType({1: Scalar.U8, 2: Scalar.U16, 4: Scalar.U32}[width])
        if want is not None:
            ok = ((isinstance(want, ScalarType) and want.scalar in WIDE_INTEGERS)
                  or isinstance(want, LayoutType)
                  or want in (B, WrapType(Wrap.Maybe, B), T(Handle.Obj)))
            if not ok:
                c.report(e.span, d,
                         f"{e.callee}: unsupported 64-bit result type {type_text(want)}")
                return None
            return want
        return ScalarType(Scalar.U64)
    if e.callee in rop_layouts.MEM_STORES:
        if len(e.args) != 3:
            c.report(e.span, d, f"{e.callee} takes 3 operands, not {len(e.args)}")
            return None
        bt = type_of(c, scope, e.args[0], None, block, i)
        if not _is_mem_base(bt):
            c.report(e.args[0].span, d,
                     f"{e.callee}: {expr_text(e.args[0])} is {type_text(bt)}, not a pointer")
        ot = type_of(c, scope, e.args[1], SIZE, block, i)
        if ot is not None and not (isinstance(ot, ScalarType) and ot.scalar in INTEGERS):
            c.report(e.args[1].span, d,
                     f"{e.callee}: offset {expr_text(e.args[1])} is {type_text(ot)}, not an integer")
        vt = type_of(c, scope, e.args[2], None, block, i)
        width = rop_layouts.MEM_STORES[e.callee][0]
        if width < 8:
            if vt is not None and not (isinstance(vt, ScalarType) and vt.scalar in INTEGERS):
                c.report(e.args[2].span, d,
                         f"{e.callee}: value {expr_text(e.args[2])} is {type_text(vt)}, not an integer")
        else:
            ok = (vt is None
                  or (isinstance(vt, ScalarType) and vt.scalar in INTEGERS)
                  or isinstance(vt, LayoutType)
                  or vt in (B, WrapType(Wrap.Maybe, B), T(Handle.Obj)))
            if not ok:
                c.report(e.args[2].span, d,
                         f"{e.callee}: unsupported 64-bit value type {type_text(vt)}")
        return UNIT
    # mem.Prefetch
    if len(e.args) != 2:
        c.report(e.span, d, f"{e.callee} takes 2 operands, not {len(e.args)}")
        return None
    bt = type_of(c, scope, e.args[0], None, block, i)
    if not _is_mem_base(bt):
        c.report(e.args[0].span, d,
                 f"{e.callee}: {expr_text(e.args[0])} is {type_text(bt)}, not a pointer")
    ot = type_of(c, scope, e.args[1], SIZE, block, i)
    if ot is not None and not (isinstance(ot, ScalarType) and ot.scalar in INTEGERS):
        c.report(e.args[1].span, d,
                 f"{e.callee}: offset {expr_text(e.args[1])} is {type_text(ot)}, not an integer")
    return UNIT


def type_of_make_recipe(c: Checker, scope: Scope, e: Call, block: str, i: int
                        ) -> Type | None:
    """`fb.MakeRecipe {L.f = %v, ...}`: a Recipe<S> from the init fields of
    S's recipe layout L, each named once; the others are zero.  An inline
    struct member is copied from the pointer it is given."""
    d = scope.definition
    lays = c.layouts
    refs = e.args[0::2]
    lay = lays.by_name.get(refs[0].layout) if isinstance(refs[0], FieldRef) else None
    if lay is None or lay.role is not LayoutRole.recipe:
        c.report(e.span, d, f"{e.callee}: {expr_text(refs[0])} is not a field of a recipe "
                 "layout")
        return None
    seen: set[str] = set()
    for ref, v in zip(refs, e.args[1::2]):
        assert isinstance(ref, FieldRef)
        f = lays.field(ref.layout, ref.field) if ref.layout == lay.name else None
        if f is None or ref.index is not None or f.mutability is not Mutability.init:
            c.report(ref.span, d, f"{e.callee}: {expr_text(ref)} is not an init field of "
                     f"{lay.name}")
            continue
        if f.name in seen:
            c.report(ref.span, d, f"{e.callee}: {ref.path} is set twice")
        seen.add(f.name)
        # A guarded word is copied from the entry's, through its pointer
        want = (LayoutType(f.kind.of.name) if isinstance(f.kind, InlineKind)
                and isinstance(f.kind.of, LayoutRef)
                else LayoutType("ValueGuarded") if isinstance(f.kind, GuardedKind)
                else rop_layouts.init_type(f.kind))
        if want is not None:
            expect(c, scope, v, want, block, i)
    return SchemaType(SchemaCtor.Recipe, lay.schema)


INTEGERS = frozenset((Scalar.U8, Scalar.U12, Scalar.U16, Scalar.U24, Scalar.U32, Scalar.U64, Scalar.I8, Scalar.I32,
                      Scalar.I64, Scalar.Size))
SIGNED = frozenset((Scalar.I8, Scalar.I32, Scalar.I64, Scalar.Size))


def type_of_arith(c: Checker, scope: Scope, e: Call, want: Type | None, block: str, i: int
                  ) -> Type | None:
    """arith.Add and the other integer operations: two integer scalars or
    immediates; the result has the type the let wants, else the first
    operand's.  arith.Sub of two pointers is their distance in bytes."""
    if len(e.args) != 2:
        c.report(e.span, scope.definition, f"{e.callee} takes 2 operands, not {len(e.args)}")
        return None
    if e.callee == "arith.Sub" and all(isinstance(a, Name) and isinstance(
            scope.types.get(a.name), LayoutType) for a in e.args):
        for a in e.args:
            type_of(c, scope, a, None, block, i)
        return want if isinstance(want, ScalarType) and want.scalar in INTEGERS else SIZE
    # Scaled51 is an integer for the bitwise operations, which keep its scale
    kinds = INTEGERS | {Scalar.Scaled51} if e.callee in rop_layouts.BITWISE else INTEGERS
    result = want if isinstance(want, ScalarType) and want.scalar in kinds else None
    for a in e.args:
        t = type_of(c, scope, a, result or SIZE, block, i)
        if t is not None and not (isinstance(t, ScalarType) and t.scalar in kinds):
            c.report(a.span, scope.definition, f"{e.callee}: {expr_text(a)} is "
                     f"{type_text(t)}, not an integer")
        elif result is None and t is not None and not isinstance(a, Nat):
            result = t
    result = result or SIZE
    check_arith_domain(c, scope, e, result)
    return result


def check_arith_domain(c: Checker, scope: Scope, e: Call, result: ScalarType) -> None:
    """The result type and operands that the operation's domain admits
    (rop_layouts.ARITH): the C lowering, the trace folder and the backend
    agree on these, and only on these"""
    wide = result.scalar in WIDE_INTEGERS
    if e.callee in rop_layouts.WRAPPING and not wide and not (
            e.callee != "arith.Mul" and any(isinstance(a, Nat) and a.value == 0
                                            for a in e.args[1:])):
        c.report(e.span, scope.definition, f"{e.callee} on {type_text(result)} can leave its "
                 "width: compute in I64, U64 or Size")
    if e.callee in rop_layouts.SHIFTS:
        count = e.args[1]
        if not (isinstance(count, Nat) and 0 <= count.value < 64):
            c.report(e.span, scope.definition, f"{e.callee}: the count is a constant in "
                     "0..63")
        if not wide or (e.callee == "arith.Shr" and result.scalar not in SIGNED_WIDE):
            c.report(e.span, scope.definition, f"{e.callee} on {type_text(result)}: a shift "
                     "is on I64, U64 or Size, and Shr on I64 (it is arithmetic)")


WIDE_INTEGERS = frozenset((Scalar.I64, Scalar.U64, Scalar.Size))
SIGNED_WIDE = frozenset((Scalar.I64,))


def type_of_call(c: Checker, scope: Scope, e: Call, block: str, i: int,
                 want: Type | None = None
                 ) -> Type | None:
    if e.callee == UNWRAP:
        if len(e.args) != 1:
            c.report(e.span, scope.definition, "unwrap takes one argument")
            return None
        t = type_of(c, scope, e.args[0], None, block, i)
        if t is None:
            return None
        if not (isinstance(t, WrapType) and t.wrap == Wrap.Maybe):
            c.report(e.span, scope.definition, f"unwrap({expr_text(e.args[0])}): "
                     f"{type_text(t)} is not a Maybe")
            return None
        return t.arg
    if e.callee == CANDIDATE:
        return type_of_candidate(c, scope, e, block, i)
    if e.callee in FIELD_OPS:
        return type_of_field_op(c, scope, e, block, i)
    if e.callee == COUNT:
        if len(e.args) != 1:
            c.report(e.span, scope.definition, "count takes one argument")
            return None
        t = type_of(c, scope, e.args[0], None, block, i)
        if t is not None and not (isinstance(t, WrapType) and t.wrap == Wrap.Span):
            c.report(e.span, scope.definition, f"count({expr_text(e.args[0])}): "
                     f"{type_text(t)} is not a Span")
        return SIZE
    if (e.callee in (TAKE, "frame.Use") and len(e.args) == 1
            and isinstance(e.args[0], Name) and e.args[0].name in scope.types):
        # A span operand's values: the owners it takes or the borrows it reads
        # (the value span of an extern, jit.md 3.7)
        operand = scope.types[e.args[0].name]
        if (isinstance(operand, WrapType) and operand.wrap == Wrap.Span
                and operand.arg == SRC):
            return WrapType(Wrap.Span, O if e.callee == TAKE else B)
    if e.callee == TAKE_RANGE:
        return type_of_take_range(c, scope, e, block, i)
    if e.callee == FRAME_ALLOCATE:
        if len(e.args) != 2:
            c.report(e.span, scope.definition, f"{e.callee} takes 2 operands, not "
                     f"{len(e.args)}")
            return T(Handle.NewFrame)
        expect(c, scope, e.args[0], T(Handle.Thread), block, i)
        n = type_of(c, scope, e.args[1], SIZE, block, i)
        if n is not None and not (isinstance(n, ScalarType) and n.scalar in INTEGERS):
            c.report(e.args[1].span, scope.definition, f"{e.callee}: "
                     f"{expr_text(e.args[1])} is {type_text(n)}, not an integer")
        return T(Handle.NewFrame)
    if e.callee == FRAME_DEPARTED:
        if len(e.args) != 1:
            c.report(e.span, scope.definition, f"{e.callee} takes 1 operand, not "
                     f"{len(e.args)}")
        else:
            expect(c, scope, e.args[0], T(Handle.Frame), block, i)
        return T(Handle.DeadFrame)
    prim = PRIMITIVES.get(e.callee)
    if prim is not None:
        if len(e.args) != len(prim.params):
            c.report(e.span, scope.definition, f"{e.callee} takes {len(prim.params)} "
                     f"arguments, not {len(e.args)}")
            return prim.result
        for arg, need in zip(e.args, prim.params):
            expect(c, scope, arg, need, block, i)
        if e.callee in MAYBE_HOME_OPS and want == WrapType(Wrap.Maybe, prim.result):
            # A home that may be vacant: its word or owner, or nothing
            return want
        return prim.result
    callee = c.externs.get(e.callee) or c.macros.get(e.callee)
    if callee is None:
        c.report(e.span, scope.definition, f"no row, macro or primitive {e.callee}")
        return None
    if isinstance(callee, Macro):
        scope.callees.add(callee.name)
    if isinstance(callee.result, Cases):
        c.report(e.span, scope.definition, f"{e.callee} has cases "
                 f"({', '.join(k.name for k in callee.result.cases)}): use a call "
                 "terminator")
        return None
    binding = check_args(c, scope, e.callee, callee.params, e.args, e.span, block, i)
    return substitute(callee.result.type, binding)


def type_of_take_range(c: Checker, scope: Scope, e: Call, block: str, i: int
                       ) -> Type | None:
    """`own.TakeRange %o, L.f[%d], a[%first], %n`: o proves layout L, whose
    field f is an array of value words; a is an Args or Span<Src> operand;
    the start indices and the count are integers"""
    d = scope.definition
    if len(e.args) != 5:
        c.report(e.span, d, f"{TAKE_RANGE} takes 5 operands, not {len(e.args)}")
        return UNIT
    base, ref, span, first, n = e.args
    assert isinstance(ref, FieldRef)
    have = type_of(c, scope, base, None, block, i)
    f = c.layouts.field(ref.layout, ref.field)
    if f is None:
        c.report(ref.span, d, f"{TAKE_RANGE} {ref.path}: no field {ref.path}")
    else:
        if have is not None and not c.layouts.proves(have, ref.layout):
            c.report(ref.span, d, f"{TAKE_RANGE} {expr_text(base)}, {ref.path}: "
                     f"{expr_text(base)} is {type_text(have)}, which does not prove "
                     f"layout {ref.layout}")
        kind = rop_layouts.element_kind(f.kind, True)
        if not (rop_layouts.access_type(f.kind, True) is not None
                and isinstance(kind, WordKind) and kind.owned):
            c.report(ref.span, d, f"{TAKE_RANGE} {ref.path}: not an array of value words")
    t = operand_type(scope, span.name) if isinstance(span, Name) else None
    if t is None or not (is_args(t) or is_span_of(t, SRC)):
        c.report(e.span, d, f"{TAKE_RANGE} {expr_text(span)}[...]: {expr_text(span)} "
                 "is not an Args or Span<Src> operand")
    for x in (ref.index, first, n):
        if x is None:
            c.report(ref.span, d, f"{TAKE_RANGE} {ref.path}: the first element is "
                     f"{ref.path}[%d]")
            continue
        it = (expect(c, scope, x, SIZE, block, i) if isinstance(x, Nat)
              else type_of(c, scope, x, None, block, i))
        if it is not None and it not in INDEX_TYPES:
            c.report(x.span, d, f"{expr_text(x)} is {type_text(it)}, expected Size or an "
                     "unsigned scalar")
    return UNIT


def check_args(c: Checker, scope: Scope, callee: str, params: tuple[Param, ...],
               args: tuple[Operand, ...], span: SrcSpan, block: str, i: int
               ) -> dict[str, Schema]:
    binding: dict[str, Schema] = {}
    if len(args) != len(params):
        c.report(span, scope.definition, f"{callee} takes {len(params)} arguments, "
                 f"not {len(args)}")
        return binding
    for arg, p in zip(args, params):
        want = substitute(p.type, binding)
        have = type_of(c, scope, arg, want, block, i)
        if have is None:
            continue
        if is_optional_source(scope, arg, want, have):
            continue
        if not unify(want, have, binding):
            c.report(arg.span, scope.definition, f"{callee}: argument {p.name} is "
                     f"{type_text(want)}; {expr_text(arg)} is {type_text(have)}")
    return binding


def type_of_field_op(c: Checker, scope: Scope, e: Call, block: str, i: int
                     ) -> Type | None:
    """The field operations and compares (jit.md §3.2, §4.3)"""
    lays = c.layouts
    d = scope.definition

    def arity(n: int) -> bool:
        if len(e.args) != n:
            c.report(e.span, d, f"{e.callee} takes {n} operands, not {len(e.args)}")
            return False
        return True

    if e.callee in (LOAD_FIELD, STORE_FIELD, INIT_FIELD):
        store = e.callee != LOAD_FIELD
        if not arity(3 if store else 2):
            return None
        base, ref = e.args[0], e.args[1]
        have = type_of(c, scope, base, None, block, i)
        assert isinstance(ref, FieldRef)
        f = lays.field(ref.layout, ref.field)
        if f is None:
            what = (f"layout {ref.layout} declares no field {ref.field}"
                    if ref.layout in lays.by_name else f"no layout {ref.layout}")
            c.report(ref.span, d, f"{e.callee} {ref.path}: {what}")
            return None
        if have is not None and not lays.proves(have, ref.layout):
            c.report(ref.span, d, f"{e.callee} {expr_text(base)}, {ref.path}: "
                     f"{expr_text(base)} is {type_text(have)}, which does not prove "
                     f"layout {ref.layout}")
        indexed = ref.index is not None
        if indexed:
            # An index is a Size, or a narrower unsigned scalar that widens
            # to one (a U16 slot number)
            it = (expect(c, scope, ref.index, SIZE, block, i)
                  if isinstance(ref.index, Nat)
                  else type_of(c, scope, ref.index, None, block, i))
            if it is not None and it not in INDEX_TYPES:
                c.report(ref.index.span, d, f"{expr_text(ref.index)} is {type_text(it)}, "
                         "expected Size or an unsigned scalar")
        if not store:
            t = rop_layouts.access_type(f.kind, indexed)
            if t is None:
                c.report(ref.span, d, f"{e.callee} {expr_text(ref)}: "
                         + ("an array field is read by element, L.f[%i]" if not indexed
                            else f"{ref.path} is not an array"))
            return t
        if f.mutability is Mutability.init and e.callee == STORE_FIELD:
            c.report(ref.span, d, f"{e.callee} {ref.path}: an init field is set only "
                     "before the object escapes, by obj.InitField")
        if (e.callee == STORE_FIELD and (ref.layout, ref.field) in FRAME_LINKS
                and d not in FRAME_TRANSITIONS):
            c.report(ref.span, d, f"{e.callee} {ref.path}: a frame link is written only "
                     f"by a frame transition ({', '.join(FRAME_TRANSITIONS)})")
        if indexed and rop_layouts.access_type(f.kind, True) is None:
            c.report(ref.span, d, f"{e.callee} {expr_text(ref)}: {ref.path} is not an array")
            return None
        if e.callee == INIT_FIELD:
            kind = rop_layouts.element_kind(f.kind, indexed)
            want = rop_layouts.init_type(kind)
            if want is None:
                c.report(ref.span, d, f"{e.callee} {expr_text(ref)}: "
                         + ("an array field is set by element, L.f[%i]"
                            if rop_layouts.access_type(f.kind, False) is None
                            else "only a value word, a pointer or a scalar is set"))
                return None
            if isinstance(kind, PtrKind) and isinstance(e.args[2], Nat) and e.args[2].value == 0:
                # 0 leaves a pointer field empty (NULL)
                return UNIT
            if isinstance(want, LayoutType):
                # A pointer field takes any value that proves its layout
                have = type_of(c, scope, e.args[2], None, block, i)
                if have is not None and not lays.proves(have, want.layout):
                    c.report(e.args[2].span, d, f"{expr_text(e.args[2])} is "
                             f"{type_text(have)}, which does not prove layout {want.layout}")
                return UNIT
            expect(c, scope, e.args[2], want, block, i)
            return UNIT
        kinds = rop_layouts.store_types(rop_layouts.element_kind(f.kind, indexed))
        if kinds is None:
            c.report(ref.span, d, f"{e.callee} {ref.path}: only a value word or a "
                     "scalar is stored")
            return None
        kind = rop_layouts.element_kind(f.kind, indexed)
        if (isinstance(kind, WordKind) and kind.optional and isinstance(e.args[2], Nat)
                and e.args[2].value == 0):
            # 0 empties an optional word (NULL)
            return kinds[1]
        expect(c, scope, e.args[2], kinds[0], block, i)
        return kinds[1]
    if e.callee == MAKE_RECIPE:
        return type_of_make_recipe(c, scope, e, block, i)
    if e.callee == AS:
        if not arity(2):
            return None
        have = type_of(c, scope, e.args[0], None, block, i)
        target = e.args[1]
        lay = lays.by_name.get(target.name) if isinstance(target, Name) else None
        if lay is None:
            c.report(target.span, d, f"{e.callee}: {expr_text(target)} is not a layout")
            return None
        if lay.exact is None and lay.view is None:
            c.report(target.span, d, f"{e.callee} {lay.name}: no exact type or view fact "
                     f"proves layout {lay.name} (exact(...), view(...))")
        if have is not None and have not in (B, O, T(Handle.Obj)) and not isinstance(
                have, LayoutType):
            c.report(e.span, d, f"{e.callee}: {expr_text(e.args[0])} is "
                     f"{type_text(have)}, not a value or an object")
        return LayoutType(lay.name)
    if e.callee in rop_layouts.SLOT_VIEWS:
        if not arity(2):
            return None
        have = type_of(c, scope, e.args[0], None, block, i)
        if have is not None and not lays.proves(have, rop_layouts.OBJECT):
            c.report(e.span, d, f"{e.callee}: {expr_text(e.args[0])} is {type_text(have)}, "
                     "not an object")
        expect(c, scope, e.args[1], SchemaType(SchemaCtor.Recipe, Schema.Attr), block, i)
        return rop_layouts.SLOT_VIEWS[e.callee].result
    if e.callee in (INLINE_VALUES, rop_layouts.MANAGED_DICT):
        if not arity(1):
            return None
        have = type_of(c, scope, e.args[0], None, block, i)
        if have is not None and not lays.proves(have, rop_layouts.OBJECT):
            c.report(e.span, d, f"{e.callee}: {expr_text(e.args[0])} is {type_text(have)}, "
                     "not an object")
        return LayoutType("InlineValues" if e.callee == INLINE_VALUES else "Dict")
    if e.callee in rop_layouts.SLOT_STORES:
        if not arity(3):
            return None
        have = type_of(c, scope, e.args[0], None, block, i)
        if have is not None and not lays.proves(have, rop_layouts.OBJECT):
            c.report(e.span, d, f"{e.callee}: {expr_text(e.args[0])} is {type_text(have)}, "
                     "not an object")
        expect(c, scope, e.args[1], SchemaType(SchemaCtor.Recipe, Schema.Attr), block, i)
        expect(c, scope, e.args[2], O, block, i)
        return rop_layouts.SLOT_STORES[e.callee].result
    if e.callee == rop_layouts.UNICODE_ENTRY:
        if not arity(2):
            return None
        expect(c, scope, e.args[0], LayoutType("DictKeys"), block, i)
        expect(c, scope, e.args[1], ScalarType(Scalar.U32), block, i)
        return LayoutType("UnicodeEntry")
    if e.callee == rop_layouts.GENERAL_ENTRY:
        if not arity(2):
            return None
        expect(c, scope, e.args[0], LayoutType("DictKeys"), block, i)
        expect(c, scope, e.args[1], ScalarType(Scalar.U32), block, i)
        return LayoutType("DictKeyEntry")
    if e.callee == FB_LOAD:
        if not arity(2):
            return None
        have = type_of(c, scope, e.args[0], None, block, i)
        name = e.args[1]
        lay = lays.of_schema_type(have) if isinstance(have, SchemaType) else None
        if lay is None:
            if have is not None:
                c.report(e.span, d, f"{e.callee}: {expr_text(e.args[0])} is "
                         f"{type_text(have)}, not an entry or recipe with a layout")
            return None
        f = lays.field(lay.name, name.name) if isinstance(name, Name) else None
        if f is None:
            c.report(name.span, d, f"{e.callee}: layout {lay.name} declares no field "
                     f"{expr_text(name)}")
            return None
        t = rop_layouts.access_type(f.kind, False)
        if t is None:
            c.report(name.span, d, f"{e.callee}: {lay.name}.{f.name} is an array")
        return t
    if e.callee == TYPE_OBJECT:
        if not arity(1):
            return None
        a = e.args[0]
        if not (isinstance(a, Name) and (a.name in BuiltinType.__members__
                                         or a.name in scope.type_params)):
            c.report(a.span, d, f"{e.callee}: {expr_text(a)} is not a builtin type")
        return LayoutType("Type")
    assert e.callee in COMPARES
    if not arity(2):
        return None
    a, b = e.args
    first = None if isinstance(a, Nat) else type_of(c, scope, a, None, block, i)
    # A pointer against 0 is the NULL test (an empty optional member)
    if isinstance(first, LayoutType) and isinstance(b, Nat) and b.value == 0:
        if e.callee in rop_layouts.ORDERED:
            c.report(e.span, d, f"{e.callee} compares scalars")
        return BOOL
    second = type_of(c, scope, b, first, block, i)
    if first is None and isinstance(a, Nat):
        first = type_of(c, scope, a, second, block, i)
    # A name is its interned str object, which compares by identity
    pointers = all(t in (T(Handle.Obj), T(Handle.Name)) or isinstance(t, LayoutType)
                   for t in (first, second))
    # An enum member compares with an integer field as its C constant
    member = {type(first), type(second)} == {EnumType, ScalarType} and all(
        t.scalar in INTEGERS for t in (first, second) if isinstance(t, ScalarType))
    # Two members of one enum compare by identity; order is not declared
    same_enum = isinstance(first, EnumType) and first == second and (
        e.callee not in rop_layouts.ORDERED)
    if first is not None and second is not None and not pointers and not member and (
            not same_enum) and (first != second or not isinstance(first, ScalarType)):
        c.report(e.span, d, f"{e.callee}: {type_text(first)} and {type_text(second)} "
                 "are not two scalars of one type or two pointers")
    if pointers and e.callee in rop_layouts.ORDERED:
        c.report(e.span, d, f"{e.callee} compares scalars")
    check_compare_domain(c, d, e, first, second)
    return BOOL


def check_compare_domain(c: Checker, d: str, e: Call, first: Type | None,
                         second: Type | None) -> None:
    """A builtin compare is of integers, Bools or enum members (the backend's
    `cmp`): doubles compare with arith.EqDoubles and its kind, and Lt and Le
    are signed, so not of U64 (arith.LtU is)"""
    for t in (first, second):
        if not isinstance(t, ScalarType):
            continue
        if t.scalar is Scalar.F64:
            c.report(e.span, d, f"{e.callee} compares integers: doubles compare with "
                     "arith.EqDoubles, arith.LtDoubles and arith.LeDoubles")
        elif e.callee in rop_layouts.ORDERED and t.scalar not in INTEGERS | {Scalar.Scaled51}:
            c.report(e.span, d, f"{e.callee} orders integers, not {type_text(t)}")
        elif e.callee in ("arith.Lt", "arith.Le") and t.scalar is Scalar.U64:
            c.report(e.span, d, f"{e.callee} is signed: an unsigned 64-bit order is "
                     "arith.LtU")


def type_of_candidate(c: Checker, scope: Scope, e: Call, block: str, i: int
                      ) -> Type | None:
    if not e.args or not isinstance(e.args[0], Name):
        c.report(e.span, scope.definition, "candidate(Family.Arm[, recipe]) names an arm")
        return None
    name = e.args[0].name
    members = c.member_sets.get(name)
    arm = c.arms.get(next(iter(members.arms.values())) if members else name)
    if arm is None:
        c.report(e.args[0].span, scope.definition, f"candidate: no arm {e.args[0].name}")
        return None
    fam = c.families.get(arm.family)
    schemas = feedback_schemas(fam.params) if fam else []
    if not schemas:
        c.report(e.span, scope.definition, f"candidate: family {arm.family} has no "
                 "feedback schema")
        return None
    schema = schemas[0]
    if len(e.args) > 2:
        c.report(e.span, scope.definition, "candidate takes an arm and at most a recipe")
    elif len(e.args) == 2:
        expect(c, scope, e.args[1], SchemaType(SchemaCtor.Recipe, schema), block, i)
    return SchemaType(SchemaCtor.Candidate, schema)


def _dominates(idom: Mapping[str, str | None], dom: str, node: str) -> bool:
    cur: str | None = node
    while cur is not None:
        if cur == dom:
            return True
        cur = idom.get(cur)
    return False


def _is_pair_retire(stmt: Publish) -> bool:
    return any(
        d.kind is DebtKind.spent and (d.subject == "pair" or d.subject.startswith("pair."))
        for d in stmt.debts
    )


def _is_exhaustion_event_term(term: Term) -> bool:
    if not isinstance(term, CallTerm):
        return False
    if term.callee in ("frame.StopIterationEvent", "frame.ForIterLateExit"):
        return True
    if term.callee == "frame.BranchEvent":
        return len(term.args) >= 4 and isinstance(term.args[3], BoolLit) and term.args[3].value
    return False


def _reachable_blocks(blocks: Mapping[str, Block], start: str) -> set[str]:
    seen: set[str] = set()
    todo = [start]
    while todo:
        lab = todo.pop()
        if lab in seen or lab not in blocks:
            continue
        seen.add(lab)
        for succ in successors(blocks[lab].term):
            if succ not in seen:
                todo.append(succ)
    return seen


def check_observer_invariants(c: Checker) -> None:
    """Static build-time observer ordering & snapshot invariants:
    1. In ForIter/IterClose arms invoking an exhaustion/branch event, the event
       extern must dominate every `retire [spent pair]` (never event-after-retire).
    2. In Yield/YieldFrom arms invoking `frame.YieldEvent`, no `own.Take`,
       `own.Evict`, or `frame.Use` of `value` may occur after `frame.YieldEvent`.
    3. Every non-observed ForIter arm whose Python-reentrant step takes Frame
       and has `effects(runs_python)` must invoke `frame.ForIterLateExit`
       dominating any `retire [spent pair]` reachable from that step."""
    all_arms = list(c.arms.values()) + list(c.completions.values())
    for a in all_arms:
        ginfo = c.graphs.get(a.name)
        if ginfo is None:
            continue
        blocks = {b.label: b for b in a.graph.blocks}
        idom = ginfo.idom

        # Rule 1 & Rule 3: ForIter / IterClose observer ordering & late-exit coverage.
        if a.family in ("ForIter", "IterClose"):
            event_blocks = [b.label for b in a.graph.blocks
                            if _is_exhaustion_event_term(b.term)]
            late_exit_blocks = [b.label for b in a.graph.blocks
                                if isinstance(b.term, CallTerm)
                                and b.term.callee == "frame.ForIterLateExit"]
            retire_sites: list[tuple[str, Publish]] = []
            for b in a.graph.blocks:
                for s in flat_stmts(b.stmts):
                    if isinstance(s, Publish) and _is_pair_retire(s):
                        retire_sites.append((b.label, s))

            if event_blocks:
                for rlab, pub in retire_sites:
                    # Event must strictly precede retirement: since observer events are
                    # CallTerm terminators, a dominating event block must be a strict
                    # dominator of rlab (rlab != elab and elab dominates rlab).
                    if not any(elab != rlab and _dominates(idom, elab, rlab)
                               for elab in event_blocks):
                        c.report(pub.span, a.name,
                                 "observer invariant: retire [spent pair] is not dominated by "
                                 "an exhaustion/branch event extern")
                    # Also forbid any exhaustion/branch event reachable AFTER retirement
                    # (same block terminator or any successor block).
                    after_blocks = _reachable_blocks(blocks, rlab)
                    for elab in event_blocks:
                        if elab in after_blocks:
                            c.report(blocks[elab].term.span, a.name,
                                     f"observer invariant: {blocks[elab].term.callee} occurs "
                                     "after retire [spent pair]")

            if a.family == "ForIter" and not a.observes and a.completion is None:
                py_step_blocks: list[Block] = []
                for b in a.graph.blocks:
                    if isinstance(b.term, CallTerm):
                        ext = c.externs.get(b.term.callee)
                        if (ext is not None
                                and Effect.runs_python in ext.contract.effect_set
                                and any(p.type == HandleType(Handle.Frame) for p in ext.params)
                                and b.term.callee != "frame.ForIterLateExit"):
                            py_step_blocks.append(b)
                for sb in py_step_blocks:
                    reach_from_step = set()
                    for succ in successors(sb.term):
                        reach_from_step |= _reachable_blocks(blocks, succ)
                    for rlab, pub in retire_sites:
                        if rlab not in reach_from_step:
                            continue
                        if not any(elab != rlab and _dominates(idom, elab, rlab)
                                   for elab in late_exit_blocks):
                            c.report(pub.span, a.name,
                                     f"observer invariant: non-observed ForIter arm with "
                                     f"runs_python step {sb.term.callee} retires pair without "
                                     "dominating frame.ForIterLateExit")

        # Rule 2: Yield / YieldFrom arms must not re-read/take `value` after frame.YieldEvent.
        if a.family in ("Yield", "YieldFrom"):
            yield_event_blocks = [b for b in a.graph.blocks
                                  if isinstance(b.term, CallTerm)
                                  and b.term.callee == "frame.YieldEvent"]
            for yb in yield_event_blocks:
                post_blocks: set[str] = set()
                for succ in successors(yb.term):
                    post_blocks |= _reachable_blocks(blocks, succ)
                for plab in sorted(post_blocks):
                    pb = blocks[plab]
                    for s in flat_stmts(pb.stmts):
                        if (isinstance(s, Let)
                                and s.value.callee in ("own.Take", "own.Evict", "frame.Use")
                                and s.value.args
                                and isinstance(s.value.args[0], Name)
                                and s.value.args[0].name == "value"):
                            c.report(s.span, a.name,
                                     f"observer invariant: {s.value.callee} value occurs after "
                                     "frame.YieldEvent (must consume captured ok(%w: O))")


def check_macro_case_trails(c: Checker) -> None:
    """Enforce that every cf.Branch inside a macro reaching non-cold cases()
    exits is either trail-recorded (TRAIL_LOAD_FIELDS / TRAIL_OPS / fb.Load)
    or statically settled (constant, scalar/enum param, operand fact test, or
    disjoint arm exits), and that no cold branch inside a macro can bypass a
    downstream trail-recorded branch to reach a non-cold case exit."""
    # 1. Helper macros returning a value derived from trail-recorded sources
    #    (e.g. obj.IsUnicodeKeys reading DictKeys.kind).
    trail_macros: set[str] = set()
    changed = True
    while changed:
        changed = False
        for mname, mac in c.macros.items():
            if (mname in trail_macros or mac.graph is None
                    or not isinstance(mac.result, Returns)):
                continue
            for b in mac.graph.blocks:
                for st in flat_stmts(b.stmts):
                    if isinstance(st, Let):
                        v = st.value
                        if ((v.callee == "obj.LoadField" and len(v.args) >= 2 and
                                getattr(v.args[1], "path", None) in TRAIL_LOAD_FIELDS)
                                or v.callee in TRAIL_OPS
                                or v.callee in trail_macros):
                            trail_macros.add(mname)
                            changed = True
                            break
                if mname in trail_macros:
                    break

    adapt_macros = {mname for mname, mac in c.macros.items()
                    if mac.contract.adapts not in (None, ADAPTS_COUNTER)}

    # 2. Collect non-miss/non-raise exits per arm block and direct callers.
    arm_exits: dict[str, dict[str, set[tuple[str, tuple[str, ...]]]]] = {}
    direct_arm_callers: dict[str, list[tuple[str, CallTerm]]] = {m: [] for m in c.macros}
    direct_macro_callers: dict[str, list[tuple[str, CallTerm]]] = {m: [] for m in c.macros}
    for aname, arm in c.arms.items():
        if arm.observes or arm.completion is not None or aname not in c.graphs:
            continue
        ablocks = {b.label: b for b in arm.graph.blocks}
        ex_map: dict[str, set[tuple[str, tuple[str, ...]]]] = {}
        for lab in ablocks:
            ex: set[tuple[str, tuple[str, ...]]] = set()
            for r in _reachable_blocks(ablocks, lab):
                t = ablocks[r].term
                if isinstance(t, Exit) and t.kind not in ("miss", "raise", "unwind"):
                    ex.add((t.kind, tuple(str(a) for a in t.args)))
            ex_map[lab] = ex
        arm_exits[aname] = ex_map
        for b in arm.graph.blocks:
            if isinstance(b.term, CallTerm) and b.term.callee in direct_arm_callers:
                direct_arm_callers[b.term.callee].append((aname, b.term))
    for mname, mac in c.macros.items():
        if mac.graph is None:
            continue
        for b in mac.graph.blocks:
            if isinstance(b.term, CallTerm) and b.term.callee in direct_macro_callers:
                direct_macro_callers[b.term.callee].append((mname, b.term))

    # 3. Track macros reachable from non-adaptation arms (skip adapt-only helpers).
    non_adapt_called: set[str] = set()

    def mark_callees(graph: Graph) -> None:
        for b in graph.blocks:
            for st in flat_stmts(b.stmts):
                if isinstance(st, Let) and st.value.callee in c.macros:
                    cn = st.value.callee
                    if cn not in adapt_macros and cn not in non_adapt_called:
                        non_adapt_called.add(cn)
                        if c.macros[cn].graph is not None:
                            mark_callees(c.macros[cn].graph)
            if isinstance(b.term, CallTerm) and b.term.callee in c.macros:
                cn = b.term.callee
                if cn not in adapt_macros and cn not in non_adapt_called:
                    non_adapt_called.add(cn)
                    if c.macros[cn].graph is not None:
                        mark_callees(c.macros[cn].graph)

    for aname, arm in c.arms.items():
        if not arm.observes and arm.completion is None and aname in c.graphs:
            mark_callees(arm.graph)

    def macro_derived_trail(blocks: Mapping[str, Block],
                            order: tuple[str, ...]) -> set[str]:
        derived: set[str] = set()
        for lab in order:
            b = blocks[lab]
            for st in flat_stmts(b.stmts):
                if isinstance(st, Let):
                    v = st.value
                    if ((v.callee == "obj.LoadField" and len(v.args) >= 2 and
                            getattr(v.args[1], "path", None) in TRAIL_LOAD_FIELDS)
                            or v.callee in TRAIL_OPS
                            or v.callee in trail_macros
                            or v.callee == "fb.Load"):
                        derived.add(st.name)
                    elif any(isinstance(a, Name) and a.name in derived for a in v.args):
                        derived.add(st.name)
            if isinstance(b.term, Goto):
                tgt = b.term.target
                for a, p in zip(tgt.args, blocks[tgt.label].params):
                    if isinstance(a, Name) and a.name in derived:
                        derived.add(p.name)
        return derived

    def is_static_or_fact_cond(mac: Macro, cond: object,
                               blocks: Mapping[str, Block],
                               order: tuple[str, ...]) -> bool:
        if isinstance(cond, BoolLit):
            return True
        if not isinstance(cond, Name):
            return False
        static_vals = {p.name for p in mac.params
                       if isinstance(p.type, (ScalarType, EnumType))}
        param_views = {p.name for p in mac.params}
        fact_tested: set[str] = set()
        # A block parameter whose every incoming Goto argument is a constant
        # (e.g. ^Said(%hit: Bool) fed by BoolLit true/false) folds statically.
        param_args: dict[str, list[object]] = {}
        for lab in order:
            b = blocks[lab]
            if isinstance(b.term, Goto):
                tgt = b.term.target
                for a, p in zip(tgt.args, blocks[tgt.label].params):
                    param_args.setdefault(p.name, []).append(a)
        for pname, args in param_args.items():
            if args and all(isinstance(a, BoolLit) or (isinstance(a, Name) and a.name in static_vals)
                            for a in args):
                static_vals.add(pname)
        for lab in order:
            b = blocks[lab]
            for st in flat_stmts(b.stmts):
                if isinstance(st, Let):
                    v = st.value
                    if (v.callee in ("val.AsObject", "obj.As", "val.Unwrap")
                            and v.args and isinstance(v.args[0], Name)
                            and v.args[0].name in param_views):
                        param_views.add(st.name)
                    if all(not isinstance(a, Name) or a.name in static_vals for a in v.args):
                        static_vals.add(st.name)
                    callee_decl = c.externs.get(v.callee) or c.macros.get(v.callee)
                    if callee_decl is not None and callee_decl.test is not None:
                        if all(not isinstance(a, Name) or a.name in param_views
                               or a.name in static_vals for a in v.args):
                            fact_tested.add(st.name)
                    if (v.callee == "obj.LoadField" and len(v.args) >= 2
                            and getattr(v.args[1], "path", None) == "Object.type"
                            and isinstance(v.args[0], Name)
                            and v.args[0].name in param_views):
                        param_views.add(st.name)
                    if v.callee == "arith.Eq" and len(v.args) == 2:
                        a0, a1 = v.args
                        if ((isinstance(a0, Name) and a0.name in param_views)
                                or (isinstance(a1, Name) and a1.name in param_views)):
                            fact_tested.add(st.name)
        return cond.name in static_vals or cond.name in fact_tested

    for mname, mac in sorted(c.macros.items()):
        if (mac.graph is None or mname not in c.graphs
                or not isinstance(mac.result, Cases) or mname in adapt_macros):
            continue
        has_any_caller = bool(direct_arm_callers[mname] or direct_macro_callers[mname])
        if has_any_caller and mname not in non_adapt_called:
            continue
        hot_cases = {case.name for case in mac.result.cases if case.freq is not Freq.cold}
        if len(hot_cases) < 2:
            continue
        blocks = {b.label: b for b in mac.graph.blocks}
        order = c.graphs[mname].order
        derived = macro_derived_trail(blocks, order)

        def reach_hot_cases(lab: str) -> set[str]:
            out: set[str] = set()
            for r in _reachable_blocks(blocks, lab):
                t = blocks[r].term
                if isinstance(t, Exit) and t.kind in hot_cases:
                    out.add(t.kind)
            return out

        noncold_trail_blocks: set[str] = set()
        for b in mac.graph.blocks:
            t = b.term
            if not isinstance(t, Branch):
                continue
            e0, e1 = t.if_true, t.if_false
            if e0.target is None or e1.target is None:
                continue
            if e0.freq is not Freq.cold and e1.freq is not Freq.cold:
                r0 = reach_hot_cases(e0.target.label)
                r1 = reach_hot_cases(e1.target.label)
                if not r0 or not r1:
                    continue
                is_trail = isinstance(t.cond, Name) and t.cond.name in derived
                if is_trail:
                    noncold_trail_blocks.add(b.label)
                    continue
                settled_by_exit = False
                if direct_arm_callers[mname]:
                    all_disjoint = True
                    for aname, ct in direct_arm_callers[mname]:
                        cex: dict[str, set[tuple[str, tuple[str, ...]]]] = {}
                        for ce in ct.edges:
                            if (ce.case in hot_cases and ce.freq is not Freq.cold
                                    and not ce.miss and ce.target is not None):
                                cex[ce.case] = arm_exits[aname][ce.target.label]
                        ex0 = set().union(*(cex.get(cn, set()) for cn in r0))
                        ex1 = set().union(*(cex.get(cn, set()) for cn in r1))
                        if ex0 & ex1:
                            all_disjoint = False
                            break
                    settled_by_exit = all_disjoint
                elif not (r0 & r1):
                    # Standalone macro with disjoint hot cases has no arm-exit
                    # overlap evidence here.
                    settled_by_exit = True
                if not settled_by_exit and not is_static_or_fact_cond(mac, t.cond, blocks, order):
                    c.report(t.span, mname,
                             f"case-trail invariant: non-cold branch at ^{b.label} can reach "
                             f"non-cold cases {sorted(r0 | r1)} without a trail-recorded or "
                             "statically settled condition")

        for b in mac.graph.blocks:
            t = b.term
            if not isinstance(t, Branch):
                continue
            e0, e1 = t.if_true, t.if_false
            if e0.target is None or e1.target is None:
                continue
            if (e0.freq is Freq.cold) != (e1.freq is Freq.cold):
                cold_e = e0 if e0.freq is Freq.cold else e1
                hot_e = e1 if e0.freq is Freq.cold else e0
                rc = reach_hot_cases(cold_e.target.label)
                if not rc:
                    continue
                hot_reach = _reachable_blocks(blocks, hot_e.target.label)
                bypassed = sorted(hot_reach & noncold_trail_blocks)
                if bypassed:
                    c.report(t.span, mname,
                             f"case-trail invariant: cold branch at ^{b.label} reaches non-cold "
                             f"case(s) {sorted(rc)} while bypassing trail-recorded branch(es) "
                             f"{bypassed}; make the branch non-cold and trail-recorded or route "
                             "to a cold case")


def _pre_publish_closed_operands(block: Block, pub: Publish) -> tuple[str, ...]:
    """Return the ordered tuple of spent source operands explicitly taken with
    `own.Take` and closed with `own.Close` in `block` before `pub`."""
    taken: dict[str, str] = {}
    closed: list[str] = []
    for st in flat_stmts(block.stmts):
        if st is pub:
            break
        if (isinstance(st, Let) and isinstance(st.value, Call)
                and st.value.callee in TAKES and st.value.args
                and isinstance(st.value.args[0], Name)):
            taken[st.name] = st.value.args[0].name
        elif (isinstance(st, Let) and isinstance(st.value, Call)
              and st.value.callee == "own.Close"
              and st.value.args and isinstance(st.value.args[0], Name)):
            operand = taken.get(st.value.args[0].name)
            if operand is not None:
                closed.append(operand)
    return tuple(closed)


def _block_runs_python_reachable(c: Checker, a: Arm, target_label: str) -> bool:
    """Whether `target_label` in arm `a` is reachable from a CallTerm whose
    callee declares Effect.runs_python."""
    blocks = {b.label: b for b in a.graph.blocks}
    py_roots: list[str] = []
    for b in a.graph.blocks:
        if isinstance(b.term, CallTerm):
            callee = c.externs.get(b.term.callee) or c.macros.get(b.term.callee)
            if callee is not None and any(
                e.effect is Effect.runs_python for e in callee.contract.effects
            ):
                for edge in term_edges(b.term):
                    if edge.target is not None:
                        py_roots.append(edge.target.label)
    for root in py_roots:
        if target_label in _reachable_blocks(blocks, root):
            return True
    return False


PUBLISH_RETIRE_PARITY_FAMILIES = ("Add", "Binary", "GetItem", "GetAttr", "Call", "CallKw")

# Non-parity arms that RegCFG store_elim may fold directly into a local dst
# because none of their value-publishing `frame.Publish` statements retire any
# `spent` operand (inputs are moved into a container or never popped).
STORE_ELIM_NO_SPENT_RETIRE_ARMS = ("Build.Tuple", "Build.List")
STORE_ELIM_NO_SPENT_RETIRE_FAMILIES = ("ForIter",)

# Canonical set of ROP_OP_* suffixes statically proven safe for RegCFG
# store_elim_inputs_safe() in Python/regcfg/passes.c.
STORE_ELIM_RETIRE_SAFE_OPCODES = frozenset({
    *(f"{fam}_Generic" for fam in PUBLISH_RETIRE_PARITY_FAMILIES),
    *(f"{fam}_Generic" for fam in STORE_ELIM_NO_SPENT_RETIRE_FAMILIES),
    *(arm.replace(".", "_") for arm in STORE_ELIM_NO_SPENT_RETIRE_ARMS),
})

# Predicates whose truth proves every borrowed Src operand they test is a
# finalizer-free exact builtin (inline int, exact float, exact str, an exact
# immortal builtin type, or a static builtin type's method descriptor), so
# retiring it after `frame.Publish` cannot run Python `__del__`.
# Note: `call.CalleeBound` is intentionally excluded because a PyCFunctionObject
# holds a strong reference to `m_self`, which may be a ModuleType subclass with
# `__del__`.
FINALIZER_FREE_VALUE_TESTS = frozenset({
    "val.BothInlineInt",
    "val.FloatOperands",
    "val.InlineIntKey",
    "obj.BothExactStr",
    "obj.TextBinaryApplies",
    "obj.CompactAsciiStr",
    "obj.ExactStr",
    "call.CalleeIsType",
    "call.CalleeIsStr",
    "call.CalleeIsTuple",
    "call.CalleeBoundMethod",
})


def _proven_finalizer_free_operands(a: Arm) -> dict[str, set[str]]:
    """Forward dataflow over arm `a`: for each block label, return the set of
    source operand names proven to hold a finalizer-free exact builtin
    (inline int / exact float / exact str) on every path from ^entry."""
    blocks = {b.label: b for b in a.graph.blocks}
    # Map SSA value -> source operand name for `frame.Use op` across the arm,
    # and boolean SSA value -> set of operands proven finalizer-free when true.
    val_operand: dict[str, str] = {}
    bool_proves: dict[str, set[str]] = {}
    for b in a.graph.blocks:
        for st in flat_stmts(b.stmts):
            if not (isinstance(st, Let) and isinstance(st.value, Call)):
                continue
            callee = st.value.callee
            if (callee == "frame.Use" and st.value.args
                    and isinstance(st.value.args[0], Name)):
                val_operand[st.name] = st.value.args[0].name
            elif callee in FINALIZER_FREE_VALUE_TESTS:
                ops = {
                    val_operand[arg.name]
                    for arg in st.value.args
                    if isinstance(arg, Name) and arg.name in val_operand
                }
                if ops:
                    bool_proves[st.name] = ops

    in_sets: dict[str, set[str] | None] = {b.label: None for b in a.graph.blocks}
    if "entry" not in blocks:
        return {}
    in_sets["entry"] = set()
    worklist = ["entry"]
    while worklist:
        lab = worklist.pop()
        cur = set(in_sets[lab] or ())
        b = blocks[lab]
        for st in flat_stmts(b.stmts):
            if isinstance(st, Guard) and isinstance(st.cond, Name):
                cur |= bool_proves.get(st.cond.name, set())
        t = b.term
        edges: list[tuple[str, set[str]]] = []
        if isinstance(t, Branch):
            t_cur = cur | (bool_proves.get(t.cond.name, set())
                           if isinstance(t.cond, Name) else set())
            if t.if_true.target is not None:
                edges.append((t.if_true.target.label, t_cur))
            if t.if_false.target is not None:
                edges.append((t.if_false.target.label, cur))
        else:
            for dst in successors(t):
                edges.append((dst, cur))
        for dst, out_set in edges:
            if dst not in in_sets:
                continue
            prev = in_sets[dst]
            merged = set(out_set) if prev is None else (prev & out_set)
            if prev is None or merged != prev:
                in_sets[dst] = merged
                worklist.append(dst)
    return {lab: (s if s is not None else set()) for lab, s in in_sets.items()}


def proven_finalizer_free_at_publish(a: Arm, label: str) -> set[str]:
    """Source operand names proven finalizer-free at the first `frame.Publish`
    in block `label` of arm `a` (including `cf.Check` guards in `label` itself)."""
    proven = _proven_finalizer_free_operands(a)
    safe = set(proven.get(label, ()))
    block = next((b for b in a.graph.blocks if b.label == label), None)
    if block is None:
        return safe
    val_operand: dict[str, str] = {}
    bool_proves: dict[str, set[str]] = {}
    for st in flat_stmts(block.stmts):
        if isinstance(st, Publish):
            break
        if isinstance(st, Let) and isinstance(st.value, Call):
            if (st.value.callee == "frame.Use" and st.value.args
                    and isinstance(st.value.args[0], Name)):
                val_operand[st.name] = st.value.args[0].name
            elif st.value.callee in FINALIZER_FREE_VALUE_TESTS:
                ops = {
                    val_operand[arg.name]
                    for arg in st.value.args
                    if isinstance(arg, Name) and arg.name in val_operand
                }
                if ops:
                    bool_proves[st.name] = ops
        elif isinstance(st, Guard) and isinstance(st.cond, Name):
            safe |= bool_proves.get(st.cond.name, set())
    return safe


def check_publish_retire_parity(c: Checker) -> None:
    """Enforce universal publish-after-close parity for every family in
    PUBLISH_RETIRE_PARITY_FAMILIES (Add, Binary, GetItem, GetAttr) and verify
    that every non-parity arm/family whitelisted for RegCFG store_elim never
    retires a spent operand at a value-publishing frame.Publish.

    For parity families:
    - Rule A: Frame-entry arms must not `own.Take` pre-closed operands before
      `frame.Enter` and must name a completion arm.
    - Rule B: EVERY arm in the family (including `entry(...)`, `poly`,
      `inline`, `shared`, `split`, and completion arms) must close all
      expected spent operands in exact order before `frame.Publish`, unless
      every omitted expected operand is statically proven finalizer-free on
      all paths to that block."""
    for fam_name in PUBLISH_RETIRE_PARITY_FAMILIES:
        generic = c.arms.get(f"{fam_name}.Generic")
        fam = c.families.get(fam_name)
        if generic is None or fam is None:
            continue
        operands = {p.name: p.type for p in fam.params}
        uses_vector_publish = any(
            is_args(operands.get(d.subject))
            for b in generic.graph.blocks
            for st in flat_stmts(b.stmts)
            if isinstance(st, Publish) and st.bindings
            for d in st.debts
            if d.kind is DebtKind.spent
        )
        if uses_vector_publish:
            generic_spent_orders: list[tuple[str, ...]] = []
            for b in generic.graph.blocks:
                for st in flat_stmts(b.stmts):
                    if isinstance(st, Publish) and st.bindings:
                        sorder = tuple(
                            d.subject for d in st.debts
                            if d.kind is DebtKind.spent
                        )
                        if sorder:
                            generic_spent_orders.append(sorder)
            if not generic_spent_orders:
                c.report(generic.span, generic.name,
                         f"publish-retire parity: {generic.name} has no spent "
                         "call operands at frame.Publish")
                continue
            expected = generic_spent_orders[0]
            if (any(o != expected for o in generic_spent_orders[1:])
                    or not is_args(operands.get(expected[0]))):
                c.report(generic.span, generic.name,
                         f"publish-retire parity: inconsistent or non-vector-first "
                         f"spent order in {generic.name}: {generic_spent_orders}")
                continue
            expected_set = set(expected)
            family_arms = [
                a for tbl in (c.arms, c.completions)
                for a in tbl.values()
                if a.family == fam_name and a.locals is None
            ]
            for a in family_arms:
                # Rule A (call-shaped): every frame.Enter must either name a
                # completion arm (e.g. Call.Init -> Call.InitReturned) or
                # resume at a point whose spent set covers expected_set (proving
                # fn/args were transferred into the child frame before entry).
                for b in a.graph.blocks:
                    if isinstance(b.term, Exit) and b.term.kind == "enter":
                        if b.term.complete is not None:
                            continue
                        pt = c.points.get(b.term.resume) if b.term.resume else None
                        if pt is None or not expected_set.issubset(set(pt.spent)):
                            c.report(b.term.span, a.name,
                                     f"publish-retire parity: {a.name} enters without "
                                     f"spending {list(expected)} before frame.Enter "
                                     "or naming a completion arm")
                # Rule B (call-shaped): every value-publishing frame.Publish
                # must either have no spent debts (already stolen into a
                # generator/init frame) or declare the exact vector-first spent
                # order matching Generic (which rop_cgen/rop_templates retire
                # before loading old(dst) and writing dst).
                for b in a.graph.blocks:
                    for st in flat_stmts(b.stmts):
                        if not isinstance(st, Publish) or not st.bindings:
                            continue
                        sorder = tuple(
                            d.subject for d in st.debts
                            if d.kind is DebtKind.spent
                        )
                        if not sorder or sorder == expected:
                            continue
                        c.report(st.span, a.name,
                                 f"publish-retire parity: {a.name} ^{b.label} retires "
                                 f"spent {list(sorder)} at frame.Publish, but "
                                 f"{generic.name} retires {list(expected)} before "
                                 "frame.Publish")
            continue

        generic_orders: list[tuple[str, ...]] = []
        for b in generic.graph.blocks:
            for st in flat_stmts(b.stmts):
                if isinstance(st, Publish):
                    order = _pre_publish_closed_operands(b, st)
                    if order:
                        generic_orders.append(order)
        if not generic_orders:
            c.report(generic.span, generic.name,
                     f"publish-retire parity: {generic.name} does not close "
                     "spent operands before frame.Publish")
            continue
        expected = generic_orders[0]
        if any(o != expected for o in generic_orders[1:]):
            c.report(generic.span, generic.name,
                     f"publish-retire parity: inconsistent pre-publish close "
                     f"orders across {generic.name}: {generic_orders}")
            continue
        expected_set = set(expected)

        family_arms = [
            a for tbl in (c.arms, c.completions)
            for a in tbl.values()
            if a.family == fam_name and a.locals is None
        ]
        for a in family_arms:
            # Rule A: Frame-entry arms must not own.Take pre-closed operands
            # before frame.Enter (their completion arm closes them before Publish).
            for b in a.graph.blocks:
                if isinstance(b.term, Exit) and b.term.kind == "enter":
                    for st in flat_stmts(b.stmts):
                        if (isinstance(st, Let) and isinstance(st.value, Call)
                                and st.value.callee in TAKES and st.value.args
                                and isinstance(st.value.args[0], Name)
                                and st.value.args[0].name in expected_set):
                            c.report(st.value.span, a.name,
                                     f"publish-retire parity: {a.name} takes "
                                     f"'{st.value.args[0].name}' before frame.Enter; "
                                     f"keep {list(expected)} until completion so they "
                                     f"close before frame.Publish as in {generic.name}")
                    if b.term.complete is None:
                        c.report(b.term.span, a.name,
                                 f"publish-retire parity: {a.name} enters without a "
                                 f"completion arm to close {list(expected)} before "
                                 "frame.Publish")

            # Rule B: Every arm (including entry(...) / inline / poly /
            # completion) must close expected spent operands in exact order
            # before frame.Publish unless every omitted expected operand is
            # statically proven finalizer-free on all paths to that block.
            proven_safe = _proven_finalizer_free_operands(a)
            for b in a.graph.blocks:
                # Also include Guards in b itself before the Publish.
                safe_in_block = set(proven_safe.get(b.label, ()))
                val_operand: dict[str, str] = {}
                bool_proves: dict[str, set[str]] = {}
                for st in flat_stmts(b.stmts):
                    if isinstance(st, Let) and isinstance(st.value, Call):
                        if (st.value.callee == "frame.Use" and st.value.args
                                and isinstance(st.value.args[0], Name)):
                            val_operand[st.name] = st.value.args[0].name
                        elif st.value.callee in FINALIZER_FREE_VALUE_TESTS:
                            ops = {
                                val_operand[arg.name]
                                for arg in st.value.args
                                if isinstance(arg, Name) and arg.name in val_operand
                            }
                            if ops:
                                bool_proves[st.name] = ops
                    elif isinstance(st, Guard) and isinstance(st.cond, Name):
                        safe_in_block |= bool_proves.get(st.cond.name, set())
                    elif isinstance(st, Publish):
                        if not st.bindings:
                            continue
                        spent = {d.subject for d in st.debts
                                 if d.kind is DebtKind.spent}
                        if not expected_set.issubset(spent):
                            continue
                        actual = _pre_publish_closed_operands(b, st)
                        if actual == expected:
                            continue
                        omitted = expected_set - set(actual)
                        if not actual and omitted.issubset(safe_in_block):
                            continue
                        c.report(st.span, a.name,
                                 f"publish-retire parity: {a.name} ^{b.label} closes "
                                 f"{list(actual)} before frame.Publish, but "
                                 f"{generic.name} closes {list(expected)} before "
                                 "frame.Publish")

    # Rule C: Non-parity arms/families whitelisted for RegCFG store_elim must
    # never retire a spent operand at any value-publishing frame.Publish.
    no_spent_arms = [
        a for tbl in (c.arms, c.completions)
        for a in tbl.values()
        if a.locals is None and (
            a.name in STORE_ELIM_NO_SPENT_RETIRE_ARMS
            or a.family in STORE_ELIM_NO_SPENT_RETIRE_FAMILIES
        )
    ]
    for a in no_spent_arms:
        for b in a.graph.blocks:
            for st in flat_stmts(b.stmts):
                if not isinstance(st, Publish) or not st.bindings:
                    continue
                spent = [d.subject for d in st.debts if d.kind is DebtKind.spent]
                if spent:
                    c.report(st.span, a.name,
                             f"store_elim retire safety: {a.name} ^{b.label} "
                             f"retires spent operand(s) {spent} at a "
                             "value-publishing frame.Publish")


def check_wave2_schema_invariants(c: Checker) -> None:
    """Build-time F0/F1 schema invariants enforced directly in rop_check:
      1. call.CValue[0-4] must never bind a `_PyRop_*` helper symbol as %meth.
      2. own.RetireFailedCall must declare `releases(nodrain)` (never draining).
      3. Hash-mix recurrences (`_PyHash_MixIndex`: 17/8 XOR-shift) must use
         unsigned `arith.ShrU`, never signed `arith.Shr`.
      4. Set open-addressing probe bounds must read `obj.SetLinearProbes`,
         never hardcode literal `9` in `arith.Add`."""
    retire_failed = c.externs.get("own.RetireFailedCall")
    if retire_failed is not None:
        has_draining_release = any(
            e.effect is Effect.releases and not e.nodrain
            for e in retire_failed.contract.effects
        )
        if has_draining_release:
            c.report(retire_failed.span, retire_failed.name,
                     "own.RetireFailedCall must declare releases(nodrain)")

    rop_const_syms = {
        name: x.c.symbol
        for name, x in c.externs.items()
        if x.kind is RowKind.constant and x.c is not None
        and x.c.symbol.startswith("_PyRop_")
    }
    cvalue_ops = frozenset(f"call.CValue{i}" for i in range(5))

    graphs: list[tuple[str, Graph]] = []
    for name, m in c.macros.items():
        if m.graph is not None:
            graphs.append((name, m.graph))
    for name, a in c.arms.items():
        if a.graph is not None:
            graphs.append((name, a.graph))
    for name, a in c.completions.items():
        if a.graph is not None:
            graphs.append((name, a.graph))

    for def_name, graph in graphs:
        bound_rop_sym: dict[str, str] = {}
        touches_set_table = False
        for b in graph.blocks:
            for st in flat_stmts(b.stmts):
                if isinstance(st, Let) and isinstance(st.value, Call):
                    callee = st.value.callee
                    if callee in rop_const_syms:
                        bound_rop_sym[st.name] = rop_const_syms[callee]
                    for arg in st.value.args:
                        if isinstance(arg, FieldRef) and arg.layout in ("Set", "SetEntry"):
                            touches_set_table = True

        for b in graph.blocks:
            has_xor = False
            signed_mix_shifts: list[Call] = []
            for st in flat_stmts(b.stmts):
                if not isinstance(st, Let) or not isinstance(st.value, Call):
                    continue
                call = st.value
                if call.callee == "arith.Xor":
                    has_xor = True
                elif (call.callee == "arith.Shr" and len(call.args) == 2
                      and isinstance(call.args[1], Nat)
                      and call.args[1].value in (17, 8)):
                    signed_mix_shifts.append(call)
                elif (touches_set_table and call.callee == "arith.Add"
                      and len(call.args) == 2
                      and isinstance(call.args[1], Nat)
                      and call.args[1].value == 9):
                    c.report(call.span, def_name,
                             "hardcoded set linear-probe count 9; "
                             "use obj.SetLinearProbes")
                elif call.callee in cvalue_ops and call.args:
                    meth = call.args[0]
                    if isinstance(meth, Name) and meth.name in bound_rop_sym:
                        c.report(call.span, def_name,
                                 f"{call.callee} must not call _PyRop helper "
                                 f"{bound_rop_sym[meth.name]}")
            if has_xor:
                for call in signed_mix_shifts:
                    c.report(call.span, def_name,
                             "signed arith.Shr used in _PyHash_MixIndex (17/8) "
                             "recurrence; use unsigned arith.ShrU")
            if isinstance(b.term, CallTerm) and b.term.callee in cvalue_ops and b.term.args:
                meth = b.term.args[0]
                if isinstance(meth, Name) and meth.name in bound_rop_sym:
                    c.report(b.term.span, def_name,
                             f"{b.term.callee} must not call _PyRop helper "
                             f"{bound_rop_sym[meth.name]}")


def check_macro_recursion(c: Checker) -> None:
    state: dict[str, int] = {}

    def visit(name: str, path: list[str]) -> None:
        state[name] = 1
        for callee in sorted(c.callees.get(name, ())):
            if state.get(callee) == 1:
                cycle = path[path.index(callee):] + [callee] if callee in path else [
                    name, callee]
                c.report(c.macros[name].span, name, "macro expansion recurses: "
                         + " -> ".join(cycle))
            elif callee not in state:
                visit(callee, path + [callee])
        state[name] = 2

    for name in sorted(c.macros):
        if name not in state:
            visit(name, [name])


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("files", nargs="*", type=Path)
    args = parser.parse_args(argv)
    files = args.files or source_files()
    program = load(files)
    for d in program.diagnostics:
        print(d, file=sys.stderr)
    if not program.diagnostics:
        print(f"{len(program.families)} families, {len(program.arms)} arms, "
              f"{len(program.macros)} macros, {len(program.externs)} rows")
        print("pending: " + ", ".join(program.pending))
    return 1 if program.diagnostics else 0


if __name__ == "__main__":
    sys.exit(main())
