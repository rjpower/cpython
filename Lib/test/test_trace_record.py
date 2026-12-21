"""Trace recording: the path log of the observing evaluator (jit.md §6.2).

Recording starts at the trace manager's backedge counter.  Each case runs a
program in a child process under PYTHON_JIT=always PYTHON_TRACE=always,
where every threshold is 1: a loop is recorded at its first backedge.  A
closed log that compiles (Python/trace_loop.c) installs its trace, which
ends the loop's recordings; any other end records the loop again, the
threshold growing, until the fourth end blacklists it.  The child writes every log with -X trace_log=DIR, and the
test reads the logs of the function that it names.  Which iteration a
recording sees is not fixed, so each function behaves the same way in every
iteration but the first.
"""

import json
import os
import re
import tempfile
import textwrap
import unittest

from test._pyjit_worker import WorkerPool
from test.support import import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_last_log"):
    raise unittest.SkipTest("trace recording is compiled out")

# The programs.  Each defines the function that its case names, calls it
# and leaves the outcome in result.

PRELUDE = """
import sys
import _testinternalcapi as capi

def arms(fn):
    "The arm of each word of fn's executing copy"
    return [w[0].partition("+")[0] for w in capi.get_ir(fn.__code__, True)]
"""

SIMPLE_LOOP = """
def target(n):
    total = 0
    for i in range(n):
        total += i
    return total

result = target(40)
"""

# SIMPLE_LOOP with a word whose arm has no traceable template (building a
# list): the log compiler refuses each closed log, so the loop is recorded
# four times
REFUSED_LOOP = """
def target(n):
    total = 0
    cell = 0
    def _keep():
        return cell
    for i in range(n):
        cell = i
        total += i
        del cell
    return total

result = target(40)
"""

CALLING_LOOP = """
def callee(x):
    return x + 1

def target(n):
    total = 0
    for i in range(n):
        total = callee(total)
    return total

result = target(40)
"""

RETURNING_LOOP = """
def target(n):
    for i in range(n):
        if i == 1:
            return i
    return -1

result = target(40)
"""

RETURNING_TO_C_LOOP = """
def target(n):
    for i in range(n):
        if i == 1:
            return i
    return -1

result = list(map(target, [40]))
"""

RAISING_LOOP = """
def target(n):
    caught = 0
    for i in range(n):
        try:
            raise ValueError(i)
        except ValueError:
            caught += 1
    return caught

result = target(40)
"""

YIELDING_LOOP = """
def target(n):
    for i in range(n):
        yield i

result = len(list(target(40)))
"""

GENERATOR_ENTERING_LOOP = """
def gen():
    yield 1

def target(n):
    total = 0
    for i in range(n):
        for x in gen():
            total += x
    return total

result = target(40)
"""

LONG_LOOP = """
def target(n):
    total = 0
    for i in range(n):
        for j in range(1500):
            total += j
    return total

result = target(8)
"""

LONG_CALLEE_LOOP = """
def callee():
    total = 0
    for j in range(1500):
        total += j
    return total

def target(n):
    total = 0
    for i in range(n):
        total += callee()
    return total

result = [target(8),
          [capi.trace_residual(callee.__code__), capi.trace_residual(target.__code__)]]
"""

MONITORING_LOOP = """
def target(n):
    tool = sys.monitoring.DEBUGGER_ID
    for i in range(n):
        if i == 1:
            sys.monitoring.set_events(tool, sys.monitoring.events.PY_START)
            sys.monitoring.set_events(tool, 0)

sys.monitoring.use_tool_id(sys.monitoring.DEBUGGER_ID, "test_trace_record")
result = target(40)
"""

NESTED_ACTIVATION_LOOPS = """
def key(x):
    return -x

def target(n):
    out = None
    for i in range(n):
        out = sorted([3, 1, 2], key=key)
    return out

class Eq:
    def __eq__(self, other):
        return False

def eq_target(n):
    items = [Eq(), Eq()]
    hits = 0
    for i in range(n):
        hits += items.count(None)
    return hits

result = [target(40), eq_target(40)]
"""

OBSERVED_CALLEE_LOOP = """
def callee(x):
    return x

def target(n):
    for i in range(n):
        if i > 0:
            callee(i)

callee(0)
tool = sys.monitoring.DEBUGGER_ID
sys.monitoring.use_tool_id(tool, "test_trace_record")
sys.monitoring.register_callback(tool, sys.monitoring.events.LINE, lambda *args: None)
sys.monitoring.set_local_events(tool, callee.__code__, sys.monitoring.events.LINE)
result = target(40)
"""

OBSERVED_LOOP = """
def target(n):
    total = 0
    for i in range(n):
        total += i
    return total

tool = sys.monitoring.DEBUGGER_ID
sys.monitoring.use_tool_id(tool, "test_trace_record")
sys.monitoring.register_callback(tool, sys.monitoring.events.LINE, lambda *args: None)
sys.monitoring.set_local_events(tool, target.__code__, sys.monitoring.events.LINE)
result = target(40)
"""

CONTAINS_LOOP = """
def present(n, d):
    hits = 0
    for i in range(n):
        found = 1 in d
        hits += found
    return hits

def absent(n, d):
    hits = 0
    for i in range(n):
        found = 6 in d
        hits += found
    return hits

result = [present(40, {1: 2, 3: 4}), absent(40, {1: 2, 3: 4})]
"""

RECURSING_LOOP = """
def recursive(k):
    return 0 if k == 0 else recursive(k - 1)

def target(n):
    for i in range(n):
        recursive(3)

result = target(40)
"""

MANY_CALLS_LOOP = """
def make_callees(count):
    out = []
    for k in range(count):
        ns = {}
        exec(f"def f{k}(x):\\n    return x + {k}\\n", ns)
        out.append(ns[f"f{k}"])
    return out

def make_loop(count):
    ns = {}
    calls = "".join(f"        total = f{k}(total)\\n" for k in range(count))
    exec("def target(n):\\n"
         "    total = 0\\n"
         "    for i in range(n):\\n"
         f"{calls}"
         "    return total\\n", ns)
    for k, f in enumerate(make_callees(count)):
        ns[f"f{k}"] = f
    return ns["target"]

target = make_loop(16)
result = target(40)
"""

PRINT_RESULT = """
import json
print(json.dumps(result))
"""

ENTRY = re.compile(r"e c(\d+) w(\d+) py\.(\S+) next=w(\d+) d(\d+) (\w+)(.*)")
LOG_HEADER = re.compile(
    r"status (\S+) header w(\d+) backedge w(\d+) entries (\d+) codes (\d+)")
CODE = re.compile(r"code c(\d+) version (\d+) 0x[0-9a-f]+ (\S+) (.*):(\d+)")


def parse_log(text):
    """The log of a -X trace_log file or a -X trace_dump block
    (Python/trace_record.c, _PyTrace_WriteLog)"""
    lines = text.splitlines()
    assert lines[0] == "pytrace-log 1", lines[0]
    m = LOG_HEADER.fullmatch(lines[1])
    status = m[1]
    header, backedge, n, ncodes = map(int, m.groups()[1:])
    codes = [CODE.fullmatch(line)[3] for line in lines[2:2 + ncodes]]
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
    # A side trace's log names its parent's exit after the entries
    side = any(line.startswith("side ") for line in lines[2 + ncodes + n:])
    return {"status": status, "header": header, "backedge": backedge,
            "codes": codes, "entries": entries, "side": side}


def parse_dump(text):
    "Every log of a -X trace_dump output"
    blocks = re.split(r"(?m)^(?=pytrace-log 1$)", text)
    return [parse_log(block) for block in blocks if block.strip()]


def file_number(name):
    return int(name.rpartition("-")[2].partition(".")[0])


_WORKERS = WorkerPool()


def tearDownModule():
    _WORKERS.close_all()


def run_child(*programs, flags=(), isolated=False):
    """Run programs in a child under the counter at thresholds of 1.
    Returns the logs of its files, in order, the JSON of its result and its
    stderr"""
    script = "\n".join(textwrap.dedent(p) for p in (PRELUDE, *programs, PRINT_RESULT))
    if flags or isolated:
        with tempfile.TemporaryDirectory() as tmp:
            res = script_helper.assert_python_ok(
                "-X", f"trace_log={tmp}", *flags, "-c", script,
                PYTHON_JIT="always", PYTHON_TRACE="always", __isolated=False)
            logs = []
            for name in sorted(os.listdir(tmp), key=file_number):
                with open(os.path.join(tmp, name)) as f:
                    logs.append(parse_log(f.read()))
        return logs, json.loads(res.out.decode().splitlines()[-1]), res.err.decode()

    worker = _WORKERS.get(
        {"PYTHON_JIT": "always", "PYTHON_TRACE": "always"},
        capture_trace_logs=True,
    )
    lines, raw_logs = worker.run(script)
    logs = [parse_log(raw_logs[name]) for name in sorted(raw_logs, key=file_number)]
    return logs, json.loads(lines[-1]), ""


def logs_of(logs, function):
    """The loop logs whose root code is function, in the order they were
    written (side traces' logs are test_trace_side's)"""
    return [log for log in logs if log["codes"][0] == function and not log["side"]]


def statuses(logs):
    return [log["status"] for log in logs]


class TraceRecordTests(unittest.TestCase):

    def record(self, *programs, function="target", flags=(), isolated=False):
        logs, result, _ = run_child(*programs, flags=flags, isolated=isolated)
        return logs_of(logs, function), result

    def check_chain(self, log):
        """Each entry's edge is the next entry's word, and the last edge
        goes back to the header"""
        entries = log["entries"]
        self.assertEqual(entries[0]["word"], log["header"])
        for e, nxt in zip(entries, entries[1:]):
            self.assertEqual(e["next"], nxt["word"])
        self.assertEqual(entries[-1]["next"], log["header"])

    def test_loop_closes_at_header(self):
        logs, result = self.record(REFUSED_LOOP)
        self.assertEqual(result, sum(range(40)))
        # Four recordings; the fourth end blacklists the loop
        self.assertEqual(statuses(logs), ["closed"] * 4)
        for log in logs:
            self.check_chain(log)
            for e in log["entries"]:
                self.assertEqual((e["code"], e["depth"], e["event"]), (0, 0, "none"))
            arms = [e["arm"] for e in log["entries"]]
            self.assertTrue(arms[0].startswith("ForIter."))
            self.assertTrue(arms[-1].startswith("Jump."))
            self.assertEqual(log["entries"][-1]["word"], log["backedge"])

    def test_compiled_loop_is_recorded_once(self):
        # The closed log compiles and its trace is installed: the loop is
        # not recorded again
        logs, result = self.record(SIMPLE_LOOP)
        self.assertEqual(result, sum(range(40)))
        self.assertEqual(statuses(logs), ["closed"])
        self.check_chain(logs[0])

    def test_arms_and_facts_of_a_specialised_loop(self):
        # The last recording sees the specialised arms that the loop holds
        # when it ends, and the add's operands as inline ints
        logs, result, _ = run_child(REFUSED_LOOP, "result = arms(target)")
        last = logs_of(logs, "target")[-1]
        for e in last["entries"]:
            self.assertEqual(e["arm"], result[e["word"]])
        facts = [f for e in last["entries"] for f in e["facts"]]
        self.assertIn("int", {f[1] for f in facts})

    def test_enter_and_return(self):
        logs, result = self.record(CALLING_LOOP)
        self.assertEqual(result, 40)
        closed = [log for log in logs if log["status"] == "closed"]
        self.assertTrue(closed, statuses(logs))
        log = closed[-1]
        self.check_chain(log)
        self.assertEqual(log["codes"][:2], ["target", "callee"])
        events = [(e["event"], e["depth"], e["code"]) for e in log["entries"]]
        self.assertIn(("enter", 1, 1), events)
        self.assertIn(("return", 0, 0), events)
        enter = events.index(("enter", 1, 1))
        ret = events.index(("return", 0, 0))
        self.assertLess(enter, ret)
        for e in log["entries"][enter:ret]:
            self.assertEqual((e["depth"], e["code"]), (1, 1))

    def test_abort_return(self):
        logs, result = self.record(RETURNING_LOOP)
        self.assertEqual(result, 1)
        self.assertEqual(statuses(logs), ["return"])
        # The root frame returns to C, which ends the activation
        logs, result = self.record(RETURNING_TO_C_LOOP)
        self.assertEqual(result, [1])
        self.assertEqual(statuses(logs), ["return"])

    def test_abort_raise(self):
        logs, result = self.record(RAISING_LOOP)
        self.assertEqual(result, 40)
        self.assertEqual(statuses(logs), ["raise"] * 4)

    def test_abort_root_yields(self):
        logs, result = self.record(YIELDING_LOOP)
        self.assertEqual(result, 40)
        self.assertTrue(logs)
        self.assertEqual(set(statuses(logs)), {"generator"})

    def test_abort_generator_entered(self):
        logs, result = self.record(GENERATOR_ENTERING_LOOP)
        self.assertEqual(result, 40)
        self.assertIn("generator", statuses(logs))

    def test_abort_length(self):
        logs, result = self.record(LONG_LOOP)
        self.assertEqual(result, 8 * sum(range(1500)))
        long = [log for log in logs if log["status"] == "length"]
        self.assertTrue(long, statuses(logs))
        self.assertEqual(len(long[0]["entries"]), 2000)

    def test_dominating_callee_becomes_residual(self):
        logs, result = self.record(LONG_CALLEE_LOOP)
        total, (callee_residual, target_residual) = result
        self.assertEqual(total, 8 * sum(range(1500)))
        self.assertIn("length", statuses(logs))
        self.assertTrue(callee_residual)
        self.assertFalse(target_residual)

    def test_abort_monitoring_change(self):
        # The first recording is of the iteration that changes the
        # instrumentation
        logs, _ = self.record(MONITORING_LOOP, "result = None", isolated=True)
        self.assertEqual(statuses(logs)[:1], ["monitoring"])

    def test_nested_activation_from_c(self):
        all_logs, result, _ = run_child(NESTED_ACTIVATION_LOOPS)
        self.assertEqual(result, [[3, 2, 1], 0])
        for function, callee in (("target", "key"), ("eq_target", "Eq.__eq__")):
            logs = logs_of(all_logs, function)
            self.assertTrue(logs)
            for log in logs:
                self.assertEqual(log["status"], "closed")
                self.check_chain(log)
                self.assertEqual({e["depth"] for e in log["entries"]}, {0})
                self.assertEqual(log["codes"], [function])

    def test_observed_callee_aborts(self):
        # The first iteration skips the call, which keeps the loop in its
        # unit until the recording of the second one
        logs, _ = self.record(OBSERVED_CALLEE_LOOP, "result = None", isolated=True)
        self.assertEqual(statuses(logs)[:1], ["observed"])
        self.assertNotIn("callee", logs[0]["codes"])

    def test_observed_loop_not_recorded(self):
        # Observed code runs in the observing evaluator, never in the
        # baseline's unit, so the counter does not reach it
        logs, result = self.record(OBSERVED_LOOP, isolated=True)
        self.assertEqual(result, sum(range(40)))
        self.assertEqual(logs, [])

    def test_case_trail(self):
        self.assertGreater(_testinternalcapi.trace_arm_cases("Contains.Dict"), 0)
        all_logs, result, _ = run_child(CONTAINS_LOOP)
        self.assertEqual(result, [40, 0])
        trails = {}
        for function in ("present", "absent"):
            logs = logs_of(all_logs, function)
            self.assertTrue(logs)
            trails[function] = set()
            for log in logs:
                self.assertEqual(log["status"], "closed")
                for e in log["entries"]:
                    if _testinternalcapi.trace_arm_cases(e["arm"]) > 0:
                        self.assertEqual(len(e["cases"]), 1, e)
                        trails[function].add(tuple(e["cases"]))
        # The trail names the case that ran: the key is in the dict or not
        self.assertEqual({k: len(v) for k, v in trails.items()},
                         {"present": 1, "absent": 1})
        self.assertNotEqual(trails["present"], trails["absent"])

    def test_recursion_is_residual(self):
        logs, _ = self.record(RECURSING_LOOP, "result = None")
        self.assertTrue(logs)
        for log in logs:
            self.assertEqual(log["status"], "closed")
            self.check_chain(log)
        events = [(e["event"], e["depth"], e["code"]) for e in logs[-1]["entries"]]
        self.assertIn(("enter", 1, 1), events)
        self.assertIn(("residual", 1, 1), events)
        self.assertEqual(max(e["depth"] for e in logs[-1]["entries"]), 1)

    def test_seventeenth_code_is_residual(self):
        logs, result = self.record(MANY_CALLS_LOOP)
        self.assertEqual(result, 40 * sum(range(16)))
        log = logs[-1]
        self.assertEqual(log["status"], "closed")
        self.assertEqual(len(log["codes"]), 16)
        events = [(e["event"], e["code"]) for e in log["entries"]]
        self.assertEqual(events.count(("enter", 15)), 1)
        self.assertIn(("residual", 255), events)

    def test_trace_log_file_is_the_last_log(self):
        # What trace_last_log() holds after a loop is a file of the child
        logs, last, _ = run_child(SIMPLE_LOOP, """
            log = capi.trace_last_log()
            for e in log["entries"]:
                e["facts"] = [f[:2] for f in e["facts"]]
                e["cases"] = list(e["cases"])
            result = [log["status"], log["header"], log["backedge"], log["entries"]]
        """)
        self.assertIn(last, [[l["status"], l["header"], l["backedge"], l["entries"]]
                             for l in logs])

    def test_trace_dump(self):
        logs, _, err = run_child(REFUSED_LOOP, flags=("-X", "trace_dump"))
        dumped = logs_of(parse_dump(err), "target")
        self.assertEqual(statuses(dumped), ["closed"] * 4)
        self.assertEqual(dumped, logs_of(logs, "target"))

    def test_abort_redirects_out_of_observing_mode(self):
        # Regression test: when trace recording aborts in a non-generator
        # callee (raise/return) or during a generator yield/switch, end_recording()
        # must redirect the thread out of the observing evaluator so the outer
        # loop returns to compiled Method-JIT code rather than staying trapped
        # in ir_observe_*.
        script = textwrap.dedent("""
            import sys
            import _testinternalcapi as capi

            def raising_helper(x):
                if x == 12:
                    raise ValueError("abort")
                return x + 1

            def gen_worker(n):
                for i in range(n):
                    yield i * 2

            def caller_raise():
                acc = 0
                active_after = []
                for i in range(40):
                    try:
                        acc += raising_helper(i)
                    except ValueError:
                        pass
                    if i >= 20:
                        active_after.append(sys._jit.is_active())
                return acc, all(active_after)

            def caller_gen():
                g = gen_worker(40)
                acc = 0
                active_after = []
                for i in range(40):
                    acc += next(g)
                    if i >= 20:
                        active_after.append(sys._jit.is_active())
                return acc, all(active_after)

            # Warm & compile, trigger recording aborts, verify JIT-M resumes.
            capi.trace_configure(10, 0)
            r1 = caller_raise()
            r2 = caller_gen()
            result = (r1, r2)
        """)
        _, result, _ = run_child(script, isolated=True)
        (acc1, ok1), (acc2, ok2) = result
        self.assertEqual(acc1, sum(i + 1 for i in range(40) if i != 12))
        self.assertTrue(ok1, "outer loop stayed trapped in observing evaluator after raise abort")
        self.assertEqual(acc2, sum(i * 2 for i in range(40)))
        self.assertTrue(ok2, "outer loop stayed trapped in observing evaluator after generator abort")


if __name__ == "__main__":
    unittest.main()
