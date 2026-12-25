/*
 * Intra-block frame-slot forwarding and declarative local IR pattern
 * simplification (_PyMethodPass_ForwardSlots).
 *
 * Forwards recently stored Frame.slots values to subsequent loads within the
 * same block across pure operations, applies generated_jit_patterns.c.h
 * rewrite rules using provenance-aware constant facts, and runs
 * _PyMethodJit_MarkDeadFrameStores to drop overwritten dead stores. Does not
 * mutate the CFG, consumes cached structural reachability opportunistically,
 * and preserves structural dominator analyses (MJ_AN_DOM_STRUCT | MJ_AN_DOM_IDOM)
 * while invalidating instruction-sensitive summaries (MJ_AN_DOM_SUMMARY).
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_bitutils.h"        // _Py_bit_length()
#include "pycore_code.h"            // _PyCode_IRFixed()
#include "pycore_value.h"
#include "jit_simplify.h"           // _PyJitFacts, _PyJitFold_*, _PyJitSimplify_*

#ifdef _PY_JIT_SUPPORTED

#include "opt.h"

/* Forward intra-block Frame.slots loads past own.Close:
 *   - Temp slots (>= nfixed) survive ALL own.Close ops (Python __del__ / f_locals
 *     cannot read or mutate temp slots).
 *   - Local slots (< nfixed) survive ONLY proven-safe own.Close ops
 *     (_PyJIT_CLOSE_SAFE_DEALLOC: leaf builtin or refcnt >= 2); plain
 *     _PyJIT_CLOSE_NODRAIN may still invoke a GIL-releasing C tp_dealloc!
 *   - Never forward an owned SSA temp from a Frame.slots store into a later
 *     borrowed reload: that store already consumed the owned temp, so reusing
 *     it downstream would double-consume or use-after-close it.
 * Eliminates immediate store-then-own.Close-then-reload sequences. */
static int
mj_forward_block_frame_slots(MJMethod *m, JitBlockId bid, uint64_t lmask_lo,
                             uint64_t lmask_hi, int *has_frame_store)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t nins = sp.n;
    *has_frame_store = 0;
    if (nins < 2) {
        return 0;
    }
    JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
    if (rw == NULL) {
        m->failed = 1;
        return 0;
    }
    uint64_t known[2] = {0, 0};
    _PyJitRef sval[MJ_DEAD_STORE_SLOTS];
    int changed = 0;

    for (uint32_t k = 0; k < nins; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            *has_frame_store = 1;
            _PyJitRef val = _PyJitSpan_Operands(sp, ins)[1];
            if (val < k && sp.ins[val].rep == _PyJIT_REP_WORD &&
                !_PyMethodEffects_RefCarriesOwned(ir, val))
            {
                sval[sl] = val;
                known[sl >> 6] |= (UINT64_C(1) << (sl & 63));
            }
            else {
                known[sl >> 6] &= ~(UINT64_C(1) << (sl & 63));
            }
            continue;
        }
        if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
            uint64_t bit = UINT64_C(1) << (sl & 63);
            if ((known[sl >> 6] & bit) != 0) {
                _PyJitRef prev = sval[sl];
                if (prev < k && sp.ins[prev].rep == _PyJIT_REP_WORD &&
                    !_PyMethodEffects_RefCarriesOwned(ir, prev))
                {
                    _PyJitRw_Replace(rw, (_PyJitRef)k, prev);
                    _PyJitRw_Erase(rw, k);
                    changed = 1;
                    continue;
                }
            }
            sval[sl] = (_PyJitRef)k;
            known[sl >> 6] |= bit;
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
            _PyJitRef v = _PyJitSpan_Operands(sp, ins)[0];
            if (v < k && sp.ins[v].op == _PyJIT_OP_core_Const &&
                sp.ins[v].rep == _PyJIT_REP_WORD) {
                const void *ign = NULL;
                if (_PyMethodOpt_DomConstInsFacts(m, &sp.ins[v], &ign) &
                    _PyJIT_FACTS_UNCOUNTED) {
                    _PyJitRw_Erase(rw, k);
                    changed = 1;
                    continue;
                }
            }
            if (_PyJitClose_MayInvokeDealloc(ins)) {
                known[0] &= ~lmask_lo;
                known[1] &= ~lmask_hi;
            }
            /* Invalidate any slot whose tracked ref is the closed value. */
            for (int half = 0; half < 2; half++) {
                uint64_t mask = known[half];
                while (mask != 0) {
                    uint64_t lsb = mask & (0ULL - mask);
                    int s = (half << 6) + (_Py_bit_length(lsb) - 1);
                    if (sval[s] == v) {
                        known[half] &= ~lsb;
                    }
                    mask ^= lsb;
                }
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_frame_SlotAddr) {
            known[0] = 0;
            known[1] = 0;
            continue;
        }
        if (ins->op == _PyJIT_OP_obj_AddressAt &&
            ins->field == _PyJIT_FIELD_Frame_slots) {
            if (ins->imm >= 0 && ins->imm < MJ_DEAD_STORE_SLOTS) {
                known[ins->imm >> 6] &= ~(UINT64_C(1) << (ins->imm & 63));
            }
            else {
                known[0] = 0;
                known[1] = 0;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_frame_WriteSlot) {
            known[0] = 0;
            known[1] = 0;
            continue;
        }
        if ((known[0] | known[1]) && mj_ins_may_write_frame_slots(ir, ins)) {
            const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
            if (info->binds_args || info->dead_frame ||
                _PyJitOp_WritesField(ins->op, _PyJIT_FIELD_Frame_slots) ||
                _PyJitOp_IsRawMem(ins->op)) {
                known[0] = 0;
                known[1] = 0;
            }
            else {
                known[0] &= ~lmask_lo;
                known[1] &= ~lmask_hi;
            }
        }
    }
    if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
        m->failed = 1;
    }
    return changed;
}

static _PyJitRef
mj_ir_rw_const(void *ctx, uint8_t rep, int64_t val)
{
    _PyJitIR *nir = (_PyJitIR *)ctx;
    if (rep == _PyJIT_REP_NONE || rep == _PyJIT_REP_ANY) {
        rep = _PyJIT_REP_I64;
    }
    _PyJitIns ci = {
        .op = _PyJIT_OP_core_Const,
        .rep = rep,
        .nargs = 0,
        .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
        .imm = val,
    };
    _PyJitRef dummy = 0;
    return _PyJitIR_Emit(nir, &ci, &dummy);
}

static _PyJitRef
mj_ir_rw_emit(void *ctx, const _PyJitIns *ins, const _PyJitRef *args)
{
    return _PyJitIR_Emit((_PyJitIR *)ctx, ins, args);
}

static int
mj_rebuild_block_with_rewrite(MJMethod *m, JitBlockId bid, uint32_t target_k,
                              const _PyJitRewrite *rw, uint32_t *out_new_k)
{
    const _PyJitIR *old_ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan old_sp = _PyJitIR_Span(old_ir);
    uint32_t old_n = old_sp.n;
    if (rw->kind != _PyJIT_REWRITE_OPS || rw->nops == 0 || rw->nops > 2 ||
        rw->ops[rw->nops - 1].rep != old_sp.ins[target_k].rep)
    {
        return 0;
    }
    const JitRewriteSink check_sink = {
        .constant = mj_ir_rw_const,
        .emit = mj_ir_rw_emit,
        .ref_limit = target_k,
        .flags = _PyJIT_REWRITE_F_REF_LIMIT,
    };
    uint32_t need_ins = 0;
    if (_PyJitSimplify_ValidateRewrite(rw, &check_sink, &need_ins) != 1 ||
        old_n + need_ins >= _PyJIT_MAX_INS)
    {
        return 0;
    }
    JitRewriter *rb = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_REBUILD);
    if (rb == NULL) {
        return 0;
    }
    _PyJitIR *out_ir = _PyJitRw_OutIR(rb);
    const JitRemap *remap = _PyJitRw_Remap(rb);
    const JitRewriteSink rebuild_sink = {
        .ctx = out_ir,
        .constant = mj_ir_rw_const,
        .emit = mj_ir_rw_emit,
        .ref_map = remap->values,
        .ref_limit = target_k,
        .flags = _PyJIT_REWRITE_F_REF_LIMIT,
    };
    for (uint32_t k = 0; k < old_n; k++) {
        if (k == target_k) {
            JitLocId loc = _PyJitIR_InsLoc(old_ir, k);
            if (loc == JIT_LOC_NONE) {
                loc = mj_block_default_loc(m, bid);
            }
            _PyJitIR_SetCurLoc(out_ir, loc);
            _PyJitRef out_ref = _PyJIT_NO_REF;
            if (_PyJitSimplify_ApplyRewrite(rw, &rebuild_sink, &out_ref) != 1 ||
                _PyJitIR_Error(out_ir))
            {
                _PyJitRw_Abort(rb);
                return 0;
            }
            _PyJitRw_Alias(rb, k, out_ref);
            continue;
        }
        if (_PyJitRw_Clone(rb, k) == _PyJIT_NO_REF) {
            _PyJitRw_Abort(rb);
            return 0;
        }
    }
    _PyJitRef mapped_k = _PyJitRw_MapRef(rb, (_PyJitRef)target_k);
    if (_PyJitRw_Commit(rb) & JIT_CHANGE_ERROR) {
        return 0;
    }
    *out_new_k = mapped_k;
    return 1;
}

typedef struct {
    const MJMethod *m;
    const _PyJitIR *ir;
    JitInsSpan sp;
} MJConstFactQueryCtx;

static int
mj_const_fact_query(const void *ctx, uint8_t fact, const void *type,
                    _PyJitRef ref, int *out_from_in)
{
    (void)out_from_in;
    const MJConstFactQueryCtx *qctx = (const MJConstFactQueryCtx *)ctx;
    if (ref >= qctx->sp.n) {
        return -1;
    }
    const _PyJitIns *ins = &qctx->sp.ins[ref];
    _PyJitFactSet fs = 0;
    const void *tp = NULL;
    if (ins->op == _PyJIT_OP_core_Const && ins->rep == _PyJIT_REP_WORD) {
        fs = _PyMethodOpt_DomConstInsFacts(qctx->m, ins, &tp);
    }
    else if (ins->op == _PyJIT_OP_core_Const && ins->rep == _PyJIT_REP_F64) {
        double d;
        memcpy(&d, &ins->imm, sizeof(d));
        if (fact == _PyJIT_FACT_NOT_NAN) {
            return (d == d) ? 1 : 0;
        }
        return -1;
    }
    else {
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        int64_t ncase = _PyJitIR_Case(ins);
        for (int ei = 0; ei < info->nensures; ei++) {
            if (info->ensures[ei].ncase != ncase ||
                info->ensures[ei].subject != _PyJIT_FACT_RESULT)
            {
                continue;
            }
            const void *etp = NULL;
            fs |= _PyMethodOpt_DomFactImplies(info->ensures[ei].fact,
                                      info->ensures[ei].type, &etp);
            if (etp != NULL) {
                tp = etp;
            }
        }
    }
    if (fact == _PyJIT_FACT_EXACT) {
        if (type != NULL && tp != NULL) {
            return (tp == type) ? 1 : 0;
        }
        return -1;
    }
    if (fs & _PyJIT_FACT_BIT(fact)) {
        return 1;
    }
    const uint32_t classes =
        _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT) |
        _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT) |
        _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT) |
        _PyJIT_FACT_BIT(_PyJIT_FACT_TAGGED_INDEX);
    if ((fact == _PyJIT_FACT_INLINE_INT ||
         fact == _PyJIT_FACT_INLINE_FLOAT ||
         fact == _PyJIT_FACT_OBJECT ||
         fact == _PyJIT_FACT_TAGGED_INDEX) &&
        (fs & (classes & ~_PyJIT_FACT_BIT(fact))) != 0)
    {
        return 0;
    }
    if (fact == _PyJIT_FACT_INLINE_NUMBER &&
        (fs & (_PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT) |
               _PyJIT_FACT_BIT(_PyJIT_FACT_TAGGED_INDEX))) != 0)
    {
        return 0;
    }
    return -1;
}

typedef struct {
    JitRewriter *rw;
    uint32_t     k;
} MJFwdReplaceCtx;

static int
mj_fwd_rw_replace_ref(void *ctx, _PyJitRef ref, _PyJitRef *out_ref)
{
    const MJFwdReplaceCtx *rc = (const MJFwdReplaceCtx *)ctx;
    _PyJitRw_Replace(rc->rw, (_PyJitRef)rc->k, ref);
    _PyJitRw_Erase(rc->rw, rc->k);
    *out_ref = ref;
    return 1;
}

static int
mj_simplify_block_patterns(MJMethod *m, JitBlockId bid)
{
    _PyJitIR *ir = _PyMethodCfg_BlockIRMut(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
    if (rw == NULL) {
        m->failed = 1;
        return 0;
    }
    int changed = 0;
    int rebuilds = 0;
    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        uint16_t op = ins->op;
        if (op == _PyJIT_OP_core_Const || ins->own != _PyJIT_OWN_NONE ||
            !_PyJit_Ops[op].pure || _PyJit_Ops[op].ncases != 1)
        {
            continue;
        }
        const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
        if (ins->nargs > 0 && ins->nargs <= _PyJIT_MAX_ARGS) {
            uint64_t cv[_PyJIT_MAX_ARGS] = {0};
            int all_c = 1;
            for (int j = 0; j < ins->nargs; j++) {
                if (a[j] >= k || sp.ins[a[j]].op != _PyJIT_OP_core_Const) {
                    all_c = 0;
                    break;
                }
                cv[j] = (uint64_t)sp.ins[a[j]].imm;
            }
            int64_t out = 0;
            if (all_c && _PyJitFold_EvalPureOp(op, cv, ins->nargs, &out)) {
                uint8_t rep = ins->rep;
                _PyJitIns cins = {
                    .op = _PyJIT_OP_core_Const,
                    .rep = rep,
                    .nargs = 0,
                    .own = _PyJIT_OWN_NONE,
                    .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP,
                    .field = _PyJIT_FIELD_COUNT,
                    .imm = out,
                };
                _PyJitRw_ReplaceIns(rw, k, &cins, NULL);
                changed = 1;
                continue;
            }
        }

        if (!_PyJitSimplify_OpHasPattern(ins->op)) {
            continue;
        }
        MJConstFactQueryCtx qctx = {m, ir, sp};
        _PyJitFactQuery fq = {mj_const_fact_query, &qctx, NULL};
        _PyJitRewrite pat_rw;
        if (!_PyJitSimplify_Pattern(ir, ins, a, &fq, &pat_rw)) {
            continue;
        }
        MJFwdReplaceCtx rctx = {rw, k};
        int was_same = 0;
        _PyJitRef out_ref = _PyJIT_NO_REF;
        if (_PyJitSimplify_ApplyInPlace(ir, k, &pat_rw, mj_fwd_rw_replace_ref,
                                        &rctx, &was_same, &out_ref) == 1)
        {
            _PyMethodCfg_MarkIRDirty(m, bid);
            changed = 1;
        }
        else if (pat_rw.kind == _PyJIT_REWRITE_OPS && !was_same && rebuilds < 8) {
            if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
                m->failed = 1;
                return changed;
            }
            uint32_t new_k = k;
            if (mj_rebuild_block_with_rewrite(m, bid, k, &pat_rw, &new_k)) {
                ir = _PyMethodCfg_BlockIRMut(m, bid);
                sp = _PyJitIR_Span(ir);
                k = new_k;
                rebuilds++;
                changed = 1;
            }
            rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
            if (rw == NULL) {
                m->failed = 1;
                return changed;
            }
        }
    }
    if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
        m->failed = 1;
    }
    return changed;
}

/* Elide adjacent intra-block temp-slot WriteSlot -> LoadSlot -> WriteSlot(#0)
 * -> own.Close (Retire.Close) sequences when the temp slot (s >= nfixed) is
 * proven known-zero before the store and no guard, own.Close, raising op, or
 * frame-slot observer/writer intervenes. Transfers ownership of the stored
 * value directly into own.Close while keeping Frame.slots[s] == 0 throughout. */
static int
mj_find_writeslot_retire_close(const MJMethod *m, JitBlockId bid, uint32_t k,
                               int sl, uint32_t *out_ld, uint32_t *out_clr,
                               uint32_t *out_close)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t nins = sp.n;
    uint32_t k_ld = UINT32_MAX;
    uint32_t k_clr = UINT32_MAX;
    uint32_t k_close = UINT32_MAX;

    for (uint32_t j = k + 1; j < nins; j++) {
        const _PyJitIns *ji = &sp.ins[j];
        if (ji->snap != _PyJIT_NO_SNAP) {
            return 0;
        }
        if (ji->op == _PyJIT_OP_own_Close && ji->nargs == 1) {
            if (k_ld != UINT32_MAX && k_clr != UINT32_MAX &&
                _PyJitSpan_Operands(sp, ji)[0] == (_PyJitRef)k_ld)
            {
                k_close = j;
                break;
            }
            return 0;
        }
        int jsl = -1;
        if (mj_is_cur_frame_slot_load(ir, ji, &jsl)) {
            if (jsl == sl) {
                if (k_ld != UINT32_MAX || k_clr != UINT32_MAX) {
                    return 0;
                }
                k_ld = j;
            }
            continue;
        }
        if (mj_is_cur_frame_slot_store(ir, ji, &jsl)) {
            if (jsl != sl) {
                continue;
            }
            _PyJitRef cv = _PyJitSpan_Operands(sp, ji)[1];
            if (k_ld != UINT32_MAX && k_clr == UINT32_MAX &&
                cv < j && sp.ins[cv].op == _PyJIT_OP_core_Const &&
                sp.ins[cv].imm == 0)
            {
                k_clr = j;
                continue;
            }
            return 0;
        }
        if (mj_is_frame_slot_addr(ji) ||
            _PyJitOp_IsRawMem(ji->op) ||
            mj_ins_may_read_frame_slots(NULL, ji) ||
            mj_ins_may_write_frame_slots(ir, ji))
        {
            return 0;
        }
        const _PyJitOpInfo *jinfo = &_PyJit_Ops[ji->op];
        if (jinfo->lowering != _PyJIT_LOWER_MACHINE ||
            (jinfo->effects & ~_PyJIT_EFFECT_reads) != 0)
        {
            return 0;
        }
    }
    if (k_close == UINT32_MAX || mj_ref_used_by_term(m, bid, (_PyJitRef)k_ld)) {
        return 0;
    }
    int ld_uses = 0;
    for (uint32_t j = k_ld + 1; j < nins && ld_uses <= 1; j++) {
        JitUseIter uit;
        JitUse u;
        _PyJitUseIter_Span(&uit, sp, j);
        while (_PyJitUseIter_Next(&uit, &u)) {
            if (u.value == (_PyJitRef)k_ld) {
                ld_uses++;
            }
        }
    }
    if (ld_uses != 1) {
        return 0;
    }
    *out_ld = k_ld;
    *out_clr = k_clr;
    *out_close = k_close;
    return 1;
}

static int
mj_elide_writeslot_retire_close(MJMethod *m, JitBlockId bid, int nfixed,
                                const uint64_t kz_in[2])
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t nins = sp.n;
    if (nins < 4) {
        return 0;
    }
    JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
    if (rw == NULL) {
        m->failed = 1;
        return 0;
    }
    uint64_t kz[2] = { kz_in[0], kz_in[1] };
    int changed = 0;

    for (uint32_t k = 0; k < nins; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl) &&
            sl >= nfixed && sl < MJ_DEAD_STORE_SLOTS &&
            (kz[sl >> 6] & (UINT64_C(1) << (sl & 63))) != 0)
        {
            _PyJitRef res = _PyJitSpan_Operands(sp, ins)[1];
            uint32_t k_ld = 0, k_clr = 0, k_close = 0;
            if (res < k && sp.ins[res].rep == _PyJIT_REP_WORD &&
                mj_find_writeslot_retire_close(m, bid, k, sl, &k_ld, &k_clr, &k_close))
            {
                _PyJitIns close_ins = sp.ins[k_close];
                _PyJitRw_ReplaceIns(rw, k_close, &close_ins, &res);
                _PyJitRw_Erase(rw, k);
                _PyJitRw_Erase(rw, k_ld);
                _PyJitRw_Erase(rw, k_clr);
                m->stats.dead_stores_elided += 2;
                _PyMethodCfg_OrAnnotFlags(m, bid, MJ_ANNOT_F_DEAD_STORE_ELIDED);
                changed = 1;
                /* Slot sl remained 0; do not clear kz bit for k. */
                continue;
            }
        }
        _PyMethodOpt_KnownZeroTransferIns(ir, &sp.ins[k], nfixed, kz);
    }
    if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
        m->failed = 1;
    }
    return changed;
}

/* Quick syntactic pre-check: return 1 if block `bid` contains any temp-slot
 * WriteSlot followed by an own.Close, avoiding ComputeKnownZero on blocks
 * that cannot match mj_elide_writeslot_retire_close. */
static int
mj_block_has_temp_writeslot_close(const MJMethod *m, JitBlockId bid, int nfixed)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    int saw_temp_store = 0;
    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (!saw_temp_store) {
            int sl = -1;
            if (mj_is_cur_frame_slot_store(ir, ins, &sl) &&
                sl >= nfixed && sl < MJ_DEAD_STORE_SLOTS)
            {
                saw_temp_store = 1;
            }
        }
        else if (ins->op == _PyJIT_OP_own_Close) {
            return 1;
        }
    }
    return 0;
}

int
_PyMethodPass_ForwardSlots(MJMethod *m, MJPassCtx *ctx)
{
    const MJDomTree *dt = _PyMethodAn_DomIfValid(ctx, MJ_AN_DOM_STRUCT);
    const uint8_t *reach = (dt != NULL) ? dt->reach : NULL;
    if (m->code == NULL || _PyMethodCfg_NumBlocks(m) == 0) {
        return 0;
    }
    int nfixed = _PyCode_IRFixed(m->code);
    const _PyCodeIR *cir = _PyCode_IR(m->code);
    int nslots = (cir != NULL) ? (int)cir->nslots : 0;
    if (nslots > MJ_DEAD_STORE_SLOTS) {
        nslots = MJ_DEAD_STORE_SLOTS;
    }
    uint64_t (*kz_in)[2] = NULL;
    int kz_computed = 0;
    uint64_t lmask_lo = (nfixed >= 64) ? ~0ULL
        : (nfixed <= 0 ? 0ULL : ((UINT64_C(1) << nfixed) - 1ULL));
    uint64_t lmask_hi = (nfixed <= 64) ? 0ULL
        : (nfixed >= 128 ? ~0ULL : ((UINT64_C(1) << (nfixed - 64)) - 1ULL));
    int any = 0;
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if ((reach != NULL && !reach[bi]) || _PyMethodCfg_IsCold(m, bid)) {
            continue;
        }
        int has_frame_store = 0;
        int bchg = mj_forward_block_frame_slots(m, bid, lmask_lo, lmask_hi,
                                                &has_frame_store);
        if (has_frame_store && nfixed < nslots && reach != NULL &&
            mj_block_has_temp_writeslot_close(m, bid, nfixed))
        {
            if (!kz_computed) {
                int32_t w0_entry = (m->nwords > 0 && m->winfo[0].is_head && m->winfo[0].lowered)
                    ? m->winfo[0].entry_block : -1;
                kz_in = _PyMethodOpt_ComputeKnownZero(
                    m, reach, _PyMethodCfg_NumBlocks(m), w0_entry, dt, nfixed, nslots);
                kz_computed = 1;
            }
            if (kz_in != NULL &&
                mj_elide_writeslot_retire_close(m, bid, nfixed, kz_in[bi]))
            {
                bchg = 1;
            }
        }
        if (mj_simplify_block_patterns(m, bid)) {
            bchg = 1;
        }
        /* Erase provably dead Frame.slots stores before DCE so dead producer
         * chains (such as val.FromIntScaled re-tags) are eliminated too. */
        if (has_frame_store) {
            const _PyJitIR *bir = _PyMethodCfg_BlockIR(m, bid);
            uint8_t *skip = NULL;
            _PyMethodJit_MarkDeadFrameStores(&m->zone, bir, &skip);
            if (skip != NULL) {
                uint32_t bnins = _PyJitIR_NIns(bir);
                JitRewriter *erw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
                if (erw == NULL) {
                    return -1;
                }
                for (uint32_t k = 0; k < bnins; k++) {
                    if (skip[k]) {
                        _PyJitRw_Erase(erw, k);
                        bchg = 1;
                    }
                }
                if (_PyJitRw_Commit(erw) & JIT_CHANGE_ERROR) {
                    return -1;
                }
            }
        }
        if (bchg) {
            _PyMethodOpt_DceBlock(m, bid);
            any = 1;
        }
    }
    return any;
}

#endif  /* _PY_JIT_SUPPORTED */
