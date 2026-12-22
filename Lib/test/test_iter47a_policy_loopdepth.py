"""Tests for Track 47A: policy & regression repair, effort telemetry,
virtual-iterator loop effort classification, miss/interpret repair, bounded
burst effort promotion, tiny 1-call helper admission, and structural loop
depth across non-inlined calls.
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


def _run_py(src, *, jit="on", trace="off", annotate=False, extra_args=(),
            timeout=60):
    env = os.environ.copy()
    env["PYTHON_JIT"] = jit
    env["PYTHON_TRACE"] = trace
    if annotate:
        env["PYTHON_JIT_ANNOTATE"] = "1"
    else:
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
class TestIter47APolicyAndLoopDepth(unittest.TestCase):

    def test_step0_telemetry_fields(self):
        src = """
        import _testinternalcapi as t

        def hot_loop(n):
            acc = 0
            for i in range(n):
                acc += (i * 3) ^ (i >> 1)
            return acc

        s0 = t.jit_stats()
        res = hot_loop(2000)
        s1 = t.jit_stats()
        u = t.jit_unit(hot_loop.__code__)
        ann = t.jit_unit_annotations(hot_loop.__code__)
        print(repr((
            res,
            s0["spend_band"],
            s0["total_compile_us"],
            s1["spend_band"],
            s1["total_compile_us"],
            u["effort"] if u else None,
            u["compile_us"] if u else None,
            ann["effort"] if ann else None,
            ann["compile_us"] if ann else None,
        )))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", annotate=True)
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        (res, sb0, tcu0, sb1, tcu1, u_eff, u_cus,
         a_eff, a_cus) = ast.literal_eval(p_on.stdout.strip())
        self.assertEqual(res, want)
        self.assertIn(sb0, (0, 1, 2))
        self.assertIn(sb1, (0, 1, 2))
        self.assertIsInstance(tcu0, int)
        self.assertIsInstance(tcu1, int)
        self.assertGreaterEqual(tcu1, tcu0)
        self.assertEqual(u_eff, "full")
        self.assertIsInstance(u_cus, int)
        self.assertGreaterEqual(u_cus, 0)
        self.assertEqual(a_eff, "full")
        self.assertEqual(a_cus, u_cus)

    def test_viter_only_loop_gets_full_effort(self):
        # A method whose ONLY loop is a virtualized zip(seq[:-1], seq[1:])
        # loop (m->nsites == 0, m->nviter_loops == 1) with > 256 expanded
        # blocks would be misclassified as loop-free (normal/compact) if
        # SelectEffort only checked m->nsites.
        src = """
        import _testinternalcapi as t

        lines = [
            "def viter_large(seq, d):",
            "    acc = 0",
            "    for a, b in zip(seq[:-1], seq[1:]):",
            "        x = (a + b) & 7",
        ]
        for k in range(8):
            lines.append(f"        if x == {k}:")
            lines.append(f"            acc += d.get('k', {k}) + a - b + {k}")
        lines.append("    return acc")
        ns = {}
        exec("\\n".join(lines), ns)
        viter_large = ns["viter_large"]

        seq = list(range(64))
        d = {"k": 5}
        total = 0
        for _ in range(40):
            total += viter_large(seq, d)
        u = t.jit_unit(viter_large.__code__)
        print(repr((total, u["effort"] if u else None, u["compiles"] if u else 0)))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, effort, compiles = ast.literal_eval(p_on.stdout.strip())
        self.assertEqual(got, want)
        self.assertGreaterEqual(compiles, 1)
        self.assertEqual(effort, "full")

    def test_miss_driven_repair_up_to_three_recompiles(self):
        # Three distinct specialized sites sequentially encounter custom
        # comparison operands across three phases under default jit=on. Each
        # phase must heal via _PyJit_MissReached at the clean escalating
        # thresholds (32, 256, 1024 -> 32, 288, 1312 cumulative misses) up to
        # _PyJIT_MAX_MISS_RECOMPILES == 3, dropping steady-state misses to 0.
        src = """
        import _testinternalcapi as t

        class Num:
            __slots__ = ("v",)
            def __init__(self, v):
                self.v = v
            def __lt__(self, other):
                return self.v < other

        def three_sites(xs, ys, zs):
            s = 0
            for i in range(len(xs)):
                if xs[i] < 10:
                    s += 1
                if ys[i] < 10:
                    s += 2
                if zs[i] < 10:
                    s += 4
            return s

        base = [1] * 20
        m1 = [1] * 19 + [Num(5)]

        out = 0
        # Phase 0: warm and compile specialized for ints at all 3 sites.
        for _ in range(80):
            out += three_sites(base, base, base)
        u0 = t.jit_unit(three_sites.__code__)

        # Phase 1: site 1 misses 32 times -> miss_recompiles == 1.
        for _ in range(120):
            out += three_sites(m1, base, base)
        u1 = t.jit_unit(three_sites.__code__)

        # Phase 2: site 2 misses 256 times -> miss_recompiles == 2.
        for _ in range(400):
            out += three_sites(m1, m1, base)
        u2 = t.jit_unit(three_sites.__code__)

        # Phase 3: site 3 misses 1024 times -> miss_recompiles == 3.
        for _ in range(1400):
            out += three_sites(m1, m1, m1)
        u3 = t.jit_unit(three_sites.__code__)

        m_before = t.jit_stats()["exits"]["miss"]
        for _ in range(100):
            out += three_sites(m1, m1, m1)
        m_after = t.jit_stats()["exits"]["miss"]

        print(repr((
            out,
            u0["miss_recompiles"] if u0 else -1,
            u1["miss_recompiles"] if u1 else -1,
            u2["miss_recompiles"] if u2 else -1,
            u3["miss_recompiles"] if u3 else -1,
            u3["miss_copies"] if u3 else 0,
            m_before,
            m_after - m_before,
        )))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        (got, mr0, mr1, mr2, mr3, mc3, total_misses,
         steady_misses) = ast.literal_eval(p_on.stdout.strip())
        self.assertEqual(got, want)
        self.assertEqual((mr0, mr1, mr2, mr3), (0, 1, 2, 3))
        self.assertGreaterEqual(mc3, 3)
        self.assertEqual(total_misses, 32 + 256 + 1024)
        self.assertEqual(steady_misses, 0)

    def test_interpret_exit_rate_repair_lowers_newly_hot_branch(self):
        # A branch that is completely cold during initial warmup is pruned
        # (not lowered in compile 1). Once it becomes hot and bleeds
        # _PyEval_JitInterpret exits, rate-based feedback must trigger a
        # bounded repair recompile so steady-state interpret exits drop to 0.
        src = """
        import _testinternalcapi as t

        def cold_then_hot(n, flag, d):
            acc = 0
            for i in range(n):
                if flag:
                    acc += d.get("a", 1) + d.get("b", 2) + i
                else:
                    acc += i + 1
            return acc

        d = {"a": 10, "b": 20}
        out = 0
        # Warm only the else-arm so the if-arm stays cold-pruned on compile 1.
        for _ in range(30):
            out += cold_then_hot(64, False, d)
        u1 = t.jit_unit(cold_then_hot.__code__)
        c1 = u1["compiles"] if u1 else 0

        # Now heat the previously cold if-arm.
        for _ in range(60):
            out += cold_then_hot(64, True, d)
        u2 = t.jit_unit(cold_then_hot.__code__)
        c2 = u2["compiles"] if u2 else 0

        ex0 = t.jit_stats()["exits"]["interpret"]
        for _ in range(20):
            out += cold_then_hot(64, True, d)
        ex1 = t.jit_stats()["exits"]["interpret"]
        print(repr((out, c1, c2, ex1 - ex0)))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, c1, c2, steady_interp = ast.literal_eval(p_on.stdout.strip())
        self.assertEqual(got, want)
        self.assertEqual(c1, 1)
        self.assertGreaterEqual(c2, 2)
        self.assertEqual(steady_interp, 0)

    def test_tiny_one_call_helper_admission(self):
        # A tiny <= 16-word helper with 1 call site and 0 generic fallbacks
        # must retain mult=1 and compile promptly right around base warmup
        # (1024) instead of being deferred to 2048+.
        src = """
        import _testinternalcapi as t

        class Box:
            __slots__ = ("v",)
            def __init__(self, v):
                self.v = v
            def bump(self):
                return self.v + 1
            def tiny_one_call(self):
                return self.bump()

        b = Box(41)
        out = 0
        for _ in range(1100):
            out += b.tiny_one_call()
        u = t.jit_unit(Box.tiny_one_call.__code__)
        print(repr((out, u is not None, u["nwords"] if u else -1)))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, compiled, nwords = ast.literal_eval(p_on.stdout.strip())
        self.assertEqual(got, want)
        self.assertTrue(compiled, "tiny 1-call helper should compile at base warmup")
        self.assertLessEqual(nwords, 16)

    def test_burst_downgraded_unit_promotes_once_to_full(self):
        # Drive the interpreter into spend_band >= 1 (>= 48 compiles and
        # >= 640 KiB live emitted bytes), compile a medium loop-free target
        # (~100 blocks) at effort="normal" during the burst, then drive strong
        # post-compile heat and verify it promotes ONCE to effort="full".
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

        def make_target():
            lines = ["def burst_target(x, d):"]
            lines.append("    acc = 0")
            for k in range(4):
                lines.append(f"    if x == {k}:")
                lines.append(f"        acc += d.get('k', {k}) + {k + 1}")
            lines.append("    return acc + x")
            ns = {}
            exec("\\n".join(lines), ns)
            return ns["burst_target"]

        d = {"k": 3}
        # Compile enough distinct methods to cross Band 1 (>=48 compiles, >=640 KiB live).
        for idx in range(60):
            fn = make_filler(idx)
            fn(1100, d)
            if t.jit_stats()["spend_band"] >= 1:
                break

        sb_burst = t.jit_stats()["spend_band"]
        target = make_target()
        # Warm target just until its first compile lands under the burst.
        for i in range(25000):
            target(i & 3, d)
            u1 = t.jit_unit(target.__code__)
            if u1 is not None:
                break
        eff1 = u1["effort"] if u1 else None
        c1 = u1["compiles"] if u1 else 0

        # Drive post-compile execution heat past _PyJIT_EFFORT_PROMOTE_HEAT (4096)
        # and verify exact semantic output against jit=off.
        out = 0
        for i in range(6000):
            out += target(i & 3, d)
        u2 = t.jit_unit(target.__code__)
        eff2 = u2["effort"] if u2 else None
        c2 = u2["compiles"] if u2 else 0

        # Further heat must NOT re-promote again.
        for i in range(6000):
            out += target(i & 3, d)
        u3 = t.jit_unit(target.__code__)
        c3 = u3["compiles"] if u3 else 0

        print(repr((out, sb_burst, eff1, c1, eff2, c2, c3)))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, sb_burst, eff1, c1, eff2, c2, c3 = ast.literal_eval(
            p_on.stdout.strip()
        )
        self.assertEqual(got, want)
        self.assertGreaterEqual(sb_burst, 1, "setup should enter spend_band >= 1")
        self.assertIn(eff1, ("compact", "normal"), f"expected burst downgrade, got {eff1}")
        self.assertEqual(c1, 1)
        self.assertEqual(eff2, "full", f"expected promotion to full, got {eff2}")
        self.assertEqual(c2, 2)
        self.assertEqual(c3, 2, "effort promotion must happen at most once")

    def test_structural_loop_depth_across_non_inlined_calls(self):
        # Loops containing non-inlined calls must get structural loop_depth > 0
        # (and >= 2 for nested call-containing loops) in AnnotateLoops while
        # preserving exact semantics for mutable locals, exceptions, and frame
        # inspection.
        src = """
        import sys
        import _testinternalcapi as t

        def non_inlined_callee(x):
            total = 0
            for k in range(3):
                total += (x + k) ^ (k * 7)
            return total

        def inspect_caller_acc(x):
            f = sys._getframe(1)
            return f.f_locals["acc"] + x

        def single_call_loop(n, fn):
            acc = 0
            for i in range(n):
                acc += fn(i)
            return acc

        def nested_call_loop(n, m, fn):
            acc = 0
            for i in range(n):
                sub = 0
                for j in range(m):
                    sub += fn(i + j)
                acc += sub + i
            return acc

        r1 = single_call_loop(1500, non_inlined_callee)
        r2 = nested_call_loop(40, 40, non_inlined_callee)
        # Also verify frame inspection inside a call-containing loop stays exact.
        r3 = single_call_loop(10, inspect_caller_acc)

        a1 = t.jit_unit_annotations(single_call_loop.__code__)
        a2 = t.jit_unit_annotations(nested_call_loop.__code__)
        max_d1 = max((b["loop_depth"] for b in a1["blocks"] if not b["is_cold"]), default=0) if a1 else -1
        max_d2 = max((b["loop_depth"] for b in a2["blocks"] if not b["is_cold"]), default=0) if a2 else -1
        print(repr((r1, r2, r3, max_d1, max_d2)))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[:3]

        for mode in ("on", "always"):
            with self.subTest(mode=mode):
                p = _run_py(src, jit=mode, annotate=True)
                self.assertEqual(p.returncode, 0, p.stderr)
                r1, r2, r3, max_d1, max_d2 = ast.literal_eval(p.stdout.strip())
                self.assertEqual((r1, r2, r3), want)
                self.assertGreaterEqual(
                    max_d1, 1,
                    f"single_call_loop lost structural loop_depth: {max_d1}",
                )
                self.assertGreaterEqual(
                    max_d2, 2,
                    f"nested_call_loop lost nested structural loop_depth: {max_d2}",
                )


if __name__ == "__main__":
    unittest.main()
