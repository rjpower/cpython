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
    import rop_catalog
    import rop_cgen
    import rop_check
    import rop_generator
    import rop_layouts
    import rop_facts
    import rop_print
    import rop_syntax
    import rop_verify

LAYOUTS_ROP = rop_check.ROP_DIR / "lib" / "layouts.rop"
LAYOUTS = rop_syntax.parse_file(LAYOUTS_ROP)
# The fact declarations, and the rows they use
FACTS = [rop_syntax.parse_file(p) for p in rop_check.FACT_FILES]
ROOT = Path(test_tools.basepath)


def check(text: str) -> "rop_check.Program":
    return rop_check.check([rop_syntax.parse(text, "t.rop"), LAYOUTS, *FACTS])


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
  test(obj.IsExact(v, list))
  c PyList_CheckExact as bool
  evidence(
    review: "r",
    contract: "c");

arm py.F.Any shared
  effects(writes(*), releases on (dst))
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
  effects(reads, writes(*), releases on (dst))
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
        program = rop_check.check([LAYOUTS, *FACTS])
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
        self.assertTrue(any("requires obj.IsExact(v, list)" in str(f) for f in failures), failures)

    def test_the_c_of_a_load_and_a_store(self):
        program = check(SIZE_ARM)
        p = rop_generator.lower_all(rop_verify.verified(program), rop_generator.number_arms(program))
        text = "\n".join(p.lowered["F.Size"].body)
        self.assertIn("l = ((PyListObject *)(PyValue_AsKnownObjectBorrow(v)));\n"
                      "n = FT_ATOMIC_LOAD_SSIZE_RELAXED(((PyListObject *)(l))->ob_base.ob_size);\n"
                      "FT_ATOMIC_STORE_SSIZE_RELAXED(((PyListObject *)(l))->ob_base.ob_size, n);\n",
                      text)

    def test_a_pointer_against_0_is_the_null_test(self):
        program = check(UNHOOKED)
        self.assertEqual(program.diagnostics, ())
        self.assertEqual(rop_verify.verify(program), ())
        text = "\n".join(rop_cgen.macro_functions(program))
        self.assertIn("unhooked = (hook == 0);", text)

    def test_a_shared_field_is_read_atomically_in_every_build(self):
        src = UNHOOKED.replace("frame.Unhooked", "frame.Breaker").replace(
            "Thread.interp, Interp.eval_frame", "Thread.eval_breaker").replace(
            "_PyTest_Unhooked", "_PyTest_Breaker")
        src = src[:src.index("^entry:")] + (
            "^entry:\n"
            "  %b = obj.LoadField %t, Thread.eval_breaker : U64\n"
            "  %set = arith.Ne %b, 0 : Bool\n"
            "  cf.Exit %set\n}\n")
        text = "\n".join(rop_cgen.macro_functions(check(src)))
        self.assertIn("b = _Py_atomic_load_uint64_relaxed(&((PyThreadState *)(t))->eval_breaker);",
                      text)

    def test_a_pointer_is_not_ordered_against_0(self):
        self.assertEqual(messages(UNHOOKED.replace("arith.Eq", "arith.Lt")),
                         ["arith.Lt compares scalars"])


# A pointer member tested for NULL
UNHOOKED = """\
macro frame.Unhooked(%t: Thread)
  -> Bool
  effects(reads(Thread.interp, Interp.eval_frame))
  feedback()
  c _PyTest_Unhooked
{
^entry:
  %interp = obj.LoadField %t, Thread.interp : Obj<Interp>
  %hook = obj.LoadField %interp, Interp.eval_frame : Obj<Raw>
  %unhooked = arith.Eq %hook, 0 : Bool
  cf.Exit %unhooked
}
"""


# A cell's contents swapped for an owner: the old contents may be NULL
# val.OwnerPresent is lib/val.rop's
CELL_SWAP = """\
macro obj.Swap(c: Cell, %v: O)
  cases(hit(%old: O), absent())
  effects(reads(Cell.ref), writes(Cell.ref))
  feedback()
{
^entry:
  %h = frame.Use c : B
  %cell = obj.As %h, Cell : Obj<Cell>
  %old = obj.StoreField %cell, Cell.ref, %v : Maybe<O>
  %owner_present = val.OwnerPresent %old : Bool
  cf.Branch %owner_present -> ^Replaced, ^Filled
^Replaced:
  %previous = val.Unwrap %old : O
  cf.Exit hit(%previous)
^Filled:
  cf.Exit absent
}
"""


class OptionalWordTests(unittest.TestCase):
    def test_a_maybe_word_swaps_and_its_absence_owes_nothing(self):
        self.assertEqual(verified(CELL_SWAP), [])

    def test_0_empties_a_maybe_word(self):
        take = CELL_SWAP.replace("macro obj.Swap(c: Cell, %v: O)", "macro obj.Take(c: Cell)").replace(
            "Cell.ref, %v : Maybe<O>", "Cell.ref, 0 : Maybe<O>")
        self.assertEqual(verified(take), [])

    def test_0_is_not_stored_in_a_plain_owner_word(self):
        # Method.func is an owner word that is never NULL
        bad = CELL_SWAP.replace("Cell.ref, %v", "Method.func, 0").replace(
            "Obj<Cell>", "Obj<Method>").replace("%h, Cell", "%h, Method")
        self.assertTrue(any("number 0" in m or "Method.func" in m for m in messages(bad)),
                        messages(bad))


# A read of an inline value under the facts that admit the views: the type
# version (requires), a values recipe and valid values (obj.ValidInlineValues)
VALUE_READ = """\
macro obj.TestRead(%o: Obj, %r: Recipe<Attr>)
  -> Bool
  effects(reads)
  feedback()
  requires(obj.TypeIs(o, r))
  c _PyTest_Read
{
^entry:
  %valid_inline_values = obj.ValidInlineValues %o, %r : Bool
  cf.Branch %valid_inline_values -> ^Read, ^No
^Read:
  %item = obj.ValueSlot %o, %r : Maybe<B>
  %present = val.Present %item : Bool
  cf.Exit %present
^No:
  cf.Exit false
}
"""

# A filled slot under a shape read, and the dictionary pointer of a recipe
SHAPE_READ = """\
macro obj.TestShape(%o: Obj, %r: Recipe<Attr>)
  -> Bool
  effects(reads)
  feedback()
  requires(obj.TypeIs(o, r))
  c _PyTest_Shape
{
^entry:
  %shape_current = obj.ShapeCurrent %o, %r : Bool
  cf.Branch %shape_current -> ^Kind, ^No
^Kind:
  %is_shape_read = fb.IsShapeRead %r : Bool
  cf.Branch %is_shape_read -> ^Read, ^No
^Read:
  %filled_slot = obj.FilledSlot %o, %r : B
  %d = obj.DictPointer %o, %r : Obj<Object>
  %absent = arith.Eq %d, 0 : Bool
  cf.Exit %absent
^No:
  cf.Exit false
}
"""


def view_c(text: str) -> str:
    program = rop_check.check([rop_syntax.parse(text, "t.rop"), LAYOUTS, *FACTS])
    assert not program.diagnostics, [str(d) for d in program.diagnostics]
    return "\n".join(rop_cgen.macro_functions(program))


class ViewTests(unittest.TestCase):
    """obj.InlineValues and the recipe slot views: the facts that admit
    them and their C"""

    def test_admitted_reads_verify(self):
        self.assertEqual(verified(VALUE_READ), [])
        self.assertEqual(verified(SHAPE_READ), [])

    def test_the_view_needs_a_values_recipe(self):
        src = VALUE_READ.replace(
            "  %valid_inline_values = obj.ValidInlineValues %o, %r : Bool\n"
            "  cf.Branch %valid_inline_values -> ^Read, ^No",
            "  %iv = obj.InlineValues %o : Obj<InlineValues>\n"
            "  %valid = obj.LoadField %iv, InlineValues.valid : U8\n"
            "  %nonzero = arith.Ne %valid, 0 : Bool\n"
            "  cf.Branch %nonzero -> ^Read, ^No")
        found = verified(src)
        self.assertTrue(any("fb.ValuesRecipe(r) of one recipe r" in m for m in found), found)

    def test_an_inline_value_needs_valid_values(self):
        src = VALUE_READ.replace("cf.Branch %valid_inline_values -> ^Read, ^No",
                                 "cf.Branch %valid_inline_values -> ^No, ^Read")
        found = verified(src)
        self.assertIn("facts: obj.ValueSlot o, r requires obj.HasValues(o), which no dominating "
                      "fact proves", found)

    def test_a_slot_needs_the_type_version(self):
        src = VALUE_READ.replace("  requires(obj.TypeIs(o, r))\n", "").replace(
            "obj.ValidInlineValues %o, %r", "fb.IsShapeRead %r")
        src = src.replace("%item = obj.ValueSlot", "%item = obj.MemberSlot")
        found = verified(src)
        self.assertIn("facts: obj.MemberSlot o, r requires obj.TypeIs(o, r), which no dominating "
                      "fact proves", found)

    def test_a_filled_slot_needs_a_shape_read(self):
        src = SHAPE_READ.replace("cf.Branch %is_shape_read -> ^Read, ^No",
                                 "cf.Branch %is_shape_read -> ^No, ^Read")
        found = verified(src)
        self.assertIn("facts: obj.FilledSlot o, r requires fb.ShapeRead(r), which no dominating "
                      "fact proves", found)

    def test_a_filled_slot_needs_the_shape(self):
        src = SHAPE_READ.replace("cf.Branch %shape_current -> ^Kind, ^No",
                                 "cf.Branch %shape_current -> ^No, ^Kind")
        found = verified(src)
        self.assertIn("facts: obj.FilledSlot o, r requires obj.ShapeIs(o, r), which no dominating "
                      "fact proves", found)

    def test_c(self):
        text = view_c(VALUE_READ)
        self.assertIn("(r).values_layout", text)
        self.assertIn("_PyObject_InlineValues((PyObject *)(o))", text)
        self.assertIn("FT_ATOMIC_LOAD_UINT8_RELAXED(", text)
        self.assertIn("PyValue_Borrow(*_PyObject_ValueSlot((PyObject *)(o), (r).offset))", text)
        text = view_c(SHAPE_READ)
        self.assertIn("->shape", text)
        self.assertIn("FT_ATOMIC_LOAD_PTR_ACQUIRE(*(PyObject **)((char *)(o) + "
                      "MANAGED_DICT_OFFSET + (r).offset))", text)


# Stores into an inline value: the exchange of a filled slot and the fill
# of a vacant one, each under the test of its slot
SLOT_STORE = """\
macro obj.TestSlotFilled(%o: Obj, %r: Recipe<Attr>)
  -> Bool
  effects(reads(Object.type, Type.basicsize, InlineValues.valid, Slot.*))
  feedback()
  requires(obj.TypeIs(o, r))
  test(obj.SlotFilled(o, r))
{
^entry:
  %valid_inline_values = obj.ValidInlineValues %o, %r : Bool
  cf.Branch %valid_inline_values -> ^Read, ^No
^Read:
  %item = obj.ValueSlot %o, %r : Maybe<B>
  %present = val.Present %item : Bool
  cf.Exit %present
^No:
  cf.Exit false
}

macro obj.TestSlotVacant(%o: Obj, %r: Recipe<Attr>)
  -> Bool
  effects(reads(Object.type, Type.basicsize, InlineValues.valid, Slot.*))
  feedback()
  requires(obj.TypeIs(o, r))
  test(obj.SlotVacant(o, r))
{
^entry:
  %valid_inline_values = obj.ValidInlineValues %o, %r : Bool
  cf.Branch %valid_inline_values -> ^Read, ^No
^Read:
  %item = obj.ValueSlot %o, %r : Maybe<B>
  %present = val.Present %item : Bool
  cf.Branch %present -> ^No, ^Yes
^Yes:
  cf.Exit true
^No:
  cf.Exit false
}

macro obj.TestExchange(%o: Obj, %r: Recipe<Attr>, %x: O)
  -> O
  effects(reads, writes(*))
  feedback()
  requires(obj.TypeIs(o, r))
  c _PyTest_Exchange
{
^entry:
  %test_slot_filled = obj.TestSlotFilled %o, %r : Bool
  cf.Branch %test_slot_filled -> ^Store, ^No
^Store:
  %old = obj.StoreFilledSlot %o, %r, %x : O
  cf.Exit %old
^No:
  cf.Exit %x
}

macro obj.TestFill(%o: Obj, %r: Recipe<Attr>, %x: B)
  -> Bool
  effects(reads, writes(*))
  feedback()
  requires(obj.TypeIs(o, r))
  c _PyTest_Fill
{
^entry:
  %test_slot_vacant = obj.TestSlotVacant %o, %r : Bool
  cf.Branch %test_slot_vacant -> ^Store, ^No
^Store:
  %y = own.Dup %x : O
  obj.FillSlot %o, %r, %y : Unit
  cf.Exit true
^No:
  cf.Exit false
}
"""


class SlotStoreTests(unittest.TestCase):
    """obj.StoreFilledSlot and obj.FillSlot: the slot facts that admit them,
    the owners they move and their C"""

    def test_verified(self):
        self.assertEqual(verified(SLOT_STORE), [])

    def test_an_exchange_needs_a_filled_slot(self):
        src = SLOT_STORE.replace("cf.Branch %test_slot_filled -> ^Store, ^No",
                                 "cf.Branch %test_slot_filled -> ^No, ^Store")
        self.assertIn("facts: obj.StoreFilledSlot o, r, x requires obj.SlotFilled(o, r), which "
                      "no dominating fact proves", verified(src))

    def test_a_fill_needs_a_vacant_slot(self):
        src = SLOT_STORE.replace("%test_slot_vacant = obj.TestSlotVacant",
                                 "%test_slot_vacant = obj.TestSlotFilled")
        self.assertIn("facts: obj.FillSlot o, r, y requires obj.SlotVacant(o, r), which no "
                      "dominating fact proves", verified(src))

    def test_the_old_owner_is_owed(self):
        src = SLOT_STORE.replace("  %old = obj.StoreFilledSlot %o, %r, %x : O\n"
                                 "  cf.Exit %old",
                                 "  %old = obj.StoreFilledSlot %o, %r, %x : O\n"
                                 "  %y = val.None : O\n"
                                 "  cf.Exit %y")
        found = verified(src)
        self.assertTrue(any("the old owner of the slot at r" in m for m in found), found)

    def test_a_fact_definition_does_not_store(self):
        src = """\
fact obj.SlotVacant(%o: Obj, %r: Recipe<Attr>) {
^entry:
  %x = val.None : O
  obj.FillSlot %o, %r, %x : Unit
  cf.Exit true
}
"""
        program = rop_check.check([rop_syntax.parse(src, "t.rop"), LAYOUTS, *FACTS])
        self.assertTrue(any("obj.FillSlot in a fact definition" in d.message
                            for d in program.diagnostics),
                        [d.message for d in program.diagnostics])

    def test_c(self):
        # A C function has no Unit statement, so the fill is checked in the
        # arm that uses it
        text = view_c(SLOT_STORE[:SLOT_STORE.index("macro obj.TestFill")])
        self.assertIn("_PyValueSlot_ExchangeFilled(_PyObject_ValueSlot((PyObject *)(o), "
                      "(r).offset), x)", text)
        arms = (ROOT / "Python" / "generated_rop_cases.c.h").read_text()
        self.assertIn("_PyValueSlot_Fill(_PyObject_ValueSlot((PyObject *)(o), (r).offset), x);",
                      arms)


# An entry of a dictionary's keys under the recipe's keys version
ENTRY_READ = """\
macro obj.TestEntry(%d: Obj<Dict>, %v: U32, %i: U32)
  -> Bool
  effects(reads)
  feedback()
  c _PyTest_Entry
{
^entry:
  %k = obj.LoadField %d, Dict.keys : Obj<DictKeys>
  %keys_current = obj.KeysCurrent %k, %v : Bool
  cf.Branch %keys_current -> ^Current, ^No
^Current:
  %has_entry = obj.HasEntry %k, %i : Bool
  cf.Branch %has_entry -> ^Read, ^No
^Read:
  %e = obj.UnicodeEntry %k, %i : Obj<UnicodeEntry>
  %item = obj.LoadField %e, UnicodeEntry.value : Maybe<B>
  %present = val.Present %item : Bool
  cf.Exit %present
^No:
  cf.Exit false
}
"""

# The managed dictionary of a hint recipe, and its entry's key against a name
MANAGED_READ = """\
macro obj.TestManaged(%o: Obj, %n: Name, %r: Recipe<Attr>)
  -> Bool
  effects(reads)
  feedback()
  requires(obj.TypeIs(o, r))
  c _PyTest_Managed
{
^entry:
  %is_managed_dict_recipe = fb.IsManagedDictRecipe %r : Bool
  cf.Branch %is_managed_dict_recipe -> ^Managed, ^No
^Managed:
  %d = obj.ManagedDict %o : Obj<Dict>
  %has_dict = arith.Ne %d, 0 : Bool
  cf.Branch %has_dict -> ^Dict, ^No
^Dict:
  %k = obj.LoadField %d, Dict.keys : Obj<DictKeys>
  %is_combined_keys = obj.IsCombinedKeys %k : Bool
  cf.Branch %is_combined_keys -> ^Unicode, ^No
^Unicode:
  %i = fb.Load %r, offset : U32
  %has_entry = obj.HasEntry %k, %i : Bool
  cf.Branch %has_entry -> ^In, ^No
^In:
  %e = obj.UnicodeEntry %k, %i : Obj<UnicodeEntry>
  %key = obj.LoadField %e, UnicodeEntry.key : Obj<Object>
  %named = arith.Eq %key, %n : Bool
  cf.Exit %named
^No:
  cf.Exit false
}
"""


class DictViewTests(unittest.TestCase):
    """obj.UnicodeEntry and obj.ManagedDict: the facts that admit them and
    their C"""

    def test_admitted_reads_verify(self):
        self.assertEqual(verified(ENTRY_READ), [])
        self.assertEqual(verified(MANAGED_READ), [])
        # The kind test admits the entry as the keys version does
        src = ENTRY_READ.replace("%keys_current = obj.KeysCurrent %k, %v",
                                 "%is_unicode_keys = obj.IsUnicodeKeys %k")
        src = src.replace("cf.Branch %keys_current", "cf.Branch %is_unicode_keys")
        self.assertEqual(verified(src), [])

    def test_an_entry_needs_to_be_in_use(self):
        src = ENTRY_READ.replace("cf.Branch %has_entry -> ^Read, ^No",
                                 "cf.Branch %has_entry -> ^No, ^Read")
        self.assertIn("facts: obj.UnicodeEntry k, i requires obj.EntryIn(k, i), which no "
                      "dominating fact proves", verified(src))

    def test_an_entry_needs_unicode_keys(self):
        src = ENTRY_READ.replace("cf.Branch %keys_current -> ^Current, ^No",
                                 "cf.Branch %keys_current -> ^No, ^Current")
        self.assertIn("facts: obj.UnicodeEntry k, i requires obj.UnicodeKeys(k), which no "
                      "dominating fact proves", verified(src))

    def test_the_managed_dict_needs_a_managed_dict_recipe(self):
        src = MANAGED_READ.replace(
            "cf.Branch %is_managed_dict_recipe -> ^Managed, ^No",
            "cf.Branch %is_managed_dict_recipe -> ^No, ^Managed")
        found = verified(src)
        self.assertTrue(any("obj.ManagedDict o requires obj.TypeIs(o, r) and "
                            "fb.ManagedDictRecipe(r) or fb.ValuesRecipe(r) of one recipe r" in m
                            for m in found), found)

    def test_a_values_recipe_admits_the_managed_dict(self):
        # A type with inline values has a managed dictionary
        src = MANAGED_READ.replace("%is_managed_dict_recipe = fb.IsManagedDictRecipe %r",
                                   "%is_values_recipe = fb.IsValuesRecipe %r")
        src = src.replace("cf.Branch %is_managed_dict_recipe", "cf.Branch %is_values_recipe")
        self.assertEqual(verified(src), [])

    def test_the_managed_dict_needs_the_type_version(self):
        src = MANAGED_READ.replace("  requires(obj.TypeIs(o, r))\n", "")
        found = verified(src)
        self.assertTrue(any("obj.ManagedDict o requires obj.TypeIs(o, r)" in m
                            for m in found), found)

    def test_a_name_compares_only_with_a_pointer(self):
        src = MANAGED_READ.replace("%named = arith.Eq %key, %n", "%named = arith.Eq %i, %n")
        self.assertIn("arith.Eq: U32 and Name are not two scalars of one type or two pointers",
                      [d.message for d in rop_check.check(
                          [rop_syntax.parse(src, "t.rop"), LAYOUTS, *FACTS]).diagnostics])

    def test_c(self):
        text = view_c(ENTRY_READ)
        self.assertIn("FT_ATOMIC_LOAD_PTR_ACQUIRE(((PyDictObject *)(d))->ma_keys)", text)
        self.assertIn("FT_ATOMIC_LOAD_UINT32_RELAXED(", text)
        self.assertIn("->dk_version", text)
        self.assertIn("FT_ATOMIC_LOAD_SSIZE_RELAXED(((PyDictKeysObject *)(k))->dk_nentries)",
                      text)
        self.assertIn("(DK_UNICODE_ENTRIES((PyDictKeysObject *)(k)) + (i))", text)
        self.assertIn("->me_value", text)
        text = view_c(MANAGED_READ)
        self.assertIn("(r).managed_dict", text)
        self.assertIn("_PyObject_GetManagedDict((PyObject *)(o))", text)
        self.assertIn("((uint8_t)(DICT_KEYS_UNICODE))", text)
        self.assertIn("FT_ATOMIC_LOAD_PTR_RELAXED(((PyDictUnicodeEntry *)(e))->me_key)", text)
        self.assertIn("(key == n)", text)


# A class's own version: obj.IsType proves the Type layout for a metaclass
# instance as well as for an exact type
TYPE_READ = """\
macro obj.TestClass(%o: Obj, %want: U32)
  -> Bool
  effects(reads)
  feedback()
  c _PyTest_Class
{
^entry:
  %is_type = obj.IsType %o : Bool
  cf.Branch %is_type -> ^Type, ^No
^Type:
  %t = obj.As %o, Type : Obj<Type>
  %version = obj.LoadField %t, Type.version : U32
  %same = arith.Eq %version, %want : Bool
  cf.Exit %same
^No:
  cf.Exit false
}
"""


class TypeViewTests(unittest.TestCase):
    """Layout Type's view fact obj.IsType beside its exact type"""

    def test_verified(self):
        self.assertEqual(verified(TYPE_READ), [])

    def test_as_needs_the_exact_type_or_the_view(self):
        src = TYPE_READ.replace("cf.Branch %is_type -> ^Type, ^No",
                                "cf.Branch %is_type -> ^No, ^Type")
        self.assertIn("facts: obj.As o, Type requires obj.IsExact(o, type) or obj.IsType(o), "
                      "which no dominating fact proves", verified(src))

    def test_c(self):
        text = view_c(TYPE_READ)
        self.assertIn("((uint64_t)(Py_TPFLAGS_TYPE_SUBCLASS))", text)
        self.assertIn("FT_ATOMIC_LOAD_UINT32_RELAXED(", text)
        self.assertIn("->tp_version_tag", text)


# The recipe's guarded word as a borrow, duplicated before anything can
# reenter; @run stands for a row that runs Python
GUARDED = """\
leaf @run()
  -> Unit
  effects(runs_python)
  c RUN as unit
  evidence(
    review: "r",
    contract: "c");

macro obj.TestCached(%r: Recipe<Attr>)
  -> O
  effects(runs_python)
  feedback()
  c _PyTest_Cached
{
^entry:
  %cached = fb.Load %r, class_value : B
  %value = own.Dup %cached : O
  call.Leaf @run() : Unit
  cf.Exit %value
}
"""


class GuardedWordTests(unittest.TestCase):
    """The G kind: a recipe's guarded word loads as a borrow that dies at
    reentry"""

    def test_a_guarded_word_loads_as_a_borrow(self):
        self.assertEqual(verified(GUARDED), [])

    def test_the_borrow_dies_at_reentry(self):
        src = GUARDED.replace(
            "  %value = own.Dup %cached : O\n  call.Leaf @run() : Unit\n",
            "  call.Leaf @run() : Unit\n  %value = own.Dup %cached : O\n")
        found = verified(src)
        self.assertTrue(any("cached" in m and "@run" in m for m in found), found)

    def test_c(self):
        src = GUARDED.replace("  call.Leaf @run() : Unit\n", "").replace(
            "effects(runs_python)\n  feedback()", "effects()\n  feedback()")
        self.assertIn("cached = _PyValueGuarded_Load((r).class_value);", view_c(src))

    def test_the_member_is_a_guarded_word(self):
        checks = "\n".join(rop_layouts.layout_checks(rop_check.check([LAYOUTS]).layouts))
        self.assertIn("_Generic(((_PyAttrRecipe *)0)->class_value, _PyValueGuarded: 1", checks)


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



# A list item read after an in-bounds test, with a leaf between them that
# writes the fields it declares
ITEM = """\
family py.F(dst: Dst, x: Src, y: Src)
  exits(next, miss);

point py.F.Done(current, next_head, clear) keep() spent(y, x) defs(dst);

extern primitive val.IsInt(%v: B)
  -> Bool
  effects()
  test(val.IsInlineInt(v))
  c PyValue_IsInlineInt as bool
  evidence(
    review: "r",
    contract: "c");

macro obj.ListInBounds(%v: B, %k: B)
  -> Bool
  effects(reads(List.size))
  feedback()
  requires(obj.IsExact(v, list), val.IsInlineInt(k))
  test(obj.InBounds(k, v))
{
^entry:
  %l = obj.As %v, List : Obj<List>
  %size = obj.LoadField %l, List.size : Size
  %index = val.IntIndex %k : Size
  %folded = arith.FoldFromEnd %index, %size : Size
  %negative = arith.Lt %folded, 0 : Bool
  cf.Branch %negative -> ^Out, ^Front
^Front:
  %in = arith.Lt %folded, %size : Bool
  cf.Exit %in
^Out:
  cf.Exit false
}

leaf @poke()
  -> Unit
  effects(writes(Function.version))
  c _poke as unit
  evidence(
    review: "r",
    contract: "c");

extern primitive obj.ListItem(%v: B, %k: B)
  -> B
  effects(reads)
  requires(obj.IsExact(v, list), obj.InBounds(k, v))
  c _PyRop_ListItem as borrow
  evidence(
    review: "r",
    contract: "c");

arm py.F.Item shared
  effects(reads, writes(*), releases on (dst))
  feedback()
  exits(next, miss)
{
^entry:
  %l = frame.Use x : B
  %i = frame.Use y : B
  %exact_list = obj.ExactList %l : Bool
  cf.Check %exact_list
  %is_int = val.IsInt %i : Bool
  cf.Check %is_int
  %list_in_bounds = obj.ListInBounds %l, %i : Bool
  cf.Check %list_in_bounds
  call.Leaf @poke() : Unit
  %item = obj.ListItem %l, %i : B
  %z = own.Dup %item : O
  frame.Publish {dst = %z} retire [spent y, spent x, old dst] at py.F.Done
  cf.Exit next
}
"""

IN_BOUNDS_MACRO = ITEM[ITEM.index("macro obj.ListInBounds"):ITEM.index("leaf @poke")]

# The in-bounds test as a leaf
IN_BOUNDS_LEAF = """\
extern primitive obj.ListInBounds(%v: B, %k: B)
  -> Bool
  effects(reads)
  requires(obj.IsExact(v, list), val.IsInlineInt(k))
  test(obj.InBounds(k, v))
  c _PyRop_ListInBounds as bool
  evidence(
    review: "r",
    contract: "c");

"""


def verified(text: str) -> list[str]:
    program = rop_check.check([rop_syntax.parse(text, "t.rop"), LAYOUTS, *FACTS])
    assert not program.diagnostics, [str(d) for d in program.diagnostics]
    return [d.message for d in rop_verify.verify(program)]


# A generator or coroutine frame-state read: I8, an atomic field, and a
# pointer to Coro passed where a pointer to its ancestor Gen is wanted
GEN = """\
family py.G(dst: Dst, x: Src)
  exits(next, miss) generic(Any);

point py.G.Done(current, next_head, clear) keep() spent(x) defs(dst);

arm py.G.Any shared
  effects(writes(*), releases on (dst))
  feedback()
  exits(next)
{
^entry:
  %v = frame.Use x : B
  %z = own.Dup %v : O
  frame.Publish {dst = %z} retire [spent x, old dst] at py.G.Done
  cf.Exit next
}

arm py.G.Claim shared
  effects(reads(Object.type, Gen.frame_state), writes(*), releases on (dst))
  feedback()
  exits(next, miss)
{
^entry:
  %v = frame.Use x : B
  %exact_generator = obj.ExactGenerator %v : Bool
  cf.Branch %exact_generator -> ^Generator, ^Other
^Generator:
  %g = obj.As %v, Gen : Obj<Gen>
  cf.Goto ^State(%g)
^Other:
  %exact_coroutine = obj.ExactCoroutine %v : Bool
  cf.Check %exact_coroutine
  %c = obj.As %v, Coro : Obj<Coro>
  cf.Goto ^State(%c)
^State(%s: Obj<Gen>):
  %state = obj.LoadField %s, Gen.frame_state : I8
  %small = arith.Lt %state, 3 : Bool
  cf.Check %small
  %z = own.Dup %v : O
  frame.Publish {dst = %z} retire [spent x, old dst] at py.G.Done
  cf.Exit next
}
"""


def lib_program(text: str) -> "rop_check.Program":
    program = rop_check.check([rop_syntax.parse(text, "t.rop"), LAYOUTS, *FACTS])
    assert not program.diagnostics, [str(d) for d in program.diagnostics]
    return program


def lib_messages(text: str) -> list[str]:
    program = rop_check.check([rop_syntax.parse(text, "t.rop"), LAYOUTS, *FACTS])
    return [d.message for d in program.diagnostics]


class NarrowScalarTests(unittest.TestCase):
    def test_verified(self):
        self.assertEqual(verified(GEN), [])

    def test_c(self):
        program = lib_program(GEN)
        p = rop_generator.lower_all(rop_verify.verified(program), rop_generator.number_arms(program))
        text = "\n".join(p.lowered["G.Claim"].body)
        self.assertIn("state = FT_ATOMIC_LOAD_INT8_RELAXED(((PyGenObject *)(s))->gi_frame_state);",
                      text)
        # The coroutine passes as the generator header it starts with
        self.assertIn("s = ((PyGenObject *)(c));", text)
        self.assertIn("((int64_t)(state) < (int64_t)(3))", text)

    def test_the_binding(self):
        self.assertIn("static_assert(_Generic(((PyGenObject *)0)->gi_frame_state, int8_t: 1, "
                      "default: 0),", "\n".join(rop_layouts.layout_checks(rop_check.check([LAYOUTS]).layouts)))

    def test_an_immediate_fits_the_width(self):
        self.assertIn("200 does not fit I8",
                      lib_messages(GEN.replace("%state, 3 : Bool", "%state, 200 : Bool")))

    def test_an_ancestor_is_not_a_descendant(self):
        bad = GEN.replace("^State(%s: Obj<Gen>)", "^State(%s: Obj<Coro>)")
        self.assertIn("g is Obj<Gen>, expected Obj<Coro>", lib_messages(bad))


# A heap type's cached __iter__: obj.As HeapType under obj.IsHeapType (the
# layout's view), an acquire load and a field cast
HEAP = GEN.replace("py.G", "py.H").replace("arm py.H.Claim", "arm py.H.Unused").split(
    "arm py.H.Unused")[0] + """\
arm py.H.Cached shared
  effects(reads(Object.type, Type.flags, HeapType.iter, Function.version), writes(*),
      releases on (dst))
  feedback()
  exits(next, miss)
{
^entry:
  %v = frame.Use x : B
  %is_object = val.IsObject %v : Bool
  cf.Check %is_object
  %o = val.AsObject %v : Obj
  %type = obj.LoadField %o, Object.type : Obj<Type>
  %is_heap_type = obj.IsHeapType %type : Bool
  cf.Check %is_heap_type
  %heap = obj.As %type, HeapType : Obj<HeapType>
  %iter = obj.LoadField %heap, HeapType.iter : Obj<Function>
  %cached = arith.Ne %iter, 0 : Bool
  cf.Check %cached
  %version = obj.LoadField %iter, Function.version : U32
  %some = arith.Ne %version, 0 : Bool
  cf.Check %some
  %z = own.Dup %v : O
  frame.Publish {dst = %z} retire [spent x, old dst] at py.H.Done
  cf.Exit next
}
"""


class AcquireCastViewTests(unittest.TestCase):
    def refused(self, layout: str, expected: str):
        self.assertTrue(any(expected in m for m in messages(layout)), messages(layout))

    def test_verified(self):
        self.assertEqual(verified(HEAP), [])

    def test_c(self):
        program = lib_program(HEAP)
        p = rop_generator.lower_all(rop_verify.verified(program), rop_generator.number_arms(program))
        text = "\n".join(p.lowered["H.Cached"].body)
        self.assertIn("heap = ((PyHeapTypeObject *)(type));", text)
        self.assertIn("iter = ((PyFunctionObject *)(FT_ATOMIC_LOAD_PTR_ACQUIRE("
                      "((PyHeapTypeObject *)(heap))->_spec_cache.iter)));", text)

    def test_a_cast_binds_the_member_type(self):
        checks = "\n".join(rop_layouts.layout_checks(rop_check.check([LAYOUTS]).layouts))
        self.assertIn("static_assert(_Generic(((PyHeapTypeObject *)0)->_spec_cache.iter, "
                      "PyObject *: 1, const PyObject *: 1, default: 0),", checks)

    def test_as_without_the_view_fact(self):
        bad = HEAP.replace("  %is_heap_type = obj.IsHeapType %type : Bool\n"
                           "  cf.Check %is_heap_type\n", "")
        self.assertIn("facts: obj.As type, HeapType requires obj.IsHeapType(type), which no "
                      "dominating fact proves", verified(bad))

    def test_acquire_needs_an_ordered_access(self):
        self.refused("layout L : Object c PyCellObject {\n  x: U32 acquire c ob_ref;\n}\n",
                     "an acquire field is a pointer or a Size")
        self.refused("layout L : Object c PyCellObject {\n  x: V acquire c ob_ref;\n}\n",
                     "an acquire field is a pointer or a Size")

    def test_a_cast_widens_to_an_ancestor(self):
        self.refused("layout L : Object c PyCellObject {\n"
                     "  x: Ptr<Function> mutable c ob_ref cast(Tuple, \"i\");\n}\n",
                     "cast(Tuple, ...): Tuple is not an ancestor of Function")
        self.refused("layout L : Object c PyCellObject {\n"
                     "  x: U32 mutable c ob_ref cast(Object, \"i\");\n}\n",
                     "cast(...) is of a Ptr<L> field")

    def test_a_cast_states_its_invariant(self):
        self.refused("layout L : Object c PyCellObject {\n"
                     "  x: Ptr<Function> mutable c ob_ref cast(Object, \" \");\n}\n",
                     "states the invariant it relies on")

    def test_a_view_narrows_a_parent_by_a_defined_fact(self):
        self.refused("layout L c PyHeapTypeObject view(obj.IsHeapType) {\n}\n",
                     "a view narrows a parent layout")


class HomeCheckTests(unittest.TestCase):
    def test_a_store_of_an_owner_word_is_checked(self):
        program = rop_verify.load(sorted((ROOT / "Python" / "register_ops").rglob("*.rop")))
        p = rop_generator.lower_all(program, rop_generator.number_arms(program))
        # frame.Deliver stores the result into the caller's slot
        text = "\n".join(p.lowered["Return.Ordinary"].body)
        self.assertRegex(text, r"->base\[\w+\] = [^;]+;\n\s*_PyValue_CheckHome\(")


class FactTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.program = rop_check.check([LAYOUTS, *FACTS])
        assert not cls.program.diagnostics

    def kills(self, fact: str) -> frozenset[str]:
        return rop_layouts.kill_fields(self.program.layouts, self.program.macros, fact)

    def test_kill_sets_are_the_fields_a_definition_reads(self):
        self.assertEqual(self.kills("obj.InBounds"), {"List.size", "Tuple.size"})
        self.assertEqual(self.kills("obj.TypeIs"), {"Object.type", "Type.version"})
        # Object.type compared with a static type object is kept (keeps(static))
        self.assertEqual(self.kills("obj.IsExact"), frozenset())
        # The view obj.InlineValues stands for its object: the valid byte
        self.assertEqual(self.kills("obj.HasValues"), {"InlineValues.valid"})
        self.assertEqual(self.kills("obj.ShapeIs"), {"InlineValues.shape"})
        self.assertEqual(self.kills("fb.ValuesRecipe"), frozenset())
        # A test of the word and a fact of the execution context read no field
        self.assertEqual(self.kills("val.IsObject"), frozenset())
        self.assertEqual(self.kills("thread_frame"), frozenset())

    def test_implications_are_declared(self):
        decls = self.program.layouts.facts
        int_, list_ = rop_catalog.BuiltinType.int, rop_catalog.BuiltinType.list

        def implied(fact, type_arg=None, subjects=("v",)):
            return {f.text() for f in rop_facts.implied(decls, rop_facts.FactT(
                fact, type_arg, subjects))}
        self.assertEqual(implied("val.IsInlineInt"), {
            "val.IsInlineInt(v)", "obj.IsExact(v, int)", "val.IsInlineNumber(v)",
            "val.Present(v)"})
        # An exact int may be an inline word, an exact list is an object
        self.assertEqual(implied("obj.IsExact", int_), {"obj.IsExact(v, int)", "val.Present(v)"})
        self.assertEqual(implied("obj.IsExact", list_), {
            "obj.IsExact(v, list)", "val.Present(v)", "val.IsObject(v)"})
        self.assertEqual(implied("obj.ShapeIs", subjects=("o", "r")), {
            "obj.ShapeIs(o, r)", "obj.HasValues(o)", "val.IsObject(o)", "val.Present(o)"})

    def test_the_named_facts_are_declared(self):
        self.assertLessEqual(rop_facts.NAMED, set(self.program.layouts.facts))

    def test_a_write_of_an_unrelated_field_keeps_the_fact(self):
        self.assertEqual(verified(ITEM), [])

    def test_a_write_of_a_definition_field_kills_the_fact(self):
        for effect in ("writes(List.size)", "writes(List.*)", "writes(*)"):
            with self.subTest(effect=effect):
                found = verified(ITEM.replace("effects(writes(Function.version))",
                                              f"effects({effect})")
                                 .replace('contract: "c");\n\nextern primitive obj.ListItem',
                                          'contract: "writes(*): a fixture");\n\nextern primitive obj.ListItem'))
                self.assertEqual(len(found), 1, found)
                self.assertIn("obj.InBounds(i, l)", found[0])

    def test_a_test_macro_computes_its_definition(self):
        wrong = ITEM.replace("%in = arith.Lt %folded, %size : Bool",
                             "%in = arith.Lt %index, %size : Bool")
        found = verified(wrong)
        self.assertTrue(any("does not compute obj.InBounds(k, v)" in m for m in found), found)

    def test_a_test_macro_may_test_more(self):
        more = ITEM.replace("^Front:\n  %in = arith.Lt %folded, %size : Bool\n  cf.Exit %in\n",
                            "^Front:\n"
                            "  %in = arith.Lt %folded, %size : Bool\n"
                            "  cf.Branch %in -> ^In, ^Out\n"
                            "^In:\n"
                            "  %front = arith.Lt %index, %size : Bool\n"
                            "  cf.Exit %front\n")
        self.assertNotEqual(more, ITEM)
        self.assertEqual(verified(more), [])

    def test_a_leaf_that_establishes_a_defined_fact_names_it(self):
        leaf = ITEM.replace(IN_BOUNDS_MACRO, IN_BOUNDS_LEAF)
        found = verified(leaf)
        self.assertEqual(len(found), 1, found)
        self.assertIn("establishes obj.InBounds(k, v), which is defined over fields", found[0])
        named = leaf.replace('review: "r",\n    contract: "c");\n\nleaf @poke',
                             'review: "Establishes obj.InBounds(k, v).",\n'
                             '    contract: "c");\n\nleaf @poke')
        self.assertEqual(verified(named), [])

class PureLeafTests(unittest.TestCase):
    def pure(self, effects: str, feedback: str = "") -> list[str]:
        return messages(f"pure leaf @p(%v: B)\n  -> Unit\n  effects({effects})\n"
                        f"{feedback}  pending;\n")

    def test_allowed(self):
        self.assertEqual(self.pure(""), [])
        self.assertEqual(self.pure("allocates"), [])
        self.assertEqual(self.pure("reads(Type.basicsize)"), [])

    def test_refused_effects(self):
        for effect in ("runs_python", "polls", "switches_frame", "releases", "writes"):
            with self.subTest(effect=effect):
                self.assertTrue(any(f"a pure leaf cannot declare {effect}" in m
                                    for m in self.pure(effect)))

    def test_refused_reads(self):
        for reads in ("reads", "reads(Type.*)", "reads(Type.version)"):
            with self.subTest(reads=reads):
                self.assertTrue(any("a pure leaf reads init fields only" in m
                                    for m in self.pure(reads)))

    def test_refused_feedback_write(self):
        self.assertTrue(any("a pure leaf cannot write feedback" in m
                            for m in self.pure("", "  feedback(write(counter))\n")))


# One builtin operation of two operands of type t, its result of type r
ARITH_MACRO = """\
macro arith.Probe(%a: {t}, %b: {t})
  -> {r}
  effects()
  feedback()
  c _PyTest_Probe
{{
^entry:
  %z = {op} %a, {b} : {r}
  cf.Exit %z
}}
"""


def arith_messages(op, t, r, b="%b"):
    return messages(ARITH_MACRO.format(op=op, t=t, r=r, b=b))


class ArithDomainTests(unittest.TestCase):
    """The domains of the builtin operations (rop_layouts.ARITH): what the C
    lowering, the trace folder and the backend agree on"""

    def test_admitted(self):
        for op, t, r, b in (
                ("arith.Add", "I64", "I64", "%b"), ("arith.Mul", "Size", "Size", "%b"),
                ("arith.Sub", "U64", "U64", "%b"), ("arith.Add", "U32", "U32", "0"),
                ("arith.Or", "U32", "U32", "%b"), ("arith.Xor", "Scaled51", "Scaled51", "%b"),
                ("arith.And", "U8", "U8", "%b"), ("arith.Shl", "Size", "Size", "3"),
                ("arith.Shr", "I64", "I64", "63"), ("arith.Le", "I64", "Bool", "%b"),
                ("arith.Lt", "Scaled51", "Bool", "%b"), ("arith.LtU", "U64", "Bool", "%b"),
                ("arith.Eq", "Bool", "Bool", "%b")):
            with self.subTest(op=op, t=t, b=b):
                self.assertEqual(arith_messages(op, t, r, b), [])

    def test_refused(self):
        for op, t, r, b, message in (
                ("arith.Add", "U32", "U32", "%b", "arith.Add on U32 can leave its width"),
                ("arith.Mul", "I32", "I32", "0", "arith.Mul on I32 can leave its width"),
                ("arith.Add", "Scaled51", "Scaled51", "%b", "b is Scaled51, not an integer"),
                ("arith.Shl", "I64", "I64", "%b", "arith.Shl: the count is a constant"),
                ("arith.Shl", "I64", "I64", "64", "arith.Shl: the count is a constant"),
                ("arith.Shr", "Size", "Size", "1", "arith.Shr on Size: a shift"),
                ("arith.Shl", "U32", "U32", "1", "arith.Shl on U32: a shift"),
                ("arith.Lt", "F64", "Bool", "%b", "arith.Lt compares integers"),
                ("arith.Eq", "F64", "Bool", "%b", "arith.Eq compares integers"),
                ("arith.Le", "U64", "Bool", "%b", "arith.Le is signed"),
                ("arith.Lt", "Bool", "Bool", "%b", "arith.Lt orders integers")):
            with self.subTest(op=op, t=t, b=b):
                got = arith_messages(op, t, r, b)
                self.assertTrue(any(message in m for m in got), got)

    def test_the_c_of_wrapping_operations(self):
        program = check(ARITH_MACRO.format(op="arith.Add", t="I64", r="I64", b="%b"))
        text = "\n".join(rop_cgen.macro_functions(program))
        self.assertIn("((int64_t)((uint64_t)(a) + (uint64_t)(b)))", text)
        program = check(ARITH_MACRO.format(op="arith.Le", t="I64", r="Bool", b="%b"))
        text = "\n".join(rop_cgen.macro_functions(program))
        self.assertIn("((int64_t)(a) <= (int64_t)(b))", text)


if __name__ == "__main__":
    unittest.main()
