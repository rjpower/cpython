/*
 * Late local optimization pass (_PyMethodPass_LateCleanup) running after RC
 * elision and slot forwarding.
 *
 * Performs bounded intra-block CSE for pure ops and immutable fields, folds
 * redundant eval-breaker guards separated only by pure instructions, and
 * propagates single-predecessor branch slot facts into successor blocks.
 */

#include "Python.h"
#include "pycore_ceval.h"           // _PY_FINALIZERS_PENDING_BIT, _PY_EVAL_LOOP_SWITCH_BIT
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "jit_simplify.h"
#include "opt.h"
#include "cfg_iter.h"

static int
mj_late_op_can_cse(const _PyJitIns *ins)
{
    uint16_t op = ins->op;
    if (ins->snap != _PyJIT_NO_SNAP || ins->own != _PyJIT_OWN_NONE ||
        ins->rep == _PyJIT_REP_NONE)
    {
        return 0;
    }
    if (op == _PyJIT_OP_core_Const) {
        return 1;
    }
    if (_PyJitOp_IsBlockPrelude(op) || _PyJitOp_IsFieldOp(op) ||
        _PyJitOp_IsRawMem(op) || _PyJitOp_IsTplSlot(op) ||
        _PyJitOp_IsRc(op))
    {
        return 0;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    return info->lowering == _PyJIT_LOWER_MACHINE &&
           info->pure && info->ncases == 1 && info->effects == 0 &&
           ins->nargs <= 2;
}

#define MJ_LATE_MAX_FIELDS 64

typedef struct {
    uint32_t k;
    uint16_t field;
    uint8_t rep;
    _PyJitRef obj;
    int64_t imm;
} MJLateField;

static int
mj_late_field_is_cseable(uint16_t field, int64_t imm)
{
    if (field >= _PyJIT_FIELD_COUNT) {
        return 0;
    }
    if (_PyMethodOpt_DomFieldIsInit(field)) {
        return 1;
    }
    if (field == _PyJIT_FIELD_List_items) {
        return imm == -1;
    }
    if (field == _PyJIT_FIELD_Object_refcnt_full ||
        field == _PyJIT_FIELD_Object_gc_bits ||
        field == _PyJIT_FIELD_Object_ob_flags)
    {
        return 0;
    }
    const _PyJitFieldInfo *f = &_PyJit_Fields[field];
    return f->shape == _PyJIT_SHAPE_SCALAR && !f->owned &&
           f->heap_class != _PyJIT_HEAP_NONE;
}

static void
mj_late_invalidate_fields(MJLateField *fields, uint32_t *nfields,
                          const _PyJitIns *ins)
{
    uint32_t n = *nfields;
    if (n == 0) {
        return;
    }
    uint16_t op = ins->op;
    if (_PyJitOp_IsTplSlot(op) || op == _PyJIT_OP_frame_MarkDeparture ||
        op == _PyJIT_OP_fb_RecordCallTarget)
    {
        return;
    }
    if (_PyJitOp_IsFieldOp(op)) {
        if (!_PyJitOp_IsStore(op) || op == _PyJIT_OP_frame_WriteSlot) {
            return;
        }
        uint32_t out = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (_PyMethodOpt_DomFieldIsInit(fields[i].field) ||
                fields[i].field != ins->field)
            {
                fields[out++] = fields[i];
            }
        }
        *nfields = out;
        return;
    }
    if (_PyJitOp_IsRawMem(op)) {
        if (!_PyJitOp_IsStore(op)) {
            return;
        }
        uint32_t out = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (_PyMethodOpt_DomFieldIsInit(fields[i].field)) {
                fields[out++] = fields[i];
            }
        }
        *nfields = out;
        return;
    }
    if (op == _PyJIT_OP_own_Close) {
        if (!_PyJitClose_MayInvokeDealloc(ins)) {
            return;
        }
        uint32_t out = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (_PyMethodOpt_DomFieldIsInit(fields[i].field)) {
                fields[out++] = fields[i];
            }
        }
        *nfields = out;
        return;
    }
    if (op == _PyJIT_OP_own_DrainFence) {
        return;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (info->pure) {
        return;
    }
    if (_PyJitOp_MayRunPython(info) ||
        (info->effects & (_PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_polls |
                          _PyJIT_EFFECT_switches_frame |
                          _PyJIT_EFFECT_releases)) != 0)
    {
        uint32_t out = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (_PyMethodOpt_DomFieldIsInit(fields[i].field)) {
                fields[out++] = fields[i];
            }
        }
        *nfields = out;
        return;
    }
    if ((info->effects & _PyJIT_EFFECT_writes) != 0) {
        uint32_t out = 0;
        for (uint32_t i = 0; i < n; i++) {
            uint16_t f = fields[i].field;
            if (_PyMethodOpt_DomFieldIsInit(f) || !_PyJitOp_WritesField(op, f)) {
                fields[out++] = fields[i];
            }
        }
        *nfields = out;
    }
}

static inline int
mj_late_same_base(JitInsSpan sp, _PyJitRef a, _PyJitRef b)
{
    if (a == b) {
        return 1;
    }
    if (a >= sp.n || b >= sp.n) {
        return 0;
    }
    uint16_t oa = sp.ins[a].op;
    uint16_t ob = sp.ins[b].op;
    return (oa == ob) &&
           (oa == _PyJIT_OP_core_Frame || oa == _PyJIT_OP_core_Thread);
}

/* Match `trace.Guard(arith.Eq(arith.And(LoadField Thread.eval_breaker, mask), 0))`
 * or unmasked `trace.Guard(arith.Eq(LoadField Thread.eval_breaker, 0))` at `k`. */
static int
mj_late_match_eb_guard(const MJMethod *m, JitBlockId bid, const _PyJitIR *ir,
                       JitInsSpan sp, uint32_t k,
                       uint64_t *out_mask, int32_t *out_tgt)
{
    const _PyJitIns *ins = &sp.ins[k];
    if (ins->op == _PyJIT_OP_own_DrainFence &&
        ins->snap != _PyJIT_NO_SNAP &&
        ins->snap < _PyMethodCfg_NumGuards(m, bid))
    {
        uint64_t mask = (uint64_t)_PY_FINALIZERS_PENDING_BIT;
        if ((ins->imm & _PyJIT_DRAIN_FENCE_SWITCH) != 0) {
            mask |= (uint64_t)_PY_EVAL_LOOP_SWITCH_BIT;
        }
        *out_mask = mask;
        *out_tgt = _PyMethodCfg_GuardTargetEx(m, bid, ins->snap).raw;
        return 1;
    }
    if (ins->op != _PyJIT_OP_core_Guard || ins->nargs != 1 ||
        ins->snap == _PyJIT_NO_SNAP || ins->snap >= _PyMethodCfg_NumGuards(m, bid))
    {
        return 0;
    }
    _PyJitRef cond = _PyJitSpan_Operands(sp, ins)[0];
    if (cond >= k || sp.ins[cond].op != _PyJIT_OP_arith_Eq) {
        return 0;
    }
    _PyJitRef lhs = _PyJIT_NO_REF;
    int64_t eq_imm = 0;
    if (!_PyMethodOpt_DomExtractCmpConst(ir, &sp.ins[cond], &lhs, &eq_imm) ||
        eq_imm != 0 || lhs >= cond)
    {
        return 0;
    }
    uint64_t mask = ~UINT64_C(0);
    _PyJitRef eb_r = lhs;
    if (sp.ins[lhs].op == _PyJIT_OP_arith_And) {
        int64_t mval = 0;
        if (!_PyMethodOpt_DomExtractCmpConst(ir, &sp.ins[lhs], &eb_r, &mval) ||
            mval == 0 || eb_r >= lhs)
        {
            return 0;
        }
        mask = (uint64_t)mval;
    }
    const _PyJitIns *ebi = &sp.ins[eb_r];
    if (ebi->op != _PyJIT_OP_thread_Load ||
        ebi->field != _PyJIT_FIELD_Thread_eval_breaker || ebi->nargs != 1)
    {
        return 0;
    }
    _PyJitRef th = _PyJitSpan_Operands(sp, ebi)[0];
    if (th >= eb_r || sp.ins[th].op != _PyJIT_OP_core_Thread) {
        return 0;
    }
    *out_mask = mask;
    *out_tgt = _PyMethodCfg_GuardTargetEx(m, bid, ins->snap).raw;
    return 1;
}

static int
mj_late_ins_kills_eb(const _PyJitIns *ins)
{
    uint16_t op = ins->op;
    if (op == _PyJIT_OP_own_Close) {
        return _PyJitClose_MayInvokeDealloc(ins);
    }
    if (op == _PyJIT_OP_own_DrainFence ||
        _PyJitOp_IsTplSlot(op) || _PyJitOp_IsBlockPrelude(op))
    {
        return 0;
    }
    if (_PyJitOp_IsFieldOp(op)) {
        return _PyJitOp_IsStore(op) &&
               ins->field == _PyJIT_FIELD_Thread_eval_breaker;
    }
    if (_PyJitOp_IsRawMem(op)) {
        return _PyJitOp_IsStore(op);
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    return _PyJitOp_MayRelease(op) ||
           _PyJitOp_MayRunPython(info) ||
           (info->effects & (_PyJIT_EFFECT_runs_python |
                             _PyJIT_EFFECT_polls |
                             _PyJIT_EFFECT_switches_frame |
                             _PyJIT_EFFECT_releases |
                             _PyJIT_EFFECT_raises)) != 0;
}

static int
mj_late_ins_pure_between_eb(const _PyJitIns *ins)
{
    if (ins->snap != _PyJIT_NO_SNAP || ins->own != _PyJIT_OWN_NONE) {
        return 0;
    }
    uint16_t op = ins->op;
    if (_PyJitOp_IsBlockPrelude(op) ||
        op == _PyJIT_OP_arith_And || op == _PyJIT_OP_arith_Eq)
    {
        return 1;
    }
    return _PyJitOp_IsFieldOp(op) && !_PyJitOp_IsStore(op) &&
           ins->field == _PyJIT_FIELD_Thread_eval_breaker;
}

/* Fold adjacent straight-line Thread.eval_breaker guards in `b`:
 *  - A dominating wider-or-equal mask `(eb & M1) == 0` subsumes a later
 *    `(eb & M2) == 0` with `(M2 & ~M1) == 0` when no intervening op can
 *    release, poll, run Python, invoke dealloc, or write eval_breaker.
 *  - A narrower `(eb & M1) == 0 -> T` immediately followed (with only pure
 *    eval_breaker test ops between) by `(eb & M2) == 0 -> T` with
 *    `(M1 & ~M2) == 0` is subsumed by the wider check at the same target `T`. */
static int
mj_late_fold_eb_guards(MJMethod *m, JitBlockId bid, JitRewriter *rw)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    if (_PyMethodCfg_NumGuards(m, bid) < 2) {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(ir);
    int changed = 0;
    int32_t prev_k = -1;
    uint64_t prev_mask = 0;
    int32_t prev_tgt = -1;
    int pure_since = 0;

    for (uint32_t k = 0; k < sp.n; k++) {
        uint64_t mask = 0;
        int32_t tgt = -1;
        if (mj_late_match_eb_guard(m, bid, ir, sp, k, &mask, &tgt)) {
            if (prev_k >= 0 && (mask & ~prev_mask) == 0) {
                _PyJitRw_Erase(rw, k);
                m->stats.const_guards_folded++;
                _PyMethodCfg_OrAnnotFlags(m, bid, MJ_ANNOT_F_CONST_GUARD_FOLD);
                changed = 1;
                continue;
            }
            if (prev_k >= 0 && pure_since && tgt == prev_tgt &&
                (prev_mask & ~mask) == 0)
            {
                _PyJitRw_Erase(rw, (uint32_t)prev_k);
                m->stats.const_guards_folded++;
                _PyMethodCfg_OrAnnotFlags(m, bid, MJ_ANNOT_F_CONST_GUARD_FOLD);
                changed = 1;
            }
            prev_k = (int32_t)k;
            prev_mask = mask;
            prev_tgt = tgt;
            pure_since = 1;
            continue;
        }
        if (prev_k >= 0) {
            const _PyJitIns *ins = &sp.ins[k];
            if (mj_late_ins_kills_eb(ins)) {
                prev_k = -1;
                prev_mask = 0;
                prev_tgt = -1;
                pure_since = 0;
            }
            else if (pure_since && !mj_late_ins_pure_between_eb(ins)) {
                pure_since = 0;
            }
        }
    }
    return changed;
}

static int
mj_late_slot_stable_in_range(const _PyJitIR *ir, JitInsSpan sp, int slot,
                             uint32_t lo_incl, uint32_t hi_excl,
                             uint64_t local_mask)
{
    uint64_t bit = (slot >= 0 && slot < 64) ? (1ULL << slot) : 0ULL;
    for (uint32_t k = lo_incl; k < hi_excl; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            if (sl == slot) {
                return 0;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close) {
            if ((bit & local_mask) != 0) {
                return 0;
            }
            continue;
        }
        if (mj_ins_may_write_frame_slots(ir, ins) ||
            _PyJitOp_MayRelease(ins->op))
        {
            return 0;
        }
    }
    return 1;
}

/* Re-propagate single-predecessor branch slot facts (inline int / inline float
 * / uncounted) onto post-PEA hot blocks that were cloned after dom_opt ran so
 * codegen seeds _PyJIT_FACT_INLINE_{INT,FLOAT} and avoids integer fallback
 * dispatch on proven-float/int arms. */
static int
mj_late_propagate_branch_slot_facts(MJMethod *m, const uint8_t *reach,
                                    uint32_t reach_nb)
{
    if (m->code == NULL || reach_nb == 0) {
        return 0;
    }
    uint32_t *preds = _PyJitZone_Alloc(&m->zone, (size_t)reach_nb * sizeof(uint32_t));
    if (preds == NULL) {
        return 0;
    }
    memset(preds, 0, (size_t)reach_nb * sizeof(uint32_t));
    for (uint32_t bi = 0; bi < reach_nb; bi++) {
        if (reach != NULL && !reach[bi]) {
            continue;
        }
        MJEdgeIter eit = mj_edge_iter_init(m, jit_block_id((int32_t)bi));
        int32_t dst;
        while (mj_edge_next(&eit, &dst, NULL)) {
            if ((uint32_t)dst < reach_nb) {
                preds[dst]++;
            }
        }
    }
    int nfixed = _PyCode_IRFixed(m->code);
    uint64_t local_mask = (nfixed >= 64) ? ~0ULL
        : (nfixed <= 0 ? 0ULL : ((1ULL << nfixed) - 1ULL));

    int changed = 0;
    for (uint32_t bi = 0; bi < reach_nb; bi++) {
        JitBlockId p_id = jit_block_id((int32_t)bi);
        if ((reach != NULL && !reach[bi]) || _PyMethodCfg_IsCold(m, p_id)) {
            continue;
        }
        if (_PyMethodCfg_TermKind(m, p_id) != MJ_TERM_BRANCH) {
            continue;
        }
        JitBlockId s0 = _PyMethodCfg_Succ(m, p_id, 0);
        JitBlockId s1 = _PyMethodCfg_Succ(m, p_id, 1);
        if (!jit_block_is_valid(s0) || !jit_block_is_valid(s1) ||
            jit_block_eq(s0, s1) || (uint32_t)s0.v >= reach_nb)
        {
            continue;
        }
        if (_PyMethodCfg_IsCold(m, s0) || _PyMethodCfg_PyWord(m, s0) >= 0 ||
            preds[s0.v] != 1)
        {
            continue;
        }
        const _PyJitIR *pir = _PyMethodCfg_BlockIR(m, p_id);
        const _PyJitIR *tbir = _PyMethodCfg_BlockIR(m, s0);
        JitInsSpan psp = _PyJitIR_Span(pir);
        JitInsSpan tbsp = _PyJitIR_Span(tbir);
        int truth = 1;
        _PyJitRef cond = _PyMethodOpt_DomUnwrapBoolCond(
            pir, _PyMethodCfg_TermBranch(m, p_id)->cond, &truth);
        if (!truth || cond >= psp.n) {
            continue;
        }
        const _PyJitIns *ci = &psp.ins[cond];
        const _PyJitOpInfo *info = &_PyJit_Ops[ci->op];
        const _PyJitRef *ca = _PyJitSpan_Operands(psp, ci);
        MJBlockSlotMasks tmasks = _PyMethodCfg_SlotMasks(m, s0);
        int masks_dirty = 0;
        for (int ti = 0; ti < info->ntests; ti++) {
            uint8_t fact = info->tests[ti].fact;
            if (fact != _PyJIT_FACT_INLINE_FLOAT &&
                fact != _PyJIT_FACT_INLINE_INT)
            {
                continue;
            }
            if (info->tests[ti].arg >= ci->nargs) {
                continue;
            }
            _PyJitRef a = ca[info->tests[ti].arg];
            int sl = -1;
            if (a >= cond || !mj_is_cur_frame_slot_load(pir, &psp.ins[a], &sl) ||
                sl < 0 || sl >= MJ_DOM_MAX_SLOTS)
            {
                continue;
            }
            uint64_t bit = 1ULL << sl;
            if (!mj_late_slot_stable_in_range(pir, psp, sl, (uint32_t)a + 1,
                                              psp.n, local_mask) ||
                !mj_late_slot_stable_in_range(tbir, tbsp, sl, 0,
                                              tbsp.n, local_mask))
            {
                continue;
            }
            if (fact == _PyJIT_FACT_INLINE_FLOAT && !(tmasks.floats & bit)) {
                tmasks.floats |= bit;
                tmasks.uncounted |= bit;
                masks_dirty = 1;
                changed = 1;
            }
            else if (fact == _PyJIT_FACT_INLINE_INT && !(tmasks.ints & bit)) {
                tmasks.ints |= bit;
                tmasks.uncounted |= bit;
                masks_dirty = 1;
                changed = 1;
            }
        }
        if (masks_dirty) {
            _PyMethodCfg_SetSlotMasks(m, s0, tmasks);
        }
    }
    return changed;
}

/* Post-fwd_slots late local cleanup:
 *  1. Fold val.AsDouble(val.FloatWord/DoubleWord(x)) -> x round trips.
 *  2. Local pure-op CSE + effect-aware obj.LoadField CSE (init fields survive
 *     all ops/calls; mutable scalar fields survive non-aliasing ops per .rop
 *     write effects) + constant unification.
 *  3. Erase surviving Guard(Const != 0), duplicate Guard(%cond), and redundant
 *     adjacent Thread.eval_breaker bitmask guards, then compact guards & DCE. */
int
_PyMethodPass_LateCleanup(MJMethod *m, MJPassCtx *ctx)
{
    const MJDomTree *dt = _PyMethodAn_DomIfValid(ctx, MJ_AN_DOM_STRUCT);
    const uint8_t *reach = (dt != NULL) ? dt->reach : NULL;
    if (_PyMethodCfg_NumBlocks(m) == 0) {
        return MJ_PASS_UNCHANGED;
    }

    int any_ir = 0;
    int any_cfg = 0;
    uint8_t proven_stk[256];
    _PyJitRef cse_stk[256];

    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if ((reach != NULL && !reach[bi]) || _PyMethodCfg_IsCold(m, bid)) {
            continue;
        }
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        uint32_t nins = sp.n;
        if (nins < 2) {
            continue;
        }
        uint8_t *proven = nins <= 256 ? proven_stk : _PyJitZone_Alloc(&m->zone, nins);
        if (proven == NULL) {
            return -1;
        }
        memset(proven, 0, nins);
        memset(cse_stk, 0xFF, sizeof(cse_stk));
        JitCseTable cse = {cse_stk, 256, 0};
        MJLateField fields[MJ_LATE_MAX_FIELDS];
        uint32_t nfields = 0;
        int bchg = 0;
        int guards_chg = 0;
        JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
        if (rw == NULL) {
            return -1;
        }

        for (uint32_t k = 0; k < nins; k++) {
            const _PyJitIns *ins = &sp.ins[k];
            if (ins->op == _PyJIT_OP_core_Guard && ins->nargs == 1) {
                _PyJitRef cond = _PyJitSpan_Operands(sp, ins)[0];
                if (cond < k) {
                    const _PyJitIns *ci = &sp.ins[cond];
                    if (ci->op == _PyJIT_OP_core_Const && ci->imm != 0) {
                        _PyJitRw_Erase(rw, k);
                        m->stats.const_guards_folded++;
                        _PyMethodCfg_OrAnnotFlags(m, bid, MJ_ANNOT_F_CONST_GUARD_FOLD);
                        bchg = 1;
                        guards_chg = 1;
                        continue;
                    }
                    if (proven[cond]) {
                        _PyJitRw_Erase(rw, k);
                        bchg = 1;
                        guards_chg = 1;
                        continue;
                    }
                    proven[cond] = 1;
                }
                continue;
            }
            if (ins->op == _PyJIT_OP_val_AsDouble && ins->nargs == 1) {
                _PyJitRef w = _PyJitSpan_Operands(sp, ins)[0];
                if (w < k &&
                    (sp.ins[w].op == _PyJIT_OP_val_FloatWord ||
                     sp.ins[w].op == _PyJIT_OP_val_DoubleWord) &&
                    sp.ins[w].nargs == 1)
                {
                    _PyJitRef x = _PyJitSpan_Operands(sp, &sp.ins[w])[0];
                    if (x < w && sp.ins[x].rep == _PyJIT_REP_F64) {
                        _PyJitRw_Replace(rw, (_PyJitRef)k, x);
                        _PyJitRw_Erase(rw, k);
                        bchg = 1;
                        continue;
                    }
                }
            }
            if (_PyJitOp_IsFieldOp(ins->op) && _PyJitOp_IsLoad(ins->op) &&
                ins->nargs == 1 &&
                ins->snap == _PyJIT_NO_SNAP && ins->own == _PyJIT_OWN_NONE &&
                ins->rep != _PyJIT_REP_NONE &&
                mj_late_field_is_cseable(ins->field, ins->imm))
            {
                _PyJitRef obj = _PyJitSpan_Operands(sp, ins)[0];
                uint32_t fmatch = UINT32_MAX;
                for (uint32_t fi = 0; fi < nfields; fi++) {
                    if (fields[fi].field == ins->field &&
                        fields[fi].imm == ins->imm &&
                        fields[fi].rep == ins->rep &&
                        mj_late_same_base(sp, fields[fi].obj, obj))
                    {
                        fmatch = fields[fi].k;
                        break;
                    }
                }
                if (fmatch != UINT32_MAX) {
                    _PyJitRw_Replace(rw, (_PyJitRef)k, (_PyJitRef)fmatch);
                    _PyJitRw_Erase(rw, k);
                    bchg = 1;
                    continue;
                }
                if (nfields < MJ_LATE_MAX_FIELDS) {
                    fields[nfields++] = (MJLateField){
                        .k = k,
                        .field = ins->field,
                        .rep = ins->rep,
                        .obj = obj,
                        .imm = ins->imm,
                    };
                }
                continue;
            }
            if (mj_late_op_can_cse(ins)) {
                _PyJitRef *slot = _PyJitCse_Slot(&cse, &m->zone, ir, ins,
                                                 _PyJitSpan_Operands(sp, ins),
                                                 NULL, 0, _PyJIT_CSE_F_COMMUTATIVE);
                if (slot == NULL) {
                    _PyJitRw_Abort(rw);
                    return -1;
                }
                if (*slot != _PyJIT_NO_REF) {
                    _PyJitRw_Replace(rw, (_PyJitRef)k, *slot);
                    _PyJitRw_Erase(rw, k);
                    bchg = 1;
                    continue;
                }
                *slot = (_PyJitRef)k;
                cse.used++;
                continue;
            }
            mj_late_invalidate_fields(fields, &nfields, ins);
        }

        if (mj_late_fold_eb_guards(m, bid, rw)) {
            bchg = 1;
            guards_chg = 1;
        }
        if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
            return -1;
        }
        if (guards_chg) {
            uint16_t old_ng = _PyMethodCfg_NumGuards(m, bid);
            _PyMethodOpt_CompactBlockGuards(m, bid);
            if (_PyMethodCfg_NumGuards(m, bid) != old_ng) {
                any_cfg = 1;
            }
        }
        if (bchg) {
            _PyMethodOpt_DceBlock(m, bid);
            any_ir = 1;
        }
    }
    if (mj_late_propagate_branch_slot_facts(m, reach, _PyMethodCfg_NumBlocks(m))) {
        any_ir = 1;
    }
    if (!any_ir && !any_cfg) {
        return MJ_PASS_UNCHANGED;
    }
    return (any_ir ? MJ_PASS_CHANGED_IR : 0) |
           (any_cfg ? MJ_PASS_CHANGED_CFG : 0);
}

#endif  /* _PY_JIT_SUPPORTED */
