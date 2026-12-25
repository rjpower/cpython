"""Behavioral tests for Track 51B: Method-JIT and Trace-JIT policy polish.

Covers:
1. Deterministic blocked DIVERT_REPAIR demotion under Band 1:
   - When Band 1 compile caps block divert repair on a permanently diverted
     word, the unit demotes promptly (<= 128 diverted exits instead of
     bleeding 1,024+ exits) and steady-state diverted exits drop to 0.
   - When a Band-1 SPEC_UPGRADE denial leaves a live diverted word and
     process age subsequently amortizes spend back to Band 0, DIVERT_REPAIR
     repairs cleanly instead of stranding the unit in permanent diversion.
2. Band-0 vs Band-1/2 giant-function effort stratification:
   - In healthy Band 0, a 250-330 IR word hot loop (hexiom.constraint_pass
     pattern) compiles directly at FULL on its first compile.
   - In healthy Band 0, a genuinely giant (>= 400 IR words, 2to3.generate_tokens
     pattern) function still starts at COMPACT and promotes after sustained
     steady-state volume.
   - Under Band 1+ storm pressure, a 320-399 IR word function still starts at
     COMPACT.
3. Non-numeric multi-side low-trip Trace-JIT retirement & side gating:
   - A multi-side (nsides >= 2) non-numeric branching loop running at ~3 iters
     per total exit (psutil._WrapNumbers.run / dask pattern) retires promptly
     via low_trip_dispatch rather than staying pinned past the old < 2 floor.
   - A high-trip multi-side non-numeric loop (>= 10 iters/exit, pyflate/fastapi
     pattern) and an unboxed numeric loop (>= 4 unboxed ops, nbody/scimark
     pattern) remain compiled and active with 0 thrash.
4. PYTHON_JIT=always and PYTHON_TRACE=always remain unaffected.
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


def _run_py(src, *, jit="on", trace="off", extra_args=(), timeout=90):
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
class TestIter51BPolicyPolish(unittest.TestCase):

    def test_band1_blocked_divert_demotes_promptly_without_1024_bleed(self):
        # Enter Band 1 via a cold multi-branch burst, then trigger a
        # specialization diversion on a capped function (cannot_repair).
        # Because a diverted word exits deterministically on every execution,
        # the unit must demote in <= 128 diverted exits (not 1,024+) and
        # steady-state diverted exits must drop to 0.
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

        class S0:
            def __init__(self, v): self.x = v
        class S1:
            def __init__(self, v): self.a = 0; self.x = v
        class S2:
            def __init__(self, v): self.a = 0; self.b = 0; self.x = v
        class S3:
            def __init__(self, v): self.a = 0; self.b = 0; self.c = 0; self.x = v
        class S4:
            def __init__(self, v): self.a = 0; self.b = 0; self.c = 0; self.d = 0; self.x = v
        class S5:
            def __init__(self, v): self.a = 0; self.b = 0; self.c = 0; self.d = 0; self.e = 0; self.x = v

        # Loop-free target: under Band 1, base_cap=1 and hard_cap=2.
        def target_lf(o):
            return o.x + 1

        # Compile target_lf twice in Band 0 (reaches compiles == 2, which equals
        # Band-1 hard_cap for loop-free functions).
        s0, s1, s2, s3, s4, s5 = S0(1), S1(2), S2(3), S3(4), S4(5), S5(6)
        acc = 0
        for _ in range(1200):
            acc += target_lf(s0)
        for _ in range(2500):
            acc += target_lf(s1)
        u_pre = t.jit_unit(target_lf.__code__)
        cmp_pre = u_pre["compiles"] if u_pre else 0

        # Push interpreter into Band >= 1 via a short compile burst.
        d = {"k": 7}
        for idx in range(30):
            make_filler(idx)(1100, d)
            if t.jit_stats()["spend_band"] >= 1:
                break
        sb = t.jit_stats()["spend_band"]

        # Trigger specialization arm transitions on target_lf while in Band >= 1
        # so its word diverts at compiles >= hard_cap (cannot_repair).
        d_start = t.jit_stats()["exits"]["diverted"]
        poly = (s2, s3, s4, s5)
        for i in range(600):
            acc += target_lf(poly[i & 3])
        d_mid = t.jit_stats()["exits"]["diverted"]

        # Steady state after demotion must incur 0 further diverted exits.
        for i in range(400):
            acc += target_lf(poly[i & 3])
        d_end = t.jit_stats()["exits"]["diverted"]

        u_post = t.jit_unit(target_lf.__code__)
        print(repr((
            acc,
            cmp_pre,
            sb,
            d_mid - d_start,
            d_end - d_mid,
            u_post["published"] if u_post else None,
            u_post["compiles"] if u_post else 0,
        )))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, cmp_pre, sb, burst_div, steady_div, pub, cmp_post = ast.literal_eval(
            p_on.stdout.strip()
        )
        self.assertEqual(got, want)
        self.assertGreaterEqual(cmp_pre, 2)
        self.assertGreaterEqual(sb, 1, "expected Band >= 1 during burst")
        self.assertLessEqual(
            burst_div, 128,
            f"blocked Band-1 diversion must demote promptly (got {burst_div} diverted exits)",
        )
        self.assertEqual(
            steady_div, 0,
            f"steady-state diverted exits must be 0 after demotion (got {steady_div}, pub={pub}, cmp={cmp_post})",
        )

    def test_band1_multi_function_divert_storm_bounded_10x_below_legacy(self):
        # Model sqlglot_optimize / docutils / 2to3 / xdsl_constant_fold where
        # multiple Band-1 capped functions hit specialization diversions at
        # once: 5 capped functions must incur well under 500 total diverted
        # exits (vs 5,120+ under the legacy 1,024-exit demotion window) and
        # drop to 0 steady-state diverted exits.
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

        def make_target(idx):
            ns = {}
            exec(f"def tgt_{idx}(o):\\n    return o.x + {idx + 1}", ns)
            return ns[f"tgt_{idx}"]

        class S0:
            def __init__(self, v): self.x = v
        class S1:
            def __init__(self, v): self.a = 0; self.x = v
        class S2:
            def __init__(self, v): self.a = 0; self.b = 0; self.x = v
        class S3:
            def __init__(self, v): self.a = 0; self.b = 0; self.c = 0; self.x = v
        class S4:
            def __init__(self, v): self.a = 0; self.b = 0; self.c = 0; self.d = 0; self.x = v
        class S5:
            def __init__(self, v): self.a = 0; self.b = 0; self.c = 0; self.d = 0; self.e = 0; self.x = v

        targets = [make_target(i) for i in range(5)]
        s0, s1 = S0(1), S1(2)
        poly = (S2(3), S3(4), S4(5), S5(6))
        acc = 0
        # Bring all 5 loop-free targets to compiles == 2 (Band-1 hard_cap).
        for fn in targets:
            for _ in range(1200):
                acc += fn(s0)
            for _ in range(2500):
                acc += fn(s1)

        # Enter Band >= 1.
        d = {"k": 7}
        for idx in range(30):
            make_filler(idx)(1100, d)
            if t.jit_stats()["spend_band"] >= 1:
                break
        sb = t.jit_stats()["spend_band"]

        # Trigger simultaneous Band-1 blocked diversions on all 5 targets.
        d0 = t.jit_stats()["exits"]["diverted"]
        for fn in targets:
            for i in range(600):
                acc += fn(poly[i & 3])
        d1 = t.jit_stats()["exits"]["diverted"]
        for fn in targets:
            for i in range(400):
                acc += fn(poly[i & 3])
        d2 = t.jit_stats()["exits"]["diverted"]
        print(repr((acc, sb, d1 - d0, d2 - d1)))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, sb, total_div, steady_div = ast.literal_eval(p_on.stdout.strip())
        self.assertEqual(got, want)
        self.assertGreaterEqual(sb, 1)
        # Legacy 1,024 * 5 = 5,120+ diverted exits; must be >10x lower (< 500).
        self.assertLess(
            total_div, 500,
            f"5 Band-1 blocked functions must incur < 500 total diverted exits (got {total_div})",
        )
        self.assertEqual(steady_div, 0)

    def test_band1_to_band0_orphan_diversion_repairs_cleanly(self):
        # If a word diverts while Band 1 blocks SPEC_UPGRADE (compiles == 1,
        # base_cap == 1) and process age then amortizes spend back to Band 0
        # (base_cap == 4), DIVERT_REPAIR must repair cleanly rather than
        # stranding the unit on compiles < base_cap forever.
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

        class A:
            def __init__(self, v): self.x = v
        class B:
            def __init__(self, v): self.y = 0; self.x = v

        def orphan_target(o):
            return o.x * 2 + 1

        a, b = A(3), B(5)
        acc = 0
        for _ in range(1200):
            acc += orphan_target(a)
        u0 = t.jit_unit(orphan_target.__code__)
        c0 = u0["compiles"] if u0 else 0

        # Enter Band 1, then trigger arm change on orphan_target so SPEC_UPGRADE
        # is denied (compiles == 1 >= band1 base_cap == 1) and the word diverts.
        d = {"k": 1}
        for idx in range(30):
            make_filler(idx)(1100, d)
            if t.jit_stats()["spend_band"] >= 1:
                break
        sb_storm = t.jit_stats()["spend_band"]
        for _ in range(20):
            acc += orphan_target(b)

        # Wait for spend_band to amortize back to Band 0 (base_cap == 4 > compiles == 1).
        cus = t.jit_stats()["total_compile_us"]
        time.sleep(min(max((cus / 1e6) * 20.0, 0.08), 4.0))
        sb_calm = t.jit_stats()["spend_band"]

        # Drive orphan_target in Band 0: must repair/unpublish in <= 128 diverted
        # exits (and never bleed thousands while stranded at compiles < base_cap).
        d0 = t.jit_stats()["exits"]["diverted"]
        for _ in range(3000):
            acc += orphan_target(b)
        d1 = t.jit_stats()["exits"]["diverted"]
        for _ in range(500):
            acc += orphan_target(b)
        d2 = t.jit_stats()["exits"]["diverted"]

        u_end = t.jit_unit(orphan_target.__code__)
        print(repr((
            acc,
            c0,
            sb_storm,
            sb_calm,
            d1 - d0,
            d2 - d1,
            u_end["compiles"] if u_end else 0,
        )))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, c0, sb_storm, sb_calm, repair_div, steady_div, c_end = ast.literal_eval(
            p_on.stdout.strip()
        )
        self.assertEqual(got, want)
        self.assertEqual(c0, 1)
        self.assertGreaterEqual(sb_storm, 1)
        self.assertEqual(sb_calm, 0)
        self.assertLessEqual(
            repair_div, 128,
            f"Band-1->Band-0 orphan diversion must repair promptly (got {repair_div})",
        )
        self.assertEqual(steady_div, 0)
        self.assertGreaterEqual(c_end, 2)

    def test_band0_medium_hot_loop_compiles_full_while_giant_starts_compact(self):
        # In healthy Band 0:
        # - A 250-330 IR word hot loop (hexiom.constraint_pass pattern) must
        #   compile directly at FULL on compile #1.
        # - A genuinely giant (>= 420 IR words, 2to3.generate_tokens pattern)
        #   must still start at COMPACT on compile #1.
        # Under Band 1+ storm pressure:
        # - A 320-399 IR word hot loop still starts at COMPACT.
        src = """
        import _testinternalcapi as t

        def make_loop_fn(name, nbranches):
            lines = [
                f"def {name}(seq, n):",
                "    acc = 0",
                "    for _ in range(n):",
                "        for x in seq:",
            ]
            for k in range(nbranches):
                lines.append(f"            if x == {k}:")
                lines.append(f"                acc += (x + {k + 1}) * 2")
            lines.append("    return acc")
            ns = {}
            exec("\\n".join(lines), ns)
            return ns[name]

        # 30 branches -> ~280-320 IR words (hexiom.constraint_pass is 265 words).
        medium_solver = make_loop_fn("medium_solver", 30)
        seq_med = list(range(30))
        r_med = 0
        for _ in range(1200):
            r_med += medium_solver(seq_med, 1)
            u_med = t.jit_unit(medium_solver.__code__)
            if u_med is not None:
                break

        sb_after_med = t.jit_stats()["spend_band"]
        med_nw = u_med["nwords"] if u_med else 0
        med_eff = u_med["effort"] if u_med else None
        med_cmp = u_med["compiles"] if u_med else 0

        # 50 branches -> ~499 IR words (>= 400 giant threshold in Band 0).
        giant_solver = make_loop_fn("giant_solver", 50)
        seq_giant = list(range(50))
        r_giant = 0
        for _ in range(1200):
            r_giant += giant_solver(seq_giant, 1)
            u_giant = t.jit_unit(giant_solver.__code__)
            if u_giant is not None:
                break

        giant_nw = u_giant["nwords"] if u_giant else 0
        giant_eff = u_giant["effort"] if u_giant else None
        giant_cmp = u_giant["compiles"] if u_giant else 0

        # Now enter Band >= 1 and compile a 320-399 word loop: must start COMPACT.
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

        d = {"k": 3}
        for idx in range(30):
            make_filler(idx)(1100, d)
            if t.jit_stats()["spend_band"] >= 1:
                break
        sb_storm = t.jit_stats()["spend_band"]

        storm_med = make_loop_fn("storm_med", 35)
        seq_storm = list(range(35))
        r_storm = 0
        u_storm = None
        for _ in range(3000):
            r_storm += storm_med(seq_storm, 1)
            u_storm = t.jit_unit(storm_med.__code__)
            if u_storm is not None:
                break

        print(repr((
            r_med,
            r_giant,
            r_storm,
            sb_after_med,
            med_nw,
            med_eff,
            med_cmp,
            giant_nw,
            giant_eff,
            giant_cmp,
            sb_storm,
            u_storm["nwords"] if u_storm else 0,
            u_storm["effort"] if u_storm else None,
        )))
        """
        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        (r_med, r_giant, r_storm, sb_med,
         med_nw, med_eff, med_cmp,
         giant_nw, giant_eff, giant_cmp,
         sb_storm, storm_nw, storm_eff) = ast.literal_eval(p_on.stdout.strip())

        self.assertEqual(sb_med, 0)
        self.assertGreaterEqual(med_nw, 240)
        self.assertLess(med_nw, 400)
        self.assertEqual(
            med_eff, "full",
            f"Band-0 {med_nw}-word hot loop must start at FULL (got {med_eff})",
        )
        self.assertEqual(med_cmp, 1)

        self.assertGreaterEqual(giant_nw, 400)
        self.assertEqual(
            giant_eff, "compact",
            f"Band-0 {giant_nw}-word giant loop must start at COMPACT (got {giant_eff})",
        )
        self.assertEqual(giant_cmp, 1)

        self.assertGreaterEqual(sb_storm, 1)
        self.assertGreaterEqual(storm_nw, 320)
        self.assertLess(storm_nw, 400)
        self.assertEqual(
            storm_eff, "compact",
            f"Band-1 {storm_nw}-word loop must stay COMPACT-first (got {storm_eff})",
        )

    def test_multiside_low_trip_non_numeric_trace_retires_while_winners_stay(self):
        # 1. A non-numeric multi-side (nsides >= 2) loop that attaches 2 sides
        #    during a high-trip warmup and then runs at ~3 iters/total-exit
        #    (dask / psutil._WrapNumbers.run pattern, previously slipping past
        #    the < 2 floor) must retire promptly via low_trip_dispatch.
        # 2. A high-trip multi-side non-numeric loop (~12 iters/total-exit,
        #    pyflate/fastapi pattern) and an unboxed numeric multi-side loop
        #    (>= 4 unboxed ops, ~3-4 iters/total-exit, nbody/scimark pattern)
        #    must stay compiled and active with 0 thrash.
        src = """
        import array
        import _testinternalcapi as t

        # (1) Non-numeric multi-side branching loop (dict lookup + list append,
        #     < 4 unboxed arithmetic ops).
        def wrap_like(keys, table, out):
            ap = out.append
            for k in keys:
                v = table[k]
                if v == 1:
                    ap(10)
                elif v == 2:
                    ap(20)
                else:
                    ap(30)
            return len(out)

        table = {"a": 1, "b": 2, "c": 3}
        # Phase 1: warm root on 'a', then attach 2 sides ('b' and 'c') at
        # ~12 iters/total-exit so both side traces link cleanly.
        out = []
        wrap_like(["a"] * 700, table, out)
        p1 = (["a"] * 11 + ["b"] + ["a"] * 11 + ["c"]) * 35
        for _ in range(3):
            out.clear()
            wrap_like(p1, table, out)
        trees_before = [t.trace_side_info(wrap_like.__code__, e[0])
                        for e in t.trace_entries(wrap_like.__code__)]
        trees_before = [tr for tr in trees_before if tr]
        sides_before = (len(trees_before[0]) - 1) if trees_before else 0

        # Phase 2: switch to ~3 iters per total exit (2 'a' + 1 side = 3 iters/exit,
        # with enough loop completions to cross the window past Phase 1's warmup).
        p2 = ["a", "a", "b", "a", "a", "c"] * 4
        for _ in range(260):
            out.clear()
            assert wrap_like(p2, table, out) == len(p2)

        COMPILED = 2
        wrap_compiled_after = COMPILED in [e[1] for e in t.trace_entries(wrap_like.__code__)]
        thrash_after_wrap = t.trace_summary()["aborts"].get("thrash", 0)

        # (2) High-trip multi-side non-numeric loop (~12 iters/exit): must stay active.
        def high_trip_non_num(keys, table, out):
            ap = out.append
            for k in keys:
                v = table[k]
                if v == 1:
                    ap(1)
                elif v == 2:
                    ap(2)
                else:
                    ap(3)
            return len(out)

        out2 = []
        high_trip_non_num(["a"] * 700, table, out2)
        hi_batch = (["a"] * 12 + ["b"] + ["a"] * 12 + ["c"]) * 40
        for _ in range(4):
            out2.clear()
            assert high_trip_non_num(hi_batch, table, out2) == len(hi_batch)
        hi_compiled = COMPILED in [e[1] for e in t.trace_entries(high_trip_non_num.__code__)]

        # (3) Unboxed numeric multi-side kernel (>= 4 unboxed double ops) running
        #     at ~3.5 iters/exit: must stay active because numeric payoff is huge.
        def numeric_multiside(xs, ys, tags):
            acc = 0.0
            for i in range(len(tags)):
                x = xs[i]
                y = ys[i]
                t0 = x * y + x - y
                t1 = t0 * 0.5 + x * x - y * y
                tag = tags[i]
                if tag == 0:
                    acc += t1 + 1.0
                elif tag == 1:
                    acc += t1 + 2.0
                else:
                    acc += t1 + 3.0
            return acc

        n_warm = 800
        xs_w = array.array("d", [float(i & 15) * 0.25 for i in range(n_warm)])
        ys_w = array.array("d", [float((i + 3) & 15) * 0.5 for i in range(n_warm)])
        numeric_multiside(xs_w, ys_w, [0] * n_warm)
        tags_p1 = ([0] * 10 + [1] + [0] * 10 + [2]) * 35
        xs_p1 = array.array("d", [float(i & 15) * 0.25 for i in range(len(tags_p1))])
        ys_p1 = array.array("d", [float((i + 3) & 15) * 0.5 for i in range(len(tags_p1))])
        for _ in range(3):
            numeric_multiside(xs_p1, ys_p1, tags_p1)
        tags_p2 = [0, 0, 0, 1, 0, 0, 0, 2] * 30  # 240 iters, 60 linked exits -> ~3.9 it/ex
        xs_p2 = array.array("d", [float(i & 15) * 0.25 for i in range(len(tags_p2))])
        ys_p2 = array.array("d", [float((i + 3) & 15) * 0.5 for i in range(len(tags_p2))])
        for _ in range(40):
            numeric_multiside(xs_p2, ys_p2, tags_p2)
        num_compiled = COMPILED in [e[1] for e in t.trace_entries(numeric_multiside.__code__)]
        thrash_final = t.trace_summary()["aborts"].get("thrash", 0)

        print(repr((
            sides_before,
            wrap_compiled_after,
            thrash_after_wrap,
            hi_compiled,
            num_compiled,
            thrash_final - thrash_after_wrap,
        )))
        """
        p = _run_py(src, jit="always", trace="on", extra_args=("-X", "trace_dump=summary"))
        self.assertEqual(p.returncode, 0, p.stderr)
        (sides_before, wrap_after, thrash_wrap,
         hi_compiled, num_compiled, thrash_winners) = ast.literal_eval(
            p.stdout.strip().splitlines()[-1]
        )
        self.assertGreaterEqual(sides_before, 2, f"expected >=2 linked sides before phase 2 (got {sides_before})")
        self.assertFalse(wrap_after, "non-numeric ~3 it/ex multi-side trace must retire")
        self.assertGreaterEqual(thrash_wrap, 1)
        self.assertIn("reason=low_trip_dispatch", p.stderr)
        self.assertTrue(hi_compiled, "high-trip multi-side non-numeric trace must stay active")
        self.assertTrue(num_compiled, "unboxed numeric multi-side trace must stay active")
        self.assertEqual(thrash_winners, 0, "winning traces must incur 0 thrash")

    def test_non_numeric_side_admission_gated_below_4_iters_per_exit(self):
        # Once a non-numeric call-bearing trace has 1 linked side trace
        # (nsides >= 1) and runs at < 4 iters/total-exit, side admission must
        # refuse expanding to a 2nd side trace (preventing side-trace churn
        # like psutil._WrapNumbers.run in dask).
        src = """
        import _testinternalcapi as t

        def wrap_gate(keys, table, out):
            ap = out.append
            for k in keys:
                v = table[k]
                if v == 1:
                    ap(10)
                elif v == 2:
                    ap(20)
                else:
                    ap(30)
            return len(out)

        table = {"a": 1, "b": 2, "c": 3}
        out = []
        # Warm root on 'a', then attach exactly 1 side trace on 'b' (~12 it/ex).
        wrap_gate(["a"] * 700, table, out)
        out.clear()
        wrap_gate((["a"] * 12 + ["b"]) * 50, table, out)
        trees_1 = [t.trace_side_info(wrap_gate.__code__, e[0])
                   for e in t.trace_entries(wrap_gate.__code__)]
        trees_1 = [tr for tr in trees_1 if tr]
        sides_1 = (len(trees_1[0]) - 1) if trees_1 else 0

        # Now run at ~2.5 iters/total-exit while heating the 'c' branch:
        # side admission must refuse compiling a 2nd side trace (sides <= 1).
        low_batch = ["a", "a", "b", "a", "c"] * 12
        for _ in range(40):
            out.clear()
            assert wrap_gate(low_batch, table, out) == len(low_batch)

        s = t.trace_summary()
        print(repr((sides_1, s["sides_compiled"])))
        """
        p = _run_py(src, jit="always", trace="on")
        self.assertEqual(p.returncode, 0, p.stderr)
        sides_1, sides_compiled = ast.literal_eval(p.stdout.strip().splitlines()[-1])
        self.assertEqual(sides_1, 1, f"expected 1 linked side before low-trip phase (got {sides_1})")
        self.assertEqual(
            sides_compiled, 1,
            f"non-numeric nsides>=1 trace at <4 iters/exit must not admit a 2nd side (got {sides_compiled})",
        )

    def test_forcing_modes_unaffected(self):
        # PYTHON_JIT=always and PYTHON_TRACE=always must remain unaffected.
        src = """
        import _testinternalcapi as t

        def make_med():
            lines = ["def med_always(x):", "    acc = 0"]
            for k in range(30):
                lines.append(f"    if x == {k}:")
                lines.append(f"        acc += x + {k + 1}")
            lines.append("    return acc")
            ns = {}
            exec("\\n".join(lines), ns)
            return ns["med_always"]

        med_always = make_med()
        r1 = med_always(7)
        u1 = t.jit_unit(med_always.__code__)

        def tiny_branch(keys, tbl):
            s = 0
            for k in keys:
                v = tbl[k]
                if v == 1:
                    s += 1
                elif v == 2:
                    s += 2
                else:
                    s += 3
            return s

        tbl = {"a": 1, "b": 2, "c": 3}
        r2 = tiny_branch(["a", "b", "c"] * 10, tbl)
        ts = t.trace_summary()
        print(repr((
            r1,
            r2,
            u1 is not None,
            u1["effort"] if u1 else None,
            ts["roots_compiled"] >= 1,
        )))
        """
        p_off = _run_py(src, jit="off", trace="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want1, want2 = ast.literal_eval(p_off.stdout.strip())[:2]

        p_always = _run_py(src, jit="always", trace="always")
        self.assertEqual(p_always.returncode, 0, p_always.stderr)
        got1, got2, u1_ok, u1_eff, trace_ok = ast.literal_eval(p_always.stdout.strip())
        self.assertEqual((got1, got2), (want1, want2))
        self.assertTrue(u1_ok)
        self.assertEqual(u1_eff, "full")
        self.assertTrue(trace_ok)


if __name__ == "__main__":
    unittest.main()
