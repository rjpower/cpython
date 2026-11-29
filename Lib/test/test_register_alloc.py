"""Tests of the bounded loop and the allocation constructs of the register
instruction definitions (pyjit/design/jit.md §3.3, §3.4): `cf.Each` as a
structured statement, its bound, reentry and balance rules (rop_verify)
and its C loop (rop_cgen)."""

import unittest

from test import test_tools

test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import rop_check
    import rop_generator
    import rop_model
    import rop_print
    import rop_syntax
    import rop_verify

LAYOUTS = rop_syntax.parse_file(rop_check.ROP_DIR / "lib" / "layouts.rop")

LOOP = """\
family py.L(dst: Dst, x: Src, fb: Fb<Binary>)
  exits(next) generic(Each);

point py.L.Done(current, next_head, clear) keep(x) spent() defs();

extern helper @touch(%i: Size)
  -> Unit
  effects(writes)
  c TOUCH as unit
  evidence(
    review: "r",
    contract: "c");

arm py.L.Each shared
  effects(reads(Type.version), writes)
  feedback()
  exits(next)
{
^entry:
  %t = obj.TypeObject tuple : Obj<Type>
  %n = obj.LoadField %t, Type.version : U32
  cf.Each %k = 0 to 3 {
    // a nested loop with a body of its own
    cf.Each %m = %k to 3 {
      %j = arith.Add %k, %m : Size
      call.Leaf @touch(%j) : Unit
    }
  }
  frame.Publish {} retire [] at py.L.Done
  cf.Exit next
}
"""


def checked(src: str) -> rop_check.Program:
    program = rop_check.check([rop_syntax.parse(src, "l.rop"), LAYOUTS])
    assert not program.diagnostics, [str(d) for d in program.diagnostics]
    return program


def diagnostics(src: str) -> list[tuple[int, int, str]]:
    return [(d.span.line, d.span.column, d.message)
            for d in rop_verify.verify(checked(src))]


def lowered(program: rop_check.Program, arm: str) -> str:
    p = rop_generator.lower_all(program, rop_generator.number_arms(program))
    low = p.lowered[arm]
    return "\n".join(low.body + [line for c in low.cold for line in c.body])


class EachTests(unittest.TestCase):
    def test_round_trip(self):
        parsed = rop_syntax.parse(LOOP, "l.rop")
        self.assertEqual(rop_print.print_file(parsed), LOOP)
        arm = next(d for d in parsed.decls if isinstance(d, rop_model.Arm))
        loop = arm.graph.blocks[0].stmts[2]
        self.assertIsInstance(loop, rop_model.Each)
        self.assertEqual(loop.index, "k")
        self.assertIsInstance(loop.body[0], rop_model.Each)

    def test_verified(self):
        self.assertEqual(diagnostics(LOOP), [])

    def test_c_loop(self):
        c = lowered(checked(LOOP), "L.Each")
        self.assertIn("for (k = 0; k < (Py_ssize_t)(3); k++) {", c)
        self.assertIn("for (m = k; m < (Py_ssize_t)(3); m++) {", c)
        self.assertIn("j = ((size_t)(k) + (size_t)(m));", c)
        self.assertIn("TOUCH(j);", c)

    def test_body_names_stay_in_the_loop(self):
        src = LOOP.replace("  frame.Publish {} retire []",
                           "  call.Leaf @touch(%j) : Unit\n  frame.Publish {} retire []")
        program = rop_check.check([rop_syntax.parse(src, "l.rop"), LAYOUTS])
        self.assertEqual([d.message for d in program.diagnostics],
                         ["j is used in block entry, outside the cf.Each that defines it"])

    def test_mutable_bound(self):
        # Type.version is atomic: it may change while the loop runs
        src = LOOP.replace("cf.Each %k = 0 to 3 {", "cf.Each %k = 0 to %n {")
        self.assertEqual(diagnostics(src), [
            (22, 3, "each: cf.Each %k = 0 to n: the bound is Type.version, a atomic "
                    "field; it is read from an init field, a feedback field or an "
                    "immediate"),
        ])

    def test_no_exit_in_a_body(self):
        src = LOOP.replace("      call.Leaf @touch(%j) : Unit",
                           "      call.Leaf @touch(%j) : Unit\n      cf.Exit next")
        with self.assertRaises(rop_model.RopError) as cm:
            rop_syntax.parse(src, "l.rop")
        self.assertEqual(cm.exception.diagnostic.message,
                         "a cf.Each body holds lets and loops only: it has no exits")


if __name__ == "__main__":
    unittest.main()
