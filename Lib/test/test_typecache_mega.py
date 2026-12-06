"""Tests for megamorphic attribute lookup, L1 type cache, property bloom
invalidation, and fast ASCII/string operations."""

import gc
import sys
import unittest
import warnings
from test import support
from test.support import import_helper


def _mega_getattr_x(objs):
    """Force a megamorphic GetAttr.Generic site across >8 distinct types."""
    return [o.x for o in objs]


def _mega_getattr_y(objs):
    return [o.y for o in objs]


def _make_plain_classes(n=12):
    classes = []
    for i in range(n):
        cls = type(f"Plain_{i}", (), {"tag": i})
        classes.append(cls)
    return classes


class MegaAttrPropertyTests(unittest.TestCase):
    def test_property_added_and_removed_on_base_and_subclass(self):
        class Base:
            def __init__(self, v):
                self.x = v

        class Sub(Base):
            pass

        class SubSub(Sub):
            pass

        others = []
        for cls in _make_plain_classes(10):
            inst = cls()
            inst.x = cls.tag
            others.append(inst)

        b = Base(10)
        s = Sub(20)
        ss = SubSub(30)
        objs = others + [b, s, ss]

        # Warm megamorphic GetAttr.Generic with no properties anywhere.
        for _ in range(50):
            res = _mega_getattr_x(objs)
        self.assertEqual(res[-3:], [10, 20, 30])

        # Dynamically add a property on Base -> must invalidate Base, Sub, SubSub.
        Base.x = property(lambda self: self._override)
        b._override = 100
        s._override = 200
        ss._override = 300
        for _ in range(50):
            res = _mega_getattr_x(objs)
        self.assertEqual(res[-3:], [100, 200, 300])

        # Override property on Sub with a different property.
        Sub.x = property(lambda self: self._override + 1)
        for _ in range(50):
            res = _mega_getattr_x(objs)
        self.assertEqual(res[-3:], [100, 201, 301])

        # Remove property from Sub -> inherits Base's property again.
        del Sub.x
        for _ in range(50):
            res = _mega_getattr_x(objs)
        self.assertEqual(res[-3:], [100, 200, 300])

        # Remove property from Base -> back to instance attributes.
        del Base.x
        for _ in range(50):
            res = _mega_getattr_x(objs)
        self.assertEqual(res[-3:], [10, 20, 30])

    def test_class_with_properties_and_non_property_attrs(self):
        # Exercises the per-type property bloom filter on both matching and
        # non-matching attribute names.
        class WithProps:
            def __init__(self, v):
                self.x = v
                self.y = v * 2
                self.z = v * 3

            @property
            def prop_a(self):
                return self.x + 1

            @property
            def prop_b(self):
                return self.y + 2

        class WithPropsSub(WithProps):
            @property
            def prop_c(self):
                return self.z + 3

        others = []
        for cls in _make_plain_classes(10):
            inst = cls()
            inst.x = cls.tag
            inst.y = cls.tag * 2
            inst.prop_a = cls.tag + 100
            others.append(inst)

        w = WithProps(5)
        ws = WithPropsSub(7)
        objs = others + [w, ws]

        def get_prop_a(seq):
            return [o.prop_a for o in seq]

        for _ in range(50):
            self.assertEqual(_mega_getattr_x(objs)[-2:], [5, 7])
            self.assertEqual(_mega_getattr_y(objs)[-2:], [10, 14])
            self.assertEqual(get_prop_a(objs)[-2:], [6, 8])

        # Add a property on y dynamically, keep x as plain instance attr.
        WithProps.y = property(lambda self: self.x * 10)
        for _ in range(50):
            self.assertEqual(_mega_getattr_x(objs)[-2:], [5, 7])
            self.assertEqual(_mega_getattr_y(objs)[-2:], [50, 70])

        # Delete all properties and verify normal lookup resumes.
        del WithProps.y
        del WithProps.prop_a
        del WithProps.prop_b
        del WithPropsSub.prop_c
        w.prop_a = 999
        ws.prop_a = 888
        for _ in range(50):
            self.assertEqual(_mega_getattr_y(objs)[-2:], [10, 14])
            self.assertEqual(get_prop_a(objs)[-2:], [999, 888])

    def test_bases_reassignment_with_property(self):
        class BasePlain:
            pass

        class BaseProp:
            @property
            def x(self):
                return self._v + 1000

        class Target(BasePlain):
            def __init__(self, v):
                self._v = v
                self.x = v

        others = []
        for cls in _make_plain_classes(10):
            inst = cls()
            inst.x = cls.tag
            others.append(inst)

        t = Target(42)
        objs = others + [t]
        for _ in range(50):
            self.assertEqual(_mega_getattr_x(objs)[-1], 42)

        Target.__bases__ = (BaseProp,)
        for _ in range(50):
            self.assertEqual(_mega_getattr_x(objs)[-1], 1042)

        Target.__bases__ = (BasePlain,)
        for _ in range(50):
            self.assertEqual(_mega_getattr_x(objs)[-1], 42)

    def test_getattr_and_getattribute_dynamic_mutations(self):
        class Dyn:
            def __init__(self):
                self.x = 1

        class DynSub(Dyn):
            pass

        others = []
        for cls in _make_plain_classes(10):
            inst = cls()
            inst.x = cls.tag
            inst.y = cls.tag + 10
            others.append(inst)

        d = Dyn()
        ds = DynSub()
        objs = others + [d, ds]

        # Start plain.
        for _ in range(50):
            self.assertEqual(_mega_getattr_x(objs)[-2:], [1, 1])

        # Add __getattr__ -> slot_tp_getattr_hook with __getattr__ present.
        Dyn.__getattr__ = lambda self, name: f"fallback:{name}"
        for _ in range(50):
            self.assertEqual(_mega_getattr_x(objs)[-2:], [1, 1])
            self.assertEqual(_mega_getattr_y(objs)[-2:], ["fallback:y", "fallback:y"])

        # Add a property alongside __getattr__: property must still work.
        Dyn.y = property(lambda self: 777)
        for _ in range(50):
            self.assertEqual(_mega_getattr_y(objs)[-2:], [777, 777])

        # Delete __getattr__, add __getattribute__ -> frame target enabled.
        del Dyn.__getattr__
        del Dyn.y
        Dyn.__getattribute__ = lambda self, name: f"ga:{name}"
        for _ in range(50):
            self.assertEqual(_mega_getattr_x(objs)[-2:], ["ga:x", "ga:x"])
            self.assertEqual(_mega_getattr_y(objs)[-2:], ["ga:y", "ga:y"])

        # Add __getattr__ back alongside __getattribute__.
        def ga_raise(self, name):
            if name == "y":
                raise AttributeError(name)
            return object.__getattribute__(self, name)

        Dyn.__getattribute__ = ga_raise
        Dyn.__getattr__ = lambda self, name: f"after_ga:{name}"
        for _ in range(50):
            self.assertEqual(_mega_getattr_x(objs)[-2:], [1, 1])
            self.assertEqual(_mega_getattr_y(objs)[-2:], ["after_ga:y", "after_ga:y"])

        # Remove both hooks -> back to normal.
        del Dyn.__getattribute__
        del Dyn.__getattr__
        d.y = 55
        ds.y = 66
        for _ in range(50):
            self.assertEqual(_mega_getattr_x(objs)[-2:], [1, 1])
            self.assertEqual(_mega_getattr_y(objs)[-2:], [55, 66])

    def test_custom_mro_and_general_dict_keys(self):
        class CustomMeta(type):
            def mro(cls):
                return type.mro(cls)

        class CustomMRO(metaclass=CustomMeta):
            @property
            def x(self):
                return 314

        others = []
        for cls in _make_plain_classes(10):
            inst = cls()
            inst.x = cls.tag
            others.append(inst)

        c = CustomMRO()
        objs = others + [c]
        for _ in range(50):
            self.assertEqual(_mega_getattr_x(objs)[-1], 314)


class TypeCacheL1SafetyTests(unittest.TestCase):
    def test_non_interned_dynamic_attr_names_freed_and_reallocated(self):
        class Holder:
            pass

        h = Holder()
        h.alpha_0 = 0
        # Repeatedly allocate non-interned strings, look up both present and
        # missing attributes, free them, and force reuse of heap addresses.
        for i in range(200):
            present = "".join(["alpha_", str(i)])
            missing = "".join(["missing_", str(i)])
            setattr(h, present, i)
            self.assertEqual(getattr(h, present), i)
            self.assertIs(getattr(h, missing, None), None)
            del present, missing
            if i % 40 == 0:
                gc.collect()

        # Also exercise mortal interned strings via sys.intern().
        for i in range(200):
            cls = type(f"Ephemeral_{i}", (), {})
            name = sys.intern("".join(["ephemeral_attr_", str(i)]))
            setattr(cls, name, i)
            inst = cls()
            self.assertEqual(getattr(inst, name), i)
            self.assertIs(getattr(inst, sys.intern("".join(["no_attr_", str(i)])), None), None)
            del inst, cls, name
        gc.collect()

    def test_clear_type_cache_and_internal_invalidate(self):
        class Box:
            val = 123

        b = Box()
        for _ in range(20):
            self.assertEqual(b.val, 123)

        with warnings.catch_warnings():
            warnings.simplefilter("ignore", DeprecationWarning)
            sys._clear_type_cache()

        self.assertEqual(b.val, 123)
        Box.val = 456
        self.assertEqual(b.val, 456)

        _testinternalcapi = import_helper.import_module("_testinternalcapi")
        hit, val, ver = _testinternalcapi.type_cache_lookup(Box, "val")
        self.assertTrue(hit)
        self.assertEqual(val, 456)
        self.assertNotEqual(ver, 0)

        _testinternalcapi.type_cache_invalidate(Box)
        hit2, val2, ver2 = _testinternalcapi.type_cache_lookup(Box, "val")
        self.assertFalse(hit2)
        self.assertEqual(ver2, 0)

        # Re-populate after direct invalidate.
        self.assertEqual(b.val, 456)
        hit3, val3, ver3 = _testinternalcapi.type_cache_lookup(Box, "val")
        self.assertTrue(hit3)
        self.assertEqual(val3, 456)

    def test_static_builtins_megamorphic_lookup(self):
        builtins_objs = [
            1, 2.5, "abc", b"xyz", [1], (2,), {3: 4}, {5}, frozenset({6}),
            bytearray(b"a"), 1 + 2j, object(),
        ]

        def get_class(seq):
            return [o.__class__ for o in seq]

        def get_doc(seq):
            return [o.__doc__ is not None for o in seq]

        for _ in range(100):
            classes = get_class(builtins_objs)
            docs = get_doc(builtins_objs)
        self.assertEqual(classes[0], int)
        self.assertEqual(classes[2], str)
        self.assertTrue(all(docs))

    def test_l1_collision_thrashing_many_types(self):
        # Create >5000 (type, attr) pairs to force heavy L1 direct-mapped
        # collisions and verify every lookup returns the exact right value.
        classes = []
        instances = []
        for i in range(600):
            attrs = {f"a{j}": i * 100 + j for j in range(10)}
            cls = type(f"Mega_{i}", (), attrs)
            classes.append(cls)
            instances.append(cls())

        for _ in range(3):
            for i, inst in enumerate(instances):
                self.assertEqual(inst.a0, i * 100 + 0)
                self.assertEqual(inst.a5, i * 100 + 5)
                self.assertEqual(inst.a9, i * 100 + 9)

        # Mutate a subset and verify subclasses / instances observe the change.
        for i in range(0, 600, 17):
            classes[i].a5 = -i
        for i, inst in enumerate(instances):
            expected = -i if (i % 17 == 0) else (i * 100 + 5)
            self.assertEqual(inst.a5, expected)

    def test_subinterpreter_isolation(self):
        _interpreters = import_helper.import_module("_interpreters")

        # Warm static builtin L1 entries in main interpreter.
        for _ in range(50):
            self.assertEqual("hello".upper(), "HELLO")
            self.assertEqual([1, 2].copy(), [1, 2])
            self.assertEqual((42).bit_length(), 6)

        interp_id = _interpreters.create()
        try:
            _interpreters.exec(
                interp_id,
                """
class SubC:
    @property
    def p(self):
        return 42

c = SubC()
for _ in range(50):
    assert c.p == 42
    assert "world".upper() == "WORLD"
    assert [3, 4].copy() == [3, 4]
SubC.p = 99
for _ in range(50):
    assert c.p == 99
""",
            )
        finally:
            _interpreters.destroy(interp_id)

        # After subinterpreter teardown, main interpreter static builtin lookups
        # must remain completely valid.
        for _ in range(50):
            self.assertEqual("hello".upper(), "HELLO")
            self.assertEqual([1, 2].copy(), [1, 2])
            self.assertEqual((42).bit_length(), 6)


class FastAsciiAndStringEqualTests(unittest.TestCase):
    def test_ascii_char_indexing_all_kinds(self):
        ascii_s = "Hello, World!\n\t\x00\x7f"
        latin1_s = "a\xe9b\xffc"
        ucs2_s = "x\u03b1y\u2603z"
        ucs4_s = "p\U0001f600q\U0001f40dr"

        def index_loop(s):
            out = []
            for i in range(len(s)):
                out.append(s[i])
            return out

        def neg_index_loop(s):
            out = []
            for i in range(1, len(s) + 1):
                out.append(s[-i])
            return out

        for _ in range(80):
            self.assertEqual("".join(index_loop(ascii_s)), ascii_s)
            self.assertEqual("".join(index_loop(latin1_s)), latin1_s)
            self.assertEqual("".join(index_loop(ucs2_s)), ucs2_s)
            self.assertEqual("".join(index_loop(ucs4_s)), ucs4_s)
            self.assertEqual("".join(neg_index_loop(ascii_s)), ascii_s[::-1])
            self.assertEqual("".join(neg_index_loop(ucs4_s)), ucs4_s[::-1])

        # Verify ASCII characters return the canonical immortal singletons.
        for code in range(128):
            ch = chr(code)
            s = f"Z{ch}Z"
            self.assertIs(s[1], ch)
            u = f"\u03b1{ch}\U0001f600"
            self.assertIs(u[1], ch)

        with self.assertRaises(IndexError):
            _ = ascii_s[len(ascii_s)]
        with self.assertRaises(IndexError):
            _ = ascii_s[-len(ascii_s) - 1]

    def test_string_equality_edge_cases(self):
        def eq_pairs(pairs):
            return [a == b for a, b in pairs]

        def ne_pairs(pairs):
            return [a != b for a, b in pairs]

        # Build fresh non-interned strings so pointer equality is false.
        s_a1 = "".join(["a", "b", "c"])
        s_a2 = "".join(["a", "b", "c"])
        s_diff_first = "".join(["x", "b", "c"])
        s_diff_last = "".join(["a", "b", "d"])
        s_short = "".join(["a", "b"])
        s_empty1 = "" * 0
        s_empty2 = "abc"[3:]
        s_1a = "abc"[0]
        s_1b = "xyz"[0]
        s_u1 = "".join(["\u03b1", "b"])
        s_u2 = "".join(["\u03b1", "b"])
        s_u3 = "".join(["\u03b1", "c"])
        s_l1 = "".join(["\xe9", "z"])
        s_l2 = "".join(["\xe9", "z"])

        pairs = [
            (s_a1, s_a1),            # identical pointer
            (s_a1, s_a2),            # equal non-interned ASCII
            (s_a1, s_diff_first),    # differ at byte 0
            (s_a1, s_diff_last),     # differ at last byte
            (s_a1, s_short),         # different lengths
            (s_empty1, s_empty2),    # empty strings
            (s_1a, "a"),             # 1-char equal singleton
            (s_1a, s_1b),            # 1-char unequal singletons
            (s_u1, s_u2),            # equal UCS2
            (s_u1, s_u3),            # unequal UCS2
            (s_l1, s_l2),            # equal Latin1
            (s_l1, s_a1),            # Latin1 vs ASCII
        ]
        expected_eq = [
            True, True, False, False, False, True,
            True, False, True, False, True, False,
        ]
        expected_ne = [not x for x in expected_eq]

        for _ in range(80):
            self.assertEqual(eq_pairs(pairs), expected_eq)
            self.assertEqual(ne_pairs(pairs), expected_ne)

        # str subclass must still respect overridden __eq__.
        class LoudStr(str):
            def __eq__(self, other):
                return True

        ls = LoudStr("nope")
        self.assertTrue(ls == "different")
        self.assertTrue("different" == ls)


if __name__ == "__main__":
    unittest.main()
