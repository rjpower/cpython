/*
 * Declarative optimization pass registry and pipeline driver for the Method
 * JIT. _PyMethodJit_OptimizeCFG (called from codegen.c) executes the ordered
 * mj_passes[] table over an MJMethod and returns the optimized CFG/IR.
 *
 * The driver lazily builds and caches MJDomTree / idom[] in MJPassCtx
 * according to each pass's requires/preserves masks, invalidating cached
 * analyses on CFG edits. Under debug builds, CFG fingerprints and fresh
 * dominator checks enforce that passes claiming no CFG change or dominator
 * preservation are honest, and _PyMethodJit_VerifyIR checks every changed IR.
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
    {{"thread_cfg",   0,
      _PyJIT_PASS_F_REQUIRED | _PyJIT_PASS_F_MODIFIES_CFG, 0,          0},
     _PyMethodPass_ThreadCfg},
    {{"fold_tpl",     MJ_PASS_FOLD_TPL,
      _PyJIT_PASS_F_MODIFIES_CFG,                          0,          0},
     _PyMethodPass_FoldTplJumps},
    {{"elide_rc",     MJ_PASS_ELIDE_RC,
      _PyJIT_PASS_F_MODIFIES_CFG,                          0,          0},
     _PyMethodPass_ElideRc},
    {{"stage2_pre",   MJ_PASS_STAGE2,
      _PyJIT_PASS_F_MODIFIES_CFG,                          0,          0},
     mj_pass_stage2_pre},
    {{"dom_opt",      MJ_PASS_DOM_OPT,
      _PyJIT_PASS_F_MODIFIES_CFG,  MJ_AN_DOM,              0},
     _PyMethodPass_DomOpt},
    {{"form_switches", MJ_PASS_SWITCH,
      _PyJIT_PASS_F_MODIFIES_CFG,  MJ_AN_DOM,              0},
     _PyMethodPass_FormSwitches},
    {{"mask_fusion",  MJ_PASS_MASK_FUSION,
      _PyJIT_PASS_F_MODIFIES_CFG,  MJ_AN_DOM,              0},
     _PyMethodPass_MaskFusion},
    {{"foriter_idx",  MJ_PASS_FORITER,
      0,                           MJ_AN_DOM,  MJ_AN_DOM | MJ_AN_DOM_IDOM},
     _PyMethodPass_ForIterIdx},
    {{"pea",          MJ_PASS_PEA,
      _PyJIT_PASS_F_MODIFIES_CFG,  0,                      0},
     _PyMethodPass_Pea},
    {{"lower_tuple",  MJ_PASS_LOWER_TUP,
      _PyJIT_PASS_F_MODIFIES_CFG,                          0,          0},
     _PyMethodPass_LowerTuple},
    {{"stage2_temps", MJ_PASS_STAGE2,
      _PyJIT_PASS_F_MODIFIES_CFG,                          0,          0},
     _PyMethodPass_Stage2Temps},
    {{"fwd_slots",    MJ_PASS_FWD_SLOTS,
      0,                           0,          MJ_AN_DOM | MJ_AN_DOM_IDOM},
     _PyMethodPass_ForwardSlots},
    {{"elide_rc_post", MJ_PASS_ELIDE_RC_POST,
      _PyJIT_PASS_F_MODIFIES_CFG,  0,          0},
     _PyMethodPass_ElideRcPost},
    {{"late_cleanup", MJ_PASS_LATE_CLEANUP,
      _PyJIT_PASS_F_MODIFIES_CFG,  0,          0},
     _PyMethodPass_LateCleanup},
    {{"sink_copies",  MJ_PASS_SINK_COPIES,
      _PyJIT_PASS_F_MODIFIES_CFG,  MJ_AN_DOM,              0},
     _PyMethodPass_SinkTempCopies},
};

static int
mj_pass_ensure_requires(MJMethod *m, MJPassCtx *ctx, uint16_t requires)
{
    if ((requires & (MJ_AN_DOM | MJ_AN_DOM_IDOM)) == 0) {
        return 0;
    }
    int need_dom = (requires & MJ_AN_DOM) && !(ctx->valid_an & MJ_AN_DOM);
    int need_idom = (requires & MJ_AN_DOM_IDOM) &&
                    !(ctx->valid_an & MJ_AN_DOM_IDOM);
    if (!need_dom && !need_idom) {
        return 0;
    }
    int flags = MJ_DOM_F_FULL |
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
        ctx->valid_an |= MJ_AN_DOM;
        if (ctx->dt.idom[ctx->dt.root] >= 0) {
            ctx->valid_an |= MJ_AN_DOM_IDOM;
        }
        else {
            ctx->valid_an &= ~(uint16_t)MJ_AN_DOM_IDOM;
        }
    }
    else {
        ctx->valid_an &= ~(uint16_t)(MJ_AN_DOM | MJ_AN_DOM_IDOM);
    }
    return 0;
}

#if !defined(NDEBUG) || defined(Py_DEBUG)
/* Rule 49 (V49): verify cached dominator tree matches a fresh DomBuild. */
static void
mj_verify_dom_honesty(MJMethod *m, const MJPassCtx *ctx)
{
    assert(ctx->dt.nb == m->nblocks);
    MJDomTree check_dt;
    int flags = MJ_DOM_F_FULL |
        ((ctx->valid_an & MJ_AN_DOM_IDOM) ? MJ_DOM_F_IDOM : 0);
    uint8_t saved_susp = m->budget.suspended;
    m->budget.suspended = 1;
    int built = _PyMethodOpt_DomBuild(m, &check_dt, flags);
    m->budget.suspended = saved_susp;
    if (built < 0) {
        /* Zone OOM inside debug-only self-check */
        assert(0 && "V49: DomBuild OOM during pass-driver dom honesty check");
        return;
    }
    assert(built == 1);
    uint32_t nb = ctx->dt.nb;
    assert(check_dt.nb == nb);
    assert(memcmp(check_dt.reach, ctx->dt.reach, (size_t)nb) == 0);
    assert(memcmp(check_dt.pred_off, ctx->dt.pred_off,
                  (size_t)(nb + 2) * sizeof(uint32_t)) == 0);
    uint32_t nedges = check_dt.pred_off[nb + 1];
    assert(memcmp(check_dt.pred_edges, ctx->dt.pred_edges,
                  (size_t)nedges * sizeof(uint32_t)) == 0);
    if (ctx->valid_an & MJ_AN_DOM_IDOM) {
        assert(check_dt.idom[check_dt.root] >= 0);
        assert(memcmp(check_dt.idom, ctx->dt.idom,
                      (size_t)(nb + 1) * sizeof(int32_t)) == 0);
        assert(memcmp(check_dt.dom_pre, ctx->dt.dom_pre,
                      (size_t)(nb + 1) * sizeof(uint32_t)) == 0);
        assert(memcmp(check_dt.dom_post, ctx->dt.dom_post,
                      (size_t)(nb + 1) * sizeof(uint32_t)) == 0);
    }
}
#endif

/* Select the optional pass bitmask before mj_pass_ensure_requires() so
 * skipped passes never pay for dominator-tree construction.
 *
 * - MJ_EFFORT_FULL:    full optimization pipeline (MJ_PASS_ALL).
 * - MJ_EFFORT_NORMAL:  single-dominator + linear passes (skips PEA,
 *                      Stage2Temps, ElideRcPost's second dom build,
 *                      mask_fusion, and SinkTempCopies/ComputeKnownZero).
 * - MJ_EFFORT_COMPACT: strictly linear O(N) passes with ZERO dominator
 *                      builds (thread_cfg, fold_tpl, elide_rc, lower_tuple,
 *                      fwd_slots, late_cleanup). ElideRcPost is omitted
 *                      here because it constructs MJ_DOM_F_FULL internally
 *                      whenever MJ_AN_DOM is absent. */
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

int
_PyMethodJit_OptimizeCFG(MJMethod *m)
{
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
         * or claiming to preserve MJ_AN_DOM must not mutate the CFG or bump cfg_epoch. */
        assert(rc != 0 || !cfg_mutated);
        assert((desc->meta.flags & _PyJIT_PASS_F_MODIFIES_CFG) != 0 || !cfg_mutated);
        assert(!(desc->meta.preserves & MJ_AN_DOM) || !cfg_mutated);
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
                if (!(desc->meta.preserves & MJ_AN_DOM) &&
                    desc->meta.bit != MJ_PASS_PEA)
                {
                    mj_cfg_bump_epoch(m);
                }
            }
            _PyMethodJit_VerifyIR(m, MJ_VERIFY_PASS, desc->meta.name);
        }
#if !defined(NDEBUG) || defined(Py_DEBUG)
        if (ctx.valid_an & MJ_AN_DOM) {
            mj_verify_dom_honesty(m, &ctx);
        }
#endif
    }

    if (ctx.any_changed) {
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
