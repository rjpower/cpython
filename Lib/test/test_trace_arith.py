"""Numeric, compare and truth operators in traces (jit.md §3, §6.10).

The int, float, compare and truth arms are .rop over machine primitives,
one statement per operator, so a trace holds the arithmetic itself rather
than a call.  Each case runs loops in a child under PYTHON_JIT=always
PYTHON_TRACE=always (test_trace_compile.child) and checks, per operator:
that the trace gives the result the operator module gives at each edge
(overflow, zero divisors, negative shifts, NaN, signed zero, boxed
operands), with the trace compiled for the fast path and with one compiled
for the edge itself; that the counts of a boxed operand balance; and that
the operator's arm holds no out-of-line call on the fast path.
"""

import ast
import textwrap
import unittest

from test.support import import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_compile_last"):
    raise unittest.SkipTest("tracing is compiled out")

from test.test_trace_compile import JIT, child, loop_lines

INT_EDGES = ("0", "1", "-1", "3", "-7", "2**50 - 1", "-2**50", "2**49", "63", "64",
             "2**80", "-2**80", "True")
# Shift counts and exponents: a large one would build an int of that many
# bits
SHIFT_COUNTS = ("0", "1", "3", "-1", "-64", "50", "63", "64", "200", "True")
FLOAT_EDGES = ("0.0", "-0.0", "1.5", "-2.5", "1e308", "-1e-310", "float('inf')",
               "float('-inf')", "float('nan')", "3", "-2**50", "2**80")
EXPONENTS = ("0.0", "-0.0", "0.5", "-1.0", "2.0", "1e308", "float('inf')",
             "float('-inf')", "float('nan')", "0", "3", "-2")

# (operator, the operator module's function, typical operands, the left
# edges, the right edges): the typical operands compile the fast path's
# trace
INT, FLOAT = ("7, 5", INT_EDGES, INT_EDGES), ("1.5, 2.25", FLOAT_EDGES, FLOAT_EDGES)
BINARY = [
    ("+", "add", *INT), ("-", "sub", *INT), ("*", "mul", *INT),
    ("//", "floordiv", *INT), ("%", "mod", *INT), ("&", "and_", *INT),
    ("|", "or_", *INT), ("^", "xor", *INT),
    ("<<", "lshift", "7, 5", INT_EDGES, SHIFT_COUNTS),
    (">>", "rshift", "7, 5", INT_EDGES, SHIFT_COUNTS),
    ("+", "add", *FLOAT), ("-", "sub", *FLOAT), ("*", "mul", *FLOAT),
    ("/", "truediv", *FLOAT), ("**", "pow", "1.5, 2.25", FLOAT_EDGES, EXPONENTS),
    ("<", "lt", *INT), ("<=", "le", *INT), ("==", "eq", *INT), ("!=", "ne", *INT),
    (">", "gt", *INT), (">=", "ge", *INT),
    ("<", "lt", *FLOAT), ("<=", "le", *FLOAT), ("==", "eq", *FLOAT), ("!=", "ne", *FLOAT),
    (">", "gt", *FLOAT), (">=", "ge", *FLOAT),
]

# The operators whose arms are machine code on the fast path; ** stays
# visible but is lowered as a call (jit.md 6.10)
MACHINE = {"+", "-", "*", "/", "//", "%", "&", "|", "^", "<<", ">>", "<", "<=", "==", "!=",
           ">", ">="}

# The child: each loop is a fresh function, so each compiles its own trace
LOOPS = """
import operator

def make(body):
    ns = {}
    exec(body, ns)
    return ns["loop"]

def outcome(fn, *args):
    try:
        return repr(fn(*args))
    except Exception as e:
        return type(e).__name__

def binary_loops(op):
    value = make(f"def loop(n, x, y):\\n r = None\\n for i in range(n):\\n"
                 f"  r = x {op} y\\n return r\\n")
    branch = make(f"def loop(n, x, y):\\n c = 0\\n for i in range(n):\\n"
                  f"  if x {op} y:\\n   c += 1\\n return c\\n")
    return value, branch

def edges(op, fn, typical, xs, ys):
    # The mismatches of op over every pair of values: the trace compiled
    # for the typical operands, and one compiled for the pair
    want_fn = getattr(operator, fn)
    bad = []
    fast_value, fast_branch = binary_loops(op)
    fast_value(30, *typical)
    fast_branch(30, *typical)
    for x in xs:
        for y in ys:
            want = outcome(want_fn, x, y)
            truth = outcome(lambda: 5 * bool(want_fn(x, y)))
            got = [outcome(fast_value, 5, x, y)]
            branch = [outcome(fast_branch, 5, x, y)]
            value, cond = binary_loops(op)
            got.append(outcome(value, 5, x, y))
            branch.append(outcome(cond, 5, x, y))
            if want != "TypeError" and any(g != want for g in got):
                bad.append((repr(x), op, repr(y), want, got))
            if want in ("True", "False") and any(b != truth for b in branch):
                bad.append((repr(x), op, repr(y), "branch " + truth, branch))
    return bad

def balance(op, typical, watched):
    # The change in watched's count after loops that take it as an operand
    value, branch = binary_loops(op)
    value(30, *typical)
    branch(30, *typical)
    before = sys.getrefcount(watched)
    for _ in range(3):
        outcome(value, 20, watched, typical[1])
        outcome(value, 20, typical[0], watched)
        outcome(branch, 20, watched, watched)
    return sys.getrefcount(watched) - before

# (name, the loop, what it gives of x)
UNARY = [
    ("neg", "def loop(n, x):\\n r = None\\n for i in range(n):\\n  r = -x\\n return r\\n",
     operator.neg),
    ("not", "def loop(n, x):\\n r = None\\n for i in range(n):\\n  r = not x\\n return r\\n",
     operator.not_),
    ("if", "def loop(n, x):\\n c = 0\\n for i in range(n):\\n  if x:\\n   c += 1\\n return c\\n",
     lambda x: 5 * bool(x)),
]

def arm_ops(fn, args, family):
    # The ops of the trace's entries whose arm is of family
    r = fn(*args)
    out = t.trace_compile_last()
    if out is None or out["trace"] is None:
        return None
    ops = []
    for line in out["trace"].splitlines():
        head, _, body = line.strip().partition(": ")
        if f" py.{family}." not in f" {head}":
            continue
        for ins in body.split("; "):
            name = ins.split(" = ")[-1].split(" ")[0]
            ops.append((name, t.trace_op(name)[0]))
    return ops
"""


def run(source):
    return child(textwrap.dedent(LOOPS) + textwrap.dedent(source))


@JIT
class EdgeTests(unittest.TestCase):
    def test_binary_and_compare_edges(self):
        got = run("print(repr([%s]))" % ", ".join(
            f"edges({op!r}, {fn!r}, ({typical}), [{', '.join(xs)}], [{', '.join(ys)}])"
            for op, fn, typical, xs, ys in BINARY))
        for (op, _, typical, _, _), bad in zip(BINARY, got):
            with self.subTest(op=op, typical=typical):
                self.assertEqual(bad, [])

    def test_unary_and_truth_edges(self):
        values = "[" + ", ".join(INT_EDGES + FLOAT_EDGES + ("None",)) + "]"
        got = run(f"""
            bad = []
            for name, src, want_fn in UNARY:
                fast = make(src)
                for typical in (7, 1.5):
                    fast(30, typical)
                for x in {values}:
                    want = outcome(want_fn, x)
                    got = [outcome(fast, 5, x), outcome(make(src), 5, x)]
                    if want != "TypeError" and any(g != want for g in got):
                        bad.append((name, repr(x), want, got))
            print(repr(bad))
        """)
        self.assertEqual(got, [])


@JIT
class BalanceTests(unittest.TestCase):
    def test_boxed_operands_balance(self):
        # A big int and a NaN are boxed: the loops take the generic arms,
        # in and out of the trace, and give back every count they take
        got = run("""
            big, nan = 2**80 + 1, float("nan")
            print(repr([(op, balance(op, typical, w))
                        for op, typical, w in [
                            ("+", (7, 5), big), ("*", (7, 5), big), ("//", (7, 5), big),
                            ("<<", (7, 5), big), ("<", (7, 5), big), ("==", (7, 5), big),
                            ("+", (1.5, 2.5), nan), ("/", (1.5, 2.5), nan),
                            ("**", (1.5, 2.5), nan), ("<", (1.5, 2.5), nan),
                            ("!=", (1.5, 2.5), nan)]]))
        """)
        for op, change in got:
            with self.subTest(op=op):
                self.assertEqual(change, 0)


@JIT
class FastPathTests(unittest.TestCase):
    def arms(self, cases):
        source = "print(repr([%s]))" % ", ".join(
            f"arm_ops(binary_loops({op!r})[{k}], (20, {typical}), {family!r})"
            for op, typical, k, family in cases)
        return run(source)

    def test_machine_operators_call_nothing(self):
        cases = []
        for op, _, typical, _, _ in BINARY:
            if op not in MACHINE:
                continue
            compare = op in ("<", "<=", "==", "!=", ">", ">=")
            family = "Compare" if compare else "Add" if op == "+" else "Binary"
            cases.append((op, typical, 0, family))
            if compare:
                cases.append((op, typical, 1, "TestBranch"))
        for (op, typical, k, family), ops in zip(cases, self.arms(cases)):
            with self.subTest(op=op, typical=typical, family=family):
                self.assertIsNotNone(ops)
                self.assertTrue(ops)
                self.assertEqual([name for name, lowering in ops if lowering != "machine"],
                                 [])

    def test_called_operators_are_visible(self):
        # ** calls its primitive, not a generic leaf
        want = {"**": "arith.FloatPower"}
        cases = [(op, typical, 0, "Binary") for op, _, typical, _, _ in BINARY
                 if op in want]
        for (op, typical, _, _), ops in zip(cases, self.arms(cases)):
            with self.subTest(op=op):
                self.assertIsNotNone(ops)
                names = [name for name, _ in ops]
                self.assertIn(want[op], names)
                self.assertEqual([n for n, lowering in ops
                                  if lowering != "machine" and n != want[op]], [])

    def test_truth_and_negation_call_nothing(self):
        # No loop around a probe: its recording would be the last log
        got = run("print(repr([%s]))" % ", ".join(
            f"arm_ops(make(UNARY[{k}][1]), (20, {x}), {family!r})"
            for k, family in enumerate(("Unary", "Truth", "BranchTruth"))
            for x in (7, 1.5)))
        for ops in got:
            with self.subTest(ops=ops):
                self.assertIsNotNone(ops)
                self.assertTrue(ops)
                self.assertEqual([name for name, lowering in ops if lowering != "machine"],
                                 [])


@JIT
class FoldTests(unittest.TestCase):
    def test_affine_step_stays_unboxed(self):
        # x = x * a + b: the sum takes the product's int or double, not its
        # word decoded again (val.IntScaled of val.FromIntScaled, val.AsDouble
        # of val.FloatWord's hit fold away within the iteration)
        got = run("""
            src = "def loop(n, x, a, b):\\n for i in range(n):\\n  x = x * a + b\\n return x\\n"
            def affine(*args):
                r = make(src)(*args)
                return r, t.trace_compile_last()["trace"]
            print(repr([affine(20, 1, 3, 1), affine(20, 1.0, 0.5, 0.25)]))
        """)
        (r_int, int_trace), (r_float, float_trace) = got
        self.assertEqual(r_int, (3**20 - 1) // 2 + 3**20)
        x = 1.0
        for _ in range(20):
            x = x * 0.5 + 0.25
        self.assertEqual(r_float, x)
        for trace, product, total in ((int_trace, "arith.MulChecked", "arith.AddChecked"),
                                      (float_trace, "arith.MulDoubles", "arith.AddDoubles")):
            with self.subTest(product=product):
                body = [ins for _, line in loop_lines(trace) for ins in line]
                made = [ins.split(" = ")[0] for ins in body if f"= {product} " in ins]
                summed = [ins for ins in body if f"= {total} " in ins]
                self.assertIn(len(made), (1, 2, 4), trace)
                self.assertEqual(len(summed), len(made), trace)
                for m, s in zip(made, summed):
                    self.assertIn(f"{total} {m},", s)


FLOAT_LOOPS = """
import sys
import _testinternalcapi as t

def lines(dump):
    out = []
    for line in dump.splitlines():
        if line.startswith(" "):
            head, _, body = line.strip().partition(": ")
            out.append((head, body.split("; ") if body else []))
    return out

def names(body):
    return [ins.split(" = ")[-1].split(" ")[0] for ins in body]

def entries(fn, args):
    # The trace's entries of fn(*args): [(header, [op names])]
    fn(*args)
    out = t.trace_compile_last()
    if out is None or out["trace"] is None:
        return None
    return [(head, names(body)) for head, body in lines(out["trace"])]

def items_add(n, xs, ys):
    s = None
    for i in range(n):
        s = xs[0] + ys[0]
    return s

def chain(n, xs, ys, c, out):
    for i in range(n):
        out[0] = xs[0] * ys[0] + c
    return out[0]

def sub(n, xs, ys):
    r = None
    for i in range(n):
        r = xs[0] - ys[0]
    return r
"""


def ops_of(entries, family):
    "The op names of the entries whose arm is of family"
    return [op for head, ops in entries if f" py.{family}." in f" {head}" for op in ops]


@JIT
class FloatPathTests(unittest.TestCase):
    """The direct float path (jit.md 6.8): per-operand float guards,
    val.AsDouble by facts, and the NaN check only where a double becomes a
    word"""

    def entries(self, call, peeled=False):
        """The loop's entries, those after its header, or with peeled the
        peeled iteration's, which checks the operands the loop then knows"""
        entries = run(textwrap.dedent(FLOAT_LOOPS) + f"print(repr(entries({call})))")
        if entries is None:
            return None
        header = max(i for i, (head, _) in enumerate(entries) if head == "entry")
        return entries[1:header] if peeled else entries[header + 1:]

    def test_one_guard_per_operand(self):
        entries = self.entries("items_add, (20, [1.5], [2.25])", peeled=True)
        self.assertIsNotNone(entries)
        ops = ops_of(entries, "Add")
        self.assertEqual(ops.count("val.BothInlineFloat"), 2, entries)
        self.assertEqual(ops.count("trace.Guard"), 2, entries)
        self.assertNotIn("val.FloatOperands", ops)

    def test_known_float_operand_has_no_guard(self):
        # The product is a known float and c a float phi: the add guards
        # nothing
        entries = self.entries("chain, (20, [1.5], [2.0], 0.25, [None])")
        self.assertIsNotNone(entries)
        add = ops_of(entries, "Add")
        self.assertNotIn("trace.Guard", add, entries)
        self.assertNotIn("val.FloatOperands", add)
        product = ops_of(entries, "Binary")
        self.assertEqual(product.count("val.BothInlineFloat"), 2, entries)
        self.assertNotIn("val.FloatOperands", product)

    def test_chain_checks_nan_once_at_its_box(self):
        entries = self.entries("chain, (20, [1.5], [2.0], 0.25, [None])")
        self.assertIsNotNone(entries)
        body = [op for _, ops in entries for op in ops]
        self.assertEqual(body.count("val.FloatWord"), 1, entries)
        self.assertEqual(ops_of(entries, "Add").count("val.FloatWord"), 1, entries)
        self.assertNotIn("val.FloatWord", ops_of(entries, "Binary"))

    def test_mixed_operands_take_their_exits(self):
        # A trace compiled for floats meets an int and a big int: a float
        # guard exits.  One compiled for an int and a float keeps the joint
        # test, which admits an int or a float, and meets floats and ints.
        # The interpreter's result comes back each time
        got = run(textwrap.dedent(FLOAT_LOOPS) + textwrap.dedent("""
            def mixed(first, then):
                f = make("def loop(n, xs, ys):\\n s = None\\n for i in range(n):\\n"
                         "  s = xs[0] + ys[0]\\n return s\\n")
                f(20, *first)
                ops = [op for _, body in lines(t.trace_compile_last()["trace"])
                       for op in names(body)]
                return f(5, *then), ops
            print(repr([mixed(([1.5], [2.25]), ([2], [2.25])),
                        mixed(([1.5], [2.25]), ([1.5], [2**80])),
                        mixed(([2], [2.25]), ([1.5], [2.25])),
                        mixed(([2], [2.25]), ([2], [3]))]))
        """))
        (a, _), (b, _), (c, c_ops), (d, _) = got
        self.assertEqual(a, 4.25)
        self.assertEqual(b, 1.5 + 2**80)
        self.assertEqual(c, 3.75)
        self.assertEqual(d, 5)
        self.assertIn("val.FloatOperands", c_ops)


@JIT
class FloatNaNTests(unittest.TestCase):
    """A NaN that a trace computes is the interpreter's NaN, boxed where it
    becomes a word"""

    SOURCE = FLOAT_LOOPS + """
import math
def describe(r):
    return (type(r).__name__, math.isnan(r), r == r, r != r, math.copysign(1.0, r))
inf = float("inf")
want_sub = describe(inf - inf)
want_chain = describe(inf * 0.0 + 1.0)
n = int(sys.argv[1])
sub(n, [1.5], [0.25])
chain(n, [1.5], [2.0], 0.25, [None])
got = []
for k in range(3):
    got.append(describe(sub(n, [inf], [inf])) == want_sub)
    got.append(describe(chain(n, [inf], [0.0], 1.0, [None])) == want_chain)
    got.append(sub(n, [2.5], [0.5]) == 2.0)
print(repr(got))
"""

    def test_nan_boxes_as_the_interpreter_does(self):
        for trace, n in (("always", 20), ("on", 2000)):
            with self.subTest(trace=trace):
                res = script_helper.assert_python_ok(
                    "-c", textwrap.dedent(self.SOURCE), str(n),
                    PYTHON_JIT="on", PYTHON_TRACE=trace, __isolated=False)
                got = ast.literal_eval(res.out.decode().splitlines()[-1])
                self.assertEqual(got, [True] * 9)

    EXIT_SOURCE = """
import gc, sys
import _testcapi

def sub(n, xs, ys):
    # r is a double home: the loop's exit restores it
    r = None
    i = 0
    try:
        while i < n:
            r = xs[0] - ys[0]
            i += 1
    except MemoryError:
        return "MemoryError"
    return r

n = int(sys.argv[1])
sub(n, [1.5], [0.25])
inf = float("inf")
xs, ys = [inf], [inf]
import math
want_sign = math.copysign(1.0, inf - inf)
r = None
for k in range(3):
    gc.collect()  # Empty the free lists.
    _testcapi.set_nomemory(0)
    try:
        r = sub(n, xs, ys)
    finally:
        _testcapi.remove_mem_hooks()
    print(repr(isinstance(r, float) and math.isnan(r) and
               math.copysign(1.0, r) == want_sign))
"""

    def test_an_exit_holding_a_nan_never_allocates(self):
        # An exit restores a NaN home infallibly: under allocation failure
        # it falls back to the immortal NaN and nothing is raised.
        import_helper.import_module("_testcapi")
        for trace, n in (("always", 20), ("on", 2000)):
            with self.subTest(trace=trace):
                res = script_helper.assert_python_ok(
                    "-c", textwrap.dedent(self.EXIT_SOURCE), str(n),
                    PYTHON_JIT="on", PYTHON_TRACE=trace, __isolated=False)
                self.assertEqual(res.out.decode().split(), ["True"] * 3)


@JIT
class InlineRoundAndIntTests(unittest.TestCase):
    """Inline math.floor / math.ceil / int(float) in Trace JIT:
    machine roundsd+cvttsd2si+int51 ops, IntToDouble folding, and edge-case exits."""

    def test_trace_emits_inline_machine_ops(self):
        import math
        got = run(textwrap.dedent(FLOAT_LOOPS) + textwrap.dedent("""
            import math
            def loop(n):
                s = 0
                for i in range(n):
                    x = i * 0.7 + 0.3
                    s += math.floor(x) + math.ceil(x) + int(x)
                return s
            res = loop(30)
            trace = t.trace_compile_last()["trace"]
            ops = [op for _, body in lines(trace) for op in names(body)]
            print(repr((res, ops)))
        """))
        res, ops = got
        expected = sum(
            math.floor(i * 0.7 + 0.3) + math.ceil(i * 0.7 + 0.3) + int(i * 0.7 + 0.3)
            for i in range(30)
        )
        self.assertEqual(res, expected)
        self.assertIn("math.FloorDouble", ops)
        self.assertIn("math.CeilDouble", ops)
        self.assertIn("arith.TruncDoubleToInt51", ops)
        self.assertNotIn("call.ClassValues", ops)
        self.assertNotIn("call.Bound1", ops)

    def test_rules_fold_round_of_int_to_double(self):
        got = run(textwrap.dedent(FLOAT_LOOPS) + textwrap.dedent("""
            import math
            def loop(n):
                s = 0
                for i in range(n):
                    d = i + 0.0
                    s += math.floor(d) + math.ceil(d) + int(d)
                return s
            res = loop(30)
            trace = t.trace_compile_last()["trace"]
            ops = [op for _, body in lines(trace) for op in names(body)]
            print(repr((res, ops)))
        """))
        res, ops = got
        self.assertEqual(res, 3 * sum(range(30)))
        self.assertNotIn("call.ClassValues", ops)
        self.assertNotIn("call.Bound1", ops)

    def test_edge_cases_and_guard_exits(self):
        script = textwrap.dedent("""
            import math

            class MyFloat(float):
                def __floor__(self): return 777
                def __ceil__(self): return 888
                def __int__(self): return 999

            class MyInt(int):
                def __floor__(self): return 111
                def __ceil__(self): return 222
                def __int__(self): return 333

            class CustomObj:
                def __floor__(self): return -42
                def __ceil__(self): return 42
                def __int__(self): return 123

            def run_floor(xs):
                out = []
                for x in xs:
                    out.append(math.floor(x))
                return out

            def run_ceil(xs):
                out = []
                for x in xs:
                    out.append(math.ceil(x))
                return out

            def run_int(xs):
                out = []
                for x in xs:
                    out.append(int(x))
                return out

            # Warm traces on normal floats
            warm = [i * 0.37 - 5.0 for i in range(50)]
            assert run_floor(warm) == [math.floor(x) for x in warm]
            assert run_ceil(warm) == [math.ceil(x) for x in warm]
            assert run_int(warm) == [math.trunc(x) for x in warm]

            b50 = 1 << 50
            edge_vals = [
                0.0, -0.0, 0.5, -0.5, 3.7, -3.7, 3.0, -3.0,
                float(b50 - 1), float(b50) - 0.5, float(b50),
                float(-b50), float(-b50) - 0.5, float(-b50) - 1.0,
                1e20, -1e20,
                42, -42, b50 - 1, -b50, b50 + 5,
                True, False,
                MyFloat(2.5), MyInt(5), CustomObj(),
            ]
            # Repeat 40x to exercise both main trace exits and side traces
            seq = edge_vals * 4
            got_f = run_floor(seq)
            got_c = run_ceil(seq)
            got_i = run_int(seq)
            expected_f = [
                0, 0, 0, -1, 3, -4, 3, -3,
                b50 - 1, b50 - 1, b50,
                -b50, -b50 - 1, -b50 - 1,
                100000000000000000000, -100000000000000000000,
                42, -42, b50 - 1, -b50, b50 + 5,
                1, 0, 777, 111, -42,
            ] * 4
            expected_c = [
                0, 0, 1, 0, 4, -3, 3, -3,
                b50 - 1, b50, b50,
                -b50, -b50, -b50 - 1,
                100000000000000000000, -100000000000000000000,
                42, -42, b50 - 1, -b50, b50 + 5,
                1, 0, 888, 222, 42,
            ] * 4
            expected_i = [
                0, 0, 0, 0, 3, -3, 3, -3,
                b50 - 1, b50 - 1, b50,
                -b50, -b50, -b50 - 1,
                100000000000000000000, -100000000000000000000,
                42, -42, b50 - 1, -b50, b50 + 5,
                1, 0, 999, 333, 123,
            ] * 4
            assert got_f == expected_f
            assert got_c == expected_c
            assert got_i == expected_i
            # bool inputs must return exact int
            assert type(got_f[21]) is int and type(got_c[21]) is int and type(got_i[21]) is int
            # int-only hot loop (hits int51 inline path in Trace JIT)
            ints = list(range(50))
            assert run_floor(ints) == ints
            assert run_ceil(ints) == ints
            assert run_int(ints) == ints
            # NaN / +/-inf raise exact errors
            for bad, exc in ((float("nan"), ValueError),
                             (float("inf"), OverflowError),
                             (float("-inf"), OverflowError)):
                for fn in (run_floor, run_ceil, run_int):
                    try:
                        fn([1.5, 2.5, bad])
                        assert False, f"{fn.__name__}({bad}) did not raise"
                    except exc:
                        pass
            print("OK")
        """)
        for trace in ("always", "on"):
            with self.subTest(trace=trace):
                res = script_helper.assert_python_ok(
                    "-c", script, PYTHON_JIT="on", PYTHON_TRACE=trace,
                    __isolated=False)
                self.assertEqual(res.out.decode().strip(), "OK")

    def test_unboxed_index_forwarding_from_floor_ceil_int(self):
        # math.floor / math.ceil / int(float) feeding sequence indexing must
        # forward the unboxed int51 via val.ScaledIndex without boxing and
        # immediately unboxing (no val.FromIntScaled -> val.IntIndex pair).
        got = run(textwrap.dedent(FLOAT_LOOPS) + textwrap.dedent("""
            import math
            def index_loop(pop, n):
                s = 0
                k = len(pop)
                for i in range(n):
                    f = (i % k) + 0.25
                    s += pop[math.floor(f)] + pop[int(f)]
                    c = (i % (k - 1)) + 0.25
                    s += pop[math.ceil(c)]
                return s
            pop = list(range(10, 40))
            res = index_loop(pop, 40)
            trace = t.trace_compile_last()["trace"]
            loop_part = trace.split("trace.Loop", 1)[1]
            ops = [op for _, body in lines(loop_part) for op in names(body)]
            print(repr((res, ops)))
        """))
        res, ops = got
        pop = list(range(10, 40))
        k = len(pop)
        expected = sum(
            pop[(i % k)] + pop[(i % k)] + pop[(i % (k - 1)) + 1]
            for i in range(40)
        )
        self.assertEqual(res, expected)
        self.assertIn("val.ScaledIndex", ops)
        self.assertNotIn("val.IntIndex", ops)
        self.assertNotIn("val.FromIntScaled", ops)

        # Edge cases across list/tuple/str in both JIT-T and JIT-M:
        # negative indices, NaN, +/-inf, overflow (2**55), IndexError side-exits
        edge_script = textwrap.dedent("""
            import math

            def get_list_floor(seq, xs):
                return [seq[math.floor(x)] for x in xs]

            def get_tuple_ceil(seq, xs):
                return [seq[math.ceil(x)] for x in xs]

            def get_str_int(seq, xs):
                return [seq[int(x)] for x in xs]

            lst = [10, 20, 30, 40, 50]
            tup = (100, 200, 300, 400, 500)
            s = "abcde"

            # Warm up on valid non-negative indices
            warm = [0.2, 1.7, 2.1, 3.9, 4.0] * 400
            assert get_list_floor(lst, warm) == [lst[math.floor(x)] for x in warm]
            assert get_tuple_ceil(tup, [0.1, 1.2, 2.3, 3.4] * 400) == [tup[math.ceil(x)] for x in [0.1, 1.2, 2.3, 3.4] * 400]
            assert get_str_int(s, warm) == [s[int(x)] for x in warm]

            # Negative indices
            neg = [-0.2, -1.2, -2.5, -4.1]
            assert get_list_floor(lst, neg) == [50, 40, 30, 10]
            assert get_tuple_ceil(tup, [-0.9, -1.9, -4.9]) == [100, 500, 200]
            assert get_str_int(s, [-0.5, -1.5, -4.9]) == ["a", "e", "b"]

            # Out-of-range, overflow (2**55), NaN, +/-inf
            for bad, exc in (
                (5.0, IndexError),
                (-6.0, IndexError),
                (float(1 << 55), IndexError),
                (-float(1 << 55), IndexError),
                (float("nan"), ValueError),
                (float("inf"), OverflowError),
                (float("-inf"), OverflowError),
            ):
                for fn, seq in ((get_list_floor, lst), (get_tuple_ceil, tup), (get_str_int, s)):
                    try:
                        fn(seq, [0.5, 1.5, bad])
                        assert False, f"{fn.__name__}({bad}) did not raise {exc}"
                    except exc:
                        pass
            print("OK")
        """)
        for trace in ("always", "on", "off"):
            with self.subTest(trace=trace):
                res = script_helper.assert_python_ok(
                    "-c", edge_script, PYTHON_JIT="on", PYTHON_TRACE=trace,
                    __isolated=False)
                self.assertEqual(res.out.decode().strip(), "OK")


if __name__ == "__main__":
    unittest.main()
