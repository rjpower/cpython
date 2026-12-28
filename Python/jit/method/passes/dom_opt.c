/*
 * Dominator dataflow solver and top-level _PyMethodPass_DomOpt pipeline pass.
 *
 * Seeds entry facts, iterates cross-block dominator meet/transfer to a bounded
 * fixed point (failing closed on non-convergence), runs LICM via
 * _PyMethodOpt_DomLicm, applies block rewrites, inlines hot RetireFixed blocks,
 * installs external-entry guards via entry_adapters.c, and re-seals virtual
 * iterator boundaries after CFG edits.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_bitutils.h"        // _Py_popcount32()
#include "pycore_code.h"            // _PyCode_IRFixed()

#ifdef _PY_JIT_SUPPORTED

#include "dom_internal.h"
#include "cfg_iter.h"

static void
mj_dom_seed_entry_facts(const MJMethod *m, const MJDomTree *dt,
                        uint32_t bi, MJDomFacts *cur_in)
{
    PyCodeObject *co = m->code;
    if (co == NULL || !(co->co_flags & CO_OPTIMIZED) ||
        (co->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) != 0 ||
        m->nwords == 0 || m->winfo[0].handler != ROP_HANDLER_Start_Frame) {
        return;
    }
    int32_t b0 = m->winfo[0].entry_block;
    int32_t b1 = -1;
    int32_t b2 = -1;
    int is_entry = ((int32_t)bi == b0);
    int is_poll = 0;
    int is_body_entry = 0;
    if (m->nwords > 1 && m->winfo[1].handler == ROP_HANDLER_Resume_Poll) {
        b1 = m->winfo[1].entry_block;
        is_poll = (b1 == (int32_t)bi);
        uint32_t w2 = 1u + (uint32_t)_PyIR_WordLength(m->words[1]);
        if (w2 < m->nwords && m->winfo[w2].is_head &&
            !m->winfo[w2].is_exc_handler &&
            m->winfo[w2].entry_block == (int32_t)bi &&
            !dt->is_cold_rejoin[bi]) {
            b2 = m->winfo[w2].entry_block;
            is_body_entry = 1;
        }
    }
    if (!is_entry && !is_poll && !is_body_entry) {
        return;
    }
    for (uint32_t pi = dt->pred_off[bi]; pi < dt->pred_off[bi + 1]; pi++) {
        uint32_t p = dt->pred_edges[pi];
        if (p == dt->root) {
            continue;
        }
        if ((is_poll || is_body_entry) && (int32_t)p == b0) {
            continue;
        }
        if (is_body_entry && b1 >= 0 && (int32_t)p == b1) {
            continue;
        }
        return;
    }
    (void)b2;
    int nparams = co->co_argcount + co->co_kwonlyargcount +
                  ((co->co_flags & CO_VARARGS) ? 1 : 0) +
                  ((co->co_flags & CO_VARKEYWORDS) ? 1 : 0);
    int nfixed = _PyCode_IRFixed(co);
    int llimit = co->co_nlocalsplus;
    if (llimit > nfixed) {
        llimit = nfixed;
    }
    if (llimit > MJ_DOM_MAX_SLOTS) {
        llimit = MJ_DOM_MAX_SLOTS;
    }
    for (int s = nparams; s < llimit; s++) {
        if (_PyLocals_GetKind(co->co_localspluskinds, s) == CO_FAST_LOCAL) {
            cur_in->slot_is_uncounted |= (1ULL << s);
        }
    }
    const _PyCodeIR *cir = _PyCode_IR(co);
    int nslots = (int)cir->nslots;
    if (nslots > MJ_DOM_MAX_SLOTS) {
        nslots = MJ_DOM_MAX_SLOTS;
    }
    int disc_slot = nfixed - 1;
    if (disc_slot >= co->co_nlocalsplus + (int)cir->nconst &&
        disc_slot < nslots)
    {
        cur_in->slot_is_uncounted |= (1ULL << disc_slot);
    }
    for (int s = nfixed; s < nslots; s++) {
        cur_in->slot_is_uncounted |= (1ULL << s);
    }
}


static int
mj_dom_branch_out_equal(const MJDomBranchOut *a, const MJDomBranchOut *b)
{
    if (a->has_true != b->has_true || a->has_false != b->has_false) {
        return 0;
    }
    if (a->has_true &&
        (!mj_dom_facts_equal(&a->f_true, &b->f_true) ||
         !mj_dom_init_equal(&a->init_true, &b->init_true)))
    {
        return 0;
    }
    if (a->has_false &&
        (!mj_dom_facts_equal(&a->f_false, &b->f_false) ||
         !mj_dom_init_equal(&a->init_false, &b->init_false)))
    {
        return 0;
    }
    return 1;
}

/* Keep at most `max_extra` extra uncounted-only slot bits in `f` for cold
 * Jump.Warm external-entry adapters so ext_H stays bounded. */
static void
mj_dom_filter_jw_hdr_facts(MJDomFacts *f, uint64_t slot_rc_mask)
{
    uint64_t raw_unc = f->slot_is_uncounted & slot_rc_mask;
    _PyMethodOpt_DomFilterGuardableFacts(f);
    uint64_t extra = raw_unc & ~f->slot_is_uncounted;
    if (extra == 0) {
        return;
    }
    uint64_t existing = f->slot_is_int | f->slot_is_float |
                        f->slot_is_obj | f->slot_is_tagged_index;
    for (uint8_t i = 0; i < f->nobj; i++) {
        if (f->obj[i].slot >= 0 && f->obj[i].slot < MJ_DOM_MAX_SLOTS) {
            existing |= (1ULL << f->obj[i].slot);
        }
    }
    int nexisting = _Py_popcount32((uint32_t)existing) +
                    _Py_popcount32((uint32_t)(existing >> 32));
    int budget = 32 - nexisting;
    if (budget > 12) {
        budget = 12;
    }
    while (extra != 0 && budget > 0) {
        int sl = __builtin_ctzll(extra);
        extra &= extra - 1ULL;
        f->slot_is_uncounted |= (1ULL << sl);
        budget--;
    }
}

static uint64_t
mj_dom_compute_rc_slot_mask(const MJMethod *m, const MJDomTree *dt)
{
    uint64_t mask = 0;
    int hwm = (m->exec != NULL && m->exec->const_first <= 64)
        ? (int)m->exec->const_first : 64;
    int discard = (m->exec != NULL)
        ? (int)(m->exec->const_first + m->exec->nconst) : -1;
    MJRpoIter rit = mj_rpo_iter_init(dt);
    uint32_t bi;
    while (mj_rpo_next(&rit, &bi)) {
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, jit_block_id((int32_t)bi));
        JitInsSpan sp = _PyJitIR_Span(ir);
        for (uint32_t k = 0; k < sp.n; k++) {
            const _PyJitIns *ins = &sp.ins[k];
            if ((ins->op == _PyJIT_OP_own_Close || ins->op == _PyJIT_OP_own_Dup) &&
                ins->nargs == 1)
            {
                _PyJitRef v = _PyJitSpan_Operands(sp, ins)[0];
                int sl = -1;
                if (v < k && mj_is_cur_frame_slot_load(ir, &sp.ins[v], &sl) &&
                    sl >= 0 && sl < MJ_DOM_MAX_SLOTS)
                {
                    mask |= (1ULL << sl);
                }
            }
            else if (ins->op == _PyJIT_OP_own_RetireFixed) {
                if (hwm == 64) {
                    mask |= ~0ULL;
                }
                else if (hwm > 0) {
                    mask |= ((1ULL << hwm) - 1ULL);
                }
                if (discard >= 0 && discard < MJ_DOM_MAX_SLOTS) {
                    mask |= (1ULL << discard);
                }
            }
        }
    }
    return mask;
}

static void
mj_dom_meet_preds(MJMethod *m, const MJDomTree *dt, uint32_t bi,
                  const MJDomFacts *in_f, const MJDomFacts *out_f,
                  const int32_t *br_idx, const MJDomBranchOut *br_out,
                  const MJDomInitSet *init_in, const MJDomInitSet *init_out,
                  const uint8_t *computed, int widen,
                  uint64_t ro_slots, uint64_t slot_rc_mask, const MJFcMap *fc,
                  MJDomFacts *cur_in, MJDomInitSet *cur_init_in,
                  int *any_skipped)
{
    *cur_in = (MJDomFacts){0};
    if (cur_init_in != NULL) {
        *cur_init_in = (MJDomInitSet){0};
    }
    int is_fc_r = (fc != NULL && fc->is_fc_ret != NULL && fc->is_fc_ret[bi]);
    if (dt->is_must_ext[bi] && !is_fc_r) {
        mj_dom_seed_entry_facts(m, dt, bi, cur_in);
        return;
    }
    int have = 0;
    int have_init = 0;
    if (is_fc_r) {
        for (uint32_t fi = 0; fi < fc->nedges; fi++) {
            if (fc->edges[fi].ret_bi != bi) {
                continue;
            }
            uint32_t p = fc->edges[fi].call_bi;
            if (!computed[p]) {
                *any_skipped = 1;
                continue;
            }
            MJDomFacts tmp = out_f[p];
            mj_dom_make_fc_tentative(&tmp, ro_slots);
            if (!have) {
                *cur_in = tmp;
                have = 1;
            }
            else {
                mj_dom_facts_meet(cur_in, &tmp);
            }
        }
    }
    if (dt->is_cold_rejoin[bi]) {
        if (dt->cold_rejoin_safe == NULL || !dt->cold_rejoin_safe[bi]) {
            return;
        }
        uint32_t d = (uint32_t)((dt->cold_rejoin_dom != NULL)
            ? dt->cold_rejoin_dom[bi] : dt->idom[bi]);
        if (!computed[d]) {
            *any_skipped = 1;
            return;
        }
        MJDomFacts cold_f;
        MJDomInitSet cold_init = {0};
        if (dt->cold_rejoin_from_out[bi]) {
            cold_f = out_f[d];
            if (init_out != NULL) {
                cold_init = init_out[d];
            }
        }
        else if (dt->cold_rejoin_dom_k != NULL && dt->cold_rejoin_dom_k[bi] > 0) {
            if (!mj_dom_facts_before_ins(m,
                                         jit_block_id((int32_t)d),
                                         &in_f[d], dt->cold_rejoin_dom_k[bi],
                                         ro_slots, &cold_f))
            {
                cold_f = in_f[d];
            }
            if (init_in != NULL) {
                cold_init = init_in[d];
            }
        }
        else {
            cold_f = in_f[d];
            if (init_in != NULL) {
                cold_init = init_in[d];
            }
        }
        uint64_t ckill = mj_slotset_lo_mask(&dt->cold_kill_slots[bi]);
        if (ro_slots != 0 && (dt->cold_kill_heap[bi] & MJ_HEAP_PYTHON) != 0) {
            mj_dom_mark_call_tentative(&cold_f, ro_slots, ckill,
                                       dt->cold_kill_heap[bi]);
        }
        else {
            mj_dom_clear_slots_mask(&cold_f, ckill);
            if (dt->cold_kill_heap[bi] != MJ_HEAP_NONE) {
                mj_dom_clear_heap(&cold_f, dt->cold_kill_heap[bi]);
            }
        }
        mj_dom_init_clear_slots_mask(&cold_init, ckill);
        cold_f.tpl_is_int = 0;
        cold_f.tpl_is_float = 0;
        cold_f.tpl_is_uncounted = 0;
        *cur_in = cold_f;
        have = 1;
        if (cur_init_in != NULL) {
            *cur_init_in = cold_init;
            have_init = 1;
        }
    }
    for (uint32_t pi = dt->pred_off[bi]; pi < dt->pred_off[bi + 1]; pi++) {
        uint32_t p = dt->pred_edges[pi];
        if (p == dt->root) {
            if (is_fc_r) {
                continue;
            }
            *cur_in = (MJDomFacts){0};
            if (cur_init_in != NULL) {
                *cur_init_in = (MJDomInitSet){0};
            }
            return;
        }
        JitBlockId p_id = jit_block_id((int32_t)p);
        if (_PyMethodCfg_IsCold(m, p_id)) {
            continue;
        }
        if (!computed[p]) {
            *any_skipped = 1;
            continue;
        }
        const MJDomFacts *pf = &out_f[p];
        const MJDomInitSet *pi_init = (init_out != NULL) ? &init_out[p] : NULL;
        if (br_idx != NULL && br_out != NULL && br_idx[p] >= 0) {
            const MJDomBranchOut *bo = &br_out[br_idx[p]];
            if (bo->has_true && _PyMethodOpt_PredIsPureBranchArm(m, p_id, bi, 0)) {
                pf = &bo->f_true;
                if (pi_init != NULL) {
                    pi_init = &bo->init_true;
                }
            }
            else if (bo->has_false && _PyMethodOpt_PredIsPureBranchArm(m, p_id, bi, 1)) {
                pf = &bo->f_false;
                if (pi_init != NULL) {
                    pi_init = &bo->init_false;
                }
            }
        }
        if (!have) {
            *cur_in = *pf;
            have = 1;
        }
        else {
            mj_dom_facts_meet(cur_in, pf);
        }
        if (cur_init_in != NULL && pi_init != NULL) {
            if (!have_init) {
                *cur_init_in = *pi_init;
                have_init = 1;
            }
            else {
                mj_dom_init_meet(cur_init_in, pi_init);
            }
        }
    }
    if (widen && have && dt->loop_id_of_hdr != NULL) {
        int16_t lid = dt->loop_id_of_hdr[bi];
        if (lid >= 0) {
            uint64_t lws = mj_slotset_lo_mask(&dt->loop_writes_slot[lid]);
            uint8_t lmh = dt->loop_may_mutate_heap[lid];
            if (ro_slots != 0 && (lmh & MJ_HEAP_PYTHON) != 0) {
                mj_dom_mark_call_tentative(cur_in, ro_slots, lws, lmh);
            }
            else {
                mj_dom_clear_slots_mask(cur_in, lws);
                if (lmh != MJ_HEAP_NONE) {
                    mj_dom_clear_heap(cur_in, lmh);
                }
            }
            if (cur_init_in != NULL) {
                mj_dom_init_clear_slots_mask(cur_init_in, lws);
            }
        }
    }
    if (have && (dt->is_jw_hdr[bi] || is_fc_r)) {
        if (dt->is_jw_hdr[bi] && !is_fc_r) {
            mj_dom_filter_jw_hdr_facts(cur_in, slot_rc_mask);
        }
        else {
            _PyMethodOpt_DomFilterGuardableFacts(cur_in);
        }
        if (cur_init_in != NULL) {
            *cur_init_in = (MJDomInitSet){0};
        }
    }
}

typedef struct {
    MJMethod *m;
    const MJDomTree *dt;
    MJDomFacts *in_f;
    MJDomFacts *out_f;
    const int32_t *br_idx;
    MJDomBranchOut *br_out;
    MJDomInitSet *init_in;
    MJDomInitSet *init_out;
    uint8_t *computed;
    uint64_t ro_slots;
    uint64_t slot_rc_mask;
    const MJFcMap *fc;
} MJCyclicDfCtx;

static JitDataflowStep
mj_dom_cyclic_df_sweep(void *ctx_p, uint32_t iter)
{
    MJCyclicDfCtx *c = (MJCyclicDfCtx *)ctx_p;
    int widen = (iter >= 3u);
    int df_changed = 0;
    int any_skipped = 0;
    MJRpoIter rit = mj_rpo_iter_init(c->dt);
    uint32_t bi;
    while (mj_rpo_next(&rit, &bi)) {
        MJDomFacts cur_in;
        MJDomInitSet cur_init_in;
        mj_dom_meet_preds(c->m, c->dt, bi, c->in_f, c->out_f, c->br_idx,
                          c->br_out, c->init_in, c->init_out, c->computed,
                          widen, c->ro_slots, c->slot_rc_mask, c->fc, &cur_in,
                          c->init_in != NULL ? &cur_init_in : NULL,
                          &any_skipped);
        int was_computed = c->computed[bi];
        if (was_computed && mj_dom_facts_equal(&c->in_f[bi], &cur_in) &&
            (c->init_in == NULL ||
             mj_dom_init_equal(&c->init_in[bi], &cur_init_in)))
        {
            /* Transfer is pure deterministic in (block, in_f, init_in):
             * unchanged inputs guarantee identical outputs. */
            continue;
        }
        c->in_f[bi] = cur_in;
        if (c->init_in != NULL) {
            c->init_in[bi] = cur_init_in;
        }
        df_changed = 1;
        MJDomFacts next_out;
        MJDomInitSet next_init_out;
        MJDomBranchOut next_br = {0};
        MJDomBranchOut *cur_br =
            (c->br_idx != NULL && c->br_out != NULL && c->br_idx[bi] >= 0)
            ? &c->br_out[c->br_idx[bi]] : NULL;
        (void)mj_dom_transfer_block_ex(
            c->m, jit_block_id((int32_t)bi), &c->in_f[bi], &next_out, 0, NULL,
            c->ro_slots, NULL,
            c->init_in != NULL ? &c->init_in[bi] : NULL,
            c->init_out != NULL ? &next_init_out : NULL,
            cur_br != NULL ? &next_br : NULL);
        if (!was_computed || !mj_dom_facts_equal(&c->out_f[bi], &next_out) ||
            (c->init_out != NULL &&
             !mj_dom_init_equal(&c->init_out[bi], &next_init_out)) ||
            (cur_br != NULL && !mj_dom_branch_out_equal(cur_br, &next_br)))
        {
            c->out_f[bi] = next_out;
            if (c->init_out != NULL) {
                c->init_out[bi] = next_init_out;
            }
            if (cur_br != NULL) {
                *cur_br = next_br;
            }
            c->computed[bi] = 1;
        }
    }
    return (!df_changed && !any_skipped) ? JIT_DF_CONVERGED : JIT_DF_CHANGED;
}

static JIT_MUST_USE JitConvergence mj_dom_run_cyclic_df(
    MJMethod *m, const MJDomTree *dt,
    MJDomFacts *in_f, MJDomFacts *out_f,
    const int32_t *br_idx, MJDomBranchOut *br_out,
    MJDomInitSet *init_in, MJDomInitSet *init_out,
    uint8_t *computed, uint64_t ro_slots,
    uint64_t slot_rc_mask, const MJFcMap *fc)
{
    uint32_t nb = dt->nb;
    memset(computed, 0, (size_t)nb);
    MJCyclicDfCtx sctx = {
        .m = m,
        .dt = dt,
        .in_f = in_f,
        .out_f = out_f,
        .br_idx = br_idx,
        .br_out = br_out,
        .init_in = init_in,
        .init_out = init_out,
        .computed = computed,
        .ro_slots = ro_slots,
        .slot_rc_mask = slot_rc_mask,
        .fc = fc,
    };
    JitDataflowSpec spec = {
        .sweep = mj_dom_cyclic_df_sweep,
        .ctx = &sctx,
        .max_iters = 6u,
    };
    return _PyJitDataflow_Solve(&spec, NULL);
}

static int
mj_dom_seed_entry_epochs(MJMethod *m, const MJDomTree *dt,
                         const uint8_t *fc_has_ext, uint16_t epoch_slot)
{
    /* All external method entries (entry0, fast_entry*, shared_prologue,
     * inline hot prologues) seed epoch_slot once in their prologue. Here we
     * only need to refresh epoch_slot at unsafe in-method cold rejoins where
     * a cold path may have mutated types and jumped back into hot code. */
    for (uint32_t bi = 0; bi < dt->nb; bi++) {
        if (!dt->reach[bi]) {
            continue;
        }
        int needs_seed = dt->is_cold_rejoin[bi] &&
            (dt->cold_rejoin_safe == NULL || !dt->cold_rejoin_safe[bi]);
        if (!needs_seed || (fc_has_ext != NULL && fc_has_ext[bi])) {
            continue;
        }
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (_PyMethodCfg_IsCold(m, bid)) {
            continue;
        }
        if (mj_dom_prepend_save_epoch(m, bid, epoch_slot) < 0) {
            return -1;
        }
    }
    return 0;
}

static void
mj_dom_alloc_branch_table(MJMethod *m, const MJDomTree *dt,
                          int32_t **out_br_idx, MJDomBranchOut **out_br_out)
{
    uint32_t nb = dt->nb;
    uint32_t nbranch = 0;
    MJRpoIter rit = mj_rpo_iter_init(dt);
    uint32_t bi;
    while (mj_rpo_next(&rit, &bi)) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (_PyMethodCfg_TermKind(m, bid) == MJ_TERM_BRANCH) {
            JitBlockId s0 = _PyMethodCfg_Succ(m, bid, 0);
            JitBlockId s1 = _PyMethodCfg_Succ(m, bid, 1);
            if (jit_block_is_valid(s0) && jit_block_is_valid(s1) &&
                !jit_block_eq(s0, s1))
            {
                nbranch++;
            }
        }
    }
    if (nbranch == 0) {
        *out_br_idx = NULL;
        *out_br_out = NULL;
        return;
    }
    int32_t *idx = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(int32_t));
    MJDomBranchOut *arr = _PyJitZone_Alloc(&m->zone,
                                           (size_t)nbranch * sizeof(MJDomBranchOut));
    if (idx == NULL || arr == NULL) {
        *out_br_idx = NULL;
        *out_br_out = NULL;
        return;
    }
    for (uint32_t i = 0; i < nb; i++) {
        idx[i] = -1;
    }
    uint32_t cur = 0;
    rit = mj_rpo_iter_init(dt);
    while (mj_rpo_next(&rit, &bi)) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (_PyMethodCfg_TermKind(m, bid) == MJ_TERM_BRANCH) {
            JitBlockId s0 = _PyMethodCfg_Succ(m, bid, 0);
            JitBlockId s1 = _PyMethodCfg_Succ(m, bid, 1);
            if (jit_block_is_valid(s0) && jit_block_is_valid(s1) &&
                !jit_block_eq(s0, s1))
            {
                idx[bi] = (int32_t)cur++;
            }
        }
    }
    *out_br_idx = idx;
    *out_br_out = arr;
}

#if !defined(NDEBUG) || defined(Py_DEBUG)
/* Verify no block consuming cross-block facts (including synthetic
 * py_word == -1 LICM preheaders) remains an unguarded external entry. */
static void
mj_dom_assert_no_unguarded_ext_entries(const MJMethod *m, const MJDomTree *dt,
                                       const MJDomFacts *in_f,
                                       const MJDomInitSet *init_in,
                                       const uint8_t *used_cross,
                                       const MJFcMap *fc)
{
    for (uint32_t bi = 0; bi < dt->nb; bi++) {
        int is_fc_r = (fc->is_fc_ret != NULL && fc->is_fc_ret[bi]);
        int rejoin_ok = !dt->is_cold_rejoin[bi] ||
            (dt->cold_rejoin_safe != NULL && dt->cold_rejoin_safe[bi]);
        if (used_cross[bi] && !dt->is_must_ext[bi] && !is_fc_r &&
            rejoin_ok &&
            (!_PyMethodOpt_DomFactsEmpty(&in_f[bi]) || init_in[bi].n != 0))
        {
            assert(_PyMethodCfg_EntryKind(m, jit_block_id((int32_t)bi)) ==
                   MJ_ENTRY_INTERNAL);
        }
    }
}
#endif

int
_PyMethodPass_DomOpt(MJMethod *m, MJPassCtx *ctx)
{
    const MJDomTree *dt = _PyMethodAn_Dom(ctx, MJ_AN_DOM_FULL);
    if (dt == NULL) {
        return m->budget.exhausted ? MJ_PASS_BUDGET
             : (m->failed ? -1 : MJ_PASS_UNCHANGED);
    }
    uint32_t nb = dt->nb;
    MJDomFacts *in_f = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomFacts));
    MJDomFacts *out_f = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomFacts));
    MJDomInitSet *init_in = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomInitSet));
    MJDomInitSet *init_out = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomInitSet));
    uint8_t *computed = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint8_t *used_cross = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    if (in_f == NULL || out_f == NULL || init_in == NULL || init_out == NULL ||
        computed == NULL || used_cross == NULL) {
        return MJ_PASS_UNCHANGED;
    }
    memset(computed, 0, (size_t)nb);
    memset(used_cross, 0, (size_t)nb);

    int32_t *br_idx = NULL;
    MJDomBranchOut *br_out = NULL;
    mj_dom_alloc_branch_table(m, dt, &br_idx, &br_out);
    uint64_t slot_rc_mask = (m->tier == MJ_TIER_BASELINE)
        ? 0ULL : mj_dom_compute_rc_slot_mask(m, dt);

    uint64_t ro_slots = (m->tier == MJ_TIER_BASELINE)
        ? 0ULL : _PyMethodOpt_ComputeRoSlots(m);
    if (ro_slots != 0) {
        /* Disable epoch persistence if any entry block lacks IR headroom for
         * prepending the 4-instruction saved_epoch store. */
        MJRpoIter rit = mj_rpo_iter_init(dt);
        uint32_t bi;
        while (mj_rpo_next(&rit, &bi)) {
            if ((dt->is_must_ext[bi] || dt->is_cold_rejoin[bi]) &&
                _PyJitIR_NIns(_PyMethodCfg_BlockIR(m, jit_block_id((int32_t)bi))) + 4u >= _PyJIT_MAX_INS) {
                ro_slots = 0;
                break;
            }
        }
    }
    MJFcMap fc = {0};
    int want_fc = (m->tier != MJ_TIER_BASELINE &&
                   (ro_slots != 0 ||
                    m->plan.compile_globals != NULL ||
                    m->plan.compile_builtins != NULL));
    if (want_fc) {
        mj_dom_collect_fc_edges(m, dt, &fc);
    }

    uint32_t orig_epoch = _PyMethodCfg_Epoch(m);
    int any_changed = 0;
    int any_cross = 0;
    int cfg_changed = 0;
    int converged = 1;
    int32_t *licm_ph_of_hdr = NULL;
    uint32_t licm_ph_len = 0;
    int16_t epoch_slot = (m->plan.epoch_tpl_slot_plus1 != 0)
        ? (int16_t)(m->plan.epoch_tpl_slot_plus1 - 1u) : -1;

    if (dt->nloops == 0 && !fc.has_fc_ret && !dt->has_cold_dom_k) {
        /* Acyclic hot CFG without fast_call returns: single RPO pass */
        int dummy_skip = 0;
        MJRpoIter rit = mj_rpo_iter_init(dt);
        uint32_t bi;
        while (mj_rpo_next(&rit, &bi)) {
            mj_dom_meet_preds(m, dt, bi, in_f, out_f, br_idx, br_out,
                              init_in, init_out, computed, 0, ro_slots,
                              slot_rc_mask, NULL, &in_f[bi], &init_in[bi],
                              &dummy_skip);
            JitBlockId bid = jit_block_id((int32_t)bi);
            int used_in = 0;
            MJTermKind old_term = _PyMethodCfg_TermKind(m, bid);
            uint16_t old_nguards = _PyMethodCfg_NumGuards(m, bid);
            MJDomBranchOut *cur_br = (br_idx != NULL && br_out != NULL && br_idx[bi] >= 0)
                ? &br_out[br_idx[bi]] : NULL;
            if (mj_dom_transfer_block_ex(m, bid, &in_f[bi],
                                         &out_f[bi], 1, &used_in,
                                         ro_slots, &epoch_slot,
                                         &init_in[bi], &init_out[bi],
                                         cur_br)) {
                _PyMethodOpt_CompactBlockGuards(m, bid);
                _PyMethodOpt_DceBlock(m, bid);
                any_changed = 1;
                if (_PyMethodCfg_TermKind(m, bid) != old_term ||
                    _PyMethodCfg_NumGuards(m, bid) != old_nguards) {
                    cfg_changed = 1;
                }
                if (used_in) {
                    used_cross[bi] = 1;
                    any_cross = 1;
                }
            }
            MJBlockSlotMasks masks = _PyMethodCfg_SlotMasks(m, bid);
            if ((masks.uncounted & in_f[bi].slot_is_uncounted) != 0 ||
                (masks.ints & in_f[bi].slot_is_int) != 0 ||
                (masks.floats & in_f[bi].slot_is_float) != 0)
            {
                used_cross[bi] = 1;
                any_cross = 1;
            }
            computed[bi] = 1;
        }
    }
    else {
        /* Cyclic or fast_call CFG: fixed-point facts -> LICM -> re-converge & rewrite */
        converged = mj_dom_run_cyclic_df(m, dt, in_f, out_f, br_idx, br_out,
                                         init_in, init_out, computed,
                                         ro_slots, slot_rc_mask, &fc).converged;
        if (converged && dt->nloops > 0) {
            licm_ph_len = nb;
            licm_ph_of_hdr = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(int32_t));
            if (licm_ph_of_hdr != NULL) {
                for (uint32_t i = 0; i < nb; i++) {
                    licm_ph_of_hdr[i] = -1;
                }
            }
            int hoisted = _PyMethodOpt_DomLicm(m, dt, in_f, out_f, licm_ph_of_hdr);
            if (hoisted < 0) {
                return hoisted;
            }
            if (hoisted > 0) {
                any_changed = 1;
                cfg_changed = 1;
                if (_PyMethodCfg_SealPending(m) < 0) {
                    return -1;
                }
                dt = _PyMethodAn_Dom(ctx, MJ_AN_DOM_FULL);
                if (dt == NULL) {
                    return m->budget.exhausted ? MJ_PASS_BUDGET : -1;
                }
                nb = dt->nb;
                in_f = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomFacts));
                out_f = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomFacts));
                init_in = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomInitSet));
                init_out = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomInitSet));
                computed = _PyJitZone_Alloc(&m->zone, (size_t)nb);
                used_cross = _PyJitZone_Alloc(&m->zone, (size_t)nb);
                if (in_f == NULL || out_f == NULL || init_in == NULL ||
                    init_out == NULL || computed == NULL || used_cross == NULL) {
                    return -1;
                }
                memset(used_cross, 0, (size_t)nb);
                mj_dom_alloc_branch_table(m, dt, &br_idx, &br_out);
                if (m->tier != MJ_TIER_BASELINE) {
                    slot_rc_mask = mj_dom_compute_rc_slot_mask(m, dt);
                }
                if (want_fc) {
                    mj_dom_collect_fc_edges(m, dt, &fc);
                }
                converged = mj_dom_run_cyclic_df(m, dt, in_f, out_f, br_idx, br_out,
                                                 init_in, init_out, computed,
                                                 ro_slots, slot_rc_mask, &fc).converged;
            }
        }
        if (converged) {
            MJRpoIter rit = mj_rpo_iter_init(dt);
            uint32_t bi;
            while (mj_rpo_next(&rit, &bi)) {
                JitBlockId bid = jit_block_id((int32_t)bi);
                MJDomFacts tmp_out;
                MJDomInitSet tmp_init_out;
                int used_in = 0;
                MJTermKind old_term = _PyMethodCfg_TermKind(m, bid);
                uint16_t old_nguards = _PyMethodCfg_NumGuards(m, bid);
                if (mj_dom_transfer_block_ex(m, bid, &in_f[bi],
                                             &tmp_out, 1, &used_in,
                                             ro_slots, &epoch_slot,
                                             &init_in[bi], &tmp_init_out,
                                             NULL)) {
                    _PyMethodOpt_CompactBlockGuards(m, bid);
                    _PyMethodOpt_DceBlock(m, bid);
                    any_changed = 1;
                    if (_PyMethodCfg_TermKind(m, bid) != old_term ||
                        _PyMethodCfg_NumGuards(m, bid) != old_nguards) {
                        cfg_changed = 1;
                    }
                    if (used_in) {
                        used_cross[bi] = 1;
                        any_cross = 1;
                    }
                }
                MJBlockSlotMasks masks = _PyMethodCfg_SlotMasks(m, bid);
                if ((masks.uncounted & in_f[bi].slot_is_uncounted) != 0 ||
                    (masks.ints & in_f[bi].slot_is_int) != 0 ||
                    (masks.floats & in_f[bi].slot_is_float) != 0) {
                    used_cross[bi] = 1;
                    any_cross = 1;
                }
            }
        }
    }

    int newly_allocated_epoch = (epoch_slot >= 0 && m->plan.epoch_tpl_slot_plus1 == 0);
    if (newly_allocated_epoch) {
        m->plan.epoch_tpl_slot_plus1 = (uint16_t)(epoch_slot + 1);
        if ((uint32_t)epoch_slot < MJ_EBB_MAX_TPL) {
            m->plan.cache_tpl_mask |= (1ULL << (uint32_t)epoch_slot);
        }
    }

    if (converged && m->plan.nsites == 0) {
        int retire_inlined = mj_inline_hot_retire_fixed(
            m, dt, in_f, used_cross, &any_cross);
        if (retire_inlined < 0) {
            return -1;
        }
        if (retire_inlined > 0) {
            any_changed = 1;
            cfg_changed = 1;
        }
    }
    uint8_t *fc_has_ext = NULL;
    if (any_cross || licm_ph_of_hdr != NULL) {
        if (newly_allocated_epoch && fc.has_fc_ret) {
            fc_has_ext = _PyJitZone_Alloc(&m->zone, (size_t)nb);
            if (fc_has_ext != NULL) {
                memset(fc_has_ext, 0, (size_t)nb);
            }
        }
        if (mj_dom_mark_no_ext_entries(m, dt, in_f, init_in, used_cross,
                                       licm_ph_of_hdr, licm_ph_len,
                                       &fc, fc_has_ext)) {
            cfg_changed = 1;
        }
        if (m->failed) {
            return -1;
        }
#if !defined(NDEBUG) || defined(Py_DEBUG)
        mj_dom_assert_no_unguarded_ext_entries(m, dt, in_f, init_in,
                                              used_cross, &fc);
#endif
    }
    if (newly_allocated_epoch) {
        if (mj_dom_seed_entry_epochs(m, dt, fc_has_ext, (uint16_t)epoch_slot) < 0) {
            return -1;
        }
    }
    if (_PyMethodCfg_SealPending(m) < 0) {
        return -1;
    }
    int rc = MJ_PASS_UNCHANGED;
    if (any_changed || newly_allocated_epoch) {
        rc |= MJ_PASS_CHANGED_IR;
    }
    if (cfg_changed || _PyMethodCfg_Epoch(m) != orig_epoch) {
        rc |= MJ_PASS_CHANGED_CFG;
    }
    return rc;
}

#endif  /* _PY_JIT_SUPPORTED */
