"""Compilation from the path log (jit.md §6.3).

Each test records one iteration of a loop with the recorder's test trigger
(_testinternalcapi.trace_record_next_loop, posted in iteration 5, so that
iteration 6 is recorded on specialised words), then compiles the thread's
last log.  The compiled trace is checked through its dump: collapsed, one
line per log entry with the instructions it gave, or full, one line per
instruction with the macro chain it came from.
"""

import re
import unittest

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
        self.assertRegex(full["trace"], r"py\.ForIter\.List: \([^)]*list_step")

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
        self.assertFalse(any("val.BothInlineInt" in i for i in loop_body(dump)))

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
            total = 2**50 - 20
            step = 3
            for i in range(n):
                if i == 5:
                    request()
                    total = 2**50 - 2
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


class TemplateTests(unittest.TestCase):
    def test_template_info(self):
        self.assertEqual(template_info("Add.Int_TLL"),
                         {"recordable": True, "reason": ""})
        info = template_info("Call.Py")
        self.assertTrue(info["recordable"])
        self.assertIn("runs Python", info["reason"])


if __name__ == "__main__":
    unittest.main()
