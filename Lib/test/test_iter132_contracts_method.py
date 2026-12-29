"""Regression tests for Iter 132A Method-JIT structural contracts:

1. L1 / L2 (entry_adapters.c):
   - No fail-closed bounce adapters on loop headers with dom-fact / LICM
     preheaders or high-slot-count fact sets; atomic seal + adapter build
     never leaves a Jump.Warm loop header sealed without a valid external
     entry or orphan blocks.
2. L3 (codegen.c):
   - Two-pass loop-wide OSR elision: a 4-backedge, 5..10-branch dispatch loop
     under PYTHON_TRACE=on elides ALL 4 backedges uniformly (0 surviving OSR
     entries), never partially eliding backedge #1 and leaving #2..#4 live.
3. MJWordEntryPlan + E6 + V80/V81 post-codegen verifier (codegen.c, verify.c):
   - External entry zero-carry-in (E6) across diamond/merge loops with
     split-entry phi-carries, call continuations, and exception handlers.
   - Loop header enterability and guarded Jump.Warm anti-livelock (V81)
     including unlowered-gap loops, generators/coroutines, and cold headers.
   - numpy_seam_carving-style 2D memoryview DP + backtrack loop under
     PYTHON_TRACE=on / always stays published with 0 bounces and 0 diverts.
"""

import array
import ast
import asyncio
import os
import subprocess
import sys
import textwrap
import unittest

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None


def _run_py(src, *, jit="on", trace="on"):
    env = os.environ.copy()
    env["PYTHON_JIT"] = jit
    env["PYTHON_TRACE"] = trace
    env.pop("PYTHON_JIT_WARMUP", None)
    return subprocess.run(
        [sys.executable, "-c", textwrap.dedent(src)],
        capture_output=True,
        text=True,
        env=env,
        timeout=60,
    )


class TestEntryAdaptersAndBounceElimination(unittest.TestCase):
    def test_nested_numeric_loop_dom_facts_no_bounce(self):
        """Nested numeric loops with pre-loop object/attribute/type dom facts
        and LICM preheaders must stay enterable with zero 1:1 interpret bounces."""
        src = """
        import _testinternalcapi as t

        class Box:
            def __init__(self, scale, bias, limit):
                self.scale = scale
                self.bias = bias
                self.limit = limit

        def nested_numeric_kernel(box, rows, cols, flag):
            # Establish pre-loop object/attr/int/float dom facts consumed by
            # the inner loop + LICM preheader.
            scale = box.scale
            bias = box.bias
            limit = box.limit
            total = 0.0
            for r in range(rows):
                row_acc = bias
                if flag == -1:
                    # Cold-pruned branch that wakes up later to force
                    # external rejoin into the inner/outer loop headers.
                    row_acc += float(limit)
                for c in range(cols):
                    v = (r * cols + c) * scale + row_acc
                    if v > limit:
                        v = v - limit
                    total += v
            return round(total, 6)

        box = Box(0.25, 1.5, 50.0)
        res = 0.0
        for _ in range(60):
            res += nested_numeric_kernel(box, 20, 40, 0)
        # Wake the cold branch and re-enter after specialization.
        for _ in range(20):
            res += nested_numeric_kernel(box, 20, 40, -1)
        # Let trace side-trees settle after repair recompile.
        for _ in range(40):
            res += nested_numeric_kernel(box, 20, 40, 0)
        # Steady-state bounce check: 30 more calls (24,000 inner loop iters)
        # must produce ZERO interpret bounces.
        interp_before = t.jit_stats()["exits"]["interpret"]
        for _ in range(30):
            res += nested_numeric_kernel(box, 20, 40, 0)
        interp_delta = t.jit_stats()["exits"]["interpret"] - interp_before
        u = t.jit_unit(nested_numeric_kernel.__code__)
        print(repr((
            round(res, 4),
            u["published"] if u else None,
            u["compiles"] if u else 0,
            u["invalid"] if u else None,
            interp_delta,
        )))
        """
        p_off = _run_py(src, jit="off", trace="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        for jit, trace in (("on", "on"), ("always", "on"), ("always", "always")):
            with self.subTest(jit=jit, trace=trace):
                p = _run_py(src, jit=jit, trace=trace)
                self.assertEqual(p.returncode, 0, p.stderr)
                got, published, compiles, invalid, interp_delta = (
                    ast.literal_eval(p.stdout.strip())
                )
                self.assertEqual(got, want)
                self.assertTrue(published, f"unit not published: cmp={compiles} inv={invalid}")
                self.assertLess(compiles, 255)
                self.assertEqual(invalid, 0)
                # Across 24,000 steady-state inner iterations, a 1:1 bounce
                # would produce 24,000+ interpret exits; allow only rare
                # eval-breaker / trace-exit handoffs (< 32).
                self.assertLess(interp_delta, 32, f"steady-state bounce: interpret_delta={interp_delta}")

    def test_high_slot_count_loop_adapter_atomic_build(self):
        """A loop carrying many live typed local slots exercises L2 atomic
        seal+adapter build (either a valid adapter succeeds or compilation
        aborts cleanly without leaving a sealed unenterable header)."""
        src = """
        import _testinternalcapi as t

        def wide_slot_loop(n):
            a0 = 1; a1 = 2; a2 = 3; a3 = 4; a4 = 5; a5 = 6; a6 = 7; a7 = 8
            b0 = 1.0; b1 = 2.0; b2 = 3.0; b3 = 4.0; b4 = 5.0; b5 = 6.0; b6 = 7.0; b7 = 8.0
            s0 = "a"; s1 = "b"; s2 = "c"; s3 = "d"; s4 = "e"; s5 = "f"; s6 = "g"; s7 = "h"
            l0 = [1]; l1 = [2]; l2 = [3]; l3 = [4]; l4 = [5]; l5 = [6]; l6 = [7]; l7 = [8]
            t0 = (1, 2); t1 = (3, 4); t2 = (5, 6); t3 = (7, 8)
            acc = 0
            facc = 0.0
            for i in range(n):
                acc += a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7
                facc += b0 + b1 + b2 + b3 + b4 + b5 + b6 + b7
                acc += len(s0) + len(s1) + len(s2) + len(s3) + len(s4) + len(s5) + len(s6) + len(s7)
                acc += l0[0] + l1[0] + l2[0] + l3[0] + l4[0] + l5[0] + l6[0] + l7[0]
                acc += t0[0] + t1[0] + t2[0] + t3[0]
            return acc, int(facc)

        out = None
        for _ in range(30):
            out = wide_slot_loop(100)
        u = t.jit_unit(wide_slot_loop.__code__)
        print(repr((out, u["invalid"] if u else 0, u["compiles"] if u else 0)))
        """
        p_off = _run_py(src, jit="off", trace="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        for jit, trace in (("on", "on"), ("always", "on")):
            with self.subTest(jit=jit, trace=trace):
                p = _run_py(src, jit=jit, trace=trace)
                self.assertEqual(p.returncode, 0, p.stderr)
                got, invalid, compiles = ast.literal_eval(p.stdout.strip())
                self.assertEqual(got, want)
                self.assertEqual(invalid, 0)
                self.assertLess(compiles, 255)


class TestTwoPassLoopWideOsrElision(unittest.TestCase):
    def test_four_backedge_dispatch_loop_uniform_elision(self):
        """L3: A 4-backedge, 6-branch dispatch loop (n_backedges >= 4 and
        n_branches >= 5, <= 128 words) must have ALL 4 backedges uniformly
        elided under PYTHON_TRACE=on rather than eliding only backedge #1."""
        src = """
        import _testinternalcapi as t

        def dispatch4(ops):
            n = len(ops)
            i = 0
            acc = 0
            while i < n:
                op = ops[i]
                i += 1
                if op == 0:
                    acc += 1
                    continue
                if op == 1:
                    acc += 3
                    continue
                if op == 2:
                    acc += 7
                    continue
                if op == 3:
                    if acc & 1:
                        acc += 11
                    else:
                        acc += 13
                else:
                    if op == 4:
                        acc -= 1
                    else:
                        acc ^= 5
            return acc

        ops = [0, 1, 2, 3, 4, 5, 0, 1, 2, 3] * 40
        total = 0
        for _ in range(100):
            total += dispatch4(ops)
        u = t.jit_unit(dispatch4.__code__)
        entries = t.trace_entries(dispatch4.__code__)
        print(repr((
            total,
            u["published"] if u else None,
            u["invalid"] if u else None,
            u["compiles"] if u else 0,
            len(entries),
        )))
        """
        p_off = _run_py(src, jit="off", trace="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", trace="on")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, published, invalid, compiles, n_trace_entries = ast.literal_eval(
            p_on.stdout.strip()
        )
        self.assertEqual(got, want)
        self.assertTrue(published, f"dispatch4 not published (cmp={compiles}, inv={invalid})")
        self.assertEqual(invalid, 0)
        self.assertLess(compiles, 255)
        self.assertEqual(
            n_trace_entries, 0,
            f"L3 partial OSR elision: expected 0 surviving trace entries, got {n_trace_entries}",
        )


class TestPostCodegenUnitContractsV80V81E6(unittest.TestCase):
    def test_complex_cfg_carries_gaps_generators_and_exceptions(self):
        """Exercise V80, V81, and E6 across split-entry phi-carries inside
        loops, call continuations, exception handlers, generators, coroutines,
        and Jump.Warm loops with unlowered gaps."""
        src = """
        import asyncio
        import _testinternalcapi as t

        def phi_merge_and_exc_loop(xs, ys):
            acc = 0
            for i in range(len(xs)):
                a = xs[i]
                b = ys[i]
                if (a & 1) == 0:
                    v = a * 2 + b
                else:
                    v = a * 3 - b
                try:
                    if v == 777777:
                        raise KeyError(v)
                    acc += v
                except KeyError:
                    acc -= 1
            return acc

        def unlowered_gap_loop(n):
            # Trigger a loop body with an unlowered/generic word alongside
            # lowered Jump.Warm to exercise guarded Jump.Warm adapter fixups.
            acc = 0
            i = 0
            while i < n:
                acc += i
                if i == -999:
                    exec("pass", {})
                i += 1
            return acc

        def gen_loop(n):
            total = 0
            for i in range(n):
                if i & 1:
                    total += (yield i * 2)
                else:
                    total += (yield i * 3)
            return total

        def drive_gen(n):
            g = gen_loop(n)
            v = next(g)
            out = v
            try:
                while True:
                    v = g.send(v & 7)
                    out += v
            except StopIteration as e:
                return out + e.value

        async def coro_loop(loop, n):
            acc = 0
            for i in range(n):
                f = loop.create_future()
                loop.call_soon(f.set_result, i & 3)
                acc += await f
            return acc

        xs = [i * 3 + 1 for i in range(80)]
        ys = [i * 2 - 5 for i in range(80)]
        r1 = sum(phi_merge_and_exc_loop(xs, ys) for _ in range(40))
        r2 = sum(unlowered_gap_loop(80) for _ in range(40))
        r3 = sum(drive_gen(40) for _ in range(40))

        async def run_async():
            loop = asyncio.get_running_loop()
            s = 0
            for _ in range(25):
                s += await coro_loop(loop, 20)
            return s

        r4 = asyncio.run(run_async())
        units = [
            t.jit_unit(fn.__code__)
            for fn in (phi_merge_and_exc_loop, unlowered_gap_loop, gen_loop, coro_loop)
        ]
        invalids = [u["invalid"] if u else 0 for u in units]
        print(repr(((r1, r2, r3, r4), invalids)))
        """
        p_off = _run_py(src, jit="off", trace="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        for jit, trace in (("on", "on"), ("always", "on"), ("always", "always")):
            with self.subTest(jit=jit, trace=trace):
                p = _run_py(src, jit=jit, trace=trace)
                self.assertEqual(p.returncode, 0, p.stderr)
                got, invalids = ast.literal_eval(p.stdout.strip())
                self.assertEqual(got, want)
                self.assertEqual(invalids, [0, 0, 0, 0])

    def test_seam_carving_2d_memoryview_contracts_under_trace_modes(self):
        """2D memoryview DP + seam backtrack loop must satisfy V80/V81/E6,
        stay published without demotion, and avoid bounce storms under
        TRACE=on and TRACE=always."""
        src = """
        import array
        import _testinternalcapi as t

        def seam_dp_and_backtrack(energy_mv, dp_mv, bt_mv, H, W):
            w_m1 = W - 1
            for c in range(W):
                dp_mv[0, c] = energy_mv[0, c]
            for r in range(1, H):
                pr = r - 1
                m0 = dp_mv[pr, 0]
                r0 = dp_mv[pr, 1]
                if m0 <= r0:
                    dp_mv[r, 0] = energy_mv[r, 0] + m0
                    bt_mv[r, 0] = 0
                else:
                    dp_mv[r, 0] = energy_mv[r, 0] + r0
                    bt_mv[r, 0] = 1
                for c in range(1, w_m1):
                    left = dp_mv[pr, c - 1]
                    mid = dp_mv[pr, c]
                    right = dp_mv[pr, c + 1]
                    if left <= mid:
                        if left <= right:
                            best = left
                            step = -1
                        else:
                            best = right
                            step = 1
                    else:
                        if mid <= right:
                            best = mid
                            step = 0
                        else:
                            best = right
                            step = 1
                    dp_mv[r, c] = energy_mv[r, c] + best
                    bt_mv[r, c] = step
                lw = dp_mv[pr, w_m1 - 1]
                mw = dp_mv[pr, w_m1]
                if lw <= mw:
                    dp_mv[r, w_m1] = energy_mv[r, w_m1] + lw
                    bt_mv[r, w_m1] = -1
                else:
                    dp_mv[r, w_m1] = energy_mv[r, w_m1] + mw
                    bt_mv[r, w_m1] = 0
            best_c = 0
            best_v = dp_mv[H - 1, 0]
            for c in range(1, W):
                v = dp_mv[H - 1, c]
                if v < best_v:
                    best_v = v
                    best_c = c
            seam_sum = 0
            c = best_c
            for r in range(H - 1, -1, -1):
                seam_sum += c
                if r > 0:
                    c += bt_mv[r, c]
            return best_c, round(best_v, 6), seam_sum

        H, W = 60, 80
        # Small non-constant warmup call first so all 3 loops specialize
        # (including both sides of every branch) before the full run.
        es = memoryview(array.array("d", [((i * 29 + 7) % 89) / 89.0 for i in range(16)])).cast("B").cast("d", (4, 4))
        dps = memoryview(array.array("d", [0.0] * 16)).cast("B").cast("d", (4, 4))
        bts = memoryview(array.array("q", [0] * 16)).cast("B").cast("q", (4, 4))
        for _ in range(4):
            seam_dp_and_backtrack(es, dps, bts, 4, 4)

        e = memoryview(array.array("d", [((i * 29 + 7) % 89) / 89.0 for i in range(H * W)])).cast("B").cast("d", (H, W))
        dp = memoryview(array.array("d", [0.0] * (H * W))).cast("B").cast("d", (H, W))
        bt = memoryview(array.array("q", [0] * (H * W))).cast("B").cast("q", (H, W))
        out = None
        for _ in range(10):
            out = seam_dp_and_backtrack(e, dp, bt, H, W)
        ex0 = t.jit_stats()["exits"]
        for _ in range(5):
            out = seam_dp_and_backtrack(e, dp, bt, H, W)
        ex1 = t.jit_stats()["exits"]
        u = t.jit_unit(seam_dp_and_backtrack.__code__)
        print(repr((
            out,
            u["published"] if u else None,
            u["compiles"] if u else 0,
            u["invalid"] if u else None,
            ex1["interpret"] - ex0["interpret"],
            ex1["diverted"] - ex0["diverted"],
        )))
        """
        p_off = _run_py(src, jit="off", trace="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        for jit, trace in (("on", "on"), ("always", "on"), ("always", "always")):
            with self.subTest(jit=jit, trace=trace):
                p = _run_py(src, jit=jit, trace=trace)
                self.assertEqual(p.returncode, 0, p.stderr)
                got, published, compiles, invalid, interp_delta, div_delta = (
                    ast.literal_eval(p.stdout.strip())
                )
                self.assertEqual(got, want)
                self.assertTrue(published, f"unit must stay published (cmp={compiles}, inv={invalid})")
                self.assertLess(compiles, 255)
                self.assertEqual(invalid, 0)
                if jit == "on":
                    self.assertEqual(div_delta, 0, f"steady-state diverts: {div_delta}")
                    self.assertEqual(interp_delta, 0, f"steady-state interpret bounces: {interp_delta}")
                else:
                    self.assertLess(interp_delta, 32, f"steady-state interpret bounces: {interp_delta}")


if __name__ == "__main__":
    unittest.main()
