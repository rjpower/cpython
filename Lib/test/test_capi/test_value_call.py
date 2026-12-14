"""Tests of the value vectorcall from the extension side.

The callables are in Modules/_testcapi/value_call.c and use only the object
API; the core runs them through its value-call adapters.
"""

import sys
import unittest
from test.support import import_helper
from test.support.script_helper import assert_python_failure

_testcapi = import_helper.import_module('_testcapi')


def add(a, b=10):
    return a + b


class Obj:
    def m(self, x):
        return (self, x)


class ExtensionCallableTests(unittest.TestCase):
    def test_object_vectorcall_and_tp_call_agree(self):
        vc = _testcapi.ObjVectorcall()(1, 2.5, x=3)
        tp = _testcapi.ObjTpCall()(1, 2.5, x=3)
        self.assertEqual(vc, tp)
        args, kwargs = vc
        self.assertEqual(args, (1, 2.5))
        self.assertIs(type(args[0]), int)
        self.assertIs(type(args[1]), float)
        self.assertEqual(kwargs, {'x': 3})

    def test_no_arguments(self):
        self.assertEqual(_testcapi.ObjVectorcall()(), ((), {}))
        self.assertEqual(_testcapi.ObjTpCall()(), ((), {}))


class VectorcallReplacementTests(unittest.TestCase):
    def test_replacement(self):
        def f(a, b=10):
            return a + b

        self.assertEqual(f(1), 11)
        _testcapi.set_vectorcall_replacement(f)
        try:
            self.assertEqual(f(1, 2), ("replaced", (1, 2)))
            self.assertEqual(_testcapi.vectorcall_function_call(f, 3),
                             ("replaced", (3,)))
            self.assertEqual(list(map(f, [1, 2])),
                             [("replaced", (1,)), ("replaced", (2,))])
        finally:
            _testcapi.restore_vectorcall(f)
        self.assertEqual(f(1), 11)
        self.assertEqual(f(1, 2), 3)
        self.assertEqual(list(map(f, [1, 2])), [11, 12])


class VectorcallFunctionCallTests(unittest.TestCase):
    def test_python_function(self):
        call = _testcapi.vectorcall_function_call
        self.assertEqual(call(add, 1, 2), 3)
        self.assertEqual(call(add, 1), 11)
        self.assertEqual(call(add, 1.5, 2.5), 4.0)

    def test_bound_method(self):
        o = Obj()
        self.assertEqual(_testcapi.vectorcall_function_call(o.m, 7), (o, 7))

    def test_type(self):
        self.assertIs(_testcapi.vectorcall_function_call(type, 5), int)

    def test_builtin(self):
        self.assertEqual(_testcapi.vectorcall_function_call(len, [1, 2]), 2)
        self.assertEqual(_testcapi.vectorcall_function_call(len, "abc"), 3)


class GetSelfRefTests(unittest.TestCase):
    def test_builtin_self(self):
        d = int.__dict__['bit_length']
        self.assertEqual(_testcapi.get_self_ref(d.__get__(5)), 5)
        lst = [1]
        self.assertIs(_testcapi.get_self_ref(lst.append), lst)

    def test_bound_method_self(self):
        o = Obj()
        self.assertIs(_testcapi.get_self_ref(o.m), o)


NULL_RESULT_CODE = """
import _testcapi
_testcapi.{name}()
"""


class NullResultTests(unittest.TestCase):
    def check_null_result(self, name):
        if hasattr(sys, 'gettotalrefcount'):
            # The adapter's check is fatal in a debug build.
            assert_python_failure('-c', NULL_RESULT_CODE.format(name=name))
            return
        with self.assertRaises(SystemError):
            getattr(_testcapi, name)()

    def test_null_result_vectorcall(self):
        self.check_null_result('null_result_vectorcall')

    def test_null_result_tpcall(self):
        self.check_null_result('null_result_tpcall')


class CFunctionFlagsBoundaryTests(unittest.TestCase):
    METH_VARARGS = 0x0001
    METH_KEYWORDS = 0x0002
    METH_NOARGS = 0x0004
    METH_O = 0x0008
    METH_CLASS = 0x0010
    METH_STATIC = 0x0020
    METH_FASTCALL = 0x0080
    METH_METHOD = 0x0200
    METH_VALUE = 0x0400
    CALL_CONV_MASK = (
        METH_VARARGS | METH_KEYWORDS | METH_NOARGS | METH_O
        | METH_FASTCALL | METH_METHOD | METH_VALUE
    )

    def test_meth_value_hides_call_convention_bits_externally(self):
        import time

        # METH_VALUE | METH_NOARGS and METH_VALUE | METH_O builtins/methods must
        # not expose calling-convention bits (or internal METH_VALUE) via the
        # public PyCFunction_GetFlags / PyCFunction_GET_FLAGS APIs.
        for fn in (time.time, [].copy, len, [].append, str.replace):
            if fn is str.replace:
                fn = "abc".replace
            f1 = _testcapi.cfunction_get_flags(fn)
            f2 = _testcapi.cfunction_GET_FLAGS(fn)
            self.assertEqual(f1, f2)
            self.assertEqual(f1 & self.CALL_CONV_MASK, 0, f"{fn!r}: flags={f1:#x}")

    def test_meth_value_preserves_modifier_flags(self):
        # Non-calling-convention modifiers like METH_STATIC / METH_CLASS remain
        # visible while calling-convention bits are masked out.
        for fn, expected in (
            (str.maketrans, self.METH_STATIC),
            (dict.fromkeys, self.METH_CLASS),
        ):
            f1 = _testcapi.cfunction_get_flags(fn)
            f2 = _testcapi.cfunction_GET_FLAGS(fn)
            self.assertEqual(f1, f2)
            self.assertEqual(f1 & self.CALL_CONV_MASK, 0)
            self.assertEqual(f1 & expected, expected)

    def test_regular_c_extension_flags_unchanged(self):
        self.assertEqual(
            _testcapi.cfunction_get_flags(_testcapi.cfunction_noargs_sample),
            self.METH_NOARGS,
        )
        self.assertEqual(
            _testcapi.cfunction_GET_FLAGS(_testcapi.cfunction_noargs_sample),
            self.METH_NOARGS,
        )
        self.assertEqual(
            _testcapi.cfunction_get_flags(_testcapi.get_self_ref),
            self.METH_O,
        )
        self.assertEqual(
            _testcapi.cfunction_GET_FLAGS(_testcapi.get_self_ref),
            self.METH_O,
        )
        self.assertEqual(
            _testcapi.cfunction_get_flags(_testcapi.vectorcall_function_call),
            self.METH_FASTCALL,
        )

    def test_cython_style_dispatcher_safe_on_meth_value(self):
        import time

        # Previously crashed with SIGSEGV when external dispatchers saw
        # METH_NOARGS / METH_O and directly called the PyValue-ABI ml_meth.
        t = _testcapi.cfunction_dispatch_noargs(time.time)
        self.assertIsInstance(t, float)
        self.assertGreater(t, 0.0)

        lst = [1, 2, 3]
        self.assertEqual(_testcapi.cfunction_dispatch_noargs(lst.copy), [1, 2, 3])
        self.assertEqual(_testcapi.cfunction_dispatch_o(len, lst), 3)
        self.assertIsNone(_testcapi.cfunction_dispatch_o(lst.append, 4))
        self.assertEqual(lst, [1, 2, 3, 4])

        # Regular C-extension functions still work through the direct-call path.
        self.assertEqual(
            _testcapi.cfunction_dispatch_noargs(_testcapi.cfunction_noargs_sample),
            42,
        )
        self.assertIs(_testcapi.cfunction_dispatch_o(_testcapi.get_self_ref, lst.append), lst)

    def test_methoddescr_meth_value_boundary(self):
        # Unbound METH_VALUE method descriptors must mask out calling-convention
        # bits (and internal METH_VALUE) via public PyMethodDescr_GetFlags().
        for descr in (list.copy, list.append, dict.get, str.replace):
            flags = _testcapi.methoddescr_get_flags(descr)
            self.assertEqual(flags & self.CALL_CONV_MASK, 0, f"{descr!r}: flags={flags:#x}")

        # Classmethod descriptors preserve METH_CLASS while masking call flags.
        cm_descr = dict.__dict__['fromkeys']
        cm_flags = _testcapi.methoddescr_get_flags(cm_descr)
        self.assertEqual(cm_flags & self.CALL_CONV_MASK, 0)
        self.assertEqual(cm_flags & self.METH_CLASS, self.METH_CLASS)

        # Regular C-extension method descriptors expose their calling-convention flags.
        self.assertEqual(
            _testcapi.methoddescr_get_flags(_testcapi.ObjTpCall.noargs_meth),
            self.METH_NOARGS,
        )
        self.assertEqual(
            _testcapi.methoddescr_get_flags(_testcapi.ObjTpCall.o_meth),
            self.METH_O,
        )

        # Non-descriptors raise SystemError (PyErr_BadInternalCall).
        with self.assertRaises(SystemError):
            _testcapi.methoddescr_get_flags(len)
        with self.assertRaises(SystemError):
            _testcapi.methoddescr_get_flags(42)

        # Cython-style unbound method descriptor dispatcher is safe on METH_VALUE
        # descriptors and still takes the direct path on regular C-extension ones.
        lst = [1, 2]
        self.assertEqual(_testcapi.methoddescr_dispatch_noargs(list.copy, lst), [1, 2])
        self.assertIsNone(_testcapi.methoddescr_dispatch_o(list.append, lst, 3))
        self.assertEqual(lst, [1, 2, 3])

        obj = _testcapi.ObjTpCall()
        self.assertEqual(
            _testcapi.methoddescr_dispatch_noargs(_testcapi.ObjTpCall.noargs_meth, obj),
            123,
        )
        self.assertIs(
            _testcapi.methoddescr_dispatch_o(_testcapi.ObjTpCall.o_meth, obj, lst),
            lst,
        )


class BorrowCompatTests(unittest.TestCase):
    def test_zero_borrow_objects_and_small_ints(self):
        s = "hello_borrow_" + "x"
        lst_elem = [10, 20]
        dct_elem = {"nested": 1}
        # Container holds PyObject* elements + immortal small ints (-5..1024)
        lst = [s, lst_elem, dct_elem, -5, 0, 42, 1024]
        tup = (s, lst_elem, dct_elem, -5, 0, 42, 1024)

        for unchecked in (False, True):
            for idx, expected in enumerate(lst):
                val, delta, rc_delta = _testcapi.borrow_compat_list_get(
                    lst, idx, unchecked, expected
                )
                self.assertEqual(delta, 0, f"list[{idx}] pushed {delta} onto borrow stack")
                self.assertEqual(val, expected)
                if idx < 3:
                    self.assertIs(val, expected)
                    self.assertEqual(rc_delta, 0)

                val_t, delta_t, rc_delta_t = _testcapi.borrow_compat_tuple_get(
                    tup, idx, unchecked, expected
                )
                self.assertEqual(delta_t, 0, f"tuple[{idx}] pushed {delta_t} onto borrow stack")
                self.assertEqual(val_t, expected)
                if idx < 3:
                    self.assertIs(val_t, expected)
                    self.assertEqual(rc_delta_t, 0)

            for seq in (lst, tup):
                for idx, expected in enumerate(seq):
                    val, delta = _testcapi.borrow_compat_seq_fast_get(seq, idx)
                    self.assertEqual(delta, 0)
                    self.assertEqual(val, expected)

    def test_mortal_inline_scalars_alive_and_freed(self):
        lst = [-6, 1025, 100000, 3.14159, -0.0]
        tup = tuple(lst)
        for unchecked in (False, True):
            for idx, expected in enumerate(lst):
                val, delta, _ = _testcapi.borrow_compat_list_get(lst, idx, unchecked)
                self.assertEqual(val, expected)
                self.assertEqual(delta, 1)
                val_t, delta_t, _ = _testcapi.borrow_compat_tuple_get(tup, idx, unchecked)
                self.assertEqual(val_t, expected)
                self.assertEqual(delta_t, 1)

        # Explicit Py_BEGIN_BORROW_SCOPE / Py_END_BORROW_SCOPE cleans up all mortal boxes.
        total, d_inside, d_after = _testcapi.borrow_compat_scope_stress(
            [1.5, 2.5, 100000, 42, -5, 1024]
        )
        self.assertAlmostEqual(total, 101065.0)
        # Only 1.5, 2.5, and 100000 should push onto the borrow stack (small ints push 0).
        self.assertEqual(d_inside, 3)
        self.assertEqual(d_after, 0)

    def test_dict_borrow_compat(self):
        s_val = "value_" + "abc"
        list_val = [1, 2, 3]
        d = {
            "str": s_val,
            "list": list_val,
            "small_neg": -5,
            "small_pos": 1024,
            "big_int": 100000,
            "flt": 3.14159,
        }
        for mode in ("getitem", "witherror", "string"):
            for k in ("str", "list", "small_neg", "small_pos"):
                val, delta, _ = _testcapi.borrow_compat_dict_get(d, k, mode)
                self.assertEqual(delta, 0, f"mode={mode}, key={k}")
                self.assertEqual(val, d[k])
                if k in ("str", "list"):
                    self.assertIs(val, d[k])
            for k in ("big_int", "flt"):
                val, delta, _ = _testcapi.borrow_compat_dict_get(d, k, mode)
                self.assertEqual(delta, 1, f"mode={mode}, key={k}")
                self.assertEqual(val, d[k])

        # Miss returns None with delta 0
        val, delta = _testcapi.borrow_compat_dict_get(d, "missing", "getitem")
        self.assertIsNone(val)
        self.assertEqual(delta, 0)
        # Unhashable key suppressed by PyDict_GetItem, raises in PyDict_GetItemWithError
        val, delta = _testcapi.borrow_compat_dict_get(d, [], "getitem")
        self.assertIsNone(val)
        self.assertEqual(delta, 0)
        with self.assertRaises(TypeError):
            _testcapi.borrow_compat_dict_get(d, [], "witherror")

    def test_dict_knownhash_preserves_hash(self):
        hash_calls = 0

        class TrackedKey:
            def __init__(self, tag, h):
                self.tag = tag
                self._h = h

            def __hash__(self):
                nonlocal hash_calls
                hash_calls += 1
                return self._h

            def __eq__(self, other):
                if isinstance(other, BadEqKey):
                    raise RuntimeError("boom in eq")
                return isinstance(other, TrackedKey) and self.tag == other.tag

        class BadEqKey:
            def __init__(self, h):
                self._h = h

            def __hash__(self):
                raise AssertionError("__hash__ must not be called")

            def __eq__(self, other):
                raise RuntimeError("boom in eq")

        k1 = TrackedKey("a", 12345)
        k2 = TrackedKey("a", 12345)
        val_obj = ["payload"]
        d = {k1: val_obj, "s": 100000}

        hash_calls = 0
        res, delta = _testcapi.borrow_compat_dict_knownhash(d, k2, 12345)
        self.assertEqual(hash_calls, 0)
        self.assertIs(res, val_obj)
        self.assertEqual(delta, 0)

        res2, delta2 = _testcapi.borrow_compat_dict_knownhash(d, "s", hash("s"))
        self.assertEqual(res2, 100000)
        self.assertEqual(delta2, 1)

        with self.assertRaisesRegex(RuntimeError, "boom in eq"):
            _testcapi.borrow_compat_dict_knownhash(d, BadEqKey(12345), 12345)

        with self.assertRaises(SystemError):
            _testcapi.borrow_compat_dict_knownhash([1, 2], "s", hash("s"))

    def test_dict_next_and_setdefault(self):
        obj_val = ["x"]
        d_zero = {"a": obj_val, "b": 42, "c": -5, "d": 1024}
        items, max_delta = _testcapi.borrow_compat_dict_next(d_zero)
        self.assertEqual(max_delta, 0)
        self.assertEqual(dict(items), d_zero)

        d_mixed = {"a": obj_val, 100000: 3.14159}
        items2, max_delta2 = _testcapi.borrow_compat_dict_next(d_mixed)
        self.assertEqual(max_delta2, 2)
        self.assertEqual(dict(items2), d_mixed)

        # PyDict_SetDefault zero-borrow on existing & inserted objects / small ints
        d_sd = {"existing": obj_val, "existing_small": 7, "existing_big": 100000}
        val, delta = _testcapi.borrow_compat_dict_setdefault(d_sd, "existing", 0)
        self.assertIs(val, obj_val)
        self.assertEqual(delta, 0)

        val, delta = _testcapi.borrow_compat_dict_setdefault(d_sd, "existing_small", 0)
        self.assertEqual(val, 7)
        self.assertEqual(delta, 0)

        val, delta = _testcapi.borrow_compat_dict_setdefault(d_sd, "existing_big", 0)
        self.assertEqual(val, 100000)
        self.assertEqual(delta, 1)

        new_obj = {"fresh": True}
        val, delta = _testcapi.borrow_compat_dict_setdefault(d_sd, "new_obj", new_obj)
        self.assertIs(val, new_obj)
        self.assertEqual(delta, 0)

        val, delta = _testcapi.borrow_compat_dict_setdefault(d_sd, "new_small", 99)
        self.assertEqual(val, 99)
        self.assertEqual(delta, 0)

        # Mortal float default stays alive after caller Py_DECREF
        got_flt = _testcapi.borrow_compat_dict_setdefault_mortal_float(d_sd, "mortal_flt")
        self.assertEqual(got_flt, 3.14159)
        self.assertEqual(d_sd["mortal_flt"], 3.14159)

    def test_misc_borrow_compat_zero_borrow(self):
        lst = [1, 2]
        o = Obj()
        def make_cell(x):
            return (lambda: x).__closure__[0]

        c_obj = make_cell(lst)
        res = _testcapi.borrow_compat_misc(lst.append, o.m, Obj, "m", c_obj)
        (sys_mod, d_sys), (cf_self, d_cf), (m_self, d_m), (t_attr, d_t), (c_val, d_c) = res
        self.assertIs(sys_mod, sys.modules)
        self.assertEqual(d_sys, 0)
        self.assertIs(cf_self, lst)
        self.assertEqual(d_cf, 0)
        self.assertIs(m_self, o)
        self.assertEqual(d_m, 0)
        self.assertIs(t_attr, Obj.m)
        self.assertEqual(d_t, 0)
        self.assertIs(c_val, lst)
        self.assertEqual(d_c, 0)

        # Small int in cell and bound method self also push 0
        c_small = make_cell(42)
        int_meth = int.__dict__["bit_length"].__get__(42)
        res2 = _testcapi.borrow_compat_misc(int_meth, o.m, Obj, "m", c_small)
        _, (cf_self2, d_cf2), _, _, (c_val2, d_c2) = res2
        self.assertEqual(cf_self2, 42)
        self.assertEqual(d_cf2, 0)
        self.assertEqual(c_val2, 42)
        self.assertEqual(d_c2, 0)

        # Large int / float in cell pushes 1 and stays valid
        c_flt = make_cell(3.14159)
        int_big_meth = int.__dict__["bit_length"].__get__(100000)
        res3 = _testcapi.borrow_compat_misc(int_big_meth, o.m, Obj, "m", c_flt)
        _, (cf_self3, d_cf3), _, _, (c_val3, d_c3) = res3
        self.assertEqual(cf_self3, 100000)
        self.assertEqual(d_cf3, 1)
        self.assertEqual(c_val3, 3.14159)
        self.assertEqual(d_c3, 1)

    def test_zero_roundtrip_numeric_and_list_capi(self):
        import math
        import _testlimitedcapi

        class IntSub(int):
            pass

        class FloatSub(float):
            pass

        class IdxObj:
            def __init__(self, v):
                self._v = v
            def __index__(self):
                return self._v

        # PyNumber_Index: exact ints (small, compact, 64-bit), subclasses, __index__
        for v in (-5, 0, 42, 1024, (1 << 29) - 1, -(1 << 29), (1 << 60) + 7):
            res = _testcapi.number_index(v)
            self.assertEqual(res, v)
            self.assertIs(type(res), int)
        self.assertIs(type(_testcapi.number_index(IntSub(9))), int)
        self.assertEqual(_testcapi.number_index(IntSub(9)), 9)
        self.assertEqual(_testcapi.number_index(IdxObj(123456)), 123456)
        with self.assertRaises(TypeError):
            _testcapi.number_index(1.5)

        # PyLong_As* direct exact-int fast paths (compact & non-compact spans)
        for v in (-5, 0, 1024, (1 << 29) - 1, -(1 << 29), (1 << 62) - 1, -(1 << 62)):
            self.assertEqual(_testlimitedcapi.pylong_aslonglong(v), v)
            self.assertEqual(_testlimitedcapi.pylong_aslong(v), v)
            self.assertEqual(_testlimitedcapi.pylong_as_ssize_t(v), v)
            self.assertEqual(_testlimitedcapi.pylong_aslonglongandoverflow(v), (v, 0))
            self.assertEqual(_testlimitedcapi.pylong_aslongandoverflow(v), (v, 0))
            if v >= 0:
                self.assertEqual(_testlimitedcapi.pylong_asunsignedlonglong(v), v)
                self.assertEqual(_testlimitedcapi.pylong_asunsignedlong(v), v)
                self.assertEqual(_testlimitedcapi.pylong_as_size_t(v), v)
            else:
                with self.assertRaises(OverflowError):
                    _testlimitedcapi.pylong_asunsignedlonglong(v)
                with self.assertRaises(OverflowError):
                    _testlimitedcapi.pylong_asunsignedlong(v)
                with self.assertRaises(OverflowError):
                    _testlimitedcapi.pylong_as_size_t(v)

        # Overflow & subclass / __index__ fallbacks
        self.assertEqual(_testlimitedcapi.pylong_aslonglongandoverflow(1 << 80), (-1, 1))
        self.assertEqual(_testlimitedcapi.pylong_aslonglongandoverflow(-(1 << 80)), (-1, -1))
        self.assertEqual(_testlimitedcapi.pylong_aslonglong(IntSub(77)), 77)
        self.assertEqual(_testlimitedcapi.pylong_aslonglong(IdxObj(88)), 88)
        self.assertEqual(_testlimitedcapi.pylong_asunsignedlonglong((1 << 64) - 1), (1 << 64) - 1)
        with self.assertRaises(OverflowError):
            _testlimitedcapi.pylong_asunsignedlonglong(1 << 64)

        # PyFloat_AsDouble: exact float (normal, NaN, inf), compact int, subclass
        self.assertEqual(_testlimitedcapi.float_asdouble(3.25), 3.25)
        self.assertTrue(math.isnan(_testlimitedcapi.float_asdouble(float("nan"))))
        self.assertEqual(_testlimitedcapi.float_asdouble(float("inf")), float("inf"))
        self.assertEqual(_testlimitedcapi.float_asdouble(-42), -42.0)
        self.assertEqual(_testlimitedcapi.float_asdouble(FloatSub(2.5)), 2.5)

        # PyList_GetItemRef: mortal objects, immortals, small ints, big ints, floats
        mortal_str = "item_" + "xyz"
        lst = [mortal_str, None, -5, 1024, 1 << 40, 2.75]
        for i, expected in enumerate(lst):
            got = _testlimitedcapi.list_get_item_ref(lst, i)
            self.assertEqual(got, expected)
            if i < 2:
                self.assertIs(got, expected)


if __name__ == "__main__":
    unittest.main()
