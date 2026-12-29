"""Compilation from the path log (jit.md §6.3).

Each case runs a program in a child process under PYTHON_JIT=always
PYTHON_TRACE=always, where every threshold is 1: a loop is recorded at its
first backedge, its closed log is compiled (Python/trace_loop.c) and,
when the compile succeeds, its trace installed.  The child compiles the
thread's last log again with trace_compile_last() right after the call that
recorded it, before any other loop runs, and prints what the case checks.
The compiled trace is checked through its dump: collapsed, one line per log
entry with the instructions it gave, or full, one line per instruction with
the macro chain it came from.  Which iteration a recording sees is not
fixed, so each loop behaves the same way in every iteration but the first.
"""

import ast
import os
import re
import subprocess
import sys
import textwrap
import unittest

from test import support, test_tools
from test._pyjit_worker import WorkerPool
from test.support import import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_compile_last"):
    raise unittest.SkipTest("tracing is compiled out")

template_info = _testinternalcapi.trace_template_info

# The child's loops and helpers.  probe() runs a loop that has not run yet
# and returns its log's arms and the compiled trace; it runs no loop until
# both compiles have read the log.
PRELUDE = """
import sys
import _testinternalcapi as t

def int_counter(n):
    i = 0
    while i < n:
        i += 1
    return i

def float_accumulator(n):
    total = 0.0
    x = 0.25
    for i in range(n):
        total += x
    return total

def list_walk(items):
    total = 0
    for x in items:
        total += x
    return total

def list_index(items, n):
    total = 0
    for i in range(n):
        total += items[i]
    return total

def branching(n, cut):
    low = high = 0
    for i in range(n):
        if i < cut:
            low += 1
        else:
            high += 1
    return low, high

class Point:
    def __init__(self, x):
        self.x = x

def attribute_read(n, p):
    total = 0
    for i in range(n):
        total += p.x
    return total

def adding(n):
    total = 0
    step = 3
    for i in range(n):
        total = total + step
    return total

def overflowing(n):
    step = 8
    for i in range(n):
        # The largest inline int is 2**50 - 1: the add's result is an
        # object, which the next word reads
        total = 2**50 - 4
        total = total + step
        total = total + 0
    return total

def appending(items):
    return [x for x in items]

def set_adding(items):
    return {x for x in items}

def callee(x):
    return x + 1

def calling_loop(n):
    total = 0
    for i in range(n):
        total = callee(total)
    return total

def framing_callee(x):
    # A generic attribute read of a frame is not traceable
    return x + sys._getframe().f_lineno

def framing_loop(n):
    total = 0
    for i in range(n):
        total = framing_callee(total)
    return total

def building(n):
    for i in range(n):
        pair = [i, i]
    return pair

class _MatchBox:
    __match_args__ = ("x",)
    def __init__(self, x):
        self.x = x

def untraceable_cell_delete(n):
    found = 0
    x = 0
    def _keep():
        return x
    for i in range(n):
        x = i
        found += 1
        del x
    return found

def pattern_matching(n):
    box = _MatchBox(1)
    found = 0
    for i in range(n):
        match box:
            case _MatchBox(v):
                found += v
    return found

def last_item(items):
    for x in items:
        pass
    return x

def attribute_hold(n, p):
    for i in range(n):
        v = p.x
    return v

def unpacking(n, pair):
    a = b = None
    for i in range(n):
        a, b = pair
    return a, b

def tuple_building(n, x):
    for i in range(n):
        p = (x, i)
    return p

class Holder:
    k = None
    def __init__(self):
        self.x = 1

def class_read(n, h):
    v = None
    for i in range(n):
        v = h.k
    return v

def list_store(items, n, v):
    for i in range(n):
        items[i] = v
    return items

def shadowing(n, items):
    x = 5
    for i in range(n):
        ys = [x for x in items]
    return ys, x

def probe(fn, *args):
    result = fn(*args)
    out = t.trace_compile_last()
    full = t.trace_compile_last(True)
    log = t.trace_last_log()
    return dict(result=result, status=log["status"],
                root=log["codes"][0][0].co_name,
                entries=[(e["word"], e["arm"]) for e in log["entries"]],
                trace=out["trace"], why=out["why"],
                instructions=out["instructions"], full=full["trace"])

def exits(fn):
    # The exits taken from the traces installed at fn's backedges
    return sum(sum(t.trace_installed_exits(fn.__code__, e[0]) or [0])
               for e in t.trace_entries(fn.__code__))
"""

# No side traces (test_trace_side's topic): a loop's exits would record them,
# and the thread's last log would not be the loop's
NO_SIDES = "t.trace_configure(-1, 0)\n"

# Inlined chains and escapes.  Kept out of PRELUDE, which test_trace_replay
# shares: its corpus logs depend on that source as it stands
CALL_CHAINS = """
def escaping_callee(x):
    # A call of a builtin runs C code that may run Python: an escape
    return divmod(x, 7)[0] + x

def escaping_loop(n):
    total = 0
    for i in range(n):
        total = escaping_callee(total) & 0xffff
    return total

def chained_inner(x):
    return x + 1

def chained_outer(x):
    return chained_inner(x) + 1

def chained_loop(n):
    total = 0
    for i in range(n):
        total = chained_outer(total) & 0xffff
    return total
"""


_WORKERS = WorkerPool()


def tearDownModule():
    _WORKERS.close_all()


def child(source, *, isolated=False):
    """Run source after PRELUDE in a child; it prints one literal"""
    script = (textwrap.dedent(PRELUDE) + CALL_CHAINS + NO_SIDES +
              textwrap.dedent(source))
    if isolated:
        res = script_helper.assert_python_ok(
            "-c", script, PYTHON_JIT="always", PYTHON_TRACE="always", __isolated=False)
        return ast.literal_eval(res.out.decode().splitlines()[-1])
    worker = _WORKERS.get({"PYTHON_JIT": "always", "PYTHON_TRACE": "always"})
    lines, _ = worker.run(script)
    return ast.literal_eval(lines[-1])


def probe(call):
    """The probe of one loop call, e.g. "int_counter(20)" """
    fn, _, args = call.partition("(")
    return child(f"print(repr(probe({fn}, {args[:-1]})))")


def lines_of(dump):
    """The collapsed dump's entries: (header, instructions) per line (the
    dump's own header lines are not indented)"""
    out = []
    for line in dump.splitlines():
        if not line.startswith(" "):
            continue
        head, _, body = line.strip().partition(": ")
        out.append((head, body.split("; ") if body else []))
    return out


def loop_body(dump):
    """The instructions of the collapsed dump's words: those of a peeled
    iteration and of the loop"""
    return [ins for head, body in lines_of(dump) if head != "entry" for ins in body]


def preamble(dump):
    return [ins for head, body in lines_of(dump) if head == "entry" for ins in body]


def loop_lines(dump):
    """The collapsed dump's lines after the loop's header (the last entry
    line: trace.Loop and the phis), which a peeled iteration precedes"""
    lines = lines_of(dump)
    last = max(i for i, (head, _) in enumerate(lines) if head == "entry")
    return lines[last + 1:]


def phis(dump):
    """{slot: the phi's text} of each loop-carried home: the home that the
    loop's snapshots give the phi (s<slot>=%phi)"""
    out = {}
    for ins in preamble(dump):
        m = re.match(r"%(\d+) = core\.Phi ", ins)
        if m:
            home = re.search(r"(?<![.\w])s(\d+)[=~]%" + m.group(1) + r"\b", dump)
            out[int(home.group(1))] = ins
    return out


LOOPS = [
    ("int_counter(20)", 20),
    ("float_accumulator(20)", 5.0),
    ("list_walk(list(range(20)))", sum(range(20))),
    ("branching(20, 0)", (0, 20)),
    ("attribute_read(20, Point(3))", 60),
    ("list_index(list(range(20)), 20)", 190),
]

# The same loops run long enough to reach the copy's backward jump
LONG_LOOPS = [
    ("int_counter(1000)", 1000),
    ("float_accumulator(1000)", 250.0),
    ("list_walk(list(range(1000)))", sum(range(1000))),
    ("branching(1000, 0)", (0, 1000)),
    ("attribute_read(1000, Point(3))", 3000),
    ("list_index(list(range(1000)), 1000)", sum(range(1000))),
]

JIT = unittest.skipUnless(sys._jit.is_available(), "the JIT is not available")


@JIT
class SimpleLoopTests(unittest.TestCase):
    def test_loops_compile(self):
        got = child("print(repr([" + ", ".join(
            f"probe({call.partition('(')[0]}, {call.partition('(')[2]}"
            for call, _ in LOOPS) + "]))")
        for (call, expected), out in zip(LOOPS, got):
            with self.subTest(call=call):
                self.assertEqual(out["result"], expected)
                self.assertEqual(out["status"], "closed")
                self.assertEqual(out["root"], call.partition("(")[0])
                self.assertIsNotNone(out["trace"], out["why"])
                self.assertIn("trace.Loop", out["trace"])
                self.assertIn("trace.PollGuard", out["trace"])
                self.assertGreater(out["instructions"], 0)

    def test_a_rows_other_cases_do_not_release_what_it_spends(self):
        # obj.SetAdd takes its item on every case, so the exit of the
        # case the trace does not follow closes no copy of it (pass 7
        # refused the trace when it did); and list-comprehension append
        # now lowers inline to obj.ListPlaceItem without calling obj.ListAppend.
        out = probe("set_adding([str(i) for i in range(20)])")
        self.assertIsNotNone(out["trace"], out["why"])
        line = next(ins for ins in out["full"].splitlines() if "obj.SetAdd" in ins)
        self.assertNotIn("close", line.partition("[")[2])
        app = probe("appending([str(i) for i in range(20)])")
        self.assertIsNotNone(app["trace"], app["why"])
        self.assertIn("obj.ListPlaceItem", app["full"])
        self.assertNotIn("obj.ListAppend", app["full"])

    def test_dump_is_one_line_per_entry(self):
        out = probe("int_counter(20)")
        self.assertIsNotNone(out["trace"], out["why"])
        heads = [head.partition(" as ")[0] for head, _ in lines_of(out["trace"])]
        self.assertEqual(heads[0], "entry")
        words = [f"e{k} w{word} py.{arm}" for k, (word, arm) in enumerate(out["entries"])]
        # The peeled iteration, then the loop's header and the loop: in each,
        # every entry that gave instructions has one line, in log order
        header = heads.index("entry", 1)
        for entries in (heads[1:header], heads[header + 1:]):
            self.assertEqual(entries, [w for w in words if w in entries])
            self.assertEqual(len(entries), len(set(entries)))

    def test_full_dump_names_macro_chains(self):
        out = probe("list_walk(list(range(20)))")
        self.assertIsNotNone(out["full"], out["why"])
        # One line per instruction; ForIter.List's bound test comes from its
        # list_step macro
        self.assertGreater(len(out["full"].splitlines()), len(out["trace"].splitlines()))
        self.assertRegex(out["full"], r"py\.ForIter\.\w+( as ForIter\.List)?: "
                                      r"\(obj\.ListStep\) .*arith\.LtU")

    def test_loop_carried_homes_are_phis(self):
        out = probe("int_counter(20)")
        # i is written in the loop; n and the constants are only read
        self.assertEqual(len(phis(out["trace"])), 1)

    def test_int_counter_phi_is_an_int_with_no_counts(self):
        # The counter's home is guarded an inline int where the loop first
        # reads it (its logged tag), and the iteration leaves a scaled int
        # there, so its phi carries the scaled int and owns no count: the
        # trace duplicates and closes nothing
        out = probe("int_counter(20)")
        dump = out["trace"]
        self.assertIsNotNone(dump, out["why"])
        (phi,) = phis(dump).values()
        self.assertTrue(phi.endswith(": scaled"), phi)
        self.assertNotIn("own.Dup", dump)
        self.assertNotIn("own.Close", dump)

    def test_temporaries_are_not_loop_carried(self):
        # attribute_read's two temporaries (the local's copy and the
        # attribute) are written and cleared in each iteration: they are
        # NULL at the header, with no phi; total and i are the phis
        out = child("""
            out = probe(attribute_read, 20, Point(3))
            print(repr((out, attribute_read.__code__.co_varnames)))
        """)
        out, names = out
        dump = out["trace"]
        self.assertIsNotNone(dump, out["why"])
        carried = phis(dump)
        self.assertEqual(sorted(carried),
                         sorted([names.index("total"), names.index("i")]))
        for phi in carried.values():
            self.assertTrue(phi.endswith((": int uncounted", ": scaled")), phi)

    def test_attribute_owners_balance_in_the_trace(self):
        # The installed trace reads an object attribute into a local in each
        # iteration (a duplicate, and a close of the local's old value):
        # its count is the same after the runs
        got = child("""
            o = object()
            p = Point(o)
            r = attribute_hold(20, p)
            del r
            before = sys.getrefcount(o)
            start = exits(attribute_hold)
            a = attribute_hold(1000, p)
            b = attribute_hold(1000, p)
            c = attribute_hold(1000, p)
            same = a is o and b is o and c is o
            del a, b, c
            print(repr((before, sys.getrefcount(o), exits(attribute_hold) - start, same)))
        """)
        before, after, entered, same = got
        self.assertTrue(same)
        self.assertGreater(entered, 0)
        self.assertEqual(after, before)


    GLOBAL_LOOPS = """
        LIMIT = 9
        KEEP = object()

        def global_int(n):
            s = 0
            for i in range(n):
                s += LIMIT
            return s

        def global_object(n):
            v = None
            for i in range(n):
                v = KEEP
            return v is KEEP
    """

    def test_module_global_reads_compile_and_balance(self):
        # GlobalRead.Module reads the global's borrowed word and duplicates
        # it into the local: an inline int needs no count, an object takes
        # one that the next iteration's close of the local returns.  (The
        # loops are defined here, not in PRELUDE, whose contents the
        # differential tests' forced-exit schedules depend on.)
        got = child(textwrap.dedent(self.GLOBAL_LOOPS) + textwrap.dedent("""
            global_object(20)
            before = sys.getrefcount(KEEP)
            start = exits(global_object) + exits(global_int)
            same = global_object(1000) and global_object(1000)
            total = global_int(1000)
            print(repr((before, sys.getrefcount(KEEP), total,
                        exits(global_object) + exits(global_int) - start, same)))
        """))
        before, after, total, entered, same = got
        self.assertTrue(same)
        self.assertEqual(total, 9000)
        self.assertGreater(entered, 0)
        self.assertEqual(after, before)
        for fn in ("global_int", "global_object"):
            with self.subTest(fn=fn):
                why = child(textwrap.dedent(self.GLOBAL_LOOPS) + textwrap.dedent(f"""
                    print(repr(probe({fn}, 100)["why"]))
                """))
                self.assertEqual(why, "")


@JIT
class SettledCaseTests(unittest.TestCase):
    """Every case of §6.3's table is settled from the log"""

    def test_tag_tests_by_logged_tags(self):
        # The kind guards come before the loop; the arms' tests fold
        out = probe("int_counter(20)")
        dump = out["trace"]
        self.assertIsNotNone(dump, out["why"])
        self.assertTrue(any("val.BothInlineInt" in i for i in preamble(dump)))
        # The backedge guards the kinds the phis carry; no arm tests a tag
        arms = [ins for head, body in lines_of(dump)[:-1] if head != "entry" for ins in body]
        self.assertFalse(any("val.BothInlineInt" in i for i in arms), dump)

    def test_type_and_shape_guards_by_recipe(self):
        out = probe("attribute_read(20, Point(3))")
        dump = out["trace"]
        self.assertIsNotNone(dump, out["why"])
        body = loop_body(dump)
        # The type's version against the recipe's, the shape against its
        # aux, both constants of the feedback
        self.assertTrue(any("Type.version" in i for i in body + preamble(dump)))
        self.assertTrue(any("InlineValues.shape" in i for i in body + preamble(dump)))
        # Feedback readers fold: no load of the entry
        self.assertNotIn("AttrEntry", dump)

    def test_bounds_tests_by_the_edge(self):
        out = probe("list_walk(list(range(20)))")
        self.assertIsNotNone(out["trace"], out["why"])
        self.assertTrue(any("arith.LtU" in i for i in loop_body(out["trace"])))

    def test_macro_false_exit_is_a_guard(self):
        # obj.ListInBounds leaves by `cf.Exit false` on a negative folded
        # index, which the caller's check turns into a miss: that edge is
        # not the logged path, and the trace guards against it
        out = probe("list_index(list(range(20)), 20)")
        self.assertIsNotNone(out["trace"], out["why"])
        line = next(body for head, body in lines_of(out["trace"])
                    if head.endswith("as GetItem.ListIndex_TLL") or
                    head.endswith("py.GetItem.ListIndex_TLL"))
        self.assertTrue(any("arith.FoldFromEnd" in i for i in line))
        self.assertEqual(sum("core.Guard" in i for i in line), 3, line)

    def test_branch_words_by_the_edge(self):
        # The branch word guards the direction the log took
        taken = probe("branching(20, 20)")
        fell = probe("branching(20, 0)")
        self.assertEqual((taken["result"], fell["result"]), ((20, 0), (0, 20)))
        self.assertIsNotNone(taken["trace"], taken["why"])
        self.assertIsNotNone(fell["trace"], fell["why"])
        self.assertNotEqual(loop_body(taken["trace"]), loop_body(fell["trace"]))

    def test_overflow_by_the_fused_guard(self):
        # arith.AddChecked follows its fits case and exits on overflow
        out = probe("adding(20)")
        self.assertEqual(out["result"], 60)
        self.assertIsNotNone(out["trace"], out["why"])
        self.assertTrue(any(re.search(r"arith\.AddChecked .* #0 \[before", i)
                            for i in loop_body(out["trace"])), out["trace"])

    def test_overflow_taken_by_the_log_is_refused(self):
        # The add overflows the inline range in the recorded iteration: the
        # next entry's tag class of the destination is an object's.  Use 4
        # iterations so the refused backoff (threshold 1 -> 2) cannot start a
        # second recording on the final backedge regardless of startup rng.
        out = probe("overflowing(4)")
        self.assertIsNone(out["trace"])
        self.assertIn("overflow or NaN", out["why"])

    def test_nan_by_the_fused_guard(self):
        # val.FloatWord follows its hit case: a NaN result exits
        out = probe("float_accumulator(20)")
        self.assertIsNotNone(out["trace"], out["why"])
        self.assertTrue(any(re.search(r"val\.FloatWord .* #0 \[before", i)
                            for i in loop_body(out["trace"])), out["trace"])

    def test_entered_callee_is_inlined(self):
        # The log entered the callee: the call's template enters its level,
        # which stays virtual, the callee's words compile against its
        # homes, and its return pops it: no frame is built or retired, and
        # the callee does not poll
        out = probe("calling_loop(20)")
        self.assertEqual(out["status"], "closed")
        self.assertIsNotNone(out["trace"], out["why"])
        body = "\n".join(loop_body(out["trace"]))
        self.assertIn("f1:virtual", body)
        for row in ("frame.Allocate", "frame.Materialize", "own.RetireFixed",
                    "frame.Unobserved", "call.Native"):
            self.assertNotIn(row, body)
        self.assertEqual(body.count("trace.PollGuard"), 2)

    def test_chain_stays_virtual(self):
        # Two inlined levels: both stay virtual, and their room and depth
        # guards read only invariants, which peeling takes out of the loop
        out = probe("chained_loop(20)")
        self.assertIsNotNone(out["trace"], out["why"])
        body = "\n".join(loop_body(out["trace"]))
        self.assertIn("f2:virtual", body)
        self.assertNotIn("frame.Materialize", body)
        loop = "\n".join(i for _, ins in loop_lines(out["trace"]) for i in ins)
        self.assertNotIn("Thread.datastack_top", loop)
        self.assertNotIn("Thread.recursion_limit", loop)

    def test_escape_materializes(self):
        # A row that may run Python materializes the level before it, and
        # the frame then returns as a real frame
        out = probe("escaping_loop(20)")
        self.assertIsNotNone(out["trace"], out["why"])
        body = loop_body(out["trace"])
        materialize = [k for k, i in enumerate(body) if "frame.Materialize" in i]
        flush = [k for k, i in enumerate(body) if "trace.Flush" in i]
        self.assertTrue(materialize, body)
        self.assertLess(materialize[0], flush[0])
        self.assertTrue(any("own.RetireFixed" in i for i in body))

    def test_callee_refused_inside_runs_residually(self):
        # A word of the callee refuses: the compilation runs again with the
        # call as a nested activation (the generic arm's native call) after
        # a C stack guard, and the callee's entries are not compiled
        out = probe("framing_loop(20)")
        self.assertEqual(out["status"], "closed")
        self.assertIsNotNone(out["trace"], out["why"])
        body = "\n".join(loop_body(out["trace"]))
        self.assertIn("py.Call.Exact as Call.Generic", out["trace"])
        self.assertIn("core.CStackOk", body)
        self.assertIn("call.ResidualPython", body)
        self.assertNotIn("f1:", body)


@JIT
class GenericArmTests(unittest.TestCase):
    def test_generic_arm_expands_the_admitted_candidate(self):
        # The loop is recorded before its words specialise: the add runs as
        # Add.Generic and the iteration as ForIter.Generic.  The logged
        # facts (both inline ints, a range iterator) admit Add.Int and
        # ForIter.Range, and Add.Int's tag test folds against the guarded
        # kinds
        out = probe("adding(20)")
        self.assertIsNotNone(out["trace"], out["why"])
        heads = {h.partition(" as ")[0].split()[-1]: h for h, _ in lines_of(out["trace"])}
        self.assertIn("as Add.Int", heads["py.Add.Generic"])
        self.assertIn("as ForIter.Range", heads["py.ForIter.Generic"])
        line = next(body for head, body in lines_of(out["trace"]) if "py.Add.Generic" in head)
        self.assertTrue(any("arith.AddChecked" in i for i in line))
        self.assertFalse(any("val.BothInlineInt" in i for i in line))

    def test_a_missed_arm_is_logged_as_the_generic_arm(self):
        # The site specialises for the first cell's class; the recorded
        # iteration meets the second cell's, so the call's function-version
        # guard misses and the generic arm runs it.  The callee it enters is
        # an exact call's, so the log holds the word as Call.Exact with a
        # record of that callee in place of the site's entry (which names
        # the first cell's); a callee that is no exact call's stays
        # Call.Generic (test_callee_with_defaults_is_opaque)
        out = child("""
            class Cell1:
                def execute(self):
                    return 1

            class Cell2:
                def execute(self):
                    return 2

            class Cell3:
                def execute(self):
                    return 3

            def dispatching(cells):
                total = 0
                for c in cells:
                    total += c.execute()
                return total

            print(repr(probe(dispatching, [Cell1(), Cell2(), Cell1(), Cell3(), Cell2()] * 4)))
        """)
        self.assertEqual(out["result"], 9 * 4)
        self.assertEqual(out["status"], "closed")
        self.assertIsNotNone(out["trace"], out["why"])
        arms = [arm for _, arm in out["entries"]]
        self.assertIn("Call.Exact", arms)
        self.assertNotIn("Call.Generic", arms)

    def test_candidate_of_another_family_with_the_same_operands(self):
        # An in-place add of a local starts on AppendText.Generic, whose
        # adaptation installs Binary's arms
        out = probe("int_counter(20)")
        self.assertIsNotNone(out["trace"], out["why"])
        self.assertIn("py.AppendText.Generic as Binary.Int", out["trace"])


# A loop whose words' templates expand per element or read feedback
# fields; each test checks that it compiles, that the installed trace gives
# the interpreter's result and leaves the counts as they were, and that its
# exits restore the frame
COVERAGE = """
    def balance(fn, args, n, watched, want):
        # (whether three long runs give want, the exits their traces took,
        # the change in watched's count once the results are gone)
        r = fn(*args)
        del r
        before = sys.getrefcount(watched)
        start = exits(fn)
        results = [fn(n, *args[1:]) for _ in range(3)]
        entered = exits(fn) - start
        right = all(r == want for r in results)
        del results
        return right, entered, sys.getrefcount(watched) - before
"""


@JIT
class CoverageTests(unittest.TestCase):
    def run_loop(self, setup, call):
        return child(textwrap.dedent(COVERAGE) + textwrap.dedent(setup) +
                     f"\nprint(repr({call}))")

    def test_unpack_of_a_tuple(self):
        # Unpack.Tuple's span has the word's count: its publish writes
        # each element's home and closes the old values after the point
        got = self.run_loop("""
            o = object()
            out = probe(unpacking, 20, (o, "s"))
            r = balance(unpacking, (20, (o, "s")), 1000, o, (o, "s"))
        """, "(out['trace'] is not None, out['why'], r)")
        compiled, why, (right, entered, delta) = got
        self.assertTrue(compiled, why)
        self.assertTrue(right)
        self.assertGreater(entered, 0)
        self.assertEqual(delta, 0)

    def test_build_of_a_tuple(self):
        # Build.Tuple's size folds to its span's count (the allocator sets
        # it), so each element is an init of the new tuple
        got = self.run_loop("""
            o = object()
            out = probe(tuple_building, 20, o)
            r = balance(tuple_building, (20, o), 1000, o, (o, 999))
        """, "(out['trace'] is not None, out['why'], r)")
        compiled, why, (right, entered, delta) = got
        self.assertTrue(compiled, why)
        self.assertTrue(right)
        self.assertGreater(entered, 0)
        self.assertEqual(delta, 0)

    def test_class_attribute_by_its_guarded_feedback(self):
        # GetAttr.NonDescriptorValues reads the class attribute from its
        # entry's guarded field, which the compiler reads as a constant
        got = self.run_loop("""
            Holder.k = o = object()
            out = probe(class_read, 20, Holder())
            r = balance(class_read, (20, Holder()), 1000, o, o)
        """, "(out['trace'] is not None, out['why'], "
             "'GetAttr.NonDescriptorValues' in out['trace'], r)")
        compiled, why, arm, (right, entered, delta) = got
        self.assertTrue(compiled, why)
        self.assertTrue(arm)
        self.assertTrue(right)
        self.assertGreater(entered, 0)
        self.assertEqual(delta, 0)

    def test_list_store_under_the_lock(self):
        # SetItem.ListIndex's lock folds in the GIL build, and its bounds
        # test under the lock is the arm's, which the trace has passed.  An
        # index past the end exits at the bounds guard and the interpreter
        # raises.
        got = self.run_loop("""
            o = object()
            out = probe(list_store, [None] * 20, 20, 1)
            before = sys.getrefcount(o)
            start = exits(list_store)
            items = list_store([None] * 1000, 1000, o)
            stored = items.count(o)
            del items
            try:
                list_store([None] * 10, 11, o)
            except IndexError:
                raised = True
            r = (stored, raised, exits(list_store) - start, sys.getrefcount(o) - before)
        """, "(out['trace'] is not None, out['why'], r)")
        compiled, why, (stored, raised, entered, delta) = got
        self.assertTrue(compiled, why)
        self.assertEqual(stored, 1000)
        self.assertTrue(raised)
        self.assertGreaterEqual(entered, 2)
        self.assertEqual(delta, 0)


# Loops whose words call rows that pass more than a word (rop_jit_ops):
# each is recorded once its words have adapted (the threshold is 40)
COPIES = COVERAGE + """
    t.trace_configure(40, 0)

    class A:
        def m(self):
            return 1

    class B:
        def m(self):
            return 2

    def call_m(o):
        return o.m()

    def poly_calls(n, a, b):
        r = 0
        for i in range(n):
            r += call_m(a)
            r += call_m(b)
        return r

    class Slotted:
        __slots__ = ("x",)

    def slot_store(n, p, v):
        for i in range(n):
            p.x = v
        return p.x

    def list_unpacking(n, items):
        a = b = None
        for i in range(n):
            a, b = items
        return a, b

    def long_unpacking(n, items):
        a = None
        for i in range(n):
            a, *_, b = items
        return a

    def items_17(n, items):
        a = None
        for i in range(n):
            (a, b2, b3, b4, b5, b6, b7, b8, b9, b10, b11, b12, b13, b14, b15, b16,
             b17) = items
        return a

    class Point:
        def __init__(self):
            self.x = 0

    def shape_store(n, p, v):
        for i in range(n):
            p.x = v
        return p.x

    class Sub(list):
        pass

    def member(n, c, item):
        r = 0
        for i in range(n):
            if item in c:
                r += 1
        return r

    def equal(n, x, y):
        r = 0
        for i in range(n):
            if x == y:
                r += 1
        return r

    def subset(n, x, y):
        r = 0
        for i in range(n):
            if x <= y:
                r += 1
        return r

    class Truthy:
        def __bool__(self):
            return True

    def temporaries(n, o):
        return [(o, i)[0] for i in range(n)]

    def truth(n, x):
        r = 0
        for i in range(n):
            if x:
                r += 1
        return r

    def subclass_walk(n, o):
        r = None
        for x in Sub([o] * n):
            r = x
        return r

    for _ in range(100):
        call_m(A()), call_m(B())
"""


def check_loop(case, call, balance, arm):
    """call's loop compiles with arm in its trace, and balance's runs give
    the result with the watched object's count unchanged"""
    fn = call.partition(",")[0]
    got = child(textwrap.dedent(COPIES) + textwrap.dedent(f"""
        out = probe({call})
        r = balance({fn}, {balance})
        print(repr((out['trace'] is not None, out['why'],
                    {arm!r} in (out['trace'] or ''), r)))
    """))
    compiled, why, has_arm, (right, entered, delta) = got
    case.assertTrue(compiled, why)
    case.assertTrue(has_arm)
    case.assertTrue(right)
    case.assertGreater(entered, 0)
    case.assertEqual(delta, 0)


@JIT
class CallTests(unittest.TestCase):
    """Rows that write a struct to a slot, take one by value, give a span
    that may hold its container, a second payload word or a name compile,
    give the interpreter's result and keep counts balanced (rop_jit_ops)"""

    def check(self, call, balance, arm):
        check_loop(self, call, balance, arm)

    def test_poly_method_recipe_in_a_slot(self):
        # fb.PolyMethod writes the recipe of the receiver's row to a
        # core.Slot; the arm's fb.Load of it loads from the slot
        self.check("poly_calls, 100, A(), B()",
                   "(100, a := A(), B()), 1000, a, 3000", "GetMethod.PolyMethod")

    def test_attribute_store_to_a_slot(self):
        # AttrWrite.Slot's slow path calls obj.ValueSetattr with the
        # code's name object
        self.check("slot_store, 100, Slotted(), 1",
                   "(100, Slotted(), o := object()), 1000, o, o", "AttrWrite.Slot")

    def test_shape_store_takes_the_stored_owner(self):
        # obj.StoreFilledSlot stores to InlineValues.values, an owned field:
        # the store takes the value's count and closes the one it replaces
        self.check("shape_store, 100, Point(), 1",
                   "(100, Point(), o := object()), 1000, o, o", "AttrWrite.Shape")

    def test_list_unpack_items(self):
        # obj.ListSpan gives the list's items: the publish duplicates them
        self.check("list_unpacking, 100, [1, 2]",
                   "(100, [o := object(), 's']), 1000, o, (o, 's')", "Unpack.List")

    def test_list_unpack_that_holds_a_copy(self):
        # Seventeen items are more than a park: obj.ListCopyItems gives
        # the items of a tuple that it holds, which the publish closes
        self.check("items_17, 100, list(range(17))",
                   "(100, [o := object()] * 17), 1000, o, o", "Unpack.List")

    def test_indexed_step_second_word(self):
        # obj.IndexedStep's item case has the item and the next cursor,
        # which the out slot holds
        self.check("subclass_walk, 100, 1",
                   "(100, o := object()), 1000, o, o", "ForIter.Indexed")


# nbody's advance (pyjit/bench/internal/kernels/nbody.py), its exact list and
# tuple unpacks over two bodies, and the sum loop of the branchy micro
# benchmark
LIST_LOOPS = """
def advance(dt, n, bodies, pairs):
    for i in range(n):
        for (([x1, y1, z1], v1, m1),
             ([x2, y2, z2], v2, m2)) in pairs:
            dx = x1 - x2
            dy = y1 - y2
            dz = z1 - z2
            mag = dt * ((dx * dx + dy * dy + dz * dz) ** (-1.5))
            b1m = m1 * mag
            b2m = m2 * mag
            v1[0] -= dx * b2m
            v1[1] -= dy * b2m
            v1[2] -= dz * b2m
            v2[0] += dx * b1m
            v2[1] += dy * b1m
            v2[2] += dz * b1m
        for (r, [vx, vy, vz], m) in bodies:
            r[0] += dt * vx
            r[1] += dt * vy
            r[2] += dt * vz

def system():
    bodies = [([0.0, 0.0, 0.0], [0.0, 0.0, 0.0], 39.47),
              ([4.84, -1.16, -0.10], [0.61, 2.81, -0.03], 0.04),
              ([8.34, 4.12, -0.40], [-1.01, 1.83, 0.01], 0.01)]
    pairs = [(bodies[i], bodies[j]) for i in range(3) for j in range(i + 1, 3)]
    return bodies, pairs

def straight(data):
    a = 0
    for x in data:
        a += x
    return a

def enumerating(items):
    s = 0
    for i, x in enumerate(items):
        s += i * x
    return s

def run():
    bodies, pairs = system()
    advance(0.01, 2000, bodies, pairs)
    sums = [straight(list(range(1000))) for _ in range(50)]
    return (repr(bodies), sums[-1], enumerating(list(range(3000))),
            [e[0] for f in (advance, straight, enumerating)
             for e in t.trace_entries(f.__code__)])
"""


@JIT
class VisibleListTests(unittest.TestCase):
    """The list and tuple bodies are visible: a trace of a list loop, an
    index, an exact-length unpack or an enumerate over a list calls no
    list leaf and flushes nothing"""

    def test_loops_give_the_interpreters_results(self):
        script = "import _testinternalcapi as t\n" + textwrap.dedent(LIST_LOOPS) + \
            "print(repr(run()))\n"
        def run(**env):
            res = script_helper.assert_python_ok("-c", script, __isolated=False, **env)
            return ast.literal_eval(res.out.decode().splitlines()[-1])
        want = run(PYTHON_JIT="off")
        for jit, trace in (("on", "on"), ("on", "always"), ("always", "always")):
            with self.subTest(jit=jit, trace=trace):
                kw = {"PYTHON_JIT": jit, "PYTHON_TRACE": trace}
                if jit == "on":
                    kw["PYTHON_JIT_WARMUP"] = "512"
                got = run(**kw)
                self.assertEqual(got[:3], want[:3])
                # Each of the three functions has an installed trace
                self.assertGreaterEqual(len(got[3]), 3, got[3])

    def check(self, call, arm):
        out = child(textwrap.dedent(LIST_LOOPS) + f"print(repr(probe({call})))")
        self.assertIsNotNone(out["trace"], out["why"])
        self.assertIn(arm, out["trace"])
        self.assertNotIn("trace.Flush", out["trace"])
        self.assertEqual(re.findall(r"leaf\.(?:list|tuple)_\w+", out["trace"]), [])
        return out

    def test_list_walk(self):
        self.check("list_walk, list(range(20))", "ForIter.List")

    def test_list_index(self):
        self.check("list_index, list(range(20)), 20", "GetItem.ListIndex")

    def test_exact_length_list_unpack(self):
        self.check("unpacking, 20, [1, 's']", "Unpack.List")

    def test_tuple_unpack(self):
        self.check("unpacking, 20, (1, 's')", "Unpack.Tuple")

    def test_enumerate_over_a_list(self):
        # The enumerate's step is a body in line, and a pair that the loop
        # unpacks at once is never built: no call, no flush, no drain.  The
        # default mode records the loop once its word is ForIter.Slot.
        script = "import _testinternalcapi as t\n" + textwrap.dedent(LIST_LOOPS) + \
            textwrap.dedent("""
            enumerating(list(range(3000)))
            print(repr(t.trace_compile_last()["trace"]))
            """)
        res = script_helper.assert_python_ok("-c", script, __isolated=False,
                                             PYTHON_JIT="on", PYTHON_JIT_WARMUP="512",
                                             PYTHON_TRACE="on")
        trace = ast.literal_eval(res.out.decode().splitlines()[-1])
        self.assertIsNotNone(trace)
        self.assertIn("ForIter.Slot", trace)
        self.assertIn("Enumerate.index", trace)
        for absent in ("obj.SlotStep", "obj.AllocTuple", "Tuple.items", "frame.DrainFinalizers",
                       "trace.Flush"):
            self.assertNotIn(absent, trace)


REENTRY_LOOPS = """
class Holder:
    def __init__(self, x):
        self.x = x

def appending_calls(n, h, out):
    # list.append is a bound body that the trace expands in line (its guards
    # and stores): no call, so nothing is stored for it
    total = 0
    for i in range(n):
        a = h.x
        out.append(i)
        b = h.x
        total += a + b
    return total

def python_calls(n, h, items):
    # sum() of a list here is a call that may run Python (PYTHON)
    total = 0
    for i in range(n):
        a = h.x
        k = sum(items)
        b = h.x
        total += a + b + k
    return total

log = []

class Mortal:
    def __init__(self, i):
        self.i = i
    def __del__(self):
        log.append(self.i)

def dying(n):
    # Each rebinding of x closes the last Mortal: its finalizer runs before
    # the next statement reads the log
    seen = []
    x = None
    for i in range(n):
        x = Mortal(i)
        seen.append(log[-1] if log else None)
    return seen

def mortal_local(i):
    m = Mortal(i)
    return i

def returning(n):
    # Each inlined return retires a frame whose local is a Mortal: its
    # finalizer runs once the result is delivered, before the caller's next
    # statement reads the log
    seen = []
    for i in range(n):
        mortal_local(i)
        seen.append(log[-1] if log else None)
    return seen
"""


def flushes(dump):
    """The window of each trace.Flush in a dump (_PyTraceFlushKind: 0 every
    frame, 1 a call's window, 2 the retiring frame)"""
    return [int(m.group(1) or 0) for m in re.finditer(r"trace\.Flush(?: #(\d))? \[", dump)]


@JIT
class ReentryClassTests(unittest.TestCase):
    """A call materializes what its re-entry class requires (the op table's
    reentry, from the declared effects; trace_expand.c after_call): a frame
    reader stores only its call's window, a call that runs Python flushes
    every frame and is followed by the finalizer queue's test and the
    disturbed guards, and no call is followed by a poll.  A body that a
    trace expands in line is no call and flushes nothing."""

    def probe(self, call):
        out = child(REENTRY_LOOPS + f"print(repr(probe({call})))")
        self.assertIsNotNone(out["trace"], out["why"])
        return out

    def second_read(self, dump):
        """The instructions of the second h.x of the peeled iteration (the
        loop hoists what does not vary)"""
        lines = lines_of(dump)
        last = max(i for i, (head, _) in enumerate(lines) if head == "entry")
        reads = [body for head, body in lines[:last] if "GetAttr" in head]
        self.assertEqual(len(reads), 2, dump)
        return reads[1]

    def test_an_inline_body_stores_nothing_for_a_window(self):
        out = self.probe("appending_calls, 30, Holder(2), []")
        self.assertEqual(out["result"], 30 * 4)
        code = compile(REENTRY_LOOPS, "", "exec").co_consts
        total = next(c for c in code if getattr(c, "co_name", "") == "appending_calls"
                     ).co_varnames.index("total")
        # No call, so no flush of any window; total is dirty and is never
        # stored: no snapshot lists it committed (s3~)
        self.assertEqual(flushes(out["trace"]), [], out["trace"])
        self.assertIn("obj.ListPlaceItem", out["trace"])
        self.assertNotRegex(out["trace"], rf"(?<![.\w])s{total}~")
        self.assertRegex(out["trace"], rf"(?<![.\w])s{total}=")

    def test_a_call_that_runs_no_python_keeps_facts_and_does_not_poll(self):
        out = self.probe("appending_calls, 30, Holder(2), []")
        # The second read of h.x is the first's: append writes no
        # attribute of h
        self.assertEqual([ins for ins in self.second_read(out["trace"])
                          if "obj.LoadField" in ins], [])
        # The peeled iteration may check the observer-switch bit (#256) after
        # closing a bound-method temp, but the loop body must not check
        # Thread.eval_breaker and no finalizer-queue (#512) check is emitted.
        loop_text = "\n".join("; ".join(body) for _, body in loop_lines(out["trace"]))
        self.assertNotIn("Thread.eval_breaker", loop_text)
        self.assertNotIn("core.Const #512", out["trace"])
        self.assertNotIn("frame.DrainFinalizers", out["trace"])
        polls = [head for head, body in lines_of(out["trace"])
                 if any("trace.PollGuard" in ins for ins in body)]
        self.assertTrue(polls)
        self.assertTrue(all("Jump" in head for head in polls), polls)

    def test_a_python_call_flushes_tests_the_queue_and_kills_facts(self):
        out = self.probe("python_calls, 30, Holder(2), [1, 2]")
        self.assertEqual(out["result"], 30 * 7)
        dump = out["trace"]
        self.assertIn(0, flushes(dump))
        line = next(body for head, body in loop_lines(dump) if "Call.BuiltinFast" in head)
        text = "; ".join(line)
        call = text.index("call.CValue")
        self.assertIn("trace.Flush [", text[:call])
        # The queue's test, whose exit drains, in place of a drain call; then
        # the frame's disturbed guard, both through the continuation
        self.assertNotIn("frame.DrainFinalizers", dump)
        after = text[call:]
        self.assertRegex(after, r"thread\.Load Thread\.eval_breaker %0; "
                                r"(%\d+ = core\.Const #512; )?%\d+ = arith\.And")
        self.assertRegex(after, r"Frame\.flags[^\[]*core\.Guard %\d+ \[cont ")
        # The second read of h.x loads again: the call may have written it
        self.assertTrue([ins for ins in self.second_read(dump) if "obj.LoadField" in ins])

    def test_a_virtual_return_closes_and_tests_the_queue(self):
        # A callee that stays virtual returns with no flush and no
        # retirement: its owners close, and the queue's test follows the
        # deliver, exiting at the caller's next word
        out = probe("calling_loop(30)")
        self.assertIsNotNone(out["trace"], out["why"])
        self.assertEqual(flushes(out["trace"]), [], out["trace"])
        full = out["full"]
        self.assertNotIn("own.RetireFixed", full)
        self.assertRegex(full, r"own\.DrainFence \[at w")

    def test_an_inlined_return_stores_its_frame_and_tests_the_queue(self):
        # A materialized callee's retirement drains per-slot finalizers
        # (effects(releases)): the flush before it stores all active frames so
        # any finalizer observes consistent caller state, and both the switch
        # guard and the finalizer queue test follow the retirement.
        out = probe("escaping_loop(30)")
        self.assertIsNotNone(out["trace"], out["why"])
        self.assertIn(0, flushes(out["trace"]), out["trace"])
        full = out["full"].splitlines()
        retire = next(i for i, ins in enumerate(full) if "own.RetireFixed" in ins)
        flush = max(i for i in range(retire) if "trace.Flush" in full[i])
        self.assertIn("trace.Flush [", full[flush])
        after = "\n".join(full[retire:retire + 14])
        self.assertRegex(after, r"thread\.Load Thread\.eval_breaker %0\n"
                                r"(.*core\.Const #256\n)?.*arith\.And")
        self.assertRegex(after, r"core\.Guard %\d+ \[cont w")
        self.assertRegex(after, r"core\.Guard %\d+ \[at w")

    def test_a_returning_frames_finalizer_runs_before_the_next_word(self):
        # What the retirement queued drains after the deliver (the
        # interpreter's Return.Empty, the trace's queue test and its exit)
        script = textwrap.dedent(PRELUDE) + NO_SIDES + REENTRY_LOOPS + textwrap.dedent("""
            print(repr(returning(40)))
        """)
        def run(**env):
            res = script_helper.assert_python_ok("-c", script, __isolated=False, **env)
            return ast.literal_eval(res.out.decode().splitlines()[-1])
        want = run(PYTHON_JIT="off")
        self.assertEqual(want, list(range(40)))
        for jit, trace in (("on", "always"), ("always", "always"), ("on", "on"),
                           ("always", "exits")):
            with self.subTest(jit=jit, trace=trace):
                self.assertEqual(run(PYTHON_JIT=jit, PYTHON_TRACE=trace), want)

    def test_a_draining_close_runs_the_finalizer_at_the_word(self):
        # own.Close at zero tests the queue and leaves the trace there, and
        # the exit drains: each finalizer runs before the next statement
        script = textwrap.dedent(PRELUDE) + NO_SIDES + REENTRY_LOOPS + textwrap.dedent("""
            print(repr(dying(40)))
        """)
        def run(**env):
            res = script_helper.assert_python_ok("-c", script, __isolated=False, **env)
            return ast.literal_eval(res.out.decode().splitlines()[-1])
        want = run(PYTHON_JIT="off")
        self.assertEqual(want, [None] + list(range(39)))
        for jit, trace in (("on", "always"), ("always", "always"), ("on", "on")):
            with self.subTest(jit=jit, trace=trace):
                self.assertEqual(run(PYTHON_JIT=jit, PYTHON_TRACE=trace), want)


@JIT
class LeafCaseTests(unittest.TestCase):
    """A leaf whose cases reach a common exit and whose raise is cold: the
    case trail settles the case, and the trace guards the raise"""

    def check(self, call, balance, arm):
        check_loop(self, call, balance, arm)

    def test_set_contains(self):
        self.check("member, 100, {1}, 1",
                   "(100, {o := object()}, o), 1000, o, 1000", "TestBranch.Set")

    def test_sequence_contains(self):
        self.check("member, 100, (1, 2), 2",
                   "(100, (1, o := object()), o), 1000, o, 1000", "TestBranch.Sequence")

    def test_dict_contains(self):
        self.check("member, 100, {1: 2}, 1",
                   "(100, {(o := object()): 2}, o), 1000, o, 1000", "TestBranch.Dict")

    def test_a_relation_of_sets_is_not_membership(self):
        # TestBranch.Set, Dict and Sequence test membership: they are the
        # candidates of a word whose test is CONTAINS only, and a set
        # relation (==, <=) of a generic word runs the generic arm
        for call, balance in [
            ("equal, 100, frozenset([1]), frozenset([1])",
             "(100, o := frozenset([object()]), frozenset(o)), 1000, o, 1000"),
            ("subset, 100, {1}, {1, 2}",
             "(100, o := {object()}, set(o)), 1000, o, 1000"),
        ]:
            with self.subTest(call):
                check_loop(self, call, balance, "TestBranch.Generic:")

    def test_list_append_after_a_take(self):
        # obj.ListAppend's allocation failure is a case the arm does not
        # name; after the take of a temporary it leaves by a continuation
        self.check("temporaries, 100, 1",
                   "(100, o := object()), 1000, o, [o] * 1000", "AddElement.Append")

    def test_slot_truth(self):
        # val.SlotTruth's cases are value_truth's (BranchTruth.Generic),
        # whose word adapts too soon for a test's loop to log it
        self.check("truth, 100, Truthy()",
                   "(100, o := Truthy()), 1000, o, 1000", "BranchTruth.Slot")


@JIT
class SelectionTests(unittest.TestCase):
    """A generic word's candidate is selected only when the logged facts
    satisfy facts that decide its admission (jit.md §6.3): a fact the log
    lacks, or a leaf type test that declares none, does not admit"""

    def test_a_dict_container_does_not_admit_set_membership(self):
        # The membership word's log, replayed as if the word held its
        # generic arm: a dict container fails obj.ExactAnySet, which
        # @exact_any_set decides, so TestBranch.Set_CONTAINS is not chosen
        # (it would exit at its guard every iteration).  A set container
        # satisfies it, and still does not select it: the candidate settles
        # its leaf's cases from the case trail, and a generic word's log
        # holds the generic arm's trail (test_trace_admission has the
        # candidates that facts select)
        got = child(textwrap.dedent(COPIES) + textwrap.dedent("""
            out = probe(member, 100, {1: 2}, 1)
            log = t.trace_log_save()
            entries = t.trace_last_log()["entries"]
            k = next(k for k, e in enumerate(entries)
                     if e["arm"].startswith("TestBranch."))
            container = next(i for e, i, operand, _, _ in log.facts()
                             if e == k and operand == "y")
            generic = log.with_arm(k, "TestBranch.Generic")
            as_dict = t.trace_compile_last(True, generic)
            as_set = t.trace_compile_last(True, generic.with_fact(k, container, type=set))
            print(repr((entries[k]["arm"], as_dict["trace"] or "", as_dict["why"],
                        as_set["trace"] or "")))
        """))
        arm, as_dict, why, as_set = got
        self.assertEqual(arm, "TestBranch.Dict_CONTAINS")
        self.assertNotIn("Set_CONTAINS", as_dict)
        self.assertNotIn("Set_CONTAINS", why)
        self.assertNotIn("Set_CONTAINS", as_set)

    def test_a_candidate_without_admission_facts_is_not_chosen(self):
        # deltablue's OrderedCollection(list) indexed by a generic word
        # (unit RF): GetItem.Getitem's only test declares no facts, so the
        # log's facts do not select it, and no candidate stays to expand
        got = child(textwrap.dedent("""
            class Items(list):
                pass

            def indexing(n, items):
                total = 0
                for i in range(n):
                    total = total + items[0]
                return total

            out = probe(indexing, 100, Items([1]))
            print(repr(([a for _, a in out["entries"] if a.startswith("GetItem.")],
                        out["trace"] or "", out["why"])))
        """))
        arms, trace, why = got
        self.assertEqual(arms, ["GetItem.Generic"])
        self.assertNotIn("GetItem.Getitem", trace + why)
        self.assertIn("call.ResidualGetItem", trace)
        self.assertEqual(why, "")


@JIT
class AdaptationTests(unittest.TestCase):
    """A trace that runs a generic arm keeps its word's adaptation schedule:
    it ticks the counter, and leaves before the word when the counter is
    due, so that the interpreter samples (rop_templates.adaptation_ticks)"""

    def test_a_traced_generic_word_still_adapts(self):
        got = child(textwrap.dedent("""
            from test.support import ir_dis

            def arms(f):
                return {ir_dis.declared_arm(w.arm)
                        for w in ir_dis.get_instructions(f, adaptive=True)}

            class C:
                pass

            items = []
            for _ in range(600):
                item = C()
                # A combined dict, without the attribute the loop stores
                for i in range(t.SHARED_KEYS_MAX_SIZE - 1):
                    setattr(item, f"_{i}", None)
                items.append(item)

            def store(items):
                for item in items:
                    item.a = None

            # The first walk adds the attribute to each item: the word
            # cannot adapt, and the loop's trace runs its generic arm
            store(items)
            out = t.trace_compile_last()
            first = arms(store)
            ticks = out['trace'] is not None and 'fb.Tick' in out['trace']
            # The attribute is there now: the word adapts when its counter
            # is next due, though the loop runs in the trace
            for _ in range(4):
                store(items)
            print(repr(('AttrWrite.Generic' in first, ticks, 'AttrWrite.Hint' in arms(store))))
        """))
        self.assertEqual(got, (True, True, True))


class EvalModeTests(unittest.TestCase):
    """The evaluation mode runs a word by its template (Python/trace_eval.c)
    on the reference evaluator's cases: the template's exits, homes,
    exception and counts are the interpreter's."""

    @classmethod
    def setUpClass(cls):
        with test_tools.imports_under_tool("cases_generator"):
            import rop_check
            import rop_differential
        cls.differential = rop_differential
        program = rop_check.load(sorted(rop_check.ROP_DIR.rglob("*.rop")))
        cls.harness = rop_differential.Harness(_testinternalcapi, program)
        cls.traceable = [arm for arm in program.arms
                         if template_info(arm)["reason"] == ""]

    def check(self, arms, count):
        reports = [self.differential.sweep_template(self.harness, arm, count)
                   for arm in arms]
        for r in reports:
            if r.status == "mismatch":
                with self.subTest(arm=r.arm):
                    self.fail("\n".join(r.mismatches[:3]))
        return reports

    def test_representative_templates_agree_with_the_interpreter(self):
        arms = ["Add.Int_TLL", "Add.Float", "Compare.Int_LT",
                "TestBranch.Int_TEST_LT", "Length.Size", "Const.Small"]
        for r in self.check([a for a in arms if a in self.traceable], 4):
            self.assertEqual(r.status, "covered", (r.arm, r.reason))

    @support.requires_resource("cpu")
    def test_every_traceable_template_agrees_with_the_interpreter(self):
        reports = self.check(self.traceable, 4)
        covered = [r for r in reports if r.status == "covered"]
        self.assertGreater(len(covered), 0)
        if support.verbose:
            uncovered = {}
            for r in reports:
                if r.status == "uncovered":
                    uncovered.setdefault(r.reason, []).append(r.arm)
            print(f"\n{len(covered)}/{len(reports)} traceable templates covered")
            for reason, names in sorted(uncovered.items(), key=lambda x: -len(x[1])):
                print(f"  {len(names)}: {reason}: {', '.join(names[:6])}")



@JIT
class EndToEndTests(unittest.TestCase):
    """The end of a recording compiles the closed log through the backend
    and installs the trace at the loop's backward jump (the trace manager)"""

    def test_loops_give_the_interpreters_result(self):
        # Each loop is recorded in its first run, and its trace entered in
        # the later, longer ones
        got = child("print(repr([" + ", ".join(
            f"({call}, [{long}, {long}, {long}], exits({call.partition('(')[0]}))"
            for (call, _), (long, _) in zip(LOOPS, LONG_LOOPS)) + "]))")
        for (call, expected), (long, want), (first, results, entered) in zip(
                LOOPS, LONG_LOOPS, got):
            with self.subTest(call=call):
                self.assertEqual(first, expected)
                self.assertEqual(results, [want] * 3)
                self.assertGreater(entered, 0)

    def test_a_continuation_exit_carries_two_payload_words(self):
        # A list subclass's iteration calls __getitem__ (obj.IndexedStep),
        # which gives the next item and the next index.  The outer loop's
        # recorded iteration ends the inner loop after three items, so the
        # trace follows the end and leaves through a continuation of the
        # item case, which carries both words, when the inner list is
        # longer.  The loop compiles, and the exits give the interpreter's
        # result.
        got = child("""
            class SubList(list):
                pass

            def nested_sum(items, n):
                total = 0
                for i in range(n):
                    for x in items:
                        total += x
                return total

            aborts = t.trace_aborts().get("refused", 0)
            short = SubList([1, 2, 3])
            longer = SubList(range(1, 8))
            first = nested_sum(short, 20)
            start = exits(nested_sum)
            results = [nested_sum(longer, 20), nested_sum(short, 20), nested_sum(longer, 20)]
            print(repr((first, results, exits(nested_sum) - start,
                        t.trace_aborts().get("refused", 0) - aborts)))
        """)
        first, results, entered, refused = got
        self.assertEqual(first, 120)
        self.assertEqual(results, [560, 120, 560])
        self.assertGreater(entered, 0)
        # The outer loop's first log may see IterOpen.Generic before it
        # adapts to IterOpen.Indexed, whose admission no fact decides
        # (iter_by_index): that log is refused, and the next, the same
        # iteration, compiles
        self.assertLessEqual(refused, 1)

    def test_exit_before_the_first_write_keeps_the_homes_count(self):
        # x is carried by a phi whose entry value takes the home's count.
        # Entered after the first item, the trace exits at ForIter.List's
        # bound test, before the word writes x: the exit stores the entry
        # value back, and the home keeps its one count.
        got = child("""
            items = [object(), object(), object(), object()]
            r = last_item(items)
            del r
            obj = object()
            before = sys.getrefcount(obj)
            start = exits(last_item)
            a = last_item([obj])
            b = last_item([obj])
            c = last_item([obj])
            same = a is obj and b is obj and c is obj
            del a, b, c
            print(repr((before, sys.getrefcount(obj), exits(last_item) - start, same)))
        """)
        before, after, entered, same = got
        self.assertTrue(same)
        self.assertGreater(entered, 0)
        self.assertEqual(after, before)

    def test_every_short_call_after_the_first_enters_the_trace(self):
        # The calls are straight-line code: a caller's loop would record
        # at its own backedge, and a callee that runs while its caller
        # records runs in the recording evaluator, which enters no copy or
        # trace (the caller's aborted recordings retry at penalised
        # thresholds, calls 2, 6, 12 and 25 of a 40-call loop)
        got = child("""
            def entered(n):
                start = exits(int_counter)
                int_counter(n)
                return exits(int_counter) - start
            rows = []
            exec("rows.append(entered(10))\\n" * 40)
            print(repr(rows))
        """)
        self.assertEqual(got[1:], [1] * 39)


@JIT
class TemplateTests(unittest.TestCase):
    def test_template_info(self):
        self.assertEqual(template_info("Add.Int_TLL"), {"calls": False, "reason": ""})
        # A call's template pushes the callee's frame (an enter exit), and
        # a return's retires it (a return exit)
        for arm in ("Call.Exact", "Call.BoundExact", "Return.Empty", "Return.Ordinary"):
            with self.subTest(arm=arm):
                self.assertEqual(template_info(arm), {"calls": True, "reason": ""})
        # Global reads view the keys' entries
        self.assertEqual(template_info("GlobalRead.Module")["reason"], "")

    def test_a_saved_local_is_vacated_by_the_template(self):
        # SaveLocal.Take's own.Evict takes the local's owner and leaves it
        # vacant, a local too (a comprehension's shadowed binding)
        self.assertEqual(template_info("SaveLocal.Take"), {"calls": False, "reason": ""})

    def test_a_saved_local_compiles_past_its_word(self):
        # An inlined comprehension saves the local that its variable
        # shadows (own.Evict).  Both SaveLocal.Take and the comprehension's
        # Build.List span compile cleanly.
        out = probe("shadowing(20, [])")
        self.assertEqual(out["status"], "closed")
        self.assertEqual(out["result"], ([], 5))
        self.assertIn("SaveLocal.Take", [arm for _, arm in out["entries"]])
        self.assertNotIn("SaveLocal", out["why"])
        self.assertIsNotNone(out["trace"])

    def test_the_managed_dictionary_pointer_has_a_lowering(self):
        # AttrWrite.Instance reads obj.ManagedDict and now settles cleanly.
        reason = template_info("AttrWrite.Instance")["reason"]
        self.assertNotIn("no trace lowering", reason)

    def test_untraceable_word_is_refused_with_its_reason(self):
        # CellDelete.Unbind is genuinely untraceable: the closed log is refused
        # with the arm's untraceable reason.
        out = probe("untraceable_cell_delete(6)")
        self.assertEqual(out["status"], "closed")
        self.assertIsNone(out["trace"])
        self.assertIn("the arm is not traceable", out["why"])


def instructions_of(src):
    """The user-space instructions of a child that runs src, or None"""
    cmd = ["perf", "stat", "-x,", "-e", "instructions:u", sys.executable, "-c", src]
    env = dict(os.environ, PYTHON_JIT="always", PYTHON_TRACE="always")
    try:
        res = subprocess.run(cmd, env=env, capture_output=True, text=True)
    except FileNotFoundError:
        return None
    if res.returncode:
        return None
    for line in res.stderr.splitlines():
        count, _, rest = line.partition(",")
        if "instructions" in rest and count.isdigit():
            return int(count)
    return None


class CompileCostTests(unittest.TestCase):
    @staticmethod
    def own_dup_chain(n):
        body = "\n".join("        x = y" if i % 2 == 0 else "        y = x"
                         for i in range(n))
        return textwrap.dedent("""
            import _testinternalcapi as t
            def f(a):
                x = a
                y = a
                for i in range(4):
            %s
                return x
            f(object())
            assert t.trace_compile_last()["trace"] is not None
        """) % body

    def test_facts_through_own_dup_chains_are_found_in_constant_time(self):
        # Each copy duplicates the one before: a chain of n own.Dup.  The
        # compile's work grows with n, not with n squared.
        base = instructions_of(self.own_dup_chain(2))
        if base is None:
            self.skipTest("perf stat is not available")
        small = instructions_of(self.own_dup_chain(250)) - base
        large = instructions_of(self.own_dup_chain(1000)) - base
        self.assertLess(large / small, 5.5)


if __name__ == "__main__":
    unittest.main()
