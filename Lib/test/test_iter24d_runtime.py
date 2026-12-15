import gc
import sys
import unittest


class TestDictFromKeysIterClone(unittest.TestCase):
    def test_dict_keyiterator_basic_and_exhaustion(self):
        d = {"a": 1, "b": 2, "c": 3}
        it = iter(d)
        r = dict.fromkeys(it, 0.0)
        self.assertEqual(r, {"a": 0.0, "b": 0.0, "c": 0.0})
        self.assertEqual(list(r.keys()), ["a", "b", "c"])
        self.assertEqual(list(it), [])
        self.assertEqual(it.__length_hint__(), 0)
        self.assertEqual(dict.fromkeys(it, 1.0), {})

    def test_dict_keyiterator_custom_iterable_like_digraph(self):
        class GraphLike:
            def __init__(self, nodes):
                self._node = {k: {} for k in nodes}

            def __iter__(self):
                return iter(self._node)

        nodes = [f"n{i}" for i in range(1500)]
        g = GraphLike(nodes)
        r = dict.fromkeys(g, 0.0)
        self.assertEqual(len(r), 1500)
        self.assertEqual(list(r.keys()), nodes)
        self.assertTrue(all(v == 0.0 and type(v) is float for v in r.values()))

        # Ensure dict_keys view also works cleanly
        r2 = dict.fromkeys(g._node.keys(), 42)
        self.assertEqual(len(r2), 1500)
        self.assertEqual(list(r2.keys()), nodes)
        self.assertTrue(all(v == 42 for v in r2.values()))

    def test_dict_keyiterator_general_keys_and_gc_tracking(self):
        # General keys (ints, tuples) with untracked value -> untracked dict
        d_int = {i: i * 10 for i in range(200)}
        it = iter(d_int)
        r = dict.fromkeys(it, 0.0)
        self.assertEqual(r, {i: 0.0 for i in range(200)})
        self.assertEqual(list(it), [])

        # Untracked keys with GC-tracked value (list) MUST track the resulting dict
        box = []
        d_str = {f"k{i}": i for i in range(100)}
        r_tracked = dict.fromkeys(iter(d_str), box)
        self.assertTrue(gc.is_tracked(r_tracked))
        # Cycle detection must collect a cycle formed through the cloned dict
        box.append(r_tracked)
        del box, r_tracked
        gc.collect()

        # General keys with GC-tracked key MUST track the resulting dict
        class TrackedKey:
            def __init__(self, x):
                self.x = x

        keys = [TrackedKey(i) for i in range(20)]
        d_obj = {k: i for i, k in enumerate(keys)}
        r_obj = dict.fromkeys(iter(d_obj), 0.0)
        self.assertEqual(len(r_obj), 20)
        self.assertTrue(gc.is_tracked(r_obj))

    def test_dict_keyiterator_partial_consumption(self):
        d = {"a": 1, "b": 2, "c": 3}
        it = iter(d)
        first = next(it)
        self.assertEqual(first, "a")
        r = dict.fromkeys(it, 0.0)
        self.assertEqual(r, {"b": 0.0, "c": 0.0})
        self.assertEqual(list(it), [])

    def test_dict_keyiterator_mutated_raises_runtime_error(self):
        d = {"a": 1, "b": 2}
        it = iter(d)
        d["c"] = 3
        with self.assertRaises(RuntimeError):
            dict.fromkeys(it, 0.0)

        d2 = {"a": 1, "b": 2}
        it2 = iter(d2)
        del d2["a"]
        with self.assertRaises(RuntimeError):
            dict.fromkeys(it2, 0.0)

    def test_dict_keyiterator_deleted_entries_and_sparse(self):
        # Moderate deletions (dense enough to clone)
        d = {f"k{i}": i for i in range(100)}
        for i in range(0, 20):
            del d[f"k{i}"]
        it = iter(d)
        r = dict.fromkeys(it, 7)
        self.assertEqual(r, {f"k{i}": 7 for i in range(20, 100)})
        self.assertEqual(list(it), [])

        # Heavy deletions (sparse -> falls back safely)
        d_sparse = {f"k{i}": i for i in range(200)}
        for i in range(180):
            del d_sparse[f"k{i}"]
        it_s = iter(d_sparse)
        r_s = dict.fromkeys(it_s, 9)
        self.assertEqual(r_s, {f"k{i}": 9 for i in range(180, 200)})
        self.assertEqual(list(it_s), [])

    def test_dict_keyiterator_split_table_and_empty_and_frozendict(self):
        class Obj:
            def __init__(self):
                self.x = 1
                self.y = 2
                self.z = 3

        o = Obj()
        it = iter(o.__dict__)
        r = dict.fromkeys(it, 0.0)
        self.assertEqual(r, {"x": 0.0, "y": 0.0, "z": 0.0})
        self.assertEqual(list(it), [])

        # Empty dict
        it_e = iter({})
        self.assertEqual(dict.fromkeys(it_e, 1), {})
        self.assertEqual(list(it_e), [])

        # frozendict.fromkeys with dict_keyiterator
        d = {"p": 1, "q": 2, "r": 3}
        it_f = iter(d)
        fd = frozendict.fromkeys(it_f, 5.5)
        self.assertIs(type(fd), frozendict)
        self.assertEqual(dict(fd), {"p": 5.5, "q": 5.5, "r": 5.5})
        self.assertEqual(list(it_f), [])

        # dict subclass preserving __setitem__
        calls = []

        class SubDict(dict):
            def __setitem__(self, k, v):
                calls.append((k, v))
                super().__setitem__(k, v)

        sd = SubDict.fromkeys(iter({"a": 1, "b": 2}), 3)
        self.assertEqual(calls, [("a", 3), ("b", 3)])
        self.assertEqual(sd, {"a": 3, "b": 3})

    def test_dict_keyiterator_del_reentry_on_exhaustion(self):
        deleted = []

        class Watch:
            def __del__(self):
                deleted.append(True)

        it = iter({"a": Watch(), "b": Watch()})
        r = dict.fromkeys(it, 0.0)
        self.assertEqual(r, {"a": 0.0, "b": 0.0})
        self.assertEqual(len(deleted), 2)
        self.assertEqual(list(it), [])

    def test_dict_fromkeys_direct_dict(self):
        d = {f"k{i}": i for i in range(500)}
        r = dict.fromkeys(d, 0.0)
        self.assertEqual(len(r), 500)
        self.assertEqual(list(r.keys()), list(d.keys()))
        self.assertTrue(all(v == 0.0 for v in r.values()))
        self.assertEqual(dict.fromkeys({}, 1), {})

    def test_dict_fromkeys_refcount_stability(self):
        val = object()
        k0 = "".join(["r", "e", "f", "_", "0"])
        k1 = "".join(["r", "e", "f", "_", "1"])
        d = {k0: 1, k1: 2}
        rc_val = sys.getrefcount(val)
        rc_k0 = sys.getrefcount(k0)
        rc_d = sys.getrefcount(d)
        for _ in range(100):
            it = iter(d)
            r = dict.fromkeys(it, val)
            self.assertEqual(sys.getrefcount(val), rc_val + 2)
            self.assertEqual(sys.getrefcount(k0), rc_k0 + 1)
            del r, it
        self.assertEqual(sys.getrefcount(val), rc_val)
        self.assertEqual(sys.getrefcount(k0), rc_k0)
        self.assertEqual(sys.getrefcount(d), rc_d)


class TestDictSetitemAnd3TupleKeys(unittest.TestCase):
    def test_unicode_insert_update_collisions_and_tracking(self):
        # Empty dict first insert + growth + updates + collisions
        d = {}
        for i in range(400):
            d[f"key_{i}"] = i
        for i in range(400):
            d[f"key_{i}"] = i + 1
        self.assertEqual(len(d), 400)
        self.assertEqual(d["key_0"], 1)
        self.assertEqual(d["key_399"], 400)

        # Verify untracked -> tracked transition on GC object insert
        d2 = {}
        d2["a"] = 1
        d2["b"] = "hello"
        d2["c"] = [1, 2, 3]
        self.assertTrue(gc.is_tracked(d2))

    def test_2tuple_and_3tuple_fast_lookup(self):
        # (int, str, str) — ml_fe pattern
        d3 = {}
        for f in range(5):
            for seg in ("alpha", "beta", "gamma", "delta"):
                for ch in ("web", "app", "email", "sms"):
                    d3[(f, seg, ch)] = f * 100 + len(seg) + len(ch)
        for f in range(5):
            for seg in ("alpha", "beta", "gamma", "delta"):
                for ch in ("web", "app", "email", "sms"):
                    # Freshly allocated non-interned strings and fresh 3-tuple
                    s1 = "".join(list(seg))
                    s2 = "".join(list(ch))
                    self.assertEqual(d3[(f, s1, s2)], f * 100 + len(seg) + len(ch))
                    self.assertNotIn((f, s1 + "x", s2), d3)

        # (int, int, int)
        di3 = {(a, b, c): a + b + c for a in range(6) for b in range(6) for c in range(6)}
        for a in range(6):
            for b in range(6):
                for c in range(6):
                    self.assertEqual(di3[(a, b, c)], a + b + c)
        self.assertNotIn((99, 99, 99), di3)

        # Mixed 2-tuple and 3-tuple keys in same dict
        dm = {(1, 2): "two", (1, 2, 3): "three", ("a", "b"): "s2", ("a", "b", "c"): "s3"}
        self.assertEqual(dm[(1, 2)], "two")
        self.assertEqual(dm[(1, 2, 3)], "three")
        self.assertEqual(dm[("a", "b")], "s2")
        self.assertEqual(dm[("a", "b", "c")], "s3")

    def test_3tuple_edge_semantics(self):
        # 1 == True == 1.0 and -0.0 == 0.0
        d = {(1, "a", "b"): "int1", (0, "x", "y"): "zero"}
        self.assertEqual(d[(True, "a", "b")], "int1")
        self.assertEqual(d[(1.0, "a", "b")], "int1")
        self.assertEqual(d[(False, "x", "y")], "zero")
        self.assertEqual(d[(-0.0, "x", "y")], "zero")
        self.assertEqual(d[(0.0, "x", "y")], "zero")

        # NaN identity vs distinct NaN
        nan1 = float("nan")
        nan2 = float("nan")
        dn = {(1, nan1, "a"): "n1"}
        self.assertEqual(dn[(1, nan1, "a")], "n1")
        self.assertNotIn((1, nan2, "a"), dn)

        # str / bytes subclasses with custom __eq__
        eq_calls = []

        class CustomStr(str):
            def __eq__(self, other):
                eq_calls.append((str(self), str(other)))
                return super().__eq__(other)

            def __hash__(self):
                return super().__hash__()

        ds = {(1, CustomStr("a"), "b"): "sub"}
        self.assertEqual(ds[(1, "a", "b")], "sub")
        self.assertTrue(len(eq_calls) >= 1)

        class CustomBytes(bytes):
            def __eq__(self, other):
                eq_calls.append(("bytes", other))
                return super().__eq__(other)

            def __hash__(self):
                return super().__hash__()

        db = {(1, b"x", CustomBytes(b"y")): "bsub"}
        self.assertEqual(db[(1, b"x", b"y")], "bsub")

        # Re-entrant __eq__ mutating dict during 3-tuple lookup
        class Evil:
            def __init__(self, target):
                self.target = target

            def __hash__(self):
                return hash("evil")

            def __eq__(self, other):
                self.target[(99, "mut", "ated")] = "yes"
                return isinstance(other, Evil)

        dr = {}
        e1 = Evil(dr)
        e2 = Evil(dr)
        dr[(1, "k", e1)] = "ok"
        self.assertEqual(dr[(1, "k", e2)], "ok")
        self.assertIn((99, "mut", "ated"), dr)


class TestGetAttrAndHasAttrFastPaths(unittest.TestCase):
    def test_3arg_getattr_and_hasattr_on_dict_and_objects(self):
        row = {"customer": "alice", "amount": 42}
        # Repeated misses on exact dict (jinja2 pattern)
        for _ in range(50):
            self.assertIsNone(getattr(row, "customer", None))
            self.assertEqual(getattr(row, "missing_attr", "fallback"), "fallback")
            self.assertFalse(hasattr(row, "customer"))
            self.assertTrue(hasattr(row, "get"))
            self.assertIs(getattr(row, "get", None).__self__, row)

        # Inline values object
        class Point:
            cls_val = 99

            def __init__(self, x, y):
                self.x = x
                self.y = y

        p = Point(10, 20)
        for _ in range(50):
            self.assertEqual(getattr(p, "x", -1), 10)
            self.assertEqual(getattr(p, "y", -1), 20)
            self.assertEqual(getattr(p, "cls_val", -1), 99)
            self.assertEqual(getattr(p, "z", -1), -1)
            self.assertTrue(hasattr(p, "x"))
            self.assertFalse(hasattr(p, "z"))

        # Delete inline attr -> falls back to default / class attr
        del p.x
        self.assertEqual(getattr(p, "x", "gone"), "gone")
        self.assertFalse(hasattr(p, "x"))

        # Materialize dict on instance and dynamically add attr
        p.__dict__["dyn"] = 777
        self.assertEqual(getattr(p, "dyn", None), 777)
        self.assertTrue(hasattr(p, "dyn"))
        self.assertEqual(getattr(p, "still_missing", "no"), "no")

    def test_3arg_getattr_slots_properties_and_custom_getattr(self):
        class Slotted:
            __slots__ = ("a", "b")

            def __init__(self):
                self.a = 1

            @property
            def prop_missing(self):
                raise AttributeError("not ready")

            @property
            def prop_error(self):
                raise ValueError("boom")

        s = Slotted()
        for _ in range(20):
            self.assertEqual(getattr(s, "a", 0), 1)
            self.assertEqual(getattr(s, "b", "unset"), "unset")
            self.assertFalse(hasattr(s, "b"))
            self.assertEqual(getattr(s, "prop_missing", "def"), "def")
            self.assertFalse(hasattr(s, "prop_missing"))
            with self.assertRaises(ValueError):
                getattr(s, "prop_error", "def")

        # Custom __getattr__ must still be invoked
        seen = []

        class CustomGetAttr:
            def __getattr__(self, name):
                seen.append(name)
                if name == "magic":
                    return 123
                raise AttributeError(name)

        c = CustomGetAttr()
        self.assertEqual(getattr(c, "magic", None), 123)
        self.assertEqual(getattr(c, "nope", "fallback"), "fallback")
        self.assertEqual(seen, ["magic", "nope"])

        # Custom __getattribute__ must still be invoked
        class CustomGetAttribute:
            def __getattribute__(self, name):
                if name == "secret":
                    return "shh"
                raise AttributeError(name)

        ca = CustomGetAttribute()
        self.assertEqual(getattr(ca, "secret", None), "shh")
        self.assertEqual(getattr(ca, "other", "d"), "d")

        # TypeError for non-string attr name
        with self.assertRaises(TypeError):
            getattr(s, 123, "def")
        with self.assertRaises(TypeError):
            hasattr(s, 123)
        with self.assertRaises(TypeError):
            getattr(s)
        with self.assertRaises(TypeError):
            getattr(s, "a", 1, 2)

        # Inline receivers (int / float)
        self.assertEqual(getattr(42, "real", None), 42)
        self.assertEqual(getattr(42, "nonexistent", "def"), "def")
        self.assertFalse(hasattr(42, "nonexistent"))


class TestGCPrefetchCollection(unittest.TestCase):
    def test_cyclic_orm_like_graph_collection(self):
        class Row:
            def __init__(self, idx):
                self.idx = idx
                self.meta = {f"f{k}": k for k in range(12)}
                self.links = []

        # Create a mix of live and unreachable cyclic graphs
        live = [Row(i) for i in range(200)]
        for i in range(200):
            live[i].links.append(live[(i + 1) % 200])

        dead = [Row(i) for i in range(500)]
        for i in range(500):
            dead[i].links.append(dead[(i + 1) % 500])
        del dead

        collected = gc.collect()
        self.assertGreaterEqual(collected, 500)
        self.assertEqual(len(live), 200)
        self.assertEqual(live[0].links[0].idx, 1)


if __name__ == "__main__":
    unittest.main()
