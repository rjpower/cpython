"""The path log's part of the generator (pyjit/design/jit.md §6.2).

The recorder (Python/trace_record.c) writes one entry per word.  Two parts
of an entry come from the arm's declarations, read here:

- the logged operands: the family operands that the arm reads and whose
  facts the verifier proves from the arm's tests (Program.facts), past those
  in force at entry.  The recorder logs each one's tag class, and for an
  object its type and version, and its shape where `obj.ShapeIs` holds;
- the case trail: a call of a leaf that does not adapt the word, with two
  or more cases that are neither cold nor raises, two of which reach a
  common arm exit, so that the edge to the next word does not tell them
  apart.  Each such edge writes
  `IR_LOG_CASE(k)`, `k` numbered per arm in block order.

The trace compiler reads the same numbering to settle the leaf's case.
"""

from collections.abc import Mapping
from dataclasses import dataclass

from rop_catalog import AccessMode, FieldKind, Handle, RowKind, Wrap
from rop_check import Program
from rop_expand import flatten
from rop_facts import SHAPE_IS
from rop_model import (Arm, Block, CallTerm, Cases, Edge, Exit, Freq, HandleType, Let,
                       Name, WrapType, flat_stmts, reachable, successors, term_edges)

# The most operands an entry logs (_PyTrace_FACTS in pycore_trace.h)
LOG_OPERANDS = 2

# The rows whose result is a view of their first operand: a fact of the view
# is a fact of the operand
VIEWS = frozenset({"val.AsObject", "obj.As"})


class RecordError(Exception):
    pass


@dataclass(frozen=True, slots=True)
class LoggedOperand:
    operand: str
    position: int       # in the family's placements
    offset: int         # bit offset in the image of the head and operand words
    bits: int
    shape: bool         # the arm guards the operand's shape


def read_operand(param_type: object) -> bool:
    """Whether an operand of this type is a home that the arm reads: not a
    destination or an Out group"""
    if isinstance(param_type, WrapType):
        if param_type.wrap is Wrap.Out:
            return False
        param_type = param_type.arg
    return isinstance(param_type, HandleType) and param_type.handle is not Handle.Dst


def logged_operands(program: Program, arm: Arm) -> tuple[LoggedOperand, ...]:
    """The operands whose facts the recorder logs for arm, in operand order"""
    placements = program.encodings[arm.family].placements
    homes = {pl.operand: (i, pl) for i, pl in enumerate(placements)
             if pl.kind is FieldKind.home and pl.slots}
    params = {p.name: p for p in program.families[arm.family].params}
    root: dict[str, str] = {}
    for b in arm.graph.blocks:
        for st in flat_stmts(b.stmts):
            if not isinstance(st, Let) or not st.value.args:
                continue
            first = st.value.args[0]
            if isinstance(first, Name) and (st.value.callee == "frame.Use"
                                            or st.value.callee in VIEWS):
                root[st.name] = first.name

    def operand_of(name: str) -> str:
        seen = set()
        while name in root and name not in seen:
            seen.add(name)
            name = root[name]
        return name.partition(".")[0]

    graph_facts = program.facts.get(arm.name)
    if graph_facts is None:
        return ()
    entry = graph_facts.at((arm.graph.blocks[0].label, (0,))).facts
    tested: dict[str, set[str]] = {}
    for pf in graph_facts.points.values():
        for f in pf.facts - entry:
            for s in f.subjects:
                op = operand_of(pf.canonical(s))
                if op in homes and read_operand(params[op].type):
                    tested.setdefault(op, set()).add(f.fact)
    out = []
    for op in sorted(tested, key=lambda o: homes[o][0]):
        i, pl = homes[op]
        out.append(LoggedOperand(op, i, pl.slots[0].offset + pl.shift, pl.bits,
                                 SHAPE_IS in tested[op]))
    if len(out) > LOG_OPERANDS:
        raise RecordError(f"{arm.name} logs {len(out)} operands; an entry holds "
                          f"{LOG_OPERANDS} (_PyTrace_FACTS)")
    return tuple(out)


def raise_case(program: Program, callee: str, case: str) -> bool:
    x = program.externs[callee]
    if not isinstance(x.result, Cases):
        return False
    for c in x.result.cases:
        if c.name == case:
            return any(isinstance(p.type, HandleType) and p.type.handle is Handle.Err
                       for p in c.params)
    return False


def is_leaf_call(program: Program, t: object) -> bool:
    """A call of an opaque leaf that is not adaptation: a leaf that writes
    the word's feedback adapts it, and adaptation is never compiled into a
    trace (jit.md §6.3)"""
    if not isinstance(t, CallTerm):
        return False
    x = program.externs.get(t.callee)
    return (x is not None and x.kind is RowKind.leaf
            and not any(a.mode is AccessMode.write for a in x.contract.feedback))


def exits_from(blocks: Mapping[str, Block], label: str) -> set[tuple]:
    """The arm exits reachable from a block: kind and operands, or a miss"""
    out: set[tuple] = set()
    for lab in reachable([label], lambda b: successors(blocks[b].term)):
        t = blocks[lab].term
        if isinstance(t, Exit):
            out.add((t.kind, tuple(str(a) for a in t.args)))
        out.update(("miss",) for e in term_edges(t) if e.miss)
    return out


def trail_edges(program: Program, blocks: Mapping[str, Block],
                order: tuple[str, ...]) -> dict[tuple[str, str], int]:
    """The case-trail number of each edge (block label, case) of the flat
    graph that writes IR_LOG_CASE"""
    out: dict[tuple[str, str], int] = {}
    for label in order:
        t = blocks[label].term
        if not is_leaf_call(program, t):
            continue
        live: list[Edge] = [e for e in t.edges
                            if e.freq is not Freq.cold and not e.miss
                            and not raise_case(program, t.callee, e.case)]
        if len(live) < 2:
            continue
        reach = [exits_from(blocks, e.target.label) for e in live]
        if not any(reach[i] & reach[j] for i in range(len(reach))
                   for j in range(i + 1, len(reach))):
            continue
        for e in live:
            out[(label, e.case)] = len(out)
    if len(out) > 255:
        raise RecordError("more than 255 case-trail edges in one arm")
    return out


def arm_trail_edges(program: Program, arm: Arm) -> dict[tuple[str, str], int]:
    info = flatten(program, arm)
    return trail_edges(program, info.blocks, info.order)
