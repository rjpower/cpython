"""Regression tests for Iter 77C (Round-26 core object fixes)."""

import gc
import os
import signal
import time
import unittest
import weakref
from collections import OrderedDict
from test.support import import_helper


class ListSortGCTrackingTests(unittest.TestCase):
    """Opus R26-05a/b: GC during list.sort() / sorted() must not leave list untracked."""

    def test_sort_key_gc_preserves_tracking_and_collects_cycle(self):
        class Node:
            pass

        def make():
            lst = [Node() for _ in range(8)]
            for n in lst:
                n.owner = lst
            self.assertTrue(gc.is_tracked(lst))

            def key(n):
                gc.collect()
                return 0

            lst.sort(key=key)
            return gc.is_tracked(lst), weakref.ref(lst[0])

        was_enabled = gc.isenabled()
        gc.disable()
        try:
            tracked, ref = make()
            for _ in range(3):
                gc.collect()
            self.assertTrue(tracked)
            self.assertIsNone(ref())
        finally:
            if was_enabled:
                gc.enable()

    def test_sorted_lt_gen0_preserves_tracking_and_tuple_conversion(self):
        class Node:
            def __init__(self, v):
                self.v = v

            def __lt__(self, other):
                gc.collect(0)
                return self.v < other.v

        def make():
            out = sorted([Node(3), Node(1), Node(2), Node(0)])
            for n in out:
                n.owner = out
            return (gc.is_tracked(out), gc.is_tracked(out[:])), weakref.ref(out[0]), out

        was_enabled = gc.isenabled()
        gc.disable()
        try:
            (out_tracked, copy_tracked), ref, out = make()
            self.assertTrue(out_tracked)
            self.assertTrue(copy_tracked)
            t = tuple(out)
            self.assertTrue(gc.is_tracked(t))
            del t, out
            for _ in range(3):
                gc.collect()
            self.assertIsNone(ref())
        finally:
            if was_enabled:
                gc.enable()

    def test_sort_error_exit_after_gc_preserves_tracking(self):
        class Node:
            pass

        def make():
            lst = [Node() for _ in range(4)]
            for n in lst:
                n.owner = lst
            self.assertTrue(gc.is_tracked(lst))

            def bad_key(n):
                gc.collect()
                raise RuntimeError("boom")

            with self.assertRaisesRegex(RuntimeError, "boom"):
                lst.sort(key=bad_key)
            t = tuple(lst)
            return gc.is_tracked(lst), gc.is_tracked(t), weakref.ref(lst[0])

        was_enabled = gc.isenabled()
        gc.disable()
        try:
            lst_tracked, tup_tracked, ref = make()
            for _ in range(3):
                gc.collect()
            self.assertTrue(lst_tracked)
            self.assertTrue(tup_tracked)
            self.assertIsNone(ref())
        finally:
            if was_enabled:
                gc.enable()


class OrderedDictPopTests(unittest.TestCase):
    """Neon R26-02 + R25-11: OrderedDict.pop returns live value and never desyncs on OOM."""

    def test_pop_returns_mutated_value_on_eq_reentrancy(self):
        od = OrderedDict()

        class MutatingKey:
            def __init__(self, name):
                self.name = name
                self.calls = 0

            def __hash__(self):
                return 12345

            def __eq__(self, other):
                self.calls += 1
                if self.calls == 3:
                    od[k_orig] = "NEW_VAL"
                return isinstance(other, MutatingKey) and self.name == other.name

        k_orig = MutatingKey("a")
        k_lookup = MutatingKey("a")
        od[k_orig] = "OLD_VAL"
        k_orig.calls = 0
        k_lookup.calls = 0

        popped = od.pop(k_lookup)
        self.assertEqual(popped, "NEW_VAL")
        self.assertEqual(len(od), 0)
        self.assertEqual(k_orig.calls, 3)

    def test_pop_and_popitem_no_oom_desync(self):
        _testcapi = import_helper.import_module("_testcapi")
        if not hasattr(_testcapi, "set_nomemory"):
            self.skipTest("requires _testcapi.set_nomemory")

        big = 1 << 40

        def do_pop(od):
            return od.pop("a")

        def do_popitem(od):
            return od.popitem()

        for fn in (do_pop, do_popitem):
            fn(OrderedDict(a=big))
            for k in range(12):
                od = OrderedDict(a=big)
                oom = False
                val = None
                _testcapi.set_nomemory(k, k + 1)
                try:
                    val = fn(od)
                except MemoryError:
                    oom = True
                finally:
                    _testcapi.remove_mem_hooks()
                if not oom:
                    expected = big if fn is do_pop else ("a", big)
                    self.assertEqual(val, expected)
                self.assertEqual(len(od), len(list(od)))


class StructSeqConstructorTests(unittest.TestCase):
    """Opus R26-18a/b: structseq constructor uses PySequence_Fast semantics."""

    def test_non_iterable_error_message(self):
        for tp in (time.struct_time, os.stat_result):
            for arg in (5, 2**60, 1.5, None, object()):
                with self.assertRaises(TypeError) as cm:
                    tp(arg)
                self.assertEqual(str(cm.exception), "constructor requires a sequence")

    def test_len_and_length_hint_errors_propagate(self):
        class Seq:
            def __getitem__(self, i):
                if i >= 9:
                    raise IndexError
                return i

            def __len__(self):
                raise RuntimeError("len called")

        class It:
            def __init__(self):
                self.i = 0

            def __iter__(self):
                return self

            def __next__(self):
                if self.i >= 9:
                    raise StopIteration
                self.i += 1
                return self.i

            def __length_hint__(self):
                raise RuntimeError("hint called")

        for cls, msg in ((Seq, "len called"), (It, "hint called")):
            with self.assertRaisesRegex(RuntimeError, msg):
                time.struct_time(cls())

    def test_list_and_tuple_sequences_preserve_inline_values(self):
        vals = [2026, 12, 25, 10, 20, 30, 4, 359, 0]
        from_list = time.struct_time(vals)
        from_tuple = time.struct_time(tuple(vals))
        self.assertEqual(tuple(from_list), tuple(vals))
        self.assertEqual(tuple(from_tuple), tuple(vals))


class VectorcallDictTpCallTests(unittest.TestCase):
    """Opus R26-19: PyObject_VectorcallDict passes kwargs directly to tp_call."""

    def test_tpcall_receives_original_kwargs_and_non_string_keys(self):
        _testcapi = import_helper.import_module("_testcapi")
        f = _testcapi.meth_varargs_keywords

        kw = {"a": 1}
        res = _testcapi.pyobject_fastcalldict(f, (), kw)
        self.assertIs(res[2], kw)

        kw_non_str = {1: 2}
        res2 = _testcapi.pyobject_fastcalldict(f, (), kw_non_str)
        self.assertIs(res2[2], kw_non_str)
        self.assertEqual(res2[1:], ((), {1: 2}))

    def test_non_callable_with_non_string_kwargs_raises_not_callable(self):
        _testcapi = import_helper.import_module("_testcapi")
        with self.assertRaisesRegex(TypeError, "not callable"):
            _testcapi.pyobject_fastcalldict(42, (), {1: 2})


class WordPowModSignalsTests(unittest.TestCase):
    """Opus R26-23: pow(a, b, m) checks signals on the word-modulus path."""

    @unittest.skipUnless(
        hasattr(signal, "SIGALRM") and hasattr(signal, "setitimer"),
        "requires SIGALRM and setitimer",
    )
    def test_word_powmod_interrupted_by_signal(self):
        mod = 2**59 + 1
        cal_bits = 2 * 10**6

        class Alarm(Exception):
            pass

        def on_alarm(signum, frame):
            raise Alarm

        # Calibrate so uninterrupted pow() would take ~3 seconds.
        t0 = time.perf_counter()
        pow(3, 1 << cal_bits, mod)
        cal = max(time.perf_counter() - t0, 1e-4)
        exp = 1 << int(cal_bits * 3.0 / cal)

        old_handler = signal.signal(signal.SIGALRM, on_alarm)
        elapsed = None
        try:
            t0 = time.perf_counter()
            signal.setitimer(signal.ITIMER_REAL, 0.1)
            try:
                pow(3, exp, mod)
                for _ in range(1000):
                    pass
            except Alarm:
                elapsed = time.perf_counter() - t0
            finally:
                signal.setitimer(signal.ITIMER_REAL, 0)
        finally:
            signal.signal(signal.SIGALRM, old_handler)

        self.assertIsNotNone(elapsed, "SIGALRM never arrived")
        self.assertLess(elapsed, 1.5, f"pow() ignored signal for {elapsed:.2f}s")


if __name__ == "__main__":
    unittest.main()
