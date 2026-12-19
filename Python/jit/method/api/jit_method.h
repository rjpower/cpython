/*
 * Narrow internal interface of the Method JIT exposed to the JIT core
 * coordinator (Python/jit/core/jit.c). Defines pre-expansion cost estimation,
 * compilation, per-word and whole-unit diversion, live _PyCodeExec tracking,
 * direct call-site rel32 patch lifecycle, and unit/interpreter teardown.
 *
 * Callers treat _PyJitUnit method metadata and call-site links as opaque; IR
 * lowering, optimization passes, and machine-code emission remain private to
 * Python/jit/method/.
 */

#ifndef Py_JIT_METHOD_API_H
#define Py_JIT_METHOD_API_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_ir.h"              // _PyCodeExec
#include "pycore_jit.h"             // _PyJitUnit
#include "jit_policy.h"             // _PyJitCompileEstimate

#ifdef _PY_JIT_SUPPORTED

typedef enum {
    _PyMJ_COMPILE_OK = 0,
    _PyMJ_COMPILE_DEFER = 1,
    _PyMJ_COMPILE_UNCOMPILABLE = 2,
} _PyMethodJitCompileStatus;

struct _PyInterpreterFrame;

/* Lightweight pre-expansion compilation cost estimate over exec->words. */
extern void _PyMethodPlan_EstimateCompile(const _PyCodeExec *exec,
                                          _PyJitCompileEstimate *out);

/* Compile exec (the executing copy of code) into unit. */
extern _PyMethodJitCompileStatus _PyMethodJit_Compile(
    PyCodeObject *code, _PyCodeExec *exec, _PyJitUnit *unit,
    struct _PyInterpreterFrame *evaluating);

/* Divert word i in a method-JIT unit so both external entries and any
 * internal body gate transfer to _PyEval_JitDiverted(). */
extern int _PyMethodJit_DivertWord(_PyJitUnit *unit, uint32_t i);

/* Divert every compiled word in a superseded method-JIT unit in one
 * unseal/seal pass. */
extern void _PyMethodJit_DivertAll(_PyJitUnit *unit);

/* Release private method-JIT metadata attached to unit. */
extern void _PyMethodJit_FreeUnit(_PyJitUnit *unit);

/* Release per-interpreter method-JIT global watch state during shutdown. */
extern void _PyMethodJit_FiniInterpreter(PyInterpreterState *interp);

/* Live _PyCodeExec tracking for safe inlining across func_version_cache eviction. */
extern void _PyMethodJit_TrackLiveExec(PyInterpreterState *interp,
                                       const _PyCodeExec *exec);
extern void _PyMethodJit_UntrackLiveExec(PyInterpreterState *interp,
                                         const _PyCodeExec *exec);
extern int _PyMethodJit_IsLiveExec(PyInterpreterState *interp,
                                   const _PyCodeExec *exec);

/* Direct call-site rel32 patch lifecycle */
extern void _PyMethodJit_SyncCallSites(_PyCodeExec *exec);
extern void _PyMethodJit_DetachCallSites(_PyCodeExec *exec);
extern void _PyMethodJit_UnlinkCallSites(_PyJitUnit *unit);

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_METHOD_API_H */
