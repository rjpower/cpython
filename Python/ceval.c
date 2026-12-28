/* Execute compiled code */

#include "ceval_shared.h"
#include "pycore_exceptions.h"    // _PyException_AttachLazyTB()


#ifdef HAVE_PTHREAD_NP_H
#  include <pthread_np.h>         // pthread_attr_get_np()
#endif


int
Py_GetRecursionLimit(void)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    return interp->ceval.recursion_limit;
}

void
Py_SetRecursionLimit(int new_limit)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    _PyEval_StopTheWorld(interp);
    interp->ceval.recursion_limit = new_limit;
    _Py_FOR_EACH_TSTATE_BEGIN(interp, p) {
        p->py_recursion_limit = new_limit;
        /* The thread's next start raises it to the new limit */
        _Py_atomic_store_int_relaxed(&p->depth_soft, 0);
    }
    _Py_FOR_EACH_TSTATE_END(interp);
    _PyEval_StartTheWorld(interp);
}

int
_Py_ReachedRecursionLimitWithMargin(PyThreadState *tstate, int margin_count)
{
    uintptr_t here_addr = _Py_get_machine_stack_pointer();
    _PyThreadStateImpl *_tstate = (_PyThreadStateImpl *)tstate;
#if _Py_STACK_GROWS_DOWN
    if (here_addr > _tstate->c_stack_soft_limit + margin_count * _PyOS_STACK_MARGIN_BYTES) {
#else
    if (here_addr <= _tstate->c_stack_soft_limit - margin_count * _PyOS_STACK_MARGIN_BYTES) {
#endif
        return 0;
    }
    if (_tstate->c_stack_hard_limit == 0) {
        _Py_InitializeRecursionLimits(tstate);
    }
#if _Py_STACK_GROWS_DOWN
    return here_addr <= _tstate->c_stack_soft_limit + margin_count * _PyOS_STACK_MARGIN_BYTES &&
        here_addr >= _tstate->c_stack_soft_limit - 2 * _PyOS_STACK_MARGIN_BYTES;
#else
    return here_addr > _tstate->c_stack_soft_limit - margin_count * _PyOS_STACK_MARGIN_BYTES &&
        here_addr <= _tstate->c_stack_soft_limit + 2 * _PyOS_STACK_MARGIN_BYTES;
#endif
}

#if defined(_Py_LINKER_THREAD_STACK_SIZE)
#  define Py_C_STACK_SIZE _Py_LINKER_THREAD_STACK_SIZE
#elif defined(__s390x__)
#  define Py_C_STACK_SIZE 320000
#elif defined(_WIN32)
   // Don't define Py_C_STACK_SIZE, ask the O/S
#elif defined(__ANDROID__)
#  define Py_C_STACK_SIZE 1200000
#elif defined(__sparc__)
#  define Py_C_STACK_SIZE 1600000
#elif defined(__hppa__) || defined(__powerpc64__)
#  define Py_C_STACK_SIZE 2000000
#else
#  define Py_C_STACK_SIZE 4000000
#endif

#if defined(__EMSCRIPTEN__)

// Temporary workaround to make `pthread_getattr_np` work on Emscripten.
// Emscripten 4.0.6 will contain a fix:
// https://github.com/emscripten-core/emscripten/pull/23887

#include "emscripten/stack.h"

#define pthread_attr_t workaround_pthread_attr_t
#define pthread_attr_init workaround_pthread_attr_init
#define pthread_getattr_np workaround_pthread_getattr_np
#define pthread_attr_getguardsize workaround_pthread_attr_getguardsize
#define pthread_attr_getstack workaround_pthread_attr_getstack
#define pthread_attr_destroy workaround_pthread_attr_destroy

typedef struct {
    void *_a_stackaddr;
    size_t _a_stacksize, _a_guardsize;
} pthread_attr_t;

extern __attribute__((__visibility__("hidden"))) unsigned __default_guardsize;

int pthread_attr_init(pthread_attr_t *a)
{
	return 0;
}

// Modified version of pthread_getattr_np from the upstream PR.

int pthread_getattr_np(pthread_t thread, pthread_attr_t *attr) {
  attr->_a_stackaddr = (void*)emscripten_stack_get_base();
  attr->_a_stacksize = emscripten_stack_get_base() - emscripten_stack_get_end();
  attr->_a_guardsize = __default_guardsize;
  return 0;
}

// These three functions copied without any changes from Emscripten libc.

int pthread_attr_getguardsize(const pthread_attr_t *restrict a, size_t *restrict size)
{
	*size = a->_a_guardsize;
	return 0;
}

int pthread_attr_getstack(const pthread_attr_t *restrict a, void **restrict addr, size_t *restrict size)
{
/// XXX musl is not standard-conforming? It should not report EINVAL if _a_stackaddr is zero, and it should
///     report EINVAL if a is null: http://pubs.opengroup.org/onlinepubs/009695399/functions/pthread_attr_getstack.html
	if (!a) return EINVAL;
//	if (!a->_a_stackaddr)
//		return EINVAL;

	*size = a->_a_stacksize;
	*addr = (void *)(a->_a_stackaddr - *size);
	return 0;
}

int pthread_attr_destroy(pthread_attr_t *a)
{
	return 0;
}

#endif

static void
hardware_stack_limits(uintptr_t *base, uintptr_t *top, uintptr_t sp)
{
#ifdef WIN32
    ULONG_PTR low, high;
    GetCurrentThreadStackLimits(&low, &high);
    *top = (uintptr_t)high;
    ULONG guarantee = 0;
#ifdef MS_WINDOWS_DESKTOP
    SetThreadStackGuarantee(&guarantee);
#endif
    *base = (uintptr_t)low + guarantee;
#elif defined(__APPLE__)
    pthread_t this_thread = pthread_self();
    void *stack_addr = pthread_get_stackaddr_np(this_thread); // top of the stack
    size_t stack_size = pthread_get_stacksize_np(this_thread);
    *top = (uintptr_t)stack_addr;
    *base = ((uintptr_t)stack_addr) - stack_size;
#else
    // musl supports HAVE_PTHREAD_GETATTR_NP, but the resulting stack size
    // (on alpine at least) is much smaller than expected and imposes undue
    // limits compared to the old stack size estimation. musl doesn't give
    // us a way to detect it, so we have to assume any non-glibc,
    // non-Android Linux is musl and mustn't rely on pthread_getattr_np.
#  if (defined(HAVE_PTHREAD_GETATTR_NP) || defined(_Py_HAVE_PTHREAD_ATTR_GET_NP)) \
        && !defined(_AIX) && !defined(__NetBSD__) \
        && (defined(__GLIBC__) || defined(__ANDROID__) || !defined(__linux__))
    size_t stack_size, guard_size;
    void *stack_addr;
    pthread_attr_t attr;

    int err = pthread_attr_init(&attr);
#ifdef _Py_HAVE_PTHREAD_ATTR_GET_NP
    err |= pthread_attr_get_np(pthread_self(), &attr);
#else
    err |= pthread_getattr_np(pthread_self(), &attr);
#endif
    if (err == 0) {
        err = pthread_attr_getguardsize(&attr, &guard_size);
        err |= pthread_attr_getstack(&attr, &stack_addr, &stack_size);
        err |= pthread_attr_destroy(&attr);
    }
    if (err == 0) {
        *base = ((uintptr_t)stack_addr) + guard_size;
        *top = (uintptr_t)stack_addr + stack_size;
        return;
    }
#  endif

    // Add some space for caller function then round to minimum page size
    // This is a guess at the top of the stack, but should be a reasonably
    // good guess if called from _PyThreadState_Attach when creating a thread.
    // If the thread is attached deep in a call stack, then the guess will be poor.
#if _Py_STACK_GROWS_DOWN
    uintptr_t top_addr = _Py_SIZE_ROUND_UP(sp + 8*sizeof(void*), SYSTEM_PAGE_SIZE);
    *top = top_addr;
    *base = top_addr - Py_C_STACK_SIZE;
#  else
    uintptr_t base_addr = _Py_SIZE_ROUND_DOWN(sp - 8*sizeof(void*), SYSTEM_PAGE_SIZE);
    *base = base_addr;
    *top = base_addr + Py_C_STACK_SIZE;
#endif
#endif
}

static void
tstate_set_stack(PyThreadState *tstate,
                 uintptr_t base, uintptr_t top)
{
    assert(base < top);
    assert((top - base) >= _PyOS_MIN_STACK_SIZE);

#ifdef _Py_THREAD_SANITIZER
    // Thread sanitizer crashes if we use more than half the stack.
    uintptr_t stacksize = top - base;
#  if _Py_STACK_GROWS_DOWN
    base += stacksize/2;
#  else
    top -= stacksize/2;
#  endif
#endif
    _PyThreadStateImpl *_tstate = (_PyThreadStateImpl *)tstate;
#if _Py_STACK_GROWS_DOWN
    _tstate->c_stack_top = top;
    _tstate->c_stack_hard_limit = base + _PyOS_STACK_MARGIN_BYTES;
    _tstate->c_stack_soft_limit = base + _PyOS_STACK_MARGIN_BYTES * 2;
#  ifndef NDEBUG
    // Sanity checks
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)tstate;
    assert(ts->c_stack_hard_limit <= ts->c_stack_soft_limit);
    assert(ts->c_stack_soft_limit < ts->c_stack_top);
#  endif
#else
    _tstate->c_stack_top = base;
    _tstate->c_stack_hard_limit = top - _PyOS_STACK_MARGIN_BYTES;
    _tstate->c_stack_soft_limit = top - _PyOS_STACK_MARGIN_BYTES * 2;
#  ifndef NDEBUG
    // Sanity checks
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)tstate;
    assert(ts->c_stack_hard_limit >= ts->c_stack_soft_limit);
    assert(ts->c_stack_soft_limit > ts->c_stack_top);
#  endif
#endif
}

void
_Py_InitializeRecursionLimits(PyThreadState *tstate)
{
    uintptr_t base, top;
    uintptr_t here_addr = _Py_get_machine_stack_pointer();
    hardware_stack_limits(&base, &top, here_addr);
    assert(top != 0);

    tstate_set_stack(tstate, base, top);
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)tstate;
    ts->c_stack_init_base = base;
    ts->c_stack_init_top = top;
}

int
PyUnstable_ThreadState_SetStackProtection(PyThreadState *tstate,
                                void *stack_start_addr, size_t stack_size)
{
    if (stack_size < _PyOS_MIN_STACK_SIZE) {
        PyErr_Format(PyExc_ValueError,
                     "stack_size must be at least %zu bytes",
                     _PyOS_MIN_STACK_SIZE);
        return -1;
    }

    uintptr_t base = (uintptr_t)stack_start_addr;
    uintptr_t top = base + stack_size;
    tstate_set_stack(tstate, base, top);
    return 0;
}

void
PyUnstable_ThreadState_ResetStackProtection(PyThreadState *tstate)
{
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)tstate;
    if (ts->c_stack_init_top != 0) {
        tstate_set_stack(tstate,
                         ts->c_stack_init_base,
                         ts->c_stack_init_top);
        return;
    }

    _Py_InitializeRecursionLimits(tstate);
}

/* The function _Py_EnterRecursiveCallTstate() only calls _Py_CheckRecursiveCall()
   if the stack pointer is beyond c_stack_soft_limit. */
int
_Py_CheckRecursiveCall(PyThreadState *tstate, const char *where)
{
    _PyThreadStateImpl *_tstate = (_PyThreadStateImpl *)tstate;
    uintptr_t here_addr = _Py_get_machine_stack_pointer();
    assert(_tstate->c_stack_soft_limit != 0);
    assert(_tstate->c_stack_hard_limit != 0);
#if _Py_STACK_GROWS_DOWN
    if (here_addr < _tstate->c_stack_hard_limit) {
        if (here_addr < _tstate->c_stack_hard_limit - _PyOS_STACK_MARGIN_BYTES) {
            // Far out of bounds -- Assume stack switching has occurred
            return 0;
        }
        int kbytes_used = (int)(_tstate->c_stack_top - here_addr)/1024;
#else
    if (here_addr > _tstate->c_stack_hard_limit) {
        if (here_addr > _tstate->c_stack_hard_limit + _PyOS_STACK_MARGIN_BYTES) {
            // Far out of bounds -- Assume stack switching has occurred
            return 0;
        }
        int kbytes_used = (int)(here_addr - _tstate->c_stack_top)/1024;
#endif
        /* Too much stack used to safely raise an exception. Give up. */
        char buffer[80];
        snprintf(buffer, 80, "Unrecoverable stack overflow (used %d kB)%s", kbytes_used, where);
        Py_FatalError(buffer);
    }
    if (tstate->recursion_headroom) {
        return 0;
    }
    else {
#if _Py_STACK_GROWS_DOWN
        int kbytes_used = (int)(_tstate->c_stack_top - here_addr)/1024;
#else
        int kbytes_used = (int)(here_addr - _tstate->c_stack_top)/1024;
#endif
        tstate->recursion_headroom++;
        _PyErr_Format(tstate, PyExc_RecursionError,
                    "Stack overflow (used %d kB)%s",
                    kbytes_used,
                    where);
        tstate->recursion_headroom--;
        return -1;
    }
}

const _Py_SpecialMethod _Py_SpecialMethods[] = {
    [SPECIAL___ENTER__] = {
        .name = &_Py_ID(__enter__),
        .error = (
            "'%N' object does not support the context manager protocol "
            "(missed __enter__ method)"
        ),
        .error_suggestion = (
            "'%N' object does not support the context manager protocol "
            "(missed __enter__ method) but it supports the asynchronous "
            "context manager protocol. Did you mean to use 'async with'?"
        )
    },
    [SPECIAL___EXIT__] = {
        .name = &_Py_ID(__exit__),
        .error = (
            "'%N' object does not support the context manager protocol "
            "(missed __exit__ method)"
        ),
        .error_suggestion = (
            "'%N' object does not support the context manager protocol "
            "(missed __exit__ method) but it supports the asynchronous "
            "context manager protocol. Did you mean to use 'async with'?"
        )
    },
    [SPECIAL___AENTER__] = {
        .name = &_Py_ID(__aenter__),
        .error = (
            "'%N' object does not support the asynchronous "
            "context manager protocol (missed __aenter__ method)"
        ),
        .error_suggestion = (
            "'%N' object does not support the asynchronous context manager "
            "protocol (missed __aenter__ method) but it supports the context "
            "manager protocol. Did you mean to use 'with'?"
        )
    },
    [SPECIAL___AEXIT__] = {
        .name = &_Py_ID(__aexit__),
        .error = (
            "'%N' object does not support the asynchronous "
            "context manager protocol (missed __aexit__ method)"
        ),
        .error_suggestion = (
            "'%N' object does not support the asynchronous context manager "
            "protocol (missed __aexit__ method) but it supports the context "
            "manager protocol. Did you mean to use 'with'?"
        )
    }
};

const size_t _Py_FunctionAttributeOffsets[] = {
    [MAKE_FUNCTION_CLOSURE] = offsetof(PyFunctionObject, func_closure),
    [MAKE_FUNCTION_ANNOTATIONS] = offsetof(PyFunctionObject, func_annotations),
    [MAKE_FUNCTION_KWDEFAULTS] = offsetof(PyFunctionObject, func_kwdefaults),
    [MAKE_FUNCTION_DEFAULTS] = offsetof(PyFunctionObject, func_defaults),
    [MAKE_FUNCTION_ANNOTATE] = offsetof(PyFunctionObject, func_annotate),
};

// PEP 634: Structural Pattern Matching


// Return a tuple of values corresponding to keys, with error checks for
// duplicate/missing keys.
PyObject *
_PyEval_MatchKeys(PyThreadState *tstate, PyObject *map, PyObject *keys)
{
    assert(PyTuple_CheckExact(keys));
    Py_ssize_t nkeys = PyTuple_GET_SIZE(keys);
    if (!nkeys) {
        // No keys means no items.
        return PyTuple_New(0);
    }
    PyObject *seen = NULL;
    PyObject *dummy = NULL;
    PyObject *values = NULL;
    PyObject *key = NULL;
    // We use the two argument form of map.get(key, default) for two reasons:
    // - Atomically check for a key and get its value without error handling.
    // - Don't cause key creation or resizing in dict subclasses like
    //   collections.defaultdict that define __missing__ (or similar).
    PyValue get = PyValue_NULL;
    /* The caller owns map and keys; dummy is owned here. */
    PyValueBorrow map_v = PyValue_FromObjectBorrow(map);
    _PyStatusValue found = _PyValue_GetMethod(map_v, &_Py_ID(get));
    if (found.status < 0) {
        goto fail;
    }
    get = found.value;
    int has_self = found.status > 0;
    seen = PySet_New(NULL);
    if (seen == NULL) {
        goto fail;
    }
    // dummy = object()
    dummy = _PyObject_CallNoArgs((PyObject *)&PyBaseObject_Type);
    if (dummy == NULL) {
        goto fail;
    }
    values = PyTuple_New(nkeys);
    if (values == NULL) {
        goto fail;
    }
    for (Py_ssize_t i = 0; i < nkeys; i++) {
        // The key stays a value, so an inline key is not boxed
        PyValueBorrow key_v = PyTuple_GET_VALUE(keys, i);
        if (_PySet_ContainsValue((PySetObject *)seen, key_v) || _PySet_AddValue((PySetObject *)seen, key_v)) {
            if (!_PyErr_Occurred(tstate)) {
                // Seen it before!
                PyValue key_owner = _PyTuple_GetValue(keys, i);
                key = PyValue_IsNull(key_owner) ? NULL
                    : _PyValue_AsObjectStealAt(key_owner, BOX_SITE_TUPLE);
                if (key != NULL) {
                    _PyErr_Format(tstate, PyExc_ValueError,
                                  "mapping pattern checks duplicate key (%R)", key);
                }
            }
            goto fail;
        }
        PyValue value;
        if (PyDict_CheckExact(map)) {
            // dict.get(key, dummy) without the call
            int r = _PyDict_GetValue((PyDictObject *)map, key_v, &value);
            if (r < 0) {
                goto fail;
            }
            if (r == 0) {
                // key not in map!
                Py_DECREF(values);
                values = Py_NewRef(Py_None);
                goto done;
            }
        }
        else {
            PyValue args[3];
            _PyValue_WindowPut(&args[0], map_v);
            _PyValue_WindowPut(&args[1], key_v);
            _PyValue_WindowPut(&args[2], PyValue_FromObjectBorrow(dummy));
            value = has_self
                ? _PyValue_Vectorcall(get, args, 3, NULL)
                : _PyValue_Vectorcall(get, &args[1], 2, NULL);
            if (PyValue_IsNull(value)) {
                goto fail;
            }
            if (PyValue_IsObject(value) &&
                PyValue_AsKnownObjectBorrow(value) == dummy) {
                // key not in map!
                PyValue_CLOSE(value);
                Py_DECREF(values);
                values = Py_NewRef(Py_None);
                goto done;
            }
        }
        PyTuple_SET_VALUE(values, i, value);
    }
    // Success:
done:
    PyValue_CLOSE(get);
    Py_DECREF(seen);
    Py_DECREF(dummy);
    Py_XDECREF(key);
    return values;
fail:
    PyValue_XCLOSE(get);
    Py_XDECREF(seen);
    Py_XDECREF(dummy);
    Py_XDECREF(values);
    Py_XDECREF(key);
    return NULL;
}

// Extract a named attribute from the subject, with additional bookkeeping to
// raise TypeErrors for repeated lookups. On failure, return NULL (with no
// error set). Use _PyErr_Occurred(tstate) to disambiguate.
static PyValue
match_class_attr(PyThreadState *tstate, PyValueBorrow subject, PyObject *type,
                 PyObject *name, PyObject *seen)
{
    assert(PyUnicode_Check(name));
    // Only check for duplicates if seen is not NULL.
    if (seen != NULL) {
        assert(PySet_CheckExact(seen));
        if (_PySet_ContainsValue((PySetObject *)seen, PyValue_FromObjectBorrow(name)) || _PySet_AddValue((PySetObject *)seen, PyValue_FromObjectBorrow(name))) {
            if (!_PyErr_Occurred(tstate)) {
                // Seen it before!
                _PyErr_Format(tstate, PyExc_TypeError,
                            "%s() got multiple sub-patterns for attribute %R",
                            ((PyTypeObject*)type)->tp_name, name);
            }
            return PyValue_NULL;
        }
    }
    // A missing attribute is a failed match, with no exception
    return _PyValue_GetOptionalAttr(subject, name).value;
}

// On success (match), return a tuple of extracted attributes. On failure (no
// match), return NULL. Use _PyErr_Occurred(tstate) to disambiguate.
PyObject*
(_PyEval_MatchClass)(PyThreadState *tstate, PyValueBorrow subject, PyValueBorrow type_value,
                     Py_ssize_t nargs, PyObject *kwargs)
{
    if (!PyValue_IsObject(type_value) ||
        !PyType_Check(PyValue_AsKnownObjectBorrow(type_value))) {
        const char *e = "class pattern must refer to a class";
        _PyErr_Format(tstate, PyExc_TypeError, e);
        return NULL;
    }
    PyObject *type = PyValue_AsKnownObjectBorrow(type_value);
    assert(PyTuple_CheckExact(kwargs));
    // First, an isinstance check:
    int isinstance = _PyValue_IsInstance(subject, PyValue_FromObjectBorrow(type));
    if (isinstance <= 0) {
        return NULL;
    }
    // Short circuit if there aren't any arguments:
    Py_ssize_t nkwargs = PyTuple_GET_SIZE(kwargs);
    Py_ssize_t nattrs = nargs + nkwargs;
    if (!nattrs) {
        return PyTuple_New(0);
    }
    // So far so good:
    PyObject *seen = NULL;
    // Only check for duplicates if there is at least one positional attribute
    // and two or more attributes in total. Duplicate keyword attributes are
    // detected during the compile stage and raise a SyntaxError.
    if (nargs > 0 && nattrs > 1) {
        seen = PySet_New(NULL);
        if (seen == NULL) {
            return NULL;
        }
    }
    PyObject *attrs = PyTuple_New(nattrs);
    if (attrs == NULL) {
        Py_XDECREF(seen);
        return NULL;
    }
    // NOTE: From this point on, goto fail on failure:
    PyObject *match_args = NULL;
    // First, the positional subpatterns:
    if (nargs) {
        int match_self = 0;
        if (PyObject_GetOptionalAttr(type, &_Py_ID(__match_args__), &match_args) < 0) {
            goto fail;
        }
        if (match_args) {
            if (!PyTuple_CheckExact(match_args)) {
                const char *e = "%s.__match_args__ must be a tuple (got %s)";
                _PyErr_Format(tstate, PyExc_TypeError, e,
                              ((PyTypeObject *)type)->tp_name,
                              Py_TYPE(match_args)->tp_name);
                goto fail;
            }
        }
        else {
            // _Py_TPFLAGS_MATCH_SELF is only acknowledged if the type does not
            // define __match_args__. This is natural behavior for subclasses:
            // it's as if __match_args__ is some "magic" value that is lost as
            // soon as they redefine it.
            match_args = PyTuple_New(0);
            match_self = PyType_HasFeature((PyTypeObject*)type,
                                            _Py_TPFLAGS_MATCH_SELF);
        }
        assert(PyTuple_CheckExact(match_args));
        Py_ssize_t allowed = match_self ? 1 : PyTuple_GET_SIZE(match_args);
        if (allowed < nargs) {
            const char *plural = (allowed == 1) ? "" : "s";
            _PyErr_Format(tstate, PyExc_TypeError,
                          "%s() accepts %zd positional sub-pattern%s (%zd given)",
                          ((PyTypeObject*)type)->tp_name,
                          allowed, plural, nargs);
            goto fail;
        }
        if (match_self) {
            // Easy. Copy the subject itself, and move on to kwargs.
            assert(PyValue_IsNull(PyTuple_GET_VALUE(attrs, 0)));
            PyTuple_SET_VALUE(attrs, 0, PyValue_DUP(subject));
        }
        else {
            for (Py_ssize_t i = 0; i < nargs; i++) {
                PyValueBorrow name_value = PyTuple_GET_VALUE(match_args, i);
                if (!PyValue_IsObject(name_value) ||
                    !PyUnicode_CheckExact(PyValue_AsKnownObjectBorrow(name_value))) {
                    _PyErr_Format(tstate, PyExc_TypeError,
                                  "__match_args__ elements must be strings "
                                  "(got %s)", PyValue_TYPE(name_value)->tp_name);
                    goto fail;
                }
                PyObject *name = PyValue_AsKnownObjectBorrow(name_value);
                PyValue attr = match_class_attr(tstate, subject, type, name,
                                                seen);
                if (PyValue_IsNull(attr)) {
                    goto fail;
                }
                assert(PyValue_IsNull(PyTuple_GET_VALUE(attrs, i)));
                PyTuple_SET_VALUE(attrs, i, attr);
            }
        }
        Py_CLEAR(match_args);
    }
    // Finally, the keyword subpatterns:
    for (Py_ssize_t i = 0; i < nkwargs; i++) {
        PyValueBorrow name_value = PyTuple_GET_VALUE(kwargs, i);
        if (!PyValue_IsObject(name_value) ||
            !PyUnicode_Check(PyValue_AsKnownObjectBorrow(name_value))) {
            _PyErr_Format(tstate, PyExc_TypeError,
                          "attribute name must be string, not '%.200s'",
                          PyValue_TYPE(name_value)->tp_name);
            goto fail;
        }
        PyObject *name = PyValue_AsKnownObjectBorrow(name_value);
        PyValue attr = match_class_attr(tstate, subject, type, name, seen);
        if (PyValue_IsNull(attr)) {
            goto fail;
        }
        assert(PyValue_IsNull(PyTuple_GET_VALUE(attrs, nargs + i)));
        PyTuple_SET_VALUE(attrs, nargs + i, attr);
    }
    Py_XDECREF(seen);
    return attrs;
fail:
    // We really don't care whether an error was raised or not... that's our
    // caller's problem. All we know is that the match failed.
    Py_XDECREF(match_args);
    Py_XDECREF(seen);
    Py_DECREF(attrs);
    return NULL;
}

static int do_raise(PyThreadState *tstate, PyObject *exc, PyObject *cause,
                    bool cause_is_number);

PyObject *
PyEval_EvalCode(PyObject *co, PyObject *globals, PyObject *locals)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (locals == NULL) {
        locals = globals;
    }
    PyObject *builtins = _PyDict_LoadBuiltinsFromGlobals(globals);
    if (builtins == NULL) {
        return NULL;
    }
    PyFrameConstructor desc = {
        .fc_globals = globals,
        .fc_builtins = builtins,
        .fc_name = ((PyCodeObject *)co)->co_name,
        .fc_qualname = ((PyCodeObject *)co)->co_name,
        .fc_code = co,
        .fc_defaults = NULL,
        .fc_kwdefaults = NULL,
        .fc_closure = NULL
    };
    PyFunctionObject *func = _PyFunction_FromConstructor(&desc);
    _Py_DECREF_BUILTINS(builtins);
    if (func == NULL) {
        return NULL;
    }
    EVAL_CALL_STAT_INC(EVAL_CALL_LEGACY);
    PyObject *res = _PyEval_Vector(tstate, func, locals, NULL, 0, NULL);
    Py_DECREF(func);
    return res;
}

/* Interpreter main loop */

PyObject *
PyEval_EvalFrame(PyFrameObject *f)
{
    /* Function kept for backward compatibility */
    PyThreadState *tstate = _PyThreadState_GET();
    return _PyEval_EvalFrame(tstate, f->f_frame, 0);
}

PyObject *
PyEval_EvalFrameEx(PyFrameObject *f, int throwflag)
{
    PyThreadState *tstate = _PyThreadState_GET();
    return _PyEval_EvalFrame(tstate, f->f_frame, throwflag);
}

static void
clear_value_arguments(_PyInterpreterFrame *frame, PyValue *arguments, int count)
{
    for (int i = count - 1; i >= 0; i--) {
        // a move: cleared below
        PyValue value = arguments[i];
        _PyFrame_WriteHome(frame, arguments + i, PyValue_NULL);
        PyValue_CLOSE(value);
    }
}

/* Two-word results of the helpers that handlers call: returned in rax:rdx
 * under the x86-64 SysV ABI, so a handler keeps no addressable local for
 * them (pyjit/design/proposals/register-ir-v2-a3.md 3.5, R-a).
 * _PyStatusValue is in pycore_value.h. */

/* Raise the SystemError of a failed revalidation. An operation error can be
 * pending; it becomes the SystemError's __cause__ (as in
 * _Py_CheckFunctionResult) instead of being discarded. */
void
_PyEval_value_revalidation_error(const char *message)
{
    if (PyErr_Occurred()) {
        _PyErr_FormatFromCause(PyExc_SystemError, "%s", message);
    }
    else {
        PyErr_SetString(PyExc_SystemError, message);
    }
}

/* container[key] for GetItem.Generic: an exact dict, and an exact list
 * or tuple indexed by an inline int in range, as list_subscript() and
 * tuple_subscript() do, read the item as a value; anything else is
 * _PyValue_GetItem(). A dict miss raises KeyError with the key as it is.
 * The caller holds an owner of both. */
PyValue
_PyEval_value_subscript(PyValueBorrow container, PyValueBorrow key)
{
    PyObject *o = PyValue_ObjectOrNull(container);
    if (o != NULL) {
        if (PyAnyDict_CheckExact(o)) {
            PyValue result = PyValue_NULL;
            int found = _PyDict_GetValue((PyDictObject *)o, key, &result);
            if (found != 0) {
                return result;
            }
            /* Exact dictionaries have no __missing__. Do not repeat a hash
             * or equality callback just to construct the missing-key error. */
            _PyErr_SetKeyErrorValue(key);
            return PyValue_NULL;
        }
        if (PyValue_IsInlineInt(key)) {
            int is_list = PyList_CheckExact(o);
            if (is_list || PyTuple_CheckExact(o)) {
                Py_ssize_t size = Py_SIZE(o);
                Py_ssize_t index = PyValue_InlineInt64(key);
                if (index < 0) {
                    index += size;
                }
                if (0 <= index && index < size) {
                    return is_list
                        ? _PyList_GetValue((PyListObject *)o, index)
                        : _PyTuple_GetValue(o, index);
                }
            }
        }
    }
    return _PyValue_GetItem(container, key);
}

PyObject *
_Py_BuildMap_ValueSteal(
    _PyInterpreterFrame *frame,
    PyValue *arguments,
    int half_args)
{
    /* RegCFG verifies that this evaluated window contains consecutive
     * temporaries, not locals exposed to callbacks through f_locals, and
     * temporaries own their values. */
    _PyValue_RecheckWindow(arguments, half_args * 2);
    PyObject *res = _PyDict_FromValueItems(arguments, 2, arguments + 1, 2,
                                          half_args);
    clear_value_arguments(frame, arguments, half_args * 2);
    return res;
}

PyObject *
_Py_BuildSet_ValueSteal(
    _PyInterpreterFrame *frame,
    PyValue *arguments,
    int total_args)
{
    /* As _Py_BuildMap_ValueSteal: a window of temporaries that own their
     * values.  Each value is taken from its home and moves into the set,
     * or is closed once an add has failed (or the set was not made); every
     * home is empty on return. */
    _PyValue_RecheckWindow(arguments, total_args);
    PyObject *set = PySet_New(NULL);
    int err = set == NULL;
    for (int i = 0; i < total_args; i++) {
        PyValue value = _PyFrame_TakeHome(frame, &arguments[i]);
        if (err == 0) {
            err = _PySet_AddValueTakeRef((PySetObject *)set, value);
        }
        else {
            PyValue_CLOSE(value);
        }
    }
    if (err) {
        Py_XDECREF(set);
        return NULL;
    }
    return set;
}

int _Py_CheckRecursiveCallPy(
    PyThreadState *tstate, int depth)
{
    if (tstate->recursion_headroom) {
        if ((int64_t)depth > (int64_t)tstate->py_recursion_limit + 50) {
            /* Overflowing while handling an overflow. Give up. */
            Py_FatalError("Cannot recover from Python stack overflow.");
        }
    }
    else {
        if (depth > tstate->py_recursion_limit) {
            tstate->recursion_headroom++;
            _PyErr_Format(tstate, PyExc_RecursionError,
                        "maximum recursion depth exceeded");
            tstate->recursion_headroom--;
            return -1;
        }
    }
    return 0;
}

static const struct {
    _PyCodeExec exec;
    _PyIRWord words[1];
} entry_trampoline = {
    .exec = { .nwords = 1, .nfixed = 1 },
    .words = {
        /* reached on return and yield */
        IR_WORD(_PyRop_SelectReturn(ROP_SELECT_ENTRY_FRAME, ROP_SELECT_VACANT_SCRATCH),
                1, 0, 0, 0),
    },
};

const _PyInstr *_Py_INTERPRETER_TRAMPOLINE_INSTRUCTIONS_PTR = (_PyInstr*)_Py_INTERPRETER_TRAMPOLINE_INSTRUCTIONS;

int (_PyEval_StoreName)(PyThreadState *tstate, PyValueBorrow v, PyObject *name, PyObject* ns)
{
    int deletion = PyValue_IsNull(v);

    if (ns == NULL) {
        const char *msg = deletion
            ? "no locals found when deleting %R"
            : "no locals found when storing %R";
        _PyErr_Format(tstate, PyExc_SystemError, msg, name);
        return 1;
    }

    if (deletion) {
        int error = _PyValue_DelItem(PyValue_FromObjectBorrow(ns), PyValue_FromObjectBorrow(name));
        if (error) {
            _PyEval_FormatExcCheckArg(tstate, PyExc_NameError,
                                    NAME_ERROR_MSG,
                                    name);
        }
        return error;
    }

    if (PyDict_CheckExact(ns)) {
        // PyDict_SetItem() with the value as it is: an inline value needs no box.
        return _PyDict_SetValue((PyDictObject *)ns, PyValue_FromObjectBorrow(name), v);
    }
    return _PyValue_SetItem(PyValue_FromObjectBorrow(ns),
                            PyValue_FromObjectBorrow(name), v);
}

/* namespace[name] for LOAD_FROM_DICT_OR_GLOBALS and _DEREF, as
 * _PyValue_GetOptionalItem(), with a lazy import in the result reified. */
Py_NO_INLINE _PyStatusValue
_PyEval_value_load_from_dict(PyThreadState *tstate, PyObject *namespace,
                     PyObject *name)
{
    _PyStatusValue found = _PyValue_GetOptionalItem(
        PyValue_FromObjectBorrow(namespace), PyValue_FromObjectBorrow(name));
    if (found.status > 0 && PyValue_IsObject(found.value) &&
        PyLazyImport_CheckExact(PyValue_AsKnownObjectBorrow(found.value)))
    {
        PyObject *reified = _PyLazyImport_Reify(
            tstate, PyValue_AsKnownObjectBorrow(found.value), name, namespace);
        PyValue_CLOSE(found.value);
        found.value = reified == NULL ? PyValue_NULL
                                      : PyValue_FromObjectSteal(reified);
        if (reified == NULL) {
            found.status = -1;
        }
    }
    return found;
}

void
_PyEval_dtrace_function_return(_PyInterpreterFrame *frame)
{
    const char *filename;
    const char *funcname;
    int lineno;

    PyCodeObject *code = _PyFrame_GetCode(frame);
    PyObject *exc = PyErr_GetRaisedException();
    filename = PyUnicode_AsUTF8(code->co_filename);
    funcname = PyUnicode_AsUTF8(code->co_name);
    PyErr_SetRaisedException(exc);
    if (filename == NULL) {
        filename = "<unknown>";
    }
    if (funcname == NULL) {
        funcname = "<unknown>";
    }
    lineno = PyUnstable_InterpreterFrame_GetLine(frame);

    PyDTrace_FUNCTION_RETURN(filename, funcname, lineno);
}

/* After the operation, check that the frame is still its own and restore
 * the frame's instr_ptr to current, the handler's instruction (its
 * this_instr), which the handler passes by value (R-b).  The operation can
 * run Python, and so can the release of its operands, of its results and of
 * a displaced local (__del__, weakref callbacks).  Python can change the
 * instrumentation, which rewrites handler fields in place and which dispatch
 * reads, but the executing copy is fixed for the code object's life
 * (pyjit/design/register-ir.md 1.10): frame->ir_words and the handler's
 * current and next instructions stay valid, and the checks here only assert
 * it.  On failure it closes failed_result. */
Py_NO_INLINE int
_PyEval_value_operation_refresh_failed(PyThreadState *tstate,
                               _PyInterpreterFrame *frame, _PyInstr *current,
                               PyValue failed_result)
{
    if (tstate->current_frame != frame) {
        _PyEval_value_revalidation_error("value bridge changed the active frame");
        PyValue_XCLOSE(failed_result);
        return -1;
    }
    /* Keep a pending operation error. */
    if (!PyErr_Occurred()) {
        PyErr_SetString(PyExc_SystemError, "value bridge changed executing words");
    }
    PyValue_XCLOSE(failed_result);
    return -1;
}

/* LINE, then INSTRUCTION, as monitoring observes them at site; none while
 * the thread traces.  The LINE event compares the word with the one that
 * ran before it, which instr_ptr still names. */
Py_NO_INLINE int
_PyEval_LocationEvents(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       _PyInstr *site, uint8_t *observed_io)
{
    _PyInstr *prev = frame->instr_ptr;
    frame->instr_ptr = site;
    if (tstate->tracing) {
        return 0;
    }
    uint8_t observed = *observed_io;
    if (observed & _PyIR_OBSERVE_LINE) {
        if (_Py_call_instrumentation_line(tstate, frame, site, prev) < 0) {
            return -1;
        }
        if (frame->instr_ptr != site ||
            (frame->frame_obj != NULL && frame->frame_obj->f_line_next >= 0))
        {
            frame->return_pc = frame->instr_ptr;
            return 1;
        }
        observed = _PyFrame_Observed(frame, site);
    }
    if (observed & _PyIR_OBSERVE_INSTRUCTION) {
        if (_Py_call_instrumentation_instruction(tstate, frame, site) < 0) {
            return -1;
        }
        observed = _PyFrame_Observed(frame, site);
    }
    *observed_io = observed;
    return 0;
}

/* Monotonic observer-state epoch (pycore_instruments.h). */
uint64_t _PyEval_ObserverEpoch = 1;

void
_PyEval_BumpObserverEpoch(void)
{
    (void)_Py_atomic_add_uint64(&_PyEval_ObserverEpoch, 1);
}

int
_PyObserver_FenceRequired(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    (void)tstate;
    if (frame == NULL || frame->owner == FRAME_OWNED_BY_INTERPRETER) {
        return 0;
    }
    /* Check genuine observation only (monitoring / settrace / setprofile), not
     * trace_recording on an enclosing interpreter activation: otherwise a
     * synthetic kernel or dealloc invoked while an outer loop records a trace
     * would falsely take an observer exit. */
    if (_PyCode_IsObserved(_PyFrame_Exec(frame)->code)) {
        return 1;
    }
    return frame->return_pc == &_PyEval_SwitchWord;
}

/* The switch word (IR_H_SWITCH): its handler, in either evaluator, goes on at
 * the word that the thread's switch list keeps for the frame, in the
 * evaluator that the frame's code asks for (Python/ceval_evaluator.h) */
_PyInstr _PyEval_StaticWords[2] = {
    [0] = IR_H_SWITCH,
    [1] = ROP_HANDLER_Completion_Call,
};

/* Remove the newest entry of frame and return its word.  The entries are in
 * the order of their frames on the stack, so the newest is usually last. */
static _PyInstr *
switch_pop(_PyThreadStateImpl *impl, _PyInterpreterFrame *frame)
{
    for (int i = impl->eval_switches.count - 1; i >= 0; i--) {
        if (impl->eval_switches.items[i].frame == frame) {
            _PyInstr *real = impl->eval_switches.items[i].real;
            memmove(&impl->eval_switches.items[i], &impl->eval_switches.items[i + 1],
                    (size_t)(impl->eval_switches.count - i - 1) *
                    sizeof(struct _PyEvalSwitch));
            impl->eval_switches.count--;
            return real;
        }
    }
    Py_FatalError("a frame at the switch word has no switch entry");
}

_PyInstr *
_PyEval_SwitchLoop(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    assert(frame->return_pc == &_PyEval_SwitchWord);
    _PyInstr *real = switch_pop((_PyThreadStateImpl *)tstate, frame);
    frame->return_pc = real;
    if (frame->owner == FRAME_OWNED_BY_INTERPRETER) {
        /* The activation ends; the frame that called it switches at its
         * next poll */
        _Py_set_eval_breaker_bit(tstate, _PY_EVAL_LOOP_SWITCH_BIT);
    }
    return real;
}

void
_PyEval_SwitchDrop(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    if (frame->return_pc == &_PyEval_SwitchWord) {
        (void)_PyEval_SwitchLoop(tstate, frame);
    }
}

void
_PyEval_SwitchResolve(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    if (frame->return_pc == &_PyEval_SwitchWord) {
        (void)_PyEval_SwitchLoop(tstate, frame);
        _Py_set_eval_breaker_bit(tstate, _PY_EVAL_LOOP_SWITCH_BIT);
    }
}

/* Send every frame of ts that waits on a child to the switch word, so that
 * it goes on in the evaluator its code asks for when the child returns, and
 * have the frame on top switch at its next poll.  A frame below an entry
 * frame goes on when the C code that called the activation returns, without
 * its resume point: the entry frame's switch passes the switch on to it, at
 * its next poll.  The list is rebuilt, which drops the entries of frames
 * that left the stack without going on at the switch word: a consumer that
 * a generator returned to by its completion (gen_return) leaves one. */
static int
redirect_thread(PyThreadState *ts, int keep_units)
{
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)ts;
    _PyEval_BumpObserverEpoch();
    _PyInterpreterFrame *top = ts->current_frame;
    if (top == NULL) {
        return 0;
    }
    _Py_set_eval_breaker_bit(ts, _PY_EVAL_LOOP_SWITCH_BIT);
    for (_PyEvalActivation *a = impl->eval_activation;
         a != NULL;
         a = a->previous)
    {
        if (!a->observing) {
            a->switch_pending = 1;
        }
    }
    int depth = 0;
    for (_PyInterpreterFrame *f = top; f->previous != NULL; f = f->previous) {
        if (f->owner != FRAME_OWNED_BY_INTERPRETER) {
            depth++;
        }
    }
    struct _PyEvalSwitch *items = depth ? PyMem_RawMalloc(
        (size_t)depth * sizeof(*items)) : NULL;
    if (depth && items == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    /* Fill from the end: the frames nearest the top come last */
    int n = depth;
    for (_PyInterpreterFrame *child = top, *f = top->previous; f != NULL;
         child = f, f = f->previous)
    {
        _PyInstr *real = f->return_pc == &_PyEval_SwitchWord
            ? switch_pop(impl, f) : f->return_pc;
        f->return_pc = real;
        if (child->owner == FRAME_OWNED_BY_INTERPRETER ||
            (keep_units && _PyEval_SwitchSkips(f)))
        {
            continue;
        }
        items[--n] = (struct _PyEvalSwitch){f, real};
        f->return_pc = &_PyEval_SwitchWord;
    }
    memmove(items, items + n, (size_t)(depth - n) * sizeof(*items));
    PyMem_RawFree(impl->eval_switches.items);
    impl->eval_switches.items = items;
    impl->eval_switches.count = depth - n;
    impl->eval_switches.size = depth;
    return 0;
}

int
_PyEval_RedirectThread(PyThreadState *ts)
{
    return redirect_thread(ts, 0);
}

int
_PyEval_RedirectFrames(PyInterpreterState *interp)
{
    int err = 0;
    _Py_FOR_EACH_TSTATE_BEGIN(interp, ts) {
        if (redirect_thread(ts, 1) < 0) {
            err = -1;
            break;
        }
    }
    _Py_FOR_EACH_TSTATE_END(interp);
    return err;
}


/* Release the slots from first up, from the top, each taken (NULL) before it
 * is closed, so that a finalizer finds the slots not yet reached intact and
 * the rest NULL. */
static void
error_clear_slots(_PyInterpreterFrame *frame, int first)
{
    assert(first >= 0 && first <= _PyFrame_NumSlots(frame));
    for (int home = _PyFrame_NumSlots(frame); home-- > first;) {
        if (PyValue_IsNull(frame->slots[home])) {
            continue;
        }
        PyValue owner = _PyFrame_TakeHome(frame, &frame->slots[home]);
        PyValue_XCLOSE(owner);
    }
}

/* Apply an ingress recipe (pycore_ir_exception.h), sequenced at lowering:
 * the pairs of no cycle exchange their source and home in order, so that a
 * source ends with what its home held; each cycle turns one place; then the
 * sources that no home takes, which hold what their homes held, are
 * closed. */
void
_PyFrame_ApplyRecipe(_PyInterpreterFrame *frame, const int32_t *recipe)
{
    int n = recipe[0];
    assert(n > 0 && n <= IR_MAX_SLOTS);
    int ncycles = recipe[1 + 2 * n];
    const int32_t *lengths = &recipe[2 + 2 * n];
    int npath = n;
    for (int c = 0; c < ncycles; c++) {
        npath -= lengths[c];
    }
    for (int q = 0; q < npath; q++) {
        PyValue *src = &frame->slots[recipe[1 + 2 * q]];
        PyValue *home = &frame->slots[recipe[2 + 2 * q]];
        PyValue value = _PyFrame_TakeHome(frame, src);
        PyValue held = _PyFrame_TakeHome(frame, home);
        _PyFrame_WriteHome(frame, home, value);
        _PyFrame_WriteHome(frame, src, held);
    }
    for (int c = 0, q = npath; c < ncycles; q += lengths[c++]) {
        // Pair i's source is the home of pair i - 1: the last home's owner
        // is held while the others move up
        int last = q + lengths[c] - 1;
        PyValue held = _PyFrame_TakeHome(frame, &frame->slots[recipe[1 + 2 * last]]);
        for (int i = last; i > q; i--) {
            _PyFrame_WriteHome(frame, &frame->slots[recipe[2 + 2 * (i - 1)]],
                               _PyFrame_TakeHome(frame, &frame->slots[recipe[1 + 2 * (i - 1)]]));
        }
        _PyFrame_WriteHome(frame, &frame->slots[recipe[2 + 2 * last]], held);
    }
    const int32_t *released = &lengths[ncycles];
    for (int k = 1; k <= released[0]; k++) {
        PyValue_XCLOSE(_PyFrame_TakeHome(frame, &frame->slots[released[k]]));
    }
}

static void
error_apply_recipe(_PyInterpreterFrame *frame, int index)
{
    _PyFrame_ApplyRecipe(frame, _PyIR_Recipe(
        _PyCode_IR(_PyFrame_GetCode(frame)), index));
}

/* Thread-local handoff for proven normal PyAsyncGenASend exhaustion.
 * Written by _PyEval_MarkAsyncGenExhausted() immediately before _PyRop_SendStep
 * returns -1 (after draining pending finalizers) and consumed on immediate
 * entry into _PyEval_ProcessError() for the matching (tstate, frame, origin).
 * Because no Python code runs between the two calls, a single per-thread slot
 * cannot collide with nested evaluations or other threads. */
typedef struct {
    PyThreadState *tstate;
    _PyInterpreterFrame *frame;
    _PyInstr *origin;
    _PyExceptionHandler handler;
} _PyAsyncGenFastStop;

static _Py_thread_local _PyAsyncGenFastStop fast_asyncgen_stop;

int
_PyEval_MarkAsyncGenExhausted(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    /* Drain finalizers before publishing the handoff so the caller's
     * ROP_LEAF_DRAIN() is a no-op and any side effects from finalizers are
     * reflected in the eligibility checks below. */
    _PyFinalizerQueue_DrainPending(tstate);
    if (Py_UNLIKELY(fast_asyncgen_stop.frame != NULL ||
                    tstate->current_frame != frame ||
                    _PyErr_Occurred(tstate) ||
                    frame->owner == FRAME_OWNED_BY_INTERPRETER ||
                    _PyFrame_IsIncomplete(frame)))
    {
        return 0;
    }
    _PyThreadStateImpl *tstate_impl = (_PyThreadStateImpl *)tstate;
    _PyEvalActivation *activation = tstate_impl->eval_activation;
    if (Py_UNLIKELY(activation == NULL ||
                    activation->observer_error.frame == frame ||
                    tstate_impl->trace_recording != 0 ||
                    tstate->tracing != 0))
    {
        return 0;
    }
#ifdef Py_DEBUG
    if (Py_UNLIKELY(_PyFrame_HasLLTraceFull(frame))) {
        return 0;
    }
#endif
    PyCodeObject *code = _PyFrame_GetCode(frame);
    if (Py_UNLIKELY((FT_ATOMIC_LOAD_UINTPTR_RELAXED(
                         code->_co_instrumentation_version) &
                     _PyCode_OBSERVED_MARK) != 0))
    {
        return 0;
    }
    if (Py_UNLIKELY(!no_tools_for_local_event(tstate, frame, PY_MONITORING_EVENT_RAISE) ||
                    !no_tools_for_local_event(tstate, frame, PY_MONITORING_EVENT_EXCEPTION_HANDLED) ||
                    !no_tools_for_local_event(tstate, frame, PY_MONITORING_EVENT_BRANCH_RIGHT) ||
                    !no_tools_for_local_event(tstate, frame, PY_MONITORING_EVENT_LINE) ||
                    !no_tools_for_local_event(tstate, frame, PY_MONITORING_EVENT_INSTRUCTION)))
    {
        return 0;
    }
    const _PyCodeExec *exec = _PyFrame_Exec(frame);
    _PyInstr *origin = frame->instr_ptr;
    if (Py_UNLIKELY(origin < frame->ir_words ||
                    (uint32_t)(origin - frame->ir_words) >= exec->nwords))
    {
        return 0;
    }
    _PyExceptionHandler found = get_exception_handler(
        code, (int)_PyFrame_InstrOffset(frame, origin));
    if (!found.handled || found.lasti ||
        found.handler < 0 || (uint32_t)found.handler + 1 >= exec->nwords)
    {
        return 0;
    }
    _PyIRWord end_w = *_PyFrame_InstrAt(frame, found.handler);
    if (IR_HANDLER(end_w) != ROP_HANDLER_EndAsyncFor_Generic ||
        (int)IR_B(end_w) != found.exc_slot ||
        (end_w & IR_F_LOCAL_B) != 0)
    {
        return 0;
    }
    fast_asyncgen_stop = (_PyAsyncGenFastStop){
        .tstate = tstate,
        .frame = frame,
        .origin = origin,
        .handler = found,
    };
    return 1;
}

/* Direct exception-free async-generator exhaustion for Method-JIT Send.AsyncGen.
 * Runs the exact eligibility checks, exception-edge recipe, slot clearing,
 * async-iterator close, and finalizer drain of _PyEval_MarkAsyncGenExhausted() +
 * _PyEval_ProcessError(), allowing compiled code to branch straight to
 * `expected_handler_w + 1` without entering exit_raise or the interpreter.
 *
 * Returns:
 *   1: exhausted cleanly, no observer fence tripped (frame->instr_ptr at
 *      expected_handler_w + 1; caller may jump directly in JIT code).
 *   2: exhausted cleanly, observer fence tripped during iterator close/drain
 *      (frame->instr_ptr at expected_handler_w, return_pc at +1; caller must
 *      hand off to the interpreter at expected_handler_w + 1).
 *   0: ineligible (observed/tracing/error/unexpected handler); caller must
 *      materialize StopAsyncIteration if no exception is set and take exit_raise. */
int
_PyEval_FastAsyncGenExhaust(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            uint32_t expected_handler_w)
{
    _PyFinalizerQueue_DrainPending(tstate);
    if (Py_UNLIKELY(fast_asyncgen_stop.frame != NULL ||
                    tstate->current_frame != frame ||
                    _PyErr_Occurred(tstate) ||
                    frame->owner == FRAME_OWNED_BY_INTERPRETER ||
                    _PyFrame_IsIncomplete(frame)))
    {
        return 0;
    }
    _PyThreadStateImpl *tstate_impl = (_PyThreadStateImpl *)tstate;
    _PyEvalActivation *activation = tstate_impl->eval_activation;
    if (Py_UNLIKELY(activation == NULL ||
                    activation->observer_error.frame == frame ||
                    tstate_impl->trace_recording != 0 ||
                    tstate->tracing != 0))
    {
        return 0;
    }
#ifdef Py_DEBUG
    if (Py_UNLIKELY(_PyFrame_HasLLTraceFull(frame))) {
        return 0;
    }
#endif
    PyCodeObject *code = _PyFrame_GetCode(frame);
    if (Py_UNLIKELY((FT_ATOMIC_LOAD_UINTPTR_RELAXED(
                         code->_co_instrumentation_version) &
                     _PyCode_OBSERVED_MARK) != 0))
    {
        return 0;
    }
    if (Py_UNLIKELY(!no_tools_for_local_event(tstate, frame, PY_MONITORING_EVENT_RAISE) ||
                    !no_tools_for_local_event(tstate, frame, PY_MONITORING_EVENT_EXCEPTION_HANDLED) ||
                    !no_tools_for_local_event(tstate, frame, PY_MONITORING_EVENT_BRANCH_RIGHT) ||
                    !no_tools_for_local_event(tstate, frame, PY_MONITORING_EVENT_LINE) ||
                    !no_tools_for_local_event(tstate, frame, PY_MONITORING_EVENT_INSTRUCTION)))
    {
        return 0;
    }
    const _PyCodeExec *exec = _PyFrame_Exec(frame);
    _PyInstr *origin = frame->instr_ptr;
    if (Py_UNLIKELY(origin < frame->ir_words ||
                    (uint32_t)(origin - frame->ir_words) >= exec->nwords))
    {
        return 0;
    }
    _PyExceptionHandler found = get_exception_handler(
        code, (int)_PyFrame_InstrOffset(frame, origin));
    if (!found.handled || found.lasti ||
        found.handler < 0 ||
        (expected_handler_w != UINT32_MAX &&
         (uint32_t)found.handler != expected_handler_w) ||
        (uint32_t)found.handler + 1 >= exec->nwords)
    {
        return 0;
    }
    _PyInstr *handler_instr = _PyFrame_InstrAt(frame, found.handler);
    _PyIRWord end_w = *handler_instr;
    if (IR_HANDLER(end_w) != ROP_HANDLER_EndAsyncFor_Generic ||
        (int)IR_B(end_w) != found.exc_slot ||
        (end_w & IR_F_LOCAL_B) != 0)
    {
        return 0;
    }

    consume_frame_source_error(tstate, frame);
    if (found.recipe) {
        error_apply_recipe(frame, found.recipe);
    }
    error_clear_slots(frame, found.exc_slot);
    frame->instr_ptr = handler_instr;
    if (!(end_w & IR_F_LOCAL_A)) {
        PyValue *home_iter = &frame->slots[IR_A(end_w)];
        if (!PyValue_IsNull(*home_iter)) {
            PyValue own_iter = _PyFrame_TakeHome(frame, home_iter);
            PyValue_XCLOSE(own_iter);
        }
    }
    _PyFinalizerQueue_DrainPending(tstate);
    if (Py_UNLIKELY(_PyObserver_FenceRequired(tstate, frame))) {
        frame->return_pc = handler_instr + 1;
        return 2;
    }
    frame->instr_ptr = handler_instr + 1;
    return 1;
}

void
_PyEval_MaterializeAsyncGenFastStop(PyThreadState *tstate)
{
    if (Py_UNLIKELY(fast_asyncgen_stop.frame != NULL &&
                    fast_asyncgen_stop.tstate == tstate))
    {
        fast_asyncgen_stop.frame = NULL;
        if (!_PyErr_Occurred(tstate)) {
            _PyErr_SetNone(tstate, PyExc_StopAsyncIteration);
        }
    }
}

/* All descriptors are local to this reached cold scope; no successful handler
 * gains an owner record. */
Py_NO_INLINE _PyIRErrorResult
_PyEval_ProcessError(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     _PyInstr *origin, uint32_t entry)
{
    unsigned int ingress = (entry >> 8) & 15;
    unsigned int checkpoint = entry & 255;
    if ((entry & ~UINT32_C(4095)) || ingress > _PyIR_ERROR_INGRESS_SOURCE ||
        (checkpoint != 0 && ingress != _PyIR_ERROR_INGRESS_RAISE &&
         ingress != _PyIR_ERROR_INGRESS_UNWIND))
    {
        Py_FatalError("invalid or unsupported emitted error checkpoint");
    }
    if (ingress == _PyIR_ERROR_INGRESS_UNWIND &&
        checkpoint == ROP_POINT_Start_Failed)
    {
        /* Frame-entry RecursionError in py.Start.Frame / py.Start.Resume:
         * the frame never started (no PY_START), so unwind like upstream
         * exit_unwind without firing PY_UNWIND or DTRACE_FUNCTION_RETURN. */
        ingress = _PyIR_ERROR_INGRESS_EXIT_NOTRACE;
        checkpoint = 0;
    }
    if (Py_UNLIKELY(fast_asyncgen_stop.frame != NULL)) {
        if (fast_asyncgen_stop.tstate == tstate &&
            fast_asyncgen_stop.frame == frame &&
            fast_asyncgen_stop.origin == origin &&
            ingress == _PyIR_ERROR_INGRESS_RAISE &&
            !_PyErr_Occurred(tstate))
        {
            _PyExceptionHandler found = fast_asyncgen_stop.handler;
            fast_asyncgen_stop.frame = NULL;
            assert(frame == tstate->current_frame);
            assert(frame->owner != FRAME_OWNED_BY_INTERPRETER);
            assert(found.handled && !found.lasti);
            consume_frame_source_error(tstate, frame);
            if (found.recipe) {
                error_apply_recipe(frame, found.recipe);
            }
            error_clear_slots(frame, found.exc_slot);
            _PyInstr *handler_instr = _PyFrame_InstrAt(frame, found.handler);
            _PyIRWord end_w = *handler_instr;
            assert(IR_HANDLER(end_w) == ROP_HANDLER_EndAsyncFor_Generic);
            frame->instr_ptr = handler_instr;
            if (!(end_w & IR_F_LOCAL_A)) {
                PyValue *home_iter = &frame->slots[IR_A(end_w)];
                if (!PyValue_IsNull(*home_iter)) {
                    PyValue own_iter = _PyFrame_TakeHome(frame, home_iter);
                    PyValue_XCLOSE(own_iter);
                }
            }
            _PyFinalizerQueue_DrainPending(tstate);
            return (_PyIRErrorResult){handler_instr + 1, _PyIR_ERROR_HANDLED};
        }
        /* Unexpected entry while a fast-stop handoff was armed: clear it and
         * materialize StopAsyncIteration so standard error unwinding proceeds. */
        fast_asyncgen_stop.frame = NULL;
        if (!_PyErr_Occurred(tstate)) {
            _PyErr_SetNone(tstate, PyExc_StopAsyncIteration);
        }
    }
    for (;;) {
        assert(frame == tstate->current_frame);
        assert(frame->owner != FRAME_OWNED_BY_INTERPRETER);
        /* A drain point (pycore_finalizer_queue.h): the raise, or the frame
         * that the error unwound into; the drain keeps the exception */
        _PyFinalizerQueue_DrainPending(tstate);

        /* Retain a failed observer callback's immutable 4-coordinate error
         * site across bridge cleanup. Its visible source location survives
         * until traceback and RAISE/PY_UNWIND monitoring. */
        _PyEvalActivation *activation = ((_PyThreadStateImpl *)tstate)->eval_activation;
        int has_source = activation != NULL && activation->observer_error.frame == frame;
        _PyExceptionHandler source = {0};
        _PyIRBcLoc source_loc = _PyIR_NO_BC_LOC;
        if (has_source) {
            const _PyObserverErrorSite *err = &activation->observer_error;
            source = (_PyExceptionHandler){
                .exc_slot = err->exc_slot,
                .handler = err->handler,
                .recipe = err->recipe,
                .handled = err->handled,
                .lasti = err->lasti,
            };
            source_loc = err->loc;
        }
        _PyIRObserverSite error_event_site = {
            .phase = _PY_IR_OBSERVER_UNSUPPORTED,
            .loc = source_loc,
        };
        const _PyIRObserverSite *exc_site =
            _PyIRBcLoc_HasEvent(&source_loc) ? &error_event_site : NULL;
        if (ingress == _PyIR_ERROR_INGRESS_THROW) {
            monitor_throw(tstate, frame, origin + 1);
            ingress = _PyIR_ERROR_INGRESS_RAISE;
        }
        int exiting = ingress == _PyIR_ERROR_INGRESS_EXIT ||
                      ingress == _PyIR_ERROR_INGRESS_EXIT_NOTRACE;
        _PyExceptionHandler found = {0};
        if (!exiting) {
            found = has_source
                ? source
                : get_exception_handler(
                    _PyFrame_GetCode(frame),
                    (int)_PyFrame_InstrOffset(frame, origin));
        }
        int preserved_line = 0;
        if (!exiting && frame->frame_obj != NULL &&
            frame->frame_obj->f_lineno > 0 &&
            (frame->frame_obj->f_source_event_error >= 0 ||
             frame->frame_obj->f_line_next >= 0))
        {
            preserved_line = frame->frame_obj->f_lineno;
            if (frame->frame_obj->f_source_event_error < 0) {
                frame->frame_obj->f_source_event_error = 0;
            }
        }
        if (ingress == _PyIR_ERROR_INGRESS_RAISE ||
            ingress == _PyIR_ERROR_INGRESS_CALLER ||
            ingress == _PyIR_ERROR_INGRESS_SOURCE)
        {
#ifdef NDEBUG
            if (!_PyErr_Occurred(tstate)) {
                _PyErr_SetString(tstate, PyExc_SystemError,
                                 "error return without exception set");
            }
#else
            assert(_PyErr_Occurred(tstate));
#endif
#ifndef Py_GIL_DISABLED
            if (found.handled &&
                frame->owner == FRAME_OWNED_BY_THREAD &&
                frame->frame_obj == NULL &&
                !_PyFrame_IsIncomplete(frame) &&
                !has_source &&
                !Py_IS_TYPE(tstate->current_exception, (PyTypeObject *)PyExc_MemoryError) &&
                no_tools_for_local_event(tstate, frame, PY_MONITORING_EVENT_RAISE) &&
                no_tools_for_local_event(tstate, frame, PY_MONITORING_EVENT_EXCEPTION_HANDLED))
            {
                int lazy_rc = _PyException_AttachLazyTB(
                    tstate, (PyBaseExceptionObject *)tstate->current_exception, frame);
                if (lazy_rc <= 0) {
                    goto after_tb_and_monitor_raise;
                }
            }
#endif
            if (!_PyFrame_IsIncomplete(frame)) {
                PyFrameObject *f = _PyFrame_GetFrameObject(frame);
                if (f != NULL) {
                    PyTraceBack_Here(f);
                }
            }
            if (exc_site != NULL) {
                if (!no_tools_for_local_event(tstate, frame, PY_MONITORING_EVENT_RAISE)) {
                    do_monitor_exc_site(tstate, frame, origin,
                                        PY_MONITORING_EVENT_RAISE, exc_site);
                }
            }
            else {
                _PyEval_MonitorRaise(tstate, frame, origin);
            }
        }
#ifndef Py_GIL_DISABLED
    after_tb_and_monitor_raise:
#endif
        if (!exiting) {
            consume_frame_source_error(tstate, frame);
            if (!found.handled && preserved_line > 0 && frame->frame_obj != NULL) {
                /* Keep an elided source/redirect line visible to PY_UNWIND and
                 * post-unwind tb.tb_frame.f_lineno when this frame unwinds. */
                frame->frame_obj->f_lineno = preserved_line;
            }
        }
        if (found.handled) {
            /* Fetch the live exception before recipe/slot teardown so a
             * deallocator's internal OOM recovery (e.g. deque_clear ->
             * PyErr_Clear) cannot wipe tstate->current_exception. */
            PyObject *exc = _PyErr_GetRaisedException(tstate);
            if (found.recipe) {
                error_apply_recipe(frame, found.recipe);
            }
            int first = found.exc_slot - found.lasti;
            error_clear_slots(frame, first);
            /* Drain finalizers of the cleared scratch slots before
             * monitor_handled() so callbacks armed by __del__ observe
             * EXCEPTION_HANDLED, matching upstream exception_unwind. */
            _PyFinalizerQueue_DrainPending(tstate);
            if (found.lasti) {
                _PyFrame_WriteHome(frame, &frame->slots[first],
                    PyValue_TagIndex(_PyFrame_InstrOffset(frame, frame->instr_ptr)));
            }
            _PyFrame_WriteHome(frame, &frame->slots[found.exc_slot],
                              PyValue_FromObjectSteal(exc));
            _PyInstr *next = _PyFrame_InstrAt(frame, found.handler);
            int err = monitor_handled(tstate, frame, next, exc);
            if (err < 0) {
                /* Match the existing handler-entry error origin while using
                 * a fresh initialized snapshot for the next cleanup. */
                origin = next - 1;
                ingress = _PyIR_ERROR_INGRESS_HANDLED_FAILURE;
                checkpoint = 0;
                continue;
            }
#ifdef Py_DEBUG
            if (_PyFrame_HasLLTraceFull(frame)) {
                lltrace_resume_frame(frame);
            }
#endif
            /* An exception caught inside an async generator aborts any pending
             * unelided INTRINSIC_ASYNC_GEN_WRAP before YIELD_VALUE. */
            if (frame->owner == FRAME_OWNED_BY_GENERATOR) {
                _PyGen_GetGeneratorFromFrame(frame)->gi_yield_wrapped = 0;
            }
            return (_PyIRErrorResult){next, _PyIR_ERROR_HANDLED};
        }
        assert(_PyErr_Occurred(tstate));
        /* Preserve tstate->current_exception across slot clearing and frame
         * teardown so a deallocator's internal OOM recovery (e.g. deque_clear
         * calling PyErr_Clear) cannot wipe the in-flight exception. */
        PyObject *saved_exc = _PyErr_GetRaisedException(tstate);
        /* Even a direct evaluator exit owns its remaining scratch. Pass only
         * bindings to M2, rather than asking GEN retirement to scan old N. */
        error_clear_slots(frame, (int)_PyFrame_Exec(frame)->nfixed);
        _PyErr_SetRaisedException(tstate, saved_exc);
        /* The finalizers of the cleared scratch, while the frame is on the
         * stack */
        _PyFinalizerQueue_DrainPending(tstate);
        if (!exiting) {
            monitor_unwind_site(tstate, frame, origin, exc_site);
        }
        if (ingress != _PyIR_ERROR_INGRESS_EXIT_NOTRACE) {
            DTRACE_FUNCTION_RETURN();
        }
        _PyInterpreterFrame *dying = frame;
        int dying_is_gen = (dying->owner == FRAME_OWNED_BY_GENERATOR);
        PyAsyncGenASend *dying_async_step = NULL;
        PyAsyncGenObject *dying_agen = NULL;
        if (dying_is_gen) {
            PyGenObject *dying_gen = _PyGen_GetGeneratorFromFrame(dying);
            dying_gen->gi_yield_wrapped = 0;
            if (Py_UNLIKELY(dying_gen->gi_async_step != NULL)) {
                dying_async_step = dying_gen->gi_async_step;
                dying_agen = (PyAsyncGenObject *)dying_gen;
                dying_gen->gi_async_step = NULL;
            }
        }
        frame = tstate->current_frame = dying->previous;
        /* The frame does not go on at its resume point */
        _PyEval_SwitchDrop(tstate, frame);
        _PyRop_DropBinaryOperands(tstate, frame);
        saved_exc = _PyErr_GetRaisedException(tstate);
        _PyEval_clear_error_frame(tstate, dying);
        _PyErr_SetRaisedException(tstate, saved_exc);
        if (Py_UNLIKELY(dying_async_step != NULL)) {
            if (PyErr_GivenExceptionMatches(saved_exc, PyExc_StopAsyncIteration) ||
                PyErr_GivenExceptionMatches(saved_exc, PyExc_GeneratorExit))
            {
                FT_ATOMIC_STORE_INT8_RELAXED(dying_agen->ag_closed, 1);
            }
            FT_ATOMIC_STORE_INT8_RELAXED(dying_async_step->ags_state,
                                         AWAITABLE_STATE_CLOSED);
            FT_ATOMIC_STORE_INT8_RELEASE(dying_agen->ag_running_async, 0);
        }
        if (frame->owner == FRAME_OWNED_BY_INTERPRETER) {
            tstate->current_frame = frame->previous;
            /* The finalizers of the cleared frame's values */
            _PyFinalizerQueue_DrainPending(tstate);
            if (dying_is_gen) {
                /* Finalizers may advance other generators; publish
                 * GENERATOR_RETURN after draining, matching gen_return. */
                ((_PyThreadStateImpl *)tstate)->generator_return_kind = GENERATOR_RETURN;
            }
            return (_PyIRErrorResult){NULL, _PyIR_ERROR_EXIT};
        }
        origin = frame->instr_ptr;
        ingress = _PyIR_ERROR_INGRESS_CALLER;
        checkpoint = 0;
    }
}

#include "ceval_tail.h"           // _PyEval_StartFrame(), _PyEval_ThrowFrame()

/* The driver: runs the frame to its end, the value that INTERPRETER_EXIT
 * takes, or NULL with an exception set, in the normal evaluator
 * (Python/ceval_normal.c), whose functions return only when the activation
 * ends.  The activation record and the entry frame, whose addresses are
 * taken, are in the caller, _PyEval_EvalFrameLoop().  The driver keeps a
 * frame of its own; the evaluator's functions keep none
 * (Python/ceval_tail.h). */
static Py_NO_INLINE PyValue
ir_evaluate(PyThreadState *tstate, _PyInterpreterFrame *frame, int throwflag)
{
    _PyInstr *next_instr = frame->instr_ptr;
    if (throwflag) {
        return _PyEval_ThrowFrame(tstate, frame, next_instr, 0);
    }
    return _PyEval_StartFrame(tstate, frame, next_instr, 0);
}

void
_PyEval_RecordObserverError(PyThreadState *tstate,
                            const _PyObserverErrorSite *err)
{
    _PyEvalActivation *activation = ((_PyThreadStateImpl *)tstate)->eval_activation;
    assert(activation != NULL);
    assert(err != NULL);
    activation->observer_error = *err;
}

void
_PyEval_InvalidateSourceErrors(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    _PyEvalActivation *activation = ((_PyThreadStateImpl *)tstate)->eval_activation;
    for (; activation != NULL; activation = activation->previous) {
        if (activation->observer_error.frame == frame) {
            activation->observer_error = _PyIR_EMPTY_OBSERVER_ERROR;
        }
    }
}

void
_PyEval_EnterObserverContext(PyThreadState *tstate,
                              const _PyIRObserverSite *context,
                              _PyIRObserverScope *scope)
{
    scope->activation = ((_PyThreadStateImpl *)tstate)->eval_activation;
    scope->previous = NULL;
    if (scope->activation != NULL) {
        scope->previous = scope->activation->observer_context;
        scope->activation->observer_context = context;
    }
}

void
_PyEval_LeaveObserverContext(PyThreadState *tstate, _PyIRObserverScope *scope)
{
    assert(scope->activation == ((_PyThreadStateImpl *)tstate)->eval_activation);
    if (scope->activation != NULL) {
        scope->activation->observer_context = scope->previous;
    }
}

int
_PyEval_GetObserverContext(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            int event, _PyIRObserverSite *result)
{
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    for (_PyEvalActivation *activation = impl->eval_activation;
         activation != NULL; activation = activation->previous)
    {
        const _PyIRObserverSite *context = activation->observer_context;
        if (context == NULL) {
            continue;
        }
        if (context->phase == _PY_IR_OBSERVER_UNSUPPORTED ||
            context->frame != frame || impl->observed_frame != frame ||
            context->event != event || tstate->what_event != event)
        {
            return 0;
        }
        *result = *context;
        return 1;
    }
    return 0;
}

Py_NO_INLINE PyValue _Py_HOT_FUNCTION DONT_SLP_VECTORIZE
_PyEval_EvalFrameLoop(PyThreadState *tstate, _PyInterpreterFrame *frame, int throwflag)
{
    _Py_EnsureTstateNotNULL(tstate);
    check_invalid_reentrancy();
    _PyHonesty_CHECK(_PyHonesty_PYTHON, "the evaluator's entry");
    CALL_STAT_INC(pyeval_calls);

    if (_Py_EnterRecursiveCallTstate(tstate, "")) {
        assert(frame->owner != FRAME_OWNED_BY_INTERPRETER);
        _PyEval_FrameClearAndPop(tstate, frame);
        return PyValue_NULL;
    }

    _PyObserverActivation scope;
    _PyEval_ScopeEnter(&scope, tstate, 1,
                       (_PyInstr *)_Py_INTERPRETER_TRAMPOLINE_INSTRUCTIONS);
    _PyEntryFrame *entry = &scope.activation.entry;
    PyValue result;
    /* Push frame */
    frame->previous = &entry->frame;
    frame->depth = entry->frame.depth + 1;
    tstate->current_frame = frame;
    if (Py_UNLIKELY(_PyFrame_OwnsCode(frame))) {
        _PyFrame_RelinquishCodeIfUnchanged(frame);
    }

    if (throwflag) {
        /* support for generator.throw() */
        if (_Py_EnterRecursivePy(tstate, frame)) {
            goto early_exit;
        }
        /* Because this avoids the RESUME, we need to update instrumentation */
        _Py_Instrument(_PyFrame_GetCode(frame), tstate->interp);
    }
    else if (frame->owner == FRAME_OWNED_BY_GENERATOR) {
        _PyCode_MaybeMarkResumeQuickenedAt(tstate, frame->ir_words, frame->instr_ptr);
    }
    result = ir_evaluate(tstate, frame, throwflag);
    /* The handler that returned, Return.External or exit_unwind_notrace,
     * left the entry frame */
    goto leave;

early_exit:
    assert(_PyErr_Occurred(tstate));
    assert(frame->owner != FRAME_OWNED_BY_INTERPRETER);
    // GH-99729: We need to unlink the frame *before* clearing it:
    _PyInterpreterFrame *dying = frame;
    frame = tstate->current_frame = dying->previous;
    _PyEval_FrameClearAndPop(tstate, dying);
    assert(frame == &entry->frame);
    /* Restore previous frame and exit */
    tstate->current_frame = frame->previous;
    result = PyValue_NULL;

leave:
    _PyEval_ScopeLeave(&scope);
    return result;
}

PyValue
_PyEval_EvalFrameValue(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       int throwflag)
{
    return eval_frame_value(tstate, frame, throwflag);
}

PyObject *
_PyEval_EvalFrameCustom(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        int throwflag)
{
    /* A PEP 523 custom evaluator may execute arbitrary Python before
     * delegating to _PyEval_EvalFrameDefault() or retiring frame.  While frame
     * is unpublished, _PyFrame_OwnCodeOfFunction() cannot see it and
     * _PyCode_TryUpgradeToOpt() cannot observe its layout:
     *  - Promote unpublished borrowing thread frames to own f_executable so
     *    func.__code__ replacement cannot destroy the selected code object.
     *  - Hold an independent code reference and pin the frame's _PyCodeExec
     *    across the custom evaluator call so nested calls cannot upgrade the
     *    execution image out from under the unpublished frame. */
    PyCodeObject *code = frame->f_executable;
    _PyCodeExec *exec = NULL;
    if (code != NULL) {
        Py_INCREF(code);
        if (frame->owner == FRAME_OWNED_BY_THREAD && !_PyFrame_OwnsCode(frame)) {
            Py_INCREF(code);
            _PyFrame_SetOwnsCode(frame);
        }
        if (frame->ir_words != NULL) {
            exec = (_PyCodeExec *)frame->ir_words - 1;
            _PyCode_BeginPendingExec(exec);
        }
    }
    /* A PEP 523 hook is native code: give it a borrow scope.  The default
       evaluator it calls sets its own floor above the hook's entries. */
    _PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
    PyObject *result = tstate->interp->eval_frame(tstate, frame, throwflag);
    _PyBorrowScope_Exit(tstate, mark);
    if (exec != NULL) {
        _PyCode_EndPendingExec(exec);
    }
    if (code != NULL) {
        PyObject *exc = PyErr_GetRaisedException();
        Py_DECREF(code);
        PyErr_SetRaisedException(exc);
    }
    return result;
}

/* The exported evaluation loop and the PEP 523 default: an object result,
 * which boxes an inline value. */
PyObject *
_PyEval_EvalFrameDefault(PyThreadState *tstate, _PyInterpreterFrame *frame, int throwflag)
{
    PyValue result = _PyEval_EvalFrameLoop(tstate, frame, throwflag);
    if (PyValue_IsNull(result)) {
        return NULL;
    }
    PyObject *object = PyValue_AsObject(result);
    PyValue_CLOSE(result);
    return object;
}

_PyIRStepResult
_PyEval_CompleteForIter(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        _PyInstr *site, int base, _PyInstr *exit, PyValue value)
{
    return complete_step_impl(tstate, frame, site, base, IR_NO_DST, exit,
                              value, _PY_IR_FOR_ITER);
}

/* The object vectorcall of a Python function.  Invoking it directly always
 * evaluates the function body, matching upstream CPython so a wrapper
 * installed via PyFunction_SetVectorcall() can delegate to the saved
 * original _PyFunction_Vectorcall without recursing into itself. */
Py_VALUE_ENTRY PyObject *
_PyFunction_Vectorcall(PyObject *func, PyObject *const *stack, size_t nargsf,
                       PyObject *kwnames)
{
    assert(PyFunction_Check(func));
    PyFunctionObject *function = (PyFunctionObject *)func;
    assert((function->vectorcall == _PyFunction_Vectorcall)
           == (function->func_value_vectorcall != NULL));
    EVAL_CALL_STAT_INC(EVAL_CALL_FUNCTION_VECTORCALL);
    PyValue result = eval_vector(_PyThreadState_GET(), function,
                                 function_locals(function), stack, 1, nargsf,
                                 kwnames);
    return _PyValue_THUNK_EXIT(result, BOX_SITE_CALL);
}

/* Legacy API */
PyObject *
PyEval_EvalCodeEx(PyObject *_co, PyObject *globals, PyObject *locals,
                  PyObject *const *args, int argcount,
                  PyObject *const *kws, int kwcount,
                  PyObject *const *defs, int defcount,
                  PyObject *kwdefs, PyObject *closure)
{
    PyThreadState *tstate = _PyThreadState_GET();
    PyObject *res = NULL;
    PyObject *defaults = PyTuple_FromArray(defs, defcount);
    if (defaults == NULL) {
        return NULL;
    }
    PyObject *builtins = _PyDict_LoadBuiltinsFromGlobals(globals);
    if (builtins == NULL) {
        Py_DECREF(defaults);
        return NULL;
    }
    if (locals == NULL) {
        locals = globals;
    }
    PyObject *kwnames = NULL;
    PyObject *const *allargs;
    PyObject **newargs = NULL;
    PyFunctionObject *func = NULL;
    if (kwcount == 0) {
        allargs = args;
    }
    else {
        kwnames = PyTuple_New(kwcount);
        if (kwnames == NULL) {
            goto fail;
        }
        newargs = PyMem_Malloc(sizeof(PyObject *)*(kwcount+argcount));
        if (newargs == NULL) {
            goto fail;
        }
        for (int i = 0; i < argcount; i++) {
            newargs[i] = args[i];
        }
        for (int i = 0; i < kwcount; i++) {
            PyTuple_SET_VALUE(kwnames, i, PyValue_DUP(PyValue_FromObjectBorrow(_PyObject_CAST(kws[2*i]))));
            newargs[argcount+i] = kws[2*i+1];
        }
        allargs = newargs;
    }
    PyFrameConstructor constr = {
        .fc_globals = globals,
        .fc_builtins = builtins,
        .fc_name = ((PyCodeObject *)_co)->co_name,
        .fc_qualname = ((PyCodeObject *)_co)->co_name,
        .fc_code = _co,
        .fc_defaults = defaults,
        .fc_kwdefaults = kwdefs,
        .fc_closure = closure
    };
    func = _PyFunction_FromConstructor(&constr);
    if (func == NULL) {
        goto fail;
    }
    EVAL_CALL_STAT_INC(EVAL_CALL_LEGACY);
    res = _PyEval_Vector(tstate, func, locals,
                         allargs, argcount,
                         kwnames);
fail:
    Py_XDECREF(func);
    Py_XDECREF(kwnames);
    PyMem_Free(newargs);
    _Py_DECREF_BUILTINS(builtins);
    Py_DECREF(defaults);
    return res;
}

int
_PyEval_ExceptionGroupMatch(_PyInterpreterFrame *frame, PyObject* exc_value,
                            PyObject *match_type, PyObject **match, PyObject **rest)
{
    if (Py_IsNone(exc_value)) {
        *match = Py_NewRef(Py_None);
        *rest = Py_NewRef(Py_None);
        return 0;
    }
    /* A custom ExceptionGroup.split() can return a non-exception remainder;
     * do not assert PyExceptionInstance_Check(exc_value) here so non-exception
     * remainders fall through cleanly to _PyExc_PrepReraiseStar() (matching
     * upstream release behavior). */

    if (PyErr_GivenExceptionMatches(exc_value, match_type)) {
        /* Full match of exc itself */
        bool is_eg = _PyBaseExceptionGroup_Check(exc_value);
        if (is_eg) {
            *match = Py_NewRef(exc_value);
        }
        else {
            /* naked exception - wrap it */
            PyObject *excs = _PyTuple_PackValues(1, (PyValueBorrow[]){PyValue_FromObjectBorrow(exc_value)});
            if (excs == NULL) {
                return -1;
            }
            PyObject *wrapped = _PyExc_CreateExceptionGroup("", excs);
            Py_DECREF(excs);
            if (wrapped == NULL) {
                return -1;
            }
            PyFrameObject *f = _PyFrame_GetFrameObject(frame);
            if (f == NULL) {
                Py_DECREF(wrapped);
                return -1;
            }

            PyObject *tb = _PyTraceBack_FromFrame(NULL, f);
            if (tb == NULL) {
                Py_DECREF(wrapped);
                return -1;
            }
            PyException_SetTraceback(wrapped, tb);
            Py_DECREF(tb);

            *match = wrapped;
        }
        *rest = Py_NewRef(Py_None);
        return 0;
    }

    /* exc_value does not match match_type.
     * Check for partial match if it's an exception group.
     */
    if (_PyBaseExceptionGroup_Check(exc_value)) {
        PyObject *pair = PyObject_CallMethod(exc_value, "split", "(O)",
                                             match_type);
        if (pair == NULL) {
            return -1;
        }

        if (!PyTuple_CheckExact(pair)) {
            PyErr_Format(PyExc_TypeError,
                         "%.200s.split must return a tuple, not %.200s",
                         Py_TYPE(exc_value)->tp_name, Py_TYPE(pair)->tp_name);
            Py_DECREF(pair);
            return -1;
        }

        // allow tuples of length > 2 for backwards compatibility
        if (PyTuple_GET_SIZE(pair) < 2) {
            PyErr_Format(PyExc_TypeError,
                         "%.200s.split must return a 2-tuple, "
                         "got tuple of size %zd",
                         Py_TYPE(exc_value)->tp_name, PyTuple_GET_SIZE(pair));
            Py_DECREF(pair);
            return -1;
        }

        PyValue match_owner = _PyTuple_GetValue(pair, 0);
        *match = PyValue_IsNull(match_owner) ? NULL
            : _PyValue_AsObjectStealAt(match_owner, BOX_SITE_TUPLE);
        if (*match == NULL) {
            Py_DECREF(pair);
            return -1;
        }
        PyValue rest_owner = _PyTuple_GetValue(pair, 1);
        *rest = PyValue_IsNull(rest_owner) ? NULL
            : _PyValue_AsObjectStealAt(rest_owner, BOX_SITE_TUPLE);
        if (*rest == NULL) {
            Py_CLEAR(*match);
            Py_DECREF(pair);
            return -1;
        }
        Py_DECREF(pair);
        return 0;
    }
    /* no match */
    *match = Py_NewRef(Py_None);
    *rest = Py_NewRef(exc_value);
    return 0;
}

Py_NO_INLINE int
_PyEval_UnpackIterableValue(PyThreadState *tstate, PyObject *v,
                       int argcnt, int argcntafter, PyValue *out)
{
    int i = 0, j = 0;
    Py_ssize_t ll = 0;
    PyObject *it = NULL;  /* iter(v) */
    _PyStatusValue step;
    PyObject *l = NULL; /* variable list */
    assert(v != NULL);
    assert(argcnt >= 0 && argcntafter >= -1);
    int result = 0;

    it = _PyValue_GetIter(PyValue_FromObjectBorrow(v));
    if (it == NULL) {
        if (_PyErr_ExceptionMatches(tstate, PyExc_TypeError) &&
            Py_TYPE(v)->tp_iter == NULL && !_PyValue_SequenceCheck(PyValue_FromObjectBorrow(v)))
        {
            _PyErr_Format(tstate, PyExc_TypeError,
                          "cannot unpack non-iterable %.200s object",
                          Py_TYPE(v)->tp_name);
        }
        goto Done;
    }

    for (; i < argcnt; i++) {
        step = _PyValue_IterNext(it);
        if (step.status != PYGEN_NEXT) {
            /* Iterator done, via error or exhaustion. */
            if (step.status == PYGEN_RETURN) {
                if (argcntafter == -1) {
                    _PyErr_Format(tstate, PyExc_ValueError,
                                  "not enough values to unpack "
                                  "(expected %d, got %d)",
                                  argcnt, i);
                }
                else {
                    _PyErr_Format(tstate, PyExc_ValueError,
                                  "not enough values to unpack "
                                  "(expected at least %d, got %d)",
                                  argcnt + argcntafter, i);
                }
            }
            goto Error;
        }
        out[i] = step.value;
        _PyValue_CheckTemp(out[i]);
    }

    if (argcntafter == -1) {
        /* We better have exhausted the iterator now. */
        step = _PyValue_IterNext(it);
        if (step.status == PYGEN_ERROR)
            goto Error;
        if (step.status == PYGEN_RETURN) {
            result = 1;
            goto Done;
        }
        PyValue_CLOSE(step.value);

        if (PyList_CheckExact(v) || PyTuple_CheckExact(v)
              || PyDict_CheckExact(v)) {
            ll = PyDict_CheckExact(v) ? PyDict_Size(v) : Py_SIZE(v);
            if (ll > argcnt) {
                _PyErr_Format(tstate, PyExc_ValueError,
                              "too many values to unpack (expected %d, got %zd)",
                              argcnt, ll);
                goto Error;
            }
        }
        _PyErr_Format(tstate, PyExc_ValueError,
                      "too many values to unpack (expected %d)",
                      argcnt);
        goto Error;
    }

    l = _PyValue_SequenceList(PyValue_FromObjectBorrow(it));
    if (l == NULL)
        goto Error;
    out[i++] = PyValue_FromObjectSteal(l);

    ll = PyList_GET_SIZE(l);
    if (ll < argcntafter) {
        _PyErr_Format(tstate, PyExc_ValueError,
            "not enough values to unpack (expected at least %d, got %zd)",
            argcnt + argcntafter, argcnt + ll);
        goto Error;
    }

    /* Pop the "after-variable" args off the list. */
    for (j = argcntafter; j > 0; j--, i++) {
        out[i] = _PyList_ITEMS(l)[ll - j];
        _PyList_ITEMS(l)[ll - j] = PyValue_NULL;
    }
    /* Resize the list. */
    Py_SET_SIZE(l, ll - argcntafter);
    result = 1;
    goto Done;

Error:
    while (i > 0) {
        PyValue_CLOSE(out[--i]);
    }
Done:
    Py_XDECREF(it);
    return result;
}

void
_PyEval_MonitorRaise(PyThreadState *tstate, _PyInterpreterFrame *frame,
              _PyInstr *instr)
{
    if (no_tools_for_local_event(tstate, frame, PY_MONITORING_EVENT_RAISE)) {
        return;
    }
    do_monitor_exc(tstate, frame, instr, PY_MONITORING_EVENT_RAISE);
}

bool
_PyEval_NoToolsForUnwind(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    return no_tools_for_local_event(tstate, frame, PY_MONITORING_EVENT_PY_UNWIND);
}

void
PyThreadState_EnterTracing(PyThreadState *tstate)
{
    assert(tstate->tracing >= 0);
    tstate->tracing++;
}

void
PyThreadState_LeaveTracing(PyThreadState *tstate)
{
    assert(tstate->tracing > 0);
    tstate->tracing--;
}

PyObject*
_PyEval_CallTracing(PyObject *func, PyObject *args)
{
    // Save and disable tracing
    PyThreadState *tstate = _PyThreadState_GET();
    int save_tracing = tstate->tracing;
    tstate->tracing = 0;

    // Call the tracing function
    PyObject *result = PyObject_Call(func, args, NULL);

    // Restore tracing
    tstate->tracing = save_tracing;
    return result;
}

void
PyEval_SetProfile(Py_tracefunc func, PyObject *arg)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (_PyEval_SetProfile(tstate, func, arg) < 0) {
        /* Log _PySys_Audit() error */
        PyErr_FormatUnraisable("Exception ignored in PyEval_SetProfile");
    }
}

void
PyEval_SetProfileAllThreads(Py_tracefunc func, PyObject *arg)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (_PyEval_SetProfileAllThreads(interp, func, arg) < 0) {
        /* Log _PySys_Audit() error */
        PyErr_FormatUnraisable("Exception ignored in PyEval_SetProfileAllThreads");
    }
}

void
PyEval_SetTrace(Py_tracefunc func, PyObject *arg)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (_PyEval_SetTrace(tstate, func, arg) < 0) {
        /* Log _PySys_Audit() error */
        PyErr_FormatUnraisable("Exception ignored in PyEval_SetTrace");
    }
}

void
PyEval_SetTraceAllThreads(Py_tracefunc func, PyObject *arg)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (_PyEval_SetTraceAllThreads(interp, func, arg) < 0) {
        /* Log _PySys_Audit() error */
        PyErr_FormatUnraisable("Exception ignored in PyEval_SetTraceAllThreads");
    }
}

int
_PyEval_SetCoroutineOriginTrackingDepth(int depth)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (depth < 0) {
        _PyErr_SetString(tstate, PyExc_ValueError, "depth must be >= 0");
        return -1;
    }
    tstate->coroutine_origin_tracking_depth = depth;
    return 0;
}

int
_PyEval_GetCoroutineOriginTrackingDepth(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
    return tstate->coroutine_origin_tracking_depth;
}

int
_PyEval_SetAsyncGenFirstiter(PyObject *firstiter)
{
    PyThreadState *tstate = _PyThreadState_GET();

    if (_PySys_Audit(tstate, "sys.set_asyncgen_hook_firstiter", NULL) < 0) {
        return -1;
    }

    Py_XSETREF(tstate->async_gen_firstiter, Py_XNewRef(firstiter));
    return 0;
}

PyObject *
_PyEval_GetAsyncGenFirstiter(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
    return tstate->async_gen_firstiter;
}

int
_PyEval_SetAsyncGenFinalizer(PyObject *finalizer)
{
    PyThreadState *tstate = _PyThreadState_GET();

    if (_PySys_Audit(tstate, "sys.set_asyncgen_hook_finalizer", NULL) < 0) {
        return -1;
    }

    Py_XSETREF(tstate->async_gen_finalizer, Py_XNewRef(finalizer));
    return 0;
}

PyObject *
_PyEval_GetAsyncGenFinalizer(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
    return tstate->async_gen_finalizer;
}

_PyInterpreterFrame *
_PyEval_GetFrame(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
    return _PyThreadState_GetFrame(tstate);
}

PyFrameObject *
PyEval_GetFrame(void)
{
    _PyInterpreterFrame *frame = _PyEval_GetFrame();
    if (frame == NULL) {
        return NULL;
    }
    PyFrameObject *f = _PyFrame_GetFrameObject(frame);
    if (f == NULL) {
        PyErr_Clear();
    }
    return f;
}

PyObject *
_PyEval_GetBuiltins(PyThreadState *tstate)
{
    _PyInterpreterFrame *frame = _PyThreadState_GetFrame(tstate);
    if (frame != NULL) {
        return _PyFrame_GetBuiltins(frame);
    }
    return tstate->interp->builtins;
}

PyObject *
PyEval_GetBuiltins(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
    return _PyEval_GetBuiltins(tstate);
}

/* Convenience function to get a builtin from its name */
PyObject *
_PyEval_GetBuiltin(PyObject *name)
{
    PyObject *attr;
    if (PyMapping_GetOptionalItem(PyEval_GetBuiltins(), name, &attr) == 0) {
        PyErr_SetObject(PyExc_AttributeError, name);
    }
    return attr;
}

PyObject *
PyEval_GetLocals(void)
{
    // We need to return a borrowed reference here, so some tricks are needed
    PyThreadState *tstate = _PyThreadState_GET();
     _PyInterpreterFrame *current_frame = _PyThreadState_GetFrame(tstate);
    if (current_frame == NULL) {
        _PyErr_SetString(tstate, PyExc_SystemError, "frame does not exist");
        return NULL;
    }

    // Be aware that this returns a new reference
    PyObject *locals = _PyFrame_GetLocals(current_frame);

    if (locals == NULL) {
        return NULL;
    }

    if (PyFrameLocalsProxy_Check(locals)) {
        PyFrameObject *f = _PyFrame_GetFrameObject(current_frame);
        if (f == NULL) {
            Py_DECREF(locals);
            return NULL;
        }

        PyObject *ret = f->f_locals_cache;
        if (ret == NULL) {
            ret = PyDict_New();
            if (ret == NULL) {
                Py_DECREF(locals);
                return NULL;
            }
            f->f_locals_cache = ret;
        }
        if (PyDict_Update(ret, locals) < 0) {
            // At this point, if the cache dict is broken, it will stay broken, as
            // trying to clean it up or replace it will just cause other problems
            ret = NULL;
        }
        Py_DECREF(locals);
        return ret;
    }

    assert(_PyValue_MappingCheck(PyValue_FromObjectBorrow(locals)));
    assert(Py_REFCNT(locals) > 1);
    Py_DECREF(locals);

    return locals;
}

PyObject *
_PyEval_GetFrameLocals(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
     _PyInterpreterFrame *current_frame = _PyThreadState_GetFrame(tstate);
    if (current_frame == NULL) {
        _PyErr_SetString(tstate, PyExc_SystemError, "frame does not exist");
        return NULL;
    }

    PyObject *locals = _PyFrame_GetLocals(current_frame);
    if (locals == NULL) {
        return NULL;
    }

    if (PyFrameLocalsProxy_Check(locals)) {
        PyObject* ret = PyDict_New();
        if (ret == NULL) {
            Py_DECREF(locals);
            return NULL;
        }
        if (PyDict_Update(ret, locals) < 0) {
            Py_DECREF(ret);
            Py_DECREF(locals);
            return NULL;
        }
        Py_DECREF(locals);
        return ret;
    }

    assert(_PyValue_MappingCheck(PyValue_FromObjectBorrow(locals)));
    return locals;
}

static PyObject *
_PyEval_GetGlobals(PyThreadState *tstate)
{
    _PyInterpreterFrame *current_frame = _PyThreadState_GetFrame(tstate);
    if (current_frame == NULL) {
        return NULL;
    }
    return _PyFrame_GetGlobals(current_frame);
}

PyObject *
PyEval_GetGlobals(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
    return _PyEval_GetGlobals(tstate);
}

PyObject *
_PyEval_GetGlobalsFromRunningMain(PyThreadState *tstate)
{
    if (!_PyInterpreterState_IsRunningMain(tstate->interp)) {
        return NULL;
    }
    PyObject *mod = _Py_GetMainModule(tstate);
    if (_Py_CheckMainModule(mod) < 0) {
        Py_XDECREF(mod);
        return NULL;
    }
    PyObject *globals = PyModule_GetDict(mod);  // borrowed
    Py_DECREF(mod);
    return globals;
}

static PyObject *
get_globals_builtins(PyObject *globals)
{
    PyObject *builtins = NULL;
    if (PyAnyDict_Check(globals)) {
        PyValue builtins_v;
        int found = _PyDict_GetValue(
            (PyDictObject *)globals, _PyValue_FromObjectKnown(&_Py_ID(__builtins__)),
            &builtins_v);
        if (found < 0) {
            return NULL;
        }
        if (found > 0) {
            builtins = _PyValue_AsObjectStealAt(builtins_v, BOX_SITE_DICT);
            if (builtins == NULL) {
                return NULL;
            }
        }
    }
    else {
        if (PyMapping_GetOptionalItem(
                        globals, &_Py_ID(__builtins__), &builtins) < 0)
        {
            return NULL;
        }
    }
    return builtins;
}

static int
set_globals_builtins(PyObject *globals, PyObject *builtins)
{
    if (PyDict_Check(globals)) {
        if (_PyDict_SetValue((PyDictObject *)globals, _PyValue_FromObjectKnown(&_Py_ID(__builtins__)), PyValue_FromObjectBorrow(builtins)) < 0) {
            return -1;
        }
    }
    else {
        if (_PyValue_SetItem(PyValue_FromObjectBorrow(globals), _PyValue_FromObjectKnown(&_Py_ID(__builtins__)), PyValue_FromObjectBorrow(builtins)) < 0) {
            if (PyFrozenDict_Check(globals)) {
                PyErr_SetString(PyExc_TypeError,
                                "cannot assign __builtins__ to frozendict globals");
            }
            return -1;
        }
    }
    return 0;
}

int
_PyEval_EnsureBuiltins(PyThreadState *tstate, PyObject *globals,
                       PyObject **p_builtins)
{
    PyObject *builtins = get_globals_builtins(globals);
    if (builtins == NULL) {
        if (_PyErr_Occurred(tstate)) {
            return -1;
        }
        builtins = PyEval_GetBuiltins();  // borrowed
        if (builtins == NULL) {
            assert(_PyErr_Occurred(tstate));
            return -1;
        }
        Py_INCREF(builtins);
        if (set_globals_builtins(globals, builtins) < 0) {
            Py_DECREF(builtins);
            return -1;
        }
    }
    if (p_builtins != NULL) {
        *p_builtins = builtins;
    }
    else {
        Py_DECREF(builtins);
    }
    return 0;
}

int
_PyEval_EnsureBuiltinsWithModule(PyThreadState *tstate, PyObject *globals,
                                 PyObject **p_builtins)
{
    PyObject *builtins = get_globals_builtins(globals);
    if (builtins == NULL) {
        if (_PyErr_Occurred(tstate)) {
            return -1;
        }
        builtins = PyImport_ImportModuleLevel("builtins", NULL, NULL, NULL, 0);
        if (builtins == NULL) {
            return -1;
        }
        if (set_globals_builtins(globals, builtins) < 0) {
            Py_DECREF(builtins);
            return -1;
        }
    }
    if (p_builtins != NULL) {
        *p_builtins = builtins;
    }
    else {
        Py_DECREF(builtins);
    }
    return 0;
}

PyObject*
PyEval_GetFrameLocals(void)
{
    return _PyEval_GetFrameLocals();
}

PyObject* PyEval_GetFrameGlobals(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
    _PyInterpreterFrame *current_frame = _PyThreadState_GetFrame(tstate);
    if (current_frame == NULL) {
        return NULL;
    }
    return Py_XNewRef(_PyFrame_GetGlobals(current_frame));
}

PyObject* PyEval_GetFrameBuiltins(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
    return Py_XNewRef(_PyEval_GetBuiltins(tstate));
}

int
PyEval_MergeCompilerFlags(PyCompilerFlags *cf)
{
    PyThreadState *tstate = _PyThreadState_GET();
    _PyInterpreterFrame *current_frame = tstate->current_frame;
    if (current_frame == tstate->base_frame) {
        current_frame = NULL;
    }
    int result = cf->cf_flags != 0;

    if (current_frame != NULL) {
        const int codeflags = _PyFrame_GetCode(current_frame)->co_flags;
        const int compilerflags = codeflags & PyCF_MASK;
        if (compilerflags) {
            result = 1;
            cf->cf_flags |= compilerflags;
        }
    }
    return result;
}

static const char *
functionobject_get_name(PyFunctionObject *f)
{
#ifdef Py_GIL_DISABLED
    for (;;) {
        PyObject *name = Py_NewRef(FT_ATOMIC_LOAD_PTR_ACQUIRE(f->func_name));
        // UTF-8 conversion may detach while acquiring the string's lock.
        // This could result in func_name being freed if func_name was
        // recently replaced using _PyObject_XSetRefDelayed().  The returned
        // char* is only valid until the next quiescent point.
        const char *result = PyUnicode_AsUTF8(name);
        if (result == NULL) {
            Py_DECREF(name);
            return NULL;
        }
        int unchanged = name == FT_ATOMIC_LOAD_PTR_ACQUIRE(f->func_name);
        Py_DECREF(name);
        if (unchanged) {
            return result;
        }
    }
#else
    return PyUnicode_AsUTF8(f->func_name);
#endif
}

const char *
PyEval_GetFuncName(PyObject *func)
{
    if (PyMethod_Check(func))
        return PyEval_GetFuncName(PyMethod_GET_FUNCTION(func));
    else if (PyFunction_Check(func)) {
        return functionobject_get_name((PyFunctionObject *)func);
    }
    else if (PyCFunction_Check(func))
        return ((PyCFunctionObject*)func)->m_ml->ml_name;
    else
        return Py_TYPE(func)->tp_name;
}

const char *
PyEval_GetFuncDesc(PyObject *func)
{
    if (PyMethod_Check(func))
        return "()";
    else if (PyFunction_Check(func))
        return "()";
    else if (PyCFunction_Check(func))
        return "()";
    else
        return " object";
}

int
_PyEval_SliceIndex(PyObject *v, Py_ssize_t *pi)
{
    if (Py_IsNone(v)) {
        return 1;
    }
    return _PyEval_SliceIndexNotNone(v, pi);
}

int
_PyEval_SliceIndexNotNone(PyObject *v, Py_ssize_t *pi)
{
    PyThreadState *tstate = _PyThreadState_GET();
    Py_ssize_t x;
    if (PyLong_CheckExact(v) && _PyLong_IsCompact((PyLongObject *)v)) {
        *pi = _PyLong_CompactValue((PyLongObject *)v);
        return 1;
    }
    if (_PyIndex_Check(v)) {
        x = _PyValue_AsSsize_t(PyValue_FromObjectBorrow(v), NULL);
        if (x == -1 && _PyErr_Occurred(tstate))
            return 0;
    }
    else {
        _PyErr_SetString(tstate, PyExc_TypeError,
                         "slice indices must be integers or "
                         "have an __index__ method");
        return 0;
    }
    *pi = x;
    return 1;
}

int
_PyEval_UnpackIndices(PyObject *start, PyObject *stop,
                      Py_ssize_t len,
                      Py_ssize_t *istart, Py_ssize_t *istop)
{
    if (len < 0) {
        return 0;
    }
    *istart = 0;
    *istop = PY_SSIZE_T_MAX;
    if (!_PyEval_SliceIndex(start, istart)) {
        return 0;
    }
    if (!_PyEval_SliceIndex(stop, istop)) {
        return 0;
    }
    PySlice_AdjustIndices(len, istart, istop, 1);
    return 1;
}

// container[start:stop] = v, for STORE_SLICE. Return 0, or -1 with an
// exception set.
int
(_PyEval_StoreSlice)(PyValueBorrow v_st, PyValueBorrow container_st,
                   PyValueBorrow start_st, PyValueBorrow stop_st)
{
    Py_ssize_t start, stop;
    if (PyValue_IsPointerSpace(v_st) && PyValue_IsPointerSpace(container_st) &&
        PyList_CheckExact(PyValue_AsKnownObjectBorrow(container_st)) &&
        inline_slice_bounds(start_st, stop_st, &start, &stop))
    {
        return _PyList_StoreSlice(PyValue_AsKnownObjectBorrow(container_st), start, stop,
                                  PyValue_AsKnownObjectBorrow(v_st));
    }
    PyObject *slice = _PyEval_slice_of_bounds(start_st, stop_st);
    if (slice == NULL) {
        return -1;
    }
    int err = _PyValue_SetItem(container_st, PyValue_FromObjectBorrow(slice), v_st);
    Py_DECREF(slice);
    return err;
}

PyObject *
_PyEval_ImportName(PyThreadState *tstate, PyObject *builtins,
            PyObject *globals, PyObject *locals, PyObject *name,
            PyObject *fromlist, int level)
{
    PyObject *import_func;
    if (PyMapping_GetOptionalItem(builtins, &_Py_ID(__import__),
                                  &import_func) < 0) {
        return NULL;
    }
    if (import_func == NULL) {
        _PyErr_SetString(tstate, PyExc_ImportError, "__import__ not found");
        return NULL;
    }

    PyObject *res = _PyEval_ImportNameWithImport(
        tstate, import_func, globals, locals, name, fromlist, level);
    Py_DECREF(import_func);
    return res;
}

PyObject *
_PyEval_ImportNameWithImport(PyThreadState *tstate, PyObject *import_func,
                             PyObject *globals, PyObject *locals,
                             PyObject *name, PyObject *fromlist, int level)
{
    if (locals == NULL) {
        locals = Py_None;
    }

    /* Fast path for not overloaded __import__. */
    if (_PyImport_IsDefaultImportFunc(tstate->interp, import_func)) {
        return PyImport_ImportModuleLevelObject(
                        name,
                        globals,
                        locals,
                        fromlist,
                        level);
    }

    PyObject *level_o = PyLong_FromLong(level);
    if (level_o == NULL) {
        return NULL;
    }
    PyObject *args[5] = {name, globals, locals, fromlist, level_o};
    PyObject *res = PyObject_Vectorcall(import_func, args, 5, NULL);
    Py_DECREF(level_o);
    return res;
}

static int
check_lazy_import_compatibility(PyThreadState *tstate, PyObject *globals,
                               PyObject *name, int level)
{
     // Check if this module should be imported lazily due to
     // the compatibility mode support via __lazy_modules__.
    PyObject *lazy_modules = NULL;
    PyObject *abs_name = NULL;
    int res = -1;

    if (globals != NULL &&
        PyMapping_GetOptionalItem(globals, &_Py_ID(__lazy_modules__),
                                  &lazy_modules) < 0)
    {
        return -1;
    }
    if (lazy_modules == NULL) {
        assert(!PyErr_Occurred());
        return 0;
    }

    abs_name = _PyImport_GetAbsName(tstate, name, globals, level);
    if (abs_name == NULL) {
        goto error;
    }

    res = _PyValue_Contains(PyValue_FromObjectBorrow(lazy_modules), PyValue_FromObjectBorrow(abs_name));
error:
    Py_XDECREF(abs_name);
    Py_XDECREF(lazy_modules);
    return res;
}

static int
is_lazy_import_module_level(void)
{
    _PyInterpreterFrame *frame = _PyEval_GetFrame();
    return frame != NULL && _PyFrame_GetGlobals(frame) == _PyFrame_GetLocalsObj(frame);
}

PyObject *
_PyEval_LazyImportName(PyThreadState *tstate, PyObject *builtins,
                       PyObject *globals, PyObject *locals, PyObject *name,
                       PyObject *fromlist, int level, int lazy)
{
    PyObject *res = NULL;
    // Check if global policy overrides the local syntax
    switch (PyImport_GetLazyImportsMode()) {
        case PyImport_LAZY_ALL:
            if (!lazy) {
                lazy = is_lazy_import_module_level();
            }
            break;
        case PyImport_LAZY_NORMAL:
            break;
    }

    if (!lazy) {
        // See if __lazy_modules__ forces this to be lazy.
        // __lazy_modules__ only applies at module level; exec() inside
        // functions or classes should remain eager.
        if (is_lazy_import_module_level()) {
            lazy = check_lazy_import_compatibility(tstate, globals, name, level);
            if (lazy < 0) {
                return NULL;
            }
        }
    }

    if (!lazy) {
        // Not a lazy import or lazy imports are disabled, fallback to the
        // regular import.
        return _PyEval_ImportName(tstate, builtins, globals, locals,
                                  name, fromlist, level);
    }

    PyObject *lazy_import_func;
    if (PyMapping_GetOptionalItem(builtins, &_Py_ID(__lazy_import__),
                                  &lazy_import_func) < 0) {
        goto error;
    }
    if (lazy_import_func == NULL) {
        assert(!PyErr_Occurred());
        _PyErr_SetString(tstate, PyExc_ImportError,
                         "__lazy_import__ not found");
        goto error;
    }

    if (locals == NULL) {
        locals = Py_None;
    }

    if (_PyImport_IsDefaultLazyImportFunc(tstate->interp, lazy_import_func)) {
        res = _PyImport_LazyImportModuleLevelObject(
            tstate, name, builtins, globals, locals, fromlist, level
        );
        goto error;
    }

    PyObject *level_o = PyLong_FromLong(level);
    if (level_o == NULL) {
        goto error;
    }
    PyObject *args[5] = {name, globals, locals, fromlist, level_o};
    res = PyObject_Vectorcall(lazy_import_func, args, 5, NULL);
    Py_DECREF(level_o);
error:
    Py_XDECREF(lazy_import_func);
    return res;
}

static PyValue
_eval_import_from_miss(PyThreadState *tstate, PyValueBorrow v, PyObject *name)
{
    PyValue mod_name_value = PyValue_NULL;
    PyValue spec_value = PyValue_NULL;
    PyValue origin_value = PyValue_NULL;
    PyObject *mod_name = NULL;
    PyObject *mod_name_or_unknown = NULL;
    PyObject *unknown_name = NULL;
    PyObject *origin = NULL;
    PyObject *module_origin = NULL;
    PyObject *errmsg = NULL;

    _PyStatusValue name_attr = _PyValue_GetOptionalAttr(
        v, &_Py_ID(__name__));
    if (name_attr.status < 0) {
        return PyValue_NULL;
    }
    if (name_attr.status > 0 && PyValue_IsObject(name_attr.value) &&
        PyUnicode_Check(PyValue_AsKnownObjectBorrow(name_attr.value)))
    {
        mod_name_value = name_attr.value;
        mod_name = PyValue_AsKnownObjectBorrow(mod_name_value);
    }
    else {
        PyValue_XCLOSE(name_attr.value);
        goto error;
    }

    PyObject *fullmodname = PyUnicode_FromFormat("%U.%U", mod_name, name);
    if (fullmodname == NULL) {
        goto done;
    }
    PyObject *x = PyImport_GetModule(fullmodname);
    Py_DECREF(fullmodname);
    if (x == NULL && !_PyErr_Occurred(tstate)) {
        goto error;
    }
    PyValue_CLOSE(mod_name_value);
    if (x == NULL) {
        return PyValue_NULL;
    }
    return PyValue_FromObjectSteal(x);

error:
    if (mod_name == NULL) {
        unknown_name = PyUnicode_FromString("<unknown module name>");
        if (unknown_name == NULL) {
            goto done;
        }
        mod_name_or_unknown = unknown_name;
    }
    else {
        mod_name_or_unknown = mod_name;
    }

    _PyStatusValue spec_attr = _PyValue_GetOptionalAttr(
        v, &_Py_ID(__spec__));
    if (spec_attr.status < 0) {
        goto done;
    }
    int has_spec = spec_attr.status > 0;
    if (has_spec) {
        spec_value = spec_attr.value;
    }
    if (!has_spec) {
        errmsg = PyUnicode_FromFormat(
            "cannot import name %R from %R (unknown location)",
            name, mod_name_or_unknown
        );
        goto done_with_errmsg;
    }
    int origin_status = _PyModuleSpec_GetFileOriginValue(
        PyValue_Borrow(spec_value), &origin_value);
    if (origin_status < 0) {
        goto done;
    }
    if (origin_status > 0) {
        origin = PyValue_AsKnownObjectBorrow(origin_value);
    }

    int is_possibly_shadowing = _PyModule_IsPossiblyShadowing(origin);
    if (is_possibly_shadowing < 0) {
        goto done;
    }
    int is_possibly_shadowing_stdlib = 0;
    if (is_possibly_shadowing) {
        PyObject *stdlib_modules;
        if (PySys_GetOptionalAttrString("stdlib_module_names", &stdlib_modules) < 0) {
            goto done;
        }
        if (stdlib_modules && PyAnySet_Check(stdlib_modules)) {
            is_possibly_shadowing_stdlib = PySet_ContainsValue(
                stdlib_modules, PyValue_FromObjectBorrow(mod_name_or_unknown));
            if (is_possibly_shadowing_stdlib < 0) {
                Py_XDECREF(stdlib_modules);
                goto done;
            }
        }
        Py_XDECREF(stdlib_modules);
    }

    if (origin == NULL && PyValue_IsObject(v) &&
        PyModule_Check(PyValue_AsKnownObjectBorrow(v)))
    {
        module_origin = PyModule_GetFilenameObject(
            PyValue_AsKnownObjectBorrow(v));
        origin = module_origin;
        if (module_origin == NULL) {
            if (!PyErr_ExceptionMatches(PyExc_SystemError)) {
                goto done;
            }
            _PyErr_Clear(tstate);
        }
        assert(origin == NULL || PyUnicode_Check(origin));
    }

    if (is_possibly_shadowing_stdlib) {
        assert(origin);
        errmsg = PyUnicode_FromFormat(
            "cannot import name %R from %R "
            "(consider renaming %R since it has the same "
            "name as the standard library module named %R "
            "and prevents importing that standard library module)",
            name, mod_name_or_unknown, origin, mod_name_or_unknown
        );
    }
    else {
        int rc = _PyModuleSpec_IsInitializingValue(
            PyValue_Borrow(spec_value));
        if (rc < 0) {
            goto done;
        }
        else if (rc > 0) {
            if (is_possibly_shadowing) {
                assert(origin);
                errmsg = PyUnicode_FromFormat(
                    "cannot import name %R from %R "
                    "(consider renaming %R if it has the same name "
                    "as a library you intended to import)",
                    name, mod_name_or_unknown, origin
                );
            }
            else if (origin) {
                errmsg = PyUnicode_FromFormat(
                    "cannot import name %R from partially initialized module %R "
                    "(most likely due to a circular import) (%S)",
                    name, mod_name_or_unknown, origin
                );
            }
            else {
                errmsg = PyUnicode_FromFormat(
                    "cannot import name %R from partially initialized module %R "
                    "(most likely due to a circular import)",
                    name, mod_name_or_unknown
                );
            }
        }
        else {
            assert(rc == 0);
            if (origin) {
                errmsg = PyUnicode_FromFormat(
                    "cannot import name %R from %R (%S)",
                    name, mod_name_or_unknown, origin
                );
            }
            else {
                errmsg = PyUnicode_FromFormat(
                    "cannot import name %R from %R (unknown location)",
                    name, mod_name_or_unknown
                );
            }
        }
    }

done_with_errmsg:
    if (errmsg != NULL) {
        _PyErr_SetImportErrorWithNameFrom(errmsg, mod_name, origin, name);
        Py_DECREF(errmsg);
    }

done:
    Py_XDECREF(module_origin);
    PyValue_XCLOSE(origin_value);
    PyValue_XCLOSE(spec_value);
    PyValue_XCLOSE(mod_name_value);
    Py_XDECREF(unknown_name);
    return PyValue_NULL;
}

PyValue
_PyEval_ImportFromValue(PyThreadState *tstate, PyValueBorrow v, PyObject *name)
{
    _PyStatusValue attr = _PyValue_GetOptionalAttr(v, name);
    if (attr.status > 0) {
        return attr.value;
    }
    if (attr.status < 0) {
        return PyValue_NULL;
    }
    return _eval_import_from_miss(tstate, v, name);
}

PyObject *
_PyEval_ImportFrom(PyThreadState *tstate, PyObject *v, PyObject *name)
{
    PyValue result = _PyEval_ImportFromValue(
        tstate, PyValue_FromObjectBorrow(v), name);
    if (PyValue_IsNull(result)) {
        return NULL;
    }
    return _PyValue_AsObjectStealAt(result, BOX_SITE_ATTRIBUTE);
}

int
_PyEval_CheckExceptTypeValid(PyThreadState *tstate, PyObject* right)
{
    if (PyTuple_Check(right)) {
        Py_ssize_t i, length;
        length = PyTuple_GET_SIZE(right);
        for (i = 0; i < length; i++) {
            PyValueBorrow exc = PyTuple_GET_VALUE(right, i);
            if (!PyValue_IsObject(exc) ||
                !PyExceptionClass_Check(PyValue_AsKnownObjectBorrow(exc))) {
                _PyErr_SetString(tstate, PyExc_TypeError,
                    CANNOT_CATCH_MSG);
                return -1;
            }
        }
    }
    else {
        if (!PyExceptionClass_Check(right)) {
            _PyErr_SetString(tstate, PyExc_TypeError,
                CANNOT_CATCH_MSG);
            return -1;
        }
    }
    return 0;
}

int
(_PyEval_CheckExceptTypeValidValue)(PyThreadState *tstate, PyValueBorrow right)
{
    if (!PyValue_IsObject(right)) {
        _PyErr_SetString(tstate, PyExc_TypeError, CANNOT_CATCH_MSG);
        return -1;
    }
    return _PyEval_CheckExceptTypeValid(tstate, PyValue_AsKnownObjectBorrow(right));
}

int
(_PyEval_CheckExceptStarTypeValidValue)(PyThreadState *tstate, PyValueBorrow right)
{
    if (!PyValue_IsObject(right)) {
        _PyErr_SetString(tstate, PyExc_TypeError, CANNOT_CATCH_MSG);
        return -1;
    }
    return _PyEval_CheckExceptStarTypeValid(tstate, PyValue_AsKnownObjectBorrow(right));
}

int
_PyEval_CheckExceptStarTypeValid(PyThreadState *tstate, PyObject* right)
{
    if (_PyEval_CheckExceptTypeValid(tstate, right) < 0) {
        return -1;
    }

    /* reject except *ExceptionGroup */

    int is_subclass = 0;
    if (PyTuple_Check(right)) {
        Py_ssize_t length = PyTuple_GET_SIZE(right);
        for (Py_ssize_t i = 0; i < length; i++) {
            /* CheckExceptTypeValid has already proved object/class entries. */
            PyObject *exc = _PyTuple_GET_OBJECT(right, i);
            is_subclass = PyObject_IsSubclass(exc, PyExc_BaseExceptionGroup);
            if (is_subclass < 0) {
                return -1;
            }
            if (is_subclass) {
                break;
            }
        }
    }
    else {
        is_subclass = PyObject_IsSubclass(right, PyExc_BaseExceptionGroup);
        if (is_subclass < 0) {
            return -1;
        }
    }
    if (is_subclass) {
        _PyErr_SetString(tstate, PyExc_TypeError,
            CANNOT_EXCEPT_STAR_EG);
            return -1;
    }
    return 0;
}

int
_Py_Check_ArgsIterable(PyThreadState *tstate, PyObject *func, PyObject *args)
{
    if (Py_TYPE(args)->tp_iter == NULL && !_PyValue_SequenceCheck(PyValue_FromObjectBorrow(args))) {
        _PyErr_Format(tstate, PyExc_TypeError,
                      "Value after * must be an iterable, not %.200s",
                      Py_TYPE(args)->tp_name);
        return -1;
    }
    return 0;
}

Py_NO_INLINE PyValue
(_PyEval_CallIntrinsic2)(PyThreadState *tstate, int oparg,
                         PyValueBorrow value2, PyValueBorrow value1)
{
    PyObject *boxes[2];
    _PyValueTemps temps = {boxes, 0, 2};
    PyValue res = PyValue_NULL;
    PyObject *value1_o = _PyValueTemps_Object(&temps, value1);
    PyObject *value2_o = value1_o != NULL ? _PyValueTemps_Object(&temps, value2) : NULL;
    if (value2_o != NULL) {
        PyObject *res_o = _PyIntrinsics_BinaryFunctions[oparg].func(tstate, value2_o, value1_o);
        if (res_o != NULL) {
            res = PyValue_FromObjectSteal(res_o);
        }
    }
    _PyValueTemps_Close(&temps);
    return res;
}

Py_NO_INLINE PyValue
(_PyEval_CallMethodDescriptorO)(PyThreadState *tstate, PyCFunction cfunc,
                              PyValueBorrow self, PyValueBorrow arg)
{
    if (PyValue_IsObject(self) && PyValue_IsObject(arg)) {
        _PyBorrowMark borrow_mark = _PyBorrowScope_Enter(tstate);
        PyObject *res_o = _PyCFunction_TrampolineCall(
            cfunc, PyValue_AsKnownObjectBorrow(self),
            PyValue_AsKnownObjectBorrow(arg));
        _PyBorrowScope_Exit(tstate, borrow_mark);
        assert((res_o != NULL) ^ (_PyErr_Occurred(tstate) != NULL));
        return res_o == NULL ? PyValue_NULL : PyValue_FromObjectSteal(res_o);
    }
    PyObject *boxes[2];
    _PyValueTemps temps = {boxes, 0, 2};
    PyValue res = PyValue_NULL;
    PyObject *self_o = _PyValueTemps_Object(&temps, self);
    PyObject *arg_o = self_o != NULL ? _PyValueTemps_Object(&temps, arg) : NULL;
    if (arg_o != NULL) {
        _PyBorrowMark borrow_mark = _PyBorrowScope_Enter(tstate);
        PyObject *res_o = _PyCFunction_TrampolineCall(cfunc, self_o, arg_o);
        _PyBorrowScope_Exit(tstate, borrow_mark);
        assert((res_o != NULL) ^ (_PyErr_Occurred(tstate) != NULL));
        if (res_o != NULL) {
            res = PyValue_FromObjectSteal(res_o);
        }
    }
    _PyValueTemps_Close(&temps);
    return res;
}

Py_NO_INLINE PyValue
(_PyEval_CallMethodDescriptorNoArgs)(PyThreadState *tstate, PyCFunction cfunc,
                                   PyValueBorrow self)
{
    if (PyValue_IsObject(self)) {
        _PyBorrowMark borrow_mark = _PyBorrowScope_Enter(tstate);
        PyObject *res_o = _PyCFunction_TrampolineCall(
            cfunc, PyValue_AsKnownObjectBorrow(self), NULL);
        _PyBorrowScope_Exit(tstate, borrow_mark);
        assert((res_o != NULL) ^ (_PyErr_Occurred(tstate) != NULL));
        return res_o == NULL ? PyValue_NULL : PyValue_FromObjectSteal(res_o);
    }
    PyObject *boxes[1];
    _PyValueTemps temps = {boxes, 0, 1};
    PyValue res = PyValue_NULL;
    PyObject *self_o = _PyValueTemps_Object(&temps, self);
    if (self_o != NULL) {
        _PyBorrowMark borrow_mark = _PyBorrowScope_Enter(tstate);
        PyObject *res_o = _PyCFunction_TrampolineCall(cfunc, self_o, NULL);
        _PyBorrowScope_Exit(tstate, borrow_mark);
        assert((res_o != NULL) ^ (_PyErr_Occurred(tstate) != NULL));
        if (res_o != NULL) {
            res = PyValue_FromObjectSteal(res_o);
        }
    }
    _PyValueTemps_Close(&temps);
    return res;
}

void
(_PyEval_FormatKwargsError)(PyThreadState *tstate, PyValueBorrow func, PyObject *kwargs, PyObject *dupkey)
{
    if (dupkey != NULL) {
        // The callable may be a number: boxed here, out of the handler
        PyObject *func_o = PyValue_AsObject(func);
        if (func_o == NULL) {
            return;
        }
        PyObject *funcstr = _PyObject_FunctionStr(func_o);
        Py_DECREF(func_o);
        _PyErr_Format(
            tstate, PyExc_TypeError,
            "%V got multiple values for keyword argument '%S'",
            funcstr, "function", dupkey);
        Py_XDECREF(funcstr);
        return;
    }
    /* _PyDict_MergeUniq raises attribute
     * error (percolated from an attempt
     * to get 'keys' attribute) instead of
     * a type error if its second argument
     * is not a mapping.
     */
    if (_PyErr_ExceptionMatches(tstate, PyExc_AttributeError)) {
        PyObject *exc = _PyErr_GetRaisedException(tstate);
        int has_keys = PyObject_HasAttrWithError(kwargs, &_Py_ID(keys));
        if (has_keys == 0) {
            _PyErr_Format(
                tstate, PyExc_TypeError,
                "Value after ** must be a mapping, not %T",
                kwargs);
            Py_DECREF(exc);
        }
        else {
            _PyErr_ChainExceptions1Tstate(tstate, exc);
        }
    }
}

void
_PyEval_FormatExcCheckArg(PyThreadState *tstate, PyObject *exc,
                          const char *format_str, PyObject *obj)
{
    const char *obj_str;

    if (!obj)
        return;

    obj_str = PyUnicode_AsUTF8(obj);
    if (!obj_str)
        return;

    _PyErr_Format(tstate, exc, format_str, obj_str);

    if (exc == PyExc_NameError) {
        // Include the name in the NameError exceptions to offer suggestions later.
        PyObject *exc = PyErr_GetRaisedException();
        if (PyErr_GivenExceptionMatches(exc, PyExc_NameError)) {
            if (((PyNameErrorObject*)exc)->name == NULL) {
                // We do not care if this fails because we are going to restore the
                // NameError anyway.
                (void)_PyValue_SetAttr(PyValue_FromObjectBorrow(exc), &_Py_ID(name), PyValue_FromObjectBorrow(obj));
            }
        }
        PyErr_SetRaisedException(exc);
    }
}

void
_PyEval_FormatExcUnbound(PyThreadState *tstate, PyCodeObject *co, int oparg)
{
    PyObject *name;
    /* Don't stomp existing exception */
    if (_PyErr_Occurred(tstate))
        return;
    name = _PyTuple_GET_OBJECT(co->co_localsplusnames, oparg);
    if (oparg < PyUnstable_Code_GetFirstFree(co)) {
        _PyEval_FormatExcCheckArg(tstate, PyExc_UnboundLocalError,
                                  UNBOUNDLOCAL_ERROR_MSG, name);
    } else {
        _PyEval_FormatExcCheckArg(tstate, PyExc_NameError,
                                  UNBOUNDFREE_ERROR_MSG, name);
    }
}

void
_PyEval_FormatAwaitableError(PyThreadState *tstate, PyTypeObject *type, int oparg)
{
    if (type->tp_as_async == NULL || type->tp_as_async->am_await == NULL) {
        if (oparg == 1) {
            _PyErr_Format(tstate, PyExc_TypeError,
                          "'async with' received an object from __aenter__ "
                          "that does not implement __await__: %.100s",
                          type->tp_name);
        }
        else if (oparg == 2) {
            _PyErr_Format(tstate, PyExc_TypeError,
                          "'async with' received an object from __aexit__ "
                          "that does not implement __await__: %.100s",
                          type->tp_name);
        }
    }
}

Py_ssize_t
PyUnstable_Eval_RequestCodeExtraIndex(freefunc free)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    Py_ssize_t new_index;

#ifdef Py_GIL_DISABLED
    struct _py_code_state *state = &interp->code_state;
    FT_MUTEX_LOCK(&state->mutex);
#endif

    if (interp->co_extra_user_count >= MAX_CO_EXTRA_USERS - 1) {
#ifdef Py_GIL_DISABLED
        FT_MUTEX_UNLOCK(&state->mutex);
#endif
        return -1;
    }

    new_index = interp->co_extra_user_count;
    interp->co_extra_freefuncs[new_index] = free;

    // Publish freefuncs[new_index] before making the index visible.
    FT_ATOMIC_STORE_SSIZE_RELEASE(interp->co_extra_user_count, new_index + 1);

#ifdef Py_GIL_DISABLED
    FT_MUTEX_UNLOCK(&state->mutex);
#endif
    return new_index;
}

int Py_EnterRecursiveCall(const char *where)
{
    return _Py_EnterRecursiveCall(where);
}

void Py_LeaveRecursiveCall(void)
{
    _Py_LeaveRecursiveCall();
}

PyObject *
_PyEval_GetANext(PyObject *aiter)
{
    unaryfunc getter = NULL;
    PyObject *next_iter = NULL;
    PyTypeObject *type = Py_TYPE(aiter);
    if (PyAsyncGen_CheckExact(aiter)) {
        return type->tp_as_async->am_anext(aiter);
    }
    if (type->tp_as_async != NULL){
        getter = type->tp_as_async->am_anext;
    }

    if (getter != NULL) {
        next_iter = (*getter)(aiter);
        if (next_iter == NULL) {
            return NULL;
        }
    }
    else {
        PyErr_Format(PyExc_TypeError,
                        "'async for' requires an iterator with "
                        "__anext__ method, got %.100s",
                        type->tp_name);
        return NULL;
    }

    PyObject *awaitable = _PyCoro_GetAwaitableIter(next_iter);
    if (awaitable == NULL) {
        _PyErr_FormatFromCause(
            PyExc_TypeError,
            "'async for' received an invalid object "
            "from __anext__: %.100s",
            Py_TYPE(next_iter)->tp_name);
    }
    Py_DECREF(next_iter);
    return awaitable;
}

void
_PyEval_LoadGlobalValue(PyObject *globals, PyObject *builtins, PyObject *name,
                        PyValue *writeto)
{
    PyObject *namespace = globals;
    if (PyAnyDict_CheckExact(globals) && PyAnyDict_CheckExact(builtins)) {
        namespace = _PyDict_LoadGlobalValue((PyDictObject *)globals,
                                             (PyDictObject *)builtins,
                                             name, writeto);
        if (PyValue_IsNull(*writeto) && !PyErr_Occurred()) {
            // A missing key does not set an exception in the dictionary helper.
            _PyEval_FormatExcCheckArg(PyThreadState_GET(), PyExc_NameError,
                                        NAME_ERROR_MSG, name);
        }
    }
    else {
        /* Slow-path if globals or builtins is not a dict */
        /* namespace 1: globals */
        PyObject *res;
        if (PyMapping_GetOptionalItem(globals, name, &res) < 0) {
            *writeto = PyValue_NULL;
            return;
        }
        if (res == NULL) {
            /* namespace 2: builtins */
            namespace = builtins;
            if (PyMapping_GetOptionalItem(builtins, name, &res) < 0) {
                *writeto = PyValue_NULL;
                return;
            }
            if (res == NULL) {
                _PyEval_FormatExcCheckArg(
                            PyThreadState_GET(), PyExc_NameError,
                            NAME_ERROR_MSG, name);
                *writeto = PyValue_NULL;
                return;
            }
        }
        *writeto = PyValue_FromObjectSteal(res);
    }

    PyObject *res_o = PyValue_IsObject(*writeto) ?
        PyValue_AsKnownObjectBorrow(*writeto) : NULL;
    if (res_o != NULL && PyLazyImport_CheckExact(res_o)) {
        PyObject *l_v = _PyLazyImport_Reify(
            PyThreadState_GET(), res_o, name, namespace);
        // a move: replaced below
        PyValue old = *writeto;
        *writeto = l_v == NULL ? PyValue_NULL : PyValue_FromObjectSteal(l_v);
        PyValue_XCLOSE(old);
    }
}

PyObject *
(_PyEval_GetAwaitable)(PyValueBorrow iterable_value, int oparg)
{
    if (!PyValue_IsObject(iterable_value)) {
        // A number is not awaitable: _PyCoro_GetAwaitableIter's error,
        // which _PyEval_FormatAwaitableError replaces for `async with`
        PyTypeObject *type = PyValue_TYPE(iterable_value);
        PyErr_Format(PyExc_TypeError,
                     "'%.100s' object can't be awaited", type->tp_name);
        _PyEval_FormatAwaitableError(PyThreadState_GET(), type, oparg);
        return NULL;
    }
    PyObject *iterable = PyValue_AsKnownObjectBorrow(iterable_value);
    PyObject *iter = _PyCoro_GetAwaitableIter(iterable);

    if (iter == NULL) {
        _PyEval_FormatAwaitableError(PyThreadState_GET(),
            Py_TYPE(iterable), oparg);
    }
    else if (PyCoro_CheckExact(iter)) {
        PyCoroObject *coro = (PyCoroObject *)iter;
        int8_t frame_state = FT_ATOMIC_LOAD_INT8_RELAXED(coro->cr_frame_state);
        if (frame_state == FRAME_SUSPENDED_YIELD_FROM ||
            frame_state == FRAME_SUSPENDED_YIELD_FROM_LOCKED)
        {
            /* `iter` is a coroutine object that is being awaited. */
            Py_CLEAR(iter);
            _PyErr_SetString(PyThreadState_GET(), PyExc_RuntimeError,
                             "coroutine is being awaited already");
        }
    }
    return iter;
}

/* Out of line: the lookups pass the address of a local (_PyDict_GetValue's
 * out-parameter), which would be the handler's */
Py_NO_INLINE PyValue
_PyEval_LoadName(PyThreadState *tstate, _PyInterpreterFrame *frame, PyObject *name)
{
    PyObject *namespace = _PyFrame_GetLocalsObj(frame);
    if (namespace == NULL) {
        _PyErr_SetString(tstate, PyExc_SystemError, "no locals found");
        return PyValue_NULL;
    }
    _PyStatusValue found = _PyEval_value_load_from_dict(tstate, namespace, name);
    if (found.status != 0) {
        return found.value;
    }
    namespace = _PyFrame_GetGlobals(frame);
    found.status = _PyDict_GetValue((PyDictObject *)namespace,
                                    PyValue_FromObjectBorrow(name),
                                    &found.value);
    if (found.status < 0) {
        return PyValue_NULL;
    }
    if (found.status > 0) {
        if (PyValue_IsObject(found.value) &&
            PyLazyImport_CheckExact(PyValue_AsKnownObjectBorrow(found.value))) {
            PyObject *reified = _PyLazyImport_Reify(
                tstate, PyValue_AsKnownObjectBorrow(found.value), name, namespace);
            PyValue_CLOSE(found.value);
            return _PyValue_FromObjectResult(reified);
        }
        return found.value;
    }
    namespace = _PyFrame_GetBuiltins(frame);
    found = _PyEval_value_load_from_dict(tstate, namespace, name);
    if (found.status != 0) {
        return found.value;
    }
    _PyEval_FormatExcCheckArg(tstate, PyExc_NameError, NAME_ERROR_MSG, name);
    return PyValue_NULL;
}

/* Called with an error set by a FOR_ITER step: a StopIteration is the
 * exhaustion, so report it to monitoring, clear it and return 1. Any
 * other exception stays set and the result is 0. */
Py_NO_INLINE int
_PyForIter_StopIsExhaustion(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    if (!_PyErr_ExceptionMatches(tstate, PyExc_StopIteration)) {
        return 0;
    }
    _PyEval_MonitorRaise(tstate, frame, frame->instr_ptr);
    _PyErr_Clear(tstate);
    return 1;
}

int
_PyEval_SpecialMethodCanSuggest(PyTypeObject *type, int oparg)
{
    switch (oparg) {
        case SPECIAL___ENTER__:
        case SPECIAL___EXIT__: {
            return type_has_special_method(type, &_Py_ID(__aenter__))
                   && type_has_special_method(type, &_Py_ID(__aexit__));
        }
        case SPECIAL___AENTER__:
        case SPECIAL___AEXIT__: {
            return type_has_special_method(type, &_Py_ID(__enter__))
                   && type_has_special_method(type, &_Py_ID(__exit__));
        }
        default:
            Py_FatalError("unsupported special method");
    }
}


