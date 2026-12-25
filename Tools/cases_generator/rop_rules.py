"""The emit-time rules of the trace compiler, declared in `.rop`
(Python/register_ops/lib/rules.rop; pyjit/design/jit.md "Optimizer").

The emitter runs the rules on each instruction a builder emits
(Python/jit/trace/passes/fold.c).  A `rule` declaration is one of two forms:

- an engine rule, `rule NAME in PASS on SELECTOR [operands_only] [true|false]
  c SYMBOL;`, a C function with the rule signature that the table applies to
  the ops the selector names (`pure`, `tests`, `any`, or one op).  `true` or
  `false` states that, for a mandatory rule on one Bool op, the function
  always answers that constant: the log compiler settles a branch on the op;
- a pattern rule, `rule NAME in PASS PATTERN [when CONDS] => RESULT;`, a
  rewrite of one pure instruction: the pattern names the instruction's op and
  the ops that define its operands, the conditions are facts, constants and
  identities of the pattern's values, and the result is one of its values, a
  constant or a new instruction.  A rule reads only operands' definitions,
  constants and facts, so it is operands-only by construction.

From the declarations, in file order, this module writes two deliberately
distinct C outputs sharing the `_PatternMatcherBase` matching logic:

1. `Python/jit/generated/generated_jit_rules.c.h` (`Matcher` / `write_rules`):
   the ordered Trace-JIT emit-time rule table (`_PyTrace_Rules[]`,
   `_PyTrace_RuleStart`, `_PyTrace_RuleOrder`) preserving exact declaration
   order, pass masks, `operands_only` metadata, and `_PyTraceRoots_Word`
   equivalence through `own.Dup` chains.
2. `Python/jit/generated/generated_jit_patterns.c.h` (`PurePatternMatcher` /
   `write_patterns`): emitter-agnostic `_PyJitPattern_*` matchers,
   `_PyJit_OpHasPatternRule`, and `_pyjit_simplify_pattern()` compiled once in
   `Python/jit/ir/simplify.c`, returning pure `_PyJitRewrite` descriptors
   applied atomically through `_PyJitSimplify_ApplyRewrite()` across Method
   EBB, Method DomTransfer, Method FwdSlots, and Trace Fold.

It also emits `_PyTrace_Identities` (`unbox(box(x)) => x`) for `_PyJitIR_Unboxed`.
`check` refuses a declaration with a span.
"""

from __future__ import annotations

import itertools
import re
from dataclasses import dataclass
from typing import TextIO

import rop_jit_ops
from generators_common import write_header
from rop_catalog import Effect
from rop_check import Program
from rop_model import (Branch, CallTerm, ConstCond, Diagnostic, EngineRule, FactCond, Let,
                       Name, NonNegCond, PatternApp, PatternNum, PatternTerm, PatternVar,
                       Publish, RepCond, RewriteRule, SameCond, SrcSpan, flat_stmts, successors)
from rop_print import Signatures, decl_lines
from rop_jit_ops import FACTS, Entry, Rep, fact_implies, op_id

# The passes a rule may name: `mandatory` is no pass (bit 0), the others are
# the rule passes of the registry (Python/trace_pass.c), whose mask bits are
# _PyTRACE_PASS_<NAME>
PASSES = ("mandatory", "fold", "cse", "guards", "forward", "load_cse")
SELECTORS = ("pure", "tests", "any")
C_SYMBOL = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
# The reps of a rule's constants and of the instructions a rule builds
SCALARS = frozenset((Rep.I64, Rep.BOOL, Rep.SCALED, Rep.SIZE, Rep.F64, Rep.ANY))
INTEGERS = frozenset((Rep.I64, Rep.BOOL, Rep.SCALED, Rep.SIZE, Rep.ANY))
CONST_OPS = frozenset(("const", "==", "!=", ">=", "<=", ">", "<"))
REP_CHECKS = {
    "Bool": "sp.ins[{r}].rep == _PyJIT_REP_BOOL",
    "I64": "sp.ins[{r}].rep == _PyJIT_REP_I64",
    "Size": "sp.ins[{r}].rep == _PyJIT_REP_SIZE",
    "Scaled51": "sp.ins[{r}].rep == _PyJIT_REP_SCALED",
    "F64": "sp.ins[{r}].rep == _PyJIT_REP_F64",
    "Ptr": "sp.ins[{r}].rep == _PyJIT_REP_PTR",
    "Word": "sp.ins[{r}].rep == _PyJIT_REP_WORD",
    "Int": "_PyJitRep_IsInt(sp.ins[{r}].rep)",
}


@dataclass(frozen=True)
class Found:
    """A declaration's finding, for `check`"""
    span: SrcSpan
    definition: str
    message: str


def rules_of(program: Program) -> list[RewriteRule | EngineRule]:
    """The declared rules in application order: the files' order, and each
    file's declaration order"""
    return [d for f in program.files for d in f.decls if isinstance(d, (RewriteRule, EngineRule))]


def pass_macro(pass_name: str) -> str:
    return "0" if pass_name == "mandatory" else f"_PyTRACE_PASS_{pass_name.upper()}"


# Checks

def compatible(a: Rep, b: Rep) -> bool:
    return (a is b or Rep.ANY in (a, b)
            or (a in (Rep.I64, Rep.SIZE) and b in (Rep.I64, Rep.SIZE)))


class Checker:
    def __init__(self, program: Program) -> None:
        self.program = program
        self.entries = {e.name: e for e in rop_jit_ops.table(program)[0]}
        self.found: list[Found] = []

    def report(self, span: SrcSpan, rule: str, message: str) -> None:
        self.found.append(Found(span, rule, message))

    def entry(self, rule: str, app: PatternApp) -> Entry | None:
        e = self.entries.get(app.op)
        if e is None:
            self.report(app.span, rule, f"{app.op} is no op of the trace table")
        return e

    def case_index(self, rule: str, app: PatternApp, e: Entry) -> int | None:
        """The index of the case a pattern names: None for an op with one
        result"""
        x = self.program.externs.get(e.name)
        names = rop_jit_ops.case_names(x) if x is not None else [None]
        if app.case is None:
            if len(names) > 1:
                self.report(app.span, rule, f"{app.op} has cases; name the one that gives "
                            f"the value ({', '.join(str(n) for n in names)})")
            return None
        if app.case not in names:
            self.report(app.span, rule, f"{app.op} has no case {app.case}")
            return None
        return names.index(app.case)


def result_rep(e: Entry, case: int | None) -> Rep:
    return e.cases[case or 0]


def check_rule(c: Checker, rule: RewriteRule) -> None:
    root = c.entry(rule.name, rule.pattern)
    if root is None:
        return
    binds: dict[str, Rep] = {}
    if not root.pure or root.effects:
        c.report(rule.pattern.span, rule.name, f"{root.name} is not a pure op without effects: "
                 "a rule removes the instruction it matches")
    root_case = c.case_index(rule.name, rule.pattern, root)
    if len(rule.pattern.args) != len(root.args) or not root.args:
        c.report(rule.pattern.span, rule.name, f"{root.name} takes {len(root.args)} operands; "
                 f"the pattern has {len(rule.pattern.args)}")
        return
    producers: dict[str, Entry] = {}
    for arg, want in zip(rule.pattern.args, root.args):
        check_pattern(c, rule, arg, want, binds, producers)
    for cond in rule.conds:
        check_cond(c, rule, cond, binds)
    want = result_rep(root, root_case)
    check_result(c, rule, rule.result, want, binds, producers)


def check_pattern(c: Checker, rule: RewriteRule, term: PatternTerm, want: Rep,
                  binds: dict[str, Rep], producers: dict[str, Entry]) -> None:
    """A pattern's operand that fills a slot of rep `want`"""
    if isinstance(term, PatternNum):
        if want not in INTEGERS:
            c.report(term.span, rule.name, f"a constant fills a slot of rep {want.name}")
        return
    if isinstance(term, PatternVar):
        if term.name in binds:
            if not compatible(binds[term.name], want):
                c.report(term.span, rule.name, f"%{term.name} is a {binds[term.name].name} "
                         f"here and a {want.name} before")
            return
        binds[term.name] = want
        return
    e = c.entry(rule.name, term)
    if e is None:
        return
    case = c.case_index(rule.name, term, e)
    if len(term.args) != len(e.args) or not e.args:
        c.report(term.span, rule.name, f"{e.name} takes {len(e.args)} operands; the pattern "
                 f"has {len(term.args)}")
        return
    made = result_rep(e, case)
    if not compatible(made, want):
        c.report(term.span, rule.name, f"{e.name} gives a {made.name}; the slot is a "
                 f"{want.name}")
    for arg, w in zip(term.args, e.args):
        check_pattern(c, rule, arg, w, binds, producers)


def check_cond(c: Checker, rule: RewriteRule, cond, binds: dict[str, Rep]) -> None:
    if isinstance(cond, FactCond):
        names = cond.fact.subjects
    elif isinstance(cond, (ConstCond, RepCond, NonNegCond)):
        names = (cond.var,)
    else:
        names = (cond.a, cond.b)
    for n in names:
        if n not in binds:
            c.report(cond.span, rule.name, f"%{n} is not a value of the pattern")
    if isinstance(cond, FactCond):
        f = cond.fact
        if f.fact not in FACTS or len(f.subjects) != 1:
            c.report(cond.span, rule.name, f"{f.fact} is not a fact of one value that the "
                     "trace states")
    elif isinstance(cond, ConstCond):
        if cond.op not in CONST_OPS:
            c.report(cond.span, rule.name, f"unknown constant predicate {cond.op!r}")
    elif isinstance(cond, RepCond):
        if cond.rep not in REP_CHECKS:
            c.report(cond.span, rule.name, f"{cond.rep} is not a representation "
                     f"({', '.join(REP_CHECKS)})")
    elif isinstance(cond, SameCond) and cond.a == cond.b:
        c.report(cond.span, rule.name, f"%{cond.a} == %{cond.a} is always true")


def check_result(c: Checker, rule: RewriteRule, term: PatternTerm, want: Rep,
                 binds: dict[str, Rep], producers: dict[str, Entry]) -> None:
    if isinstance(term, PatternNum):
        if want not in INTEGERS:
            c.report(term.span, rule.name, f"the result is a {want.name}, not a constant")
        return
    if isinstance(term, PatternVar):
        if term.name not in binds:
            c.report(term.span, rule.name, f"%{term.name} is not a value of the pattern")
        elif not compatible(binds[term.name], want):
            c.report(term.span, rule.name, f"the result is a {binds[term.name].name}; "
                     f"the matched op gives a {want.name}")
        return
    e = c.entry(rule.name, term)
    if e is None:
        return
    if not e.pure or e.effects or len(e.cases) != 1 or e.imm is not None:
        c.report(term.span, rule.name, f"{e.name} cannot be built by a rule: a pure op of one "
                 "result and no immediate")
        return
    if e.cases[0] not in SCALARS:
        c.report(term.span, rule.name, f"{e.name} gives a {e.cases[0].name}: a rule builds only "
                 "scalar values")
    if len(term.args) != len(e.args):
        c.report(term.span, rule.name, f"{e.name} takes {len(e.args)} operands; the result "
                 f"has {len(term.args)}")
        return
    if not compatible(e.cases[0], want):
        c.report(term.span, rule.name, f"{e.name} gives a {e.cases[0].name}; the matched op "
                 f"gives a {want.name}")
    for k, (arg, w) in enumerate(zip(term.args, e.args)):
        check_result(c, rule, arg, w, binds, producers)
        for fact, operand, _ in e.requires:
            if operand == k:
                check_witness(c, rule, term, arg, fact)


def check_witness(c: Checker, rule: RewriteRule, app: PatternApp, arg: PatternTerm,
                  fact) -> None:
    """The fact that the built op requires of an operand holds: a `when`
    condition states it of a value, or the built operand's own op ensures it"""
    if isinstance(arg, PatternNum):
        return
    if isinstance(arg, PatternVar):
        for cond in rule.conds:
            if (isinstance(cond, FactCond) and cond.fact.subjects == (arg.name,)
                    and cond.fact.fact in FACTS
                    and fact in fact_implies(c.program, FACTS[cond.fact.fact])[0]):
                return
    elif isinstance(arg, PatternApp):
        made = c.entries.get(arg.op)
        if made is not None and any(f == fact and subject == rop_jit_ops.RESULT
                                    for _, f, subject, _ in made.ensures):
            return
    c.report(arg.span, rule.name, f"{app.op} requires {fact.name} of this operand; a `when` "
             "condition or the operand's op must state it")


# Recognized engine-rule soundness witnesses mapped to whether the witness
# emits memory reads (memory-reading witnesses may not declare operands_only).
ENGINE_WITNESSES: dict[str, bool] = {
    "enumerate_uncounted_pair": True,
}

# Effects that make a branch successor observable when an engine rule rewrites
# the branch predicate (a rule that can kill such a branch must carry a witness).
OBSERVABLE_BRANCH_EFFECTS = frozenset((
    Effect.releases,
    Effect.writes,
    Effect.runs_python,
    Effect.raises,
    Effect.switches_frame,
))


def _block_observable_effects(program: Program, block) -> set[str]:
    found: set[str] = set()
    for stmt in flat_stmts(block.stmts):
        if isinstance(stmt, Publish):
            if stmt.debts:
                found.add("Publish retire")
        elif isinstance(stmt, Let):
            callee_name = stmt.value.callee
            if callee_name == "own.Close":
                found.add("own.Close")
                continue
            callee = program.externs.get(callee_name) or program.macros.get(callee_name)
            if callee is not None:
                effs = callee.contract.effect_set & OBSERVABLE_BRANCH_EFFECTS
                found.update(e.value for e in effs)
                if callee.contract.spends:
                    found.add("spends")
    if isinstance(block.term, CallTerm):
        callee = program.externs.get(block.term.callee) or program.macros.get(block.term.callee)
        if callee is not None:
            effs = callee.contract.effect_set & OBSERVABLE_BRANCH_EFFECTS
            found.update(e.value for e in effs)
            if callee.contract.spends:
                found.add("spends")
    return found


def _reachable_from(blocks: dict[str, object], start: str) -> set[str]:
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


def _branch_exclusive_effects(program: Program, op_name: str) -> list[tuple[str, str, tuple[str, ...]]]:
    """For every cf.Branch controlled by `op_name` in any arm or macro, return
    `(definition, target_label, sorted_effects)` for any exclusive branch side
    that carries observable release/write effects."""
    hits: list[tuple[str, str, tuple[str, ...]]] = []
    graphs = [(name, arm.graph) for name, arm in program.arms.items()]
    graphs.extend((name, arm.graph) for name, arm in program.completions.items())
    graphs.extend((name, mac.graph) for name, mac in program.macros.items()
                  if mac.graph is not None)
    for defn, graph in graphs:
        blocks = {b.label: b for b in graph.blocks}
        defined_by_op: set[str] = set()
        for b in graph.blocks:
            for stmt in flat_stmts(b.stmts):
                if isinstance(stmt, Let) and stmt.value.callee == op_name:
                    defined_by_op.add(stmt.name)
        if not defined_by_op:
            continue
        for b in graph.blocks:
            t = b.term
            if not (isinstance(t, Branch) and isinstance(t.cond, Name)
                    and t.cond.name in defined_by_op):
                continue
            true_lab = t.if_true.target.label if t.if_true.target is not None else None
            false_lab = t.if_false.target.label if t.if_false.target is not None else None
            if true_lab == false_lab:
                continue
            reach_t = _reachable_from(blocks, true_lab) if true_lab is not None else set()
            reach_f = _reachable_from(blocks, false_lab) if false_lab is not None else set()
            for side_lab, exclusive in ((true_lab, reach_t - reach_f),
                                        (false_lab, reach_f - reach_t)):
                if side_lab is None:
                    continue
                effs: set[str] = set()
                for lab in exclusive:
                    effs |= _block_observable_effects(program, blocks[lab])
                if effs:
                    hits.append((defn, side_lab, tuple(sorted(effs))))
    return hits


def check_engine(c: Checker, rule: EngineRule) -> None:
    if rule.selector in SELECTORS:
        pass
    elif rule.selector not in c.entries:
        c.report(rule.span, rule.name, f"{rule.selector} is no op of the trace table (or "
                 f"{', '.join(SELECTORS)})")
    if not C_SYMBOL.fullmatch(rule.symbol):
        c.report(rule.span, rule.name, f"{rule.symbol} is not a C symbol")
    if rule.witness is not None:
        if rule.witness not in ENGINE_WITNESSES:
            known = ", ".join(sorted(ENGINE_WITNESSES))
            c.report(rule.span, rule.name, f"unknown engine-rule witness {rule.witness!r} "
                     f"(known: {known})")
        elif rule.operands_only and ENGINE_WITNESSES[rule.witness]:
            c.report(rule.span, rule.name, f"rule with memory-reading witness({rule.witness}) "
                     "cannot declare operands_only")
    entry = c.entries.get(rule.selector)
    if rule.constant is not None:
        if entry is None or entry.cases != (Rep.BOOL,):
            c.report(rule.span, rule.name, "a constant rule names one op with a Bool result")
        elif not entry.pure or entry.effects:
            c.report(rule.span, rule.name, f"a constant rule cannot fold non-pure or "
                     f"effectful op {rule.selector}")
        if rule.pass_name != "mandatory":
            c.report(rule.span, rule.name, "a constant rule is mandatory: a pass mask must not "
                     "unsettle the branches that rely on it")
    elif (rule.pass_name == "fold" and rule.selector not in SELECTORS and
          entry is not None and (not entry.pure or entry.effects)):
        c.report(rule.span, rule.name, f"a fold rule cannot target non-pure or "
                 f"effectful op {rule.selector}")
    if rule.pass_name == "mandatory" and rule.selector not in SELECTORS and entry is not None:
        hits = _branch_exclusive_effects(c.program, rule.selector)
        if hits and rule.witness is None:
            defn, side_lab, effs = hits[0]
            c.report(rule.span, rule.name,
                     f"mandatory engine rule on {rule.selector} controls cf.Branch in {defn} "
                     f"whose successor ^{side_lab} has observable effects ({', '.join(effs)}): "
                     "declare witness(...)")


def check(program: Program) -> tuple[Diagnostic, ...]:
    """The findings on the program's rule declarations"""
    if not rules_of(program):
        return ()
    c = Checker(program)
    seen: dict[str, SrcSpan] = {}
    patterns: dict[str, str] = {}
    sigs = Signatures.of(program.files)
    for rule in rules_of(program):
        if rule.name in seen:
            c.report(rule.span, rule.name, f"rule {rule.name} is declared twice; first at "
                     f"{seen[rule.name]}")
        seen.setdefault(rule.name, rule.span)
        if rule.pass_name not in PASSES:
            c.report(rule.span, rule.name, f"{rule.pass_name} is no rule pass "
                     f"({', '.join(PASSES)})")
        if isinstance(rule, EngineRule):
            check_engine(c, rule)
            continue
        before = len(c.found)
        check_rule(c, rule)
        if len(c.found) == before:
            key = "\n".join(decl_lines(rule, sigs)[1:])
            if key in patterns:
                c.report(rule.span, rule.name, f"the same rewrite as {patterns[key]}")
            patterns.setdefault(key, rule.name)
    return tuple(Diagnostic(f.span, f.definition, f.message) for f in c.found)


# Generation

def operand_orders(term: PatternTerm, entries: dict[str, Entry]) -> list[PatternTerm]:
    """The pattern with each commutative op's operands in each order, the
    pattern as written first"""
    if not isinstance(term, PatternApp):
        return [term]
    e = entries[term.op]
    orders = [tuple(a) for a in itertools.product(*(operand_orders(a, entries)
                                                    for a in term.args))]
    if e.commutative and len(term.args) == 2:
        orders += [(b, a) for a, b in orders]
    out: list[PatternTerm] = []
    for args in orders:
        t = PatternApp(term.op, term.case, args, term.span)
        if t not in out:
            out.append(t)
    return out


class _PatternMatcherBase:
    """Shared pattern-traversal and view-liveness helpers used by both
    `Matcher` (Trace emit-time rule table) and `PurePatternMatcher`
    (emitter-agnostic `_PyJitRewrite` simplifier)."""

    miss_return: str = "0"

    def __init__(self, program: Program, entries: dict[str, Entry], rule: RewriteRule,
                 pattern: PatternApp) -> None:
        self.program = program
        self.entries = entries
        self.rule = rule
        self.pattern = pattern
        self.lines: list[str] = []
        self.refs: dict[str, str] = {}      # a pattern value's C name
        self.nviews = 0

    def case_of(self, app: PatternApp) -> int | None:
        if app.case is None:
            return None
        x = self.program.externs[app.op]
        return rop_jit_ops.case_names(x).index(app.case)

    def emit(self, line: str) -> None:
        self.lines.append("    " + line)

    def miss(self, test: str) -> None:
        self.emit(f"if ({test}) {{")
        self.emit(f"    return {self.miss_return};")
        self.emit("}")

    def match_args(self, app: PatternApp, view: str) -> None:
        e = self.entries[app.op]
        for arg, name in zip(app.args, e.names):
            self.match(arg, f"{view}.{name}")

    def view_needed(self, app: PatternApp) -> bool:
        if not app.args:
            return False
        used = set()
        for c in self.rule.conds:
            if isinstance(c, FactCond):
                used.update(c.fact.subjects)
            elif isinstance(c, (ConstCond, RepCond, NonNegCond)):
                used.add(c.var)
            elif isinstance(c, SameCond):
                used.add(c.a)
                used.add(c.b)
        def walk_res(t: PatternTerm) -> None:
            if isinstance(t, PatternVar):
                used.add(t.name)
            elif isinstance(t, PatternApp):
                for a in t.args:
                    walk_res(a)
        walk_res(self.rule.result)
        counts: dict[str, int] = {}
        def count_pat(t: PatternTerm) -> None:
            if isinstance(t, PatternVar):
                counts[t.name] = counts.get(t.name, 0) + 1
            elif isinstance(t, PatternApp):
                for a in t.args:
                    count_pat(a)
        count_pat(self.pattern)
        for a in app.args:
            if not isinstance(a, PatternVar):
                return True
            if a.name in used or counts.get(a.name, 0) > 1:
                return True
        return False

    def match(self, term: PatternTerm, ref: str) -> None:
        raise NotImplementedError


class Matcher(_PatternMatcherBase):
    """The C of one trace emit-time pattern rule in one operand order."""

    miss_return = "_PyTRACE_RULE_NEXT"

    def __init__(self, program: Program, entries: dict[str, Entry], rule: RewriteRule,
                 pattern: PatternApp) -> None:
        super().__init__(program, entries, rule, pattern)
        self.ntemps = 0

    def match(self, term: PatternTerm, ref: str) -> None:
        if isinstance(term, PatternVar):
            if term.name in self.refs:
                self.miss(f"_PyTraceRoots_Word(&em->roots, {ref}) != "
                          f"_PyTraceRoots_Word(&em->roots, {self.refs[term.name]})")
            else:
                self.refs[term.name] = ref
            return
        if isinstance(term, PatternNum):
            self.miss(f"!rule_is_const(ir, {ref}, {term.value})")
            return
        k = self.nviews
        self.nviews += 1
        self.emit(f"const _PyJitIns *p{k} = &sp.ins[{ref}];")
        self.miss(f"p{k}->op != {op_id(term.op)}")
        case = self.case_of(term)
        if case is not None:
            self.miss(f"p{k}->imm != {case}")
        if self.view_needed(term):
            self.emit(f"_PyJitV_{view_name(term.op)} v{k} = "
                      f"_PyJitV_{view_name(term.op)}_from(p{k}, _PyJitSpan_Operands(sp, p{k}));")
            self.match_args(term, f"v{k}")

    def cond(self, cond) -> None:
        if isinstance(cond, FactCond):
            f = cond.fact
            ty = f"(const void *)&{f.type_arg.value}" if f.type_arg is not None else "NULL"
            fact = f"_PyJIT_FACT_{FACTS[f.fact].name}"
            self.miss(f"_PyJitFacts_Decide(_PyTraceEmit_Facts(em), {fact}, {ty}, "
                      f"{self.refs[f.subjects[0]]}, sp.n) != 1")
        elif isinstance(cond, ConstCond):
            r = self.refs[cond.var]
            if cond.op == "const":
                self.miss(f"!is_const(ir, {r})")
            elif cond.op == "==":
                self.miss(f"!rule_is_const(ir, {r}, {cond.value})")
            elif cond.op == "!=":
                self.miss(f"!rule_is_const_other(ir, {r}, {cond.value})")
            else:
                self.miss(f"!(is_const(ir, {r}) && "
                          f"_PyJitV_core_Const_sp(sp, {r}).value {cond.op} {cond.value}LL)")
        elif isinstance(cond, RepCond):
            r = self.refs[cond.var]
            self.miss(f"!({REP_CHECKS[cond.rep].format(r=r)})")
        elif isinstance(cond, NonNegCond):
            self.miss(f"!_PyJitSimplify_IsNonNeg(ir, {self.refs[cond.var]})")
        else:
            self.miss(f"_PyTraceRoots_Word(&em->roots, {self.refs[cond.a]}) != "
                      f"_PyTraceRoots_Word(&em->roots, {self.refs[cond.b]})")

    def build(self, term: PatternTerm, want: str) -> str:
        """The C expression of a result's value: a reference, which is
        _PyJIT_NO_REF after an error (the caller checks `ir->error`)"""
        if isinstance(term, PatternVar):
            return self.refs[term.name]
        if isinstance(term, PatternNum):
            return f"_PyTraceEmit_Const(em, {want}, {term.value})"
        e = self.entries[term.op]
        names = []
        for arg, rep in zip(term.args, e.args):
            want_arg = (f"_PyJIT_REP_{rep.name}" if rep is not Rep.ANY
                        else "_PyJIT_REP_I64")
            expr = self.build(arg, want_arg)
            if isinstance(arg, PatternVar):
                names.append(expr)
                continue
            t = f"t{self.ntemps}"
            self.ntemps += 1
            self.emit(f"_PyJitRef {t} = {expr};")
            self.emit(f"if ({t} == _PyJIT_NO_REF) {{")
            self.emit("    return _PyJIT_NO_REF;")
            self.emit("}")
            names.append(t)
        n = f"n{self.ntemps}"
        self.ntemps += 1
        rep = (f"_PyJIT_REP_{e.cases[0].name}" if e.cases[0] is not Rep.ANY
               else f"_PyJitIR_Span(em->ir).ins[{names[0]}].rep")
        self.emit(f"_PyJitNode {n} = _PyJitB_{view_name(term.op)}({', '.join(names)});")
        self.emit(f"{n}.ins.rep = {rep};")
        self.emit(f"{n}.ins.own = _PyJIT_OWN_NONE;")
        return f"_PyTraceEmit(em, &{n}.ins, {n}.args)"

    def function(self, name: str) -> str:
        view = view_name(self.pattern.op)
        case = self.case_of(self.pattern)
        self.emit(f"_PyJitV_{view} v = _PyJitV_{view}_from(proto, args);")
        if case is not None:
            self.miss(f"proto->imm != {case}")
        self.match_args(self.pattern, "v")
        for cond in self.rule.conds:
            self.cond(cond)
        if isinstance(self.rule.result, PatternVar):
            root_rep = result_rep(self.entries[self.pattern.op], case)
            if root_rep in (Rep.WORD, Rep.ANY):
                r = self.refs[self.rule.result.name]
                self.miss(f"proto->own != _PyJIT_OWN_NONE && sp.ins[{r}].own != proto->own")
        self.emit("em->stats.folds++;")
        result = self.build(self.rule.result, "result_rep(ir, proto, args)")
        self.emit(f"return {result};")
        body = "\n".join(self.lines)
        prefix = ""
        needs_sp = re.search(r"\bsp\b", body) is not None
        needs_ir = needs_sp or re.search(r"\bir\b", body) is not None
        if needs_ir:
            prefix += "    const _PyJitIR *ir = em->ir;\n"
        if needs_sp:
            prefix += "    JitInsSpan sp = _PyJitIR_Span(ir);\n"
        body = prefix + body
        return ("static _PyJitRef\n"
                f"{name}(_PyTraceEmitter *em, _PyJitIns *proto, _PyJitRef *args)\n{{\n"
                + body + "\n}\n")


def view_name(op: str) -> str:
    return op.replace(".", "_")


def selects(rule: RewriteRule | EngineRule, entries: list[Entry]) -> list[str]:
    if isinstance(rule, RewriteRule):
        return [rule.pattern.op]
    if rule.selector == "any":
        return [e.name for e in entries]
    if rule.selector == "pure":
        return [e.name for e in entries if e.pure]
    if rule.selector == "tests":
        return [e.name for e in entries if e.tests]
    return [rule.selector]


# The helpers that a matcher calls, written where one does (is_const is
# trace_fold.c's)
HELPERS = {
    "rule_is_const": """\
/* Whether r is the constant v */
static int
rule_is_const(const _PyJitIR *ir, _PyJitRef r, int64_t v)
{
    return is_const(ir, r) && _PyJitV_core_Const_of(ir, r).value == v;
}
""",
    "rule_is_const_other": """\
/* Whether r is a constant other than v */
static int
rule_is_const_other(const _PyJitIR *ir, _PyJitRef r, int64_t v)
{
    return is_const(ir, r) && _PyJitV_core_Const_of(ir, r).value != v;
}
""",
}


@dataclass(frozen=True)
class Function:
    """A rule's C function in the table: the rule, the function's name, the
    name the table shows, and its text ("" for an engine rule's own
    function); a pattern rule has one for each operand order"""
    rule: RewriteRule | EngineRule
    symbol: str
    name: str
    text: str


def matchers(program: Program, entries: dict[str, Entry]) -> list[Function]:
    out = []
    for rule in rules_of(program):
        if isinstance(rule, EngineRule):
            out.append(Function(rule, rule.symbol, rule.name, ""))
            continue
        for k, pattern in enumerate(operand_orders(rule.pattern, entries)):
            shown = rule.name + (f"_{k}" if k else "")
            symbol = f"_PyTraceRule_{shown}"
            out.append(Function(rule, symbol, shown,
                                Matcher(program, entries, rule, pattern).function(symbol)))
    return out


def write_rules(out: TextIO, program: Program, sources: list[str]) -> None:
    write_header(__file__, sources, out)
    entries_list = rop_jit_ops.table(program)[0]
    entries = {e.name: e for e in entries_list}
    fns = matchers(program, entries)
    out.write("/* The emit-time rules (rules.rop), included by Python/trace_fold.c: the\n"
              " * matchers of the pattern rules, the rule table in application order, and\n"
              " * for each op the rules that apply to it */\n\n")
    engines = sorted({f.symbol for f in fns if not f.text})
    for name in engines:
        out.write(f"extern _PyJitRef {name}(_PyTraceEmitter *em, _PyJitIns *proto,\n"
                  f"{' ' * (len(name) + 24)}_PyJitRef *args);\n")
    out.write("\n")
    text = "".join(f.text for f in fns)
    for helper, body in HELPERS.items():
        if f"{helper}(" in text:
            out.write(body + "\n")
    for f in fns:
        if f.text:
            out.write(f.text + "\n")
    out.write(f"#define _PyTRACE_NRULES {len(fns)}\n\n"
              "static const _PyTraceRule _PyTrace_Rules[_PyTRACE_NRULES] = {\n")
    for f in fns:
        only = int(isinstance(f.rule, RewriteRule) or f.rule.operands_only)
        out.write(f'    {{{pass_macro(f.rule.pass_name)}, {only}, {f.symbol}, "{f.name}"}},\n')
    out.write("};\n\n")
    by_op: dict[str, list[int]] = {e.name: [] for e in entries_list}
    for k, f in enumerate(fns):
        for op in selects(f.rule, entries_list):
            by_op[op].append(k)
    order: list[int] = []
    starts: list[int] = []
    for e in entries_list:
        starts.append(len(order))
        order += by_op[e.name]
    starts.append(len(order))
    out.write("/* The rules of op i are _PyTrace_RuleOrder[_PyTrace_RuleStart[i] ..\n"
              " * _PyTrace_RuleStart[i + 1]) */\n"
              f"static const uint16_t _PyTrace_RuleStart[_PyJIT_OP_COUNT + 1] = {{\n")
    for i in range(0, len(starts), 16):
        out.write("    " + ", ".join(str(s) for s in starts[i:i + 16]) + ",\n")
    idx_t = "uint16_t" if len(fns) > 255 else "uint8_t"
    out.write("};\n"
              f"static const {idx_t} _PyTrace_RuleOrder[{max(1, len(order))}] = {{\n")
    for i in range(0, max(1, len(order)), 24):
        out.write("    " + ", ".join(str(k) for k in (order or [0])[i:i + 24]) + ",\n")
    out.write("};\n")


def count_rhs_ops(term: PatternTerm) -> int:
    """Number of PatternApp nodes in a rewrite rule's RHS (or 99 if any op has >2 args)."""
    if isinstance(term, (PatternVar, PatternNum)):
        return 0
    if len(term.args) > 2:
        return 99
    return 1 + sum(count_rhs_ops(a) for a in term.args)


def is_pure_ir_rule(rule: RewriteRule) -> bool:
    """Whether a pattern rule can be lowered into `_PyJitSimplify_Pattern()`:
    supports all `when` conditions (including FactCond via optional
    `_PyJitFactQuery` and `nonneg`) and 0..2 chained pure ops on the RHS."""
    return count_rhs_ops(rule.result) <= 2


class PurePatternMatcher(_PatternMatcherBase):
    """Emit a shared-IR match function inside `_pyjit_simplify_pattern()` for
    one pattern rule in one operand order (zero _PyTraceEmitter coupling,
    supporting optional `_PyJitFactQuery` and up to 2 chained RHS ops)."""

    miss_return = "0"

    def __init__(self, program: Program, entries: dict[str, Entry],
                 rule: RewriteRule, pattern: PatternApp) -> None:
        super().__init__(program, entries, rule, pattern)
        self.has_facts = any(isinstance(c, FactCond) for c in rule.conds)
        self.uses_has_const = False
        self.uses_const = False
        self.uses_const_other = False
        self.checked_fq = False

    def match(self, term: PatternTerm, ref: str) -> None:
        if isinstance(term, PatternVar):
            if term.name in self.refs:
                self.miss(f"{ref} != {self.refs[term.name]}")
            else:
                self.refs[term.name] = ref
            return
        if isinstance(term, PatternNum):
            self.uses_const = True
            self.miss(f"!_pyjit_pat_is_const(ir, {ref}, {term.value}LL)")
            return
        k = self.nviews
        self.nviews += 1
        self.miss(f"{ref} >= sp.n")
        self.emit(f"const _PyJitIns *p{k} = &sp.ins[{ref}];")
        self.miss(f"p{k}->op != {op_id(term.op)}")
        case = self.case_of(term)
        if case is not None:
            self.miss(f"p{k}->imm != {case}")
        if self.view_needed(term):
            self.emit(f"_PyJitV_{view_name(term.op)} v{k} = "
                      f"_PyJitV_{view_name(term.op)}_from(p{k}, _PyJitSpan_Operands(sp, p{k}));")
            self.match_args(term, f"v{k}")

    def cond(self, cond) -> None:
        if isinstance(cond, FactCond):
            if not self.checked_fq:
                self.checked_fq = True
                self.miss("fq == NULL || fq->query == NULL")
            f = cond.fact
            r = self.refs[f.subjects[0]]
            ty = f"(const void *)&{f.type_arg.value}" if f.type_arg is not None else "NULL"
            fact = f"_PyJIT_FACT_{FACTS[f.fact].name}"
            self.emit("{")
            self.emit("    int fi = 0;")
            self.emit(f"    if (fq->query(fq->ctx, {fact}, {ty}, {r}, &fi) != 1) {{")
            self.emit("        return 0;")
            self.emit("    }")
            self.emit("    used_in |= fi;")
            self.emit("}")
        elif isinstance(cond, ConstCond):
            r = self.refs[cond.var]
            if cond.op == "const":
                self.uses_has_const = True
                self.miss(f"!_pyjit_pat_has_const(ir, {r})")
            elif cond.op == "==":
                self.uses_const = True
                self.miss(f"!_pyjit_pat_is_const(ir, {r}, {cond.value}LL)")
            elif cond.op == "!=":
                self.uses_const_other = True
                self.miss(f"!_pyjit_pat_is_const_other(ir, {r}, {cond.value}LL)")
            else:
                self.uses_has_const = True
                self.miss(f"!(_pyjit_pat_has_const(ir, {r}) && "
                          f"_PyJitV_core_Const_of(ir, {r}).value {cond.op} {cond.value}LL)")
        elif isinstance(cond, RepCond):
            r = self.refs[cond.var]
            self.miss(f"{r} >= sp.n || !({REP_CHECKS[cond.rep].format(r=r)})")
        elif isinstance(cond, NonNegCond):
            r = self.refs[cond.var]
            self.miss(f"!_PyJitSimplify_IsNonNeg(ir, {r})")
        elif isinstance(cond, SameCond):
            self.miss(f"{self.refs[cond.a]} != {self.refs[cond.b]}")
        else:
            raise AssertionError(f"unsupported condition {cond!r}")

    def commit_fact_used_in(self) -> None:
        if self.has_facts:
            self.emit("if (fq->out_from_in != NULL && used_in) {")
            self.emit("    *fq->out_from_in = 1;")
            self.emit("}")

    def collect_rhs_ops(self, app: PatternApp, is_root: bool,
                        out_ops: list[str]) -> str:
        """Emit `_PyJitRewriteOp` initializers in post-order into `out_ops`.
        Returns the `_PyJitRef` expression for this op's result."""
        e = self.entries[app.op]
        arg_exprs: list[str] = []
        crep_exprs: list[str] = []
        cval_exprs: list[str] = []
        first_var_ref: str | None = None
        for arg, want_rep in zip(app.args, e.args):
            if isinstance(arg, PatternVar):
                r = self.refs[arg.name]
                self.miss(f"{r} >= sp.n")
                if first_var_ref is None:
                    first_var_ref = r
                arg_exprs.append(r)
                crep_exprs.append("_PyJIT_REP_NONE")
                cval_exprs.append("0")
            elif isinstance(arg, PatternNum):
                arg_exprs.append("_PyJIT_REWRITE_IMM")
                crep = (f"_PyJIT_REP_{want_rep.name}" if want_rep is not Rep.ANY
                        else "_PyJIT_REP_I64")
                crep_exprs.append(crep)
                cval_exprs.append(f"{arg.value}LL")
            else:
                assert isinstance(arg, PatternApp)
                sub_ref = self.collect_rhs_ops(arg, False, out_ops)
                arg_exprs.append(sub_ref)
                crep_exprs.append("_PyJIT_REP_NONE")
                cval_exprs.append("0")
        if e.cases[0] is not Rep.ANY:
            rep_expr = f"_PyJIT_REP_{e.cases[0].name}"
        elif is_root:
            fallback = (f"sp.ins[{first_var_ref}].rep" if first_var_ref is not None
                        else ("out->ops[0].rep" if out_ops else "_PyJIT_REP_I64"))
            rep_expr = f"(proto->rep != _PyJIT_REP_NONE ? proto->rep : {fallback})"
        else:
            rep_expr = (f"sp.ins[{first_var_ref}].rep" if first_var_ref is not None
                        else "_PyJIT_REP_I64")
        while len(arg_exprs) < 2:
            arg_exprs.append("_PyJIT_NO_REF")
            crep_exprs.append("_PyJIT_REP_NONE")
            cval_exprs.append("0")
        idx = len(out_ops)
        out_ops.append(
            f"out->ops[{idx}] = (_PyJitRewriteOp){{"
            f".op = {op_id(app.op)}, .rep = {rep_expr}, .nargs = {len(app.args)}, "
            f".args = {{{arg_exprs[0]}, {arg_exprs[1]}}}, "
            f".const_rep = {{{crep_exprs[0]}, {crep_exprs[1]}}}, "
            f".const_val = {{{cval_exprs[0]}, {cval_exprs[1]}}}}};"
        )
        return "_PyJIT_REWRITE_TEMP0"

    def function(self, name: str) -> str:
        view = view_name(self.pattern.op)
        case = self.case_of(self.pattern)
        self.emit(f"_PyJitV_{view} v = _PyJitV_{view}_from(proto, args);")
        if case is not None:
            self.miss(f"proto->imm != {case}")
        if self.has_facts:
            self.emit("int used_in = 0;")
        self.match_args(self.pattern, "v")
        for cond in self.rule.conds:
            self.cond(cond)
        res = self.rule.result
        if isinstance(res, PatternVar):
            r = self.refs[res.name]
            is_const_var = any(isinstance(c, ConstCond) and c.var == res.name
                               for c in self.rule.conds)
            self.miss(f"{r} >= sp.n")
            root_rep = result_rep(self.entries[self.pattern.op], case)
            if root_rep in (Rep.WORD, Rep.ANY):
                self.miss(f"proto->own != _PyJIT_OWN_NONE && sp.ins[{r}].own != proto->own")
            if is_const_var:
                self.emit(f"if (proto->rep != _PyJIT_REP_NONE && sp.ins[{r}].rep != proto->rep) {{")
                if self.has_facts:
                    self.emit("    if (fq->out_from_in != NULL && used_in) {")
                    self.emit("        *fq->out_from_in = 1;")
                    self.emit("    }")
                self.emit("    out->kind = _PyJIT_REWRITE_CONST;")
                self.emit("    out->rep = proto->rep;")
                self.emit(f"    out->imm = _PyJitV_core_Const_sp(sp, {r}).value;")
                self.emit("    return 1;")
                self.emit("}")
            else:
                self.miss(f"proto->rep != _PyJIT_REP_NONE && sp.ins[{r}].rep != proto->rep")
            self.commit_fact_used_in()
            self.emit("out->kind = _PyJIT_REWRITE_REF;")
            self.emit(f"out->ref = {r};")
            self.emit("return 1;")
        elif isinstance(res, PatternNum):
            root_e = self.entries[self.pattern.op]
            root_rep = result_rep(root_e, case)
            rep_expr = (f"_PyJIT_REP_{root_rep.name}" if root_rep is not Rep.ANY
                        else "(proto->rep != _PyJIT_REP_NONE ? proto->rep : "
                             "(proto->nargs ? sp.ins[args[0]].rep : _PyJIT_REP_I64))")
            self.commit_fact_used_in()
            self.emit("out->kind = _PyJIT_REWRITE_CONST;")
            self.emit(f"out->rep = {rep_expr};")
            self.emit(f"out->imm = {res.value}LL;")
            self.emit("return 1;")
        else:
            assert isinstance(res, PatternApp)
            op_inits: list[str] = []
            self.collect_rhs_ops(res, True, op_inits)
            self.emit("out->kind = _PyJIT_REWRITE_OPS;")
            self.emit(f"out->nops = {len(op_inits)};")
            for stmt in op_inits:
                self.emit(stmt)
            self.commit_fact_used_in()
            self.emit("return 1;")
        fq_param = ", const _PyJitFactQuery *fq" if self.has_facts else ""
        body = "\n".join(self.lines)
        if re.search(r"\bsp\b", body) is not None:
            body = "    JitInsSpan sp = _PyJitIR_Span(ir);\n" + body
        return ("static inline int\n"
                f"{name}(const _PyJitIR *ir, const _PyJitIns *proto, "
                f"const _PyJitRef *args{fq_param}, _PyJitRewrite *out)\n{{\n"
                + body + "\n}\n")


def write_patterns(out: TextIO, program: Program, sources: list[str]) -> None:
    """Write shared pattern matchers and `_pyjit_simplify_pattern()` included by
    `Python/jit/ir/simplify.c` for both Method JIT and Trace JIT."""
    write_header(__file__, sources, out)
    entries_list = rop_jit_ops.table(program)[0]
    entries = {e.name: e for e in entries_list}
    by_op: dict[str, list[tuple[str, bool]]] = {}
    fn_texts: list[str] = []
    uses_has_const = False
    uses_const = False
    uses_const_other = False
    for rule in rules_of(program):
        if not isinstance(rule, RewriteRule) or not is_pure_ir_rule(rule):
            continue
        for k, pattern in enumerate(operand_orders(rule.pattern, entries)):
            shown = rule.name + (f"_{k}" if k else "")
            sym = f"_PyJitPattern_{shown}"
            m = PurePatternMatcher(program, entries, rule, pattern)
            fn_texts.append(m.function(sym))
            uses_has_const |= m.uses_has_const
            uses_const |= m.uses_const
            uses_const_other |= m.uses_const_other
            by_op.setdefault(rule.pattern.op, []).append((sym, m.has_facts))

    out.write("#ifndef Py_INTERNAL_JIT_PATTERNS_C_H\n"
              "#define Py_INTERNAL_JIT_PATTERNS_C_H\n\n"
              "/* Shared IR pattern matchers generated from rules.rop — zero\n"
              " * _PyTraceEmitter coupling, compiled once in Python/jit/ir/simplify.c. */\n\n")
    if uses_has_const:
        out.write("static inline int\n"
                  "_pyjit_pat_has_const(const _PyJitIR *ir, _PyJitRef r)\n{\n"
                  "    return r < ir->nins && ir->ins[r].op == _PyJIT_OP_core_Const;\n}\n\n")
    if uses_const:
        out.write("static inline int\n"
                  "_pyjit_pat_is_const(const _PyJitIR *ir, _PyJitRef r, int64_t v)\n{\n"
                  "    return r < ir->nins && ir->ins[r].op == _PyJIT_OP_core_Const &&\n"
                  "           _PyJitV_core_Const_of(ir, r).value == v;\n}\n\n")
    if uses_const_other:
        out.write("static inline int\n"
                  "_pyjit_pat_is_const_other(const _PyJitIR *ir, _PyJitRef r, int64_t v)\n{\n"
                  "    return r < ir->nins && ir->ins[r].op == _PyJIT_OP_core_Const &&\n"
                  "           _PyJitV_core_Const_of(ir, r).value != v;\n}\n\n")
    for text in fn_texts:
        out.write(text + "\n")
    op_index = {e.name: i for i, e in enumerate(entries_list)}
    nwords = (len(entries_list) + 63) // 64
    bit_words = [0] * nwords
    for op in by_op:
        idx = op_index[op]
        bit_words[idx >> 6] |= 1 << (idx & 63)
    out.write("/* 1-bit fast-reject table: bit `op` is set iff op has a pattern rule. */\n"
              "const uint64_t _PyJit_OpHasPatternRule[(_PyJIT_OP_COUNT + 63) / 64] = {\n")
    for wv in bit_words:
        out.write(f"    {wv:#018x}ULL,\n")
    out.write("};\n\n")
    out.write("static int\n"
              "_pyjit_simplify_pattern(const _PyJitIR *ir, const _PyJitIns *proto,\n"
              "                        const _PyJitRef *args, const _PyJitFactQuery *fq,\n"
              "                        _PyJitRewrite *out)\n{\n"
              "    (void)fq;\n"
              "    switch (proto->op) {\n")
    for op, syms in by_op.items():
        out.write(f"        case {op_id(op)}: {{\n")
        for sym, has_facts in syms:
            call_args = "ir, proto, args, fq, out" if has_facts else "ir, proto, args, out"
            out.write(f"            if ({sym}({call_args})) {{\n"
                      "                return 1;\n"
                      "            }\n")
        out.write("            break;\n"
                  "        }\n")
    out.write("        default:\n"
              "            break;\n"
              "    }\n"
              "    return 0;\n"
              "}\n\n"
              "#endif /* !Py_INTERNAL_JIT_PATTERNS_C_H */\n")


def identities(program: Program) -> list[tuple[str, str, int | None]]:
    """The rules `U(P(%x)) => %x`: (U, P, the case of P or None)"""
    out = []
    for rule in rules_of(program):
        p = rule.pattern if isinstance(rule, RewriteRule) else None
        if (p is None or rule.conds or len(p.args) != 1 or p.case is not None
                or not isinstance(p.args[0], PatternApp) or len(p.args[0].args) != 1
                or not isinstance(p.args[0].args[0], PatternVar)
                or rule.result != p.args[0].args[0]):
            continue
        inner = p.args[0]
        case = None
        if inner.case is not None:
            case = rop_jit_ops.case_names(program.externs[inner.op]).index(inner.case)
        out.append((p.op, inner.op, case))
    return out


def write_identities(out: TextIO, program: Program) -> None:
    """For the op table: the pairs that undo each other, which
    _PyJitIR_Unboxed reads (ncase 0xFF: any case of one result)"""
    ids = identities(program)
    out.write("/* The identity rules of rules.rop: op(of(x)) is x */\n"
              f"#define _PyTRACE_NIDENTITIES {len(ids)}\n"
              "static const struct {\n    uint16_t op, of;\n    uint8_t ncase;\n} "
              f"_PyTrace_Identities[{max(1, len(ids))}] = {{\n")
    for op, of, case in ids:
        out.write(f"    {{{op_id(op)}, {op_id(of)}, {0xFF if case is None else case:#x}}},\n")
    if not ids:
        out.write("    {0, 0, 0},\n")
    out.write("};\n\n")
