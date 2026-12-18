/*
 * Owns the narrow CPython-runtime facade for Method-JIT generator suspend and return helpers.
 * Layer 2 — bridges generated Method-JIT machine code to generator helpers in Python/ceval_steps.c.
 * Invariant — only compiled frames under _PY_JIT_SUPPORTED invoke these ABI entry points.
 * Excludes internal Method-JIT orchestration, which lives in Python/jit/method/api/jit_method.h.
 */

#ifndef Py_INTERNAL_JIT_METHOD_H
#define Py_INTERNAL_JIT_METHOD_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_jit_config.h"      // _PY_JIT_SUPPORTED
#include "pycore_structs.h"         // _PyInstr

#include <stdint.h>

/* Narrow CPython-runtime facade for Method-JIT generator helpers defined in
 * Python/ceval_steps.c.  Internal Method-JIT orchestration APIs live in
 * Python/jit/method/api/jit_method.h. */

#ifdef _PY_JIT_SUPPORTED

struct _PyInterpreterFrame;

extern struct _PyInterpreterFrame *_PyMethodJit_SuspendGenerator(
    PyThreadState *tstate, struct _PyInterpreterFrame *frame,
    _PyInstr *next_pc, uint64_t val_word, uint64_t packed_slot_state);

extern struct _PyInterpreterFrame *_PyMethodJit_GenReturn(
    PyThreadState *tstate, struct _PyInterpreterFrame *dying,
    uint64_t val_word, int64_t empty);

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_JIT_METHOD_H */
