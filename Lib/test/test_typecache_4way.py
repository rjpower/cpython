"""Tests for 3-way 64B single-line SoA L1 type cache (64 KiB), Class-Attr/SetAttr
PICs, and P0-2 Call.PolyExact compile-time callee liveness validation."""

import gc
import sys
import unittest
import warnings
from test import support
from test.support import import_helper

_testcapi = import_helper.import_module("_testcapi")
_testlimitedcapi = import_helper.import_module("_testlimitedcapi")

type_get_version = _testcapi.type_get_version
type_assign_version = _testcapi.type_assign_version
type_modified = _testlimitedcapi.type_modified

L1_HASH_MUL = 11400714819323198485
L1_SET_LOG2 = 10
L1_MASK64 = (1 << 64) - 1


def l1_set_index(version: int, name: str) -> int:
    """Mirror _PyTypeCache_L1SetIndex() in Include/internal/pycore_typecache.h."""
    x = ((id(name) >> 4) ^ (version << 20) ^ version) & L1_MASK64
    return ((x * L1_HASH_MUL) & L1_MASK64) >> (64 - L1_SET_LOG2)


def make_colliding_classes(name: str, count: int, kind_fn=None):
    """Create `count` distinct classes whose (tp_version_tag, name) map to the
    exact same 4-way L1 set."""
    buckets = {}
    pool = []
    idx = 0
    while True:
        if kind_fn is not None:
            cls = kind_fn(idx)
        else:
            cls = type(f"L1Collide_{idx}", (), {name: f"val_{idx}"})
        idx += 1
        type_assign_version(cls)
        ver = type_get_version(cls)
        if ver == 0:
            raise unittest.SkipTest("type version tags exhausted")
        # Populate L2 + L1 via attribute lookup
        _ = getattr(cls, name, None)
        sidx = l1_set_index(ver, name)
        bucket = buckets.setdefault(sidx, [])
        bucket.append(cls)
        pool.append(cls)
        if len(bucket) >= count:
            return bucket


def clear_type_cache():
    with warnings.catch_warnings():
        warnings.simplefilter("ignore", DeprecationWarning)
        sys._clear_type_cache()


@support.cpython_only
class TestTypeCache4Way(unittest.TestCase):
    def test_l1_4way_same_set_associativity_and_eviction(self):
        # Force 6 distinct classes into the EXACT same L1 set so Ways 0..3
        # are all exercised, MRU promotion moves Ways 1/2/3 -> Way 0, and
        # classes 4..5 trigger LRU eviction & clean L2 refill.
        name = sys.intern("l1_4way_attr")

        def mk(i):
            m = i % 4
            if m == 0:
                return type(f"CInline_{i}", (), {name: f"cls_inline_{i}"})
            if m == 1:
                return type(f"CNoDict_{i}", (), {"__slots__": (), name: f"cls_nd_{i}"})
            if m == 2:
                return type(f"CSlot_{i}", (), {"__slots__": (name,)})
            return type(f"CNIK_{i}", (), {name: f"cls_nik_{i}"})

        classes = make_colliding_classes(name, 6, mk)
        s0 = l1_set_index(type_get_version(classes[0]), name)
        for cls in classes:
            self.assertEqual(l1_set_index(type_get_version(cls), name), s0)

        objs = []
        expected = []
        for i, cls in enumerate(classes):
            o = cls()
            if cls.__name__.startswith("CInline_"):
                o.l1_4way_attr = f"inst_{i}"
                expected.append(f"inst_{i}")
            elif cls.__name__.startswith("CNoDict_"):
                expected.append(getattr(cls, name))
            elif cls.__name__.startswith("CSlot_"):
                o.l1_4way_attr = f"slot_{i}"
                expected.append(f"slot_{i}")
            else:
                o.other_field = i
                expected.append(getattr(cls, name))
            objs.append(o)

        def read_all(items):
            out = []
            for o in items:
                out.append(o.l1_4way_attr)
            return out

        def read_builtin_getattr(items):
            out = []
            for o in items:
                out.append(getattr(o, "l1_4way_attr"))
            return out

        # Exercise 4-way resident working set (Ways 0..3) and 6-way overflow
        for _ in range(250):
            self.assertEqual(read_all(objs[:4]), expected[:4])
            self.assertEqual(read_all(objs), expected)
            self.assertEqual(read_builtin_getattr(objs[:4]), expected[:4])
            self.assertEqual(read_builtin_getattr(objs), expected)

        # Reverse order hits Ways 3, 2, 1, 0 in sequence
        rev_objs = list(reversed(objs[:4]))
        rev_exp = list(reversed(expected[:4]))
        for _ in range(100):
            self.assertEqual(read_all(rev_objs), rev_exp)

    def test_l1_4way_methods_same_set(self):
        name = sys.intern("l1_4way_meth")

        def mk(i):
            def fn(self, x, k=i):
                return x + k
            ns = {"__slots__": ()} if (i % 2 == 0) else {}
            ns[name] = fn
            return type(f"CMeth_{i}", (), ns)

        classes = make_colliding_classes(name, 5, mk)
        objs = [c() for c in classes]
        for o in objs:
            if hasattr(o, "__dict__"):
                o.pad = 1

        def call_all(items, x):
            acc = 0
            for o in items:
                acc += o.l1_4way_meth(x)
            return acc

        expected = sum(o.l1_4way_meth(10) for o in objs)
        for _ in range(250):
            self.assertEqual(call_all(objs, 10), expected)

    def test_l1_4way_invalidation_on_mutation_and_mro_change(self):
        name = sys.intern("l1_4way_mut")

        class BaseA:
            l1_4way_mut = "base_a"

        class BaseB:
            l1_4way_mut = "base_b"

        def mk(i):
            return type(f"CMut_{i}", (BaseA,), {})

        classes = make_colliding_classes(name, 4, mk)
        objs = [c() for c in classes]

        def read_loop(items):
            return [o.l1_4way_mut for o in items]

        for _ in range(250):
            self.assertEqual(read_loop(objs), ["base_a"] * 4)

        # Mutate each way one by one: Way 0, Way 1, Way 2, Way 3
        for idx in range(4):
            setattr(classes[idx], name, f"override_{idx}")
            want = [f"override_{j}" if j <= idx else "base_a" for j in range(4)]
            self.assertEqual(read_loop(objs), want)

        # Delete override on classes[2], then change MRO (__bases__) to BaseB
        delattr(classes[2], name)
        self.assertEqual(read_loop([objs[2]]), ["base_a"])
        classes[2].__bases__ = (BaseB,)
        self.assertEqual(read_loop([objs[2]]), ["base_b"])

        # Mutating BaseB propagates to classes[2]
        BaseB.l1_4way_mut = "base_b_v2"
        self.assertEqual(read_loop([objs[2]]), ["base_b_v2"])

        # Replacing non-descriptor with a data descriptor (property) invalidates L1
        classes[1].l1_4way_mut = property(lambda self: "from_prop")
        self.assertEqual(read_loop([objs[1]]), ["from_prop"])

        # Explicit PyType_Modified + sys._clear_type_cache() must stay coherent
        type_modified(classes[0])
        clear_type_cache()
        self.assertEqual(
            read_loop(objs),
            ["override_0", "from_prop", "base_b_v2", "override_3"],
        )

    def test_l1_4way_subinterpreter_safety(self):
        interpreters = import_helper.import_module("_interpreters")
        interp_id = interpreters.create()
        try:
            code = """
import sys

class A:
    tag = "a1"
class B:
    __slots__ = ()
    tag = "b1"
class C:
    __slots__ = ("tag",)
    def __init__(self, v):
        self.tag = v
class D:
    tag = "d1"

def probe(items):
    return [x.tag for x in items]

objs = [A(), B(), C("c1"), D()]
for _ in range(200):
    assert probe(objs) == ["a1", "b1", "c1", "d1"]

A.tag = "a2"
B.tag = "b2"
assert probe(objs) == ["a2", "b2", "c1", "d1"]

# Exercise static builtin types in subinterpreter L1 cache too
xs = [[], {}, "hi", (1,)]
for _ in range(200):
    assert [type(x).__name__ for x in xs] == ["list", "dict", "str", "tuple"]
"""
            exc = interpreters.run_string(interp_id, code)
            self.assertIsNone(exc)
        finally:
            interpreters.destroy(interp_id)

        # Main interpreter L1 cache remains healthy after subinterpreter teardown
        class MainCls:
            tag = "main"
        for _ in range(200):
            self.assertEqual(MainCls().tag, "main")
            self.assertEqual([].__class__.__name__, "list")

    def test_class_attr_poly_pic_and_invalidation(self):
        class C1:
            token = "t1"
            def m(self):
                return 1

        class C2:
            token = "t2"
            __slots__ = ("s",)
            def m(self):
                return 2

        class C3:
            token = "t3"
            def m(self):
                return 3

        class C4:
            token = "t4"
            def m(self):
                return 4

        def read_tokens(clss):
            return [c.token for c in clss]

        def read_methods(clss):
            return [c.m for c in clss]

        clss = [C1, C2, C3, C4]
        for _ in range(300):
            self.assertEqual(read_tokens(clss), ["t1", "t2", "t3", "t4"])
            self.assertEqual(read_methods(clss), [C1.m, C2.m, C3.m, C4.m])

        # Class mutation invalidates Class-Attr PIC
        C3.token = "t3_mut"
        self.assertEqual(read_tokens(clss), ["t1", "t2", "t3_mut", "t4"])

        # Custom metaclass with data descriptor must NOT be bypassed
        class MetaDescr:
            def __get__(self, obj, objtype=None):
                return f"meta:{obj.__name__}"
            def __set__(self, obj, val):
                pass

        class Meta(type):
            token = MetaDescr()

        class C5(metaclass=Meta):
            token = "shadowed_by_meta"

        self.assertEqual(read_tokens([C1, C5, C3]), ["t1", "meta:C5", "t3_mut"])

        # Built-in PyMemberDescr_Type / PyGetSetDescr_Type accessed on classes
        self.assertIs(read_tokens([C2])[0], "t2")
        def read_slot_descr(clss_in):
            return [c.s for c in clss_in]
        class C2Sub(C2):
            __slots__ = ()
        for _ in range(300):
            self.assertEqual(read_slot_descr([C2, C2Sub]), [C2.s, C2.s])

    def test_setattr_poly_pic_const_and_slots(self):
        class S1:
            def __init__(self):
                self.flag = False

        class S2:
            def __init__(self):
                self.pad = 0
                self.flag = False

        class S3:
            __slots__ = ("flag",)
            def __init__(self):
                self.flag = False

        class S4:
            __slots__ = ("pad", "flag")
            def __init__(self):
                self.pad = 1
                self.flag = False

        def set_const(items):
            for o in items:
                o.flag = True

        def set_dyn(items, val):
            for o in items:
                o.flag = val

        objs = [S1(), S2(), S3(), S4()]
        for i in range(300):
            set_const(objs)
            self.assertEqual([o.flag for o in objs], [True, True, True, True])
            set_dyn(objs, i)
            self.assertEqual([o.flag for o in objs], [i, i, i, i])

        # Materializing __dict__ on S1 must fall back cleanly
        s1_dict = S1()
        s1_dict.__dict__["extra"] = 99
        set_const([s1_dict])
        self.assertIs(s1_dict.flag, True)
        self.assertEqual(s1_dict.__dict__["flag"], True)

    def test_call_poly_exact_gc_callee_uaf(self):
        """Regression test for P0-2: dynamically created & GC'd functions at a
        polymorphic call site must not cause a compile-time UAF in
        collect_poly_exact_ways() when the caller is subsequently compiled."""
        def make_ephemeral_fn(k):
            ns = {}
            src = f"def ephem_{k}(x):\n    return x + {k}\n"
            exec(compile(src, f"<ephem_{k}>", "exec"), ns)
            return ns[f"ephem_{k}"]

        def live_a(x):
            return x + 100

        def live_b(x):
            return x + 200

        for round_i in range(6):
            # Create a fresh caller each round so it compiles AFTER ephemeral
            # callees have been observed in Call.PolyExact and then GC'd.
            caller_ns = {}
            exec(
                "def poly_caller(fn, x):\n"
                "    return fn(x)\n",
                caller_ns,
            )
            poly_caller = caller_ns["poly_caller"]

            # Warm the call site with 3 ephemeral functions + 1 live function
            # so fb->poly records their func_version and ce->exec pointers
            # without yet triggering Tier-2 compilation of poly_caller.
            ephems = [make_ephemeral_fn(round_i * 10 + j) for j in range(3)]
            for step in range(8):
                fn = ephems[step % 3]
                self.assertEqual(poly_caller(fn, 5), 5 + round_i * 10 + (step % 3))
            self.assertEqual(poly_caller(live_a, 5), 105)

            # Drop all references to the ephemeral functions and their code
            # objects, force full GC, and churn memory so freed _PyCodeExec
            # blocks are reclaimed/reused.
            del ephems
            for _ in range(3):
                gc.collect()
            churn = [make_ephemeral_fn(1000 + round_i * 50 + j) for j in range(20)]
            del churn
            gc.collect()

            # Now drive poly_caller hot so Tier-2 JIT compiles it and
            # collect_poly_exact_ways() validates the stale poly slots!
            for _ in range(300):
                self.assertEqual(poly_caller(live_a, 7), 107)
                self.assertEqual(poly_caller(live_b, 7), 207)

    def test_l1_compact_meta_basicsize_and_descr_kinds(self):
        """Exercise compact 8-bit L1 meta encodings across basicsize==16,
        basicsize>16 (__slots__+__dict__, Exception subclass), NO_DICT,
        NOT_IN_KEYS, DESCR_DATA, DESCR_FUNC, and DESCR_METHOD on colliding
        3-way sets for getattr, hasattr, setattr, and method calls."""
        name = sys.intern("meta_probe_field")

        def mk(i):
            k = i % 6
            if k == 0:
                # basicsize == 16 inline slot (meta < 0x20)
                return type(f"MB16_{i}", (), {name: f"cls16_{i}"})
            if k == 1:
                # basicsize > 16 inline slot via __slots__ + __dict__ (meta 0x20..0x3F)
                return type(f"MBGenSlot_{i}", (), {"__slots__": ("extra", "__dict__"), name: f"clsgen_{i}"})
            if k == 2:
                # basicsize > 16 inline slot via C base subclass (Exception)
                return type(f"MBExc_{i}", (Exception,), {name: f"clsexc_{i}"})
            if k == 3:
                # NO_DICT | DESCR_NONE (meta == 0x8B)
                return type(f"MBNoDict_{i}", (), {"__slots__": (), name: f"clsnd_{i}"})
            if k == 4:
                # DESCR_DATA via __slots__ (meta == 0x8C)
                return type(f"MBData_{i}", (), {"__slots__": (name,)})
            # NOT_IN_KEYS | DESCR_FUNC (meta == 0x82)
            def meth(self, v, k=i):
                return v + k
            return type(f"MBFunc_{i}", (), {name: meth})

        classes = make_colliding_classes(name, 6, mk)
        objs = []
        for i, cls in enumerate(classes):
            o = cls()
            cname = cls.__name__
            if cname.startswith(("MB16_", "MBGenSlot_", "MBExc_", "MBData_")):
                setattr(o, name, f"v_{i}")
            elif cname.startswith("MBFunc_"):
                o.other = 1
            objs.append(o)

        def read_attr(items):
            out = []
            for o in items:
                val = o.meta_probe_field
                out.append(val(10) if callable(val) else val)
            return out

        def check_hasattr(items):
            return [hasattr(o, "meta_probe_field") for o in items]

        def check_getattr(items):
            out = []
            for o in items:
                val = getattr(o, "meta_probe_field")
                out.append(val(10) if callable(val) else val)
            return out

        def write_inline(items, tag):
            for o in items:
                o.meta_probe_field = tag

        writable = [o for o in objs if type(o).__name__.startswith(("MB16_", "MBGenSlot_", "MBExc_"))]
        expected = read_attr(objs)
        for _ in range(300):
            self.assertEqual(read_attr(objs), expected)
            self.assertEqual(check_getattr(objs), expected)
            self.assertEqual(check_hasattr(objs), [True] * len(objs))

        for round_i in range(300):
            write_inline(writable, f"w_{round_i}")
            self.assertEqual([o.meta_probe_field for o in writable], [f"w_{round_i}"] * len(writable))


if __name__ == "__main__":
    unittest.main()
