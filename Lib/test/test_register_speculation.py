"""Tests of the speculation construct of the register instruction
definitions: the frequency, target and label of each edge of a cf.Branch or
a case terminator (rop_model.Edge), cf.Check as a cf.Branch to miss, the
verifier's labels and its rule that an edge leading only to cold exits is
declared cold (rop_verify), and the C lowering of frequencies (rop_cgen)."""

import unittest
from dataclasses import replace

from test import test_tools

test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import rop_check
    import rop_generator
    import rop_model
    import rop_print
    import rop_syntax
    import rop_verify

# The declared layouts, which a fixture's feedback clauses and field
# operations name
LAYOUTS = rop_syntax.parse_file(rop_check.ROP_DIR / "lib" / "layouts.rop")
# The fact declarations, and the rows they use
FACTS = [rop_syntax.parse_file(p) for p in rop_check.FACT_FILES]

from rop_model import EdgeLabel, Freq, Resume

SPECULATE = """\
family py.S(dst: Dst, x: Src, fb: Fb<Binary>)
  exits(next, miss, raise) generic(Generic);

point py.S.Done(current, next_head, clear) keep() spent(x) defs(dst);

point py.S.Failed(current, site, pending) keep(x) spent() defs();

extern primitive val.IsObj(%v: B)
  -> Bool
  effects()
  test(val.IsObject(v))
  c IS_OBJECT as bool
  evidence(
    review: "r",
    contract: "c");

leaf @probe(%f: Fb<Binary>)
  cases(hit(), cold absent())
  effects(reads)
  c PROBE as bool_cases
  evidence(
    review: "r",
    contract: "c");

leaf @scribble()
  -> Unit
  effects(writes(*))
  c SCRIBBLE as unit
  evidence(
    review: "r",
    contract: "writes(*): a test fixture. c");

leaf @box(%v: B)
  cases(ok(%z: O), err(%e: Err))
  effects(allocates, raises)
  c BOX as value_or_null
  evidence(
    review: "r",
    contract: "c");

arm py.S.Fast shared
  effects(reads, writes(*), allocates, raises, releases on (dst))
  feedback()
  exits(next, miss, raise)
{
^entry:
  %v = frame.Use x : B
  %o = val.IsObj %v : Bool
  cf.Branch %o -> ^Probe, miss
^Probe:
  call.Leaf @probe(%fb) -> hit ^Box, absent ^Miss
^Box:
  call.Leaf @box(%v) -> ok ^Finish, cold err ^Failed
^Failed(%e: Err):
  cf.Raise py.S.Failed, %e
^Finish(%z: O):
  frame.Publish {dst = %z} retire [spent x, old dst] at py.S.Done
  cf.Exit next
^Miss:
  cf.Miss
}

arm py.S.Generic shared
  effects(writes(*), allocates, raises, releases on (dst))
  feedback()
  exits(next, raise)
{
^entry:
  %v = frame.Use x : B
  call.Leaf @box(%v) -> ok ^Finish, cold err ^Failed
^Failed(%e: Err):
  cf.Raise py.S.Failed, %e
^Finish(%z: O):
  frame.Publish {dst = %z} retire [spent x, old dst] at py.S.Done
  cf.Exit next
}
"""


def checked(src: str) -> rop_check.Program:
    program = rop_check.check([rop_syntax.parse(src, "s.rop"), LAYOUTS, *FACTS])
    assert not program.diagnostics, [str(d) for d in program.diagnostics]
    return program


def diagnostics(src: str) -> list[tuple[int, int, str, str]]:
    return [(d.span.line, d.span.column, d.definition, d.message)
            for d in rop_verify.verify(checked(src))]


def verified(src: str) -> rop_check.Program:
    """The program with the verifier's labels on its edges"""
    program = checked(src)
    graphs: dict[str, rop_model.Graph] = {}
    assert not rop_verify.verify(program, {}, graphs)
    return replace(program, **rop_verify.with_labels(program, graphs))


def edges(program: rop_check.Program, arm: str) -> dict[tuple[str, str], rop_model.Edge]:
    """The edges of an arm by (block, case)"""
    return {(b.label, e.case): e for b in program.arms[arm].graph.blocks
            for e in rop_model.term_edges(b.term)}


def lowered(program: rop_check.Program, arm: str) -> str:
    p = rop_generator.lower_all(rop_verify.verified(program), rop_generator.number_arms(program))
    low = p.lowered[arm]
    return "\n".join(low.body + [line for c in low.cold for line in c.body])


class SyntaxTests(unittest.TestCase):
    def test_frequencies_and_miss_round_trip(self):
        src = SPECULATE.replace(
            "  call.Leaf @probe(%fb) -> hit ^Box, absent ^Miss",
            "  call.Leaf @probe(%fb) -> likely hit ^Box, normal absent ^Miss").replace(
            "  cf.Branch %o -> ^Probe, miss", "  cf.Branch %o -> likely ^Probe, miss")
        parsed = rop_syntax.parse(src, "s.rop")
        self.assertEqual(rop_print.print_file(parsed), src)
        found = edges(checked(src), "S.Fast")
        self.assertIs(found["entry", "true"].freq, Freq.likely)
        self.assertIsNone(found["entry", "false"].target)
        self.assertIs(found["entry", "false"].freq, Freq.cold)
        self.assertIs(found["Probe", "absent"].freq, Freq.normal)

    def test_a_miss_takes_no_frequency(self):
        src = SPECULATE.replace("-> ^Probe, miss", "-> ^Probe, cold miss")
        with self.assertRaisesRegex(rop_model.RopError, "a miss edge is cold"):
            rop_syntax.parse(src, "s.rop")

    def test_one_likely_edge(self):
        src = SPECULATE.replace("-> ^Probe, miss", "-> likely ^Probe, likely ^Miss")
        program = rop_check.check([rop_syntax.parse(src, "s.rop"), LAYOUTS, *FACTS])
        self.assertEqual([d.message for d in program.diagnostics],
                         ["cf.Branch at s.rop:49 has more than one likely edge (true, false)"])


class FrequencyTests(unittest.TestCase):
    def test_an_unwritten_frequency_is_the_case_default(self):
        found = edges(checked(SPECULATE), "S.Fast")
        self.assertIs(found["Probe", "hit"].freq, Freq.normal)
        self.assertIs(found["Probe", "absent"].freq, Freq.cold)
        self.assertIs(found["Box", "err"].freq, Freq.cold)

    def test_a_use_overrides_the_default(self):
        src = SPECULATE.replace("-> hit ^Box, absent ^Miss", "-> cold hit ^Box, normal absent ^Miss")
        found = edges(checked(src), "S.Fast")
        self.assertIs(found["Probe", "hit"].freq, Freq.cold)
        self.assertIs(found["Probe", "absent"].freq, Freq.normal)

    def test_check_is_its_branch_to_miss(self):
        check = SPECULATE.replace("  cf.Branch %o -> ^Probe, miss\n^Probe:\n",
                                  "  cf.Check %o\n")
        guard = next(s for s in checked(check).arms["S.Fast"].graph.blocks[0].stmts
                     if isinstance(s, rop_model.Guard))
        cont = rop_model.Target("Probe", ())
        branch = checked(SPECULATE).arms["S.Fast"].graph.blocks[0].term
        self.assertEqual(rop_model.check_edges(guard, cont),
                         (branch.if_true, branch.if_false))
        self.assertEqual(diagnostics(check), diagnostics(SPECULATE))
        self.assertEqual(lowered(checked(check), "S.Fast"),
                         lowered(checked(SPECULATE), "S.Fast"))


class LabelTests(unittest.TestCase):
    def test_labels(self):
        found = edges(verified(SPECULATE), "S.Fast")
        self.assertEqual(found["entry", "false"].label, EdgeLabel(Resume.restartable))
        self.assertEqual(found["Probe", "absent"].label, EdgeLabel(Resume.restartable))
        # The box allocated: after it the word does not restart, and each
        # path reaches its point with no further action
        self.assertEqual(found["Box", "ok"].label, EdgeLabel(Resume.post_action, "S.Done"))
        self.assertEqual(found["Box", "err"].label,
                         EdgeLabel(Resume.post_action, "S.Failed"))

    def test_an_action_before_the_point(self):
        src = SPECULATE.replace(
            "^Failed(%e: Err):\n  cf.Raise py.S.Failed, %e\n^Finish(%z: O):\n  frame.Publish",
            "^Failed(%e: Err):\n  cf.Raise py.S.Failed, %e\n^Finish(%z: O):\n"
            "  call.Leaf @scribble() : Unit\n  frame.Publish", 1)
        found = edges(verified(src), "S.Fast")
        self.assertEqual(found["Box", "ok"].label, EdgeLabel(Resume.post_action))
        self.assertEqual(found["Box", "err"].label,
                         EdgeLabel(Resume.post_action, "S.Failed"))

    def test_a_miss_after_an_action(self):
        src = SPECULATE.replace(
            "  %o = val.IsObj %v : Bool\n",
            "  call.Leaf @scribble() : Unit\n  %o = val.IsObj %v : Bool\n", 1)
        self.assertEqual(diagnostics(src), [
            (50, 27, "S.Fast", "restart: edge false of cf.Branch -> miss follows "
             "call.Leaf @scribble at s.rop:48: the word cannot restart"),
            (61, 3, "S.Fast", "restart: exit miss follows call.Leaf @scribble at "
             "s.rop:48: the word cannot restart"),
        ])

    def test_an_undeclared_cold_edge(self):
        src = SPECULATE.replace("-> ok ^Finish, cold err ^Failed", "-> ok ^Finish, err ^Failed", 1)
        self.assertEqual(diagnostics(src), [
            (53, 37, "S.Fast", "speculation: edge err of call.Leaf @box leads only to "
             "cold exits (raise); declare it cold"),
        ])

    def test_the_dump(self):
        program = verified(SPECULATE)
        lines = [line for line in rop_verify.edge_lines(program) if line.startswith("S.Fast ")]
        self.assertEqual(lines, [
            "S.Fast entry: cf.Branch true -> ^Probe normal restartable",
            "S.Fast entry: cf.Branch false -> miss cold restartable",
            "S.Fast Probe: call.Leaf @probe hit -> ^Box normal restartable",
            "S.Fast Probe: call.Leaf @probe absent -> ^Miss cold restartable",
            "S.Fast Box: call.Leaf @box ok -> ^Finish normal post-action at S.Done",
            "S.Fast Box: call.Leaf @box err -> ^Failed cold post-action at S.Failed",
        ])


class LoweringTests(unittest.TestCase):
    def test_cold_edges_are_unlikely(self):
        text = lowered(checked(SPECULATE), "S.Fast")
        self.assertIn("if (Py_UNLIKELY(!(o))) {\n    JUMP_TO_PREDICTED(S_Generic);", text)
        self.assertIn("if (Py_UNLIKELY(!PROBE(", text)
        self.assertIn("if (Py_UNLIKELY(PyValue_IsNull(", text)

    def test_a_likely_edge_falls_through(self):
        src = SPECULATE.replace(
            "  call.Leaf @probe(%fb) -> hit ^Box, absent ^Miss\n^Box:\n",
            "  cf.Branch %o -> ^Other, likely ^Box\n"
            "^Other:\n  call.Leaf @box(%v) -> ok ^Finish, cold err ^Failed\n^Box:\n").replace(
            "^Miss:\n  cf.Miss\n", "", 1)
        text = lowered(checked(src), "S.Fast")
        self.assertIn("if (o) {\n    goto rop_S_Fast_Other;\n}\nIR_PUBLISH_IP();\n"
                      "ret1 = BOX(v);", text)
