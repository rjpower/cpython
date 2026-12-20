/*
 * Intra-block frame-slot forwarding and declarative local IR pattern
 * simplification (_PyMethodPass_ForwardSlots).
 *
 * Forwards recently stored Frame.slots values to subsequent loads within the
 * same block across pure operations, applies generated_jit_patterns.c.h
 * rewrite rules using provenance-aware constant facts, and runs
 * _PyMethodJit_MarkDeadFrameStores to drop overwritten dead stores. Does not
 * mutate the CFG and preserves dominator analyses.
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
            if (v < k && ir->ins[v].op == _PyJIT_OP_trace_Const &&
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
        if (_PyJitOp_IsFieldOp(ins->op) && _PyJitOp_IsStore(ins->op) &&
            ins->field == _PyJIT_FIELD_Frame_slots) {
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

static int
mj_rebuild_block_with_rewrite(MJMethod *m, MJBlock *b, uint32_t target_k,
                              const _PyJitRewrite *rw, uint32_t *out_new_k)
{
    _PyJitIR *old_ir = b->ir;
    uint32_t old_n = old_ir->nins;
    if (rw->kind != _PyJIT_REWRITE_OPS || rw->nops == 0 || rw->nops > 2 ||
        old_n + 6u >= _PyJIT_MAX_INS ||
        rw->ops[rw->nops - 1].rep != old_ir->ins[target_k].rep)
    {
        return 0;
    }
    for (uint8_t s = 0; s < rw->nops; s++) {
        const _PyJitRewriteOp *o = &rw->ops[s];
        for (uint8_t j = 0; j < o->nargs; j++) {
            _PyJitRef a = o->args[j];
            if (a == _PyJIT_REWRITE_IMM) {
                continue;
            }
            if (a == _PyJIT_REWRITE_TEMP0) {
                if (s == 0) {
                    return 0;
                }
                continue;
            }
            if (a >= target_k) {
                return 0;
            }
        }
    }
    _PyJitIR *nir = _PyJitIR_New(&m->zone, 0);
    _PyJitRef *map = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(_PyJitRef));
    if (nir == NULL || map == NULL) {
        return 0;
    }
    _PyJitRef dummy = 0;
    for (uint32_t k = 0; k < old_n; k++) {
        if (k == target_k) {
            _PyJitRef prev = _PyJIT_NO_REF;
            for (uint8_t s = 0; s < rw->nops; s++) {
                const _PyJitRewriteOp *o = &rw->ops[s];
                _PyJitRef na[_PyJIT_MAX_ARGS];
                for (uint8_t j = 0; j < o->nargs; j++) {
                    _PyJitRef a = o->args[j];
                    if (a == _PyJIT_REWRITE_TEMP0) {
                        na[j] = prev;
                    }
                    else if (a == _PyJIT_REWRITE_IMM) {
                        _PyJitIns ci = {
                            .op = _PyJIT_OP_trace_Const,
                            .rep = o->const_rep[j],
                            .nargs = 0,
                            .own = _PyJIT_OWN_NONE,
                            .keeper = _PyJIT_NO_REF,
                            .snap = _PyJIT_NO_SNAP,
                            .field = _PyJIT_FIELD_COUNT,
                            .imm = o->const_val[j],
                        };
                        na[j] = _PyJitIR_Emit(nir, &ci, &dummy);
                    }
                    else {
                        na[j] = map[a];
                    }
                    if (na[j] == _PyJIT_NO_REF || nir->error) {
                        return 0;
                    }
                }
                _PyJitIns oi = {
                    .op = o->op,
                    .rep = o->rep,
                    .nargs = o->nargs,
                    .own = _PyJIT_OWN_NONE,
                    .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP,
                    .field = _PyJIT_FIELD_COUNT,
                };
                prev = _PyJitIR_Emit(nir, &oi, na);
                if (prev == _PyJIT_NO_REF || nir->error) {
                    return 0;
                }
            }
            map[k] = prev;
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
    if (ins->op == _PyJIT_OP_trace_Const && ins->rep == _PyJIT_REP_WORD) {
        fs = _PyMethodOpt_DomConstInsFacts(qctx->m, ins, &tp);
    }
    else if (ins->op == _PyJIT_OP_trace_Const && ins->rep == _PyJIT_REP_F64) {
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

static int
mj_simplify_block_patterns(MJMethod *m, MJBlock *b)
{
    _PyJitIR *ir = b->ir;
    int changed = 0;
    int rebuilds = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        _PyJitIns *ins = &ir->ins[k];
        uint16_t op = ins->op;
        if (op == _PyJIT_OP_trace_Const || ins->own != _PyJIT_OWN_NONE ||
            !_PyJit_Ops[op].pure || _PyJit_Ops[op].ncases != 1)
        {
            continue;
        }
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        if (ins->nargs > 0 && ins->nargs <= _PyJIT_MAX_ARGS) {
            uint64_t cv[_PyJIT_MAX_ARGS] = {0};
            int all_c = 1;
            for (int j = 0; j < ins->nargs; j++) {
                if (a[j] >= k || ir->ins[a[j]].op != _PyJIT_OP_trace_Const) {
                    all_c = 0;
                    break;
                }
                cv[j] = (uint64_t)ir->ins[a[j]].imm;
            }
            int64_t out = 0;
            if (all_c && _PyJitFold_EvalPureOp(op, cv, ins->nargs, &out)) {
                uint8_t rep = ins->rep;
                *ins = (_PyJitIns){
                    .op = _PyJIT_OP_trace_Const,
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
        if (rw.kind == _PyJIT_REWRITE_REF && rw.ref < k &&
            ir->ins[rw.ref].rep == ins->rep)
        {
            mj_replace_ref(b, (_PyJitRef)k, rw.ref);
            mj_erase_ins(ir, k);
            changed = 1;
        }
        else if (rw.kind == _PyJIT_REWRITE_CONST && rw.rep == ins->rep) {
            *ins = (_PyJitIns){
                .op = _PyJIT_OP_trace_Const,
                .rep = rw.rep,
                .nargs = 0,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .field = _PyJIT_FIELD_COUNT,
                .imm = rw.imm,
            };
            changed = 1;
        }
        else if (rw.kind == _PyJIT_REWRITE_OPS) {
            int did_inplace = 0;
            if (rw.nops == 1 && rw.ops[0].rep == ins->rep &&
                rw.ops[0].nargs <= ins->nargs)
            {
                const _PyJitRewriteOp *o = &rw.ops[0];
                int ok = 1;
                for (uint8_t j = 0; j < o->nargs; j++) {
                    if (o->args[j] >= k) {
                        ok = 0;
                        break;
                    }
                }
                if (ok) {
                    _PyJitRef *dst = &ir->operands[ins->args];
                    int same = (ins->op == o->op && ins->nargs == o->nargs &&
                                ins->field == _PyJIT_FIELD_COUNT && ins->imm == 0);
                    for (uint8_t j = 0; same && j < o->nargs; j++) {
                        if (dst[j] != o->args[j]) {
                            same = 0;
                        }
                    }
                    if (!same) {
                        ins->op = o->op;
                        ins->field = _PyJIT_FIELD_COUNT;
                        ins->imm = 0;
                        ins->nargs = o->nargs;
                        for (uint8_t j = 0; j < o->nargs; j++) {
                            dst[j] = o->args[j];
                        }
                        changed = 1;
                    }
                    did_inplace = 1;
                }
            }
            if (!did_inplace && rebuilds < 8) {
                uint32_t new_k = k;
                if (mj_rebuild_block_with_rewrite(m, b, k, &rw, &new_k)) {
                    ir = b->ir;
                    k = new_k;
                    rebuilds++;
                    changed = 1;
                }
            }
        }
    }
    return changed;
}

int
_PyMethodPass_ForwardSlots(MJMethod *m, MJPassCtx *ctx)
{
    const uint8_t *reach = (ctx->valid_an & MJ_AN_DOM) ? ctx->dt.reach : NULL;
    if (m->code == NULL || m->nblocks == 0) {
        return 0;
    }
    int nfixed = _PyCode_IRFixed(m->code);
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
