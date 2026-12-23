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

/* Return 1 if SSA ref `r` (or a val.AsObject / val.FromObject alias of it)
 * is an owned SSA temporary whose ownership is consumed by its transfer. */
static int
mj_ref_carries_owned(const _PyJitIR *ir, _PyJitRef r)
{
    while (r < ir->nins) {
        const _PyJitIns *ins = &ir->ins[r];
        if (ins->own == _PyJIT_OWN_OWNED) {
            return 1;
        }
        if ((ins->op == _PyJIT_OP_val_AsObject ||
             ins->op == _PyJIT_OP_val_FromObject) &&
            ins->nargs == 1)
        {
            _PyJitRef next = _PyJitIR_Operands(ir, ins)[0];
            if (next >= r) {
                return 1;
            }
            r = next;
            continue;
        }
        return 0;
    }
    return 0;
}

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
mj_forward_block_frame_slots(const MJMethod *m, MJBlock *b, uint64_t lmask_lo, uint64_t lmask_hi,
                             int *has_frame_store)
{
    _PyJitIR *ir = b->ir;
    uint32_t nins = ir->nins;
    *has_frame_store = 0;
    if (nins < 2) {
        return 0;
    }
    uint64_t known[2] = {0, 0};
    _PyJitRef sval[MJ_DEAD_STORE_SLOTS];
    int changed = 0;

    for (uint32_t k = 0; k < nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            *has_frame_store = 1;
            _PyJitRef val = _PyJitIR_Operands(ir, ins)[1];
            if (val < k && ir->ins[val].rep == _PyJIT_REP_WORD &&
                !mj_ref_carries_owned(ir, val))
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
                if (prev < k && ir->ins[prev].rep == _PyJIT_REP_WORD &&
                    !mj_ref_carries_owned(ir, prev))
                {
                    mj_replace_ref(b, (_PyJitRef)k, prev);
                    mj_erase_ins(ir, k);
                    changed = 1;
                    continue;
                }
            }
            sval[sl] = (_PyJitRef)k;
            known[sl >> 6] |= bit;
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
            _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
            if (v < k && ir->ins[v].op == _PyJIT_OP_core_Const &&
                ir->ins[v].rep == _PyJIT_REP_WORD) {
                const void *ign = NULL;
                if (_PyMethodOpt_DomConstInsFacts(m, &ir->ins[v], &ign) &
                    _PyJIT_FACTS_UNCOUNTED) {
                    mj_erase_ins(ir, k);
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
        if ((known[0] | known[1]) && _PyMethodEffects_InsMayWriteFrameSlots(ir, ins)) {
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
mj_rebuild_block_with_rewrite(MJMethod *m, MJBlock *b, uint32_t target_k,
                              const _PyJitRewrite *rw, uint32_t *out_new_k)
{
    _PyJitIR *old_ir = b->ir;
    uint32_t old_n = old_ir->nins;
    if (rw->kind != _PyJIT_REWRITE_OPS || rw->nops == 0 || rw->nops > 2 ||
        rw->ops[rw->nops - 1].rep != old_ir->ins[target_k].rep)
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
    _PyJitIR *nir = _PyJitIR_New(&m->zone, 0);
    _PyJitRef *map = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(_PyJitRef));
    if (nir == NULL || map == NULL) {
        return 0;
    }
    const JitRewriteSink rebuild_sink = {
        .ctx = nir,
        .constant = mj_ir_rw_const,
        .emit = mj_ir_rw_emit,
        .ref_map = map,
        .ref_limit = target_k,
        .flags = _PyJIT_REWRITE_F_REF_LIMIT,
    };
    for (uint32_t k = 0; k < old_n; k++) {
        if (k == target_k) {
            _PyJitRef out_ref = _PyJIT_NO_REF;
            if (_PyJitSimplify_ApplyRewrite(rw, &rebuild_sink, &out_ref) != 1 ||
                nir->error)
            {
                return 0;
            }
            map[k] = out_ref;
            continue;
        }
        const _PyJitIns *ins = &old_ir->ins[k];
        const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
        _PyJitRef na[_PyJIT_MAX_ARGS];
        for (int i = 0; i < ins->nargs && i < _PyJIT_MAX_ARGS; i++) {
            na[i] = (oa[i] < old_n) ? map[oa[i]] : oa[i];
        }
        _PyJitIns copy = *ins;
        if (copy.keeper < old_n) {
            copy.keeper = map[copy.keeper];
        }
        map[k] = _PyJitIR_Emit(nir, &copy, na);
        if (map[k] == _PyJIT_NO_REF || nir->error) {
            return 0;
        }
    }
    _PyJitRef *trefs[MJ_MAX_TERM_REFS];
    int nt = mj_block_term_refs(b, trefs);
    for (int i = 0; i < nt; i++) {
        if (*trefs[i] < old_n) {
            *trefs[i] = map[*trefs[i]];
        }
    }
    for (uint16_t idx = 0; idx < b->nclose_ips; idx++) {
        if (b->close_ips[idx].ins_idx < old_n) {
            b->close_ips[idx].ins_idx = (uint16_t)map[b->close_ips[idx].ins_idx];
        }
    }
    nir->snaps = old_ir->snaps;
    nir->nsnaps = old_ir->nsnaps;
    nir->snaps_cap = old_ir->snaps_cap;
    b->ir = nir;
    *out_new_k = map[target_k];
    return 1;
}

typedef struct {
    const MJMethod *m;
    const _PyJitIR *ir;
} MJConstFactQueryCtx;

static int
mj_const_fact_query(const void *ctx, uint8_t fact, const void *type,
                    _PyJitRef ref, int *out_from_in)
{
    (void)out_from_in;
    const MJConstFactQueryCtx *qctx = (const MJConstFactQueryCtx *)ctx;
    const _PyJitIR *ir = qctx->ir;
    if (ref >= ir->nins) {
        return -1;
    }
    const _PyJitIns *ins = &ir->ins[ref];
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
    MJBlock *b;
    uint32_t k;
} MJFwdReplaceCtx;

static int
mj_fwd_rw_replace_ref(void *ctx, _PyJitRef ref, _PyJitRef *out_ref)
{
    const MJFwdReplaceCtx *rc = (const MJFwdReplaceCtx *)ctx;
    mj_replace_ref(rc->b, (_PyJitRef)rc->k, ref);
    mj_erase_ins(rc->b->ir, rc->k);
    *out_ref = ref;
    return 1;
}

static int
mj_simplify_block_patterns(MJMethod *m, MJBlock *b)
{
    _PyJitIR *ir = b->ir;
    int changed = 0;
    int rebuilds = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        _PyJitIns *ins = &ir->ins[k];
        uint16_t op = ins->op;
        if (op == _PyJIT_OP_core_Const || ins->own != _PyJIT_OWN_NONE ||
            !_PyJit_Ops[op].pure || _PyJit_Ops[op].ncases != 1)
        {
            continue;
        }
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        if (ins->nargs > 0 && ins->nargs <= _PyJIT_MAX_ARGS) {
            uint64_t cv[_PyJIT_MAX_ARGS] = {0};
            int all_c = 1;
            for (int j = 0; j < ins->nargs; j++) {
                if (a[j] >= k || ir->ins[a[j]].op != _PyJIT_OP_core_Const) {
                    all_c = 0;
                    break;
                }
                cv[j] = (uint64_t)ir->ins[a[j]].imm;
            }
            int64_t out = 0;
            if (all_c && _PyJitFold_EvalPureOp(op, cv, ins->nargs, &out)) {
                uint8_t rep = ins->rep;
                *ins = (_PyJitIns){
                    .op = _PyJIT_OP_core_Const,
                    .rep = rep,
                    .nargs = 0,
                    .own = _PyJIT_OWN_NONE,
                    .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP,
                    .field = _PyJIT_FIELD_COUNT,
                    .imm = out,
                };
                changed = 1;
                continue;
            }
        }

        if (!_PyJitSimplify_OpHasPattern(ins->op)) {
            continue;
        }
        MJConstFactQueryCtx qctx = {m, ir};
        _PyJitFactQuery fq = {mj_const_fact_query, &qctx, NULL};
        _PyJitRewrite rw;
        if (!_PyJitSimplify_Pattern(ir, ins, a, &fq, &rw)) {
            continue;
        }
        MJFwdReplaceCtx rctx = {b, k};
        int was_same = 0;
        _PyJitRef out_ref = _PyJIT_NO_REF;
        if (_PyJitSimplify_ApplyInPlace(ir, k, &rw, mj_fwd_rw_replace_ref,
                                        &rctx, &was_same, &out_ref) == 1)
        {
            changed = 1;
        }
        else if (rw.kind == _PyJIT_REWRITE_OPS && !was_same && rebuilds < 8) {
            uint32_t new_k = k;
            if (mj_rebuild_block_with_rewrite(m, b, k, &rw, &new_k)) {
                ir = b->ir;
                k = new_k;
                rebuilds++;
                changed = 1;
            }
        }
    }
    return changed;
}

/* Elide adjacent intra-block temp-slot WriteSlot -> LoadSlot -> WriteSlot(#0)
 * -> own.Close (Retire.Close) sequences when the temp slot (s >= nfixed) is
 * proven known-zero before the store and no guard, own.Close, raising op, or
 * frame-slot observer/writer intervenes. Transfers ownership of the stored
 * value directly into own.Close while keeping Frame.slots[s] == 0 throughout. */
static int
mj_find_writeslot_retire_close(const MJBlock *b, uint32_t k, int sl,
                               uint32_t *out_ld, uint32_t *out_clr,
                               uint32_t *out_close)
{
    const _PyJitIR *ir = b->ir;
    uint32_t nins = ir->nins;
    uint32_t k_ld = UINT32_MAX;
    uint32_t k_clr = UINT32_MAX;
    uint32_t k_close = UINT32_MAX;

    for (uint32_t j = k + 1; j < nins; j++) {
        const _PyJitIns *ji = &ir->ins[j];
        if (ji->snap != _PyJIT_NO_SNAP) {
            return 0;
        }
        if (ji->op == _PyJIT_OP_own_Close && ji->nargs == 1) {
            if (k_ld != UINT32_MAX && k_clr != UINT32_MAX &&
                _PyJitIR_Operands(ir, ji)[0] == (_PyJitRef)k_ld)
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
            _PyJitRef cv = _PyJitIR_Operands(ir, ji)[1];
            if (k_ld != UINT32_MAX && k_clr == UINT32_MAX &&
                cv < j && ir->ins[cv].op == _PyJIT_OP_core_Const &&
                ir->ins[cv].imm == 0)
            {
                k_clr = j;
                continue;
            }
            return 0;
        }
        if (mj_is_frame_slot_addr(ji) ||
            _PyJitOp_IsRawMem(ji->op) ||
            _PyMethodEffects_OpMayObserveFrameSlots(ji) ||
            _PyMethodEffects_InsMayWriteFrameSlots(ir, ji))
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
    if (k_close == UINT32_MAX || mj_ref_used_by_term(b, (_PyJitRef)k_ld)) {
        return 0;
    }
    int ld_uses = 0;
    for (uint32_t j = k_ld + 1; j < nins && ld_uses <= 1; j++) {
        JitUseIter uit;
        JitUse u;
        _PyJitUseIter_Init(&uit, ir, j);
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
mj_elide_writeslot_retire_close(MJMethod *m, MJBlock *b, int nfixed,
                                const uint64_t kz_in[2])
{
    _PyJitIR *ir = b->ir;
    uint32_t nins = ir->nins;
    if (nins < 4) {
        return 0;
    }
    uint64_t kz[2] = { kz_in[0], kz_in[1] };
    int changed = 0;

    for (uint32_t k = 0; k < nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl) &&
            sl >= nfixed && sl < MJ_DEAD_STORE_SLOTS &&
            (kz[sl >> 6] & (UINT64_C(1) << (sl & 63))) != 0)
        {
            _PyJitRef res = _PyJitIR_Operands(ir, ins)[1];
            uint32_t k_ld = 0, k_clr = 0, k_close = 0;
            if (res < k && ir->ins[res].rep == _PyJIT_REP_WORD &&
                mj_find_writeslot_retire_close(b, k, sl, &k_ld, &k_clr, &k_close))
            {
                ir->operands[ir->ins[k_close].args] = res;
                mj_erase_ins(ir, k);
                mj_erase_ins(ir, k_ld);
                mj_erase_ins(ir, k_clr);
                m->dead_stores_elided += 2;
                b->annot_flags |= MJ_ANNOT_F_DEAD_STORE_ELIDED;
                changed = 1;
                /* Slot sl remained 0; do not clear kz bit for k. */
                continue;
            }
        }
        _PyMethodOpt_KnownZeroTransferIns(ir, &ir->ins[k], nfixed, kz);
    }
    return changed;
}

/* Quick syntactic pre-check: return 1 if block `b` contains any temp-slot
 * WriteSlot followed by an own.Close, avoiding ComputeKnownZero on blocks
 * that cannot match mj_elide_writeslot_retire_close. */
static int
mj_block_has_temp_writeslot_close(const MJBlock *b, int nfixed)
{
    const _PyJitIR *ir = b->ir;
    int saw_temp_store = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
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
    const uint8_t *reach = (ctx->valid_an & MJ_AN_DOM_STRUCT) ? ctx->dt.reach : NULL;
    if (m->code == NULL || m->nblocks == 0) {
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
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        if ((reach != NULL && !reach[bi]) || m->blocks[bi].is_cold) {
            continue;
        }
        MJBlock *b = &m->blocks[bi];
        int has_frame_store = 0;
        int bchg = mj_forward_block_frame_slots(m, b, lmask_lo, lmask_hi,
                                                &has_frame_store);
        if (has_frame_store && nfixed < nslots && reach != NULL &&
            mj_block_has_temp_writeslot_close(b, nfixed))
        {
            if (!kz_computed) {
                int32_t w0_entry = (m->nwords > 0 && m->winfo[0].is_head && m->winfo[0].lowered)
                    ? m->winfo[0].entry_block : -1;
                const MJDomTree *dt = (ctx->valid_an & MJ_AN_DOM) ? &ctx->dt : NULL;
                kz_in = _PyMethodOpt_ComputeKnownZero(
                    m, reach, m->nblocks, w0_entry, dt, nfixed, nslots);
                kz_computed = 1;
            }
            if (kz_in != NULL &&
                mj_elide_writeslot_retire_close(m, b, nfixed, kz_in[bi]))
            {
                bchg = 1;
            }
        }
        if (mj_simplify_block_patterns(m, b)) {
            bchg = 1;
        }
        /* Erase provably dead Frame.slots stores before DCE so dead producer
         * chains (such as val.FromIntScaled re-tags) are eliminated too. */
        if (has_frame_store) {
            uint8_t *skip = NULL;
            _PyMethodJit_MarkDeadFrameStores(&m->zone, b->ir, &skip);
            if (skip != NULL) {
                for (uint32_t k = 0; k < b->ir->nins; k++) {
                    if (skip[k]) {
                        mj_erase_ins(b->ir, k);
                        bchg = 1;
                    }
                }
            }
        }
        if (bchg) {
            _PyMethodOpt_DceBlock(&m->zone, b);
            any = 1;
        }
    }
    return any;
}

#endif  /* _PY_JIT_SUPPORTED */
