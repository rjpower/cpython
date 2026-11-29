"""Trace recording: the path log of the observing evaluator (jit.md §6.2).

A test posts a recording request (_testinternalcapi.trace_record_next_loop):
the next backward jump that polls on the thread starts a recording at its
target, the loop header.  The functions below post it in one iteration, so
the next iteration is recorded.
"""

import json
import os
import re
import sys
import tempfile
import textwrap
import unittest

from test.support import import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_record_next_loop"):
    raise unittest.SkipTest("trace recording is compiled out")

request = _testinternalcapi.trace_record_next_loop
last_log = _testinternalcapi.trace_last_log


def arm_of(code, word):
    """The arm that the word of code's executing copy holds now"""
    return _testinternalcapi.get_ir(code, True)[word][0].partition("+")[0]


def recorded(fn, *args):
    """Run fn and return the log it recorded"""
    fn(*args)
    log = last_log()
    assert log is not None
    return log


# The recorded functions.  Each posts the request in iteration 5, so that
# iteration 6 is recorded on specialised words.

def simple_loop(n):
    total = 0
    for i in range(n):
        if i == 5:
            request()
        total += i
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


def returning_loop(n):
    for i in range(n):
        if i == 5:
            request()
        if i == 6:
            return i
    return -1


def raising_loop(n):
    caught = 0
    for i in range(n):
        if i == 5:
            request()
        try:
            if i == 6:
                raise ValueError(i)
        except ValueError:
            caught += 1
    return caught


def yielding_loop(n):
    for i in range(n):
        if i == 5:
            request()
        if i == 6:
            yield i


def gen():
    yield 1


def generator_entering_loop(n):
    total = 0
    for i in range(n):
        if i == 5:
            request()
        for x in gen():
            total += x
    return total


def long_loop(n):
    total = 0
    for i in range(n):
        for j in range(1500):
            total += j
        if i == 5:
            request()
    return total


def monitoring_loop(n):
    tool = sys.monitoring.DEBUGGER_ID
    for i in range(n):
        if i == 5:
            request()
        if i == 6:
            sys.monitoring.set_events(tool, sys.monitoring.events.PY_START)
            sys.monitoring.set_events(tool, 0)


def key(x):
    return -x


def sorting_loop(n):
    out = None
    for i in range(n):
        if i == 5:
            request()
        out = sorted([3, 1, 2], key=key)
    return out


class Eq:
    def __eq__(self, other):
        return False


def eq_loop(n):
    items = [Eq(), Eq()]
    hits = 0
    for i in range(n):
        if i == 5:
            request()
        hits += items.count(None)
    return hits


def observed_callee(x):
    return x


def observed_calling_loop(n):
    for i in range(n):
        if i == 5:
            request()
        observed_callee(i)


def observed_loop(n):
    total = 0
    for i in range(n):
        if i == 5:
            request()
        total += i
    return total


def contains_loop(n):
    d = {1: 2, 3: 4}
    hits = 0
    for i in range(n):
        if i == 5:
            request()
        found = i in d
        hits += found
    return hits


def recursive(k):
    return 0 if k == 0 else recursive(k - 1)


def recursing_loop(n):
    for i in range(n):
        if i == 5:
            request()
        recursive(3)


def make_callees(count):
    """count distinct functions, each with code of its own"""
    out = []
    for k in range(count):
        ns = {}
        exec(f"def f{k}(x):\n    return x + {k}\n", ns)
        out.append(ns[f"f{k}"])
    return out


def make_many_calls_loop(count):
    """A loop whose body calls count distinct functions"""
    ns = {"request": request}
    calls = "".join(f"        total = f{k}(total)\n" for k in range(count))
    exec("def many_calls_loop(n):\n"
         "    total = 0\n"
         "    for i in range(n):\n"
         "        if i == 5:\n"
         "            request()\n"
         f"{calls}"
         "    return total\n", ns)
    for k, f in enumerate(make_callees(count)):
        ns[f"f{k}"] = f
    return ns["many_calls_loop"]


many_calls_loop = make_many_calls_loop(16)


class TraceRecordTests(unittest.TestCase):

    def check_chain(self, log):
        """Each entry's edge is the next entry's word, and the last edge
        goes back to the header"""
        entries = log["entries"]
        self.assertEqual(entries[0]["word"], log["header"])
        for e, nxt in zip(entries, entries[1:]):
            self.assertEqual(e["next"], nxt["word"])
        self.assertEqual(entries[-1]["next"], log["header"])

    def test_loop_closes_at_header(self):
        log = recorded(simple_loop, 20)
        self.assertEqual(log["status"], "closed")
        code = simple_loop.__code__
        self.assertIs(log["codes"][0][0], code)
        self.check_chain(log)
        for e in log["entries"]:
            self.assertEqual((e["code"], e["depth"], e["event"]), (0, 0, "none"))
            self.assertEqual(e["arm"], arm_of(code, e["word"]))
        arms = [e["arm"] for e in log["entries"]]
        self.assertTrue(arms[-1].startswith("Jump."))
        self.assertTrue(arms[0].startswith("ForIter."))
        # The add's operands are logged as inline ints
        facts = [f for e in log["entries"] for f in e["facts"]]
        self.assertIn("int", {f[1] for f in facts})
        # The loop goes on to the end, and the result is unchanged
        self.assertEqual(simple_loop(20), sum(range(20)))

    def test_enter_and_return(self):
        log = recorded(calling_loop, 20)
        self.assertEqual(log["status"], "closed")
        self.check_chain(log)
        codes = [c for c, _ in log["codes"]]
        self.assertEqual(codes[:2], [calling_loop.__code__, callee.__code__])
        events = [(e["event"], e["depth"], e["code"]) for e in log["entries"]]
        self.assertIn(("enter", 1, 1), events)
        self.assertIn(("return", 0, 0), events)
        enter = events.index(("enter", 1, 1))
        ret = events.index(("return", 0, 0))
        self.assertLess(enter, ret)
        for e in log["entries"][enter:ret]:
            self.assertEqual((e["depth"], e["code"]), (1, 1))
            self.assertEqual(e["arm"], arm_of(callee.__code__, e["word"]))

    def test_abort_return(self):
        self.assertEqual(recorded(returning_loop, 20)["status"], "return")
        # The root frame returns to C, which ends the activation
        log = recorded(lambda: list(map(returning_loop, [20])))
        self.assertEqual(log["status"], "return")
        self.assertIs(log["codes"][0][0], returning_loop.__code__)

    def test_abort_raise(self):
        self.assertEqual(recorded(raising_loop, 20)["status"], "raise")
        self.assertEqual(raising_loop(20), 1)

    def test_abort_root_yields(self):
        log = recorded(lambda: list(yielding_loop(20)))
        self.assertEqual(log["status"], "generator")

    def test_abort_generator_entered(self):
        log = recorded(generator_entering_loop, 20)
        self.assertEqual(log["status"], "generator")
        self.assertEqual(generator_entering_loop(20), 20)

    def test_abort_length(self):
        log = recorded(long_loop, 20)
        self.assertEqual(log["status"], "length")
        self.assertEqual(len(log["entries"]), 2000)

    def test_abort_monitoring_change(self):
        tool = sys.monitoring.DEBUGGER_ID
        sys.monitoring.use_tool_id(tool, "test_trace_record")
        try:
            log = recorded(monitoring_loop, 20)
        finally:
            sys.monitoring.set_events(tool, 0)
            sys.monitoring.free_tool_id(tool)
        self.assertEqual(log["status"], "monitoring")

    def check_not_recorded(self, log, *functions):
        codes = {c for c, _ in log["codes"]}
        for fn in functions:
            self.assertNotIn(fn.__code__, codes)

    def test_nested_activation_from_c(self):
        log = recorded(sorting_loop, 20)
        self.assertEqual(log["status"], "closed")
        self.check_chain(log)
        self.check_not_recorded(log, key)
        self.assertEqual({e["depth"] for e in log["entries"]}, {0})
        log = recorded(eq_loop, 20)
        self.assertEqual(log["status"], "closed")
        self.check_not_recorded(log, Eq.__eq__)

    def observe(self, code, events=None):
        tool = sys.monitoring.DEBUGGER_ID
        sys.monitoring.use_tool_id(tool, "test_trace_record")
        sys.monitoring.register_callback(tool, sys.monitoring.events.LINE,
                                         lambda *args: None)
        sys.monitoring.set_local_events(tool, code, sys.monitoring.events.LINE)

        def stop():
            sys.monitoring.set_local_events(tool, code, 0)
            sys.monitoring.register_callback(tool, sys.monitoring.events.LINE, None)
            sys.monitoring.free_tool_id(tool)
        self.addCleanup(stop)

    def test_observed_callee_aborts(self):
        observed_callee(0)
        self.observe(observed_callee.__code__)
        log = recorded(observed_calling_loop, 20)
        self.assertEqual(log["status"], "observed")
        self.check_not_recorded(log, observed_callee)

    def test_observed_loop_not_recorded(self):
        recorded(simple_loop, 20)
        self.observe(observed_loop.__code__)
        # The request is refused at the observed loop's backward jump
        self.assertEqual(observed_loop(20), sum(range(20)))
        log = last_log()
        self.assertIs(log["codes"][0][0], simple_loop.__code__)
        self.assertEqual(simple_loop(20), sum(range(20)))
        self.assertIs(last_log()["codes"][0][0], simple_loop.__code__)

    def test_case_trail(self):
        self.assertGreater(_testinternalcapi.trace_arm_cases("Contains.Dict"), 0)
        log = recorded(contains_loop, 20)
        self.assertEqual(log["status"], "closed")
        trails = [e for e in log["entries"]
                  if _testinternalcapi.trace_arm_cases(e["arm"]) > 0]
        self.assertTrue(trails, [e["arm"] for e in log["entries"]])
        for e in trails:
            self.assertEqual(len(e["cases"]), 1, e)
        # i = 6 is not a key: the trail names the missing case
        missing = trails[0]["cases"]
        d = {6: 0}
        def present_loop(n):
            hits = 0
            for i in range(n):
                if i == 5:
                    request()
                found = 6 in d
                hits += found
            return hits
        log = recorded(present_loop, 20)
        found = [e["cases"] for e in log["entries"]
                 if _testinternalcapi.trace_arm_cases(e["arm"]) > 0]
        self.assertTrue(found)
        self.assertNotEqual(found[0], missing)

    def test_recursion_is_residual(self):
        log = recorded(recursing_loop, 20)
        self.assertEqual(log["status"], "closed")
        self.check_chain(log)
        events = [(e["event"], e["depth"], e["code"]) for e in log["entries"]]
        self.assertIn(("enter", 1, 1), events)
        self.assertIn(("residual", 1, 1), events)
        self.assertEqual(max(e["depth"] for e in log["entries"]), 1)

    def test_seventeenth_code_is_residual(self):
        log = recorded(many_calls_loop, 20)
        self.assertEqual(log["status"], "closed")
        self.assertEqual(len(log["codes"]), 16)
        events = [(e["event"], e["code"]) for e in log["entries"]]
        self.assertEqual(events.count(("enter", 15)), 1)
        self.assertIn(("residual", 255), events)
        self.assertEqual(many_calls_loop(20), 20 * sum(range(16)))

    def test_trace_log_file(self):
        script = textwrap.dedent("""
            import json, _testinternalcapi
            def loop(n):
                total = 0
                for i in range(n):
                    if i == 5:
                        _testinternalcapi.trace_record_next_loop()
                    total += i
                return total
            loop(20)
            log = _testinternalcapi.trace_last_log()
            for e in log["entries"]:
                e["facts"] = [f[:2] for f in e["facts"]]
                e["cases"] = list(e["cases"])
            print(json.dumps([log["status"], log["header"], log["entries"]]))
        """)
        with tempfile.TemporaryDirectory() as tmp:
            res = script_helper.assert_python_ok(
                "-X", f"trace_log={tmp}", "-c", script)
            status, header, entries = json.loads(res.out)
            files = os.listdir(tmp)
            self.assertEqual(len(files), 1)
            with open(os.path.join(tmp, files[0])) as f:
                text = f.read()
        parsed = parse_log(text)
        self.assertEqual(parsed["status"], status)
        self.assertEqual(parsed["header"], header)
        self.assertEqual(parsed["entries"], entries)

    def test_trace_dump(self):
        script = textwrap.dedent("""
            import _testinternalcapi
            def loop(n):
                total = 0
                for i in range(n):
                    if i == 5:
                        _testinternalcapi.trace_record_next_loop()
                    total += i
                return total
            loop(20)
        """)
        res = script_helper.assert_python_ok("-X", "trace_dump", "-c", script)
        parsed = parse_log(res.err.decode())
        self.assertEqual(parsed["status"], "closed")
        self.assertTrue(parsed["entries"])


ENTRY = re.compile(r"e c(\d+) w(\d+) py\.(\S+) next=w(\d+) d(\d+) (\w+)(.*)")


def parse_log(text):
    """The entries of a log's text form (Python/trace_record.c,
    _PyTrace_WriteLog), as trace_last_log() gives them"""
    lines = text.splitlines()
    assert lines[0] == "pytrace-log 1", lines[0]
    m = re.fullmatch(r"status (\w+) header w(\d+) entries (\d+) codes (\d+)", lines[1])
    status, header, n, ncodes = m[1], int(m[2]), int(m[3]), int(m[4])
    entries = []
    for line in lines[2 + ncodes:2 + ncodes + n]:
        m = ENTRY.fullmatch(line)
        code, word, arm, nxt, depth, event, rest = m.groups()
        facts, cases = [], []
        for item in rest.split():
            if item.startswith("cases="):
                cases = [int(k) for k in item[6:].split(",")]
            else:
                operand, _, value = item.partition("=")
                facts.append([operand, re.split("[:/]", value)[0]])
        entries.append({"code": int(code), "word": int(word), "arm": arm,
                        "next": int(nxt), "depth": int(depth), "event": event,
                        "facts": facts, "cases": cases})
    return {"status": status, "header": header, "entries": entries}


if __name__ == "__main__":
    unittest.main()
