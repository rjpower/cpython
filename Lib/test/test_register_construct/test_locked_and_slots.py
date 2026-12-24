import unittest
from test.test_register_construct._support import *

class LockedTests(unittest.TestCase):
    """`locked(p) else CASE` on a macro with cases: its body runs in p's
    critical section, and a lock not taken leaves through CASE"""

    def test_round_trip(self):
        self.assertEqual(rop_print.print_file(rop_syntax.parse(LOCKED, "x.rop")), LOCKED)

    def test_verified(self):
        program = locked_program(LOCKED)
        self.assertEqual([str(d) for d in program.diagnostics], [])
        self.assertEqual([str(d) for d in rop_verify.verify(program)], [])

    def test_c(self):
        c = lowered(locked_program(LOCKED), "X.Any")
        lock = "test_swap_first1_held = LOCK_OBJECT(PyValue_AsKnownObjectBorrow(v));"
        self.assertIn(lock, c)
        # The lock not taken goes to the else case's block, with nothing done
        self.assertIn("if (Py_UNLIKELY(!(test_swap_first1_held))) {\n"
                      "    goto rop_X_Any_Done;", c)
        # Each exit of the body unlocks, the store's before the close of
        # the displaced owner.  The element of the atomic array pointer is
        # published with a release store, for readers without the lock
        self.assertEqual(c.count("UNLOCK_OBJECT(PyValue_AsKnownObjectBorrow(v));"), 2)
        store = c.index("_PyValueSlot_StoreRelease(&FT_ATOMIC_LOAD_PTR_RELAXED(")
        self.assertLess(store, c.index("UNLOCK_OBJECT", store))
        self.assertLess(c.index("UNLOCK_OBJECT", store), c.index("ROP_TAIL_CLOSE(old"))
        self.assertLess(c.index(lock), c.index("test_swap_first1_size = "))

    def check_refused(self, src: str, message: str):
        self.assertIn(message, locked_messages(src))

    def test_no_parameter(self):
        self.check_refused(LOCKED.replace("locked(v)", "locked(w)"),
                           "locked(w): no parameter %w")

    def test_not_an_object(self):
        src = LOCKED.replace("%x: B)\n  cases", "%x: B, %n: Size)\n  cases").replace(
            "locked(v)", "locked(n)")
        self.check_refused(src, "locked(n): the lock is an object's, and %n is Size")

    def test_not_a_macro_with_cases(self):
        src = LOCKED + """
macro obj.TestValue(%v: B)
  -> Bool
  effects()
  feedback()
  locked(v) else absent
{
^entry:
  cf.Exit true
}
"""
        self.check_refused(src, "locked(...) is a clause of a macro with cases")

    def test_else_is_a_case(self):
        self.check_refused(LOCKED.replace("else absent", "else gone"),
                           "locked(...) else gone: no case gone")

    def test_else_case_has_no_values(self):
        self.check_refused(LOCKED.replace("else absent", "else hit"),
                           "locked(...) else hit: the case taken when the lock is not "
                           "has no values")

    def test_no_c_function(self):
        self.check_refused(LOCKED.replace("else absent\n", "else absent\n  c _PyTest_Swap\n"),
                           "locked(...): a locked macro has no C function; its uses "
                           "take the lock")

    def test_no_check(self):
        src = LOCKED.replace("  cf.Branch %empty -> cold ^Out, ^Store",
                             "  %full = arith.Ne %size, 0 : Bool\n  cf.Check %full\n"
                             "  cf.Branch %empty -> cold ^Out, ^Store")
        self.check_refused(src, "cf.Check in a locked macro: a miss would leave with the "
                           "lock held; branch to a case")

    def test_no_miss(self):
        src = LOCKED.replace("cf.Branch %empty -> cold ^Out, ^Store",
                             "cf.Branch %empty -> miss, ^Store")
        self.check_refused(src, "a miss in a locked macro would leave with the lock held; "
                           "branch to a case")

    def test_no_python(self):
        src = RUN_ROW + LOCKED.replace("  %new = own.Dup %x : O",
                                       "  obj.TestRun %v : Unit\n"
                                       "  %new = own.Dup %x : O")
        self.check_refused(src, "obj.TestRun in a locked macro (runs_python): the body "
                           "runs while the lock is held")

    def test_no_close(self):
        src = LOCKED.replace("  cf.Exit absent\n}", "  %spare = own.Dup %x : O\n"
                             "  own.Close %spare\n  cf.Exit absent\n}")
        self.check_refused(src, "own.Close in a locked macro: a deallocation can run "
                           "Python; close after the use")

    def test_one_lock_at_a_time(self):
        src = INNER + LOCKED.replace("  cf.Branch %empty -> cold ^Out, ^Store",
                                     "  obj.TestInner %v -> done ^Inner, busy ^Out\n"
                                     "^Inner:\n  cf.Branch %empty -> cold ^Out, ^Store")
        self.check_refused(src, "obj.TestInner in a locked macro: one lock at a time")


class LockedSlotTests(unittest.TestCase):
    """Slot stores in a locked macro: the facts each store needs hold under
    the lock, and the old owner leaves it as a result"""

    def test_verified(self):
        program = locked_program(LOCKED_SLOT)
        self.assertEqual([str(d) for d in program.diagnostics], [])
        self.assertEqual([str(d) for d in rop_verify.verify(program)], [])

    def test_the_type_version_is_checked_under_the_lock(self):
        src = LOCKED_SLOT.replace("cf.Branch %instance_version -> ^Store, ^Out",
                                  "cf.Branch %instance_version -> ^Out, ^Store")
        found = [d.message for d in rop_verify.verify(locked_program(src))]
        self.assertTrue(any("obj.StoreMemberSlot o, r, y requires obj.TypeIs(o, r)" in m
                            for m in found), found)

    def test_an_inline_value_needs_valid_values(self):
        src = LOCKED_SLOT.replace("obj.StoreMemberSlot", "obj.StoreValueSlot")
        found = [d.message for d in rop_verify.verify(locked_program(src))]
        self.assertTrue(any("obj.StoreValueSlot o, r, y requires obj.HasValues(o)" in m
                            for m in found), found)

    def test_the_old_owner_is_owed(self):
        src = LOCKED_SLOT.replace("  obj.TestDiscard %old : Unit\n", "")
        found = [d.message for d in rop_verify.verify(locked_program(src))]
        self.assertTrue(any("leaves old (made by case hit of obj.TestStoreMember" in m
                            for m in found), found)

    def test_c(self):
        c = lowered(locked_program(LOCKED_SLOT), "X.Any")
        self.assertIn("LOCK_OBJECT(PyValue_AsKnownObjectBorrow(v))", c)
        self.assertIn("_PyValueSlot_Exchange(_PyObject_ValueSlot((PyObject *)(", c)
        self.assertIn("UNLOCK_OBJECT(PyValue_AsKnownObjectBorrow(v));", c)


class AllocatorSetsTests(unittest.TestCase):
    """`alloc(SYM sets(f))`: the allocator sets init field f from its size;
    Build.Tuple allocates a Tuple and moves its items in (a span operand's
    take range)"""

    def test_round_trip(self):
        layouts = (rop_check.ROP_DIR / "lib" / "layouts.rop").read_text()
        self.assertIn(f" {TUPLE_ALLOC} heap(containers) {{", rop_print.print_file(
            rop_syntax.parse(layouts, "layouts.rop")))

    def test_c(self):
        program, _ = rop_verify.derive_alloc_points(
            rop_check.load(rop_check.source_files()))
        c = lowered(program, "Build.Tuple")
        self.assertIn("_PyRop_TupleAlloc(build_tuple1_n)", c)
        # The items move straight into the tuple, from the span's homes
        self.assertRegex(c, r"_PyEval_rop_take_items\(&span\d+, "
                            r"&\(\(PyTupleObject \*\)\(build_tuple1_tv\)\)->ob_item\[0\]\);")
        self.assertIn('"obj.TupleTrack", _PyRop_TupleTrack(build_tuple1_tv));', c)
        self.assertNotIn("for (", c)

    def test_size_unset_without_sets(self):
        found = edited_messages(("layouts.rop", TUPLE_ALLOC, "alloc(_PyRop_TupleAlloc)"))
        self.assertTrue(any(m.endswith("escapes with Tuple.size unset") for m in found),
                        found)

    def test_set_again(self):
        found = edited_messages(("displays.rop", BUILD_LOOP, BUILD_LOOP.replace(
            "  own.TakeRange", "  obj.InitField %tv, Tuple.size, %size\n  own.TakeRange")))
        self.assertTrue(any(m.endswith("is already set") and "Tuple.size" in m
                            for m in found), found)

    def test_not_an_init_scalar(self):
        self.assertIn("layout Tuple alloc(... sets(items)): the allocator sets a scalar "
                      "init field of Tuple or an ancestor from its size",
                      edited_messages(("layouts.rop", TUPLE_ALLOC,
                                       "alloc(_PyRop_TupleAlloc sets(items))")))

    def test_spending_macro_allocates_first(self):
        # A take before an allocation leaves the implicit failure with the
        # span spent, which the caller's failure point would keep
        found = edited_messages(("displays.rop",
                                 "  %t = obj.Allocate Tuple, %n : O\n",
                                 "  %early = obj.Allocate Tuple, %n : O\n"
                                 "  %ev = obj.As %early, Tuple : Obj<Tuple>\n"
                                 "  own.TakeRange %ev, Tuple.items[0], items[0], %n\n"
                                 "  own.Close %early\n"
                                 "  %t = obj.Allocate Tuple, %n : O\n"))
        self.assertTrue(any("a macro that spends(items) allocates before it takes any "
                            "of it" in m for m in found), found)


class VacantHomeTests(unittest.TestCase):
    def test_verified(self):
        program = rop_check.check([rop_syntax.parse(VACANT_READ, "v.rop"), LAYOUTS, *FACTS])
        self.assertEqual([str(d) for d in program.diagnostics], [])
        self.assertEqual([d.message for d in rop_verify.verify(program)], [])
        self.assertEqual(diagnostics(VACANT_TAKE), [])

    def test_a_maybe_word_is_not_a_value(self):
        src = VACANT_READ.replace(
            "  %present = val.Present %m : Bool\n  cf.Exit %present\n",
            "  %v = own.Dup %m : O\n  cf.Exit true\n")
        program = rop_check.check([rop_syntax.parse(src, "v.rop"), LAYOUTS, *FACTS])
        self.assertIn("m is Maybe<B>, expected B", [d.message for d in program.diagnostics])

    def test_a_maybe_owner_is_published_or_retired(self):
        src = VACANT_TAKE.replace("frame.Publish {dst = %v} retire [spent x, old dst]",
                                  "frame.Publish {} retire [spent x]").replace(
            "defs(dst)", "defs()")
        self.assertTrue(any("own.Take x" in m for _, _, m in diagnostics(src)),
                        diagnostics(src))

    def test_c(self):
        text = lowered(checked(VACANT_TAKE), "V.Take")
        self.assertIn("PyValue_XDUP(", text)


if __name__ == "__main__":
    unittest.main()
