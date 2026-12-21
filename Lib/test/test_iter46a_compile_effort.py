"""Tests for cost-accounted compilation, MJExpansionCost estimation,
effort-level pass selection (compact / normal / full), cost-aware recompile
suppression, and Method-JIT compile_ns summary reporting.
"""

import ast
import os
import re
import statistics
import subprocess
import sys
import textwrap
import unittest

from test.support import cpython_only, import_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "jit_stats"):
    raise unittest.SkipTest("method JIT is compiled out")


SUMMARY_RE = re.compile(
    r"\[method-jit\] (?P<name>\S+)(?: \([^)]*\))? "
    r"words=(?P<words>\d+) lowered=(?P<lowered>\d+)/(?P<heads>\d+) "
    r"blocks=(?P<reach>\d+)\((?P<hot_blk>\d+)/(?P<cold_blk>\d+)\) "
    r"hot=(?P<hot>\d+) cold=(?P<cold>\d+) miss_copies=(?P<miss>\d+) "
    r"sites=(?P<sites>\d+) pea_tuples=(?P<pea>\d+) tier=(?P<tier>\d+) "
    r"leaf=(?P<leaf>\d+) effort=(?P<effort>\w+) "
    r"est_blocks=(?P<est>\d+) exp_blocks=(?P<exp>\d+) "
    r"compile_ms=(?P<cms>[0-9.]+) total_compile_ms=(?P<tcms>[0-9.]+)"
)


def _run_py(src, *, jit="on", trace="off", extra_args=(), timeout=30):
    env = os.environ.copy()
    env["PYTHON_JIT"] = jit
    env["PYTHON_TRACE"] = trace
    env.pop("PYTHON_METHOD_DUMP", None)
    env.pop("PYTHON_METHOD_FILTER", None)
    cmd = [sys.executable, "-S", *extra_args, "-c", textwrap.dedent(src)]
    proc = subprocess.run(
        cmd,
        env=env,
        capture_output=True,
        text=True,
        timeout=timeout,
    )
    return proc


def _parse_summaries(stderr_text):
    rows = []
    for line in stderr_text.splitlines():
        m = SUMMARY_RE.search(line)
        if m:
            rows.append({
                "name": m.group("name"),
                "words": int(m.group("words")),
                "reach": int(m.group("reach")),
                "hot": int(m.group("hot")),
                "cold": int(m.group("cold")),
                "sites": int(m.group("sites")),
                "tier": int(m.group("tier")),
                "effort": m.group("effort"),
                "est_blocks": int(m.group("est")),
                "exp_blocks": int(m.group("exp")),
                "compile_ms": float(m.group("cms")),
                "total_compile_ms": float(m.group("tcms")),
            })
    return rows


@cpython_only
class TestCompileEffortAndAccounting(unittest.TestCase):

    def test_compile_ns_summary_reporting_and_monotonicity(self):
        src = """
        def helper_a(x):
            return x * 3 + 1

        def helper_b(n):
            s = 0
            for i in range(n):
                s += helper_a(i)
            return s

        def helper_c(d, keys):
            acc = 0
            for k in keys:
                if k in d:
                    acc += d[k]
            return acc

        d = {f"k{i}": i for i in range(32)}
        ks = list(d.keys())
        r1 = helper_b(2000)
        r2 = sum(helper_c(d, ks) for _ in range(80))
        print(repr((r1, r2)))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)

        p_on = _run_py(src, jit="on", extra_args=("-X", "method_dump=summary"))
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        self.assertEqual(p_on.stdout, p_off.stdout)

        rows = _parse_summaries(p_on.stderr)
        by_name = {r["name"]: r for r in rows}
        self.assertIn("helper_b", by_name, p_on.stderr)
        self.assertIn("helper_c", by_name, p_on.stderr)
        self.assertGreaterEqual(len(rows), 2)

        prev_total = 0.0
        sum_cms = 0.0
        for row in rows:
            self.assertGreaterEqual(row["compile_ms"], 0.0)
            self.assertGreaterEqual(row["total_compile_ms"], prev_total)
            prev_total = row["total_compile_ms"]
            sum_cms += row["compile_ms"]

        self.assertGreater(prev_total, 0.0)
        # Cumulative total_compile_ms reconciles with individual compile_ms
        # values (within sub-millisecond formatting rounding).
        self.assertAlmostEqual(prev_total, sum_cms, delta=0.05 * len(rows) + 0.1)

    def test_expansion_cost_estimator_accuracy(self):
        src = """
        def arith_loop(n):
            s = 0
            for i in range(n):
                s += (i * 3) ^ (i >> 1)
            return s

        def dict_probe_loop(d, keys):
            s = 0
            for k in keys:
                if k in d:
                    s += d[k]
            return s

        def set_ops_loop(items):
            seen = set()
            n = 0
            for x in items:
                if x not in seen:
                    seen.add(x)
                    n += 1
            return n

        def callee(x, y):
            return x + y + 1

        def call_heavy(n):
            s = 0
            for i in range(n):
                s += callee(i, 1) + callee(i, 2) + callee(i, 3)
            return s

        class Pt:
            __slots__ = ("x", "y")
            def __init__(self, x, y):
                self.x = x
                self.y = y

        def attr_loop(pts):
            s = 0
            for p in pts:
                s += p.x * 2 + p.y
            return s

        def gen_walk(n):
            for i in range(n):
                if i % 2 == 0:
                    yield i * 2
                else:
                    yield i + 1

        d = {f"k{i}": i for i in range(64)}
        ks = list(d.keys())
        pts = [Pt(i, i + 1) for i in range(64)]
        out = (
            arith_loop(2000),
            sum(dict_probe_loop(d, ks) for _ in range(60)),
            sum(set_ops_loop(ks) for _ in range(60)),
            call_heavy(1500),
            sum(attr_loop(pts) for _ in range(60)),
            sum(gen_walk(2000)),
        )
        print(repr(out))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)

        p_on = _run_py(src, jit="on", extra_args=("-X", "method_dump=summary"))
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        self.assertEqual(p_on.stdout, p_off.stdout)

        rows = _parse_summaries(p_on.stderr)
        targets = {
            "arith_loop", "dict_probe_loop", "set_ops_loop",
            "call_heavy", "attr_loop", "gen_walk",
        }
        ratios = []
        seen = set()
        for row in rows:
            if row["name"] in targets and row["name"] not in seen:
                seen.add(row["name"])
                self.assertGreater(row["est_blocks"], 0, row)
                self.assertGreater(row["exp_blocks"], 0, row)
                ratio = row["exp_blocks"] / row["est_blocks"]
                ratios.append((row["name"], row["est_blocks"], row["exp_blocks"], ratio))

        self.assertEqual(seen, targets, f"missing compiled targets: {targets - seen}")
        med = statistics.median(r[3] for r in ratios)
        # Estimator must avoid the legacy 5-10x underprediction and keep median
        # actual/estimated ratio tightly centered near 1.0.
        self.assertGreaterEqual(med, 0.5, f"ratios={ratios}")
        self.assertLessEqual(med, 1.8, f"ratios={ratios}")
        for name, est, exp, ratio in ratios:
            self.assertLess(
                ratio, 3.0,
                f"{name} severely underpredicted: est={est} exp={exp} ratio={ratio:.2f}",
            )

    def test_effort_levels_full_normal_compact_selection_and_parity(self):
        # Construct three distinct functions under default JIT=on:
        # 1. small_hot_loop: active hot loop -> effort=full
        # 2. medium_loopfree: loop-free with ~220-320 expanded blocks -> effort=normal
        # 3. giant_loopfree: loop-free with >= 420 expanded blocks -> effort=compact
        src = """
        def small_hot_loop(n):
            acc = 0
            for i in range(n):
                pair = (i, i + 1)
                acc += pair[0] + pair[1]
            return acc

        def make_branchy(name, narms):
            lines = [f"def {name}(x, d):"]
            lines.append("    acc = 0")
            for k in range(narms):
                lines.append(f"    if x == {k}:")
                lines.append(f"        acc += d.get('k', {k}) + {k + 1}")
            lines.append("    return acc + x")
            ns = {}
            exec("\\n".join(lines), ns)
            return ns[name]

        medium_loopfree = make_branchy("medium_loopfree", 8)
        giant_loopfree = make_branchy("giant_loopfree", 22)

        d = {"k": 7}
        r_loop = small_hot_loop(2000)
        r_med = 0
        for i in range(20000):
            r_med += medium_loopfree(i % 8, d)
        r_giant = 0
        for i in range(40000):
            r_giant += giant_loopfree(i % 22, d)
        print(repr((r_loop, r_med, r_giant)))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)

        p_on = _run_py(src, jit="on", extra_args=("-X", "method_dump=summary"))
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        self.assertEqual(p_on.stdout, p_off.stdout)

        rows = {r["name"]: r for r in _parse_summaries(p_on.stderr)}
        self.assertIn("small_hot_loop", rows, p_on.stderr)
        self.assertEqual(rows["small_hot_loop"]["effort"], "full", rows["small_hot_loop"])

        self.assertIn("medium_loopfree", rows, p_on.stderr)
        self.assertGreaterEqual(rows["medium_loopfree"]["exp_blocks"], 256, rows["medium_loopfree"])
        self.assertLess(rows["medium_loopfree"]["exp_blocks"], 448, rows["medium_loopfree"])
        self.assertEqual(rows["medium_loopfree"]["effort"], "normal", rows["medium_loopfree"])

        self.assertIn("giant_loopfree", rows, p_on.stderr)
        self.assertGreaterEqual(rows["giant_loopfree"]["exp_blocks"], 448, rows["giant_loopfree"])
        self.assertEqual(rows["giant_loopfree"]["effort"], "compact", rows["giant_loopfree"])

        # Under PYTHON_JIT=always, small/medium functions keep full optimization
        # and match JIT=off exactly.
        p_always = _run_py(src, jit="always", extra_args=("-X", "method_dump=summary"))
        self.assertEqual(p_always.returncode, 0, p_always.stderr)
        self.assertEqual(p_always.stdout, p_off.stdout)
        rows_always = {r["name"]: r for r in _parse_summaries(p_always.stderr)}
        self.assertEqual(rows_always["small_hot_loop"]["effort"], "full")
        self.assertEqual(rows_always["medium_loopfree"]["effort"], "full")

    def test_cost_aware_recompile_suppression_on_large_polymorphic_method(self):
        # A large loop-free polymorphic function compiles once after earning
        # its initial warmup; subsequent type transitions with moderate traffic
        # must be suppressed by the cost-aware recompile floor instead of
        # triggering immediate thrashing recompiles.
        src = """
        import _testinternalcapi as t

        class A:
            def __init__(self, v): self.v = v
        class B:
            def __init__(self, v): self.a = 0; self.v = v
        class C:
            def __init__(self, v): self.a = 0; self.b = 0; self.v = v

        lines = ["def big_poly(obj, tag):"]
        lines.append("    acc = obj.v")
        for k in range(35):
            lines.append(f"    if tag == {k}:")
            lines.append(f"        acc += obj.v + {k}")
        lines.append("    return acc")
        ns = {}
        exec("\\n".join(lines), ns)
        big_poly = ns["big_poly"]

        a, b, c = A(1), B(2), C(3)
        total = 0
        # Warm big_poly on A until first Tier-2 compile lands.
        for i in range(25000):
            total += big_poly(a, i % 35)
        u1 = t.jit_unit(big_poly.__code__)
        c1 = t.jit_stats()["compiles"]

        # Switch types with moderate traffic (~2500 calls each): cost-aware
        # recompile gate must suppress wasteful rebuilds of big_poly.
        for i in range(2500):
            total += big_poly(b, i % 35)
        for i in range(2500):
            total += big_poly(c, i % 35)
        c2 = t.jit_stats()["compiles"]
        print(repr((total, u1 is not None, c2 - c1)))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want_total = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", extra_args=("-X", "method_dump=summary"))
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got_total, compiled_once, extra_compiles = ast.literal_eval(p_on.stdout.strip())
        self.assertEqual(got_total, want_total)
        self.assertTrue(compiled_once, "big_poly should compile once warmed")

        big_poly_compiles = [
            r for r in _parse_summaries(p_on.stderr) if r["name"] == "big_poly"
        ]
        self.assertEqual(
            len(big_poly_compiles), 1,
            f"expected cost-aware recompile suppression on big_poly, got {big_poly_compiles}",
        )
        self.assertLessEqual(extra_compiles, 2)


if __name__ == "__main__":
    unittest.main()
