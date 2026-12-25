/*
 * Canonical known-zero temporary frame-slot forward must-analysis
 * (_PyMethodOpt_ComputeKnownZero and _PyMethodOpt_KnownZeroTransferIns).
 *
 * Shared by sink_copies.c and snap.c. Routes guard exits at their exact
 * MJBlockEdge.depart_ins index, queries terminator effects via
 * mj_term_effects(), seeds external entries via mj_collect_ext_entries(),
 * fails closed when the worklist budget is exceeded, and verifies fixed-point
 * convergence under debug builds (V64).
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_code.h"            // _PyCode_IRFixed()

#ifdef _PY_JIT_SUPPORTED

#include "opt.h"

typedef struct {
    int depart_ins;
    int32_t target;
} MJKzGuardEdge;

typedef struct {
    const uint8_t *reachable;
    uint32_t *queue;
    uint8_t *in_queue;
    uint32_t cap;
    uint32_t head;
    uint32_t tail;
    uint32_t count;
} MJKzWorklist;

static inline void
mj_kz_wl_push(MJKzWorklist *wl, uint32_t b)
{
    if (wl == NULL || !wl->reachable[b] || wl->in_queue[b]) {
        return;
    }
    wl->in_queue[b] = 1;
    wl->queue[wl->tail] = b;
    wl->tail++;
    if (wl->tail == wl->cap) {
        wl->tail = 0;
    }
    wl->count++;
}

typedef struct {
    int32_t succs[MJ_MAX_CASES];
    int nsuccs;
    MJKzGuardEdge guards[MJ_MAX_BLOCK_GUARDS];
    int nguards;
    uint64_t (*kz_in)[2];
    uint32_t nb;
    MJKzWorklist *wl;
    int changed;
} MJKzEdgeCtx;

static inline void
mj_kz_meet_target(uint64_t (*kz_in)[2], uint32_t nb, int32_t target,
                  const uint64_t src[2], MJKzWorklist *wl, int *changed)
{
    if (target < 0 || (uint32_t)target >= nb) {
        return;
    }
    uint32_t t = (uint32_t)target;
    uint64_t o0 = kz_in[t][0], o1 = kz_in[t][1];
    kz_in[t][0] &= src[0];
    kz_in[t][1] &= src[1];
    if (kz_in[t][0] != o0 || kz_in[t][1] != o1) {
        *changed = 1;
        mj_kz_wl_push(wl, t);
    }
}

static void
mj_kz_collect_edge_cb(const MJBlockEdge *edge, void *vctx)
{
    MJKzEdgeCtx *ec = (MJKzEdgeCtx *)vctx;
    if (edge->target < 0 || (uint32_t)edge->target >= ec->nb) {
        return;
    }
    static const uint64_t empty_kz[2] = {0, 0};
    if (edge->kind == MJ_EDGE_SUCC) {
        if (ec->nsuccs < MJ_MAX_CASES) {
            ec->succs[ec->nsuccs++] = edge->target;
        }
        else {
            mj_kz_meet_target(ec->kz_in, ec->nb, edge->target,
                              empty_kz, ec->wl, &ec->changed);
        }
    }
    else if (edge->kind == MJ_EDGE_GUARD && edge->depart_ins >= 0 &&
             ec->nguards < MJ_MAX_BLOCK_GUARDS)
    {
        int pos = ec->nguards++;
        while (pos > 0 && ec->guards[pos - 1].depart_ins > edge->depart_ins) {
            ec->guards[pos] = ec->guards[pos - 1];
            pos--;
        }
        ec->guards[pos].depart_ins = edge->depart_ins;
        ec->guards[pos].target = edge->target;
    }
    else {
        /* MJ_EDGE_AUX (body-gate diversion, fast-call continuations, etc.) or
         * unattached guard edge (depart_ins < 0): conservatively transfer
         * empty known-zero state. */
        mj_kz_meet_target(ec->kz_in, ec->nb, edge->target,
                          empty_kz, ec->wl, &ec->changed);
    }
}

void
_PyMethodOpt_KnownZeroTransferIns(const _PyJitIR *ir, const _PyJitIns *ins,
                                  int nfixed, uint64_t kz[2])
{
    int sl = -1;
    if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
        if (sl >= nfixed && sl < MJ_DEAD_STORE_SLOTS) {
            JitInsSpan sp = _PyJitIR_Span(ir);
            _PyJitRef val = _PyJitSpan_Operands(sp, ins)[1];
            uint64_t bit = UINT64_C(1) << (sl & 63);
            if (val < sp.n && sp.ins[val].op == _PyJIT_OP_core_Const &&
                sp.ins[val].imm == 0)
            {
                kz[sl >> 6] |= bit;
            }
            else {
                kz[sl >> 6] &= ~bit;
            }
        }
        return;
    }
    if (ins->op == _PyJIT_OP_frame_SlotAddr) {
        kz[0] = 0;
        kz[1] = 0;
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
    if (ins->op == _PyJIT_OP_frame_WriteSlot)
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
         mj_ins_may_write_frame_slots(ir, ins)))
    {
        kz[0] = 0;
        kz[1] = 0;
    }
}

static void
mj_kz_transfer_and_meet(const MJMethod *m, JitBlockId bid, int nfixed,
                        const uint64_t in_kz[2],
                        uint64_t (*kz_in)[2], uint32_t nb,
                        MJKzWorklist *wl, int *changed)
{
    uint64_t out_kz[2] = { in_kz[0], in_kz[1] };
    MJKzEdgeCtx ectx;
    ectx.nsuccs = 0;
    ectx.nguards = 0;
    ectx.kz_in = kz_in;
    ectx.nb = nb;
    ectx.wl = wl;
    ectx.changed = 0;
    _PyMethodCfg_ForEachEdge(m, bid, mj_kz_collect_edge_cb, &ectx);
    *changed |= ectx.changed;

    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    int gi = 0;
    for (uint32_t k = 0; k < sp.n; k++) {
        /* Guard edges depart BEFORE instruction k completes, routed directly
         * via MJBlockEdge.depart_ins. */
        while (gi < ectx.nguards && ectx.guards[gi].depart_ins == (int)k) {
            mj_kz_meet_target(kz_in, nb, ectx.guards[gi].target,
                              out_kz, wl, changed);
            gi++;
        }
        _PyMethodOpt_KnownZeroTransferIns(ir, &sp.ins[k], nfixed, out_kz);
    }
    while (gi < ectx.nguards) {
        static const uint64_t empty_kz[2] = {0, 0};
        mj_kz_meet_target(kz_in, nb, ectx.guards[gi].target,
                          empty_kz, wl, changed);
        gi++;
    }
    MJTermEffects te;
    mj_term_effects(m, bid, &te);
    if (te.writes_all_slots || te.leaves_frame) {
        out_kz[0] = 0;
        out_kz[1] = 0;
    }
    for (int si = 0; si < ectx.nsuccs; si++) {
        mj_kz_meet_target(kz_in, nb, ectx.succs[si], out_kz, wl, changed);
    }
}

uint64_t (*
_PyMethodOpt_ComputeKnownZero(MJMethod *m, const uint8_t *reachable,
                              uint32_t nb, int32_t w0_entry_block,
                              const MJDomTree *dt_opt,
                              int nfixed, int nslots))[2]
{
    uint64_t (*kz_in)[2] = _PyJitZone_ReserveArray(&m->zone, nb, sizeof(uint64_t[2]));
    if (kz_in == NULL) {
        return NULL;
    }
    if (nb == 0) {
        return kz_in;
    }
    uint64_t temp_mask[2] = {0, 0};
    for (int s = nfixed; s < nslots; s++) {
        temp_mask[s >> 6] |= UINT64_C(1) << (s & 63);
    }

    MJDomTree local_dt;
    const MJDomTree *dt = dt_opt;
    if (dt == NULL) {
        /* Only need reachability, external-entry classification (is_must_ext),
         * warm-header marks (is_jw_hdr), and RPO order; skip IDOM, loops,
         * cold-rejoin analysis, and block summaries. */
        memset(&local_dt, 0, sizeof(local_dt));
        if (_PyMethodOpt_DomBuild(m, &local_dt, 0) > 0) {
            dt = &local_dt;
        }
    }
    int have_dom = (dt != NULL && dt->nb == nb && dt->is_must_ext != NULL);

    uint8_t *ext_entry = NULL;
    if (!have_dom) {
        ext_entry = _PyJitZone_Alloc(&m->zone, (size_t)nb);
        if (ext_entry != NULL) {
            mj_collect_ext_entries(m, ext_entry, nb);
        }
    }

    uint32_t nreach = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!reachable[bi]) {
            kz_in[bi][0] = kz_in[bi][1] = 0;
            continue;
        }
        nreach++;
        if ((int32_t)bi == w0_entry_block) {
            kz_in[bi][0] = temp_mask[0];
            kz_in[bi][1] = temp_mask[1];
        }
        else if (have_dom) {
            if (dt->is_must_ext[bi] &&
                (dt->is_jw_hdr == NULL || !dt->is_jw_hdr[bi]))
            {
                kz_in[bi][0] = kz_in[bi][1] = 0;
            }
            else {
                kz_in[bi][0] = temp_mask[0];
                kz_in[bi][1] = temp_mask[1];
            }
        }
        else if ((ext_entry != NULL && ext_entry[bi]) ||
                 (_PyMethodCfg_PyWord(m, jit_block_id((int32_t)bi)) >= 0 &&
                  !_PyMethodCfg_NoExtEntry(m, jit_block_id((int32_t)bi))))
        {
            kz_in[bi][0] = kz_in[bi][1] = 0;
        }
        else {
            kz_in[bi][0] = temp_mask[0];
            kz_in[bi][1] = temp_mask[1];
        }
        /* Conservatively clear any slot with sunk copies from predecessor. */
        JitBlockId bid = jit_block_id((int32_t)bi);
        uint8_t nsunk = _PyMethodCfg_NumSunkCopies(m, bid);
        for (uint8_t si = 0; si < nsunk; si++) {
            uint16_t d = 0, s_ign = 0;
            _PyMethodCfg_GetSunkCopy(m, bid, si, &d, &s_ign);
            if (d < MJ_DEAD_STORE_SLOTS) {
                kz_in[bi][d >> 6] &= ~(UINT64_C(1) << (d & 63));
            }
        }
    }

    /* Worklist fixpoint: seed every reachable block once (in RPO order when
     * available so forward facts settle in ~1 pass) and re-enqueue a target
     * block only when its incoming known-zero bitset strictly shrinks. */
    uint32_t *wl_q = _PyJitZone_ReserveArrayRaw(&m->zone, nb, sizeof(uint32_t));
    uint8_t *in_wl = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    if (wl_q == NULL || in_wl == NULL) {
        return NULL;
    }
    MJKzWorklist wl = {
        .reachable = reachable,
        .queue = wl_q,
        .in_queue = in_wl,
        .cap = nb,
        .head = 0,
        .tail = 0,
        .count = 0,
    };
    if (have_dom && dt->rpo_order != NULL) {
        for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
            uint32_t bi = dt->rpo_order[ri];
            if (bi < nb) {
                mj_kz_wl_push(&wl, bi);
            }
        }
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        mj_kz_wl_push(&wl, bi);
    }

    uint64_t max_iters = (nb + 2u > 64u) ? (uint64_t)(nb + 2u) : 64u;
    if (max_iters > 256u) {
        max_iters = 256u;
    }
    uint64_t max_pops = (uint64_t)(nreach ? nreach : 1u) * max_iters;
    uint64_t pops = 0;
    while (wl.count > 0 && pops < max_pops) {
        uint32_t bi = wl.queue[wl.head];
        wl.head++;
        if (wl.head == wl.cap) {
            wl.head = 0;
        }
        wl.count--;
        wl.in_queue[bi] = 0;
        pops++;
        int dummy_changed = 0;
        mj_kz_transfer_and_meet(m, jit_block_id((int32_t)bi), nfixed, kz_in[bi],
                                kz_in, nb, &wl, &dummy_changed);
    }
    int kz_converged = (wl.count == 0);
    if (!kz_converged) {
        /* Optimistic known-zero must-analysis failed to converge; fail closed
         * by clearing all known-zero facts so no clear is erased. */
        memset(kz_in, 0, (size_t)nb * sizeof(uint64_t[2]));
    }
#if !defined(NDEBUG) || defined(Py_DEBUG)
    else {
        /* Verifier V64: confirm converged known-zero facts are a true fixpoint
         * across every reachable SUCC, mid-block GUARD, and AUX edge. */
        int verify_changed = 0;
        for (uint32_t bi = 0; bi < nb; bi++) {
            if (!reachable[bi]) {
                continue;
            }
            mj_kz_transfer_and_meet(m, jit_block_id((int32_t)bi), nfixed, kz_in[bi],
                                    kz_in, nb, NULL, &verify_changed);
        }
        assert(!verify_changed);
    }
#endif

    /* Re-apply conservative sunk_dst clearing after fixed point. */
    for (uint32_t bi = 0; bi < nb; bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        uint8_t nsunk = _PyMethodCfg_NumSunkCopies(m, bid);
        for (uint8_t si = 0; si < nsunk; si++) {
            uint16_t d = 0, s_ign = 0;
            _PyMethodCfg_GetSunkCopy(m, bid, si, &d, &s_ign);
            if (d < MJ_DEAD_STORE_SLOTS) {
                kz_in[bi][d >> 6] &= ~(UINT64_C(1) << (d & 63));
            }
        }
    }
    return kz_in;
}

#endif  /* _PY_JIT_SUPPORTED */
