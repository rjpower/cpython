"""Regression tests for Iter 117 Track 117B (Round-61 Objects/ and _ctypes/ fixes).

Covers:
1. Modules/_ctypes/_ctypes.c (R61 Opus Bugs 1, 1b, 2):
   - CDataPtrAnchor tracks only owned resizable buffers (root->b_needsfree &&
     root->b_base == NULL with ptr inside [root->b_ptr, root->b_ptr + root->b_size)).
   - Pointer destinations never save or re-dereference obj->b_ptr (pointer_slot):
     * Reassigning pp.contents = other inside S.__init__ during inner[0] = (7,)
       (where inner = pp.contents) no longer reads freed pointer_slot memory
       (fixing UAF SIGSEGV / heap-spray corruption).
     * Retargeting p.contents = b[0] inside S.__init__ during p[0] = (7,) or
       p[1] = (9,) writes to the originally selected target element (matching
       upstream) instead of redirecting to b[0] or raising spurious ValueError.
     * External targets pin root->b_objects (and backing entries) across
       callbacks so even unreferenced targets freed from b_objects stay alive
       until the write commits, with all pins released on normal and error paths.
2. Objects/dictobject.c (R61 Opus Bug 3):
   - _PyDict_NewKeysForClass() reports a non-KeyError lookup failure for
     "__static_attributes__" via PyErr_FormatUnraisable() with u.object is None
     and upstream's exact err_msg, never exposing raw mutable tp_dict.
"""

import ctypes as C
import gc
import sys
import unittest
import warnings
import weakref


def _fresh_str(ch):
    return "".join([ch] * 50)


class TestCtypesPointerAnchorFixes(unittest.TestCase):
    def test_r61_bug1_double_pointer_contents_reassign_with_spray(self):
        armed = [False]
        spray = []

        class S(C.Structure):
            _fields_ = [("x", C.c_int)]

            def __init__(self, x=0):
                super().__init__(x)
                if armed[0]:
                    armed[0] = False
                    pp.contents = other
                    spray.extend(C.pointer(victim) for _ in range(64))

        a, b, victim = S(1), S(2), S(3)
        other = C.pointer(b)
        pp = C.pointer(C.pointer(a))
        inner = pp.contents
        armed[0] = True
        inner[0] = (7,)
        self.assertEqual((a.x, b.x, victim.x), (7, 2, 3))

    def test_r61_bug1b_double_pointer_contents_reassign_no_spray(self):
        armed = [False]

        class S(C.Structure):
            _fields_ = [("x", C.c_int)]

            def __init__(self, x=0):
                super().__init__(x)
                if armed[0]:
                    armed[0] = False
                    pp.contents = other

        a, b = S(1), S(2)
        other = C.pointer(b)
        pp = C.pointer(C.pointer(a))
        inner = pp.contents
        armed[0] = True
        inner[0] = (7,)
        self.assertEqual((a.x, b.x), (7, 2))

    def test_r61_bug1_unreferenced_targets_pinned_across_retarget(self):
        # Single pointer where target Big(1) has no external Python reference.
        armed = [False]
        spray = []

        class Big(C.Structure):
            _fields_ = [("pad", C.c_char * 300), ("x", C.c_int)]

            def __init__(self, x=0):
                super().__init__(pad=b"A" * 300, x=x)
                if armed[0]:
                    armed[0] = False
                    p.contents = other
                    gc.collect()
                    spray.extend(b"Z" * 320 for _ in range(64))

        other = Big(2)
        p = C.pointer(Big(1))
        armed[0] = True
        p[0] = (7,)
        self.assertFalse(armed[0])
        self.assertEqual(other.x, 2)
        self.assertEqual(p[0].x, 2)

        # Double pointer where both inner pointer and Big(1) have no external
        # Python references, plus nested b_objects dict clearing.
        armed2 = [False]
        spray2 = []

        class Big2(C.Structure):
            _fields_ = [("pad", C.c_char * 300), ("x", C.c_int)]

            def __init__(self, x=0):
                super().__init__(pad=b"B" * 300, x=x)
                if armed2[0]:
                    armed2[0] = False
                    inner_objs = pp._objects.get("0")
                    if isinstance(inner_objs, dict):
                        inner_objs.clear()
                    pp.contents = other_ptr
                    gc.collect()
                    spray2.extend(b"Y" * 320 for _ in range(64))

        other2 = Big2(20)
        other_ptr = C.pointer(other2)
        pp = C.pointer(C.pointer(Big2(10)))
        inner = pp.contents
        armed2[0] = True
        inner[0] = (77,)
        self.assertFalse(armed2[0])
        self.assertEqual(other2.x, 20)
        self.assertEqual(pp.contents[0].x, 20)

    def test_r61_bug2_pointer_retarget_writes_original_element(self):
        armed = [False]

        class S(C.Structure):
            _fields_ = [("x", C.c_int)]

            def __init__(self, x=0):
                super().__init__(x)
                if armed[0]:
                    armed[0] = False
                    p.contents = b[0]

        a, b = (S * 2)(), (S * 2)()

        p = C.cast(a, C.POINTER(S))
        armed[0] = True
        p[0] = (7,)
        self.assertEqual((a[0].x, b[0].x), (7, 0))
        self.assertEqual(p[0].x, 0)

        p = C.cast(a, C.POINTER(S))
        armed[0] = True
        p[1] = (9,)
        self.assertEqual((a[1].x, b[1].x), (9, 0))
        self.assertEqual(p[0].x, 0)

        # Direct C.pointer() retargeting inside __init__.
        s1, s2 = S(1), S(2)
        p = C.pointer(s1)
        armed[0] = True
        p[0] = (42,)
        self.assertEqual((s1.x, s2.x, b[0].x), (42, 2, 0))
        self.assertEqual(p[0].x, 0)

    def test_r61_bug2_keepref_collider_retarget_matches_upstream_no_uaf(self):
        # Case A: orig is still referenced in Python -> orig gets the write.
        orig = C.py_object(_fresh_str("init"))
        p = C.pointer(orig)
        replacement = C.py_object(_fresh_str("repl"))
        armed = [False]

        class Evil:
            def __hash__(self):
                return hash("0")

            def __eq__(self, other):
                if armed[0] and other == "0":
                    armed[0] = False
                    p.contents = replacement
                return False

        p._objects[Evil()] = None
        del p._objects["0"]
        armed[0] = True
        p[0] = _fresh_str("written")
        self.assertFalse(armed[0])
        gc.collect()
        self.assertEqual(orig.value, _fresh_str("written"))
        self.assertEqual(replacement.value, _fresh_str("repl"))
        self.assertEqual(p[0], _fresh_str("repl"))

        # Case B: orig is NOT referenced in Python -> pinned across write, no UAF.
        p2 = C.pointer(C.py_object(_fresh_str("init2")))
        replacement2 = C.py_object(_fresh_str("repl2"))
        armed2 = [False]

        class Evil2:
            def __hash__(self):
                return hash("0")

            def __eq__(self, other):
                if armed2[0] and other == "0":
                    armed2[0] = False
                    p2.contents = replacement2
                    gc.collect()
                return False

        p2._objects[Evil2()] = None
        del p2._objects["0"]
        armed2[0] = True
        p2[0] = _fresh_str("written2")
        self.assertFalse(armed2[0])
        gc.collect()
        self.assertEqual(replacement2.value, _fresh_str("repl2"))
        self.assertEqual(p2[0], _fresh_str("repl2"))

    def test_r61_large_b_objects_dict_unicode_and_cast_pinning(self):
        # Large unicode-only b_objects dict (> 8 entries).
        armed = [False]

        class Big(C.Structure):
            _fields_ = [("pad", C.c_char * 300), ("x", C.c_int)]

            def __init__(self, x=0):
                super().__init__(pad=b"C" * 300, x=x)
                if armed[0]:
                    armed[0] = False
                    arr[5] = C.pointer(Big(222))
                    gc.collect()

        arr = (C.POINTER(Big) * 16)()
        for i in range(16):
            arr[i] = C.pointer(Big(i))
        inner = arr[5]
        armed[0] = True
        inner[0] = (999,)
        self.assertFalse(armed[0])
        self.assertEqual(arr[5][0].x, 222)

        # Large non-unicode b_objects dict (> 8 entries, int key from cast()).
        armed2 = [False]

        class ObjStruct(C.Structure):
            _fields_ = [("obj", C.py_object), ("x", C.c_int)]

            def __init__(self, obj=None, x=0):
                super().__init__(obj=obj, x=x)
                if armed2[0]:
                    armed2[0] = False
                    p._objects.clear()
                    gc.collect()

        big_arr = (ObjStruct * 12)()
        for i in range(12):
            big_arr[i].obj = _fresh_str(chr(65 + i))
        p = C.cast(big_arr, C.POINTER(ObjStruct))
        # Drop our local reference to big_arr before triggering __init__.
        del big_arr
        armed2[0] = True
        p[0] = (_fresh_str("Z"), 55)
        self.assertFalse(armed2[0])
        gc.collect()

    def test_r61_inner_pointer_set_contents_reentrant_outer_reassign(self):
        armed = [False]
        a, b, c = C.c_int(1), C.c_int(2), C.c_int(3)
        other = C.pointer(b)
        pp = C.pointer(C.pointer(a))

        class Evil:
            def __hash__(self):
                return hash("1:0")

            def __eq__(self, key):
                if armed[0] and key == "1:0":
                    armed[0] = False
                    pp.contents = other
                    gc.collect()
                return False

        pp._objects[Evil()] = None
        inner = pp.contents
        armed[0] = True
        inner.contents = c
        self.assertFalse(armed[0])
        self.assertEqual(pp.contents[0], 2)

    def test_r61_tuple_init_exception_releases_pins(self):
        armed = [False]

        class Failing(C.Structure):
            _fields_ = [("x", C.c_int)]

            def __init__(self, x=0):
                super().__init__(x)
                if armed[0]:
                    raise RuntimeError("init failed")

        p = C.pointer(Failing(1))
        ref = weakref.ref(p._objects["1"])
        armed[0] = True
        with self.assertRaises(RuntimeError):
            p[0] = (2,)
        del p
        gc.collect()
        self.assertIsNone(ref())

        # Also test owned-buffer resize still works (R60 Bug 1 regression check).
        resized = [False]

        class Resizing(C.Structure):
            _fields_ = [("x", C.c_int)]

            def __init__(self, x=0):
                super().__init__(x)
                if not resized[0]:
                    resized[0] = True
                    C.resize(arr, 4096)

        arr = (Resizing * 2)()
        arr[0] = (321,)
        self.assertTrue(resized[0])
        self.assertEqual(arr[0].x, 321)


class TestDictNewKeysForClassUnraisableFormat(unittest.TestCase):
    def test_r61_bug3_unraisable_object_is_none_and_exact_err_msg(self):
        class Evil:
            def __hash__(self):
                return hash("__static_attributes__")

            def __eq__(self, other):
                raise ValueError("boom")

        seen = []
        old_hook = sys.unraisablehook

        def hook(u):
            seen.append((u.err_msg, u.object, u.exc_type, str(u.exc_value)))

        sys.unraisablehook = hook
        try:
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", RuntimeWarning)
                cls = type("C", (), {Evil(): 1})
        finally:
            sys.unraisablehook = old_hook

        self.assertEqual(len(seen), 1)
        msg, obj, exc_type, exc_str = seen[0]
        self.assertIsNone(obj)
        self.assertEqual(
            msg,
            "Exception ignored in PyDict_GetItem(); consider using "
            "PyDict_GetItemRef() or PyDict_GetItemWithError()",
        )
        self.assertIs(exc_type, ValueError)
        self.assertEqual(exc_str, "boom")

        inst = cls()
        inst.attr = 42
        self.assertEqual(inst.attr, 42)


if __name__ == "__main__":
    unittest.main()
