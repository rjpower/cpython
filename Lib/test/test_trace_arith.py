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

import textwrap
import unittest

from test.support import import_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_compile_last"):
    raise unittest.SkipTest("tracing is compiled out")

from test.test_trace_compile import JIT, child, lines_of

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

# The operators whose arms are machine code on the fast path; //, %, the
# shifts and ** stay visible but are lowered as calls (jit.md 6.10)
MACHINE = {"+", "-", "*", "/", "&", "|", "^", "<", "<=", "==", "!=", ">", ">="}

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
                self.assertFalse([name for name, _ in ops if name.startswith("leaf.")])

    def test_called_operators_are_visible(self):
        # //, %, the shifts and ** call their primitive, not a generic leaf
        want = {"//": "arith.FloorDivChecked", "%": "arith.ModScaled",
                "<<": "arith.LshiftChecked", ">>": "arith.RshiftScaled",
                "**": "leaf.float_power"}
        cases = [(op, typical, 0, "Binary") for op, _, typical, _, _ in BINARY
                 if op in want]
        for (op, typical, _, _), ops in zip(cases, self.arms(cases)):
            with self.subTest(op=op):
                self.assertIsNotNone(ops)
                names = [name for name, _ in ops]
                self.assertIn(want[op], names)
                self.assertEqual([n for n in names if n.startswith("leaf.")
                                  and n != want[op]], [])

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
                body = [ins for _, line in lines_of(trace) for ins in line]
                made = [ins.split(" = ")[0] for ins in body if f"= {product} " in ins]
                summed = [ins for ins in body if f"= {total} " in ins]
                self.assertEqual(len(made), 1, trace)
                self.assertEqual(len(summed), 1, trace)
                self.assertIn(f"{total} {made[0]},", summed[0])


if __name__ == "__main__":
    unittest.main()
