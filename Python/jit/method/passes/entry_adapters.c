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

static int
mj_dom_can_emit_init_fact_guards(const MJDomFacts *f,
                                 const MJDomInitSet *init_f)
{
    if (init_f == NULL || init_f->n == 0) {
        return 1;
    }
    for (uint8_t i = 0; i < init_f->n; i++) {
        const MJDomInitFact *it = &init_f->items[i];
        if (it->field >= _PyJIT_FIELD_COUNT ||
            (it->base_field != _PyJIT_FIELD_COUNT &&
             it->base_field >= _PyJIT_FIELD_COUNT))
        {
            return 0;
        }
        if (it->cmp_op != _PyJIT_OP_arith_Eq &&
            it->cmp_op != _PyJIT_OP_arith_Ne &&
            it->cmp_op != _PyJIT_OP_arith_LtU)
        {
            return 0;
        }
        uint16_t first_field = (it->base_field != _PyJIT_FIELD_COUNT)
            ? it->base_field : it->field;
        if (it->slot == -1) {
            uint8_t dom = _PyJit_Fields[first_field].domain;
            if (dom != _PyJIT_DOMAIN_FRAME_HDR && dom != _PyJIT_DOMAIN_THREAD) {
                return 0;
            }
        }
        else if (it->slot >= 0 && it->slot < MJ_DOM_MAX_SLOTS) {
            const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(f, it->slot);
            uint64_t bit = 1ULL << it->slot;
            int has_obj_guard = ((f->slot_is_obj & bit) != 0) ||
                (so != NULL && (so->exact_tp != NULL || so->type_ver != 0 ||
                                so->shape != 0));
            const void *exact_tp = (so != NULL) ? so->exact_tp : NULL;
            if (!has_obj_guard ||
                !_PyJitField_OwnerMatchesType(first_field, exact_tp))
            {
                return 0;
            }
        }
        else {
            return 0;
        }
        if (it->base_field != _PyJIT_FIELD_COUNT &&
            _PyJit_Fields[it->base_field].rep != _PyJIT_REP_PTR)
        {
            return 0;
        }
        uint8_t val_rep = _PyJit_Fields[it->field].rep;
        if (val_rep != _PyJIT_REP_I64 && val_rep != _PyJIT_REP_SIZE &&
            val_rep != _PyJIT_REP_PTR && val_rep != _PyJIT_REP_WORD &&
            val_rep != _PyJIT_REP_BOOL)
        {
            return 0;
        }
    }
    return 1;
}

static int
mj_dom_emit_init_fact_guards(MJBlockEmit *be, const MJDomInitSet *init_f,
                             int32_t bail_bid)
{
    if (init_f == NULL || init_f->n == 0) {
        return 0;
    }
    MJMethod *m = be->m;
    JitBlockId ext_bid = jit_block_id(be->bid);
    for (uint8_t i = 0; i < init_f->n; i++) {
        const MJDomInitFact *it = &init_f->items[i];
        if (_PyJitIR_NIns(_PyMethodCfg_BlockIR(m, ext_bid)) + 16u >= _PyJIT_MAX_INS ||
            _PyMethodCfg_NumGuards(m, ext_bid) + 4u >= MJ_MAX_BLOCK_GUARDS)
        {
            return -1;
        }
        uint16_t first_field = (it->base_field != _PyJIT_FIELD_COUNT)
            ? it->base_field : it->field;
        _PyJitRef base_ref;
        if (it->slot == -1) {
            if (_PyJit_Fields[first_field].domain == _PyJIT_DOMAIN_FRAME_HDR) {
                base_ref = _PyMethodJit_BeFrame(be);
            }
            else {
                base_ref = _PyMethodJit_BeThread(be);
            }
        }
        else {
            _PyJitRef v = _PyMethodJit_BeLoadHome(be, it->slot);
            base_ref = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                                _PyJIT_REP_PTR, v);
        }
        if (it->base_field != _PyJIT_FIELD_COUNT) {
            base_ref = _PyMethodJit_BeLoadFieldCached(
                be, base_ref, jit_field_from_raw(it->base_field),
                _PyJIT_REP_PTR, -1);
            _PyJitRef nz = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, base_ref,
                _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
            if (_PyMethodJit_BeEmitGuard(be, nz, bail_bid) < 0) {
                return -1;
            }
        }
        uint8_t val_rep = _PyJit_Fields[it->field].rep;
        _PyJitRef val = _PyMethodJit_BeLoadFieldCached(
            be, base_ref, jit_field_from_raw(it->field), val_rep, -1);
        if (it->mask != 0) {
            val = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_And, val_rep, val,
                _PyMethodJit_BeConst(be, val_rep, (int64_t)it->mask));
        }
        _PyJitRef ok = _PyMethodJit_BeEmitBinop(
            be, it->cmp_op, _PyJIT_REP_BOOL, val,
            _PyMethodJit_BeConst(be, val_rep, (int64_t)it->uval));
        if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
            return -1;
        }
    }
    return 0;
}

/* Pre-flight check before allocating an external entry guard adapter block:
 * verifies every incoming init-field fact is guardable and that worst-case
 * guard/instruction emission fits within single-block caps so adapter build
 * never emits a fail-closed bounce block (L1) or leaves orphan blocks (L2). */
static int
mj_dom_can_emit_hdr_ext_adapter(const MJMethod *m, const MJDomFacts *f,
                                const MJDomInitSet *init_f)
{
    if (!mj_dom_can_emit_init_fact_guards(f, init_f)) {
        return 0;
    }
    uint32_t est_guards = 0;
    uint32_t est_ins = 8;
    if (f->globals_checked && m->plan.compile_globals != NULL) {
        est_guards += 1;
        est_ins += 6;
    }
    if (f->builtins_checked && m->plan.compile_builtins != NULL) {
        est_guards += 1;
        est_ins += 6;
    }
    if (f->globals_valid_ok && m->plan.globals_cell != NULL) {
        est_guards += 1;
        est_ins += 6;
    }
    if (f->builtins_valid_ok && m->plan.builtins_cell != NULL) {
        est_guards += 1;
        est_ins += 6;
    }
    uint64_t all_slots = f->slot_is_int | f->slot_is_float | f->slot_is_obj |
                         f->slot_is_tagged_index;
    for (uint8_t i = 0; i < f->nobj; i++) {
        if (f->obj[i].slot >= 0 && f->obj[i].slot < MJ_DOM_MAX_SLOTS) {
            all_slots |= (1ULL << f->obj[i].slot);
        }
    }
    uint64_t rem = all_slots;
    while (rem != 0) {
        int sl = __builtin_ctzll(rem);
        rem &= rem - 1ULL;
        uint64_t bit = 1ULL << sl;
        if ((f->slot_is_int | f->slot_is_float | f->slot_is_tagged_index) & bit) {
            est_guards += 1;
            est_ins += 6;
            continue;
        }
        const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(f, sl);
        int need_obj = ((f->slot_is_obj & bit) != 0) ||
                       (so != NULL && (so->exact_tp != NULL ||
                                       so->type_ver != 0 || so->shape != 0));
        if (need_obj) {
            est_guards += 2;
            est_ins += 8;
            if (so != NULL) {
                if (so->exact_tp != NULL) {
                    est_guards += 1;
                    est_ins += 6;
                }
                if (so->type_ver != 0) {
                    est_guards += 1;
                    est_ins += 6;
                }
                if (so->shape != 0) {
                    est_guards += 1;
                    est_ins += 8;
                }
            }
        }
    }
    if (init_f != NULL) {
        for (uint8_t i = 0; i < init_f->n; i++) {
            const MJDomInitFact *it = &init_f->items[i];
            est_guards += (it->base_field != _PyJIT_FIELD_COUNT) ? 2u : 1u;
            est_ins += 16u;
        }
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
        extra_unc &= extra_unc - 1ULL;
        est_guards += 2u;
        est_ins += 16u;
    }
    if (m->plan.epoch_tpl_slot_plus1 != 0) {
        est_ins += 8u;
    }
    return est_guards + 4u < MJ_MAX_BLOCK_GUARDS &&
           est_ins + 32u < _PyJIT_MAX_INS;
}

static int32_t
mj_dom_emit_hdr_ext_adapter(MJMethod *m, uint32_t h_bid, uint32_t entry_w,
                            const MJDomFacts *f, const MJDomInitSet *init_f)
{
    if (entry_w >= m->nwords) {
        return -1;
    }
    /* Never install a fail-closed bounce adapter that unconditionally bails
     * to _PyEval_JitInterpret (L1), and fail before allocating any CFG block
     * when guards cannot fit (L2). */
    if (!mj_dom_can_emit_hdr_ext_adapter(m, f, init_f)) {
        return -1;
    }
    JitBlockId h_id = jit_block_id((int32_t)h_bid);
    JitBlockId interp_bid = _PyMethodCfg_GetInterpretBlock(m, entry_w);
    if (!jit_block_is_valid(interp_bid)) {
        return -1;
    }
    uint32_t seal_vm = _PyMethodCfg_BlockViterMask(m, h_id) |
                       _PyMethodCfg_HeaderOwnViterMask(m, h_id);
    uint32_t seal_lm = _PyMethodCfg_BlockLeaseMask(m, h_id);
    JitBlockId bail_bid = _PyMethodCfg_SealExitForMasks(m, interp_bid,
                                                        seal_vm, seal_lm);
    if (!jit_block_is_valid(bail_bid)) {
        return -1;
    }
    JitBlockId ext_bid = _PyMethodCfg_AddBlockFrom(m, -1, 1, h_id);
    if (!jit_block_is_valid(ext_bid)) {
        return -1;
    }
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, ext_bid.v, entry_w, MJ_FRAME_LIVE, NULL);
    if (_PyMethodOpt_DomEmitFactGuards(&be, f, bail_bid.v) < 0) {
        return -1;
    }
    if (mj_dom_emit_init_fact_guards(&be, init_f, bail_bid.v) < 0) {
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
        if (_PyJitIR_NIns(_PyMethodCfg_BlockIR(m, ext_bid)) + 16u >= _PyJIT_MAX_INS ||
            _PyMethodCfg_NumGuards(m, ext_bid) + 2u >= MJ_MAX_BLOCK_GUARDS)
        {
            return -1;
        }
        if (_PyMethodJit_BeEmitSlotNoObjectCloseGuard(&be, sl, bail_bid.v) < 0) {
            return -1;
        }
    }
    if (m->plan.epoch_tpl_slot_plus1 != 0) {
        mj_dom_emit_save_epoch_be(&be, (uint16_t)(m->plan.epoch_tpl_slot_plus1 - 1u));
    }
    _PyMethodCfg_SetJump(m, ext_bid, h_id);
    return m->failed ? -1 : ext_bid.v;
}


void
mj_dom_collect_fc_edges(MJMethod *m, const MJDomTree *dt,
                        MJFcMap *fc)
{
    memset(fc, 0, sizeof(*fc));
    uint32_t nb = dt->nb;
    uint32_t count = 0;
    int any_cand = 0;
    for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
        uint32_t bi = dt->rpo_order[ri];
        JitBlockId bid = jit_block_id((int32_t)bi);
        int is_cold = _PyMethodCfg_IsCold(m, bid);
        if (!is_cold && _PyMethodCfg_TermKind(m, bid) == MJ_TERM_EXIT_DISPATCH) {
            const MJTermDispatch *disp = _PyMethodCfg_TermDispatch(m, bid);
            if (disp->fast_call && disp->post_kind != MJ_FC_POST_TAIL_T2) {
                count++;
                any_cand = 1;
            }
        }
        if (dt->is_must_ext[bi] && !is_cold &&
            _PyMethodCfg_EntryKind(m, bid) == MJ_ENTRY_EXTERNAL &&
            _PyMethodCfg_EntryWordOfBlock(m, bid) > 0 &&
            !dt->is_jw_hdr[bi] && !dt->is_cold_rejoin[bi]) {
            any_cand = 1;
        }
    }
    if (!any_cand) {
        return;
    }
    if (count > 0) {
        fc->edges = _PyJitZone_Alloc(&m->zone,
                                     (size_t)count * sizeof(MJFcEdge));
        if (fc->edges == NULL) {
            return;
        }
    }
    fc->is_fc_ret = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint8_t *disallowed = _PyJitZone_Alloc(&m->zone, (size_t)nb);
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
        JitBlockId bid = jit_block_id((int32_t)bi);
        uint16_t ng = _PyMethodCfg_NumGuards(m, bid);
        for (uint16_t g = 0; g < ng; g++) {
            int32_t gt = _PyMethodCfg_GuardTarget(m, bid, g).v;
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
             (m->winfo[w].handler == ROP_HANDLER_Jump_Warm &&
              _PyIR_StaticTarget(m->words, w) == (int)w) ||
             m->winfo[w].tuple2_ret_w != UINT32_MAX ||
             m->winfo[w].is_tuple2_const_ret ||
             m->winfo[w].is_tuple2_unpack_ret)) {
            disallowed[eb] = 1;
        }
        prev_is_resume = (_PyIR_HandlerFamily[m->winfo[w].handler] == IR_FAMILY_Resume);
    }
    for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
        uint32_t bi = dt->rpo_order[ri];
        JitBlockId bid = jit_block_id((int32_t)bi);
        int is_cold = _PyMethodCfg_IsCold(m, bid);
        if (!is_cold && _PyMethodCfg_TermKind(m, bid) == MJ_TERM_EXIT_DISPATCH) {
            const MJTermDispatch *disp = _PyMethodCfg_TermDispatch(m, bid);
            if (disp->fast_call && disp->post_kind != MJ_FC_POST_TAIL_T2) {
                uint32_t rw = disp->ret_w;
                if (rw == 0 || rw >= m->nwords || !m->winfo[rw].is_head ||
                    !m->winfo[rw].lowered) {
                    continue;
                }
                int32_t rb = m->winfo[rw].entry_block;
                if (rb < 0 || (uint32_t)rb >= nb) {
                    continue;
                }
                JitBlockId rbid = jit_block_id(rb);
                if (_PyMethodCfg_IsCold(m, rbid) ||
                    _PyMethodCfg_EntryKind(m, rbid) != MJ_ENTRY_EXTERNAL ||
                    _PyMethodCfg_EntryWordOfBlock(m, rbid) != (int32_t)rw ||
                    !dt->is_must_ext[rb] || dt->is_jw_hdr[rb] ||
                    dt->is_cold_rejoin[rb] || disallowed[rb]) {
                    continue;
                }
                fc->edges[fc->nedges++] = (MJFcEdge){ .call_bi = bi, .ret_bi = (uint32_t)rb };
                fc->is_fc_ret[rb] = 1;
                fc->has_fc_ret = 1;
                continue;
            }
        }
        /* Also catch call-return blocks whose hot predecessor was inlined
         * (so the hot path jumps directly to bi, while cold slow-path calls
         * return via winfo[entry_w].entry_block = ext_bi). */
        if (dt->is_must_ext[bi] && !is_cold &&
            _PyMethodCfg_EntryKind(m, bid) == MJ_ENTRY_EXTERNAL &&
            _PyMethodCfg_EntryWordOfBlock(m, bid) > 0 &&
            !dt->is_jw_hdr[bi] && !dt->is_cold_rejoin[bi] && !disallowed[bi])
        {
            for (uint32_t pi = dt->pred_off[bi]; pi < dt->pred_off[bi + 1]; pi++) {
                uint32_t p = dt->pred_edges[pi];
                if (p != dt->root && p < nb &&
                    !_PyMethodCfg_IsCold(m, jit_block_id((int32_t)p))) {
                    fc->is_fc_ret[bi] = 1;
                    fc->has_fc_ret = 1;
                    break;
                }
            }
        }
    }
}

/* Atomically build the cold guard adapter and seal header `u` (and any LICM
 * preheader `target_bid`) ONLY after adapter creation succeeds (L2).
 * On failure, a required Jump.Warm header aborts the compile cleanly via
 * m->failed = 1 so no header is ever left sealed without a valid external
 * entry and no orphan blocks survive into codegen. */
static int
mj_seal_header_with_adapter(MJMethod *m, uint32_t nb, uint32_t u,
                            uint32_t target_bid, uint32_t entry_w,
                            const MJDomFacts *f, const MJDomInitSet *init_f,
                            int is_jw_hdr, const MJFcMap *fc, int is_fc_r,
                            uint8_t *fc_has_ext)
{
    JitBlockId u_id = jit_block_id((int32_t)u);
    JitBlockId target_id = jit_block_id((int32_t)target_bid);
    uint32_t nb_before = _PyMethodCfg_NumBlocks(m);
    int32_t ext_bid = mj_dom_emit_hdr_ext_adapter(
        m, target_bid, entry_w, f, init_f);
    if (ext_bid < 0) {
        if (is_jw_hdr || m->failed || _PyMethodCfg_NumBlocks(m) != nb_before) {
            /* Never leave a Jump.Warm header unenterable or an orphan block
             * behind; fail the specialized compile cleanly. */
            m->failed = 1;
            return 0;
        }
        /* Pre-flight rejected a non-loop fast-call return before allocating
         * any block: seal cleanly without an adapter so external callers fall
         * back to shared_interpret_stub (can_rejoin == 0). */
        int changed = _PyMethodCfg_MarkNoExtEntry(m, u_id);
        if (target_bid != u) {
            changed |= _PyMethodCfg_MarkNoExtEntry(m, target_id);
        }
        return changed;
    }

    (void)_PyMethodCfg_MarkNoExtEntry(m, u_id);
    if (target_bid != u) {
        (void)_PyMethodCfg_MarkNoExtEntry(m, target_id);
    }
    JitBlockId ext_id = jit_block_id(ext_bid);
    (void)_PyMethodCfg_RedirectEntries(m, target_id, ext_id);
    if (target_bid != u) {
        (void)_PyMethodCfg_RedirectEntries(m, u_id, ext_id);
    }
    _PyMethodCfg_SetEntry(m, entry_w, ext_id);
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
                _PyMethodCfg_SetDispatchRet1(
                    m, jit_block_id((int32_t)fc->edges[fi].call_bi), u_id);
            }
        }
    }
    return 1;
}

static int
mj_dom_install_ext_adapter(MJMethod *m, uint32_t nb, uint32_t u,
                           const MJDomTree *dt, const MJDomFacts *in_f,
                           const MJDomInitSet *init_in,
                           const int32_t *licm_ph_of_hdr, uint32_t licm_ph_len,
                           const MJFcMap *fc, int is_fc_r, uint8_t *fc_has_ext)
{
    int32_t ph = (licm_ph_of_hdr != NULL && u < licm_ph_len)
        ? licm_ph_of_hdr[u] : -1;
    /* Resolve owning word via MJEntryKind / winfo[].entry_block rather than
     * py_word != -1 so synthetic blocks installed as external entries (e.g.
     * LICM preheaders with py_word == -1) are sealed or wrapped identically. */
    JitBlockId u_id = jit_block_id((int32_t)u);
    int32_t entry_w = _PyMethodCfg_EntryWordOfBlock(m, u_id);
    int32_t u_pw = _PyMethodCfg_PyWord(m, u_id);
    if (ph >= 0 && u_pw >= 0) {
        entry_w = u_pw;
    }
    else if (entry_w < 0 && u_pw >= 0) {
        entry_w = u_pw;
    }
    if (entry_w < 0) {
        return 0;
    }
    /* A self-loop Jump.Warm word (e.g. `while True: pass`) cannot be wrapped
     * in a guarded adapter because bailing to MJ_EXIT_INTERPRET(entry_w)
     * re-enters the same Jump.Warm and livelocks (V81). */
    if ((uint32_t)entry_w < m->nwords &&
        m->winfo[entry_w].handler == ROP_HANDLER_Jump_Warm &&
        _PyIR_StaticTarget(m->words, (uint32_t)entry_w) == entry_w)
    {
        return 0;
    }
    int32_t cur_eb = m->winfo[entry_w].entry_block;
    if (!(dt->is_jw_hdr[u] || is_fc_r)) {
        return _PyMethodCfg_MarkNoExtEntry(m, u_id);
    }
    if (ph >= 0) {
        /* Never install an external adapter jumping directly to `u` when LICM
         * hoisted invariants into `ph`; only wrap `ph` itself if it is still
         * an active external entry. */
        if (cur_eb != ph ||
            _PyMethodCfg_EntryKind(m, jit_block_id(ph)) == MJ_ENTRY_INTERNAL)
        {
            return _PyMethodCfg_MarkNoExtEntry(m, u_id);
        }
    }
    else if (cur_eb != (int32_t)u) {
        return _PyMethodCfg_MarkNoExtEntry(m, u_id);
    }
    /* When LICM placed a preheader `ph` at winfo[entry_w].entry_block, guard
     * `in_f[ph]` (not `in_f[u]`, which the loop backedge may have weakened)
     * and seal `ph` atomically with adapter creation so external entries can
     * neither bypass the adapter nor observe a sealed unenterable header. */
    uint32_t target_bid = (ph >= 0) ? (uint32_t)ph : u;
    if (target_bid != u && (target_bid >= nb || dt->is_must_ext[target_bid])) {
        return _PyMethodCfg_MarkNoExtEntry(m, u_id);
    }
    return mj_seal_header_with_adapter(
        m, nb, u, target_bid, (uint32_t)entry_w, &in_f[target_bid],
        init_in != NULL ? &init_in[target_bid] : NULL,
        dt->is_jw_hdr[u] != 0, fc, is_fc_r, fc_has_ext);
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
        m->failed = 1;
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
        if (mj_dom_install_ext_adapter(m, nb, u, dt, in_f, init_in,
                                       licm_ph_of_hdr, licm_ph_len,
                                       fc, is_fc_r, fc_has_ext)) {
            added_blocks = 1;
        }
        if (m->failed) {
            return added_blocks;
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
            int p_ok = (p < nb && !_PyMethodCfg_IsCold(m, jit_block_id((int32_t)p))) &&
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
            JitBlockId h_id = jit_block_id((int32_t)h);
            if (licm_ph_of_hdr[h] >= 0 &&
                _PyMethodCfg_RedirectEntries(m, h_id, jit_block_id(licm_ph_of_hdr[h])))
            {
                (void)_PyMethodCfg_MarkNoExtEntry(m, h_id);
                _PyMethodOpt_RedirectColdEdgesTo(m, nb, (int32_t)h, licm_ph_of_hdr[h]);
                added_blocks = 1;
            }
        }
    }
    return added_blocks;
}

#endif  /* _PY_JIT_SUPPORTED */
