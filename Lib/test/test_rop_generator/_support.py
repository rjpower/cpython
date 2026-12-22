"""Tests of the generated products of the register instruction definitions:
Tools/cases_generator/rop_cgen.py and rop_generator.py."""

import dataclasses
import functools
import io
import re
import unittest
from unittest import mock
from pathlib import Path

from test import support, test_tools
from test.support import os_helper

test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import handler_table
    import rop_catalog
    import rop_cgen
    import rop_check
    import rop_expand
    import rop_generator
    import rop_layouts
    import rop_machine
    import rop_model
    import rop_print
    import rop_record
    import rop_rules
    import rop_syntax
    import rop_templates
    import rop_jit_ops
    import rop_verify

ROOT = Path(test_tools.basepath)


@functools.cache
def _parse_rop(path: Path) -> tuple[str, "rop_model.SourceFile"]:
    text = path.read_text()
    return text, rop_syntax.parse(text, str(path))


@functools.cache
def _rop_files() -> tuple[Path, ...]:
    return tuple(sorted((ROOT / "Python" / "register_ops").rglob("*.rop")))


@functools.cache
def _source_files() -> tuple[Path, ...]:
    return tuple(rop_check.source_files())


# The declared layouts, which a fixture's feedback clauses and field
# operations name
LAYOUTS = _parse_rop(rop_check.ROP_DIR / "lib" / "layouts.rop")[1]
# The fact declarations, and the rows they use
FACTS = [_parse_rop(p)[1] for p in rop_check.FACT_FILES]


@functools.cache
def _program() -> "rop_check.Program":
    program = rop_verify.verified(
        rop_check.load_files([_parse_rop(p)[1] for p in _source_files()]))
    program = dataclasses.replace(
        program,
        diagnostics=tuple(sorted(
            program.diagnostics + rop_verify.named_facts(program)
            + rop_rules.check(program) + rop_machine.check(program),
            key=rop_check.diagnostic_order)),
    )
    assert not program.diagnostics, program.diagnostics
    return program


@functools.cache
def products() -> "rop_generator.Products":
    program = _program()
    numbers = rop_generator.number_arms(program)
    return rop_generator.lower_all(program, numbers)


@functools.cache
def _templates():
    return rop_templates.build_all(products())


@functools.cache
def _trace_ops_table():
    return rop_jit_ops.table(_program())


@functools.cache
def _arm_entries():
    return rop_generator.arm_entries(products())


@functools.cache
def _cases_text() -> str:
    out = io.StringIO()
    rop_generator.write_cases(out, products(), [])
    return out.getvalue()


SHARED = """\
family py.F(dst: Dst, x: Src)
  exits(next, miss) generic(Any);

point py.F.Done(current, next_head, clear) keep() spent(x) defs(dst);

extern val.IsInt(%v: B)
  -> Bool
  effects()
  test(val.IsInlineInt(v))
  c PyValue_IsInlineInt as bool
  evidence(
    review: "r",
    contract: "c");

arm py.F.Copy shared
  effects(writes(*), releases)
  feedback()
  exits(next, miss)
{
^entry:
  %v = frame.Use x : B
  %is_int = val.IsInt %v : Bool
  cf.Check %is_int
  %z = own.Dup %v : O
  frame.Publish {dst = %z} retire [spent x, old dst] at py.F.Done
  cf.Exit next
}

arm py.F.Any shared
  effects(writes(*), releases)
  feedback()
  exits(next)
{
^entry:
  %v = frame.Use x : B
  %z = own.Dup %v : O
  frame.Publish {dst = %z} retire [spent x, old dst] at py.F.Done
  cf.Exit next
}
"""




# SHARED with a guard whose fact leaves the value counted
COUNTED = SHARED.replace("test(val.IsInlineInt(v))\n  c PyValue_IsInlineInt",
                         "test(val.IsObject(v))\n  c PyValue_IsObject")


# An arm rop_check accepts and rop_verify refuses: the owner it acquires
# leaks and no publish names a point (RV's g01)
UNVERIFIED = """\
family py.Leak(x: Src)
  exits(next);

arm py.Leak.Owner split
  effects(reads, writes(*))
  feedback()
  exits(next)
{
^entry:
  %o = own.Take x : O
  cf.Exit next
}
"""


INLINE = SHARED.replace(
    "extern val.IsInt(%v: B)\n  -> Bool\n  effects()\n  test(val.IsInlineInt(v))\n"
    "  c PyValue_IsInlineInt as bool\n",
    "extern obj.IsInt(%v: B)\n  -> Bool\n  effects()\n  test(val.IsInlineInt(v))\n"
    "  c PyValue_IsInlineInt as bool inline\n").replace(
    "%is_int = val.IsInt %v : Bool", "%is_int = obj.IsInt %v : Bool")


LEAF_WRITES = SHARED + """
extern obj.Poke(%v: B)
  -> Unit
  effects(WRITES)
  c _poke as unit
  evidence(
    review: "r",
    contract: "CONTRACT");
"""


def declaration_diagnostics(text: str) -> list[str]:
    program = rop_verify.verified(rop_check.check(
        [rop_syntax.parse(text, "t.rop"), LAYOUTS, *FACTS]))
    return [d.message for d in program.diagnostics if "writes" in d.message]


UNWIND = """\
family py.U(exc: Src)
  exits(unwind);

point py.U.Raised(current, site, pending) keep(exc) spent() defs();

extern own.RetireFailedOperand(%t: Thread, e: Src)
  cases(err(%x: Err))
  effects(runs_python, raises)
  c RESTORE as raised
  evidence(
    review: "r",
    contract: "c");

arm py.U.Restore split
  effects(runs_python, raises)
  feedback()
  exits(unwind)
{
^entry:
  own.RetireFailedOperand %thread, exc -> err ^Failed
^Failed(%e: Err):
  cf.Exit unwind(py.U.Raised, %e)
}
"""


OWNERS = """\
family py.F(dsts: Span<Dst>, x: Src)
  exits(next);

point py.F.Done(current, next_head, clear) keep(x) spent() defs(dsts);

extern obj.Split(%v: B, %n: Size)
  -> Span<O>
  effects()
  c _PyRop_Split as handle
  evidence(
    review: "r",
    contract: "c");

arm py.F.Split shared
  effects(allocates, writes, releases on (dsts), runs_python)
  feedback()
  exits(next)
{
^entry:
  %n = val.Count dsts : Size
  %x_v = frame.Use x : B
  %v = obj.Split %x_v, %n : Span<O>
  frame.Publish {dsts[] = %v} retire [old dsts] at py.F.Done
  cf.Exit next
}
"""


WRAPPED = """\
extern val.IsInt(%v: B)
  -> Bool
  effects()
  test(val.IsInlineInt(v))
  c PyValue_IsInlineInt as bool
  evidence(
    review: "r",
    contract: "c");

family py.F(dst: Dst, x: Src, fb: Fb<Call>)
  exits(next, miss) events(CALL, C_RETURN);

family py.G(dst: Dst, x: Src)
  exits(next, miss);

arm py.F.A shared
  effects()
  feedback()
  exits(next, miss)
{
^entry:
  %v = frame.Use x : B
  %is_int = val.IsInt %v : Bool
  cf.Check %is_int
  cf.Exit next
}

arm py.G.A shared
  effects()
  feedback()
  exits(next, miss)
{
^entry:
  %v = frame.Use x : B
  %is_int = val.IsInt %v : Bool
  cf.Check %is_int
  cf.Exit next
}

arm py.F.B shared
  effects()
  feedback()
  exits(next, miss)
{
^entry:
  %v = frame.Use x : B
  %is_int = val.IsInt %v : Bool
  cf.Check %is_int
  cf.Exit next
}

arm py.F.Observed shared observes
  effects()
  feedback()
  exits(next)
{
^entry:
  cf.Exit next
}
"""


def c_definition(text: str, head: str) -> str:
    """The text of a C function or macro definition that starts with head:
    up to the end of its body (a function's closing brace, a macro's last
    continued line)"""
    start = text.index(head)
    if head.startswith("#define"):
        end = start
        while True:
            end = text.index("\n", end)
            if text[end - 1] != "\\":
                return text[start:end]
            end += 1
    return text[start:text.index("\n}\n", start)]


def wrapped_entries():
    program = rop_check.check([rop_syntax.parse(WRAPPED, "t.rop"), LAYOUTS, *FACTS])
    assert program.diagnostics == (), program.diagnostics
    p = rop_generator.Products(program, rop_generator.number_arms(program), {}, {}, {}, {})
    return rop_generator.arm_entries(p)


def printed(parsed: "rop_model.SourceFile", decl) -> str:
    """The declaration's text in the printer's concrete syntax"""
    sigs = rop_print.Signatures.of([parsed])
    return "\n".join(rop_print.decl_lines(decl, sigs))


MEMBERS = """\
enum Op(A, B, C);
family py.F(x: Src, op: Enum<Op>) exits(next, miss);
extern val.OpOk(%op: Enum<Op>, %v: B)
  -> Bool
  effects()
  c op_ok_c as bool
  evidence(review: "r", contract: "c");
arm py.F.Fast shared OVER effects() feedback() exits(next, miss)
{
^entry:
  %v = frame.Use x : B
  %ok = val.OpOk %op, %v : Bool
  cf.Check %ok
  cf.Exit next
}
"""


def members_program(over: str) -> "rop_check.Program":
    return rop_check.check([rop_syntax.parse(MEMBERS.replace("OVER", over), "m.rop"), LAYOUTS, *FACTS])


def guard_args(arm: "rop_model.Arm") -> tuple:
    """The arguments of the row the arm's check tests"""
    stmts = arm.graph.blocks[0].stmts
    (guard,) = [s for s in stmts if isinstance(s, rop_model.Guard)]
    (test,) = [s for s in stmts if isinstance(s, rop_model.Let) and s.name == guard.cond.name]
    return test.value.args


ENVIRONMENT = """\
family py.F(dst: Dst, x: Src)
  exits(next, miss) generic(Any);

extern obj.Probe(%t: Thread, %f: Frame, %s: Site, %h: Head)
  -> Bool
  effects(reads)
  c probe_c as bool
  evidence(
    review: "r",
    contract: "c");

arm py.F.Probe shared
  effects()
  feedback()
  exits(next, miss)
{
^entry:
  %probe = obj.Probe %thread, %frame, %site, %next_head : Bool
  cf.Check %probe
  cf.Exit next
}

arm py.F.Any shared
  effects()
  feedback()
  exits(next)
{
^entry:
  cf.Exit next
}
"""


LOCALS = """\
enum Op(A, B, C);
family py.F(dst: Dst, x: Src, y: Src, op: Enum<Op>) exits(next, miss);
extern val.OpOk(%op: Enum<Op>, %v: B)
  -> Bool
  effects()
  c op_ok_c as bool
  evidence(review: "r", contract: "c");
arm py.F.Fast shared OVERS effects() feedback() exits(next, miss)
{
^entry:
  %v = frame.Use x : B
  %ok = val.OpOk %op, %v : Bool
  cf.Check %ok
  cf.Exit next
}
"""


MATCH = """\
enum Op(A, B, C);
enum Other(C, D);
family py.F(x: Src, op: Enum<Op>) exits(next, miss);
extern val.IsA(%v: B)
  -> Bool
  effects()
  c is_a_c as bool
  evidence(review: "r", contract: "c");
extern val.IsB(%v: B)
  -> Bool
  effects()
  c is_b_c as bool
  evidence(review: "r", contract: "c");
macro arith.Flip(%o: Enum<Op>)
  -> Enum<Op>
  effects()
  feedback()
{
^entry:
  cf.Match %o -> A ^Done(Op.B), B ^Done(Op.A), other ^Done(%o)
^Done(%r: Enum<Op>):
  cf.Exit %r
}
arm py.F.Fast shared over(op: A, B; rest) effects() feedback() exits(next, miss)
{
^entry:
  %v = frame.Use x : B
  %f = arith.Flip %op : Enum<Op>
  MATCH
^A:
  %a = val.IsA %v : Bool
  cf.Check %a
  cf.Exit next
^B:
  %b = val.IsB %v : Bool
  cf.Check %b
  cf.Exit next
}
"""


def match_program(match: str) -> "rop_check.Program":
    return rop_check.check([rop_syntax.parse(MATCH.replace("MATCH", match), "m.rop"),
                            LAYOUTS, *FACTS])


def flat_ops(program: "rop_check.Program", arm: str) -> list[str]:
    """The operations and terminators of the arm's flat graph, in order"""
    flat = rop_expand.flatten(program, program.arms[arm])
    ops = []
    for label in flat.order:
        b = flat.blocks[label]
        ops += [st.value.callee for st in b.stmts if isinstance(st, rop_model.Let)]
        ops.append(type(b.term).__name__)
    return ops


RULE_ROWS = """\
pure extern val.Box(%s: Scaled51)
  -> O
  effects()
  c box_c as value
  evidence(review: "r", contract: "c");
pure extern val.Pick(%z: F64)
  cases(hit(%v: O), cold absent())
  effects()
  c pick_c as bool_out_hit
  evidence(review: "r", contract: "c");
pure extern arith.Widen(%a: Scaled51)
  -> F64
  effects()
  c widen_c as scalar
  evidence(review: "r", contract: "c");
pure extern val.Unbox(%v: B)
  -> Scaled51
  effects()
  c unbox_c as scalar
  evidence(review: "r", contract: "c");
pure extern val.Double(%v: B)
  -> F64
  effects()
  requires(val.IsInlineNumber(v))
  c double_c as scalar
  evidence(review: "r", contract: "c");
pure extern val.Mix(%a: B, %b: B)
  -> Bool
  effects()
  commutative
  c mix_c as bool
  evidence(review: "r", contract: "c");
extern val.Touch(%v: B)
  -> Bool
  effects(reads(*))
  c touch_c as bool
  evidence(review: "r", contract: "c");
"""

RULES = """\
rule unbox_of_box in fold
  val.Unbox(val.Box(%s))
  => %s;
rule double_of_pick in fold
  val.Double(val.Pick.hit(%z))
  => %z;
rule double_of_box in fold
  val.Double(val.Box(%s))
  => arith.Widen(%s);
"""


MACHINE_ROWS = """\
machine val.Mix (gpr, gpr) -> gpr reads reg reuse fuses;
machine arith.Widen (gpr) -> fpr reads any;
machine own.Dup (gpr) -> gpr reads reg calls(Py_REF_DEBUG);
lower x64 val.Mix family compare;
lower x64 arith.Widen family doubles clobbers(rax, xmm3);
lower x64 own.Dup family count;
lower aarch64 val.Mix family compare;
lower aarch64 arith.Widen family doubles clobbers(x0, d3);
lower aarch64 own.Dup family count;
"""


SUFFICIENT = """\
extern val.Mixed(%a: B, %b: B)
  -> Bool
  effects()
  TEST
  c mixed_c as bool
  evidence(review: "r", contract: "c");
"""


def locals_program(overs: str) -> "rop_check.Program":
    return rop_check.check([rop_syntax.parse(LOCALS.replace("OVERS", overs), "m.rop"), LAYOUTS, *FACTS])


INDEXED = """\
family py.F(dst: Dst, x: Src, fb: Fb<Attr>)
  exits(next, miss);

extern obj.Classify(%v: B, %f: Fb<Attr>)
  cases(first(%r: Recipe<Attr>), second(), none())
  effects(reads)
  c classify_c as case_index
  evidence(
    review: "r",
    contract: "c");

arm py.F.Sort shared
  effects()
  feedback()
  exits(next, miss)
{
^entry:
  %x_v = frame.Use x : B
  obj.Classify %x_v, %fb -> first ^A, second ^B, cold none ^C
^A(%r: Recipe<Attr>):
  cf.Exit next
^B:
  cf.Exit next
^C:
  cf.Miss
}
"""


def c_function(text: str, symbol: str) -> tuple[str, str] | None:
    "The parameters and body of a C function definition in text"
    m = re.search(rf"^{re.escape(symbol)}\(([^)]*)\)\s*\{{", text, re.M)
    if m is None:
        return None
    i, depth = m.end(), 1
    while depth:
        depth += {"{": 1, "}": -1}.get(text[i], 0)
        i += 1
    return m.group(1), text[m.end():i]


def _mutated_files(edits_by_file) -> list["rop_model.SourceFile"]:
    """Parsed register_ops/*.rop files with edits_by_file applied, reusing
    cached parses for every untouched file."""
    files = []
    for path in _rop_files():
        edits = edits_by_file.get(path.name)
        text, parsed = _parse_rop(path)
        if not edits:
            files.append(parsed)
            continue
        for old, new in edits:
            assert old in text, old
            text = text.replace(old, new, 1)
        files.append(rop_syntax.parse(text, str(path)))
    return files


def mutated_program(filename: str, old: str, new: str) -> "rop_check.Program":
    """The checked definitions with the first `old` of filename replaced"""
    return rop_check.check(_mutated_files({filename: ((old, new),)}))


def _lower_subset(program: "rop_check.Program", arm_names) -> "rop_generator.Products":
    """Lower only arm_names of program into a Products, avoiding full-table
    lowering and template building when a test inspects specific arms."""
    numbers = rop_generator.number_arms(program)
    points = rop_generator.point_numbers(program)
    generic_c = {f: rop_generator.c_name(f"{f}.{fam.generic}") if fam.generic else None
                 for f, fam in program.families.items()}
    generic_arms = {f: f"{f}.{fam.generic}" if fam.generic else None
                    for f, fam in program.families.items()}
    lowered = {
        name: rop_cgen.lower_arm(program, program.arms[name], numbers, points, generic_c)
        for name in arm_names
    }
    return rop_generator.Products(program, numbers, points, lowered, {}, generic_arms)


def edited_products(filename: str, edits, also=None, *, arms=None) -> "rop_generator.Products":
    """The lowered products of the definitions with each (old, new) of
    edits applied once to filename, and of also's edits (by file name) to
    theirs"""
    by_file = {filename: edits, **(also or {})}
    program = rop_verify.verified(rop_check.check(_mutated_files(by_file)))
    assert not program.diagnostics, program.diagnostics
    if arms is not None:
        return _lower_subset(program, arms)
    return rop_generator.lower_all(program, rop_generator.number_arms(program))


def edited_diagnostics(filename: str, old: str, new: str) -> list[str]:
    """The checker's messages for the definitions with old replaced by new
    once in filename"""
    return [f"{d.definition}: {d.message}"
            for d in mutated_program(filename, old, new).diagnostics]
