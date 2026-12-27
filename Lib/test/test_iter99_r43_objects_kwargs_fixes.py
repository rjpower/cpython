"""Regression tests for PyJIT Iter 99 Track 99B (Round-43 Objects/ & **kwargs fixes).

Covers:
1. R43-O7: descr_check_value() & try_fast_getset_get() custom-MRO omitting object
2. R43-N1 & R42-O2: Shared _PyDescrGetSnapshot in type_getattro_slow,
   generic_getattr_value_slow, and _PyValue_GetMethod
3. R43-N2: PyClassMethodDescr_Type.tp_call (classmethoddescr_call, retiring last
   _PyValue_TpCallThunk) accepting non-string **kwargs
4. R43-N4: str.format METH_VARARGS|METH_KEYWORDS non-string **kwargs semantics
5. R43-N5: Argument Clinic var_keyword (**kwargs) functions preserving
   METH_VARARGS|METH_KEYWORDS (SimpleNamespace.__replace__, ET.SubElement,
   atexit.register, _interpreters.new_config, structseq.__replace__,
   ZoneInfo.__init_subclass__, _testclinic_value.kwds_with_pos_only)
6. R43-O2: framelocalsproxy_new() formatting fully-qualified type names via %vT
"""

import atexit
import copy
from fractions import Fraction
import sys
import types
import unittest
import xml.etree.ElementTree as ET


class CustomMRODescrCheckTests(unittest.TestCase):
    def test_object_descriptors_reject_custom_mro_omitting_object(self):
        class M(type):
            def mro(cls):
                return [cls]

        class A:
            __slots__ = ()

        class X(metaclass=M):
            __slots__ = ()

        o = A()
        o.__class__ = X

        # wrapper_descriptor (__str__), getset_descriptor (__class__),
        # and method_descriptor (__reduce__) must all raise TypeError
        # instead of aborting in _PyWrapper_NewValue or succeeding.
        for attr in ("__str__", "__class__", "__reduce__"):
            d = object.__dict__[attr]
            for _ in range(5):
                with self.assertRaises(TypeError):
                    d.__get__(o, None)

        # Also exercise try_fast_getset_get() via a custom-MRO ModuleType
        # subclass whose MRO omits object (module_getattro delegates to
        # generic_getattr_value_with_cache -> try_fast_getset_get).
        class ModMeta(type):
            def mro(cls):
                return [cls, types.ModuleType]

        class ModX(types.ModuleType, metaclass=ModMeta):
            cls_descr = object.__dict__["__class__"]

        m = ModX("m")
        for _ in range(30):
            with self.assertRaises(TypeError):
                _ = m.cls_descr

    def test_normal_object_descriptors_still_work(self):
        class Normal:
            pass

        n = Normal()
        self.assertIs(object.__dict__["__class__"].__get__(n, Normal), Normal)
        self.assertIsInstance(object.__dict__["__str__"].__get__(n, Normal)(), str)


class DescrGetSnapshotTests(unittest.TestCase):
    def _make_str_key(self, target, hook):
        class StrKey(str):
            def __new__(cls, s):
                obj = super().__new__(cls, s)
                return obj

            def __hash__(self):
                return hash(target)

            def __eq__(self, other):
                if other == target:
                    hook()
                return False

        return StrKey

    def test_type_getattro_uses_saved_meta_get_on_class_swap(self):
        class MySM1(staticmethod):
            pass

        class MySM2(staticmethod):
            def __get__(self, obj, owner=None):
                return "SM2_OVERRIDDEN"

        sm1 = MySM1(lambda: "SM1_FUNC")

        class Meta1(type):
            a = sm1

        StrKey = self._make_str_key("a", lambda: setattr(sm1, "__class__", MySM2))
        Cls1 = Meta1("Cls1", (), {StrKey("b"): 1})
        res = Cls1.a
        val = res if isinstance(res, str) else res()
        self.assertEqual(val, "SM1_FUNC")

    def test_type_getattro_uses_saved_meta_get_on_type_mutation(self):
        class MySM3(staticmethod):
            pass

        sm3 = MySM3(lambda: "SM3_FUNC")

        class Meta3(type):
            a = sm3

        StrKey = self._make_str_key(
            "a",
            lambda: setattr(MySM3, "__get__", lambda s, o, t=None: "MUTATED_GET"),
        )
        Cls3 = Meta3("Cls3", (), {StrKey("b"): 1})
        res = Cls3.a
        val = res if isinstance(res, str) else res()
        self.assertEqual(val, "SM3_FUNC")

    def test_type_getattro_survives_deleting_meta_descr_get(self):
        class D:
            def __get__(self, obj, owner=None):
                return "from_D"

        d = D()

        class Meta(type):
            a = d

        armed = [True]

        def hook():
            if armed[0]:
                armed[0] = False
                del D.__get__

        StrKey = self._make_str_key("a", hook)
        Cls = Meta("Cls", (), {StrKey("b"): 1})
        res = Cls.a
        self.assertIs(res, d)

    def test_type_getattro_ignores_added_meta_descr_get(self):
        class Plain:
            pass

        p = Plain()

        class Meta(type):
            a = p

        armed = [True]

        def hook():
            if armed[0]:
                armed[0] = False
                Plain.__get__ = lambda self, obj, owner=None: "ADDED_GET"

        StrKey = self._make_str_key("a", hook)
        Cls = Meta("Cls", (), {StrKey("b"): 1})
        res = Cls.a
        self.assertIs(res, p)

    def test_generic_getattr_survives_deleting_descr_get(self):
        class D:
            def __get__(self, obj, typ):
                return "got"

        class C:
            attr = D()

        armed = [False]

        class K:
            def __hash__(self):
                return hash("attr")

            def __eq__(self, other):
                if armed[0]:
                    armed[0] = False
                    del D.__get__
                return False

        c = C()
        c.__dict__[K()] = 1
        armed[0] = True
        r = getattr(c, "attr")
        self.assertIs(type(r), D)

    def test_getmethod_survives_deleting_descr_get(self):
        class D:
            def __get__(self, obj, typ):
                return lambda: "from_D"

            def __call__(self):
                return "called_instance"

        class C:
            attr = D()

        armed = [False]

        class K:
            def __hash__(self):
                return hash("attr")

            def __eq__(self, other):
                if armed[0]:
                    armed[0] = False
                    del D.__get__
                return False

        c = C()
        c.__dict__[K()] = 1
        armed[0] = True
        self.assertEqual(c.attr(), "called_instance")


class NonStringKwargsTests(unittest.TestCase):
    def test_classmethod_descriptor_non_str_kwargs(self):
        try:
            import xxsubtype
        except ImportError:
            self.skipTest("xxsubtype not available")

        cm_descr = xxsubtype.spamlist.__dict__["classmeth"]
        self.assertEqual(type(cm_descr).__name__, "classmethod_descriptor")

        for _ in range(20):
            self.assertEqual(
                xxsubtype.spamlist.classmeth(**{1: 2}),
                (xxsubtype.spamlist, (), {1: 2}),
            )
            self.assertEqual(
                cm_descr(xxsubtype.spamlist, **{1: 2}),
                (xxsubtype.spamlist, (), {1: 2}),
            )
            self.assertEqual(
                cm_descr(xxsubtype.spamlist, "a", 3, **{1: 2}),
                (xxsubtype.spamlist, ("a", 3), {1: 2}),
            )

        with self.assertRaises(TypeError):
            cm_descr()
        with self.assertRaises(TypeError):
            cm_descr(42)

    def test_str_format_non_str_kwargs(self):
        for _ in range(20):
            self.assertEqual("hello".format(**{1: 2}), "hello")
            self.assertEqual("{0}".format("hi", **{1: 2}), "hi")
            self.assertEqual("{x}".format(x="ok", **{1: 2}), "ok")
            with self.assertRaises(IndexError):
                "{}".format(**{1: 2})
        # Unbound method_descriptor still uses vectorcall (matches upstream).
        with self.assertRaises(TypeError):
            str.format("hello", **{1: 2})

    def test_clinic_var_keyword_non_str_kwargs(self):
        # 1. SimpleNamespace.__replace__
        for _ in range(10):
            ns = types.SimpleNamespace(a=1)
            ns2 = ns.__replace__(**{1: 2})
            self.assertEqual(ns2.__dict__, {"a": 1, 1: 2})
            ns3 = copy.replace(ns, b=3)
            self.assertEqual(ns3.__dict__, {"a": 1, "b": 3})

        # 2. xml.etree.ElementTree.SubElement
        root = ET.Element("root")
        child = ET.SubElement(root, "child", **{1: 2})
        self.assertEqual(child.attrib, {1: 2})

        # 3. atexit.register
        def _noop(*a, **kw):
            pass

        reg = atexit.register(_noop, **{1: 2})
        try:
            self.assertIs(reg, _noop)
        finally:
            atexit.unregister(_noop)

        # 4. _interpreters.new_config raises ValueError (not TypeError)
        try:
            import _interpreters
        except ImportError:
            _interpreters = None
        if _interpreters is not None:
            with self.assertRaises(ValueError):
                _interpreters.new_config(**{1: 2})

        # 5. structseq.__replace__ raises unexpected field name TypeError
        with self.assertRaisesRegex(TypeError, r"Got unexpected field name\(s\): \[1\]"):
            sys.version_info.__replace__(**{1: 2})

        # 6. ZoneInfo.__init_subclass__ accepts non-str kwargs
        try:
            import zoneinfo
        except ImportError:
            zoneinfo = None
        if zoneinfo is not None:
            class SubZI(zoneinfo.ZoneInfo):
                pass
            self.assertIsNone(SubZI.__init_subclass__(**{1: 2}))

        # 7. _testclinic_value.kwds_with_pos_only
        try:
            import _testclinic_value
        except ImportError:
            _testclinic_value = None
        if _testclinic_value is not None:
            self.assertEqual(
                _testclinic_value.kwds_with_pos_only(1, 2, **{1: 2}),
                (1, 2, {1: 2}),
            )


class FrameLocalsProxyTypeNameTests(unittest.TestCase):
    def test_framelocalsproxy_new_qualified_type_name(self):
        Proxy = type(sys._getframe().f_locals)

        class Outer:
            class Inner:
                pass

        for bad, expected in [
            (Fraction(1, 2), "expect frame, not fractions.Fraction"),
            (42, "expect frame, not int"),
            (1.5, "expect frame, not float"),
            (None, "expect frame, not NoneType"),
        ]:
            with self.subTest(bad=bad):
                with self.assertRaises(TypeError) as cm:
                    Proxy(bad)
                self.assertEqual(str(cm.exception), expected)

        with self.assertRaises(TypeError) as cm:
            Proxy(Outer.Inner())
        self.assertIn("Outer.Inner", str(cm.exception))


if __name__ == "__main__":
    unittest.main()
