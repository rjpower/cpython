import signal
import sys
import textwrap
from test import list_tests, support
from test.support import cpython_only
from test.support.script_helper import assert_python_failure, assert_python_ok
import pickle
import unittest

class ListTest(list_tests.CommonTest):
    type2test = list

    def test_basic(self):
        self.assertEqual(list([]), [])
        l0_3 = [0, 1, 2, 3]
        l0_3_bis = list(l0_3)
        self.assertEqual(l0_3, l0_3_bis)
        self.assertTrue(l0_3 is not l0_3_bis)
        self.assertEqual(list(()), [])
        self.assertEqual(list((0, 1, 2, 3)), [0, 1, 2, 3])
        self.assertEqual(list(''), [])
        self.assertEqual(list('spam'), ['s', 'p', 'a', 'm'])
        self.assertEqual(list(x for x in range(10) if x % 2),
                         [1, 3, 5, 7, 9])

        if sys.maxsize == 0x7fffffff:
            # This test can currently only work on 32-bit machines.
            # XXX If/when PySequence_Length() returns a ssize_t, it should be
            # XXX re-enabled.
            # Verify clearing of bug #556025.
            # This assumes that the max data size (sys.maxint) == max
            # address size this also assumes that the address size is at
            # least 4 bytes with 8 byte addresses, the bug is not well
            # tested
            #
            # Note: This test is expected to SEGV under Cygwin 1.3.12 or
            # earlier due to a newlib bug.  See the following mailing list
            # thread for the details:

            #     http://sources.redhat.com/ml/newlib/2002/msg00369.html
            self.assertRaises(MemoryError, list, range(sys.maxsize // 2))

        # This code used to segfault in Py2.4a3
        x = []
        x.extend(-y for y in x)
        self.assertEqual(x, [])

    def test_keyword_args(self):
        with self.assertRaisesRegex(TypeError, 'keyword argument'):
            list(sequence=[])

    def test_keywords_in_subclass(self):
        class subclass(list):
            pass
        u = subclass([1, 2])
        self.assertIs(type(u), subclass)
        self.assertEqual(list(u), [1, 2])
        with self.assertRaises(TypeError):
            subclass(sequence=())

        class subclass_with_init(list):
            def __init__(self, seq, newarg=None):
                super().__init__(seq)
                self.newarg = newarg
        u = subclass_with_init([1, 2], newarg=3)
        self.assertIs(type(u), subclass_with_init)
        self.assertEqual(list(u), [1, 2])
        self.assertEqual(u.newarg, 3)

        class subclass_with_new(list):
            def __new__(cls, seq, newarg=None):
                self = super().__new__(cls, seq)
                self.newarg = newarg
                return self
        u = subclass_with_new([1, 2], newarg=3)
        self.assertIs(type(u), subclass_with_new)
        self.assertEqual(list(u), [1, 2])
        self.assertEqual(u.newarg, 3)

    def test_truth(self):
        super().test_truth()
        self.assertTrue(not [])
        self.assertTrue([42])

    def test_identity(self):
        self.assertTrue([] is not [])

    def test_len(self):
        super().test_len()
        self.assertEqual(len([]), 0)
        self.assertEqual(len([0]), 1)
        self.assertEqual(len([0, 1, 2]), 3)

    def test_overflow(self):
        lst = [4, 5, 6, 7]
        n = int((sys.maxsize*2+2) // len(lst))
        def mul(a, b): return a * b
        def imul(a, b): a *= b
        self.assertRaises((MemoryError, OverflowError), mul, lst, n)
        self.assertRaises((MemoryError, OverflowError), imul, lst, n)

    def test_empty_slice(self):
        x = []
        x[:] = x
        self.assertEqual(x, [])

    def test_slice_assign_source_mutated_by_del(self):
        # A __del__ run while the old items are released may mutate the
        # source list; the new items were already copied.
        class Mutator:
            def __init__(self, action):
                self.action = action
            def __del__(self):
                self.action()

        src = [1, 2, 3]
        dst = [Mutator(lambda: (src.clear(), src.append(99))), 5, 6]
        dst[0:1] = src
        self.assertEqual(dst, [1, 2, 3, 5, 6])
        self.assertEqual(src, [99])

        src = [1, 2]
        dst = [Mutator(src.clear), 5, Mutator(src.clear), 7]
        dst[::2] = src
        self.assertEqual(dst, [1, 5, 2, 7])
        self.assertEqual(src, [])

        src = [1, 2, 3]
        dst = [Mutator(src.reverse), Mutator(lambda: src.append(4)), 4]
        dst[0:2] = src
        self.assertEqual(dst, [1, 2, 3, 4])
        self.assertEqual(src, [4, 3, 2, 1])

    def test_list_resize_overflow(self):
        # gh-97616: test new_allocated * sizeof(PyObject*) overflow
        # check in list_resize()
        lst = [0] * 65
        del lst[1:]
        self.assertEqual(len(lst), 1)

        size = sys.maxsize
        with self.assertRaises((MemoryError, OverflowError)):
            lst * size
        with self.assertRaises((MemoryError, OverflowError)):
            lst *= size

    def test_repr_mutate(self):
        class Obj:
            @staticmethod
            def __repr__():
                try:
                    mylist.pop()
                except IndexError:
                    pass
                return 'obj'

        mylist = [Obj() for _ in range(5)]
        self.assertEqual(repr(mylist), '[obj, obj, obj]')

    def test_repr_large(self):
        # Check the repr of large list objects
        def check(n):
            l = [0] * n
            s = repr(l)
            self.assertEqual(s,
                '[' + ', '.join(['0'] * n) + ']')
        check(10)       # check our checking code
        check(1000000)

    def test_iterator_pickle(self):
        orig = self.type2test([4, 5, 6, 7])
        data = [10, 11, 12, 13, 14, 15]
        for proto in range(pickle.HIGHEST_PROTOCOL + 1):
            # initial iterator
            itorig = iter(orig)
            d = pickle.dumps((itorig, orig), proto)
            it, a = pickle.loads(d)
            a[:] = data
            self.assertEqual(type(it), type(itorig))
            self.assertEqual(list(it), data)

            # running iterator
            next(itorig)
            d = pickle.dumps((itorig, orig), proto)
            it, a = pickle.loads(d)
            a[:] = data
            self.assertEqual(type(it), type(itorig))
            self.assertEqual(list(it), data[1:])

            # empty iterator
            for i in range(1, len(orig)):
                next(itorig)
            d = pickle.dumps((itorig, orig), proto)
            it, a = pickle.loads(d)
            a[:] = data
            self.assertEqual(type(it), type(itorig))
            self.assertEqual(list(it), data[len(orig):])

            # exhausted iterator
            self.assertRaises(StopIteration, next, itorig)
            d = pickle.dumps((itorig, orig), proto)
            it, a = pickle.loads(d)
            a[:] = data
            self.assertEqual(list(it), [])

    def test_reversed_pickle(self):
        orig = self.type2test([4, 5, 6, 7])
        data = [10, 11, 12, 13, 14, 15]
        for proto in range(pickle.HIGHEST_PROTOCOL + 1):
            # initial iterator
            itorig = reversed(orig)
            d = pickle.dumps((itorig, orig), proto)
            it, a = pickle.loads(d)
            a[:] = data
            self.assertEqual(type(it), type(itorig))
            self.assertEqual(list(it), data[len(orig)-1::-1])

            # running iterator
            next(itorig)
            d = pickle.dumps((itorig, orig), proto)
            it, a = pickle.loads(d)
            a[:] = data
            self.assertEqual(type(it), type(itorig))
            self.assertEqual(list(it), data[len(orig)-2::-1])

            # empty iterator
            for i in range(1, len(orig)):
                next(itorig)
            d = pickle.dumps((itorig, orig), proto)
            it, a = pickle.loads(d)
            a[:] = data
            self.assertEqual(type(it), type(itorig))
            self.assertEqual(list(it), [])

            # exhausted iterator
            self.assertRaises(StopIteration, next, itorig)
            d = pickle.dumps((itorig, orig), proto)
            it, a = pickle.loads(d)
            a[:] = data
            self.assertEqual(list(it), [])

    def test_step_overflow(self):
        a = [0, 1, 2, 3, 4]
        a[1::sys.maxsize] = [0]
        self.assertEqual(a[3::sys.maxsize], [3])

    def test_no_comdat_folding(self):
        # Issue 8847: In the PGO build, the MSVC linker's COMDAT folding
        # optimization causes failures in code that relies on distinct
        # function addresses.
        class L(list): pass
        with self.assertRaises(TypeError):
            (3,) + L([1,2])

    def test_equal_operator_modifying_operand(self):
        # test fix for seg fault reported in bpo-38588 part 2.
        class X:
            def __eq__(self,other) :
                list2.clear()
                return NotImplemented

        class Y:
            def __eq__(self, other):
                list1.clear()
                return NotImplemented

        class Z:
            def __eq__(self, other):
                list3.clear()
                return NotImplemented

        list1 = [X()]
        list2 = [Y()]
        self.assertFalse(list1 == list2)

        list3 = [Z()]
        list4 = [1]
        self.assertFalse(list3 == list4)

    def test_lt_operator_modifying_operand(self):
        # See gh-120298
        class evil:
            def __lt__(self, other):
                other.clear()
                return NotImplemented

        a = [[evil()]]
        with self.assertRaises(TypeError):
            a[0] < a

    def test_richcompare_stale_element_list_vitem(self):
        # gh-148442: list_richcompare_impl must use the captured vitem for
        # the final ordering comparison, not re-read list1's slot after __eq__
        # may have mutated it.
        #
        # x.__eq__(0) puts AlwaysLT() into list1[0] and returns False.
        class AlwaysLT:
            def __eq__(self, other: object) -> bool:
                return False

            def __gt__(self, other: object) -> bool:
                return False

        class Mutating:
            def __eq__(self, other: object) -> bool:
                list1[0] = AlwaysLT()
                return False

            def __gt__(self, other: object) -> bool:
                return True

        list1 = [Mutating(), 0]
        list2 = [0, 0]
        self.assertTrue(list1 > list2)

    def test_richcompare_stale_element_list_witem(self):
        # gh-148442: list_richcompare_impl must use the captured witem for
        # the final ordering comparison, not re-read list2's slot after __eq__
        # may have mutated it.
        #
        # x.__eq__(0) puts AlwaysGT() into list2[0] and returns False.
        class AlwaysGT:
            pass

        class Mutating:
            def __eq__(self, other: object) -> bool:
                list2[0] = AlwaysGT()
                return False

            def __gt__(self, other: object) -> bool:
                if isinstance(other, AlwaysGT):
                    return False  # pretend AlwaysGT beats us
                return True       # beat everything else (including 0)

        list1 = [Mutating(), 0]
        list2 = [0, 0]
        self.assertTrue(list1 > list2)

    def test_list_index_modifing_operand(self):
        # See gh-120384
        class evil:
            def __init__(self, lst):
                self.lst = lst
            def __iter__(self):
                yield from self.lst
                self.lst.clear()

        lst = list(range(5))
        operand = evil(lst)
        with self.assertRaises(ValueError):
            lst[::-1] = operand

    @cpython_only
    def test_preallocation(self):
        iterable = [0] * 10
        iter_size = sys.getsizeof(iterable)

        self.assertEqual(iter_size, sys.getsizeof(list([0] * 10)))
        self.assertEqual(iter_size, sys.getsizeof(list(range(10))))

    def test_count_index_remove_crashes(self):
        # bpo-38610: The count(), index(), and remove() methods were not
        # holding strong references to list elements while calling
        # PyObject_RichCompareBool().
        class X:
            def __eq__(self, other):
                lst.clear()
                return NotImplemented

        lst = [X()]
        with self.assertRaises(ValueError):
            lst.index(lst)

        class L(list):
            def __eq__(self, other):
                str(other)
                return NotImplemented

        lst = L([X()])
        lst.count(lst)

        lst = L([X()])
        with self.assertRaises(ValueError):
            lst.remove(lst)

        # bpo-39453: list.__contains__ was not holding strong references
        # to list elements while calling PyObject_RichCompareBool().
        lst = [X(), X()]
        3 in lst
        lst = [X(), X()]
        X() in lst

    def test_tier2_invalidates_iterator(self):
        # GH-121012
        for _ in range(100):
            a = [1, 2, 3]
            it = iter(a)
            for _ in it:
                pass
            a.append(4)
            self.assertEqual(list(it), [])

    @support.nomemtest
    def test_no_memory(self):
        # gh-118331: Make sure we don't crash if list allocation fails
        code = textwrap.dedent("""
        from test import support
        import sys
        # Prime the freelist (use >4 elements so ob_item allocates separately)
        l = [None, None, None, None, None]
        del l
        support.inject_memory_error()
        l = [None, None, None, None, None]
        """)
        rc, _, _ = assert_python_failure("-c", code)
        if support.MS_WINDOWS:
            # STATUS_ACCESS_VIOLATION
            self.assertNotEqual(rc, 0xC0000005)
        else:
            self.assertNotEqual(rc, -int(signal.SIGSEGV))

    def test_deopt_from_append_list(self):
        # gh-132011: it used to crash, because
        # of a failed list.append call specialization.
        code = textwrap.dedent("""
            import _testinternalcapi

            l = []
            def lappend(l, x, y):
                l.append((x, y))
            for x in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                lappend(l, None, None)
            try:
                lappend(list, None, None)
            except TypeError:
                pass
            else:
                raise AssertionError
        """)

        rc, _, _ = assert_python_ok("-c", code)
        self.assertEqual(rc, 0)

    @support.requires_refcounting
    def test_list_overwrite_local(self):
        """Test that overwriting the last reference to the
           iterable doesn't prematurely free the iterable"""

        def foo(x):
            # Upstream holds only the local reference (1).  Native calls pass
            # the argument borrowed, but the register IR's call window holds
            # an owned copy of the local (2); to be removed in IR v2.
            self.assertGreaterEqual(sys.getrefcount(x), 1)
            r = 0
            for i in x:
                r += i
                x = None
            return r

        self.assertEqual(foo(list(range(10))), 45)


class UniversalValueListTest(unittest.TestCase):
    def test_copy_repeat_slice_and_alias_owners(self):
        import weakref

        class Item:
            pass

        value = Item()
        reference = weakref.ref(value)
        items = [value, 3, -0.0, 1 << 80]
        repeated = items * 3
        copied = items.copy()
        repeated[1::4] = [4, 5, 6]
        self.assertEqual(repeated[1::4], [4, 5, 6])
        self.assertIs(repeated[0], value)
        self.assertIs(repeated[4], value)
        items += items
        items[::2] = items[1::2]
        del value, items, copied
        self.assertIsNotNone(reference())
        repeated.clear()
        self.assertIsNone(reference())

    def test_publish_before_reentrant_release(self):
        seen = []
        items = []

        class Watch:
            def __del__(self):
                seen.append(items[:])
                items.append('released')

        items.append(Watch())
        items[0] = 7
        self.assertEqual(seen, [[7]])
        self.assertEqual(items, [7, 'released'])
        items[:] = [Watch()]
        items[:] = [1.5, 9]
        self.assertEqual(seen[-1], [1.5, 9])
        self.assertEqual(items, [1.5, 9, 'released'])

    def test_iterator_mutation_and_self_extension(self):
        items = [1, 2.5, 3]
        iterator = iter(items)
        self.assertEqual(next(iterator), 1)
        items[1] = 4.5
        items.append(5)
        self.assertEqual(list(iterator), [4.5, 3, 5])
        items.extend(items)
        self.assertEqual(items, [1, 4.5, 3, 5] * 2)
        self.assertEqual(list(reversed(items)), [5, 3, 4.5, 1] * 2)

    def test_embedded_small_list_lifecycle(self):
        import gc

        # Exercise 0..4 embedded creation, growth past 4, clear+reuse,
        # sort with mutation, and freelist churn + GC clearing.
        for _ in range(100):
            xs = []
            for v in range(4):
                xs.append(v)
            self.assertEqual(xs, [0, 1, 2, 3])
            xs.append(4)
            self.assertEqual(xs, [0, 1, 2, 3, 4])

        # Clear embedded list and reuse inline slots
        ys = [1, 2, 3]
        ys.clear()
        self.assertEqual(ys, [])
        ys.extend([10, 20, 30, 40])
        self.assertEqual(ys, [10, 20, 30, 40])

        # Mutating an embedded list during sort must raise ValueError cleanly
        zs = [3, 1, 2]
        def bad_key(x):
            zs.append(x)
            return x
        with self.assertRaises(ValueError):
            zs.sort(key=bad_key)
        self.assertEqual(zs, [1, 2, 3])
        gc.collect()


if __name__ == "__main__":
    unittest.main()
