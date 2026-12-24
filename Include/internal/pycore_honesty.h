/* Honesty scopes (Python/honesty.c): in an assert build, a call of an extern
 * runs under the events its declared effects forbid, and the runtime checks
 * each event where it happens.  An extern declared to run no Python that
 * runs the evaluator or a finalizer entry, one declared to allocate nothing
 * that creates an object, and one declared to raise nothing that sets an
 * exception, abort with the extern's name (V8's DisallowJavascriptExecution
 * is the model).  In a release build every macro here is the bare call.
 *
 * The generator computes each extern's mask (rop_cgen.honesty_forbid); the
 * interpreter's arms, the reference evaluator's wrappers and the trace's
 * evaluation adapters call the extern through _PyRop_Extern; a trace's own
 * call sets the scope inline (_PyJitOpInfo.scope). */

#ifndef Py_INTERNAL_HONESTY_H
#define Py_INTERNAL_HONESTY_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include <stdbool.h>
#include <stdint.h>

/* The events a scope forbids */
#define _PyHonesty_PYTHON 1u    /* the evaluator or a finalizer entry runs */
#define _PyHonesty_ALLOC 2u     /* an object is created */
#define _PyHonesty_RAISE 4u     /* an exception is set */

/* Py_NO_HONESTY_SCOPES: a test module that undefines NDEBUG for its own
 * asserts (Modules/_testinternalcapi/parts.h) in a runtime built without */
#if !defined(NDEBUG) && !defined(Py_NO_HONESTY_SCOPES)
#  define Py_HONESTY_SCOPES 1
#endif

#ifdef Py_HONESTY_SCOPES

typedef struct {
    uint8_t forbid;
    const char *extern_name;   /* the extern (or runtime routine) in force */
} _PyHonestyScope;

/* Make the scope (forbid, name) current for this OS thread and return the
 * scope it replaces, for _PyHonesty_Leave */
PyAPI_FUNC(_PyHonestyScope) _PyHonesty_Enter(uint8_t forbid, const char *name);
/* As _PyHonesty_Enter, keeping the events of the scope in force too */
PyAPI_FUNC(_PyHonestyScope) _PyHonesty_Narrow(uint8_t forbid, const char *name);
PyAPI_FUNC(void) _PyHonesty_Leave(const _PyHonestyScope *previous);
/* Abort when the current scope forbids event; site names where it happened */
PyAPI_FUNC(void) _PyHonesty_Check(uint8_t event, const char *site);
/* Direct static-TLS offset of _PyHonestyScope from the thread pointer.
 * Always check .valid rather than comparing .offset against 0 or -1. */
typedef struct {
    int32_t offset;
    bool valid;
} JitTlsOffset;

#define JIT_TLS_OFFSET_NONE ((JitTlsOffset){0, false})

/* The current scope's offset from the thread pointer, the same in every
 * thread (static TLS): a trace sets the scope of its calls by TP-relative
 * moves, as a call to _PyHonesty_Enter would clobber the call's arguments.
 * Returns JIT_TLS_OFFSET_NONE (.valid == false) when unsupported. */
PyAPI_FUNC(JitTlsOffset) _PyHonesty_ThreadOffset(void);

/* Call an extern under its scope.  EXPR is the call expression, which may
 * be void; scopes nest, as an extern that runs Python enters arms that
 * enter their own. */
#  define _PyRop_Extern(FORBID, NAME, EXPR) \
    ({ _PyHonestyScope _py_honesty_previous \
           __attribute__((cleanup(_PyHonesty_Leave))) = \
           _PyHonesty_Enter((FORBID), (NAME)); \
       EXPR; })

/* The rest of the enclosing block runs with event forbidden too */
#  define _PyHonesty_NARROW(EVENT, NAME) \
    _PyHonestyScope _py_honesty_narrowed \
        __attribute__((cleanup(_PyHonesty_Leave), unused)) = \
        _PyHonesty_Narrow((EVENT), (NAME))
#  define _PyHonesty_CHECK(EVENT, SITE) _PyHonesty_Check((EVENT), (SITE))

#else

#  define _PyRop_Extern(FORBID, NAME, EXPR) (EXPR)
#  define _PyHonesty_NARROW(EVENT, NAME) ((void)0)
#  define _PyHonesty_CHECK(EVENT, SITE) ((void)0)

#endif

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_HONESTY_H */
