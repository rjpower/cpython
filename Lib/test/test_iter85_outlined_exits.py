"""Tests for outlined empty terminal exits (MJExitTable), pruned cold external
entries, and shared process-wide cold trampolines / per-register cold closes."""

import collections
import gc
import sys
import textwrap
import unittest
from test.support import script_helper


def _run_py(code, **env_overrides):
    env = {"PYTHON_TRACE": "off"}
    env.update(env_overrides)
    res = script_helper.assert_python_ok("-c", textwrap.dedent(code), **env)
    return res.out.decode("utf-8", errors="replace"), res.err.decode("utf-8", errors="replace")


class TestOutlinedExits(unittest.TestCase):
    def test_cfg_dump_prints_outlined_exits_and_annotations_valid(self):
        out, err = _run_py("""
            import _testinternalcapi as t

            def branch_and_guard(x, y, flag):
                if flag:
                    a = x + y
                else:
                    a = x - y
                return a * 2

            for i in range(40):
                assert branch_and_guard(i, 3, i & 1) == ((i + 3) if (i & 1) else (i - 3)) * 2

            ann = t.jit_unit_annotations(branch_and_guard.__code__)
            assert ann is not None
            assert ann["hot_bytes"] > 0
            assert ann["cold_bytes"] > 0
            blks = ann["blocks"]
            assert len(blks) > 0
            assert any(not b["is_cold"] for b in blks)
            print("OK")
        """, PYTHON_JIT="always", PYTHON_JIT_ANNOTATE="1",
             PYTHON_METHOD_DUMP="cfg", PYTHON_METHOD_FILTER="branch_and_guard")
        self.assertIn("OK", out)
        self.assertRegex(err, r"E\d+\((interp|miss|raise|redirect)")

    def test_dead_local_liveness_across_outlined_exit_gap(self):
        """Regression: outlined exit_interpret successors must mark all frame
        slots live-out so dead-local moves never zero locals needed after an
        unlowered gap."""
        out, _ = _run_py("""
            def gap_preserve(a, b, c):
                big1 = [a, b, c, a, b, c, a, b, c, a, b, c, a, b, c, a, b, c]
                big2 = [c, b, a, c, b, a, c, b, a, c, b, a, c, b, a, c, b, a]
                return big1[0] + big2[0] + len(big1) + len(big2)

            for i in range(30):
                assert gap_preserve(i, i + 1, i + 2) == i + (i + 2) + 36
            print("OK")
        """, PYTHON_JIT="always")
        self.assertIn("OK", out)

    def test_pea_and_scalar_compare_with_outlined_raise_exits(self):
        """PEA tuple/list/instance sinking and scalar-compare lowering must
        preserve full optimization when OOM/error blocks are outlined."""
        out, _ = _run_py("""
            class Pt:
                __slots__ = ("x", "y")
                def __init__(self, x, y):
                    self.x = x
                    self.y = y

            def dot_and_cmp(n):
                acc = 0.0
                for i in range(n):
                    p = Pt(float(i), float(i + 1))
                    pair = (p.x, p.y)
                    if pair[0] < pair[1]:
                        acc += pair[0] + pair[1]
                return acc

            got = dot_and_cmp(60)
            expected = sum(float(2 * i + 1) for i in range(60))
            assert got == expected, (got, expected)
            print("OK")
        """, PYTHON_JIT="always")
        self.assertIn("OK", out)

    def test_outlined_raise_and_exception_handlers(self):
        """Outlined exit_raise stubs must preserve exact exception handler
        dispatch and tracebacks across both fast_entry and non-fast_entry."""
        out, _ = _run_py("""
            def raiser_fast(x, y):
                try:
                    return x // y
                except ZeroDivisionError:
                    return -1

            def raiser_varargs(*args):
                s = 0
                for a in args:
                    try:
                        s += 10 // a
                    except ZeroDivisionError:
                        s -= 100
                return s

            for i in range(30):
                assert raiser_fast(10, 2 if (i % 5) else 0) == (5 if (i % 5) else -1)
                assert raiser_varargs(2, 0, 5) == 5 - 100 + 2
            print("OK")
        """, PYTHON_JIT="always")
        self.assertIn("OK", out)


class TestPrunedColdEntriesAndDiversion(unittest.TestCase):
    def test_monitoring_and_settrace_diversion_on_pruned_entries(self):
        """Diverting a unit with pruned cold external entries must safely
        divert both compiled entries and direct _PyEval_JitInterpret entries."""
        out, _ = _run_py("""
            import sys

            def compute(n):
                total = 0
                for i in range(n):
                    if i & 1:
                        total += i * 3
                    else:
                        total += i + 1
                return total

            expected = compute(20)
            assert expected == sum((i * 3 if (i & 1) else i + 1) for i in range(20))

            # Enable sys.monitoring LINE events on already-compiled code
            tool = sys.monitoring.DEBUGGER_ID
            lines = []
            sys.monitoring.use_tool_id(tool, "test_iter85")
            try:
                sys.monitoring.register_callback(
                    tool, sys.monitoring.events.LINE,
                    lambda code, line: lines.append(line))
                sys.monitoring.set_local_events(
                    tool, compute.__code__, sys.monitoring.events.LINE)
                assert compute(10) == sum((i * 3 if (i & 1) else i + 1) for i in range(10))
                assert len(lines) > 10
            finally:
                sys.monitoring.set_local_events(tool, compute.__code__, 0)
                sys.monitoring.free_tool_id(tool)

            # Also exercise sys.settrace diversion
            traced = []
            def tracer(frame, event, arg):
                if frame.f_code is compute.__code__ and event == "line":
                    traced.append(frame.f_lineno)
                return tracer
            sys.settrace(tracer)
            try:
                assert compute(8) == sum((i * 3 if (i & 1) else i + 1) for i in range(8))
            finally:
                sys.settrace(None)
            assert len(traced) > 5
            print("OK")
        """, PYTHON_JIT="always")
        self.assertIn("OK", out)

    def test_generator_property_and_jump_warm_gap_reentry(self):
        """Verify external entries survive for generators (Yield/Send/ForIter),
        @property frame switches, and Jump.Warm OSR reentry with loop gaps."""
        out, _ = _run_py("""
            import collections

            class Box:
                def __init__(self, v):
                    self._v = v
                @property
                def val(self):
                    return self._v + 1

            def gen(n):
                for i in range(n):
                    got = yield i * 2
                    if got is not None:
                        yield got + 100

            def loop_with_gap(n):
                s = 0
                for i in range(n):
                    # 18-element list forces an unlowered gap inside a Jump.Warm loop
                    big = [i, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17]
                    s += big[0] + len(big)
                return s

            def use_property_and_gen(boxes):
                acc = 0
                for b in boxes:
                    acc += b.val
                g = gen(4)
                acc += next(g)
                acc += g.send(5)
                acc += sum(g)
                return acc

            NT = collections.namedtuple("NT", "a b c")
            assert NT(1, 2, 3) == (1, 2, 3)
            boxes = [Box(i) for i in range(10)]
            for _ in range(15):
                assert use_property_and_gen(boxes) == sum(i + 1 for i in range(10)) + 0 + 105 + 2 + 4 + 6
                assert loop_with_gap(25) == sum(i + 18 for i in range(25))
            print("OK")
        """, PYTHON_JIT="always")
        self.assertIn("OK", out)


class TestSharedColdTrampolinesAndCloses(unittest.TestCase):
    def test_per_reg_cold_closes_finalizers_and_fast_call_bails(self):
        """Exercise per-register shared cold-close thunks (with & without IP
        publish), shared drain trampolines (npinned == 0 and > 0), unicode
        freelist closes, and fast_call bailouts across all MJ_BAIL_* kinds."""
        out, _ = _run_py("""
            destroyed = []

            class Tracked:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    destroyed.append(self.tag)

            def many_regs_closes(a, b, c, d, e, f, n):
                # Force many live registers + temporary closes (Tracked & str)
                acc = 0
                for i in range(n):
                    t1 = Tracked(i)
                    t2 = Tracked(i + 1000)
                    s1 = f"k{i}"
                    s2 = f"v{a}{b}{c}"
                    acc += len(s1) + len(s2) + d + e + f
                    del t1, t2
                return acc

            def callee_bail(x, mode):
                if mode == 0:
                    return x + 1
                if mode == 1:
                    raise ValueError("boom")
                # Trigger type miss / interpret bail in fast_call callee
                return x + "!"

            def caller_fast(n):
                out = []
                for i in range(n):
                    try:
                        if i == n - 2:
                            out.append(callee_bail("hi", 2))
                        elif i == n - 1:
                            out.append(callee_bail(i, 1))
                        else:
                            out.append(callee_bail(i, 0))
                    except ValueError:
                        out.append("caught")
                return out

            r = many_regs_closes(1, 2, 3, 4, 5, 6, 20)
            assert r > 0
            assert len(destroyed) == 40, len(destroyed)

            res = caller_fast(25)
            assert res[-2:] == ["hi!", "caught"]
            assert res[0] == 1 and res[22] == 23
            print("OK")
        """, PYTHON_JIT="always")
        self.assertIn("OK", out)


if __name__ == "__main__":
    unittest.main()
