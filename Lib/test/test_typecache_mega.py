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


class TestTypeCacheMegamorphic(unittest.TestCase):

    def test_megamorphic_multiclass_getattr_setattr(self):
        # Create 64 classes with varying attribute orders so the same attr
        # names land at different ht_cached_keys indices across classes,
        # exercising 2-way L1 hits, evictions, and direct inline-slot reads.
        classes = []
        objs = []
        for i in range(64):
            def make_cls(idx):
                class C:
                    cls_val = idx * 10
                    def method(self):
                        return idx + self.x
                    @property
                    def prop(self):
                        return self.x * 2 + idx
                C.__name__ = f"MegaC{idx}"
                return C
            cls = make_cls(i)
            classes.append(cls)
            o = cls()
            # Vary attribute insertion order so 'x' gets different slot indices
            for pad in range(i % 6):
                setattr(o, f"pad_{pad}", pad)
            o.x = i
            o.y = i + 100
            objs.append(o)

        # Warm and exercise megamorphic getattr / method / property / setattr
        for r in range(5):
            total = 0
            for i, o in enumerate(objs):
                self.assertEqual(o.x, i + r)
                self.assertEqual(o.y, i + 100)
                self.assertEqual(o.cls_val, i * 10)
                self.assertEqual(o.method(), i + (i + r))
                self.assertEqual(o.prop, (i + r) * 2 + i)
                self.assertFalse(hasattr(o, "nonexistent_mega_attr"))
                o.x = i + r + 1
                total += o.x
            self.assertEqual(total, sum(i + r + 1 for i in range(64)))

    def test_shadow_method_and_nondata_descriptor_after_l1_population(self):
        class NonDataDescr:
            def __get__(self, obj, objtype=None):
                if obj is None:
                    return self
                return ("descr", obj.tag)

        class C:
            nd = NonDataDescr()
            cval = "class_val"
            def m(self):
                return ("method", self.tag)

        c1 = C()
        c1.tag = 1
        c2 = C()
        c2.tag = 2
        c_empty = C()

        # Populate L1 with INST_NOT_IN_KEYS for m, nd, cval
        for _ in range(10):
            self.assertEqual(c1.m(), ("method", 1))
            self.assertEqual(c2.m(), ("method", 2))
            self.assertEqual(c1.nd, ("descr", 1))
            self.assertEqual(c1.cval, "class_val")
            self.assertEqual(c_empty.cval, "class_val")

        # Now dynamically shadow m, nd, cval on c1 (mutates ht_cached_keys!)
        c1.m = lambda: "shadowed_m"
        c1.nd = "shadowed_nd"
        c1.cval = "shadowed_cval"

        for _ in range(10):
            self.assertEqual(c1.m(), "shadowed_m")
            self.assertEqual(c1.nd, "shadowed_nd")
            self.assertEqual(c1.cval, "shadowed_cval")
            # Unshadowed instances must still resolve class attrs/descriptors
            self.assertEqual(c2.m(), ("method", 2))
            self.assertEqual(c2.nd, ("descr", 2))
            self.assertEqual(c2.cval, "class_val")
            self.assertEqual(c_empty.cval, "class_val")

        # Delete shadowed attrs on c1 -> must revert to class attrs/descriptors
        del c1.m
        del c1.nd
        del c1.cval
        for _ in range(10):
            self.assertEqual(c1.m(), ("method", 1))
            self.assertEqual(c1.nd, ("descr", 1))
            self.assertEqual(c1.cval, "class_val")

    def test_overflow_shared_keys_and_detach_dict(self):
        class C:
            def m(self):
                return "from_class"

        c_small = C()
        # Populate L1 with INST_NOT_IN_KEYS for 'm'
        for _ in range(10):
            self.assertEqual(c_small.m(), "from_class")

        # Fill ht_cached_keys past SHARED_KEYS_MAX_SIZE (>30) so dict detaches
        c_big = C()
        for k in range(40):
            setattr(c_big, f"k{k}", k)

        # Re-warm L1 on c_small (m is still NOT in ht_cached_keys!)
        for _ in range(10):
            self.assertEqual(c_small.m(), "from_class")
            self.assertEqual(c_big.m(), "from_class")

        # Shadow 'm' on c_big (which has detached dict: values->valid == 0,
        # so ht_cached_keys & tp_version_tag do NOT change!)
        c_big.m = lambda: "from_detached"
        for _ in range(10):
            self.assertEqual(c_big.m(), "from_detached")
            self.assertEqual(c_small.m(), "from_class")

    def test_old_instance_smaller_capacity_than_shared_keys(self):
        class C:
            pass

        # Create many instances so dk_usable shrinks, then keep an old instance
        old_instances = [C() for _ in range(32)]
        c_old = old_instances[-1]
        c_old.a0 = 0

        # Add more attributes on another instance (grows ht_cached_keys)
        c_new = C()
        for k in range(12):
            setattr(c_new, f"a{k}", k)

        # Warm L1 for a11 on c_new (INST_INLINE_SLOT with ix > c_old capacity)
        for _ in range(10):
            self.assertEqual(c_new.a11, 11)
            self.assertFalse(hasattr(c_old, "a11"))
            with self.assertRaises(AttributeError):
                _ = c_old.a11

        # Now set a11 on c_old (must materialize & detach, then read back)
        c_old.a11 = 999
        for _ in range(10):
            self.assertEqual(c_old.a11, 999)
            self.assertEqual(c_new.a11, 11)

    def test_dict_direct_mutation_and_class_reassignment(self):
        class A:
            x = "A.x"
            def who(self):
                return "A"

        class B:
            x = "B.x"
            def who(self):
                return "B"

        o = A()
        o.a = 1
        # Warm L1
        for _ in range(10):
            self.assertEqual(o.a, 1)
            self.assertEqual(o.x, "A.x")
            self.assertEqual(o.who(), "A")

        # Mutate via __dict__ (still split dict)
        o.__dict__["a"] = 2
        self.assertEqual(o.a, 2)
        o.__dict__["x"] = "inst.x"
        self.assertEqual(o.x, "inst.x")

        # Insert non-str key -> converts to DICT_KEYS_GENERAL
        o.__dict__[123] = "non_str"
        self.assertEqual(o.a, 2)
        self.assertEqual(o.x, "inst.x")

        # Clear __dict__
        o.__dict__.clear()
        self.assertEqual(o.x, "A.x")
        self.assertFalse(hasattr(o, "a"))

        # Reassign __class__
        o2 = A()
        o2.a = 10
        self.assertEqual(o2.a, 10)
        o2.__class__ = B
        self.assertEqual(o2.a, 10)
        self.assertEqual(o2.x, "B.x")
        self.assertEqual(o2.who(), "B")

        # Dynamic class mutation after L1 population
        A.a = property(lambda self: 777)
        o3 = A()
        self.assertEqual(o3.a, 777)
        del A.a
        self.assertFalse(hasattr(o3, "a"))

    def test_str_subclass_name_and_general_dict_side_effects(self):
        eq_calls = []

        class WeirdKey:
            def __hash__(self):
                return hash("target")
            def __eq__(self, other):
                eq_calls.append(other)
                return False

        class StrSub(str):
            def __hash__(self):
                eq_calls.append("hash")
                return super().__hash__()

        class C:
            target = "from_class"

        # Empty instance with str subclass must still invoke custom __hash__
        c_empty = C()
        s = StrSub("target")
        self.assertEqual(getattr(c_empty, s), "from_class")
        self.assertIn("hash", eq_calls)

        # General-key dict invoking __eq__ that mutates C during getattr
        eq_calls.clear()
        c = C()
        c.__dict__[WeirdKey()] = 1
        self.assertEqual(c.target, "from_class")
        self.assertIn("target", eq_calls)

    def test_metaclass_and_class_getattro(self):
        class MetaDataDescr:
            def __get__(self, obj, owner=None):
                return ("meta_data", obj.__name__ if obj else None)
            def __set__(self, obj, value):
                pass

        class MetaNonDataDescr:
            def __get__(self, obj, owner=None):
                return ("meta_nondata", obj.__name__ if obj else None)

        class CustomDescr:
            def __get__(self, obj, owner=None):
                return ("custom", obj, owner.__name__)

        class Meta(type):
            md = MetaDataDescr()
            mnd = MetaNonDataDescr()
            mplain = 42

        class Cls(metaclass=Meta):
            md = "shadowed_by_meta_data"
            mnd = "shadows_meta_nondata"
            cval = 99
            cd = CustomDescr()
            def meth(self):
                return 1
            @staticmethod
            def sm():
                return 2
            @classmethod
            def cm(cls):
                return cls.__name__

        # Exercise both cold miss and hot L1 hit paths
        for _ in range(10):
            self.assertEqual(Cls.md, ("meta_data", "Cls"))
            self.assertEqual(Cls.mnd, "shadows_meta_nondata")
            self.assertEqual(Cls.mplain, 42)
            self.assertEqual(Cls.cval, 99)
            self.assertEqual(Cls.cd, ("custom", None, "Cls"))
            self.assertTrue(callable(Cls.meth))
            self.assertEqual(Cls.sm(), 2)
            self.assertEqual(Cls.cm(), "Cls")
            self.assertFalse(hasattr(Cls, "no_such_cls_attr"))
            with self.assertRaises(AttributeError):
                _ = Cls.no_such_cls_attr

        class Cls2(metaclass=Meta):
            pass

        for _ in range(10):
            self.assertEqual(Cls2.mnd, ("meta_nondata", "Cls2"))
            self.assertEqual(Cls2.mplain, 42)

        with self.assertRaises(TypeError):
            getattr(Cls, 123)

    def test_setattr_descriptors_slots_and_finalizer_class_change(self):
        log = []

        class DataDescr:
            def __get__(self, obj, owner=None):
                return obj._v
            def __set__(self, obj, val):
                log.append(("set", val))
                obj._v = val
            def __delete__(self, obj):
                log.append(("del",))
                del obj._v

        class ReadOnly:
            __slots__ = ("a",)

        class WithDescr:
            val = DataDescr()

        w = WithDescr()
        for i in range(10):
            w.val = i
            self.assertEqual(w.val, i)
        del w.val
        self.assertEqual(log[-1], ("del",))

        ro = ReadOnly()
        ro.a = 5
        self.assertEqual(ro.a, 5)
        with self.assertRaises(AttributeError):
            ro.b = 10
        with self.assertRaises(AttributeError):
            del ro.b

        # Finalizer reassigning __class__ during inline-slot overwrite
        class OldCls:
            pass
        class NewCls:
            pass
        class Trigger:
            def __init__(self, target):
                self.target = target
            def __del__(self):
                self.target.__class__ = NewCls

        holder = OldCls()
        holder.x = Trigger(holder)
        # Warm L1 for (OldCls, 'x') without retaining an extra reference to Trigger
        self.assertIs(type(holder.x), Trigger)
        holder.x = 123
        self.assertIs(type(holder), NewCls)
        self.assertEqual(holder.x, 123)

    def test_mutable_descriptor_class_mutation_soundness(self):
        # A class attribute whose type is mutable (not Py_TPFLAGS_IMMUTABLETYPE)
        # must NOT have its descriptor status cached stale if __get__/__set__
        # is dynamically added to the descriptor's class without touching Owner.
        class DynDescr:
            pass

        d_inst = DynDescr()

        class OwnerSlots:
            __slots__ = ("val",)
            attr = d_inst

        class OwnerDict:
            attr = d_inst

        os_obj = OwnerSlots()
        od_obj = OwnerDict()

        # Populate L1 while DynDescr is NOT a descriptor
        for _ in range(10):
            self.assertIs(os_obj.attr, d_inst)
            self.assertIs(od_obj.attr, d_inst)
            self.assertIs(OwnerSlots.attr, d_inst)

        # Dynamically make DynDescr a non-data descriptor without mutating Owner*
        DynDescr.__get__ = lambda self, obj, owner=None: ("got", obj is None)
        for _ in range(10):
            self.assertEqual(os_obj.attr, ("got", False))
            self.assertEqual(od_obj.attr, ("got", False))
            self.assertEqual(OwnerSlots.attr, ("got", True))

        # Shadow on OwnerDict instance while non-data descriptor
        od_obj.attr = "shadow"
        self.assertEqual(od_obj.attr, "shadow")

        # Dynamically promote DynDescr to a DATA descriptor without mutating Owner*
        set_calls = []
        DynDescr.__set__ = lambda self, obj, val: set_calls.append(val)
        self.assertEqual(od_obj.attr, ("got", False))
        od_obj.attr = "via_set"
        self.assertEqual(set_calls, ["via_set"])

    def test_trace_jit_non16_basicsize_folding(self):
        # Verify Trace JIT tp_basicsize folding works on:
        # 1) standard 16-byte objects,
        # 2) non-16-byte subclasses (list subclass, __slots__ + __dict__),
        # 3) homogeneous non-16-byte polymorphic sites,
        # 4) heterogeneous mixed-basicsize polymorphic sites.
        class PlainA:
            def __init__(self, v):
                self.v = v
            def get(self):
                return self.v

        class MyListA(list):
            def __init__(self, v):
                super().__init__([v])
                self.v = v
            def get(self):
                return self.v + len(self)

        class MyListB(list):
            def __init__(self, v):
                super().__init__([v, v])
                self.v = v
            def get(self):
                return self.v + len(self)

        class SlottedDict:
            __slots__ = ("s1", "s2", "s3", "__dict__")
            def __init__(self, v):
                self.s1 = v
                self.s2 = v + 1
                self.s3 = v + 2
                self.v = v * 3
            def get(self):
                return self.v + self.s1

        # 1. Monomorphic non-16 basicsize (MyListA and SlottedDict)
        def sum_mono(items):
            acc = 0
            for obj in items:
                acc += obj.v
                obj.v = obj.v + 1
            return acc

        lists = [MyListA(i) for i in range(400)]
        self.assertEqual(sum_mono(lists), sum(range(400)))
        self.assertEqual(lists[10].v, 11)
        self.assertEqual(lists[10][0], 10)

        slotted = [SlottedDict(i) for i in range(400)]
        self.assertEqual(sum_mono(slotted), sum(i * 3 for i in range(400)))
        self.assertEqual(slotted[10].v, 31)
        self.assertEqual(slotted[10].s1, 10)
        self.assertEqual(slotted[10].s3, 12)

        # 2. Homogeneous non-16 polymorphic site (MyListA + MyListB)
        def sum_poly_same_bsize(items):
            acc = 0
            for obj in items:
                acc += obj.v + obj.get()
            return acc

        same_bs = [MyListA(i) if i % 2 == 0 else MyListB(i) for i in range(400)]
        expected_same = sum(i + (i + (1 if i % 2 == 0 else 2)) for i in range(400))
        self.assertEqual(sum_poly_same_bsize(same_bs), expected_same)

        # 3. Heterogeneous mixed basicsize polymorphic site (16B vs list vs slotted)
        def sum_poly_mixed_bsize(items):
            acc = 0
            for obj in items:
                acc += obj.v + obj.get()
            return acc

        mixed = []
        expected_mixed = 0
        for i in range(450):
            r = i % 3
            if r == 0:
                mixed.append(PlainA(i))
                expected_mixed += i + i
            elif r == 1:
                mixed.append(MyListA(i))
                expected_mixed += i + (i + 1)
            else:
                mixed.append(SlottedDict(i))
                expected_mixed += (i * 3) + (i * 3 + i)
        self.assertEqual(sum_poly_mixed_bsize(mixed), expected_mixed)


if __name__ == "__main__":
    unittest.main()
