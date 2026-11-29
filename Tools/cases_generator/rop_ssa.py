"""Operations as statements: the model's nested expressions and the text's
one-operation-per-statement form.

The model keeps a nested expression where the language nests one
(`guard is_none(use(x))`).  The text writes every operation as a statement
of its own.  `temps` is the printer's direction: it names each nested
operation.  `inline_graph` is the parser's: a `%v = op ...` statement whose
only use is in the statement or terminator that follows it, in the order
the nesting would evaluate, is that operand again.  Both directions are
total, so a model that passes through the text comes back as
`inline_graph(graph)`.
"""

from dataclasses import replace

import re
from collections.abc import Iterable

from rop_catalog import Handle, LINEAR_HANDLES, LINEAR_SCHEMA_CTORS, READ_ONLY_EFFECTS
from rop_model import (Arm, Extern, Macro, Returns, SourceFile, Binding, Block, Branch, Call, CallTerm, Each, Edge, Exit,
                       Expr, Goto, Graph, Guard, HandleType, Let, Name, PairType, Publish,
                       SpanLit, Stmt, Target, Term, Type, WrapType, SchemaType, retarget,
                       FieldRef)

O = HandleType(Handle.O)


def is_linear(t: Type) -> bool:
    if isinstance(t, HandleType):
        return t.handle in LINEAR_HANDLES
    if isinstance(t, WrapType):
        return t.wrap.value != "InOut" and is_linear(t.arg)
    if isinstance(t, PairType):
        return is_linear(t.first) or is_linear(t.second)
    return isinstance(t, SchemaType) and t.ctor in LINEAR_SCHEMA_CTORS


# Expression positions

def expr_names(e: Expr) -> list[str]:
    """The names an expression reads, in evaluation order"""
    if isinstance(e, Name):
        return [e.name]
    if isinstance(e, Call):
        return [n for a in e.args for n in expr_names(a)]
    if isinstance(e, SpanLit):
        return [n for a in e.items for n in expr_names(a)]
    if isinstance(e, FieldRef) and e.index is not None:
        return expr_names(e.index)
    return []


def subst_expr(e: Expr, values: dict[str, Expr]) -> Expr:
    if isinstance(e, Name):
        return values.get(e.name, e)
    if isinstance(e, Call):
        return replace(e, args=tuple(subst_expr(a, values) for a in e.args))
    if isinstance(e, SpanLit):
        return replace(e, items=tuple(subst_expr(a, values) for a in e.items))
    if isinstance(e, FieldRef) and e.index is not None:
        return replace(e, index=subst_expr(e.index, values))
    return e


def _target_names(t: Target | None) -> list[str]:
    return [] if t is None else [n for a in t.args for n in expr_names(a)]


def target_names(x: Stmt | Term) -> set[str]:
    """The names read in the arguments of a terminator's successors: the
    one place a nested operation may produce an owner"""
    if isinstance(x, Goto):
        return set(_target_names(x.target))
    if isinstance(x, Branch):
        return set(_target_names(x.if_true.target) + _target_names(x.if_false.target))
    if isinstance(x, CallTerm):
        return {n for e in x.edges for n in _target_names(e.target)}
    if isinstance(x, Exit):
        return {n for a in x.args for n in expr_names(a)}
    return set()


def node_names(x: Stmt | Term) -> list[str]:
    """Every name a statement or terminator reads, in evaluation order"""
    if isinstance(x, Guard):
        return expr_names(x.cond)
    if isinstance(x, Let):
        return expr_names(x.value)
    if isinstance(x, Publish):
        return ([n for b in x.bindings for n in expr_names(b.value)]
                + [d.subject for d in x.debts])
    if isinstance(x, Goto):
        return _target_names(x.target)
    if isinstance(x, Branch):
        return (expr_names(x.cond) + _target_names(x.if_true.target)
                + _target_names(x.if_false.target))
    if isinstance(x, CallTerm):
        return ([n for a in x.args for n in expr_names(a)]
                + [n for e in x.edges for n in _target_names(e.target)])
    if isinstance(x, Each):
        return (expr_names(x.lo) + expr_names(x.hi)
                + [n for st in x.body for n in node_names(st)])
    if isinstance(x, Exit):
        return [n for a in x.args for n in expr_names(a)]
    return []


def _subst_target(t: Target, values: dict[str, Expr]) -> Target:
    return replace(t, args=tuple(subst_expr(a, values) for a in t.args))


def subst_node(x: Stmt | Term, values: dict[str, Expr]):
    if isinstance(x, Guard):
        return replace(x, cond=subst_expr(x.cond, values))
    if isinstance(x, Let):
        return replace(x, value=subst_expr(x.value, values))
    if isinstance(x, Goto):
        return replace(x, target=_subst_target(x.target, values))
    if isinstance(x, Branch):
        return retarget(replace(x, cond=subst_expr(x.cond, values)),
                        lambda t: _subst_target(t, values))
    if isinstance(x, CallTerm):
        return retarget(replace(x, args=tuple(subst_expr(a, values) for a in x.args)),
                        lambda t: _subst_target(t, values))
    if isinstance(x, Each):
        return replace(x, lo=subst_expr(x.lo, values), hi=subst_expr(x.hi, values),
                       body=tuple(subst_node(st, values) for st in x.body))
    if isinstance(x, Exit):
        return replace(x, args=tuple(subst_expr(a, values) for a in x.args))
    return x


# The parser's direction

def foldable_ops(files: Iterable[SourceFile]) -> frozenset[str]:
    """The operations that may stand inside another operation: the read-only
    rows and macros with one result, and the home read.  An operation with
    any other effect is a statement of its own."""
    ops = {"frame.Use", "val.Count", "val.Unwrap"}
    for f in files:
        for d in f.decls:
            if (isinstance(d, (Extern, Macro)) and isinstance(d.result, Returns)
                    and d.contract.effect_set <= READ_ONLY_EFFECTS):
                ops.add(d.name)
    return frozenset(ops)


def inline_files(files: Iterable[SourceFile]) -> tuple[SourceFile, ...]:
    """The files with every folded operation back in its consumer"""
    files = tuple(files)
    foldable = foldable_ops(files)
    return tuple(replace(f, decls=tuple(
        replace(d, graph=inline_graph(d.graph, foldable))
        if isinstance(d, (Arm, Macro)) and d.graph is not None else d for d in f.decls))
        for f in files)


def snake(op: str) -> str:
    base = op.rsplit(".", 1)[-1].lstrip("_")
    return re.sub(r"(?<!^)(?=[A-Z])", "_", base).lower()


def temp_hint(c: Call) -> str:
    """The name of an operation's result unless the author gives it one:
    `frame.Use x` is `%x_v`, any other operation its own name (`%is_object`).
    A value of this name, with a number to keep names apart, is a temporary
    that folds into its one consumer; any other name is the author's."""
    if c.callee == "frame.Use" and isinstance(c.args[0], Name):
        return c.args[0].name.replace(".", "_") + "_v"
    return snake(c.callee)


def _is_candidate(s: Stmt, uses: dict[str, int], foldable: frozenset[str]) -> bool:
    return (isinstance(s, Let) and isinstance(s.value, Call) and s.name != "_"
            and uses.get(s.name, 0) == 1 and s.value.callee in foldable
            and re.fullmatch(re.escape(temp_hint(s.value)) + r"\d*", s.name) is not None)


def inline_block(b: Block, uses: dict[str, int], foldable: frozenset[str]) -> Block:
    out: list[Stmt] = []
    stack: list[Let] = []
    last = len(b.stmts)
    term = b.term
    for i, x in enumerate([*b.stmts, b.term]):
        if stack and not isinstance(x, (Publish, Each)):
            held = {s.name for s in stack}
            want = [n for n in node_names(x) if n in held]
            k = len(want)
            owners_ok = all(not is_linear(s.type) or (s.name in target_names(x) and (
                not isinstance(x, Exit) or s.type == O)) for s in stack[-k:])
            if k and owners_ok and [s.name for s in stack[-k:]] == want:
                taken = stack[-k:]
                del stack[-k:]
                x = subst_node(x, {s.name: s.value for s in taken})
                comments = tuple(c for s in taken for c in s.comments)
                if comments:
                    x = replace(x, comments=comments + x.comments)
        if i < last and _is_candidate(x, uses, foldable):
            stack.append(x)
            continue
        out.extend(stack)
        stack.clear()
        if isinstance(x, Each):
            # A loop's body folds on its own: nothing folds across its bounds
            body = Block("", (), x.body, Exit("", ()))
            x = replace(x, body=inline_block(body, uses, foldable).stmts)
        if i < last:
            out.append(x)
        else:
            term = x
    return replace(b, stmts=tuple(out), term=term)


def inline_graph(g: Graph, foldable: frozenset[str]) -> Graph:
    uses: dict[str, int] = {}
    for b in g.blocks:
        for x in (*b.stmts, b.term):
            for n in node_names(x):
                uses[n] = uses.get(n, 0) + 1
    return replace(g, blocks=tuple(inline_block(b, uses, foldable) for b in g.blocks))
