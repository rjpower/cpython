#ifndef Py_INTERNAL_FUNCTION_H
#define Py_INTERNAL_FUNCTION_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_value_slots.h"   // _Py_vectorcallvaluefunc

/* The object vectorcall of a Python function: the thunk over its value
   vectorcall (value-api-m3.md, D8). Its name stays exported, because the
   interpreter's guard and PyFunction_SetVectorcall() compare against it. */
PyAPI_FUNC(PyObject *) _PyFunction_Vectorcall(
    PyObject *func,
    PyObject *const *stack,
    size_t nargsf,
    PyObject *kwnames);


#define FUNC_VERSION_UNSET 0
#define FUNC_VERSION_CLEARED 1
#define FUNC_VERSION_FIRST_VALID 2

/* Packed call-dispatch metadata stored in PyFunctionObject.func_call_meta,
 * synchronized whenever func_code is initialized or reassigned:
 *   bits [0..15]:  co_argcount (valid when SIMPLE_DEF or EXACT_FAST is set)
 *   bit  16:       _Py_FUNC_META_EXACT_FAST — co_kwonlyargcount == 0,
 *                  0 <= co_argcount <= 4, no VARARGS/VARKEYWORDS/GEN/CORO/AGEN
 *   bit  17:       _Py_FUNC_META_OPTIMIZED  — (co_flags & CO_OPTIMIZED) != 0
 *   bit  18:       _Py_FUNC_META_SIMPLE_DEF — co_kwonlyargcount == 0,
 *                  0 <= co_argcount <= 0xFFFF, no VARARGS/VARKEYWORDS/GEN/CORO/AGEN */
#define _Py_FUNC_META_ARGCOUNT_MASK 0xFFFFu
#define _Py_FUNC_META_EXACT_FAST    (1u << 16)
#define _Py_FUNC_META_OPTIMIZED     (1u << 17)
#define _Py_FUNC_META_SIMPLE_DEF    (1u << 18)
/* Bit 30: set when prelower_process_item() walked this function; mutating its
 * code/defaults/kwdefaults/closure bumps prelower_cache.code_epoch. */
#define _Py_FUNC_META_PRELOWER_SEEN    (1u << 30)

extern PyFunctionObject* _PyFunction_FromConstructor(PyFrameConstructor *constr);


static inline int
_PyFunction_IsVersionValid(uint32_t version)
{
    return version >= FUNC_VERSION_FIRST_VALID;
}

/* Validated PyFunctionObject.func_version (>= FUNC_VERSION_FIRST_VALID).
 * Prevents sentinel versions (0 = UNSET, 1 = CLEARED) from reaching JIT
 * specialization guards or inline plans. */
typedef struct {
    uint32_t value;
} JitFunctionVersion;

static inline int
jit_function_version(uint32_t raw, JitFunctionVersion *out)
{
    if (!_PyFunction_IsVersionValid(raw)) {
        return 0;
    }
    out->value = raw;
    return 1;
}

// Exported for external JIT support
PyAPI_FUNC(uint32_t) _PyFunction_GetVersionForCurrentState(PyFunctionObject *func);
PyAPI_FUNC(void) _PyFunction_SetVersion(PyFunctionObject *func, uint32_t version);
void _PyFunction_ClearCodeByVersion(uint32_t version);

extern PyObject *_Py_set_function_type_params(
    PyThreadState* unused, PyObject *func, PyObject *type_params);


/* See pycore_code.h for explanation about what "stateless" means. */

PyAPI_FUNC(int)
_PyFunction_VerifyStateless(PyThreadState *, PyObject *);

static inline PyObject* _PyFunction_GET_BUILTINS(PyObject *func) {
    return _PyFunction_CAST(func)->func_builtins;
}
#define _PyFunction_GET_BUILTINS(func) _PyFunction_GET_BUILTINS(_PyObject_CAST(func))


/* Get the callable wrapped by a classmethod.
   Returns a borrowed reference.
   The caller must ensure 'cm' is a classmethod object. */
PyAPI_FUNC(PyObject *) _PyClassMethod_GetFunc(PyObject *cm);

/* Get the callable wrapped by a staticmethod.
   Returns a borrowed reference.
   The caller must ensure 'sm' is a staticmethod object. */
extern PyObject *_PyStaticMethod_GetFunc(PyObject *sm);


#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_FUNCTION_H */
