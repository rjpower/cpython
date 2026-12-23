/*
 * Declarative optimization pass registry and pipeline driver for the Method
 * JIT. _PyMethodJit_OptimizeCFG (called from codegen.c) executes the ordered
 * mj_passes[] table over an MJMethod and returns the optimized CFG/IR.
 *
 * The driver lazily builds and caches MJDomTree structural state
 * (MJ_AN_DOM_STRUCT), immediate dominators (MJ_AN_DOM_IDOM), and
 * instruction-sensitive write/heap summaries (MJ_AN_DOM_SUMMARY) in MJPassCtx
 * according to each pass's requires/preserves/optional_requires masks. Under
 * debug builds, startup registry validation verifies mj_passes[] across
 * COMPACT/NORMAL/FULL effort masks, CFG fingerprints and fresh dominator
 * checks (V49) enforce both structural and summary preservation honesty, and
 * _PyMethodJit_VerifyIR checks every changed IR.
 * Pass implementations live in sibling pass files (cfg.c, dom.c, dom_opt.c,
 * effects.c, foriter_idx.c, fwd_slots.c, late_cleanup.c, licm.c, mask_fusion.c,
 * pea.c, rc.c, sink_copies.c, switch.c).
 */

#include "Python.h"
#include "pycore_jit_memory.h"
#include "pycore_pystate.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

#include "opt.h"

static_assert((int)MJ_EFFORT_COMPACT == (int)_PyJIT_EFFORT_COMPACT &&
              (int)MJ_EFFORT_NORMAL == (int)_PyJIT_EFFORT_NORMAL &&
              (int)MJ_EFFORT_FULL == (int)_PyJIT_EFFORT_FULL,
              "MJCompileEffort must match _PyJitCompileEffort");

static int
mj_pass_stage2_pre(MJMethod *m, MJPassCtx *ctx)
{
    int has_buf2d = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].buf_get2d_w != UINT32_MAX ||
            m->winfo[w].buf_set2d_w != UINT32_MAX ||
            m->winfo[w].buf_lease_end_w != UINT32_MAX ||
            m->winfo[w].buf_2d_opt)
        {
            has_buf2d = 1;
            break;
        }
    }
    if (!has_buf2d) {
        return MJ_PASS_UNCHANGED;
    }
    return _PyMethodPass_Stage2Temps(m, ctx);
}

static const MJPassDesc mj_passes[] = {
    {{"thread_cfg",    0,
      _PyJIT_PASS_F_REQUIRED | _PyJIT_PASS_F_MODIFIES_CFG,
      0,               0,
      0,               MJ_STAGE_CFG_NORMALIZE},
     _PyMethodPass_ThreadCfg},
    {{"fold_tpl",      MJ_PASS_FOLD_TPL,
      _PyJIT_PASS_F_MODIFIES_CFG,
      0,               0,
      0,               MJ_STAGE_CFG_NORMALIZE},
     _PyMethodPass_FoldTplJumps},
    {{"elide_rc",      MJ_PASS_ELIDE_RC,
      _PyJIT_PASS_F_MODIFIES_CFG,
      0,               0,
      0,               MJ_STAGE_EARLY_OPT},
     _PyMethodPass_ElideRc},
    {{"stage2_pre",    MJ_PASS_STAGE2,
      _PyJIT_PASS_F_MODIFIES_CFG,
      0,               0,
      MJ_AN_DOM_STRUCT, MJ_STAGE_EARLY_OPT},
     mj_pass_stage2_pre},
    {{"dom_opt",       MJ_PASS_DOM_OPT,
      _PyJIT_PASS_F_MODIFIES_CFG,
      MJ_AN_DOM_FULL,  0,
      0,               MJ_STAGE_DOM_LOOP_OPT},
     _PyMethodPass_DomOpt},
    {{"form_switches", MJ_PASS_SWITCH,
      _PyJIT_PASS_F_MODIFIES_CFG,
      MJ_AN_DOM_STRUCT, 0,
      0,               MJ_STAGE_DOM_LOOP_OPT},
     _PyMethodPass_FormSwitches},
    {{"mask_fusion",   MJ_PASS_MASK_FUSION,
      _PyJIT_PASS_F_MODIFIES_CFG,
      MJ_AN_DOM_STRUCT, 0,
      0,               MJ_STAGE_DOM_LOOP_OPT},
     _PyMethodPass_MaskFusion},
    {{"foriter_idx",   MJ_PASS_FORITER,
      0,
      0,               MJ_AN_DOM_STRUCT | MJ_AN_DOM_IDOM,
      MJ_AN_DOM_STRUCT, MJ_STAGE_DOM_LOOP_OPT},
     _PyMethodPass_ForIterIdx},
    {{"pea",           MJ_PASS_PEA,
      _PyJIT_PASS_F_MODIFIES_CFG,
      0,               0,
      0,               MJ_STAGE_SCALAR_LOWER},
     _PyMethodPass_Pea},
    {{"lower_tuple",   MJ_PASS_LOWER_TUP,
      _PyJIT_PASS_F_MODIFIES_CFG,
      0,               0,
      0,               MJ_STAGE_SCALAR_LOWER},
     _PyMethodPass_LowerTuple},
    {{"stage2_temps",  MJ_PASS_STAGE2,
      _PyJIT_PASS_F_MODIFIES_CFG,
      0,               0,
      MJ_AN_DOM_STRUCT, MJ_STAGE_SCALAR_LOWER},
     _PyMethodPass_Stage2Temps},
    {{"fwd_slots",     MJ_PASS_FWD_SLOTS,
      0,
      0,               MJ_AN_DOM_STRUCT | MJ_AN_DOM_IDOM,
      MJ_AN_DOM_STRUCT, MJ_STAGE_LATE_CLEANUP},
     _PyMethodPass_ForwardSlots},
    {{"elide_rc_post", MJ_PASS_ELIDE_RC_POST,
      _PyJIT_PASS_F_MODIFIES_CFG,
      MJ_AN_DOM_FULL,  0,
      0,               MJ_STAGE_LATE_CLEANUP},
     _PyMethodPass_ElideRcPost},
    {{"late_cleanup",  MJ_PASS_LATE_CLEANUP,
      _PyJIT_PASS_F_MODIFIES_CFG,
      0,               0,
      MJ_AN_DOM_STRUCT, MJ_STAGE_LATE_CLEANUP},
     _PyMethodPass_LateCleanup},
    {{"sink_copies",   MJ_PASS_SINK_COPIES,
      _PyJIT_PASS_F_MODIFIES_CFG,
      MJ_AN_DOM_STRUCT, 0,
      0,               MJ_STAGE_LATE_CLEANUP},
     _PyMethodPass_SinkTempCopies},
};

static_assert(offsetof(MJPassDesc, meta) == 0,
              "MJPassDesc must embed _PyJitPassMeta at offset 0");
static_assert(Py_ARRAY_LENGTH(mj_passes) <= 32,
              "mj_passes[] exceeds 32-pass ceiling");

static int
mj_pass_ensure_requires(MJMethod *m, MJPassCtx *ctx, uint16_t requires)
{
    if ((requires & MJ_AN_DOM_ALL) == 0) {
        return 0;
    }
    int need_struct = (requires & MJ_AN_DOM_STRUCT) &&
                      !(ctx->valid_an & MJ_AN_DOM_STRUCT);
    int need_idom = (requires & MJ_AN_DOM_IDOM) &&
                    !(ctx->valid_an & MJ_AN_DOM_IDOM);
    int need_summary = (requires & MJ_AN_DOM_SUMMARY) &&
                       !(ctx->valid_an & MJ_AN_DOM_SUMMARY);
    if (!need_struct && !need_idom && !need_summary) {
        return 0;
    }
    int flags = ((requires & MJ_AN_DOM_SUMMARY) ? MJ_DOM_F_FULL : 0) |
                ((requires & MJ_AN_DOM_IDOM) ? MJ_DOM_F_IDOM : 0);
    const MJDomTree *dt = NULL;
    int built = _PyMethodOpt_DomGetCached(m, flags, &dt);
    if (built == MJ_PASS_BUDGET || m->budget.exhausted) {
        return MJ_PASS_BUDGET;
    }
    if (built < 0) {
        return -1;
    }
    if (built > 0 && dt != NULL) {
        ctx->dt = *dt;
        ctx->valid_an |= MJ_AN_DOM_STRUCT;
        if (ctx->dt.idom[ctx->dt.root] >= 0) {
            ctx->valid_an |= MJ_AN_DOM_IDOM;
        }
        else {
            ctx->valid_an &= ~(uint16_t)MJ_AN_DOM_IDOM;
        }
        if ((flags & MJ_DOM_F_FULL) == MJ_DOM_F_FULL ||
            (m->an_cache.dom_valid && m->an_cache.dom_epoch == m->cfg_epoch &&
             (m->an_cache.dom_flags & MJ_DOM_F_FULL) == MJ_DOM_F_FULL))
        {
            ctx->valid_an |= MJ_AN_DOM_SUMMARY;
        }
        else {
            ctx->valid_an &= ~(uint16_t)MJ_AN_DOM_SUMMARY;
        }
    }
    else {
        ctx->valid_an &= ~(uint16_t)MJ_AN_DOM_ALL;
    }
    return 0;
}

#if !defined(NDEBUG) || defined(Py_DEBUG)
static inline int
mj_slotset_eq(const MJSlotSet *a, const MJSlotSet *b)
{
    return a->lo == b->lo && a->hi == b->hi && a->saturated == b->saturated;
}

/* Rule 49 (V49): verify cached dominator tree matches a fresh DomBuild across
 * every bit claimed valid in ctx->valid_an (structural graph, IDOM/Euler
 * timestamps, and instruction-sensitive block/loop/cold-rejoin summaries). */
static void
mj_verify_dom_honesty(MJMethod *m, const MJPassCtx *ctx)
{
    assert((ctx->valid_an & MJ_AN_DOM_STRUCT) != 0);
    assert(ctx->dt.nb == m->nblocks);
    MJDomTree check_dt;
    int flags = ((ctx->valid_an & MJ_AN_DOM_SUMMARY) ? MJ_DOM_F_FULL : 0) |
                ((ctx->valid_an & MJ_AN_DOM_IDOM) ? MJ_DOM_F_IDOM : 0) |
                ((ctx->dt.loop_hdr != NULL) ? MJ_DOM_F_LOOPS : 0);
    uint8_t saved_susp = m->budget.suspended;
    m->budget.suspended = 1;
    int built = _PyMethodOpt_DomBuild(m, &check_dt, flags);
    m->budget.suspended = saved_susp;
    if (built < 0) {
        /* Zone OOM inside debug-only self-check is resource exhaustion, not
         * a dominator-cache bug; skip the honesty check cleanly. */
        return;
    }
    assert(built == 1);
    uint32_t nb = ctx->dt.nb;
    assert(check_dt.nb == nb);
    assert(check_dt.nrpo == ctx->dt.nrpo);
    assert(memcmp(check_dt.reach, ctx->dt.reach, (size_t)nb) == 0);
    assert(memcmp(check_dt.is_must_ext, ctx->dt.is_must_ext, (size_t)nb) == 0);
    assert(memcmp(check_dt.is_cold_rejoin, ctx->dt.is_cold_rejoin, (size_t)nb) == 0);
    assert(memcmp(check_dt.is_jw_hdr, ctx->dt.is_jw_hdr, (size_t)nb) == 0);
    assert(memcmp(check_dt.rpo_idx, ctx->dt.rpo_idx,
                  (size_t)(nb + 1) * sizeof(int32_t)) == 0);
    assert(memcmp(check_dt.rpo_order, ctx->dt.rpo_order,
                  (size_t)check_dt.nrpo * sizeof(uint32_t)) == 0);
    assert(memcmp(check_dt.pred_off, ctx->dt.pred_off,
                  (size_t)(nb + 2) * sizeof(uint32_t)) == 0);
    uint32_t nedges = check_dt.pred_off[nb + 1];
    assert(memcmp(check_dt.pred_edges, ctx->dt.pred_edges,
                  (size_t)nedges * sizeof(uint32_t)) == 0);
    if (ctx->dt.loop_hdr != NULL) {
        assert(check_dt.loop_hdr != NULL && check_dt.loop_id_of_hdr != NULL);
        assert(check_dt.nloops == ctx->dt.nloops);
        assert(memcmp(check_dt.loop_hdr, ctx->dt.loop_hdr,
                      (size_t)nb * sizeof(int32_t)) == 0);
        assert(memcmp(check_dt.loop_id_of_hdr, ctx->dt.loop_id_of_hdr,
                      (size_t)nb * sizeof(int16_t)) == 0);
    }
    if (ctx->valid_an & MJ_AN_DOM_IDOM) {
        assert(check_dt.idom[check_dt.root] >= 0);
        assert(memcmp(check_dt.idom, ctx->dt.idom,
                      (size_t)(nb + 1) * sizeof(int32_t)) == 0);
        assert(memcmp(check_dt.dom_pre, ctx->dt.dom_pre,
                      (size_t)(nb + 1) * sizeof(uint32_t)) == 0);
        assert(memcmp(check_dt.dom_post, ctx->dt.dom_post,
                      (size_t)(nb + 1) * sizeof(uint32_t)) == 0);
    }
    if (ctx->valid_an & MJ_AN_DOM_SUMMARY) {
        assert((check_dt.blk_writes_slot != NULL) == (ctx->dt.blk_writes_slot != NULL));
        assert((check_dt.blk_may_mutate_heap != NULL) == (ctx->dt.blk_may_mutate_heap != NULL));
        if (ctx->dt.blk_writes_slot != NULL) {
            for (uint32_t bi = 0; bi < nb; bi++) {
                assert(mj_slotset_eq(&check_dt.blk_writes_slot[bi],
                                     &ctx->dt.blk_writes_slot[bi]));
            }
            assert(memcmp(check_dt.blk_may_mutate_heap,
                          ctx->dt.blk_may_mutate_heap, (size_t)nb) == 0);
        }
        assert(check_dt.nloops == ctx->dt.nloops);
        for (uint32_t li = 0; li < check_dt.nloops; li++) {
            assert(mj_slotset_eq(&check_dt.loop_writes_slot[li],
                                 &ctx->dt.loop_writes_slot[li]));
            assert(check_dt.loop_may_mutate_heap[li] ==
                   ctx->dt.loop_may_mutate_heap[li]);
        }
        assert((check_dt.cold_rejoin_safe != NULL) == (ctx->dt.cold_rejoin_safe != NULL));
        if (ctx->dt.cold_rejoin_safe != NULL) {
            assert(check_dt.has_cold_dom_k == ctx->dt.has_cold_dom_k);
            assert(memcmp(check_dt.cold_rejoin_safe,
                          ctx->dt.cold_rejoin_safe, (size_t)nb) == 0);
            assert(memcmp(check_dt.cold_rejoin_dom,
                          ctx->dt.cold_rejoin_dom,
                          (size_t)nb * sizeof(int32_t)) == 0);
            assert(memcmp(check_dt.cold_rejoin_from_out,
                          ctx->dt.cold_rejoin_from_out, (size_t)nb) == 0);
            assert(memcmp(check_dt.cold_rejoin_dom_k,
                          ctx->dt.cold_rejoin_dom_k,
                          (size_t)nb * sizeof(uint16_t)) == 0);
            for (uint32_t bi = 0; bi < nb; bi++) {
                assert(mj_slotset_eq(&check_dt.cold_kill_slots[bi],
                                     &ctx->dt.cold_kill_slots[bi]));
            }
            assert(memcmp(check_dt.cold_kill_heap,
                          ctx->dt.cold_kill_heap, (size_t)nb) == 0);
        }
    }
}

static const _PyJitPassOrderRule mj_order_rules[] = {
    {"thread_cfg",    NULL,            _PyJIT_ORDER_MUST_BE_FIRST},
    {"stage2_pre",    "dom_opt",       _PyJIT_ORDER_BEFORE_IF_BOTH},
    {"dom_opt",       "form_switches", _PyJIT_ORDER_BEFORE_IF_BOTH},
    {"dom_opt",       "mask_fusion",   _PyJIT_ORDER_BEFORE_IF_BOTH},
    {"dom_opt",       "foriter_idx",   _PyJIT_ORDER_BEFORE_IF_BOTH},
    {"pea",           "lower_tuple",   _PyJIT_ORDER_BEFORE_IF_BOTH},
    {"lower_tuple",   "stage2_temps",  _PyJIT_ORDER_BEFORE_IF_BOTH},
    {"stage2_temps",  "fwd_slots",     _PyJIT_ORDER_BEFORE_IF_BOTH},
    {"fwd_slots",     "elide_rc_post", _PyJIT_ORDER_BEFORE_IF_BOTH},
    {"elide_rc_post", "late_cleanup",  _PyJIT_ORDER_BEFORE_IF_BOTH},
    {"late_cleanup",  "sink_copies",   _PyJIT_ORDER_BEFORE_IF_BOTH},
};

static int mj_pass_registry_validated = 0;

static uint32_t mj_select_optimization_passes(const MJMethod *m,
                                              MJCompileEffort effort);

static void
mj_validate_pass_registry_once(void)
{
    if (_Py_atomic_load_int_relaxed(&mj_pass_registry_validated)) {
        return;
    }
    const _PyJitPassRegistrySpec spec = {
        .table = mj_passes,
        .count = Py_ARRAY_LENGTH(mj_passes),
        .stride = sizeof(MJPassDesc),
        .valid_bits = MJ_PASS_ALL,
        .shared_bits = MJ_PASS_STAGE2,
        .known_analyses = MJ_AN_DOM_ALL,
        .buildable_analyses = MJ_AN_DOM_ALL,
        .cfg_invalidated_analyses = MJ_AN_DOM_ALL,
        .max_stage = MJ_STAGE_LATE_CLEANUP,
        .rules = mj_order_rules,
        .nrules = Py_ARRAY_LENGTH(mj_order_rules),
    };
    /* Structural implication checks over every row of mj_passes[]. */
    for (size_t i = 0; i < Py_ARRAY_LENGTH(mj_passes); i++) {
        const _PyJitPassMeta *meta = &mj_passes[i].meta;
        if (meta->requires & MJ_AN_DOM_SUMMARY) {
            assert((meta->requires & MJ_AN_DOM_STRUCT) != 0);
        }
        if (meta->preserves & (MJ_AN_DOM_IDOM | MJ_AN_DOM_SUMMARY)) {
            assert((meta->preserves & MJ_AN_DOM_STRUCT) != 0);
        }
    }
    /* Validate minimal (mask=0) plus COMPACT, NORMAL (with/without loops), and FULL. */
    MJMethod dummy_noloop = {0};
    MJMethod dummy_loop = {.nsites = 1};
    uint32_t compact_mask = mj_select_optimization_passes(&dummy_noloop,
                                                          MJ_EFFORT_COMPACT);
    uint32_t normal_noloop = mj_select_optimization_passes(&dummy_noloop,
                                                           MJ_EFFORT_NORMAL);
    uint32_t normal_loop = mj_select_optimization_passes(&dummy_loop,
                                                         MJ_EFFORT_NORMAL);
    uint32_t full_mask = mj_select_optimization_passes(&dummy_loop,
                                                       MJ_EFFORT_FULL);
    _PyJitPassRegistry_AssertValid(&spec, 0u, MJ_AN_DOM_ALL);
    _PyJitPassRegistry_AssertValid(&spec, compact_mask, MJ_AN_DOM_ALL);
    _PyJitPassRegistry_AssertValid(&spec, normal_noloop, 0u);
    _PyJitPassRegistry_AssertValid(&spec, normal_loop, 0u);
    _PyJitPassRegistry_AssertValid(&spec, full_mask, 0u);
    _Py_atomic_store_int_relaxed(&mj_pass_registry_validated, 1);
}
#else
static inline void
mj_validate_pass_registry_once(void)
{
}
#endif

/* Select the optional pass bitmask before mj_pass_ensure_requires() so
 * skipped passes never pay for dominator-tree construction.
 *
 * - MJ_EFFORT_FULL:    full optimization pipeline (MJ_PASS_ALL).
 * - MJ_EFFORT_NORMAL:  single-dominator + linear passes (skips PEA,
 *                      Stage2Temps, ElideRcPost, mask_fusion, and
 *                      SinkTempCopies/ComputeKnownZero).
 * - MJ_EFFORT_COMPACT: strictly linear O(N) passes with ZERO dominator
 *                      builds (enforced by mj_validate_pass_registry_once:
 *                      no enabled pass may declare MJ_AN_DOM_* in requires). */
static uint32_t
mj_select_optimization_passes(const MJMethod *m, MJCompileEffort effort)
{
    switch (effort) {
        case MJ_EFFORT_COMPACT:
            return MJ_PASS_FOLD_TPL |
                   MJ_PASS_ELIDE_RC |
                   MJ_PASS_LOWER_TUP |
                   MJ_PASS_FWD_SLOTS |
                   MJ_PASS_LATE_CLEANUP;
        case MJ_EFFORT_NORMAL:
            return MJ_PASS_FOLD_TPL |
                   MJ_PASS_ELIDE_RC |
                   MJ_PASS_DOM_OPT |
                   MJ_PASS_SWITCH |
                   ((m->nsites + (uint32_t)m->nviter_loops) > 0
                    ? MJ_PASS_FORITER : 0u) |
                   MJ_PASS_LOWER_TUP |
                   MJ_PASS_FWD_SLOTS |
                   MJ_PASS_LATE_CLEANUP;
        case MJ_EFFORT_FULL:
        default:
            return MJ_PASS_ALL;
    }
}

/* Compact dead core.Const tombstones (from mj_erase_ins / DCE / expansion) and
 * dead pure machine ops in place so downstream passes and regalloc do not scan
 * dead instructions. Preserves CFG, guard snapshots, and close_ips mapping. */
static int
mj_compact_block_ir_inplace(_PyJitZone *zone, MJBlock *b)
{
    _PyJitIR *ir = b->ir;
    if (ir == NULL || ir->nins == 0 || ir->nhomes != 0 || ir->nreleases != 0) {
        return 0;
    }
    uint32_t nins = ir->nins;
    uint32_t uses_s[256];
    uint8_t dead_s[256];
    _PyJitRef map_s[256];
    uint32_t *uses = (nins <= 256u)
        ? uses_s : _PyJitZone_Alloc(zone, (size_t)nins * sizeof(uint32_t));
    uint8_t *dead = (nins <= 256u)
        ? dead_s : _PyJitZone_Alloc(zone, (size_t)nins);
    _PyJitRef *map = (nins <= 256u)
        ? map_s : _PyJitZone_Alloc(zone, (size_t)nins * sizeof(_PyJitRef));
    if (uses == NULL || dead == NULL || map == NULL) {
        return 0;
    }
    memset(uses, 0, (size_t)nins * sizeof(uint32_t));
    memset(dead, 0, (size_t)nins);

    MJTermUseIter tit = mj_term_uses(b);
    _PyJitRef tr;
    while (mj_term_use_next(&tit, &tr)) {
        if (tr < nins) {
            uses[tr]++;
        }
    }
    for (uint32_t k = 0; k < nins; k++) {
        JitUseIter uit;
        JitUse u;
        _PyJitUseIter_Init(&uit, ir, k);
        while (_PyJitUseIter_Next(&uit, &u)) {
            if (u.value < nins) {
                uses[u.value]++;
            }
        }
    }
    uint32_t ndead = 0;
    for (uint32_t k = nins; k-- > 0; ) {
        if (uses[k] != 0) {
            continue;
        }
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->snap != _PyJIT_NO_SNAP || ins->own != _PyJIT_OWN_NONE) {
            continue;
        }
        int removable = (ins->op == _PyJIT_OP_core_Const);
        if (!removable) {
            const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
            removable = (info->lowering == _PyJIT_LOWER_MACHINE &&
                         ins->rep != _PyJIT_REP_NONE &&
                         !_PyJitOp_IsBlockPrelude(ins->op) &&
                         ins->op != _PyJIT_OP_core_Slot &&
                         !_PyJitOp_IsDceRoot(ins->op) &&
                         !_PyJitOp_IsRc(ins->op) &&
                         (info->effects & ~_PyJIT_EFFECT_reads) == 0);
        }
        if (!removable) {
            continue;
        }
        dead[k] = 1;
        ndead++;
        JitUseIter uit;
        JitUse u;
        _PyJitUseIter_Init(&uit, ir, k);
        while (_PyJitUseIter_Next(&uit, &u)) {
            if (u.value < nins && uses[u.value] > 0) {
                uses[u.value]--;
            }
        }
    }
    if (ndead == 0) {
        return 0;
    }

    uint32_t w_ins = 0;
    uint32_t w_op = 0;
    for (uint32_t k = 0; k < nins; k++) {
        if (dead[k]) {
            map[k] = _PyJIT_NO_REF;
            continue;
        }
        _PyJitIns ins = ir->ins[k];
        uint32_t old_args = ins.args;
        ins.args = w_op;
        for (int a = 0; a < ins.nargs; a++) {
            _PyJitRef ref = ir->operands[old_args + (uint32_t)a];
            ir->operands[w_op++] = (ref < nins) ? map[ref] : ref;
        }
        if (ins.keeper < nins) {
            ins.keeper = map[ins.keeper];
        }
        map[k] = (_PyJitRef)w_ins;
        ir->ins[w_ins++] = ins;
    }
    ir->nins = w_ins;
    ir->noperands = w_op;

    _PyJitRef *trefs[MJ_MAX_TERM_REFS];
    int nt = mj_block_term_refs(b, trefs);
    for (int i = 0; i < nt; i++) {
        if (*trefs[i] < nins) {
            *trefs[i] = map[*trefs[i]];
        }
    }
    uint16_t w_ci = 0;
    for (uint16_t i = 0; i < b->nclose_ips; i++) {
        uint16_t old_idx = b->close_ips[i].ins_idx;
        if (old_idx < nins && map[old_idx] != _PyJIT_NO_REF) {
            b->close_ips[w_ci] = b->close_ips[i];
            b->close_ips[w_ci].ins_idx = (uint16_t)map[old_idx];
            w_ci++;
        }
    }
    b->nclose_ips = w_ci;
    return 1;
}

static void
mj_compact_method_dead_ir(MJMethod *m)
{
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        (void)mj_compact_block_ir_inplace(&m->zone, &m->blocks[bi]);
    }
}

int
_PyMethodJit_OptimizeCFG(MJMethod *m)
{
    mj_validate_pass_registry_once();
    MJPassCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    const PyInterpreterState *interp = _PyInterpreterState_GET();
    uint32_t total_loops = m->nsites + (uint32_t)m->nviter_loops;
    MJCompileEffort effort = (m->unit != NULL)
        ? (MJCompileEffort)m->unit->effort
        : (MJCompileEffort)_PyJitPolicy_SelectEffort(
              interp, m->exec, m->nblocks, total_loops);
    uint32_t mask = mj_select_optimization_passes(m, effort);
    if (mj_cfg_sync_regions(m) < 0) {
        return -1;
    }

    for (size_t i = 0; i < Py_ARRAY_LENGTH(mj_passes); i++) {
        if (m->budget.exhausted) {
            return MJ_PASS_BUDGET;
        }
        const MJPassDesc *desc = &mj_passes[i];
        if (!_PyJitPassMeta_Enabled(&desc->meta, mask)) {
            continue;
        }
        if (desc->meta.requires != 0) {
            int req_rc = mj_pass_ensure_requires(m, &ctx, desc->meta.requires);
            if (req_rc < 0) {
                return req_rc;
            }
        }
        if (!mj_work(m, (uint64_t)m->nblocks + 1u)) {
            return MJ_PASS_BUDGET;
        }
#if !defined(NDEBUG) || defined(Py_DEBUG)
        uint64_t fp_before = _PyMethodOpt_CfgFingerprint(m);
        uint32_t nb_before = m->nblocks;
        uint32_t epoch_before = m->cfg_epoch;
        uint16_t valid_before = ctx.valid_an;
#endif
        int rc = desc->run(m, &ctx);
        if (rc == MJ_PASS_BUDGET || m->budget.exhausted) {
            return MJ_PASS_BUDGET;
        }
        if (rc < 0) {
            return -1;
        }
#if !defined(NDEBUG) || defined(Py_DEBUG)
        uint64_t fp_after = _PyMethodOpt_CfgFingerprint(m);
        int cfg_mutated = (fp_after != fp_before || m->nblocks != nb_before ||
                           m->cfg_epoch != epoch_before);
        /* V49: a pass returning 0 (unchanged), omitting _PyJIT_PASS_F_MODIFIES_CFG,
         * or claiming to preserve MJ_AN_DOM_* must not mutate the CFG or bump cfg_epoch. */
        assert(rc != 0 || !cfg_mutated);
        assert((desc->meta.flags & _PyJIT_PASS_F_MODIFIES_CFG) != 0 || !cfg_mutated);
        assert(!(desc->meta.preserves & MJ_AN_DOM_ALL) || !cfg_mutated);
        unsigned changes = JIT_CHANGE_NONE;
        if (rc & MJ_PASS_CHANGED_IR) {
            changes |= JIT_CHANGE_INSNS;
        }
        if ((rc & MJ_PASS_CHANGED_CFG) || cfg_mutated) {
            changes |= JIT_CHANGE_CFG;
        }
        uint16_t still_valid = cfg_mutated
            ? 0u
            : (uint16_t)(valid_before &
                         ((rc == 0) ? MJ_AN_DOM_ALL : desc->meta.preserves));
        _PyJitPass_CheckPreservation(&desc->meta, changes, valid_before, still_valid);
#endif
        if (rc > 0) {
            ctx.any_changed = 1;
            if (m->regions.viter_seal_pending ||
                m->regions.lease_seal_pending)
            {
                if (mj_cfg_seal_pending(m) < 0) {
                    return -1;
                }
                rc |= MJ_PASS_CHANGED_CFG;
            }
            if (rc & MJ_PASS_CHANGED_CFG) {
                ctx.valid_an = 0;
                if (desc->meta.bit != MJ_PASS_PEA) {
                    mj_cfg_bump_epoch(m);
                }
            }
            else {
                ctx.valid_an &= desc->meta.preserves;
                if (!(desc->meta.preserves & MJ_AN_DOM_STRUCT)) {
                    if (desc->meta.bit != MJ_PASS_PEA) {
                        mj_cfg_bump_epoch(m);
                    }
                }
                else if (!(desc->meta.preserves & MJ_AN_DOM_SUMMARY)) {
                    /* Structural CFG/IDOM stayed valid across an IR-only edit,
                     * but instruction-sensitive summaries in an_cache are stale. */
                    m->an_cache.dom_flags &= ~(MJ_DOM_F_SUMMARY | MJ_DOM_F_COLD_REJOINS);
                }
            }
            if ((rc & MJ_PASS_CHANGED_IR) && !(ctx.valid_an & MJ_AN_DOM_SUMMARY) &&
                (desc->meta.bit & (MJ_PASS_DOM_OPT | MJ_PASS_ELIDE_RC |
                                   MJ_PASS_ELIDE_RC_POST | MJ_PASS_PEA |
                                   MJ_PASS_FWD_SLOTS | MJ_PASS_LATE_CLEANUP |
                                   MJ_PASS_SINK_COPIES)) != 0)
            {
                mj_compact_method_dead_ir(m);
            }
            _PyMethodJit_VerifyIR(m, MJ_VERIFY_PASS, desc->meta.name);
        }
#if !defined(NDEBUG) || defined(Py_DEBUG)
        if (ctx.valid_an & MJ_AN_DOM_ALL) {
            mj_verify_dom_honesty(m, &ctx);
        }
#endif
    }

    if (ctx.any_changed) {
        mj_compact_method_dead_ir(m);
        _PyMethodJit_ThreadAndDedupCFG(m);
        if (mj_cfg_seal_pending(m) < 0) {
            return -1;
        }
        mj_cfg_bump_epoch(m);
        _PyMethodJit_VerifyIR(m, MJ_VERIFY_OPT, NULL);
    }
    /* CFG is already threaded and deduped; codegen only needs a second
     * tpl-liveness pass if mj_prune_dead_tpl_jump_blocks removes a block. */
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
