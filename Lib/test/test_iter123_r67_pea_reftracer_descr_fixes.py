"""Regression tests for Iter 123A (Round 67 Opus Bugs 6 & 7, Neon R67-N03).

Covers:
  - Opus R67 Bug 6: Method JIT PEA `mj_pea_step_close()` honoring live
    fixed-local aliases on draining closes (tuple, list, and instance paths).
  - Neon R67-N03: `PyRefTracer_DESTROY` deferral across finalizer queue
    enqueuing so rescued peers do not emit premature/duplicate DESTROY events
    (both `__del__` and legacy `tp_del`), while preserving exact 1:1 pairing
    for self-resurrection, cyclic GC, non-GC, dual `__del__`+`tp_del`,
    generators, `BytesIO`/`StringIO`/`BufferedRWPair`, and managed buffers.
  - Opus R67 Bug 7: `property_missing_error()` evaluating
    `PyType_GetQualName(Py_TYPE(obj))` before `repr(name)`.
"""

import ctypes
import gc
import io
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
import weakref

from test import support

try:
    import _testcapi
except ImportError:
    _testcapi = None

try:
    import xxlimited_3_13
except ImportError:
    xxlimited_3_13 = None


_REFTRACER_HELPER_C = r"""
#include <stdint.h>
#include <stddef.h>

#define MAX_LOG 262144

typedef struct {
    uintptr_t obj;
    int event;
} LogEntry;

static LogEntry g_log[MAX_LOG];
static int g_log_len = 0;
static int g_logging = 0;

static uintptr_t g_target_a = 0;
static uintptr_t g_target_b = 0;
static uintptr_t g_target_type = 0;
static int g_destroy_a = 0;
static int g_destroy_b = 0;

void rt_set_targets(uintptr_t a, uintptr_t b, uintptr_t tp) {
    g_target_a = a;
    g_target_b = b;
    g_target_type = tp;
    g_destroy_a = 0;
    g_destroy_b = 0;
}

int rt_get_a(void) { return g_destroy_a; }
int rt_get_b(void) { return g_destroy_b; }

void rt_log_start(uintptr_t tp) {
    g_log_len = 0;
    g_target_type = tp;
    g_logging = 1;
}

void rt_log_stop(void) {
    g_logging = 0;
    g_target_type = 0;
}

int rt_log_count(uintptr_t obj, int event) {
    int count = 0;
    for (int i = 0; i < g_log_len; i++) {
        if (g_log[i].obj == obj && g_log[i].event == event) {
            count++;
        }
    }
    return count;
}

static int rt_cb(void *obj, int event, void *data) {
    (void)data;
    if (obj == NULL || (event != 0 && event != 1)) {
        return 0;
    }
    if (g_target_type != 0) {
        uintptr_t ob_type = *(const uintptr_t *)((const char *)obj + sizeof(uintptr_t));
        if (ob_type != g_target_type) {
            return 0;
        }
    }
    uintptr_t p = (uintptr_t)obj;
    if (event == 1) { /* PyRefTracer_DESTROY */
        if (p == g_target_a) g_destroy_a++;
        if (p == g_target_b) g_destroy_b++;
    }
    if (g_logging && g_log_len < MAX_LOG) {
        g_log[g_log_len].obj = p;
        g_log[g_log_len].event = event;
        g_log_len++;
    }
    return 0;
}

void *rt_cb_ptr(void) { return (void *)&rt_cb; }
"""


def _find_cc():
    for name in ("cc", "gcc", "clang"):
        path = shutil.which(name)
        if path:
            return path
    return None


class TestPeaDrainingCloseAliases(unittest.TestCase):
    """Opus R67 Bug 6: PEA draining close must honor live fixed-local aliases."""

    def test_pea_tuple_alias_visible_to_del(self):
        seen = []

        class D:
            def __del__(self):
                seen.append(sys._getframe(1).f_locals.get("t", "MISSING"))

        def f(a, b):
            t = D()
            return (t := (a, b))[(t := 0)]

        n = 1500
        for i in range(n):
            self.assertEqual(f(i, i + 1), i)

        self.assertEqual(len(seen), n)
        bad = [(i, v) for i, v in enumerate(seen) if v != (i, i + 1)]
        self.assertEqual(bad, [])

    def test_pea_tuple_alias_flocals_write_no_leak(self):
        refs = []

        class Sent:
            pass

        class D:
            def __del__(self):
                s = Sent()
                refs.append(weakref.ref(s))
                sys._getframe(1).f_locals["t"] = s

        def f(a, b):
            t = D()
            return (t := (a, b))[(t := 0)]

        n = 1200
        for i in range(n):
            self.assertEqual(f(i, i + 1), i)

        gc.collect()
        leaked = sum(1 for r in refs if r() is not None)
        self.assertEqual(len(refs), n)
        self.assertEqual(leaked, 0)

    def test_pea_list_alias_visible_and_no_leak(self):
        seen = []
        refs = []

        class Sent:
            pass

        class D:
            def __del__(self):
                frame_locals = sys._getframe(1).f_locals
                seen.append(list(frame_locals["t"]) if "t" in frame_locals else "MISSING")
                s = Sent()
                refs.append(weakref.ref(s))
                frame_locals["t"] = s

        def f(a, b):
            t = D()
            return (t := [a, b])[(t := 0)]

        n = 1200
        for i in range(n):
            self.assertEqual(f(i, i + 1), i)

        gc.collect()
        bad = [(i, v) for i, v in enumerate(seen) if v != [i, i + 1]]
        self.assertEqual(bad, [])
        leaked = sum(1 for r in refs if r() is not None)
        self.assertEqual(leaked, 0)

    def test_pea_instance_alias_visible_and_no_leak(self):
        seen = []
        refs = []

        class Sent:
            pass

        class Pt:
            def __init__(self, x, y):
                self.x = x
                self.y = y

        class D:
            def __del__(self):
                frame_locals = sys._getframe(1).f_locals
                val = frame_locals.get("t", "MISSING")
                seen.append((val.x, val.y) if isinstance(val, Pt) else val)
                s = Sent()
                refs.append(weakref.ref(s))
                frame_locals["t"] = s

        def f(a, b):
            t = D()
            p = (t := Pt(a, b))
            t = 0
            return p.x + p.y

        n = 1200
        for i in range(n):
            self.assertEqual(f(i, i + 1), 2 * i + 1)

        gc.collect()
        bad = [(i, v) for i, v in enumerate(seen) if v != (i, i + 1)]
        self.assertEqual(bad, [])
        leaked = sum(1 for r in refs if r() is not None)
        self.assertEqual(leaked, 0)


_requires_refcounting = getattr(support, "requires_refcounting", lambda obj: obj)


@_requires_refcounting
class TestRefTracerRescuedPeerDestroy(unittest.TestCase):
    """Neon R67-N03: PyRefTracer_DESTROY must not fire prematurely on rescued peers."""

    @classmethod
    def setUpClass(cls):
        cc = _find_cc()
        if cc is None:
            raise unittest.SkipTest("C compiler not available")
        cls._tmpdir = tempfile.TemporaryDirectory()
        c_path = os.path.join(cls._tmpdir.name, "rt_r67_helper.c")
        so_path = os.path.join(cls._tmpdir.name, "rt_r67_helper.so")
        with open(c_path, "w", encoding="utf-8") as f:
            f.write(_REFTRACER_HELPER_C)
        res = subprocess.run(
            [cc, "-shared", "-fPIC", "-O2", c_path, "-o", so_path],
            capture_output=True,
            text=True,
        )
        if res.returncode != 0:
            cls._tmpdir.cleanup()
            raise unittest.SkipTest(f"Failed to compile helper: {res.stderr}")
        so = ctypes.CDLL(so_path)
        so.rt_set_targets.argtypes = [ctypes.c_uint64, ctypes.c_uint64, ctypes.c_uint64]
        so.rt_get_a.restype = ctypes.c_int
        so.rt_get_b.restype = ctypes.c_int
        so.rt_log_start.argtypes = [ctypes.c_uint64]
        so.rt_log_stop.argtypes = []
        so.rt_log_count.argtypes = [ctypes.c_uint64, ctypes.c_int]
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

    def _with_tracer(self, fn, *, log=False, target_type=None):
        gc.collect()
        prev_data = ctypes.c_void_p()
        prev_cb = self._api.PyRefTracer_GetTracer(ctypes.byref(prev_data))
        tp_id = id(target_type) if target_type is not None else 0
        if log:
            self._so.rt_log_start(tp_id)
        self.assertEqual(
            self._api.PyRefTracer_SetTracer(self._so.rt_cb_ptr(), None), 0
        )
        try:
            return fn()
        finally:
            self._api.PyRefTracer_SetTracer(prev_cb, prev_data)
            if log:
                self._so.rt_log_stop()

    def test_rescued_peer_del_gc_and_nongc(self):
        saved = []

        class PeerGC:
            def __init__(self, name):
                self.name = name
                self.peer = None

            def __del__(self):
                other = self.peer()
                if other is not None:
                    saved.append(other)

        class PeerSlotsGC:
            __slots__ = ("name", "peer", "__weakref__")

            def __init__(self, name):
                self.name = name
                self.peer = None

            def __del__(self):
                other = self.peer()
                if other is not None:
                    saved.append(other)

        classes = [PeerGC, PeerSlotsGC]

        for cls in classes:
            with self.subTest(cls=cls.__name__):
                saved.clear()

                def run():
                    a, b = cls("a"), cls("b")
                    id_a, id_b = id(a), id(b)
                    a.peer = weakref.ref(b)
                    b.peer = weakref.ref(a)
                    self._so.rt_set_targets(id_a, id_b, id(cls))
                    box = [a, b]
                    del a, b
                    del box
                    mid = (self._so.rt_get_a(), self._so.rt_get_b())
                    rescued_name = saved[0].name
                    saved.clear()
                    gc.collect()
                    end = (self._so.rt_get_a(), self._so.rt_get_b())
                    return id_a, id_b, rescued_name, mid, end

                id_a, id_b, rescued_name, mid, end = self._with_tracer(
                    run, log=True, target_type=cls
                )
                self.assertEqual(rescued_name, "a")
                self.assertEqual(mid, (0, 1))
                self.assertEqual(end, (1, 1))
                self.assertEqual(self._so.rt_log_count(id_a, 0), 1)
                self.assertEqual(self._so.rt_log_count(id_a, 1), 1)
                self.assertEqual(self._so.rt_log_count(id_b, 0), 1)
                self.assertEqual(self._so.rt_log_count(id_b, 1), 1)

    def test_rescued_peer_del_removed_before_real_death(self):
        saved = []

        class Peer:
            def __init__(self, name):
                self.name = name
                self.peer = None

            def __del__(self):
                other = self.peer()
                if other is not None:
                    saved.append(other)
                    del Peer.__del__

        def run():
            a, b = Peer("a"), Peer("b")
            self._so.rt_set_targets(id(a), id(b), id(Peer))
            a.peer = weakref.ref(b)
            b.peer = weakref.ref(a)
            box = [a, b]
            del a, b
            del box
            mid = (self._so.rt_get_a(), self._so.rt_get_b())
            saved.clear()
            gc.collect()
            end = (self._so.rt_get_a(), self._so.rt_get_b())
            return mid, end

        mid, end = self._with_tracer(run, target_type=Peer)
        self.assertEqual(mid, (0, 1))
        self.assertEqual(end, (1, 1))

    @unittest.skipIf(
        _testcapi is None or not hasattr(_testcapi, "with_tp_del"),
        "requires _testcapi.with_tp_del",
    )
    def test_rescued_peer_legacy_tp_del(self):
        saved = []

        @_testcapi.with_tp_del
        class LegacyPeer:
            def __init__(self, name):
                self.name = name
                self.closed = False

            def __tp_del__(self):
                self.closed = True
                for obj in gc.get_objects():
                    if isinstance(obj, LegacyPeer) and obj is not self and not obj.closed:
                        saved.append(obj)

        def run():
            a, b = LegacyPeer("a"), LegacyPeer("b")
            self._so.rt_set_targets(id(a), id(b), id(LegacyPeer))
            box = [a, b]
            del a, b
            del box
            mid = (self._so.rt_get_a(), self._so.rt_get_b())
            rescued_name = saved[0].name
            saved.clear()
            gc.collect()
            end = (self._so.rt_get_a(), self._so.rt_get_b())
            return rescued_name, mid, end

        rescued_name, mid, end = self._with_tracer(run, target_type=LegacyPeer)
        self.assertEqual(rescued_name, "a")
        self.assertEqual(mid, (0, 1))
        self.assertEqual(end, (1, 1))

    @unittest.skipIf(
        _testcapi is None or not hasattr(_testcapi, "with_tp_del"),
        "requires _testcapi.with_tp_del",
    )
    def test_both_del_and_legacy_tp_del_single_destroy(self):
        events = []

        @_testcapi.with_tp_del
        class DualFinalizer:
            def __del__(self):
                events.append("del")

            def __tp_del__(self):
                events.append("tp_del")

        def run():
            x = DualFinalizer()
            addr = id(x)
            del x
            gc.collect()
            return addr

        addr = self._with_tracer(run, log=True, target_type=DualFinalizer)
        self.assertEqual(events, ["del", "tp_del"])
        self.assertEqual(self._so.rt_log_count(addr, 0), 1)
        self.assertEqual(self._so.rt_log_count(addr, 1), 1)

    def test_resurrect_and_cyclic_gc_pairing(self):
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

                def run():
                    obj = cls()
                    self._so.rt_set_targets(id(obj), 0, id(cls))
                    del obj
                    gc.collect()
                    d1 = self._so.rt_get_a()
                    saved.clear()
                    gc.collect()
                    d2 = self._so.rt_get_a()
                    return d1, d2

                d1, d2 = self._with_tracer(run, target_type=cls)
                self.assertEqual((d1, d2), (1, 2))

        class CycleNode:
            def __del__(self):
                pass

        def run_cycle():
            a, b = CycleNode(), CycleNode()
            a.peer = b
            b.peer = a
            self._so.rt_set_targets(id(a), id(b), id(CycleNode))
            del a, b
            gc.collect()
            return self._so.rt_get_a(), self._so.rt_get_b()

        self.assertEqual(self._with_tracer(run_cycle, target_type=CycleNode), (1, 1))

    def test_special_tp_finalize_types_create_destroy_parity(self):
        class SubBytesIO(io.BytesIO):
            pass

        class PyBufExporter:
            def __init__(self):
                self.data = bytearray(b"xyz")
                self.releases = 0

            def __buffer__(self, flags):
                return memoryview(self.data)

            def __release_buffer__(self, view):
                self.releases += 1
                view.release()

        def gen_fn():
            try:
                yield 1
            finally:
                pass

        gen_type = type(gen_fn())

        def check_one(factory, target_type):
            def run():
                obj = factory()
                addr = id(obj)
                del obj
                gc.collect()
                return addr

            addr = self._with_tracer(run, log=True, target_type=target_type)
            return (
                self._so.rt_log_count(addr, 0),
                self._so.rt_log_count(addr, 1),
            )

        self.assertEqual(check_one(lambda: io.BytesIO(b"abc"), io.BytesIO), (1, 1))
        self.assertEqual(check_one(lambda: io.StringIO("abc"), io.StringIO), (1, 1))
        self.assertEqual(check_one(lambda: SubBytesIO(b"abc"), SubBytesIO), (1, 1))
        self.assertEqual(
            check_one(
                lambda: io.BufferedRWPair(io.BytesIO(b"a"), io.BytesIO()),
                io.BufferedRWPair,
            ),
            (1, 1),
        )

        # Unfinished generator vs finished generator
        def make_unfinished_gen():
            g = gen_fn()
            next(g)
            return g

        def make_finished_gen():
            g = gen_fn()
            list(g)
            return g

        self.assertEqual(check_one(make_unfinished_gen, gen_type), (1, 1))
        self.assertEqual(check_one(make_finished_gen, gen_type), (1, 1))

        # Managed buffer with Python __release_buffer__
        exp = PyBufExporter()
        probe_mv = memoryview(exp)
        mbuf_type = [
            type(o) for o in gc.get_referents(probe_mv)
            if type(o).__name__ == "managedbuffer"
        ][0]
        probe_mv.release()
        del probe_mv
        exp.releases = 0

        def run_mbuf():
            mv = memoryview(exp)
            mbufs = [
                o for o in gc.get_referents(mv)
                if type(o) is mbuf_type
            ]
            self.assertEqual(len(mbufs), 1)
            addr = id(mbufs[0])
            del mbufs
            del mv
            gc.collect()
            return addr

        addr = self._with_tracer(run_mbuf, log=True, target_type=mbuf_type)
        self.assertEqual(self._so.rt_log_count(addr, 0), 1)
        self.assertEqual(self._so.rt_log_count(addr, 1), 1)
        self.assertEqual(exp.releases, 1)

        if xxlimited_3_13 is not None and hasattr(xxlimited_3_13, "Xxo"):
            self.assertEqual(
                check_one(xxlimited_3_13.Xxo, xxlimited_3_13.Xxo), (1, 1)
            )


class TestPropertyMissingErrorOrder(unittest.TestCase):
    """Opus R67 Bug 7: property_missing_error() must read qualname before repr(name)."""

    def test_qualname_read_before_name_repr(self):
        class Name:
            def __repr__(self):
                C.__qualname__ = "Changed"
                return "N"

        class C:
            pass

        p = property()
        p.__set_name__(C, Name())
        C.x = p

        for action, op in (
            ("getter", lambda o: o.x),
            ("setter", lambda o: setattr(o, "x", 1)),
            ("deleter", lambda o: delattr(o, "x")),
        ):
            with self.subTest(action=action):
                C.__qualname__ = "C"
                with self.assertRaises(AttributeError) as cm:
                    op(C())
                self.assertEqual(
                    str(cm.exception),
                    f"property N of 'C' object has no {action}",
                )

    def test_obj_class_mutation_in_name_repr(self):
        target = []

        class Other:
            pass

        class Name:
            def __repr__(self):
                target[0].__class__ = Other
                return "N"

        class C:
            pass

        C.__qualname__ = "C"
        p = property()
        p.__set_name__(C, Name())
        C.x = p

        for action, op in (
            ("getter", lambda o: o.x),
            ("setter", lambda o: setattr(o, "x", 1)),
            ("deleter", lambda o: delattr(o, "x")),
        ):
            with self.subTest(action=action):
                inst = C()
                target[:] = [inst]
                with self.assertRaises(AttributeError) as cm:
                    op(inst)
                self.assertEqual(
                    str(cm.exception),
                    f"property N of 'C' object has no {action}",
                )

    def test_name_repr_exception_and_nameless(self):
        class BoomName:
            def __repr__(self):
                raise RuntimeError("boom repr")

        class C:
            pass

        C.__qualname__ = "C"
        p = property()
        p.__set_name__(C, BoomName())
        C.x = p
        with self.assertRaisesRegex(RuntimeError, "boom repr"):
            _ = C().x

        C.y = property()
        with self.assertRaises(AttributeError) as cm:
            _ = C().y
        self.assertEqual(str(cm.exception), "property of 'C' object has no getter")


if __name__ == "__main__":
    unittest.main()
