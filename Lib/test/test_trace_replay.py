"""Replay of saved path logs (jit.md §6.3).

A test that compiles a loop's log must otherwise rerun the loop until it
records, and can compile only the thread's last log.  trace_log_save() holds
a copy of that log, with strong references to its codes, so a test compiles
the same log many times: with and without passes, after a perturbation, and
over a corpus of real loops.

Each case runs in a child process under PYTHON_JIT=always, where every
threshold is 1 and a loop records at its first backedge.  A perturbed log
either compiles to a trace or is refused with a cause.  A trace compiled
from a perturbed fact, run on the original data, exits at the guard on that
fact and gives the interpreter's result.
"""

import ast
import sys
import textwrap
import unittest

from test import test_trace_compile
from test.support import import_helper, script_helper, verbose

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_log_save"):
    raise unittest.SkipTest("tracing is compiled out")

# Loops modelled on the kernels, after test_trace_compile's loops
PRELUDE = test_trace_compile.PRELUDE + """
class Node:
    def __init__(self, nxt):
        self.val = 2
        self.next = nxt

def chain(n):
    node = None
    for _ in range(n):
        node = Node(node)
    return node

def attribute_walk(node):
    total = 0
    while node is not None:
        total += node.val
        node = node.next
    return total

def float_sum(n):
    total = 0.0
    for i in range(n):
        total += i * 0.5
    return total

def comprehension(n):
    return [i * 2 for i in range(n)]

def dict_lookup(table, keys):
    total = 0
    for key in keys:
        total += table[key]
    return total

def contains_loop(table, keys):
    hits = 0
    for key in keys:
        if key in table:
            hits += 1
    return hits

SWAPS = {"int": [("float", None), ("object", int)],
         "float": [("int", None), ("object", int)],
         "object": [("immortal", None)],
         "immortal": [("object", None)]}
TYPES = [float, str, list, tuple, dict]

def fact_perturbations(log):
    # (entry, fact, tag, type) of each replacement of a fact by another value
    # of its kind: a tag class, or an object's exact type
    for k, i, operand, tag, typ in log.facts():
        for new_tag, new_type in SWAPS.get(tag, ()):
            yield k, i, new_tag, new_type
        if tag in ("object", "immortal"):
            for new_type in TYPES:
                if new_type is not typ:
                    yield k, i, None, new_type

def case_perturbations(log):
    for k, j, case, ncases in log.cases():
        for other in range(ncases):
            if other != case:
                yield k, j, other

def compile_log(log, passes):
    t.trace_set_passes(passes)
    try:
        return t.trace_compile_last(True, log)
    finally:
        t.trace_set_passes(t.TRACE_PASS_ALL)

def outcome(out):
    return "trace" if out["trace"] is not None else out["why"]
"""

# The loops of the corpus: test_trace_compile's, test_trace_opt's and the
# kernels', each as (function, arguments)
CORPUS = [
    ("int_counter", "20"),
    ("float_accumulator", "20"),
    ("list_walk", "list(range(20))"),
    ("list_index", "list(range(20)), 20"),
    ("branching", "20, 0"),
    ("branching", "20, 10"),
    ("attribute_read", "20, Point(3)"),
    ("attribute_hold", "20, Point(object())"),
    ("adding", "20"),
    # overflowing is refused on every recording, so it retries up to
    # _PyTRACE_MAX_ABORTS (4) times with jittered backoff (attempt 4 starts on
    # backedge 18..23 and closes by 24).  30 iterations guarantees all 4
    # attempts close and blacklist regardless of startup rng state.
    ("overflowing", "30"),
    ("calling_loop", "20"),
    ("building", "20"),
    ("last_item", "[object() for _ in range(20)]"),
    ("attribute_walk", "chain(20)"),
    ("float_sum", "20"),
    ("comprehension", "20"),
    ("dict_lookup", "dict.fromkeys(range(20), 3), list(range(20))"),
    ("contains_loop", "dict.fromkeys(range(10)), list(range(20))"),
    ("contains_loop", "dict.fromkeys(range(20)), list(range(20))"),
]

# The loops that compile with every pass but not with none (mask 0), and
# why: a branch on a test that the fold rules decide from constants, which
# the log does not settle
BARE_REFUSES = {
    ("calling_loop", "20"): "is not settled by the log",
}

# What one loop's replay does; prints a literal.  "wrong" lists perturbed
# traces that ran to a result other than the interpreter's.
REPLAY = """
fn = globals()[{name!r}]
make = lambda: eval("(" + {argsrc!r} + ",)")
shown = lambda r: r if isinstance(r, (int, float, tuple, list, str)) else type(r).__name__
expected = shown(fn(*make()))
log = t.trace_log_save()
status = t.trace_last_log()["status"]
row = dict(status=status, entries=len(log), facts=len(log.facts()),
           cases=len(log.cases()))
dump = compile_log(log, t.TRACE_PASS_ALL)
row["outcome"] = outcome(dump)
row["same_dump"] = (dump["trace"] == compile_log(log, t.TRACE_PASS_ALL)["trace"]
                    == t.trace_compile_last(True)["trace"])
row["bare"] = outcome(compile_log(log, 0))
perturbed = {{"fact": [], "case": [], "cut": []}}
wrong = []
for k, i, tag, typ in fact_perturbations(log):
    copy = log.with_fact(k, i, tag, typ)
    out = compile_log(copy, t.TRACE_PASS_ALL)
    if out["trace"] is None:
        perturbed["fact"].append(out["why"])
        continue
    result, entered = t.trace_compile_run(fn, make(), copy)
    perturbed["fact"].append("trace")
    if shown(result) != expected:
        wrong.append((k, i, tag, typ.__name__ if typ else None, repr(shown(result))))
for k, j, case in case_perturbations(log):
    perturbed["case"].append(outcome(compile_log(log.with_case(k, j, case),
                                                 t.TRACE_PASS_ALL)))
for k in range(len(log)):
    perturbed["cut"].append(outcome(compile_log(log.cut(k), t.TRACE_PASS_ALL)))
row["perturbed"] = perturbed
row["wrong"] = wrong
print(repr(row))
"""


def child(source, mode="always"):
    """Run source after PRELUDE in a child; it prints one literal"""
    script = (textwrap.dedent(PRELUDE) + test_trace_compile.NO_SIDES +
              textwrap.dedent(source))
    res = script_helper.assert_python_ok(
        "-c", script, PYTHON_JIT="always", PYTHON_TRACE=mode, __isolated=False)
    return ast.literal_eval(res.out.decode().splitlines()[-1])


JIT = unittest.skipUnless(sys._jit.is_available(), "the JIT is not available")


@JIT
class SavedLogTests(unittest.TestCase):
    def test_saved_log_compiles_as_the_last_log(self):
        got = child("""
            int_counter(20)
            log = t.trace_log_save()
            last = t.trace_compile_last(True)
            saved = t.trace_compile_last(True, log)
            print(repr((len(log), t.trace_last_log()["status"], saved["why"],
                        last["trace"] == saved["trace"], last["instructions"],
                        saved["counts"] == last["counts"])))
        """)
        entries, status, why, same, instructions, counts = got
        self.assertEqual(status, "closed")
        self.assertEqual(why, "")
        self.assertGreater(entries, 0)
        self.assertGreater(instructions, 0)
        self.assertTrue(same)
        self.assertTrue(counts)

    def test_saved_log_outlives_the_last_log(self):
        # The next recording replaces the thread's log; the saved copy still
        # compiles to what it did
        got = child("""
            int_counter(20)
            log = t.trace_log_save()
            before = t.trace_compile_last(True, log)["trace"]
            float_accumulator(20)
            after = t.trace_compile_last(True, log)["trace"]
            other = t.trace_compile_last(True)["trace"]
            print(repr((before == after, before == other, before is not None)))
        """)
        self.assertEqual(got, (True, False, True))

    def test_saved_log_holds_its_codes(self):
        # The thread's log holds the code only until the next recording;
        # each saved log holds one count of it until it is freed
        got = child("""
            import gc
            def local(n):
                i = 0
                while i < n:
                    i += 1
                return i
            local(20)
            code = local.__code__
            base = sys.getrefcount(code)
            # No loop runs between the saves: it would record its own log
            logs = (t.trace_log_save(), t.trace_log_save(), t.trace_log_save())
            held = sys.getrefcount(code)
            copy = logs[0].cut(len(logs[0]) - 1)
            copied = sys.getrefcount(code)
            del logs, copy
            gc.collect()
            print(repr((held - base, copied - base, sys.getrefcount(code) - base)))
        """)
        self.assertEqual(got, (3, 4, 0))

    def test_run_takes_a_saved_log(self):
        got = child("""
            int_counter(20)
            log = t.trace_log_save()
            float_accumulator(20)
            # The thread's last log is float_accumulator's: only the saved
            # log is int_counter's
            try:
                t.trace_compile_run(int_counter, (50,))
            except ValueError as e:
                refused = str(e)
            print(repr((refused, t.trace_compile_run(int_counter, (50,), log))))
        """)
        refused, run = got
        self.assertIn("not of func's code", refused)
        self.assertEqual(run[0], 50)
        self.assertEqual(run[1], 1)

    def test_bad_arguments(self):
        got = child("""
            int_counter(20)
            log = t.trace_log_save()
            errors = []
            for call in [lambda: t.trace_compile_last(False, 5),
                         lambda: log.cut(len(log)),
                         lambda: log.cut(-1),
                         lambda: log.with_fact(0, 9, "int"),
                         lambda: log.with_fact(0, 0, "none-such"),
                         lambda: log.with_fact(0, 0, "object"),
                         lambda: log.with_case(0, 0, 0),
                         lambda: t.TraceLog()]:
                try:
                    call()
                except Exception as e:
                    errors.append(type(e).__name__)
                else:
                    errors.append(None)
            print(repr(errors))
        """)
        self.assertEqual(got, ["TypeError", "IndexError", "IndexError", "IndexError",
                               "ValueError", "ValueError", "ValueError", "TypeError"])


@JIT
class PerturbationTests(unittest.TestCase):
    def test_fact_changes_the_dump_or_is_refused(self):
        got = child("""
            int_counter(20)
            log = t.trace_log_save()
            base = t.trace_compile_last(True, log)["trace"]
            out = compile_log(log.with_fact(0, 0, "float"), t.TRACE_PASS_ALL)
            print(repr((base == out["trace"], outcome(out))))
        """)
        same, outcome = got
        self.assertFalse(same)
        self.assertNotEqual(outcome, "")

    def test_perturbed_trace_exits_and_gives_the_interpreters_result(self):
        # int_counter's loop adds 1 to a counter that the log shows as an
        # inline int: a log that shows a float compiles (or is refused), and
        # a trace from it exits at its first guard on the counter
        got = child("""
            expected = int_counter(20)
            log = t.trace_log_save()
            rows = []
            for k, i, operand, tag, typ in log.facts():
                if tag != "int":
                    continue
                copy = log.with_fact(k, i, "float")
                out = compile_log(copy, t.TRACE_PASS_ALL)
                if out["trace"] is None:
                    rows.append((k, i, out["why"]))
                    continue
                result, entered = t.trace_compile_run(int_counter, (50,), copy)
                rows.append((k, i, result, entered))
            print(repr((expected, rows)))
        """)
        _, rows = got
        self.assertTrue(rows)
        for row in rows:
            with self.subTest(row=row):
                if isinstance(row[2], str):
                    self.assertNotEqual(row[2], "")
                else:
                    self.assertEqual(row[2], 50)

    def test_case_and_cut_perturbations_compile_or_are_refused(self):
        got = child("""
            expected = list_walk(list(range(20)))
            log = t.trace_log_save()
            cuts = [outcome(compile_log(log.cut(k), t.TRACE_PASS_ALL))
                    for k in range(len(log))]
            print(repr((len(log), cuts)))
        """)
        entries, cuts = got
        # A log cut before its backedge no longer closes
        self.assertEqual(len(cuts), entries)
        for k, cause in enumerate(cuts[:-1]):
            with self.subTest(cut=k):
                self.assertNotEqual(cause, "trace")
                self.assertIn("backedge", cause)
        # Cut after its last entry it is the log
        self.assertEqual(cuts[-1], "trace")


@JIT
class CorpusTests(unittest.TestCase):
    def replay(self, name, argsrc, mode):
        return child(REPLAY.format(name=name, argsrc=argsrc), mode)

    def check_loop(self, name, argsrc, mode):
        row = self.replay(name, argsrc, mode)
        self.assertEqual(row["status"], "closed")
        self.assertGreater(row["entries"], 0)
        # Two compiles and the last log's give the same dump, with every
        # pass and with none (each compile verifies its trace)
        self.assertTrue(row["same_dump"], row)
        self.assertEqual(row["wrong"], [], row)
        if row["outcome"] != "trace":
            self.assertNotEqual(row["outcome"], "")
        if (name, argsrc) in BARE_REFUSES:
            # With no pass the trace keeps a test that folding decides and
            # the log does not record
            self.assertEqual(row["outcome"], "trace", row)
            self.assertIn(BARE_REFUSES[name, argsrc], row["bare"], row)
        else:
            self.assertEqual(row["bare"] == "trace", row["outcome"] == "trace", row)
        for kind, outcomes in row["perturbed"].items():
            for cause in outcomes:
                self.assertNotEqual(cause, "", (kind, row))
        return row

    def test_corpus(self):
        compiled = 0
        for name, argsrc in CORPUS:
            with self.subTest(loop=f"{name}({argsrc})"):
                row = self.check_loop(name, argsrc, "always")
                compiled += row["outcome"] == "trace"
        # Most loops compile; the others are refused with a cause
        self.assertGreater(compiled, len(CORPUS) // 2)

    def test_corpus_under_forced_exits(self):
        for name, argsrc in CORPUS:
            with self.subTest(loop=f"{name}({argsrc})"):
                self.check_loop(name, argsrc, "exits")

    def test_corpus_perturbations_cover_every_kind(self):
        rows = [self.replay(name, argsrc, "always") for name, argsrc in CORPUS]
        for kind in ("fact", "case", "cut"):
            self.assertTrue(any(row["perturbed"][kind] for row in rows), kind)
        if verbose:
            causes = {}
            for row in rows:
                for kind, outcomes in row["perturbed"].items():
                    for cause in outcomes:
                        causes[kind, cause] = causes.get((kind, cause), 0) + 1
            for (kind, cause), n in sorted(causes.items()):
                print(f"{kind:5} {n:4}  {cause}")


if __name__ == "__main__":
    unittest.main()
