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


if __name__ == "__main__":
    unittest.main()
