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
mj_is_pure_fb_tick_block(const MJBlock *b)
{
    if (b->is_cold || b->term != MJ_TERM_JUMP || b->succ[0] < 0) {
        return 0;
    }
    const _PyJitIR *ir = b->ir;
    int saw_fb = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        switch (ins->op) {
            case _PyJIT_OP_trace_Const:
            case _PyJIT_OP_arith_Le:
            case _PyJIT_OP_arith_Sub:
            case _PyJIT_OP_trace_Guard:
                break;
            case _PyJIT_OP_obj_LoadField:
            case _PyJIT_OP_obj_StoreField:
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
mj_const_inline_int51_mask(const _PyJitIR *ir, _PyJitRef r, int64_t *out_mask)
{
    if (r >= ir->nins || ir->ins[r].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    PyValueBorrow v = {(uint64_t)ir->ins[r].imm};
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
mj_scaled_const_mask(const _PyJitIR *ir, _PyJitRef r, int64_t *out_mask)
{
    if (r >= ir->nins) {
        return 0;
    }
    const _PyJitIns *ins = &ir->ins[r];
    if (ins->op == _PyJIT_OP_val_IntScaled && ins->nargs == 1) {
        return mj_const_inline_int51_mask(ir, _PyJitIR_Operands(ir, ins)[0], out_mask);
    }
    if (ins->op == _PyJIT_OP_trace_Const && ins->rep == _PyJIT_REP_SCALED) {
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
mj_block_consumes_slot_and_mask(const MJBlock *b, int tmp_slot,
                                MJMaskConsumeInfo *out)
{
    if (b->is_cold) {
        return 0;
    }
    const _PyJitIR *ir = b->ir;
    MJMaskConsumeInfo info = {
        .ld_k = -1, .both_k = -1, .guard_k = -1, .scaled_k = -1,
        .and_k = -1, .from_k = -1, .clear_k = -1, .and_uses = 0, .mask = -1,
    };

    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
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
            if ((a[1] < k && ir->ins[a[1]].op == _PyJIT_OP_trace_Const &&
                 ir->ins[a[1]].imm == 0) ||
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
                            mj_const_inline_int51_mask(ir, other, &dummy_m))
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
                ins->op == _PyJIT_OP_trace_Guard && ins->nargs == 1 &&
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
                    if (mj_scaled_const_mask(ir, other, &info.mask)) {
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
            b, tmp_slot, 0, info.guard_k, &v_load_k, &v_clear_k) ||
        v_load_k != info.ld_k || v_clear_k != info.clear_k)
    {
        return 0;
    }
    /* Make sure ld_k / scaled_k do not escape through the terminator. */
    _PyJitRef *trefs[MJ_MAX_TERM_REFS];
    int nt = mj_block_term_refs((MJBlock *)b, trefs);
    for (int i = 0; i < nt; i++) {
        if (*trefs[i] == (_PyJitRef)info.ld_k ||
            (info.scaled_k >= 0 && *trefs[i] == (_PyJitRef)info.scaled_k))
        {
            return 0;
        }
    }
    *out = info;
    return 1;
}

/* Extract a signed int51 constant from a Scaled51 operand (either
 * val.IntScaled(const_inline_int) or trace.Const(SCALED)). */
static int
mj_scaled_const_i64(const _PyJitIR *ir, _PyJitRef r, int64_t *out_val)
{
    if (r >= ir->nins) {
        return 0;
    }
    const _PyJitIns *ins = &ir->ins[r];
    if (ins->op == _PyJIT_OP_val_IntScaled && ins->nargs == 1) {
        _PyJitRef src = _PyJitIR_Operands(ir, ins)[0];
        if (src < ir->nins && ir->ins[src].op == _PyJIT_OP_trace_Const) {
            PyValueBorrow v = {(uint64_t)ir->ins[src].imm};
            if (PyValue_IsInlineInt(v)) {
                *out_val = PyValue_InlineInt64(v);
                return 1;
            }
        }
        return 0;
    }
    if (ins->op == _PyJIT_OP_trace_Const && ins->rep == _PyJIT_REP_SCALED) {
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
mj_rewrite_mul_checked_masked(MJMethod *m, MJBlock *b, uint32_t mul_k,
                              int32_t from_k, int32_t and_k, int64_t mask)
{
    _PyJitIR *old_ir = b->ir;
    uint32_t old_n = old_ir->nins;
    if (old_n + 8 >= _PyJIT_MAX_INS) {
        return 0;
    }
    uint16_t mul_snap = old_ir->ins[mul_k].snap;
    if (mul_snap == _PyJIT_NO_SNAP || mul_snap >= b->nguards) {
        return 0;
    }
    _PyJitIR *nir = _PyJitIR_New(&m->zone, 0);
    _PyJitRef *map = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(_PyJitRef));
    if (nir == NULL || map == NULL) {
        return -1;
    }
    _PyJitRef masked_word_ref = _PyJIT_NO_REF;
    for (uint32_t k = 0; k < old_n; k++) {
        const _PyJitIns *ins = &old_ir->ins[k];
        const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
        if (k == mul_k) {
            _PyJitRef a0 = map[oa[0]];
            _PyJitRef a1 = map[oa[1]];
            _PyJitRef dummy = 0;
            _PyJitIns i_au = {
                .op = _PyJIT_OP_val_ScaledIndex, .rep = _PyJIT_REP_SIZE,
                .nargs = 1, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            };
            int64_t cval = 0;
            _PyJitRef r_au;
            if (mj_scaled_const_i64(old_ir, oa[0], &cval)) {
                _PyJitIns i_c0 = {
                    .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_I64,
                    .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                    .imm = cval,
                };
                r_au = _PyJitIR_Emit(nir, &i_c0, &dummy);
            }
            else {
                r_au = _PyJitIR_Emit(nir, &i_au, &a0);
            }
            _PyJitRef r_bu;
            if (mj_scaled_const_i64(old_ir, oa[1], &cval)) {
                _PyJitIns i_c1 = {
                    .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_I64,
                    .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                    .imm = cval,
                };
                r_bu = _PyJitIR_Emit(nir, &i_c1, &dummy);
            }
            else {
                r_bu = _PyJitIR_Emit(nir, &i_au, &a1);
            }
            _PyJitRef mul_args[2] = {r_au, r_bu};
            _PyJitIns i_mul = {
                .op = _PyJIT_OP_arith_Mul, .rep = _PyJIT_REP_I64,
                .nargs = 2, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            };
            _PyJitRef r_prod = _PyJitIR_Emit(nir, &i_mul, mul_args);
            _PyJitIns i_cm = {
                .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_I64,
                .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                .imm = mask,
            };
            _PyJitRef r_cm = _PyJitIR_Emit(nir, &i_cm, &dummy);
            _PyJitRef and_args[2] = {r_prod, r_cm};
            _PyJitIns i_and = {
                .op = _PyJIT_OP_arith_And, .rep = _PyJIT_REP_I64,
                .nargs = 2, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            };
            _PyJitRef r_masked = _PyJitIR_Emit(nir, &i_and, and_args);
            _PyJitIns i_fi = {
                .op = _PyJIT_OP_val_FromInlineInt, .rep = _PyJIT_REP_WORD,
                .nargs = 1, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            };
            masked_word_ref = _PyJitIR_Emit(nir, &i_fi, &r_masked);
            _PyJitIns i_sc = {
                .op = _PyJIT_OP_val_IntScaled, .rep = _PyJIT_REP_SCALED,
                .nargs = 1, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            };
            map[k] = _PyJitIR_Emit(nir, &i_sc, &masked_word_ref);
            if (map[k] == _PyJIT_NO_REF || nir->error) {
                return -1;
            }
            continue;
        }
        if (from_k >= 0 && k == (uint32_t)from_k && masked_word_ref != _PyJIT_NO_REF) {
            map[k] = masked_word_ref;
            continue;
        }
        if (and_k >= 0 && k == (uint32_t)and_k) {
            map[k] = map[mul_k];
            continue;
        }
        assert(ins->nargs <= _PyJIT_MAX_ARGS);
        _PyJitRef na[_PyJIT_MAX_ARGS];
        for (int i = 0; i < ins->nargs && i < _PyJIT_MAX_ARGS; i++) {
            na[i] = (oa[i] < old_n) ? map[oa[i]] : oa[i];
        }
        _PyJitIns copy = *ins;
        if (copy.keeper < old_n) {
            copy.keeper = map[copy.keeper];
        }
        if (copy.snap != _PyJIT_NO_SNAP && copy.snap > mul_snap) {
            copy.snap--;
        }
        map[k] = _PyJitIR_Emit(nir, &copy, na);
        if (map[k] == _PyJIT_NO_REF || nir->error) {
            return -1;
        }
    }
    _PyJitRef *trefs[MJ_MAX_TERM_REFS];
    int nt = mj_block_term_refs(b, trefs);
    for (int i = 0; i < nt; i++) {
        if (*trefs[i] < old_n) {
            *trefs[i] = map[*trefs[i]];
        }
    }
    for (uint16_t ci = 0; ci < b->nclose_ips; ci++) {
        if (b->close_ips[ci].ins_idx < old_n) {
            b->close_ips[ci].ins_idx = (uint16_t)map[b->close_ips[ci].ins_idx];
        }
    }
    /* Compact snaps and guard_targets by removing mul_snap. */
    for (uint16_t g = mul_snap; g + 1 < b->nguards; g++) {
        b->guard_targets[g] = b->guard_targets[g + 1];
        old_ir->snaps[g] = old_ir->snaps[g + 1];
    }
    nir->snaps = old_ir->snaps;
    nir->nsnaps = old_ir->nsnaps - 1;
    nir->snaps_cap = old_ir->snaps_cap;
    b->nguards = (uint16_t)nir->nsnaps;
    b->ir = nir;
    _PyMethodOpt_DceBlock(&m->zone, b);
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
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        if ((int32_t)bi == ignore1 || (int32_t)bi == ignore2) {
            continue;
        }
        _PyMethodOpt_BlockForEachEdge(&m->blocks[bi], mj_count_target_cb, &pc);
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
    MJBlock *b = &m->blocks[b_id];
    MJBlock *and_b = &m->blocks[and_bid];
    if (and_b->has_body_gate ||
        mj_ref_used_by_term(and_b, (_PyJitRef)mi->and_k))
    {
        return 0;
    }
    /* Fast path 1: inline guardless JUMP `and_b` directly into `b` so
     * ForwardSlots can also forward `ld_k` and eliminate the temp-slot store
     * without disturbing `and_b` for any external rejoin path. */
    uint16_t expected_guards = (mi->guard_k >= 0) ? 1u : 0u;
    if (and_b->term == MJ_TERM_JUMP && and_b->succ[0] >= 0 &&
        and_b->nguards == expected_guards &&
        and_b->has_fast_ret == 0 && !_PyMethodOpt_BlockHasAuxEdges(and_b) &&
        b->ir->nins + and_b->ir->nins + 4u < _PyJIT_MAX_INS)
    {
        const _PyJitIR *air = and_b->ir;
        uint32_t an = air->nins;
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
            const _PyJitIns *ins = &air->ins[k];
            const _PyJitRef *oa = _PyJitIR_Operands(air, ins);
            assert(ins->nargs <= _PyJIT_MAX_ARGS);
            _PyJitRef na[_PyJIT_MAX_ARGS];
            for (int i = 0; i < ins->nargs && i < _PyJIT_MAX_ARGS; i++) {
                na[i] = (oa[i] < an && amap[oa[i]] != _PyJIT_NO_REF)
                    ? amap[oa[i]] : oa[i];
            }
            _PyJitIns copy = *ins;
            copy.snap = _PyJIT_NO_SNAP;
            if (copy.keeper < an && amap[copy.keeper] != _PyJIT_NO_REF) {
                copy.keeper = amap[copy.keeper];
            }
            amap[k] = _PyJitIR_Emit(b->ir, &copy, na);
            if (amap[k] == _PyJIT_NO_REF || b->ir->error) {
                return -1;
            }
        }
        if (and_b->nclose_ips > 0) {
            uint16_t need = (uint16_t)(b->nclose_ips + and_b->nclose_ips);
            if (need > b->close_ips_cap) {
                MJCloseIp *nc = _PyJitZone_Alloc(
                    &m->zone, (size_t)need * sizeof(MJCloseIp));
                if (nc == NULL) {
                    return -1;
                }
                if (b->nclose_ips > 0) {
                    memcpy(nc, b->close_ips,
                           (size_t)b->nclose_ips * sizeof(MJCloseIp));
                }
                b->close_ips = nc;
                b->close_ips_cap = need;
            }
            for (uint16_t ci = 0; ci < and_b->nclose_ips; ci++) {
                uint16_t oi = and_b->close_ips[ci].ins_idx;
                if (oi < an && amap[oi] != _PyJIT_NO_REF) {
                    b->close_ips[b->nclose_ips++] = (MJCloseIp){
                        .ins_idx = (uint16_t)amap[oi],
                        .py_word = and_b->close_ips[ci].py_word,
                    };
                }
            }
        }
        b->succ[0] = and_b->succ[0];
        _PyMethodOpt_DceBlock(&m->zone, b);
        return 1;
    }

    /* Fast path 2: in-place elision when `b` is the sole remaining live
     * predecessor of `and_bid` and external entry can be disabled. */
    if (dt == NULL || dt->is_must_ext[and_bid] || and_b->py_word == 0 ||
        (and_b->py_word > 0 && m->winfo[and_b->py_word].is_exc_handler))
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
        if (dt->is_must_ext[next_bid] ||
            m->blocks[next_bid].py_word <= 0 ||
            m->winfo[m->blocks[next_bid].py_word].is_exc_handler ||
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
        m->blocks[next_bid].no_ext_entry = 1;
    }
    and_b->no_ext_entry = 1;
    mj_replace_ref(and_b, (_PyJitRef)mi->from_k, (_PyJitRef)mi->ld_k);
    if (mi->guard_k >= 0) {
        mj_erase_ins(and_b->ir, (uint32_t)mi->guard_k);
        _PyMethodOpt_CompactBlockGuards(and_b);
    }
    _PyMethodOpt_DceBlock(&m->zone, and_b);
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
mj_scan_mul_uses(const _PyJitIR *ir, uint32_t mul_k, MJMulUseScan *out)
{
    out->from_k = -1;
    out->and_k = -1;
    out->mask = -1;
    out->tmp_slot = -1;
    out->store_k = -1;
    out->guard_after_mul = 0;

    for (uint32_t j = mul_k + 1; j < ir->nins; j++) {
        const _PyJitIns *u = &ir->ins[j];
        const _PyJitRef *ua = _PyJitIR_Operands(ir, u);
        if (u->snap != _PyJIT_NO_SNAP) {
            out->guard_after_mul = 1;
        }
        if (out->store_k >= 0) {
            const _PyJitOpInfo *uinfo = &_PyJit_Ops[u->op];
            if ((uinfo->effects & (_PyJIT_EFFECT_raises |
                                   _PyJIT_EFFECT_runs_python |
                                   _PyJIT_EFFECT_polls |
                                   _PyJIT_EFFECT_switches_frame)) != 0 ||
                uinfo->reentry >= _PyJIT_REENTRY_DRAINS ||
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
                    if (mj_scaled_const_mask(ir, other, &out->mask)) {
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
    uint32_t nb = m->nblocks;
    int any = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (dt != NULL && !dt->reach[bi]) {
            continue;
        }
        MJBlock *b = &m->blocks[bi];
        if (b->is_cold || b->nguards == 0) {
            continue;
        }
        const _PyJitIR *ir = b->ir;
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->op != _PyJIT_OP_arith_MulChecked || ins->nargs != 2 ||
                ins->imm != 0 || ins->snap == _PyJIT_NO_SNAP ||
                ins->snap >= b->nguards)
            {
                continue;
            }
            int32_t ovf_bid = b->guard_targets[ins->snap];
            if (ovf_bid < 0 || (uint32_t)ovf_bid >= nb) {
                continue;
            }
            const MJBlock *ovf = &m->blocks[ovf_bid];
            if (!ovf->is_cold || ovf->term != MJ_TERM_CASES ||
                ovf->u.cases.call_op != _PyJIT_OP_arith_MultiplyWide)
            {
                continue;
            }

            /* Find uses of mul_k in b: check both same-block `arith.And` and
             * cross-block `FromIntScaled -> Frame.slots[tmp]`. */
            MJMulUseScan sc;
            if (!mj_scan_mul_uses(ir, k, &sc)) {
                continue;
            }
            int32_t from_k = sc.from_k;
            int32_t and_k = sc.and_k;
            int64_t mask = sc.mask;
            int tmp_slot = sc.tmp_slot;
            int guard_after_mul = sc.guard_after_mul;
            /* Ensure mul_k/from_k don't escape via terminator. */
            int bad_use = 0;
            _PyJitRef *trefs[MJ_MAX_TERM_REFS];
            int nt = mj_block_term_refs(b, trefs);
            for (int ti = 0; ti < nt; ti++) {
                if (*trefs[ti] == (_PyJitRef)k ||
                    (from_k >= 0 && *trefs[ti] == (_PyJitRef)from_k))
                {
                    bad_use = 1;
                    break;
                }
            }
            if (bad_use) {
                continue;
            }

            /* Case 1: Same-block `MulChecked` + `And(const_mask)` where the
             * temp slot (if stored) is overwritten/cleared before ANY guard,
             * raising op, or frame-slot observer. */
            if (and_k >= 0 && mask >= 0) {
                int slot_safe = (tmp_slot < 0);
                if (!slot_safe && sc.store_k >= 0) {
                    int32_t clear_k = -1;
                    slot_safe = _PyMethodOpt_SlotConsumedBeforeGuard(
                        b, tmp_slot, (uint32_t)sc.store_k + 1u, -1,
                        NULL, &clear_k);
                }
                if (slot_safe) {
                    int r = mj_rewrite_mul_checked_masked(
                        m, b, k, from_k, and_k, mask);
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
            if (guard_after_mul || b->term != MJ_TERM_JUMP || b->succ[0] < 0 ||
                tmp_slot < 0 || from_k < 0)
            {
                continue;
            }
            int32_t next_bid = b->succ[0];
            if ((uint32_t)next_bid >= nb) {
                continue;
            }
            /* Verify ovf's success block joins the same next_bid. */
            int32_t ovf_ok = ovf->succ[0];
            if (ovf_ok < 0 || (uint32_t)ovf_ok >= nb ||
                m->blocks[ovf_ok].term != MJ_TERM_JUMP ||
                m->blocks[ovf_ok].succ[0] != next_bid)
            {
                continue;
            }
            int32_t and_bid = next_bid;
            int bypass_tick = 0;
            if (mj_is_pure_fb_tick_block(&m->blocks[next_bid])) {
                int32_t after_tick = m->blocks[next_bid].succ[0];
                if (after_tick < 0 || (uint32_t)after_tick >= nb) {
                    continue;
                }
                and_bid = after_tick;
                bypass_tick = 1;
            }
            MJMaskConsumeInfo mi;
            if (!mj_block_consumes_slot_and_mask(&m->blocks[and_bid],
                                                 tmp_slot, &mi))
            {
                continue;
            }
            int r = mj_rewrite_mul_checked_masked(
                m, b, k, from_k, -1, mi.mask);
            if (r < 0) {
                return -1;
            }
            if (r > 0) {
                if (bypass_tick) {
                    b->succ[0] = and_bid;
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
    const MJDomTree *dt = (ctx->valid_an & MJ_AN_DOM) ? &ctx->dt : NULL;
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
