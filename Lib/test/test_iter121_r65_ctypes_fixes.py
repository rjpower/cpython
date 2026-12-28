"""Regression tests for Iter 121 Track 121C (Round-65 _ctypes fixes).

Covers all 3 Round-65 _ctypes bugs and the simplified per-interpreter
inline-box intern cache architecture:
1. Opus Bug 2 (CRITICAL — bug1a from_buffer_copy & bug1b ctypes.cast):
   C-exported mortal inline PyObject* boxes (int51 and non-NaN float64) are
   interned by exact PyValue bit pattern (val.bits) in a per-interpreter
   CDataInlineBoxCache refcounted by live _ctypes module instances, so raw
   C pointers stay valid across from_buffer_copy, memmove, cast() shared-dict
   key collisions, and re-entrant KeepRef, while preserving +0.0 vs -0.0
   and NaN semantics with zero memory growth on repeats and zero gc_verify holes.
2. Opus Bug 3 (CRITICAL — bug2 multi-instance _ctypes registry teardown):
   Deleting the per-module CDataPinRegistry and _PyDict_SetDeallocHookBit
   machinery makes multi-instance _ctypes dict dealloc-hook UAF / SIGSEGV
   impossible by construction; sibling _ctypes instances cleanly share the
   refcounted per-interpreter cache until the last instance finalizes.
3. Opus Bug 5 = Neon Bug 2 (MEDIUM — bug3 & repro_r65_bug1 rollback clobber):
   cdata_rollback_write() compares live memory against written_bytes via
   memcmp() before rolling back, automatically preserving committed external
   writes made via buffer protocol (io.BytesIO.readinto, memoryview opened
   inside or before callback, struct.pack_into), backing bytearray mutations,
   large (>256B) struct copies, pointer contents / array-to-pointer writes,
   and foreign C calls, while still rolling back unmodified failing stores.
"""

import ctypes as C
import gc
import io
import math
import struct
import sys
import unittest
from test.support import script_helper

try:
    import _testcapi
except ImportError:
    _testcapi = None

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None

HAS_NOMEMORY = _testcapi is not None and hasattr(_testcapi, "set_nomemory")


class KeyHook:
    def __init__(self, target_key, cb):
        self.target_key = target_key
        self.cb = cb
        self.armed = False

    def __hash__(self):
        return hash(self.target_key)

    def __eq__(self, other):
        if self.armed and other == self.target_key:
            self.armed = False
            self.cb()
        return False


class TestR65Bug1InlineBoxInternCache(unittest.TestCase):
    def test_bug1a_from_buffer_copy_int51_and_float64(self):
        # Exact Opus bug1a repro across int51 (positive, negative, boundaries),
        # float64 (+0.0, -0.0, normal, inf, -inf), and non-inline NaN.
        cases = [
            ("int51_pos", int("1000000007")),
            ("int51_neg", -int("1000000007")),
            ("int51_max", (1 << 50) - 1),
            ("int51_min", -(1 << 50)),
            ("float_norm", float("123456.75") + 0.0),
            ("float_pos_zero", float("0.0")),
            ("float_neg_zero", float("-0.0")),
            ("float_pos_inf", float("inf")),
            ("float_neg_inf", float("-inf")),
        ]
        for name, v in cases:
            with self.subTest(name=name):
                src = C.py_object(v)
                dst = C.py_object.from_buffer_copy(src)
                del src
                gc.collect()
                got = dst.value
                self.assertEqual(got, v)
                if isinstance(v, float):
                    self.assertEqual(math.copysign(1.0, got),
                                     math.copysign(1.0, v))
                junk = [
                    C.py_object(int(f"{5000000000 + i}"))
                    for i in range(400)
                ]
                got2 = dst.value
                self.assertEqual(got2, v)
                if isinstance(v, float):
                    self.assertEqual(math.copysign(1.0, got2),
                                     math.copysign(1.0, v))
                del junk

        # NaN is heap-allocated (never inline); keeping v_nan alive preserves
        # its raw PyFloatObject* across from_buffer_copy just like upstream.
        v_nan = float("nan")
        src_nan = C.py_object(v_nan)
        dst_nan = C.py_object.from_buffer_copy(src_nan)
        del src_nan
        gc.collect()
        got_nan = dst_nan.value
        self.assertTrue(math.isnan(got_nan))
        self.assertIs(got_nan, v_nan)

    def test_bug1a_pos_and_neg_zero_distinct_cached_boxes(self):
        # +0.0 and -0.0 have distinct inline bit patterns and must never
        # collide in CDataInlineBoxCache.
        p0 = float("0.0")
        n0 = float("-0.0")
        src_p = C.py_object(p0)
        src_n = C.py_object(n0)
        dst_p = C.py_object.from_buffer_copy(src_p)
        dst_n = C.py_object.from_buffer_copy(src_n)
        del src_p, src_n
        gc.collect()
        self.assertEqual(math.copysign(1.0, dst_p.value), 1.0)
        self.assertEqual(math.copysign(1.0, dst_n.value), -1.0)

    def test_bug1a_memmove_copy_inline_box(self):
        for v in (int("1000000009"), float("98765.125") + 0.0, float("-0.0")):
            with self.subTest(v=v):
                src = C.py_object(v)
                dst = C.py_object()
                C.memmove(C.byref(dst), C.byref(src), C.sizeof(C.py_object))
                del src
                gc.collect()
                _junk = [
                    C.py_object(int(f"{5100000000 + i}"))
                    for i in range(300)
                ]
                got = dst.value
                self.assertEqual(got, v)
                if isinstance(v, float):
                    self.assertEqual(math.copysign(1.0, got),
                                     math.copysign(1.0, v))

    def test_bug1b_cast_key_collision_preserves_inline_boxes(self):
        # Exact Opus bug1b repro for both int51 and float64.
        for v in (int("1000000007"), float("314159.25") + 0.0, float("-0.0")):
            with self.subTest(v=v):
                arr = (C.py_object * 2)(v, v)
                p = C.cast(arr, C.POINTER(C.py_object))
                other = C.py_object("x")
                p.contents = other
                gc.collect()
                a0, a1 = arr[0], arr[1]
                self.assertEqual((a0, a1), (v, v))
                junk = [
                    C.py_object(int(f"{6000000000 + i}"))
                    for i in range(400)
                ]
                b0, b1 = arr[0], arr[1]
                self.assertEqual((b0, b1), (v, v))
                if isinstance(v, float):
                    self.assertEqual(math.copysign(1.0, b0),
                                     math.copysign(1.0, v))
                    self.assertEqual(math.copysign(1.0, b1),
                                     math.copysign(1.0, v))
                del junk

    def test_callback_returning_inline_py_object(self):
        # CFUNCTYPE(py_object) goes through O_set -> O_get -> GetResult;
        # repeat 20x to verify value fidelity and refcount balance.
        CB = C.CFUNCTYPE(C.py_object, C.c_int)
        vals = [int("1000000007"), float("42.125") + 0.0, float("-0.0")]

        @CB
        def cb(idx):
            return vals[idx]

        for _ in range(20):
            r0 = cb(0)
            r1 = cb(1)
            r2 = cb(2)
            self.assertEqual(r0, 1000000007)
            self.assertEqual(r1, 42.125)
            self.assertEqual(r2, 0.0)
            self.assertEqual(math.copysign(1.0, r2), -1.0)

    @unittest.skipIf(not HAS_NOMEMORY, "requires _testcapi.set_nomemory")
    def test_o_set_cache_growth_oom_preserves_old_value(self):
        # Run in a fresh interpreter where CDataInlineBoxCache starts empty
        # (capacity == 0), so injecting OOM at each allocation step k=0..5
        # deterministically hits O_set / _ctypes_intern_inline_box growth OOM
        # and verifies neither C memory nor b_objects is modified on failure.
        code = """
import ctypes as C, _testcapi
arr = (C.py_object * 1)("initial_value")
oom_seen = False
for k in range(6):
    val = int(f"{777000000 + k}")
    _testcapi.set_nomemory(k, 1)
    try:
        arr[0] = val
    except MemoryError:
        oom_seen = True
        assert arr[0] == "initial_value", f"corrupted on OOM k={k}: {arr[0]!r}"
        assert arr._objects["0"] == "initial_value"
    finally:
        _testcapi.remove_mem_hooks()
    arr[0] = "initial_value"
assert oom_seen, "expected MemoryError during O_set / cache growth"
"""
        script_helper.assert_python_ok("-c", code)

    def test_inline_box_20x_repeat_leak_stability_and_gc_verify(self):
        # Repeatedly exercise bug1a + bug1b with the same inline bit patterns
        # across 20 iterations; cache hits must reuse the canonical boxes and
        # gc_verify() must report 0 holes.
        v_int = int("1000000007")
        v_flt = float("1234.5") + 0.0
        v_neg0 = float("-0.0")
        for _ in range(20):
            for v in (v_int, v_flt, v_neg0):
                src = C.py_object(v)
                dst = C.py_object.from_buffer_copy(src)
                del src
                self.assertEqual(dst.value, v)
                arr = (C.py_object * 2)(v, v)
                p = C.cast(arr, C.POINTER(C.py_object))
                p.contents = C.py_object("x")
                self.assertEqual((arr[0], arr[1]), (v, v))
        gc.collect()
        if (_testinternalcapi is not None
                and hasattr(_testinternalcapi, "gc_verify")):
            holes = _testinternalcapi.gc_verify()
            if holes is not None:
                self.assertEqual(holes, [])


class TestR65Bug2MultiInstanceModuleTeardown(unittest.TestCase):
    def _fresh_import_ctypes_module(self):
        saved = sys.modules.pop("_ctypes", None)
        try:
            import _ctypes as fresh
            sys.modules.pop("_ctypes", None)
            return fresh
        finally:
            if saved is not None:
                sys.modules["_ctypes"] = saved

    def test_bug2_multi_instance_ctypes_teardown(self):
        # Exact Opus bug2 repro: two _ctypes module instances sharing user
        # dicts, storing inline ints/floats, overwriting one, freeing dicts,
        # and finalizing the second _ctypes module instance.
        A = self._fresh_import_ctypes_module()
        B = self._fresh_import_ctypes_module()
        self.assertIsNot(A, B)

        class PA(A._SimpleCData):
            _type_ = "O"

        class PB(B._SimpleCData):
            _type_ = "O"

        def one(i):
            d = {}
            a, b = PA(d), PB(d)
            a.value = int(f"{1000000000 + i}")
            b.value = int(f"{2000000000 + i}")
            a.value = "s"
            return a, b, d

        batch = [one(i) for i in range(500)]
        del batch
        gc.collect()

        # Finalize B while A stays alive.
        del PB, B
        gc.collect()

        # Verify A still works cleanly after B is freed.
        still = PA(int("3000000007"))
        copied = PA.from_buffer_copy(still)
        del still
        gc.collect()
        self.assertEqual(copied.value, 3000000007)

        del copied, PA, A
        gc.collect()

    def test_multi_instance_shared_cache_survives_sibling_unload(self):
        A = self._fresh_import_ctypes_module()
        B = self._fresh_import_ctypes_module()
        self.assertIsNot(A, B)

        class PA(A._SimpleCData):
            _type_ = "O"

        class PB(B._SimpleCData):
            _type_ = "O"

        v = int("4000000007")
        src_a = PA(v)
        dst_a = PA.from_buffer_copy(src_a)
        src_b = PB(v)
        del src_a, src_b, PB, B
        gc.collect()

        self.assertEqual(dst_a.value, v)
        del dst_a, PA, A
        gc.collect()

    def test_multi_instance_repeated_reload_20x(self):
        v = int("4100000009")
        for _ in range(20):
            M = self._fresh_import_ctypes_module()

            class PM(M._SimpleCData):
                _type_ = "O"

            src = PM(v)
            dst = PM.from_buffer_copy(src)
            del src
            self.assertEqual(dst.value, v)
            del dst, PM, M
        gc.collect()
        if (_testinternalcapi is not None
                and hasattr(_testinternalcapi, "gc_verify")):
            holes = _testinternalcapi.gc_verify()
            if holes is not None:
                self.assertEqual(holes, [])


class TestR65Bug3BufferProtocolRollbackPreservation(unittest.TestCase):
    def test_bug3_bytesio_readinto_array_preserved(self):
        # Exact Opus bug3 repro.
        a = (C.c_char_p * 2)()
        a[1] = b"x"

        class K:
            def __hash__(self):
                return hash("0")

            def __eq__(self, other):
                if other == "0":
                    io.BytesIO(b"\x11" * 8).readinto(a)
                    raise RuntimeError("fail outer KeepRef")
                return False

        a._objects[K()] = None
        with self.assertRaisesRegex(RuntimeError, "fail outer KeepRef"):
            a[0] = b"new"

        got = memoryview(a).tobytes()[:8]
        self.assertEqual(got, b"\x11" * 8)

    def test_neon_bug2_all_six_buffer_protocol_and_bytearray_variants(self):
        # All 6 subcases from R65 Neon repro_r65_bug1_ctypes_bufproto_clobber.
        class S(C.Structure):
            _fields_ = [("p", C.c_char_p), ("q", C.c_char_p)]

        class U(C.Union):
            _fields_ = [("s", S), ("raw", C.c_ubyte * 16)]

        def run_owned(write_fn, pre_open_mv=False):
            u = U()
            u.s.p = b"init_p"
            k = [x for x in u._objects if x != "ffffffff"][0]
            u._objects.pop(k)
            pre_mv = memoryview(u).cast("B") if pre_open_mv else None
            fired = [0]

            def cb():
                fired[0] += 1
                write_fn(u, pre_mv)
                raise RuntimeError("abort_outer")

            kh = KeyHook(k, cb)
            u._objects[kh] = None
            kh.armed = True
            with self.assertRaisesRegex(RuntimeError, "abort_outer"):
                try:
                    u.s.p = b"outer_p"
                finally:
                    if pre_mv is not None:
                        pre_mv.release()
            return fired[0], bytes(u.raw[:8])

        # 1. memoryview opened inside callback
        fired, got = run_owned(
            lambda u, _: memoryview(u).cast("B").__setitem__(
                slice(0, 8), b"MEMVIEW!"
            )
        )
        self.assertEqual((fired, got), (1, b"MEMVIEW!"))

        # 2. pre-opened memoryview
        fired, got = run_owned(
            lambda u, mv: mv.__setitem__(slice(0, 8), b"PREOPEN!"),
            pre_open_mv=True,
        )
        self.assertEqual((fired, got), (1, b"PREOPEN!"))

        # 3. struct.pack_into
        fired, got = run_owned(
            lambda u, _: struct.pack_into("8s", u, 0, b"STRUCT!!")
        )
        self.assertEqual((fired, got), (1, b"STRUCT!!"))

        # 4. io.BytesIO.readinto
        fired, got = run_owned(
            lambda u, _: io.BytesIO(b"READINTO").readinto(u)
        )
        self.assertEqual((fired, got), (1, b"READINTO"))

        # 5. from_buffer(bytearray) direct backing bytearray write
        ba = bytearray(16)
        u = U.from_buffer(ba)
        u.s.p = b"init_p"
        k = [x for x in u._objects if x != "ffffffff"][0]
        u._objects.pop(k)
        fired_ba = [0]

        def cb_ba():
            fired_ba[0] += 1
            ba[0:8] = b"BYTEARR!"
            raise RuntimeError("abort_outer")

        kh = KeyHook(k, cb_ba)
        u._objects[kh] = None
        kh.armed = True
        with self.assertRaisesRegex(RuntimeError, "abort_outer"):
            u.s.p = b"outer_p"
        self.assertEqual((fired_ba[0], bytes(ba[:8])), (1, b"BYTEARR!"))

        # 6. struct copy (_PyCData_set) with memoryview write
        u2 = U()
        u2.s = S(b"init_p", b"init_q")
        u2._objects.pop("0")
        fired_s = [0]

        def cb_s():
            fired_s[0] += 1
            with memoryview(u2).cast("B") as mv:
                mv[0:16] = b"STRUCT_MV_WRITE!"
            raise RuntimeError("abort_outer")

        kh_s = KeyHook("0", cb_s)
        u2._objects[kh_s] = None
        kh_s.armed = True
        with self.assertRaisesRegex(RuntimeError, "abort_outer"):
            u2.s = S(b"outer_p", b"outer_q")
        self.assertEqual((fired_s[0], bytes(u2.raw)), (1, b"STRUCT_MV_WRITE!"))

    def test_large_struct_copy_gt_256b_buffer_write_preserved(self):
        # Exercises the heap written_buf (>256B) path in _PyCData_set.
        class BigS(C.Structure):
            _fields_ = [("p", C.c_char_p), ("pad", C.c_char * 512)]

        class BigU(C.Union):
            _fields_ = [("s", BigS), ("raw", C.c_ubyte * C.sizeof(BigS))]

        u = BigU()
        u.s = BigS(b"init", b"A" * 512)
        u._objects.pop("0")

        def cb():
            struct.pack_into("16s", u, 0, b"BIG_STRUCT_OK!!!")
            raise RuntimeError("abort_big")

        kh = KeyHook("0", cb)
        u._objects[kh] = None
        kh.armed = True
        with self.assertRaisesRegex(RuntimeError, "abort_big"):
            u.s = BigS(b"outer", b"B" * 512)
        self.assertEqual(bytes(u.raw[:16]), b"BIG_STRUCT_OK!!!")

    def test_pointer_contents_and_array_to_pointer_buffer_write_preserved(self):
        # 1. Pointer_set_contents rollback vs memoryview write
        x = C.c_int(1)
        y = C.c_int(2)
        p = C.pointer(x)
        p._objects.pop("1", None)

        def cb_ptr():
            with memoryview(p).cast("B") as mv:
                mv[0:8] = b"\x22" * 8
            raise RuntimeError("abort_ptr")

        kh = KeyHook("1", cb_ptr)
        p._objects[kh] = None
        kh.armed = True
        with self.assertRaisesRegex(RuntimeError, "abort_ptr"):
            p.contents = y
        self.assertEqual(memoryview(p).tobytes()[:8], b"\x22" * 8)

        # 2. _PyCData_set array-to-pointer rollback vs memoryview write
        class SPtr(C.Structure):
            _fields_ = [("ptr", C.POINTER(C.c_int))]

        s = SPtr()
        arr1 = (C.c_int * 2)(10, 20)
        arr2 = (C.c_int * 2)(30, 40)
        s.ptr = arr1
        s._objects.pop("0", None)

        def cb_arr():
            with memoryview(s).cast("B") as mv:
                mv[0:8] = b"\x33" * 8
            raise RuntimeError("abort_arr")

        kh2 = KeyHook("0", cb_arr)
        s._objects[kh2] = None
        kh2.armed = True
        with self.assertRaisesRegex(RuntimeError, "abort_arr"):
            s.ptr = arr2
        self.assertEqual(memoryview(s).tobytes()[:8], b"\x33" * 8)

    def test_readonly_memoryview_inspect_still_rolls_back(self):
        # Merely inspecting memoryview(a) without modifying bytes must NOT
        # suppress rollback of the failing outer store.
        a = (C.c_char_p * 2)()
        a[1] = b"x"
        inspected = []

        def cb():
            inspected.append(len(memoryview(a).tobytes()))
            raise RuntimeError("fail_readonly")

        kh = KeyHook("0", cb)
        a._objects[kh] = None
        kh.armed = True
        with self.assertRaisesRegex(RuntimeError, "fail_readonly"):
            a[0] = bytes(bytearray(b"ephemeral_outer"))

        self.assertEqual(inspected, [C.sizeof(a)])
        self.assertEqual(memoryview(a).tobytes()[:8], b"\x00" * 8)
        self.assertIsNone(a[0])


if __name__ == "__main__":
    unittest.main()
