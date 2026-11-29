"""Tests of implicit allocation failure in the register instruction
definitions (Tools/cases_generator/rop_alloc.py): the effective declarations
of allocation-only rows and macros, the generated failure edge at each use,
the raise point and releases that rop_verify derives from the ownership
state there, mixed rows, and the rules that keep the declarations exact."""

import unittest
from dataclasses import replace

from test import test_tools

test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import rop_check
    import rop_generator
    import rop_syntax
    import rop_verify
    from rop_model import (ALLOC_FAILED, CallTerm, Cases, Exit, Freq, Publish,
                           Resume, Returns)

# The declared layouts, which a fixture's feedback clauses name
LAYOUTS = rop_syntax.parse_file(rop_check.ROP_DIR / "lib" / "layouts.rop")
# The fact declarations, and the rows they use
FACTS = [rop_syntax.parse_file(p) for p in rop_check.FACT_FILES]

ALLOC = """\
family py.A(dst: Dst, x: Src, y: Src)
  exits(next, miss, raise);

point py.A.Done(current, next_head, clear) keep() spent(y, x) defs(dst);

point py.A.Failed(current, site, pending) keep(x, y) spent() defs();

extern helper @box(%a: B, %b: B)
  -> O
  effects(allocates)
  ensures(result.obj.IsExact(result, int))
  c BOX as value_or_null
  evidence(
    review: "r",
    contract: "c");

extern helper @hash(%a: B, %b: B)
  cases(ok(%z: O), err(%e: Err))
  effects(allocates, raises)
  c HASH as value_or_null
  evidence(
    review: "r",
    contract: "c");

macro obj.Boxed(%a: B, %b: B)
  -> O
  effects(allocates)
  feedback()
{
^entry:
  %z = call.Leaf @box(%a, %b) : O
  cf.Exit %z
}

arm py.A.Box shared
  effects(writes, allocates, releases on (dst))
  feedback()
  exits(next)
  ensures(next.obj.IsExact(dst, int))
{
^entry:
  %l = frame.Use x : B
  %r = frame.Use y : B
  %z = call.Leaf @box(%l, %r) : O
  frame.Publish {dst = %z} retire [spent y, spent x, old dst] at py.A.Done
  cf.Exit next
}

arm py.A.Held shared
  effects(writes, allocates, releases on (dst))
  feedback()
  exits(next)
{
^entry:
  %l = frame.Use x : B
  %r = frame.Use y : B
  %d = own.Dup %l : O
  %z = obj.Boxed %l, %r : O
  frame.Publish {dst = %z} retire [spent y, spent x, old dst, owned %d] at py.A.Done
  cf.Exit next
}

arm py.A.Hash shared
  effects(writes, allocates, raises, releases on (dst))
  feedback()
  exits(next, raise)
{
^entry:
  %l = frame.Use x : B
  %r = frame.Use y : B
  call.Leaf @hash(%l, %r) -> ok ^Done, cold err ^Failed
^Failed(%e: Err):
  cf.Raise py.A.Failed, %e
^Done(%z: O):
  frame.Publish {dst = %z} retire [spent y, spent x, old dst] at py.A.Done
  cf.Exit next
}
"""


def load(src: str):
    """Check, derive the allocation points and verify, as rop_verify.load"""
    program = rop_check.check([rop_syntax.parse(src, "alloc.rop"), LAYOUTS, *FACTS])
    assert not program.diagnostics, [str(d) for d in program.diagnostics]
    program, derived = rop_verify.derive_alloc_points(program)
    labelled = {}
    found = list(derived) + list(rop_verify.verify(program, {}, labelled))
    return replace(program, **rop_verify.with_labels(program, labelled)), found


def messages(src: str) -> list[str]:
    program = rop_check.check([rop_syntax.parse(src, "alloc.rop"), LAYOUTS, *FACTS])
    found = list(program.diagnostics)
    if not found:
        found = list(rop_verify.verify(program))
    return [f"{d.definition}: {d.message}" for d in found]


def failure_edge(arm):
    for b in arm.graph.blocks:
        if isinstance(b.term, CallTerm):
            for e in b.term.edges:
                if e.case == ALLOC_FAILED:
                    return b, e
    return None, None


class AllocationTest(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        cls.program, cls.found = load(ALLOC)

    def test_fixture_verifies(self):
        self.assertEqual(self.found, [])

    def test_effective_declarations(self):
        box = self.program.externs["box"]
        self.assertIsInstance(box.result, Cases)
        self.assertEqual([(c.name, c.freq) for c in box.result.cases],
                         [("result", Freq.normal), (ALLOC_FAILED, Freq.cold)])
        boxed = self.program.macros["obj.Boxed"]
        self.assertEqual([c.name for c in boxed.result.cases], ["result", ALLOC_FAILED])

    def test_generated_edge_and_point(self):
        arm = self.program.arms["A.Box"]
        block, edge = failure_edge(arm)
        self.assertIsNotNone(edge)
        self.assertEqual(block.term.callee, "box")
        self.assertIs(edge.freq, Freq.cold)
        self.assertIs(edge.label.resume, Resume.post_action)
        self.assertEqual(edge.label.point, "A.AllocFailed")
        fail = next(b for b in arm.graph.blocks if b.label == edge.target.label)
        self.assertTrue(fail.implicit)
        self.assertEqual(fail.stmts, ())
        self.assertIsInstance(fail.term, Exit)
        self.assertEqual(fail.term.kind, "raise")
        self.assertEqual(fail.term.args[0].name, "A.AllocFailed")
        point = self.program.points["A.AllocFailed"]
        self.assertTrue(point.implicit)
        self.assertEqual((point.keep, point.spent, point.defs), (("x", "y"), (), ()))
        self.assertEqual((point.frame.value, point.pc.value, point.exc.value),
                         ("current", "site", "pending"))

    def test_releases_held_owners(self):
        arm = self.program.arms["A.Held"]
        _, edge = failure_edge(arm)
        fail = next(b for b in arm.graph.blocks if b.label == edge.target.label)
        (publish,) = fail.stmts
        self.assertIsInstance(publish, Publish)
        self.assertEqual(publish.bindings, ())
        self.assertEqual([(d.kind.value, d.subject) for d in publish.debts],
                         [("owned", "d")])
        self.assertEqual(publish.point, "A.AllocFailed")

    def test_macro_failure_leaves_by_its_case(self):
        macro = self.program.macros["obj.Boxed"]
        _, edge = failure_edge(macro)
        fail = next(b for b in macro.graph.blocks if b.label == edge.target.label)
        self.assertEqual(fail.term.kind, ALLOC_FAILED)

    def test_mixed_row_keeps_its_edge(self):
        hash_row = self.program.externs["hash"]
        self.assertEqual([c.name for c in hash_row.result.cases], ["ok", "err"])
        arm = self.program.arms["A.Hash"]
        self.assertEqual(failure_edge(arm), (None, None))
        self.assertNotIn("A.AllocFailed", {
            b.term.args[0].name for b in arm.graph.blocks
            if isinstance(b.term, Exit) and b.term.kind == "raise"})

    def test_raise_is_an_exit_of_the_arm(self):
        arm = self.program.arms["A.Box"]
        self.assertNotIn("raise", arm.contract.exits)
        self.assertIn("raise", rop_check.arm_exits(arm))
        fmt = rop_generator.arm_format(self.program, arm)
        self.assertIn("_PyIR_RAISES", fmt.effects)

    def test_edge_dump(self):
        lines = rop_verify.edge_lines(self.program)
        self.assertIn("A.Box entry: call.Leaf @box alloc_failed -> ^AllocFailed1 cold "
                      "post-action at A.AllocFailed implicit", lines)

    def test_c_lowering(self):
        products = rop_generator.lower_all(rop_verify.verified(self.program),
                                           rop_generator.number_arms(self.program))
        low = products.lowered["A.Held"]
        text = "\n".join(low.body + [line for c in low.cold for line in c.body])
        self.assertIn("if (Py_UNLIKELY(PyValue_IsNull(", text)
        number = products.points["A.AllocFailed"]
        # The owner the arm holds is released (a close whose zero path drains
        # the finalizer queue), then the word raises
        self.assertIn(f"_PyValue_XCloseDraining(d);\nPROCESS_ERROR_AT(RAISE, {number}, this_instr);",
                      text)


class RuleTest(unittest.TestCase):

    def check(self, old: str, new: str, expected: str):
        self.assertIn(old, ALLOC)
        found = messages(ALLOC.replace(old, new))
        self.assertTrue(any(expected in m for m in found), found)

    def test_raises_on_allocation_only_arm(self):
        self.check("""arm py.A.Box shared
  effects(writes, allocates, releases on (dst))
  feedback()
  exits(next)""", """arm py.A.Box shared
  effects(writes, allocates, raises, releases on (dst))
  feedback()
  exits(next, raise)""",
                   "A.Box: effects: A.Box declares raises and exit raise, but it raises "
                   "only when an allocation fails, which is implicit: arms declare only "
                   "semantic exceptions")

    def test_infallible_row_declares_no_allocates(self):
        self.check("c BOX as value_or_null", "c BOX as value",
                   "box: box declares allocates, but convention value reports no "
                   "failure: a row that cannot fail does not declare allocates")

    def test_allocation_only_row_has_one_failure(self):
        self.check("""  -> O
  effects(allocates)
  ensures(result.obj.IsExact(result, int))""", """  cases(ok(%z: O), err(%e: Err))
  effects(allocates)""",
                   "box: box is allocation-only: convention value_or_null has 1 "
                   "outcomes besides its failure, and the row declares 2 cases")

    def test_declared_failure_case(self):
        self.check("cases(ok(%z: O), err(%e: Err))\n  effects(allocates, raises)",
                   "cases(ok(%z: O), alloc_failed(%e: Err))\n  effects(allocates, raises)",
                   "hash: case alloc_failed is the generated failure of an "
                   "allocation-only row or macro; declare allocates")

    def test_macro_that_does_not_allocate(self):
        self.check("""  %z = call.Leaf @box(%a, %b) : O
  cf.Exit %z""", """  %z = own.Dup %a : O
  cf.Exit %z""",
                   "obj.Boxed: obj.Boxed declares allocates, but nothing in its body "
                   "can fail to allocate")

    def test_macro_holds_no_owner(self):
        self.check("""  %z = call.Leaf @box(%a, %b) : O
  cf.Exit %z""", """  %d = own.Dup %a : O
  %z = call.Leaf @box(%a, %b) : O
  cf.Exit %z""",
                   "obj.Boxed: ownership: d is held where an allocation can fail; "
                   "a macro cannot release it there")

    def test_nothing_published_before(self):
        self.check("""  %z = call.Leaf @box(%l, %r) : O
  frame.Publish {dst = %z} retire [spent y, spent x, old dst] at py.A.Done
  cf.Exit next""", """  frame.Publish {dst = null} retire [old dst] at py.A.Done
  %z = call.Leaf @box(%l, %r) : O
  cf.Exit next""", "A.Box: points: an allocation can fail after dst is published")


class TreeTest(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        cls.program = rop_verify.load(rop_check.source_files())

    def test_tree_verifies(self):
        self.assertEqual([str(d) for d in self.program.diagnostics], [])

    def test_add_int(self):
        arm = self.program.arms["Add.Int"]
        self.assertNotIn("raise", arm.contract.exits)
        _, edge = failure_edge(arm)
        self.assertEqual(edge.label.point, "Add.AllocFailed")
        point = self.program.points["Add.AllocFailed"]
        self.assertEqual((point.keep, point.spent), (("x", "y"), ()))

    def test_allocation_only_points_are_generated(self):
        for name in ("Add.BoxFailed", "Binary.BoxFailed", "CellMake.Failed",
                     "Function.Failed", "MaterializeKwargs.Failed", "BuildSlice.Failed"):
            with self.subTest(point=name):
                self.assertNotIn(name, self.program.points)


if __name__ == "__main__":
    unittest.main()
