"""Tests for Iter 48A:
- Explicit ImmediateKind schema closing the 8-op HAS_IMM/builder gap (+ own.Close flags)
- Generated IR-form legality bitsets (Method, Trace, Kernel, Lowerable) and op namespaces
- Build-time validation of all 11 handwritten trait sets and all 7 _PyJIT_LOWER_NONE ops
- Exhaustive MJ_REFS_* column on MJ_TERM_LIST / MJ_TERM_TABLE and dom.c cleanup
- Const-correct shared JitUseIter (args + ins->keeper) adopted in Method dom.c and Trace analysis.c
"""

import dataclasses
import gc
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
GEN_VIEWS_H = ROOT / "Python" / "jit" / "generated" / "generated_jit_views.h"
JIT_IR_H = ROOT / "Python" / "jit" / "ir" / "api" / "jit_ir.h"
METHOD_INTERNAL_H = ROOT / "Python" / "jit" / "method" / "internal.h"
METHOD_TARGET_H = ROOT / "Python" / "jit" / "target" / "api" / "jit_method_target.h"
METHOD_DOM_C = ROOT / "Python" / "jit" / "method" / "passes" / "dom.c"
TRACE_ANALYSIS_C = ROOT / "Python" / "jit" / "trace" / "passes" / "analysis.c"


def _load_rop_program():
    test_tools.skip_if_missing("cases_generator")
    with test_tools.imports_under_tool("cases_generator"):
        import rop_check
        import rop_syntax
        import rop_verify
    files = [rop_syntax.parse(p.read_text(), str(p)) for p in rop_check.source_files()]
    return rop_verify.verified(rop_check.load_files(files))


class TestImmediateKindSchemaParity(unittest.TestCase):
    """Verify ImmediateKind 100% parity with builders, HAS_IMM, and generated C tables."""

    @classmethod
    def setUpClass(cls):
        test_tools.skip_if_missing("cases_generator")
        with test_tools.imports_under_tool("cases_generator"):
            import rop_jit_ops
        cls.rjo = rop_jit_ops
        cls.program = _load_rop_program()
        cls.entries, cls.calls, cls.refused = rop_jit_ops.table(cls.program)
        cls.by_name = {e.name: e for e in cls.entries}

    def test_full_schema_validation_passes(self):
        self.rjo.check_full_schema(self.entries, self.refused)

    def test_immediate_kind_parity_with_builders_and_has_imm(self):
        IK = self.rjo.ImmediateKind
        Aspect = self.rjo.Aspect

        # All 8 previously-gapped ops + own.Close carry explicit ImmediateKind and HAS_IMM.
        expected_kinds = {
            "obj.LoadField": IK.FIELD_AT,
            "obj.StoreField": IK.FIELD_AT,
            "obj.InitField": IK.FIELD_AT,
            "core.Phi": IK.PHI_FLAGS,
            "trace.Flush": IK.FLUSH_WINDOW,
            "core.Slot": IK.STACK_SLOT_SIZE,
            "trace.Arg": IK.KERNEL_INDEX,
            "trace.Result": IK.KERNEL_INDEX,
            "own.Close": IK.CLOSE_FLAGS,
            "core.Const": IK.CONSTANT_BITS,
            "tpl.Load": IK.TEMPLATE_SLOT,
            "tpl.Store": IK.TEMPLATE_SLOT,
            "frame.Allocate": IK.FRAME_SKIP,
            "mem.Load64": IK.BYTE_OFFSET,
            "mem.Store64": IK.BYTE_OFFSET,
            "mem.Prefetch": IK.BYTE_OFFSET,
        }
        for name, want in expected_kinds.items():
            e = self.by_name[name]
            with self.subTest(op=name):
                self.assertIs(e.imm_kind, want)
                self.assertIn(Aspect.HAS_IMM, e.aspects)

        # Builder parity: parse every _PyJitB_<op>(...) signature in generated_jit_views.h.
        views_text = GEN_VIEWS_H.read_text()
        builder_sigs = dict(re.findall(
            r"static inline _PyJitNode\n(_PyJitB_\w+)\(([^)]*)\)",
            views_text,
        ))
        self.assertEqual(len(builder_sigs), len(self.entries))

        builder_imm_count = 0
        has_imm_count = 0
        for e in self.entries:
            bid = self.rjo.builder_id(e.name)
            sig = builder_sigs[bid]
            takes_int64 = "int64_t " in sig
            has_imm = Aspect.HAS_IMM in e.aspects
            if takes_int64:
                builder_imm_count += 1
            if has_imm:
                has_imm_count += 1
            with self.subTest(op=e.name):
                self.assertEqual(has_imm, e.imm_kind is not IK.NONE)
                if e.name == "own.Close":
                    self.assertIs(e.imm_kind, IK.CLOSE_FLAGS)
                    self.assertFalse(takes_int64)
                    self.assertTrue(has_imm)
                else:
                    self.assertEqual(takes_int64, e.imm_kind is not IK.NONE)
                    self.assertEqual(takes_int64, e.imm is not None)
                    self.assertEqual(takes_int64, has_imm)

        # Exact gap closure: every builder-imm op + own.Close == total HAS_IMM ops.
        self.assertEqual(has_imm_count, builder_imm_count + 1)
        self.assertEqual(builder_imm_count, 264)
        self.assertEqual(has_imm_count, 265)

    def test_generated_legality_bitsets_and_opinfo_fields_match_schema(self):
        h_text = GEN_OPS_H.read_text()
        ch_text = GEN_OPS_CH.read_text()

        for sym in (
            "} _PyJitOpImmKind;",
            "} _PyJitOpNamespace;",
            "_PyJIT_OP_WORDS",
            "_PyJit_LegalOps_Method[_PyJIT_OP_WORDS]",
            "_PyJit_LegalOps_Trace[_PyJIT_OP_WORDS]",
            "_PyJit_LegalOps_Kernel[_PyJIT_OP_WORDS]",
            "_PyJit_LegalOps_Lowerable[_PyJIT_OP_WORDS]",
        ):
            self.assertIn(sym, h_text)

        # Verify generated 64-bit legality bitsets match Entry contracts bit-for-bit.
        MM = self.rjo.ModeMask
        SM = self.rjo.StageMask
        expected_bitsets = {
            "_PyJit_LegalOps_Method": lambda e: MM.METHOD in e.allowed_modes,
            "_PyJit_LegalOps_Trace": lambda e: MM.TRACE in e.allowed_modes,
            "_PyJit_LegalOps_Kernel": lambda e: MM.KERNEL in e.allowed_modes,
            "_PyJit_LegalOps_Lowerable": lambda e: SM.CODEGEN in e.allowed_stages,
        }
        for name, pred in expected_bitsets.items():
            m = re.search(
                rf"const uint64_t {name}\[_PyJIT_OP_WORDS\] = \{{([^}}]+)\}};",
                ch_text,
            )
            self.assertIsNotNone(m, name)
            words = [int(x, 16) for x in re.findall(r"UINT64_C\((0x[0-9a-fA-F]+)\)", m.group(1))]
            self.assertEqual(len(words), self.rjo.op_words(self.entries))
            for idx, e in enumerate(self.entries):
                bit = bool(words[idx // 64] & (1 << (idx % 64)))
                self.assertEqual(bit, bool(pred(e)), f"{name} bit mismatch on {e.name}")

        # Verify every _PyJit_Ops row emits its exact _PyJIT_OP_IMM_* and _PyJIT_NS_* tokens.
        for e in self.entries:
            oid = self.rjo.op_id(e.name)
            want_tail = f"_PyJIT_OP_IMM_{e.imm_kind.name}, _PyJIT_NS_{e.namespace.name}}},"
            self.assertIn(f"[{oid}] = {{", ch_text)
            m = re.search(rf"\[{oid}\] = \{{[^\n]+", ch_text)
            self.assertIsNotNone(m, oid)
            self.assertTrue(m.group(0).endswith(want_tail), f"{oid}: {m.group(0)[-60:]}")

    def test_immediate_schema_validator_rejects_drift(self):
        IK = self.rjo.ImmediateKind
        Aspect = self.rjo.Aspect
        e = self.by_name["trace.Flush"]

        # Builder imm=None when imm_kind is FLUSH_WINDOW must fail.
        bad_imm = dataclasses.replace(e, imm=None)
        with self.assertRaisesRegex(self.rjo.ContractError, "disagrees with imm_kind"):
            self.rjo.check_immediate_schema([bad_imm])

        # Clearing HAS_IMM when imm_kind != NONE must fail.
        bad_aspect = dataclasses.replace(e)
        object.__setattr__(bad_aspect, "aspects", e.aspects & ~Aspect.HAS_IMM)
        with self.assertRaisesRegex(self.rjo.ContractError, "HAS_IMM"):
            self.rjo.check_immediate_schema([bad_aspect])

        # Non-own.Close op with CLOSE_FLAGS must fail.
        bad_close = dataclasses.replace(self.by_name["own.Dup"])
        object.__setattr__(bad_close, "imm_kind", IK.CLOSE_FLAGS)
        object.__setattr__(bad_close, "aspects", bad_close.aspects | Aspect.HAS_IMM)
        with self.assertRaisesRegex(self.rjo.ContractError, "only own.Close"):
            self.rjo.check_immediate_schema([bad_close])


class TestValidatedTraitSetsAndUnloweredOps(unittest.TestCase):
    """Verify build-time validation of all 11 trait sets and all 7 _PyJIT_LOWER_NONE ops."""

    @classmethod
    def setUpClass(cls):
        test_tools.skip_if_missing("cases_generator")
        with test_tools.imports_under_tool("cases_generator"):
            import rop_jit_ops
        cls.rjo = rop_jit_ops
        cls.program = _load_rop_program()
        cls.entries, cls.calls, cls.refused = rop_jit_ops.table(cls.program)

    def test_all_11_handwritten_trait_sets_validated(self):
        self.assertEqual(len(self.rjo.HANDWRITTEN_TRAIT_SETS), 11)
        self.rjo.check_trait_sets(self.entries)

        # Unknown/misspelled op in any trait set must be rejected.
        for set_name, ops in self.rjo.HANDWRITTEN_TRAIT_SETS.items():
            mutated = dict(self.rjo.HANDWRITTEN_TRAIT_SETS)
            mutated[set_name] = ops | {"nonexistent.TypoOp"}
            with self.subTest(trait_set=set_name):
                with self.assertRaisesRegex(self.rjo.ContractError, "unknown op"):
                    self.rjo.check_trait_sets(self.entries, trait_sets=mutated)

    def test_contradictory_trait_sets_rejected(self):
        base = dict(self.rjo.HANDWRITTEN_TRAIT_SETS)

        # METHOD_ONLY overlapping METHOD_FORBIDDEN.
        bad1 = dict(base, METHOD_FORBIDDEN_OPS=base["METHOD_FORBIDDEN_OPS"] | {"tpl.Load"})
        with self.assertRaisesRegex(self.rjo.ContractError, "contradictory METHOD_ONLY_OPS"):
            self.rjo.check_trait_sets(self.entries, trait_sets=bad1)

        # INLINE_CASES containing a single-case op.
        bad2 = dict(base, INLINE_CASES_OPS=base["INLINE_CASES_OPS"] | {"core.Const"})
        with self.assertRaisesRegex(self.rjo.ContractError, "INLINE_CASES_OPS"):
            self.rjo.check_trait_sets(self.entries, trait_sets=bad2)

        # RC_OPS containing a non-own op.
        bad3 = dict(base, RC_OPS=base["RC_OPS"] | {"core.Const"})
        with self.assertRaisesRegex(self.rjo.ContractError, "RC_OPS"):
            self.rjo.check_trait_sets(self.entries, trait_sets=bad3)

        # LINK_WRITER_OPS containing a non-writing op.
        bad4 = dict(base, LINK_WRITER_OPS=base["LINK_WRITER_OPS"] | {"core.Const"})
        with self.assertRaisesRegex(self.rjo.ContractError, "LINK_WRITER_OPS"):
            self.rjo.check_trait_sets(self.entries, trait_sets=bad4)

        # PINNED_OPS missing from DCE_ROOT_OPS.
        bad5 = dict(base, DCE_ROOT_OPS=base["DCE_ROOT_OPS"] - {"core.Frame"})
        with self.assertRaisesRegex(self.rjo.ContractError, "PINNED_OPS"):
            self.rjo.check_trait_sets(self.entries, trait_sets=bad5)

    def test_all_7_unlowered_ops_explicitly_classified(self):
        UR = self.rjo.UnloweredReason
        unlowered = {e.name: e for e in self.entries if e.lowering is self.rjo.Lowering.NONE}
        self.assertEqual(len(unlowered), 7)
        self.assertEqual(set(unlowered), set(self.rjo.UNLOWERED_OPS))
        for name, e in unlowered.items():
            self.assertIs(e.unlowered_reason, self.rjo.UNLOWERED_OPS[name])
        self.assertEqual(
            sum(1 for r in self.rjo.UNLOWERED_OPS.values() if r is UR.TRANSFER_ROW), 4
        )
        self.assertEqual(
            sum(1 for r in self.rjo.UNLOWERED_OPS.values() if r is UR.INLINE_ONLY_PARAM), 3
        )
        self.rjo.check_unlowered_ops(self.entries, self.refused)

        # Missing classification for an unlowered op must fail.
        dropped = dict(self.rjo.UNLOWERED_OPS)
        dropped.pop("frame.JitWarm")
        with self.assertRaisesRegex(self.rjo.ContractError, "unclassified _PyJIT_LOWER_NONE"):
            self.rjo.check_unlowered_ops(self.entries, self.refused, allowlist=dropped)

        # Stale classification for a lowered op must fail.
        stale = dict(self.rjo.UNLOWERED_OPS)
        stale["core.Const"] = UR.TRANSFER_ROW
        with self.assertRaisesRegex(self.rjo.ContractError, "stale UNLOWERED_OPS"):
            self.rjo.check_unlowered_ops(self.entries, self.refused, allowlist=stale)


class TestExhaustiveMjTermRefs(unittest.TestCase):
    """Verify exhaustive MJ_REFS_* column on MJ_TERM_LIST / MJ_TERM_TABLE and dom.c."""

    def test_every_mj_term_kind_has_mj_refs_entry_and_exhaustive_switch(self):
        target_h = METHOD_TARGET_H.read_text()
        internal_h = METHOD_INTERNAL_H.read_text()
        dom_c = METHOD_DOM_C.read_text()

        # Extract all MJTermKind enumerators from jit_method_target.h.
        m_enum = re.search(r"typedef enum \{(.*?)\} MJTermKind;", target_h, re.DOTALL)
        self.assertIsNotNone(m_enum)
        term_kinds = re.findall(r"\b(MJ_TERM_[A-Z0-9_]+)\b", m_enum.group(1))
        self.assertEqual(len(term_kinds), 16)

        # Extract MJTermRefLayout enumerators from method/internal.h.
        m_refs_enum = re.search(
            r"typedef enum \{(.*?)\} MJTermRefLayout;", internal_h, re.DOTALL
        )
        self.assertIsNotNone(m_refs_enum)
        ref_layouts = re.findall(r"\b(MJ_REFS_[A-Z0-9_]+)\b", m_refs_enum.group(1))
        self.assertGreaterEqual(len(ref_layouts), 8)

        # Extract MJ_TERM_TABLE rows and verify every MJTermKind carries a valid MJ_REFS_*.
        m_table = re.search(
            r"#define MJ_TERM_TABLE\(ROW, X\)(.*?)\n\n#define MJ_TERM_LIST",
            internal_h,
            re.DOTALL,
        )
        self.assertIsNotNone(m_table)
        row_matches = re.findall(
            r"ROW\(X,\s*(MJ_TERM_[A-Z0-9_]+),.*?(MJ_REFS_[A-Z0-9_]+)\)",
            m_table.group(1),
            re.DOTALL,
        )
        self.assertEqual([k for k, _ in row_matches], term_kinds)
        for kind, layout in row_matches:
            self.assertIn(layout, ref_layouts, f"{kind} -> {layout}")

        # Verify MJ_TERM_VISIT_REFS handles every MJ_REFS_* exhaustively with no default:.
        cfg_impl_h = (METHOD_INTERNAL_H.parent / "cfg_impl.h").read_text()
        m_visit = re.search(
            r"#define MJ_TERM_VISIT_REFS\(b, EMIT\)(.*?)while \(0\)",
            cfg_impl_h,
            re.DOTALL,
        )
        self.assertIsNotNone(m_visit)
        visit_cases = re.findall(r"case\s+(MJ_REFS_[A-Z0-9_]+)\s*:", m_visit.group(1))
        self.assertEqual(set(visit_cases), set(ref_layouts))
        self.assertNotIn("default:", m_visit.group(1))

        # Verify dom.c no longer has a hand-switched mj_mark_term_uses.
        m_mark = re.search(
            r"static void\nmj_mark_term_uses\([^)]*\)\n\{(.*?)\n\}",
            dom_c,
            re.DOTALL,
        )
        self.assertIsNotNone(m_mark)
        self.assertIn("mj_block_term_refs", m_mark.group(1))
        self.assertNotIn("switch (", m_mark.group(1))
        self.assertNotIn("default:", m_mark.group(1))

    def test_method_jit_terminators_live_through_dce(self):
        """Exercise branch, cases, take_args, alloc_init, gen_suspend, gen_return,
        and exit_dispatch terminators under Method JIT optimization."""
        class Point:
            __slots__ = ("x", "y")

            def __init__(self, x, y):
                self.x = x
                self.y = y

        def var_sum(*args):
            s = 0
            for v in args:
                s += v
            return s

        def gen_values(n):
            acc = 0
            for i in range(n):
                p = Point(i, i + 1)
                v = var_sum(p.x, p.y, i)
                acc += v
                if i % 2 == 0:
                    yield acc
            return acc

        def driver(n):
            g = gen_values(n)
            yielded = []
            try:
                while True:
                    yielded.append(next(g))
            except StopIteration as e:
                return yielded, e.value

        expected_y, expected_ret = driver(12)
        for _ in range(12):
            y, ret = driver(12)
            self.assertEqual(y, expected_y)
            self.assertEqual(ret, expected_ret)


class TestJitUseIterKeeperCoverage(unittest.TestCase):
    """Verify const-correct JitUseIter definition and ins->keeper preservation."""

    def test_jit_use_iter_header_and_adopters(self):
        ir_h = JIT_IR_H.read_text()
        dom_c = METHOD_DOM_C.read_text()
        analysis_c = TRACE_ANALYSIS_C.read_text()

        for sym in (
            "_PyJIT_USE_ARG",
            "_PyJIT_USE_KEEPER",
            "} JitUseKind;",
            "} JitUse;",
            "} JitUseIter;",
            "_PyJitUseIter_Span(",
            "_PyJitUseIter_Init(",
            "_PyJitUseIter_Next(",
        ):
            self.assertIn(sym, ir_h)

        # Ensure JitUseIter functions do not cast away const.
        m_iter = re.search(
            r"_PyJitUseIter_Span\(.*?static inline int\n_PyJitUseIter_Next\(.*?\n\}",
            ir_h,
            re.DOTALL,
        )
        self.assertIsNotNone(m_iter)
        self.assertNotIn("(_PyJitIR *)", m_iter.group(0))
        self.assertNotIn("(_PyJitRef *)", m_iter.group(0))

        # Adopted in both Method dom.c (_PyMethodOpt_DceBlock) and Trace analysis.c.
        self.assertGreaterEqual(dom_c.count("_PyJitUseIter_Span"), 2)
        self.assertGreaterEqual(dom_c.count("_PyJitUseIter_Next"), 2)
        self.assertGreaterEqual(analysis_c.count("_PyJitUseIter_Span"), 2)
        self.assertGreaterEqual(analysis_c.count("_PyJitUseIter_Next"), 2)

    def test_trace_defuse_and_dce_preserve_keeper_only_producer(self):
        """A non-DCE-root producer referenced ONLY via ins->keeper (zero operand
        uses) must remain live across Trace DefUse + DCE while an unrelated dead
        op is removed."""
        if capi is None or not hasattr(capi, "trace_optimize"):
            self.skipTest("_testinternalcapi.trace_optimize not available")

        def I(op, *args, **kw):
            return dict(op=op, args=args, **kw)

        # %0: borrowed list arg (word)
        # %1: obj ptr of %0
        # %2: borrowed load of List.items[0] (NOT a DCE root; ZERO operand uses,
        #     referenced SOLELY as ins->keeper of %3!)
        # %3: borrowed load of List.items[1] with keeper=%2
        # %4: core.Const 42
        # %5: dead arith.Add %4, %4 (must be removed by DCE)
        # %6: trace.Result %3 #0
        # %7: trace.Return
        ins = [
            I("trace.Arg", rep="word", own="borrowed", imm=0),           # 0
            I("val.AsObject", 0, rep="ptr"),                             # 1
            I("obj.LoadField", 1, field="List.items", rep="word",
              own="borrowed", imm=0, keeper=0),                          # 2 (keeper-only!)
            I("obj.LoadField", 1, field="List.items", rep="word",
              own="borrowed", imm=1, keeper=2),                          # 3
            I("core.Const", rep="i64", imm=42),                         # 4
            I("arith.Add", 4, 4, rep="i64"),                             # 5 (dead)
            I("trace.Result", 3, imm=0),                                 # 6
            I("trace.Return"),                                           # 7
        ]
        # Verify the input IR itself is valid.
        msg = capi.trace_verify(ins, [], True)
        self.assertIsNone(msg, f"input IR failed verification: {msg}")

        # Run DCE (bit 8) via trace_optimize (which builds _PyTraceDefUse_Build
        # via JitUseIter and runs full post-pass verification).
        DCE = 8
        out = capi.trace_optimize(ins, [], DCE, True)
        out_ops = [d["op"] for d in out["instructions"]]
        # Dead arith.Add is eliminated, while BOTH obj.LoadField ops survive
        # because %2 is kept alive solely by %3's ins->keeper.
        self.assertNotIn("arith.Add", out_ops)
        self.assertEqual(out_ops.count("obj.LoadField"), 2)
        loads = [d for d in out["instructions"] if d["op"] == "obj.LoadField"]
        self.assertGreaterEqual(loads[1]["keeper"], 0)
        self.assertEqual(out["instructions"][loads[1]["keeper"]]["op"], "obj.LoadField")

    def test_method_jit_dce_preserves_keepers_on_borrowed_loads(self):
        """Exercise Method JIT blocks with borrowed container loads + keepers
        and finalizer-sensitive objects through DCE and optimization."""
        released = []

        class Tracked:
            def __init__(self, v):
                self.v = v

            def __del__(self):
                released.append(self.v)

        def read_nested(n):
            total = 0
            for i in range(n):
                box = [Tracked(i), Tracked(i + 1000)]
                # Borrowed load kept alive by box; dead sibling computation exercises DCE.
                dead_calc = (i * 3 + 7) ^ (i + 11)
                first = box[0]
                total += first.v
                del box
            return total

        expected = sum(range(40))
        for _ in range(10):
            released.clear()
            self.assertEqual(read_nested(40), expected)
            gc.collect()
            self.assertEqual(len(released), 80)


if __name__ == "__main__":
    unittest.main()
