/*
 * Owns the narrow CPython-runtime facade for the tracing JIT OSR, observation, and recorder hooks.
 * Layer 2 — exposes evaluator and interpreter lifecycle entry points to Python/jit/trace/.
 * Invariant — zero dependency on trace IR, generated ops, or compiler-internal headers.
 * Excludes trace compiler internals, which live in Python/jit/trace/api/jit_trace.h.
 */

#ifndef Py_INTERNAL_JIT_TRACE_H
#define Py_INTERNAL_JIT_TRACE_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_interpframe_structs.h"  // _PyInterpreterFrame
#include "pycore_ir.h"                   // _PyCodeExec
#include "pycore_jit_config.h"           // _PY_JIT_SUPPORTED
#include "pycore_structs.h"              // _PyInstr

#include <stddef.h>
#include <stdint.h>

/* Narrow CPython-runtime facade for the tracing JIT (Python/jit/trace/).
 * Zero dependency on JIT IR, generated views/ops, or trace compiler internals.
 * Full trace internals live in Python/jit/trace/api/jit_trace.h. */

/* What the evaluator does after _PyTrace_Hot()'s decision */
typedef enum {
    _PyTRACE_RESUME,                // go on at the target (unit or evaluator)
    _PyTRACE_ENTER,                 // enter the trace
    _PyTRACE_RECORD,                // go on at the target in the observing evaluator
} _PyTraceAction;

#ifdef _PY_JIT_SUPPORTED
#  define _Py_TRACE_RECORDING 1
#else
#  define _Py_TRACE_RECORDING 0
#endif

struct _PyTrace;
struct _PyTraceSlot;
struct _PyTraceSite;
struct _PyTraceManager;

/* Offset of the Py_IR_TAIL_CC entry pointer in struct _PyTrace (verified by
 * static_assert in Python/jit/target/api/jit_trace_target.h). */
#define _PyTRACE_ENTRY_OFFSET 0

static inline const void *
_PyTrace_Entry(const struct _PyTrace *trace)
{
    return *(const void *const *)trace;
}

/* Whether the trace manager has dead traces awaiting reclamation; dead is at
 * offset 0 of struct _PyTraceManager (verified by static_assert in
 * Python/jit/trace/api/jit_trace.h). */
static inline int
_PyTrace_HasDead(const struct _PyTraceManager *mgr)
{
    return mgr != NULL && *(const void *const *)mgr != NULL;
}

/* Interpreter & perf-map lifecycle */
extern int _PyJit_PerfMapEnabled(PyInterpreterState *interp);
extern PyStatus _PyTrace_InitInterpreter(PyInterpreterState *interp);
extern void _PyTrace_FiniInterpreter(PyInterpreterState *interp);
extern void _PyTrace_Reclaim(PyInterpreterState *interp);

#ifdef _PY_JIT_SUPPORTED
/* Runtime OSR backedge decision (Python/ceval_evaluator.h, backends/x86_64/method.c) */
extern _PyTraceAction _PyTrace_Hot(PyThreadState *tstate,
                                   struct _PyInterpreterFrame *frame,
                                   _PyInstr *target, struct _PyTraceSlot *slot,
                                   struct _PyTrace **trace);

/* Runtime invalidation hooks (Python/pystate.c, Python/instrumentation.c) */
extern void _PyTrace_UnlinkAll(PyInterpreterState *interp);
extern void _PyTrace_CodeObserved(PyInterpreterState *interp, _PyCodeExec *exec);
extern void _PyTrace_CodeUnobserved(PyInterpreterState *interp);
#else
static inline void _PyTrace_UnlinkAll(PyInterpreterState *Py_UNUSED(interp)) {}
static inline void _PyTrace_CodeObserved(PyInterpreterState *Py_UNUSED(interp),
                                         _PyCodeExec *Py_UNUSED(exec)) {}
static inline void _PyTrace_CodeUnobserved(PyInterpreterState *Py_UNUSED(interp)) {}
#endif

/* Observing-evaluator recorder hooks (Python/ceval_*.h, Python/pystate.c) */
PyAPI_FUNC(int) _PyTrace_RecordWord(PyThreadState *tstate,
                                    _PyInterpreterFrame *frame,
                                    _PyInstr *next_instr);
PyAPI_FUNC(void) _PyTrace_LogCase(PyThreadState *tstate, int k);
PyAPI_FUNC(void) _PyTrace_RecordMiss(PyThreadState *tstate,
                                     _PyInterpreterFrame *frame,
                                     const _PyInstr *word, int arm);
PyAPI_FUNC(void) _PyTrace_RecordRaise(PyThreadState *tstate, int handled);
PyAPI_FUNC(void) _PyTrace_RecordExit(PyThreadState *tstate);
extern void _PyTrace_ClearThread(PyThreadState *tstate);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_JIT_TRACE_H */
