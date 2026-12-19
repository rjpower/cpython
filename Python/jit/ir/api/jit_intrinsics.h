/*
 * Declarative intrinsic descriptor table (_PyJit_Intrinsics), match
 * record (_PyJitIntrinsicMatch), and O(1) matcher API for Method and Trace
 * call expansion.
 *
 * Resolves static builtin PyMethodDef/PyCFunction and _PyRopBinding targets
 * once via _PyOnceFlag and caches per-interpreter callable words so
 * _PyJitIntrinsic_Match() avoids per-compile tp_methods walks.
 *
 * Descriptor rows come from ir/intrinsics.def; shared IR sequence emission
 * lives in ir/intrinsic_emit.c.
 */

#ifndef Py_JIT_IR_API_INTRINSICS_H
#define Py_JIT_IR_API_INTRINSICS_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_collections.h"
#include "pycore_feedback.h"
#include "jit_ir.h"

typedef enum {
    _PyJIT_INTRIN_LEN = 0,
    _PyJIT_INTRIN_ISINSTANCE,
    _PyJIT_INTRIN_ABS,
    _PyJIT_INTRIN_MATH_SQRT,
    _PyJIT_INTRIN_MATH_FLOOR,
    _PyJIT_INTRIN_MATH_CEIL,
    _PyJIT_INTRIN_INT_CALL,
    _PyJIT_INTRIN_LIST_APPEND,
    _PyJIT_INTRIN_LIST_POP0,
    _PyJIT_INTRIN_DICT_GET,
    _PyJIT_INTRIN_SET_ADD,
    _PyJIT_INTRIN_SET_NEW0,
    _PyJIT_INTRIN_DEQUE_APPEND,
    _PyJIT_INTRIN_STR_STARTSWITH,
    _PyJIT_INTRIN_STR_ENDSWITH,
    _PyJIT_INTRIN_ISSUBCLASS,
    _PyJIT_INTRIN_GETATTR,
    _PyJIT_INTRIN_HASATTR,
    _PyJIT_INTRIN_COUNT
} _PyJitIntrinsicId;

enum {
    _PyJIT_INTRIN_BOUND1        = 0,
    _PyJIT_INTRIN_BOUND2        = 1,
    _PyJIT_INTRIN_BOUND_METHOD2 = 2,
    _PyJIT_INTRIN_DESCR_FAST    = 3,
    _PyJIT_INTRIN_DESCR_EXT     = 4,
    _PyJIT_INTRIN_BUILTIN_FAST  = 5,
    _PyJIT_INTRIN_TYPE_CALL     = 6,
    _PyJIT_INTRIN_BOUND_CFUNC   = 7,
};

enum {
    _PyJIT_INTRIN_PURE         = 0,
    _PyJIT_INTRIN_READS        = 1,
    _PyJIT_INTRIN_MUTATES_RECV = 2,
};

enum {
    _PyJIT_INTRIN_METHOD = 1u << 0,
    _PyJIT_INTRIN_TRACE  = 1u << 1,
    _PyJIT_INTRIN_BOTH   = _PyJIT_INTRIN_METHOD | _PyJIT_INTRIN_TRACE,
};

typedef struct {
    _PyJitIntrinsicId id;
    uint8_t           call_kind;
    uint8_t           min_args;
    uint8_t           max_args;
    uint8_t           effects;     /* _PyJIT_INTRIN_PURE / READS / MUTATES_RECV */
    uint8_t           tiers;       /* _PyJIT_INTRIN_METHOD | _PyJIT_INTRIN_TRACE */
    uint16_t          shared_op;   /* direct machine IR op, or _PyJIT_OP_COUNT */
    PyTypeObject     *owner_type;  /* static builtin type, or NULL */
    const char       *name;
} _PyJitIntrinsicDesc;

typedef struct {
    const _PyJitIntrinsicDesc    *desc;
    PyCFunction                   meth;       /* resolved C function to guard against */
    uint64_t                      descr_word; /* expected descriptor/callable word */
    _PyCollectionsDequeAppendInfo deque_append; /* populated for DEQUE_APPEND */
} _PyJitIntrinsicMatch;

PyAPI_DATA(const _PyJitIntrinsicDesc) _PyJit_Intrinsics[_PyJIT_INTRIN_COUNT];

/* Single matcher used by Method expand, Method inliner, and Trace expand_calls.
 * Static builtin PyMethodDef/PyCFunction and _PyRopBinding pointers are
 * resolved once via _PyOnceFlag (zero per-compile tp_methods walks!).
 * Returns 1 with *out populated on match, 0 on no match. */
PyAPI_FUNC(int) _PyJitIntrinsic_Match(
    PyInterpreterState *interp,
    uint8_t tier_bit, uint8_t call_kind, int arg_n,
    const _PyJitIR *ir, _PyJitRef callee_or_meth_ref,
    const _PyFbCall *cfb,
    _PyJitIntrinsicMatch *out);

/* Release per-interpreter cached intrinsic pointers during interpreter fini. */
PyAPI_FUNC(void) _PyJitIntrinsic_FiniInterpreter(PyInterpreterState *interp);

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_IR_API_INTRINSICS_H */
