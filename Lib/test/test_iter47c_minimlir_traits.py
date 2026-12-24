"""Tests for Mini-MLIR Foundation Part 1:
- Stage-aware op legality table (_PyJit_OpLegality[448], 3 bytes/op)
- Generated commutativity trait (Aspect.COMMUTATIVE) and float/NaN parity
- Instruction-sensitive own.Close effect refinement and barrier safety
- rop_jit_ops.py and rop_machine.py build-time coverage guardrails
- Thin shared pass contract in Python/jit/core/api/jit_pipeline.h
"""

import dataclasses
import gc
import math
import re
import unittest
from pathlib import Path

from test import test_tools

try:
    import _testinternalcapi as capi
except ImportError:
    capi = None

ROOT = Path(test_tools.basepath)
GEN_OPS_H = ROOT / "Python" / "jit" / "generated" / "generated_jit_ops.h"
GEN_OPS_CH = ROOT / "Python" / "jit" / "generated" / "generated_jit_ops.c.h"
PIPELINE_H = ROOT / "Python" / "jit" / "core" / "api" / "jit_pipeline.h"
LATE_CLEANUP_C = ROOT / "Python" / "jit" / "method" / "passes" / "late_cleanup.c"


def _load_rop_program():
    test_tools.skip_if_missing("cases_generator")
    with test_tools.imports_under_tool("cases_generator"):
        import rop_check
        import rop_syntax
        import rop_verify
    files = [rop_syntax.parse(p.read_text(), str(p)) for p in rop_check.source_files()]
    return rop_verify.verified(rop_check.load_files(files))


class TestOpLegalityCoverage(unittest.TestCase):
    """Stage/mode legality coverage across all 448 ops and verifier enforcement."""

    @classmethod
    def setUpClass(cls):
        test_tools.skip_if_missing("cases_generator")
        with test_tools.imports_under_tool("cases_generator"):
            import rop_jit_ops
        cls.rop_jit_ops = rop_jit_ops
        cls.program = _load_rop_program()
        cls.entries, cls.calls, cls.refused = rop_jit_ops.table(cls.program)

    def test_all_448_ops_have_explicit_legality_contract(self):
        rjo = self.rop_jit_ops
        self.assertGreaterEqual(len(self.entries), 448)
        for e in self.entries:
            with self.subTest(op=e.name):
                self.assertTrue(bool(e.allowed_modes), f"{e.name}: empty allowed_modes")
                self.assertTrue(bool(e.allowed_stages), f"{e.name}: empty allowed_stages")
                if e.lowering is rjo.Lowering.NONE:
                    self.assertNotIn(rjo.ModeMask.METHOD, e.allowed_modes)
                    self.assertNotIn(rjo.StageMask.CODEGEN, e.allowed_stages)
                    self.assertIn(rjo.VerifierFlag.NO_LOWERING, e.verifier_flags)
                else:
                    self.assertIn(rjo.StageMask.CODEGEN, e.allowed_stages)
                    self.assertNotIn(rjo.VerifierFlag.NO_LOWERING, e.verifier_flags)
                if e.test_only:
                    self.assertEqual(e.allowed_modes, rjo.ModeMask.KERNEL)
                    self.assertIn(rjo.VerifierFlag.TEST_ONLY, e.verifier_flags)
                if rjo.Aspect.METHOD_ONLY in e.aspects:
                    self.assertEqual(e.allowed_modes, rjo.ModeMask.METHOD)
                    self.assertIn(rjo.VerifierFlag.METHOD_ONLY, e.verifier_flags)
                if rjo.Aspect.METHOD_FORBIDDEN in e.aspects:
                    self.assertNotIn(rjo.ModeMask.METHOD, e.allowed_modes)
                if rjo.Aspect.KERNEL_FORBIDDEN in e.aspects:
                    self.assertNotIn(rjo.ModeMask.KERNEL, e.allowed_modes)
                    self.assertIn(rjo.VerifierFlag.REQUIRES_FRAME, e.verifier_flags)

    def test_generated_legality_table_is_compact_and_complete(self):
        h_text = GEN_OPS_H.read_text()
        ch_text = GEN_OPS_CH.read_text()
        self.assertIn("PyAPI_DATA(const _PyJitOpLegality) _PyJit_OpLegality[_PyJIT_OP_COUNT];",
                      h_text)
        self.assertIn('static_assert(sizeof(_PyJitOpLegality) == 3,', ch_text)
        m = re.search(
            r"const _PyJitOpLegality _PyJit_OpLegality\[_PyJIT_OP_COUNT\] = \{(.*?)\n\};",
            ch_text,
            re.DOTALL,
        )
        self.assertIsNotNone(m)
        rows = re.findall(r"\[(_PyJIT_OP_\w+)\]\s*=", m.group(1))
        self.assertEqual(len(rows), len(self.entries))
        self.assertEqual(len(set(rows)), len(self.entries))

    def test_verifier_enforces_mode_legality_on_trace_and_kernel(self):
        if capi is None or not hasattr(capi, "trace_verify"):
            self.skipTest("_testinternalcapi.trace_verify not available")

        def I(op, *args, **kw):
            return dict(op=op, args=args, **kw)

        # Method-only spill ops are rejected in both kernel and trace modes.
        for op in ("tpl.Load", "tpl.Store"):
            if op == "tpl.Load":
                ins = [I(op, rep="i64", imm=0), I("trace.Return")]
            else:
                ins = [I("core.Const", rep="i64", imm=1), I(op, 0, imm=0), I("trace.Return")]
            msg_k = capi.trace_verify(ins, [], True)
            self.assertIsNotNone(msg_k, f"{op} must be rejected in kernel mode")
            self.assertIn("only allowed in a method-JIT block", msg_k)
            msg_t = capi.trace_verify(ins, [], False)
            self.assertIsNotNone(msg_t, f"{op} must be rejected in trace mode")
            self.assertIn("only allowed in a method-JIT block", msg_t)

        # Kernel-only test ops are rejected in frame trace mode.
        msg = capi.trace_verify([I("trace.Arg", rep="i64", imm=0), I("trace.Return")], [], False)
        self.assertIsNotNone(msg)
        self.assertIn("test-only", msg)

        # Frame ops are rejected in kernel mode.
        for op in ("core.Frame", "core.Thread"):
            msg = capi.trace_verify([I(op), I("trace.Return")], [], True)
            self.assertIsNotNone(msg)
            self.assertIn("needs a frame", msg)


class TestCommutativityParity(unittest.TestCase):
    """Generated Aspect.COMMUTATIVE parity and float/NaN execution semantics."""

    def test_generated_commutative_trait_matches_entries_and_retires_whitelist(self):
        test_tools.skip_if_missing("cases_generator")
        with test_tools.imports_under_tool("cases_generator"):
            import rop_jit_ops
        program = _load_rop_program()
        entries, _, _ = rop_jit_ops.table(program)
        comm = sorted(e.name for e in entries if e.commutative)
        self.assertEqual(comm, [
            "arith.Add",
            "arith.AddDoubles",
            "arith.And",
            "arith.Eq",
            "arith.EqDoubles",
            "arith.Mul",
            "arith.MulDoubles",
            "arith.Ne",
            "arith.Or",
            "arith.SameBool",
            "arith.Xor",
        ])
        for e in entries:
            self.assertEqual(
                rop_jit_ops.Aspect.COMMUTATIVE in e.aspects,
                e.commutative,
                e.name,
            )

        # Ensure generated C table emits _PyJIT_ASPECT_COMMUTATIVE on exact 11 ops.
        ch_text = GEN_OPS_CH.read_text()
        emitted = sorted(re.findall(
            r"\[(_PyJIT_OP_\w+)\]\s*=\s*\{[^\n]*_PyJIT_ASPECT_COMMUTATIVE[^\n]*\}",
            ch_text,
        ))
        expected_ids = sorted(rop_jit_ops.op_id(name) for name in comm)
        self.assertEqual(emitted, expected_ids)

        # Confirm handwritten whitelist in late_cleanup.c is retired and shared
        # CSE core in simplify.c uses the generated _PyJitOp_IsCommutative trait.
        lc_text = LATE_CLEANUP_C.read_text()
        self.assertNotIn("mj_late_op_is_commutative", lc_text)
        self.assertIn("_PyJIT_CSE_F_COMMUTATIVE", lc_text)
        simplify_text = (ROOT / "Python" / "jit" / "ir" / "simplify.c").read_text()
        self.assertIn("_PyJitOp_IsCommutative", simplify_text)

    def test_commutative_int_bitwise_and_compare_cse_runtime(self):
        def hot_int(a, b, n):
            acc = 0
            for i in range(n):
                x = a + i
                y = b + (i * 2)
                s1 = x + y
                s2 = y + x
                m1 = x * y
                m2 = y * x
                an1 = x & y
                an2 = y & x
                or1 = x | y
                or2 = y | x
                xo1 = x ^ y
                xo2 = y ^ x
                eq1 = (x == y)
                eq2 = (y == x)
                ne1 = (x != y)
                ne2 = (y != x)
                # Non-commutative must remain distinct
                sub1 = x - y
                sub2 = y - x
                acc += (s1 - s2) + (m1 - m2) + (an1 - an2) + (or1 - or2) + (xo1 - xo2)
                acc += int(eq1 == eq2) + int(ne1 == ne2) + (sub1 + sub2)
            return acc

        for _ in range(12):
            # All commutative diffs are 0, sub1+sub2 == 0, eq/ne checks contribute 2/iter.
            self.assertEqual(hot_int(7, 13, 60), 120)

    def test_commutative_float_and_nan_parity(self):
        def hot_float(pairs):
            out = []
            for a, b in pairs:
                add1 = a + b
                add2 = b + a
                mul1 = a * b
                mul2 = b * a
                eq1 = (a == b)
                eq2 = (b == a)
                sub1 = a - b
                sub2 = b - a
                out.append((add1, add2, mul1, mul2, eq1, eq2, sub1, sub2))
            return out

        nan = float("nan")
        inf = float("inf")
        pairs = [
            (1.5, 2.25),
            (-0.0, +0.0),
            (+0.0, -0.0),
            (-0.0, -0.0),
            (nan, 3.0),
            (3.0, nan),
            (nan, nan),
            (inf, 2.0),
            (inf, -inf),
            (0.0, inf),
        ] * 8

        for _ in range(10):
            res = hot_float(pairs)
            for (a, b), (add1, add2, mul1, mul2, eq1, eq2, sub1, sub2) in zip(pairs, res):
                self.assertEqual(eq1, eq2)
                if math.isnan(add1):
                    self.assertTrue(math.isnan(add2))
                else:
                    self.assertEqual(add1, add2)
                    if add1 == 0.0:
                        self.assertEqual(math.copysign(1.0, add1), math.copysign(1.0, add2))
                if math.isnan(mul1):
                    self.assertTrue(math.isnan(mul2))
                else:
                    self.assertEqual(mul1, mul2)
                    if mul1 == 0.0:
                        self.assertEqual(math.copysign(1.0, mul1), math.copysign(1.0, mul2))
                if not math.isnan(sub1):
                    self.assertEqual(sub1, -sub2)


class TestOwnCloseEffectRefinement(unittest.TestCase):
    """Instruction-sensitive own.Close effect refinement preserves barriers
    for finalizer-bearing objects while allowing leaf builtins to run cleanly."""

    def test_finalizer_mutating_container_across_slot_overwrite_is_not_bypassed(self):
        state = [0]

        class MutatingFinalizer:
            def __init__(self, delta):
                self.delta = delta

            def __del__(self):
                state[0] += self.delta

        def hot_loop(n):
            total = 0
            for i in range(n):
                before = state[0]
                obj = MutatingFinalizer(i + 1)
                # Overwriting obj triggers own.Close (must NOT be treated as SAFE_DEALLOC).
                obj = None
                after = state[0]
                total += (after - before)
            return total

        expected = sum(range(1, 51))
        for _ in range(10):
            state[0] = 0
            self.assertEqual(hot_loop(50), expected)
            self.assertEqual(state[0], expected)

    def test_finalizer_observing_and_mutating_shared_dict_across_overwrite(self):
        box = {"val": 10}

        class DictMutator:
            def __del__(self):
                box["val"] += 1

        def hot_read(n):
            s = 0
            for _ in range(n):
                x = DictMutator()
                v1 = box["val"]
                x = 0  # own.Close triggers __del__ -> mutates box["val"]
                v2 = box["val"]
                s += (v2 - v1)
            return s

        for _ in range(10):
            box["val"] = 10
            self.assertEqual(hot_read(40), 40)
            self.assertEqual(box["val"], 50)

    def test_leaf_builtin_close_refinement_loop(self):
        def hot_leaf(n):
            acc = 0
            for i in range(n):
                t = (i, i + 1)
                s = f"k{i}"
                acc += t[0] + t[1] + len(s)
                t = None
                s = None
            return acc

        expected = sum(i + (i + 1) + len(f"k{i}") for i in range(60))
        for _ in range(10):
            self.assertEqual(hot_leaf(60), expected)
        gc.collect()


class TestGeneratorCoverageGuardrails(unittest.TestCase):
    """Build-time coverage assertions in rop_jit_ops.py and rop_machine.py."""

    @classmethod
    def setUpClass(cls):
        test_tools.skip_if_missing("cases_generator")
        with test_tools.imports_under_tool("cases_generator"):
            import rop_catalog
            import rop_jit_ops
            import rop_machine
            import rop_model
        cls.rop_catalog = rop_catalog
        cls.rop_jit_ops = rop_jit_ops
        cls.rop_machine = rop_machine
        cls.rop_model = rop_model
        cls.program = _load_rop_program()

    def _valid_entry(self, name="test.Op", **overrides):
        rjo = self.rop_jit_ops
        base = dict(
            name=name,
            args=(rjo.Rep.I64, rjo.Rep.I64),
            names=("a", "b"),
            imm=None,
            cases=(rjo.Rep.I64,),
            effects=frozenset(),
            lowering=rjo.Lowering.MACHINE,
            pure=True,
        )
        base.update(overrides)
        return rjo.Entry(**base)

    def test_rop_jit_ops_coverage_guardrail_rejects_broken_contracts(self):
        rjo = self.rop_jit_ops
        Effect = self.rop_catalog.Effect

        # Baseline valid entry passes.
        e = self._valid_entry()
        rjo.check_coverage([e])

        # Duplicate op name rejected.
        with self.assertRaisesRegex(rjo.ContractError, "duplicate op"):
            rjo.check_coverage([e, e])

        # Empty allowed_modes rejected.
        bad_modes = dataclasses.replace(e)
        object.__setattr__(bad_modes, "allowed_modes", rjo.ModeMask(0))
        with self.assertRaisesRegex(rjo.ContractError, "empty allowed_modes"):
            rjo.check_coverage([bad_modes])

        # Unlowered op allowing CODEGEN rejected.
        bad_stage = self._valid_entry(lowering=rjo.Lowering.NONE, pure=False)
        object.__setattr__(bad_stage, "allowed_stages", rjo.StageMask.ALL)
        with self.assertRaisesRegex(rjo.ContractError, "CODEGEN"):
            rjo.check_coverage([bad_stage])

        # Pure op with writes effect rejected.
        bad_pure = self._valid_entry(effects=frozenset({Effect.writes}), pure=True)
        with self.assertRaisesRegex(rjo.ContractError, "pure op"):
            rjo.check_coverage([bad_pure])

        # Commutative op with non-matching arg reps rejected.
        bad_comm = self._valid_entry(
            args=(rjo.Rep.I64, rjo.Rep.PTR),
            commutative=True,
        )
        with self.assertRaisesRegex(rjo.ContractError, "commutative op"):
            rjo.check_coverage([bad_comm])

        # Memory store op without writes effect rejected.
        bad_store = self._valid_entry(
            name="mem.Store64",
            args=(rjo.Rep.PTR, rjo.Rep.I64),
            cases=(rjo.Rep.NONE,),
            effects=frozenset(),
            pure=False,
        )
        with self.assertRaisesRegex(rjo.ContractError, "writes effect"):
            rjo.check_coverage([bad_store])

    def test_rop_machine_arch_coverage_guardrail(self):
        rm = self.rop_machine
        # Full program passes with exact 1:1 coverage per arch.
        rm.check_arch_coverage(self.program)
        machines = rm.machine_rows(self.program)
        lowers = rm.lower_rows(self.program)
        self.assertGreater(len(machines), 0)
        for target in rm.TARGETS:
            t_lowers = [lo for lo in lowers if lo.target == target]
            self.assertEqual(len(t_lowers), len(machines), target)

        # Synthetic program missing one aarch64 lower row must raise ValueError.
        dropped = False
        new_files = []
        for f in self.program.files:
            decls = []
            for d in f.decls:
                if not dropped and isinstance(d, self.rop_model.LowerRow) and d.target == "aarch64":
                    dropped = True
                    continue
                decls.append(d)
            new_files.append(dataclasses.replace(f, decls=tuple(decls)))
        self.assertTrue(dropped)
        broken = dataclasses.replace(self.program, files=tuple(new_files))
        with self.assertRaisesRegex(ValueError, "target aarch64 missing `lower` rows"):
            rm.check_arch_coverage(broken)


class TestThinPassContractHeader(unittest.TestCase):
    """Verify thin pass contract types and debug honesty hooks in jit_pipeline.h."""

    def test_pipeline_header_defines_thin_pass_contract(self):
        text = PIPELINE_H.read_text()
        for sym in (
            "JIT_CHANGE_NONE",
            "JIT_CHANGE_INSNS",
            "JIT_CHANGE_CFG",
            "JIT_CHANGE_SNAPSHOTS",
            "JIT_CHANGE_OWNERSHIP",
            "} JitChange;",
            "} JitAnalysisState;",
            "_PyJitAnalysis_Init",
            "_PyJitAnalysis_MarkValid",
            "_PyJitAnalysis_ApplyChange",
            "_PyJitPass_CheckPreservation",
            "#ifndef NDEBUG",
        ):
            self.assertIn(sym, text)


if __name__ == "__main__":
    unittest.main()
