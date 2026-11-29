"""Compilation from the path log (jit.md §6.3).

Each test records one iteration of a loop with the recorder's test trigger
(_testinternalcapi.trace_record_next_loop, posted in iteration 5, so that
iteration 6 is recorded on specialised words), then compiles the thread's
last log.  The compiled trace is checked through its dump: collapsed, one
line per log entry with the instructions it gave, or full, one line per
instruction with the macro chain it came from.
"""

import re
import sys
import unittest

from test import support, test_tools
from test.support import import_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_compile_last"):
    raise unittest.SkipTest("tracing is compiled out")

request = _testinternalcapi.trace_record_next_loop
last_log = _testinternalcapi.trace_last_log
compile_last = _testinternalcapi.trace_compile_last
template_info = _testinternalcapi.trace_template_info


# The loops

def int_counter(n):
    i = 0
    while i < n:
        if i == 5:
            request()
        i += 1
    return i


def float_accumulator(n):
    total = 0.0
    x = 0.25
    for i in range(n):
        if i == 5:
            request()
        total += x
    return total


def list_walk(items):
    total = 0
    k = 0
    for x in items:
        if k == 5:
            request()
        total += x
        k += 1
    return total


def branching(n, cut):
    low = high = 0
    for i in range(n):
        if i == 5:
            request()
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
        if i == 5:
            request()
        total += p.x
    return total


def float_nan(n, x):
    total = 0.0
    for i in range(n):
        if i == 5:
            request()
            total = x
        total += 1.0
    return total


def callee(x):
    return x + 1


def calling_loop(n):
    total = 0
    for i in range(n):
        if i == 5:
            request()
        total = callee(total)
    return total


LOOPS = [
    (int_counter, (20,), 20),
    (float_accumulator, (20,), 5.0),
    (list_walk, (list(range(20)),), sum(range(20))),
    (branching, (20, 3), (3, 17)),
    (attribute_read, (20, Point(3)), 60),
]


def compiled(fn, *args):
    """Run fn, which records one iteration, and compile the log"""
    result = fn(*args)
    log = last_log()
    assert log is not None
    return result, log, compile_last(), compile_last(True)


def lines_of(dump):
    """The collapsed dump's entries: (header, instructions) per line"""
    out = []
    for line in dump.splitlines()[2:]:
        head, _, body = line.strip().partition(": ")
        out.append((head, body.split("; ") if body else []))
    return out


def loop_body(dump):
    """The instructions of the collapsed dump after the loop's entry"""
    lines = lines_of(dump)
    return [ins for head, body in lines if head != "entry" for ins in body]


def preamble(dump):
    return [ins for head, body in lines_of(dump) if head == "entry" for ins in body]


class SimpleLoopTests(unittest.TestCase):
    def test_loops_compile(self):
        for fn, args, expected in LOOPS:
            with self.subTest(fn=fn.__name__):
                result, log, out, _ = compiled(fn, *args)
                self.assertEqual(result, expected)
                self.assertEqual(log["status"], "closed")
                self.assertIsNotNone(out["trace"], out["why"])
                dump = out["trace"]
                self.assertIn("trace.Loop", dump)
                self.assertIn("trace.PollGuard", dump)
                self.assertGreater(out["instructions"], 0)

    def test_dump_is_one_line_per_entry(self):
        result, log, out, full = compiled(int_counter, 20)
        self.assertIsNotNone(out["trace"], out["why"])
        heads = [head for head, _ in lines_of(out["trace"])]
        self.assertEqual(heads[0], "entry")
        words = [f"e{k} w{e['word']} py.{e['arm']}" for k, e in enumerate(log["entries"])]
        # Each entry that gave instructions has one line, in log order
        entries = [h for h in heads[1:]]
        self.assertEqual(entries, [w for w in words if w in entries])
        self.assertEqual(len(entries), len(set(entries)))

    def test_full_dump_names_macro_chains(self):
        _, _, out, full = compiled(list_walk, list(range(20)))
        self.assertIsNotNone(full["trace"], full["why"])
        # One line per instruction; ForIter.List's bound test comes from its
        # list_step macro
        self.assertGreater(len(full["trace"].splitlines()),
                           len(out["trace"].splitlines()))
        self.assertRegex(full["trace"], r"py\.ForIter\.List: \(obj\.ListStep\) .*arith\.LtU")

    def test_loop_carried_homes_are_phis(self):
        _, _, out, _ = compiled(int_counter, 20)
        pre = preamble(out["trace"])
        phis = [ins for ins in pre if "trace.Phi" in ins]
        # i is written in the loop; n and the constants are only read
        self.assertEqual(len(phis), 1)
        self.assertTrue(any("obj.LoadField Frame.slots" in ins for ins in pre))


class SettledCaseTests(unittest.TestCase):
    """Every case of §6.3's table is settled from the log"""

    def test_tag_tests_by_logged_tags(self):
        # The kind guards come before the loop; the arms' tests fold
        _, _, out, _ = compiled(int_counter, 20)
        dump = out["trace"]
        self.assertIsNotNone(dump, out["why"])
        self.assertTrue(any("val.BothInlineInt" in i for i in preamble(dump)))
        # The backedge guards the kinds the phis carry; no arm tests a tag
        arms = [ins for head, body in lines_of(dump)[:-1] if head != "entry" for ins in body]
        self.assertFalse(any("val.BothInlineInt" in i for i in arms), dump)

    def test_type_and_shape_guards_by_recipe(self):
        _, _, out, _ = compiled(attribute_read, 20, Point(3))
        dump = out["trace"]
        self.assertIsNotNone(dump, out["why"])
        body = loop_body(dump)
        # The type's version against the recipe's, the shape against its
        # aux, both constants of the feedback
        self.assertTrue(any("Type.version" in i for i in body + preamble(dump)))
        self.assertTrue(any("InlineValues.shape" in i for i in body + preamble(dump)))
        # Feedback readers fold: no load of the entry
        self.assertNotIn("AttrEntry", dump)

    def test_bounds_tests_and_branch_words_by_the_edge(self):
        _, _, out, _ = compiled(list_walk, list(range(20)))
        self.assertIsNotNone(out["trace"], out["why"])
        self.assertTrue(any("arith.LtU" in i for i in loop_body(out["trace"])))
        # The branch word guards the direction the log took
        _, _, taken, _ = compiled(branching, 20, 10)
        _, _, fell, _ = compiled(branching, 20, 3)
        self.assertIsNotNone(taken["trace"], taken["why"])
        self.assertIsNotNone(fell["trace"], fell["why"])
        self.assertNotEqual(loop_body(taken["trace"]), loop_body(fell["trace"]))

    def test_overflow_by_the_fused_guard(self):
        # arith.AddChecked follows its fits case and exits on overflow
        def adding(n):
            total = 0
            step = 3
            for i in range(n):
                if i == 5:
                    request()
                total = total + step
            return total
        result, _, out, _ = compiled(adding, 20)
        self.assertEqual(result, 60)
        self.assertIsNotNone(out["trace"], out["why"])
        self.assertTrue(any(re.search(r"arith\.AddChecked .* #0 \[before", i)
                            for i in loop_body(out["trace"])), out["trace"])

    def test_overflow_taken_by_the_log_is_refused(self):
        # The add overflows the inline range in the recorded iteration: the
        # next entry's tag class of the destination is an object's
        def overflowing(n):
            total = 0
            step = 3
            for i in range(n):
                if i == 5:
                    request()
                    # The largest inline ints are below 2**50 - 2
                    total = 2**50 - 4
                total = total + step
                total = total + 0
            return total
        overflowing(20)
        out = compile_last()
        self.assertIsNone(out["trace"])
        self.assertIn("overflow or NaN", out["why"])

    def test_nan_by_the_fused_guard(self):
        # val.FloatWord follows its hit case: a NaN result exits
        _, _, out, _ = compiled(float_accumulator, 20)
        self.assertIsNotNone(out["trace"], out["why"])
        self.assertTrue(any(re.search(r"val\.FloatWord .* #0 \[before", i)
                            for i in loop_body(out["trace"])), out["trace"])

    def test_frame_events_are_refused_with_their_cause(self):
        calling_loop(20)
        self.assertEqual(last_log()["status"], "closed")
        out = compile_last()
        self.assertIsNone(out["trace"])
        self.assertIn("frame events", out["why"])


class GenericArmTests(unittest.TestCase):
    def test_generic_arm_expands_the_admitted_candidate(self):
        # The add first runs in the recorded iteration, as Add.Generic; the
        # logged facts (both inline ints) admit Add.Int, whose tag test
        # folds against the guarded kinds
        def late_site(n, step):
            total = 0
            for i in range(n):
                if i == 5:
                    request()
                if i >= 6:
                    total = total + step
            return total
        self.assertEqual(late_site(20, 2), 28)
        arms = [e["arm"] for e in last_log()["entries"]]
        self.assertIn("Add.Generic", arms)
        out = compile_last()
        self.assertIsNotNone(out["trace"], out["why"])
        line = next(body for head, body in lines_of(out["trace"])
                    if "py.Add.Generic" in head)
        head = next(h for h, _ in lines_of(out["trace"]) if "py.Add.Generic" in h)
        self.assertIn("as Add.Int", head)
        self.assertTrue(any("arith.AddChecked" in i for i in line))
        self.assertFalse(any("val.BothInlineInt" in i for i in line))


class EvalModeTests(unittest.TestCase):
    """The evaluation mode runs a word by its template (Python/trace_compile.c)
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


def last_item(items):
    k = 0
    for x in items:
        if k == 5:
            request()
        k += 1
    return x


@unittest.skipUnless(hasattr(_testinternalcapi, "trace_compile_run"), "no backend")
class EndToEndTests(unittest.TestCase):
    """The compiled log through the backend: the next run of the loop's
    backward jump enters the trace (_PyTrace_TestArm)"""

    def run_trace(self, fn, *args):
        # The calls specialise the words before the loop, which the unit
        # then runs up to the backward jump; each records the loop again
        for _ in range(3):
            fn(*args)
        try:
            return _testinternalcapi.trace_compile_run(fn, args)
        except RuntimeError as e:
            if "JIT cannot run" in str(e):
                self.skipTest(str(e))
            raise

    def test_loops_give_the_interpreters_result(self):
        for fn, args, expected in LOOPS:
            with self.subTest(fn=fn.__name__):
                result, entered = self.run_trace(fn, *args)
                self.assertTrue(entered)
                self.assertEqual(result, expected)

    def test_exit_before_the_first_write_keeps_the_homes_count(self):
        # x is carried by a phi whose entry value takes the home's count.
        # Entered after the first item, the trace exits at ForIter.List's
        # bound test, before the word writes x: the exit stores the entry
        # value back, and the home keeps its one count.
        items = [object() for _ in range(20)]
        for _ in range(3):
            last_item(items)
        obj = object()
        before = sys.getrefcount(obj)
        result, entered = _testinternalcapi.trace_compile_run(last_item, ([obj],))
        self.assertTrue(entered)
        self.assertIs(result, obj)
        del result
        self.assertEqual(sys.getrefcount(obj), before)


class TemplateTests(unittest.TestCase):
    def test_template_info(self):
        self.assertEqual(template_info("Add.Int_TLL"), {"calls": False, "reason": ""})
        # A call is recorded as frame events; its own template is not
        # traceable
        info = template_info("Call.Exact")
        self.assertTrue(info["calls"])
        self.assertNotEqual(info["reason"], "")
        info = template_info("Return.Ordinary")
        self.assertTrue(info["calls"])
        self.assertIn("runs Python", info["reason"])
        # Global reads view the keys' entries
        self.assertEqual(template_info("GlobalRead.Module")["reason"], "")

    def test_untraceable_word_is_refused_with_its_reason(self):
        def building(n):
            for i in range(n):
                if i == 5:
                    request()
                t = (i, i)
            return t
        building(20)
        self.assertEqual(last_log()["status"], "closed")
        out = compile_last()
        self.assertIsNone(out["trace"])
        self.assertIn("the arm is not traceable", out["why"])

if __name__ == "__main__":
    unittest.main()
