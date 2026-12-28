"""Regression tests for Iter 116 Track 116B (Round-60 Objects/ and _ctypes/ fixes).

Covers:
1. Modules/_ctypes/_ctypes.c (R60 Opus Bugs 1, 2, 4 & Neon R60-N02):
   - Re-entrant ctypes.resize() or Pointer.contents reassignment during
     KeepRef_defer() in ctypes_setfunc_and_keepref(), _PyCData_set() (both
     CData instance and array-to-pointer paths, plus tuple constructor path),
     and Pointer_set_contents_lock_held() recomputes the live destination
     pointer from the root container/pointer slot instead of writing through
     a stale freed pointer.
   - _PyCData_set() stages src->b_ptr bytes (stack fast path up to 256 bytes,
     PyMem_Malloc fallback above 256 bytes) inside the same critical section
     that captures GetKeepedObjects(src), before KeepRef_defer(), so
     re-entrant mutation of src cannot mismatch copied bytes against keep.
   - _PyCData_set() (both KeepRef_defer sites) and
     Pointer_set_contents_lock_held() honor deferred.clear_ptr_on_err by
     zeroing the recomputed destination slot before KeepRefDeferred_Release().
2. Objects/dictobject.c (R60 Opus Bug 8):
   - _PyDict_NewKeysForClass() reports a non-KeyError lookup failure for
     "__static_attributes__" in tp_dict via PyErr_WriteUnraisable() (matching
     upstream PyDict_GetItem) and returns the allocated shared keys intact
     rather than freeing them and triggering a false MemoryError in
     type_ready_managed_dict().
"""

import ctypes
import gc
import sys
import unittest
import warnings

try:
    import _testcapi
except ImportError:
    _testcapi = None

HAS_NOMEMORY = _testcapi is not None and hasattr(_testcapi, "set_nomemory")

_DICT_WATCH_CB = ctypes.CFUNCTYPE(
    ctypes.c_int, ctypes.c_int, ctypes.py_object, ctypes.py_object, ctypes.py_object
)
_API = ctypes.pythonapi
_API.PyDict_AddWatcher.argtypes = [_DICT_WATCH_CB]
_API.PyDict_AddWatcher.restype = ctypes.c_int
_API.PyDict_Watch.argtypes = [ctypes.c_int, ctypes.py_object]
_API.PyDict_Watch.restype = ctypes.c_int
_API.PyDict_ClearWatcher.argtypes = [ctypes.c_int]
_API.PyDict_ClearWatcher.restype = ctypes.c_int


def _fresh_str(ch):
    return "".join([ch] * 50)


def _fresh_bytes(ch):
    return b"".join([ch] * 50)


def _make_collider(target_key, callback):
    armed = [True]

    class Evil:
        def __hash__(self):
            return hash(target_key)

        def __eq__(self, other):
            if armed[0] and other == target_key:
                armed[0] = False
                callback()
            return False

    return Evil(), armed


class TestCtypesKeepRefResizeSafety(unittest.TestCase):
    def test_r60_bug1_array_py_object_inline_buf_resize(self):
        arr = (ctypes.py_object * 2)()
        arr[1] = _fresh_str("x")
        evil, armed = _make_collider("0", lambda: ctypes.resize(arr, 4096))
        arr._objects[evil] = None

        arr[0] = _fresh_str("old")
        # Re-arm collider for the overwriting assignment.
        armed[0] = True
        arr[0] = _fresh_str("new")
        self.assertFalse(armed[0])
        gc.collect()
        self.assertEqual(arr[0], _fresh_str("new"))

    def test_r60_bug1_array_py_object_external_buf_realloc(self):
        # 16 * 8 = 128 bytes > sizeof(b_value), so arr starts with an external
        # heap buffer and ctypes.resize() calls PyMem_Realloc().
        arr = (ctypes.py_object * 16)()
        arr[1] = _fresh_str("x")
        evil, armed = _make_collider("0", lambda: ctypes.resize(arr, 16384))
        arr._objects[evil] = None

        arr[0] = _fresh_str("old")
        armed[0] = True
        arr[0] = _fresh_str("new")
        self.assertFalse(armed[0])
        gc.collect()
        self.assertEqual(arr[0], _fresh_str("new"))

    def test_r60_bug1_char_p_and_wchar_p_setfunc_resize(self):
        arr_b = (ctypes.c_char_p * 2)()
        arr_b[1] = _fresh_bytes(b"x")
        evil_b, armed_b = _make_collider("0", lambda: ctypes.resize(arr_b, 4096))
        arr_b._objects[evil_b] = None
        arr_b[0] = _fresh_bytes(b"old")
        armed_b[0] = True
        arr_b[0] = _fresh_bytes(b"new")
        self.assertFalse(armed_b[0])
        gc.collect()
        self.assertEqual(arr_b[0], _fresh_bytes(b"new"))

        arr_w = (ctypes.c_wchar_p * 2)()
        arr_w[1] = _fresh_str("x")
        evil_w, armed_w = _make_collider("0", lambda: ctypes.resize(arr_w, 4096))
        arr_w._objects[evil_w] = None
        arr_w[0] = _fresh_str("old")
        armed_w[0] = True
        arr_w[0] = _fresh_str("new")
        self.assertFalse(armed_w[0])
        gc.collect()
        self.assertEqual(arr_w[0], _fresh_str("new"))

    def test_r60_bug1_cdata_set_py_object_instance_resize(self):
        class MyPyObj(ctypes.py_object):
            pass

        arr = (MyPyObj * 2)()
        arr[1] = MyPyObj(_fresh_str("x"))
        evil, armed = _make_collider("0", lambda: ctypes.resize(arr, 4096))
        arr._objects[evil] = None

        arr[0] = MyPyObj(_fresh_str("old"))
        armed[0] = True
        arr[0] = MyPyObj(_fresh_str("new"))
        self.assertFalse(armed[0])
        gc.collect()
        self.assertEqual(arr[0].value, _fresh_str("new"))

    def test_r60_bug1_cdata_set_large_struct_over_256_bytes_resize(self):
        class Big(ctypes.Structure):
            _fields_ = [
                ("pad", ctypes.c_char * 300),
                ("obj", ctypes.py_object),
            ]

        arr = (Big * 2)()
        arr[1].obj = _fresh_str("x")
        evil, armed = _make_collider("0", lambda: ctypes.resize(arr, 8192))
        arr._objects[evil] = None

        b1 = Big(pad=b"A" * 300, obj=_fresh_str("old"))
        arr[0] = b1
        del b1
        armed[0] = True
        b2 = Big(pad=b"B" * 300, obj=_fresh_str("new"))
        arr[0] = b2
        del b2
        self.assertFalse(armed[0])
        gc.collect()
        self.assertEqual(arr[0].pad, b"B" * 300)
        self.assertEqual(arr[0].obj, _fresh_str("new"))

    def test_r60_bug1_cdata_set_array_to_pointer_resize_dst_and_src(self):
        ptr_arr_t = ctypes.POINTER(ctypes.c_int) * 2
        int_arr_t = ctypes.c_int * 4

        # Resize dst during array-to-pointer assignment.
        dst = ptr_arr_t()
        init_a = int_arr_t(1, 2, 3, 4)
        dst[1] = init_a
        evil_d, armed_d = _make_collider("0", lambda: ctypes.resize(dst, 4096))
        dst._objects[evil_d] = None
        src_a = int_arr_t(10, 20, 30, 40)
        dst[0] = src_a
        self.assertFalse(armed_d[0])
        self.assertEqual([dst[0][i] for i in range(4)], [10, 20, 30, 40])

        # Resize src during array-to-pointer assignment.
        dst2 = ptr_arr_t()
        dst2[1] = init_a
        src_b = int_arr_t(50, 60, 70, 80)
        evil_s, armed_s = _make_collider("0", lambda: ctypes.resize(src_b, 4096))
        dst2._objects[evil_s] = None
        dst2[0] = src_b
        self.assertFalse(armed_s[0])
        self.assertEqual([dst2[0][i] for i in range(4)], [50, 60, 70, 80])

    def test_r60_bug1_pointer_set_contents_resize_self_and_target(self):
        x = ctypes.c_int(11)
        p = ctypes.pointer(x)
        y = ctypes.c_int(22)

        def resize_both():
            ctypes.resize(p, 4096)
            ctypes.resize(y, 4096)

        evil, armed = _make_collider("1", resize_both)
        p._objects[evil] = None
        p.contents = y
        self.assertFalse(armed[0])
        self.assertEqual(p.contents.value, 22)

    def test_r60_bug1_subobject_field_set_resizes_root_container(self):
        class Box(ctypes.Structure):
            _fields_ = [("p", ctypes.py_object)]

        arr = (Box * 2)()
        arr[1].p = _fresh_str("x")
        # Unique key for field 0 of element 0 is "0:0".
        evil, armed = _make_collider("0:0", lambda: ctypes.resize(arr, 4096))
        arr._objects[evil] = None

        arr[0].p = _fresh_str("old")
        armed[0] = True
        sub = arr[0]
        sub.p = _fresh_str("new")
        self.assertFalse(armed[0])
        gc.collect()
        self.assertEqual(arr[0].p, _fresh_str("new"))

    def test_r60_bug1_pointer_ass_item_reentrant_contents_swap(self):
        p = ctypes.pointer(ctypes.py_object(_fresh_str("init")))
        replacement = ctypes.py_object(_fresh_str("repl"))

        def swap_contents():
            p.contents = replacement

        evil, armed = _make_collider("0", swap_contents)
        p._objects[evil] = None
        p[0] = _fresh_str("written")
        self.assertFalse(armed[0])
        gc.collect()
        self.assertEqual(p[0], _fresh_str("written"))
        self.assertEqual(replacement.value, _fresh_str("written"))

    def test_r60_bug1_tuple_constructor_reentrant_resize(self):
        resized = [False]

        class ResizingStruct(ctypes.Structure):
            _fields_ = [("v", ctypes.c_int)]

            def __init__(self, v):
                super().__init__(v)
                if not resized[0]:
                    resized[0] = True
                    ctypes.resize(arr, 4096)

        arr = (ResizingStruct * 2)()
        arr[0] = (12345,)
        self.assertTrue(resized[0])
        self.assertEqual(arr[0].v, 12345)


class TestCtypesCDataSetSourceStaging(unittest.TestCase):
    def test_r60_bug2_py_object_src_swap_during_keepref(self):
        arr = (ctypes.py_object * 2)()
        arr[1] = _fresh_str("x")
        src = ctypes.py_object(_fresh_str("A"))

        def swap():
            src.value = _fresh_str("B")

        evil, armed = _make_collider("0", swap)
        arr._objects[evil] = None
        arr[0] = src
        self.assertFalse(armed[0])
        del src
        gc.collect()
        self.assertEqual(arr[0], _fresh_str("A"))

    def test_r60_bug2_char_p_and_wchar_p_src_swap(self):
        arr_b = (ctypes.c_char_p * 2)()
        arr_b[1] = _fresh_bytes(b"x")
        src_b = ctypes.c_char_p(_fresh_bytes(b"A"))
        evil_b, armed_b = _make_collider(
            "0", lambda: setattr(src_b, "value", _fresh_bytes(b"B"))
        )
        arr_b._objects[evil_b] = None
        arr_b[0] = src_b
        self.assertFalse(armed_b[0])
        del src_b
        gc.collect()
        self.assertEqual(arr_b[0], _fresh_bytes(b"A"))

        arr_w = (ctypes.c_wchar_p * 2)()
        arr_w[1] = _fresh_str("x")
        src_w = ctypes.c_wchar_p(_fresh_str("A"))
        evil_w, armed_w = _make_collider(
            "0", lambda: setattr(src_w, "value", _fresh_str("B"))
        )
        arr_w._objects[evil_w] = None
        arr_w[0] = src_w
        self.assertFalse(armed_w[0])
        del src_w
        gc.collect()
        self.assertEqual(arr_w[0], _fresh_str("A"))

    def test_r60_bug2_large_struct_over_256_bytes_src_mutated(self):
        class BigInts(ctypes.Structure):
            _fields_ = [("vals", ctypes.c_uint64 * 40)]

        arr = (BigInts * 2)()
        arr[1] = BigInts((ctypes.c_uint64 * 40)(*range(40)))
        src = BigInts((ctypes.c_uint64 * 40)(*([0x1122334455667788] * 40)))

        def mutate_src():
            for i in range(40):
                src.vals[i] = 0xDEADBEEFCAFEBABE

        evil, armed = _make_collider("0", mutate_src)
        arr._objects[evil] = None
        arr[0] = src
        self.assertFalse(armed[0])
        self.assertEqual(list(arr[0].vals), [0x1122334455667788] * 40)

    def test_r60_bug2_self_assignment_overlap(self):
        class BigInts(ctypes.Structure):
            _fields_ = [("vals", ctypes.c_uint64 * 40)]

        arr = (BigInts * 2)()
        arr[0] = BigInts((ctypes.c_uint64 * 40)(*range(40)))
        arr[0] = arr[0]
        self.assertEqual(list(arr[0].vals), list(range(40)))


@unittest.skipIf(not HAS_NOMEMORY, "requires _testcapi.set_nomemory")
class TestCtypesCDataSetClearPtrOnErr(unittest.TestCase):
    def test_r60_bug4_cdata_set_reentrant_eq_oom_clears_slot_no_uaf(self):
        arr = (ctypes.py_object * 2)()
        arr[1] = _fresh_str("x")

        def inner():
            arr[0] = ctypes.py_object(_fresh_str("S"))
            _testcapi.set_nomemory(0, 1)

        evil, armed = _make_collider("0", inner)
        arr._objects[evil] = None
        value = ctypes.py_object(10**6)
        try:
            arr[0] = value
        except MemoryError:
            pass
        finally:
            _testcapi.remove_mem_hooks()

        self.assertFalse(armed[0])
        gc.collect()
        _spray = [b"Z" * 64 for _ in range(256)]
        try:
            v = arr[0]
        except ValueError as exc:
            self.assertIn("NULL", str(exc))
        else:
            self.assertIn(v, (_fresh_str("S"), 10**6))

    def test_r60_neon_bug02_dict_watcher_oom_clears_slot_no_uaf(self):
        class MyPyObj(ctypes.py_object):
            pass

        class Holder:
            def __init__(self, tag):
                self.tag = tag

        arr = (MyPyObj * 2)()
        arr[0] = MyPyObj(0)
        d = arr._objects
        src = MyPyObj(1000000)
        fired = [False]

        def cb(event, watched, key, val):
            if event == 1 and not fired[0] and watched is d and key == "0":
                fired[0] = True
                arr[0] = MyPyObj(Holder("inner"))
                _testcapi.set_nomemory(0, 1)
            return 0

        c_cb = _DICT_WATCH_CB(cb)
        wid = _API.PyDict_AddWatcher(c_cb)
        self.assertGreaterEqual(wid, 0)
        try:
            self.assertEqual(_API.PyDict_Watch(wid, d), 0)
            try:
                arr[0] = src
            except MemoryError:
                pass
        finally:
            _testcapi.remove_mem_hooks()
            _API.PyDict_ClearWatcher(wid)

        self.assertTrue(fired[0])
        gc.collect()
        _spray = [b"Y" * 64 for _ in range(256)]
        try:
            v = arr[0].value
        except ValueError as exc:
            self.assertIn("NULL", str(exc))
        else:
            self.assertIsInstance(v, (Holder, int))

    def test_r60_bug4_combined_resize_and_clear_ptr_on_err(self):
        arr = (ctypes.py_object * 2)()
        arr[1] = _fresh_str("x")

        def inner():
            ctypes.resize(arr, 4096)
            arr[0] = ctypes.py_object(_fresh_str("S"))
            _testcapi.set_nomemory(0, 1)

        evil, armed = _make_collider("0", inner)
        arr._objects[evil] = None
        value = ctypes.py_object(10**6)
        try:
            arr[0] = value
        except MemoryError:
            pass
        finally:
            _testcapi.remove_mem_hooks()

        self.assertFalse(armed[0])
        gc.collect()
        _spray = [b"W" * 64 for _ in range(256)]
        try:
            v = arr[0]
        except ValueError as exc:
            self.assertIn("NULL", str(exc))
        else:
            self.assertIn(v, (_fresh_str("S"), 10**6))


class TestDictNewKeysForClassUnraisableLookup(unittest.TestCase):
    def test_r60_bug8_colliding_static_attributes_key_unraisable_not_memoryerror(self):
        class K:
            def __hash__(self):
                return hash("__static_attributes__")

            def __eq__(self, other):
                raise ValueError("boom")

        seen = []
        old_hook = sys.unraisablehook

        def hook(unraisable):
            seen.append((unraisable.exc_type, str(unraisable.exc_value)))

        sys.unraisablehook = hook
        try:
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", RuntimeWarning)
                A = type("A", (), {K(): 1})
        finally:
            sys.unraisablehook = old_hook

        self.assertEqual(seen, [(ValueError, "boom")])
        a = A()
        a.x = 1
        self.assertEqual(a.x, 1)

    def test_r60_bug8_colliding_key_raising_keyerror_is_ignored(self):
        class K:
            def __hash__(self):
                return hash("__static_attributes__")

            def __eq__(self, other):
                raise KeyError("ignored")

        seen = []
        old_hook = sys.unraisablehook
        sys.unraisablehook = lambda u: seen.append(u.exc_type)
        try:
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", RuntimeWarning)
                B = type("B", (), {K(): 1})
        finally:
            sys.unraisablehook = old_hook

        self.assertEqual(seen, [])
        b = B()
        b.y = 42
        self.assertEqual(b.y, 42)

    def test_r60_bug8_normal_static_attributes_preserved(self):
        class C:
            def __init__(self, x, y):
                self.x = x
                self.y = y

        c = C(10, 20)
        self.assertEqual((c.x, c.y), (10, 20))


if __name__ == "__main__":
    unittest.main()
