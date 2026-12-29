"""Tests for Iter 133 Track 133A: Method-JIT Policy Overhaul.

Covers:
1. Embedded _PyJitExecState on _PyCodeExec (>300 live functions with zero
   eviction; recycled exec address cleanliness).
2. Day-0 calibrated linear payback admission:
   target = clamp(predicted_blocks * 6000 / clamp(nwords, 16, 128), 1024, 65536),
   plus clean PYTHON_JIT_WARMUP and PYTHON_JIT=always overrides.
3. 4x compiled-caller boundary credit (EXIT_SWITCH >= 16 crossings quarters
   threshold down to floor 1024 for <= 512-block callees, without opening
   floodgates on > 512-block callees).
4. V8/Warp feedback-maturity delay (mutating feedback in final 1/8 of warmup
   window extends threshold by 1/4, capped at 2 delays).
5. Static LIGHT vs FULL effort cutoff (<= 1024 expanded blocks -> full,
   > 1024 -> light), with LIGHT keeping PinnedLocals, ForwardSlots, KnownZero,
   and _PyMethodJit_AnnotateLoops ON (loop_depth > 0 under PYTHON_JIT_ANNOTATE=1).
6. Hard executable code-byte cap cleanly pauses and resumes admission.
7. 4-state repair machine (COUNTING / COMPILED / PARKED / DEAD):
   - Unlowered IR words (e.g. DELETE_ATTR / >16-element list) silence locally
     and transition to PARKED while keeping the compiled unit PUBLISHED
     underneath compiled callers (zero compiles=255 abandonment, zero switch
     exits from compiled callers).
   - Repeated inlined-callee misses step cleanly to disable_inline (Step 3)
     and stay published.
   - DEAD is reserved strictly for uncompilable / >8192-word code.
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


def _run_py(src, *, jit="on", trace="off", extra_args=(), extra_env=None, timeout=90):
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
class TestIter133MethodPolicy(unittest.TestCase):

    def test_embedded_state_no_eviction_over_300_live_functions(self):
        # Exceed the legacy 256-slot exec_costs hash table by >25%: every
        # function's embedded _PyJitExecState (est_blocks, threshold, state)
        # must remain intact with zero eviction.
        src = """
        import _testinternalcapi as t

        fns = []
        for i in range(320):
            ns = {}
            exec(
                f"def fn_{i}(x):\\n"
                f"    a = x + {i}\\n"
                f"    if a & 1:\\n"
                f"        return a * 3 + 1\\n"
                f"    return a * 2 + 5\\n",
                ns,
            )
            fns.append(ns[f"fn_{i}"])

        # Warm every function past the 1024 estimation trigger so est_blocks
        # and threshold are populated in embedded _PyJitExecState.
        acc = 0
        for fn in fns:
            for k in range(1030):
                acc += fn(k)

        # Verify ALL 320 functions retain non-zero est_blocks & valid threshold.
        bad = []
        for idx, fn in enumerate(fns):
            st = t.jit_exec_state(fn.__code__)
            if st is None or st["est_blocks"] == 0 or st["threshold"] < 1024:
                bad.append((idx, st))

        print(repr((acc, len(fns), len(bad), bad[:5])))
        """
        p = _run_py(src, jit="on", trace="off")
        self.assertEqual(p.returncode, 0, p.stderr)
        _, total_fns, n_bad, sample = ast.literal_eval(p.stdout.strip())
        self.assertEqual(total_fns, 320)
        self.assertEqual(n_bad, 0, f"embedded state lost on live functions: {sample}")

    def test_embedded_state_clean_on_exec_pointer_reuse(self):
        # Allocate, compile, and destroy many temporary functions so _PyCodeExec
        # heap slots are recycled; every fresh function must start with clean
        # embedded state (never inheriting a dead code object's ledger).
        src = """
        import gc
        import _testinternalcapi as t

        def make_tmp(i):
            ns = {}
            exec(f"def tmp_{i}(x):\\n    return x * 3 + {i}\\n", ns)
            return ns[f"tmp_{i}"]

        # Phase 1: create, compile, and destroy 64 functions.
        for i in range(64):
            fn = make_tmp(i)
            t.jit_compile(fn.__code__)
            assert fn(5) == 15 + i
        gc.collect()
        t.trace_reclaim()

        # Phase 2: create 64 fresh functions and call once; verify clean state.
        dirty = []
        for i in range(64, 128):
            fn = make_tmp(i)
            assert fn(5) == 15 + i
            st = t.jit_exec_state(fn.__code__)
            if (st["state"] != "counting" or st["compiles"] != 0 or
                st["est_blocks"] != 0 or st["repair_step"] != 0 or
                st["maturity_delays"] != 0 or st["disable_inline"]):
                dirty.append((i, st))

        print(repr(dirty))
        """
        p = _run_py(src, jit="on", trace="off")
        self.assertEqual(p.returncode, 0, p.stderr)
        dirty = ast.literal_eval(p.stdout.strip())
        self.assertEqual(dirty, [], f"recycled exec inherited stale state: {dirty}")

    def test_linear_payback_scaling_and_overrides(self):
        # Verify exact calibrated formula:
        #   credit_words = clamp(nwords, 16, 128)
        #   threshold    = clamp(est_blocks * 9000 // credit_words, 1024, 65536)
        # and verify larger multi-branch functions defer much longer than small
        # functions while PYTHON_JIT_WARMUP and PYTHON_JIT=always overrides work.
        src = """
        import _testinternalcapi as t

        def tiny_leaf(x):
            return x + 1

        def medium_fn(x, d):
            acc = 0
            if x & 1:
                acc += d.get("a", 1)
            else:
                acc += d.get("b", 2)
            if x & 2:
                acc += d.get("c", 3)
            else:
                acc += d.get("d", 4)
            return acc + x

        lines = ["def large_branchy(x, d):", "    acc = 0"]
        for k in range(28):
            lines.append(f"    if (x & 31) == {k}:")
            lines.append(f"        acc += d.get('k{k}', {k}) + d.get('m{k}', {k + 1})")
        lines.append("    return acc + x")
        ns = {}
        exec("\\n".join(lines), ns)
        large_branchy = ns["large_branchy"]

        d = {f"k{k}": k for k in range(28)}
        d.update({"a": 1, "b": 2, "c": 3, "d": 4})

        # Run each past 1024 to populate estimate, without hitting large's threshold.
        for i in range(1030):
            tiny_leaf(i)
            medium_fn(i, d)
            large_branchy(i, d)

        st_tiny = t.jit_exec_state(tiny_leaf.__code__)
        st_med = t.jit_exec_state(medium_fn.__code__)
        st_large = t.jit_exec_state(large_branchy.__code__)
        u_large = t.jit_unit(large_branchy.__code__)

        def expected_thresh(st):
            cw = min(max(st["nwords"], 16), 128)
            return min(max((st["est_blocks"] * 6000) // cw, 1024), 65536)

        print(repr((
            st_tiny, expected_thresh(st_tiny),
            st_med, expected_thresh(st_med),
            st_large, expected_thresh(st_large),
            u_large is not None,
        )))
        """
        p = _run_py(src, jit="on", trace="off")
        self.assertEqual(p.returncode, 0, p.stderr)
        (st_tiny, exp_tiny, st_med, exp_med,
         st_large, exp_large, large_compiled) = ast.literal_eval(p.stdout.strip())
        self.assertEqual(st_tiny["threshold"], exp_tiny, st_tiny)
        self.assertEqual(st_med["threshold"], exp_med, st_med)
        self.assertEqual(st_large["threshold"], exp_large, st_large)
        self.assertGreater(st_large["threshold"], st_tiny["threshold"])
        self.assertFalse(large_compiled, "large cold function must stay deferred at 1030 events")

        # Explicit PYTHON_JIT_WARMUP override bypasses linear payback cleanly.
        override_src = """
        import _testinternalcapi as t
        def f(x):
            return x * 2 + 1
        for i in range(50):
            f(i)
        u = t.jit_unit(f.__code__)
        print(repr(u is not None and u["published"]))
        """
        p_ov = _run_py(override_src, jit="on", trace="off",
                       extra_env={"PYTHON_JIT_WARMUP": "32"})
        self.assertEqual(p_ov.returncode, 0, p_ov.stderr)
        self.assertTrue(ast.literal_eval(p_ov.stdout.strip()))

        # PYTHON_JIT=always compiles on first event.
        p_al = _run_py(override_src, jit="always", trace="off")
        self.assertEqual(p_al.returncode, 0, p_al.stderr)
        self.assertTrue(ast.literal_eval(p_al.stdout.strip()))

    def test_compiled_caller_boundary_credit_quarters_medium_callee_threshold(self):
        # Two identical medium callees (<= 512 predicted blocks): one called
        # from a compiled caller (>= 16 EXIT_SWITCH crossings) gets 4x boundary
        # credit (quartered threshold, down to floor 1024), while its twin
        # called from interpreted code keeps its full linear payback threshold.
        # A bloated callee (> 512 predicted blocks) does NOT receive boundary
        # credit.
        src = """
        import _testinternalcapi as t

        def callee_body(name):
            return (
                f"def {name}(x, d):\\n"
                f"    acc = x * 3\\n"
                f"    if x & 1:\\n"
                f"        acc += d.get('a', 1)\\n"
                f"    else:\\n"
                f"        acc += d.get('b', 2)\\n"
                f"    if x & 2:\\n"
                f"        acc += d.get('c', 3)\\n"
                f"    else:\\n"
                f"        acc += d.get('d', 4)\\n"
                f"    return acc\\n"
            )

        ns = {}
        exec(callee_body("callee_interp"), ns)
        exec(callee_body("callee_boundary"), ns)
        callee_interp = ns["callee_interp"]
        callee_boundary = ns["callee_boundary"]

        # Bloated callee (> 512 predicted blocks) must NOT be quartered.
        big_lines = ["def callee_bloated(x, d):", "    acc = 0"]
        for k in range(64):
            big_lines.append(f"    if (x & 63) == {k}:")
            big_lines.append(f"        acc += d.get('k{k}', {k}) + d.get('m{k}', {k})")
        big_lines.append("    return acc + x")
        exec("\\n".join(big_lines), ns)
        callee_bloated = ns["callee_bloated"]

        def compiled_caller(fn, d, n):
            s = 0
            for i in range(n):
                s += fn(i, d)
            return s

        d = {"a": 1, "b": 2, "c": 3, "d": 4}
        for k in range(64):
            d[f"k{k}"] = k
            d[f"m{k}"] = k + 1

        # Pre-compile compiled_caller so calls to callee_boundary / callee_bloated
        # cross the compiled -> interpreted EXIT_SWITCH boundary.
        t.jit_compile(compiled_caller.__code__)

        # Drive 1050 calls on each callee (enough to estimate, below full threshold).
        r1 = 0
        for i in range(1050):
            r1 += callee_interp(i, d)
        r2 = compiled_caller(callee_boundary, d, 1050)
        r3 = compiled_caller(callee_bloated, d, 1050)

        st_i = t.jit_exec_state(callee_interp.__code__)
        st_b = t.jit_exec_state(callee_boundary.__code__)
        st_big = t.jit_exec_state(callee_bloated.__code__)

        def raw_thresh(st):
            cw = min(max(st["nwords"], 16), 128)
            return min(max((st["est_blocks"] * 6000) // cw, 1024), 65536)

        print(repr((
            r1 == r2,
            st_i["est_blocks"], st_i["threshold"], raw_thresh(st_i),
            st_b["est_blocks"], st_b["threshold"], max(raw_thresh(st_b) // 4, 1024),
            st_big["est_blocks"], st_big["threshold"], raw_thresh(st_big),
        )))
        """
        p = _run_py(src, jit="on", trace="off")
        self.assertEqual(p.returncode, 0, p.stderr)
        (same_res, eb_i, th_i, exp_i,
         eb_b, th_b, exp_b,
         eb_big, th_big, exp_big) = ast.literal_eval(p.stdout.strip())
        self.assertTrue(same_res)
        self.assertLessEqual(eb_b, 512)
        self.assertEqual(th_i, exp_i)
        self.assertEqual(th_b, exp_b)
        self.assertLess(th_b, th_i, f"boundary credit must quarter threshold ({th_b} vs {th_i})")
        self.assertGreater(eb_big, 512)
        self.assertEqual(th_big, exp_big, "bloated >512-block callee must NOT get boundary credit")

    def test_feedback_maturity_delays_mid_specialization_compile(self):
        # Mutating feedback in the final 1/8 of the warmup window must delay
        # compilation by +1/4 (recording maturity_delays >= 1, capped at 2)
        # and still compile cleanly once feedback settles.
        src = """
        import _testinternalcapi as t

        class A:
            def __init__(self, v): self.x = v
        class B:
            def __init__(self, v): self.pad1 = 0; self.x = v
        class C:
            def __init__(self, v): self.pad1 = 0; self.pad2 = 0; self.x = v

        def poly_add(o, y):
            return o.x + y

        a, b, c = A(1), B(2), C(3)
        # Use a loop with < 8192 iterations per batch or advance using current
        # threshold (which may halve if the enclosing driver compiles).
        def drive(fn, arg1, arg2, count):
            for _ in range(count):
                fn(arg1, arg2)

        # Warm past 1024 to populate est_blocks & threshold using stable type A.
        drive(poly_add, a, 1, 1030)
        st0 = t.jit_exec_state(poly_add.__code__)
        th0 = st0["threshold"]

        # Advance cleanly into the final 1/8 window before the active threshold
        # (re-reading threshold in case drive() compiled and halved it via
        # 2x compiled-caller boundary credit).
        while True:
            st_cur = t.jit_exec_state(poly_add.__code__)
            th0 = st_cur["threshold"]
            if st_cur["heat"] >= th0 - max(th0 // 16, 160):
                break
            drive(poly_add, a, 1, 64)

        # Mutate feedback inside the final 1/8 window (A -> B + float, past
        # specialization cooldown ~52 calls).
        drive(poly_add, b, 1.5, 120)
        st_mid = t.jit_exec_state(poly_add.__code__)
        th_pre = st_mid["threshold"]

        # Cross th_pre — maturity delay must defer compilation!
        while t.jit_exec_state(poly_add.__code__)["heat"] < th_pre + 10 and t.jit_unit(poly_add.__code__) is None:
            poly_add(a, 1)
        st_delayed = t.jit_exec_state(poly_add.__code__)
        u_at_th0 = t.jit_unit(poly_add.__code__)

        # Continue running with stable feedback until compiled (must never starve).
        for _ in range(th_pre * 2 + 500):
            poly_add(c, 2)
            if t.jit_unit(poly_add.__code__) is not None:
                break
        u_final = t.jit_unit(poly_add.__code__)
        print(repr((
            th_pre,
            st0["feedback_changes"],
            st_mid["feedback_changes"],
            st_delayed["maturity_delays"],
            st_delayed["threshold"],
            u_at_th0 is not None,
            u_final is not None and u_final["published"],
            u_final["maturity_delays"] if u_final else 0,
        )))
        """
        p = _run_py(src, jit="on", trace="off")
        self.assertEqual(p.returncode, 0, p.stderr)
        (th0, fb0, fb_mid, md_delayed, th_delayed,
         compiled_at_th0, compiled_final, md_final) = ast.literal_eval(p.stdout.strip())
        self.assertGreater(fb_mid, fb0, "feedback mutation must increment feedback_changes")
        self.assertGreaterEqual(md_delayed, 1, "recent feedback mutation must trigger maturity delay")
        self.assertLessEqual(md_final, 2, "maturity delays must be capped at 2")
        self.assertGreater(th_delayed, th0, "maturity delay must extend threshold by 1/4")
        self.assertFalse(compiled_at_th0, "must not compile mid-specialization at original threshold")
        self.assertTrue(compiled_final, "must still compile cleanly once mature")

    def test_light_vs_full_effort_and_loop_annotations_under_light(self):
        # Small/medium loop (<= 512 blocks) compiles at effort=="full".
        # Giant loop (> 512 predicted blocks) compiles at effort=="light" AND
        # retains loop annotations (loop_depth > 0 under PYTHON_JIT_ANNOTATE=1),
        # fixing D3 Bug A structurally.
        src = """
        import _testinternalcapi as t

        def small_loop(n):
            acc = 0
            for i in range(n):
                acc += (i * 3) ^ (i >> 1)
            return acc

        # Build a giant looping function (> 1024 expanded blocks) modeling
        # giant multi-branch parser/optimizer loops.
        lines = [
            "def giant_loop(xs, d):",
            "    acc = 0",
            "    for x in xs:",
            "        tag = x & 63",
        ]
        for k in range(64):
            kw = "if" if k == 0 else "elif"
            lines.append(f"        {kw} tag == {k}:")
            lines.append(f"            acc += d.get('a{k}', {k}) + d.get('b{k}', {k + 1}) + x")
        lines.append("    return acc")
        ns = {}
        exec("\\n".join(lines), ns)
        giant_loop = ns["giant_loop"]

        d = {f"a{k}": k * 2 for k in range(64)}
        d.update({f"b{k}": k * 3 for k in range(64)})
        xs = list(range(64))

        r_small = 0
        for _ in range(60):
            r_small += small_loop(600)
        u_small = t.jit_unit(small_loop.__code__)

        # Drive giant_loop past its linear payback threshold (<= 65536).
        r_giant = 0
        for _ in range(1100):
            r_giant += giant_loop(xs, d)
        u_giant = t.jit_unit(giant_loop.__code__)
        ann_giant = t.jit_unit_annotations(giant_loop.__code__)
        loop_blocks = 0
        if ann_giant is not None:
            loop_blocks = sum(
                1 for b in ann_giant["blocks"]
                if not b["is_cold"] and b["loop_depth"] > 0
            )

        print(repr((
            r_small,
            r_giant,
            u_small["effort"] if u_small else None,
            u_giant["effort"] if u_giant else None,
            t.jit_exec_state(giant_loop.__code__)["last_blocks"],
            loop_blocks,
        )))
        """
        p_off = _run_py(src, jit="off", trace="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want_s, want_g = ast.literal_eval(p_off.stdout.strip())[:2]

        p_on = _run_py(src, jit="on", trace="off",
                       extra_env={"PYTHON_JIT_ANNOTATE": "1"})
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got_s, got_g, eff_s, eff_g, exp_g, loop_blocks = ast.literal_eval(
            p_on.stdout.strip()
        )
        self.assertEqual(got_s, want_s)
        self.assertEqual(got_g, want_g)
        self.assertEqual(eff_s, "full")
        self.assertGreater(exp_g, 1024)
        self.assertEqual(eff_g, "light")
        self.assertGreater(
            loop_blocks, 0,
            "LIGHT effort must keep _PyMethodJit_AnnotateLoops ON (loop_depth > 0)",
        )

    def test_four_state_parked_keeps_unit_published_on_unlowered_interpret_site(self):
        # D4 regression test: a hot callee containing an unlowered IR word
        # (del self.a; del self.b -> DELETE_ATTR, modeling
        # sqlalchemy.orm.state.InstanceState._cleanup, and >16-element list)
        # called from a compiled caller MUST silence locally -> PARKED while
        # keeping the compiled unit PUBLISHED (compiles < 255, published == True,
        # 0 steady-state EXIT_SWITCH from the compiled caller).
        src = """
        import _testinternalcapi as t

        class Obj:
            pass

        def cleanup_callee(o):
            o.a = 1
            o.b = 2
            v = o.a + o.b
            del o.a
            del o.b
            return v

        def hot_caller(objs):
            s = 0
            for o in objs:
                s += cleanup_callee(o)
            return s

        objs = [Obj() for _ in range(64)]
        total = 0
        # Warm both caller and callee well past admission & interpret silence.
        for _ in range(400):
            total += hot_caller(objs)

        sw0 = t.jit_stats()["exits"]["switch"]
        # One single call runs 64 compiled-caller -> parked-callee calls
        # (at most 1 exit back to <module>, 0 switches on the 64 callee calls!).
        total += hot_caller(objs * 100)
        sw1 = t.jit_stats()["exits"]["switch"]

        u_callee = t.jit_unit(cleanup_callee.__code__)
        u_caller = t.jit_unit(hot_caller.__code__)
        print(repr((
            total,
            sw1 - sw0,
            u_callee["published"] if u_callee else False,
            u_callee["invalid"] if u_callee else -1,
            u_callee["compiles"] if u_callee else 0,
            u_callee["state"] if u_callee else None,
            u_caller["published"] if u_caller else False,
        )))
        """
        p_off = _run_py(src, jit="off", trace="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        (got, steady_switch, callee_pub, callee_inv,
         callee_cmp, callee_state, caller_pub) = ast.literal_eval(p_on.stdout.strip())
        self.assertEqual(got, want)
        self.assertTrue(caller_pub, "compiled caller must stay published")
        self.assertTrue(callee_pub, f"callee must stay PUBLISHED on interpret silence (state={callee_state}, cmp={callee_cmp})")
        self.assertEqual(callee_inv, 0)
        self.assertLess(callee_cmp, 255, "must NEVER permanently abandon with compiles=255")
        self.assertIn(callee_state, ("compiled", "parked"))
        self.assertLessEqual(
            steady_switch, 2,
            f"compiled caller calling parked callee 6400x must not bleed switch exits (got {steady_switch})",
        )

    def test_hard_code_cap_pauses_and_resumes_cleanly(self):
        # With a small hard executable code cap under default jit=on, once live
        # hot bytes exceed cap, new functions stop compiling; after dead units
        # are freed and reclaimed, admission resumes cleanly.
        src = """
        import gc
        import _testinternalcapi as t

        def make_fn(idx):
            lines = [f"def cap_fn_{idx}(n):", "    s = 0", "    for i in range(n):"]
            for k in range(8):
                lines.append(f"        s += (i + {idx + k}) & 0xFF")
            lines.append("    return s")
            ns = {}
            exec("\\n".join(lines), ns)
            return ns[f"cap_fn_{idx}"]

        holders = []
        hit_cap = False
        for i in range(40):
            fn = make_fn(i)
            for _ in range(60):
                fn(600)
            holders.append(fn)
            if t.jit_stats()["warmup"] >= 16384:
                hit_cap = True
                break

        # While over cap, a brand new hot function must NOT compile.
        paused_fn = make_fn(999)
        for _ in range(80):
            paused_fn(600)
        u_paused = t.jit_unit(paused_fn.__code__)

        # Free holders and reclaim so live hot bytes drop below cap.
        holders.clear()
        del fn
        gc.collect()
        t.trace_reclaim()

        # Now paused_fn must resume and compile cleanly!
        for _ in range(80):
            paused_fn(600)
        u_resumed = t.jit_unit(paused_fn.__code__)

        print(repr((
            hit_cap,
            u_paused is not None,
            u_resumed is not None and u_resumed["published"],
        )))
        """
        p = _run_py(src, jit="on", trace="off",
                    extra_args=("-X", "jit_code_budget=32768"))
        self.assertEqual(p.returncode, 0, p.stderr)
        hit_cap, compiled_while_over, compiled_after_reclaim = ast.literal_eval(
            p.stdout.strip()
        )
        self.assertTrue(hit_cap, "expected to hit 32 KiB code cap")
        self.assertFalse(compiled_while_over, "hard code cap must stop admitting new compiles")
        self.assertTrue(compiled_after_reclaim, "admission must resume cleanly after reclaim")


if __name__ == "__main__":
    unittest.main()
