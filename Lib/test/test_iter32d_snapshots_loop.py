import gc
import math
import sys
import unittest
import weakref


class TrackedObj:
    """Heap object with weakref + arithmetic hooks to stress guard deopt snapshots."""

    def __init__(self, value, boom=False, inspect_frame=False, log=None):
        self.value = value
        self.boom = boom
        self.inspect_frame = inspect_frame
        self.log = log

    def __mul__(self, other):
        if self.inspect_frame:
            f = sys._getframe(1)
            self.log.append(dict(f.f_locals))
            gc.collect()
        if self.boom:
            raise ValueError(f"mul boom {self.value}")
        return TrackedObj(
            self.value * other,
            inspect_frame=self.inspect_frame,
            log=self.log,
        )

    def __radd__(self, other):
        if self.inspect_frame:
            f = sys._getframe(1)
            self.log.append(dict(f.f_locals))
            gc.collect()
        if self.boom:
            raise RuntimeError(f"radd boom {self.value}")
        return other + self.value

    def __add__(self, other):
        if self.boom:
            raise RuntimeError(f"add boom {self.value}")
        return self.value + other


class SlotPoint:
    __slots__ = ("x", "y")

    def __init__(self, x, y):
        self.x = x
        self.y = y


class PolyPoint:
    def __init__(self, x, y):
        self.x = x
        self.y = y


class CustomBool:
    def __init__(self, val, boom=False):
        self.val = val
        self.boom = boom

    def __bool__(self):
        if self.boom:
            raise KeyError("bool boom")
        return bool(self.val)


class TestMethodJitGuardSnapshots(unittest.TestCase):
    """Phase-1 Method-JIT guard deopt snapshots (B1+L1) soundness tests."""

    def test_float_loop_guard_deopt_at_every_stage(self):
        def f_float(a):
            s = 0.0
            for i in range(len(a)):
                s += a[i] * 2.0
            return s

        base = [float(i) for i in range(128)]
        expected = sum(x * 2.0 for x in base)
        for _ in range(80):
            self.assertEqual(f_float(base), expected)

        # 1. Fail FloatOperands guard on a[i] * 2.0 with custom heap object,
        #    inspect caller f_locals, and trigger GC mid-expression.
        log = []
        tok = TrackedObj(5.0, inspect_frame=True, log=log)
        wref = weakref.ref(tok)
        mixed = list(base[:20]) + [tok] + list(base[21:40])
        res = f_float(mixed)
        self.assertEqual(res, sum(x * 2.0 for x in base[:20]) + 10.0
                         + sum(x * 2.0 for x in base[21:40]))
        self.assertTrue(len(log) >= 1)
        self.assertEqual(log[0]["i"], 20)
        self.assertEqual(log[0]["s"], sum(x * 2.0 for x in base[:20]))
        del tok, mixed, log
        gc.collect()
        self.assertIsNone(wref())

        # 2. Fail FloatWord NaN guard on product (inf * 0.0 / nan * 2.0)
        with_nan = [1.0, 2.0, float("nan"), 4.0]
        self.assertTrue(math.isnan(f_float(with_nan)))

        # 3. Fail FloatWord NaN guard on sum (inf + (-inf))
        with_inf = [1.0, float("inf"), float("-inf"), 3.0]
        self.assertTrue(math.isnan(f_float(with_inf)))

        # 4. Fail mid-expression with exception and inspect traceback f_locals
        boom = TrackedObj(7.0, boom=True)
        bwref = weakref.ref(boom)
        bad = [1.0, 2.0, 3.0, boom, 5.0]
        caught = False
        try:
            f_float(bad)
        except ValueError as exc:
            caught = True
            tb = exc.__traceback__
            while tb is not None:
                if tb.tb_frame.f_code.co_name == "f_float":
                    break
                tb = tb.tb_next
            self.assertIsNotNone(tb)
            self.assertEqual(tb.tb_frame.f_locals["i"], 3)
            self.assertEqual(tb.tb_frame.f_locals["s"], 12.0)
            del tb
        self.assertTrue(caught)
        del boom, bad
        gc.collect()
        self.assertIsNone(bwref())

    def test_slots_loop_guard_deopt_and_refcounts(self):
        def f_slots(pts):
            t = 0.0
            for p in pts:
                t += p.x * p.y
            return t

        pts = [SlotPoint(float(i), float(i + 1)) for i in range(128)]
        expected = sum(float(i) * float(i + 1) for i in range(128))
        for _ in range(80):
            self.assertEqual(f_slots(pts), expected)

        # 1. Fail type guard on p with PolyPoint holding TrackedObj
        log = []
        tok = TrackedObj(3.0, inspect_frame=True, log=log)
        wref = weakref.ref(tok)
        mixed = pts[:10] + [PolyPoint(tok, 4.0)] + pts[11:20]
        res = f_slots(mixed)
        exp = (sum(float(i) * float(i + 1) for i in range(10))
               + 12.0
               + sum(float(i) * float(i + 1) for i in range(11, 20)))
        self.assertEqual(res, exp)
        self.assertEqual(len(log), 2)  # __mul__ and __radd__
        del tok, mixed, log
        gc.collect()
        self.assertIsNone(wref())

        # 2. Fail missing-slot AttributeError mid-expression
        incomplete = SlotPoint.__new__(SlotPoint)
        incomplete.x = 2.5
        # incomplete.y is unbound -> guard fails after temp for p.x is deferred
        with self.assertRaises(AttributeError):
            f_slots(pts[:5] + [incomplete])

        # 3. Fail FloatWord NaN after both p.x and p.y are deferred
        nan_pts = pts[:5] + [SlotPoint(float("nan"), 2.0)] + pts[6:10]
        self.assertTrue(math.isnan(f_slots(nan_pts)))

    def test_int_bitwise_and_overflow_deopt_snapshots(self):
        def f_bit(n, start=0):
            t = start
            for i in range(n):
                t += i & 7
            return t

        expected = sum(i & 7 for i in range(200))
        for _ in range(80):
            self.assertEqual(f_bit(200), expected)

        # Trigger AddChecked int51 overflow mid-loop while temps are deferred
        near_max = (1 << 50) - 50
        self.assertEqual(f_bit(200, near_max), near_max + expected)

        # Trigger negative int51 underflow / boxed start
        big_neg = -(1 << 55)
        self.assertEqual(f_bit(200, big_neg), big_neg + expected)

    def test_multi_temp_deferred_expression_gc_stress(self):
        def f_expr(a, b, c, d):
            s = 0.0
            for i in range(len(a)):
                s += (a[i] * b[i]) + (c[i] * d[i])
            return s

        n = 64
        a = [float(i) for i in range(n)]
        b = [float(i + 1) for i in range(n)]
        c = [float(i + 2) for i in range(n)]
        d = [float(i + 3) for i in range(n)]
        exp = sum((a[i] * b[i]) + (c[i] * d[i]) for i in range(n))
        for _ in range(80):
            self.assertEqual(f_expr(a, b, c, d), exp)

        # Repeatedly fail on different positions (a, b, c, d) with heap objects
        # and verify zero leaks via weakrefs under GC stress.
        wrefs = []
        for idx in (0, 7, 31, 63):
            log = []
            obj = TrackedObj(2.0, inspect_frame=True, log=log)
            wrefs.append(weakref.ref(obj))
            c2 = list(c)
            c2[idx] = obj
            got = f_expr(a, b, c2, d)
            want = sum((a[i] * b[i]) + ((2.0 if i == idx else c[i]) * d[i])
                       for i in range(n))
            self.assertEqual(got, want)
            self.assertTrue(len(log) >= 1)
            self.assertEqual(log[0]["i"], idx)
            del obj, c2, log
        gc.collect()
        for wr in wrefs:
            self.assertIsNone(wr())

    def test_owned_temp_deferred_then_guard_fails(self):
        def f_owned(xs):
            out = 0
            for x in xs:
                # Fresh heap object in temp slot before subsequent guard
                pair = (x, x + 1)
                out += pair[0] + pair[1]
            return out

        xs = list(range(100))
        exp = sum(2 * x + 1 for x in xs)
        for _ in range(80):
            self.assertEqual(f_owned(xs), exp)

        # Fail guard on `pair[0] + pair[1]` with a non-int / booming object
        boom = TrackedObj(5, boom=True)
        wref = weakref.ref(boom)
        with self.assertRaises(RuntimeError):
            f_owned([1, 2, boom, 4])
        del boom
        gc.collect()
        self.assertIsNone(wref())


class TestForIterRangeOptimization(unittest.TestCase):
    """Uncounted ForIter.Range lowering and int51/boxed transitions (L2)."""

    def test_range_positive_negative_step_and_empty(self):
        def run_range(start, stop, step):
            acc = 0
            cnt = 0
            for i in range(start, stop, step):
                acc += i
                cnt += 1
            return acc, cnt

        for _ in range(80):
            self.assertEqual(run_range(0, 100, 1), (4950, 100))
            self.assertEqual(run_range(100, 0, -1), (5050, 100))
            self.assertEqual(run_range(0, 100, 7), (sum(range(0, 100, 7)), 15))
            self.assertEqual(run_range(100, 0, -7), (sum(range(100, 0, -7)), 15))
            self.assertEqual(run_range(10, 10, 1), (0, 0))
            self.assertEqual(run_range(10, 0, 1), (0, 0))
            self.assertEqual(run_range(0, 10, -1), (0, 0))

    def test_range_large_int51_transitions_no_leak(self):
        def sum_range(start, stop, step):
            total = 0
            for i in range(start, stop, step):
                total += i
            return total

        # Warm up on inline int51 ranges first so ForIter.Range specializes
        for _ in range(100):
            self.assertEqual(sum_range(0, 50, 1), 1225)

        # Strictly >51-bit positive range
        hi = 1 << 55
        self.assertEqual(sum_range(hi, hi + 20, 1), sum(range(hi, hi + 20, 1)))

        # Strictly < -2^50 negative range
        lo = -(1 << 55)
        self.assertEqual(sum_range(lo, lo + 20, 1), sum(range(lo, lo + 20, 1)))

        # Cross upward from inline int51 into boxed >51-bit
        edge_pos = (1 << 50) - 5
        self.assertEqual(
            sum_range(edge_pos, edge_pos + 12, 1),
            sum(range(edge_pos, edge_pos + 12, 1)),
        )

        # Cross downward from boxed >51-bit back into inline int51!
        # Critical ownership test: old boxed `i` MUST be closed when returning
        # to inline int51 values.
        self.assertEqual(
            sum_range(1 << 55, -1, -(1 << 54)),
            (1 << 55) + (1 << 54) + 0,
        )
        self.assertEqual(
            sum_range((1 << 50) + 5, (1 << 50) - 10, -1),
            sum(range((1 << 50) + 5, (1 << 50) - 10, -1)),
        )

    def test_range_break_return_exception_and_rebind(self):
        def with_control_flow(n, mode):
            s = 0
            for i in range(n):
                if mode == "break" and i == 17:
                    break
                if mode == "return" and i == 19:
                    return s + i
                if mode == "raise" and i == 23:
                    raise ZeroDivisionError(i)
                s += i
            return s

        for _ in range(80):
            self.assertEqual(with_control_flow(50, "normal"), 1225)
        self.assertEqual(with_control_flow(50, "break"), sum(range(17)))
        self.assertEqual(with_control_flow(50, "return"), sum(range(20)))
        with self.assertRaises(ZeroDivisionError):
            with_control_flow(50, "raise")

        # Rebinding loop variable `i` to a tracked heap object inside loop body
        # must NOT leak when the next ForIter.Range overwrites `i`.
        wrefs = []

        def rebind_loop(n):
            acc = 0
            for i in range(n):
                acc += i
                obj = TrackedObj(i)
                wrefs.append(weakref.ref(obj))
                i = obj
                del obj
            return acc

        for _ in range(40):
            wrefs.clear()
            self.assertEqual(rebind_loop(30), 435)
            gc.collect()
            for wr in wrefs:
                self.assertIsNone(wr())

    def test_range_polymorphic_iter_fallback(self):
        def sum_any(seq):
            s = 0
            for x in seq:
                s += x
            return s

        for _ in range(100):
            self.assertEqual(sum_any(range(50)), 1225)
        # Switch to list, tuple, and generator at the same ForIter site
        self.assertEqual(sum_any([1, 2, 3, 4, 5]), 15)
        self.assertEqual(sum_any((10, 20, 30)), 60)
        self.assertEqual(sum_any(x * 2 for x in range(10)), 90)


class TestEqBoolZeroFusion(unittest.TestCase):
    """Eq(bool, 0) / Ne(bool, 0/1) / SameBool guard & branch polarity tests (L2)."""

    def test_not_int_compare_polarity(self):
        def count_not_lt(xs, limit):
            c = 0
            for x in xs:
                if not (x < limit):
                    c += 1
            return c

        def count_double_not_le(xs, limit):
            c = 0
            for x in xs:
                if not (not (x <= limit)):
                    c += 1
            return c

        xs = list(range(-20, 40))
        for _ in range(80):
            self.assertEqual(count_not_lt(xs, 10), 30)
            self.assertEqual(count_double_not_le(xs, 10), 31)

    def test_not_float_compare_nan_polarity(self):
        def count_not_lt_f(xs, limit):
            c = 0
            for x in xs:
                if not (x < limit):
                    c += 1
            return c

        def count_not_le_f(xs, limit):
            c = 0
            for x in xs:
                if not (x <= limit):
                    c += 1
            return c

        def count_not_eq_f(xs, target):
            c = 0
            for x in xs:
                if not (x == target):
                    c += 1
            return c

        warm = [float(i) for i in range(-10, 20)]
        for _ in range(80):
            self.assertEqual(count_not_lt_f(warm, 5.0), 15)
            self.assertEqual(count_not_le_f(warm, 5.0), 14)
            self.assertEqual(count_not_eq_f(warm, 5.0), 29)

        # NaN MUST satisfy `not (nan < x)`, `not (nan <= x)`, and `not (nan == x)`!
        with_nan = [1.0, float("nan"), 5.0, -0.0, 0.0, float("inf"), float("-inf")]
        self.assertEqual(
            count_not_lt_f(with_nan, 5.0),
            sum(1 for x in with_nan if not (x < 5.0)),
        )
        self.assertEqual(
            count_not_le_f(with_nan, 5.0),
            sum(1 for x in with_nan if not (x <= 5.0)),
        )
        self.assertEqual(
            count_not_eq_f(with_nan, 0.0),
            sum(1 for x in with_nan if not (x == 0.0)),
        )
        self.assertEqual(
            count_not_lt_f(with_nan, float("nan")),
            len(with_nan),
        )

    def test_if_not_flag_truthy_falsy_and_custom_bool(self):
        def count_falsy(items):
            n = 0
            for x in items:
                if not x:
                    n += 1
            return n

        bools = [True, False] * 40
        for _ in range(80):
            self.assertEqual(count_falsy(bools), 40)

        mixed = [0, 1, 0.0, -0.0, 1.5, "", "a", [], [1], None, False, True,
                 CustomBool(0), CustomBool(1)]
        self.assertEqual(count_falsy(mixed), 8)

        with self.assertRaises(KeyError):
            count_falsy([True, False, CustomBool(0, boom=True), True])

    def test_int_outside_inline_exact_boundaries(self):
        # Exercises `val.IntOutsideInline` + `arith.Eq(outside, 0)` fusion
        # right at the exact 51-bit signed inline-int boundary.
        min_inline = -(1 << 50)
        max_inline = (1 << 50) - 1

        def collect_range(start, stop, step):
            out = []
            for i in range(start, stop, step):
                out.append(i)
            return out

        for _ in range(80):
            self.assertEqual(collect_range(0, 10, 1), list(range(0, 10, 1)))

        self.assertEqual(
            collect_range(max_inline - 2, max_inline + 3, 1),
            [max_inline - 2, max_inline - 1, max_inline, max_inline + 1, max_inline + 2],
        )
        self.assertEqual(
            collect_range(min_inline + 2, min_inline - 3, -1),
            [min_inline + 2, min_inline + 1, min_inline, min_inline - 1, min_inline - 2],
        )

    def test_snap_midblock_guard_polymorphic_bound_method_no_refleak(self):
        # Regression test: snap.c known-zero dataflow must meet mid-block guard
        # departure state rather than block-end state; otherwise a polymorphic
        # PIC guard arm taking a guard exit while temp slot holds an owned bound
        # method wrongly treats the slot as known-zero and skips own.Close().
        class A:
            def f(self, x):
                return x + 1

        class B:
            def f(self, x):
                return x + 2

        def loop(fs, n):
            s = 0
            for i in range(n):
                s = fs[i & 1](s)
            return s

        a, b = A(), B()
        fs = [a.f, b.f]
        fs[0](0), fs[1](0)
        before = (sys.getrefcount(a), sys.getrefcount(b),
                  sys.getrefcount(A.f), sys.getrefcount(B.f),
                  sys.getrefcount(fs[0]), sys.getrefcount(fs[1]))
        self.assertEqual(loop(fs, 500), 750)
        self.assertEqual(loop(fs, 500), 750)
        after = (sys.getrefcount(a), sys.getrefcount(b),
                 sys.getrefcount(A.f), sys.getrefcount(B.f),
                 sys.getrefcount(fs[0]), sys.getrefcount(fs[1]))
        self.assertEqual(after, before)


if __name__ == "__main__":
    unittest.main()
