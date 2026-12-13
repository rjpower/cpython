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
                # the rejoining cold-grow inline append: ensure room, store, and new size
                text = "\n".join(ins for _, body in lines for ins in body)
                self.assertIn("obj.ListEnsureRoom", text)
                self.assertIn("obj.ListPlaceItem", text)
                self.assertIn("obj.StoreField List.size", text)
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


CHOICES_FLOOR_LOOP = """
import math
pop = "abcdefghijklmnopqrstuvwxyz"
rs = [(i * 0.037) % 1.0 for i in range(100)]
def loop(pop, rs):
    m = len(pop)
    return [pop[math.floor(r * m)] for r in rs]
out = loop(pop, rs)
assert len(out) == 100
print(repr(t.trace_compile_last()["trace"]))
"""

CHOICES_INT_LOOP = """
pop = "abcdefghijklmnopqrstuvwxyz"
rs = [(i * 0.037) % 1.0 for i in range(100)]
def loop(pop, rs):
    m = len(pop)
    return [pop[int(r * m)] for r in rs]
out = loop(pop, rs)
assert len(out) == 100
print(repr(t.trace_compile_last()["trace"]))
"""

STR_INDEX_EDGES = """
import math

def index_one(s, i):
    try:
        return ("ok", s[i])
    except Exception as e:
        return ("err", type(e).__name__)

def index_loop(s, indices):
    out = []
    for i in indices:
        out.append(index_one(s, i))
    return out

def choices_floor(pop, rs):
    m = len(pop)
    return [pop[math.floor(r * m)] for r in rs]

def choices_int(pop, rs):
    m = len(pop)
    return [pop[int(r * m)] for r in rs]

pop = "abcdefghijklmnopqrstuvwxyz"
rs = [(i * 0.037) % 1.0 for i in range(120)]
out = [choices_floor(pop, rs), choices_int(pop, rs)]

# Warm ASCII positive and negative indices, then exercise boundaries,
# empty string, non-ASCII kinds, and NaN/inf/bigint indices.
for s in ("abcdef", "", "a\\xe9b\\xff", "a\\u03b1b\\u2603", "a\\U0001f600z"):
    n = len(s)
    idxs = [0, 1, -1, -n, n - 1, n, -n - 1, 2**80, -2**80] * 12
    out.append(index_loop(s, idxs))

for bad in (float("nan"), float("inf"), float("-inf")):
    try:
        _ = pop[math.floor(bad)]
    except Exception as e:
        out.append(type(e).__name__)
    try:
        _ = pop[int(bad)]
    except Exception as e:
        out.append(type(e).__name__)

print(repr(out))
"""


@JIT
class DeclarativeStrListTests(unittest.TestCase):
    def test_choices_loops_elide_boxing_and_calls(self):
        for label, src in (("floor", CHOICES_FLOOR_LOOP), ("int", CHOICES_INT_LOOP)):
            with self.subTest(label=label):
                lines = loop_lines(child(src))
                text = "\n".join(ins for _, body in lines for ins in body)
                self.assertEqual(calls_of(lines), [])
                self.assertIn("val.ScaledIndex", text)
                self.assertIn("obj.AsciiCharAt", text)
                self.assertIn("obj.ListPlaceItem", text)
                self.assertNotIn("val.FromIntScaled", text)
                self.assertNotIn("obj.StrInBounds", text)
                self.assertNotIn("obj.ListAppend", text)

    def test_str_indexing_and_choices_edges_every_mode(self):
        same_in_every_mode(self, STR_INDEX_EDGES)


ISINSTANCE_DIRECT_LOOP = """
class Base: pass
class Sub(Base): pass
def loop(items):
    c = 0
    for x in items:
        if isinstance(x, Base):
            c += 1
    return c
assert loop([Sub()] * 100) == 100
print(repr(t.trace_compile_last()["trace"]))
"""

ISINSTANCE_ALIAS_LOOP = """
class Base: pass
class Sub(Base): pass
def loop(items, fn):
    c = 0
    for x in items:
        if fn(x, Base):
            c += 1
    return c
assert loop([Sub()] * 100, isinstance) == 100
print(repr(t.trace_compile_last()["trace"]))
"""

ISINSTANCE_EDGES = """
import abc
import builtins

class Base: pass
class Sub(Base): pass
class Other: pass

# Deep single-inheritance chain (depth > 8)
D0 = type("D0", (), {})
cur = D0
for k in range(1, 12):
    cur = type(f"D{k}", (cur,), {})
Deep = cur

# Multiple inheritance mixin (tp_mro_in_primary == 0)
class Mixin: pass
class Combined(Base, Mixin): pass

# Custom __class__ property proxy
class Proxy:
    @property
    def __class__(self):
        return Base

# ABC virtual subclass
class MyABC(metaclass=abc.ABCMeta): pass
class Virtual: pass
MyABC.register(Virtual)

# Custom metaclass __instancecheck__
class OddMeta(type):
    def __instancecheck__(cls, inst):
        return inst == "magic"

class Odd(metaclass=OddMeta): pass

def check_all(items, cls, fn=isinstance):
    return [fn(x, cls) for x in items]

def check_const_int(items):
    return [isinstance(x, int) for x in items]

def check_const_bool(items):
    return [isinstance(x, bool) for x in items]

def check_const_float(items):
    return [isinstance(x, float) for x in items]

def check_const_base(items):
    return [isinstance(x, Base) for x in items]

def check_const_tuple(items):
    return [isinstance(x, (int, str)) for x in items]

samples = [
    0, 1, -7, 2**80, True, False, 1.5, float("nan"), None,
    "abc", [1], {1: 2}, object(), Base(), Sub(), Other(),
    Deep(), Combined(), Proxy(), Virtual(), "magic",
] * 12

out = [
    check_const_int(samples),
    check_const_bool(samples),
    check_const_float(samples),
    check_const_base(samples),
    check_const_tuple(samples),
]
for cls in (int, bool, float, type(None), str, list, dict, object,
            Base, Sub, D0, Deep, Mixin, Combined, MyABC, Odd, (int, str)):
    out.append(check_all(samples, cls))
    out.append(check_all(samples, cls, isinstance))

# Mutate __bases__ after warming
class DynSub(Base): pass
def check_dyn(xs):
    return [isinstance(x, Base) for x in xs]
out.append(check_dyn([DynSub()] * 40))
DynSub.__bases__ = (Other,)
out.append(check_dyn([DynSub()] * 40))

# Monkeypatch builtins.isinstance
def check_patched(xs):
    return [isinstance(x, int) for x in xs]
out.append(check_patched([1, "a"] * 40))
orig = builtins.isinstance
try:
    builtins.isinstance = lambda obj, cls: "patched"
    out.append(check_patched([1, "a"] * 10))
finally:
    builtins.isinstance = orig
out.append(check_patched([1, "a"] * 10))

print(repr(out))
"""


ISINSTANCE_ALIAS_PRIMITIVES_LOOP = """
NONE_TYPE = type(None)
def loop(n, fn):
    c = 0
    for i in range(n):
        if fn(42, int):
            c += 1
        if fn(True, int):
            c += 1
        if fn(3.14, float):
            c += 1
        if fn(None, NONE_TYPE):
            c += 1
    return c
assert loop(100, isinstance) == 400
print(repr(t.trace_compile_last()["trace"]))
"""

ISINSTANCE_CONST_TUPLE_LOOP = """
INT_STR = (int, str)
INT_FLOAT = (int, float)
def loop(items, fn):
    c = 0
    for x in items:
        if isinstance(x, INT_STR):
            c += 1
        if fn(x, INT_FLOAT):
            c += 1
    return c
assert loop([1] * 100, isinstance) == 200
print(repr(t.trace_compile_last()["trace"]))
"""

ISINSTANCE_RUNTIME_TUPLE2_LOOP = """
class Base: pass
class Sub(Base): pass
def loop(items, pair):
    c = 0
    for x in items:
        if isinstance(x, pair):
            c += 1
    return c
assert loop([Sub()] * 100, (Base, str)) == 100
print(repr(t.trace_compile_last()["trace"]))
"""

LIST_APPEND_BOUND_CFUNC_PLACE_ITEM_LOOP = """
t.trace_configure(16)
def loop(n):
    out = []
    ap = out.append
    for i in range(n):
        ap(i)
    return len(out)
assert loop(200) == 200
print(repr(t.trace_compile_last()["trace"]))
"""

DEQUE_APPEND_GROW_LOOP = """
import collections
t.trace_configure(16)
def loop(n):
    d = collections.deque()
    ap = d.append
    for i in range(n):
        ap(i)
    return len(d)
assert loop(250) == 250
print(repr(t.trace_compile_last()["trace"]))
"""

DEQUE_AND_LIST_GROW_EDGES = """
import collections, sys

class SubList(list):
    def __init__(self):
        super().__init__()
        self.count = 0
    def append(self, x):
        self.count += 1
        super().append(x)

def program():
    sentinel = object()
    rc0 = sys.getrefcount(sentinel)

    # Exact list method + bound cfunc + listcomp growing from 0 across many doublings
    xs = []
    for i in range(260):
        xs.append(sentinel if i % 5 == 0 else i)
    ys = []
    ap = ys.append
    for i in range(260):
        ap(sentinel if i % 5 == 0 else i)
    zs = [sentinel if i % 5 == 0 else i for i in range(260)]
    assert xs == ys == zs

    # Subclass fallback
    sl = SubList()
    for i in range(40):
        sl.append(i)
    assert sl == list(range(40)) and sl.count == 40

    # Unbounded deque crossing 4+ 64-item blocks + bounded deque fallback
    d = collections.deque()
    dap = d.append
    for i in range(260):
        dap(sentinel if i % 5 == 0 else i)
    assert list(d) == xs

    bd = collections.deque(maxlen=16)
    bdap = bd.append
    for i in range(100):
        bdap(i)
    assert list(bd) == list(range(84, 100))

    expected_rc = rc0 + 4 * (260 // 5)
    assert sys.getrefcount(sentinel) == expected_rc
    xs.clear(); ys.clear(); zs.clear(); d.clear()
    assert sys.getrefcount(sentinel) == rc0
    return (len(bd), sl.count, bd[-1])
"""


@JIT
class IsInstanceIntrinsicTests(unittest.TestCase):
    def test_isinstance_direct_and_aliased_loops_have_no_call(self):
        for label, src in (("direct", ISINSTANCE_DIRECT_LOOP),
                           ("aliased", ISINSTANCE_ALIAS_LOOP)):
            with self.subTest(label=label):
                lines = loop_lines(child(src))
                text = "\n".join(ins for _, body in lines for ins in body)
                self.assertEqual(calls_of(lines), [])
                self.assertIn("Type.primary_supers", text)
                self.assertNotIn("call.Bound2", text)
                self.assertNotIn("call.CValue2", text)

    def test_isinstance_aliased_primitives_and_tuples_have_no_call(self):
        for label, src in (("alias_primitives", ISINSTANCE_ALIAS_PRIMITIVES_LOOP),
                           ("const_tuple", ISINSTANCE_CONST_TUPLE_LOOP),
                           ("runtime_tuple2", ISINSTANCE_RUNTIME_TUPLE2_LOOP)):
            with self.subTest(label=label):
                lines = loop_lines(child(src))
                text = "\n".join(ins for _, body in lines for ins in body)
                self.assertEqual(calls_of(lines), [])
                self.assertNotIn("call.Bound2", text)
                self.assertNotIn("call.CValue2", text)

    def test_list_append_bound_cfunc_uses_list_place_item(self):
        lines = loop_lines(child(LIST_APPEND_BOUND_CFUNC_PLACE_ITEM_LOOP))
        text = "\n".join(ins for _, body in lines for ins in body)
        self.assertEqual(calls_of(lines), [])
        self.assertIn("obj.ListEnsureRoom", text)
        self.assertIn("obj.ListPlaceItem", text)
        self.assertNotIn("mem.Store64", text)

    def test_deque_append_uses_cold_call_if_false(self):
        lines = loop_lines(child(DEQUE_APPEND_GROW_LOOP))
        text = "\n".join(ins for _, body in lines for ins in body)
        self.assertEqual(calls_of(lines), [])
        self.assertIn("trace.ColdCallIfFalse", text)

    def test_deque_and_list_grow_edges_every_mode(self):
        same_in_every_mode(self, DEQUE_AND_LIST_GROW_EDGES)

    def test_isinstance_edges_every_mode(self):
        same_in_every_mode(self, ISINSTANCE_EDGES)


LEN_CONTAINER_LOOP = """
def loop(xs):
    s = 0
    for x in xs:
        s += len(x)
    return s
x = {expr}
assert loop([x] * 100) == 100 * len(x)
print(repr(t.trace_compile_last()["trace"]))
"""

LEN_EDGES = """
class CustomLen:
    def __len__(self): return 42

class SubList(list):
    def __len__(self): return 123

def measure(items):
    out = []
    for x in items:
        try:
            out.append(len(x))
        except TypeError:
            out.append("TypeError")
    return out

samples = [
    [], [1, 2, 3], "", "hello", "héllo", {}, {"a": 1, "b": 2},
    (), (1, 2, 3, 4), set(), {1, 2}, frozenset((1, 2, 3)), b"abc",
    CustomLen(), SubList([1]), 42, None,
] * 12
print(repr(measure(samples)))
"""

STR_AFFIX_LOOP = """
def loop(n, s, p):
    c = 0
    for i in range(n):
        if {expr}:
            c += 1
    return c
assert loop(100, {s!r}, {p!r}) == {want}
print(repr(t.trace_compile_last()["trace"]))
"""

STR_AFFIX_EDGES = """
def run_all(strings, pats):
    out = []
    for s in strings:
        out.append(s.startswith(""))
        out.append(s.startswith("/"))
        out.append(s.startswith("http"))
        out.append(s.endswith(".py"))
        out.append(s.endswith("/"))
        for p in pats:
            out.append(s.startswith(p))
            out.append(s.endswith(p))
    return out

strings = ["", "/", "ht", "http://x.py", "ftp://a/", "héllo.py", "a" * 20] * 8
pats = ["", "/", "h", "y", "http", ".py", "é", ("xx", "http")]
print(repr(run_all(strings, pats)))
"""


@JIT
class LenAndStrAffixTraceTests(unittest.TestCase):
    def test_len_loops_inline_all_five_containers_with_zero_calls(self):
        for label, expr, expected_field in (
            ("list", "[1, 2, 3]", "List.size"),
            ("str", "'abcd'", "Unicode.length"),
            ("dict", "{'a': 1, 'b': 2}", "Dict.used"),
            ("tuple", "(1, 2, 3, 4)", "Tuple.size"),
            ("set", "{1, 2}", "Set.used"),
        ):
            with self.subTest(label=label):
                lines = loop_lines(child(LEN_CONTAINER_LOOP.format(expr=expr)))
                text = "\n".join(ins for _, body in lines for ins in body)
                self.assertEqual(calls_of(lines), [])
                self.assertIn(expected_field, text)
                self.assertNotIn("builtins.SizeOf", text)
                self.assertNotIn("val.SizeInline", text)
                self.assertNotIn("call.Bound1", text)

    def test_len_edges_every_mode(self):
        same_in_every_mode(self, LEN_EDGES)

    def test_str_affix_loops_have_zero_calls(self):
        for label, expr, s, p, want in (
            ("sw_const4", 's.startswith("http")', "http://x", "", 100),
            ("sw_const1", 's.startswith("/")', "/abc", "", 100),
            ("sw_const0", 's.startswith("")', "abc", "", 100),
            ("ew_const3", 's.endswith(".py")', "mod.py", "", 100),
            ("sw_dyn1", "s.startswith(p)", "abc", "a", 100),
            ("ew_dyn1", "s.endswith(p)", "abc", "c", 100),
        ):
            with self.subTest(label=label):
                lines = loop_lines(child(STR_AFFIX_LOOP.format(
                    expr=expr, s=s, p=p, want=want)))
                self.assertEqual(calls_of(lines), [])

    def test_str_affix_edges_every_mode(self):
        same_in_every_mode(self, STR_AFFIX_EDGES)


if __name__ == "__main__":
    unittest.main()
