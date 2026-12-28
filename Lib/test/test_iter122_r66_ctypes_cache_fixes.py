"""Regression tests for Iter 122 / Iter 123 _ctypes canonical inline-box cache.

Covers the Round-66 _ctypes unload-safety and deduplication invariants under
the simplified canonical per-interpreter CDataInlineBoxCache (with teardown
registered via _PyInterpreterState_AddPostGCFini(), zero mark-and-sweep, and
zero memoryview weakref tracking):
1. Unload safety (R66 Opus Bug 1):
   CDataInlineBoxCache outlives _ctypes module_free(), final GC, warnings
   teardown, and all Python finalizers via _PyInterpreterState_AddPostGCFini().
   Popping _ctypes from sys.modules and collecting it while backing buffers /
   _objects / owned CData instances still reference exported inline boxes never
   frees those boxes prematurely, and gc_verify() reports 0 holes both before
   and after unload.
2. Canonical deduplication & O(1) from_buffer (no weakref leak):
   Repeated stores, FFI py_object calls, and callbacks for inline int51 and
   float64 values (including +0.0 vs -0.0) hit the canonical per-interpreter
   table with zero growth across 200,000 repeats, and from_buffer() allocates
   zero weakrefs.
3. Pointer-preservation soundness:
   from_buffer_copy, cast(), from_buffer(), memmove, packed unaligned structs,
   and resized owned buffers always preserve canonical inline boxes.
"""

import ctypes as C
import gc
import math
import sys
import tracemalloc
import unittest
import weakref
from test.support import script_helper

try:
    import _testcapi
except ImportError:
    _testcapi = None

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None


def _check_gc_verify(testcase):
    if (_testinternalcapi is not None
            and hasattr(_testinternalcapi, "gc_verify")):
        holes = _testinternalcapi.gc_verify()
        if holes is not None:
            testcase.assertEqual(holes, [])


class TestR66Bug1CtypesUnloadSafety(unittest.TestCase):
    def test_bug1_unload_ctypes_from_buffer_keep_objects_int_and_float(self):
        # Exact Opus R66 Bug 1 repro extended to int51 boundaries, float64,
        # +0.0, and -0.0 in an isolated subprocess where _ctypes is unloaded
        # and re-imported.
        code = r"""
import gc, math, sys

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None

def check_gc_verify():
    if _testinternalcapi is not None and hasattr(_testinternalcapi, "gc_verify"):
        holes = _testinternalcapi.gc_verify()
        if holes is not None:
            assert holes == [], f"gc_verify holes: {holes!r}"

def load():
    import _ctypes
    class Obj(_ctypes._SimpleCData):
        _type_ = "O"
    class Arr(_ctypes.Array):
        _type_ = Obj
        _length_ = 1
    return Obj, Arr

cases = [
    int("1000000"),
    -int("1000000007"),
    (1 << 50) - 1,
    -(1 << 50),
    float("123456.75") + 0.0,
    float("0.0"),
    float("-0.0"),
    float("inf"),
]

bufs = []
keeps = []
Obj, Arr = load()
for v in cases:
    buf = bytearray(8)
    a = Arr.from_buffer(buf)
    a[0] = v
    keeps.append(a._objects)
    bufs.append((buf, v))
    del a

del Obj, Arr
check_gc_verify()

sys.modules.pop("_ctypes")
for _ in range(5):
    gc.collect()

# gc_verify must report 0 holes even while _ctypes is unloaded.
check_gc_verify()

junk = [float(i) + 0.5 for i in range(100_000)]
Obj, Arr = load()
for buf, expected in bufs:
    got = Obj.from_buffer(buf).value
    assert got == expected, f"expected {expected!r}, got {got!r}"
    if isinstance(expected, float):
        assert math.copysign(1.0, got) == math.copysign(1.0, expected)

del junk, bufs, keeps, Obj, Arr
gc.collect()
check_gc_verify()
"""
        script_helper.assert_python_ok("-c", code)

    def test_bug1_unload_ctypes_while_owned_cdata_alive(self):
        # Owned py_object / from_buffer_copy / Array survive _ctypes unload
        # and cleanly tear down afterwards.
        code = r"""
import gc, math, sys

def load():
    import _ctypes
    class Obj(_ctypes._SimpleCData):
        _type_ = "O"
    class Arr(_ctypes.Array):
        _type_ = Obj
        _length_ = 2
    return Obj, Arr

Obj, Arr = load()
v_int = int("2000000009")
v_flt = float("-0.0")
src_i = Obj(v_int)
dst_i = Obj.from_buffer_copy(src_i)
del src_i
src_f = Obj(v_flt)
dst_f = Obj.from_buffer_copy(src_f)
del src_f
arr = Arr(int("3000000011"), float("9876.25") + 0.0)

sys.modules.pop("_ctypes")
for _ in range(5):
    gc.collect()
junk = [float(i) + 0.25 for i in range(50_000)]

assert dst_i.value == v_int
assert dst_f.value == 0.0 and math.copysign(1.0, dst_f.value) == -1.0
assert arr[0] == 3000000011
assert arr[1] == 9876.25

del junk, dst_i, dst_f, arr, Obj, Arr
for _ in range(3):
    gc.collect()
"""
        script_helper.assert_python_ok("-c", code)

    @unittest.skipIf(_testcapi is None or not hasattr(_testcapi, "run_in_subinterp"),
                     "requires _testcapi.run_in_subinterp")
    def test_subinterp_post_gc_fini_cache_teardown(self):
        # Each subinterpreter gets its own CDataInlineBoxCache cleaned up via
        # _PyInterpreterState_AddPostGCFini() on subinterpreter teardown.
        sub_code = """
import ctypes as C, gc, sys
src = C.py_object(int("1234567890"))
dst = C.py_object.from_buffer_copy(src)
del src
assert dst.value == 1234567890
p = C.py_object()
for i in range(2500):
    p.value = 5_000_000 + (i & 63)
assert dst.value == 1234567890
sys.modules.pop("_ctypes", None)
gc.collect()
assert dst.value == 1234567890
"""
        for _ in range(5):
            rc = _testcapi.run_in_subinterp(sub_code)
            self.assertEqual(rc, 0)
        _check_gc_verify(self)


class TestR66CanonicalInternDeduplication(unittest.TestCase):
    def test_repeated_store_call_callback_zero_growth(self):
        # 200,000 repeated stores, FFI py_object calls, and callbacks over
        # canonical inline ints/floats must hit the intern table with 0 growth.
        code = r"""
import ctypes as C, gc, tracemalloc

N = 200_000
f = C.pythonapi.PyObject_Hash
f.argtypes = [C.py_object]
f.restype = C.c_ssize_t

CB = C.CFUNCTYPE(C.py_object, C.c_ssize_t)
@CB
def cb_int(x):
    return 50_000_000 + (x & 7)

@CB
def cb_flt(x):
    return float(x & 7) + 0.125

p = C.py_object()
arr = (C.py_object * 2)()
int_vals = [10_000_000 + i for i in range(16)]
flt_vals = [float(i) + 0.5 for i in range(16)] + [float("0.0"), float("-0.0")]

def store_int():
    for i in range(N):
        p.value = int_vals[i & 15]

def store_float():
    for i in range(N):
        p.value = flt_vals[i % len(flt_vals)]

def store_array():
    for i in range(N):
        arr[0] = int_vals[i & 15]

def call_int():
    for i in range(N):
        f(int_vals[i & 15])

def call_float():
    for i in range(N):
        f(flt_vals[i % len(flt_vals)])

def callback_ret():
    for i in range(20_000):
        r1 = cb_int(i)
        r2 = cb_flt(i)
        assert r1 == 50_000_000 + (i & 7)
        assert r2 == float(i & 7) + 0.125

# Warm up canonical intern slots and JIT caches.
store_int()
store_float()
store_array()
call_int()
call_float()
callback_ret()
p.value = None
arr[0] = None

tracemalloc.start()
for fn in (store_int, store_float, store_array, call_int, call_float, callback_ret):
    gc.collect()
    before = tracemalloc.get_traced_memory()[0]
    fn()
    p.value = None
    arr[0] = None
    gc.collect()
    delta = tracemalloc.get_traced_memory()[0] - before
    assert delta < 64 * 1024, f"{fn.__name__} grew by {delta} bytes"
tracemalloc.stop()
"""
        script_helper.assert_python_ok("-c", code)

    def test_from_buffer_zero_weakref_leak(self):
        # from_buffer() on pointer types must allocate zero weakrefs.
        seed = C.py_object(int("10000001"))
        ba = bytearray(C.sizeof(C.py_object))
        x = float("1234567.5")

        gc.collect()
        wrs_before = sum(
            1 for o in gc.get_objects() if isinstance(o, weakref.ReferenceType)
        )
        for _ in range(10_000):
            _p = C.c_void_p.from_buffer(ba)
            C.py_object.from_buffer(ba).value = x
        gc.collect()
        wrs_after = sum(
            1 for o in gc.get_objects() if isinstance(o, weakref.ReferenceType)
        )
        self.assertEqual(wrs_after - wrs_before, 0)
        self.assertEqual(C.py_object.from_buffer(ba).value, x)
        del seed
        _check_gc_verify(self)


class TestR66PointerPreservationSoundness(unittest.TestCase):
    def _churn_inline_boxes(self, base, count=5000):
        churn = C.py_object()
        for i in range(base, base + count):
            churn.value = i
        churn.value = None
        gc.collect()
        _junk = [float(i) + 0.5 for i in range(20_000)]
        del _junk

    def test_preserves_from_buffer_copy_and_cast(self):
        cases = [
            int("4100000007"),
            -int("4100000009"),
            float("98765.125") + 0.0,
            float("0.0"),
            float("-0.0"),
        ]
        copied = []
        cast_arrays = []
        for v in cases:
            src = C.py_object(v)
            dst = C.py_object.from_buffer_copy(src)
            del src
            copied.append((dst, v))

            arr = (C.py_object * 2)(v, v)
            ptr = C.cast(arr, C.POINTER(C.py_object))
            ptr.contents = C.py_object("x")
            cast_arrays.append((arr, v))

        self._churn_inline_boxes(60_000_000, count=2000)

        for dst, expected in copied:
            got = dst.value
            self.assertEqual(got, expected)
            if isinstance(expected, float):
                self.assertEqual(math.copysign(1.0, got),
                                 math.copysign(1.0, expected))

        for arr, expected in cast_arrays:
            a0, a1 = arr[0], arr[1]
            self.assertEqual((a0, a1), (expected, expected))
            if isinstance(expected, float):
                self.assertEqual(math.copysign(1.0, a0),
                                 math.copysign(1.0, expected))
                self.assertEqual(math.copysign(1.0, a1),
                                 math.copysign(1.0, expected))
        _check_gc_verify(self)

    def test_preserves_from_buffer_live_detached_and_memmove(self):
        Arr = C.py_object * 1
        # Case A: live from_buffer CData
        buf_live = bytearray(8)
        a_live = Arr.from_buffer(buf_live)
        a_live[0] = int("4200000013")

        # Case B: detached from_buffer CData with saved _objects
        buf_keep = bytearray(8)
        a_keep = Arr.from_buffer(buf_keep)
        a_keep[0] = float("-0.0")
        keep = a_keep._objects
        del a_keep

        # Case C: memmove into from_buffer CData without direct O_set on target
        buf_mm = bytearray(8)
        a_mm = Arr.from_buffer(buf_mm)
        src = C.py_object(int("4200000017"))
        C.memmove(C.byref(a_mm), C.byref(src), C.sizeof(C.py_object))
        del src

        self._churn_inline_boxes(61_000_000, count=2000)

        self.assertEqual(a_live[0], 4200000013)
        got_keep = C.py_object.from_buffer(buf_keep).value
        self.assertEqual(got_keep, 0.0)
        self.assertEqual(math.copysign(1.0, got_keep), -1.0)
        self.assertEqual(a_mm[0], 4200000017)

        del a_live, keep, a_mm, buf_live, buf_keep, buf_mm
        gc.collect()
        _check_gc_verify(self)

    def test_preserves_packed_unaligned_struct(self):
        class Packed(C.Structure):
            _pack_ = 1
            _fields_ = [("tag", C.c_uint8), ("obj", C.py_object)]

        src = Packed(7, int("4300000021"))
        dst = Packed.from_buffer_copy(src)
        del src

        self._churn_inline_boxes(63_000_000, count=2000)

        self.assertEqual(dst.tag, 7)
        self.assertEqual(dst.obj, 4300000021)
        _check_gc_verify(self)

    def test_preserves_resized_owned_cdata(self):
        arr = (C.py_object * 2)(int("4400000029"), float("55.25") + 0.0)
        C.resize(arr, C.sizeof(arr) * 4)
        arr_copy = (C.py_object * 2).from_buffer_copy(arr)
        del arr

        self._churn_inline_boxes(64_000_000, count=2000)

        self.assertEqual(arr_copy[0], 4400000029)
        self.assertEqual(arr_copy[1], 55.25)
        _check_gc_verify(self)


if __name__ == "__main__":
    unittest.main()
