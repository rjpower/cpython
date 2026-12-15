import argparse
import collections
import gc
import math
import subprocess
import sys
import unittest
from test.support import gc_collect


class MyStr(str):
    pass


class TrackingEq:
    def __init__(self, key, calls):
        self.key = key
        self.calls = calls

    def __hash__(self):
        return hash(self.key)

    def __eq__(self, other):
        self.calls.append((self.key, other))
        if isinstance(other, TrackingEq):
            return self.key == other.key
        return self.key == other


class CollidingKey:
    def __init__(self, val, h):
        self.val = val
        self._h = h

    def __hash__(self):
        return self._h

    def __eq__(self, other):
        if isinstance(other, CollidingKey):
            return self.val == other.val
        return self.val == other


class BoomEq:
    def __eq__(self, other):
        raise RuntimeError("BoomEq.__eq__ should not be called")


class TestIter27cF2TracedDictStore(unittest.TestCase):
    def test_traced_const_str_and_primitive_dict_store(self):
        # Exercises F2: storing constant str, None, bool, int, and dynamic str
        # into initially untracked dicts across many loop iterations.
        def run_const_stores(n):
            d = {"a": "x", "b": "y", "c": None}
            for i in range(n):
                d["b"] = "z"
                d["c"] = True
                d["a"] = None
                d["b"] = "w" if (i & 1) else "z"
                d["c"] = False
            return d

        for _ in range(5):
            res = run_const_stores(2000)
            self.assertEqual(res, {"a": None, "b": "w", "c": False})

    def test_traced_dynamic_str_and_gc_retracking(self):
        # Storing dynamic non-GC str stays inline; storing a GC list must
        # re-track the dict so cycle collection collects a self-reference.
        def store_vals(vals):
            d = {"k": "init"}
            for v in vals:
                d["k"] = v
            return d

        dyn_strs = [f"v{i}" for i in range(1500)]
        res = store_vals(dyn_strs)
        self.assertEqual(res["k"], "v1499")

        # Now store a GC cycle through the same hot loop function.
        def make_cycle():
            d = {"k": "init"}
            holder = [d]
            for _ in range(1200):
                d["k"] = holder
            return id(d)

        gc_collect()
        before = len(gc.get_objects())
        for _ in range(5):
            make_cycle()
        gc_collect()
        after = len(gc.get_objects())
        # Cycle should be collectable (not leaked by missed GC re-tracking).
        self.assertLess(after - before, 50)


class TestIter27cLever1DictU16AndSubclasses(unittest.TestCase):
    def test_u16_str_dict_empty_insert_overwrite_and_probe1(self):
        # Forces >256 keys (log2 >= 9, u16 index table) inside a loop,
        # exercising u16 empty-slot insert, overwrite, and probe-1 collisions.
        keys = [f"node_{i:04d}" for i in range(600)]

        def build_and_update(ks):
            d = {}
            for i, k in enumerate(ks):
                d[k] = i
            total = 0
            for _ in range(3):
                for i, k in enumerate(ks):
                    d[k] = d[k] + 1
                    total += d[k]
            return d, total

        for _ in range(4):
            d, total = build_and_update(keys)
            self.assertEqual(len(d), 600)
            self.assertEqual(d["node_0000"], 3)
            self.assertEqual(d["node_0599"], 602)
            # Sum over 3 rounds of (i+1) + (i+2) + (i+3) = 3*sum(i) + 6*600
            expected = 3 * (599 * 600 // 2) + 6 * 600
            self.assertEqual(total, expected)

    def test_defaultdict_and_counter_fast_paths_and_missing(self):
        def exercise_defaultdict(pairs):
            dd = collections.defaultdict(int)
            for _ in range(3):
                for k in pairs:
                    dd[k] = dd.get(k, 0) + 1
            # Test __missing__ via subscript on absent keys
            missing_vals = []
            for i in range(20):
                mk = f"absent_{i}"
                missing_vals.append(dd[mk])
            return dd, missing_vals

        keys = [f"tok_{i % 250}" for i in range(1000)]
        for _ in range(4):
            dd, mvals = exercise_defaultdict(keys)
            self.assertEqual(mvals, [0] * 20)
            self.assertEqual(dd["tok_0"], 12)
            self.assertIn("absent_0", dd)
            # dict.get must NOT invoke __missing__ or insert the key
            self.assertEqual(dd.get("never_inserted", 99), 99)
            self.assertNotIn("never_inserted", dd)

        # Bound method `g = dd.get`
        dd2 = collections.defaultdict(lambda: -1, {"a": 10, "b": 20})
        g = dd2.get
        res = [g("a", 0) + g("missing", 5) for _ in range(500)]
        self.assertEqual(res[-1], 15)
        self.assertNotIn("missing", dd2)

        # Counter __missing__ returns 0 without inserting
        c = collections.Counter()
        for _ in range(4):
            for k in keys:
                c[k] += 1
        self.assertEqual(c["tok_0"], 16)
        self.assertEqual(c["not_present"], 0)
        self.assertNotIn("not_present", c)
        self.assertEqual(c.get("not_present", -7), -7)

    def test_defaultdict_inside_try_except_keyerror(self):
        # Regression guard: try-KeyError elision on GetItem.Dict must NEVER
        # bypass defaultdict.__missing__ or Counter.__missing__.
        def lookup_in_try(d, keys):
            out = []
            for k in keys:
                try:
                    out.append(d[k])
                except KeyError:
                    out.append("KEYERROR")
            return out

        plain = {"a": 1}
        dd = collections.defaultdict(lambda: 42, {"a": 1})
        cnt = collections.Counter({"a": 1})
        ks = ["a", "b", "c"] * 50

        # Warm on plain dict first so GetItem.Dict specializes with try-elision
        for _ in range(5):
            r_plain = lookup_in_try(plain, ks)
        self.assertEqual(r_plain[:3], [1, "KEYERROR", "KEYERROR"])

        # Now pass defaultdict and Counter through the same compiled function
        for _ in range(5):
            r_dd = lookup_in_try(dd, ks)
            r_cnt = lookup_in_try(cnt, ks)
        self.assertEqual(r_dd[:3], [1, 42, 42])
        self.assertEqual(r_cnt[:3], [1, 0, 0])

    def test_dict_subclass_overrides_respected(self):
        log = []

        class CustomDict(dict):
            def __getitem__(self, k):
                log.append(("get", k))
                return super().__getitem__(k) + 100

            def __setitem__(self, k, v):
                log.append(("set", k, v))
                super().__setitem__(k, v * 2)

            def get(self, k, default=None):
                log.append(("mget", k))
                return super().get(k, default)

        def op_site(d, k, v):
            d[k] = v
            a = d[k]
            b = d.get(k, -1)
            return a, b

        plain = {}
        dd = collections.defaultdict(int)
        cd = CustomDict()
        for i in range(400):
            self.assertEqual(op_site(plain, "k", i), (i, i))
            self.assertEqual(op_site(dd, "k", i), (i, i))
        log.clear()
        for i in range(20):
            self.assertEqual(op_site(cd, "k", i), (i * 2 + 100, i * 2))
        self.assertEqual(len(log), 60)
        self.assertEqual(log[0], ("set", "k", 0))
        self.assertEqual(log[1], ("get", "k"))
        self.assertEqual(log[2], ("mget", "k"))


class TestIter27cLever2Tuple2KeysAndRichCompare(unittest.TestCase):
    def test_tuple2_hash_parity(self):
        # Fresh unhashed strings and pre-hashed strings
        s_a = "".join(["al", "pha"])
        s_b = "".join(["be", "ta"])
        t_uncached = (s_a, s_b)
        expected = hash((str(s_a), str(s_b)))
        self.assertEqual(hash(t_uncached), expected)
        # Cached-hash strings -> hits branchless (str, str) fast path in tuple_hash
        for i in range(300):
            a = f"k{i}"
            b = f"v{i}"
            _ = hash(a)
            _ = hash(b)
            t = (a, b)
            h1 = hash(t)
            # Re-verify against freshly constructed 2-tuple via 3-tuple slice
            t2 = (a, b, 0)[:2]
            self.assertEqual(h1, hash(t2))

    def test_tuple2_str_str_and_int_str_dict_ops(self):
        vocab = [f"w{i}" for i in range(120)]

        def count_bigrams(words, use_dd=False):
            counts = collections.defaultdict(int) if use_dd else {}
            for _ in range(3):
                for i in range(len(words) - 1):
                    # Construct fresh non-identical str copies occasionally
                    a = words[i]
                    b = words[i + 1]
                    bg = (a, b)
                    counts[bg] = counts.get(bg, 0) + 1
            return counts

        for use_dd in (False, True):
            c = count_bigrams(vocab, use_dd=use_dd)
            self.assertEqual(len(c), len(vocab) - 1)
            # Lookup using brand-new equal string objects (distinct pointers)
            k0 = ("".join(["w", "0"]), "".join(["w", "1"]))
            self.assertEqual(c[k0], 3)
            self.assertEqual(c.get(k0, -1), 3)
            # Overwrite and delete
            c[k0] = 99
            self.assertEqual(c[("w0", "w1")], 99)
            del c[k0]
            self.assertNotIn(("w0", "w1"), c)
            # Re-insert into dummy slot
            c[k0] = 7
            self.assertEqual(c[("w0", "w1")], 7)

        # Mixed (int, str) and (str, int) 2-tuples + growth past resize
        d = {}
        for i in range(600):
            d[(i, f"s{i}")] = i * 3
            d[(f"s{i}", i)] = i * 5
        for i in range(600):
            self.assertEqual(d[(i, "".join(["s", str(i)]))], i * 3)
            self.assertEqual(d[("".join(["s", str(i)]), i)], i * 5)

    def test_tuple2_numeric_and_subclass_equality_soundness(self):
        # (1, "a") must equal (1.0, "a") and (True, "a")
        d = {(1, "a"): "one", ("x", 0): "zero"}
        self.assertEqual(d[(1.0, "a")], "one")
        self.assertEqual(d[(True, "a")], "one")
        self.assertEqual(d.get((1.0, "a")), "one")
        self.assertEqual(d[("x", False)], "zero")
        self.assertEqual(d[("x", 0.0)], "zero")
        d[(1.0, "a")] = "updated"
        self.assertEqual(len(d), 2)
        self.assertEqual(d[(1, "a")], "updated")

        # str subclass equality
        d2 = {("hello", "world"): 123}
        self.assertEqual(d2[(MyStr("hello"), "world")], 123)
        d2[(MyStr("hello"), "world")] = 456
        self.assertEqual(len(d2), 1)
        self.assertEqual(d2[("hello", "world")], 456)

        # Forced hash collision between (str, str) and custom CollidingKey
        target = ("foo", "bar")
        h = hash(target)
        ck = CollidingKey("other", h)
        d3 = {ck: "coll", target: "real"}
        self.assertEqual(d3[("".join(["f", "oo"]), "".join(["b", "ar"]))], "real")
        self.assertEqual(d3[ck], "coll")
        d3[("".join(["f", "oo"]), "".join(["b", "ar"]))] = "real2"
        self.assertEqual(d3[target], "real2")
        self.assertEqual(d3[ck], "coll")

        # Custom __eq__ inside tuple still fires on hash match
        calls = []
        tk = TrackingEq("foo", calls)
        d4 = {(tk, "bar"): 1}
        self.assertEqual(d4[("foo", "bar")], 1)
        self.assertTrue(len(calls) >= 1)

    def test_tuple2_bytes_counter_and_soundness(self):
        # BPE-style (bytes, bytes) 2-tuple keys in Counter / defaultdict / dict
        tokens = [bytes([i % 64, (i * 7) % 64]) for i in range(300)]

        def count_byte_pairs(seq, kind):
            if kind == "counter":
                c = collections.Counter()
                for _ in range(4):
                    for pair in zip(seq[:-1], seq[1:]):
                        c[pair] += 1
                return c
            elif kind == "defaultdict":
                c = collections.defaultdict(int)
                for _ in range(4):
                    for pair in zip(seq[:-1], seq[1:]):
                        c[pair] += 1
                return c
            else:
                c = {}
                for _ in range(4):
                    for pair in zip(seq[:-1], seq[1:]):
                        c[pair] = c.get(pair, 0) + 1
                return c

        ref = count_byte_pairs(tokens, "dict")
        for kind in ("counter", "defaultdict"):
            got = count_byte_pairs(tokens, kind)
            self.assertEqual(dict(got), ref)
            # Lookup / overwrite / delete with fresh equal bytes copies
            k0 = (bytes(tokens[0]), bytes(tokens[1]))
            self.assertEqual(got[k0], ref[(tokens[0], tokens[1])])
            got[k0] = 1234
            self.assertEqual(got[(tokens[0], tokens[1])], 1234)
            del got[k0]
            self.assertNotIn((tokens[0], tokens[1]), got)
            if kind == "counter":
                self.assertEqual(got[k0], 0)
            else:
                self.assertEqual(got[k0], 0)
            got[k0] = 77
            self.assertEqual(got[(tokens[0], tokens[1])], 77)

        # memoryview and bytes subclass equality inside 2-tuples must work
        class MyBytes(bytes):
            pass

        d_mv = {(b"ab", b"cd"): 42}
        self.assertEqual(d_mv[(memoryview(b"ab"), b"cd")], 42)
        self.assertEqual(d_mv[(b"ab", memoryview(b"cd"))], 42)
        self.assertEqual(d_mv[(MyBytes(b"ab"), b"cd")], 42)
        d_mv[(memoryview(b"ab"), b"cd")] = 99
        self.assertEqual(len(d_mv), 1)
        self.assertEqual(d_mv[(b"ab", b"cd")], 99)

        # Hash collision between (bytes, bytes) and (str, bytes) under -bb
        # must still raise BytesWarning when hashes collide.
        code = (
            "class HStr(str):\n"
            "    def __hash__(self): return hash(b'ab')\n"
            "k1 = (b'ab', b'cd')\n"
            "k2 = (HStr('ab'), b'cd')\n"
            "assert hash(k1) == hash(k2)\n"
            "d = {k2: 1}\n"
            "try:\n"
            "    _ = d.get(k1)\n"
            "except BytesWarning:\n"
            "    raise SystemExit(0)\n"
            "raise SystemExit(2)\n"
        )
        res = subprocess.run([sys.executable, "-bb", "-c", code],
                             capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, msg=res.stderr)

    def test_richcompare_exit_unequal_length_tuples(self):
        # Unequal-length tuples with == / != must short-circuit without
        # comparing elements (so BoomEq.__eq__ is never invoked).
        b = BoomEq()
        t1 = (b,)
        t2 = (b, 1)
        t3 = (1, b)
        t4 = (1, b, 2)
        for _ in range(500):
            self.assertFalse(t1 == t2)
            self.assertTrue(t1 != t2)
            self.assertFalse(t3 == t4)
            self.assertTrue(t3 != t4)
            self.assertTrue((1, 2) < (1, 2, 3))
            self.assertFalse((1, 2, 3) < (1, 2))
            self.assertTrue((1, 2, 3) > (1, 2))
            self.assertFalse((1, 2) >= (1, 2, 3))


class TestIter27cLever3SetAttrGetMethodAndSimplify(unittest.TestCase):
    def test_dynamic_setattr_inline_values_and_spilled_namespace(self):
        # argparse.Namespace with >50 dynamic attributes spills inline values
        # into a materialized managed __dict__.
        ns = argparse.Namespace()
        names = [f"opt_{i}" for i in range(80)]
        for _ in range(4):
            for i, name in enumerate(names):
                setattr(ns, name, i)
            for i, name in enumerate(names):
                setattr(ns, name, i + 100)
        for i, name in enumerate(names):
            self.assertEqual(getattr(ns, name), i + 100)

        # Inline values new-attr shape transitions and updates
        class Model:
            def get_sum(self):
                return self.a + self.b + self.c

        objs = []
        for i in range(300):
            m = Model()
            setattr(m, "a", i)
            setattr(m, "b", i * 2)
            setattr(m, "c", i * 3)
            setattr(m, "a", i + 1)
            objs.append(m)
        self.assertEqual(objs[-1].get_sum(), 300 + 598 + 897)

    def test_dynamic_setattr_descriptors_readonly_and_mutation(self):
        events = []

        class Obj:
            def __init__(self):
                self._x = 0

            @property
            def x(self):
                return self._x

            @x.setter
            def x(self, v):
                events.append(v)
                self._x = v * 10

            @property
            def ro(self):
                return 42

        o = Obj()
        for i in range(200):
            setattr(o, "x", i)
            setattr(o, "dyn", i + 1)
        self.assertEqual(o.x, 1990)
        self.assertEqual(o.dyn, 200)
        self.assertEqual(len(events), 200)
        with self.assertRaises(AttributeError):
            setattr(o, "ro", 99)

        # Dynamically add a property to a class after warm setattr calls
        class MutCls:
            pass

        inst = MutCls()
        for i in range(200):
            setattr(inst, "val", i)
        self.assertEqual(inst.val, 199)

        set_log = []
        MutCls.val = property(
            lambda self: self.__dict__.get("_v", -1),
            lambda self, v: (set_log.append(v), self.__dict__.__setitem__("_v", v)),
        )
        setattr(inst, "val", 777)
        self.assertEqual(set_log, [777])
        self.assertEqual(inst.val, 777)

        # Non-inline MANAGED_DICT subclass (dict subclass with __dict__)
        class DictWithAttrs(dict):
            def ping(self):
                return "pong"

        da = DictWithAttrs()
        for i in range(200):
            setattr(da, "tag", i)
            self.assertEqual(da.ping(), "pong")
        self.assertEqual(da.tag, 199)
        # Shadow method via instance attribute on managed __dict__
        setattr(da, "ping", lambda: "shadowed")
        self.assertEqual(da.ping(), "shadowed")

        # __slots__ class without __dict__
        class Slotted:
            __slots__ = ("s",)

        sl = Slotted()
        for i in range(100):
            setattr(sl, "s", i)
        self.assertEqual(sl.s, 99)
        with self.assertRaises(AttributeError):
            setattr(sl, "missing", 1)

    def test_getmethod_shadowing_on_inline_and_spilled_dict(self):
        class Holder:
            def greet(self):
                return "method"

        h1 = Holder()
        h1.a = 1
        for _ in range(300):
            self.assertEqual(h1.greet(), "method")
        h1.greet = lambda: "inline_shadow"
        for _ in range(50):
            self.assertEqual(h1.greet(), "inline_shadow")

        # Spill inline values into managed __dict__
        h2 = Holder()
        for i in range(80):
            setattr(h2, f"f_{i}", i)
        for _ in range(300):
            self.assertEqual(h2.greet(), "method")
        h2.greet = lambda: "dict_shadow"
        for _ in range(50):
            self.assertEqual(h2.greet(), "dict_shadow")

    def test_simplify_pattern_differential_equivalence(self):
        # Exercises rules.rop identities & fast-reject bitset across int/bool/float.
        def compute(xs, ys):
            acc = 0
            for x, y in zip(xs, ys):
                a = (x + 0) + (y - 0)
                b = (x * 1) - (x * 0)
                c = (x & -1) | 0
                d = (x ^ 0) ^ (y ^ y)
                e = (x + 3) + 5
                flag = not (not (a == b + y))
                acc += a + b + c + d + e + (1 if flag else 0)
            return acc

        xs = list(range(-50, 250))
        ys = list(range(100, 400))
        # Independent ground truth
        expected = 0
        for x, y in zip(xs, ys):
            expected += (x + y) + x + x + x + (x + 8) + 1
        for _ in range(10):
            self.assertEqual(compute(xs, ys), expected)

        # NaN self-comparison must stay False for == and <= even after simplification
        def nan_checks(vals):
            eqs = []
            les = []
            for v in vals:
                eqs.append(v == v)
                les.append(v <= v)
            return eqs, les

        vals = [1.0, float("nan"), -0.0, float("inf"), float("-inf")] * 60
        for _ in range(5):
            eqs, les = nan_checks(vals)
            self.assertEqual(eqs[:5], [True, False, True, True, True])
            self.assertEqual(les[:5], [True, False, True, True, True])


if __name__ == "__main__":
    unittest.main()
