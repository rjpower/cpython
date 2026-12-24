"""Behavioral tests for Track 49C: process-age JitBudget spend-band triggers,
benefit-rate callee-dominated loop deferral, and high-exit unit demotion.

Covers:
1. Process-age JitBudget & OR-based spend-band escalation: short-process
   multi-function compile bursts engage spend_band >= 1 promptly after the
   small grace floor (well before 28 compiles / 448 KiB), bounding compile
   volume, while steady-state elapsed time amortizes spend_band back to 0
   and small hot compute kernels stay in Band 0 at FULL effort.
2. Benefit-rate deferral: C/callee-dominated loops with high ns/event
   (e.g. bulk base64 encode/decode over large buffers) defer compilation
   well past base warmup (1024) and cap optimization effort when compiled,
   whereas fast pure-Python compute loops compile promptly at FULL effort.
3. Unit-health demotion arbiter:
   - Broken inlined-callee miss storms (asyncio eager-task gather /
     ensure_future pattern) attribute orphaned misses to the live compiled
     caller and demote instead of bleeding hundreds of thousands of misses.
   - Sustained post-cap diverted-exit storms demote/unpublish cleanly so
     steady-state diverted exits drop to zero.
   - Sustained unrepairable / post-cap interpret-exit storms demote cleanly
     instead of remaining silenced in place bleeding exits forever.
4. PYTHON_JIT=always test mode remains unaffected (compiles immediately at
   warmup=1 without deferral or demotion).
"""

import ast
import os
import subprocess
import sys
import textwrap
import unittest

from test.support import cpython_only, import_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "jit_stats"):
    raise unittest.SkipTest("method JIT is compiled out")


def _run_py(src, *, jit="on", trace="off", extra_args=(), timeout=60):
    env = os.environ.copy()
    env["PYTHON_JIT"] = jit
    env["PYTHON_TRACE"] = trace
    env.pop("PYTHON_JIT_WARMUP", None)
    env.pop("PYTHON_JIT_WARMUP_OVER", None)
    env.pop("PYTHON_JIT_CODE_BUDGET", None)
    env.pop("PYTHON_JIT_TIER1_WARMUP", None)
    env.pop("PYTHON_JIT_ANNOTATE", None)
    env.pop("PYTHON_METHOD_DUMP", None)
    env.pop("PYTHON_METHOD_FILTER", None)
    cmd = [sys.executable, "-S", *extra_args, "-c", textwrap.dedent(src)]
    return subprocess.run(
        cmd,
        env=env,
        capture_output=True,
        text=True,
        timeout=timeout,
    )


@cpython_only
class TestIter49CPolicyBudgetAndDemotion(unittest.TestCase):

    def test_process_age_spend_band_engages_early_on_short_burst(self):
        # Under a fresh short process, compiling a burst of cold multi-branch
        # functions must trigger Band >= 1 well before the legacy 28-compile /
        # 448 KiB AND floor, while a small 1-function compute kernel stays in
        # Band 0 at FULL effort and steady-state elapsed time amortizes back
        # to Band 0.
        src = """
        import time
        import _testinternalcapi as t

        def compute_kernel(n):
            acc = 0
            for i in range(n):
                acc += (i * 3) ^ (i >> 1)
            return acc

        r_kernel = compute_kernel(2000)
        u_kernel = t.jit_unit(compute_kernel.__code__)
        sb_after_kernel = t.jit_stats()["spend_band"]
        eff_kernel = u_kernel["effort"] if u_kernel else None

        def make_cold_fn(idx):
            lines = [f"def burst_{idx}(n, d):"]
            lines.append("    acc = 0")
            lines.append("    for i in range(n):")
            lines.append("        x = i & 7")
            for k in range(6):
                lines.append(f"        if x == {k}:")
                lines.append(f"            acc += d.get('k', {k}) + {idx + k}")
            lines.append("    return acc")
            ns = {}
            exec("\\n".join(lines), ns)
            return ns[f"burst_{idx}"]

        d = {"k": 7}
        enter_compiles = None
        enter_live = None
        for idx in range(25):
            fn = make_cold_fn(idx)
            fn(1100, d)
            st = t.jit_stats()
            if st["spend_band"] >= 1:
                enter_compiles = st["compiles"]
                enter_live = st["hot_bytes"] + st["cold_bytes"]
                break

        st_storm = t.jit_stats()
        wait_s = min(max((st_storm["total_compile_us"] / 1e6) * 20.0, 0.08), 4.0)
        time.sleep(wait_s)
        sb_amortized = t.jit_stats()["spend_band"]

        print(repr((
            r_kernel,
            u_kernel is not None,
            eff_kernel,
            sb_after_kernel,
            enter_compiles,
            enter_live,
            st_storm["spend_band"],
            sb_amortized,
        )))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want_r = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        (got_r, kernel_compiled, eff_kernel, sb_kernel,
         enter_compiles, enter_live, sb_storm, sb_amortized) = ast.literal_eval(
            p_on.stdout.strip()
        )
        self.assertEqual(got_r, want_r)
        self.assertTrue(kernel_compiled, "hot compute kernel must compile")
        self.assertEqual(eff_kernel, "full", "hot compute kernel must reach FULL")
        self.assertEqual(sb_kernel, 0, "1-function workload must stay in Band 0")
        self.assertIsNotNone(enter_compiles, "short-process burst must enter Band >= 1")
        self.assertLess(
            enter_compiles, 20,
            f"OR-based process-age budget must engage before 20 compiles (got {enter_compiles})",
        )
        self.assertGreaterEqual(sb_storm, 1)
        self.assertEqual(sb_amortized, 0, "elapsed steady-state time must amortize back to Band 0")

    def test_benefit_rate_defers_callee_dominated_loop_but_admits_fast_loop(self):
        # A C/callee-dominated wrapper loop (bulk base64 encode/decode taking
        # >> 15 us/iter) must defer well past base warmup (1024), while a fast
        # pure-Python compute loop (even with a fast helper call) compiles
        # promptly at 1024 with FULL effort.
        src = """
        import base64
        import _testinternalcapi as t

        DATA = b"abcdefgh" * 8192  # 64 KiB bulk C-kernel payload
        ENC = base64.b64encode(DATA)

        def c_dominated_wrapper(iters):
            acc = 0
            for _ in range(iters):
                out = base64.b64encode(DATA)
                dec = base64.b64decode(ENC)
                acc += len(out) + len(dec)
            return acc

        def fast_helper(x):
            return (x * 5 + 3) & 0xFFFF

        def fast_compute_loop(iters):
            acc = 0
            for i in range(iters):
                acc += fast_helper(i)
            return acc

        r_fast = fast_compute_loop(1200)
        u_fast = t.jit_unit(fast_compute_loop.__code__)

        # Run 1200 iterations of the C-dominated loop (past base warmup=1024,
        # well below the 12x deferred threshold = 12288).
        r_slow = c_dominated_wrapper(1200)
        u_slow = t.jit_unit(c_dominated_wrapper.__code__)
        heat_slow = t.jit_heat(c_dominated_wrapper.__code__)[0]

        print(repr((
            r_fast,
            r_slow,
            u_fast is not None,
            u_fast["effort"] if u_fast else None,
            u_slow is not None,
            heat_slow,
        )))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want_fast, want_slow = ast.literal_eval(p_off.stdout.strip())[:2]

        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got_fast, got_slow, fast_ok, fast_eff, slow_compiled, heat_slow = ast.literal_eval(
            p_on.stdout.strip()
        )
        self.assertEqual(got_fast, want_fast)
        self.assertEqual(got_slow, want_slow)
        self.assertTrue(fast_ok, "fast pure-Python compute loop must compile promptly")
        self.assertEqual(fast_eff, "full", "fast compute loop must compile at FULL effort")
        self.assertFalse(
            slow_compiled,
            f"C-dominated base64 loop must defer past 1200 iters (heat={heat_slow})",
        )
        self.assertGreaterEqual(heat_slow, 1200)

    def test_inlined_callee_miss_storm_demotes_async_tree_eager(self):
        # Reproduce the async_tree_eager pattern where ensure_future inlines
        # isfuture's hasattr(obj.__class__, '_asyncio_future_blocking'):
        # orphaned inlined-callee misses must be attributed to the live
        # compiled caller and demote it so steady-state miss exits stop
        # bleeding instead of reaching tens/hundreds of thousands.
        src = """
        import asyncio
        import _testinternalcapi as t

        class AsyncTree:
            async def mock_io_call(self):
                return 1

            async def recurse_with_gather(self, depth):
                if depth == 0:
                    return await self.mock_io_call()
                coros = [self.recurse_with_gather(depth - 1) for _ in range(6)]
                return sum(await asyncio.gather(*coros))

        async def main():
            loop = asyncio.get_running_loop()
            loop.set_task_factory(asyncio.eager_task_factory)
            tree = AsyncTree()
            r1 = await tree.recurse_with_gather(5)
            r2 = await tree.recurse_with_gather(5)
            r3 = await tree.recurse_with_gather(5)
            m_mid = t.jit_stats()["exits"]["miss"]
            r4 = await tree.recurse_with_gather(5)
            m_end = t.jit_stats()["exits"]["miss"]
            return (r1 + r2 + r3 + r4, m_mid, m_end - m_mid)

        res = asyncio.run(main())
        u_ef = t.jit_unit(asyncio.tasks.ensure_future.__code__)
        print(repr((
            res,
            u_ef["published"] if u_ef else None,
            u_ef["invalid"] if u_ef else None,
        )))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0][0]

        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        (got, m_mid, m_steady), ef_pub, ef_inv = ast.literal_eval(p_on.stdout.strip())
        self.assertEqual(got, want)
        # Before Track 49C, m_mid + m_steady was ~23,900 misses (~16,000 in
        # the second+third trees alone).  After demotion, steady-state misses
        # must collapse near zero.
        self.assertLess(
            m_steady, 200,
            f"steady-state async_tree_eager misses must stop after demotion (mid={m_mid}, steady={m_steady}, ef_pub={ef_pub}, ef_inv={ef_inv})",
        )
        self.assertLess(
            m_mid + m_steady, 3000,
            f"total async_tree_eager misses must stay bounded (mid={m_mid}, steady={m_steady})",
        )

    def test_post_cap_diverted_exit_storm_demotes_cleanly(self):
        # Exhaust a function's compile & divert-repair caps via polymorphic
        # specialization transitions, then trigger one more arm change on a
        # hot word so it bleeds _PyEval_JitDiverted exits.  The demotion
        # arbiter must unpublish/demote the unit so steady-state diverted
        # exits drop to zero while results remain exact.
        src = """
        import _testinternalcapi as t

        class A:
            def __init__(self, v): self.x = v
        class B:
            def __init__(self, v): self.y = 0; self.x = v
        class C:
            def __init__(self, v): self.a = 0; self.b = 0; self.x = v
        class D:
            def __init__(self, v): self.a = 0; self.b = 0; self.c = 0; self.x = v
        class E:
            def __init__(self, v): self.a = 0; self.b = 0; self.c = 0; self.d = 0; self.x = v
        class F:
            def __init__(self, v): self.a = 0; self.b = 0; self.c = 0; self.d = 0; self.e = 0; self.x = v
        class G:
            def __init__(self, v): self.a = 0; self.b = 0; self.c = 0; self.d = 0; self.e = 0; self.f = 0; self.x = v

        def poly_storm(objs, n):
            s = 0
            for _ in range(n):
                for o in objs:
                    s += o.x
            return s

        # Phase 1: burn compile cap + divert repair cap across distinct shapes.
        total = 0
        for cls in (A, B, C, D, E):
            batch = [cls(1), cls(2)]
            for _ in range(40):
                total += poly_storm(batch, 64)

        # Phase 2: push a new shape + polymorphic mix to force post-cap
        # diverted exits if the unit is still published.
        mixed = [A(1), B(2), C(3), D(4), E(5), F(6), G(7)]
        for _ in range(120):
            total += poly_storm(mixed, 64)

        # Phase 3: steady state must NOT bleed thousands of diverted exits.
        d0 = t.jit_stats()["exits"]["diverted"]
        for _ in range(80):
            total += poly_storm(mixed, 64)
        d1 = t.jit_stats()["exits"]["diverted"]

        u = t.jit_unit(poly_storm.__code__)
        print(repr((
            total,
            d1 - d0,
            u["compiles"] if u else 0,
            u["published"] if u else None,
        )))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, steady_div, compiles, published = ast.literal_eval(p_on.stdout.strip())
        self.assertEqual(got, want)
        self.assertEqual(
            steady_div, 0,
            f"steady-state diverted exits must drop to 0 (got {steady_div}, compiles={compiles}, pub={published})",
        )

    def test_post_cap_interpret_exit_storm_demotes_cleanly(self):
        # Exhaust a unit's compile + interpret-repair caps by sequentially
        # heating cold-pruned branches, then heat one more cold-pruned branch
        # so the unit bleeds sustained post-cap _PyEval_JitInterpret exits.
        # The demotion arbiter must unpublish/demote the unit so steady-state
        # interpret exits drop to zero.
        src = """
        import types
        import _testinternalcapi as t

        G = 0

        def multi_cold_branch(n, mode, d):
            acc = 0
            for i in range(n):
                if mode == 0:
                    acc += i + 1
                elif mode == 1:
                    acc += d.get("a", 1) + i
                elif mode == 2:
                    acc += d.get("b", 2) + i
                elif mode == 3:
                    acc += d.get("c", 3) + i
                elif mode == 4:
                    acc += d.get("d", 4) + i
                elif mode == 5:
                    acc += d.get("e", 5) + i
                else:
                    acc += G + d.get("f", 6) + i
            return acc

        d = {"a": 10, "b": 20, "c": 30, "d": 40, "e": 50, "f": 60}
        total = 0
        # Exhaust initial compile + spec/interpret repairs up to hard_cap (5).
        for mode, reps in ((0, 30), (1, 60), (2, 120), (3, 120), (4, 120), (5, 120)):
            for _ in range(reps):
                total += multi_cold_branch(64, mode, d)

        # Trigger a sustained post-cap _PyEval_JitInterpret exit storm via an
        # alternate globals binding on the same code object at hard_cap -> the
        # demotion arbiter must unpublish/demote the unit cleanly.
        f_alt = types.FunctionType(multi_cold_branch.__code__, {"G": 0})
        for _ in range(3000):
            total += f_alt(64, 6, d)

        # Steady-state calls must stop bleeding interpret exits via demotion.
        ex0 = t.jit_stats()["exits"]["interpret"]
        for _ in range(60):
            total += f_alt(64, 6, d)
        ex1 = t.jit_stats()["exits"]["interpret"]

        u = t.jit_unit(multi_cold_branch.__code__)
        print(repr((
            total,
            ex1 - ex0,
            u["published"] if u else None,
            u["invalid"] if u else None,
            u["compiles"] if u else 0,
        )))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, steady_interp, published, invalid, compiles = ast.literal_eval(
            p_on.stdout.strip()
        )
        self.assertEqual(got, want)
        self.assertEqual(
            steady_interp, 0,
            f"post-cap interpret-exit storm must demote unit (steady={steady_interp}, pub={published}, inv={invalid}, compiles={compiles})",
        )
        self.assertFalse(published, "demoted unit must be unpublished")
        self.assertNotEqual(invalid, 0, "demoted unit must carry invalid/demoted flags")

    def test_jit_always_unaffected_by_rate_deferral_and_demotion(self):
        # PYTHON_JIT=always is a forced-compile test mode: even C-dominated
        # loops must compile immediately at warmup=1 and never defer or demote.
        src = """
        import base64
        import _testinternalcapi as t

        DATA = b"xyz12345" * 4096

        def always_slow_wrapper(iters):
            acc = 0
            for _ in range(iters):
                acc += len(base64.b64encode(DATA))
            return acc

        r = always_slow_wrapper(3)
        u = t.jit_unit(always_slow_wrapper.__code__)
        print(repr((
            r,
            u is not None,
            u["published"] if u else False,
            u["effort"] if u else None,
        )))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_always = _run_py(src, jit="always", trace="off")
        self.assertEqual(p_always.returncode, 0, p_always.stderr)
        got, compiled, published, effort = ast.literal_eval(p_always.stdout.strip())
        self.assertEqual(got, want)
        self.assertTrue(compiled, "PYTHON_JIT=always must compile immediately")
        self.assertTrue(published, "PYTHON_JIT=always unit must remain published")
        self.assertEqual(effort, "full", "PYTHON_JIT=always must keep FULL effort")


if __name__ == "__main__":
    unittest.main()
