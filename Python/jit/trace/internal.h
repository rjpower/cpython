/*
 * Owns private cross-TU declarations shared exclusively inside Python/jit/trace/.
 * Layer 2 — bridges trace policy, recorder, and log compiler without exposing internal hooks.
 * Invariant — declarations remain private to Python/jit/trace/ and never leak to core/, method/, or tests.
 * Excludes manager-only helpers (manager.h) and log-compiler structures (build.h).
 */

#ifndef Py_JIT_TRACE_INTERNAL_H
#define Py_JIT_TRACE_INTERNAL_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "jit_trace.h"

/* Trace-JIT private cross-TU declarations shared exclusively inside
 * Python/jit/trace/ (never exposed to core/, method/, target/, backends/,
 * or Modules/_testinternalcapi/). */

#ifdef _PY_JIT_SUPPORTED

/* Trace policy internal hooks (Python/jit/trace/policy.c) */
extern _PyTraceStatus _PyTracePolicy_ClassifyCompileError(void);
extern int _PyTracePolicy_CalleeMarkedResidual(PyInterpreterState *interp,
                                               const _PyCodeExec *exec);
extern int _PyTracePolicy_KeepOpaqueUninlinable(PyInterpreterState *interp);
extern int _PyTracePolicy_AllowResidualRetry(PyInterpreterState *interp);
extern int _PyTracePolicy_MaxInlineDepth(PyInterpreterState *interp);
extern int _PyTracePolicy_MaxInlineCodes(PyInterpreterState *interp);
extern int _PyTracePolicy_ShouldInlineCall(PyInterpreterState *interp, int arm,
                                           const _PyIRWord *words,
                                           const _PyInstr *word, int depth);
extern int _PyTracePolicy_ShouldPeel(PyInterpreterState *interp,
                                     uint32_t carry_length, int carry_flushes);
extern int _PyTracePolicy_ForbidInnerLoopUnroll(PyInterpreterState *interp);
extern void _PyTracePolicy_OnRootUnprofitable(PyInterpreterState *interp,
                                              _PyTraceEntry *entry);
extern int _PyTracePolicy_AcceptFramelessInlineL3(const _PyTraceEntry *entry,
                                                  uint32_t trace_frames,
                                                  uint32_t residual_calls);
extern int _PyTracePolicy_AcceptCompiledRoot(PyInterpreterState *interp,
                                             const _PyTraceEntry *entry,
                                             _PyCompiledTrace *trace,
                                             const _PyJitIR *ir);

/* Recorder <-> log compiler internal hooks */
extern uint16_t _PyTrace_ClassifyLogged(int arm, _PyInterpreterFrame *frame,
                                        const _PyInstr *word, _PyFbCall *entry);
extern void _PyTrace_Recorded(PyThreadState *tstate, const _PyTraceLog *log);

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_TRACE_INTERNAL_H */
