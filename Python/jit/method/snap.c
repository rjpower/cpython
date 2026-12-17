/* Phase-1 Method-JIT Guard Deopt Snapshots (Python/jit/method/snap.c).
 *
 * Within each hot basic block of an optimizing Method-JIT unit, identifies
 * temporary frame-slot writes (Frame.slots[t], nfixed <= t < MJ_DEAD_STORE_SLOTS)
 * that are overwritten or zero-cleared later in the same block with no
 * intervening non-guard observer or frame barrier.
 *
 * Each intervening guard gets real _PyTraceHome entries attached to its
 * _PyTraceSnap (b->ir->snaps[g]) with _PyTRACE_RESTORE_STORE semantics.
 * Hot-path intermediate temp stores (and matching final zero-clears when the
 * temp slot is proven zero on entry to the store chain) are skipped in the
 * hot code stream and materialized exclusively in deduplicated cold exit
 * stubs before jumping to b->guard_targets[g]. */

#include "Python.h"
#include "pycore_code.h"            // _PyCode_IRFixed(), _PyCode_IR()
#include "pycore_interpframe_structs.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "jit_facts.h"
#include "jit_target.h"
#include "jit_method_target.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

#include "opt.h"
#include "snap.h"

/* ---- Known-zero temp-slot forward dataflow (kz_in) --------------------- */

typedef struct {
    uint64_t (*kz_in)[2];
    const uint64_t *src_out;
    const uint8_t *guard_seen;
    uint32_t nb;
    int changed;
} MJSnapKzCtx;

static void
mj_snap_kz_meet_target(uint64_t (*kz_in)[2], uint32_t nb, int32_t target,
                       const uint64_t src[2], int *changed)
{
    if (target < 0 || (uint32_t)target >= nb) {
        return;
    }
    uint32_t t = (uint32_t)target;
    uint64_t o0 = kz_in[t][0];
    uint64_t o1 = kz_in[t][1];
    kz_in[t][0] &= src[0];
    kz_in[t][1] &= src[1];
    if (kz_in[t][0] != o0 || kz_in[t][1] != o1) {
        *changed = 1;
    }
}

static void
mj_snap_kz_meet_cb(const MJBlockEdge *edge, void *vctx)
{
    MJSnapKzCtx *kc = (MJSnapKzCtx *)vctx;
    if (edge->target < 0 || (uint32_t)edge->target >= kc->nb) {
        return;
    }
    static const uint64_t empty_kz[2] = {0, 0};
    if (edge->kind == MJ_EDGE_SUCC) {
        mj_snap_kz_meet_target(kc->kz_in, kc->nb, edge->target,
                               kc->src_out, &kc->changed);
    }
    else if (edge->kind == MJ_EDGE_GUARD) {
        /* Guard edges whose departure snapshot was already met at their exact
         * mid-block instruction are handled during instruction transfer; any
         * unreferenced guard edge conservatively receives empty known-zero. */
        if (kc->guard_seen == NULL || edge->idx >= MJ_MAX_BLOCK_GUARDS ||
            !kc->guard_seen[edge->idx])
        {
            mj_snap_kz_meet_target(kc->kz_in, kc->nb, edge->target,
                                   empty_kz, &kc->changed);
        }
    }
    else {
        /* MJ_EDGE_AUX (body-gate diversion, fast-call continuations, etc.):
         * conservatively transfer empty known-zero state (P1-11). */
        mj_snap_kz_meet_target(kc->kz_in, kc->nb, edge->target,
                               empty_kz, &kc->changed);
    }
}

static inline int
mj_snap_call_writes_slots_directly(uint16_t op)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    return info->binds_args || info->dead_frame ||
           ((info->effects & _PyJIT_EFFECT_writes) != 0 &&
            _PyJitOp_WritesField(op, _PyJIT_FIELD_Frame_slots));
}

static void
mj_snap_kz_transfer_ins(const _PyJitIR *ir, const _PyJitIns *ins,
                        int nfixed, uint64_t kz[2])
{
    int sl = -1;
    if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
        if (sl >= nfixed && sl < MJ_DEAD_STORE_SLOTS) {
            _PyJitRef val = _PyJitIR_Operands(ir, ins)[1];
            uint64_t bit = UINT64_C(1) << (sl & 63);
            if (val < ir->nins && ir->ins[val].op == _PyJIT_OP_trace_Const &&
                ir->ins[val].imm == 0)
            {
                kz[sl >> 6] |= bit;
            }
            else {
                kz[sl >> 6] &= ~bit;
            }
        }
        return;
    }
    if (ins->op == _PyJIT_OP_obj_AddressAt &&
        ins->field == _PyJIT_FIELD_Frame_slots)
    {
        if (ins->imm >= nfixed && ins->imm < MJ_DEAD_STORE_SLOTS) {
            kz[ins->imm >> 6] &= ~(UINT64_C(1) << (ins->imm & 63));
        }
        else if (ins->imm < 0 || ins->imm >= MJ_DEAD_STORE_SLOTS) {
            kz[0] = 0;
            kz[1] = 0;
        }
        return;
    }
    if ((kz[0] | kz[1]) == 0) {
        return;
    }
    if (_PyJitOp_IsFieldOp(ins->op) && _PyJitOp_IsStore(ins->op) &&
        ins->field == _PyJIT_FIELD_Frame_slots)
    {
        kz[0] = 0;
        kz[1] = 0;
        return;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (info->binds_args || info->dead_frame ||
        ((info->effects & _PyJIT_EFFECT_writes) != 0 &&
         _PyJitOp_WritesField(ins->op, _PyJIT_FIELD_Frame_slots)) ||
        (_PyJitOp_IsRawMem(ins->op) && _PyJitOp_IsStore(ins->op) &&
         _PyMethodOpt_RawMemCanWriteFrameSlots(ir, ins)))
    {
        kz[0] = 0;
        kz[1] = 0;
    }
}

static void
mj_snap_kz_transfer_and_meet(const MJBlock *b, int nfixed,
                             const uint64_t in_kz[2],
                             uint64_t (*kz_in)[2], uint32_t nb,
                             int *changed)
{
    uint64_t out_kz[2] = { in_kz[0], in_kz[1] };
    uint8_t guard_seen[MJ_MAX_BLOCK_GUARDS];
    uint16_t ng = b->nguards < MJ_MAX_BLOCK_GUARDS ? b->nguards : MJ_MAX_BLOCK_GUARDS;
    if (ng > 0) {
        memset(guard_seen, 0, ng);
    }
    const _PyJitIR *ir = b->ir;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        /* P1-11: Guard edges depart BEFORE this instruction completes, so meet
         * the exact mid-block known-zero state (never the block-end state!). */
        if (ins->snap != _PyJIT_NO_SNAP && ins->snap < ng) {
            guard_seen[ins->snap] = 1;
            mj_snap_kz_meet_target(kz_in, nb, b->guard_targets[ins->snap],
                                   out_kz, changed);
        }
        mj_snap_kz_transfer_ins(ir, ins, nfixed, out_kz);
    }
    if (b->term == MJ_TERM_CASES) {
        if (mj_snap_call_writes_slots_directly(b->u.cases.call_op)) {
            out_kz[0] = 0;
            out_kz[1] = 0;
        }
    }
    else if (b->term == MJ_TERM_SPEND_ARGS || b->term == MJ_TERM_ALLOC_INIT ||
             b->term == MJ_TERM_TAKE_ARGS || b->term == MJ_TERM_MATERIALIZE ||
             b->term == MJ_TERM_EXIT_DISPATCH || b->term == MJ_TERM_GEN_SUSPEND)
    {
        out_kz[0] = 0;
        out_kz[1] = 0;
    }
    MJSnapKzCtx kctx = {
        .kz_in = kz_in,
        .src_out = out_kz,
        .guard_seen = (ng > 0) ? guard_seen : NULL,
        .nb = nb,
        .changed = 0,
    };
    _PyMethodOpt_BlockForEachEdge(b, mj_snap_kz_meet_cb, &kctx);
    *changed |= kctx.changed;
}

static uint64_t (*
mj_snap_compute_kz(MJMethod *m, const uint8_t *reachable,
                   int32_t w0_entry_block, int nfixed, int nslots))[2]
{
    uint32_t nb = m->nblocks;
    uint64_t (*kz_in)[2] = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint64_t[2]));
    if (kz_in == NULL) {
        return NULL;
    }

    uint64_t temp_mask[2] = {0, 0};
    for (int s = nfixed; s < nslots; s++) {
        temp_mask[s >> 6] |= UINT64_C(1) << (s & 63);
    }

    MJDomTree dt;
    memset(&dt, 0, sizeof(dt));
    int built_dom = _PyMethodOpt_DomBuild(m, &dt, MJ_DOM_F_FULL);
    int have_dom = (built_dom > 0 && dt.nb == nb && dt.is_must_ext != NULL);

    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!reachable[bi]) {
            kz_in[bi][0] = 0;
            kz_in[bi][1] = 0;
        }
        else if ((int32_t)bi == w0_entry_block) {
            kz_in[bi][0] = temp_mask[0];
            kz_in[bi][1] = temp_mask[1];
        }
        else if (have_dom) {
            if (dt.is_must_ext[bi] &&
                (dt.is_jw_hdr == NULL || !dt.is_jw_hdr[bi]))
            {
                kz_in[bi][0] = 0;
                kz_in[bi][1] = 0;
            }
            else {
                kz_in[bi][0] = temp_mask[0];
                kz_in[bi][1] = temp_mask[1];
            }
        }
        else if (m->blocks[bi].py_word >= 0 && !m->blocks[bi].no_ext_entry) {
            kz_in[bi][0] = 0;
            kz_in[bi][1] = 0;
        }
        else {
            kz_in[bi][0] = temp_mask[0];
            kz_in[bi][1] = temp_mask[1];
        }
        /* Conservatively clear any slot with sunk copies from predecessor. */
        for (uint8_t si = 0; si < m->blocks[bi].nsunk_copies; si++) {
            uint16_t d = m->blocks[bi].sunk_dst[si];
            if (d < MJ_DEAD_STORE_SLOTS) {
                kz_in[bi][d >> 6] &= ~(UINT64_C(1) << (d & 63));
            }
        }
    }

    int converged = 0;
    for (int iter = 0; iter < 8; iter++) {
        int changed = 0;
        for (uint32_t bi = 0; bi < nb; bi++) {
            if (!reachable[bi]) {
                continue;
            }
            mj_snap_kz_transfer_and_meet(&m->blocks[bi], nfixed, kz_in[bi],
                                         kz_in, nb, &changed);
        }
        if (!changed) {
            converged = 1;
            break;
        }
    }
    if (!converged) {
        memset(kz_in, 0, (size_t)nb * sizeof(uint64_t[2]));
    }

    /* Re-apply conservative sunk_dst clearing after fixed point. */
    for (uint32_t bi = 0; bi < nb; bi++) {
        for (uint8_t si = 0; si < m->blocks[bi].nsunk_copies; si++) {
            uint16_t d = m->blocks[bi].sunk_dst[si];
            if (d < MJ_DEAD_STORE_SLOTS) {
                kz_in[bi][d >> 6] &= ~(UINT64_C(1) << (d & 63));
            }
        }
    }
    return kz_in;
}

/* ---- Intra-block barrier and uncounted-close analysis ------------------ */

static int
mj_snap_raw_load_cannot_alias_slots(const _PyJitIR *ir, const _PyJitIns *ins)
{
    if (ins->nargs < 1) {
        return 0;
    }
    _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
    if (base >= ir->nins) {
        return 0;
    }
    const _PyJitIns *bi = &ir->ins[base];
    if (bi->op == _PyJIT_OP_trace_Const ||
        bi->op == _PyJIT_OP_trace_Thread ||
        bi->op == _PyJIT_OP_val_AsObject)
    {
        return 1;
    }
    if (bi->op == _PyJIT_OP_obj_LoadField &&
        bi->field != _PyJIT_FIELD_Frame_slots &&
        bi->field != _PyJIT_FIELD_Frame_previous)
    {
        return 1;
    }
    if (bi->op == _PyJIT_OP_trace_Frame &&
        ins->imm >= 0 &&
        ins->imm < (int64_t)offsetof(_PyInterpreterFrame, slots))
    {
        return 1;
    }
    return 0;
}

/* Returns:
 *   2 => own.Close is provably closing PyValue_EMPTY (0), safe to skip even
 *        under Py_REF_DEBUG
 *   1 => own.Close is provably uncounted (cannot dealloc or observe Frame.slots)
 *   0 => own.Close may dealloc / trigger finalizer (MUST act as barrier) */
static int
mj_snap_close_noop_kind(const _PyJitIR *ir, const MJBlock *b,
                        const _PyJitFacts *facts, uint32_t k,
                        const uint8_t *zero_load)
{
    const _PyJitIns *ins = &ir->ins[k];
    if (ins->op != _PyJIT_OP_own_Close || ins->nargs != 1) {
        return 0;
    }
    _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
    if (v >= k) {
        return 0;
    }
    if (zero_load[v]) {
        return 2;
    }
    const _PyJitIns *vi = &ir->ins[v];
    if (vi->op == _PyJIT_OP_trace_Const) {
        if (vi->imm == 0) {
            return 2;
        }
#ifndef Py_REF_DEBUG
        if (_PyMethodOpt_InsResultIsUncounted(vi)) {
            return 1;
        }
#endif
        return 0;
    }
    if (_PyMethodOpt_InsResultIsUncounted(vi)) {
        return 1;
    }
#ifndef Py_REF_DEBUG
    if (facts != NULL && _PyJitFacts_Uncounted(facts, v, k)) {
        return 1;
    }
    int sl = -1;
    if (mj_is_cur_frame_slot_load(ir, vi, &sl) && sl >= 0 && sl < 64 &&
        ((b->always_uncounted_slots | b->always_int_slots |
          b->always_float_slots) & (UINT64_C(1) << sl)) != 0)
    {
        return 1;
    }
#else
    (void)b;
    (void)facts;
#endif
    return 0;
}

/* Return 1 if instruction `k` can observe or mutate arbitrary Frame.slots[],
 * trigger GC/allocation, reenter Python, or invoke a destructor. */
static int
mj_snap_ins_is_global_barrier(const _PyJitIR *ir, const MJBlock *b,
                              const _PyJitFacts *facts, uint32_t k,
                              const uint8_t *zero_load)
{
    const _PyJitIns *ins = &ir->ins[k];
    uint16_t op = ins->op;
    int sl = -1;
    if (mj_is_cur_frame_slot_store(ir, ins, &sl) ||
        mj_is_cur_frame_slot_load(ir, ins, &sl))
    {
        return 0;
    }
    if (_PyJitOp_IsConst(op) || _PyJitOp_IsTplSlot(op)) {
        return 0;
    }
    if (op == _PyJIT_OP_own_Close) {
        return mj_snap_close_noop_kind(ir, b, facts, k, zero_load) == 0;
    }
    if (op == _PyJIT_OP_obj_AddressAt) {
        return ins->field == _PyJIT_FIELD_Frame_slots;
    }
    if (_PyJitOp_IsFieldOp(op)) {
        if (ins->field == _PyJIT_FIELD_Frame_slots) {
            return 1;
        }
        return 0;
    }
    if (_PyJitOp_IsRawMem(op)) {
        if (_PyJitOp_IsStore(op)) {
            return _PyMethodOpt_RawMemCanWriteFrameSlots(ir, ins);
        }
        return !mj_snap_raw_load_cannot_alias_slots(ir, ins);
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (info->pure || info->effects == 0) {
        return 0;
    }
    if ((_PyJit_Ops[op].aspects & _PyJIT_ASPECT_RC) != 0 &&
        (info->effects & _PyJIT_EFFECT_releases) == 0)
    {
        return 0;
    }
    if (info->lowering == _PyJIT_LOWER_CALL ||
        info->binds_args || info->dead_frame ||
        (info->effects & (_PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_allocates |
                          _PyJIT_EFFECT_raises |
                          _PyJIT_EFFECT_switches_frame |
                          _PyJIT_EFFECT_releases |
                          _PyJIT_EFFECT_polls)) != 0)
    {
        return 1;
    }
    if (_PyMethodOpt_OpCanObserveFrameSlots(ins) ||
        _PyMethodOpt_InsCanWriteFrameSlots(ir, ins))
    {
        return 1;
    }
    return 0;
}

/* Append `homes[0..nhomes-1]` to `ir->homes` and attach them to `ir->snaps[g]`.
 * Returns 0 on success, -1 on OOM. */
static int
mj_snap_attach_ir_homes(_PyJitIR *ir, uint16_t g,
                        const _PyTraceHome *homes, uint16_t nhomes)
{
    assert(g < ir->nsnaps);
    assert(ir->snaps[g].nhomes == 0);
    if (nhomes == 0) {
        return 0;
    }
    uint32_t need = ir->nhomes + (uint32_t)nhomes;
    if (need > ir->homes_cap) {
        uint32_t want = ir->homes_cap ? ir->homes_cap * 2u : 16u;
        while (want < need) {
            want *= 2u;
        }
        _PyTraceHome *more = _PyJitZone_Grow(
            ir->zone, ir->homes,
            (size_t)ir->homes_cap * sizeof(_PyTraceHome),
            (size_t)want * sizeof(_PyTraceHome));
        if (more == NULL) {
            return -1;
        }
        ir->homes = more;
        ir->homes_cap = want;
    }
    ir->snaps[g].homes = ir->nhomes;
    ir->snaps[g].nhomes = nhomes;
    memcpy(&ir->homes[ir->nhomes], homes, (size_t)nhomes * sizeof(_PyTraceHome));
    ir->nhomes = need;
    return 0;
}

typedef struct {
    uint16_t nhomes;
    _PyTraceHome homes[MJ_SNAP_MAX_HOMES];
} MJSnapGuardBuf;

static int
mj_snap_build_block_barriers(MJMethod *m, const MJBlock *b,
                             const uint64_t kz_in[2], int nfixed, int nslots,
                             uint8_t *zero_load, uint8_t *is_barrier,
                             uint8_t *store_starts_zero, uint8_t *skip_ins,
                             uint32_t *io_nskipped)
{
    const _PyJitIR *ir = b->ir;
    uint32_t nins = ir->nins;
    int has_close = 0;
    for (uint32_t k = 0; k < nins; k++) {
        if (ir->ins[k].op == _PyJIT_OP_own_Close) {
            has_close = 1;
            break;
        }
    }
    _PyJitFacts facts;
    int have_facts = 0;
    if (has_close && _PyJitFacts_Build(&facts, ir) == 0) {
        have_facts = 1;
        if ((b->always_int_slots | b->always_float_slots) != 0) {
            for (uint32_t fk = 0; fk < nins; fk++) {
                int fsl = -1;
                if (mj_is_cur_frame_slot_load(ir, &ir->ins[fk], &fsl) &&
                    fsl >= 0 && fsl < 64)
                {
                    if (b->always_int_slots & (UINT64_C(1) << fsl)) {
                        _PyJitFacts_SeedFact(&facts, (_PyJitRef)fk,
                                             _PyTRACE_FACT_INLINE_INT);
                    }
                    else if (b->always_float_slots & (UINT64_C(1) << fsl)) {
                        _PyJitFacts_SeedFact(&facts, (_PyJitRef)fk,
                                             _PyTRACE_FACT_INLINE_FLOAT);
                    }
                }
            }
        }
    }
    uint64_t cur_kz[2] = {kz_in[0], kz_in[1]};
    for (uint32_t k = 0; k < nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_load(ir, ins, &sl) &&
            sl >= nfixed && sl < nslots &&
            (cur_kz[sl >> 6] & (UINT64_C(1) << (sl & 63))) != 0)
        {
            zero_load[k] = 1;
        }
        else if (mj_is_cur_frame_slot_store(ir, ins, &sl) &&
                 sl >= nfixed && sl < nslots &&
                 (cur_kz[sl >> 6] & (UINT64_C(1) << (sl & 63))) != 0)
        {
            store_starts_zero[k] = 1;
        }
        is_barrier[k] = (uint8_t)mj_snap_ins_is_global_barrier(
            ir, b, have_facts ? &facts : NULL, k, zero_load);
        if (ins->op == _PyJIT_OP_own_Close &&
            mj_snap_close_noop_kind(ir, b, have_facts ? &facts : NULL,
                                    k, zero_load) == 2)
        {
            skip_ins[k] = 1;
            (*io_nskipped)++;
        }
        mj_snap_kz_transfer_ins(ir, ins, nfixed, cur_kz);
    }
    (void)m;
    return 0;
}

static int
mj_snap_plan_block(MJMethod *m, MJBlock *b, const uint64_t kz_in[2],
                   int nfixed, int nslots, MJSnapBlockPlan *bp)
{
    _PyJitIR *ir = b->ir;
    uint32_t nins = ir->nins;
    if (b->is_cold || nins == 0 || b->nguards == 0 ||
        b->nguards != ir->nsnaps || b->nguards > MJ_MAX_BLOCK_GUARDS)
    {
        return 0;
    }

    int has_temp_store = 0;
    int32_t guard_at[MJ_MAX_BLOCK_GUARDS];
    for (uint16_t g = 0; g < b->nguards; g++) {
        if (ir->snaps[g].nhomes != 0) {
            return 0;
        }
        guard_at[g] = -1;
    }
    for (uint32_t k = 0; k < nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->snap != _PyJIT_NO_SNAP) {
            if (ins->snap >= b->nguards || guard_at[ins->snap] >= 0) {
                return 0;
            }
            guard_at[ins->snap] = (int32_t)k;
        }
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl) &&
            sl >= nfixed && sl < nslots)
        {
            has_temp_store = 1;
        }
    }
    if (!has_temp_store) {
        return 0;
    }

    uint8_t *zero_load = _PyJitZone_Alloc(&m->zone, (size_t)nins);
    uint8_t *is_barrier = _PyJitZone_Alloc(&m->zone, (size_t)nins);
    uint8_t *store_starts_zero = _PyJitZone_Alloc(&m->zone, (size_t)nins);
    uint8_t *skip_ins = _PyJitZone_Alloc(&m->zone, (size_t)nins);
    MJSnapGuardBuf *gbuf = _PyJitZone_Alloc(
        &m->zone, (size_t)b->nguards * sizeof(MJSnapGuardBuf));
    if (zero_load == NULL || is_barrier == NULL || store_starts_zero == NULL ||
        skip_ins == NULL || gbuf == NULL)
    {
        return -1;
    }
    memset(zero_load, 0, (size_t)nins);
    memset(is_barrier, 0, (size_t)nins);
    memset(store_starts_zero, 0, (size_t)nins);
    memset(skip_ins, 0, (size_t)nins);
    memset(gbuf, 0, (size_t)b->nguards * sizeof(MJSnapGuardBuf));

    uint32_t nskipped = 0;
    mj_snap_build_block_barriers(m, b, kz_in, nfixed, nslots,
                                 zero_load, is_barrier, store_starts_zero,
                                 skip_ins, &nskipped);

    int any_snap_homes = 0;
    uint8_t slot_chain_zero[MJ_DEAD_STORE_SLOTS];
    uint8_t slot_in_chain[MJ_DEAD_STORE_SLOTS];
    memset(slot_chain_zero, 0, sizeof(slot_chain_zero));
    memset(slot_in_chain, 0, sizeof(slot_in_chain));

    for (uint32_t k = 0; k < nins; k++) {
        if (is_barrier[k]) {
            memset(slot_in_chain, 0, sizeof(slot_in_chain));
            memset(slot_chain_zero, 0, sizeof(slot_chain_zero));
            continue;
        }
        const _PyJitIns *ins = &ir->ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
            if (sl >= nfixed && sl < nslots) {
                slot_in_chain[sl] = 0;
                slot_chain_zero[sl] = 0;
            }
            continue;
        }
        if (!mj_is_cur_frame_slot_store(ir, ins, &sl) ||
            sl < nfixed || sl >= nslots)
        {
            continue;
        }

        _PyJitRef val_k = _PyJitIR_Operands(ir, ins)[1];
        if (val_k >= k || ir->ins[val_k].rep != _PyJIT_REP_WORD) {
            slot_in_chain[sl] = 0;
            slot_chain_zero[sl] = 0;
            continue;
        }
        int val_is_zero = (ir->ins[val_k].op == _PyJIT_OP_trace_Const &&
                           ir->ins[val_k].imm == 0);

        int starts_zero = slot_in_chain[sl]
            ? (int)slot_chain_zero[sl]
            : (int)store_starts_zero[k];

        /* Look forward for the next store to the same slot `sl` before any
         * global barrier or non-guard load of `sl`. */
        uint32_t k_next = UINT32_MAX;
        int can_defer = 1;
        for (uint32_t j = k + 1; j < nins; j++) {
            if (is_barrier[j]) {
                break;
            }
            const _PyJitIns *jins = &ir->ins[j];
            int jsl = -1;
            if (mj_is_cur_frame_slot_load(ir, jins, &jsl) && jsl == sl) {
                break;
            }
            if (mj_is_cur_frame_slot_store(ir, jins, &jsl) && jsl == sl) {
                k_next = j;
                break;
            }
            if (jins->snap != _PyJIT_NO_SNAP) {
                uint16_t g = jins->snap;
                if (gbuf[g].nhomes >= MJ_SNAP_MAX_HOMES) {
                    can_defer = 0;
                    break;
                }
            }
        }

        if (k_next != UINT32_MAX && can_defer) {
            /* Intermediate temp store `k` is overwritten at `k_next` with no
             * intervening observer.  Skip `k` on the hot path and record
             * `{sl, val_k}` in every guard in `(k, k_next)` (unless memory is
             * already guaranteed 0 and `val_k` is 0!). */
            int need_snap_val = !(starts_zero && val_is_zero);
            if (need_snap_val) {
                for (uint32_t j = k + 1; j < k_next; j++) {
                    const _PyJitIns *jins = &ir->ins[j];
                    if (jins->snap == _PyJIT_NO_SNAP) {
                        continue;
                    }
                    uint16_t g = jins->snap;
                    assert(gbuf[g].nhomes < MJ_SNAP_MAX_HOMES);
                    gbuf[g].homes[gbuf[g].nhomes++] = (_PyTraceHome){
                        .slot = (uint16_t)sl,
                        .frame = 0,
                        .restore = _PyTRACE_RESTORE_STORE,
                        .value = val_k,
                    };
                    any_snap_homes = 1;
                }
            }
            skip_ins[k] = 1;
            nskipped++;
            slot_in_chain[sl] = 1;
            slot_chain_zero[sl] = (uint8_t)starts_zero;
        }
        else if (val_is_zero && slot_in_chain[sl] && slot_chain_zero[sl]) {
            /* Final zero-clear of a temp slot that has remained 0 in memory
             * across the entire deferred chain in this block: skip the
             * redundant hot-path zero-fill! */
            skip_ins[k] = 1;
            nskipped++;
            slot_in_chain[sl] = 0;
            slot_chain_zero[sl] = 0;
        }
        else {
            /* Store executes normally on the hot path; chain terminates. */
            slot_in_chain[sl] = 0;
            slot_chain_zero[sl] = 0;
        }
    }

    if (nskipped == 0) {
        return 0;
    }

    /* Commit collected per-guard _PyTraceHome slices onto b->ir->snaps[]. */
    if (any_snap_homes) {
        for (uint16_t g = 0; g < b->nguards; g++) {
            if (gbuf[g].nhomes == 0) {
                continue;
            }
            if (mj_snap_attach_ir_homes(ir, g, gbuf[g].homes, gbuf[g].nhomes) < 0) {
                return -1;
            }
        }
    }

    bp->skip_ins = skip_ins;
    bp->nskipped = nskipped;
    bp->has_snaps = (uint8_t)(any_snap_homes != 0);
    return 0;
}

int
_PyMethodSnap_BuildPlan(MJMethod *m, const uint8_t *reachable,
                        int32_t w0_entry_block, MJSnapPlan *plan)
{
    memset(plan, 0, sizeof(*plan));
    if (m->tier == MJ_TIER_BASELINE || m->code == NULL || m->nblocks == 0) {
        return 0;
    }
    int nfixed = _PyCode_IRFixed(m->code);
    const _PyCodeIR *cir = _PyCode_IR(m->code);
    int nslots = (cir != NULL) ? (int)cir->nslots : 0;
    if (nslots > MJ_DEAD_STORE_SLOTS) {
        nslots = MJ_DEAD_STORE_SLOTS;
    }
    if (nfixed < 0 || nfixed >= nslots) {
        return 0;
    }

    uint32_t nb = m->nblocks;
    /* Fast exit if no reachable hot block has guards. */
    int any_cand = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (reachable[bi] && !m->blocks[bi].is_cold &&
            m->blocks[bi].nguards > 0 && m->blocks[bi].ir->nins > 0)
        {
            any_cand = 1;
            break;
        }
    }
    if (!any_cand) {
        return 0;
    }

    MJSnapBlockPlan *blocks = _PyJitZone_Alloc(
        &m->zone, (size_t)nb * sizeof(MJSnapBlockPlan));
    if (blocks == NULL) {
        return -1;
    }
    memset(blocks, 0, (size_t)nb * sizeof(MJSnapBlockPlan));

    uint64_t (*kz_in)[2] = mj_snap_compute_kz(m, reachable, w0_entry_block,
                                              nfixed, nslots);
    if (kz_in == NULL) {
        return -1;
    }

    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!reachable[bi] || m->blocks[bi].is_cold) {
            continue;
        }
        if (mj_snap_plan_block(m, &m->blocks[bi], kz_in[bi],
                               nfixed, nslots, &blocks[bi]) < 0)
        {
            return -1;
        }
    }

    plan->blocks = blocks;
    plan->nblocks = nb;
    plan->nfixed = nfixed;
    return 0;
}

/* ---- Liveness extension & debug invariant verification ----------------- */

void
_PyMethodSnap_ExtendLiveness(const MJBlock *b, uint32_t *end,
                             uint16_t *uses, int nfixed)
{
    const _PyJitIR *ir = b->ir;
    if (ir == NULL || ir->nins == 0 || ir->nhomes == 0) {
        return;
    }
    uint32_t nins = ir->nins;
    for (uint32_t k = 0; k < nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->snap == _PyJIT_NO_SNAP) {
            continue;
        }
        assert(ins->snap < ir->nsnaps);
        const _PyTraceSnap *s = &ir->snaps[ins->snap];
        if (s->nhomes == 0) {
            continue;
        }
        /* Keep every snapshot home value live strictly past `k` (k + 1, capped
         * at nins) so checked MACHINE ops (AddChecked, FloatWord, etc.) never
         * reuse or overwrite a snapshot home's register before branching to
         * the guard exit stub. */
        uint32_t live_until = (k + 1u < nins) ? (k + 1u) : nins;
        for (uint32_t h = 0; h < s->nhomes; h++) {
            const _PyTraceHome *hm = &ir->homes[s->homes + h];
            _PyJitRef v = hm->value;
            assert(v < k);
            assert(hm->frame == 0);
            assert(hm->restore == _PyTRACE_RESTORE_STORE);
            assert((int)hm->slot >= nfixed && hm->slot < MJ_DEAD_STORE_SLOTS);
            assert(ir->ins[v].rep == _PyJIT_REP_WORD);
            if (end[v] < live_until) {
                end[v] = live_until;
            }
            if (uses[v] == 0) {
                uses[v] = 1;
            }
            assert(ir->ins[v].op == _PyJIT_OP_trace_Const || end[v] > k);
        }
    }
    (void)nfixed;
}

/* ---- Pass-2 exit capture and cold materialization stubs ---------------- */

MJSnapCaptured *
_PyMethodSnap_AllocCaptured(_PyJitCodegen *c, _PyJitZone *zone,
                            const MJBlock *b, const MJSnapPlan *plan)
{
    if (plan == NULL || plan->blocks == NULL ||
        b->id >= plan->nblocks || !plan->blocks[b->id].has_snaps ||
        b->nguards == 0)
    {
        return NULL;
    }
    MJSnapCaptured *buf = _PyJitZone_Alloc(
        zone, (size_t)b->nguards * sizeof(MJSnapCaptured));
    if (buf == NULL) {
        _PyJitAsm_Error(&c->a, "out of memory");
        return NULL;
    }
    memset(buf, 0, (size_t)b->nguards * sizeof(MJSnapCaptured));
    return buf;
}

void
_PyMethodSnap_CaptureExits(const _PyJitCodegen *c, const MJBlock *b,
                           uint32_t k, int first_exit, int prev_nexits,
                           int cur_nexits, int nfixed,
                           MJSnapCaptured *captured)
{
    const _PyJitIR *ir = b->ir;
    for (int ei = prev_nexits; ei < cur_nexits; ei++) {
        int rel = ei - first_exit;
        if (rel < 0 || rel >= (int)b->nguards) {
            continue;
        }
        uint16_t g = c->exits[ei].snap;
        assert(g < ir->nsnaps);
        const _PyTraceSnap *s = &ir->snaps[g];
        if (s->nhomes == 0) {
            captured[rel].nhomes = 0;
            continue;
        }
        assert(s->nhomes <= MJ_SNAP_MAX_HOMES);
        MJSnapCaptured *dst = &captured[rel];
        dst->nhomes = (uint16_t)s->nhomes;
        for (uint32_t h = 0; h < s->nhomes; h++) {
            const _PyTraceHome *hm = &ir->homes[s->homes + h];
            _PyJitRef v = hm->value;
            assert(v < k);
            assert((int)hm->slot >= nfixed && hm->slot < MJ_DEAD_STORE_SLOTS);
            assert(hm->restore == _PyTRACE_RESTORE_STORE);
            MJSnapEmitHome eh;
            memset(&eh, 0, sizeof(eh));
            eh.slot = hm->slot;
            eh.restore = hm->restore;
            if (ir->ins[v].op == _PyJIT_OP_trace_Const) {
                eh.is_const = 1;
                eh.const_val = ir->ins[v].imm;
            }
            else {
                _PyJitLoc loc = c->cur[v];
                if (loc.where == _PyJIT_LOC_CONST) {
                    eh.is_const = 1;
                    eh.const_val = (int64_t)c->consts[loc.spill];
                }
                else {
                    assert(loc.where == _PyJIT_LOC_GPR ||
                           loc.where == _PyJIT_LOC_SPILL);
                    assert(c->end[v] > k);
                    eh.is_const = 0;
                    eh.loc = loc;
                }
            }
            dst->homes[h] = eh;
        }
    }
    (void)k;
    (void)nfixed;
}

static int
mj_snap_homes_equal(const MJSnapEmitHome *a, const MJSnapEmitHome *b,
                    uint16_t n)
{
    for (uint16_t i = 0; i < n; i++) {
        if (a[i].slot != b[i].slot || a[i].restore != b[i].restore ||
            a[i].is_const != b[i].is_const)
        {
            return 0;
        }
        if (a[i].is_const) {
            if (a[i].const_val != b[i].const_val) {
                return 0;
            }
        }
        else {
            if (a[i].loc.where != b[i].loc.where ||
                a[i].loc.reg != b[i].loc.reg ||
                a[i].loc.spill != b[i].loc.spill)
            {
                return 0;
            }
        }
    }
    return 1;
}

int
_PyMethodSnap_GetOrAddStub(_PyJitCodegen *c, _PyJitZone *zone,
                           MJSnapStubList *list, int tgt_label,
                           const MJSnapCaptured *cap)
{
    if (cap == NULL || cap->nhomes == 0) {
        return tgt_label;
    }
    for (uint32_t i = 0; i < list->nstubs; i++) {
        const MJSnapStub *st = &list->stubs[i];
        if (st->tgt_label == tgt_label && st->nhomes == cap->nhomes &&
            mj_snap_homes_equal(st->homes, cap->homes, cap->nhomes))
        {
            return st->stub_label;
        }
    }
    if (list->nstubs == list->cap) {
        uint32_t want = list->cap ? list->cap * 2u : 16u;
        MJSnapStub *more = _PyJitZone_Grow(
            zone, list->stubs,
            (size_t)list->cap * sizeof(MJSnapStub),
            (size_t)want * sizeof(MJSnapStub));
        if (more == NULL) {
            _PyJitAsm_Error(&c->a, "out of memory");
            return tgt_label;
        }
        list->stubs = more;
        list->cap = want;
    }
    MJSnapEmitHome *homes = _PyJitZone_Alloc(
        zone, (size_t)cap->nhomes * sizeof(MJSnapEmitHome));
    if (homes == NULL) {
        _PyJitAsm_Error(&c->a, "out of memory");
        return tgt_label;
    }
    memcpy(homes, cap->homes, (size_t)cap->nhomes * sizeof(MJSnapEmitHome));
    int lbl = _PyJitAsm_Label(&c->a);
    list->stubs[list->nstubs++] = (MJSnapStub){
        .stub_label = lbl,
        .tgt_label = tgt_label,
        .nhomes = cap->nhomes,
        .homes = homes,
    };
    return lbl;
}

void
_PyMethodSnap_EmitStubs(_PyJitCodegen *c, const MJSnapStubList *list)
{
    for (uint32_t i = 0; i < list->nstubs && !c->a.failed; i++) {
        const MJSnapStub *st = &list->stubs[i];
        _PyJitAsm_Bind(&c->a, st->stub_label);
        for (uint16_t h = 0; h < st->nhomes; h++) {
            const MJSnapEmitHome *eh = &st->homes[h];
            assert(eh->restore == _PyTRACE_RESTORE_STORE);
            _PyMethodTarget_EmitFrameSlotStoreLoc(
                c, eh->slot, eh->loc, eh->is_const, eh->const_val);
        }
        _PyTraceTarget_Jump(c, st->tgt_label);
    }
}

#endif  /* _PY_JIT_SUPPORTED */
