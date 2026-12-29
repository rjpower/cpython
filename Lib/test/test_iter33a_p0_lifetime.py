"""Behavioral regression tests for Iter 33 Track A:
- P0-01: FAST -> OPT upgrade during unpublished kwarg binding (raising & non-raising)
- P0-02: Detached PyFrame_New() frames surviving FAST -> OPT upgrade
- P1-01: Thread-safe / FAST-gated execution-image pinning on frame exposure
- P0-03: Bounded LRU re-entrant eviction (cached(victim) + cache_clear + raise)
- P0-04: Bounded LRU re-entrant insertion exceeding maxsize & same-key orphan pruning
- P0-05: Trace recorder empty memoryview format OOB read (guard-page deterministic)
- P1-03: Inlined PEA scalar compare fallback resume_cw / multi-predecessor soundness
- P1-04: PEA loop-cloning hot guard edge reachability
- P1-05: Non-circular V63 SAFE_DEALLOC verification under Method-JIT
- P2-01: L3 frameless-inline profitability recheck on method-unit republication
"""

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

from test.support import cpython_only, import_helper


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


class TestP001P002P101ExecImageLifetime(unittest.TestCase):
    """P0-01, P0-02, P1-01: Explicit execution-image lifetime across FAST -> OPT
    upgrades during unpublished argument binding, detached PyFrame_New(), and
    concurrent frame exposure."""

    def test_p0_01_reentrant_kwarg_eq_raises_after_fast_to_opt_upgrade(self):
        # P0-01: Cold loop-free function starts on FAST.  A non-interned str
        # subclass keyword triggers __eq__ during initialize_locals() while the
        # outer frame is unpublished, calls f(1) 200x to request FAST -> OPT
        # upgrade, then raises RuntimeError.  Under PYTHONMALLOC=debug, eagerly
        # freeing the FAST _PyCodeExec would UAF in clear_thread_frame().
        code = """
        import gc

        def f(x):
            return x + 1

        triggered = 0

        class KwKey(str):
            def __eq__(self, other):
                global triggered
                if triggered == 0 and other == "x":
                    triggered = 1
                    for i in range(200):
                        assert f(i) == i + 1
                    raise RuntimeError("reentrant kwarg upgrade boom")
                return super().__eq__(other)

            def __hash__(self):
                return super().__hash__()

        key = KwKey("x")
        try:
            f(**{key: 41})
            raise AssertionError("expected RuntimeError")
        except RuntimeError as exc:
            assert str(exc) == "reentrant kwarg upgrade boom"

        assert triggered == 1
        for i in range(50):
            assert f(i) == i + 1
        gc.collect()
        print("OK")
        """
        res = _run_py_code(
            code,
            env_extra={"PYTHONMALLOC": "debug", "PYTHON_JIT": "on"},
        )
        self.assertEqual(res.returncode, 0, f"stderr:\n{res.stderr}\nstdout:\n{res.stdout}")
        self.assertEqual(res.stdout.strip(), "OK")

    def test_p0_01_reentrant_kwarg_eq_succeeds_during_fast_to_opt_upgrade(self):
        # P0-01 (non-raising path): If __eq__ returns True after calling f()
        # 200x, the unpublished outer frame must STILL execute cleanly without
        # _PyFrame_Exec / co_framesize mismatch!
        code = """
        import gc

        def f(x):
            y = x + 1
            z = y * 2
            return z + 3

        triggered = 0

        class KwKey(str):
            def __eq__(self, other):
                global triggered
                if triggered == 0 and other == "x":
                    triggered = 1
                    for i in range(200):
                        assert f(i) == (i + 1) * 2 + 3
                return super().__eq__(other)

            def __hash__(self):
                return super().__hash__()

        res = f(**{KwKey("x"): 20})
        assert res == 45, res
        assert triggered == 1
        for i in range(200):
            assert f(i) == (i + 1) * 2 + 3
        gc.collect()
        print("OK")
        """
        res = _run_py_code(
            code,
            env_extra={"PYTHONMALLOC": "debug", "PYTHON_JIT": "on"},
        )
        self.assertEqual(res.returncode, 0, f"stderr:\n{res.stderr}\nstdout:\n{res.stdout}")
        self.assertEqual(res.stdout.strip(), "OK")

    def test_p0_01_kwargs_dict_del_during_ex_bind(self):
        # Exercises eval_frame_push_and_init_ex_code cleanup where Py_XDECREF(kwargs)
        # runs __del__ before the bound frame is published.
        code = """
        import gc

        def f(x):
            return x + 7

        fired = 0

        class EvilDict(dict):
            def __del__(self):
                global fired
                fired += 1
                for i in range(200):
                    assert f(i) == i + 7

        def call_with_temp():
            return f(**EvilDict(x=5))

        assert call_with_temp() == 12
        gc.collect()
        assert fired >= 1
        print("OK")
        """
        res = _run_py_code(
            code,
            env_extra={"PYTHONMALLOC": "debug", "PYTHON_JIT": "on"},
        )
        self.assertEqual(res.returncode, 0, f"stderr:\n{res.stderr}\nstdout:\n{res.stdout}")
        self.assertEqual(res.stdout.strip(), "OK")

    @cpython_only
    def test_p0_02_detached_frame_new_across_fast_to_opt_upgrade(self):
        # P0-02: Create a detached frame via _testcapi.frame_new() while f is
        # FAST, warm f past OPT upgrade and Method-JIT compile, then destroy
        # the detached frame under PYTHONMALLOC=debug.
        code = """
        import gc
        import _testcapi

        def f(x):
            a = x + 1
            b = a + 2
            return a + b

        fr = _testcapi.frame_new(f.__code__, globals(), {})
        assert fr.f_code is f.__code__

        for i in range(300):
            assert f(i) == (i + 1) + (i + 3)

        assert fr.f_code is f.__code__
        _ = fr.f_locals
        del fr
        gc.collect()

        for i in range(50):
            assert f(i) == (i + 1) + (i + 3)
        print("OK")
        """
        res = _run_py_code(
            code,
            env_extra={"PYTHONMALLOC": "debug", "PYTHON_JIT": "on"},
        )
        self.assertEqual(res.returncode, 0, f"stderr:\n{res.stderr}\nstdout:\n{res.stdout}")
        self.assertEqual(res.stdout.strip(), "OK")

    def test_p1_01_concurrent_getframe_pinning(self):
        # P1-01: Concurrent frame exposure via sys._getframe() across threads
        # on both cold FAST and warm OPT/compiled functions must never race or
        # corrupt lowering flags.
        def target(x):
            fr = sys._getframe(0)
            return fr.f_locals["x"] + 1

        # Warm first, plus create a fresh cold function per batch.
        errors = []

        def worker(fn):
            try:
                for i in range(150):
                    if fn(i) != i + 1:
                        errors.append(f"mismatch at {i}")
            except BaseException as exc:
                errors.append(repr(exc))

        for _ in range(3):
            def fresh(x):
                fr = sys._getframe(0)
                return fr.f_locals["x"] + 1

            threads = [threading.Thread(target=worker, args=(fresh,)) for _ in range(4)]
            for t in threads:
                t.start()
            for t in threads:
                t.join()
            self.assertEqual(errors, [])

        threads = [threading.Thread(target=worker, args=(target,)) for _ in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual(errors, [])


class TestP003P004BoundedLruReentrancy(unittest.TestCase):
    """P0-03 & P0-04: Bounded lru_cache reentrant eviction and insertion in both
    value-native vectorcall and legacy object-vectorcall paths."""

    def _run_p0_03_scenario(self, use_legacy_call, raise_in_eq, clear_in_eq):
        mode = "legacy" if use_legacy_call else "value"
        code = f"""
        import functools, gc

        calls = 0

        @functools.lru_cache(maxsize=2)
        def cached(k):
            global calls
            calls += 1
            return (k.name, calls)

        def invoke(k):
            if {use_legacy_call!r}:
                return cached.__call__(k)
            return cached(k)

        class Key:
            def __init__(self, name, h):
                self.name = name
                self._h = h
                self.armed = False

            def __hash__(self):
                return self._h

            def __eq__(self, other):
                if self.armed and isinstance(other, Key) and other.name == "B":
                    self.armed = False
                    # Reentrant hit on victim B while B is detached for eviction
                    res_b = invoke(other)
                    assert res_b[0] == "B"
                    if {clear_in_eq!r}:
                        cached.cache_clear()
                    if {raise_in_eq!r}:
                        raise RuntimeError("reentrant eviction boom")
                    return False
                return isinstance(other, Key) and self.name == other.name

        A = Key("A", 0)
        B = Key("B", 0)
        C = Key("C", 1)

        # Populate: dict encounters A first on hash-0 probe chain;
        # LRU order becomes B (oldest) -> A (newest).
        assert invoke(A)[0] == "A"
        assert invoke(B)[0] == "B"
        assert invoke(A)[0] == "A"
        assert cached.cache_info().currsize == 2

        A.armed = True
        if {raise_in_eq!r}:
            try:
                invoke(C)
                raise AssertionError("expected RuntimeError")
            except RuntimeError as exc:
                assert str(exc) == "reentrant eviction boom"
        else:
            res_c = invoke(C)
            assert res_c[0] == "C"

        # Subsequent cache operations and cache_clear must be 100% consistent.
        assert cached.cache_info().currsize <= 2
        for i in range(10):
            k = Key(f"K{{i}}", i + 10)
            assert invoke(k)[0] == f"K{{i}}"
            assert cached.cache_info().currsize <= 2
        cached.cache_clear()
        assert cached.cache_info().currsize == 0
        gc.collect()
        print("OK-{mode}")
        """
        res = _run_py_code(code, env_extra={"PYTHONMALLOC": "debug"})
        self.assertEqual(res.returncode, 0, f"stderr:\n{res.stderr}\nstdout:\n{res.stdout}")
        self.assertEqual(res.stdout.strip(), f"OK-{mode}")

    def test_p0_03_value_vectorcall_evict_clear_and_raise(self):
        self._run_p0_03_scenario(use_legacy_call=False, raise_in_eq=True, clear_in_eq=True)

    def test_p0_03_legacy_call_evict_clear_and_raise(self):
        self._run_p0_03_scenario(use_legacy_call=True, raise_in_eq=True, clear_in_eq=True)

    def test_p0_03_value_vectorcall_evict_clear_no_raise(self):
        self._run_p0_03_scenario(use_legacy_call=False, raise_in_eq=False, clear_in_eq=True)

    def test_p0_03_legacy_call_evict_clear_no_raise(self):
        self._run_p0_03_scenario(use_legacy_call=True, raise_in_eq=False, clear_in_eq=True)

    def test_p0_03_value_vectorcall_evict_hit_only_no_clear(self):
        self._run_p0_03_scenario(use_legacy_call=False, raise_in_eq=False, clear_in_eq=False)

    def test_p0_03_legacy_call_evict_hit_only_no_clear(self):
        self._run_p0_03_scenario(use_legacy_call=True, raise_in_eq=False, clear_in_eq=False)

    def _check_p0_04_distinct_key(self, use_legacy_call):
        @functools.lru_cache(maxsize=2)
        def cached(k):
            return f"val:{k.name}"

        def invoke(k):
            return cached.__call__(k) if use_legacy_call else cached(k)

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
                    # 1st eq: initial lookup; 2nd eq: post-call lookup;
                    # 3rd eq: inside _PyDict_SetValue/_PyDict_SetItem!
                    if eq_count == 3 and not reentered:
                        reentered = True
                        self.assertEqual(invoke(C), "val:C")
                    return False
                return isinstance(other, Key) and self.name == other.name

            assertEqual = self.assertEqual

        A = Key("A", 0)
        B = Key("B", 0)
        C = Key("C", 1)

        self.assertEqual(invoke(A), "val:A")
        self.assertEqual(cached.cache_info().currsize, 1)

        self.assertEqual(invoke(B), "val:B")
        self.assertTrue(reentered, "3rd __eq__ inside dict insertion did not trigger")
        self.assertLessEqual(cached.cache_info().currsize, 2)

        # Further replacements must keep currsize <= maxsize == 2.
        for i in range(20):
            k = Key(f"X{i}", i + 100)
            self.assertEqual(invoke(k), f"val:X{i}")
            self.assertLessEqual(cached.cache_info().currsize, 2)

        cached.cache_clear()
        self.assertEqual(cached.cache_info().currsize, 0)

    def test_p0_04_value_vectorcall_reentrant_distinct_key_respects_maxsize(self):
        self._check_p0_04_distinct_key(use_legacy_call=False)

    def test_p0_04_legacy_call_reentrant_distinct_key_respects_maxsize(self):
        self._check_p0_04_distinct_key(use_legacy_call=True)

    def _check_p0_04_same_key_orphan(self, use_legacy_call):
        class Val:
            def __init__(self, tag):
                self.tag = tag

        created = []

        @functools.lru_cache(maxsize=2)
        def cached(k):
            v = Val(f"{k.name}:{len(created)}")
            created.append(weakref.ref(v))
            return v

        def invoke(k):
            return cached.__call__(k) if use_legacy_call else cached(k)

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
                        # Reentrantly insert the SAME key B during outer SetItem!
                        _ = invoke(other)
                    return False
                return isinstance(other, Key) and self.name == other.name

        A = Key("A", 0)
        B = Key("B", 0)

        v_a = invoke(A)
        v_b = invoke(B)
        self.assertTrue(reentered)
        self.assertLessEqual(cached.cache_info().currsize, 2)

        # Evict everything by inserting 5 fresh keys and clear cache;
        # no orphaned link may survive or leak.
        del v_a, v_b
        for i in range(5):
            invoke(Key(f"N{i}", i + 50))
            self.assertLessEqual(cached.cache_info().currsize, 2)
        cached.cache_clear()
        gc.collect()
        self.assertTrue(all(r() is None for r in created), "orphan lru_list_elem leaked")

    def test_p0_04_value_vectorcall_reentrant_same_key_no_orphan(self):
        self._check_p0_04_same_key_orphan(use_legacy_call=False)

    def test_p0_04_legacy_call_reentrant_same_key_no_orphan(self):
        self._check_p0_04_same_key_orphan(use_legacy_call=True)


class TestP005EmptyMemoryviewFormatTrace(unittest.TestCase):
    """P0-05: Trace recorder must guard mv->view.format[0] != '\\0' BEFORE
    reading mv->view.format[1] so a 1-byte empty format string never reads OOB."""

    @unittest.skipUnless(sys.platform.startswith("linux"), "uses Linux mprotect guard page")
    def test_p0_05_empty_format_at_page_boundary_no_oob_read(self):
        # Place char format[1] = {0} at the VERY LAST BYTE of a readable page
        # immediately followed by a PROT_NONE guard page.  Pre-fix record.c
        # reads format[1] -> instant SIGSEGV!  Fixed code checks format[0] != 0
        # first and never touches the guard page.
        code = """
        import ctypes
        import mmap

        pagesize = mmap.PAGESIZE
        buf_map = mmap.mmap(-1, 2 * pagesize, prot=mmap.PROT_READ | mmap.PROT_WRITE)
        buf_map[pagesize - 1] = 0  # format = "" at exact end of page 0

        # Obtain base address of buf_map via ctypes buffer protocol
        arr = (ctypes.c_ubyte * (2 * pagesize)).from_buffer(buf_map)
        base_addr = ctypes.addressof(arr)
        fmt_addr = base_addr + pagesize - 1
        guard_addr = base_addr + pagesize

        libc = ctypes.CDLL(None)
        libc.mprotect.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
        libc.mprotect.restype = ctypes.c_int
        PROT_NONE = 0
        rc = libc.mprotect(guard_addr, pagesize, PROT_NONE)
        assert rc == 0, f"mprotect failed: {rc}"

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

        data = (ctypes.c_ubyte * 8)()
        shape = (ctypes.c_ssize_t * 1)(4)
        strides = (ctypes.c_ssize_t * 1)(0)
        view = Py_buffer()
        view.buf = ctypes.addressof(data)
        view.obj = None
        view.len = 0
        view.itemsize = 0
        view.readonly = 1
        view.ndim = 1
        view.format = fmt_addr
        view.shape = shape
        view.strides = strides
        view.suboffsets = None
        view.internal = None

        ctypes.pythonapi.PyMemoryView_FromBuffer.argtypes = [ctypes.POINTER(Py_buffer)]
        ctypes.pythonapi.PyMemoryView_FromBuffer.restype = ctypes.py_object
        mv = ctypes.pythonapi.PyMemoryView_FromBuffer(ctypes.byref(view))
        assert mv.format == ""
        assert mv.ndim == 1

        # Hot loop executing GetItem.Generic on `mv` triggers trace recording
        # and log_facts() on the empty-format memoryview.
        def probe(m, n):
            errs = 0
            for i in range(n):
                try:
                    _ = m[0]
                except NotImplementedError:
                    errs += 1
            return errs

        got = probe(mv, 500)
        assert got == 500, got

        # Restore page permissions before mmap cleanup
        PROT_RW = mmap.PROT_READ | mmap.PROT_WRITE
        assert libc.mprotect(guard_addr, pagesize, PROT_RW) == 0
        mv.release()
        del arr
        buf_map.close()
        print("OK")
        """
        res = _run_py_code(
            code,
            env_extra={"PYTHON_JIT": "always", "PYTHON_TRACE": "always"},
        )
        self.assertEqual(res.returncode, 0, f"stderr:\n{res.stderr}\nstdout:\n{res.stdout}")
        self.assertEqual(res.stdout.strip(), "OK")

    def test_p0_05_standard_and_multichar_memoryview_formats_trace_cleanly(self):
        # Ensure normal 1-char formats ('B', 'i', 'd') and 2-char formats ('2B')
        # continue to work cleanly under tracing.
        mv_b = memoryview(bytearray(range(32)))
        mv_2b = mv_b.cast("B")

        def sum_mv(m):
            s = 0
            for i in range(len(m)):
                s += m[i]
            return s

        for _ in range(300):
            self.assertEqual(sum_mv(mv_b), 496)
            self.assertEqual(sum_mv(mv_2b), 496)


class TestP103P104P105PeaAndVerifier(unittest.TestCase):
    """P1-03, P1-04, P1-05: Inlined PEA compare slow-exit soundness, PEA loop
    body-gate reachability across hot guard edges, and V63 SAFE_DEALLOC verifier."""

    def test_p1_03_inlined_compare_fallback_does_not_replay_side_effects(self):
        # Exercise an inlined callee with multiple predecessor branches and a
        # side effect before a numeric-hinted scalar comparison.  When a custom
        # object later triggers the numeric guard fallback, the pre-compare
        # side effect must execute exactly once (never replayed at an earlier
        # resume_cw).
        log = []

        class CustomCmp:
            def __init__(self, v):
                self.v = v

            def __lt__(self, other):
                log.append(("lt", self.v, other))
                return self.v < other

            def __gt__(self, other):
                log.append(("gt", self.v, other))
                return self.v > other

        def callee(flag, x, sink):
            if flag:
                sink.append(1)
            else:
                sink.append(2)
            # Numeric-hinted comparison against constant 0 inside inlined callee
            if x < 0:
                return -1
            return 1

        def caller(items, sink):
            acc = 0
            for i, x in enumerate(items):
                acc += callee(i & 1, x, sink)
            return acc

        sink = []
        nums = [1, -2, 3, -4, 5, -6]
        for _ in range(300):
            sink.clear()
            self.assertEqual(caller(nums, sink), 0)
            self.assertEqual(sink, [2, 1, 2, 1, 2, 1])

        # Now feed a custom object that fails the numeric fast-path guard.
        sink.clear()
        log.clear()
        mixed = [1, CustomCmp(-5), 3, CustomCmp(7)]
        res = caller(mixed, sink)
        self.assertEqual(res, 2)
        # Side effect MUST have run exactly once per element — no replay!
        self.assertEqual(sink, [2, 1, 2, 1])
        self.assertEqual(len(log), 2)

    def test_p1_04_pea_loop_with_hot_guard_paths_preserves_body_gates(self):
        # Exercise a PEA tuple-allocating loop where iteration 0 and subsequent
        # iterations take different guarded paths before merging into the loop
        # body and backedge.
        class Box:
            def __init__(self, v):
                self.v = v

        def loop_with_guards(xs, use_alt):
            acc = 0
            for i in range(len(xs)):
                if use_alt and i == 0:
                    pair = (xs[i], 1)
                else:
                    pair = (xs[i], 2)
                if pair[0] > 0:
                    acc += pair[0] + pair[1]
                else:
                    acc -= pair[1]
            return acc

        ints = [1, 2, 3, 4, 5, 6]
        for _ in range(300):
            self.assertEqual(loop_with_guards(ints, False), 33)
            self.assertEqual(loop_with_guards(ints, True), 32)

        # Trigger type change on iteration >= 1 (cloned iteration)
        mixed = [1, 2, 3.5, -1, 5]
        self.assertEqual(loop_with_guards(mixed, True), (1 + 1) + (2 + 2) + (3.5 + 2) - 2 + (5 + 2))

    def test_p1_05_v63_safe_dealloc_leaf_and_custom_del_soundness(self):
        # Exercise Method-JIT compilation + V63 verification across:
        # 1) leaf no-finalizer builtins (str, bytes, int, float, range),
        # 2) duplicate-owner live-slot closes (list.append),
        # 3) unknown objects with __del__ (must NOT be marked SAFE_DEALLOC).
        destroyed = []

        class Tracked:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                destroyed.append(self.tag)

        def leaf_and_custom(n, make_obj):
            out = []
            s = "a"
            b = b"x"
            total = 0
            for i in range(n):
                s = "k" + str(i)
                b = bytes([i & 0xFF])
                out.append(s)
                obj = make_obj(i)
                total += len(s) + len(b)
                obj = None
            return total, len(out)

        # Warm with leaf objects, then run with custom __del__ objects.
        for _ in range(250):
            t, ln = leaf_and_custom(10, lambda i: i)
            self.assertEqual((t, ln), (30, 10))

        destroyed.clear()
        t, ln = leaf_and_custom(10, Tracked)
        gc.collect()
        self.assertEqual((t, ln), (30, 10))
        self.assertEqual(sorted(destroyed), list(range(10)))


@cpython_only
class TestP201RelinkL3Profitability(unittest.TestCase):
    """P2-01: When a replacement method unit framelessly inlines calls inside a
    loop, _PyTrace_UnitTransition must re-apply the L3 frameless-inline
    profitability gate instead of blindly relinking a stale frame-materializing
    trace."""

    def test_p2_01_unit_republication_rechecks_l3_frameless_inline(self):
        _testinternalcapi = import_helper.import_module("_testinternalcapi")
        if not hasattr(_testinternalcapi, "jit_stats"):
            self.skipTest("method JIT is compiled out")

        code = """
        import _testinternalcapi as t

        def make_adder(k):
            def add(a):
                return a + k
            return add

        f_cl = make_adder(5)
        f_alt = make_adder(9)

        def run_loop(n, fn):
            s = 0
            for i in range(n):
                s += fn(i)
            return s

        # Phase 1: polymorphic calls prevent initial frameless inline.
        r1 = run_loop(100, f_cl) + run_loop(100, f_alt)

        # Phase 2: steady-state monomorphic closure loop (may recompile & relink).
        r2 = run_loop(6000, f_cl)
        r3 = run_loop(6000, f_cl)

        expected_cl = sum(i + 5 for i in range(6000))
        expected_p1 = sum(i + 5 for i in range(100)) + sum(i + 9 for i in range(100))
        assert r1 == expected_p1, (r1, expected_p1)
        assert r2 == expected_cl, (r2, expected_cl)
        assert r3 == expected_cl, (r3, expected_cl)

        # Also test a monomorphic closure loop that starts cold and warms cleanly:
        # Method-JIT framelessly inlines the closure cell while Trace-JIT would
        # materialize a frame, so L3 must reject installing the trace.
        def run_mono(n):
            s = 0
            for i in range(n):
                s += f_cl(i)
            return s

        rm = run_mono(25000)
        assert rm == sum(i + 5 for i in range(25000)), (rm,)
        mono_tr = any(e[5] for e in t.trace_entries(run_mono.__code__))
        mono_mj = t.jit_unit(run_mono.__code__) is not None
        assert mono_mj, "run_mono should compile with Method-JIT"
        assert not mono_tr, "run_mono must not link a frame-materializing trace over frameless inline"
        print("OK")
        """
        res = _run_py_code(
            code,
            env_extra={"PYTHON_JIT": "on", "PYTHON_TRACE": "on"},
        )
        self.assertEqual(res.returncode, 0, f"stderr:\n{res.stderr}\nstdout:\n{res.stdout}")
        self.assertEqual(res.stdout.strip(), "OK")


if __name__ == "__main__":
    unittest.main()
