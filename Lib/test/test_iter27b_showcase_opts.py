"""Tests for Track 27B showcase & NumPy-compute compiler optimizations:
- External re-entry guards on read-only int/float parameters
- Fused 2D memoryview GET/SET and 2D MemoryView LICM
- __slots__ leaf instance Partial Escape Analysis (single & chained)
- Fast inline float/int Unary.Generic(NEGATIVE) specialization
"""

import array
import gc
import math
import sys
import unittest


# ---- Helpers for __slots__ PEA tests ----

class Vec3:
    __slots__ = ("x", "y", "z")

    def __init__(self, x, y, z):
        self.x = x
        self.y = y
        self.z = z

    def add(self, o):
        return Vec3(self.x + o.x, self.y + o.y, self.z + o.z)

    def sub(self, o):
        return Vec3(self.x - o.x, self.y - o.y, self.z - o.z)

    def scale(self, s):
        return Vec3(self.x * s, self.y * s, self.z * s)

    def dot(self, o):
        return self.x * o.x + self.y * o.y + self.z * o.z

    def length_sq(self):
        return self.x * self.x + self.y * self.y + self.z * self.z


class BaseSlot:
    __slots__ = ("a",)

    def __init__(self, a):
        self.a = a


class ChildSlot(BaseSlot):
    __slots__ = ("b", "c")

    def __init__(self, a, b, c):
        self.a = a
        self.b = b
        self.c = c


class PartialInitSlot:
    __slots__ = ("a", "b")

    def __init__(self, a, set_b=True):
        self.a = a
        if set_b:
            self.b = a + 1


class DictSlot:
    __slots__ = ("x", "__dict__")

    def __init__(self, x):
        self.x = x


class WeakSlot:
    __slots__ = ("x", "__weakref__")

    def __init__(self, x):
        self.x = x


class DelSlot:
    __slots__ = ("x",)
    destroyed = 0

    def __init__(self, x):
        self.x = x

    def __del__(self):
        DelSlot.destroyed += 1


class CustomNeg:
    def __init__(self, v, fail=False):
        self.v = v
        self.fail = fail

    def __neg__(self):
        if self.fail:
            raise ValueError("custom neg error")
        return -self.v * 10


class TrackedObj:
    alive = 0

    def __init__(self, val):
        self.val = val
        TrackedObj.alive += 1

    def __del__(self):
        TrackedObj.alive -= 1


def _make_2d_mv(fmt, rows, cols, init_fn):
    arr = array.array(fmt, (init_fn(r, c) for r in range(rows) for c in range(cols)))
    return memoryview(arr).cast("B").cast(fmt, shape=(rows, cols))


class TestIter27BMemoryView2D(unittest.TestCase):
    def test_seam_dp_float64_and_int_formats(self):
        def run_dp(src, dst, rows, cols):
            for r in range(1, rows):
                prev_r = r - 1
                for c in range(1, cols - 1):
                    a = dst[prev_r, c - 1]
                    b = dst[prev_r, c]
                    d = dst[prev_r, c + 1]
                    m = a if a <= b else b
                    if d < m:
                        m = d
                    dst[r, c] = src[r, c] + m

        for fmt in ("d", "q", "i", "B"):
            rows, cols = 12, 32
            src = _make_2d_mv(fmt, rows, cols, lambda r, c: (r + c) % 5)
            dst = _make_2d_mv(fmt, rows, cols, lambda r, c: c % 3 if r == 0 else 0)
            # Warm enough for Tier-2 compilation + LICM
            for _ in range(30):
                run_dp(src, dst, rows, cols)
            # Verify against reference scalar calculation
            ref = [[(c % 3 if r == 0 else 0) for c in range(cols)] for r in range(rows)]
            for r in range(1, rows):
                for c in range(1, cols - 1):
                    ref[r][c] = ((r + c) % 5) + min(
                        ref[r - 1][c - 1], ref[r - 1][c], ref[r - 1][c + 1]
                    )
            for r in range(rows):
                for c in range(cols):
                    self.assertEqual(dst[r, c], ref[r][c], f"fmt={fmt} ({r},{c})")

    def test_polymorphic_formats_and_non_mv_fallback(self):
        def sum_row(buf, r, n):
            total = 0
            for c in range(n):
                total += buf[r, c]
            return total

        mv_d = _make_2d_mv("d", 4, 20, lambda r, c: float(r * 10 + c))
        mv_q = _make_2d_mv("q", 4, 20, lambda r, c: r * 10 + c)
        mv_i = _make_2d_mv("i", 4, 20, lambda r, c: r * 10 + c)
        mv_B = _make_2d_mv("B", 4, 20, lambda r, c: (r * 10 + c) & 0xFF)
        dict_2d = {(2, c): 20 + c for c in range(20)}

        for _ in range(40):
            self.assertEqual(sum_row(mv_d, 2, 20), sum(20.0 + c for c in range(20)))
        # Now switch formats & non-memoryview mapping in the compiled function
        self.assertEqual(sum_row(mv_q, 2, 20), sum(20 + c for c in range(20)))
        self.assertEqual(sum_row(mv_i, 2, 20), sum(20 + c for c in range(20)))
        self.assertEqual(sum_row(mv_B, 2, 20), sum(20 + c for c in range(20)))
        self.assertEqual(sum_row(dict_2d, 2, 20), sum(20 + c for c in range(20)))

    def test_negative_indices_and_oob(self):
        def read_row_neg(mv, r, n):
            s = 0.0
            for c in range(1, n + 1):
                s += mv[r, -c]
            return s

        def write_cell(mv, r, c, v):
            for _ in range(5):
                mv[r, c] = v

        mv = _make_2d_mv("d", 4, 16, lambda r, c: float(r * 100 + c))
        for _ in range(40):
            self.assertEqual(read_row_neg(mv, -1, 16), sum(300.0 + c for c in range(16)))
        for _ in range(40):
            write_cell(mv, -1, -1, 999.5)
        self.assertEqual(mv[3, 15], 999.5)

        with self.assertRaises(IndexError):
            read_row_neg(mv, 4, 4)
        with self.assertRaises(IndexError):
            read_row_neg(mv, -5, 4)
        with self.assertRaises(IndexError):
            read_row_neg(mv, 0, 17)
        with self.assertRaises(IndexError):
            write_cell(mv, 4, 0, 1.0)
        with self.assertRaises(IndexError):
            write_cell(mv, 0, 16, 1.0)
        with self.assertRaises(IndexError):
            write_cell(mv, 0, -17, 1.0)

    def test_zero_iteration_loop_oob_row_must_not_raise(self):
        def loop_zero(mv, r, n):
            s = 0.0
            for c in range(n):
                s += mv[r, c]
            return s

        mv = _make_2d_mv("d", 3, 10, lambda r, c: float(r + c))
        for _ in range(40):
            self.assertEqual(loop_zero(mv, 1, 10), sum(1.0 + c for c in range(10)))
        # r=99 is out of bounds, but n=0 means body never executes -> must return 0.0
        self.assertEqual(loop_zero(mv, 99, 0), 0.0)
        self.assertEqual(loop_zero(mv, -99, 0), 0.0)

    def test_readonly_and_released_memoryview(self):
        def read_loop(mv, r, n):
            s = 0.0
            for c in range(n):
                s += mv[r, c]
            return s

        def write_loop(mv, r, n, v):
            for c in range(n):
                mv[r, c] = v

        arr = array.array("d", [float(i) for i in range(40)])
        mv = memoryview(arr).cast("B").cast("d", shape=(4, 10))
        ro = mv.toreadonly()

        for _ in range(40):
            read_loop(mv, 1, 10)
            write_loop(mv, 1, 10, 2.5)

        self.assertEqual(read_loop(ro, 1, 10), 25.0)
        with self.assertRaises(TypeError):
            write_loop(ro, 1, 10, 3.5)

        mv2 = memoryview(array.array("d", [0.0] * 40)).cast("B").cast("d", shape=(4, 10))
        mv2.release()
        with self.assertRaises(ValueError):
            read_loop(mv2, 0, 10)
        with self.assertRaises(ValueError):
            write_loop(mv2, 0, 10, 1.0)

    def test_nan_inf_negzero_and_aliasing(self):
        def copy_and_sum(src, dst, r, n):
            total = 0.0
            for c in range(n):
                v = src[r, c]
                dst[r, c] = v
                total += v
            return total

        arr = array.array("d", [float(i) for i in range(32)])
        mv1 = memoryview(arr).cast("B").cast("d", shape=(2, 16))
        mv2 = memoryview(arr).cast("B").cast("d", shape=(2, 16))

        for _ in range(40):
            copy_and_sum(mv1, mv2, 0, 16)

        mv1[0, 3] = float("nan")
        mv1[0, 4] = -0.0
        mv1[0, 5] = float("inf")
        res = copy_and_sum(mv1, mv2, 0, 16)
        self.assertTrue(math.isnan(res))
        self.assertTrue(math.isnan(mv2[0, 3]))
        self.assertEqual(math.copysign(1.0, mv2[0, 4]), -1.0)
        self.assertTrue(math.isinf(mv2[0, 5]))

    def test_noncontiguous_2d_view(self):
        try:
            import numpy as np
        except ImportError:
            self.skipTest("numpy not installed")

        def sum_rows(mv, rows, cols):
            s = 0.0
            for r in range(rows):
                for c in range(cols):
                    s += mv[r, c]
            return s

        a = np.arange(16 * 16, dtype=np.float64).reshape(16, 16)
        contig = memoryview(a)
        transposed = memoryview(a.T)
        strided = memoryview(a[::2, ::2])
        neg_strided = memoryview(a[::-1, ::-1])

        for _ in range(30):
            self.assertEqual(sum_rows(contig, 16, 16), float(a.sum()))
        self.assertEqual(sum_rows(transposed, 16, 16), float(a.T.sum()))
        self.assertEqual(sum_rows(strided, 8, 8), float(a[::2, ::2].sum()))
        self.assertEqual(sum_rows(neg_strided, 16, 16), float(a[::-1, ::-1].sum()))


class TestIter27BSlotsPEA(unittest.TestCase):
    def test_single_and_chained_vec3_pea(self):
        def intersect_like(ox, oy, oz, cx, cy, cz, dx, dy, dz, r2):
            origin = Vec3(ox, oy, oz)
            center = Vec3(cx, cy, cz)
            direction = Vec3(dx, dy, dz)
            oc = origin.sub(center)
            b = oc.dot(direction)
            c = oc.length_sq() - r2
            disc = b * b - c
            if disc < 0.0:
                return -1.0
            sq = math.sqrt(disc)
            t = -b - sq
            if t > 1e-4:
                return t
            t = -b + sq
            if t > 1e-4:
                return t
            return -1.0

        def chain_ops(o, d, t):
            p = o.add(d.scale(t))
            return p.dot(d)

        o = Vec3(0.0, 0.0, 0.0)
        d = Vec3(0.0, 0.0, -1.0)
        for _ in range(600):
            t = intersect_like(0.0, 0.0, 0.0, 0.0, 0.0, -5.0, 0.0, 0.0, -1.0, 1.0)
            self.assertAlmostEqual(t, 4.0)
            self.assertEqual(
                intersect_like(0.0, 0.0, 0.0, 10.0, 0.0, -5.0, 0.0, 0.0, -1.0, 1.0),
                -1.0,
            )
            self.assertAlmostEqual(chain_ops(o, d, 2.5), 2.5)

    def test_partial_escape_and_deopt_materialization(self):
        def maybe_escape(a, b, flag):
            v = a.sub(b)
            s = v.dot(a)
            if flag:
                return v
            return s

        a = Vec3(3.0, 4.0, 5.0)
        b = Vec3(1.0, 2.0, 3.0)
        for _ in range(600):
            self.assertEqual(maybe_escape(a, b, False), 24.0)

        # Force escape path after JIT compilation
        v = maybe_escape(a, b, True)
        self.assertIs(type(v), Vec3)
        self.assertEqual((v.x, v.y, v.z), (2.0, 2.0, 2.0))

        # Force deopt materialization with NaN and custom object
        res_nan = maybe_escape(Vec3(float("nan"), 1.0, 2.0), b, False)
        self.assertTrue(math.isnan(res_nan))
        v_nan = maybe_escape(Vec3(float("nan"), 1.0, 2.0), b, True)
        self.assertIs(type(v_nan), Vec3)
        self.assertTrue(math.isnan(v_nan.x))
        self.assertEqual((v_nan.y, v_nan.z), (-1.0, -1.0))

    def test_chained_deopt_materialization_and_refcounts(self):
        def chain_with_guard(o, d, s):
            tmp = d.scale(s)
            res = o.add(tmp)
            return res.dot(d)

        o = Vec3(1.0, 2.0, 3.0)
        d = Vec3(4.0, 5.0, 6.0)
        for _ in range(600):
            self.assertAlmostEqual(chain_with_guard(o, d, 2.0), 186.0)

        # Trigger FloatWord/type deopt inside chained PEA on both inner and outer
        r_nan = chain_with_guard(o, d, float("nan"))
        self.assertTrue(math.isnan(r_nan))
        with self.assertRaises(TypeError):
            chain_with_guard(o, d, "bad")

    def test_slot_heap_object_refcounts_and_overwrite(self):
        TrackedObj.alive = 0

        def use_tracked(i):
            v = Vec3(TrackedObj(i), TrackedObj(i + 1), TrackedObj(i + 2))
            v.x = TrackedObj(i + 3)
            return v.x.val + v.y.val + v.z.val

        for i in range(600):
            self.assertEqual(use_tracked(i), 3 * i + 6)
        gc.collect()
        self.assertEqual(TrackedObj.alive, 0)

    def test_inherited_slots_and_unbound_slot(self):
        def sum_child(a, b, c):
            obj = ChildSlot(a, b, c)
            return obj.a + obj.b + obj.c

        for i in range(600):
            self.assertEqual(sum_child(i, i + 1, i + 2), 3 * i + 3)

        def read_maybe_unbound(a, set_b):
            obj = PartialInitSlot(a, set_b)
            return obj.a + obj.b

        for i in range(600):
            self.assertEqual(read_maybe_unbound(i, True), 2 * i + 1)
        with self.assertRaises(AttributeError):
            read_maybe_unbound(10, False)

    def test_non_leaf_slots_classes_safe(self):
        DelSlot.destroyed = 0

        def use_special(i):
            d = DictSlot(i)
            d.extra = i + 1
            w = WeakSlot(i)
            dl = DelSlot(i)
            return d.x + d.extra + w.x + dl.x

        for i in range(400):
            self.assertEqual(use_special(i), 4 * i + 1)
        gc.collect()
        self.assertEqual(DelSlot.destroyed, 400)

    def test_type_mutation_invalidation(self):
        class MutVec:
            __slots__ = ("x", "y")

            def __init__(self, x, y):
                self.x = x
                self.y = y

            def total(self):
                return self.x + self.y

        def f(a, b):
            v = MutVec(a, b)
            return v.total()

        for i in range(600):
            self.assertEqual(f(i, i + 1), 2 * i + 1)

        MutVec.total = lambda self: self.x * self.y
        self.assertEqual(f(6, 7), 42)


class TestIter27BUnaryNegAndReentry(unittest.TestCase):
    def test_unary_neg_fast_path_edge_cases(self):
        def neg_local(x):
            return -x

        def neg_inplace(x):
            x = -x
            return x

        def neg_temp(a, b):
            return -(a + b)

        for _ in range(600):
            self.assertEqual(neg_local(3.5), -3.5)
            self.assertEqual(neg_local(-7), 7)
            self.assertEqual(neg_inplace(2.25), -2.25)
            self.assertEqual(neg_inplace(42), -42)
            self.assertEqual(neg_temp(1.5, 2.5), -4.0)
            self.assertEqual(neg_temp(10, 20), -30)

        # Signed zero, inf, NaN
        self.assertEqual(math.copysign(1.0, neg_local(0.0)), -1.0)
        self.assertEqual(math.copysign(1.0, neg_local(-0.0)), 1.0)
        self.assertEqual(neg_local(float("inf")), float("-inf"))
        self.assertTrue(math.isnan(neg_local(float("nan"))))
        self.assertTrue(math.isnan(neg_inplace(float("nan"))))
        self.assertTrue(math.isnan(neg_temp(float("nan"), 1.0)))

        # int51 boundary / overflow to boxed PyLong and big ints
        for val in (0, 1, -1, (1 << 50) - 1, -(1 << 50), 1 << 50, -(1 << 63), 1 << 100):
            self.assertEqual(neg_local(val), -val)
            self.assertEqual(neg_inplace(val), -val)
            self.assertEqual(neg_temp(val, 0), -val)

        # Custom __neg__ (both ok and raising)
        self.assertEqual(neg_local(CustomNeg(7)), -70)
        self.assertEqual(neg_inplace(CustomNeg(7)), -70)
        with self.assertRaises(ValueError):
            neg_local(CustomNeg(7, fail=True))
        with self.assertRaises(ValueError):
            neg_inplace(CustomNeg(7, fail=True))

    def test_osr_reentry_readonly_int_float_params(self):
        def helper(x):
            return x + 1

        def loop_with_readonly_params(n, k_int, k_flt):
            s = 0.0
            for i in range(n):
                if i == n - 1:
                    s += helper(k_int)
                s += k_flt + (i & 3)
            return s

        for _ in range(30):
            self.assertAlmostEqual(loop_with_readonly_params(200, 5, 1.5), 606.0)
        # Re-enter with big heap int, NaN float, negative int
        self.assertAlmostEqual(
            loop_with_readonly_params(200, 1 << 80, 1.5),
            float((1 << 80) + 1) + 600.0,
        )
        self.assertTrue(math.isnan(loop_with_readonly_params(200, -3, float("nan"))))


if __name__ == "__main__":
    unittest.main()
