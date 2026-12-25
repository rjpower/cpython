/*
 * Plan explicit typed store-lowering decisions (MJStoreDecision) and cold
 * guard-snapshot homes (MJSnapHome) in optimized Method JIT blocks.
 *
 * _PyMethodJit_PlanSnapBlock runs a single ownership-verified pass per hot
 * block, classifying Frame.slots[] stores as normal, deferred-to-snap,
 * commit-point, or elided-redundant while recording explicit MJSnapHome
 * entries (and mirroring them onto b->ir->snaps[]) for every intervening
 * guard. Marking deferred-chain terminators and owner-reclaiming stores as
 * MJ_STORE_COMMIT_POINT lets codegen.c prevent DSE or edge-carry elision by
 * construction without reconstructing skipped-store history.
 *
 * codegen.c builds the plan before allocating registers. A home used by
 * instruction k must remain live through k + 1 because a checked instruction
 * can overwrite its destination before branching to its failure stub. During
 * lowering, capture the actual register, spill, or constant for each home;
 * cold stubs restore those homes before continuing to the guard target.
 * Cross-block store elimination lives in passes/opt.c and codegen.c.
 */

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

/* ---- Intra-block barrier and uncounted-close analysis ---- */

/* Returns:
 *   2 => own.Close is provably closing PyValue_EMPTY (0), safe to skip even
 *        under Py_REF_DEBUG
 *   1 => own.Close is provably uncounted (cannot dealloc or observe Frame.slots)
 *   0 => own.Close may dealloc / trigger finalizer (MUST act as barrier) */
static int
mj_snap_close_noop_kind(const _PyJitIR *ir, JitInsSpan sp, MJBlockSlotMasks masks,
                        const _PyJitFacts *facts, uint32_t k,
                        const uint8_t *zero_load)
{
    const _PyJitIns *ins = &sp.ins[k];
    if (ins->op != _PyJIT_OP_own_Close || ins->nargs != 1) {
        return 0;
    }
    _PyJitRef v = _PyJitSpan_Operands(sp, ins)[0];
    if (v >= k) {
        return 0;
    }
    if (zero_load[v]) {
        return 2;
    }
    const _PyJitIns *vi = &sp.ins[v];
    if (vi->op == _PyJIT_OP_core_Const) {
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
        ((masks.uncounted | masks.ints |
          masks.floats) & (UINT64_C(1) << sl)) != 0)
    {
        return 1;
    }
#else
    (void)masks;
    (void)facts;
#endif
    return 0;
}

/* Return 1 if instruction `k` can observe or mutate arbitrary Frame.slots[],
 * trigger GC/allocation, reenter Python, or invoke a destructor. */
static int
mj_snap_ins_is_global_barrier(const _PyJitIR *ir, JitInsSpan sp,
                              MJBlockSlotMasks masks,
                              const _PyJitFacts *facts, uint32_t k,
                              const uint8_t *zero_load)
{
    const _PyJitIns *ins = &sp.ins[k];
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
        if (!_PyJitClose_MayInvokeDealloc(ins)) {
            return 0;
        }
        return mj_snap_close_noop_kind(ir, sp, masks, facts, k, zero_load) == 0;
    }
    if (op == _PyJIT_OP_frame_SlotAddr) {
        return 1;
    }
    if (op == _PyJIT_OP_obj_AddressAt) {
        return ins->field == _PyJIT_FIELD_Frame_slots;
    }
    if (_PyJitOp_IsFieldOp(op)) {
        return _PyJitOp_IsFrameSlotOp(op);
    }
    if (_PyJitOp_IsRawMem(op)) {
        if (_PyJitOp_IsStore(op)) {
            return mj_ins_may_write_frame_slots(ir, ins);
        }
        /* Route raw loads through the canonical shared IR provenance check
         * (recognizes Thread.current_frame, derived Frame.slots pointers, etc.). */
        return mj_ins_may_read_frame_slots(ir, ins);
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
    if (mj_ins_may_read_frame_slots(ir, ins) ||
        mj_ins_may_write_frame_slots(ir, ins))
    {
        return 1;
    }
    return 0;
}

/* Append `homes[0..nhomes-1]` to `ir->homes` and attach them to `ir->snaps[g]`.
 * Returns 0 on success, -1 on OOM. */
static int
mj_snap_attach_ir_homes(_PyJitIR *ir, uint16_t g,
                        const _PyJitHome *homes, uint16_t nhomes)
{
    assert(g < _PyJitIR_NSnaps(ir));
    assert(_PyJitIR_Snap(ir, g)->nhomes == 0);
    if (nhomes == 0) {
        return 0;
    }
    return _PyJitIR_SetSnapHomes(ir, g, homes, nhomes);
}

typedef struct {
    uint16_t nhomes;
    _PyJitHome homes[MJ_SNAP_MAX_HOMES];
    MJSnapHome meta[MJ_SNAP_MAX_HOMES];
    _PyJitRef owners[MJ_SNAP_MAX_HOMES];
} MJSnapGuardBuf;

static void
mj_snap_build_block_barriers(const MJMethod *m, JitBlockId bid,
                             const uint64_t *kz_in,
                             int nfixed, int nslots,
                             uint8_t *zero_load, uint8_t *is_barrier,
                             uint8_t *store_starts_zero, uint8_t *decisions,
                             uint32_t *io_nskipped)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    MJBlockSlotMasks masks = _PyMethodCfg_SlotMasks(m, bid);
    uint32_t nins = sp.n;
    int has_close = 0;
    for (uint32_t k = 0; k < nins; k++) {
        if (sp.ins[k].op == _PyJIT_OP_own_Close) {
            has_close = 1;
            break;
        }
    }
    _PyJitFacts facts;
    int have_facts = 0;
    if (has_close && _PyJitFacts_Build(&facts, ir) == 0) {
        have_facts = 1;
        if ((masks.ints | masks.floats) != 0) {
            for (uint32_t fk = 0; fk < nins; fk++) {
                int fsl = -1;
                if (mj_is_cur_frame_slot_load(ir, &sp.ins[fk], &fsl) &&
                    fsl >= 0 && fsl < 64)
                {
                    if (masks.ints & (UINT64_C(1) << fsl)) {
                        _PyJitFacts_SeedFact(&facts, (_PyJitRef)fk,
                                             _PyJIT_FACT_INLINE_INT);
                    }
                    else if (masks.floats & (UINT64_C(1) << fsl)) {
                        _PyJitFacts_SeedFact(&facts, (_PyJitRef)fk,
                                             _PyJIT_FACT_INLINE_FLOAT);
                    }
                }
            }
        }
    }
    uint64_t cur_kz[2] = {
        (kz_in != NULL) ? kz_in[0] : 0,
        (kz_in != NULL) ? kz_in[1] : 0,
    };
    for (uint32_t k = 0; k < nins; k++) {
        const _PyJitIns *ins = &sp.ins[k];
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
            ir, sp, masks, have_facts ? &facts : NULL, k, zero_load);
        if (ins->op == _PyJIT_OP_own_Close &&
            ins->snap == _PyJIT_NO_SNAP &&
            mj_snap_close_noop_kind(ir, sp, masks, have_facts ? &facts : NULL,
                                    k, zero_load) == 2)
        {
            decisions[k] = MJ_STORE_ELIDED_REDUNDANT;
            (*io_nskipped)++;
        }
        if (nfixed < nslots) {
            _PyMethodOpt_KnownZeroTransferIns(ir, ins, nfixed, cur_kz);
        }
    }
}

static int
mj_snap_scan_block(const MJMethod *m, JitBlockId bid, int nfixed, int nslots,
                   int *out_can_defer_snaps)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint16_t nguards = _PyMethodCfg_NumGuards(m, bid);
    uint32_t nins = sp.n;
    int has_temp_store = 0;
    int has_any_store = 0;
    int has_close = 0;
    int has_owned = 0;
    int can_defer_snaps = (nguards == _PyJitIR_NSnaps(ir) &&
                           nguards <= MJ_MAX_BLOCK_GUARDS &&
                           nfixed < nslots);
    int32_t guard_at[MJ_MAX_BLOCK_GUARDS];
    if (can_defer_snaps) {
        for (uint16_t g = 0; g < nguards; g++) {
            if (_PyMethodCfg_GuardSnap(m, bid, g)->nhomes != 0) {
                can_defer_snaps = 0;
                break;
            }
            guard_at[g] = -1;
        }
    }
    for (uint32_t k = 0; k < nins; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (can_defer_snaps && ins->snap != _PyJIT_NO_SNAP) {
            if (ins->snap >= nguards || guard_at[ins->snap] >= 0) {
                can_defer_snaps = 0;
            }
            else {
                guard_at[ins->snap] = (int32_t)k;
            }
        }
        if (ins->rep == _PyJIT_REP_WORD && ins->own == _PyJIT_OWN_OWNED) {
            has_owned = 1;
        }
        if (ins->op == _PyJIT_OP_own_Close) {
            has_close = 1;
        }
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            has_any_store = 1;
            if (sl >= nfixed && sl < nslots) {
                has_temp_store = 1;
            }
        }
    }
    *out_can_defer_snaps = can_defer_snaps;
    return (can_defer_snaps && has_temp_store) || has_close ||
           (has_owned && has_any_store);
}

static int
mj_snap_close_aliases_val(JitInsSpan sp, const _PyJitIns *jins,
                          uint32_t k, _PyJitRef val_k, _PyJitRef val_owner,
                          const _PyJitRef *owner_of)
{
    if (jins->op != _PyJIT_OP_own_Close || jins->nargs < 1) {
        return 0;
    }
    _PyJitRef cv = _PyJitSpan_Operands(sp, jins)[0];
    if (cv == val_k) {
        return 1;
    }
    if (val_owner != _PyJIT_NO_REF &&
        ((cv < k && owner_of[cv] == val_owner) ||
         (cv >= k && cv < sp.n &&
          sp.ins[cv].op == _PyJIT_OP_val_FromObject)))
    {
        return 1;
    }
    return 0;
}

static int
mj_snap_guard_has_owner(const MJSnapGuardBuf *gb, _PyJitRef owner)
{
    if (owner == _PyJIT_NO_REF) {
        return 0;
    }
    for (uint16_t i = 0; i < gb->nhomes; i++) {
        if (gb->owners[i] == owner) {
            return 1;
        }
    }
    return 0;
}

/* Look forward from temp-slot store `k` to `sl` for the next store `k_next`
 * to `sl` before any barrier, load of `sl`, aliasing close, or guard home
 * capacity/owner collision. Returns `k_next`, or `UINT32_MAX` if `k` cannot
 * be deferred. */
static uint32_t
mj_snap_find_defer_target(const _PyJitIR *ir, JitInsSpan sp,
                          const uint8_t *is_barrier,
                          const _PyJitRef *owner_of, const MJSnapGuardBuf *gbuf,
                          uint32_t k, int sl, _PyJitRef val_k,
                          _PyJitRef val_owner, int starts_zero, int val_is_zero)
{
    uint32_t nins = sp.n;
    for (uint32_t j = k + 1; j < nins; j++) {
        if (is_barrier[j]) {
            return UINT32_MAX;
        }
        const _PyJitIns *jins = &sp.ins[j];
        int jsl = -1;
        if (mj_is_cur_frame_slot_load(ir, jins, &jsl) && jsl == sl) {
            return UINT32_MAX;
        }
        if (mj_is_cur_frame_slot_store(ir, jins, &jsl) && jsl == sl) {
            return j;
        }
        if (mj_snap_close_aliases_val(sp, jins, k, val_k, val_owner, owner_of)) {
            return UINT32_MAX;
        }
        if (jins->snap != _PyJIT_NO_SNAP) {
            uint16_t g = jins->snap;
            if (gbuf == NULL || gbuf[g].nhomes >= MJ_SNAP_MAX_HOMES ||
                (!(starts_zero && val_is_zero) &&
                 mj_snap_guard_has_owner(&gbuf[g], val_owner)))
            {
                return UINT32_MAX;
            }
        }
    }
    return UINT32_MAX;
}

static int
mj_snap_commit_block_plan(MJMethod *m, JitBlockId bid,
                          const MJSnapGuardBuf *gbuf,
                          uint8_t *decisions, uint8_t *store_flags,
                          uint32_t nskipped, uint32_t ncommits,
                          uint32_t total_homes, MJSnapBlockPlan *bp)
{
    _PyJitIR *ir = _PyMethodCfg_BlockIRMut(m, bid);
    uint16_t nguards = _PyMethodCfg_NumGuards(m, bid);
    MJSnapHome *flat_homes = NULL;
    if (total_homes > 0) {
        flat_homes = _PyJitZone_Alloc(
            &m->zone, (size_t)total_homes * sizeof(MJSnapHome));
        if (flat_homes == NULL) {
            return -1;
        }
        uint32_t hpos = 0;
        for (uint16_t g = 0; g < nguards; g++) {
            if (gbuf[g].nhomes == 0) {
                continue;
            }
            if (mj_snap_attach_ir_homes(ir, g, gbuf[g].homes,
                                        gbuf[g].nhomes) < 0)
            {
                return -1;
            }
            memcpy(&flat_homes[hpos], gbuf[g].meta,
                   (size_t)gbuf[g].nhomes * sizeof(MJSnapHome));
            hpos += gbuf[g].nhomes;
        }
        assert(hpos == total_homes);
    }

    bp->decisions = decisions;
    bp->store_flags = store_flags;
    bp->homes = flat_homes;
    bp->nhomes = total_homes;
    bp->homes_cap = total_homes;
    bp->nskipped = nskipped;
    bp->ncommits = ncommits;
    bp->has_snaps = (uint8_t)(total_homes > 0);
    return 0;
}

/* ---- Single-pass typed store decision & snapshot home planner ---- */

int
_PyMethodJit_PlanSnapBlock(MJMethod *m, JitBlockId bid, const uint64_t *kz_in,
                           int nfixed, int nslots, MJSnapBlockPlan *bp)
{
    _PyJitIR *ir = _PyMethodCfg_BlockIRMut(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint16_t nguards = _PyMethodCfg_NumGuards(m, bid);
    uint32_t nins = sp.n;
    assert(nguards == _PyJitIR_NSnaps(ir));
    if (_PyMethodCfg_IsCold(m, bid) || nins == 0) {
        return 0;
    }
    int can_defer_snaps = 0;
    if (!mj_snap_scan_block(m, bid, nfixed, nslots, &can_defer_snaps)) {
        return 0;
    }
    if (kz_in == NULL) {
        can_defer_snaps = 0;
    }

    uint8_t *zero_load = _PyJitZone_Alloc(&m->zone, (size_t)nins);
    uint8_t *is_barrier = _PyJitZone_Alloc(&m->zone, (size_t)nins);
    uint8_t *store_starts_zero = _PyJitZone_Alloc(&m->zone, (size_t)nins);
    uint8_t *decisions = _PyJitZone_Alloc(&m->zone, (size_t)nins);
    uint8_t *store_flags = _PyJitZone_Alloc(&m->zone, (size_t)nins);
    MJSnapGuardBuf *gbuf = (can_defer_snaps && nguards > 0)
        ? _PyJitZone_Alloc(&m->zone, (size_t)nguards * sizeof(MJSnapGuardBuf))
        : NULL;
    if (zero_load == NULL || is_barrier == NULL || store_starts_zero == NULL ||
        decisions == NULL || store_flags == NULL ||
        (can_defer_snaps && nguards > 0 && gbuf == NULL))
    {
        return -1;
    }
    memset(zero_load, 0, (size_t)nins);
    memset(is_barrier, 0, (size_t)nins);
    memset(store_starts_zero, 0, (size_t)nins);
    memset(decisions, MJ_STORE_NORMAL, (size_t)nins);
    memset(store_flags, 0, (size_t)nins);
    if (gbuf != NULL) {
        memset(gbuf, 0, (size_t)nguards * sizeof(MJSnapGuardBuf));
    }

    uint32_t nskipped = 0;
    uint32_t ncommits = 0;
    uint32_t total_homes = 0;
    int any_store_flags = 0;
    mj_snap_build_block_barriers(m, bid, kz_in, nfixed, nslots,
                                 zero_load, is_barrier, store_starts_zero,
                                 decisions, &nskipped);

    uint8_t slot_chain_zero[MJ_DEAD_STORE_SLOTS];
    uint8_t slot_in_chain[MJ_DEAD_STORE_SLOTS];
    uint8_t slot_has_deferred[MJ_DEAD_STORE_SLOTS];
    _PyJitRef slot_owner[MJ_DEAD_STORE_SLOTS];
    memset(slot_chain_zero, 0, sizeof(slot_chain_zero));
    memset(slot_in_chain, 0, sizeof(slot_in_chain));
    memset(slot_has_deferred, 0, sizeof(slot_has_deferred));
    for (int s = 0; s < MJ_DEAD_STORE_SLOTS; s++) {
        slot_owner[s] = _PyJIT_NO_REF;
    }
    _PyJitRef owner_stack[512];
    _PyJitRef *owner_of = (nins <= 512)
        ? owner_stack
        : _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(_PyJitRef));
    if (owner_of == NULL) {
        return -1;
    }

    for (uint32_t k = 0; k < nins; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        const _PyJitRef *args = _PyJitSpan_Operands(sp, ins);
        if (ins->rep == _PyJIT_REP_WORD && ins->own == _PyJIT_OWN_OWNED) {
            owner_of[k] = (_PyJitRef)k;
        }
        else if ((ins->op == _PyJIT_OP_val_AsObject ||
                  ins->op == _PyJIT_OP_val_FromObject) &&
                 ins->nargs == 1 && args[0] < k)
        {
            owner_of[k] = owner_of[args[0]];
        }
        else {
            owner_of[k] = _PyJIT_NO_REF;
        }
        if (ins->op == _PyJIT_OP_frame_SlotAddr ||
            (ins->op == _PyJIT_OP_obj_AddressAt &&
             ins->field == _PyJIT_FIELD_Frame_slots))
        {
            if (ins->op == _PyJIT_OP_obj_AddressAt &&
                ins->imm >= 0 && ins->imm < MJ_DEAD_STORE_SLOTS) {
                slot_owner[ins->imm] = _PyJIT_NO_REF;
            }
            else {
                for (int s = 0; s < MJ_DEAD_STORE_SLOTS; s++) {
                    slot_owner[s] = _PyJIT_NO_REF;
                }
            }
        }
        if (is_barrier[k]) {
            for (int s = nfixed; s < nslots; s++) {
                assert(!slot_in_chain[s]);
                assert(!slot_has_deferred[s]);
            }
            memset(slot_in_chain, 0, sizeof(slot_in_chain));
            memset(slot_chain_zero, 0, sizeof(slot_chain_zero));
            memset(slot_has_deferred, 0, sizeof(slot_has_deferred));
            continue;
        }
        int sl = -1;
        if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
            if (sl >= 0 && sl < MJ_DEAD_STORE_SLOTS) {
                slot_owner[sl] = _PyJIT_NO_REF;
            }
            if (sl >= nfixed && sl < nslots) {
                assert(!slot_in_chain[sl]);
                assert(!slot_has_deferred[sl]);
                slot_in_chain[sl] = 0;
                slot_chain_zero[sl] = 0;
                slot_has_deferred[sl] = 0;
            }
            continue;
        }
        if (!mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            continue;
        }

        _PyJitRef val_k = args[1];
        _PyJitRef val_owner = (val_k < k) ? owner_of[val_k] : _PyJIT_NO_REF;
        int reclaims_owner = (sl >= 0 && sl < MJ_DEAD_STORE_SLOTS &&
                              slot_owner[sl] != _PyJIT_NO_REF &&
                              slot_owner[sl] != val_owner);
        if (val_owner != _PyJIT_NO_REF) {
            store_flags[k] |= MJ_STORE_F_TRANSFERS_OWNED;
            any_store_flags = 1;
        }
        if (reclaims_owner) {
            store_flags[k] |= MJ_STORE_F_RECLAIMS_OWNED;
            any_store_flags = 1;
        }

        if (!can_defer_snaps || sl < nfixed || sl >= nslots ||
            val_k >= k || sp.ins[val_k].rep != _PyJIT_REP_WORD ||
            ins->snap != _PyJIT_NO_SNAP)
        {
            int has_def = (sl >= nfixed && sl < nslots && slot_has_deferred[sl]);
            if (has_def || reclaims_owner) {
                decisions[k] = MJ_STORE_COMMIT_POINT;
                if (has_def) {
                    store_flags[k] |= MJ_STORE_F_DEFERRED_COMMIT;
                    any_store_flags = 1;
                }
                ncommits++;
            }
            if (sl >= nfixed && sl < nslots) {
                slot_in_chain[sl] = 0;
                slot_chain_zero[sl] = 0;
                slot_has_deferred[sl] = 0;
            }
            if (sl >= 0 && sl < MJ_DEAD_STORE_SLOTS) {
                slot_owner[sl] = val_owner;
            }
            continue;
        }

        int val_is_zero = (sp.ins[val_k].op == _PyJIT_OP_core_Const &&
                           sp.ins[val_k].imm == 0);
        int starts_zero = slot_in_chain[sl]
            ? (int)slot_chain_zero[sl]
            : (int)store_starts_zero[k];

        uint32_t k_next = reclaims_owner
            ? UINT32_MAX
            : mj_snap_find_defer_target(ir, sp, is_barrier, owner_of, gbuf,
                                        k, sl, val_k, val_owner,
                                        starts_zero, val_is_zero);

        if (k_next != UINT32_MAX) {
            if (starts_zero && val_is_zero) {
                decisions[k] = MJ_STORE_ELIDED_REDUNDANT;
                nskipped++;
                slot_in_chain[sl] = 1;
                slot_chain_zero[sl] = 1;
                slot_has_deferred[sl] = 0;
            }
            else {
                for (uint32_t j = k + 1; j < k_next; j++) {
                    const _PyJitIns *jins = &sp.ins[j];
                    if (jins->snap == _PyJIT_NO_SNAP) {
                        continue;
                    }
                    uint16_t g = jins->snap;
                    assert(gbuf[g].nhomes < MJ_SNAP_MAX_HOMES);
                    uint16_t idx = gbuf[g].nhomes++;
                    gbuf[g].homes[idx] = (_PyJitHome){
                        .slot = (uint16_t)sl,
                        .frame = 0,
                        .restore = _PyJIT_RESTORE_STORE,
                        .value = val_k,
                    };
                    gbuf[g].meta[idx] = (MJSnapHome){
                        .guard = g,
                        .slot = (uint16_t)sl,
                        .val = val_k,
                        .src_store = (_PyJitRef)k,
                        .owned = (uint8_t)(val_owner != _PyJIT_NO_REF),
                    };
                    gbuf[g].owners[idx] = val_owner;
                    total_homes++;
                }
                decisions[k] = MJ_STORE_DEFERRED_TO_SNAP;
                nskipped++;
                slot_in_chain[sl] = 1;
                slot_chain_zero[sl] = (uint8_t)starts_zero;
                slot_has_deferred[sl] = 1;
            }
        }
        else if (!reclaims_owner && val_is_zero &&
                 slot_in_chain[sl] && slot_chain_zero[sl])
        {
            decisions[k] = MJ_STORE_ELIDED_REDUNDANT;
            nskipped++;
            slot_in_chain[sl] = 0;
            slot_chain_zero[sl] = 0;
            slot_has_deferred[sl] = 0;
        }
        else {
            if (slot_has_deferred[sl] || reclaims_owner) {
                decisions[k] = MJ_STORE_COMMIT_POINT;
                if (slot_has_deferred[sl]) {
                    store_flags[k] |= MJ_STORE_F_DEFERRED_COMMIT;
                    any_store_flags = 1;
                }
                ncommits++;
            }
            slot_in_chain[sl] = 0;
            slot_chain_zero[sl] = 0;
            slot_has_deferred[sl] = 0;
            slot_owner[sl] = val_owner;
        }
    }

    for (int s = nfixed; s < nslots; s++) {
        assert(!slot_in_chain[s]);
        assert(!slot_has_deferred[s]);
    }

    if (nskipped == 0 && ncommits == 0 && !any_store_flags) {
        return 0;
    }

    return mj_snap_commit_block_plan(m, bid, gbuf, decisions, store_flags,
                                     nskipped, ncommits, total_homes, bp);
}

int
_PyMethodSnap_BuildPlan(MJMethod *m, const uint8_t *reachable,
                        int32_t w0_entry_block, MJSnapPlan *plan)
{
    memset(plan, 0, sizeof(*plan));
    if (m->tier == MJ_TIER_BASELINE || m->code == NULL || _PyMethodCfg_NumBlocks(m) == 0) {
        return 0;
    }
    int nfixed = _PyCode_IRFixed(m->code);
    const _PyCodeIR *cir = _PyCode_IR(m->code);
    int nslots = (cir != NULL) ? (int)cir->nslots : 0;
    if (nslots > MJ_DEAD_STORE_SLOTS) {
        nslots = MJ_DEAD_STORE_SLOTS;
    }
    if (nfixed < 0 || nslots <= 0) {
        return 0;
    }

    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    /* Fast exit if no reachable hot block has any IR instructions. */
    int any_cand = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (reachable[bi] && !_PyMethodCfg_IsCold(m, bid) &&
            _PyJitIR_NIns(_PyMethodCfg_BlockIR(m, bid)) > 0)
        {
            any_cand = 1;
            break;
        }
    }
    if (!any_cand) {
        return 0;
    }

    MJSnapBlockPlan *blocks = _PyJitZone_ReserveArray(
        &m->zone, nb, sizeof(MJSnapBlockPlan));
    if (blocks == NULL) {
        return -1;
    }

    uint64_t (*kz_in)[2] = NULL;
    if (nfixed < nslots) {
        kz_in = _PyMethodOpt_ComputeKnownZero(
            m, reachable, nb, w0_entry_block, NULL, nfixed, nslots);
        if (kz_in == NULL) {
            return -1;
        }
    }

    for (uint32_t bi = 0; bi < nb; bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (!reachable[bi] || _PyMethodCfg_IsCold(m, bid)) {
            continue;
        }
        const uint64_t *blk_kz = (kz_in != NULL) ? kz_in[bi] : NULL;
        if (_PyMethodJit_PlanSnapBlock(m, bid, blk_kz,
                                       nfixed, nslots, &blocks[bi]) < 0)
        {
            return -1;
        }
    }

    plan->blocks = blocks;
    plan->nblocks = nb;
    plan->nfixed = nfixed;
    _PyMethodSnap_VerifyPlan(m, reachable, plan);
    return 0;
}

int
_PyMethodSnap_MarkCommitPoint(MJMethod *m, MJSnapPlan *plan,
                              uint32_t bi, uint32_t ins, uint8_t extra_flags)
{
    if (m == NULL || plan == NULL || bi >= _PyMethodCfg_NumBlocks(m)) {
        return 0;
    }
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, jit_block_id((int32_t)bi));
    uint32_t nins = (ir != NULL) ? _PyJitIR_NIns(ir) : 0u;
    if (ir == NULL || ins >= nins) {
        return 0;
    }
    if (plan->blocks == NULL) {
        MJSnapBlockPlan *blocks = _PyJitZone_ReserveArray(
            &m->zone, _PyMethodCfg_NumBlocks(m), sizeof(MJSnapBlockPlan));
        if (blocks == NULL) {
            return -1;
        }
        plan->blocks = blocks;
        plan->nblocks = _PyMethodCfg_NumBlocks(m);
        plan->nfixed = (m->code != NULL) ? _PyCode_IRFixed(m->code) : 0;
    }
    if (bi >= plan->nblocks) {
        return 0;
    }
    MJSnapBlockPlan *bp = &plan->blocks[bi];
    if (bp->decisions == NULL) {
        bp->decisions = _PyJitZone_Alloc(&m->zone, (size_t)nins);
        if (bp->decisions == NULL) {
            return -1;
        }
        memset(bp->decisions, MJ_STORE_NORMAL, (size_t)nins);
    }
    if (bp->store_flags == NULL) {
        bp->store_flags = _PyJitZone_Alloc(&m->zone, (size_t)nins);
        if (bp->store_flags == NULL) {
            return -1;
        }
        memset(bp->store_flags, 0, (size_t)nins);
    }
    assert(!mj_store_decision_is_skipped((MJStoreDecision)bp->decisions[ins]));
    if (bp->decisions[ins] != MJ_STORE_COMMIT_POINT) {
        bp->decisions[ins] = MJ_STORE_COMMIT_POINT;
        bp->ncommits++;
    }
    bp->store_flags[ins] |= extra_flags;
    return 0;
}

int
_PyMethodSnap_AppendCarryHome(MJMethod *m, MJSnapPlan *plan,
                              uint32_t bi, uint16_t guard,
                              uint16_t slot, _PyJitRef val)
{
    if (m == NULL || plan == NULL || bi >= _PyMethodCfg_NumBlocks(m)) {
        return -1;
    }
    if (plan->blocks == NULL) {
        MJSnapBlockPlan *blocks = _PyJitZone_ReserveArray(
            &m->zone, _PyMethodCfg_NumBlocks(m), sizeof(MJSnapBlockPlan));
        if (blocks == NULL) {
            return -1;
        }
        plan->blocks = blocks;
        plan->nblocks = _PyMethodCfg_NumBlocks(m);
        plan->nfixed = (m->code != NULL) ? _PyCode_IRFixed(m->code) : 0;
    }
    if (bi >= plan->nblocks) {
        return -1;
    }
    MJSnapBlockPlan *bp = &plan->blocks[bi];
    if (bp->nhomes == bp->homes_cap) {
        uint32_t want = bp->homes_cap ? bp->homes_cap * 2u : 8u;
        MJSnapHome *more = _PyJitZone_Grow(
            &m->zone, bp->homes,
            (size_t)bp->homes_cap * sizeof(MJSnapHome),
            (size_t)want * sizeof(MJSnapHome));
        if (more == NULL) {
            return -1;
        }
        bp->homes = more;
        bp->homes_cap = want;
    }
    bp->homes[bp->nhomes++] = (MJSnapHome){
        .guard = guard,
        .slot = slot,
        .val = val,
        .src_store = _PyJIT_NO_REF,
        .owned = 0,
    };
    bp->has_snaps = 1;
    return 0;
}

/* ---- Direct V60/V66 invariant verifier against MJStoreDecision & MJSnapHome ---- */

#if !defined(NDEBUG) || defined(Py_DEBUG)

static void
mj_snap_verify_block_plan(const MJMethod *m, JitBlockId bid,
                          const MJSnapBlockPlan *bp,
                          int nfixed, int nslots)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint16_t nguards = _PyMethodCfg_NumGuards(m, bid);
    uint32_t nins = sp.n;
    if (bp->decisions == NULL) {
        assert(bp->nskipped == 0);
        assert(bp->ncommits == 0);
        assert(bp->nhomes == 0);
        assert(!bp->has_snaps);
        return;
    }

    _PyJitRef owner_stack[512];
    _PyJitRef *owner_of = (nins <= 512)
        ? owner_stack
        : PyMem_RawMalloc((size_t)nins * sizeof(_PyJitRef));
    if (owner_of == NULL) {
        return;
    }
    for (uint32_t k = 0; k < nins; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        const _PyJitRef *args = _PyJitSpan_Operands(sp, ins);
        if (ins->rep == _PyJIT_REP_WORD && ins->own == _PyJIT_OWN_OWNED) {
            owner_of[k] = (_PyJitRef)k;
        }
        else if ((ins->op == _PyJIT_OP_val_AsObject ||
                  ins->op == _PyJIT_OP_val_FromObject) &&
                 ins->nargs == 1 && args[0] < k)
        {
            owner_of[k] = owner_of[args[0]];
        }
        else {
            owner_of[k] = _PyJIT_NO_REF;
        }
    }

    uint32_t seen_skipped = 0;
    uint32_t seen_commits = 0;
    for (uint32_t k = 0; k < nins; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        MJStoreDecision dec = (MJStoreDecision)bp->decisions[k];
        uint8_t sflags = (bp->store_flags != NULL) ? bp->store_flags[k] : 0;
        assert(dec <= MJ_STORE_ELIDED_REDUNDANT);
        int is_skip = mj_store_decision_is_skipped(dec);
        if (is_skip) {
            seen_skipped++;
            assert(ins->snap == _PyJIT_NO_SNAP);
        }

        if (dec == MJ_STORE_COMMIT_POINT) {
            int sl = -1;
            seen_commits++;
            assert(mj_is_cur_frame_slot_store(ir, ins, &sl));
            assert((sflags & (MJ_STORE_F_DEFERRED_COMMIT |
                              MJ_STORE_F_RECLAIMS_OWNED)) != 0);
        }
        else if (dec == MJ_STORE_ELIDED_REDUNDANT) {
            if (ins->op != _PyJIT_OP_own_Close) {
                int sl = -1;
                assert(mj_is_cur_frame_slot_store(ir, ins, &sl));
                assert(sl >= nfixed && sl < nslots);
                _PyJitRef val_k = _PyJitSpan_Operands(sp, ins)[1];
                assert(val_k < k);
                assert(sp.ins[val_k].op == _PyJIT_OP_core_Const &&
                       sp.ins[val_k].imm == 0);
                assert((sflags & (MJ_STORE_F_TRANSFERS_OWNED |
                                  MJ_STORE_F_RECLAIMS_OWNED)) == 0);
            }
        }
        else if (dec == MJ_STORE_DEFERRED_TO_SNAP) {
            int sl = -1;
            assert(mj_is_cur_frame_slot_store(ir, ins, &sl));
            assert(sl >= nfixed && sl < nslots);
            assert((sflags & MJ_STORE_F_RECLAIMS_OWNED) == 0);
            _PyJitRef val_k = _PyJitSpan_Operands(sp, ins)[1];
            assert(val_k < k && sp.ins[val_k].rep == _PyJIT_REP_WORD);
            _PyJitRef val_owner = owner_of[val_k];

            /* Every MJ_STORE_DEFERRED_TO_SNAP must have a live cold MJSnapHome
             * at every intervening guard before the next store to `sl`, and
             * must not have an intervening load of `sl` or aliasing own.Close. */
            uint32_t k_next = UINT32_MAX;
            for (uint32_t j = k + 1; j < nins; j++) {
                const _PyJitIns *jins = &sp.ins[j];
                int jsl = -1;
                if (mj_is_cur_frame_slot_load(ir, jins, &jsl)) {
                    assert(jsl != sl);
                }
                if (mj_is_cur_frame_slot_store(ir, jins, &jsl) && jsl == sl) {
                    k_next = j;
                    break;
                }
                assert(!mj_snap_close_aliases_val(
                    sp, jins, k, val_k, val_owner, owner_of));
                if (jins->snap != _PyJIT_NO_SNAP) {
                    uint16_t g = jins->snap;
                    assert(g < nguards);
                    int found_meta = 0;
                    for (uint32_t hi = 0; hi < bp->nhomes; hi++) {
                        const MJSnapHome *mh = &bp->homes[hi];
                        if (mh->guard == g && mh->slot == (uint16_t)sl) {
                            assert(!found_meta);
                            assert(mh->val == val_k);
                            assert(mh->src_store == (_PyJitRef)k);
                            assert(mh->owned == (uint8_t)(val_owner != _PyJIT_NO_REF));
                            found_meta = 1;
                        }
                    }
                    assert(found_meta);
                    const _PyJitSnap *s = _PyMethodCfg_GuardSnap(m, bid, g);
                    const _PyJitHome *shomes = _PyJitIR_SnapHomes(ir, g);
                    int found_ir = 0;
                    for (uint32_t hi = 0; hi < s->nhomes; hi++) {
                        const _PyJitHome *ih = &shomes[hi];
                        if (ih->slot == (uint16_t)sl) {
                            assert(!found_ir);
                            assert(ih->value == val_k);
                            assert(ih->restore == _PyJIT_RESTORE_STORE);
                            found_ir = 1;
                        }
                    }
                    assert(found_ir);
                }
            }
            assert(k_next != UINT32_MAX);

            /* Follow deferred chain to its terminal store: must be either an
             * MJ_STORE_COMMIT_POINT (with DEFERRED_COMMIT) or a known-zero
             * MJ_STORE_ELIDED_REDUNDANT resolution. */
            uint32_t cur = k_next;
            while ((MJStoreDecision)bp->decisions[cur] == MJ_STORE_DEFERRED_TO_SNAP) {
                uint32_t nxt = UINT32_MAX;
                for (uint32_t j = cur + 1; j < nins; j++) {
                    int jsl = -1;
                    if (mj_is_cur_frame_slot_store(ir, &sp.ins[j], &jsl) &&
                        jsl == sl)
                    {
                        nxt = j;
                        break;
                    }
                }
                assert(nxt != UINT32_MAX);
                cur = nxt;
            }
            MJStoreDecision end_dec = (MJStoreDecision)bp->decisions[cur];
            assert(end_dec == MJ_STORE_COMMIT_POINT ||
                   end_dec == MJ_STORE_ELIDED_REDUNDANT);
            if (end_dec == MJ_STORE_COMMIT_POINT) {
                assert((bp->store_flags[cur] & MJ_STORE_F_DEFERRED_COMMIT) != 0);
            }
        }
    }

    assert(seen_skipped == bp->nskipped);
    assert(seen_commits == bp->ncommits);
    assert(bp->has_snaps == (uint8_t)(bp->nhomes > 0));

    /* Verify MJSnapHome records directly: exact ownership metadata, unique
     * (guard, slot) entries, and single-owner balance per guard. */
    for (uint32_t hi = 0; hi < bp->nhomes; hi++) {
        const MJSnapHome *mh = &bp->homes[hi];
        assert(mh->guard < nguards);
        assert((int)mh->slot >= nfixed && (int)mh->slot < nslots);
        assert(mh->val < nins && sp.ins[mh->val].rep == _PyJIT_REP_WORD);
        _PyJitRef ho = owner_of[mh->val];
        assert(mh->owned == (uint8_t)(ho != _PyJIT_NO_REF));
        if (mh->src_store != _PyJIT_NO_REF) {
            assert(mh->src_store < nins);
            assert((MJStoreDecision)bp->decisions[mh->src_store] ==
                   MJ_STORE_DEFERRED_TO_SNAP);
        }
        for (uint32_t hj = hi + 1; hj < bp->nhomes; hj++) {
            const MJSnapHome *mh2 = &bp->homes[hj];
            if (mh2->guard != mh->guard) {
                continue;
            }
            assert(mh2->slot != mh->slot);
            if (mh->owned && mh2->owned) {
                assert(owner_of[mh2->val] != ho);
            }
        }
    }

    if (owner_of != owner_stack) {
        PyMem_RawFree(owner_of);
    }
}

void
_PyMethodSnap_VerifyPlan(const MJMethod *m, const uint8_t *reachable,
                         const MJSnapPlan *plan)
{
    if (m == NULL || reachable == NULL || plan == NULL ||
        plan->blocks == NULL || m->code == NULL)
    {
        return;
    }
    const _PyCodeIR *cir = _PyCode_IR(m->code);
    int nslots = (cir != NULL) ? (int)cir->nslots : 0;
    if (nslots > MJ_DEAD_STORE_SLOTS) {
        nslots = MJ_DEAD_STORE_SLOTS;
    }
    uint32_t limit = _PyMethodCfg_NumBlocks(m) < plan->nblocks ? _PyMethodCfg_NumBlocks(m) : plan->nblocks;
    for (uint32_t bi = 0; bi < limit; bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (!reachable[bi] || _PyMethodCfg_IsCold(m, bid)) {
            continue;
        }
        mj_snap_verify_block_plan(m, bid, &plan->blocks[bi],
                                  plan->nfixed, nslots);
    }
}

#endif  /* !NDEBUG || Py_DEBUG */

/* ---- Liveness extension and debug invariant verification ---- */

void
_PyMethodSnap_ExtendLiveness(const MJMethod *m, JitBlockId bid, uint32_t *end,
                             uint16_t *uses, int nfixed)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    if (ir == NULL || _PyJitIR_NIns(ir) == 0 || _PyJitIR_NHomes(ir) == 0) {
        return;
    }
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t nins = sp.n;
    for (uint32_t k = 0; k < nins; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->snap == _PyJIT_NO_SNAP) {
            continue;
        }
        const _PyJitSnap *s = _PyMethodCfg_GuardSnap(m, bid, ins->snap);
        if (s->nhomes == 0) {
            continue;
        }
        /* Keep every snapshot home value live strictly past `k` (k + 1, capped
         * at nins) so checked MACHINE ops (AddChecked, FloatWord, etc.) never
         * reuse or overwrite a snapshot home's register before branching to
         * the guard exit stub. */
        uint32_t live_until = (k + 1u < nins) ? (k + 1u) : nins;
        const _PyJitHome *shomes = _PyJitIR_SnapHomes(ir, ins->snap);
        for (uint32_t h = 0; h < s->nhomes; h++) {
            const _PyJitHome *hm = &shomes[h];
            _PyJitRef v = hm->value;
            assert(v < k);
            assert(hm->frame == 0);
            assert(hm->restore == _PyJIT_RESTORE_STORE);
            assert((int)hm->slot >= nfixed && hm->slot < MJ_DEAD_STORE_SLOTS);
            assert(sp.ins[v].rep == _PyJIT_REP_WORD);
            if (end[v] < live_until) {
                end[v] = live_until;
            }
            if (uses[v] == 0) {
                uses[v] = 1;
            }
            assert(sp.ins[v].op == _PyJIT_OP_core_Const || end[v] > k);
        }
    }
    (void)nfixed;
}

/* ---- Lowering-time exit capture and cold materialization stubs ---- */

MJSnapCaptured *
_PyMethodSnap_AllocCaptured(_PyJitCodegen *c, _PyJitZone *zone,
                            const MJMethod *m, JitBlockId bid,
                            const MJSnapPlan *plan)
{
    uint16_t nguards = _PyMethodCfg_NumGuards(m, bid);
    if (plan == NULL || plan->blocks == NULL ||
        (uint32_t)bid.v >= plan->nblocks || !plan->blocks[bid.v].has_snaps ||
        nguards == 0)
    {
        return NULL;
    }
    MJSnapCaptured *buf = _PyJitZone_Alloc(
        zone, (size_t)nguards * sizeof(MJSnapCaptured));
    if (buf == NULL) {
        _PyJitAsm_Error(&c->a, "out of memory");
        return NULL;
    }
    memset(buf, 0, (size_t)nguards * sizeof(MJSnapCaptured));
    return buf;
}

void
_PyMethodSnap_CaptureExits(const _PyJitCodegen *c, const MJMethod *m,
                           JitBlockId bid, uint32_t k, int first_exit,
                           int prev_nexits, int cur_nexits, int nfixed,
                           MJSnapCaptured *captured)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint16_t nguards = _PyMethodCfg_NumGuards(m, bid);
    for (int ei = prev_nexits; ei < cur_nexits; ei++) {
        int rel = ei - first_exit;
        if (rel < 0 || rel >= (int)nguards) {
            continue;
        }
        uint16_t g = c->exits[ei].snap;
        const _PyJitSnap *s = _PyMethodCfg_GuardSnap(m, bid, g);
        if (s->nhomes == 0) {
            captured[rel].nhomes = 0;
            continue;
        }
        assert(s->nhomes <= MJ_SNAP_MAX_HOMES);
        MJSnapCaptured *dst = &captured[rel];
        dst->nhomes = (uint16_t)s->nhomes;
        const _PyJitHome *shomes = _PyJitIR_SnapHomes(ir, g);
        for (uint32_t h = 0; h < s->nhomes; h++) {
            const _PyJitHome *hm = &shomes[h];
            _PyJitRef v = hm->value;
            assert(v < k);
            assert((int)hm->slot >= nfixed && hm->slot < MJ_DEAD_STORE_SLOTS);
            assert(hm->restore == _PyJIT_RESTORE_STORE);
            MJSnapEmitHome eh;
            memset(&eh, 0, sizeof(eh));
            eh.slot = hm->slot;
            eh.restore = hm->restore;
            if (sp.ins[v].op == _PyJIT_OP_core_Const) {
                eh.is_const = 1;
                eh.const_val = sp.ins[v].imm;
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
            assert(eh->restore == _PyJIT_RESTORE_STORE);
            _PyMethodTarget_EmitFrameSlotStoreLoc(
                c, eh->slot, eh->loc, eh->is_const, eh->const_val);
        }
        _PyJitTarget_Jump(c, st->tgt_label);
    }
}

#endif  /* _PY_JIT_SUPPORTED */
