"""Regression tests for Round-62 JIT, IR, and GC fixes (Track 118A).

Covers:
1. Method JIT _PyMethodLower_TryInlineDictSubscriptTry borrowed-into-owned
   refcount underflow / UAF (MJ_DICT_OP_GET_OWNED vs MJ_DICT_OP_GET_BORROWED)
   and dict.get() hit ownership across string, int, and object keys.
2. Wide co_names (> 4095 and > 65535) for LOAD_GLOBAL (NamespaceRead.Global),
   STORE_GLOBAL/DELETE_GLOBAL, LOAD_NAME/STORE_NAME/DELETE_NAME, IMPORT_FROM,
   and pyc/marshal round-trips (preventing both spurious RuntimeError and
   16-bit index truncation).
3. Method JIT PEA obj.DictFirstProbe hot-miss arm tpl-slot invalidation.
4. Exact-list GC tracking and cycle collection.
"""

import gc
import marshal
import sys
import types
import unittest
import weakref


class DictSubscriptTryOwnershipTest(unittest.TestCase):
    def test_try_dict_subscript_refcount_and_gc(self):
        def g(c, k):
            try:
                return c[k]
            except KeyError:
                return None

        class S1(dict):
            def __getitem__(self, k):
                raise KeyError(k)

        class S2(dict):
            def __getitem__(self, k):
                raise KeyError(k)

        class S3(dict):
            def __getitem__(self, k):
                raise KeyError(k)

        class V:
            pass

        v = V()
        d = {"alpha": v}

        # Force GetItem.Dict -> deopt -> blocked GetItem.Generic
        for _ in range(4):
            for _ in range(20):
                self.assertIs(g(d, "alpha"), v)
            for _ in range(20):
                self.assertIsNone(g(S1(), "alpha"))
            for _ in range(20):
                self.assertIsNone(g(S2(), "alpha"))
            for _ in range(20):
                self.assertIsNone(g(S3(), "alpha"))

        # Warm up to MJ_TIER_OPT with exact dict feedback so
        # _PyMethodLower_TryInlineDictSubscriptTry fires.
        for _ in range(10000):
            self.assertIsNone(g(d, "missing"))

        r = None
        before = sys.getrefcount(v)
        for _ in range(50):
            r = g(d, "alpha")
            self.assertIs(r, v)
            r = None
        after = sys.getrefcount(v)
        self.assertEqual(after, before)
        gc.collect()
        self.assertIs(d["alpha"], v)

    def test_try_dict_subscript_key_kinds_and_collisions(self):
        def lookup(c, k):
            try:
                return c[k]
            except KeyError:
                return None

        class S1(dict):
            def __getitem__(self, k):
                raise KeyError(k)

        class S2(dict):
            def __getitem__(self, k):
                raise KeyError(k)

        class S3(dict):
            def __getitem__(self, k):
                raise KeyError(k)

        class Box:
            def __init__(self, tag):
                self.tag = tag

        class ObjKey:
            pass

        # u8 str dict, non-interned 4..7 and 8..16 ASCII keys, u16 dict,
        # int51 dict, and object-key dict.
        v_short = Box("short")
        v_med = Box("medium")
        v_int = Box("int")
        v_obj = Box("obj")
        v_wide = Box("wide")

        k_short_stored = "abcd" + "ef"
        k_short_probe = "".join(["ab", "cd", "ef"])
        self.assertIsNot(k_short_stored, k_short_probe)

        k_med_stored = "abcdefgh" + "ijkl"
        k_med_probe = "".join(["abcd", "efgh", "ijkl"])
        self.assertIsNot(k_med_stored, k_med_probe)

        d_str = {k_short_stored: v_short, k_med_stored: v_med}
        d_int = {42: v_int, -7: v_short, 10**12: v_med}
        ok = ObjKey()
        d_obj = {ok: v_obj}
        d_wide = {f"k{i}": i for i in range(300)}
        d_wide["target"] = v_wide

        for _ in range(4):
            for _ in range(20):
                lookup(d_str, k_short_stored)
                lookup(d_int, 42)
                lookup(d_obj, ok)
            for sub in (S1(), S2(), S3()):
                for _ in range(20):
                    lookup(sub, "x")

        for _ in range(4000):
            lookup(d_str, "absent")
            lookup(d_int, 999999)
            lookup(d_wide, "absent")

        for d, k, expected in (
            (d_str, k_short_stored, v_short),
            (d_str, k_short_probe, v_short),
            (d_str, k_med_probe, v_med),
            (d_int, 42, v_int),
            (d_int, 10**12, v_med),
            (d_obj, ok, v_obj),
            (d_wide, "target", v_wide),
        ):
            before = sys.getrefcount(expected)
            for _ in range(40):
                res = lookup(d, k)
                self.assertIs(res, expected)
                res = None
            self.assertEqual(sys.getrefcount(expected), before)

        gc.collect()

    def test_dict_get_hit_and_default_refcounts(self):
        def get1(d, k):
            return d.get(k)

        def get2(d, k, default):
            return d.get(k, default)

        class V:
            pass

        v = V()
        dv = V()
        d_str = {"alpha": v, "beta": dv}
        d_int = {1: v, 2: dv}
        d_wide = {f"k{i}": i for i in range(300)}
        d_wide["hit"] = v

        for _ in range(3000):
            self.assertIs(get1(d_str, "alpha"), v)
            self.assertIsNone(get1(d_str, "miss"))
            self.assertIs(get2(d_str, "alpha", dv), v)
            self.assertIs(get2(d_str, "miss", dv), dv)
            self.assertIs(get1(d_int, 1), v)
            self.assertIs(get2(d_int, 99, dv), dv)
            self.assertIs(get1(d_wide, "hit"), v)

        before_v = sys.getrefcount(v)
        before_dv = sys.getrefcount(dv)
        for _ in range(100):
            r = get1(d_str, "alpha")
            self.assertIs(r, v)
            r = get2(d_str, "alpha", dv)
            self.assertIs(r, v)
            r = get2(d_str, "miss", dv)
            self.assertIs(r, dv)
            r = get1(d_int, 1)
            self.assertIs(r, v)
            r = get1(d_wide, "hit")
            self.assertIs(r, v)
            r = None
        self.assertEqual(sys.getrefcount(v), before_v)
        self.assertEqual(sys.getrefcount(dv), before_dv)
        gc.collect()


class WideCoNamesTest(unittest.TestCase):
    def test_load_global_above_65535_inside_loop_and_marshal(self):
        pad = "".join(f"        o.a{i}\n" for i in range(66000))
        src = (
            "def f(o):\n"
            "    if o is None:\n" + pad +
            "    total = 0\n"
            "    for i in range(3):\n"
            "        total += o.zz + i\n"
            "    return total\n"
        )
        ns = {}
        exec(src, ns)

        class C:
            zz = 40

        f = ns["f"]
        self.assertGreater(f.__code__.co_names.index("range"), 65535)
        for _ in range(5):
            self.assertEqual(f(C()), 123)

        # Round-trip through marshal to exercise pyc IR validation of
        # NamespaceRead.Global.
        code2 = marshal.loads(marshal.dumps(f.__code__))
        f2 = types.FunctionType(code2, ns)
        self.assertEqual(f2(C()), 123)

    def test_wide_global_read_write_delete_no_16bit_truncation(self):
        pad = "".join(f"        o.a{i}\n" for i in range(66000))
        src = (
            "def rw(o, val):\n"
            "    if o is None:\n" + pad +
            "    global wide_global_var\n"
            "    wide_global_var = val\n"
            "    seen = wide_global_var\n"
            "    del wide_global_var\n"
            "    return seen\n"
            "def missing_global(o):\n"
            "    if o is None:\n" + pad +
            "    return undefined_wide_global\n"
        )
        ns = {}
        exec(src, ns)
        rw = ns["rw"]
        missing_global = ns["missing_global"]
        self.assertGreater(rw.__code__.co_names.index("wide_global_var"), 65535)
        self.assertGreater(
            missing_global.__code__.co_names.index("undefined_wide_global"), 65535
        )

        obj = object()
        self.assertEqual(rw(obj, 98765), 98765)
        self.assertNotIn("wide_global_var", ns)
        # 66000 & 0xFFFF == 464; ensure no 16-bit wraparound polluted a464.
        self.assertNotIn("a464", ns)

        with self.assertRaises(NameError):
            missing_global(obj)

    def test_wide_name_and_import_from_above_65535(self):
        pad = "".join(f"    o.a{i}\n" for i in range(66000))
        src = (
            "import sys\n"
            "o = object()\n"
            "if o is None:\n" + pad +
            "wide_mod_name = 31415\n"
            "loaded_mod_name = wide_mod_name\n"
            "del wide_mod_name\n"
            "from sys import maxsize\n"
            "loaded_maxsize = maxsize\n"
        )
        ns = {}
        exec(src, ns)
        self.assertEqual(ns["loaded_mod_name"], 31415)
        self.assertNotIn("wide_mod_name", ns)
        self.assertNotIn("a464", ns)
        self.assertEqual(ns["loaded_maxsize"], sys.maxsize)


class PeaDictFirstProbeHotMissTest(unittest.TestCase):
    def test_pea_tuple_across_hot_miss_dict_lookup(self):
        def f(d, keys):
            acc = 0
            for k in keys:
                pair = (k, 7)
                try:
                    v = d[pair[0]]
                except KeyError:
                    v = pair[1]
                acc += v + pair[1]
            return acc

        d = {"a": 10, "b": 20, "c": 30}
        # Alternate hits and misses equally so both arms of DictFirstProbe
        # stay hot inside the PEA region for `pair`.
        keys = ["a", "miss1", "b", "miss2", "c", "miss3"] * 10
        expected = sum((d.get(k, 7) + 7) for k in keys)
        for _ in range(500):
            self.assertEqual(f(d, keys), expected)


class ExactListGCTrackingTest(unittest.TestCase):
    def test_exact_list_untrack_retrack_and_cycles(self):
        gc.collect()
        prim = [1, 2, 3, "abc", 4.5, None]
        gc.collect()

        # Re-tracking when a GC container is stored into a previously
        # primitive-only list must still collect cycles.
        def make_cycle():
            a = [1, 2, 3]
            gc.collect()
            b = [a]
            a.append(b)
            return weakref.ref(a), weakref.ref(b)

        # Lists are not weakrefable directly; anchor through a small cycle node.
        class Node:
            pass

        def make_list_node_cycle():
            n = Node()
            lst = [1, 2, 3]
            gc.collect()
            n.lst = lst
            lst.append(n)
            return weakref.ref(n)

        ref = make_list_node_cycle()
        gc.collect()
        self.assertIsNone(ref())
        self.assertEqual(prim[0], 1)


if __name__ == "__main__":
    unittest.main()
