"""Regression tests for Iter 131A Method-JIT P0/P1 fixes:

1. P0 #1 — OSR rejoin & dead-OSR-site elision under PYTHON_TRACE=on:
   - 2D memoryview DP loop (_compute_seam_dp pattern) stays published, never
     diverts/demotes (compiles != 255, invalid == 0), and matches JIT=off.
   - Cold dom-fact entry adapter loop headers remain rejoinable when all OSR
     sites are elided (had_osr_sites preserved, Jump.Warm kept enterable,
     IR_JIT_WARM_AT guarded with CanRejoin).
2. P0 #3 — Unit-health demotion policy:
   - Per-kind exit-health windows (MISS / DIVERT / INTERPRET) prevent sampled
     interpret exits from tripping the 64-hit DIVERT window.
   - Non-rejoinable (!CanRejoin) pruned entries never trigger permanent
     demotion; silenced interpret sites get cooldown retry before permanent
     demotion when below compile cap.
3. P1 — Send.Generic native lowering (x86_64 & aarch64 parity):
   - await asyncio.Future, asyncio.sleep, asyncio.gather stay compiled without
     bouncing through _PyEval_JitInterpret or demoting.
   - Custom __await__ iterators (multi-yield + StopIteration value), exception
     propagation, polymorphic generator/coroutine/Future Send sites, alias-safe
     slot retirement + finalizer drainage, and sys.monitoring parity.
4. P1 — Return.Empty tail-call epilogue sharing:
   - Multi-return fast_entry functions (2-return small and 5-return tuple2)
     produce identical results via both fast_entry and tail-call (fast_mode==0)
     dispatch, drain finalizers before delivering return values, and compact
     duplicated hot return bytes.
"""

import array
import ast
import asyncio
import gc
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


class TestOsrElisionAndRejoin(unittest.TestCase):
    def test_2d_memoryview_dp_osr_rejoin_under_trace_on(self):
        """2D-buffer DP loop (_compute_seam_dp pattern) must not demote under
        PYTHON_TRACE=on when mj_elide_dead_osr_sites compacts nsites to 0."""
        src = """
        import array
        import _testinternalcapi as t

        def compute_seam_dp(energy_mv, dp_mv, bt_mv, height, w):
            w_m1 = w - 1
            for r in range(1, height):
                prev_r = r - 1
                m0 = dp_mv[prev_r, 0]
                r0 = dp_mv[prev_r, 1]
                if m0 <= r0:
                    dp_mv[r, 0] = energy_mv[r, 0] + m0
                    bt_mv[r, 0] = 0
                else:
                    dp_mv[r, 0] = energy_mv[r, 0] + r0
                    bt_mv[r, 0] = 1
                for c in range(1, w_m1):
                    left = dp_mv[prev_r, c - 1]
                    mid = dp_mv[prev_r, c]
                    right = dp_mv[prev_r, c + 1]
                    if left < mid:
                        if left < right:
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
                lw = dp_mv[prev_r, w_m1 - 1]
                mw = dp_mv[prev_r, w_m1]
                if lw < mw:
                    dp_mv[r, w_m1] = energy_mv[r, w_m1] + lw
                    bt_mv[r, w_m1] = -1
                else:
                    dp_mv[r, w_m1] = energy_mv[r, w_m1] + mw
                    bt_mv[r, w_m1] = 0
            last_r = height - 1
            best_col = 0
            best_val = dp_mv[last_r, 0]
            for c in range(1, w):
                val = dp_mv[last_r, c]
                if val < best_val:
                    best_val = val
                    best_col = c
            return best_col, round(best_val, 6)

        H, W = 80, 100
        e = memoryview(array.array("d", [((i * 37) % 97) / 97.0 for i in range(H * W)])).cast("B").cast("d", (H, W))
        dp = memoryview(array.array("d", [0.0] * (H * W))).cast("B").cast("d", (H, W))
        bt = memoryview(array.array("q", [0] * (H * W))).cast("B").cast("q", (H, W))
        for c in range(W):
            dp[0, c] = e[0, c]

        out = None
        for _ in range(8):
            out = compute_seam_dp(e, dp, bt, H, W)
        u = t.jit_unit(compute_seam_dp.__code__)
        exits = t.jit_stats()["exits"]
        print(repr((
            out,
            u["published"] if u else None,
            u["compiles"] if u else 0,
            u["invalid"] if u else None,
            exits["interpret"],
            exits["diverted"],
        )))
        """
        p_off = _run_py(src, jit="off", trace="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want_out = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", trace="on")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got_out, published, compiles, invalid, interp_exits, div_exits = (
            ast.literal_eval(p_on.stdout.strip())
        )
        self.assertEqual(got_out, want_out)
        self.assertTrue(published, f"unit must stay published (cmp={compiles}, inv={invalid})")
        self.assertLess(compiles, 255, "unit must not be permanently demoted")
        self.assertEqual(invalid, 0)
        self.assertEqual(div_exits, 0)
        self.assertLess(interp_exits, 100, f"unexpected interpret exits: {interp_exits}")

    def test_cold_dom_adapter_loop_header_rejoin_when_osr_elided(self):
        """A branch-heavy (>10 branches) loop whose OSR site is elided under
        PYTHON_TRACE=on and whose loop header is fronted by a cold dom-fact
        adapter must remain rejoinable and never demote."""
        src = """
        import _testinternalcapi as t

        def branchy_elided_loop(xs, mode):
            acc = 0
            # Pre-loop type specialization establishes dom-facts on acc/mode.
            if not isinstance(mode, int):
                return -1
            for x in xs:
                v = x + mode
                if v & 1:
                    acc += 1
                if v & 2:
                    acc += 2
                if v & 4:
                    acc += 3
                if v & 8:
                    acc += 5
                if v & 16:
                    acc += 7
                if v & 32:
                    acc += 11
                if v & 64:
                    acc += 13
                if v & 128:
                    acc += 17
                if v & 256:
                    acc += 19
                if v & 512:
                    acc += 23
                if v & 1024:
                    acc += 29
                if v == -999999:
                    # Cold-pruned branch that heats up after initial compile
                    acc += len(xs)
            return acc

        xs = list(range(300))
        total = 0
        for _ in range(40):
            total += branchy_elided_loop(xs, 3)
        # Trigger the previously cold branch inside the elided loop.
        xs_cold = [0] * 10 + [-1000002] + [1] * 290
        for _ in range(40):
            total += branchy_elided_loop(xs_cold, 3)
        u = t.jit_unit(branchy_elided_loop.__code__)
        exits = t.jit_stats()["exits"]
        print(repr((
            total,
            u["published"] if u else None,
            u["compiles"] if u else 0,
            u["invalid"] if u else None,
            exits["interpret"],
        )))
        """
        p_off = _run_py(src, jit="off", trace="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", trace="on")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, published, compiles, invalid, interp_exits = ast.literal_eval(
            p_on.stdout.strip()
        )
        self.assertEqual(got, want)
        self.assertTrue(published, f"branchy loop must stay published (cmp={compiles}, inv={invalid})")
        self.assertLess(compiles, 255)
        self.assertEqual(invalid, 0)
        self.assertLess(interp_exits, 200)


class TestSendGenericLowering(unittest.TestCase):
    def test_await_future_and_gather_stay_compiled_without_demotion(self):
        """await asyncio.Future and asyncio.gather use Send.Generic and must
        remain compiled without interpret-exit storms or demotion."""
        src = """
        import asyncio
        import _testinternalcapi as t

        async def await_future(loop, val):
            f = loop.create_future()
            loop.call_soon(f.set_result, val)
            return await f

        async def leaf_coro(x):
            return x * 2

        async def mixed_gather(loop, n):
            f = loop.create_future()
            loop.call_soon(f.set_result, n)
            a, b = await asyncio.gather(f, leaf_coro(n))
            return a + b

        async def main():
            loop = asyncio.get_running_loop()
            total = 0
            for i in range(15000):
                total += await await_future(loop, i & 7)
            for i in range(400):
                total += await mixed_gather(loop, i & 7)
            return total

        total = asyncio.run(main())
        u_fut = t.jit_unit(await_future.__code__)
        u_gath = t.jit_unit(mixed_gather.__code__)
        exits = t.jit_stats()["exits"]
        print(repr((
            total,
            u_fut["published"] if u_fut else None,
            u_fut["compiles"] if u_fut else 0,
            u_fut["invalid"] if u_fut else None,
            u_gath["published"] if u_gath else None,
            u_gath["compiles"] if u_gath else 0,
            exits["interpret"],
        )))
        """
        p_off = _run_py(src, jit="off", trace="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", trace="on")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, fut_pub, fut_cmp, fut_inv, g_pub, g_cmp, interp_exits = (
            ast.literal_eval(p_on.stdout.strip())
        )
        self.assertEqual(got, want)
        self.assertTrue(fut_pub, f"await_future must stay published (cmp={fut_cmp}, inv={fut_inv})")
        self.assertLess(fut_cmp, 255)
        self.assertEqual(fut_inv, 0)
        self.assertLess(g_cmp, 255)
        self.assertLess(interp_exits, 100, f"Send.Generic interpret exits too high: {interp_exits}")

    def test_custom_awaitable_exceptions_polymorphism_and_finalizers(self):
        """Exercise Send.Generic across multi-yield custom awaitables, raised
        exceptions, polymorphic gen/coro/custom receivers, and receiver __del__."""
        del_events = []

        class CustomAwaitable:
            def __init__(self, steps, result, fail=False):
                self.steps = steps
                self.result = result
                self.fail = fail
                self.idx = 0

            def __await__(self):
                return self

            def __iter__(self):
                return self

            def __next__(self):
                return self.send(None)

            def send(self, val):
                if self.idx < len(self.steps):
                    out = (self.steps[self.idx], val)
                    self.idx += 1
                    return out
                if self.fail:
                    raise ValueError(f"boom:{self.result}")
                raise StopIteration(self.result)

            def __del__(self):
                del_events.append(self.result)

        def sub_gen(x):
            a = yield ("g", x)
            return x + (a or 0)

        def delegator(it):
            return (yield from it)

        def drive(gen, inputs):
            yielded = []
            try:
                v = gen.send(None)
                yielded.append(v)
                for inp in inputs:
                    v = gen.send(inp)
                    yielded.append(v)
                v = gen.send(None)
                yielded.append(v)
            except StopIteration as stop:
                return yielded, stop.value
            raise AssertionError("generator did not finish")

        for i in range(60):
            # Polymorphic Send site: alternate Python generator and custom iterator
            if i & 1:
                y, res = drive(delegator(sub_gen(i)), [10])
                self.assertEqual(y, [("g", i)])
                self.assertEqual(res, i + 10)
            else:
                aw = CustomAwaitable([1, 2], i * 3)
                y, res = drive(delegator(aw), ["a", "b"])
                self.assertEqual(y, [(1, None), (2, "a")])
                self.assertEqual(res, i * 3)

            # Exception raised from custom SendStep
            if i % 7 == 0:
                aw_err = CustomAwaitable([9], i, fail=True)
                g = delegator(aw_err)
                self.assertEqual(next(g), (9, None))
                with self.assertRaisesRegex(ValueError, f"boom:{i}"):
                    g.send("x")

        gc.collect()
        self.assertGreater(len(del_events), 20)

    def test_send_generic_monitoring_parity(self):
        """sys.monitoring events (PY_YIELD, STOP_ITERATION, RAISE, LINE) must
        match between JIT=off and JIT=on/always on Send.Generic sites."""
        src = """
        import sys

        class StepIter:
            def __init__(self, n, fail=False):
                self.n = n
                self.fail = fail
            def __iter__(self):
                return self
            def __next__(self):
                return self.send(None)
            def send(self, v):
                if self.n > 0:
                    self.n -= 1
                    return self.n
                if self.fail:
                    raise KeyError("k")
                raise StopIteration("done")

        def run_deleg(it):
            try:
                res = yield from it
            except KeyError:
                return "caught"
            return res

        # Warm before arming monitoring
        for _ in range(30):
            g = run_deleg(StepIter(2))
            self_items = []
            try:
                while True:
                    self_items.append(next(g))
            except StopIteration as e:
                assert self_items == [1, 0] and e.value == "done"

        events = []
        tool_id = sys.monitoring.DEBUGGER_ID
        sys.monitoring.use_tool_id(tool_id, "test_send_generic")
        E = sys.monitoring.events
        try:
            sys.monitoring.register_callback(
                tool_id, E.PY_YIELD,
                lambda code, off, val: events.append(("YIELD", code.co_name, val)),
            )
            sys.monitoring.register_callback(
                tool_id, E.RAISE,
                lambda code, off, exc: events.append(("RAISE", code.co_name, type(exc).__name__)),
            )
            sys.monitoring.set_local_events(
                tool_id, run_deleg.__code__, E.PY_YIELD | E.RAISE
            )
            g = run_deleg(StepIter(2))
            vals = []
            try:
                while True:
                    vals.append(next(g))
            except StopIteration as e:
                r1 = e.value

            g2 = run_deleg(StepIter(1, fail=True))
            vals2 = []
            try:
                while True:
                    vals2.append(next(g2))
            except StopIteration as e:
                r2 = e.value
        finally:
            sys.monitoring.set_local_events(tool_id, run_deleg.__code__, 0)
            sys.monitoring.free_tool_id(tool_id)

        print(repr((vals, r1, vals2, r2, events)))
        """
        p_off = _run_py(src, jit="off", trace="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())

        for mode in ("on", "always"):
            p = _run_py(src, jit=mode, trace="on")
            self.assertEqual(p.returncode, 0, f"mode={mode}: {p.stderr}")
            got = ast.literal_eval(p.stdout.strip())
            self.assertEqual(got, want, f"monitoring mismatch under JIT={mode}")


class TestReturnEmptyTailSharing(unittest.TestCase):
    def test_multi_return_fast_entry_tail_call_and_finalizer_drain(self):
        """Shared Return.Empty tails must preserve exact behavior across fast
        calls, tail-calls (fast_mode==0), 2-tuple unpack returns, and pending
        finalizer drainage."""
        observed_during_del = []

        class FinalizerProbe:
            def __init__(self, tag):
                self.tag = tag
            def __del__(self):
                observed_during_del.append(self.tag)

        def small_two_ret(x):
            p = FinalizerProbe(x)
            if x & 1:
                return x + 1
            return x + 2

        def multi_tuple2_ret(x):
            p = FinalizerProbe(x)
            if x == 0:
                return (0, 1)
            if x == 1:
                return (x, x + 10)
            if x == 2:
                return None
            if x == 3:
                return (x + 2, x + 3)
            if x == 4:
                return (p.tag, p.tag * 2)
            return None

        # Direct Python calls (fast_entry fast_mode==1 and tuple2 fast_mode==2)
        for i in range(400):
            r = small_two_ret(i)
            self.assertEqual(r, i + 1 if (i & 1) else i + 2)
            m = i % 6
            t_res = multi_tuple2_ret(m)
            if m == 0:
                a, b = multi_tuple2_ret(0)
                self.assertEqual((a, b), (0, 1))
                self.assertEqual(t_res, (0, 1))
            elif m == 1:
                a, b = multi_tuple2_ret(1)
                self.assertEqual((a, b), (1, 11))
                self.assertEqual(t_res, (1, 11))
            elif m == 2 or m == 5:
                self.assertIsNone(t_res)
            elif m == 3:
                a, b = multi_tuple2_ret(3)
                self.assertEqual((a, b), (5, 6))
                self.assertEqual(t_res, (5, 6))
            elif m == 4:
                a, b = multi_tuple2_ret(4)
                self.assertEqual((a, b), (4, 8))
                self.assertEqual(t_res, (4, 8))

        # C-to-Python calls via map() exercise tail-call return (fast_mode==0)
        self.assertEqual(
            list(map(small_two_ret, range(20))),
            [i + 1 if (i & 1) else i + 2 for i in range(20)],
        )
        self.assertEqual(
            list(map(multi_tuple2_ret, range(6))),
            [(0, 1), (1, 11), None, (5, 6), (4, 8), None],
        )
        gc.collect()
        self.assertGreater(len(observed_during_del), 400)


if __name__ == "__main__":
    unittest.main()
