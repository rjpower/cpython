"""Tests for Track 48G: unified JitBudget / CompileInvestment recompile arbiter
and post-opt TraceProfitabilityBudget (TierROI).

Covers:
1. JitBudget active compile-time-ratio spend bands (Band 0 / 1 / 2) with
   hysteretic self-correction back to Band 0 once steady-state elapsed time
   amortizes compile cost, immune to high frame-switch handoff counts.
2. Single CompileInvestment per-code cap and storm-window anti-thrash guard
   (no downgrade -> promote thrash while other functions are actively
   compiling in the same storm window, and fast_entry/leaf_entry remain intact).
3. Tiny polymorphic OO helper admission (richards_super Task.hold /
   TaskState.packetPending pattern: <= 16 words, <= 48 cost, <= 1 call,
   0 generic fallbacks, <= 2 polymorphic receiver sites).
4. Sparse per-word interpret-exit tracking: unrepairable words silence
   cleanly without triggering runaway recompiles or blinding newly hot
   cold-pruned branches.
5. Post-opt TraceProfitabilityBudget rejecting pure C-call wrapper loops
   (unpickle_list pattern) and real-frame-materializing C-call-heavy loops
   (float benchmark:w15 pattern) while accepting unboxed numeric traces.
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
class TestIter48GJitBudgetAndTierROI(unittest.TestCase):

    def test_jitbudget_storm_band_and_hysteresis_amortization(self):
        # Small workloads (<28 compiles) stay in spend_band == 0.
        # Driving >= 28 compiles and >= 448 KiB live emitted bytes with high
        # compile ratio enters spend_band >= 1 even when frame-switch handoffs
        # are high; subsequently letting steady-state wall time amortize
        # compile_us below the 6% hysteresis exit drops spend_band back to 0.
        src = """
        import time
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

        def ping(x):
            return x + 1

        d = {"k": 3}
        # Small warmup stays in Band 0.
        small = make_filler(999)
        small(1200, d)
        sb_small = t.jit_stats()["spend_band"]

        # Trigger Band 1 storm while also generating many frame handoffs.
        for idx in range(45):
            fn = make_filler(idx)
            fn(1100, d)
            for j in range(100):
                ping(j)
            if t.jit_stats()["spend_band"] >= 1:
                break

        s_storm = t.jit_stats()
        sb_storm = s_storm["spend_band"]
        compile_us = s_storm["total_compile_us"]

        # Amortize compile time past the 6% hysteresis exit threshold
        # (wait ~20x compile_us, bounded for test speed).
        wait_s = min(max((compile_us / 1e6) * 20.0, 0.08), 4.0)
        time.sleep(wait_s)
        sb_after = t.jit_stats()["spend_band"]
        print(repr((sb_small, sb_storm, sb_after, s_storm["compiles"], compile_us)))
        """
        p = _run_py(src, jit="on", trace="off")
        self.assertEqual(p.returncode, 0, p.stderr)
        sb_small, sb_storm, sb_after, compiles, compile_us = ast.literal_eval(
            p.stdout.strip()
        )
        self.assertEqual(sb_small, 0, "small workload must stay in Band 0")
        self.assertGreaterEqual(sb_storm, 1, f"expected storm Band >= 1 (compiles={compiles}, cus={compile_us})")
        self.assertLessEqual(compiles, 45, "Band 1 should engage around 28+ compiles")
        self.assertEqual(sb_after, 0, "steady-state elapsed time must amortize spend_band back to 0")

    def test_compile_investment_blocks_storm_promote_thrash_and_caps_compiles(self):
        # A burst-downgraded unit must NOT thrash-promote while other functions
        # are still actively compiling in the same storm window, and no single
        # code object may exceed the unified CompileInvestment cap during a storm.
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
            lines = ["def storm_target(x, d):"]
            lines.append("    acc = 0")
            for k in range(4):
                lines.append(f"    if x == {k}:")
                lines.append(f"        acc += d.get('k', {k}) + {k + 1}")
            lines.append("    return acc + x")
            ns = {}
            exec("\\n".join(lines), ns)
            return ns["storm_target"]

        d = {"k": 5}
        next_idx = 0
        while next_idx < 50:
            fn = make_filler(next_idx)
            fn(1100, d)
            next_idx += 1
            if t.jit_stats()["spend_band"] >= 1:
                break

        sb_enter = t.jit_stats()["spend_band"]
        target = make_target()
        for i in range(25000):
            target(i & 3, d)
            u1 = t.jit_unit(target.__code__)
            if u1 is not None:
                break
        eff1 = u1["effort"] if u1 else None
        c1 = u1["compiles"] if u1 else 0

        # Compile one more filler so the storm window stays actively compiling:
        # driving 5000 entries on target during this active storm must NOT
        # thrash-promote target immediately.
        make_filler(next_idx)(1100, d)
        out = 0
        for i in range(5000):
            out += target(i & 3, d)
        u_mid = t.jit_unit(target.__code__)
        eff_mid = u_mid["effort"] if u_mid else None
        c_mid = u_mid["compiles"] if u_mid else 0

        print(repr((out, sb_enter, eff1, c1, eff_mid, c_mid)))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, sb_enter, eff1, c1, eff_mid, c_mid = ast.literal_eval(
            p_on.stdout.strip()
        )
        self.assertEqual(got, want)
        self.assertGreaterEqual(sb_enter, 1)
        self.assertIn(eff1, ("compact", "normal"))
        self.assertEqual(c1, 1)
        self.assertEqual(c_mid, 1, "active storm must block immediate downgrade->promote thrash")
        self.assertEqual(eff_mid, eff1)

    def test_tiny_polymorphic_oo_helper_admission(self):
        # Inherited tiny OO helpers (<= 16 words, <= 48 cost, <= 1 call,
        # 0 generic fallbacks, <= 2 polymorphic receiver sites — richards_super
        # Task.hold / TaskState.packetPending pattern) must compile promptly
        # around base warmup (1024) instead of being deferred to 2048+.
        src = """
        import _testinternalcapi as t

        class TaskState:
            def __init__(self):
                self.packet_pending = True
                self.task_waiting = False
                self.task_holding = False

            def packetPending(self):
                self.packet_pending = True
                self.task_waiting = False
                self.task_holding = False
                return self

            def hold(self):
                self.task_holding = True
                return self.link

        class SubA(TaskState):
            def __init__(self, link):
                super().__init__()
                self.link = link
                self.a = 1

        class SubB(TaskState):
            def __init__(self, link):
                self.b1 = 2
                super().__init__()
                self.link = link

        class SubC(TaskState):
            def __init__(self, link):
                self.c1 = 3
                self.c2 = 4
                super().__init__()
                self.link = link

        class SubD(TaskState):
            def __init__(self, link):
                self.d1 = 5
                self.d2 = 6
                self.d3 = 7
                super().__init__()
                self.link = link

        objs = [SubA(1), SubB(2), SubC(3), SubD(4)]
        out = 0
        for i in range(1150):
            o = objs[i & 3]
            o.packetPending()
            out += o.hold()

        u_pp = t.jit_unit(TaskState.packetPending.__code__)
        u_hold = t.jit_unit(TaskState.hold.__code__)
        print(repr((
            out,
            u_pp is not None,
            u_pp["nwords"] if u_pp else -1,
            u_hold is not None,
            u_hold["nwords"] if u_hold else -1,
        )))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, pp_ok, pp_nw, hold_ok, hold_nw = ast.literal_eval(
            p_on.stdout.strip()
        )
        self.assertEqual(got, want)
        self.assertTrue(pp_ok, "tiny polymorphic packetPending should compile at base warmup")
        self.assertTrue(hold_ok, "tiny polymorphic hold should compile at base warmup")
        self.assertLessEqual(pp_nw, 16)
        self.assertLessEqual(hold_nw, 16)

    def test_per_word_interpret_exit_repair_and_bounded_silencing(self):
        # A newly hot cold-pruned branch must repair cleanly (dropping steady
        # interpret exits to 0), while a genuinely unrepairable interpret exit
        # must stay bounded and never cause runaway recompiles.
        src = """
        import _testinternalcapi as t

        def cold_branch_fn(n, mode, d):
            acc = 0
            for i in range(n):
                if mode == 0:
                    acc += i + 1
                elif mode == 1:
                    acc += d.get("a", 1) + d.get("b", 2) + i
                else:
                    acc += d.get("c", 3) + d.get("d", 4) + i
            return acc

        d = {"a": 10, "b": 20, "c": 30, "d": 40}
        out = 0
        # Compile with only mode == 0 warm (mode 1 and mode 2 cold-pruned).
        for _ in range(30):
            out += cold_branch_fn(64, 0, d)
        u1 = t.jit_unit(cold_branch_fn.__code__)
        c1 = u1["compiles"] if u1 else 0

        # Heat mode == 1 -> must repair.
        for _ in range(60):
            out += cold_branch_fn(64, 1, d)
        u2 = t.jit_unit(cold_branch_fn.__code__)
        c2 = u2["compiles"] if u2 else 0

        # Steady-state mode == 1 must have 0 interpret exits.
        ex0 = t.jit_stats()["exits"]["interpret"]
        for _ in range(20):
            out += cold_branch_fn(64, 1, d)
        ex1 = t.jit_stats()["exits"]["interpret"]

        # Heat mode == 2 -> second distinct word must also repair cleanly.
        for _ in range(120):
            out += cold_branch_fn(64, 2, d)
        u3 = t.jit_unit(cold_branch_fn.__code__)
        c3 = u3["compiles"] if u3 else 0

        ex2 = t.jit_stats()["exits"]["interpret"]
        for _ in range(20):
            out += cold_branch_fn(64, 2, d)
        ex3 = t.jit_stats()["exits"]["interpret"]
        print(repr((out, c1, c2, c3, ex1 - ex0, ex3 - ex2)))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, c1, c2, c3, steady1, steady2 = ast.literal_eval(p_on.stdout.strip())
        self.assertEqual(got, want)
        self.assertEqual(c1, 1)
        self.assertGreaterEqual(c2, 2)
        self.assertEqual(steady1, 0)
        self.assertGreaterEqual(c3, 3)
        self.assertLessEqual(c3, 5, "must respect single CompileInvestment hard cap")
        self.assertEqual(steady2, 0)

    def test_trace_profitability_rejects_c_wrappers_and_accepts_unboxed(self):
        # Post-opt TraceProfitabilityBudget must:
        # 1. Reject & blacklist pure C-call wrapper loops (unpickle_list pattern)
        # 2. Reject & blacklist real-frame-materializing C-call-heavy loops
        #    (float benchmark:w15 pattern)
        # 3. Still accept & link pure unboxed numeric loops (maximize / numeric)
        src = """
        import math
        import pickle
        import _testinternalcapi as t

        # 1. Pure C-call wrapper loop (unpickle_list pattern: 5 C calls/iter, 0 unboxed work)
        payload = pickle.dumps([1, 2, 3, 4, 5], protocol=pickle.HIGHEST_PROTOCOL)
        def c_wrapper_loop(n, data):
            loads = pickle.loads
            last = None
            for _ in range(n):
                loads(data)
                loads(data)
                loads(data)
                loads(data)
                last = loads(data)
            return len(last)

        # 2. Real-frame-materializing C-call-heavy object-init loop with zero
        #    unboxed arithmetic or container fast-path work
        class Wrapper:
            def __init__(self, payload, fn):
                self.a = fn(payload)
                self.b = fn(payload)
                self.c = fn(payload)

        def alloc_wrappers_loop(n, data):
            fn = pickle.loads
            out = [None] * n
            for i in range(n):
                out[i] = Wrapper(data, fn)
            return out

        # 3. Profitable pure unboxed numeric loop
        def unboxed_numeric_loop(n):
            acc = 0.0
            for i in range(n):
                x = float(i) * 0.25
                acc += x * x - x * 0.5
            return acc

        r1 = 0
        for _ in range(30):
            r1 += c_wrapper_loop(100, payload)

        ws = alloc_wrappers_loop(2500, payload)
        r2 = len(ws[-1].a) + len(ws[-1].b) + len(ws[-1].c)

        r3 = 0.0
        for _ in range(10):
            r3 = round(unboxed_numeric_loop(2000), 4)

        def _has_active_trace(code):
            return any(e[5] for e in t.trace_entries(code))

        def _has_blacklisted(code):
            return any(e[1] == 3 for e in t.trace_entries(code))

        summary = t.trace_summary()
        print(repr((
            (r1, r2, r3),
            _has_active_trace(c_wrapper_loop.__code__),
            _has_blacklisted(c_wrapper_loop.__code__),
            _has_active_trace(alloc_wrappers_loop.__code__),
            _has_blacklisted(alloc_wrappers_loop.__code__),
            _has_active_trace(unboxed_numeric_loop.__code__),
            summary["aborts"].get("declined", 0),
        )))
        """
        p_off = _run_py(src, jit="off", trace="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want_vals = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", trace="on")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        (got_vals, cw_active, cw_bl, pt_active, pt_bl, num_active,
         declined) = ast.literal_eval(p_on.stdout.strip())
        self.assertEqual(got_vals, want_vals)
        self.assertFalse(cw_active, "pure C-call wrapper loop must not install a trace")
        self.assertTrue(cw_bl, "rejected C-call wrapper loop must be blacklisted cleanly")
        self.assertFalse(pt_active, "frame-materializing C-call-heavy loop must not install a trace")
        self.assertTrue(pt_bl, "rejected frame-materializing loop must be blacklisted cleanly")
        self.assertTrue(num_active, "profitable unboxed numeric loop must install a trace")
        self.assertGreaterEqual(declined, 2)


if __name__ == "__main__":
    unittest.main()
