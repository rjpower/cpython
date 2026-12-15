/* Single-owner cross-tier optimization policy (jit_policy.h):
 *   - Register-IR lowering tier (fast 1-pass vs full optimization)
 *   - Method-JIT eligibility, warmup, Tier-1/Tier-2 promotion, budget scaling
 *   - Cross-tier Trace-JIT root admission gate
 */

#include "Python.h"
#include "pycore_interp.h"          // PyInterpreterState
#include "pycore_jit.h"
#include "pycore_jit_config.h"
#include "pycore_rop_metadata.h"    // ROP_HANDLER_Jump_Warm, ROP_HANDLER_Jump_Poll
#include "jit_policy.h"

#include <limits.h>
#include <string.h>

static inline int
is_importing(const PyInterpreterState *interp)
{
    return interp != NULL && interp->imports.find_and_load.import_level > 0;
}

/* Frozen importlib bootstrap modules run import plumbing during startup and
 * rarely dominate steady-state user workloads; under default jit=on we skip
 * JIT-compiling them so cold startup avoids ~30 Tier-2 compiles & W^X page
 * faults. Under jit=always (test mode) they compile normally. */
static int
is_frozen_importlib(const PyCodeObject *co)
{
    if (co == NULL || co->co_filename == NULL || !PyUnicode_Check(co->co_filename)) {
        return 0;
    }
    if (!PyUnicode_IS_ASCII(co->co_filename)) {
        return 0;
    }
    Py_ssize_t len = PyUnicode_GET_LENGTH(co->co_filename);
    static const char prefix[] = "<frozen importlib.";
    const Py_ssize_t plen = (Py_ssize_t)(sizeof(prefix) - 1);
    if (len < plen) {
        return 0;
    }
    return memcmp(PyUnicode_1BYTE_DATA(co->co_filename), prefix, (size_t)plen) == 0;
}

_PyJitLowerMode
_PyJitPolicy_LowerMode(const PyInterpreterState *interp, const PyCodeObject *co)
{
    if (co == NULL) {
        return _PyJIT_LOWER_OPT;
    }
    if (interp != NULL) {
        const _PyJitConfig *cfg = &interp->ceval.jit_config;
        /* Keep full lowering when dumping RegCFG or under -X jit=always. */
        if (cfg->regcfg_dump || cfg->jit == _PyJIT_ALWAYS) {
            return _PyJIT_LOWER_OPT;
        }
    }
    /* Non-CO_OPTIMIZED code objects (<module> and <class> bodies) execute once
     * ~99.6% of the time and account for >60% of lowered bytecode on import.
     * Use fast 1-pass lowering (skipping optimization passes & 2nd compact). */
    if ((co->co_flags & CO_OPTIMIZED) == 0) {
        return _PyJIT_LOWER_FAST;
    }
    return _PyJIT_LOWER_OPT;
}

int
_PyJit_UseFastLowering(const PyInterpreterState *interp, const PyCodeObject *co)
{
    return _PyJitPolicy_LowerMode(interp, co) == _PyJIT_LOWER_FAST;
}

#ifdef _PY_JIT_SUPPORTED

int
_PyJitPolicy_CompilesLeft(const _PyCodeExec *exec)
{
    return exec->jit_compiles < _PyJIT_MAX_COMPILES + exec->jit_miss_recompiles;
}

void
_PyJitPolicy_UpdateWarmup(PyInterpreterState *interp)
{
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    uint64_t live_hot = interp->ceval.jit_live_hot_bytes;
    uint64_t live_cold = interp->ceval.jit_live_cold_bytes;
    if (live_hot > cfg->jit_code_budget ||
        (cfg->jit_code_budget != UINT64_MAX && live_cold > _PyJIT_COLD_BUDGET))
    {
        interp->ceval.jit_warmup = Py_MAX(cfg->jit_warmup_base,
                                          cfg->jit_warmup_over);
    }
    else {
        interp->ceval.jit_warmup = cfg->jit_warmup_base;
    }
}

static int
tier1_active(const PyInterpreterState *interp)
{
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    if (cfg->jit != _PyJIT_ON || cfg->jit_tier1_warmup == 0) {
        return 0;
    }
    if (!cfg->jit_tier1_explicit) {
        if (interp->ceval.jit_warmup != _PyJIT_WARMUP ||
            cfg->trace_mode >= _PyTRACE_ALWAYS)
        {
            return 0;
        }
    }
    return cfg->jit_tier1_warmup <= interp->ceval.jit_warmup;
}

static int
can_compile_tier1(const PyInterpreterState *interp, const PyCodeObject *co,
                  const _PyCodeExec *exec)
{
    if (!tier1_active(interp) || exec->nwords > _PyJIT_TIER1_MAX_WORDS) {
        return 0;
    }
    if (is_importing(interp)) {
        return 0;
    }
    if (co != NULL && ((co->co_flags & CO_OPTIMIZED) == 0 || is_frozen_importlib(co))) {
        return 0;
    }
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    if (interp->ceval.jit_live_tier1_hot_bytes >= cfg->jit_tier1_code_budget) {
        return 0;
    }
    if (cfg->jit_code_budget != UINT64_MAX) {
        uint64_t hot_soft = cfg->jit_code_budget - (cfg->jit_code_budget >> 3);
        if (interp->ceval.jit_live_hot_bytes >= hot_soft ||
            interp->ceval.jit_live_cold_bytes > _PyJIT_COLD_BUDGET)
        {
            return 0;
        }
    }
    return 1;
}

/* Size & L2i-pressure warmup scaling for default jit=on mode:
 * Wide ORM/CLI codebases (e.g. sqlalchemy_declarative, argparse) execute
 * hundreds of medium/large loop-free functions ~1000-3000 times, which at flat
 * 1024 warmup compiles >1 MiB of hot code (35x L1i) and burns compile time
 * while hurting IPC.  Small functions (<= 64 words) and looping functions
 * always compile immediately at base warmup; large loop-free functions and
 * loop-free code under elevated live hot-code pressure require proportionally
 * higher heat before committing a Tier-2 unit (and loop-free Tier-1 units
 * defer Tier-2 promotion under the same pressure). */
#define _PyJIT_LOOPFREE_SCALE_WORDS     64u
#define _PyJIT_HOT_PRESSURE_MED         (256ULL * 1024ULL)
#define _PyJIT_HOT_PRESSURE_HIGH        (512ULL * 1024ULL)

static int
exec_has_loop(const _PyCodeExec *exec)
{
    if (exec == NULL || exec->words == NULL) {
        return 0;
    }
    uint32_t nwords = exec->nwords;
    const _PyIRWord *words = exec->words;
    uint32_t w = 0;
    while (w < nwords) {
        _PyIRWord word = words[w];
        uint32_t h = (uint32_t)IR_HANDLER(word);
        if (h == ROP_HANDLER_Jump_Warm || h == ROP_HANDLER_Jump_Poll) {
            return 1;
        }
        uint32_t len = (uint32_t)_PyIR_WordLength(word);
        if (len == 0 || len > nwords - w) {
            break;
        }
        w += len;
    }
    return 0;
}

static int
default_pressure_policy_active(const PyInterpreterState *interp)
{
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    return cfg->jit == _PyJIT_ON &&
           !cfg->jit_tier1_explicit &&
           cfg->jit_tier1_warmup == 0 &&
           cfg->jit_warmup_base == _PyJIT_WARMUP &&
           interp->ceval.jit_warmup == _PyJIT_WARMUP &&
           cfg->jit_code_budget == _PyJIT_CODE_BUDGET &&
           cfg->trace_mode < _PyTRACE_ALWAYS;
}

static uint32_t
loopfree_warmup_multiplier(const PyInterpreterState *interp,
                           const _PyCodeExec *exec)
{
    uint64_t live_hot = interp->ceval.jit_live_hot_bytes;
    int has_loop = exec_has_loop(exec);
    if (has_loop) {
        if (live_hot >= _PyJIT_HOT_PRESSURE_HIGH &&
            exec->nwords > _PyJIT_LOOPFREE_SCALE_WORDS * 2u)
        {
            return 2u;
        }
        return 1u;
    }
    uint32_t mult = 1u;
    if (exec->nwords > _PyJIT_LOOPFREE_SCALE_WORDS) {
        mult = exec->nwords / _PyJIT_LOOPFREE_SCALE_WORDS;
        if (mult < 2u) {
            mult = 2u;
        }
        else if (mult > 4u) {
            mult = 4u;
        }
    }
    if (live_hot >= _PyJIT_HOT_PRESSURE_HIGH) {
        mult = mult * 2u;
        if (mult < 4u) {
            mult = 4u;
        }
        else if (mult > 8u) {
            mult = 8u;
        }
    }
    else if (live_hot >= _PyJIT_HOT_PRESSURE_MED && mult < 2u) {
        mult = 2u;
    }
    return mult;
}

uint32_t
_PyJitPolicy_MethodWarmup(const PyInterpreterState *interp,
                          const PyCodeObject *co)
{
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    if (cfg->jit == _PyJIT_ALWAYS) {
        /* jit=always starts with jit_warmup == 1; still honor dynamic
         * overrides via _testinternalcapi.set_jit_warmup(). */
        return interp->ceval.jit_warmup;
    }
    uint64_t warmup = interp->ceval.jit_warmup;
    if (co != NULL) {
        if (is_frozen_importlib(co)) {
            return UINT32_MAX;
        }
        if ((co->co_flags & CO_OPTIMIZED) == 0) {
            /* Module/class top-level bodies: skip 1-shot import bodies, still
             * compile genuine top-level hot loops. */
            warmup *= 8ULL;
        }
    }
    return warmup >= (uint64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)warmup;
}

_PyJitMethodDecision
_PyJitPolicy_OnMethodEvent(PyInterpreterState *interp,
                           const PyCodeObject *co,
                           _PyCodeExec *exec)
{
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    if (cfg->jit == _PyJIT_OFF) {
        return _PyJIT_DECISION_STAY;
    }
    _PyJitUnit *unit = exec->jit_unit;
    if (unit != NULL && unit->invalid == _PyJIT_STALE &&
        !unit->stale_nongated && !_PyJitPolicy_CompilesLeft(exec))
    {
        return _PyJIT_DECISION_REPRIEVE;
    }
    if (!_PyJitPolicy_CompilesLeft(exec)) {
        return _PyJIT_DECISION_STAY;
    }
    if (cfg->jit == _PyJIT_ON && is_importing(interp)) {
        /* Do not compile or accumulate warmup heat while executing module
         * imports: avoids cold-startup compile bursts and prevents a single
         * post-import call (e.g. re.compile) from triggering a surprise
         * Tier-2 compile from import-only heat. */
        return _PyJIT_DECISION_STAY;
    }
    if (exec->jit_heat < UINT32_MAX) {
        ++exec->jit_heat;
    }
    if (unit == NULL && can_compile_tier1(interp, co, exec)) {
        uint32_t t1 = cfg->jit_tier1_warmup;
        if (exec->jit_heat < t1) {
            exec->jit_tier2_countdown = (int32_t)t1;
            return _PyJIT_DECISION_STAY;
        }
        exec->jit_heat = 0;
        exec->jit_tier2_countdown = 0;
        return _PyJIT_DECISION_COMPILE_T1;
    }
    if (unit == NULL) {
        exec->jit_tier2_countdown = 0;
    }
    uint32_t threshold = _PyJitPolicy_MethodWarmup(interp, co);
    if (exec->jit_heat < threshold) {
        return _PyJIT_DECISION_STAY;
    }
    if (unit == NULL && default_pressure_policy_active(interp) &&
        co != NULL && (co->co_flags & CO_OPTIMIZED) != 0)
    {
        uint32_t mult = loopfree_warmup_multiplier(interp, exec);
        if (mult > 1u) {
            uint64_t scaled = (uint64_t)threshold * (uint64_t)mult;
            if ((uint64_t)exec->jit_heat < scaled) {
                return _PyJIT_DECISION_STAY;
            }
        }
    }
    exec->jit_heat = 0;
    return _PyJIT_DECISION_COMPILE_T2;
}

int
_PyJitPolicy_CanPromoteTier2(const PyInterpreterState *interp,
                             const _PyCodeExec *exec,
                             const _PyJitUnit *unit,
                             int32_t *backoff_out)
{
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    if (cfg->jit == _PyJIT_OFF || !_PyJitPolicy_CompilesLeft(exec)) {
        *backoff_out = INT32_MAX;
        return 0;
    }
    uint64_t hot_without_t1 = interp->ceval.jit_live_hot_bytes >= unit->hot_bytes
        ? interp->ceval.jit_live_hot_bytes - unit->hot_bytes : 0;
    if (hot_without_t1 > cfg->jit_code_budget ||
        (cfg->jit_code_budget != UINT64_MAX &&
         interp->ceval.jit_live_cold_bytes > _PyJIT_COLD_BUDGET))
    {
        uint32_t backoff = Py_MAX(cfg->jit_tier2_promote, cfg->jit_warmup_over);
        *backoff_out = backoff > (uint32_t)INT32_MAX
            ? INT32_MAX : (int32_t)backoff;
        return 0;
    }
    if (cfg->jit_code_budget != UINT64_MAX &&
        hot_without_t1 >= _PyJIT_HOT_PRESSURE_HIGH &&
        exec->nwords > _PyJIT_LOOPFREE_SCALE_WORDS &&
        !exec_has_loop(exec))
    {
        uint64_t backoff = (uint64_t)cfg->jit_tier2_promote * 4ULL;
        *backoff_out = backoff > (uint64_t)INT32_MAX
            ? INT32_MAX : (int32_t)backoff;
        return 0;
    }
    *backoff_out = 0;
    return 1;
}

int
_PyJitPolicy_AllowTraceRoot(const PyInterpreterState *interp,
                            const PyCodeObject *co)
{
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    if (cfg->jit == _PyJIT_OFF) {
        return 0;
    }
    if (cfg->jit == _PyJIT_ON && cfg->trace_mode == _PyTRACE_ON &&
        (is_frozen_importlib(co) || is_importing(interp)))
    {
        return 0;
    }
    return 1;
}

#endif  /* _PY_JIT_SUPPORTED */
