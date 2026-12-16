"""Tests for Track 28D-Codegen x86-64 Method-JIT codegen optimizations:
- Fused compare+branch, compare+guard, and compare+SameBool (int, float, NaN)
- LHS-constant integer comparison folding (0 < x, c <= x, etc.)
- Pinned Py_OWNED_MASK register & constant-folded RC ops (mortal vs immortal)
- Compact RIP-relative float-bias / int-base box/unbox and fact-aware FloatOperands
- Expanded cross-block carries (MJ_MAX_CARRY=8, MJ_MAX_PHI_PREDS=6) across own.Close
- Pinned-local + carry deopt, exception unwind, and finalizer disturbance
"""

import gc
import math
import sys
import unittest


class TrackedItem:
    alive = 0
    closed = 0

    def __init__(self, val):
        self.val = val
        TrackedItem.alive += 1

    def __del__(self):
        TrackedItem.alive -= 1
        TrackedItem.closed += 1


class Vec3Slots:
    __slots__ = ("x", "y", "z")

    def __init__(self, x, y, z):
        self.x = x
        self.y = y
        self.z = z

    def scale(self, s):
        return Vec3Slots(self.x * s, self.y * s, self.z * s)

    def add(self, o):
        return Vec3Slots(self.x + o.x, self.y + o.y, self.z + o.z)

    def dot(self, o):
        return self.x * o.x + self.y * o.y + self.z * o.z


class CustomFloatRHS:
    def __init__(self, v):
        self.v = v

    def __radd__(self, other):
        return ("radd", other, self.v)

    def __add__(self, other):
        return ("add", self.v, other)


class TestFusedCompareBranch(unittest.TestCase):
    def test_float_all_ops_and_nan_unordered(self):
        """Exercise all 6 float comparisons and their negations on ordered,
        equal, signed-zero, inf, and NaN values across true & false arms."""
        def cmp_lt(a, b):
            if a < b:
                return 1
            return 0

        def cmp_le(a, b):
            if a <= b:
                return 1
            return 0

        def cmp_gt(a, b):
            if a > b:
                return 1
            return 0

        def cmp_ge(a, b):
            if a >= b:
                return 1
            return 0

        def cmp_eq(a, b):
            if a == b:
                return 1
            return 0

        def cmp_ne(a, b):
            if a != b:
                return 1
            return 0

        def cmp_not_lt(a, b):
            if not (a < b):
                return 1
            return 0

        def cmp_not_le(a, b):
            if not (a <= b):
                return 1
            return 0

        def cmp_not_gt(a, b):
            if not (a > b):
                return 1
            return 0

        def cmp_not_ge(a, b):
            if not (a >= b):
                return 1
            return 0

        def cmp_not_eq(a, b):
            if not (a == b):
                return 1
            return 0

        def cmp_not_ne(a, b):
            if not (a != b):
                return 1
            return 0

        def cmp_chain(lo, x, hi):
            if lo < x < hi:
                return 1
            return 0

        nan = float("nan")
        nnan = -float("nan")
        inf = float("inf")
        ninf = float("-inf")
        vals = [ninf, -10.5, -0.0, 0.0, 1e-308, 1.5, 10.5, inf, nan, nnan]

        # Warm up on ordered floats to compile specialized float-compare code
        for _ in range(1200):
            cmp_lt(1.0, 2.0)
            cmp_lt(2.0, 1.0)
            cmp_le(1.0, 1.0)
            cmp_le(2.0, 1.0)
            cmp_gt(2.0, 1.0)
            cmp_gt(1.0, 2.0)
            cmp_ge(1.0, 1.0)
            cmp_ge(1.0, 2.0)
            cmp_eq(1.0, 1.0)
            cmp_eq(1.0, 2.0)
            cmp_ne(1.0, 2.0)
            cmp_ne(1.0, 1.0)
            cmp_not_lt(1.0, 2.0)
            cmp_not_le(1.0, 2.0)
            cmp_not_gt(2.0, 1.0)
            cmp_not_ge(2.0, 1.0)
            cmp_not_eq(1.0, 1.0)
            cmp_not_ne(1.0, 2.0)
            cmp_chain(0.0, 1.5, 5.0)
            cmp_chain(0.0, 6.0, 5.0)

        # Exhaustive matrix including NaN on LHS, RHS, and both sides
        for a in vals:
            for b in vals:
                is_nan = math.isnan(a) or math.isnan(b)
                exp_lt = 0 if is_nan else int(a < b)
                exp_le = 0 if is_nan else int(a <= b)
                exp_gt = 0 if is_nan else int(a > b)
                exp_ge = 0 if is_nan else int(a >= b)
                exp_eq = 0 if is_nan else int(a == b)
                exp_ne = 1 if is_nan else int(a != b)

                self.assertEqual(cmp_lt(a, b), exp_lt, (a, b))
                self.assertEqual(cmp_le(a, b), exp_le, (a, b))
                self.assertEqual(cmp_gt(a, b), exp_gt, (a, b))
                self.assertEqual(cmp_ge(a, b), exp_ge, (a, b))
                self.assertEqual(cmp_eq(a, b), exp_eq, (a, b))
                self.assertEqual(cmp_ne(a, b), exp_ne, (a, b))

                self.assertEqual(cmp_not_lt(a, b), 1 - exp_lt, (a, b))
                self.assertEqual(cmp_not_le(a, b), 1 - exp_le, (a, b))
                self.assertEqual(cmp_not_gt(a, b), 1 - exp_gt, (a, b))
                self.assertEqual(cmp_not_ge(a, b), 1 - exp_ge, (a, b))
                self.assertEqual(cmp_not_eq(a, b), 1 - exp_eq, (a, b))
                self.assertEqual(cmp_not_ne(a, b), 1 - exp_ne, (a, b))

        self.assertEqual(cmp_chain(0.0, nan, 5.0), 0)
        self.assertEqual(cmp_chain(nan, 1.0, 5.0), 0)
        self.assertEqual(cmp_chain(0.0, 1.0, nan), 0)
        self.assertEqual(cmp_chain(0.0, 0.0, 5.0), 0)
        self.assertEqual(cmp_chain(0.0, 2.5, 5.0), 1)
        self.assertEqual(cmp_chain(0.0, 5.0, 5.0), 0)

    def test_int_lhs_const_and_bitwise_fused_branches(self):
        def classify_int(x):
            acc = 0
            if 0 < x:
                acc += 1
            if 0 <= x:
                acc += 2
            if 0 == x:
                acc += 4
            if 0 != x:
                acc += 8
            if 5 < x:
                acc += 16
            if 5 <= x:
                acc += 32
            if -3 < x:
                acc += 64
            if -3 <= x:
                acc += 128
            if (x & 1) == 0:
                acc += 256
            if (x & 0x200) != 0:
                acc += 512
            return acc

        for _ in range(1200):
            classify_int(3)
            classify_int(-5)

        test_vals = [
            -(1 << 50), -1024, -4, -3, -2, -1, 0, 1, 2, 4, 5, 6,
            0x200, 0x201, (1 << 50) - 1, (1 << 65), -(1 << 65),
        ]
        for x in test_vals:
            expected = (
                (1 if 0 < x else 0)
                + (2 if 0 <= x else 0)
                + (4 if 0 == x else 0)
                + (8 if 0 != x else 0)
                + (16 if 5 < x else 0)
                + (32 if 5 <= x else 0)
                + (64 if -3 < x else 0)
                + (128 if -3 <= x else 0)
                + (256 if (x & 1) == 0 else 0)
                + (512 if (x & 0x200) != 0 else 0)
            )
            self.assertEqual(classify_int(x), expected, f"x={x}")

    def test_mixed_int_float_compare_and_ops(self):
        def mix_loop(xs, ys):
            total = 0.0
            hits = 0
            for i in range(len(xs)):
                a = xs[i]
                b = ys[i]
                s = a + b
                p = a * b
                if s > 0.0 and p <= 100.0:
                    hits += 1
                    total += s + p * 0.5
            return hits, total

        xs = [1.5, 2, 3.0, -4, 0, 5.5, 6, 7.25] * 20
        ys = [2.0, 3.5, 4, 1.5, 2.5, 2, 3.0, 0.5] * 20
        expected_hits = 0
        expected_total = 0.0
        for a, b in zip(xs, ys):
            s = a + b
            p = a * b
            if s > 0.0 and p <= 100.0:
                expected_hits += 1
                expected_total += s + p * 0.5

        for _ in range(40):
            h, t = mix_loop(xs, ys)
            self.assertEqual(h, expected_hits)
            self.assertAlmostEqual(t, expected_total, places=9)

        # Now feed NaN and custom objects to trigger guard deopts cleanly
        h_nan, _ = mix_loop([float("nan"), 1.0], [1.0, float("nan")])
        self.assertEqual(h_nan, 0)

    def test_float_operands_specializations_and_fallback(self):
        def add_const_f(x):
            return x + 1.5

        def radd_const_f(x):
            return 1.5 + x

        def add_const_i_to_f(x):
            return 2 + x

        def mul_chain(a, b, c):
            # After a * b produces a known INLINE_FLOAT, the next ops test
            # FloatOperands(known_float, unknown) and FloatOperands(known_float, known_float).
            t1 = a * b
            t2 = t1 + c
            t3 = t2 * 0.5
            return t1 + t3

        for _ in range(1200):
            self.assertEqual(add_const_f(2.5), 4.0)
            self.assertEqual(radd_const_f(2.5), 4.0)
            self.assertEqual(add_const_i_to_f(2.5), 4.5)
            self.assertEqual(mul_chain(2.0, 3.0, 4.0), 11.0)

        # Mixed int -> float, NaN production (inf - inf), and custom __radd__/__add__
        self.assertEqual(add_const_f(3), 4.5)
        self.assertEqual(radd_const_f(3), 4.5)
        self.assertEqual(add_const_i_to_f(3), 5)
        self.assertEqual(mul_chain(2.0, 3, 4), 11.0)
        self.assertEqual(mul_chain(2, 3.0, 4.0), 11.0)
        self.assertTrue(math.isnan(add_const_f(float("nan"))))
        self.assertTrue(math.isnan(radd_const_f(float("nan"))))
        self.assertTrue(math.isnan(mul_chain(float("inf"), 0.0, 1.0)))
        self.assertEqual(radd_const_f(CustomFloatRHS(9)), ("radd", 1.5, 9))
        self.assertEqual(add_const_f(CustomFloatRHS(9)), ("add", 9, 1.5))
        with self.assertRaises(TypeError):
            add_const_f("bad")


class TestPinnedOwnedMaskAndRefcounting(unittest.TestCase):
    def test_many_rc_ops_mortal_and_immortal_parity(self):
        """Trigger pinned Py_OWNED_MASK register (>= 12 hot own.Dup/own.Close)
        and verify exact refcounting across mortal, immortal, inline float/int,
        bigint, NaN, tuple, and str values."""
        def rc_heavy(items):
            # Many attribute reads & local reassignments -> >30 hot own.Dup/own.Close ops
            out = []
            for obj in items:
                a = obj
                b = a
                c = b
                d = c
                e = d
                f = e
                g = f
                h = g
                pair = (a, b)
                p0 = pair[0]
                p1 = pair[1]
                if p0 is p1 and h is not None:
                    out.append(p0)
                else:
                    out.append(None)
                a = None
                b = True
                c = False
                d = 0.0
                e = -0.0
                f = 12345
                g = "short_ascii"
                h = float("nan")
            return out

        TrackedItem.alive = 0
        TrackedItem.closed = 0
        gc.collect()

        for round_i in range(60):
            mortal = [TrackedItem(i) for i in range(12)]
            mixed = [
                mortal[0], None, True, False, 0, -1, 1 << 64,
                0.0, -0.0, 3.14159, float("inf"), float("nan"),
                "hello", f"dyn_{round_i}", (1, 2), mortal[1],
            ] + mortal[2:]
            res = rc_heavy(mixed)
            self.assertEqual(len(res), len(mixed))
            self.assertIs(res[0], mortal[0])
            self.assertIsNone(res[1])
            self.assertIs(res[2], True)
            self.assertIs(res[3], False)
            self.assertEqual(res[6], 1 << 64)
            self.assertTrue(math.isnan(res[11]))
            del res, mixed, mortal

        gc.collect()
        self.assertEqual(TrackedItem.alive, 0)
        self.assertEqual(TrackedItem.closed, 60 * 12)

    def test_vec3_hot_kernel_and_refcount_cleanup(self):
        """Exercise Vec3-style float math + RC heavy function (mini _trace_ray)."""
        def mini_trace(origin, direction, n_iters):
            acc = Vec3Slots(0.0, 0.0, 0.0)
            best = 1e30
            for i in range(n_iters):
                s = 0.1 + (i & 7) * 0.05
                p = origin.add(direction.scale(s))
                d = p.dot(direction)
                if 0.0 < d < best:
                    best = d
                    acc = acc.add(p.scale(0.25))
                elif d <= 0.0:
                    acc = acc.add(p.scale(-0.1))
            return best, acc.x, acc.y, acc.z

        o = Vec3Slots(0.5, 1.25, -0.75)
        d = Vec3Slots(0.25, -0.5, 0.8)
        ref = mini_trace(o, d, 10)
        for _ in range(150):
            got = mini_trace(o, d, 10)
            for a, b in zip(ref, got):
                self.assertAlmostEqual(a, b, places=12)

        # Also test with NaN component
        d_nan = Vec3Slots(float("nan"), 0.5, 0.5)
        best_nan, x_nan, y_nan, z_nan = mini_trace(o, d_nan, 5)
        self.assertEqual(best_nan, 1e30)
        self.assertEqual((x_nan, y_nan, z_nan), (0.0, 0.0, 0.0))


class TestExpandedCarriesAndDeopt(unittest.TestCase):
    def test_six_pred_phi_and_eight_live_carries(self):
        """Exercise MJ_MAX_PHI_PREDS=6 and MJ_MAX_CARRY=8 across branches and
        loops with both unboxed floats and ints crossing own.Close."""
        def multi_arm_loop(ops):
            v0, v1, v2, v3 = 1.0, 2.0, 3.0, 4.0
            v4, v5, v6, v7 = 5.0, 6.0, 7.0, 8.0
            for op in ops:
                # Temporary mortal object closed inside the loop body
                tmp = TrackedItem(op)
                tag = tmp.val
                if tag == 0:
                    v0 = v0 + 0.5
                    v4 = v4 * 1.01
                elif tag == 1:
                    v1 = v1 + 0.25
                    v5 = v5 * 0.99
                elif tag == 2:
                    v2 = v2 - 0.125
                    v6 = v6 + 0.5
                elif tag == 3:
                    v3 = v3 + 0.75
                    v7 = v7 - 0.25
                elif tag == 4:
                    v0, v1 = v1, v0 + 0.1
                else:
                    v2, v3 = v3, v2 + 0.2
            return v0 + v1 + v2 + v3 + v4 + v5 + v6 + v7

        TrackedItem.alive = 0
        ops = [0, 1, 2, 3, 4, 5, 2, 0, 3, 1, 5, 4] * 10
        expected = None
        for _ in range(40):
            res = multi_arm_loop(ops)
            if expected is None:
                expected = res
            else:
                self.assertAlmostEqual(res, expected, places=10)
        gc.collect()
        self.assertEqual(TrackedItem.alive, 0)

    def test_pinned_locals_and_owned_mask_exception_unwind(self):
        """Verify pinned locals, pinned Py_OWNED_MASK, and carries survive
        caught/uncaught exceptions and frame-local disturbance via __del__."""
        disturbed_count = 0

        class Disturber:
            def __init__(self, target_frame, new_val):
                self.frame = target_frame
                self.new_val = new_val

            def __del__(self):
                nonlocal disturbed_count
                if self.frame is not None:
                    self.frame.f_locals["x"] = self.new_val
                    disturbed_count += 1

        def loop_with_exc(xs, divisor, trigger_disturb):
            x = 10
            acc = 0.0
            frame = sys._getframe(0) if trigger_disturb else None
            for i in range(len(xs)):
                item = xs[i]
                if trigger_disturb and i == 3:
                    d = Disturber(frame, 100)
                    del d
                t = (item, x)
                v = t[0] / divisor
                if v > 0.0:
                    acc += v + x
                else:
                    acc -= v
            return acc, x

        xs = [1.0, -2.0, 3.0, 4.0, -5.0, 6.0]
        for _ in range(250):
            acc, x = loop_with_exc(xs, 2.0, False)
            self.assertEqual(x, 10)
            self.assertAlmostEqual(acc, 50.5, places=9)

        # Exception unwind out of compiled loop
        with self.assertRaises(ZeroDivisionError):
            loop_with_exc(xs, 0.0, False)

        # Verify subsequent normal calls still work cleanly
        acc2, x2 = loop_with_exc(xs, 2.0, False)
        self.assertEqual(x2, 10)
        self.assertAlmostEqual(acc2, 50.5, places=9)

        # Verify __del__ frame-locals disturbance reloads pinned locals properly
        acc3, x3 = loop_with_exc(xs, 2.0, True)
        self.assertGreaterEqual(disturbed_count, 1)
        self.assertEqual(x3, 100)
        self.assertAlmostEqual(acc3, 50.5 + 90.0 * 2, places=9)

    def test_int51_box_unbox_boundaries(self):
        """Exercise val.FromIntScaled / val.FromInlineInt RIP-relative OR
        across int51 min/max boundaries and overflow to heap int."""
        def step_ints(a, b, n):
            s = a
            for _ in range(n):
                s = s + b
            return s

        lo = -(1 << 50)
        hi = (1 << 50) - 1
        for _ in range(200):
            self.assertEqual(step_ints(0, 1, 10), 10)
            self.assertEqual(step_ints(0, -1, 10), -10)

        self.assertEqual(step_ints(hi - 3, 1, 3), hi)
        self.assertEqual(step_ints(hi - 3, 1, 5), hi + 2)
        self.assertEqual(step_ints(lo + 3, -1, 3), lo)
        self.assertEqual(step_ints(lo + 3, -1, 5), lo - 2)


if __name__ == "__main__":
    unittest.main()
