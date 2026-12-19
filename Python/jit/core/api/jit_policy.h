/*
 * Owns cross-tier compilation admission, warmup thresholds, and budget-pressure policy declarations.
 * Layer 2 — arbitrates lowering modes, Method Tier-1/Tier-2 promotion, and Trace root eligibility.
 * Invariant — policy decisions read live hot/cold code byte counters and per-code attempt caps deterministically.
 * Excludes loop-level trace admission and OSR blacklisting, which live in trace/policy.c.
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

/* Single-owner cross-tier optimization policy (Python/jit/core/policy.c).
 *
 * Centralizes tier admission and warmup decisions across all compilation tiers:
 *   Tier 0 (RegCFG lowering):  _PyJitPolicy_LowerMode()
 *   Tier 1/2 (Method JIT):     _PyJitPolicy_OnMethodEvent(),
 *                              _PyJitPolicy_CanPromoteTier2(),
 *                              _PyJitPolicy_UpdateWarmup()
 *   Tier 3 (Trace JIT gate):   _PyJitPolicy_AllowTraceRoot()
 */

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

/* Lightweight pre-expansion compile-cost estimate computed from the RegCFG
 * word mix and current feedback without constructing an expanded CFG. */
typedef struct {
    uint32_t predicted_blocks;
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

/* Advance warm-up heat on `exec` and decide the Method JIT tier transition. */
extern _PyJitMethodDecision _PyJitPolicy_OnMethodEvent(
    PyInterpreterState *interp,
    const PyCodeObject *co,
    _PyCodeExec *exec);

/* Apply pre-expansion compile estimate to `exec`: returns 1 to proceed with
 * Tier-2 compilation immediately, or 0 to defer with scaled warmup. */
extern int _PyJitPolicy_AcceptCompileEstimate(
    PyInterpreterState *interp,
    const PyCodeObject *co,
    _PyCodeExec *exec,
    const _PyJitCompileEstimate *est);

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

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_CORE_API_POLICY_H */
