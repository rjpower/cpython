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
import sys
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
        for name, op in (("floor", "math.FloorDouble"), ("ceil", "math.CeilDouble")):
            with self.subTest(name=name):
                lines = loop_lines(child(LOOP_SOURCE.format(
                    prelude=f"from math import {name}",
                    body=f"{name}(y) * 0.5",
                )))
                self.assertEqual(calls_of(lines), [])
                all_ops = [ins.split(" = ")[-1].split(" ")[0]
                           for _, body in lines for ins in body]
                self.assertIn(op, all_ops)
        with self.subTest(name="fabs"):
            self.assertEqual(loop_ops("from math import fabs", "fabs(y - x)"), [])
        with self.subTest(name="isfinite"):
            self.assertEqual(loop_ops("from math import isfinite", "1.5 if isfinite(y) else 0.5"),
                             ["math.IsFiniteDouble"])


class ListAppendBindingTests(unittest.TestCase):
    ITEMS = (None, 0, -1, 1.5, "s", b"b", [1], (1,), object(), 2**80, True)

    def test_appends_to_exact_lists(self):
        # sizes on both sides of the capacity that growth steps through
        for n in (0, 1, 3, 4, 5, 8, 9, 16, 17, 100):
            for x in self.ITEMS:
                with self.subTest(n=n, x=x):
                    got, want = list(range(n)), list(range(n))
                    want.append(x)
                    self.assertEqual(_testinternalcapi.call_binding("append", got, x),
                                     (0, None))
                    self.assertEqual(got, want)

    def test_growth_keeps_the_list_whole(self):
        lst = []
        for i in range(1000):
            self.assertEqual(_testinternalcapi.call_binding("append", lst, i), (0, None))
        self.assertEqual(lst, list(range(1000)))

    def test_the_list_owns_the_item(self):
        item = object()
        before = sys.getrefcount(item)
        lst = []
        _testinternalcapi.call_binding("append", lst, item)
        self.assertEqual(sys.getrefcount(item), before + 1)
        del lst
        self.assertEqual(sys.getrefcount(item), before)

    def test_other_receivers_are_the_generic_calls(self):
        class L(list):
            def append(self, x):
                raise AssertionError

        for receiver in (L(), (), {}, "s", 1, None):
            with self.subTest(receiver=receiver):
                self.assertEqual(_testinternalcapi.call_binding("append", receiver, 1),
                                 (1, None))
        self.assertEqual(list.append(L(), 1), None)


LIST_PROGRAM = """
class L(list):
    pass

class Q(list):
    def append(self, x):
        list.append(self, (x,))

def fill(lst, items):
    for x in items:
        lst.append(x)
    return lst

def program():
    out = []
    for lst in ([], [0], list(range(4)), L(), Q()):
        out.append(fill(lst, [1, 2.5, "a", None, [3], 2**70] * 25))
    # the list that is its own item, and one that grows under iteration
    me = []
    me.append(me)
    out.append(repr(me))
    seen = [0]
    for x in seen:
        if len(seen) < 300:
            seen.append(x + 1)
    out.append(len(seen))
    # a failure of the generic call is the call's, with the list as it was
    out.append(call_error())
    # sort's mutation check sees an append
    try:
        s = [3, 1, 2]
        s.sort(key=lambda v: (s.append(v), v)[1])
    except ValueError as e:
        out.append(str(e))
    return out

def call_error():
    try:
        list.append([], 1, 2)
    except TypeError as e:
        return type(e).__name__
    return None

print(repr(program()))
"""


class ListAppendModeTests(unittest.TestCase):
    def test_every_mode_gives_the_same_results(self):
        same_in_every_mode(self, LIST_PROGRAM)


APPEND_LOOP = """
def loop(n):
    out = []
    for i in range(n):
        out.append({item})
    return out

loop(100)
print(repr(t.trace_compile_last()["trace"]))
"""


@JIT
class ListAppendTraceTests(unittest.TestCase):
    def dump(self, item):
        return child(APPEND_LOOP.format(item=item))

    def test_append_loop_has_no_call(self):
        for item in ("i * 3", "i * 0.5", "None", "i"):
            with self.subTest(item=item):
                dump = self.dump(item)
                lines = loop_lines(dump)
                # the guarded inline append: the room test, the store and the new size
                text = "\n".join(ins for _, body in lines for ins in body)
                self.assertIn("list.PlaceItem", text)
                self.assertIn("obj.StoreField List.size", text)
                self.assertIn("arith.Lt", text)
                self.assertEqual(calls_of(lines), [])
                self.assertNotIn("list.Reserve", text)


ENUMERATE_PROGRAM = """
class L(list):
    pass

def walk(it):
    out = []
    for i, x in it:
        out.append((i, x))
    return out

def program():
    out = []
    data = [3, 1.5, "a", None, [2], 2**70]
    out.append(walk(enumerate(data * 20)))
    out.append(walk(enumerate(L(data * 20))))
    out.append(walk(enumerate(iter(data * 20))))
    out.append(walk(enumerate(tuple(data * 20))))
    out.append(walk(enumerate(range(50))))
    out.append(walk(enumerate(x for x in data)))
    out.append(walk(enumerate(data * 20, 2**49)))
    out.append(walk(enumerate(data * 20, 2**50 - 3)))
    out.append(walk(enumerate(data * 20, 2**62)))
    out.append(walk(enumerate(data * 20, -7)))
    # The pair, kept
    out.append([p for p in enumerate(data * 20)])
    # The enumerate's own step between the loop's
    e = enumerate(data * 20)
    seen = []
    for i, x in e:
        seen.append((i, x))
        if i % 7 == 0:
            seen.append(next(e, None))
    out.append(seen)
    # A list that grows and shrinks under iteration
    grow = [0]
    for i, x in enumerate(grow):
        if len(grow) < 300:
            grow.append(x + 1)
    out.append((len(grow), i))
    shrink = list(range(200))
    seen = []
    for i, x in enumerate(shrink):
        seen.append(x)
        shrink.pop()
    out.append(seen)
    # An exhausted list iterator, and an enumerate of it
    it = iter([1, 2])
    list(it)
    out.append(walk(enumerate(it)))
    # The items are closed once
    class Counted:
        n = 0
        def __del__(self):
            Counted.n += 1
    for i, x in enumerate([Counted() for _ in range(60)]):
        pass
    out.append(Counted.n)
    return out

print(repr(program()))
"""


class EnumerateModeTests(unittest.TestCase):
    def test_every_mode_gives_the_same_results(self):
        same_in_every_mode(self, ENUMERATE_PROGRAM)


ENUMERATE_LOOP = """
def loop(xs):
    s = 0
    for i, x in enumerate(xs):
        s += i * x
    return s

# The word has adapted to ForIter.Slot when the loop is recorded
t.trace_configure(30)
print(repr(probe(loop, list(range(100)))["trace"]))
"""


@JIT
class EnumerateTraceTests(unittest.TestCase):
    def test_enumerate_loop_builds_no_pair_and_calls_no_step(self):
        lines = loop_lines(child(ENUMERATE_LOOP))
        text = "\n".join(ins for _, body in lines for ins in body)
        self.assertIn("Enumerate.index", text)
        self.assertIn("ListIter.index", text)
        for absent in ("obj.AllocTuple", "Tuple.items", "obj.SlotStep", "own.Close"):
            self.assertNotIn(absent, text)
        self.assertEqual(calls_of(lines), [])


STEP_LOOPS = {
    "range": ("for i in range(n):", "ForIter.Range"),
    "list": ("for i in list(range(n)):", "ForIter.List"),
}

STEP_LOOP = """
def loop(n):
    s = 0
    %s
        s += i
    return s

loop(100)
print(repr(t.trace_compile_last()["trace"]))
"""


@JIT
class StepTraceTests(unittest.TestCase):
    def test_range_and_list_steps_are_in_line(self):
        for name, (header, arm) in STEP_LOOPS.items():
            with self.subTest(name=name):
                dump = child(STEP_LOOP % header)
                lines = loop_lines(dump)
                self.assertIn(arm, "\n".join(head for head, _ in lines))
                self.assertEqual(calls_of(lines), [])


if __name__ == "__main__":
    unittest.main()
