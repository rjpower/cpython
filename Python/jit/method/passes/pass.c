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
#define PYJIT_ALLOW_METHOD_PASS_IMPL 1
#include "pass_impl.h"
#undef PYJIT_ALLOW_METHOD_PASS_IMPL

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
      0,               MJ_AN_DOM_STRUCT | MJ_AN_DOM_IDOM | MJ_AN_DOM_LOOPS,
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
      0,               MJ_AN_DOM_STRUCT | MJ_AN_DOM_IDOM | MJ_AN_DOM_LOOPS,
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

/* ---- Epoch-stamped analysis accessors (MJPassCtx) ---- */

const MJDomTree *
_PyMethodAn_Dom(MJPassCtx *ctx, uint16_t need)
{
    if (ctx == NULL || ctx->m == NULL || (need & MJ_AN_DOM_ALL) == 0) {
        return NULL;
    }
    MJMethod *m = ctx->m;
    if (m->budget.exhausted || m->failed) {
        return NULL;
    }
    const MJDomTree *dt = NULL;
    int built = _PyMethodAn_DomEnsure(m, need, &ctx->valid_an, &dt);
    if (built == MJ_PASS_BUDGET || m->budget.exhausted) {
        ctx->valid_an &= ~(uint16_t)MJ_AN_DOM_ALL;
        return NULL;
    }
    if (built < 0) {
        m->failed = 1;
        ctx->valid_an &= ~(uint16_t)MJ_AN_DOM_ALL;
        return NULL;
    }
    if (built == 0 || dt == NULL) {
        return NULL;
    }
    mj_dom_assert_fresh(dt);
    return dt;
}

const MJDomTree *
_PyMethodAn_DomIfValid(const MJPassCtx *ctx, uint16_t need)
{
    if (ctx == NULL || ctx->m == NULL || (need & MJ_AN_DOM_ALL) == 0) {
        return NULL;
    }
    const MJMethod *m = ctx->m;
    if ((ctx->valid_an & need) != need) {
        return NULL;
    }
    const MJAnalysisCache *ac = m->an_cache;
    if (ac == NULL || !ac->dom_valid || ac->dom_epoch != _PyMethodCfg_Epoch(m)) {
        return NULL;
    }
    mj_dom_assert_fresh(&ac->dt);
    return &ac->dt;
}

const MJCandScan *
_PyMethodAn_CandScan(MJPassCtx *ctx)
{
    assert(ctx != NULL && ctx->m != NULL);
    const MJMethod *m = ctx->m;
    if (ctx->cand_scan_valid && ctx->cand_scan_epoch == _PyMethodCfg_Epoch(m)) {
        return &ctx->cand_scan;
    }
    int hp = 0, ha = 0, ht = 0;
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m) && !(hp && ha && ht); bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (_PyMethodCfg_IsCold(m, bid)) {
            continue;
        }
        MJTermKind tk = _PyMethodCfg_TermKind(m, bid);
        if (!ha && tk == MJ_TERM_CASES &&
            _PyMethodCfg_TermCases(m, bid)->call_op == _PyJIT_OP_obj_AllocTuple)
        {
            ha = 1;
            hp = 1;
        }
        else if (!hp && tk == MJ_TERM_ALLOC_INIT) {
            hp = 1;
        }
        else if (!hp && tk == MJ_TERM_CASES &&
                 _PyMethodCfg_TermCases(m, bid)->call_op == _PyJIT_OP_obj_BuildList)
        {
            hp = 1;
        }
        else if (!hp && (tk == MJ_TERM_BRANCH || tk == MJ_TERM_JUMP)) {
            uint16_t ng = _PyMethodCfg_NumGuards(m, bid);
            if (ng >= 2) {
                for (uint16_t g = 0; g < ng; g++) {
                    int32_t gt = _PyMethodCfg_GuardTarget(m, bid, g).v;
                    if (gt >= 0 && _PyMethodCfg_IsCold(m, jit_block_id(gt)) &&
                        _PyMethodCfg_TermKind(m, jit_block_id(gt)) == MJ_TERM_CASES &&
                        _PyMethodCfg_TermCases(m, jit_block_id(gt))->call_op ==
                            _PyJIT_OP_obj_BuildList)
                    {
                        hp = 1;
                        break;
                    }
                }
            }
        }
        if (!ht) {
            JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, bid));
            for (uint32_t k = 0; k < sp.n; k++) {
                if (sp.ins[k].op == _PyJIT_OP_obj_TupleTrack) {
                    ht = 1;
                    break;
                }
            }
        }
    }
    ctx->cand_scan.has_pea_cand = (uint8_t)hp;
    ctx->cand_scan.has_alloc_tuple = (uint8_t)ha;
    ctx->cand_scan.has_tuple_track = (uint8_t)ht;
    ctx->cand_scan_valid = 1;
    ctx->cand_scan_epoch = _PyMethodCfg_Epoch(m);
    return &ctx->cand_scan;
}

void
_PyMethodAn_InvalidateKnownZero(MJMethod *m)
{
    if (m == NULL || m->an_cache == NULL) {
        return;
    }
    m->an_cache->kz_valid = 0;
}

static const uint64_t (*
mj_an_known_zero_impl(MJMethod *m, uint16_t *valid_an_io,
                      const uint8_t *reachable, uint32_t nb,
                      int32_t w0_entry_block, const MJDomTree *dt_opt,
                      int nfixed, int nslots))[2]
{
    if (m == NULL) {
        return NULL;
    }
    if (m->an_cache == NULL) {
        m->an_cache = _PyJitZone_Alloc(&m->zone, sizeof(MJAnalysisCache));
        if (m->an_cache == NULL) {
            return NULL;
        }
    }
    MJAnalysisCache *ac = m->an_cache;
    uint32_t epoch = _PyMethodCfg_Epoch(m);
    if (ac->kz_valid && ac->kz_in != NULL &&
        ac->kz_epoch == epoch && ac->kz_nb == nb &&
        ac->kz_w0_entry == w0_entry_block &&
        ac->kz_nfixed == nfixed && ac->kz_nslots == nslots)
    {
#if !defined(NDEBUG) || defined(Py_DEBUG)
        /* V49 honesty check: cached known-zero must match a fresh solve. */
        uint8_t saved_susp = m->budget.suspended;
        m->budget.suspended = 1;
        uint64_t (*check_kz)[2] = _PyMethodOpt_ComputeKnownZero(
            m, reachable, nb, w0_entry_block, dt_opt, nfixed, nslots);
        m->budget.suspended = saved_susp;
        if (check_kz != NULL) {
            assert(memcmp(check_kz, ac->kz_in,
                          (size_t)nb * sizeof(uint64_t[2])) == 0);
        }
#endif
        if (valid_an_io != NULL) {
            *valid_an_io |= (uint16_t)MJ_AN_KNOWN_ZERO;
        }
        return (const uint64_t (*)[2])ac->kz_in;
    }

    const MJDomTree *dt = dt_opt;
    if (dt == NULL && !m->budget.exhausted && !m->failed) {
        /* Reuse or lazily cache structural MJDomTree instead of building a
         * throwaway DomBuild inside _PyMethodOpt_ComputeKnownZero. */
        const MJDomTree *cached_dt = NULL;
        int built = _PyMethodAn_DomEnsure(m, MJ_AN_DOM_STRUCT,
                                          valid_an_io, &cached_dt);
        if (built > 0 && cached_dt != NULL) {
            dt = cached_dt;
        }
    }
    uint64_t (*kz)[2] = _PyMethodOpt_ComputeKnownZero(
        m, reachable, nb, w0_entry_block, dt, nfixed, nslots);
    if (kz == NULL) {
        return NULL;
    }
    ac->kz_in = kz;
    ac->kz_nb = nb;
    ac->kz_epoch = epoch;
    ac->kz_w0_entry = w0_entry_block;
    ac->kz_nfixed = nfixed;
    ac->kz_nslots = nslots;
    ac->kz_valid = 1;
    if (valid_an_io != NULL) {
        *valid_an_io |= (uint16_t)MJ_AN_KNOWN_ZERO;
    }
    return (const uint64_t (*)[2])kz;
}

const uint64_t (*
_PyMethodAn_KnownZero(MJPassCtx *ctx, const uint8_t *reachable, uint32_t nb,
                      int32_t w0_entry_block, const MJDomTree *dt_opt,
                      int nfixed, int nslots))[2]
{
    if (ctx == NULL || ctx->m == NULL) {
        return NULL;
    }
    return mj_an_known_zero_impl(ctx->m, &ctx->valid_an, reachable, nb,
                                 w0_entry_block, dt_opt, nfixed, nslots);
}

const uint64_t (*
_PyMethodAn_KnownZeroMethod(MJMethod *m, const uint8_t *reachable, uint32_t nb,
                            int32_t w0_entry_block, int nfixed, int nslots))[2]
{
    return mj_an_known_zero_impl(m, NULL, reachable, nb,
                                 w0_entry_block, NULL, nfixed, nslots);
}

static int
mj_pass_ensure_requires(MJMethod *m, MJPassCtx *ctx, uint16_t requires)
{
    if ((requires & MJ_AN_DOM_ALL) == 0) {
        return 0;
    }
    (void)_PyMethodAn_Dom(ctx, requires);
    if (m->budget.exhausted) {
        return MJ_PASS_BUDGET;
    }
    if (m->failed) {
        return -1;
    }
    return 0;
}

#if !defined(NDEBUG) || defined(Py_DEBUG)
/* Compute a fast IR epoch + ir_dirty fingerprint across all blocks so debug
 * builds catch passes that mutate block IR without reporting MJ_PASS_CHANGED_IR. */
static uint64_t
mj_ir_state_fingerprint(const MJMethod *m)
{
    uint64_t h = 0xcbf29ce484222325ULL;
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        uint64_t v = ((uint64_t)_PyJitIR_Epoch(ir) << 1) |
                     (uint64_t)(_PyMethodCfg_IsIRDirty(m, bid) ? 1u : 0u);
        h ^= v;
        h *= 0x100000001b3ULL;
    }
    return h;
}

/* Rule 49 (V49): verify cached dominator tree matches a fresh DomBuild across
 * every bit claimed valid in ctx->valid_an (structural graph, loops, IDOM/Euler
 * timestamps, and instruction-sensitive block/loop/cold-rejoin summaries). */
static void
mj_verify_dom_honesty(MJMethod *m, const MJPassCtx *ctx)
{
    assert((ctx->valid_an & MJ_AN_DOM_STRUCT) != 0);
    const MJAnalysisCache *ac = m->an_cache;
    assert(ac != NULL && ac->dom_valid && ac->dom_epoch == _PyMethodCfg_Epoch(m));
    const MJDomTree *dt = &ac->dt;
    mj_dom_assert_fresh(dt);
    MJDomTree check_dt;
    int flags = ((ctx->valid_an & MJ_AN_DOM_SUMMARY) ? MJ_DOM_F_FULL : 0) |
                ((ctx->valid_an & MJ_AN_DOM_IDOM) ? MJ_DOM_F_IDOM : 0) |
                (((ctx->valid_an & MJ_AN_DOM_LOOPS) || dt->loop_hdr != NULL)
                 ? MJ_DOM_F_LOOPS : 0);
    /* Avoid mj_dom_build_impl()'s loops-only fast-exit shortcut when checking a
     * cached structural+loops tree whose summaries were invalidated on an
     * acyclic CFG (where dom_flags shrank from MJ_DOM_F_FULL to MJ_DOM_F_LOOPS). */
    if (flags == MJ_DOM_F_LOOPS) {
        flags |= MJ_DOM_F_IDOM;
    }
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
    if (ctx->valid_an & MJ_AN_DOM_LOOPS) {
        assert(check_dt.nloops == dt->nloops);
    }
    uint32_t nb = dt->nb;
    assert(check_dt.nb == nb);
    assert(check_dt.nrpo == dt->nrpo);
    assert(memcmp(check_dt.reach, dt->reach, (size_t)nb) == 0);
    assert(memcmp(check_dt.is_must_ext, dt->is_must_ext, (size_t)nb) == 0);
    assert(memcmp(check_dt.is_cold_rejoin, dt->is_cold_rejoin, (size_t)nb) == 0);
    assert(memcmp(check_dt.is_jw_hdr, dt->is_jw_hdr, (size_t)nb) == 0);
    assert(memcmp(check_dt.rpo_idx, dt->rpo_idx,
                  (size_t)(nb + 1) * sizeof(int32_t)) == 0);
    assert(memcmp(check_dt.rpo_order, dt->rpo_order,
                  (size_t)check_dt.nrpo * sizeof(uint32_t)) == 0);
    assert(memcmp(check_dt.pred_off, dt->pred_off,
                  (size_t)(nb + 2) * sizeof(uint32_t)) == 0);
    uint32_t nedges = check_dt.pred_off[nb + 1];
    assert(memcmp(check_dt.pred_edges, dt->pred_edges,
                  (size_t)nedges * sizeof(uint32_t)) == 0);
    if (dt->loop_hdr != NULL) {
        assert(check_dt.loop_hdr != NULL && check_dt.loop_id_of_hdr != NULL);
        assert(check_dt.nloops == dt->nloops);
        assert(memcmp(check_dt.loop_hdr, dt->loop_hdr,
                      (size_t)nb * sizeof(int32_t)) == 0);
        assert(memcmp(check_dt.loop_id_of_hdr, dt->loop_id_of_hdr,
                      (size_t)nb * sizeof(int16_t)) == 0);
    }
    if (ctx->valid_an & MJ_AN_DOM_IDOM) {
        assert(check_dt.idom[check_dt.root] >= 0);
        assert(memcmp(check_dt.idom, dt->idom,
                      (size_t)(nb + 1) * sizeof(int32_t)) == 0);
        assert(memcmp(check_dt.dom_pre, dt->dom_pre,
                      (size_t)(nb + 1) * sizeof(uint32_t)) == 0);
        assert(memcmp(check_dt.dom_post, dt->dom_post,
                      (size_t)(nb + 1) * sizeof(uint32_t)) == 0);
    }
    if (ctx->valid_an & MJ_AN_DOM_SUMMARY) {
        assert((check_dt.blk_writes_slot != NULL) == (dt->blk_writes_slot != NULL));
        assert((check_dt.blk_may_mutate_heap != NULL) == (dt->blk_may_mutate_heap != NULL));
        if (dt->blk_writes_slot != NULL) {
            for (uint32_t bi = 0; bi < nb; bi++) {
                assert(mj_slotset_eq(&check_dt.blk_writes_slot[bi],
                                     &dt->blk_writes_slot[bi]));
            }
            assert(memcmp(check_dt.blk_may_mutate_heap,
                          dt->blk_may_mutate_heap, (size_t)nb) == 0);
        }
        assert(check_dt.nloops == dt->nloops);
        for (uint32_t li = 0; li < check_dt.nloops; li++) {
            assert(mj_slotset_eq(&check_dt.loop_writes_slot[li],
                                 &dt->loop_writes_slot[li]));
            assert(check_dt.loop_may_mutate_heap[li] ==
                   dt->loop_may_mutate_heap[li]);
        }
        assert((check_dt.cold_rejoin_safe != NULL) == (dt->cold_rejoin_safe != NULL));
        if (dt->cold_rejoin_safe != NULL) {
            assert(check_dt.has_cold_dom_k == dt->has_cold_dom_k);
            assert(memcmp(check_dt.cold_rejoin_safe,
                          dt->cold_rejoin_safe, (size_t)nb) == 0);
            assert(memcmp(check_dt.cold_rejoin_dom,
                          dt->cold_rejoin_dom,
                          (size_t)nb * sizeof(int32_t)) == 0);
            assert(memcmp(check_dt.cold_rejoin_from_out,
                          dt->cold_rejoin_from_out, (size_t)nb) == 0);
            assert(memcmp(check_dt.cold_rejoin_dom_k,
                          dt->cold_rejoin_dom_k,
                          (size_t)nb * sizeof(uint16_t)) == 0);
            for (uint32_t bi = 0; bi < nb; bi++) {
                assert(mj_slotset_eq(&check_dt.cold_kill_slots[bi],
                                     &dt->cold_kill_slots[bi]));
            }
            assert(memcmp(check_dt.cold_kill_heap,
                          dt->cold_kill_heap, (size_t)nb) == 0);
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
        if (meta->requires & (MJ_AN_DOM_SUMMARY | MJ_AN_DOM_LOOPS | MJ_AN_DOM_IDOM)) {
            assert((meta->requires & MJ_AN_DOM_STRUCT) != 0);
        }
        if (meta->preserves & (MJ_AN_DOM_IDOM | MJ_AN_DOM_SUMMARY | MJ_AN_DOM_LOOPS)) {
            assert((meta->preserves & MJ_AN_DOM_STRUCT) != 0);
        }
    }
    /* Validate minimal (baseline), COMPACT, NORMAL (with/without loops), and FULL. */
    MJMethod dummy_noloop = {0};
    MJMethod dummy_loop = {.plan = {.nsites = 1}};
    MJCompileProfile baseline_prof = _PyMethodJit_CompileProfileFor(
        &dummy_noloop, MJ_TIER_BASELINE, MJ_EFFORT_COMPACT);
    MJCompileProfile compact_prof = _PyMethodJit_CompileProfileFor(
        &dummy_noloop, MJ_TIER_OPT, MJ_EFFORT_COMPACT);
    MJCompileProfile normal_noloop = _PyMethodJit_CompileProfileFor(
        &dummy_noloop, MJ_TIER_OPT, MJ_EFFORT_NORMAL);
    MJCompileProfile normal_loop = _PyMethodJit_CompileProfileFor(
        &dummy_loop, MJ_TIER_OPT, MJ_EFFORT_NORMAL);
    MJCompileProfile full_prof = _PyMethodJit_CompileProfileFor(
        &dummy_loop, MJ_TIER_OPT, MJ_EFFORT_FULL);
    assert(!baseline_prof.run_opt_cfg && baseline_prof.pass_mask == 0u &&
           !baseline_prof.enable_snap && !baseline_prof.enable_carries &&
           !baseline_prof.enable_pinned && !baseline_prof.enable_known_zero);
    assert(compact_prof.run_opt_cfg &&
           (compact_prof.pass_mask & MJ_PASS_FWD_SLOTS) == 0u &&
           !compact_prof.enable_snap && !compact_prof.enable_carries &&
           !compact_prof.enable_pinned && !compact_prof.enable_known_zero);
    _PyJitPassRegistry_AssertValid(&spec, 0u, MJ_AN_DOM_ALL);
    _PyJitPassRegistry_AssertValid(&spec, compact_prof.pass_mask, MJ_AN_DOM_ALL);
    _PyJitPassRegistry_AssertValid(&spec, normal_noloop.pass_mask, 0u);
    _PyJitPassRegistry_AssertValid(&spec, normal_loop.pass_mask, 0u);
    _PyJitPassRegistry_AssertValid(&spec, full_prof.pass_mask, 0u);
    _Py_atomic_store_int_relaxed(&mj_pass_registry_validated, 1);
}
#else
static inline void
mj_validate_pass_registry_once(void)
{
}
#endif

/* Unified compilation profile derived from (tier, effort) so passes/pass.c,
 * snap.c, and codegen.c never disagree on enabled passes or backend analyses.
 *
 * - MJ_TIER_BASELINE:  no CFG opt passes; no snap/carries/pinned/known_zero.
 * - MJ_EFFORT_COMPACT: strictly linear O(N) passes with ZERO dominator builds,
 *                      skipping ForwardSlots, KnownZero, SnapPlan, EdgeCarries,
 *                      PinnedBudget, and CarryValidate.
 * - MJ_EFFORT_NORMAL:  single-dominator + linear passes with full codegen.
 * - MJ_EFFORT_FULL:    full optimization pipeline (MJ_PASS_ALL) + full codegen. */
MJCompileProfile
_PyMethodJit_CompileProfileFor(const MJMethod *m, uint8_t tier,
                               MJCompileEffort effort)
{
    if (tier == MJ_TIER_BASELINE) {
        return (MJCompileProfile){0};
    }
    switch (effort) {
        case MJ_EFFORT_COMPACT:
            return (MJCompileProfile){
                .pass_mask = MJ_PASS_FOLD_TPL |
                             MJ_PASS_ELIDE_RC |
                             MJ_PASS_LOWER_TUP |
                             MJ_PASS_LATE_CLEANUP,
                .run_opt_cfg = 1,
                .enable_snap = 0,
                .enable_carries = 0,
                .enable_pinned = 0,
                .enable_known_zero = 0,
            };
        case MJ_EFFORT_NORMAL: {
            uint32_t total_loops = (m != NULL)
                ? (m->plan.nsites + (uint32_t)m->regions.nviter_loops) : 0u;
            return (MJCompileProfile){
                .pass_mask = MJ_PASS_FOLD_TPL |
                             MJ_PASS_ELIDE_RC |
                             MJ_PASS_DOM_OPT |
                             MJ_PASS_SWITCH |
                             (total_loops > 0 ? MJ_PASS_FORITER : 0u) |
                             MJ_PASS_LOWER_TUP |
                             MJ_PASS_FWD_SLOTS |
                             MJ_PASS_LATE_CLEANUP,
                .run_opt_cfg = 1,
                .enable_snap = 1,
                .enable_carries = 1,
                .enable_pinned = 1,
                .enable_known_zero = 1,
            };
        }
        case MJ_EFFORT_FULL:
        default:
            return (MJCompileProfile){
                .pass_mask = MJ_PASS_ALL,
                .run_opt_cfg = 1,
                .enable_snap = 1,
                .enable_carries = 1,
                .enable_pinned = 1,
                .enable_known_zero = 1,
            };
    }
}

MJCompileProfile
_PyMethodJit_CompileProfile(const MJMethod *m)
{
    if (m == NULL) {
        return (MJCompileProfile){0};
    }
    if (m->tier == MJ_TIER_BASELINE) {
        return _PyMethodJit_CompileProfileFor(m, MJ_TIER_BASELINE,
                                              MJ_EFFORT_COMPACT);
    }
    MJCompileEffort effort;
    if (m->unit != NULL) {
        effort = (MJCompileEffort)m->unit->effort;
    }
    else {
        const PyInterpreterState *interp = _PyInterpreterState_GET();
        uint32_t total_loops = m->plan.nsites + (uint32_t)m->regions.nviter_loops;
        effort = (MJCompileEffort)_PyJitPolicy_SelectEffort(
            interp, m->exec, _PyMethodCfg_NumBlocks(m), total_loops);
    }
    return _PyMethodJit_CompileProfileFor(m, m->tier, effort);
}

static void
mj_compact_method_dead_ir(MJMethod *m)
{
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (!_PyMethodCfg_IsIRDirty(m, bid)) {
            continue;
        }
        (void)_PyMethodCfg_CompactBlockIR(m, bid);
    }
}

int
_PyMethodJit_OptimizeCFG(MJMethod *m)
{
    mj_validate_pass_registry_once();
    MJPassCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.m = m;
    MJCompileProfile prof = _PyMethodJit_CompileProfile(m);
    uint32_t mask = prof.pass_mask;
    if (_PyMethodCfg_SyncRegions(m) < 0) {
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
        if (!mj_work(m, (uint64_t)_PyMethodCfg_NumBlocks(m) + 1u)) {
            return MJ_PASS_BUDGET;
        }
        uint32_t epoch_before = _PyMethodCfg_Epoch(m);
#if !defined(NDEBUG) || defined(Py_DEBUG)
        uint64_t fp_before = _PyMethodOpt_CfgFingerprint(m);
        uint64_t ir_fp_before = mj_ir_state_fingerprint(m);
        uint32_t nb_before = _PyMethodCfg_NumBlocks(m);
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
        uint64_t ir_fp_after = mj_ir_state_fingerprint(m);
        int cfg_mutated = (fp_after != fp_before || _PyMethodCfg_NumBlocks(m) != nb_before ||
                           _PyMethodCfg_Epoch(m) != epoch_before);
        int ir_mutated = (ir_fp_after != ir_fp_before);
        /* V49: verify pass honesty against observed CFG and IR epoch deltas. */
        assert(rc != 0 || (!cfg_mutated && !ir_mutated));
        assert((desc->meta.flags & _PyJIT_PASS_F_MODIFIES_CFG) != 0 || !cfg_mutated);
        assert((rc & MJ_PASS_CHANGED_CFG) != 0 || !cfg_mutated);
        assert(!(desc->meta.preserves & MJ_AN_DOM_ALL) || !cfg_mutated);
        unsigned changes = JIT_CHANGE_NONE;
        if ((rc & MJ_PASS_CHANGED_IR) || ir_mutated) {
            changes |= JIT_CHANGE_INSNS;
        }
        if ((rc & MJ_PASS_CHANGED_CFG) || cfg_mutated) {
            changes |= JIT_CHANGE_CFG;
        }
        uint16_t still_valid;
        if (cfg_mutated) {
            still_valid = 0u;
        }
        else if (changes != JIT_CHANGE_NONE) {
            still_valid = (uint16_t)(valid_before &
                                     (MJ_AN_DOM_STRUCT | MJ_AN_DOM_IDOM | MJ_AN_DOM_LOOPS));
        }
        else {
            still_valid = valid_before;
        }
        _PyJitPass_CheckPreservation(&desc->meta, changes, valid_before, still_valid);
#endif
        if (rc > 0) {
            ctx.any_changed = 1;
            ctx.valid_an &= ~(uint16_t)MJ_AN_KNOWN_ZERO;
            _PyMethodAn_InvalidateKnownZero(m);
            if (_PyMethodCfg_HasPendingSeals(m)) {
                if (_PyMethodCfg_SealPending(m) < 0) {
                    return -1;
                }
                rc |= MJ_PASS_CHANGED_CFG;
            }
            if (rc & MJ_PASS_CHANGED_CFG) {
                ctx.valid_an &= ~(uint16_t)MJ_AN_DOM_ALL;
                if (_PyMethodCfg_Epoch(m) == epoch_before) {
                    _PyMethodCfg_BumpEpoch(m);
                }
                /* A pass may rebuild MJAnalysisCache mid-pass at a newer
                 * cfg_epoch (e.g., DomOpt after LICM) and then edit block IR
                 * without changing CFG again. Drop instruction-sensitive
                 * summaries so subsequent passes cannot inherit stale
                 * blk_writes_slot / loop_writes_slot on a structural cache hit. */
                _PyMethodAn_InvalidateDomSummaries(m);
            }
            else {
                /* IR-only edit (no CFG mutation): structural CFG, loop headers,
                 * and immediate dominators remain valid (enforced by V49
                 * mj_verify_dom_honesty), while instruction-sensitive summaries
                 * become stale unless explicitly preserved. */
                uint16_t ir_preserves = (uint16_t)(desc->meta.preserves |
                                                   MJ_AN_DOM_STRUCT |
                                                   MJ_AN_DOM_IDOM |
                                                   MJ_AN_DOM_LOOPS);
                ctx.valid_an &= ir_preserves;
                if (!(ir_preserves & MJ_AN_DOM_SUMMARY)) {
                    _PyMethodAn_InvalidateDomSummaries(m);
                }
            }
            if ((rc & MJ_PASS_CHANGED_IR) && !(ctx.valid_an & MJ_AN_DOM_SUMMARY)) {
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
        if (_PyMethodCfg_SealPending(m) < 0) {
            return -1;
        }
        _PyMethodCfg_BumpEpoch(m);
        _PyMethodJit_VerifyIR(m, MJ_VERIFY_OPT, NULL);
    }
    /* CFG is already threaded and deduped; codegen only needs a second
     * tpl-liveness pass if mj_prune_dead_tpl_jump_blocks removes a block. */
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
