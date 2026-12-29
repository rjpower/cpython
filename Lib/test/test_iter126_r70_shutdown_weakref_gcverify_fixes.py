"""Regression tests for Track 126A (Round 70 Opus Bugs 2, 3, 4, 8 + _ctypes fork safety).

Covers:
  - Bug 2: Py_Exit(0) / Py_FinalizeEx() invoked beneath an active Python frame
    keeps synchronous shutdown finalizers enabled at the bookmarked C teardown
    frame/activation while still deferring Py_DECREF inside Python/JIT frames
    pushed by teardown finalizers (_PyGC_Fini, _PyCodec_Fini, _PyAtExit_Fini,
    and subinterpreter teardown).
  - Bug 3: Two-phase weakref clearing in both PyObject_ClearWeakRefs() and
    clear_managed_weakrefs() clears wr_object and detaches wr_callback on all
    peer weakrefs before invoking any callback, even during synchronous
    shutdown (no lost peer callbacks and peer __callback__ is None).
  - Bug 4: make_pre_finalization_calls() drains _PyFinalizerQueue after
    _PyAtExit_Call() and loops while entries remain pending, so atexit callback
    __del__ runs before _PyInterpreterState_SetFinalizing() (sys.is_finalizing()
    is False, Thread.start() succeeds, and late atexit.register() callbacks run).
  - Bug 8: Python/gc_verify.c find_block_owners() validates is_object() before
    reading Py_TYPE(owner)->tp_name (no SIGSEGV on raw PyObject_Malloc blocks)
    and read_mappings() matches only /dev/ pathname prefixes (excluding
    /dev/shm/), avoiding false holes for libraries under */dev/* directories.
  - Bonus: _ctypes KeepRefStack prunes stale KeepRefFrame nodes abandoned by
    other threads across os.fork().
"""

import ctypes
import gc
import os
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest
import weakref

from test import support

try:
    import _interpreters
except ImportError:
    _interpreters = None

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None


def _run_python(code, *, timeout=60):
    return subprocess.run(
        [sys.executable, "-P", "-c", textwrap.dedent(code)],
        capture_output=True,
        text=True,
        timeout=timeout,
    )


class TestBug2PyExitSyncShutdown(unittest.TestCase):
    """Opus Bug 2: Py_Exit(0) beneath an active Python frame."""

    def test_bug2a_pyexit_gc_fini_top_level(self):
        proc = _run_python("""
            import ctypes, gc, os

            class GCDel:
                def __init__(self, write, get_stats, _len):
                    self.write, self.get_stats, self._len = write, get_stats, _len
                def __call__(self, phase, info):
                    pass
                def __del__(self):
                    s = self.get_stats()
                    self.write(1, f"GC_DEL_OK len={self._len(s)}\\n".encode("ascii"))

            gc.callbacks.append(GCDel(os.write, gc.get_stats, len))
            ctypes.pythonapi.Py_Exit(0)
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "GC_DEL_OK len=3")

    def test_bug2a_pyexit_gc_fini_nested_function_frame(self):
        proc = _run_python("""
            import ctypes, gc, os

            class GCDel:
                def __init__(self, write, get_stats, _len):
                    self.write, self.get_stats, self._len = write, get_stats, _len
                def __call__(self, phase, info):
                    pass
                def __del__(self):
                    s = self.get_stats()
                    self.write(1, f"GC_NESTED_OK len={self._len(s)}\\n".encode("ascii"))

            def inner():
                gc.callbacks.append(GCDel(os.write, gc.get_stats, len))
                ctypes.pythonapi.Py_Exit(0)

            def outer():
                inner()

            outer()
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "GC_NESTED_OK len=3")

    def test_bug2b_pyexit_codec_fini(self):
        proc = _run_python("""
            import codecs, ctypes, os

            class SearchFn:
                def __init__(self, write, lookup_error):
                    self.write, self.lookup_error = write, lookup_error
                def __call__(self, name):
                    return None
                def __del__(self):
                    self.lookup_error("strict")
                    self.write(1, b"CODEC_OK\\n")

            codecs.register(SearchFn(os.write, codecs.lookup_error))
            ctypes.pythonapi.Py_Exit(0)
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "CODEC_OK")

    def test_bug2_pyexit_nested_del_in_teardown_frame(self):
        """Nested __del__ triggered inside a teardown __del__'s Python frame."""
        proc = _run_python("""
            import codecs, ctypes, gc, os

            class Inner:
                def __init__(self, write, tag):
                    self.write = write
                    self.tag = tag
                def __del__(self):
                    self.write(1, f"INNER:{self.tag}\\n".encode("ascii"))

            class GCDel:
                def __init__(self, write, get_stats, _len, inner_cls):
                    self.write = write
                    self.get_stats = get_stats
                    self._len = _len
                    self.inner_cls = inner_cls
                def __call__(self, phase, info):
                    pass
                def __del__(self):
                    def run_nested():
                        x = self.inner_cls(self.write, "A")
                        y = self.inner_cls(self.write, "B")
                        del x
                        del y
                    run_nested()
                    s = self.get_stats()
                    self.write(1, f"OUTER_OK:{self._len(s)}\\n".encode("ascii"))

            gc.callbacks.append(GCDel(os.write, gc.get_stats, len, Inner))
            ctypes.pythonapi.Py_Exit(0)
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(
            proc.stdout.strip().splitlines(),
            ["INNER:A", "INNER:B", "OUTER_OK:3"],
        )

    @unittest.skipIf(_interpreters is None, "requires _interpreters")
    def test_bug2_subinterpreter_teardown_from_python_frame(self):
        inner = textwrap.dedent("""\
            import codecs, gc, os

            class GCDel:
                def __init__(self, write, get_stats, _len):
                    self.write, self.get_stats, self._len = write, get_stats, _len
                def __call__(self, phase, info):
                    pass
                def __del__(self):
                    s = self.get_stats()
                    self.write(1, f"SUB_GC_OK len={self._len(s)}\\n".encode("ascii"))

            class SearchFn:
                def __init__(self, write, lookup_error):
                    self.write, self.lookup_error = write, lookup_error
                def __call__(self, name):
                    return None
                def __del__(self):
                    self.lookup_error("strict")
                    self.write(1, b"SUB_CODEC_OK\\n")

            gc.callbacks.append(GCDel(os.write, gc.get_stats, len))
            codecs.register(SearchFn(os.write, codecs.lookup_error))
        """)
        proc = _run_python(f"""
            import _interpreters

            interp = _interpreters.create()
            _interpreters.exec(interp, {inner!r})
            _interpreters.destroy(interp)
            print("MAIN_OK", flush=True)
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        lines = proc.stdout.strip().splitlines()
        self.assertIn("SUB_CODEC_OK", lines)
        self.assertIn("SUB_GC_OK len=3", lines)
        self.assertEqual(lines[-1], "MAIN_OK")


class TestBug3WeakrefTwoPhaseClearing(unittest.TestCase):
    """Opus Bug 3: Two-phase weakref clearing during sync shutdown & normal run."""

    def test_bug3_weakref_sync_shutdown_nonmanaged_and_managed(self):
        inner = textwrap.dedent("""\
            class C:
                pass

            def setup(label, obj):
                box = []
                def cb_first(r, _l=label, _b=box, _w=os.write):
                    other = _b[0]
                    _w(1, f"{_l}:first other_cb={other.__callback__ is not None}\\n".encode())
                    _b.clear()
                def cb_second(r, _l=label, _w=os.write):
                    _w(1, f"{_l}:second\\n".encode())
                w_second = weakref.ref(obj, cb_second)
                w_first = weakref.ref(obj, cb_first)
                box.append(w_second)
                return w_first, box
        """)
        proc = _run_python(f"""
            import os, weakref

            ns = {{"os": os, "weakref": weakref}}
            exec({inner!r}, ns)

            obj_set = {{1, 2, 3}}
            obj_inst = ns["C"]()
            keep1 = ns["setup"]("set", obj_set)
            keep2 = ns["setup"]("inst", obj_inst)
            os.register_at_fork(before=lambda _k=(keep1, keep2): None)
            del keep1, keep2, ns
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(
            proc.stdout.splitlines(),
            [
                "set:first other_cb=False",
                "set:second",
                "inst:first other_cb=False",
                "inst:second",
            ],
        )

    def test_bug3_weakref_many_callbacks_sync_shutdown(self):
        inner = textwrap.dedent("""\
            class C:
                pass

            def setup_many(label, obj, n):
                refs = []
                seen = []
                for i in range(n):
                    def cb(r, _i=i, _l=label, _refs=refs, _seen=seen, _w=os.write, _sum=sum, _len=len):
                        non_none = _sum(1 for w in _refs if w.__callback__ is not None)
                        _seen.append((_i, non_none))
                        _refs.clear()
                        if _i == 0:
                            _w(1, f"{_l}:count={_len(_seen)} bad={_sum(b for _, b in _seen)}\\n".encode())
                    refs.append(weakref.ref(obj, cb))
                return refs
        """)
        proc = _run_python(f"""
            import os, weakref

            ns = {{"os": os, "weakref": weakref}}
            exec({inner!r}, ns)

            s = {{1, 2}}
            c = ns["C"]()
            k1 = ns["setup_many"]("set", s, 24)
            k2 = ns["setup_many"]("inst", c, 24)
            os.register_at_fork(before=lambda _k=(k1, k2): None)
            del k1, k2, ns
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(
            proc.stdout.splitlines(),
            ["set:count=24 bad=0", "inst:count=24 bad=0"],
        )

    def test_bug3_weakref_normal_execution_peer_callback_detached(self):
        class C:
            pass

        class SubRef(weakref.ref):
            pass

        for target_factory in (lambda: {1, 2, 3}, C):
            obj = target_factory()
            log = []
            box = []

            def cb_first(r):
                other = box[0]
                log.append(("first", other.__callback__ is not None, other() is None))
                box.clear()

            def cb_second(r):
                log.append(("second", r.__callback__ is not None, r() is None))

            w_sub_nocb = SubRef(obj)
            w_second = weakref.ref(obj, cb_second)
            w_first = weakref.ref(obj, cb_first)
            box.append(w_second)
            del obj
            self.assertEqual(
                log,
                [("first", False, True), ("second", False, True)],
            )
            self.assertIsNone(w_sub_nocb())
            self.assertIsNone(w_first())


class TestBug4PreFinalizationDrain(unittest.TestCase):
    """Opus Bug 4: make_pre_finalization_calls() drains _PyFinalizerQueue."""

    def test_bug4a_atexit_del_sees_not_finalizing_and_runs_thread(self):
        proc = _run_python("""
            import atexit, sys, threading

            class Callback:
                def __call__(self):
                    pass
                def __del__(self):
                    print("finalizing:", sys.is_finalizing(), flush=True)
                    t = threading.Thread(target=print, args=("thread ran",))
                    t.start()
                    t.join()

            atexit.register(Callback())
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(
            proc.stdout.strip().splitlines(),
            ["finalizing: False", "thread ran"],
        )

    def test_bug4b_atexit_del_reregister_executes(self):
        proc = _run_python("""
            import atexit

            class Callback:
                def __call__(self):
                    pass
                def __del__(self):
                    atexit.register(lambda: print("LATE_ATEXIT_RAN", flush=True))

            atexit.register(Callback())
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "LATE_ATEXIT_RAN")

    def test_bug4_atexit_del_chained_reregister(self):
        proc = _run_python("""
            import atexit, sys

            class ChainCallback:
                def __init__(self, depth):
                    self.depth = depth
                def __call__(self):
                    print(f"CALL:{self.depth}:{sys.is_finalizing()}", flush=True)
                def __del__(self):
                    print(f"DEL:{self.depth}:{sys.is_finalizing()}", flush=True)
                    if self.depth > 1:
                        atexit.register(ChainCallback(self.depth - 1))

            atexit.register(ChainCallback(3))
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(
            proc.stdout.strip().splitlines(),
            [
                "CALL:3:False",
                "DEL:3:False",
                "CALL:2:False",
                "DEL:2:False",
                "CALL:1:False",
                "DEL:1:False",
            ],
        )


@unittest.skipIf(
    _testinternalcapi is None or not hasattr(_testinternalcapi, "gc_verify"),
    "requires _testinternalcapi.gc_verify",
)
class TestBug8GCVerifyFixes(unittest.TestCase):
    """Opus Bug 8: gc_verify find_block_owners() and read_mappings()."""

    def test_bug8a_find_block_owners_skips_raw_pyobject_malloc(self):
        proc = _run_python("""
            import ctypes, _testinternalcapi

            api = ctypes.pythonapi
            for f in (api.PyMem_Malloc, api.PyObject_Malloc):
                f.restype = ctypes.c_void_p
                f.argtypes = [ctypes.c_size_t]
            api.Py_IncRef.argtypes = [ctypes.py_object]
            api.Py_IncRef.restype = None
            Words = ctypes.c_size_t * 4

            def setup():
                victims = [object() for _ in range(4)]
                block = api.PyMem_Malloc(32)
                Words.from_address(block)[:] = [id(v) for v in victims]
                for v in victims:
                    api.Py_IncRef(v)
                raw = api.PyObject_Malloc(32)
                Words.from_address(raw)[:] = [1, 0x10, block, 0]

            def scrub(n=32):
                return scrub(n - 1) if n else None

            setup()
            scrub()
            holes = _testinternalcapi.gc_verify()
            print("holes:", len(holes))
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "holes: 4")

    @unittest.skipUnless(sys.platform == "linux", "Linux /proc/self/maps test")
    def test_bug8b_read_mappings_dev_path_component_no_false_holes(self):
        cc = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
        if cc is None:
            self.skipTest("requires C compiler")
        proc = _run_python(f"""
            import ctypes, os, shutil, subprocess, tempfile, _testinternalcapi

            class Obj:
                pass

            tmp = tempfile.mkdtemp(prefix="test_iter126_gcverify_")
            try:
                def run(sub):
                    d = os.path.join(tmp, sub)
                    os.mkdir(d)
                    with open(f"{{d}}/s.c", "w") as f:
                        f.write("void *slot[8] = {{(void *)1}};\\n")
                    subprocess.check_call(
                        [{cc!r}, "-shared", "-fPIC", f"{{d}}/s.c", "-o", f"{{d}}/s.so"]
                    )
                    lib = ctypes.PyDLL(f"{{d}}/s.so")
                    arr = (ctypes.c_void_p * 8).in_dll(lib, "slot")
                    for i in range(8):
                        o = Obj()
                        ctypes.pythonapi.Py_IncRef(ctypes.py_object(o))
                        arr[i] = id(o)
                        del o
                    return lib, len(_testinternalcapi.gc_verify())

                l1, h1 = run("ok")
                l2, h2 = run("dev")
                print(f"ok_holes={{h1}} dev_holes={{h2}}")
                assert h1 == 0 and h2 == 0, f"false holes: ok={{h1}}, dev={{h2}}"
            finally:
                shutil.rmtree(tmp, ignore_errors=True)
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "ok_holes=0 dev_holes=0")


@unittest.skipUnless(hasattr(os, "fork"), "requires os.fork")
class TestCtypesKeepRefForkSafety(unittest.TestCase):
    """Bonus fork-safety hardening for _ctypes KeepRefStack."""

    def test_keepref_stack_prunes_foreign_thread_frame_after_fork(self):
        proc = _run_python("""
            import ctypes, os, threading

            ready = threading.Event()
            release = threading.Event()

            class Trigger:
                def __del__(self):
                    ready.set()
                    release.wait(5.0)

            class Box(ctypes.Structure):
                _fields_ = [("p", ctypes.POINTER(ctypes.c_int))]

            b = Box()
            x = ctypes.c_int(10)
            y = ctypes.c_int(20)
            b.p = ctypes.pointer(x)
            # Attach Trigger to b._objects so replacing b.p triggers KeepRef_defer
            # releasing the old keep object inside the worker thread.
            b._objects["0"] = (b._objects["0"], Trigger())

            def worker():
                b.p = ctypes.pointer(y)

            t = threading.Thread(target=worker)
            t.start()
            ready.wait(5.0)
            pid = os.fork()
            if pid == 0:
                # Child: perform new KeepRef writes and raw writes without touching
                # the abandoned parent thread's KeepRefFrame pointers.
                b2 = Box()
                z = ctypes.c_int(42)
                b2.p = ctypes.pointer(z)
                ctypes.memset(ctypes.byref(b2), 0, ctypes.sizeof(b2))
                b2.p = ctypes.pointer(z)
                assert b2.p.contents.value == 42
                os._exit(0)
            else:
                release.set()
                t.join(5.0)
                _, status = os.waitpid(pid, 0)
                assert os.WIFEXITED(status) and os.WEXITSTATUS(status) == 0, status
                print("FORK_KEEPREF_OK")
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "FORK_KEEPREF_OK")


if __name__ == "__main__":
    unittest.main()
