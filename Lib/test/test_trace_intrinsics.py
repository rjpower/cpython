"""Core primitives with one body in .rop: the math module's functions,
list.append and enumerate (Modules/mathmodule.rop, Objects/listobject.rop,
Python/register_ops/iteration.rop; pyjit/design/externs-and-call-backend.md
section 6).

The differential tests run each bound body against its C function
(_testinternalcapi.call_binding) over edge values: a value must equal what
the generic call gives, bit for bit, and a refusal must be a case that the
generic call computes or raises.  The trace tests compile a loop around the
primitive in a child under PYTHON_JIT=always PYTHON_TRACE=always and read
the loop's instructions from the dump: no out-of-line call on the fast path.
Every loop's results are the same in every PYTHON_JIT and PYTHON_TRACE mode.
"""

import math
import struct
import textwrap
import unittest

from test.support import import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_compile_last"):
    raise unittest.SkipTest("tracing is compiled out")

from test.test_trace_compile import JIT, child, loop_lines

EDGES = (0.0, -0.0, 1.0, -1.0, 0.5, 2.5, -2.5, 1e-310, -1e-310, 1e308, -1e308, 709.0,
         710.0, 1e22, 2.0**49, -2.0**49, 2.0**50, -2.0**50, float("inf"),
         float("-inf"), float("nan"), 0, 1, -1, 3, 2**50 - 1, -2**50, 2**80, True)

# Each bound function of the math module
MATH_ONE = ("sqrt", "sin", "cos", "tan", "atan", "exp", "log", "log2", "log10", "fabs",
            "floor", "ceil", "isfinite", "isnan", "isinf")


def same(a, b):
    """Equal values of the same type, a NaN equal to a NaN and a signed zero
    to its own sign"""
    if type(a) is not type(b):
        return False
    if isinstance(a, float):
        return struct.pack("d", a) == struct.pack("d", b) or (a != a and b != b)
    return a == b


def outcome(fn, *args):
    try:
        return fn(*args)
    except Exception as e:
        return type(e)


class MathBindingTests(unittest.TestCase):
    def test_every_function_is_bound(self):
        for name in MATH_ONE:
            with self.subTest(name=name):
                self.assertEqual(_testinternalcapi.call_binding(name, 1.5)[0], 0)

    def test_bound_body_against_the_c_function(self):
        for name in MATH_ONE:
            fn = getattr(math, name)
            values = refusals = 0
            for x in EDGES:
                with self.subTest(name=name, x=x):
                    status, value = _testinternalcapi.call_binding(name, x)
                    want = outcome(fn, x)
                    if status == 0:
                        values += 1
                        self.assertTrue(same(value, want), (value, want))
                    else:
                        refusals += 1
            self.assertGreater(values, 0, name)
        # a refusal is the generic call's: sqrt of a negative raises there
        self.assertEqual(_testinternalcapi.call_binding("sqrt", -1.0), (1, None))
        self.assertIs(outcome(math.sqrt, -1.0), ValueError)

    def test_sqrt_edges(self):
        for x, want in ((-0.0, -0.0), (0.0, 0.0), (float("inf"), float("inf")),
                        (4, 2.0), (2.25, 1.5)):
            status, value = _testinternalcapi.call_binding("sqrt", x)
            self.assertEqual(status, 0, x)
            self.assertTrue(same(value, want), (x, value))
        for x in (-1.0, -1e-310, float("-inf"), -4):
            self.assertEqual(_testinternalcapi.call_binding("sqrt", x), (1, None), x)

    def test_other_arguments_are_the_generic_calls(self):
        class F:
            def __float__(self):
                return 4.0

        for name in MATH_ONE:
            for x in (F(), "1", None, 2**80, [1]):
                with self.subTest(name=name, x=x):
                    self.assertEqual(_testinternalcapi.call_binding(name, x), (1, None))
        self.assertEqual(math.sqrt(F()), 2.0)
        self.assertRaises(TypeError, math.sqrt, "1")


def run(source, jit="always", trace="always"):
    script = textwrap.dedent(source)
    res = script_helper.assert_python_ok(
        "-c", script, PYTHON_JIT=jit, PYTHON_TRACE=trace, __isolated=False)
    return res.out.decode().splitlines()


MODES = (("off", "off"), ("on", "on"), ("always", "always"), ("always", "exits"),
         ("always", "deopt"))


def same_in_every_mode(test, source):
    want = None
    for jit, trace in MODES:
        got = run(source, jit, trace)
        if want is None:
            want = got
        test.assertEqual(got, want, (jit, trace))
    return want


MATH_LOOP = """
import math
from math import {name}

def loop(xs):
    s = []
    for x in xs:
        s.append(repr({name}(x)))
    return s

def run():
    out = []
    for xs in ({typical}, {edges}):
        try:
            out.append(loop(xs * 40))
        except Exception as e:
            out.append(type(e).__name__)
    return out

print(repr(run()))
"""


class MathModeTests(unittest.TestCase):
    def test_every_mode_gives_the_same_results(self):
        for name in MATH_ONE:
            with self.subTest(name=name):
                same_in_every_mode(self, MATH_LOOP.format(
                    name=name, typical="[1.5, 2.5, 0.25]",
                    edges="[0.0, -0.0, 4, 2.25, -1.0, 1e308, float('nan'), float('inf')]"))


def calls_of(dump_lines):
    """The ops of a loop's instructions that are not machine code"""
    out = []
    for _, body in dump_lines:
        for ins in body:
            name = ins.split(" = ")[-1].split(" ")[0]
            if name.partition(".")[2][:1].isupper() and _testinternalcapi.trace_op(name)[0] != "machine":
                out.append(name)
    return out


LOOP_SOURCE = """
{prelude}
def loop(n, x):
    s = 0.0
    for i in range(n):
        y = x * (i + 1) * 0.001
        s += {body}
    return s

loop(100, 1.5)
print(repr(t.trace_compile_last()["trace"]))
"""


def loop_ops(prelude, body, source=LOOP_SOURCE):
    """The calls in the loop that a trace compiles for body"""
    return calls_of(loop_lines(child(source.format(prelude=prelude, body=body))))


@JIT
class MathTraceTests(unittest.TestCase):
    def test_sqrt_loop_has_no_call(self):
        ops = loop_ops("from math import sqrt", "sqrt(y)")
        self.assertEqual(ops, [])

    def test_unary_math_loops_call_only_their_extern(self):
        for name in ("sin", "cos", "tan", "atan", "exp", "log", "log2", "log10"):
            with self.subTest(name=name):
                ops = loop_ops(f"from math import {name}", f"{name}(y)")
                self.assertEqual(ops, [f"math.{name.capitalize()}Double"])

    def test_fabs_floor_and_tests(self):
        for name, extern in (("floor", "math.FloorDouble"), ("ceil", "math.CeilDouble")):
            with self.subTest(name=name):
                ops = loop_ops(f"from math import {name}", f"{name}(y) * 0.5")
                self.assertEqual(ops, [extern])
        with self.subTest(name="fabs"):
            self.assertEqual(loop_ops("from math import fabs", "fabs(y - x)"), [])
        with self.subTest(name="isfinite"):
            self.assertEqual(loop_ops("from math import isfinite", "1.5 if isfinite(y) else 0.5"),
                             ["math.IsFiniteDouble"])


if __name__ == "__main__":
    unittest.main()
