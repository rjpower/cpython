import gc
import math
import sys
import tracemalloc
import unittest
import weakref


class SoundnessAndParityTests(unittest.TestCase):
    # ---- Slot forwarding must not double-consume owned SSA temps ----

    def test_basic_iter_class_next_and_sumprod(self):
        class BasicIterClass:
            def __init__(self, n):
                self.n = n
                self.i = 0

            def __next__(self):
                res = self.i
                if res >= self.n:
                    raise StopIteration
                self.i = res + 1
                return res

            def __iter__(self):
                return self

        out = None
        for _ in range(200):
            out = list(BasicIterClass(32))
        self.assertEqual(len(out), 32)
        self.assertEqual(sum(out), 496)

        sp = None
        for _ in range(100):
            sp = math.sumprod(BasicIterClass(20), BasicIterClass(20))
        self.assertEqual(sp, sum(i * i for i in range(20)))

    # ---- Immediate finalizer and weakref draining inside inlined callees ----

    def test_inlined_slot_write_runs_finalizer_immediately(self):
        class Box:
            __slots__ = ("x", "flag")

        box = Box()
        box.flag = 0
        box.x = None
        frames = []

        class Old:
            def __del__(self):
                box.flag = 1
                frames.append(sys._getframe(1).f_code.co_name)

        def put(b):
            b.x = None
            return b.flag

        def caller(b):
            return put(b)

        for _ in range(4000):
            self.assertEqual(caller(box), 0)

        box.x = Old()
        self.assertEqual(caller(box), 1)
        self.assertEqual(box.flag, 1)
        self.assertEqual(frames, ["put"])

    def test_inlined_local_overwrite_runs_finalizer_immediately(self):
        state = {"flag": 0}
        frames = []

        class Old:
            def __del__(self):
                state["flag"] = 1
                frames.append(sys._getframe(1).f_code.co_name)

        def overwrite(src, st):
            x = src.pop()
            x = 1
            return st["flag"] + x

        def caller(src, st):
            return overwrite(src, st)

        for _ in range(4000):
            self.assertEqual(caller([0], state), 1)

        self.assertEqual(caller([Old()], state), 2)
        self.assertEqual(state["flag"], 1)
        self.assertEqual(frames, ["overwrite"])

    def test_inlined_weakref_callback_runs_immediately(self):
        class Target:
            pass

        class Box:
            __slots__ = ("x", "fired")

        box = Box()
        box.x = None
        box.fired = 0

        def on_dead(_ref):
            box.fired += 1

        def clear_slot(b):
            b.x = None
            return b.fired

        def caller(b):
            return clear_slot(b)

        for _ in range(4000):
            self.assertEqual(caller(box), 0)

        t = Target()
        ref = weakref.ref(t, on_dead)
        box.x = t
        del t
        self.assertEqual(caller(box), 1)
        self.assertIsNone(ref())

    def test_nested_inlined_callee_drains_before_outer_reads(self):
        class Box:
            __slots__ = ("x", "flag")

        box = Box()
        box.x = None
        box.flag = 0

        class Old:
            def __del__(self):
                box.flag = 7

        def inner(b):
            b.x = None
            return 0

        def outer(b):
            inner(b)
            return b.flag

        def driver(b):
            return outer(b)

        for _ in range(4000):
            self.assertEqual(driver(box), 0)

        box.x = Old()
        self.assertEqual(driver(box), 7)

    # ---- Sequential unpack order in Trace JIT ----

    def test_trace_unpack_closes_first_target_before_writing_second(self):
        events = []

        class Watch:
            def __del__(self):
                f = sys._getframe(1).f_locals
                events.append((f.get("a") == 1, f.get("b")))

        def unpack(rows):
            while rows:
                a, b = rows.pop()
            return a, b

        keep = object()
        rows = [(1, 22), (Watch(), 11)] + [(keep, 33)] * 4000
        self.assertEqual(unpack(rows), (1, 22))
        self.assertEqual(events, [(True, 11)])

    def test_trace_unpack_aliased_targets_refcnt_two(self):
        events = []

        class Watch:
            def __del__(self):
                f = sys._getframe(1).f_locals
                events.append((f.get("a"), f.get("b"), f.get("c")))

        def unpack3(rows):
            a = b = c = 0
            while rows:
                a, b, c = rows.pop()
            return a, b, c

        keep = object()
        w = Watch()
        rows = [(1, 2, 3), (w, w, 99)] + [(keep, keep, 7)] * 4000
        del w
        self.assertEqual(unpack3(rows), (1, 2, 3))
        self.assertEqual(events, [(1, 2, 99)])

    # ---- Temporary unpacked iterable closes before destination stores ----

    def test_unpack_and_unpack_star_close_source_before_destinations(self):
        seen = []

        class Row:
            def __iter__(self):
                return iter((1, 2))

            def __del__(self):
                d = sys._getframe(1).f_locals
                seen.append((d.get("a"), d.get("b")))

        def run(star):
            a = b = 0
            if star:
                a, *b = Row()
            else:
                a, b = Row()
            return a, b

        for _ in range(300):
            seen.clear()
            self.assertEqual(run(False), (1, 2))
            self.assertEqual(run(True), (1, [2]))
            self.assertEqual(seen, [(0, 0), (0, 0)])

    def test_unpack_source_del_precedes_old_destination_dels(self):
        order = []

        class Tag:
            def __init__(self, name):
                self.name = name

            def __del__(self):
                order.append(self.name)

        class DelList(list):
            def __del__(self):
                order.append("src_del")

        def run_once():
            a = Tag("old_a")
            b = Tag("old_b")
            a, b = DelList([10, 20])
            return a, b

        def run_star():
            a = Tag("old_a")
            b = Tag("old_b")
            a, *b = DelList([10, 20, 30])
            return a, b

        for _ in range(300):
            order.clear()
            self.assertEqual(run_once(), (10, 20))
            self.assertEqual(order, ["src_del", "old_a", "old_b"])

            order.clear()
            self.assertEqual(run_star(), (10, [20, 30]))
            self.assertEqual(order, ["src_del", "old_a", "old_b"])

    def test_compact_wide_unpack_closes_source_before_destinations(self):
        seen = []

        class WideRow:
            def __iter__(self):
                return iter(range(10, 20))

            def __del__(self):
                d = sys._getframe(1).f_locals
                seen.append((d.get("a"), d.get("j")))

        def run_wide():
            a = b = c = d = e = f = g = h = i = j = -1
            a, b, c, d, e, f, g, h, i, j = WideRow()
            return a + j

        for _ in range(300):
            seen.clear()
            self.assertEqual(run_wide(), 29)
            self.assertEqual(seen, [(-1, -1)])

    # ---- Method tuple-2 fast-return unpack order ----

    def test_method_tuple2_fast_return_unpack_order(self):
        events = []

        class Watch:
            def __del__(self):
                f = sys._getframe(1).f_locals
                events.append((f.get("a"), f.get("b")))

        def make_pair(n):
            # Recursive self-call keeps make_pair out of the inliner while
            # remaining eligible for the Method tuple-2 fast-return path.
            if n < 0:
                return make_pair(n + 1)
            return (n, n + 100)

        def caller(n, src, first_b):
            a = src.pop()
            b = first_b
            a, b = make_pair(n)
            return a, b

        for i in range(4000):
            self.assertEqual(caller(i, [i], i), (i, i + 100))

        events.clear()
        self.assertEqual(caller(1, [Watch()], 11), (1, 101))
        self.assertEqual(events, [(1, 11)])

    # ---- Complex NaN vs int comparison does not leak heap floats ----

    def test_complex_nan_eq_int_no_float_leak(self):
        c = complex(float("nan"), 0.0)
        big = 1 << 100

        def check_loop(n):
            for _ in range(n):
                if (c == 1) or not (c != 1) or (c == big):
                    return False
            return True

        # Warm up past JIT compilation thresholds before measuring allocations.
        self.assertTrue(check_loop(4000))

        gc.collect()
        was_tracing = tracemalloc.is_tracing()
        if not was_tracing:
            tracemalloc.start()
        try:
            snap1 = tracemalloc.take_snapshot()
            self.assertTrue(check_loop(5000))
            gc.collect()
            snap2 = tracemalloc.take_snapshot()
        finally:
            if not was_tracing:
                tracemalloc.stop()

        diff = snap2.compare_to(snap1, "lineno")
        total_delta = sum(stat.size_diff for stat in diff if stat.size_diff > 0)
        # 15,000 leaked 24-byte PyFloatObjects would exceed 360 KB.
        self.assertLess(total_delta, 16384)

    # ---- Constant NaN across trace exits / fast-links ----

    def test_constant_nan_across_trace_exits(self):
        # Carry a constant NaN in a float local across a trace exit boundary
        # (fast-link / deopt) and verify every returned NaN is well-formed.
        def loop_carrying_const_nan(n, stop_at):
            nan_val = float("nan")
            acc = 0.0
            i = 0
            while i < n:
                acc = acc + 1.0
                if i == stop_at:
                    return nan_val, acc
                i += 1
            return acc, acc

        seen = []
        for _ in range(500):
            v, acc = loop_carrying_const_nan(100, 80)
            self.assertTrue(math.isnan(v))
            self.assertNotEqual(v, v)
            self.assertEqual(acc, 81.0)
            seen.append(v)
        self.assertEqual(len(seen), 500)
        self.assertTrue(all(math.isnan(x) for x in seen))


if __name__ == "__main__":
    unittest.main()
