/* Declarative optimization pass registry and pipeline driver for the method JIT
 * (Python/jit/method/passes/pass.c). */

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
        return 0;
    }
    return _PyMethodPass_Stage2Temps(m, ctx);
}

static const MJPassDesc mj_passes[] = {
    {{"thread_cfg",   0,                 _PyJIT_PASS_F_REQUIRED, 0,          0},
     _PyMethodPass_ThreadCfg},
    {{"fold_tpl",     MJ_PASS_FOLD_TPL,  0,                      0,          0},
     _PyMethodPass_FoldTplJumps},
    {{"elide_rc",     MJ_PASS_ELIDE_RC,  0,                      0,          0},
     _PyMethodPass_ElideRc},
    {{"stage2_pre",   MJ_PASS_STAGE2,    0,                      0,          0},
     mj_pass_stage2_pre},
    {{"dom_opt",      MJ_PASS_DOM_OPT,   0,                      0,
      MJ_AN_DOM | MJ_AN_DOM_IDOM},
     _PyMethodPass_DomOpt},
    {{"foriter_idx",  MJ_PASS_FORITER,   0,                      0,
      MJ_AN_DOM | MJ_AN_DOM_IDOM},
     _PyMethodPass_ForIterIdx},
    {{"pea",          MJ_PASS_PEA,       0,
      MJ_AN_DOM | MJ_AN_DOM_IDOM, 0},
     _PyMethodPass_Pea},
    {{"lower_tuple",  MJ_PASS_LOWER_TUP, 0,                      0,          0},
     _PyMethodPass_LowerTuple},
    {{"stage2_temps", MJ_PASS_STAGE2,    0,                      0,          0},
     _PyMethodPass_Stage2Temps},
    {{"fwd_slots",    MJ_PASS_FWD_SLOTS, 0,                      0,          0},
     _PyMethodPass_ForwardSlots},
};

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
        int rc = desc->run(m, &ctx);
        if (rc < 0) {
            return -1;
        }
        if (rc > 0) {
            ctx.any_changed = 1;
            ctx.valid_an &= desc->meta.preserves;
            _PyMethodJit_VerifyIR(m, desc->meta.name);
        }
        assert(!(ctx.valid_an & MJ_AN_DOM) || ctx.dt.nb == m->nblocks);
    }

    if (ctx.any_changed) {
        _PyMethodJit_ThreadAndDedupCFG(m);
        _PyMethodJit_VerifyIR(m, "opt");
    }
    /* CFG is already threaded and deduped; codegen only needs a second
     * tpl-liveness pass if mj_prune_dead_tpl_jump_blocks removes a block. */
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
