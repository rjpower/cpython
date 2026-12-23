"""Print the data model back as `.rop` source.

`parse(print_file(f))` equals `f` for every parsed file `f` (spans and
comments aside): the printer is the model's canonical concrete syntax, and
prints a body's statements as the model holds them.  Bodies are SSA: one operation per statement, named by its
dialect (`%b = val.IsObject %v : Bool`), values `%name`, blocks `^Name`.
"""

import re
from dataclasses import dataclass, field, replace
from typing import Iterable

from rop_catalog import ENVIRONMENT, Handle, RowKind, Scalar, TestKind
from rop_facts import fact_text
from rop_model import (ADAPTS_COUNTER, SELF_ELEMENT, LowerRow, MachineRow, ConstCond, EngineRule, FactCond, NonNegCond, PatternApp, PatternNum,
                       PatternVar, RepCond, RewriteRule, SameCond, Admission, Bind, ModuleDecl, OperandTest, Refinement, RESULT_CASE, Arm, flat_stmts, Binding, BoolLit, Branch, Call, CallTerm,
                       Contract, Decl, Diagnostic, Each, Edge, EffectDecl, Freq, MISS, EnumDecl, EnumType,
                       Exit, Operand, Extern, FactUse, Family, Goto, Graph, Guard, HandleType,
                       Implication,
                       Let, Macro, Match, NOWHERE, Name, Nat, Null, PairType, Param, Point, Publish,
                       Result, Returns, RopError, ScalarType, SchemaType, SchemaVar,
                       SourceFile, SpanLit, Stmt, Target, Term, Type, WrapType, ArrayKind,
                       FactDecl, FieldRef, FieldType, InlineKind, Layout, LayoutField,
                       LayoutRef, LayoutType, PtrKind, WordKind, GuardedKind)

from rop_syntax import NO_RESULT_OPS, is_home

WIDTH = 100
PY = "py."


def test_text(t: OperandTest | None) -> str:
    """A declared operand type as written (TestKind); None is a plain source"""
    if t is None:
        return "Src"
    if t.kind is TestKind.exact:
        assert t.builtin is not None
        return f"Src<{t.builtin.name}>"
    if t.kind is TestKind.members:
        return f"Enum<{t.enum}>{{{', '.join(t.members)}}}"
    return t.kind.value


def _refinement(r: Refinement) -> str:
    if r.elements is not None:
        return f"{r.operand}: [{', '.join(f'{e.name}: {test_text(e.test)}' for e in r.elements)}]"
    return f"{r.operand}: {test_text(r.test)}"


def element_params(a: Arm) -> tuple[Param, ...]:
    """The elements of an arm's refined lists, as the source homes they are;
    a refined `args` also has its call's self slot"""
    out = [Param(e.name, HandleType(Handle.Src), e.span)
           for r in a.signature if r.elements for e in r.elements]
    if any(r.operand == "args" and r.elements is not None for r in a.signature):
        out.append(Param(SELF_ELEMENT, HandleType(Handle.Src)))
    return tuple(out)


def type_text(t: Type) -> str:
    if isinstance(t, ScalarType):
        return t.scalar.value
    if isinstance(t, HandleType):
        return t.handle.value
    if isinstance(t, WrapType):
        return f"{t.wrap.value}<{type_text(t.arg)}>"
    if isinstance(t, PairType):
        return f"Pair<{type_text(t.first)}, {type_text(t.second)}>"
    if isinstance(t, SchemaType):
        schema = t.schema.name if isinstance(t.schema, SchemaVar) else t.schema.value
        return f"{t.ctor.value}<{schema}>"
    if isinstance(t, LayoutType):
        return f"Obj<{t.layout}>"
    assert isinstance(t, EnumType)
    return f"Enum<{t.name}>"


@dataclass
class Signatures:
    """What the printer needs of declarations that a file may not hold:
    result types of rows, the default frequencies of cases, instruction
    names, families."""
    results: dict[str, Type] = field(default_factory=dict)
    freqs: dict[str, dict[str, Freq]] = field(default_factory=dict)
    instrs: set[str] = field(default_factory=set)
    families: dict[str, Family] = field(default_factory=dict)

    def add(self, f: SourceFile) -> "Signatures":
        for d in f.decls:
            if isinstance(d, (Extern, Macro)):
                if isinstance(d.result, Returns):
                    self.results[d.name] = d.result.type
                else:
                    self.freqs[d.name] = {c.name: c.freq for c in d.result.cases}
            elif isinstance(d, (Arm, Point)):
                self.instrs.add(d.name)
            elif isinstance(d, Family):
                self.families[d.name] = d
        return self

    @staticmethod
    def of(files: Iterable[SourceFile]) -> "Signatures":
        s = Signatures()
        for f in files:
            s.add(f)
        return s


class PrintError(RopError):
    pass


def fail(definition: str, message: str) -> PrintError:
    return PrintError(Diagnostic(NOWHERE, definition, message))


@dataclass
class Scope:
    """The names of one graph and how each is written"""
    definition: str
    sigs: Signatures
    homes: set[str]
    types: dict[str, Type]
    values: set[str]

    def sigil(self, name: str) -> str:
        if name in self.sigs.instrs:
            return PY + name
        if name in self.homes or name.split(".")[0] in self.homes:
            return name
        return "%" + name if name in self.values else name


def operand_text(e: Operand, sc: Scope) -> str:
    if isinstance(e, Name):
        return sc.sigil(e.name)
    if isinstance(e, Nat):
        return str(e.value)
    if isinstance(e, BoolLit):
        return "true" if e.value else "false"
    if isinstance(e, Null):
        return "null"
    if isinstance(e, SpanLit):
        return "[" + ", ".join(operand_text(i, sc) for i in e.items) + "]"
    if isinstance(e, FieldRef):
        index = "" if e.index is None else f"[{operand_text(e.index, sc)}]"
        return e.path + index
    raise fail(sc.definition, f"{e} is not an operand")


def expr_text(e: Operand | Call) -> str:
    """An operand or an operation as a diagnostic quotes it"""
    if isinstance(e, Name):
        return e.name
    if isinstance(e, Nat):
        return str(e.value)
    if isinstance(e, BoolLit):
        return "true" if e.value else "false"
    if isinstance(e, Null):
        return "null"
    if isinstance(e, Call):
        return f"{e.callee}({', '.join(expr_text(a) for a in e.args)})"
    if isinstance(e, FieldRef):
        return e.path + ("" if e.index is None else f"[{expr_text(e.index)}]")
    assert isinstance(e, SpanLit)
    return "[" + ", ".join(expr_text(a) for a in e.items) + "]"


def exit_label(kind: str) -> str:
    return {"miss": "cf.Miss", "raise": "cf.Raise", "enter": "frame.Enter"}.get(
        kind, f"cf.Exit {kind}")


def op_text(c: Call, sc: Scope) -> str:
    """`OP a, b`, every operand a name or literal"""
    args = [operand_text(a, sc) for a in c.args]
    if c.callee == "obj.TypeObject" and isinstance(c.args[0], Name):
        # The operand names a builtin type, never a value
        args = [c.args[0].name]
    if c.callee == "own.TakeRange":
        o, dest, a, first, n = args
        return f"own.TakeRange {o}, {dest}, {a}[{first}], {n}"
    if c.callee == "fb.MakeRecipe":
        pairs = (f"{args[i]} = {args[i + 1]}" for i in range(0, len(args), 2))
        return f"fb.MakeRecipe {{{', '.join(pairs)}}}"
    return c.callee + (" " + ", ".join(args) if args else "")


def _wrap(prefix: str, text: str, indent: int) -> list[str]:
    """`text` after `prefix`, broken after commas when a line is too long"""
    line = " " * indent + prefix + text
    if len(line) <= WIDTH:
        return [line]
    parts = re.split(r"(?<=,) ", line)
    lines = [parts[0]]
    for p in parts[1:]:
        if len(lines[-1]) + 1 + len(p) <= WIDTH:
            lines[-1] += " " + p
        else:
            lines.append(" " * (indent + 4) + p)
    return lines


def _comments(cs: tuple[str, ...], indent: int) -> list[str]:
    return [(" " * indent + c) if c else "" for c in cs]


# Declarations' parts

def _params(params: tuple[Param, ...], sigil: bool = True) -> str:
    def one(p: Param) -> str:
        bare = not sigil or is_home(p.type)
        return f"{'' if bare else '%'}{p.name}: {type_text(p.type)}"
    return "(" + ", ".join(one(p) for p in params) + ")"


def _names(names: tuple[str, ...]) -> str:
    return "(" + ", ".join(names) + ")"


def _schemas(schemas: tuple[str, ...]) -> str:
    return f"<{', '.join(schemas)}>" if schemas else ""


def _fact(f: FactUse) -> str:
    return fact_text(f.fact, f.type_arg, f.subjects)


def _term(t) -> str:
    if isinstance(t, PatternVar):
        return f"%{t.name}"
    if isinstance(t, PatternNum):
        return str(t.value)
    assert isinstance(t, PatternApp)
    op = t.op + (f".{t.case}" if t.case else "")
    return f"{op}({', '.join(_term(a) for a in t.args)})"


def _cond(c) -> str:
    if isinstance(c, FactCond):
        f = c.fact
        args = [f"%{s}" for s in f.subjects] + ([f.type_arg.name] if f.type_arg else [])
        return f"{f.fact}({', '.join(args)})"
    if isinstance(c, ConstCond):
        if c.op == "const":
            return f"const(%{c.var})"
        return f"%{c.var} {c.op} {c.value}"
    if isinstance(c, RepCond):
        return f"rep(%{c.var}) == {c.rep}"
    if isinstance(c, NonNegCond):
        return f"nonneg(%{c.var})"
    assert isinstance(c, SameCond)
    return f"%{c.a} == %{c.b}"


def _implication(i: Implication) -> str:
    unless = f" unless inline({i.unless_inline})" if i.unless_inline else ""
    return _fact(i.fact) + unless


def _result(r: Result) -> str:
    if isinstance(r, Returns):
        return f"-> {type_text(r.type)}"
    return "cases(" + ", ".join(_freq_word(c.freq, Freq.normal) + c.name + _params(c.params)
                                for c in r.cases) + ")"


def _freq_word(f: Freq | None, default: Freq) -> str:
    """The frequency word of an edge or case: none when unwritten, or for
    normal where normal is the default"""
    if f is None or (f is Freq.normal and default is Freq.normal):
        return ""
    return f"{f.value} "


def effect_text(e: EffectDecl) -> str:
    return (e.effect.value + (_names(e.fields) if e.fields else "")
            + ("(nodrain)" if e.nodrain else "") + ("(absorbed)" if e.absorbed else "")
            + (f" on {_names(e.on)}" if e.on else ""))


def _contract(c: Contract, feedback: bool, exits: bool) -> list[str]:
    lines = [f"  effects({', '.join(effect_text(e) for e in c.effects)})"]
    if feedback or c.feedback:
        accesses = ", ".join(f"{a.mode.value}({a.field})" for a in c.feedback)
        lines.append(f"  feedback({accesses})")
    if c.adapts == ADAPTS_COUNTER:
        lines.append(f"  adapts({ADAPTS_COUNTER})")
    elif c.adapts is not None:
        lines.append(f"  adapts(quiet: {c.adapts})")
    if exits or c.exits:
        lines.append(f"  exits{_names(c.exits)}")
    if c.borrows:
        lines.append(f"  borrows{_names(c.borrows)}")
    if c.spends:
        lines.append(f"  spends{_names(c.spends)}")
    if c.inits:
        lines.append(f"  inits{_names(c.inits)}")
    if c.requires:
        lines.append(f"  requires({', '.join(_fact(f) for f in c.requires)})")
    if c.ensures:
        facts = ", ".join(f"{e.edge}.{_fact(e.fact)}" for e in c.ensures)
        lines.append(f"  ensures({facts})")
    return lines


# Bodies

def _target(t: Target, sc: Scope) -> str:
    args = ", ".join(operand_text(a, sc) for a in t.args)
    return f"^{t.label}" + (f"({args})" if args else "")


def _successor(e: Edge, sc: Scope, default: Freq) -> str:
    """An edge's frequency word and target: `cold ^B(%x)` or `miss`"""
    if e.target is None:
        return MISS
    return _freq_word(e.freq, default) + _target(e.target, sc)


def _cases(head: str, cases: list[tuple[str, str]], indent: int) -> list[str]:
    one = " " * indent + f"{head} -> " + ", ".join(f"{c} {t}" for c, t in cases)
    if len(one) <= WIDTH:
        return [one]
    pad = " " * (indent + 4)
    body = [f"{pad}{c} {t}," for c, t in cases]
    body[-1] = body[-1][:-1]
    return [" " * indent + head + " ->"] + body


class GraphPrinter:
    """Prints one graph's blocks"""

    def __init__(self, sc: Scope, is_arm: bool) -> None:
        self.sc = sc
        self.is_arm = is_arm
        self.lines: list[str] = []
        # The indentation of statements: deeper inside a cf.Each body
        self.indent = 2

    def emit_let(self, s: Let) -> None:
        sc = self.sc
        c = s.value
        head = "" if s.name == "_" else f"%{s.name} = "
        typed = "" if c.callee in NO_RESULT_OPS else f" : {type_text(s.type)}"
        self.lines.extend(_wrap(head, f"{op_text(c, sc)}{typed}", self.indent))

    def stmt(self, s: Stmt) -> None:
        self.lines.extend(_comments(s.comments, self.indent))
        if isinstance(s, Let):
            self.emit_let(s)
        elif isinstance(s, Each):
            pad = " " * self.indent
            self.lines.append(f"{pad}cf.Each %{s.index} = {operand_text(s.lo, self.sc)} to "
                              f"{operand_text(s.hi, self.sc)} {{")
            self.indent += 2
            for b in s.body:
                self.stmt(b)
            self.indent -= 2
            self.lines.append(f"{pad}}}")
        elif isinstance(s, Guard):
            self.lines.append(f"  cf.Check {operand_text(s.cond, self.sc)}")
        else:
            assert isinstance(s, Publish)
            self.publish(s)

    def binding(self, b: Binding) -> str:
        if not b.vector:
            return f"{b.target} = {operand_text(b.value, self.sc)}"
        if b.owners:
            return f"{b.target}[] = {operand_text(b.value, self.sc)}"
        if b.dup:
            return f"{b.target}[] = own.Dup {b.value.name}[]"
        return f"{b.target}[] = {b.value.name}[]"

    def publish(self, s: Publish) -> None:
        sc = self.sc
        bindings = ", ".join(self.binding(b) for b in s.bindings)
        debts = ", ".join(f"{d.kind.value} {sc.sigil(d.subject)}" for d in s.debts)
        self.lines.extend(_wrap("", f"frame.Publish {{{bindings}}} retire [{debts}] at "
                                f"{PY}{s.point}", 2))

    def term(self, t: Term) -> None:
        sc = self.sc
        self.lines.extend(_comments(t.comments, 2))
        if isinstance(t, Goto):
            self.lines.append(f"  cf.Goto {_target(t.target, sc)}")
        elif isinstance(t, Branch):
            a, b = (_successor(e, sc, Freq.normal) for e in (t.if_true, t.if_false))
            head = f"  cf.Branch {operand_text(t.cond, sc)} ->"
            one = f"{head} {a}, {b}"
            self.lines.extend([one] if len(one) <= WIDTH else
                              [head, f"      {a},", f"      {b}"])
        elif isinstance(t, CallTerm):
            c = Call(t.callee, t.args)
            defaults = sc.sigs.freqs.get(t.callee, {})
            cases = []
            for e in t.edges:
                default = defaults.get(e.case, Freq.normal)
                word = "" if e.target is None else _freq_word(e.freq, default)
                cases.append((word + e.case,
                              _successor(replace(e, freq=None), sc, default)))
            self.lines.extend(_cases(op_text(c, sc), cases, 2))
        elif isinstance(t, Match):
            cases = [(_freq_word(e.freq, Freq.normal) + e.case,
                      _successor(replace(e, freq=None), sc, Freq.normal)) for e in t.edges]
            self.lines.extend(_cases(f"cf.Match {operand_text(t.subject, sc)}", cases, 2))
        else:
            assert isinstance(t, Exit)
            self.exit(t)

    def exit(self, t: Exit) -> None:
        sc = self.sc
        args = [operand_text(a, sc) for a in t.args]
        resume = "" if t.resume is None else f" resume {PY}{t.resume}"
        if t.complete is not None:
            resume += f" complete {PY}{t.complete}"
        if self.is_arm and t.kind == "miss" and not args:
            line = "cf.Miss"
        elif self.is_arm and t.kind == "raise":
            line = "cf.Raise " + ", ".join(args)
        elif self.is_arm and t.kind == "enter":
            line = f"frame.Enter {', '.join(args)}{resume}"
        elif t.kind == RESULT_CASE:
            (a,) = args
            line = f"cf.Exit {a}" if a[0] in "%0123456789[" or a in (
                "true", "false", "null") else f"cf.Exit result({a})"
        else:
            line = f"cf.Exit {t.kind}" + (f"({', '.join(args)})" if args else "") + resume
        self.lines.append("  " + line)

    def graph(self, g: Graph) -> list[str]:
        sc = self.sc
        for b in g.blocks:
            for p in b.params:
                sc.values.add(p.name)
                sc.types[p.name] = p.type
            for s in flat_stmts(b.stmts):
                if isinstance(s, Let):
                    sc.values.add(s.name)
                    sc.types[s.name] = s.type
                elif isinstance(s, Each):
                    sc.values.add(s.index)
                    sc.types[s.index] = ScalarType(Scalar.Size)
        out = ["{"]
        for b in g.blocks:
            self.lines = []
            for s in b.stmts:
                self.stmt(s)
            self.term(b.term)
            params = _params(b.params) if b.params else ""
            out.extend(_comments(b.comments, 0))
            out.append(f"^{b.label}{params}{' outline' if b.outline else ''}:")
            out.extend(self.lines)
        out.append("}")
        return out


def _graph_lines(definition: str, sigs: Signatures, params: tuple[Param, ...], g: Graph,
                 is_arm: bool) -> list[str]:
    homes = {p.name for p in params if is_home(p.type)}
    values = {p.name for p in params if not is_home(p.type)} | set(ENVIRONMENT)
    types = {p.name: p.type for p in params}
    for n, h in ENVIRONMENT.items():
        types[n] = HandleType(h)
    sc = Scope(definition, sigs, homes, types, values)
    return GraphPrinter(sc, is_arm).graph(g)


# Declarations

def decl_lines(d: Decl, sigs: Signatures) -> list[str]:
    return _comments(d.comments, 0) + _decl_body(d, sigs)


def _test_line(test, decides: bool) -> str:
    return f"  test({', '.join(_fact(f) for f in test)})" + (" decides" if decides else "")


def _bind_param(p) -> str:
    if p.admission is Admission.exact:
        return f"{p.name}: Exact<{p.exact.name}>"
    return f"{p.name}: {p.admission.value}"


def _decl_body(d: Decl, sigs: Signatures) -> list[str]:
    if isinstance(d, ModuleDecl):
        return [f"module {d.name};"]
    if isinstance(d, Bind):
        params = ", ".join(_bind_param(p) for p in d.params)
        return [f'bind {"method " if d.method else ""}"{d.function}"({params}) -> {d.target};']
    if isinstance(d, MachineRow):
        head = f"machine {d.op} ({', '.join(d.operands)})"
        if d.result != "none":
            head += f" -> {d.result}"
        flags = [w for w, on in (("reuse", d.reuse), ("fuses", d.fuses), ("phis", d.phis),
                                 ("leaves", d.leaves)) if on]
        if d.calls:
            flags.append(f"calls({d.calls})")
        return [" ".join([head, f"reads {d.reads}", *flags]) + ";"]
    if isinstance(d, LowerRow):
        tail = f" clobbers({', '.join(d.clobbers)})" if d.clobbers else ""
        return [f"lower {d.target} {d.op} family {d.family}{tail};"]
    if isinstance(d, EngineRule):
        on = f"on {d.selector}" + (" operands_only" if d.operands_only else "")
        if d.witness is not None:
            on += f" witness({d.witness})"
        if d.constant is not None:
            on += " true" if d.constant else " false"
        return [f"rule {d.name} in {d.pass_name} {on} c {d.symbol};"]
    if isinstance(d, RewriteRule):
        lines = [f"rule {d.name} in {d.pass_name}", f"  {_term(d.pattern)}"]
        if d.conds:
            lines.append("  when " + " and ".join(_cond(c) for c in d.conds))
        return lines + [f"  => {_term(d.result)};"]
    if isinstance(d, EnumDecl):
        return [f"enum {d.name}{_names(d.members)};"]
    if isinstance(d, Family):
        tail = f"  exits{_names(d.exits)}"
        if d.generic:
            tail += f" generic({d.generic})"
        if d.events:
            tail += f" events{_names(tuple(e.value for e in d.events))}"
        if d.vacant:
            tail += f" vacant{_names(d.vacant)}"
        if d.hot:
            tail += " hot"
        return [f"family {PY}{d.name}{_params(d.params, sigil=False)}", tail + ";"]
    if isinstance(d, Point):
        return [f"point {PY}{d.name}({d.frame.value}, {d.pc.value}, {d.exc.value}) "
                f"keep{_names(d.keep)} spent{_names(d.spent)} defs{_names(d.defs)};"]
    if isinstance(d, Arm):
        select = ("" if not d.select else
                  f" select({', '.join(m.value for m in d.select)})")
        for over in (d.over, d.locals_over):
            if over is not None:
                rest = "; rest" if over.rest else ""
                select += f" over({over.operand}: {', '.join(over.members)}{rest})"
        entry = "" if d.entry is None else f" entry({d.entry})"
        observes = ((" observes" if d.observes else "") + (" trailing" if d.trailing else "")
                    + (" gates" if d.gates else "")
                    + (f" chain({d.chain})" if d.chain else "")
                    + (" inlines" if d.inlines else "")
                    + ("" if d.logged is None else
                       f" inlines({d.logged.classifier}: "
                       + ", ".join(f"{c} -> {PY}{a}" for c, a in d.logged.cases) + ")")
                    + (" in_place" if d.in_place else "")
                    + (" poly" if d.poly else ""))
        completion = "" if d.completion is None else f" completion({PY}{d.completion})"
        fam = sigs.families.get(d.family)
        params = (fam.params if fam is not None else ()) + element_params(d)
        signature = ("" if not d.signature else
                     f"({', '.join(_refinement(r) for r in d.signature)})")
        return ([f"arm {PY}{d.name}{signature}{completion} {d.region.value}{select}{entry}"
                 f"{observes}"]
                + _contract(d.contract, True, True)
                + _graph_lines(d.name, sigs, params, d.graph, True))
    if isinstance(d, Macro):
        head = [f"macro {d.name}{_schemas(d.schema_params)}{_params(d.params)}",
                f"  {_result(d.result)}"] + _contract(d.contract, True, False)
        if d.test:
            head.append(_test_line(d.test, d.test_decides))
        if d.locked is not None:
            head.append(f"  locked({d.locked.param}) else {d.locked.busy}")
        if d.c_symbol is not None:
            head.append(f"  c {d.c_symbol}")
        if d.graph is None:
            return head + ["  pending;"]
        if d.free_threaded is not None:
            gil = _graph_lines(d.name, sigs, d.params, d.graph, False)
            ft = _graph_lines(d.name, sigs, d.params, d.free_threaded, False)
            return head + ["gil " + gil[0]] + gil[1:] + ["free_threaded " + ft[0]] + ft[1:]
        return head + _graph_lines(d.name, sigs, d.params, d.graph, False)
    if isinstance(d, Layout):
        return _layout(d)
    if isinstance(d, FactDecl):
        lines = [f"fact {d.fact}{_schemas(d.type_params)}{_params(d.params)}"]
        if d.implies:
            lines.append(f"  implies({', '.join(_implication(i) for i in d.implies)})")
        if d.reads:
            lines.append(f"  reads({', '.join(d.reads)})")
        if d.graph is None:
            lines[-1] += ";"
            return lines
        return lines + _graph_lines(d.name, sigs, d.params, d.graph, False)
    assert isinstance(d, Extern)
    if d.kind is RowKind.constant:
        assert d.c is not None and isinstance(d.result, Returns)
        value = "" if d.c.value is None else f" = {d.c.value}"
        return [f"const {d.name}: {type_text(d.result.type)} c {d.c.symbol}{value};"]
    head = "pure extern" if d.pure else "extern"
    lines = [f"{head} {d.name}{_schemas(d.schema_params)}"
             f"{_params(d.params)}", f"  {_result(d.result)}"]
    lines += _contract(d.contract, False, False)
    if d.build is not None:
        lines.append(f"  build({d.build.value})")
    if d.test:
        lines.append(_test_line(d.test, d.test_decides))
    for facts in d.sufficient:
        lines.append(f"  sufficient({', '.join(_fact(f) for f in facts)})")
    if d.sufficient_decides:
        lines[-1] += " decides"
    if d.commutative:
        lines.append("  commutative")
    if d.restartable:
        lines.append("  restartable")
    if d.virtual_case is not None:
        lines.append(f"  virtual({d.virtual_case})")
    if d.call_homes is not None:
        lines.append(f"  call_homes({d.call_homes})")
    if d.c is None:
        return lines + ["  pending;"]
    lines.append(f"  c {d.c.symbol} as {d.c.convention}" + (" inline" if d.c.inline else ""))
    if d.c.evidence:
        items = [_evidence(e.key, e.text) for e in d.c.evidence]
        items[-1][-1] = items[-1][-1][:-1] + ")"
        lines += ["  evidence("] + [line for item in items for line in item]
    lines[-1] += ";"
    return lines


def field_type_text(k: FieldType | ArrayKind | LayoutRef) -> str:
    if isinstance(k, ScalarType):
        return k.scalar.value
    if isinstance(k, HandleType):
        return k.handle.value
    if isinstance(k, GuardedKind):
        return "G"
    if isinstance(k, WordKind):
        word = "V" if k.owned else "B"
        return f"Maybe<{word}>" if k.optional else word
    if isinstance(k, LayoutRef):
        return k.name
    if isinstance(k, ArrayKind):
        return f"Array<{field_type_text(k.element)}>"
    if isinstance(k, PtrKind):
        ptr = f"Ptr<{field_type_text(k.to)}>"
        return f"Own<{ptr}>" if k.own else ptr
    assert isinstance(k, InlineKind)
    return f"Inline<{field_type_text(k.of)}>"


def _layout(d: Layout) -> list[str]:
    head = f"layout {d.name}" + (f" : {d.parent}" if d.parent else "") + f" c {d.ctype}"
    if d.exact is not None:
        head += f" exact({d.exact.name})"
    if d.view is not None:
        head += f" view({d.view})"
    if d.role is not None:
        head += f" {d.role.value}({d.schema.value})"
    if d.dealloc is not None:
        a = d.dealloc
        head += f" dealloc {a.kind.value}" + (_names(a.fields) if a.fields else "") + (
            f"({a.symbol})" if a.symbol else "")
    if d.alloc is not None:
        sets = f" sets({', '.join(d.alloc_sets)})" if d.alloc_sets else ""
        head += f" alloc({d.alloc}{sets})"
    if d.heap_class is not None:
        head += f" heap({d.heap_class})"
    lines = [head + " {"]
    for f in d.fields:
        lines.extend(_comments(f.comments, 2))
        keeps = f" keeps{_names(tuple(k.value for k in f.keeps))}" if f.keeps else ""
        alias = f" alias{_names(f.aliases)}" if f.aliases else ""
        head = f"  {f.name}: {field_type_text(f.kind)} {f.mutability.value}{keeps} c {f.member}{alias}"
        virt = "" if f.derive is None else (
            f" virtual(via({f.derive_via}))" if f.derive_via is not None
            else f" virtual({f.derive.value})")
        if f.cast is None:
            lines.append(head + virt + ";")
            continue
        cast = f" cast({f.cast}, \"{f.invariant}\")"
        if len(head) + len(cast) + len(virt) + 1 <= WIDTH:
            lines.append(head + cast + virt + ";")
        else:
            lines.append(head)
            lines.extend(_wrap_cast(f.cast, f.invariant))
            if virt:
                lines[-1] = lines[-1][:-1]
                lines.append("      " + virt.lstrip() + ";")
    return lines + ["}"]


def _wrap_cast(layout: str, invariant: str) -> list[str]:
    """`cast(L, "words" "more words");` on lines of its own, under its field"""
    head = f"      cast({layout}, "
    pad = " " * len(head)
    chunks: list[str] = []
    cur = ""
    for w in invariant.split(" "):
        if cur and len(pad) + len(cur) + 1 + len(w) + 4 > WIDTH:
            chunks.append(cur)
            cur = w
        else:
            cur = f"{cur} {w}" if cur else w
    chunks.append(cur)
    lines = [(head if i == 0 else pad) + f'"{c}"' for i, c in enumerate(chunks)]
    lines[-1] += ");"
    return lines


def _evidence(key: str, text: str) -> list[str]:
    """`key: "words" "more words",` with the strings broken at word boundaries"""
    head = f"    {key}: "
    pad = " " * len(head)
    words = text.split(" ")
    chunks: list[str] = []
    cur = ""
    for w in words:
        if cur and len(pad) + len(cur) + 1 + len(w) + 3 > WIDTH:
            chunks.append(cur)
            cur = w
        else:
            cur = f"{cur} {w}" if cur else w
    chunks.append(cur)
    lines = [(head if i == 0 else pad) + f'"{c}"' for i, c in enumerate(chunks)]
    lines[-1] += ","
    return lines


def print_file(f: SourceFile, sigs: Signatures | None = None) -> str:
    sigs = sigs if sigs is not None else Signatures.of([f])
    chunks = ["\n".join(decl_lines(d, sigs)) for d in f.decls]
    if f.trailer:
        chunks.append("\n".join(_comments(f.trailer, 0)))
    return "\n\n".join(chunks) + "\n"
