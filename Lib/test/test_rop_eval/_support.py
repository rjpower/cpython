"""Shared harness and helpers for the test_rop_eval package.

- The models of primitive rows are the Python statement of what each row
  computes; they run beside the row's C function on pools of words.
- `Interpreter` runs the graph of every arm on one input, so that a graph
  the evaluator cannot run is named.
- The differential test runs the interpreter's own arm in the build
  (`_testinternalcapi.rop_run`, on a private executing copy: no compiled unit
  exists for it, so the harness always runs the interpreter, whatever the
  process's JIT mode) and the evaluator on the same state, and compares exit,
  homes, pending exception and reference counts
  (Tools/cases_generator/rop_differential.py).
"""

import faulthandler
import math
import pickle
import random

from test import test_tools
from test.support import import_helper

capi = import_helper.import_module("_testinternalcapi")
test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import rop_check
    import rop_differential
    import rop_eval
    import rop_eval_table
    import rop_rules
    import rop_syntax
    from rop_catalog import Scalar
    from rop_model import (
        ConstCond,
        FactCond,
        HandleType,
        LayoutType,
        NonNegCond,
        PatternApp,
        PatternNum,
        PatternVar,
        RepCond,
        RewriteRule,
        SameCond,
        ScalarType,
        WrapType,
    )

ROP_DIR = rop_check.ROP_DIR
PROGRAM = rop_check.load(sorted(ROP_DIR.rglob("*.rop")))
assert not PROGRAM.diagnostics
HARNESS = rop_differential.Harness(capi, PROGRAM)
CX = HARNESS.cx
K = CX.k
INT51 = 1 << 50


_WARMED_FORK = False


def disable_faulthandler_watchdog():
    global _WARMED_FORK
    # The differential forks a child per run.  A child that the regrtest
    # `--timeout` watchdog thread was running beside cannot take the locks that
    # some arms take (BuildText.Join waits for ever), so forking submodules run
    # without it: the children end on their own alarms and the runner's own
    # worker timeout still bounds the module.
    faulthandler.cancel_dump_traceback_later()
    # Under PYTHON_JIT=always, warm up the reference evaluator, encoder, build
    # runner helpers, and pickle in the parent before os.fork() so forked
    # children inherit compiled, specialized JIT units via CoW instead of
    # recompiling rop_eval.py / rop_differential.py from scratch in every child.
    if not _WARMED_FORK:
        _WARMED_FORK = True
        marker_slots = [
            rop_differential.STATE_LOCALS + i
            for i in range(rop_differential.MARKERS)
        ]
        for arm in ("Add.Int", "Const.Small", "Compare.Int_LT"):
            try:
                cases = rop_differential.inputs(HARNESS, arm, 6)
            except rop_differential.Uncovered:
                continue
            for case in cases:
                words = HARNESS.encode(case)
                try:
                    res = HARNESS.run_eval(case)
                except (rop_eval.Precondition, rop_eval.NotModelled):
                    continue
                pickle.loads(pickle.dumps(res))
                if not res.unverified and res.exit in ("next", "branch"):
                    bres = HARNESS._build_marker_run(
                        case, capi.rop_run, words, marker_slots)
                    pickle.loads(pickle.dumps(bres))
                    for operand, home in case.all_homes():
                        if res.homes.get(operand) != ("null",):
                            hres = HARNESS._build_home_run(
                                case, capi.rop_run, words, marker_slots,
                                home.slot)
                            pickle.loads(pickle.dumps(hres))


def refcount(obj) -> int:
    return rop_differential.refcount(id(obj))


def make_words(keep_list):
    def obj(o):
        keep_list.append(o)
        return HARNESS.object_word(o)

    rng = random.Random(5)
    return [
        0,
        *(HARNESS.int_word(i) for i in (0, 1, -1, 5, 2**49, -(2**50))),
        *(HARNESS.float_word(f) for f in (0.0, -0.0, 1.5, 1e300, math.inf)),
        obj([1]),
        obj((1,)),
        obj("s"),
        obj(2**70),
        obj(math.nan),
        obj(None),
        obj(True),
        obj(False),
        obj({}),
        obj(object()),
        # Words that no object or inline value holds: tag tests never read memory
        *((rng.getrandbits(48) | 0xFFF3 << 48) for _ in range(3)),
    ]


def value_pool(t, words):
    if isinstance(t, WrapType):
        return words
    if isinstance(t, HandleType):
        # A borrowed word is never NULL
        return [w for w in words if w]
    shift = K("Py_INT_SHIFT")
    return {
        Scalar.Bool: [False, True],
        Scalar.F64: [0.0, -0.0, 1.5, -2.5, 1e300, math.inf, math.nan],
        # Overflow, a zero divisor, negative counts and counts past the width
        Scalar.Scaled51: [
            i << shift
            for i in (0, 1, -1, -7, 5, 13, 51, 63, 64, 2**49, 2**50 - 1, -(2**50))
        ],
        Scalar.Size: [-3, -1, 0, 1, 5],
        Scalar.I64: [-3, -1, 0, 1, 5, 2**40],
    }[t.scalar]


def same_value(a, b):
    if isinstance(a, float) and isinstance(b, float):
        return a == b or (math.isnan(a) and math.isnan(b))
    if isinstance(a, tuple) and isinstance(b, tuple):
        return len(a) == len(b) and all(same_value(x, y) for x, y in zip(a, b))
    return a == b


# Arms whose words the sweep builds from the declared operands and requirements
# only, and which read more than they declare: an operand type that depends on
# an intrinsic's id, a count of fields that the flags fix, the pointers of a hint
# entry.  Both sides then run past what the word declares (undefined behaviour:
# the evaluator and the build end differently).
UNDECLARED = {
    "Intrinsic.Unary": "an operand type that depends on the id",
    "IntrinsicPair.Binary": "operand types that depend on the id",
    "Function.Make": "as many fields as present has bits",
    "AttrWrite.Hint": "a hint entry whose pointers are set",
}


def check_arms(testcase, arms, count):
    reports = [rop_differential.sweep_arm(HARNESS, arm, count) for arm in arms]
    for r in reports:
        if r.status == "mismatch" and r.arm not in UNDECLARED:
            with testcase.subTest(arm=r.arm):
                testcase.fail("\n".join(r.mismatches[:3]))
    return reports


def run_arm_graph_shard(testcase, shard_index, num_shards=2):
    names = []
    for arm in list(PROGRAM.arms)[shard_index::num_shards]:
        try:
            cases = rop_differential.inputs(HARNESS, arm, 1)
        except rop_differential.Uncovered:
            continue
        try:
            # In a child: an input outside the arm's contract may end in a fatal error
            rop_differential.in_child(lambda: HARNESS.run_eval(cases[0]), capi)
        except rop_eval.NotModelled as e:
            testcase.assertTrue(str(e), arm)
        except rop_eval.Precondition:
            pass
        except Exception as e:
            names.append(f"{arm}: {type(e).__name__}: {e}")
    testcase.assertEqual(names, [])


def run_arm_sweep_shard(testcase, shard_index, num_shards=4, min_covered=55):
    arms = list(PROGRAM.arms)[shard_index::num_shards]
    reports = check_arms(testcase, arms, 4)
    covered = [r for r in reports if r.status == "covered"]
    testcase.assertGreater(len(covered), min_covered)
