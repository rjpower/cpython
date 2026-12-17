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
import faulthandler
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
    import rop_rules
    import rop_syntax
    from rop_catalog import Scalar
    from rop_model import (ConstCond, FactCond, HandleType, LayoutType, NonNegCond, PatternApp,
                           PatternNum, PatternVar, RepCond, RewriteRule, SameCond, ScalarType,
                           WrapType)

ROP_DIR = rop_check.ROP_DIR
PROGRAM = rop_check.load(sorted(ROP_DIR.rglob("*.rop")))
assert not PROGRAM.diagnostics
HARNESS = rop_differential.Harness(capi, PROGRAM)


def setUpModule():
    # The differential forks a child per run.  A child that the regrtest `--timeout` watchdog
    # thread was running beside cannot take the locks that some arms take (BuildText.Join
    # waits for ever), so the module runs without it: the children end on their own alarms
    # and the runner's own worker timeout still bounds the module.
    faulthandler.cancel_dump_traceback_later()
CX = HARNESS.cx
K = CX.k

# Arms that no case of the differential covers, by the reason; the test
# fails when an arm moves in or out of the list unannounced.  The reasons are
# the harness's (rop_differential.Uncovered) or the evaluator's (NotModelled).
INT51 = (1 << 50)


def refcount(obj) -> int:
    return rop_differential.refcount(id(obj))


class ModelTests(unittest.TestCase):
    def test_models_name_externs(self):
        self.assertEqual(rop_eval.check_models(PROGRAM), [])

    def test_every_unmodelled_extern_has_a_wrapper_or_a_reason(self):
        """An extern without a model is called in the build, through the
        generated table, unless the table lists why it has no wrapper."""
        _, _, skipped = rop_eval_table.wrapper_rows(PROGRAM)
        reasons = {name for name, _ in skipped}
        missing = [n for n in rop_eval.unmodelled_externs(PROGRAM)
                   if n not in HARNESS.leaves.names and n not in reasons]
        self.assertEqual(missing, [])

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
            # Overflow, a zero divisor, negative counts and counts past the width
            Scalar.Scaled51: [i << shift for i in (0, 1, -1, -7, 5, 13, 51, 63, 64, 2**49,
                                                   2**50 - 1, -2**50)],
            Scalar.Size: [-3, -1, 0, 1, 5],
            Scalar.I64: [-3, -1, 0, 1, 5, 2**40],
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

    def test_sufficient_facts_make_the_row_true(self):
        "A row's sufficient(...) sets: wherever one holds of the words, its C gives true"
        words = self.words()
        rows = [x for x in PROGRAM.externs.values() if x.sufficient]
        self.assertIn("val.FloatOperands", [x.name for x in rows])
        for x in rows:
            names = [p.name for p in x.params]
            for facts in x.sufficient:
                checked = 0
                for args in itertools.product(*(self.pool(p.type, words) for p in x.params)):
                    if not all(rop_eval.holds(CX, f.fact, args[names.index(f.subjects[0])],
                                              f.type_arg) for f in facts):
                        continue
                    with self.subTest(row=x.name, args=args):
                        self.assertTrue(HARNESS.leaves.call(x, list(args))[1][0])
                    checked += 1
                self.assertGreater(checked, 0, x.name)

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
        ref_t = rop_eval._refcnt_type(cx)
        cx.store(count_at, ref_t, 2)
        rop_eval.close(cx, w, freed.append)
        self.assertEqual(freed, [])
        rop_eval.close(cx, w, freed.append)
        self.assertEqual(freed, [id(obj)])
        self.assertEqual(cx.load(count_at, ref_t), 0)

    def test_immortal_words_and_inline_values_own_nothing(self):
        for w in (0, HARNESS.int_word(5), HARNESS.float_word(2.5),
                  HARNESS.object_word(None), HARNESS.object_word(True)):
            with self.subTest(word=w):
                self.assertFalse(rop_eval.owns_count(CX, w))
                self.assertEqual(rop_eval.dup(CX, w), w)


class StateTests(unittest.TestCase):
    "The evaluator runs on the build's own frame, thread and word (rop_open)"

    # The pushed frame lives on the thread's data stack above the caller's frame, so each test
    # opens and closes it in its own body: a helper that returned would free it.

    def test_the_frame_is_the_templates(self):
        # The code's executing copy is swapped while the frame is open: read its attributes first
        code = HARNESS.template.__code__
        code_id = id(code)
        token, frame, base, site, entry, thread = capi.rop_open(
            HARNESS.template, [0, 0], [], [], rop_differential.FB_FIELD)
        try:
            self.assertEqual(CX.load(frame + CX.off("Frame.executable"), "u64"), code_id)
            self.assertEqual(frame + CX.off("Frame.slots"), base)
            self.assertNotEqual(thread, 0)
            self.assertNotEqual(site, 0)
        finally:
            capi.rop_close(token)

    def test_the_homes_are_the_frames(self):
        word = HARNESS.int_word(7)
        token, frame, base, *_ = capi.rop_open(
            HARNESS.template, [0, 0], [(3, word)], [], rop_differential.FB_FIELD)
        try:
            homes = (ctypes.c_uint64 * HARNESS.nslots).from_address(base)
            self.assertEqual(homes[3], word)
            self.assertEqual(homes[4], 0)
            homes[3] = 0
        finally:
            capi.rop_close(token)

    def test_the_feedback_entry_has_the_bytes(self):
        data = bytearray(HARNESS.header)
        data[-1] = 0x5a
        token, *_, entry, _ = capi.rop_open(
            HARNESS.template, [0, 0], [], [(rop_differential.FB_FIELD, bytes(data))],
            rop_differential.FB_FIELD)
        try:
            self.assertEqual(ctypes.string_at(entry, len(data)), bytes(data))
        finally:
            capi.rop_close(token)

    def test_span_structs_match_the_build(self):
        for name, ctype in (("RopSpan", rop_eval.RopSpan), ("RopSrcs", rop_eval.RopSrcs)):
            with self.subTest(struct=name):
                self.assertEqual(HARNESS.build.sizes[name], ctypes.sizeof(ctype))

    def test_the_template_holds_names_and_constants(self):
        code = HARNESS.template.__code__
        self.assertGreaterEqual(len(code.co_names), 6)
        self.assertGreaterEqual(len(code.co_consts), 3)

    def test_entries_are_laid_out_from_the_table(self):
        "A family with feedback fields gets an entry of its layout's size, with a quiet counter"
        rng = random.Random(1)
        data = rop_differential.entry_bytes(HARNESS, "GetAttr", rng)
        self.assertEqual(len(data), HARNESS.build.sizes["AttrEntry"])
        at = CX.off("FbHeader.counter")
        self.assertEqual(int.from_bytes(data[at:at + 2], "little"), K("UNREACHABLE_BACKOFF"))
        self.assertIsNone(rop_differential.entry_bytes(HARNESS, "Return", rng))


class ArmTests(unittest.TestCase):
    def test_every_arm_has_a_graph_the_evaluator_runs_or_names(self):
        "The interpreter runs each arm on one input, or says what it does not model"
        names = []
        for arm in PROGRAM.arms:
            try:
                cases = rop_differential.inputs(HARNESS, arm, 1)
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

    # Arms whose words the sweep builds from the declared operands and requirements only, and
    # which read more than they declare: an operand type that depends on an intrinsic's id, a
    # count of fields that the flags fix, the pointers of a hint entry.  Both sides then run past
    # what the word declares (undefined behaviour: the evaluator and the build end differently).
    UNDECLARED = {
        "Intrinsic.Unary": "an operand type that depends on the id",
        "IntrinsicPair.Binary": "operand types that depend on the id",
        "Function.Make": "as many fields as present has bits",
        "AttrWrite.Hint": "a hint entry whose pointers are set",
    }

    # Arms whose signatures declare what they read (`args: [obj: Src]`, `parts: [...]`,
    # `container: Src<list>`, `exc: Exception`): the sweep draws exactly that, and both sides agree
    DECLARED = ("Call.Bound1", "Call.Bound2_TT", "Call.Str1", "SuperAttr.Generic",
                "SuperMethod.Generic", "BuildText.Interpolation", "BuildText.InterpolationFormat",
                "BuildText.Template", "PatternClass.Match", "AddElement.Append", "AddEntry.Put",
                "ExceptEnter.Install", "ForIter.Tuple")

    def check_arms(self, arms, count):
        reports = [rop_differential.sweep_arm(HARNESS, arm, count) for arm in arms]
        for r in reports:
            if r.status == "mismatch" and r.arm not in self.UNDECLARED:
                with self.subTest(arm=r.arm):
                    self.fail("\n".join(r.mismatches[:3]))
        return reports

    def test_declared_arms_agree_with_the_build(self):
        for r in self.check_arms(self.DECLARED, 4):
            with self.subTest(arm=r.arm):
                self.assertEqual(r.status, "covered", r.reason)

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

    # One arm or two for each kind of operand and state that the harness supports
    SUPPORTED = {
        "names": ("NamespaceRead.Name", "ImportFrom.From", "GlobalRead.Generic"),
        "constants": ("Const.Pool_T",),
        "spans": ("Build.Tuple", "BuildText.Join", "Move.Copy"),
        "iterator groups": ("ForIter.List", "IterOpen.Indexed", "Send.Generic"),
        "cells": ("CellRead.Get", "CellStore.Set"),
        "feedback entries": ("GetMethod.Generic", "Binary.Generic"),
        "call operands": ("Call.BuiltinFast_TT", "Call.BuiltinClass"),
        "the thread and the frame": ("Raise.Throw", "ExceptMatch.Match"),
    }

    def test_supported_operands_and_state(self):
        for kind, arms in self.SUPPORTED.items():
            for r in self.check_arms(arms, 4):
                with self.subTest(kind=kind, arm=r.arm):
                    self.assertEqual(r.status, "covered", r.reason)
                    self.assertGreater(r.hits, 0)

    @support.requires_resource("cpu")
    def test_arms_agree_with_the_build(self):
        "Every arm that the differential covers takes the same exit, with the same homes, exception and counts"
        reports = self.check_arms(PROGRAM.arms, 4)
        self.assertGreater(len([r for r in reports if r.status == "covered"]), 240)


# The builtin operations a rule's pattern or result may apply, on 64-bit words
BUILTINS = {
    "arith.Add": lambda a, b: rop_eval.u64(a + b),
    "arith.Sub": lambda a, b: rop_eval.u64(a - b),
    "arith.Mul": lambda a, b: rop_eval.u64(a * b),
    "arith.And": lambda a, b: rop_eval.u64(a & b),
    "arith.Or": lambda a, b: rop_eval.u64(a | b),
    "arith.Xor": lambda a, b: rop_eval.u64(a ^ b),
    "arith.Eq": lambda a, b: int(rop_eval.u64(a) == rop_eval.u64(b)),
    "arith.Ne": lambda a, b: int(rop_eval.u64(a) != rop_eval.u64(b)),
    "arith.Lt": lambda a, b: int(rop_eval.s64(a) < rop_eval.s64(b)),
    "arith.Le": lambda a, b: int(rop_eval.s64(a) <= rop_eval.s64(b)),
    "arith.LtU": lambda a, b: int(rop_eval.u64(a) < rop_eval.u64(b)),
    "arith.Shl": lambda a, b: rop_eval.u64(a << (b & 63)),
    "arith.Shr": lambda a, b: rop_eval.u64(rop_eval.s64(a) >> (b & 63)),
    "arith.ShrU": lambda a, b: rop_eval.u64(rop_eval.u64(a) >> (b & 63)),
}
INTS = [0, 1, 2, 7, 2**63, 2**64 - 1]


class NoMatch(Exception):
    """The sample is not an instance of the rule's pattern"""


def call(x, args):
    "A row on values, by its model or the build: its case name and payload"
    if not rop_eval.requires_hold(CX, x, args):
        raise NoMatch
    model = rop_eval.MODELS.get(x.name)
    if model is None:
        return HARNESS.leaves.call(x, args)
    result = model(CX, *args)
    return result if isinstance(x.result, rop_eval.Cases) else ("result", (result,))


def value(program, term, env, matching):
    """The value of a term of a rule.  In a pattern, a case that is not the
    named one means the sample does not match"""
    if isinstance(term, PatternNum):
        return term.value
    if isinstance(term, PatternVar):
        return env[term.name]
    args = [value(program, a, env, matching) for a in term.args]
    if term.op in BUILTINS:
        return BUILTINS[term.op](*args)
    case, payload = call(program.externs[term.op], args)
    if matching and term.case is not None and case != term.case:
        raise NoMatch
    return payload[0]


def pool(t, words):
    if t is None:
        return INTS
    if isinstance(t, LayoutType):
        return [w for w in words if w and rop_eval.is_pointer_space(CX, w)]
    if isinstance(t, ScalarType) and t.scalar is Scalar.Size:
        # What a row such as val.TagIndex asserts of its operand
        return [-1, 0, 1, 5, 2**40]
    return ModelTests().pool(t, words)


def variables(program, term, found):
    "Each variable of a pattern with the type of the slot it fills"
    if not isinstance(term, PatternApp):
        return found
    params = ([p.type for p in program.externs[term.op].params]
              if term.op in program.externs else [None] * len(term.args))
    for arg, t in zip(term.args, params):
        if isinstance(arg, PatternVar):
            found.setdefault(arg.name, t)
        else:
            variables(program, arg, found)
    return found


def holds_cond(cond, env):
    if isinstance(cond, FactCond):
        f = cond.fact
        return rop_eval.holds(CX, f.fact, env[f.subjects[0]], f.type_arg)
    if isinstance(cond, ConstCond):
        v = env[cond.var]
        if cond.op == "const":
            return True
        if cond.op == "==":
            return v == cond.value
        if cond.op == "!=":
            return v != cond.value
        if cond.op == ">=":
            return v >= cond.value
        if cond.op == "<=":
            return v <= cond.value
        if cond.op == ">":
            return v > cond.value
        if cond.op == "<":
            return v < cond.value
        raise AssertionError(cond.op)
    if isinstance(cond, RepCond):
        if cond.rep == "Bool":
            return env[cond.var] in (0, 1)
        if cond.rep == "F64":
            return isinstance(env[cond.var], float)
        return isinstance(env[cond.var], int)
    if isinstance(cond, NonNegCond):
        return isinstance(env[cond.var], int) and rop_eval.s64(env[cond.var]) >= 0
    return env[cond.a] == env[cond.b]


def differ(program, rule, words):
    """The samples of a rule's pattern whose result is not the pattern's
    value; how many samples matched"""
    slots = variables(program, rule.pattern, {})
    names = sorted(slots)
    matched, bad = 0, []
    for values in itertools.product(*(pool(slots[n], words) for n in names)):
        env = dict(zip(names, values))
        try:
            if not all(holds_cond(c, env) for c in rule.conds):
                continue
            want = value(program, rule.pattern, env, True)
            got = value(program, rule.result, env, False)
        except NoMatch:
            continue
        matched += 1
        same = (rop_eval.u64(want) == rop_eval.u64(got)
                if isinstance(want, int) and isinstance(got, int)
                else ModelTests.same(want, got))
        if not same:
            bad.append((env, want, got))
    return matched, bad


class RuleDifferential(unittest.TestCase):
    """A pattern rule rewrites an instruction to a value that the build
    computes alike: the left side and the right side on values of the
    pattern's variables, by the models and the build's rows"""

    @classmethod
    def setUpClass(cls):
        index_base = K("Py_INDEX_BASE")
        cls.words = [*ModelTests().words(), index_base, index_base | 5]

    def test_every_rule_of_the_build_computes_alike(self):
        for rule in rop_rules.rules_of(PROGRAM):
            if not isinstance(rule, RewriteRule):
                continue
            with self.subTest(rule=rule.name):
                matched, bad = differ(PROGRAM, rule, self.words)
                self.assertGreater(matched, 0)
                self.assertEqual(bad, [])

    def program_with(self, text):
        extra = rop_syntax.parse(text, "extra.rop")
        program = rop_check.check([*PROGRAM.files, extra])
        self.assertEqual(rop_rules.check(program), ())
        return program, [d for d in extra.decls]

    def test_algebraic_rules_of_the_form_compute_alike(self):
        program, rules = self.program_with(
            "rule demo_add_zero in fold\n  arith.Add(%x, %k) when %k == 0\n  => %x;\n"
            "rule demo_sub_self in fold\n  arith.Sub(%x, %y) when %x == %y\n  => 0;\n"
            "rule demo_xor_self in fold\n  arith.Xor(%x, %y) when %x == %y\n  => 0;\n"
            "rule demo_mul_one in fold\n  arith.Mul(%k, %x) when %k == 1\n  => %x;\n")
        for rule in rules:
            with self.subTest(rule=rule.name):
                matched, bad = differ(program, rule, self.words)
                self.assertGreater(matched, 0)
                self.assertEqual(bad, [])

    def test_a_wrong_rule_is_caught(self):
        program, (rule,) = self.program_with("rule wrong in fold\n  arith.Add(%x, 1)\n  => %x;\n")
        matched, bad = differ(program, rule, self.words)
        self.assertGreater(matched, 0)
        self.assertEqual(len(bad), matched)


if __name__ == "__main__":
    unittest.main()
