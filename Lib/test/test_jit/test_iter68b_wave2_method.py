"""Wave 2B regression tests for Method-JIT invariants:
- Compact coalesced unpack runs (`mj_unpack_compact_run_impl`) draining pending
  finalizers and enforcing observer diversion at every logical word boundary;
- Unified safe leaf-type close classification (`mj_type_is_safe_leaf`) vs
  finalizer-bearing / non-leaf nodrain closes in loops, PEA, and inlining;
- Single canonical `_PyJitType_HasImmutableClass` across `isinstance`,
  `dom_facts.c`, `dom_transfer.c`, `licm.c`, and polymorphic attribute lookup.
"""

import textwrap
import unittest

from test.test_jit._support import AVAILABLE, run


MODES = (
    ("jit=on", {"PYTHON_TRACE": "off"}),
    ("jit=always", {"PYTHON_TRACE": "off"}),
    ("jit=on", {"PYTHON_TRACE": "on"}),
    ("jit=always", {"PYTHON_TRACE": "on"}),
)


def _check_modes(testcase, source):
    base = run(source, "jit=off", env={"PYTHON_TRACE": "off"}).strip()
    for xopt, env in MODES:
        with testcase.subTest(xopt=xopt, env=env):
            got = run(source, xopt, env=env).strip()
            testcase.assertEqual(got, base)
    return base


@unittest.skipUnless(AVAILABLE, "JIT not available")
class TestIter68bWave2Method(unittest.TestCase):

    def test_compact_unpack_run_word_boundary_drain_and_mutation(self):
        """Coalesced compact unpack run must drain __del__ strictly between
        logical unpack words so mutations are visible to the next word."""
        src = textwrap.dedent("""\
            import sys

            events = []

            class Displaced:
                def __init__(self, tag, next_box):
                    self.tag = tag
                    self.next_box = next_box
                def __del__(self):
                    events.append(("del", self.tag))
                    if self.next_box is not None:
                        self.next_box[0] = f"mutated-{self.tag}"

            def unpack_run(t0, t1, t2, t3, t4, t5, t6, t7, t8, t9, t10, t11, t12, t13, d1, d2):
                # Seed local destinations with finalizer-bearing objects, then
                # run 14 consecutive 10-element local unpacks to coalesce into
                # _PyMethodRuntime_UnpackCompactRun*.
                a0 = d1
                b0 = d2
                a0, a1, a2, a3, a4, a5, a6, a7, a8, a9 = t0
                b0, b1, b2, b3, b4, b5, b6, b7, b8, b9 = t1
                c0, c1, c2, c3, c4, c5, c6, c7, c8, c9 = t2
                d0, d1x, d2x, d3, d4, d5, d6, d7, d8, d9 = t3
                e0, e1, e2, e3, e4, e5, e6, e7, e8, e9 = t4
                f0, f1, f2, f3, f4, f5, f6, f7, f8, f9 = t5
                g0, g1, g2, g3, g4, g5, g6, g7, g8, g9 = t6
                h0, h1, h2, h3, h4, h5, h6, h7, h8, h9 = t7
                i0, i1, i2, i3, i4, i5, i6, i7, i8, i9 = t8
                j0, j1, j2, j3, j4, j5, j6, j7, j8, j9 = t9
                k0, k1, k2, k3, k4, k5, k6, k7, k8, k9 = t10
                l0, l1, l2, l3, l4, l5, l6, l7, l8, l9 = t11
                m0, m1, m2, m3, m4, m5, m6, m7, m8, m9 = t12
                n0, n1, n2, n3, n4, n5, n6, n7, n8, n9 = t13
                return (a0, b0, c0, n0)

            base = tuple(range(10))
            out = []
            for i in range(40):
                t1 = ["orig-t1", 1, 2, 3, 4, 5, 6, 7, 8, 9]
                t2 = ["orig-t2", 1, 2, 3, 4, 5, 6, 7, 8, 9]
                d1 = Displaced(f"a{i}", t1) if i >= 30 else i
                d2 = Displaced(f"b{i}", t2) if i >= 30 else i
                res = unpack_run(
                    base, t1, t2, base, base, base, base,
                    base, base, base, base, base, base, base,
                    d1, d2,
                )
                if i >= 30:
                    out.append(res)
            print(len(events), events[:4], out[:2], out[-1])
        """)
        _check_modes(self, src)

    def test_compact_unpack_run_mid_run_monitoring_diversion(self):
        """Enabling sys.monitoring inside a displaced __del__ during a coalesced
        unpack run must divert cleanly at the word boundary."""
        src = textwrap.dedent("""\
            import sys

            TOOL = sys.monitoring.DEBUGGER_ID
            seen_lines = []

            def on_line(code, line_no):
                if code.co_name == "run_unpacks":
                    seen_lines.append(line_no)

            class ArmMonitor:
                def __init__(self, arm):
                    self.arm = arm
                def __del__(self):
                    if self.arm:
                        sys.monitoring.use_tool_id(TOOL, "iter68b")
                        sys.monitoring.register_callback(
                            TOOL, sys.monitoring.events.LINE, on_line
                        )
                        sys.monitoring.set_events(TOOL, sys.monitoring.events.LINE)

            def run_unpacks(t0, t1, t2, t3, t4, t5, t6, t7, t8, t9, t10, t11, t12, t13, trigger):
                a0 = trigger
                a0, a1, a2, a3, a4, a5, a6, a7, a8, a9 = t0
                b0, b1, b2, b3, b4, b5, b6, b7, b8, b9 = t1
                c0, c1, c2, c3, c4, c5, c6, c7, c8, c9 = t2
                d0, d1, d2, d3, d4, d5, d6, d7, d8, d9 = t3
                e0, e1, e2, e3, e4, e5, e6, e7, e8, e9 = t4
                f0, f1, f2, f3, f4, f5, f6, f7, f8, f9 = t5
                g0, g1, g2, g3, g4, g5, g6, g7, g8, g9 = t6
                h0, h1, h2, h3, h4, h5, h6, h7, h8, h9 = t7
                i0, i1, i2, i3, i4, i5, i6, i7, i8, i9 = t8
                j0, j1, j2, j3, j4, j5, j6, j7, j8, j9 = t9
                k0, k1, k2, k3, k4, k5, k6, k7, k8, k9 = t10
                l0, l1, l2, l3, l4, l5, l6, l7, l8, l9 = t11
                m0, m1, m2, m3, m4, m5, m6, m7, m8, m9 = t12
                n0, n1, n2, n3, n4, n5, n6, n7, n8, n9 = t13
                return a0 + b0 + c0 + d0 + e0 + f0 + n0

            try:
                base = tuple(range(1, 11))
                totals = []
                for i in range(40):
                    trig = ArmMonitor(i == 35)
                    totals.append(run_unpacks(
                        base, base, base, base, base, base, base,
                        base, base, base, base, base, base, base,
                        trig,
                    ))
                print(totals[-1], len(seen_lines) > 0)
            finally:
                sys.monitoring.set_events(TOOL, 0)
                sys.monitoring.register_callback(
                    TOOL, sys.monitoring.events.LINE, None
                )
                try:
                    sys.monitoring.free_tool_id(TOOL)
                except ValueError:
                    pass
        """)
        _check_modes(self, src)

    def test_safe_leaf_closes_and_nodrain_barriers(self):
        """Exercise SAFE_DEALLOC leaf closes (str/bytes/int/float/range/iter/bool/None)
        alongside finalizer-bearing nodrain closes in loops and PEA."""
        src = textwrap.dedent("""\
            log = []

            class Fin:
                def __init__(self, tag, cell):
                    self.tag = tag
                    self.cell = cell
                def __del__(self):
                    log.append((self.tag, self.cell[0]))
                    self.cell[0] += 1

            def leaf_and_fin_loop(n):
                cell = [0]
                acc = 0
                for i in range(n):
                    # Exact mortal & immortal safe leaf types
                    s = f"s{i}"
                    b = s.encode("ascii")
                    r = range(i, i + 3)
                    ri = iter(r)
                    x = next(ri)
                    f = float(i) + 0.5
                    flag = (i & 1) == 0
                    none_v = None
                    # Tuple & list PEA + finalizer-bearing close
                    pair = (s, b)
                    holder = [Fin(i, cell), pair]
                    acc += len(pair[0]) + len(pair[1]) + x + int(f) + (1 if flag else 0)
                    if none_v is not None:
                        acc += 100
                    holder = None
                return acc, cell[0], len(log)

            res = []
            for _ in range(30):
                log.clear()
                res.append(leaf_and_fin_loop(6))
            print(res[0], res[-1])
        """)
        _check_modes(self, src)

    def test_immutable_class_isinstance_and_module_reclass(self):
        """Verify _PyJitType_HasImmutableClass handles immutable builtins,
        tuples of builtins, ModuleType subclasses, and mutable heap classes."""
        src = textwrap.dedent("""\
            import types

            class SubModA(types.ModuleType):
                tag = "A"

            class SubModB(types.ModuleType):
                tag = "B"

            class HeapA:
                def __init__(self, v):
                    self.v = v
                def get(self):
                    return self.v

            class HeapB:
                def __init__(self, v):
                    self.v = v
                def get(self):
                    return self.v * 10

            def check_builtins(x):
                a = isinstance(x, int)
                b = isinstance(x, (str, bytes, float))
                c = isinstance(x, types.ModuleType)
                return a, b, c

            def mut_reclass(obj, mutate):
                r1 = obj.get()
                if mutate:
                    obj.__class__ = HeapB
                r2 = obj.get()
                return r1, r2

            def mut_module_reclass(mod, mutate):
                t1 = mod.tag
                if mutate:
                    mod.__class__ = SubModB
                t2 = mod.tag
                return t1, t2

            out1 = []
            for i in range(40):
                out1.append(check_builtins(i))
                out1.append(check_builtins("hi"))
                out1.append(check_builtins(SubModA("m")))

            out2 = []
            for i in range(40):
                h = HeapA(3)
                out2.append(mut_reclass(h, i >= 30))

            out3 = []
            for i in range(40):
                m = SubModA("m")
                out3.append(mut_module_reclass(m, i >= 30))

            print(out1[-3:], out2[0], out2[-1], out3[0], out3[-1])
        """)
        _check_modes(self, src)


if __name__ == "__main__":
    unittest.main()
