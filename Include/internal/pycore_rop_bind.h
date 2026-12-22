/*
 * Module-function-to-ROP binding descriptors (_PyRopBinding) and inline
 * bound-call adapters connecting C PyMethodDef entries to generated binding
 * tables (Python/generated_rop_bindings_<module>.h) via Python/rop_bind.c.
 *
 * Modules register their static binding tables at creation. Adapters borrow
 * arguments and return _PyRop_BOUND_VALUE with a new owner in *out, or
 * _PyRop_BOUND_REFUSED (without side effects) to fall back to the generic
 * call. Compile-time table generation lives in Tools/cases_generator/.
 */

#ifndef Py_INTERNAL_ROP_BIND_H
#define Py_INTERNAL_ROP_BIND_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_value.h"         // PyValue

#define _PyRop_BOUND_VALUE 0
#define _PyRop_BOUND_REFUSED 1

typedef int (*_PyRopAdapter1)(PyValueBorrow, PyValue *);
typedef int (*_PyRopAdapter2)(PyValueBorrow, PyValueBorrow, PyValue *);

typedef struct _PyRopBinding {
    const char *name;           // the function's ml_name
    uint8_t arity;
    uint16_t id;                // the binding's number: its trace template
    union {
        _PyRopAdapter1 a1;
        _PyRopAdapter2 a2;
    } adapter;
    const PyMethodDef *def;     // the function's definition, once registered
} _PyRopBinding;

/* Register a module's bindings: each finds its definition in methods by
 * name.  The tables and the definitions are static and shared by the
 * interpreters, so a second registration of a table changes nothing. */
PyAPI_FUNC(int) _PyRop_RegisterBindings(PyMethodDef *methods, _PyRopBinding *table,
                                        size_t n);

/* The binding of definition def that takes nargs arguments, or NULL */
extern const _PyRopBinding *_PyRop_FindBinding(const PyMethodDef *def, int nargs);

/* The registered binding of the function named name, or NULL (tests) */
PyAPI_FUNC(const _PyRopBinding *) _PyRop_BindingNamed(const char *name);

/* call.Bound1 and call.Bound2: the binding's body on borrowed arguments */
PYJIT_EXTERN(int)
_PyRop_CallBound1(const _PyRopBinding *b, PyValueBorrow a0, PyValue *out);
static inline Py_ALWAYS_INLINE int
_PyRop_CallBound1_inline(const _PyRopBinding *b, PyValueBorrow a0, PyValue *out)
{
    return b->adapter.a1(a0, out);
}
#define _PyRop_CallBound1(...) _PyRop_CallBound1_inline(__VA_ARGS__)

PYJIT_EXTERN(int)
_PyRop_CallBound2(const _PyRopBinding *b, PyValueBorrow a0, PyValueBorrow a1,
                  PyValue *out);
static inline Py_ALWAYS_INLINE int
_PyRop_CallBound2_inline(const _PyRopBinding *b, PyValueBorrow a0, PyValueBorrow a1,
                         PyValue *out)
{
    return b->adapter.a2(a0, a1, out);
}
#define _PyRop_CallBound2(...) _PyRop_CallBound2_inline(__VA_ARGS__)

struct _PyInterpreterFrame;
/* Release the temporary arguments of a call word (Python/ceval_call.c). */
extern void _PyRop_SpendArgs(struct _PyInterpreterFrame *frame,
                             const uint64_t *head, const PyValue *kept);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_ROP_BIND_H */
