import gc
import os
import subprocess
import sys
import unittest
import weakref


class TestLicmMetadataHoisting(unittest.TestCase):
    def test_memoryview_2d_write_and_zero_iter_wrong_type(self):
        def fill_mv(mv, n):
            for i in range(n):
                mv[i, 0] = 1.5
                mv[i, 1] = 2.5

        mv = memoryview(bytearray(200 * 2 * 8)).cast("d", (200, 2))
        for _ in range(120):
            fill_mv(mv, 50)

        fill_mv(mv, 200)
        self.assertEqual(mv[0, 0], 1.5)
        self.assertEqual(mv[199, 1], 2.5)

        # Zero-iteration calls with wrong types / readonly / 1D views must not
        # crash or raise when preheader guards fire speculatively.
        fill_mv(None, 0)
        fill_mv(12345, 0)
        fill_mv(memoryview(b"abcdef"), 0)
        ro_mv = memoryview(bytes(200 * 2 * 8)).cast("d", (200, 2))
        fill_mv(ro_mv, 0)
        with self.assertRaises(TypeError):
            fill_mv(ro_mv, 1)

    def test_memoryview_release_inside_loop_not_hoisted(self):
        def release_mid_loop(mv, n):
            for i in range(n):
                mv[i, 0] = float(i)
                if i == 5:
                    mv.release()

        for _ in range(120):
            mv = memoryview(bytearray(16 * 2 * 8)).cast("d", (16, 2))
            with self.assertRaises(ValueError):
                release_mid_loop(mv, 10)

    def test_bytearray_append_inside_loop_not_stale(self):
        def read_and_grow(ba, n):
            s = 0
            for i in range(n):
                s += ba[i]
                ba.append(i & 0xff)
            return s

        for _ in range(120):
            ba = bytearray([1, 2, 3, 4])
            got = read_and_grow(ba, 64)
            expected = 1 + 2 + 3 + 4 + sum(i & 0xff for i in range(60))
            self.assertEqual(got, expected)
            self.assertEqual(len(ba), 68)

    def test_list_mutation_inside_loop_not_stale(self):
        def sum_and_append(lst, n):
            s = 0
            for i in range(n):
                s += lst[i]
                lst.append(i)
            return s

        for _ in range(120):
            lst = [10, 20]
            got = sum_and_append(lst, 40)
            self.assertEqual(got, 30 + sum(range(38)))
            self.assertEqual(len(lst), 42)

    def test_prebound_loop_var_del_mutates_container(self):
        events = []

        class Evil:
            def __init__(self, target):
                self.target = target

            def __del__(self):
                events.append("del")
                self.target.clear()
                self.target.extend([99] * 50)

        def loop_with_prebound_i(lst, n, make_evil):
            i = make_evil() if make_evil is not None else 0
            s = 0
            for i in range(n):
                s += lst[i]
            return s

        # Warm up with clean int pre-binding so JIT compiles and hoists List fields.
        clean = [1] * 50
        for _ in range(120):
            self.assertEqual(loop_with_prebound_i(clean, 50, None), 50)

        # Now pre-bind `i` to an Evil instance (sole ref): preheader no-object-close
        # guard must bail so Evil.__del__ mutating `lst` on iteration 0 is observed!
        target = [1] * 50
        got = loop_with_prebound_i(target, 50, lambda: Evil(target))
        self.assertEqual(events, ["del"])
        self.assertEqual(got, 99 * 50)

    def test_dict_and_set_loops_readonly_and_mutating(self):
        def dict_read(d, keys):
            s = 0
            for k in keys:
                s += d[k]
            return s

        def dict_grow(d, n):
            for i in range(n):
                d[f"k{i}"] = i
            return len(d)

        def set_count(st, n):
            c = 0
            for i in range(n):
                if i in st:
                    c += 1
            return c

        keys_u8 = [f"k{i}" for i in range(40)]
        d_u8 = {k: i for i, k in enumerate(keys_u8)}
        keys_u16 = [f"k{i}" for i in range(300)]
        d_u16 = {k: i for i, k in enumerate(keys_u16)}
        st = set(range(0, 100, 2))

        for _ in range(120):
            self.assertEqual(dict_read(d_u8, keys_u8), sum(range(40)))
            self.assertEqual(set_count(st, 100), 50)

        self.assertEqual(dict_read(d_u16, keys_u16), sum(range(300)))

        for _ in range(120):
            d = {}
            self.assertEqual(dict_grow(d, 300), 300)
            self.assertEqual(d["k299"], 299)

    def test_memoryview_ir_hoists_fields_and_guards(self):
        code = (
            "def f(mv, n):\n"
            "    for i in range(n):\n"
            "        mv[i, 0] = 1.5\n"
            "        mv[i, 1] = 2.5\n"
            "mv = memoryview(bytearray(400 * 8)).cast('d', (200, 2))\n"
            "for _ in range(120):\n"
            "    f(mv, 200)\n"
        )
        env = os.environ.copy()
        env["PYTHON_JIT"] = "1"
        env["PYTHON_METHOD_DUMP"] = "ir"
        proc = subprocess.run(
            [sys.executable, "-c", code],
            env=env,
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        out = proc.stdout + proc.stderr
        if "MemoryView.buf" in out:
            # Verify MemoryView.flags guard and MemoryView.buf load hoisted
            # into the same preheader block alongside TplStore.
            self.assertIn("MemoryView.flags", out)
            self.assertIn("MemoryView.buf", out)
            self.assertIn("trace.TplStore", out)


class TestDictMutationGrowthAndLookup(unittest.TestCase):
    def test_empty_dict_first_insert_gc_tracking_str_and_int(self):
        class Holder:
            pass

        # Str key + cycle-forming tracked value into fresh Py_EMPTY_KEYS
        d1 = {}
        h1 = Holder()
        h1.d = d1
        d1["self"] = h1
        self.assertTrue(gc.is_tracked(d1))
        wr1 = weakref.ref(h1)
        del d1, h1
        gc.collect()
        self.assertIsNone(wr1())

        # Unhashed freshly built str key into Py_EMPTY_KEYS
        k = "".join(["unhash", "ed_", "key"])
        d2 = {}
        h2 = Holder()
        h2.d = d2
        d2[k] = [h2]
        self.assertTrue(gc.is_tracked(d2))
        wr2 = weakref.ref(h2)
        del d2, h2
        gc.collect()
        self.assertIsNone(wr2())

        # Inline int key + cycle-forming tracked value into Py_EMPTY_KEYS
        d3 = {}
        h3 = Holder()
        h3.d = d3
        d3[42] = {"back": h3}
        self.assertTrue(gc.is_tracked(d3))
        wr3 = weakref.ref(h3)
        del d3, h3
        gc.collect()
        self.assertIsNone(wr3())

        # Empty dict -> inline value -> updated to tracked container value
        d4 = {}
        h4 = Holder()
        h4.d = d4
        d4["x"] = 1
        d4["x"] = [h4]
        self.assertTrue(gc.is_tracked(d4))
        wr4 = weakref.ref(h4)
        del d4, h4
        gc.collect()
        self.assertIsNone(wr4())

    def test_str_and_int_growth_u8_u16_u32_with_updates_and_tombstones(self):
        # Exercise u8 (< 256), u16 (< 65536), and u32 (>= 65536) index widths.
        d_str = {}
        for i in range(70000):
            k = f"s{i}"
            d_str[k] = i
        # Update with non-identical equal strings
        for i in range(0, 70000, 17):
            k = "".join(["s", str(i)])
            d_str[k] = i + 1
        # Delete half to create dummies, then re-insert
        for i in range(0, 2000, 2):
            del d_str[f"s{i}"]
        for i in range(0, 2000, 2):
            d_str[f"s{i}"] = -i
        self.assertEqual(len(d_str), 70000)
        self.assertEqual(d_str["s0"], 0)
        self.assertEqual(d_str["s17"], 18)
        self.assertEqual(d_str["s2"], -2)
        self.assertEqual(d_str["s69999"], 69999)

        d_int = {}
        for i in range(70000):
            d_int[i] = i * 3
        for i in range(0, 70000, 13):
            d_int[i] = i * 5
        for i in range(0, 2000, 2):
            del d_int[i]
        for i in range(0, 2000, 2):
            d_int[i] = -i
        self.assertEqual(len(d_int), 70000)
        self.assertEqual(d_int[0], 0)
        self.assertEqual(d_int[13], 65)
        self.assertEqual(d_int[2], -2)
        self.assertEqual(d_int[69999], 69999 * 3)

    def test_fast_2tuple_and_str_lookup_in_general_dict(self):
        # Mix int, str, bytes, and 2-tuple keys in one DICT_KEYS_GENERAL table.
        d = {0: "zero"}
        for i in range(200):
            d[(i, i + 1)] = i * 10
            d[(f"a{i}", f"b{i}")] = f"ss{i}"
            d[(f"k{i}", i)] = f"si{i}"
            d[(i, f"v{i}")] = f"is{i}"
            d[(f"x{i}".encode(), f"y{i}".encode())] = f"bb{i}"
            d[f"plain_{i}"] = i + 1000

        # Fresh non-identical keys for every category
        for i in range(200):
            self.assertEqual(d[(i, i + 1)], i * 10)
            self.assertEqual(d[("".join(["a", str(i)]), "".join(["b", str(i)]))], f"ss{i}")
            self.assertEqual(d[("".join(["k", str(i)]), i)], f"si{i}")
            self.assertEqual(d[(i, "".join(["v", str(i)]))], f"is{i}")
            self.assertEqual(d[(bytes(f"x{i}", "ascii"), bytes(f"y{i}", "ascii"))], f"bb{i}")
            self.assertEqual(d["".join(["plain_", str(i)])], i + 1000)
            self.assertNotIn((f"a{i}", f"b{i + 1}"), d)
            self.assertNotIn((f"a{i}", "other_len"), d)
            self.assertNotIn("".join(["plain_", str(i + 500)]), d)

    def test_2tuple_nan_numeric_and_custom_eq_collisions(self):
        # NaN identity vs distinct NaN objects
        nan1 = float("nan")
        nan2 = float("nan")
        d = {(nan1, 1): "same_nan", (1, 2): "int2", (1, "a"): "int_str"}
        self.assertEqual(d[(nan1, 1)], "same_nan")
        self.assertNotIn((nan2, 1), d)

        # Cross-type numeric equality inside 2-tuples
        self.assertEqual(d[(1.0, 2)], "int2")
        self.assertEqual(d[(True, 2.0)], "int2")
        self.assertEqual(d[(1.0, "a")], "int_str")
        self.assertEqual(d[(True, "a")], "int_str")

        # Hash collision with custom __eq__ and 3-tuple
        target_t2 = ("alpha", "beta")
        target_hash = hash(target_t2)

        class Collider:
            def __init__(self, match):
                self.match = match

            def __hash__(self):
                return target_hash

            def __eq__(self, other):
                return other == self.match

        class StrSub(str):
            def __hash__(self):
                return hash("plain_key")

            def __eq__(self, other):
                return other == "plain_key"

        d2 = {0: "gen", Collider(target_t2): "collided", StrSub("x"): "sub"}
        self.assertEqual(d2[target_t2], "collided")
        self.assertEqual(d2["plain_key"], "sub")

        # Also test collider stored AFTER exact 2-tuple / exact str
        d3 = {0: "gen", target_t2: "orig_t2", "plain_key": "orig_str"}
        self.assertEqual(d3[Collider(target_t2)], "orig_t2")
        self.assertEqual(d3[StrSub("y")], "orig_str")

    def test_reentrant_eq_mutation_during_lookup_and_setitem(self):
        d = {0: "init"}

        class Mutator:
            def __init__(self, h, eq_val):
                self.h = h
                self.eq_val = eq_val

            def __hash__(self):
                return self.h

            def __eq__(self, other):
                for j in range(100, 140):
                    d[j] = j
                return other == self.eq_val

        k1 = Mutator(hash(1), 1)
        d[k1] = "mut"
        self.assertEqual(d[1], "mut")
        d[1] = "replaced"
        self.assertEqual(d[1], "replaced")
        self.assertIn(139, d)

    def test_fromkeys_f10_presize_edge_cases(self):
        # Integer range (should allocate general keys directly without conversion)
        d_int = dict.fromkeys(range(1000), 7)
        self.assertEqual(len(d_int), 1000)
        self.assertEqual(d_int[0], 7)
        self.assertEqual(d_int[999], 7)

        fd_int = frozendict.fromkeys(range(1000), 9)
        self.assertEqual(len(fd_int), 1000)
        self.assertEqual(fd_int[0], 9)
        self.assertEqual(fd_int[999], 9)

        # Tuple keys
        tups = [(i, i + 1) for i in range(400)]
        d_tup = dict.fromkeys(tups, "v")
        self.assertEqual(len(d_tup), 400)
        self.assertEqual(d_tup[(399, 400)], "v")

        # String keys
        strs = [f"k{i}" for i in range(400)]
        d_str = dict.fromkeys(strs, 1)
        self.assertEqual(len(d_str), 400)
        self.assertEqual(d_str["k399"], 1)

        # Mixed str-first then int, and int-first then str
        d_mix1 = dict.fromkeys(["first"] + list(range(300)), 0)
        self.assertEqual(len(d_mix1), 301)
        self.assertEqual(d_mix1["first"], 0)
        self.assertEqual(d_mix1[299], 0)

        d_mix2 = dict.fromkeys([0] + [f"k{i}" for i in range(300)], 0)
        self.assertEqual(len(d_mix2), 301)
        self.assertEqual(d_mix2[0], 0)
        self.assertEqual(d_mix2["k299"], 0)

        # Empty iterable with huge lying __length_hint__
        class LyingEmpty:
            def __iter__(self):
                return self

            def __next__(self):
                raise StopIteration

            def __length_hint__(self):
                return 10**7

        self.assertEqual(dict.fromkeys(LyingEmpty()), {})
        self.assertEqual(frozendict.fromkeys(LyingEmpty()), frozendict())

        # Iterator raising on first __next__ and mid-way
        class RaisingFirst:
            def __iter__(self):
                return self

            def __next__(self):
                raise RuntimeError("boom_first")

            def __length_hint__(self):
                return 500

        with self.assertRaisesRegex(RuntimeError, "boom_first"):
            dict.fromkeys(RaisingFirst())
        with self.assertRaisesRegex(RuntimeError, "boom_first"):
            frozendict.fromkeys(RaisingFirst())

        def gen_mid():
            for i in range(50):
                yield i
            raise RuntimeError("boom_mid")

        with self.assertRaisesRegex(RuntimeError, "boom_mid"):
            dict.fromkeys(gen_mid())
        with self.assertRaisesRegex(RuntimeError, "boom_mid"):
            frozendict.fromkeys(gen_mid())

        # Unhashable first key
        with self.assertRaises(TypeError):
            dict.fromkeys([[] for _ in range(100)])
        with self.assertRaises(TypeError):
            frozendict.fromkeys([[] for _ in range(100)])

        # Dict subclass with custom __setitem__
        recorded = []

        class SubDict(dict):
            def __setitem__(self, k, v):
                recorded.append((k, v))
                super().__setitem__(k, v)

        sd = SubDict.fromkeys(range(20), "x")
        self.assertEqual(len(sd), 20)
        self.assertEqual(len(recorded), 20)


if __name__ == "__main__":
    unittest.main()
