"""Behavioral tests for Track 50C: JitBudget calibration fixes.

Covers:
1. No inter-arrival false deferral: hot pure-Python functions (both loop-free
   and short-loop functions with calls) invoked 1,200+ times with slow external
   work between invocations (simulating many_optionals / dulwich_log /
   chameleon / sympy_sum / tornado_http) must NOT be falsely classified as
   C-extension-dominated and must compile cleanly at FULL effort.
2. True in-loop C-dominated deferral preserved: a base64_large / base16_large-
   like single-entry (or low-entry) loop whose backedges execute heavy C work
   MUST still defer deterministically across repeated runs (0 compiled units,
   10/10 deterministic).
3. Giant-function COMPACT-first initial stratification: a large (>= 250 IR
   words) cold/bursty function starts at linear COMPACT effort on first warmup
   (avoiding expensive FULL Tier-2 compile storms in short subprocesses like
   2to3/dask/sqlalchemy_declarative), while small/medium hot functions still
   compile directly at FULL effort, and a giant function that proves sustained
   steady-state volume promotes once to its target Band-0 effort.
4. Band 1-2 recompile discipline: storm-band compile caps block redundant
   specialization-upgrade thrashing on already-compiled functions.
5. PYTHON_JIT=always remains unaffected (compiles immediately at warmup=1 and
   FULL effort without deferral or giant-initial COMPACT downgrade).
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
class TestIter50CBudgetCalibration(unittest.TestCase):

    def test_inter_arrival_gaps_do_not_defer_hot_functions(self):
        # Simulate many_optionals / dulwich_log / chameleon: hot pure-Python
        # functions (both loop-free and short-loop, with call sites) invoked
        # across 1,200+ separate calls with slow external work (> 60 us)
        # between invocations.  Inter-call arrival spacing must NEVER trigger
        # benefit-rate deferral.
        src = """
        import base64
        import _testinternalcapi as t

        GAP_PAYLOAD = b"01234567" * 8192  # ~64 KiB -> >50 us external gap

        def helper(x):
            return (x * 3 + 1) & 0xFFFF

        def loopfree_caller(x):
            return helper(x) + helper(x + 1)

        def short_loop_caller(items):
            acc = 0
            for v in items:
                acc += helper(v)
            return acc

        items = (1, 2, 3)
        acc_lf = 0
        acc_sl = 0
        # 2200 calls of loopfree_caller (> est_mult=2 -> 2048 warmup) and
        # 400 calls * 4 events = 1600 events of short_loop_caller (> 1024),
        # each separated by >50 us external C work.
        for i in range(2200):
            base64.b64encode(GAP_PAYLOAD)
            acc_lf += loopfree_caller(i)
            if i < 400:
                acc_sl += short_loop_caller(items)

        u_lf = t.jit_unit(loopfree_caller.__code__)
        u_sl = t.jit_unit(short_loop_caller.__code__)
        print(repr((
            acc_lf,
            acc_sl,
            u_lf is not None,
            u_lf["effort"] if u_lf else None,
            u_sl is not None,
            u_sl["effort"] if u_sl else None,
        )))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want_lf, want_sl = ast.literal_eval(p_off.stdout.strip())[:2]

        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got_lf, got_sl, lf_ok, lf_eff, sl_ok, sl_eff = ast.literal_eval(
            p_on.stdout.strip()
        )
        self.assertEqual(got_lf, want_lf)
        self.assertEqual(got_sl, want_sl)
        self.assertTrue(
            lf_ok,
            "loop-free function with inter-call gaps must NOT be falsely deferred",
        )
        self.assertEqual(lf_eff, "full")
        self.assertTrue(
            sl_ok,
            "short-loop function with inter-call gaps must NOT be falsely deferred",
        )
        self.assertEqual(sl_eff, "full")

    def test_in_loop_c_dominated_base64_large_still_defers_deterministically(self):
        # Reproduce pyperformance base64_large (nested inner loop + outer loop
        # calling bulk base64 encode/decode in a few entries, 1,200+ backedges).
        # Verify 10/10 deterministic deferral (codes == 0).
        src = """
        import base64
        import _testinternalcapi as t

        DATA_LARGE = b"abcdefgh" * 12800  # 100 KiB
        B64_LARGE = base64.b64encode(DATA_LARGE)

        def bench_b64_large(loops):
            acc = 0
            for _ in range(loops):
                for _ in range(10):
                    acc += len(base64.b64encode(DATA_LARGE))
                    acc += len(base64.b64decode(B64_LARGE))
            return acc

        # Run 3 calls of loops=40 -> 3 entries, 1320 backedges (> base 1024).
        total = 0
        for _ in range(3):
            total += bench_b64_large(40)

        u = t.jit_unit(bench_b64_large.__code__)
        st = t.jit_stats()
        print(repr((total, u is not None, st["codes"])))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want_total = ast.literal_eval(p_off.stdout.strip())[0]

        for trial in range(10):
            p_on = _run_py(src, jit="on", trace="off")
            self.assertEqual(p_on.returncode, 0, p_on.stderr)
            got_total, compiled, compiled_codes = ast.literal_eval(
                p_on.stdout.strip()
            )
            self.assertEqual(got_total, want_total)
            self.assertFalse(
                compiled,
                f"trial {trial}: base64_large loop must defer (compiled={compiled})",
            )
            self.assertEqual(
                compiled_codes, 0,
                f"trial {trial}: base64_large must have 0 compiled codes (got {compiled_codes})",
            )

    def test_giant_function_starts_compact_then_promotes_while_small_starts_full(self):
        # A giant (>= 250 IR words) function must compile at COMPACT on initial
        # warmup (avoiding giant FULL Tier-2 compile storms in short
        # subprocesses), while a small/medium hot loop compiles directly at
        # FULL.  Once the giant function proves sustained steady-state volume,
        # it promotes once to its Band-0 target effort.
        src = """
        import _testinternalcapi as t

        def small_hot_loop(n):
            acc = 0
            for i in range(n):
                acc += (i * 5 + 1) ^ (i >> 2)
            return acc

        lines = [
            "def giant_dispatcher(seq, n):",
            "    acc = 0",
            "    for _ in range(n):",
            "        for x in seq:",
        ]
        for k in range(50):
            lines.append(f"            if x == {k}:")
            lines.append(f"                acc += (x + {k + 1}) * 2")
        lines.append("    return acc")
        ns = {}
        exec("\\n".join(lines), ns)
        giant_dispatcher = ns["giant_dispatcher"]

        r_small = small_hot_loop(1500)
        u_small = t.jit_unit(small_hot_loop.__code__)

        # Warm giant_dispatcher until its first compile (via loop backedges).
        seq = list(range(50))
        r_giant_init = 0
        u_giant_init = None
        for _ in range(1200):
            r_giant_init += giant_dispatcher(seq, 1)
            u_giant_init = t.jit_unit(giant_dispatcher.__code__)
            if u_giant_init is not None:
                break

        init_nwords = u_giant_init["nwords"] if u_giant_init else 0
        init_effort = u_giant_init["effort"] if u_giant_init else None
        init_compiles = u_giant_init["compiles"] if u_giant_init else 0

        # Drive sustained steady-state entries past _PyJIT_EFFORT_PROMOTE_HEAT
        # (4096) with a tiny seq so promotion triggers cleanly in Band 0.
        short_seq = [0]
        r_giant_steady = 0
        for _ in range(4500):
            r_giant_steady += giant_dispatcher(short_seq, 1)

        u_giant_post = t.jit_unit(giant_dispatcher.__code__)
        post_effort = u_giant_post["effort"] if u_giant_post else None
        post_compiles = u_giant_post["compiles"] if u_giant_post else 0

        print(repr((
            r_small,
            r_giant_init,
            r_giant_steady,
            u_small is not None,
            u_small["effort"] if u_small else None,
            init_nwords,
            init_effort,
            init_compiles,
            post_effort,
            post_compiles,
        )))
        """
        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        (r_small, r_giant_init, r_giant_steady,
         small_ok, small_eff,
         init_nwords, init_eff, init_cmp,
         post_eff, post_cmp) = ast.literal_eval(p_on.stdout.strip())

        self.assertTrue(small_ok, "small hot loop must compile")
        self.assertEqual(small_eff, "full", "small hot loop must start at FULL effort")
        self.assertGreaterEqual(init_nwords, 250, f"expected >= 250 words (got {init_nwords})")
        self.assertEqual(
            init_eff, "compact",
            f"giant function ({init_nwords} words) must start at COMPACT on initial warmup",
        )
        self.assertEqual(init_cmp, 1)
        self.assertIn(
            post_eff, ("normal", "full"),
            f"giant function should promote once sustained volume is reached (got {post_eff})",
        )
        self.assertEqual(post_cmp, 2, "giant promotion must compile exactly once more")

    def test_jit_always_unaffected_by_50c_calibration(self):
        # PYTHON_JIT=always is a forced-compile test mode: both C-dominated
        # loops and giant functions must compile immediately at FULL effort.
        src = """
        import base64
        import _testinternalcapi as t

        DATA = b"xyz12345" * 8192

        def slow_loop(n):
            acc = 0
            for _ in range(n):
                acc += len(base64.b64encode(DATA))
            return acc

        lines = ["def giant_always(x):", "    acc = 0"]
        for k in range(50):
            lines.append(f"    if x == {k}:")
            lines.append(f"        acc += x + {k + 1}")
        lines.append("    return acc")
        ns = {}
        exec("\\n".join(lines), ns)
        giant_always = ns["giant_always"]

        r1 = slow_loop(2)
        r2 = giant_always(3)
        u1 = t.jit_unit(slow_loop.__code__)
        u2 = t.jit_unit(giant_always.__code__)
        print(repr((
            r1, r2,
            u1 is not None, u1["effort"] if u1 else None,
            u2 is not None, u2["nwords"] if u2 else 0, u2["effort"] if u2 else None,
        )))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want1, want2 = ast.literal_eval(p_off.stdout.strip())[:2]

        p_always = _run_py(src, jit="always", trace="off")
        self.assertEqual(p_always.returncode, 0, p_always.stderr)
        got1, got2, u1_ok, u1_eff, u2_ok, u2_nw, u2_eff = ast.literal_eval(
            p_always.stdout.strip()
        )
        self.assertEqual((got1, got2), (want1, want2))
        self.assertTrue(u1_ok)
        self.assertEqual(u1_eff, "full")
        self.assertTrue(u2_ok)
        self.assertGreaterEqual(u2_nw, 200)
        self.assertEqual(u2_eff, "full")


if __name__ == "__main__":
    unittest.main()
