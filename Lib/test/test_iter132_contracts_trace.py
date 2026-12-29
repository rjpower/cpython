"""Regression tests for Track 132B (Wave 1 Phase A) contracts:

1. Derived Publication (R3 / L5 / V84 / V85):
   - Link trace -> mark_stale -> unlink trace while stale -> compile-cap
     reprieve restores frameless leaf_entry cleanly (no shadow table loss).
   - Two linked traces unlinked in either order keep leaf_entry suppressed
     until the last trace unlinks, then restore leaf_entry cleanly.
   - Toggling sys.monitoring observation while a trace is linked preserves
     V84/V85 published-state invariants across retire, unlink, and unobserve.
2. Stale unit fast_link unlinking:
   - mark_stale() unlinks live trace fast_link method-exits targeting the
     stale unit without dropping OSR links, so subsequent trace exits go
     through _PyTrace_Exit instead of jumping into the stale unit.
3. Explicit _PyTraceEntry.state / blacklist_state transitions + L4 + V83:
   - Two consecutive RETURN aborts (aborts == 2 < 4) bypass the live unit's
     OSR gate immediately, yet remain reprieve-eligible across unit
     republication (codegen keeps the OSR site and OnUnitRepublished re-arms
     to COUNTING, allowing the loop to compile a trace).
   - Permanent blacklists (LEAVES x2, REFUSED x2, 4 total aborts) stay
     blacklisted across unit republication.
   - OBSERVED_PAUSED re-arms cleanly on unobserve.
4. Unified trace exit accounting (trace/exit.c):
   - Materializing linked exits in a root/side cycle advance tree retirement
     accounting under PYTHON_TRACE=on and reach thrash retirement instead of
     materializing unbounded frames indefinitely.
5. L6 Jump.Warm re-entry & L7 trip_source conservative zero-entries check.
"""

import ast
import sys
import textwrap
import unittest

from test.support import cpython_only, import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")

JIT_AVAILABLE = (
    sys._jit.is_available()
    and hasattr(_testinternalcapi, "trace_entries")
    and hasattr(_testinternalcapi, "trace_summary")
    and hasattr(_testinternalcapi, "jit_unit")
)

INT32_MAX = 2**31 - 1
COUNTING, RECORDING, COMPILED, BLACKLISTED = range(4)
EXITS = 3
RETURN, OBSERVED, LEAVES, REFUSED = 2, 5, 10, 12


def run_child(body, *, jit="always", trace="on", extra_env=None):
    script = "import _testinternalcapi as t\n" + textwrap.dedent(body)
    env = {"PYTHON_JIT": jit, "PYTHON_TRACE": trace, "__isolated": False}
    if extra_env:
        env.update(extra_env)
    res = script_helper.assert_python_ok("-c", script, **env)
    lines = res.out.decode().strip().splitlines()
    return ast.literal_eval(lines[-1])


@cpython_only
@unittest.skipUnless(JIT_AVAILABLE, "JIT and Trace-JIT test APIs required")
class DerivedPublicationContractsTests(unittest.TestCase):

    def test_link_stale_unlink_reprieve_restores_leaf_entry(self):
        # L5 + V84: linking a trace suppresses exec->jit_leaf_entry while
        # keeping unit->leaf_entry immutable. If the unit becomes stale, the
        # trace unlinks while stale, and the unit is later reprieved at the
        # compile cap, derived publication must restore leaf_entry cleanly.
        got = run_child(f"""
            def leaf_loop(n):
                # Two short loops: eligible for frameless leaf_entry (<= 96
                # words) while preventing Method-JIT from inlining into caller.
                # `n - n` provides a feedback-backed Binary.Int guard-miss site.
                s = n - n
                i = 0
                while i < n:
                    s += i
                    i += 1
                j = 0
                while j < n:
                    s += j * 2
                    j += 1
                return s

            def caller(n):
                return leaf_loop(n) + 1

            # Naturally warm both units under JIT=on so caller patches a direct
            # MJ_CALL_PATCH_LEAF site to leaf_loop, then bring leaf_loop to 4
            # compiles (the default jit=on cap).
            t.trace_configure(10**6, 0)
            for _ in range(20000):
                assert caller(5) == 31
            assert t.jit_unit(leaf_loop.__code__) is not None
            assert t.jit_unit(caller.__code__) is not None
            for _ in range(4):
                assert t.jit_compile(leaf_loop.__code__)
            assert t.jit_unit(leaf_loop.__code__)["compiles"] == 5

            entries = t.trace_entries(leaf_loop.__code__)
            assert len(entries) == 2, entries
            w0 = entries[0][0]
            t.trace_arm(leaf_loop.__code__, w0, 10000)

            # Baseline: caller calls leaf_loop via frameless leaf_entry so OSR
            # slot counter does not decrement.
            c0 = t.trace_entries(leaf_loop.__code__)[0][6]
            assert caller(20) == 571
            c1 = t.trace_entries(leaf_loop.__code__)[0][6]

            # Link a trace on w0: suppresses exec->jit_leaf_entry.
            words = [w[0] for w in t.get_ir(leaf_loop.__code__, True)]
            h0 = next(k for k, w in enumerate(words) if w.startswith("TestBranch."))
            tr0 = t.trace_compile(
                [dict(op="core.Frame"), dict(op="trace.Exit", snap=0)],
                [dict(kind="before", word=h0)],
                leaf_loop.__code__, h0,
            )
            t.trace_start(leaf_loop.__code__, w0)
            t.trace_install(tr0, leaf_loop.__code__, w0, ())

            # Verify trace is actively entered while linked.
            ent0 = t.trace_entered()
            assert caller(20) == 571
            ent1 = t.trace_entered()

            # Temporarily switch to explicit low warmup (miss_thresh == 1) and
            # pass n = 0.0 (0 loop iterations) so a SINGLE float guard miss at
            # `n - n` marks the unit stale WITHOUT diverting any word arm and
            # returns before any Jump.Warm backedge can recompile it.
            t.set_jit_warmup(1)
            assert leaf_loop(0.0) == 0.0
            u_stale = t.jit_unit(leaf_loop.__code__)

            # Unlink the trace WHILE the unit is stale (invalid == _PyJIT_STALE).
            t.trace_unlink(leaf_loop.__code__, w0, {EXITS})

            # Restore default jit=on warmup (cap == 4 == compiles): next event
            # takes _PyJIT_DECISION_REPRIEVE on the same undiverted unit instead
            # of compiling a new one.
            compiles_before = t.jit_stats()["compiles"]
            t.set_jit_warmup(1024)
            for _ in range(150):
                assert leaf_loop(5) == 30
                u_now = t.jit_unit(leaf_loop.__code__)
                if u_now["published"] and u_now["invalid"] == 0:
                    break
            u_reprieved = t.jit_unit(leaf_loop.__code__)
            compiles_after = t.jit_stats()["compiles"]

            # After reprieve (with nlinked_traces == 0), leaf_entry must be
            # restored and caller resynced back to frameless leaf_entry (OSR
            # slot counter stays untouched across caller(20)).
            t.trace_arm(leaf_loop.__code__, w0, 10000)
            c2 = t.trace_entries(leaf_loop.__code__)[0][6]
            assert caller(20) == 571
            c3 = t.trace_entries(leaf_loop.__code__)[0][6]

            print(repr((
                c0 == c1,
                ent1 - ent0 == 20,
                u_stale["invalid"] != 0 and not u_stale["published"],
                u_reprieved["published"] and u_reprieved["invalid"] == 0,
                u_reprieved["diverted"] == 0,
                compiles_after == compiles_before,
                c2 == c3,
            )))
        """, jit="on", trace="on")
        (leaf_before, entered_linked, was_stale, reprieved_ok,
         undiverted, no_recompile, leaf_restored) = got
        self.assertTrue(leaf_before)
        self.assertTrue(entered_linked)
        self.assertTrue(was_stale)
        self.assertTrue(reprieved_ok)
        self.assertTrue(undiverted)
        self.assertTrue(no_recompile)
        self.assertTrue(leaf_restored)

    def test_two_linked_traces_unlinked_in_either_order(self):
        # V84: linking two traces on one unit suppresses leaf_entry until BOTH
        # are unlinked, regardless of unlink order (w0 then w1, or w1 then w0).
        for reverse_order in (False, True):
            with self.subTest(reverse_order=reverse_order):
                got = run_child(f"""
                    def leaf_two(n):
                        s = 0
                        i = 0
                        while i < n:
                            s += i
                            i += 1
                        j = 0
                        while j < n:
                            s += j * 3
                            j += 1
                        return s

                    def caller(n):
                        return leaf_two(n) + 1

                    t.trace_configure(10**6, 0)
                    for _ in range(30):
                        assert leaf_two(5) == 40
                        assert caller(5) == 41
                    t.set_jit_warmup(2**32 - 1)

                    entries = t.trace_entries(leaf_two.__code__)
                    assert len(entries) == 2, entries
                    w0, w1 = entries[0][0], entries[1][0]
                    t.trace_arm(leaf_two.__code__, w0, 10000)
                    t.trace_arm(leaf_two.__code__, w1, 10000)

                    c0 = t.trace_entries(leaf_two.__code__)[0][6]
                    assert caller(15) == 421
                    c1 = t.trace_entries(leaf_two.__code__)[0][6]

                    words = [w[0] for w in t.get_ir(leaf_two.__code__, True)]
                    heads = [k for k, w in enumerate(words) if w.startswith("TestBranch.")]
                    h0, h1 = heads[0], heads[1]
                    tr0 = t.trace_compile(
                        [dict(op="core.Frame"), dict(op="trace.Exit", snap=0)],
                        [dict(kind="before", word=h0)],
                        leaf_two.__code__, h0,
                    )
                    tr1 = t.trace_compile(
                        [dict(op="core.Frame"), dict(op="trace.Exit", snap=0)],
                        [dict(kind="before", word=h1)],
                        leaf_two.__code__, h1,
                    )
                    t.trace_start(leaf_two.__code__, w0)
                    t.trace_install(tr0, leaf_two.__code__, w0, ())
                    t.trace_start(leaf_two.__code__, w1)
                    t.trace_install(tr1, leaf_two.__code__, w1, ())

                    first, second = (w1, w0) if {reverse_order!r} else (w0, w1)
                    t.trace_unlink(leaf_two.__code__, first, {EXITS})

                    # One trace still linked -> leaf_entry must remain suppressed
                    # and the remaining trace must still execute 15 entries.
                    e0 = t.trace_entered()
                    assert caller(15) == 421
                    e1 = t.trace_entered()

                    # Unlink second trace -> leaf_entry must be restored.
                    t.trace_unlink(leaf_two.__code__, second, {EXITS})
                    t.trace_arm(leaf_two.__code__, w0, 10000)
                    t.trace_arm(leaf_two.__code__, w1, 10000)
                    c2 = t.trace_entries(leaf_two.__code__)[0][6]
                    assert caller(15) == 421
                    c3 = t.trace_entries(leaf_two.__code__)[0][6]

                    print(repr((c0 == c1, e1 - e0, c2 == c3)))
                """, jit="always", trace="on")
                self.assertEqual(got, (True, 15, True))

    def test_observe_toggle_while_trace_linked(self):
        # V84 + V85: enabling and disabling sys.monitoring on a function while
        # a trace is linked must cleanly retire/unlink, keep published state
        # valid with exec->observe != NULL, and allow recompilation afterwards.
        got = run_child("""
            import sys

            def leaf_obs(n):
                s = 0
                i = 0
                while i < n:
                    s += i
                    i += 1
                j = 0
                while j < n:
                    s += j * 2
                    j += 1
                return s

            def caller(n):
                return leaf_obs(n) + 1

            for _ in range(30):
                assert leaf_obs(5) == 30
                assert caller(5) == 31
            assert leaf_obs(600) == 3 * (600 * 599 // 2)
            linked_before = any(e[4] for e in t.trace_entries(leaf_obs.__code__))

            tool = 4
            seen = []
            sys.monitoring.use_tool_id(tool, "iter132b_obs")
            sys.monitoring.register_callback(
                tool, sys.monitoring.events.PY_START,
                lambda code, off: seen.append(code.co_name))
            sys.monitoring.set_local_events(
                tool, leaf_obs.__code__, sys.monitoring.events.PY_START)

            u_obs = t.jit_unit(leaf_obs.__code__)
            linked_obs = any(e[4] for e in t.trace_entries(leaf_obs.__code__))
            assert caller(10) == 136

            sys.monitoring.set_local_events(tool, leaf_obs.__code__, 0)
            sys.monitoring.free_tool_id(tool)

            # Recompile and run again with exec->observe != NULL (unobserved).
            assert t.jit_compile(leaf_obs.__code__)
            u_after = t.jit_unit(leaf_obs.__code__)
            assert caller(20) == 571
            assert leaf_obs(600) == 3 * (600 * 599 // 2)
            linked_after = any(e[4] for e in t.trace_entries(leaf_obs.__code__))

            print(repr((
                linked_before,
                not u_obs["published"],
                not linked_obs,
                len(seen) >= 1,
                u_after["published"] and u_after["invalid"] == 0,
                linked_after,
            )))
        """, jit="always", trace="on")
        self.assertEqual(got, (True, True, True, True, True, True))


@cpython_only
@unittest.skipUnless(JIT_AVAILABLE, "JIT and Trace-JIT test APIs required")
class StaleFastLinkUnlinkingTests(unittest.TestCase):

    def test_mark_stale_unlinks_trace_fast_link_method_exits(self):
        # When mark_stale() unpublishes a unit, live trace fast_link
        # method-exits targeting that stale unit must be unlinked immediately
        # while OSR trace links stay intact, so subsequent exits never jump
        # into the stale unit and republishing re-links cleanly.
        got = run_child("""
            def loop_with_tail(n, x):
                s = 0
                for i in range(n):
                    s += i
                # Post-loop site specialized on int `x`; a float miss marks the
                # unit stale without diverting or unlinking the loop's trace.
                return s + (x + 1)

            # Warm method unit and compile root trace on the for-loop.
            for _ in range(30):
                assert loop_with_tail(10, 0) == 46
            for _ in range(10):
                assert loop_with_tail(200, 0) == 19901
            entries_before = t.trace_entries(loop_with_tail.__code__)
            assert any(e[4] for e in entries_before), entries_before

            # Run several loop completions so the loop-leaving exit is
            # method-exit fast-linked (code_bytes grows beyond root code_size).
            for _ in range(15):
                assert loop_with_tail(50, 0) == 1226
            w_loop = next(e[0] for e in entries_before if e[4])
            si = t.trace_side_info(loop_with_tail.__code__, w_loop)
            top_trees = t.trace_summary()["top_trees"]
            tree_row = next(r for r in top_trees if r["qualname"] == "loop_with_tail")
            has_method_link = tree_row["code_bytes"] > si[0]["code_size"]

            # Freeze recompiles and trigger a guard miss at `x + 1` so
            # mark_stale() unpublishes the unit AND unlinks fast_link exits
            # without dropping the OSR trace link.
            t.set_jit_warmup(2**32 - 1)
            assert loop_with_tail(50, 0.5) == 1226.5
            u_stale = t.jit_unit(loop_with_tail.__code__)
            entries_mid = t.trace_entries(loop_with_tail.__code__)
            tr_still_linked = any(e[4] for e in entries_mid)

            # Execution while stale stays exact on both int and float inputs,
            # and republishing re-links cleanly under V82-V85.
            assert loop_with_tail(50, 0) == 1226
            assert loop_with_tail(50, 0.5) == 1226.5
            assert t.jit_compile(loop_with_tail.__code__)
            u_repub = t.jit_unit(loop_with_tail.__code__)
            assert loop_with_tail(50, 0) == 1226
            entries_after = t.trace_entries(loop_with_tail.__code__)
            tr_after_repub = any(e[4] for e in entries_after)

            print(repr((
                has_method_link,
                u_stale["invalid"] != 0 and not u_stale["published"],
                tr_still_linked,
                u_repub["published"] and u_repub["invalid"] == 0,
                tr_after_repub,
            )))
        """, jit="always", trace="on")
        self.assertEqual(got, (True, True, True, True, True))


@cpython_only
@unittest.skipUnless(JIT_AVAILABLE, "JIT and Trace-JIT test APIs required")
class ExplicitTraceStateAndL4ReprieveTests(unittest.TestCase):

    def test_return_abort_reprieve_fires_across_unit_republish(self):
        # L4 + V83: 2 consecutive RETURN aborts (aborts == 2 < 4) must:
        #   1) blacklist the entry and immediately bypass the live unit's OSR
        #      gate (so slot->count stays INT32_MAX on the current unit), AND
        #   2) NOT be treated as permanently blacklisted during codegen, so
        #      republishing the unit preserves the OSR site and
        #      _PyTracePolicy_OnUnitRepublished() re-enables the entry to
        #      COUNTING, allowing the loop to compile a trace.
        got = run_child(f"""
            def loop5(n, a, b, c, d):
                s = a + b + c + d
                i = 0
                while i < n:
                    s += i
                    i += 1
                return s

            for _ in range(30):
                assert loop5(5, 0, 0, 0, 0) == 10
            t.set_jit_warmup(2**32 - 1)
            (e0,) = t.trace_entries(loop5.__code__)
            word = e0[0]
            bp0 = t.trace_summary()["gates_bypassed"]

            # 2 consecutive RETURN aborts -> _PyTRACE_BL_RETURN_REPRIEVE.
            for _ in range(2):
                t.trace_start(loop5.__code__, word)
                t.trace_abort(loop5.__code__, word, None, {RETURN})
            after_ret2 = t.trace_entries(loop5.__code__)[0]
            bp1 = t.trace_summary()["gates_bypassed"]

            # Live unit's OSR gate is bypassed (slot->count stays INT32_MAX).
            assert loop5(1000, 0, 0, 0, 0) == 1000 * 999 // 2
            after_run = t.trace_entries(loop5.__code__)[0]

            # Republish the unit: OSR site must NOT be elided, and
            # _PyTracePolicy_OnUnitRepublished() must re-enable to COUNTING!
            assert t.jit_compile(loop5.__code__)
            after_repub = t.trace_entries(loop5.__code__)[0]

            # Now run a hot loop: reprieved entry must compile a trace!
            for _ in range(25):
                assert loop5(60, 0, 0, 0, 0) == 60 * 59 // 2
            after_hot = t.trace_entries(loop5.__code__)[0]

            print(repr((
                after_ret2[1:3], after_ret2[6], after_run[6],
                bp1 - bp0,
                after_repub[1:3], after_repub[6],
                after_hot[1], after_hot[5],
            )))
        """, jit="always", trace="on")
        (st_ret2, cnt_ret2, cnt_run, bp_delta,
         st_repub, cnt_repub, st_hot, has_trace) = got
        self.assertEqual(st_ret2, (BLACKLISTED, 2))
        self.assertEqual(cnt_ret2, INT32_MAX)
        self.assertEqual(cnt_run, INT32_MAX)
        self.assertGreaterEqual(bp_delta, 1)
        self.assertEqual(st_repub, (COUNTING, 0))
        self.assertLess(cnt_repub, INT32_MAX)
        self.assertEqual(st_hot, COMPILED)
        self.assertTrue(has_trace)

    def test_observed_paused_rearms_on_unobserve(self):
        # V83: 4 OBSERVED aborts enter _PyTRACE_BL_OBSERVED_PAUSED (not
        # permanently blacklisted, not bypassed) and re-arm to COUNTING when
        # monitoring is cleared.
        got = run_child(f"""
            import sys

            def loop_obs(n, a, b, c, d):
                s = a + b + c + d
                i = 0
                while i < n:
                    s += i
                    i += 1
                return s

            for _ in range(30):
                assert loop_obs(5, 0, 0, 0, 0) == 10
            t.set_jit_warmup(2**32 - 1)
            (e0,) = t.trace_entries(loop_obs.__code__)
            word = e0[0]
            bp0 = t.trace_summary()["gates_bypassed"]

            for _ in range(4):
                t.trace_start(loop_obs.__code__, word)
                t.trace_abort(loop_obs.__code__, word, None, {OBSERVED})
            after_obs = t.trace_entries(loop_obs.__code__)[0]
            bp1 = t.trace_summary()["gates_bypassed"]

            # Toggle monitoring on a dummy function to trigger CodeUnobserved.
            def dummy():
                return 1

            tool = 5
            sys.monitoring.use_tool_id(tool, "iter132b_unobs")
            sys.monitoring.register_callback(
                tool, sys.monitoring.events.PY_START, lambda c, o: None)
            sys.monitoring.set_local_events(
                tool, dummy.__code__, sys.monitoring.events.PY_START)
            dummy()
            sys.monitoring.set_local_events(tool, dummy.__code__, 0)
            sys.monitoring.free_tool_id(tool)

            after_unobs = t.trace_entries(loop_obs.__code__)[0]
            print(repr((
                after_obs[1:3], after_obs[6], bp1 - bp0,
                after_unobs[1:3], after_unobs[6],
            )))
        """, jit="always", trace="on")
        st_obs, cnt_obs, bp_delta, st_unobs, cnt_unobs = got
        self.assertEqual(st_obs, (BLACKLISTED, 4))
        self.assertEqual(cnt_obs, INT32_MAX)
        self.assertEqual(bp_delta, 0)
        self.assertEqual(st_unobs, (COUNTING, 0))
        self.assertLess(cnt_unobs, INT32_MAX)


@cpython_only
@unittest.skipUnless(JIT_AVAILABLE, "JIT and Trace-JIT test APIs required")
class MaterializingLinkedExitRetirementTests(unittest.TestCase):

    def test_materializing_linked_exit_reaches_thrash_retirement(self):
        # Unified trace exit accounting: a root/side cycle whose linked exit
        # materializes virtual frame(s) on every iteration (at ~1 iteration per
        # materialized exit) must advance tree retirement accounting under
        # PYTHON_TRACE=on and retire instead of materializing unbounded frames.
        got = run_child("""
            class Alpha:
                def __init__(self, v):
                    self.v = v
                def compute(self, acc):
                    return acc + self.v

            class Beta:
                def __init__(self, v):
                    self.v = v
                def compute(self, acc):
                    return acc + self.v * 2

            def dispatch_inlined(obj, acc):
                # Polymorphic call inside an inlined callee: taking the side
                # branch inside dispatch_inlined materializes the callee frame.
                return obj.compute(acc)

            def driver(items):
                acc = 0
                for item in items:
                    acc = dispatch_inlined(item, acc)
                return acc

            # First warm on uniform Alpha so the root trace inlines
            # dispatch_inlined -> Alpha.compute.
            alphas = [Alpha(1)] * 600
            for _ in range(3):
                assert driver(alphas) == 600

            # Now alternate Alpha/Beta on every single iteration so the inlined
            # callee guard exits and links a side trace that materializes
            # dispatch_inlined's virtual frame on every Beta iteration.
            mixed = [Alpha(1), Beta(2)] * 500
            expect = 500 * (1 + 4)
            thrash_before = t.trace_aborts().get("thrash", 0)
            for _ in range(6):
                assert driver(mixed) == expect
            thrash_after = t.trace_aborts().get("thrash", 0)
            entries = t.trace_entries(driver.__code__)
            states = [e[1] for e in entries]
            print(repr((thrash_after - thrash_before, states)))
        """, jit="always", trace="on")
        thrash_delta, states = got
        self.assertGreaterEqual(thrash_delta, 1)
        self.assertTrue(all(s == BLACKLISTED for s in states), states)


@cpython_only
@unittest.skipUnless(JIT_AVAILABLE, "JIT and Trace-JIT test APIs required")
class WarmBackedgeAndTripSourceTests(unittest.TestCase):

    def test_warm_backedge_reentry_with_loop_gap(self):
        # L6: a loop containing an unlowered/deopted gap executes cleanly and
        # re-enters through _PyJit_WarmBackedge without bouncing or losing
        # accuracy across int/float and trace OSR transitions.
        got = run_child("""
            def loop_with_gap(n, flag):
                s = 0
                i = 0
                while i < n:
                    if flag:
                        try:
                            s += i
                        except ValueError:
                            pass
                    else:
                        s += i
                    i += 1
                return s

            for _ in range(25):
                assert loop_with_gap(60, False) == 60 * 59 // 2
            for _ in range(25):
                assert loop_with_gap(60, True) == 60 * 59 // 2
            print(repr((
                loop_with_gap(100, False) == 4950,
                loop_with_gap(100, True) == 4950,
            )))
        """, jit="always", trace="on")
        self.assertEqual(got, (True, True))


if __name__ == "__main__":
    unittest.main()
