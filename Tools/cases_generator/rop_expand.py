"""Macro expansion over checked arm graphs.

`flatten` replaces each call of a macro with a graph by that graph, its
names prefixed and its parameters replaced by the call's arguments, so that
a consumer sees only rows.  Each flat block remembers where its statements
come from, so `FlatGraph.facts_at` gives the facts the verifier proved
there: inside an expanded macro, the macro's own (its `requires` and its
body), never the caller's.  The C lowering (rop_cgen), the trace templates
and the reference evaluator consume the flat graph.
"""

import re
from collections.abc import Mapping
from dataclasses import dataclass, field, replace

from rop_catalog import Scalar
from rop_check import ENTER_LINKS, ENTER_LINKS_COMPLETING, Program
from rop_facts import NO_FACTS, GraphFacts, Point, PointFacts
from rop_model import (BRANCH_FALSE, BRANCH_TRUE, Arm, Block, BoolLit, Branch, Build, Call,
                       CallTerm, DISCARD, free_threaded_entry,
                       Each, Edge, Exit, Operand, Freq, Goto, Let, MISS, Macro, Name, Param,
                       Publish, RESULT_CASE, Returns, ScalarType, Stmt, Target, Term, Type,
                       flat_stmts, rename_operand, rename_stmt, rename_term, retarget,
                       successors, term_edges)


# The critical section of a locked macro's use (`locked(p) else CASE`):
# `%held = obj.Lock %p : Bool` before the body, whose false edge leaves
# through CASE, and `obj.Unlock %p : Unit` before each of the body's exits
LOCK, UNLOCK = "obj.Lock", "obj.Unlock"
BOOL_T, UNIT_T = ScalarType(Scalar.Bool), ScalarType(Scalar.Unit)


class Unsupported(Exception):
    """A construct whose lowering a later unit supplies; says which."""


# Macro expansion.  A call of a macro with a graph is replaced by that graph,
# its names prefixed and its parameters replaced by the call's arguments;
# each of its exits becomes a goto to the caller's edge for that case.  The
# lowering then sees only rows.

@dataclass(frozen=True)
class Origin:
    """Where a flat block's statements come from: the facts of the arm's or
    macro's graph, its block there, the index there of the flat block's
    first statement, and the flat name of each of the graph's names"""
    facts: GraphFacts
    label: str
    offset: int = 0
    names: Mapping[str, str] = field(default_factory=dict)
    # The macro instances the statements were expanded from, outermost
    # first: each a macro's name and its instance's prefix (the trace
    # templates' provenance, jit.md 4.4)
    chain: tuple[tuple[str, str], ...] = ()

    def rest(self, split: int) -> "Origin":
        """The origin of the statements after statement `split`"""
        return replace(self, offset=self.offset + split + 1)


@dataclass(frozen=True)
class FlatGraph:
    blocks: Mapping[str, Block]
    types: Mapping[str, Type]
    order: tuple[str, ...]
    # The blocks whose goto replaced a macro's exit through a cold edge of
    # its use: the goto carries the edge's frequency (cold_blocks)
    cold_gotos: frozenset[str] = frozenset()
    origin: Mapping[str, Origin] = field(default_factory=dict)

    def facts_at(self, point: Point) -> PointFacts:
        """The facts the verifier proved before a statement of a flat
        block (its index, then the index in each cf.Each body), in flat
        names"""
        label, path = point
        o = self.origin.get(label)
        if o is None:
            return NO_FACTS
        at = o.facts.at((o.label, (path[0] + o.offset,) + path[1:]))
        return at.renamed(o.names) if o.names else at


def c_name(op: str) -> str:
    """The C identifier part of an operation name: `fb.AdaptBeforeUseAdd` is
    `adapt_before_use_add`"""
    base = op.removesuffix("." + Build.free_threaded.value)
    name = re.sub(r"(?<!^)(?=[A-Z])", "_", base.rsplit(".", 1)[-1]).lower()
    return name if base == op else name + "_ft"


def macro_locals(macro: Macro) -> set[str]:
    """The names a macro's graph defines: block parameters, lets and loop
    indices, which an expansion prefixes"""
    assert macro.graph is not None
    local = {p.name for b in macro.graph.blocks for p in b.params}
    for b in macro.graph.blocks:
        for st in flat_stmts(b.stmts):
            if isinstance(st, Let) and st.name != DISCARD:
                local.add(st.name)
            elif isinstance(st, Each):
                local.add(st.index)
    return local


def macro_for(program: Program, callee: str, build: Build) -> Macro | None:
    """The macro a use of callee expands to in a build: its free-threaded
    body there, if it has one"""
    if build is Build.free_threaded:
        m = program.macros.get(free_threaded_entry(callee))
        if m is not None:
            return m
    return program.macros.get(callee)


def value_macro(program: Program, e: Call, build: Build = Build.gil) -> Macro | None:
    """The `-> T` macro with a graph that an operation calls"""
    m = macro_for(program, e.callee, build)
    if m is None or m.graph is None or not isinstance(m.result, Returns):
        return None
    return m


@dataclass
class Instance:
    """One expansion of a macro: its prefix, and the operand that each of
    its names stands for in the caller (a parameter its argument, a local
    name the prefixed name)"""
    macro: Macro
    prefix: str
    names: dict[str, Operand]

    def label(self, label: str) -> str:
        return self.prefix + label

    def stmt(self, st: Stmt) -> Stmt:
        return rename_stmt(st, self.names, lambda n: self.prefix + n)

    def origin(self, program: Program, label: str,
               chain: tuple[tuple[str, str], ...] = ()) -> Origin:
        names = {n: op.name for n, op in self.names.items() if isinstance(op, Name)}
        return Origin(program.facts.get(self.macro.name, NO_GRAPH_FACTS), label, 0, names,
                      chain + ((self.macro.name, self.prefix),))

    def term(self, t: Term) -> Term:
        """A terminator other than an exit, its targets the instance's"""
        t = rename_term(t, self.names)
        if isinstance(t, Goto):
            return replace(t, target=replace(t.target, label=self.label(t.target.label)))
        return retarget(t, lambda x: replace(x, label=self.label(x.label)))


def instantiate(program: Program, macro: Macro, call: Call, types: dict[str, Type],
                instance: int) -> Instance:
    """Bind a use of a macro: its parameters to the call's operands, its
    names to prefixed ones, whose types join the flat graph's"""
    prefix = f"{c_name(macro.name)}{instance}_"
    local = macro_locals(macro)
    info = program.graphs[macro.name]
    names: dict[str, Operand] = {n: Name(prefix + n) for n in local}
    names.update(zip((p.name for p in macro.params), call.args))
    for n in local:
        types[prefix + n] = info.types[n]
    return Instance(macro, prefix, names)


NO_GRAPH_FACTS = GraphFacts({})


# The enter's links (lib/thread.rop): the home index of the resume point's
# definition and the budget left, which the flat graph names
ENTER_SLOT, ENTER_LEFT = "enter_slot", "enter_left"
U16_T, I32_T = ScalarType(Scalar.U16), ScalarType(Scalar.I32)


def enter_links(program: Program, blocks: dict[str, Block], types: dict[str, Type]) -> None:
    """Every `frame.Enter %c resume P` runs frame.EnterLinks first: the
    caller's return slot (P's one definition) and return head, the thread's
    frame and the callee's unit of the budget, stated once in the .rop.  The
    exit's own binding (ROP_ENTER, EXIT_ENTER) adds only control.  An enter
    that names a completion and whose point defines no home
    (`resume P complete A`, a plain frame) runs frame.EnterLinksCompleting
    instead: the value goes to the caller's discard slot and the caller goes
    on at the static word that runs A."""
    for label, b in list(blocks.items()):
        t = b.term
        if not (isinstance(t, Exit) and t.kind == "enter"):
            continue
        defs = program.points[t.resume].defs if t.resume else ()
        completing = t.complete is not None and not defs
        if len(defs) != 1 and not completing:
            raise Unsupported(f"{label}: an enter whose resume point defines no home")
        types[ENTER_SLOT] = U16_T
        types[ENTER_LEFT] = I32_T
        if completing:
            links = (Let(ENTER_SLOT, U16_T, Call("frame.DiscardSlot", (), t.span), t.span),
                     Let(ENTER_LEFT, I32_T, Call(ENTER_LINKS_COMPLETING, (
                         Name("thread"), Name("frame"), t.args[0], Name(ENTER_SLOT)),
                         t.span), t.span))
        else:
            links = (Let(ENTER_SLOT, U16_T, Call("frame.Slot", (Name(defs[0]),), t.span),
                         t.span),
                     Let(ENTER_LEFT, I32_T, Call(ENTER_LINKS, (
                         Name("thread"), Name("frame"), t.args[0], Name(ENTER_SLOT),
                         Name("next_head")), t.span), t.span))
        blocks[label] = replace(b, stmts=b.stmts + links)


def flatten(program: Program, arm: Arm | Macro, build: Build = Build.gil) -> FlatGraph:
    blocks: dict[str, Block] = {b.label: b for b in arm.graph.blocks}
    types: dict[str, Type] = dict(program.graphs[arm.name].types)
    enter_links(program, blocks, types)
    facts = program.facts.get(arm.name, NO_GRAPH_FACTS)
    origin = {label: Origin(facts, label) for label in blocks}
    work = list(blocks)
    instances = 0
    cold_gotos: set[str] = set()
    while work:
        label = work.pop()
        block = blocks[label]
        split = next((i for i, st in enumerate(block.stmts) if isinstance(st, Let)
                      and value_macro(program, st.value, build) is not None), None)
        if split is not None:
            instances += 1
            expand_value_macro(program, blocks, types, origin, work, label, split, instances,
                               build)
            continue
        term = block.term
        macro = macro_for(program, term.callee, build) if isinstance(term, CallTerm) else None
        if macro is None or macro.graph is None:
            continue
        instances += 1
        inst = instantiate(program, macro, Call(term.callee, term.args, term.span), types,
                           instances)
        edges = {e.case: e for e in term.edges}
        lock = None if macro.locked is None else inst.names[macro.locked.param]
        for mb in macro.graph.blocks:
            stmts = []
            for st in mb.stmts:
                if isinstance(st, Publish):
                    raise Unsupported(f"{macro.name}: frame.Publish in a macro")
                stmts.append(inst.stmt(st))
            t = mb.term
            if isinstance(t, Exit) and lock is not None:
                stmts.append(Let(DISCARD, UNIT_T, Call(UNLOCK, (lock,))))
            if isinstance(t, Exit):
                payload = tuple(rename_operand(a, inst.names) for a in t.args)
                out = edges[t.kind]
                if out.target is None:
                    new = Exit(MISS, ())
                else:
                    new = Goto(Target(out.target.label, payload + out.target.args))
                    if out.freq is Freq.cold:
                        cold_gotos.add(inst.label(mb.label))
            elif isinstance(t, (Goto, Branch, CallTerm)):
                new = inst.term(t)
            else:
                raise Unsupported(f"{macro.name}: {type(t).__name__} in a macro")
            params = tuple(Param(inst.label(p.name), p.type) for p in mb.params)
            blocks[inst.label(mb.label)] = Block(inst.label(mb.label), params, tuple(stmts),
                                                 new)
            origin[inst.label(mb.label)] = inst.origin(program, mb.label, origin[label].chain)
            work.append(inst.label(mb.label))
        start = inst.label("entry")
        if lock is not None:
            # The lock block: a lock not taken leaves through the else case
            # with nothing done
            busy = edges[macro.locked.busy]
            held = inst.label("held")
            types[held] = BOOL_T
            start = inst.label("lock")
            blocks[start] = Block(start, (), (
                Let(held, BOOL_T, Call(LOCK, (lock,))),), Branch(
                Name(held), Edge(BRANCH_TRUE, Target(inst.label("entry"), ()), freq=Freq.normal),
                replace(busy, case=BRANCH_FALSE, freq=Freq.cold)))
            work.append(start)
        blocks[label] = Block(label, block.params, block.stmts,
                              Goto(Target(start, ())), block.span, block.outline)
    fold_constant_tests(program, blocks, types)
    post = postorder(blocks)
    for label in set(blocks) - set(post):
        del blocks[label]
    return FlatGraph(blocks, types, tuple(reversed(post)), frozenset(cold_gotos), origin)


def postorder(blocks: Mapping[str, Block]) -> list[str]:
    """The blocks reached from the entry, each after its successors"""
    seen: set[str] = set()
    post: list[str] = []

    def visit(label: str) -> None:
        if label in seen:
            return
        seen.add(label)
        for nxt in successors(blocks[label].term):
            visit(nxt)
        post.append(label)

    visit("entry")
    return post


# Folding on constants.  An arm of a member set has its operand replaced by
# the member, and a macro's parameters are its call's arguments, so a
# cf.Match on an operator (rop_check.desugar_matches) is a chain of
# `arith.Eq` on two enum members.  Each such test settles its branch, and a
# block parameter that every edge reaching it passes the same member becomes
# that member (a `-> T` macro's result, as arith.RelationOf's), until
# nothing changes.  A specialized arm then holds only its member's path.

class _Uses(dict):
    """A renaming that records the names it is asked for: the uses"""
    def __init__(self) -> None:
        super().__init__()
        self.seen: set[str] = set()

    def get(self, key, default=None):
        self.seen.add(key)
        return default


def member_constant(program: Program, types: Mapping[str, Type], e: Operand) -> str | None:
    """The bare member that e names, when it is an enum member, not a value"""
    if not isinstance(e, Name) or e.name in types:
        return None
    enum, _, member = e.name.rpartition(".")
    if any(member in d.members and enum in ("", d.name) for d in program.enums.values()):
        return member
    return None


def settled(program: Program, types: Mapping[str, Type], tests: Mapping[str, Call],
            cond: Operand) -> bool | None:
    """The value of a branch's condition, when constants settle it"""
    if isinstance(cond, BoolLit):
        return cond.value
    test = tests.get(cond.name) if isinstance(cond, Name) else None
    if test is None or test.callee not in ("arith.Eq", "arith.Ne"):
        return None
    a, b = (member_constant(program, types, x) for x in test.args)
    if a is None or b is None:
        return None
    # rop_check typed both operands as one enum: equal members are equal names
    return (a == b) == (test.callee == "arith.Eq")


def uses_of(blocks: Mapping[str, Block]) -> set[str]:
    uses = _Uses()
    for b in blocks.values():
        for st in b.stmts:
            rename_stmt(st, uses)
        rename_term(b.term, uses)
    return uses.seen


def fold_constant_tests(program: Program, blocks: dict[str, Block],
                        types: Mapping[str, Type]) -> None:
    while True:
        changed = False
        tests = {st.name: st.value for b in blocks.values() for st in b.stmts
                 if isinstance(st, Let)}
        for label, b in list(blocks.items()):
            t = b.term
            if not isinstance(t, Branch):
                continue
            value = settled(program, types, tests, t.cond)
            if value is None:
                continue
            edge = t.if_true if value else t.if_false
            new: Term = (Goto(edge.target, t.span, t.comments) if edge.target is not None
                         else Exit(MISS, (), t.span))
            blocks[label] = replace(b, term=new)
            changed = True
        # The settled test, when it is the block's last statement and has no
        # other use, goes (a statement's facts are by its index: the last
        # one's going moves no other's)
        uses = uses_of(blocks)
        for label, b in list(blocks.items()):
            last = b.stmts[-1] if b.stmts else None
            if (isinstance(last, Let) and last.name not in uses
                    and last.value.callee in ("arith.Eq", "arith.Ne")
                    and all(member_constant(program, types, x) is not None
                            for x in last.value.args)):
                blocks[label] = replace(b, stmts=b.stmts[:-1])
        if propagate_constant_params(program, blocks, types):
            changed = True
        if not changed:
            return


def propagate_constant_params(program: Program, blocks: dict[str, Block],
                              types: Mapping[str, Type]) -> bool:
    """Replace each block parameter that every reachable edge into its block
    passes one enum member by that member; the parameter and its arguments
    go"""
    live = set(postorder(blocks))
    incoming: dict[str, list[Target]] = {}
    for label in live:
        t = blocks[label].term
        targets = ([t.target] if isinstance(t, Goto)
                   else [e.target for e in term_edges(t) if e.target is not None])
        for x in targets:
            incoming.setdefault(x.label, []).append(x)
    names: dict[str, Operand] = {}
    drop: dict[str, set[int]] = {}
    for label in live:
        b = blocks[label]
        ins = incoming.get(label, [])
        if label == "entry" or not ins:
            continue
        # A case edge's payload comes before its target's arguments: the
        # parameters past the payload are the arguments
        for i, p in enumerate(b.params):
            at = [i - (len(b.params) - len(x.args)) for x in ins]
            if min(at) < 0:
                continue
            values = {member_constant(program, types, x.args[j]) for x, j in zip(ins, at)}
            if len(values) != 1 or None in values:
                continue
            names[p.name] = ins[0].args[at[0]]
            drop.setdefault(label, set()).add(i)
    if not names:
        return False

    def cut(x: Target) -> Target:
        gone = drop.get(x.label)
        if not gone:
            return x
        skip = len(blocks[x.label].params) - len(x.args)
        return replace(x, args=tuple(a for i, a in enumerate(x.args) if i + skip not in gone))

    for label, b in list(blocks.items()):
        t = rename_term(b.term, names)
        t = replace(t, target=cut(t.target)) if isinstance(t, Goto) else retarget(t, cut)
        gone = drop.get(label, set())
        blocks[label] = replace(
            b, params=tuple(p for i, p in enumerate(b.params) if i not in gone),
            stmts=tuple(rename_stmt(st, names) for st in b.stmts), term=t)
    return True


def expand_value_macro(program: Program, blocks: dict[str, Block], types: dict[str, Type],
                       origin: dict[str, Origin], work: list[str], label: str, split: int,
                       instance: int, build: Build) -> None:
    """Expand the `-> T` macro that statement `split` of a block lets: the
    block ends with a goto to the macro's entry, and each `cf.Exit v` of the
    macro goes to a block that receives v as the let's value and runs the
    rest of the block"""
    block = blocks[label]
    let = block.stmts[split]
    assert isinstance(let, Let)
    call = let.value
    macro = value_macro(program, call, build)
    assert macro is not None and macro.graph is not None
    inst = instantiate(program, macro, call, types, instance)
    rest = inst.label("rest")
    for mb in macro.graph.blocks:
        stmts = []
        for st in mb.stmts:
            if not isinstance(st, (Let, Each)):
                raise Unsupported(f"{macro.name}: {type(st).__name__} in a -> T macro")
            stmts.append(inst.stmt(st))
        t = mb.term
        if isinstance(t, Exit) and t.kind == RESULT_CASE:
            new = Goto(Target(rest, tuple(rename_operand(a, inst.names) for a in t.args)))
        elif isinstance(t, (Goto, Branch, CallTerm)):
            new = inst.term(t)
        else:
            raise Unsupported(f"{macro.name}: {type(t).__name__} in a -> T macro")
        params = tuple(Param(inst.label(p.name), p.type) for p in mb.params)
        blocks[inst.label(mb.label)] = Block(inst.label(mb.label), params, tuple(stmts), new)
        origin[inst.label(mb.label)] = inst.origin(program, mb.label,
                                                   origin[label].chain if label in origin else ())
        work.append(inst.label(mb.label))
    blocks[rest] = Block(rest, (Param(let.name, let.type),), block.stmts[split + 1:],
                         block.term)
    if label in origin:
        origin[rest] = origin[label].rest(split)
    work.append(rest)
    blocks[label] = Block(label, block.params, block.stmts[:split],
                          Goto(Target(inst.label("entry"), ())), block.span, block.outline)
