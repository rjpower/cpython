"""Regression tests for Iter 124B (Round 68 Neon R68-N01, R68-N03, R68-N04 & Opus Bug 3).

Covers:
  - R68-N01 / Opus Bug 3: Exact-whitelist py_dealloc_will_defer_finalizer() +
    tracked_in_dealloc / ALREADY_TRACKED safety net (zero tp_name blacklists):
      * Direct-finalize C types: xxlimited.Xxo, xxlimited_3_13.Xxo,
        _io.BytesIO, _io.StringIO, _io.BufferedRWPair.
      * Subtype-dealloc C/Python types: xxlimited_35.Xxo, subclasses of
        BytesIO/StringIO.
      * Module C types calling PyObject_CallFinalizerFromDealloc() directly
        from custom tp_dealloc: _io.FileIO, _io.BufferedReader,
        _io.TextIOWrapper, os.scandir() (ScandirIterator), _asyncio.Future,
        socket.socket, _sqlite3.Connection (verifying exact 1x DESTROY via
        tracked_in_dealloc + dying_finalizer_tracked_marker).
  - R68-N03: Unified py_dealloc_invoke() across py_dealloc() and
    _PyTrash_thread_destroy_chain() so trashcan-deferred objects with __del__,
    legacy tp_del, or Python-releasing managed buffers emit 0 duplicate
    PyRefTracer_DESTROY events.
  - R68-N04: Python/ceval.h Py_DECREF macro routing refcount-zero through
    _Py_Dealloc() (tested via custom __import__ with __del__ and tp_del).
  - Full R64-R67 reftracer parity: rescued peers (__del__ & tp_del),
    self-resurrecting __del__, cyclic GC, dual __del__ + tp_del, generators,
    async_gen_asend/athrow, and managed buffers.
"""

import ctypes
import gc
import io
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import unittest
import warnings
import weakref

from test import support

try:
    import _testcapi
except ImportError:
    _testcapi = None

try:
    import xxlimited
except ImportError:
    xxlimited = None

try:
    import xxlimited_3_13
except ImportError:
    xxlimited_3_13 = None

try:
    import xxlimited_35
except ImportError:
    xxlimited_35 = None

try:
    import _asyncio
except ImportError:
    _asyncio = None

try:
    import _sqlite3
except ImportError:
    _sqlite3 = None


_REFTRACER_HELPER_C = r"""
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define MAX_LOG 262144
#define HT_SIZE 65536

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

/* Open-addressed table for trashcan double-DESTROY detection. */
static uintptr_t g_ht_keys[HT_SIZE];
static int g_ht_vals[HT_SIZE];
static int g_ht_active = 0;
static int g_ht_total = 0;
static int g_ht_doubles = 0;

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

void rt_ht_start(uintptr_t tp) {
    memset(g_ht_keys, 0, sizeof(g_ht_keys));
    memset(g_ht_vals, 0, sizeof(g_ht_vals));
    g_target_type = tp;
    g_ht_total = 0;
    g_ht_doubles = 0;
    g_ht_active = 1;
}

void rt_ht_stop(void) {
    g_ht_active = 0;
    g_target_type = 0;
}

int rt_ht_total(void) { return g_ht_total; }
int rt_ht_doubles(void) { return g_ht_doubles; }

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
        if (g_ht_active) {
            g_ht_total++;
            size_t idx = ((p >> 4) * 2654435761u) & (HT_SIZE - 1);
            for (int i = 0; i < HT_SIZE; i++) {
                size_t slot = (idx + (size_t)i) & (HT_SIZE - 1);
                if (g_ht_keys[slot] == 0) {
                    g_ht_keys[slot] = p;
                    g_ht_vals[slot] = 1;
                    break;
                }
                if (g_ht_keys[slot] == p) {
                    if (++g_ht_vals[slot] == 2) {
                        g_ht_doubles++;
                    }
                    break;
                }
            }
        }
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


_requires_refcounting = getattr(support, "requires_refcounting", lambda obj: obj)


@_requires_refcounting
class TestIter124R68RefTracerDeallocFixes(unittest.TestCase):
    """Comprehensive tests for R68-N01, R68-N03, R68-N04, and R64-R67 parity."""

    @classmethod
    def setUpClass(cls):
        cc = _find_cc()
        if cc is None:
            raise unittest.SkipTest("C compiler not available")
        cls._tmpdir = tempfile.TemporaryDirectory()
        c_path = os.path.join(cls._tmpdir.name, "rt_r68_helper.c")
        so_path = os.path.join(cls._tmpdir.name, "rt_r68_helper.so")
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
        so.rt_ht_start.argtypes = [ctypes.c_uint64]
        so.rt_ht_stop.argtypes = []
        so.rt_ht_total.restype = ctypes.c_int
        so.rt_ht_doubles.restype = ctypes.c_int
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

    def _with_tracer(self, fn, *, log=False, ht=False, target_type=None):
        gc.collect()
        prev_data = ctypes.c_void_p()
        prev_cb = self._api.PyRefTracer_GetTracer(ctypes.byref(prev_data))
        tp_id = id(target_type) if target_type is not None else 0
        if log:
            self._so.rt_log_start(tp_id)
        if ht:
            self._so.rt_ht_start(tp_id)
        self.assertEqual(
            self._api.PyRefTracer_SetTracer(self._so.rt_cb_ptr(), None), 0
        )
        try:
            return fn()
        finally:
            self._api.PyRefTracer_SetTracer(prev_cb, prev_data)
            if log:
                self._so.rt_log_stop()
            if ht:
                self._so.rt_ht_stop()

    def _check_create_destroy_one(self, factory, target_type):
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

    # ---- R68-N01 / Opus Bug 3 ----

    def test_r68_n01_xxlimited_direct_and_subtype_finalize(self):
        if xxlimited is not None:
            x_sample = xxlimited.new()
            x_type = type(x_sample)
            del x_sample
            self.assertEqual(
                self._check_create_destroy_one(xxlimited.new, x_type), (1, 1)
            )
            # Also check pre-created object watching DESTROY only (exact repro).
            x = xxlimited.new()
            self._so.rt_set_targets(id(x), 0, id(x_type))

            def drop_x():
                nonlocal x
                del x
                gc.collect()
                return self._so.rt_get_a()

            self.assertEqual(self._with_tracer(drop_x, target_type=x_type), 1)

        if xxlimited_3_13 is not None:
            x_sample = xxlimited_3_13.new()
            x_type = type(x_sample)
            del x_sample
            self.assertEqual(
                self._check_create_destroy_one(xxlimited_3_13.new, x_type), (1, 1)
            )

        if xxlimited_35 is not None and hasattr(xxlimited_35, "Xxo"):
            self.assertEqual(
                self._check_create_destroy_one(xxlimited_35.Xxo, xxlimited_35.Xxo),
                (1, 1),
            )

    def test_r68_n01_io_direct_and_call_finalizer_from_dealloc_types(self):
        class SubBytesIO(io.BytesIO):
            pass

        class SubStringIO(io.StringIO):
            pass

        self.assertEqual(
            self._check_create_destroy_one(lambda: io.BytesIO(b"abc"), io.BytesIO),
            (1, 1),
        )
        self.assertEqual(
            self._check_create_destroy_one(lambda: io.StringIO("abc"), io.StringIO),
            (1, 1),
        )
        self.assertEqual(
            self._check_create_destroy_one(
                lambda: io.BufferedRWPair(io.BytesIO(b"a"), io.BytesIO()),
                io.BufferedRWPair,
            ),
            (1, 1),
        )
        self.assertEqual(
            self._check_create_destroy_one(lambda: SubBytesIO(b"abc"), SubBytesIO),
            (1, 1),
        )
        self.assertEqual(
            self._check_create_destroy_one(lambda: SubStringIO("abc"), SubStringIO),
            (1, 1),
        )

        # Extension C types whose custom tp_dealloc calls
        # PyObject_CallFinalizerFromDealloc(): tracked_in_dealloc +
        # dying_finalizer_tracked_marker must ensure exact 1x DESTROY.
        tmpfile = os.path.join(self._tmpdir.name, "probe.txt")
        with open(tmpfile, "wb") as f:
            f.write(b"hello")

        with warnings.catch_warnings():
            warnings.simplefilter("ignore", ResourceWarning)
            self.assertEqual(
                self._check_create_destroy_one(
                    lambda: io.FileIO(tmpfile, "rb"), io.FileIO
                ),
                (1, 1),
            )
            self.assertEqual(
                self._check_create_destroy_one(
                    lambda: io.BufferedReader(io.BytesIO(b"hello")), io.BufferedReader
                ),
                (1, 1),
            )
            self.assertEqual(
                self._check_create_destroy_one(
                    lambda: io.TextIOWrapper(io.BytesIO(b"hello"), encoding="utf-8"),
                    io.TextIOWrapper,
                ),
                (1, 1),
            )

            # Non-GC module type calling PyObject_CallFinalizerFromDealloc:
            sc = os.scandir(self._tmpdir.name)
            sc_type = type(sc)
            sc.close()
            del sc
            self.assertEqual(
                self._check_create_destroy_one(
                    lambda: os.scandir(self._tmpdir.name), sc_type
                ),
                (1, 1),
            )

            # socket.socket (GC module type calling PyObject_CallFinalizerFromDealloc):
            self.assertEqual(
                self._check_create_destroy_one(
                    lambda: socket.socket(socket.AF_INET, socket.SOCK_DGRAM),
                    socket.socket,
                ),
                (1, 1),
            )

            if _sqlite3 is not None:
                self.assertEqual(
                    self._check_create_destroy_one(
                        lambda: _sqlite3.connect(":memory:"), _sqlite3.Connection
                    ),
                    (1, 1),
                )

            if _asyncio is not None and hasattr(_asyncio, "Future"):
                class DummyLoop:
                    def call_soon(self, *args, **kwargs):
                        pass

                    def call_exception_handler(self, context):
                        pass

                    def get_debug(self):
                        return False

                loop = DummyLoop()
                self.assertEqual(
                    self._check_create_destroy_one(
                        lambda: _asyncio.Future(loop=loop), _asyncio.Future
                    ),
                    (1, 1),
                )

    # ---- R68-N03 (Trashcan double-DESTROY) ----

    def test_r68_n03_trashcan_deep_list_del_zero_doubles(self):
        class Node:
            def __del__(self):
                pass

        res = []

        def worker():
            N = 10000
            cur = None
            for _ in range(N):
                cur = [cur, Node()]

            def run():
                nonlocal cur
                del cur
                gc.collect()
                return self._so.rt_ht_total(), self._so.rt_ht_doubles()

            res.append(self._with_tracer(run, ht=True, target_type=Node))

        prev_stack = threading.stack_size(256 * 1024)
        try:
            t = threading.Thread(target=worker)
            t.start()
            t.join()
        finally:
            threading.stack_size(prev_stack)

        self.assertEqual(len(res), 1)
        tot, dbl = res[0]
        self.assertEqual(tot, 10000)
        self.assertEqual(dbl, 0)

    @unittest.skipIf(
        _testcapi is None or not hasattr(_testcapi, "with_tp_del"),
        "requires _testcapi.with_tp_del",
    )
    def test_r68_n03_trashcan_deep_list_tp_del_zero_doubles(self):
        @_testcapi.with_tp_del
        class LegacyNode:
            def __tp_del__(self):
                pass

        res = []

        def worker():
            N = 10000
            cur = None
            for _ in range(N):
                cur = [cur, LegacyNode()]

            def run():
                nonlocal cur
                del cur
                gc.collect()
                return self._so.rt_ht_total(), self._so.rt_ht_doubles()

            res.append(self._with_tracer(run, ht=True, target_type=LegacyNode))

        prev_stack = threading.stack_size(256 * 1024)
        try:
            t = threading.Thread(target=worker)
            t.start()
            t.join()
        finally:
            threading.stack_size(prev_stack)

        self.assertEqual(len(res), 1)
        tot, dbl = res[0]
        self.assertEqual(tot, 10000)
        self.assertEqual(dbl, 0)

    def test_r68_n03_trashcan_deep_list_mbuf_zero_doubles(self):
        class PyBufExporter:
            def __init__(self):
                self.data = bytearray(b"x")

            def __buffer__(self, flags):
                return memoryview(self.data)

            def __release_buffer__(self, view):
                view.release()

        exp = PyBufExporter()
        probe = memoryview(exp)
        mbuf_type = [
            type(o) for o in gc.get_referents(probe)
            if type(o).__name__ == "managedbuffer"
        ][0]
        probe.release()
        del probe

        res = []

        def worker():
            N = 4000
            cur = None
            for _ in range(N):
                cur = [cur, memoryview(exp)]

            def run():
                nonlocal cur
                del cur
                gc.collect()
                return self._so.rt_ht_total(), self._so.rt_ht_doubles()

            res.append(self._with_tracer(run, ht=True, target_type=mbuf_type))

        prev_stack = threading.stack_size(256 * 1024)
        try:
            t = threading.Thread(target=worker)
            t.start()
            t.join()
        finally:
            threading.stack_size(prev_stack)

        self.assertEqual(len(res), 1)
        tot, dbl = res[0]
        # Each memoryview(exp) creates two managedbuffer objects: one for
        # memoryview(self.data) returned by __buffer__ and one for the outer view.
        self.assertEqual(tot, 8000)
        self.assertEqual(dbl, 0)

    # ---- R68-N04 (Python/ceval.h Py_DECREF macro bypass) ----

    def test_r68_n04_ceval_h_import_del_single_destroy(self):
        bdict = {}

        class CustomImport:
            def __call__(self, *args, **kwargs):
                bdict.pop("__import__", None)
                return None

            def __del__(self):
                pass

        imp = CustomImport()
        self._so.rt_set_targets(id(imp), 0, id(CustomImport))
        bdict["__import__"] = imp
        del imp

        def run():
            exec("import dummy_mod_r68_n04", {"__builtins__": bdict})
            gc.collect()
            return self._so.rt_get_a()

        self.assertEqual(self._with_tracer(run, target_type=CustomImport), 1)

    @unittest.skipIf(
        _testcapi is None or not hasattr(_testcapi, "with_tp_del"),
        "requires _testcapi.with_tp_del",
    )
    def test_r68_n04_ceval_h_import_tp_del_single_destroy(self):
        bdict = {}

        @_testcapi.with_tp_del
        class CustomImportLegacy:
            def __call__(self, *args, **kwargs):
                bdict.pop("__import__", None)
                return None

            def __tp_del__(self):
                pass

        imp = CustomImportLegacy()
        self._so.rt_set_targets(id(imp), 0, id(CustomImportLegacy))
        bdict["__import__"] = imp
        del imp

        def run():
            exec("import dummy_mod_r68_n04_tpdel", {"__builtins__": bdict})
            gc.collect()
            return self._so.rt_get_a()

        self.assertEqual(self._with_tracer(run, target_type=CustomImportLegacy), 1)

    def test_r68_n04_ceval_h_import_resurrecting_del(self):
        bdict = {}
        saved = []

        class ResurrectImport:
            def __call__(self, *args, **kwargs):
                bdict.pop("__import__", None)
                return None

            def __del__(self):
                if not saved:
                    saved.append(self)

        imp = ResurrectImport()
        self._so.rt_set_targets(id(imp), 0, id(ResurrectImport))
        bdict["__import__"] = imp
        del imp

        def run():
            exec("import dummy_mod_r68_n04_res", {"__builtins__": bdict})
            gc.collect()
            d1 = self._so.rt_get_a()
            saved.clear()
            gc.collect()
            d2 = self._so.rt_get_a()
            return d1, d2

        self.assertEqual(self._with_tracer(run, target_type=ResurrectImport), (1, 2))

    # ---- R64-R67 Parity (Rescued Peers, Resurrection, Cyclic GC, Dual Finalizer) ----

    def test_r67_rescued_peers_del_and_tp_del_parity(self):
        saved = []

        class Peer:
            def __init__(self, name):
                self.name = name
                self.peer = None

            def __del__(self):
                other = self.peer()
                if other is not None:
                    saved.append(other)

        def run_del():
            a, b = Peer("a"), Peer("b")
            a.peer = weakref.ref(b)
            b.peer = weakref.ref(a)
            self._so.rt_set_targets(id(a), id(b), id(Peer))
            box = [a, b]
            del a, b
            del box
            mid = (self._so.rt_get_a(), self._so.rt_get_b())
            saved.clear()
            gc.collect()
            end = (self._so.rt_get_a(), self._so.rt_get_b())
            return mid, end

        mid, end = self._with_tracer(run_del, target_type=Peer)
        self.assertEqual(mid, (0, 1))
        self.assertEqual(end, (1, 1))

        if _testcapi is not None and hasattr(_testcapi, "with_tp_del"):
            saved.clear()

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

            def run_tp_del():
                a, b = LegacyPeer("a"), LegacyPeer("b")
                self._so.rt_set_targets(id(a), id(b), id(LegacyPeer))
                box = [a, b]
                del a, b
                del box
                mid = (self._so.rt_get_a(), self._so.rt_get_b())
                saved.clear()
                gc.collect()
                end = (self._so.rt_get_a(), self._so.rt_get_b())
                return mid, end

            mid, end = self._with_tracer(run_tp_del, target_type=LegacyPeer)
            self.assertEqual(mid, (0, 1))
            self.assertEqual(end, (1, 1))

    def test_r64_r67_resurrect_cyclic_gc_and_dual_finalizer(self):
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

                self.assertEqual(self._with_tracer(run, target_type=cls), (1, 2))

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

        if _testcapi is not None and hasattr(_testcapi, "with_tp_del"):
            events = []

            @_testcapi.with_tp_del
            class Dual:
                def __del__(self):
                    events.append("del")

                def __tp_del__(self):
                    events.append("tp_del")

            def run_dual():
                x = Dual()
                addr = id(x)
                del x
                gc.collect()
                return addr

            addr = self._with_tracer(run_dual, log=True, target_type=Dual)
            self.assertEqual(events, ["del", "tp_del"])
            self.assertEqual(self._so.rt_log_count(addr, 0), 1)
            self.assertEqual(self._so.rt_log_count(addr, 1), 1)

    def test_generators_asyncgen_awaitables_create_destroy_parity(self):
        def gen_fn():
            try:
                yield 1
            finally:
                pass

        gen_type = type(gen_fn())

        def make_unfinished_gen():
            g = gen_fn()
            next(g)
            return g

        def make_finished_gen():
            g = gen_fn()
            list(g)
            return g

        self.assertEqual(
            self._check_create_destroy_one(make_unfinished_gen, gen_type), (1, 1)
        )
        self.assertEqual(
            self._check_create_destroy_one(make_finished_gen, gen_type), (1, 1)
        )

        async def agen_fn():
            yield 1

        # async_gen_asend (unawaited -> AWAITABLE_STATE_INIT)
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", RuntimeWarning)
            ag_sample = agen_fn()
            asend_sample = ag_sample.__anext__()
            asend_type = type(asend_sample)
            del asend_sample
            athrow_sample = ag_sample.athrow(ValueError)
            athrow_type = type(athrow_sample)
            del athrow_sample
            del ag_sample
            gc.collect()

            ag1 = agen_fn()
            self.assertEqual(
                self._check_create_destroy_one(lambda: ag1.__anext__(), asend_type),
                (1, 1),
            )
            self.assertEqual(
                self._check_create_destroy_one(
                    lambda: ag1.athrow(ValueError), athrow_type
                ),
                (1, 1),
            )
            del ag1
            gc.collect()


if __name__ == "__main__":
    unittest.main()
