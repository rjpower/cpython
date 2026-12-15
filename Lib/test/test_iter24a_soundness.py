"""Regression tests for Iter 24A: soundness abstractions, compile-time
verifiers, P0-1..P0-5 & P1-1/P1-3/P1-4/P1-5 fixes, and _det_bucket codegen."""

import ctypes
import gc
import operator
import os
import subprocess
import sys
import unittest
import weakref

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None


# Module-level global mutated in TestMulAndMaskGuardSoundness (P0-4)
_P04_MASK = 0xFF
_P04_SAME_MASK = 0xFF


def _p04_mul_mask(a, b):
    return (a * b) & _P04_MASK


def _p04_mul_mask_same_ebb(a, b):
    x = a * b
    m = _P04_SAME_MASK
    return x & m


def _det_bucket(s, mod):
    h = 2166136261
    for ch in s:
        h = ((h ^ ord(ch)) * 16777619) & 0xFFFFFFFF
    return h % mod


def _det_bucket_ref(s, mod):
    h = 2166136261
    for ch in s:
        h = ((h ^ ord(ch)) * 16777619) % (1 << 32)
    return h % mod


class TestBufferLeasePureC(unittest.TestCase):
    """P0-1: _PyBuffer_IsPureC must reject PEP 688 Python __buffer__ classes
    in _PyRop_BufferLeaseAcquire2D / Buffer{Get,Set}{1,2}D."""

    def test_pep688_buffer_2d_zero_trip_and_ntrip(self):
        calls = []

        class PyBuf2D:
            def __init__(self):
                self._raw = bytearray(8 * 4)
                self._mv = memoryview(self._raw).cast("d", (2, 2))

            def __buffer__(self, flags):
                calls.append("get")
                return self._mv

            def __release_buffer__(self, view):
                calls.append("rel")

            def __setitem__(self, idx, val):
                self._mv[idx] = val

            def __getitem__(self, idx):
                return self._mv[idx]

        def fill_2d(b, n):
            for i in range(n):
                b[i, 0] = 1.5
                b[i, 1] = 2.5

        # Warm up Tier-2 JIT-M with a C 2D memoryview so LICM hoists the 2D lease
        mv = memoryview(bytearray(8 * 4)).cast("d", (2, 2))
        for _ in range(300):
            fill_2d(mv, 2)

        # 0-trip call on PEP 688 class must NOT invoke __buffer__ / __release_buffer__
        pb = PyBuf2D()
        fill_2d(pb, 0)
        self.assertEqual(calls, [])

        # N-trip call must succeed cleanly via fallback without honesty crashes
        fill_2d(pb, 2)
        self.assertEqual(pb[0, 0], 1.5)
        self.assertEqual(pb[1, 1], 2.5)

    def test_pep688_buffer_exception_not_swallowed(self):
        class RaisingBuf2D:
            def __buffer__(self, flags):
                raise RuntimeError("pep688_boom")

            def __setitem__(self, idx, val):
                # Trigger memoryview(self) so __buffer__ runs on actual store
                memoryview(self)

        def fill_2d(b, n):
            for i in range(n):
                b[i, 0] = 1.0
                b[i, 1] = 2.0

        mv = memoryview(bytearray(8 * 4)).cast("d", (2, 2))
        for _ in range(300):
            fill_2d(mv, 2)

        rb = RaisingBuf2D()
        # 0-trip must NOT trigger __buffer__ or raise
        fill_2d(rb, 0)
        # 1-trip must propagate RuntimeError("pep688_boom"), never swallow it
        with self.assertRaisesRegex(RuntimeError, "pep688_boom"):
            fill_2d(rb, 1)

    def test_pep688_reentrant_buffer_lease(self):
        mv_inner = memoryview(bytearray(8 * 4)).cast("d", (2, 2))

        def fill_2d(b, n):
            for i in range(n):
                b[i, 0] = 3.0
                b[i, 1] = 4.0

        for _ in range(300):
            fill_2d(mv_inner, 2)

        class ReentrantBuf2D:
            def __init__(self):
                self._raw = bytearray(8 * 4)
                self._mv = memoryview(self._raw).cast("d", (2, 2))

            def __buffer__(self, flags):
                # Re-entrantly enter the leased loop with a pure C memoryview
                fill_2d(mv_inner, 2)
                return self._mv

            def __setitem__(self, idx, val):
                with memoryview(self) as m:
                    m[idx] = val

            def __getitem__(self, idx):
                return self._mv[idx]

        rb = ReentrantBuf2D()
        fill_2d(rb, 2)
        self.assertEqual(rb[0, 0], 3.0)
        self.assertEqual(rb[1, 1], 4.0)
        self.assertEqual(mv_inner[1, 1], 4.0)


class TestDomColdRejoinAndLicmSoundness(unittest.TestCase):
    """P0-2 & P0-3: hot guard -> hot/cold rejoin min_d_guard_k soundness and
    unified CFG edge rewiring (succ[] + guard_targets[])."""

    def test_hot_guard_cold_rejoin_dom_soundness(self):
        class A:
            __slots__ = ("x",)

            def __init__(self, x):
                self.x = x

        class B:
            __slots__ = ("x",)

            def __init__(self, x):
                self.x = x

        class C:
            def __init__(self, x):
                self.x = x

        def poly_rejoin(objs):
            total = 0
            for o in objs:
                # Polymorphic attr load creates hot guard edges + cold rejoin
                v = o.x
                if isinstance(o, A):
                    v += 10
                else:
                    v += 1
                total += v + o.x
            return total

        a_objs = [A(i) for i in range(20)]
        b_objs = [B(i) for i in range(20)]
        c_objs = [C(i) for i in range(20)]
        mixed = [A(1), B(2), C(3), A(4), B(5), C(6)] * 5

        for _ in range(120):
            self.assertEqual(poly_rejoin(a_objs), sum(2 * i + 10 for i in range(20)))
            self.assertEqual(poly_rejoin(b_objs), sum(2 * i + 1 for i in range(20)))
            self.assertEqual(poly_rejoin(c_objs), sum(2 * i + 1 for i in range(20)))
        self.assertEqual(
            poly_rejoin(mixed),
            5 * ((2 + 10) + (4 + 1) + (6 + 1) + (8 + 10) + (10 + 1) + (12 + 1)),
        )

    def test_licm_guarded_loop_entry_and_tpl_def(self):
        def guarded_entry_loop(flag, seq, mv, n):
            acc = 0.0
            if flag:
                # Hot guard path entering the loop header with hoisted chains/lease
                acc += seq[0]
            else:
                acc += 1.0
            for i in range(n):
                mv[i, 0] = acc + float(i)
                mv[i, 1] = float(seq[i])
            return mv[n - 1, 0] + mv[n - 1, 1] if n > 0 else acc

        mv = memoryview(bytearray(32 * 2 * 8)).cast("d", (32, 2))
        seq = [i * 2 for i in range(32)]
        for _ in range(200):
            r1 = guarded_entry_loop(True, seq, mv, 10)
            r2 = guarded_entry_loop(False, seq, mv, 10)
            self.assertEqual(r1, (0.0 + 9.0) + 18.0)
            self.assertEqual(r2, (1.0 + 9.0) + 18.0)
        # Tuple instead of list triggers guard failure before loop entry
        r3 = guarded_entry_loop(True, tuple(seq), mv, 10)
        self.assertEqual(r3, (0.0 + 9.0) + 18.0)


class TestMulAndMaskGuardSoundness(unittest.TestCase):
    """P0-4, P0-5, and _det_bucket 3 codegen bugs."""

    def test_p04_global_mask_mutation_after_mul(self):
        global _P04_MASK
        _P04_MASK = 0xFF
        a = 10**10
        b = 10**10
        for _ in range(400):
            self.assertEqual(_p04_mul_mask(a, b), (a * b) & 0xFF)
        _P04_MASK = 0xFFFF
        try:
            got = _p04_mul_mask(a, b)
            want = (a * b) & 0xFFFF
            self.assertEqual(got, want, f"got {got:#x}, want {want:#x}")
        finally:
            _P04_MASK = 0xFF

    def test_p04_same_ebb_global_mask_mutation(self):
        global _P04_SAME_MASK
        _P04_SAME_MASK = 0xFF
        a = 10**10
        b = 10**10
        for _ in range(400):
            self.assertEqual(_p04_mul_mask_same_ebb(a, b), (a * b) & 0xFF)
        _P04_SAME_MASK = 0xFFFF
        try:
            got = _p04_mul_mask_same_ebb(a, b)
            want = (a * b) & 0xFFFF
            self.assertEqual(got, want, f"got {got:#x}, want {want:#x}")
        finally:
            _P04_SAME_MASK = 0xFF

    def test_p05_mul_mask_rewrite_with_many_arg_op_in_same_ebb(self):
        def mul_and_many_args(a, b, s):
            # str.count(sub, start, end) / str.replace(old, new, count) emit >4-arg IR ops
            n = s.count("a", 0, 10)
            m = len(s.replace("a", "b", 2))
            return ((a * b) & 0xFFFFFFFF) + n + m

        a = 10**10
        b = 10**10
        s = "abacaa"
        expected = ((a * b) & 0xFFFFFFFF) + s.count("a", 0, 10) + len(s.replace("a", "b", 2))
        for _ in range(400):
            self.assertEqual(mul_and_many_args(a, b, s), expected)

    def test_det_bucket_correctness_and_ir_codegen(self):
        samples = [
            "",
            "a",
            "feature_segment_channel_fold_42",
            "unicode_\u00e9_\u2603_test",
            "x" * 200,
        ]
        for _ in range(250):
            for s in samples:
                self.assertEqual(_det_bucket(s, 1024), _det_bucket_ref(s, 1024))

        # Verify in a clean subprocess with PYTHON_METHOD_DUMP=ir that _det_bucket
        # compiles with fused 64-bit mul+mask, single arith.And in the hot XOR/MUL
        # block, constant-folded 16777619 (no runtime val.ScaledIndex on constant),
        # and no dead val.FromIntScaled re-tag after arith.Xor.
        code = (
            "def _det_bucket(s, mod):\n"
            "    h = 2166136261\n"
            "    for ch in s:\n"
            "        h = ((h ^ ord(ch)) * 16777619) & 0xFFFFFFFF\n"
            "    return h % mod\n"
            "for _ in range(400):\n"
            "    r = _det_bucket('feature_segment_channel_fold_42', 1024)\n"
            "assert r == _det_bucket('feature_segment_channel_fold_42', 1024)\n"
        )
        env = dict(
            os.environ,
            PYTHON_JIT="1",
            PYTHON_METHOD_DUMP="ir",
            PYTHON_METHOD_DUMP_FILTER="_det_bucket",
        )
        proc = subprocess.run(
            [sys.executable, "-c", code],
            capture_output=True,
            text=True,
            env=env,
            check=True,
        )
        dump = proc.stdout + proc.stderr
        # Extract the last IR dump for the hot XOR+MUL+AND block
        idx = dump.rfind("Binary.Int_NB_XOR")
        self.assertGreaterEqual(idx, 0, f"missing _det_bucket IR dump:\n{dump[:1000]}")
        end_idx = dump.find("\n  B", idx + 1)
        xor_blk = dump[idx:end_idx] if end_idx > idx else dump[idx:]
        # Fused 64-bit arith.Mul must be present (no arith.MulChecked left)
        self.assertIn("arith.Mul ", xor_blk)
        self.assertNotIn("arith.MulChecked", xor_blk)
        # Constant 16777619 must be folded directly into trace.Const
        self.assertIn("trace.Const #16777619", xor_blk)
        # Single arith.And (#4294967295) and no dead val.FromIntScaled re-tag
        self.assertEqual(xor_blk.count("arith.And "), 1, xor_blk)
        self.assertNotIn("val.FromIntScaled", xor_blk)
        # Must jump directly to Jump.Warm (bypassing redundant B42 AND block!)
        self.assertIn("-> jump(B7)", xor_blk)


class TestLeaveObservingMultiFrame(unittest.TestCase):
    """P1-1: _PyEval_PrepareLeaveObserving must walk the full ancestor chain."""

    def test_monitoring_observed_ancestor_across_multiple_unobserved_frames(self):
        events = []

        def inner_d(x):
            s = 0
            for i in range(x):
                s += i
            return s

        def mid_c(x):
            return inner_d(x) + 1

        def mid_b(x):
            return mid_c(x) + 1

        def outer_a(x):
            v1 = mid_b(x)
            v2 = v1 * 2
            return v2 + 1

        tool_id = sys.monitoring.DEBUGGER_ID
        sys.monitoring.use_tool_id(tool_id, "test_iter24a_p11")
        try:
            def on_line(code, lineno):
                events.append((code.co_name, lineno))

            sys.monitoring.register_callback(
                tool_id, sys.monitoring.events.LINE, on_line
            )
            sys.monitoring.set_local_events(
                tool_id, outer_a.__code__, sys.monitoring.events.LINE
            )
            # Run multiple times so inner unobserved frames warm up & leave observing
            for _ in range(30):
                events.clear()
                res = outer_a(50)
                self.assertEqual(res, (sum(range(50)) + 2) * 2 + 1)
                # outer_a executes 3 lines: v1 = ..., v2 = ..., return ...
                # Returning from mid_b -> outer_a MUST stay in observing mode so
                # lines after the call (v2 = ... and return ...) are never dropped!
                self.assertGreaterEqual(len(events), 3, f"dropped LINE events: {events}")
                self.assertTrue(all(name == "outer_a" for name, _ in events))
        finally:
            sys.monitoring.set_local_events(tool_id, outer_a.__code__, 0)
            sys.monitoring.register_callback(tool_id, sys.monitoring.events.LINE, None)
            sys.monitoring.free_tool_id(tool_id)


class TestTypeDeallocVersionCache(unittest.TestCase):
    """P1-3: type_dealloc clears type_version_cache before weakrefs / XDECREF."""

    def test_heap_type_dealloc_with_weakref_and_attr_lookup(self):
        callbacks = []

        def probe(obj):
            return obj.val

        for i in range(80):
            cls = type(f"DynType_{i}", (), {"val": i})
            inst = cls()
            for _ in range(30):
                self.assertEqual(probe(inst), i)

            def _cb(ref, idx=i):
                # Allocate and look up a fresh type inside weakref teardown
                tmp = type(f"Tmp_{idx}", (), {"val": -idx})
                callbacks.append(probe(tmp()))

            wr = weakref.ref(cls, _cb)
            del inst
            del cls
            gc.collect()
            self.assertIsNone(wr())

        self.assertEqual(len(callbacks), 80)


class TestSetMaterializeIterLen(unittest.TestCase):
    """P1-4: _PySetIterObject shared layout and accurate si->len on materialization."""

    def test_set_iteration_mid_loop_mutation_and_length_hint(self):
        # 1. Verify set size-change detection under hot JIT iteration
        def mutate_mid_loop(s):
            seen = 0
            for x in s:
                seen += 1
                if seen == 3:
                    s.add(999999)
            return seen

        for _ in range(60):
            s = set(range(10))
            with self.assertRaisesRegex(RuntimeError, "Set changed size during iteration"):
                mutate_mid_loop(s)

        # 2. Verify set iterator __length_hint__ decreases accurately
        s = set(range(20))
        it = iter(s)
        self.assertEqual(operator.length_hint(it), 20)
        for consumed in range(1, 21):
            next(it)
            self.assertEqual(operator.length_hint(it), 20 - consumed)

        # 3. Trigger mid-loop set iterator materialization via sys.monitoring
        # (forces ForIter.Set -> ForIterStep materialization in rop_externs_ops.c)
        tool_id = sys.monitoring.PROFILER_ID
        sys.monitoring.use_tool_id(tool_id, "test_iter24a_set")
        try:
            def iterate_with_hook(st, toggle):
                acc = 0
                for idx, val in enumerate(st):
                    acc += val
                    if idx == 4 and toggle:
                        sys.monitoring.set_local_events(
                            tool_id, iterate_with_hook.__code__,
                            sys.monitoring.events.LINE,
                        )
                return acc

            sys.monitoring.register_callback(
                tool_id, sys.monitoring.events.LINE, lambda c, l: None
            )
            big = set(range(40))
            expected = sum(big)
            for _ in range(80):
                self.assertEqual(iterate_with_hook(big, False), expected)
            self.assertEqual(iterate_with_hook(big, True), expected)
        finally:
            sys.monitoring.set_local_events(tool_id, iterate_with_hook.__code__, 0)
            sys.monitoring.register_callback(tool_id, sys.monitoring.events.LINE, None)
            sys.monitoring.free_tool_id(tool_id)


class TestCVarargsCheckResultAndFreelist(unittest.TestCase):
    """P1-5: call.CVarargs* uses _Py_FREELIST_ALLOC_VAR_UNCOUNTED_GC and
    preserves the callable name in SystemError from _Py_CheckFunctionResult."""

    def test_varargs_freelist_1arg_gc_safety(self):
        # Exercise 1-arg METH_VARARGS fast path (tuples[0] recycling) with GC
        # across tracked and untracked arguments.
        import math

        def call_varargs_loop(fn, items):
            out = 0
            for x in items:
                out += len(fn(x))
            return out

        # str.encode / format / ctypes or built-in METH_VARARGS
        import binascii
        data = [b"abc", b"defg", b"hijkl"] * 30
        for _ in range(80):
            got = call_varargs_loop(binascii.hexlify, data)
            self.assertEqual(got, 30 * (6 + 8 + 10))
        gc.collect()
        _ = math.sqrt(4.0)

    def test_varargs_null_without_error_preserves_function_name(self):
        # Py_DEBUG aborts with Py_FatalError in _Py_CheckFunctionResult;
        # release / --with-assertions builds raise SystemError with the name.
        if hasattr(sys, "gettotalrefcount"):
            self.skipTest("Py_DEBUG calls Py_FatalError in _Py_CheckFunctionResult")

        METH_VARARGS = 0x0001
        CFUNC_TYPE = ctypes.CFUNCTYPE(ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p)

        @CFUNC_TYPE
        def broken_cfunc(_self, _args):
            return 0  # Return NULL without setting an exception

        class PyMethodDef(ctypes.Structure):
            _fields_ = [
                ("ml_name", ctypes.c_char_p),
                ("ml_meth", CFUNC_TYPE),
                ("ml_flags", ctypes.c_int),
                ("ml_doc", ctypes.c_char_p),
            ]

        md = PyMethodDef(b"iter24a_broken_varargs", broken_cfunc, METH_VARARGS, None)
        PyCFunction_NewEx = ctypes.pythonapi.PyCFunction_NewEx
        PyCFunction_NewEx.argtypes = [
            ctypes.POINTER(PyMethodDef),
            ctypes.py_object,
            ctypes.c_void_p,
        ]
        PyCFunction_NewEx.restype = ctypes.py_object
        broken_fn = PyCFunction_NewEx(ctypes.byref(md), None, None)

        # Warm up Call.BuiltinVarargs with a valid 1-arg METH_VARARGS builtin,
        # then pass broken_fn so Call.BuiltinVarargs -> _PyRop_CallCVarargs1 runs.
        import binascii

        def invoke1(fn, arg):
            return fn(arg)

        def invoke0(fn):
            return fn()

        for _ in range(150):
            self.assertEqual(invoke1(binascii.hexlify, b"ab"), b"6162")

        with self.assertRaisesRegex(SystemError, "iter24a_broken_varargs"):
            invoke1(broken_fn, b"ab")

        # Also check 0-arg METH_VARARGS path
        md_ok = PyMethodDef(
            b"iter24a_ok_varargs",
            CFUNC_TYPE(lambda _s, _a: id(None)),  # unused; warm with real builtin
            METH_VARARGS,
            None,
        )
        _ = md_ok
        import time
        for _ in range(150):
            invoke0(time.time)
        with self.assertRaisesRegex(SystemError, "iter24a_broken_varargs"):
            invoke0(broken_fn)


if __name__ == "__main__":
    unittest.main()
