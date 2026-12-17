"""Behavioral & soundness tests for Iter 33B MLIR/pit-of-success consolidations:
- Explicit MJBlockEdge.depart_ins & 1-to-1 MJGuard / snap coupling (V61)
- Single shared known-zero analysis & canonical MJEffects alias checks (P1-02)
- Split _PyJitColdClose (nodrain / safe_dealloc / typed_hint)
- Pre-emission plan verifier (V65) & B3 local SSA owner-balance verifier (V66)
"""

import array
import gc
import sys
import unittest
import weakref


class FinalizerBox:
    """Heap object with observable __del__ that inspects caller frame."""

    def __init__(self, tag, log, inspect_frame=False):
        self.tag = tag
        self.log = log
        self.inspect_frame = inspect_frame

    def __del__(self):
        if self.inspect_frame:
            f = sys._getframe(1)
            self.log.append((self.tag, dict(f.f_locals)))
        else:
            self.log.append(self.tag)


class WeirdNum:
    """Triggers mid-block guard deopt while inspecting caller locals."""

    def __init__(self, val, log, boom=False):
        self.val = val
        self.log = log
        self.boom = boom

    def __radd__(self, other):
        f = sys._getframe(1)
        self.log.append(("radd", dict(f.f_locals)))
        if self.boom:
            raise RuntimeError("weird radd boom")
        return other + self.val

    def __mul__(self, other):
        f = sys._getframe(1)
        self.log.append(("mul", dict(f.f_locals)))
        if self.boom:
            raise ValueError("weird mul boom")
        return self.val * other

    def __rmul__(self, other):
        f = sys._getframe(1)
        self.log.append(("rmul", dict(f.f_locals)))
        if self.boom:
            raise ValueError("weird rmul boom")
        return other * self.val


class TestIter33BMlirConsolidate(unittest.TestCase):
    def test_midblock_guard_depart_ins_and_compaction(self):
        """Exercise multi-guard hot blocks with constant-folded + live guards,
        verifying exact mid-block known-zero transfer and snapshot restoration."""
        def f(seq, flag):
            acc = 0
            for i in range(len(seq)):
                x = seq[i]
                # Redundant branch + guarded ops to trigger guard compaction
                # alongside live mid-block guards and deferred temp stores.
                if flag:
                    a = (x * 3) + 1
                    b = (x * 5) + 2
                    acc += a + b
                else:
                    acc += x
            return acc

        nums = list(range(64))
        expected = sum((x * 3 + 1) + (x * 5 + 2) for x in nums)
        for _ in range(100):
            self.assertEqual(f(nums, True), expected)
            self.assertEqual(f(nums, False), sum(nums))

        # Trigger mid-block guard exit at first multiply with frame inspection.
        log = []
        w = WeirdNum(10, log)
        wref = weakref.ref(w)
        mixed = [1, 2, 3, w, 5]
        got = f(mixed, True)
        self.assertEqual(
            got,
            sum((x * 3 + 1) + (x * 5 + 2) for x in [1, 2, 3, 10, 5]),
        )
        self.assertTrue(len(log) >= 1)
        self.assertEqual(log[0][1]["i"], 3)
        del w, mixed, log
        gc.collect()
        self.assertIsNone(wref())

        # Trigger mid-block exception and verify no leaked refs or stale temps.
        elog = []
        boom = WeirdNum(7, elog, boom=True)
        bwref = weakref.ref(boom)
        with self.assertRaises(ValueError):
            f([1, 2, boom, 4], True)
        del boom, elog
        gc.collect()
        self.assertIsNone(bwref())

    def test_deep_cfg_known_zero_convergence(self):
        """Multi-branch (>12 block) loop CFG exercising unified known-zero
        fixpoint convergence and V64 fixpoint assertion."""
        def multi_branch(arr):
            total = 0
            for i in range(len(arr)):
                v = arr[i]
                m = v & 7
                if m == 0:
                    t = (v + 1) * 2
                elif m == 1:
                    t = (v + 2) * 3
                elif m == 2:
                    t = (v + 3) * 4
                elif m == 3:
                    t = (v + 4) * 5
                elif m == 4:
                    t = (v + 5) * 6
                elif m == 5:
                    t = (v + 6) * 7
                elif m == 6:
                    t = (v + 7) * 8
                else:
                    t = (v + 8) * 9
                total += t
            return total

        arr = list(range(96))
        expected = sum((v + (v & 7) + 1) * ((v & 7) + 2) for v in arr)
        for _ in range(100):
            self.assertEqual(multi_branch(arr), expected)

        # Deopt mid-ladder on custom object
        log = []
        mixed = [0, 1, 2, 3, 4, WeirdNum(4, log), 6, 7]
        # WeirdNum fails bitand guard -> interpreter fallback handles it or raises TypeError
        with self.assertRaises(TypeError):
            multi_branch(mixed)

    def test_generator_suspend_known_zero_barrier(self):
        """Generator yield inside a hot loop exercises GEN_SUSPEND kill in the
        unified known-zero analysis and B3/V66 GEN_SUSPEND owner transfer."""
        def gen_accum(n):
            acc = 0
            for i in range(n):
                s = f"item-{i}"
                pair = (i, s)
                acc += i
                yield pair, acc

        for _ in range(80):
            out = list(gen_accum(12))
            self.assertEqual(len(out), 12)
            self.assertEqual(out[-1], ((11, "item-11"), 66))

    def test_split_cold_close_nodrain_safe_dealloc_typed_hint(self):
        """Stress cold own.Close paths for unicode (typed_hint), tuples,
        non-safe-dealloc finalizers, and mutable pinned locals writeback."""
        def close_stress(n, log, emit_finalizer):
            # Mutable pinned locals (acc, count) + unicode/tuple/custom closes
            acc = 0
            count = 0
            for i in range(n):
                # Fresh unicode strings (typed_hint == UNICODE, safe_dealloc)
                s = "prefix_" + str(i) + "_suffix"
                # Fresh tuple (typed_hint == TUPLE)
                t = (i, s)
                acc += len(t[1])
                count += 1
                if emit_finalizer and i == n // 2:
                    box = FinalizerBox(i, log, inspect_frame=True)
                    del box
            return acc, count

        # Warm up without finalizers first (safe_dealloc + pinned writeback)
        for _ in range(100):
            acc, count = close_stress(32, [], False)
            self.assertEqual(count, 32)
            self.assertGreater(acc, 0)

        # Now exercise non-safe-dealloc finalizer reading caller's pinned locals!
        log = []
        acc, count = close_stress(32, log, True)
        gc.collect()
        self.assertEqual(count, 32)
        self.assertEqual(len(log), 1)
        tag, locals_snap = log[0]
        self.assertEqual(tag, 16)
        # Verify pinned mutable locals were flushed before non-safe dealloc!
        self.assertEqual(locals_snap["i"], 16)
        self.assertEqual(locals_snap["count"], 17)

    def test_v65_v66_carries_pinned_and_owned_balance(self):
        """Exercise edge carries, pinned locals, RC elision, and snapshot homes
        simultaneously under V65 + V66 verifiers with exact refcount checks."""
        def inner(x, y):
            return (x + y, x - y)

        def outer(xs, ys):
            s0 = 0
            s1 = 0
            out = []
            for i in range(len(xs)):
                a, b = inner(xs[i], ys[i])
                s0 += a
                s1 += b
                out.append((a, b))
            return s0, s1, len(out)

        xs = [i * 2 for i in range(40)]
        ys = [i for i in range(40)]
        for _ in range(100):
            s0, s1, ln = outer(xs, ys)
            self.assertEqual(s0, sum(i * 3 for i in range(40)))
            self.assertEqual(s1, sum(i for i in range(40)))
            self.assertEqual(ln, 40)

        # Ensure objects stored/carried/closed leave zero dangling references
        class Tag:
            def __init__(self, v):
                self.v = v

        def obj_carry(items):
            prev = None
            res = 0
            for item in items:
                if prev is not None:
                    res += prev.v + item.v
                prev = item
            return res

        objs = [Tag(i) for i in range(30)]
        refs = [weakref.ref(o) for o in objs]
        for _ in range(100):
            self.assertEqual(obj_carry(objs), sum((i - 1) + i for i in range(1, 30)))
        del objs
        gc.collect()
        self.assertTrue(all(r() is None for r in refs))

    def test_canonical_effects_memoryview_2d_and_frame_inspect(self):
        """Verify 2D memoryview fast paths + guard snapshots + frame inspection
        agree under canonical MJEffects (P1-02)."""
        rows, cols = 8, 8
        buf = array.array("d", [float(i) for i in range(rows * cols)])
        mv = memoryview(buf).cast("B").cast("d", shape=(rows, cols))

        def sum_mv2d(m, trigger_inspect):
            total = 0.0
            for r in range(rows):
                row_s = 0.0
                for c in range(cols):
                    row_s += m[r, c]
                if trigger_inspect and r == 4:
                    f = sys._getframe(0)
                    assert f.f_locals["r"] == 4
                    assert f.f_locals["row_s"] == row_s
                total += row_s
            return total

        expected = sum(float(i) for i in range(rows * cols))
        for _ in range(80):
            self.assertEqual(sum_mv2d(mv, False), expected)
        self.assertEqual(sum_mv2d(mv, True), expected)

    def test_v66_post_guard_uncounted_dup_elision(self):
        """An owned own.Dup transferred before an inline-int guard may be
        reused directly after the guard once elide_rc proves it uncounted."""
        def swap_and_return(a):
            x = a
            y = x + 1
            z = y
            a, z = z, a
            return x, y, z, a

        for i in range(80):
            self.assertEqual(swap_and_return(i), (i, i + 1, i, i + 1))
        # Also exercise the guard-fail path with a heap-allocated big int.
        big = 1 << 100
        self.assertEqual(swap_and_return(big), (big, big + 1, big, big + 1))


if __name__ == "__main__":
    unittest.main()
