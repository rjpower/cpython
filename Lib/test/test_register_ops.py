"""Tests of the register instruction definition language's frontend:
Tools/cases_generator/rop_*.py and the definitions in Python/register_ops/."""

import re
import unittest
from pathlib import Path

from test import test_tools

test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import ir_metadata_generator
    import lexer
    import rop_check
    import rop_model
    import rop_print
    import rop_syntax
    import stack_ops
    from rop_model import RopError

# The declared layouts, which a fixture's feedback clauses and field
# operations name
LAYOUTS = rop_syntax.parse_file(rop_check.ROP_DIR / "lib" / "layouts.rop")
# The fact declarations, and the rows they use
FACTS = [rop_syntax.parse_file(p) for p in rop_check.FACT_FILES]

ROP_DIR = Path(test_tools.basepath) / "Python" / "register_ops"


def branch_cond(b):
    return b.term.cond if isinstance(b.term, rop_model.Branch) else None


def rop_files() -> list[Path]:
    return sorted(ROP_DIR.rglob("*.rop"))


def lex_error(src: str) -> RopError:
    try:
        rop_syntax.tokenize(src, "t.rop")
    except RopError as e:
        return e
    raise AssertionError(f"{src!r} lexed")


def parse_error(src: str) -> RopError:
    try:
        rop_syntax.parse(src, "t.rop")
    except RopError as e:
        return e
    raise AssertionError(f"{src!r} parsed")


MINIMAL = """\
family py.F(dst: Dst, x: Src)
  exits(next, miss);

arm py.F.A inline
  effects()
  feedback()
  exits(next, miss)
{
^entry:
  %v = frame.Use x : B
  %is_object = val.IsObject %v : Bool
  cf.Check %is_object
  cf.Exit next
}
"""


class LexTests(unittest.TestCase):
    # Characters that lexer.py skips without a token: the wrapper refuses
    # each, at its position
    UNCONSUMED = [
        ("a\rb", 1, 2), ("a\x0bb", 1, 2), ("a\x0cb", 1, 2), ("a\xa0b", 1, 2),
        ("a b", 1, 2), ("a\n  b\r", 2, 4),
    ]

    def test_lexer_skips_them(self):
        for src, _, _ in self.UNCONSUMED:
            with self.subTest(src=src):
                self.assertEqual([t.text for t in lexer.tokenize(src)], ["a", "b"])

    def test_unconsumed_characters_fail(self):
        for src, line, column in self.UNCONSUMED:
            with self.subTest(src=src):
                e = lex_error(src)
                self.assertEqual((e.diagnostic.span.line, e.diagnostic.span.column),
                                 (line, column))
                self.assertIn("is not consumed by any token", e.diagnostic.message)

    REFUSED = [
        ("a ` b", "Bad token: `"),
        ("#define X 1\n", "'#define X 1\\n' is not a token of the language"),
        ("x + y", "'+' is not a token of the language"),
        ("0x10", "number 0x10 is not an unsigned decimal"),
        ("1.5", "number 1.5 is not an unsigned decimal"),
        ("10u", "number 10u is not an unsigned decimal"),
        ("'c'", "\"'c'\" is not a token of the language"),
        ('"a\\n"', "a string has no escapes"),
    ]

    def test_refused_tokens(self):
        for src, message in self.REFUSED:
            with self.subTest(src=src):
                self.assertEqual(lex_error(src).diagnostic.message, message)

    def test_trivia_and_positions(self):
        toks = rop_syntax.tokenize("/* c\n */ goto // x\n\tFb<Fb<K>>=", "t.rop")
        self.assertEqual([t.text for t in toks],
                         ["goto", "Fb", "<", "Fb", "<", "K", ">", ">", "=", ""])
        self.assertEqual([(t.span.line, t.span.column) for t in toks[:2]], [(2, 5), (3, 2)])
        self.assertEqual((toks[7].span.line, toks[7].span.column), (3, 10))


class ParseTests(unittest.TestCase):
    def test_minimal_arm(self):
        f = rop_syntax.parse(MINIMAL, "t.rop")
        family, arm = f.decls
        self.assertEqual(family.name, "F")
        self.assertEqual(arm.name, "F.A")
        (entry,) = arm.graph.blocks
        self.assertEqual(entry.label, "entry")
        self.assertEqual(len(entry.stmts), 3)

    def test_definitions_parse(self):
        files = rop_files()
        self.assertTrue(files)
        for path in files:
            with self.subTest(path=path.name):
                rop_syntax.parse_file(path)

    def test_printer_round_trips(self):
        for path in rop_files():
            with self.subTest(path=path.name):
                parsed = rop_syntax.parse_file(path)
                text = rop_print.print_file(parsed)
                self.assertEqual(rop_syntax.parse(text, str(path)), parsed)
                self.assertEqual(rop_print.print_file(rop_syntax.parse(text, "x")), text)

    def test_checked_bodies_are_the_parsed_bodies(self):
        # One flat model: the checker keeps every statement as parsed, a let
        # named like its operation (%is_object = val.IsObject ...) included
        files = [rop_syntax.parse_file(path) for path in rop_files()]
        program = rop_check.check(files)
        parsed = {d.name: d.graph for f in files for d in f.decls
                  if isinstance(d, rop_model.Macro) and d.graph is not None}
        self.assertTrue(parsed)
        # The blocks an allocation's failure edge splits aside, and the
        # edges' resolved frequencies
        for name, graph in parsed.items():
            checked = program.macros[name].graph
            if len(checked.blocks) != len(graph.blocks):
                continue
            with self.subTest(name):
                self.assertEqual([b.stmts for b in checked.blocks],
                                 [b.stmts for b in graph.blocks])
                self.assertEqual([branch_cond(b) for b in checked.blocks],
                                 [branch_cond(b) for b in graph.blocks])

    def test_vector_bindings(self):
        # d[] = s[] and d[] = dup(s[]) bind span operands; d[] = v binds the
        # items of a Span<O> value
        text = """\
extern obj.H() -> Span<O>
  effects()
  pending;

arm py.F.A shared
  effects()
  feedback()
  exits(next)
{
^entry:
  %v = obj.H : Span<O>
  frame.Publish {d[] = s[], e[] = own.Dup t[], f[] = %v} retire [old f] at py.F.Done
  cf.Exit next
}
"""
        _, arm = rop_syntax.parse(text, "t.rop").decls
        publish = arm.graph.blocks[0].stmts[1]
        self.assertEqual([(b.target, b.vector, b.owners) for b in publish.bindings],
                         [("d", True, False), ("e", True, False), ("f", True, True)])
        printed = rop_print.print_file(rop_syntax.parse(text, "t.rop"))
        self.assertIn("frame.Publish {d[] = s[], e[] = own.Dup t[], f[] = %v}", printed)
        self.assertEqual(rop_syntax.parse(printed, "t.rop"), rop_syntax.parse(text, "t.rop"))

    def test_extern_forms(self):
        text = """\
extern obj.A(%v: B)
  -> Unit
  effects(reads)
  pending;

pure extern obj.B(%v: I64)
  -> O
  effects(allocates)
  pending;
"""
        a, b = rop_syntax.parse(text, "t.rop").decls
        self.assertEqual((a.kind, a.pure), (rop_model.RowKind.extern, False))
        self.assertEqual((b.kind, b.pure), (rop_model.RowKind.extern, True))
        printed = rop_print.print_file(rop_syntax.parse(text, "t.rop"))
        self.assertIn("\nextern obj.A(%v: B)\n", "\n" + printed)
        self.assertIn("\npure extern obj.B(%v: I64)\n", "\n" + printed)
        self.assertEqual(rop_syntax.parse(printed, "t.rop"), rop_syntax.parse(text, "t.rop"))

    def test_family_clause(self):
        text = """family py.F(x: Src)
  exits(next) events(CALL, C_RETURN);
"""
        (family,) = rop_syntax.parse(text, "t.rop").decls
        self.assertEqual([e.value for e in family.events], ["CALL", "C_RETURN"])
        self.assertEqual(rop_print.print_file(rop_syntax.parse(text, "t.rop")).split(),
                         text.split())

    ERRORS = [
        # Forms the language freeze removed: a routine's tail (a row with
        # cases whose callee performs the exits replaces it), a point's held
        # owners and a row's exits (its cases are its exits)
        ("arm py.F.A split effects() feedback() exits(next) { ^entry: tail f(x) }", 1, 61,
         "expected a statement or a terminator, found 'tail'"),
        ("point py.F.P(current, site, pending) keep() spent() defs() held(x);", 1, 60,
         "expected ';', found 'held'"),
        ("extern obj.H() -> Unit effects() exits(next) pending;", 1, 34,
         "a row's exits are its cases: no 'exits' clause"),
        ("extern routine r() -> Unit effects() pending;", 1, 8,
         "an extern name is spelled dialect.Name (val, arith, obj, own, frame, fb or call), "
         "found 'routine'"),
        # The forms that extern replaced
        ("extern primitive val.X() -> Unit effects() pending;", 1, 8,
         "an extern name is spelled dialect.Name (val, arith, obj, own, frame, fb or call), "
         "found 'primitive'"),
        ("leaf @h() -> Unit effects() pending;", 1, 7, "Bad token: @"),
        ("leaf h() -> Unit effects() pending;", 1, 1,
         "expected a declaration (enum, family, point, arm, macro, extern, pure extern, "
         "layout, fact, const, module, bind, rule, machine, lower), found 'leaf'"),
        ("family py.F(x: Src) exits(next) events(CALLS);", 1, 40,
         "'CALLS' is not a monitoring event (one of: PY_START, PY_RESUME, PY_RETURN, "
         "PY_YIELD, CALL, JUMP, BRANCH, BRANCH_LEFT, BRANCH_RIGHT, STOP_ITERATION, "
         "RAISE, EXCEPTION_HANDLED, PY_UNWIND, PY_THROW, RERAISE, C_RETURN, C_RAISE)"),
        ("family py.F(x: Src);", 1, 20, "expected 'exits', found ';'"),
        ("family F(x: Src) exits(next);", 1, 8,
         "expected a family name spelled py.Name, found 'F'"),
        # A let binds an operation's result; a name is not one, so a Head
        # cannot be retyped to a NearHead
        ("family py.F(t: NearHead) exits(branch);\n"
         "arm py.F.A inline effects() feedback() exits(branch)\n"
         "{\n^entry:\n  %h = t : NearHead\n  cf.Exit branch(%h)\n}\n",
         5, 8, "'t' is not an operation (dialect.Name)"),
        ("family py.F(x: Int) exits();", 1, 16, "'Int' is not a type of the catalog"),
        ("family py.F(x: Fb<Bin>) exits();", 1, 19,
         "'Bin' is not a schema (one of: Binary, Attr, Global, Truth, Compare, "
         "Contains, Item, Unpack, Iter, Send, Call, Super)"),
        ("arm py.F.A fast effects() feedback() exits() { ^entry: cf.Exit next }", 1, 12,
         "'fast' is not a region (one of: inline, shared, split)"),
        ("arm py.F.A inline effects(eats) feedback() exits() { ^entry: cf.Exit next }",
         1, 27, "'eats' is not an effect (one of: reads, writes, allocates, raises, "
         "releases, runs_python, polls, switches_frame)"),
        ("arm py.F.A inline effects() feedback() exits() { ^entry: x = 1 }", 1, 58,
         "expected a statement or a terminator, found 'x'"),
        ("macro val.M() -> Unit effects() feedback() exits() pending;", 1, 44,
         "a macro's exits are its cases: no 'exits' clause"),
        ("point py.F.P(current, here, clear) keep() spent() defs();", 1, 23,
         "'here' is not a pc role (one of: site, next_head, target, resume_head, "
         "saved_origin, left)"),
        ("extern obj.H() -> Unit effects() c h as value evidence();", 1, 56,
         "expected at least one item"),
        # A loop body is straight-line: it has no exits
        ("arm py.F.A inline effects() feedback() exits(next) { ^entry:\n"
         "  cf.Each %k = 0 to 2 {\n    cf.Exit next\n  }\n  cf.Exit next\n}", 3, 5,
         "a cf.Each body holds lets and loops only: it has no exits"),
        ("frobnicate", 1, 1, "expected a declaration (enum, family, point, arm, macro, "
         "extern, pure extern, layout, fact, const, module, bind, rule, machine, lower), "
         "found 'frobnicate'"),
    ]

    def test_syntax_errors(self):
        for src, line, column, message in self.ERRORS:
            with self.subTest(src=src):
                d = parse_error(src).diagnostic
                self.assertEqual((d.span.line, d.span.column, d.message),
                                 (line, column, message))


# A small family exercising every construct; each case below changes one
# piece of it and lists the diagnostics (line, column, message) that result
CHECK_BASE = """\
enum Op(PLUS, MINUS);

family py.F(dst: Dst, x: Src, y: Src, fb: Fb<Binary>)
  exits(next, miss, again, raise);

point py.F.Done(current, next_head, clear) keep() spent(y, x) defs(dst);

point py.F.Failed(current, site, pending) keep(x, y) spent() defs();

extern val.Test2(%a: B, %b: B)
  -> Bool
  effects()
  test(val.IsInlineInt(a), val.IsInlineInt(b))
  pending;

extern val.Scale(%v: B)
  -> Scaled51
  effects()
  pending;

extern obj.Box(%v: Scaled51)
  cases(ok(%z: O), err(%e: Err))
  effects(allocates, raises)
  pending;

extern fb.Tick<K>(%f: Fb<K>)
  cases(quiet(), due(%t: Ticket<K>))
  effects(reads, writes(*))
  feedback(read(counter)) adapts(counter)
  pending;

extern frame.RotateHomes(%o: Enum<Op>, s: Span<Src>)
  -> Unit
  effects(writes(*))
  pending;

macro val.Adapt(%f: Fb<Binary>)
  cases(run(), changed(%t: Ticket<Binary>))
  effects(reads, writes(*))
  feedback(read(counter))
{
^entry:
  fb.Tick %f -> quiet ^Run, due ^Changed
^Changed(%t: Ticket<Binary>):
  cf.Exit changed(%t)
^Run:
  cf.Exit run
}

arm py.F.A inline
  effects(allocates, raises)
  feedback(read(counter))
  exits(next, miss, raise)
{
^entry:
  %l = frame.Use x : B
  %r = frame.Use y : B
  %test2 = val.Test2 %l, %r : Bool
  cf.Check %test2
  frame.RotateHomes PLUS, [x, y] : Unit
  %scale = val.Scale %l : Scaled51
  obj.Box %scale -> ok ^Done, err ^Failed
^Done(%z: O):
  frame.Publish {dst = %z} retire [spent y, spent x, old dst] at py.F.Done
  cf.Exit next
^Failed(%e: Err):
  cf.Raise py.F.Failed, %e
}

arm py.F.G shared
  effects(reads, writes(*))
  feedback(read(entry.descr))
  exits(next, again)
{
^entry:
  val.Adapt fb -> run ^Loop, changed ^Retry
^Retry(%t: Ticket<Binary>):
  cf.Exit again(%t)
^Loop:
  cf.Each %k = 0 to 2 {
    frame.RotateHomes MINUS, [x] : Unit
  }
  cf.Goto ^After
^After:
  cf.Exit next
}
"""

CHECK_CASES = [
    ('enum', '%o: Enum<Op>',
     '%o: Enum<Opp>', [
         (32, 27, 'Enum<Opp>: no enum Opp is declared'),
         (60, 21, 'frame.RotateHomes: argument o is Enum<Opp>; PLUS is Enum<Op>'),
         (81, 23, 'frame.RotateHomes: argument o is Enum<Opp>; MINUS is Enum<Op>'),
     ]),
    ('macro publish', '^Run:\n  cf.Exit run',
     '^Run:\n  frame.Publish {} retire [] at py.F.Done\n  cf.Exit run', [
         (47, 3, 'a macro does not publish; it returns a case and its arm publishes'),
     ]),
    ('shared leaves frame', '  exits(next, again)\n{',
     '  exits(next, again, return)\n{', [
         (71, 3, 'a shared arm completes the word in a stub, which cannot leave the frame (return): make it split'),
         (71, 3, 'declared exit return is not reached'),
         (71, 3, 'exit return is not an exit of family F (next, miss, again, raise)'),
     ]),
    ('observer', 'arm py.F.A inline',
     'arm py.F.A inline observes', [
         (50, 1, "an observed wrapper needs its family's events: F declares no events(...)"),
         (51, 3, 'an observed wrapper adapts nothing (miss)'),
     ]),
    ('callee', '%scale = val.Scale %l',
     '%scale = val.Scael %l', [
         (61, 3, 'no row, macro or primitive val.Scael'),
     ]),
    ('name', 'frame.Use y : B',
     'frame.Use yy : B', [
         (57, 18, 'unknown name yy'),
     ]),
    ('point', 'at py.F.Done',
     'at py.F.Gone', [
         (64, 3, 'no point F.Gone'),
     ]),
    ('pointfam', 'point py.F.Failed(',
     'point py.H.Failed(', [
         (8, 1, "point H.Failed does not name a family's point (Family.Point)"),
         (67, 12, 'no point F.Failed'),
     ]),
    ('armfam', 'arm py.F.A ',
     'arm py.H.A ', [
         (50, 1, "arm H.A does not name a family's arm (Family.Arm)"),
     ]),
    ('fbfield', 'read(entry.descr)',
     'read(entry.dscr)', [
         (72, 12, 'read(entry.dscr): the schema has no field dscr (fields: descr, '
                  'func_version, lhs_version, method, rhs_kind, rhs_version)'),
     ]),
    ('fieldkind', 'fb: Fb<Binary>)\n',
     'fb: Name)\n', [
         (3, 1, "exit again needs a feedback operand: its ticket is over the family's schema"),
         (52, 12, 'read(counter): no feedback operand'),
         (72, 12, 'read(entry.descr): no feedback operand'),
         (76, 13, 'val.Adapt: argument f is Fb<Binary>; fb is Name'),
     ]),
    ('role', 'defs(dst);\n\npoint py.F.Failed',
     'defs(x);\n\npoint py.F.Failed', [
         (6, 1, 'defs(x): operand x is Src, not a defs role'),
     ]),
    ('arity', 'test(val.IsInlineInt(a), val.IsInlineInt(b))',
     'test(val.IsInlineInt(a, b))', [
         (13, 8, 'fact val.IsInlineInt takes 1 subject, not 2'),
     ]),
    ('twice', '%r = frame.Use y : B',
     '%l = frame.Use y : B', [
         (57, 3, 'l is assigned twice; first in block entry'),
         (58, 27, 'unknown name r'),
     ]),
    ('before', '  %l = frame.Use x : B\n  %r = frame.Use y : B\n  %test2 = val.Test2 %l, %r : Bool\n',
     '  %l = frame.Use x : B\n  %test2 = val.Test2 %l, %r : Bool\n  %r = frame.Use y : B\n', [
         (57, 27, 'r is used before its let in block entry'),
     ]),
    ('dominance', '^After:\n  cf.Exit next',
     '^After:\n  %u = val.Scale %k : Scaled51\n  cf.Exit next', [
         (85, 19, 'k is used in block After, outside the cf.Each that defines it'),
         (85, 19, 'val.Scale: argument v is B; k is Size'),
     ]),
    ('gotoarity', '^Done(%z: O):',
     '^Done(%z: O, %w: B):', [
         (62, 25, 'edge ok -> Done takes 2 arguments, not 1 (payload 1 + 0 given)'),
     ]),
    ('payload', '^Failed(%e: Err):',
     '^Failed(%e: O):', [
         (62, 36, 'edge err -> Failed: payload value 0 is Err; parameter e is O'),
         (67, 26, 'e is O, expected Err'),
     ]),
    ('noedge', ', err ^Failed\n',
     '\n', [
         (51, 3, 'declared exit raise is not reached'),
         (62, 3, 'obj.Box at base.rop:62 has no edge for err'),
         (66, 2, 'block Failed is unreachable'),
     ]),
    ('unknowncase', 'err ^Failed',
     'error ^Failed', [
         (62, 3, 'obj.Box at base.rop:62 has no edge for err'),
         (62, 31, 'obj.Box at base.rop:62: obj.Box has no case error (cases: ok, err)'),
     ]),
    ('twoedges', ', err ^Failed\n',
     ', err ^Failed, err ^Failed\n', [
         (62, 44, 'obj.Box at base.rop:62 has two edges for err'),
     ]),
    ('callone', 'obj.Box %scale',
     'val.Scale %scale', [
         (62, 3, 'val.Scale at base.rop:62: val.Scale has one result: use let'),
     ]),
    ('cycle', '^After:\n  cf.Exit next',
     '^After:\n  cf.Goto ^Loop', [
         (71, 3, 'declared exit next is not reached'),
         (85, 3, 'edge After -> Loop closes a cycle; only a cf.Each statement loops'),
     ]),
    ('loopbound', 'cf.Each %k = 0 to 2 {',
     'cf.Each %k = 0 to fb {', [
         (80, 21, 'cf.Each %k: the bound fb is Fb<Binary>, not an integer'),
     ]),
    ('recursion', '}\n\narm py.F.A inline',
     '}\n\nmacro val.M(%f: Fb<Binary>)\n  cases(run())\n  effects()\n  feedback()\n{\n'
     '^entry:\n  val.M %f -> run ^R\n^R:\n  cf.Exit run\n}\n\narm py.F.A inline', [
         (50, 1, 'macro expansion recurses: val.M -> val.M'),
     ]),
    ('undeclaredexit', '  cf.Exit next\n^Failed',
     '  cf.Exit jump(next_head)\n^Failed', [
         (51, 3, 'declared exit next is not reached'),
         (65, 3, 'cf.Exit jump: jump is not a declared exit of F.A (miss, next, raise)'),
     ]),
    ('unreached', 'exits(next, miss, raise)',
     'exits(next, miss, raise, again)', [
         (51, 3, 'declared exit again is not reached'),
     ]),
    ('twoevents', 'exits(next, miss, again, raise)', 'exits(next, miss, again, raise) events(CALL, CALL)', [
         (3, 1, 'an event is listed twice'),
     ]),
    ('notfamily', '  exits(next, again)\n{',
     '  exits(next, again, redirect)\n{', [
         (71, 3, 'declared exit redirect is not reached'),
         (71, 3, 'exit redirect is not an exit of family F (next, miss, again, raise)'),
     ]),
    ('nomiss', 'exits(next, miss, raise)',
     'exits(next, raise)', [
         (59, 3, 'cf.Check where miss is not a declared exit'),
     ]),
    ('exitpayload', 'cf.Raise py.F.Failed, %e',
     'cf.Raise py.F.Failed, %l', [
         (67, 26, 'l is B, expected Err'),
     ]),
    ('ticket', '^Retry(%t: Ticket<Binary>)',
     '^Retry(%t: Ticket<Attr>)', [
         (76, 39, 'edge changed -> Retry: payload value 0 is Ticket<Binary>; parameter t is Ticket<Attr>'),
         (78, 18, 't is Ticket<Attr>, expected Ticket<Binary>'),
     ]),
    ('argtype', '%scale = val.Scale %l',
     '%scale = val.Scale x', [
         (61, 22, 'val.Scale: argument v is B; x is Src'),
     ]),
    ('lettype', '%l = frame.Use x : B',
     '%l = frame.Use x : O', [
         (56, 3, 'frame.Use(x) is B, expected O'),
         (58, 23, 'val.Test2: argument a is B; l is O'),
         (61, 23, 'val.Scale: argument v is B; l is O'),
     ]),
    ('discard', 'frame.RotateHomes PLUS, [x, y] : Unit',
     'frame.RotateHomes PLUS, [x, y] : Err', [
         (60, 3, '_ discards only Unit or a scalar, not Err'),
         (60, 3, 'frame.RotateHomes(PLUS, [x, y]) is Unit, expected Err'),
     ]),
    ('casesexpr', 'frame.RotateHomes PLUS, [x, y] : Unit',
     'obj.Box %l : Unit', [
         (60, 3, 'obj.Box has cases (ok, err): use a call terminator'),
     ]),
    ('nat', 'frame.RotateHomes PLUS, [x, y]',
     'frame.RotateHomes 1, [x, y]', [
         (60, 21, 'number 1 needs a numeric context'),
     ]),
    ('publishdst', '{dst = %z}',
     '{x = %z}', [
         (64, 18, 'frame.Publish {x = ...}: x is not a destination operand'),
     ]),
    ('spent', 'spent y, spent x',
     'spent dst, spent x', [
         (64, 36, 'spent(dst): dst is not a source operand'),
     ]),
    ('schema', 'macro val.Adapt(%f: Fb<Binary>)',
     'macro val.Adapt(%f: Fb<Attr>)', [
         (43, 34, 'edge due -> Changed: payload value 0 is Ticket<Attr>; parameter t is Ticket<Binary>'),
         (76, 13, 'val.Adapt: argument f is Fb<Attr>; fb is Fb<Binary>'),
     ]),
    ('evidence', 'val.Scale(%v: B)\n  -> Scaled51\n  effects()\n  pending',
     'val.Scale(%v: B)\n  -> Scaled51\n  effects()\n  c _PyValue_IntScaled as scalar', [
         (19, 3, 'c _PyValue_IntScaled needs evidence: review, contract'),
     ]),
    ('convention', 'effects(allocates, raises)\n  pending',
     'effects(allocates, raises)\n  c _PyValue_BoxInt64 as scalar evidence(review: "r", contract: "c")', [
         (21, 1, 'obj.Box declares allocates, but convention scalar reports no failure: '
          'a row that cannot fail does not declare allocates'),
         (24, 3, 'convention scalar maps onto a -> T row'),
     ]),
    ('raises', 'val.Scale(%v: B)\n  -> Scaled51\n  effects()',
     'val.Scale(%v: B)\n  -> Scaled51\n  effects(raises)', [
         (16, 1, 'a row with one outcome cannot raise: declare its error as a case'),
     ]),
    ('dup', 'enum Op(PLUS, MINUS);',
     'enum Op(PLUS, MINUS);\nenum Op(TIMES);', [
         (2, 1, 'Op is declared twice; first at base.rop:1'),
     ]),
    ('entry', '^entry:\n  %l',
     '^start:\n  %l', [
         (55, 2, 'the first block is entry()'),
     ]),
    ('macroguard', '^Run:\n  cf.Exit run',
     '^Run:\n  %a = frame.Use x : B\n  %b = frame.Use x : B\n  %g = val.Test2 %a, %b : Bool\n'
     '  cf.Check %g\n  cf.Exit run', [
         (47, 18, 'unknown name x'),
         (48, 18, 'unknown name x'),
         (50, 3, 'cf.Check in a macro, whose exits are its cases'),
     ]),
    ('effecton', 'effects(allocates, raises)\n  feedback(read(counter))',
     'effects(allocates on (z), raises)\n  feedback(read(counter))', [
         (51, 11, 'allocates on (z): no operand z'),
     ]),
    ('evidencekey', 'val.Scale(%v: B)\n  -> Scaled51\n  effects()\n  pending',
     'val.Scale(%v: B)\n  -> Scaled51\n  effects()\n  c s as scalar evidence(review: "r", contract: "c", why: "w")', [
         (19, 54, 'evidence why is not one of: review, contract'),
     ]),
    ('testbool', 'val.Scale(%v: B)\n  -> Scaled51\n  effects()\n  pending',
     'val.Scale(%v: B)\n  -> Scaled51\n  effects()\n  test(val.IsInlineInt(v))\n  pending', [
         (16, 1, 'test(...) is the true edge of a -> Bool row'),
     ]),
    ('action_prim', '%scale = val.Scale %l : Scaled51',
     '%d = own.Dup %l : O\n  %scale = val.Scale %d : Scaled51', [
         (62, 23, 'val.Scale: argument v is B; d is O'),
     ]),
    ('ambiguous', 'enum Op(PLUS, MINUS);',
     'enum Op(PLUS, MINUS);\nenum Sign(PLUS);', [
         (61, 21, 'PLUS is a member of Op, Sign: qualify it'),
     ]),
    ('nofield', 'fb: Fb<Binary>)\n',
     'fb: Fb<Binary>, o: Obj)\n', [
         (3, 55, 'operand o:Obj has no field kind'),
     ]),
    ('wideimm', 'fb: Fb<Binary>)\n',
     'fb: Fb<Binary>, n: U64)\n', [
         (3, 55, 'operand n:U64 needs 64 bits; an immediate has at most 32'),
     ]),
    ('acrosswords', 'y: Src, fb: Fb<Binary>)',
     'y: Src, n: U16, fb: Fb<Binary>)', [
         (3, 39, 'operand n:U16 needs 16 bits; field D and the next field of its word cannot hold it'),
     ]),
    ('toomany', 'fb: Fb<Binary>)\n',
     'fb: Fb<Binary>, a1: Src, a2: Src, a3: Src, a4: Src, a5: Src, a6: Src, a7: Src, a8: Src, a9: Src)\n', [
         (3, 127, 'operand a9: every field is taken'),
     ]),
    ('unreachable', '^Failed(%e: Err):\n  cf.Raise py.F.Failed, %e\n',
     '^Failed(%e: Err):\n  cf.Raise py.F.Failed, %e\n^Spare:\n  cf.Exit next\n', [
         (68, 2, 'block Spare is unreachable'),
     ]),
]


def check_source(src: str) -> list[tuple[int, str]]:
    program = rop_check.check([rop_syntax.parse(src, "base.rop"), LAYOUTS, *FACTS])
    return [(d.span.line, d.span.column, d.message) for d in program.diagnostics]


class ArmKindTests(unittest.TestCase):
    """Only an observer gates its family; no arm names another handler to
    run or the instruction pointer before the word, which monitoring no
    longer puts words over; a trailing arm is neither selected nor
    observed."""

    def messages(self, src: str) -> list[str]:
        return [message for _, _, message in check_source(src)]

    def test_outline_in_an_arm_only(self):
        arm = ("""family py.F()
  exits(next, miss);

arm py.F.A split
  effects()
  feedback()
  exits(miss)
{
^entry:
  cf.Goto ^Rest
^Rest outline:
  cf.Miss
}
""")
        self.assertEqual(self.messages(arm), [])
        macro = ("""macro val.M()
  cases(ok())
  effects()
  feedback()
{
^entry outline:
  cf.Exit ok
}
""")
        self.assertEqual(self.messages(macro),
                         ["entry outline: a macro's blocks are its consumers'; "
                          "outline the consumer's block"])

    def test_an_outlined_region_may_go_on(self):
        # Its function rejoins the frame's unit at the next word or the
        # target (rop_cgen.rejoin())
        arm = ("""family py.F()
  exits(next);

arm py.F.A split
  effects()
  feedback()
  exits(next)
{
^entry outline:
  cf.Goto ^Rest
^Rest:
  cf.Exit next
}
""")
        self.assertEqual(self.messages(arm), [])

    def test_observer_gates(self):
        src = ("""family py.F()
  exits(next) events(CALL);

arm py.F.A inline
  effects()
  feedback()
  exits(next)
{
^entry:
  cf.Exit next
}

arm py.F.Observed split observes gates
  effects()
  feedback()
  exits(next)
{
^entry:
  cf.Exit next
}
""")
        self.assertEqual(self.messages(src), [])

    def test_gates_needs_observes(self):
        src = ("""family py.F()
  exits(next);

arm py.F.A split gates
  effects()
  feedback()
  exits(next)
{
^entry:
  cf.Exit next
}
""")
        self.assertIn("only an observer (observes) gates its family",
                      self.messages(src))

    def test_no_dispatch_exit(self):
        src = ("""family py.F()
  exits(dispatch);

arm py.F.A split
  effects()
  feedback()
  exits(dispatch)
{
^entry:
  cf.Exit next
}
""")
        self.assertTrue(self.messages(src))

    def test_no_prev_head(self):
        # The instruction pointer before the word is not an operation: the
        # grammar has no spelling for binding it
        src = ("family py.F() exits(next);\n"
               "arm py.F.A inline effects() feedback() exits(next)\n"
               "{\n^entry:\n  %p = prev_head : Head\n  cf.Exit next\n}\n")
        self.assertIn("'prev_head' is not an operation",
                      parse_error(src).diagnostic.message)

    def test_trailing_is_not_observed(self):
        src = ("""family py.F()
  exits(next);

arm py.F.A inline observes trailing
  effects()
  feedback()
  exits(next)
{
^entry:
  cf.Exit next
}
""")
        self.assertTrue(any(m.startswith("a trailing arm belongs to the instruction "
                                         "before it") for m in self.messages(src)))

    # The roles of a delegation chain: only YieldFrom's and Send's arms, and a
    # send arm only by the walking row
    def test_chain_resume_is_yield_from(self):
        src = ("""family py.F()
  exits(next);

arm py.F.A split chain(resume)
  effects()
  feedback()
  exits(next)
{
^entry:
  cf.Exit next
}
""")
        self.assertIn("chain(resume) is an arm of family YieldFrom", self.messages(src))

    def test_chain_send_is_send(self):
        src = ("""family py.F()
  exits(next);

arm py.F.A split chain(send)
  effects()
  feedback()
  exits(next)
{
^entry:
  cf.Exit next
}
""")
        self.assertIn("chain(send) is an arm of family Send", self.messages(src))

    def test_chain_send_enters_by_the_walking_row(self):
        src = ("""family py.Send()
  exits(next);

arm py.Send.A split chain(send)
  effects()
  feedback()
  exits(next)
{
^entry:
  cf.Exit next
}
""")
        self.assertIn("chain(send): the arm enters a generator by frame.EnterGenerator "
                      "(exit enter ... complete)", self.messages(src))

    def test_chain_resume_suspends(self):
        src = ("""family py.YieldFrom()
  exits(next);

arm py.YieldFrom.A split chain(resume)
  effects()
  feedback()
  exits(next)
{
^entry:
  cf.Exit next
}
""")
        self.assertIn("chain(resume): the arm suspends its generator (exit yield)",
                      self.messages(src))

    def test_chain_role_is_known(self):
        src = ("""family py.Send()
  exits(next);

arm py.Send.A split chain(other)
  effects()
  feedback()
  exits(next)
{
^entry:
  cf.Exit next
}
""")
        self.assertIn("chain(other): a chain role is one of resume, send",
                      self.messages(src))

    def test_chain_role_has_one_arm(self):
        arm = ("arm py.YieldFrom.{} split chain(resume) effects() feedback() exits(next)\n"
               "{{\n^entry:\n  cf.Exit next\n}}\n")
        src = """family py.YieldFrom()
  exits(next);
""" + arm.format("A") + arm.format("B")
        self.assertIn("chain(resume) is YieldFrom.A's already", self.messages(src))

    def test_chain_roles_declared(self):
        program = rop_check.load(rop_files())
        roles = {a.name: a.chain for a in program.arms.values() if a.chain}
        self.assertEqual(roles, {"YieldFrom.Delegated": "resume", "Send.Gen": "send"})


class CheckTests(unittest.TestCase):
    def test_base_is_clean(self):
        self.assertEqual(check_source(CHECK_BASE), [])

    def test_negative_fixtures(self):
        for name, old, new, expected in CHECK_CASES:
            with self.subTest(name):
                self.assertIn(old, CHECK_BASE)
                found = check_source(CHECK_BASE.replace(old, new, 1))
                self.assertEqual(sorted(found), sorted(expected))

    def test_diagnostic_format(self):
        src = CHECK_BASE.replace(", err ^Failed\n", "\n", 1)
        program = rop_check.check([rop_syntax.parse(src, "add.rop"), LAYOUTS, *FACTS])
        self.assertIn("add.rop:62:3: F.A: obj.Box at add.rop:62 has no edge for err",
                      [str(d) for d in program.diagnostics])

    # Targets, typed facts
    MORE_CASES = [
        ("""family py.F(a: Src, b: Src, c: Src, u: FarHead)
  exits(next);
""",
         [(1, 37, "operand u:FarHead needs 32 bits; field D and the next field of its "
           "word cannot hold it")]),
        ("""family py.F(t: NearHead, u: FarHead)
  exits(branch, jump);

arm py.F.A inline
  effects()
  feedback()
  exits(branch, jump)
{
^entry:
  cf.Branch true -> ^N, ^J
^N:
  cf.Exit branch(t)
^J:
  cf.Exit jump(u)
}
""",
         []),
        ("""extern obj.H(%v: B)
  -> O
  effects()
  ensures(result.val.IsObject(result, int))
  pending;
""",
         [(4, 18, "fact val.IsObject takes no type argument")]),
        # The declaration gives a fact's subjects and type parameter
        ("""extern obj.H(%v: B)
  -> Unit
  effects()
  requires(obj.IsExact(v, long))
  pending;
""",
         [(4, 12, "fact obj.IsExact names a builtin type last"),
          (4, 12, "fact obj.IsExact takes 1 subject, not 2"),
          (4, 12, "fact obj.IsExact(v, long): no operand long")]),
        ("""extern obj.H(%v: B)
  -> Unit
  effects()
  requires(obj.IsExact(), exact(v))
  pending;
""",
         [(4, 12, "fact obj.IsExact names a builtin type last"),
          (4, 12, "fact obj.IsExact takes 1 subject, not 0"),
          (4, 27, "fact exact is not a declared fact (lib/facts.rop)")]),
        ("""extern obj.H(%v: B)
  -> O
  effects()
  ensures(result.obj.IsExact(result, frozenset))
  pending;
""", []),
        # An optional owner may bind any destination: its absence leaves the
        # home vacant
        ("""family py.F(d: Dst, e: Maybe<Dst>, x: Src)
  exits(next);

point py.F.Done(current, next_head, clear) keep() spent(x) defs(d, e);

extern obj.H(%v: B)
  -> Maybe<O>
  effects()
  pending;

arm py.F.A inline
  effects(writes(*), releases)
  feedback()
  exits(next)
{
^entry:
  %x_v = frame.Use x : B
  %m = obj.H %x_v : Maybe<O>
  frame.Publish {e = %m} retire [spent x, old e] at py.F.Done
  cf.Exit next
}
""",
         []),
        ("""family py.F(d: Dst, x: Src)
  exits(next);

point py.F.Done(current, next_head, clear) keep() spent(x) defs(d);

extern obj.H(%v: B)
  -> Maybe<O>
  effects()
  pending;

arm py.F.A inline
  effects(writes(*), releases)
  feedback()
  exits(next)
{
^entry:
  %x_v = frame.Use x : B
  %m = obj.H %x_v : Maybe<O>
  frame.Publish {d = %m} retire [spent x, old d] at py.F.Done
  cf.Exit next
}
""",
         []),
        # Parameter modes: borrows names a linear parameter, spends a source
        # one, and spending takes the source out of its home (writes)
        ("""extern own.RetireFailedCall(%a: Pin, s: Span<Src>, %e: Err)
  -> Err
  effects(writes(*), releases(nodrain))
  borrows(a)
  spends(s)
  pending;
""", []),
        ("""extern own.RetireSources(%v: B, s: Src)
  -> Unit
  effects(writes(*), releases)
  borrows(v)
  spends(v)
  pending;
""",
         [(3, 3, "borrows(v): v is not a linear parameter"),
          (3, 3, "spends(v): v is not a source parameter")]),
        ("""macro val.M(s: Span<Src>)
  -> Unit
  effects()
  feedback()
  spends(s)
  pending;
""",
         [(3, 3, "spends(s): spending a source takes it out of its home; declare writes")]),
    ]

    def test_targets_and_typed_facts(self):
        for src, expected in self.MORE_CASES:
            with self.subTest(src):
                program = rop_check.check([rop_syntax.parse(src, "t.rop"), LAYOUTS, *FACTS])
                self.assertEqual([(d.span.line, d.span.column, d.message)
                                  for d in program.diagnostics], expected)

    def test_linear_types(self):
        handles = rop_check.HandleType
        self.assertTrue(rop_check.is_linear(handles(rop_check.Handle.Route)))
        self.assertTrue(rop_check.is_linear(rop_check.SchemaType(
            rop_check.SchemaCtor.Ticket, rop_check.Schema.Binary)))
        self.assertFalse(rop_check.is_linear(rop_check.SchemaType(
            rop_check.SchemaCtor.Candidate, rop_check.Schema.Binary)))

    def test_graph_info(self):
        program = rop_check.check([rop_syntax.parse(CHECK_BASE, "base.rop"), LAYOUTS, *FACTS])
        info = program.graphs["F.G"]
        self.assertEqual(info.order, ("entry", "Retry", "Loop", "After"))
        self.assertEqual(info.idom["Loop#each0"], "Loop")
        self.assertEqual(info.preds["After"], ("Loop",))
        self.assertEqual(info.exits_used, {"next", "again"})
        self.assertEqual(rop_print.type_text(info.types["k"]), "Size")
        self.assertEqual(rop_print.type_text(info.types["fb"]), "Fb<Binary>")

    ENCODINGS = [
        ("""family py.F(d: Dst, x: Src, y: Src, f: Fb<Binary>)
  exits(next);
""", 0,
         [("d", "A"), ("x", "B"), ("y", "C"), ("f", "D")]),
        ("""family py.F(d: Dst, k: Bool, i: U16)
  exits(next);
""", 0,
         [("d", "A"), ("k", "B"), ("i", "C+D")]),
        # A span's count takes a field, like an argument descriptor's
        ("""family py.F(d: Dst, s: Span<Src>, a: Src, b: Src, c: Src, n: Name, i: U16)
  exits(next);
""", 1,
         [("d", "A"), ("s", "B"), ("a", "C"), ("b", "D"), ("c", "P0"), ("n", "P1"),
          ("i", "P2")]),
        ("""family py.F(t: NearHead, m: Maybe<U8>, a: Src, b: Src, w: U32)
  exits(next);
""", 1,
         [("t", "A"), ("m", "B"), ("a", "C"), ("b", "D"), ("w", "P0+P1")]),
        # A near target takes one field, a far one (32-bit) three of the head
        # or two 16-bit payload fields of the same operand word
        ("""family py.F(t: NearHead, u: FarHead, s: Src)
  exits(next);
""", 1,
         [("t", "A"), ("u", "B+C+D"), ("s", "P0")]),
        ("""family py.F(a: Src, b: Src, c: Src, d: Src, u: FarHead)
  exits(next);
""", 1,
         [("a", "A"), ("b", "B"), ("c", "C"), ("d", "D"), ("u", "P0+P1")]),
        # An argument descriptor's count takes a field; its homes follow
        ("""family py.F(d: Dst, fn: Src, a: Args, f: Fb<Call>)
  exits(next);
""", 0,
         [("d", "A"), ("fn", "B"), ("a", "C"), ("f", "D")]),
        # Consecutive small immediates share one field
        ("""enum R(A, B, C, D, E);

family py.F(d: Dst, r: Enum<R>, k: Bool, f: Fb<Binary>)
  exits(next);
""", 0, [("d", "A"), ("r", "B"), ("k", "B"), ("f", "C")]),
        # ... unless the second does not fit in what is left, or a home
        # comes between them
        ("""family py.F(d: Dst, a: U8, b: U8, c: Bool, s: Src, k: Bool)
  exits(next);
""", 1,
         [("d", "A"), ("a", "B"), ("b", "C"), ("c", "C"), ("s", "D"), ("k", "P0")]),
    ]

    def test_shared_immediates(self):
        src = ("""enum R(A, B, C, D, E);

family py.F(d: Dst, r: Enum<R>, k: Bool, f: Fb<Binary>)
  exits(next);
""")
        program = rop_check.check([rop_syntax.parse(src, "t.rop"), LAYOUTS, *FACTS])
        self.assertEqual(program.diagnostics, ())
        r, k = program.encodings["F"].placements[1:3]
        self.assertEqual((r.shift, r.bits, r.shared), (0, 3, True))
        self.assertEqual((k.shift, k.bits, k.shared), (3, 1, True))

    def test_derived_encoding(self):
        for src, words, expected in self.ENCODINGS:
            with self.subTest(src):
                program = rop_check.check([rop_syntax.parse(src, "t.rop"), LAYOUTS, *FACTS])
                self.assertEqual(program.diagnostics, ())
                encoding = program.encodings["F"]
                self.assertEqual(encoding.words, words)
                self.assertEqual([(p.operand, "+".join(s.name for s in p.slots))
                                  for p in encoding.placements], expected)


class DefinitionTests(unittest.TestCase):
    """The checked-in definitions."""

    @classmethod
    def setUpClass(cls):
        cls.program = rop_check.load(rop_files())

    def test_definitions_check(self):
        self.assertEqual([str(d) for d in self.program.diagnostics], [])

    def test_pilot(self):
        p = self.program
        # The declared arms; slot-class members are LocalsArmTests'
        self.assertEqual(sorted(a.name for a in p.arms_of("Add") if a.locals is None),
                         ["Add.Extended", "Add.Float", "Add.Generic", "Add.Int", "Add.PyMethod", "Add.Text"])
        self.assertIn("GetAttr.Instance", p.arms)
        self.assertIsNotNone(p.macros["fb.AdaptBeforeUseAdd"].graph)
        self.assertIsNotNone(p.macros["frame.BinaryAtOrigin"].graph)

    def test_pending_rows(self):
        pending = set(self.program.pending)
        for name in ("frame.GetattrAtOrigin", "frame.GetmethodAtOrigin"):
            self.assertNotIn(name, pending)
            self.assertIsNotNone(self.program.macros[name].graph)
        for x in self.program.externs.values():
            if x.c is not None:
                self.assertNotIn(x.name, pending)

    def test_every_family_has_an_encoding(self):
        self.assertTrue(self.program.families)
        for fam in self.program.families.values():
            with self.subTest(fam.name):
                encoding = self.program.encodings[fam.name]
                self.assertEqual(len(encoding.placements), len(fam.params))
                self.assertTrue(fam.exits)

    def test_no_stack_notions(self):
        words = ("pop", "push", "stack", "unused", "window", "uop", "replaces",
                 "exchange")
        for path in rop_files():
            text = path.read_text().lower()
            for word in words:
                with self.subTest(path=path.name, word=word):
                    self.assertNotRegex(text, rf"\b{word}\b")

    def test_monitor_events_follow_the_declared_events(self):
        """The slots of a word's tools come from its family's events(...) by
        one rule: BRANCH_LEFT is a flag, one local event is the primary, and
        a STOP_ITERATION beside another primary has its own slot."""
        from types import SimpleNamespace
        monitor_events = ir_metadata_generator.monitor_events

        def arm(*events):
            return SimpleNamespace(events=events, dotted="Test.Arm")

        self.assertEqual(monitor_events(arm()), (None, False, False))
        self.assertEqual(monitor_events(arm("CALL", "C_RETURN", "C_RAISE")),
                         ("CALL", False, False))
        self.assertEqual(monitor_events(arm("BRANCH_LEFT", "BRANCH_RIGHT")),
                         ("BRANCH_RIGHT", True, False))
        self.assertEqual(monitor_events(arm("STOP_ITERATION", "BRANCH_LEFT")),
                         ("STOP_ITERATION", True, False))
        self.assertEqual(
            monitor_events(arm("BRANCH_LEFT", "BRANCH_RIGHT", "STOP_ITERATION")),
            ("BRANCH_RIGHT", True, True))
        self.assertEqual(monitor_events(arm("PY_START", "PY_RESUME")),
                         ("PY_START", False, False))
        with self.assertRaises(ValueError):
            monitor_events(arm("CALL", "PY_RETURN"))
        with self.assertRaises(ValueError):
            monitor_events(arm("BRANCH_LEFT"))

    def test_every_declared_family_has_a_primary_event(self):
        header = (ROP_DIR.parent.parent / "Include" / "internal"
                  / "pycore_ir_metadata.h").read_text()
        for path in rop_files():
            for decl in rop_syntax.parse(path.read_text(), path.name).decls:
                if not isinstance(decl, rop_syntax.Family) or not decl.events:
                    continue
                with self.subTest(decl.name):
                    self.assertRegex(
                        header,
                        rf"\[\d+\] = PY_MONITORING_EVENT_\w+, /\* {decl.name}\.")


if __name__ == "__main__":
    unittest.main()
