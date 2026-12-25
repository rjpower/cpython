"""Regression and fast-path tests for Iter 82 Track 82D:
1. _pickle.c PyMemoTable mt_has_inline pointer fast path & inline slow path
   (object-only memos, inline-promoted memos, clear->reset, copy, resize,
   shared/cyclic object graphs, weakref memos, big ints & NaN).
2. _pickle.c unpickling list fast paths (Pdata_poplist / do_append exact lists,
   self-referential lists, subclasses, empty/large lists).
3. Tools/pyjit/pgo_train.py bulk binascii codec training (a2b/b2a base85,
   ascii85, uu, base64, base32, hex).
"""

import binascii
import gc
import importlib.util
import io
import math
import os
import pathlib
import pickle
import time
import unittest
import weakref


class CustomList(list):
    extended_total = 0

    def extend(self, items):
        type(self).extended_total += len(items)
        super().extend(items)


class _WeakTarget:
    def __init__(self, x):
        self.x = x


class PickleMemoFastPathTests(unittest.TestCase):
    def test_pointer_only_memo_shared_and_cyclic_graphs(self):
        # Exercises the !mt_has_inline fast path across resizing (>8, >32, >128),
        # shared references (memo_get_idx hit), and cyclic containers.
        shared_strs = [f"shared_key_{i}" for i in range(250)]
        shared_lists = [[i, shared_strs[i]] for i in range(250)]
        root = {
            "strs": shared_strs + shared_strs,
            "lists": shared_lists + list(reversed(shared_lists)),
            "ints": [i for i in range(250)],
            "floats": [i + 0.25 for i in range(250)],
            "big_ints": [10**30 + i for i in range(30)],
            "nans": [float("nan") for _ in range(10)],
        }
        root["self"] = root
        shared_lists[0].append(shared_lists[0])

        for proto in range(pickle.HIGHEST_PROTOCOL + 1):
            with self.subTest(protocol=proto):
                data = pickle.dumps(root, protocol=proto)
                out = pickle.loads(data)
                self.assertIs(out["self"], out)
                self.assertIs(out["lists"][0][-1], out["lists"][0])
                self.assertIs(out["lists"][0], out["lists"][-1])
                self.assertIs(out["strs"][0], out["strs"][250])
                self.assertEqual(out["ints"], root["ints"])
                self.assertEqual(out["floats"], root["floats"])
                self.assertEqual(out["big_ints"], root["big_ints"])
                self.assertTrue(all(math.isnan(v) for v in out["nans"]))

    def test_memo_transition_pointer_to_inline_copy_clear_and_reuse(self):
        # Start on pointer-only fast path, promote to mt_has_inline via
        # Pickler.memo setter, verify copy preserves mt_has_inline, clear resets
        # it back to pointer-only, and subsequent dumps still work cleanly.
        buf = io.BytesIO()
        p = pickle.Pickler(buf, protocol=pickle.HIGHEST_PROTOCOL)
        items = [[i] for i in range(40)]
        p.dump(items)
        d0 = p.memo.copy()
        self.assertGreaterEqual(len(d0), 40)

        # Insert inline int51 & float alongside existing pointer entries,
        # forcing hash lookup across mixed pointer + inline keys and resizing.
        inline_vals = [0, 1, -1, 10**9, -(10**12) - 5, 1.5, -0.0, float("inf")]
        mixed = dict(d0)
        next_idx = len(mixed)
        for v in inline_vals:
            mixed[id(v)] = (next_idx, v)
            next_idx += 1
        # Duplicate inline values under different dict keys must deduplicate.
        mixed[9999991] = (next_idx, 10**9)
        mixed[9999992] = (next_idx + 1, 1.5)

        p.memo = mixed
        d1 = p.memo.copy()
        self.assertEqual(len(d1), len(d0) + len(inline_vals))
        for v in inline_vals:
            self.assertIn(id(v), d1)
            _, got = d1[id(v)]
            self.assertIs(got, v)
        self.assertEqual(d1[id(10**9)][0], next_idx)
        self.assertEqual(d1[id(1.5)][0], next_idx + 1)

        # Copy via PicklerMemoProxy must preserve mt_has_inline and inline keys.
        p2 = pickle.Pickler(io.BytesIO(), protocol=pickle.HIGHEST_PROTOCOL)
        p2.memo = p.memo
        d2 = p2.memo.copy()
        self.assertEqual(d2.keys(), d1.keys())
        for v in inline_vals:
            self.assertIs(d2[id(v)][1], v)

        # Dumping more objects into a memo with mt_has_inline=True must keep
        # inline keys intact and still memoize new objects & trigger resizes.
        more = [[i, f"extra_{i}"] for i in range(80)]
        p2.dump(more)
        d3 = p2.memo.copy()
        for v in inline_vals:
            self.assertIn(id(v), d3)
            self.assertIs(d3[id(v)][1], v)
        for m in more:
            self.assertIn(id(m), d3)

        # Clearing resets mt_has_inline back to false; reusing the pickler works.
        p2.memo.clear()
        self.assertEqual(p2.memo.copy(), {})
        p2.dump([items, items])
        self.assertIn(id(items), p2.memo.copy())

    def test_memo_big_int_and_nan_stay_distinct_from_inline(self):
        big1 = 10**40 + 1
        big2 = 10**40 + 1
        nan1 = float("nan")
        nan2 = float("nan")
        p = pickle.Pickler(io.BytesIO())
        p.memo = {1: (0, big1), 2: (1, big2), 3: (2, nan1), 4: (3, nan2)}
        d = p.memo.copy()
        self.assertEqual(len(d), 4)
        self.assertEqual(set(d.keys()), {id(big1), id(big2), id(nan1), id(nan2)})

    def test_weakref_memo_anchoring_on_fast_path(self):
        t = _WeakTarget(42)
        obj = [weakref.ref(t), t]
        for proto in range(2, pickle.HIGHEST_PROTOCOL + 1):
            with self.subTest(protocol=proto):
                data = pickle.dumps(obj, protocol=proto)
                out = pickle.loads(data)
                self.assertIs(out[0](), out[1])
                self.assertEqual(out[1].x, 42)


class UnpickleListFastPathTests(unittest.TestCase):
    def test_unpickle_large_and_nested_lists_and_gc_tracking(self):
        # Exercises do_append exact-list direct steal path (>1000 items so
        # pickle emits multiple APPENDS batches) and Pdata_poplist.
        primitive_list = list(range(3500))
        mixed_list = [i if i % 3 else [i, str(i)] for i in range(2500)]
        cyclic_list = []
        cyclic_list.append(cyclic_list)
        cyclic_list.extend(range(1500))
        empty_list = []

        for proto in range(pickle.HIGHEST_PROTOCOL + 1):
            with self.subTest(protocol=proto):
                for src in (empty_list, primitive_list, mixed_list):
                    got = pickle.loads(pickle.dumps(src, protocol=proto))
                    self.assertEqual(got, src)
                    self.assertIs(type(got), list)

                got_cyc = pickle.loads(pickle.dumps(cyclic_list, protocol=proto))
                self.assertIs(got_cyc[0], got_cyc)
                self.assertEqual(got_cyc[1:], cyclic_list[1:])

        # Verify cyclic unpickled lists are properly GC-tracked and collected.
        wref = None
        def make_cycle():
            nonlocal wref
            holder = _WeakTarget(None)
            lst = [holder]
            lst.append(lst)
            holder.x = lst
            raw = pickle.dumps(lst, protocol=pickle.HIGHEST_PROTOCOL)
            loaded = pickle.loads(raw)
            self.assertIs(loaded[1], loaded)
            self.assertIs(loaded[0].x, loaded)
            wref = weakref.ref(loaded[0])

        make_cycle()
        gc.collect()
        self.assertIsNone(wref())

    def test_unpickle_list_subclass_uses_extend(self):
        cl = CustomList(range(1200))
        for proto in range(2, pickle.HIGHEST_PROTOCOL + 1):
            with self.subTest(protocol=proto):
                CustomList.extended_total = 0
                got = pickle.loads(pickle.dumps(cl, protocol=proto))
                self.assertIs(type(got), CustomList)
                self.assertEqual(got, list(range(1200)))
                self.assertEqual(CustomList.extended_total, 1200)


class BinasciiPgoTrainTests(unittest.TestCase):
    def test_pgo_train_exercises_all_binascii_codecs_fast(self):
        repo_root = pathlib.Path(__file__).resolve().parents[2]
        pgo_path = repo_root / "Tools" / "pyjit" / "pgo_train.py"
        if not pgo_path.is_file():
            self.skipTest(f"{pgo_path} not available")
        src = pgo_path.read_text(encoding="utf-8")
        for fn_name in (
            "a2b_base85",
            "b2a_base85",
            "a2b_ascii85",
            "b2a_ascii85",
            "a2b_uu",
            "b2a_uu",
            "a2b_base64",
            "b2a_base64",
            "a2b_hex",
            "b2a_hex",
        ):
            self.assertIn(f"binascii.{fn_name}", src)

        spec = importlib.util.spec_from_file_location("_iter82_pgo_train", pgo_path)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        t0 = time.perf_counter()
        acc = mod.train_bytes_and_binascii()
        dt = time.perf_counter() - t0
        self.assertGreater(acc, 0)
        limit = 10.0 if os.environ.get("PYTHONMALLOC") == "debug" else 3.0
        self.assertLess(
            dt, limit,
            f"train_bytes_and_binascii() took {dt:.3f}s (must stay < {limit:.1f}s)",
        )

        # Sanity-check round-trip on 64 KiB buffer for all target codecs.
        raw = bytes(range(256)) * 256
        self.assertEqual(binascii.a2b_base85(binascii.b2a_base85(raw)), raw)
        self.assertEqual(binascii.a2b_ascii85(binascii.b2a_ascii85(raw)), raw)
        self.assertEqual(binascii.a2b_base64(binascii.b2a_base64(raw)), raw)
        self.assertEqual(binascii.a2b_hex(binascii.b2a_hex(raw)), raw)
        self.assertEqual(binascii.a2b_uu(binascii.b2a_uu(raw[:45])), raw[:45])


if __name__ == "__main__":
    unittest.main()
