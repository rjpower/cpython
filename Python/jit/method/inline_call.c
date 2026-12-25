/*
 * Call-arm entry guards, two-phase caller commit, nested call dispatch, and
 * top-level entry points (_PyMethodJit_TryInlineCall, _PyMethodJit_TryInlineCallPoly)
 * for the Method JIT small-callee inliner.
 *
 * Entry guards validate callee identity, defaults/kwdefaults versions, shape,
 * and C-stack headroom before mutating caller frame state. Profitability and
 * CFG analysis live in inline_plan.c; virtual-frame slot expansion and lazy
 * frame materialization live in inline_vframe.c.
 */

#include "Python.h"
#include "pycore_attr_recipe.h"
#include "pycore_code.h"
#include "pycore_collections.h"
#include "pycore_dict.h"
#include "pycore_frame.h"
#include "pycore_function.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "jit_intrinsic_emit.h"
#include "jit_intrinsics.h"
#include "jit_log.h"
#include "pycore_pystate.h"
#include "pycore_rop_metadata.h"
#include "pycore_runtime.h"
#include "pycore_typeobject.h"
#include "jit_ir.h"
#include "jit_method.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "jit_template.h"
#include "inline.h"
#include "retire.h"
#include "special.h"

/* Return 1 if block `bid`'s IR ins[start_ins..nins) emitted an own.Close that may
 * queue a finalizer and was not followed by a pending-finalizer/observer check. */
static int
inl_block_needs_vframe_drain_after(const MJMethod *m, JitBlockId bid,
                                   uint32_t start_ins)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    if (ir == NULL) {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (start_ins >= sp.n) {
        return 0;
    }
    int pending = 0;
    for (uint32_t k = start_ins; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->op == _PyJIT_OP_own_Close) {
            if (_PyJitClose_MayInvokeDealloc(ins)) {
                pending = 1;
            }
        }
        else if (ins->op == _PyJIT_OP_arith_And && ins->nargs == 2) {
            const _PyJitRef *ops = _PyJitSpan_Operands(sp, ins);
            _PyJitRef lhs = ops[0], rhs = ops[1];
            if (lhs < k && rhs < k &&
                sp.ins[lhs].op == _PyJIT_OP_thread_Load &&
                sp.ins[lhs].field == _PyJIT_FIELD_Thread_eval_breaker &&
                sp.ins[rhs].op == _PyJIT_OP_core_Const &&
                (sp.ins[rhs].imm & (int64_t)_PY_FINALIZERS_PENDING_BIT) != 0)
            {
                pending = 0;
            }
        }
    }
    return pending;
}

static int32_t
inl_find_word_for_bid(const MJInlineCtx *ic, int32_t bid, uint32_t hint_w)
{
    const MJInlinePlan *plan = ic->plan;
    if (bid < 0) {
        return -1;
    }
    if (hint_w < plan->exec->nwords && ic->word_bid[hint_w] == bid) {
        return (int32_t)hint_w;
    }
    for (uint32_t w = plan->start_w; w < plan->exec->nwords; w++) {
        if (ic->word_bid[w] == bid) {
            return (int32_t)w;
        }
    }
    return -1;
}

/* Ensure any non-cold block that closed a potentially finalizing value during
 * `cw` checks _PY_FINALIZERS_PENDING_BIT and materializes before the next
 * callee word runs, matching immediate __del__ / weakref timing. */
static int
inl_drain_after_word(MJInlineCtx *ic, MJBlockEmit *pbe, uint32_t cw,
                     int32_t next_cw, int32_t pre_bid, uint32_t pre_nins,
                     uint32_t pre_nblocks)
{
    MJMethod *m = ic->m;
    const MJInlinePlan *plan = ic->plan;
    uint32_t nw = cw + plan->wlen[cw];
    if (next_cw >= 0) {
        uint32_t scan_start = (pbe->bid == pre_bid) ? pre_nins : 0;
        if (inl_block_needs_vframe_drain_after(m, jit_block_id(pbe->bid), scan_start)) {
            if (_PyMethodInline_EmitDrainGuard(ic, pbe, cw, (uint32_t)next_cw) < 0) {
                return -1;
            }
        }
    }
    uint32_t end_nblocks = m->nblocks;
    for (uint32_t idx = 0; idx <= end_nblocks - pre_nblocks; idx++) {
        int32_t bi = (idx == 0) ? pre_bid : (int32_t)(pre_nblocks + idx - 1);
        if (bi < 0 || (uint32_t)bi >= end_nblocks) {
            continue;
        }
        if (next_cw >= 0 && bi == pbe->bid) {
            continue;
        }
        JitBlockId bid = jit_block_id(bi);
        if (_PyMethodCfg_IsCold(m, bid)) {
            continue;
        }
        uint32_t scan_start = (bi == pre_bid) ? pre_nins : 0;
        if (!inl_block_needs_vframe_drain_after(m, bid, scan_start)) {
            continue;
        }
        MJTermKind term = _PyMethodCfg_TermKind(m, bid);
        if (term == MJ_TERM_JUMP) {
            int32_t target = _PyMethodCfg_Succ(m, bid, 0).v;
            int32_t tw = inl_find_word_for_bid(ic, target, nw);
            if (tw < 0) {
                continue;
            }
            if (_PyMethodCfg_NumGuards(m, bid) < MJ_MAX_BLOCK_GUARDS - 2) {
                MJBlockEmit dbe;
                inl_be_init(ic, &dbe, bi, MJ_FRAME_LIVE, NULL);
                if (_PyMethodInline_EmitDrainGuard(ic, &dbe, cw, (uint32_t)tw) < 0) {
                    return -1;
                }
            }
            else {
                int32_t edge_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
                if (edge_bid < 0) {
                    return -1;
                }
                MJBlockEmit ebe;
                inl_be_init(ic, &ebe, edge_bid, MJ_FRAME_LIVE, NULL);
                if (_PyMethodInline_EmitDrainGuard(ic, &ebe, cw, (uint32_t)tw) < 0) {
                    return -1;
                }
                _PyMethodCfg_SetJump(m, jit_block_id(edge_bid),
                                     jit_block_id(target));
                _PyMethodCfg_SetSucc(m, bid, 0, jit_block_id(edge_bid));
            }
        }
        else if (term == MJ_TERM_BRANCH) {
            int32_t succs[2] = {
                _PyMethodCfg_Succ(m, bid, 0).v,
                _PyMethodCfg_Succ(m, bid, 1).v,
            };
            for (int e = 0; e < 2; e++) {
                int32_t tw = inl_find_word_for_bid(ic, succs[e], nw);
                if (tw < 0) {
                    continue;
                }
                int32_t edge_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
                if (edge_bid < 0) {
                    return -1;
                }
                MJBlockEmit ebe;
                inl_be_init(ic, &ebe, edge_bid, MJ_FRAME_LIVE, NULL);
                if (_PyMethodInline_EmitDrainGuard(ic, &ebe, cw, (uint32_t)tw) < 0) {
                    return -1;
                }
                _PyMethodCfg_SetJump(m, jit_block_id(edge_bid),
                                     jit_block_id(succs[e]));
                _PyMethodCfg_SetSucc(m, bid, e, jit_block_id(edge_bid));
            }
        }
    }
    return m->failed ? -1 : 0;
}

static inline int
inl_is_attrwrite_slot_handler(int h)
{
    return h == ROP_HANDLER_AttrWrite_Slot ||
           h == ROP_HANDLER_AttrWrite_Slot_LT ||
           h == ROP_HANDLER_AttrWrite_Slot_TT;
}

static int32_t
inl_expand_attrwrite_slot(MJInlineCtx *ic, MJBlockEmit *be, uint32_t cw)
{
    const MJInlinePlan *plan = ic->plan;
    assert(plan->use_owned);
    int32_t bail_miss = _PyMethodInline_GetMatResume(ic, cw, 1);
    if (bail_miss < 0) {
        return -2;
    }
    _PyIRWord head = plan->exec->words[cw];
    int obj_slot = (int)IR_A(head);
    int val_slot = (int)IR_C(head);
    int obj_local = (head & IR_F_LOCAL_A) != 0;
    int val_local = (head & IR_F_LOCAL_C) != 0;
    const _PyFbAttr *afb = (const _PyFbAttr *)_PyIR_FbEntry(
        plan->exec->words, (uint32_t)IR_D(head));

    _PyJitRef val_v = _PyMethodInline_ReadVSlot(ic, be, val_slot);
    _PyJitRef val_pres = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, val_v);
    if (_PyMethodJit_BeEmitGuard(be, val_pres, bail_miss) < 0) {
        return -2;
    }
    _PyJitRef obj_v = _PyMethodInline_ReadVSlot(ic, be, obj_slot);
    _PyJitRef obj;
    if (_PyMethodInline_GuardAsObject(be, obj_v, bail_miss, &obj) < 0) {
        return -2;
    }
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef ver = _PyMethodJit_BeLoadFieldCached(
        be, tp, _PyJIT_FIELD_Type_version, _PyJIT_REP_I64, -1);
    _PyJitRef ver_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        ver, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)afb->type_version));
    if (_PyMethodJit_BeEmitGuard(be, ver_ok, bail_miss) < 0) {
        return -2;
    }

    _PyJitRef zero_w = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
    _PyJitRef taken_obj = _PyJIT_NO_REF;
    _PyJitRef nv;
    if (val_local || (!obj_local && obj_slot == val_slot)) {
        nv = _PyMethodJit_BeDup(be, val_v);
    }
    else {
        nv = val_v;
        _PyMethodInline_WriteVSlot(ic, be, val_slot, zero_w);
    }
    if (!obj_local) {
        taken_obj = obj_v;
        _PyMethodInline_WriteVSlot(ic, be, obj_slot, zero_w);
    }
    _PyJitRef old_v = _PyMethodJit_BeLoadAtOff(
        be, obj, (int64_t)afb->offset, _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreOwnedAtOff(be, obj, (int64_t)afb->offset, nv);
    _PyJitRef closes[2];
    int ncloses = 0;
    closes[ncloses++] = old_v;
    if (taken_obj != _PyJIT_NO_REF) {
        closes[ncloses++] = taken_obj;
    }
    uint32_t nw = cw + plan->wlen[cw];
    int did_close = 0;
    if (_PyMethodInline_CloseChainWithDrains(
            ic, be, cw, nw, closes, ncloses, 0, 0, _PyJIT_NO_REF,
            &did_close) < 0)
    {
        return -2;
    }
    if (did_close && _PyMethodInline_EmitDrainGuard(ic, be, cw, nw) < 0) {
        return -2;
    }
    if (ic->m->failed) {
        return -2;
    }
    if (plan->leader[nw]) {
        _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid),
                             jit_block_id(ic->word_bid[nw]));
        return -1;
    }
    return (int32_t)nw;
}

/* Convert a _PyJIT_REP_PTR PyFunctionObject* ref to a _PyJIT_REP_WORD PyValue
 * before storing into func_tpl_slot (avoids PTR/WORD representation punning). */
static inline _PyJitRef
inl_func_as_word(MJBlockEmit *be, _PyJitRef cfunc_ptr)
{
    return _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_FromObject,
                                    _PyJIT_REP_WORD, cfunc_ptr);
}

/* ---- Unified caller/outer-vframe result commit & operand retirement ---- */

/* Non-call Python dispatches whose ROP arms keep temporary operands in caller
 * homes across the callee frame and retire them in a completion arm after
 * callee exit (before publishing dst_slot):
 *   - MJ_INL_BINARY:   keep (B=lhs, C=rhs); retire C then B
 *   - MJ_INL_GETITEM:  keep (B=obj, C=key); retire C then B
 *   - MJ_INL_PROPERTY: keep (B=obj);        retire B
 */
static inline int
inl_kind_keeps_caller_homes(MJInlineCallKind kind)
{
    return kind == MJ_INL_BINARY ||
           kind == MJ_INL_GETITEM ||
           kind == MJ_INL_PROPERTY;
}

/* Collect unique non-local kept operand homes of `w0` in CPython retirement
 * order (C then B for 2-operand ops; B for 1-operand property). */
static inline int
inl_kept_temp_slots(MJInlineCallKind kind, _PyIRWord w0, int out_slots[2])
{
    int n = 0;
    if (kind == MJ_INL_BINARY || kind == MJ_INL_GETITEM) {
        int y_slot = (int)IR_C(w0);
        int x_slot = (int)IR_B(w0);
        if ((w0 & IR_F_LOCAL_C) == 0) {
            out_slots[n++] = y_slot;
        }
        if ((w0 & IR_F_LOCAL_B) == 0 && (n == 0 || out_slots[0] != x_slot)) {
            out_slots[n++] = x_slot;
        }
    }
    else if (kind == MJ_INL_PROPERTY) {
        if ((w0 & IR_F_LOCAL_B) == 0) {
            out_slots[n++] = (int)IR_B(w0);
        }
    }
    return n;
}

static inline _PyJitRef
inl_commit_read(MJInlineCtx *outer_ic, MJBlockEmit *be, int slot)
{
    return outer_ic != NULL
        ? _PyMethodInline_ReadVSlot(outer_ic, be, slot)
        : _PyMethodJit_BeLoadHome(be, slot);
}

static inline void
inl_commit_write(MJInlineCtx *outer_ic, MJBlockEmit *be, int slot, _PyJitRef val)
{
    if (outer_ic != NULL) {
        _PyMethodInline_WriteVSlot(outer_ic, be, slot, val);
    }
    else {
        _PyMethodJit_BeStoreHome(be, slot, val);
    }
}

static inline void
inl_commit_close(MJInlineCtx *outer_ic, MJBlockEmit *be, _PyJitRef val)
{
    if (outer_ic != NULL) {
        _PyMethodJit_BeCloseEx(be, val, 1);
    }
    else {
        _PyMethodJit_BeClose(be, val);
    }
}

/* Emit cold NotImplemented reflection path for Binary/Add.PyMethod at depth 0:
 * calls arith.BinaryAfterFirst(bin_op, lhs, rhs) on the live caller frame,
 * publishes the result (or raises at OpFailed), and retires spent x/y. */
static int32_t
inl_emit_binary_reflect_bid(MJMethod *m, uint32_t call_w, uint8_t bin_op,
                            uint8_t is_add, int32_t next_bid)
{
    int32_t reflect_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t ok_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t err_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (reflect_bid < 0 || ok_bid < 0 || err_bid < 0) {
        return -1;
    }
    if (m->max_tpl_slots < 1) {
        m->max_tpl_slots = 1;
    }
    _PyIRWord w0 = m->words[call_w];
    int dst_slot = (int)IR_A(w0);
    int x_slot = (int)IR_B(w0);
    int y_slot = (int)IR_C(w0);
    int x_local = (w0 & IR_F_LOCAL_B) != 0;
    int y_local = (w0 & IR_F_LOCAL_C) != 0;

    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, m, reflect_bid, call_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef op_ref = _PyMethodJit_BeConst(&rbe, _PyJIT_REP_I64, (int64_t)bin_op);
    _PyJitRef lhs = _PyMethodJit_BeLoadHome(&rbe, x_slot);
    _PyJitRef rhs = _PyMethodJit_BeLoadHome(&rbe, y_slot);
    _PyMethodJit_BePublishIp(&rbe);
    _PyJitRef cargs[3] = { op_ref, lhs, rhs };
    int32_t csuccs[2] = { ok_bid, err_bid };
    int16_t cpslots[2] = { 0, -1 };
    _PyMethodCfg_SetCases(m, jit_block_id(rbe.bid), _PyJIT_OP_arith_BinaryAfterFirst,
                          cargs, 3, _PyJIT_NO_REF, 2, 1, csuccs, cpslots, NULL);

    MJBlockEmit obe;
    _PyMethodJit_BeInit(&obe, m, ok_bid, call_w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef res = _PyMethodJit_BeLoadTpl(&obe, 0, _PyJIT_REP_WORD);
    _PyJitRef zword = _PyMethodJit_BeConst(&obe, _PyJIT_REP_WORD, 0);
    _PyMethodJit_BeStoreTpl(&obe, 0, zword);
    _PyJitRef taken_y = _PyJIT_NO_REF;
    _PyJitRef taken_x = _PyJIT_NO_REF;
    int dst_in_closes = 0;
    if (!y_local) {
        taken_y = _PyMethodJit_BeLoadHome(&obe, y_slot);
        _PyMethodJit_BeStoreHome(&obe, y_slot, zword);
        if (y_slot == dst_slot) {
            dst_in_closes = 1;
        }
    }
    if (!x_local && (y_local || x_slot != y_slot)) {
        taken_x = _PyMethodJit_BeLoadHome(&obe, x_slot);
        _PyMethodJit_BeStoreHome(&obe, x_slot, zword);
        if (x_slot == dst_slot) {
            dst_in_closes = 1;
        }
    }
    if (taken_y != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(&obe, taken_y);
    }
    if (taken_x != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(&obe, taken_x);
    }
    _PyJitRef old_dst = dst_in_closes
        ? _PyJIT_NO_REF
        : _PyMethodJit_BeLoadHome(&obe, dst_slot);
    _PyMethodJit_BeStoreHome(&obe, dst_slot, res);
    if (old_dst != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(&obe, old_dst);
    }
    _PyMethodCfg_SetJump(m, jit_block_id(obe.bid), jit_block_id(next_bid));

    MJBlockEmit ebe;
    _PyMethodJit_BeInit(&ebe, m, err_bid, call_w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef ez = _PyMethodJit_BeConst(&ebe, _PyJIT_REP_WORD, 0);
    _PyJitRef to_close[2];
    int nc = 0;
    if (!y_local) {
        to_close[nc++] = _PyMethodJit_BeLoadHome(&ebe, y_slot);
        _PyMethodJit_BeStoreHome(&ebe, y_slot, ez);
    }
    if (!x_local && (y_local || x_slot != y_slot)) {
        to_close[nc++] = _PyMethodJit_BeLoadHome(&ebe, x_slot);
        _PyMethodJit_BeStoreHome(&ebe, x_slot, ez);
    }
    _PyMethodJit_BeEmitNodrainClosesPreservingExc(&ebe, to_close, nc, 1);
    _PyMethodCfg_SetExitRaise(
        m, jit_block_id(ebe.bid), call_w,
        is_add ? ROP_POINT_Add_OpFailed : ROP_POINT_Binary_OpFailed, 0);

    return m->failed ? -1 : reflect_bid;
}

/* Dup borrowed ret_val, publish into dst_slot, retire unique non-local
 * callable/argument slots of `head`, and close old values in reverse order.
 * Works for both caller home slots (outer_ic == NULL) and Mode-1 outer vframe
 * slots (outer_ic != NULL).
 *
 * When `call_w != UINT32_MAX` (root-caller hot Mode-0 commit with
 * `ret_w < m->nwords`), each pre-store close is emitted with
 * `_PyJIT_CLOSE_NODRAIN` and immediately guarded by a cold finalizer/observer
 * check before closing the next operand or publishing `dst_slot`.  On the cold
 * path, finalizers drain while remaining operands are still alive and
 * `dst_slot` still holds its pre-call value, then remaining operands are
 * closed with draining before delivering `ret_owned` into `dst_slot`.  This
 * preserves exact CPython close/finalizer ordering while keeping draining
 * closes off the hot path so PEA preserves virtual allocations. */
static int
inl_emit_pre_store_drain_guard(MJMethod *m, MJBlockEmit *be,
                               uint32_t call_w, uint32_t ret_w,
                               int dst_slot, int dst_in_closes,
                               uint16_t rv_slot,
                               const int16_t *extra_tpl, int nextra_start,
                               int nextra_closes,
                               const int *closed_slots, int nclose_start,
                               int ncloses)
{
    int32_t pre_drain_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t interp_next = _PyMethodCfg_GetInterpretBlock(m, ret_w).v;
    if (pre_drain_bid < 0 || interp_next < 0) {
        return -1;
    }
    _PyJitRef tstate = _PyMethodJit_BeThread(be);
    _PyJitRef brk = _PyMethodJit_BeLoadFieldCached(
        be, tstate, _PyJIT_FIELD_Thread_eval_breaker, _PyJIT_REP_I64, -1);
    _PyJitRef pend = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
        brk, _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                  (int64_t)(_PY_FINALIZERS_PENDING_BIT |
                                            _PY_EVAL_LOOP_SWITCH_BIT)));
    _PyJitRef quiet = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        pend, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(be, quiet, pre_drain_bid) < 0) {
        return -1;
    }

    MJBlockEmit pdbe;
    _PyMethodJit_BeInit(&pdbe, m, pre_drain_bid, call_w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&pdbe);
    _PyJitRef da[1] = {_PyMethodJit_BeThread(&pdbe)};
    (void)_PyMethodJit_BeEmitOp(&pdbe, _PyJIT_OP_frame_DrainFinalizers,
                                _PyJIT_REP_NONE, 0, 0, da, 1);
    _PyJitRef pd_zero = _PyMethodJit_BeConst(&pdbe, _PyJIT_REP_WORD, 0);
    for (int j = nextra_start; j < nextra_closes; j++) {
        assert(extra_tpl[j] >= 0);
        _PyJitRef ev = _PyMethodJit_BeLoadTpl(
            &pdbe, (uint16_t)extra_tpl[j], _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreTpl(&pdbe, (uint16_t)extra_tpl[j], pd_zero);
        _PyMethodJit_BeClose(&pdbe, ev);
    }
    for (int j = nclose_start; j < ncloses; j++) {
        int s = closed_slots[j];
        _PyJitRef cv = _PyMethodJit_BeLoadHome(&pdbe, s);
        _PyMethodJit_BeStoreHome(&pdbe, s, pd_zero);
        _PyMethodJit_BeClose(&pdbe, cv);
    }
    _PyJitRef cold_rv = _PyMethodJit_BeLoadTpl(&pdbe, rv_slot, _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreTpl(&pdbe, rv_slot, pd_zero);
    _PyJitRef cold_old_dst = dst_in_closes
        ? _PyJIT_NO_REF
        : _PyMethodJit_BeLoadHome(&pdbe, dst_slot);
    _PyMethodJit_BeStoreHome(&pdbe, dst_slot, cold_rv);
    if (cold_old_dst != _PyJIT_NO_REF) {
        _PyMethodJit_BeCloseEx(&pdbe, cold_old_dst, 1);
        JitLocScope dsc = {0};
        int pushed_drain = (call_w != ret_w && ret_w < m->nwords);
        if (pushed_drain) {
            dsc = _PyJitLoc_Enter(&pdbe.loc, JIT_LOC_DRAIN, ret_w);
        }
        (void)_PyMethodJit_BeEmitOp(&pdbe, _PyJIT_OP_frame_DrainFinalizers,
                                    _PyJIT_REP_NONE, 0, 0, da, 1);
        if (pushed_drain) {
            _PyJitLoc_Leave(&pdbe.loc, dsc);
        }
    }
    _PyMethodCfg_SetJump(m, jit_block_id(pre_drain_bid),
                         jit_block_id(interp_next));
    return m->failed ? -1 : 0;
}

static int
inl_append_unique_slot(int *slots, int n, int slot, int dst_slot,
                       int *io_dst_in_closes)
{
    for (int ci = 0; ci < n; ci++) {
        if (slots[ci] == slot) {
            return n;
        }
    }
    slots[n++] = slot;
    if (slot == dst_slot) {
        *io_dst_in_closes = 1;
    }
    return n;
}

/* Collect consumed caller temporary slots in CPython retirement order:
 * non-call dispatches use inl_kept_temp_slots (C then B for Binary/GetItem;
 * B for Property); Python calls retire arguments in reverse callee parameter
 * slot order (matching _PyFrame_ClearLocals / Return.Empty / Mode-1),
 * followed by any skipped leading operand and the callable slot. */
static int
inl_collect_mode0_retire_slots(const MJInlinePlan *plan,
                               const _PyIRWord *head, int dst_slot,
                               int fn_slot, int fn_local,
                               int *closed_slots, int *out_dst_in_closes)
{
    int ncloses = 0;
    *out_dst_in_closes = 0;
    if (inl_kind_keeps_caller_homes(plan->call_kind)) {
        int kept[2];
        int nkept = inl_kept_temp_slots(plan->call_kind, head[0], kept);
        for (int ki = 0; ki < nkept; ki++) {
            ncloses = inl_append_unique_slot(
                closed_slots, ncloses, kept[ki], dst_slot, out_dst_in_closes);
        }
        return ncloses;
    }

    int nops = _PyIR_CallSlotOperands(head[0]);
    if (plan->nkeywords > 0) {
        int16_t param_oi[MJ_INLINE_MAX_SLOTS];
        int nparams = (int)plan->total_params;
        assert(nparams <= MJ_INLINE_MAX_SLOTS);
        for (int s = 0; s < nparams; s++) {
            param_oi[s] = -1;
        }
        MJInlineCallKind bind_kind = inl_plan_bind_kind(plan);
        int dst_arg = (bind_kind == MJ_INL_BOUND || bind_kind == MJ_INL_INIT)
            ? 1 : 0;
        int n_pos = (int)plan->filled_args - dst_arg;
        for (int ai = 0; ai < n_pos; ai++) {
            int oi = (int)plan->first_arg + ai;
            int dslot = dst_arg + ai;
            assert(oi < nops && dslot >= 0 && dslot < nparams);
            param_oi[dslot] = (int16_t)oi;
        }
        for (int ki = 0; ki < (int)plan->nkeywords; ki++) {
            int oi = (int)plan->first_arg + n_pos + ki;
            int dslot = (int)plan->keyword_dest[ki];
            assert(oi < nops && dslot >= 0 && dslot < nparams);
            param_oi[dslot] = (int16_t)oi;
        }
        for (int s = nparams; s-- > 0; ) {
            int oi = (int)param_oi[s];
            if (oi < 0 || _PyIR_CallOperandIsLocal(head, oi)) {
                continue;
            }
            ncloses = inl_append_unique_slot(
                closed_slots, ncloses, _PyIR_CallOperand(head, oi),
                dst_slot, out_dst_in_closes);
        }
        for (int oi = (int)plan->first_arg; oi-- > 0; ) {
            if (_PyIR_CallOperandIsLocal(head, oi)) {
                continue;
            }
            ncloses = inl_append_unique_slot(
                closed_slots, ncloses, _PyIR_CallOperand(head, oi),
                dst_slot, out_dst_in_closes);
        }
    }
    else {
        for (int oi = nops; oi-- > 0; ) {
            if (_PyIR_CallOperandIsLocal(head, oi)) {
                continue;
            }
            ncloses = inl_append_unique_slot(
                closed_slots, ncloses, _PyIR_CallOperand(head, oi),
                dst_slot, out_dst_in_closes);
        }
    }
    if (!fn_local) {
        ncloses = inl_append_unique_slot(
            closed_slots, ncloses, fn_slot, dst_slot, out_dst_in_closes);
    }
    return ncloses;
}

static int
inl_commit_call_result(MJMethod *m, MJInlineCtx *outer_ic, MJBlockEmit *be,
                       const _PyIRWord *head, const MJInlinePlan *plan,
                       int32_t notimpl_bid, _PyJitRef ret_val,
                       const _PyJitRef *extra_closes, int nextra_closes,
                       int ret_is_owned, uint32_t call_w,
                       uint32_t *out_post_store_k, int *out_needs_post_drain)
{
    if (out_needs_post_drain != NULL) {
        *out_needs_post_drain = 1;
    }
    if (plan->call_kind == MJ_INL_BINARY) {
        _PyJitRef ni_w = _PyMethodJit_BeConst(
            be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_NotImplemented));
        _PyJitRef not_ni = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, ret_val, ni_w);
        if (_PyMethodJit_BeEmitGuard(be, not_ni, notimpl_bid) < 0) {
            return -1;
        }
    }
    int dst_slot = (int)IR_A(head[0]);
    int fn_slot = (int)IR_B(head[0]);
    int fn_local = (head[0] & IR_F_LOCAL_B) != 0;

    _PyJitRef ret_owned = ret_is_owned ? ret_val : _PyMethodJit_BeDup(be, ret_val);

    int closed_slots[MJ_INLINE_MAX_ARGS + 2];
    int dst_in_closes = 0;
    int ncloses = inl_collect_mode0_retire_slots(
        plan, head, dst_slot, fn_slot, fn_local, closed_slots, &dst_in_closes);
    _PyJitRef zero_w = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);

    uint32_t ret_w = (outer_ic == NULL && call_w != UINT32_MAX)
        ? (call_w + (uint32_t)_PyIR_WordLength(m->words[call_w]))
        : UINT32_MAX;
    int total_pre = nextra_closes + ncloses;
    int defer_pre_store = (outer_ic == NULL &&
                           !_PyMethodCfg_IsCold(be->m, jit_block_id(be->bid)) &&
                           call_w != UINT32_MAX &&
                           ret_w < m->nwords &&
                           total_pre > 0 &&
                           nextra_closes <= 4 &&
                           m->max_tpl_slots + 1u + (uint32_t)nextra_closes <= MJ_EBB_MAX_TPL &&
                           _PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) +
                               (uint32_t)total_pre < MJ_MAX_BLOCK_GUARDS - 8);

    int used_close_chain = 0;
    if (defer_pre_store) {
        int rv_slot = -1;
        int16_t extra_tpl[4] = {-1, -1, -1, -1};
        for (int i = 0; i < nextra_closes; i++) {
            if (extra_tpl[i] >= 0) {
                _PyMethodJit_BeStoreTpl(be, (uint16_t)extra_tpl[i], zero_w);
            }
            uint32_t k0 = _PyJitIR_NIns(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
            _PyMethodJit_BeCloseEx(be, extra_closes[i], 1);
            JitInsSpan cur_sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
            int may_dealloc = 0;
            for (uint32_t k = k0; k < cur_sp.n; k++) {
                if (cur_sp.ins[k].op == _PyJIT_OP_own_Close &&
                    _PyJitClose_MayInvokeDealloc(&cur_sp.ins[k]))
                {
                    may_dealloc = 1;
                    break;
                }
            }
            if (may_dealloc) {
                if (rv_slot < 0) {
                    rv_slot = (int)m->max_tpl_slots++;
                    _PyMethodJit_BeStoreTpl(be, (uint16_t)rv_slot, ret_owned);
                }
                for (int j = i + 1; j < nextra_closes; j++) {
                    if (extra_tpl[j] < 0) {
                        extra_tpl[j] = (int16_t)m->max_tpl_slots++;
                        _PyMethodJit_BeStoreTpl(
                            be, (uint16_t)extra_tpl[j], extra_closes[j]);
                    }
                }
                if (inl_emit_pre_store_drain_guard(
                        m, be, call_w, ret_w, dst_slot, dst_in_closes,
                        (uint16_t)rv_slot, extra_tpl, i + 1, nextra_closes,
                        closed_slots, 0, ncloses) < 0)
                {
                    return -1;
                }
            }
        }
        for (int i = 0; i < ncloses; i++) {
            int s = closed_slots[i];
            _PyJitRef v = _PyMethodJit_BeLoadHome(be, s);
            _PyMethodJit_BeStoreHome(be, s, zero_w);
            uint32_t k0 = _PyJitIR_NIns(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
            _PyMethodJit_BeCloseEx(be, v, 1);
            JitInsSpan cur_sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
            int may_dealloc = 0;
            for (uint32_t k = k0; k < cur_sp.n; k++) {
                if (cur_sp.ins[k].op == _PyJIT_OP_own_Close &&
                    _PyJitClose_MayInvokeDealloc(&cur_sp.ins[k]))
                {
                    may_dealloc = 1;
                    break;
                }
            }
            if (may_dealloc) {
                if (rv_slot < 0) {
                    rv_slot = (int)m->max_tpl_slots++;
                    _PyMethodJit_BeStoreTpl(be, (uint16_t)rv_slot, ret_owned);
                }
                if (inl_emit_pre_store_drain_guard(
                        m, be, call_w, ret_w, dst_slot, dst_in_closes,
                        (uint16_t)rv_slot, extra_tpl, nextra_closes, nextra_closes,
                        closed_slots, i + 1, ncloses) < 0)
                {
                    return -1;
                }
            }
        }
        if (rv_slot >= 0) {
            _PyMethodJit_BeStoreTpl(be, (uint16_t)rv_slot, zero_w);
        }
    }
    else if (outer_ic != NULL && outer_ic->plan->use_owned &&
             call_w != UINT32_MAX &&
             nextra_closes + ncloses <= MJ_MAT_MAX_POST_CLOSES)
    {
        _PyJitRef all_closes[MJ_MAT_MAX_POST_CLOSES];
        int nall = 0;
        for (int i = 0; i < nextra_closes; i++) {
            all_closes[nall++] = extra_closes[i];
        }
        for (int i = 0; i < ncloses; i++) {
            int s = closed_slots[i];
            all_closes[nall++] = inl_commit_read(outer_ic, be, s);
            inl_commit_write(outer_ic, be, s, zero_w);
        }
        uint32_t outer_nw = call_w + outer_ic->plan->wlen[call_w];
        if (_PyMethodInline_CloseChainWithDrains(
                outer_ic, be, call_w, outer_nw, all_closes, nall,
                1, dst_slot, ret_owned, NULL) < 0)
        {
            return -1;
        }
        used_close_chain = 1;
    }
    else {
        _PyJitRef closes[MJ_INLINE_MAX_ARGS + 2];
        for (int i = 0; i < ncloses; i++) {
            int s = closed_slots[i];
            closes[i] = inl_commit_read(outer_ic, be, s);
            inl_commit_write(outer_ic, be, s, zero_w);
        }
        /* Close consumed callee operand temporaries BEFORE writing dst_slot and
         * closing old_dst, matching Return.Empty's drain-before-deliver order so
         * an arg destructor sees the caller's pre-call dst_slot value. */
        for (int i = 0; i < nextra_closes; i++) {
            inl_commit_close(outer_ic, be, extra_closes[i]);
        }
        for (int i = 0; i < ncloses; i++) {
            inl_commit_close(outer_ic, be, closes[i]);
        }
    }

    if (out_post_store_k != NULL) {
        *out_post_store_k = _PyJitIR_NIns(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    }
    _PyJitRef old_dst = dst_in_closes
        ? _PyJIT_NO_REF
        : inl_commit_read(outer_ic, be, dst_slot);
    inl_commit_write(outer_ic, be, dst_slot, ret_owned);
    int post_may_fin = 0;
    if (old_dst != _PyJIT_NO_REF) {
        int old_may_fin = _PyMethodInline_RefMayFinalize(be, old_dst);
        uint32_t k0 = _PyJitIR_NIns(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
        inl_commit_close(outer_ic, be, old_dst);
        if (old_may_fin) {
            JitInsSpan cur_sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
            for (uint32_t k = k0; k < cur_sp.n; k++) {
                if (cur_sp.ins[k].op == _PyJIT_OP_own_Close &&
                    _PyJitClose_MayInvokeDealloc(&cur_sp.ins[k]))
                {
                    post_may_fin = 1;
                    break;
                }
            }
        }
    }
    if (used_close_chain && !post_may_fin && out_needs_post_drain != NULL) {
        *out_needs_post_drain = 0;
    }
    return m->failed ? -1 : 0;
}

/* Pure hot-path guard checking whether deferred closes queued any finalizers
 * or armed an observer loop switch, branching to a cold drain block that
 * publishes `call_w` (so __del__ enabling monitoring sees prev_ip == call_w
 * and does not drop `ret_w`'s LINE event) before exiting to the interpreter
 * at `ret_w`.  Keeping `frame.DrainFinalizers` off the hot path preserves PEA
 * virtual allocations across inlined call returns. */
static int
inl_emit_finalizer_observer_fence(MJBlockEmit *be, uint32_t call_w, uint32_t ret_w)
{
    MJMethod *m = be->m;
    int32_t drain_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t interp_next = _PyMethodCfg_GetInterpretBlock(m, ret_w).v;
    if (drain_bid < 0 || interp_next < 0) {
        return -1;
    }
    _PyJitRef tstate = _PyMethodJit_BeThread(be);
    _PyJitRef brk = _PyMethodJit_BeLoadFieldCached(
        be, tstate, _PyJIT_FIELD_Thread_eval_breaker, _PyJIT_REP_I64, -1);
    _PyJitRef pend = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
        brk, _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                  (int64_t)(_PY_FINALIZERS_PENDING_BIT |
                                            _PY_EVAL_LOOP_SWITCH_BIT)));
    _PyJitRef quiet = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        pend, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(be, quiet, drain_bid) < 0) {
        return -1;
    }

    MJBlockEmit dbe;
    _PyMethodJit_BeInit(&dbe, m, drain_bid, call_w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&dbe);
    _PyJitRef da[1] = {_PyMethodJit_BeThread(&dbe)};
    JitLocScope dsc = {0};
    int pushed_drain = (call_w != ret_w && ret_w < m->nwords);
    if (pushed_drain) {
        dsc = _PyJitLoc_Enter(&dbe.loc, JIT_LOC_DRAIN, ret_w);
    }
    (void)_PyMethodJit_BeEmitOp(&dbe, _PyJIT_OP_frame_DrainFinalizers,
                                _PyJIT_REP_NONE, 0, 0, da, 1);
    if (pushed_drain) {
        _PyJitLoc_Leave(&dbe.loc, dsc);
    }
    _PyMethodCfg_SetJump(m, jit_block_id(drain_bid), jit_block_id(interp_next));
    return m->failed ? -1 : 0;
}

static int
inl_emit_caller_commit(MJMethod *m, uint32_t call_w, const MJInlinePlan *plan,
                       MJBlockEmit *be, _PyJitRef ret_val,
                       const _PyJitRef *extra_closes, int nextra_closes,
                       int32_t next_bid, int ret_is_owned)
{
    int32_t notimpl_bid = -1;
    if (plan->call_kind == MJ_INL_BINARY) {
        notimpl_bid = inl_emit_binary_reflect_bid(
            m, call_w, plan->bin_op, plan->is_add, next_bid);
        if (notimpl_bid < 0) {
            return -1;
        }
    }
    uint32_t post_store_k = 0;
    if (inl_commit_call_result(m, NULL, be, &m->words[call_w], plan,
                               notimpl_bid, ret_val,
                               extra_closes, nextra_closes, ret_is_owned,
                               call_w, &post_store_k, NULL) < 0) {
        return -1;
    }
    uint32_t ret_w = call_w + (uint32_t)_PyIR_WordLength(m->words[call_w]);
    JitBlockId cur_bid = jit_block_id(be->bid);
    if (!_PyMethodCfg_IsCold(m, cur_bid) && ret_w < m->nwords) {
        const _PyJitIR *cur_ir = _PyMethodCfg_BlockIR(m, cur_bid);
        JitInsSpan cur_sp = _PyJitIR_Span(cur_ir);
        uint32_t may_dealloc = 0;
        uint32_t last_close_k = UINT32_MAX;
        for (uint32_t k = 0; k < cur_sp.n; k++) {
            const _PyJitIns *ins = &cur_sp.ins[k];
            if (ins->op == _PyJIT_OP_own_Close &&
                _PyJitClose_MayInvokeDealloc(ins))
            {
                may_dealloc++;
                last_close_k = k;
            }
        }
        if (may_dealloc == 1 && last_close_k == cur_sp.n - 1) {
            if (mj_close_ip_word(m, cur_ir, last_close_k, NULL, NULL) >= 0) {
                mj_tag_close_tail_resume(m, cur_bid, last_close_k, call_w, ret_w);
            }
        }
        else if (may_dealloc >= 1) {
            /* Defer post-store close (old_dst) into the trailing finalizer
             * fence.  Pre-store closes are already guarded per-close in
             * inl_commit_call_result (preserving operand/callable finalizer
             * ordering and pre-call dst visibility) or remain draining when
             * defer_pre_store was declined. */
            JitRewriter *rw = NULL;
            for (uint32_t k = post_store_k; k < cur_sp.n; k++) {
                const _PyJitIns *ins = &cur_sp.ins[k];
                if (ins->op == _PyJIT_OP_own_Close &&
                    _PyJitClose_MayInvokeDealloc(ins))
                {
                    if (rw == NULL) {
                        rw = _PyMethodCfg_BeginRewrite(m, cur_bid, JIT_RW_EDIT);
                        if (rw == NULL) {
                            m->failed = 1;
                            return -1;
                        }
                    }
                    mj_rw_set_close_nodrain(rw, k);
                }
            }
            if (rw != NULL && (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR)) {
                m->failed = 1;
                return -1;
            }
            if (inl_emit_finalizer_observer_fence(be, call_w, ret_w) < 0) {
                return -1;
            }
        }
    }
    _PyMethodCfg_SetJump(m, jit_block_id(be->bid), jit_block_id(next_bid));
    return m->failed ? -1 : 0;
}

/* Emit root-caller delivery of Mode-1 return value `rv` into `ic->root_dst_slot`
 * (for both the hot return block and the non-merging cold pre-deliver drain
 * exit block).  When `io_bad_bid` / `io_bad_rv_slot` are provided for
 * `MJ_INL_INIT`, the cold `call_InitResultError` raise block is created once
 * and shared between the hot and cold delivery paths. */
static int
inl_emit_root_deliver(MJInlineCtx *ic, MJBlockEmit *be, _PyJitRef rv,
                      int32_t reflect_next_bid,
                      int32_t *io_bad_bid, int16_t *io_bad_rv_slot)
{
    MJMethod *m = ic->m;
    const MJInlinePlan *plan = ic->plan;
    int dst_slot = (int)ic->root_dst_slot;

    if (plan->call_kind == MJ_INL_INIT) {
        int fn_slot = (int)IR_B(m->words[ic->root_call_w]);
        _PyJitRef is_none = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_OwnerIsNone,
                                                     _PyJIT_REP_BOOL, rv);
        int32_t bad_bid = (io_bad_bid != NULL) ? *io_bad_bid : -1;
        int16_t rv_err_slot = (io_bad_rv_slot != NULL) ? *io_bad_rv_slot : -1;
        int created_bad = 0;
        if (bad_bid < 0) {
            bad_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
            rv_err_slot = inl_alloc_tpl(ic);
            if (bad_bid < 0 || rv_err_slot < 0) return -1;
            created_bad = 1;
            if (io_bad_bid != NULL) *io_bad_bid = bad_bid;
            if (io_bad_rv_slot != NULL) *io_bad_rv_slot = rv_err_slot;
        }
        _PyMethodJit_BeStoreTpl(be, (uint16_t)rv_err_slot, rv);
        if (_PyMethodJit_BeEmitGuard(be, is_none, bad_bid) < 0) return -1;

        if (created_bad) {
            MJBlockEmit ebe;
            inl_be_init(ic, &ebe, bad_bid, MJ_FRAME_LIVE, NULL);
            _PyMethodJit_BePublishIp(&ebe);
            _PyJitRef bad_rv = _PyMethodJit_BeLoadTpl(
                &ebe, (uint16_t)rv_err_slot, _PyJIT_REP_WORD);
            _PyJitRef ea[1] = {bad_rv};
            (void)_PyMethodJit_BeEmitOp(&ebe, _PyJIT_OP_call_InitResultError,
                                        _PyJIT_REP_NONE, 0, 0, ea, 1);
            _PyMethodCfg_SetExitRaise(m, jit_block_id(bad_bid),
                                      ic->root_call_w,
                                      ROP_POINT_Call_InitFailed, 0);
        }

        _PyMethodJit_BeCloseEx(be, rv, 1);
        _PyJitRef inst = _PyMethodJit_BeLoadHome(be, fn_slot);
        _PyMethodJit_BeStoreHome(be, fn_slot, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
        _PyJitRef old_dst = _PyMethodJit_BeLoadHome(be, dst_slot);
        _PyMethodJit_BeStoreHome(be, dst_slot, inst);
        _PyMethodJit_BeCloseEx(be, old_dst, 1);
    }
    else if (inl_kind_keeps_caller_homes(plan->call_kind)) {
        if (plan->call_kind == MJ_INL_BINARY) {
            int32_t reflect_bid = inl_emit_binary_reflect_bid(
                m, ic->root_call_w, plan->bin_op, plan->is_add, reflect_next_bid);
            if (reflect_bid < 0) return -1;
            _PyJitRef ni_w = _PyMethodJit_BeConst(
                be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_NotImplemented));
            _PyJitRef not_ni = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, rv, ni_w);
            if (_PyMethodJit_BeEmitGuard(be, not_ni, reflect_bid) < 0) return -1;
        }

        _PyJitRef zero_w = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
        int kept_slots[2];
        int nkept = inl_kept_temp_slots(
            plan->call_kind, m->words[ic->root_call_w], kept_slots);
        _PyJitRef taken[2] = {_PyJIT_NO_REF, _PyJIT_NO_REF};
        int dst_in_closes = 0;
        for (int ki = 0; ki < nkept; ki++) {
            int s = kept_slots[ki];
            taken[ki] = _PyMethodJit_BeLoadHome(be, s);
            _PyMethodJit_BeStoreHome(be, s, zero_w);
            if (s == dst_slot) {
                dst_in_closes = 1;
            }
        }
        /* Close spent kept operands in CPython order (C then B for Binary and
         * GetItem; B for Property) and drain any queued operand finalizers
         * between operands and before writing dst_slot so earlier operand
         * destructors observe later operands still alive and the caller's
         * pre-op dst_slot value. */
        int16_t kept_rv_slot = -1;
        if (nkept > 0) {
            if (_PyMethodCfg_IsCold(be->m, jit_block_id(be->bid))) {
                /* Cold pre-deliver path already published root_call_w. */
                for (int ki = 0; ki < nkept; ki++) {
                    _PyMethodJit_BeClose(be, taken[ki]);
                }
            }
            else {
                kept_rv_slot = inl_alloc_tpl(ic);
                int16_t kept_rem_slot = (nkept > 1) ? inl_alloc_tpl(ic) : -1;
                int32_t interp_next = _PyMethodCfg_GetInterpretBlock(m, ic->root_ret_w).v;
                if (kept_rv_slot < 0 || (nkept > 1 && kept_rem_slot < 0) ||
                    interp_next < 0)
                {
                    return -1;
                }
                _PyMethodJit_BeStoreTpl(be, (uint16_t)kept_rv_slot, rv);
                if (kept_rem_slot >= 0) {
                    _PyMethodJit_BeStoreTpl(be, (uint16_t)kept_rem_slot, taken[1]);
                }
                for (int ki = 0; ki < nkept; ki++) {
                    _PyMethodJit_BeCloseEx(be, taken[ki], 1);
                    int32_t kept_drain_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
                    if (kept_drain_bid < 0) {
                        return -1;
                    }
                    _PyJitRef tstate = _PyMethodJit_BeThread(be);
                    _PyJitRef brk = _PyMethodJit_BeLoadFieldCached(
                        be, tstate, _PyJIT_FIELD_Thread_eval_breaker,
                        _PyJIT_REP_I64, -1);
                    _PyJitRef pend = _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
                        brk, _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                                  (int64_t)_PY_FINALIZERS_PENDING_BIT));
                    _PyJitRef quiet = _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                        pend, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
                    if (_PyMethodJit_BeEmitGuard(be, quiet, kept_drain_bid) < 0) {
                        return -1;
                    }
                    MJBlockEmit kdbe;
                    _PyMethodJit_BeInit(&kdbe, m, kept_drain_bid, ic->root_call_w,
                                        MJ_FRAME_LIVE, NULL);
                    _PyMethodJit_BePublishIp(&kdbe);
                    _PyJitRef da[1] = {_PyMethodJit_BeThread(&kdbe)};
                    (void)_PyMethodJit_BeEmitOp(&kdbe, _PyJIT_OP_frame_DrainFinalizers,
                                                _PyJIT_REP_NONE, 0, 0, da, 1);
                    _PyJitRef kd_zero = _PyMethodJit_BeConst(&kdbe, _PyJIT_REP_WORD, 0);
                    if (ki == 0 && kept_rem_slot >= 0) {
                        _PyJitRef rem_v = _PyMethodJit_BeLoadTpl(
                            &kdbe, (uint16_t)kept_rem_slot, _PyJIT_REP_WORD);
                        _PyMethodJit_BeStoreTpl(&kdbe, (uint16_t)kept_rem_slot, kd_zero);
                        _PyMethodJit_BeClose(&kdbe, rem_v);
                    }
                    _PyJitRef cold_rv = _PyMethodJit_BeLoadTpl(
                        &kdbe, (uint16_t)kept_rv_slot, _PyJIT_REP_WORD);
                    _PyMethodJit_BeStoreTpl(&kdbe, (uint16_t)kept_rv_slot, kd_zero);
                    _PyJitRef cold_old_dst = dst_in_closes
                        ? _PyJIT_NO_REF
                        : _PyMethodJit_BeLoadHome(&kdbe, dst_slot);
                    _PyMethodJit_BeStoreHome(&kdbe, dst_slot, cold_rv);
                    if (cold_old_dst != _PyJIT_NO_REF) {
                        _PyMethodJit_BeCloseEx(&kdbe, cold_old_dst, 1);
                    }
                    JitLocScope dsc = {0};
                    int pushed_drain = (ic->root_call_w != ic->root_ret_w &&
                                        ic->root_ret_w < m->nwords);
                    if (pushed_drain) {
                        dsc = _PyJitLoc_Enter(&kdbe.loc, JIT_LOC_DRAIN, ic->root_ret_w);
                    }
                    (void)_PyMethodJit_BeEmitOp(&kdbe, _PyJIT_OP_frame_DrainFinalizers,
                                                _PyJIT_REP_NONE, 0, 0, da, 1);
                    if (pushed_drain) {
                        _PyJitLoc_Leave(&kdbe.loc, dsc);
                    }
                    _PyMethodCfg_SetJump(m, jit_block_id(kept_drain_bid),
                                         jit_block_id(interp_next));
                }
                if (kept_rem_slot >= 0) {
                    _PyMethodJit_BeStoreTpl(be, (uint16_t)kept_rem_slot, zero_w);
                }
            }
        }
        _PyJitRef old_dst = dst_in_closes
            ? _PyJIT_NO_REF
            : _PyMethodJit_BeLoadHome(be, dst_slot);
        _PyMethodJit_BeStoreHome(be, dst_slot, rv);
        if (kept_rv_slot >= 0) {
            _PyMethodJit_BeStoreTpl(be, (uint16_t)kept_rv_slot, zero_w);
        }
        if (old_dst != _PyJIT_NO_REF) {
            _PyMethodJit_BeCloseEx(be, old_dst, 1);
        }
    }
    else {
        _PyJitRef old_dst = _PyMethodJit_BeLoadHome(be, dst_slot);
        _PyMethodJit_BeStoreHome(be, dst_slot, rv);
        _PyMethodJit_BeCloseEx(be, old_dst, 1);
    }
    return m->failed ? -1 : 0;
}

/* Non-merging cold exit when closing Mode-1 callee locals queued finalizers:
 * drains finalizers while the caller's pre-call `root_dst_slot` is still
 * intact, delivers `rv`, drains any `old_dst` finalizer, and exits to the
 * interpreter at `root_ret_w`.  Keeping `pre_drain_bid` off the hot path
 * without splitting `be` or merging back preserves PEA virtual allocations. */
static int
inl_emit_pre_deliver_drain_rem(MJInlineCtx *ic, MJBlockEmit *be, _PyJitRef rv,
                               const int16_t *rem_tpls, int nrem,
                               int32_t *io_bad_bid, int16_t *io_bad_rv_slot,
                               int16_t *io_rv_slot, int *io_reused_tpl,
                               int32_t *io_cold_deliver_bid)
{
    MJMethod *m = ic->m;
    JitInsSpan bsp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    int16_t rv_slot = *io_rv_slot;
    int need_store = 0;
    if (rv_slot < 0) {
        int reused = 0;
        if (rv < bsp.n &&
            bsp.ins[rv].op == _PyJIT_OP_tpl_Load &&
            bsp.ins[rv].imm >= 0 &&
            bsp.ins[rv].imm < m->max_tpl_slots)
        {
            int64_t existing = bsp.ins[rv].imm;
            int conflict = 0;
            for (int ri = 0; ri < nrem; ri++) {
                if ((int64_t)rem_tpls[ri] == existing) {
                    conflict = 1;
                    break;
                }
            }
            for (uint32_t k = rv + 1; !conflict && k < bsp.n; k++) {
                if (bsp.ins[k].op == _PyJIT_OP_tpl_Store &&
                    bsp.ins[k].imm == existing)
                {
                    conflict = 1;
                    break;
                }
            }
            if (!conflict) {
                rv_slot = (int16_t)existing;
                reused = 1;
            }
        }
        if (!reused) {
            rv_slot = inl_alloc_tpl(ic);
            need_store = 1;
        }
        *io_rv_slot = rv_slot;
        *io_reused_tpl = reused;
    }
    int32_t pre_drain_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t interp_next = _PyMethodCfg_GetInterpretBlock(m, ic->root_ret_w).v;
    if (rv_slot < 0 || pre_drain_bid < 0 || interp_next < 0) {
        return -1;
    }
    if (need_store) {
        _PyMethodJit_BeStoreTpl(be, (uint16_t)rv_slot, rv);
    }
    _PyJitRef tstate = _PyMethodJit_BeThread(be);
    _PyJitRef brk = _PyMethodJit_BeLoadFieldCached(
        be, tstate, _PyJIT_FIELD_Thread_eval_breaker, _PyJIT_REP_I64, -1);
    _PyJitRef pend = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
        brk, _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                  (int64_t)_PY_FINALIZERS_PENDING_BIT));
    _PyJitRef quiet = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        pend, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(be, quiet, pre_drain_bid) < 0) {
        return -1;
    }

    int use_shared_deliver = (nrem > 0 || *io_cold_deliver_bid >= 0);
    if (use_shared_deliver && *io_cold_deliver_bid < 0) {
        int32_t dbid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        if (dbid < 0) {
            return -1;
        }
        MJBlockEmit dbe;
        _PyMethodJit_BeInit(&dbe, m, dbid, ic->root_call_w,
                            MJ_FRAME_IP_PUBLISHED, NULL);
        _PyJitRef d_zero = _PyMethodJit_BeConst(&dbe, _PyJIT_REP_WORD, 0);
        _PyJitRef cold_rv = _PyMethodJit_BeLoadTpl(
            &dbe, (uint16_t)rv_slot, _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreTpl(&dbe, (uint16_t)rv_slot, d_zero);
        if (inl_emit_root_deliver(ic, &dbe, cold_rv, interp_next,
                                  io_bad_bid, io_bad_rv_slot) < 0) {
            return -1;
        }
        JitLocScope dsc = {0};
        int pushed_drain = (ic->root_call_w != ic->root_ret_w &&
                            ic->root_ret_w < m->nwords);
        if (pushed_drain) {
            dsc = _PyJitLoc_Enter(&dbe.loc, JIT_LOC_DRAIN, ic->root_ret_w);
        }
        _PyJitRef d_da[1] = {_PyMethodJit_BeThread(&dbe)};
        (void)_PyMethodJit_BeEmitOp(&dbe, _PyJIT_OP_frame_DrainFinalizers,
                                    _PyJIT_REP_NONE, 0, 0, d_da, 1);
        if (pushed_drain) {
            _PyJitLoc_Leave(&dbe.loc, dsc);
        }
        _PyMethodCfg_SetJump(m, jit_block_id(dbid), jit_block_id(interp_next));
        *io_cold_deliver_bid = dbid;
    }

    MJBlockEmit pdbe;
    _PyMethodJit_BeInit(&pdbe, m, pre_drain_bid, ic->root_call_w,
                        MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&pdbe);
    _PyJitRef da[1] = {_PyMethodJit_BeThread(&pdbe)};
    (void)_PyMethodJit_BeEmitOp(&pdbe, _PyJIT_OP_frame_DrainFinalizers,
                                _PyJIT_REP_NONE, 0, 0, da, 1);
    _PyJitRef pd_zero = _PyMethodJit_BeConst(&pdbe, _PyJIT_REP_WORD, 0);
    for (int ri = 0; ri < nrem; ri++) {
        _PyJitRef rv_rem = _PyMethodJit_BeLoadTpl(
            &pdbe, (uint16_t)rem_tpls[ri], _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreTpl(&pdbe, (uint16_t)rem_tpls[ri], pd_zero);
        _PyMethodJit_BeClose(&pdbe, rv_rem);
    }
    if (use_shared_deliver) {
        _PyMethodCfg_SetJump(m, jit_block_id(pre_drain_bid),
                             jit_block_id(*io_cold_deliver_bid));
        return m->failed ? -1 : 0;
    }
    _PyJitRef cold_rv = _PyMethodJit_BeLoadTpl(
        &pdbe, (uint16_t)rv_slot, _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreTpl(&pdbe, (uint16_t)rv_slot, pd_zero);
    if (inl_emit_root_deliver(ic, &pdbe, cold_rv, interp_next,
                              io_bad_bid, io_bad_rv_slot) < 0) {
        return -1;
    }
    JitLocScope dsc = {0};
    int pushed_drain = (ic->root_call_w != ic->root_ret_w &&
                        ic->root_ret_w < m->nwords);
    if (pushed_drain) {
        dsc = _PyJitLoc_Enter(&pdbe.loc, JIT_LOC_DRAIN, ic->root_ret_w);
    }
    (void)_PyMethodJit_BeEmitOp(&pdbe, _PyJIT_OP_frame_DrainFinalizers,
                                _PyJIT_REP_NONE, 0, 0, da, 1);
    if (pushed_drain) {
        _PyJitLoc_Leave(&pdbe.loc, dsc);
    }
    _PyMethodCfg_SetJump(m, jit_block_id(pre_drain_bid),
                         jit_block_id(interp_next));
    return m->failed ? -1 : 0;
}

static int
inl_emit_root_vslot_closes(MJInlineCtx *ic, MJBlockEmit *be, _PyJitRef *io_rv,
                           int cfirst, int cend,
                           int32_t *io_bad_bid, int16_t *io_bad_rv_slot,
                           int16_t *io_rv_slot, int *io_reused_tpl,
                           int32_t *io_cold_deliver_bid,
                           int *out_may_queue)
{
    const MJInlinePlan *plan = ic->plan;
    int16_t close_tpls[MJ_INLINE_MAX_SLOTS + 2];
    int16_t close_vslots[MJ_INLINE_MAX_SLOTS + 2];
    uint8_t close_may_fin[MJ_INLINE_MAX_SLOTS + 2];
    int nclose_tpls = 0;
    int nslots = plan->nslots < MJ_INLINE_MAX_SLOTS
        ? (int)plan->nslots : MJ_INLINE_MAX_SLOTS;
    for (int s = nslots; s-- > 0; ) {
        if ((s >= cfirst && s < cend) || !plan->vslot_touched[s] ||
            (s < 32 && (ic->borrowed_param_mask & (1u << s)) != 0)) {
            continue;
        }
        int needs_refdec;
        int may_fin;
        if (ic->vslot[s] != _PyJIT_NO_REF) {
            needs_refdec = _PyMethodInline_RefNeedsRefdec(be, ic->vslot[s]);
            may_fin = _PyMethodInline_RefMayFinalize(be, ic->vslot[s]);
        }
        else if ((ic->ebb_uncounted_vslots & (1ULL << s)) != 0) {
            needs_refdec = 0;
            may_fin = 0;
        }
        else {
            needs_refdec = (plan->has_loop || ic->vslot_needs_refdec[s]);
            if ((ic->ebb_nofin_vslots & (1ULL << s)) != 0) {
                may_fin = 0;
            }
            else {
                may_fin = (plan->has_loop || ic->vslot_may_finalize[s]);
            }
        }
        if (s == 0 && plan->call_kind == MJ_INL_INIT &&
            (plan->ro_param_mask & 1u) != 0)
        {
            /* init_self is also owned by caller's temp fn_slot until
             * inl_emit_root_deliver, so refcnt >= 2 and closing vslot[0]
             * cannot deallocate or queue a finalizer. */
            may_fin = 0;
        }
        if (!needs_refdec) {
            continue;
        }
        close_tpls[nclose_tpls] = ic->vslot_tpl[s];
        close_vslots[nclose_tpls] = (int16_t)s;
        close_may_fin[nclose_tpls] = (uint8_t)(may_fin != 0);
        nclose_tpls++;
    }
    if (ic->mat_base_flags & MJ_MAT_F_BOUND_OWNED) {
        close_tpls[nclose_tpls] = (int16_t)(ic->vframe_tpl_base + 1);
        close_vslots[nclose_tpls] = -1;
        close_may_fin[nclose_tpls] = 1;
        nclose_tpls++;
    }
    if (ic->mat_base_flags & MJ_MAT_F_FN_OWNED) {
        close_tpls[nclose_tpls] = (int16_t)ic->vframe_tpl_base;
        close_vslots[nclose_tpls] = -1;
        /* Any owned callee function object (including MJ_INL_INIT / BOUND /
         * ATTR) may have been deleted or replaced by the callee itself, so
         * dropping its last ref can queue finalizers on defaults/closures. */
        close_may_fin[nclose_tpls] = 1;
        nclose_tpls++;
    }
    for (int ci = 0; ci < nclose_tpls; ci++) {
        _PyJitRef sv = (close_vslots[ci] >= 0 &&
                        ic->vslot[close_vslots[ci]] != _PyJIT_NO_REF)
            ? ic->vslot[close_vslots[ci]]
            : _PyMethodJit_BeLoadTpl(be, (uint16_t)close_tpls[ci],
                                     _PyJIT_REP_WORD);
        uint32_t k0 = _PyJitIR_NIns(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
        _PyMethodJit_BeCloseEx(be, sv, 1);
        int may_dealloc = 0;
        if (close_may_fin[ci]) {
            JitInsSpan cur_sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
            for (uint32_t k = k0; k < cur_sp.n; k++) {
                if (cur_sp.ins[k].op == _PyJIT_OP_own_Close &&
                    _PyJitClose_MayInvokeDealloc(&cur_sp.ins[k]))
                {
                    may_dealloc = 1;
                    break;
                }
            }
        }
        if (!may_dealloc) {
            continue;
        }
        if (ci + 1 < nclose_tpls) {
            if (_PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >=
                MJ_MAX_BLOCK_GUARDS - 12)
            {
                if (*io_rv_slot < 0) {
                    *io_rv_slot = inl_alloc_tpl(ic);
                    if (*io_rv_slot < 0) {
                        return -1;
                    }
                    *io_reused_tpl = 0;
                    _PyMethodJit_BeStoreTpl(be, (uint16_t)*io_rv_slot, *io_rv);
                }
                int32_t cont_bid = _PyMethodCfg_AddBlock(ic->m, -1, 0).v;
                if (cont_bid < 0) {
                    return -1;
                }
                _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid),
                                     jit_block_id(cont_bid));
                MJEbbState *ebb = be->ebb;
                inl_be_init(ic, be, cont_bid, MJ_FRAME_LIVE, ebb);
                inl_invalidate_ssa_cache(ic);
                *io_rv = _PyMethodJit_BeLoadTpl(be, (uint16_t)*io_rv_slot,
                                                _PyJIT_REP_WORD);
            }
            if (inl_emit_pre_deliver_drain_rem(
                    ic, be, *io_rv, &close_tpls[ci + 1], nclose_tpls - (ci + 1),
                    io_bad_bid, io_bad_rv_slot,
                    io_rv_slot, io_reused_tpl, io_cold_deliver_bid) < 0)
            {
                return -1;
            }
        }
        else {
            *out_may_queue = 1;
        }
    }
    return 0;
}

static int
inl_emit_nested_ret_cold_mat(MJInlineCtx *ic, MJBlockEmit *be, uint32_t ret_cw,
                             int cfirst, int cend, int16_t rv_slot,
                             const int16_t *zero_tpls, int nzero,
                             int bound_closed, int rslot_still_live,
                             int32_t *out_bid)
{
    MJMethod *m = ic->m;
    const MJInlinePlan *plan = ic->plan;
    const _PyCodeExec *exec = plan->exec;
    int32_t bid = _PyMethodInline_NewMatBlock(ic, ret_cw, ret_cw, 0, MJ_MAT_F_DRAIN);
    if (bid < 0) {
        return -1;
    }
    if (bound_closed && (ic->mat_base_flags & MJ_MAT_F_BOUND_OWNED)) {
        const MJMatDesc *md = _PyMethodCfg_TermMaterialize(
            m, jit_block_id(bid))->desc;
        MJMatChain *ch = (MJMatChain *)(uintptr_t)md->callee_exec;
        ch->inner_flags &= (uint8_t)~MJ_MAT_F_BOUND_OWNED;
    }
    MJBlockEmit pdbe;
    inl_be_init_cw(ic, &pdbe, bid, ret_cw, MJ_FRAME_LIVE, NULL);
    _PyJitRef pd_zero = _PyMethodJit_BeConst(&pdbe, _PyJIT_REP_WORD, 0);
    for (int zi = 0; zi < nzero; zi++) {
        _PyMethodJit_BeStoreTpl(&pdbe, (uint16_t)zero_tpls[zi], pd_zero);
    }
    _PyJitRef cold_rv = _PyMethodJit_BeLoadTpl(
        &pdbe, (uint16_t)rv_slot, _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreTpl(&pdbe, (uint16_t)rv_slot, pd_zero);
    int rslot = (int)IR_A(exec->words[ret_cw]);
    if ((rslot >= cfirst && rslot < cend) || rslot_still_live) {
        /* Return word reads its constant from const_image, or rslot still
         * holds its live owned ref in vslot_tpl[rslot] (refcnt >= 2); drop
         * the duped return value so it is not leaked on materialization. */
        _PyMethodJit_BeCloseEx(&pdbe, cold_rv, 1);
    }
    else {
        assert(rslot >= 0 && rslot < (int)plan->nslots &&
               ic->vslot_tpl[rslot] >= 0);
        _PyMethodJit_BeStoreTpl(&pdbe, (uint16_t)ic->vslot_tpl[rslot], cold_rv);
    }
    (void)be;
    *out_bid = bid;
    return m->failed ? -1 : 0;
}

static int
inl_emit_nested_ret_closes_guarded(MJInlineCtx *ic, MJBlockEmit *be,
                                   _PyJitRef *io_rv, int cfirst, int cend,
                                   const int16_t *close_tpls,
                                   const int16_t *close_vslots,
                                   const uint8_t *close_may_fin,
                                   int nclose_tpls, int bound_owned,
                                   int bound_close_idx, int fn_owned,
                                   const int *kept_slots, int nkept,
                                   int *out_dst_in_closes)
{
    MJMethod *m = ic->m;
    const MJInlinePlan *plan = ic->plan;
    const _PyCodeExec *exec = plan->exec;
    uint32_t ret_cw = ic->loc_cur_cw;
    assert(ret_cw < exec->nwords);
    int rslot = (int)IR_A(exec->words[ret_cw]);
    int rslot_is_local = ((exec->words[ret_cw] & IR_F_LOCAL_A) != 0);
    int rslot_close_idx = -1;
    for (int ci = 0; ci < nclose_tpls; ci++) {
        if (close_vslots[ci] == rslot) {
            rslot_close_idx = ci;
            break;
        }
    }
    int16_t rv_slot = -1;
    int16_t all_zero_tpls[MJ_INLINE_MAX_SLOTS + 2];
    int nall_zero = 0;
    for (int s = 0; s < (int)plan->nslots; s++) {
        if ((s >= cfirst && s < cend) || ic->vslot_tpl[s] < 0) {
            continue;
        }
        all_zero_tpls[nall_zero++] = ic->vslot_tpl[s];
    }
    if (bound_owned) {
        all_zero_tpls[nall_zero++] = (int16_t)(ic->vframe_tpl_base + 1);
    }

    int may_queue_finalizer = 0;
    for (int ci = 0; ci < nclose_tpls; ci++) {
        _PyJitRef sv = (close_vslots[ci] >= 0 &&
                        ic->vslot[close_vslots[ci]] != _PyJIT_NO_REF)
            ? ic->vslot[close_vslots[ci]]
            : _PyMethodJit_BeLoadTpl(be, (uint16_t)close_tpls[ci],
                                     _PyJIT_REP_WORD);
        uint32_t k0 = _PyJitIR_NIns(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
        _PyMethodJit_BeCloseEx(be, sv, 1);
        int may_dealloc = 0;
        if (close_may_fin[ci]) {
            JitInsSpan cur_sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
            for (uint32_t k = k0; k < cur_sp.n; k++) {
                if (cur_sp.ins[k].op == _PyJIT_OP_own_Close &&
                    _PyJitClose_MayInvokeDealloc(&cur_sp.ins[k]))
                {
                    may_dealloc = 1;
                    break;
                }
            }
        }
        if (!may_dealloc) {
            continue;
        }
        if (ci + 1 < nclose_tpls) {
            if (rv_slot < 0) {
                rv_slot = inl_alloc_tpl(ic);
                if (rv_slot < 0) {
                    return -1;
                }
                _PyMethodJit_BeStoreTpl(be, (uint16_t)rv_slot, *io_rv);
            }
            if (_PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >=
                MJ_MAX_BLOCK_GUARDS - 12)
            {
                int32_t cont_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
                if (cont_bid < 0) {
                    return -1;
                }
                _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid),
                                     jit_block_id(cont_bid));
                MJEbbState *ebb = be->ebb;
                inl_be_init_cw(ic, be, cont_bid, ret_cw, MJ_FRAME_LIVE, ebb);
                inl_invalidate_ssa_cache(ic);
                *io_rv = _PyMethodJit_BeLoadTpl(be, (uint16_t)rv_slot, _PyJIT_REP_WORD);
            }
            int32_t pd_bid = -1;
            int rslot_live = (rslot_is_local && rslot_close_idx > ci);
            int b_closed = (bound_close_idx >= 0 && bound_close_idx <= ci);
            if (inl_emit_nested_ret_cold_mat(
                    ic, be, ret_cw, cfirst, cend, rv_slot,
                    close_tpls, ci + 1, b_closed, rslot_live, &pd_bid) < 0)
            {
                return -1;
            }
            _PyJitRef tstate = _PyMethodJit_BeThread(be);
            _PyJitRef brk = _PyMethodJit_BeLoadFieldCached(
                be, tstate, _PyJIT_FIELD_Thread_eval_breaker, _PyJIT_REP_I64, -1);
            _PyJitRef pend = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
                brk, _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)_PY_FINALIZERS_PENDING_BIT));
            _PyJitRef quiet = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                pend, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
            if (_PyMethodJit_BeEmitGuard(be, quiet, pd_bid) < 0) {
                return -1;
            }
        }
        else {
            may_queue_finalizer = 1;
        }
    }

    if (may_queue_finalizer || fn_owned || nkept > 0) {
        if (rv_slot < 0) {
            rv_slot = inl_alloc_tpl(ic);
            if (rv_slot < 0) {
                return -1;
            }
            _PyMethodJit_BeStoreTpl(be, (uint16_t)rv_slot, *io_rv);
        }
        int32_t pre_drain_bid = -1;
        if (inl_emit_nested_ret_cold_mat(
                ic, be, ret_cw, cfirst, cend, rv_slot,
                all_zero_tpls, nall_zero, 1, 0, &pre_drain_bid) < 0)
        {
            return -1;
        }
        if (may_queue_finalizer) {
            _PyJitRef tstate = _PyMethodJit_BeThread(be);
            _PyJitRef brk = _PyMethodJit_BeLoadFieldCached(
                be, tstate, _PyJIT_FIELD_Thread_eval_breaker, _PyJIT_REP_I64, -1);
            _PyJitRef pend = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
                brk, _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)_PY_FINALIZERS_PENDING_BIT));
            _PyJitRef quiet = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                pend, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
            if (_PyMethodJit_BeEmitGuard(be, quiet, pre_drain_bid) < 0) {
                return -1;
            }
        }
        if (fn_owned) {
            _PyJitRef fv = _PyMethodJit_BeLoadTpl(
                be, ic->vframe_tpl_base, _PyJIT_REP_WORD);
            if (_PyMethodInline_GuardNotDying(be, fv, 1, pre_drain_bid) < 0) {
                return -1;
            }
            _PyMethodJit_BeCloseEx(be, fv, 1);
        }
        if (nkept > 0) {
            _PyJitRef kvals[2];
            for (int ki = 0; ki < nkept; ki++) {
                int16_t ktpl = ic->outer_ic->vslot_tpl[kept_slots[ki]];
                assert(ktpl >= 0);
                kvals[ki] = _PyMethodJit_BeLoadTpl(be, (uint16_t)ktpl, _PyJIT_REP_WORD);
            }
            int min_rc = nkept;
            if (nkept == 2) {
                MJIntrinsicSinkCtx sctx = { .be = be, .fallback_bid = -1 };
                _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
                _PyJitRef unc0 = _PyJitEmit_IsNullOrUncounted(&sink, kvals[0]);
                _PyJitRef neq = _PyMethodJit_BeEmitBinop(
                    be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
                    kvals[0], kvals[1]);
                _PyJitRef ok = _PyMethodJit_BeEmitBinop(
                    be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, unc0, neq);
                if (_PyMethodJit_BeEmitGuard(be, ok, pre_drain_bid) < 0) {
                    return -1;
                }
                min_rc = 1;
            }
            for (int ki = 0; ki < nkept; ki++) {
                if (_PyMethodInline_GuardNotDying(be, kvals[ki], min_rc, pre_drain_bid) < 0) {
                    return -1;
                }
            }
            _PyJitRef kz = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
            for (int ki = 0; ki < nkept; ki++) {
                int16_t ktpl = ic->outer_ic->vslot_tpl[kept_slots[ki]];
                _PyMethodJit_BeStoreTpl(be, (uint16_t)ktpl, kz);
                _PyMethodJit_BeCloseEx(be, kvals[ki], 1);
                if (kept_slots[ki] == (int)ic->outer_dst_slot) {
                    *out_dst_in_closes = 1;
                }
            }
        }
    }
    if (rv_slot >= 0) {
        _PyMethodJit_BeStoreTpl(be, (uint16_t)rv_slot,
                                _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
    }
    return m->failed ? -1 : 0;
}

static int
inl_emit_nested_owned_return(MJInlineCtx *ic, MJBlockEmit *be, _PyJitRef rv,
                             int cfirst, int cend, int32_t root_next_bid)
{
    MJMethod *m = ic->m;
    const MJInlinePlan *plan = ic->plan;
    const _PyCodeExec *outer_exec = ic->outer_ic->plan->exec;
    int kept_slots[2];
    int nkept = inl_kept_temp_slots(
        plan->call_kind, outer_exec->words[ic->outer_call_w], kept_slots);
    int fn_owned = (ic->mat_base_flags & MJ_MAT_F_FN_OWNED) != 0;
    int bound_owned = (ic->mat_base_flags & MJ_MAT_F_BOUND_OWNED) != 0;

    int16_t close_tpls[MJ_INLINE_MAX_SLOTS + 2];
    int16_t close_vslots[MJ_INLINE_MAX_SLOTS + 2];
    uint8_t close_may_fin[MJ_INLINE_MAX_SLOTS + 2];
    int nclose_tpls = 0;
    int nslots = plan->nslots < MJ_INLINE_MAX_SLOTS
        ? (int)plan->nslots : MJ_INLINE_MAX_SLOTS;
    for (int s = nslots; s-- > 0; ) {
        if ((s >= cfirst && s < cend) || !plan->vslot_touched[s] ||
            (s < 32 && (ic->borrowed_param_mask & (1u << s)) != 0)) {
            continue;
        }
        int needs_refdec;
        int may_fin;
        if (ic->vslot[s] != _PyJIT_NO_REF) {
            needs_refdec = _PyMethodInline_RefNeedsRefdec(be, ic->vslot[s]);
            may_fin = _PyMethodInline_RefMayFinalize(be, ic->vslot[s]);
        }
        else if ((ic->ebb_uncounted_vslots & (1ULL << s)) != 0) {
            needs_refdec = 0;
            may_fin = 0;
        }
        else {
            needs_refdec = (plan->has_loop || ic->vslot_needs_refdec[s]);
            if ((ic->ebb_nofin_vslots & (1ULL << s)) != 0) {
                may_fin = 0;
            }
            else {
                may_fin = (plan->has_loop || ic->vslot_may_finalize[s]);
            }
        }
        if (s == 0 && plan->call_kind == MJ_INL_INIT &&
            (plan->ro_param_mask & 1u) != 0)
        {
            /* init_self is also owned by outer_ic's temp fn_slot until
             * delivery, so refcnt >= 2 and closing vslot[0] cannot
             * deallocate or queue a finalizer. */
            may_fin = 0;
        }
        if (!needs_refdec) {
            continue;
        }
        close_tpls[nclose_tpls] = ic->vslot_tpl[s];
        close_vslots[nclose_tpls] = (int16_t)s;
        close_may_fin[nclose_tpls] = (uint8_t)(may_fin != 0);
        nclose_tpls++;
    }
    int bound_close_idx = -1;
    if (bound_owned) {
        bound_close_idx = nclose_tpls;
        close_tpls[nclose_tpls] = (int16_t)(ic->vframe_tpl_base + 1);
        close_vslots[nclose_tpls] = -1;
        close_may_fin[nclose_tpls] = 1;
        nclose_tpls++;
    }

    int total_chain = nclose_tpls + (fn_owned ? 1 : 0) + nkept;
    int can_use_chain = (plan->call_kind != MJ_INL_BINARY &&
                         ic->outer_ret_w < outer_exec->nwords &&
                         total_chain <= MJ_MAT_MAX_POST_CLOSES &&
                         *ic->next_tpl_slot + total_chain + 4 <= MJ_EBB_MAX_TPL);
    int dst_in_closes = 0;
    int init_handled = 0;
    if (can_use_chain) {
        if (_PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) +
            (uint32_t)total_chain + 5 >= MJ_MAX_BLOCK_GUARDS)
        {
            int16_t split_rv = inl_alloc_tpl(ic);
            int32_t cont_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
            if (split_rv < 0 || cont_bid < 0) {
                return -1;
            }
            _PyMethodJit_BeStoreTpl(be, (uint16_t)split_rv, rv);
            _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid),
                                 jit_block_id(cont_bid));
            MJEbbState *ebb = be->ebb;
            inl_be_init_cw(ic, be, cont_bid, ic->loc_cur_cw, MJ_FRAME_LIVE, ebb);
            inl_invalidate_ssa_cache(ic);
            rv = _PyMethodJit_BeLoadTpl(be, (uint16_t)split_rv, _PyJIT_REP_WORD);
            _PyMethodJit_BeStoreTpl(be, (uint16_t)split_rv,
                                    _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
        }
        if (plan->call_kind == MJ_INL_INIT) {
            int fn_slot = (int)IR_B(outer_exec->words[ic->outer_call_w]);
            int16_t fntpl = ic->outer_ic->vslot_tpl[fn_slot];
            assert(fntpl >= 0);
            uint32_t ret_cw = ic->loc_cur_cw;
            assert(ret_cw < plan->exec->nwords);
            int rslot_is_local = ((plan->exec->words[ret_cw] & IR_F_LOCAL_A) != 0);
            _PyJitRef is_none = _PyMethodJit_BeEmitUnary(
                be, _PyJIT_OP_val_OwnerIsNone, _PyJIT_REP_BOOL, rv);
            int16_t rv_err_slot = inl_alloc_tpl(ic);
            if (rv_err_slot < 0) return -1;
            _PyMethodJit_BeStoreTpl(be, (uint16_t)rv_err_slot, rv);
            /* On a non-None __init__ return, materialize both frames at ret_cw
             * so Return.Empty drains every inner local in reverse order before
             * Call.Init's completion arm raises TypeError. */
            int32_t bad_bid = -1;
            if (inl_emit_nested_ret_cold_mat(
                    ic, be, ret_cw, cfirst, cend, rv_err_slot,
                    NULL, 0, 0, rslot_is_local, &bad_bid) < 0)
            {
                return -1;
            }
            if (_PyMethodJit_BeEmitGuard(be, is_none, bad_bid) < 0) return -1;

            _PyJitRef zero_w = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
            _PyMethodJit_BeStoreTpl(be, (uint16_t)rv_err_slot, zero_w);
            _PyMethodJit_BeCloseEx(be, rv, 1);
            rv = _PyMethodJit_BeLoadTpl(be, (uint16_t)fntpl, _PyJIT_REP_WORD);
            _PyMethodJit_BeStoreTpl(be, (uint16_t)fntpl, zero_w);
            init_handled = 1;
        }
        _PyJitRef all_closes[MJ_MAT_MAX_POST_CLOSES];
        int nall = 0;
        for (int ci = 0; ci < nclose_tpls; ci++) {
            all_closes[nall++] = (close_vslots[ci] >= 0 &&
                                  ic->vslot[close_vslots[ci]] != _PyJIT_NO_REF)
                ? ic->vslot[close_vslots[ci]]
                : _PyMethodJit_BeLoadTpl(be, (uint16_t)close_tpls[ci],
                                         _PyJIT_REP_WORD);
        }
        if (fn_owned) {
            all_closes[nall++] = _PyMethodJit_BeLoadTpl(
                be, ic->vframe_tpl_base, _PyJIT_REP_WORD);
        }
        if (nkept > 0) {
            _PyJitRef kz = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
            for (int ki = 0; ki < nkept; ki++) {
                int16_t ktpl = ic->outer_ic->vslot_tpl[kept_slots[ki]];
                assert(ktpl >= 0);
                all_closes[nall++] = _PyMethodJit_BeLoadTpl(
                    be, (uint16_t)ktpl, _PyJIT_REP_WORD);
                _PyMethodJit_BeStoreTpl(be, (uint16_t)ktpl, kz);
                if (kept_slots[ki] == (int)ic->outer_dst_slot) {
                    dst_in_closes = 1;
                }
            }
        }
        if (_PyMethodInline_CloseChainWithDrains(
                ic->outer_ic, be, ic->outer_call_w, ic->outer_ret_w,
                all_closes, nall, 1, (int)ic->outer_dst_slot, rv, NULL) < 0)
        {
            return -1;
        }
    }
    else if (inl_emit_nested_ret_closes_guarded(
                 ic, be, &rv, cfirst, cend, close_tpls, close_vslots,
                 close_may_fin, nclose_tpls, bound_owned, bound_close_idx,
                 fn_owned, kept_slots, nkept, &dst_in_closes) < 0)
    {
        return -1;
    }

    /* be belongs to the inner callee's return block, not outer_ic's block,
     * so access outer_ic's tpl slot directly instead of outer_ic->vslot[]. */
    int16_t otpl = ic->outer_ic->vslot_tpl[(int)ic->outer_dst_slot];
    assert(otpl >= 0);
    ic->outer_ic->plan->vslot_touched[(int)ic->outer_dst_slot] = 1;
    ic->outer_ic->vslot_needs_refdec[(int)ic->outer_dst_slot] = 1;
    ic->outer_ic->vslot_may_finalize[(int)ic->outer_dst_slot] = 1;
    if (plan->call_kind == MJ_INL_INIT && !init_handled) {
        int fn_slot = (int)IR_B(outer_exec->words[ic->outer_call_w]);
        int16_t fntpl = ic->outer_ic->vslot_tpl[fn_slot];
        assert(fntpl >= 0);
        _PyJitRef is_none = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_OwnerIsNone,
                                                     _PyJIT_REP_BOOL, rv);
        int32_t bad_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        if (bad_bid < 0) return -1;
        int16_t rv_err_slot = inl_alloc_tpl(ic);
        _PyMethodJit_BeStoreTpl(be, (uint16_t)rv_err_slot, rv);
        if (_PyMethodJit_BeEmitGuard(be, is_none, bad_bid) < 0) return -1;

        int32_t mat_raise = _PyMethodInline_NewMatBlock(
            ic->outer_ic, ic->outer_call_w, ic->outer_call_w,
            ROP_POINT_Call_InitFailed, MJ_MAT_F_RAISE);
        if (mat_raise < 0) return -1;
        MJBlockEmit ebe;
        inl_be_init(ic, &ebe, bad_bid, MJ_FRAME_LIVE, NULL);
        _PyJitRef bad_rv = _PyMethodJit_BeLoadTpl(&ebe, (uint16_t)rv_err_slot, _PyJIT_REP_WORD);
        _PyJitRef ea[1] = {bad_rv};
        (void)_PyMethodJit_BeEmitOp(&ebe, _PyJIT_OP_call_InitResultError,
                                    _PyJIT_REP_NONE, 0, 0, ea, 1);
        _PyMethodCfg_SetJump(m, jit_block_id(bad_bid), jit_block_id(mat_raise));

        _PyMethodJit_BeCloseEx(be, rv, 1);
        _PyJitRef inst = _PyMethodJit_BeLoadTpl(be, (uint16_t)fntpl, _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreTpl(be, (uint16_t)fntpl,
                                _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
        _PyJitRef old_dst = _PyMethodJit_BeLoadTpl(be, (uint16_t)otpl, _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreTpl(be, (uint16_t)otpl, inst);
        _PyMethodJit_BeCloseEx(be, old_dst, 1);
    }
    else {
        _PyJitRef old_dst = dst_in_closes
            ? _PyJIT_NO_REF
            : _PyMethodJit_BeLoadTpl(be, (uint16_t)otpl, _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreTpl(be, (uint16_t)otpl, rv);
        if (old_dst != _PyJIT_NO_REF) {
            _PyMethodJit_BeCloseEx(be, old_dst, 1);
        }
    }
    _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid),
                         jit_block_id(root_next_bid));
    return m->failed ? -1 : 0;
}

/* Mode 1 (owned virtual frame) return epilogue: retire touched vslots + owned
 * func/bound method, deliver return value (or instance for Call.Init) into
 * caller's dst_slot, drain any queued finalizers, and jump to root_next_bid. */
static int
inl_emit_owned_return(MJInlineCtx *ic, MJBlockEmit *be, _PyJitRef rv,
                      int32_t root_next_bid)
{
    MJMethod *m = ic->m;
    const MJInlinePlan *plan = ic->plan;
    const _PyCodeExec *exec = plan->exec;
    int cfirst = (int)exec->const_first;
    int cend = cfirst + (int)exec->nconst;

    if (ic->outer_ic != NULL) {
        return inl_emit_nested_owned_return(ic, be, rv, cfirst, cend,
                                            root_next_bid);
    }

    int may_queue_finalizer = 0;
    int32_t init_bad_bid = -1;
    int16_t init_rv_slot = -1;
    int16_t shared_rv_slot = -1;
    int shared_rv_reused = 0;
    int32_t cold_deliver_bid = -1;
    if (inl_emit_root_vslot_closes(
            ic, be, &rv, cfirst, cend, &init_bad_bid, &init_rv_slot,
            &shared_rv_slot, &shared_rv_reused, &cold_deliver_bid,
            &may_queue_finalizer) < 0)
    {
        return -1;
    }
    int dst_slot = (int)ic->root_dst_slot;
    if (may_queue_finalizer &&
        (dst_slot < _PyCode_IRFixed(m->code) ||
         inl_kind_keeps_caller_homes(plan->call_kind) ||
         plan->call_kind == MJ_INL_INIT))
    {
        if (inl_emit_pre_deliver_drain_rem(
                ic, be, rv, NULL, 0, &init_bad_bid, &init_rv_slot,
                &shared_rv_slot, &shared_rv_reused, &cold_deliver_bid) < 0)
        {
            return -1;
        }
    }
    if (shared_rv_slot >= 0 && !shared_rv_reused) {
        _PyMethodJit_BeStoreTpl(be, (uint16_t)shared_rv_slot,
                                _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
    }
    if (inl_emit_root_deliver(ic, be, rv, root_next_bid,
                              &init_bad_bid, &init_rv_slot) < 0) {
        return -1;
    }
    if (inl_emit_finalizer_observer_fence(be, ic->root_call_w, ic->root_ret_w) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid),
                         jit_block_id(root_next_bid));
    return m->failed ? -1 : 0;
}

/* ---- Entry guards split per MJInlineCallKind ---- */

static int
inl_guard_self_presence(MJBlockEmit *be, int has_self, _PyJitRef self_word,
                        int expect_present, int32_t fallback_bid)
{
    if (!has_self) {
        return 0;
    }
    _PyJitRef pres = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_Present,
                                              _PyJIT_REP_BOOL, self_word);
    _PyJitRef ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_SameBool, _PyJIT_REP_BOOL,
        pres, _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, expect_present ? 1 : 0));
    return _PyMethodJit_BeEmitGuard(be, ok, fallback_bid);
}

static int
inl_guard_func_version(MJBlockEmit *be, _PyJitRef fn_obj,
                       JitFunctionVersion expected, int32_t fallback_bid)
{
    if (!_PyFunction_IsVersionValid(expected.value)) {
        be->m->failed = 1;
        return -1;
    }
    _PyJitRef ver = _PyMethodJit_BeLoadFieldCached(
        be, fn_obj, _PyJIT_FIELD_Function_version, _PyJIT_REP_I64, -1);
    _PyJitRef ver_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        ver, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)expected.value));
    return _PyMethodJit_BeEmitGuard(be, ver_ok, fallback_bid);
}

static int
inl_emit_defaults_and_closure_guards(MJBlockEmit *be, const MJInlinePlan *plan,
                                     _PyJitRef fn_obj, int32_t fallback_bid,
                                     _PyJitRef *out_defaults,
                                     _PyJitRef *out_kwdef_vals,
                                     _PyJitRef *out_closure)
{
    if (plan->default_mask != 0) {
        _PyJitRef defs = _PyMethodJit_BeLoadAtOff(
            be, fn_obj, (int64_t)offsetof(PyFunctionObject, func_defaults), _PyJIT_REP_PTR);
        _PyJitRef d_nn = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
            defs, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
        if (_PyMethodJit_BeEmitGuard(be, d_nn, fallback_bid) < 0) return -1;
        _PyJitRef dsz = _PyMethodJit_BeLoadFieldCached(
            be, defs, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
        _PyJitRef d_ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            dsz, _PyMethodJit_BeConst(be, _PyJIT_REP_SIZE, (int64_t)plan->snap_def_len));
        if (_PyMethodJit_BeEmitGuard(be, d_ok, fallback_bid) < 0) return -1;
        *out_defaults = defs;
    }
    if (plan->kwonly_mask != 0) {
        _PyJitRef kd = _PyMethodJit_BeLoadAtOff(
            be, fn_obj, (int64_t)offsetof(PyFunctionObject, func_kwdefaults), _PyJIT_REP_PTR);
        _PyJitRef kd_nn = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
            kd, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
        if (_PyMethodJit_BeEmitGuard(be, kd_nn, fallback_bid) < 0) return -1;
        _PyJitRef kdtp = _PyMethodJit_BeLoadFieldCached(
            be, kd, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        _PyJitRef kdtp_ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            kdtp, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyDict_Type));
        if (_PyMethodJit_BeEmitGuard(be, kdtp_ok, fallback_bid) < 0) return -1;
        _PyJitRef mv = _PyMethodJit_BeLoadFieldCached(
            be, kd, _PyJIT_FIELD_Dict_values, _PyJIT_REP_PTR, -1);
        _PyJitRef combined = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            mv, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
        if (_PyMethodJit_BeEmitGuard(be, combined, fallback_bid) < 0) return -1;
        _PyJitRef keys = _PyMethodJit_BeLoadFieldCached(
            be, kd, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
        _PyJitRef dkv = _PyMethodJit_BeLoadFieldCached(
            be, keys, _PyJIT_FIELD_DictKeys_version, _PyJIT_REP_I64, -1);
        _PyJitRef dkv_ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            dkv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)plan->kwdef_dk_ver));
        if (_PyMethodJit_BeEmitGuard(be, dkv_ok, fallback_bid) < 0) return -1;
        for (unsigned int rest = plan->kwonly_mask; rest; rest &= rest - 1) {
            int j = __builtin_ctz(rest);
            _PyJitRef kv = _PyMethodJit_BeLoadAtOff(
                be, keys, (int64_t)plan->kwdef_off[j], _PyJIT_REP_WORD);
            _PyJitRef pres = _PyMethodJit_BeEmitUnary(
                be, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, kv);
            if (_PyMethodJit_BeEmitGuard(be, pres, fallback_bid) < 0) return -1;
            out_kwdef_vals[j] = kv;
        }
    }
    if (plan->nfreevars > 0) {
        _PyJitRef clos = _PyMethodJit_BeLoadAtOff(
            be, fn_obj, (int64_t)offsetof(PyFunctionObject, func_closure), _PyJIT_REP_PTR);
        _PyJitRef c_nn = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
            clos, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
        if (_PyMethodJit_BeEmitGuard(be, c_nn, fallback_bid) < 0) return -1;
        *out_closure = clos;
    }
    return 0;
}

static int
inl_emit_exact_entry_guards(MJBlockEmit *be, const MJInlinePlan *plan,
                            _PyJitRef fn_word, int has_self, _PyJitRef self_word,
                            int32_t fallback_bid, _PyJitRef *out_callee_func)
{
    JitFunctionVersion fv;
    if (!jit_function_version(plan->func_version, &fv)) {
        return -1;
    }
    _PyJitRef fn_obj;
    if (_PyMethodInline_GuardAsObject(be, fn_word, fallback_bid, &fn_obj) < 0) return -1;
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, fn_obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef tp_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        tp, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyFunction_Type));
    if (_PyMethodJit_BeEmitGuard(be, tp_ok, fallback_bid) < 0 ||
        inl_guard_func_version(be, fn_obj, fv, fallback_bid) < 0 ||
        inl_guard_self_presence(be, has_self, self_word, plan->self_present, fallback_bid) < 0) {
        return -1;
    }
    *out_callee_func = fn_obj;
    return 0;
}

static int
inl_emit_bound_entry_guards(MJBlockEmit *be, const MJInlinePlan *plan,
                            _PyJitRef fn_word, int has_self, _PyJitRef self_word,
                            int32_t fallback_bid, _PyJitRef *out_callee_func,
                            _PyJitRef *out_receiver)
{
    JitFunctionVersion fv;
    if (!jit_function_version(plan->func_version, &fv)) {
        return -1;
    }
    if (inl_guard_self_presence(be, has_self, self_word, 0, fallback_bid) < 0) return -1;
    _PyJitRef m_obj;
    if (_PyMethodInline_GuardAsObject(be, fn_word, fallback_bid, &m_obj) < 0) return -1;
    _PyJitRef mtp = _PyMethodJit_BeLoadFieldCached(
        be, m_obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef mtp_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        mtp, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyMethod_Type));
    if (_PyMethodJit_BeEmitGuard(be, mtp_ok, fallback_bid) < 0) return -1;
    _PyJitRef wrefs = _PyMethodJit_BeLoadFieldCached(
        be, m_obj, _PyJIT_FIELD_Method_weakrefs, _PyJIT_REP_PTR, -1);
    _PyJitRef no_wr = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        wrefs, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
    if (_PyMethodJit_BeEmitGuard(be, no_wr, fallback_bid) < 0) return -1;
    _PyJitRef fn_obj = _PyMethodJit_BeLoadFieldCached(
        be, m_obj, _PyJIT_FIELD_Method_func, _PyJIT_REP_PTR, -1);
    _PyJitRef ftp = _PyMethodJit_BeLoadFieldCached(
        be, fn_obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef ftp_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        ftp, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyFunction_Type));
    if (_PyMethodJit_BeEmitGuard(be, ftp_ok, fallback_bid) < 0 ||
        inl_guard_func_version(be, fn_obj, fv, fallback_bid) < 0) {
        return -1;
    }
    *out_callee_func = fn_obj;
    *out_receiver = _PyMethodJit_BeLoadFieldCached(
        be, m_obj, _PyJIT_FIELD_Method_self, _PyJIT_REP_WORD, -1);
    return 0;
}

static int
inl_emit_init_entry_guards(MJBlockEmit *be, const MJInlinePlan *plan,
                           _PyJitRef fn_word, int has_self, _PyJitRef self_word,
                           int32_t fallback_bid, _PyJitRef *out_callee_func,
                           _PyJitRef *out_cls)
{
    JitFunctionVersion fv;
    if (!jit_function_version(plan->func_version, &fv)) {
        return -1;
    }
    if (inl_guard_self_presence(be, has_self, self_word, 0, fallback_bid) < 0) return -1;
    _PyJitRef cls_obj;
    if (_PyMethodInline_GuardAsObject(be, fn_word, fallback_bid, &cls_obj) < 0) return -1;
    _PyJitRef ctp = _PyMethodJit_BeLoadFieldCached(
        be, cls_obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef is_type = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        ctp, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyType_Type));
    if (_PyMethodJit_BeEmitGuard(be, is_type, fallback_bid) < 0) return -1;
    _PyJitRef tv = _PyMethodJit_BeLoadFieldCached(
        be, cls_obj, _PyJIT_FIELD_Type_version, _PyJIT_REP_I64, -1);
    _PyJitRef tv_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        tv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)plan->type_version));
    if (_PyMethodJit_BeEmitGuard(be, tv_ok, fallback_bid) < 0) return -1;
    _PyJitRef fn_obj = _PyMethodJit_BeLoadFieldCached(
        be, cls_obj, _PyJIT_FIELD_HeapType_init, _PyJIT_REP_PTR, -1);
    _PyJitRef fn_nn = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        fn_obj, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
    if (_PyMethodJit_BeEmitGuard(be, fn_nn, fallback_bid) < 0 ||
        inl_guard_func_version(be, fn_obj, fv, fallback_bid) < 0) {
        return -1;
    }
    *out_callee_func = fn_obj;
    *out_cls = cls_obj;
    return 0;
}

static int
inl_emit_eval_frame_guard(MJBlockEmit *be, int32_t fallback_bid)
{
    _PyJitRef tstate = _PyMethodJit_BeThread(be);
    _PyJitRef interp = _PyMethodJit_BeLoadFieldCached(
        be, tstate, _PyJIT_FIELD_Thread_interp, _PyJIT_REP_PTR, -1);
    _PyJitRef hook = _PyMethodJit_BeLoadFieldCached(
        be, interp, _PyJIT_FIELD_Interp_eval_frame, _PyJIT_REP_PTR, -1);
    _PyJitRef unhooked = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        hook, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
    return _PyMethodJit_BeEmitGuard(be, unhooked, fallback_bid);
}

static int
inl_emit_coro_origin_guard(MJBlockEmit *be, int32_t fallback_bid)
{
    static_assert(sizeof(((PyThreadState *)0)->coroutine_origin_tracking_depth) == 4,
                  "coro origin guard expects 32-bit coroutine_origin_tracking_depth");
    _PyJitRef tstate = _PyMethodJit_BeThread(be);
    _PyJitRef depth = _PyMethodJit_BeEmitOp(
        be, _PyJIT_OP_mem_Load32, _PyJIT_REP_I64, 0,
        (int64_t)offsetof(PyThreadState, coroutine_origin_tracking_depth),
        &tstate, 1);
    _PyJitRef ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        depth, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    return _PyMethodJit_BeEmitGuard(be, ok, fallback_bid);
}

static int
inl_emit_binary_entry_guards(MJBlockEmit *be, const MJInlinePlan *plan,
                             _PyJitRef lhs_word, _PyJitRef rhs_word,
                             int32_t fallback_bid, _PyJitRef *out_callee_func)
{
    if (inl_emit_eval_frame_guard(be, fallback_bid) < 0) return -1;
    _PyJitRef lhs_obj;
    if (_PyMethodInline_GuardAsObject(be, lhs_word, fallback_bid, &lhs_obj) < 0) return -1;
    _PyJitRef ltp = _PyMethodJit_BeLoadFieldCached(
        be, lhs_obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef ltv = _PyMethodJit_BeLoadFieldCached(
        be, ltp, _PyJIT_FIELD_Type_version, _PyJIT_REP_I64, -1);
    _PyJitRef ltv_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        ltv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)plan->type_version));
    if (_PyMethodJit_BeEmitGuard(be, ltv_ok, fallback_bid) < 0) return -1;

    if (plan->rhs_kind == 0) {
        _PyJitRef rhs_obj;
        if (_PyMethodInline_GuardAsObject(be, rhs_word, fallback_bid, &rhs_obj) < 0) return -1;
        _PyJitRef rtp = _PyMethodJit_BeLoadFieldCached(
            be, rhs_obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        _PyJitRef rtv = _PyMethodJit_BeLoadFieldCached(
            be, rtp, _PyJIT_FIELD_Type_version, _PyJIT_REP_I64, -1);
        _PyJitRef rtv_ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            rtv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)plan->rhs_version));
        if (_PyMethodJit_BeEmitGuard(be, rtv_ok, fallback_bid) < 0) return -1;
    }
    else if (plan->rhs_kind == 1) {
        _PyJitRef is_int = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, rhs_word, rhs_word);
        if (_PyMethodJit_BeEmitGuard(be, is_int, fallback_bid) < 0) return -1;
    }
    else {
        _PyJitRef is_flt = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_val_BothInlineFloat, _PyJIT_REP_BOOL, rhs_word, rhs_word);
        if (_PyMethodJit_BeEmitGuard(be, is_flt, fallback_bid) < 0) return -1;
    }

    _PyJitRef fbp = _PyMethodJit_BeConst(
        be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)plan->fb_ptr);
    _PyJitRef fb_lv = _PyMethodJit_BeLoadFieldCached(
        be, fbp, _PyJIT_FIELD_BinaryEntry_lhs_version, _PyJIT_REP_I64, -1);
    _PyJitRef fb_lv_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        fb_lv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)plan->type_version));
    if (_PyMethodJit_BeEmitGuard(be, fb_lv_ok, fallback_bid) < 0) return -1;
    JitFunctionVersion fv;
    if (!jit_function_version(plan->func_version, &fv)) {
        return -1;
    }
    _PyJitRef fb_fv = _PyMethodJit_BeLoadFieldCached(
        be, fbp, _PyJIT_FIELD_BinaryEntry_func_version, _PyJIT_REP_I64, -1);
    _PyJitRef fb_fv_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        fb_fv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)fv.value));
    if (_PyMethodJit_BeEmitGuard(be, fb_fv_ok, fallback_bid) < 0) return -1;
    _PyJitRef fn_obj = _PyMethodJit_BeLoadFieldCached(
        be, fbp, _PyJIT_FIELD_BinaryEntry_method, _PyJIT_REP_PTR, -1);
    _PyJitRef fn_nn = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        fn_obj, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
    if (_PyMethodJit_BeEmitGuard(be, fn_nn, fallback_bid) < 0 ||
        inl_guard_func_version(be, fn_obj, fv, fallback_bid) < 0) {
        return -1;
    }
    *out_callee_func = fn_obj;
    return 0;
}

static int
inl_emit_property_entry_guards(MJBlockEmit *be, const MJInlinePlan *plan,
                               _PyJitRef obj_word, int32_t fallback_bid,
                               _PyJitRef *out_callee_func)
{
    JitFunctionVersion fv;
    if (!jit_function_version(plan->func_version, &fv)) {
        return -1;
    }
    if (inl_emit_eval_frame_guard(be, fallback_bid) < 0) return -1;
    _PyJitRef obj;
    if (_PyMethodInline_GuardAsObject(be, obj_word, fallback_bid, &obj) < 0) return -1;
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef tv = _PyMethodJit_BeLoadFieldCached(
        be, tp, _PyJIT_FIELD_Type_version, _PyJIT_REP_I64, -1);
    _PyJitRef tv_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        tv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)plan->type_version));
    if (_PyMethodJit_BeEmitGuard(be, tv_ok, fallback_bid) < 0) return -1;

    _PyJitRef fbp = _PyMethodJit_BeConst(
        be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)plan->fb_ptr);
    _PyJitRef fb_tv = _PyMethodJit_BeLoadFieldCached(
        be, fbp, _PyJIT_FIELD_AttrEntry_type_version, _PyJIT_REP_I64, -1);
    _PyJitRef fb_tv_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        fb_tv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)plan->type_version));
    if (_PyMethodJit_BeEmitGuard(be, fb_tv_ok, fallback_bid) < 0) return -1;
    _PyJitRef fb_fv = _PyMethodJit_BeLoadFieldCached(
        be, fbp, _PyJIT_FIELD_AttrEntry_keys_version, _PyJIT_REP_I64, -1);
    _PyJitRef fb_fv_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        fb_fv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)fv.value));
    if (_PyMethodJit_BeEmitGuard(be, fb_fv_ok, fallback_bid) < 0) return -1;
    _PyJitRef fget_w = _PyMethodJit_BeLoadAtOff(
        be, fbp, (int64_t)offsetof(_PyFbAttr, class_value), _PyJIT_REP_WORD);
    _PyJitRef fn_obj;
    if (_PyMethodInline_GuardAsObject(be, fget_w, fallback_bid, &fn_obj) < 0 ||
        inl_guard_func_version(be, fn_obj, fv, fallback_bid) < 0) {
        return -1;
    }
    *out_callee_func = fn_obj;
    return 0;
}

static int
inl_emit_getitem_entry_guards(MJBlockEmit *be, const MJInlinePlan *plan,
                              _PyJitRef obj_word, int32_t fallback_bid,
                              _PyJitRef *out_callee_func)
{
    JitFunctionVersion fv;
    if (!jit_function_version(plan->func_version, &fv)) {
        return -1;
    }
    if (inl_emit_eval_frame_guard(be, fallback_bid) < 0) return -1;
    _PyJitRef obj;
    if (_PyMethodInline_GuardAsObject(be, obj_word, fallback_bid, &obj) < 0) return -1;
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef tv = _PyMethodJit_BeLoadFieldCached(
        be, tp, _PyJIT_FIELD_Type_version, _PyJIT_REP_I64, -1);
    _PyJitRef tv_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        tv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)plan->type_version));
    if (_PyMethodJit_BeEmitGuard(be, tv_ok, fallback_bid) < 0) return -1;
    _PyJitRef fn_obj = _PyMethodJit_BeLoadFieldCached(
        be, tp, _PyJIT_FIELD_HeapType_getitem, _PyJIT_REP_PTR, -1);
    _PyJitRef fn_nn = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        fn_obj, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
    if (_PyMethodJit_BeEmitGuard(be, fn_nn, fallback_bid) < 0 ||
        inl_guard_func_version(be, fn_obj, fv, fallback_bid) < 0) {
        return -1;
    }
    *out_callee_func = fn_obj;
    return 0;
}

static int
inl_emit_entry_guards(MJMethod *m, MJBlockEmit *be, const MJInlinePlan *plan,
                      _PyJitRef fn_word, int has_self, _PyJitRef self_word,
                      int32_t fallback_bid,
                      _PyJitRef *out_callee_func, _PyJitRef *out_receiver,
                      _PyJitRef *out_defaults, _PyJitRef *out_kwdef_vals,
                      _PyJitRef *out_closure, _PyJitRef *out_cls)
{
    *out_callee_func = _PyJIT_NO_REF;
    *out_receiver = _PyJIT_NO_REF;
    *out_defaults = _PyJIT_NO_REF;
    *out_closure = _PyJIT_NO_REF;
    *out_cls = _PyJIT_NO_REF;
    for (int j = 0; j < 16; j++) {
        out_kwdef_vals[j] = _PyJIT_NO_REF;
    }

    int rc;
    switch (inl_plan_bind_kind(plan)) {
        case MJ_INL_EXACT:
        case MJ_INL_PLAN:
            rc = inl_emit_exact_entry_guards(be, plan, fn_word, has_self, self_word,
                                             fallback_bid, out_callee_func);
            break;
        case MJ_INL_BOUND:
            rc = inl_emit_bound_entry_guards(be, plan, fn_word, has_self, self_word,
                                             fallback_bid, out_callee_func, out_receiver);
            break;
        case MJ_INL_INIT:
            rc = inl_emit_init_entry_guards(be, plan, fn_word, has_self, self_word,
                                            fallback_bid, out_callee_func, out_cls);
            break;
        case MJ_INL_BINARY:
            rc = inl_emit_binary_entry_guards(be, plan, fn_word, self_word,
                                              fallback_bid, out_callee_func);
            break;
        case MJ_INL_PROPERTY:
            rc = inl_emit_property_entry_guards(be, plan, fn_word,
                                                fallback_bid, out_callee_func);
            break;
        case MJ_INL_GETITEM:
            rc = inl_emit_getitem_entry_guards(be, plan, fn_word,
                                               fallback_bid, out_callee_func);
            break;
        default:
            Py_UNREACHABLE();
    }
    if (rc < 0) {
        return -1;
    }
    if (plan->is_sync_coro) {
        if (inl_emit_coro_origin_guard(be, fallback_bid) < 0 ||
            inl_emit_eval_frame_guard(be, fallback_bid) < 0) {
            return -1;
        }
    }
    if (inl_emit_defaults_and_closure_guards(be, plan, *out_callee_func, fallback_bid,
                                             out_defaults, out_kwdef_vals,
                                             out_closure) < 0) {
        return -1;
    }

    /* Monitoring / eval-breaker guard */
    static_assert(sizeof(((PyCodeObject *)0)->_co_instrumentation_version) == sizeof(int64_t),
                  "_co_instrumentation_version must be 64-bit");
    _PyJitRef tstate = _PyMethodJit_BeThread(be);
    _PyJitRef ccode = _PyMethodJit_BeLoadFieldCached(
        be, *out_callee_func, _PyJIT_FIELD_Function_code, _PyJIT_REP_PTR, -1);
    _PyJitRef cver = _PyMethodJit_BeLoadAtOff(
        be, ccode, (int64_t)offsetof(PyCodeObject, _co_instrumentation_version),
        _PyJIT_REP_I64);
    _PyJitRef brk = _PyMethodJit_BeLoadFieldCached(
        be, tstate, _PyJIT_FIELD_Thread_eval_breaker, _PyJIT_REP_I64, -1);
    _PyJitRef mon_ok = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, brk, cver);
    if (_PyMethodJit_BeEmitGuard(be, mon_ok, fallback_bid) < 0) {
        return -1;
    }
    if (plan->may_alloc) {
        /* Keep real callee frames visible in tracemalloc tracebacks when an
         * inlined callee may allocate. */
        static_assert(sizeof(_PyRuntime.tracemalloc.config.tracing) == 4,
                      "tracemalloc tracing guard assumes 32-bit int flag");
        _PyJitRef tm_addr = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR,
            (int64_t)(uintptr_t)&_PyRuntime.tracemalloc.config.tracing);
        _PyJitRef tm_on = _PyMethodJit_BeLoadU32At(be, tm_addr, 0);
        _PyJitRef tm_off = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            tm_on, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
        if (_PyMethodJit_BeEmitGuard(be, tm_off, fallback_bid) < 0) {
            return -1;
        }
    }
    return m->failed ? -1 : 0;
}

static int
inl_emit_depth_and_space_guards(MJBlockEmit *be, const MJInlinePlan *plan,
                                int32_t fallback_bid)
{
    _PyJitRef tstate = _PyMethodJit_BeThread(be);
    _PyJitRef frame = _PyMethodJit_BeFrame(be);
    _PyJitRef depth = _PyMethodJit_BeLoadFieldCached(
        be, frame, _PyJIT_FIELD_Frame_depth, _PyJIT_REP_I64, -1);
    _PyJitRef soft = _PyMethodJit_BeLoadFieldCached(
        be, tstate, _PyJIT_FIELD_Thread_depth_soft, _PyJIT_REP_I64, -1);
    _PyJitRef need_depth = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Add, _PyJIT_REP_I64,
        depth, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)plan->max_depth_used));
    _PyJitRef depth_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Le, _PyJIT_REP_BOOL, need_depth, soft);
    if (_PyMethodJit_BeEmitGuard(be, depth_ok, fallback_bid) < 0) {
        return -1;
    }

    if (plan->use_owned) {
        int64_t need_bytes = (int64_t)((size_t)plan->max_mat_slots * sizeof(PyObject *));
        if (_PyMethodJit_BeEmitFrameSpaceGuard(be, tstate, need_bytes,
                                               fallback_bid) < 0) {
            return -1;
        }
    }
    return be->m->failed ? -1 : 0;
}

/* Bind positional args, keyword args, positional/kwonly defaults, and closure
 * freevars into `ic`'s virtual frame, and zero remaining non-const slots. */
static void
inl_bind_args_and_closure(MJInlineCtx *ic, MJInlineCtx *outer_ic,
                          MJBlockEmit *be, const _PyIRWord *head, int fn_slot,
                          _PyJitRef receiver, _PyJitRef init_self,
                          _PyJitRef defs_ptr, const _PyJitRef *kwdef_vals,
                          _PyJitRef closure_ptr, int owned)
{
    const MJInlinePlan *plan = ic->plan;
    uint8_t slot_filled[MJ_INLINE_MAX_SLOTS];
    memset(slot_filled, 0, plan->nslots);
    _PyJitRef zero_w = _PyJIT_NO_REF;

    MJInlineCallKind bind_kind = inl_plan_bind_kind(plan);
    int dst_arg = 0;
    if (inl_call_kind_is_noncall(bind_kind)) {
        int oslots[2] = { (int)IR_B(head[0]), (int)IR_C(head[0]) };
        int locals[2] = {
            (head[0] & IR_F_LOCAL_B) != 0,
            (head[0] & IR_F_LOCAL_C) != 0,
        };
        int nargs = (plan->call_kind == MJ_INL_PROPERTY) ? 1 : 2;
        int keep_homes = inl_kind_keeps_caller_homes(plan->call_kind);
        for (int ai = 0; ai < nargs; ai++) {
            _PyJitRef av = inl_commit_read(outer_ic, be, oslots[ai]);
            if (owned) {
                if (keep_homes || locals[ai]) {
                    int borrow_ok = (outer_ic == NULL &&
                                     (plan->ro_param_mask & (1u << ai)) != 0);
                    if (borrow_ok) {
                        ic->borrowed_param_mask |= (1u << ai);
                    }
                    else {
                        av = _PyMethodJit_BeDup(be, av);
                    }
                }
                else {
                    if (zero_w == _PyJIT_NO_REF) {
                        zero_w = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
                    }
                    inl_commit_write(outer_ic, be, oslots[ai], zero_w);
                }
            }
            _PyMethodInline_WriteVSlot(ic, be, ai, av);
            slot_filled[ai] = 1;
        }
        dst_arg = (int)plan->filled_args;
    }
    else if (bind_kind == MJ_INL_BOUND) {
        _PyJitRef rv = owned ? _PyMethodJit_BeDup(be, receiver) : receiver;
        _PyMethodInline_WriteVSlot(ic, be, 0, rv);
        slot_filled[0] = 1;
        dst_arg = 1;
    }
    else if (bind_kind == MJ_INL_INIT) {
        _PyMethodInline_WriteVSlot(ic, be, 0, init_self);
        slot_filled[0] = 1;
        dst_arg = 1;
    }
    int n_pos = (int)plan->filled_args - dst_arg;
    for (int ai = 0; ai < n_pos; ai++) {
        int oi = (int)plan->first_arg + ai;
        int oslot = _PyIR_CallOperand(head, oi);
        int dslot = dst_arg + ai;
        _PyJitRef av = inl_commit_read(outer_ic, be, oslot);
        if (owned) {
            if (_PyIR_CallOperandIsLocal(head, oi)) {
                int borrow_ok = (outer_ic == NULL && dslot < 32 &&
                                 (plan->ro_param_mask & (1u << dslot)) != 0 &&
                                 !(plan->call_kind == MJ_INL_INIT && oslot == fn_slot));
                if (borrow_ok) {
                    ic->borrowed_param_mask |= (1u << dslot);
                }
                else {
                    av = _PyMethodJit_BeDup(be, av);
                }
            }
            else {
                if (zero_w == _PyJIT_NO_REF) {
                    zero_w = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
                }
                inl_commit_write(outer_ic, be, oslot, zero_w);
            }
        }
        _PyMethodInline_WriteVSlot(ic, be, dslot, av);
        slot_filled[dslot] = 1;
    }
    for (int ki = 0; ki < (int)plan->nkeywords; ki++) {
        int oi = (int)plan->first_arg + n_pos + ki;
        int oslot = _PyIR_CallOperand(head, oi);
        int dslot = (int)plan->keyword_dest[ki];
        _PyJitRef av = inl_commit_read(outer_ic, be, oslot);
        if (owned) {
            if (_PyIR_CallOperandIsLocal(head, oi)) {
                int borrow_ok = (outer_ic == NULL && dslot < 32 &&
                                 (plan->ro_param_mask & (1u << dslot)) != 0 &&
                                 !(plan->call_kind == MJ_INL_INIT && oslot == fn_slot));
                if (borrow_ok) {
                    ic->borrowed_param_mask |= (1u << dslot);
                }
                else {
                    av = _PyMethodJit_BeDup(be, av);
                }
            }
            else {
                if (zero_w == _PyJIT_NO_REF) {
                    zero_w = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
                }
                inl_commit_write(outer_ic, be, oslot, zero_w);
            }
        }
        _PyMethodInline_WriteVSlot(ic, be, dslot, av);
        slot_filled[dslot] = 1;
    }
    if (plan->default_mask != 0) {
        int first_def = (int)plan->argc - (int)plan->snap_def_len;
        for (unsigned int rest = plan->default_mask; rest; rest &= rest - 1) {
            int slot = __builtin_ctz(rest);
            int def_idx = slot - first_def;
            _PyJitRef dv = _PyMethodJit_BeLoadFieldCached(
                be, defs_ptr, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, (int64_t)def_idx);
            if (owned) {
                dv = _PyMethodJit_BeDup(be, dv);
            }
            _PyMethodInline_WriteVSlot(ic, be, slot, dv);
            slot_filled[slot] = 1;
        }
    }
    if (plan->kwonly_mask != 0) {
        for (unsigned int rest = plan->kwonly_mask; rest; rest &= rest - 1) {
            int j = __builtin_ctz(rest);
            int slot = (int)plan->argc + j;
            _PyJitRef kv = kwdef_vals[j];
            if (owned) {
                kv = _PyMethodJit_BeDup(be, kv);
            }
            _PyMethodInline_WriteVSlot(ic, be, slot, kv);
            slot_filled[slot] = 1;
        }
    }
    for (int fi = 0; fi < (int)plan->nfreevars; fi++) {
        int slot = (int)plan->free_base + fi;
        _PyJitRef cv = _PyMethodJit_BeLoadFieldCached(
            be, closure_ptr, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, (int64_t)fi);
        if (owned) {
            cv = _PyMethodJit_BeDup(be, cv);
        }
        _PyMethodInline_WriteVSlot(ic, be, slot, cv);
        slot_filled[slot] = 1;
    }
    if (owned || plan->has_branches) {
        int cfirst = (int)plan->exec->const_first;
        int cend = cfirst + (int)plan->exec->nconst;
        for (int s = 0; s < (int)plan->nslots; s++) {
            if (slot_filled[s] || (s >= cfirst && s < cend)) {
                continue;
            }
            if (ic->vslot_tpl[s] >= 0) {
                if (zero_w == _PyJIT_NO_REF) {
                    zero_w = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
                }
                _PyMethodJit_BeStoreTpl(be, (uint16_t)ic->vslot_tpl[s], zero_w);
            }
        }
    }
}

/* Retire any distinct scratch slots among {coro_slot, send_rcv_slot..+2} that
 * were not already taken as fn_slot / call operands. */
static void
inl_retire_sync_coro_scratch_slots(MJInlineCtx *ic, MJInlineCtx *outer_ic,
                                   MJBlockEmit *be, const _PyIRWord *head,
                                   int fn_slot, int fn_local)
{
    const MJInlinePlan *plan = ic->plan;
    if (!plan->is_sync_coro) {
        return;
    }
    int cands[4] = {
        (int)plan->sync_coro_slot,
        (int)plan->sync_coro_send_rcv_slot,
        (int)plan->sync_coro_send_rcv_slot + 1,
        (int)plan->sync_coro_send_rcv_slot + 2,
    };
    int nops = _PyIR_CallSlotOperands(head[0]);
    _PyJitRef zero_w = _PyJIT_NO_REF;
    _PyJitRef to_close[4];
    int nc = 0;
    int seen[4];
    int nseen = 0;
    for (int ci = 0; ci < 4; ci++) {
        int sl = cands[ci];
        if (!fn_local && sl == fn_slot) {
            continue;
        }
        int taken = 0;
        for (int oi = 0; oi < nops; oi++) {
            if (!_PyIR_CallOperandIsLocal(head, oi) &&
                _PyIR_CallOperand(head, oi) == sl) {
                taken = 1;
                break;
            }
        }
        if (taken) {
            continue;
        }
        int dup = 0;
        for (int si = 0; si < nseen; si++) {
            if (seen[si] == sl) {
                dup = 1;
                break;
            }
        }
        if (dup) {
            continue;
        }
        seen[nseen++] = sl;
        if (zero_w == _PyJIT_NO_REF) {
            zero_w = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
        }
        to_close[nc++] = inl_commit_read(outer_ic, be, sl);
        inl_commit_write(outer_ic, be, sl, zero_w);
    }
    for (int i = 0; i < nc; i++) {
        inl_commit_close(outer_ic, be, to_close[i]);
    }
}

/* ---- Callee body expander and nested calls ---- */

static int inl_expand_nested_call(MJInlineCtx *outer_ic, MJBlockEmit *be,
                                  uint32_t cw, int *out_needs_post_drain);

static int
inl_finish_commit_tail(MJInlineCtx *ic, MJBlockEmit *pbe, uint32_t call_w,
                       _PyJitRef ret_v, const _PyJitRef *extra_closes,
                       int nextra_closes, int32_t next_bid, int ret_is_owned)
{
    MJInlineCtx *outer_ic = ic->outer_ic;
    if (outer_ic != NULL) {
        const _PyIRWord *head = &outer_ic->plan->exec->words[call_w];
        int needs_drain = 1;
        if (inl_commit_call_result(ic->m, outer_ic, pbe, head,
                                   ic->plan, ic->fallback_bid,
                                   ret_v, extra_closes, nextra_closes,
                                   ret_is_owned, call_w, NULL,
                                   &needs_drain) < 0) {
            return -1;
        }
        _PyMethodCfg_SetJump(pbe->m, jit_block_id(pbe->bid),
                             jit_block_id(next_bid));
        ic->mode0_commit_done = 1;
        ic->mode0_commit_needs_drain = (uint8_t)needs_drain;
        return ic->m->failed ? -1 : 0;
    }
    return inl_emit_caller_commit(ic->m, call_w, ic->plan, pbe, ret_v,
                                  extra_closes, nextra_closes, next_bid,
                                  ret_is_owned);
}

static int
inl_emit_deque_commit_tail(MJInlineCtx *ic, MJBlockEmit *pbe,
                           uint32_t call_w, int32_t next_bid)
{
    MJMethod *m = ic->m;
    const MJInlinePlan *plan = ic->plan;
    const _PyIRWord *dw = &plan->exec->words[plan->commit_call_w];
    int fn_slot = (int)IR_B(dw[0]);
    int self_slot = _PyIR_CallOperand(dw, 0);
    _PyJitRef fn_v = _PyMethodInline_ReadVSlot(ic, pbe, fn_slot);
    _PyJitRef self_v = _PyMethodInline_ReadVSlot(ic, pbe, self_slot);
    _PyCollectionsDequeAppendInfo dq;
    if (!_PyCollections_GetDequeAppendInfo(_PyInterpreterState_GET(), &dq) ||
        dq.deque_type_version == 0) {
        m->failed = 1;
        return -1;
    }

    if (plan->commit_kind == 1) {
        if (dq.append_descr_word == 0) {
            m->failed = 1;
            return -1;
        }
        _PyJitRef item_v = _PyMethodInline_ReadVSlot(ic, pbe, _PyIR_CallOperand(dw, 1));
        _PyJitRef fn_ok = _PyMethodJit_BeEmitBinop(
            pbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            fn_v, _PyMethodJit_BeConst(pbe, _PyJIT_REP_WORD, (int64_t)dq.append_descr_word));
        if (_PyMethodJit_BeEmitGuard(pbe, fn_ok, ic->fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef self_pres = _PyMethodJit_BeEmitUnary(
            pbe, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, self_v);
        if (_PyMethodJit_BeEmitGuard(pbe, self_pres, ic->fallback_bid) < 0) {
            return -1;
        }
        dq.reserve_right = NULL;
        MJIntrinsicSinkCtx sctx = {pbe, ic->fallback_bid};
        _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
        _PyJitRef res = _PyJIT_NO_REF;
        if (_PyJitIntrinsic_EmitDequeAppend(&sink, &dq, self_v, item_v, &res) < 0) {
            return -1;
        }
        _PyMethodInline_WriteVSlot(ic, pbe, (int)IR_A(dw[0]), res);
        _PyJitRef ret_v = _PyMethodInline_ReadVSlot(ic, pbe, plan->commit_ret_slot);
        return inl_finish_commit_tail(ic, pbe, call_w, ret_v, NULL, 0, next_bid, 0);
    }

    /* commit_kind == 2: strictly deque.popleft or deque.pop (atomic, no
     * Python callbacks or finalizers) guarded by exact descriptor identity,
     * exact deque type version, and VarObject.size > 0 so an empty deque bails
     * cleanly before mutating and preserves full tracebacks. */
    if (dq.popleft_descr_word == 0 && dq.pop_descr_word == 0) {
        m->failed = 1;
        return -1;
    }
    _PyJitRef fn_ok;
    if (dq.popleft_descr_word != 0 && dq.pop_descr_word != 0) {
        _PyJitRef is_popleft = _PyMethodJit_BeEmitBinop(
            pbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            fn_v, _PyMethodJit_BeConst(pbe, _PyJIT_REP_WORD,
                                       (int64_t)dq.popleft_descr_word));
        _PyJitRef is_pop = _PyMethodJit_BeEmitBinop(
            pbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            fn_v, _PyMethodJit_BeConst(pbe, _PyJIT_REP_WORD,
                                       (int64_t)dq.pop_descr_word));
        fn_ok = _PyMethodJit_BeEmitBinop(
            pbe, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, is_popleft, is_pop);
    }
    else {
        uintptr_t target_w = dq.popleft_descr_word != 0
            ? dq.popleft_descr_word : dq.pop_descr_word;
        fn_ok = _PyMethodJit_BeEmitBinop(
            pbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            fn_v, _PyMethodJit_BeConst(pbe, _PyJIT_REP_WORD, (int64_t)target_w));
    }
    if (_PyMethodJit_BeEmitGuard(pbe, fn_ok, ic->fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef self_o;
    if (_PyMethodInline_GuardAsObject(pbe, self_v, ic->fallback_bid, &self_o) < 0) {
        return -1;
    }
    _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
        pbe, self_o, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef sver = _PyMethodJit_BeLoadFieldCached(
        pbe, stp, _PyJIT_FIELD_Type_version, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(pbe, _PyJIT_OP_arith_Eq, sver,
                     _PyMethodJit_BeConst(pbe, _PyJIT_REP_I64,
                                          (int64_t)dq.deque_type_version),
                     ic->fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef sz = _PyMethodJit_BeLoadFieldCached(
        pbe, self_o, _PyJIT_FIELD_VarObject_size, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(pbe, _PyJIT_OP_arith_Lt,
                     _PyMethodJit_BeConst(pbe, _PyJIT_REP_I64, 0), sz,
                     ic->fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef fn_o = _PyMethodJit_BeEmitUnary(
        pbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, fn_v);
    _PyJitRef ml = _PyMethodJit_BeLoadFieldCached(
        pbe, fn_o, _PyJIT_FIELD_MethodDescr_method, _PyJIT_REP_PTR, -1);
    _PyJitRef meth = _PyMethodJit_BeLoadFieldCached(
        pbe, ml, _PyJIT_FIELD_MethodDef_meth, _PyJIT_REP_PTR, -1);

    int32_t ok_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t err_bid = ic->outer_ic != NULL
        ? _PyMethodInline_NewMatBlock(ic->outer_ic, call_w, call_w,
                                      ROP_POINT_Call_Failed, MJ_MAT_F_RAISE)
        : _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (ok_bid < 0 || err_bid < 0) {
        return -1;
    }
    if (ic->outer_ic == NULL) {
        _PyMethodCfg_SetExitRaise(m, jit_block_id(err_bid), call_w,
                                  ROP_POINT_Call_Failed, 0);
    }
    int16_t ok_pslot = inl_alloc_tpl(ic);
    _PyJitRef cargs[2] = { meth, self_v };
    int32_t csuccs[2] = { ok_bid, err_bid };
    int16_t cpslots[2] = { ok_pslot, -1 };
    _PyMethodCfg_SetCases(m, jit_block_id(pbe->bid), _PyJIT_OP_call_CValue0,
                          cargs, 2, _PyJIT_NO_REF, 2, 0, csuccs, cpslots, NULL);

    MJEbbState *ebb = pbe->ebb;
    inl_be_init(ic, pbe, ok_bid, MJ_FRAME_LIVE, ebb);
    if (ic->outer_ic != NULL) {
        inl_invalidate_ssa_cache(ic->outer_ic);
    }
    _PyJitRef rv = _PyMethodJit_BeLoadTpl(pbe, (uint16_t)ok_pslot, _PyJIT_REP_WORD);
    return inl_finish_commit_tail(ic, pbe, call_w, rv, NULL, 0, next_bid, 1);
}

static int
inl_emit_commit_tail(MJInlineCtx *ic, MJBlockEmit *pbe,
                     uint32_t root_call_w, int32_t root_next_bid)
{
    const MJInlinePlan *plan = ic->plan;
    assert(!plan->use_owned);
    if (plan->commit_kind != 0) {
        return inl_emit_deque_commit_tail(ic, pbe, root_call_w, root_next_bid);
    }
    MJPreparedWrite prep[MJ_INLINE_MAX_WRITES];
    _PyJitRef wr_old_pre[MJ_INLINE_MAX_WRITES];
    for (int wi = 0; wi < plan->nwrites; wi++) {
        const MJInlineWrite *wr = &plan->writes[wi];
        _PyJitRef ow = _PyMethodInline_ReadVSlot(ic, pbe, wr->obj_slot);
        _PyJitRef nv = _PyMethodInline_ReadVSlot(ic, pbe, wr->val_slot);
        _PyJitRef vpres = _PyMethodJit_BeEmitUnary(pbe, _PyJIT_OP_val_Present,
                                                   _PyJIT_REP_BOOL, nv);
        if (_PyMethodJit_BeEmitGuard(pbe, vpres, ic->fallback_bid) < 0) return -1;
        _PyJitRef sbase;
        if (wr->shape == UINT32_MAX) {
            _PyJitRef sobj;
            if (_PyMethodInline_GuardAsObject(pbe, ow, ic->fallback_bid, &sobj) < 0) {
                return -1;
            }
            _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
                pbe, sobj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
            _PyJitRef stv = _PyMethodJit_BeLoadFieldCached(
                pbe, stp, _PyJIT_FIELD_Type_version, _PyJIT_REP_I64, -1);
            _PyJitRef stv_ok = _PyMethodJit_BeEmitBinop(
                pbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                stv, _PyMethodJit_BeConst(pbe, _PyJIT_REP_I64, (int64_t)wr->type_version));
            if (_PyMethodJit_BeEmitGuard(pbe, stv_ok, ic->fallback_bid) < 0) {
                return -1;
            }
            sbase = _PyMethodJit_BeEmitBinop(
                pbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR,
                sobj, _PyMethodJit_BeConst(pbe, _PyJIT_REP_I64, (int64_t)wr->offset));
            wr_old_pre[wi] = _PyMethodJit_BeLoadAtOff(
                pbe, sbase, 0, _PyJIT_REP_WORD);
        }
        else {
            if (_PyMethodInline_EmitAttrShapeGuard(ic, pbe, ow, wr->type_version,
                                                   wr->shape, wr->offset,
                                                   &sbase, &wr_old_pre[wi]) < 0) {
                return -1;
            }
        }
        /* Mode-0 batches all stores and commits the return value before
         * closing displaced owners in the caller.  Guard every displaced old
         * value uncounted (both __dict__ and __slots__, single and multi-write)
         * so a counted owner bails out to the real callee frame before any
         * store mutates state, preserving exact __del__ timing and frame
         * visibility. */
        if (_PyMethodInline_GuardUncounted(ic, pbe, wr_old_pre[wi]) < 0) {
            return -1;
        }
        prep[wi] = (MJPreparedWrite){
            .slot_addr = sbase,
            .new_val = nv,
            .shape = wr->shape,
            .offset = wr->offset,
        };
    }
    /* When two writes can alias at runtime (e.g. a.x = Victim(); b.x = 1 with
     * a is b), write #2 displaces write #1's newly installed value rather than
     * wr_old_pre[1].  Guard distinct addresses or uncounted intermediate values
     * before emitting the first store. */
    if (mj_prepared_writes_guard_alias(pbe, prep, plan->nwrites,
                                       ic->fallback_bid) < 0)
    {
        return -1;
    }
    _PyJitRef tg_sbase = _PyJIT_NO_REF, tg_pre = _PyJIT_NO_REF;
    if (plan->trailing_get_w >= 0) {
        _PyJitRef tow = _PyMethodInline_ReadVSlot(ic, pbe, plan->trailing_obj);
        int rc = plan->trailing_is_poly
            ? _PyMethodInline_EmitAttrPolyShapeGuard(ic, pbe, tow, &plan->trailing_poly, &tg_sbase)
            : _PyMethodInline_EmitAttrShapeGuard(ic, pbe, tow, plan->trailing_tv,
                                                 plan->trailing_shape, plan->trailing_offset,
                                                 &tg_sbase, &tg_pre);
        if (rc < 0) return -1;
    }
    _PyJitRef old_to_close[MJ_INLINE_MAX_WRITES];
    mj_prepared_writes_commit(pbe, prep, plan->nwrites, old_to_close);
    if (plan->trailing_get_w >= 0) {
        _PyJitRef tv = _PyMethodJit_BeLoadAtOff(pbe, tg_sbase, 0, _PyJIT_REP_WORD);
        _PyMethodInline_WriteVSlot(ic, pbe, plan->trailing_dst, tv);
    }
    _PyJitRef ret_v = _PyMethodInline_ReadVSlot(ic, pbe, plan->commit_ret_slot);
    return inl_finish_commit_tail(ic, pbe, root_call_w, ret_v,
                                  old_to_close, plan->nwrites, root_next_bid, 0);
}

static int
inl_expand_body(MJInlineCtx *ic, MJBlockEmit *be,
                uint32_t root_call_w, int32_t root_next_bid)
{
    const MJInlinePlan *plan = ic->plan;
    MJMethod *m = ic->m;

    ic->mat_drains = NULL;
    ic->nmat_drains = 0;
    ic->mat_drains_cap = 0;
    for (uint32_t cw = 0; cw < plan->exec->nwords; cw++) {
        ic->word_bid[cw] = -1;
        ic->mat_resume_bid[cw] = -1;
        ic->mat_miss_bid[cw] = -1;
    }
    if (plan->has_loop && plan->loop_hdr_w == plan->start_w) {
        int32_t start_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        if (start_bid < 0) return -1;
        _PyMethodCfg_SetJump(m, jit_block_id(be->bid), jit_block_id(start_bid));
        ic->word_bid[plan->start_w] = start_bid;
    }
    else {
        ic->word_bid[plan->start_w] = be->bid;
    }
    for (uint32_t cw = plan->start_w + 1; cw < plan->exec->nwords; cw++) {
        if (!plan->reach[cw] || !plan->leader[cw]) continue;
        if (plan->commit_start_w >= 0 && (int32_t)cw > plan->commit_start_w) continue;
        if (plan->mat_only[cw]) {
            int32_t mb = plan->use_owned
                ? _PyMethodInline_GetMatResume(ic, cw, 0)
                : ic->fallback_bid;
            if (mb < 0) return -1;
            ic->word_bid[cw] = mb;
        }
        else {
            int32_t bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
            if (bid < 0) return -1;
            ic->word_bid[cw] = bid;
        }
    }

    MJEbbState *local_ebb = _PyJitZone_Alloc(&m->zone, sizeof(*local_ebb));
    if (local_ebb == NULL) { m->failed = 1; return -1; }

    JitLocScope body_scope = { .saved = be->loc.cur, .saved_id = be->loc.id };
    if (ic->loc_code_idx != JIT_LOC_NO_CODE) {
        be->loc.cur = (JitLocEntry){
            .parent = ic->loc_parent,
            .cw = plan->start_w,
            .aux = JIT_LOC_NO_AUX,
            .code = ic->loc_code_idx,
            .tpl = JIT_LOC_NO_TPL,
            .macro = 0,
            .kind = (uint8_t)JIT_LOC_BODY,
            .flags = 0,
        };
        be->loc.id = JIT_LOC_NONE;
    }

    for (uint32_t lw = plan->start_w; lw < plan->exec->nwords; lw++) {
        if (!plan->reach[lw] || !plan->leader[lw] || plan->mat_only[lw] ||
            (plan->commit_start_w >= 0 && (int32_t)lw > plan->commit_start_w)) {
            continue;
        }
        MJBlockEmit cur_be;
        MJBlockEmit *pbe;
        if (lw == plan->start_w && ic->word_bid[lw] == be->bid) {
            pbe = be;
        }
        else {
            inl_be_init_cw(ic, &cur_be, ic->word_bid[lw], lw,
                           MJ_FRAME_LIVE, local_ebb);
            pbe = &cur_be;
            inl_invalidate_ssa_cache(ic);
        }

        uint32_t cw = lw;
        while (cw < plan->exec->nwords && !m->failed) {
            ic->loc_cur_cw = cw;
            _PyJitLoc_SetWord(&pbe->loc, cw);
            if (plan->mat_only[cw]) {
                _PyMethodCfg_SetJump(m, jit_block_id(pbe->bid),
                                     jit_block_id(ic->word_bid[cw]));
                break;
            }
            if (plan->commit_start_w >= 0 && (int32_t)cw == plan->commit_start_w) {
                if (inl_emit_commit_tail(ic, pbe, root_call_w, root_next_bid) < 0) {
                    _PyJitLoc_Leave(&be->loc, body_scope);
                    return -1;
                }
                break;
            }
            if (inl_is_return_handler(plan, (int)plan->eff_handler[cw])) {
                _PyIRWord rw = plan->exec->words[cw];
                int rslot = (int)IR_A(rw);
                _PyJitRef rv = _PyMethodInline_ReadVSlot(ic, pbe, rslot);
                if (plan->use_owned) {
                    if ((rw & IR_F_LOCAL_A) != 0) {
                        rv = _PyMethodJit_BeDup(pbe, rv);
                    }
                    else {
                        _PyMethodInline_WriteVSlot(
                            ic, pbe, rslot, _PyMethodJit_BeConst(pbe, _PyJIT_REP_WORD, 0));
                    }
                }
                if (ic->merge_bid >= 0) {
                    _PyMethodJit_BeStoreTpl(pbe, (uint16_t)ic->ret_tpl_slot, rv);
                    _PyMethodCfg_SetJump(m, jit_block_id(pbe->bid),
                                         jit_block_id(ic->merge_bid));
                }
                else if (plan->use_owned) {
                    if (inl_emit_owned_return(ic, pbe, rv, root_next_bid) < 0) {
                        _PyJitLoc_Leave(&be->loc, body_scope);
                        return -1;
                    }
                }
                else if (ic->depth == 0) {
                    JitLocScope ret_sc = { .saved = pbe->loc.cur, .saved_id = pbe->loc.id };
                    _PyJitLoc_Leave(&pbe->loc, body_scope);
                    int crc = inl_emit_caller_commit(m, root_call_w, plan, pbe, rv, NULL, 0,
                                                     root_next_bid, 0);
                    _PyJitLoc_Leave(&pbe->loc, ret_sc);
                    if (crc < 0) {
                        _PyJitLoc_Leave(&be->loc, body_scope);
                        return -1;
                    }
                }
                else {
                    ic->single_ret_val = rv;
                    ic->single_ret_set = 1;
                }
                break;
            }
            if (plan->is_nested_call[cw]) {
                int32_t old_bid = pbe->bid;
                uint16_t call_tpl_mark = *ic->next_tpl_slot;
                int needs_post_drain = 1;
                if (inl_expand_nested_call(ic, pbe, cw, &needs_post_drain) < 0) {
                    _PyJitLoc_Leave(&be->loc, body_scope);
                    return -1;
                }
                *ic->next_tpl_slot = call_tpl_mark;
                if (pbe->bid != old_bid) {
                    inl_invalidate_ssa_cache(ic);
                    int dst_s = (int)plan->nested_dst_slot[cw];
                    if (dst_s < (int)plan->nslots && ic->vslot_tpl[dst_s] >= 0) {
                        ic->vslot[dst_s] = _PyMethodJit_BeLoadTpl(
                            pbe, (uint16_t)ic->vslot_tpl[dst_s], _PyJIT_REP_WORD);
                    }
                }
                uint32_t nw = plan->nested_next_w[cw] != 0
                    ? (uint32_t)plan->nested_next_w[cw]
                    : (cw + plan->wlen[cw]);
                if (plan->use_owned && needs_post_drain &&
                    _PyMethodInline_EmitDrainGuard(ic, pbe, cw, nw) < 0)
                {
                    _PyJitLoc_Leave(&be->loc, body_scope);
                    return -1;
                }
                if (plan->leader[nw]) {
                    _PyMethodCfg_SetJump(m, jit_block_id(pbe->bid),
                                         jit_block_id(ic->word_bid[nw]));
                    break;
                }
                cw = nw;
                continue;
            }
            uint16_t word_tpl_mark = *ic->next_tpl_slot;
            int32_t pre_bid = pbe->bid;
            uint32_t pre_nins = _PyJitIR_NIns(_PyMethodCfg_BlockIR(m, jit_block_id(pbe->bid)));
            uint32_t pre_nblocks = m->nblocks;
            int is_attrwrite_slot = inl_is_attrwrite_slot_handler(
                (int)plan->eff_handler[cw]);
            int32_t next_cw = is_attrwrite_slot
                ? inl_expand_attrwrite_slot(ic, pbe, cw)
                : _PyMethodInline_ExpandWord(ic, pbe, cw);
            *ic->next_tpl_slot = word_tpl_mark;
            if (next_cw == -2) {
                _PyJitLoc_Leave(&be->loc, body_scope);
                return -1;
            }
            if (plan->use_owned && !is_attrwrite_slot &&
                inl_drain_after_word(ic, pbe, cw, next_cw, pre_bid,
                                     pre_nins, pre_nblocks) < 0)
            {
                _PyJitLoc_Leave(&be->loc, body_scope);
                return -1;
            }
            if (next_cw < 0) break;
            if ((plan->use_owned || plan->has_branches) &&
                (_PyJitIR_NIns(_PyMethodCfg_BlockIR(m, jit_block_id(pbe->bid))) >= 560 ||
                 _PyMethodCfg_NumGuards(m, jit_block_id(pbe->bid)) >=
                     MJ_MAX_BLOCK_GUARDS - 24))
            {
                int32_t cont_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
                if (cont_bid < 0) {
                    _PyJitLoc_Leave(&be->loc, body_scope);
                    return -1;
                }
                _PyMethodCfg_SetJump(m, jit_block_id(pbe->bid),
                                     jit_block_id(cont_bid));
                MJEbbState *ebb = pbe->ebb;
                inl_be_init_cw(ic, pbe, cont_bid, (uint32_t)next_cw, MJ_FRAME_LIVE, ebb);
                inl_invalidate_ssa_cache(ic);
            }
            cw = (uint32_t)next_cw;
        }
    }
    _PyJitLoc_Leave(&be->loc, body_scope);
    return m->failed ? -1 : 0;
}

/* Initialize Mode-1 callable tpl slots [func, bound_method] and move owned
 * callable / bound-method refs out of outer_ic's vframe (or caller home). */
static void
inl_init_mode1_callable_slots(MJInlineCtx *ic, MJInlineCtx *outer_ic,
                              MJBlockEmit *be, int fn_slot, int fn_local,
                              _PyJitRef cfunc, int16_t bound_tpl_slot)
{
    _PyJitRef zero_w = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
    MJInlineCallKind bind_kind = inl_plan_bind_kind(ic->plan);
    if (inl_kind_keeps_caller_homes(bind_kind)) {
        _PyMethodJit_BeStoreTpl(be, (uint16_t)ic->func_tpl_slot,
                                inl_func_as_word(be, cfunc));
        _PyMethodJit_BeStoreTpl(be, (uint16_t)bound_tpl_slot, zero_w);
        ic->mat_base_flags = MJ_MAT_F_IS_INIT;
    }
    else if (bind_kind == MJ_INL_BOUND) {
        _PyMethodJit_BeStoreTpl(be, (uint16_t)ic->func_tpl_slot,
                                inl_func_as_word(be, cfunc));
        if (!fn_local) {
            _PyJitRef bm = inl_commit_read(outer_ic, be, fn_slot);
            inl_commit_write(outer_ic, be, fn_slot, zero_w);
            _PyMethodJit_BeStoreTpl(be, (uint16_t)bound_tpl_slot, bm);
            ic->mat_base_flags = MJ_MAT_F_BOUND_OWNED;
        }
        else {
            _PyMethodJit_BeStoreTpl(be, (uint16_t)bound_tpl_slot, zero_w);
        }
    }
    else {
        /* Call.Exact / Call.PyGeneral / CallKw.Plan / Call.Generic / Call.Generator */
        if (!fn_local) {
            _PyJitRef fn_own = inl_commit_read(outer_ic, be, fn_slot);
            inl_commit_write(outer_ic, be, fn_slot, zero_w);
            _PyMethodJit_BeStoreTpl(be, (uint16_t)ic->func_tpl_slot, fn_own);
            ic->mat_base_flags = MJ_MAT_F_FN_OWNED;
        }
        else {
            _PyMethodJit_BeStoreTpl(be, (uint16_t)ic->func_tpl_slot,
                                    inl_func_as_word(be, cfunc));
        }
        _PyMethodJit_BeStoreTpl(be, (uint16_t)bound_tpl_slot, zero_w);
    }
    if (ic->plan->is_sync_coro) {
        ic->mat_base_flags |= MJ_MAT_F_SYNC_CORO;
    }
    ic->callee_func = cfunc;
}

static int
inl_expand_nested_commit_tail(MJInlineCtx *outer_ic, MJInlineCtx *nic,
                              MJBlockEmit *be, uint32_t cw,
                              const _PyIRWord *head, _PyJitRef cfunc,
                              _PyJitRef receiver, _PyJitRef defs_ptr,
                              const _PyJitRef *kwdef_vals,
                              _PyJitRef closure_ptr)
{
    MJMethod *m = outer_ic->m;
    const MJInlinePlan *nested = nic->plan;
    int32_t after_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (after_bid < 0) {
        return -1;
    }
    nic->outer_ic = outer_ic;
    nic->merge_bid = -1;
    nic->ret_tpl_slot = -1;
    nic->func_tpl_slot = nested->has_branches ? inl_alloc_tpl(nic) : -1;
    if (nic->func_tpl_slot >= 0) {
        _PyMethodJit_BeStoreTpl(be, (uint16_t)nic->func_tpl_slot,
                                inl_func_as_word(be, cfunc));
    }
    nic->callee_func = cfunc;
    for (int s = 0; s < (int)nested->nslots; s++) {
        nic->vslot[s] = _PyJIT_NO_REF;
        nic->vslot_tpl[s] = nested->has_branches ? inl_alloc_tpl(nic) : -1;
    }
    inl_bind_args_and_closure(nic, outer_ic, be, head, -1, receiver,
                              _PyJIT_NO_REF, defs_ptr, kwdef_vals,
                              closure_ptr, 0);
    if (inl_expand_body(nic, be, cw, after_bid) < 0) {
        return -1;
    }
    MJEbbState *ebb = be->ebb;
    inl_be_init(outer_ic, be, after_bid, MJ_FRAME_LIVE, ebb);
    inl_invalidate_ssa_cache(outer_ic);
    return m->failed ? -1 : 0;
}

static int
inl_guard_nested_mode0_temps(MJInlineCtx *outer_ic, MJInlineCtx *nic,
                             MJBlockEmit *be, const _PyIRWord *head,
                             MJInlineCallKind call_kind, int dst_slot,
                             int fn_slot, int fn_local, int32_t nested_fb)
{
    (void)nic;
    if (!outer_ic->plan->use_owned ||
        dst_slot >= _PyCode_IRFixed(outer_ic->plan->code))
    {
        return 0;
    }
    /* Mode-0 nested callee closes consumed caller temporaries with nodrain=1
     * before writing dst_slot into outer_ic's virtual frame.  If a consumed
     * temporary can deallocate here, its __del__ would run only after
     * materialize_one_frame has already published the new dst_slot value.
     * Guard every consumed non-local slot to be uncounted or have refcount
     * strictly greater than the total number of consumed temporary slots so
     * no temporary can reach refcount 0 here while keeping live counted
     * receivers (e.g. `self` in Queue.put) on the fast path. */
    int cons_slots[16];
    int ncons = 0;
    if (inl_kind_keeps_caller_homes(call_kind)) {
        ncons = inl_kept_temp_slots(call_kind, head[0], cons_slots);
    }
    else {
        int nops = _PyIR_CallSlotOperands(head[0]);
        for (int oi = 0; oi < nops && ncons < 15; oi++) {
            if (!_PyIR_CallOperandIsLocal(head, oi)) {
                int s = _PyIR_CallOperand(head, oi);
                int dup = 0;
                for (int ci = 0; ci < ncons; ci++) {
                    if (cons_slots[ci] == s) {
                        dup = 1;
                        break;
                    }
                }
                if (!dup) {
                    cons_slots[ncons++] = s;
                }
            }
        }
        if (!fn_local) {
            int dup = 0;
            for (int ci = 0; ci < ncons; ci++) {
                if (cons_slots[ci] == fn_slot) {
                    dup = 1;
                    break;
                }
            }
            if (!dup) {
                cons_slots[ncons++] = fn_slot;
            }
        }
    }
    _PyJitRef cons_vals[16];
    for (int ci = 0; ci < ncons; ci++) {
        cons_vals[ci] = _PyMethodInline_ReadVSlot(outer_ic, be, cons_slots[ci]);
    }
    int min_rc = ncons;
    if (ncons == 2) {
        /* Common case (e.g. fn_slot + receiver `self`): when the two consumed
         * temps do not alias the same counted object, each refcount drops by
         * at most 1 so ob_refcnt == 2 (like class-owned methods) stays hot. */
        MJIntrinsicSinkCtx sctx = { .be = be, .fallback_bid = -1 };
        _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
        _PyJitRef unc0 = _PyJitEmit_IsNullOrUncounted(&sink, cons_vals[0]);
        _PyJitRef neq = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
            cons_vals[0], cons_vals[1]);
        _PyJitRef ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, unc0, neq);
        if (_PyMethodJit_BeEmitGuard(be, ok, nested_fb) < 0) {
            return -1;
        }
        min_rc = 1;
    }
    for (int ci = 0; ci < ncons; ci++) {
        if (_PyMethodInline_GuardNotDying(be, cons_vals[ci], min_rc, nested_fb) < 0) {
            return -1;
        }
    }
    return 0;
}

static void
inl_retire_nested_init_err_operands(MJInlineCtx *outer_ic, MJBlockEmit *ebe,
                                    const _PyIRWord *head, int fn_slot,
                                    _PyJitRef ezero)
{
    int nops = _PyIR_CallSlotOperands(head[0]);
    int retired[MJ_INLINE_MAX_ARGS + 2];
    int nret = 0;
    for (int oi = 0; oi < nops; oi++) {
        if (_PyIR_CallOperandIsLocal(head, oi)) continue;
        int osl = _PyIR_CallOperand(head, oi);
        if (osl == fn_slot) continue;
        int seen = 0;
        for (int ri = 0; ri < nret; ri++) {
            if (retired[ri] == osl) { seen = 1; break; }
        }
        if (seen) continue;
        retired[nret++] = osl;
        int16_t otpl = outer_ic->vslot_tpl[osl];
        if (otpl >= 0) {
            _PyJitRef ov = _PyMethodJit_BeLoadTpl(ebe, (uint16_t)otpl, _PyJIT_REP_WORD);
            _PyMethodJit_BeStoreTpl(ebe, (uint16_t)otpl, ezero);
            _PyMethodJit_BeCloseEx(ebe, ov, 1);
        }
    }
}

static int
inl_expand_nested_call(MJInlineCtx *outer_ic, MJBlockEmit *be, uint32_t cw,
                       int *out_needs_post_drain)
{
    if (out_needs_post_drain != NULL) {
        *out_needs_post_drain = 1;
    }
    const _PyCodeExec *outer_exec = outer_ic->plan->exec;
    int h = IR_HANDLER(outer_exec->words[cw]);
    int allow_nested_owned = (outer_ic->plan->use_owned && outer_ic->depth == 0 && cw <= 0xFFFFFu);
    const _PyCodeExec *anc[MJ_INLINE_MAX_DEPTH + 2];
    for (int i = 0; i <= outer_ic->depth; i++) anc[i] = outer_ic->ancestors[i];
    anc[outer_ic->depth + 1] = outer_exec;
    MJInlinePlan nested;
    if (!_PyMethodInline_AnalyzeCallee(outer_exec->words, cw, h, outer_ic->depth + 1,
                                       allow_nested_owned, anc, &nested) ||
        (nested.use_owned && !allow_nested_owned)) {
        outer_ic->m->failed = 1;
        return -1;
    }

    const _PyIRWord *head = &outer_exec->words[cw];
    uint32_t nested_wlen = (uint32_t)_PyIR_WordLength(head[0]);
    int dst_slot = (int)IR_A(head[0]);
    int fn_slot = (int)IR_B(head[0]);
    int fn_local = (head[0] & IR_F_LOCAL_B) != 0;
    int has_self = inl_call_kind_is_noncall(nested.call_kind)
        ? 0 : _PyIR_CallHasSelf(head[0]);
    _PyJitRef fn_word = _PyMethodInline_ReadVSlot(outer_ic, be, fn_slot);
    _PyJitRef self_word = (nested.call_kind == MJ_INL_BINARY)
        ? _PyMethodInline_ReadVSlot(outer_ic, be, (int)IR_C(head[0]))
        : (has_self
            ? _PyMethodInline_ReadVSlot(outer_ic, be, _PyIR_CallOperand(head, 0))
            : _PyJIT_NO_REF);

    int32_t nested_fb = outer_ic->plan->use_owned
        ? _PyMethodInline_GetMatResume(outer_ic, cw, 1)
        : outer_ic->fallback_bid;
    if (nested_fb < 0) return -1;

    _PyJitRef cfunc = _PyJIT_NO_REF, receiver = _PyJIT_NO_REF;
    _PyJitRef defs_ptr = _PyJIT_NO_REF, closure_ptr = _PyJIT_NO_REF, cls_ptr = _PyJIT_NO_REF;
    _PyJitRef kwdef_vals[16];
    if (inl_emit_entry_guards(outer_ic->m, be, &nested, fn_word, has_self, self_word,
                              nested_fb, &cfunc, &receiver,
                              &defs_ptr, kwdef_vals, &closure_ptr, &cls_ptr) < 0) {
        return -1;
    }

    MJInlineCtx nic;
    memset(&nic, 0, sizeof(nic));
    nic.m = outer_ic->m;
    nic.plan = &nested;
    nic.depth = outer_ic->depth + 1;
    nic.fallback_bid = nested_fb;
    nic.next_tpl_slot = outer_ic->next_tpl_slot;
    nic.single_ret_val = _PyJIT_NO_REF;
    nic.ancestors = anc;
    nic.loc_code_idx = _PyJitLocTable_AddCode(outer_ic->m->loctab, nested.code);
    nic.loc_parent = _PyJitLoc_Id(&be->loc);
    nic.loc_cur_cw = nested.start_w;

    if (nested.use_owned) {
        MJMethod *m = outer_ic->m;
        nic.outer_ic = outer_ic;
        nic.root_call_w = outer_ic->root_call_w;
        nic.root_ret_w = outer_ic->root_ret_w;
        nic.root_dst_slot = outer_ic->root_dst_slot;
        nic.outer_call_w = nested.is_sync_coro ? nested.sync_coro_send_w : cw;
        nic.outer_ret_w = nested.is_sync_coro ? nested.sync_coro_done_w : (cw + nested_wlen);
        nic.outer_dst_slot = nested.is_sync_coro
            ? nested.sync_coro_completed_slot : (uint16_t)dst_slot;

        /* Reserve contiguous tpl_slots after outer's vframe: [func, bound, vslot[0..nslots-1]]. */
        nic.vframe_tpl_base = *nic.next_tpl_slot;
        nic.func_tpl_slot = inl_alloc_tpl(&nic);
        int16_t bound_tpl_slot = inl_alloc_tpl(&nic);
        for (int s = 0; s < (int)nested.nslots; s++) {
            nic.vslot[s] = _PyJIT_NO_REF;
            nic.vslot_tpl[s] = inl_alloc_tpl(&nic);
        }

        _PyJitRef init_self = _PyJIT_NO_REF;
        if (nested.call_kind == MJ_INL_INIT) {
            int32_t post_alloc = _PyMethodCfg_AddBlock(m, -1, 0).v;
            int32_t err_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
            if (post_alloc < 0 || err_bid < 0) return -1;
            int16_t self_slot = inl_alloc_tpl(&nic);
            _PyMethodJit_BeStoreTpl(be, (uint16_t)nic.func_tpl_slot,
                                    inl_func_as_word(be, cfunc));
            PyTypeObject *init_tp = _PyType_LookupByVersion(nested.type_version);
            uint32_t slots_tv = (init_tp != NULL &&
                                 (init_tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) == 0)
                                    ? nested.type_version : 0;
            MJTermAllocInit spec = {
                .word = outer_ic->root_call_w,
                .slots_tv = slots_tv,
                .cls = cls_ptr,
                .result_slot = self_slot,
                .publish_ip = 0,
            };
            _PyMethodCfg_SetAllocInit(m, jit_block_id(be->bid),
                                      jit_block_id(post_alloc),
                                      jit_block_id(err_bid), &spec);

            int32_t mat_raise = _PyMethodInline_NewMatBlock(
                outer_ic, cw, cw, ROP_POINT_Call_InitFailed, MJ_MAT_F_RAISE);
            if (mat_raise < 0) return -1;
            MJBlockEmit ebe;
            inl_be_init(outer_ic, &ebe, err_bid, MJ_FRAME_LIVE, NULL);
            _PyJitRef ezero = _PyMethodJit_BeConst(&ebe, _PyJIT_REP_WORD, 0);
            inl_retire_nested_init_err_operands(outer_ic, &ebe, head, fn_slot, ezero);
            _PyMethodCfg_SetJump(m, jit_block_id(err_bid),
                                 jit_block_id(mat_raise));

            MJEbbState *ebb = be->ebb;
            inl_be_init(outer_ic, be, post_alloc, MJ_FRAME_LIVE, ebb);
            inl_invalidate_ssa_cache(outer_ic);
            init_self = _PyMethodJit_BeLoadTpl(be, (uint16_t)self_slot, _PyJIT_REP_WORD);
            _PyJitRef cfunc_raw = _PyMethodJit_BeLoadTpl(
                be, (uint16_t)nic.func_tpl_slot, _PyJIT_REP_WORD);
            _PyJitRef cfunc_w = _PyMethodJit_BeDup(be, cfunc_raw);
            _PyMethodJit_BeStoreTpl(be, (uint16_t)nic.func_tpl_slot, cfunc_w);
            cfunc = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, cfunc_w);
            if (nested.nfreevars > 0) {
                closure_ptr = _PyMethodJit_BeLoadAtOff(
                    be, cfunc, (int64_t)offsetof(PyFunctionObject, func_closure),
                    _PyJIT_REP_PTR);
            }
            _PyMethodJit_BeStoreTpl(be, (uint16_t)bound_tpl_slot,
                                    _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
            _PyJitRef old_cls = _PyMethodInline_ReadVSlot(outer_ic, be, fn_slot);
            _PyJitRef inst_dup = _PyMethodJit_BeDup(be, init_self);
            _PyMethodInline_WriteVSlot(outer_ic, be, fn_slot, inst_dup);
            _PyMethodJit_BeCloseEx(be, old_cls, 1);
            nic.mat_base_flags = MJ_MAT_F_IS_INIT | MJ_MAT_F_FN_OWNED;
            nic.callee_func = cfunc;
        }
        else {
            inl_init_mode1_callable_slots(&nic, outer_ic, be, fn_slot, fn_local,
                                          cfunc, bound_tpl_slot);
        }

        inl_bind_args_and_closure(&nic, outer_ic, be, head, fn_slot, receiver,
                                  init_self, defs_ptr, kwdef_vals,
                                  closure_ptr, 1);
        inl_retire_sync_coro_scratch_slots(&nic, outer_ic, be, head, fn_slot, fn_local);

        int32_t after_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        if (after_bid < 0) return -1;
        /* Emit each nested Mode-1 return site directly into after_bid so its
         * pre-deliver materialization targets that exact return word. */
        nic.merge_bid = -1;
        nic.ret_tpl_slot = -1;

        if (inl_expand_body(&nic, be, 0, after_bid) < 0) return -1;
        MJEbbState *ebb = be->ebb;
        inl_be_init(outer_ic, be, after_bid, MJ_FRAME_LIVE, ebb);
        inl_invalidate_ssa_cache(outer_ic);
        return m->failed ? -1 : 0;
    }

    if (inl_guard_nested_mode0_temps(outer_ic, &nic, be, head, nested.call_kind,
                                     dst_slot, fn_slot, fn_local, nested_fb) < 0) {
        return -1;
    }

    if (nested.commit_start_w >= 0) {
        if (inl_expand_nested_commit_tail(
                outer_ic, &nic, be, cw, head, cfunc, receiver,
                defs_ptr, kwdef_vals, closure_ptr) < 0)
        {
            return -1;
        }
        if (out_needs_post_drain != NULL && nic.mode0_commit_done) {
            *out_needs_post_drain = nic.mode0_commit_needs_drain;
        }
        return 0;
    }

    int need_merge = (nested.has_branches || nested.nreturns > 1);
    if (need_merge) {
        nic.merge_bid = _PyMethodCfg_AddBlock(nic.m, -1, 0).v;
        if (nic.merge_bid < 0) return -1;
        nic.ret_tpl_slot = inl_alloc_tpl(&nic);
        nic.func_tpl_slot = inl_alloc_tpl(&nic);
        _PyMethodJit_BeStoreTpl(be, (uint16_t)nic.func_tpl_slot, inl_func_as_word(be, cfunc));
    }
    else {
        nic.merge_bid = -1;
        nic.ret_tpl_slot = -1;
        nic.func_tpl_slot = -1;
    }
    nic.callee_func = cfunc;

    for (int s = 0; s < (int)nested.nslots; s++) {
        nic.vslot[s] = _PyJIT_NO_REF;
        nic.vslot_tpl[s] = need_merge ? inl_alloc_tpl(&nic) : -1;
    }
    inl_bind_args_and_closure(&nic, outer_ic, be, head, -1, receiver,
                              _PyJIT_NO_REF, defs_ptr, kwdef_vals,
                              closure_ptr, 0);
    if (inl_expand_body(&nic, be, 0, -1) < 0) return -1;

    _PyJitRef ret_v;
    if (need_merge) {
        MJEbbState *ebb = be->ebb;
        inl_be_init(outer_ic, be, nic.merge_bid, MJ_FRAME_LIVE, ebb);
        inl_invalidate_ssa_cache(outer_ic);
        ret_v = _PyMethodJit_BeLoadTpl(be, (uint16_t)nic.ret_tpl_slot, _PyJIT_REP_WORD);
    }
    else {
        if (!nic.single_ret_set) { outer_ic->m->failed = 1; return -1; }
        ret_v = nic.single_ret_val;
    }
    if (outer_ic->plan->use_owned) {
        if (inl_commit_call_result(outer_ic->m, outer_ic, be, head,
                                   &nested, nested_fb, ret_v,
                                   NULL, 0, 0, cw, NULL,
                                   out_needs_post_drain) < 0) {
            return -1;
        }
    }
    else {
        if (nested.call_kind == MJ_INL_BINARY) {
            _PyJitRef ni_w = _PyMethodJit_BeConst(
                be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_NotImplemented));
            _PyJitRef not_ni = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, ret_v, ni_w);
            if (_PyMethodJit_BeEmitGuard(be, not_ni, nested_fb) < 0) {
                return -1;
            }
        }
        if (dst_slot < (int)outer_ic->plan->nslots) {
            _PyMethodInline_WriteVSlot(outer_ic, be, dst_slot, ret_v);
        }
    }
    return outer_ic->m->failed ? -1 : 0;
}

/* ---- Emit one analyzed call arm (Mode 0 and Mode 1) ---- */

static int
inl_emit_mode0_arm(MJInlineCtx *ic, MJBlockEmit *ebb_be, uint32_t w,
                   const _PyIRWord *head, _PyJitRef cfunc, _PyJitRef receiver,
                   _PyJitRef defs_ptr, const _PyJitRef *kwdef_vals,
                   _PyJitRef closure_ptr, int32_t next_bid)
{
    MJMethod *m = ic->m;
    const MJInlinePlan *plan = ic->plan;
    int need_merge = (plan->nreturns > 1);
    ic->merge_bid = need_merge ? _PyMethodCfg_AddBlock(m, -1, 0).v : -1;
    if (need_merge && ic->merge_bid < 0) return -1;
    ic->ret_tpl_slot = need_merge ? inl_alloc_tpl(ic) : -1;
    ic->func_tpl_slot = plan->has_branches ? inl_alloc_tpl(ic) : -1;
    if (ic->func_tpl_slot >= 0) {
        _PyMethodJit_BeStoreTpl(ebb_be, (uint16_t)ic->func_tpl_slot,
                                inl_func_as_word(ebb_be, cfunc));
    }
    ic->callee_func = cfunc;
    for (int s = 0; s < (int)plan->nslots; s++) {
        ic->vslot[s] = _PyJIT_NO_REF;
        ic->vslot_tpl[s] = plan->has_branches ? inl_alloc_tpl(ic) : -1;
    }
    inl_bind_args_and_closure(ic, NULL, ebb_be, head, -1, receiver,
                              _PyJIT_NO_REF, defs_ptr, kwdef_vals,
                              closure_ptr, 0);
    if (inl_expand_body(ic, ebb_be, w, next_bid) < 0) return -1;
    if (need_merge) {
        MJEbbState *ebb = ebb_be->ebb;
        _PyMethodJit_BeInit(ebb_be, m, ic->merge_bid, w, MJ_FRAME_LIVE, ebb);
        inl_invalidate_ssa_cache(ic);
        _PyJitRef rv = _PyMethodJit_BeLoadTpl(ebb_be, (uint16_t)ic->ret_tpl_slot, _PyJIT_REP_WORD);
        if (inl_emit_caller_commit(m, w, plan, ebb_be, rv, NULL, 0, next_bid, 0) < 0) return -1;
    }
    return m->failed ? -1 : 0;
}

static int
inl_emit_mode1_arm(MJInlineCtx *ic, MJBlockEmit *ebb_be, uint32_t w,
                   const _PyIRWord *head, int fn_slot, int fn_local,
                   _PyJitRef cfunc, _PyJitRef receiver, _PyJitRef defs_ptr,
                   const _PyJitRef *kwdef_vals, _PyJitRef closure_ptr,
                   _PyJitRef cls_ptr, int32_t next_bid)
{
    MJMethod *m = ic->m;
    const MJInlinePlan *plan = ic->plan;

    /* Reserve contiguous tpl_slots: [func, bound_method, vslot[0..nslots-1]]. */
    ic->vframe_tpl_base = *ic->next_tpl_slot;
    ic->func_tpl_slot = inl_alloc_tpl(ic);
    int16_t bound_tpl_slot = inl_alloc_tpl(ic);
    for (int s = 0; s < (int)plan->nslots; s++) {
        ic->vslot[s] = _PyJIT_NO_REF;
        ic->vslot_tpl[s] = inl_alloc_tpl(ic);
    }

    _PyJitRef init_self = _PyJIT_NO_REF;
    if (plan->call_kind == MJ_INL_INIT) {
        /* Allocate instance BEFORE mutating caller homes (on OOM -> InitFailed). */
        int32_t post_alloc = _PyMethodCfg_AddBlock(m, -1, 0).v;
        int32_t err_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        if (post_alloc < 0 || err_bid < 0) return -1;
        int16_t self_slot = inl_alloc_tpl(ic);
        _PyMethodJit_BeStoreTpl(ebb_be, (uint16_t)ic->func_tpl_slot,
                                inl_func_as_word(ebb_be, cfunc));
        PyTypeObject *init_tp = _PyType_LookupByVersion(plan->type_version);
        uint32_t slots_tv = (init_tp != NULL &&
                             (init_tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) == 0)
                                ? plan->type_version : 0;
        if (slots_tv == 0) {
            _PyMethodJit_BePublishIp(ebb_be);
        }
        MJTermAllocInit spec = {
            .word = w,
            .slots_tv = slots_tv,
            .cls = cls_ptr,
            .result_slot = self_slot,
            .publish_ip = (slots_tv != 0) ? 1 : 0,
        };
        _PyMethodCfg_SetAllocInit(m, jit_block_id(ebb_be->bid),
                                  jit_block_id(post_alloc),
                                  jit_block_id(err_bid), &spec);

        _PyMethodCfg_SetExitRaise(m, jit_block_id(err_bid), w,
                                  ROP_POINT_Call_InitFailed, 0);

        MJEbbState *ebb = ebb_be->ebb;
        _PyMethodJit_BeInit(ebb_be, m, post_alloc, w,
                            (slots_tv != 0) ? MJ_FRAME_LIVE : MJ_FRAME_IP_PUBLISHED,
                            ebb);
        init_self = _PyMethodJit_BeLoadTpl(ebb_be, (uint16_t)self_slot, _PyJIT_REP_WORD);
        _PyJitRef cfunc_raw = _PyMethodJit_BeLoadTpl(ebb_be, (uint16_t)ic->func_tpl_slot, _PyJIT_REP_WORD);
        _PyJitRef cfunc_w = _PyMethodJit_BeDup(ebb_be, cfunc_raw);
        _PyMethodJit_BeStoreTpl(ebb_be, (uint16_t)ic->func_tpl_slot, cfunc_w);
        cfunc = _PyMethodJit_BeEmitUnary(ebb_be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, cfunc_w);
        if (plan->nfreevars > 0) {
            closure_ptr = _PyMethodJit_BeLoadAtOff(
                ebb_be, cfunc, (int64_t)offsetof(PyFunctionObject, func_closure),
                _PyJIT_REP_PTR);
        }
        _PyMethodJit_BeStoreTpl(ebb_be, (uint16_t)bound_tpl_slot,
                                _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_WORD, 0));
        _PyJitRef old_cls = _PyMethodJit_BeLoadHome(ebb_be, fn_slot);
        _PyJitRef inst_dup = _PyMethodJit_BeDup(ebb_be, init_self);
        _PyMethodJit_BeStoreHome(ebb_be, fn_slot, inst_dup);
        _PyMethodJit_BeCloseEx(ebb_be, old_cls, 1);
        ic->mat_base_flags = MJ_MAT_F_IS_INIT | MJ_MAT_F_FN_OWNED;
        ic->callee_func = cfunc;
    }
    else {
        inl_init_mode1_callable_slots(ic, NULL, ebb_be, fn_slot, fn_local,
                                      cfunc, bound_tpl_slot);
    }

    inl_bind_args_and_closure(ic, NULL, ebb_be, head, fn_slot, receiver, init_self,
                              defs_ptr, kwdef_vals, closure_ptr, 1);
    inl_retire_sync_coro_scratch_slots(ic, NULL, ebb_be, head, fn_slot, fn_local);
    ic->borrowing_locked = 1;

    /* For multi-return (<= 4) tuple-returning callees whose caller immediately
     * unpacks/indexes the result, skip merge_bid so each return site jumps
     * directly to next_bid and PEA can sink each AllocTuple independently. */
    int tail_dup_pea = (plan->nreturns > 1 && plan->nreturns <= 4 &&
                        plan->returns_tuple && plan->caller_unpacks);
    int need_merge = (plan->nreturns > 1 && !tail_dup_pea);
    ic->merge_bid = need_merge ? _PyMethodCfg_AddBlock(m, -1, 0).v : -1;
    if (need_merge && ic->merge_bid < 0) return -1;
    ic->ret_tpl_slot = need_merge ? inl_alloc_tpl(ic) : -1;

    if (inl_expand_body(ic, ebb_be, w, next_bid) < 0) return -1;
    if (need_merge) {
        MJEbbState *ebb = ebb_be->ebb;
        _PyMethodJit_BeInit(ebb_be, m, ic->merge_bid, w, MJ_FRAME_LIVE, ebb);
        inl_invalidate_ssa_cache(ic);
        _PyJitRef rv = _PyMethodJit_BeLoadTpl(ebb_be, (uint16_t)ic->ret_tpl_slot, _PyJIT_REP_WORD);
        if (inl_emit_owned_return(ic, ebb_be, rv, next_bid) < 0) return -1;
    }
    return m->failed ? -1 : 0;
}

static int
inl_emit_call_arm(MJMethod *m, uint32_t w, MJInlinePlan *plan,
                  MJBlockEmit *ebb_be, int32_t fallback_bid, int32_t next_bid,
                  const _PyCodeExec *const *ancestors)
{
    uint32_t call_wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
    const _PyIRWord *head = &m->words[w];
    int dst_slot = (int)IR_A(head[0]);
    int fn_slot = (int)IR_B(head[0]);
    int fn_local = (head[0] & IR_F_LOCAL_B) != 0;
    int has_self = inl_call_kind_is_noncall(plan->call_kind)
        ? 0 : _PyIR_CallHasSelf(head[0]);
    _PyJitRef fn_word = _PyMethodJit_BeLoadHome(ebb_be, fn_slot);
    _PyJitRef self_word = (plan->call_kind == MJ_INL_BINARY)
        ? _PyMethodJit_BeLoadHome(ebb_be, (int)IR_C(head[0]))
        : (has_self
            ? _PyMethodJit_BeLoadHome(ebb_be, _PyIR_CallOperand(head, 0))
            : _PyJIT_NO_REF);

    _PyJitRef cfunc = _PyJIT_NO_REF, receiver = _PyJIT_NO_REF;
    _PyJitRef defs_ptr = _PyJIT_NO_REF, closure_ptr = _PyJIT_NO_REF, cls_ptr = _PyJIT_NO_REF;
    _PyJitRef kwdef_vals[16];
    if (inl_emit_entry_guards(m, ebb_be, plan, fn_word, has_self, self_word,
                              fallback_bid, &cfunc, &receiver,
                              &defs_ptr, kwdef_vals, &closure_ptr, &cls_ptr) < 0 ||
        inl_emit_depth_and_space_guards(ebb_be, plan, fallback_bid) < 0) {
        return -1;
    }

    uint16_t next_tpl = 0;
    MJInlineCtx ic;
    memset(&ic, 0, sizeof(ic));
    ic.m = m;
    ic.plan = plan;
    ic.depth = 0;
    ic.root_call_w = plan->is_sync_coro ? plan->sync_coro_send_w : w;
    ic.root_ret_w = plan->is_sync_coro ? plan->sync_coro_done_w : (w + call_wlen);
    ic.root_dst_slot = plan->is_sync_coro
        ? plan->sync_coro_completed_slot : (uint16_t)dst_slot;
    ic.fallback_bid = fallback_bid;
    ic.next_tpl_slot = &next_tpl;
    ic.ancestors = ancestors;
    ic.single_ret_val = _PyJIT_NO_REF;
    ic.loc_code_idx = _PyJitLocTable_AddCode(m->loctab, plan->code);
    ic.loc_parent = _PyJitLoc_Id(&ebb_be->loc);
    ic.loc_cur_cw = plan->start_w;

    if (!plan->use_owned) {
        return inl_emit_mode0_arm(&ic, ebb_be, w, head, cfunc, receiver,
                                  defs_ptr, kwdef_vals, closure_ptr, next_bid);
    }
    return inl_emit_mode1_arm(&ic, ebb_be, w, head, fn_slot, fn_local,
                              cfunc, receiver, defs_ptr, kwdef_vals,
                              closure_ptr, cls_ptr, next_bid);
}

/* ---- Public entry points called from expand.c and special_calls.c ---- */

int
_PyMethodInline_IsCandidateHandler(uint16_t handler)
{
    switch (handler) {
        case ROP_HANDLER_Call_Exact:
        case ROP_HANDLER_Call_BoundExact:
        case ROP_HANDLER_Call_Init:
        case ROP_HANDLER_Call_PyGeneral:
        case ROP_HANDLER_CallKw_Plan:
        case ROP_HANDLER_Call_Generic:
        case ROP_HANDLER_Call_BoundGeneral:
        case ROP_HANDLER_Call_Generator:
        case ROP_HANDLER_Call_PlanGenerator:
        case ROP_HANDLER_CallKw_Generator:
        case ROP_HANDLER_Binary_PyMethod:
        case ROP_HANDLER_Add_PyMethod:
        case ROP_HANDLER_GetAttr_Property:
        case ROP_HANDLER_GetItem_Getitem:
            return 1;
        default:
            return 0;
    }
}

/* Estimate effective caller-budget cost of inlining `plan`, charging both
 * hot words and the expanded cold fallback template + mat_only cold stubs so
 * wide non-loop callers cannot accumulate unbounded cold-stream bloat. */
static uint32_t
inl_plan_budget_cost(const MJInlinePlan *plan, int in_loop)
{
    uint32_t cold_mat_w = 0;
    if (plan->exec != NULL) {
        uint32_t nw = plan->exec->nwords;
        if (nw > MJ_INLINE_MAX_WORDS) {
            nw = MJ_INLINE_MAX_WORDS;
        }
        for (uint32_t cw = plan->start_w; cw < nw; cw++) {
            if (plan->reach[cw] && plan->mat_only[cw]) {
                cold_mat_w += plan->wlen[cw];
            }
        }
    }
    uint32_t fallback_charge = in_loop ? 2u : 6u;
    uint32_t cold_charge = fallback_charge + ((cold_mat_w + 1u) >> 1);
    return (uint32_t)plan->hot_words + cold_charge;
}

int
_PyMethodJit_TryInlineCall(MJMethod *m, uint32_t w, int handler, MJBlockEmit *ebb_be)
{
    if (!_PyMethodInline_IsCandidateHandler((uint16_t)handler)) {
        return 0;
    }
    if (!(m->code->co_flags & CO_OPTIMIZED) ||
        m->nblocks >= MJ_INLINE_MAX_CALLER_BLKS ||
        m->inline_words_used >= MJ_INLINE_CALLER_BUDGET ||
        _PyMethodCfg_NumGuards(m, jit_block_id(ebb_be->bid)) >=
            MJ_MAX_BLOCK_GUARDS - 32)
    {
        return 0;
    }

    const _PyCodeExec *ancestors[MJ_INLINE_MAX_DEPTH + 2] = { m->exec, NULL, NULL, NULL, NULL };
    MJInlinePlan plan;
    if (!_PyMethodInline_AnalyzeCallee(m->words, w, handler, 0, 1, ancestors, &plan))
    {
        return 0;
    }
    int in_loop = (w < m->nwords && m->winfo[w].in_loop);
    uint32_t eff_cost = inl_plan_budget_cost(&plan, in_loop);
    if (m->inline_words_used + eff_cost > MJ_INLINE_CALLER_BUDGET) {
        return 0;
    }
    int high_value = (plan.call_kind == MJ_INL_INIT ||
                      plan.call_kind == MJ_INL_SYNC_CORO ||
                      (plan.returns_tuple && plan.caller_unpacks) ||
                      inl_call_kind_is_noncall(plan.call_kind));
    if (!in_loop && !high_value) {
        uint32_t nonloop_limit = MJ_INLINE_NONLOOP_MAX_HOT_WORDS;
        if (plan.exec != NULL &&
            (plan.exec->jit_unit != NULL || plan.exec->jit_heat >= 512u))
        {
            nonloop_limit = MJ_INLINE_NONLOOP_POLY_HOT_WORDS;
        }
        if (plan.hot_words > nonloop_limit ||
            m->inline_words_used + eff_cost > MJ_INLINE_NONLOOP_CALLER_BUDGET ||
            m->nblocks >= MJ_INLINE_NONLOOP_MAX_BLKS)
        {
            return 0;
        }
    }

    uint32_t call_wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
    uint32_t next_w = plan.is_sync_coro ? plan.sync_coro_done_w : (w + call_wlen);
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, next_w);
    int32_t fallback_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (next_bid < 0 || fallback_bid < 0) return -1;
    if (_PyMethodJit_ExpandTemplateWord(m, w, handler, fallback_bid, 1, -1,
                                        NULL, UINT32_MAX, NULL) < 0) {
        return -1;
    }

    if (inl_emit_call_arm(m, w, &plan, ebb_be, fallback_bid, next_bid, ancestors) < 0) {
        return -1;
    }
    m->inline_words_used += eff_cost;
    if (w < m->nwords) {
        m->winfo[w].inlined_call = 1;
    }

    JIT_LOG(_PyInterpreterState_GET(), _PyJIT_LOG_METHOD_INLINE, m->code,
            "[method-jit:inline] %C w%u -> %C (%u/%u words, owned=%u, kind=%u, branches=%u, writes=%u, depth=%u, rets=%u)\n",
            m->code, w, plan.code,
            (unsigned)plan.hot_words, plan.exec->nwords,
            (unsigned)plan.use_owned, (unsigned)plan.call_kind,
            (unsigned)plan.has_branches, (unsigned)plan.nwrites,
            (unsigned)plan.max_depth_used, (unsigned)plan.nreturns);

    return m->failed ? -1 : 1;
}

int
_PyMethodJit_TryInlineCallPoly(MJMethod *m, uint32_t w)
{
    if (!(m->code->co_flags & CO_OPTIMIZED) ||
        m->nblocks >= MJ_INLINE_MAX_CALLER_BLKS ||
        m->inline_words_used >= MJ_INLINE_CALLER_BUDGET) {
        return 0;
    }
    _PyIRWord head = m->words[w];
    uint32_t fb_idx = IR_D(head);
    if (fb_idx == IR_FB_SHARED) return 0;
    const _PyFbHeader *fh = _PyIR_FbEntry(m->words, fb_idx);
    if (fh == NULL || fh->kind != FB_CALL || fh->poly == 0) return 0;

    const _PyFbPoly *poly = _PyFb_PolyOf(_PyIR_FbBlock(m->words), fh);
    if (poly == NULL) return 0;

    const _PyCodeExec *ancestors[MJ_INLINE_MAX_DEPTH + 2] = { m->exec, NULL, NULL, NULL, NULL };
    MJInlinePlan plans[3];
    int nplans = 0;
    int total_entries = 0;
    uint32_t total_hot = 0;
    for (int i = 0; i < FB_POLY_SIZE; i++) {
        uint16_t ph = FT_ATOMIC_LOAD_UINT16_RELAXED(poly->handler[i]);
        uint32_t pver = poly->type_version[i];
        int is_init = (ph == ROP_HANDLER_Call_Init);
        uint32_t tv = is_init ? poly->aux[i] : 0;
        if ((ph != ROP_HANDLER_Call_Exact && ph != ROP_HANDLER_Call_BoundExact &&
             !is_init) || pver == 0 || (is_init && tv == 0)) {
            continue;
        }
        total_entries++;
        if (nplans < 3) {
            _PyFbCallee ce_snap = poly->payload[i].callee;
            if (_PyMethodInline_AnalyzeCalleeFromParts(
                    m->words, w, (int)ph, pver, tv, NULL, &ce_snap,
                    NULL, NULL, 0, 1, ancestors, &plans[nplans]))
            {
                total_hot += plans[nplans].hot_words;
                nplans++;
            }
        }
    }
    int in_loop = (w < m->nwords && m->winfo[w].in_loop);
    uint32_t total_cost = 0;
    for (int ai = 0; ai < nplans; ai++) {
        total_cost += inl_plan_budget_cost(&plans[ai], in_loop);
    }
    /* Inline 1-3 arm Call.PolyExact (or 4-arm when >=2 arms inline within
     * a small hot-word budget; never inline a 1-of-4 sparse poly site). */
    if (nplans == 0 ||
        (total_entries > 3 && !(total_entries <= 4 && nplans >= 2 && total_hot <= 64)) ||
        total_hot > MJ_INLINE_POLY_HOT_WORDS ||
        m->inline_words_used + total_cost > MJ_INLINE_CALLER_BUDGET) {
        return 0;
    }
    if (!in_loop &&
        (total_hot > MJ_INLINE_NONLOOP_POLY_HOT_WORDS ||
         m->inline_words_used + total_cost > MJ_INLINE_NONLOOP_CALLER_BUDGET ||
         m->nblocks >= MJ_INLINE_NONLOOP_MAX_BLKS))
    {
        return 0;
    }

    uint32_t call_wlen = (uint32_t)_PyIR_WordLength(head);
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + call_wlen);
    int32_t fallback_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (next_bid < 0 || fallback_bid < 0) return -1;
    if (_PyMethodJit_ExpandCallPolyExactAt(m, w, fallback_bid, 1) < 0) {
        return -1;
    }

    int32_t arm_bid[3];
    arm_bid[0] = m->winfo[w].entry_block;
    for (int ai = 1; ai < nplans; ai++) {
        arm_bid[ai] = _PyMethodCfg_AddBlock(m, -1, 0).v;
        if (arm_bid[ai] < 0) return -1;
    }

    MJEbbState *ebb = _PyJitZone_Alloc(&m->zone, sizeof(*ebb));
    if (ebb == NULL) { m->failed = 1; return -1; }

    for (int ai = 0; ai < nplans; ai++) {
        int32_t miss_tgt = (ai + 1 < nplans) ? arm_bid[ai + 1] : fallback_bid;
        MJBlockEmit be;
        _PyMethodJit_BeInit(&be, m, arm_bid[ai], w, MJ_FRAME_LIVE, ebb);
        if (inl_emit_call_arm(m, w, &plans[ai], &be, miss_tgt, next_bid, ancestors) < 0) {
            return -1;
        }
        JIT_LOG(_PyInterpreterState_GET(), _PyJIT_LOG_METHOD_INLINE, m->code,
                "[method-jit:inline] %C w%u (poly %d/%d) -> %C (%u/%u words, owned=%u)\n",
                m->code, w, ai + 1, nplans, plans[ai].code,
                (unsigned)plans[ai].hot_words, plans[ai].exec->nwords,
                (unsigned)plans[ai].use_owned);
    }
    m->inline_words_used += total_cost;
    if (w < m->nwords) {
        m->winfo[w].inlined_call = 1;
    }
    return m->failed ? -1 : 1;
}

#endif  /* _PY_JIT_SUPPORTED */
