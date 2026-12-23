"""The data model of register instruction definitions.

Frozen dataclasses: a parsed `.rop` file is a tuple of declarations; an arm
or a macro holds a graph of blocks with parameters, straight-line
statements and one terminator each.  Names are single assignment within a
graph, so a value's name identifies it.  Source spans do not take part in
equality.  The model has no stack notion: operands have names and types.
"""

import enum
from dataclasses import dataclass, field, replace
from pathlib import PurePath
from typing import Callable, Container, Iterable, Iterator, Mapping, Union

from rop_catalog import (AccessMode, BuiltinType, DeallocKind, DebtKind, Derive, Effect, ExcRole,
                         FieldKind, Keeps, LayoutRole, LINEAR_HANDLES, LINEAR_SCHEMA_CTORS,
                         Mutability,
                         FrameRole, Handle, MonitoringEvent, PcRole, Region, RowKind, Scalar, Schema, Select,
                         SchemaCtor, Slot, TestKind, Wrap)


@dataclass(frozen=True, slots=True)
class SrcSpan:
    filename: str
    line: int
    column: int
    end_line: int
    end_column: int

    def __str__(self) -> str:
        return f"{PurePath(self.filename).name}:{self.line}"


NOWHERE = SrcSpan("<builtin>", 0, 0, 0, 0)


def _span() -> SrcSpan:
    return field(default=NOWHERE, compare=False, repr=False)


@dataclass(frozen=True, slots=True)
class Diagnostic:
    """One finding: where, in which definition, and what.  The message names
    the offending use and, where it helps, the location of the other party
    (`call box_i64 at add.rop:31 has no edge for err`)."""
    span: SrcSpan
    definition: str
    message: str

    def __str__(self) -> str:
        where = f"{self.span.filename}:{self.span.line}:{self.span.column}"
        return f"{where}: {self.definition}: {self.message}"


class RopError(Exception):
    """The one exception type of the frontend: a diagnostic with a span."""

    def __init__(self, diagnostic: Diagnostic) -> None:
        super().__init__(str(diagnostic))
        self.diagnostic = diagnostic


# Types

@dataclass(frozen=True, slots=True)
class ScalarType:
    scalar: Scalar


@dataclass(frozen=True, slots=True)
class HandleType:
    handle: Handle


@dataclass(frozen=True, slots=True)
class WrapType:
    wrap: Wrap
    arg: "Type"


@dataclass(frozen=True, slots=True)
class PairType:
    first: "Type"
    second: "Type"


@dataclass(frozen=True, slots=True)
class SchemaVar:
    """A schema parameter of a generic row or macro (`tick<K>`)."""
    name: str


SchemaRef = Union[Schema, SchemaVar]


@dataclass(frozen=True, slots=True)
class SchemaType:
    ctor: SchemaCtor
    schema: SchemaRef


@dataclass(frozen=True, slots=True)
class EnumType:
    name: str


@dataclass(frozen=True, slots=True)
class LayoutType:
    """`Obj<L>`: a borrowed pointer to a struct of the declared layout L,
    which proves L and its ancestors (rop_layouts.proves)"""
    layout: str


Type = Union[ScalarType, HandleType, WrapType, PairType, SchemaType, EnumType, LayoutType]


def is_linear(t: Type) -> bool:
    """Whether a value of type t carries an obligation: a linear handle or
    ticket, or a Maybe, Span or Pair of one.  An InOut is a home, not an
    owner: `move` takes the owner out of it."""
    if isinstance(t, HandleType):
        return t.handle in LINEAR_HANDLES
    if isinstance(t, WrapType):
        return t.wrap != Wrap.InOut and is_linear(t.arg)
    if isinstance(t, PairType):
        return is_linear(t.first) or is_linear(t.second)
    return isinstance(t, SchemaType) and t.ctor in LINEAR_SCHEMA_CTORS


# Operands

@dataclass(frozen=True, slots=True)
class Name:
    """A value, operand, environment name, enum member, point or arm,
    possibly qualified (`Add.Done`, `Numeric.NB_ADD`)."""
    name: str
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class Nat:
    value: int
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class BoolLit:
    value: bool
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class SpanLit:
    """An ordered list of operands: a `Span<T>`."""
    items: tuple["Operand", ...]
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class Null:
    """`null`: the vacancy, which only a publish binding may write."""
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class FieldRef:
    """`L.f` or `L.f[%i]`: a field of the declared layout L, the operand of
    obj.LoadField and obj.StoreField"""
    layout: str
    field: str
    index: "Operand | None" = None
    span: SrcSpan = _span()

    @property
    def path(self) -> str:
        return f"{self.layout}.{self.field}"


# An operand of an operation, a condition, a target or an exit: an atom.  A
# body is flat: every operation is a statement of its own (Let), and its
# result is a named value (pyjit/design/jit.md 3.10).
Operand = Union[Name, Nat, BoolLit, SpanLit, Null, FieldRef]


@dataclass(frozen=True, slots=True)
class Call:
    """One operation: a row, macro or language primitive, and its operands.
    It is the value of a Let and never an operand."""
    callee: str
    args: tuple[Operand, ...]
    span: SrcSpan = _span()


# Declarations' parts

@dataclass(frozen=True, slots=True)
class Param:
    name: str
    type: Type
    span: SrcSpan = _span()


class Build(enum.Enum):
    """The build a body or row is for: a macro with a `gil` body has a
    `free_threaded` body too, and a row declared `build(free_threaded)`
    exists only in that build (jit.md §3.7)"""
    gil = "gil"
    free_threaded = "free_threaded"


def free_threaded_entry(name: str) -> str:
    """The macro table's entry for the free-threaded body of macro name"""
    return f"{name}.{Build.free_threaded.value}"


class Freq(enum.Enum):
    """How often a successor is taken: `likely` falls through, `cold` runs
    out of line (rop_cgen.cold_blocks), normal is unwritten."""
    likely = "likely"
    normal = "normal"
    cold = "cold"


@dataclass(frozen=True, slots=True)
class CaseDecl:
    """A named outcome of a row or macro, its payload, and the frequency
    an edge of it has unless the edge says otherwise."""
    name: str
    params: tuple[Param, ...]
    span: SrcSpan = _span()
    freq: Freq = Freq.normal


# The case of an allocation failure (jit.md §2.4): an allocation-only row or
# macro has it in its effective declaration (rop_check.effective_result), and
# every use of it an edge to a generated failure block (rop_check.desugar)
ALLOC_FAILED = "alloc_failed"


@dataclass(frozen=True, slots=True)
class Returns:
    """A single total result: `-> T`."""
    type: Type
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class Cases:
    cases: tuple[CaseDecl, ...]
    span: SrcSpan = _span()


Result = Union[Returns, Cases]

# The case name of a `-> T` macro's one outcome: `exit result(v)`
RESULT_CASE = "result"


@dataclass(frozen=True, slots=True)
class EffectDecl:
    """An effect; `fields` are the alias classes of `reads(...)` and
    `writes(...)`, each `L.f` or `L.*`, and none means every field.  A
    release may drain the finalizer queue, which runs Python
    (pyjit/design/jit.md 2.5), unless it is `releases(nodrain)`: a release
    whose evidence states that it drains nothing (it closes values whose
    finalizers wait in the queue for a later drain point, or that no
    finalizer can reach)."""
    effect: Effect
    on: tuple[str, ...] = ()
    span: SrcSpan = _span()
    fields: tuple[str, ...] = ()
    nodrain: bool = False
    # `allocates(absorbed)`: the C body creates objects and absorbs the failure
    # of the allocation itself (it clears the MemoryError and goes on), so
    # the row has no failure case
    absorbed: bool = False


@dataclass(frozen=True, slots=True)
class Access:
    """`read(entry.kind)`: a feedback field, `counter`, `entry`, `handler`
    or `entry.<schema field>`."""
    mode: AccessMode
    field: str
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class FactUse:
    """`fact(subjects)`, or `fact(subjects, T)` for a typed fact: the name a
    `fact` declaration gives (lib/facts.rop)"""
    fact: str
    subjects: tuple[str, ...]
    type_arg: BuiltinType | None = None
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class EdgeFact:
    """A fact established on one exit or case: `next.obj.IsExact(dst, int)`."""
    edge: str
    fact: FactUse
    span: SrcSpan = _span()


ADAPTS_COUNTER = "counter"


@dataclass(frozen=True, slots=True)
class Contract:
    effects: tuple[EffectDecl, ...] = ()
    feedback: tuple[Access, ...] = ()
    exits: tuple[str, ...] = ()
    requires: tuple[FactUse, ...] = ()
    ensures: tuple[EdgeFact, ...] = ()
    # Parameter modes of a row or macro: a linear parameter is taken by the
    # callee unless `borrows` lists it; a source parameter is read and left
    # intact unless `spends` lists it, and then it is spent on every case.
    borrows: tuple[str, ...] = ()
    spends: tuple[str, ...] = ()
    span: SrcSpan = _span()
    # The `init` fields (`L.f`) that an extern sets on the unescaped allocation
    # it is passed (jit.md §3.9, Layouts): they count as initialised
    inits: tuple[str, ...] = ()
    # The adaptation role (jit.md §6.3): on an adaptation macro, the case it
    # leaves by when it changes nothing (`adapts(quiet: run)`); on an extern
    # whose feedback is the word's counter alone, ADAPTS_COUNTER
    # (`adapts(counter)`): it schedules adaptation and adapts nothing
    adapts: str | None = None

    @property
    def effect_set(self) -> frozenset[Effect]:
        return frozenset(e.effect for e in self.effects)

    @property
    def drains(self) -> bool:
        """Whether a release that the contract declares may drain the
        finalizer queue: `releases` without `(nodrain)`"""
        return any(e.effect is Effect.releases and not e.nodrain for e in self.effects)


# Graph

@dataclass(frozen=True, slots=True)
class Guard:
    """`cf.Check %t`: the named form of `cf.Branch %t -> ^next, miss`, whose
    `^next` is the rest of the block (check_edges)."""
    cond: Operand
    span: SrcSpan = _span()
    # `//` comment lines before the node, without their indentation; an empty
    # string is a blank line.  Comments do not take part in equality.
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)


@dataclass(frozen=True, slots=True)
class Let:
    """`%name = op operands : T`: one operation and its result; the name `_`
    discards a Unit or scalar (`op operands : T`, or an op with no result)."""
    name: str
    type: Type
    value: Call
    span: SrcSpan = _span()
    # `//` comment lines before the node, without their indentation; an empty
    # string is a blank line.  Comments do not take part in equality.
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)


DISCARD = "_"


@dataclass(frozen=True, slots=True)
class Binding:
    """`dst = value` in a publish: a destination operand and its owner, or
    `null`.  A vector binding `d[] = s[]` (or `d[] = dup(s[])`) gives
    element i of the span operand d the owner taken from (or a second owner
    of) element i of the span operand s; `dup` is the second form.  An owners
    binding `d[] = v` (owners) gives element i of d item i of v, a let or
    case value of type Span<O> with count(d) items; old(d) then retires the
    owners it displaces."""
    target: str
    value: Operand
    span: SrcSpan = _span()
    vector: bool = False
    owners: bool = False
    dup: bool = False


@dataclass(frozen=True, slots=True)
class Debt:
    kind: DebtKind
    subject: str
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class Publish:
    """Parallel publication, then retirement of `debts` in order, at the
    checkpoint `point`."""
    bindings: tuple[Binding, ...]
    debts: tuple[Debt, ...]
    point: str
    span: SrcSpan = _span()
    # `//` comment lines before the node, without their indentation; an empty
    # string is a blank line.  Comments do not take part in equality.
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)


@dataclass(frozen=True, slots=True)
class Each:
    """`cf.Each %k = lo to hi { body }`: the body runs once for each k from
    lo up to hi, which is read before the loop (jit.md §3.4).  The body is
    straight-line: lets and nested loops, no exits; its names, and k, are
    local to it."""
    index: str
    lo: Operand
    hi: Operand
    body: tuple["Stmt", ...]
    span: SrcSpan = _span()
    # `//` comment lines before the node, without their indentation; an empty
    # string is a blank line.  Comments do not take part in equality.
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)


Stmt = Union[Guard, Let, Publish, Each]


def flat_stmts(stmts: "Iterable[Stmt]") -> "Iterator[Stmt]":
    """Each statement, and after a cf.Each the statements of its body"""
    for s in stmts:
        yield s
        if isinstance(s, Each):
            yield from flat_stmts(s.body)


@dataclass(frozen=True, slots=True)
class Target:
    """A block and the arguments bound to its parameters."""
    label: str
    args: tuple[Operand, ...]
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class Goto:
    target: Target
    span: SrcSpan = _span()
    # `//` comment lines before the node, without their indentation; an empty
    # string is a blank line.  Comments do not take part in equality.
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)


class Resume(enum.Enum):
    """Where a JIT resumes the word when an edge is not followed (§3.5 of
    the JIT design): before the word, or after what it did."""
    restartable = "restartable"   # no action, no outstanding owner, no home changed
    post_action = "post-action"


@dataclass(frozen=True, slots=True)
class EdgeLabel:
    """The verifier's label of an edge (rop_verify.label_edge): its resume
    class, and for a post-action cold edge the declared point (a publish's
    or a raise's) that every path from it reaches with no further action."""
    resume: Resume
    point: str | None = None

    def text(self) -> str:
        return self.resume.value + (f" at {self.point}" if self.point else "")


@dataclass(frozen=True, slots=True)
class Edge:
    """A successor of a terminator: `[freq] case ^Target(args)` or `[freq]
    case miss`; a `cf.Branch` edge has case `true` or `false`.  A case's
    payload is prepended to args.  `freq` None is unwritten until
    rop_check resolves it to the case's default (normal for cf.Branch);
    `label` is the verifier's.  A miss edge is cold."""
    case: str
    target: Target | None           # None: miss, a restart in the generic arm
    span: SrcSpan = _span()
    freq: Freq | None = None
    label: EdgeLabel | None = field(default=None, compare=False)

    @property
    def miss(self) -> bool:
        return self.target is None


BRANCH_TRUE, BRANCH_FALSE = "true", "false"
MISS = "miss"


@dataclass(frozen=True, slots=True)
class Branch:
    cond: Operand
    if_true: Edge
    if_false: Edge
    span: SrcSpan = _span()
    # `//` comment lines before the node, without their indentation; an empty
    # string is a blank line.  Comments do not take part in equality.
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)


@dataclass(frozen=True, slots=True)
class CallTerm:
    """A status call of a row or macro with one edge per declared case."""
    callee: str
    args: tuple[Operand, ...]
    edges: tuple[Edge, ...]
    span: SrcSpan = _span()
    # `//` comment lines before the node, without their indentation; an empty
    # string is a blank line.  Comments do not take part in equality.
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)


@dataclass(frozen=True, slots=True)
class Exit:
    """An arm exit constructor, or a macro's case.  `resume` names the
    continuation point of an `enter`: where and with what the caller goes on
    when the child returns."""
    kind: str
    args: tuple[Operand, ...]
    span: SrcSpan = _span()
    resume: str | None = None
    # The family's completion arm that runs when a generator child returns
    # (`exit enter(c) resume P complete A`)
    complete: str | None = None
    # `//` comment lines before the node, without their indentation; an empty
    # string is a blank line.  Comments do not take part in equality.
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)


# The case of a cf.Match edge that no listed member takes
MATCH_OTHER = "other"


@dataclass(frozen=True, slots=True)
class Match:
    """`cf.Match %e -> M1 ^A, M2 ^B, ..., other ^C`: the edge of the enum
    member that e holds, each edge's case a member (bare or qualified), or
    `other` for the members not listed.  rop_check.desugar_matches lowers it
    to a chain of `arith.Eq` and `cf.Branch` before anything else reads the
    graph, and rop_expand.flatten folds that chain when e is a constant."""
    subject: Operand
    edges: tuple[Edge, ...]
    span: SrcSpan = _span()
    # `//` comment lines before the node, without their indentation; an empty
    # string is a blank line.  Comments do not take part in equality.
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)


Term = Union[Goto, Branch, CallTerm, Exit, Match]


def term_edges(t: Term) -> tuple[Edge, ...]:
    """The successors of a speculation: a cf.Branch's or a case
    terminator's edges; none for any other terminator"""
    if isinstance(t, Branch):
        return (t.if_true, t.if_false)
    if isinstance(t, (CallTerm, Match)):
        return t.edges
    return ()


def successors(t: Term) -> list[str]:
    """The labels a terminator may go to: its goto's, or its edges' that
    are not a miss"""
    if isinstance(t, Goto):
        return [t.target.label]
    return [e.target.label for e in term_edges(t) if e.target is not None]


def reachable(starts: Iterable[str], next_of: Callable[[str], Iterable[str]],
              stop: Container[str] = frozenset()) -> set[str]:
    """The labels reached from starts by next_of, not going on past a label
    in stop"""
    seen: set[str] = set()
    todo = list(starts)
    while todo:
        label = todo.pop()
        if label in seen:
            continue
        seen.add(label)
        if label not in stop:
            todo.extend(next_of(label))
    return seen


def with_edges(t: Term, edges: tuple[Edge, ...]) -> Term:
    """t with its edges (term_edges) replaced, in order"""
    if isinstance(t, Branch):
        return replace(t, if_true=edges[0], if_false=edges[1])
    if isinstance(t, (CallTerm, Match)):
        return replace(t, edges=edges)
    assert not edges
    return t


def retarget(t: Term, f: Callable[[Target], Target]) -> Term:
    """t with f applied to the target of each of its edges (term_edges)
    that is not a miss"""
    return with_edges(t, tuple(e if e.target is None else replace(e, target=f(e.target))
                               for e in term_edges(t)))


def check_edges(g: Guard, cont: Target) -> tuple[Edge, Edge]:
    """The edges of `cf.Check`: those of `cf.Branch %t -> ^cont, miss`,
    where cont is the rest of the block"""
    return (Edge(BRANCH_TRUE, cont, g.span, Freq.normal),
            Edge(BRANCH_FALSE, None, g.span, Freq.cold))


# The operations whose operands from this position on name a field of the
# feedback entry or a builtin type, not values: a renaming leaves them
FB_LOAD, TYPE_OBJECT = "fb.Load", "obj.TypeObject"
NAME_OPERANDS = {FB_LOAD: 1, TYPE_OBJECT: 0}


def rename_operand(e: Operand, names: Mapping[str, Operand]) -> Operand:
    """e with each value name in `names` replaced by its operand"""
    if isinstance(e, Name):
        return names.get(e.name, e)
    if isinstance(e, SpanLit):
        return replace(e, items=tuple(rename_operand(a, names) for a in e.items))
    if isinstance(e, FieldRef) and e.index is not None:
        return replace(e, index=rename_operand(e.index, names))
    return e


def rename_call(c: Call, names: Mapping[str, Operand]) -> Call:
    keep = NAME_OPERANDS.get(c.callee, len(c.args))
    return replace(c, args=tuple(rename_operand(a, names) for a in c.args[:keep])
                   + c.args[keep:])


def rename_target(t: Target, names: Mapping[str, Operand]) -> Target:
    return replace(t, args=tuple(rename_operand(a, names) for a in t.args))


def rename_stmt(st: "Stmt", names: Mapping[str, Operand],
                define: Callable[[str], str] = lambda n: n) -> "Stmt":
    """st with its uses renamed by `names` and the names it defines (a let's,
    a loop's index and its body's lets) by `define`"""
    if isinstance(st, Guard):
        return replace(st, cond=rename_operand(st.cond, names))
    if isinstance(st, Let):
        return replace(st, name=st.name if st.name == DISCARD else define(st.name),
                       value=rename_call(st.value, names))
    if isinstance(st, Each):
        return replace(st, index=define(st.index), lo=rename_operand(st.lo, names),
                       hi=rename_operand(st.hi, names),
                       body=tuple(rename_stmt(b, names, define) for b in st.body))
    return replace(st, bindings=tuple(replace(b, value=rename_operand(b.value, names))
                                      for b in st.bindings))


def rename_term(t: "Term", names: Mapping[str, Operand]) -> "Term":
    """t with its operands and its targets' arguments renamed by `names`"""
    if isinstance(t, Goto):
        return replace(t, target=rename_target(t.target, names))
    if isinstance(t, Branch):
        return retarget(replace(t, cond=rename_operand(t.cond, names)),
                        lambda x: rename_target(x, names))
    if isinstance(t, CallTerm):
        return retarget(replace(t, args=tuple(rename_operand(a, names) for a in t.args)),
                        lambda x: rename_target(x, names))
    if isinstance(t, Match):
        return retarget(replace(t, subject=rename_operand(t.subject, names)),
                        lambda x: rename_target(x, names))
    return replace(t, args=tuple(rename_operand(a, names) for a in t.args))


@dataclass(frozen=True, slots=True)
class Block:
    label: str
    params: tuple[Param, ...]
    stmts: tuple[Stmt, ...]
    term: Term
    span: SrcSpan = _span()
    # `Label(...) outline:`: the block and every block that it reaches run
    # in one function of their own, which the arm tail-calls at the block
    # (rop_cgen.ArmLowerer.outline_cold): the arm's copies keep only the
    # code before it.  Identical regions of several arms share the function.
    outline: bool = False
    # `//` comment lines before the node, without their indentation; an empty
    # string is a blank line.  Comments do not take part in equality.
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)
    # The generated failure block of an allocation (rop_check.desugar): it
    # raises at a point that rop_verify derives, or leaves a macro by its
    # alloc_failed case
    implicit: bool = False


@dataclass(frozen=True, slots=True)
class Graph:
    """The first block is `entry()`."""
    blocks: tuple[Block, ...]
    span: SrcSpan = _span()


ENTRY = "entry"


# Declarations

@dataclass(frozen=True, slots=True)
class EnumDecl:
    name: str
    members: tuple[str, ...]
    span: SrcSpan = _span()
    # `//` comment lines before the node, without their indentation; an empty
    # string is a blank line.  Comments do not take part in equality.
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)


@dataclass(frozen=True, slots=True)
class Family:
    """A register instruction family: its operands and the exits its arms
    may take.  Its encoding is derived from the operand types (Encoding)."""
    name: str
    params: tuple[Param, ...]
    exits: tuple[str, ...]
    # The events of the family's observer arm
    events: tuple[MonitoringEvent, ...] = ()
    span: SrcSpan = _span()
    # The arm a miss restarts in (`generic(Arm)`), by its short name
    generic: str | None = None
    # The home operands and group projections that may hold nothing when the
    # word starts (`vacant(...)`); a Maybe<Src> operand is one by its type
    vacant: tuple[str, ...] = ()
    # `hot`: the family's arms run on the interpreter's common paths, so the
    # evaluator's functions place them first (Python/ceval_tail.h)
    hot: bool = False
    # `//` comment lines before the node, without their indentation; an empty
    # string is a blank line.  Comments do not take part in equality.
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)


@dataclass(frozen=True, slots=True)
class Placement:
    """Where one operand lives: its field kind, the bits it needs and the
    fields it takes (none for a vector, which follows in the payload).
    Consecutive small immediates share one field: `shift` is where an
    immediate starts in it, and `shared` says that a reader must mask."""
    operand: str
    kind: FieldKind
    bits: int
    slots: tuple[Slot, ...]
    shift: int = 0          # low bit of an immediate in its (first) field
    shared: bool = False    # an immediate that shares its field with another


@dataclass(frozen=True, slots=True)
class Encoding:
    """A family's derived encoding: placements in operand order, the
    number of operand words after the head (vectors aside), and the head
    fields that a family with spans fills with their first elements."""
    family: str
    placements: tuple[Placement, ...]
    words: int
    elements: tuple[Slot, ...] = ()


@dataclass(frozen=True, slots=True)
class Point:
    """A checkpoint: frame, pc and exception roles, and the family operands
    kept, spent and defined there."""
    name: str
    frame: FrameRole
    pc: PcRole
    exc: ExcRole
    keep: tuple[str, ...]
    spent: tuple[str, ...]
    defs: tuple[str, ...]
    span: SrcSpan = _span()
    # `//` comment lines before the node, without their indentation; an empty
    # string is a blank line.  Comments do not take part in equality.
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)
    # The raise point of an allocation failure, derived from the ownership
    # state at the allocation (rop_verify.derive_alloc_points)
    implicit: bool = False

    @property
    def family(self) -> str:
        return self.name.split(".")[0]


# The operand that every family with home operands has implicitly: the
# slot classes of those homes, read from the word's flags (`over(locals:
# ...)`, rop_check.locals_operands)
LOCALS = "locals"


@dataclass(frozen=True, slots=True)
class Over:
    """`over(op: M1, M2[; rest])`: the arm is stated once and stands for one
    arm per listed member of the family's enum operand `operand`, in which
    the operand is that member, a constant.  `rest` keeps one more arm, under
    the declared name, for the members not listed, where the operand is read
    from the word."""
    operand: str
    members: tuple[str, ...]
    rest: bool = False
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class OperandTest:
    """A declared type of an arm operand (TestKind): `Src<T>` names the
    builtin type, `Enum<E>{M, ...}` the enum and its members"""
    kind: TestKind
    builtin: BuiltinType | None = None
    enum: str | None = None
    members: tuple[str, ...] = ()


# The name of the call's self slot in an arm that refines `args`: element -1,
# which the word has when its self slot is there (frame.SelfPresent)
SELF_ELEMENT = "self"


@dataclass(frozen=True, slots=True)
class Element:
    """One element of a refined list (`args: [obj: Src]`): a source home,
    used like a family operand, with its declared type if any"""
    name: str
    test: OperandTest | None = None
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class Refinement:
    """One operand of an arm's signature (`arm F.A(op: ...)`): the family
    operand it refines, either to exactly the listed elements (an Args or
    span operand) or to a declared type"""
    operand: str
    test: OperandTest | None = None
    elements: tuple[Element, ...] | None = None
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class LoggedInlines:
    """The cases of a classifier row whose callee the log compiler inlines
    for a generic call word, each with the arm whose template it expands"""
    classifier: str
    cases: tuple[tuple[str, str], ...]
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class Arm:
    name: str
    region: Region
    contract: Contract
    graph: Graph
    span: SrcSpan = _span()
    # The static evidence that selects the arm (`select(...)`), for a family
    # whose arms never miss
    select: tuple[Select, ...] = ()
    # The classifier case whose recipe the arm's entry holds (`entry(k)`)
    entry: str | None = None
    # The family's observer arm, which the observing evaluator runs for
    # every word of the family
    observes: bool = False
    # A completion arm (`completion(P)`): no word of its own; it runs in the
    # consumer's frame, from P's homes, when a generator child returns
    completion: str | None = None
    # A trailing arm (`trailing`): its word belongs to the instruction before
    # it, as a CACHE belongs to its head upstream (the jumps that the
    # assembler adds after a relaxed head).  It is not observed, fires no
    # event and leaves the instruction pointer at that instruction.
    trailing: bool = False
    # An observer that gates its family (`observes gates`): the observing
    # evaluator runs it for every word of the family, where an observer that
    # does not gate runs only at a location that a tool observes
    # (_PyIR_OBSERVE_EVENTS).  Resume's observer gates: it keeps the frame in
    # the evaluator that its code asks for.
    gates: bool = False
    # The member set the arm states (`over(...)`), as parsed.  The checker
    # replaces the arm by its member arms, each with no set and with
    # `member` naming its member, and the rest arm, with neither.
    over: Over | None = None
    member: str | None = None
    # The arm's role in a delegation chain (`chain(resume)`, `chain(send)`),
    # which one transfer moves (pyjit G4): a chain entry runs a `send` arm's
    # entry for each level, and a frame whose resume head follows a
    # `resume` arm resumes at that loop's Send; a suspension goes on up
    # through every consumer whose resume word is a `resume` arm
    chain: str | None = None
    # The slot-class members the arm states (`over(locals: ...)`), as
    # parsed: a member may be qualified by a member of `over`.  The checker
    # adds one arm per member, with `locals` holding its letters, one per
    # locals operand (rop_check.locals_operands): T, a temporary; L, a local.
    locals_over: Over | None = None
    locals: str | None = None
    # The arm's signature: the family operands it refines (`arm
    # F.A(args: [obj: Src], container: Src<list>)`); the others keep the
    # family's types
    signature: tuple[Refinement, ...] = ()
    # A call arm whose callee the trace compiler inlines (`inlines`): its
    # template pushes the callee's frame and enters it, and the callee's
    # words follow in the trace.  The recorder records through such a call;
    # the template generator holds the arm to a traceable template that
    # enters (rop_templates.build_all)
    inlines: bool = False
    # A generic call arm that inlines the callee that the log entered
    # (`inlines(call.Classifier: case -> py.Arm, ...)`)
    logged: "LoggedInlines | None" = None
    # An arm that enters a Python frame in place (`in_place`): it runs that
    # frame in this evaluator, not through a PEP 523 hook.  Under a hook no
    # specializer installs it, and installing the hook rewrites every word
    # that runs it to its family's generic arm (Python/ir.c,
    # _PyIR_DespecializeInPlace)
    in_place: bool = False
    # A polymorphic dispatch arm (`poly`): reads the site's _PyFbPoly table
    # that its nomination built, so _PyRop_Install does not append the poly
    # arm itself as an observation row in _PyFbPoly.
    poly: bool = False
    # `//` comment lines before the node, without their indentation; an empty
    # string is a blank line.  Comments do not take part in equality.
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)

    @property
    def family(self) -> str:
        return self.name.split(".")[0]


@dataclass(frozen=True, slots=True)
class Macro:
    """A typed macro: expanded in every consumer, no dispatch of its own.
    `graph` None is a pending macro, declared ahead of its body."""
    name: str
    schema_params: tuple[str, ...]
    params: tuple[Param, ...]
    result: Result
    contract: Contract
    graph: Graph | None
    span: SrcSpan = _span()
    # `//` comment lines before the node, without their indentation; an empty
    # string is a blank line.  Comments do not take part in equality.
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)
    # A `-> Bool` macro declared `test(...)`: the facts its true result
    # establishes, whose definitions its body must compute (rop_layouts)
    test: tuple["FactUse", ...] = ()
    # `test(...) decides`: its body computes those definitions and nothing
    # more (rop_verify checks it)
    test_decides: bool = False
    # `c SYMBOL`: runtime C calls the macro too, as the C function SYMBOL
    # that the generator emits (pycore_rop_macros.h); arms still expand it
    c_symbol: str | None = None
    # `locked(p) else CASE`: the body runs in object p's critical section
    # (free-threaded); a use whose lock is not taken leaves through CASE
    locked: "Locked | None" = None
    # `gil { ... } free_threaded { ... }`: as parsed, `graph` is the GIL body
    # and this the free-threaded one.  The checker's macro table holds each
    # body as its own entry (free_threaded_entry), which sets `build`.
    free_threaded: Graph | None = None
    build: Build | None = None


@dataclass(frozen=True, slots=True)
class Locked:
    """`locked(p) else CASE` of a macro with cases (jit.md §3.7)"""
    param: str
    busy: str
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class EvidenceItem:
    key: str
    text: str
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class CBinding:
    """The C entry point of a row and its return convention."""
    symbol: str
    convention: str
    evidence: tuple[EvidenceItem, ...]
    span: SrcSpan = _span()
    # The arms always inline the body
    inline: bool = False
    # A constant's value in every build (`const ... c SYM = N`), which a
    # static assert checks against the C expression
    value: int | None = None


@dataclass(frozen=True, slots=True)
class Extern:
    """A component row: the one declaration of its logical signature.
    `test` lists the facts a `-> Bool` row establishes when true: each is
    necessary for true.  `test(...) decides` states that they are also
    sufficient (the row is true exactly when every one holds), and only
    such a row folds to true on all its facts.  `sufficient(...)` lists facts
    that make it true together, where the necessary ones do not
    (val.FloatOperands: an inline float and an inline number); `decides`
    after the last set states that the sets decide it: it is true exactly
    when one of them holds.  `c` None is a pending row whose
    C body F2 supplies."""
    kind: RowKind
    name: str
    schema_params: tuple[str, ...]
    params: tuple[Param, ...]
    result: Result
    contract: Contract
    test: tuple[FactUse, ...]
    c: CBinding | None
    span: SrcSpan = _span()
    # `pure extern`: foldable on constants (jit.md 3.7)
    pure: bool = False
    # `test(...) decides`: its facts are sufficient as well as necessary
    test_decides: bool = False
    # `commutative`: a pure row of two operands of one type whose result does
    # not depend on their order, so a rule's pattern matches either order
    commutative: bool = False
    # `restartable`: writes internal backing storage only (leaving observable
    # state unchanged with no exception on failure), so the enclosing word
    # stays restartable across it (rop_verify.py, trace/build.h)
    restartable: bool = False
    # Each `sufficient(...)`: facts that together make the row true
    sufficient: tuple[tuple[FactUse, ...], ...] = ()
    # `decides` after the last set: the row is true exactly when one set holds
    sufficient_decides: bool = False
    # `//` comment lines before the node, without their indentation; an empty
    # string is a blank line.  Comments do not take part in equality.
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)
    # `build(free_threaded)`: the row exists only in that build, and only a
    # free-threaded body uses it
    build: Build | None = None
    # `virtual(case)`: the case it takes when its frame operand is a trace's
    # virtual frame, which no observer has seen (Python/trace_vframe.c)
    virtual_case: str | None = None
    # `call_homes(MODE)`: how an Args-taking extern treats caller operand homes
    # (borrow, transfer, push_init, transfer_init, borrow_retire_error)
    call_homes: str | None = None


def makes_call(x: Extern) -> bool:
    """Whether a use of extern x may call out of line: every extern does
    except a `pure extern` with no effects, a foldable expression of its
    operands that the arms inline (jit.md 3.7)"""
    return not (x.pure and not x.contract.effect_set)


# Layouts (jit.md §3.1)

@dataclass(frozen=True, slots=True)
class WordKind:
    """A value word: `V` holds an owner, `B` a borrow; `Maybe<V>` and
    `Maybe<B>` may also hold nothing (NULL)"""
    owned: bool
    optional: bool = False


@dataclass(frozen=True, slots=True)
class LayoutRef:
    name: str


@dataclass(frozen=True, slots=True)
class ArrayKind:
    """`Array<K>`: consecutive elements, only behind `Ptr` or `Inline`"""
    element: "ScalarType | WordKind"


@dataclass(frozen=True, slots=True)
class PtrKind:
    """`Ptr<L>`, `Own<Ptr<L>>` (the struct owns the pointee) or
    `Ptr<Array<K>>`"""
    to: LayoutRef | ArrayKind
    own: bool = False


@dataclass(frozen=True, slots=True)
class InlineKind:
    """`Inline<Array<K>>` (a variable-length tail) or `Inline<L>` (a struct
    held by value)"""
    of: LayoutRef | ArrayKind


@dataclass(frozen=True, slots=True)
class GuardedKind:
    """`G`: a guarded word (_PyValueGuarded), non-owning metadata that a
    version guard keeps alive; a load is a borrow that dies at reentry"""


# A Head field (HandleType Head) holds an instruction head of this image
FieldType = Union[ScalarType, WordKind, PtrKind, InlineKind, HandleType, GuardedKind]


@dataclass(frozen=True, slots=True)
class LayoutField:
    """`name: Kind mutability [keeps(...)] c member [alias(m, ...)]`"""
    name: str
    kind: FieldType
    mutability: Mutability
    member: str
    aliases: tuple[str, ...] = ()
    keeps: tuple[Keeps, ...] = ()
    span: SrcSpan = _span()
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)
    # `cast(L, "invariant")`: the C member points to the struct of layout L,
    # an ancestor of the field's; the invariant guarantees the narrower one
    cast: str | None = None
    invariant: str = ""
    # `virtual(kind)` or `virtual(via(Layout.field))`: how the field of a
    # virtual frame derives (rop_catalog.Derive)
    derive: Derive | None = None
    derive_via: str | None = None


@dataclass(frozen=True, slots=True)
class Dealloc:
    """`dealloc leaf`, `dealloc owns(f, ...)` or `dealloc custom(SYM)`"""
    kind: DeallocKind
    fields: tuple[str, ...] = ()
    symbol: str | None = None
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class Layout:
    """A declared layout: its parent, C struct, the builtin type whose
    exact fact proves it (`exact(T)`), the feedback schema it describes
    (`entry(S)`, `recipe(S)`), its destructor class, its allocator and its
    fields"""
    name: str
    parent: str | None
    ctype: str
    fields: tuple[LayoutField, ...]
    exact: BuiltinType | None = None
    schema: Schema | None = None
    role: LayoutRole | None = None
    dealloc: Dealloc | None = None
    span: SrcSpan = _span()
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)
    # `alloc(SYM)`: the C allocator of obj.Allocate, `PyValue SYM(Py_ssize_t)`,
    # which returns PyValue_NULL with MemoryError set
    alloc: str | None = None
    # `alloc(SYM sets(f, ...))`: the init fields that the allocator sets
    # from its size argument (the size of a variable-size object)
    alloc_sets: tuple[str, ...] = ()
    # `view(F)`: the fact F of a value of the parent layout proves this one
    # (obj.As), as `exact(T)` does with obj.IsExact
    view: str | None = None
    # `heap(none|containers|shapes|python)`: stratified heap alias class for
    # non-immutable fields of this layout (_PyJitFieldInfo.heap_class)
    heap_class: str | None = None


@dataclass(frozen=True, slots=True)
class Implication:
    """A fact that a declared fact implies: `implies(val.IsObject(v))`, or
    `implies(val.IsObject(v) unless inline(T))`, which does not hold when
    the type argument T may be an inline word (BuiltinType.inline)"""
    fact: FactUse
    unless_inline: str | None = None


@dataclass(frozen=True, slots=True)
class FactDecl:
    """`fact name<T>(params) implies(...) { body }`: one definition of a
    fact as a predicate over fields or a test of the word, a body of pure
    operations that exits with a Bool.  A fact may have several definitions
    (alternatives).  A fact of the execution context, which selection
    evidence states, has no body: `fact thread_frame(%f: Frame);`.  A fact
    with no body that a write may change declares the fields it reads:
    `reads(Object.type, Type.version)`."""
    fact: str
    type_params: tuple[str, ...]
    params: tuple[Param, ...]
    graph: Graph | None
    implies: tuple[Implication, ...] = ()
    span: SrcSpan = _span()
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)
    # `reads(Layout.field, ...)` on a fact with no body: the fields it
    # depends on, whose writes kill it (a fact of a type at its version)
    reads: tuple[str, ...] = ()

    @property
    def name(self) -> str:
        return self.fact


@dataclass(frozen=True, slots=True)
class ModuleDecl:
    """`module NAME;`: the file is a module file, whose declarations are all
    `NAME.*`, and whose `bind`s bind the module's functions (§6 of
    pyjit/design/externs-and-call-backend.md)"""
    name: str
    span: SrcSpan = _span()
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)


class Admission(enum.Enum):
    """What a bound function's parameter admits: every word (`Any`), or an
    object of an exact type (`Exact<T>`)"""
    any = "Any"
    exact = "Exact"


@dataclass(frozen=True, slots=True)
class BindParam:
    name: str
    admission: Admission
    # Exact<T>: the builtin type T
    exact: BuiltinType | None = None
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class Bind:
    """`bind "ml_name"(p: Kind, ...) -> target;`: a call of the module's
    function of that name with these positional arguments and no keywords
    runs target when every argument is admitted.  `bind method "ml_name"`
    binds a method of an exact builtin type: the first parameter is the
    receiver, and the call has a self."""
    function: str
    params: tuple[BindParam, ...]
    target: str
    span: SrcSpan = _span()
    method: bool = False
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)

    @property
    def name(self) -> str:
        return f'bind "{self.function}"'


@dataclass(frozen=True, slots=True)
class PatternVar:
    """`%x` in a rule: a value of the matched instruction or its producers"""
    name: str
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class PatternNum:
    """A constant in a rule: an operand that is that constant, or a result"""
    value: int
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class PatternApp:
    """`op(args)` or `op.case(args)`: in a pattern, the instruction that is
    that op (and took that case) with these operands; in a result, a new
    instruction of the op"""
    op: str
    case: str | None
    args: tuple["PatternTerm", ...]
    span: SrcSpan = _span()


PatternTerm = Union[PatternVar, PatternNum, PatternApp]


@dataclass(frozen=True, slots=True)
class FactCond:
    """`when fact(%x)`: the trace knows the fact of the value"""
    fact: FactUse
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class ConstCond:
    """`when const(%x)` or `when %x OP N` (`==`, `!=`, `>=`, `<=`, `>`, `<`)"""
    var: str
    value: int
    op: str
    span: SrcSpan = _span()

    @property
    def equal(self) -> bool:
        return self.op == "=="


@dataclass(frozen=True, slots=True)
class SameCond:
    """`when %x == %y`: one value (the same word root)"""
    a: str
    b: str
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class RepCond:
    """`when rep(%x) == Rep`: the IR representation of `%x` (`Bool`, `Int`, ...)"""
    var: str
    rep: str
    span: SrcSpan = _span()


@dataclass(frozen=True, slots=True)
class NonNegCond:
    """`when nonneg(%x)`: `%x` is provably a non-negative signed 64-bit integer"""
    var: str
    span: SrcSpan = _span()


Cond = Union[FactCond, ConstCond, SameCond, RepCond, NonNegCond]


@dataclass(frozen=True, slots=True)
class RewriteRule:
    """`rule NAME in PASS PATTERN [when CONDS] => RESULT;` (rop_rules): the
    emitter replaces an instruction that matches the pattern, and whose
    conditions hold, by the result"""
    name: str
    pass_name: str
    pattern: PatternApp
    conds: tuple[Cond, ...]
    result: PatternTerm
    span: SrcSpan = _span()
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)


@dataclass(frozen=True, slots=True)
class EngineRule:
    """`rule NAME in PASS on SELECTOR [operands_only] [witness(NAME)]
    [true|false] c SYMBOL;`: a rule that is a C function (rop_rules) on the
    ops the selector names.  `true` or `false` declares that, on the one Bool
    op the selector names, the rule always answers that constant, so a
    template's branch on the op is settled (rop_templates.settle_source).
    `witness(NAME)` names the checked soundness witness justifying a mandatory
    rule that rewrites a predicate guarding an effectful branch."""
    name: str
    pass_name: str
    selector: str
    operands_only: bool
    symbol: str
    span: SrcSpan = _span()
    constant: bool | None = None
    witness: str | None = None
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)


@dataclass(frozen=True, slots=True)
class MachineRow:
    """`machine OP (classes) -> class reads MODE [reuse] [fuses] [phis]
    [leaves] [calls(CONDITION)];`: how any target's backend treats a
    machine-lowered op (rop_machine).  The classes are those of the
    operands and the result (gpr, fpr, any: a double or not as the value is;
    none), which the checker holds to the op's reps.  `reads`: its lowering
    reads each operand from a register (reg), from a register or its slot in
    place (any), or none (a snapshot reads them).  `reuse`: the result may
    take operand 0's register.  `fuses`: a flag result may fuse into the
    guard that follows.  `phis`: it writes the loop's phis.  `leaves`: it
    leaves the trace.  `calls(C)`: in a build with C it calls C code."""
    op: str
    operands: tuple[str, ...]
    result: str
    reads: str
    reuse: bool
    fuses: bool
    phis: bool
    leaves: bool
    calls: str | None
    span: SrcSpan = _span()
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)

    @property
    def name(self) -> str:
        return f"machine {self.op}"


@dataclass(frozen=True, slots=True)
class LowerRow:
    """`lower TARGET OP family NAME [clobbers(registers)];`: the target's C
    function `lower_NAME` that encodes the op, and the fixed registers it
    writes beyond its result and the target's scratch registers"""
    target: str
    op: str
    family: str
    clobbers: tuple[str, ...]
    span: SrcSpan = _span()
    comments: tuple[str, ...] = field(default=(), compare=False, repr=False)

    @property
    def name(self) -> str:
        return f"lower {self.target} {self.op}"


Decl = Union[EnumDecl, Family, Point, Arm, Macro, Extern, Layout, FactDecl, ModuleDecl, Bind,
             RewriteRule, EngineRule, MachineRow, LowerRow]


@dataclass(frozen=True, slots=True)
class SourceFile:
    filename: str
    decls: tuple[Decl, ...]
    # Comments after the last declaration
    trailer: tuple[str, ...] = field(default=(), compare=False, repr=False)
