/*
 * External-entry guard adapters, fast-call return-edge collection, and
 * no_ext_entry marking for blocks whose optimizations rely on cross-block
 * dominator facts or LICM loop preheaders.
 *
 * When a hot block consumes incoming cross-block facts, entry_adapters.c either
 * marks it internal-only (no_ext_entry = 1) or wraps its external word entry
 * with a cold guard adapter that verifies the assumed facts before joining the
 * optimized body.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED

#ifdef _PY_JIT_SUPPORTED

#include "dom_internal.h"

static int32_t
mj_dom_emit_hdr_ext_adapter(MJMethod *m, uint32_t h_bid, uint32_t entry_w,
                            const MJDomFacts *f)
{
    if (entry_w >= m->nwords) {
        return -1;
    }
    int32_t interp_bid = mj_cfg_get_interpret_block(m, entry_w);
    int32_t ext_bid = mj_cfg_add_block_from(m, -1, 1, (int32_t)h_bid);
    if (interp_bid < 0 || ext_bid < 0) {
        return -1;
    }
    uint32_t seal_vm = mj_cfg_block_viter_mask(m, (int32_t)h_bid) |
                       mj_cfg_header_own_viter_mask(m, (int32_t)h_bid);
    uint32_t seal_lm = mj_cfg_block_lease_mask(m, (int32_t)h_bid);
    int32_t bail_bid = mj_cfg_seal_exit_for_masks(m, interp_bid,
                                                  seal_vm, seal_lm);
    if (bail_bid < 0) {
        return -1;
    }
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, ext_bid, entry_w, MJ_FRAME_LIVE, NULL);
    if (_PyMethodOpt_DomEmitFactGuards(&be, f, bail_bid) < 0) {
        return -1;
    }
    uint64_t guarded_unc = f->slot_is_int | f->slot_is_float |
                           f->slot_is_tagged_index;
    for (uint8_t i = 0; i < f->nobj; i++) {
        if ((f->obj[i].exact_tp == (const void *)&_PyNone_Type ||
             f->obj[i].exact_tp == (const void *)&PyBool_Type) &&
            f->obj[i].slot >= 0 && f->obj[i].slot < MJ_DOM_MAX_SLOTS)
        {
            guarded_unc |= (1ULL << f->obj[i].slot);
        }
    }
    uint64_t extra_unc = f->slot_is_uncounted & ~guarded_unc;
    while (extra_unc != 0) {
        int sl = __builtin_ctzll(extra_unc);
        extra_unc &= extra_unc - 1ULL;
        if (m->blocks[ext_bid].ir->nins + 16u >= _PyJIT_MAX_INS ||
            m->blocks[ext_bid].nguards + 2u >= MJ_MAX_BLOCK_GUARDS)
        {
            return -1;
        }
        if (_PyMethodJit_BeEmitSlotNoObjectCloseGuard(&be, sl, bail_bid) < 0) {
            return -1;
        }
    }
    if (m->epoch_tpl_slot_plus1 != 0) {
        mj_dom_emit_save_epoch_be(&be, (uint16_t)(m->epoch_tpl_slot_plus1 - 1u));
    }
    mj_cfg_set_jump(m, ext_bid, (int32_t)h_bid);
    return m->failed ? -1 : ext_bid;
}


void
mj_dom_collect_fc_edges(const MJMethod *m, const MJDomTree *dt,
                        MJFcMap *fc)
{
    memset(fc, 0, sizeof(*fc));
    uint32_t nb = dt->nb;
    uint32_t count = 0;
    int any_cand = 0;
    for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
        uint32_t bi = dt->rpo_order[ri];
        const MJBlock *b = &m->blocks[bi];
        if (b->term == MJ_TERM_EXIT_DISPATCH && b->u.dispatch.fast_call &&
            !b->u.dispatch.tail_tuple2 && !b->is_cold) {
            count++;
            any_cand = 1;
        }
        if (dt->is_must_ext[bi] && !b->is_cold &&
            mj_cfg_entry_kind(m, (int32_t)bi) == MJ_ENTRY_EXTERNAL &&
            mj_cfg_entry_word_of_block(m, bi) > 0 &&
            !dt->is_jw_hdr[bi] && !dt->is_cold_rejoin[bi]) {
            any_cand = 1;
        }
    }
    if (!any_cand) {
        return;
    }
    if (count > 0) {
        fc->edges = _PyJitZone_Alloc(&((MJMethod *)m)->zone,
                                     (size_t)count * sizeof(MJFcEdge));
        if (fc->edges == NULL) {
            return;
        }
    }
    fc->is_fc_ret = _PyJitZone_Alloc(&((MJMethod *)m)->zone, (size_t)nb);
    uint8_t *disallowed = _PyJitZone_Alloc(&((MJMethod *)m)->zone, (size_t)nb);
    if (fc->is_fc_ret == NULL || disallowed == NULL) {
        fc->edges = NULL;
        fc->is_fc_ret = NULL;
        return;
    }
    memset(fc->is_fc_ret, 0, (size_t)nb);
    memset(disallowed, 0, (size_t)nb);
    /* Disallow blocks targeted by guards, Resume.Poll, or exc handlers. */
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!dt->reach[bi]) {
            continue;
        }
        const MJBlock *b = &m->blocks[bi];
        for (uint16_t g = 0; g < b->nguards; g++) {
            int32_t gt = b->guard_targets[g];
            if (gt >= 0 && (uint32_t)gt < nb) {
                disallowed[gt] = 1;
            }
        }
    }
    int prev_is_resume = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head) {
            continue;
        }
        int32_t eb = m->winfo[w].entry_block;
        if (eb >= 0 && (uint32_t)eb < nb &&
            (w == 0 || prev_is_resume || m->winfo[w].is_exc_handler ||
             m->winfo[w].tuple2_ret_w != UINT32_MAX ||
             m->winfo[w].is_tuple2_const_ret ||
             m->winfo[w].is_tuple2_unpack_ret)) {
            disallowed[eb] = 1;
        }
        prev_is_resume = (_PyIR_HandlerFamily[m->winfo[w].handler] == IR_FAMILY_Resume);
    }
    for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
        uint32_t bi = dt->rpo_order[ri];
        const MJBlock *b = &m->blocks[bi];
        if (b->term == MJ_TERM_EXIT_DISPATCH && b->u.dispatch.fast_call &&
            !b->u.dispatch.tail_tuple2 && !b->is_cold) {
            uint32_t rw = b->u.dispatch.ret_w;
            if (rw == 0 || rw >= m->nwords || !m->winfo[rw].is_head ||
                !m->winfo[rw].lowered) {
                continue;
            }
            int32_t rb = m->winfo[rw].entry_block;
            if (rb < 0 || (uint32_t)rb >= nb || m->blocks[rb].is_cold ||
                mj_cfg_entry_kind(m, rb) != MJ_ENTRY_EXTERNAL ||
                mj_cfg_entry_word_of_block(m, (uint32_t)rb) != (int32_t)rw ||
                !dt->is_must_ext[rb] || dt->is_jw_hdr[rb] ||
                dt->is_cold_rejoin[rb] || disallowed[rb]) {
                continue;
            }
            fc->edges[fc->nedges++] = (MJFcEdge){ .call_bi = bi, .ret_bi = (uint32_t)rb };
            fc->is_fc_ret[rb] = 1;
            fc->has_fc_ret = 1;
            continue;
        }
        /* Also catch call-return blocks whose hot predecessor was inlined
         * (so the hot path jumps directly to bi, while cold slow-path calls
         * return via winfo[entry_w].entry_block = ext_bi). */
        if (dt->is_must_ext[bi] && !b->is_cold &&
            mj_cfg_entry_kind(m, (int32_t)bi) == MJ_ENTRY_EXTERNAL &&
            mj_cfg_entry_word_of_block(m, bi) > 0 &&
            !dt->is_jw_hdr[bi] && !dt->is_cold_rejoin[bi] && !disallowed[bi])
        {
            for (uint32_t pi = dt->pred_off[bi]; pi < dt->pred_off[bi + 1]; pi++) {
                uint32_t p = dt->pred_edges[pi];
                if (p != dt->root && p < nb && !m->blocks[p].is_cold) {
                    fc->is_fc_ret[bi] = 1;
                    fc->has_fc_ret = 1;
                    break;
                }
            }
        }
    }
}

static int
mj_dom_install_ext_adapter(MJMethod *m, uint32_t nb, uint32_t u,
                           const MJDomTree *dt, const MJDomFacts *in_f,
                           const int32_t *licm_ph_of_hdr, uint32_t licm_ph_len,
                           const MJFcMap *fc, int is_fc_r, uint8_t *fc_has_ext)
{
    int32_t ph = (licm_ph_of_hdr != NULL && u < licm_ph_len)
        ? licm_ph_of_hdr[u] : -1;
    /* Resolve owning word via MJEntryKind / winfo[].entry_block rather than
     * py_word != -1 so synthetic blocks installed as external entries (e.g.
     * LICM preheaders with py_word == -1) are sealed or wrapped identically. */
    int32_t entry_w = mj_cfg_entry_word_of_block(m, u);
    if (ph >= 0 && m->blocks[u].py_word >= 0) {
        entry_w = m->blocks[u].py_word;
    }
    else if (entry_w < 0 && m->blocks[u].py_word >= 0) {
        entry_w = m->blocks[u].py_word;
    }
    if (entry_w < 0) {
        return 0;
    }
    int changed = mj_cfg_mark_no_ext_entry(m, (int32_t)u);
    int32_t cur_eb = m->winfo[entry_w].entry_block;
    if (!(dt->is_jw_hdr[u] || is_fc_r)) {
        return changed;
    }
    if (ph >= 0) {
        /* Never install an external adapter jumping directly to `u` when LICM
         * hoisted invariants into `ph`; only wrap `ph` itself if it is still
         * an active external entry. */
        if (cur_eb != ph || mj_cfg_entry_kind(m, ph) == MJ_ENTRY_INTERNAL) {
            return changed;
        }
    }
    else if (cur_eb != (int32_t)u) {
        return changed;
    }
    /* When LICM placed a preheader `ph` at winfo[entry_w].entry_block, guard
     * `in_f[ph]` (not `in_f[u]`, which the loop backedge may have weakened)
     * and seal `ph` so external entries cannot bypass the adapter. */
    uint32_t target_bid = (ph >= 0) ? (uint32_t)ph : u;
    if (target_bid != u) {
        if (target_bid >= nb || dt->is_must_ext[target_bid]) {
            return changed;
        }
        changed |= mj_cfg_mark_no_ext_entry(m, (int32_t)target_bid);
    }
    int32_t ext_bid = mj_dom_emit_hdr_ext_adapter(
        m, target_bid, (uint32_t)entry_w, &in_f[target_bid]);
    if (ext_bid < 0) {
        return changed;
    }
    (void)mj_cfg_redirect_entries(m, (int32_t)target_bid, ext_bid);
    if (target_bid != u) {
        (void)mj_cfg_redirect_entries(m, (int32_t)u, ext_bid);
    }
    mj_cfg_set_entry(m, (uint32_t)entry_w, ext_bid);
    _PyMethodOpt_RedirectColdEdgesTo(m, nb, (int32_t)u, ext_bid);
    if (target_bid != u) {
        _PyMethodOpt_RedirectColdEdgesTo(m, nb, (int32_t)target_bid, ext_bid);
    }
    if (is_fc_r) {
        if (fc_has_ext != NULL) {
            fc_has_ext[u] = 1;
        }
        for (uint32_t fi = 0; fi < fc->nedges; fi++) {
            if (fc->edges[fi].ret_bi == u) {
                mj_cfg_set_dispatch_ret1(m, fc->edges[fi].call_bi, (int32_t)u);
            }
        }
    }
    return 1;
}

int
mj_dom_mark_no_ext_entries(MJMethod *m, const MJDomTree *dt,
                           const MJDomFacts *in_f,
                           const MJDomInitSet *init_in,
                           const uint8_t *used_cross,
                           const int32_t *licm_ph_of_hdr, uint32_t licm_ph_len,
                           const MJFcMap *fc, uint8_t *fc_has_ext)
{
    uint32_t nb = dt->nb;
    uint8_t *vis = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint32_t *q = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    if (vis == NULL || q == NULL) {
        return 0;
    }
    memset(vis, 0, (size_t)nb);
    uint32_t qh = 0, qt = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        int is_fc_r = (fc != NULL && fc->is_fc_ret != NULL && fc->is_fc_ret[bi]);
        int rejoin_ok = !dt->is_cold_rejoin[bi] ||
            (dt->cold_rejoin_safe != NULL && dt->cold_rejoin_safe[bi]);
        int has_in = !_PyMethodOpt_DomFactsEmpty(&in_f[bi]) ||
                     (init_in != NULL && init_in[bi].n != 0);
        if (used_cross[bi] && (!dt->is_must_ext[bi] || is_fc_r) && rejoin_ok &&
            has_in) {
            vis[bi] = 1;
            q[qt++] = bi;
        }
    }
    int added_blocks = 0;
    while (qh < qt) {
        uint32_t u = q[qh++];
        int is_fc_r = (fc != NULL && fc->is_fc_ret != NULL && fc->is_fc_ret[u]);
        if (mj_dom_install_ext_adapter(m, nb, u, dt, in_f,
                                       licm_ph_of_hdr, licm_ph_len,
                                       fc, is_fc_r, fc_has_ext)) {
            added_blocks = 1;
        }
        if (is_fc_r) {
            for (uint32_t fi = 0; fi < fc->nedges; fi++) {
                if (fc->edges[fi].ret_bi == u) {
                    uint32_t p = fc->edges[fi].call_bi;
                    int p_fc = (fc->is_fc_ret[p] != 0);
                    int p_has = !_PyMethodOpt_DomFactsEmpty(&in_f[p]) ||
                                (init_in != NULL && init_in[p].n != 0);
                    if (p < nb && !vis[p] && (!dt->is_must_ext[p] || p_fc) &&
                        p_has) {
                        vis[p] = 1;
                        q[qt++] = p;
                    }
                }
            }
        }
        for (uint32_t pi = dt->pred_off[u]; pi < dt->pred_off[u + 1]; pi++) {
            uint32_t p = dt->pred_edges[pi];
            int p_fc = (fc != NULL && fc->is_fc_ret != NULL && p < nb && fc->is_fc_ret[p]);
            int p_ok = (p < nb && !m->blocks[p].is_cold) &&
                (!dt->is_cold_rejoin[p] ||
                 (dt->cold_rejoin_safe != NULL && dt->cold_rejoin_safe[p]));
            int p_has = (p < nb) &&
                (!_PyMethodOpt_DomFactsEmpty(&in_f[p]) ||
                 (init_in != NULL && init_in[p].n != 0));
            if (p_ok && !vis[p] && (!dt->is_must_ext[p] || p_fc) && p_has) {
                vis[p] = 1;
                q[qt++] = p;
            }
        }
        if (dt->is_cold_rejoin[u] && dt->cold_rejoin_safe != NULL &&
            dt->cold_rejoin_safe[u]) {
            int32_t d = (dt->cold_rejoin_dom != NULL)
                ? dt->cold_rejoin_dom[u] : dt->idom[u];
            int d_fc = (fc != NULL && fc->is_fc_ret != NULL && d >= 0 &&
                        (uint32_t)d < nb && fc->is_fc_ret[d]);
            int d_has = (d >= 0 && (uint32_t)d < nb) &&
                (!_PyMethodOpt_DomFactsEmpty(&in_f[d]) ||
                 (init_in != NULL && init_in[d].n != 0));
            if (d >= 0 && (uint32_t)d < nb && !vis[d] &&
                (!dt->is_must_ext[d] || d_fc) &&
                (!dt->is_cold_rejoin[d] || dt->cold_rejoin_safe[d]) &&
                d_has) {
                vis[d] = 1;
                q[qt++] = (uint32_t)d;
            }
        }
    }
    /* Any loop header that had LICM PH created without getting an ext_H
     * adapter still needs external entry and cold edges routed through PH. */
    if (licm_ph_of_hdr != NULL) {
        for (uint32_t h = 0; h < licm_ph_len; h++) {
            if (licm_ph_of_hdr[h] >= 0 &&
                mj_cfg_redirect_entries(m, (int32_t)h, licm_ph_of_hdr[h]))
            {
                (void)mj_cfg_mark_no_ext_entry(m, (int32_t)h);
                _PyMethodOpt_RedirectColdEdgesTo(m, nb, (int32_t)h, licm_ph_of_hdr[h]);
                added_blocks = 1;
            }
        }
    }
    return added_blocks;
}

#endif  /* _PY_JIT_SUPPORTED */
