"""Wave 3C Unit B9 tests: BranchTruth keep-mode specialization and
isinstance-false BranchTruth.Bool edge-mismatch fix.

Covers:
1. BranchTruth specialization for BRANCH_KEEP_IF_FALSE / BRANCH_KEEP_IF_TRUE
   (`and` / `or` short-circuit expressions) across Bool, Int, Float, Str, List,
   None, Plain, and Slot operands:
   - richards-style boolean `or` / `and` helpers specialize to BranchTruth.Bool
     (no BranchTruth.Generic, no val.ValueTruth, no [cont] exits) and attach
     side traces when branch polarity flips;
   - short-circuiting retains the original object (not coerced to bool) on the
     Kept jump edge and retires it cleanly on the Fall edge with balanced
     refcounts;
   - type-change misses and PYTHON_TRACE=exits agree with interpreter results.
2. False-path isinstance + BranchTruth.Bool compilation:
   - `if isinstance(x, C):` and `if not isinstance(x, C):` compile cleanly
     when isinstance returns False (previously refused with "the template
     leaves at wN, the log at wM"), including for constant exact types,
     constant tuples of types, non-constant class parameters, inline ints and
     floats, and custom `__class__` proxies;
   - mixed True/False loops attach side traces cleanly on polarity flips.
"""

import ast
import textwrap
import unittest

from test.support import import_helper, script_helper

capi = import_helper.import_module("_testinternalcapi")
if not hasattr(capi, "trace_last_log") or capi.jit_memory_info() is None:
    raise unittest.SkipTest("the tracing JIT is not available")


def run_child(body, **env):
    script = textwrap.dedent("""
        import gc
        import sys
        import _testinternalcapi as t
        t.trace_configure(64, 0)

        def probe(fn, *args):
            res = fn(*args)
            log = t.trace_last_log()
            comp = t.trace_compile_last(True)
            return {
                "result": res,
                "status": log["status"] if log else None,
                "trace": comp["trace"] if comp else None,
                "why": comp["why"] if comp else None,
            }
    """) + textwrap.dedent(body)
    merged = {"PYTHON_JIT": "on", "PYTHON_JIT_WARMUP": "512", "PYTHON_TRACE": "on"}
    merged.update(env)
    res = script_helper.assert_python_ok("-c", script, __isolated=False, **merged)
    return ast.literal_eval(res.out.decode().splitlines()[-1])


def run_side(body, jit="always", trace="always"):
    script = textwrap.dedent("""
        import _testinternalcapi as t

        def trees(fn):
            return {e[0]: t.trace_side_info(fn.__code__, e[0])
                    for e in t.trace_entries(fn.__code__)
                    if t.trace_side_info(fn.__code__, e[0])}

        def tree_of(fn):
            return max(trees(fn).values(), key=len, default=[])

        def stats():
            return t.trace_side_stats()

        def delta(before):
            after = t.trace_side_stats()
            return {k: after[k] - before[k] for k in before}
    """) + textwrap.dedent(body)
    env = {"PYTHON_JIT": jit, "PYTHON_TRACE": trace, "__isolated": False}
    if jit == "on":
        env["PYTHON_JIT_WARMUP"] = "512"
    res = script_helper.assert_python_ok("-c", script, **env)
    return ast.literal_eval(res.out.decode().splitlines()[-1])


class BranchTruthKeepTests(unittest.TestCase):
    """Short-circuit `and` / `or` specialize without BranchTruth.Generic."""

    def test_bool_and_or_specializes_without_value_truth(self):
        # Mirrors richards TaskState.isTaskHoldingOrWaiting / isWaitingWithPacket.
        got = run_child("""
            class State:
                def __init__(self, holding, pending, waiting):
                    self.holding = holding
                    self.pending = pending
                    self.waiting = waiting

                def holding_or_waiting(self):
                    return self.holding or (not self.pending and self.waiting)

                def waiting_with_packet(self):
                    return self.pending and self.waiting and not self.holding

            def run_loop(states):
                total = 0
                for s in states:
                    if s.holding_or_waiting():
                        total += 1
                    if s.waiting_with_packet():
                        total += 10
                return total

            # Warm up with False/False/True so all keep-branches execute.
            s0 = State(False, False, True)
            p = probe(run_loop, [s0] * 1500)
            tr = p["trace"] or ""
            print((
                p["result"],
                p["status"],
                p["why"],
                "BranchTruth.KeepBool" in tr,
                "BranchTruth.Generic" in tr,
                "val.ValueTruth" in tr,
                "[cont " in tr,
            ))
        """)
        res, status, why, has_bool, has_gen, has_vt, has_cont = got
        self.assertEqual(res, 1500)
        self.assertEqual(status, "closed")
        self.assertEqual(why, "")
        self.assertTrue(has_bool)
        self.assertFalse(has_gen)
        self.assertFalse(has_vt)
        self.assertFalse(has_cont)

    def test_bool_and_or_side_traces_chain_on_polarity_flip(self):
        # Verify flipping boolean fields chains to side traces instead of
        # bailing out to interpreter via [cont] exits.
        got = run_side("""
            class State:
                def __init__(self, holding, pending, waiting):
                    self.holding = holding
                    self.pending = pending
                    self.waiting = waiting

                def holding_or_waiting(self):
                    return self.holding or (not self.pending and self.waiting)

                def waiting_with_packet(self):
                    return self.pending and self.waiting and not self.holding

            def run_loop(states):
                total = 0
                for s in states:
                    if s.holding_or_waiting():
                        total += 1
                    if s.waiting_with_packet():
                        total += 10
                return total

            a = State(False, False, True)
            b = State(True, False, False)
            c = State(False, True, True)
            d = State(False, True, False)

            for seq in ([a] * 300, [b] * 300, [c] * 300, [d] * 300):
                for _ in range(3):
                    run_loop(seq)

            mix = [a, b, c, d] * 250
            expect = 250 * (1 + 1 + 10 + 0)
            # Warm side traces on mix, then measure steady state.
            for _ in range(3):
                assert run_loop(mix) == expect
            before = stats()
            res = run_loop(mix)
            diff = delta(before)
            print((res == expect, len(tree_of(run_loop)), diff["exits_linked"], diff["exits_to_copy"]))
        """)
        ok, ntraces, linked, to_copy = got
        self.assertTrue(ok)
        self.assertGreaterEqual(ntraces, 2)
        self.assertGreater(linked, 0)
        self.assertLessEqual(to_copy, 5)

    def test_keep_modes_preserve_values_and_refcounts_across_types(self):
        body = """
            class Plain:
                alive = 0
                def __init__(self, tag):
                    self.tag = tag
                    Plain.alive += 1
                def __del__(self):
                    Plain.alive -= 1

            class SlotObj:
                alive = 0
                def __init__(self, flag):
                    self.flag = flag
                    SlotObj.alive += 1
                def __bool__(self):
                    return self.flag
                def __del__(self):
                    SlotObj.alive -= 1

            def test_or(items, fallback):
                out = []
                for x in items:
                    out.append(x or fallback)
                return out

            def test_and(items, fallback):
                out = []
                for x in items:
                    out.append(x and fallback)
                return out

            # Check exact object identity & value preservation on kept vs fell edges
            fb = "FB"
            # Int (inline & boxed), Float, Str, List, None, Bool, Plain, SlotObj
            cases = [
                ([1] * 80 + [0] * 80, [1] * 80 + [fb] * 80, [fb] * 80 + [0] * 80),
                ([1.5] * 80 + [0.0] * 80, [1.5] * 80 + [fb] * 80, [fb] * 80 + [0.0] * 80),
                (["hi"] * 80 + [""] * 80, ["hi"] * 80 + [fb] * 80, [fb] * 80 + [""] * 80),
                ([[1]] * 80 + [[]] * 80, [[1]] * 80 + [fb] * 80, [fb] * 80 + [[]] * 80),
                ([None] * 80, [fb] * 80, [None] * 80),
                ([True] * 80 + [False] * 80, [True] * 80 + [fb] * 80, [fb] * 80 + [False] * 80),
            ]
            ok = True
            for items, exp_or, exp_and in cases:
                if test_or(items, fb) != exp_or:
                    ok = False
                if test_and(items, fb) != exp_and:
                    ok = False

            # Counted heap objects (Plain and SlotObj): verify kept & dropped refcounts
            def run_plain(n):
                s = 0
                for i in range(n):
                    p = Plain(i)
                    r = p or None
                    if r is p:
                        s += 1
                    q = (None and Plain(i))
                    if q is None:
                        s += 1
                return s

            def run_slot(n):
                s = 0
                for i in range(n):
                    o1 = SlotObj(True)
                    r1 = o1 or 0
                    if r1 is o1:
                        s += 1
                    o2 = SlotObj(False)
                    r2 = o2 and 1
                    if r2 is o2:
                        s += 1
                return s

            sp = run_plain(120)
            ss = run_slot(120)
            gc.collect()
            print((ok, sp == 240, ss == 240, Plain.alive, SlotObj.alive))
        """
        for extra in ({}, {"PYTHON_TRACE": "exits"}, {"PYTHON_TRACE": "always"}):
            with self.subTest(**extra):
                got = run_child(body, **extra)
                self.assertEqual(got, (True, True, True, 0, 0))


class IsinstanceBranchTruthTests(unittest.TestCase):
    """False isinstance() followed by BranchTruth.Bool compiles without refusal."""

    def test_false_isinstance_compiles_without_edge_mismatch(self):
        # Mirrors xml.etree.ElementTree._namespaces (`isinstance(tag, QName)`)
        # and copy.deepcopy (`isinstance(rv, str)`).
        got = run_child("""
            class QName:
                pass

            def scan_if_false(items):
                n = 0
                for x in items:
                    if isinstance(x, QName):
                        n += 100
                    else:
                        n += 1
                return n

            def scan_if_true(items):
                n = 0
                for x in items:
                    if not isinstance(x, str):
                        n += 1
                    else:
                        n += 100
                return n

            p1 = probe(scan_if_false, ["tag"] * 1500)
            p2 = probe(scan_if_true, [(1, 2)] * 1500)
            print((
                p1["result"], p1["status"], p1["why"],
                p2["result"], p2["status"], p2["why"],
            ))
        """)
        r1, st1, w1, r2, st2, w2 = got
        self.assertEqual(r1, 1500)
        self.assertEqual(st1, "closed")
        self.assertEqual(w1, "")
        self.assertEqual(r2, 1500)
        self.assertEqual(st2, "closed")
        self.assertEqual(w2, "")

    def test_isinstance_false_to_true_side_trace_and_variants(self):
        # Test constant exact type (mixed False/True), constant tuple of types,
        # non-constant class parameter, inline int/float, and custom __class__.
        body = """
            class QName:
                pass

            class SubQ(QName):
                pass

            class Proxy:
                @property
                def __class__(self):
                    return QName

            def check_const(items):
                n = 0
                for x in items:
                    if isinstance(x, QName):
                        n += 10
                    else:
                        n += 1
                return n

            def check_tuple(items):
                n = 0
                for x in items:
                    if isinstance(x, (int, str)):
                        n += 10
                    else:
                        n += 1
                return n

            def check_param(items, cls):
                n = 0
                for x in items:
                    if isinstance(x, cls):
                        n += 10
                    else:
                        n += 1
                return n

            p_tuple_false = probe(check_tuple, [1.5] * 1500)
            p_tuple_true = probe(check_tuple, [7] * 1500)
            p_param_false = probe(check_param, ["abc"] * 1500, QName)
            p_param_true = probe(check_param, [SubQ()] * 1500, QName)

            mixed = ["a"] * 1500 + [QName(), SubQ(), 1, 2.5, Proxy()] * 40
            res_const = check_const(mixed)
            exp_const = 1500 * 1 + 40 * (10 + 10 + 1 + 1 + 10)
            res_param = check_param(mixed, QName)

            print((
                p_tuple_false["result"] == 1500 and p_tuple_false["status"] == "closed" and p_tuple_false["why"] == "",
                p_tuple_true["result"] == 15000 and p_tuple_true["status"] == "closed" and p_tuple_true["why"] == "",
                p_param_false["result"] == 1500 and p_param_false["status"] == "closed" and p_param_false["why"] == "",
                p_param_true["result"] == 15000 and p_param_true["status"] == "closed" and p_param_true["why"] == "",
                res_const == exp_const,
                res_param == exp_const,
            ))
        """
        for extra in ({}, {"PYTHON_TRACE": "exits"}):
            with self.subTest(**extra):
                got = run_child(body, **extra)
                self.assertEqual(got, (True, True, True, True, True, True))


if __name__ == "__main__":
    unittest.main()
