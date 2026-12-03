"""Candidate admission by deciding facts (jit.md §3.2, §6.3).

A generic word's candidate stands in for it in a trace only when the
logged facts decide the candidate's guards.  Each case makes a word
generic by running it on operands of more than one kind, then runs the loop
on one kind: the trace must expand the candidate the deciding facts select,
and give what the interpreter gives, under PYTHON_TRACE on and always.

- val.FloatOperands: decided by its two sufficient(...) sets, an inline
  float and an inline number either way (raytrace, chaos);
- obj.TupleHasLength: an exact tuple, logged, and its length, the
  candidate's runtime guard (unpack_sequence);
- obj.ExactAnyDict: a dict container of `in`, whose candidate settles a
  case from the trail and so is not selected for a generic word;
- obj.IterSelf: a fact of the type at its version, which the log records
  and the trace re-tests: a type whose __iter__ is assigned mid-run leaves
  the trace at that test.
"""

import ast
import textwrap
import unittest

from test.support import import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_compile_last"):
    raise unittest.SkipTest("tracing is compiled out")

PRELUDE = """
import itertools
import _testinternalcapi as t

# No side traces: the thread's last log stays the loop's
t.trace_configure(-1, 0)

class R(itertools.repeat):
    # Its own iterator: tp_iter is itertools.repeat's PyObject_SelfIter
    pass

def scale(n, a, b):
    t = 0.0
    for i in range(n):
        t = t + a * b
    return t

def unpack(n, seq):
    t = 0
    for i in range(n):
        a, b, c = seq
        t += a + b + c
    return t

def contains(n, k, d):
    t = 0
    for i in range(n):
        if k in d:
            t += 1
    return t

def opener(its):
    t = 0
    for it in its:
        for x in it:
            t += x
    return t

def compiled(f):
    return any(e[5] for e in t.trace_entries(f.__code__))

def replayed(fn, args, family):
    # fn's loop logged with its word's arm, compiled again as if the word
    # held its family's generic arm
    fn(*args)
    log = t.trace_log_save()
    entries = t.trace_last_log()["entries"]
    k = next(k for k, e in enumerate(entries) if e["arm"].startswith(family + "."))
    out = t.trace_compile_last(True, log.with_arm(k, family + ".Generic"))
    return entries[k]["arm"], out["trace"] or "", out["why"]
"""

# (call, family, the candidate the logged facts select)
SELECTED = {
    # val.FloatOperands: an inline float and an inline number, either way
    "float_int": ("scale, (100, 0.5, 3)", "Binary", "Binary.Float"),
    "int_float": ("scale, (100, 3, 0.25)", "Binary", "Binary.Float"),
    # obj.TupleHasLength: the exact tuple is logged; the length stays the
    # candidate's guard
    "unpack_tuple": ("unpack, (100, (1, 2, 4))", "Unpack", "Unpack.Tuple"),
    "unpack_list": ("unpack, (100, [1, 2, 4])", "Unpack", "Unpack.List"),
    # obj.IterSelf of R at its logged version
    "iter_self": ("opener, ([R(2, 1) for _ in range(100)],)", "IterOpen", "IterOpen.Self"),
}

# Each loop made generic by operands of several kinds, then run on one kind:
# (warm-up calls, the call, its result)
RUNS = {
    "float_operands": ("for a, b in ((2, 3), (2.0, 3), (2, 3.5), (2, 3)): scale(100, a, b)",
                       "(scale(3000, 0.5, 3), scale(3000, 3, 0.25))", (4500.0, 2250.0)),
    "unpack_tuple": ("for seq in ((1, 2, 3), [1, 2, 3], (1, 2, 3)): unpack(100, seq)",
                     "unpack(3000, (1, 2, 4))", 21000),
    # obj.ExactAnyDict decides TestBranch.Dict_CONTAINS, which settles its
    # leaf's cases from the case trail: the generic word's log holds the
    # generic arm's trail, so the generic arm stays
    "dict_contains": ("for d in ({1: 2}, {1}, {1: 2}): contains(100, 1, d)",
                      "(contains(3000, 1, {1: 2}), contains(3000, 5, {1: 2}))", (3000, 0)),
    "iter_self": ("for its in ([[1]] * 100, [iter([1]) for _ in range(100)], [[1]] * 100): "
                  "opener(its)",
                  "opener([R(2, 1) for _ in range(3000)])", 6000),
}


def child(source, mode):
    script = textwrap.dedent(PRELUDE) + textwrap.dedent(source)
    res = script_helper.assert_python_ok(
        "-c", script, PYTHON_JIT="on", PYTHON_JIT_WARMUP="32", PYTHON_TRACE=mode,
        __isolated=False)
    return ast.literal_eval(res.out.decode().splitlines()[-1])


class AdmissionTests(unittest.TestCase):

    def test_the_deciding_facts_select_the_candidate(self):
        for name, (call, family, candidate) in SELECTED.items():
            with self.subTest(case=name):
                arm, trace, why = child(f"print(repr(replayed({call}, {family!r})))", "always")
                self.assertTrue(arm.startswith(candidate), arm)
                self.assertEqual(why, "")
                self.assertIn(candidate, trace)

    def test_a_generic_word_runs_right(self):
        for name, (warm, call, expected) in RUNS.items():
            for mode in ("on", "always"):
                with self.subTest(case=name, mode=mode):
                    self.assertEqual(child(f"{warm}\nprint(repr({call}))", mode), expected)

    def test_a_modified_type_leaves_the_trace(self):
        # obj.IterSelf of R holds at the recorded version.  Assigning
        # R.__iter__ changes the type's slot and its version: the trace's
        # test of the fact fails, and the loop runs the new __iter__
        source = """
            before = opener([R(2, 1) for _ in range(3000)])
            was_compiled = compiled(opener)
            R.__iter__ = lambda self: iter([100])
            after = opener([R(2, 1) for _ in range(3000)])
            print(repr((before, was_compiled, after)))
            """
        for mode in ("on", "always"):
            with self.subTest(mode=mode):
                self.assertEqual(child(source, mode), (6000, True, 300000))


if __name__ == "__main__":
    unittest.main()
