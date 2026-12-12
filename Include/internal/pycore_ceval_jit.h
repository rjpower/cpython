#ifndef Py_INTERNAL_CEVAL_JIT_H
#define Py_INTERNAL_CEVAL_JIT_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_interpframe_structs.h"  // _PyInterpreterFrame
#include "pycore_jit_config.h"           // _PY_JIT_SUPPORTED
#include "pycore_structs.h"              // _PyInstr, _PyIRWord

/* Tail-call evaluator calling convention and JIT exit entrypoints shared
 * between Python/ceval_tail.h and Python/jit/** so JIT TUs never include
 * private Python/ceval_*.h headers. */

#define _Py_IR_TAIL_PRESERVE_NONE 0     // arguments in r12-r15; all scratch
#define _Py_IR_TAIL_NO_CALLEE_SAVED 1   // arguments in rdi, rsi, rdx, rcx; all scratch
#define _Py_IR_TAIL_SYSV 2              // SysV: rbx, r12-r15 hold the driver's values
#if defined(__clang__) && __has_attribute(preserve_none)
#  define Py_IR_TAIL_CC __attribute__((preserve_none))
#  define _Py_IR_TAIL_FORM _Py_IR_TAIL_PRESERVE_NONE
#elif !defined(__clang__) && defined(__x86_64__) && \
      __has_attribute(no_callee_saved_registers)
#  define Py_IR_TAIL_CC __attribute__((no_callee_saved_registers))
#  define _Py_IR_TAIL_FORM _Py_IR_TAIL_NO_CALLEE_SAVED
#else
#  define Py_IR_TAIL_CC
#  define _Py_IR_TAIL_FORM _Py_IR_TAIL_SYSV
#endif

#define Py_IR_TAIL_PARAMS \
    PyThreadState *tstate, _PyInterpreterFrame *frame, \
    _PyInstr *next_instr, _PyIRWord ir_word

#ifndef Py_MUSTTAIL
#  define Py_MUSTTAIL __attribute__((musttail))
#endif

typedef PyValue (Py_IR_TAIL_CC *_PyIRTailFn)(Py_IR_TAIL_PARAMS);

/* Evaluator entries (Python/ceval_normal.c, Python/ceval_observing.c) */
extern Py_IR_TAIL_CC PyValue _PyEval_EnterNormal(Py_IR_TAIL_PARAMS);
extern Py_IR_TAIL_CC PyValue _PyEval_EnterObserving(Py_IR_TAIL_PARAMS);

#ifdef _PY_JIT_SUPPORTED
/* Exits from compiled JIT code into the normal evaluator
 * (Python/ceval_evaluator.h). */
extern Py_IR_TAIL_CC PyValue _PyEval_JitDispatch(Py_IR_TAIL_PARAMS);
extern Py_IR_TAIL_CC PyValue _PyEval_JitInterpret(Py_IR_TAIL_PARAMS);
extern Py_IR_TAIL_CC PyValue _PyEval_JitDiverted(Py_IR_TAIL_PARAMS);
extern Py_IR_TAIL_CC PyValue _PyEval_JitMiss(Py_IR_TAIL_PARAMS);
extern Py_IR_TAIL_CC PyValue _PyEval_JitProcessError(Py_IR_TAIL_PARAMS);
extern Py_IR_TAIL_CC PyValue _PyEval_JitBadEntry(Py_IR_TAIL_PARAMS);
extern Py_IR_TAIL_CC PyValue _PyEval_JitTraceHot(Py_IR_TAIL_PARAMS);
#endif

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_CEVAL_JIT_H */
