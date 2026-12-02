"""Implicit allocation failure (jit.md §2.4).

A row or macro declared `allocates` and nothing that raises is
allocation-only: its one failure is its allocation's.  Its effective
declaration (`effective_result`) has one more case, `cold alloc_failed(e:
Err)`, at the position of its C convention's raised outcome, and `desugar`
gives every use of it an edge to a generated failure block:

- in an arm, `cf.Raise` at a point that rop_verify derives from the
  ownership state at the use (rop_verify.derive_alloc_points), after the
  release of the owners the arm holds there;
- in a macro, `cf.Exit alloc_failed(e)`, which is the implicit edge of each
  use of the macro.

A row declared `allocates` and `raises` is mixed: its declared error case
is its C function's one failure outcome and carries a failed allocation as
well as its semantic errors.  A row that cannot fail does not declare
`allocates`, unless the allocation is `allocates(absorbed)`: the C body creates
objects (a frame object, a code's execution image) and clears its own
MemoryError, so no case reports it and the extern's honesty scope admits the
allocation.
"""

from collections.abc import Callable
from dataclasses import replace

from rop_catalog import CONVENTIONS, Convention, Effect, Handle, Scalar
from rop_model import (ALLOC_FAILED, DISCARD, RESULT_CASE, Block, Call, CallTerm,
                       CaseDecl, Cases, Contract, Edge, Exit, Extern, Freq, Graph,
                       HandleType, Let, Macro, Name, Param, Result, Returns,
                       ScalarType, SrcSpan, Target)

# The effects that raise: a row with one of them reports its failures as a
# declared case
RAISING = frozenset({Effect.raises, Effect.runs_python, Effect.polls,
                     Effect.switches_frame})
ERR = HandleType(Handle.Err)
UNIT = ScalarType(Scalar.Unit)
# The point a generated raise names until rop_verify derives it
ALLOC_PENDING = "alloc.pending"

Callee = Extern | Macro


def allocation_only(contract: Contract) -> bool:
    """Declared `allocates`, and no effect that raises.  An allocation that
    the C body absorbs (`allocates(absorbed)`) has no failure to report."""
    effects = contract.effect_set
    failing = any(e.effect is Effect.allocates and not e.absorbed for e in contract.effects)
    return failing and not effects & RAISING


def raised_outcomes(conv: Convention) -> list[int]:
    return [i for i, o in enumerate(conv.outcomes) if o.raised]


def declaration_errors(x: Extern) -> list[str]:
    """Why a row's `allocates` does not match its C convention: an
    allocation-only row's convention has one raised outcome, and the other
    outcomes are its declared result; a row whose convention reports no
    failure cannot fail, so it does not declare `allocates`"""
    if x.c is None or Effect.allocates not in x.contract.effect_set:
        return []
    if all(e.absorbed for e in x.contract.effects if e.effect is Effect.allocates):
        return []
    conv = CONVENTIONS.get(x.c.convention)
    if conv is None:
        return []
    raised = raised_outcomes(conv)
    if not raised and not conv.transfer:
        return [f"declares allocates, but convention {conv.name} reports no failure: "
                "a row that cannot fail does not declare allocates"]
    if not allocation_only(x.contract):
        return []
    if len(raised) != 1 or conv.indexed or conv.transfer:
        return [f"is allocation-only (allocates, nothing that raises), but convention "
                f"{conv.name} does not have exactly one raised outcome"]
    rest = [o for o in conv.outcomes if not o.raised]
    if isinstance(x.result, Returns):
        if len(rest) != 1 or len(rest[0].payload) != (0 if x.result.type == UNIT else 1):
            return [f"is allocation-only with one result, but convention {conv.name} "
                    "has other outcomes than that result and its failure"]
        return []
    if len(x.result.cases) != len(rest):
        return [f"is allocation-only: convention {conv.name} has {len(rest)} outcomes "
                f"besides its failure, and the row declares {len(x.result.cases)} cases"]
    for case, outcome in zip(x.result.cases, rest):
        if len(case.params) != len(outcome.payload):
            return [f"case {case.name} has {len(case.params)} payload values; its "
                    f"outcome of {conv.name} gives {len(outcome.payload)}"]
    return []


def effective_result(callee: Callee) -> Result:
    """The declared result of an allocation-only row or macro with its
    failure case; any other callee's as declared"""
    result = callee.result
    if not allocation_only(callee.contract):
        return result
    if isinstance(result, Cases) and any(c.name == ALLOC_FAILED for c in result.cases):
        return result
    span = result.span
    fail = CaseDecl(ALLOC_FAILED, (Param("e", ERR, span),), span, Freq.cold)
    if isinstance(result, Returns):
        payload = () if result.type == UNIT else (Param(RESULT_CASE, result.type, span),)
        cases = [CaseDecl(RESULT_CASE, payload, span)]
    else:
        cases = list(result.cases)
    index = len(cases)
    if isinstance(callee, Extern) and callee.c is not None:
        conv = CONVENTIONS.get(callee.c.convention)
        raised = raised_outcomes(conv) if conv is not None else []
        if len(raised) == 1:
            index = raised[0]
    cases.insert(index, fail)
    return Cases(tuple(cases), span)


def has_implicit_edge(graph: Graph) -> bool:
    return any(b.implicit for b in graph.blocks)


def desugar(graph: Graph, callee_of: Callable[[str], Callee | None], in_macro: bool
            ) -> tuple[Graph, list[tuple[SrcSpan, str]]]:
    """The graph with an edge to a generated failure block at every use of
    an allocation-only callee: a let of one splits its block into a case
    terminator and the block of the rest; a case call gets one more edge"""
    labels = {b.label for b in graph.blocks}
    names = {p.name for b in graph.blocks for p in b.params}
    names |= {s.name for b in graph.blocks for s in b.stmts if isinstance(s, Let)}
    errors: list[tuple[SrcSpan, str]] = []
    count = 0

    def fresh(stem: str, taken: set[str]) -> str:
        k = count
        while f"{stem}{k}" in taken:
            k += 1
        taken.add(f"{stem}{k}")
        return f"{stem}{k}"

    def failure(span: SrcSpan) -> tuple[Edge, Block]:
        label = fresh("AllocFailed", labels)
        err = fresh("alloc_error", names)
        if in_macro:
            term = Exit(ALLOC_FAILED, (Name(err, span),), span)
        else:
            term = Exit("raise", (Name(ALLOC_PENDING, span), Name(err, span)), span)
        block = Block(label, (Param(err, ERR, span),), (), term, span, implicit=True)
        return Edge(ALLOC_FAILED, Target(label, (), span), span, Freq.cold), block

    def alloc_callee(e: Call) -> Callee | None:
        callee = callee_of(e.callee)
        if callee is None or not allocation_only(callee.contract):
            return None
        return callee

    out: list[Block] = []
    work = list(graph.blocks)
    while work:
        b = work.pop(0)
        split = next((i for i, s in enumerate(b.stmts)
                      if isinstance(s, Let) and alloc_callee(s.value) is not None), None)
        if split is not None:
            count += 1
            let = b.stmts[split]
            assert isinstance(let, Let)
            rest = fresh("Allocated", labels)
            if let.name == DISCARD and let.type != UNIT:
                errors.append((let.span, f"{let.value.callee} can fail to allocate: "
                                         "name its result"))
            params = () if let.type == UNIT else (Param(let.name, let.type, let.span),)
            edge, fail = failure(let.span)
            term = CallTerm(let.value.callee, let.value.args,
                            (Edge(RESULT_CASE, Target(rest, (), let.span), let.span), edge),
                            let.span, comments=let.comments)
            out.append(replace(b, stmts=b.stmts[:split], term=term))
            out.append(fail)
            work.insert(0, Block(rest, params, b.stmts[split + 1:], b.term, b.span))
            continue
        t = b.term
        if isinstance(t, CallTerm) and alloc_callee(Call(t.callee, t.args, t.span)):
            if any(e.case == ALLOC_FAILED for e in t.edges):
                errors.append((t.span, f"{t.callee}: the edge {ALLOC_FAILED} is "
                                       "generated, not written"))
            else:
                count += 1
                edge, fail = failure(t.span)
                out.append(replace(b, term=replace(t, edges=t.edges + (edge,))))
                out.append(fail)
                continue
        out.append(b)
    return replace(graph, blocks=tuple(out)), errors
