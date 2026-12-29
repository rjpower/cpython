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
#include "pycore_value.h"           // PyValue_IsObject()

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

static int
mj_dom_has_safe_dealloc_close(const MJMethod *m, const MJDomTree *dt)
{
    MJRpoIter rit = mj_rpo_iter_init(dt);
    uint32_t bi;
    while (mj_rpo_next(&rit, &bi)) {
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, jit_block_id((int32_t)bi));
        JitInsSpan sp = _PyJitIR_Span(ir);
        for (uint32_t k = 0; k < sp.n; k++) {
            if (sp.ins[k].op == _PyJIT_OP_own_Close &&
                _PyJitClose_Mode(&sp.ins[k]) == JIT_CLOSE_SAFE_DEALLOC)
            {
                return 1;
            }
        }
    }
    return 0;
}

static _PyJitRef
mj_dom_strip_dup_ref(JitInsSpan sp, _PyJitRef r)
{
    for (int d = 0; d < 8 && r < sp.n; d++) {
        if (sp.ins[r].op == _PyJIT_OP_own_Dup && sp.ins[r].nargs == 1) {
            _PyJitRef a0 = _PyJitSpan_Operands(sp, &sp.ins[r])[0];
            if (a0 < r) {
                r = a0;
                continue;
            }
        }
        break;
    }
    return r;
}

static int
mj_dom_ins_is_direct_leaf(JitInsSpan sp, uint32_t k)
{
    const _PyJitIns *ins = &sp.ins[k];
    if (ins->own == _PyJIT_OWN_UNCOUNTED ||
        ins->op == _PyJIT_OP_core_Const ||
        ins->op == _PyJIT_OP_val_None ||
        (ins->op == _PyJIT_OP_thread_Load &&
         ins->field == _PyJIT_FIELD_Interp_common_consts))
    {
        return 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    for (int ei = 0; ei < info->nensures; ei++) {
        if (info->ensures[ei].subject != _PyJIT_FACT_RESULT) {
            continue;
        }
        uint8_t ef = info->ensures[ei].fact;
        const void *etp = (ef == _PyJIT_FACT_EXACT)
            ? info->ensures[ei].type
            : _PyJit_Facts[ef].type;
        if ((_PyJit_Facts[ef].implies & _PyJIT_FACTS_UNCOUNTED) != 0 ||
            mj_type_is_safe_leaf(etp))
        {
            return 1;
        }
    }
    if (ins->op == _PyJIT_OP_val_FromObject && ins->nargs == 1) {
        _PyJitRef pobj = _PyJitSpan_Operands(sp, ins)[0];
        for (uint32_t i = 0; i < k; i++) {
            const _PyJitIns *ii = &sp.ins[i];
            if (ii->op == _PyJIT_OP_obj_InitField &&
                ii->field == _PyJIT_FIELD_Object_type && ii->nargs == 2)
            {
                const _PyJitRef *ia = _PyJitSpan_Operands(sp, ii);
                if (ia[0] == pobj && ia[1] < i &&
                    sp.ins[ia[1]].op == _PyJIT_OP_core_Const &&
                    mj_type_is_safe_leaf(
                        (const void *)(uintptr_t)sp.ins[ia[1]].imm))
                {
                    return 1;
                }
            }
        }
    }
    return 0;
}

static int
mj_dom_cond_proves_leaf(const _PyJitIR *ir, JitInsSpan sp,
                        _PyJitRef cond, _PyJitRef vref, int depth)
{
    if (depth >= 4 || cond >= sp.n) {
        return 0;
    }
    const _PyJitIns *ci = &sp.ins[cond];
    const _PyJitRef *ca = _PyJitSpan_Operands(sp, ci);
    if (ci->op == _PyJIT_OP_arith_And && ci->nargs == 2) {
        return (ca[0] < cond &&
                mj_dom_cond_proves_leaf(ir, sp, ca[0], vref, depth + 1)) ||
               (ca[1] < cond &&
                mj_dom_cond_proves_leaf(ir, sp, ca[1], vref, depth + 1));
    }
    if (ci->op != _PyJIT_OP_arith_Eq || ci->nargs != 2) {
        return 0;
    }
    for (int side = 0; side < 2; side++) {
        _PyJitRef lr = ca[side];
        _PyJitRef cr = ca[1 - side];
        if (lr >= cond || cr >= cond ||
            sp.ins[cr].op != _PyJIT_OP_core_Const)
        {
            continue;
        }
        int64_t cimm = sp.ins[cr].imm;
        if (lr == vref) {
            PyValueBorrow cv = { (uintptr_t)cimm };
            if (!PyValue_IsObject(cv)) {
                return 1;
            }
        }
        if (cimm == 0 && sp.ins[lr].op == _PyJIT_OP_val_IsObject &&
            sp.ins[lr].nargs == 1 &&
            _PyJitSpan_Operands(sp, &sp.ins[lr])[0] == vref)
        {
            return 1;
        }
        if (sp.ins[lr].op == _PyJIT_OP_obj_LoadField &&
            sp.ins[lr].field == _PyJIT_FIELD_Object_type &&
            sp.ins[lr].nargs >= 1)
        {
            _PyJitRef ob = _PyJitSpan_Operands(sp, &sp.ins[lr])[0];
            _PyJitRef uw = _PyMethodOpt_DomUnwrapAsObj(ir, ob);
            if ((ob == vref || uw == vref) &&
                mj_type_is_safe_leaf((const void *)(uintptr_t)cimm))
            {
                return 1;
            }
        }
    }
    return 0;
}

static int
mj_dom_close_has_live_dup_or_alias(const _PyJitIR *ir, JitInsSpan sp,
                                   uint32_t k, _PyJitRef v,
                                   const uint8_t *ref_leaf,
                                   const uint8_t *rattr,
                                   const int16_t *rslot,
                                   const uint16_t *rgen,
                                   const uint16_t slot_gen[128],
                                   const uint16_t store_gen[64],
                                   const _PyJitRef store_ref[64],
                                   int nstores)
{
    _PyJitRef vroot = mj_dom_strip_dup_ref(sp, v);
    int dup_live = 0;
    for (uint32_t j = v + 1; j < k; j++) {
        const _PyJitIns *ji = &sp.ins[j];
        if (ji->op == _PyJIT_OP_own_Dup && ji->nargs == 1 &&
            mj_dom_strip_dup_ref(sp, _PyJitSpan_Operands(sp, ji)[0]) == vroot)
        {
            dup_live = 1;
            continue;
        }
        if (ji->op == _PyJIT_OP_own_Close ||
            (_PyJit_Ops[ji->op].effects &
             (_PyJIT_EFFECT_runs_python | _PyJIT_EFFECT_releases)) != 0)
        {
            dup_live = 0;
        }
    }
    if (dup_live) {
        return 1;
    }
    if (sp.ins[v].op == _PyJIT_OP_own_Dup && sp.ins[v].nargs == 1) {
        _PyJitRef orig = _PyJitSpan_Operands(sp, &sp.ins[v])[0];
        if (orig >= v) {
            return 0;
        }
        if (ref_leaf[orig] || ref_leaf[vroot] || rattr[orig]) {
            return 1;
        }
        if (rslot[vroot] >= 0 && rgen[vroot] == slot_gen[rslot[vroot]]) {
            return 1;
        }
        for (int si = 0; si < nstores; si++) {
            uint32_t st_k = (uint32_t)store_ref[si];
            if (st_k <= vroot || st_k >= k) {
                continue;
            }
            int dst_sl = -1;
            if (mj_is_cur_frame_slot_store(ir, &sp.ins[st_k], &dst_sl) &&
                dst_sl >= 0 && dst_sl < 128 &&
                store_gen[si] == slot_gen[dst_sl] &&
                sp.ins[st_k].nargs >= 2)
            {
                _PyJitRef sval = _PyJitSpan_Operands(sp, &sp.ins[st_k])[1];
                if (sval != v && mj_dom_strip_dup_ref(sp, sval) == vroot) {
                    return 1;
                }
            }
        }
    }
    return 0;
}

typedef struct {
    uint16_t ref;
    int16_t  home; /* >=0: Frame.slots[home], <0: tpl_slot[-(home+1)] */
    uint16_t gen;
} MJDomLeafLoad;

static inline int
mj_dom_lbit_get(const uint64_t w[2], int idx)
{
    return idx >= 0 && idx < 128 &&
           (w[idx >> 6] & (UINT64_C(1) << (idx & 63))) != 0;
}

static inline void
mj_dom_lbit_set(uint64_t w[2], int idx)
{
    if (idx >= 0 && idx < 128) {
        w[idx >> 6] |= (UINT64_C(1) << (idx & 63));
    }
}

static inline void
mj_dom_lbit_clear(uint64_t w[2], int idx)
{
    if (idx >= 0 && idx < 128) {
        w[idx >> 6] &= ~(UINT64_C(1) << (idx & 63));
    }
}

typedef struct {
    const _PyJitIR *ir;
    JitInsSpan      sp;
    uint64_t        local_mask;
    uint64_t        slot_leaf[2];
    uint64_t        tpl_leaf;
    uint8_t        *ref_leaf;
    uint8_t        *rattr;
    int16_t        *rslot;
    uint16_t       *rgen;
    uint16_t        slot_gen[128];
    uint16_t        tpl_gen[64];
    _PyJitRef       slot_src[128];
    MJDomLeafLoad   loads[64];
    int             nloads;
    uint16_t        store_gen[64];
    _PyJitRef       store_ref[64];
    int             nstores;
    int             any_attr;
} MJDomEpochLeafState;

static void
mj_dom_leaf_kill_slots(MJDomEpochLeafState *ls, int all)
{
    if (all) {
        ls->slot_leaf[0] = ls->slot_leaf[1] = 0;
        for (int s = 0; s < 128; s++) {
            ls->slot_gen[s]++;
            ls->slot_src[s] = _PyJIT_NO_REF;
        }
        return;
    }
    ls->slot_leaf[0] &= ~ls->local_mask;
    for (int s = 0; s < 64; s++) {
        if ((ls->local_mask & (UINT64_C(1) << s)) != 0) {
            ls->slot_gen[s]++;
            ls->slot_src[s] = _PyJIT_NO_REF;
        }
    }
}

static void
mj_dom_leaf_step_store(MJDomEpochLeafState *ls, uint32_t k,
                       const _PyJitIns *ins, int sl)
{
    if (sl < 0) {
        mj_dom_leaf_kill_slots(ls, 1);
        return;
    }
    if (sl >= 128) {
        return;
    }
    ls->slot_gen[sl]++;
    ls->slot_src[sl] = _PyJIT_NO_REF;
    int ok = 0;
    if (ins->nargs >= 2) {
        _PyJitRef val = _PyJitSpan_Operands(ls->sp, ins)[1];
        _PyJitRef vr = mj_dom_strip_dup_ref(ls->sp, val);
        if (val < k) {
            ls->slot_src[sl] = val;
            if (ls->ref_leaf[val] || ls->ref_leaf[vr]) {
                ok = 1;
            }
            else if (ls->nloads < 64) {
                ls->loads[ls->nloads++] = (MJDomLeafLoad){
                    (uint16_t)vr, (int16_t)sl, ls->slot_gen[sl]
                };
            }
        }
    }
    if (ok) {
        mj_dom_lbit_set(ls->slot_leaf, sl);
    }
    else {
        mj_dom_lbit_clear(ls->slot_leaf, sl);
    }
    if (ls->nstores < 64) {
        ls->store_gen[ls->nstores] = ls->slot_gen[sl];
        ls->store_ref[ls->nstores] = (_PyJitRef)k;
        ls->nstores++;
    }
}

static int
mj_dom_ref_is_eval_breaker_check(JitInsSpan sp, _PyJitRef cond)
{
    if (cond >= sp.n) {
        return 0;
    }
    const _PyJitIns *ci = &sp.ins[cond];
    if ((ci->op == _PyJIT_OP_arith_Eq || ci->op == _PyJIT_OP_arith_Ne) &&
        ci->nargs == 2)
    {
        const _PyJitRef *a = _PyJitSpan_Operands(sp, ci);
        for (int side = 0; side < 2; side++) {
            _PyJitRef r = a[side];
            if (r >= cond) {
                continue;
            }
            const _PyJitIns *ri = &sp.ins[r];
            if (ri->op == _PyJIT_OP_thread_Load &&
                ri->field == _PyJIT_FIELD_Thread_eval_breaker)
            {
                return 1;
            }
            if (ri->op == _PyJIT_OP_arith_And && ri->nargs == 2) {
                const _PyJitRef *aa = _PyJitSpan_Operands(sp, ri);
                for (int s2 = 0; s2 < 2; s2++) {
                    if (aa[s2] < r &&
                        sp.ins[aa[s2]].op == _PyJIT_OP_thread_Load &&
                        sp.ins[aa[s2]].field == _PyJIT_FIELD_Thread_eval_breaker)
                    {
                        return 1;
                    }
                }
            }
        }
    }
    return 0;
}

/* Choose the V64/V65/V67-valid downgrade mode when stripping
 * JIT_CLOSE_SAFE_DEALLOC at instruction `k` in block `bid`:
 *   - `must_raise_bi`: MUST be JIT_CLOSE_NODRAIN (V64/V65 forbids draining
 *     closes in must_raise blocks, and MJ_TERM_EXIT_RAISE drains).
 *   - Otherwise, if a local frame.DrainFinalizers, eval_breaker drain fence,
 *     or draining terminator follows `k` with no intervening guard, reentrant
 *     op, or draining close, JIT_CLOSE_NODRAIN preserves any prior pending
 *     drain and is drained locally.
 *   - Otherwise, downgrade to JIT_CLOSE_DRAINING so V67 never observes
 *     drain_pending=1 leaking out to an exit, body-gate, or backedge. */
static JitCloseMode
mj_dom_epoch_close_downgrade_mode(const MJMethod *m, JitBlockId bid,
                                  JitInsSpan sp, uint32_t k,
                                  int must_raise_bi)
{
    if (must_raise_bi) {
        return JIT_CLOSE_NODRAIN;
    }
    for (uint32_t j = k + 1u; j < sp.n; j++) {
        const _PyJitIns *ji = &sp.ins[j];
        if (ji->op == _PyJIT_OP_frame_DrainFinalizers) {
            return JIT_CLOSE_NODRAIN;
        }
        if (ji->op == _PyJIT_OP_core_Guard) {
            if (ji->nargs >= 1 &&
                mj_dom_ref_is_eval_breaker_check(sp, _PyJitSpan_Operands(sp, ji)[0]))
            {
                return JIT_CLOSE_NODRAIN;
            }
            return JIT_CLOSE_DRAINING;
        }
        if (ji->op == _PyJIT_OP_own_Close &&
            _PyJitClose_Mode(ji) == JIT_CLOSE_DRAINING)
        {
            return JIT_CLOSE_DRAINING;
        }
        if (_PyJit_Ops[ji->op].reentry >= _PyJIT_REENTRY_DRAINS) {
            return JIT_CLOSE_DRAINING;
        }
    }
    MJTermKind tk = _PyMethodCfg_TermKind(m, bid);
    if (tk == MJ_TERM_EXIT_RAISE || tk == MJ_TERM_GEN_RETURN) {
        return JIT_CLOSE_NODRAIN;
    }
    if (tk == MJ_TERM_BRANCH) {
        const MJTermBranch *br = _PyMethodCfg_TermBranch(m, bid);
        if (br != NULL && mj_dom_ref_is_eval_breaker_check(sp, br->cond)) {
            return JIT_CLOSE_NODRAIN;
        }
    }
    else if (tk == MJ_TERM_MATERIALIZE) {
        const MJTermMaterialize *mat = _PyMethodCfg_TermMaterialize(m, bid);
        if (mat != NULL && mat->desc != NULL &&
            (mat->desc->flags & (MJ_MAT_F_DRAIN | MJ_MAT_F_RAISE)) != 0)
        {
            return JIT_CLOSE_NODRAIN;
        }
    }
    return JIT_CLOSE_DRAINING;
}

static int
mj_dom_target_must_raise(const MJMethod *m, const uint8_t *must_raise,
                         uint32_t nb, MJTarget t)
{
    if (mj_target_is_exit(t)) {
        const MJExitAction *act = _PyMethodCfg_ExitAction(m, mj_target_exit(t));
        return act != NULL && act->kind == MJ_EXIT_RAISE;
    }
    return t.raw >= 0 && (uint32_t)t.raw < nb && must_raise[t.raw];
}

static uint8_t *
mj_dom_compute_must_raise(MJMethod *m, const MJDomTree *dt)
{
    uint32_t nb = dt->nb;
    uint8_t *must_raise = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    if (must_raise == NULL) {
        return NULL;
    }
    memset(must_raise, 0, (size_t)nb);
    MJRpoIter rit = mj_rpo_iter_init(dt);
    uint32_t bi;
    while (mj_rpo_next(&rit, &bi)) {
        if (_PyMethodCfg_TermKind(m, jit_block_id((int32_t)bi)) ==
            MJ_TERM_EXIT_RAISE)
        {
            must_raise[bi] = 1;
        }
    }
    int changed = 1;
    while (changed) {
        changed = 0;
        MJRpoIter it = mj_rpo_iter_init(dt);
        while (mj_rpo_next(&it, &bi)) {
            if (must_raise[bi]) {
                continue;
            }
            JitBlockId bid = jit_block_id((int32_t)bi);
            MJTermKind tk = _PyMethodCfg_TermKind(m, bid);
            int term_raises = 0;
            if (tk == MJ_TERM_JUMP) {
                term_raises = mj_dom_target_must_raise(
                    m, must_raise, nb, _PyMethodCfg_SuccTarget(m, bid, 0));
            }
            else if (tk == MJ_TERM_BRANCH) {
                term_raises =
                    mj_dom_target_must_raise(
                        m, must_raise, nb, _PyMethodCfg_SuccTarget(m, bid, 0)) &&
                    mj_dom_target_must_raise(
                        m, must_raise, nb, _PyMethodCfg_SuccTarget(m, bid, 1));
            }
            else if (tk == MJ_TERM_CASES) {
                const MJTermCases *cs = _PyMethodCfg_TermCases(m, bid);
                if (cs != NULL && cs->ncases > 0) {
                    int all_raise = 1;
                    for (int ci = 0; ci < cs->ncases; ci++) {
                        if (!mj_dom_target_must_raise(
                                m, must_raise, nb,
                                _PyMethodCfg_SuccTarget(m, bid, ci)))
                        {
                            all_raise = 0;
                            break;
                        }
                    }
                    term_raises = all_raise;
                }
            }
            if (!term_raises) {
                continue;
            }
            uint16_t ng = _PyMethodCfg_NumGuards(m, bid);
            int guards_ok = 1;
            for (uint16_t g = 0; g < ng; g++) {
                if (!mj_dom_target_must_raise(
                        m, must_raise, nb,
                        _PyMethodCfg_GuardTargetEx(m, bid, g)))
                {
                    guards_ok = 0;
                    break;
                }
            }
            if (guards_ok) {
                must_raise[bi] = 1;
                changed = 1;
            }
        }
    }
    return must_raise;
}

static int
mj_dom_leaf_step_ins(MJMethod *m, JitBlockId bid, MJDomEpochLeafState *ls,
                     uint32_t k, int must_raise_bi,
                     JitRewriter **rw_io, int *downgraded)
{
    const _PyJitIns *ins = &ls->sp.ins[k];
    ls->ref_leaf[k] = 0;
    ls->rattr[k] = 0;
    ls->rslot[k] = -1;
    ls->rgen[k] = 0;

    int sl = -1;
    if (mj_is_cur_frame_slot_load(ls->ir, ins, &sl)) {
        if (sl < 0 || sl >= 128) {
            return 0;
        }
        ls->ref_leaf[k] = (uint8_t)mj_dom_lbit_get(ls->slot_leaf, sl);
        ls->rslot[k] = (int16_t)sl;
        ls->rgen[k] = ls->slot_gen[sl];
        if (ls->nloads < 64) {
            ls->loads[ls->nloads++] = (MJDomLeafLoad){
                (uint16_t)k, (int16_t)sl, ls->slot_gen[sl]
            };
        }
        _PyJitRef ssrc = ls->slot_src[sl];
        if (ssrc < k && ls->sp.ins[ssrc].op == _PyJIT_OP_own_Dup &&
            ls->sp.ins[ssrc].nargs == 1)
        {
            _PyJitRef orig = _PyJitSpan_Operands(ls->sp, &ls->sp.ins[ssrc])[0];
            if (orig < ssrc && ls->rattr[orig]) {
                ls->rattr[k] = 1;
                ls->any_attr = 1;
            }
        }
        return 0;
    }
    if (ins->op == _PyJIT_OP_tpl_Load) {
        int tsl = (int)ins->imm;
        if (tsl >= 0 && tsl < 64) {
            ls->ref_leaf[k] = (uint8_t)((ls->tpl_leaf >> tsl) & 1u);
            if (ls->nloads < 64) {
                ls->loads[ls->nloads++] = (MJDomLeafLoad){
                    (uint16_t)k, (int16_t)(-(tsl + 1)), ls->tpl_gen[tsl]
                };
            }
        }
        return 0;
    }
    if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1) {
        _PyJitRef a0 = _PyJitSpan_Operands(ls->sp, ins)[0];
        if (a0 < k) {
            ls->ref_leaf[k] = ls->ref_leaf[a0];
        }
        return 0;
    }
    if (mj_is_cur_frame_slot_store(ls->ir, ins, &sl)) {
        mj_dom_leaf_step_store(ls, k, ins, sl);
        return 0;
    }
    if (ins->op == _PyJIT_OP_tpl_Store) {
        int tsl = (int)ins->imm;
        if (tsl < 0 || tsl >= 64) {
            return 0;
        }
        ls->tpl_gen[tsl]++;
        int ok = 0;
        if (ins->nargs >= 1) {
            _PyJitRef val = _PyJitSpan_Operands(ls->sp, ins)[0];
            _PyJitRef vr = mj_dom_strip_dup_ref(ls->sp, val);
            if (val < k && (ls->ref_leaf[val] || ls->ref_leaf[vr])) {
                ok = 1;
            }
            else if (val < k && ls->nloads < 64) {
                ls->loads[ls->nloads++] = (MJDomLeafLoad){
                    (uint16_t)vr, (int16_t)(-(tsl + 1)), ls->tpl_gen[tsl]
                };
            }
        }
        if (ok) {
            ls->tpl_leaf |= (UINT64_C(1) << tsl);
        }
        else {
            ls->tpl_leaf &= ~(UINT64_C(1) << tsl);
        }
        return 0;
    }
    if (ins->op == _PyJIT_OP_core_Guard && ins->nargs >= 1) {
        _PyJitRef cond = _PyJitSpan_Operands(ls->sp, ins)[0];
        for (int li = 0; li < ls->nloads; li++) {
            int16_t home = ls->loads[li].home;
            uint16_t cg = (home >= 0)
                ? ls->slot_gen[home] : ls->tpl_gen[-(home + 1)];
            if (ls->loads[li].gen != cg) {
                continue;
            }
            _PyJitRef ld = (_PyJitRef)ls->loads[li].ref;
            if (!mj_dom_cond_proves_leaf(ls->ir, ls->sp, cond, ld, 0)) {
                continue;
            }
            ls->ref_leaf[ld] = 1;
            if (home >= 0) {
                mj_dom_lbit_set(ls->slot_leaf, home);
            }
            else {
                ls->tpl_leaf |= (UINT64_C(1) << (-(home + 1)));
            }
        }
        return 0;
    }
    if ((ins->op == _PyJIT_OP_cache_Load &&
         ins->field == _PyJIT_FIELD_AttrEntry_class_value) ||
        (ins->op == _PyJIT_OP_mem_Load64 && ins->nargs == 1 && ins->imm == 0 &&
         _PyJitSpan_Operands(ls->sp, ins)[0] < k &&
         ls->sp.ins[_PyJitSpan_Operands(ls->sp, ins)[0]].op == _PyJIT_OP_cache_Load &&
         ls->sp.ins[_PyJitSpan_Operands(ls->sp, ins)[0]].field ==
             _PyJIT_FIELD_AttrEntry_class_value))
    {
        ls->rattr[k] = 1;
        ls->any_attr = 1;
        return 0;
    }
    if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
        _PyJitRef v = _PyJitSpan_Operands(ls->sp, ins)[0];
        int may_dealloc = _PyJitClose_MayInvokeDealloc(ins);
        if (!may_dealloc) {
            int ok = (v < k) && (ls->ref_leaf[v] || ls->rattr[v] ||
                mj_dom_close_has_live_dup_or_alias(
                    ls->ir, ls->sp, k, v, ls->ref_leaf, ls->rattr, ls->rslot,
                    ls->rgen, ls->slot_gen, ls->store_gen, ls->store_ref,
                    ls->nstores));
            if (!ok) {
                if (*rw_io == NULL) {
                    *rw_io = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
                    if (*rw_io == NULL) {
                        m->failed = 1;
                        return -1;
                    }
                }
                _PyJitRw_SetCloseMode(
                    *rw_io, k,
                    mj_dom_epoch_close_downgrade_mode(
                        m, bid, ls->sp, k, must_raise_bi));
                *downgraded = 1;
                may_dealloc = 1;
            }
        }
        if (may_dealloc) {
            mj_dom_leaf_kill_slots(ls, 0);
            if (ls->any_attr) {
                memset(ls->rattr, 0, (size_t)k);
                ls->any_attr = 0;
            }
        }
        return 0;
    }
    if (mj_dom_ins_is_direct_leaf(ls->sp, k)) {
        ls->ref_leaf[k] = 1;
    }
    int kills_all = (ins->op == _PyJIT_OP_frame_SlotAddr) ||
        (ins->op == _PyJIT_OP_obj_AddressAt &&
         ins->field == _PyJIT_FIELD_Frame_slots) ||
        (_PyJitOp_IsRawMem(ins->op) && _PyJitOp_IsStore(ins->op) &&
         mj_ins_may_write_frame_slots(ls->ir, ins));
    int kills_local = kills_all || mj_ins_may_write_frame_slots(ls->ir, ins) ||
        ((_PyJit_Ops[ins->op].effects &
          (_PyJIT_EFFECT_runs_python | _PyJIT_EFFECT_releases)) != 0);
    if (kills_all) {
        mj_dom_leaf_kill_slots(ls, 1);
    }
    else if (kills_local) {
        mj_dom_leaf_kill_slots(ls, 0);
    }
    if (ls->any_attr &&
        ((_PyMethodOpt_InsHeapEffects(ins) &
          (MJ_HEAP_SHAPES | MJ_HEAP_PYTHON)) != 0 ||
         (_PyJit_Ops[ins->op].effects &
          (_PyJIT_EFFECT_runs_python | _PyJIT_EFFECT_releases)) != 0))
    {
        memset(ls->rattr, 0, (size_t)k);
        ls->any_attr = 0;
    }
    return 0;
}

/* Downgrade any JIT_CLOSE_SAFE_DEALLOC own.Close in block `bid` whose leaf
 * proof cannot be reconstructed without frame-epoch tentative promotion (so
 * verify.c V63 stays satisfied when an epoch check erased an explicit type
 * guard).  Preserves type hints and JIT_CLOSE_NODRAIN. */
static int
mj_dom_strip_block_epoch_safe_dealloc(MJMethod *m, JitBlockId bid,
                                      const MJDomFacts *in_f,
                                      uint64_t local_mask,
                                      int must_raise_bi)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    int has_safe = 0;
    for (uint32_t k = 0; k < sp.n; k++) {
        if (sp.ins[k].op == _PyJIT_OP_own_Close &&
            _PyJitClose_Mode(&sp.ins[k]) == JIT_CLOSE_SAFE_DEALLOC)
        {
            has_safe = 1;
            break;
        }
    }
    if (!has_safe) {
        return 0;
    }

    uint8_t leaf_buf[256], attr_buf[256];
    int16_t rslot_buf[256];
    uint16_t rgen_buf[256];
    MJDomEpochLeafState ls = {
        .ir = ir,
        .sp = sp,
        .local_mask = local_mask,
        .ref_leaf = (sp.n <= 256)
            ? leaf_buf : _PyJitZone_Alloc(&m->zone, (size_t)sp.n),
        .rattr = (sp.n <= 256)
            ? attr_buf : _PyJitZone_Alloc(&m->zone, (size_t)sp.n),
        .rslot = (sp.n <= 256)
            ? rslot_buf : _PyJitZone_Alloc(&m->zone, (size_t)sp.n * sizeof(int16_t)),
        .rgen = (sp.n <= 256)
            ? rgen_buf : _PyJitZone_Alloc(&m->zone, (size_t)sp.n * sizeof(uint16_t)),
    };
    if (ls.ref_leaf == NULL || ls.rattr == NULL ||
        ls.rslot == NULL || ls.rgen == NULL)
    {
        return -1;
    }

    MJBlockSlotMasks masks = _PyMethodCfg_SlotMasks(m, bid);
    ls.slot_leaf[0] = in_f->slot_is_uncounted | in_f->slot_is_int |
                      in_f->slot_is_float | masks.uncounted |
                      masks.ints | masks.floats;
    for (uint8_t i = 0; i < in_f->nobj; i++) {
        int sl = in_f->obj[i].slot;
        if (sl >= 0 && sl < 64 && mj_type_is_safe_leaf(in_f->obj[i].exact_tp)) {
            mj_dom_lbit_set(ls.slot_leaf, sl);
        }
    }
    ls.tpl_leaf = in_f->tpl_is_uncounted | in_f->tpl_is_int |
                  in_f->tpl_is_float;
    for (int s = 0; s < 128; s++) {
        ls.slot_src[s] = _PyJIT_NO_REF;
    }

    JitRewriter *rw = NULL;
    int downgraded = 0;
    for (uint32_t k = 0; k < sp.n; k++) {
        if (mj_dom_leaf_step_ins(m, bid, &ls, k, must_raise_bi,
                                 &rw, &downgraded) < 0)
        {
            return -1;
        }
    }
    if (rw != NULL && (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR)) {
        m->failed = 1;
        return -1;
    }
    return downgraded;
}

static int
mj_dom_recheck_epoch_safe_dealloc(MJMethod *m, MJPassCtx *ctx,
                                  int16_t epoch_slot,
                                  uint64_t slot_rc_mask, int want_fc)
{
    if (epoch_slot < 0) {
        return 0;
    }
    const MJDomTree *dt = _PyMethodAn_Dom(ctx, MJ_AN_DOM_FULL);
    if (dt == NULL) {
        return m->budget.exhausted ? MJ_PASS_BUDGET : -1;
    }
    if (!mj_dom_has_safe_dealloc_close(m, dt)) {
        return 0;
    }
    uint32_t nb = dt->nb;
    MJDomFacts *no_in = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomFacts));
    MJDomFacts *no_out = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomFacts));
    uint8_t *no_comp = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    if (no_in == NULL || no_out == NULL || no_comp == NULL) {
        return -1;
    }
    uint8_t *must_raise = mj_dom_compute_must_raise(m, dt);
    if (must_raise == NULL) {
        return -1;
    }
    MJFcMap fc = {0};
    if (want_fc) {
        mj_dom_collect_fc_edges(m, dt, &fc);
    }
    int nfixed = (m->code != NULL) ? _PyCode_IRFixed(m->code) : MJ_DOM_MAX_SLOTS;
    uint64_t local_mask = (nfixed >= MJ_DOM_MAX_SLOTS) ? ~0ULL
                        : (nfixed <= 0 ? 0ULL : ((1ULL << nfixed) - 1ULL));
    int any_downgraded = 0;
    for (int round = 0; round < 4; round++) {
        int conv = mj_dom_run_cyclic_df(m, dt, no_in, no_out, NULL, NULL,
                                        NULL, NULL, no_comp, 0ULL,
                                        slot_rc_mask, &fc).converged;
        if (!conv) {
            memset(no_in, 0, (size_t)nb * sizeof(MJDomFacts));
        }
        int round_changed = 0;
        MJRpoIter rit = mj_rpo_iter_init(dt);
        uint32_t bi;
        while (mj_rpo_next(&rit, &bi)) {
            int rc = mj_dom_strip_block_epoch_safe_dealloc(
                m, jit_block_id((int32_t)bi), &no_in[bi], local_mask,
                must_raise[bi]);
            if (rc < 0) {
                return -1;
            }
            if (rc > 0) {
                round_changed = 1;
                any_downgraded = 1;
            }
        }
        if (!round_changed) {
            break;
        }
    }
    return any_downgraded;
}

static int
mj_dom_finalize_epochs(MJMethod *m, MJPassCtx *ctx, const MJDomTree *dt,
                       const uint8_t *fc_has_ext, int16_t epoch_slot,
                       int newly_allocated_epoch, uint64_t slot_rc_mask,
                       int want_fc, int *any_changed)
{
    if (newly_allocated_epoch &&
        mj_dom_seed_entry_epochs(m, dt, fc_has_ext, (uint16_t)epoch_slot) < 0)
    {
        return -1;
    }
    if (_PyMethodCfg_SealPending(m) < 0) {
        return -1;
    }
    int stripped = mj_dom_recheck_epoch_safe_dealloc(
        m, ctx, epoch_slot, slot_rc_mask, want_fc);
    if (stripped < 0) {
        return stripped;
    }
    if (stripped > 0) {
        *any_changed = 1;
    }
    return 0;
}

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
    int fin_rc = mj_dom_finalize_epochs(
        m, ctx, dt, fc_has_ext, epoch_slot, newly_allocated_epoch,
        slot_rc_mask, want_fc, &any_changed);
    if (fin_rc < 0) {
        return fin_rc;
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
