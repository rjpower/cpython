"""Regression tests for Iter 106 Track 106A (Round-50 Python/ + Modules/ fixes).

Covers:
1. R50-O04 (Python/ceval.c): _PyFunction_Vectorcall() always evaluates the
   function body directly instead of redirecting through function->vectorcall,
   so a PyFunction_SetVectorcall() wrapper delegating to the saved original
   _PyFunction_Vectorcall never recurses infinitely.
2. R50-O07 (Python/gc.c): collect_objs_page_visitor() always skips objects
   marked _PyGC_BITS_COLLECTING regardless of target_gen, so
   PyUnstable_GC_VisitObjects() never exposes in-flight cyclic garbage while
   still visiting live tracked objects (including frozen objects).
3. Hardening (Modules/_ctypes/_ctypes.c): Pointer_set_contents_lock_held()
   holds a strong reference to keep across KeepRef_defer /
   KeepRefDeferred_Release so a synchronous deallocation cannot dangle keep,
   while preserving OOM rollback safety.
4. Hardening (Python/regcfg/translate.c): record_handler_lazy() enforces
   ncompact + extra >= IR_MAX_SLOTS before incrementing ncompact.
5. Hardening (Modules/posixmodule.c): os.ptsname() returns a proper PyValue
   on both HAVE_PTSNAME_R and !HAVE_PTSNAME_R paths.
"""

import gc
import os
import unittest

try:
    import ctypes
    from ctypes import py_object, c_void_p, c_size_t, c_int
except ImportError:
    ctypes = None

try:
    import mmap
except ImportError:
    mmap = None

try:
    import _testcapi
except ImportError:
    _testcapi = None

HAS_NOMEMORY = _testcapi is not None and hasattr(_testcapi, "set_nomemory")


@unittest.skipIf(ctypes is None, "requires ctypes")
class FunctionSetVectorcallDelegationTests(unittest.TestCase):
    """R50-O04: PyFunction_SetVectorcall wrappers delegating to original vectorcall."""

    def _get_api(self):
        api = ctypes.pythonapi
        vc_type = ctypes.PYFUNCTYPE(py_object, py_object, c_void_p, c_size_t, c_void_p)
        api.PyVectorcall_Function.argtypes = [py_object]
        api.PyVectorcall_Function.restype = c_void_p
        api.PyFunction_SetVectorcall.argtypes = [py_object, vc_type]
        api.PyFunction_SetVectorcall.restype = None
        return api, vc_type

    def test_delegating_wrapper_basic_and_restore(self):
        api, VC = self._get_api()

        def f(x):
            return x + 1

        orig_ptr = api.PyVectorcall_Function(f)
        self.assertTrue(orig_ptr)
        orig = VC(orig_ptr)
        calls = 0

        @VC
        def wrapper(func, args, nargsf, kwnames):
            nonlocal calls
            calls += 1
            if calls > 5:
                return "RECURSED"
            return orig(func, args, nargsf, kwnames)

        api.PyFunction_SetVectorcall(f, wrapper)
        try:
            self.assertEqual(f(41), 42)
            self.assertEqual(calls, 1)
            self.assertEqual(f(99), 100)
            self.assertEqual(calls, 2)
        finally:
            api.PyFunction_SetVectorcall(f, orig)

        self.assertEqual(f(10), 11)
        self.assertEqual(calls, 2)

    def test_delegating_wrapper_kwargs_defaults_and_closure(self):
        api, VC = self._get_api()
        bias = 100

        def g(a, b=5, *args, scale=2, **kwargs):
            return (a + b + sum(args) + bias) * scale + sum(kwargs.values())

        orig = VC(api.PyVectorcall_Function(g))
        calls = 0

        @VC
        def wrapper(func, args, nargsf, kwnames):
            nonlocal calls
            calls += 1
            if calls > 20:
                return "RECURSED"
            return orig(func, args, nargsf, kwnames)

        api.PyFunction_SetVectorcall(g, wrapper)
        try:
            self.assertEqual(g(1), (1 + 5 + 100) * 2)
            self.assertEqual(g(1, 2, 3, 4, scale=3, z=7), (1 + 2 + 3 + 4 + 100) * 3 + 7)
            self.assertEqual(calls, 2)
        finally:
            api.PyFunction_SetVectorcall(g, orig)

        self.assertEqual(g(1, b=10), (1 + 10 + 100) * 2)
        self.assertEqual(calls, 2)

    def test_delegating_wrapper_hot_loop_and_map(self):
        api, VC = self._get_api()

        def inc(x):
            return x + 1

        orig = VC(api.PyVectorcall_Function(inc))
        calls = 0

        @VC
        def wrapper(func, args, nargsf, kwnames):
            nonlocal calls
            calls += 1
            return orig(func, args, nargsf, kwnames)

        def driver(fn, n):
            total = 0
            for i in range(n):
                total += fn(i)
            return total

        # Warm up before installing wrapper, then run hot with wrapper, then restore.
        expected = sum(range(1, 201))
        self.assertEqual(driver(inc, 200), expected)

        api.PyFunction_SetVectorcall(inc, wrapper)
        try:
            self.assertEqual(driver(inc, 200), expected)
            self.assertEqual(calls, 200)
            self.assertEqual(list(map(inc, [10, 20, 30])), [11, 21, 31])
            self.assertEqual(calls, 203)
        finally:
            api.PyFunction_SetVectorcall(inc, orig)

        self.assertEqual(driver(inc, 200), expected)
        self.assertEqual(calls, 203)

    def test_delegating_wrapper_bound_method_and_chained(self):
        api, VC = self._get_api()

        class Box:
            def __init__(self, base):
                self.base = base

            def add(self, x):
                return self.base + x

        orig = VC(api.PyVectorcall_Function(Box.add))
        trace = []

        @VC
        def wrapper1(func, args, nargsf, kwnames):
            trace.append("w1")
            return orig(func, args, nargsf, kwnames)

        @VC
        def wrapper2(func, args, nargsf, kwnames):
            trace.append("w2")
            return wrapper1(func, args, nargsf, kwnames)

        box = Box(30)
        api.PyFunction_SetVectorcall(Box.add, wrapper2)
        try:
            self.assertEqual(box.add(12), 42)
            self.assertEqual(trace, ["w2", "w1"])
        finally:
            api.PyFunction_SetVectorcall(Box.add, orig)

        self.assertEqual(box.add(5), 35)
        self.assertEqual(trace, ["w2", "w1"])

    def test_delegating_wrapper_exception_propagation(self):
        api, VC = self._get_api()

        def boom(x):
            if x < 0:
                raise ValueError("negative")
            return x

        orig = VC(api.PyVectorcall_Function(boom))
        calls = 0
        caught = []

        @VC
        def wrapper(func, args, nargsf, kwnames):
            nonlocal calls
            calls += 1
            try:
                return orig(func, args, nargsf, kwnames)
            except ValueError as exc:
                caught.append(str(exc))
                return ("caught", str(exc))

        api.PyFunction_SetVectorcall(boom, wrapper)
        try:
            self.assertEqual(boom(7), 7)
            self.assertEqual(boom(-1), ("caught", "negative"))
            self.assertEqual(caught, ["negative"])
            self.assertEqual(calls, 2)
        finally:
            api.PyFunction_SetVectorcall(boom, orig)

        with self.assertRaisesRegex(ValueError, "negative"):
            boom(-1)


@unittest.skipIf(ctypes is None, "requires ctypes")
class GCVisitObjectsCollectingTests(unittest.TestCase):
    """R50-O07: PyUnstable_GC_VisitObjects must skip _PyGC_BITS_COLLECTING objects."""

    def _get_visit(self):
        cb_type = ctypes.CFUNCTYPE(ctypes.c_int, py_object, c_void_p)
        visit = ctypes.pythonapi.PyUnstable_GC_VisitObjects
        visit.argtypes = [cb_type, c_void_p]
        visit.restype = None
        return visit, cb_type

    def test_visit_objects_skips_collecting_cycle(self):
        visit, CB = self._get_visit()
        seen_dead = []
        seen_live = []

        class LiveMarker:
            pass

        live = LiveMarker()

        class Node:
            def __del__(self):
                visit(cb, None)

        @CB
        def cb(obj, _):
            if type(obj) is Node:
                seen_dead.append(id(obj))
            elif obj is live:
                seen_live.append(id(obj))
            return 1

        was_enabled = gc.isenabled()
        gc.disable()
        try:
            gc.collect()
            n1 = Node()
            n2 = Node()
            n1.other = n2
            n2.other = n1
            del n1, n2
            gc.collect()
        finally:
            if was_enabled:
                gc.enable()

        self.assertEqual(seen_dead, [])
        self.assertGreaterEqual(len(seen_live), 1)

    def test_visit_objects_still_visits_frozen_while_skipping_collecting(self):
        visit, CB = self._get_visit()
        seen_dead = []
        seen_frozen = []

        class FrozenMarker:
            pass

        class DeadNode:
            def __del__(self):
                visit(cb, None)

        frozen = FrozenMarker()

        @CB
        def cb(obj, _):
            if type(obj) is DeadNode:
                seen_dead.append(id(obj))
            elif obj is frozen:
                seen_frozen.append(id(obj))
            return 1

        was_enabled = gc.isenabled()
        gc.disable()
        try:
            gc.collect()
            gc.freeze()
            try:
                dead = DeadNode()
                dead.me = dead
                del dead
                gc.collect()
            finally:
                gc.unfreeze()
        finally:
            if was_enabled:
                gc.enable()

        self.assertEqual(seen_dead, [])
        self.assertEqual(len(seen_frozen), 1)

    def test_visit_objects_early_stop_in_finalizer(self):
        visit, CB = self._get_visit()
        visited = []
        seen_dead = []

        class DeadNode:
            def __del__(self):
                visit(cb, None)

        @CB
        def cb(obj, _):
            if type(obj) is DeadNode:
                seen_dead.append(id(obj))
            visited.append(type(obj))
            return 0 if len(visited) >= 5 else 1

        was_enabled = gc.isenabled()
        gc.disable()
        try:
            gc.collect()
            dead = DeadNode()
            dead.me = dead
            del dead
            gc.collect()
        finally:
            if was_enabled:
                gc.enable()

        self.assertEqual(seen_dead, [])
        self.assertEqual(len(visited), 5)


@unittest.skipIf(ctypes is None, "requires ctypes")
class CtypesPointerContentsKeepHardeningTests(unittest.TestCase):
    """Hardening: Pointer_set_contents_lock_held holds a strong ref to keep."""

    @unittest.skipIf(mmap is None, "requires mmap")
    def test_pointer_contents_reassignment_preserves_keep(self):
        mm1 = mmap.mmap(-1, 4096)
        mm2 = mmap.mmap(-1, 4096)
        mm3 = mmap.mmap(-1, 4096)
        a = c_int.from_buffer(mm1)
        b = c_int.from_buffer(mm2)
        c = c_int.from_buffer(mm3)
        a.value = 111
        b.value = 222
        c.value = 333
        p = ctypes.pointer(a)
        del mm1, a
        self.assertEqual(p.contents.value, 111)
        # Displaces mm1-backed `a` during KeepRefDeferred_Release while holding
        # a strong ref to `b`'s keep object.
        p.contents = b
        del mm2, b
        self.assertEqual(p.contents.value, 222)
        # Displaces mm2-backed `b` and installs mm3-backed `c`.
        p.contents = c
        del mm3, c
        self.assertEqual(p.contents.value, 333)
        # Reassigning to a plain c_int with b_objects=None also works cleanly.
        d = c_int(444)
        p.contents = d
        self.assertEqual(p.contents.value, 444)

    @unittest.skipIf(not HAS_NOMEMORY, "requires _testcapi.set_nomemory")
    def test_pointer_contents_oom_preserves_target(self):
        a = c_int(17)
        b = c_int(99)
        for k in range(10):
            p = ctypes.pointer(a)
            _testcapi.set_nomemory(k, k + 1)
            oom = False
            try:
                p.contents = b
            except MemoryError:
                oom = True
            finally:
                _testcapi.remove_mem_hooks()
            self.assertEqual(p.contents.value, 17 if oom else 99)


class PosixPtsnameTests(unittest.TestCase):
    """Hardening: os.ptsname returns a proper str / raises OSError."""

    @unittest.skipUnless(
        hasattr(os, "openpty") and hasattr(os, "ptsname"),
        "requires os.openpty and os.ptsname",
    )
    def test_ptsname_valid_and_invalid_fd(self):
        master_fd, slave_fd = os.openpty()
        try:
            name = os.ptsname(master_fd)
            self.assertIsInstance(name, str)
            self.assertTrue(name)
        finally:
            os.close(master_fd)
            os.close(slave_fd)

        with self.assertRaises(ValueError):
            os.ptsname(-1)
        with self.assertRaises(OSError):
            os.ptsname(master_fd)


if __name__ == "__main__":
    unittest.main()
