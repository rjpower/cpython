/*
 * Cold-exit uncounted temporary-copy sinking pass
 * (_PyMethodPass_SinkTempCopies).
 *
 * Moves proven-uncounted Frame.slots temp-copy stores off hot straight-line
 * chains into cold guard/divert stubs of consumer blocks when known-zero
 * analysis (known_zero.c) proves the destination temp slot is cleared on entry
 * and no intervening instruction observes or aliases the slot.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_code.h"            // _PyCode_IRFixed()

#ifdef _PY_JIT_SUPPORTED

#include "opt.h"

typedef struct {
    uint32_t *pred_count;
    uint32_t nb;
} MJSinkPredCtx;

static void
mj_sink_count_pred_cb(const MJBlockEdge *edge, void *vctx)
{
    MJSinkPredCtx *pc = (MJSinkPredCtx *)vctx;
    if (edge->target >= 0 && (uint32_t)edge->target < pc->nb) {
        pc->pred_count[edge->target]++;
    }
}


static int
mj_sink_is_cold_exit_only(const MJMethod *m, int32_t gt)
{
    if (gt < 0 || (uint32_t)gt >= m->nblocks || !m->blocks[gt].is_cold) {
        return 0;
    }
    const MJBlock *gb = &m->blocks[gt];
    if (gb->term >= MJ_TERM_EXIT_INTERPRET || gb->term == MJ_TERM_MATERIALIZE) {
        return 1;
    }
    if (gb->term == MJ_TERM_JUMP && gb->succ[0] >= 0 &&
        (uint32_t)gb->succ[0] < m->nblocks &&
        m->blocks[gb->succ[0]].is_cold)
    {
        MJTermKind st = m->blocks[gb->succ[0]].term;
        if (st >= MJ_TERM_EXIT_INTERPRET || st == MJ_TERM_MATERIALIZE) {
            return 1;
        }
    }
    return 0;
}

typedef struct {
    uint32_t st[MJ_MAX_SUNK_COPIES];
    uint32_t clr[MJ_MAX_SUNK_COPIES];
    uint16_t dst[MJ_MAX_SUNK_COPIES];
    uint16_t src[MJ_MAX_SUNK_COPIES];
    uint8_t  was_zero[MJ_MAX_SUNK_COPIES];
    int      n;
} MJSinkGroup;

static int
mj_sink_slot_unmodified_after(const _PyJitIR *pir, uint32_t after_k, int ssl)
{
    for (uint32_t j = after_k; j < pir->nins; j++) {
        const _PyJitIns *ji = &pir->ins[j];
        int jsl = -1;
        if (mj_is_cur_frame_slot_store(pir, ji, &jsl)) {
            if (jsl == ssl) {
                return 0;
            }
            continue;
        }
        if (ji->op == _PyJIT_OP_own_Close ||
            (ji->op == _PyJIT_OP_obj_AddressAt &&
             ji->field == _PyJIT_FIELD_Frame_slots) ||
            _PyMethodEffects_InsMayWriteFrameSlots(pir, ji))
        {
            return 0;
        }
    }
    return 1;
}

static void
mj_sink_collect_p_cands(const MJMethod *m, uint32_t pi, uint32_t bi,
                        int nfixed, MJSinkGroup *grp)
{
    const _PyJitIR *pir = m->blocks[pi].ir;
    uint64_t unc_mask = m->blocks[pi].always_uncounted_slots |
                        m->blocks[bi].always_uncounted_slots;
    uint64_t touched_after[2] = {0, 0};
    grp->n = 0;

    for (int32_t pk = (int32_t)pir->nins - 1;
         pk >= 0 && grp->n < MJ_MAX_SUNK_COPIES; pk--)
    {
        const _PyJitIns *pins = &pir->ins[pk];
        if (pins->op == _PyJIT_OP_own_Close) {
            break;
        }
        if (pins->snap != _PyJIT_NO_SNAP) {
            uint16_t g = pins->snap;
            int32_t gt = (g < m->blocks[pi].nguards)
                ? m->blocks[pi].guard_targets[g] : -1;
            if (!mj_sink_is_cold_exit_only(m, gt)) {
                break;
            }
        }
        if (pins->op == _PyJIT_OP_obj_AddressAt &&
            pins->field == _PyJIT_FIELD_Frame_slots)
        {
            break;
        }
        int wsl = -1;
        if (mj_is_cur_frame_slot_store(pir, pins, &wsl)) {
            uint64_t wbit = UINT64_C(1) << (wsl & 63);
            if (wsl >= nfixed && wsl < MJ_DEAD_STORE_SLOTS &&
                (touched_after[wsl >> 6] & wbit) == 0)
            {
                _PyJitRef v = _PyJitIR_Operands(pir, pins)[1];
                int ssl = -1;
                if (v < (uint32_t)pk &&
                    mj_is_cur_frame_slot_load(pir, &pir->ins[v], &ssl) &&
                    ssl >= 0 && ssl < 64 && ssl != wsl &&
                    (unc_mask & (UINT64_C(1) << ssl)) != 0 &&
                    mj_sink_slot_unmodified_after(pir, (uint32_t)v + 1, ssl))
                {
                    int idx = grp->n++;
                    grp->st[idx] = (uint32_t)pk;
                    grp->clr[idx] = UINT32_MAX;
                    grp->dst[idx] = (uint16_t)wsl;
                    grp->src[idx] = (uint16_t)ssl;
                    grp->was_zero[idx] = 0;
                }
            }
            touched_after[wsl >> 6] |= wbit;
            continue;
        }
        int rsl = -1;
        if (mj_is_cur_frame_slot_load(pir, pins, &rsl)) {
            if (rsl >= 0 && rsl < MJ_DEAD_STORE_SLOTS) {
                touched_after[rsl >> 6] |= UINT64_C(1) << (rsl & 63);
            }
            continue;
        }
        if (pins->op == _PyJIT_OP_own_Close ||
            _PyMethodEffects_OpMayObserveFrameSlots(pins) ||
            _PyMethodEffects_InsMayWriteFrameSlots(pir, pins))
        {
            break;
        }
    }
}

static int
mj_sink_b_allows_cand(const _PyJitIR *bir, uint16_t T, uint16_t S,
                      uint64_t tpl_may_alias_frame)
{
    int32_t last_need_s = -1;
    for (uint32_t bk = 0; bk < bir->nins; bk++) {
        const _PyJitIns *bins = &bir->ins[bk];
        int bsl = -1;
        if (bins->snap != _PyJIT_NO_SNAP) {
            last_need_s = (int32_t)bk;
        }
        if (mj_is_cur_frame_slot_load(bir, bins, &bsl)) {
            if (bsl == (int)T) {
                last_need_s = (int32_t)bk;
            }
            continue;
        }
        if (mj_is_cur_frame_slot_store(bir, bins, &bsl)) {
            if (bsl == (int)T || bsl == (int)S) {
                return 0;
            }
            continue;
        }
        if (bins->op == _PyJIT_OP_own_Close ||
            (bins->op == _PyJIT_OP_obj_AddressAt &&
             bins->field == _PyJIT_FIELD_Frame_slots))
        {
            return 0;
        }
        if (_PyJitOp_IsRawMem(bins->op)) {
            if (!_PyJitOp_IsStore(bins->op) && bins->nargs >= 1) {
                _PyJitRef base = _PyJitIR_Operands(bir, bins)[0];
                if (base < bir->nins &&
                    bir->ins[base].op == _PyJIT_OP_obj_AddressAt &&
                    bir->ins[base].field != _PyJIT_FIELD_Frame_slots &&
                    bir->ins[base].nargs >= 1)
                {
                    _PyJitRef b0 = _PyJitIR_Operands(bir, &bir->ins[base])[0];
                    if (b0 < base &&
                        bir->ins[b0].op == _PyJIT_OP_trace_TplLoad &&
                        bir->ins[b0].imm >= 0 && bir->ins[b0].imm < 64 &&
                        (tpl_may_alias_frame & (UINT64_C(1) << bir->ins[b0].imm)) == 0)
                    {
                        continue;
                    }
                }
                if (_PyMethodEffects_PtrMayAliasCurFrameSlots(bir, base)) {
                    return 0;
                }
            }
            continue;
        }
        if (_PyMethodEffects_OpMayObserveFrameSlots(bins)) {
            return 0;
        }
    }
    for (int32_t bk = 0; bk <= last_need_s; bk++) {
        const _PyJitIns *bins = &bir->ins[bk];
        int bsl = -1;
        if (mj_is_cur_frame_slot_store(bir, bins, &bsl) ||
            mj_is_cur_frame_slot_load(bir, bins, &bsl))
        {
            continue;
        }
        if (_PyMethodEffects_InsMayWriteFrameSlots(bir, bins)) {
            return 0;
        }
    }
    return 1;
}

static uint32_t
mj_sink_find_r_zero(const _PyJitIR *rir, uint16_t T)
{
    for (uint32_t rk = 0; rk < rir->nins; rk++) {
        const _PyJitIns *rins = &rir->ins[rk];
        if (rins->snap != _PyJIT_NO_SNAP ||
            rins->op == _PyJIT_OP_own_Close ||
            (rins->op == _PyJIT_OP_obj_AddressAt &&
             rins->field == _PyJIT_FIELD_Frame_slots))
        {
            break;
        }
        int rsl = -1;
        if (mj_is_cur_frame_slot_load(rir, rins, &rsl)) {
            if (rsl == (int)T) {
                break;
            }
            continue;
        }
        if (mj_is_cur_frame_slot_store(rir, rins, &rsl)) {
            if (rsl == (int)T) {
                _PyJitRef cv = _PyJitIR_Operands(rir, rins)[1];
                if (cv < rk && rir->ins[cv].op == _PyJIT_OP_trace_Const &&
                    rir->ins[cv].imm == 0)
                {
                    return rk;
                }
                break;
            }
            continue;
        }
        if (_PyMethodEffects_OpMayObserveFrameSlots(rins) ||
            _PyMethodEffects_InsMayWriteFrameSlots(rir, rins))
        {
            break;
        }
    }
    return UINT32_MAX;
}

static int32_t
mj_sink_emit_cold_stub(MJMethod *m, uint32_t owner_bid, int32_t gt,
                       const MJSinkGroup *grp, uint32_t mask)
{
    int32_t stub_bid = mj_cfg_add_block_from(m, -1, 1, (int32_t)owner_bid);
    if (stub_bid < 0) {
        return -1;
    }
    (void)mj_cfg_mark_no_ext_entry(m, stub_bid);
    MJBlockEmit sbe;
    uint32_t pw = (m->blocks[owner_bid].py_word >= 0)
        ? (uint32_t)m->blocks[owner_bid].py_word : 0u;
    _PyMethodJit_BeInit(&sbe, m, stub_bid, pw, MJ_FRAME_LIVE, NULL);
    for (int ci = 0; ci < grp->n; ci++) {
        if (mask & (1u << ci)) {
            _PyJitRef sv = _PyMethodJit_BeLoadHome(&sbe, grp->src[ci]);
            _PyMethodJit_BeStoreHome(&sbe, grp->dst[ci], sv);
        }
    }
    if (m->failed) {
        return -1;
    }
    mj_cfg_set_jump(m, stub_bid, gt);
    return stub_bid;
}

static int
mj_sink_commit_group(MJMethod *m, uint32_t pi, uint32_t bi, uint32_t ri,
                     int nfixed, const uint64_t kz_in_p[2],
                     MJSinkGroup *grp, int *any_cfg)
{
    const _PyJitIR *pir = m->blocks[pi].ir;
    int b_guards_cold_exit = 1;
    for (uint16_t g = 0; g < m->blocks[bi].nguards; g++) {
        if (!mj_sink_is_cold_exit_only(m, m->blocks[bi].guard_targets[g])) {
            b_guards_cold_exit = 0;
            break;
        }
    }

    if (m->blocks[pi].nguards > 0) {
        uint8_t p_snap_seen[MJ_MAX_BLOCK_GUARDS];
        uint32_t p_snap_mask[MJ_MAX_BLOCK_GUARDS];
        memset(p_snap_seen, 0, sizeof(p_snap_seen));
        uint32_t bad_cands = 0;
        for (uint32_t pk = 0; pk < pir->nins; pk++) {
            uint16_t g = pir->ins[pk].snap;
            if (g == _PyJIT_NO_SNAP || g >= m->blocks[pi].nguards) {
                continue;
            }
            uint32_t mask = 0;
            for (int ci = 0; ci < grp->n; ci++) {
                if (grp->st[ci] < pk) {
                    mask |= (1u << ci);
                }
            }
            if (!p_snap_seen[g]) {
                p_snap_seen[g] = 1;
                p_snap_mask[g] = mask;
            }
            else if (p_snap_mask[g] != mask) {
                bad_cands |= (p_snap_mask[g] ^ mask);
            }
        }
        if (bad_cands != 0) {
            int w = 0;
            for (int ci = 0; ci < grp->n; ci++) {
                if ((bad_cands & (1u << ci)) == 0) {
                    grp->st[w] = grp->st[ci];
                    grp->clr[w] = grp->clr[ci];
                    grp->dst[w] = grp->dst[ci];
                    grp->src[w] = grp->src[ci];
                    grp->was_zero[w] = grp->was_zero[ci];
                    w++;
                }
            }
            grp->n = w;
            if (grp->n == 0) {
                return 0;
            }
        }
    }

    uint64_t pkz[2] = { kz_in_p[0], kz_in_p[1] };
    for (uint32_t pk = 0; pk < pir->nins; pk++) {
        for (int ci = 0; ci < grp->n; ci++) {
            if (grp->st[ci] == pk && b_guards_cold_exit) {
                uint16_t T = grp->dst[ci];
                if ((pkz[T >> 6] & (UINT64_C(1) << (T & 63))) != 0) {
                    grp->was_zero[ci] = 1;
                }
            }
        }
        _PyMethodOpt_KnownZeroTransferIns(pir, &pir->ins[pk], nfixed, pkz);
    }

    uint16_t png = m->blocks[pi].nguards;
    if (png > 0) {
        uint8_t p_snap_done[MJ_MAX_BLOCK_GUARDS];
        memset(p_snap_done, 0, sizeof(p_snap_done));
        uint32_t pir_nins = m->blocks[pi].ir->nins;
        for (uint32_t pk = 0; pk < pir_nins; pk++) {
            uint16_t g = m->blocks[pi].ir->ins[pk].snap;
            if (g == _PyJIT_NO_SNAP || g >= png || p_snap_done[g]) {
                continue;
            }
            p_snap_done[g] = 1;
            uint32_t mask = 0;
            for (int ci = 0; ci < grp->n; ci++) {
                if (grp->st[ci] < pk) {
                    mask |= (1u << ci);
                }
            }
            if (mask == 0) {
                continue;
            }
            int32_t gt = m->blocks[pi].guard_targets[g];
            int32_t stub_bid = mj_sink_emit_cold_stub(m, pi, gt, grp, mask);
            if (stub_bid < 0) {
                return -1;
            }
            mj_cfg_set_guard_target(m, (int32_t)pi, g, stub_bid);
            *any_cfg = 1;
        }
    }

    _PyJitIR *bir_mut = m->blocks[bi].ir;
    _PyJitIR *pir_mut = m->blocks[pi].ir;
    _PyJitIR *rir_mut = m->blocks[ri].ir;
    for (int ci = 0; ci < grp->n; ci++) {
        uint16_t T = grp->dst[ci];
        uint16_t S = grp->src[ci];
        for (uint32_t bk = 0; bk < bir_mut->nins; bk++) {
            int bsl = -1;
            if (mj_is_cur_frame_slot_load(bir_mut, &bir_mut->ins[bk], &bsl) &&
                bsl == (int)T)
            {
                bir_mut->ins[bk].imm = (int64_t)S;
            }
        }
        mj_erase_ins(pir_mut, grp->st[ci]);
        m->dead_stores_elided++;
        m->sunk_temp_copies++;
        if (grp->was_zero[ci]) {
            mj_erase_ins(rir_mut, grp->clr[ci]);
            m->dead_stores_elided++;
        }
        uint8_t idx = m->blocks[bi].nsunk_copies++;
        m->blocks[bi].sunk_dst[idx] = T;
        m->blocks[bi].sunk_src[idx] = S;
    }
    m->blocks[pi].annot_flags |= MJ_ANNOT_F_DEAD_STORE_ELIDED;
    m->blocks[bi].annot_flags |= MJ_ANNOT_F_SUNK_TEMP_COPY;
    m->blocks[ri].annot_flags |= MJ_ANNOT_F_DEAD_STORE_ELIDED;
    _PyMethodOpt_DceBlock(&m->zone, &m->blocks[pi]);
    _PyMethodOpt_DceBlock(&m->zone, &m->blocks[ri]);

    uint16_t ng = m->blocks[bi].nguards;
    if (ng > 0) {
        int32_t orig_tgts[MJ_MAX_BLOCK_GUARDS];
        int32_t stub_tgts[MJ_MAX_BLOCK_GUARDS];
        uint16_t ndistinct = 0;
        uint32_t all_mask = (1u << grp->n) - 1u;
        for (uint16_t g = 0; g < ng; g++) {
            int32_t gt = m->blocks[bi].guard_targets[g];
            int32_t stub_bid = -1;
            for (uint16_t d = 0; d < ndistinct; d++) {
                if (orig_tgts[d] == gt) {
                    stub_bid = stub_tgts[d];
                    break;
                }
            }
            if (stub_bid < 0) {
                stub_bid = mj_sink_emit_cold_stub(m, bi, gt, grp, all_mask);
                if (stub_bid < 0) {
                    return -1;
                }
                orig_tgts[ndistinct] = gt;
                stub_tgts[ndistinct] = stub_bid;
                ndistinct++;
            }
            mj_cfg_set_guard_target(m, (int32_t)bi, g, stub_bid);
        }
        if (ndistinct > 0) {
            *any_cfg = 1;
        }
    }
    return 1;
}

static uint64_t
mj_sink_compute_tpl_alias_mask(const MJMethod *m, const uint8_t *reach,
                               uint32_t reach_nb)
{
    uint64_t tpl_may_alias_frame = 0;
    for (uint32_t bi = 0; bi < reach_nb; bi++) {
        if (!reach[bi]) {
            continue;
        }
        const _PyJitIR *ir = m->blocks[bi].ir;
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1 &&
                ins->imm >= 0 && ins->imm < 64)
            {
                _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
                if (v < ir->nins && ir->ins[v].rep == _PyJIT_REP_PTR &&
                    _PyMethodEffects_PtrMayAliasCurFrameSlots(ir, v))
                {
                    tpl_may_alias_frame |= UINT64_C(1) << ins->imm;
                }
            }
        }
        if (m->blocks[bi].term == MJ_TERM_CASES) {
            for (int ci = 0; ci < m->blocks[bi].u.cases.ncases; ci++) {
                int16_t ps = m->blocks[bi].u.cases.payload_slot[ci];
                if (ps >= 0 && ps < 64) {
                    tpl_may_alias_frame |= UINT64_C(1) << ps;
                }
                int16_t ss = m->blocks[bi].u.cases.second_slot[ci];
                if (ss >= 0 && ss < 64) {
                    tpl_may_alias_frame |= UINT64_C(1) << ss;
                }
            }
        }
    }
    return tpl_may_alias_frame;
}

/* Recovery-aware dead temp-copy store sinking; never treats own.Close (even
 * with _PyJIT_CLOSE_NODRAIN) as frame-stable or non-observing. */
int
_PyMethodPass_SinkTempCopies(MJMethod *m, MJPassCtx *ctx)
{
    uint32_t orig_nb = m->nblocks;
    if (orig_nb < 3 || m->code == NULL) {
        return MJ_PASS_UNCHANGED;
    }
    int nfixed = _PyCode_IRFixed(m->code);
    const _PyCodeIR *cir = _PyCode_IR(m->code);
    int nslots = (cir != NULL) ? (int)cir->nslots : 0;
    if (nslots > MJ_DEAD_STORE_SLOTS) {
        nslots = MJ_DEAD_STORE_SLOTS;
    }
    if (nfixed >= nslots) {
        return MJ_PASS_UNCHANGED;
    }

    const MJDomTree *dt = (ctx != NULL && (ctx->valid_an & MJ_AN_DOM) &&
                           ctx->dt.nb == orig_nb && ctx->dt.reach != NULL)
        ? &ctx->dt : NULL;
    const uint8_t *reach;
    if (dt != NULL) {
        reach = dt->reach;
    }
    else {
        uint8_t *reach_buf = _PyJitZone_Alloc(&m->zone, (size_t)orig_nb);
        uint32_t *bfs_q = _PyJitZone_ReserveArrayRaw(&m->zone, orig_nb, sizeof(uint32_t));
        if (reach_buf == NULL || bfs_q == NULL) {
            return -1;
        }
        mj_compute_reachable(m, MJ_REACH_ALL, reach_buf, bfs_q);
        reach = reach_buf;
    }
    uint32_t *pred_count = _PyJitZone_ReserveArray(&m->zone, orig_nb, sizeof(uint32_t));
    if (pred_count == NULL) {
        return -1;
    }

    int32_t w0_entry = (m->nwords > 0 && m->winfo[0].is_head && m->winfo[0].lowered)
        ? m->winfo[0].entry_block : -1;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (mj_word_is_ext_entry(m, w)) {
            uint32_t eb = (uint32_t)m->winfo[w].entry_block;
            if (eb < orig_nb) {
                pred_count[eb]++;
            }
        }
    }
    MJSinkPredCtx pctx = { .pred_count = pred_count, .nb = orig_nb };
    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        if (reach[bi]) {
            _PyMethodOpt_BlockForEachEdge(&m->blocks[bi], mj_sink_count_pred_cb, &pctx);
        }
    }

    uint64_t (*kz_in)[2] = _PyMethodOpt_ComputeKnownZero(
        m, reach, orig_nb, w0_entry, dt, nfixed, nslots);
    if (kz_in == NULL) {
        return -1;
    }

    uint64_t tpl_may_alias_frame = mj_sink_compute_tpl_alias_mask(m, reach, orig_nb);
    int any_ir = 0;
    int any_cfg = 0;

    for (uint32_t pi = 0; pi < orig_nb; pi++) {
        if (!reach[pi] || m->blocks[pi].is_cold ||
            m->blocks[pi].term != MJ_TERM_JUMP ||
            m->blocks[pi].fast_drain_after ||
            m->blocks[pi].has_fast_ret != 0 ||
            _PyMethodOpt_BlockHasAuxEdges(&m->blocks[pi]))
        {
            continue;
        }
        int32_t b_id = m->blocks[pi].succ[0];
        if (b_id < 0 || (uint32_t)b_id >= orig_nb || (uint32_t)b_id == pi) {
            continue;
        }
        uint32_t bi = (uint32_t)b_id;
        if (m->blocks[bi].is_cold || !m->blocks[bi].no_ext_entry ||
            pred_count[bi] != 1 || m->blocks[bi].term != MJ_TERM_JUMP ||
            m->blocks[bi].fast_drain_after || m->blocks[bi].has_fast_ret != 0 ||
            _PyMethodOpt_BlockHasAuxEdges(&m->blocks[bi]) ||
            m->blocks[bi].nsunk_copies != 0)
        {
            continue;
        }
        int32_t r_id = m->blocks[bi].succ[0];
        if (r_id < 0 || (uint32_t)r_id >= orig_nb ||
            (uint32_t)r_id == pi || (uint32_t)r_id == bi)
        {
            continue;
        }
        uint32_t ri = (uint32_t)r_id;
        if (m->blocks[ri].is_cold || !m->blocks[ri].no_ext_entry ||
            pred_count[ri] != 1 || m->blocks[ri].has_body_gate ||
            m->blocks[ri].fast_drain_after || m->blocks[ri].has_fast_ret != 0 ||
            _PyMethodOpt_BlockHasAuxEdges(&m->blocks[ri]))
        {
            continue;
        }
        int all_guards_cold = 1;
        for (uint16_t g = 0; g < m->blocks[bi].nguards; g++) {
            int32_t gt = m->blocks[bi].guard_targets[g];
            if (gt < 0 || (uint32_t)gt >= m->nblocks || !m->blocks[gt].is_cold) {
                all_guards_cold = 0;
                break;
            }
        }
        if (!all_guards_cold) {
            continue;
        }

        MJSinkGroup grp;
        mj_sink_collect_p_cands(m, pi, bi, nfixed, &grp);
        if (grp.n == 0) {
            continue;
        }
        int kept = 0;
        for (int ci = 0; ci < grp.n; ci++) {
            if (!mj_sink_b_allows_cand(m->blocks[bi].ir, grp.dst[ci], grp.src[ci],
                                       tpl_may_alias_frame))
            {
                continue;
            }
            uint32_t clr_k = mj_sink_find_r_zero(m->blocks[ri].ir, grp.dst[ci]);
            if (clr_k == UINT32_MAX) {
                continue;
            }
            grp.st[kept] = grp.st[ci];
            grp.clr[kept] = clr_k;
            grp.dst[kept] = grp.dst[ci];
            grp.src[kept] = grp.src[ci];
            grp.was_zero[kept] = 0;
            kept++;
        }
        grp.n = kept;
        if (grp.n == 0) {
            continue;
        }
        int rc = mj_sink_commit_group(m, pi, bi, ri, nfixed, kz_in[pi],
                                      &grp, &any_cfg);
        if (rc < 0) {
            return -1;
        }
        if (rc > 0) {
            any_ir = 1;
        }
    }

    if (!any_ir && !any_cfg) {
        return MJ_PASS_UNCHANGED;
    }
    return (any_ir ? MJ_PASS_CHANGED_IR : 0) |
           (any_cfg ? MJ_PASS_CHANGED_CFG : 0);
}

#endif  /* _PY_JIT_SUPPORTED */
