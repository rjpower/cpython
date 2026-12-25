"""Regression tests for Iter 78 Track 78B extension-module Round-27 fixes."""

import copy
import gc
import io
import math
import pickle
import struct
import sys
import unittest

try:
    import ctypes
    import _ctypes
except ImportError:
    ctypes = None
    _ctypes = None


@unittest.skipIf(ctypes is None, "requires ctypes")
class CtypesCastInlineIdentityTests(unittest.TestCase):
    def _sample_values(self):
        return [
            0,
            1,
            -1,
            5,
            10**9,
            -(10**9),
            10**12 + 9,
            -(10**12) - 3,
            (1 << 50) - 1,
            -(1 << 50),
            0.0,
            -0.0,
            1.5,
            float("inf"),
            float("-inf"),
            10**30,
            "abc",
            (1, 2),
        ]

    def _assert_same_value(self, got, want):
        self.assertIs(type(got), type(want))
        if isinstance(want, float) and math.isnan(want):
            self.assertIs(got, want)
        else:
            self.assertEqual(got, want)
            if isinstance(want, float):
                self.assertEqual(
                    math.copysign(1.0, got), math.copysign(1.0, want)
                )

    def test_cast_id_py_object_value(self):
        for val in self._sample_values():
            with self.subTest(val=val):
                got = ctypes.cast(id(val), ctypes.py_object).value
                self._assert_same_value(got, val)
        nan = float("nan")
        got_nan = ctypes.cast(id(nan), ctypes.py_object).value
        self.assertIs(got_nan, nan)

    def test_py_object_from_address_buffer_and_union_inline_id(self):
        class U(ctypes.Union):
            _fields_ = [("p", ctypes.c_void_p), ("o", ctypes.py_object)]

        for val in (0, 10**9, -(10**12) - 3, 1.5, -0.0, float("inf")):
            with self.subTest(val=val):
                holder = ctypes.c_void_p(id(val))
                via_addr = ctypes.py_object.from_address(
                    ctypes.addressof(holder)
                ).value
                self._assert_same_value(via_addr, val)

                buf = bytearray(struct.pack("P", id(val)))
                via_buf = ctypes.py_object.from_buffer(buf).value
                self._assert_same_value(via_buf, val)

                u = U(p=id(val))
                self._assert_same_value(u.o, val)

                casted = ctypes.cast(id(val), ctypes.py_object)
                self.assertIn(repr(val), repr(casted))

    def test_null_py_object_still_raises_value_error(self):
        with self.assertRaises(ValueError):
            _ = ctypes.py_object().value
        with self.assertRaises(ValueError):
            _ = ctypes.cast(0, ctypes.py_object).value

    def test_pyobj_from_ptr_matches_cast(self):
        for val in self._sample_values():
            with self.subTest(val=val):
                got = _ctypes.PyObj_FromPtr(id(val))
                self._assert_same_value(got, val)

    def test_callback_returning_inline_identity_via_restype_py_object(self):
        cb_raw = ctypes.CFUNCTYPE(ctypes.c_void_p, ctypes.c_void_p)(lambda p: p)
        fn = ctypes.cast(cb_raw, ctypes.CFUNCTYPE(ctypes.py_object, ctypes.c_void_p))
        for val in (0, 10**9, 1.5, -0.0):
            with self.subTest(val=val):
                got = fn(id(val))
                self._assert_same_value(got, val)


@unittest.skipIf(_ctypes is None, "requires _ctypes")
class CtypesVoidpZeroTests(unittest.TestCase):
    def test_voidp_zero_raises_system_error(self):
        cases = [
            ("PyObj_FromPtr", (0,)),
            ("call_function", (0, ())),
            ("call_cdeclfunction", (0, ())),
        ]
        if hasattr(_ctypes, "dlclose"):
            cases.append(("dlclose", (0,)))
        if hasattr(_ctypes, "dlsym"):
            cases.append(("dlsym", (0, "x")))
        for name, args in cases:
            with self.subTest(func=name):
                fn = getattr(_ctypes, name)
                with self.assertRaises(SystemError):
                    fn(*args)

    def test_voidp_bad_types_raise_expected_errors(self):
        for bad in (None, "not-an-int", 1.5):
            with self.assertRaises(TypeError):
                _ctypes.PyObj_FromPtr(bad)
            with self.assertRaises(TypeError):
                _ctypes.call_function(bad, ())
        with self.assertRaises(OverflowError):
            _ctypes.PyObj_FromPtr(1 << 100)
        with self.assertRaises(OverflowError):
            _ctypes.call_function(1 << 100, ())


@unittest.skipIf(ctypes is None, "requires ctypes")
class CtypesObjectsDictCopyPickleTests(unittest.TestCase):
    def test_objects_dict_copy_deepcopy_and_pickle(self):
        arr = (ctypes.py_object * 2)(1.5, 10**9)
        d = arr._objects
        self.assertIsInstance(d, dict)

        d_copy = copy.copy(d)
        self.assertIs(type(d_copy), dict)
        self.assertEqual(d_copy, d)

        d_deep = copy.deepcopy(d)
        self.assertIs(type(d_deep), dict)
        self.assertEqual(d_deep, d)

        for proto in range(pickle.HIGHEST_PROTOCOL + 1):
            with self.subTest(protocol=proto):
                d_unpickled = pickle.loads(pickle.dumps(d, protocol=proto))
                self.assertIs(type(d_unpickled), dict)
                self.assertEqual(d_unpickled, d)

    def test_objects_dict_self_referential_deepcopy_and_pickle(self):
        arr = (ctypes.py_object * 2)(1.5, 10**9)
        d = arr._objects
        d["self"] = d

        d_deep = copy.deepcopy(d)
        self.assertIs(type(d_deep), dict)
        self.assertIs(d_deep["self"], d_deep)
        self.assertEqual(d_deep["0"], 1.5)
        self.assertEqual(d_deep["1"], 10**9)

        for proto in range(pickle.HIGHEST_PROTOCOL + 1):
            with self.subTest(protocol=proto):
                d_unpickled = pickle.loads(pickle.dumps(d, protocol=proto))
                self.assertIs(type(d_unpickled), dict)
                self.assertIs(d_unpickled["self"], d_unpickled)
                self.assertEqual(d_unpickled["0"], 1.5)
                self.assertEqual(d_unpickled["1"], 10**9)

    def test_cast_and_struct_copy_preserve_pinned_inline_boxes(self):
        class Inner(ctypes.Structure):
            _fields_ = [("a", ctypes.py_object), ("b", ctypes.py_object)]

        class Outer(ctypes.Structure):
            _fields_ = [("inner", Inner)]

        arr = (ctypes.py_object * 2)(1.5, 2.5)
        p = ctypes.cast(arr, ctypes.POINTER(ctypes.py_object))
        p[0] = 8.5
        del p

        s1 = Inner(3.5, 10**9 + 7)
        outer = Outer()
        outer.inner = s1
        del s1

        churn = [ctypes.py_object(float(i) + 0.125) for i in range(200)]
        gc.collect()
        self.assertEqual(len(churn), 200)
        self.assertEqual((arr[0], arr[1]), (8.5, 2.5))
        self.assertEqual((outer.inner.a, outer.inner.b), (3.5, 10**9 + 7))


class PickleMemoInlineIdentityTests(unittest.TestCase):
    def test_pickler_memo_copy_and_dedup_inline_values(self):
        nan = float("nan")
        values = [
            0,
            1,
            -1,
            10**9,
            -(10**9),
            (1 << 50) - 1,
            -(1 << 50),
            0.0,
            -0.0,
            1.5,
            float("inf"),
            float("-inf"),
            nan,
            10**30,
            "abc",
            [1, 2],
        ]
        for x in values:
            with self.subTest(x=x):
                p = pickle.Pickler(io.BytesIO())
                p.memo = {id(x): (0, x)}
                d = p.memo.copy()
                self.assertEqual(len(d), 1)
                k, (idx, v) = next(iter(d.items()))
                self.assertEqual(idx, 0)
                self.assertEqual(k, id(v))
                self.assertEqual(k, id(x))
                self.assertIs(v, x)

                p2 = pickle.Pickler(io.BytesIO())
                p2.memo = {1: (1, x), 2: (2, x)}
                d2 = p2.memo.copy()
                self.assertEqual(len(d2), 1)
                k2, (idx2, v2) = next(iter(d2.items()))
                self.assertEqual(k2, id(x))
                self.assertEqual(idx2, 2)
                self.assertIs(v2, x)

                p3 = pickle.Pickler(io.BytesIO())
                p3.memo = p2.memo
                d3 = p3.memo.copy()
                self.assertEqual(len(d3), 1)
                k3, (idx3, v3) = next(iter(d3.items()))
                self.assertEqual((k3, idx3), (k2, idx2))
                self.assertIs(v3, x)

                if not (isinstance(x, float) and math.isnan(x)):
                    for proto in range(pickle.HIGHEST_PROTOCOL + 1):
                        unpickled = pickle.loads(
                            pickle.dumps(p2.memo, protocol=proto)
                        )
                        self.assertEqual(unpickled, d2)

    def test_pickler_memo_distinct_identities_preserved(self):
        class MyInt(int):
            pass

        class MyFloat(float):
            pass

        p = pickle.Pickler(io.BytesIO())
        a, b, c = 1, 1.0, True
        p.memo = {1: (1, a), 2: (2, b), 3: (3, c)}
        d = p.memo.copy()
        self.assertEqual(len(d), 3)
        self.assertEqual(set(d.keys()), {id(a), id(b), id(c)})

        p0 = pickle.Pickler(io.BytesIO())
        z1, z2 = 0.0, -0.0
        p0.memo = {1: (1, z1), 2: (2, z2)}
        d0 = p0.memo.copy()
        self.assertEqual(len(d0), 2)
        self.assertEqual(set(d0.keys()), {id(z1), id(z2)})

        pn = pickle.Pickler(io.BytesIO())
        n1, n2 = float("nan"), float("nan")
        pn.memo = {1: (1, n1), 2: (2, n2)}
        self.assertEqual(len(pn.memo.copy()), 2)

        ps = pickle.Pickler(io.BytesIO())
        mi1, mi2 = MyInt(5), MyInt(5)
        mf1, mf2 = MyFloat(1.5), MyFloat(1.5)
        ps.memo = {1: (1, mi1), 2: (2, mi2), 3: (3, mf1), 4: (4, mf2)}
        self.assertEqual(len(ps.memo.copy()), 4)

    def test_pickler_memo_resize_gc_and_clear(self):
        p = pickle.Pickler(io.BytesIO())
        items = (
            [i * 1000003 for i in range(60)]
            + [float(i) + 0.5 for i in range(60)]
            + [[i] for i in range(20)]
        )
        p.memo = {i: (i, v) for i, v in enumerate(items)}
        gc.collect()
        d = p.memo.copy()
        self.assertEqual(len(d), len(items))
        for i, v in enumerate(items):
            self.assertIn(id(v), d)
            idx, got = d[id(v)]
            self.assertEqual(idx, i)
            self.assertIs(got, v)
        p.memo.clear()
        self.assertEqual(p.memo.copy(), {})


if __name__ == "__main__":
    unittest.main()
