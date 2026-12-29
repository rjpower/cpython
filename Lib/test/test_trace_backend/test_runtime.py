import unittest
from test.test_trace_backend._support import *
from test.test_trace_backend._support import _has_c_backtrace



class PerfMapTests(unittest.TestCase):
    @unittest.skipUnless(sys.platform.startswith("linux"), "perf maps are Linux files")
    def test_perf_map_lists_the_trace(self):
        code = textwrap.dedent("""
            import os, _testinternalcapi as c
            def I(op, *args, **kw):
                return dict(op=op, args=args, **kw)
            def f():
                pass
            ins = [I("core.Frame"), I("trace.Exit", snap=0)]
            t = c.trace_compile(ins, [dict(word=0)], f.__code__, 0)
            path = f"/tmp/perf-{os.getpid()}.map"
            with open(path) as fp:
                names = [line.split(" ", 2)[2].strip() for line in fp]
            os.unlink(path)
            print(any(n.startswith("py::trace:f:") for n in names))
        """)
        _, out, _ = script_helper.assert_python_ok("-X", "perf", "-c", code)
        self.assertEqual(out.decode().strip(), "True")



@unittest.skipUnless(_has_c_backtrace(), "requires execinfo.h backtrace()")
class UnwindTests(unittest.TestCase):
    def _assert_unwinds_to_main(self, err):
        lines = err.decode().splitlines()
        if sys.platform == "darwin":
            # Darwin's backtrace() walks the FP chain through _sigtramp, which
            # records the faulting frame's LR (trace_kernel_run) rather than
            # the faulting leaf PC ('<unknown>').
            anchor = [k for k, line in enumerate(lines) if "trace_kernel_run" in line]
            self.assertTrue(anchor, err)
            self.assertTrue(any("_sigtramp" in line for line in lines[:anchor[0]]),
                            err)
        else:
            anchor = [k for k, line in enumerate(lines) if "'<unknown>'" in line]
            self.assertTrue(anchor, err)
        self.assertTrue(any("Py_BytesMain" in line for line in lines[anchor[0] + 1:]),
                        err)

    def test_fault_unwinds_through_the_trace(self):
        """faulthandler's C stack trace goes from a fault inside a trace,
        through the trace's frame, down to the program's entry"""
        code = textwrap.dedent("""
            import faulthandler, _testinternalcapi as c
            faulthandler.enable()
            def I(op, *args, **kw):
                return dict(op=op, args=args, **kw)
            ins = [I("trace.Arg", imm=0, rep="ptr"),
                   I("obj.LoadField", 0, field="Object.type"),
                   I("trace.Result", 1, imm=0),
                   I("trace.Return")]
            t = c.trace_compile(ins, [])
            c.trace_kernel_run(t, [8])
        """)
        with support.SuppressCrashReport():
            _, _, err = script_helper.assert_python_failure("-c", code)
        self._assert_unwinds_to_main(err)

    def test_fault_unwinds_through_large_probed_frames(self):
        """faulthandler unwinds cleanly through both unrolled (>4 KiB) and
        looped (>16 KiB) stack-probed trace frames."""
        for nslots in (6, 24):
            with self.subTest(nslots=nslots):
                code = textwrap.dedent(f"""
                    import faulthandler, _testinternalcapi as c
                    faulthandler.enable()
                    def I(op, *args, **kw):
                        return dict(op=op, args=args, **kw)
                    ins = [I("trace.Arg", imm=0, rep="ptr")]
                    ins += [I("core.Slot", imm=1024, rep="ptr") for _ in range({nslots})]
                    ins += [I("obj.LoadField", 0, field="Object.type"),
                            I("trace.Result", len(ins), imm=0),
                            I("trace.Return")]
                    t = c.trace_compile(ins, [])
                    c.trace_kernel_run(t, [8])
                """)
                with support.SuppressCrashReport():
                    _, _, err = script_helper.assert_python_failure("-c", code)
                self._assert_unwinds_to_main(err)



class GlobalReadTests(unittest.TestCase):
    """A traced module-global read in nested loops, in a trace with enough
    live values that the keys' index width spills: the read computes
    1 << index_bytes, and the shift once read a neighbouring entry"""

    def test_global_read_in_nested_loops(self):
        code = textwrap.dedent("""
            import enum, types

            class Code(enum.IntEnum):
                A = 1
                CASES = 3

            ns = types.ModuleType("ns")
            ns.Code = Code

            class Op:
                def __init__(self, code):
                    self.code = code

            class Block:
                def __init__(self, ops):
                    self.ops = ops

            for i in range(20):
                globals()["Extra%d" % i] = type("Extra%d" % i, (), {})

            def run(blocks):
                cases = 0
                for b in blocks:
                    for op in b.ops:
                        if op.code is ns.Code.CASES:
                            cases += 1
                return cases

            blocks = [Block([Op(Code.A), Op(Code.CASES)] * 12) for _ in range(6)]
            for _ in range(5):
                assert run(blocks) == 6 * 12
        """)
        for jit in ("on", "always"):
            with self.subTest(jit=jit):
                script_helper.assert_python_ok(
                    "-c", code, PYTHON_JIT=jit, PYTHON_TRACE="always")

    def test_direct_method_exit_stub_nan_finalizers_and_sides(self):
        # Exercise direct Trace->Method loop-exit stubs across repeated normal
        # loop exits (past side blacklisting and thrash window boundaries),
        # NaN double home boxing on exit, pending __del__ finalizers on exit,
        # and hot side-trace linking.
        code = textwrap.dedent("""
            import math

            def scan_until_quote(s):
                i = 0
                n = len(s)
                while i < n:
                    c = s[i]
                    if c == '"':
                        return i
                    i += 1
                return -1

            def float_exit(n, make_nan):
                acc = 0.0
                inf = float("inf")
                for i in range(n):
                    acc += 1.5
                    if make_nan and i == n - 1:
                        acc = (acc + inf) - inf
                return acc

            finalized = []
            class FinalizeMe:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    finalized.append(self.tag)

            def loop_with_finalizer(n, trigger):
                x = None
                for i in range(n):
                    if trigger and i == n - 1:
                        x = FinalizeMe(i)
                        x = None
                return x

            def hot_side_branch(n):
                s = 0
                for i in range(n):
                    if i & 1:
                        s += 3
                    else:
                        s += 1
                return s

            # Repeated loop exits crossing >500 exits (past side blacklisting &
            # 256-exit thrash window)
            sample = "abcdefghij" * 4 + '"tail'
            for _ in range(600):
                assert scan_until_quote(sample) == 40

            # Float normal + NaN exit boxing through direct method-exit stub
            for _ in range(400):
                assert float_exit(20, False) == 30.0
            for _ in range(20):
                assert math.isnan(float_exit(20, True))

            # Finalizer queue check on direct method-exit stub
            for _ in range(400):
                assert loop_with_finalizer(15, False) is None
            assert finalized == []
            for _ in range(5):
                assert loop_with_finalizer(15, True) is None
            assert len(finalized) == 5

            # Side-trace linking still produces exact results
            for _ in range(200):
                assert hot_side_branch(100) == 200
        """)
        for jit in ("on", "always"):
            with self.subTest(jit=jit):
                script_helper.assert_python_ok(
                    "-c", code, PYTHON_JIT=jit, PYTHON_TRACE="on")


class StressExitForceTests(unittest.TestCase):
    """Verify stress modes (exits/deopt) actually force non-loop exits."""

    def test_stress_modes_force_exits(self):
        code = textwrap.dedent("""
            import _testinternalcapi as c, test.test_trace_backend as m
            seen = set()
            for n in range(2, 40):
                ins, snaps, head, jump = m.loop_trace([])
                t = c.trace_compile(ins, snaps, m.h.__code__, head)
                for _ in range(3):
                    assert c.trace_run(t, m.h, jump, (n, None, 1.0))[0] == (n, None)
                exits = c.trace_code_info(t)["exits"]
                seen.update(k for k, v in enumerate(exits) if v)
            print(c.trace_stress_mode(), sorted(seen))
        """)
        for mode in ("exits", "deopt"):
            with self.subTest(mode=mode):
                _, out, _ = script_helper.assert_python_ok(
                    "-c", code, PYTHON_TRACE=mode)
                name, seen = out.decode().split(" ", 1)
                self.assertEqual(name, mode)
                self.assertNotEqual(eval(seen), [1])


if __name__ == "__main__":
    unittest.main()
