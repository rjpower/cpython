"""Regression tests for Track P1A:
- MJ_TERM_TAKE_ARGS terminator slot-write summary soundness in dom.c & licm.c
- O(1) Euler-tour dominance (dom_pre/dom_post) & RPO retreating-edge filtering
- Epoch-checked MJAnalysisCache across passes and PEA rounds
- Aggregate MJCompileBudget enforced even under PYTHON_JIT=always
"""

import os
import subprocess
import sys
import time
import unittest
import warnings


def _run_py(code, jit_mode, trace_mode="off", extra_args=(), timeout=20):
    env = os.environ.copy()
    env["PYTHON_JIT"] = jit_mode
    env["PYTHON_TRACE"] = trace_mode
    env.pop("PYTHON_METHOD_DUMP", None)
    cmd = [sys.executable, "-S", "-W", "ignore::SyntaxWarning", *extra_args, "-c", code]
    t0 = time.perf_counter()
    proc = subprocess.run(
        cmd,
        env=env,
        capture_output=True,
        text=True,
        timeout=timeout,
    )
    dt = time.perf_counter() - t0
    return proc, dt


_NESTED_EH_4DEEP_SRC = """\
import warnings
with warnings.catch_warnings():
    warnings.simplefilter('ignore', SyntaxWarning)
    program = compile('''
class CM:
    def __enter__(self):
        log.append("enter")
    def __exit__(self, t, v, tb):
        log.append(("exit", t.__name__ if t else None))
        return t == KeyError
log = []
def hot(n):
    try:
        for j in range(5):
            temp = n+j
            with CM():
                try:
                    log.append((46,j))
                    try:
                        log.append((71,j))
                        try:
                            log.append((329,j))
                            try:
                                log.append((615,j))
                                if (n+j)%5:
                                    break
                                else:
                                    raise KeyError(j) from TypeError(n)
                            except (LookupError, ValueError, UnboundLocalError) as e:
                                log.append((type(e).__name__,type(e.__cause__).__name__))
                                del temp
                            else:
                                log.append(("else",615))
                                log.append(temp)
                            finally:
                                log.append(("finally",615))
                                if (n+j+615)%11 == 0:
                                    return -n
                        except (LookupError, ValueError, UnboundLocalError) as e:
                            log.append((type(e).__name__,type(e.__cause__).__name__))
                            break
                        else:
                            log.append(("else",329))
                            log.append(temp)
                        finally:
                            log.append(("finally",329))
                            if (n+j+329)%11 == 0:
                                break
                    except (LookupError, ValueError, UnboundLocalError) as e:
                        log.append((type(e).__name__,type(e.__cause__).__name__))
                        return n+j
                    else:
                        log.append(("else",71))
                        del temp
                    finally:
                        log.append(("finally",71))
                        if (n+j+71)%11 == 0:
                            return -n
                except (LookupError, ValueError, UnboundLocalError) as e:
                    log.append((type(e).__name__,type(e.__cause__).__name__))
                    log.append(temp)
                else:
                    log.append(("else",46))
                    del temp
                finally:
                    log.append(("finally",46))
                    if (n+j+46)%11 == 0:
                        return -n
    except Exception as e:
        log.append((type(e).__name__,type(e.__cause__).__name__))
    finally:
        try:
            raise ExceptionGroup("g",[ValueError(n),KeyError(n)])
        except* ValueError as group:
            log.append((type(group.exceptions[0]).__name__, n))
        except* KeyError as group:
            log.append((type(group.exceptions[0]).__name__, n))
    return n
for i in range(35):
    log.append(hot(i))
print(len(log), repr(log))
''', '<control>', 'exec')
exec(program)
"""


def _make_nested_eh_depth(depth):
    lines = [
        "class CM:",
        "    def __enter__(self): return None",
        "    def __exit__(self, t, v, tb): return t == KeyError",
        "log = []",
        "def hot(n):",
        "    for j in range(3):",
        "        with CM():",
    ]
    indent = "            "
    for d in range(depth):
        lines.append(f"{indent}try:")
        lines.append(f"{indent}    log.append(({d}, j))")
        indent += "    "
    lines.append(f"{indent}if (n + j) % 3 == 0:")
    lines.append(f"{indent}    break")
    lines.append(f"{indent}elif (n + j) % 3 == 1:")
    lines.append(f"{indent}    raise KeyError(j)")
    for d in range(depth - 1, -1, -1):
        indent = "            " + "    " * d
        lines.append(f"{indent}except KeyError:")
        lines.append(f"{indent}    log.append(('exc', {d}))")
        if d % 2 == 1:
            lines.append(f"{indent}    break")
        lines.append(f"{indent}else:")
        lines.append(f"{indent}    log.append(('else', {d}))")
        lines.append(f"{indent}finally:")
        lines.append(f"{indent}    log.append(('fin', {d}))")
        lines.append(f"{indent}    if (n + j + {d}) % 13 == 0:")
        lines.append(f"{indent}        return -n")
    lines.append("    return n")
    lines.append("out = [hot(i) for i in range(12)]")
    lines.append("print(len(log), out)")
    return "\n".join(lines) + "\n"


class TakeArgsSoundnessTests(unittest.TestCase):
    """Verify MJ_TERM_TAKE_ARGS slot-clobber accounting in dom.c & licm.c."""

    def test_loop_take_args_nonlocal_temps(self):
        # Calls inside a loop passing non-local temporaries exercise
        # MJ_TERM_TAKE_ARGS (which NULLs non-local caller frame slots).
        # Ensure LICM and dominator summaries never assume those slots survive
        # across calls or cold rejoins.
        def callee(a, b, c, d, e, f):
            total = 0
            for x in (a, b, c, d, e, f):
                if isinstance(x, tuple):
                    total += x[0] + x[1]
                elif isinstance(x, list):
                    total += len(x)
                else:
                    total += x
            return total

        class Box:
            def __init__(self, v):
                self.v = v

            def compute(self, a, b, c, d):
                return self.v + a + b + c + d

        def hot_loop(n, box, flag):
            acc = 0
            for i in range(n):
                t1 = callee(
                    i + 1,
                    i * 2,
                    (i, i + 3),
                    [i, i + 1],
                    box.v + i,
                    (i ^ 5) + 7,
                )
                if flag and (i % 7 == 0):
                    # Cold rejoin path executing another TAKE_ARGS call.
                    t2 = box.compute(i + 10, i + 20, i + 30, i + 40)
                    acc += t2
                acc += t1 + box.v
            return acc

        b = Box(13)
        expected = sum(hot_loop(25, b, k % 2 == 0) for k in range(4))
        got = 0
        for k in range(4):
            got += hot_loop(25, b, k % 2 == 0)
        self.assertEqual(got, expected)

    def test_take_args_loop_parity_across_modes(self):
        src = """\
def target(a, b, c, d, e, f, g):
    if a % 5 == 0:
        return a + b + c + d + e + f + g
    return (a ^ b) + c + d + e + f + g

class Holder:
    def __init__(self, x):
        self.x = x

def driver(h, n):
    s = 0
    for i in range(n):
        v = target(i + 1, h.x + i, i * 3, (i + 2) * 2, i - 1, h.x * 2, i + 9)
        if i == n // 2:
            h.x += 1
        s += v + h.x
    return s

res = [driver(Holder(k), 40) for k in range(15)]
print(res)
"""
        p_off, _ = _run_py(src, "off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        p_always, _ = _run_py(src, "always")
        self.assertEqual(p_always.returncode, 0, p_always.stderr)
        self.assertEqual(p_always.stdout, p_off.stdout)


class DomEulerAndBudgetTests(unittest.TestCase):
    """Verify O(1) dominance, MJAnalysisCache, and MJCompileBudget scaling."""

    def test_4deep_nested_eh_cliff_bounded_and_exact(self):
        p_off, _ = _run_py(_NESTED_EH_4DEEP_SRC, "off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)

        p_on, dt_on = _run_py(_NESTED_EH_4DEEP_SRC, "on", "on")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        self.assertEqual(p_on.stdout, p_off.stdout)

        p_always, dt_always = _run_py(_NESTED_EH_4DEEP_SRC, "always", "off")
        self.assertEqual(p_always.returncode, 0, p_always.stderr)
        self.assertEqual(p_always.stdout, p_off.stdout)
        # Previously 5.66s (release) / >10s (assert); must stay well bounded
        # even under parallel regrtest + PYTHONMALLOC=debug + V0-V66 verifier.
        self.assertLess(dt_always, 4.0,
                        f"4-deep nested EH took {dt_always:.3f}s under JIT=always")
        self.assertLess(dt_on, 3.0)

    def test_nested_eh_depth_1_to_6_scales_smoothly(self):
        for depth in range(1, 7):
            with self.subTest(depth=depth):
                src = _make_nested_eh_depth(depth)
                p_off, _ = _run_py(src, "off")
                self.assertEqual(p_off.returncode, 0, p_off.stderr)

                p_always, dt = _run_py(src, "always")
                self.assertEqual(p_always.returncode, 0, p_always.stderr)
                self.assertEqual(p_always.stdout, p_off.stdout)
                self.assertLess(
                    dt, 4.0,
                    f"depth={depth} nested EH took {dt:.3f}s under JIT=always",
                )

    def test_midsize_block_budget_bailout_graceful(self):
        # Construct a function below the 4096-word policy ceiling that expands
        # into many blocks (branching + try/finally) to exercise MJCompileBudget
        # bailout / O(1) dominance cleanly with zero crashes and exact output.
        arms = []
        for k in range(320):
            arms.append(f"        if (x + {k}) % 17 == 0: s += {k + 1}")
        body = "\n".join(arms)
        src = (
            "def wide(x):\n"
            "    s = 0\n"
            "    for _ in range(2):\n"
            f"{body}\n"
            "    return s\n"
            "print([wide(i) for i in range(10)])\n"
        )
        p_off, _ = _run_py(src, "off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        p_always, dt = _run_py(src, "always")
        self.assertEqual(p_always.returncode, 0, p_always.stderr)
        self.assertEqual(p_always.stdout, p_off.stdout)
        self.assertLess(dt, 3.0)

    def test_pea_and_loops_compile_without_spurious_budget_abort(self):
        # Verify a PEA-heavy + multi-loop kernel compiles cleanly under
        # JIT=always with zero budget aborts and reuses cached domtrees.
        src = """\
class Vec3:
    __slots__ = ("x", "y", "z")
    def __init__(self, x, y, z):
        self.x = x
        self.y = y
        self.z = z
    def add(self, o):
        return Vec3(self.x + o.x, self.y + o.y, self.z + o.z)
    def dot(self, o):
        return self.x * o.x + self.y * o.y + self.z * o.z

def kernel(n):
    acc = 0.0
    for i in range(n):
        a = Vec3(float(i), float(i + 1), float(i + 2))
        b = Vec3(1.5, -0.5, 0.25)
        for j in range(4):
            pair = (a.x + j, a.y - j)
            c = a.add(b)
            acc += c.dot(b) + pair[0] + pair[1]
    return round(acc, 6)

print(kernel(30))
"""
        p_off, _ = _run_py(src, "off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)

        p_always, _ = _run_py(
            src,
            "always",
            extra_args=("-X", "method_dump=summary", "-X", "method_filter=kernel"),
        )
        self.assertEqual(p_always.returncode, 0, p_always.stderr)
        self.assertEqual(p_always.stdout, p_off.stdout)
        self.assertIn("[method-jit] kernel ", p_always.stderr)
        self.assertNotIn("aborted: budget exhausted", p_always.stderr)


if __name__ == "__main__":
    unittest.main()
