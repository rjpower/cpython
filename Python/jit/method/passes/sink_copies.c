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
#include "cfg_iter.h"


static int
mj_sink_is_cold_exit_only(const MJMethod *m, int32_t gt)
{
    if (mj_raw_is_exit(gt)) {
        return mj_raw_to_exit(gt).v < _PyMethodCfg_NumExits(m);
    }
    if (gt < 0 || (uint32_t)gt >= _PyMethodCfg_NumBlocks(m)) {
        return 0;
    }
    JitBlockId gbid = jit_block_id(gt);
    if (!_PyMethodCfg_IsCold(m, gbid)) {
        return 0;
    }
    MJTermKind gt_term = _PyMethodCfg_TermKind(m, gbid);
    if (gt_term >= MJ_TERM_EXIT_INTERPRET || gt_term == MJ_TERM_MATERIALIZE) {
        return 1;
    }
    if (gt_term == MJ_TERM_JUMP) {
        MJTarget s0 = _PyMethodCfg_SuccTarget(m, gbid, 0);
        if (mj_target_is_exit(s0)) {
            return mj_target_exit(s0).v < _PyMethodCfg_NumExits(m);
        }
        if (mj_target_is_block(s0) &&
            (uint32_t)mj_target_block(s0).v < _PyMethodCfg_NumBlocks(m) &&
            _PyMethodCfg_IsCold(m, mj_target_block(s0)))
        {
            MJTermKind st = _PyMethodCfg_TermKind(m, mj_target_block(s0));
            if (st >= MJ_TERM_EXIT_INTERPRET || st == MJ_TERM_MATERIALIZE) {
                return 1;
            }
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
mj_sink_slot_unmodified_after(const _PyJitIR *pir, JitInsSpan psp,
                              uint32_t after_k, int ssl)
{
    for (uint32_t j = after_k; j < psp.n; j++) {
        const _PyJitIns *ji = &psp.ins[j];
        int jsl = -1;
        if (mj_is_cur_frame_slot_store(pir, ji, &jsl)) {
            if (jsl == ssl) {
                return 0;
            }
            continue;
        }
        if (ji->op == _PyJIT_OP_own_Close ||
            mj_is_frame_slot_addr(ji) ||
            mj_ins_may_write_frame_slots(pir, ji))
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
    JitBlockId p_id = jit_block_id((int32_t)pi);
    JitBlockId b_id = jit_block_id((int32_t)bi);
    const _PyJitIR *pir = _PyMethodCfg_BlockIR(m, p_id);
    JitInsSpan psp = _PyJitIR_Span(pir);
    uint64_t unc_mask = _PyMethodCfg_SlotMasks(m, p_id).uncounted |
                        _PyMethodCfg_SlotMasks(m, b_id).uncounted;
    uint16_t p_ng = _PyMethodCfg_NumGuards(m, p_id);
    uint64_t touched_after[2] = {0, 0};
    grp->n = 0;

    for (int32_t pk = (int32_t)psp.n - 1;
         pk >= 0 && grp->n < MJ_MAX_SUNK_COPIES; pk--)
    {
        const _PyJitIns *pins = &psp.ins[pk];
        if (pins->op == _PyJIT_OP_own_Close) {
            break;
        }
        if (pins->snap != _PyJIT_NO_SNAP) {
            uint16_t g = pins->snap;
            int32_t gt = (g < p_ng)
                ? _PyMethodCfg_GuardTargetEx(m, p_id, g).raw : -1;
            if (!mj_sink_is_cold_exit_only(m, gt)) {
                break;
            }
        }
        if (mj_is_frame_slot_addr(pins)) {
            break;
        }
        int wsl = -1;
        if (mj_is_cur_frame_slot_store(pir, pins, &wsl)) {
            uint64_t wbit = UINT64_C(1) << (wsl & 63);
            if (wsl >= nfixed && wsl < MJ_DEAD_STORE_SLOTS &&
                (touched_after[wsl >> 6] & wbit) == 0)
            {
                _PyJitRef v = _PyJitSpan_Operands(psp, pins)[1];
                int ssl = -1;
                if (v < (uint32_t)pk &&
                    mj_is_cur_frame_slot_load(pir, &psp.ins[v], &ssl) &&
                    ssl >= 0 && ssl < 64 && ssl != wsl &&
                    (unc_mask & (UINT64_C(1) << ssl)) != 0 &&
                    mj_sink_slot_unmodified_after(pir, psp, (uint32_t)v + 1, ssl))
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
            mj_ins_may_read_frame_slots(NULL, pins) ||
            mj_ins_may_write_frame_slots(pir, pins))
        {
            break;
        }
    }
}

static int
mj_sink_b_allows_cand(const _PyJitIR *bir, uint16_t T, uint16_t S,
                      uint64_t tpl_may_alias_frame)
{
    JitInsSpan bsp = _PyJitIR_Span(bir);
    int32_t last_need_s = -1;
    for (uint32_t bk = 0; bk < bsp.n; bk++) {
        const _PyJitIns *bins = &bsp.ins[bk];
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
        if (bins->op == _PyJIT_OP_own_Close || mj_is_frame_slot_addr(bins)) {
            return 0;
        }
        if (_PyJitOp_IsRawMem(bins->op)) {
            if (!_PyJitOp_IsStore(bins->op) && bins->nargs >= 1) {
                _PyJitRef base = _PyJitSpan_Operands(bsp, bins)[0];
                if (base < bsp.n &&
                    bsp.ins[base].op == _PyJIT_OP_obj_AddressAt &&
                    bsp.ins[base].field != _PyJIT_FIELD_Frame_slots &&
                    bsp.ins[base].nargs >= 1)
                {
                    _PyJitRef b0 = _PyJitSpan_Operands(bsp, &bsp.ins[base])[0];
                    if (b0 < base &&
                        bsp.ins[b0].op == _PyJIT_OP_tpl_Load &&
                        bsp.ins[b0].imm >= 0 && bsp.ins[b0].imm < 64 &&
                        (tpl_may_alias_frame & (UINT64_C(1) << bsp.ins[b0].imm)) == 0)
                    {
                        continue;
                    }
                }
                if (_PyJitIR_PtrMayAliasFrameSlots(bir, base)) {
                    return 0;
                }
            }
            continue;
        }
        if (mj_ins_may_read_frame_slots(NULL, bins)) {
            return 0;
        }
    }
    for (int32_t bk = 0; bk <= last_need_s; bk++) {
        const _PyJitIns *bins = &bsp.ins[bk];
        int bsl = -1;
        if (mj_is_cur_frame_slot_store(bir, bins, &bsl) ||
            mj_is_cur_frame_slot_load(bir, bins, &bsl))
        {
            continue;
        }
        if (mj_ins_may_write_frame_slots(bir, bins)) {
            return 0;
        }
    }
    return 1;
}

static uint32_t
mj_sink_find_r_zero(const _PyJitIR *rir, uint16_t T)
{
    JitInsSpan rsp = _PyJitIR_Span(rir);
    for (uint32_t rk = 0; rk < rsp.n; rk++) {
        const _PyJitIns *rins = &rsp.ins[rk];
        if (rins->snap != _PyJIT_NO_SNAP ||
            rins->op == _PyJIT_OP_own_Close ||
            mj_is_frame_slot_addr(rins))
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
                _PyJitRef cv = _PyJitSpan_Operands(rsp, rins)[1];
                if (cv < rk && rsp.ins[cv].op == _PyJIT_OP_core_Const &&
                    rsp.ins[cv].imm == 0)
                {
                    return rk;
                }
                break;
            }
            continue;
        }
        if (mj_ins_may_read_frame_slots(NULL, rins) ||
            mj_ins_may_write_frame_slots(rir, rins))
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
    JitBlockId owner_id = jit_block_id((int32_t)owner_bid);
    JitBlockId stub_bid = _PyMethodCfg_AddBlockFrom(m, -1, 1, owner_id);
    if (!jit_block_is_valid(stub_bid)) {
        return -1;
    }
    (void)_PyMethodCfg_MarkNoExtEntry(m, stub_bid);
    MJBlockEmit sbe;
    uint32_t pw = mj_block_origin_word(m, owner_id);
    _PyMethodJit_BeInit(&sbe, m, stub_bid.v, pw, MJ_FRAME_LIVE, NULL);
    for (int ci = 0; ci < grp->n; ci++) {
        if (mask & (1u << ci)) {
            _PyJitRef sv = _PyMethodJit_BeLoadHome(&sbe, grp->src[ci]);
            _PyMethodJit_BeStoreHome(&sbe, grp->dst[ci], sv);
        }
    }
    if (m->failed) {
        return -1;
    }
    _PyMethodCfg_SetJumpTarget(m, stub_bid, mj_target_from_raw(gt));
    return stub_bid.v;
}

static int
mj_sink_commit_group(MJMethod *m, uint32_t pi, uint32_t bi, uint32_t ri,
                     int nfixed, const uint64_t kz_in_p[2],
                     MJSinkGroup *grp, int *any_cfg)
{
    JitBlockId p_id = jit_block_id((int32_t)pi);
    JitBlockId b_id = jit_block_id((int32_t)bi);
    JitBlockId r_id = jit_block_id((int32_t)ri);
    const _PyJitIR *pir = _PyMethodCfg_BlockIR(m, p_id);
    JitInsSpan psp = _PyJitIR_Span(pir);
    int b_guards_cold_exit = 1;
    MJEdgeIter git = mj_edge_iter_init_kinds(m, b_id, MJ_EDGE_GUARD);
    int32_t bgt;
    while (mj_edge_next(&git, &bgt, NULL)) {
        if (!mj_sink_is_cold_exit_only(m, bgt)) {
            b_guards_cold_exit = 0;
            break;
        }
    }

    uint16_t p_ng = _PyMethodCfg_NumGuards(m, p_id);
    if (p_ng > 0) {
        uint8_t p_snap_seen[MJ_MAX_BLOCK_GUARDS];
        uint32_t p_snap_mask[MJ_MAX_BLOCK_GUARDS];
        memset(p_snap_seen, 0, sizeof(p_snap_seen));
        uint32_t bad_cands = 0;
        for (uint32_t pk = 0; pk < psp.n; pk++) {
            uint16_t g = psp.ins[pk].snap;
            if (g == _PyJIT_NO_SNAP || g >= p_ng) {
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
    for (uint32_t pk = 0; pk < psp.n; pk++) {
        for (int ci = 0; ci < grp->n; ci++) {
            if (grp->st[ci] == pk && b_guards_cold_exit) {
                uint16_t T = grp->dst[ci];
                if ((pkz[T >> 6] & (UINT64_C(1) << (T & 63))) != 0) {
                    grp->was_zero[ci] = 1;
                }
            }
        }
        _PyMethodOpt_KnownZeroTransferIns(pir, &psp.ins[pk], nfixed, pkz);
    }

    uint16_t png = _PyMethodCfg_NumGuards(m, p_id);
    if (png > 0) {
        uint8_t p_snap_done[MJ_MAX_BLOCK_GUARDS];
        memset(p_snap_done, 0, sizeof(p_snap_done));
        for (uint32_t pk = 0; pk < psp.n; pk++) {
            uint16_t g = psp.ins[pk].snap;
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
            int32_t gt = _PyMethodCfg_GuardTargetEx(m, p_id, g).raw;
            int32_t stub_bid = mj_sink_emit_cold_stub(m, pi, gt, grp, mask);
            if (stub_bid < 0) {
                return -1;
            }
            _PyMethodCfg_SetGuardTarget(m, p_id, g, jit_block_id(stub_bid));
            *any_cfg = 1;
        }
    }

    const _PyJitIR *bir = _PyMethodCfg_BlockIR(m, b_id);
    JitInsSpan bsp = _PyJitIR_Span(bir);
    JitRewriter *b_rw = _PyMethodCfg_BeginRewrite(m, b_id, JIT_RW_EDIT);
    JitRewriter *p_rw = _PyMethodCfg_BeginRewrite(m, p_id, JIT_RW_EDIT);
    JitRewriter *r_rw = _PyMethodCfg_BeginRewrite(m, r_id, JIT_RW_EDIT);
    if (b_rw == NULL || p_rw == NULL || r_rw == NULL) {
        _PyJitRw_Abort(b_rw);
        _PyJitRw_Abort(p_rw);
        _PyJitRw_Abort(r_rw);
        return -1;
    }
    for (int ci = 0; ci < grp->n; ci++) {
        uint16_t T = grp->dst[ci];
        uint16_t S = grp->src[ci];
        for (uint32_t bk = 0; bk < bsp.n; bk++) {
            int bsl = -1;
            if (mj_is_cur_frame_slot_load(bir, &bsp.ins[bk], &bsl) &&
                bsl == (int)T)
            {
                _PyJitIns repl = bsp.ins[bk];
                repl.imm = (int64_t)S;
                _PyJitRw_ReplaceIns(b_rw, bk, &repl,
                                    _PyJitSpan_Operands(bsp, &bsp.ins[bk]));
            }
        }
        _PyJitRw_Erase(p_rw, grp->st[ci]);
        m->stats.dead_stores_elided++;
        m->stats.sunk_temp_copies++;
        if (grp->was_zero[ci]) {
            _PyJitRw_Erase(r_rw, grp->clr[ci]);
            m->stats.dead_stores_elided++;
        }
        _PyMethodCfg_AddSunkCopy(m, b_id, T, S);
    }
    if ((_PyJitRw_Commit(b_rw) | _PyJitRw_Commit(p_rw) | _PyJitRw_Commit(r_rw)) &
        JIT_CHANGE_ERROR)
    {
        return -1;
    }
    _PyMethodCfg_OrAnnotFlags(m, p_id, MJ_ANNOT_F_DEAD_STORE_ELIDED);
    _PyMethodCfg_OrAnnotFlags(m, b_id, MJ_ANNOT_F_SUNK_TEMP_COPY);
    _PyMethodCfg_OrAnnotFlags(m, r_id, MJ_ANNOT_F_DEAD_STORE_ELIDED);
    _PyMethodOpt_DceBlock(m, p_id);
    _PyMethodOpt_DceBlock(m, r_id);

    uint16_t ng = _PyMethodCfg_NumGuards(m, b_id);
    if (ng > 0) {
        int32_t orig_tgts[MJ_MAX_BLOCK_GUARDS];
        int32_t stub_tgts[MJ_MAX_BLOCK_GUARDS];
        uint16_t ndistinct = 0;
        uint32_t all_mask = (1u << grp->n) - 1u;
        for (uint16_t g = 0; g < ng; g++) {
            int32_t gt = _PyMethodCfg_GuardTargetEx(m, b_id, g).raw;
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
            _PyMethodCfg_SetGuardTarget(m, b_id, g, jit_block_id(stub_bid));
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
        JitBlockId bid = jit_block_id((int32_t)bi);
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        for (uint32_t k = 0; k < sp.n; k++) {
            const _PyJitIns *ins = &sp.ins[k];
            if (ins->op == _PyJIT_OP_tpl_Store && ins->nargs == 1 &&
                ins->imm >= 0 && ins->imm < 64)
            {
                _PyJitRef v = _PyJitSpan_Operands(sp, ins)[0];
                if (v < sp.n && sp.ins[v].rep == _PyJIT_REP_PTR &&
                    _PyJitIR_PtrMayAliasFrameSlots(ir, v))
                {
                    tpl_may_alias_frame |= UINT64_C(1) << ins->imm;
                }
            }
        }
        if (_PyMethodCfg_TermKind(m, bid) == MJ_TERM_CASES) {
            const MJTermCases *cases = _PyMethodCfg_TermCases(m, bid);
            for (int ci = 0; ci < cases->ncases; ci++) {
                int16_t ps = cases->payload_slot[ci];
                if (ps >= 0 && ps < 64) {
                    tpl_may_alias_frame |= UINT64_C(1) << ps;
                }
                int16_t ss = cases->second_slot[ci];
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
    uint32_t orig_nb = _PyMethodCfg_NumBlocks(m);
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

    const MJDomTree *dom = _PyMethodAn_Dom(ctx, MJ_AN_DOM_STRUCT);
    if (m->budget.exhausted) {
        return MJ_PASS_BUDGET;
    }
    if (m->failed) {
        return -1;
    }
    const MJDomTree *dt = (dom != NULL && dom->nb == orig_nb && dom->reach != NULL)
        ? dom : NULL;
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
    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        if (!reach[bi]) {
            continue;
        }
        MJEdgeIter eit = mj_edge_iter_init(m, jit_block_id((int32_t)bi));
        int32_t dst;
        while (mj_edge_next(&eit, &dst, NULL)) {
            if ((uint32_t)dst < orig_nb) {
                pred_count[dst]++;
            }
        }
    }

    const uint64_t (*kz_in)[2] = _PyMethodAn_KnownZero(
        ctx, reach, orig_nb, w0_entry, dt, nfixed, nslots);
    if (kz_in == NULL) {
        return -1;
    }

    uint64_t tpl_may_alias_frame = mj_sink_compute_tpl_alias_mask(m, reach, orig_nb);
    int any_ir = 0;
    int any_cfg = 0;

    for (uint32_t pi = 0; pi < orig_nb; pi++) {
        JitBlockId p_id = jit_block_id((int32_t)pi);
        if (!reach[pi] || _PyMethodCfg_IsCold(m, p_id) ||
            _PyMethodCfg_TermKind(m, p_id) != MJ_TERM_JUMP ||
            _PyMethodCfg_FastDrainAfter(m, p_id) ||
            _PyMethodCfg_FastRet(m, p_id).kind != 0 ||
            _PyMethodCfg_HasAuxEdges(m, p_id))
        {
            continue;
        }
        int32_t b_raw = _PyMethodCfg_Succ(m, p_id, 0).v;
        if (b_raw < 0 || (uint32_t)b_raw >= orig_nb || (uint32_t)b_raw == pi) {
            continue;
        }
        uint32_t bi = (uint32_t)b_raw;
        JitBlockId b_id = jit_block_id(b_raw);
        if (_PyMethodCfg_IsCold(m, b_id) || !_PyMethodCfg_NoExtEntry(m, b_id) ||
            pred_count[bi] != 1 || _PyMethodCfg_TermKind(m, b_id) != MJ_TERM_JUMP ||
            _PyMethodCfg_FastDrainAfter(m, b_id) ||
            _PyMethodCfg_FastRet(m, b_id).kind != 0 ||
            _PyMethodCfg_HasAuxEdges(m, b_id) ||
            _PyMethodCfg_NumSunkCopies(m, b_id) != 0)
        {
            continue;
        }
        int32_t r_raw = _PyMethodCfg_Succ(m, b_id, 0).v;
        if (r_raw < 0 || (uint32_t)r_raw >= orig_nb ||
            (uint32_t)r_raw == pi || (uint32_t)r_raw == bi)
        {
            continue;
        }
        uint32_t ri = (uint32_t)r_raw;
        JitBlockId r_id = jit_block_id(r_raw);
        if (_PyMethodCfg_IsCold(m, r_id) || !_PyMethodCfg_NoExtEntry(m, r_id) ||
            pred_count[ri] != 1 || _PyMethodCfg_HasBodyGate(m, r_id) ||
            _PyMethodCfg_FastDrainAfter(m, r_id) ||
            _PyMethodCfg_FastRet(m, r_id).kind != 0 ||
            _PyMethodCfg_HasAuxEdges(m, r_id))
        {
            continue;
        }
        int all_guards_cold = 1;
        MJEdgeIter git = mj_edge_iter_init_kinds(m, b_id, MJ_EDGE_GUARD);
        int32_t gt;
        while (mj_edge_next(&git, &gt, NULL)) {
            if ((uint32_t)gt >= _PyMethodCfg_NumBlocks(m) ||
                !_PyMethodCfg_IsCold(m, jit_block_id(gt)))
            {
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
        const _PyJitIR *bir = _PyMethodCfg_BlockIR(m, b_id);
        const _PyJitIR *rir = _PyMethodCfg_BlockIR(m, r_id);
        int kept = 0;
        for (int ci = 0; ci < grp.n; ci++) {
            if (!mj_sink_b_allows_cand(bir, grp.dst[ci], grp.src[ci],
                                       tpl_may_alias_frame))
            {
                continue;
            }
            uint32_t clr_k = mj_sink_find_r_zero(rir, grp.dst[ci]);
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
