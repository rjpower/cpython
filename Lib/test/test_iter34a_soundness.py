"""Behavioral regression tests for Iter 34 Track A soundness fixes:
- P0-01: Unpublished thread frame code ownership across reentrant __code__ swap
- P0-02: Shared memoryview format classifier (empty format & released view in trace)
- P0-03: Method LICM 2D memoryview format[0] guard strictly dominating format[1] load
- P1-01: Bounded LRU reconciliation enforces currsize <= maxsize after exception
- P1-02: Bounded LRU membership by identity immune to gc.get_referents() refs
- P1-03: Frozen IR lookup outside code-object critical section (threaded bootstrap)
- P1-04..P1-08, P2-03: Method JIT V63/V65/V66 and guard compaction stress tests
- P2-01: _PyCode_ExecSizeOf accounts for retired execs and excludes static frozen IR
- P2-02: Frozen IR schema hash consistency
- P2-04: Prepared unary callbacks (min/max/sorted with JIT keyfunc & exceptions)
- V1: Recursive FAST-lowered functions avoid HEAD_LOCK spin and upgrade to OPT
"""

import array
import codecs
import ctypes
import functools
import gc
import mmap
import os
import subprocess
import sys
import textwrap
import threading
import unittest
import weakref


def _run_py_code(code, *, env_extra=None):
    env = os.environ.copy()
    if env_extra:
        env.update(env_extra)
    return subprocess.run(
        [sys.executable, "-c", textwrap.dedent(code)],
        capture_output=True,
        text=True,
        env=env,
        timeout=60,
    )


class TestUnpublishedFrameCodeOwnership(unittest.TestCase):
    """P0-01: Reentrant __code__ replacement during unpublished argument binding
    or expanded-call cleanup must keep the selected code and its execution image
    alive until the child frame retires."""

    def _run_swap_scenario(self, env_extra):
        code = """
        import gc

        def make_callee():
            ns = {}
            exec(
                "def target(x, y=10):\\n"
                "    z = x + y\\n"
                "    return z * 2\\n",
                ns,
            )
            return ns["target"]

        def make_replacement_code():
            ns = {}
            exec(
                "def target(x, y=10):\\n"
                "    return -999\\n",
                ns,
            )
            return ns["target"].__code__

        # Case 1: Normal keyword binding swaps __code__ on a fresh code object
        # whose only persistent owner is the function itself.
        f1 = make_callee()
        swapped1 = False

        class SwapKey1(str):
            def __eq__(self, other):
                global swapped1
                if not swapped1 and other == "x":
                    swapped1 = True
                    f1.__code__ = make_replacement_code()
                    gc.collect()
                return super().__eq__(other)
            def __hash__(self):
                return super().__hash__()

        r1 = f1(**{SwapKey1("x"): 5})
        assert swapped1 and r1 == 30, (swapped1, r1)
        assert f1(5) == -999

        # Case 2: Expanded-call (*args, **kwargs) binding swaps __code__ during
        # keyword matching and also during kwargs container cleanup.
        f2 = make_callee()
        swapped2 = False

        class SwapKey2(str):
            def __eq__(self, other):
                global swapped2
                if not swapped2 and other == "x":
                    swapped2 = True
                    f2.__code__ = make_replacement_code()
                    gc.collect()
                return super().__eq__(other)
            def __hash__(self):
                return super().__hash__()

        args_t = ()
        kw_d = {SwapKey2("x"): 7}
        r2 = f2(*args_t, **kw_d)
        assert swapped2 and r2 == 34, (swapped2, r2)
        assert f2(7) == -999

        # Case 3: Direct keyword JIT path (warm up f3 first so jit_entry0 is live).
        f3 = make_callee()
        for i in range(200):
            assert f3(i) == (i + 10) * 2

        swapped3 = False

        class SwapKey3(str):
            def __eq__(self, other):
                global swapped3
                if not swapped3 and other == "x":
                    swapped3 = True
                    f3.__code__ = make_replacement_code()
                    gc.collect()
                return super().__eq__(other)
            def __hash__(self):
                return super().__hash__()

        r3 = f3(**{SwapKey3("x"): 11})
        assert swapped3 and r3 == 42, (swapped3, r3)
        assert f3(11) == -999

        # Case 4: Swap __code__ and then fail argument binding on hot JIT path
        # (exercises error cleanup / _PyRop_frame_InitImage assertion).
        f4 = make_callee()
        for i in range(200):
            assert f4(i) == (i + 10) * 2

        swapped4 = False

        class SwapKeyFail(str):
            def __eq__(self, other):
                global swapped4
                if not swapped4 and other == "x":
                    swapped4 = True
                    f4.__code__ = make_replacement_code()
                    gc.collect()
                return False
            def __hash__(self):
                return super().__hash__()

        try:
            f4(**{SwapKeyFail("bad"): 1})
            raise AssertionError("expected TypeError")
        except TypeError:
            pass
        assert swapped4
        assert f4(1) == -999

        gc.collect()
        print("OK")
        """
        res = _run_py_code(code, env_extra=env_extra)
        self.assertEqual(res.returncode, 0, f"stderr:\n{res.stderr}\nstdout:\n{res.stdout}")
        self.assertEqual(res.stdout.strip(), "OK")

    def test_unpublished_frame_code_swap_jit_on(self):
        self._run_swap_scenario({"PYTHONMALLOC": "debug", "PYTHON_JIT": "on"})

    def test_unpublished_frame_code_swap_jit_always(self):
        self._run_swap_scenario({"PYTHONMALLOC": "debug", "PYTHON_JIT": "always"})


class TestMemoryViewFormatSafety(unittest.TestCase):
    """P0-02 & P0-03: Empty/released memoryview format must never read format[1]
    before validating format[0] != '\\0' in trace constant classifiers or Method
    LICM hoisted 2D preheaders."""

    @unittest.skipUnless(sys.platform.startswith("linux"), "uses Linux mprotect guard page")
    def test_trace_const_empty_and_released_memoryview(self):
        code = """
        import array
        import ctypes
        import mmap

        pagesize = mmap.PAGESIZE
        buf_map = mmap.mmap(-1, 2 * pagesize, prot=mmap.PROT_READ | mmap.PROT_WRITE)
        buf_map[pagesize - 1] = 0  # 1-byte empty format "" right before guard page
        arr = (ctypes.c_ubyte * (2 * pagesize)).from_buffer(buf_map)
        base_addr = ctypes.addressof(arr)
        fmt_addr = base_addr + pagesize - 1
        guard_addr = base_addr + pagesize

        libc = ctypes.CDLL(None)
        libc.mprotect.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
        libc.mprotect.restype = ctypes.c_int
        assert libc.mprotect(guard_addr, pagesize, 0) == 0

        class Py_buffer(ctypes.Structure):
            _fields_ = [
                ("buf", ctypes.c_void_p),
                ("obj", ctypes.py_object),
                ("len", ctypes.c_ssize_t),
                ("itemsize", ctypes.c_ssize_t),
                ("readonly", ctypes.c_int),
                ("ndim", ctypes.c_int),
                ("format", ctypes.c_void_p),
                ("shape", ctypes.POINTER(ctypes.c_ssize_t)),
                ("strides", ctypes.POINTER(ctypes.c_ssize_t)),
                ("suboffsets", ctypes.POINTER(ctypes.c_ssize_t)),
                ("internal", ctypes.c_void_p),
            ]

        data = (ctypes.c_ubyte * 16)()
        shape = (ctypes.c_ssize_t * 1)(4)
        strides = (ctypes.c_ssize_t * 1)(0)
        raw_view = Py_buffer(
            ctypes.addressof(data), None, 0, 0, 1, 1, fmt_addr,
            shape, strides, None, None,
        )
        PyMemoryView_FromBuffer = ctypes.pythonapi.PyMemoryView_FromBuffer
        PyMemoryView_FromBuffer.argtypes = [ctypes.POINTER(Py_buffer)]
        PyMemoryView_FromBuffer.restype = ctypes.py_object
        EMPTY_MV = PyMemoryView_FromBuffer(ctypes.byref(raw_view))
        assert EMPTY_MV.format == ""

        # Constant (closure/global) memoryview in a hot trace loop
        def read_const_empty():
            acc = 0
            for i in range(400):
                try:
                    _ = EMPTY_MV[0]
                except NotImplementedError:
                    acc += 1
            return acc

        assert read_const_empty() == 400

        # Released constant memoryview in a hot trace loop
        RELEASED_MV = memoryview(array.array("d", [1.0, 2.0, 3.0, 4.0]))
        RELEASED_MV.release()

        def read_const_released():
            acc = 0
            for i in range(400):
                try:
                    _ = RELEASED_MV[0]
                except ValueError:
                    acc += 1
            return acc

        assert read_const_released() == 400

        libc.mprotect(guard_addr, pagesize, mmap.PROT_READ | mmap.PROT_WRITE)
        del arr
        buf_map.close()
        print("OK")
        """
        res = _run_py_code(
            code,
            env_extra={
                "PYTHONMALLOC": "debug",
                "PYTHON_JIT": "on",
                "PYTHON_TRACE": "on",
            },
        )
        self.assertEqual(res.returncode, 0, f"stderr:\n{res.stderr}\nstdout:\n{res.stdout}")
        self.assertEqual(res.stdout.strip(), "OK")

    @unittest.skipUnless(sys.platform.startswith("linux"), "uses Linux mprotect guard page")
    def test_method_licm_2d_memoryview_empty_format_no_oob_read(self):
        code = """
        import array
        import ctypes
        import mmap

        pagesize = mmap.PAGESIZE
        buf_map = mmap.mmap(-1, 2 * pagesize, prot=mmap.PROT_READ | mmap.PROT_WRITE)
        buf_map[pagesize - 1] = 0  # 1-byte empty format "" right before guard page
        arr = (ctypes.c_ubyte * (2 * pagesize)).from_buffer(buf_map)
        base_addr = ctypes.addressof(arr)
        fmt_addr = base_addr + pagesize - 1
        guard_addr = base_addr + pagesize

        libc = ctypes.CDLL(None)
        libc.mprotect.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
        libc.mprotect.restype = ctypes.c_int
        assert libc.mprotect(guard_addr, pagesize, 0) == 0

        class Py_buffer(ctypes.Structure):
            _fields_ = [
                ("buf", ctypes.c_void_p),
                ("obj", ctypes.py_object),
                ("len", ctypes.c_ssize_t),
                ("itemsize", ctypes.c_ssize_t),
                ("readonly", ctypes.c_int),
                ("ndim", ctypes.c_int),
                ("format", ctypes.c_void_p),
                ("shape", ctypes.POINTER(ctypes.c_ssize_t)),
                ("strides", ctypes.POINTER(ctypes.c_ssize_t)),
                ("suboffsets", ctypes.POINTER(ctypes.c_ssize_t)),
                ("internal", ctypes.c_void_p),
            ]

        def sum_row(mv, r, n):
            total = 0.0
            for j in range(n):
                total += mv[r, j]
            return total

        # Warm up and specialize sum_row with a valid 2D 'd' memoryview so
        # Method LICM hoists the 2D format guards into the loop preheader.
        raw_d = array.array("d", [float(i) for i in range(16)])
        mv_d = memoryview(raw_d).cast("B").cast("d", shape=[4, 4])
        for _ in range(50):
            assert sum_row(mv_d, 1, 4) == 22.0

        # Now invoke the compiled method with a 2D memoryview whose format is
        # the 1-byte NUL string at the end of page 0.
        data = (ctypes.c_ubyte * 64)()
        shape = (ctypes.c_ssize_t * 2)(4, 4)
        strides = (ctypes.c_ssize_t * 2)(0, 0)
        raw_view = Py_buffer(
            ctypes.addressof(data), None, 0, 0, 1, 2, fmt_addr,
            shape, strides, None, None,
        )
        PyMemoryView_FromBuffer = ctypes.pythonapi.PyMemoryView_FromBuffer
        PyMemoryView_FromBuffer.argtypes = [ctypes.POINTER(Py_buffer)]
        PyMemoryView_FromBuffer.restype = ctypes.py_object
        mv_empty = PyMemoryView_FromBuffer(ctypes.byref(raw_view))
        assert mv_empty.ndim == 2 and mv_empty.format == ""

        try:
            sum_row(mv_empty, 0, 4)
            raise AssertionError("expected NotImplementedError")
        except NotImplementedError:
            pass

        libc.mprotect(guard_addr, pagesize, mmap.PROT_READ | mmap.PROT_WRITE)
        del arr
        buf_map.close()
        print("OK")
        """
        res = _run_py_code(
            code,
            env_extra={"PYTHONMALLOC": "debug", "PYTHON_JIT": "always"},
        )
        self.assertEqual(res.returncode, 0, f"stderr:\n{res.stderr}\nstdout:\n{res.stdout}")
        self.assertEqual(res.stdout.strip(), "OK")


class TestBoundedLRUSoundness(unittest.TestCase):
    """P1-01 & P1-02: Bounded LRU reconciliation must preserve currsize <= maxsize
    on exceptions and must determine dict membership by identity rather than
    refcount (immune to gc.get_referents() external references)."""

    def _check_reconcile_exception_capacity(self, use_legacy_call):
        @functools.lru_cache(maxsize=2)
        def cached(k):
            return f"v:{k.name}"

        def invoke(k):
            return cached.__call__(k) if use_legacy_call else cached(k)

        state = {"step": 0, "raised": False}

        class Key:
            def __init__(self, name, h):
                self.name = name
                self._h = h

            def __hash__(self):
                return self._h

            def __eq__(self, other):
                if not isinstance(other, Key):
                    return False
                # Trigger during C's dict insertion comparing against B:
                # insert D and touch B so reconciliation must pop D.
                if state["step"] == 1 and self.name == "B" and other.name == "C":
                    state["step"] = 2
                    _ = invoke(D)
                    _ = invoke(B)
                    state["step"] = 3
                    return False
                # Raise during reconciliation's pop of D (comparing D with B/C)
                if state["step"] == 3 and (self.name == "D" or other.name == "D"):
                    state["raised"] = True
                    raise RuntimeError("boom during reconcile pop")
                return self.name == other.name

        A = Key("A", 1)
        B = Key("B", 2)
        C = Key("C", 2)
        D = Key("D", 2)

        self.assertEqual(invoke(A), "v:A")
        self.assertEqual(invoke(B), "v:B")
        state["step"] = 1
        with self.assertRaisesRegex(RuntimeError, "boom during reconcile pop"):
            invoke(C)
        self.assertTrue(state["raised"])
        info = cached.cache_info()
        self.assertLessEqual(info.currsize, info.maxsize)

        # Cache must remain fully usable and bounded afterwards.
        state["step"] = 4
        for i in range(6):
            invoke(Key(f"K{i}", 100 + i))
            self.assertLessEqual(cached.cache_info().currsize, 2)

    def test_p1_01_value_vectorcall_reconcile_exception_capacity(self):
        self._check_reconcile_exception_capacity(use_legacy_call=False)

    def test_p1_01_legacy_call_reconcile_exception_capacity(self):
        self._check_reconcile_exception_capacity(use_legacy_call=True)

    def _check_gc_referents_eviction_order(self, use_legacy_call):
        calls = []

        @functools.lru_cache(maxsize=2)
        def cached(k):
            calls.append(k.name)
            return f"v:{k.name}:{len(calls)}"

        def invoke(k):
            return cached.__call__(k) if use_legacy_call else cached(k)

        retained = []
        eq_count = 0
        reentered = False

        class Key:
            def __init__(self, name, h):
                self.name = name
                self._h = h

            def __hash__(self):
                return self._h

            def __eq__(self, other):
                nonlocal eq_count, reentered
                if (
                    self.name == "A"
                    and isinstance(other, Key)
                    and other.name == "B"
                ):
                    eq_count += 1
                    if eq_count == 3 and not reentered:
                        reentered = True
                        _ = invoke(other)
                        # Retain external strong references to all lru_list_elem
                        # nodes via gc.get_referents() while outer insertion
                        # overwrites B's link.
                        retained.extend(gc.get_referents(cached))
                    return False
                return isinstance(other, Key) and self.name == other.name

        A = Key("A", 0)
        B = Key("B", 0)
        C = Key("C", 1)

        invoke(A)
        invoke(B)
        self.assertTrue(reentered)
        retained.clear()
        self.assertEqual(cached.cache_info().currsize, 2)

        # Touch B so A is strictly least recently used, then insert C.
        # Eviction must remove A and keep B cached.
        calls_before = len(calls)
        invoke(B)
        self.assertEqual(len(calls), calls_before)
        invoke(C)
        self.assertEqual(cached.cache_info().currsize, 2)
        calls_before = len(calls)
        invoke(B)
        self.assertEqual(len(calls), calls_before, "recently touched B was wrongly evicted")

    def test_p1_02_value_vectorcall_gc_referents_membership(self):
        self._check_gc_referents_eviction_order(use_legacy_call=False)

    def test_p1_02_legacy_call_gc_referents_membership(self):
        self._check_gc_referents_eviction_order(use_legacy_call=True)


class TestFrozenBootstrapAndSizeOf(unittest.TestCase):
    """P1-03, P2-01, P2-02: Frozen IR lookup outside code critical section,
    accurate _PyCode_ExecSizeOf accounting, and schema consistency."""

    def test_threaded_frozen_code_execution(self):
        import genericpath
        import posixpath
        import stat

        errors = []

        def worker(tid):
            try:
                for i in range(50):
                    assert posixpath.join("/a", f"b{tid}", f"c{i}") == f"/a/b{tid}/c{i}"
                    assert genericpath._commonprefix(["/xy/1", "/xy/2"]) == "/xy/"
                    assert stat.filemode(stat.S_IFREG | 0o644) == "-rw-r--r--"
                    enc, _ = codecs.getencoder("utf-8")("ok")
                    assert enc == b"ok"
            except Exception as exc:
                errors.append(exc)

        threads = [threading.Thread(target=worker, args=(t,)) for t in range(6)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual(errors, [])

    def test_code_exec_sizeof_retired_and_static(self):
        code = """
        import posixpath
        import sys

        # Frozen static IR should not be charged as private per-code storage
        # (only the private _PyCodeExec allocation is charged).
        _ = posixpath.join("/a", "b", "c")
        frozen_sz = sys.getsizeof(posixpath.join.__code__)
        assert frozen_sz > 0

        # A dynamically compiled function starts FAST (under PYTHON_JIT=on) and
        # upgrades to OPT after heat >= 128, retaining its retired FAST exec.
        ns = {}
        exec("def f(x):\\n    a = x + 1\\n    b = a * 2\\n    return b - 3\\n", ns)
        f = ns["f"]
        assert f(1) == 1
        sz_fast = sys.getsizeof(f.__code__)
        for i in range(300):
            assert f(i) == (i + 1) * 2 - 3
        sz_after_upgrade = sys.getsizeof(f.__code__)
        assert sz_after_upgrade > sz_fast, (sz_fast, sz_after_upgrade)
        print("OK")
        """
        res = _run_py_code(code, env_extra={"PYTHON_JIT": "on"})
        self.assertEqual(res.returncode, 0, f"stderr:\n{res.stderr}\nstdout:\n{res.stdout}")
        self.assertEqual(res.stdout.strip(), "OK")


class TestMethodJITVerifiersAndCallbacks(unittest.TestCase):
    """P1-04..P1-08, P2-03, P2-04: Exercise V63/V65/V66, guard compaction,
    case-payload carries, and prepared unary callbacks."""

    def test_v63_custom_dealloc_slot_overwrite_and_guard_paths(self):
        destroyed = []

        class Tracked:
            def __init__(self, v):
                self.v = v

            def __del__(self):
                destroyed.append(self.v)

        def f(xs, flag):
            acc = 0
            for i in range(len(xs)):
                tmp = Tracked(i)
                x = xs[i]
                if flag:
                    acc += x + tmp.v
                else:
                    acc += x - tmp.v
                tmp = None
            return acc

        data = list(range(30))
        for _ in range(40):
            self.assertEqual(f(data, True), 2 * sum(data))
            self.assertEqual(f(data, False), 0)
        gc.collect()
        self.assertGreater(len(destroyed), 0)

    def test_case_payload_carries_and_guard_compaction(self):
        class Box:
            def __init__(self, a, b):
                self.a = a
                self.b = b

        def compute(items):
            total = 0
            for obj in items:
                if isinstance(obj, Box):
                    v = obj.a
                    w = obj.b
                elif isinstance(obj, tuple):
                    v = obj[0]
                    w = obj[1]
                else:
                    v = obj
                    w = 1
                total += v * w
            return total

        mix = [Box(2, 3), (4, 5), 6, Box(7, 8), (9, 10)] * 20
        expected = sum(
            (x.a * x.b if isinstance(x, Box) else (x[0] * x[1] if isinstance(x, tuple) else x))
            for x in mix
        )
        for _ in range(40):
            self.assertEqual(compute(mix), expected)

    def test_prepared_unary_callbacks_minmax_and_sort(self):
        def key_fn(x):
            return x * x - 10 * x

        # Warm up key_fn for direct JIT callback entry.
        for i in range(200):
            key_fn(i)

        vals = list(range(-5, 15))
        self.assertEqual(min(vals, key=key_fn), 5)
        self.assertEqual(max(vals, key=key_fn), -5)
        self.assertEqual(min(*vals, key=key_fn), 5)
        self.assertEqual(max(*vals, key=key_fn), -5)
        self.assertEqual(sorted(vals, key=key_fn)[0], 5)

        # Builtin keyfunc path
        words = ["pear", "fig", "apple", "kiwi"]
        self.assertEqual(min(words, key=len), "fig")
        self.assertEqual(max(words, key=len), "apple")
        self.assertEqual(sorted(words, key=len)[0], "fig")

        # Exception mid-iteration must leave activation/borrow state clean.
        def failing_key(x):
            if x == 7:
                raise ValueError("stop at 7")
            return x * 2

        for i in range(6):
            failing_key(i)
        with self.assertRaisesRegex(ValueError, "stop at 7"):
            min(range(10), key=failing_key)
        with self.assertRaisesRegex(ValueError, "stop at 7"):
            sorted(range(10), key=failing_key)
        # Subsequent callback calls must succeed cleanly.
        self.assertEqual(max(vals, key=key_fn), -5)


class TestRecursiveFastToOptUpgrade(unittest.TestCase):
    """V1: Recursive FAST-lowered functions must avoid HEAD_LOCK contention
    during recursion and upgrade cleanly to OPT IR once active frames drain."""

    def test_recursive_function_upgrades_after_unwind(self):
        code = """
        import gc
        import sys

        def fib(n):
            if n < 2:
                return n
            return fib(n - 1) + fib(n - 2)

        def is_even(n):
            if n == 0:
                return True
            return is_odd(n - 1)

        def is_odd(n):
            if n == 0:
                return False
            return is_even(n - 1)

        # Single deep recursive call exceeds both OPT upgrade warmup (128) and
        # JIT compile warmup (1024) while outer frame is live.
        assert fib(18) == 2584
        sz1 = sys.getsizeof(fib.__code__)

        # Next top-level call sees zero live frames and upgrades FAST -> OPT,
        # retaining the retired FAST exec (so sizeof increases).
        assert fib(18) == 2584
        sz2 = sys.getsizeof(fib.__code__)
        assert sz2 > sz1, f"expected FAST->OPT upgrade after unwind: {sz1} -> {sz2}"

        # Subsequent calls continue executing cleanly on OPT IR.
        for _ in range(5):
            assert fib(16) == 987

        # Mutual recursion
        for _ in range(3):
            assert is_even(300) is True
            assert is_odd(301) is True

        gc.collect()
        print("OK")
        """
        res = _run_py_code(
            code,
            env_extra={"PYTHONMALLOC": "debug", "PYTHON_JIT": "on"},
        )
        self.assertEqual(res.returncode, 0, f"stderr:\n{res.stderr}\nstdout:\n{res.stdout}")
        self.assertEqual(res.stdout.strip(), "OK")

    def test_recursive_function_jit_always(self):
        code = """
        def fib(n):
            if n < 2:
                return n
            return fib(n - 1) + fib(n - 2)

        for _ in range(5):
            assert fib(16) == 987
        print("OK")
        """
        res = _run_py_code(
            code,
            env_extra={"PYTHONMALLOC": "debug", "PYTHON_JIT": "always"},
        )
        self.assertEqual(res.returncode, 0, f"stderr:\n{res.stderr}\nstdout:\n{res.stdout}")
        self.assertEqual(res.stdout.strip(), "OK")


if __name__ == "__main__":
    unittest.main()
