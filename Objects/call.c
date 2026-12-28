#include "Python.h"
#include "pycore_typeobject.h"    // _PyType_IsGenericCallPair()
#include "pycore_borrow.h"        // _PyBorrowScope_Enter()
#include "pycore_call.h"          // _PyObject_CallNoArgsTstate()
#include "pycore_ceval.h"         // _Py_EnterRecursiveCallTstate()
#include "pycore_dict.h"          // _PyDict_NewPresized()
#include "pycore_function.h"      // _PyFunction_Vectorcall() definition
#include "pycore_list.h"          // PyList_GET_VALUE()
#include "pycore_interpframe.h"   // _PyInterpreterFrame
#include "pycore_modsupport.h"    // _Py_VaBuildStack()
#include "pycore_object.h"        // _PyCFunctionWithKeywords_TrampolineCall()
#include "pycore_pyerrors.h"      // _PyErr_Occurred()
#include "pycore_pystate.h"       // _PyThreadState_GET()
#include "pycore_tuple.h"         // _PyTuple_GET_OBJECT()
#include "pycore_value.h"         // Owning object bridges and cleanup
#include "pycore_value_api.h"     // _PyValue_AsObjectAt()
#include "pycore_value_call.h"    // _PyValue_VectorcallTstate()
#include "pycore_weakref.h"       // _PyWeakref_GET_REF()


static PyObject *
null_error(PyThreadState *tstate)
{
    if (!_PyErr_Occurred(tstate)) {
        _PyErr_SetString(tstate, PyExc_SystemError,
                         "null argument to internal routine");
    }
    return NULL;
}


PyObject*
_Py_CheckFunctionResult(PyThreadState *tstate, PyObject *callable,
                        PyObject *result, const char *where)
{
    assert((callable != NULL) ^ (where != NULL));

    if (result == NULL) {
        if (!_PyErr_Occurred(tstate)) {
            if (callable)
                _PyErr_Format(tstate, PyExc_SystemError,
                              "%R returned NULL without setting an exception",
                              callable);
            else
                _PyErr_Format(tstate, PyExc_SystemError,
                              "%s returned NULL without setting an exception",
                              where);
#ifdef Py_DEBUG
            /* Ensure that the bug is caught in debug mode.
               Py_FatalError() logs the SystemError exception raised above. */
            Py_FatalError("a function returned NULL without setting an exception");
#endif
            return NULL;
        }
    }
    else {
        if (_PyErr_Occurred(tstate)) {
            Py_DECREF(result);

            if (callable) {
                _PyErr_FormatFromCauseTstate(
                    tstate, PyExc_SystemError,
                    "%R returned a result with an exception set", callable);
            }
            else {
                _PyErr_FormatFromCauseTstate(
                    tstate, PyExc_SystemError,
                    "%s returned a result with an exception set", where);
            }
#ifdef Py_DEBUG
            /* Ensure that the bug is caught in debug mode.
               Py_FatalError() logs the SystemError exception raised above. */
            Py_FatalError("a function returned a result with an exception set");
#endif
            return NULL;
        }
    }
    return result;
}


int
_Py_CheckSlotResult(PyObject *obj, const char *slot_name, int success)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (!success) {
        if (!_PyErr_Occurred(tstate)) {
            _Py_FatalErrorFormat(__func__,
                                 "Slot %s of type %s failed "
                                 "without setting an exception",
                                 slot_name, Py_TYPE(obj)->tp_name);
        }
    }
    else {
        if (_PyErr_Occurred(tstate)) {
            _Py_FatalErrorFormat(__func__,
                                 "Slot %s of type %s succeeded "
                                 "with an exception set",
                                 slot_name, Py_TYPE(obj)->tp_name);
        }
    }
    return 1;
}


/* --- Core PyObject call functions ------------------------------- */

/* Call a callable Python object without any arguments */
PyObject *
PyObject_CallNoArgs(PyObject *func)
{
    EVAL_CALL_STAT_INC_IF_FUNCTION(EVAL_CALL_API, func);
    PyThreadState *tstate = _PyThreadState_GET();
    return _PyObject_VectorcallTstate(tstate, func, NULL, 0, NULL);
}


PyObject *
_PyObject_VectorcallDictTstate(PyThreadState *tstate, PyObject *callable,
                               PyObject *const *args, size_t nargsf,
                               PyObject *kwargs)
{
    assert(callable != NULL && !PyErr_Occurred());
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    assert(nargs >= 0 && (nargs == 0 || args != NULL));
    assert(kwargs == NULL || PyDict_Check(kwargs));
    if (PyVectorcall_Function(callable) == NULL) {
        PyTypeObject *tp = Py_TYPE(callable);
        _Py_vectorcallvaluefunc vf = NULL;
        if ((tp->tp_flags & Py_TPFLAGS_HAVE_VECTORCALL) &&
            tp->tp_value_vectorcall_offset != 0)
        {
            _PyValue_ASSERT_INSTANCE(callable);
            memcpy(&vf, (char *)callable + tp->tp_value_vectorcall_offset,
                   sizeof(vf));
        }
        if (vf == NULL) {
            /* Use tp_call directly with the original kwargs dict, as upstream. */
            return _PyObject_MakeTpCall(tstate, callable, args, nargs, kwargs);
        }
    }
    PyObject *kwnames = NULL;
    PyObject *const *owned_stack = NULL;
    PyObject *result = NULL;
    if (kwargs != NULL && PyDict_GET_SIZE(kwargs) != 0) {
#ifndef Py_GIL_DISABLED
        if (PyDict_CheckExact(kwargs)) {
            Py_ssize_t nkwargs = PyDict_GET_SIZE(kwargs);
            if (nargs <= PY_SSIZE_T_MAX - nkwargs - 1) {
                Py_ssize_t total = nargs + nkwargs;
                PyValue small_v[_PY_FASTCALL_SMALL_STACK + 1];
                PyValue *vbuf = small_v;
                if (total + 1 > (Py_ssize_t)Py_ARRAY_LENGTH(small_v)) {
                    if ((size_t)total > PY_SSIZE_T_MAX / sizeof(PyValue) - 1) {
                        _PyErr_NoMemory(tstate);
                        return NULL;
                    }
                    vbuf = PyMem_Malloc(((size_t)total + 1) * sizeof(PyValue));
                    if (vbuf == NULL) {
                        _PyErr_NoMemory(tstate);
                        return NULL;
                    }
                }
                vbuf[0] = PyValue_NULL;
                Py_ssize_t unpacked = _PyValue_WindowFromDictValues(
                    vbuf + 1 + nargs, nkwargs, kwargs, &kwnames);
                if (unpacked == -1) {
                    if (vbuf != small_v) {
                        PyMem_Free(vbuf);
                    }
                    return NULL;
                }
                if (unpacked == -2) {
                    /* kwargs grew during allocation; fall back to snapshot path. */
                    if (vbuf != small_v) {
                        PyMem_Free(vbuf);
                    }
                    goto fallback_unpack;
                }
                PyObject *call_kwnames = unpacked != 0 ? kwnames : NULL;
                PyTypeObject *tp = Py_TYPE(callable);
                _Py_vectorcallvaluefunc vf = NULL;
                if ((tp->tp_flags & Py_TPFLAGS_HAVE_VECTORCALL) &&
                    tp->tp_value_vectorcall_offset != 0)
                {
                    _PyValue_ASSERT_INSTANCE(callable);
                    memcpy(&vf, (char *)callable + tp->tp_value_vectorcall_offset,
                           sizeof(vf));
                }
                if (vf != NULL) {
                    if (nargs > 0) {
                        _PyValue_WindowFromObjects(vbuf + 1, args, nargs);
                    }
                    PyValue vres = vf(tstate, callable, vbuf + 1,
                                      nargs | PY_VECTORCALL_ARGUMENTS_OFFSET,
                                      call_kwnames);
                    _PyValue_ASSERT_RESULT(tstate, vres);
                    for (Py_ssize_t i = 0; i < unpacked; i++) {
                        PyValue_CLOSE(vbuf[1 + nargs + i]);
                    }
                    Py_DECREF(kwnames);
                    if (vbuf != small_v) {
                        PyMem_Free(vbuf);
                    }
                    result = _PyValue_THUNK_EXIT(vres, BOX_SITE_CALL);
                    return _Py_CheckFunctionResult(tstate, callable, result, NULL);
                }
                Py_ssize_t total_actual = nargs + unpacked;
                PyObject *small_o[_PY_FASTCALL_SMALL_STACK + 1];
                PyObject **obuf = small_o;
                if (total_actual + 1 > (Py_ssize_t)Py_ARRAY_LENGTH(small_o)) {
                    if ((size_t)total_actual > PY_SSIZE_T_MAX / sizeof(PyObject *) - 1) {
                        for (Py_ssize_t i = 0; i < unpacked; i++) {
                            PyValue_CLOSE(vbuf[1 + nargs + i]);
                        }
                        Py_DECREF(kwnames);
                        if (vbuf != small_v) {
                            PyMem_Free(vbuf);
                        }
                        _PyErr_NoMemory(tstate);
                        return NULL;
                    }
                    obuf = PyMem_Malloc(((size_t)total_actual + 1) * sizeof(PyObject *));
                    if (obuf == NULL) {
                        for (Py_ssize_t i = 0; i < unpacked; i++) {
                            PyValue_CLOSE(vbuf[1 + nargs + i]);
                        }
                        Py_DECREF(kwnames);
                        if (vbuf != small_v) {
                            PyMem_Free(vbuf);
                        }
                        _PyErr_NoMemory(tstate);
                        return NULL;
                    }
                }
                obuf[0] = NULL;
                for (Py_ssize_t i = 0; i < nargs; i++) {
                    obuf[1 + i] = args[i];
                }
                for (Py_ssize_t converted = 0; converted < unpacked; converted++) {
                    PyValue kwv = vbuf[1 + nargs + converted];
                    PyObject *obj;
                    if (PyValue_IsObject(kwv)) {
                        obj = PyValue_AsKnownObjectSteal(kwv);
                    }
                    else {
                        obj = _PyValue_AsObjectFor(
                            kwv,
                            _PyBox_AT(BOX_SITE_CALL_ADAPTER, BOX_KIND_CALL_ADAPTER,
                                      _Py_FUNC_ADDR(_PyObject_VectorcallDictTstate)));
                    }
                    if (obj == NULL) {
                        for (Py_ssize_t j = converted + 1; j < unpacked; j++) {
                            PyValue_CLOSE(vbuf[1 + nargs + j]);
                        }
                        for (Py_ssize_t j = 0; j < converted; j++) {
                            Py_DECREF(obuf[1 + nargs + j]);
                        }
                        Py_DECREF(kwnames);
                        if (obuf != small_o) {
                            PyMem_Free(obuf);
                        }
                        if (vbuf != small_v) {
                            PyMem_Free(vbuf);
                        }
                        return NULL;
                    }
                    obuf[1 + nargs + converted] = obj;
                }
                if (vbuf != small_v) {
                    PyMem_Free(vbuf);
                }
                vectorcallfunc func = PyVectorcall_Function(callable);
                if (func == NULL) {
                    result = _PyObject_MakeTpCall(tstate, callable, obuf + 1,
                                                  nargs, call_kwnames);
                }
                else {
                    _PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
                    result = func(callable, obuf + 1,
                                  nargs | PY_VECTORCALL_ARGUMENTS_OFFSET,
                                  call_kwnames);
                    _PyBorrowScope_Exit(tstate, mark);
                }
                for (Py_ssize_t i = 0; i < unpacked; i++) {
                    Py_DECREF(obuf[1 + nargs + i]);
                }
                Py_DECREF(kwnames);
                if (obuf != small_o) {
                    PyMem_Free(obuf);
                }
                return _Py_CheckFunctionResult(tstate, callable, result, NULL);
            }
        }
    fallback_unpack:
#endif
        owned_stack = _PyStack_UnpackDict(tstate, args, nargs, kwargs, &kwnames);
        if (owned_stack == NULL) {
            goto done;
        }
        args = owned_stack;
        nargsf = nargs | PY_VECTORCALL_ARGUMENTS_OFFSET;
    }
    /* Preparation can call out. Select the current ordinary protocol now. */
    vectorcallfunc func = PyVectorcall_Function(callable);
    if (func == NULL) {
        result = _PyObject_MakeTpCall(tstate, callable, args, nargs,
                                     owned_stack != NULL ? kwnames : kwargs);
    }
    else {
        _PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
        result = func(callable, args, nargsf, kwnames);
        _PyBorrowScope_Exit(tstate, mark);
    }
done:
    if (owned_stack != NULL) {
        _PyStack_UnpackDict_Free(owned_stack, nargs, kwnames);
    }
    return _Py_CheckFunctionResult(tstate, callable, result, NULL);
}


PyObject *
PyObject_VectorcallDict(PyObject *callable, PyObject *const *args,
                       size_t nargsf, PyObject *kwargs)
{
    PyThreadState *tstate = _PyThreadState_GET();
    return _PyObject_VectorcallDictTstate(tstate, callable, args, nargsf, kwargs);
}

static void
object_is_not_callable(PyThreadState *tstate, PyObject *callable)
{
    if (Py_IS_TYPE(callable, &PyModule_Type)) {
        // >>> import pprint
        // >>> pprint(thing)
        // Traceback (most recent call last):
        //   File "<stdin>", line 1, in <module>
        // TypeError: 'module' object is not callable. Did you mean: 'pprint.pprint(...)'?
        PyObject *name = PyModule_GetNameObject(callable);
        if (name == NULL) {
            _PyErr_Clear(tstate);
            goto basic_type_error;
        }
        PyObject *attr;
        int res = PyObject_GetOptionalAttr(callable, name, &attr);
        if (res < 0) {
            _PyErr_Clear(tstate);
        }
        else if (res > 0 && PyCallable_Check(attr)) {
            _PyErr_Format(tstate, PyExc_TypeError,
                          "'%.200s' object is not callable. "
                          "Did you mean: '%U.%U(...)'?",
                          Py_TYPE(callable)->tp_name, name, name);
            Py_DECREF(attr);
            Py_DECREF(name);
            return;
        }
        Py_XDECREF(attr);
        Py_DECREF(name);
    }
basic_type_error:
    _PyErr_Format(tstate, PyExc_TypeError, "'%.200s' object is not callable",
                  Py_TYPE(callable)->tp_name);
}


PyObject *
_PyObject_MakeTpCall(PyThreadState *tstate, PyObject *callable,
                     PyObject *const *args, Py_ssize_t nargs,
                     PyObject *keywords)
{
    assert(nargs >= 0 && (nargs == 0 || args != NULL));
    assert(keywords == NULL || PyTuple_Check(keywords) || PyDict_Check(keywords));
    PyObject *argstuple = NULL;
    PyObject *kwdict = NULL, *kwdict_owner = NULL;
    PyObject *result = NULL;
    ternaryfunc call = Py_TYPE(callable)->tp_call;
    if (call == NULL) {
        object_is_not_callable(tstate, callable);
        goto done;
    }
    argstuple = PyTuple_FromArray(args, nargs);
    if (argstuple == NULL) {
        goto done;
    }
    if (keywords == NULL || PyDict_Check(keywords)) {
        /* The caller owns a keyword dict, as upstream. */
        kwdict = keywords;
    }
    else if (PyTuple_GET_SIZE(keywords) != 0) {
        assert(args != NULL);
        kwdict = kwdict_owner = _PyStack_AsDict(args + nargs, keywords);
        if (kwdict == NULL) {
            goto done;
        }
    }
    if (_Py_EnterRecursiveCallTstate(tstate, " while calling a Python object") == 0) {
        _PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
        result = _PyCFunctionWithKeywords_TrampolineCall(
            (PyCFunctionWithKeywords)call, callable, argstuple, kwdict);
        _PyBorrowScope_Exit(tstate, mark);
        _Py_LeaveRecursiveCallTstate(tstate);
    }
done:
    Py_XDECREF(kwdict_owner);
    Py_CLEAR(argstuple);
    return _Py_CheckFunctionResult(tstate, callable, result, NULL);

}


vectorcallfunc
PyVectorcall_Function(PyObject *callable)
{
    return _PyVectorcall_FunctionInline(callable);
}


Py_VALUE_ENTRY PyObject *
PyVectorcall_Call(PyObject *callable, PyObject *tuple, PyObject *kwargs)
{
    PyThreadState *tstate = _PyThreadState_GET();

    /* get vectorcallfunc as in _PyVectorcall_Function, but without
     * the Py_TPFLAGS_HAVE_VECTORCALL check */
    Py_ssize_t offset = Py_TYPE(callable)->tp_vectorcall_offset;
    if (offset <= 0) {
        _PyErr_Format(tstate, PyExc_TypeError,
                      "'%.200s' object does not support vectorcall",
                      Py_TYPE(callable)->tp_name);
        return NULL;
    }
    assert(PyCallable_Check(callable));

    /* The tuple's words are the window (D11): no box on entry. */
    Py_ssize_t nargs = PyTuple_GET_SIZE(tuple);
    PyValue res;
    if (kwargs == NULL || PyDict_GET_SIZE(kwargs) == 0) {
        res = _PyValue_InstanceVectorcall(tstate, callable,
                                          _PyTuple_ITEMS(tuple), nargs, NULL);
    }
    else {
        PyObject *kwnames;
        PyValue *window = _PyValue_StackUnpackDict(
            tstate, _PyTuple_ITEMS(tuple), nargs, kwargs, &kwnames);
        if (window == NULL) {
            return NULL;
        }
        res = _PyValue_InstanceVectorcall(
            tstate, callable, window, nargs | PY_VECTORCALL_ARGUMENTS_OFFSET,
            kwnames);
        _PyValue_StackUnpackDict_Free(window, nargs, kwnames);
    }
    return _PyValue_THUNK_EXIT(res, BOX_SITE_CALL);
}


PyObject *
PyObject_Vectorcall(PyObject *callable, PyObject *const *args,
                     size_t nargsf, PyObject *kwnames)
{
    PyThreadState *tstate = _PyThreadState_GET();
    return _PyObject_VectorcallTstate(tstate, callable,
                                      args, nargsf, kwnames);
}


Py_VALUE_ENTRY PyObject *
_PyObject_Call(PyThreadState *tstate, PyObject *callable,
               PyObject *args, PyObject *kwargs)
{
    /* PyObject_Call() must not be called with an exception set,
       because it can clear it (directly or indirectly) and so the
       caller loses its exception */
    assert(!_PyErr_Occurred(tstate));
    assert(PyTuple_Check(args));
    assert(kwargs == NULL || PyDict_Check(kwargs));
    EVAL_CALL_STAT_INC_IF_FUNCTION(EVAL_CALL_API, callable);
    return _PyValue_THUNK_EXIT(
        _PyValue_Call(tstate, PyValue_FromObjectBorrow(callable), args, kwargs),
        BOX_SITE_CALL);
}

PyObject *
PyObject_Call(PyObject *callable, PyObject *args, PyObject *kwargs)
{
    PyThreadState *tstate = _PyThreadState_GET();
    return _PyObject_Call(tstate, callable, args, kwargs);
}


/* Function removed in the Python 3.13 API but kept in the stable ABI. */
PyAPI_FUNC(PyObject *)
PyCFunction_Call(PyObject *callable, PyObject *args, PyObject *kwargs)
{
    return PyObject_Call(callable, args, kwargs);
}


PyObject *
PyObject_CallOneArg(PyObject *func, PyObject *arg)
{
    EVAL_CALL_STAT_INC_IF_FUNCTION(EVAL_CALL_API, func);
    assert(arg != NULL);
    PyObject *_args[2];
    PyObject **args = _args + 1;  // For PY_VECTORCALL_ARGUMENTS_OFFSET
    args[0] = arg;
    PyThreadState *tstate = _PyThreadState_GET();
    size_t nargsf = 1 | PY_VECTORCALL_ARGUMENTS_OFFSET;
    return _PyObject_VectorcallTstate(tstate, func, args, nargsf, NULL);
}


/* --- PyFunction call functions ---------------------------------- */

/* The object form of a value call (D8): the object vector becomes a
   call-scratch window with a reserved slot before it (an exact int or float
   inline, every other object its borrowed word: no box), call runs on the
   window with the offset flag, and an inline result is boxed on the way out
   (kind THUNK). callee is the first argument of call. Core code never uses
   this; the object call API and extensions do. */
static inline Py_ALWAYS_INLINE PyObject *
call_with_window(PyThreadState *tstate, _Py_vectorcallvaluefunc call,
                 PyObject *callee, PyObject *const *args, size_t nargsf,
                 PyObject *kwnames)
{
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    Py_ssize_t total = nargs + (kwnames == NULL ? 0 : PyTuple_GET_SIZE(kwnames));
    PyValue small[_PY_FASTCALL_SMALL_STACK + 1];
    PyValue *buf = small;
    if (total + 1 > (Py_ssize_t)Py_ARRAY_LENGTH(small)) {
        if ((size_t)total > PY_SSIZE_T_MAX / sizeof(PyValue) - 1) {
            _PyErr_NoMemory(tstate);
            return NULL;
        }
        buf = PyMem_Malloc(((size_t)total + 1) * sizeof(PyValue));
        if (buf == NULL) {
            _PyErr_NoMemory(tstate);
            return NULL;
        }
    }
    buf[0] = PyValue_NULL;
    _PyValue_WindowFromObjects(buf + 1, args, total);
    PyValue res = call(tstate, callee, buf + 1,
                       nargs | PY_VECTORCALL_ARGUMENTS_OFFSET, kwnames);
    _PyValue_ASSERT_RESULT(tstate, res);
    if (buf != small) {
        PyMem_Free(buf);
    }
    return _PyValue_THUNK_EXIT(res, BOX_SITE_CALL);
}

#ifdef Py_DEBUG
void
_PyValue_CheckInstanceInvariant(PyObject *callable)
{
    if (!PyFunction_Check(callable)) {
        return;
    }
    PyFunctionObject *func = (PyFunctionObject *)callable;
    assert((func->vectorcall == _PyFunction_Vectorcall)
           == (func->func_value_vectorcall != NULL));
}
#endif

/* The object vectorcall of a core callable with a value vectorcall; a Python
   function has its own (Python/ceval.c). */
Py_VALUE_ENTRY PyObject *
_PyValue_VectorcallThunk(PyObject *callable, PyObject *const *args,
                         size_t nargsf, PyObject *kwnames)
{
    PyTypeObject *tp = Py_TYPE(callable);
    _PyValue_ASSERT_INSTANCE(callable);
    assert(tp->tp_value_vectorcall_offset != 0);
    _Py_vectorcallvaluefunc f;
    memcpy(&f, (char *)callable + tp->tp_value_vectorcall_offset, sizeof(f));
    assert(f != NULL);
    return call_with_window(_PyThreadState_GET(), f, callable, args, nargsf,
                            kwnames);
}

/* --- More complex call functions -------------------------------- */

/* External interface to call any callable object.
   The args must be a tuple or NULL.  The kwargs must be a dict or NULL.
   Function removed in Python 3.13 API but kept in the stable ABI. */
PyAPI_FUNC(PyObject*)
PyEval_CallObjectWithKeywords(PyObject *callable,
                              PyObject *args, PyObject *kwargs)
{
    PyThreadState *tstate = _PyThreadState_GET();
#ifdef Py_DEBUG
    /* PyEval_CallObjectWithKeywords() must not be called with an exception
       set. It raises a new exception if parameters are invalid or if
       PyTuple_New() fails, and so the original exception is lost. */
    assert(!_PyErr_Occurred(tstate));
#endif

    if (args != NULL && !PyTuple_Check(args)) {
        _PyErr_SetString(tstate, PyExc_TypeError,
                         "argument list must be a tuple");
        return NULL;
    }

    if (kwargs != NULL && !PyDict_Check(kwargs)) {
        _PyErr_SetString(tstate, PyExc_TypeError,
                         "keyword list must be a dictionary");
        return NULL;
    }

    if (args == NULL) {
        return _PyObject_VectorcallDictTstate(tstate, callable,
                                              NULL, 0, kwargs);
    }
    else {
        return _PyObject_Call(tstate, callable, args, kwargs);
    }
}


PyObject *
PyObject_CallObject(PyObject *callable, PyObject *args)
{
    PyThreadState *tstate = _PyThreadState_GET();
    assert(!_PyErr_Occurred(tstate));
    if (args == NULL) {
        return _PyObject_CallNoArgsTstate(tstate, callable);
    }
    if (!PyTuple_Check(args)) {
        _PyErr_SetString(tstate, PyExc_TypeError,
                         "argument list must be a tuple");
        return NULL;
    }
    return _PyObject_Call(tstate, callable, args, NULL);
}


/* Call callable(obj, *args, **kwargs). */
Py_VALUE_ENTRY PyObject *
_PyObject_Call_Prepend(PyThreadState *tstate, PyObject *callable,
                       PyObject *obj, PyObject *args, PyObject *kwargs)
{
    assert(PyTuple_Check(args));
    /* A call-scratch window of obj and the tuple's words, with a reserved
       slot before it (D11: no box on entry). */
    Py_ssize_t count = PyTuple_GET_SIZE(args);
    PyValue small[_PY_FASTCALL_SMALL_STACK + 1];
    PyValue *buf = small;
    if ((size_t)count > PY_SSIZE_T_MAX / sizeof(PyValue) - 2) {
        _PyErr_NoMemory(tstate);
        return NULL;
    }
    if (count + 2 > (Py_ssize_t)Py_ARRAY_LENGTH(small)) {
        buf = PyMem_Malloc(((size_t)count + 2) * sizeof(PyValue));
        if (buf == NULL) {
            _PyErr_NoMemory(tstate);
            return NULL;
        }
    }
    buf[0] = PyValue_NULL;
    PyValue *window = buf + 1;
    _PyValue_WindowPut(&window[0], PyValue_FromObjectBorrow(obj));
    _PyValue_WindowCopy(window + 1, _PyTuple_ITEMS(args), count);
    PyValueBorrow c = PyValue_FromObjectBorrow(callable);
    PyValue res;
    if (kwargs == NULL || PyDict_GET_SIZE(kwargs) == 0) {
        res = _PyValue_VectorcallTstate(
            tstate, c, window, (count + 1) | PY_VECTORCALL_ARGUMENTS_OFFSET,
            NULL);
    }
    else {
        PyTypeObject *tp = Py_TYPE(callable);
        int has_vc = (PyVectorcall_Function(callable) != NULL);
        if (!has_vc &&
            (tp->tp_flags & Py_TPFLAGS_HAVE_VECTORCALL) &&
            tp->tp_value_vectorcall_offset != 0)
        {
            _Py_vectorcallvaluefunc vf = NULL;
            _PyValue_ASSERT_INSTANCE(callable);
            memcpy(&vf, (char *)callable + tp->tp_value_vectorcall_offset,
                   sizeof(vf));
            has_vc = (vf != NULL);
        }
        if (!has_vc) {
            /* Match _PyObject_VectorcallDictTstate: non-vectorcall callables
             * route directly to tp_call with the original kwargs dict without
             * unpacking non-str keys. */
            PyObject *argstuple = _PyTuple_FromValueArray(window, count + 1);
            if (buf != small) {
                PyMem_Free(buf);
            }
            if (argstuple == NULL) {
                return NULL;
            }
            PyObject *obj_res = _PyObject_Call(tstate, callable, argstuple,
                                               kwargs);
            Py_DECREF(argstuple);
            return obj_res;
        }
        PyObject *kwnames;
        PyValue *kwwindow = _PyValue_StackUnpackDict(tstate, window, count + 1,
                                                     kwargs, &kwnames);
        if (kwwindow == NULL) {
            res = PyValue_NULL;
        }
        else {
            res = _PyValue_VectorcallTstate(
                tstate, c, kwwindow,
                (count + 1) | PY_VECTORCALL_ARGUMENTS_OFFSET, kwnames);
            _PyValue_StackUnpackDict_Free(kwwindow, count + 1, kwnames);
        }
    }
    if (buf != small) {
        PyMem_Free(buf);
    }
    return _PyValue_THUNK_EXIT(res, BOX_SITE_CALL);
}


/* --- Call with a format string ---------------------------------- */

static PyObject *
_PyObject_CallFunctionVa(PyThreadState *tstate, PyObject *callable,
                         const char *format, va_list va)
{
    if (callable == NULL) {
        return null_error(tstate);
    }
    if (format == NULL || *format == '\0') {
        return _PyObject_CallNoArgsTstate(tstate, callable);
    }
    PyObject *small_stack[_PY_FASTCALL_SMALL_STACK];
    Py_ssize_t nargs = 0;
    PyObject **stack = _Py_VaBuildStack(small_stack, Py_ARRAY_LENGTH(small_stack),
                                       format, va, &nargs);
    _PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
    PyObject *result = NULL;
    if (stack == NULL) {
        goto done;
    }
    EVAL_CALL_STAT_INC_IF_FUNCTION(EVAL_CALL_API, callable);
    if (nargs == 1 && PyTuple_Check(stack[0])) {
        Py_ssize_t count = PyTuple_GET_SIZE(stack[0]);
        PyObject *const *args = _PyBorrow_TupleItemsFor(
            stack[0], count, _PyBox_CALL_ADAPTER(callable));
        if (args == NULL) {
            goto done;
        }
        result = _PyObject_VectorcallTstate(tstate, callable, args, count, NULL);
    }
    else {
        result = _PyObject_VectorcallTstate(tstate, callable, stack, nargs, NULL);
    }
done:
    _PyBorrowScope_Exit(tstate, mark);
    if (stack != NULL) {
        for (Py_ssize_t i = 0; i < nargs; i++) {
            Py_CLEAR(stack[i]);
        }
        if (stack != small_stack) {
            PyMem_Free(stack);
        }
    }
    return result;
}


PyObject *
PyObject_CallFunction(PyObject *callable, const char *format, ...)
{
    va_list va;
    PyObject *result;
    PyThreadState *tstate = _PyThreadState_GET();

    va_start(va, format);
    result = _PyObject_CallFunctionVa(tstate, callable, format, va);
    va_end(va);

    return result;
}


/* PyEval_CallFunction is exact copy of PyObject_CallFunction.
   Function removed in Python 3.13 API but kept in the stable ABI. */
PyAPI_FUNC(PyObject*)
PyEval_CallFunction(PyObject *callable, const char *format, ...)
{
    va_list va;
    PyObject *result;
    PyThreadState *tstate = _PyThreadState_GET();

    va_start(va, format);
    result = _PyObject_CallFunctionVa(tstate, callable, format, va);
    va_end(va);

    return result;
}


/* _PyObject_CallFunction_SizeT is exact copy of PyObject_CallFunction.
 * This function must be kept because it is part of the stable ABI.
 */
PyAPI_FUNC(PyObject *)  /* abi_only */
_PyObject_CallFunction_SizeT(PyObject *callable, const char *format, ...)
{
    PyThreadState *tstate = _PyThreadState_GET();

    va_list va;
    va_start(va, format);
    PyObject *result = _PyObject_CallFunctionVa(tstate, callable, format, va);
    va_end(va);

    return result;
}


static PyObject *
callmethod(PyThreadState *tstate, PyObject *obj, PyObject *name,
           const char *format, va_list va)
{
    PyObject *boxes[4];
    _PyValueTemps temps = {boxes, 0, 4};
    _PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
    PyObject *small_stack[_PY_FASTCALL_SMALL_STACK];
    PyObject **built = NULL;
    Py_ssize_t nargs = 0;
    PyObject *result = NULL;
    _PyCValue self, method;
    _PyThreadState_PushCValue(tstate, &self);
    _PyThreadState_PushCValue(tstate, &method);
    _PyStatusValue found = _PyValue_GetMethod(PyValue_FromObjectBorrow(obj), name);
    if (found.status < 0) {
        goto done;
    }
    method.ref = found.value;
    if (found.status == 1) {
        self.ref = PyValue_DUP(PyValue_FromObjectBorrow(obj));
    }
    PyObject *callable = _PyValueTemps_ObjectAt(&temps, method.ref, BOX_SITE_CALL);
    if (callable == NULL) {
        goto done;
    }
    PyObject *receiver = NULL;
    if (!PyValue_IsNull(self.ref)) {
        receiver = _PyValueTemps_ObjectAt(&temps, self.ref, BOX_SITE_CALL);
        if (receiver == NULL) {
            goto done;
        }
    }
    if (!PyCallable_Check(callable)) {
        _PyErr_Format(tstate, PyExc_TypeError,
                      "attribute of type '%.200s' is not callable", Py_TYPE(callable)->tp_name);
        goto done;
    }
    if (format != NULL && *format != '\0') {
        built = _Py_VaBuildStack(small_stack, Py_ARRAY_LENGTH(small_stack), format, va, &nargs);
        if (built == NULL) {
            goto done;
        }
    }
    PyObject *const *args = built;
    Py_ssize_t count = nargs;
    if (nargs == 1 && PyTuple_Check(built[0])) {
        count = PyTuple_GET_SIZE(built[0]);
        args = _PyBorrow_TupleItemsFor(built[0], count,
                                       _PyBox_CALL_ADAPTER(callable));
        if (args == NULL) {
            goto done;
        }
    }
    if (receiver != NULL) {
        result = _PyObject_VectorcallPrepend(tstate, callable, receiver, args, count, NULL);
    }
    else {
        result = _PyObject_VectorcallTstate(tstate, callable, args, count, NULL);
    }
done:
    _PyBorrowScope_Exit(tstate, mark);
    if (built != NULL) {
        for (Py_ssize_t i = 0; i < nargs; i++) {
            Py_CLEAR(built[i]);
        }
        if (built != small_stack) {
            PyMem_Free(built);
        }
    }
    _PyThreadState_PopCValue(tstate, &method);
    _PyThreadState_PopCValue(tstate, &self);
    _PyValueTemps_Close(&temps);
    return result;
}

PyObject *
PyObject_CallMethod(PyObject *obj, const char *name, const char *format, ...)
{
    PyThreadState *tstate = _PyThreadState_GET();

    if (obj == NULL || name == NULL) {
        return null_error(tstate);
    }

    PyObject *name_obj = PyUnicode_FromString(name);
    if (name_obj == NULL) {
        return NULL;
    }

    va_list va;
    va_start(va, format);
    PyObject *retval = callmethod(tstate, obj, name_obj, format, va);
    va_end(va);

    Py_DECREF(name_obj);
    return retval;
}


/* PyEval_CallMethod is exact copy of PyObject_CallMethod.
   Function removed in Python 3.13 API but kept in the stable ABI. */
PyAPI_FUNC(PyObject*)
PyEval_CallMethod(PyObject *obj, const char *name, const char *format, ...)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (obj == NULL || name == NULL) {
        return null_error(tstate);
    }

    PyObject *name_obj = PyUnicode_FromString(name);
    if (name_obj == NULL) {
        return NULL;
    }

    va_list va;
    va_start(va, format);
    PyObject *retval = callmethod(tstate, obj, name_obj, format, va);
    va_end(va);

    Py_DECREF(name_obj);
    return retval;
}


PyObject *
_PyObject_CallMethod(PyObject *obj, PyObject *name,
                     const char *format, ...)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (obj == NULL || name == NULL) {
        return null_error(tstate);
    }

    va_list va;
    va_start(va, format);
    PyObject *retval = callmethod(tstate, obj, name, format, va);
    va_end(va);

    return retval;
}


PyObject *
_PyObject_CallMethodId(PyObject *obj, _Py_Identifier *name,
                       const char *format, ...)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (obj == NULL || name == NULL) {
        return null_error(tstate);
    }

_Py_COMP_DIAG_PUSH
_Py_COMP_DIAG_IGNORE_DEPR_DECLS
    PyObject *name_obj = _PyUnicode_FromId(name); /* borrowed */
_Py_COMP_DIAG_POP
    if (name_obj == NULL) {
        return NULL;
    }

    va_list va;
    va_start(va, format);
    PyObject *retval = callmethod(tstate, obj, name_obj, format, va);
    va_end(va);

    return retval;
}


// _PyObject_CallMethod_SizeT is exact copy of PyObject_CallMethod.
// This function must be kept because it is part of the stable ABI.
PyAPI_FUNC(PyObject *)  /* abi_only */
_PyObject_CallMethod_SizeT(PyObject *obj, const char *name,
                           const char *format, ...)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (obj == NULL || name == NULL) {
        return null_error(tstate);
    }

    PyObject *name_obj = PyUnicode_FromString(name);
    if (name_obj == NULL) {
        return NULL;
    }

    va_list va;
    va_start(va, format);
    PyObject *retval = callmethod(tstate, obj, name_obj, format, va);
    va_end(va);

    Py_DECREF(name_obj);
    return retval;
}


/* --- Call with "..." arguments ---------------------------------- */

static PyObject *
object_vacall(PyThreadState *tstate, PyObject *base,
              PyObject *callable, va_list vargs)
{
    PyObject *small_stack[_PY_FASTCALL_SMALL_STACK];
    PyObject **stack;
    Py_ssize_t nargs;
    PyObject *result;
    Py_ssize_t i;
    va_list countva;

    if (callable == NULL) {
        return null_error(tstate);
    }

    /* Count the number of arguments */
    va_copy(countva, vargs);
    nargs = base ? 1 : 0;
    while (1) {
        PyObject *arg = va_arg(countva, PyObject *);
        if (arg == NULL) {
            break;
        }
        nargs++;
    }
    va_end(countva);

    /* Copy arguments */
    if (nargs <= (Py_ssize_t)Py_ARRAY_LENGTH(small_stack)) {
        stack = small_stack;
    }
    else {
        stack = PyMem_Malloc(nargs * sizeof(stack[0]));
        if (stack == NULL) {
            PyErr_NoMemory();
            return NULL;
        }
    }

    i = 0;
    if (base) {
        stack[i++] = base;
    }

    for (; i < nargs; ++i) {
        stack[i] = va_arg(vargs, PyObject *);
    }

#ifdef Py_STATS
    if (PyFunction_Check(callable)) {
        EVAL_CALL_STAT_INC(EVAL_CALL_API);
    }
#endif
    /* Call the function */
    result = _PyObject_VectorcallTstate(tstate, callable, stack, nargs, NULL);

    if (stack != small_stack) {
        PyMem_Free(stack);
    }
    return result;
}

PyObject *
_PyObject_VectorcallPrepend(PyThreadState *tstate, PyObject *callable,
                            PyObject *arg, PyObject *const *args,
                            size_t nargsf, PyObject *kwnames)
{
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    assert(nargs == 0 || args[nargs-1]);

    PyObject *result;
    if (nargsf & PY_VECTORCALL_ARGUMENTS_OFFSET) {
        /* PY_VECTORCALL_ARGUMENTS_OFFSET is set, so we are allowed to mutate the vector */
        PyObject **newargs = (PyObject**)args - 1;
        nargs += 1;
        PyObject *tmp = newargs[0];
        newargs[0] = arg;
        assert(newargs[nargs-1]);
        result = _PyObject_VectorcallTstate(tstate, callable, newargs,
                                            nargs, kwnames);
        newargs[0] = tmp;
    }
    else {
        Py_ssize_t nkwargs = (kwnames == NULL) ? 0 : PyTuple_GET_SIZE(kwnames);
        Py_ssize_t totalargs = nargs + nkwargs;
        if (totalargs == 0) {
            return _PyObject_VectorcallTstate(tstate, callable, &arg, 1, NULL);
        }

        PyObject *newargs_stack[_PY_FASTCALL_SMALL_STACK];
        PyObject **newargs;
        if (totalargs <= (Py_ssize_t)Py_ARRAY_LENGTH(newargs_stack) - 1) {
            newargs = newargs_stack;
        }
        else {
            newargs = PyMem_Malloc((totalargs+1) * sizeof(PyObject *));
            if (newargs == NULL) {
                _PyErr_NoMemory(tstate);
                return NULL;
            }
        }
        /* use borrowed references */
        newargs[0] = arg;
        /* bpo-37138: since totalargs > 0, it's impossible that args is NULL.
         * We need this, since calling memcpy() with a NULL pointer is
         * undefined behaviour. */
        assert(args != NULL);
        memcpy(newargs + 1, args, totalargs * sizeof(PyObject *));
        result = _PyObject_VectorcallTstate(tstate, callable,
                                            newargs, nargs+1, kwnames);
        if (newargs != newargs_stack) {
            PyMem_Free(newargs);
        }
    }
    return result;
}

/* The method call by name of the object API: the value form over a window of
   the objects. */
PyObject *
PyObject_VectorcallMethod(PyObject *name, PyObject *const *args,
                           size_t nargsf, PyObject *kwnames)
{
    assert(name != NULL && args != NULL && PyVectorcall_NARGS(nargsf) >= 1);
    return call_with_window(_PyThreadState_GET(), _PyValue_VectorcallMethod,
                            name, args, nargsf, kwnames);
}

/* The value form of PyObject_VectorcallMethod(): args is a window of words
   that the caller keeps, args[0] the receiver and the rest the arguments, so
   an inline operand reaches the method without a box. With the offset flag,
   args[-1] may be used for a bound callee. The result is owned. */
PyValue
_PyValue_VectorcallMethod(PyThreadState *tstate, PyObject *name,
                          const PyValue *args, size_t nargsf,
                          PyObject *kwnames)
{
    assert(name != NULL && args != NULL && PyVectorcall_NARGS(nargsf) >= 1);
    PyValue result = PyValue_NULL;
    _PyCValue method;
    _PyThreadState_PushCValue(tstate, &method);
    _PyStatusValue found = _PyValue_GetMethod(PyValue_Borrow(args[0]), name);
    if (found.status < 0) {
        goto done;
    }
    method.ref = found.value;
    if (PyValue_IsObject(method.ref)) {
        EVAL_CALL_STAT_INC_IF_FUNCTION(EVAL_CALL_METHOD,
                                       PyValue_AsKnownObjectBorrow(method.ref));
    }
    if (found.status == 1) {
        // An unbound method: the receiver is its first argument.
        result = _PyValue_VectorcallTstate(
            tstate, method.ref, args,
            nargsf & ~PY_VECTORCALL_ARGUMENTS_OFFSET, kwnames);
    }
    else {
        result = _PyValue_VectorcallTstate(tstate, method.ref, args + 1,
                                           nargsf - 1, kwnames);
    }
done:
    _PyThreadState_PopCValue(tstate, &method);
    return result;
}

PyValue
(_PyValue_CallMethodNoArgs)(PyValueBorrow self, PyObject *name)
{
    PyValue stack[1];
    _PyValue_WindowPut(&stack[0], self);
    return _PyValue_VectorcallMethod(_PyThreadState_GET(), name, stack, 1,
                                     NULL);
}

PyValue
(_PyValue_CallMethodOneArg)(PyValueBorrow self, PyObject *name,
                            PyValueBorrow arg)
{
    PyValue stack[2];
    _PyValue_WindowPut(&stack[0], self);
    _PyValue_WindowPut(&stack[1], arg);
    return _PyValue_VectorcallMethod(_PyThreadState_GET(), name, stack, 2,
                                     NULL);
}


PyObject *
PyObject_CallMethodObjArgs(PyObject *obj, PyObject *name, ...)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (obj == NULL || name == NULL) {
        return null_error(tstate);
    }
    PyObject *boxes[4];
    _PyValueTemps temps = {boxes, 0, 4};
    PyObject *result = NULL;
    _PyCValue self, method;
    _PyThreadState_PushCValue(tstate, &self);
    _PyThreadState_PushCValue(tstate, &method);
    _PyStatusValue found = _PyValue_GetMethod(PyValue_FromObjectBorrow(obj), name);
    if (found.status < 0) {
        goto done;
    }
    method.ref = found.value;
    if (found.status == 1) {
        self.ref = PyValue_DUP(PyValue_FromObjectBorrow(obj));
    }
    PyObject *callable = _PyValueTemps_ObjectAt(&temps, method.ref, BOX_SITE_CALL);
    if (callable == NULL) {
        goto done;
    }
    PyObject *receiver = NULL;
    if (!PyValue_IsNull(self.ref)) {
        receiver = _PyValueTemps_ObjectAt(&temps, self.ref, BOX_SITE_CALL);
        if (receiver == NULL) {
            goto done;
        }
    }
    va_list vargs;
    va_start(vargs, name);
    result = object_vacall(tstate, receiver, callable, vargs);
    va_end(vargs);
done:
    _PyThreadState_PopCValue(tstate, &method);
    _PyThreadState_PopCValue(tstate, &self);
    _PyValueTemps_Close(&temps);
    return result;
}


PyObject *
PyObject_CallFunctionObjArgs(PyObject *callable, ...)
{
    PyThreadState *tstate = _PyThreadState_GET();
    va_list vargs;
    PyObject *result;

    va_start(vargs, callable);
    result = object_vacall(tstate, NULL, callable, vargs);
    va_end(vargs);

    return result;
}


/* --- PyStack functions ------------------------------------------ */

static inline bool
kwnames_all_exact_unicode(PyObject *kwnames, Py_ssize_t nkwargs)
{
    for (Py_ssize_t i = 0; i < nkwargs; i++) {
        PyValueBorrow k = PyTuple_GET_VALUE(kwnames, i);
        if (!PyValue_IsObject(k) ||
            !PyUnicode_CheckExact(PyValue_AsKnownObjectBorrow(k)))
        {
            return false;
        }
    }
    return true;
}

PyObject *
_PyStack_AsDict(PyObject *const *values, PyObject *kwnames)
{
    assert(kwnames != NULL);
    Py_ssize_t nkwargs = PyTuple_GET_SIZE(kwnames);
    PyObject *dict = kwnames_all_exact_unicode(kwnames, nkwargs)
        ? _PyDict_NewPresizedUnicode(nkwargs)
        : _PyDict_NewPresized(nkwargs);
    if (dict == NULL) {
        return NULL;
    }
    for (Py_ssize_t i = 0; i < nkwargs; i++) {
        if (_PyDict_SetValue((PyDictObject *)dict, PyTuple_GET_VALUE(kwnames, i), PyValue_FromObjectBorrow(values[i])) < 0) {
            Py_DECREF(dict);
            return NULL;
        }
    }
    return dict;
}


/* Convert (args, nargs, kwargs: dict) into a (stack, nargs, kwnames: tuple).

   Allocate a new argument vector and keyword names tuple. Return the argument
   vector; return NULL with exception set on error. Return the keyword names
   tuple in *p_kwnames.

   This also checks that all keyword names are strings. If not, a TypeError is
   raised.

   The newly allocated argument vector supports PY_VECTORCALL_ARGUMENTS_OFFSET.

   The positional arguments are borrowed references from the input array
   (which must be kept alive by the caller). The keyword argument values
   are new references.

   When done, you must call _PyStack_UnpackDict_Free(stack, nargs, kwnames) */
PyObject *const *
_PyStack_UnpackDict(PyThreadState *tstate,
                    PyObject *const *args, Py_ssize_t nargs,
                    PyObject *kwargs, PyObject **p_kwnames)
{
    assert(nargs >= 0 && kwargs != NULL && PyDict_Check(kwargs));
    *p_kwnames = NULL;
    PyObject *items = NULL;
    PyObject *kwnames = NULL;
    PyObject **stack = NULL;
    Py_ssize_t nkwargs = 0;
    items = PyDict_Items(kwargs);
    if (items == NULL) {
        goto error;
    }
    nkwargs = PyList_GET_SIZE(items);
    /* Snapshot shape is checked before allocating or boxing keyword values. */
    for (Py_ssize_t i = 0; i < nkwargs; i++) {
        PyObject *pair = PyValue_AsKnownObjectBorrow(PyList_GET_VALUE(items, i));
        PyValueBorrow key = PyTuple_GET_VALUE(pair, 0);
        if (!PyValue_IsObject(key) || !PyUnicode_Check(PyValue_AsKnownObjectBorrow(key))) {
            _PyErr_SetString(tstate, PyExc_TypeError, "keywords must be strings");
            goto error;
        }
    }
    Py_ssize_t maxnargs = PY_SSIZE_T_MAX / sizeof(*stack) - 1;
    if (nargs > maxnargs - nkwargs) {
        _PyErr_NoMemory(tstate);
        goto error;
    }
    stack = PyMem_Calloc(1 + nargs + nkwargs, sizeof(*stack));
    if (stack == NULL) {
        _PyErr_NoMemory(tstate);
        goto error;
    }
    stack++;
    for (Py_ssize_t i = 0; i < nargs; i++) {
        stack[i] = args[i];
    }
    kwnames = PyTuple_New(nkwargs);
    if (kwnames == NULL) {
        goto error;
    }
    for (Py_ssize_t i = 0; i < nkwargs; i++) {
        PyObject *pair = PyValue_AsKnownObjectBorrow(PyList_GET_VALUE(items, i));
        PyObject *key = PyValue_AsKnownObjectBorrow(PyTuple_GET_VALUE(pair, 0));
        PyTuple_SET_VALUE(kwnames, i, PyValue_DUP(PyValue_FromObjectBorrow(key)));
        // The callee is not known here: the function names itself.
        stack[nargs + i] = _PyValue_AsObjectFor(
            PyTuple_GET_VALUE(pair, 1),
            _PyBox_AT(BOX_SITE_CALL_ADAPTER, BOX_KIND_CALL_ADAPTER,
                      _Py_FUNC_ADDR(_PyStack_UnpackDict)));
        if (stack[nargs + i] == NULL) {
            goto error;
        }
    }
    Py_CLEAR(items);
    *p_kwnames = kwnames;
    return stack;
error:
    Py_CLEAR(items);
    if (stack != NULL) {
        for (Py_ssize_t i = 0; i < nkwargs; i++) {
            Py_CLEAR(stack[nargs + i]);
        }
        PyMem_Free(stack - 1);
    }
    Py_CLEAR(kwnames);
    return NULL;
}

void
_PyStack_UnpackDict_Free(PyObject *const *stack, Py_ssize_t nargs,
                         PyObject *kwnames)
{
    Py_ssize_t count = PyTuple_GET_SIZE(kwnames);
    PyObject **owned = (PyObject **)stack;
    for (Py_ssize_t i = 0; i < count; i++) {
        Py_CLEAR(owned[nargs + i]);
    }
    _PyStack_UnpackDict_FreeNoDecRef(stack, kwnames);
}

void
_PyStack_UnpackDict_FreeNoDecRef(PyObject *const *stack, PyObject *kwnames)
{
    PyMem_Free((PyObject **)stack - 1);
    Py_CLEAR(kwnames);
}

// Export for the stable ABI
#undef PyVectorcall_NARGS
Py_ssize_t
PyVectorcall_NARGS(size_t n)
{
    return _PyVectorcall_NARGS(n);
}


/* --- The value vectorcall (value-api-m3.md, step M3a) ------------ */

PyValue
(_PyValue_NotCallable)(PyThreadState *tstate, PyValueBorrow v)
{
    _PyErr_Format(tstate, PyExc_TypeError, "'%.200s' object is not callable",
                  PyValue_TYPE(v)->tp_name);
    return PyValue_NULL;
}

#define ADAPTER_SMALL_STACK 16

/* The object vector of an adapter call: each word of args as the object it
   holds, which the vector lends, or a box of the inline word (kind
   CALL_ADAPTER), which the vector owns.  Returns -1 with the exception set
   when a box fails, after releasing the boxes it made. */
static inline int
adapter_fill_vector(PyObject **vector, const PyValue *args, Py_ssize_t total,
                    PyObject *callable, int *boxed)
{
    for (Py_ssize_t i = 0; i < total; i++) {
        PyValue v = args[i];
        assert(PyValue_IsLanguageValue(v));
        _PyValue_RecheckHome(v);
        if (!PyValue_IsInline(v)) {
            vector[i] = PyValue_AsKnownObjectBorrow(v);
            continue;
        }
        PyObject *box = _PyValue_AsObjectFor(v, _PyBox_CALL_ADAPTER(callable));
        if (box == NULL) {
            while (--i >= 0) {
                if (PyValue_IsInline(args[i])) {
                    Py_DECREF(vector[i]);
                }
            }
            return -1;
        }
        vector[i] = box;
        *boxed = 1;
    }
    return 0;
}

/* The call of an adapter on its object vector, slots[1..total] (slots[0] is
   the vector's offset slot: the callee may use PY_VECTORCALL_ARGUMENTS_OFFSET).
   The vector is borrowed words, which the GC does not read (the frames own
   the objects), so it lives on the C stack, or on the heap beyond
   ADAPTER_SMALL_STACK words. */
static inline Py_ALWAYS_INLINE PyValue
adapter_call(PyThreadState *tstate, PyObject *callable, vectorcallfunc of,
             const PyValue *args, Py_ssize_t nargs, Py_ssize_t total,
             PyObject *kwnames, PyObject **slots)
{
    PyObject **vector = slots + 1;
    int boxed = 0;
    if (adapter_fill_vector(vector, args, total, callable, &boxed) < 0) {
        return PyValue_NULL;
    }
    slots[0] = NULL;
    int was_in_call;
    _PyBorrowMark mark = _PyBorrowCall_Enter(tstate, &was_in_call);
    /* Only slots[0..total] are written; the callee reads no further. GCC
       cannot see that and warns for the C-stack array of the small case. */
#if defined(__GNUC__) && !defined(__clang__)
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
    PyObject *res = of(callable, vector, nargs | PY_VECTORCALL_ARGUMENTS_OFFSET,
                       kwnames);
#if defined(__GNUC__) && !defined(__clang__)
#  pragma GCC diagnostic pop
#endif
    _PyBorrowCall_Exit(tstate, mark, was_in_call);
    if (boxed) {
        for (Py_ssize_t i = 0; i < total; i++) {
            if (PyValue_IsInline(PyValue_Borrow(args[i]))) {
                Py_DECREF(vector[i]);
            }
        }
    }
    res = _Py_CheckFunctionResult(tstate, callable, res, NULL);
    return _PyValue_FromObjectResult(res);
}

static Py_NO_INLINE PyValue
adapter_call_large(PyThreadState *tstate, PyObject *callable, vectorcallfunc of,
                   const PyValue *args, Py_ssize_t nargs, Py_ssize_t total,
                   PyObject *kwnames)
{
    PyObject **slots = PyMem_Malloc((size_t)(total + 1) * sizeof(PyObject *));
    if (slots == NULL) {
        PyErr_NoMemory();
        return PyValue_NULL;
    }
    PyValue res = adapter_call(tstate, callable, of, args, nargs, total,
                               kwnames, slots);
    PyMem_Free(slots);
    return res;
}

PyValue
_PyValue_CallAdapter(PyThreadState *tstate, PyObject *callable,
                     vectorcallfunc of, const PyValue *args, size_t nargsf,
                     PyObject *kwnames)
{
    if (Py_IS_TYPE(callable, &_PyWeakref_RefType) &&
        kwnames == NULL && PyVectorcall_NARGS(nargsf) == 0)
    {
        PyObject *obj = _PyWeakref_GET_REF(callable);
        return obj == NULL ? PyValue_None : PyValue_FromObjectSteal(obj);
    }
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    Py_ssize_t total = nargs + (kwnames == NULL ? 0 : PyTuple_GET_SIZE(kwnames));
    if (Py_UNLIKELY(total > ADAPTER_SMALL_STACK)) {
        return adapter_call_large(tstate, callable, of, args, nargs, total,
                                  kwnames);
    }
    PyObject *small[ADAPTER_SMALL_STACK + 1];
    return adapter_call(tstate, callable, of, args, nargs, total, kwnames,
                        small);
}

/* tp_call of callable with an argument tuple and a dict (or NULL), in a
   borrow scope, with upstream's release result check. The caller holds
   the recursion guard. */
static PyValue
value_tp_call(PyThreadState *tstate, PyObject *callable, ternaryfunc call,
              PyObject *argstuple, PyObject *kwdict)
{
    int was_in_call;
    _PyBorrowMark mark = _PyBorrowCall_Enter(tstate, &was_in_call);
    PyObject *res = _PyCFunctionWithKeywords_TrampolineCall(
        (PyCFunctionWithKeywords)call, callable, argstuple, kwdict);
    _PyBorrowCall_Exit(tstate, mark, was_in_call);
    res = _Py_CheckFunctionResult(tstate, callable, res, NULL);
    return _PyValue_FromObjectResult(res);
}

PyValue
_PyValue_TpCallAdapter(PyThreadState *tstate, PyObject *callable,
                       const PyValue *args, size_t nargsf, PyObject *kwnames)
{
    ternaryfunc call = Py_TYPE(callable)->tp_call;
    if (call == NULL) {
        object_is_not_callable(tstate, callable);
        return PyValue_NULL;
    }
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    /* Tuples store words: no box. */
    PyObject *argstuple = _PyTuple_FromValueArray(args, nargs);
    if (argstuple == NULL) {
        return PyValue_NULL;
    }
    PyObject *kwdict = NULL;
    if (kwnames != NULL && PyTuple_GET_SIZE(kwnames) != 0) {
        kwdict = _PyValue_StackAsDict(args + nargs, kwnames);
        if (kwdict == NULL) {
            Py_DECREF(argstuple);
            return PyValue_NULL;
        }
    }
    PyValue res = value_tp_call(tstate, callable, call, argstuple, kwdict);
    Py_XDECREF(kwdict);
    Py_DECREF(argstuple);
    return res;
}

PyValue
(_PyValue_VectorcallPrepend)(PyThreadState *tstate, PyValueBorrow callable,
                             PyValueBorrow self, const PyValue *args,
                             size_t nargsf, PyObject *kwnames)
{
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    PyValue res;
    if (nargsf & PY_VECTORCALL_ARGUMENTS_OFFSET) {
        /* args[-1] may be a frame slot, which the GC rechecks as a home:
           it receives an owner (D5) and gets its word back after. */
        PyValue *slot = (PyValue *)args - 1;
        PyValue saved = *slot;
        *slot = PyValue_DUP(self);
        res = _PyValue_VectorcallTstate(tstate, callable, slot, nargs + 1,
                                        kwnames);
        PyValue_CLOSE(*slot);
        *slot = saved;
        return res;
    }
    /* A call-scratch copy that no traversal reads, with a reserved slot
       before it so that a bound callee can prepend in place. */
    Py_ssize_t total = nargs + (kwnames == NULL ? 0 : PyTuple_GET_SIZE(kwnames));
    PyValue small[16];
    PyValue *buf = small;
    if (total + 2 > (Py_ssize_t)Py_ARRAY_LENGTH(small)) {
        if ((size_t)total > PY_SSIZE_T_MAX / sizeof(PyValue) - 2) {
            _PyErr_NoMemory(tstate);
            return PyValue_NULL;
        }
        buf = PyMem_Malloc(((size_t)total + 2) * sizeof(PyValue));
        if (buf == NULL) {
            _PyErr_NoMemory(tstate);
            return PyValue_NULL;
        }
    }
    buf[0] = PyValue_NULL;
    PyValue *window = buf + 1;
    _PyValue_WindowPut(&window[0], self);
    if (total != 0) {
        _PyValue_WindowCopy(window + 1, args, total);
    }
    res = _PyValue_VectorcallTstate(
        tstate, callable, window, (nargs + 1) | PY_VECTORCALL_ARGUMENTS_OFFSET,
        kwnames);
    if (buf != small) {
        PyMem_Free(buf);
    }
    return res;
}

/* Whether the dispatcher would select an instance vectorcall entry. */
static inline int
value_call_has_vectorcall(PyObject *callable)
{
    PyTypeObject *tp = Py_TYPE(callable);
    if (tp->tp_flags & Py_TPFLAGS_HAVE_VECTORCALL) {
        _Py_vectorcallvaluefunc f = NULL;
        if (tp->tp_value_vectorcall_offset != 0) {
            memcpy(&f, (char *)callable + tp->tp_value_vectorcall_offset,
                   sizeof(f));
        }
        vectorcallfunc of;
        memcpy(&of, (char *)callable + tp->tp_vectorcall_offset, sizeof(of));
        if (f != NULL || of != NULL) {
            return 1;
        }
    }
    return 0;
}

static inline int
value_call_is_tp_call(PyObject *callable)
{
    return !value_call_has_vectorcall(callable) &&
           _PyType_VALUE_SLOT(Py_TYPE(callable), call) == NULL;
}

static int
kwargs_have_non_unicode_key(PyObject *kwargs)
{
    Py_ssize_t pos = 0;
    PyValueBorrow key, value;
    while (_PyDict_NextBorrowed(kwargs, &pos, &key, &value)) {
        if (!PyValue_IsObject(key) ||
            !PyUnicode_Check(PyValue_AsKnownObjectBorrow(key))) {
            return 1;
        }
    }
    return 0;
}

PyValue
(_PyValue_Call)(PyThreadState *tstate, PyValueBorrow callable,
                PyObject *args, PyObject *kwargs)
{
    assert(PyTuple_Check(args));
    assert(kwargs == NULL || PyDict_Check(kwargs));
    if (!PyValue_IsObject(callable)) {
        return _PyValue_NotCallable(tstate, callable);
    }
    if (PyValue_IsObject(callable)) {
        PyObject *c = PyValue_AsKnownObjectBorrow(callable);
        if (value_call_is_tp_call(c)) {
            /* Nothing to convert: tp_call gets the original tuple and
               dict, under upstream's guard. */
            ternaryfunc call = Py_TYPE(c)->tp_call;
            if (call == NULL) {
                object_is_not_callable(tstate, c);
                return PyValue_NULL;
            }
            if (_Py_EnterRecursiveCallTstate(tstate,
                                             " while calling a Python object")) {
                return PyValue_NULL;
            }
            PyValue res = value_tp_call(tstate, c, call, args, kwargs);
            _Py_LeaveRecursiveCallTstate(tstate);
            return res;
        }
        if (kwargs != NULL && PyDict_GET_SIZE(kwargs) != 0 &&
            !value_call_has_vectorcall(c) &&
            (_PyType_IsGenericCallPair(Py_TYPE(c)) ||
             Py_TYPE(c)->tp_call != _PyValue_TpCallThunk) &&
            kwargs_have_non_unicode_key(kwargs)) {
            if (_Py_EnterRecursiveCallTstate(tstate,
                                             " while calling a Python object")) {
                return PyValue_NULL;
            }
            PyValue res = value_tp_call(tstate, c, Py_TYPE(c)->tp_call,
                                        args, kwargs);
            _Py_LeaveRecursiveCallTstate(tstate);
            return res;
        }
        if (kwargs != NULL && PyDict_GET_SIZE(kwargs) != 0) {
            if (c == (PyObject *)&PyDict_Type &&
                PyTuple_CheckExact(args) &&
                PyDict_CheckExact(kwargs))
            {
                PyValue result = PyValue_NULL;
                if (_PyDict_CallEx(tstate, args, kwargs, &result)) {
                    return result;
                }
            }
            if ((PyFunction_Check(c) || PyMethod_Check(c)) &&
                PyDict_CheckExact(kwargs))
            {
                PyValue result = PyValue_NULL;
                if (_PyEval_CallFunctionEx(tstate, c, args, kwargs, &result)) {
                    return result;
                }
            }
            PyValue result = PyValue_NULL;
            if (_PyType_CallWithOriginalDict(tstate, c, args, kwargs,
                                             &result)) {
                return result;
            }
        }
    }
    /* The tuple's words are the window: no box, no copy. */
    Py_ssize_t nargs = PyTuple_GET_SIZE(args);
    if (kwargs == NULL || PyDict_GET_SIZE(kwargs) == 0) {
        return _PyValue_VectorcallTstate(tstate, callable, _PyTuple_ITEMS(args),
                                         nargs, NULL);
    }
    PyObject *kwnames;
    Py_ssize_t nkwargs = PyDict_GET_SIZE(kwargs);
    if (nargs + nkwargs <= 15) {
        PyValue small[16];
        small[0] = PyValue_NULL;
        PyValue *window = small + 1;
        if (nargs != 0) {
            _PyValue_WindowCopy(window, _PyTuple_ITEMS(args), nargs);
        }
        Py_ssize_t n = _PyValue_WindowFromDictValues(window + nargs, 15 - nargs,
                                                     kwargs, &kwnames);
        if (n == -1) {
            return PyValue_NULL;
        }
        if (n >= 0) {
            PyValue res = _PyValue_VectorcallTstate(
                tstate, callable, window, nargs | PY_VECTORCALL_ARGUMENTS_OFFSET,
                n != 0 ? kwnames : NULL);
            for (Py_ssize_t i = 0; i < n; i++) {
                PyValue_CLOSE(window[nargs + i]);
            }
            Py_DECREF(kwnames);
            return res;
        }
    }
    PyValue *window = _PyValue_StackUnpackDict(tstate, _PyTuple_ITEMS(args),
                                               nargs, kwargs, &kwnames);
    if (window == NULL) {
        return PyValue_NULL;
    }
    PyValue res = _PyValue_VectorcallTstate(
        tstate, callable, window, nargs | PY_VECTORCALL_ARGUMENTS_OFFSET,
        kwnames);
    _PyValue_StackUnpackDict_Free(window, nargs, kwnames);
    return res;
}

PyValue
(_PyValue_CallNoArgs)(PyThreadState *tstate, PyValueBorrow callable)
{
    PyValue buf[1] = {PyValue_NULL};
    return _PyValue_VectorcallTstate(tstate, callable, buf + 1,
                                     PY_VECTORCALL_ARGUMENTS_OFFSET, NULL);
}

PyValue
(_PyValue_CallOneArg)(PyThreadState *tstate, PyValueBorrow callable,
                      PyValueBorrow arg)
{
    PyValue buf[2] = {PyValue_NULL, PyValue_NULL};
    _PyValue_WindowPut(&buf[1], arg);
    return _PyValue_VectorcallTstate(tstate, callable, buf + 1,
                                     1 | PY_VECTORCALL_ARGUMENTS_OFFSET, NULL);
}

PyValue *
_PyValue_StackUnpackDict(PyThreadState *tstate, const PyValue *args,
                         Py_ssize_t nargs, PyObject *kwargs,
                         PyObject **p_kwnames)
{
    assert(nargs >= 0 && kwargs != NULL && PyDict_Check(kwargs));
    *p_kwnames = NULL;
    for (;;) {
        Py_ssize_t nkwargs = PyDict_GET_SIZE(kwargs);
        if ((size_t)nargs > PY_SSIZE_T_MAX / sizeof(PyValue) - 1 - (size_t)nkwargs) {
            _PyErr_NoMemory(tstate);
            return NULL;
        }
        PyValue *buf = PyMem_Malloc((1 + (size_t)nargs + (size_t)nkwargs)
                                    * sizeof(PyValue));
        if (buf == NULL) {
            _PyErr_NoMemory(tstate);
            return NULL;
        }
        buf[0] = PyValue_NULL;
        PyValue *window = buf + 1;
        if (nargs != 0) {
            _PyValue_WindowCopy(window, args, nargs);
        }
        /* The dict's values are owners: the callee may mutate a dict that
           other code shares. */
        Py_ssize_t n = _PyValue_WindowFromDictValues(window + nargs, nkwargs,
                                                     kwargs, p_kwnames);
        if (n == -1) {
            PyMem_Free(buf);
            return NULL;
        }
        if (n == -2) {
            PyMem_Free(buf);
            continue;
        }
        return window;
    }
}

PyValue *
_PyValue_StackUnpackDictAllowNonStr(PyThreadState *tstate, const PyValue *args,
                                    Py_ssize_t nargs, PyObject *kwargs,
                                    PyObject **p_kwnames)
{
    assert(nargs >= 0 && kwargs != NULL && PyDict_Check(kwargs));
    *p_kwnames = NULL;
    for (;;) {
        Py_ssize_t nkwargs = PyDict_GET_SIZE(kwargs);
        if ((size_t)nargs > PY_SSIZE_T_MAX / sizeof(PyValue) - 1 - (size_t)nkwargs) {
            _PyErr_NoMemory(tstate);
            return NULL;
        }
        PyValue *buf = PyMem_Malloc((1 + (size_t)nargs + (size_t)nkwargs)
                                    * sizeof(PyValue));
        if (buf == NULL) {
            _PyErr_NoMemory(tstate);
            return NULL;
        }
        PyObject *kwnames = PyTuple_New(nkwargs);
        if (kwnames == NULL) {
            PyMem_Free(buf);
            return NULL;
        }
        /* Revalidate size after allocation: GC or custom allocator hooks
           could mutate kwargs during PyTuple_New(). */
        if (Py_UNLIKELY(PyDict_GET_SIZE(kwargs) != nkwargs)) {
            Py_DECREF(kwnames);
            PyMem_Free(buf);
            continue;
        }
        buf[0] = PyValue_NULL;
        PyValue *window = buf + 1;
        if (nargs != 0) {
            _PyValue_WindowCopy(window, args, nargs);
        }
        Py_ssize_t pos = 0;
        Py_ssize_t i = 0;
        int status;
        PyValue key, val;
        Py_BEGIN_CRITICAL_SECTION(kwargs);
        while ((status = PyDict_NextValue(kwargs, &pos, &key, &val)) > 0) {
            if (Py_UNLIKELY(i >= nkwargs)) {
                PyValue_CLOSE(key);
                PyValue_CLOSE(val);
                status = -2;
                break;
            }
            PyTuple_SET_VALUE(kwnames, i, key);
            window[nargs + i] = val;
            i++;
        }
        Py_END_CRITICAL_SECTION();
        if (status < 0 || Py_UNLIKELY(i != nkwargs)) {
            for (Py_ssize_t j = 0; j < i; j++) {
                PyValue_CLOSE(window[nargs + j]);
            }
            Py_DECREF(kwnames);
            PyMem_Free(buf);
            if (status == -2 || (status == 0 && i != nkwargs)) {
                continue;
            }
            return NULL;
        }
        *p_kwnames = kwnames;
        return window;
    }
}

void
_PyValue_StackUnpackDict_Free(PyValue *window, Py_ssize_t nargs,
                              PyObject *kwnames)
{
    Py_ssize_t nkwargs = PyTuple_GET_SIZE(kwnames);
    for (Py_ssize_t i = 0; i < nkwargs; i++) {
        PyValue_CLOSE(window[nargs + i]);
    }
    PyMem_Free(window - 1);
    Py_DECREF(kwnames);
}

PyObject *
_PyValue_StackAsDict(const PyValue *values, PyObject *kwnames)
{
    assert(kwnames != NULL);
    Py_ssize_t nkwargs = PyTuple_GET_SIZE(kwnames);
    PyObject *dict = kwnames_all_exact_unicode(kwnames, nkwargs)
        ? _PyDict_NewPresizedUnicode(nkwargs)
        : _PyDict_NewPresized(nkwargs);
    if (dict == NULL) {
        return NULL;
    }
    for (Py_ssize_t i = 0; i < nkwargs; i++) {
        if (_PyDict_SetValue_Take2((PyDictObject *)dict,
                                   PyValue_DUP(PyTuple_GET_VALUE(kwnames, i)),
                                   PyValue_DUP(values[i])) < 0)
        {
            Py_DECREF(dict);
            return NULL;
        }
    }
    return dict;
}

PyValue
_PyValue_InstanceVectorcall(PyThreadState *tstate, PyObject *callable,
                            const PyValue *args, size_t nargsf,
                            PyObject *kwnames)
{
    PyTypeObject *tp = Py_TYPE(callable);
    if (tp == &_PyWeakref_RefType &&
        kwnames == NULL && PyVectorcall_NARGS(nargsf) == 0)
    {
        PyObject *obj = _PyWeakref_GET_REF(callable);
        return obj == NULL ? PyValue_None : PyValue_FromObjectSteal(obj);
    }
    if (tp->tp_value_vectorcall_offset != 0) {
        _Py_vectorcallvaluefunc f;
        memcpy(&f, (char *)callable + tp->tp_value_vectorcall_offset,
               sizeof(f));
        if (f != NULL) {
            PyValue res = f(tstate, callable, args, nargsf, kwnames);
            _PyValue_ASSERT_RESULT(tstate, res);
            return res;
        }
    }
    vectorcallfunc of = NULL;
    if (tp->tp_vectorcall_offset > 0) {
        memcpy(&of, (char *)callable + tp->tp_vectorcall_offset, sizeof(of));
    }
    if (of == NULL) {
        _PyErr_Format(tstate, PyExc_TypeError,
                      "'%.200s' object does not support vectorcall",
                      tp->tp_name);
        return PyValue_NULL;
    }
    return _PyValue_CallAdapter(tstate, callable, of, args, nargsf, kwnames);
}

Py_VALUE_ENTRY PyObject *
_PyValue_TpCallThunk(PyObject *callable, PyObject *args, PyObject *kwargs)
{
    PyThreadState *tstate = _PyThreadState_GET();
    _Py_vectorcallvaluefunc f = _PyType_VALUE_SLOT(Py_TYPE(callable), call);
    assert(f != NULL);
    assert(PyTuple_Check(args));
    Py_ssize_t nargs = PyTuple_GET_SIZE(args);
    PyValue res;
    if (kwargs == NULL || PyDict_GET_SIZE(kwargs) == 0) {
        res = f(tstate, callable, _PyTuple_ITEMS(args), nargs, NULL);
    }
    else {
        PyObject *kwnames;
        PyValue *window = _PyValue_StackUnpackDict(
            tstate, _PyTuple_ITEMS(args), nargs, kwargs, &kwnames);
        if (window == NULL) {
            return NULL;
        }
        res = f(tstate, callable, window,
                nargs | PY_VECTORCALL_ARGUMENTS_OFFSET, kwnames);
        _PyValue_StackUnpackDict_Free(window, nargs, kwnames);
    }
    _PyValue_ASSERT_RESULT(tstate, res);
    return _PyValue_THUNK_EXIT(res, BOX_SITE_CALL);
}

#ifdef Py_STATS
/* The owner of a call adapter's boxes (pyjit/design/proposals/value-api-g.md,
   section 1.2): the C entry of the callee, which receives the objects. A
   Python function's entry is _PyFunction_Vectorcall(), in the core. */
const void *
_PyCall_BoxOwner(PyObject *callable)
{
    PyTypeObject *tp = Py_TYPE(callable);
    if (PyCFunction_Check(callable)) {
        return _Py_FUNC_ADDR(((PyCFunctionObject *)callable)->m_ml->ml_meth);
    }
    if (tp == &PyMethodDescr_Type || tp == &PyClassMethodDescr_Type) {
        PyMethodDef *def = ((PyMethodDescrObject *)callable)->d_method;
        return _Py_FUNC_ADDR(def->ml_meth);
    }
    if (tp == &PyWrapperDescr_Type) {
        return ((PyWrapperDescrObject *)callable)->d_wrapped;
    }
    if (PyMethod_Check(callable)) {
        return _PyCall_BoxOwner(PyMethod_GET_FUNCTION(callable));
    }
    if (PyType_Check(callable)) {
        PyTypeObject *type = (PyTypeObject *)callable;
        if (type->tp_vectorcall != NULL) {
            return _Py_FUNC_ADDR(type->tp_vectorcall);
        }
        if (type->tp_init != NULL
            && type->tp_init != PyBaseObject_Type.tp_init)
        {
            return _Py_FUNC_ADDR(type->tp_init);
        }
        return _Py_FUNC_ADDR(type->tp_new);
    }
    vectorcallfunc func = PyVectorcall_Function(callable);
    if (func != NULL) {
        return _Py_FUNC_ADDR(func);
    }
    return _Py_FUNC_ADDR(tp->tp_call);
}
#endif
