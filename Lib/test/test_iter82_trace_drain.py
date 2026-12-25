"""Iter 82A tests: Trace-JIT dead own.DrainFence elision, V67 soundness, and unrolling."""

import ast
import textwrap
import unittest

from test.support import import_helper, script_helper

capi = import_helper.import_module("_testinternalcapi")
HAS_TRACE = (
    hasattr(capi, "trace_optimize")
    and hasattr(capi, "trace_compile_last")
    and capi.jit_memory_info() is not None
)
if HAS_TRACE:
    from test.test_trace_backend import I

CLOSE_DRAINING = 0
CLOSE_NODRAIN = 1
DRAIN_FENCE_FINALIZERS = 0
DRAIN_FENCE_SWITCH = 1


def _run_child(script, **env):
    res = script_helper.assert_python_ok(
        "-c", textwrap.dedent(script), __isolated=False, **env
    )
    return ast.literal_eval(res.out.decode().splitlines()[-1])


def _split_peel_and_loop(dump):
    """Split a full trace dump into (pre_loop_lines, loop_header_line, body_lines)."""
    lines = dump.splitlines()
    for idx, line in enumerate(lines):
        if "trace.Loop" in line:
            return lines[:idx], line, lines[idx + 1:]
    return lines, None, []


@unittest.skipUnless(HAS_TRACE, "the tracing JIT is not available")
class TraceDeadDrainFenceCompileTests(unittest.TestCase):
    """End-to-end Trace-JIT compilation tests for dead own.DrainFence elision."""

    def test_spectral_norm_elides_loop_drain_fence_and_unrolls_2x(self):
        script = """
        import _testinternalcapi as t

        def eval_A(i, j):
            return 1.0 / ((i + j) * (i + j + 1) // 2 + i + 1)

        def part_At_times_u(i, u):
            partial_sum = 0.0
            for j, u_j in enumerate(u):
                partial_sum += eval_A(j, i) * u_j
            return partial_sum

        t.trace_configure(-1, 0)
        u = [1.0 + 0.01 * k for k in range(130)]
        res = part_At_times_u(3, u)
        out = t.trace_compile_last(True)
        print(repr((res, out["trace"], out["why"])))
        """
        want = _run_child(
            """
            def eval_A(i, j):
                return 1.0 / ((i + j) * (i + j + 1) // 2 + i + 1)
            def part_At_times_u(i, u):
                partial_sum = 0.0
                for j, u_j in enumerate(u):
                    partial_sum += eval_A(j, i) * u_j
                return partial_sum
            u = [1.0 + 0.01 * k for k in range(130)]
            print(repr(part_At_times_u(3, u)))
            """,
            PYTHON_JIT="off",
            PYTHON_TRACE="off",
        )
        res, dump, why = _run_child(
            script, PYTHON_JIT="always", PYTHON_TRACE="always"
        )
        self.assertIsNotNone(dump, why)
        self.assertAlmostEqual(res, want, places=12)

        pre, header, body = _split_peel_and_loop(dump)
        self.assertIsNotNone(header, dump)
        self.assertIn("trace.Loop #2", header, dump)
        body_fences = [ln for ln in body if "own.DrainFence" in ln]
        self.assertEqual(body_fences, [], dump)

    def test_two_pure_inlined_callees_stay_virtual_and_elide_redundant_fences(self):
        script = """
        import _testinternalcapi as t

        def f(x):
            return x * 2 + 1

        def g(x):
            return x * 3 - 2

        def run(n):
            total = 0.0
            for i in range(n):
                total += (f(i) + g(i)) * 0.5
            return total

        t.trace_configure(-1, 0)
        res = run(60)
        out = t.trace_compile_last(True)
        print(repr((res, out["trace"], out["why"])))
        """
        res, dump, why = _run_child(
            script, PYTHON_JIT="always", PYTHON_TRACE="always"
        )
        self.assertIsNotNone(dump, why)
        expected = sum(((i * 2 + 1) + (i * 3 - 2)) * 0.5 for i in range(60))
        self.assertAlmostEqual(res, expected, places=12)
        self.assertNotIn("own.RetireFixed", dump)
        pre, header, body = _split_peel_and_loop(dump)
        self.assertIsNotNone(header, dump)
        # First peel fence establishes clean state; second peel fence and all
        # loop-body fences are elided.
        pre_fences = [ln for ln in pre if "own.DrainFence" in ln]
        body_fences = [ln for ln in body if "own.DrainFence" in ln]
        self.assertEqual(len(pre_fences), 1, dump)
        self.assertEqual(body_fences, [], dump)

    def test_impure_virtual_callee_keeps_drain_fence(self):
        script = """
        import _testinternalcapi as t

        def impure_list(x):
            a = [x, x + 1]
            return len(a) + x

        def run(n):
            total = 0
            for i in range(n):
                total += impure_list(i)
            return total

        t.trace_configure(-1, 0)
        res = run(40)
        out = t.trace_compile_last(True)
        print(repr((res, out["trace"], out["why"])))
        """
        res, dump, why = _run_child(
            script, PYTHON_JIT="always", PYTHON_TRACE="always"
        )
        self.assertIsNotNone(dump, why)
        self.assertEqual(res, sum(2 + i for i in range(40)))
        self.assertNotIn("own.RetireFixed", dump)
        _, header, body = _split_peel_and_loop(dump)
        self.assertIsNotNone(header, dump)
        body_closes = [ln for ln in body if "own.Close" in ln]
        body_fences = [ln for ln in body if "own.DrainFence" in ln]
        self.assertTrue(body_closes, dump)
        self.assertTrue(body_fences, dump)

    def test_impure_mortal_callee_del_ordering_matches_interpreter(self):
        script = """
        events = []

        class Mortal:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                events.append(self.tag)

        def drop_one(items):
            obj = items.pop()
            return obj.tag

        def run(n):
            items = [Mortal(i) for i in range(n)]
            seen = []
            for _ in range(n):
                tag = drop_one(items)
                seen.append((tag, events[-1] if events else None))
            return seen, events

        print(repr(run(40)))
        """
        want = _run_child(script, PYTHON_JIT="off", PYTHON_TRACE="off")
        for jit, trace in (
            ("on", "on"),
            ("on", "always"),
            ("always", "always"),
            ("always", "exits"),
            ("always", "deopt"),
        ):
            with self.subTest(jit=jit, trace=trace):
                got = _run_child(script, PYTHON_JIT=jit, PYTHON_TRACE=trace)
                self.assertEqual(got, want)


@unittest.skipUnless(HAS_TRACE, "the tracing JIT is not available")
class TraceDrainFenceIRSoundnessTests(unittest.TestCase):
    """Direct Trace-JIT IR pass tests for dead own.DrainFence elision soundness."""

    @staticmethod
    def _pass_mask(*names):
        by_name = {name: bit for name, bit, _, _, _ in capi.trace_passes()}
        mask = 0
        for name in names:
            mask |= by_name[name]
        return mask

    @staticmethod
    def _ops(result):
        return [ins["op"] for ins in result["instructions"]]

    def test_loop_clean_entry_and_clean_body_elides_body_fence(self):
        ins = [
            I("core.Frame"),                                           # 0
            I("own.DrainFence", imm=DRAIN_FENCE_FINALIZERS, snap=0),   # 1 (peel)
            I("trace.Loop"),                                           # 2
            I("own.DrainFence", imm=DRAIN_FENCE_FINALIZERS, snap=0),   # 3 (body)
            I("trace.PollGuard", snap=0),                              # 4
        ]
        snaps = [dict(word=0)]
        out = capi.trace_optimize(ins, snaps, self._pass_mask("dce"), False)
        self.assertIsNone(out["verify_before"], out["verify_before"])
        self.assertIsNone(out["verify_after"], out["verify_after"])
        ops = self._ops(out)
        loop_idx = ops.index("trace.Loop")
        self.assertEqual(ops[:loop_idx].count("own.DrainFence"), 1, ops)
        self.assertEqual(ops[loop_idx + 1:].count("own.DrainFence"), 0, ops)

    def test_rc_pair_cancellation_unblocks_dce_drain_fence_elision(self):
        ins = [
            I("core.Frame"),                                                       # 0
            I("frame.LoadSlot", 0, field="Frame.slots", imm=0, own="borrowed",
              keeper=0),                                                           # 1
            I("own.DrainFence", imm=DRAIN_FENCE_FINALIZERS, snap=0),               # 2 (peel)
            I("trace.Loop"),                                                       # 3
            I("own.Dup", 1, own="owned"),                                          # 4
            I("own.Close", 4, imm=CLOSE_DRAINING, snap=0),                         # 5
            I("own.DrainFence", imm=DRAIN_FENCE_FINALIZERS, snap=0),               # 6
            I("trace.PollGuard", snap=0),                                          # 7
        ]
        snaps = [dict(word=0)]
        mask = self._pass_mask("refcount", "dce")
        out = capi.trace_optimize(ins, snaps, mask, False)
        self.assertIsNone(out["verify_before"], out["verify_before"])
        self.assertIsNone(out["verify_after"], out["verify_after"])
        ops = self._ops(out)
        loop_idx = ops.index("trace.Loop")
        self.assertNotIn("own.Close", ops[loop_idx + 1:], ops)
        self.assertNotIn("own.DrainFence", ops[loop_idx + 1:], ops)

    def test_loop_clean_entry_but_dirty_backedge_keeps_body_fence(self):
        # Iteration 1 enters loop clean from peel's own.DrainFence, but the
        # loop body executes a live own.Close before the backedge with no
        # trailing drain/poll. Therefore iteration >= 2 enters the loop header
        # dirty, so the own.DrainFence before the close MUST be kept.
        ins = [
            I("core.Frame"),                                                       # 0
            I("own.DrainFence", imm=DRAIN_FENCE_FINALIZERS, snap=0),               # 1 (peel)
            I("trace.Loop"),                                                       # 2
            I("own.DrainFence", imm=DRAIN_FENCE_FINALIZERS, snap=0),               # 3 (must keep)
            I("frame.LoadSlot", 0, field="Frame.slots", imm=0, own="borrowed",
              keeper=0),                                                           # 4
            I("own.Dup", 4, own="owned"),                                          # 5
            I("own.Close", 5, imm=CLOSE_DRAINING, snap=0),                         # 6 (dirty backedge)
        ]
        snaps = [dict(word=0)]
        # Run dce only (without refcount cancelling the Dup/Close pair).
        out = capi.trace_optimize(ins, snaps, self._pass_mask("dce"), False)
        self.assertIsNone(out["verify_before"], out["verify_before"])
        self.assertIsNone(out["verify_after"], out["verify_after"])
        ops = self._ops(out)
        loop_idx = ops.index("trace.Loop")
        self.assertEqual(ops[loop_idx + 1:].count("own.DrainFence"), 1, ops)

    def test_nodrain_close_followed_by_fence_keeps_fence_and_passes_v67(self):
        ins = [
            I("core.Frame"),                                                       # 0
            I("own.DrainFence", imm=DRAIN_FENCE_FINALIZERS, snap=0),               # 1 (peel)
            I("trace.Loop"),                                                       # 2
            I("own.DrainFence", imm=DRAIN_FENCE_FINALIZERS, snap=0),               # 3 (dead)
            I("frame.LoadSlot", 0, field="Frame.slots", imm=0, own="borrowed",
              keeper=0),                                                           # 4
            I("own.Dup", 4, own="owned"),                                          # 5
            I("own.Close", 5, imm=CLOSE_NODRAIN, snap=0),                          # 6 (sets V67)
            I("own.DrainFence", imm=DRAIN_FENCE_FINALIZERS, snap=0),               # 7 (must keep!)
        ]
        snaps = [dict(word=0)]
        out = capi.trace_optimize(ins, snaps, self._pass_mask("dce"), False)
        self.assertIsNone(out["verify_before"], out["verify_before"])
        self.assertIsNone(out["verify_after"], out["verify_after"])
        ops = self._ops(out)
        loop_idx = ops.index("trace.Loop")
        body_ops = ops[loop_idx + 1:]
        # First fence before own.Close(NODRAIN) is elided (clean on entry and
        # clean at backedge thanks to trailing fence); trailing fence is kept.
        self.assertEqual(body_ops.count("own.DrainFence"), 1, ops)
        self.assertGreater(
            body_ops.index("own.DrainFence"), body_ops.index("own.Close"), ops
        )

    def test_switch_drain_fence_is_never_elided(self):
        ins = [
            I("core.Frame"),                                           # 0
            I("own.DrainFence", imm=DRAIN_FENCE_FINALIZERS, snap=0),   # 1
            I("own.DrainFence", imm=DRAIN_FENCE_SWITCH, snap=0),       # 2 (must keep)
            I("own.DrainFence", imm=DRAIN_FENCE_FINALIZERS, snap=0),   # 3 (dead)
            I("trace.Exit", snap=0),                                   # 4
        ]
        snaps = [dict(word=0)]
        out = capi.trace_optimize(ins, snaps, self._pass_mask("dce"), False)
        self.assertIsNone(out["verify_before"], out["verify_before"])
        self.assertIsNone(out["verify_after"], out["verify_after"])
        fences = [
            ins for ins in out["instructions"] if ins["op"] == "own.DrainFence"
        ]
        self.assertEqual(len(fences), 2, fences)
        self.assertEqual([f["imm"] for f in fences],
                         [DRAIN_FENCE_FINALIZERS, DRAIN_FENCE_SWITCH])


if __name__ == "__main__":
    unittest.main()
