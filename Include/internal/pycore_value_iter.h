/*
 * Cached iterator cursor (_PyValueIterCursor) for C iteration loops.
 *
 * Captures both the value-layer iternext slot and the legacy tp_iternext slot
 * of an iterator once before entering a C loop. Subsequent steps dispatch
 * through the cached pointers instead of re-reading Py_TYPE(it), matching
 * upstream CPython's cached-iternext loops when __next__ mutates
 * self.__class__ mid-iteration.
 *
 * _PyValueIterCursor_Step preserves PYGEN_RETURN return values and
 * StopIteration exceptions (mirroring _PyValue_IterStep).
 * _PyValueIterCursor_Next consumes them as loop termination (mirroring
 * _PyValue_IterNext). Both pin cur->it across pending finalizer drains so a
 * borrowed iterator stored in a struct field cannot be freed mid-dispatch.
 */

#ifndef Py_INTERNAL_VALUE_ITER_H
#define Py_INTERNAL_VALUE_ITER_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_finalizer_queue.h" // _PyFinalizerQueue_Pending(), _PyValue_XCloseDraining()
#include "pycore_pyerrors.h"        // _PyErr_Occurred(), _PyErr_ExceptionMatches()
#include "pycore_pystate.h"         // _PyThreadState_GET()
#include "pycore_value_ops.h"       // _PyValue_NextNotImplemented()
#include "pycore_value_slots.h"     // _Py_iternextvaluefunc, _PyType_VALUE_SLOT()

typedef struct _PyValueIterCursor {
    PyObject *it;
    _Py_iternextvaluefunc next_val;
    iternextfunc next_obj;
} _PyValueIterCursor;

static inline void
_PyValueIterCursor_Init(_PyValueIterCursor *cur, PyObject *it)
{
    assert(cur != NULL);
    assert(it != NULL);
    PyTypeObject *tp = Py_TYPE(it);
    _Py_iternextvaluefunc next_val = _PyType_VALUE_SLOT(tp, iternext);
    if (next_val != NULL) {
        _PyType_CHECK_VALUE_ROW(tp, _Py_VALUE_SLOT_INDEX_iternext);
    }
    cur->it = it;
    cur->next_val = next_val;
    cur->next_obj = tp->tp_iternext;
}

static inline _PyStatusValue
_pyvalue_iter_cursor_dispatch(const _PyValueIterCursor *cur,
                              PyThreadState *tstate)
{
    PyObject *it = cur->it;
    if (cur->next_val != NULL) {
        _PyStatusValue r = cur->next_val(it);
        assert(r.status != PYGEN_NEXT || !PyValue_IsNull(r.value));
        assert(r.status != PYGEN_ERROR || PyValue_IsNull(r.value));
        return r;
    }
    if (cur->next_obj == NULL) {
        return _PyValue_NextNotImplemented(it);
    }
    PyObject *res = cur->next_obj(it);
    if (res != NULL) {
        return (_PyStatusValue){PYGEN_NEXT, PyValue_FromObjectSteal(res)};
    }
    if (!_PyErr_Occurred(tstate)) {
        return (_PyStatusValue){PYGEN_RETURN, PyValue_NULL};
    }
    return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
}

static inline _PyStatusValue
_PyValueIterCursor_Step(_PyValueIterCursor *cur)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (Py_UNLIKELY(_PyFinalizerQueue_Pending(tstate))) {
        PyObject *it = cur->it;
        Py_INCREF(it);
        _PyFinalizerQueue_Drain(tstate);
        _PyStatusValue r = _pyvalue_iter_cursor_dispatch(cur, tstate);
        Py_DECREF(it);
        return r;
    }
    return _pyvalue_iter_cursor_dispatch(cur, tstate);
}

static inline _PyStatusValue
_PyValueIterCursor_Next(_PyValueIterCursor *cur)
{
    _PyStatusValue r = _PyValueIterCursor_Step(cur);
    if (r.status == PYGEN_NEXT) {
        return r;
    }
    if (r.status == PYGEN_RETURN) {
        _PyValue_XCloseDraining(r.value);
        return (_PyStatusValue){PYGEN_RETURN, PyValue_NULL};
    }
    PyThreadState *tstate = _PyThreadState_GET();
    if (_PyErr_ExceptionMatches(tstate, PyExc_StopIteration)) {
        _PyErr_Clear(tstate);
        return (_PyStatusValue){PYGEN_RETURN, PyValue_NULL};
    }
    return r;
}

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_VALUE_ITER_H */
