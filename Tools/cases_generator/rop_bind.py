"""Bindings of a module's functions to bodies of its module file
(pyjit/design/externs-and-call-backend.md §6).

A module file begins `module NAME;` and declares only `NAME.*` names.  Its
`bind "f"(p: Kind, ...) -> NAME.Target;` declarations say that a call of the
module's function `f` with these positional arguments and no keywords runs
the target when every argument is admitted.  `bind method "m"(self: Exact<T>,
...)` does the same for the method `m` of an exact builtin type, called with
a self: the receiver is the first argument.  From each the generator makes:

- the binding macro, `NAME.Bind<Target>`, written here as `.rop` text and
  parsed into the program, so the checker and the verifier hold it as they
  hold any macro: `B` parameters, cases `value(%z: O)` and `refused()`.  It
  admits each argument (a miss is `refused`), calls the target, and boxes
  each value case by its type; every other case of the target is
  `refused`;
- the adapter, the binding macro's C function (`c _PyRop_Bind_<NAME>_<f>`),
  which `call.Bound<n>` calls through the registry (the function's C wrapper
  is its generic path alone: a refused body is not tried again there);
- the template of each bound arm (`py.Call.Bound<n>`, `py.Call.BoundMethod2`)
  with its `call.Bound<n>` replaced by the binding macro (rop_templates), which the log compiler
  expands for a site whose entry holds the binding.
"""

from __future__ import annotations

from dataclasses import dataclass, replace

from rop_catalog import BuiltinType, Effect, Handle, Scalar
from rop_model import (Admission, Arm, Bind, CallTerm, Cases, Diagnostic, Extern, HandleType, LowerRow,
                       Macro, MachineRow, ModuleDecl, RewriteRule, RopError, ScalarType, SourceFile, Type)
from rop_print import effect_text, type_text

B = HandleType(Handle.B)
O = HandleType(Handle.O)

# The arms that run a bound body, by arity and by whether it binds a method
# (the receiver counts among the arguments), and the op each calls
BOUND_ARMS = {(1, False): "py.Call.Bound1", (2, False): "py.Call.Bound2",
              (2, True): "py.Call.BoundMethod2"}
BOUND_OPS = {(1, False): "call.Bound1", (2, False): "call.Bound2",
             (2, True): "call.BoundMethod2"}

# The effects a bound body may not have: it runs no Python, polls nothing,
# switches no frame and drains nothing (a refusal runs the generic call)
FORBIDDEN = frozenset({Effect.runs_python, Effect.polls, Effect.switches_frame})


@dataclass(frozen=True, slots=True)
class BoundFunction:
    module: str
    bind: Bind
    index: int          # in the program's order: the binding's id

    @property
    def arity(self) -> int:
        return len(self.bind.params)

    @property
    def key(self) -> tuple[int, bool]:
        return self.arity, self.bind.method

    @property
    def macro(self) -> str:
        return f"{self.module}.Bind{self.bind.target.partition('.')[2]}"

    @property
    def adapter(self) -> str:
        return f"_PyRop_Bind_{self.module}_{self.bind.function}"

    @property
    def c_name(self) -> str:
        return f"{self.module}_{self.bind.function}"


def fail(span, definition: str, message: str) -> RopError:
    return RopError(Diagnostic(span, definition, message))


def module_of(f: SourceFile) -> str | None:
    first = next(iter(f.decls), None)
    return first.name if isinstance(first, ModuleDecl) else None


def bound_functions(files: tuple[SourceFile, ...]) -> tuple[BoundFunction, ...]:
    """Every `bind` of the module files, after checking that a module file
    declares only its own names and that `module` and `bind` appear only
    there"""
    out: list[BoundFunction] = []
    for f in files:
        module = module_of(f)
        for i, d in enumerate(f.decls):
            if isinstance(d, ModuleDecl) and i != 0:
                raise fail(d.span, d.name, "`module` is the first declaration of its file")
            if isinstance(d, Bind):
                if module is None:
                    raise fail(d.span, d.name, "a `bind` belongs in a module file")
                out.append(BoundFunction(module, d, len(out)))
            elif module is not None and not isinstance(d, ModuleDecl) and \
                    not (d.op if isinstance(d, (MachineRow, LowerRow))
                         else d.pattern.op if isinstance(d, RewriteRule)
                         else d.name
                         ).startswith(module + "."):
                raise fail(d.span, d.name, f"module {module} declares only {module}.* names")
    seen: dict[tuple[str, str], Bind] = {}
    for b in out:
        key = (b.module, b.bind.function)
        if key in seen:
            raise fail(b.bind.span, b.bind.name, f"{b.bind.function} is bound twice; first at "
                       f"{seen[key].span}")
        seen[key] = b.bind
        if b.key not in BOUND_ARMS:
            raise fail(b.bind.span, b.bind.name, f"a binding of {b.arity} arguments"
                       f"{' of a method' if b.bind.method else ''}; "
                       f"{sorted(BOUND_ARMS)} are bound")
    return tuple(out)


def exact_tests(files: tuple[SourceFile, ...]) -> dict[BuiltinType, str]:
    """The test macro of each exact type: one `B` parameter, declared
    `test(obj.IsExact(v, T)) decides`"""
    out: dict[BuiltinType, str] = {}
    for f in files:
        for d in f.decls:
            if (isinstance(d, Macro) and d.test_decides and len(d.test) == 1
                    and len(d.params) == 1 and d.params[0].type == B
                    and d.test[0].fact == "obj.IsExact"
                    and d.test[0].type_arg is not None and d.free_threaded is None):
                out.setdefault(d.test[0].type_arg, d.name)
    return out


# The box of a value case's type: an op that makes the word (`O`)
BOXES = {
    Scalar.Size: "val.SizeInline",
    Scalar.Scaled51: "val.FromIntScaled",
    Scalar.F64: "obj.FloatResult",
}


def box_lines(t: Type, value: str, z: str, refused: str) -> list[str]:
    """The statements that box value of type t into %z and go to ^Value; a
    size past int51 is refused"""
    if t == O:
        return [f"  cf.Goto ^Value(%{value})"]
    if t == B:
        return [f"  %{z} = own.Dup %{value} : O", f"  cf.Goto ^Value(%{z})"]
    if isinstance(t, ScalarType) and t.scalar is Scalar.Bool:
        return [f"  %{z} = val.TruthObject %{value}, false : O", f"  cf.Goto ^Value(%{z})"]
    if isinstance(t, ScalarType) and t.scalar is Scalar.Size:
        return [f"  val.SizeInline %{value} -> hit ^Value, cold absent ^{refused}"]
    if isinstance(t, ScalarType) and t.scalar in BOXES:
        return [f"  %{z} = {BOXES[t.scalar]} %{value} : O", f"  cf.Goto ^Value(%{z})"]
    raise ValueError(f"no box of {type_text(t)}")


def binding_text(b: BoundFunction, target: Macro | Extern,
                 exact: dict[BuiltinType, str]) -> str:
    """The binding macro of b, as `.rop` text"""
    bind = b.bind
    if len(target.params) != b.arity:
        raise fail(bind.span, bind.name, f"{bind.target} takes {len(target.params)} "
                   f"parameters; the binding gives {b.arity}")
    for p, q in zip(bind.params, target.params):
        if q.type != B:
            raise fail(bind.span, bind.name, f"{bind.target}'s parameter {q.name} is not B; "
                       "an admitted argument is borrowed")
    if not isinstance(target.result, Cases):
        raise fail(bind.span, bind.name, f"{bind.target} has no cases: value and refused")
    effects = target.contract.effects
    bad = sorted(e.effect.value for e in effects if e.effect in FORBIDDEN
                 or (e.effect is Effect.releases and not e.nodrain))
    if bad:
        raise fail(bind.span, bind.name, f"{bind.target} declares {', '.join(bad)}; a bound "
                   "body runs no Python")
    # The exact admissions read the objects' types: with the body's own reads
    # in one declaration, since an effect is listed once
    reads = [effect_text(e) for e in effects]
    bare = any(e.effect is Effect.reads and not e.fields for e in effects)
    if any(p.admission is Admission.exact for p in bind.params) and not bare:
        i = next((i for i, e in enumerate(effects) if e.effect is Effect.reads), None)
        if i is None:
            reads.append("reads(Object.type)")
        else:
            reads[i] = effect_text(replace(effects[i], fields=(*effects[i].fields, "Object.type")))
    # Boxing an F64 result via obj.FloatResult allocates on the cold NaN path
    # (allocates(absorbed)); add it when the target does not already allocate.
    boxes_f64 = any(
        len(case.params) == 1
        and isinstance(case.params[0].type, ScalarType)
        and case.params[0].type.scalar is Scalar.F64
        for case in target.result.cases
    )
    if boxes_f64 and not any(e.effect is Effect.allocates for e in effects):
        reads.append("allocates(absorbed)")
    names = [p.name for p in bind.params]
    head = [f"// The binding of {b.module}.{bind.function} (rop_bind): "
            f"{bind.target} on admitted arguments, boxed",
            f"macro {b.macro}({', '.join(f'%{n}: B' for n in names)})",
            "  cases(value(%z: O), refused())",
            f"  effects({', '.join(dict.fromkeys(reads))})",
            "  feedback()",
            f"  c {b.adapter}",
            "{", "^entry:"]
    body: list[str] = []
    for p in bind.params:
        if p.admission is Admission.any:
            continue
        test = exact.get(p.exact)
        if test is None:
            raise fail(p.span, bind.name, f"no test macro decides obj.IsExact(v, "
                       f"{p.exact.name})")
        label = f"Admitted_{p.name}"
        body += [f"  %{p.name}_admitted = {test} %{p.name} : Bool",
                 f"  cf.Branch %{p.name}_admitted -> ^{label}, ^Refused", f"^{label}:"]
    edges = []
    blocks: list[str] = []
    for k, case in enumerate(target.result.cases):
        if len(case.params) == 1:
            label = f"Case{k}"
            edges.append(f"{case.name} ^{label}")
            blocks.append(f"^{label}(%r{k}: {type_text(case.params[0].type)}):")
            try:
                blocks += box_lines(case.params[0].type, f"r{k}", f"z{k}", "Refused")
            except ValueError as e:
                raise fail(case.span, bind.name, str(e)) from None
        elif case.params:
            raise fail(case.span, bind.name, f"{bind.target}'s case {case.name} has "
                       f"{len(case.params)} values; a value case has one")
        else:
            edges.append(f"{case.name} ^Refused")
    args = ", ".join(f"%{n}" for n in names)
    body.append(f"  {bind.target} {args} -> {', '.join(edges)}")
    tail = blocks + ["^Value(%z: O):", "  cf.Exit value(%z)", "^Refused:", "  cf.Exit refused",
                     "}"]
    return "\n".join(head + body + tail) + "\n"


def binding_source(files: tuple[SourceFile, ...]) -> tuple[tuple[BoundFunction, ...],
                                                         list[tuple[str, str]]]:
    """The bound functions and the text of each module's binding macros, as
    (file name, text) pairs"""
    bound = bound_functions(files)
    exact = exact_tests(files)
    decls = {d.name: d for f in files for d in f.decls if isinstance(d, (Macro, Extern))}
    by_module: dict[str, list[str]] = {}
    for b in bound:
        target = decls.get(b.bind.target)
        if target is None or not b.bind.target.startswith(b.module + "."):
            raise fail(b.bind.span, b.bind.name, f"{b.bind.target} is not declared in module "
                       f"{b.module}")
        by_module.setdefault(b.module, []).append(binding_text(b, target, exact))
    return bound, [(f"<bindings of {m}>", f"module {m};\n\n" + "\n".join(texts))
                   for m, texts in by_module.items()]


def effects_within(program, bound: tuple[BoundFunction, ...]) -> tuple[Diagnostic, ...]:
    """A diagnostic for each binding macro whose effects call.Bound<n>, which
    runs it, does not declare: the arm's contract covers the body"""
    out = []
    for b in bound:
        macro = program.macros.get(b.macro)
        op = program.externs.get(BOUND_OPS[b.key])
        if macro is None or op is None:
            continue
        extra = macro.contract.effect_set - op.contract.effect_set
        if extra:
            out.append(Diagnostic(b.bind.span, b.bind.name,
                                  f"{b.macro} declares {', '.join(sorted(e.value for e in extra))}"
                                  f", which {op.name} does not"))
    return tuple(out)


def bound_variant(arm: Arm, b: BoundFunction) -> Arm | None:
    """arm with b's binding macro in place of its call.Bound<n> of b's kind:
    the arm a trace expands for a site whose entry holds b; None when arm
    calls no bound body of that arity"""
    op = BOUND_OPS[b.key]
    found = False
    blocks = []
    for block in arm.graph.blocks:
        term = block.term
        if isinstance(term, CallTerm) and term.callee == op:
            term = replace(term, callee=b.macro, args=term.args[1:])
            found = True
        blocks.append(replace(block, term=term))
    if not found:
        return None
    return replace(arm, graph=replace(arm.graph, blocks=tuple(blocks)))
