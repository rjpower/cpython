"""Tests of layouts, field operations and facts as field predicates
(Python/register_ops/lib/layouts.rop; Tools/cases_generator/rop_layouts.py)."""

import shlex
import subprocess
import sysconfig
import unittest
from pathlib import Path

from test import support, test_tools
from test.support import os_helper

test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import rop_cgen
    import rop_check
    import rop_generator
    import rop_layouts
    import rop_print
    import rop_syntax
    import rop_verify

LAYOUTS_ROP = rop_check.ROP_DIR / "lib" / "layouts.rop"
LAYOUTS = rop_syntax.parse_file(LAYOUTS_ROP)
ROOT = Path(test_tools.basepath)


def check(text: str) -> "rop_check.Program":
    return rop_check.check([rop_syntax.parse(text, "t.rop"), LAYOUTS])


def messages(text: str) -> list[str]:
    return [d.message for d in check(text).diagnostics]


# An arm that reads a list's size through the List layout and writes it
# back.  obj.IsList proves exact<list>, which obj.As requires.
FAMILY = """\
family py.F(dst: Dst, x: Src)
  exits(next, miss) generic(Any);

point py.F.Done(current, next_head, clear) keep() spent(x) defs(dst);

extern primitive obj.IsList(%v: B)
  -> Bool
  effects(reads)
  test(exact<list>(v))
  c PyList_CheckExact as bool
  evidence(
    review: "r",
    contract: "c");

arm py.F.Any shared
  effects(writes, releases on (dst))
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

SIZE_ARM = FAMILY + """
arm py.F.Size shared
  effects(reads, writes, releases on (dst))
  feedback()
  exits(next, miss)
{
^entry:
  %v = frame.Use x : B
  %is_list = obj.IsList %v : Bool
  cf.Check %is_list
  %l = obj.As %v, List : Obj<List>
  %n = obj.LoadField %l, List.size : Size
  %u = obj.StoreField %l, List.size, %n : Unit
  %z = own.Dup %v : O
  frame.Publish {dst = %z} retire [spent x, old dst] at py.F.Done
  cf.Exit next
}
"""


class LayoutSyntaxTests(unittest.TestCase):
    def test_layouts_round_trip(self):
        text = LAYOUTS_ROP.read_text()
        self.assertEqual(rop_print.print_file(LAYOUTS), text)
        self.assertEqual(rop_syntax.parse(text, str(LAYOUTS_ROP)), LAYOUTS)

    def test_the_declared_layouts_check(self):
        program = rop_check.check([LAYOUTS])
        self.assertEqual(program.diagnostics, ())
        lays = program.layouts
        self.assertEqual(lays.field("Object", "type").member, "ob_type")
        self.assertTrue(lays.proves(rop_check.LayoutType("Tuple"), "Object"))
        self.assertFalse(lays.proves(rop_check.LayoutType("List"), "Tuple"))


class LayoutRefusalTests(unittest.TestCase):
    def refused(self, layout: str, expected: str):
        self.assertTrue(any(expected in m for m in messages(layout)), messages(layout))

    def test_owns_lists_exactly_the_owned_fields(self):
        self.refused("layout L : Object c PyCellObject dealloc owns() {\n"
                     "  ref: V mutable c ob_ref;\n}\n", "owns")
        self.refused("layout L : Object c PyCellObject dealloc leaf {\n"
                     "  ref: V mutable c ob_ref;\n}\n", "dealloc leaf: L owns ref")
        self.refused("layout L : Object c PyCellObject dealloc owns(ref, n) {\n"
                     "  ref: V mutable c ob_ref;\n  n: U32 mutable c n;\n}\n",
                     "dealloc owns(n): L.n is not owned")
        self.assertEqual(messages("layout L : Object c PyCellObject dealloc owns(ref) {\n"
                                  "  ref: V mutable c ob_ref;\n}\n"), [])

    def test_a_field_is_declared_once_along_the_parents(self):
        self.refused("layout L : Object c PyObject {\n  type: U32 mutable c ob_type;\n}\n",
                     "field L.type: Object declares")

    def test_an_exact_type_proves_one_layout(self):
        self.refused("layout L : Object c PyListObject exact(list) {\n}\n", "exact(list)")


def compile_c(source: str) -> subprocess.CompletedProcess:
    cc = sysconfig.get_config_var("CC")
    if not cc:
        raise unittest.SkipTest("no C compiler recorded in sysconfig")
    with os_helper.temp_dir() as tmp:
        path = Path(tmp) / "checks.c"
        path.write_text(source)
        return subprocess.run([*shlex.split(cc), "-std=c11", "-fsyntax-only", str(path)],
                              capture_output=True, text=True)


# The fixture's C struct: the static checks of a layout over it compile only
# when each field names a member of the declared size and type
STRUCT = """\
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
typedef struct { uint32_t a; union { uint32_t b; uint32_t c; }; uint16_t d; } S;
"""


@support.requires_subprocess()
class LayoutBindingTests(unittest.TestCase):
    def checks(self, fields: str) -> subprocess.CompletedProcess:
        program = rop_check.check([rop_syntax.parse(f"layout P c S {{\n{fields}}}\n", "t.rop")])
        self.assertEqual(program.diagnostics, ())
        return compile_c(STRUCT + "\n".join(rop_layouts.layout_checks(program.layouts)) + "\n")

    def test_the_right_members_compile(self):
        done = self.checks("  a: U32 mutable c a;\n  b: U32 mutable c b alias(c);\n"
                           "  d: U16 mutable c d;\n")
        self.assertEqual(done.returncode, 0, done.stderr)

    def test_a_missing_member_does_not_compile(self):
        self.assertNotEqual(self.checks("  a: U32 mutable c e;\n").returncode, 0)

    def test_a_member_of_another_size_does_not_compile(self):
        done = self.checks("  d: U32 mutable c d;\n")
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("P.d: S.d is not the size of uint32_t", done.stderr)

    def test_a_member_of_another_type_does_not_compile(self):
        done = self.checks("  a: I32 mutable c a;\n")
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("P.a: S.a is not int32_t", done.stderr)

    def test_an_alias_at_another_offset_does_not_compile(self):
        done = self.checks("  a: U32 mutable c a alias(b);\n")
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("does not share its storage with b", done.stderr)


class FieldOperationTests(unittest.TestCase):
    def test_the_size_arm_checks_and_verifies(self):
        program = check(SIZE_ARM)
        self.assertEqual(program.diagnostics, ())
        self.assertEqual(rop_verify.verify(program), ())

    def test_a_field_of_an_unproven_layout_is_refused(self):
        bad = SIZE_ARM.replace("obj.LoadField %l, List.size", "obj.LoadField %v, List.size")
        self.assertTrue(any("B, which does not prove layout List" in m
                            for m in messages(bad)), messages(bad))
        bad = SIZE_ARM.replace("obj.LoadField %l, List.size", "obj.LoadField %l, Tuple.size")
        self.assertTrue(any("Obj<List>, which does not prove layout Tuple" in m
                            for m in messages(bad)), messages(bad))

    def test_an_init_field_is_not_stored(self):
        bad = SIZE_ARM.replace("%l = obj.As %v, List : Obj<List>",
                               "%l = obj.As %v, Tuple : Obj<Tuple>").replace(
                                   "List.size", "Tuple.size").replace(
                                       "obj.IsList", "obj.IsTuple").replace(
                                           "exact<list>", "exact<tuple>")
        self.assertTrue(any("Tuple.size: an init field" in m for m in messages(bad)),
                        messages(bad))

    def test_as_without_the_exact_fact_is_refused(self):
        unguarded = SIZE_ARM.replace("  %is_list = obj.IsList %v : Bool\n  cf.Check %is_list\n",
                                     "").replace("exits(next, miss)\n{", "exits(next)\n{")
        program = check(unguarded)
        self.assertEqual(program.diagnostics, ())
        failures = rop_verify.verify(program)
        self.assertTrue(any("requires exact<list>(v)" in str(f) for f in failures), failures)

    def test_the_c_of_a_load_and_a_store(self):
        program = check(SIZE_ARM)
        p = rop_generator.lower_all(program, rop_generator.number_arms(program))
        text = "\n".join(p.lowered["F.Size"].body)
        self.assertIn("l = ((PyListObject *)(PyValue_AsKnownObjectBorrow(v)));\n"
                      "n = ((PyListObject *)(l))->ob_base.ob_size;\n"
                      "((PyListObject *)(l))->ob_base.ob_size = n;\n", text)


class FeedbackEntryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        program = rop_check.load(sorted((ROOT / "Python" / "register_ops").rglob("*.rop")))
        assert not program.diagnostics
        cls.program = program

    def signature(self, row: str) -> list[str]:
        return rop_cgen.row_signature(self.program.externs[row], self.program.layouts)[1]

    def test_a_feedback_write_row_gets_a_mutable_entry(self):
        self.assertIn("_PyFbCall *", self.signature("record_call_target"))

    def test_a_feedback_read_row_gets_a_const_entry(self):
        rows = [name for name, x in self.program.externs.items()
                if x.c is not None and x.c.inline and x.contract.feedback
                and not rop_cgen.writes_feedback(x)
                and any("_PyFb" in t for t in self.signature(name))]
        self.assertTrue(rows)
        for name in rows:
            with self.subTest(row=name):
                self.assertTrue(any(t.startswith("const _PyFb") for t in self.signature(name)))


if __name__ == "__main__":
    unittest.main()
