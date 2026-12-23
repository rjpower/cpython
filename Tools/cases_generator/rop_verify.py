"""The checker of register instruction definitions.

F0's structural checks (rop_check) show that a definition is well formed;
this module shows that each arm and each macro with a graph is correct by
its own declarations.  It walks the typed blocks of F0's Program in reverse
postorder with an abstract state:

- linear owner tokens (owners, errors, routes, tickets, ...), kept
  apart from value identities and from the state of the operand homes;
- borrowed references and control values, with what invalidates them;
- facts, closed under their implications, with heap kills;
- the first action and the last published point, for restartability and
  the checkpoints;
- the post-action edges taken with no action since, for the point each
  edge's paths reach.

It labels every edge of a cf.Branch or case terminator restartable or
post-action (label_edge), and requires cold on an edge that leads only to
cold exits (check_cold_edges).

Rows and macros are taken at their declarations, pending or not.  The
checker refuses a declaration that the graph does not satisfy; it never
infers, extends or grants an effect, fact, exit or permission.

`verify(program)` returns the diagnostics; `load(paths)` parses, runs the
structural checks and then this checker over the definitions that passed
them, records the point in force at each arm's normal edges
(`Program.exit_points`) and returns the graphs with their edges' labels.
The rules and their fixtures are in R/f1/checker.md.
"""

import argparse
import enum
import sys
from collections.abc import Iterable, Mapping
from dataclasses import dataclass, field, replace
from pathlib import Path

import rop_facts
import rop_machine
import rop_rules
from rop_facts import FactT, GraphFacts, Point as FactPoint, PointFacts, fact_text, implied
from rop_catalog import (AccessMode, BuiltinType, DebtKind, Effect, ExcRole,
                         FrameRole, Handle, INDEXED_RECEIVERS, Mutability, PcRole, Region,
                         SchemaCtor, Wrap)
from rop_check import (COLD_EXITS, CONVENTIONS, CANDIDATE, COUNT, FRAME_ALLOCATE, ROP_DIR,
                       TAKE_RANGE,
                       UNWRAP, source_files, Program, feedback_schemas,
                       is_source, result_cases)
import rop_check
from rop_model import (GuardedKind, InlineKind, RESULT_CASE, Arm, Binding, Block, BoolLit, Branch, Build, Call,
                       EffectDecl,
                       CallTerm, Cases, Contract, Diagnostic, Each, Exit, Operand, Extern,
                       FactUse, Family, Goto, Guard, HandleType, Let, Macro, NOWHERE, Name, Nat,
                       Null, Param, Point, Publish, Returns, SchemaType, SpanLit, SrcSpan,
                       Target, Type, WordKind, WrapType, DISCARD, ENTRY, Edge, EdgeLabel, Freq, Graph,
                       Resume, Stmt, flat_stmts, is_linear, successors, term_edges, with_edges, ALLOC_FAILED, Debt)
import rop_alloc
from rop_bind import BOUND_OPS
from rop_alloc import ALLOC_PENDING
from rop_print import effect_text, exit_label, expr_text, type_text
from rop_model import FieldRef, LayoutType, ScalarType
import rop_layouts
from rop_layouts import (AS, COMPARES, FB_LOAD, INIT_FIELD, INLINE_VALUES, LOAD_FIELD,
                         STORE_FIELD, TYPE_OBJECT)


class Rule(enum.Enum):
    """The rule a diagnostic enforces; its value prefixes the message."""
    ownership = "ownership"       # linear tokens, homes, moves
    publish = "publish"           # parallel publication and its debts
    borrow = "borrow"             # borrowed references
    control = "control"           # frame transfers and completion targets
    points = "points"             # checkpoint state at raise and publish
    restart = "restart"           # guard before action, miss
    again = "again"               # tickets
    facts = "facts"               # requires and ensures
    join = "join"                 # owner states at joins
    effects = "effects"           # effect coverage
    feedback = "feedback"         # feedback coverage
    family = "family"             # family conformance
    entry = "entry"               # the entry kind a candidate's arm reads
    speculation = "speculation"   # edges that lead only to cold exits are cold
    each = "each"                 # bounded loops: the bound, reentry, balance
    allocation = "allocation"     # init fields of unescaped allocations


# The effect lattice: what a declared effect covers, the
# effects at whose sites heap facts die, and the reentry effects, after
# which a home may hold another value (Python code can write the frame's
# locals).  A deallocation runs no Python: finalizers and weakref callbacks
# wait in the thread's finalizer queue (pyjit/design/jit.md 2.5).  But a
# release may drain the queue where it reaches zero (own.Close,
# frame.Publish's retired owners, the rows that close with
# _PyValue_XCloseDraining()), and a drain runs Python: what follows such
# a release sees a reentry, by the same kills (kill(drains=True)).  Only a
# `releases(nodrain)` row, whose evidence states that it drains nothing,
# is not one: interior borrows and computed control values cross it, and
# heap facts survive it, since a deallocator writes only unreachable
# objects and weak references, whose fields no fact names.
ALL_EFFECTS = frozenset(Effect)
COVERS = {
    Effect.runs_python: ALL_EFFECTS - {Effect.polls, Effect.switches_frame},
    Effect.polls: ALL_EFFECTS - {Effect.switches_frame},
    Effect.switches_frame: ALL_EFFECTS - {Effect.polls},
}
REENTRY = frozenset({Effect.runs_python, Effect.polls, Effect.switches_frame})
KILLS = REENTRY | {Effect.writes}
# The effects after which a borrow read from a home is no longer valid.
# Reentry alone does not end it: Python reaches a waiting frame's homes only
# through f_locals, whose writes park the old owner on the frame object until
# the frame retires, so the value read stays alive (the home may hold another
# value).  Leaving the frame does end it.
HOME_KILLS = frozenset({Effect.switches_frame})
# The effects an adaptation row or macro may have before `again`
ADAPTATION = frozenset({Effect.reads, Effect.writes, Effect.allocates})

# Types of borrowed references: a value that may be freed or replaced
REFERENCE_HANDLES = frozenset({Handle.B, Handle.Obj, Handle.Fun, Handle.Gen,
                               Handle.Code})
# Control values that a callback can make stale: a head that a row
# computed (a completion target), not a target operand or next_head
CONTROL_HANDLES = frozenset({Handle.Head})

# The row that marks the departure before a return or yield releases the
# frame: compiled code may still be running in the frame's unit.  A return
# marks it by the frame's departure itself (frame.Departed, the DeadFrame
# that frame.Depart makes, whose binding sets the mark)
MARK_DEPARTURE = "frame.MarkDeparture"
DEPARTING_EXITS = frozenset({"return", "yield"})


class RefKind(enum.Enum):
    home = "read from home"           # use(x): dies when the frame is left
    interior = "heap interior"        # a row's result: dies at any heap kill
    control = "control value"         # a computed head or frame: dies at reentry


@dataclass(frozen=True, slots=True)
class Ref:
    kind: RefKind
    span: SrcSpan
    what: str


@dataclass(frozen=True, slots=True)
class Token:
    """A linear obligation: where and how it was made, the operand it was
    acquired from, and whether the caller lent it (a borrowed macro
    parameter, which the graph may not consume)."""
    span: SrcSpan
    what: str
    source: str | None = None
    borrowed: bool = False
    # A Maybe that a present test found empty: nothing is owed
    absent: bool = False


class Home(enum.Enum):
    intact = "intact"
    acquired = "acquired"
    spent = "spent"
    untouched = "untouched"
    defined = "defined"
    full = "full"
    vacant = "vacant"


@dataclass(frozen=True, slots=True)
class HomeState:
    state: Home
    span: SrcSpan | None = None
    what: str = ""

    def text(self) -> str:
        if self.span is None:
            return self.state.value
        return f"{self.state.value} by {self.what} at {self.span}"


Event = tuple[SrcSpan, str]


@dataclass(frozen=True, slots=True)
class Fresh:
    """An unescaped allocation of a layout: no one else can see it, and the
    `init` fields set so far"""
    layout: str
    span: SrcSpan
    what: str
    inits: frozenset[str] = frozenset()


@dataclass
class State:
    live: dict[str, Token] = field(default_factory=dict)
    gone: dict[str, Event] = field(default_factory=dict)
    homes: dict[str, HomeState] = field(default_factory=dict)
    facts: set[FactT] = field(default_factory=set)
    refs: dict[str, Ref] = field(default_factory=dict)
    dead: dict[str, Event] = field(default_factory=dict)
    alias: dict[str, str] = field(default_factory=dict)
    action: Event | None = None        # the first action of the path
    commit: Event | None = None        # the first action that is not adaptation
    points: frozenset[str] = frozenset()
    # The homes as the last publish left them, checked against its point
    published: frozenset[tuple[str, HomeState]] | None = None
    marked: Event | None = None        # mark_departure on this path
    # The post-action edges this path took with no action since
    # (label_edge, reach_point)
    pending: frozenset["EdgeKey"] = frozenset()
    fresh: dict[str, Fresh] = field(default_factory=dict)
    # The facts of the values a publish wrote, when the owners it retired
    # may drain the finalizer queue: they hold at the exit that follows,
    # which the closes and their drain precede as its tail, and die at the
    # next statement (run_block)
    exit_facts: frozenset[FactT] = frozenset()
    # The facts that each test value's truth proves (`%t = obj.TypeIs %o,
    # %r`), as they stood when the test ran: cf.Check %t and cf.Branch %t
    # grant them, and they die by the same kills as `facts`
    tests: dict[str, frozenset[FactT]] = field(default_factory=dict)
    # The facts that each Bool value's falsity proves (`ensures(false.F(...))`)
    false_tests: dict[str, frozenset[FactT]] = field(default_factory=dict)

    def copy(self) -> "State":
        return State(dict(self.live), dict(self.gone), dict(self.homes), set(self.facts),
                     dict(self.refs), dict(self.dead), dict(self.alias), self.action,
                     self.commit, self.points, self.published, self.marked, self.pending,
                     dict(self.fresh), self.exit_facts, dict(self.tests),
                     dict(self.false_tests))

    def canonical(self, name: str) -> str:
        while name in self.alias:
            name = self.alias[name]
        return name

    def has(self, f: FactT) -> bool:
        return f in self.facts or f in self.exit_facts

    def signature(self) -> tuple[object, ...]:
        return (frozenset(self.live), frozenset(self.gone), frozenset(self.homes.items()),
                frozenset(self.facts), frozenset(self.dead), self.points,
                self.marked is not None, frozenset(self.fresh.items()), self.exit_facts)


Callee = Extern | Macro

# An edge of a graph: its block and its index among the block's term_edges
EdgeKey = tuple[str, int]
# What a path from a post-action edge reaches first: a point's name, or
# None for an action or an exit without a point
NO_POINT = None


@dataclass
class Walk:
    """One graph's check: its declarations and what the walk found."""
    program: Program
    definition: str
    blocks: dict[str, Block]
    order: tuple[str, ...]
    idom: Mapping[str, str | None]
    family: Family | None
    macro: Macro | None
    contract: Contract
    operands: dict[str, Type]
    defblock: dict[str, str]
    diags: dict[tuple[SrcSpan, str], Diagnostic] = field(default_factory=dict)
    # (effect, the alias classes it touches or None for every field, where,
    # what, whether it is a release that drains nothing)
    effects: list[tuple[Effect, frozenset[str] | None, SrcSpan, str, bool]] = field(
        default_factory=list)
    feedback: list[tuple[AccessMode, str, SrcSpan, str]] = field(default_factory=list)
    fresh: int = 0
    # The case of the status call that made each payload value
    origin: dict[str, str] = field(default_factory=dict)
    # The exit blocks of transfer rows' edges: the callee performs the exit
    transfers: frozenset[str] = frozenset()
    # (edge, point) at each normal exit: EDGE_NEXT or EDGE_TAKEN, and the
    # point whose homes the word leaves there (None: no publish)
    exit_points: set[tuple[int, str | None]] = field(default_factory=set)
    # The label of each edge, and what the paths from each post-action edge
    # reach (label_edge, reach_point)
    labels: dict[EdgeKey, Resume] = field(default_factory=dict)
    reached: dict[EdgeKey, set[str | None]] = field(default_factory=dict)
    # The kill set of each fact, derived from its definitions
    kill_sets: dict[str, frozenset[str]] = field(default_factory=dict)
    # Every let of the graph, loop bodies included, and the loop indices: a
    # loop bound is traced through them (check_bound)
    lets: dict[str, Let] = field(default_factory=dict)
    loop_index: frozenset[str] = frozenset()
    # The depth of cf.Each bodies the walk is in
    loops: int = 0
    # The state entering each generated failure block (derive_alloc_points)
    failures: dict[str, State] = field(default_factory=dict)
    # The facts before each statement and terminator, when the walk records
    # them for the lowering (check_graph), and the point being walked
    recorded: dict[FactPoint, PointFacts] | None = None
    at: FactPoint = ("", ())

    def kills_of(self, fact: str) -> frozenset[str]:
        if fact not in self.kill_sets:
            self.kill_sets[fact] = rop_layouts.kill_fields(
                self.program.layouts, self.program.macros, fact)
        return self.kill_sets[fact]

    def report(self, span: SrcSpan, rule: Rule, message: str) -> None:
        key = (span, f"{span.line}:{span.column}:{rule.value}: {message}")
        if key not in self.diags:
            self.diags[key] = Diagnostic(span, self.definition, f"{rule.value}: {message}")

    def temp(self, span: SrcSpan, what: str) -> str:
        self.fresh += 1
        return f"{what}@{span.line}:{span.column}#{self.fresh}"

    @property
    def fb(self) -> set[str]:
        return {n for n, t in self.operands.items()
                if isinstance(t, SchemaType) and t.ctor == SchemaCtor.Fb}


def where(e: Event) -> str:
    return f"{e[1]} at {e[0]}"


# Types

def is_nonnull_word_type(t: Type | None) -> bool:
    """Whether static type `t` is a non-optional borrowed or owned word (`B` or `O`),
    which is statically non-NULL and therefore satisfies `val.Present`."""
    return isinstance(t, HandleType) and t.handle in (Handle.B, Handle.O)


def arg_is_statically_present(w: Walk, st: State, arg: str | None) -> bool:
    """Whether SSA value `arg` is statically guaranteed present (non-NULL) by
    its definition or parameter declaration, without bypassing `local`'s
    `select(bound)` requirement or `Maybe<...>` checks."""
    if arg is None:
        return False
    canon = st.canonical(arg)
    t = w.operands.get(canon)
    if t is not None:
        if w.family is None:
            return is_nonnull_word_type(t) or (isinstance(t, HandleType) and is_source(t))
        return isinstance(t, HandleType) and is_source(t) and canon != "local"
    let = w.lets.get(canon)
    if let is not None:
        if let.value.callee == "frame.Use":
            return False
        return is_nonnull_word_type(let.type)
    # Block parameter of a non-optional B/O type (e.g. from val.Unwrap / case payload)
    for b in w.blocks.values():
        for p in b.params:
            if p.name == canon:
                return is_nonnull_word_type(p.type)
    return False


def handle_of(t: Type) -> Handle | None:
    if isinstance(t, WrapType) and t.wrap == Wrap.Maybe:
        t = t.arg
    return t.handle if isinstance(t, HandleType) else None


def ref_kind(t: Type) -> RefKind | None:
    if isinstance(t, SchemaType) and t.ctor == SchemaCtor.Rows:
        return RefKind.interior
    h = handle_of(t)
    if h in REFERENCE_HANDLES:
        return RefKind.interior
    if h in CONTROL_HANDLES:
        return RefKind.control
    return None


def is_dest(t: Type) -> bool:
    if isinstance(t, WrapType) and t.wrap == Wrap.Span:
        t = t.arg
    return handle_of(t) in rop_check.DEST_HANDLES


def is_inout(t: Type) -> bool:
    return isinstance(t, WrapType) and t.wrap == Wrap.InOut


def is_feedback_write(c: Contract) -> bool:
    return any(a.mode == AccessMode.write for a in c.feedback)


def covered(declared: frozenset[Effect], e: Effect) -> bool:
    return e in declared or any(e in COVERS.get(d, ()) for d in declared)


def fields_covered(declared: tuple[EffectDecl, ...], e: Effect,
                   fields: frozenset[str] | None, nodrain: bool = False) -> bool:
    """Whether an effect on the alias classes `fields` (None: every field)
    is declared: by a bare effect, an effect that covers it, or the same
    effect naming those fields or their layouts.  A release that may drain
    is not covered by `releases(nodrain)`."""
    if any((d.effect == e and not d.fields and (nodrain or not d.nodrain))
           or e in COVERS.get(d.effect, ()) for d in declared):
        return True
    named = [f for d in declared if d.effect == e for f in d.fields]
    if fields is None:
        return rop_layouts.ANY_FIELD in named
    return all(rop_layouts.field_covered(named, f) for f in fields)


def written_fields(c: Contract) -> frozenset[str] | None:
    """The alias classes a callee's declared writes touch; None for every
    field (a bare `writes`, or an effect that covers writes)"""
    out: set[str] = set()
    for d in c.effects:
        if d.effect == Effect.writes and not d.fields:
            return None
        if Effect.writes in COVERS.get(d.effect, ()):
            return None
        if d.effect == Effect.writes:
            if rop_layouts.ANY_FIELD in d.fields:
                return None
            out |= set(d.fields)
    return frozenset(out)


def feedback_covered(declared: Iterable[tuple[AccessMode, str]], mode: AccessMode,
                     name: str) -> bool:
    for m, f in declared:
        if m != mode:
            continue
        if f == name or (f == "entry" and (name == "counter" or name.startswith("entry."))):
            return True
    return False


# Entry

# The normal edges of a word: the fall-through (next, and the resumption of
# enter and yield) and the taken edge (branch, jump)
EDGE_NEXT, EDGE_TAKEN = 0, 1
EDGE_OF_EXIT = {"next": EDGE_NEXT, "enter": EDGE_NEXT, "yield": EDGE_NEXT,
                "branch": EDGE_TAKEN, "jump": EDGE_TAKEN}


def verify(program: Program, exit_points: dict[str, frozenset[tuple[int, str | None]]]
           | None = None, labelled: dict[str, Graph] | None = None,
           facts: dict[str, GraphFacts] | None = None) -> tuple[Diagnostic, ...]:
    """The checker's diagnostics for every arm and macro graph whose
    definition passed the structural checks; `exit_points` receives each
    arm's (edge, point) pairs, `labelled` each graph with its edges'
    labels, and `facts` the facts at each point of each graph."""
    program, derived = derive_alloc_points(program)
    out: list[Diagnostic] = list(derived)
    broken = {d.definition for d in program.diagnostics} | {d.definition for d in out}
    for name, macro in program.macros.items():
        if macro.graph is not None and name not in broken and name in program.graphs:
            out += check_graph(program, name, None, macro, labelled=labelled, facts=facts)
    for name, arm in [*program.arms.items(), *program.completions.items()]:
        if name not in broken and name in program.graphs:
            out += check_graph(program, name, arm, None, exit_points, labelled, facts)
    out += check_families(program, broken)
    out += check_tests(program, broken)
    return tuple(sorted(rop_check.without_member_repeats(out, program.locals_sets),
                        key=rop_check.diagnostic_order))


def load(paths: Iterable[Path]) -> Program:
    """Parse, check structure, then verify."""
    program = verified(rop_check.load(paths))
    return replace(program, diagnostics=tuple(sorted(
        program.diagnostics + named_facts(program) + rop_rules.check(program)
        + rop_machine.check(program),
        key=rop_check.diagnostic_order)))


def verified(program: Program) -> Program:
    """A checked program verified: its derived points, its diagnostics, its
    graphs with their edges' labels, and the exit points and the facts at
    each point of each graph that the lowering reads"""
    program, derived = derive_alloc_points(program)
    exit_points: dict[str, frozenset[tuple[int, str | None]]] = {}
    labelled: dict[str, Graph] = {}
    facts: dict[str, GraphFacts] = {}
    # verify derives again only what the first derivation left: a macro's
    # failure blocks, whose findings it repeats
    found = tuple(dict.fromkeys(derived + verify(program, exit_points, labelled, facts)))
    return replace(program, diagnostics=tuple(sorted(
        program.diagnostics + found, key=rop_check.diagnostic_order)),
        exit_points=exit_points, facts=facts, **with_labels(program, labelled))


def named_facts(program: Program) -> tuple[Diagnostic, ...]:
    """The facts the generator's rules name (rop_facts.NAMED) are declared"""
    return tuple(Diagnostic(NOWHERE, "lib/facts.rop", f"{Rule.facts.value}: the generator "
                            f"names fact {n}, which no `fact` declaration declares")
                 for n in sorted(rop_facts.NAMED - set(program.layouts.facts)))


def with_labels(program: Program, labelled: Mapping[str, Graph]) -> dict[str, dict]:
    """The program's arm, completion and macro tables with the labelled
    graphs in place"""
    def table(t: Mapping) -> dict:
        return {n: replace(d, graph=labelled[n]) if n in labelled else d
                for n, d in t.items()}
    return {"arms": table(program.arms), "completions": table(program.completions),
            "macros": table(program.macros)}


def generic_arms(program: Program, family: str) -> list[Arm]:
    """The arm a miss reaches: the family's `generic(Arm)`, if it declares
    one."""
    generic = program.families[family].generic
    return [] if generic is None else [program.arms[f"{family}.{generic}"]]


def missing_generic(program: Program) -> tuple[str, ...]:
    """Families with a specialized arm that misses and no generic arm yet
    (its batch has not written it); the checker lists them, not refuses."""
    return tuple(sorted({a.family for a in program.arms.values()
                         if "miss" in a.contract.exits
                         and not generic_arms(program, a.family)}))


def check_tests(program: Program, broken: set[str]) -> list[Diagnostic]:
    """A test macro's body computes the definition of each fact it
    establishes; a row that establishes a fact defined over fields names
    it in its review evidence (jit.md §3.2)"""
    out = []
    lays = program.layouts
    for m in program.macros.values():
        if m.graph is None or m.name in broken:
            continue
        for f in m.test:
            if not rop_layouts.test_matches(lays, program.macros, m, f.fact, f.subjects,
                                            f.type_arg):
                text = FactT(f.fact, f.type_arg, f.subjects).text()
                out.append(Diagnostic(f.span, m.name, f"{Rule.facts.value}: the body of "
                                      f"{m.name} does not compute {text} as a fact "
                                      f"{f.fact} definition states it"))
        # `decides` states the GIL body's meaning, which folding and trace
        # admission read; the free-threaded body may test more (jit.md §3.7)
        if (m.test_decides and m.build is not Build.free_threaded
                and not rop_layouts.test_decides(lays, program.macros, m)):
            out.append(Diagnostic(m.span, m.name, f"{Rule.facts.value}: {m.name} is "
                                  "declared test(...) decides, and its body tests more "
                                  "than its facts' definitions"))
    for x in program.externs.values():
        if x.c is None:
            continue
        review = " ".join(e.text for e in x.c.evidence if e.key == "review")
        for f in x.test:
            text = FactT(f.fact, f.type_arg, f.subjects).text()
            if rop_layouts.kill_fields(lays, program.macros, f.fact) and text not in review:
                out.append(Diagnostic(f.span, x.name, f"{Rule.facts.value}: {x.name} "
                                      f"establishes {text}, which is defined over fields: "
                                      "its review evidence names it"))
    return out


def check_families(program: Program, broken: set[str]) -> list[Diagnostic]:
    """A miss reaches the family's generic arm on unchanged state: the
    generic arm must take every exit but miss that its specialized arms
    take, and must not miss itself (the restart check of each miss is in
    the walk).  An observer arm is run by the observing evaluator for every
    word, never by a miss, so its exits (a callback's redirect) are its own."""
    out = []
    for fam in program.families.values():
        generics = generic_arms(program, fam.name)
        if len(generics) > 1:
            names = ", ".join(sorted(a.name for a in generics))
            out.append(Diagnostic(generics[0].span, fam.name, f"family: {fam.name} has "
                                  f"more than one shared arm without miss ({names}); a "
                                  "miss reaches one generic arm"))
        if len(generics) != 1:
            continue
        generic = generics[0]
        for arm in program.arms_of(fam.name):
            if arm is generic or arm.name in broken or arm.observes:
                continue
            extra = sorted(e for e in rop_check.arm_exits(arm)
                           if e != "miss" and e not in rop_check.arm_exits(generic))
            if extra:
                out.append(Diagnostic(arm.contract.span, arm.name, f"family: exits "
                                      f"{', '.join(extra)} of {arm.name} are not exits "
                                      f"of the generic arm {generic.name}"))
    return out


def new_walk(program: Program, name: str, arm: Arm | None, macro: Macro | None
             ) -> tuple[Walk, Graph, tuple[Param, ...]]:
    """The walk of one arm's or macro's graph, and the homes it starts with"""
    info = program.graphs[name]
    if arm is not None:
        family = program.families[arm.family]
        graph, contract, params = arm.graph, arm.contract, family.params
    else:
        assert macro is not None and macro.graph is not None
        family = None
        graph, contract, params = macro.graph, macro.contract, macro.params
    blocks = {b.label: b for b in graph.blocks}
    defblock: dict[str, str] = {}
    for b in graph.blocks:
        for p in b.params:
            defblock[p.name] = b.label
        for s in b.stmts:
            if isinstance(s, Let):
                defblock[s.name] = b.label
    homes = rop_check.home_params(params)
    w = Walk(program, name, blocks, info.order, info.idom, family, macro, contract,
             {p.name: p.type for p in params + homes}, defblock)
    flat = [st for b in graph.blocks for st in flat_stmts(b.stmts)]
    w.lets = {st.name: st for st in flat if isinstance(st, Let) and st.name != DISCARD}
    w.loop_index = frozenset(st.index for st in flat if isinstance(st, Each))
    w.transfers = frozenset(e.target.label for b in graph.blocks
                            if isinstance(b.term, CallTerm) and is_transfer(program, b.term.callee)
                            for e in b.term.edges)
    return w, graph, homes


def check_graph(program: Program, name: str, arm: Arm | None, macro: Macro | None,
                exit_points: dict[str, frozenset[tuple[int, str | None]]] | None = None,
                labelled: dict[str, Graph] | None = None,
                facts: dict[str, GraphFacts] | None = None) -> list[Diagnostic]:
    w, graph, homes = new_walk(program, name, arm, macro)
    contract = w.contract
    if facts is not None:
        w.recorded = {}
    walk(w, entry_state(w, homes))
    if w.recorded is not None:
        facts[name] = GraphFacts(w.recorded)
    check_cold_edges(w)
    if arm is not None:
        check_alloc_raises(w, arm)
    if labelled is not None:
        labelled[name] = label_graph(w, graph)
    if arm is not None:
        for f in contract.requires:
            w.report(f.span, Rule.facts, f"arm requires "
                     f"{FactT(f.fact, f.type_arg, f.subjects).text()}, which nothing "
                     "before the arm's dispatch establishes")
    check_coverage(w)
    if arm is not None and exit_points is not None:
        exit_points[name] = frozenset(w.exit_points)
    return list(w.diags.values())


# Allocation failure (jit.md §2.4, rop_alloc)

def check_alloc_raises(w: Walk, arm: Arm) -> None:
    """Arms declare only semantic exceptions: raises, or the exit raise, on
    an arm whose every raise is a generated allocation failure is refused"""
    raises = [b for b in w.blocks.values()
              if isinstance(b.term, Exit) and b.term.kind == "raise"]
    if not raises or not all(b.implicit for b in raises):
        return
    declared = [text for text, on in (
        ("raises", Effect.raises in arm.contract.effect_set),
        ("exit raise", "raise" in arm.contract.exits)) if on]
    if declared:
        w.report(arm.contract.span, Rule.effects, f"{arm.name} declares "
                 f"{' and '.join(declared)}, but it raises only when an allocation "
                 "fails, which is implicit: arms declare only semantic exceptions")


def alloc_point_name(family: str, spent: tuple[str, ...]) -> str:
    """`F.AllocFailed`, or with the spent operands: `F.AllocFailedSpentItems`"""
    if not spent:
        return f"{family}.AllocFailed"
    words = "".join(part[:1].upper() + part[1:] for n in spent for part in n.split("."))
    return f"{family}.AllocFailedSpent{words}"


def derive_alloc_points(program: Program) -> tuple[Program, tuple[Diagnostic, ...]]:
    """Fill each generated failure block from the verifier's state at it
    (jit.md §2.4): nothing is published; the sources still in their homes
    are kept and the others spent; the owners the arm holds are released;
    the pending error is the allocator's.  The point is generated, one per
    shape and family.  A macro's failure block holds nothing: a macro cannot
    publish to release an owner.  Returns the program with the generated
    points and filled blocks, and the diagnostics of the derivation."""
    broken = {d.definition for d in program.diagnostics}
    points = dict(program.points)
    diags: list[Diagnostic] = []
    tables = {"arms": dict(program.arms), "completions": dict(program.completions),
              "macros": dict(program.macros)}
    for kind, table in tables.items():
        for name, d in table.items():
            if (d.graph is None or name in broken or name not in program.graphs
                    or not any(pending_failure(b) for b in d.graph.blocks)):
                continue
            arm = d if kind != "macros" else None
            macro = d if kind == "macros" else None
            w, graph, homes = new_walk(program, name, arm, macro)
            walk(w, entry_state(w, homes))
            types = program.graphs[name].types
            blocks = []
            for b in graph.blocks:
                st = w.failures.get(b.label)
                if not pending_failure(b) or st is None:
                    blocks.append(b)
                    continue
                err = b.params[0].name
                owners = [n for n, tok in sorted(st.live.items())
                          if n != err and not tok.borrowed]
                for n in owners:
                    if types.get(n) != rop_check.O or macro is not None:
                        holder = "a macro" if macro is not None else "the arm"
                        diags.append(Diagnostic(b.span, name, f"{Rule.ownership.value}: "
                                     f"{display(n)} is held where an allocation can fail; "
                                     f"{holder} cannot release it there"))
                if macro is not None or arm is None:
                    blocks.append(b)
                    continue
                point = alloc_point(program, arm, st, b, name, diags)
                if point is None:
                    blocks.append(b)
                    continue
                points.setdefault(point.name, point)
                debts = tuple(Debt(DebtKind.owned, n, b.span) for n in owners)
                stmts = (Publish((), debts, point.name, b.span),) if debts else ()
                term = replace(b.term, args=(Name(point.name, b.span),) + b.term.args[1:])
                blocks.append(replace(b, stmts=stmts, term=term))
            table[name] = replace(d, graph=replace(graph, blocks=tuple(blocks)))
    return replace(program, points=points, **tables), tuple(diags)


def pending_failure(b: Block) -> bool:
    """A generated failure block whose point is not derived yet; a macro's
    has none, and is checked for the owners it holds"""
    if not b.implicit or not isinstance(b.term, Exit):
        return False
    return b.term.kind == ALLOC_FAILED or (
        isinstance(b.term.args[0], Name) and b.term.args[0].name == ALLOC_PENDING)


def alloc_point(program: Program, arm: Arm, st: State, b: Block, name: str,
                diags: list[Diagnostic]) -> Point | None:
    fam = program.families[arm.family]
    operands = {p.name: p.type for p in fam.params}
    role: dict[str, str] = {}
    for h, hs in st.homes.items():
        if h.endswith("/dst"):
            if hs.state == Home.defined:
                diags.append(Diagnostic(b.span, name, f"{Rule.points.value}: an allocation "
                             f"can fail after {h.removesuffix('/dst')} is published "
                             f"({hs.text()}); nothing is published before an allocation"))
                return None
            continue
        role[h] = "keep" if hs.state == Home.intact else "spent"
    keep: list[str] = []
    spent: list[str] = []
    for p in fam.params:
        parts = [h for h in rop_check.expand_group(p.name, operands) if h in role]
        if not parts:
            continue
        kinds = {role[h] for h in parts}
        if len(kinds) == 1 and len(parts) == len(rop_check.expand_group(p.name, operands)):
            (keep if kinds == {"keep"} else spent).append(p.name)
        else:
            for h in parts:
                (keep if role[h] == "keep" else spent).append(h)
    return Point(alloc_point_name(fam.name, tuple(spent)), FrameRole.current, PcRole.site,
                 ExcRole.pending, tuple(keep), tuple(spent), (), b.span, implicit=True)


def is_transfer(program: Program, callee: str) -> bool:
    x = program.externs.get(callee)
    return (x is not None and x.c is not None and x.c.convention in CONVENTIONS
            and CONVENTIONS[x.c.convention].transfer)


def entry_state(w: Walk, params: tuple[Param, ...]) -> State:
    st = State()
    for p in params:
        t = p.type
        if is_inout(t):
            st.homes[p.name] = HomeState(Home.full)
        elif is_linear(t):
            st.live[p.name] = Token(p.span, "the caller", None, p.name in w.contract.borrows)
        elif w.family is not None and (is_source(t) or is_dest(t)):
            # A Local is read and written: a source home and a destination
            if is_source(t):
                st.homes[p.name] = HomeState(Home.intact)
            if is_dest(t):
                st.homes[p.name + "/dst"] = HomeState(Home.untouched)
        elif w.family is None and is_source(t):
            st.homes[p.name] = HomeState(Home.intact)
    if w.family is None:
        for f in w.contract.requires:
            add_fact(w, st, FactT(f.fact, f.type_arg, f.subjects))
        return st
    # The static evidence that selected the arm, and the instrumentation
    # that runs an observed wrapper, hold at its entry
    arm = arm_of(w.program, w.definition)
    if arm.completion is not None:
        completion_state(w, st, arm)
    for fact, subject in rop_check.select_facts(w.family, arm):
        add_fact(w, st, FactT(fact, None, (subject,)))
    # What the arm's signature declares of its operands (TestKind), which the
    # translator guarantees and the arm's entry asserts
    for subject, t in rop_check.operand_tests(arm):
        for fact, type_arg, home in rop_check.test_facts(subject, t):
            add_fact(w, st, FactT(fact, type_arg, (home,)))
    if arm.observes:
        add_fact(w, st, FactT(rop_facts.INSTRUMENTED, None, ("site",)))
    return st


def arm_of(program: Program, name: str) -> Arm:
    return program.arms[name] if name in program.arms else program.completions[name]


def completion_state(w: Walk, st: State, arm: Arm) -> None:
    """A completion starts from its resume point: P's kept homes intact,
    its spent ones spent, every destination (P's definition among them)
    vacant, and the child's value live"""
    p = w.program.points.get(arm.completion or "")
    if p is not None:
        spent = {h for n in p.spent for h in rop_check.expand_group(n, w.operands)}
        for h in st.homes:
            if h in spent:
                st.homes[h] = HomeState(Home.spent, p.span, f"resume point {p.name}")
    for param in arm.graph.blocks[0].params:
        st.live[param.name] = Token(param.span, "the child's return")


# The walk

def walk(w: Walk, start: State) -> None:
    """Blocks in reverse postorder: the graphs are acyclic (a loop is a
    cf.Each statement, do_each)"""
    w.diags.clear()
    w.fresh = 0
    w.effects.clear()
    w.feedback.clear()
    w.labels.clear()
    w.reached.clear()
    incoming: dict[str, list[tuple[str, State]]] = {ENTRY: [("", start)]}
    for label in w.order:
        block = w.blocks[label]
        edges = incoming.get(label, [])
        if not edges:
            continue
        st = merge(w, block, edges)
        if block.implicit:
            w.failures[label] = st.copy()
        run_block(w, block, st, incoming)


def run_stmt(w: Walk, st: State, s: Stmt) -> None:
    if isinstance(s, Guard):
        do_guard(w, st, s)
    elif isinstance(s, Let):
        do_let(w, st, s)
    elif isinstance(s, Each):
        do_each(w, st, s)
    else:
        do_publish(w, st, s)


def run_block(w: Walk, b: Block, st: State,
              incoming: dict[str, list[tuple[str, State]]]) -> None:
    for i, s in enumerate(b.stmts):
        st.exit_facts = frozenset()
        w.at = (b.label, (i,))
        record(w, st)
        run_stmt(w, st, s)
    w.at = (b.label, (len(b.stmts),))
    record(w, st)
    t = b.term
    if isinstance(t, Goto):
        flow(w, st.copy(), t.target, [], incoming, b.label)
    elif isinstance(t, Branch):
        _, facts = condition(w, st, t.cond)
        yes = st.copy()
        no = st.copy()
        for f in facts:
            add_fact(w, yes, f)
            tok = no.live.get(f.subjects[0]) if f.fact == rop_facts.PRESENT else None
            if tok is not None:
                no.live[f.subjects[0]] = replace(tok, absent=True)
        if isinstance(t.cond, Name):
            for f in sorted(st.false_tests.get(t.cond.name, ()), key=FactT.text):
                add_fact(w, no, f)
        for i, (e, out) in enumerate(((t.if_true, yes), (t.if_false, no))):
            label_edge(w, out, (b.label, i), e, "cf.Branch")
            if e.target is not None:
                flow(w, out, e.target, [], incoming, b.label)
    elif isinstance(t, CallTerm):
        do_status_call(w, st, t, b.label, incoming)
    else:
        do_exit(w, st, t, b.label in w.transfers)


def record(w: Walk, st: State) -> None:
    """The facts in force at the point being walked, for the lowering"""
    if w.recorded is not None:
        w.recorded[w.at] = PointFacts(frozenset(st.facts | st.exit_facts), dict(st.alias))


def flow(w: Walk, st: State, target: Target, prefix: list[tuple[str, Type]],
         incoming: dict[str, list[tuple[str, State]]], pred: str) -> None:
    """Bind the target block's parameters: the payload first, then the
    evaluated arguments.  A token passes to the parameter; facts and
    borrow lifetimes follow the value."""
    block = w.blocks.get(target.label)
    if block is None:
        return
    values: list[tuple[str | None, Type]] = list(prefix)
    for arg, p in zip(target.args, block.params[len(prefix):]):
        values.append((value(w, st, arg, p.type), p.type))
    passed: set[str] = set()
    for (vid, t), p in zip(values, block.params):
        bind_param(w, st, p.name, vid, t, target.span, passed)
    incoming.setdefault(target.label, []).append((pred, st))


def bind_param(w: Walk, st: State, name: str, vid: str | None, t: Type, span: SrcSpan,
               passed: set[str]) -> None:
    if vid is None:
        return
    if is_linear(t):
        if vid in passed:
            w.report(span, Rule.ownership, f"{name}: {vid} is passed twice; two "
                     "parameters need two owners")
        passed.add(vid)
        token = take(w, st, vid, span, f"edge to {name}")
        if token is not None:
            st.live[name] = replace(token, borrowed=False)
    if vid in w.origin:
        w.origin[name] = w.origin[vid]
    canon = st.canonical(vid)
    for f in list(st.facts):
        if canon in f.subjects:
            st.facts.add(FactT(f.fact, f.type_arg,
                               tuple(name if s == canon else s for s in f.subjects)))
    if vid in st.refs:
        st.refs[name] = st.refs[vid]
    if vid in st.dead:
        st.dead[name] = st.dead[vid]
    if vid in st.fresh:
        st.fresh[name] = st.fresh.pop(vid)


def dominates(w: Walk, a: str, b: str) -> bool:
    node: str | None = b
    while node is not None:
        if node == a:
            return True
        node = w.idom.get(node)
    return False


def visible(w: Walk, name: str, label: str) -> bool:
    """Whether name is defined in a block dominating label, or is an
    operand, or one of label's parameters."""
    d = w.defblock.get(name)
    if d is None:
        return name in w.operands
    return dominates(w, d, label)


def merge(w: Walk, b: Block, edges: list[tuple[str, State]]) -> State:
    """The state entering b: facts intersect; owner and home states must
    agree on every incoming edge."""
    label = b.label
    params = {p.name for p in b.params}
    states = [s for _, s in edges]
    names = set().union(*(s.live.keys() | s.gone.keys() for s in states))
    for n in sorted(names):
        d = w.defblock.get(n)
        if n in params or (d is not None and dominates(w, label, d)):
            continue
        if not visible(w, n, label):
            for src, s in edges:
                if n in s.live:
                    tok = s.live[n]
                    w.report(b.span, Rule.ownership, f"{n} (made by {tok.what} at "
                             f"{tok.span}) is live on the edge from {src} to {label}, "
                             f"which cannot see it: it is never discharged")
            continue
        live = [(src, s) for src, s in edges if n in s.live]
        if live and len(live) != len(states):
            dead = next((src, s) for src, s in edges if n not in s.live)
            how = dead[1].gone.get(n)
            w.report(b.span, Rule.join, f"at {label}, {n} is live from {live[0][0]} but "
                     f"{'consumed by ' + where(how) if how else 'absent'} from {dead[0]}: "
                     "incompatible owners")
    homes = set().union(*(s.homes.keys() for s in states))
    for h in sorted(homes):
        seen = {s.homes.get(h, HomeState(Home.untouched)).state for s in states}
        if len(seen) > 1:
            texts = "; ".join(f"{s.homes[h].text()} from {src}"
                              for src, s in edges if h in s.homes)
            w.report(b.span, Rule.join, f"at {label}, home {h.removesuffix('/dst')} "
                     f"differs: {texts}")
    for n in sorted(set().union(*(s.fresh.keys() for s in states))):
        sets = {s.fresh[n].inits for s in states if n in s.fresh}
        if len(sets) > 1:
            texts = "; ".join(f"{', '.join(sorted(s.fresh[n].inits)) or 'none'} from {src}"
                              for src, s in edges if n in s.fresh)
            w.report(b.span, Rule.allocation, f"at {label}, the init fields set on "
                     f"{display(n)} differ: {texts}")
    first = states[0]
    out = first.copy()
    for s in states[1:]:
        out.facts &= s.facts
        out.exit_facts &= s.exit_facts
        out.tests = {k: v & s.tests[k] for k, v in out.tests.items() if k in s.tests}
        out.false_tests = {k: v & s.false_tests[k] for k, v in out.false_tests.items()
                           if k in s.false_tests}
        out.fresh = {k: v for k, v in out.fresh.items() if s.fresh.get(k) == v}
        out.live = {k: v for k, v in out.live.items() if k in s.live}
        out.gone.update(s.gone)
        out.refs.update(s.refs)
        out.dead.update(s.dead)
        out.alias.update(s.alias)
        out.action = out.action or s.action
        out.commit = out.commit or s.commit
        out.points = out.points | s.points if out.points and s.points else frozenset()
        if out.published != s.published:
            out.published = None
        out.pending |= s.pending
        if s.marked is None:
            out.marked = None
    for k in list(out.live):
        if k not in params and not visible(w, k, label):
            del out.live[k]
    return out


# Values

def take(w: Walk, st: State, vid: str, span: SrcSpan, by: str) -> Token | None:
    """Consume a token."""
    token = st.live.get(vid)
    if token is None:
        how = st.gone.get(vid)
        if how is not None:
            w.report(span, Rule.ownership, f"{by}: {display(vid)} was already consumed "
                     f"by {where(how)}")
        else:
            w.report(span, Rule.ownership, f"{by}: {display(vid)} is linear but no "
                     "owner of it is held here")
        return None
    if token.borrowed:
        w.report(span, Rule.ownership, f"{by}: {vid} is borrowed from the caller "
                 "(borrows); the macro cannot consume it")
        return None
    del st.live[vid]
    st.gone[vid] = (span, by)
    return token


def display(vid: str) -> str:
    return vid.split("@")[0] if "@" in vid else vid


def check_alive(w: Walk, st: State, name: str, span: SrcSpan) -> None:
    if name in st.dead:
        ref = st.refs.get(name)
        made = f" ({ref.kind.value} by {ref.what} at {ref.span})" if ref else ""
        kill = st.dead[name]
        rule = Rule.control if ref and ref.kind == RefKind.control else Rule.borrow
        w.report(span, rule, f"{name}{made} is used after {where(kill)}, which can "
                 "invalidate it")
    h = st.homes.get(name)
    if h is not None and h.state == Home.spent:
        w.report(span, Rule.ownership, f"{name} is used after it was spent by "
                 f"{h.what} at {h.span}")
    if h is not None and h.state == Home.vacant:
        w.report(span, Rule.ownership, f"{name} is used after the move at {h.span} "
                 "vacated it")


def check_not_out(w: Walk, name: str, span: SrcSpan) -> None:
    """An Out<G> group is defined by the word, never read: its projections
    hold nothing the word may use"""
    group = name.split(".")[0]
    if w.family is not None and rop_check.is_out(w.operands.get(group)):
        w.report(span, Rule.ownership, f"{name} is read, but {group} is "
                 f"{type_text(w.operands[group])}: the word defines it")


def value(w: Walk, st: State, e: Operand | Call, want: Type | None = None,
          name: str | None = None) -> str | None:
    """Evaluate an operand or a let's operation: its value identity, or None
    for a literal."""
    if isinstance(e, Name):
        check_alive(w, st, e.name, e.span)
        check_not_out(w, e.name, e.span)
        return e.name
    if isinstance(e, (Nat, BoolLit)):
        return None
    if isinstance(e, FieldRef):
        if e.index is not None:
            value(w, st, e.index)
        return None
    if isinstance(e, SpanLit):
        vid = name or w.temp(e.span, "span")
        for item in e.items:
            iv = value(w, st, item)
            if iv is not None:
                escape(w, st, iv, item.span, f"[...] at {e.span}")
            if iv is not None and (iv in st.live or iv in st.gone):
                take(w, st, iv, item.span, f"[...] at {e.span}")
                st.live.setdefault(vid, Token(e.span, "a [...] of owners"))
        return vid
    return call_value(w, st, e, name, want)


def take_range(w: Walk, st: State, e: Call) -> None:
    """`own.TakeRange %o, L.f[%d], a[%first], %n`: in a macro that spends
    a, whose reviewed contract covers the range; it spends a, so a later
    take, use or move of a is refused.  The owners move into elements of an
    unescaped allocation, which hold nothing yet; the count is a bound by
    the cf.Each rule, as the trace lowering is a loop over it."""
    base, ref, span, first, n = e.args
    assert isinstance(span, Name) and isinstance(ref, FieldRef)
    o = value(w, st, base)
    for x in (ref.index, first, n):
        value(w, st, x)
    what = f"{TAKE_RANGE} {expr_text(base)}, {expr_text(ref)}, {span.name}[...]"
    if w.macro is None or span.name not in w.contract.spends:
        w.report(e.span, Rule.ownership, f"{what}: a range move is in a macro that "
                 f"declares spends({span.name})")
    if o is None or st.canonical(o) not in st.fresh:
        w.report(e.span, Rule.allocation, f"{what}: {expr_text(base)} is not an "
                 "unescaped allocation")
    unstable = unstable_bound(w, n, set())
    if unstable is not None:
        w.report(e.span, Rule.each, f"{what}: the count {expr_text(n)} is {unstable}")
    set_action(w, st, e.span, what, adaptation=False)
    use_effect(w, st, Effect.writes, e.span, what, HOME_SLOTS)
    h = st.homes.get(span.name)
    if h is not None:
        if h.state is not Home.intact:
            w.report(e.span, Rule.ownership, f"{what}: {span.name} is {h.text()}")
        st.homes[span.name] = HomeState(Home.spent, e.span, what)


def require_present(w: Walk, st: State, e: Operand, span: SrcSpan, what: str) -> None:
    """An optional source operand (Maybe<Src>) is read, acquired or spent
    only where val.Present(x) holds: a select item or a test grants it"""
    if not isinstance(e, Name):
        return
    t = w.operands.get(e.name)
    if not (isinstance(t, WrapType) and t.wrap == Wrap.Maybe and is_source(t)):
        return
    if not st.has(FactT(rop_facts.PRESENT, None, (st.canonical(e.name),))):
        w.report(span, Rule.facts, f"{what} reads the optional operand {e.name}: it "
                 f"requires val.Present({e.name}), which no dominating fact proves")


def call_value(w: Walk, st: State, e: Call, name: str | None,
               want: Type | None = None) -> str | None:
    vid = name or w.temp(e.span, e.callee)
    # `frame.Use x : Maybe<B>` and `own.Take x : Maybe<O>` read an optional
    # operand as what it is, present or not
    maybe = isinstance(want, WrapType) and want.wrap == Wrap.Maybe
    if e.callee in ("frame.Use", "own.Take", "own.Evict") and not maybe:
        require_present(w, st, e.args[0], e.span, f"{e.callee}({expr_text(e.args[0])})")
    if e.callee == "frame.Use":
        (arg,) = e.args
        src = value(w, st, arg)
        if src is not None:
            st.alias[vid] = src
            st.refs[vid] = Ref(RefKind.home, e.span, f"use({src})")
            if w.operands.get(src) == HandleType(Handle.Cell):
                # A cell home holds a cell object (MAKE_CELL or frame entry put it there)
                add_fact(w, st, FactT(rop_facts.IS_EXACT, BuiltinType.cell,
                                      (st.canonical(src),)))
        return vid
    if e.callee == "own.Dup":
        (arg,) = e.args
        src = value(w, st, arg)
        set_action(w, st, e.span, f"own.Dup {expr_text(arg)}", adaptation=False)
        st.live[vid] = Token(e.span, f"own.Dup {expr_text(arg)}")
        copy_facts(w, st, src, vid)
        return vid
    if e.callee == TAKE_RANGE:
        take_range(w, st, e)
        return vid
    if e.callee in ("own.Take", "own.Evict"):
        (arg,) = e.args
        src = value(w, st, arg)
        set_action(w, st, e.span, f"{e.callee} {expr_text(arg)}", adaptation=False)
        # A temporary's owner leaves its home
        use_effect(w, st, Effect.writes, e.span, f"{e.callee} {expr_text(arg)}", HOME_SLOTS)
        if src is not None and src in st.homes:
            h = st.homes[src]
            if h.state == Home.acquired:
                w.report(e.span, Rule.ownership, f"own.Take {src}: {src} was already "
                         f"acquired at {h.span}; a dying source has one owner")
            elif h.state == Home.intact:
                st.homes[src] = HomeState(Home.acquired, e.span, f"own.Take {src}")
        st.live[vid] = Token(e.span, f"own.Take {expr_text(arg)}", src)
        # The owner is the word the home held
        copy_facts(w, st, src, vid)
        return vid
    if e.callee == "own.Close":
        (arg,) = e.args
        src = value(w, st, arg)
        what = f"own.Close {expr_text(arg)}"
        set_action(w, st, e.span, what, adaptation=False)
        use_effect(w, st, Effect.releases, e.span, what)
        if src is not None:
            take(w, st, src, e.span, what)
        kill(w, st, frozenset({Effect.releases}), e.span, what, drains=True)
        return vid
    if e.callee == "own.Move":
        (arg,) = e.args
        src = value(w, st, arg)
        set_action(w, st, e.span, f"move({expr_text(arg)})", adaptation=False)
        use_effect(w, st, Effect.writes, e.span, f"move({expr_text(arg)})", HOME_SLOTS)
        if src is not None and src in st.homes and st.homes[src].state == Home.full:
            st.homes[src] = HomeState(Home.vacant, e.span, f"move({src})")
        st.live[vid] = Token(e.span, f"move({expr_text(arg)})")
        return vid
    if e.callee == COUNT:
        # The count is read from the word or the span's header: no token
        return vid
    if e.callee in ("frame.Slot", "frame.DiscardSlot"):
        # The home's index is a field of the word, or a constant of the
        # code: no read, no token
        return vid
    if e.callee == FRAME_ALLOCATE:
        frame_allocate(w, st, e, vid)
        return vid
    if e.callee == rop_check.FRAME_DEPARTED:
        # The departure: the frame's token for its retirement, and the mark
        what = f"{e.callee} {expr_text(e.args[0])}"
        st.live[vid] = Token(e.span, what)
        if st.marked is None:
            st.marked = (e.span, what)
        return vid
    if e.callee == UNWRAP:
        (arg,) = e.args
        src = value(w, st, arg)
        if src is not None:
            need = FactT(rop_facts.PRESENT, None, (st.canonical(src),))
            if not st.has(need):
                w.report(e.span, Rule.facts, f"unwrap({expr_text(arg)}) requires "
                         f"val.Present({expr_text(arg)}), which no dominating fact proves")
            if src in st.refs:
                st.refs[vid] = st.refs[src]
            if src in st.dead:
                st.dead[vid] = st.dead[src]
            if src in st.live or src in st.gone:
                # The owner in a Maybe moves to its projection
                tok = take(w, st, src, e.span, f"unwrap({expr_text(arg)})")
                if tok is not None:
                    st.live[vid] = tok
        add_fact(w, st, FactT(rop_facts.PRESENT, None, (vid,)))
        return vid
    if e.callee == "val.NullBorrow":
        return vid
    if e.callee == "val.MaybeBorrow":
        (arg,) = e.args
        src = value(w, st, arg)
        if src is not None:
            st.alias[vid] = src
            if src in st.refs:
                st.refs[vid] = st.refs[src]
            if src in st.dead:
                st.dead[vid] = st.dead[src]
            copy_facts(w, st, src, vid)
        return vid
    if e.callee == CANDIDATE:
        recipes = [value(w, st, arg) for arg in e.args[1:]]
        check_entry(w, st, e, recipes)
        return vid
    if e.callee in rop_layouts.FIELD_OPS:
        field_op(w, st, e, vid)
        return vid
    callee = w.program.externs.get(e.callee) or w.program.macros.get(e.callee)
    assert callee is not None and isinstance(callee.result, Returns)
    args = [value(w, st, a) for a in e.args]
    apply_call(w, st, callee, e.args, args, e.span)
    t = callee.result.type
    if is_linear(t):
        st.live[vid] = Token(e.span, f"{e.callee}(...)")
    kind = ref_kind(t)
    if e.callee in ("frame.SelfOperand", "frame.CallArg"):
        st.refs[vid] = Ref(RefKind.home, e.span, f"{e.callee}(...)")
    elif kind is not None:
        st.refs[vid] = Ref(kind, e.span, f"{e.callee}(...)")
    ensure(w, st, callee, RESULT_CASE, args, [vid])
    return vid


def field_op(w: Walk, st: State, e: Call, vid: str) -> None:
    """A field load or store, a typed view, a feedback load, a static type
    object or a compare (jit.md §3.2)"""
    lays = w.program.layouts
    args = [value(w, st, a) for a in e.args]
    what = f"{e.callee} {', '.join(expr_text(a) for a in e.args)}"
    if e.callee == rop_layouts.CAST or e.callee == rop_layouts.MEM_PREFETCH:
        return
    if e.callee in rop_layouts.MEM_LOADS:
        use_effect(w, st, Effect.reads, e.span, what)
        return
    if e.callee in rop_layouts.MEM_STORES:
        use_effect(w, st, Effect.writes, e.span, what)
        return
    if e.callee == LOAD_FIELD:
        ref = e.args[1]
        assert isinstance(ref, FieldRef)
        use_effect(w, st, Effect.reads, e.span, what, frozenset((ref.path,)))
        f = lays.field(ref.layout, ref.field)
        t = rop_layouts.access_type(f.kind, ref.index is not None) if f else None
        if t is not None and ref_kind(t) is RefKind.control:
            # A head of the code image: it dies at reentry, as any control value
            st.refs[vid] = Ref(RefKind.control, e.span, what)
        elif t is not None and ref_kind(t) is not None or isinstance(t, LayoutType):
            # A scalar init field of a home-pinned object stays valid while
            # the home lives; any other field load dies at a heap kill.
            obj_ref = st.refs.get(args[0]) if args and args[0] is not None else None
            obj_home = (obj_ref is not None and obj_ref.kind == RefKind.home) or (
                w.macro is not None and args and args[0] is not None
                and args[0] in w.operands and obj_ref is None
            )
            if (f is not None and f.mutability is Mutability.init
                    and not isinstance(f.kind, InlineKind) and obj_home):
                st.refs[vid] = Ref(RefKind.home, e.span, what)
            else:
                st.refs[vid] = Ref(RefKind.interior, e.span, what)
    elif e.callee == INIT_FIELD:
        init_field(w, st, e, args, what)
    elif e.callee == STORE_FIELD:
        ref = e.args[1]
        assert isinstance(ref, FieldRef)
        written = frozenset((ref.path,))
        if args[2] is not None:
            escape(w, st, args[2], e.span, what)
        set_action(w, st, e.span, what, adaptation=False)
        use_effect(w, st, Effect.writes, e.span, what, written)
        v = args[2]
        if v is not None and (v in st.live or v in st.gone):
            take(w, st, v, e.span, what)
            # An owner word's old owner comes back to the writer
            st.live[vid] = Token(e.span, f"the old owner of {ref.path}")
        elif isinstance(e.args[2], Nat):
            # 0 empties an optional owner word, whose old owner comes back
            st.live[vid] = Token(e.span, f"the old owner of {ref.path}")
        kill(w, st, frozenset({Effect.writes}), e.span, what, written)
    elif e.callee == AS:
        src = args[0]
        target = e.args[1]
        assert isinstance(target, Name)
        lay = lays.by_name.get(target.name)
        if src is not None:
            st.alias[vid] = src
            if src in st.refs:
                st.refs[vid] = st.refs[src]
            if src in st.dead:
                st.dead[vid] = st.dead[src]
            if lay is not None and (lay.exact is not None or lay.view is not None):
                # The exact type proves the layout, and so does its view
                # fact, which also admits subtypes laid out as the struct
                needs = ([FactT(rop_facts.IS_EXACT, lay.exact, (st.canonical(src),))]
                         if lay.exact is not None else [])
                if lay.view is not None:
                    needs.append(FactT(lay.view, None, (st.canonical(src),)))
                if not any(st.has(need) for need in needs):
                    shown = " or ".join(fact_text(n.fact, n.type_arg, (expr_text(e.args[0]),))
                                        for n in needs)
                    w.report(e.span, Rule.facts, f"{what} requires {shown}, which no "
                             "dominating fact proves")
    elif e.callee in rop_layouts.SLOT_VIEWS:
        view = rop_layouts.SLOT_VIEWS[e.callee]
        use_effect(w, st, Effect.reads, e.span, what, frozenset((rop_layouts.SLOT_ALIAS,)))
        # A borrow of the word in the slot: it dies at any heap kill
        st.refs[vid] = Ref(RefKind.interior, e.span, what)
        if None not in args:
            roles = {"o": st.canonical(args[0]), "r": st.canonical(args[1])}
            shown = {"o": expr_text(e.args[0]), "r": expr_text(e.args[1])}
            for fact, subjects in view.admits:
                if not st.has(FactT(fact, None, tuple(roles[s] for s in subjects))):
                    text = fact_text(fact, None, (shown[s] for s in subjects))
                    w.report(e.span, Rule.facts, f"{what} requires {text}, which no "
                             "dominating fact proves")
    elif e.callee == INLINE_VALUES:
        use_effect(w, st, Effect.reads, e.span, what, VIEW_READS)
        # A pointer into the object: it dies at any heap kill
        st.refs[vid] = Ref(RefKind.interior, e.span, what)
        if args[0] is not None and recipe_of(st, st.canonical(args[0]),
                                             rop_facts.VALUES_RECIPE) is None:
            w.report(e.span, Rule.facts, f"{what} requires obj.TypeIs({expr_text(e.args[0])}, "
                     "r) and fb.ValuesRecipe(r) of one recipe r, which no dominating fact "
                     "proves")
    elif e.callee in rop_layouts.SLOT_STORES:
        store = rop_layouts.SLOT_STORES[e.callee]
        written = frozenset((rop_layouts.SLOT_ALIAS,))
        if None not in args[:2]:
            roles = {"o": st.canonical(args[0]), "r": st.canonical(args[1])}
            shown = {"o": expr_text(e.args[0]), "r": expr_text(e.args[1])}
            for fact, subjects in store.admits:
                if not st.has(FactT(fact, None, tuple(roles[s] for s in subjects))):
                    text = fact_text(fact, None, (shown[s] for s in subjects))
                    w.report(e.span, Rule.facts, f"{what} requires {text}, which no "
                             "dominating fact proves")
        if args[2] is not None:
            escape(w, st, args[2], e.span, what)
        set_action(w, st, e.span, what, adaptation=False)
        use_effect(w, st, Effect.writes, e.span, what, written)
        v = args[2]
        if v is not None and (v in st.live or v in st.gone):
            take(w, st, v, e.span, what)
        if not isinstance(store.result, ScalarType):
            # The slot's old owner, if any, comes back to the writer
            st.live[vid] = Token(e.span, f"the old owner of the slot at {expr_text(e.args[1])}")
        kill(w, st, frozenset({Effect.writes}), e.span, what, written)
    elif e.callee in (rop_layouts.UNICODE_ENTRY, rop_layouts.GENERAL_ENTRY):
        use_effect(w, st, Effect.reads, e.span, what, ENTRY_READS)
        # A pointer into the keys: it dies at any heap kill
        st.refs[vid] = Ref(RefKind.interior, e.span, what)
        if None not in args:
            k, i = (st.canonical(a) for a in args)
            shown = [expr_text(a) for a in e.args]
            needs = ((FactT(rop_facts.UNICODE_KEYS, None, (k,)),
                      FactT(rop_facts.ENTRY_IN, None, (k, i)))
                     if e.callee == rop_layouts.UNICODE_ENTRY
                     else (FactT(rop_facts.ENTRY_IN, None, (k, i)),))
            for need in needs:
                if not st.has(need):
                    text = fact_text(need.fact, None, shown[:len(need.subjects)])
                    w.report(e.span, Rule.facts, f"{what} requires {text}, which no "
                             "dominating fact proves")
    elif e.callee == rop_layouts.MANAGED_DICT:
        use_effect(w, st, Effect.reads, e.span, what,
                   frozenset((rop_layouts.SLOT_ALIAS, "Object.type")))
        # A borrow of the dictionary the pointer holds: it dies at any heap kill
        st.refs[vid] = Ref(RefKind.interior, e.span, what)
        # A type with inline values has a managed dictionary
        # (Py_TPFLAGS_INLINE_VALUES implies Py_TPFLAGS_MANAGED_DICT)
        if args[0] is not None and all(recipe_of(st, st.canonical(args[0]), f) is None
                                       for f in (rop_facts.MANAGED_DICT_RECIPE,
                                                 rop_facts.VALUES_RECIPE)):
            w.report(e.span, Rule.facts, f"{what} requires obj.TypeIs({expr_text(e.args[0])}, "
                     "r) and fb.ManagedDictRecipe(r) or fb.ValuesRecipe(r) of one recipe r, "
                     "which no dominating fact proves")
    elif e.callee == FB_LOAD:
        t = name_type(w, e.args[0].name) if isinstance(e.args[0], Name) else None
        lay = lays.of_schema_type(t) if isinstance(t, SchemaType) else None
        f = lays.field(lay.name, e.args[1].name) if lay and isinstance(e.args[1], Name) else None
        if f is not None and isinstance(f.kind, GuardedKind):
            # A guarded word: alive while the guards that admitted the recipe
            # hold, which reentry may undo
            st.refs[vid] = Ref(RefKind.control, e.span, what)
        if args[0] is not None and args[0] in w.fb and isinstance(e.args[1], Name):
            w.feedback.append((AccessMode.read, f"entry.{e.args[1].name}", e.span, what))


def name_type(w: Walk, name: str) -> Type | None:
    """The declared type of a value: a let's, a block parameter's or a
    macro parameter's"""
    if name in w.lets:
        return w.lets[name].type
    for b in w.blocks.values():
        for p in b.params:
            if p.name == name:
                return p.type
    if w.macro is not None:
        for p in w.macro.params:
            if p.name == name:
                return p.type
    return w.operands.get(name)


# What obj.InlineValues reads: the object's type and its basic size
VIEW_READS = frozenset(("Object.type", "Type.basicsize"))


# What obj.UnicodeEntry reads: the size of the index table before the entries
ENTRY_READS = frozenset(("DictKeys.index_bytes",))


def recipe_of(st: State, o: str, evidence: str) -> str | None:
    """A recipe r with obj.TypeIs(o, r) and evidence(r): a type version of o
    recorded on a type that the evidence fact describes (fb.ValuesRecipe,
    fb.ManagedDictRecipe)"""
    for f in st.facts:
        if (f.fact == rop_facts.TYPE_IS and f.subjects[0] == o
                and st.has(FactT(evidence, None, (f.subjects[1],)))):
            return f.subjects[1]
    return None


# Allocations (jit.md §3.3)

def frame_allocate(w: Walk, st: State, e: Call, vid: str) -> None:
    """`frame.Allocate %t, %n`: the frame of the callee whose slot count n
    is, on the arena of t, where a dominating frame.Space(t, fb) proved the
    room for that callee's frame; no failure edge.  It writes the arena's
    bounds and leaves an unescaped frame."""
    t, _ = (value(w, st, a) for a in e.args)
    what = f"{e.callee} {', '.join(expr_text(a) for a in e.args)}"
    fb = callee_entry(w, e.args[1], set())
    if fb is None:
        w.report(e.span, Rule.allocation, f"{what}: {expr_text(e.args[1])} is not the "
                 "nslots of a call entry's callee (obj.LoadField of fb.Load %fb, callee)")
    elif t is not None and not st.has(FactT(rop_facts.HAS_SPACE, None,
                                             (st.canonical(t), st.canonical(fb)))):
        shown = fact_text(rop_facts.HAS_SPACE, None, (expr_text(e.args[0]), str(fb)))
        w.report(e.span, Rule.facts, f"{what} requires {shown}, which no dominating fact "
                 "proves")
    written = ARENA_BOUNDS
    set_action(w, st, e.span, what, adaptation=False)
    use_effect(w, st, Effect.writes, e.span, what, written)
    kill(w, st, frozenset({Effect.writes}), e.span, what, written)
    st.live[vid] = Token(e.span, what)
    st.fresh[vid] = Fresh("Frame", e.span, what)


CALLEE_SLOTS = "Callee.nslots"
ARENA_BOUNDS = frozenset(("Thread.datastack_top", "Thread.datastack_limit"))
# A frame's homes are its slots: a move out of a home writes them
HOME_SLOTS = frozenset(("Frame.slots",))


def callee_entry(w: Walk, e: Operand | Call, seen: set[str]) -> str | None:
    """The call entry fb when e is `obj.LoadField (fb.Load %fb, callee),
    Callee.nslots`, followed through lets"""
    if isinstance(e, Name):
        let = w.lets.get(e.name)
        if let is None or e.name in seen:
            return None
        seen.add(e.name)
        return callee_entry(w, let.value, seen)
    if not (isinstance(e, Call) and e.callee == LOAD_FIELD
            and isinstance(e.args[1], FieldRef) and e.args[1].path == CALLEE_SLOTS):
        return None
    base = e.args[0]
    while isinstance(base, Name) and base.name in w.lets:
        base = w.lets[base.name].value
    if (isinstance(base, Call) and base.callee == FB_LOAD and isinstance(base.args[0], Name)
            and isinstance(base.args[1], Name) and base.args[1].name == "callee"):
        return base.args[0].name
    return None


def init_field(w: Walk, st: State, e: Call, args: list[str | None], what: str) -> None:
    """`obj.InitField %o, L.f, %v`: a store into an allocation that no one
    else sees, which holds nothing yet: no old value, no effect, no kill.
    An owner initialiser moves into the field; an unescaped one escapes."""
    o, v = args[0], args[2]
    o = None if o is None else st.canonical(o)
    ref = e.args[1]
    assert isinstance(ref, FieldRef)
    if o is None or o not in st.fresh:
        w.report(e.span, Rule.allocation, f"{what}: {expr_text(e.args[0])} is not an "
                 "unescaped allocation")
    elif ref.index is None:
        set_inits(w, st, o, (ref.path,), e.span, what)
    if v is None:
        return
    f = w.program.layouts.field(ref.layout, ref.field)
    kind = rop_layouts.element_kind(f.kind, ref.index is not None) if f else None
    if kind is not None and rop_layouts.init_type(kind) == HandleType(Handle.O):
        take(w, st, v, e.span, what)
    escape(w, st, v, e.span, what)


def set_inits(w: Walk, st: State, vid: str, paths: Iterable[str], span: SrcSpan,
              what: str) -> None:
    fr = st.fresh[vid]
    lays = w.program.layouts
    mine = frozenset(f"{a}.{p.partition('.')[2]}" for p in paths
                     for a in lays.ancestors(fr.layout) if p.partition(".")[0] == a)
    for p in sorted(mine & fr.inits):
        w.report(span, Rule.allocation, f"{what}: {p} of {display(vid)} (made by "
                 f"{fr.what} at {fr.span}) is already set")
    st.fresh[vid] = replace(fr, inits=fr.inits | mine)


def escape(w: Walk, st: State, vid: str, span: SrcSpan, how: str) -> None:
    """An unescaped allocation leaves the definition's sight: every init
    field it needs is set; a typed view of it (obj.As) is it"""
    fr = st.fresh.pop(st.canonical(vid), None)
    if fr is None:
        return
    lays = w.program.layouts
    missing = [p for p in rop_layouts.required_inits(lays, fr.layout) if p not in fr.inits]
    if missing:
        w.report(span, Rule.allocation, f"{how}: {display(vid)} (made by {fr.what} at "
                 f"{fr.span}) escapes with {', '.join(missing)} unset")


def copy_facts(w: Walk, st: State, src: str | None, dst: str, heap: bool = True) -> None:
    """The facts of src's value hold for dst; without `heap`, only those
    that no write kills (they read no field)"""
    if src is None:
        return
    canon = st.canonical(src)
    for f in list(st.facts):
        if f.subjects == (canon,) and (heap or survives(w, f, None)):
            st.facts.add(FactT(f.fact, f.type_arg, (dst,)))


def add_fact(w: Walk, st: State, f: FactT) -> None:
    st.facts |= implied(w.program.layouts.facts, f)
    if (f.fact == rop_facts.IS_EXACT
            and f.type_arg in (BuiltinType.builtin_function, BuiltinType.method_descriptor)
            and len(f.subjects) == 1
            and "call.NativeTarget" in w.program.layouts.facts):
        st.facts.add(FactT("call.NativeTarget", None, f.subjects))
    cursor = indexed_cursor(w, f)
    if cursor is not None:
        for fact in (rop_facts.PRESENT, rop_facts.IS_TAGGED_INDEX):
            st.facts |= implied(w.program.layouts.facts, FactT(fact, None, (cursor,)))


def indexed_cursor(w: Walk, f: FactT) -> str | None:
    """The cursor of a home group that the open's guarantee makes a present
    tagged index once its receiver is exactly one of the group's indexed
    types (rop_catalog.INDEXED_RECEIVERS)"""
    if f.fact != rop_facts.IS_EXACT or f.type_arg is None or len(f.subjects) != 1:
        return None
    group, _, part = f.subjects[0].rpartition(".")
    t = w.operands.get(group)
    if part != "receiver" or not isinstance(t, HandleType):
        return None
    if f.type_arg.name not in INDEXED_RECEIVERS.get(t.handle, ()):
        return None
    return f"{group}.cursor"


def set_action(w: Walk, st: State, span: SrcSpan, what: str, adaptation: bool) -> None:
    reach_point(w, st, NO_POINT)
    if st.action is None:
        st.action = (span, what)
    if not adaptation and st.commit is None:
        st.commit = (span, what)


def use_effect(w: Walk, st: State, e: Effect, span: SrcSpan, what: str,
               fields: frozenset[str] | None = None, nodrain: bool = False) -> None:
    w.effects.append((e, fields, span, what, nodrain))


def survives(w: Walk, f: FactT, written: frozenset[str] | None) -> bool:
    """Whether a fact survives a write of the alias classes `written`
    (None: every field): unless the write meets the fields its definitions
    read"""
    return not rop_layouts.meets(written, w.kills_of(f.fact))


def kill(w: Walk, st: State, effects: frozenset[Effect], span: SrcSpan, what: str,
         written: frozenset[str] | None = None, drains: bool = False) -> None:
    """Interior borrows die at a heap kill, and facts at a write of the
    fields they are defined over (`written`: the alias classes of a
    `writes`, None for every field; reentry writes every field); computed
    control values and the facts of values left in homes die at reentry,
    and at a release that may drain the finalizer queue (`drains`), which
    runs Python; borrows of a home die when the frame is left.  A borrow of
    a home that survives reentry keeps the value facts of what it read,
    apart from the home, which may now hold another value."""
    killing = {e.value for e in effects & KILLS}
    if drains:
        killing.add("releases, which may drain")
    if not killing:
        return
    why = (span, f"{what} ({', '.join(sorted(killing))})")
    reentry = bool(effects & REENTRY) or drains
    homes = {h.removesuffix("/dst") for h in st.homes}
    if reentry and not effects & HOME_KILLS:
        for n, ref in st.refs.items():
            if ref.kind != RefKind.home or n in st.dead or n not in st.alias:
                continue
            canon = st.canonical(n)
            if canon in homes:
                del st.alias[n]
                copy_facts(w, st, canon, n, heap=False)
    if reentry:
        written = None
    def alive(f: FactT) -> bool:
        return survives(w, f, written) and not (reentry and any(s in homes for s in f.subjects))
    st.facts = {f for f in st.facts if alive(f)}
    st.tests = {t: frozenset(f for f in fs if alive(f)) for t, fs in st.tests.items()}
    st.false_tests = {t: frozenset(f for f in fs if alive(f))
                      for t, fs in st.false_tests.items()}
    for n, ref in st.refs.items():
        if n in st.dead:
            continue
        if (ref.kind == RefKind.interior
                or (ref.kind == RefKind.home and effects & HOME_KILLS)
                or (ref.kind == RefKind.control and reentry)):
            st.dead[n] = why


def apply_call(w: Walk, st: State, callee: Callee, exprs: tuple[Operand, ...],
               args: list[str | None], span: SrcSpan) -> None:
    """A call of a row or macro at its declaration: its requires, the
    borrows it crosses, its parameter modes, its effects, feedback and
    kills."""
    c = callee.contract
    what = callee.name
    params = {p.name: (p, a) for p, a in zip(callee.params, args)}
    for p, e in zip(callee.params, exprs):
        if p.type == HandleType(Handle.Src):
            require_present(w, st, e, span, what)
    for f in c.requires:
        subjects = tuple(st.canonical(params[s][1] or "?") if s in params else s
                         for s in f.subjects)
        if not st.has(FactT(f.fact, f.type_arg, subjects)):
            if (f.fact == rop_facts.PRESENT and len(f.subjects) == 1
                    and f.subjects[0] in params
                    and arg_is_statically_present(w, st, params[f.subjects[0]][1])):
                continue
            shown = fact_text(f.fact, f.type_arg, (
                expr_text(exprs[list(params).index(s)]) if s in params else s
                for s in f.subjects))
            w.report(span, Rule.facts, f"{what} requires {shown}, which no "
                     "dominating fact proves")
    effects = c.effect_set
    crossing = []
    for p, a, e in zip(callee.params, args, exprs):
        if a is None or is_linear(p.type):
            continue
        crossing.append(a)
        if isinstance(e, SpanLit):
            crossing += [item.name for item in e.items if isinstance(item, Name)]
    for a in crossing:
        ref = st.refs.get(a)
        if ref is None or a in st.dead:
            continue
        if (ref.kind == RefKind.home and effects & HOME_KILLS) or (
                ref.kind == RefKind.interior and (effects & KILLS or c.drains)):
            killing = sorted(e.value for e in effects & (
                HOME_KILLS if ref.kind == RefKind.home else KILLS | {Effect.releases}))
            w.report(span, Rule.borrow, f"{display(a)} ({ref.kind.value} by {ref.what} "
                     f"at {ref.span}) crosses {what} ({', '.join(killing)}), which can "
                     "invalidate it; pass an owner")
    for a in args:
        if a is not None and a in st.fresh:
            if c.inits:
                set_inits(w, st, a, c.inits, span, what)
            else:
                escape(w, st, a, span, what)
    for p, a in zip(callee.params, args):
        if a is None or not is_linear(p.type):
            continue
        if p.name in c.borrows:
            if a not in st.live:
                how = st.gone.get(a)
                w.report(span, Rule.ownership, f"{what} borrows {display(a)}, which "
                         f"was consumed by {where(how) if how else 'nothing live'}")
            continue
        take(w, st, a, span, what)
    for p, e in zip(callee.params, exprs):
        if p.name in c.spends:
            items = e.items if isinstance(e, SpanLit) else (e,)
            for item in items:
                if isinstance(item, Name):
                    spend(w, st, item.name, item.span, what)
    for d in sorted(c.effects, key=lambda x: x.effect.value):
        use_effect(w, st, d.effect, span, what, frozenset(d.fields) if d.fields else None,
                   d.nodrain)
    if st.marked is None and (callee.name == MARK_DEPARTURE or (
            isinstance(callee.result, Returns)
            and callee.result.type == HandleType(Handle.DeadFrame))):
        st.marked = (span, what)
    # A bound body that refuses has changed nothing (rop_bind), and a
    # `restartable` extern only updates internal backing storage (leaving
    # observable state unchanged with no exception on failure), so the word
    # may restart cleanly after either.
    if (effects - {Effect.reads}
            and callee.name not in BOUND_OPS.values()
            and not (isinstance(callee, Extern) and callee.restartable)):
        adapt = is_feedback_write(c) and effects <= ADAPTATION
        set_action(w, st, span, what, adaptation=adapt)
    # A feedback argument is the definition's own entry however it was
    # passed (an alias, a block parameter): the type says so, not the name
    if any(isinstance(p.type, SchemaType) and p.type.ctor == SchemaCtor.Fb
           for p in callee.params):
        for acc in c.feedback:
            w.feedback.append((acc.mode, acc.field, span, what))
    kill(w, st, effects, span, what, written_fields(c), c.drains)


def spend(w: Walk, st: State, name: str, span: SrcSpan, what: str) -> None:
    h = st.homes.get(name)
    if h is None:
        return
    if h.state == Home.spent:
        w.report(span, Rule.ownership, f"{what} spends {name}, which {h.what} at "
                 f"{h.span} already spent")
        return
    st.homes[name] = HomeState(Home.spent, span, what)


def ensure(w: Walk, st: State, callee: Callee, case: str, args: list[str | None],
           payload: list[str]) -> None:
    """Add the facts the callee ensures on one case, of its payload and
    arguments."""
    names = {p.name: a for p, a in zip(callee.params, args)}
    cases = result_cases(callee.result)
    for p, vid in zip(cases.get(case, ()), payload):
        names[p.name] = vid
    for ef in callee.contract.ensures:
        if ef.edge != case:
            continue
        subjects = tuple(names.get(s) for s in ef.fact.subjects)
        if any(s is None for s in subjects):
            continue
        add_fact(w, st, FactT(ef.fact.fact, ef.fact.type_arg,
                          tuple(st.canonical(s) for s in subjects if s is not None)))


def condition(w: Walk, st: State, e: Operand) -> tuple[str | None, list[FactT]]:
    """Evaluate a guard or branch condition: the facts its true edge gains,
    those that the test which computed it proves (State.tests)."""
    vid = value(w, st, e)
    if not isinstance(e, Name):
        return vid, []
    return vid, sorted(st.tests.get(e.name, ()), key=FactT.text)


def test_facts(w: Walk, st: State, e: Call) -> frozenset[FactT] | None:
    """The facts a call of a `test` row or macro proves when it is true,
    of the value identities of its arguments; None for any other call"""
    row = w.program.externs.get(e.callee) or w.program.macros.get(e.callee)
    if row is None or not row.test:
        return None
    names = {p.name: arg for p, arg in zip(row.params, e.args)}
    facts = []
    for f in row.test:
        args = [names.get(s) for s in f.subjects]
        if all(isinstance(a, Name) for a in args):
            facts.append(FactT(f.fact, f.type_arg, tuple(st.canonical(a.name) for a in args)))
    return frozenset(facts)


# Statements

def do_guard(w: Walk, st: State, s: Guard) -> None:
    _, facts = condition(w, st, s.cond)
    check_restart(w, st, s.span, f"cf.Check {expr_text(s.cond)}")
    for f in facts:
        add_fact(w, st, f)


def bool_edge_facts(w: Walk, st: State, e: Call, edge: str) -> frozenset[FactT]:
    """The facts a `-> Bool` row or macro ensures on `edge` ('true' or 'false')."""
    row = w.program.externs.get(e.callee) or w.program.macros.get(e.callee)
    if row is None or not row.contract.ensures:
        return frozenset()
    names = {p.name: arg for p, arg in zip(row.params, e.args)}
    facts = []
    for ef in row.contract.ensures:
        if ef.edge != edge:
            continue
        args = [names.get(s) for s in ef.fact.subjects]
        if all(isinstance(a, Name) for a in args):
            facts.append(FactT(ef.fact.fact, ef.fact.type_arg,
                               tuple(st.canonical(a.name) for a in args)))
    return frozenset(facts)


def do_let(w: Walk, st: State, s: Let) -> None:
    if s.name == DISCARD:
        value(w, st, s.value, s.type)
        return
    value(w, st, s.value, s.type, s.name)
    facts = test_facts(w, st, s.value)
    true_ens = bool_edge_facts(w, st, s.value, "true")
    if facts is not None or true_ens:
        st.tests[s.name] = (facts or frozenset()) | true_ens
    false_ens = bool_edge_facts(w, st, s.value, "false")
    if false_ens:
        st.false_tests[s.name] = false_ens


def restart_blocker(st: State) -> str | None:
    """Why the word cannot restart in this state, or None if it can: the
    original operands untouched, no obligation outstanding, nothing
    language-visible done"""
    if st.action is not None:
        return f"follows {where(st.action)}"
    for n, tok in st.live.items():
        if not tok.borrowed and tok.what != "the caller":
            return f"with {n} outstanding (made by {tok.what} at {tok.span})"
    for h, hs in st.homes.items():
        if hs.state not in (Home.intact, Home.untouched, Home.full):
            return f"after {h.removesuffix('/dst')} was {hs.text()}"
    return None


def check_restart(w: Walk, st: State, span: SrcSpan, what: str) -> None:
    """A miss restarts the word in the generic arm"""
    why = restart_blocker(st)
    if why is not None:
        w.report(span, Rule.restart, f"{what} {why}: the word cannot restart")


# Speculation edges (JIT design §3.5)

def label_edge(w: Walk, st: State, key: EdgeKey, e: Edge, op: str) -> None:
    """Label an edge by the state it carries: restartable, or post-action,
    whose paths reach_point follows.  A miss edge must be restartable."""
    if e.target is None:
        check_restart(w, st, e.span, f"edge {e.case} of {op} -> miss")
    resume = Resume.restartable if restart_blocker(st) is None else Resume.post_action
    w.labels[key] = resume
    st.pending = st.pending - {key}
    if resume is Resume.post_action and e.target is not None:
        w.reached.setdefault(key, set())
        st.pending = st.pending | {key}


def reach_point(w: Walk, st: State, point: str | None) -> None:
    """The paths of the pending post-action edges reach a declared point
    (a publish or a raise), or NO_POINT: an action, or an exit without one"""
    for key in st.pending:
        w.reached[key].add(point)
    st.pending = frozenset()


def label_graph(w: Walk, g: Graph) -> Graph:
    """The graph with the walk's label on each edge it reached.  A post-action
    edge has a point when every path from it reaches that one point first."""
    def label(key: EdgeKey, e: Edge) -> Edge:
        resume = w.labels.get(key)
        if resume is None:
            return e
        point = None
        if resume is Resume.post_action:
            reached = w.reached.get(key, set())
            if len(reached) == 1:
                (point,) = reached
        return replace(e, label=EdgeLabel(resume, point))
    return replace(g, blocks=tuple(
        replace(b, term=with_edges(b.term, tuple(label((b.label, i), e)
                                                 for i, e in enumerate(term_edges(b.term)))))
        for b in g.blocks))


def cold_cases(m: Macro) -> dict[str, bool]:
    """Whether each case of a macro is cold by its declaration"""
    if not isinstance(m.result, Cases):
        return {}
    return {c.name: c.freq is Freq.cold for c in m.result.cases}


def cold_exit_kinds(w: Walk) -> dict[str, frozenset[str]]:
    """The blocks from which every path ends in a cold exit (COLD_EXITS),
    or in a macro in a case declared cold, with the kinds of those exits.
    A transfer row's callee performs its exits."""
    succ: dict[str, list[str] | None] = {}
    kinds: dict[str, frozenset[str]] = {}
    for label, b in w.blocks.items():
        t = b.term
        succ[label] = None
        if isinstance(t, Exit):
            if w.macro is not None:
                if cold_cases(w.macro).get(t.kind):
                    kinds[label] = frozenset({f"cold case {t.kind}"})
            elif label not in w.transfers and t.kind in COLD_EXITS:
                kinds[label] = frozenset({t.kind})
        elif isinstance(t, Goto):
            succ[label] = [t.target.label]
        elif isinstance(t, (Branch, CallTerm)) and not (
                isinstance(t, CallTerm) and is_transfer(w.program, t.callee)):
            succ[label] = [e.target.label for e in term_edges(t) if e.target is not None]
            if any(e.target is None for e in term_edges(t)):
                kinds[label] = frozenset({"miss"})
    cold = {label: k for label, k in kinds.items() if not succ[label]}
    changed = True
    while changed:
        changed = False
        for label, ss in succ.items():
            if label in cold or not ss or not all(x in cold for x in ss):
                continue
            cold[label] = frozenset().union(kinds.get(label, frozenset()),
                                            *(cold[x] for x in ss))
            changed = True
    return cold


def check_cold_edges(w: Walk) -> None:
    """Rule speculation: an edge whose every path ends in a cold exit,
    out of a block with a path that does not, is declared cold"""
    cold = cold_exit_kinds(w)
    for label, b in w.blocks.items():
        t = b.term
        if label in cold or (isinstance(t, CallTerm) and is_transfer(w.program, t.callee)):
            continue
        for e in term_edges(t):
            if e.target is None or e.freq is Freq.cold or e.target.label not in cold:
                continue
            op = t.callee if isinstance(t, CallTerm) else "cf.Branch"
            kinds = ", ".join(sorted(cold[e.target.label]))
            w.report(e.span, Rule.speculation, f"edge {e.case} of {op} leads only to cold "
                     f"exits ({kinds}); declare it cold")


def do_publish(w: Walk, st: State, s: Publish) -> None:
    """Evaluate every input, save displaced owners once per home, clear
    spent temporaries, install all results, then discharge the debts in
    order; the point describes the state after."""
    what = f"frame.Publish at py.{s.point}"
    s = replace(s, debts=rop_check.expand_debts(s.debts, w.operands))
    bound: dict[str, str] = {}
    owners: dict[str, str] = {}
    vectors: list[Binding] = []
    vacated: list[str] = []
    for b in s.bindings:
        if b.vector and not b.owners:
            vectors.append(b)
            continue
        if isinstance(b.value, Null):
            vacated.append(b.target)
            continue
        vid = value(w, st, b.value)
        if vid is None:
            continue
        escape(w, st, vid, b.span, f"frame.Publish {{{b.target} = ...}}")
        bound[b.target] = vid
        if vid in owners:
            w.report(b.span, Rule.publish, f"{owners[vid]} and {b.target} both take "
                     f"{display(vid)}: two outputs need two owners")
            continue
        owners[vid] = b.target
    olds = [d.subject for d in s.debts if d.kind == DebtKind.old]
    spents = [d.subject for d in s.debts if d.kind == DebtKind.spent]
    debts = []
    for d in s.debts:
        if d.kind == DebtKind.old and d.subject not in bound and d.subject not in vacated:
            w.report(d.span, Rule.publish, f"old({d.subject}): {d.subject} is not bound "
                     "by this publish")
        if (d.kind, d.subject) in debts and d.kind in (DebtKind.old, DebtKind.spent):
            why = ("one home has one displaced owner" if d.kind == DebtKind.old
                   else "a repeated operand makes one claim on its temporary")
            w.report(d.span, Rule.publish, f"{d.kind.value}({d.subject}) is retired "
                     f"twice: {why}")
            continue
        debts.append((d.kind, d.subject))
    for target in list(bound) + vacated:
        if target not in olds:
            w.report(s.span, Rule.publish, f"{target} is bound but its displaced owner "
                     f"is not retired: add old({target})")
    published = {}
    taken: set[str] = set()
    for target, vid in bound.items():
        published[target] = vid
        if vid not in st.live and vid not in st.gone:
            w.report(s.span, Rule.publish, f"{target} = {display(vid)}: not an owner")
        if vid not in taken:
            taken.add(vid)
            take(w, st, vid, s.span, what)
    vector_sources: set[str] = set()
    for b in vectors:
        source = b.value
        assert isinstance(source, Name)
        check_alive(w, st, source.name, source.span)
        if not b.dup:
            # The paired owners move: the sources leave their homes
            vector_sources.add(source.name)
            spend(w, st, source.name, b.span, what)
    releases: list[str] = []
    for kind, subject in debts:
        span = next(d.span for d in s.debts if (d.kind, d.subject) == (kind, subject))
        if kind == DebtKind.spent:
            h = st.homes.get(subject)
            acquired = h is not None and h.state == Home.acquired
            if subject in vector_sources:
                # The sources past the pairs are closed
                releases.append(f"spent({subject})")
            else:
                spend(w, st, subject, span, what)
                if not acquired:
                    releases.append(f"spent({subject})")
        elif kind == DebtKind.old:
            check_old(w, st, subject, span, what, releases)
            h = st.homes.get(subject)
            if h is not None and h.state == Home.intact:
                # A Local's binding, read as a source, is the displaced owner
                # old() releases: its source half is spent
                spend(w, st, subject, span, what)
        elif kind == DebtKind.owned:
            check_alive(w, st, subject, span)
            take(w, st, subject, span, f"{kind.value}({subject}) in {what}")
            releases.append(f"{kind.value}({subject})")
    reach_point(w, st, s.point)
    set_action(w, st, s.span, what, adaptation=False)
    effects: frozenset[Effect] = frozenset()
    if s.bindings or spents:
        effects |= {Effect.writes}
        use_effect(w, st, Effect.writes, s.span, what, HOME_SLOTS)
    if releases:
        effects |= {Effect.releases}
        use_effect(w, st, Effect.releases, s.span, f"{what} ({', '.join(releases)})")
    values = {}
    for target, vid in published.items():
        tmp = State(facts=set(st.facts), alias=st.alias)
        copy_facts(w, tmp, vid, target, heap=False)
        values[target] = {f for f in tmp.facts if f.subjects == (target,)}
    kill(w, st, effects, s.span, what, drains=bool(releases))
    for target in list(published) + vacated + [b.target for b in vectors]:
        dst = st.homes.get(target + "/dst")
        if dst is not None and dst.state == Home.defined:
            w.report(s.span, Rule.publish, f"{target} is published twice; first by "
                     f"{dst.what} at {dst.span}")
        st.facts = {f for f in st.facts if target not in f.subjects}
        if releases:
            st.exit_facts |= values.get(target, set())
        else:
            st.facts |= values.get(target, set())
        st.homes[target + "/dst"] = HomeState(Home.defined, s.span, what)
    st.points = frozenset({s.point})
    st.published = frozenset(st.homes.items())
    point = w.program.points.get(s.point)
    if point is not None and w.family is not None:
        check_point(w, st, point, s.span, what)


def check_old(w: Walk, st: State, subject: str, span: SrcSpan, what: str,
              releases: list[str]) -> None:
    """old(d) releases d's displaced owner, per home class.  A temporary's
    is vacant by construction.  A destination that may name a local's home
    (a Dst, which a folded store can make a local's) releases a binding
    there, which may run Python: the arm declares `releases on (d)`.  A
    Local operand always releases a binding.  A group's projection is never
    a local's: it displaces an owner only if it is still full, and none if
    it holds a tagged index."""
    t = w.operands.get(subject)
    if t == rop_check.PART:
        h = st.homes.get(subject)
        if (h is not None and h.state == Home.intact
                and not st.has(FactT(rop_facts.IS_TAGGED_INDEX, None, (subject,)))):
            releases.append(f"old({subject})")
        return
    if t is not None and handle_of(t) == Handle.Local:
        releases.append(f"old({subject})")
        use_effect(w, State(), Effect.runs_python, span,
                   f"{what} (old({subject}) closes a local's binding)")
        return
    declared = any(subject in e.on for e in w.contract.effects
                   if e.effect is Effect.releases)
    if not declared:
        w.report(span, Rule.effects, f"{what}: old({subject}) releases the binding "
                 f"{subject} displaces when it names a local's home, which may run "
                 f"Python: declare releases on ({subject})")


def check_entry(w: Walk, st: State, e: Call, recipes: list[str | None]) -> None:
    """candidate(A, r): A reads the entry its installer writes from r, so
    r is the payload of the classifier case A declares (`entry(k)`)."""
    name = e.args[0].name if isinstance(e.args[0], Name) else ""
    arm = w.program.arms.get(name)
    if arm is None or not recipes or recipes[0] is None:
        return
    case = w.origin.get(recipes[0])
    if arm.entry is None:
        w.report(e.span, Rule.entry, f"candidate({name}, {expr_text(e.args[1])}): "
                 f"{name} is installed with a recipe but declares no entry(...)")
    elif case != arm.entry:
        w.report(e.span, Rule.entry, f"candidate({name}, {expr_text(e.args[1])}): "
                 f"{name} reads entry({arm.entry}), but the recipe is "
                 + (f"the payload of case {case}" if case else "not a classifier "
                    "case's payload"))


def _macro_case_is_read_only(program: Program, macro: Macro, case: str) -> bool:
    """Whether every path in `macro` reaching `cf.Exit <case>` executes no
    mutating/reentrant operations (so caller facts and borrows survive on that
    case, e.g. `call.InvokeCValue`'s `fallback` exit when `arg_n > 4`)."""
    if macro.graph is None:
        return False
    blocks = {b.label: b for b in macro.graph.blocks}
    preds: dict[str, list[str]] = {}
    exit_blocks: list[str] = []
    for b in macro.graph.blocks:
        if isinstance(b.term, Exit) and b.term.kind == case:
            exit_blocks.append(b.label)
        for succ in successors(b.term):
            preds.setdefault(succ, []).append(b.label)
    if not exit_blocks:
        return False
    # Walk backwards from every block exiting via `case` to find all blocks
    # that can execute along a path to `case`.
    ancestors: set[str] = set()
    todo = list(exit_blocks)
    while todo:
        lab = todo.pop()
        if lab in ancestors or lab not in blocks:
            continue
        ancestors.add(lab)
        todo.extend(preds.get(lab, ()))
    mutating = {Effect.writes, Effect.runs_python, Effect.releases,
                Effect.polls, Effect.switches_frame}
    for lab in ancestors:
        b = blocks[lab]
        for s in flat_stmts(b.stmts):
            if isinstance(s, Publish):
                return False
            if isinstance(s, Let):
                callee = program.externs.get(s.value.callee) or program.macros.get(s.value.callee)
                if callee is not None and (callee.contract.effect_set & mutating):
                    return False
                if s.value.callee in (rop_check.TAKE, rop_check.EVICT, "own.Close",
                                      rop_layouts.STORE_FIELD, rop_layouts.INIT_FIELD):
                    return False
        if isinstance(b.term, CallTerm):
            callee = program.externs.get(b.term.callee) or program.macros.get(b.term.callee)
            if callee is not None and (callee.contract.effect_set & mutating):
                return False
    return True


def do_status_call(w: Walk, st: State, t: CallTerm, label: str,
                   incoming: dict[str, list[tuple[str, State]]]) -> None:
    callee = w.program.externs.get(t.callee) or w.program.macros.get(t.callee)
    assert callee is not None and isinstance(callee.result, Cases)
    args = [value(w, st, a) for a in t.args]
    homes = dict(st.homes)
    pre_facts = set(st.facts)
    pre_alias = dict(st.alias)
    apply_call(w, st, callee, t.args, args, t.span)
    cases = {c.name: c for c in callee.result.cases}
    for index, edge in enumerate(t.edges):
        case = cases[edge.case]
        out = st.copy()
        if isinstance(callee, Macro) and _macro_case_is_read_only(w.program, callee, edge.case):
            out.facts |= pre_facts
            for k, v in pre_alias.items():
                out.alias.setdefault(k, v)
        if edge.case == ALLOC_FAILED and isinstance(callee, Macro):
            # A spending macro's allocation fails before its first take
            # (macro_exit): its sources are still in their homes
            out.homes.update((n, h) for n, h in homes.items() if n in out.homes)
        payload: list[tuple[str, Type]] = []
        for p in case.params:
            vid = w.temp(edge.span, f"{edge.case}.{p.name}")
            if is_linear(p.type):
                out.live[vid] = Token(edge.span, f"case {edge.case} of {t.callee}")
            kind = ref_kind(p.type)
            if kind is not None:
                out.refs[vid] = Ref(kind, edge.span, f"case {edge.case} of {t.callee}")
            w.origin[vid] = edge.case
            payload.append((vid, p.type))
        ensure(w, out, callee, edge.case, args, [v for v, _ in payload])
        lay = allocated_layout(w.program, t.callee)
        if lay is not None and edge.case == RESULT_CASE:
            (vid, _), = payload
            out.fresh[vid] = Fresh(lay, t.span, f"obj.Allocate {lay}",
                                   rop_layouts.allocator_sets(w.program.layouts, lay))
        label_edge(w, out, (label, index), edge, t.callee)
        if edge.target is not None:
            flow(w, out, edge.target, payload, incoming, label)


def allocated_layout(program: Program, callee: str) -> str | None:
    """The layout whose allocator row callee is (rop_check.add_allocators)"""
    lay = callee.removeprefix("obj.Alloc")
    if callee == lay or lay not in program.layouts.by_name:
        return None
    return lay if rop_check.allocator_name(lay) == callee and (
        program.layouts.by_name[lay].alloc is not None) else None


def do_each(w: Walk, st: State, s: Each) -> None:
    """A bounded loop (jit.md §3.4): the bound is read before the loop, the
    body neither exits (by construction) nor reenters, and its ownership
    balances, so one walk of the body stands for every iteration.  Facts
    the body learns stay in it; its writes kill facts after it."""
    value(w, st, s.lo)
    value(w, st, s.hi)
    check_bound(w, s)
    body = st.copy()
    w.loops += 1
    label, path = w.at
    for j, b in enumerate(s.body):
        if isinstance(b, Let):
            check_no_reentry(w, b)
        w.at = (label, path + (j,))
        record(w, body)
        run_stmt(w, body, b)
    w.at = (label, path)
    w.loops -= 1
    for n, tok in sorted(body.live.items()):
        if n not in st.live:
            w.report(s.span, Rule.each, f"cf.Each %{s.index}: {display(n)} (made by "
                     f"{tok.what} at {tok.span}) is live at the end of the iteration")
    for n in sorted(st.live):
        if n not in body.live and n in body.gone:
            w.report(s.span, Rule.each, f"cf.Each %{s.index}: {display(n)}, made before "
                     f"the loop, is consumed by {where(body.gone[n])}, once per iteration")
    for h, hs in sorted(body.homes.items()):
        if st.homes.get(h) != hs:
            w.report(s.span, Rule.each, f"cf.Each %{s.index}: home {h} is {hs.text()} "
                     "in the body, once per iteration")
    for n, fr in sorted(body.fresh.items()):
        if n in st.fresh and fr.inits != st.fresh[n].inits:
            w.report(s.span, Rule.each, f"cf.Each %{s.index}: "
                     f"{', '.join(sorted(fr.inits - st.fresh[n].inits))} of {display(n)} "
                     "is set in the body, once per iteration")
    st.fresh = body.fresh
    st.live = {n: tok for n, tok in st.live.items() if n in body.live}
    st.gone.update(body.gone)
    st.homes = body.homes
    st.facts &= body.facts
    st.dead.update(body.dead)
    st.action = st.action or body.action
    st.commit = st.commit or body.commit


# A loop bound is read before the loop: from feedback, an init field or an
# immediate, or computed from such values
BOUND_ARITH = frozenset(("arith.Add", "arith.Sub", "arith.Mul", "arith.Shl"))


def check_bound(w: Walk, s: Each) -> None:
    why = unstable_bound(w, s.hi, set())
    if why is not None:
        w.report(s.span, Rule.each, f"cf.Each %{s.index} = {expr_text(s.lo)} to "
                 f"{expr_text(s.hi)}: the bound is {why}; it is read from an init field, "
                 "a feedback field or an immediate")


def unstable_bound(w: Walk, e: Operand | Call, seen: set[str]) -> str | None:
    """Why e may change while the loop runs, or None"""
    if isinstance(e, Nat):
        return None
    if isinstance(e, Name):
        if e.name in seen:
            return None
        seen.add(e.name)
        let = w.lets.get(e.name)
        if let is None:
            return f"{e.name}, which no let defines" if e.name not in w.loop_index \
                else None
        return unstable_bound(w, let.value, seen)
    if isinstance(e, Call):
        if e.callee == FB_LOAD:
            return None
        if e.callee == rop_layouts.CAST:
            return unstable_bound(w, e.args[0], seen)
        if e.callee == LOAD_FIELD:
            ref = e.args[1]
            assert isinstance(ref, FieldRef)
            f = w.program.layouts.field(ref.layout, ref.field)
            if from_feedback(w, e.args[0]):
                # A member of an entry's inline struct: feedback
                return None
            if f is not None and f.mutability is not Mutability.init:
                return f"{ref.path}, a {f.mutability.value} field"
            return None
        if e.callee in BOUND_ARITH:
            for a in e.args:
                why = unstable_bound(w, a, seen)
                if why is not None:
                    return why
            return None
        return f"the result of {e.callee}"
    return f"{expr_text(e)}"


def from_feedback(w: Walk, e: Operand | Call) -> bool:
    while isinstance(e, Name) and e.name in w.lets:
        e = w.lets[e.name].value
    return isinstance(e, Call) and e.callee == FB_LOAD


def check_no_reentry(w: Walk, s: Let) -> None:
    callee = w.program.externs.get(s.value.callee) or w.program.macros.get(s.value.callee)
    if callee is None:
        return
    bad = callee.contract.effect_set & REENTRY
    if callee.contract.drains:
        bad |= {Effect.releases}
    if bad:
        w.report(s.span, Rule.each, f"{s.value.callee} in a cf.Each body: "
                 f"{', '.join(sorted(e.value for e in bad))}; a loop body does not "
                 "reenter")


# Exits

def do_exit(w: Walk, st: State, t: Exit, transfer: bool = False) -> None:
    """An exit; `transfer`: a transfer row's callee performs it, leaving the
    frame for return, redirect and exit, whose homes then die with it."""
    args = [value(w, st, a) for a in t.args]
    for a in args:
        if a is not None:
            escape(w, st, a, t.span, exit_label(t.kind))
    point = t.args[0].name if t.kind in ("raise", "unwind") and isinstance(t.args[0], Name) \
        else NO_POINT
    reach_point(w, st, point)
    if w.macro is not None:
        macro_exit(w, st, t, args)
        return
    assert w.family is not None
    kind = t.kind
    what = exit_label(kind)
    accounted: set[str] = set()
    if kind == "miss":
        check_restart(w, st, t.span, "exit miss")
        return
    if kind == "again":
        ticket = args[0]
        if ticket is not None and ticket not in st.live:
            how = st.gone.get(ticket)
            w.report(t.span, Rule.again, f"exit again({display(ticket)}) has no fresh "
                     f"ticket: {display(ticket)} was consumed by "
                     f"{where(how) if how else 'nothing'}")
        elif ticket is not None:
            take(w, st, ticket, t.span, what)
        if st.commit is not None:
            w.report(t.span, Rule.again, f"exit again follows {where(st.commit)}: the "
                     "ticket is not fresh")
        else:
            check_restart_homes(w, st, t.span, "exit again")
    elif kind in ("raise", "unwind"):
        implicit = w.program.points.get(point or "")
        if implicit is not None and implicit.implicit:
            # A failed allocation: the allocation's effect, not a raise of
            # the arm's
            use_effect(w, st, Effect.allocates, t.span, what)
        else:
            use_effect(w, st, Effect.raises, t.span, what)
        if args[1] is not None:
            take(w, st, args[1], t.span, what)
        point_name = t.args[0].name if isinstance(t.args[0], Name) else ""
        point = w.program.points.get(point_name)
        if point is not None:
            check_point(w, st, point, t.span, f"{kind} at {point_name}")
    elif kind == "enter":
        use_effect(w, st, Effect.switches_frame, t.span, what)
        if args[0] is not None:
            take(w, st, args[0], t.span, what)
        check_enter(w, st, t, args[0])
    elif kind == "return":
        use_effect(w, st, Effect.switches_frame, t.span, what)
        if not transfer:
            check_transfer(w, st, t, kind)
    elif kind in ("yield", "redirect", "exit"):
        if kind == "yield":
            use_effect(w, st, Effect.switches_frame, t.span, what)
        if args[0] is not None:
            tok = take(w, st, args[0], t.span, what)
            if kind == "exit" and tok is not None and tok.source is not None:
                # The owner acquired from the home leaves with the activation
                accounted.add(tok.source)
        p = w.program.points.get(t.resume or "")
        if kind == "yield" and p is not None:
            # The sent value defines P's home when the generator resumes
            check_point(w, st, p, t.span, f"exit yield resume {p.name}", resume=True)
    leaves = transfer and kind in ("redirect", "exit")
    if kind in ("next", "branch", "jump", "redirect", "exit") and not leaves:
        check_completion(w, st, t, what, accounted)
    record_edge(w, st, t)
    if kind in DEPARTING_EXITS:
        check_marked(w, st, t.span, what)
    for n, tok in sorted(st.live.items()):
        if n in accounted or tok.absent:
            continue
        w.report(t.span, Rule.ownership, f"{what} leaves {display(n)} (made by "
                 f"{tok.what} at {tok.span}) unaccounted")
    for ef in w.contract.ensures:
        if ef.edge == kind:
            check_fact(w, st, ef.fact, {}, t.span, f"{what} ensures")


def record_edge(w: Walk, st: State, t: Exit) -> None:
    """The point in force on a normal edge: the last one published (one,
    since check_completion refuses a join of two), or the resume point of an
    enter or yield.  An Out<G> group is defined on every normal edge."""
    edge = EDGE_OF_EXIT.get(t.kind)
    if edge is None:
        return
    if t.kind in ("enter", "yield"):
        names: list[str | None] = [t.resume] if t.resume else []
    else:
        names = list(sorted(st.points)) or [None]
    assert w.family is not None
    for name in names:
        w.exit_points.add((edge, name))
        point = w.program.points.get(name or "")
        defs = set() if point is None else {
            h for n in point.defs for h in rop_check.expand_group(n, w.operands)}
        for group in rop_check.out_groups(w.family.params):
            missing = [h for h in rop_check.expand_group(group, w.operands)
                       if h not in defs]
            if missing:
                at = f"point {name}" if name else "no publish"
                w.report(t.span, Rule.points, f"{exit_label(t.kind)}: {group} is Out, but "
                         f"{at} leaves {', '.join(missing)} undefined")


def check_restart_homes(w: Walk, st: State, span: SrcSpan, what: str) -> None:
    for h, hs in st.homes.items():
        if hs.state not in (Home.intact, Home.untouched, Home.full):
            w.report(span, Rule.again, f"{what} after {h.removesuffix('/dst')} was "
                     f"{hs.text()}: the word cannot restart")
            return


def check_completion(w: Walk, st: State, t: Exit, what: str,
                     leaving: set[str] = frozenset()) -> None:
    """At next, branch, jump, yield, redirect and exit the homes are those
    of the point last published, or untouched if none was.  A next, branch
    or jump takes its pc from that point, so paths that published different
    points must not join before it."""
    if len(st.points) > 1 and t.kind in ("next", "branch", "jump"):
        w.report(t.span, Rule.points, f"{what}: the paths into it published "
                 f"different points ({', '.join(sorted(st.points))}); a joined exit "
                 "needs a fresh checkpoint on each path")
        return
    if st.points:
        if st.published == frozenset(st.homes.items()):
            return
        for name in sorted(st.points):
            point = w.program.points.get(name)
            if point is not None:
                check_point(w, st, point, t.span, f"{what} after frame.Publish at py.{name}")
        return
    for h, hs in st.homes.items():
        if h in leaving:
            continue
        if hs.state not in (Home.intact, Home.untouched, Home.full):
            w.report(t.span, Rule.points, f"{what}: {h.removesuffix('/dst')} is "
                     f"{hs.text()}, but no publish names a point for it")


def check_marked(w: Walk, st: State, span: SrcSpan, what: str) -> None:
    if st.marked is None:
        w.report(span, Rule.control, f"{what} releases the departing frame, whose "
                 f"departure is not marked on this path: call {MARK_DEPARTURE}() first")


def check_enter(w: Walk, st: State, t: Exit, frame: str | None) -> None:
    """`exit enter(c) resume P`: the caller's homes are P's when the child
    returns, except P's definition, which the child's value makes.  It is
    not defined before the transfer.  A generator's frame returns through
    the family's completion, so the enter names it (`complete A`) exactly
    when generator_frame(c) holds, or when P defines no home: a plain
    frame's completion takes the value from the discard slot."""
    p = w.program.points.get(t.resume or "")
    if frame is not None:
        generator = st.has(FactT(rop_facts.GENERATOR_FRAME, None, (st.canonical(frame),)))
        plain_completion = p is not None and not p.defs
        if generator and t.complete is None:
            w.report(t.span, Rule.control, f"exit enter({display(frame)}): the frame is "
                     "a generator's, which returns through a completion: name it "
                     "(resume P complete A)")
        elif not generator and t.complete is not None and not plain_completion:
            w.report(t.span, Rule.control, f"exit enter({display(frame)}) complete "
                     f"{t.complete}: no fact proves generator_frame({display(frame)}), and "
                     f"{t.resume} defines a home")
    if p is None:
        return
    check_point(w, st, p, t.span, f"exit enter resume {p.name}", resume=True)


def check_transfer(w: Walk, st: State, t: Exit, kind: str) -> None:
    """A return names its frame and its owner map: a point with the caller
    frame role published on every path."""
    role = FrameRole.caller
    points = [w.program.points.get(p) for p in sorted(st.points)]
    if not points or any(p is None or p.frame != role for p in points):
        w.report(t.span, Rule.control, f"{exit_label(kind)}: no frame.Publish names the owner map "
                 f"at the transfer (a point of frame role {role.value})")
        return
    for p in points:
        assert p is not None
        check_point(w, st, p, t.span, f"{exit_label(kind)} after frame.Publish at py.{p.name}")


def check_point(w: Walk, st: State, p: Point, span: SrcSpan, what: str,
                resume: bool = False) -> None:
    """The point's keep, spent and defs lists against the homes: a source
    is kept if intact and spent otherwise; a destination is a def if
    published (at a resume point, defined later by the child's return, so
    not yet).  A point carries no owner: one acquired from a home and still
    outstanding is refused."""
    roles: dict[str, str] = {}
    for role, names in (("keep", p.keep), ("spent", p.spent)):
        for n in names:
            for h in rop_check.expand_group(n, w.operands):
                roles[h] = role
    defs = {h for n in p.defs for h in rop_check.expand_group(n, w.operands)}
    for h, hs in sorted(st.homes.items()):
        if h.endswith("/dst"):
            name = h.removesuffix("/dst")
            declared = name in defs
            actual = hs.state == Home.defined
            if resume:
                if actual:
                    w.report(span, Rule.points, f"{what}: {name} is {hs.text()} "
                             f"before the frame resumes there; the resumption defines it")
                continue
            if declared != actual:
                w.report(span, Rule.points, f"{what}: {p.name} "
                         f"{'lists' if declared else 'does not list'} {name} in defs, "
                         f"but {name} is {hs.text()}")
            continue
        holder = [n for n, tok in st.live.items() if tok.source == h]
        if hs.state == Home.acquired and holder:
            w.report(span, Rule.points, f"{what}: {h} is {hs.text()} with "
                     f"{display(holder[0])} outstanding; a point carries no owner, so "
                     "discharge it first")
            continue
        actual = "keep" if hs.state == Home.intact else "spent"
        declared = roles.get(h, "")
        if declared != actual:
            listed = f"lists {h} in {declared}" if declared else f"does not list {h}"
            w.report(span, Rule.points, f"{what}: {p.name} {listed}, but {h} is "
                     f"{hs.text()}")


def check_fact(w: Walk, st: State, f: FactUse, names: Mapping[str, str | None],
               span: SrcSpan, what: str) -> None:
    subjects = []
    for s in f.subjects:
        v = names.get(s, s)
        if v is None:
            return
        subjects.append(st.canonical(v))
    fact = FactT(f.fact, f.type_arg, tuple(subjects))
    if not st.has(fact):
        shown = FactT(f.fact, f.type_arg, f.subjects).text()
        w.report(span, Rule.facts, f"{what} {shown}, which no dominating fact proves")


def macro_exit(w: Walk, st: State, t: Exit, args: list[str | None]) -> None:
    assert w.macro is not None
    case = result_cases(w.macro.result).get(t.kind, ())
    what = exit_label(t.kind)
    for p, a in zip(case, args):
        if a is not None and is_linear(p.type):
            take(w, st, a, t.span, what)
    for n, tok in sorted(st.live.items()):
        if tok.borrowed or tok.absent:
            continue
        w.report(t.span, Rule.ownership, f"{what} leaves {display(n)} (made by "
                 f"{tok.what} at {tok.span}) unaccounted")
    for n in w.contract.borrows:
        if n not in st.live and n in st.gone:
            w.report(t.span, Rule.ownership, f"{what}: borrowed {n} was consumed by "
                     f"{where(st.gone[n])}")
    for h, hs in sorted(st.homes.items()):
        if h in w.contract.spends and t.kind == ALLOC_FAILED:
            # The implicit failure spends nothing: the caller's failure point
            # keeps the sources (derive_alloc_points)
            if hs.state is not Home.intact:
                w.report(t.span, Rule.ownership, f"{what}: {h} is {hs.text()}; a macro "
                         f"that spends({h}) allocates before it takes any of it")
        elif h in w.contract.spends:
            # A dying source the macro took the owner of is spent for its caller
            if hs.state not in (Home.spent, Home.acquired):
                w.report(t.span, Rule.ownership, f"{what}: spends({h}) is declared, "
                         f"but {h} is {hs.text()}")
        elif hs.state == Home.spent:
            w.report(t.span, Rule.ownership, f"{what}: {h} is {hs.text()}, which "
                     "spends() does not declare")
    names = {p.name: a for p, a in zip(case, args)}
    for ef in w.contract.ensures:
        if ef.edge == t.kind:
            check_fact(w, st, ef.fact, names, t.span, f"{what} ensures")


# Coverage

def check_coverage(w: Walk) -> None:
    shown = ", ".join(effect_text(e) for e in w.contract.effects)
    for e, fields, span, what, nodrain in w.effects:
        if not fields_covered(w.contract.effects, e, fields, nodrain):
            on = f" {', '.join(sorted(fields))}" if fields else ""
            drain = (" (a release that may drain the finalizer queue)"
                     if e is Effect.releases and not nodrain else "")
            w.report(span, Rule.effects, f"{what} may {e.value}{on}{drain}, which "
                     f"effects({shown}) does not declare")
    accesses = [(a.mode, a.field) for a in w.contract.feedback]
    fshown = ", ".join(f"{a.mode.value}({a.field})" for a in w.contract.feedback)
    for mode, name, span, what in w.feedback:
        if not feedback_covered(accesses, mode, name):
            w.report(span, Rule.feedback, f"{what} may {mode.value} {name}, which "
                     f"feedback({fshown}) does not declare")


def edge_lines(program: Program) -> list[str]:
    """One line per edge of each cf.Branch and case terminator, by
    definition and block: `Add.Int entry: arith.AddChecked overflow ->
    ^Overflow cold restartable`"""
    lines = []
    tables = (program.macros, program.arms, program.completions)
    for name, d in sorted((n, d) for t in tables for n, d in t.items()):
        if d.graph is None:
            continue
        for b in d.graph.blocks:
            op = (b.term.callee if isinstance(b.term, CallTerm)
                  else "cf.Branch")
            for e in term_edges(b.term):
                target = "miss" if e.target is None else f"^{e.target.label}"
                freq = e.freq.value if e.freq is not None else "unresolved"
                label = e.label.text() if e.label is not None else "unreached"
                implicit = " implicit" if e.case == ALLOC_FAILED else ""
                lines.append(f"{name} {b.label}: {op} {e.case} -> {target} {freq} "
                             f"{label}{implicit}")
    return lines


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("files", nargs="*", type=Path)
    parser.add_argument("--edges", action="store_true",
                        help="print every speculation edge with its frequency and label")
    args = parser.parse_args(argv)
    files = args.files or source_files()
    program = load(files)
    for d in program.diagnostics:
        print(d, file=sys.stderr)
    if args.edges:
        for line in edge_lines(program):
            print(line)
    if not program.diagnostics:
        print(f"{len(program.arms)} arms and "
              f"{sum(m.graph is not None for m in program.macros.values())} macros "
              "verified")
        missing = missing_generic(program)
        if missing:
            print("no generic arm yet: " + ", ".join(missing))
    return 1 if program.diagnostics else 0


if __name__ == "__main__":
    sys.exit(main())
