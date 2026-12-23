"""Loop peeling and invariant code motion (jit.md 6.8).

The log compiler emits a loop's iteration twice: once before trace.Loop
(the peeled iteration) and once after it, through the same emitter.  The
loop takes a value from the peeled iteration only where it is invariant,
so the guards, loads and pure ops that the peeled iteration established
and that nothing in the loop invalidates are not emitted again.  Each case
runs a program in a child process under PYTHON_JIT=always and
PYTHON_TRACE=always (test_trace_compile's prelude) and reads the compiled
trace's dump: the lines after the loop's header are the loop.
"""

import textwrap
import unittest

from test.support import import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_compile_last"):
    raise unittest.SkipTest("tracing is compiled out")

import ast

from test.test_trace_compile import JIT, PRELUDE, NO_SIDES, child, lines_of, loop_lines, phis

LOOPS = """
def attribute_write(n, p):
    for i in range(n):
        p.x += 1
    return p.x
def python_call(n, p):
    total = 0
    for i in range(n):
        total += p.x
        total = framing_callee(total)
    return total
def global_call(n):
    total = 0
    for i in range(n):
        total = callee(total)
    return total
def peeled(fn, *args):
    result = fn(*args)
    out = t.trace_compile_last()
    return dict(result=result, trace=out["trace"], why=out["why"],
                opt=out["opt"] if out["trace"] else None)
"""


def loop_ins(dump):
    """The loop's instructions: those after its header"""
    return [ins for _, body in loop_lines(dump) for ins in body]


def peeled_ins(dump):
    """The peeled iteration's instructions: the words before the header"""
    lines = lines_of(dump)
    header = max(i for i, (head, _) in enumerate(lines) if head == "entry")
    return [ins for head, body in lines[:header] if head != "entry" for ins in body]


def peel(call):
    fn, _, args = call.partition("(")
    return child(LOOPS + f"print(repr(peeled({fn}, {args[:-1]})))")


@JIT
class InvariantTests(unittest.TestCase):

    def test_an_invariant_guard_and_load_leave_the_loop(self):
        # p's type and shape guards and the load of p.x run in the peeled
        # iteration; the loop is the range step and the add
        out = peel("attribute_read(20, Point(3))")
        self.assertEqual(out["result"], 60)
        dump = out["trace"]
        self.assertIsNotNone(dump, out["why"])
        for text in ("Type.version", "InlineValues.shape", "InlineValues.values"):
            with self.subTest(text=text):
                self.assertTrue(any(text in i for i in peeled_ins(dump)), dump)
                self.assertFalse(any(text in i for i in loop_ins(dump)), dump)
        self.assertGreater(out["opt"]["hoisted"], 0)

    def test_a_load_of_a_field_the_loop_writes_stays(self):
        # The loop stores p.x: its load stays in the loop, while the guards
        # of p's type and shape, which no store reaches, leave it
        out = peel("attribute_write(20, Point(3))")
        self.assertEqual(out["result"], 23)
        dump = out["trace"]
        self.assertIsNotNone(dump, out["why"])
        body = loop_ins(dump)
        self.assertTrue(any("obj.LoadField InlineValues.values" in i for i in body), dump)
        self.assertTrue(any("obj.StoreField InlineValues.values" in i for i in body), dump)
        self.assertFalse(any("Type.version" in i or "InlineValues.shape" in i
                             for i in body), dump)

    def test_a_guard_that_a_python_call_kills_stays(self):
        # The callee runs residually (a nested activation), which may change
        # any heap fact: p's guards and its load repeat in the loop
        out = peel("python_call(20, Point(3))")
        dump = out["trace"]
        self.assertIsNotNone(dump, out["why"])
        body = loop_ins(dump)
        self.assertTrue(any("call.ResidualPython" in i for i in body), dump)
        self.assertTrue(any("Type.version" in i for i in body), dump)
        self.assertTrue(any("obj.LoadField InlineValues.values" in i for i in body), dump)

    def test_a_global_read_leaves_the_loop(self):
        # The inlined callee's global: the dict keys' version guard and the
        # entry's load are invariant, since the inlined call runs no Python
        out = peel("global_call(20)")
        self.assertEqual(out["result"], 20)
        dump = out["trace"]
        self.assertIsNotNone(dump, out["why"])
        self.assertTrue(any("DictKeys.version" in i for i in peeled_ins(dump)), dump)
        self.assertFalse(any("DictKeys.version" in i for i in loop_ins(dump)), dump)


@JIT
class PhiTests(unittest.TestCase):

    def test_an_unboxed_phi_stays_unboxed(self):
        # The accumulator's phi is a double from the peeled iteration's add;
        # the loop adds to it with no box or unbox, and the invariant x is
        # unboxed once
        out = peel("float_accumulator(20)")
        self.assertEqual(out["result"], 5.0)
        dump = out["trace"]
        self.assertIsNotNone(dump, out["why"])
        carried = list(phis(dump).values())
        self.assertTrue(any(p.endswith(": f64") for p in carried), carried)
        body = loop_ins(dump)
        self.assertTrue(any("arith.AddDoubles" in i for i in body), dump)
        self.assertFalse(any("val.AsDouble" in i or "val.BothInlineFloat" in i
                             for i in body), dump)

    def test_a_scaled_phi_stays_scaled(self):
        out = peel("adding(20)")
        self.assertEqual(out["result"], 60)
        dump = out["trace"]
        self.assertIsNotNone(dump, out["why"])
        carried = phis(dump).values()
        self.assertTrue(any(p.endswith(": scaled") for p in carried), list(carried))
        self.assertFalse(any("val.IntScaled" in i for i in loop_ins(dump)), dump)


EXITS = """
def branching(n, cut):
    low = high = steps = 0
    for i in range(n):
        if i < cut:
            low += 1
        else:
            high += 2
        steps += 1
    return low, high
def root_exits(fn):
    # The root's exits at each word: their counts, one per copy
    (e,) = [e for e in t.trace_entries(fn.__code__) if e[5]]
    root = t.trace_side_info(fn.__code__, e[0])[0]
    by_word = {}
    for x in root["exits"]:
        by_word.setdefault(x["word"], []).append(x["count"])
    return by_word
"""


def run(source, sides):
    script = (textwrap.dedent(PRELUDE) + NO_SIDES +
              (f"t.trace_configure(-1, {sides})\n" if sides else "") +
              textwrap.dedent(EXITS) + textwrap.dedent(source))
    res = script_helper.assert_python_ok(
        "-c", script, PYTHON_JIT="always", PYTHON_TRACE="always", __isolated=False)
    return ast.literal_eval(res.out.decode().splitlines()[-1])


@JIT
class ExitTests(unittest.TestCase):
    # The recording sees i < cut.  The trace is entered at the first
    # backedge, so the second iteration is the peeled one: cut 1 leaves the
    # trace from the peeled iteration, cut 5 from the loop

    def test_an_exit_from_each_copy_resumes(self):
        got = run("""
            branching(20, 20)
            results = [branching(20, cut) for cut in (1, 5, 1, 5, 20)]
            print(repr((results, root_exits(branching))))
        """, sides=0)
        results, by_word = got
        self.assertEqual(results, [(c, 2 * (20 - c)) for c in (1, 5, 1, 5, 20)])
        # The branch word has one exit in each copy, and both were taken
        taken = [counts for counts in by_word.values()
                 if len(counts) == 2 and all(counts)]
        self.assertTrue(taken, by_word)

    def test_an_exit_from_each_copy_after_a_side_trace_links(self):
        got = run("""
            branching(20, 20)
            before = t.trace_side_stats()
            results = [branching(20, cut) for cut in (1, 5) * 10]
            after = t.trace_side_stats()
            linked = after["exits_linked"] - before["exits_linked"]
            depths = [tr["depth"] for e in t.trace_entries(branching.__code__)
                      for tr in (t.trace_side_info(branching.__code__, e[0]) or [])]
            print(repr((results, linked, depths)))
        """, sides=1)
        results, linked, depths = got
        self.assertEqual(results, [(c, 2 * (20 - c)) for c in (1, 5) * 10])
        # The exits from both copies grew side traces, which run linked
        self.assertGreaterEqual(depths.count(1), 2, depths)
        self.assertGreater(linked, 0)


BACKEND = """
def reciprocal(a, b):
    return 1.0 / (a + b + 1)
def known_int_argument(n, i):
    # The peeled iteration's guard proves i an int, so the loop passes it
    # to the inlined callee uncounted, and the callee's return flushes it
    total = 0.0
    for j in range(n):
        total += reciprocal(i, j)
    return total
class Board:
    def __init__(self):
        self.squares = list(range(100))
class Square:
    def __init__(self, board):
        self.board = board
def to_pos(x, y):
    return y * 10 + x
def flushed_duplicate(sq, n):
    # sq.board.squares is pushed, then the callee's return flushes it: its
    # duplicate stays, since a flush stores no counted home
    out = []
    for x in range(n):
        out.append(sq.board.squares[to_pos(x, 1)])
    return out
def compiled(fn, *args):
    result = fn(*args)
    result = fn(*args)
    traces = [e[5] for e in t.trace_entries(fn.__code__)]
    return dict(result=result, traces=traces, aborts=t.trace_aborts())
"""


@JIT
class BackendTests(unittest.TestCase):
    # Each loop's trace reaches the backend and is installed

    def check(self, call, expected):
        fn, _, args = call.partition("(")
        out = child(BACKEND + f"print(repr(compiled({fn}, {args[:-1]})))", isolated=True)
        self.assertEqual(out["result"], expected)
        self.assertNotIn("backend", out["aborts"])
        self.assertIn(True, out["traces"], out)

    def test_an_uncounted_argument_in_a_flushed_frame(self):
        total = 0.0
        for j in range(20):
            total += 1.0 / (3 + j + 1)
        self.check("known_int_argument(20, 3)", total)

    def test_a_flushed_duplicate_stays(self):
        self.check("flushed_duplicate(Square(Board()), 8)", [10 + x for x in range(8)])


if __name__ == "__main__":
    unittest.main()
