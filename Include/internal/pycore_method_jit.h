#ifndef Py_INTERNAL_METHOD_JIT_H
#define Py_INTERNAL_METHOD_JIT_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_ir.h"              // _PyCodeExec
#include "pycore_jit.h"             // _PyJitUnit

/* The direct-lowering flat-CFG SSA method JIT
 * (Python/method_jit.c, Python/method_expand.c, Python/method_inline.c,
 * Python/method_codegen.c, Python/method_x64.c).
 *
 * Compiles one _PyCodeExec directly from .rop templates (_PyTraceTpl) through
 * _PyJitIR and the target backend into compact native machine code,
 * reusing _PyJitUnit, jit_memory.c, jit_unwind.c, and _PyTraceSite OSR into
 * hot loop traces. */

#ifdef _PY_JIT_SUPPORTED

typedef enum {
    _PyMJ_COMPILE_OK = 0,
    _PyMJ_COMPILE_DEFER = 1,
    _PyMJ_COMPILE_UNCOMPILABLE = 2,
} _PyMethodJitCompileStatus;

struct _PyInterpreterFrame;

/* Compile exec (the executing copy of code) into unit.  Populates unit->code
 * (hot RX), unit->cold_code (cold RX), unit->unwind (built, not yet
 * registered), unit->entries (heap), unit->arms, unit->sites/nsites,
 * unit->hot_bytes/cold_bytes, and unit->method_meta.  evaluating is the
 * triggering frame (for snapshotting globals/builtins dicts for watched global
 * baking), or NULL.  Returns _PyMJ_COMPILE_OK on success, _PyMJ_COMPILE_DEFER
 * when compilation was skipped temporarily (e.g. tight C stack headroom), and
 * _PyMJ_COMPILE_UNCOMPILABLE if the code cannot be compiled. */
extern _PyMethodJitCompileStatus _PyMethodJit_Compile(
    PyCodeObject *code, _PyCodeExec *exec, _PyJitUnit *unit,
    struct _PyInterpreterFrame *evaluating);

/* Divert word i in a method-JIT unit so both external entries and any
 * internal body gate transfer to _PyEval_JitDiverted().  Returns 1 if word i
 * had an internal body gate (diverted), else 0. */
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

/* Runtime argument & inliner helpers called from method-JIT generated code */
extern void _PyMethodJit_TakeCallArgs(struct _PyInterpreterFrame *caller,
                                      struct _PyInterpreterFrame *child,
                                      const _PyIRWord *head,
                                      int64_t dst_off, int64_t first,
                                      int64_t count);
extern void _PyMethodJit_SpendArgs(struct _PyInterpreterFrame *frame,
                                   const _PyIRWord *head,
                                   int64_t kept_slot);
extern struct _PyInterpreterFrame *_PyMethodJit_MaterializeInlined(
    PyThreadState *tstate, struct _PyInterpreterFrame *caller,
    const _PyCodeExec *callee_exec, uint64_t packed_meta,
    uint64_t packed_resume, uint64_t *vframe);
extern PyObject *_PyMethodJit_AllocInit(PyThreadState *tstate,
                                        struct _PyInterpreterFrame *frame,
                                        PyTypeObject *tp,
                                        const _PyIRWord *head);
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
#endif /* !Py_INTERNAL_METHOD_JIT_H */
