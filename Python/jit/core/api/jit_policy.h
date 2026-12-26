/*
 * Cross-tier compilation admission, warmup thresholds, unified JitBudget
 * spend accounting, CompileInvestment recompile arbitration, effort-level pass
 * selection, and code-budget pressure declarations implemented in
 * core/policy.c.
 *
 * Arbitrates Tier-0 RegCFG lowering (_PyJitPolicy_LowerMode), Method JIT
 * Tier-1/Tier-2 warmup, effort selection, and promotion
 * (_PyJitPolicy_OnMethodEvent, _PyJitPolicy_AcceptCompileEstimate,
 * _PyJitPolicy_SelectEffort, _PyJitPolicy_RequestRecompile,
 * _PyJitPolicy_RecordMethodCompile, _PyJitPolicy_CanPromoteTier2,
 * _PyJitPolicy_UpdateWarmup), and Trace root eligibility
 * (_PyJitPolicy_AllowTraceRoot) from live hot/cold code byte counters,
 * active compile-time ratio hysteresis, and a single per-code compile budget.
 *
 * Loop-level trace admission, post-opt profitability, and OSR blacklisting
 * live in trace/policy.c.
 */

#ifndef Py_JIT_CORE_API_POLICY_H
#define Py_JIT_CORE_API_POLICY_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_jit.h"

typedef enum {
    _PyJIT_LOWER_FAST          = 0, /* skip opt passes for 1-shot module/class/bootstrap */
    _PyJIT_LOWER_OPT           = 1, /* full RegCFG optimization pipeline */
    _PyJIT_LOWER_FAST_LOOPFREE = 2, /* FAST if loop-free (lazy OPT upgrade), else OPT */
} _PyJitLowerMode;

typedef enum {
    _PyJIT_DECISION_STAY        = 0, /* keep executing in current tier */
    _PyJIT_DECISION_COMPILE_T1  = 1, /* compile Tier-1 baseline unit */
    _PyJIT_DECISION_COMPILE_T2  = 2, /* compile Tier-2 optimizing unit */
    _PyJIT_DECISION_REPRIEVE    = 3, /* re-publish stale unit at compile cap */
    _PyJIT_DECISION_ESTIMATE_T2 = 4, /* compute pre-expansion cost before T2 */
} _PyJitMethodDecision;

typedef enum {
    _PyJIT_EFFORT_COMPACT = 0, /* linear O(N) passes only; skip dominator build */
    _PyJIT_EFFORT_NORMAL  = 1, /* single-dom + linear passes; skip PEA/stage2/sink */
    _PyJIT_EFFORT_FULL    = 2, /* full optimization pipeline */
} _PyJitCompileEffort;

/* Unified recompile trigger reasons arbitrated by
 * _PyJitPolicy_RequestRecompile() under a single per-code CompileInvestment
 * cap and interpreter-wide JitBudget spend-band hysteresis. */
typedef enum {
    _PyJIT_RECOMPILE_WARMUP           = 0, /* initial or heat-driven compile */
    _PyJIT_RECOMPILE_SPEC_UPGRADE     = 1, /* specialization transition / deopt */
    _PyJIT_RECOMPILE_MISS_REPAIR      = 2, /* sustained guard-miss fallback repair */
    _PyJIT_RECOMPILE_INTERPRET_REPAIR = 3, /* per-word interpret-exit repair */
    _PyJIT_RECOMPILE_DIVERT_REPAIR    = 4, /* sustained diverted-exit repair */
    _PyJIT_RECOMPILE_BURST_PROMOTE    = 5, /* one-time post-burst effort promote */
} _PyJitRecompileReason;

typedef enum {
    _PyJIT_RECOMP_DENY    = 0, /* keep executing / accumulating evidence */
    _PyJIT_RECOMP_ALLOW   = 1, /* approved: caller may stale/promote */
    _PyJIT_RECOMP_SILENCE = 2, /* capped or unrepairable: stop polling */
    _PyJIT_RECOMP_DEMOTE  = 3, /* sustained high-exit unit: unpublish/demote */
} _PyJitRecompileAction;

#define _PyJIT_RECOMP_F_DEOPT        1u /* SPEC_UPGRADE: backward deopt */
#define _PyJIT_RECOMP_F_REPAIRABLE   2u /* INTERPRET_REPAIR: unlowered or arm-drifted */
#define _PyJIT_RECOMP_F_HAS_TRACE    4u /* unit currently hosts an active Trace-JIT loop */
#define _PyJIT_RECOMP_F_INLINED_MISS 8u /* MISS_REPAIR: attributed from inlined callee */

typedef struct {
    uint32_t word_idx;      /* triggering word index, or UINT32_MAX if N/A */
    uint32_t evidence_hits; /* sampled hits or stride for evidence gating */
    uint8_t  flags;         /* _PyJIT_RECOMP_F_* */
} _PyJitRecompileRequest;

/* Lightweight pre-expansion compile-cost estimate computed from the RegCFG
 * word mix and current feedback without constructing an expanded CFG. */
typedef struct {
    uint32_t predicted_blocks;
    uint32_t predicted_insns;
    uint32_t predicted_hot_bytes;
    uint32_t predicted_cold_bytes;
    uint16_t call_sites;
    uint16_t generic_fallbacks;
    uint16_t unstable_sites;
    uint16_t loop_headers;
    uint16_t active_loop_headers;
} _PyJitCompileEstimate;

/* Register-IR lowering tier for `co`. */
extern _PyJitLowerMode _PyJitPolicy_LowerMode(const PyInterpreterState *interp,
                                              const PyCodeObject *co);

#ifdef _PY_JIT_SUPPORTED

/* Whether `exec` still has compile attempts left under its per-code cap. */
extern int _PyJitPolicy_CompilesLeft(const _PyCodeExec *exec);

/* Effective warm-up event threshold before Method JIT compiles `co`. */
extern uint32_t _PyJitPolicy_MethodWarmup(const PyInterpreterState *interp,
                                          const PyCodeObject *co);

/* Advance warm-up heat on `exec` and decide the Method JIT tier transition.
 * `is_entry` is nonzero for frame entries/resumes (Resume.Warm) and zero for
 * loop backedges (Jump.Warm). */
extern _PyJitMethodDecision _PyJitPolicy_OnMethodEvent(
    PyInterpreterState *interp,
    const PyCodeObject *co,
    _PyCodeExec *exec,
    int is_entry);

/* Apply pre-expansion compile estimate to `exec`: returns 1 to proceed with
 * Tier-2 compilation immediately, or 0 to defer with scaled warmup. */
extern int _PyJitPolicy_AcceptCompileEstimate(
    PyInterpreterState *interp,
    const PyCodeObject *co,
    _PyCodeExec *exec,
    const _PyJitCompileEstimate *est);

/* Select optimization effort level from expanded CFG block count, lowered
 * loop backedge count, and current interpreter compile spend. */
extern _PyJitCompileEffort _PyJitPolicy_SelectEffort(
    const PyInterpreterState *interp,
    const _PyCodeExec *exec,
    uint32_t expanded_blocks,
    uint32_t loop_sites);

/* Record a completed or aborted Method-JIT compilation attempt's wall time
 * and expanded size into per-interpreter spend accounting and per-code
 * recompile cost history. */
extern void _PyJitPolicy_RecordMethodCompile(
    PyInterpreterState *interp,
    const _PyCodeExec *exec,
    uint64_t compile_ns,
    uint32_t expanded_blocks,
    _PyJitCompileEffort effort,
    int succeeded);

/* Return cumulative Method-JIT compilation time (nanoseconds) for `interp`. */
extern uint64_t _PyJitPolicy_MethodCompileNs(const PyInterpreterState *interp);

/* Return deterministic work-budget counters (executed-word clock and
 * cumulative loop-free/total compile work cost) for `interp`. */
extern void _PyJitPolicy_WorkBudgetStats(const PyInterpreterState *interp,
                                         uint64_t *work_out,
                                         uint64_t *spent_out);

/* Boundary-crossing notification helper `_PyJitPolicy_NoteSwitchBoundary()`
 * is defined inline in `pycore_ir.h` so `Python/ceval_evaluator.h` can mark
 * uncompiled EXIT_SWITCH frontier callees without pulling `jit_policy.h`
 * across the include firewall. */

/* Return current interpreter compile-spend band (0 = healthy, 1 = med, 2 = high). */
extern uint32_t _PyJitPolicy_SpendBand(const PyInterpreterState *interp);

/* Return 1 if `effort` was downgraded below the band-0 effort due to a
 * spend-band burst and `exec` is eligible for one bounded promotion to FULL. */
extern int _PyJitPolicy_IsBurstDowngraded(const PyInterpreterState *interp,
                                          const _PyCodeExec *exec,
                                          uint32_t expanded_blocks,
                                          uint32_t loop_sites,
                                          _PyJitCompileEffort effort);

/* Return 1 if cold-branch/word pruning should be disabled when compiling
 * `exec` so an interpret-repair compile lowers all reachable arms at once. */
extern int _PyJitPolicy_DisableColdPruning(const PyInterpreterState *interp,
                                           const _PyCodeExec *exec);

/* Return 1 if callee inlining should be disabled when compiling `exec`
 * after repeated inlined-callee guard misses on that caller. */
extern int _PyJitPolicy_DisableInlining(const PyInterpreterState *interp,
                                        const _PyCodeExec *exec);

/* Single authoritative recompile arbiter routing SPEC_UPGRADE, MISS_REPAIR,
 * INTERPRET_REPAIR, DIVERT_REPAIR, and BURST_PROMOTE through one per-code
 * CompileInvestment budget and JitBudget storm-window guard. */
extern _PyJitRecompileAction _PyJitPolicy_RequestRecompile(
    PyInterpreterState *interp,
    _PyCodeExec *exec,
    const _PyJitUnit *unit,
    _PyJitRecompileReason reason,
    const _PyJitRecompileRequest *req,
    int32_t *backoff_out);

/* Initialize per-interpreter spend accounting and process-age clock anchor. */
extern void _PyJitPolicy_InitInterpreter(const PyInterpreterState *interp);

/* Release per-interpreter spend accounting slot during interpreter shutdown. */
extern void _PyJitPolicy_FiniInterpreter(const PyInterpreterState *interp);

/* Check whether a live Tier-1 baseline unit may promote to Tier-2; when
 * denied due to code budget pressure, writes the next countdown into
 * *backoff_out (or INT32_MAX when permanently capped). */
extern int _PyJitPolicy_CanPromoteTier2(const PyInterpreterState *interp,
                                        const _PyCodeExec *exec,
                                        const _PyJitUnit *unit,
                                        int32_t *backoff_out);

/* Recompute interp->ceval.jit_warmup from live hot/cold code bytes. */
extern void _PyJitPolicy_UpdateWarmup(PyInterpreterState *interp);

/* Cross-tier admission gate for Trace JIT roots on `co`. */
extern int _PyJitPolicy_AllowTraceRoot(const PyInterpreterState *interp,
                                       const PyCodeObject *co);

/* Return nonzero if `exec` is currently registered as a live _PyCodeExec in
 * `interp` (safe liveness check before dereferencing a non-owning pointer). */
extern int _PyJit_IsLiveExec(PyInterpreterState *interp,
                             const _PyCodeExec *exec);

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_CORE_API_POLICY_H */
