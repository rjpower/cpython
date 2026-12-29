/*
 * Cross-tier compilation admission, calibrated linear payback warmup,
 * feedback-maturity gating, static LIGHT/FULL effort selection, hard
 * executable code-byte cap, and 4-state repair arbitration declarations
 * implemented in core/policy.c.
 *
 * Per-code policy state lives directly in _PyCodeExec.jit_state (embedded,
 * zero shadow hash tables). Loop-level trace admission, post-opt
 * profitability, and OSR blacklisting live in trace/policy.c.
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
    _PyJIT_DECISION_COMPILE_T2  = 1, /* compile Tier-2 optimizing unit */
    _PyJIT_DECISION_REPRIEVE    = 2, /* re-publish stale unit at compile cap */
    _PyJIT_DECISION_ESTIMATE_T2 = 3, /* compute pre-expansion cost before T2 */
} _PyJitMethodDecision;

typedef enum {
    _PyJIT_EFFORT_LIGHT = 0, /* linear O(N) passes + pinned/fwd/known_zero/loop-annot */
    _PyJIT_EFFORT_FULL  = 1, /* full optimization pipeline */
} _PyJitCompileEffort;

/* Recompile trigger reasons arbitrated by _PyJitPolicy_RequestRecompile()
 * via the 4-state repair machine (COUNTING / COMPILED / PARKED / DEAD). */
typedef enum {
    _PyJIT_RECOMPILE_WARMUP           = 0, /* initial or heat-driven compile */
    _PyJIT_RECOMPILE_SPEC_UPGRADE     = 1, /* specialization transition / deopt */
    _PyJIT_RECOMPILE_MISS_REPAIR      = 2, /* guard-miss fallback / no-inline repair */
    _PyJIT_RECOMPILE_INTERPRET_REPAIR = 3, /* interpret-exit repair or local silence */
    _PyJIT_RECOMPILE_DIVERT_REPAIR    = 4, /* diverted-exit repair */
} _PyJitRecompileReason;

typedef enum {
    _PyJIT_RECOMP_DENY    = 0, /* keep executing / accumulating repair credit */
    _PyJIT_RECOMP_ALLOW   = 1, /* approved: caller may mark unit stale */
    _PyJIT_RECOMP_SILENCE = 2, /* parked or unrepairable: silence polling, keep published */
} _PyJitRecompileAction;

#define _PyJIT_RECOMP_F_DEOPT        1u /* SPEC_UPGRADE: backward deopt */
#define _PyJIT_RECOMP_F_REPAIRABLE   2u /* INTERPRET_REPAIR: unlowered or arm-drifted */
#define _PyJIT_RECOMP_F_HAS_TRACE    4u /* unit currently hosts an active Trace-JIT loop */
#define _PyJIT_RECOMP_F_INLINED_MISS 8u /* MISS_REPAIR: attributed from inlined callee */

typedef struct {
    uint32_t word_idx;      /* triggering word index, or UINT32_MAX if N/A */
    uint32_t evidence_hits; /* sampled hits or stride for credit accounting */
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

/* Advance warm-up heat on `exec` and decide the Method JIT transition. */
extern _PyJitMethodDecision _PyJitPolicy_OnMethodEvent(
    PyInterpreterState *interp,
    const PyCodeObject *co,
    _PyCodeExec *exec);

/* Apply pre-expansion compile estimate to `exec`: returns 1 to proceed with
 * Tier-2 compilation immediately, or 0 to defer with linear payback warmup. */
extern int _PyJitPolicy_AcceptCompileEstimate(
    PyInterpreterState *interp,
    const PyCodeObject *co,
    _PyCodeExec *exec,
    const _PyJitCompileEstimate *est);

/* Select static optimization effort level (LIGHT vs FULL) from predicted /
 * expanded CFG block count. */
extern _PyJitCompileEffort _PyJitPolicy_SelectEffort(
    const PyInterpreterState *interp,
    const _PyCodeExec *exec,
    uint32_t expanded_blocks,
    uint32_t loop_sites);

/* Record a completed or aborted Method-JIT compilation attempt's wall time
 * and expanded size into per-interpreter telemetry and embedded _PyJitExecState. */
extern void _PyJitPolicy_RecordMethodCompile(
    PyInterpreterState *interp,
    _PyCodeExec *exec,
    uint64_t compile_ns,
    uint32_t expanded_blocks,
    _PyJitCompileEffort effort,
    int succeeded);

/* Return cumulative Method-JIT compilation time (nanoseconds) for `interp`. */
extern uint64_t _PyJitPolicy_MethodCompileNs(const PyInterpreterState *interp);

/* Return 1 if callee inlining should be disabled when compiling `exec`
 * (Step 3 of the 4-state repair progression after repeated inlined misses). */
extern int _PyJitPolicy_DisableInlining(const PyInterpreterState *interp,
                                        const _PyCodeExec *exec);

/* 4-state repair arbiter (COUNTING / COMPILED / PARKED / DEAD): accumulates
 * repair_credit and steps (1) current feedback -> (2) generic at missed sites
 * -> (3) disable_inline -> (4) PARKED (keeping valid units published). */
extern _PyJitRecompileAction _PyJitPolicy_RequestRecompile(
    PyInterpreterState *interp,
    _PyCodeExec *exec,
    const _PyJitUnit *unit,
    _PyJitRecompileReason reason,
    const _PyJitRecompileRequest *req,
    int32_t *backoff_out);

/* Initialize per-interpreter compile-time telemetry slot. */
extern void _PyJitPolicy_InitInterpreter(const PyInterpreterState *interp);

/* Release per-interpreter compile-time telemetry slot during shutdown. */
extern void _PyJitPolicy_FiniInterpreter(const PyInterpreterState *interp);

/* Recompute interp->ceval.jit_warmup and hard-cap gate from live code bytes. */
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
