"""Macro expansion and fact propagation over checked arm graphs.

`flatten` replaces each call of a macro with a graph by that graph, its
names prefixed and its parameters replaced by the call's arguments, so that
a consumer sees only rows; `arm_facts` and `facts_at` give the facts known
before each block and statement of the flat graph.  The C lowering
(rop_cgen), the trace templates and the reference evaluator consume them.
"""

import re
from collections.abc import Mapping
from dataclasses import dataclass, field, replace

from rop_catalog import BuiltinType, Fact, Scalar, UNCOUNTED_FACTS
from rop_check import Program
from rop_model import (BRANCH_FALSE, BRANCH_TRUE, Arm, Block, Branch, Call, CallTerm, Cases,
                       DISCARD, Each, Edge, Exit,
                       Expr, FieldRef, Freq, Goto, Guard, Let, MISS, Macro, Name, Param, Publish,
                       RESULT_CASE, Returns, ScalarType, SpanLit, Target, Type, flat_stmts,
                       retarget, term_edges)
from rop_layouts import FB_LOAD, TYPE_OBJECT


# The critical section of a locked macro's use (`locked(p) else CASE`):
# `%held = obj.Lock %p : Bool` before the body, whose false edge leaves
# through CASE, and `obj.Unlock %p : Unit` before each of the body's exits
LOCK, UNLOCK = "obj.Lock", "obj.Unlock"
BOOL_T, UNIT_T = ScalarType(Scalar.Bool), ScalarType(Scalar.Unit)


class Unsupported(Exception):
    """A construct whose lowering a later unit supplies; says which."""


@dataclass(frozen=True)
class Facts:
    """What is known of each value on entry to a block: its facts, as
    (fact, type argument) pairs."""
    by_name: Mapping[str, frozenset[tuple[Fact, object]]]

    def has(self, name: str, fact: Fact) -> bool:
        return any(f is fact for f, _ in self.by_name.get(name, ()))

    def is_object(self, name: str) -> bool:
        """The value holds an object (val.IsObject, or a fact implying it)"""
        return any(f is Fact.object or f in (Fact.type_version, Fact.has_values)
                   or f is Fact.exact and t not in (BuiltinType.int, BuiltinType.float)
                   for f, t in self.by_name.get(name, ()))

    def uncounted(self, name: str) -> bool:
        """The value owns no count (UNCOUNTED_FACTS)"""
        return bool(self.by_name.get(name, frozenset()) & UNCOUNTED_FACTS)


def intersect(facts: list[dict[str, frozenset]]) -> dict[str, frozenset]:
    first, *rest = facts
    out = {}
    for name, fs in first.items():
        for other in rest:
            fs = fs & other.get(name, frozenset())
        if fs:
            out[name] = fs
    return out


# Macro expansion.  A call of a macro with a graph is replaced by that graph,
# its names prefixed and its parameters replaced by the call's arguments;
# each of its exits becomes a goto to the caller's edge for that case.  The
# lowering then sees only rows.

@dataclass(frozen=True)
class FlatGraph:
    blocks: Mapping[str, Block]
    types: Mapping[str, Type]
    order: tuple[str, ...]
    # The blocks whose goto replaced a macro's exit through a cold edge of
    # its use: the goto carries the edge's frequency (cold_blocks)
    cold_gotos: frozenset[str] = frozenset()
    # The result of each `-> T` test macro expanded in place, and the call
    # that computed it: a guard on the result grants the macro's test facts
    tests: Mapping[str, Call] = field(default_factory=dict)
    # Each source's views, the values `frame.Use` reads of it: a fact of a
    # view holds for the owner that own.Take makes of the source
    views: Mapping[str, frozenset[str]] = field(default_factory=dict)


def c_name(op: str) -> str:
    """The C identifier part of an operation name: `fb.AdaptBeforeUseAdd` is
    `adapt_before_use_add`"""
    return re.sub(r"(?<!^)(?=[A-Z])", "_", op.rsplit(".", 1)[-1]).lower()


def rename_expr(e: Expr, names: Mapping[str, Expr]) -> Expr:
    if isinstance(e, Name):
        return names.get(e.name, e)
    if isinstance(e, Call) and e.callee == FB_LOAD:
        # The second operand names a field of the entry, not a value
        return Call(e.callee, (rename_expr(e.args[0], names), *e.args[1:]), e.span)
    if isinstance(e, Call) and e.callee == TYPE_OBJECT:
        # The operand names a builtin type, not a value
        return e
    if isinstance(e, Call):
        return Call(e.callee, tuple(rename_expr(a, names) for a in e.args), e.span)
    if isinstance(e, SpanLit):
        return SpanLit(tuple(rename_expr(a, names) for a in e.items), e.span)
    if isinstance(e, FieldRef) and e.index is not None:
        return replace(e, index=rename_expr(e.index, names))
    return e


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


def rename_stmt(st: Let | Each, prefix: str, names: Mapping[str, Expr]) -> Let | Each:
    """A let or loop of a macro, in its expansion: defined names prefixed,
    parameters replaced by the call's arguments"""
    if isinstance(st, Let):
        return Let(st.name if st.name == DISCARD else prefix + st.name, st.type,
                   rename_expr(st.value, names), st.span)
    return Each(prefix + st.index, rename_expr(st.lo, names), rename_expr(st.hi, names),
                tuple(rename_stmt(b, prefix, names) for b in st.body), st.span)


def value_macro(program: Program, e: Expr) -> Macro | None:
    """The `-> T` macro with a graph that a call expression calls"""
    if not isinstance(e, Call):
        return None
    m = program.macros.get(e.callee)
    if m is None or m.graph is None or not isinstance(m.result, Returns):
        return None
    return m


class Hoister:
    """Takes each call of a `-> T` macro out of the expression it is nested
    in, into a let of its own before the node, in evaluation order (the
    reverse of rop_ssa's fold), so that flatten expands it in place"""

    def __init__(self, program: Program, types: dict[str, Type]) -> None:
        self.program = program
        self.types = types
        self.count = 0
        self.lets: list[Let] = []

    def expr(self, e: Expr, outer: bool = False) -> Expr:
        if isinstance(e, Call):
            e = replace(e, args=tuple(self.expr(a) for a in e.args))
            m = value_macro(self.program, e)
            if m is None or outer:
                return e
            self.count += 1
            name = f"{c_name(m.name)}_r{self.count}"
            assert isinstance(m.result, Returns)
            self.types[name] = m.result.type
            self.lets.append(Let(name, m.result.type, e, e.span))
            return Name(name, e.span)
        if isinstance(e, SpanLit):
            return replace(e, items=tuple(self.expr(a) for a in e.items))
        return e

    def target(self, t: Target) -> Target:
        return replace(t, args=tuple(self.expr(a) for a in t.args))

    def block(self, b: Block) -> Block:
        stmts: list = []
        for st in b.stmts:
            self.lets = []
            if isinstance(st, Let):
                st = replace(st, value=self.expr(st.value, outer=True))
            elif isinstance(st, Guard):
                st = replace(st, cond=self.expr(st.cond))
            stmts += self.lets + [st]
        self.lets = []
        t = b.term
        if isinstance(t, Goto):
            t = replace(t, target=self.target(t.target))
        elif isinstance(t, Branch):
            t = retarget(replace(t, cond=self.expr(t.cond)), self.target)
        elif isinstance(t, CallTerm):
            t = retarget(replace(t, args=tuple(self.expr(a) for a in t.args)), self.target)
        elif isinstance(t, Exit):
            t = replace(t, args=tuple(self.expr(a) for a in t.args))
        stmts += self.lets
        return replace(b, stmts=tuple(stmts), term=t)


def successors(term) -> list[str]:
    if isinstance(term, Goto):
        return [term.target.label]
    if isinstance(term, (Branch, CallTerm)):
        return [e.target.label for e in term_edges(term) if e.target is not None]
    return []


def flatten(program: Program, arm: Arm) -> FlatGraph:
    blocks: dict[str, Block] = {b.label: b for b in arm.graph.blocks}
    types: dict[str, Type] = dict(program.graphs[arm.name].types)
    work = list(blocks)
    instances = 0
    cold_gotos: set[str] = set()
    tests: dict[str, Call] = {}
    hoister = Hoister(program, types)
    while work:
        label = work.pop()
        block = hoister.block(blocks[label])
        blocks[label] = block
        split = next((i for i, st in enumerate(block.stmts) if isinstance(st, Let)
                      and value_macro(program, st.value) is not None), None)
        if split is not None:
            instances += 1
            expand_value_macro(program, blocks, types, tests, work, label, split, instances)
            continue
        term = block.term
        macro = program.macros.get(term.callee) if isinstance(term, CallTerm) else None
        if macro is None or macro.graph is None:
            continue
        instances += 1
        prefix = f"{c_name(macro.name)}{instances}_"
        info = program.graphs[macro.name]
        own = {b.label for b in macro.graph.blocks}
        local = macro_locals(macro)
        names: dict[str, Expr] = {n: Name(prefix + n) for n in local}
        binds: list[Let] = []
        for p, a in zip(macro.params, term.args):
            if isinstance(a, (Name, SpanLit)):
                names[p.name] = a
            else:
                names[p.name] = Name(prefix + p.name)
                binds.append(Let(prefix + p.name, p.type, a))
                types[prefix + p.name] = p.type
        for n in local:
            types[prefix + n] = info.types[n]
        edges = {e.case: e for e in term.edges}
        lock = None if macro.locked is None else names[macro.locked.param]

        def target(t: Target, extra: tuple[Expr, ...] = ()) -> Target:
            return Target(prefix + t.label,
                          extra + tuple(rename_expr(a, names) for a in t.args))

        for mb in macro.graph.blocks:
            stmts = []
            for st in mb.stmts:
                if isinstance(st, Guard):
                    stmts.append(Guard(rename_expr(st.cond, names)))
                elif isinstance(st, Publish):
                    raise Unsupported(f"{macro.name}: frame.Publish in a macro")
                else:
                    stmts.append(rename_stmt(st, prefix, names))
            t = mb.term
            if isinstance(t, Exit) and lock is not None:
                stmts.append(Let(DISCARD, UNIT_T, Call(UNLOCK, (lock,))))
            if isinstance(t, Exit):
                payload = tuple(rename_expr(a, names) for a in t.args)
                out = edges[t.kind]
                if out.target is None:
                    new = Exit(MISS, ())
                else:
                    new = Goto(Target(out.target.label, payload + out.target.args))
                    if out.freq is Freq.cold:
                        cold_gotos.add(prefix + mb.label)
            elif isinstance(t, Goto):
                new = Goto(target(t.target))
            elif isinstance(t, Branch):
                new = retarget(Branch(rename_expr(t.cond, names), t.if_true, t.if_false),
                               target)
            elif isinstance(t, CallTerm):
                new = retarget(CallTerm(t.callee,
                                        tuple(rename_expr(a, names) for a in t.args),
                                        t.edges), target)
            else:
                raise Unsupported(f"{macro.name}: {type(t).__name__} in a macro")
            params = tuple(Param(prefix + p.name, p.type) for p in mb.params)
            first = binds if mb.label == "entry" and lock is None else []
            blocks[prefix + mb.label] = Block(prefix + mb.label, params,
                                              tuple(first + stmts), new)
            work.append(prefix + mb.label)
        start = prefix + "entry"
        if lock is not None:
            # The lock block: a lock not taken leaves through the else case
            # with nothing done
            busy = edges[macro.locked.busy]
            held = prefix + "held"
            types[held] = BOOL_T
            start = prefix + "lock"
            blocks[start] = Block(start, (), tuple(binds) + (
                Let(held, BOOL_T, Call(LOCK, (lock,))),), Branch(
                Name(held), Edge(BRANCH_TRUE, Target(prefix + "entry", ()), freq=Freq.normal),
                replace(busy, case=BRANCH_FALSE, freq=Freq.cold)))
            work.append(start)
        blocks[label] = Block(label, block.params, block.stmts,
                              Goto(Target(start, ())), block.span, block.outline)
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
    views: dict[str, set[str]] = {}
    for b in blocks.values():
        for st in b.stmts:
            if (isinstance(st, Let) and isinstance(st.value, Call)
                    and st.value.callee == "frame.Use"
                    and isinstance(st.value.args[0], Name)):
                views.setdefault(st.value.args[0].name, set()).add(st.name)
    return FlatGraph(blocks, types, tuple(reversed(post)), frozenset(cold_gotos), tests,
                     {k: frozenset(v) for k, v in views.items()})


def expand_value_macro(program: Program, blocks: dict[str, Block], types: dict[str, Type],
                       tests: dict[str, Call], work: list[str], label: str, split: int,
                       instance: int) -> None:
    """Expand the `-> T` macro that statement `split` of a block lets: the
    block ends with a goto to the macro's entry, and each `cf.Exit v` of the
    macro goes to a block that receives v as the let's value and runs the
    rest of the block"""
    block = blocks[label]
    let = block.stmts[split]
    assert isinstance(let, Let) and isinstance(let.value, Call)
    call = let.value
    macro = value_macro(program, call)
    assert macro is not None and macro.graph is not None
    prefix = f"{c_name(macro.name)}{instance}_"
    rest = prefix + "rest"
    if macro.test:
        tests[let.name] = call
    info = program.graphs[macro.name]
    local = macro_locals(macro)
    names: dict[str, Expr] = {n: Name(prefix + n) for n in local}
    binds: list[Let] = []
    for p, a in zip(macro.params, call.args):
        if isinstance(a, (Name, SpanLit)):
            names[p.name] = a
        else:
            names[p.name] = Name(prefix + p.name)
            binds.append(Let(prefix + p.name, p.type, a))
            types[prefix + p.name] = p.type
    for n in local:
        types[prefix + n] = info.types[n]

    def target(t: Target) -> Target:
        return Target(prefix + t.label, tuple(rename_expr(a, names) for a in t.args))

    for mb in macro.graph.blocks:
        stmts = []
        for st in mb.stmts:
            if not isinstance(st, (Let, Each)):
                raise Unsupported(f"{macro.name}: {type(st).__name__} in a -> T macro")
            stmts.append(rename_stmt(st, prefix, names))
        t = mb.term
        if isinstance(t, Exit) and t.kind == RESULT_CASE:
            new = Goto(Target(rest, tuple(rename_expr(a, names) for a in t.args)))
        elif isinstance(t, Goto):
            new = Goto(target(t.target))
        elif isinstance(t, Branch):
            new = retarget(Branch(rename_expr(t.cond, names), t.if_true, t.if_false),
                           target)
        elif isinstance(t, CallTerm):
            new = retarget(CallTerm(t.callee, tuple(rename_expr(a, names) for a in t.args),
                                    t.edges), target)
        else:
            raise Unsupported(f"{macro.name}: {type(t).__name__} in a -> T macro")
        first = binds if mb.label == "entry" else []
        params = tuple(Param(prefix + p.name, p.type) for p in mb.params)
        blocks[prefix + mb.label] = Block(prefix + mb.label, params, tuple(first + stmts), new)
        work.append(prefix + mb.label)
    blocks[rest] = Block(rest, (Param(let.name, let.type),), block.stmts[split + 1:],
                         block.term)
    work.append(rest)
    blocks[label] = Block(label, block.params, block.stmts[:split],
                          Goto(Target(prefix + "entry", ())), block.span, block.outline)


# Facts known on entry to each block, by a forward pass over the blocks in
# reverse postorder.  A guard grants the facts its row's `test` declares,
# a case grants its row's `ensures`, and a block parameter keeps what every
# incoming edge grants.

def arm_facts(program: Program, flat: FlatGraph) -> dict[str, Facts]:
    info = flat
    blocks = dict(flat.blocks)
    facts_in: dict[str, Facts] = {}
    incoming: dict[str, list[dict[str, frozenset]]] = {b: [] for b in info.order}
    incoming["entry"] = [{}]
    for label in info.order:
        known = intersect(incoming[label]) if incoming[label] else {}
        facts_in[label] = Facts(dict(known))
        block = blocks[label]
        known = dict(known)
        for s in block.stmts:
            add_stmt_facts(program, known, s, flat)
        for target, extra in edges_of(program, blocks, block):
            params = blocks[target.label].params
            out = dict(known)
            for p, a in zip(params[len(params) - len(target.args):], target.args):
                fs = arg_facts(program, a, known)
                if fs:
                    out[p.name] = fs
            out.update(extra)
            incoming[target.label].append(out)
    return facts_in


def facts_at(program: Program, entry: Facts, block: Block, index: int,
             flat: FlatGraph) -> Facts:
    """The facts before statement `index` of a block: those on entry, and
    those that each earlier guard's test grants"""
    known = dict(entry.by_name)
    for s in block.stmts[:index]:
        add_stmt_facts(program, known, s, flat)
    return Facts(known)


def add_stmt_facts(program: Program, known: dict, s: object, flat: FlatGraph) -> None:
    """The facts a statement grants: a guard's test, and an owner that
    own.Take or own.Dup makes of a value or a source, which is the same
    word as the value or the source's views"""
    if isinstance(s, Guard):
        add_test_facts(program, known, s.cond, flat.tests)
        return
    if not (isinstance(s, Let) and isinstance(s.value, Call)
            and s.value.callee in ("own.Take", "own.Dup") and len(s.value.args) == 1
            and isinstance(s.value.args[0], Name)):
        return
    src = s.value.args[0].name
    fs = frozenset().union(*(known.get(n, frozenset())
                             for n in {src} | flat.views.get(src, frozenset())))
    if fs:
        known[s.name] = fs


def arg_facts(program: Program, e: Expr, known: Mapping[str, frozenset]) -> frozenset:
    if isinstance(e, Name):
        return known.get(e.name, frozenset())
    if isinstance(e, Call):
        x = program.externs.get(e.callee)
        if x is not None:
            return frozenset((ef.fact.fact, ef.fact.type_arg)
                             for ef in x.contract.ensures if ef.edge == "result")
    return frozenset()


def add_test_facts(program: Program, known: dict, cond: Expr,
                   tests: Mapping[str, Call]) -> None:
    if isinstance(cond, Name) and cond.name in tests:
        cond = tests[cond.name]
    if not isinstance(cond, Call):
        return
    x = program.externs.get(cond.callee) or program.macros.get(cond.callee)
    if x is None:
        return
    for fu in x.test:
        if len(fu.subjects) != 1:
            continue
        (subject,) = fu.subjects
        arg = cond.args[[p.name for p in x.params].index(subject)]
        if isinstance(arg, Call) and arg.callee == "frame.Use":
            # A view folded into the test: the fact is of the source's value
            (arg,) = arg.args
        if isinstance(arg, Name):
            known[arg.name] = known.get(arg.name, frozenset()) | {(fu.fact, fu.type_arg)}


def edges_of(program: Program, blocks, block):
    """(target, facts of the case payload) for each way out of a block"""
    t = block.term
    if isinstance(t, Goto):
        yield t.target, {}
    elif isinstance(t, Branch):
        for edge in term_edges(t):
            if edge.target is not None:
                yield edge.target, {}
    elif isinstance(t, CallTerm):
        x = program.externs.get(t.callee)
        for edge in t.edges:
            if edge.target is None:
                continue
            extra: dict[str, frozenset] = {}
            params = blocks[edge.target.label].params
            if x is not None and isinstance(x.result, Cases):
                case = next(c for c in x.result.cases if c.name == edge.case)
                names = [p.name for p in case.params]
                for ef in x.contract.ensures:
                    if ef.edge != case.name or len(ef.fact.subjects) != 1:
                        continue
                    (subject,) = ef.fact.subjects
                    if subject in names:
                        dest = params[names.index(subject)].name
                        extra[dest] = extra.get(dest, frozenset()) | {
                            (ef.fact.fact, ef.fact.type_arg)}
            yield edge.target, extra
