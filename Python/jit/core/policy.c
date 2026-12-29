/*
 * Cross-tier compilation admission, warmup thresholds, unified process-age
 * JitBudget spend accounting, benefit-rate callee deferral, CompileInvestment
 * recompile/demotion arbitration, and code-budget pressure policy implementing
 * core/api/jit_policy.h.
 *
 * Reads live hot/cold code byte counters, process-age compile-time ratio with
 * hysteresis, per-code warmup benefit rate, RegCFG flags, and a single
 * per-code CompileInvestment ledger to select Tier-0 lowering mode
 * (_PyJitPolicy_LowerMode), Method Tier-1/Tier-2 transitions
 * (_PyJitPolicy_OnMethodEvent, _PyJitPolicy_AcceptCompileEstimate,
 * _PyJitPolicy_CanPromoteTier2), recompile and high-exit demotion arbitration
 * (_PyJitPolicy_RequestRecompile), and Trace root gating
 * (_PyJitPolicy_AllowTraceRoot).
 *
 * Updates interp->ceval.jit_warmup and increments jit_policy_gen whenever
 * budget pressure changes bands; loop-level trace admission, post-opt
 * profitability, and OSR blacklisting live in trace/policy.c.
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
        /* Keep full lowering when dumping RegCFG or while global monitoring
         * is active so INSTRUCTION offsets match canonical OPT IR across all
         * tiers. */
        if (cfg->regcfg_dump || has_global_monitors(interp)) {
            return _PyJIT_LOWER_OPT;
        }
    }
    /* Non-CO_OPTIMIZED code objects (<module> and <class> bodies) execute once
     * ~99.6% of the time and account for >60% of lowered bytecode on import.
     * Use fast 1-pass lowering identically across JIT=off/on/always so
     * re-executed module code never diverges across tiers. */
    if ((co->co_flags & CO_OPTIMIZED) == 0) {
        return _PyJIT_LOWER_FAST;
    }
    if (interp != NULL && interp->ceval.jit_config.jit == _PyJIT_ALWAYS) {
        return _PyJIT_LOWER_OPT;
    }
#ifndef Py_GIL_DISABLED
    if (interp != NULL &&
        (co->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) == 0 &&
        co->_co_monitoring == NULL &&
        !_PyCode_IsObserved((PyCodeObject *)co) &&
        !has_global_monitors(interp))
    {
        if (interp->ceval.jit_config.jit == _PyJIT_ON) {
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
        if (interp->ceval.jit_config.jit == _PyJIT_OFF) {
            if (is_frozen_importlib(co)) {
                return _PyJIT_LOWER_FAST;
            }
            /* Under jit=off, apply fast loop-free lowering during module
             * imports (where cold one-shot helpers dominate) while keeping
             * direct post-import execution on canonical OPT IR upfront. */
            if (interp->imports.find_and_load.import_level > 0) {
                return _PyJIT_LOWER_FAST_LOOPFREE;
            }
        }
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

static uint32_t policy_exec_compile_cap(const PyInterpreterState *interp,
                                        const _PyCodeExec *exec,
                                        int allow_repair_reserve);

int
_PyJitPolicy_CompilesLeft(const _PyCodeExec *exec)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    int has_approved_repair =
        (exec->jit_unit != NULL &&
         (exec->jit_unit->stale_reason != _PyJIT_STALE_REASON_NONE ||
          exec->jit_unit->tier == _PyJIT_TIER_BASELINE)) ||
        exec->jit_divert_repairs > 0;
    uint32_t cap = policy_exec_compile_cap(interp, exec, has_approved_repair);
    return exec->jit_compiles < cap;
}

#define _PyJIT_SMALL_METHOD_WORDS       48u
#define _PyJIT_TINY_HELPER_WORDS        24u
#define _PyJIT_SMALL_HELPER_MAX_BLOCKS  128u
#define _PyJIT_TINY_HELPER_MAX_BLOCKS   72u
#define _PyJIT_TINY_CALL_METHOD_WORDS   16u
#define _PyJIT_LOOPFREE_SCALE_WORDS     128u
#define _PyJIT_LARGE_LOOP_SCALE_WORDS   256u
#define _PyJIT_GIANT_METHOD_WORDS       400u
#define _PyJIT_GIANT_EST_BLOCKS         640u
#define _PyJIT_SPEND_SINGLE_CAP_WORDS   300u
#define _PyJIT_SPEND_SINGLE_CAP_BLOCKS  512u
#define _PyJIT_SPEND_SINGLE_CAP_NS      (5ULL * 1000000ULL)
/* Hard per-method IR word ceiling enforced even under PYTHON_JIT=always so
 * giant methods decline Method-JIT compilation in O(1) and fall back cleanly
 * to interpreter/Trace-JIT.  8192 words admits large linear functions (e.g.
 * long_unpack at ~4.8k words), while exponential nested-EH CFGs are caught
 * immediately by MJ_BUDGET_MAX_BLOCKS (8192) + MJCompileBudget. */
#define _PyJIT_METHOD_MAX_WORDS         8192u
#define _PyJIT_HOT_PRESSURE_MED         (512ULL * 1024ULL)
#define _PyJIT_HOT_PRESSURE_HIGH        (1536ULL * 1024ULL)
/* Unified process-age JitBudget compile-storm spend-band triggers: anchors
 * elapsed wall time at interpreter/JIT init and uses tiered OR-based triggers
 * after a small grace floor (8 compiles or 4 compiles + 12 ms spend) so
 * short-process compile storms enter Band 1/2 promptly instead of burning
 * dozens of unchecked compiles, while steady-state workloads self-correct
 * smoothly back to Band 0 via hysteresis. */
#define _PyJIT_SPEND_GRACE_COMPILES       8ULL
#define _PyJIT_SPEND_GRACE_TIME_COMPILES  4ULL
#define _PyJIT_SPEND_GRACE_COMPILE_NS     (12ULL * 1000000ULL)
#define _PyJIT_SPEND_COMPILES_HIGH        24ULL
#define _PyJIT_SPEND_TIME_COMPILES_HIGH   12ULL
#define _PyJIT_SPEND_COMPILE_NS_HIGH      (35ULL * 1000000ULL)
#define _PyJIT_SPEND_BYTES_MED            (384ULL * 1024ULL)
#define _PyJIT_SPEND_BYTES_HIGH           (768ULL * 1024ULL)
#define _PyJIT_SPEND_RATIO_MED_ENTER      75ULL  /*  7.5% compile/process-age */
#define _PyJIT_SPEND_RATIO_MED_BYTES      60ULL  /*  6.0% with >= 384 KiB live */
#define _PyJIT_SPEND_RATIO_MED_EXIT       50ULL  /*  5.0% hysteresis exit */
#define _PyJIT_SPEND_RATIO_HIGH_ENTER     150ULL /* 15.0% compile/process-age */
#define _PyJIT_SPEND_RATIO_HIGH_BYTES     120ULL /* 12.0% with >= 768 KiB live */
#define _PyJIT_SPEND_RATIO_HIGH_EXIT      100ULL /* 10.0% hysteresis exit */
/* High-volume runaway backstop for long processes with extreme compile volume. */
#define _PyJIT_SPEND_BACKSTOP_CMP_MED     64ULL
#define _PyJIT_SPEND_BACKSTOP_BYTES_MED   (1024ULL * 1024ULL)
#define _PyJIT_SPEND_BACKSTOP_RATIO_MED   50ULL  /*  5.0% */
#define _PyJIT_SPEND_BACKSTOP_EXIT_MED    35ULL  /*  3.5% */
#define _PyJIT_SPEND_BACKSTOP_CMP_HIGH    112ULL
#define _PyJIT_SPEND_BACKSTOP_BYTES_HIGH  (2048ULL * 1024ULL)
#define _PyJIT_SPEND_BACKSTOP_RATIO_HIGH  85ULL  /*  8.5% */
#define _PyJIT_SPEND_BACKSTOP_EXIT_HIGH   60ULL  /*  6.0% */

/* Benefit-rate (callee/C-dominated) deferral thresholds: record one monotonic
 * timestamp and entry-count snapshot once active heat reaches
 * _PyJIT_RATE_PROBE_HEAT (256) on looping functions, and measure ns_per_event
 * across the remaining warmup window ONLY when heat was overwhelmingly
 * accumulated by in-invocation loop backedges (entries_delta <= 8 and
 * backedge_delta >= 16 * max(entries_delta, 1)).  This prevents inter-call
 * arrival gaps between separate invocations from falsely classifying hot
 * pure-Python functions as C-dominated. */
#define _PyJIT_RATE_PROBE_HEAT            256u
#define _PyJIT_RATE_MIN_DELTA             128u
#define _PyJIT_RATE_MAX_ENTRIES_DELTA     8u
#define _PyJIT_RATE_MIN_BACKEDGE_RATIO    16u
#define _PyJIT_CALLEE_SLOW_MED_NS         15000ULL
#define _PyJIT_CALLEE_SLOW_HIGH_NS        35000ULL
#define _PyJIT_CALLEE_SLOW_MED_MULT       4u
#define _PyJIT_CALLEE_SLOW_HIGH_MULT      12u

/* Unit-health demotion thresholds for post-cap / unrepairable exits under
 * default jit=on: once a live unit can no longer be repaired and bleeds
 * sustained exits faster than max_ns per exit, unpublish and demote it instead
 * of leaving it silenced in place bleeding transitions.  Deterministic word
 * diversions (DIVERT_REPAIR) unconditionally exit on every execution and use a
 * much tighter evidence window than probabilistic guard misses or sampled
 * interpret exits. */
#define _PyJIT_DEMOTE_WINDOW_MISS            1024u
#define _PyJIT_DEMOTE_WINDOW_DIVERT            64u
#define _PyJIT_DEMOTE_WINDOW_INTERPRET       2048u
#define _PyJIT_DEMOTE_HARD_EXITS            16384u
#define _PyJIT_DEMOTE_MAX_NS_LOOP           10000ULL /*  10 us/exit (100k/s) */
#define _PyJIT_DEMOTE_MAX_NS_LOOPFREE       25000ULL /*  25 us/exit ( 40k/s) */
#define _PyJIT_DEMOTE_MAX_NS_DIVERT_LOOP    50000ULL /*  50 us/exit ( 20k/s) */
#define _PyJIT_DEMOTE_MAX_NS_DIVERT_LOOPFREE 100000ULL /* 100 us/exit (10k/s) */
#define _PyJIT_DEMOTE_HEALTHY_WINDOWS           2u
#define _PyJIT_DEMOTE_COOLDOWN_HEAT         16384
#define _PyJIT_MAX_INLINED_MISS_REPAIRS         1u
#define _PyJIT_DIVERT_REPAIR_FIRST_HITS        64u
#define _PyJIT_DIVERT_STORM_MAX_WORDS         150u

/* Effort-level size-stratified initial thresholds and post-expansion CFG
 * block thresholds.  In healthy Band 0, only genuinely giant functions
 * (>= 400 IR words or >= 1024 expanded blocks) start at linear O(N) COMPACT
 * effort on initial warmup so medium-large hot kernels (200-399 words) compile
 * directly at FULL; under Band 1-2 spend pressure, stratify >= 320 IR words
 * or >= 768 expanded blocks to COMPACT-first while preserving NORMAL/FULL
 * quality for medium hot kernels. */
#define _PyJIT_GIANT_INIT_WORDS_BAND0    400u
#define _PyJIT_GIANT_INIT_BLOCKS_BAND0  1024u
#define _PyJIT_GIANT_INIT_WORDS_STORM    320u
#define _PyJIT_GIANT_INIT_BLOCKS_STORM   768u
#define _PyJIT_EFFORT_LF_STORM_BLKS      96u
#define _PyJIT_EFFORT_LF_STORM_COMPACT   96u
#define _PyJIT_EFFORT_LF_NORMAL_BLKS    256u
#define _PyJIT_EFFORT_LF_COMPACT_BLKS   640u
#define _PyJIT_EFFORT_LOOP_STORM_BLKS   512u
#define _PyJIT_EFFORT_LOOP_MED_BLKS     384u
#define _PyJIT_EFFORT_LOOP_MED_COMPACT  896u
#define _PyJIT_EFFORT_LOOP_NORMAL_BLKS 1024u
#define _PyJIT_EFFORT_LOOP_COMPACT_BLKS 2048u
#define _PyJIT_EFFORT_ALWAYS_COMPACT   2048u

/* Cost-aware recompile heat floors (per block and per microsecond of prior
 * compile time on large methods) so broad compile storms and giant functions
 * earn sustained execution before rebuilding while small/medium hot kernels
 * under healthy spend (spend == 0) stay responsive. */
#define _PyJIT_RECOMP_LOOP_MIN_BLKS          512u
#define _PyJIT_RECOMP_LOOP_STORM_MIN_BLKS    256u
#define _PyJIT_RECOMP_LOOPFREE_MIN_BLKS      128u
#define _PyJIT_RECOMP_HEAT_PER_BLK_LOOP       24ULL
#define _PyJIT_RECOMP_HEAT_PER_BLK_LOOPFREE   48ULL
#define _PyJIT_RECOMP_TIME_MIN_BLKS          384u
#define _PyJIT_RECOMP_STORM_TIME_MIN_BLKS    256u
#define _PyJIT_RECOMP_MIN_COST_US           8000u
#define _PyJIT_RECOMP_STORM_MIN_COST_US     8000u
#define _PyJIT_RECOMP_HEAT_PER_US_LOOP         8ULL
#define _PyJIT_RECOMP_HEAT_PER_US_LOOPFREE    24ULL

/* Deterministic work-budget & boundary-aware call-graph closure constants:
 * Track executed-word work (`jit_work`) deterministically across cold warmups
 * and compiled handoffs, and gate cold loop-free compilation by a saturated
 * quadratic budget (`JIT_WORK_GRACE_LOOPFREE + sat_square_div(jit_work, SHIFT)`)
 * so short-lived cold processes (e.g. 2to3) avoid cold loop-free compile
 * storms while warm apps unlock promptly during warmup without 16x-32x
 * trickle-compile inflation. */
#define _PyJIT_WORK_PATH_MAX             128u
#define _PyJIT_WORK_PATH_MIN               8u
#define _PyJIT_WORK_PER_HANDOFF           32ULL
#define _PyJIT_WORK_COST_COMPACT         550ULL
#define _PyJIT_WORK_COST_NORMAL          900ULL
#define _PyJIT_WORK_COST_FULL           1350ULL
#define _PyJIT_WORK_BUDGET_SHIFT          28u
#define _PyJIT_WORK_GRACE_LOOPFREE    180000ULL
#define _PyJIT_WORK_SMALL_GRACE_CMPS      10ULL
#define _PyJIT_WORK_BOUNDARY_MULT          2ULL
#define _PyJIT_WORK_DEFER_STEP          1024u
#define _PyJIT_SWITCH_BOUNDARY_WORDS     160u
#define _PyJIT_SWITCH_BOUNDARY_BLKS      256u
#define _PyJIT_SWITCH_BOUNDARY_HOT        16u
#define _PyJIT_WARMUP_MAX_MULT_LOOP        6u
#define _PyJIT_WARMUP_MAX_MULT_BAND0       8u
#define _PyJIT_WARMUP_MAX_MULT_BAND2      12u
#define _PyJIT_WARMUP_MAX_MULT_SLOW       24u

/* ---- Unified JitBudget & per-code CompileInvestment ledger ---- */

#define JIT_POLICY_MAX_INTERPS      16
#define JIT_POLICY_EXEC_COST_SLOTS  256
#define JIT_INTERPRET_SITE_SLOTS    8u

enum {
    JIT_INTERP_SITE_EMPTY    = 0u,
    JIT_INTERP_SITE_COUNTING = 1u,
    JIT_INTERP_SITE_REPAIRED = 2u,
    JIT_INTERP_SITE_SILENCED = 3u,
};

typedef struct {
    uint32_t word_idx;
    uint16_t hits;
    uint8_t  state;
    uint8_t  repaired_compiles;
} JitInterpretSite;

typedef struct {
    uint32_t start_heat;
    uint32_t start_entries;
    PyTime_t start_ns;
} JitWarmupWindow;

typedef enum {
    JIT_EXIT_HEALTH_MISS      = 0,
    JIT_EXIT_HEALTH_DIVERT    = 1,
    JIT_EXIT_HEALTH_INTERPRET = 2,
    JIT_EXIT_HEALTH_KINDS     = 3,
} JitExitHealthKind;

typedef struct {
    uint32_t unrepaired_exits;
    uint32_t window_hits;
    PyTime_t window_start_ns;
    uint8_t  healthy_windows;
} JitExitHealthWindow;

typedef struct {
    uintptr_t exec_key;
    uint32_t  total_compile_us;
    uint32_t  last_compile_us;
    uint16_t  last_blocks;
    uint8_t   has_active_loop;   /* 0 = unknown, 1 = inactive, 2 = active */
    uint8_t   last_effort;
    uint8_t   effort_promoted;   /* 1 once burst/size-downgraded unit promoted */
    uint8_t   interpret_repairs; /* bounded interpret-exit repairs granted */
    uint8_t   miss_repairs;      /* bounded miss repairs granted */
    uint8_t   divert_repairs;    /* bounded divert repairs granted */
    uint8_t   inlined_miss_repairs; /* bounded inlined-callee miss repairs */
    uint8_t   unpruned_compile;  /* 1 once cold-branch pruning is disabled */
    uint8_t   disable_inline;    /* 1 once caller inlining is disabled */
    uint8_t   bonus_compile_cap; /* 1-shot recovery ceiling above hard_cap */
    uint8_t   callee_slow_tier;  /* 0 = normal, 1 = med slow, 2 = high slow */
    uint8_t   has_call_sites;    /* 1 if pre-expansion estimate saw calls */
    uint8_t   demotions;         /* number of times unit has been demoted */
    uint32_t  downgrade_storm_id;
    uint64_t  downgrade_interp_compiles;
    uint32_t  active_repairable_hits;
    uint32_t  silenced_interpret_hits;
    uint32_t  last_seen_heat;    /* exec->jit_heat watermark for jit_work */
    JitWarmupWindow warmup_window;
    JitExitHealthWindow exit_health[JIT_EXIT_HEALTH_KINDS];
    JitInterpretSite interpret_sites[JIT_INTERPRET_SITE_SLOTS];
} JitCompileInvestment;

typedef struct {
    int64_t  interp_id;
    uint8_t  in_use;
    uint8_t  spend_band;         /* current hysteretic spend band (0/1/2) */
    uint32_t storm_window_id;    /* increments each time spend_band enters >0 */
    PyTime_t budget_start_ns;    /* process-age monotonic anchor (JIT init) */
    uint64_t compile_ns;
    uint64_t storm_compile_ns;   /* outlier-capped spend for band detection */
    uint64_t jit_work;           /* deterministic executed-word work clock */
    uint64_t jit_spent;          /* cumulative deterministic compile cost */
    uint64_t jit_spent_loopfree; /* deterministic loop-free compile cost */
    uint64_t last_handoffs;      /* interp->ceval.jit_handoffs watermark */
    uint64_t compile_attempts;
    uint64_t compile_successes;
    uint64_t compile_recompiles;
    uint64_t effort_counts[3];
    JitCompileInvestment exec_costs[JIT_POLICY_EXEC_COST_SLOTS];
} JitBudget;

typedef struct {
    int64_t    interp_id;
    uint8_t    in_use;
    PyTime_t   budget_start_ns;
    JitBudget *budget;
} JitBudgetSlot;

/* Lazily heap-allocated per-interpreter spend ledgers (avoids 609 KiB of
 * static BSS and a 39 KiB eager memset during interpreter startup). */
static JitBudgetSlot jit_policy_spend[JIT_POLICY_MAX_INTERPS];

static inline void
policy_anchor_budget_clock(JitBudget *s)
{
    if (s != NULL && s->budget_start_ns <= 0) {
        PyTime_t now_ns = 0;
        if (PyTime_MonotonicRaw(&now_ns) == 0 && now_ns > 0) {
            s->budget_start_ns = now_ns;
        }
    }
}

static JitBudgetSlot *
policy_slot_find(const PyInterpreterState *interp, int create)
{
    if (interp == NULL) {
        return NULL;
    }
    int64_t id = interp->id;
    if (id == 0) {
        JitBudgetSlot *slot0 = &jit_policy_spend[0];
        if (!slot0->in_use && create) {
            slot0->interp_id = 0;
            slot0->in_use = 1;
            slot0->budget_start_ns = 0;
        }
        return slot0->in_use ? slot0 : NULL;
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
    JitBudgetSlot *slot = &jit_policy_spend[free_idx];
    slot->interp_id = id;
    slot->in_use = 1;
    slot->budget_start_ns = 0;
    return slot;
}

static JitBudget *
policy_spend_find(const PyInterpreterState *interp, int create)
{
    JitBudgetSlot *slot = policy_slot_find(interp, create);
    if (slot == NULL) {
        return NULL;
    }
    if (slot->budget == NULL) {
        if (!create) {
            return NULL;
        }
        JitBudget *s = (JitBudget *)PyMem_RawCalloc(1, sizeof(JitBudget));
        if (s == NULL) {
            return NULL;
        }
        s->interp_id = slot->interp_id;
        s->in_use = 1;
        s->budget_start_ns = slot->budget_start_ns;
        policy_anchor_budget_clock(s);
        slot->budget = s;
    }
    return slot->budget;
}

static inline size_t
policy_exec_cost_slot(const _PyCodeExec *exec)
{
    uintptr_t u = (uintptr_t)exec;
    return (size_t)(((u >> 4) ^ (u >> 11)) & (JIT_POLICY_EXEC_COST_SLOTS - 1));
}

#define JIT_POLICY_EXEC_COST_WAYS   4u

static JitCompileInvestment *
policy_exec_cost_lookup(JitBudget *spend, const _PyCodeExec *exec,
                        int create)
{
    if (spend == NULL || exec == NULL) {
        return NULL;
    }
    uintptr_t key = (uintptr_t)exec;
    size_t base = policy_exec_cost_slot(exec);
    JitCompileInvestment *free_slot = NULL;
    for (uint32_t w = 0; w < JIT_POLICY_EXEC_COST_WAYS; w++) {
        size_t idx = (base + w) & (JIT_POLICY_EXEC_COST_SLOTS - 1);
        JitCompileInvestment *slot = &spend->exec_costs[idx];
        if (slot->exec_key == key) {
            /* A recycled address with jit_compiles == 0, jit_est_mult == 0,
             * and fresh cold heat (<= 1) belongs to a new code object, not an
             * older compiled unit or an in-flight warmup-rate probe. */
            if (exec->jit_compiles == 0 && exec->jit_est_mult == 0 &&
                exec->jit_heat <= 1u)
            {
                if (!create) {
                    return NULL;
                }
                memset(slot, 0, sizeof(*slot));
                slot->exec_key = key;
            }
            return slot;
        }
        if (slot->exec_key == 0 && free_slot == NULL) {
            free_slot = slot;
        }
    }
    if (!create) {
        return NULL;
    }
    /* Prefer an empty way; otherwise evict a probe-only (uncompiled) entry
     * before displacing a compiled unit's investment ledger. */
    JitCompileInvestment *dst = free_slot;
    if (dst == NULL) {
        for (uint32_t w = 0; w < JIT_POLICY_EXEC_COST_WAYS; w++) {
            size_t idx = (base + w) & (JIT_POLICY_EXEC_COST_SLOTS - 1);
            JitCompileInvestment *slot = &spend->exec_costs[idx];
            if (slot->total_compile_us == 0 && slot->demotions == 0) {
                dst = slot;
                break;
            }
        }
    }
    if (dst == NULL) {
        dst = &spend->exec_costs[base];
    }
    memset(dst, 0, sizeof(*dst));
    dst->exec_key = key;
    return dst;
}

static uint32_t compile_spend_band(const PyInterpreterState *interp);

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
    JitBudget *s = policy_spend_find(interp, 0);
    const JitCompileInvestment *ec = policy_exec_cost_lookup(s, exec, 0);
    if (ec != NULL && ec->has_active_loop != 0) {
        return ec->has_active_loop == 2;
    }
    return 1;
}

/* Single per-code compile budget enforced across all recompile triggers:
 * replaces the legacy 5-way additive escape hatches (which allowed up to 12
 * compiles per code object) with one hard cap scaled by JitBudget spend band. */
static uint32_t
policy_exec_compile_cap(const PyInterpreterState *interp,
                        const _PyCodeExec *exec,
                        int allow_repair_reserve)
{
    int default_on = (interp != NULL &&
                      interp->ceval.jit_config.jit == _PyJIT_ON &&
                      !interp->ceval.jit_config.jit_tier1_explicit &&
                      interp->ceval.jit_warmup >= _PyJIT_WARMUP);
    if (!default_on) {
        /* Test modes (jit=always or explicit low warmup) keep the full cap
         * plus 1 miss-repair slot so cap/deopt tests stay deterministic. */
        return _PyJIT_MAX_COMPILES +
               ((exec != NULL && exec->jit_miss_recompiles > 0) ? 1u : 0u);
    }
    uint32_t spend = compile_spend_band(interp);
    int has_loop = exec_has_active_loop(interp, exec);
    uint32_t cap;
    if (spend >= 2u) {
        cap = allow_repair_reserve ? 2u : 1u;
    }
    else if (spend >= 1u) {
        if (has_loop) {
            cap = allow_repair_reserve ? 3u : 2u;
        }
        else {
            cap = allow_repair_reserve ? 2u : 1u;
        }
    }
    else {
        cap = allow_repair_reserve
            ? (_PyJIT_MAX_COMPILES_ON + 1u)
            : _PyJIT_MAX_COMPILES_ON;
    }
    if (allow_repair_reserve && exec != NULL) {
        JitBudget *s = policy_spend_find(interp, 0);
        const JitCompileInvestment *ec = policy_exec_cost_lookup(s, exec, 0);
        if (ec != NULL && (uint32_t)ec->bonus_compile_cap > cap) {
            cap = (uint32_t)ec->bonus_compile_cap;
        }
    }
    return cap;
}

void
_PyJitPolicy_InitInterpreter(const PyInterpreterState *interp)
{
    JitBudgetSlot *slot = policy_slot_find(interp, 1);
    if (slot != NULL) {
        PyTime_t now_ns = 0;
        if (PyTime_MonotonicRaw(&now_ns) != 0 || now_ns <= 0) {
            now_ns = 0;
        }
        slot->budget_start_ns = now_ns;
        if (slot->budget != NULL) {
            /* Keep startup allocation-free; free any stale budget from a
             * recycled interpreter id so it reallocates lazily on first compile. */
            PyMem_RawFree(slot->budget);
            slot->budget = NULL;
        }
    }
}

void
_PyJitPolicy_FiniInterpreter(const PyInterpreterState *interp)
{
    JitBudgetSlot *slot = policy_slot_find(interp, 0);
    if (slot != NULL) {
        if (slot->budget != NULL) {
            PyMem_RawFree(slot->budget);
            slot->budget = NULL;
        }
        slot->in_use = 0;
        slot->budget_start_ns = 0;
        slot->interp_id = 0;
    }
}

uint64_t
_PyJitPolicy_MethodCompileNs(const PyInterpreterState *interp)
{
    const JitBudget *s = policy_spend_find(interp, 0);
    return s != NULL ? s->compile_ns : 0ULL;
}

void
_PyJitPolicy_WorkBudgetStats(const PyInterpreterState *interp,
                             uint64_t *work_out,
                             uint64_t *spent_out)
{
    const JitBudget *s = policy_spend_find(interp, 0);
    if (work_out != NULL) {
        *work_out = s != NULL ? s->jit_work : 0ULL;
    }
    if (spent_out != NULL) {
        *spent_out = s != NULL ? s->jit_spent : 0ULL;
    }
}

/* Saturated (x * x) >> shift preventing uint64_t overflow for x >= 2^32. */
static inline uint64_t
policy_sat_square_div(uint64_t x, unsigned shift)
{
    if (x >= (UINT64_C(1) << 32)) {
        return UINT64_MAX;
    }
    return (x * x) >> shift;
}

static inline uint64_t
policy_compile_work_cost(const _PyCodeExec *exec,
                         uint32_t blocks,
                         _PyJitCompileEffort effort)
{
    uint32_t units = blocks;
    if (units == 0u && exec != NULL) {
        units = exec->jit_est_blocks > 0u
            ? (uint32_t)exec->jit_est_blocks
            : exec->nwords * 2u;
    }
    if (units < 8u) {
        units = 8u;
    }
    uint64_t per_unit = _PyJIT_WORK_COST_NORMAL;
    if (effort == _PyJIT_EFFORT_COMPACT) {
        per_unit = _PyJIT_WORK_COST_COMPACT;
    }
    else if (effort == _PyJIT_EFFORT_FULL) {
        per_unit = _PyJIT_WORK_COST_FULL;
    }
    return (uint64_t)units * per_unit;
}

/* Advance deterministic executed-word work clock from compiled handoffs and
 * uncompiled warmup progress on `exec`. */
static void
policy_advance_work(const PyInterpreterState *interp,
                    JitBudget *s,
                    const _PyCodeExec *exec,
                    JitCompileInvestment *ec)
{
    if (interp == NULL || s == NULL) {
        return;
    }
    uint64_t handoffs = interp->ceval.jit_handoffs;
    if (handoffs > s->last_handoffs) {
        uint64_t dh = handoffs - s->last_handoffs;
        s->last_handoffs = handoffs;
        uint64_t add = dh * _PyJIT_WORK_PER_HANDOFF;
        s->jit_work = (s->jit_work <= UINT64_MAX - add)
            ? (s->jit_work + add) : UINT64_MAX;
    }
    if (exec == NULL) {
        return;
    }
    uint32_t heat = exec->jit_heat;
    uint32_t delta = 0u;
    if (ec != NULL) {
        delta = (heat >= ec->last_seen_heat)
            ? (heat - ec->last_seen_heat) : heat;
        ec->last_seen_heat = heat;
    }
    else {
        delta = heat;
    }
    if (delta == 0u) {
        return;
    }
    uint32_t span = exec->nwords;
    if (span > _PyJIT_WORK_PATH_MAX) {
        span = _PyJIT_WORK_PATH_MAX;
    }
    else if (span < _PyJIT_WORK_PATH_MIN) {
        span = _PyJIT_WORK_PATH_MIN;
    }
    uint64_t add = (uint64_t)delta * (uint64_t)span;
    s->jit_work = (s->jit_work <= UINT64_MAX - add)
        ? (s->jit_work + add) : UINT64_MAX;
}

/* Deterministic cold-start work-budget gate for initial loop-free compiles:
 * - Active-loop methods always pass (loop-first priority).
 * - Tiny clean leaves (<= 24 words, cost mult <= 1, <= 72 est blocks) and
 *   small functions (<= 48 words, <= 128 est blocks) during initial small-script
 *   startup (< 10 total compiles) pass cleanly.
 * - Proven EXIT_SWITCH boundary helpers (<= 160 words, <= 256 est blocks) get
 *   2x work-budget headroom so compiled call graphs close cleanly.
 * - Larger cold loop-free functions (and post-startup loop-free compiles) wait
 *   until the saturated quadratic work budget (`grace + jit_work^2 / 2^28`)
 *   covers their deterministic compile cost, preventing 2to3-style cold-start
 *   storms without 16x-32x trickle-compile inflation. */
static int
policy_work_budget_allows(const PyInterpreterState *interp,
                          const JitBudget *s,
                          const _PyCodeExec *exec,
                          int has_active_loop,
                          uint32_t est_blocks)
{
    if (s == NULL || exec == NULL) {
        return 1;
    }
    /* Loop-first priority: small and medium active-loop kernels amortize
     * compilation within a single invocation and always compile eagerly
     * (aligned with estimate_warmup_mult()'s 450-block active-loop ceiling).
     * Very large cold loops (> 450 est blocks) past initial startup still
     * respect the deterministic work budget / self-payback gate so cold
     * short processes (e.g. 2to3) do not burn 8-11 ms on one-shot mega-loops. */
    if (has_active_loop &&
        (est_blocks <= 450u ||
         (interp != NULL && interp->ceval.jit_compiles < 6ULL)))
    {
        return 1;
    }
    if (!has_active_loop &&
        exec->nwords <= _PyJIT_TINY_CALL_METHOD_WORDS &&
        exec->jit_est_mult <= 1u &&
        est_blocks <= _PyJIT_TINY_HELPER_MAX_BLOCKS)
    {
        return 1;
    }
    if (interp != NULL &&
        interp->ceval.jit_compiles < 6ULL &&
        exec->nwords <= 64u &&
        est_blocks <= 192u)
    {
        return 1;
    }
    _PyJitCompileEffort est_eff = has_active_loop
        ? (est_blocks >= _PyJIT_EFFORT_LOOP_COMPACT_BLKS
           ? _PyJIT_EFFORT_COMPACT : _PyJIT_EFFORT_NORMAL)
        : (est_blocks >= _PyJIT_EFFORT_LF_COMPACT_BLKS
           ? _PyJIT_EFFORT_COMPACT
           : ((est_blocks >= _PyJIT_EFFORT_LF_NORMAL_BLKS ||
               compile_spend_band(interp) >= 1u)
              ? _PyJIT_EFFORT_NORMAL : _PyJIT_EFFORT_FULL));
    uint64_t cost = policy_compile_work_cost(exec, est_blocks, est_eff);

    /* Self-amortized break-even: a single hot function that has already
     * executed >= 2x its own deterministic compile cost in interpreted words
     * earns admission regardless of global cold-start pressure. */
    uint32_t span = exec->nwords;
    if (span > _PyJIT_WORK_PATH_MAX) {
        span = _PyJIT_WORK_PATH_MAX;
    }
    else if (span < _PyJIT_WORK_PATH_MIN) {
        span = _PyJIT_WORK_PATH_MIN;
    }
    uint64_t self_payback = cost <= (UINT64_MAX / 2ULL) ? (cost * 2ULL) : UINT64_MAX;
    if ((uint64_t)exec->jit_heat * (uint64_t)span >= self_payback) {
        return 1;
    }

    uint8_t sw_hits = FT_ATOMIC_LOAD_UINT8_RELAXED(exec->jit_switch_boundary);
    int is_boundary = (sw_hits > 0u &&
                       exec->nwords <= _PyJIT_SWITCH_BOUNDARY_WORDS &&
                       est_blocks <= _PyJIT_SWITCH_BOUNDARY_BLKS);
    uint64_t quad = policy_sat_square_div(s->jit_work, _PyJIT_WORK_BUDGET_SHIFT);
    uint64_t budget = (quad <= UINT64_MAX - _PyJIT_WORK_GRACE_LOOPFREE)
        ? (_PyJIT_WORK_GRACE_LOOPFREE + quad) : UINT64_MAX;
    if (is_boundary) {
        budget = (budget <= UINT64_MAX / _PyJIT_WORK_BOUNDARY_MULT)
            ? (budget * _PyJIT_WORK_BOUNDARY_MULT) : UINT64_MAX;
    }
    uint64_t prior_spent = s->jit_spent_loopfree;
    if (!is_boundary && interp != NULL &&
        interp->ceval.jit_compiles >= _PyJIT_WORK_SMALL_GRACE_CMPS)
    {
        uint64_t loop_half = (s->jit_spent - s->jit_spent_loopfree) >> 1;
        prior_spent = (prior_spent <= UINT64_MAX - loop_half)
            ? (prior_spent + loop_half) : UINT64_MAX;
    }
    return (prior_spent <= UINT64_MAX - cost) &&
           (prior_spent + cost <= budget);
}

/* Refresh and return the interpreter's hysteretic compile-spend band (0/1/2)
 * from process-age compile-time ratio (compile_ns / elapsed_since_jit_init_ns)
 * and tiered OR-based count / compile-time / live-bytes triggers. */
static uint32_t
compile_spend_band(const PyInterpreterState *interp)
{
    if (interp == NULL) {
        return 0u;
    }
    JitBudget *s = policy_spend_find(interp, 0);
    if (s == NULL || s->compile_ns == 0 || s->budget_start_ns <= 0) {
        return 0u;
    }
    uint64_t live_emitted = interp->ceval.jit_live_hot_bytes +
                            interp->ceval.jit_live_cold_bytes;
    uint64_t compiles = interp->ceval.jit_compiles;

    uint64_t storm_ns = s->storm_compile_ns > 0 ? s->storm_compile_ns : s->compile_ns;
    PyTime_t now_ns = 0;
    uint64_t elapsed_ns = s->compile_ns;
    if (PyTime_MonotonicRaw(&now_ns) == 0 && now_ns > s->budget_start_ns) {
        uint64_t wall_ns = (uint64_t)(now_ns - s->budget_start_ns);
        if (wall_ns > elapsed_ns) {
            elapsed_ns = wall_ns;
        }
    }
    uint64_t ratio_permille = (elapsed_ns > 0)
        ? ((storm_ns <= (UINT64_MAX / 1000ULL))
           ? (storm_ns * 1000ULL) / elapsed_ns
           : storm_ns / (elapsed_ns / 1000ULL + 1ULL))
        : 0ULL;

    uint8_t cur = s->spend_band;
    uint8_t next = cur;

    int past_med_grace =
        compiles >= _PyJIT_SPEND_GRACE_COMPILES ||
        (compiles >= _PyJIT_SPEND_GRACE_TIME_COMPILES &&
         storm_ns >= _PyJIT_SPEND_GRACE_COMPILE_NS);
    int past_high_grace =
        compiles >= _PyJIT_SPEND_COMPILES_HIGH ||
        (compiles >= _PyJIT_SPEND_TIME_COMPILES_HIGH &&
         storm_ns >= _PyJIT_SPEND_COMPILE_NS_HIGH);
    int high_volume_med =
        compiles >= _PyJIT_SPEND_BACKSTOP_CMP_MED ||
        live_emitted >= _PyJIT_SPEND_BACKSTOP_BYTES_MED;
    int high_volume_high =
        compiles >= _PyJIT_SPEND_BACKSTOP_CMP_HIGH ||
        live_emitted >= _PyJIT_SPEND_BACKSTOP_BYTES_HIGH;

    /* High band (2): enter on heavy short-process or high-volume storm; exit
     * smoothly via hysteresis once elapsed time amortizes compile ratio. */
    int want_high =
        (past_high_grace && ratio_permille >= _PyJIT_SPEND_RATIO_HIGH_ENTER) ||
        (live_emitted >= _PyJIT_SPEND_BYTES_HIGH &&
         ratio_permille >= _PyJIT_SPEND_RATIO_HIGH_BYTES) ||
        (high_volume_high &&
         ratio_permille >= _PyJIT_SPEND_BACKSTOP_RATIO_HIGH);
    int keep_high =
        cur >= 2u &&
        ((past_high_grace && ratio_permille >= _PyJIT_SPEND_RATIO_HIGH_EXIT) ||
         (live_emitted >= _PyJIT_SPEND_BYTES_HIGH &&
          ratio_permille >= _PyJIT_SPEND_RATIO_HIGH_EXIT) ||
         (high_volume_high &&
          ratio_permille >= _PyJIT_SPEND_BACKSTOP_EXIT_HIGH));

    /* Medium band (1): enter promptly once past the small grace floor if
     * compile spend consumes >= 7.5% of process age, OR live code >= 384 KiB
     * at >= 6%, OR high-volume backstop >= 5%; exit cleanly once amortized
     * below 5.0% (or 3.5% under extreme volume). */
    int want_med =
        (past_med_grace && ratio_permille >= _PyJIT_SPEND_RATIO_MED_ENTER) ||
        (live_emitted >= _PyJIT_SPEND_BYTES_MED &&
         ratio_permille >= _PyJIT_SPEND_RATIO_MED_BYTES) ||
        (high_volume_med &&
         ratio_permille >= _PyJIT_SPEND_BACKSTOP_RATIO_MED);
    int keep_med =
        cur >= 1u &&
        ((past_med_grace && ratio_permille >= _PyJIT_SPEND_RATIO_MED_EXIT) ||
         (live_emitted >= _PyJIT_SPEND_BYTES_MED &&
          ratio_permille >= _PyJIT_SPEND_RATIO_MED_EXIT) ||
         (high_volume_med &&
          ratio_permille >= _PyJIT_SPEND_BACKSTOP_EXIT_MED));

    if (want_high || keep_high) {
        next = 2u;
    }
    else if (want_med || keep_med) {
        next = 1u;
    }
    else {
        next = 0u;
    }
    if (cur == 0u && next > 0u) {
        s->storm_window_id++;
        if (s->storm_window_id == 0u) {
            s->storm_window_id = 1u;
        }
    }
    s->spend_band = next;
    return (uint32_t)next;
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
    JitBudget *s = policy_spend_find(interp, 1);
    if (s == NULL) {
        return;
    }
    /* Fallback anchor if _PyJitPolicy_InitInterpreter did not run yet. */
    if (s->budget_start_ns <= 0) {
        PyTime_t now_ns = 0;
        if (PyTime_MonotonicRaw(&now_ns) == 0 && now_ns > 0) {
            PyTime_t c_ns = compile_ns > (uint64_t)INT64_MAX
                ? (PyTime_t)INT64_MAX : (PyTime_t)compile_ns;
            s->budget_start_ns = now_ns > c_ns ? (now_ns - c_ns) : 1;
        }
    }
    s->compile_ns += compile_ns;
    /* Cap an isolated giant function's contribution to storm_compile_ns so one
     * cold/one-shot mega-function cannot slam small/medium hot functions into
     * Band 2 while genuine multi-function compile storms still trigger cleanly. */
    uint64_t storm_add = compile_ns;
    if (storm_add > _PyJIT_SPEND_SINGLE_CAP_NS &&
        ((exec != NULL && exec->nwords >= _PyJIT_SPEND_SINGLE_CAP_WORDS) ||
         expanded_blocks >= _PyJIT_SPEND_SINGLE_CAP_BLOCKS))
    {
        storm_add = _PyJIT_SPEND_SINGLE_CAP_NS;
    }
    s->storm_compile_ns += storm_add;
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
        JitCompileInvestment *ec = policy_exec_cost_lookup(s, exec, 1);
        int has_loop = exec_has_active_loop(interp, exec);
        uint64_t work_cost = policy_compile_work_cost(exec, expanded_blocks, effort);
        s->jit_spent = (s->jit_spent <= UINT64_MAX - work_cost)
            ? (s->jit_spent + work_cost) : UINT64_MAX;
        if (!has_loop) {
            s->jit_spent_loopfree = (s->jit_spent_loopfree <= UINT64_MAX - work_cost)
                ? (s->jit_spent_loopfree + work_cost) : UINT64_MAX;
        }
        if (ec != NULL) {
            uint64_t us = compile_ns / 1000ULL;
            uint32_t us32 = us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
            ec->last_compile_us = us32;
            uint64_t tot = (uint64_t)ec->total_compile_us + (uint64_t)us32;
            ec->total_compile_us = tot > UINT32_MAX ? UINT32_MAX : (uint32_t)tot;
            ec->last_blocks = expanded_blocks > UINT16_MAX
                ? UINT16_MAX : (uint16_t)expanded_blocks;
            ec->last_effort = (uint8_t)effort;
            if (succeeded) {
                /* Fresh compiled unit starts with clean per-kind exit-health windows. */
                memset(ec->exit_health, 0, sizeof(ec->exit_health));
                ec->active_repairable_hits = 0u;
                ec->silenced_interpret_hits = 0u;
                ec->last_seen_heat = 0u;
            }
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
static uint8_t
policy_exec_callee_slow_tier(const PyInterpreterState *interp,
                             const _PyCodeExec *exec)
{
    JitBudget *s = policy_spend_find(interp, 0);
    const JitCompileInvestment *ec = policy_exec_cost_lookup(s, exec, 0);
    return ec != NULL ? ec->callee_slow_tier : 0u;
}

/* Anchor an in-invocation warmup sampling window on a cold looping function
 * once heat crosses _PyJIT_RATE_PROBE_HEAT. */
static void
policy_warmup_window_start(JitCompileInvestment *ec, const _PyCodeExec *exec)
{
    if (ec == NULL || exec == NULL || !exec->jit_has_loop ||
        ec->warmup_window.start_ns > 0)
    {
        return;
    }
    PyTime_t now_ns = 0;
    if (PyTime_MonotonicRaw(&now_ns) == 0 && now_ns > 0) {
        ec->warmup_window.start_ns = now_ns;
        ec->warmup_window.start_heat = exec->jit_heat;
        ec->warmup_window.start_entries = _PyJit_WarmupEntries(exec);
    }
}

/* Return 1 only when [start_heat, jit_heat] was overwhelmingly accumulated by
 * in-invocation loop backedges (low entry count, high backedge/entry ratio) so
 * wall-clock elapsed_ns / delta_events reflects loop-body cost rather than
 * inter-call arrival gaps spent in external callers. */
static int
policy_warmup_window_is_inloop(const _PyCodeExec *exec,
                               const JitCompileInvestment *ec,
                               uint64_t delta_events)
{
    if (exec == NULL || ec == NULL || !exec->jit_has_loop ||
        ec->has_active_loop != 2u)
    {
        return 0;
    }
    uint32_t cur_entries = _PyJit_WarmupEntries(exec);
    if (cur_entries < ec->warmup_window.start_entries) {
        return 0;
    }
    uint32_t entries_delta = cur_entries - ec->warmup_window.start_entries;
    if ((uint64_t)entries_delta > delta_events ||
        entries_delta > _PyJIT_RATE_MAX_ENTRIES_DELTA)
    {
        return 0;
    }
    uint64_t backedge_delta = delta_events - (uint64_t)entries_delta;
    uint64_t entry_denom = entries_delta > 0u ? (uint64_t)entries_delta : 1ULL;
    return backedge_delta >= (uint64_t)_PyJIT_RATE_MIN_BACKEDGE_RATIO * entry_denom;
}

/* Measure ns_per_event across [start_heat, exec->jit_heat] for a call-bearing
 * looping function and classify callee/C-extension dominance (0/1/2).  Always
 * clears callee_slow_tier to 0 when the window was not in-invocation
 * backedge-dominated so inter-call gaps never trigger false deferral. */
static uint8_t
policy_sample_callee_slow_tier(JitCompileInvestment *ec,
                               const _PyCodeExec *exec)
{
    if (ec == NULL || exec == NULL || !ec->has_call_sites || !exec->jit_has_loop) {
        if (ec != NULL) {
            ec->callee_slow_tier = 0u;
        }
        return 0u;
    }
    if (ec->warmup_window.start_ns <= 0 ||
        exec->jit_heat < ec->warmup_window.start_heat + _PyJIT_RATE_MIN_DELTA)
    {
        return ec->callee_slow_tier;
    }
    uint64_t delta_events = (uint64_t)(exec->jit_heat - ec->warmup_window.start_heat);
    PyTime_t now_ns = 0;
    if (PyTime_MonotonicRaw(&now_ns) != 0 || now_ns <= ec->warmup_window.start_ns) {
        ec->callee_slow_tier = 0u;
        return 0u;
    }
    int inloop = policy_warmup_window_is_inloop(exec, ec, delta_events);
    uint64_t elapsed_ns = (uint64_t)(now_ns - ec->warmup_window.start_ns);
    ec->warmup_window.start_ns = now_ns;
    ec->warmup_window.start_heat = exec->jit_heat;
    ec->warmup_window.start_entries = _PyJit_WarmupEntries(exec);
    if (!inloop) {
        ec->callee_slow_tier = 0u;
        return 0u;
    }
    uint64_t ns_per_event = elapsed_ns / delta_events;
    if (ns_per_event >= _PyJIT_CALLEE_SLOW_HIGH_NS) {
        ec->callee_slow_tier = 2u;
    }
    else if (ns_per_event >= _PyJIT_CALLEE_SLOW_MED_NS) {
        ec->callee_slow_tier = 1u;
    }
    else {
        ec->callee_slow_tier = 0u;
    }
    return ec->callee_slow_tier;
}

static uint64_t
pressure_scaled_warmup(const PyInterpreterState *interp,
                       const _PyCodeExec *exec,
                       uint64_t base_warmup)
{
    uint64_t live_hot = interp->ceval.jit_live_hot_bytes;
    uint32_t spend = compile_spend_band(interp);
    int has_loop = exec_has_active_loop(interp, exec);
    uint8_t slow_tier = policy_exec_callee_slow_tier(interp, exec);
    uint8_t sw_hits = FT_ATOMIC_LOAD_UINT8_RELAXED(exec->jit_switch_boundary);

    uint32_t mult = 1u;

    /* Small helpers (<= 48 words, bounded predicted blocks, not C-dominated)
     * compile cheaply (<0.5 ms) and eliminate JIT <-> interpreter EXIT_SWITCH
     * ping-pong with compiled callers. */
    if (exec->nwords <= _PyJIT_SMALL_METHOD_WORDS &&
        exec->jit_est_blocks <= _PyJIT_SMALL_HELPER_MAX_BLOCKS &&
        slow_tier == 0u)
    {
        uint32_t small_mult = 2u;
        if (exec->jit_est_mult <= 1u) {
            small_mult = 1u;
            if (has_loop) {
                if (spend >= 2u || live_hot >= _PyJIT_HOT_PRESSURE_MED) {
                    small_mult = 2u;
                }
            }
            else if (spend >= 1u || live_hot >= _PyJIT_HOT_PRESSURE_MED) {
                small_mult = 2u;
            }
        }
        else if (live_hot >= _PyJIT_HOT_PRESSURE_HIGH ||
                 (spend >= 2u &&
                  (exec->nwords > _PyJIT_TINY_HELPER_WORDS ||
                   exec->jit_est_blocks > _PyJIT_TINY_HELPER_MAX_BLOCKS)))
        {
            small_mult = 4u;
        }
        mult = small_mult;
    }
    else {
        uint32_t scale_unit = has_loop
            ? _PyJIT_LARGE_LOOP_SCALE_WORDS : _PyJIT_LOOPFREE_SCALE_WORDS;
        if (exec->nwords > scale_unit) {
            mult = (exec->nwords + scale_unit - 1u) / scale_unit;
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

        /* Bounded scaling under code-cache pressure or elevated spend: keep the
         * hot working set inside the 2 MiB THP / L2 budget without inflating
         * warmups to 16x-32x trickle-compile time bombs. Cold-start loop-free
         * protection is enforced deterministically by policy_work_budget_allows(). */
        if (live_hot >= _PyJIT_HOT_PRESSURE_HIGH) {
            mult *= 4u;
        }
        else if (live_hot >= _PyJIT_HOT_PRESSURE_MED) {
            mult *= 2u;
        }
        if (spend >= 2u) {
            mult = has_loop
                ? (exec->jit_est_mult >= 2u ? mult * 2u : mult + 1u)
                : (mult * 3u);
        }
        else if (spend >= 1u && (!has_loop || exec->jit_est_mult >= 2u)) {
            mult = has_loop ? (mult + 1u) : (mult * 2u);
        }
        if (spend >= 1u &&
            (exec->nwords > _PyJIT_GIANT_METHOD_WORDS ||
             exec->jit_est_blocks > _PyJIT_GIANT_EST_BLOCKS))
        {
            mult *= 2u;
        }

        if (slow_tier >= 2u) {
            mult *= _PyJIT_CALLEE_SLOW_HIGH_MULT;
        }
        else if (slow_tier == 1u) {
            mult *= _PyJIT_CALLEE_SLOW_MED_MULT;
        }

        uint32_t max_mult = has_loop
            ? _PyJIT_WARMUP_MAX_MULT_LOOP
            : (spend >= 2u ? _PyJIT_WARMUP_MAX_MULT_BAND2 : _PyJIT_WARMUP_MAX_MULT_BAND0);
        if (slow_tier >= 2u) {
            max_mult = _PyJIT_WARMUP_MAX_MULT_SLOW;
        }
        else if (slow_tier == 1u && max_mult < _PyJIT_WARMUP_MAX_MULT_BAND2) {
            max_mult = _PyJIT_WARMUP_MAX_MULT_BAND2;
        }
        if (mult > max_mult) {
            mult = max_mult;
        }
    }

    /* Boundary-aware call-graph closure: hot small/medium callees sitting
     * across a compiled <-> interpreted EXIT_SWITCH boundary receive priority
     * credit (strictly capping warmup, never penalizing methods that already
     * qualify for lower warmup such as active-loop kernels). */
    if (sw_hits > 0u && slow_tier == 0u &&
        exec->nwords <= _PyJIT_SWITCH_BOUNDARY_WORDS &&
        exec->jit_est_blocks <= _PyJIT_SWITCH_BOUNDARY_BLKS)
    {
        uint32_t bmult;
        if (exec->nwords <= _PyJIT_SMALL_METHOD_WORDS &&
            exec->jit_est_blocks <= _PyJIT_SMALL_HELPER_MAX_BLOCKS)
        {
            bmult = (live_hot >= _PyJIT_HOT_PRESSURE_HIGH ||
                     (spend >= 2u && sw_hits < _PyJIT_SWITCH_BOUNDARY_HOT))
                ? 2u : 1u;
        }
        else {
            bmult = (spend >= 2u || live_hot >= _PyJIT_HOT_PRESSURE_HIGH)
                ? 4u : 2u;
        }
        if (bmult < mult) {
            mult = bmult;
        }
    }
    return base_warmup * (uint64_t)mult;
}

/* Map pre-expansion compile estimate to a smooth warmup multiplier calibrated
 * against MJExpansionCost predicted_blocks: active-loop methods stay eager
 * (1x up to 450 predicted blocks), tiny clean leaf helpers and tiny OO
 * dispatch helpers (<= 16 words, <= 48 cost, <= 1 call, 0 generic fallbacks,
 * <= 2 polymorphic receiver sites) stay at 1x, and larger entry-driven methods
 * require heat proportional to predicted blocks and unstable sites. */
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
     * Keep tiny clean leaves (<= 48 cost, 0 calls, 0 unstable/generic) and
     * tiny OO helpers (<= 16 words, <= 48 predicted blocks, <= 1 call,
     * 0 generic fallbacks, <= 3 polymorphic receiver sites) at mult=1 so
     * inherited helpers like Task.hold / TaskState.packetPending compile
     * cleanly. */
    if (est->generic_fallbacks == 0 &&
        ((est->call_sites == 0 && est->unstable_sites == 0 && cost <= 48u) ||
         (nwords <= _PyJIT_TINY_CALL_METHOD_WORDS &&
          est->predicted_blocks <= 48u &&
          est->call_sites <= 1u &&
          est->unstable_sites <= 3u)))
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
 * (blocks), and prior compile duration on large units.  Under healthy spend
 * (spend == 0), hot miss/interpret repairs stay responsive; during an active
 * storm (spend >= 1), ALL recompile reasons respect compile-cost amortization
 * floors so large methods cannot thrash-rebuild during a burst. */
static uint64_t
cost_aware_recompile_threshold(const PyInterpreterState *interp,
                               const _PyCodeExec *exec,
                               const _PyJitUnit *unit,
                               uint64_t base_scaled)
{
    uint32_t spend = compile_spend_band(interp);
    int is_repair = (unit != NULL &&
                     (unit->stale_reason == _PyJIT_STALE_REASON_MISS ||
                      unit->stale_reason == _PyJIT_STALE_REASON_INTERPRET ||
                      unit->stale_reason == _PyJIT_STALE_REASON_DIVERT ||
                      unit->stale_nongated));
    uint64_t thresh;
    if (is_repair) {
        uint32_t repair_shift = 0u;
        if (unit->stale_reason == _PyJIT_STALE_REASON_MISS &&
            exec->jit_miss_recompiles > 1u)
        {
            repair_shift = (uint32_t)(exec->jit_miss_recompiles - 1u);
            if (repair_shift > 2u) {
                repair_shift = 2u;
            }
        }
        thresh = base_scaled << repair_shift;
        if (spend == 0u) {
            return thresh;
        }
    }
    else {
        uint32_t shift = (uint32_t)exec->jit_compiles;
        if (shift < 1u) {
            shift = 1u;
        }
        else if (shift > 4u) {
            shift = 4u;
        }
        thresh = base_scaled << shift;
    }

    int has_loop = exec_has_active_loop(interp, exec);
    JitBudget *s = policy_spend_find(interp, 0);
    const JitCompileInvestment *ec = policy_exec_cost_lookup(s, exec, 0);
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
    uint32_t time_min_blks = spend >= 1u
        ? _PyJIT_RECOMP_STORM_TIME_MIN_BLKS : _PyJIT_RECOMP_TIME_MIN_BLKS;
    uint32_t min_cost_us = spend >= 1u
        ? _PyJIT_RECOMP_STORM_MIN_COST_US : _PyJIT_RECOMP_MIN_COST_US;
    if (prev_blocks >= time_min_blks &&
        (spend >= 1u || !has_loop || prev_blocks >= _PyJIT_RECOMP_LOOP_MIN_BLKS) &&
        ec != NULL && ec->last_compile_us >= min_cost_us)
    {
        uint64_t time_floor = (uint64_t)ec->last_compile_us *
            (has_loop ? _PyJIT_RECOMP_HEAT_PER_US_LOOP
                      : _PyJIT_RECOMP_HEAT_PER_US_LOOPFREE);
        if (time_floor > thresh) {
            thresh = time_floor;
        }
    }
    if (unit != NULL && (unit->invalid & _PyJIT_DEMOTED) != 0 &&
        thresh < (uint64_t)_PyJIT_DEMOTE_COOLDOWN_HEAT)
    {
        thresh = (uint64_t)_PyJIT_DEMOTE_COOLDOWN_HEAT;
    }
    return thresh;
}

static _PyJitCompileEffort
apply_callee_effort_cap(_PyJitCompileEffort effort, uint8_t slow_tier)
{
    if (slow_tier >= 2u && effort > _PyJIT_EFFORT_COMPACT) {
        return _PyJIT_EFFORT_COMPACT;
    }
    if (slow_tier == 1u && effort > _PyJIT_EFFORT_NORMAL) {
        return _PyJIT_EFFORT_NORMAL;
    }
    return effort;
}

static _PyJitCompileEffort
effort_for_spend(uint32_t spend, int has_active_loop, uint32_t expanded_blocks)
{
    if (!has_active_loop) {
        if (expanded_blocks >= _PyJIT_EFFORT_LF_COMPACT_BLKS) {
            return _PyJIT_EFFORT_COMPACT;
        }
        if (spend >= 2u) {
            return expanded_blocks >= _PyJIT_EFFORT_LF_STORM_COMPACT
                ? _PyJIT_EFFORT_COMPACT : _PyJIT_EFFORT_NORMAL;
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

typedef struct {
    _PyJitCompileEffort selected;
    _PyJitCompileEffort target;
    uint8_t promotable;
} JitEffortPlan;

static inline int
is_giant_initial_candidate(const _PyCodeExec *exec, uint32_t expanded_blocks,
                           uint32_t spend)
{
    uint32_t min_words = spend >= 1u
        ? _PyJIT_GIANT_INIT_WORDS_STORM : _PyJIT_GIANT_INIT_WORDS_BAND0;
    uint32_t min_blocks = spend >= 1u
        ? _PyJIT_GIANT_INIT_BLOCKS_STORM : _PyJIT_GIANT_INIT_BLOCKS_BAND0;
    return (exec != NULL && exec->nwords >= min_words) ||
           expanded_blocks >= min_blocks;
}

/* Unified two-stage effort planner shared by _PyJitPolicy_SelectEffort() and
 * _PyJitPolicy_IsBurstDowngraded() so initial stratification, spend-band
 * throttling, and promotion eligibility can never diverge. */
static JitEffortPlan
policy_plan_effort(const PyInterpreterState *interp,
                   const _PyCodeExec *exec,
                   uint32_t expanded_blocks,
                   uint32_t loop_sites)
{
    JitEffortPlan plan = {
        .selected = _PyJIT_EFFORT_FULL,
        .target = _PyJIT_EFFORT_FULL,
        .promotable = 0u,
    };
    if (interp == NULL) {
        return plan;
    }
    /* Preserve full optimization under jit=always and custom test warmup
     * unless a synthetic CFG exceeds the giant-block ceiling. */
    if (!default_pressure_policy_active(interp)) {
        _PyJitCompileEffort e = expanded_blocks >= _PyJIT_EFFORT_ALWAYS_COMPACT
            ? _PyJIT_EFFORT_COMPACT : _PyJIT_EFFORT_FULL;
        plan.selected = e;
        plan.target = e;
        return plan;
    }

    int has_active_loop = (loop_sites > 0) &&
                          (exec == NULL || exec_has_active_loop(interp, exec));
    JitBudget *s = policy_spend_find(interp, 0);
    const JitCompileInvestment *ec = policy_exec_cost_lookup(s, exec, 0);
    uint8_t slow_tier = ec != NULL ? ec->callee_slow_tier : 0u;
    _PyJitCompileEffort target = apply_callee_effort_cap(
        effort_for_spend(0u, has_active_loop, expanded_blocks), slow_tier);
    plan.target = target;

    if (ec != NULL && (ec->effort_promoted || ec->miss_repairs > 0 ||
                       ec->interpret_repairs > 0 || ec->divert_repairs > 0)) {
        /* A unit that earned one-time promotion or is undergoing a repair
         * compile gets its healthy band-0 target effort in one shot instead
         * of downgrading to COMPACT and rebuilding again via BURST_PROMOTE. */
        plan.selected = target;
        return plan;
    }

    uint32_t spend = compile_spend_band(interp);
    _PyJitCompileEffort selected = apply_callee_effort_cap(
        effort_for_spend(spend, has_active_loop, expanded_blocks), slow_tier);
    if ((exec == NULL || exec->jit_compiles == 0) &&
        is_giant_initial_candidate(exec, expanded_blocks, spend) &&
        selected > _PyJIT_EFFORT_COMPACT)
    {
        selected = _PyJIT_EFFORT_COMPACT;
    }
    plan.selected = selected;
    plan.promotable = (selected < target &&
                       expanded_blocks < _PyJIT_EFFORT_ALWAYS_COMPACT)
        ? 1u : 0u;
    return plan;
}

_PyJitCompileEffort
_PyJitPolicy_SelectEffort(const PyInterpreterState *interp,
                          const _PyCodeExec *exec,
                          uint32_t expanded_blocks,
                          uint32_t loop_sites)
{
    return policy_plan_effort(interp, exec, expanded_blocks, loop_sites).selected;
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
    JitEffortPlan plan = policy_plan_effort(interp, exec, expanded_blocks,
                                            loop_sites);
    if (!plan.promotable || effort >= plan.target) {
        return 0;
    }
    JitBudget *s = policy_spend_find(interp, 1);
    JitCompileInvestment *ec = policy_exec_cost_lookup(s, exec, 1);
    if (ec != NULL && ec->effort_promoted) {
        return 0;
    }
    if (s != NULL && ec != NULL) {
        /* Record the storm window and post-compile interpreter count so
         * BURST_PROMOTE refuses to thrash while the same storm is still
         * actively compiling other functions. */
        ec->downgrade_storm_id = s->storm_window_id;
        ec->downgrade_interp_compiles = interp->ceval.jit_compiles + 1ULL;
    }
    return 1;
}

/* ---- Unified CompileInvestment recompile arbiter ---- */

static JitInterpretSite *
find_interpret_site(JitCompileInvestment *ec, uint32_t word_idx, int create)
{
    JitInterpretSite *free_slot = NULL;
    JitInterpretSite *evict_slot = NULL;
    for (uint32_t i = 0; i < JIT_INTERPRET_SITE_SLOTS; i++) {
        JitInterpretSite *st = &ec->interpret_sites[i];
        if (st->state != JIT_INTERP_SITE_EMPTY && st->word_idx == word_idx) {
            return st;
        }
        if (st->state == JIT_INTERP_SITE_EMPTY && free_slot == NULL) {
            free_slot = st;
        }
        else if (st->state == JIT_INTERP_SITE_SILENCED && evict_slot == NULL) {
            evict_slot = st;
        }
    }
    if (!create) {
        return NULL;
    }
    JitInterpretSite *dst = free_slot != NULL ? free_slot : evict_slot;
    if (dst == NULL) {
        dst = &ec->interpret_sites[word_idx & (JIT_INTERPRET_SITE_SLOTS - 1u)];
    }
    memset(dst, 0, sizeof(*dst));
    dst->word_idx = word_idx;
    dst->state = JIT_INTERP_SITE_COUNTING;
    return dst;
}

/* Declarative per-exit-kind health policy differentiating 100%-deterministic
 * permanent word diversions from probabilistic guard misses and sampled
 * interpret exits. */
typedef struct {
    uint32_t window_hits;
    uint64_t max_ns_loop;
    uint64_t max_ns_loopfree;
} JitExitHealthSpec;

static const JitExitHealthSpec HEALTH_SPEC_MISS = {
    .window_hits     = _PyJIT_DEMOTE_WINDOW_MISS,
    .max_ns_loop     = _PyJIT_DEMOTE_MAX_NS_LOOP,
    .max_ns_loopfree = _PyJIT_DEMOTE_MAX_NS_LOOPFREE,
};

static const JitExitHealthSpec HEALTH_SPEC_DIVERT = {
    .window_hits     = _PyJIT_DEMOTE_WINDOW_DIVERT,
    .max_ns_loop     = _PyJIT_DEMOTE_MAX_NS_DIVERT_LOOP,
    .max_ns_loopfree = _PyJIT_DEMOTE_MAX_NS_DIVERT_LOOPFREE,
};

static const JitExitHealthSpec HEALTH_SPEC_INTERPRET = {
    .window_hits     = _PyJIT_DEMOTE_WINDOW_INTERPRET,
    .max_ns_loop     = _PyJIT_DEMOTE_MAX_NS_LOOP,
    .max_ns_loopfree = _PyJIT_DEMOTE_MAX_NS_LOOPFREE,
};

/* Evaluate sustained post-cap / unrepairable exit rate for a live unit.
 * Returns _PyJIT_RECOMP_DEMOTE once a window proves an unprofitable exit storm
 * (with one cooldown retry when blocked only by a transient spend-band storm,
 * or permanent demotion after repair exhaustion), _PyJIT_RECOMP_SILENCE once
 * consecutive windows prove a harmless low exit rate, or _PyJIT_RECOMP_DENY
 * while still accumulating window evidence. */
static _PyJitRecompileAction
policy_evaluate_unit_health(const PyInterpreterState *interp,
                            const _PyCodeExec *exec,
                            JitCompileInvestment *ec,
                            JitExitHealthKind kind,
                            uint32_t stride,
                            const JitExitHealthSpec *spec,
                            int has_trace,
                            int allow_cooldown,
                            int32_t *backoff_out)
{
    if (ec == NULL || has_trace) {
        if (backoff_out != NULL) {
            *backoff_out = INT32_MAX;
        }
        return _PyJIT_RECOMP_SILENCE;
    }
    JitExitHealthWindow *hw = &ec->exit_health[kind];
    if (hw->unrepaired_exits < UINT32_MAX - stride) {
        hw->unrepaired_exits += stride;
    }
    else {
        hw->unrepaired_exits = UINT32_MAX;
    }
    if (hw->window_hits < UINT32_MAX - stride) {
        hw->window_hits += stride;
    }
    else {
        hw->window_hits = UINT32_MAX;
    }
    if (hw->window_start_ns <= 0) {
        PyTime_t now_ns = 0;
        if (PyTime_MonotonicRaw(&now_ns) == 0 && now_ns > 0) {
            hw->window_start_ns = now_ns;
        }
    }
    if (hw->window_hits < spec->window_hits) {
        return _PyJIT_RECOMP_DENY;
    }

    PyTime_t now_ns = 0;
    uint64_t elapsed_ns = 0ULL;
    if (PyTime_MonotonicRaw(&now_ns) == 0 && now_ns > hw->window_start_ns) {
        elapsed_ns = (uint64_t)(now_ns - hw->window_start_ns);
    }
    uint64_t ns_per_exit = hw->window_hits > 0
        ? (elapsed_ns / (uint64_t)hw->window_hits) : 0ULL;
    uint64_t max_ns = exec_has_active_loop(interp, exec)
        ? spec->max_ns_loop : spec->max_ns_loopfree;

    if (ns_per_exit <= max_ns ||
        (hw->unrepaired_exits >= _PyJIT_DEMOTE_HARD_EXITS &&
         ns_per_exit <= max_ns * 4ULL))
    {
        int use_cooldown = allow_cooldown && ec->demotions == 0u;
        if (ec->demotions < UINT8_MAX) {
            ec->demotions++;
        }
        hw->window_hits = 0u;
        hw->window_start_ns = 0;
        hw->healthy_windows = 0u;
        if (backoff_out != NULL) {
            *backoff_out = use_cooldown ? _PyJIT_DEMOTE_COOLDOWN_HEAT : INT32_MAX;
        }
        return _PyJIT_RECOMP_DEMOTE;
    }

    hw->window_start_ns = now_ns;
    hw->window_hits = 0u;
    if (hw->healthy_windows < UINT8_MAX) {
        hw->healthy_windows++;
    }
    if (hw->healthy_windows >= _PyJIT_DEMOTE_HEALTHY_WINDOWS) {
        if (backoff_out != NULL) {
            *backoff_out = INT32_MAX;
        }
        return _PyJIT_RECOMP_SILENCE;
    }
    return _PyJIT_RECOMP_DENY;
}

/* Grant one bounded recovery compile above hard_cap so an approved
 * unpruned, non-inlining, or first-divert repair is not blocked by
 * _PyJitPolicy_CompilesLeft() and reprieved back to the broken unit. */
static inline void
policy_grant_bonus_compile(JitCompileInvestment *ec, const _PyCodeExec *exec)
{
    if (ec == NULL || exec == NULL) {
        return;
    }
    uint32_t next_cap = (uint32_t)exec->jit_compiles + 1u;
    if (next_cap < (uint32_t)UINT8_MAX &&
        next_cap > (uint32_t)ec->bonus_compile_cap)
    {
        ec->bonus_compile_cap = (uint8_t)next_cap;
    }
}

int
_PyJitPolicy_DisableColdPruning(const PyInterpreterState *interp,
                                const _PyCodeExec *exec)
{
    if (exec == NULL) {
        return 0;
    }
    if (exec->jit_unit != NULL &&
        exec->jit_unit->stale_reason == _PyJIT_STALE_REASON_INTERPRET)
    {
        return 1;
    }
    JitBudget *s = policy_spend_find(interp, 0);
    const JitCompileInvestment *ec = policy_exec_cost_lookup(s, exec, 0);
    return ec != NULL && (ec->unpruned_compile != 0 || ec->interpret_repairs > 0);
}

int
_PyJitPolicy_DisableInlining(const PyInterpreterState *interp,
                             const _PyCodeExec *exec)
{
    if (exec == NULL) {
        return 0;
    }
    JitBudget *s = policy_spend_find(interp, 0);
    const JitCompileInvestment *ec = policy_exec_cost_lookup(s, exec, 0);
    return ec != NULL && ec->disable_inline != 0;
}

_PyJitRecompileAction
_PyJitPolicy_RequestRecompile(PyInterpreterState *interp,
                              _PyCodeExec *exec,
                              const _PyJitUnit *unit,
                              _PyJitRecompileReason reason,
                              const _PyJitRecompileRequest *req,
                              int32_t *backoff_out)
{
    if (backoff_out != NULL) {
        *backoff_out = 0;
    }
    if (interp == NULL || exec == NULL) {
        if (backoff_out != NULL) {
            *backoff_out = INT32_MAX;
        }
        return _PyJIT_RECOMP_SILENCE;
    }
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    if (cfg->jit == _PyJIT_OFF) {
        if (backoff_out != NULL) {
            *backoff_out = INT32_MAX;
        }
        return _PyJIT_RECOMP_SILENCE;
    }

    int default_on = (cfg->jit == _PyJIT_ON &&
                      interp->ceval.jit_warmup >= _PyJIT_WARMUP);
    uint32_t spend = default_on ? compile_spend_band(interp) : 0u;
    uint32_t base_cap = policy_exec_compile_cap(interp, exec, 0);
    uint32_t hard_cap = policy_exec_compile_cap(interp, exec, 1);
    int has_trace = (req != NULL && (req->flags & _PyJIT_RECOMP_F_HAS_TRACE) != 0);

    switch (reason) {
        case _PyJIT_RECOMPILE_SPEC_UPGRADE: {
            if (exec->jit_compiles >= base_cap) {
                return _PyJIT_RECOMP_DENY;
            }
            int deopt = (req != NULL && (req->flags & _PyJIT_RECOMP_F_DEOPT) != 0);
            if (deopt && exec->jit_deopts >= cfg->jit_max_deopts) {
                return _PyJIT_RECOMP_DENY;
            }
            exec->jit_deopts += (uint8_t)deopt;
            return _PyJIT_RECOMP_ALLOW;
        }

        case _PyJIT_RECOMPILE_MISS_REPAIR: {
            int inlined_miss = (req != NULL &&
                                (req->flags & _PyJIT_RECOMP_F_INLINED_MISS) != 0);
            JitBudget *s = default_on ? policy_spend_find(interp, 1) : NULL;
            JitCompileInvestment *ec = default_on
                ? policy_exec_cost_lookup(s, exec, 1) : NULL;
            uint32_t max_miss = default_on ? _PyJIT_MAX_MISS_RECOMPILES : 1u;
            int inlined_capped =
                (inlined_miss && ec != NULL &&
                 ec->inlined_miss_repairs >= _PyJIT_MAX_INLINED_MISS_REPAIRS);
            /* When an inlined callee exhausts its inlined-miss budget, fall
             * back to one non-inlining recompile instead of demoting the
             * entire caller so the caller stays natively compiled. */
            int allow_no_inline_fallback =
                (default_on && inlined_capped && !ec->disable_inline &&
                 exec->jit_compiles < (uint8_t)(UINT8_MAX - 1u));
            int repair_capped =
                !allow_no_inline_fallback &&
                (exec->jit_miss_recompiles >= max_miss ||
                 (default_on && exec->jit_compiles >= hard_cap) ||
                 inlined_capped);
            if (repair_capped) {
                if (!default_on) {
                    return _PyJIT_RECOMP_DENY;
                }
                return policy_evaluate_unit_health(
                    interp, exec, ec, JIT_EXIT_HEALTH_MISS, 1u, &HEALTH_SPEC_MISS,
                    has_trace, /*allow_cooldown=*/0, backoff_out);
            }
            if (default_on) {
                if (exec->jit_miss_count < UINT16_MAX) {
                    exec->jit_miss_count++;
                }
                static const uint32_t miss_thresholds[_PyJIT_MAX_MISS_RECOMPILES] = {
                    32u, 256u, 1024u
                };
                uint32_t idx = exec->jit_miss_recompiles < _PyJIT_MAX_MISS_RECOMPILES
                    ? (uint32_t)exec->jit_miss_recompiles
                    : (uint32_t)(_PyJIT_MAX_MISS_RECOMPILES - 1u);
                uint32_t miss_thresh = allow_no_inline_fallback
                    ? miss_thresholds[0] : miss_thresholds[idx];
                if (spend >= 2u) {
                    miss_thresh <<= 2;
                }
                else if (spend >= 1u) {
                    miss_thresh <<= 1;
                }
                if ((uint32_t)exec->jit_miss_count < miss_thresh) {
                    return _PyJIT_RECOMP_DENY;
                }
                exec->jit_miss_count = 0;
            }
            if (exec->jit_miss_recompiles < UINT8_MAX) {
                exec->jit_miss_recompiles++;
            }
            if (allow_no_inline_fallback) {
                ec->disable_inline = 1u;
                if (exec->jit_compiles >= hard_cap) {
                    policy_grant_bonus_compile(ec, exec);
                }
            }
            else {
                uint32_t post_cap = policy_exec_compile_cap(interp, exec, 1);
                if (exec->jit_compiles >= post_cap) {
                    if (!default_on) {
                        return _PyJIT_RECOMP_DENY;
                    }
                    return policy_evaluate_unit_health(
                        interp, exec, ec, JIT_EXIT_HEALTH_MISS, 1u, &HEALTH_SPEC_MISS,
                        has_trace, /*allow_cooldown=*/0, backoff_out);
                }
            }
            if (ec == NULL) {
                s = policy_spend_find(interp, 1);
                ec = policy_exec_cost_lookup(s, exec, 1);
            }
            if (ec != NULL) {
                if (ec->miss_repairs < UINT8_MAX) {
                    ec->miss_repairs++;
                }
                if (inlined_miss && ec->inlined_miss_repairs < UINT8_MAX) {
                    ec->inlined_miss_repairs++;
                }
                if (default_on) {
                    ec->effort_promoted = 1u;
                }
            }
            return _PyJIT_RECOMP_ALLOW;
        }

        case _PyJIT_RECOMPILE_INTERPRET_REPAIR: {
            if (!default_on || req == NULL) {
                return _PyJIT_RECOMP_SILENCE;
            }
            uint32_t stride = req->evidence_hits > 0 ? req->evidence_hits
                                                     : _PyJIT_INTERPRET_SAMPLE_STRIDE;
            JitBudget *s = policy_spend_find(interp, 1);
            JitCompileInvestment *ec = policy_exec_cost_lookup(s, exec, 1);
            if (ec == NULL) {
                return _PyJIT_RECOMP_SILENCE;
            }
            int repairable = (req->flags & _PyJIT_RECOMP_F_REPAIRABLE) != 0;
            int cold_gap = (unit != NULL && unit->arms != NULL &&
                            req->word_idx < unit->nwords &&
                            unit->arms[req->word_idx] == 0);
            /* Never count pruned non-rejoinable external entries (!CanRejoin)
             * toward permanent unit demotion. */
            if (!repairable && unit != NULL &&
                req->word_idx < unit->nwords &&
                !_PyJitUnit_CanRejoin(unit, req->word_idx))
            {
                return _PyJIT_RECOMP_DENY;
            }
            /* Grant one unpruned compile above hard_cap when a cold-pruned
             * branch/arm becomes hot, so multi-arm dispatch and multi-phase
             * loops lower all reachable arms instead of demoting. */
            int allow_unpruned_extra =
                (cold_gap && !ec->unpruned_compile &&
                 exec->jit_compiles < (uint8_t)(UINT8_MAX - 1u));
            int at_cap =
                !allow_unpruned_extra &&
                (exec->jit_compiles >= hard_cap ||
                 ec->interpret_repairs >= _PyJIT_MAX_INTERPRET_REPAIRS);
            if (at_cap) {
                if (cold_gap && exec_has_active_loop(interp, exec)) {
                    if (backoff_out != NULL) {
                        *backoff_out = INT32_MAX;
                    }
                    return _PyJIT_RECOMP_SILENCE;
                }
                return policy_evaluate_unit_health(
                    interp, exec, ec, JIT_EXIT_HEALTH_INTERPRET, stride,
                    &HEALTH_SPEC_INTERPRET, has_trace,
                    /*allow_cooldown=*/0, backoff_out);
            }
            JitInterpretSite *site = find_interpret_site(ec, req->word_idx, 1);
            if (site == NULL) {
                return _PyJIT_RECOMP_SILENCE;
            }
            if (site->state == JIT_INTERP_SITE_REPAIRED &&
                site->repaired_compiles != exec->jit_compiles)
            {
                /* Already repaired in an earlier generation and still bouncing
                 * through _PyEval_JitInterpret: genuinely unrepairable word. */
                site->state = JIT_INTERP_SITE_SILENCED;
            }
            if (!repairable) {
                site->state = JIT_INTERP_SITE_SILENCED;
            }
            if (site->state == JIT_INTERP_SITE_SILENCED) {
                if (ec->silenced_interpret_hits < UINT32_MAX - stride) {
                    ec->silenced_interpret_hits += stride;
                }
                /* Once sustained bounces come purely from silenced sites with
                 * no repairable sites accumulating hits, evaluate unit health:
                 * allow one cooldown retry before compile-cap exhaustion so
                 * transient warmup bursts do not permanently kill the unit. */
                if (ec->active_repairable_hits == 0) {
                    return policy_evaluate_unit_health(
                        interp, exec, ec, JIT_EXIT_HEALTH_INTERPRET, stride,
                        &HEALTH_SPEC_INTERPRET, has_trace,
                        /*allow_cooldown=*/(exec->jit_compiles < hard_cap),
                        backoff_out);
                }
                return _PyJIT_RECOMP_DENY;
            }
            site->state = JIT_INTERP_SITE_COUNTING;
            uint32_t next_hits = (uint32_t)site->hits + stride;
            site->hits = next_hits > UINT16_MAX ? UINT16_MAX : (uint16_t)next_hits;
            if (ec->active_repairable_hits < UINT32_MAX - stride) {
                ec->active_repairable_hits += stride;
            }
            uint32_t rep_shift = ec->interpret_repairs < 4u
                ? (uint32_t)ec->interpret_repairs : 4u;
            uint32_t needed = _PyJIT_INTERPRET_REPAIR_HITS << (rep_shift * 2u);
            if (spend >= 2u) {
                needed <<= 2;
            }
            else if (spend >= 1u) {
                needed <<= 1;
            }
            if ((uint32_t)site->hits < needed) {
                return _PyJIT_RECOMP_DENY;
            }
            if (ec->interpret_repairs < UINT8_MAX) {
                ec->interpret_repairs++;
            }
            if (cold_gap) {
                ec->unpruned_compile = 1u;
            }
            ec->effort_promoted = 1u;
            if (exec->jit_compiles >= hard_cap) {
                policy_grant_bonus_compile(ec, exec);
            }
            site->state = JIT_INTERP_SITE_REPAIRED;
            site->repaired_compiles = exec->jit_compiles;
            site->hits = 0;
            ec->active_repairable_hits = 0;
            ec->silenced_interpret_hits = 0;
            return _PyJIT_RECOMP_ALLOW;
        }

        case _PyJIT_RECOMPILE_DIVERT_REPAIR: {
            if (!default_on || unit == NULL) {
                return _PyJIT_RECOMP_DENY;
            }
            JitBudget *s = policy_spend_find(interp, 1);
            JitCompileInvestment *ec = policy_exec_cost_lookup(s, exec, 1);
            /* Always allow at least one post-specialization divert-repair
             * compile before storm-blocking or health-demoting a live unit. */
            int first_divert_repair =
                !unit->stale_nongated &&
                exec->jit_divert_repairs == 0 &&
                exec->jit_compiles < (uint8_t)(UINT8_MAX - 1u);
            int storm_blocked =
                !first_divert_repair &&
                !unit->stale_nongated &&
                spend >= 1u &&
                exec->jit_divert_repairs < _PyJIT_MAX_DIVERT_REPAIRS &&
                (exec->jit_compiles >= hard_cap ||
                 spend >= 2u ||
                 (exec->jit_compiles >= base_cap &&
                  exec->nwords > _PyJIT_DIVERT_STORM_MAX_WORDS));
            int cannot_repair =
                unit->stale_nongated ||
                (!first_divert_repair &&
                 (exec->jit_divert_repairs >= _PyJIT_MAX_DIVERT_REPAIRS ||
                  exec->jit_compiles >= hard_cap ||
                  storm_blocked ||
                  (exec->jit_compiles < base_cap &&
                   exec->jit_deopts >= cfg->jit_max_deopts)));
            if (cannot_repair) {
                return policy_evaluate_unit_health(
                    interp, exec, ec, JIT_EXIT_HEALTH_DIVERT, 1u,
                    &HEALTH_SPEC_DIVERT, has_trace,
                    /*allow_cooldown=*/storm_blocked, backoff_out);
            }
            /* Reaching DIVERT_REPAIR on a live unit (unit->invalid == 0)
             * proves a permanently diverted word whose SPEC_UPGRADE was
             * declined under an earlier cap/band.  Unpublish promptly once
             * hit evidence confirms the word is live rather than bleeding
             * hundreds of deterministic bounces; if spend relaxed back to
             * Band 0 (jit_compiles < base_cap), repair cleanly instead of
             * stranding the unit. */
            if (exec->jit_divert_hits < UINT16_MAX) {
                exec->jit_divert_hits++;
            }
            uint32_t thresh = _PyJIT_DIVERT_REPAIR_FIRST_HITS <<
                              (exec->jit_divert_repairs * 2u);
            if ((uint32_t)exec->jit_divert_hits < thresh) {
                return _PyJIT_RECOMP_DENY;
            }
            exec->jit_divert_hits = 0;
            exec->jit_divert_repairs++;
            if (ec != NULL) {
                if (ec->divert_repairs < UINT8_MAX) {
                    ec->divert_repairs++;
                }
                ec->effort_promoted = 1u;
                if (first_divert_repair && exec->jit_compiles >= hard_cap) {
                    policy_grant_bonus_compile(ec, exec);
                }
            }
            return _PyJIT_RECOMP_ALLOW;
        }

        case _PyJIT_RECOMPILE_BURST_PROMOTE: {
            if (unit == NULL || exec->jit_compiles >= hard_cap) {
                if (backoff_out != NULL) {
                    *backoff_out = INT32_MAX;
                }
                return _PyJIT_RECOMP_SILENCE;
            }
            JitBudget *s = policy_spend_find(interp, 1);
            JitCompileInvestment *ec = policy_exec_cost_lookup(s, exec, 1);
            if (ec == NULL || ec->effort_promoted) {
                if (backoff_out != NULL) {
                    *backoff_out = INT32_MAX;
                }
                return _PyJIT_RECOMP_SILENCE;
            }
            uint64_t live_hot = interp->ceval.jit_live_hot_bytes;
            uint64_t live_cold = interp->ceval.jit_live_cold_bytes;
            if (live_hot > cfg->jit_code_budget ||
                (cfg->jit_code_budget != UINT64_MAX &&
                 live_cold > _PyJIT_COLD_BUDGET))
            {
                if (backoff_out != NULL) {
                    *backoff_out = _PyJIT_EFFORT_PROMOTE_HEAT * 2;
                }
                return _PyJIT_RECOMP_DENY;
            }
            /* Prevent downgrade -> promote thrash inside an active storm:
             * refuse promotion while other functions are still actively
             * compiling in the same storm window.  Hot active-loop kernels
             * stuck at COMPACT (< ALWAYS_COMPACT) may promote once compilation
             * settles (even before spend_band amortizes back to Band 0), and
             * advance their quiet-window watermark on deny so they do not stay
             * trapped at COMPACT permanently.  Loop-free and NORMAL units wait
             * until Band 2 clears and giant units settle. */
            int storm_active =
                (s != NULL &&
                 ec->downgrade_storm_id == s->storm_window_id &&
                 interp->ceval.jit_compiles > ec->downgrade_interp_compiles);
            int hot_compact_loop =
                (unit->effort == _PyJIT_EFFORT_COMPACT &&
                 exec_has_active_loop(interp, exec) &&
                 (uint32_t)ec->last_blocks < _PyJIT_EFFORT_ALWAYS_COMPACT);
            if (hot_compact_loop) {
                if (storm_active) {
                    ec->downgrade_interp_compiles = interp->ceval.jit_compiles;
                    if (backoff_out != NULL) {
                        *backoff_out = _PyJIT_EFFORT_PROMOTE_HEAT;
                    }
                    return _PyJIT_RECOMP_DENY;
                }
            }
            else if (spend >= 2u ||
                     (spend >= 1u &&
                      (is_giant_initial_candidate(exec, (uint32_t)ec->last_blocks,
                                                   spend) ||
                       storm_active)))
            {
                if (backoff_out != NULL) {
                    *backoff_out = _PyJIT_EFFORT_PROMOTE_HEAT;
                }
                return _PyJIT_RECOMP_DENY;
            }
            ec->effort_promoted = 1u;
            return _PyJIT_RECOMP_ALLOW;
        }

        case _PyJIT_RECOMPILE_WARMUP:
        default:
            return exec->jit_compiles < base_cap
                ? _PyJIT_RECOMP_ALLOW : _PyJIT_RECOMP_DENY;
    }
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
                           _PyCodeExec *exec,
                           int is_entry)
{
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    uint64_t pkey = interp->ceval.jit_policy_gen;
    if (cfg->jit == _PyJIT_OFF) {
        if (co != NULL && (co->co_flags & CO_OPTIMIZED) != 0 &&
            (exec->jit_lower_flags &
             (_PyEXEC_F_FAST_LOWERED | _PyEXEC_F_FAST_PINNED |
              _PyEXEC_F_OPT_UPGRADE)) == _PyEXEC_F_FAST_LOWERED)
        {
            if (exec->jit_heat < UINT32_MAX) {
                ++exec->jit_heat;
            }
            if (exec->jit_heat >= _PyJIT_OPT_UPGRADE_WARMUP) {
                exec->jit_lower_flags |= _PyEXEC_F_OPT_UPGRADE;
                exec->jit_eff_warmup = UINT32_MAX;
                exec->jit_policy_gen = pkey;
            }
            else {
                exec->jit_eff_warmup = _PyJIT_OPT_UPGRADE_WARMUP;
                exec->jit_policy_gen = pkey;
            }
            return _PyJIT_DECISION_STAY;
        }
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
        if (exec->jit_unit == NULL && exec->jit_has_loop && is_entry) {
            _PyJit_RecordWarmupEntry(exec);
        }
        if (co != NULL && (co->co_flags & CO_OPTIMIZED) != 0 &&
            (exec->jit_lower_flags &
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
        if (unit == NULL || (unit->invalid & _PyJIT_DEMOTED) != 0) {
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
    if (unit == NULL && exec->jit_has_loop && is_entry) {
        _PyJit_RecordWarmupEntry(exec);
    }
    if (co != NULL && (co->co_flags & CO_OPTIMIZED) != 0 &&
        (exec->jit_lower_flags & (_PyEXEC_F_FAST_LOWERED | _PyEXEC_F_FAST_PINNED)) ==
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
        _PyJit_ResetWarmupEntries(exec);
        exec->jit_tier2_countdown = 0;
        exec->jit_policy_gen = 0;
        return _PyJIT_DECISION_COMPILE_T1;
    }
    if (unit == NULL) {
        exec->jit_tier2_countdown = 0;
    }
    uint32_t threshold = _PyJitPolicy_MethodWarmup(interp, co);
    int default_pol = (threshold != UINT32_MAX &&
                       default_pressure_policy_active(interp) &&
                       co != NULL && (co->co_flags & CO_OPTIMIZED) != 0);
    if (default_pol && exec->jit_heat >= _PyJIT_RATE_PROBE_HEAT) {
        JitBudget *ws = policy_spend_find(interp, 1);
        JitCompileInvestment *wec = policy_exec_cost_lookup(ws, exec, 1);
        policy_advance_work(interp, ws, exec, wec);
        if (unit == NULL && exec->jit_compiles == 0 && exec->jit_has_loop) {
            policy_warmup_window_start(wec, exec);
        }
    }
    int use_rate_probe =
        default_pol && unit == NULL && exec->jit_compiles == 0 && exec->jit_has_loop;
    if (default_pol) {
        uint64_t scaled = pressure_scaled_warmup(interp, exec, (uint64_t)threshold);
        if (unit != NULL && exec->jit_compiles > 0) {
            scaled = cost_aware_recompile_threshold(interp, exec, unit, scaled);
        }
        threshold = scaled >= (uint64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)scaled;
    }
    if (exec->jit_heat < threshold) {
        if (unit == NULL || (unit->invalid & _PyJIT_DEMOTED) != 0) {
            uint32_t eff = threshold;
            if (use_rate_probe &&
                exec->jit_heat < _PyJIT_RATE_PROBE_HEAT &&
                eff > _PyJIT_RATE_PROBE_HEAT)
            {
                eff = _PyJIT_RATE_PROBE_HEAT;
            }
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
    if (default_pol && unit == NULL && exec->jit_compiles == 0 &&
        exec->jit_est_mult == 0)
    {
        /* Keep jit_heat intact until _PyJitPolicy_AcceptCompileEstimate()
         * decides whether to compile now or defer with scaled warmup / work budget. */
        return _PyJIT_DECISION_ESTIMATE_T2;
    }
    if (default_pol && unit == NULL && exec->jit_compiles == 0 &&
        exec->jit_est_mult != 0)
    {
        JitBudget *s = policy_spend_find(interp, 1);
        JitCompileInvestment *ec = policy_exec_cost_lookup(s, exec, 0);
        if (use_rate_probe && ec != NULL && ec->callee_slow_tier > 0u) {
            (void)policy_sample_callee_slow_tier(ec, exec);
        }
        int has_loop = exec_has_active_loop(interp, exec);
        if (!policy_work_budget_allows(interp, s, exec, has_loop,
                                       (uint32_t)exec->jit_est_blocks))
        {
            uint32_t next_eff = (exec->jit_heat <= UINT32_MAX - _PyJIT_WORK_DEFER_STEP)
                ? (exec->jit_heat + _PyJIT_WORK_DEFER_STEP) : UINT32_MAX;
            exec->jit_eff_warmup = next_eff;
            exec->jit_policy_gen = pkey;
            return _PyJIT_DECISION_STAY;
        }
        if (ec != NULL) {
            ec->last_seen_heat = 0u;
        }
    }
    exec->jit_heat = 0;
    FT_ATOMIC_STORE_UINT8_RELAXED(exec->jit_switch_boundary, 0u);
    _PyJit_ResetWarmupEntries(exec);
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
    JitBudget *s = policy_spend_find(interp, 1);
    JitCompileInvestment *ec = policy_exec_cost_lookup(s, exec, 1);
    int has_active_loop = est->active_loop_headers > 0;
    if (ec != NULL) {
        ec->has_active_loop = has_active_loop ? 2u : 1u;
        ec->has_call_sites = est->call_sites > 0 ? 1u : 0u;
        if (default_pressure_policy_active(interp) &&
            ec->has_call_sites && has_active_loop)
        {
            (void)policy_sample_callee_slow_tier(ec, exec);
        }
        else {
            ec->callee_slow_tier = 0u;
        }
    }
    if (default_pressure_policy_active(interp)) {
        policy_advance_work(interp, s, exec, ec);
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
            if (!policy_work_budget_allows(interp, s, exec, has_active_loop,
                                           est->predicted_blocks))
            {
                uint32_t next_eff = (exec->jit_heat <= UINT32_MAX - _PyJIT_WORK_DEFER_STEP)
                    ? (exec->jit_heat + _PyJIT_WORK_DEFER_STEP) : UINT32_MAX;
                exec->jit_eff_warmup = next_eff;
                exec->jit_policy_gen = interp->ceval.jit_policy_gen;
                return 0;
            }
        }
    }
    if (ec != NULL) {
        ec->last_seen_heat = 0u;
    }
    exec->jit_heat = 0;
    FT_ATOMIC_STORE_UINT8_RELAXED(exec->jit_switch_boundary, 0u);
    _PyJit_ResetWarmupEntries(exec);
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
