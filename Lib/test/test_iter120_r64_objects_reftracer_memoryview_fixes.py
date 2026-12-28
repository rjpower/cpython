"""Regression tests for Iter 120A (Round-64 Opus Bugs 3 & 4 + set ASCII perf)."""

import ctypes
import gc
import os
import shutil
import subprocess
import sysconfig
import tempfile
import time
import unittest
from test import support


_REFTRACER_HELPER_C = r"""
#include <stdint.h>

#define LOG_CAP 65536

static uintptr_t target = 0;
static int target_creates = 0;
static int target_destroys = 0;

static int log_enabled = 0;
static int log_len = 0;
static uintptr_t log_addrs[LOG_CAP];
static int log_events[LOG_CAP];

void rt_reset(uintptr_t t) {
    target = t;
    target_creates = 0;
    target_destroys = 0;
}

int rt_creates(void) { return target_creates; }
int rt_destroys(void) { return target_destroys; }

void rt_log_reset(void) {
    log_len = 0;
    log_enabled = 1;
}

void rt_log_stop(void) {
    log_enabled = 0;
}

int rt_log_count(uintptr_t addr, int event) {
    int n = 0;
    for (int i = 0; i < log_len; i++) {
        if (log_addrs[i] == addr && log_events[i] == event) {
            n++;
        }
    }
    return n;
}

int rt_cb(void *obj, int event, void *data) {
    (void)data;
    uintptr_t addr = (uintptr_t)obj;
    if (target != 0 && addr == target) {
        if (event == 0) {
            target_creates++;
        }
        else if (event == 1) {
            target_destroys++;
        }
    }
    if (log_enabled && log_len < LOG_CAP) {
        log_addrs[log_len] = addr;
        log_events[log_len] = event;
        log_len++;
    }
    return 0;
}

void *rt_cb_ptr(void) { return (void *)rt_cb; }
"""


def _find_cc():
    cc = sysconfig.get_config_var("CC")
    if cc:
        exe = cc.split()[0]
        if shutil.which(exe):
            return exe
    for cand in ("cc", "gcc", "clang"):
        if shutil.which(cand):
            return cand
    return None


_requires_refcounting = getattr(support, "requires_refcounting", lambda obj: obj)


@_requires_refcounting
class TestRefTracerDestroyPairing(unittest.TestCase):
    """Opus R64 Bug 3: PyRefTracer_DESTROY must fire 1:1 with actual deaths."""

    @classmethod
    def setUpClass(cls):
        cc = _find_cc()
        if cc is None:
            raise unittest.SkipTest("C compiler not available")
        cls._tmpdir = tempfile.TemporaryDirectory()
        c_path = os.path.join(cls._tmpdir.name, "reftracer_helper.c")
        so_path = os.path.join(cls._tmpdir.name, "reftracer_helper.so")
        with open(c_path, "w", encoding="utf-8") as f:
            f.write(_REFTRACER_HELPER_C)
        res = subprocess.run(
            [cc, "-shared", "-fPIC", "-O2", c_path, "-o", so_path],
            capture_output=True,
            text=True,
        )
        if res.returncode != 0:
            cls._tmpdir.cleanup()
            raise unittest.SkipTest(f"Failed to build helper: {res.stderr}")
        so = ctypes.CDLL(so_path)
        so.rt_reset.argtypes = [ctypes.c_size_t]
        so.rt_creates.restype = ctypes.c_int
        so.rt_destroys.restype = ctypes.c_int
        so.rt_log_reset.argtypes = []
        so.rt_log_stop.argtypes = []
        so.rt_log_count.argtypes = [ctypes.c_size_t, ctypes.c_int]
        so.rt_log_count.restype = ctypes.c_int
        so.rt_cb_ptr.restype = ctypes.c_void_p
        cls._so = so

        api = ctypes.pythonapi
        api.PyRefTracer_SetTracer.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        api.PyRefTracer_SetTracer.restype = ctypes.c_int
        api.PyRefTracer_GetTracer.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
        api.PyRefTracer_GetTracer.restype = ctypes.c_void_p
        cls._api = api

    @classmethod
    def tearDownClass(cls):
        if hasattr(cls, "_tmpdir"):
            cls._tmpdir.cleanup()

    def _with_tracer(self, fn):
        prev_data = ctypes.c_void_p()
        prev_cb = self._api.PyRefTracer_GetTracer(ctypes.byref(prev_data))
        self.assertEqual(
            self._api.PyRefTracer_SetTracer(self._so.rt_cb_ptr(), None), 0
        )
        try:
            return fn()
        finally:
            self._so.rt_log_stop()
            self._api.PyRefTracer_SetTracer(prev_cb, prev_data)

    def test_gc_and_nongc_del_single_destroy(self):
        class GCDel:
            def __del__(self):
                pass

        class NonGCDel:
            __slots__ = ()

            def __del__(self):
                pass

        for cls in (GCDel, NonGCDel):
            with self.subTest(cls=cls.__name__):
                obj = cls()
                oid = id(obj)
                self._so.rt_reset(oid)

                def run():
                    nonlocal obj
                    del obj
                    gc.collect()

                self._with_tracer(run)
                self.assertEqual(self._so.rt_destroys(), 1)

    def test_create_destroy_pairing_gc_and_nongc(self):
        class GCDel:
            def __del__(self):
                pass

        class NonGCDel:
            __slots__ = ()

            def __del__(self):
                pass

        for cls in (GCDel, NonGCDel):
            with self.subTest(cls=cls.__name__):
                oid = None
                self._so.rt_reset(0)
                self._so.rt_log_reset()

                def run():
                    nonlocal oid
                    obj = cls()
                    oid = id(obj)
                    del obj

                self._with_tracer(run)
                # Ensure finalizer queue drained while tracer was installed
                creates = self._so.rt_log_count(oid, 0)
                destroys = self._so.rt_log_count(oid, 1)
                self.assertEqual(creates, 1)
                self.assertEqual(destroys, 1)

    def test_resurrecting_del_gc_and_nongc(self):
        saved = []

        class ResurrectGC:
            def __del__(self):
                if not saved:
                    saved.append(self)

        class ResurrectNonGC:
            __slots__ = ()

            def __del__(self):
                if not saved:
                    saved.append(self)

        for cls in (ResurrectGC, ResurrectNonGC):
            with self.subTest(cls=cls.__name__):
                saved.clear()
                obj = cls()
                oid = id(obj)
                self._so.rt_reset(oid)

                def run():
                    nonlocal obj
                    del obj
                    gc.collect()
                    # First death fired DESTROY once, then __del__ resurrected.
                    d_after_resurrect = self._so.rt_destroys()
                    saved.clear()
                    gc.collect()
                    d_final = self._so.rt_destroys()
                    return d_after_resurrect, d_final

                d1, d2 = self._with_tracer(run)
                self.assertEqual(d1, 1)
                self.assertEqual(d2, 2)

    def test_gc_cycle_with_del_broken_by_gc(self):
        class CycleNode:
            def __del__(self):
                pass

        gc.collect()
        a = CycleNode()
        b = CycleNode()
        a.peer = b
        b.peer = a
        aid = id(a)
        self._so.rt_reset(aid)

        def run():
            nonlocal a, b
            del a, b
            gc.collect()

        self._with_tracer(run)
        self.assertEqual(self._so.rt_destroys(), 1)

    def test_gc_cycle_where_del_breaks_cycle_itself(self):
        """Cyclic-GC PushFinalize entry whose __del__ breaks the cycle must
        still emit DESTROY once when release_finalized drops the last ref."""
        class SelfBreakingCycle:
            def __del__(self):
                self.peer = None

        gc.collect()
        a = SelfBreakingCycle()
        b = SelfBreakingCycle()
        a.peer = b
        b.peer = a
        aid = id(a)
        bid = id(b)
        self._so.rt_reset(0)
        self._so.rt_log_reset()

        def run():
            nonlocal a, b
            del a, b
            gc.collect()

        self._with_tracer(run)
        self.assertEqual(self._so.rt_log_count(aid, 1), 1)
        self.assertEqual(self._so.rt_log_count(bid, 1), 1)

    def test_generator_with_finally_single_destroy(self):
        closed = []

        def gen():
            try:
                yield 1
            finally:
                closed.append(True)

        g = gen()
        self.assertEqual(next(g), 1)
        gid = id(g)
        self._so.rt_reset(gid)

        def run():
            nonlocal g
            del g
            gc.collect()

        self._with_tracer(run)
        self.assertEqual(closed, [True])
        self.assertEqual(self._so.rt_destroys(), 1)

    def test_jit_loop_del_single_destroy(self):
        class LoopDel:
            def __del__(self):
                pass

        def make_and_drop(n, seen):
            for _ in range(n):
                x = LoopDel()
                seen.add(id(x))
                del x

        # Warm up before tracing
        make_and_drop(200, set())
        gc.collect()

        seen = set()
        self._so.rt_reset(0)
        self._so.rt_log_reset()

        def run():
            make_and_drop(50, seen)
            gc.collect()

        self._with_tracer(run)
        total_creates = sum(self._so.rt_log_count(addr, 0) for addr in seen)
        total_destroys = sum(self._so.rt_log_count(addr, 1) for addr in seen)
        self.assertGreaterEqual(total_creates, 50)
        self.assertEqual(total_destroys, total_creates)


class TestMemoryViewReleasedRichCompare(unittest.TestCase):
    """Opus R64 Bug 4: Released memoryview richcmp must not diverge on inline values."""

    def test_released_memoryview_direct_richcmp_methods(self):
        mv = memoryview(b"abc")
        mv.release()
        other_released = memoryview(b"abc")
        other_released.release()
        live_mv = memoryview(b"abc")
        self.addCleanup(live_mv.release)

        # Inline int51, inline float64, boxed int, None, other heap objects
        unequal_values = [
            0,
            1,
            -1,
            5,
            (1 << 50) - 1,
            -(1 << 50),
            0.0,
            -0.0,
            1.5,
            -3.25,
            float("inf"),
            float("-inf"),
            float("nan"),
            1 << 50,
            -(1 << 50) - 1,
            1 << 100,
            None,
            "abc",
            b"abc",
            object(),
            other_released,
            live_mv,
        ]

        for val in unequal_values:
            with self.subTest(val=val):
                self.assertIs(mv.__eq__(val), False)
                self.assertIs(mv.__ne__(val), True)
                self.assertIs(mv.__lt__(val), NotImplemented)
                self.assertIs(mv.__le__(val), NotImplemented)
                self.assertIs(mv.__gt__(val), NotImplemented)
                self.assertIs(mv.__ge__(val), NotImplemented)

                self.assertFalse(mv == val)
                self.assertTrue(mv != val)
                self.assertFalse(val == mv)
                self.assertTrue(val != mv)
                with self.assertRaises(TypeError):
                    _ = mv < val
                with self.assertRaises(TypeError):
                    _ = mv <= val
                with self.assertRaises(TypeError):
                    _ = mv > val
                with self.assertRaises(TypeError):
                    _ = mv >= val

        # Identity against self
        self.assertIs(mv.__eq__(mv), True)
        self.assertIs(mv.__ne__(mv), False)
        self.assertIs(mv.__lt__(mv), NotImplemented)
        self.assertIs(mv.__le__(mv), NotImplemented)
        self.assertIs(mv.__gt__(mv), NotImplemented)
        self.assertIs(mv.__ge__(mv), NotImplemented)
        self.assertTrue(mv == mv)
        self.assertFalse(mv != mv)

    def test_unreleased_memoryview_inline_returns_notimplemented(self):
        with memoryview(b"abc") as mv:
            for val in (0, 5, (1 << 50) - 1, 1 << 50, 1.5, -0.0):
                self.assertIs(mv.__eq__(val), NotImplemented)
                self.assertIs(mv.__ne__(val), NotImplemented)
                self.assertFalse(mv == val)
                self.assertTrue(mv != val)
        # After context manager exit, mv is released
        for val in (0, 5, (1 << 50) - 1, 1 << 50, 1.5, -0.0):
            self.assertIs(mv.__eq__(val), False)
            self.assertIs(mv.__ne__(val), True)

    def test_released_memoryview_richcmp_in_hot_loop(self):
        mv = memoryview(b"xyz")
        mv.release()

        def check_loop(m):
            for _ in range(300):
                if m.__eq__(5) is not False:
                    return "eq-int51"
                if m.__ne__(5) is not True:
                    return "ne-int51"
                if m.__eq__(1.5) is not False:
                    return "eq-float64"
                if m.__ne__(1.5) is not True:
                    return "ne-float64"
                if m.__eq__(1 << 50) is not False:
                    return "eq-bigint"
                if m.__eq__(m) is not True:
                    return "eq-self"
                if m.__lt__(5) is not NotImplemented:
                    return "lt-int51"
            return "ok"

        self.assertEqual(check_loop(mv), "ok")


class TestSetAsciiSparsePerformance(unittest.TestCase):
    """Opus R64 Bonus Perf Fix: sparse formerly-large set must not rescan mask."""

    def test_sparse_formerly_large_set_fast_add_discard_lookup(self):
        s = set(range(200_000))
        for i in range(200_000):
            s.discard(i)
        s.add("a")

        t0 = time.perf_counter()
        for _ in range(200):
            s.add("b")
            self.assertIn("a", s)
            self.assertIn("b", s)
            self.assertNotIn("z", s)
            s.discard("b")
            self.assertIn("a", s)
            self.assertNotIn("b", s)
        elapsed = time.perf_counter() - t0
        # Before the mask < 1024 cap this scanned 2^19+ slots 400 times (~400ms+);
        # with the cap it takes < 1ms. Use a generous 0.25s bound for debug/always.
        self.assertLess(
            elapsed,
            0.25,
            f"sparse formerly-large set add/discard/lookup took {elapsed*1000:.2f}ms",
        )

    def test_small_ascii_set_bitmap_correctness(self):
        for factory in (set, frozenset):
            s = factory(["a", "m", "z", "\x00", "\x7f"])
            self.assertIn("a", s)
            self.assertIn("m", s)
            self.assertIn("\x00", s)
            self.assertIn("\x7f", s)
            self.assertNotIn("b", s)
            self.assertNotIn("", s)
            self.assertNotIn("ab", s)
            self.assertNotIn("\u00e9", s)
            self.assertNotIn(1, s)


if __name__ == "__main__":
    unittest.main()
