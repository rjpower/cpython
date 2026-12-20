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
 * Pass implementations live in sibling pass files (dom.c, licm.c, opt.c,
 * pea.c, rc.c).
 */

#include "Python.h"
#include "pycore_jit_memory.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

#include "opt.h"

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
    {{"foriter_idx",  MJ_PASS_FORITER,
      _PyJIT_PASS_F_MODIFIES_CFG,  MJ_AN_DOM,              0},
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
    if ((requires & MJ_AN_DOM) && !(ctx->valid_an & MJ_AN_DOM)) {
        int flags = MJ_DOM_F_FULL |
            ((requires & MJ_AN_DOM_IDOM) ? MJ_DOM_F_IDOM : 0);
        int built = _PyMethodOpt_DomBuild(m, &ctx->dt, flags);
        if (built < 0) {
            return -1;
        }
        if (built > 0) {
            ctx->valid_an |= MJ_AN_DOM;
            if (ctx->dt.idom[ctx->dt.root] >= 0) {
                ctx->valid_an |= MJ_AN_DOM_IDOM;
            }
        }
    }
    else if ((requires & MJ_AN_DOM_IDOM) &&
             (ctx->valid_an & MJ_AN_DOM) &&
             !(ctx->valid_an & MJ_AN_DOM_IDOM))
    {
        if (_PyMethodOpt_DomComputeIdom(&ctx->dt,
                                        ctx->dt.idom[ctx->dt.root] == -2)) {
            ctx->valid_an |= MJ_AN_DOM_IDOM;
        }
        else {
            /* Fail closed when dominator fixed point did not converge. */
            ctx->dt.idom[ctx->dt.root] = -1;
            ctx->valid_an &= ~(uint16_t)(MJ_AN_DOM | MJ_AN_DOM_IDOM);
        }
    }
    return 0;
}

#if !defined(NDEBUG) || defined(Py_DEBUG)
static inline uint64_t
mj_fp_mix(uint64_t h, uint64_t v)
{
    h ^= v;
    h *= 0x100000001b3ULL;
    return h;
}

/* Rule 49 (V49): CFG fingerprint covering block count, entry blocks, block
 * flags, terminators, succ[], guard_targets[], and MJ_BLOCK_AUX_EDGES. */
static uint64_t
mj_cfg_fingerprint(const MJMethod *m)
{
    uint64_t h = 0xcbf29ce484222325ULL;
    h = mj_fp_mix(h, m->nblocks);
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered) {
            h = mj_fp_mix(h, (uint64_t)(uint32_t)m->winfo[w].entry_block);
        }
    }
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        const MJBlock *b = &m->blocks[bi];
        h = mj_fp_mix(h, ((uint64_t)b->term << 24) |
                         ((uint64_t)b->is_cold << 16) |
                         ((uint64_t)b->no_ext_entry << 8) |
                         (uint64_t)b->nguards);
        int nsucc = _PyMethodOpt_BlockTermNSucc(b);
        for (int si = 0; si < nsucc; si++) {
            h = mj_fp_mix(h, (uint64_t)(uint32_t)b->succ[si]);
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            h = mj_fp_mix(h, (uint64_t)(uint32_t)b->guard_targets[g]);
        }
        int32_t aux[MJ_AUX_COUNT];
        (void)_PyMethodOpt_BlockAuxEdges(b, aux);
        for (int ai = 0; ai < MJ_AUX_COUNT; ai++) {
            h = mj_fp_mix(h, (uint64_t)(uint32_t)aux[ai]);
        }
    }
    return h;
}

/* Rule 49 (V49): verify cached dominator tree matches a fresh DomBuild. */
static void
mj_verify_dom_honesty(MJMethod *m, const MJPassCtx *ctx)
{
    assert(ctx->dt.nb == m->nblocks);
    MJDomTree check_dt;
    int flags = MJ_DOM_F_FULL |
        ((ctx->valid_an & MJ_AN_DOM_IDOM) ? MJ_DOM_F_IDOM : 0);
    int built = _PyMethodOpt_DomBuild(m, &check_dt, flags);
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
    }
}
#endif

int
_PyMethodJit_OptimizeCFG(MJMethod *m)
{
    MJPassCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    uint32_t mask = MJ_PASS_ALL;

    for (size_t i = 0; i < Py_ARRAY_LENGTH(mj_passes); i++) {
        const MJPassDesc *desc = &mj_passes[i];
        if (!_PyJitPassMeta_Enabled(&desc->meta, mask)) {
            continue;
        }
        if (desc->meta.requires != 0) {
            if (mj_pass_ensure_requires(m, &ctx, desc->meta.requires) < 0) {
                return -1;
            }
        }
#if !defined(NDEBUG) || defined(Py_DEBUG)
        uint64_t fp_before = mj_cfg_fingerprint(m);
        uint32_t nb_before = m->nblocks;
#endif
        int rc = desc->run(m, &ctx);
        if (rc < 0) {
            return -1;
        }
#if !defined(NDEBUG) || defined(Py_DEBUG)
        uint64_t fp_after = mj_cfg_fingerprint(m);
        /* V49: a pass returning 0 (unchanged) must not mutate the CFG, and a
         * pass omitting _PyJIT_PASS_F_MODIFIES_CFG must never alter the CFG. */
        assert(rc != 0 || (fp_after == fp_before && m->nblocks == nb_before));
        assert((desc->meta.flags & _PyJIT_PASS_F_MODIFIES_CFG) != 0 ||
               (fp_after == fp_before && m->nblocks == nb_before));
        if (fp_after != fp_before || m->nblocks != nb_before) {
            assert(!(desc->meta.preserves & MJ_AN_DOM));
        }
#endif
        if (rc > 0) {
            ctx.any_changed = 1;
            if (rc & MJ_PASS_CHANGED_CFG) {
                ctx.valid_an = 0;
            }
            else {
                ctx.valid_an &= desc->meta.preserves;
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
        _PyMethodJit_VerifyIR(m, MJ_VERIFY_OPT, NULL);
    }
    /* CFG is already threaded and deduped; codegen only needs a second
     * tpl-liveness pass if mj_prune_dead_tpl_jump_blocks removes a block. */
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
