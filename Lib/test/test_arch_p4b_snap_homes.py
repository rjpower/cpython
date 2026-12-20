"""Soundness and regression tests for Architecture Wave 3 Track P4B:
Explicit typed MJStoreDecision and cold MJSnapHome records replacing boolean
skip_ins / snap_skip heuristics in Method-JIT snapshot planning and codegen.

Exercises:
- Commit-point stores across cross-block edge carries (hmac-style UAF stress)
- Multi-slot aliasing (a = b = expr / HyperParser V66 single-owner reclaim)
- Deferred stores with intervening guard exits, __del__ finalizers, f_locals
  inspection/mutation, gc.collect(), and mid-expression exceptions
- Simultaneous deferred temps exceeding MJ_SNAP_MAX_HOMES (16)
- Known-zero redundant clear elision vs non-zero commit-point emission
- Fixed-locals-only functions with owned values under cross-block DSE
- Forwarded owned temp loads across own.Close with subsequent reclaim stores
"""

import gc
import hashlib
import hmac
import sys
import unittest
import weakref


class _Tracked:
    __slots__ = ("tag", "log", "__weakref__")

    def __init__(self, tag, log):
        self.tag = tag
        self.log = log

    def __del__(self):
        self.log.append(self.tag)


class _MutatingFinalizer:
    __slots__ = ("tag", "log", "target_local", "new_val", "run_gc", "__weakref__")

    def __init__(self, tag, log, target_local=None, new_val=None, run_gc=False):
        self.tag = tag
        self.log = log
        self.target_local = target_local
        self.new_val = new_val
        self.run_gc = run_gc

    def __del__(self):
        self.log.append(self.tag)
        if self.run_gc:
            gc.collect()
        if self.target_local is not None:
            f = sys._getframe(1)
            while f is not None:
                if self.target_local in f.f_locals:
                    f.f_locals[self.target_local] = self.new_val
                    break
                f = f.f_back


class _BoxA:
    def __init__(self, v, scale=1):
        self.v = v
        self.scale = scale

    def step(self, x):
        return self.v + x * self.scale


class _BoxB:
    def __init__(self, v, scale=2):
        self.v = v
        self.scale = scale

    def step(self, x):
        return self.v - x * self.scale


class ArchP4BSnapHomesTests(unittest.TestCase):
    def test_commit_point_store_with_cross_block_edge_carries_hmac_stress(self):
        # Exercises hmac-style multi-block pipelines where a temp slot has a
        # deferred store followed by a commit-point store at block end, then
        # feeds a cross-block register carry and subsequent overwrite.
        trans_5c = bytes((x ^ 0x5C) for x in range(256))
        trans_36 = bytes((x ^ 0x36) for x in range(256))

        def manual_hmac_loop(keys, msgs):
            out = []
            for i in range(len(keys)):
                key = keys[i]
                msg = msgs[i]
                if len(key) > 64:
                    key = hashlib.sha256(key).digest()
                padded = key.ljust(64, b"\x00")
                inner = hashlib.sha256(padded.translate(trans_36))
                outer = hashlib.sha256(padded.translate(trans_5c))
                inner.update(msg)
                outer.update(inner.digest())
                d1 = outer.digest()
                d2 = hmac.digest(keys[i], msg, "sha256")
                if d1 != d2:
                    raise AssertionError(f"mismatch at {i}")
                out.append(d1[0])
            return out

        keys = [bytes([(i * 13 + j) & 255 for j in range((i % 80) + 1)]) for i in range(60)]
        msgs = [bytes([(i * 7 + j) & 255 for j in range((i % 50) + 1)]) for i in range(60)]
        expected = [hmac.digest(k, m, "sha256")[0] for k, m in zip(keys, msgs)]

        for _ in range(25):
            self.assertEqual(manual_hmac_loop(keys, msgs), expected)

        # Also exercise tracked mortal objects across branch-merge carries
        # where an earlier temp store is deferred and committed before jump.
        log = []

        def carry_commit_stress(flags, n):
            acc = 0
            for i in range(n):
                t = _Tracked(i * 3, log)
                if flags[i]:
                    u = _Tracked(i * 3 + 1, log)
                    pair = (t.tag + 1, u.tag + 2)
                else:
                    u = _Tracked(i * 3 + 2, log)
                    pair = (t.tag + 3, u.tag + 4)
                acc += pair[0] + pair[1]
                del t, u
            return acc

        flags = [(i % 3) == 0 for i in range(50)]
        want = sum(
            ((i * 3 + 1) + (i * 3 + 1 + 2)) if flags[i]
            else ((i * 3 + 3) + (i * 3 + 2 + 4))
            for i in range(50)
        )
        for _ in range(20):
            log.clear()
            self.assertEqual(carry_commit_stress(flags, 50), want)
            gc.collect()
            self.assertEqual(len(log), 100)

    def test_multi_slot_aliasing_v66_reclaim_stress(self):
        # HyperParser-style chained assignment `self.a = a = b = src.payload`
        # interleaved with shape transitions and polymorphic guard exits.
        log = []

        class Source:
            def __init__(self, payload, extra):
                self.payload = payload
                self.extra = extra

        class Target:
            def __init__(self, src, arr, idx):
                self.src = src
                self.first = a = b = src.payload
                arr[0] = c = d = src.extra
                self.second = b
                self.third = d
                self.tag_sum = a.tag + c.tag + idx

        for round_idx in range(30):
            log.clear()
            wrefs = []
            for i in range(40):
                p = _Tracked(i * 2, log)
                e = _Tracked(i * 2 + 1, log)
                wrefs.append(weakref.ref(p))
                wrefs.append(weakref.ref(e))
                src = Source(p, e)
                del p, e
                arr = [None]
                t = Target(src, arr, round_idx)
                self.assertIs(t.first, src.payload)
                self.assertIs(t.second, src.payload)
                self.assertIs(t.third, src.extra)
                self.assertIs(arr[0], src.extra)
                self.assertEqual(t.tag_sum, i * 2 + (i * 2 + 1) + round_idx)
                del t, src, arr
            gc.collect()
            self.assertEqual(len(log), 80)
            self.assertTrue(all(r() is None for r in wrefs))

    def test_deferred_stores_guard_exits_finalizers_and_f_locals(self):
        # Deferred temp stores live across polymorphic guard exits, __del__
        # finalizers that mutate caller f_locals and run gc.collect(), and
        # mid-expression exceptions.
        log = []

        def run_mix(objs, divisors, trigger_at):
            scale_bias = 10
            total = 0
            for i in range(len(objs)):
                if i == trigger_at:
                    fin = _MutatingFinalizer(
                        i, log, target_local="scale_bias", new_val=100, run_gc=True
                    )
                else:
                    fin = _MutatingFinalizer(i, log)
                o = objs[i]
                # Multiple intermediate expressions populating temp slots across
                # guarded attribute/method/division operations.
                v1 = o.step(i & 7)
                v2 = (v1 + scale_bias) // divisors[i]
                v3 = [v1, v2, i]
                del fin
                total += v3[0] + v3[1] + scale_bias
            return total, scale_bias

        a = _BoxA(12, scale=2)
        b = _BoxB(20, scale=3)
        hom_objs = [a] * 60
        hom_divs = [2] * 60

        # Warm up monomorphic fast path.
        for _ in range(30):
            log.clear()
            tot, bias = run_mix(hom_objs, hom_divs, trigger_at=25)
            gc.collect()
            self.assertEqual(bias, 100)
            self.assertEqual(len(log), 60)

        # Polymorphic mid-loop guard exit + finalizer mutation + GC.
        mix_objs = [a] * 30 + [b] * 30
        log.clear()
        tot, bias = run_mix(mix_objs, hom_divs, trigger_at=30)
        gc.collect()
        self.assertEqual(bias, 100)
        self.assertEqual(len(log), 60)

        expected_tot = 0
        cur_bias = 10
        for i in range(60):
            v1 = mix_objs[i].step(i & 7)
            v2 = (v1 + cur_bias) // 2
            if i == 30:
                cur_bias = 100
            expected_tot += v1 + v2 + cur_bias
        self.assertEqual(tot, expected_tot)

        # Mid-loop ZeroDivisionError at a guarded division with live deferred temps.
        bad_divs = [2] * 22 + [0] + [2] * 37
        log.clear()
        with self.assertRaises(ZeroDivisionError):
            run_mix(mix_objs, bad_divs, trigger_at=10)
        gc.collect()
        self.assertEqual(len(log), 23)

    def test_deferred_stores_exceeding_max_homes_and_exceptions(self):
        # Build >16 simultaneous temporary expressions across guarded lookups
        # so snap.c exercises the MJ_SNAP_MAX_HOMES cap and commit fallback.
        log = []

        def many_temps(seq, bad_idx=-1):
            acc = 0
            for i in range(len(seq)):
                row = seq[i]
                t0 = _Tracked(i * 100 + 0, log)
                t1 = _Tracked(i * 100 + 1, log)
                t2 = _Tracked(i * 100 + 2, log)
                t3 = _Tracked(i * 100 + 3, log)
                # 20 guarded subscripts/adds in one expression chain.
                s = (
                    row[0] + row[1] + row[2] + row[3] + row[4]
                    + row[5] + row[6] + row[7] + row[8] + row[9]
                    + row[10] + row[11] + row[12] + row[13] + row[14]
                    + row[15] + row[16] + row[17] + row[18] + row[19]
                )
                if i == bad_idx:
                    _ = row[99]  # IndexError with live temps
                acc += s + t0.tag + t1.tag + t2.tag + t3.tag
            return acc

        good = [[j + 1 for j in range(20)] for _ in range(30)]
        for _ in range(20):
            log.clear()
            res = many_temps(good)
            gc.collect()
            self.assertEqual(len(log), 120)
            want = sum(210 + 4 * (i * 100) + 6 for i in range(30))
            self.assertEqual(res, want)

        # Trigger guard exit via short row mid-expression.
        short_seq = good[:15] + [[1, 2, 3]] + good[16:]
        log.clear()
        with self.assertRaises(IndexError):
            many_temps(short_seq)
        gc.collect()
        self.assertEqual(len(log), 64)

    def test_known_zero_elision_vs_nonzero_commit_and_fixed_locals_dse(self):
        # 1) Alternating known-zero vs non-zero temp paths across loop edges.
        log = []

        def alternating_paths(xs):
            res = 0
            for i, x in enumerate(xs):
                if (i & 1) == 0:
                    a = [x + 1, x + 2]
                    res += a[0] + a[1]
                else:
                    t = _Tracked(i, log)
                    b = (x * 2, t.tag)
                    res += b[0] + b[1]
                    del t
            return res

        xs = list(range(80))
        want = sum(
            ((2 * x + 3) if (i & 1) == 0 else (2 * x + i))
            for i, x in enumerate(xs)
        )
        for _ in range(25):
            log.clear()
            self.assertEqual(alternating_paths(xs), want)
            gc.collect()
            self.assertEqual(len(log), 40)

        # 2) Fixed-locals-only function (no temp slots) with owned objects
        # overwritten across block edges (stresses cross-block DSE ownership).
        def fixed_only(flag, a, b):
            if flag:
                x = a
                y = b
            else:
                x = b
                y = a
            x = y
            return x

        for _ in range(40):
            log.clear()
            o1 = _Tracked(1, log)
            o2 = _Tracked(2, log)
            w1 = weakref.ref(o1)
            w2 = weakref.ref(o2)
            r1 = fixed_only(True, o1, o2)
            r2 = fixed_only(False, o1, o2)
            self.assertIs(r1, o2)
            self.assertIs(r2, o1)
            del o1, o2, r1, r2
            gc.collect()
            self.assertIsNone(w1())
            self.assertIsNone(w2())
            self.assertEqual(sorted(log), [1, 2])

    def test_forwarded_owned_temp_across_close_reclaim(self):
        # Exercises forwarding an owned temp across a deallocating own.Close
        # followed by overwriting the temp slot across a branch merge.
        log = []

        def forward_and_reclaim(n):
            acc = 0
            for i in range(n):
                victim = _Tracked(i * 10 + 1, log)
                kept = _Tracked(i * 10 + 2, log)
                box = [kept]
                del victim  # deallocating own.Close
                val = box[0]
                if (i & 1) == 0:
                    acc += val.tag + 1
                else:
                    acc += val.tag + 2
                box[0] = None
                del box, kept, val
            return acc

        want = sum((i * 10 + 2) + (1 if (i & 1) == 0 else 2) for i in range(50))
        for _ in range(25):
            log.clear()
            self.assertEqual(forward_and_reclaim(50), want)
            gc.collect()
            self.assertEqual(len(log), 100)


if __name__ == "__main__":
    unittest.main()
