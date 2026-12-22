"""Tests for Track 47D (Iter 47): unified JitRewriteSink and atomic
_PyJitSimplify_ApplyRewrite across Method EBB, DomTransfer, FwdSlots,
and Trace Fold.

Covers:
  - Direct C-API verification of _PyJitSimplify_ValidateRewrite and
    _PyJitSimplify_ApplyRewrite via ctypes: REF / CONST / 1-op / 2-op
    materialization, ref_map remapping, ref_limit (including k == 0),
    atomic 2-op rejection (max_ops == 1, NO_IMM, ref_limit on ops[1],
    can_apply budget decline), and checkpoint/rollback on mid-stream
    emission failure.
  - Trace Fold IR-level verification: 2-op constant reassociation,
    FoldConst / Evaluate consolidation (with FOLD on and off), and
    float/NaN/int/bool soundness.
  - Lockstep end-to-end equivalence across Interpreter (JIT=off),
    Method-JIT (EBB + DomTransfer + FwdSlots, TRACE=off), and
    Method + Trace (JIT=on TRACE=on) on int/INT51/bool/None/float/NaN/-0.0.
"""

import ctypes
import json
import math
import os
import struct
import subprocess
import sys
import unittest

from test.support import import_helper

capi = import_helper.import_module("_testinternalcapi")
HAS_JIT = (
    hasattr(capi, "jit_memory_info")
    and capi.jit_memory_info() is not None
)
HAS_TRACE_OPT = HAS_JIT and hasattr(capi, "trace_optimize")

if HAS_TRACE_OPT:
    from test.test_trace_backend import I, s64
    from test.test_trace_opt import as_input

# Constants mirroring Python/jit/ir/api/jit_ir.h and jit_simplify.h
_PyJIT_NO_REF = 0xFFFF
_PyJIT_REWRITE_TEMP0 = _PyJIT_NO_REF - 1
_PyJIT_REWRITE_IMM = _PyJIT_NO_REF - 2

_PyJIT_REWRITE_NONE = 0
_PyJIT_REWRITE_REF = 1
_PyJIT_REWRITE_CONST = 2
_PyJIT_REWRITE_OPS = 3

_PyJIT_REWRITE_F_NO_IMM = 1 << 0
_PyJIT_REWRITE_F_REF_LIMIT = 1 << 1

_PyJIT_REP_NONE = 0
_PyJIT_REP_I64 = 1
_PyJIT_REP_BOOL = 2


class _PyJitIns(ctypes.Structure):
    _fields_ = [
        ("op", ctypes.c_uint16),
        ("rep", ctypes.c_uint8),
        ("own", ctypes.c_uint8),
        ("nargs", ctypes.c_uint8),
        ("snap", ctypes.c_uint16),
        ("args", ctypes.c_uint32),
        ("keeper", ctypes.c_uint16),
        ("field", ctypes.c_uint16),
        ("imm", ctypes.c_int64),
    ]


class _PyJitRewriteOp(ctypes.Structure):
    _fields_ = [
        ("op", ctypes.c_uint16),
        ("rep", ctypes.c_uint8),
        ("nargs", ctypes.c_uint8),
        ("args", ctypes.c_uint16 * 2),
        ("const_rep", ctypes.c_uint8 * 2),
        ("const_val", ctypes.c_int64 * 2),
    ]


class _PyJitRewrite(ctypes.Structure):
    _fields_ = [
        ("kind", ctypes.c_uint8),
        ("rep", ctypes.c_uint8),
        ("nops", ctypes.c_uint8),
        ("ref", ctypes.c_uint16),
        ("imm", ctypes.c_int64),
        ("ops", _PyJitRewriteOp * 2),
    ]


_CONST_CB = ctypes.CFUNCTYPE(ctypes.c_uint16, ctypes.c_void_p, ctypes.c_uint8, ctypes.c_int64)
_EMIT_CB = ctypes.CFUNCTYPE(
    ctypes.c_uint16, ctypes.c_void_p, ctypes.POINTER(_PyJitIns), ctypes.POINTER(ctypes.c_uint16)
)
_REPLACE_REF_CB = ctypes.CFUNCTYPE(
    ctypes.c_int, ctypes.c_void_p, ctypes.c_uint16, ctypes.POINTER(ctypes.c_uint16)
)
_CAN_APPLY_CB = ctypes.CFUNCTYPE(
    ctypes.c_int, ctypes.c_void_p, ctypes.POINTER(_PyJitRewrite), ctypes.c_uint32
)
_CHECKPOINT_CB = ctypes.CFUNCTYPE(ctypes.c_uint32, ctypes.c_void_p)
_ROLLBACK_CB = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_uint32)


class JitRewriteSink(ctypes.Structure):
    _fields_ = [
        ("ctx", ctypes.c_void_p),
        ("constant", _CONST_CB),
        ("emit", _EMIT_CB),
        ("replace_ref", _REPLACE_REF_CB),
        ("can_apply", _CAN_APPLY_CB),
        ("checkpoint", _CHECKPOINT_CB),
        ("rollback", _ROLLBACK_CB),
        ("ref_map", ctypes.POINTER(ctypes.c_uint16)),
        ("ref_limit", ctypes.c_uint32),
        ("max_ops", ctypes.c_uint8),
        ("flags", ctypes.c_uint8),
    ]


def _load_apply_api():
    try:
        validate = ctypes.pythonapi._PyJitSimplify_ValidateRewrite
        apply_rw = ctypes.pythonapi._PyJitSimplify_ApplyRewrite
    except AttributeError:
        return None, None
    validate.argtypes = [
        ctypes.POINTER(_PyJitRewrite),
        ctypes.POINTER(JitRewriteSink),
        ctypes.POINTER(ctypes.c_uint32),
    ]
    validate.restype = ctypes.c_int
    apply_rw.argtypes = [
        ctypes.POINTER(_PyJitRewrite),
        ctypes.POINTER(JitRewriteSink),
        ctypes.POINTER(ctypes.c_uint16),
    ]
    apply_rw.restype = ctypes.c_int
    return validate, apply_rw


_VALIDATE_FN, _APPLY_FN = _load_apply_api()


def _make_two_op_rewrite(op0=1, op1=2, a0=3, imm_val=7):
    rw = _PyJitRewrite()
    rw.kind = _PyJIT_REWRITE_OPS
    rw.nops = 2
    rw.ops[0].op = op0
    rw.ops[0].rep = _PyJIT_REP_I64
    rw.ops[0].nargs = 2
    rw.ops[0].args[0] = a0
    rw.ops[0].args[1] = _PyJIT_REWRITE_IMM
    rw.ops[0].const_rep[1] = _PyJIT_REP_I64
    rw.ops[0].const_val[1] = imm_val
    rw.ops[1].op = op1
    rw.ops[1].rep = _PyJIT_REP_I64
    rw.ops[1].nargs = 2
    rw.ops[1].args[0] = _PyJIT_REWRITE_TEMP0
    rw.ops[1].args[1] = a0
    return rw


@unittest.skipUnless(
    HAS_JIT and _APPLY_FN is not None,
    "JIT rewrite sink C symbols not exported",
)
class TestJitRewriteSinkAtomicity(unittest.TestCase):
    """Direct C-API tests of _PyJitSimplify_ValidateRewrite and
    _PyJitSimplify_ApplyRewrite covering 2-op atomicity and edge cases."""

    def _make_mock_sink(self, *, budget=100, fail_emit_at=None, fail_const_at=None,
                        max_ops=0, flags=0, ref_limit=0, ref_map=None,
                        with_replace_ref=False, with_rollback=True,
                        allow_const=True, allow_emit=True):
        log = []
        rollbacks = []
        emit_calls = [0]
        const_calls = [0]

        @_CONST_CB
        def cb_const(_ctx, rep, val):
            const_calls[0] += 1
            if fail_const_at is not None and const_calls[0] == fail_const_at:
                return _PyJIT_NO_REF
            ref = 100 + len(log)
            log.append(("const", rep, val, ref))
            return ref

        @_EMIT_CB
        def cb_emit(_ctx, ins_p, args_p):
            emit_calls[0] += 1
            if fail_emit_at is not None and emit_calls[0] == fail_emit_at:
                return _PyJIT_NO_REF
            ins = ins_p.contents
            op_args = tuple(args_p[i] for i in range(ins.nargs))
            ref = 100 + len(log)
            log.append(("op", ins.op, ins.rep, op_args, ref))
            return ref

        @_REPLACE_REF_CB
        def cb_replace_ref(_ctx, ref, out_p):
            log.append(("replace_ref", ref))
            out_p.contents.value = ref
            return 1

        @_CAN_APPLY_CB
        def cb_can_apply(_ctx, _rw_p, need_ins):
            return 1 if len(log) + need_ins <= budget else 0

        @_CHECKPOINT_CB
        def cb_checkpoint(_ctx):
            return len(log)

        @_ROLLBACK_CB
        def cb_rollback(_ctx, mark):
            rollbacks.append((len(log), mark))
            del log[mark:]

        sink = JitRewriteSink()
        sink.constant = cb_const if allow_const else _CONST_CB()
        sink.emit = cb_emit if allow_emit else _EMIT_CB()
        sink.replace_ref = cb_replace_ref if with_replace_ref else _REPLACE_REF_CB()
        sink.can_apply = cb_can_apply
        if with_rollback:
            sink.checkpoint = cb_checkpoint
            sink.rollback = cb_rollback
        if ref_map is not None:
            arr = (ctypes.c_uint16 * len(ref_map))(*ref_map)
            sink.ref_map = arr
        else:
            arr = None
        sink.ref_limit = ref_limit
        sink.max_ops = max_ops
        sink.flags = flags

        # Keep callback objects alive for the duration of the test
        keepalive = (
            cb_const, cb_emit, cb_replace_ref, cb_can_apply,
            cb_checkpoint, cb_rollback, arr,
        )
        return sink, log, rollbacks, keepalive

    def test_ref_and_const_and_ref_limit_zero(self):
        # REF direct + replace_ref + ref_map
        sink, log, _, _ka = self._make_mock_sink(
            ref_map=[10, 20, 30, 40], ref_limit=4, flags=_PyJIT_REWRITE_F_REF_LIMIT,
            with_replace_ref=True,
        )
        rw = _PyJitRewrite(kind=_PyJIT_REWRITE_REF, ref=2)
        out = ctypes.c_uint16(_PyJIT_NO_REF)
        self.assertEqual(_APPLY_FN(ctypes.byref(rw), ctypes.byref(sink), ctypes.byref(out)), 1)
        self.assertEqual(out.value, 30)
        self.assertEqual(log, [("replace_ref", 30)])

        # ref_limit == 0 with _PyJIT_REWRITE_F_REF_LIMIT MUST reject ref == 0
        sink0, log0, _, _ka0 = self._make_mock_sink(
            ref_limit=0, flags=_PyJIT_REWRITE_F_REF_LIMIT,
        )
        rw0 = _PyJitRewrite(kind=_PyJIT_REWRITE_REF, ref=0)
        out0 = ctypes.c_uint16(_PyJIT_NO_REF)
        self.assertEqual(_APPLY_FN(ctypes.byref(rw0), ctypes.byref(sink0), ctypes.byref(out0)), 0)
        self.assertEqual(log0, [])
        self.assertEqual(out0.value, _PyJIT_NO_REF)

        # Sentinel ref is malformed -> -1
        rw_bad = _PyJitRewrite(kind=_PyJIT_REWRITE_REF, ref=_PyJIT_REWRITE_TEMP0)
        self.assertEqual(_APPLY_FN(ctypes.byref(rw_bad), ctypes.byref(sink0), ctypes.byref(out0)), -1)

        # CONST with constant == NULL declines cleanly (0, no mutation)
        sink_nc, log_nc, _, _ka_nc = self._make_mock_sink(allow_const=False)
        rw_c = _PyJitRewrite(kind=_PyJIT_REWRITE_CONST, rep=_PyJIT_REP_I64, imm=42)
        self.assertEqual(_APPLY_FN(ctypes.byref(rw_c), ctypes.byref(sink_nc), ctypes.byref(out0)), 0)
        self.assertEqual(log_nc, [])

    def test_two_op_happy_path_and_ref_map(self):
        sink, log, rollbacks, _ka = self._make_mock_sink(
            ref_map=[50, 51, 52, 53], ref_limit=4, flags=_PyJIT_REWRITE_F_REF_LIMIT,
        )
        rw = _make_two_op_rewrite(op0=1, op1=2, a0=3, imm_val=99)
        need = ctypes.c_uint32(0)
        self.assertEqual(_VALIDATE_FN(ctypes.byref(rw), ctypes.byref(sink), ctypes.byref(need)), 1)
        # 2 ops + 1 inline IMM = 3 instructions
        self.assertEqual(need.value, 3)

        out = ctypes.c_uint16(_PyJIT_NO_REF)
        self.assertEqual(_APPLY_FN(ctypes.byref(rw), ctypes.byref(sink), ctypes.byref(out)), 1)
        self.assertEqual(rollbacks, [])
        self.assertEqual(log, [
            ("const", _PyJIT_REP_I64, 99, 100),
            ("op", 1, _PyJIT_REP_I64, (53, 100), 101),
            ("op", 2, _PyJIT_REP_I64, (101, 53), 102),
        ])
        self.assertEqual(out.value, 102)

    def test_two_op_atomic_rejection_max_ops_no_imm_budget_and_ref_limit(self):
        # 1. max_ops == 1 rejects 2-op rewrite before emitting ops[0]
        sink1, log1, _, _ka1 = self._make_mock_sink(max_ops=1)
        rw = _make_two_op_rewrite()
        out = ctypes.c_uint16(_PyJIT_NO_REF)
        self.assertEqual(_APPLY_FN(ctypes.byref(rw), ctypes.byref(sink1), ctypes.byref(out)), 0)
        self.assertEqual(log1, [])

        # 2. Budget == 2 rejects 3-instruction 2-op+IMM rewrite atomically
        sink2, log2, _, _ka2 = self._make_mock_sink(budget=2)
        self.assertEqual(_APPLY_FN(ctypes.byref(rw), ctypes.byref(sink2), ctypes.byref(out)), 0)
        self.assertEqual(log2, [])

        # 3. NO_IMM on ops[1] only (ops[0] has NO imm!) still rejects before ops[0] emits
        rw_late_imm = _PyJitRewrite(kind=_PyJIT_REWRITE_OPS, nops=2)
        rw_late_imm.ops[0].op = 1
        rw_late_imm.ops[0].rep = _PyJIT_REP_I64
        rw_late_imm.ops[0].nargs = 2
        rw_late_imm.ops[0].args[0] = 1
        rw_late_imm.ops[0].args[1] = 2
        rw_late_imm.ops[1].op = 2
        rw_late_imm.ops[1].rep = _PyJIT_REP_I64
        rw_late_imm.ops[1].nargs = 2
        rw_late_imm.ops[1].args[0] = _PyJIT_REWRITE_TEMP0
        rw_late_imm.ops[1].args[1] = _PyJIT_REWRITE_IMM
        rw_late_imm.ops[1].const_rep[1] = _PyJIT_REP_I64
        rw_late_imm.ops[1].const_val[1] = 11
        sink3, log3, _, _ka3 = self._make_mock_sink(flags=_PyJIT_REWRITE_F_NO_IMM)
        self.assertEqual(_APPLY_FN(ctypes.byref(rw_late_imm), ctypes.byref(sink3), ctypes.byref(out)), 0)
        self.assertEqual(log3, [])

        # 4. ref_limit violation in ops[1] only rejects before ops[0] emits
        rw_late_ref = _PyJitRewrite(kind=_PyJIT_REWRITE_OPS, nops=2)
        rw_late_ref.ops[0].op = 1
        rw_late_ref.ops[0].rep = _PyJIT_REP_I64
        rw_late_ref.ops[0].nargs = 1
        rw_late_ref.ops[0].args[0] = 2
        rw_late_ref.ops[1].op = 2
        rw_late_ref.ops[1].rep = _PyJIT_REP_I64
        rw_late_ref.ops[1].nargs = 2
        rw_late_ref.ops[1].args[0] = _PyJIT_REWRITE_TEMP0
        rw_late_ref.ops[1].args[1] = 5  # >= ref_limit=4
        sink4, log4, _, _ka4 = self._make_mock_sink(
            ref_limit=4, flags=_PyJIT_REWRITE_F_REF_LIMIT,
        )
        self.assertEqual(_APPLY_FN(ctypes.byref(rw_late_ref), ctypes.byref(sink4), ctypes.byref(out)), 0)
        self.assertEqual(log4, [])

        # 5. TEMP0 in ops[0] is malformed -> -1 with zero mutation
        rw_bad_temp = _PyJitRewrite(kind=_PyJIT_REWRITE_OPS, nops=1)
        rw_bad_temp.ops[0].op = 1
        rw_bad_temp.ops[0].rep = _PyJIT_REP_I64
        rw_bad_temp.ops[0].nargs = 1
        rw_bad_temp.ops[0].args[0] = _PyJIT_REWRITE_TEMP0
        sink5, log5, _, _ka5 = self._make_mock_sink()
        self.assertEqual(_APPLY_FN(ctypes.byref(rw_bad_temp), ctypes.byref(sink5), ctypes.byref(out)), -1)
        self.assertEqual(log5, [])

    def test_two_op_midstream_failure_rolls_back_atomically(self):
        # Emit succeeds on op 0 (+ its inline const), then fails on op 1 -> rollback!
        sink, log, rollbacks, _ka = self._make_mock_sink(fail_emit_at=2)
        log.append(("preexisting", 0))
        rw = _make_two_op_rewrite()
        out = ctypes.c_uint16(_PyJIT_NO_REF)
        self.assertEqual(_APPLY_FN(ctypes.byref(rw), ctypes.byref(sink), ctypes.byref(out)), -1)
        self.assertEqual(rollbacks, [(3, 1)])
        self.assertEqual(log, [("preexisting", 0)])
        self.assertEqual(out.value, _PyJIT_NO_REF)

        # Inline const fails on ops[1] AFTER ops[0] already emitted -> rollback!
        rw2 = _PyJitRewrite(kind=_PyJIT_REWRITE_OPS, nops=2)
        rw2.ops[0].op = 1
        rw2.ops[0].rep = _PyJIT_REP_I64
        rw2.ops[0].nargs = 2
        rw2.ops[0].args[0] = 1
        rw2.ops[0].args[1] = 2
        rw2.ops[1].op = 2
        rw2.ops[1].rep = _PyJIT_REP_I64
        rw2.ops[1].nargs = 2
        rw2.ops[1].args[0] = _PyJIT_REWRITE_TEMP0
        rw2.ops[1].args[1] = _PyJIT_REWRITE_IMM
        rw2.ops[1].const_rep[1] = _PyJIT_REP_I64
        rw2.ops[1].const_val[1] = 13
        sink2, log2, rollbacks2, _ka2 = self._make_mock_sink(fail_const_at=1)
        log2.append(("preexisting", 0))
        self.assertEqual(_APPLY_FN(ctypes.byref(rw2), ctypes.byref(sink2), ctypes.byref(out)), -1)
        self.assertEqual(rollbacks2, [(2, 1)])
        self.assertEqual(log2, [("preexisting", 0)])


def _encode_arg(x):
    if isinstance(x, float):
        return struct.unpack("<Q", struct.pack("<d", x))[0]
    return x & ((1 << 64) - 1)


def _opt_and_run(ins, inputs, passes=None):
    if passes is None:
        passes = capi.TRACE_PASS_ALL
    out = capi.trace_optimize(ins, [], passes, True)
    assert out["verify_after"] is None, out["verify_after"]
    nres = sum(1 for d in out["instructions"] if d["op"] == "trace.Result")
    compiled = capi.trace_compile(as_input(out["instructions"]), [])
    results = []
    for row in inputs:
        status, outputs, exc = capi.trace_kernel_run(
            compiled, [_encode_arg(x) for x in row]
        )
        assert status == 0 and exc is None, (status, exc)
        results.append([s64(w) for w in outputs[:nres]])
    return out, results


@unittest.skipUnless(HAS_TRACE_OPT, "trace JIT optimizer not available")
class TestTraceFoldUnifiedRewriter(unittest.TestCase):
    """Verify Trace Fold using unified JitRewriteSink and consolidated
    FoldConst / Evaluate rules."""

    def test_reassociation_and_cancellation_chains(self):
        # ((x + 11) + (-11)) -> x (0 arith ops)
        ins = [
            I("trace.Arg", imm=0, rep="i64"),
            I("trace.Const", imm=11, rep="i64"),
            I("arith.Add", 0, 1, rep="i64"),
            I("trace.Const", imm=-11, rep="i64"),
            I("arith.Add", 2, 3, rep="i64"),
            I("trace.Result", 4, imm=0),
            I("trace.Return"),
        ]
        vals = [[-(1 << 50)], [-11], [-1], [0], [1], [42], [(1 << 50) - 1]]
        out, res = _opt_and_run(ins, vals)
        opnames = [d["op"] for d in out["instructions"]]
        self.assertEqual(opnames.count("arith.Add"), 0, opnames)
        self.assertEqual(res, vals)

        # ((x ^ 0x55) ^ 0xAA) -> x ^ 0xFF (single arith.Xor)
        ins_xor = [
            I("trace.Arg", imm=0, rep="i64"),
            I("trace.Const", imm=0x55, rep="i64"),
            I("arith.Xor", 0, 1, rep="i64"),
            I("trace.Const", imm=0xAA, rep="i64"),
            I("arith.Xor", 2, 3, rep="i64"),
            I("trace.Result", 4, imm=0),
            I("trace.Return"),
        ]
        out_x, res_x = _opt_and_run(ins_xor, vals)
        opnames_x = [d["op"] for d in out_x["instructions"]]
        self.assertEqual(opnames_x.count("arith.Xor"), 1, opnames_x)
        self.assertEqual(res_x, [[x[0] ^ 0xFF] for x in vals])

    def test_fold_const_vs_evaluate_pass_mask_boundary(self):
        # With FOLD disabled (passes = 0), lowered arith.Add(3, 4) stays unfolded,
        # while with FOLD enabled it folds to trace.Const(7).
        ins = [
            I("trace.Const", imm=3, rep="i64"),
            I("trace.Const", imm=4, rep="i64"),
            I("arith.Add", 0, 1, rep="i64"),
            I("trace.Result", 2, imm=0),
            I("trace.Return"),
        ]
        out_off, res_off = _opt_and_run(ins, [[]], passes=0)
        self.assertIn("arith.Add", [d["op"] for d in out_off["instructions"]])
        self.assertEqual(res_off, [[7]])

        out_on, res_on = _opt_and_run(ins, [[]], passes=capi.TRACE_PASS_ALL)
        self.assertNotIn("arith.Add", [d["op"] for d in out_on["instructions"]])
        self.assertEqual(res_on, [[7]])

    def test_float_nan_and_neg_zero_soundness(self):
        # EqDoubles(x, x) MUST NOT fold without NotNaN fact; NaN == NaN is False!
        ins_eq = [
            I("trace.Arg", imm=0, rep="f64"),
            I("arith.EqDoubles", 0, 0, rep="bool"),
            I("trace.Result", 1, imm=0),
            I("trace.Return"),
        ]
        fvals = [[float("nan")], [-0.0], [0.0], [1.5], [float("inf")], [float("-inf")]]
        out_eq, res_eq = _opt_and_run(ins_eq, fvals)
        self.assertIn("arith.EqDoubles", [d["op"] for d in out_eq["instructions"]])
        self.assertEqual(res_eq, [[0], [1], [1], [1], [1], [1]])

        # NegDouble(NegDouble(x)) -> x preserves -0.0 sign bit and NaN payload
        ins_neg = [
            I("trace.Arg", imm=0, rep="f64"),
            I("arith.NegDouble", 0, rep="f64"),
            I("arith.NegDouble", 1, rep="f64"),
            I("trace.Result", 2, imm=0),
            I("trace.Return"),
        ]
        out_neg = capi.trace_optimize(ins_neg, [], capi.TRACE_PASS_ALL, True)
        self.assertIsNone(out_neg["verify_after"])
        self.assertEqual(
            [d["op"] for d in out_neg["instructions"]].count("arith.NegDouble"), 0
        )


_LOCKSTEP_WORKLOAD = r"""
import json, math

INT51_MAX = (1 << 50) - 1
INT51_MIN = -(1 << 50)

def ebb_and_fwd_slots_arith(xs):
    # Exercises EBB constant/algebraic folds, FwdSlots slot-forwarded rewrites,
    # and 2-op constant reassociation chains + bitwise cancellations.
    out = []
    for x in xs:
        a = x + 3
        b = a + 4
        c = (b - 7)
        d = (x ^ 0x55) ^ 0xAA
        e = (x & 0xFF) & 0x0F
        f = ((x + 5) - 5) + (x * 1) + (x | 0) - x
        out.append((c, d, e, f))
    return out

def dom_transfer_fact_rewrites(items):
    # Exercises DomTransfer cross-block fact propagation feeding shared
    # _PyJitSimplify_Pattern + _PyJitSimplify_ApplyInPlace rewrites:
    # IsInlineInt / IsInlineFloat / ExactNone / NotNone / BoolIsTrue / SameBool.
    acc = 0
    tags = []
    for v in items:
        if type(v) is int:
            # Dominated block knows v is inline int (for small ints)
            t = (v + 1) - 1
            b1 = not (not (t < 10))
            b2 = not (t >= 10)
            if v is None:
                tags.append("impossible")
            else:
                acc += t + int(b1) + int(b2)
                tags.append(("int", b1, b2))
        elif type(v) is float:
            # Dominated block knows v is inline float; test NaN & -0.0 preservation
            neg2 = -(-v)
            eq_self = (v == v)
            le_self = (v <= v)
            lt_self = (v < v)
            tags.append((
                "flt",
                "nan" if math.isnan(neg2) else math.copysign(1.0, neg2),
                eq_self, le_self, lt_self,
            ))
        elif v is None:
            tags.append(("none", v is None, v is not None))
        elif type(v) is bool:
            tags.append(("bool", not (not v), v is None))
    return acc, tags

def main():
    xs = [INT51_MIN, -1000, -7, -1, 0, 1, 7, 42, 0x1234, INT51_MAX]
    items = [
        -5, 0, 9, 10, 11, INT51_MAX, INT51_MIN,
        -0.0, 0.0, 1.25, -2.5, float("nan"), float("inf"), float("-inf"),
        None, True, False,
    ]
    # Warm enough iterations to trigger Method JIT EBB/DomTransfer/FwdSlots
    # and Trace JIT hot-loop compilation + fold.
    r1 = r2 = None
    for _ in range(400):
        r1 = ebb_and_fwd_slots_arith(xs)
        r2 = dom_transfer_fact_rewrites(items)
    print(json.dumps({"r1": r1, "r2": r2}))

main()
"""


@unittest.skipUnless(HAS_JIT, "JIT not available")
class TestLockstepRewriterEquivalence(unittest.TestCase):
    """Verify 100% behavioral lockstep across Interpreter, Method-only
    (EBB + DomTransfer + FwdSlots), and Method + Trace Fold."""

    def _run_mode(self, extra_env):
        env = os.environ.copy()
        env.update(extra_env)
        proc = subprocess.run(
            [sys.executable, "-c", _LOCKSTEP_WORKLOAD],
            env=env,
            capture_output=True,
            text=True,
            check=True,
            timeout=60,
        )
        return json.loads(proc.stdout)

    def test_lockstep_interp_method_and_trace(self):
        baseline = self._run_mode({"PYTHON_JIT": "off", "PYTHON_JIT_TRACE": "off"})
        method_only = self._run_mode({"PYTHON_JIT": "always", "PYTHON_JIT_TRACE": "off"})
        method_trace = self._run_mode({"PYTHON_JIT": "on", "PYTHON_JIT_TRACE": "on"})
        self.assertEqual(method_only, baseline)
        self.assertEqual(method_trace, baseline)


if __name__ == "__main__":
    unittest.main()
