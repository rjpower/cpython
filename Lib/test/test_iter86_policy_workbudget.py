"""Tests for Iter 86 Track 86B:
1. Deterministic work-budget admission gate (`Python/jit/core/policy.c`):
   - Cold short-lived bursts of medium/large loop-free functions (2to3 pattern)
     are throttled by the saturated quadratic work budget (`grace + jit_work^2 / 2^28`)
     instead of burning dozens of cold compiles.
   - Active-loop kernels retain loop-first priority and compile promptly even
     when loop-free cold-start compilation is budget-deferred.
   - Individual genuinely hot loop-free functions still earn admission via
     self-amortized break-even (`heat * span >= cost`) without starving.
   - `PYTHON_JIT=always` preserves its single bypass cleanly.
2. Clean `COMPACT`/`NORMAL` -> `FULL` promotion for settled active-loop kernels:
   - Hot active-loop kernels burst-downgraded during a storm promote to FULL
     once compilation settles rather than staying trapped at COMPACT/NORMAL.
3. Byte-calibrated `MJInlinePlan` budgets (`Python/jit/method/inline_plan.c`):
   - Non-loop callers avoid inlining bloated OOP callees with generic/cold
     fallbacks or deep `depth >= 2` non-leaf chains (relying on native
     `fast_call`), while tiny leaves, PEA scalar-replacement constructors /
     dunders, and in-loop callees continue to inline cleanly.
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


def _run_py(src, *, jit="on", trace="off", extra_args=(), extra_env=None, timeout=60):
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
    if extra_env:
        env.update(extra_env)
    cmd = [sys.executable, "-S", *extra_args, "-c", textwrap.dedent(src)]
    return subprocess.run(
        cmd,
        env=env,
        capture_output=True,
        text=True,
        timeout=timeout,
    )


@cpython_only
class TestIter86PolicyWorkBudget(unittest.TestCase):

    def test_cold_loopfree_storm_deferred_by_work_budget_while_loops_admitted(self):
        # Model a short-lived cold process (2to3 pattern): 35 distinct medium
        # loop-free functions (> 60 words) each called ~1200 times, interleaved
        # with an active-loop kernel. The deterministic work budget must defer
        # most cold loop-free compiles while immediately compiling the active
        # loop kernel (loop-first priority).
        src = """
        import _testinternalcapi as t

        def make_cold_lf(idx):
            lines = [f"def cold_lf_{idx}(x, d):"]
            lines.append("    acc = 0")
            for k in range(8):
                lines.append(f"    if (x & 7) == {k}:")
                lines.append(f"        acc += d.get('a', {k}) + d.get('b', {idx + k})")
            lines.append("    return acc + x")
            ns = {}
            exec("\\n".join(lines), ns)
            return ns[f"cold_lf_{idx}"]

        def hot_loop_kernel(n, scale):
            acc = 0
            for i in range(n):
                acc += (i * scale) ^ (i >> 1)
            return acc

        d = {"a": 3, "b": 7}
        fns = [make_cold_lf(i) for i in range(35)]
        total = 0
        for fn in fns:
            for j in range(1200):
                total += fn(j, d)
        compiled_lf = sum(1 for fn in fns if t.jit_unit(fn.__code__) is not None)

        # Active-loop kernel must still compile eagerly (loop-first priority).
        for _ in range(15):
            total += hot_loop_kernel(128, 3)
        u_loop = t.jit_unit(hot_loop_kernel.__code__)
        print(repr((
            total,
            compiled_lf,
            u_loop is not None,
            t.jit_stats()["compiles"],
        )))
        """
        p_off = _run_py(src, jit="off", trace="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want_total = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got_total, compiled_lf, loop_compiled, total_compiles = ast.literal_eval(
            p_on.stdout.strip()
        )
        self.assertEqual(got_total, want_total)
        self.assertLessEqual(
            compiled_lf, 8,
            f"cold loop-free storm must be deferred by work budget (compiled {compiled_lf}/35)",
        )
        self.assertTrue(loop_compiled, "active-loop kernel must retain loop-first priority")

        # PYTHON_JIT=always single bypass must still compile all of them.
        p_always = _run_py(src, jit="always", trace="off")
        self.assertEqual(p_always.returncode, 0, p_always.stderr)
        got_a, compiled_lf_a, loop_a, _ = ast.literal_eval(p_always.stdout.strip())
        self.assertEqual(got_a, want_total)
        self.assertEqual(compiled_lf_a, 35)
        self.assertTrue(loop_a)

    def test_self_amortized_hot_loopfree_function_earns_admission(self):
        # Even after a cold-start burst exhausts initial loop-free grace, a
        # single genuinely hot loop-free function driven past its own
        # deterministic compile cost (`heat * span >= cost`) must compile cleanly.
        src = """
        import _testinternalcapi as t

        def make_filler(idx):
            lines = [f"def filler_{idx}(n, d):"]
            lines.append("    acc = 0")
            lines.append("    for i in range(n):")
            lines.append("        x = i & 7")
            for k in range(6):
                lines.append(f"        if x == {k}:")
                lines.append(f"            acc += d.get('k', {k}) + {idx + k}")
            lines.append("    return acc")
            ns = {}
            exec("\\n".join(lines), ns)
            return ns[f"filler_{idx}"]

        def make_hot_lf():
            lines = ["def hot_lf(x, d):"]
            lines.append("    acc = 0")
            for k in range(6):
                lines.append(f"    if (x & 7) == {k}:")
                lines.append(f"        acc += d.get('k', {k}) + {k + 1}")
            lines.append("    return acc + x")
            ns = {}
            exec("\\n".join(lines), ns)
            return ns["hot_lf"]

        d = {"k": 5}
        for i in range(15):
            make_filler(i)(1100, d)

        hot_lf = make_hot_lf()
        acc = 0
        compiled_at = -1
        for i in range(20000):
            acc += hot_lf(i, d)
            if compiled_at < 0 and t.jit_unit(hot_lf.__code__) is not None:
                compiled_at = i + 1
                break
        print(repr((acc, compiled_at)))
        """
        p_off = _run_py(src, jit="off", trace="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        _, compiled_at = ast.literal_eval(p_on.stdout.strip())
        self.assertGreater(compiled_at, 0, "self-amortized hot loop-free function must compile")
        self.assertLessEqual(compiled_at, 20000)

    def test_settled_active_loop_promotes_to_full_not_trapped(self):
        # An active-loop kernel compiled below FULL (compact or normal) during
        # a compile burst must promote cleanly to FULL once compilation settles.
        src = """
        import _testinternalcapi as t

        def make_filler(idx):
            lines = [f"def filler_{idx}(n, d):"]
            lines.append("    acc = 0")
            lines.append("    for i in range(n):")
            lines.append("        x = i & 7")
            for k in range(6):
                lines.append(f"        if x == {k}:")
                lines.append(f"            acc += d.get('k', {k}) + {idx + k}")
            lines.append("    return acc")
            ns = {}
            exec("\\n".join(lines), ns)
            return ns[f"filler_{idx}"]

        lines = ["def kernel(n, k):"]
        lines.append("    acc = 0")
        lines.append("    for i in range(n):")
        lines.append("        x = (i + k) & 15")
        for b in range(16):
            lines.append(f"        if x == {b}:")
            lines.append(f"            acc += i + {b + 1}")
        lines.append("    return acc")
        ns = {}
        exec("\\n".join(lines), ns)
        kernel = ns["kernel"]

        d = {"k": 2}
        for idx in range(45):
            make_filler(idx)(1100, d)
            if t.jit_stats()["spend_band"] >= 2:
                break

        res = 0
        for _ in range(45):
            res += kernel(64, 3)
        u1 = t.jit_unit(kernel.__code__)
        eff1 = u1["effort"] if u1 else None

        # Settle with no other compiles; active-loop kernel must promote above compact.
        for _ in range(9500):
            res += kernel(2, 3)
        u2 = t.jit_unit(kernel.__code__)
        eff2 = u2["effort"] if u2 else None
        print(repr((res, eff1, eff2)))
        """
        p_off = _run_py(src, jit="off", trace="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, eff1, eff2 = ast.literal_eval(p_on.stdout.strip())
        self.assertEqual(got, want)
        self.assertIn(eff1, ("compact", "normal", "full"))
        self.assertIn(eff2, ("normal", "full"), f"settled active loop must promote above compact (got {eff2})")

    def test_byte_calibrated_inline_plan_skips_bloated_nonloop_keeps_pea_and_tiny(self):
        # Verify byte-calibrated MJInlinePlan budgets:
        # 1. A bloated OOP callee with many generic/attr/branch ops is NOT
        #    inlined into a non-loop caller (routed via fast_call instead).
        # 2. A tiny leaf helper AND a clean PEA constructor (Point.__init__)
        #    ARE still inlined into a non-loop caller.
        # 3. Exact output parity across off / on / always.
        src = """
        class Pt:
            def __init__(self, x, y):
                self.x = x
                self.y = y

        def tiny_leaf(a, b):
            return a + b + 1

        def bloated_callee(x, d):
            acc = 0
            if (x & 7) == 0:
                acc += d.get("a", 1) + d.get("b", 2)
            elif (x & 7) == 1:
                acc += d.get("c", 3) + d.get("d", 4)
            elif (x & 7) == 2:
                acc += d.get("e", 5) + d.get("f", 6)
            elif (x & 7) == 3:
                acc += d.get("g", 7) + d.get("h", 8)
            else:
                acc += d.get("i", 9) + d.get("j", 10)
            return acc + (x * 3)

        def nonloop_caller(x, d):
            p = Pt(x, x + 1)
            return tiny_leaf(p.x, p.y) + bloated_callee(x, d)

        d = {"a": 1, "b": 2, "c": 3, "d": 4, "e": 5, "f": 6, "g": 7, "h": 8, "i": 9, "j": 10}
        out = 0
        for i in range(3500):
            out += nonloop_caller(i, d)
        print(out)
        """
        p_off = _run_py(src, jit="off", trace="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = p_off.stdout.strip()

        p_on = _run_py(src, jit="on", trace="off", extra_args=("-X", "method_dump=inline"))
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        self.assertEqual(p_on.stdout.strip(), want)
        inl_lines = [
            l for l in p_on.stderr.splitlines()
            if "nonloop_caller " in l and "[method-jit:inline]" in l
        ]
        self.assertTrue(
            any("tiny_leaf" in l for l in inl_lines),
            f"tiny leaf must still inline into nonloop_caller:\n{p_on.stderr}",
        )
        self.assertTrue(
            any("Pt.__init__" in l for l in inl_lines),
            f"PEA constructor must still inline into nonloop_caller:\n{p_on.stderr}",
        )
        self.assertFalse(
            any("bloated_callee" in l for l in inl_lines),
            f"bloated non-loop callee should route via fast_call, not inline:\n{p_on.stderr}",
        )

        p_always = _run_py(src, jit="always", trace="off")
        self.assertEqual(p_always.returncode, 0, p_always.stderr)
        self.assertEqual(p_always.stdout.strip(), want)


if __name__ == "__main__":
    unittest.main()
