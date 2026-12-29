"""Regression tests for Track 131B:
1. Return-streak blacklists bypass the live Method-JIT OSR gate immediately
   via entry_is_permanently_blacklisted() -> _PyTrace_SyncOsrGate().
2. unlink_jump() cleanly restores suppressed frameless leaf_entry (and resyncs
   call sites) when the last trace on a valid, undiverted unit unlinks, while
   never resurrecting leaf_entry if the unit had a word diverted while linked.
3. Fast-streak blacklisting in abort_rules for `leaves` and `refused` under
   default heat-gated PYTHON_TRACE=on (blacklisting at 2 aborts and bypassing
   OSR gates without triggering return-abort unit-republish re-enablement),
   tightened SHORT_TRIP_RESAMPLE_DELAYS (1 resample of 16,384 backedges before
   OSR bypass), and conservative check_loop_mean_trip() handling when
   total_entries == 0 on non-numeric non-peekable loops.
4. Thread-safe atomic caching of build-constant _PyFrozenIR_SchemaHash() for
   .pyc IR trailer read/write consistency and corrupt-hash fallback.
"""

import ast
import importlib.util
import os
import py_compile
import struct
import sys
import tempfile
import textwrap
import threading
import unittest

from test.support import cpython_only, import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")

JIT_AVAILABLE = (
    sys._jit.is_available()
    and hasattr(_testinternalcapi, "trace_entries")
    and hasattr(_testinternalcapi, "trace_summary")
)

INT32_MAX = 2**31 - 1
COUNTING, RECORDING, COMPILED, BLACKLISTED = range(4)
EXITS = 3
RETURN, LEAVES, DECLINED, REFUSED = 2, 10, 11, 12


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
class ReturnStreakOsrGateBypassTests(unittest.TestCase):

    def test_return_streak_blacklists_and_bypasses_live_osr_gate(self):
        # Two consecutive RETURN aborts on a live unit (aborts == 2 < 4) must
        # blacklist the entry AND immediately bypass the live unit's OSR gate
        # so subsequent loop iterations no longer decrement slot->count.
        got = run_child(f"""
            def loop5(n, a, b, c, d):
                # 5 args keeps fast_entry while disqualifying leaf_entry so
                # the Jump.Warm OSR gate executes directly.
                s = a + b + c + d
                i = 0
                while i < n:
                    s += i
                    i += 1
                return s

            # Warm and settle Method-JIT unit, then freeze recompiles so we
            # test live OSR gate patching on the active unit directly.
            for _ in range(30):
                assert loop5(5, 0, 0, 0, 0) == 10
            t.set_jit_warmup(2**32 - 1)
            (e0,) = t.trace_entries(loop5.__code__)
            word = e0[0]
            bypass_before = t.trace_summary()["gates_bypassed"]

            # Trigger 2 consecutive RETURN aborts on the live unit.
            t.trace_start(loop5.__code__, word)
            t.trace_abort(loop5.__code__, word, None, {RETURN})
            after_one = t.trace_entries(loop5.__code__)[0]
            bypass_mid = t.trace_summary()["gates_bypassed"]

            t.trace_start(loop5.__code__, word)
            t.trace_abort(loop5.__code__, word, None, {RETURN})
            after_two = t.trace_entries(loop5.__code__)[0]
            bypass_after = t.trace_summary()["gates_bypassed"]

            # Run 2000 more loop iterations on the SAME live unit: bypassed OSR
            # gate must not decrement slot->count from INT32_MAX.
            assert loop5(2000, 0, 0, 0, 0) == 2000 * 1999 // 2
            after_run = t.trace_entries(loop5.__code__)[0]
            print(repr((
                after_one[1:3], after_two[1:3], after_two[6], after_run[6],
                bypass_mid - bypass_before, bypass_after - bypass_before,
            )))
        """, jit="always", trace="on")
        st1, st2, cnt2, cnt_run, bp_mid, bp_after = got
        self.assertEqual(st1, (COUNTING, 1))
        self.assertEqual(st2, (BLACKLISTED, 2))
        self.assertEqual(cnt2, INT32_MAX)
        self.assertEqual(cnt_run, INT32_MAX)
        self.assertEqual(bp_mid, 0)
        self.assertGreaterEqual(bp_after, 1)

    def test_return_streak_interrupted_does_not_bypass_early(self):
        # An intervening non-RETURN abort resets return_aborts, so
        # [RETURN, DECLINED, RETURN] stays COUNTING and does not bypass.
        got = run_child(f"""
            def loop5(n, a, b, c, d):
                s = a + b + c + d
                i = 0
                while i < n:
                    s += i
                    i += 1
                return s

            assert loop5(5, 0, 0, 0, 0) == 10
            (e0,) = t.trace_entries(loop5.__code__)
            word = e0[0]
            bypass_before = t.trace_summary()["gates_bypassed"]

            for cause in ({RETURN}, {DECLINED}, {RETURN}):
                t.trace_start(loop5.__code__, word)
                t.trace_abort(loop5.__code__, word, None, cause)

            after = t.trace_entries(loop5.__code__)[0]
            bypass_after = t.trace_summary()["gates_bypassed"]
            print(repr((after[1:3], bypass_after - bypass_before)))
        """, jit="always", trace="on")
        st, bp_delta = got
        self.assertEqual(st, (COUNTING, 3))
        self.assertEqual(bp_delta, 0)


@cpython_only
@unittest.skipUnless(JIT_AVAILABLE, "JIT and Trace-JIT test APIs required")
class UnlinkJumpLeafEntryRestoreTests(unittest.TestCase):

    def test_unlink_jump_restores_leaf_entry_and_resyncs_callsites(self):
        # Frameless leaf_entry loops skip OSR counter decrements. Linking a
        # trace suppresses leaf_entry (resyncing callers to fast_entry so the
        # trace runs), and unlinking the trace must restore leaf_entry and
        # resync callers back to leaf_entry (so OSR slot->count stops
        # decrementing again) instead of leaking leaf_entry == NULL.
        got = run_child(f"""
            def leaf_loop(n):
                # Two short loops: eligible for frameless leaf_entry (<= 96
                # words) while preventing Method-JIT from inlining into caller
                # so caller invokes leaf_loop via a direct MJ_CALL_PATCH_LEAF
                # call site.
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
                return leaf_loop(n) + 1

            # Warm and settle both units so caller uses direct leaf_entry.
            t.trace_configure(10**6, 0)
            for _ in range(30):
                assert leaf_loop(5) == 30
                assert caller(5) == 31
            assert t.jit_unit(leaf_loop.__code__) is not None
            assert t.jit_unit(caller.__code__) is not None
            t.set_jit_warmup(2**32 - 1)

            entries = t.trace_entries(leaf_loop.__code__)
            assert len(entries) == 2, entries
            w0, w1 = entries[0][0], entries[1][0]
            t.trace_arm(leaf_loop.__code__, w0, 10000)
            t.trace_arm(leaf_loop.__code__, w1, 10000)

            # Baseline: caller invokes leaf_loop via leaf_entry -> OSR slot
            # counters are untouched.
            c0 = t.trace_entries(leaf_loop.__code__)[0][6]
            assert caller(20) == 571
            c1 = t.trace_entries(leaf_loop.__code__)[0][6]

            # Link traces on BOTH loops.
            words = [w[0] for w in t.get_ir(leaf_loop.__code__, True)]
            heads = [k for k, w in enumerate(words) if w.startswith("TestBranch.")]
            h0, h1 = heads[0], heads[1]
            tr0 = t.trace_compile(
                [dict(op="core.Frame"), dict(op="trace.Exit", snap=0)],
                [dict(kind="before", word=h0)],
                leaf_loop.__code__, h0,
            )
            tr1 = t.trace_compile(
                [dict(op="core.Frame"), dict(op="trace.Exit", snap=0)],
                [dict(kind="before", word=h1)],
                leaf_loop.__code__, h1,
            )
            t.trace_start(leaf_loop.__code__, w0)
            t.trace_install(tr0, leaf_loop.__code__, w0, ())
            t.trace_start(leaf_loop.__code__, w1)
            t.trace_install(tr1, leaf_loop.__code__, w1, ())

            # While both traces are linked, caller is resynced to fast_entry.
            ent0 = t.trace_entered()
            assert caller(20) == 571
            ent1 = t.trace_entered()

            # Unlink only w0: w1 is STILL linked, so leaf_entry must remain
            # suppressed and caller must still enter w1's trace (20 entries).
            t.trace_unlink(leaf_loop.__code__, w0, {EXITS})
            ent2 = t.trace_entered()
            assert caller(20) == 571
            ent3 = t.trace_entered()

            # Unlink w1 (the last linked trace): leaf_entry must now be
            # restored and caller resynced back to frameless leaf_entry!
            t.trace_unlink(leaf_loop.__code__, w1, {EXITS})
            t.trace_arm(leaf_loop.__code__, w0, 10000)
            t.trace_arm(leaf_loop.__code__, w1, 10000)
            c2 = t.trace_entries(leaf_loop.__code__)[0][6]
            assert caller(20) == 571
            c3 = t.trace_entries(leaf_loop.__code__)[0][6]

            print(repr((
                c0 == c1, ent1 - ent0, ent3 - ent2, c2 == c3,
                c0, c1, c2, c3,
            )))
        """, jit="always", trace="on")
        (leaf_before, entered_both, entered_one, leaf_restored,
         c0, c1, c2, c3) = got
        self.assertTrue(leaf_before, f"expected leaf_entry active before link: {(c0, c1)}")
        self.assertEqual(entered_both, 40)
        self.assertEqual(entered_one, 20)
        self.assertTrue(
            leaf_restored,
            f"expected leaf_entry restored after last unlink_jump: {(c2, c3)}",
        )

    def test_unlink_jump_does_not_restore_leaf_entry_after_word_diversion(self):
        # Soundness: if a lowered word in the unit changes/diverts while a
        # trace is linked, unlink_jump() must NOT resurrect the stale
        # leaf_entry; execution must remain exact on both int and float paths.
        got = run_child(f"""
            def leaf_add(n, init):
                s = init
                i = 0
                while i < n:
                    s = s + i
                    i += 1
                j = 0
                while j < n:
                    s = s + j
                    j += 1
                return s

            def caller(n, init):
                return leaf_add(n, init) + 1

            t.trace_configure(10**6, 0)
            for _ in range(30):
                assert leaf_add(5, 0) == 20
                assert caller(5, 0) == 21
            t.set_jit_warmup(2**32 - 1)

            entries = t.trace_entries(leaf_add.__code__)
            word = entries[0][0]
            words = [w[0] for w in t.get_ir(leaf_add.__code__, True)]
            head = next(k for k, w in enumerate(words) if w.startswith("TestBranch."))
            tr = t.trace_compile(
                [dict(op="core.Frame"), dict(op="trace.Exit", snap=0)],
                [dict(kind="before", word=head)],
                leaf_add.__code__, head,
            )
            t.trace_start(leaf_add.__code__, word)
            t.trace_install(tr, leaf_add.__code__, word, ())

            # Divert `s + i` from int-specialized arm while trace is linked.
            res_float_1 = caller(5, 0.5)
            for _ in range(4):
                assert caller(5, 0.5) == 21.5
            u_before = t.jit_unit(leaf_add.__code__)
            # Unlink trace: invalidated/diverted unit must NOT restore stale
            # leaf_entry; execution must stay exact on both float and int.
            t.trace_unlink(leaf_add.__code__, word, {EXITS})
            u_after = t.jit_unit(leaf_add.__code__)
            res_float_2 = caller(5, 0.5)
            res_int = caller(10, 0)
            print(repr((
                res_float_1, res_float_2, res_int,
                u_before["invalid"] != 0 or u_before["diverted"] > 0,
                u_after["published"],
            )))
        """, jit="always", trace="on")
        res_f1, res_f2, res_i, invalidated, published_after = got
        self.assertEqual((res_f1, res_f2, res_i), (21.5, 21.5, 91))
        self.assertTrue(invalidated)
        self.assertFalse(published_after)

    def test_eviction_restores_leaf_entry_and_keeps_exact_results(self):
        # Under a tight trace code budget, evicting a leaf_entry loop's trace
        # restores leaf_entry cleanly without leaking leaf_entry == NULL.
        got = run_child("""
            def leaf_sum(n):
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
                return leaf_sum(n) + 1

            def make_other(k):
                ns = {}
                exec(
                    f"def f(n):\\n"
                    f"    s = 0\\n"
                    f"    for i in range(n):\\n"
                    f"        s += i + {k}\\n"
                    f"    return s\\n",
                    ns,
                )
                return ns["f"]

            # Warm caller -> leaf_sum (compiles leaf_sum with leaf_entry) and
            # compile root trace(s) on leaf_sum via direct top-level call.
            for _ in range(30):
                assert leaf_sum(10) == 135
                assert caller(10) == 136
            assert leaf_sum(600) == 3 * (600 * 599 // 2)
            compiled_before = any(e[1] == 2 for e in t.trace_entries(leaf_sum.__code__))

            # Compile other hot loops with high recent activity so leaf_sum
            # (now idle) is the coldest active tree and gets evicted under a
            # tight 4 KiB budget.
            others = [make_other(k) for k in range(1, 5)]
            for idx, fn in enumerate(others, 1):
                assert fn(2000) == 2000 * 1999 // 2 + 2000 * idx
                for prev_i, prev_fn in enumerate(others[:idx], 1):
                    assert prev_fn(5000) == 5000 * 4999 // 2 + 5000 * prev_i

            evicted = t.trace_summary()["trees_evicted"]
            state_after = [e[1] for e in t.trace_entries(leaf_sum.__code__)]
            c0 = [e[6] for e in t.trace_entries(leaf_sum.__code__)]
            assert caller(30) == 3 * 435 + 1
            c1 = [e[6] for e in t.trace_entries(leaf_sum.__code__)]
            print(repr((compiled_before, evicted >= 1, state_after, c0 == c1)))
        """, jit="always", trace="on", extra_env={"PYTHON_TRACE_CODE_BUDGET": "4096"})
        compiled_before, evicted, state_after, leaf_restored = got
        self.assertTrue(compiled_before)
        self.assertTrue(evicted)
        self.assertEqual(state_after, [COUNTING, COUNTING])
        self.assertTrue(leaf_restored)


@cpython_only
@unittest.skipUnless(JIT_AVAILABLE, "JIT and Trace-JIT test APIs required")
class FastStreakAbortAndShortTripTests(unittest.TestCase):

    def test_leaves_and_refused_fast_streak_blacklist_and_bypass_default_mode(self):
        # Under default heat-gated PYTHON_TRACE=on, both LEAVES and REFUSED
        # blacklist on the 2nd abort (aborts == 2), immediately bypass the live
        # OSR gate, and are NOT undone by unit republication.
        got = run_child(f"""
            def loop_leaves(n, a, b, c, d):
                s = a + b + c + d
                i = 0
                while i < n:
                    s += i
                    i += 1
                return s

            def loop_refused(n, a, b, c, d):
                s = a + b + c + d
                i = 0
                cell = 0
                def _keep():
                    return cell
                while i < n:
                    cell = i
                    s += i
                    del cell
                    i += 1
                return s

            # Settle loop_leaves before testing live OSR gate bypass on it.
            for _ in range(30):
                assert loop_leaves(5, 0, 0, 0, 0) == 10
            (el,) = t.trace_entries(loop_leaves.__code__)
            w_l = el[0]
            bp0 = t.trace_summary()["gates_bypassed"]

            t.trace_start(loop_leaves.__code__, w_l)
            t.trace_abort(loop_leaves.__code__, w_l, None, {LEAVES})
            l_after_1 = t.trace_entries(loop_leaves.__code__)[0][1:3]

            t.trace_start(loop_leaves.__code__, w_l)
            t.trace_abort(loop_leaves.__code__, w_l, None, {LEAVES})
            l_after_2 = t.trace_entries(loop_leaves.__code__)[0]
            bp1 = t.trace_summary()["gates_bypassed"]

            # Further runs on the live unit must not decrement bypassed counter.
            assert loop_leaves(1000, 0, 0, 0, 0) == 1000 * 999 // 2
            l_cnt_after = t.trace_entries(loop_leaves.__code__)[0][6]

            # Real refused loop (CellDelete.Unbind) in default heat-gated mode:
            # must blacklist after 2 refused aborts, not 4.
            ref_before = t.trace_aborts().get("refused", 0)
            for _ in range(10):
                assert loop_refused(1000, 0, 0, 0, 0) == 1000 * 999 // 2
            ref_after = t.trace_aborts().get("refused", 0)
            r_entry = t.trace_entries(loop_refused.__code__)[0]
            bp2 = t.trace_summary()["gates_bypassed"]

            # Republishing the unit must NOT re-enable LEAVES/REFUSED entries
            # (return_aborts == 0).
            assert t.jit_compile(loop_leaves.__code__)
            assert t.jit_compile(loop_refused.__code__)
            l_repub = [e[1] for e in t.trace_entries(loop_leaves.__code__)]
            r_repub = [e[1] for e in t.trace_entries(loop_refused.__code__)]

            print(repr((
                l_after_1, l_after_2[1:3], l_after_2[6], l_cnt_after,
                bp1 - bp0, ref_after - ref_before, r_entry[1:3], r_entry[6],
                bp2 - bp1, l_repub, r_repub,
            )))
        """, jit="always", trace="on")
        (l1, l2, l_cnt2, l_cnt_after, bp_l,
         ref_delta, r_st, r_cnt, bp_r, l_repub, r_repub) = got
        self.assertEqual(l1, (COUNTING, 1))
        self.assertEqual(l2, (BLACKLISTED, 2))
        self.assertEqual(l_cnt2, INT32_MAX)
        self.assertEqual(l_cnt_after, INT32_MAX)
        self.assertGreaterEqual(bp_l, 1)
        self.assertEqual(ref_delta, 2)
        self.assertEqual(r_st, (BLACKLISTED, 2))
        self.assertEqual(r_cnt, INT32_MAX)
        self.assertGreaterEqual(bp_r, 1)
        self.assertTrue(all(s == BLACKLISTED for s in l_repub))
        self.assertTrue(all(s == BLACKLISTED for s in r_repub))

    def test_short_trip_saturates_and_bypasses_well_before_86k_backedges(self):
        # Tightened 1-resample (16,384) short-trip schedule saturates and
        # bypasses OSR gates within ~25k backedges (vs 86k-118k previously).
        got = run_child("""
            def short_while(n, a, b, c, d):
                s = a + b + c + d
                i = 0
                while i < n:
                    s += i
                    i += 1
                return s

            def short_list(xs):
                s = 0
                for x in xs:
                    s += x
                return s

            bp0 = t.trace_summary()["gates_bypassed"]
            xs = [1, 2, 3, 4]
            # 6,500 calls * 4 = 26,000 backedges (far below old 86k schedule).
            for _ in range(6500):
                assert short_while(4, 0, 0, 0, 0) == 6
                assert short_list(xs) == 10

            ew1 = t.trace_entries(short_while.__code__)[0]
            el1 = t.trace_entries(short_list.__code__)[0]
            bp1 = t.trace_summary()["gates_bypassed"]

            # Run 1,000 more calls: bypassed OSR counters must stay INT32_MAX.
            for _ in range(1000):
                assert short_while(4, 0, 0, 0, 0) == 6
                assert short_list(xs) == 10
            ew2 = t.trace_entries(short_while.__code__)[0]
            el2 = t.trace_entries(short_list.__code__)[0]

            print(repr((
                ew1[1], ew1[6], ew2[6],
                el1[1], el1[6], el2[6],
                bp1 - bp0, t.trace_summary()["roots_compiled"],
            )))
        """, jit="always", trace="on")
        w_st, w_c1, w_c2, l_st, l_c1, l_c2, bp_delta, roots = got
        self.assertEqual(w_st, BLACKLISTED)
        self.assertEqual(w_c1, INT32_MAX)
        self.assertEqual(w_c2, INT32_MAX)
        self.assertEqual(l_st, BLACKLISTED)
        self.assertEqual(l_c1, INT32_MAX)
        self.assertEqual(l_c2, INT32_MAX)
        self.assertGreaterEqual(bp_delta, 2)
        self.assertEqual(roots, 0)

    def test_check_loop_mean_trip_zero_entries_conservative_for_non_numeric(self):
        # When spend Band 1+ omits loop_entry_slot on a non-numeric,
        # non-peekable loop (total_entries == 0), check_loop_mean_trip() and
        # _PyTracePolicy_TryRecoverShortTrip() must NOT treat total_entries == 0
        # as infinite trip length; meanwhile peekable ForIter loops and numeric
        # while loops must still compile cleanly.
        got = run_child("""
            # Push compile spend into Band >= 1 so codegen omits loop_entry_slot
            # on non-numeric loops (yielding total_entries == 0 at _PyTrace_Hot).
            filler = []
            for k in range(120):
                ns = {}
                body = "\\n".join(f"    x += {j}" for j in range(25))
                exec(f"def _f{k}(x):\\n{body}\\n    return x\\n", ns)
                fn = ns[f"_f{k}"]
                filler.append(fn)
                t.jit_compile(fn.__code__)

            def pop_non_numeric(items, out, a, b, c):
                # Non-numeric while loop (no int/float binary ops): compiled
                # under SpendBand >= 1 with loop_entry_slot omitted.
                while items:
                    out.append(items.pop())
                return len(out) + a + b + c

            def peekable_foriter(n):
                s = 0
                for i in range(n):
                    s += i
                return s

            def numeric_while(n, a, b, c, d):
                s = a + b + c + d
                i = 0
                while i < n:
                    s += i
                    i += 1
                return s

            for _ in range(30):
                assert pop_non_numeric([1, 2, 3], [], 0, 0, 0) == 3
                assert peekable_foriter(5) == 10
                assert numeric_while(5, 0, 0, 0, 0) == 10
            band = t.jit_stats().get("spend_band", 0)
            assert band >= 1, f"expected spend_band >= 1, got {band}"
            assert t.jit_compile(pop_non_numeric.__code__)
            assert t.jit_compile(peekable_foriter.__code__)
            assert t.jit_compile(numeric_while.__code__)

            # Drive short trips past T_LOOP + the 16,384 resample probe:
            # pop_non_numeric must reject conservatively and saturate to
            # permanent blacklist (INT32_MAX), never auto-admitting with 0
            # entry evidence.
            for _ in range(6500):
                assert pop_non_numeric([1, 2, 3], [], 0, 0, 0) == 3

            for _ in range(30):
                assert peekable_foriter(60) == 60 * 59 // 2
                assert numeric_while(60, 0, 0, 0, 0) == 60 * 59 // 2

            e_nonnum = t.trace_entries(pop_non_numeric.__code__)
            st_for = [e[1] for e in t.trace_entries(peekable_foriter.__code__)]
            st_num = [e[1] for e in t.trace_entries(numeric_while.__code__)]
            print(repr((band, [(e[1], e[6]) for e in e_nonnum], st_for, st_num)))
        """, jit="on", trace="on")
        band, e_nonnum, st_for, st_num = got
        self.assertGreaterEqual(band, 1)
        self.assertTrue(
            e_nonnum and all(st == BLACKLISTED and cnt == INT32_MAX
                             for st, cnt in e_nonnum),
            e_nonnum,
        )
        self.assertIn(COMPILED, st_for)
        self.assertIn(COMPILED, st_num)


@cpython_only
class PycIrSchemaHashCacheTests(unittest.TestCase):

    PYC_IR_MAGIC = b"PYIR\x02\x00\x00\x00"

    def _load_pyc(self, modname, pyc_path):
        spec = importlib.util.spec_from_file_location(modname, pyc_path)
        self.assertIsNotNone(spec)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        return mod

    def test_pyc_ir_schema_hash_cache_consistency_and_corrupt_fallback(self):
        with tempfile.TemporaryDirectory() as tmpdir:
            pyc_paths = []
            hashes = []
            for idx in range(4):
                src_path = os.path.join(tmpdir, f"mod_{idx}.py")
                pyc_path = os.path.join(tmpdir, f"mod_{idx}.pyc")
                src = textwrap.dedent(f"""
                    def compute(n):
                        acc = {idx}
                        for i in range(n):
                            acc += i * 2 + 1
                        return acc

                    def outer(x):
                        def inner(y):
                            return x + y + {idx}
                        return inner(x * 3)
                """)
                with open(src_path, "w", encoding="utf-8") as fp:
                    fp.write(src)
                py_compile.compile(src_path, cfile=pyc_path, doraise=True)
                with open(pyc_path, "rb") as fp:
                    raw = fp.read()
                pos = raw.rfind(self.PYC_IR_MAGIC)
                if pos != -1:
                    (schema_hash,) = struct.unpack_from("<Q", raw, pos + 8)
                    hashes.append(schema_hash)
                pyc_paths.append((idx, pyc_path, raw, pos))

            # Every emitted .pyc IR trailer must carry the exact same cached
            # non-zero schema hash.
            if hashes:
                self.assertEqual(len(set(hashes)), 1, hashes)
                self.assertNotEqual(hashes[0], 0)

            # Repeated sequential imports exercise cached _PyFrozenIR_SchemaHash().
            for _ in range(5):
                for idx, pyc_path, _, _ in pyc_paths:
                    mod = self._load_pyc(f"_iter131_seq_{idx}", pyc_path)
                    self.assertEqual(mod.compute(50), idx + 50 * 50)
                    self.assertEqual(mod.outer(7), 7 + 21 + idx)

            # Concurrent multi-threaded imports exercise atomic load/store path.
            errors = []
            barrier = threading.Barrier(8)

            def worker(tid):
                try:
                    barrier.wait()
                    for r in range(8):
                        idx, pyc_path, _, _ = pyc_paths[(tid + r) % len(pyc_paths)]
                        mod = self._load_pyc(f"_iter131_mt_{tid}_{r}", pyc_path)
                        if mod.compute(30) != idx + 30 * 30:
                            errors.append(f"bad compute in tid={tid}")
                        if mod.outer(5) != 5 + 15 + idx:
                            errors.append(f"bad outer in tid={tid}")
                except BaseException as exc:
                    errors.append(repr(exc))

            threads = [threading.Thread(target=worker, args=(i,)) for i in range(8)]
            for th in threads:
                th.start()
            for th in threads:
                th.join()
            self.assertEqual(errors, [])

            # Corrupting the schema hash in a .pyc IR trailer must cleanly
            # fall back to runtime lowering without error.
            idx0, _, raw0, pos0 = pyc_paths[0]
            if pos0 != -1:
                corrupt = bytearray(raw0)
                corrupt[pos0 + 8] ^= 0xFF
                corrupt_path = os.path.join(tmpdir, "mod_corrupt.pyc")
                with open(corrupt_path, "wb") as fp:
                    fp.write(corrupt)
                mod = self._load_pyc("_iter131_corrupt", corrupt_path)
                self.assertEqual(mod.compute(50), idx0 + 50 * 50)
                self.assertEqual(mod.outer(7), 7 + 21 + idx0)


if __name__ == "__main__":
    unittest.main()
