"""Regression tests for Iter 79 Round-28 OOM runtime fixes.

Covers:
1. Neon R28-01: _ctypes KeepRef / PyCData_set / Simple.value OOM must not leave
   dangling transient PyObject* box (or buffer) pointers in b_ptr across
   Array, Structure, Union, POINTER, Simple.value views, nested structs,
   tuple assignment, c_char_p / c_wchar_p, and Pointer.contents.
2. Neon R28-02: slot_tp_finalize() boxing OOM on a non-callable inline PyValue
   __del__ attribute must not pass NULL to PyErr_FormatUnraisable("%R", ...)
   and must preserve the original unraisable exception.
"""

import gc
import io
import sys
import unittest
from contextlib import redirect_stderr

try:
    import ctypes
except ImportError:
    ctypes = None

try:
    import _testcapi
except ImportError:
    _testcapi = None

HAS_NOMEMORY = _testcapi is not None and hasattr(_testcapi, "set_nomemory")


def _run_oom_sweep(fn, limit=12):
    """Run fn() under single-shot OOM at each allocation offset 0..limit-1."""
    saw_oom = False
    for k in range(limit):
        hold = [{i: i} for i in range(64)]
        _testcapi.set_nomemory(k, k + 1)
        oom = False
        try:
            fn()
        except MemoryError:
            oom = True
            saw_oom = True
        finally:
            _testcapi.remove_mem_hooks()
        del hold
        if oom:
            # Churn heap allocations to surface any freed transient box UAF.
            junk = [object() for _ in range(128)]
            del junk
    return saw_oom


@unittest.skipIf(ctypes is None or not HAS_NOMEMORY, "requires ctypes and _testcapi.set_nomemory")
class CtypesKeepRefOOMTests(unittest.TestCase):
    INLINE_VALUES = (1234567890123, -(1 << 40) - 7, 3.141592653589793, -0.0)

    def test_array_py_object_fresh_and_overwrite_oom(self):
        for val in self.INLINE_VALUES:
            with self.subTest(kind="fresh", val=val):
                def _step():
                    arr = (ctypes.py_object * 2)()
                    try:
                        arr[0] = val
                    except MemoryError:
                        # Slot must remain NULL (ValueError), never dangling.
                        _testcapi.remove_mem_hooks()
                        with self.assertRaises(ValueError):
                            _ = arr[0]
                        raise
                    _testcapi.remove_mem_hooks()
                    self.assertEqual(arr[0], val)

                self.assertTrue(_run_oom_sweep(_step, limit=10))

            with self.subTest(kind="overwrite_inline_to_inline", val=val):
                old_val = 9876543210987
                for k in range(10):
                    arr = (ctypes.py_object * 2)()
                    arr[0] = old_val
                    # Fill array's _objects dict slightly so resizing/insertion
                    # can hit OOM on a fresh or existing key.
                    _testcapi.set_nomemory(k, k + 1)
                    oom = False
                    try:
                        arr[0] = val
                    except MemoryError:
                        oom = True
                    finally:
                        _testcapi.remove_mem_hooks()
                    junk = [object() for _ in range(128)]
                    del junk
                    got = arr[0]
                    if oom:
                        self.assertEqual(got, old_val)
                    else:
                        self.assertEqual(got, val)

            with self.subTest(kind="overwrite_inline_to_heap", val=val):
                for k in range(10):
                    arr = (ctypes.py_object * 2)()
                    arr[0] = val
                    new_obj = ["heap", k]
                    _testcapi.set_nomemory(k, k + 1)
                    oom = False
                    try:
                        arr[0] = new_obj
                    except MemoryError:
                        oom = True
                    finally:
                        _testcapi.remove_mem_hooks()
                    junk = [object() for _ in range(128)]
                    del junk
                    got = arr[0]
                    if oom:
                        self.assertEqual(got, val)
                    else:
                        self.assertIs(got, new_obj)

    def test_structure_and_union_py_object_oom(self):
        class S(ctypes.Structure):
            _fields_ = [("o", ctypes.py_object), ("n", ctypes.c_int)]

        class U(ctypes.Union):
            _fields_ = [("o", ctypes.py_object), ("p", ctypes.c_void_p)]

        for cls in (S, U):
            for val in self.INLINE_VALUES:
                with self.subTest(cls=cls.__name__, val=val):
                    for k in range(10):
                        inst = cls()
                        _testcapi.set_nomemory(k, k + 1)
                        oom = False
                        try:
                            inst.o = val
                        except MemoryError:
                            oom = True
                        finally:
                            _testcapi.remove_mem_hooks()
                        junk = [object() for _ in range(128)]
                        del junk
                        if oom:
                            with self.assertRaises(ValueError):
                                _ = inst.o
                        else:
                            self.assertEqual(inst.o, val)

                    # Overwrite an existing inline value under OOM
                    for k in range(10):
                        inst = cls()
                        inst.o = 5555555555555
                        _testcapi.set_nomemory(k, k + 1)
                        oom = False
                        try:
                            inst.o = val
                        except MemoryError:
                            oom = True
                        finally:
                            _testcapi.remove_mem_hooks()
                        junk = [object() for _ in range(128)]
                        del junk
                        if oom:
                            self.assertEqual(inst.o, 5555555555555)
                        else:
                            self.assertEqual(inst.o, val)

    def test_pointer_py_object_indexed_and_contents_oom(self):
        for val in self.INLINE_VALUES:
            with self.subTest(val=val):
                for k in range(10):
                    slot = ctypes.py_object()
                    ptr = ctypes.pointer(slot)
                    _testcapi.set_nomemory(k, k + 1)
                    oom = False
                    try:
                        ptr[0] = val
                    except MemoryError:
                        oom = True
                    finally:
                        _testcapi.remove_mem_hooks()
                    junk = [object() for _ in range(128)]
                    del junk
                    if oom:
                        with self.assertRaises(ValueError):
                            _ = ptr[0]
                    else:
                        self.assertEqual(ptr[0], val)

        # Pointer.contents rollback on OOM
        a = ctypes.py_object(1111111111111)
        b = ctypes.py_object(2222222222222)
        for k in range(10):
            ptr = ctypes.pointer(a)
            _testcapi.set_nomemory(k, k + 1)
            oom = False
            try:
                ptr.contents = b
            except MemoryError:
                oom = True
            finally:
                _testcapi.remove_mem_hooks()
            junk = [object() for _ in range(128)]
            del junk
            got = ptr[0]
            if oom:
                self.assertIn(got, (1111111111111, 2222222222222))
            else:
                self.assertEqual(got, 2222222222222)

    def test_simple_value_and_subclass_view_oom(self):
        class MyPyObj(ctypes.py_object):
            pass

        # Standalone py_object.value = inline
        for val in self.INLINE_VALUES:
            for k in range(8):
                obj = ctypes.py_object()
                _testcapi.set_nomemory(k, k + 1)
                oom = False
                try:
                    obj.value = val
                except MemoryError:
                    oom = True
                finally:
                    _testcapi.remove_mem_hooks()
                junk = [object() for _ in range(64)]
                del junk
                if oom:
                    with self.assertRaises(ValueError):
                        _ = obj.value
                else:
                    self.assertEqual(obj.value, val)

        # View with b_base -> root container has CDataObjectsDict
        for val in self.INLINE_VALUES:
            with self.subTest(val=val):
                for k in range(10):
                    arr = (MyPyObj * 2)()
                    view = arr[0]
                    _testcapi.set_nomemory(k, k + 1)
                    oom = False
                    try:
                        view.value = val
                    except MemoryError:
                        oom = True
                    finally:
                        _testcapi.remove_mem_hooks()
                    junk = [object() for _ in range(128)]
                    del junk
                    if oom:
                        with self.assertRaises(ValueError):
                            _ = arr[0].value
                    else:
                        self.assertEqual(arr[0].value, val)

    def test_nested_struct_and_tuple_assignment_oom(self):
        class S(ctypes.Structure):
            _fields_ = [("o", ctypes.py_object)]

        val = 1234567890123
        for k in range(12):
            arr = (S * 2)()
            src = S(val)
            _testcapi.set_nomemory(k, k + 1)
            oom = False
            try:
                arr[0] = src
            except MemoryError:
                oom = True
            finally:
                _testcapi.remove_mem_hooks()
            del src
            junk = [object() for _ in range(128)]
            del junk
            if oom:
                with self.assertRaises(ValueError):
                    _ = arr[0].o
            else:
                self.assertEqual(arr[0].o, val)

        # Tuple branch in _PyCData_set creates a temporary S(val)
        for k in range(14):
            arr = (S * 2)()
            _testcapi.set_nomemory(k, k + 1)
            oom = False
            try:
                arr[0] = (val,)
            except (MemoryError, RuntimeError):
                oom = True
            finally:
                _testcapi.remove_mem_hooks()
            junk = [object() for _ in range(128)]
            del junk
            if oom:
                with self.assertRaises(ValueError):
                    _ = arr[0].o
            else:
                self.assertEqual(arr[0].o, val)

    def test_char_p_and_wchar_p_oom(self):
        for k in range(10):
            arr = (ctypes.c_wchar_p * 2)()
            _testcapi.set_nomemory(k, k + 1)
            oom = False
            try:
                arr[0] = "hello_wchar_" + str(k)
            except MemoryError:
                oom = True
            finally:
                _testcapi.remove_mem_hooks()
            junk = ["x" * 64 for _ in range(64)]
            del junk
            if oom:
                self.assertIsNone(arr[0])
            else:
                self.assertEqual(arr[0], "hello_wchar_" + str(k))

        for k in range(10):
            arr = (ctypes.c_char_p * 2)()
            _testcapi.set_nomemory(k, k + 1)
            oom = False
            try:
                arr[0] = b"hello_bytes_" + bytes([65 + k])
            except MemoryError:
                oom = True
            finally:
                _testcapi.remove_mem_hooks()
            junk = [b"y" * 64 for _ in range(64)]
            del junk
            if oom:
                self.assertIsNone(arr[0])
            else:
                self.assertEqual(arr[0], b"hello_bytes_" + bytes([65 + k]))

    def test_from_address_zero_type_error_does_not_deref(self):
        arr = (ctypes.c_int * 2).from_address(0)
        with self.assertRaises(TypeError):
            arr[0] = "not an int"


@unittest.skipIf(not HAS_NOMEMORY, "requires _testcapi.set_nomemory")
class SlotTpFinalizeInlineDelOOMTests(unittest.TestCase):
    def test_inline_noncallable_del_oom_no_crash(self):
        for bad_del in (1234567890, -(1 << 40), 3.141592653589793, -0.0):
            with self.subTest(bad_del=bad_del):
                class C:
                    __del__ = bad_del

                events = []
                old_hook = sys.unraisablehook
                sys.unraisablehook = lambda u: events.append(
                    u.exc_type.__name__ if u.exc_type else None
                )
                try:
                    with redirect_stderr(io.StringIO()):
                        for n in range(1, 25):
                            c = C()
                            _testcapi.set_nomemory(n, n + 1)
                            try:
                                del c
                            finally:
                                _testcapi.remove_mem_hooks()
                        gc.collect()
                finally:
                    sys.unraisablehook = old_hook

                self.assertGreater(len(events), 0)
                for exc_name in events:
                    self.assertIn(exc_name, ("TypeError", "MemoryError"))

    def test_inline_del_oom_preserves_outer_exception(self):
        class C:
            __del__ = 1234567890

        old_hook = sys.unraisablehook
        sys.unraisablehook = lambda u: None
        try:
            with redirect_stderr(io.StringIO()):
                for n in range(1, 20):
                    def _inner():
                        c = C()
                        _testcapi.set_nomemory(n, n + 1)
                        try:
                            raise RuntimeError("outer_sentinel")
                        finally:
                            del c
                            _testcapi.remove_mem_hooks()

                    with self.assertRaisesRegex(RuntimeError, "outer_sentinel"):
                        _inner()
        finally:
            sys.unraisablehook = old_hook


if __name__ == "__main__":
    unittest.main()
