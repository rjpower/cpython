"""Regression tests for Iter 123 Track 123B (Round-67 pystate & _ctypes fixes).

Covers all 8 Round-67 bugs fixed by Track 123B:
1. Opus Bug 5 (CRITICAL — Python/pystate.c interpreter_clear() SIGABRT):
   Drains _PyFinalizerQueue after _PyGC_Fini(), _PyWarnings_Fini(), and
   PyDict_Clear/Py_CLEAR(sysdict/builtins) BEFORE common_constants_clear() so
   finalizers queued from _warnings._onceregistry, warnings.filters,
   gc.callbacks, or sysdict/builtins never execute after common_consts are
   cleared.
2. Opus Bug 1 (a, b, c, d) + Neon R67-N01 (CRITICAL — _ctypes UAFs):
   Canonical per-interpreter CDataInlineBoxCache without mark-and-sweep keeps
   exported inline int51/float64 boxes valid across _pack_=1 nested struct
   copies, from_address() structs/arrays, cast(malloc_addr, POINTER(py_object)),
   from_buffer() temporary views, empty-cache from_buffer + memmove, and
   unaligned memmove.
3. Opus Bug 2 + Neon R67-N02 (CRITICAL — _ctypes shutdown UAF / freelist SIGSEGV):
   CDataInlineBoxCache teardown runs via _PyInterpreterState_AddPostGCFini()
   after final GC, _PyWarnings_Fini(), and final _PyFinalizerQueue_Drain(),
   and ctypes_state holds no raw cache pointer, preventing dangling cache UAF
   in warnings.filters __del__ and freelist corruption in os.register_at_fork
   cyclic __del__.
4. Opus Bug 3 + Neon R67-N04 (HIGH/MEDIUM — tracked_mvs weakref leak & O(N^2)):
   Deleting tracked_mvs makes from_buffer() allocate zero weakrefs and run in
   O(1) with zero memory growth.
5. Opus Bug 4 (HIGH — FFI py_object argument UAF):
   PyCSimpleType_from_param_object() and callbacks.c intern inline py_object
   values canonically so C APIs retaining borrowed PyObject* pointers (e.g.
   pthread_setspecific) remain valid.
"""

import array
import ctypes as C
import gc
import math
import os
import sys
import time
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


def _churn_inline_boxes(base=2_000_000_000, count=2500):
    slot = (C.py_object * 1)()
    for i in range(count):
        slot[0] = base + i
    slot[0] = None
    gc.collect()


class TestR67Bug5PystateShutdownFinalizerDrain(unittest.TestCase):
    def test_bug5_warnings_onceregistry_finalizer_uses_common_constants(self):
        # Exact Opus R67 Bug 5 repro (with bound BaseException/type so __del__
        # runs after __main__ globals are cleared) verifying _onceregistry
        # __del__ runs with common_consts (-1, AssertionError) still intact.
        code = r"""
import os, _warnings

class D:
    def __del__(self, write=os.write, _BE=BaseException, _type=type):
        write(1, b"del start\n")
        x = -1
        try:
            assert x == 0
        except _BE as e:
            write(1, _type(e).__name__.encode() + b"\n")

_warnings._onceregistry["k"] = D()
print("MAIN_DONE")
"""
        res = script_helper.assert_python_ok("-c", code)
        out = res.out.decode("utf-8", errors="replace").splitlines()
        self.assertEqual(out, ["MAIN_DONE", "del start", "AssertionError"])

    def test_warnings_filters_and_gc_callbacks_finalizers_use_common_constants(self):
        # Verify gc.callbacks, warnings.filters, and _warnings._onceregistry
        # finalizers all drain in upstream order before common_constants_clear().
        code = r"""
import gc, os, warnings, _warnings

class D:
    def __init__(self, tag):
        self.tag = tag
    def __call__(self, *args):
        pass
    def __del__(self, write=os.write, _AE=AssertionError):
        x = -1
        try:
            assert x == 0
        except _AE:
            write(1, (self.tag + "\n").encode())

gc.callbacks.append(D("gc_cb"))
warnings.filters.append((D("warn_flt"),))
_warnings._onceregistry["k"] = D("warn_once")
print("MAIN_DONE")
"""
        res = script_helper.assert_python_ok("-c", code)
        out = res.out.decode("utf-8", errors="replace").splitlines()
        self.assertEqual(out, ["MAIN_DONE", "gc_cb", "warn_flt", "warn_once"])

    @unittest.skipIf(_testcapi is None or not hasattr(_testcapi, "run_in_subinterp"),
                     "requires _testcapi.run_in_subinterp")
    def test_subinterp_warnings_onceregistry_finalizer(self):
        sub_code = """
import _warnings

class D:
    def __del__(self):
        x = -1
        try:
            assert x == 0
        except AssertionError:
            pass

_warnings._onceregistry["sub_k"] = D()
"""
        for _ in range(3):
            rc = _testcapi.run_in_subinterp(sub_code)
            self.assertEqual(rc, 0)
        _check_gc_verify(self)


class TestR67CtypesCanonicalBoxUAFs(unittest.TestCase):
    def test_bug1a_unaligned_packed_nested_struct_copy(self):
        class Inner(C.Structure):
            _fields_ = [("o", C.py_object)]

        class Outer(C.Structure):
            _pack_ = 1
            _fields_ = [("c", C.c_char), ("inner", Inner)]

        for x in (int("1234567890"), float("98765.5") + 0.0, float("-0.0")):
            o = Outer()
            o.inner = Inner(x)
            _churn_inline_boxes(2_100_000_000, 2000)
            got = o.inner.o
            self.assertEqual(got, x)
            if isinstance(x, float):
                self.assertEqual(math.copysign(1.0, got),
                                 math.copysign(1.0, x))
        _check_gc_verify(self)

    def test_bug1b_from_address_array(self):
        backing = array.array("Q", [0])
        x = int("1234567890")
        a = (C.py_object * 1).from_address(backing.buffer_info()[0])
        a[0] = x
        _churn_inline_boxes(2_200_000_000, 2000)
        self.assertEqual(a[0], x)
        _check_gc_verify(self)

    def test_bug1c_from_buffer_temporary_view_death(self):
        x = float("1234567.5")
        ba = bytearray(C.sizeof(C.py_object))
        C.py_object.from_buffer(ba).value = x
        gc.collect()

        p = C.py_object()
        for i in range(2500):
            p.value = float(i) + 0.25
        p.value = None
        gc.collect()

        got = C.py_object.from_buffer(ba).value
        self.assertEqual(got, x)
        _check_gc_verify(self)

    def test_bug1d_empty_cache_from_buffer_memmove(self):
        # Run in a fresh subprocess so CDataInlineBoxCache starts empty.
        code = r"""
from ctypes import *

def churn(n=2500):
    slot = (py_object * 1)()
    for i in range(n):
        slot[0] = 2_000_000_000 + i

x = int("1234567890")
ba = bytearray(sizeof(py_object))
a = (py_object * 1).from_buffer(ba)
src = (py_object * 1)(x)
memmove(a, src, sizeof(py_object))
del src
churn()
got = a[0]
assert got == x, f"expected {x}, got {got!r}"
"""
        script_helper.assert_python_ok("-c", code)

    def test_n01_from_address_struct_cast_from_buffer_early_unaligned_memmove(self):
        # All 4 variants of Neon R67-N01 in a fresh subprocess (starting with
        # an empty inline-box cache).
        code = r"""
import ctypes, gc

def churn():
    tmp = ctypes.py_object()
    for i in range(2000):
        tmp.value = 20_000_000 + i
    tmp.value = None
    gc.collect()

# 1. from_buffer_early (cache starts empty)
ba = bytearray(ctypes.sizeof(ctypes.py_object))
p_early = ctypes.py_object.from_buffer(ba)
x = int("10123456")
src = ctypes.py_object(x)
ba[:] = bytes(src)
del src
churn()
assert p_early.value == x

# 2. unaligned_memmove
src = ctypes.py_object(x)
buf = ctypes.create_string_buffer(ctypes.sizeof(ctypes.py_object) + 4)
ctypes.memmove(ctypes.addressof(buf) + 1, ctypes.addressof(src),
               ctypes.sizeof(ctypes.py_object))
del src
churn()
assert ctypes.py_object.from_buffer(buf, 1).value == x

# 3. from_address struct + 4. cast_ptr into malloc'd memory
libc = ctypes.CDLL(None)
libc.malloc.restype = ctypes.c_void_p
libc.malloc.argtypes = [ctypes.c_size_t]
libc.free.argtypes = [ctypes.c_void_p]

class S(ctypes.Structure):
    _fields_ = [("o", ctypes.py_object)]

addr1 = libc.malloc(ctypes.sizeof(S))
assert addr1
try:
    s = S.from_address(addr1)
    s.o = x
    churn()
    assert s.o == x
finally:
    libc.free(addr1)

addr2 = libc.malloc(ctypes.sizeof(ctypes.py_object))
assert addr2
try:
    ptr = ctypes.cast(addr2, ctypes.POINTER(ctypes.py_object))
    ptr[0] = x
    churn()
    assert ptr[0] == x
finally:
    libc.free(addr2)
"""
        script_helper.assert_python_ok("-c", code)

    @unittest.skipUnless(sys.platform.startswith("linux"), "POSIX pthread test")
    def test_bug4_ffi_py_object_arg_retained_in_pthread_tls(self):
        # Opus R67 Bug 4: borrowed PyObject* passed via argtypes=[py_object]
        # to pthread_setspecific stays valid across inline-box churn.
        lib = C.PyDLL(None)
        key = C.c_uint()
        self.assertEqual(lib.pthread_key_create(C.byref(key), None), 0)
        try:
            lib.pthread_setspecific.argtypes = [C.c_uint, C.py_object]
            lib.pthread_setspecific.restype = C.c_int
            lib.pthread_getspecific.argtypes = [C.c_uint]
            lib.pthread_getspecific.restype = C.c_void_p

            x = int("1234567890")
            self.assertEqual(lib.pthread_setspecific(key, x), 0)
            _churn_inline_boxes(2_300_000_000, 2000)
            p = C.c_void_p(lib.pthread_getspecific(key))
            got = C.cast(C.pointer(p), C.POINTER(C.py_object))[0]
            self.assertEqual(got, x)
        finally:
            lib.pthread_key_delete(key)
        _check_gc_verify(self)


class TestR67CtypesShutdownSafety(unittest.TestCase):
    def test_bug2_warnings_filters_del_creates_cdata(self):
        # Exact Opus R67 Bug 2 repro: __del__ in warnings.filters creates and
        # mutates _ctypes._SimpleCData("O") during interpreter shutdown.
        code = r"""
import _ctypes, warnings

class O(_ctypes._SimpleCData):
    _type_ = "O"

class U:
    def __init__(self, cls):
        self.cls = cls
    def __del__(self, _int=int):
        x = self.cls(_int("987654321"))
        x.value = _int("111111111")
        assert x.value == 111111111

warnings.filters.append((U(O),))
print("OK_PRE_EXIT")
"""
        res = script_helper.assert_python_ok("-c", code)
        self.assertIn(b"OK_PRE_EXIT", res.out)

    @unittest.skipUnless(hasattr(os, "register_at_fork"), "requires os.register_at_fork")
    def test_n02_register_at_fork_late_cycle_reads_py_object(self):
        # Exact Neon R67-N02 repro: cyclic object in before_forkers reads
        # s.o during final shutdown GC without UAF or freelist corruption.
        code = r"""
import ctypes, os

class S(ctypes.Structure):
    _fields_ = [("o", ctypes.py_object)]

s = S()
s.o = int("10123456")

class LateCycle:
    def __init__(self, s):
        self.s = s
    def __call__(self):
        pass
    def __del__(self):
        assert self.s.o == 10123456

c = LateCycle(s)
c.cyc = c
os.register_at_fork(before=c)
"""
        script_helper.assert_python_ok("-c", code)

    @unittest.skipIf(_testcapi is None or not hasattr(_testcapi, "run_in_subinterp"),
                     "requires _testcapi.run_in_subinterp")
    def test_subinterp_warnings_del_with_ctypes_box(self):
        sub_code = """
import _ctypes, warnings

class O(_ctypes._SimpleCData):
    _type_ = "O"

class U:
    def __init__(self, cls):
        self.cls = cls
        self.obj = cls(int("987654321"))
    def __del__(self):
        assert self.obj.value == 987654321
        y = self.cls(int("111111111"))
        assert y.value == 111111111

warnings.filters.append((U(O),))
"""
        for _ in range(3):
            rc = _testcapi.run_in_subinterp(sub_code)
            self.assertEqual(rc, 0)
        _check_gc_verify(self)


class TestR67CtypesNoWeakrefLeakOrQuadraticSlowdown(unittest.TestCase):
    def test_bug3_repeated_from_buffer_same_value_bounded_memory(self):
        code = r"""
import ctypes, gc, tracemalloc

x = float("1234567.5")
ba = bytearray(ctypes.sizeof(ctypes.py_object))

def run(n):
    for _ in range(n):
        ctypes.py_object.from_buffer(ba).value = x

run(100)
gc.collect()
tracemalloc.start()
before = tracemalloc.get_traced_memory()[0]
run(20_000)
gc.collect()
delta = tracemalloc.get_traced_memory()[0] - before
tracemalloc.stop()
assert delta < 64 * 1024, f"leaked {delta} bytes in from_buffer loop"
"""
        script_helper.assert_python_ok("-c", code)

    def test_n04_c_void_p_from_buffer_zero_weakrefs_and_fast(self):
        seed = C.py_object(int("10000001"))
        ba = bytearray(C.sizeof(C.c_void_p))

        gc.collect()
        wrs_before = sum(
            1 for o in gc.get_objects() if isinstance(o, weakref.ReferenceType)
        )
        t0 = time.perf_counter()
        n = 30_000
        for _ in range(n):
            _p = C.c_void_p.from_buffer(ba)
        dt = time.perf_counter() - t0
        gc.collect()
        wrs_after = sum(
            1 for o in gc.get_objects() if isinstance(o, weakref.ReferenceType)
        )
        self.assertEqual(wrs_after - wrs_before, 0)
        # Generous upper bound for debug/assert/PYTHONMALLOC=debug runs;
        # O(N^2) took >200ms at N=30k and leaked 30,000 weakrefs.
        self.assertLess(dt, 2.0)
        del seed
        _check_gc_verify(self)


if __name__ == "__main__":
    unittest.main()
