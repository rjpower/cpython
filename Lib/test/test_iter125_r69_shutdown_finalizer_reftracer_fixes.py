"""Regression tests for Iter 125B (Round 69 Neon R69-N01..N07 & Opus Bugs 1, 2, 4, 7, 8).

Covers:
  Part 1 — Synchronous-shutdown finalizer & callback execution during C
  interpreter teardown (main interpreter and subinterpreters):
    - Opus Bug 1a/1b & Neon R69-N03: Python/codecs.c:_PyCodec_Fini()
      (registered search function & cached codec __del__ + weakref callback).
    - Neon R69-N04: Python/gc.c:_PyGC_Fini()
      (gc.callbacks & gc.garbage __del__ calling gc.get_stats()).
    - Opus Bug 2 & Neon R69-N05: Modules/atexitmodule.c:_PyAtExit_Fini()
      (late-registered atexit callback __del__ calling atexit._ncallbacks()
      and atexit.register()).
    - Neon R69-N06: Python/Python-ast.c:_PyAST_Fini()
      (ast.AST attribute __del__ calling compile(..., ast.PyCF_ONLY_AST)).
    - Opus Bug 7: Python/pystate.c:interpreter_clear()
      (sys.monitoring callback __del__ registering a callback in a later slot).
    - Opus Bug 8a/8b: Python/pylifecycle.c:finalize_modules_delete_special()
      and finalize_remove_modules() (builtins._ and sys.modules attribute
      __del__ ordering).
    - Deep linked-list __del__ chain freed during shutdown (no C-stack overflow).

  Part 2 — PyRefTracer_DESTROY & py_dealloc_gc_deep() fixes:
    - Neon R69-N07: Objects/object.c:py_dealloc_gc_deep() checks
      _PyFinalizerQueue_IsReleasing() so release_finalized() never deposits a
      releasing object into tstate->delete_later (0 double legacy tp_del).
    - Neon R69-N01 & Opus Bug 4: Objects/object.c:py_dealloc_will_defer_finalizer()
      via _Py_TPDEALLOC_DEFERS_FINALIZER on all in-tree
      PyObject_CallFinalizerFromDealloc() C types (_io.{FileIO,BufferedReader,
      BufferedWriter,BufferedRandom,TextIOWrapper}, _asyncio.{Future,Task},
      _socket.socket, _sqlite3.Connection, posix.ScandirIterator) — 0 premature
      DESTROY on peer rescue, 1x DESTROY on real death; non-deferring types
      (_io.{BytesIO,StringIO,BufferedRWPair}, xxlimited.Xxo,
      xxlimited_3_13.Xxo) still emit DESTROY cleanly 1x.
    - Neon R69-N02: Python/finalizer_queue.c & Python/gc.c preserve
      already_tracked across PYMEM_DOMAIN_RAW OOM spill for both stdlib GC
      types and unregistered third-party GC extension types calling
      PyObject_CallFinalizerFromDealloc() (0 duplicate DESTROY).
"""

import asyncio
from collections import Counter
import ctypes
import functools
import gc
import io
import os
import shutil
import socket
import subprocess
import sys
import sysconfig
import tempfile
import textwrap
import unittest
import warnings
import weakref

from test import support

try:
    import _testcapi
except ImportError:
    _testcapi = None

try:
    import _interpreters
except ImportError:
    _interpreters = None

try:
    import _sqlite3
except ImportError:
    _sqlite3 = None

try:
    import xxlimited
except ImportError:
    xxlimited = None

try:
    import xxlimited_3_13
except ImportError:
    xxlimited_3_13 = None


_HELPER_C = r"""
#include <stdint.h>
#include <stddef.h>

/* ---- Single-target reftracer probe ---- */
static uintptr_t g_single_target = 0;
static uintptr_t g_single_type = 0;
static int g_single_count = 0;

void rt_reset(uintptr_t ptr, uintptr_t tp) {
    g_single_target = ptr;
    g_single_type = tp;
    g_single_count = 0;
}

int rt_destroy_count(void) {
    return g_single_count;
}

int rt_cb(void *obj, int event, void *data) {
    (void)data;
    if (event == 1 && (uintptr_t)obj == g_single_target) {
        if (g_single_type != 0) {
            uintptr_t ob_type =
                *(const uintptr_t *)((const char *)obj + sizeof(uintptr_t));
            if (ob_type != g_single_type) {
                return 0;
            }
        }
        g_single_count++;
    }
    return 0;
}

/* ---- Multi-target reftracer probe ---- */
#define MAX_TARGETS 512
static uintptr_t g_targets[MAX_TARGETS];
static int g_counts[MAX_TARGETS];
static int g_ntargets = 0;

void rtm_clear(void) {
    g_ntargets = 0;
}

void rtm_add(uintptr_t ptr) {
    if (g_ntargets < MAX_TARGETS) {
        g_targets[g_ntargets] = ptr;
        g_counts[g_ntargets] = 0;
        g_ntargets++;
    }
}

int rtm_get(int idx) {
    return (idx >= 0 && idx < g_ntargets) ? g_counts[idx] : -1;
}

int rtm_cb(void *obj, int event, void *data) {
    (void)data;
    if (event != 1) {
        return 0;
    }
    uintptr_t p = (uintptr_t)obj;
    for (int i = 0; i < g_ntargets; i++) {
        if (g_targets[i] == p) {
            g_counts[i]++;
            break;
        }
    }
    return 0;
}

/* ---- PYMEM_DOMAIN_RAW OOM injector ---- */
typedef struct {
    void *ctx;
    void* (*malloc)(void *ctx, size_t size);
    void* (*calloc)(void *ctx, size_t nelem, size_t elsize);
    void* (*realloc)(void *ctx, void *ptr, size_t new_size);
    void (*free)(void *ctx, void *ptr);
} PyMemAllocatorEx;

extern void PyMem_GetAllocator(int domain, PyMemAllocatorEx *allocator);
extern void PyMem_SetAllocator(int domain, PyMemAllocatorEx *allocator);

static PyMemAllocatorEx g_saved;
static int g_fail = 0;
static int g_fail_count = 0;

static void *f_malloc(void *ctx, size_t sz) {
    (void)ctx;
    if (g_fail) {
        g_fail_count++;
        return NULL;
    }
    return g_saved.malloc(g_saved.ctx, sz);
}

static void *f_calloc(void *ctx, size_t n, size_t sz) {
    (void)ctx;
    if (g_fail) {
        g_fail_count++;
        return NULL;
    }
    return g_saved.calloc(g_saved.ctx, n, sz);
}

static void *f_realloc(void *ctx, void *p, size_t sz) {
    (void)ctx;
    if (g_fail) {
        g_fail_count++;
        return NULL;
    }
    return g_saved.realloc(g_saved.ctx, p, sz);
}

static void f_free(void *ctx, void *p) {
    (void)ctx;
    g_saved.free(g_saved.ctx, p);
}

void raw_oom_install(void) {
    g_fail = 0;
    g_fail_count = 0;
    PyMem_GetAllocator(0 /* PYMEM_DOMAIN_RAW */, &g_saved);
    PyMemAllocatorEx hook = {NULL, f_malloc, f_calloc, f_realloc, f_free};
    PyMem_SetAllocator(0, &hook);
}

void raw_oom_set(int on) {
    g_fail = on;
}

int raw_oom_count(void) {
    return g_fail_count;
}

void raw_oom_uninstall(void) {
    g_fail = 0;
    PyMem_SetAllocator(0, &g_saved);
}
"""

_EXT_GC_DEFER_C = r"""
#include "Python.h"

typedef struct {
    PyObject_HEAD
    PyObject *ref;
} ExtGCDeferObject;

static int
ext_traverse(PyObject *self, visitproc visit, void *arg)
{
    Py_VISIT(((ExtGCDeferObject *)self)->ref);
    return 0;
}

static int
ext_clear(PyObject *self)
{
    Py_CLEAR(((ExtGCDeferObject *)self)->ref);
    return 0;
}

static void
ext_finalize(PyObject *self)
{
    (void)self;
}

static void
ext_dealloc(PyObject *self)
{
    if (PyObject_CallFinalizerFromDealloc(self) < 0) {
        return;
    }
    PyObject_GC_UnTrack(self);
    (void)ext_clear(self);
    Py_TYPE(self)->tp_free(self);
}

static PyType_Slot ext_slots[] = {
    {Py_tp_dealloc, ext_dealloc},
    {Py_tp_traverse, ext_traverse},
    {Py_tp_clear, ext_clear},
    {Py_tp_finalize, ext_finalize},
    {Py_tp_new, PyType_GenericNew},
    {0, NULL},
};

static PyType_Spec ext_spec = {
    .name = "_ext_gc_defer.ExtGCDefer",
    .basicsize = sizeof(ExtGCDeferObject),
    .flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,
    .slots = ext_slots,
};

static struct PyModuleDef ext_module = {
    PyModuleDef_HEAD_INIT,
    "_ext_gc_defer",
    NULL,
    -1,
    NULL,
};

PyMODINIT_FUNC
PyInit__ext_gc_defer(void)
{
    PyObject *m = PyModule_Create(&ext_module);
    if (m == NULL) {
        return NULL;
    }
    PyObject *tp = PyType_FromModuleAndSpec(m, &ext_spec, NULL);
    if (tp == NULL) {
        Py_DECREF(m);
        return NULL;
    }
    if (PyModule_AddObject(m, "ExtGCDefer", tp) < 0) {
        Py_DECREF(tp);
        Py_DECREF(m);
        return NULL;
    }
    return m;
}
"""


def _find_cc():
    for name in ("cc", "gcc", "clang"):
        path = shutil.which(name)
        if path:
            return path
    return None


def _run_python(code, timeout=30):
    proc = subprocess.run(
        [sys.executable, "-P", "-c", textwrap.dedent(code)],
        capture_output=True,
        text=True,
        timeout=timeout,
    )
    return proc


def _run_in_subinterp(code, timeout=30):
    wrapper = f"""
    import _interpreters
    interp = _interpreters.create()
    _interpreters.run_string(interp, {textwrap.dedent(code)!r})
    _interpreters.destroy(interp)
    """
    return _run_python(wrapper, timeout=timeout)


class TestShutdownSyncFinalizers(unittest.TestCase):
    """Part 1: Synchronous finalizer/callback execution during C shutdown."""

    def test_codec_fini_search_fn_del(self):
        # Opus Bug 1a & Neon R69-N03
        code = """
        import codecs, os
        codecs.lookup("cp1252")
        class CodecSearcher:
            def __init__(self, write, lookup_error, lookup):
                self.write = write
                self.lookup_error = lookup_error
                self.lookup = lookup
            def __call__(self, name):
                return None
            def __del__(self):
                e = self.lookup_error("strict")
                c = self.lookup("cp1252")
                self.write(1, f"CODEC_DEL_OK:{c is not None}:{e is not None}\\n".encode("ascii"))
        codecs.register(CodecSearcher(os.write, codecs.lookup_error, codecs.lookup))
        """
        proc = _run_python(code)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("CODEC_DEL_OK:True:True", proc.stdout)
        if _interpreters is not None:
            sub = _run_in_subinterp(code)
            self.assertEqual(sub.returncode, 0, sub.stderr)
            self.assertIn("CODEC_DEL_OK:True:True", sub.stdout)

    def test_codec_fini_search_cache_del(self):
        # Opus Bug 1b
        code = r"""
        import codecs, os, textwrap
        ns = {
            "__name__": "late",
            "lookup_error": codecs.lookup_error,
            "write": os.write,
        }
        exec(textwrap.dedent(r'''
            class CachedItem:
                def __del__(self, lookup_error=lookup_error, write=write):
                    e = lookup_error("strict")
                    write(1, f"CACHE_OK:{e is not None}\n".encode("ascii"))

            def search(name):
                if name == "r69_custom_codec":
                    return (lambda x: x, lambda x: x, None, CachedItem())
                return None
        '''), ns)
        codecs.register(ns["search"])
        codecs.lookup("r69_custom_codec")
        ns.clear()
        """
        proc = _run_python(code)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("CACHE_OK:True", proc.stdout)
        if _interpreters is not None:
            sub = _run_in_subinterp(code)
            self.assertEqual(sub.returncode, 0, sub.stderr)
            self.assertIn("CACHE_OK:True", sub.stdout)

    def test_codec_fini_weakref_callback(self):
        # Weakref callback (no __del__) queued during _PyCodec_Fini
        code = """
        import codecs, os, weakref
        write = os.write
        lookup_error = codecs.lookup_error
        class SearchObj:
            def __call__(self, name):
                return None
        obj = SearchObj()
        def on_dead(ref, w=write, le=lookup_error):
            e = le("strict")
            w(1, f"WR_CODEC_OK:{e is not None}\\n".encode("ascii"))
        wr = weakref.ref(obj, on_dead)
        # Keep wr alive in a second search function cleared after obj
        class Holder:
            def __init__(self, r):
                self.r = r
            def __call__(self, name):
                return None
        codecs.register(Holder(wr))
        codecs.register(obj)
        del obj, wr, on_dead, SearchObj, Holder
        """
        proc = _run_python(code)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("WR_CODEC_OK:True", proc.stdout)

    def test_gc_fini_callbacks_and_garbage_del(self):
        # Neon R69-N04 (both gc.callbacks and gc.garbage)
        for target in ("callbacks", "garbage"):
            with self.subTest(target=target):
                code = f"""
                import gc, os
                class GCDel:
                    def __init__(self, write, get_stats, _len):
                        self.write = write
                        self.get_stats = get_stats
                        self._len = _len
                    def __call__(self, phase, info):
                        pass
                    def __del__(self):
                        s = self.get_stats()
                        self.write(1, f"GC_DEL_OK len={{self._len(s)}}\\n".encode("ascii"))
                gc.{target}.append(GCDel(os.write, gc.get_stats, len))
                """
                proc = _run_python(code)
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertIn("GC_DEL_OK len=3", proc.stdout)
                if _interpreters is not None:
                    sub = _run_in_subinterp(code)
                    self.assertEqual(sub.returncode, 0, sub.stderr)
                    self.assertIn("GC_DEL_OK len=3", sub.stdout)

    @unittest.skipUnless(hasattr(os, "register_at_fork"), "requires os.register_at_fork")
    def test_atexit_fini_ncallbacks_and_register_del(self):
        # Opus Bug 2 & Neon R69-N05
        code_ncallbacks = """
        import atexit, os
        class LateCb:
            def __init__(self, write, ncallbacks):
                self.write = write
                self.ncallbacks = ncallbacks
            def __call__(self):
                pass
            def __del__(self):
                n = self.ncallbacks()
                self.write(1, f"ATEXIT_DEL_OK n={n}\\n".encode("ascii"))
        class ForkHook:
            def __init__(self, cb, register):
                self.cb = cb
                self.register = register
            def __call__(self):
                pass
            def __del__(self):
                self.register(self.cb)
        os.register_at_fork(before=ForkHook(LateCb(os.write, atexit._ncallbacks), atexit.register))
        """
        proc = _run_python(code_ncallbacks)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("ATEXIT_DEL_OK n=0", proc.stdout)
        if _interpreters is not None:
            sub = _run_in_subinterp(code_ncallbacks)
            self.assertEqual(sub.returncode, 0, sub.stderr)
            self.assertIn("ATEXIT_DEL_OK n=0", sub.stdout)

        code_register = r"""
        import atexit, os, textwrap
        ns = {"__name__": "late", "register": atexit.register, "write": os.write, "f": len}
        exec(textwrap.dedent(r'''
            class Inner:
                def __call__(self):
                    pass
                def __del__(self, register=register, write=write, f=f):
                    register(f)
                    write(1, b"inner ok\n")

            class Outer:
                def __call__(self):
                    pass
                def __del__(self, register=register, Inner=Inner):
                    register(Inner())
        '''), ns)
        os.register_at_fork(before=ns.pop("Outer")())
        ns.clear()
        """
        proc2 = _run_python(code_register)
        self.assertEqual(proc2.returncode, 0, proc2.stderr)
        self.assertIn("inner ok", proc2.stdout)
        if _interpreters is not None:
            sub2 = _run_in_subinterp(code_register)
            self.assertEqual(sub2.returncode, 0, sub2.stderr)
            self.assertIn("inner ok", sub2.stdout)

    def test_ast_fini_compile_del(self):
        # Neon R69-N06
        code = """
        import ast, os
        class AstHook:
            def __init__(self, write, comp, flag, typ):
                self.write = write
                self.comp = comp
                self.flag = flag
                self.typ = typ
            def __del__(self):
                tree = self.comp("1 + 2", "<x>", "eval", self.flag)
                self.write(1, f"AST_DEL_OK={self.typ(tree).__name__}\\n".encode("ascii"))
        ast.AST._r69_hook = AstHook(os.write, compile, ast.PyCF_ONLY_AST, type)
        """
        proc = _run_python(code)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("AST_DEL_OK=Expression", proc.stdout)
        if _interpreters is not None:
            sub = _run_in_subinterp(code)
            self.assertEqual(sub.returncode, 0, sub.stderr)
            self.assertIn("AST_DEL_OK=Expression", sub.stdout)

    def test_pystate_monitoring_clear_late_register(self):
        # Opus Bug 7
        code = """
        import os, sys
        M = sys.monitoring
        class Late:
            def __call__(self, *a):
                pass
            def __del__(self, write=os.write):
                write(1, b"late finalized\\n")
        class Early:
            def __init__(self):
                self.late = Late()
            def __call__(self, *a):
                pass
            def __del__(self, reg=M.register_callback, line=M.events.LINE):
                reg(0, line, self.late)
        M.use_tool_id(0, "t")
        M.register_callback(0, M.events.PY_START, Early())
        """
        proc = _run_python(code)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("late finalized", proc.stdout)

    def test_pylifecycle_builtins_underscore_drain(self):
        # Opus Bug 8a
        code = """
        import builtins, sys
        class D:
            def __del__(self):
                print("meta_path_is_none:", sys.meta_path is None, "path_is_none:", sys.path is None)
        builtins._ = D()
        """
        proc = _run_python(code)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("meta_path_is_none: False path_is_none: False", proc.stdout)

    def test_pylifecycle_remove_modules_drain(self):
        # Opus Bug 8b
        code = """
        import sys, types
        class D:
            def __del__(self):
                print("m_in:", "m" in sys.modules, "os_val:", sys.modules.get("os", "MISSING"))
        m = types.ModuleType("m")
        m.d = D()
        sys.modules["m"] = m
        del m
        """
        proc = _run_python(code)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("m_in: True", proc.stdout)
        self.assertNotIn("MISSING", proc.stdout)

    def test_shutdown_deep_del_chain(self):
        # Deep linked list of __del__ objects freed inside _PyCodec_Fini must
        # not overflow the C stack and must complete while codecs are intact.
        code = """
        import codecs, os
        count = [0]
        class Node:
            def __init__(self, nxt, lookup_error, write, count_box, is_tail=False):
                self.nxt = nxt
                self.lookup_error = lookup_error
                self.write = write
                self.count_box = count_box
                self.is_tail = is_tail
            def __call__(self, name):
                return None
            def __del__(self):
                self.count_box[0] += 1
                if self.is_tail:
                    e = self.lookup_error("strict")
                    self.write(1, f"DEEP_OK:{self.count_box[0]}:{e is not None}\\n".encode("ascii"))
        head = Node(None, codecs.lookup_error, os.write, count, is_tail=True)
        for _ in range(3000):
            head = Node(head, codecs.lookup_error, os.write, count, is_tail=False)
        codecs.register(head)
        del head
        """
        proc = _run_python(code, timeout=60)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("DEEP_OK:3001:True", proc.stdout)


class TestPyDeallocGcDeepAndReftracer(unittest.TestCase):
    """Part 2: R69-N07, R69-N01/Opus Bug 4, and R69-N02."""

    @classmethod
    def setUpClass(cls):
        cls._tmpdir = None
        cls._helper_so = None
        cls._ext_dir = None
        cc = _find_cc()
        if cc is None or sys.platform == "win32":
            return
        cls._tmpdir = tempfile.TemporaryDirectory(prefix="iter125b_rt_")
        c_path = os.path.join(cls._tmpdir.name, "helper.c")
        so_path = os.path.join(cls._tmpdir.name, "helper.so")
        with open(c_path, "w") as f:
            f.write(_HELPER_C)
        res = subprocess.run(
            [cc, "-shared", "-fPIC", "-O2", c_path, "-o", so_path],
            capture_output=True,
            text=True,
        )
        if res.returncode == 0:
            cls._helper_so = so_path

        inc = sysconfig.get_path("include")
        plat_inc = sysconfig.get_path("platinclude")
        if inc and os.path.exists(os.path.join(inc, "Python.h")):
            ext_c = os.path.join(cls._tmpdir.name, "_ext_gc_defer.c")
            ext_so = os.path.join(
                cls._tmpdir.name,
                "_ext_gc_defer" + (sysconfig.get_config_var("EXT_SUFFIX") or ".so"),
            )
            with open(ext_c, "w") as f:
                f.write(_EXT_GC_DEFER_C)
            cmd = [cc, "-shared", "-fPIC", "-O2", f"-I{inc}"]
            if plat_inc and plat_inc != inc:
                cmd.append(f"-I{plat_inc}")
            cmd.extend([ext_c, "-o", ext_so])
            res2 = subprocess.run(cmd, capture_output=True, text=True)
            if res2.returncode == 0:
                cls._ext_dir = cls._tmpdir.name

    @classmethod
    def tearDownClass(cls):
        if cls._tmpdir is not None:
            cls._tmpdir.cleanup()

    @unittest.skipIf(_testcapi is None, "requires _testcapi")
    def test_r69_n07_py_dealloc_gc_deep_no_double_tp_del(self):
        # Run in subprocess so sys.setrecursionlimit(1000000) is isolated.
        code = """
        import functools, gc, sys, _testcapi
        del_counts = {}

        @_testcapi.with_tp_del
        class Legacy:
            def __init__(self, tag):
                self.tag = tag
                del_counts[tag] = 0
            def __tp_del__(self):
                tag = getattr(self, "tag", None)
                if tag is not None:
                    del_counts[tag] += 1

        N_FRAMES = 40
        N_PADS = 8
        batches = [
            tuple(Legacy(f"f{i}_p{p}_{j}") for j in range(3))
            for i in range(N_FRAMES) for p in range(N_PADS)
        ]
        sys.setrecursionlimit(1000000)
        frame_idx = [0]

        def drop_slot(slot):
            batches[slot] = None

        padded_droppers = []
        fn = drop_slot
        for p in range(N_PADS):
            padded_droppers.append(fn)
            fn = functools.partial(lambda f, s: f(s), fn)

        class CStackProbe:
            def __eq__(self, other):
                try:
                    return CStackProbe() == CStackProbe()
                except RecursionError:
                    fi = frame_idx[0]
                    if fi < N_FRAMES:
                        frame_idx[0] = fi + 1
                        for p in range(N_PADS):
                            try:
                                padded_droppers[p](fi * N_PADS + p)
                            except RecursionError:
                                pass
                    raise

        try:
            CStackProbe() == CStackProbe()
        except RecursionError:
            pass

        batches.clear()
        gc.collect()
        bad = {k: v for k, v in del_counts.items() if v != 1}
        assert not bad, f"double/missing tp_del: {list(bad.items())[:6]}"
        print("N07_OK")
        """
        proc = _run_python(code, timeout=60)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("N07_OK", proc.stdout)

    def test_r69_n01_bug4_rescued_core_c_types_reftracer(self):
        if self._helper_so is None:
            self.skipTest("C compiler unavailable for reftracer helper")

        lib = ctypes.CDLL(self._helper_so)
        lib.rt_reset.argtypes = [ctypes.c_uint64, ctypes.c_uint64]
        lib.rt_destroy_count.restype = ctypes.c_int

        set_tracer = ctypes.pythonapi.PyRefTracer_SetTracer
        set_tracer.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        set_tracer.restype = ctypes.c_int
        cb_ptr = ctypes.cast(lib.rt_cb, ctypes.c_void_p)

        def check_rescued(name, make_obj, cleanup):
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", ResourceWarning)
                obj = make_obj()
                tid = id(obj)
                tp_id = id(type(obj))
                rescued = []
                wr = weakref.ref(obj)

                class Rescuer:
                    def __del__(self):
                        o = wr()
                        if o is not None:
                            rescued.append(o)

                pair = (obj, Rescuer())
                del obj
                lib.rt_reset(tid, tp_id)
                self.assertEqual(set_tracer(cb_ptr, None), 0)
                try:
                    del pair
                    after_rescue = lib.rt_destroy_count()
                    alive = len(rescued)
                    while rescued:
                        cleanup(rescued.pop())
                    gc.collect()
                    after_final = lib.rt_destroy_count()
                finally:
                    set_tracer(None, None)
            self.assertEqual(
                (alive, after_rescue, after_final),
                (1, 0, 1),
                f"{name}: alive={alive} after_rescue={after_rescue} after_final={after_final}",
            )

        loop = asyncio.new_event_loop()
        try:
            def mk_fut():
                f = loop.create_future()
                f.set_exception(ValueError("x"))
                return f

            check_rescued("_asyncio.Future", mk_fut, lambda o: o.exception())
            check_rescued(
                "_io.FileIO",
                lambda: io.FileIO(os.devnull, "rb"),
                lambda o: o.close(),
            )
            check_rescued(
                "_io.BufferedReader",
                lambda: io.BufferedReader(io.BytesIO(b"abc")),
                lambda o: o.close(),
            )
            check_rescued(
                "_io.BufferedWriter",
                lambda: io.BufferedWriter(io.BytesIO()),
                lambda o: o.close(),
            )
            check_rescued(
                "_io.BufferedRandom",
                lambda: io.BufferedRandom(io.BytesIO(b"abc")),
                lambda o: o.close(),
            )
            check_rescued(
                "_io.TextIOWrapper",
                lambda: io.TextIOWrapper(io.BytesIO(b"abc")),
                lambda o: o.close(),
            )
            check_rescued(
                "_socket.socket",
                lambda: socket.socket(socket.AF_INET, socket.SOCK_DGRAM),
                lambda o: o.close(),
            )
            if _sqlite3 is not None:
                # sqlite3.Connection does not support weakrefs; rescue via
                # gc.get_objects() from the peer finalizer instead.
                conn = _sqlite3.connect(":memory:")
                tid = id(conn)
                tp_id = id(type(conn))
                rescued = []

                class GCRescuer:
                    def __del__(self):
                        for o in gc.get_objects():
                            if id(o) == tid:
                                rescued.append(o)
                                break

                pair = (conn, GCRescuer())
                del conn
                lib.rt_reset(tid, tp_id)
                self.assertEqual(set_tracer(cb_ptr, None), 0)
                try:
                    del pair
                    after_rescue = lib.rt_destroy_count()
                    alive = len(rescued)
                    while rescued:
                        rescued.pop().close()
                    gc.collect()
                    after_final = lib.rt_destroy_count()
                finally:
                    set_tracer(None, None)
                self.assertEqual(
                    (alive, after_rescue, after_final),
                    (1, 0, 1),
                    f"_sqlite3.Connection: alive={alive} after_rescue={after_rescue} after_final={after_final}",
                )
        finally:
            loop.close()

    def test_non_deferring_and_non_gc_c_types_destroy_once(self):
        if self._helper_so is None:
            self.skipTest("C compiler unavailable for reftracer helper")

        lib = ctypes.CDLL(self._helper_so)
        lib.rt_reset.argtypes = [ctypes.c_uint64, ctypes.c_uint64]
        lib.rt_destroy_count.restype = ctypes.c_int

        set_tracer = ctypes.pythonapi.PyRefTracer_SetTracer
        set_tracer.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        set_tracer.restype = ctypes.c_int
        cb_ptr = ctypes.cast(lib.rt_cb, ctypes.c_void_p)

        cases = [
            ("_io.BytesIO", lambda: io.BytesIO(b"abc")),
            ("_io.StringIO", lambda: io.StringIO("abc")),
            (
                "_io.BufferedRWPair",
                lambda: io.BufferedRWPair(io.BytesIO(b"a"), io.BytesIO()),
            ),
            ("posix.ScandirIterator", lambda: os.scandir(".")),
        ]
        if xxlimited is not None:
            cases.append(("xxlimited.Xxo", lambda: xxlimited.new()))
        if xxlimited_3_13 is not None:
            cases.append(("xxlimited_3_13.Xxo", lambda: xxlimited_3_13.new()))

        for name, make_obj in cases:
            with self.subTest(name=name):
                with warnings.catch_warnings():
                    warnings.simplefilter("ignore", ResourceWarning)
                    obj = make_obj()
                    lib.rt_reset(id(obj), id(type(obj)))
                    self.assertEqual(set_tracer(cb_ptr, None), 0)
                    try:
                        del obj
                        gc.collect()
                        count = lib.rt_destroy_count()
                    finally:
                        set_tracer(None, None)
                self.assertEqual(count, 1, f"{name}: destroy count={count}")

    def test_r69_n02_raw_oom_spill_no_double_destroy(self):
        if self._helper_so is None:
            self.skipTest("C compiler unavailable for raw OOM helper")

        # Test both stdlib _io.BufferedReader (R69-N02 exact repro) and an
        # unregistered third-party GC extension type (which enters spill_dying
        # with already_tracked == true).
        cases = [("BufferedReader", "io.BufferedReader(io.BytesIO(b'abc'))", "")]
        if self._ext_dir is not None:
            cases.append(
                (
                    "ExtGCDefer",
                    "_ext_gc_defer.ExtGCDefer()",
                    f"import sys; sys.path.insert(0, {self._ext_dir!r}); import _ext_gc_defer",
                )
            )

        for label, expr, setup_stmt in cases:
            with self.subTest(kind=label):
                code = f"""
                import ctypes, gc, io
                from collections import Counter
                {setup_stmt}

                lib = ctypes.CDLL({self._helper_so!r})
                lib.rtm_add.argtypes = [ctypes.c_uint64]
                lib.rtm_get.argtypes = [ctypes.c_int]
                lib.rtm_get.restype = ctypes.c_int
                lib.raw_oom_set.argtypes = [ctypes.c_int]
                lib.raw_oom_count.restype = ctypes.c_int

                set_tracer = ctypes.pythonapi.PyRefTracer_SetTracer
                set_tracer.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
                set_tracer.restype = ctypes.c_int
                cb_ptr = ctypes.cast(lib.rtm_cb, ctypes.c_void_p)

                N = 200
                objs = tuple({expr} for _ in range(N))
                lib.rtm_clear()
                for o in objs:
                    lib.rtm_add(id(o))
                del o

                oom_set = lib.raw_oom_set
                lib.raw_oom_install()
                assert set_tracer(cb_ptr, None) == 0
                try:
                    oom_set(1)
                    objs = None
                    fails = lib.raw_oom_count()
                    oom_set(0)
                    gc.collect()
                finally:
                    lib.raw_oom_uninstall()
                    set_tracer(None, None)

                dist = sorted(Counter(lib.rtm_get(i) for i in range(N)).items())
                assert dist == [(1, N)], (fails, dist)
                print(f"N02_OK:{{fails}}:{{dist}}")
                """
                proc = _run_python(code, timeout=60)
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertIn("N02_OK:", proc.stdout)


if __name__ == "__main__":
    unittest.main()
