#include "Python.h"

#include "pycore_borrow.h"        // _PyBorrowScope_Exit()
#include "pycore_cell.h"          // PyCell_GET_VALUE()
#include "pycore_classobject.h"   // _PyMethod_GET_SELF_VALUE()
#include "pycore_methodobject.h"  // _PyCFunction_GET_SELF_VALUE()
#include "pycore_native_scope.h"
#include "pycore_value_api.h"     // _PyBox_AT()
#include "pycore_value_ops.h"     // _PyType_LookupValue()


static void
initialize_scope(_PyNativeScope *scope, PyThreadState *tstate)
{
    *scope = (_PyNativeScope){
        .tstate = tstate,
        .result = {
            .value = PyValue_NULL,
            .displaced = PyValue_NULL,
            .state = _Py_NATIVE_RESULT_EMPTY,
        },
    };
    scope->objects = scope->argument_objects;
}

/* Borrow an object receiver; box an inline one into receiver_box.  callable
   names the box's call, or is NULL before the callable is known. */
int
_PyNativeScope_SetReceiver(_PyNativeScope *scope, PyValueBorrow receiver,
                           PyObject *callable)
{
    PyObject *object = PyValue_ObjectOrNull(receiver);
    if (object == NULL) {
        object = scope->receiver_box = callable != NULL
            ? _PyValue_AsObjectFor(receiver, _PyBox_CALL_ADAPTER(callable))
            : _PyValue_AsObjectFor(
                  receiver,
                  _PyBox_AT(BOX_SITE_CALL_ADAPTER, BOX_KIND_CALL_ADAPTER,
                            _Py_FUNC_ADDR(_PyNativeScope_Begin)));
        if (object == NULL) {
            return -1;
        }
    }
    scope->receiver_object = object;
    return 0;
}

int
_PyNativeScope_Begin(_PyNativeScope *scope, PyThreadState *tstate,
                     const PyValue *args, Py_ssize_t positional_count,
                     Py_ssize_t total_count, PyValue self_or_null,
                     PyObject *kwnames)
{
    initialize_scope(scope, tstate);
    if (tstate == NULL || positional_count < 0 || positional_count > 1 ||
        positional_count != total_count || kwnames != NULL ||
        (total_count != 0 && args == NULL) ||
        (!PyValue_IsNull(self_or_null) &&
         !PyValue_IsLanguageValue(self_or_null)) ||
        (total_count != 0 && !PyValue_IsLanguageValue(args[0])))
    {
        if (!PyErr_Occurred()) {
            PyErr_SetString(PyExc_SystemError,
                            "invalid fixed native scope arguments");
        }
        return -1;
    }
    scope->nargs = total_count;
    scope->positional_count = positional_count;
    if (!PyValue_IsNull(self_or_null)) {
        if (_PyNativeScope_SetReceiver(scope, PyValue_Borrow(self_or_null), NULL) < 0) {
            return -1;
        }
    }
    if (total_count != 0) {
        /* Pass an object borrowed, as upstream passes its stack: the caller
           keeps it alive until End.  Box an inline value now; End releases
           the box. */
        if (PyValue_IsInline(args[0])) {
            /* The callee is not known here: the scope names itself. */
            scope->argument_box = _PyValue_AsObjectFor(
                args[0],
                _PyBox_AT(BOX_SITE_CALL_ADAPTER, BOX_KIND_CALL_ADAPTER,
                          _Py_FUNC_ADDR(_PyNativeScope_Begin)));
            if (scope->argument_box == NULL) {
                return -1;
            }
            scope->objects[0] = scope->argument_box;
        }
        else {
            scope->objects[0] = PyValue_AsKnownObjectBorrow(args[0]);
        }
    }
    return 0;
}

int
_PyNativeScope_Objects(_PyNativeScope *scope, PyObject *const **args)
{
    assert(!scope->ended);
    /* Begin and the call set the objects: borrowed, or boxes of inline
       values that End releases. */
    *args = scope->objects;
    return 0;
}

int
_PyNativeScope_StageResult(_PyNativeScope *scope, PyObject *owned_result,
                           _PyNativeResult *out)
{
    assert(!scope->ended);
    assert(out == &scope->result);
    assert(out->state == _Py_NATIVE_RESULT_EMPTY);
    if (owned_result == NULL) {
        if (!PyErr_Occurred()) {
            PyErr_SetString(PyExc_SystemError,
                            "native function returned NULL without an error");
        }
        return -1;
    }
    /* Preparation releases a scalar box at once (the release contract in
     * pycore_value.h); every caller has checked the result with
     * _Py_CheckFunctionResult() or holds an owned object. */
    out->value = PyValue_PrepareOwned(owned_result);
    out->state = _Py_NATIVE_RESULT_STAGED;
    return 0;
}

void
_PyNativeResult_Publish(_PyNativeResult *out, PyValue *destination,
                        _PyNativePublishState publish_state,
                        void *caller_state)
{
    assert(out->state == _Py_NATIVE_RESULT_STAGED);
    assert(!PyErr_Occurred());
    assert(publish_state != NULL);
    assert(PyValue_IsLanguageValue(out->value));
    _PyValue_CheckHome(out->value);
    assert(PyValue_IsNull(*destination) ||
           PyValue_IsLanguageValue(*destination));
    _PyValue_RecheckHome(*destination);
    out->displaced = *destination;
    *destination = out->value;
    out->value = PyValue_NULL;
    out->state = _Py_NATIVE_RESULT_PUBLISHED;
    publish_state(caller_state);
}

void
_PyNativeResult_Abort(_PyNativeResult *out,
                      _PyNativePublishState publish_error_state,
                      void *caller_state)
{
    assert(out->state == _Py_NATIVE_RESULT_EMPTY ||
           out->state == _Py_NATIVE_RESULT_STAGED);
    assert(publish_error_state != NULL);
    out->state = _Py_NATIVE_RESULT_ABORTED;
    publish_error_state(caller_state);
}

void
_PyNativeScope_End(_PyNativeScope *scope)
{
    if (scope->ended) {
        return;
    }
    _PyNativeResult *out = &scope->result;
    assert(out->state == _Py_NATIVE_RESULT_PUBLISHED ||
           out->state == _Py_NATIVE_RESULT_ABORTED);
    scope->ended = 1;
    out->state = _Py_NATIVE_RESULT_DRAINED;
    PyValue_CLEAR(out->value);
    PyValue_CLEAR(out->displaced);
    scope->argument_objects[0] = NULL;
    Py_CLEAR(scope->argument_box);
    scope->receiver_object = NULL;
    Py_CLEAR(scope->receiver_box);
    scope->callable = NULL;
    scope->objects = NULL;
    scope->nargs = 0;
}


/* Zero-cost borrowed C-API helpers for -DPy_VALUE_BORROW_COMPAT. */

PyAPI_FUNC(PyObject *) _PyDict_BorrowItemString(PyObject *op, const char *key);

PyAPI_FUNC(PyObject *)
_PySys_BorrowObject(const char *name)
{
    PyThreadState *tstate = _PyThreadState_GET();
    PyObject *sysdict = tstate->interp->sysdict;
    if (sysdict == NULL) {
        return NULL;
    }
    return _PyDict_BorrowItemString(sysdict, name);
}

PyAPI_FUNC(PyObject *)
_PyCFunction_BorrowSelf(PyObject *func)
{
    if (!PyCFunction_Check(func)) {
        PyErr_BadInternalCall();
        return NULL;
    }
    return _PyValue_BorrowAsObject(_PyCFunction_GET_SELF_VALUE(func));
}

PyAPI_FUNC(PyObject *)
_PyCFunction_BorrowSelfUnchecked(PyObject *func)
{
    assert(PyCFunction_Check(func));
    return _PyValue_BorrowAsObject(_PyCFunction_GET_SELF_VALUE(func));
}

PyAPI_FUNC(PyObject *)
_PyMethod_BorrowSelf(PyObject *meth)
{
    if (!PyMethod_Check(meth)) {
        PyErr_BadInternalCall();
        return NULL;
    }
    return _PyValue_BorrowAsObject(_PyMethod_GET_SELF_VALUE(meth));
}

PyAPI_FUNC(PyObject *)
_PyMethod_BorrowSelfUnchecked(PyObject *meth)
{
    assert(PyMethod_Check(meth));
    return _PyValue_BorrowAsObject(_PyMethod_GET_SELF_VALUE(meth));
}

PyAPI_FUNC(PyObject *)
_PyCell_BorrowGet(PyObject *cell)
{
    assert(PyCell_Check(cell));
    PyValueBorrow v = PyCell_GET_VALUE(cell);
    if (PyValue_IsNull(v)) {
        return NULL;
    }
    if (PyValue_IsObject(v)) {
        return PyValue_AsKnownObjectBorrow(v);
    }
    if (PyValue_IsInlineInt(v)) {
        int64_t ival = PyValue_InlineInt64(v);
        if (_PY_IS_SMALL_INT(ival)) {
            return (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + ival];
        }
        PyObject *box = PyLong_FromLongLong(ival);
        return box != NULL ? _PyBorrow_KeepForCell(cell, box) : NULL;
    }
    assert(PyValue_IsInlineFloat(v));
    PyObject *box = PyFloat_FromDouble(PyValue_InlineFloat(v));
    return box != NULL ? _PyBorrow_KeepForCell(cell, box) : NULL;
}

/* Raw ownership-transfer setter backing legacy PyCell_SET(): consumes the
 * caller's reference to `value` (canonicalizing exact inline numbers so the
 * cell home invariant holds without leaking a temporary box) and does NOT
 * close the displaced cell owner. If the displaced value was a non-small
 * inline scalar boxed by a prior _PyCell_BorrowGet(cell), detach that box
 * from the borrow stack so the caller's Py_XDECREF(old) releases it once. */
PyAPI_FUNC(void)
_PyCell_SetRaw(PyObject *cell, PyObject *value)
{
    assert(PyCell_Check(cell));
    PyValue next = PyValue_PrepareOwned(value);
    PyValue old = _PyCell_SwapValue((PyCellObject *)cell, next);
    if (PyValue_IsInline(old)) {
        if (!PyValue_IsInlineInt(old) ||
            !_PY_IS_SMALL_INT(PyValue_InlineInt64(old)))
        {
            _PyBorrow_DetachCellBox(cell, old);
        }
    }
}

PyAPI_FUNC(PyObject *)
_PyType_BorrowLookup(PyTypeObject *type, PyObject *name)
{
    _PyStatusValue sv = _PyType_LookupValue(type, name);
    if (!sv.status) {
        return NULL;
    }
    if (PyValue_IsObject(sv.value)) {
        PyObject *obj = PyValue_AsKnownObjectBorrow(sv.value);
        if (_Py_IsImmortal(obj)) {
            return obj;
        }
        if (Py_REFCNT(obj) > 1) {
            PyValue_CLOSE(sv.value);
            return obj;
        }
        return _PyBorrow_Keep(PyValue_AsKnownObjectSteal(sv.value));
    }
    PyObject *res = _PyValue_BorrowAsObject(PyValue_Borrow(sv.value));
    PyValue_XCLOSE(sv.value);
    return res;
}
