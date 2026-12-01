"""Representations of trace values (jit.md §4.6, §6.5).

A home that holds an inline int, double or tagged index is held unboxed:
the home map, the loop's phi and the snapshots carry the scaled int, the
double or the size, a read boxes it again where a word is wanted, the exits
build the word by the home's restore action, and a trace.Flush stores the
box.  The shape tests read the compiled trace's dump; the exit tests run
loops that leave their traces at every kind of point (overflow, a type
change, NaN, an exception, a call into Python that reads the frame) in each
tracing mode and compare what the loops return with the interpreter's.
"""

import textwrap
import unittest

from test.support import import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_compile_last"):
    raise unittest.SkipTest("tracing is compiled out")

from test.test_trace_compile import JIT, child, loop_body, preamble

LOOPS = """
def affine(n, x, a, b):
    for i in range(n):
        x = (x * a + b) & 0xFFFF
    return x

def counting(n):
    s = 0
    for i in range(n):
        s += i
    return s

def walk(items):
    s = 0
    for x in items:
        s += x
    return s

def decay(n, f):
    acc = 0.0
    for i in range(n):
        acc = acc * 0.5 + f
    return acc

def shape(fn, *args):
    fn(*args)
    return t.trace_compile_last()["trace"]
"""

# The unbox and box of each rep (the rep table, trace_ir.c)
UNBOX = ("val.IntScaled", "val.AsDouble", "val.UntagIndex")
BOX = ("val.FromIntScaled", "val.DoubleWord", "val.TagIndex")


def phi_reps(dump):
    return sorted(ins.rpartition(" : ")[2] for ins in preamble(dump)
                  if "= trace.Phi " in ins)


def ops_of(body, names):
    return [ins for ins in body if ins.split(" = ")[-1].split(" ")[0] in names]


@JIT
class ShapeTests(unittest.TestCase):
    def setUp(self):
        self.dumps = child(textwrap.dedent(LOOPS) + textwrap.dedent("""
            print(repr([shape(affine, 30, 1, 3, 5), shape(counting, 30),
                        shape(walk, list(range(30))), shape(decay, 30, 1.5)]))
        """))

    def test_phis_carry_unboxed_values(self):
        affine, counting, walk, decay = self.dumps
        # affine's x; counting's s (i is range's word); walk's s and the
        # list cursor; decay's acc (i is range's word)
        self.assertIn("scaled", phi_reps(affine), affine)
        self.assertIn("scaled", phi_reps(counting), counting)
        self.assertEqual(phi_reps(walk)[-2:], ["scaled", "size"], walk)
        self.assertIn("f64", phi_reps(decay), decay)

    def test_int_and_index_bodies_box_nothing(self):
        for dump in self.dumps[:3]:
            body = loop_body(dump)
            with self.subTest(dump=dump):
                self.assertEqual(ops_of(body, BOX), [])
                # An untag left reads a word the iteration made (range's
                # i, a list's item), never a phi or a box
                defs = {ins.split(" = ")[0]: ins.split(" = ")[1]
                        for ins in preamble(dump) + body if " = " in ins}
                for ins in ops_of(body, UNBOX):
                    made = defs[ins.rpartition(" ")[2]]
                    self.assertFalse(made.startswith(("trace.Phi",) + BOX), (ins, dump))

    def test_double_body_converts_nothing(self):
        body = loop_body(self.dumps[3])
        self.assertEqual(ops_of(body, UNBOX + BOX + ("val.FloatOperands",)), [])
        # val.FloatWord stays as the NaN check (its word is unused)
        self.assertTrue(ops_of(body, ("val.FloatWord",)), body)

    def test_snapshots_name_the_unboxed_values(self):
        affine = self.dumps[0]
        (phi,) = [ins.split(" = ")[0] for ins in preamble(affine)
                  if "= trace.Phi " in ins and ins.endswith(": scaled")]
        # The first snapshot in the loop stores x's phi itself (restore INT)
        self.assertRegex(" ".join(loop_body(affine)), rf"\[before w\d+ [^\]]*s\d+={phi}\b")


def I(op, *args, **kw):
    return dict(op=op, args=args, **kw)


S = 1 << 13     # the scaled int 1


@JIT
class VerifierTests(unittest.TestCase):
    def verify(self, ins, snaps=(), kernel=True):
        return _testinternalcapi.trace_verify(ins, list(snaps), kernel)

    def test_a_value_has_its_ops_declared_rep(self):
        ins = [I("trace.Const", imm=S, rep="scaled"), I("val.FromIntScaled", 0),
               I("trace.Result", 1, imm=0), I("trace.Return")]
        self.assertIsNone(self.verify(ins))
        ins[1] = I("val.FromIntScaled", 0, rep="scaled")
        self.assertIn("not its declared", self.verify(ins))

    def test_a_flush_stores_words_only(self):
        ins = [I("trace.Frame"), I("trace.Const", imm=S, rep="scaled"),
               I("trace.Flush", snap=0), I("trace.Exit", snap=1)]
        snaps = [dict(word=0, homes=[(0, 1)]), dict(word=0)]
        self.assertIn("trace.Flush stores home s0, which is not a word",
                      self.verify(ins, snaps, kernel=False))
        # The compiler boxes the home before the flush
        ins = [I("trace.Frame"), I("trace.Const", imm=S, rep="scaled"),
               I("val.FromIntScaled", 1, own="uncounted"), I("trace.Flush", snap=0),
               I("trace.Exit", snap=1)]
        snaps[0] = dict(word=0, homes=[(0, 2)])
        self.assertIsNone(self.verify(ins, snaps, kernel=False))

    def loop(self, entry, not_nan, back_op):
        return [I("trace.Arg", imm=0, rep="i64"),       # 0 n
                entry,                                  # 1
                I("trace.Const", imm=0, rep="i64"),     # 2
                I("trace.Const", imm=1, rep="i64"),     # 3
                I("trace.Loop"),                        # 4
                I("trace.Phi", 2, 10),                  # 5 i
                I("trace.Phi", 1, 11, imm=not_nan),     # 6 x
                I("trace.Result", 6, imm=0),            # 7
                I("arith.Lt", 5, 0),                    # 8
                I("trace.Guard", 8, snap=0),            # 9
                I("arith.Add", 5, 3),                   # 10
                back_op]                                # 11

    def test_a_double_phi_claims_not_nan_where_both_values_are(self):
        nan_free = I("trace.Const", imm=0x3FF0000000000000, rep="f64")
        nan = I("trace.Const", imm=0x7FF8000000000000, rep="f64")
        add = I("arith.AddDoubles", 6, 6)
        snaps = [dict(word=0)]
        # Unclaimed, any double is carried
        self.assertIsNone(self.verify(self.loop(nan, 0, add), snaps))
        self.assertIn("claims not NaN", self.verify(self.loop(nan, 1, add), snaps))
        # A sum of doubles that are not NaN may be NaN (inf - inf)
        self.assertIn("is not val.NotNaN at the backedge",
                      self.verify(self.loop(nan_free, 1, add), snaps))

    def test_an_unboxed_phi_owns_nothing(self):
        ins = self.loop(I("trace.Const", imm=0, rep="scaled"), 0, I("arith.And", 6, 6))
        ins[6] = I("trace.Phi", 1, 11, own="uncounted")
        self.assertIn("unboxed phi claims an ownership", self.verify(ins, [dict(word=0)]))


# Loops that leave their traces: each returns what the interpreter must
# see.  The values are printed by repr (NaN has no literal).
EXITS = """
import sys

def overflow(n):
    x = 1
    acc = 0.5
    s = 0
    for i in range(n):
        x = x * 3 + 1
        acc = acc * 1.5 + 0.25
        s += i
    return x, acc, s

def type_change(values):
    x = 0
    acc = 0.0
    k = 0
    for v in values:
        x = x * 2 + v
        acc = acc * 0.5 + v
        k += 1
    return x, acc, k

def nans(fs):
    acc = 1.0
    s = 0
    for f in fs:
        acc = acc * 0.5 + f
        s += 1
    return acc, s

def raises(n, k):
    x = 1
    acc = 0.0
    s = 0
    try:
        for i in range(n):
            x = (x * 3 + 1) & 0xFFFF
            acc = acc * 0.5 + 1.5
            s += i
            s += 10 // (k - i)
    except ZeroDivisionError:
        return "raised", x, acc, s, i
    return x, acc, s

class Sink:
    # A call into Python that reads the caller's homes through the frame:
    # the trace flushes them, boxed, before it
    def __init__(self):
        self.seen = []
    def __setitem__(self, key, value):
        f = sys._getframe(1).f_locals
        self.seen.append((f["x"], f["acc"], f["s"], value))

def flushes(n):
    sink = Sink()
    x = 1
    acc = 0.0
    s = 0
    for i in range(n):
        x = (x * 5 + 3) & 0xFFF
        acc = acc * 0.5 + 2.0
        s += i
        sink[i] = s
    return x, acc, s, sink.seen

def cursor(items):
    s = 0
    n = 0
    for x in items:
        s += x
        n += 1
    return s, n

def owners(n, o):
    x = 0
    acc = 0.0
    for i in range(n):
        y = o
        x += i
        acc = acc + 0.5
        if i == n - 3:
            x = x + 0.5
    return x, acc

watched = object()
before = sys.getrefcount(watched)
out = []
for _ in range(3):
    out += [overflow(60), overflow(10),
            type_change([1] * 20 + [0.5] + [2] * 5), type_change([1] * 20 + [2**60, 1]),
            nans([1.0] * 20 + [float("nan")] + [1.0] * 5),
            nans([1.0] * 20 + [float("inf"), float("-inf")] + [1.0] * 5),
            raises(40, 25), raises(40, 100),
            flushes(30), cursor(list(range(20)) + [0.5] + [1] * 5),
            cursor(list(range(20)) + [2**70, 1]), owners(30, watched)]
out.append(sys.getrefcount(watched) - before)
print(repr([repr(r) for r in out]))
"""

MODES = [("always", "always"), ("on", "on"), ("on", "exits"), ("on", "deopt"),
         ("always", "exits")]


def run(jit, trace):
    res = script_helper.assert_python_ok("-c", EXITS, PYTHON_JIT=jit, PYTHON_TRACE=trace,
                                         __isolated=False)
    return res.out.decode().splitlines()[-1]


@JIT
class ExitTests(unittest.TestCase):
    def test_exits_restore_every_value(self):
        want = run("off", "off")
        self.assertTrue(want.endswith("'0']"), want)
        for jit, trace in MODES:
            with self.subTest(jit=jit, trace=trace):
                self.assertEqual(run(jit, trace), want)


if __name__ == "__main__":
    unittest.main()
