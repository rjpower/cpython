"""Wave 1B regression tests for strong value types in Method-JIT:
- JitSlot & saturating MJSlotSet across high-slot (>64 and >128) loops in
  dom.c, licm.c, and effects.c;
- Strong MJViterRole across enumerate, zip2, adjacent-zip, and slice virtual
  iterators with early exits, exceptions, and bailout materialization;
- JitConvergence fixed-point solvers across cyclic dominator trees, backward
  frame-local liveness, and template-slot liveness in codegen.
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
class TestIter67bWave1StrongTypes(unittest.TestCase):

    def test_high_slot_loops_64_to_128_and_saturation(self):
        """Exercise MJSlotSet exact hi-word (64..127) and >=128 saturation."""
        src = textwrap.dedent("""\
            def make_high_slot_fn(nvars):
                lines = ["def f(n):"]
                for i in range(nvars):
                    lines.append(f"    v{i} = {i}")
                lines.append("    acc = 0")
                lines.append("    for k in range(n):")
                lines.append(f"        v{nvars - 1} = v{nvars - 1} + k")
                lines.append(f"        v{nvars // 2} = v{nvars // 2} + 1")
                lines.append(f"        acc += v{nvars - 1} + v{nvars // 2} + v0")
                lines.append("    return acc, v0, " + f"v{nvars // 2}, v{nvars - 1}")
                ns = {}
                exec("\\n".join(lines), ns)
                return ns["f"]

            f90 = make_high_slot_fn(90)
            f140 = make_high_slot_fn(140)
            out = []
            for _ in range(40):
                out.append(f90(12))
                out.append(f140(12))
            print(out[0], out[-1])
        """)
        _check_modes(self, src)

    def test_virtual_iterators_roles_and_exits(self):
        """Exercise strong MJViterRole across enumerate/zip/adj-zip/slice."""
        src = textwrap.dedent("""\
            def run_viters(xs, ys, stop_at):
                s1 = 0
                for i, x in enumerate(xs):
                    s1 += i * x
                    if i == stop_at:
                        break
                s2 = 0
                for a, b in zip(xs, ys):
                    s2 += a * b
                s3 = 0
                for a, b in zip(xs[:-1], xs[1:]):
                    s3 += b - a
                s4 = 0
                for x in xs[1:len(xs) - 1]:
                    s4 += x
                return s1, s2, s3, s4

            xs = list(range(1, 20))
            ys = [v * 2 for v in xs]
            res = []
            for k in range(50):
                res.append(run_viters(xs, ys, k % 15))
            # Trigger bailout on non-list iterables as well
            res.append(run_viters(tuple(xs), tuple(ys), 5))
            print(res[0], res[-2], res[-1])
        """)
        _check_modes(self, src)

    def test_cyclic_dom_and_liveness_convergence(self):
        """Exercise nested cyclic CFGs, dead-local moves, and tpl liveness."""
        src = textwrap.dedent("""\
            def cyclic_cfg(n):
                total = 0
                i = 0
                while i < n:
                    j = 0
                    box = [i]
                    while j < 4:
                        mode = (i + j) & 3
                        if mode == 0:
                            box.append(j)
                            total += len(box)
                        elif mode == 1:
                            tmp = box
                            box = [tmp[-1] + 1]
                            total += box[0]
                        elif mode == 2:
                            total += i - j
                        else:
                            if j == 3:
                                break
                            total += i + j
                        j += 1
                    i += 1
                return total

            vals = [cyclic_cfg(k % 12) for k in range(80)]
            print(vals[0], vals[11], vals[-1])
        """)
        _check_modes(self, src)


if __name__ == "__main__":
    unittest.main()
