import collections
import gc
import heapq
import math
import unittest
import weakref


class TestFixedKeyDictLiterals(unittest.TestCase):
    def test_sizes_1_through_8_and_order(self):
        def make_all(x):
            d1 = {"a": x}
            d2 = {"a": x, "b": x + 1}
            d3 = {"k0": x, "k1": x + 1, "k2": x + 2}
            d4 = {"a": x, "b": 2, "c": 3.5, "d": "s"}
            d5 = {"x": x, "y": x + 1, "a": None, "d": True, "q": 4.25}
            d6 = {"k1": x, "k2": 2, "k3": 3, "k4": 4, "k5": 5, "k6": 6}
            d7 = {"a": 1, "b": 2, "c": 3, "d": 4, "e": 5, "f": 6, "g": x}
            d8 = {
                "k": x, "r": "us", "t": "gold", "n": x * 10,
                "s": 1.25, "x": x + 3, "w": x + 4,
                "m": {"c": "web", "f": x & 7},
            }
            return d1, d2, d3, d4, d5, d6, d7, d8

        # Run enough iterations to hit freelist path and mi_heap direct path.
        kept = []
        for i in range(600):
            ds = make_all(i)
            self.assertEqual(list(ds[0].keys()), ["a"])
            self.assertEqual(list(ds[1].keys()), ["a", "b"])
            self.assertEqual(list(ds[2].keys()), ["k0", "k1", "k2"])
            self.assertEqual(list(ds[3].keys()), ["a", "b", "c", "d"])
            self.assertEqual(list(ds[4].keys()), ["x", "y", "a", "d", "q"])
            self.assertEqual(list(ds[5].keys()), ["k1", "k2", "k3", "k4", "k5", "k6"])
            self.assertEqual(list(ds[6].keys()), ["a", "b", "c", "d", "e", "f", "g"])
            self.assertEqual(
                list(ds[7].keys()), ["k", "r", "t", "n", "s", "x", "w", "m"]
            )
            self.assertEqual(ds[7]["m"], {"c": "web", "f": i & 7})
            if i < 300:
                # Keep alive to exhaust freelists and exercise mimalloc direct pop.
                kept.append(ds)
        self.assertEqual(len(kept), 300)
        self.assertEqual(kept[123][7]["n"], 1230)

    def test_duplicate_keys_semantics(self):
        order = []

        def track(tag, val):
            order.append(tag)
            return val

        def make_dup():
            return {
                "a": track("first", 1),
                "b": track("mid", 2),
                "a": track("second", 3),
            }

        for _ in range(50):
            order.clear()
            d = make_dup()
            self.assertEqual(d, {"a": 3, "b": 2})
            self.assertEqual(list(d.keys()), ["a", "b"])
            self.assertEqual(order, ["first", "mid", "second"])

    def test_non_ascii_and_mortal_keys(self):
        # Dynamically compile code so string keys are newly created non-interned
        # constants with non-ASCII characters.
        ns = {}
        k1 = "clé_" + "α" * 12
        k2 = "ключ_" + "β" * 12
        k3 = "鍵_" + "γ" * 12
        k4 = "key_" + "δ" * 12
        k5 = "k5_" + "ε" * 12
        k6 = "k6_" + "ζ" * 12
        src = (
            "def f(v):\n"
            f"    return {{{k1!r}: v, {k2!r}: v+1, {k3!r}: v+2, "
            f"{k4!r}: v+3, {k5!r}: v+4, {k6!r}: v+5}}\n"
        )
        exec(compile(src, "<mortal-keys>", "exec"), ns)
        fn = ns["f"]
        for i in range(100):
            d = fn(i)
            self.assertEqual(d[k1], i)
            self.assertEqual(d[k6], i + 5)
            self.assertEqual(list(d.keys()), [k1, k2, k3, k4, k5, k6])

    def test_mutation_pop_delete_resize_copy(self):
        def make5(v):
            return {"a": v, "b": v + 1, "c": v + 2, "d": v + 3, "e": v + 4}

        def make8(v):
            return {
                "k0": v, "k1": 1, "k2": 2, "k3": 3,
                "k4": 4, "k5": 5, "k6": 6, "k7": 7,
            }

        for i in range(100):
            d5 = make5(i)
            d5["c"] = 999
            self.assertEqual(d5["c"], 999)
            # Trigger resize past 5 usable entries.
            d5["f"] = 6
            d5["g"] = 7
            self.assertEqual(len(d5), 7)
            self.assertEqual(d5.pop("b"), i + 1)
            del d5["a"]
            self.assertEqual(list(d5.keys()), ["c", "d", "e", "f", "g"])
            cp = d5.copy()
            self.assertEqual(cp, d5)
            d5.clear()
            self.assertEqual(len(d5), 0)

            d8 = make8(i)
            for extra in range(8, 20):
                d8[f"k{extra}"] = extra
            self.assertEqual(len(d8), 20)
            self.assertEqual(d8["k0"], i)
            self.assertEqual(d8["k19"], 19)

    def test_gc_tracked_values_and_cycles(self):
        class Token:
            pass

        def make_cycle():
            t1 = Token()
            t2 = Token()
            box = []
            d = {"self": box, "tok": t1, "x": 1, "y": 2}
            box.append(d)
            d8 = {
                "a": 1, "b": 2, "c": 3, "d": 4,
                "e": 5, "f": t2, "g": 7, "cyc": box,
            }
            box.append(d8)
            return weakref.ref(t1), weakref.ref(t2)

        # Also test untracked primitive-only dict transitioning to tracked.
        def make_prim_then_cycle():
            t3 = Token()
            d = {"a": 1, "b": 2.5, "c": "hello"}
            lst = [d, t3]
            d["cycle"] = lst
            return weakref.ref(t3)

        gc.collect()
        refs = []
        for _ in range(50):
            r1, r2 = make_cycle()
            r3 = make_prim_then_cycle()
            refs.extend((r1, r2, r3))
        gc.collect()
        self.assertTrue(all(r() is None for r in refs))


class TestLever4RegallocCarryAndRC(unittest.TestCase):
    def test_generic_for_iter_two_result_carry(self):
        class CounterIter:
            def __init__(self, limit, fail_at=None):
                self.cur = 0
                self.limit = limit
                self.fail_at = fail_at

            def __iter__(self):
                return self

            def __next__(self):
                if self.fail_at is not None and self.cur == self.fail_at:
                    raise ValueError("boom")
                if self.cur >= self.limit:
                    raise StopIteration
                val = self.cur * 3 + 1
                self.cur += 1
                return val

        def sum_generic(it, stop_val=-1):
            acc = 0
            count = 0
            for v in it:
                if v == stop_val:
                    break
                acc += v
                count += 1
            return acc, count

        for _ in range(100):
            self.assertEqual(sum_generic(CounterIter(20)), (sum(i * 3 + 1 for i in range(20)), 20))
            self.assertEqual(sum_generic(CounterIter(20), stop_val=16), (1 + 4 + 7 + 10 + 13, 5))
        with self.assertRaisesRegex(ValueError, "boom"):
            sum_generic(CounterIter(10, fail_at=4))

    def test_cross_block_phi_and_loop_invariant_borrow(self):
        class Holder:
            def __init__(self, data):
                self.data = data

        def compute(holder, n, flag):
            acc = 0
            facc = 0.0
            i = 0
            # Local `holder` is loop-invariant and borrowed across branches.
            while i < n:
                d = holder.data
                if (i & 1) == 0:
                    v = d[i % len(d)]
                    acc += v
                    facc += v * 0.5
                else:
                    v = d[(i + 1) % len(d)]
                    acc += v * 2 if flag else v
                    facc -= 0.25
                i += 1
            return acc, facc

        h = Holder([3, 7, 11, 13, 17])
        ref_t = compute(h, 50, True)
        ref_f = compute(h, 50, False)
        for _ in range(200):
            self.assertEqual(compute(h, 50, True), ref_t)
            self.assertEqual(compute(h, 50, False), ref_f)


class TestLever6GCCardCoalescingAndScratch(unittest.TestCase):
    def test_sparse_and_contiguous_dirty_cards_and_gen_promotions(self):
        class Marker:
            pass

        gc.collect()
        # Allocate a mix of old survivors and garbage with holes (free_map != NULL).
        survivors = []
        for i in range(2000):
            survivors.append({"i": i, "lst": [i]})
        # Punch holes across pages so mimalloc free_map is non-NULL.
        for i in range(0, len(survivors), 3):
            survivors[i] = None
        gc.collect(2)

        # Allocate young cycles into the freed slots (sparse + contiguous cards).
        weak_cycles = []
        for _ in range(400):
            m = Marker()
            a = [m]
            b = {"a": a}
            a.append(b)
            weak_cycles.append(weakref.ref(m))
        del m, a, b
        gc.collect(0)
        self.assertTrue(all(w() is None for w in weak_cycles))

        # Test gen1 scan when a page has gen0 dirty cards and zero gen1 objects.
        more_cycles = []
        for _ in range(300):
            m = Marker()
            x = {"m": m}
            x["self"] = x
            more_cycles.append(weakref.ref(m))
        del m, x
        gc.collect(1)
        self.assertTrue(all(w() is None for w in more_cycles))

    def test_reentrant_gc_collect_in_finalizer(self):
        events = []

        class ReentrantFin:
            def __del__(self):
                events.append("del_start")
                gc.collect(0)
                events.append("del_end")

        def make_reentrant_cycle():
            a = ReentrantFin()
            a.self = a
            return weakref.ref(a)

        gc.collect()
        r = make_reentrant_cycle()
        gc.collect()
        self.assertIsNone(r())
        self.assertEqual(events, ["del_start", "del_end"])

    def test_large_collection_scratch_release(self):
        # Exceed GC_SCRATCH_MAX_CAP (16384) to exercise oversize scratch release.
        gc.collect()
        big = [{"x": [i]} for i in range(20000)]
        gc.collect(2)
        self.assertEqual(len(big), 20000)
        big.clear()
        gc.collect(2)


class TestHeapqFastTupleCompare(unittest.TestCase):
    def test_numeric_2tuple_and_3tuple_heaps(self):
        items = [
            (3.5, 10), (1.0, 20), (1.0, 5), (-0.0, 2), (0, 1),
            (0.0, 3), (float("inf"), 0), (float("-inf"), 9),
            (2, 4.5), (2.0, 4),
        ]
        h = []
        for it in items:
            heapq.heappush(h, it)
        out = [heapq.heappop(h) for _ in range(len(items))]
        self.assertEqual(out, sorted(items))

        # 3-tuples (Dijkstra / priority queue pattern)
        h3 = []
        items3 = [(i % 7, i % 5, i) for i in range(300)]
        for it in items3:
            heapq.heappush(h3, it)
        out3 = [heapq.heappop(h3) for _ in range(len(items3))]
        self.assertEqual(out3, sorted(items3))

        # Mixed-length tuples
        hm = []
        mixed = [(1, 2, 3), (1, 2), (1,), (1, 2, 0), (0, 9, 9)]
        for it in mixed:
            heapq.heappush(hm, it)
        self.assertEqual([heapq.heappop(hm) for _ in range(len(mixed))], sorted(mixed))

    def test_scalar_and_heappushpop(self):
        h = []
        vals = [5, 1.5, -3, 0.0, -0.0, 100, 2.25]
        for v in vals:
            heapq.heappush(h, v)
        self.assertEqual(heapq.heappushpop(h, -10), -10)
        self.assertEqual(heapq.heappushpop(h, 4.0), -3)
        out = [heapq.heappop(h) for _ in range(len(h))]
        self.assertEqual(out, sorted([5, 1.5, 0.0, -0.0, 100, 2.25, 4.0]))

    def test_nan_and_large_ints_fallback(self):
        nan1 = float("nan")
        nan2 = float("nan")

        def py_heappush(heap, item):
            heap.append(item)
            pos = len(heap) - 1
            while pos > 0:
                parentpos = (pos - 1) >> 1
                if heap[pos] < heap[parentpos]:
                    heap[pos], heap[parentpos] = heap[parentpos], heap[pos]
                    pos = parentpos
                else:
                    break

        # Must match pure-Python tuple `<` semantics exactly (including NaN
        # barriers and identical-NaN tie-breaking).
        seq = [(1.0, 1), (nan1, 2), (nan1, 0), (nan2, 3), (0.5, 4), (0.25, 5)]
        hc = []
        hp = []
        for item in seq:
            heapq.heappush(hc, item)
            py_heappush(hp, item)
            self.assertEqual(len(hc), len(hp))
            for a, b in zip(hc, hp):
                self.assertEqual(a[1], b[1])
                self.assertEqual(math.isnan(a[0]), math.isnan(b[0]))
                if not math.isnan(a[0]):
                    self.assertEqual(a[0], b[0])
        self.assertEqual(heapq.heappop(hc), hp[0])

        # Large (>51-bit) ints must fall back cleanly to boxed int comparison.
        big = 1 << 80
        hb = []
        for x in (big + 5, big + 1, big - 2, big + 100, 0, -big):
            heapq.heappush(hb, (x, 1))
        self.assertEqual(
            [heapq.heappop(hb)[0] for _ in range(6)],
            [-big, 0, big - 2, big + 1, big + 5, big + 100],
        )

    def test_unorderable_payload_and_custom_lt_and_subclass(self):
        # Distinct numeric priorities never compare payload objects.
        h = []
        heapq.heappush(h, (2.0, {"b": 2}))
        heapq.heappush(h, (1.0, {"a": 1}))
        self.assertEqual(heapq.heappop(h), (1.0, {"a": 1}))

        # Tied numeric priorities with unorderable distinct dicts must raise TypeError.
        with self.assertRaises(TypeError):
            heapq.heappush(h, (2.0, {"c": 3}))

        # Tied numeric priorities with identical unorderable object succeed.
        same = {}
        h2 = [(1.0, same)]
        heapq.heappush(h2, (1.0, same))
        self.assertEqual(len(h2), 2)

        # Tuple subclass with custom __lt__ must NOT use exact-tuple fast path.
        class RevTuple(tuple):
            def __lt__(self, other):
                return tuple.__gt__(self, other)

        hr = []
        for x in (1, 5, 3, 2, 4):
            heapq.heappush(hr, RevTuple((x, 0)))
        self.assertEqual([heapq.heappop(hr)[0] for _ in range(5)], [5, 4, 3, 2, 1])

        # Mutation during comparison must still raise RuntimeError.
        hm = []

        class Mutator:
            def __lt__(self, other):
                hm.append((99, 99))
                return True

        hm.append((1.0, Mutator()))
        with self.assertRaises(RuntimeError):
            heapq.heappush(hm, (1.0, Mutator()))


if __name__ == "__main__":
    unittest.main()
