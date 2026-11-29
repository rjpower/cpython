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
                       Operand, FieldRef, Freq, Goto, Guard, Let, MISS, Macro, Name, Param, Publish,
                       RESULT_CASE, Returns, ScalarType, SpanLit, Stmt, Target, Term, Type,
                       flat_stmts, rename_operand, rename_stmt, rename_target, rename_term,
                       retarget, successors, term_edges)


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


def value_macro(program: Program, e: Call) -> Macro | None:
    """The `-> T` macro with a graph that an operation calls"""
    m = program.macros.get(e.callee)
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


def flatten(program: Program, arm: Arm | Macro) -> FlatGraph:
    blocks: dict[str, Block] = {b.label: b for b in arm.graph.blocks}
    types: dict[str, Type] = dict(program.graphs[arm.name].types)
    work = list(blocks)
    instances = 0
    cold_gotos: set[str] = set()
    tests: dict[str, Call] = {}
    while work:
        label = work.pop()
        block = blocks[label]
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
            if not isinstance(st, Let):
                continue
            if st.value.callee == "frame.Use" and isinstance(st.value.args[0], Name):
                views.setdefault(st.value.args[0].name, set()).add(st.name)
            row = program.externs.get(st.value.callee) or program.macros.get(st.value.callee)
            if row is not None and row.test:
                tests[st.name] = st.value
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
    assert isinstance(let, Let)
    call = let.value
    macro = value_macro(program, call)
    assert macro is not None and macro.graph is not None
    inst = instantiate(program, macro, call, types, instance)
    rest = inst.label("rest")
    if macro.test:
        tests[let.name] = call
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
        work.append(inst.label(mb.label))
    blocks[rest] = Block(rest, (Param(let.name, let.type),), block.stmts[split + 1:],
                         block.term)
    work.append(rest)
    blocks[label] = Block(label, block.params, block.stmts[:split],
                          Goto(Target(inst.label("entry"), ())), block.span, block.outline)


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


def arg_facts(program: Program, e: Operand, known: Mapping[str, frozenset]) -> frozenset:
    if isinstance(e, Name):
        return known.get(e.name, frozenset())
    if isinstance(e, Call):
        x = program.externs.get(e.callee)
        if x is not None:
            return frozenset((ef.fact.fact, ef.fact.type_arg)
                             for ef in x.contract.ensures if ef.edge == "result")
    return frozenset()


def add_test_facts(program: Program, known: dict, cond: Operand,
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
