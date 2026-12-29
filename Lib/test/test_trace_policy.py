"""Tests for trace-tree & cache policy (T9) and trace observability (O9).

Covers:
- Default-mode per-tree side cap, side depth cap, and peeled-prefix duplicate
  exit suppression (no duplicate side trees for steady-state guards).
- Peeled-prefix exit iteration accounting (exiting before trace.Loop does not
  inflate root iterations).
- Global trace code-byte budget (PYTHON_TRACE_CODE_BUDGET) and live code-byte
  tracking across install, side-install, and unlink.
- Exit-rate heat gating for cold side exits under default mode.
- Perf-map output via -X jit_perf_map and PYTHON_JIT_PERF_MAP=1 without the
  -X perf trampoline blackout, distinguishing py::trace:root: and
  py::trace:side: entries.
- _testinternalcapi.trace_summary() schema/invariants and -X trace_dump=summary
  stderr output without per-trace IR dump overhead.
"""

import ast
import os
import sys
import textwrap
import unittest

from test.support import import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_summary"):
    raise unittest.SkipTest("tracing is compiled out")

JIT = unittest.skipUnless(sys._jit.is_available(), "the JIT is not available")


def run_eval(source, *extra_args, jit="always", trace="on", extra_env=None):
    env = {"PYTHON_JIT": jit, "PYTHON_TRACE": trace, "__isolated": False}
    if extra_env:
        env.update(extra_env)
    res = script_helper.assert_python_ok(
        *extra_args, "-c", textwrap.dedent(source), **env)
    return ast.literal_eval(res.out.decode().splitlines()[-1])


@JIT
class TracePolicyTests(unittest.TestCase):

    def test_peeled_duplicate_exits_not_armed_in_default_mode(self):
        # An alternating loop compiled under PYTHON_TRACE=on should not arm
        # duplicate peeled-prefix copies of steady-state body guards, so it
        # grows a single side trace for the alternate branch rather than two.
        got = run_eval("""
            import _testinternalcapi as t

            def flip(n):
                a = b = 0
                for i in range(n):
                    if i & 1:
                        a += 1
                    else:
                        b += 2
                return a, b

            for _ in range(5):
                assert flip(2000) == (1000, 2000)

            trees = [t.trace_side_info(flip.__code__, e[0])
                     for e in t.trace_entries(flip.__code__)]
            trees = [tr for tr in trees if tr]
            root = trees[0][0]
            linked_words = [x["word"] for x in root["exits"] if x["linked"]]
            # No word should have two linked exits on the root (peeled + loop).
            print((len(trees[0]), len(linked_words), len(set(linked_words))))
        """, jit="always", trace="on")
        ntraces, nlinked, nunique = got
        self.assertEqual(ntraces, 2)
        self.assertEqual(nlinked, nunique)

    def test_default_mode_caps_sides_and_depth(self):
        # Under PYTHON_TRACE=on, a branching loop is capped at <= 24 sides per
        # root and depth <= 4, while preserving exact results.
        got = run_eval("""
            import _testinternalcapi as t

            def phases(n):
                c = 0
                for i in range(n):
                    if i >= 100: c += 1
                    if i >= 200: c += 1
                    if i >= 300: c += 1
                    if i >= 400: c += 1
                    if i >= 500: c += 1
                    if i >= 600: c += 1
                    if i >= 700: c += 1
                    if i >= 800: c += 1
                    if i >= 900: c += 1
                return c

            expect = sum(min(i // 100, 9) for i in range(1000))
            t.trace_configure(10, 4)
            ok = True
            for _ in range(25):
                ok = ok and phases(1000) == expect

            trees = [t.trace_side_info(phases.__code__, e[0])
                     for e in t.trace_entries(phases.__code__)]
            trees = [tr for tr in trees if tr]
            tree = max(trees, key=len)
            depths = [tr["depth"] for tr in tree]
            print((ok, len(tree) - 1, max(depths)))
        """, jit="always", trace="on")
        ok, nsides, max_depth = got
        self.assertTrue(ok)
        self.assertLessEqual(nsides, 24)
        self.assertLessEqual(max_depth, 4)
        self.assertGreaterEqual(max_depth, 1)

    def test_global_code_budget_zero_disables_compilation(self):
        got = run_eval("""
            import _testinternalcapi as t

            def loop(n):
                s = 0
                for i in range(n):
                    s += i
                return s

            res = loop(2000)
            s = t.trace_summary()
            print((res == 2000 * 1999 // 2, s["code_budget"],
                   s["roots_compiled"], s["sides_compiled"],
                   s["trace_code_bytes"]))
        """, jit="always", trace="on", extra_env={"PYTHON_TRACE_CODE_BUDGET": "0"})
        self.assertEqual(got, (True, 0, 0, 0, 0))

    def test_global_code_budget_limits_growth(self):
        got = run_eval("""
            import _testinternalcapi as t

            def make_loop(k):
                ns = {}
                exec(f"def f(n):\\n s = 0\\n for i in range(n):\\n  s += i + {k}\\n return s", ns)
                return ns["f"]

            funcs = [make_loop(k) for k in range(20)]
            ok = True
            for k, fn in enumerate(funcs):
                ok = ok and fn(1000) == 1000 * 999 // 2 + 1000 * k
            s = t.trace_summary()
            print((ok, s["code_budget"], s["roots_compiled"], s["active_trees"],
                   s["trees_evicted"], s["trace_code_bytes"]))
        """, jit="always", trace="on", extra_env={"PYTHON_TRACE_CODE_BUDGET": "8192"})
        ok, budget, roots, active_trees, evicted, code_bytes = got
        self.assertTrue(ok)
        self.assertEqual(budget, 8192)
        self.assertGreaterEqual(roots, 1)
        # Global trace budget is a clean stop-admitting cap (no cold-tree eviction).
        self.assertEqual(evicted, 0)
        self.assertLess(active_trees, 20)
        self.assertGreater(code_bytes, 0)
        self.assertLessEqual(code_bytes, budget)

    def test_cold_tree_eviction_under_tight_budget(self):
        # Under a tight code budget, admission stops cleanly at the global cap
        # without evicting live traces: trace_code_bytes stays <= code_budget,
        # existing hot trees stay COMPILED, unadmitted loops stay COUNTING
        # (never blacklisted) and can compile once space is freed by unlink.
        got = run_eval("""
            import _testinternalcapi as t

            def make_loop(k):
                ns = {}
                exec(f"def f(n):\\n s = 0\\n for i in range(n):\\n  s += i + {k}\\n return s", ns)
                return ns["f"]

            first_a = make_loop(1)
            later_b = make_loop(2)
            later_c = make_loop(3)
            later_d = make_loop(4)

            assert first_a(600) == 600 * 599 // 2 + 600
            # Subsequent loops exceed a tight 4 KiB budget and must not evict first_a.
            assert later_b(2000) == 2000 * 1999 // 2 + 4000
            assert later_c(2000) == 2000 * 1999 // 2 + 6000
            assert later_d(2000) == 2000 * 1999 // 2 + 8000

            s1 = t.trace_summary()
            first_state = [e[1] for e in t.trace_entries(first_a.__code__)]
            later_states = [
                [e[1] for e in t.trace_entries(fn.__code__)]
                for fn in (later_b, later_c, later_d)
            ]

            # Unlinking first_a frees budget so an unadmitted loop can now compile.
            for e in t.trace_entries(first_a.__code__):
                t.trace_unlink(first_a.__code__, e[0], 3)
            # Re-run unadmitted loops well past backed-off thresholds.
            for idx, fn in enumerate((later_b, later_c, later_d), 2):
                assert fn(5000) == 5000 * 4999 // 2 + 5000 * idx
            s2 = t.trace_summary()
            print((s1["trees_evicted"], s1["trace_code_bytes"], s1["code_budget"],
                   first_state, later_states, s2["trace_code_bytes"],
                   s2["roots_compiled"] > s1["roots_compiled"]))
        """, jit="always", trace="on", extra_env={"PYTHON_TRACE_CODE_BUDGET": "4096"})
        (evicted, bytes1, budget, first_state, later_states,
         bytes2, admitted_after_unlink) = got
        COUNTING, COMPILED, BLACKLISTED = 0, 2, 3
        self.assertEqual(evicted, 0)
        self.assertLessEqual(bytes1, budget)
        self.assertLessEqual(bytes2, budget)
        self.assertEqual(first_state, [COMPILED])
        for st in later_states:
            self.assertNotIn(BLACKLISTED, st)
        self.assertTrue(any(st == [COUNTING] for st in later_states))
        self.assertTrue(admitted_after_unlink)

    def test_cold_exit_gated_by_heat_ratio(self):
        # A cold exit taken 1 time in 500 (0.2% < 1%) fires 200 times over
        # 100,000 iterations (> T_SIDE), yet default-mode ratio gating declines
        # compiling a cold side trace for it.
        got = run_eval("""
            import _testinternalcapi as t

            def cold_branch(n):
                s = 0
                for i in range(n):
                    if i % 500 == 499:
                        s += 10
                    else:
                        s += 1
                return s

            for _ in range(4):
                assert cold_branch(25000) == 25000 + 50 * 9

            trees = [t.trace_side_info(cold_branch.__code__, e[0])
                     for e in t.trace_entries(cold_branch.__code__)]
            trees = [tr for tr in trees if tr]
            print((len(trees), len(trees[0]) if trees else 0))
        """, jit="always", trace="on")
        ntrees, tree_len = got
        self.assertEqual(ntrees, 1)
        self.assertEqual(tree_len, 1)  # Root only, no cold side trace

    def test_peeled_prefix_bailout_does_not_inflate_iterations(self):
        # Entering a root trace and exiting immediately before trace.Loop must
        # not credit steady-state iterations, so a loop that repeatedly bails
        # out in the peeled prefix retires cleanly via thrash.
        got = run_eval("""
            import _testinternalcapi as t

            def short_trip(n):
                s = 0
                for i in range(n):
                    s += i
                return s

            t.trace_configure(10, 0)
            # Compile root trace on a long run
            assert short_trip(100) == 4950
            # Now repeatedly run 2-iteration calls (iter 0 in baseline, iter 1
            # enters root trace and finishes/exits in the peeled prefix with 0
            # steady-state iterations).
            before = t.trace_aborts().get("thrash", 0)
            for _ in range(2500):
                assert short_trip(2) == 1
            after = t.trace_aborts().get("thrash", 0)
            print(after - before)
        """, jit="always", trace="on")
        self.assertGreaterEqual(got, 1)

    def test_severe_thrash_blacklists_on_first_retirement_default_mode(self):
        # Under default mode (with heat gating active), a loop that completes
        # fewer than 4 iterations per unlinked exit blacklists on its first
        # retirement rather than recompiling a redundant second time.
        got = run_eval("""
            import _testinternalcapi as t

            def short_trip(n):
                s = 0
                for i in range(n):
                    s += i
                return s

            # Warm past T_LOOP=500 with a long call so the root compiles.
            assert short_trip(600) == 600 * 599 // 2
            # Repeatedly run 3-iteration calls (2 steady-state iters/exit < 4).
            before = t.trace_aborts().get("thrash", 0)
            for _ in range(400):
                assert short_trip(3) == 3
            after = t.trace_aborts().get("thrash", 0)
            states = [e[1] for e in t.trace_entries(short_trip.__code__)]
            print((after - before, states))
        """, jit="always", trace="on")
        thrash, states = got
        BLACKLISTED = 3
        self.assertEqual(thrash, 1)
        self.assertEqual(states, [BLACKLISTED])

    def test_header_sibling_backedges_share_thrash_blacklist(self):
        # A loop with multiple `continue` backedges targeting the same header
        # propagates thrash blacklisting across all siblings for that header
        # so the loop does not compile and thrash independently per backedge.
        got = run_eval("""
            import _testinternalcapi as t

            def multi_continue(items):
                s = 0
                for x in items:
                    if x == 1:
                        s += 1
                        continue
                    if x == 2:
                        s += 2
                        continue
                    s += x
                return s

            # Compile on a long run hitting all paths, then thrash on 2-item calls.
            long_items = [1, 2, 3] * 600
            assert multi_continue(long_items) == 3600
            before = t.trace_aborts().get("thrash", 0)
            for _ in range(1500):
                assert multi_continue([1, 2]) == 3
                assert multi_continue([2, 3]) == 5
                assert multi_continue([3, 1]) == 4
            after = t.trace_aborts().get("thrash", 0)
            entries = t.trace_entries(multi_continue.__code__)
            states = [e[1] for e in entries]
            print((len(entries), after - before, states))
        """, jit="always", trace="on")
        nentries, thrash, states = got
        BLACKLISTED = 3
        self.assertGreaterEqual(nentries, 2)
        self.assertEqual(thrash, 1)
        self.assertTrue(all(s == BLACKLISTED for s in states))

    def test_megamorphic_call_stays_residual_without_side_explosion(self):
        # Under default heat-gated mode, a loop with a saturated FB_MEGA call
        # site (5+ distinct callables) is rejected before recording (0 roots,
        # 0 thrash).  With explicit threshold override (heat gate off), the
        # megamorphic call site stays residual without side-trace explosion.
        got = run_eval("""
            import _testinternalcapi as t

            def f0(x): return x + 1
            def f1(x): return x + 2
            def f2(x): return x + 3
            def f3(x): return x + 4
            def f4(x): return x + 5
            def f5(x): return x + 6

            def run_mega(fns, n):
                s = 0
                for i in range(n):
                    s = fns[i % 6](s)
                return s

            def run_mega_configured(fns, n):
                s = 0
                for i in range(n):
                    s = fns[i % 6](s)
                return s

            fns = (f0, f1, f2, f3, f4, f5)
            # Warm the call site to FB_MEGA before the backedge compiles.
            assert run_mega(fns, 300) == 50 * 21
            assert run_mega(fns, 3000) == 500 * 21
            trees_def = [t.trace_side_info(run_mega.__code__, e[0])
                         for e in t.trace_entries(run_mega.__code__)]
            trees_def = [tr for tr in trees_def if tr]

            t.trace_configure(500, 10)
            assert run_mega_configured(fns, 300) == 50 * 21
            assert run_mega_configured(fns, 3000) == 500 * 21
            s = t.trace_summary()
            trees_cfg = [t.trace_side_info(run_mega_configured.__code__, e[0])
                         for e in t.trace_entries(run_mega_configured.__code__)]
            trees_cfg = [tr for tr in trees_cfg if tr]
            print((len(trees_def), len(trees_cfg),
                   len(trees_cfg[0]) if trees_cfg else 0,
                   s["aborts"].get("thrash", 0)))
        """, jit="always", trace="on")
        ntrees_def, ntrees_cfg, tree_len_cfg, thrash = got
        self.assertEqual(ntrees_def, 0)
        self.assertEqual(ntrees_cfg, 1)
        self.assertEqual(tree_len_cfg, 1)  # Root only, no side explosion
        self.assertEqual(thrash, 0)

    def test_inline_poly_attr_and_method_in_virtual_frame(self):
        # Polymorphic attribute (GetAttr.PolyShape) and method
        # (GetMethod.PolyMethod) lookups inside an inlined callee work across
        # differing shapes/offsets, inherited and overridden methods, and exit
        # cleanly on an unseen 5th subclass.
        got = run_eval("""
            import _testinternalcapi as t

            class Base:
                def common(self):
                    return self.x

            class A(Base):
                def __init__(self, x):
                    self.x = x
                def val(self):
                    return self.x + 1

            class B(Base):
                def __init__(self, x):
                    self.pad = 0
                    self.x = x
                def val(self):
                    return self.x + 2

            class C(Base):
                def __init__(self, x):
                    self.p1 = 0
                    self.p2 = 0
                    self.x = x
                def val(self):
                    return self.x + 3

            class D(Base):
                def __init__(self, x):
                    self.p1 = 0
                    self.p2 = 0
                    self.p3 = 0
                    self.x = x
                def val(self):
                    return self.x + 4

            class E(Base):
                def __init__(self, x):
                    self.x = x
                def val(self):
                    return self.x + 100

            def helper(obj):
                return obj.common() + obj.val()

            def run_poly(objs):
                s = 0
                for o in objs:
                    s += helper(o)
                return s

            objs4 = [A(1), B(2), C(3), D(4)] * 300
            expect4 = ((1 + 2) + (2 + 4) + (3 + 6) + (4 + 8)) * 300
            for _ in range(4):
                assert run_poly(objs4) == expect4
            # Unseen 5th subclass triggers guard exit and still computes exact result.
            objs5 = [A(1), B(2), C(3), D(4), E(5)] * 20
            expect5 = ((1 + 2) + (2 + 4) + (3 + 6) + (4 + 8) + (5 + 105)) * 20
            res5 = run_poly(objs5)
            print((res5 == expect5,))
        """, jit="always", trace="on")
        self.assertEqual(got, (True,))

    def test_residual_retry_on_nested_loop_callee_default_mode(self):
        # Under default heat-gated mode, an outer loop whose body retains a
        # residual Python call to a nested-loop callee is declined before
        # native emission (staying in Method JIT).  With explicit threshold
        # override (heat gate off), bounded residual retry compiles the outer
        # loop with that callee running residually without refusing.
        got = run_eval("""
            import _testinternalcapi as t

            def inner_loop(k):
                acc = 0
                for j in range(k):
                    acc += j
                return acc

            def outer_loop_default(n):
                total = 0
                for i in range(n):
                    total += inner_loop(3) + i
                return total

            def outer_loop_configured(n):
                total = 0
                for i in range(n):
                    total += inner_loop(3) + i
                return total

            expect = sum(3 + i for i in range(800))
            assert outer_loop_default(800) == expect
            assert outer_loop_default(800) == expect
            COMPILED = 2
            def_entries = t.trace_entries(outer_loop_default.__code__)
            def_compiled = any(e[1] == COMPILED and e[5] for e in def_entries)
            declined = t.trace_aborts().get("declined", 0)

            t.trace_configure(50, 0)
            assert outer_loop_configured(800) == expect
            assert outer_loop_configured(800) == expect
            cfg_entries = t.trace_entries(outer_loop_configured.__code__)
            cfg_compiled = any(e[1] == COMPILED and e[5] for e in cfg_entries)
            print((
                def_compiled,
                declined,
                cfg_compiled,
                t.trace_aborts().get("refused", 0),
            ))
        """, jit="always", trace="on")
        def_compiled, declined, cfg_compiled, refused = got
        self.assertFalse(def_compiled)
        self.assertGreaterEqual(declined, 1)
        self.assertTrue(cfg_compiled)
        self.assertEqual(refused, 0)

    def test_depth0_poly_call_stays_residual_and_reactive_demotion_retains_loop(self):
        # (1) Depth-0 Call.PolyExact with >= 2 observed targets stays residual
        #     without thrashing in default mode.
        # (2) A monomorphic Call.Exact that later turns polymorphic demotes its
        #     call site to residual on thrash and retains the compiled loop.
        got = run_eval("""
            import _testinternalcapi as t

            def f0(x): return x + 1
            def f1(x): return x + 2
            def f2(x): return x + 3

            def poly_loop(fns, n):
                s = 0
                for i in range(n):
                    s = fns[i & 1](s)
                return s

            # Warm Call.PolyExact to 2 targets before compiling.
            assert poly_loop((f0, f1), 300) == 150 * 3
            assert poly_loop((f0, f1), 2000) == 1000 * 3
            COMPILED = 2
            poly_entries = t.trace_entries(poly_loop.__code__)
            poly_compiled = any(e[1] == COMPILED and e[5] for e in poly_entries)
            poly_thrash = t.trace_aborts().get("thrash", 0)

            def shift_loop(fns, n):
                s = 0
                for i in range(n):
                    s = fns[i % len(fns)](s)
                return s

            # Compile monomorphically on f0, then switch to 3 alternating callees
            # (with side traces disabled so the call guard forces thrash retirement).
            t.trace_configure(50, 0)
            assert shift_loop((f0,), 200) == 200
            for _ in range(15):
                assert shift_loop((f0, f1, f2), 300) == 100 * 6
            shift_entries = t.trace_entries(shift_loop.__code__)
            shift_compiled = any(e[1] == COMPILED and e[5] for e in shift_entries)
            shift_thrash = t.trace_aborts().get("thrash", 0)
            print((poly_compiled, poly_thrash, shift_compiled, shift_thrash))
        """, jit="always", trace="on")
        poly_compiled, poly_thrash, shift_compiled, shift_thrash = got
        self.assertTrue(poly_compiled)
        self.assertEqual(poly_thrash, 0)
        self.assertFalse(shift_compiled)
        self.assertGreaterEqual(shift_thrash, 1)


@JIT
class TraceObservabilityTests(unittest.TestCase):

    def test_trace_summary_schema_and_unlink_accounting(self):
        got = run_eval("""
            import _testinternalcapi as t

            def work(n):
                a = b = 0
                for i in range(n):
                    if i & 1:
                        a += i
                    else:
                        b += 1
                return a, b

            for _ in range(4):
                work(1000)

            s1 = t.trace_summary()
            entries = t.trace_entries(work.__code__)
            for e in entries:
                t.trace_unlink(work.__code__, e[0], 3)
            s2 = t.trace_summary()
            print((s1, s2))
        """, jit="always", trace="always")
        s1, s2 = got
        required = {
            "roots_compiled", "sides_compiled", "active_trees", "active_traces",
            "trees_unlinked", "trees_evicted", "trace_code_bytes",
            "trace_code_bytes_peak", "code_budget", "compile_ms",
            "exits_to_copy", "exits_linked", "sides_installed", "side_inlined",
            "aborts", "top_trees",
        }
        self.assertTrue(required.issubset(s1.keys()))
        self.assertGreaterEqual(s1["roots_compiled"], 1)
        self.assertGreaterEqual(s1["sides_compiled"], 1)
        self.assertGreaterEqual(s1["active_trees"], 1)
        self.assertGreaterEqual(s1["active_traces"], 2)
        self.assertGreater(s1["trace_code_bytes"], 0)
        self.assertGreaterEqual(s1["trace_code_bytes_peak"], s1["trace_code_bytes"])
        self.assertGreaterEqual(s1["compile_ms"], 0.0)
        self.assertIsInstance(s1["aborts"], dict)
        self.assertTrue(len(s1["top_trees"]) >= 1)
        self.assertLessEqual(len(s1["top_trees"]), 15)

        # Verify top_trees ordering and item schema
        tree_keys = {
            "qualname", "filename", "anchor", "iterations", "code_bytes",
            "ntraces", "sides", "exits_total", "exits_unlinked",
        }
        scores = []
        for item in s1["top_trees"]:
            self.assertEqual(set(item.keys()), tree_keys)
            scores.append(item["iterations"] + item["exits_total"])
        self.assertEqual(scores, sorted(scores, reverse=True))

        # Unlinking decrements live trace_code_bytes, preserves peak, and increments trees_unlinked
        self.assertGreater(s2["trees_unlinked"], s1["trees_unlinked"])
        self.assertLess(s2["trace_code_bytes"], s1["trace_code_bytes"])
        self.assertEqual(s2["trace_code_bytes_peak"], s1["trace_code_bytes_peak"])

    def test_trace_dump_summary_stderr_without_ir_spam(self):
        script = textwrap.dedent("""
            def loop(n):
                s = 0
                for i in range(n):
                    s += i
                return s
            assert loop(2000) == 2000 * 1999 // 2
        """)
        for label, args, env in (
            ("xopt", ("-X", "trace_dump=summary"), {}),
            ("env", (), {"PYTHON_TRACE_DUMP": "summary"}),
        ):
            with self.subTest(mode=label):
                res = script_helper.assert_python_ok(
                    *args, "-c", script,
                    PYTHON_JIT="always", PYTHON_TRACE="on", __isolated=False, **env)
                err = res.err.decode()
                self.assertIn("=== Trace JIT Summary ===", err)
                self.assertIn("roots_compiled=", err)
                self.assertIn("trees_evicted=", err)
                self.assertIn("Top trees", err)
                self.assertIn("py::trace:root:loop:", err)
                # Must NOT dump per-trace IR/logs during execution
                self.assertNotIn("pytrace-log", err)
                self.assertNotIn("pytrace-trace", err)

    def test_invalid_trace_config_options_rejected(self):
        res = script_helper.assert_python_failure(
            "-X", "trace_dump=bogus", "-c", "pass", __isolated=False)
        self.assertIn(b"-X trace_dump", res.err)
        res = script_helper.assert_python_failure(
            "-c", "pass", PYTHON_TRACE_DUMP="bogus", __isolated=False)
        self.assertIn(b"PYTHON_TRACE_DUMP", res.err)
        res = script_helper.assert_python_failure(
            "-c", "pass", PYTHON_TRACE_CODE_BUDGET="bogus", __isolated=False)
        self.assertIn(b"PYTHON_TRACE_CODE_BUDGET", res.err)

    @unittest.skipUnless(sys.platform.startswith("linux"), "perf maps are Linux files")
    def test_jit_perf_map_without_perf_trampoline_blackout(self):
        code = textwrap.dedent("""
            import os, _testinternalcapi as t

            def work(n):
                a = b = 0
                for i in range(n):
                    if i & 1:
                        a += 1
                    else:
                        b += 2
                return a, b

            for _ in range(4):
                assert work(1000) == (500, 1000)

            s = t.trace_summary()
            path = f"/tmp/perf-{os.getpid()}.map"
            with open(path) as fp:
                names = [line.split(" ", 2)[2].strip() for line in fp if " " in line]
            os.unlink(path)
            has_jit = any(n.startswith("py::jit:work:") for n in names)
            has_root = any(n.startswith("py::trace:root:work:") for n in names)
            has_side = any(n.startswith("py::trace:side:work:") for n in names)
            print((has_jit, has_root, has_side, s["roots_compiled"] >= 1,
                   s["sides_compiled"] >= 1, s["exits_linked"] > 100))
        """)
        for label, args, env in (
            ("env", (), {"PYTHON_JIT_PERF_MAP": "1"}),
            ("xopt", ("-X", "jit_perf_map"), {}),
        ):
            with self.subTest(mode=label):
                got = run_eval(code, *args, jit="always", trace="always", extra_env=env)
                self.assertEqual(got, (True, True, True, True, True, True))

    def test_unlink_causes_tracked_separately(self):
        # Unlink accounting distinguishes root_observed from inlined_observed,
        # and reports per-cause counts in both trace_summary()["unlinks"] and
        # -X trace_dump=summary.
        got = run_eval("""
            import sys, _testinternalcapi as t

            def leaf(x):
                return x + 1

            def root_only(n):
                s = 0
                for i in range(n):
                    s += i
                return s

            def caller_inlines(n):
                s = 0
                for i in range(n):
                    s += leaf(i)
                return s

            assert root_only(100) == 4950
            assert caller_inlines(100) == 5050
            before = dict(t.trace_summary()["unlinks"])

            # Observing root_only directly records root_observed.
            sys.monitoring.use_tool_id(4, "unlink_cause_test")
            try:
                sys.monitoring.register_callback(
                    4, sys.monitoring.events.PY_START, lambda code, off: None)
                sys.monitoring.set_local_events(
                    4, root_only.__code__, sys.monitoring.events.PY_START)
                after_root = dict(t.trace_summary()["unlinks"])

                # Observing inlined leaf records inlined_observed for caller_inlines.
                sys.monitoring.set_local_events(
                    4, leaf.__code__, sys.monitoring.events.PY_START)
                after_inlined = dict(t.trace_summary()["unlinks"])
            finally:
                sys.monitoring.free_tool_id(4)

            print((before, after_root, after_inlined))
        """, jit="always", trace="always")
        before, after_root, after_inlined = got
        self.assertGreater(
            after_root.get("root_observed", 0),
            before.get("root_observed", 0))
        self.assertEqual(
            after_root.get("inlined_observed", 0),
            before.get("inlined_observed", 0))
        self.assertGreater(
            after_inlined.get("inlined_observed", 0),
            after_root.get("inlined_observed", 0))

    def test_side_exit_explicit_states(self):
        # trace_side_info exposes explicit _PyTraceSideState names covering
        # linked, blacklisted, and ineligible exits (never overloaded 0).
        got = run_eval("""
            import _testinternalcapi as t

            def branching(n, cut):
                low = high = 0
                for i in range(n):
                    if i < cut:
                        low += 1
                    else:
                        high += 2
                return low, high

            for _ in range(100):
                assert branching(50, 25) == (25, 50)

            trees = [t.trace_side_info(branching.__code__, e[0])
                     for e in t.trace_entries(branching.__code__)]
            trees = [tr for tr in trees if tr]
            tree = max(trees, key=len)
            root_states = {x["side_state"] for x in tree[0]["exits"]}
            all_states = {x["side_state"] for tr in tree for x in tr["exits"]}
            # Every linked exit has side_state == "linked", and every blacklisted
            # exit has aborts >= 4 and side_count == 0.
            linked_ok = all((x["side_state"] == "linked") == x["linked"]
                            for tr in tree for x in tr["exits"])
            bl_ok = all(x["side_count"] == 0 and x["aborts"] >= 4
                        for tr in tree for x in tr["exits"]
                        if x["side_state"] == "blacklisted")
            print((linked_ok, bl_ok, "linked" in root_states,
                   "blacklisted" in root_states, sorted(all_states)))
        """, jit="always", trace="always")
        linked_ok, bl_ok, has_linked, has_blacklisted, all_states = got
        self.assertTrue(linked_ok)
        self.assertTrue(bl_ok)
        self.assertTrue(has_linked)
        self.assertTrue(has_blacklisted)
        self.assertTrue(set(all_states).issubset(
            {"ineligible", "counting", "recording", "linked", "blacklisted", "unlinked"}))

    def test_medium_trip_loop_retained_under_default_mode(self):
        # A healthy 25-iteration loop (~24 steady-state iters/exit, above the
        # default Tier-2 profitability threshold of 20 iters/exit) is retained
        # under default mode instead of being killed by thrash retirement.
        got = run_eval("""
            import _testinternalcapi as t

            def medium_iter(xs):
                s = 0
                for x in xs:
                    s += x
                return s

            xs = list(range(25))
            for _ in range(1000):
                assert medium_iter(xs) == 300

            states = [e[1] for e in t.trace_entries(medium_iter.__code__)]
            aborts = t.trace_aborts()
            print((states, aborts.get("thrash", 0), aborts.get("return", 0)))
        """, jit="always", trace="on")
        states, thrash, ret_aborts = got
        COMPILED = 2
        self.assertIn(COMPILED, states)
        self.assertEqual(thrash, 0)
        self.assertEqual(ret_aborts, 0)

    def test_foriter_loop_end_exit_ineligible_in_default_mode(self):
        # Root ForIter loop-end exits are marked ineligible in default mode so
        # normal iterator exhaustion never triggers wasted side return aborts.
        got = run_eval("""
            import _testinternalcapi as t

            def sum_list(xs):
                s = 0
                for x in xs:
                    s += x
                return s

            xs = list(range(20))
            for _ in range(400):
                assert sum_list(xs) == 190

            trees = [t.trace_side_info(sum_list.__code__, e[0])
                     for e in t.trace_entries(sum_list.__code__)]
            trees = [tr for tr in trees if tr]
            root = trees[0][0]
            anchor = root["anchor"]
            anchor_states = {x["side_state"] for x in root["exits"]
                             if x["word"] == anchor}
            print((sorted(anchor_states), t.trace_aborts().get("return", 0)))
        """, jit="always", trace="on")
        anchor_states, ret_aborts = got
        self.assertEqual(anchor_states, ["ineligible"])
        self.assertEqual(ret_aborts, 0)

    def test_short_trip_prefilter_skips_two_trip_loops_and_defers_last_iter(self):
        # Short top-level list/range loops (<20 trips) are filtered before
        # entering observing recording (0 compiles, 0 return aborts), while a
        # 20-trip loop whose 500th backedge falls on its final iteration defers
        # 1 backedge and compiles cleanly with 0 return aborts.
        got = run_eval("""
            import _testinternalcapi as t

            def two_list(xs):
                s = 0
                for x in xs:
                    s += x
                return s

            def two_range():
                s = 0
                for i in range(2):
                    s += i
                return s

            def twenty_list(xs):
                s = 0
                for x in xs:
                    s += x
                return s

            pair = [3, 4]
            for _ in range(2500):
                assert two_list(pair) == 7
                assert two_range() == 1

            twenty = list(range(20))
            for _ in range(100):
                assert twenty_list(twenty) == 190

            s2_list = [e[1] for e in t.trace_entries(two_list.__code__)]
            s2_range = [e[1] for e in t.trace_entries(two_range.__code__)]
            s20_list = [e[1] for e in t.trace_entries(twenty_list.__code__)]
            aborts = t.trace_aborts()
            print((s2_list, s2_range, s20_list, aborts.get("return", 0)))
        """, jit="always", trace="on")
        s2_list, s2_range, s20_list, ret_aborts = got
        COMPILED = 2
        self.assertNotIn(COMPILED, s2_list)
        self.assertNotIn(COMPILED, s2_range)
        self.assertIn(COMPILED, s20_list)
        self.assertEqual(ret_aborts, 0)

    def test_short_trip_prefilter_dict_set_and_range_top_level(self):
        # Top-level short-trip dict/set/range (<20) loops are filtered before
        # compiling (0 compiles, 0 return aborts), while >=20-trip dict/set/range
        # loops still compile cleanly.
        got = run_eval("""
            import _testinternalcapi as t

            def short_dict_items(d):
                s = 0
                for k, v in d.items():
                    s += v
                return s

            def short_set(st):
                s = 0
                for x in st:
                    s += x
                return s

            def short_range19():
                s = 0
                for i in range(19):
                    s += i
                return s

            def long_dict_items(d):
                s = 0
                for k, v in d.items():
                    s += v
                return s

            def long_range25():
                s = 0
                for i in range(25):
                    s += i
                return s

            sd = {i: i for i in range(4)}
            ss = {1, 2, 3, 4}
            ld = {i: i for i in range(25)}
            for _ in range(1500):
                assert short_dict_items(sd) == 6
                assert short_set(ss) == 10
            for _ in range(200):
                assert short_range19() == 171
            for _ in range(60):
                assert long_dict_items(ld) == 300
                assert long_range25() == 300

            COMPILED = 2
            st_sd = [e[1] for e in t.trace_entries(short_dict_items.__code__)]
            st_ss = [e[1] for e in t.trace_entries(short_set.__code__)]
            st_r19 = [e[1] for e in t.trace_entries(short_range19.__code__)]
            st_ld = [e[1] for e in t.trace_entries(long_dict_items.__code__)]
            st_r25 = [e[1] for e in t.trace_entries(long_range25.__code__)]
            print((COMPILED in st_sd, COMPILED in st_ss, COMPILED in st_r19,
                   COMPILED in st_ld, COMPILED in st_r25,
                   t.trace_aborts().get("return", 0)))
        """, jit="always", trace="on")
        sd_c, ss_c, r19_c, ld_c, r25_c, ret_aborts = got
        self.assertFalse(sd_c)
        self.assertFalse(ss_c)
        self.assertFalse(r19_c)
        self.assertTrue(ld_c)
        self.assertTrue(r25_c)
        self.assertEqual(ret_aborts, 0)

    def test_fast_entry_recovery_preserves_correctness_on_short_loops(self):
        # Calling a fast_entry helper containing a short-trip loop across
        # prefilter backoff/blacklisting and code_budget=0 restores fast_entry
        # cleanly without corrupting results or ping-ponging.
        got = run_eval("""
            import _testinternalcapi as t

            def inner_short(xs):
                s = 0
                for x in xs:
                    s += x
                return s

            def outer(xs, n):
                acc = 0
                for _ in range(n):
                    acc += inner_short(xs)
                return acc

            pair = (1, 2, 3)
            res = outer(pair, 2000)
            states = [e[1] for e in t.trace_entries(inner_short.__code__)]
            print((res, 2 in states, t.trace_aborts().get("return", 0)))
        """, jit="always", trace="on")
        self.assertEqual(got, (12000, False, 0))

    def test_peeled_multi_branch_attaches_sides_without_thrash(self):
        # A 48-iter multi-branch loop (~47 steady-state iters/exit, clearing
        # the 28-iter multi-side probation threshold even across initial side
        # warmup exits) attaches peeled-prefix side traces before hitting the
        # 256-exit thrash window.
        got = run_eval("""
            import _testinternalcapi as t

            def multi_branch(xs):
                s = 0
                for x in xs:
                    if x == 0:
                        s += 1
                    elif x == 1:
                        s += 2
                    elif x == 2:
                        s += 3
                    else:
                        s += 4
                return s

            inputs = [
                [0, 1, 2, 3] * 12,
                [1, 2, 3, 0] * 12,
                [2, 3, 0, 1] * 12,
                [3, 0, 1, 2] * 12,
            ]
            for r in range(600):
                xs = inputs[r & 3]
                assert multi_branch(xs) == sum((x + 1 if x < 3 else 4) for x in xs)

            states = [e[1] for e in t.trace_entries(multi_branch.__code__)]
            trees = [t.trace_side_info(multi_branch.__code__, e[0])
                     for e in t.trace_entries(multi_branch.__code__)]
            trees = [tr for tr in trees if tr]
            print((states, len(trees[0]) if trees else 0,
                   t.trace_aborts().get("thrash", 0)))
        """, jit="always", trace="on")
        states, tree_len, thrash = got
        COMPILED = 2
        self.assertIn(COMPILED, states)
        self.assertGreaterEqual(tree_len, 2)
        self.assertEqual(thrash, 0)

    def test_nested_foriter_allows_bridging_side_trace(self):
        # An inner ForIter loop enclosed by an outer loop in the same function
        # leaves its loop-end exit eligible so a bridging side trace can close
        # through the outer loop back into the inner loop (unlike top-level
        # ForIter loops whose exit can never re-enter the header at depth 0).
        got = run_eval("""
            import _testinternalcapi as t

            def nested(n, inner):
                s = 0.0
                for _ in range(n):
                    for x in inner:
                        s += x * 1.5
                return s

            xs = [1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0]
            expect = 300 * sum(x * 1.5 for x in xs)
            assert nested(300, xs) == expect
            assert nested(300, xs) == expect

            trees = [t.trace_side_info(nested.__code__, e[0])
                     for e in t.trace_entries(nested.__code__)]
            trees = [tr for tr in trees if tr]
            root = trees[0][0]
            anchor = root["anchor"]
            anchor_linked = any(x["linked"] for x in root["exits"]
                                if x["word"] == anchor)
            s = t.trace_summary()
            print((len(trees[0]), anchor_linked,
                   s["exits_linked"] > 100,
                   s["aborts"].get("thrash", 0)))
        """, jit="always", trace="on")
        tree_len, anchor_linked, has_linked, thrash = got
        self.assertGreaterEqual(tree_len, 2)
        self.assertTrue(anchor_linked)
        self.assertTrue(has_linked)
        self.assertEqual(thrash, 0)

    def test_depth0_bimorphic_call_inlines_via_side_trace(self):
        # A depth-0 2-way polymorphic method dispatch loop (FB_POLY, occupied=2)
        # inlines each target across root + side trace rather than forcing a
        # nested residual call.Native on every side iteration.
        got = run_eval("""
            import _testinternalcapi as t

            class A:
                def __init__(self, v): self.v = v
                def step(self): return self.v + 1

            class B:
                def __init__(self, v): self.v = v
                def step(self): return self.v * 2

            def run_plan(items):
                acc = 0
                for obj in items:
                    acc += obj.step()
                return acc

            # Warm with A first so root specializes on A, then alternate A and B.
            a_only = [A(i) for i in range(600)]
            mixed = [A(i) if (i & 1) == 0 else B(i) for i in range(600)]
            assert run_plan(a_only) == sum(i + 1 for i in range(600))
            expect = sum((i + 1) if (i & 1) == 0 else (i * 2) for i in range(600))
            for _ in range(4):
                assert run_plan(mixed) == expect

            trees = [t.trace_side_info(run_plan.__code__, e[0])
                     for e in t.trace_entries(run_plan.__code__)]
            trees = [tr for tr in trees if tr]
            s = t.trace_summary()
            print((len(trees[0]) if trees else 0,
                   s["exits_linked"] > 100,
                   s["aborts"].get("thrash", 0)))
        """, jit="always", trace="on")
        tree_len, has_linked, thrash = got
        self.assertGreaterEqual(tree_len, 2)
        self.assertTrue(has_linked)
        self.assertEqual(thrash, 0)

    def test_materialized_frame_with_residual_call_refuses_sides_and_retires(self):
        # Under default mode with heat gating, a branchy root loop whose body
        # both materializes a real callee frame and executes an opaque residual
        # Python call (call.Native*) is declined before native emission instead
        # of compiling and thrashing a bloated multi-side tree.
        got = run_eval("""
            import _testinternalcapi as t

            class T0:
                def fn(self, x): return x + 1
            class T1:
                def fn(self, x): return x + 2
            class T2:
                def fn(self, x): return x + 3
            class T3:
                def fn(self, x): return x + 4
            class T4:
                def fn(self, x): return x + 5
            class T5:
                def fn(self, x): return x + 6

            def dispatch(obj, x, flag):
                if flag:
                    return obj.fn(x) + 1
                return obj.fn(x)

            def schedule_like(objs, n):
                s = 0
                k = len(objs)
                for i in range(n):
                    s = dispatch(objs[i % k], s, i & 1)
                return s

            objs = (T0(), T1(), T2(), T3(), T4(), T5())
            # Warm dispatch's obj.fn() site to FB_MEGA before schedule_like compiles.
            expect1 = sum((i % 6) + 1 + (i & 1) for i in range(300))
            expect2 = sum((i % 6) + 1 + (i & 1) for i in range(3000))
            assert schedule_like(objs, 300) == expect1
            assert schedule_like(objs, 3000) == expect2
            COMPILED = 2
            states = [e[1] for e in t.trace_entries(schedule_like.__code__)]
            s = t.trace_summary()
            print((COMPILED in states, s["roots_compiled"], s["sides_compiled"],
                   s["aborts"].get("declined", 0), s["aborts"].get("thrash", 0)))
        """, jit="always", trace="on")
        is_compiled, roots_compiled, sides_compiled, declined, thrash = got
        self.assertFalse(is_compiled)
        self.assertEqual(roots_compiled, 0)
        self.assertEqual(sides_compiled, 0)
        self.assertGreaterEqual(declined, 1)
        self.assertEqual(thrash, 0)

    def test_monomorphic_callee_internal_thrash_retires_instead_of_demoting(self):
        # Reactive polymorphic call demotion triggers only on depth-0 call-site
        # guard exits (genuine callee polymorphism), not on exits inside a
        # monomorphic inlined callee, so a tiny wrapper loop over a monomorphic
        # callee retires cleanly instead of wrapping it in residual call.Native.
        got = run_eval("""
            import _testinternalcapi as t

            def mono_callee(x):
                if x & 1:
                    return x + 1
                return x + 2

            def wrapper(xs):
                out = 0
                for x in xs:
                    out += mono_callee(x)
                return out

            # Disable side traces so alternating internal branches inside
            # mono_callee trigger thrash retirement on wrapper.
            t.trace_configure(50, 0)
            evens = [2] * 200
            mixed = [1, 2] * 100
            assert wrapper(evens) == 800
            for _ in range(10):
                assert wrapper(mixed) == 600
            COMPILED = 2
            states = [e[1] for e in t.trace_entries(wrapper.__code__)]
            thrash = t.trace_aborts().get("thrash", 0)
            print((COMPILED in states, thrash))
        """, jit="always", trace="on")
        is_compiled, thrash = got
        self.assertFalse(is_compiled)
        self.assertGreaterEqual(thrash, 1)

    def test_prefilter_rejects_generator_and_megamorphic_attr_loops(self):
        # Under default heat-gated mode, pre-record filters blacklist:
        #  1. Loops whose body directly executes YIELD_VALUE (0 generator aborts)
        #  2. Loops iterating directly over a Python generator (0 generator aborts)
        #  3. Loops with saturated FB_MEGA attribute dispatch (0 roots compiled)
        got = run_eval("""
            import _testinternalcapi as t

            def gen_body(n):
                for i in range(n):
                    yield i * 2

            def consume_gen(n):
                s = 0
                for x in gen_body(n):
                    s += x
                return s

            # Warm past Method JIT warmup + T_LOOP (500) under default heat gating
            assert consume_gen(25000) == sum(i * 2 for i in range(25000))
            s1 = t.trace_summary()

            # Megamorphic attribute loop (6 distinct shapes -> FB_MEGA GetAttr)
            classes = [type(f"MegaAttr{k}", (), {}) for k in range(6)]
            objs = []
            for k, cls in enumerate(classes):
                o = cls()
                for pad in range(k):
                    setattr(o, f"p{pad}", pad)
                o.v = k + 1
                objs.append(o)

            def sum_mega_attr(items, reps):
                total = 0
                k = len(items)
                for i in range(reps):
                    total += items[i % k].v
                return total

            # Saturate GetAttr to FB_MEGA before T_LOOP, then run hot
            assert sum_mega_attr(objs, 200) == sum((i % 6) + 1 for i in range(200))
            assert sum_mega_attr(objs, 25000) == sum((i % 6) + 1 for i in range(25000))
            s2 = t.trace_summary()
            BLACKLISTED = 3
            gen_states = [e[1] for e in t.trace_entries(gen_body.__code__)]
            cons_states = [e[1] for e in t.trace_entries(consume_gen.__code__)]
            mega_states = [e[1] for e in t.trace_entries(sum_mega_attr.__code__)]
            print((
                s1["roots_compiled"],
                s1["aborts"].get("generator", 0),
                s2["roots_compiled"],
                s2["aborts"].get("thrash", 0),
                gen_states,
                cons_states,
                mega_states,
            ))
        """, jit="on", trace="on")
        r1, gen_aborts, r2, thrash, gen_st, cons_st, mega_st = got
        BLACKLISTED = 3
        self.assertEqual(r1, 0)
        self.assertEqual(gen_aborts, 0)
        self.assertEqual(r2, 0)
        self.assertEqual(thrash, 0)
        self.assertTrue(gen_st and all(s == BLACKLISTED for s in gen_st))
        self.assertTrue(cons_st and all(s == BLACKLISTED for s in cons_st))
        self.assertTrue(mega_st and all(s == BLACKLISTED for s in mega_st))

    def test_pre_admission_mean_trip_rejects_short_while_loop(self):
        # Preheader loop-entry counting rejects short-trip `while` loops
        # (mean_trip < 18, which ForIter container peeking cannot inspect)
        # before recording, while admitting hot long-trip `while` loops.
        got = run_eval("""
            import _testinternalcapi as t

            def short_while(n, a, b, c, d):
                # 5 args keeps fast_entry while disqualifying frameless leaf_entry
                # so the Jump.Warm OSR counter actually runs and hits _PyTrace_Hot.
                s = a + b + c + d
                i = 0
                while i < n:
                    s += i
                    i += 1
                return s

            def long_while(n, a, b, c, d):
                s = a + b + c + d
                i = 0
                while i < n:
                    s += i
                    i += 1
                return s

            for _ in range(300):
                assert short_while(4, 0, 0, 0, 0) == 6
            s_after_short = t.trace_summary()
            for _ in range(30):
                assert long_while(40, 0, 0, 0, 0) == 780
            s_after_long = t.trace_summary()
            short_st = [e[1] for e in t.trace_entries(short_while.__code__)]
            long_st = [e[1] for e in t.trace_entries(long_while.__code__)]
            print((
                s_after_short["roots_compiled"],
                s_after_short["aborts"].get("thrash", 0),
                short_st,
                long_st,
                s_after_long["roots_compiled"],
            ))
        """, jit="always", trace="on")
        r_short, thrash_short, short_st, long_st, r_long = got
        COMPILED, BLACKLISTED = 2, 3
        self.assertEqual(r_short, 0)
        self.assertEqual(thrash_short, 0)
        self.assertTrue(short_st and all(s == BLACKLISTED for s in short_st))
        self.assertIn(COMPILED, long_st)
        self.assertGreaterEqual(r_long, 1)

    def test_pre_admission_poly_fanout_and_dispatch_loop_rejected(self):
        # Pre-admission complexity scoring rejects:
        #  1. Combinatorial FB_POLY fanout (3 * 3 = 9 > 6, mega_sites == 0)
        #  2. Multi-backedge branchy lexer/dispatcher loops (5 backedges, 6+ branches)
        # while still admitting clean tight loops.
        got = run_eval("""
            import _testinternalcapi as t

            class P0:
                def __init__(self, v): self.a = v; self.b = v + 1
            class P1:
                def __init__(self, v): self.p0 = 0; self.a = v; self.b = v + 2
            class P2:
                def __init__(self, v): self.p0 = 0; self.p1 = 0; self.a = v; self.b = v + 3

            class Q0:
                def __init__(self, v): self.c = v
            class Q1:
                def __init__(self, v): self.q0 = 0; self.c = v + 1
            class Q2:
                def __init__(self, v): self.q0 = 0; self.q1 = 0; self.c = v + 2

            def poly_fanout_loop(ps, qs, n):
                s = 0
                i = 0
                while i < n:
                    s += ps[i % 3].a + qs[i % 3].c
                    i += 1
                return s

            def lexer_dispatch_loop(seq):
                acc = 0
                i = 0
                n = len(seq)
                while i < n:
                    c = seq[i]
                    i += 1
                    if c == 0:
                        acc += 1
                        continue
                    elif c == 1:
                        acc += 2
                        continue
                    elif c == 2:
                        acc += 3
                        continue
                    elif c == 3:
                        acc += 4
                        continue
                    elif c == 4:
                        acc += 5
                        continue
                    else:
                        acc += 6
                return acc

            ps = (P0(1), P1(2), P2(3))
            qs = (Q0(10), Q1(20), Q2(30))
            assert poly_fanout_loop(ps, qs, 120) == 40 * (1 + 2 + 3 + 10 + 21 + 32)
            assert poly_fanout_loop(ps, qs, 25000) == sum(
                ps[i % 3].a + qs[i % 3].c for i in range(25000)
            )
            tokens = [i % 6 for i in range(6000)]
            for _ in range(8):
                assert lexer_dispatch_loop(tokens) == sum((c + 1) for c in tokens)

            s = t.trace_summary()
            poly_st = [e[1] for e in t.trace_entries(poly_fanout_loop.__code__)]
            lex_st = [e[1] for e in t.trace_entries(lexer_dispatch_loop.__code__)]
            print((s["roots_compiled"], s["aborts"].get("thrash", 0), poly_st, lex_st))
        """, jit="on", trace="on")
        roots, thrash, poly_st, lex_st = got
        BLACKLISTED = 3
        self.assertEqual(roots, 0)
        self.assertEqual(thrash, 0)
        self.assertTrue(poly_st and all(s == BLACKLISTED for s in poly_st))
        # Multi-backedge dispatch loops are uniformly elided at compile time
        # (empty lex_st) or runtime-blacklisted; no OSR site may compile.
        self.assertTrue(all(s == BLACKLISTED for s in lex_st))

    def test_fast_entry_not_demoted_or_interpreted_on_rejected_loop(self):
        # When a fast_entry callee hits slot->count == 0 on a rejected short-trip
        # loop, in-frame _PyTrace_Hot blacklists the slot and resumes straight in
        # JIT-M fast_entry without demoting fast_entry or bailing to interpret.
        got = run_eval("""
            import _testinternalcapi as t

            def short_callee(n, a, b, c, d):
                # 5 args + 2 loops keeps fast_entry while preventing both
                # frameless leaf_entry and Method-JIT inlining into caller, so
                # Jump.Warm genuinely executes inside a direct fast_entry call.
                s = a + b + c + d
                i = 0
                while i < n:
                    s += i
                    i += 1
                j = 0
                while j < 1:
                    j += 1
                return s + j - 1

            def caller(n):
                return short_callee(n, 0, 0, 0, 0) + 1

            def driver(n_outer):
                res = 0
                k = 0
                while k < n_outer:
                    res += caller(4) + caller(4) + caller(4) + caller(4)
                    k += 1
                return res

            # Warm & compile all functions first so caller uses fast_entry call.
            for _ in range(5):
                assert driver(2) == 56
            interp_before = t.jit_stats()["exits"].get("interpret", 0)
            # 150 outer iterations (< T_LOOP=500) x 4 calls = 600 calls into
            # short_callee via direct fast_entry call rel32, pushing both
            # short-trip loops in short_callee past T_LOOP=500.
            res = driver(150)
            interp_after = t.jit_stats()["exits"].get("interpret", 0)
            st = [e[1] for e in t.trace_entries(short_callee.__code__)]
            print((res, interp_after - interp_before, st, t.trace_summary()["roots_compiled"]))
        """, jit="always", trace="on")
        res, interp_delta, st, roots = got
        BLACKLISTED = 3
        self.assertEqual(res, 4200)
        self.assertEqual(interp_delta, 0)
        self.assertEqual(roots, 0)
        self.assertTrue(st and all(s == BLACKLISTED for s in st))

    def test_growing_listcomp_append_and_deque_zero_growth_exits_and_zero_thrash(self):
        # Rejoining cold growth (obj.ListEnsureRoom / core.ColdCallIfFalse)
        # handles list capacity doublings and deque 64-item block allocations
        # out-of-line without side-exits, side traces, or thrash unlinks.
        got = run_eval("""
            import collections, math, random, sys
            import _testinternalcapi as t

            pop = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
            rng = random.Random(42)
            expected_rng = random.Random(42)

            def choices_comp(k):
                floor = math.floor
                r = rng.random
                return [pop[floor(r() * 62)] for _ in range(k)]

            # Drive via C map() so choices_comp's listcomp is itself the root trace.
            comp_results = list(map(lambda _: choices_comp(200), range(1200)))
            for got_list in comp_results[:5]:
                exp = [pop[math.floor(expected_rng.random() * 62)] for _ in range(200)]
                assert got_list == exp
            assert all(len(x) == 200 for x in comp_results)

            sentinel = object()
            rc0 = sys.getrefcount(sentinel)

            def grow_method(n):
                out = []
                for i in range(n):
                    out.append(sentinel if i == 0 else i)
                return out

            def grow_bound(n):
                out = []
                ap = out.append
                for i in range(n):
                    ap(sentinel if i == 0 else i)
                return out

            def grow_deque(n):
                d = collections.deque()
                ap = d.append
                for i in range(n):
                    ap(sentinel if i == 0 else i)
                return d

            for _ in range(200):
                lm = grow_method(200)
                lb = grow_bound(200)
                dq = grow_deque(250)
                assert len(lm) == 200 and lm[0] is sentinel and lm[-1] == 199
                assert len(lb) == 200 and lb[0] is sentinel and lb[-1] == 199
                assert len(dq) == 250 and dq[0] is sentinel and dq[-1] == 249
            lm = lb = dq = None
            assert sys.getrefcount(sentinel) == rc0

            summary = t.trace_summary()
            trees = {tr["qualname"]: tr for tr in summary["top_trees"]}
            print((
                summary["sides_compiled"],
                summary["aborts"].get("thrash", 0),
                summary["trees_unlinked"],
                {k: (v["iterations"], v["exits_total"], v["sides"])
                 for k, v in trees.items()
                 if k in ("choices_comp", "grow_method", "grow_bound", "grow_deque")},
            ))
        """, jit="always", trace="on")
        sides, thrash, unlinked, trees = got
        self.assertEqual(sides, 0, f"unexpected side traces on growth: {trees}")
        self.assertEqual(thrash, 0, f"unexpected thrash aborts: {trees}")
        self.assertEqual(unlinked, 0, f"unexpected unlinks: {trees}")
        self.assertIn("choices_comp", trees)
        self.assertIn("grow_method", trees)
        self.assertIn("grow_bound", trees)
        self.assertIn("grow_deque", trees)
        # Each call of 200/250 iters exits ONLY once (ForIter exhaustion), never on growth!
        for name, k in (("choices_comp", 200), ("grow_method", 200),
                        ("grow_bound", 200), ("grow_deque", 250)):
            iters, exits, tsides = trees[name]
            self.assertEqual(tsides, 0, (name, trees[name]))
            self.assertGreater(iters, 0, (name, trees[name]))
            # Every compiled call executes (k - 1) backedge iters per 1 loop-end exit
            self.assertGreaterEqual(iters / max(exits, 1), k - 2, (name, trees[name]))

    def test_dict_comp_over_dict_iter_rejected_under_default_mode(self):
        # Dict-comprehension / dict-building loops over a dict iterator
        # (e.g. {v: [] for v in G}) stay in Method JIT under default heat-gated
        # TRACE=on so JIT-T does not downgrade JIT-M's inline dict-iter +
        # empty-list + dict-setitem fast paths, while pure arithmetic loops
        # over a dict still compile cleanly.
        got = run_eval("""
            import _testinternalcapi as t

            def build_empty_lists(G):
                return {v: [] for v in G}

            def setitem_empty_lists(G):
                d = {}
                for v in G:
                    d[v] = []
                return d

            def sum_dict_items(G):
                s = 0
                for k, v in G.items():
                    s += v
                return s

            G = {i: i for i in range(120)}
            for _ in range(40):
                d1 = build_empty_lists(G)
                d2 = setitem_empty_lists(G)
                s = sum_dict_items(G)
                assert len(d1) == 120 and d1[0] == []
                assert len(d2) == 120 and d2[0] == []
                assert s == 120 * 119 // 2

            COMPILED, BLACKLISTED = 2, 3
            st_comp = [e[1] for e in t.trace_entries(build_empty_lists.__code__)]
            st_set = [e[1] for e in t.trace_entries(setitem_empty_lists.__code__)]
            st_sum = [e[1] for e in t.trace_entries(sum_dict_items.__code__)]
            print((COMPILED in st_comp, BLACKLISTED in st_comp,
                   COMPILED in st_set, BLACKLISTED in st_set,
                   COMPILED in st_sum))
        """, jit="always", trace="on")
        comp_c, comp_bl, set_c, set_bl, sum_c = got
        self.assertFalse(comp_c)
        self.assertTrue(comp_bl)
        self.assertFalse(set_c)
        self.assertTrue(set_bl)
        self.assertTrue(sum_c)


if __name__ == "__main__":
    unittest.main()
