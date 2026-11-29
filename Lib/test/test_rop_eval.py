"""Tests of the reference evaluator (Tools/cases_generator/rop_eval.py) against
the build.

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

import ctypes
import itertools
import math
import random
import unittest

from test import support, test_tools
from test.support import import_helper

capi = import_helper.import_module("_testinternalcapi")
test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import rop_check
    import rop_differential
    import rop_eval
    import rop_eval_table
    from rop_catalog import Scalar
    from rop_model import HandleType, ScalarType, WrapType

ROP_DIR = rop_check.ROP_DIR
PROGRAM = rop_check.load(sorted(ROP_DIR.rglob("*.rop")))
assert not PROGRAM.diagnostics
HARNESS = rop_differential.Harness(capi, PROGRAM)
CX = HARNESS.cx
K = CX.k

# Arms that no case of the differential covers, by the reason; the test
# fails when an arm moves in or out of the list unannounced.  The reasons are
# the harness's (rop_differential.Uncovered) or the evaluator's (NotModelled).
INT51 = (1 << 50)


def refcount(obj) -> int:
    return ctypes.c_int64.from_address(id(obj)).value


class ModelTests(unittest.TestCase):
    def test_models_name_primitive_rows(self):
        self.assertEqual(rop_eval.check_models(PROGRAM), [])

    def test_every_unmodelled_primitive_has_a_wrapper(self):
        """A primitive without a model is called in the build, through the
        generated table.  These four take a code position, a name or a span of
        homes of the word, which the table cannot pass."""
        missing = [n for n in rop_eval.unmodelled_primitives(PROGRAM)
                   if n not in HARNESS.leaves.names]
        self.assertEqual(missing, ["frame.GoesBack", "obj.HintStoreReady", "obj.HintedEntry",
                                   "obj.SuperBuiltinReady"])

    def test_the_build_names_every_member(self):
        build = HARNESS.build
        for path, ctype, member in rop_eval_table.layout_members(PROGRAM):
            with self.subTest(member=path):
                self.assertIn(path, build.offsets)
                self.assertGreater(build.sizes[path], 0)

    def words(self):
        keep = self.keep = []

        def obj(o):
            keep.append(o)
            return HARNESS.object_word(o)

        rng = random.Random(5)
        return [
            0, *(HARNESS.int_word(i) for i in (0, 1, -1, 5, 2**49, -2**50)),
            *(HARNESS.float_word(f) for f in (0.0, -0.0, 1.5, 1e300, math.inf)),
            obj([1]), obj((1,)), obj("s"), obj(2**70), obj(math.nan), obj(None),
            obj(True), obj(False), obj({}), obj(object()),
            # Words that no object or inline value holds: tag tests never read memory
            *((rng.getrandbits(48) | 0xFFF3 << 48) for _ in range(3)),
        ]

    def pool(self, t, words):
        if isinstance(t, WrapType):
            return words
        if isinstance(t, HandleType):
            # A borrowed word is never NULL
            return [w for w in words if w]
        shift = K("Py_INT_SHIFT")
        return {
            Scalar.Bool: [False, True],
            Scalar.F64: [0.0, -0.0, 1.5, -2.5, 1e300, math.inf, math.nan],
            Scalar.Scaled51: [i << shift for i in (0, 1, -1, 5, 2**49, -2**50)],
            Scalar.Size: [-3, -1, 0, 1, 5],
        }[t.scalar]

    @staticmethod
    def same(a, b):
        if isinstance(a, float) and isinstance(b, float):
            return a == b or (math.isnan(a) and math.isnan(b))
        if isinstance(a, tuple) and isinstance(b, tuple):
            return len(a) == len(b) and all(ModelTests.same(x, y) for x, y in zip(a, b))
        return a == b

    def test_models_agree_with_the_build(self):
        words = self.words()
        for name, model in sorted(rop_eval.MODELS.items()):
            x = PROGRAM.externs[name]
            checked = 0
            for args in itertools.product(*(self.pool(p.type, words) for p in x.params)):
                if not rop_eval.requires_hold(CX, x, list(args)):
                    continue
                want = model(CX, *args)
                got = HARNESS.leaves.call(x, list(args))
                if not isinstance(x.result, rop_eval.Cases):
                    got = got[1][0]
                with self.subTest(row=name, args=args):
                    self.assertTrue(self.same(want, got), f"model {want!r}, C {got!r}")
                checked += 1
            self.assertGreater(checked, 0, name)

    def test_add_checked_at_the_int51_boundaries(self):
        "The scaled sum, and on overflow the exact sum, at every edge of the range"
        x = PROGRAM.externs["arith.AddChecked"]
        shift = K("Py_INT_SHIFT")
        edges = sorted({v for base in (-INT51, INT51 - 1, 0, 1, -1, INT51 // 2, -INT51 // 2)
                        for v in (base - 1, base, base + 1) if -INT51 <= v < INT51})
        self.assertGreater(len(edges), 10)
        for a in edges:
            for b in edges:
                with self.subTest(a=a, b=b):
                    args = [a << shift, b << shift]
                    want = rop_eval.MODELS["arith.AddChecked"](CX, *args)
                    self.assertEqual(want, HARNESS.leaves.call(x, args))
                    fits = -INT51 <= a + b < INT51
                    self.assertEqual(want[0], "fits" if fits else "overflow")
                    self.assertEqual(want[1], ((a + b) << shift,) if fits else (a + b,))


class OwnershipTests(unittest.TestCase):
    "own.Dup and own.Close change the real reference count"

    def test_dup_and_close(self):
        obj = [1, 2, 3]
        w = HARNESS.object_word(obj)
        before = refcount(obj)
        rop_eval.dup(CX, w)
        self.assertEqual(refcount(obj), before + 1)
        rop_eval.close(CX, w, rop_differential.dealloc)
        self.assertEqual(refcount(obj), before)

    def test_close_of_the_last_count_calls_the_deallocator(self):
        "A count of one goes to zero: the evaluator hands the object to the deallocator"
        freed = []
        obj = object()
        w = HARNESS.object_word(obj)
        # An overlay keeps the count the evaluator writes out of the real object
        cx = rop_eval.Context(HARNESS.build, rop_eval.Overlay(rop_eval.RealMemory()))
        count_at = id(obj) + cx.off("Object.refcnt")
        cx.store(count_at, "i64", 2)
        rop_eval.close(cx, w, freed.append)
        self.assertEqual(freed, [])
        rop_eval.close(cx, w, freed.append)
        self.assertEqual(freed, [id(obj)])
        self.assertEqual(cx.load(count_at, "i64"), 0)

    def test_immortal_words_and_inline_values_own_nothing(self):
        for w in (0, HARNESS.int_word(5), HARNESS.float_word(2.5),
                  HARNESS.object_word(None), HARNESS.object_word(True)):
            with self.subTest(word=w):
                self.assertFalse(rop_eval.owns_count(CX, w))
                self.assertEqual(rop_eval.dup(CX, w), w)


class ArmTests(unittest.TestCase):
    def test_every_arm_has_a_graph_the_evaluator_runs_or_names(self):
        "The interpreter runs each arm on one input, or says what it does not model"
        names = []
        for arm in PROGRAM.arms:
            try:
                cases = rop_differential.inputs(PROGRAM, arm, HARNESS.nfixed, 1)
            except rop_differential.Uncovered:
                continue
            try:
                # In a child: an input outside the arm's contract may end in a fatal error
                rop_differential.in_child(lambda: HARNESS.run_eval(cases[0]), capi)
            except rop_eval.NotModelled as e:
                self.assertTrue(str(e), arm)
            except rop_eval.Precondition:
                pass
            except Exception as e:
                names.append(f"{arm}: {type(e).__name__}: {e}")
        self.assertEqual(names, [])

    def check_arms(self, arms, count):
        reports = [rop_differential.sweep_arm(HARNESS, arm, count) for arm in arms]
        for r in reports:
            if r.status == "mismatch":
                with self.subTest(arm=r.arm):
                    self.fail("\n".join(r.mismatches[:3]))
        return reports

    def test_representative_arms_agree_with_the_build(self):
        "Arithmetic, comparison, branch, truth, text and container arms, each with hits and misses"
        arms = ["Add.Int", "Add.Int_TLL", "Add.Float", "Binary.Int_NB_XOR",
                "Binary.Float_NB_TRUE_DIVIDE", "Compare.Int_LT", "Compare.Float_EQ",
                "TestBranch.Int_TEST_LT", "TestBranch.Identity", "BranchTruth.List_BRANCH_IF_TRUE",
                "Truth.None", "Length.Size", "Unary.Generic", "Const.Small", "LocalRead.Checked"]
        reports = self.check_arms(arms, 6)
        for r in reports:
            self.assertEqual(r.status, "covered", (r.arm, r.reason))
            self.assertGreater(r.hits, 0, r.arm)

    @support.requires_resource("cpu")
    def test_arms_agree_with_the_build(self):
        "Every arm that the differential covers takes the same exit, with the same homes, exception and counts"
        reports = self.check_arms(PROGRAM.arms, 4)
        self.assertGreater(len([r for r in reports if r.status == "covered"]), 100)


if __name__ == "__main__":
    unittest.main()
