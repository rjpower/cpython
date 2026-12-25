/*
 * ForIter index re-tagging elimination pass (_PyMethodPass_ForIterIdx).
 *
 * Eliminates redundant val.TagIndex re-tagging in ForIter step blocks for
 * List, Tuple, Dict, DictView, and Set loops by forwarding the tagged index
 * directly across the single-predecessor header-to-step edge. Mutates IR only,
 * consumes cached structural reachability opportunistically when available,
 * and preserves structural dominator analyses (MJ_AN_DOM_STRUCT | MJ_AN_DOM_IDOM)
 * while invalidating instruction-sensitive summaries (MJ_AN_DOM_SUMMARY).
 * Multiply-mask fusion runs separately in mask_fusion.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED

#ifdef _PY_JIT_SUPPORTED

#include "opt.h"

static int
mj_foriter_rewrite_step(MJMethod *m, JitBlockId hdr_bid, JitBlockId step_bid,
                        _PyJitRef tword_ref, uint32_t tag_k)
{
    _PyJitIR *hdr_ir = _PyMethodCfg_BlockIRMut(m, hdr_bid);
    const _PyJitIR *old_ir = _PyMethodCfg_BlockIR(m, step_bid);
    uint32_t hdr_n = _PyJitIR_NIns(hdr_ir);
    uint32_t old_n = _PyJitIR_NIns(old_ir);
    if (m->plan.max_tpl_slots >= MJ_EBB_MAX_TPL ||
        hdr_n + 1 >= _PyJIT_MAX_INS ||
        old_n + 3 >= _PyJIT_MAX_INS) {
        return 0;
    }
    uint16_t t_tagged = (uint16_t)m->plan.max_tpl_slots++;
    _PyJitIns ts = {
        .op = _PyJIT_OP_tpl_Store,
        .rep = _PyJIT_REP_NONE,
        .nargs = 1,
        .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
        .imm = (int64_t)t_tagged,
    };
    JitLocId saved_loc = _PyJitIR_CurLoc(hdr_ir);
    JitLocId tloc = _PyJitIR_InsLoc(hdr_ir, tword_ref);
    if (tloc == JIT_LOC_NONE) {
        tloc = mj_block_default_loc(m, hdr_bid);
    }
    _PyJitIR_SetCurLoc(hdr_ir, tloc);
    if (_PyJitIR_Emit(hdr_ir, &ts, &tword_ref) == _PyJIT_NO_REF ||
        _PyJitIR_Error(hdr_ir))
    {
        _PyJitIR_SetCurLoc(hdr_ir, saved_loc);
        return -1;
    }
    _PyJitIR_SetCurLoc(hdr_ir, saved_loc);
    _PyMethodCfg_MarkIRDirty(m, hdr_bid);

    JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, step_bid, JIT_RW_REBUILD);
    if (rw == NULL) {
        return -1;
    }
    for (uint32_t k = 0; k < old_n; k++) {
        if (k == tag_k) {
            JitLocId loc = _PyJitIR_InsLoc(old_ir, k);
            if (loc == JIT_LOC_NONE) {
                loc = mj_block_default_loc(m, step_bid);
            }
            _PyJitRef dummy = 0;
            _PyJitIns ld = {
                .op = _PyJIT_OP_tpl_Load,
                .rep = _PyJIT_REP_WORD,
                .nargs = 0,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .field = _PyJIT_FIELD_COUNT,
                .imm = (int64_t)t_tagged,
            };
            _PyJitRef ld_r = _PyJitRw_Emit(rw, loc, &ld, &dummy);
            _PyJitIns c1 = {
                .op = _PyJIT_OP_core_Const,
                .rep = _PyJIT_REP_I64,
                .nargs = 0,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .field = _PyJIT_FIELD_COUNT,
                .imm = 1,
            };
            _PyJitRef c1_r = _PyJitRw_Emit(rw, loc, &c1, &dummy);
            _PyJitRef add_args[2] = {ld_r, c1_r};
            _PyJitIns add_ins = {
                .op = _PyJIT_OP_arith_Add,
                .rep = _PyJIT_REP_WORD,
                .nargs = 2,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .field = _PyJIT_FIELD_COUNT,
            };
            _PyJitRef nr = _PyJitRw_Emit(rw, loc, &add_ins, add_args);
            if (nr == _PyJIT_NO_REF) {
                _PyJitRw_Abort(rw);
                return -1;
            }
            _PyJitRw_Alias(rw, k, nr);
            continue;
        }
        if (_PyJitRw_Clone(rw, k) == _PyJIT_NO_REF) {
            _PyJitRw_Abort(rw);
            return -1;
        }
    }
    if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
        return -1;
    }
    _PyMethodOpt_DceBlock(m, step_bid);
    return 1;
}

/* Check whether header branch condition `cond` proves that advancing the
 * tagged cursor `tword_r` by 1 (`TagIndex(UntagIndex(tword_r) + 1)`) cannot
 * overflow 47-bit PyValue_TagIndex:
 *   - List / Tuple: `arith.LtU(val.UntagIndex(tword_r), List.size | Tuple.size)`
 *   - Dict / DictView / Set packed cursor `(used:23 | pos:24)`:
 *     `arith.LtU(arith.And(val.UntagIndex(tword_r), 0xFFFFFF), ...)` where
 *     `pos < exp_used < 2^23` guarantees `raw + 1` stays within 47 bits and
 *     cannot carry from pos into used. */
static int
mj_foriter_match_hdr_untag(const _PyJitIR *hir, JitInsSpan hsp, _PyJitRef cond,
                           _PyJitRef *out_untag, _PyJitRef *out_tword)
{
    if (cond >= hsp.n || hsp.ins[cond].op != _PyJIT_OP_arith_LtU ||
        hsp.ins[cond].nargs != 2)
    {
        return 0;
    }
    const _PyJitRef *ca = _PyJitSpan_Operands(hsp, &hsp.ins[cond]);
    _PyJitRef lhs = ca[0], rhs = ca[1];
    if (lhs >= hsp.n || rhs >= hsp.n) {
        return 0;
    }
    _PyJitRef untag_r = _PyJIT_NO_REF;
    if (hsp.ins[lhs].op == _PyJIT_OP_val_UntagIndex &&
        hsp.ins[lhs].nargs == 1 &&
        hsp.ins[rhs].op == _PyJIT_OP_obj_LoadField &&
        (hsp.ins[rhs].field == _PyJIT_FIELD_List_size ||
         hsp.ins[rhs].field == _PyJIT_FIELD_Tuple_size))
    {
        untag_r = lhs;
    }
    else if (hsp.ins[lhs].op == _PyJIT_OP_arith_And &&
             hsp.ins[lhs].nargs == 2)
    {
        const _PyJitRef *aa = _PyJitSpan_Operands(hsp, &hsp.ins[lhs]);
        for (int s = 0; s < 2; s++) {
            _PyJitRef u = aa[s], m = aa[1 - s];
            if (u < hsp.n && m < hsp.n &&
                hsp.ins[u].op == _PyJIT_OP_val_UntagIndex &&
                hsp.ins[u].nargs == 1 &&
                hsp.ins[m].op == _PyJIT_OP_core_Const &&
                hsp.ins[m].imm == 0xFFFFFF)
            {
                untag_r = u;
                break;
            }
        }
    }
    if (untag_r == _PyJIT_NO_REF) {
        return 0;
    }
    _PyJitRef tword_r = _PyJitSpan_Operands(hsp, &hsp.ins[untag_r])[0];
    int idx_slot = -1;
    if (tword_r >= untag_r ||
        !mj_is_cur_frame_slot_load(hir, &hsp.ins[tword_r], &idx_slot))
    {
        return 0;
    }
    *out_untag = untag_r;
    *out_tword = tword_r;
    return 1;
}

typedef struct {
    uint32_t *pred_cnt;
    uint32_t  nb;
} MJForIterPredCtx;

static void
mj_foriter_pred_cb(const MJBlockEdge *edge, void *vctx)
{
    MJForIterPredCtx *pc = (MJForIterPredCtx *)vctx;
    if (edge->target >= 0 && (uint32_t)edge->target < pc->nb) {
        pc->pred_cnt[edge->target]++;
    }
}

/* Eliminate redundant val.TagIndex re-tagging in ForIter step blocks (List,
 * Tuple, Dict, DictView, Set). */
int
_PyMethodPass_ForIterIdx(MJMethod *m, MJPassCtx *ctx)
{
    const MJDomTree *dt = _PyMethodAn_DomIfValid(ctx, MJ_AN_DOM_STRUCT);
    int rc = MJ_PASS_UNCHANGED;
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    if (nb < 2 || m->plan.max_tpl_slots >= MJ_EBB_MAX_TPL || !m->exec->jit_has_loop) {
        return rc;
    }
    uint32_t pc_s[256];
    uint32_t *pred_cnt = NULL;

    for (uint32_t bi = 0; bi < nb; bi++) {
        if (dt != NULL && !dt->reach[bi]) {
            continue;
        }
        JitBlockId hdr_bid = jit_block_id((int32_t)bi);
        if (_PyMethodCfg_IsCold(m, hdr_bid) ||
            _PyMethodCfg_TermKind(m, hdr_bid) != MJ_TERM_BRANCH)
        {
            continue;
        }
        int32_t s0 = _PyMethodCfg_Succ(m, hdr_bid, 0).v;
        if (s0 < 0 || (uint32_t)s0 == bi || (uint32_t)s0 >= nb) {
            continue;
        }
        JitBlockId step_bid = jit_block_id(s0);
        if (_PyMethodCfg_IsCold(m, step_bid) ||
            _PyMethodCfg_HasBodyGate(m, step_bid) ||
            _PyMethodCfg_NumGuards(m, step_bid) != 0 ||
            _PyMethodCfg_PyWord(m, step_bid) >= 0)
        {
            continue;
        }
        const _PyJitIR *hir = _PyMethodCfg_BlockIR(m, hdr_bid);
        JitInsSpan hsp = _PyJitIR_Span(hir);
        _PyJitRef untag_r = _PyJIT_NO_REF, tword_r = _PyJIT_NO_REF;
        if (!mj_foriter_match_hdr_untag(hir, hsp,
                                        _PyMethodCfg_TermBranch(m, hdr_bid)->cond,
                                        &untag_r, &tword_r)) {
            continue;
        }
        if (pred_cnt == NULL) {
            pred_cnt = nb <= 256 ? pc_s
                : _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
            if (pred_cnt == NULL) {
                return rc;
            }
            memset(pred_cnt, 0, (size_t)nb * sizeof(uint32_t));
            MJForIterPredCtx fpc = { .pred_cnt = pred_cnt, .nb = nb };
            for (uint32_t pi = 0; pi < nb; pi++) {
                if (dt != NULL && !dt->reach[pi]) {
                    continue;
                }
                _PyMethodCfg_ForEachEdge(m, jit_block_id((int32_t)pi),
                                         mj_foriter_pred_cb, &fpc);
            }
        }
        if (pred_cnt[s0] != 1) {
            continue;
        }
        int32_t t_idx = -1;
        for (uint32_t k = (uint32_t)untag_r + 1; k < hsp.n; k++) {
            const _PyJitIns *ins = &hsp.ins[k];
            if (ins->op == _PyJIT_OP_tpl_Store && ins->nargs == 1) {
                if (_PyJitSpan_Operands(hsp, ins)[0] == untag_r) {
                    t_idx = (int32_t)ins->imm;
                }
                else if (t_idx >= 0 && ins->imm == t_idx) {
                    t_idx = -1;
                }
            }
        }
        if (t_idx < 0) {
            continue;
        }
        const _PyJitIR *sir = _PyMethodCfg_BlockIR(m, step_bid);
        JitInsSpan ssp = _PyJitIR_Span(sir);
        int32_t tld_k = -1, add_k = -1, tag_k = -1;
        for (uint32_t k = 0; k < ssp.n; k++) {
            const _PyJitIns *ins = &ssp.ins[k];
            if (tld_k < 0) {
                if (ins->op == _PyJIT_OP_tpl_Store && ins->imm == t_idx) {
                    break;
                }
                if (ins->op == _PyJIT_OP_tpl_Load && ins->imm == t_idx) {
                    tld_k = (int32_t)k;
                }
                continue;
            }
            if (add_k < 0 && ins->op == _PyJIT_OP_arith_Add && ins->nargs == 2) {
                const _PyJitRef *aa = _PyJitSpan_Operands(ssp, ins);
                if ((aa[0] == (_PyJitRef)tld_k && aa[1] < k &&
                     ssp.ins[aa[1]].op == _PyJIT_OP_core_Const &&
                     ssp.ins[aa[1]].imm == 1) ||
                    (aa[1] == (_PyJitRef)tld_k && aa[0] < k &&
                     ssp.ins[aa[0]].op == _PyJIT_OP_core_Const &&
                     ssp.ins[aa[0]].imm == 1)) {
                    add_k = (int32_t)k;
                }
                continue;
            }
            if (add_k >= 0 && ins->op == _PyJIT_OP_val_TagIndex && ins->nargs == 1 &&
                _PyJitSpan_Operands(ssp, ins)[0] == (_PyJitRef)add_k) {
                tag_k = (int32_t)k;
                break;
            }
        }
        if (tag_k < 0) {
            continue;
        }
        int r = mj_foriter_rewrite_step(m, hdr_bid, step_bid, tword_r,
                                        (uint32_t)tag_k);
        if (r < 0) {
            return -1;
        }
        if (r > 0) {
            rc |= MJ_PASS_CHANGED_IR;
        }
    }
    return rc;
}

#endif  /* _PY_JIT_SUPPORTED */
