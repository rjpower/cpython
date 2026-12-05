#ifndef Py_INTERNAL_METHOD_JIT_H
#define Py_INTERNAL_METHOD_JIT_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_ir.h"              // _PyCodeExec, _PyJitTier
#include "pycore_jit.h"             // _PyJitUnit

/* The M8 direct-lowering flat-CFG SSA method JIT
 * (Python/method_jit.c, Python/method_expand.c, Python/method_codegen.c).
 *
 * Compiles one _PyCodeExec directly from .rop templates (_PyTraceTpl) through
 * _PyTraceIR and Python/trace_x64_lower.c into compact native x86-64 code,
 * reusing _PyJitUnit, jit_memory.c, jit_unwind.c, and _PyTraceSite OSR into
 * hot loop traces. */

#ifdef _PY_JIT_SUPPORTED

/* Read -X method_dump / PYTHON_METHOD_DUMP and PYTHON_METHOD_FILTER into
 * cached process-local config (zero overhead when disabled). */
extern PyStatus _PyMethodJit_InitConfig(const PyConfig *config);

/* Compile exec (the executing copy of code) into unit.  Populates unit->code,
 * unit->entries, unit->arms, unit->sites/nsites, unit->hot_bytes/cold_bytes,
 * and unit->method_meta.  Returns the .eh_frame offset in unit->code (> 0)
 * on success, or 0 if the code cannot be compiled. */
extern size_t _PyMethodJit_Compile(PyCodeObject *code, _PyCodeExec *exec,
                                   _PyJitUnit *unit);

/* Divert word i in an M8 unit so both external entries and any internal
 * body gate transfer to _PyEval_JitDiverted(). */
extern void _PyMethodJit_DivertWord(_PyJitUnit *unit, uint32_t i);

/* Divert every compiled word in a superseded M8 unit in one unseal/seal pass. */
extern void _PyMethodJit_DivertAll(_PyJitUnit *unit);

/* Release private M8 metadata attached to unit. */
extern void _PyMethodJit_FreeUnit(_PyJitUnit *unit);

/* Runtime helpers called from M8 generated code */
extern void _PyMethodJit_DeallocAndDrain(PyThreadState *tstate, PyObject *op);
#ifdef Py_REF_DEBUG
extern void _PyMethodJit_RefCloseAndDrain(PyThreadState *tstate, uint64_t word);
#endif
extern void _PyMethodJit_DrainFinalizers(PyThreadState *tstate);
extern void _PyMethodJit_TakeCallArgs(struct _PyInterpreterFrame *caller,
                                      struct _PyInterpreterFrame *child,
                                      const _PyIRWord *head,
                                      int64_t dst_off, int64_t first,
                                      int64_t count);
extern void _PyMethodJit_SpendArgs(struct _PyInterpreterFrame *frame,
                                   const _PyIRWord *head,
                                   int64_t kept_slot);

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_METHOD_JIT_H */
