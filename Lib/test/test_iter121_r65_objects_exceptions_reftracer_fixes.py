"""Regression tests for Iter 121B (Round-65 Neon Bug 1, Opus Bugs 4 & 6,
and _PyDict_FromKeys memory blowup fix).
"""

import ctypes
import gc
import os
import shutil
import subprocess
import sys
import sysconfig
import tempfile
import unittest
from test import support

try:
    import _testcapi
except ImportError:
    _testcapi = None


_HELPER_C = r"""
#include <stdint.h>
#include <stddef.h>

typedef void PyObject;
typedef int (*PyRefTracer)(PyObject *, int, void *);
extern int PyRefTracer_SetTracer(PyRefTracer tracer, void *data);
extern PyRefTracer PyRefTracer_GetTracer(void **data);
extern PyObject *PyException_GetArgs(PyObject *exc);
extern void PyException_SetArgs(PyObject *exc, PyObject *args);
extern PyObject *PyObject_Str(PyObject *o);
extern PyObject *PyObject_GetAttrString(PyObject *o, const char *attr);
extern void Py_DecRef(PyObject *o);
extern void PyErr_Clear(void);

#define LOG_CAP 131072

static int log_enabled = 0;
static int log_len = 0;
static uintptr_t log_addrs[LOG_CAP];
static int log_events[LOG_CAP];

void rt_log_start(void) {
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

static int rt_log_cb(PyObject *obj, int event, void *data) {
    (void)data;
    if (log_enabled && log_len < LOG_CAP) {
        log_addrs[log_len] = (uintptr_t)obj;
        log_events[log_len] = event;
        log_len++;
    }
    return 0;
}

void *rt_log_cb_ptr(void) {
    return (void *)rt_log_cb;
}

static PyObject *g_target = NULL;
static PyObject *g_exc = NULL;
static PyObject *g_replacement = NULL;
static int g_mode = 0;
static int g_triggered = 0;
static PyRefTracer g_prev_cb = NULL;
static void *g_prev_data = NULL;

static int exc_probe_cb(PyObject *obj, int event, void *data) {
    (void)data;
    if (g_triggered) {
        return 0;
    }
    if (g_mode == 0 && event == 1 && obj == g_target) {
        g_triggered = 1;
        PyObject *args = PyException_GetArgs(g_exc);
        if (args == NULL) {
            PyErr_Clear();
        }
        else {
            Py_DecRef(args);
        }
        PyObject *s = PyObject_Str(g_exc);
        if (s == NULL) {
            PyErr_Clear();
        }
        else {
            Py_DecRef(s);
        }
    }
    else if (g_mode == 1 && event == 1 && obj == g_target) {
        /* GC clear probe: read .args attribute via getattr (safe if args==NULL). */
        g_triggered = 1;
        PyObject *args = PyObject_GetAttrString(g_exc, "args");
        if (args == NULL) {
            PyErr_Clear();
        }
        else {
            Py_DecRef(args);
        }
    }
    else if (g_mode == 2 && event == 0) {
        /* Re-entrant CREATE probe: materialize args during PyRefTracer_CREATE. */
        g_triggered = 1;
        PyObject *args = PyException_GetArgs(g_exc);
        if (args == NULL) {
            PyErr_Clear();
        }
        else {
            Py_DecRef(args);
        }
    }
    else if (g_mode == 3 && event == 0) {
        /* Re-entrant CREATE probe: replace args during PyRefTracer_CREATE. */
        g_triggered = 1;
        PyException_SetArgs(g_exc, g_replacement);
    }
    return 0;
}

void exc_probe_arm(PyObject *target, PyObject *exc, int mode, PyObject *repl) {
    g_target = target;
    g_exc = exc;
    g_replacement = repl;
    g_mode = mode;
    g_triggered = 0;
    g_prev_cb = PyRefTracer_GetTracer(&g_prev_data);
    PyRefTracer_SetTracer(exc_probe_cb, NULL);
}

int exc_probe_disarm(void) {
    PyRefTracer_SetTracer(g_prev_cb, g_prev_data);
    g_prev_cb = NULL;
    g_prev_data = NULL;
    g_target = NULL;
    g_exc = NULL;
    g_replacement = NULL;
    return g_triggered;
}

void call_set_args(PyObject *exc, PyObject *args) {
    PyException_SetArgs(exc, args);
}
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


class _HelperMixin:
    @classmethod
    def _build_helper(cls):
        cc = _find_cc()
        if cc is None:
            raise unittest.SkipTest("C compiler not available")
        cls._tmpdir = tempfile.TemporaryDirectory()
        c_path = os.path.join(cls._tmpdir.name, "iter121b_helper.c")
        so_path = os.path.join(cls._tmpdir.name, "iter121b_helper.so")
        with open(c_path, "w", encoding="utf-8") as f:
            f.write(_HELPER_C)
        res = subprocess.run(
            [cc, "-shared", "-fPIC", "-O2", c_path, "-o", so_path],
            capture_output=True,
            text=True,
        )
        if res.returncode != 0:
            cls._tmpdir.cleanup()
            raise unittest.SkipTest(f"Failed to build helper: {res.stderr}")
        cls._cdll = ctypes.CDLL(so_path)
        cls._cdll.rt_log_start.argtypes = []
        cls._cdll.rt_log_stop.argtypes = []
        cls._cdll.rt_log_count.argtypes = [ctypes.c_size_t, ctypes.c_int]
        cls._cdll.rt_log_count.restype = ctypes.c_int
        cls._cdll.rt_log_cb_ptr.restype = ctypes.c_void_p

        cls._pydll = ctypes.PyDLL(so_path)
        cls._pydll.exc_probe_arm.argtypes = [
            ctypes.py_object,
            ctypes.py_object,
            ctypes.c_int,
            ctypes.py_object,
        ]
        cls._pydll.exc_probe_disarm.argtypes = []
        cls._pydll.exc_probe_disarm.restype = ctypes.c_int
        cls._pydll.call_set_args.argtypes = [ctypes.py_object, ctypes.py_object]

        api = ctypes.pythonapi
        api.PyRefTracer_SetTracer.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        api.PyRefTracer_SetTracer.restype = ctypes.c_int
        api.PyRefTracer_GetTracer.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
        api.PyRefTracer_GetTracer.restype = ctypes.c_void_p
        cls._api = api

    @classmethod
    def _cleanup_helper(cls):
        if hasattr(cls, "_tmpdir"):
            cls._tmpdir.cleanup()


@_requires_refcounting
class TestRefTracerDyingCallPairing(_HelperMixin, unittest.TestCase):
    """Neon R65 Bug 1: legacy tp_del & mbuf_dealloc must emit 1:1 DESTROY."""

    @classmethod
    def setUpClass(cls):
        cls._build_helper()

    @classmethod
    def tearDownClass(cls):
        cls._cleanup_helper()

    def _trace_counts(self, fn):
        gc.collect()
        prev_data = ctypes.c_void_p()
        prev_cb = self._api.PyRefTracer_GetTracer(ctypes.byref(prev_data))
        self._cdll.rt_log_start()
        self.assertEqual(
            self._api.PyRefTracer_SetTracer(self._cdll.rt_log_cb_ptr(), None), 0
        )
        try:
            addr = fn()
            gc.collect()
        finally:
            self._api.PyRefTracer_SetTracer(prev_cb, prev_data)
            self._cdll.rt_log_stop()
        return (
            self._cdll.rt_log_count(addr, 0),
            self._cdll.rt_log_count(addr, 1),
        )

    @unittest.skipIf(
        _testcapi is None or not hasattr(_testcapi, "with_tp_del"),
        "requires _testcapi.with_tp_del",
    )
    def test_legacy_tp_del_destroy_pairing(self):
        @_testcapi.with_tp_del
        class LegacySimple:
            def __tp_del__(self):
                pass

        kept = []

        @_testcapi.with_tp_del
        class LegacyResurrect:
            def __init__(self):
                self.n = 1

            def __tp_del__(self):
                if self.n > 0:
                    self.n -= 1
                    kept.append(self)

        def run_simple():
            x = LegacySimple()
            a = id(x)
            del x
            gc.collect()
            return a

        def run_resurrect():
            x = LegacyResurrect()
            a = id(x)
            del x
            gc.collect()
            kept.clear()
            gc.collect()
            return a

        self.assertEqual(self._trace_counts(run_simple), (1, 1))
        self.assertEqual(self._trace_counts(run_resurrect), (1, 2))

        if hasattr(_testcapi, "without_gc"):
            @_testcapi.with_tp_del
            @_testcapi.without_gc
            class LegacyNoGC:
                __slots__ = ()

                def __tp_del__(self):
                    pass

            def run_nogc():
                x = LegacyNoGC()
                a = id(x)
                del x
                gc.collect()
                return a

            self.assertEqual(self._trace_counts(run_nogc), (1, 1))

    def test_mbuf_dealloc_destroy_pairing(self):
        class PyBufExporter:
            def __init__(self):
                self.data = bytearray(b"abcde")
                self.releases = 0

            def __buffer__(self, flags):
                return memoryview(self.data)

            def __release_buffer__(self, view):
                self.releases += 1
                view.release()

        exp_deferred = PyBufExporter()

        def run_deferred():
            mv = memoryview(exp_deferred)
            mbufs = [
                o for o in gc.get_referents(mv)
                if type(o).__name__ == "managedbuffer"
            ]
            self.assertEqual(len(mbufs), 1)
            addr = id(mbufs[0])
            del mbufs
            del mv
            gc.collect()
            return addr

        self.assertEqual(self._trace_counts(run_deferred), (1, 1))
        self.assertEqual(exp_deferred.releases, 1)

        exp_explicit = PyBufExporter()

        def run_explicit():
            mv = memoryview(exp_explicit)
            mbufs = [
                o for o in gc.get_referents(mv)
                if type(o).__name__ == "managedbuffer"
            ]
            self.assertEqual(len(mbufs), 1)
            addr = id(mbufs[0])
            del mbufs
            mv.release()
            del mv
            gc.collect()
            return addr

        self.assertEqual(self._trace_counts(run_explicit), (1, 1))
        self.assertEqual(exp_explicit.releases, 1)


@_requires_refcounting
class TestAttributeErrorLazyTpAtomicity(_HelperMixin, unittest.TestCase):
    """Opus R65 Bug 4: AttributeError lazy_tp/args updates must be atomic."""

    @classmethod
    def setUpClass(cls):
        cls._build_helper()

    @classmethod
    def tearDownClass(cls):
        cls._cleanup_helper()

    def _make_lazy_attr_error(self, cls_obj, name):
        try:
            getattr(cls_obj(), name)
        except AttributeError as e:
            e.__traceback__ = None
            return e
        self.fail("expected AttributeError")

    def test_site_a_ensure_args_atomic(self):
        class S(str):
            pass

        class C:
            pass

        n = S("foo")
        e = self._make_lazy_attr_error(C, n)
        e.name = None
        self._pydll.exc_probe_arm(n, e, 0, None)
        del n
        try:
            a = e.args
        finally:
            triggered = self._pydll.exc_probe_disarm()
        self.assertEqual(triggered, 1)
        self.assertIsInstance(a, tuple)
        self.assertEqual(len(a), 1)
        self.assertIn("foo", a[0])

    def test_site_b_args_setter_atomic(self):
        class S(str):
            pass

        class C:
            pass

        n2 = S("C")
        C.__name__ = n2
        e2 = self._make_lazy_attr_error(C, "x")
        C.__name__ = "D"
        self._pydll.exc_probe_arm(n2, e2, 0, None)
        del n2
        try:
            e2.args = (1, 2)
        finally:
            triggered = self._pydll.exc_probe_disarm()
        self.assertEqual(triggered, 1)
        self.assertEqual(e2.args, (1, 2))

    def test_site_b_init_and_capi_setargs_atomic(self):
        class S(str):
            pass

        class C:
            pass

        # BaseException_init / AttributeError.__init__
        n1 = S("C1")
        C.__name__ = n1
        e1 = self._make_lazy_attr_error(C, "y")
        C.__name__ = "D"
        self._pydll.exc_probe_arm(n1, e1, 0, None)
        del n1
        try:
            e1.__init__("reinit")
        finally:
            triggered = self._pydll.exc_probe_disarm()
        self.assertEqual(triggered, 1)
        self.assertEqual(e1.args, ("reinit",))

        # PyException_SetArgs C API
        n2 = S("C2")
        C.__name__ = n2
        e2 = self._make_lazy_attr_error(C, "z")
        C.__name__ = "D"
        self._pydll.exc_probe_arm(n2, e2, 0, None)
        del n2
        try:
            self._pydll.call_set_args(e2, (3, 4))
        finally:
            triggered = self._pydll.exc_probe_disarm()
        self.assertEqual(triggered, 1)
        self.assertEqual(e2.args, (3, 4))

    def test_gc_clear_lazy_attr_error_atomic(self):
        class S(str):
            pass

        class C:
            pass

        gc.collect()
        n = S("CyclicC")
        C.__name__ = n
        e = self._make_lazy_attr_error(C, "w")
        C.__name__ = "D"
        e.obj = e  # self-cycle so GC tp_clear runs on e
        self._pydll.exc_probe_arm(n, e, 1, None)
        del n, e
        try:
            gc.collect()
        finally:
            triggered = self._pydll.exc_probe_disarm()
        self.assertEqual(triggered, 1)

    def test_reentrant_create_during_ensure_args(self):
        class C:
            pass

        # Re-entrant PyException_GetArgs during PyRefTracer_CREATE
        e1 = self._make_lazy_attr_error(C, "attr1")
        self._pydll.exc_probe_arm(None, e1, 2, None)
        try:
            a1 = e1.args
        finally:
            triggered1 = self._pydll.exc_probe_disarm()
        self.assertEqual(triggered1, 1)
        self.assertIsInstance(a1, tuple)
        self.assertEqual(len(a1), 1)
        self.assertIn("attr1", a1[0])

        # Re-entrant PyException_SetArgs during PyRefTracer_CREATE
        e2 = self._make_lazy_attr_error(C, "attr2")
        repl = ("replaced",)
        self._pydll.exc_probe_arm(None, e2, 3, repl)
        try:
            a2 = e2.args
        finally:
            triggered2 = self._pydll.exc_probe_disarm()
        self.assertEqual(triggered2, 1)
        self.assertEqual(a2, repl)


class TestCodeConstantKeyFrozenSet(unittest.TestCase):
    """Opus R65 Bug 6: constant_value_key/intern_constants on frozenset."""

    def test_code_eq_frozenset_hash_retains_gc_objects(self):
        held = []

        class K:
            def __hash__(self):
                for o in gc.get_objects():
                    if type(o) is frozenset and any(
                        type(x) is tuple and len(x) == 2 and type(x[1]) is K
                        for x in o
                    ):
                        held.append(o)
                return id(self) >> 4

        fs = frozenset([K() for _ in range(5)])
        c = (lambda: 0).__code__
        a = c.replace(co_consts=(fs,))
        b = c.replace(co_consts=(fs,))
        self.assertEqual(a, b)
        self.assertEqual(hash(a), hash(b))

    def test_code_intern_constants_frozenset_hash_retains_gc_objects(self):
        held = []

        class K2:
            def __hash__(self):
                for o in gc.get_objects():
                    if type(o) is frozenset and any(type(x) is K2 for x in o):
                        held.append(o)
                return id(self) >> 4

        # Include a non-interned identifier string so intern_constants modifies
        # the frozenset and rebuilds it with PyFrozenSet_New(tmp).
        s = "".join(["intern_r65_", "key"])
        fs = frozenset([s] + [K2() for _ in range(4)])
        c = (lambda: 0).__code__
        a = c.replace(co_consts=(fs,))
        b = c.replace(co_consts=(fs,))
        self.assertEqual(a, b)


class TestDictFromKeysMemory(unittest.TestCase):
    """Opus R65 Bonus: _PyDict_FromKeys must not blow up memory on duplicates."""

    def test_duplicate_inputs_stay_tiny(self):
        cases = [
            ([0] * 100_000, {0: None}),
            ((0,) * 100_000, {0: None}),
            ([0, 1] * 50_000, {0: None, 1: None}),
            (bytes(100_000), {0: None}),
            (bytearray(100_000), {0: None}),
            ("a" * 100_000, {"a": None}),
            ("\xe9" * 100_000, {"\xe9": None}),
            ("\U0001f600" * 100_000, {"\U0001f600": None}),
        ]
        for seq, expected in cases:
            with self.subTest(seq_type=type(seq).__name__, nkeys=len(expected)):
                d = dict.fromkeys(seq)
                self.assertEqual(d, expected)
                self.assertLess(sys.getsizeof(d), 1024)
                self.assertLess(sys.getsizeof(d.copy()), 1024)

                fd = frozendict.fromkeys(seq)
                self.assertEqual(fd, frozendict(expected))
                self.assertLess(sys.getsizeof(fd), 1024)

    def test_distinct_inputs_correct(self):
        d_list = dict.fromkeys(list(range(1000)), 42)
        self.assertEqual(len(d_list), 1000)
        self.assertEqual(d_list[0], 42)
        self.assertEqual(d_list[999], 42)

        d_bytes = dict.fromkeys(bytes(range(256)), 1)
        self.assertEqual(len(d_bytes), 256)
        self.assertEqual(d_bytes[0], 1)
        self.assertEqual(d_bytes[255], 1)

        d_ascii = dict.fromkeys("".join(chr(i) for i in range(128)), 2)
        self.assertEqual(len(d_ascii), 128)
        self.assertEqual(d_ascii["A"], 2)

        fd_list = frozendict.fromkeys(list(range(1000)), 7)
        self.assertEqual(len(fd_list), 1000)
        self.assertEqual(fd_list[500], 7)


if __name__ == "__main__":
    unittest.main()
