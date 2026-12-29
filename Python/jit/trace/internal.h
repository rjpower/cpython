/*
 * Private cross-TU declarations shared exclusively inside Python/jit/trace/
 * between trace policy (policy.c), the path recorder (record.c), and the log
 * compiler. Never expose these hooks to core/, method/, target/, backends/,
 * or Modules/_testinternalcapi/.
 *
 * Manager-only lifecycle helpers live in manager.h and log-compiler state lives
 * in build.h.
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

#ifdef _PY_JIT_SUPPORTED

/* Post-optimization Trace-JIT Tier-ROI summary computed over the steady-state
 * loop body (after trace.Loop) before native code emission.  Shared between
 * _PyTracePolicy_AcceptRootIR() (pre-emission positive-signal gate) and
 * _PyTracePolicy_AcceptCompiledRoot() (post-emission code-size gate) so the
 * IR is scanned once and declined traces never pay native codegen cost. */
typedef struct {
    uint32_t loop_insns;
    uint32_t c_calls;
    uint32_t python_calls;
    uint32_t c_ext_calls;
    uint32_t residual_py_calls;
    uint32_t inlined_py_calls;
    uint32_t real_frames;
    uint32_t frame_pushes;
    uint32_t guards;
    uint32_t unboxed_arith_ops;
    uint32_t container_fast_ops;
    uint32_t explicit_container_ops;
} _PyTraceTierROI;

/* Opaque per-manager trace policy window and retirement state owned by
 * Python/jit/trace/policy.c and attached directly to _PyTraceManager. */
typedef struct _PyTracePolicyState _PyTracePolicyState;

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
extern int _PyTracePolicy_AcceptRootIR(PyInterpreterState *interp,
                                       const _PyTraceEntry *entry,
                                       const _PyTraceLog *log,
                                       const _PyJitIR *ir,
                                       _PyTraceTierROI *out_roi);
extern int _PyTracePolicy_AcceptCompiledRoot(PyInterpreterState *interp,
                                             const _PyTraceEntry *entry,
                                             _PyCompiledTrace *trace,
                                             const _PyTraceTierROI *roi);

/* Trace-tree side-exit accounting shared with policy.c (Python/jit/trace/tree.c) */
extern uint64_t _PyTrace_TreeLinkedSideEntries(const _PyTrace *root);

/* Recorder <-> log compiler internal hooks */
extern PyTypeObject *_PyTrace_ResolveFactType(const _PyTraceFact *f);
extern uint16_t _PyTrace_ClassifyLogged(int arm, _PyInterpreterFrame *frame,
                                        const _PyInstr *word, _PyFbCall *entry);
extern void _PyTrace_Recorded(PyThreadState *tstate, const _PyTraceLog *log);

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_TRACE_INTERNAL_H */
