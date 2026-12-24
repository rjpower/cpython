"""Regression tests for Iter 61A (Round-18 Method-JIT correctness fixes):
- Opus R18-01: PEA non-cloned join block entry verification against retired
  predecessors (tuple/list/instance rebind miscompile, verify[pea] abort, UAF).
- Neon R18-01: V63 transitive tpl-slot Frame.slots alias fixed-point for 2D
  leased buffer stores (BufferLeaseView.buf hoisted across tpl_Load/AddressAt).
- Neon R18-02: LICM post-BufferLeaseAcquire2D preheader guards (including
  val.FloatOperands) always route through BufferLeaseRelease on bailout.
- Neon defense-in-depth: PEA slot_gen invalidation on draining close / Python
  call clearing unc_slot_mask.
"""

import array
import gc
import unittest

try:
    import numpy as _np
except ImportError:
    _np = None


class _Box:
    __slots__ = ("n", "pad")

    def __init__(self, n):
        self.n = n
        self.pad = [n] * 8


class _Tracked:
    def __init__(self, tag, log):
        self.tag = tag
        self._log = log

    def __del__(self):
        self._log.append(self.tag)


class _PairShaped:
    def __init__(self, x, y):
        self.x = x
        self.y = y


class _PairSlots:
    __slots__ = ("x", "y")

    def __init__(self, x, y):
        self.x = x
        self.y = y


class TestPeaRetiredPredJoinSoundness(unittest.TestCase):
    """Opus R18-01: PEA must not rewrite a non-cloned join block when a
    predecessor retires/rebinds the virtual object before jumping to the join.
    """

    def test_tuple_rebind_swap_join(self):
        def swap_tuple(a, b, k):
            t = (a, b)
            if k:
                x, y = t
                t = (y, x)
            u, v = t
            return u, v

        for i in range(4000):
            k = i & 1
            got = swap_tuple("A", "B", k)
            expected = ("B", "A") if k else ("A", "B")
            self.assertEqual(got, expected, f"mismatch at i={i}, k={k}")

    def test_tuple_rebind_uaf_freed_elements(self):
        def uaf_rebind(a, b, c, d, k):
            t = (a, b)
            if k:
                a = b = None
                t = (d, c)
            u, v = t
            return u.n, v.n

        for i in range(4000):
            k = i & 1
            got = uaf_rebind(_Box(i), _Box(i + 1), _Box(-i), _Box(-i - 1), k)
            expected = (-i - 1, -i) if k else (i, i + 1)
            self.assertEqual(got, expected, f"mismatch at i={i}, k={k}")

    def test_tuple_rebind_multi_arm_join(self):
        def multi_rebind(a, b, c, d, mode):
            t = (a, b)
            if mode == 1:
                a = b = None
                t = (c, d)
            elif mode == 2:
                x, y = t
                a = b = None
                t = (y, x)
            u, v = t
            return u.n, v.n

        for i in range(3000):
            mode = i % 3
            got = multi_rebind(_Box(i), _Box(i + 10), _Box(-i), _Box(-i - 10), mode)
            if mode == 0:
                exp = (i, i + 10)
            elif mode == 1:
                exp = (-i, -i - 10)
            else:
                exp = (i + 10, i)
            self.assertEqual(got, exp, f"mismatch at i={i}, mode={mode}")

    def test_tuple_rebind_finalizer_liveness(self):
        def rebind_tracked(log, k):
            a = _Tracked("a", log)
            b = _Tracked("b", log)
            c = _Tracked("c", log)
            d = _Tracked("d", log)
            t = (a, b)
            if k:
                a = b = None
                t = (c, d)
            u, v = t
            return u.tag, v.tag

        for i in range(1500):
            log = []
            k = i & 1
            got = rebind_tracked(log, k)
            gc.collect()
            self.assertEqual(got, ("c", "d") if k else ("a", "b"))
            self.assertCountEqual(log, ["a", "b", "c", "d"])

    def test_list_rebind_join_uaf(self):
        def rebind_list(a, b, c, d, k):
            xs = [a, b]
            if k:
                a = b = None
                xs = [d, c]
            return xs[0].n, xs[1].n

        for i in range(4000):
            k = i & 1
            got = rebind_list(_Box(i), _Box(i + 1), _Box(-i), _Box(-i - 1), k)
            expected = (-i - 1, -i) if k else (i, i + 1)
            self.assertEqual(got, expected, f"mismatch at i={i}, k={k}")

    def test_instance_rebind_join_uaf(self):
        def rebind_shaped(a, b, c, d, k):
            p = _PairShaped(a, b)
            if k:
                a = b = None
                p = _PairShaped(d, c)
            return p.x.n, p.y.n

        def rebind_slots(a, b, c, d, k):
            p = _PairSlots(a, b)
            if k:
                a = b = None
                p = _PairSlots(d, c)
            return p.x.n, p.y.n

        for i in range(4000):
            k = i & 1
            exp = (-i - 1, -i) if k else (i, i + 1)
            self.assertEqual(
                rebind_shaped(_Box(i), _Box(i + 1), _Box(-i), _Box(-i - 1), k),
                exp,
            )
            self.assertEqual(
                rebind_slots(_Box(i), _Box(i + 1), _Box(-i), _Box(-i - 1), k),
                exp,
            )

    def test_pea_slot_gen_invalidation_across_draining_close(self):
        class Mutator:
            def __init__(self, cb):
                self.cb = cb

            def __del__(self):
                self.cb()

        def f(x, flag):
            t = (x, x + 1)
            seen = []
            if flag:
                m = Mutator(lambda: seen.append(len(t)))
                m = None
            u, v = t
            return u + v + len(seen)

        for i in range(2000):
            self.assertEqual(f(i, i & 1), 2 * i + 1 + (i & 1))


class TestBuffer2DLeafAliasAndLeaseBail(unittest.TestCase):
    """Neon R18-01 & R18-02: 2D buffer store loops with hoisted pointers and
    hoisted val.FloatOperands guards must pass V63 and release buffer leases on
    every preheader bailout.
    """

    def test_memoryview_2d_adjacent_stores_and_polymorphic_scale(self):
        def fill_const(mv, n):
            for i in range(n):
                mv[i, 0] = 1.0
                mv[i, 1] = 2.0

        def fill_scaled(mv, scale, n):
            for i in range(n):
                mv[i, 0] = scale * 2.5
                mv[i, 1] = 2.0

        buf = bytearray(16 * 4 * 8)
        mv = memoryview(buf).cast("d", (16, 4))
        try:
            for _ in range(300):
                fill_const(mv, 8)
            self.assertEqual((mv[0, 0], mv[0, 1]), (1.0, 2.0))
            self.assertEqual((mv[7, 0], mv[7, 1]), (1.0, 2.0))

            for k in range(300):
                fill_scaled(mv, 1 if k % 2 == 0 else 1.5, 8)
            self.assertEqual((mv[0, 0], mv[0, 1]), (3.75, 2.0))
            # Trigger val.FloatOperands preheader guard bailout with 0 iterations.
            fill_scaled(mv, "bad", 0)
            self.assertEqual((mv[0, 0], mv[0, 1]), (3.75, 2.0))
            # Subsequent numeric calls still work cleanly.
            fill_scaled(mv, 2.0, 8)
            self.assertEqual((mv[0, 0], mv[0, 1]), (5.0, 2.0))
        finally:
            mv.release()

    def test_array_1d_adjacent_stores_and_float_operands_bail(self):
        def fill_1d(arr, scale, n):
            for i in range(0, n, 2):
                arr[i] = scale * 2.5
                arr[i + 1] = 2.0

        arr = array.array("d", [0.0] * 32)
        for k in range(300):
            fill_1d(arr, 1 if k % 2 == 0 else 1.5, 16)
        self.assertEqual((arr[0], arr[1]), (3.75, 2.0))
        fill_1d(arr, "bad", 0)
        fill_1d(arr, 4.0, 16)
        self.assertEqual((arr[0], arr[1]), (10.0, 2.0))

    @unittest.skipUnless(_np is not None, "numpy not installed")
    def test_numpy_2d_adjacent_stores_v63_and_lease_bail(self):
        def fill_const(arr, n):
            for i in range(n):
                arr[i, 0] = 1.0
                arr[i, 1] = 2.0

        def fill_scaled(arr, scale, n):
            for i in range(n):
                arr[i, 0] = scale * 2.5
                arr[i, 1] = 2.0

        arr = _np.zeros((16, 4), dtype=_np.float64)
        for _ in range(300):
            fill_const(arr, 8)
        self.assertEqual((float(arr[0, 0]), float(arr[0, 1])), (1.0, 2.0))

        for k in range(300):
            fill_scaled(arr, 1 if k % 2 == 0 else 1.5, 8)
        self.assertEqual((float(arr[0, 0]), float(arr[0, 1])), (3.75, 2.0))

        # Bail out of post-BufferLeaseAcquire2D val.FloatOperands guard:
        # must execute BufferLeaseRelease so no active lease or buffer export leaks.
        fill_scaled(arr, "bad", 0)
        # If Py_buffer export leaked, resize() raises ValueError!
        arr.resize((32, 4), refcheck=False)
        fill_scaled(arr, 2.0, 8)
        self.assertEqual((float(arr[0, 0]), float(arr[0, 1])), (5.0, 2.0))


if __name__ == "__main__":
    unittest.main()
