"""Tests for Iter 60B: Wave-1 Method-JIT compile speed, honest pass preservation,
dead OPT bookkeeping elision, generator-driven leaf-helper lowering, entry-invariant
hoisting, generic pure-op LICM, and immutable static-type constant folding.
"""

import math
import os
import pathlib
import re
import sys
import textwrap
import types
import unittest

from test.support import script_helper

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None

REPO_ROOT = pathlib.Path(__file__).resolve().parents[3]


def _run_method_dump(script, *, jit="on", filter_name=None):
    env = {
        "PYTHON_JIT": jit,
        "PYTHON_TRACE": "off",
        "PYTHON_METHOD_DUMP": "ir",
    }
    if filter_name is not None:
        env["PYTHON_METHOD_FILTER"] = filter_name
    res = script_helper.assert_python_ok("-c", script, __isolated=False, **env)
    return res.out.decode(), res.err.decode()


class TestGeneratorLeafLoweringAndEffects(unittest.TestCase):
    """Verify generator-driven leaf-helper lowering and honest READS_FRAME_SLOTS."""

    def test_generated_inline_call_tables_and_gil_guards(self):
        ops_h = (REPO_ROOT / "Python/jit/generated/generated_jit_ops.h").read_text()
        ops_ch = (REPO_ROOT / "Python/jit/generated/generated_jit_ops.c.h").read_text()
        backend_c = (REPO_ROOT / "Python/jit/target/backend.c").read_text()

        # backend.c dispatches from the generated table, not a hand-maintained switch.
        self.assertNotIn("classify_inline_call", backend_c)
        self.assertIn("_PyJit_OpInlineCall[", backend_c)

        # Generated header exports both dispatch and no-call tables.
        self.assertIn("_PyJitInlineCallKind", ops_h)
        self.assertIn("_PyJit_OpInlineCall[_PyJIT_OP_COUNT]", ops_h)
        self.assertIn("_PyJit_OpInlineNoCall[_PyJIT_OP_COUNT]", ops_h)

        # GIL-only inline lowerings must stay guarded under !defined(Py_GIL_DISABLED).
        tbl_start = ops_ch.index("const uint8_t _PyJit_OpInlineCall[")
        tbl_end = ops_ch.index("const uint8_t _PyJit_OpInlineNoCall[", tbl_start)
        inline_tbl = ops_ch[tbl_start:tbl_end]
        for op_name in (
            "_PyJIT_OP_obj_DictReadableUnlocked",
            "_PyJIT_OP_obj_PairIdle",
            "_PyJIT_OP_obj_ExactRangeIter",
            "_PyJIT_OP_val_FromObject",
        ):
            self.assertIn(op_name, inline_tbl)
        self.assertIn("#if !defined(Py_GIL_DISABLED)", inline_tbl)

    def test_honest_reads_frame_slots_on_pure_leaf_helpers(self):
        ops_ch = (REPO_ROOT / "Python/jit/generated/generated_jit_ops.c.h").read_text()
        tbl_start = ops_ch.index("const _PyJitOpInfo _PyJit_Ops[")
        tbl_end = ops_ch.index("};", tbl_start)
        ops_tbl = ops_ch[tbl_start:tbl_end]

        for op in (
            "obj_DictReadableUnlocked",
            "obj_PairIdle",
            "obj_ExactRangeIter",
            "obj_IterSelf",
            "obj_IterByIndex",
            "obj_EqualStrings",
            "obj_UnicodeAsciiChar",
        ):
            m = re.search(rf"\[_PyJIT_OP_{op}\]\s*=\s*\{{[^\n]+\}}", ops_tbl)
            self.assertIsNotNone(m, f"missing _PyJit_Ops entry for {op}")
            self.assertNotIn(
                "_PyJIT_ASPECT_READS_FRAME_SLOTS",
                m.group(0),
                f"{op} must not over-approximate READS_FRAME_SLOTS",
            )

    def test_leaf_helpers_behavioral_and_edge_cases(self):
        # Exercises DictReadableUnlocked, PairIdle, ExactRangeIter, IterSelf,
        # and val.FromObject (ints, floats, NaN, -0.0, objects, immortal None).
        class CustomIter:
            def __init__(self, items):
                self._items = items
            def __iter__(self):
                return iter(self._items)

        class CustomRangeSub(range.__class__):
            pass

        def work(d, seq, rng, it_obj):
            acc = 0
            for k in ("a", "b", "c"):
                if k in d:
                    v = d[k]
                    if isinstance(v, int):
                        acc += v
            for i in rng:
                acc += i
            for x in iter(it_obj):
                acc += x
            for a, b in zip(seq, seq):
                acc += a + b
            return acc

        d = {"a": 10, "b": 20, "c": 30, "f": 1.5, "n": None}
        for _ in range(300):
            res = work(d, [1, 2, 3], range(5), iter([4, 5]))
            self.assertEqual(res, 60 + 10 + 9 + 12)

        # Edge cases: empty range, negative step, custom __iter__, float/NaN/object dict values.
        self.assertEqual(work(d, [], range(0), CustomIter([7, 8])), 60 + 15)
        self.assertEqual(work(d, [2], range(5, 0, -2), iter(())), 60 + 9 + 4)

        def from_object_edges(box):
            out = []
            for k in ("i", "big", "f", "neg0", "nan", "none", "obj"):
                out.append(box[k])
            return out

        sentinel = object()
        box = {
            "i": 42,
            "big": 1 << 80,
            "f": 3.25,
            "neg0": -0.0,
            "nan": float("nan"),
            "none": None,
            "obj": sentinel,
        }
        for _ in range(300):
            r = from_object_edges(box)
            self.assertEqual(r[0], 42)
            self.assertEqual(r[1], 1 << 80)
            self.assertEqual(r[2], 3.25)
            self.assertEqual(math.copysign(1.0, r[3]), -1.0)
            self.assertTrue(math.isnan(r[4]))
            self.assertIsNone(r[5])
            self.assertIs(r[6], sentinel)

    def test_dict_readable_unlocked_folded_on_gil_build(self):
        if hasattr(sys, "_is_gil_enabled") and not sys._is_gil_enabled():
            self.skipTest("GIL-only fold")
        script = textwrap.dedent("""
            def dict_sum(d, keys):
                s = 0
                for k in keys:
                    s += d[k]
                return s
            d = {"a": 1, "b": 2, "c": 3}
            ks = ["a", "b", "c"] * 20
            for _ in range(250):
                assert dict_sum(d, ks) == 120
            print("OK")
        """)
        out, err = _run_method_dump(script, jit="on", filter_name="dict_sum")
        self.assertEqual(out.strip(), "OK")
        self.assertIn("[method-jit] dict_sum", err)
        final_ir = err.split("[method-jit] dict_sum")[-1]
        self.assertNotIn("obj.DictReadableUnlocked", final_ir)


class TestOptBookkeepingAndRepairLadder(unittest.TestCase):
    """Verify dead OPT FbHeader/RecordCallTarget elision and 1-shot repair ladder."""

    def test_opt_elides_fb_header_and_record_call_target(self):
        script = textwrap.dedent("""
            def leaf(x):
                return x + 1
            def caller_loop(fn, n):
                s = 0
                for i in range(n):
                    s += fn(i)
                return s
            for _ in range(1200):
                assert caller_loop(leaf, 20) == 210
            print("OK")
        """)
        out, err = _run_method_dump(script, jit="on", filter_name="caller_loop")
        self.assertEqual(out.strip(), "OK")
        self.assertIn("[method-jit] caller_loop", err)
        opt_ir = err.split("[method-jit] caller_loop")[-1]
        self.assertNotIn("cache.Load FbHeader.", opt_ir)
        self.assertNotIn("fb.RecordCallTarget", opt_ir)

    def test_one_shot_repair_ladder_and_multi_arm_dispatch(self):
        def dispatch(op, x):
            if op == 0:
                return x + 1
            elif op == 1:
                return x + 2
            elif op == 2:
                return x + 3
            elif op == 3:
                return x + 4
            elif op == 4:
                return x + 5
            elif op == 5:
                return x + 6
            else:
                return x + 7

        # Train only arm 0 so cold pruning triggers on initial OPT compile.
        for _ in range(300):
            self.assertEqual(dispatch(0, 10), 11)
        # Now exercise every previously-cold arm; repair must recover in 1 shot.
        for _ in range(300):
            for op in range(7):
                self.assertEqual(dispatch(op, 10), 10 + op + 1)

        if _testinternalcapi is not None and hasattr(_testinternalcapi, "jit_unit_stats"):
            st = _testinternalcapi.jit_unit_stats(dispatch.__code__)
            if st is not None and "compiles" in st:
                # 1-shot repair collapses the old 5-compile ladder down to <= 3 total compiles
                # (e.g. optional baseline + initial OPT + 1 unpruned OPT repair).
                self.assertLessEqual(st["compiles"], 3, f"too many compiles: {st}")


class TestEntryInvariantsGenericLicmAndStaticTypeFold(unittest.TestCase):
    """Verify entry-invariant globals/builtins hoisting, generic pure-op LICM,
    and immutable static-type constant folding.
    """

    def test_entry_invariant_globals_hoisted_out_of_loop(self):
        script = textwrap.dedent("""
            G_SCALE = 3
            def sum_scaled(n):
                s = 0
                for i in range(n):
                    s += i * G_SCALE
                return s
            for _ in range(1200):
                assert sum_scaled(30) == 1305
            print("OK")
        """)
        out, err = _run_method_dump(script, jit="on", filter_name="sum_scaled")
        self.assertEqual(out.strip(), "OK")
        self.assertIn("[method-jit] sum_scaled", err)
        opt_ir = err.split("[method-jit] sum_scaled")[-1]
        # Identity check should appear at most once in hot blocks (at entry, not inside loop).
        hot_fn_globals = 0
        in_hot = False
        for line in opt_ir.splitlines():
            if line.startswith("  B"):
                in_hot = "[hot]" in line
            elif in_hot and "obj.LoadField Function.globals" in line:
                hot_fn_globals += 1
        self.assertLessEqual(
            hot_fn_globals, 1,
            f"expected Function.globals loaded at most once in hot blocks, got {hot_fn_globals}:\n{opt_ir}",
        )

    def test_shared_code_object_different_globals_and_builtins(self):
        def template(n):
            total = 0
            for i in range(n):
                total += G_VAL + len((i,))
            return total

        g1 = {"G_VAL": 10, "__builtins__": {"len": lambda x: 1, "range": range}}
        g2 = {"G_VAL": 100, "__builtins__": {"len": lambda x: 5, "range": range}}
        f1 = types.FunctionType(template.__code__, g1, "f1")
        f2 = types.FunctionType(template.__code__, g2, "f2")

        # Warm f1 thoroughly so OPT compiles with g1/b1 identity guards at entry.
        for _ in range(300):
            self.assertEqual(f1(20), 20 * 11)
        # Invoke f2 sharing the exact same PyCodeObject with different globals & builtins.
        for _ in range(50):
            self.assertEqual(f2(20), 20 * 105)
        # Mutate g1 dynamically after compilation; watched cell must observe update.
        g1["G_VAL"] = 25
        self.assertEqual(f1(20), 20 * 26)
        self.assertEqual(f2(20), 20 * 105)

    def test_generic_pure_op_licm_hoists_float_unbox_and_arith(self):
        script = textwrap.dedent("""
            def affine_sum(xs, a, b):
                s = 0.0
                for x in xs:
                    s += (a * b) * x + a
                return s
            xs = [float(i) for i in range(40)]
            for _ in range(1200):
                res = affine_sum(xs, 2.5, 4.0)
                assert res == 7900.0, res
            print("OK")
        """)
        out, err = _run_method_dump(script, jit="on", filter_name="affine_sum")
        self.assertEqual(out.strip(), "OK")
        self.assertIn("[method-jit] affine_sum", err)
        opt_ir = err.split("[method-jit] affine_sum")[-1]
        # Preheader must emit tpl.Store for hoisted F64 expressions and the loop
        # must reload them via tpl.Load.
        self.assertIn("tpl.Store", opt_ir)
        self.assertIn("tpl.Load", opt_ir)

    def test_generic_licm_float_nan_negzero_zero_iters_and_deopt(self):
        def affine(xs, a, b):
            s = 0.0
            for x in xs:
                s = s + (a * b) * x + b
            return s

        xs = [1.0, 2.0, 3.0, 4.0]
        for _ in range(300):
            self.assertEqual(affine(xs, 2.0, 3.0), 72.0)

        # Zero iterations with non-numeric invariant must bail cleanly and return 0.0.
        self.assertEqual(affine([], "not-a-number", object()), 0.0)

        # NaN invariant must propagate NaN cleanly without corrupting inline unboxing.
        self.assertTrue(math.isnan(affine(xs, float("nan"), 1.0)))

        # Negative zero preservation.
        def negzero_loop(xs, z):
            s = -0.0
            for x in xs:
                s = z + x
            return s

        for _ in range(300):
            r = negzero_loop([-0.0, -0.0, -0.0], -0.0)
            self.assertEqual(math.copysign(1.0, r), -1.0)

        # Overflow to inf and inf - inf -> NaN.
        self.assertTrue(math.isinf(affine([1.0], 1e308, 10.0)))
        self.assertTrue(math.isnan(affine([1.0], float("inf"), 0.0)))

        # Int invariant mixed with float loop variable (val.FloatOperands / val.AsDouble).
        self.assertEqual(affine(xs, 2, 3.0), 72.0)

        # Mid-loop deopt with custom object implementing __rmul__.
        class CustomNum:
            def __rmul__(self, other):
                return other * 10.0

        self.assertEqual(affine([1.0, CustomNum()], 2.0, 3.0), 72.0)

    def test_static_type_constant_folding_respects_mutable_heap_subclasses(self):
        class MyDict(dict):
            def __getitem__(self, key):
                return super().__getitem__(key) + 100

        def lookup_loop(d, keys):
            s = 0
            for k in keys:
                s += d[k]
            return s

        plain = {"a": 1, "b": 2, "c": 3}
        sub = MyDict(plain)
        ks = ["a", "b", "c"] * 10

        for _ in range(300):
            self.assertEqual(lookup_loop(plain, ks), 60)

        # Heap-type subclass must NOT use plain dict's folded mp_subscript!
        self.assertEqual(lookup_loop(sub, ks), 3060)

        # Dynamic monkey-patching of a heap-type subclass after warmup must be observed.
        def sub_only_loop(d, keys):
            s = 0
            for k in keys:
                s += d[k]
            return s

        for _ in range(300):
            self.assertEqual(sub_only_loop(sub, ks), 3060)

        MyDict.__getitem__ = lambda self, key: dict.__getitem__(self, key) + 200
        self.assertEqual(sub_only_loop(sub, ks), 6060)

    def test_contradictory_exact_type_guard_does_not_poison_safe_dealloc(self):
        # Regression test for dom_transfer.c V63 soundness: when an incoming
        # exact static type (e.g. frozenset from ForIter.Init) contradicts a
        # hoisted/body type guard (e.g. range_iterator), mj_dom_step_guard must
        # not record the contradicting leaf type into downstream blocks before
        # constant-folding turns the guard condition into Const(0).
        ALL = None

        def poly_iter(writes, nwords):
            words = [0] * nwords
            for i in range(64 * nwords) if writes is ALL else writes:
                words[i // 64] |= 1 << (i % 64)
            return words

        fs = frozenset((0, 3, 65))
        for _ in range(40):
            self.assertEqual(poly_iter(ALL, 2), [0xFFFFFFFFFFFFFFFF, 0xFFFFFFFFFFFFFFFF])
        for _ in range(200):
            self.assertEqual(poly_iter(fs, 2), [9, 2])
            self.assertEqual(poly_iter(ALL, 2), [0xFFFFFFFFFFFFFFFF, 0xFFFFFFFFFFFFFFFF])


if __name__ == "__main__":
    unittest.main()
