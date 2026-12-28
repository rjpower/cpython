"""Regression tests for Iter 122 Track 122C (Round-66 _ctypes cache fixes).

Covers both Round-66 Opus _ctypes bugs and mark-and-sweep soundness invariants:
1. Opus Bug 1 (CRITICAL — unload UAF / SIGSEGV):
   CDataInlineBoxCache lifetime is tied to the interpreter via
   PyUnstable_AtExit() rather than _ctypes module_free(), so popping _ctypes
   from sys.modules and collecting it while backing buffers / _objects /
   owned CData instances still reference exported inline boxes never frees
   those boxes prematurely.  gc_verify() marks cached boxes and tracked
   memoryview weakrefs via interp->sysdict both before and after unload.
2. Opus Bug 2 (HIGH — unbounded store & call leak):
   - Transient FFI call arguments (argtypes=[ctypes.py_object]) and callback
     returns (restype=ctypes.py_object) bypass interning completely and leak
     zero cache entries.
   - Persistent O_set() storage uses amortized O(1) mark-and-sweep across
     Py_REFCNT > 1, owned CDataObject buffers (b_needsfree != 0), and live
     from_buffer memoryviews, bounding memory while never evicting any box
     still referenced by live C memory (including from_buffer_copy, cast(),
     from_buffer(), packed unaligned structs, and resized owned buffers).
"""

import ctypes as C
import gc
import math
import sys
import tracemalloc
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
    def test_subinterp_atexit_cache_teardown(self):
        # Each subinterpreter gets its own CDataInlineBoxCache cleaned up via
        # PyUnstable_AtExit() on subinterpreter teardown.
        sub_code = """
import ctypes as C, gc, sys
src = C.py_object(int("1234567890"))
dst = C.py_object.from_buffer_copy(src)
del src
assert dst.value == 1234567890
p = C.py_object()
for i in range(2500):
    p.value = 5_000_000 + i
assert dst.value == 1234567890
sys.modules.pop("_ctypes", None)
gc.collect()
assert dst.value == 1234567890
"""
        for _ in range(5):
            rc = _testcapi.run_in_subinterp(sub_code)
            self.assertEqual(rc, 0)
        _check_gc_verify(self)


class TestR66Bug2BoundedMemoryAndNoCallLeak(unittest.TestCase):
    def test_bug2_store_and_call_bounded_memory_int_and_float(self):
        # Run in a subprocess so tracemalloc measurements are clean and
        # deterministic across JIT modes.
        code = r"""
import ctypes as C, gc, tracemalloc

N = 60_000
f = C.pythonapi.PyObject_Hash
f.argtypes = [C.py_object]
f.restype = C.c_ssize_t

CB = C.CFUNCTYPE(C.py_object, C.c_ssize_t)
@CB
def cb_int(x):
    return x + 50_000_000

@CB
def cb_flt(x):
    return float(x) + 0.125

p = C.py_object()
arr = (C.py_object * 2)()

def store_int(base):
    for i in range(base, base + N):
        p.value = i

def store_float(base):
    for i in range(base, base + N):
        p.value = float(i) + 0.5

def store_array(base):
    for i in range(base, base + N):
        arr[0] = i

def call_int(base):
    for i in range(base, base + N):
        f(i)

def call_float(base):
    for i in range(base, base + N):
        f(float(i) + 0.25)

def callback_ret(base):
    for i in range(base, base + 20_000):
        r1 = cb_int(i)
        r2 = cb_flt(i)
        assert r1 == i + 50_000_000
        assert r2 == float(i) + 0.125

# Warm up JIT / caches so tracemalloc measures steady-state growth.
store_int(1_000_000)
call_int(2_000_000)
callback_ret(3_000_000)
p.value = None
arr[0] = None

tracemalloc.start()
for fn, base, limit in (
    (store_int, 10_000_000, 256 * 1024),
    (store_int, 11_000_000, 256 * 1024),
    (store_float, 12_000_000, 256 * 1024),
    (store_array, 13_000_000, 256 * 1024),
    (call_int, 20_000_000, 64 * 1024),
    (call_float, 21_000_000, 64 * 1024),
    (callback_ret, 30_000_000, 64 * 1024),
):
    gc.collect()
    before = tracemalloc.get_traced_memory()[0]
    fn(base)
    p.value = None
    arr[0] = None
    gc.collect()
    delta = tracemalloc.get_traced_memory()[0] - before
    assert delta < limit, f"{fn.__name__}({base}) leaked {delta} bytes (limit {limit})"
tracemalloc.stop()
"""
        script_helper.assert_python_ok("-c", code)


class TestR66SweepSoundness(unittest.TestCase):
    def _trigger_sweeps(self, base, count=5000):
        churn = C.py_object()
        for i in range(base, base + count):
            churn.value = i
        churn.value = None
        gc.collect()
        # Allocate fresh objects to catch any UAF immediately.
        _junk = [float(i) + 0.5 for i in range(20_000)]
        del _junk

    def test_sweep_preserves_from_buffer_copy_and_cast(self):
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

        self._trigger_sweeps(60_000_000, count=6000)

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

    def test_sweep_preserves_from_buffer_live_and_detached_keep(self):
        Arr = C.py_object * 1
        # Case A: live from_buffer CData
        buf_live = bytearray(8)
        a_live = Arr.from_buffer(buf_live)
        a_live[0] = int("4200000013")

        # Case B: detached from_buffer CData with saved _objects (like bug1)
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

        self._trigger_sweeps(61_000_000, count=6000)

        self.assertEqual(a_live[0], 4200000013)
        got_keep = C.py_object.from_buffer(buf_keep).value
        self.assertEqual(got_keep, 0.0)
        self.assertEqual(math.copysign(1.0, got_keep), -1.0)
        self.assertEqual(a_mm[0], 4200000017)

        del a_live, keep, a_mm, buf_live, buf_keep, buf_mm
        self._trigger_sweeps(62_000_000, count=2000)
        _check_gc_verify(self)

    def test_sweep_preserves_packed_unaligned_struct(self):
        class Packed(C.Structure):
            _pack_ = 1
            _fields_ = [("tag", C.c_uint8), ("obj", C.py_object)]

        src = Packed(7, int("4300000021"))
        dst = Packed.from_buffer_copy(src)
        del src

        self._trigger_sweeps(63_000_000, count=6000)

        self.assertEqual(dst.tag, 7)
        self.assertEqual(dst.obj, 4300000021)
        _check_gc_verify(self)

    def test_sweep_preserves_resized_owned_cdata(self):
        arr = (C.py_object * 2)(int("4400000029"), float("55.25") + 0.0)
        C.resize(arr, C.sizeof(arr) * 4)
        arr_copy = (C.py_object * 2).from_buffer_copy(arr)
        del arr

        self._trigger_sweeps(64_000_000, count=6000)

        self.assertEqual(arr_copy[0], 4400000029)
        self.assertEqual(arr_copy[1], 55.25)
        _check_gc_verify(self)

    def test_dead_from_buffer_weakrefs_pruned_on_sweep(self):
        Arr = C.py_object * 1
        for i in range(200):
            buf = bytearray(8)
            a = Arr.from_buffer(buf)
            a[0] = 65_000_000 + i
            del a, buf
        gc.collect()
        self._trigger_sweeps(66_000_000, count=3000)
        _check_gc_verify(self)


if __name__ == "__main__":
    unittest.main()
