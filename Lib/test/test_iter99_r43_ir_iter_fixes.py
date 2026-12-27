"""Regression tests for PyJIT Iter 99 Round-43 IR, specialization, and iterator fixes.

Covers:
  - R43-N3 / R42-O4: Shared _PyValueIterCursor caching across list, deque,
    itertools (batched, dropwhile, islice, compress, filterfalse), builtins
    (all, any, filter), and math.sumprod.
  - R43-O3: GetAttr.GetSet __getattr__ fallback and AttributeError .name/.obj.
  - R43-O4: Operand preservation across framed Binary/Add dunder calls,
    NotImplemented reflection, Binary/Add.Generic Lookup, exception unwind,
    and >16 nesting depth when caller f_locals are mutated or deleted.
  - R43-O1 / R42-O13: _PyThreadStateImpl-owned pending_call_disables (no TLS
    heap leak across thread exits, all C_RETURN events preserved past 64).
  - R43-O5: math.log/log2/log10 on int subclasses must not invoke __float__.
  - R43-O6: itertools.groupby _grouper_next_value with re-entrant next(g).
"""

import collections
import gc
import itertools
import math
import os
import sys
import threading
import unittest


class NoNext:
    pass


class SwappingIter:
    def __init__(self, val=1):
        self.val = val

    def __iter__(self):
        return self

    def __next__(self):
        self.__class__ = NoNext
        return self.val


class TestValueIterCursor(unittest.TestCase):
    """R43-N3 + R42-O4 + whole-class audit (compress, sumprod)."""

    def _assert_attr_error_next(self, fn):
        with self.assertRaises(AttributeError) as cm:
            fn()
        self.assertEqual(str(cm.exception), "__next__")

    def test_list_and_sequence_consumers(self):
        self._assert_attr_error_next(lambda: list(SwappingIter()))
        self._assert_attr_error_next(lambda: [].extend(SwappingIter()))
        self._assert_attr_error_next(lambda: sorted(SwappingIter()))
        self._assert_attr_error_next(lambda: ",".join(SwappingIter("a")))
        self._assert_attr_error_next(lambda: b",".join(SwappingIter(b"a")))
        self._assert_attr_error_next(lambda: bytearray(b",").join(SwappingIter(b"a")))
        self._assert_attr_error_next(lambda: [*SwappingIter()])

    def test_deque_consumers(self):
        self._assert_attr_error_next(lambda: collections.deque(SwappingIter()))
        self._assert_attr_error_next(lambda: collections.deque(SwappingIter(), maxlen=0))
        self._assert_attr_error_next(lambda: collections.deque().extend(SwappingIter()))
        self._assert_attr_error_next(lambda: collections.deque().extendleft(SwappingIter()))

    def test_itertools_consumers(self):
        self._assert_attr_error_next(lambda: list(itertools.batched(SwappingIter(), 2)))
        self._assert_attr_error_next(
            lambda: list(itertools.dropwhile(lambda x: True, SwappingIter()))
        )
        self._assert_attr_error_next(lambda: list(itertools.islice(SwappingIter(), 2, 5)))
        self._assert_attr_error_next(
            lambda: list(itertools.filterfalse(lambda x: True, SwappingIter()))
        )
        # Whole-class catch: itertools.compress caches both data and selectors iternext.
        self._assert_attr_error_next(
            lambda: list(itertools.compress(SwappingIter(1), itertools.repeat(0)))
        )
        self._assert_attr_error_next(
            lambda: list(itertools.compress(itertools.repeat(1), SwappingIter(0)))
        )

    def test_builtin_and_math_consumers(self):
        self._assert_attr_error_next(lambda: all(SwappingIter(1)))
        self._assert_attr_error_next(lambda: any(SwappingIter(0)))
        self._assert_attr_error_next(lambda: next(filter(None, SwappingIter(0))))
        # Whole-class catch: math.sumprod unified onto _PyValueIterCursor.
        self._assert_attr_error_next(lambda: math.sumprod(SwappingIter(1), [1, 2]))
        self._assert_attr_error_next(lambda: math.sumprod([1, 2], SwappingIter(1)))


class TestAttrGetSetFidelity(unittest.TestCase):
    """R43-O3: GetAttr.GetSet must respect __getattr__ and set .name/.obj."""

    def test_getset_respects_getattr(self):
        def dummy(self):
            pass

        class PropSub(property):
            def __getattr__(self, name):
                return f"fallback:{name}"

        def get_name_sub(p):
            return p.__name__

        p_ok = PropSub(dummy)
        p_fail = PropSub()
        for _ in range(30):
            self.assertEqual(get_name_sub(p_ok), "dummy")
        self.assertEqual(get_name_sub(p_fail), "fallback:__name__")

    def test_getset_attaches_attribute_error_context(self):
        def dummy(self):
            pass

        def get_name_plain(p):
            return p.__name__

        pp_ok = property(dummy)
        pp_fail = property()
        for _ in range(30):
            self.assertEqual(get_name_plain(pp_ok), "dummy")

        with self.assertRaises(AttributeError) as cm:
            get_name_plain(pp_fail)
        self.assertEqual(cm.exception.name, "__name__")
        self.assertIs(cm.exception.obj, pp_fail)

    def test_getset_alias_uses_lookup_name(self):
        def dummy(self):
            pass

        class AliasProp(property):
            alias_name = property.__dict__["__name__"]

        def get_alias(p):
            return p.alias_name

        p_ok = AliasProp(dummy)
        p_fail = AliasProp()
        for _ in range(30):
            self.assertEqual(get_alias(p_ok), "dummy")

        with self.assertRaises(AttributeError) as cm:
            get_alias(p_fail)
        self.assertEqual(cm.exception.name, "alias_name")
        self.assertIs(cm.exception.obj, p_fail)

    def test_getset_dynamic_getattr_added_after_warmup(self):
        def dummy(self):
            pass

        class DynProp(property):
            pass

        def get_name(p):
            return p.__name__

        p_ok = DynProp(dummy)
        p_fail = DynProp()
        for _ in range(30):
            self.assertEqual(get_name(p_ok), "dummy")

        DynProp.__getattr__ = lambda self, name: f"dyn:{name}"
        self.assertEqual(get_name(p_fail), "dyn:__name__")


class TestBinaryReturnedOperandPreservation(unittest.TestCase):
    """R43-O4: Binary/Add framed & generic calls preserve pre-call local operands."""

    def test_binary_sub_mutated_locals(self):
        flag = False
        mode = 1

        class L:
            def __sub__(self, other):
                if not flag:
                    return 42
                fl = sys._getframe(1).f_locals
                if mode == 1:
                    fl["a"] = 100
                    fl["b"] = 10.5
                elif mode == 2:
                    fl["a"] = 100
                elif mode == 3:
                    fl["a"] = None
                    fl["b"] = "mutated"
                return NotImplemented

        def f_sub():
            a = L()
            b = 10
            r = a - b
            return r, a, b

        for _ in range(60):
            self.assertEqual(f_sub()[0], 42)

        flag = True
        for m in (1, 2, 3):
            mode = m
            with self.assertRaises(TypeError) as cm:
                f_sub()
            self.assertEqual(
                str(cm.exception),
                "unsupported operand type(s) for -: 'L' and 'int'",
            )

    def test_add_mutated_and_deleted_locals(self):
        flag = False
        delete_locals = False

        class A:
            def __add__(self, other):
                if not flag:
                    return 99
                fl = sys._getframe(1).f_locals
                if delete_locals:
                    fl["x"] = None
                    fl["y"] = "mutated"
                else:
                    fl["x"] = 100
                    fl["y"] = 2.5
                return NotImplemented

        def f_add():
            x = A()
            y = 7
            return x + y

        for _ in range(60):
            self.assertEqual(f_add(), 99)

        flag = True
        for delete_locals in (False, True):
            with self.assertRaises(TypeError) as cm:
                f_add()
            self.assertEqual(
                str(cm.exception),
                "unsupported operand type(s) for +: 'A' and 'int'",
            )

    def test_inplace_sub_mutated_locals(self):
        flag = False

        class ISub:
            def __sub__(self, other):
                if not flag:
                    return self
                fl = sys._getframe(1).f_locals
                fl["a"] = 50
                fl["b"] = 0.5
                return NotImplemented

        def f_isub():
            a = ISub()
            b = 3
            a -= b
            return a

        for _ in range(60):
            self.assertIsInstance(f_isub(), ISub)

        flag = True
        with self.assertRaises(TypeError) as cm:
            f_isub()
        self.assertEqual(
            str(cm.exception),
            "unsupported operand type(s) for -=: 'ISub' and 'int'",
        )

    def test_del_ordering_on_lookup_and_pymethod(self):
        events = []
        flag = False

        class Tracked:
            def __del__(self):
                events.append("del")

            def __sub__(self, other):
                if not flag:
                    return 1
                fl = sys._getframe(1).f_locals
                fl["a"] = 100
                fl["b"] = 2.5
                return NotImplemented

        def f_cold():
            a = Tracked()
            b = 10
            return a - b

        def f_warm():
            a = Tracked()
            b = 10
            return a - b

        # Cold (unspecialized Binary.Generic ^Lookup) path
        flag = True
        events.clear()
        with self.assertRaises(TypeError) as cm:
            f_cold()
        self.assertEqual(
            str(cm.exception),
            "unsupported operand type(s) for -: 'Tracked' and 'int'",
        )
        self.assertEqual(events, ["del"])

        # Warm (specialized Binary.PyMethod) path
        flag = False
        for _ in range(60):
            self.assertEqual(f_warm(), 1)
        events.clear()
        flag = True
        with self.assertRaises(TypeError) as cm:
            f_warm()
        self.assertEqual(
            str(cm.exception),
            "unsupported operand type(s) for -: 'Tracked' and 'int'",
        )
        self.assertEqual(events, ["del"])

    def test_del_runs_on_non_notimplemented_after_local_mutation(self):
        events = []
        flag = False

        class MutatingDone:
            def __del__(self):
                events.append("del")

            def __sub__(self, other):
                if flag:
                    fl = sys._getframe(1).f_locals
                    fl["a"] = 100
                return 42

        def f_done():
            a = MutatingDone()
            b = 1
            res = a - b
            events.append(("after", res, type(a).__name__))
            return res

        for _ in range(60):
            events.clear()
            self.assertEqual(f_done(), 42)
            # Without mutation, a is still alive at `events.append` and dies on return.
            self.assertEqual(events, [("after", 42, "MutatingDone"), "del"])

        events.clear()
        flag = True
        self.assertEqual(f_done(), 42)
        # With mutation of `a` inside __sub__, `a` is now an int and the old
        # MutatingDone instance must be finalized (never leaked in saved state).
        self.assertEqual(len(events), 2)
        self.assertIn(("after", 42, "int"), events)
        self.assertIn("del", events)

    def test_exception_unwind_drops_saved_operands(self):
        events = []
        flag = False

        class RaisingL:
            def __del__(self):
                events.append("del")

            def __sub__(self, other):
                if not flag:
                    return 7
                fl = sys._getframe(1).f_locals
                fl["a"] = 100
                raise ValueError("boom")

        def f_raise():
            a = RaisingL()
            b = 10
            return a - b

        for _ in range(60):
            self.assertEqual(f_raise(), 7)

        events.clear()
        flag = True
        with self.assertRaisesRegex(ValueError, "boom"):
            f_raise()
        # Deterministic cleanup on unwind: no leaked ref in tstate->binary_saved
        self.assertEqual(events, ["del"])

    def test_deep_nested_local_binary_past_inline_cap(self):
        flag = False

        class DeepL:
            def __init__(self, depth):
                self.depth = depth

            def __sub__(self, other):
                if not flag:
                    return self.depth
                if self.depth > 0:
                    return step(self.depth - 1)
                fl = sys._getframe(1).f_locals
                fl["a"] = 100
                fl["b"] = 1.5
                return NotImplemented

        def step(d):
            a = DeepL(d)
            b = 10
            return a - b

        for _ in range(60):
            self.assertEqual(step(0), 0)

        flag = True
        # Depth 24 exceeds _Py_BINARY_SAVED_INLINE_CAP (16)
        with self.assertRaises(TypeError) as cm:
            step(24)
        self.assertEqual(
            str(cm.exception),
            "unsupported operand type(s) for -: 'DeepL' and 'int'",
        )


class TestMonitoringPendingCallDisables(unittest.TestCase):
    """R43-O1 + R42-O13: _PyThreadStateImpl-owned pending_call_disables."""

    def test_creturn_preserved_past_64(self):
        mon = sys.monitoring
        events = mon.events
        tool_id = 4
        n = 100

        ns = {}
        for i in range(n):
            exec(f"def f{i}(x): return next(map(f{i + 1}, (0,)))", ns)
        exec(f"def f{n}(x): return 0", ns)

        hits = 0

        def on_call(code, off, fn, arg):
            return mon.DISABLE

        def on_ret(code, off, fn, arg):
            nonlocal hits
            hits += fn is next

        mon.use_tool_id(tool_id, "test_iter99_r42_b13")
        try:
            mon.register_callback(tool_id, events.CALL, on_call)
            mon.register_callback(tool_id, events.C_RETURN, on_ret)
            mon.set_events(tool_id, events.CALL)
            ns["f0"](0)
        finally:
            mon.set_events(tool_id, 0)
            mon.free_tool_id(tool_id)

        self.assertEqual(hits, n)

    @unittest.skipUnless(os.path.exists("/proc/self/status"), "requires /proc/self/status")
    def test_no_tls_heap_leak_across_threads(self):
        def current_rss_kib():
            with open("/proc/self/status", "r") as f:
                for line in f:
                    if line.startswith("VmRSS:"):
                        return int(line.split()[1])
            self.fail("VmRSS not found")

        mon = sys.monitoring
        events = mon.events
        tool_id = 4
        n = 90
        ns = {"stop": lambda x: (mon.set_events(tool_id, 0), 0)[1]}
        ns[f"f{n}"] = ns["stop"]
        for i in range(n):
            exec(f"def f{i}(x): return max(map(f{i + 1}, (0,)))", ns)

        def work():
            mon.restart_events()
            mon.set_events(tool_id, events.CALL)
            ns["f0"](0)

        def run_threads(count):
            for _ in range(count):
                t = threading.Thread(target=work)
                t.start()
                t.join()

        mon.use_tool_id(tool_id, "test_iter99_r43_b01")
        try:
            mon.register_callback(tool_id, events.CALL, lambda *a: mon.DISABLE)
            # Warm up run_threads(), f0..fN, and threading.Thread machinery
            # past all JIT/trace compilation thresholds (~1024 calls) before
            # measuring steady-state RSS across 1000 threads.  An unfreed heap
            # buffer leaks ~4+ KiB/thread (>4000 KiB over 1000 threads).
            run_threads(1300)
            gc.collect()
            rss_before = current_rss_kib()

            run_threads(1000)
            gc.collect()
            rss_after = current_rss_kib()
        finally:
            mon.set_events(tool_id, 0)
            mon.free_tool_id(tool_id)

        delta_kib = rss_after - rss_before
        self.assertLess(delta_kib, 2048, f"RSS grew by {delta_kib} KiB over 1000 threads")


class TestMathLogIntSubclass(unittest.TestCase):
    """R43-O5: math.log/log2/log10 must not call __float__ on int subclasses."""

    def test_log_variants_ignore_int_subclass_float(self):
        class I(int):
            def __float__(self):
                return 100.0

        class NegFloat(int):
            def __float__(self):
                return -1.0

        class Bad(int):
            def __float__(self):
                raise RuntimeError("__float__ must not be called")

        self.assertEqual(math.log2(I(8)), 3.0)
        self.assertEqual(math.log(I(8)), math.log(8))
        self.assertEqual(math.log(I(8), I(2)), 3.0)
        self.assertEqual(math.log10(I(1000)), math.log10(1000))
        self.assertEqual(math.log2(NegFloat(8)), 3.0)
        self.assertEqual(math.log2(Bad(8)), 3.0)
        self.assertAlmostEqual(math.log2(Bad(1 << 2000)), 2000.0)
        # math.sqrt must still call __float__
        self.assertEqual(math.sqrt(I(4)), 10.0)


class TestGroupbyReentrantNext(unittest.TestCase):
    """R43-O6: itertools.groupby re-entrant next(g) must not drop items."""

    def test_reentrant_next_preserves_item(self):
        reenter = False

        def key(x):
            nonlocal reenter
            if reenter:
                reenter = False
                next(g)
            return x[0]

        g = itertools.groupby(["a1", "a2", "b1", "c1"], key)
        _, grp = next(g)
        self.assertEqual(next(grp), "a1")
        reenter = True
        first = list(grp)
        rest = [(k, list(v)) for k, v in g]

        self.assertEqual(first, ["a2"])
        self.assertEqual(rest, [("c", ["c1"])])


if __name__ == "__main__":
    unittest.main()
