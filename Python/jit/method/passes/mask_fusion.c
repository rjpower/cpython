/*
 * Checked 64-bit multiply-and-mask fusion and redundant bitmask elision pass
 * (_PyMethodPass_MaskFusion).
 *
 * Detects `(a * b) & mask` sequences where the multiply overflows inline int51
 * only because high bits are discarded by a following constant bitmask, rewrites
 * them into unchecked masked arithmetic, and elides the redundant downstream
 * bitwise-and block when all predecessors are proven masked.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_bitutils.h"        // _Py_popcount64()
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "opt.h"

/* Check whether block `b` is a pure FbHeader.counter tick block (e.g. from
 * Binary.Generic) that reads/writes no frame slots and jumps to b->succ[0]. */
static int
mj_is_pure_fb_tick_block(const MJMethod *m, JitBlockId bid)
{
    if (_PyMethodCfg_IsCold(m, bid) ||
        _PyMethodCfg_TermKind(m, bid) != MJ_TERM_JUMP ||
        !jit_block_is_valid(_PyMethodCfg_Succ(m, bid, 0)))
    {
        return 0;
    }
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    int saw_fb = 0;
    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        switch (ins->op) {
            case _PyJIT_OP_core_Const:
            case _PyJIT_OP_arith_Le:
            case _PyJIT_OP_arith_Sub:
            case _PyJIT_OP_core_Guard:
                break;
            case _PyJIT_OP_cache_Load:
            case _PyJIT_OP_cache_Store:
                if (ins->field != _PyJIT_FIELD_FbHeader_counter) {
                    return 0;
                }
                saw_fb = 1;
                break;
            default:
                return 0;
        }
    }
    return saw_fb;
}

/* Extract non-negative int51 constant mask M (0 <= M <= Py_INT_MAX) from a
 * trace.Const holding an inline PyValue word. */
static int
mj_const_inline_int51_mask(JitInsSpan sp, _PyJitRef r, int64_t *out_mask)
{
    if (r >= sp.n || sp.ins[r].op != _PyJIT_OP_core_Const) {
        return 0;
    }
    PyValueBorrow v = {(uint64_t)sp.ins[r].imm};
    if (!PyValue_IsInlineInt(v)) {
        return 0;
    }
    int64_t m = PyValue_InlineInt64(v);
    if (m < 0 || m > Py_INT_MAX) {
        return 0;
    }
    *out_mask = m;
    return 1;
}

/* Extract non-negative int51 mask M from a Scaled51 operand (either
 * val.IntScaled(const_inline_int) or a trace.Const holding M << Py_INT_SHIFT). */
static int
mj_scaled_const_mask(JitInsSpan sp, _PyJitRef r, int64_t *out_mask)
{
    if (r >= sp.n) {
        return 0;
    }
    const _PyJitIns *ins = &sp.ins[r];
    if (ins->op == _PyJIT_OP_val_IntScaled && ins->nargs == 1) {
        return mj_const_inline_int51_mask(sp, _PyJitSpan_Operands(sp, ins)[0], out_mask);
    }
    if (ins->op == _PyJIT_OP_core_Const && ins->rep == _PyJIT_REP_SCALED) {
        int64_t s = ins->imm;
        if (s < 0 || (s & (((int64_t)1 << Py_INT_SHIFT) - 1)) != 0) {
            return 0;
        }
        int64_t m = s >> Py_INT_SHIFT;
        if (m < 0 || m > Py_INT_MAX) {
            return 0;
        }
        *out_mask = m;
        return 1;
    }
    return 0;
}

typedef struct {
    int32_t ld_k;
    int32_t both_k;
    int32_t guard_k;
    int32_t scaled_k;
    int32_t and_k;
    int32_t from_k;
    int32_t clear_k;
    int     and_uses;
    int64_t mask;
} MJMaskConsumeInfo;

/* Check whether `b` consumes Frame.slots[tmp_slot] solely as one operand of
 * `(tmp & M)` with constant 0 <= M <= Py_INT_MAX and then clears/overwrites
 * Frame.slots[tmp_slot] before ANY deopt guard (except the single redundant
 * BothInlineInt(ld_k, const_inline_int) guard), raising op, or observer. */
static int
mj_block_consumes_slot_and_mask(const MJMethod *m, JitBlockId bid, int tmp_slot,
                                MJMaskConsumeInfo *out)
{
    if (_PyMethodCfg_IsCold(m, bid)) {
        return 0;
    }
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    MJMaskConsumeInfo info = {
        .ld_k = -1, .both_k = -1, .guard_k = -1, .scaled_k = -1,
        .and_k = -1, .from_k = -1, .clear_k = -1, .and_uses = 0, .mask = -1,
    };

    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
        int sl = -1;
        if (mj_is_cur_frame_slot_load(ir, ins, &sl) && sl == tmp_slot) {
            if (info.ld_k >= 0 || info.clear_k >= 0) {
                return 0;
            }
            info.ld_k = (int32_t)k;
            continue;
        }
        if (info.ld_k < 0) {
            continue;
        }
        if (info.clear_k < 0 && mj_is_cur_frame_slot_store(ir, ins, &sl) &&
            sl == tmp_slot)
        {
            if (info.and_k < 0) {
                return 0;
            }
            if ((a[1] < k && sp.ins[a[1]].op == _PyJIT_OP_core_Const &&
                 sp.ins[a[1]].imm == 0) ||
                (info.from_k >= 0 && a[1] == (_PyJitRef)info.from_k))
            {
                info.clear_k = (int32_t)k;
                continue;
            }
            return 0;
        }
        if (ins->keeper == (_PyJitRef)info.ld_k ||
            (info.from_k >= 0 && ins->keeper == (_PyJitRef)info.from_k))
        {
            return 0;
        }
        for (int j = 0; j < ins->nargs; j++) {
            if (a[j] == (_PyJitRef)info.ld_k) {
                if (ins->op == _PyJIT_OP_val_BothInlineInt && ins->nargs == 2) {
                    if (info.both_k == (int32_t)k) {
                        continue;
                    }
                    if (info.both_k < 0) {
                        _PyJitRef other = (j == 0) ? a[1] : a[0];
                        int64_t dummy_m = 0;
                        if (other == (_PyJitRef)info.ld_k ||
                            mj_const_inline_int51_mask(sp, other, &dummy_m))
                        {
                            info.both_k = (int32_t)k;
                            continue;
                        }
                    }
                    return 0;
                }
                if (ins->op == _PyJIT_OP_val_IntScaled && info.scaled_k < 0) {
                    info.scaled_k = (int32_t)k;
                    continue;
                }
                return 0;
            }
            if (info.both_k >= 0 && a[j] == (_PyJitRef)info.both_k &&
                ins->op == _PyJIT_OP_core_Guard && ins->nargs == 1 &&
                info.guard_k < 0)
            {
                info.guard_k = (int32_t)k;
                continue;
            }
            if (info.scaled_k >= 0 && a[j] == (_PyJitRef)info.scaled_k) {
                if (ins->op == _PyJIT_OP_arith_And && ins->nargs == 2 &&
                    info.and_k < 0)
                {
                    _PyJitRef other = (j == 0) ? a[1] : a[0];
                    if (mj_scaled_const_mask(sp, other, &info.mask)) {
                        info.and_k = (int32_t)k;
                        continue;
                    }
                }
                return 0;
            }
            if (info.and_k >= 0 && a[j] == (_PyJitRef)info.and_k) {
                info.and_uses++;
                if (info.from_k < 0 && ins->op == _PyJIT_OP_val_FromIntScaled &&
                    ins->nargs == 1)
                {
                    info.from_k = (int32_t)k;
                }
            }
        }
    }
    if (info.clear_k < 0 || info.and_k < 0 || info.mask < 0) {
        return 0;
    }
    /* Prove zero intervening guards (e.g. LoadGlobal dict-version guard),
     * raising ops, or frame-slot observers anywhere from block entry to clear_k. */
    int32_t v_load_k = -1, v_clear_k = -1;
    if (!_PyMethodOpt_SlotConsumedBeforeGuard(
            m, bid, tmp_slot, 0, info.guard_k, &v_load_k, &v_clear_k) ||
        v_load_k != info.ld_k || v_clear_k != info.clear_k)
    {
        return 0;
    }
    /* Make sure ld_k / scaled_k do not escape through the terminator. */
    if (mj_ref_used_by_term(m, bid, (_PyJitRef)info.ld_k) ||
        (info.scaled_k >= 0 &&
         mj_ref_used_by_term(m, bid, (_PyJitRef)info.scaled_k)))
    {
        return 0;
    }
    *out = info;
    return 1;
}

/* Extract a signed int51 constant from a Scaled51 operand (either
 * val.IntScaled(const_inline_int) or trace.Const(SCALED)). */
static int
mj_scaled_const_i64(JitInsSpan sp, _PyJitRef r, int64_t *out_val)
{
    if (r >= sp.n) {
        return 0;
    }
    const _PyJitIns *ins = &sp.ins[r];
    if (ins->op == _PyJIT_OP_val_IntScaled && ins->nargs == 1) {
        _PyJitRef src = _PyJitSpan_Operands(sp, ins)[0];
        if (src < sp.n && sp.ins[src].op == _PyJIT_OP_core_Const) {
            PyValueBorrow v = {(uint64_t)sp.ins[src].imm};
            if (PyValue_IsInlineInt(v)) {
                *out_val = PyValue_InlineInt64(v);
                return 1;
            }
        }
        return 0;
    }
    if (ins->op == _PyJIT_OP_core_Const && ins->rep == _PyJIT_REP_SCALED) {
        *out_val = Py_ARITHMETIC_RIGHT_SHIFT(int64_t, ins->imm, Py_INT_SHIFT);
        return 1;
    }
    return 0;
}

/* Rewrite `b` replacing `mul_k` (arith.MulChecked(a, b) with snap `mul_snap`)
 * with 64-bit wrapping `(ScaledIndex(a) * ScaledIndex(b)) & mask`, removing
 * its overflow guard.  When `and_k >= 0` (same-block Case 1), also elides
 * the redundant `arith.And` at `and_k`. */
static int
mj_rewrite_mul_checked_masked(MJMethod *m, JitBlockId bid, uint32_t mul_k,
                              int32_t from_k, int32_t and_k, int64_t mask)
{
    const _PyJitIR *old_ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan old_sp = _PyJitIR_Span(old_ir);
    uint32_t old_n = old_sp.n;
    if (old_n + 8 >= _PyJIT_MAX_INS) {
        return 0;
    }
    uint16_t mul_snap = old_sp.ins[mul_k].snap;
    if (mul_snap == _PyJIT_NO_SNAP || mul_snap >= _PyMethodCfg_NumGuards(m, bid)) {
        return 0;
    }
    JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_REBUILD);
    if (rw == NULL) {
        return -1;
    }
    _PyJitRef masked_word_ref = _PyJIT_NO_REF;
    for (uint32_t k = 0; k < old_n; k++) {
        const _PyJitIns *ins = &old_sp.ins[k];
        const _PyJitRef *oa = _PyJitSpan_Operands(old_sp, ins);
        if (k == mul_k) {
            JitLocId loc = _PyJitIR_InsLoc(old_ir, k);
            if (loc == JIT_LOC_NONE) {
                loc = mj_block_default_loc(m, bid);
            }
            _PyJitRef a0 = _PyJitRw_MapRef(rw, oa[0]);
            _PyJitRef a1 = _PyJitRw_MapRef(rw, oa[1]);
            _PyJitRef dummy = 0;
            _PyJitIns i_au = {
                .op = _PyJIT_OP_val_ScaledIndex, .rep = _PyJIT_REP_SIZE,
                .nargs = 1, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            };
            int64_t cval = 0;
            _PyJitRef r_au;
            if (mj_scaled_const_i64(old_sp, oa[0], &cval)) {
                _PyJitIns i_c0 = {
                    .op = _PyJIT_OP_core_Const, .rep = _PyJIT_REP_I64,
                    .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                    .imm = cval,
                };
                r_au = _PyJitRw_Emit(rw, loc, &i_c0, &dummy);
            }
            else {
                r_au = _PyJitRw_Emit(rw, loc, &i_au, &a0);
            }
            _PyJitRef r_bu;
            if (mj_scaled_const_i64(old_sp, oa[1], &cval)) {
                _PyJitIns i_c1 = {
                    .op = _PyJIT_OP_core_Const, .rep = _PyJIT_REP_I64,
                    .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                    .imm = cval,
                };
                r_bu = _PyJitRw_Emit(rw, loc, &i_c1, &dummy);
            }
            else {
                r_bu = _PyJitRw_Emit(rw, loc, &i_au, &a1);
            }
            _PyJitRef mul_args[2] = {r_au, r_bu};
            _PyJitIns i_mul = {
                .op = _PyJIT_OP_arith_Mul, .rep = _PyJIT_REP_I64,
                .nargs = 2, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            };
            _PyJitRef r_prod = _PyJitRw_Emit(rw, loc, &i_mul, mul_args);
            _PyJitIns i_cm = {
                .op = _PyJIT_OP_core_Const, .rep = _PyJIT_REP_I64,
                .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                .imm = mask,
            };
            _PyJitRef r_cm = _PyJitRw_Emit(rw, loc, &i_cm, &dummy);
            _PyJitRef and_args[2] = {r_prod, r_cm};
            _PyJitIns i_and = {
                .op = _PyJIT_OP_arith_And, .rep = _PyJIT_REP_I64,
                .nargs = 2, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            };
            _PyJitRef r_masked = _PyJitRw_Emit(rw, loc, &i_and, and_args);
            _PyJitIns i_fi = {
                .op = _PyJIT_OP_val_FromInlineInt, .rep = _PyJIT_REP_WORD,
                .nargs = 1, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            };
            masked_word_ref = _PyJitRw_Emit(rw, loc, &i_fi, &r_masked);
            _PyJitIns i_sc = {
                .op = _PyJIT_OP_val_IntScaled, .rep = _PyJIT_REP_SCALED,
                .nargs = 1, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            };
            _PyJitRef sc_ref = _PyJitRw_Emit(rw, loc, &i_sc, &masked_word_ref);
            if (sc_ref == _PyJIT_NO_REF) {
                _PyJitRw_Abort(rw);
                return -1;
            }
            _PyJitRw_Alias(rw, k, sc_ref);
            continue;
        }
        if (from_k >= 0 && k == (uint32_t)from_k && masked_word_ref != _PyJIT_NO_REF) {
            _PyJitRw_Alias(rw, k, masked_word_ref);
            continue;
        }
        if (and_k >= 0 && k == (uint32_t)and_k) {
            _PyJitRw_Alias(rw, k, _PyJitRw_MapRef(rw, (_PyJitRef)mul_k));
            continue;
        }
        uint16_t snap = ins->snap;
        if (snap != _PyJIT_NO_SNAP && snap > mul_snap) {
            snap--;
        }
        if (_PyJitRw_CloneWithSnap(rw, k, snap) == _PyJIT_NO_REF) {
            _PyJitRw_Abort(rw);
            return -1;
        }
    }
    /* Compact snaps and guard_targets by removing mul_snap. */
    _PyMethodCfg_RemoveGuard(m, bid, mul_snap);
    if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
        return -1;
    }
    _PyMethodOpt_DceBlock(m, bid);
    return 1;
}

typedef struct {
    int32_t target;
    int     cnt;
} MJPredTargetCtx;

static void
mj_count_target_cb(const MJBlockEdge *edge, void *vctx)
{
    MJPredTargetCtx *pc = (MJPredTargetCtx *)vctx;
    if (edge->target == pc->target) {
        pc->cnt++;
    }
}

/* Count incoming edges (succ[], guard_targets[], aux_edges) to `target` from
 * all blocks except `ignore1` and `ignore2`. */
static int
mj_count_preds_excluding(const MJMethod *m, int32_t target,
                         int32_t ignore1, int32_t ignore2)
{
    MJPredTargetCtx pc = { .target = target, .cnt = 0 };
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        if ((int32_t)bi == ignore1 || (int32_t)bi == ignore2) {
            continue;
        }
        _PyMethodCfg_ForEachEdge(m, jit_block_id((int32_t)bi),
                                 mj_count_target_cb, &pc);
    }
    return pc.cnt;
}

/* Append `and_b`'s body (with the redundant `BothInlineInt` guard and
 * `arith.And` + `FromIntScaled` elided) directly into `b` when `and_b` has no
 * other guards and terminates in MJ_TERM_JUMP; otherwise, if `and_b` has `b`
 * as sole predecessor, simplify `and_b` in place.  Leaves `and_b` untouched
 * whenever external rejoin paths (e.g. Binary.Generic tick block) still reach
 * `and_b`. */
static int
mj_elide_redundant_and_block(MJMethod *m, const MJDomTree *dt,
                             int32_t b_id, int32_t ovf_bid, int32_t ovf_ok,
                             int32_t next_bid, int bypass_tick,
                             int32_t and_bid, const MJMaskConsumeInfo *mi)
{
    if (mi->from_k < 0 || mi->and_uses != 1) {
        return 0;
    }
    JitBlockId bid = jit_block_id(b_id);
    JitBlockId and_id = jit_block_id(and_bid);
    if (mj_ref_used_by_term(m, and_id, (_PyJitRef)mi->and_k)) {
        return 0;
    }
    int32_t and_pw = _PyMethodCfg_PyWord(m, and_id);
    int gate_safe_inline = !_PyMethodCfg_HasBodyGate(m, and_id) ||
        (and_pw >= 0 &&
         (m->winfo[and_pw].handler == ROP_HANDLER_Binary_Generic ||
          m->winfo[and_pw].handler == ROP_HANDLER_Binary_Int_NB_AND));
    /* Fast path 1: inline guardless JUMP `and_id` directly into `bid` so
     * ForwardSlots can also forward `ld_k` and eliminate the temp-slot store
     * without disturbing `and_id` for any external rejoin path. */
    uint16_t expected_guards = (mi->guard_k >= 0) ? 1u : 0u;
    JitBlockId and_s0 = _PyMethodCfg_Succ(m, and_id, 0);
    _PyJitIR *bir = _PyMethodCfg_BlockIRMut(m, bid);
    const _PyJitIR *air = _PyMethodCfg_BlockIR(m, and_id);
    JitInsSpan asp = _PyJitIR_Span(air);
    if (gate_safe_inline &&
        _PyMethodCfg_TermKind(m, and_id) == MJ_TERM_JUMP &&
        jit_block_is_valid(and_s0) &&
        _PyMethodCfg_NumGuards(m, and_id) == expected_guards &&
        _PyMethodCfg_FastRet(m, and_id).kind == 0 &&
        !_PyMethodCfg_FastDrainAfter(m, and_id) &&
        !_PyMethodCfg_HasAuxEdges(m, and_id) &&
        _PyJitIR_NIns(bir) + asp.n + 4u < _PyJIT_MAX_INS)
    {
        uint32_t an = asp.n;
        _PyJitRef *amap = _PyJitZone_Alloc(&m->zone, (size_t)an * sizeof(_PyJitRef));
        if (amap == NULL) {
            return -1;
        }
        for (uint32_t k = 0; k < an; k++) {
            amap[k] = _PyJIT_NO_REF;
        }
        for (uint32_t k = 0; k < an; k++) {
            if ((int32_t)k == mi->guard_k) {
                continue;
            }
            if ((int32_t)k == mi->from_k) {
                amap[k] = amap[mi->ld_k];
                continue;
            }
            const _PyJitIns *ins = &asp.ins[k];
            JitArgBuf na;
            _PyJitSpan_CopyArgs(asp, ins, &na);
            for (int i = 0; i < ins->nargs; i++) {
                if (na.v[i] < an && amap[na.v[i]] != _PyJIT_NO_REF) {
                    na.v[i] = amap[na.v[i]];
                }
            }
            _PyJitIns copy = *ins;
            copy.snap = _PyJIT_NO_SNAP;
            if (copy.keeper < an && amap[copy.keeper] != _PyJIT_NO_REF) {
                copy.keeper = amap[copy.keeper];
            }
            amap[k] = _PyJitIR_EmitLike(bir, air, k, &copy, na.v);
            if (amap[k] == _PyJIT_NO_REF || _PyJitIR_Error(bir)) {
                return -1;
            }
        }
        _PyMethodCfg_MarkIRDirty(m, bid);
        _PyMethodCfg_SetSucc(m, bid, 0, and_s0);
        _PyMethodOpt_DceBlock(m, bid);
        return 1;
    }

    if (_PyMethodCfg_HasBodyGate(m, and_id)) {
        return 0;
    }

    /* Fast path 2: in-place elision when `bid` is the sole remaining live
     * predecessor of `and_bid` and external entry can be disabled. */
    if (dt == NULL || dt->is_must_ext[and_bid] || and_pw == 0 ||
        (and_pw > 0 && m->winfo[and_pw].is_exc_handler))
    {
        return 0;
    }
    if (mj_count_preds_excluding(m, ovf_bid, -1, -1) != 0 ||
        mj_count_preds_excluding(m, ovf_ok, ovf_bid, -1) != 0)
    {
        return 0;
    }
    int32_t ign2 = -1;
    if (bypass_tick) {
        int32_t next_pw = _PyMethodCfg_PyWord(m, jit_block_id(next_bid));
        if (dt->is_must_ext[next_bid] ||
            next_pw <= 0 ||
            m->winfo[next_pw].is_exc_handler ||
            mj_count_preds_excluding(m, next_bid, ovf_ok, -1) != 0)
        {
            return 0;
        }
        ign2 = next_bid;
    }
    if (mj_count_preds_excluding(m, and_bid, ovf_ok, ign2) != 1) {
        return 0;
    }
    if (bypass_tick) {
        (void)_PyMethodCfg_MarkNoExtEntry(m, jit_block_id(next_bid));
    }
    (void)_PyMethodCfg_MarkNoExtEntry(m, and_id);
    JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, and_id, JIT_RW_EDIT);
    if (rw == NULL) {
        return -1;
    }
    _PyJitRw_Replace(rw, (_PyJitRef)mi->from_k, (_PyJitRef)mi->ld_k);
    if (mi->guard_k >= 0) {
        _PyJitRw_Erase(rw, (uint32_t)mi->guard_k);
    }
    if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
        return -1;
    }
    if (mi->guard_k >= 0) {
        _PyMethodOpt_CompactBlockGuards(m, and_id);
    }
    _PyMethodOpt_DceBlock(m, and_id);
    return 1;
}

/* Fuse 64-bit `(a * b) & mask` where `0 <= mask <= Py_INT_MAX` across
 * `Binary.Int_NB_MULTIPLY` + `Binary.{Int_NB_AND,Generic}` (both same-block
 * and cross-block), eliminating int51 multiply overflow boxing and exits. */
typedef struct {
    int32_t from_k;
    int32_t and_k;
    int64_t mask;
    int     tmp_slot;
    int     store_k;
    int     guard_after_mul;
} MJMulUseScan;

static int
mj_scan_mul_uses(const _PyJitIR *ir, JitInsSpan sp, uint32_t mul_k,
                 MJMulUseScan *out)
{
    out->from_k = -1;
    out->and_k = -1;
    out->mask = -1;
    out->tmp_slot = -1;
    out->store_k = -1;
    out->guard_after_mul = 0;

    for (uint32_t j = mul_k + 1; j < sp.n; j++) {
        const _PyJitIns *u = &sp.ins[j];
        const _PyJitRef *ua = _PyJitSpan_Operands(sp, u);
        if (u->snap != _PyJIT_NO_SNAP) {
            out->guard_after_mul = 1;
        }
        if (out->store_k >= 0) {
            int rsl = -1;
            if ((mj_is_cur_frame_slot_load(ir, u, &rsl) && rsl == out->tmp_slot) ||
                mj_is_frame_slot_addr(u))
            {
                out->guard_after_mul = 1;
            }
            const _PyJitOpInfo *uinfo = &_PyJit_Ops[u->op];
            if ((uinfo->effects & (_PyJIT_EFFECT_raises |
                                   _PyJIT_EFFECT_runs_python |
                                   _PyJIT_EFFECT_polls |
                                   _PyJIT_EFFECT_switches_frame)) != 0 ||
                _PyJitOp_MayRunPython(uinfo) ||
                (u->op == _PyJIT_OP_own_Close &&
                 _PyJitClose_MayInvokeDealloc(u)))
            {
                out->guard_after_mul = 1;
            }
        }
        for (int ai = 0; ai < u->nargs; ai++) {
            if (ua[ai] == (_PyJitRef)mul_k) {
                if (u->op == _PyJIT_OP_val_FromIntScaled && out->from_k < 0) {
                    out->from_k = (int32_t)j;
                    continue;
                }
                if (u->op == _PyJIT_OP_arith_And && u->nargs == 2 &&
                    out->and_k < 0 && !out->guard_after_mul)
                {
                    _PyJitRef other = (ai == 0) ? ua[1] : ua[0];
                    if (mj_scaled_const_mask(sp, other, &out->mask)) {
                        out->and_k = (int32_t)j;
                        continue;
                    }
                }
                return 0;
            }
            if (out->from_k >= 0 && ua[ai] == (_PyJitRef)out->from_k) {
                int sl = -1;
                if (mj_is_cur_frame_slot_store(ir, u, &sl) &&
                    ai == 1 && out->store_k < 0)
                {
                    out->tmp_slot = sl;
                    out->store_k = (int32_t)j;
                    continue;
                }
                return 0;
            }
        }
    }
    return 1;
}

static int
mj_fuse_mul_and_mask(MJMethod *m, const MJDomTree *dt)
{
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    int any = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (dt != NULL && !dt->reach[bi]) {
            continue;
        }
        JitBlockId bid = jit_block_id((int32_t)bi);
        uint16_t ng = _PyMethodCfg_NumGuards(m, bid);
        if (_PyMethodCfg_IsCold(m, bid) || ng == 0) {
            continue;
        }
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        for (uint32_t k = 0; k < sp.n; k++) {
            const _PyJitIns *ins = &sp.ins[k];
            if (ins->op != _PyJIT_OP_arith_MulChecked || ins->nargs != 2 ||
                ins->imm != 0 || ins->snap == _PyJIT_NO_SNAP ||
                ins->snap >= ng)
            {
                continue;
            }
            int32_t ovf_bid = _PyMethodCfg_GuardTarget(m, bid, ins->snap).v;
            if (ovf_bid < 0 || (uint32_t)ovf_bid >= nb) {
                continue;
            }
            JitBlockId ovf_id = jit_block_id(ovf_bid);
            if (!_PyMethodCfg_IsCold(m, ovf_id) ||
                _PyMethodCfg_TermKind(m, ovf_id) != MJ_TERM_CASES ||
                _PyMethodCfg_TermCases(m, ovf_id)->call_op != _PyJIT_OP_arith_MultiplyWide)
            {
                continue;
            }

            /* Find uses of mul_k in b: check both same-block `arith.And` and
             * cross-block `FromIntScaled -> Frame.slots[tmp]`. */
            MJMulUseScan sc;
            if (!mj_scan_mul_uses(ir, sp, k, &sc)) {
                continue;
            }
            int32_t from_k = sc.from_k;
            int32_t and_k = sc.and_k;
            int64_t mask = sc.mask;
            int tmp_slot = sc.tmp_slot;
            int guard_after_mul = sc.guard_after_mul;
            /* Ensure mul_k/from_k don't escape via terminator. */
            if (mj_ref_used_by_term(m, bid, (_PyJitRef)k) ||
                (from_k >= 0 && mj_ref_used_by_term(m, bid, (_PyJitRef)from_k)))
            {
                continue;
            }

            /* Case 1: Same-block `MulChecked` + `And(const_mask)` where the
             * temp slot (if stored) is overwritten/cleared before ANY guard,
             * raising op, or frame-slot observer. */
            if (and_k >= 0 && mask >= 0) {
                int slot_safe = (tmp_slot < 0);
                if (!slot_safe && sc.store_k >= 0) {
                    int32_t load_k = -1;
                    int32_t clear_k = -1;
                    slot_safe = _PyMethodOpt_SlotConsumedBeforeGuard(
                        m, bid, tmp_slot, (uint32_t)sc.store_k + 1u, -1,
                        &load_k, &clear_k) && load_k < 0;
                }
                if (slot_safe) {
                    int r = mj_rewrite_mul_checked_masked(
                        m, bid, k, from_k, and_k, mask);
                    if (r < 0) {
                        return -1;
                    }
                    if (r > 0) {
                        any = 1;
                    }
                    break;
                }
            }

            /* Case 2: Cross-block `MulChecked -> Frame.slots[tmp_slot] -> jump`
             * followed by `[pure fb.Tick] -> And(slots[tmp_slot], mask)`. */
            int32_t next_bid = _PyMethodCfg_Succ(m, bid, 0).v;
            if (guard_after_mul || _PyMethodCfg_FastDrainAfter(m, bid) ||
                _PyMethodCfg_TermKind(m, bid) != MJ_TERM_JUMP ||
                next_bid < 0 || (uint32_t)next_bid >= nb ||
                tmp_slot < 0 || from_k < 0)
            {
                continue;
            }
            /* Verify ovf's success block joins the same next_bid. */
            int32_t ovf_ok = _PyMethodCfg_Succ(m, ovf_id, 0).v;
            if (ovf_ok < 0 || (uint32_t)ovf_ok >= nb ||
                _PyMethodCfg_TermKind(m, jit_block_id(ovf_ok)) != MJ_TERM_JUMP ||
                _PyMethodCfg_Succ(m, jit_block_id(ovf_ok), 0).v != next_bid)
            {
                continue;
            }
            int32_t and_bid = next_bid;
            int bypass_tick = 0;
            if (mj_is_pure_fb_tick_block(m, jit_block_id(next_bid))) {
                int32_t after_tick = _PyMethodCfg_Succ(m, jit_block_id(next_bid), 0).v;
                if (after_tick < 0 || (uint32_t)after_tick >= nb) {
                    continue;
                }
                and_bid = after_tick;
                bypass_tick = 1;
            }
            MJMaskConsumeInfo mi;
            if (!mj_block_consumes_slot_and_mask(m, jit_block_id(and_bid),
                                                 tmp_slot, &mi))
            {
                continue;
            }
            /* If the multiply also has a surviving same-block `And(mul, mask)`,
             * ensure Case 2's mask preserves every bit required by `mask`. */
            if (and_k >= 0 && (mask & ~mi.mask) != 0) {
                continue;
            }
            int r = mj_rewrite_mul_checked_masked(
                m, bid, k, from_k, -1, mi.mask);
            if (r < 0) {
                return -1;
            }
            if (r > 0) {
                if (bypass_tick) {
                    _PyMethodCfg_SetSucc(m, bid, 0, jit_block_id(and_bid));
                }
                if (mj_elide_redundant_and_block(
                        m, dt, (int32_t)bi, ovf_bid, ovf_ok,
                        next_bid, bypass_tick, and_bid, &mi) < 0)
                {
                    return -1;
                }
                any = 1;
            }
            break;
        }
    }
    return any;
}



int
_PyMethodPass_MaskFusion(MJMethod *m, MJPassCtx *ctx)
{
    const MJDomTree *dt = _PyMethodAn_Dom(ctx, MJ_AN_DOM_STRUCT);
    if (m->budget.exhausted) {
        return MJ_PASS_BUDGET;
    }
    if (m->failed) {
        return -1;
    }
    int mr = mj_fuse_mul_and_mask(m, dt);
    if (mr < 0) {
        return -1;
    }
    if (mr > 0) {
        return MJ_PASS_CHANGED_IR | MJ_PASS_CHANGED_CFG;
    }
    return MJ_PASS_UNCHANGED;
}

#endif  /* _PY_JIT_SUPPORTED */
