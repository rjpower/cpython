/*
 * Narrow CPython-runtime facade for Method-JIT generator suspend and return
 * helpers defined in Python/ceval_steps.c.
 *
 * Only compiled Method-JIT frames enabled under _PY_JIT_SUPPORTED invoke
 * these ABI entry points; internal Method-JIT orchestration APIs live in
 * Python/jit/method/api/jit_method.h.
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
#include "pycore_value.h"           // PyValue

#include <stdint.h>

#ifdef _PY_JIT_SUPPORTED

struct _PyInterpreterFrame;

/* Maximum native C-stack depth for fast_entry calls (64 * 512 = 32 KiB < 64 KiB headroom) */
#define MJ_FAST_CALL_MAX_DEPTH 64

/* Cold bailout codes returned when a fast_entry callee exits abnormally */
typedef enum {
    MJ_BAIL_NONE         = 0,
    MJ_BAIL_INTERPRET    = 1,
    MJ_BAIL_MISS         = 2,
    MJ_BAIL_DIVERTED     = 3,
    MJ_BAIL_RAISE        = 4,
    MJ_BAIL_DISPATCH     = 5,
    MJ_BAIL_REDIRECT     = 6,
    MJ_BAIL_OBSERVE      = 7,
    MJ_BAIL_FALLBACK     = 8,
    MJ_BAIL_TRY_FAST1    = 9,
    MJ_BAIL_FAST_DRAIN_1 = 10,
    MJ_BAIL_FAST_DRAIN_2 = 11,
    MJ_BAIL_TRACE        = 12,
} MJFastBailKind;

/* Native C -> fast_entry ABI bridge (backends/<arch>/method.c).
 * Sets pinned tstate/frame registers, invokes fast_entry(child_frame), and
 * returns the owned PyValue on normal fast return; on bailout (PyValue_NULL),
 * writes the MJFastBailKind and auxiliary register (drain retval or trace
 * entry) into *out_bail and *out_aux. */
extern PyValue _PyMethodTarget_EnterFastFromC(
    PyThreadState *tstate,
    struct _PyInterpreterFrame *child_frame,
    struct _PyInterpreterFrame *entry_frame,
    const void *fast_entry,
    uint64_t *out_bail,
    uint64_t *out_aux);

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
