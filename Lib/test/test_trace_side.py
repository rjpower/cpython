"""Side traces, linking and trees (jit.md 6.11).

An exit of a linked trace that runs T_side times records a side trace from
its word; the side trace closes at the root's header, and is linked: the
parent's exit goes on in it, and its end goes on in the root.  Each case
runs a program in a child process under PYTHON_JIT=always and
PYTHON_TRACE=always, where every threshold is 1, and checks the program's
results, the reference counts of its objects, the tree the manager keeps
(trace_side_info) and the exits it counts: to the copy, and through links
(trace_side_stats).
"""

import ast
import textwrap
import unittest

from test.support import import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_side_info"):
    raise unittest.SkipTest("tracing is compiled out")

import sys

PRELUDE = """
import sys
import _testinternalcapi as t

def trees(fn):
    # The trees linked at fn's backedges: per backedge word, its traces
    # (root first) with their depths and exits
    return {e[0]: t.trace_side_info(fn.__code__, e[0])
            for e in t.trace_entries(fn.__code__)
            if t.trace_side_info(fn.__code__, e[0])}

def tree_of(fn):
    # The tree with the most traces
    return max(trees(fn).values(), key=len, default=[])

def stats():
    return t.trace_side_stats()

def delta(before):
    after = t.trace_side_stats()
    return {k: after[k] - before[k] for k in before}

# The loops have one backedge each: the branches join before it
def branching(n, cut):
    low = high = steps = 0
    for i in range(n):
        if i < cut:
            low += 1
        else:
            high += 2
        steps += 1
    return low, high

def accumulate(items):
    total = 0
    for x in items:
        total = total + x
    return total

def nested(n, inner):
    total = 0
    for i in range(n):
        for x in inner:
            total += x
        total += i
    return total

class Box:
    def __init__(self, v):
        self.v = v

def objects(boxes, cut):
    hold = None
    count = 0
    for b in boxes:
        if b.v < cut:
            hold = b
        else:
            count += 1
    return count, hold
"""


def run(source, jit="always", trace="always"):
    script = textwrap.dedent(PRELUDE) + "\n" + textwrap.dedent(source)
    res = script_helper.assert_python_ok(
        "-c", script, PYTHON_JIT=jit, PYTHON_TRACE=trace, __isolated=False)
    return ast.literal_eval(res.out.decode().splitlines()[-1])


JIT = unittest.skipUnless(sys._jit.is_available(), "the JIT is not available")


@JIT
class SideTraceTests(unittest.TestCase):

    def test_flipped_branch_grows_a_linked_side_trace(self):
        got = run("""
            # Warm up with the branch one way: the loop's trace follows it
            for _ in range(3):
                assert branching(1000, 1000) == (1000, 0)
            before_tree = len(tree_of(branching))
            for _ in range(3):
                assert branching(1000, 0) == (0, 2000)
            # One call outside any loop: a call from a loop that records
            # runs in the recording evaluator, which enters no trace
            s = stats()
            result = branching(1000, 0)
            d = delta(s)
            tree = tree_of(branching)
            print((before_tree, result, d, [tr["depth"] for tr in tree],
                   [x["end"] for x in tree[1]["exits"] if x["linked"]]))
        """)
        before, result, d, depths, ends = got
        self.assertEqual(before, 1)
        self.assertEqual(result, (0, 2000))
        self.assertEqual(depths, [0, 1])
        # The side trace's end is linked to the root
        self.assertEqual(ends, [True])
        # Each iteration leaves the root at the branch and enters the side
        # trace, which links back to the root: two links per iteration and
        # one exit to the copy, where the loop ends
        self.assertGreaterEqual(d["exits_linked"], 2 * 990)
        self.assertLessEqual(d["exits_to_copy"], 1)
        self.assertEqual(d["sides_installed"], 0)

    def test_polymorphic_receiver_grows_a_side_trace_with_its_callee(self):
        # One call site, two classes.  The root trace inlines the first
        # class's method behind a guard on its version; the other class
        # exits there, and the side trace that grows inlines that class's
        # method, from its own record of the callee
        got = run("""
            class A:
                def f(self, x):
                    return x + 1
            class B:
                def f(self, x):
                    return x + 2
            def poly(seq):
                s = 0
                for o in seq:
                    s = o.f(s)
                return s
            seq_a = [A()] * 1000
            seq_b = [B()] * 1000
            for _ in range(3):
                assert poly(seq_a) == 1000
            before_tree = len(tree_of(poly))
            for _ in range(3):
                assert poly(seq_b) == 2000
            s = stats()
            result = poly(seq_b)
            d = delta(s)
            tree = tree_of(poly)
            print((before_tree, result, d["exits_linked"], [tr["depth"] for tr in tree]))
        """)
        before, result, linked, depths = got
        self.assertEqual(before, 1)
        self.assertEqual(result, 2000)
        # The receiver's type guard and the callee's version guard each
        # leave the trace: a chain of side traces, each linked on
        self.assertEqual(depths[0], 0)
        self.assertIn(1, depths)
        self.assertGreaterEqual(linked, 990)

    def test_alternating_branch(self):
        got = run("""
            def flip(n):
                a = b = steps = 0
                for i in range(n):
                    if i & 1:
                        a += 1
                    else:
                        b += 2
                    steps += 1
                return a, b
            for _ in range(3):
                flip(1000)
            s = stats()
            result = flip(1000)
            print((result, delta(s), len(tree_of(flip))))
        """)
        result, d, ntraces = got
        self.assertEqual(result, (500, 1000))
        # The root and the side trace of the branch it did not record; the
        # root's peeled iteration may grow its own when the loop enters it
        # on the other branch
        self.assertIn(ntraces, (2, 3))
        # Half the iterations take the side trace: two links each
        self.assertGreaterEqual(d["exits_linked"], 990)
        self.assertLessEqual(d["exits_to_copy"], 1)

    def test_operand_type_changes_after_warmup(self):
        got = run("""
            ints = list(range(100))
            # Not a module-level loop: its trace's last exit would record
            # the module's code after it, through the calls measured below
            floats = list(map((0.5).__add__, ints))
            for _ in range(3):
                assert accumulate(ints) == 4950
            for _ in range(3):
                accumulate(floats)
            s = stats()
            result = accumulate(floats)
            d = delta(s)
            mixed = accumulate(ints)
            print((result, mixed, d, len(tree_of(accumulate))))
        """)
        result, mixed, d, ntraces = got
        self.assertEqual(result, 5000.0)
        self.assertEqual(mixed, 4950)
        self.assertGreaterEqual(ntraces, 2)
        # The float iterations run in side traces, entered through links
        self.assertGreaterEqual(d["exits_linked"], 90)
        self.assertLessEqual(d["exits_to_copy"], 3)

    def test_object_counts_balance(self):
        got = run("""
            boxes = [Box(i) for i in range(200)]
            before = [sys.getrefcount(b) for b in boxes]
            for _ in range(3):
                assert objects(boxes, 1000)[0] == 0
            results = [objects(boxes, 100)[0] for _ in range(5)]
            results += [objects(boxes, 0)[0] for _ in range(5)]
            after = [sys.getrefcount(b) for b in boxes]
            print((results, [a - b for a, b in zip(after, before) if a != b],
                   len(tree_of(objects))))
        """)
        results, drift, ntraces = got
        self.assertEqual(results, [100] * 5 + [200] * 5)
        self.assertEqual(drift, [])
        self.assertGreaterEqual(ntraces, 2)


@JIT
class TreeTests(unittest.TestCase):

    def test_nested_loops_form_a_tree(self):
        got = run("""
            inner = list(range(10))
            expect = 200 * 45 + sum(range(200))
            for _ in range(5):
                assert nested(200, inner) == expect
            s = stats()
            results = [nested(200, inner)]
            d = delta(s)
            results += [nested(200, inner) for _ in range(3)]
            print((results == [expect] * 4, d,
                   {w: [tr["depth"] for tr in tree] for w, tree in trees(nested).items()}))
        """)
        ok, d, shapes = got
        self.assertTrue(ok)
        # The inner loop's tree: its trace, and the depth-1 side trace(s) from
        # its end exit(s), which run the rest of the outer iteration and link
        # back to the inner trace.
        self.assertTrue(
            any(sh[0] == 0 and len(sh) >= 2 and all(d == 1 for d in sh[1:])
                for sh in shapes.values()),
            f"expected depth-1 side trace tree, got {shapes!r}",
        )
        # The outer iterations stay in compiled code: the copy sees one exit,
        # where the outer loop ends
        self.assertLessEqual(d["exits_to_copy"], 1)
        self.assertGreater(d["exits_linked"], 0)


@JIT
class LimitTests(unittest.TestCase):

    BITS = """
        def bits(n, salt):
            c = 0
            for i in range(n):
                j = (i * salt) % 1021
                if j & 1:
                    c += 1
                if j & 2:
                    c += 2
                if j & 4:
                    c += 3
                if j & 8:
                    c += 4
                if j & 16:
                    c += 5
                if j & 32:
                    c += 6
                if j & 64:
                    c += 7
                if j & 128:
                    c += 8
                if j & 256:
                    c += 9
                if j & 512:
                    c += 10
            return c

        def reference(n, salt):
            c = 0
            for i in range(n):
                j = (i * salt) % 1021
                c += sum(k + 1 for k in range(10) if j >> k & 1)
            return c
    """

    def test_side_traces_per_root(self):
        got = run(textwrap.dedent(self.BITS) + textwrap.dedent("""
            ok = True
            for salt in (1, 7, 13, 31, 61, 97):
                ok = ok and bits(2000, salt) == reference(2000, salt)
            tree = tree_of(bits)
            print((ok, len(tree) - 1))
        """))
        ok, nsides = got
        self.assertTrue(ok)
        self.assertEqual(nsides, 100)

    def test_side_trace_depth(self):
        # Phase k of the loop takes the first k branches: each phase grows
        # a side trace from the previous phase's trace, down to depth 8
        got = run("""
            def phases(n):
                c = 0
                for i in range(n):
                    if i >= 100:
                        c += 1
                    if i >= 200:
                        c += 1
                    if i >= 300:
                        c += 1
                    if i >= 400:
                        c += 1
                    if i >= 500:
                        c += 1
                    if i >= 600:
                        c += 1
                    if i >= 700:
                        c += 1
                    if i >= 800:
                        c += 1
                    if i >= 900:
                        c += 1
                    if i >= 1000:
                        c += 1
                return c
            expect = sum(min(i // 100, 10) for i in range(1100))
            ok = True
            for _ in range(4):
                ok = ok and phases(1100) == expect
            tree = tree_of(phases)
            print((ok, sorted(tr["depth"] for tr in tree),
                   [x["side_count"] for tr in tree if tr["depth"] == 8
                    for x in tr["exits"]]))
        """)
        ok, depths, deepest_counts = got
        self.assertTrue(ok)
        # A chain of side traces to the depth limit; the root's peeled
        # iteration and its loop may each grow the first
        self.assertEqual(sorted(set(depths)), list(range(9)))
        self.assertIn(len(depths), (9, 10))
        # The deepest trace's exits grow nothing
        self.assertEqual(set(deepest_counts), {0})

    def test_exit_whose_side_trace_aborts_is_blacklisted(self):
        got = run("""
            # The loop's end exit grows a side trace that never reaches the
            # header again: the function returns, and each recording aborts.
            # The count starts before the first call: which call compiles
            # the root depends on the loops that ran before it
            def aborts():
                return t.trace_aborts().get("return", 0)
            start = aborts()
            for _ in range(203):
                branching(100, 100)
            tree = tree_of(branching)
            ends = [x for x in tree[0]["exits"] if x["aborts"]]
            print(([(x["aborts"], x["side_count"], x["linked"]) for x in ends],
                   aborts() - start))
        """)
        ends, aborted = got
        # Thresholds 1, 2, 4 and 8 exits: four recordings, then no more
        self.assertEqual(ends, [(4, 0, False)])
        self.assertGreaterEqual(aborted, 4)
        self.assertLess(aborted, 10)


@JIT
class InvalidationTests(unittest.TestCase):

    def test_unlinking_a_root_unlinks_its_tree(self):
        got = run("""
            for _ in range(3):
                branching(1000, 1000)
                branching(1000, 0)
            (word,) = trees(branching)
            nsides = len(trees(branching)[word]) - 1
            dead = t.trace_info()[2]
            t.trace_unlink(branching.__code__, word, 0)
            unlinked = t.trace_info()[2] - dead
            s = stats()
            results = [branching(1000, 0), branching(1000, 1000)]
            d = delta(s)
            t.trace_reclaim()
            print((nsides, unlinked, results, t.trace_info()[2], d["exits_linked"]))
        """)
        nsides, unlinked, results, dead_after, linked = got
        self.assertGreaterEqual(nsides, 1)
        # The root and every side trace wait for reclamation
        self.assertEqual(unlinked, 1 + nsides)
        self.assertEqual(results, [(0, 2000), (1000, 0)])
        self.assertEqual(dead_after, 0)

    def test_code_observed_while_a_tree_is_linked(self):
        got = run("""
            for _ in range(3):
                branching(1000, 1000)
                branching(1000, 0)
            linked = bool(trees(branching))
            sys.monitoring.use_tool_id(3, "sl")
            lines = []
            sys.monitoring.register_callback(
                3, sys.monitoring.events.LINE, lambda code, line: lines.append(line))
            sys.monitoring.set_local_events(3, branching.__code__,
                                            sys.monitoring.events.LINE)
            observed = branching(10, 5)
            gone = not trees(branching)
            sys.monitoring.set_local_events(3, branching.__code__, 0)
            sys.monitoring.free_tool_id(3)
            print((linked, observed, gone, len(lines) > 30, branching(1000, 0)))
        """)
        linked, observed, gone, saw_lines, after = got
        self.assertTrue(linked)
        self.assertEqual(observed, (5, 10))
        self.assertTrue(gone)
        self.assertTrue(saw_lines)
        self.assertEqual(after, (0, 2000))


if __name__ == "__main__":
    unittest.main()
