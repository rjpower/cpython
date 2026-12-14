/* Callables and helpers for the value vectorcall, written as an extension
 * would write them: public headers and object slots only (design:
 * pyjit/design/proposals/value-api-m3.md, section 3). The tests are in
 * Lib/test/test_capi/test_value_call.py. */

#include "parts.h"

#include <stddef.h>                 // offsetof


typedef struct {
    PyObject_HEAD
    vectorcallfunc vectorcall;
} vcobject;

/* (args tuple, kwargs dict) from a vectorcall window */
static PyObject *
echo_vectorcall(PyObject *Py_UNUSED(callable), PyObject *const *args,
                size_t nargsf, PyObject *kwnames)
{
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    PyObject *tuple = PyTuple_New(nargs);
    if (tuple == NULL) {
        return NULL;
    }
    for (Py_ssize_t i = 0; i < nargs; i++) {
        PyTuple_SET_ITEM(tuple, i, Py_NewRef(args[i]));
    }
    PyObject *kwargs = PyDict_New();
    if (kwargs == NULL) {
        Py_DECREF(tuple);
        return NULL;
    }
    Py_ssize_t nkw = kwnames == NULL ? 0 : PyTuple_GET_SIZE(kwnames);
    for (Py_ssize_t i = 0; i < nkw; i++) {
        PyObject *name = PyTuple_GetItemRef(kwnames, i);
        if (name == NULL) {
            Py_DECREF(tuple);
            Py_DECREF(kwargs);
            return NULL;
        }
        int res = PyDict_SetItem(kwargs, name, args[nargs + i]);
        Py_DECREF(name);
        if (res < 0) {
            Py_DECREF(tuple);
            Py_DECREF(kwargs);
            return NULL;
        }
    }
    PyObject *result = PyTuple_Pack(2, tuple, kwargs);
    Py_DECREF(tuple);
    Py_DECREF(kwargs);
    return result;
}

static PyObject *
null_vectorcall(PyObject *Py_UNUSED(callable), PyObject *const *Py_UNUSED(args),
                size_t Py_UNUSED(nargsf), PyObject *Py_UNUSED(kwnames))
{
    /* Deliberately returns NULL with no exception set. */
    return NULL;
}

static PyObject *
echo_tpcall(PyObject *Py_UNUSED(self), PyObject *args, PyObject *kwargs)
{
    PyObject *kw = kwargs == NULL ? PyDict_New() : PyDict_Copy(kwargs);
    if (kw == NULL) {
        return NULL;
    }
    PyObject *result = PyTuple_Pack(2, args, kw);
    Py_DECREF(kw);
    return result;
}

static PyObject *
null_tpcall(PyObject *Py_UNUSED(self), PyObject *Py_UNUSED(args),
            PyObject *Py_UNUSED(kwargs))
{
    /* Deliberately returns NULL with no exception set. */
    return NULL;
}

/* Instances of the vectorcall types carry their entry point */
static PyObject *
echo_vc_new(PyTypeObject *type, PyObject *Py_UNUSED(args),
            PyObject *Py_UNUSED(kwargs))
{
    vcobject *self = (vcobject *)type->tp_alloc(type, 0);
    if (self != NULL) {
        self->vectorcall = echo_vectorcall;
    }
    return (PyObject *)self;
}

static PyObject *
null_vc_new(PyTypeObject *type, PyObject *Py_UNUSED(args),
            PyObject *Py_UNUSED(kwargs))
{
    vcobject *self = (vcobject *)type->tp_alloc(type, 0);
    if (self != NULL) {
        self->vectorcall = null_vectorcall;
    }
    return (PyObject *)self;
}

static PyTypeObject ObjVectorcall_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "_testcapi.ObjVectorcall",
    .tp_basicsize = sizeof(vcobject),
    .tp_vectorcall_offset = offsetof(vcobject, vectorcall),
    .tp_call = PyVectorcall_Call,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_VECTORCALL,
    .tp_new = echo_vc_new,
};

static PyTypeObject NullVectorcall_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "_testcapi.NullVectorcall",
    .tp_basicsize = sizeof(vcobject),
    .tp_vectorcall_offset = offsetof(vcobject, vectorcall),
    .tp_call = PyVectorcall_Call,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_VECTORCALL,
    .tp_new = null_vc_new,
};

static PyObject *
obj_tpcall_noargs_meth(PyObject *Py_UNUSED(self), PyObject *Py_UNUSED(ignored))
{
    return PyLong_FromLong(123);
}

static PyObject *
obj_tpcall_o_meth(PyObject *Py_UNUSED(self), PyObject *arg)
{
    return Py_NewRef(arg);
}

static PyMethodDef obj_tpcall_methods[] = {
    {"noargs_meth", obj_tpcall_noargs_meth, METH_NOARGS},
    {"o_meth", obj_tpcall_o_meth, METH_O},
    {NULL},
};

static PyTypeObject ObjTpCall_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "_testcapi.ObjTpCall",
    .tp_basicsize = sizeof(PyObject),
    .tp_call = echo_tpcall,
    .tp_flags = Py_TPFLAGS_DEFAULT,
    .tp_methods = obj_tpcall_methods,
    .tp_new = PyType_GenericNew,
};

static PyTypeObject NullTpCall_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "_testcapi.NullTpCall",
    .tp_basicsize = sizeof(PyObject),
    .tp_call = null_tpcall,
    .tp_flags = Py_TPFLAGS_DEFAULT,
    .tp_new = PyType_GenericNew,
};


/* A C metaclass over type with its own tp_call: calling a class it made
   returns ("MetaTpCall", instance). */
static PyObject *
meta_tpcall(PyObject *cls, PyObject *args, PyObject *kwargs)
{
    PyObject *obj = PyType_Type.tp_call(cls, args, kwargs);
    if (obj == NULL) {
        return NULL;
    }
    return Py_BuildValue("(sN)", "MetaTpCall", obj);
}

static PyTypeObject MetaTpCall_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "_testcapi.MetaTpCall",
    .tp_call = meta_tpcall,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE,
};


/* A replacement vectorcall for a Python function */
static vectorcallfunc default_vectorcall = NULL;

static PyObject *
replacement_vectorcall(PyObject *Py_UNUSED(callable), PyObject *const *args,
                       size_t nargsf, PyObject *kwnames)
{
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    PyObject *tuple = PyTuple_New(nargs);
    if (tuple == NULL) {
        return NULL;
    }
    for (Py_ssize_t i = 0; i < nargs; i++) {
        PyTuple_SET_ITEM(tuple, i, Py_NewRef(args[i]));
    }
    PyObject *result = Py_BuildValue("(sN)", "replaced", tuple);
    return result;
}

static PyObject *
set_vectorcall_replacement(PyObject *Py_UNUSED(module), PyObject *func)
{
    if (!PyFunction_Check(func)) {
        PyErr_SetString(PyExc_TypeError, "expected a Python function");
        return NULL;
    }
    if (default_vectorcall == NULL) {
        default_vectorcall = PyVectorcall_Function(func);
        if (default_vectorcall == NULL) {
            PyErr_SetString(PyExc_TypeError, "function has no vectorcall");
            return NULL;
        }
    }
    PyFunction_SetVectorcall((PyFunctionObject *)func,
                             replacement_vectorcall);
    Py_RETURN_NONE;
}

static PyObject *
restore_vectorcall(PyObject *Py_UNUSED(module), PyObject *func)
{
    if (!PyFunction_Check(func)) {
        PyErr_SetString(PyExc_TypeError, "expected a Python function");
        return NULL;
    }
    if (default_vectorcall == NULL) {
        PyErr_SetString(PyExc_RuntimeError,
                        "set_vectorcall_replacement was not called");
        return NULL;
    }
    PyFunction_SetVectorcall((PyFunctionObject *)func, default_vectorcall);
    Py_RETURN_NONE;
}

/* Call the callable's vectorcall entry point directly. For a core callable
   this is the object thunk. */
static PyObject *
vectorcall_function_call(PyObject *Py_UNUSED(module), PyObject *const *args,
                         Py_ssize_t nargs)
{
    if (nargs < 1) {
        PyErr_SetString(PyExc_TypeError, "expected a callable");
        return NULL;
    }
    PyObject *callable = args[0];
    vectorcallfunc func = PyVectorcall_Function(callable);
    if (func == NULL) {
        PyErr_SetString(PyExc_TypeError, "object has no vectorcall");
        return NULL;
    }
    return func(callable, args + 1, (size_t)(nargs - 1), NULL);
}

static PyObject *
get_self_ref(PyObject *Py_UNUSED(module), PyObject *callable)
{
    PyObject *self;
    if (PyCFunction_Check(callable)) {
        self = PyCFunction_GetSelfRef(callable);
    }
    else if (PyMethod_Check(callable)) {
        self = PyMethod_GetSelfRef(callable);
    }
    else {
        PyErr_SetString(PyExc_TypeError,
                        "expected a builtin function or a bound method");
        return NULL;
    }
    if (self == NULL && !PyErr_Occurred()) {
        Py_RETURN_NONE;
    }
    return self;
}

static PyObject *
cfunction_noargs_sample(PyObject *Py_UNUSED(module), PyObject *Py_UNUSED(ignored))
{
    return PyLong_FromLong(42);
}

static PyObject *
cfunction_get_flags(PyObject *Py_UNUSED(module), PyObject *func)
{
    int flags = PyCFunction_GetFlags(func);
    if (flags == -1 && PyErr_Occurred()) {
        return NULL;
    }
    return PyLong_FromLong(flags);
}

static PyObject *
cfunction_GET_FLAGS(PyObject *Py_UNUSED(module), PyObject *func)
{
    if (!PyCFunction_Check(func)) {
        PyErr_SetString(PyExc_TypeError, "expected a builtin function or method");
        return NULL;
    }
    return PyLong_FromLong(PyCFunction_GET_FLAGS(func));
}

/* Simulate a Cython-style extension dispatcher that inspects
   PyCFunction_GET_FLAGS() for METH_NOARGS before falling back to
   PyObject_CallNoArgs(). */
static PyObject *
cfunction_dispatch_noargs(PyObject *Py_UNUSED(module), PyObject *func)
{
    if (PyCFunction_Check(func) && (PyCFunction_GET_FLAGS(func) & METH_NOARGS)) {
        PyObject *self = PyCFunction_GetSelfRef(func);
        if (self == NULL && PyErr_Occurred()) {
            return NULL;
        }
        PyObject *res = PyCFunction_GET_FUNCTION(func)(self, NULL);
        Py_XDECREF(self);
        return res;
    }
    return PyObject_CallNoArgs(func);
}

/* Simulate a Cython-style extension dispatcher that inspects
   PyCFunction_GET_FLAGS() for METH_O before falling back to
   PyObject_CallOneArg(). */
static PyObject *
cfunction_dispatch_o(PyObject *Py_UNUSED(module), PyObject *const *args,
                     Py_ssize_t nargs)
{
    if (nargs != 2) {
        PyErr_SetString(PyExc_TypeError, "expected (func, arg)");
        return NULL;
    }
    PyObject *func = args[0];
    PyObject *arg = args[1];
    if (PyCFunction_Check(func) && (PyCFunction_GET_FLAGS(func) & METH_O)) {
        PyObject *self = PyCFunction_GetSelfRef(func);
        if (self == NULL && PyErr_Occurred()) {
            return NULL;
        }
        PyObject *res = PyCFunction_GET_FUNCTION(func)(self, arg);
        Py_XDECREF(self);
        return res;
    }
    return PyObject_CallOneArg(func, arg);
}


static PyObject *
methoddescr_get_flags(PyObject *Py_UNUSED(module), PyObject *descr)
{
    int flags = PyMethodDescr_GetFlags(descr);
    if (flags == -1 && PyErr_Occurred()) {
        return NULL;
    }
    return PyLong_FromLong(flags);
}

/* Simulate a Cython-style unbound method descriptor dispatcher that inspects
   PyMethodDescr_GetFlags() for METH_NOARGS before falling back to
   PyObject_CallOneArg(). */
static PyObject *
methoddescr_dispatch_noargs(PyObject *Py_UNUSED(module), PyObject *const *args,
                            Py_ssize_t nargs)
{
    if (nargs != 2) {
        PyErr_SetString(PyExc_TypeError, "expected (descr, obj)");
        return NULL;
    }
    PyObject *descr = args[0];
    PyObject *obj = args[1];
    if (Py_IS_TYPE(descr, &PyMethodDescr_Type) &&
        (PyMethodDescr_GetFlags(descr) & METH_NOARGS))
    {
        PyMethodDescrObject *md = (PyMethodDescrObject *)descr;
        if (PyObject_TypeCheck(obj, md->d_common.d_type)) {
            return md->d_method->ml_meth(obj, NULL);
        }
    }
    return PyObject_CallOneArg(descr, obj);
}

/* Simulate a Cython-style unbound method descriptor dispatcher that inspects
   PyMethodDescr_GetFlags() for METH_O before falling back to vectorcall. */
static PyObject *
methoddescr_dispatch_o(PyObject *Py_UNUSED(module), PyObject *const *args,
                       Py_ssize_t nargs)
{
    if (nargs != 3) {
        PyErr_SetString(PyExc_TypeError, "expected (descr, obj, arg)");
        return NULL;
    }
    PyObject *descr = args[0];
    PyObject *obj = args[1];
    PyObject *arg = args[2];
    if (Py_IS_TYPE(descr, &PyMethodDescr_Type) &&
        (PyMethodDescr_GetFlags(descr) & METH_O))
    {
        PyMethodDescrObject *md = (PyMethodDescrObject *)descr;
        if (PyObject_TypeCheck(obj, md->d_common.d_type)) {
            return md->d_method->ml_meth(obj, arg);
        }
    }
    PyObject *call_args[2] = {obj, arg};
    return PyObject_Vectorcall(descr, call_args, 2, NULL);
}


/* Borrow-compat C-API tests using <cpython/pyvalue_borrow_compat.h>. */
#include "cpython/pyvalue_borrow_compat.h"

PyAPI_FUNC(Py_ssize_t) _PyBorrow_Depth(PyThreadState *tstate);

static PyObject *
borrow_compat_list_get(PyObject *Py_UNUSED(module), PyObject *const *args,
                       Py_ssize_t nargs)
{
    if (nargs != 3 && nargs != 4) {
        PyErr_SetString(PyExc_TypeError, "expected (list, index, unchecked[, expected])");
        return NULL;
    }
    Py_ssize_t idx = PyLong_AsSsize_t(args[1]);
    if (idx == -1 && PyErr_Occurred()) {
        return NULL;
    }
    int unchecked = PyObject_IsTrue(args[2]);
    if (unchecked < 0) {
        return NULL;
    }
    PyObject *expected = nargs == 4 ? args[3] : NULL;
    Py_ssize_t rc0 = expected != NULL ? Py_REFCNT(expected) : 0;
    PyThreadState *tstate = PyThreadState_Get();
    Py_ssize_t d0 = _PyBorrow_Depth(tstate);
    PyObject *item = unchecked ? PyList_GET_ITEM(args[0], idx)
                               : PyList_GetItem(args[0], idx);
    Py_ssize_t d1 = _PyBorrow_Depth(tstate);
    if (item == NULL) {
        return NULL;
    }
    Py_ssize_t rc_delta = expected != NULL ? (Py_REFCNT(item) - rc0) : 0;
    return Py_BuildValue("(Onn)", item, d1 - d0, rc_delta);
}

static PyObject *
borrow_compat_tuple_get(PyObject *Py_UNUSED(module), PyObject *const *args,
                        Py_ssize_t nargs)
{
    if (nargs != 3 && nargs != 4) {
        PyErr_SetString(PyExc_TypeError, "expected (tuple, index, unchecked[, expected])");
        return NULL;
    }
    Py_ssize_t idx = PyLong_AsSsize_t(args[1]);
    if (idx == -1 && PyErr_Occurred()) {
        return NULL;
    }
    int unchecked = PyObject_IsTrue(args[2]);
    if (unchecked < 0) {
        return NULL;
    }
    PyObject *expected = nargs == 4 ? args[3] : NULL;
    Py_ssize_t rc0 = expected != NULL ? Py_REFCNT(expected) : 0;
    PyThreadState *tstate = PyThreadState_Get();
    Py_ssize_t d0 = _PyBorrow_Depth(tstate);
    PyObject *item = unchecked ? PyTuple_GET_ITEM(args[0], idx)
                               : PyTuple_GetItem(args[0], idx);
    Py_ssize_t d1 = _PyBorrow_Depth(tstate);
    if (item == NULL) {
        return NULL;
    }
    Py_ssize_t rc_delta = expected != NULL ? (Py_REFCNT(item) - rc0) : 0;
    return Py_BuildValue("(Onn)", item, d1 - d0, rc_delta);
}

static PyObject *
borrow_compat_seq_fast_get(PyObject *Py_UNUSED(module), PyObject *const *args,
                           Py_ssize_t nargs)
{
    if (nargs != 2) {
        PyErr_SetString(PyExc_TypeError, "expected (seq, index)");
        return NULL;
    }
    Py_ssize_t idx = PyLong_AsSsize_t(args[1]);
    if (idx == -1 && PyErr_Occurred()) {
        return NULL;
    }
    PyThreadState *tstate = PyThreadState_Get();
    Py_ssize_t d0 = _PyBorrow_Depth(tstate);
    PyObject *item = PySequence_Fast_GET_ITEM(args[0], idx);
    Py_ssize_t d1 = _PyBorrow_Depth(tstate);
    if (item == NULL) {
        return NULL;
    }
    return Py_BuildValue("(On)", item, d1 - d0);
}

static PyObject *
borrow_compat_dict_get(PyObject *Py_UNUSED(module), PyObject *const *args,
                       Py_ssize_t nargs)
{
    if (nargs != 3) {
        PyErr_SetString(PyExc_TypeError, "expected (dict, key, mode)");
        return NULL;
    }
    const char *mode = PyUnicode_AsUTF8(args[2]);
    if (mode == NULL) {
        return NULL;
    }
    PyThreadState *tstate = PyThreadState_Get();
    Py_ssize_t d0 = _PyBorrow_Depth(tstate);
    PyObject *val = NULL;
    if (strcmp(mode, "getitem") == 0) {
        val = PyDict_GetItem(args[0], args[1]);
    }
    else if (strcmp(mode, "witherror") == 0) {
        val = PyDict_GetItemWithError(args[0], args[1]);
    }
    else if (strcmp(mode, "string") == 0) {
        const char *ks = PyUnicode_AsUTF8(args[1]);
        if (ks == NULL) {
            return NULL;
        }
        d0 = _PyBorrow_Depth(tstate);
        val = PyDict_GetItemString(args[0], ks);
    }
    else {
        PyErr_SetString(PyExc_ValueError, "unknown mode");
        return NULL;
    }
    Py_ssize_t d1 = _PyBorrow_Depth(tstate);
    if (val == NULL) {
        if (PyErr_Occurred()) {
            return NULL;
        }
        return Py_BuildValue("(On)", Py_None, d1 - d0);
    }
    Py_ssize_t rc = Py_REFCNT(val);
    return Py_BuildValue("(Onn)", val, d1 - d0, rc);
}

static PyObject *
borrow_compat_dict_knownhash(PyObject *Py_UNUSED(module), PyObject *const *args,
                             Py_ssize_t nargs)
{
    if (nargs != 3) {
        PyErr_SetString(PyExc_TypeError, "expected (dict, key, hash)");
        return NULL;
    }
    Py_hash_t hash = (Py_hash_t)PyLong_AsSsize_t(args[2]);
    if (hash == -1 && PyErr_Occurred()) {
        return NULL;
    }
    PyThreadState *tstate = PyThreadState_Get();
    Py_ssize_t d0 = _PyBorrow_Depth(tstate);
    PyObject *val = _PyDict_GetItem_KnownHash(args[0], args[1], hash);
    Py_ssize_t d1 = _PyBorrow_Depth(tstate);
    if (val == NULL) {
        if (PyErr_Occurred()) {
            return NULL;
        }
        return Py_BuildValue("(On)", Py_None, d1 - d0);
    }
    return Py_BuildValue("(On)", val, d1 - d0);
}

static PyObject *
borrow_compat_dict_next(PyObject *Py_UNUSED(module), PyObject *dict)
{
    PyObject *items = PyList_New(0);
    if (items == NULL) {
        return NULL;
    }
    PyThreadState *tstate = PyThreadState_Get();
    Py_ssize_t d0 = _PyBorrow_Depth(tstate);
    Py_ssize_t pos = 0;
    PyObject *k = NULL, *v = NULL;
    Py_ssize_t max_delta = 0;
    while (PyDict_Next(dict, &pos, &k, &v)) {
        Py_ssize_t delta = _PyBorrow_Depth(tstate) - d0;
        if (delta > max_delta) {
            max_delta = delta;
        }
        PyObject *pair = PyTuple_Pack(2, k, v);
        if (pair == NULL) {
            Py_DECREF(items);
            return NULL;
        }
        if (PyList_Append(items, pair) < 0) {
            Py_DECREF(pair);
            Py_DECREF(items);
            return NULL;
        }
        Py_DECREF(pair);
    }
    if (PyErr_Occurred()) {
        Py_DECREF(items);
        return NULL;
    }
    PyObject *res = Py_BuildValue("(On)", items, max_delta);
    Py_DECREF(items);
    return res;
}

static PyObject *
borrow_compat_dict_setdefault(PyObject *Py_UNUSED(module), PyObject *const *args,
                              Py_ssize_t nargs)
{
    if (nargs != 3) {
        PyErr_SetString(PyExc_TypeError, "expected (dict, key, default)");
        return NULL;
    }
    PyThreadState *tstate = PyThreadState_Get();
    Py_ssize_t d0 = _PyBorrow_Depth(tstate);
    PyObject *val = PyDict_SetDefault(args[0], args[1], args[2]);
    Py_ssize_t d1 = _PyBorrow_Depth(tstate);
    if (val == NULL) {
        return NULL;
    }
    return Py_BuildValue("(On)", val, d1 - d0);
}

static PyObject *
borrow_compat_dict_setdefault_mortal_float(PyObject *Py_UNUSED(module),
                                           PyObject *const *args,
                                           Py_ssize_t nargs)
{
    if (nargs != 2) {
        PyErr_SetString(PyExc_TypeError, "expected (dict, key)");
        return NULL;
    }
    /* Pass a freshly allocated mortal float, immediately Py_DECREF it after
       PyDict_SetDefault, and verify the returned borrowed pointer stays alive. */
    PyObject *flt = PyFloat_FromDouble(3.14159);
    if (flt == NULL) {
        return NULL;
    }
    PyObject *borrowed = PyDict_SetDefault(args[0], args[1], flt);
    Py_DECREF(flt);
    if (borrowed == NULL) {
        return NULL;
    }
    double v = PyFloat_AsDouble(borrowed);
    if (v == -1.0 && PyErr_Occurred()) {
        return NULL;
    }
    return PyFloat_FromDouble(v);
}

static PyObject *
borrow_compat_misc(PyObject *Py_UNUSED(module), PyObject *const *args,
                   Py_ssize_t nargs)
{
    if (nargs != 5) {
        PyErr_SetString(PyExc_TypeError,
                        "expected (cfunc, method, type, attr_name, cell)");
        return NULL;
    }
    PyThreadState *tstate = PyThreadState_Get();
    Py_ssize_t d0 = _PyBorrow_Depth(tstate);
    PyObject *sys_mod = PySys_GetObject("modules");
    Py_ssize_t d_sys = _PyBorrow_Depth(tstate) - d0;

    d0 = _PyBorrow_Depth(tstate);
    PyObject *cf_self = PyCFunction_GET_SELF(args[0]);
    Py_ssize_t d_cf = _PyBorrow_Depth(tstate) - d0;

    d0 = _PyBorrow_Depth(tstate);
    PyObject *m_self = PyMethod_GET_SELF(args[1]);
    Py_ssize_t d_m = _PyBorrow_Depth(tstate) - d0;

    d0 = _PyBorrow_Depth(tstate);
    PyObject *t_attr = _PyType_Lookup((PyTypeObject *)args[2], args[3]);
    Py_ssize_t d_t = _PyBorrow_Depth(tstate) - d0;

    d0 = _PyBorrow_Depth(tstate);
    PyObject *c_val = PyCell_GET(args[4]);
    Py_ssize_t d_c = _PyBorrow_Depth(tstate) - d0;

    if (PyErr_Occurred()) {
        return NULL;
    }
    return Py_BuildValue(
        "((On)(On)(On)(On)(On))",
        sys_mod ? sys_mod : Py_None, d_sys,
        cf_self ? cf_self : Py_None, d_cf,
        m_self ? m_self : Py_None, d_m,
        t_attr ? t_attr : Py_None, d_t,
        c_val ? c_val : Py_None, d_c);
}

static PyObject *
borrow_compat_scope_stress(PyObject *Py_UNUSED(module), PyObject *lst)
{
    PyThreadState *tstate = PyThreadState_Get();
    Py_ssize_t d_before = _PyBorrow_Depth(tstate);
    Py_ssize_t n = PyList_GET_SIZE(lst);
    double total = 0.0;
    Py_ssize_t d_inside = 0;
    int failed = 0;
    Py_BEGIN_BORROW_SCOPE
    for (Py_ssize_t i = 0; i < n; i++) {
        PyObject *item = PyList_GET_ITEM(lst, i);
        if (item == NULL) {
            failed = 1;
            break;
        }
        double v = PyFloat_AsDouble(item);
        if (v == -1.0 && PyErr_Occurred()) {
            failed = 1;
            break;
        }
        total += v;
    }
    d_inside = _PyBorrow_Depth(tstate);
    Py_END_BORROW_SCOPE
    if (failed) {
        return NULL;
    }
    Py_ssize_t d_after = _PyBorrow_Depth(tstate);
    return Py_BuildValue("(dnn)", total, d_inside - d_before, d_after - d_before);
}


static PyMethodDef test_methods[] = {
    {"set_vectorcall_replacement", set_vectorcall_replacement, METH_O},
    {"restore_vectorcall", restore_vectorcall, METH_O},
    {"vectorcall_function_call", _PyCFunction_CAST(vectorcall_function_call),
     METH_FASTCALL},
    {"get_self_ref", get_self_ref, METH_O},
    {"cfunction_noargs_sample", cfunction_noargs_sample, METH_NOARGS},
    {"cfunction_get_flags", cfunction_get_flags, METH_O},
    {"cfunction_GET_FLAGS", cfunction_GET_FLAGS, METH_O},
    {"cfunction_dispatch_noargs", cfunction_dispatch_noargs, METH_O},
    {"cfunction_dispatch_o", _PyCFunction_CAST(cfunction_dispatch_o),
     METH_FASTCALL},
    {"methoddescr_get_flags", methoddescr_get_flags, METH_O},
    {"methoddescr_dispatch_noargs",
     _PyCFunction_CAST(methoddescr_dispatch_noargs), METH_FASTCALL},
    {"methoddescr_dispatch_o",
     _PyCFunction_CAST(methoddescr_dispatch_o), METH_FASTCALL},
    {"borrow_compat_list_get",
     _PyCFunction_CAST(borrow_compat_list_get), METH_FASTCALL},
    {"borrow_compat_tuple_get",
     _PyCFunction_CAST(borrow_compat_tuple_get), METH_FASTCALL},
    {"borrow_compat_seq_fast_get",
     _PyCFunction_CAST(borrow_compat_seq_fast_get), METH_FASTCALL},
    {"borrow_compat_dict_get",
     _PyCFunction_CAST(borrow_compat_dict_get), METH_FASTCALL},
    {"borrow_compat_dict_knownhash",
     _PyCFunction_CAST(borrow_compat_dict_knownhash), METH_FASTCALL},
    {"borrow_compat_dict_next", borrow_compat_dict_next, METH_O},
    {"borrow_compat_dict_setdefault",
     _PyCFunction_CAST(borrow_compat_dict_setdefault), METH_FASTCALL},
    {"borrow_compat_dict_setdefault_mortal_float",
     _PyCFunction_CAST(borrow_compat_dict_setdefault_mortal_float), METH_FASTCALL},
    {"borrow_compat_misc",
     _PyCFunction_CAST(borrow_compat_misc), METH_FASTCALL},
    {"borrow_compat_scope_stress", borrow_compat_scope_stress, METH_O},
    {NULL},
};

int
_PyTestCapi_Init_ValueCall(PyObject *mod)
{
    if (PyModule_AddFunctions(mod, test_methods) < 0) {
        return -1;
    }
    MetaTpCall_Type.tp_base = &PyType_Type;
    if (PyModule_AddType(mod, &MetaTpCall_Type) < 0
        || PyModule_AddType(mod, &ObjVectorcall_Type) < 0
        || PyModule_AddType(mod, &ObjTpCall_Type) < 0
        || PyModule_AddType(mod, &NullVectorcall_Type) < 0
        || PyModule_AddType(mod, &NullTpCall_Type) < 0)
    {
        return -1;
    }
    PyObject *null_vc = PyObject_CallNoArgs((PyObject *)&NullVectorcall_Type);
    if (null_vc == NULL) {
        return -1;
    }
    if (PyModule_Add(mod, "null_result_vectorcall", null_vc) < 0) {
        return -1;
    }
    PyObject *null_tp = PyObject_CallNoArgs((PyObject *)&NullTpCall_Type);
    if (null_tp == NULL) {
        return -1;
    }
    return PyModule_Add(mod, "null_result_tpcall", null_tp);
}
