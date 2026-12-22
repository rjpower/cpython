/*
 * Cross-tier compilation admission, warmup thresholds, and code-budget
 * pressure policy implementing core/api/jit_policy.h.
 *
 * Reads live hot/cold code byte counters, RegCFG flags, and per-code
 * compile caps to select Tier-0 lowering mode (_PyJitPolicy_LowerMode),
 * Method Tier-1/Tier-2 transitions (_PyJitPolicy_OnMethodEvent,
 * _PyJitPolicy_AcceptCompileEstimate, _PyJitPolicy_CanPromoteTier2), and
 * Trace root gating (_PyJitPolicy_AllowTraceRoot).
 *
 * Updates interp->ceval.jit_warmup and increments jit_policy_gen whenever
 * budget pressure changes bands; loop-level trace admission and OSR
 * blacklisting live in trace/policy.c.
 */

#include "Python.h"
#include "pycore_ceval.h"           // _PyIsPerfTrampolineActive()
#include "pycore_code.h"            // _PyCode_IsObserved()
#include "pycore_interp.h"          // PyInterpreterState
#include "pycore_jit.h"
#include "pycore_jit_config.h"
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "jit_policy.h"

#include <limits.h>
#include <string.h>

void
_PyJit_BumpPolicyGen(PyInterpreterState *interp)
{
    uint64_t next = interp->ceval.jit_policy_gen + 1ULL;
    if (next == 0ULL) {
        next = 1ULL;
    }
    interp->ceval.jit_policy_gen = next;
}

static inline int
is_importing(const PyInterpreterState *interp)
{
    return interp != NULL && interp->imports.find_and_load.import_level > 0;
}

static inline int
has_global_monitors(const PyInterpreterState *interp)
{
    for (int e = 0; e < _PY_MONITORING_UNGROUPED_EVENTS; e++) {
        if (interp->monitors.tools[e] != 0) {
            return 1;
        }
    }
    return 0;
}

static inline int
has_pep523_eval_hook(const PyInterpreterState *interp)
{
    /* The built-in Linux perf trampoline installs itself in interp->eval_frame
     * solely for frame-symbol emission; JIT units emit their own py::jit:
     * entries and must remain enabled under -X perf. */
    return interp->eval_frame != NULL && !_PyIsPerfTrampolineActive();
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
#ifndef Py_GIL_DISABLED
    if (interp != NULL &&
        interp->ceval.jit_config.jit == _PyJIT_ON &&
        (co->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) == 0 &&
        co->_co_monitoring == NULL &&
        !_PyCode_IsObserved((PyCodeObject *)co) &&
        !has_global_monitors(interp))
    {
        /* Frozen importlib bootstrap functions are never JIT-compiled under
         * jit=on: keep them on pinned FAST lowering with zero double-lowering. */
        if (is_frozen_importlib(co)) {
            return _PyJIT_LOWER_FAST;
        }
        /* Cold loop-free CO_OPTIMIZED functions start on FAST and lazily
         * upgrade to OPT once warm (_PyJIT_OPT_UPGRADE_WARMUP); looping
         * functions lower directly to OPT so single-call hot loops never run
         * unoptimized IR. */
        return _PyJIT_LOWER_FAST_LOOPFREE;
    }
#endif
    return _PyJIT_LOWER_OPT;
}

int
_PyJit_UseFastLowering(const PyInterpreterState *interp, const PyCodeObject *co)
{
    _PyJitLowerMode mode = _PyJitPolicy_LowerMode(interp, co);
    if (mode == _PyJIT_LOWER_FAST) {
        return 1;
    }
    if (mode == _PyJIT_LOWER_FAST_LOOPFREE) {
        return 2;
    }
    return 0;
}

#ifdef _PY_JIT_SUPPORTED

static uint32_t policy_exec_extra_allowance(const PyInterpreterState *interp,
                                            const _PyCodeExec *exec);

int
_PyJitPolicy_CompilesLeft(const _PyCodeExec *exec)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    uint32_t max_compiles = (interp != NULL &&
                             interp->ceval.jit_config.jit == _PyJIT_ON &&
                             interp->ceval.jit_warmup >= _PyJIT_WARMUP)
        ? _PyJIT_MAX_COMPILES_ON : _PyJIT_MAX_COMPILES;
    uint32_t allowance = max_compiles + (uint32_t)exec->jit_miss_recompiles +
                         (uint32_t)exec->jit_divert_repairs +
                         policy_exec_extra_allowance(interp, exec);
    return exec->jit_compiles < allowance;
}

#define _PyJIT_SMALL_METHOD_WORDS       48u
#define _PyJIT_TINY_CALL_METHOD_WORDS   16u
#define _PyJIT_LOOPFREE_SCALE_WORDS     128u
#define _PyJIT_LARGE_LOOP_SCALE_WORDS   256u
/* Hard per-method IR word ceiling enforced even under PYTHON_JIT=always so
 * giant methods decline Method-JIT compilation in O(1) and fall back cleanly
 * to interpreter/Trace-JIT.  8192 words admits large linear functions (e.g.
 * long_unpack at ~4.8k words), while exponential nested-EH CFGs are caught
 * immediately by MJ_BUDGET_MAX_BLOCKS (8192) + MJCompileBudget. */
#define _PyJIT_METHOD_MAX_WORDS         8192u
#define _PyJIT_HOT_PRESSURE_MED         (512ULL * 1024ULL)
#define _PyJIT_HOT_PRESSURE_HIGH        (1536ULL * 1024ULL)
/* Deterministic, warmup-safe compile-storm spend-band triggers: based on
 * compile count, LIVE emitted (hot + cold) bytes, and per-compile realized
 * handoffs (never wall-clock compile_ns, avoiding run-to-run jitter). */
#define _PyJIT_SPEND_COMPILES_MED       48ULL
#define _PyJIT_SPEND_COMPILES_HIGH      80ULL
#define _PyJIT_SPEND_BYTES_MED          (640ULL * 1024ULL)
#define _PyJIT_SPEND_BYTES_HIGH         (1408ULL * 1024ULL)
#define _PyJIT_AMORTIZE_PER_COMPILE_MED  16384ULL
#define _PyJIT_AMORTIZE_PER_COMPILE_HIGH 32768ULL

/* Effort-level post-expansion CFG block thresholds. */
#define _PyJIT_EFFORT_LF_STORM_BLKS      64u
#define _PyJIT_EFFORT_LF_NORMAL_BLKS    256u
#define _PyJIT_EFFORT_LF_COMPACT_BLKS   448u
#define _PyJIT_EFFORT_LOOP_STORM_BLKS   256u
#define _PyJIT_EFFORT_LOOP_MED_BLKS     384u
#define _PyJIT_EFFORT_LOOP_MED_COMPACT  896u
#define _PyJIT_EFFORT_LOOP_NORMAL_BLKS 1600u
#define _PyJIT_EFFORT_LOOP_COMPACT_BLKS 2048u
#define _PyJIT_EFFORT_ALWAYS_COMPACT   2048u

/* Cost-aware recompile heat floors (per block and per microsecond of prior
 * compile time on large methods) so broad compile storms and giant functions
 * earn sustained execution before rebuilding while small/medium hot kernels
 * under healthy spend (spend == 0) and miss/interpret repairs stay responsive. */
#define _PyJIT_RECOMP_LOOP_MIN_BLKS         1024u
#define _PyJIT_RECOMP_LOOP_STORM_MIN_BLKS    256u
#define _PyJIT_RECOMP_LOOPFREE_MIN_BLKS      128u
#define _PyJIT_RECOMP_HEAT_PER_BLK_LOOP       24ULL
#define _PyJIT_RECOMP_HEAT_PER_BLK_LOOPFREE   48ULL
#define _PyJIT_RECOMP_TIME_MIN_BLKS          512u
#define _PyJIT_RECOMP_MIN_COST_US          12000u
#define _PyJIT_RECOMP_HEAT_PER_US_LOOP         8ULL
#define _PyJIT_RECOMP_HEAT_PER_US_LOOPFREE    24ULL

/* ---- Per-interpreter compile-spend and per-code cost accounting ---- */

#define JIT_POLICY_MAX_INTERPS      16
#define JIT_POLICY_EXEC_COST_SLOTS  256

typedef struct {
    uintptr_t exec_key;
    uint32_t  last_compile_us;
    uint32_t  last_interpret_word;
    uint16_t  last_blocks;
    uint8_t   has_active_loop;  /* 0 = unknown/inactive, 1 = inactive, 2 = active */
    uint8_t   last_effort;
    uint8_t   effort_promoted;  /* 1 once burst-downgraded unit promoted to FULL */
    uint8_t   interpret_repairs;/* bounded _PyEval_JitInterpret gap repairs */
} JitPolicyExecCost;

typedef struct {
    int64_t  interp_id;
    uint8_t  in_use;
    uint64_t compile_ns;
    uint64_t compile_attempts;
    uint64_t compile_successes;
    uint64_t compile_recompiles;
    uint64_t effort_counts[3];
    JitPolicyExecCost exec_costs[JIT_POLICY_EXEC_COST_SLOTS];
} JitPolicyInterpSpend;

static JitPolicyInterpSpend jit_policy_spend[JIT_POLICY_MAX_INTERPS];

static JitPolicyInterpSpend *
policy_spend_find(const PyInterpreterState *interp, int create)
{
    if (interp == NULL) {
        return NULL;
    }
    int64_t id = interp->id;
    if (id == 0) {
        JitPolicyInterpSpend *s0 = &jit_policy_spend[0];
        if (!s0->in_use && create) {
            memset(s0, 0, sizeof(*s0));
            s0->interp_id = 0;
            s0->in_use = 1;
        }
        return s0->in_use ? s0 : NULL;
    }
    int free_idx = -1;
    for (int i = 1; i < JIT_POLICY_MAX_INTERPS; i++) {
        if (jit_policy_spend[i].in_use) {
            if (jit_policy_spend[i].interp_id == id) {
                return &jit_policy_spend[i];
            }
        }
        else if (free_idx < 0) {
            free_idx = i;
        }
    }
    if (!create || free_idx < 0) {
        return NULL;
    }
    JitPolicyInterpSpend *s = &jit_policy_spend[free_idx];
    memset(s, 0, sizeof(*s));
    s->interp_id = id;
    s->in_use = 1;
    return s;
}

static inline size_t
policy_exec_cost_slot(const _PyCodeExec *exec)
{
    uintptr_t u = (uintptr_t)exec;
    return (size_t)(((u >> 4) ^ (u >> 11)) & (JIT_POLICY_EXEC_COST_SLOTS - 1));
}

static JitPolicyExecCost *
policy_exec_cost_lookup(JitPolicyInterpSpend *spend, const _PyCodeExec *exec,
                        int create)
{
    if (spend == NULL || exec == NULL) {
        return NULL;
    }
    uintptr_t key = (uintptr_t)exec;
    JitPolicyExecCost *slot = &spend->exec_costs[policy_exec_cost_slot(exec)];
    if (slot->exec_key == key) {
        /* A recycled address with jit_compiles == 0 and jit_est_mult == 0
         * belongs to a fresh code object, not an older compiled unit. */
        if (exec->jit_compiles == 0 && exec->jit_est_mult == 0) {
            if (!create) {
                return NULL;
            }
            memset(slot, 0, sizeof(*slot));
            slot->exec_key = key;
            slot->last_interpret_word = UINT32_MAX;
        }
        return slot;
    }
    if (!create) {
        return NULL;
    }
    memset(slot, 0, sizeof(*slot));
    slot->exec_key = key;
    slot->last_interpret_word = UINT32_MAX;
    return slot;
}

static uint32_t
policy_exec_extra_allowance(const PyInterpreterState *interp,
                            const _PyCodeExec *exec)
{
    JitPolicyInterpSpend *s = policy_spend_find(interp, 0);
    const JitPolicyExecCost *ec = policy_exec_cost_lookup(s, exec, 0);
    if (ec == NULL) {
        return 0u;
    }
    return (uint32_t)ec->interpret_repairs + (uint32_t)ec->effort_promoted;
}

void
_PyJitPolicy_FiniInterpreter(const PyInterpreterState *interp)
{
    JitPolicyInterpSpend *s = policy_spend_find(interp, 0);
    if (s != NULL) {
        memset(s, 0, sizeof(*s));
    }
}

uint64_t
_PyJitPolicy_MethodCompileNs(const PyInterpreterState *interp)
{
    const JitPolicyInterpSpend *s = policy_spend_find(interp, 0);
    return s != NULL ? s->compile_ns : 0ULL;
}

static inline uint32_t
compile_spend_band(const PyInterpreterState *interp)
{
    if (interp == NULL) {
        return 0u;
    }
    uint64_t handoffs = interp->ceval.jit_handoffs;
    uint64_t live_emitted = interp->ceval.jit_live_hot_bytes +
                            interp->ceval.jit_live_cold_bytes;
    uint64_t compiles = interp->ceval.jit_compiles;

    /* Deterministic, warmup-safe compile-storm spend band: requires BOTH broad
     * compilation volume (compiles >= 48 / 80) AND elevated live emitted bytes
     * (640 / 1408 KiB) unamortized by realized JIT handoffs, so small/medium
     * workloads remain at band 0 (FULL) while genuine compile storms enter
     * band 1 / 2 reproducibly without wall-clock jitter. */
    if (compiles >= _PyJIT_SPEND_COMPILES_HIGH &&
        live_emitted >= _PyJIT_SPEND_BYTES_HIGH &&
        handoffs < compiles * _PyJIT_AMORTIZE_PER_COMPILE_HIGH)
    {
        return 2u;
    }
    if (compiles >= _PyJIT_SPEND_COMPILES_MED &&
        live_emitted >= _PyJIT_SPEND_BYTES_MED &&
        handoffs < compiles * _PyJIT_AMORTIZE_PER_COMPILE_MED)
    {
        return 1u;
    }
    return 0u;
}

uint32_t
_PyJitPolicy_SpendBand(const PyInterpreterState *interp)
{
    return compile_spend_band(interp);
}

uint32_t
_PyJit_GetSpendBand(const PyInterpreterState *interp)
{
    return compile_spend_band(interp);
}

uint64_t
_PyJit_GetTotalCompileUs(const PyInterpreterState *interp)
{
    return _PyJitPolicy_MethodCompileNs(interp) / 1000ULL;
}

const char *
_PyJit_EffortName(uint8_t effort)
{
    switch ((_PyJitCompileEffort)effort) {
        case _PyJIT_EFFORT_COMPACT:
            return "compact";
        case _PyJIT_EFFORT_NORMAL:
            return "normal";
        case _PyJIT_EFFORT_FULL:
        default:
            return "full";
    }
}

void
_PyJitPolicy_RecordMethodCompile(PyInterpreterState *interp,
                                 const _PyCodeExec *exec,
                                 uint64_t compile_ns,
                                 uint32_t expanded_blocks,
                                 _PyJitCompileEffort effort,
                                 int succeeded)
{
    if (interp == NULL) {
        return;
    }
    JitPolicyInterpSpend *s = policy_spend_find(interp, 1);
    if (s == NULL) {
        return;
    }
    s->compile_ns += compile_ns;
    s->compile_attempts++;
    if (succeeded) {
        s->compile_successes++;
    }
    if (exec != NULL && exec->jit_compiles > 0) {
        s->compile_recompiles++;
    }
    if ((unsigned)effort < 3u) {
        s->effort_counts[(unsigned)effort]++;
    }
    if (exec != NULL) {
        JitPolicyExecCost *ec = policy_exec_cost_lookup(s, exec, 1);
        if (ec != NULL) {
            uint64_t us = compile_ns / 1000ULL;
            ec->last_compile_us = us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
            ec->last_blocks = expanded_blocks > UINT16_MAX
                ? UINT16_MAX : (uint16_t)expanded_blocks;
            ec->last_effort = (uint8_t)effort;
        }
    }
    _PyJitPolicy_UpdateWarmup(interp);
}

static uint32_t
policy_pressure_band(const PyInterpreterState *interp)
{
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    uint64_t live_hot = interp->ceval.jit_live_hot_bytes;
    uint64_t live_cold = interp->ceval.jit_live_cold_bytes;
    uint32_t band = 0u;
    if (live_hot > cfg->jit_code_budget ||
        (cfg->jit_code_budget != UINT64_MAX && live_cold > _PyJIT_COLD_BUDGET))
    {
        band = 3u;
    }
    else if (live_hot >= _PyJIT_HOT_PRESSURE_HIGH) {
        band = 2u;
    }
    else if (live_hot >= _PyJIT_HOT_PRESSURE_MED) {
        band = 1u;
    }
    if (cfg->jit_tier1_warmup != 0 &&
        interp->ceval.jit_live_tier1_hot_bytes >= cfg->jit_tier1_code_budget)
    {
        band |= 4u;
    }
    if (cfg->jit_code_budget != UINT64_MAX) {
        uint64_t hot_soft = cfg->jit_code_budget - (cfg->jit_code_budget >> 3);
        if (live_hot >= hot_soft) {
            band |= 8u;
        }
    }
    band |= compile_spend_band(interp) << 4;
    return band;
}

void
_PyJitPolicy_UpdateWarmup(PyInterpreterState *interp)
{
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    if (cfg->jit == _PyJIT_OFF) {
        return;
    }
    uint64_t live_hot = interp->ceval.jit_live_hot_bytes;
    uint64_t live_cold = interp->ceval.jit_live_cold_bytes;
    uint32_t old_warmup = interp->ceval.jit_warmup;
    if (live_hot > cfg->jit_code_budget ||
        (cfg->jit_code_budget != UINT64_MAX && live_cold > _PyJIT_COLD_BUDGET))
    {
        interp->ceval.jit_warmup = Py_MAX(cfg->jit_warmup_base,
                                          cfg->jit_warmup_over);
    }
    else {
        interp->ceval.jit_warmup = cfg->jit_warmup_base;
    }
    uint32_t band = policy_pressure_band(interp);
    if (band != interp->ceval.jit_policy_band ||
        interp->ceval.jit_warmup != old_warmup)
    {
        interp->ceval.jit_policy_band = band;
        _PyJit_BumpPolicyGen(interp);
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

/* Size & code-cache pressure warmup scaling for default jit=on mode:
 * Below 512 KiB of live hot code (_PyJIT_HOT_PRESSURE_MED), small and medium
 * functions (<= 128 words) and active looping functions (<= 256 words) compile
 * promptly at base warmup (1024), while larger loop-free functions scale with
 * size and predicted block cost.  Once live hot code crosses 512 KiB
 * (_PyJIT_HOT_PRESSURE_MED) and 1536 KiB (_PyJIT_HOT_PRESSURE_HIGH),
 * medium/large methods scale smoothly (2x / 4x) so wide framework/ORM
 * workloads keep a tight L2/iTLB hot working set.  Tiny clean leaves
 * (<= 48 words with cost mult == 1, including <= 16-word 1-call helpers) cap
 * at 2x even under pressure so hot-loop helpers stay compiled. */

static inline int
exec_has_loop(const _PyCodeExec *exec)
{
    return exec != NULL && exec->jit_has_loop != 0;
}

static inline int
exec_has_active_loop(const PyInterpreterState *interp, const _PyCodeExec *exec)
{
    if (!exec_has_loop(exec)) {
        return 0;
    }
    JitPolicyInterpSpend *s = policy_spend_find(interp, 0);
    const JitPolicyExecCost *ec = policy_exec_cost_lookup(s, exec, 0);
    if (ec != NULL && ec->has_active_loop != 0) {
        return ec->has_active_loop == 2;
    }
    return 1;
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

/* Cost-, loop-, and compile-spend-aware Tier-2 warmup scaling for default
 * jit=on mode:
 * - Active-loop methods amortize compile cost across many backedges per call
 *   and compile eagerly at base warmup (1024) unless very large or under live
 *   code-cache pressure.
 * - Entry-driven methods (loop-free or with only cold/unexecuted loops) scale
 *   smoothly with their pre-expansion cost estimate (jit_est_mult) and recent
 *   amortized compile spend so broad call graphs defer lukewarm compiles
 *   without delaying tiny clean leaf helpers or steady-state hot callees. */
static uint64_t
pressure_scaled_warmup(const PyInterpreterState *interp,
                       const _PyCodeExec *exec,
                       uint64_t base_warmup)
{
    uint64_t live_hot = interp->ceval.jit_live_hot_bytes;
    uint32_t spend = compile_spend_band(interp);
    int has_loop = exec_has_active_loop(interp, exec);

    uint32_t mult = 1u;
    if (!has_loop && exec->nwords > _PyJIT_LOOPFREE_SCALE_WORDS) {
        mult = (exec->nwords + _PyJIT_LOOPFREE_SCALE_WORDS - 1u) /
               _PyJIT_LOOPFREE_SCALE_WORDS;
        if (mult < 2u) {
            mult = 2u;
        }
        else if (mult > 4u) {
            mult = 4u;
        }
    }
    else if (has_loop && exec->nwords > _PyJIT_LARGE_LOOP_SCALE_WORDS) {
        mult = (exec->nwords + _PyJIT_LARGE_LOOP_SCALE_WORDS - 1u) /
               _PyJIT_LARGE_LOOP_SCALE_WORDS;
        if (mult < 2u) {
            mult = 2u;
        }
        else if (mult > 4u) {
            mult = 4u;
        }
    }

    if (exec->jit_est_mult > mult) {
        mult = exec->jit_est_mult;
    }

    /* Tiny clean leaves (<= 48 words and cost mult == 1) emit minimal hot
     * bytes per avoided JIT<->interpreter transition; cap them at 2x even
     * under pressure so hot-loop helpers stay compiled. */
    if (exec->nwords <= _PyJIT_SMALL_METHOD_WORDS && exec->jit_est_mult <= 1u) {
        if (live_hot >= _PyJIT_HOT_PRESSURE_MED) {
            return base_warmup * 2ULL;
        }
        return base_warmup;
    }

    if (live_hot >= _PyJIT_HOT_PRESSURE_HIGH) {
        mult *= 4u;
    }
    else if (live_hot >= _PyJIT_HOT_PRESSURE_MED) {
        mult *= 2u;
    }

    /* Elevated amortized compile spend tightens admission on entry-driven
     * and high-cost candidates while leaving small active-loop kernels eager. */
    if (spend >= 2u) {
        if (!has_loop) {
            mult *= 4u;
        }
        else if (exec->jit_est_mult >= 2u) {
            mult *= 3u;
        }
        else {
            mult *= 2u;
        }
    }
    else if (spend >= 1u) {
        if (!has_loop) {
            mult *= 2u;
        }
        else if (exec->jit_est_mult >= 2u) {
            mult *= 2u;
        }
    }

    if (mult > 16u) {
        mult = 16u;
    }
    return base_warmup * (uint64_t)mult;
}

/* Map pre-expansion compile estimate to a smooth warmup multiplier calibrated
 * against MJExpansionCost predicted_blocks: active-loop methods stay eager
 * (1x up to 450 predicted blocks), tiny clean leaf helpers (and <= 16-word
 * 1-call helpers with zero generic fallbacks) stay at 1x, and larger
 * entry-driven methods require heat proportional to predicted blocks and
 * unstable polymorphic/megamorphic sites. */
static uint8_t
estimate_warmup_mult(const _PyJitCompileEstimate *est, uint32_t nwords)
{
    uint32_t cost = est->predicted_blocks + (uint32_t)est->unstable_sites * 6u;

    uint32_t mult = 1u;
    if (est->active_loop_headers > 0) {
        if (cost > 450u) {
            if (cost <= 800u) {
                mult = 2u;
            }
            else {
                mult = (cost + 319u) / 320u;
                if (mult < 3u) {
                    mult = 3u;
                }
                if (mult > 10u) {
                    mult = 10u;
                }
            }
        }
        return (uint8_t)mult;
    }

    /* Entry-driven candidate (loop-free or only cold/unexecuted loops).
     * Keep tiny clean helpers (<= 48 cost, 0 calls) and tiny 1-call helpers
     * (<= 16 words, <= 48 cost, <= 1 call, 0 unstable/generic) at mult=1 so
     * hot OO dispatch helpers retain the tiny-leaf exemption. */
    if (est->unstable_sites == 0 && est->generic_fallbacks == 0 &&
        cost <= 48u &&
        (est->call_sites == 0 ||
         (nwords <= _PyJIT_TINY_CALL_METHOD_WORDS && est->call_sites <= 1u)))
    {
        return 1u;
    }
    if (cost <= 112u) {
        mult = 2u;
    }
    else if (cost <= 200u) {
        mult = 3u;
    }
    else if (cost <= 320u) {
        mult = 4u;
    }
    else {
        mult = 4u + (cost - 320u + 79u) / 80u;
        if (mult > 16u) {
            mult = 16u;
        }
    }
    return (uint8_t)mult;
}

/* Scale recompile warmup threshold by compile-count backoff, prior unit size
 * (blocks), and prior compile duration on large units.  `base_scaled` from
 * pressure_scaled_warmup() already includes spend-band scaling, so spend is
 * never multiplied a second time here.  Hot miss/interpret repairs bypass the
 * heavy block/time floors so stale units with missing generic fallbacks or
 * newly warm cold-pruned words repair promptly. */
static uint64_t
cost_aware_recompile_threshold(const PyInterpreterState *interp,
                               const _PyCodeExec *exec,
                               const _PyJitUnit *unit,
                               uint64_t base_scaled)
{
    if (unit != NULL &&
        (unit->stale_reason == _PyJIT_STALE_REASON_MISS ||
         unit->stale_reason == _PyJIT_STALE_REASON_INTERPRET))
    {
        uint32_t repair_shift = 0u;
        if (unit->stale_reason == _PyJIT_STALE_REASON_MISS &&
            exec->jit_miss_recompiles > 1u)
        {
            repair_shift = (uint32_t)(exec->jit_miss_recompiles - 1u);
            if (repair_shift > 2u) {
                repair_shift = 2u;
            }
        }
        return base_scaled << repair_shift;
    }

    uint32_t shift = (uint32_t)exec->jit_compiles;
    if (shift < 1u) {
        shift = 1u;
    }
    else if (shift > 4u) {
        shift = 4u;
    }
    uint64_t thresh = base_scaled << shift;
    int has_loop = exec_has_active_loop(interp, exec);
    uint32_t spend = compile_spend_band(interp);

    JitPolicyInterpSpend *s = policy_spend_find(interp, 0);
    const JitPolicyExecCost *ec = policy_exec_cost_lookup(s, exec, 0);
    uint32_t prev_blocks = (uint32_t)exec->jit_est_blocks;
    if (ec != NULL && (uint32_t)ec->last_blocks > prev_blocks) {
        prev_blocks = (uint32_t)ec->last_blocks;
    }

    uint32_t min_blks = has_loop
        ? (spend >= 1u ? _PyJIT_RECOMP_LOOP_STORM_MIN_BLKS
                       : _PyJIT_RECOMP_LOOP_MIN_BLKS)
        : _PyJIT_RECOMP_LOOPFREE_MIN_BLKS;
    if (prev_blocks >= min_blks) {
        uint64_t blk_floor = (uint64_t)prev_blocks *
            (has_loop ? _PyJIT_RECOMP_HEAT_PER_BLK_LOOP
                      : _PyJIT_RECOMP_HEAT_PER_BLK_LOOPFREE);
        if (blk_floor > thresh) {
            thresh = blk_floor;
        }
    }
    if (prev_blocks >= _PyJIT_RECOMP_TIME_MIN_BLKS &&
        (spend >= 1u || !has_loop || prev_blocks >= _PyJIT_RECOMP_LOOP_MIN_BLKS) &&
        ec != NULL && ec->last_compile_us >= _PyJIT_RECOMP_MIN_COST_US)
    {
        uint64_t time_floor = (uint64_t)ec->last_compile_us *
            (has_loop ? _PyJIT_RECOMP_HEAT_PER_US_LOOP
                      : _PyJIT_RECOMP_HEAT_PER_US_LOOPFREE);
        if (time_floor > thresh) {
            thresh = time_floor;
        }
    }
    return thresh;
}

static _PyJitCompileEffort
effort_for_spend(uint32_t spend, int has_active_loop, uint32_t expanded_blocks)
{
    if (!has_active_loop) {
        if (spend >= 2u || expanded_blocks >= _PyJIT_EFFORT_LF_COMPACT_BLKS) {
            return _PyJIT_EFFORT_COMPACT;
        }
        if (expanded_blocks >= _PyJIT_EFFORT_LF_NORMAL_BLKS) {
            return spend >= 1u ? _PyJIT_EFFORT_COMPACT : _PyJIT_EFFORT_NORMAL;
        }
        if (spend >= 1u && expanded_blocks >= _PyJIT_EFFORT_LF_STORM_BLKS) {
            return _PyJIT_EFFORT_NORMAL;
        }
        return _PyJIT_EFFORT_FULL;
    }

    if (expanded_blocks >= _PyJIT_EFFORT_LOOP_COMPACT_BLKS) {
        return _PyJIT_EFFORT_COMPACT;
    }
    if (spend >= 2u) {
        return expanded_blocks >= _PyJIT_EFFORT_LOOP_STORM_BLKS
            ? _PyJIT_EFFORT_COMPACT : _PyJIT_EFFORT_NORMAL;
    }
    if (spend >= 1u) {
        if (expanded_blocks >= _PyJIT_EFFORT_LOOP_MED_COMPACT) {
            return _PyJIT_EFFORT_COMPACT;
        }
        if (expanded_blocks >= _PyJIT_EFFORT_LOOP_MED_BLKS) {
            return _PyJIT_EFFORT_NORMAL;
        }
        return _PyJIT_EFFORT_FULL;
    }
    if (expanded_blocks >= _PyJIT_EFFORT_LOOP_NORMAL_BLKS) {
        return _PyJIT_EFFORT_NORMAL;
    }
    return _PyJIT_EFFORT_FULL;
}

_PyJitCompileEffort
_PyJitPolicy_SelectEffort(const PyInterpreterState *interp,
                          const _PyCodeExec *exec,
                          uint32_t expanded_blocks,
                          uint32_t loop_sites)
{
    if (interp == NULL) {
        return _PyJIT_EFFORT_FULL;
    }
    /* Preserve full optimization under jit=always and custom test warmup
     * unless a synthetic CFG exceeds the giant-block ceiling. */
    if (!default_pressure_policy_active(interp)) {
        return expanded_blocks >= _PyJIT_EFFORT_ALWAYS_COMPACT
            ? _PyJIT_EFFORT_COMPACT : _PyJIT_EFFORT_FULL;
    }

    int has_active_loop = (loop_sites > 0) &&
                          (exec == NULL || exec_has_active_loop(interp, exec));
    JitPolicyInterpSpend *s = policy_spend_find(interp, 0);
    const JitPolicyExecCost *ec = policy_exec_cost_lookup(s, exec, 0);
    if (ec != NULL && ec->effort_promoted) {
        /* A unit that earned one-time promotion from a burst downgrade gets
         * its healthy band-0 effort (FULL unless above band-0 size caps). */
        return effort_for_spend(0u, has_active_loop, expanded_blocks);
    }

    uint32_t spend = compile_spend_band(interp);
    return effort_for_spend(spend, has_active_loop, expanded_blocks);
}

int
_PyJitPolicy_IsBurstDowngraded(const PyInterpreterState *interp,
                               const _PyCodeExec *exec,
                               uint32_t expanded_blocks,
                               uint32_t loop_sites,
                               _PyJitCompileEffort effort)
{
    if (interp == NULL || exec == NULL || effort >= _PyJIT_EFFORT_FULL ||
        !default_pressure_policy_active(interp) ||
        expanded_blocks >= _PyJIT_EFFORT_ALWAYS_COMPACT)
    {
        return 0;
    }
    JitPolicyInterpSpend *s = policy_spend_find(interp, 0);
    const JitPolicyExecCost *ec = policy_exec_cost_lookup(s, exec, 0);
    if (ec != NULL && ec->effort_promoted) {
        return 0;
    }
    int has_active_loop = (loop_sites > 0) &&
                          exec_has_active_loop(interp, exec);
    _PyJitCompileEffort band0 = effort_for_spend(0u, has_active_loop,
                                                 expanded_blocks);
    return effort < band0;
}

int
_PyJitPolicy_CanPromoteEffort(const PyInterpreterState *interp,
                              const _PyCodeExec *exec,
                              const _PyJitUnit *unit,
                              int32_t *backoff_out)
{
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    if (cfg->jit == _PyJIT_OFF || exec == NULL || unit == NULL ||
        exec->jit_compiles >= _PyJIT_MAX_COMPILES)
    {
        *backoff_out = INT32_MAX;
        return 0;
    }
    JitPolicyInterpSpend *s = policy_spend_find(interp, 0);
    const JitPolicyExecCost *ec = policy_exec_cost_lookup(s, exec, 0);
    if (ec != NULL && ec->effort_promoted) {
        *backoff_out = INT32_MAX;
        return 0;
    }
    uint64_t live_hot = interp->ceval.jit_live_hot_bytes;
    uint64_t live_cold = interp->ceval.jit_live_cold_bytes;
    if (live_hot > cfg->jit_code_budget ||
        (cfg->jit_code_budget != UINT64_MAX && live_cold > _PyJIT_COLD_BUDGET))
    {
        *backoff_out = _PyJIT_EFFORT_PROMOTE_HEAT * 2;
        return 0;
    }
    if (compile_spend_band(interp) >= 2u) {
        *backoff_out = _PyJIT_EFFORT_PROMOTE_HEAT;
        return 0;
    }
    *backoff_out = 0;
    return 1;
}

void
_PyJitPolicy_MarkEffortPromoted(PyInterpreterState *interp,
                                const _PyCodeExec *exec)
{
    JitPolicyInterpSpend *s = policy_spend_find(interp, 1);
    JitPolicyExecCost *ec = policy_exec_cost_lookup(s, exec, 1);
    if (ec != NULL) {
        ec->effort_promoted = 1u;
    }
}

int
_PyJitPolicy_AllowInterpretRepair(PyInterpreterState *interp,
                                  const _PyCodeExec *exec,
                                  uint32_t word_idx,
                                  uint32_t hits)
{
    if (interp == NULL || exec == NULL ||
        exec->jit_compiles >= _PyJIT_MAX_COMPILES)
    {
        return -1;
    }
    JitPolicyInterpSpend *s = policy_spend_find(interp, 1);
    JitPolicyExecCost *ec = policy_exec_cost_lookup(s, exec, 1);
    if (ec == NULL || ec->interpret_repairs >= _PyJIT_MAX_INTERPRET_REPAIRS ||
        ec->last_interpret_word == word_idx)
    {
        return -1;
    }
    uint32_t needed = _PyJIT_INTERPRET_REPAIR_HITS << (ec->interpret_repairs * 2u);
    if (hits < needed) {
        return 0;
    }
    ec->interpret_repairs++;
    ec->last_interpret_word = word_idx;
    return 1;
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
    uint64_t pkey = interp->ceval.jit_policy_gen;
    if (cfg->jit == _PyJIT_OFF) {
        if (exec->jit_unit == NULL) {
            exec->jit_eff_warmup = UINT32_MAX;
            exec->jit_policy_gen = pkey;
        }
        return _PyJIT_DECISION_STAY;
    }
    /* Do not compile or re-enter Method-JIT units while a PEP 523 eval-frame
     * hook is active: compiled direct and inlined call paths bypass the hook.
     * Still track FAST->OPT upgrade heat so ceval's deferred upgrade runs once
     * the hook exits. */
    if (has_pep523_eval_hook(interp)) {
        if (exec->jit_heat < UINT32_MAX) {
            ++exec->jit_heat;
        }
        if ((exec->jit_lower_flags &
             (_PyEXEC_F_FAST_LOWERED | _PyEXEC_F_FAST_PINNED)) ==
            _PyEXEC_F_FAST_LOWERED &&
            exec->jit_heat >= _PyJIT_OPT_UPGRADE_WARMUP)
        {
            exec->jit_lower_flags |= _PyEXEC_F_OPT_UPGRADE;
        }
        exec->jit_policy_gen = 0;
        return _PyJIT_DECISION_STAY;
    }
    _PyJitUnit *unit = exec->jit_unit;
    if (unit != NULL && unit->invalid == _PyJIT_STALE &&
        !unit->stale_nongated && !_PyJitPolicy_CompilesLeft(exec))
    {
        return _PyJIT_DECISION_REPRIEVE;
    }
    if (!_PyJitPolicy_CompilesLeft(exec)) {
        if (unit == NULL) {
            exec->jit_eff_warmup = UINT32_MAX;
            exec->jit_policy_gen = pkey;
        }
        return _PyJIT_DECISION_STAY;
    }
    if (unit == NULL && exec->nwords > _PyJIT_METHOD_MAX_WORDS) {
        exec->jit_eff_warmup = UINT32_MAX;
        exec->jit_policy_gen = pkey;
        return _PyJIT_DECISION_STAY;
    }
    if (cfg->jit == _PyJIT_ON && is_importing(interp)) {
        /* Do not compile or accumulate warmup heat while executing module
         * imports: avoids cold-startup compile bursts and prevents a single
         * post-import call (e.g. re.compile) from triggering a surprise
         * Tier-2 compile from import-only heat. */
        exec->jit_policy_gen = 0;
        return _PyJIT_DECISION_STAY;
    }
    if (exec->jit_heat < UINT32_MAX) {
        ++exec->jit_heat;
    }
    if ((exec->jit_lower_flags & (_PyEXEC_F_FAST_LOWERED | _PyEXEC_F_FAST_PINNED)) ==
        _PyEXEC_F_FAST_LOWERED)
    {
        if (exec->jit_heat >= _PyJIT_OPT_UPGRADE_WARMUP) {
            exec->jit_lower_flags |= _PyEXEC_F_OPT_UPGRADE;
        }
    }
    if (unit == NULL && can_compile_tier1(interp, co, exec)) {
        uint32_t t1 = cfg->jit_tier1_warmup;
        if (exec->jit_heat < t1) {
            uint32_t eff = t1;
            if ((exec->jit_lower_flags &
                 (_PyEXEC_F_FAST_LOWERED | _PyEXEC_F_FAST_PINNED |
                  _PyEXEC_F_OPT_UPGRADE)) == _PyEXEC_F_FAST_LOWERED &&
                eff > _PyJIT_OPT_UPGRADE_WARMUP)
            {
                eff = _PyJIT_OPT_UPGRADE_WARMUP;
            }
            exec->jit_tier2_countdown = (int32_t)t1;
            exec->jit_eff_warmup = eff;
            exec->jit_policy_gen = pkey;
            return _PyJIT_DECISION_STAY;
        }
        exec->jit_heat = 0;
        exec->jit_tier2_countdown = 0;
        exec->jit_policy_gen = 0;
        return _PyJIT_DECISION_COMPILE_T1;
    }
    if (unit == NULL) {
        exec->jit_tier2_countdown = 0;
    }
    uint32_t threshold = _PyJitPolicy_MethodWarmup(interp, co);
    if (threshold != UINT32_MAX &&
        default_pressure_policy_active(interp) &&
        co != NULL && (co->co_flags & CO_OPTIMIZED) != 0)
    {
        uint64_t scaled = pressure_scaled_warmup(interp, exec, (uint64_t)threshold);
        if (unit != NULL && exec->jit_compiles > 0) {
            scaled = cost_aware_recompile_threshold(interp, exec, unit, scaled);
        }
        threshold = scaled >= (uint64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)scaled;
    }
    if (exec->jit_heat < threshold) {
        if (unit == NULL) {
            uint32_t eff = threshold;
            if ((exec->jit_lower_flags &
                 (_PyEXEC_F_FAST_LOWERED | _PyEXEC_F_FAST_PINNED |
                  _PyEXEC_F_OPT_UPGRADE)) == _PyEXEC_F_FAST_LOWERED &&
                eff > _PyJIT_OPT_UPGRADE_WARMUP)
            {
                eff = _PyJIT_OPT_UPGRADE_WARMUP;
            }
            exec->jit_eff_warmup = eff;
            exec->jit_policy_gen = pkey;
        }
        return _PyJIT_DECISION_STAY;
    }
    if (unit == NULL && exec->jit_compiles == 0 && exec->jit_est_mult == 0 &&
        threshold != UINT32_MAX &&
        default_pressure_policy_active(interp) &&
        co != NULL && (co->co_flags & CO_OPTIMIZED) != 0)
    {
        /* Keep jit_heat intact until _PyJitPolicy_AcceptCompileEstimate()
         * decides whether to compile now or defer with scaled warmup. */
        return _PyJIT_DECISION_ESTIMATE_T2;
    }
    exec->jit_heat = 0;
    exec->jit_policy_gen = 0;
    return _PyJIT_DECISION_COMPILE_T2;
}

int
_PyJitPolicy_AcceptCompileEstimate(PyInterpreterState *interp,
                                   const PyCodeObject *co,
                                   _PyCodeExec *exec,
                                   const _PyJitCompileEstimate *est)
{
    uint8_t mult = estimate_warmup_mult(est, exec->nwords);
    exec->jit_est_mult = mult;
    exec->jit_est_blocks = est->predicted_blocks > UINT16_MAX
        ? UINT16_MAX : (uint16_t)est->predicted_blocks;
    JitPolicyInterpSpend *s = policy_spend_find(interp, 1);
    JitPolicyExecCost *ec = policy_exec_cost_lookup(s, exec, 1);
    if (ec != NULL) {
        ec->has_active_loop = est->active_loop_headers > 0 ? 2u : 1u;
    }
    if (default_pressure_policy_active(interp)) {
        uint32_t base = _PyJitPolicy_MethodWarmup(interp, co);
        if (base != UINT32_MAX) {
            uint64_t scaled = pressure_scaled_warmup(interp, exec, (uint64_t)base);
            uint32_t thresh = scaled >= (uint64_t)UINT32_MAX
                ? UINT32_MAX : (uint32_t)scaled;
            if (exec->jit_heat < thresh) {
                exec->jit_eff_warmup = thresh;
                exec->jit_policy_gen = interp->ceval.jit_policy_gen;
                return 0;
            }
        }
    }
    exec->jit_heat = 0;
    exec->jit_policy_gen = 0;
    return 1;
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
    if (cfg->jit == _PyJIT_OFF || has_pep523_eval_hook(interp)) {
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
