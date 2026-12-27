"""Regression tests for Iter 105 Track 105A (Round-49 Modules + Method JIT fixes).

Covers:
1. R49-O07: _ctypes KeepRef_defer keeps displaced b_objects entries alive until
   after C memory writes (memmove / memcpy / Pointer.contents / staged setfunc)
   complete, preventing SIGSEGV/UAF when replacing b_objects unmaps an mmap.
2. R49-O06: ctypes.cast() only mutates exact dict or _CDataObjectsDict in
   cast_lock_held(), never dict subclasses such as collections.OrderedDict.
3. R49-O08: struct.pack / struct.pack_into inlined native/little-endian float
   fast path translates OverflowError on int inputs to struct.error
   ("int too large to convert"), matching upstream and big-endian paths.
4. R49-N01: Method JIT build_bound_bind_plan() validates PyValue_IsObject before
   unwrapping kwnames entries from co_consts, preventing SIGABRT on patched
   co_consts tuples containing inline values.
5. R49-N02 (Part 1): PyOS_AfterFork_Child() resets interp->types.mutation_depth
   to 0 so a forked child never inherits stuck mutation_depth > 0.
"""

from collections import OrderedDict, defaultdict
import math
import os
import struct
import subprocess
import sys
import unittest

try:
    import ctypes
except ImportError:
    ctypes = None

try:
    import mmap
except ImportError:
    mmap = None

try:
    import _testcapi
except ImportError:
    _testcapi = None


@unittest.skipIf(ctypes is None, "requires ctypes")
class CtypesKeepRefDeferAndCastTests(unittest.TestCase):
    @unittest.skipIf(mmap is None, "requires mmap")
    def test_cdata_set_struct_mmap_no_uaf(self):
        class Node(ctypes.Structure):
            _fields_ = [("buf", ctypes.c_char * 4096)]

        mm = mmap.mmap(-1, 8192)
        arr = (Node * 2).from_buffer(mm)
        p = ctypes.pointer(arr[0])
        del mm, arr
        p[1] = Node()
        p[0] = Node()

    @unittest.skipIf(mmap is None, "requires mmap")
    def test_cdata_set_self_copy_mmap_no_uaf(self):
        class Node(ctypes.Structure):
            _fields_ = [("buf", ctypes.c_char * 4096)]

        mm = mmap.mmap(-1, 8192)
        arr = (Node * 2).from_buffer(mm)
        arr[0].buf = b"hello"
        p = ctypes.pointer(arr[0])
        del mm, arr
        p[1] = Node()
        p[0] = p[0]

    @unittest.skipIf(mmap is None, "requires mmap")
    def test_setfunc_and_keepref_mmap_py_object_and_char_p(self):
        # Pointer to mmap-backed py_object subclass array (dict b_objects path)
        class BoxedPyObj(ctypes.py_object):
            pass

        mm = mmap.mmap(-1, 4096)
        arr = (BoxedPyObj * 2).from_buffer(mm)
        p = ctypes.pointer(arr[0])
        del mm, arr
        p[1] = BoxedPyObj(1234567890123)
        p[0] = BoxedPyObj(9876543210987)

        # Direct py_object array via cast to POINTER(py_object) (O_set staged path)
        mm1 = mmap.mmap(-1, 4096)
        arr1 = (ctypes.py_object * 2).from_buffer(mm1)
        p1 = ctypes.cast(arr1, ctypes.POINTER(ctypes.py_object))
        del mm1, arr1
        p1[1] = 1234567890123
        p1[0] = 9876543210987

        # Standalone c_char_p / c_wchar_p / py_object from_buffer (non-dict b_objects path)
        mm2 = mmap.mmap(-1, 4096)
        cp = ctypes.c_char_p.from_buffer(mm2)
        del mm2
        cp.value = b"staged-bytes"

        mm3 = mmap.mmap(-1, 4096)
        wp = ctypes.c_wchar_p.from_buffer(mm3)
        del mm3
        wp.value = "staged-wchars"

        mm4 = mmap.mmap(-1, 4096)
        po = ctypes.py_object.from_buffer(mm4)
        del mm4
        po.value = 1234567890123

    @unittest.skipIf(mmap is None, "requires mmap")
    def test_array_to_pointer_and_pointer_contents_mmap(self):
        # Array-to-pointer branch in _PyCData_set
        mm = mmap.mmap(-1, 4096)
        ptr_arr = (ctypes.POINTER(ctypes.c_int) * 2).from_buffer(mm)
        p = ctypes.pointer(ptr_arr[0])
        del mm, ptr_arr
        src = (ctypes.c_int * 2)(11, 22)
        p[1] = src
        p[0] = src

        # Pointer.contents on mmap-backed pointer
        mm2 = mmap.mmap(-1, 4096)
        p2 = ctypes.POINTER(ctypes.c_int).from_buffer(mm2)
        del mm2
        target = ctypes.c_int(42)
        p2.contents = target

    def test_cast_does_not_corrupt_ordereddict_or_dict_subclasses(self):
        class P(ctypes.py_object):
            _as_parameter_ = 0

        d = OrderedDict(a=1)
        ctypes.cast(P(ctypes.py_object(d)), ctypes.c_void_p)
        self.assertEqual(len(d), 1)
        self.assertEqual(list(d.keys()), ["a"])
        self.assertEqual(d.popitem(), ("a", 1))

        dd = defaultdict(int, a=2)
        ctypes.cast(P(ctypes.py_object(dd)), ctypes.c_void_p)
        self.assertEqual(dict(dd), {"a": 2})

        class SubDict(dict):
            pass

        sd = SubDict(x=3)
        ctypes.cast(P(ctypes.py_object(sd)), ctypes.c_void_p)
        self.assertEqual(dict(sd), {"x": 3})

    def test_cast_still_tracks_exact_dict_and_cdata_objects(self):
        class P(ctypes.py_object):
            _as_parameter_ = 0

        plain = {"a": 1}
        inner = ctypes.py_object(plain)
        ctypes.cast(P(inner), ctypes.c_void_p)
        self.assertIn(id(inner), plain)
        self.assertIs(plain[id(inner)], inner)

        src = (ctypes.c_int * 4)(1, 2, 3, 4)
        casted = ctypes.cast(src, ctypes.c_void_p)
        self.assertIsInstance(casted._objects, dict)
        self.assertIn(id(src), casted._objects)
        self.assertIs(casted._objects[id(src)], src)


class StructPackFloatIntOverflowTests(unittest.TestCase):
    def test_pack_and_pack_into_float_int_overflow(self):
        class MyInt(int):
            pass

        for fmt in ("f", "<f", ">f", "!f", "=f", "@f"):
            for val in (10**40, -10**40, 10**300, -10**300, MyInt(10**300)):
                with self.subTest(op="pack", fmt=fmt, val=type(val).__name__):
                    with self.assertRaisesRegex(
                        struct.error, r"^int too large to convert$"
                    ):
                        struct.pack(fmt, val)

                with self.subTest(op="pack_into", fmt=fmt, val=type(val).__name__):
                    buf = bytearray(8)
                    with self.assertRaisesRegex(
                        struct.error, r"^int too large to convert$"
                    ):
                        struct.pack_into(fmt, buf, 0, val)

            # Float overflow remains OverflowError
            for fval in (1e300, -1e300):
                with self.subTest(op="float_overflow", fmt=fmt, fval=fval):
                    with self.assertRaises(OverflowError):
                        struct.pack(fmt, fval)

            # Int too large for double becomes struct.error("required argument is not a float")
            with self.subTest(op="int_too_big_for_double", fmt=fmt):
                with self.assertRaisesRegex(
                    struct.error, r"^required argument is not a float$"
                ):
                    struct.pack(fmt, 10**400)

            # Non-finite floats pack cleanly
            for special in (float("inf"), float("-inf"), float("nan")):
                packed = struct.pack(fmt, special)
                unpacked, = struct.unpack(fmt, packed)
                if math.isnan(special):
                    self.assertTrue(math.isnan(unpacked))
                else:
                    self.assertEqual(unpacked, special)

        # Repeated format count
        for fmt in ("2f", "<2f", ">2f"):
            with self.assertRaisesRegex(struct.error, r"^int too large to convert$"):
                struct.pack(fmt, 1.0, 10**300)

        # Double and half-float sanity checks
        for fmt in ("d", "<d", ">d"):
            self.assertEqual(len(struct.pack(fmt, 10**300)), 8)
            with self.assertRaisesRegex(
                struct.error, r"^required argument is not a float$"
            ):
                struct.pack(fmt, 10**400)

        for fmt in ("e", "<e", ">e"):
            with self.assertRaisesRegex(struct.error, r"^int too large to convert$"):
                struct.pack(fmt, 10**5)
            with self.assertRaises(OverflowError):
                struct.pack(fmt, 1e300)


class MethodJitBoundBindPlanKwnamesTests(unittest.TestCase):
    def test_inline_kwnames_in_patched_co_consts_no_abort(self):
        class C:
            def m(self, a=1, b=2):
                return a + b

        bm = C().m

        for bad_kwnames in ((1,), (1.5,), (-7,), (None,), ("a", 1)):
            with self.subTest(bad_kwnames=bad_kwnames):
                def caller(fn, do_call):
                    if do_call:
                        try:
                            return fn(a=2)
                        except TypeError:
                            return 1
                    s = 0
                    for i in range(50):
                        s += i
                    return s

                co = caller.__code__
                new_consts = tuple(
                    bad_kwnames if v == ("a",) else v for v in co.co_consts
                )
                caller.__code__ = co.replace(co_consts=new_consts)

                for _ in range(20):
                    self.assertEqual(caller(bm, True), 1)
                for _ in range(500):
                    self.assertEqual(caller(bm, False), 1225)

    def test_valid_bound_method_kwarg_call_still_works(self):
        class C:
            def m(self, a=1, b=10):
                return a + b

        bm = C().m

        def caller(fn, x):
            return fn(a=x)

        for i in range(200):
            self.assertEqual(caller(bm, i), i + 10)


@unittest.skipIf(
    not hasattr(os, "fork") or _testcapi is None or not hasattr(_testcapi, "type_assign_version"),
    "requires os.fork and _testcapi.type_assign_version",
)
class ForkMutationDepthResetTests(unittest.TestCase):
    def test_fork_child_resets_type_mutation_depth(self):
        script = r"""
import os
import threading
import _testcapi

ready = threading.Event()
release = threading.Event()
armed = False

class EvilStr(str):
    def __hash__(self):
        return str.__hash__(self)

    def __eq__(self, other):
        if armed and not ready.is_set():
            ready.set()
            release.wait(timeout=5.0)
        return str.__eq__(self, other)

A = type("A", (), {EvilStr("__doc__"): "orig"})
armed = True

t = threading.Thread(target=lambda: setattr(A, "__doc__", "new"))
t.start()
assert ready.wait(timeout=5.0)

r, w = os.pipe()
pid = os.fork()
if pid == 0:
    os.close(r)
    class ChildCls:
        pass
    cv = _testcapi.type_assign_version(ChildCls)
    os.write(w, str(cv).encode())
    os.close(w)
    os._exit(0)

os.close(w)
_, status = os.waitpid(pid, 0)
child_v = os.read(r, 64).decode()
os.close(r)
release.set()
t.join()

class After:
    pass

print(f"CHILD:{status}:{child_v}")
print(f"PARENT:{_testcapi.type_assign_version(After)}")
"""
        proc = subprocess.run(
            [sys.executable, "-W", "ignore", "-c", script],
            capture_output=True,
            text=True,
            timeout=30,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, msg=proc.stderr)
        lines = proc.stdout.strip().splitlines()
        self.assertIn("CHILD:0:1", lines, msg=proc.stdout)
        self.assertIn("PARENT:1", lines, msg=proc.stdout)


if __name__ == "__main__":
    unittest.main()
