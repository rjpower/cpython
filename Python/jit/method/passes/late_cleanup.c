/*
 * Late local optimization pass (_PyMethodPass_LateCleanup) running after RC
 * elision and slot forwarding.
 *
 * Performs bounded intra-block CSE for pure ops and immutable fields, folds
 * redundant eval-breaker guards separated only by pure instructions, and
 * propagates single-predecessor branch slot facts into successor blocks.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "opt.h"

static int
mj_late_op_is_commutative(uint16_t op)
{
    switch (op) {
        case _PyJIT_OP_arith_Add:
        case _PyJIT_OP_arith_Mul:
        case _PyJIT_OP_arith_Or:
        case _PyJIT_OP_arith_Xor:
        case _PyJIT_OP_arith_SameBool:
        case _PyJIT_OP_arith_AddDoubles:
        case _PyJIT_OP_arith_MulDoubles:
            return 1;
        default:
            return 0;
    }
}

static int
mj_late_op_can_cse(const _PyJitIns *ins)
{
    uint16_t op = ins->op;
    if (ins->snap != _PyJIT_NO_SNAP || ins->own != _PyJIT_OWN_NONE ||
        ins->rep == _PyJIT_REP_NONE)
    {
        return 0;
    }
    if (op == _PyJIT_OP_trace_Const) {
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

static int
mj_late_ins_equal(const _PyJitIR *ir, const _PyJitIns *a, const _PyJitIns *b)
{
    if (a->op != b->op || a->rep != b->rep || a->nargs != b->nargs ||
        a->imm != b->imm || a->field != b->field)
    {
        return 0;
    }
    if (a->nargs == 0) {
        return 1;
    }
    const _PyJitRef *oa = _PyJitIR_Operands(ir, a);
    const _PyJitRef *ob = _PyJitIR_Operands(ir, b);
    if (a->nargs == 1) {
        return oa[0] == ob[0];
    }
    if (oa[0] == ob[0] && oa[1] == ob[1]) {
        return 1;
    }
    return mj_late_op_is_commutative(a->op) && oa[0] == ob[1] && oa[1] == ob[0];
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
        if (!_PyJitOp_IsStore(op) || ins->field == _PyJIT_FIELD_Frame_slots) {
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
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (info->pure) {
        return;
    }
    if (info->reentry >= _PyJIT_REENTRY_DRAINS ||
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
mj_late_same_base(const _PyJitIR *ir, _PyJitRef a, _PyJitRef b)
{
    if (a == b) {
        return 1;
    }
    if (a >= ir->nins || b >= ir->nins) {
        return 0;
    }
    uint16_t oa = ir->ins[a].op;
    uint16_t ob = ir->ins[b].op;
    return (oa == ob) &&
           (oa == _PyJIT_OP_trace_Frame || oa == _PyJIT_OP_trace_Thread);
}

/* Match `trace.Guard(arith.Eq(arith.And(LoadField Thread.eval_breaker, mask), 0))`
 * or unmasked `trace.Guard(arith.Eq(LoadField Thread.eval_breaker, 0))` at `k`. */
static int
mj_late_match_eb_guard(const MJBlock *b, uint32_t k,
                       uint64_t *out_mask, int32_t *out_tgt)
{
    const _PyJitIR *ir = b->ir;
    const _PyJitIns *ins = &ir->ins[k];
    if (ins->op != _PyJIT_OP_trace_Guard || ins->nargs != 1 ||
        ins->snap == _PyJIT_NO_SNAP || ins->snap >= b->nguards)
    {
        return 0;
    }
    _PyJitRef cond = _PyJitIR_Operands(ir, ins)[0];
    if (cond >= k || ir->ins[cond].op != _PyJIT_OP_arith_Eq) {
        return 0;
    }
    _PyJitRef lhs = _PyJIT_NO_REF;
    int64_t eq_imm = 0;
    if (!_PyMethodOpt_DomExtractCmpConst(ir, &ir->ins[cond], &lhs, &eq_imm) ||
        eq_imm != 0 || lhs >= cond)
    {
        return 0;
    }
    uint64_t mask = ~UINT64_C(0);
    _PyJitRef eb_r = lhs;
    if (ir->ins[lhs].op == _PyJIT_OP_arith_And) {
        int64_t mval = 0;
        if (!_PyMethodOpt_DomExtractCmpConst(ir, &ir->ins[lhs], &eb_r, &mval) ||
            mval == 0 || eb_r >= lhs)
        {
            return 0;
        }
        mask = (uint64_t)mval;
    }
    const _PyJitIns *ebi = &ir->ins[eb_r];
    if (ebi->op != _PyJIT_OP_obj_LoadField ||
        ebi->field != _PyJIT_FIELD_Thread_eval_breaker || ebi->nargs != 1)
    {
        return 0;
    }
    _PyJitRef th = _PyJitIR_Operands(ir, ebi)[0];
    if (th >= eb_r || ir->ins[th].op != _PyJIT_OP_trace_Thread) {
        return 0;
    }
    *out_mask = mask;
    *out_tgt = b->guard_targets[ins->snap];
    return 1;
}

static int
mj_late_ins_kills_eb(const _PyJitIns *ins)
{
    uint16_t op = ins->op;
    if (op == _PyJIT_OP_own_Close) {
        return _PyJitClose_MayInvokeDealloc(ins);
    }
    if (_PyJitOp_IsTplSlot(op) || _PyJitOp_IsBlockPrelude(op)) {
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
           info->reentry >= _PyJIT_REENTRY_DRAINS ||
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
mj_late_fold_eb_guards(MJMethod *m, MJBlock *b)
{
    _PyJitIR *ir = b->ir;
    if (b->nguards < 2) {
        return 0;
    }
    int changed = 0;
    int32_t prev_k = -1;
    uint64_t prev_mask = 0;
    int32_t prev_tgt = -1;
    int pure_since = 0;

    for (uint32_t k = 0; k < ir->nins; k++) {
        uint64_t mask = 0;
        int32_t tgt = -1;
        if (mj_late_match_eb_guard(b, k, &mask, &tgt)) {
            if (prev_k >= 0 && (mask & ~prev_mask) == 0) {
                mj_erase_ins(ir, k);
                m->const_guards_folded++;
                b->annot_flags |= MJ_ANNOT_F_CONST_GUARD_FOLD;
                changed = 1;
                continue;
            }
            if (prev_k >= 0 && pure_since && tgt == prev_tgt &&
                (prev_mask & ~mask) == 0)
            {
                mj_erase_ins(ir, (uint32_t)prev_k);
                m->const_guards_folded++;
                b->annot_flags |= MJ_ANNOT_F_CONST_GUARD_FOLD;
                changed = 1;
            }
            prev_k = (int32_t)k;
            prev_mask = mask;
            prev_tgt = tgt;
            pure_since = 1;
            continue;
        }
        if (prev_k >= 0) {
            const _PyJitIns *ins = &ir->ins[k];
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
mj_late_slot_stable_in_range(const _PyJitIR *ir, int slot, uint32_t lo_incl,
                             uint32_t hi_excl, uint64_t local_mask)
{
    uint64_t bit = (slot >= 0 && slot < 64) ? (1ULL << slot) : 0ULL;
    for (uint32_t k = lo_incl; k < hi_excl; k++) {
        const _PyJitIns *ins = &ir->ins[k];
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
        if (_PyMethodEffects_InsMayWriteFrameSlots(ir, ins) ||
            _PyJitOp_MayRelease(ins->op))
        {
            return 0;
        }
    }
    return 1;
}

typedef struct {
    uint32_t *preds;
    uint32_t nb;
} MJLatePredCtx;

static void
mj_late_count_pred_cb(const MJBlockEdge *edge, void *vctx)
{
    MJLatePredCtx *pc = (MJLatePredCtx *)vctx;
    if (edge->target >= 0 && (uint32_t)edge->target < pc->nb) {
        pc->preds[edge->target]++;
    }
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
    MJLatePredCtx pctx = { .preds = preds, .nb = reach_nb };
    for (uint32_t bi = 0; bi < reach_nb; bi++) {
        if (reach != NULL && !reach[bi]) {
            continue;
        }
        _PyMethodOpt_BlockForEachEdge(&m->blocks[bi], mj_late_count_pred_cb, &pctx);
    }
    int nfixed = _PyCode_IRFixed(m->code);
    uint64_t local_mask = (nfixed >= 64) ? ~0ULL
        : (nfixed <= 0 ? 0ULL : ((1ULL << nfixed) - 1ULL));

    int changed = 0;
    for (uint32_t bi = 0; bi < reach_nb; bi++) {
        if ((reach != NULL && !reach[bi]) || m->blocks[bi].is_cold) {
            continue;
        }
        const MJBlock *p = &m->blocks[bi];
        if (p->term != MJ_TERM_BRANCH ||
            p->succ[0] < 0 || p->succ[1] < 0 || p->succ[0] == p->succ[1] ||
            (uint32_t)p->succ[0] >= reach_nb)
        {
            continue;
        }
        MJBlock *tb = &m->blocks[p->succ[0]];
        if (tb->is_cold || tb->py_word >= 0 || preds[p->succ[0]] != 1) {
            continue;
        }
        const _PyJitIR *pir = p->ir;
        int truth = 1;
        _PyJitRef cond = _PyMethodOpt_DomUnwrapBoolCond(pir, p->u.branch.cond, &truth);
        if (!truth || cond >= pir->nins) {
            continue;
        }
        const _PyJitIns *ci = &pir->ins[cond];
        const _PyJitOpInfo *info = &_PyJit_Ops[ci->op];
        const _PyJitRef *ca = _PyJitIR_Operands(pir, ci);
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
            if (a >= cond || !mj_is_cur_frame_slot_load(pir, &pir->ins[a], &sl) ||
                sl < 0 || sl >= MJ_DOM_MAX_SLOTS)
            {
                continue;
            }
            uint64_t bit = 1ULL << sl;
            if (!mj_late_slot_stable_in_range(pir, sl, (uint32_t)a + 1,
                                              pir->nins, local_mask) ||
                !mj_late_slot_stable_in_range(tb->ir, sl, 0,
                                              tb->ir->nins, local_mask))
            {
                continue;
            }
            if (fact == _PyJIT_FACT_INLINE_FLOAT &&
                !(tb->always_float_slots & bit))
            {
                tb->always_float_slots |= bit;
                tb->always_uncounted_slots |= bit;
                changed = 1;
            }
            else if (fact == _PyJIT_FACT_INLINE_INT &&
                     !(tb->always_int_slots & bit))
            {
                tb->always_int_slots |= bit;
                tb->always_uncounted_slots |= bit;
                changed = 1;
            }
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
    const uint8_t *reach = (ctx->valid_an & MJ_AN_DOM) ? ctx->dt.reach : NULL;
    if (m->nblocks == 0) {
        return MJ_PASS_UNCHANGED;
    }

    int any_ir = 0;
    int any_cfg = 0;
    uint8_t proven_stk[256];
    uint32_t cse_stk[256];

    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        if ((reach != NULL && !reach[bi]) || m->blocks[bi].is_cold) {
            continue;
        }
        MJBlock *b = &m->blocks[bi];
        _PyJitIR *ir = b->ir;
        uint32_t nins = ir->nins;
        if (nins < 2) {
            continue;
        }
        uint8_t *proven = nins <= 256 ? proven_stk : _PyJitZone_Alloc(&m->zone, nins);
        uint32_t *cse_list = nins <= 256 ? cse_stk : _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(uint32_t));
        if (proven == NULL || cse_list == NULL) {
            return -1;
        }
        memset(proven, 0, nins);
        uint32_t ncse = 0;
        MJLateField fields[MJ_LATE_MAX_FIELDS];
        uint32_t nfields = 0;
        int bchg = 0;
        int guards_chg = 0;

        for (uint32_t k = 0; k < nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->op == _PyJIT_OP_trace_Guard && ins->nargs == 1) {
                _PyJitRef cond = _PyJitIR_Operands(ir, ins)[0];
                if (cond < k) {
                    const _PyJitIns *ci = &ir->ins[cond];
                    if (ci->op == _PyJIT_OP_trace_Const && ci->imm != 0) {
                        mj_erase_ins(ir, k);
                        m->const_guards_folded++;
                        b->annot_flags |= MJ_ANNOT_F_CONST_GUARD_FOLD;
                        bchg = 1;
                        guards_chg = 1;
                        continue;
                    }
                    if (proven[cond]) {
                        mj_erase_ins(ir, k);
                        bchg = 1;
                        guards_chg = 1;
                        continue;
                    }
                    proven[cond] = 1;
                }
                continue;
            }
            if (ins->op == _PyJIT_OP_val_AsDouble && ins->nargs == 1) {
                _PyJitRef w = _PyJitIR_Operands(ir, ins)[0];
                if (w < k &&
                    (ir->ins[w].op == _PyJIT_OP_val_FloatWord ||
                     ir->ins[w].op == _PyJIT_OP_val_DoubleWord) &&
                    ir->ins[w].nargs == 1)
                {
                    _PyJitRef x = _PyJitIR_Operands(ir, &ir->ins[w])[0];
                    if (x < w && ir->ins[x].rep == _PyJIT_REP_F64) {
                        mj_replace_ref(b, (_PyJitRef)k, x);
                        mj_erase_ins(ir, k);
                        bchg = 1;
                        continue;
                    }
                }
            }
            if (ins->op == _PyJIT_OP_obj_LoadField && ins->nargs == 1 &&
                ins->snap == _PyJIT_NO_SNAP && ins->own == _PyJIT_OWN_NONE &&
                ins->rep != _PyJIT_REP_NONE &&
                mj_late_field_is_cseable(ins->field, ins->imm))
            {
                _PyJitRef obj = _PyJitIR_Operands(ir, ins)[0];
                uint32_t fmatch = UINT32_MAX;
                for (uint32_t fi = 0; fi < nfields; fi++) {
                    if (fields[fi].field == ins->field &&
                        fields[fi].imm == ins->imm &&
                        fields[fi].rep == ins->rep &&
                        mj_late_same_base(ir, fields[fi].obj, obj))
                    {
                        fmatch = fields[fi].k;
                        break;
                    }
                }
                if (fmatch != UINT32_MAX) {
                    mj_replace_ref(b, (_PyJitRef)k, (_PyJitRef)fmatch);
                    mj_erase_ins(ir, k);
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
                /* Skip erased tombstones (Const #0 with 0 uses will be DCE'd;
                 * don't pollute cse_list with redundant zero constants, though
                 * unifying Const #0 is harmless and fast). */
                uint32_t match = UINT32_MAX;
                uint32_t scan_start = (ncse > 64) ? (ncse - 64) : 0;
                for (uint32_t ci = scan_start; ci < ncse; ci++) {
                    uint32_t pk = cse_list[ci];
                    if (mj_late_ins_equal(ir, &ir->ins[pk], ins)) {
                        match = pk;
                        break;
                    }
                }
                if (match != UINT32_MAX) {
                    mj_replace_ref(b, (_PyJitRef)k, (_PyJitRef)match);
                    mj_erase_ins(ir, k);
                    bchg = 1;
                    continue;
                }
                cse_list[ncse++] = k;
                continue;
            }
            mj_late_invalidate_fields(fields, &nfields, ins);
        }

        if (mj_late_fold_eb_guards(m, b)) {
            bchg = 1;
            guards_chg = 1;
        }
        if (guards_chg) {
            uint16_t old_ng = b->nguards;
            _PyMethodOpt_CompactBlockGuards(b);
            if (b->nguards != old_ng) {
                any_cfg = 1;
            }
        }
        if (bchg) {
            _PyMethodOpt_DceBlock(&m->zone, b);
            any_ir = 1;
        }
    }
    if (mj_late_propagate_branch_slot_facts(m, reach, m->nblocks)) {
        any_ir = 1;
    }
    if (!any_ir && !any_cfg) {
        return MJ_PASS_UNCHANGED;
    }
    return (any_ir ? MJ_PASS_CHANGED_IR : 0) |
           (any_cfg ? MJ_PASS_CHANGED_CFG : 0);
}

#endif  /* _PY_JIT_SUPPORTED */
