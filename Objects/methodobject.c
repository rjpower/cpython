
/* Method object implementation */

#include "Python.h"
#include "pycore_borrow.h"        // _PyBorrowScope_Enter()
#include "pycore_call.h"          // _Py_CheckFunctionResult()
#include "pycore_ceval.h"         // _Py_EnterRecursiveCallTstate()
#include "pycore_critical_section.h" // Py_BEGIN_CRITICAL_SECTION
#include "pycore_freelist.h"
#include "pycore_native_scope.h"
#include "pycore_object.h"
#include "pycore_pyerrors.h"
#include "pycore_pystate.h"       // _PyThreadState_GET()
#include "pycore_value.h"         // PyValue_Is()
#include "pycore_value_slots.h"  // _Py_VALUE_NOTIMPL_RICHCMP()
#include "pycore_value_api.h"     // _PyValue_AsObjectFor()
#include "pycore_value_call.h"    // METH_VALUE
#include "pycore_value_ops.h"     // _PyValue_GetAttr()
#include "pycore_weakref.h"       // FT_CLEAR_WEAKREFS()


/* undefine macro trampoline to PyCFunction_NewEx */
#undef PyCFunction_New
/* undefine macro trampoline to PyCMethod_New */
#undef PyCFunction_NewEx

/* Forward declarations */
static PyObject * cfunction_vectorcall_FASTCALL(
    PyObject *func, PyObject *const *args, size_t nargsf, PyObject *kwnames);
static PyObject * cfunction_vectorcall_FASTCALL_KEYWORDS(
    PyObject *func, PyObject *const *args, size_t nargsf, PyObject *kwnames);
static PyObject * cfunction_vectorcall_FASTCALL_KEYWORDS_METHOD(
    PyObject *func, PyObject *const *args, size_t nargsf, PyObject *kwnames);
static PyObject * cfunction_vectorcall_NOARGS(
    PyObject *func, PyObject *const *args, size_t nargsf, PyObject *kwnames);
static PyObject * cfunction_vectorcall_O(
    PyObject *func, PyObject *const *args, size_t nargsf, PyObject *kwnames);
static PyObject * cfunction_call(
    PyObject *func, PyObject *args, PyObject *kwargs);
static PyValue cfunction_value_vectorcall(
    PyThreadState *tstate, PyObject *func, const PyValue *args, size_t nargsf,
    PyObject *kwnames);
static PyValue cfunction_value_vectorcall_KEYWORDS(
    PyThreadState *tstate, PyObject *func, const PyValue *args, size_t nargsf,
    PyObject *kwnames);
static PyValue cfunction_value_vectorcall_METHOD(
    PyThreadState *tstate, PyObject *func, const PyValue *args, size_t nargsf,
    PyObject *kwnames);
static PyValue cfunction_value_vectorcall_NOARGS(
    PyThreadState *tstate, PyObject *func, const PyValue *args, size_t nargsf,
    PyObject *kwnames);
static PyValue cfunction_value_vectorcall_O(
    PyThreadState *tstate, PyObject *func, const PyValue *args, size_t nargsf,
    PyObject *kwnames);


PyObject *
PyCFunction_New(PyMethodDef *ml, PyObject *self)
{
    return PyCFunction_NewEx(ml, self, NULL);
}

PyObject *
PyCFunction_NewEx(PyMethodDef *ml, PyObject *self, PyObject *module)
{
    return PyCMethod_New(ml, self, module, NULL);
}

PyObject *
PyCMethod_New(PyMethodDef *ml, PyObject *self, PyObject *module, PyTypeObject *cls)
{
    return _PyCFunction_NewValue(ml, PyValue_FromObjectBorrow(self), module, cls);
}

static inline bool
cfunction_self_may_be_gc(PyValueBorrow self)
{
#if SIZEOF_VOID_P > 4 && !defined(Py_GIL_DISABLED)
    if (!PyValue_RefcountOnObject(self)) {
        return false;
    }
    PyObject *obj = _PyValue_AsKnownObjectBorrowPointer(self);
    assert((obj->ob_flags & _Py_OBJ_HAVE_GC) != 0 ||
           !_PyObject_GC_MAY_BE_TRACKED(obj));
    return (obj->ob_flags & _Py_OBJ_HAVE_GC) != 0;
#else
    return PyValue_IsObject(self) &&
           _PyObject_GC_MAY_BE_TRACKED(PyValue_AsKnownObjectBorrow(self));
#endif
}

PyObject *
(_PyCFunction_NewValue)(PyMethodDef *ml, PyValueBorrow self, PyObject *module,
                        PyTypeObject *cls)
{
    /* Figure out correct vectorcall function to use */
    vectorcallfunc vectorcall;
    _Py_vectorcallvaluefunc value_vectorcall = NULL;
    switch (_PyMethodDef_Convention(ml))
    {
        case _Py_CALL_VARARGS:
        case _Py_CALL_VARARGS_KEYWORDS:
            /* For METH_VARARGS functions, it's more efficient to use tp_call
             * instead of vectorcall. */
            vectorcall = NULL;
            break;
        case _Py_CALL_FASTCALL:
            vectorcall = cfunction_vectorcall_FASTCALL;
            break;
        case _Py_CALL_FASTCALL_KEYWORDS:
            vectorcall = cfunction_vectorcall_FASTCALL_KEYWORDS;
            break;
        case _Py_CALL_NOARGS:
            vectorcall = cfunction_vectorcall_NOARGS;
            break;
        case _Py_CALL_O:
            vectorcall = cfunction_vectorcall_O;
            break;
        case _Py_CALL_METHOD_FASTCALL_KEYWORDS:
            vectorcall = cfunction_vectorcall_FASTCALL_KEYWORDS_METHOD;
            break;
        case _Py_CALL_VALUE:
            value_vectorcall = cfunction_value_vectorcall;
            vectorcall = _PyValue_VectorcallThunk;
            break;
        case _Py_CALL_VALUE_KEYWORDS:
            value_vectorcall = cfunction_value_vectorcall_KEYWORDS;
            vectorcall = _PyValue_VectorcallThunk;
            break;
        case _Py_CALL_VALUE_METHOD_KEYWORDS:
            value_vectorcall = cfunction_value_vectorcall_METHOD;
            vectorcall = _PyValue_VectorcallThunk;
            break;
        case _Py_CALL_VALUE_NOARGS:
            value_vectorcall = cfunction_value_vectorcall_NOARGS;
            vectorcall = _PyValue_VectorcallThunk;
            break;
        case _Py_CALL_VALUE_O:
            value_vectorcall = cfunction_value_vectorcall_O;
            vectorcall = _PyValue_VectorcallThunk;
            break;
        default:
            PyErr_Format(PyExc_SystemError,
                         "%s() method: bad call flags", ml->ml_name);
            return NULL;
    }

    PyCFunctionObject *op = NULL;

    if (ml->ml_flags & METH_METHOD) {
        if (!cls) {
            PyErr_SetString(PyExc_SystemError,
                            "attempting to create PyCMethod with a METH_METHOD "
                            "flag but no class");
            return NULL;
        }
        PyCMethodObject *om = _Py_FREELIST_POP_KNOWN_GC(PyCMethodObject, pycmethodobject, true);
        if (om == NULL) {
            om = PyObject_GC_New(PyCMethodObject, &PyCMethod_Type);
            if (om == NULL) {
                return NULL;
            }
        }
        om->mm_class = (PyTypeObject*)Py_NewRef(cls);
        op = (PyCFunctionObject *)om;
    } else {
        if (cls) {
            PyErr_SetString(PyExc_SystemError,
                            "attempting to create PyCFunction with class "
                            "but no METH_METHOD flag");
            return NULL;
        }
        op = _Py_FREELIST_POP_KNOWN_GC(PyCFunctionObject, pycfunctionobject, true);
        if (op == NULL) {
            op = PyObject_GC_New(PyCFunctionObject, &PyCFunction_Type);
            if (op == NULL) {
                return NULL;
            }
        }
    }

    op->m_weakreflist = NULL;
    op->m_ml = ml;
    op->m_self = PyValue_XDUP(self);
    op->m_module = Py_XNewRef(module);
    op->vectorcall = vectorcall;
    op->m_value_vectorcall = value_vectorcall;
    if (cls != NULL || module != NULL || cfunction_self_may_be_gc(self)) {
        _PyObject_GC_TRACK(op);
    }
    return (PyObject *)op;
}

PyCFunction
PyCFunction_GetFunction(PyObject *op)
{
    if (!PyCFunction_Check(op)) {
        PyErr_BadInternalCall();
        return NULL;
    }
    return PyCFunction_GET_FUNCTION(op);
}

Py_VALUE_ENTRY PyObject *
PyCFunction_GetSelfRef(PyObject *op)
{
    if (!PyCFunction_Check(op)) {
        PyErr_BadInternalCall();
        return NULL;
    }
    PyValueBorrow self = _PyCFunction_GET_SELF_VALUE(op);
    if (PyValue_IsNull(self)) {
        return NULL;
    }
    return _PyValue_THUNK_NEW(self, BOX_SITE_FIELD);
}

PyObject *
_PyCFunction_SelfObject(PyObject *func)
{
    PyValueBorrow self = _PyCFunction_GET_SELF_VALUE(func);
    if (PyValue_IsNull(self)) {
        return NULL;
    }
    if (PyValue_IsObject(self)) {
        return PyValue_AsKnownObjectBorrow(self);
    }
    PyObject *box = _PyValue_AsObjectFor(self, _PyBox_CALL_ADAPTER(func));
    if (box == NULL) {
        return NULL;
    }
    return _PyBorrow_Keep(box);
}

/* Exported for extensions; the parentheses keep the core's inline macros
   from expanding. */
PyAPI_FUNC(PyCFunction)
(PyCFunction_GET_FUNCTION)(PyObject *func)
{
    return _PyCFunction_GET_FUNCTION(func);
}

PyAPI_FUNC(int)
(PyCFunction_GET_FLAGS)(PyObject *func)
{
    return _PyCFunction_GET_FLAGS(func);
}

PyAPI_FUNC(PyTypeObject *)
(PyCFunction_GET_CLASS)(PyObject *func)
{
    return _PyCFunction_GET_CLASS(func);
}

int
PyCFunction_GetFlags(PyObject *op)
{
    if (!PyCFunction_Check(op)) {
        PyErr_BadInternalCall();
        return -1;
    }
    return PyCFunction_GET_FLAGS(op);
}

PyTypeObject *
PyCMethod_GetClass(PyObject *op)
{
    if (!PyCFunction_Check(op)) {
        PyErr_BadInternalCall();
        return NULL;
    }
    return PyCFunction_GET_CLASS(op);
}

/* Methods (the standard built-in methods, that is) */

static void
meth_dealloc(PyObject *self)
{
    PyCFunctionObject *m = _PyCFunctionObject_CAST(self);
    _PyObject_GC_UnTrackIfTracked(m);
    FT_CLEAR_WEAKREFS(self, m->m_weakreflist);
    // We need to access ml_flags here rather than later.
    // `m->m_ml` might have the same lifetime
    // as `m_self` when it's dynamically allocated.
    int ml_flags = m->m_ml->ml_flags;
    // Dereference class before m_self: PyCFunction_GET_CLASS accesses
    // PyMethodDef m_ml, which could be kept alive by m_self
    Py_XDECREF(PyCFunction_GET_CLASS(m));
    PyValue_CLEAR(m->m_self);
    Py_XDECREF(m->m_module);
    if (ml_flags & METH_METHOD) {
        assert(Py_IS_TYPE(self, &PyCMethod_Type));
        _Py_FREELIST_FREE(pycmethodobject, m, PyObject_GC_Del);
    }
    else {
        assert(Py_IS_TYPE(self, &PyCFunction_Type));
        _Py_FREELIST_FREE(pycfunctionobject, m, PyObject_GC_Del);
    }
}

/* True if m has no self or its self is a module. */
static int
self_is_none_or_module(PyCFunctionObject *m)
{
    return PyValue_IsNull(m->m_self)
           || (PyValue_IsObject(m->m_self)
               && PyModule_Check(PyValue_AsKnownObjectBorrow(m->m_self)));
}

static PyObject *
meth_reduce(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    PyCFunctionObject *m = _PyCFunctionObject_CAST(self);
    if (self_is_none_or_module(m)) {
        return PyUnicode_FromString(m->m_ml->ml_name);
    }

    PyObject *obj = _PyValue_AsObjectAt(m->m_self, BOX_SITE_FIELD);
    if (obj == NULL) {
        return NULL;
    }
    PyObject *res = Py_BuildValue("N(Os)", _PyEval_GetBuiltin(&_Py_ID(getattr)),
                                  obj, m->m_ml->ml_name);
    Py_DECREF(obj);
    return res;
}

static PyMethodDef meth_methods[] = {
    {"__reduce__", meth_reduce, METH_NOARGS, NULL},
    {NULL, NULL}
};

static PyObject *
meth_get__text_signature__(PyObject *self, void *closure)
{
    PyCFunctionObject *m = _PyCFunctionObject_CAST(self);
    return _PyType_GetTextSignatureFromInternalDoc(m->m_ml->ml_name,
                                                   m->m_ml->ml_doc,
                                                   m->m_ml->ml_flags);
}

static PyObject *
meth_get__doc__(PyObject *self, void *closure)
{
    PyCFunctionObject *m = _PyCFunctionObject_CAST(self);
    return _PyType_GetDocFromInternalDoc(m->m_ml->ml_name, m->m_ml->ml_doc);
}

static PyObject *
meth_get__name__(PyObject *self, void *closure)
{
    PyCFunctionObject *m = _PyCFunctionObject_CAST(self);
    return PyUnicode_FromString(m->m_ml->ml_name);
}

static PyObject *
meth_get__qualname__(PyObject *self, void *closure)
{
    /* If __self__ is a module or NULL, return m.__name__
       (e.g. len.__qualname__ == 'len')

       If __self__ is a type, return m.__self__.__qualname__ + '.' + m.__name__
       (e.g. dict.fromkeys.__qualname__ == 'dict.fromkeys')

       Otherwise return type(m.__self__).__qualname__ + '.' + m.__name__
       (e.g. [].append.__qualname__ == 'list.append') */

    PyCFunctionObject *m = _PyCFunctionObject_CAST(self);
    if (self_is_none_or_module(m)) {
        return PyUnicode_FromString(m->m_ml->ml_name);
    }

    PyObject *type;
    if (PyValue_IsObject(m->m_self)
        && PyType_Check(PyValue_AsKnownObjectBorrow(m->m_self)))
    {
        type = PyValue_AsKnownObjectBorrow(m->m_self);
    }
    else {
        type = (PyObject *)PyValue_TYPE(m->m_self);
    }

    PyValue type_qualname_v = _PyValue_GetAttr(PyValue_FromObjectBorrow(type),
                                               &_Py_ID(__qualname__));
    PyObject *type_qualname = PyValue_IsNull(type_qualname_v) ? NULL
        : _PyValue_AsObjectStealAt(type_qualname_v, BOX_SITE_ATTRIBUTE);
    if (type_qualname == NULL)
        return NULL;

    if (!PyUnicode_Check(type_qualname)) {
        PyErr_SetString(PyExc_TypeError, "<method>.__class__."
                        "__qualname__ is not a unicode object");
        Py_XDECREF(type_qualname);
        return NULL;
    }

    PyObject *res = PyUnicode_FromFormat("%S.%s", type_qualname, m->m_ml->ml_name);
    Py_DECREF(type_qualname);
    return res;
}

static int
meth_traverse(PyObject *self, visitproc visit, void *arg)
{
    PyCFunctionObject *m = _PyCFunctionObject_CAST(self);
    Py_VISIT(PyCFunction_GET_CLASS(m));
    _Py_VISIT_VALUE(m->m_self);
    Py_VISIT(m->m_module);
    return 0;
}

static PyObject *
meth_get__self__(PyObject *meth, void *closure)
{
    PyValueBorrow self = _PyCFunction_GET_SELF_VALUE(meth);
    if (PyValue_IsNull(self)) {
        Py_RETURN_NONE;
    }
    return _PyValue_AsObjectAt(self, BOX_SITE_FIELD);
}

static PyObject *
meth_get__module__(PyObject *self, void *closure)
{
    PyCFunctionObject *m = _PyCFunctionObject_CAST(self);
    PyObject *mod;
    Py_BEGIN_CRITICAL_SECTION(m);
    mod = Py_XNewRef(m->m_module);
    Py_END_CRITICAL_SECTION();
    if (mod == NULL) {
        Py_RETURN_NONE;
    }
    return mod;
}

static int
meth_set__module__(PyObject *self, PyObject *value, void *closure)
{
    PyCFunctionObject *m = _PyCFunctionObject_CAST(self);
    PyObject *oldv;
    Py_BEGIN_CRITICAL_SECTION(m);
    if (value != NULL && !_PyObject_GC_IS_TRACKED(m)) {
        _PyObject_GC_TRACK(m);
    }
    oldv = m->m_module;
    FT_ATOMIC_STORE_PTR_RELEASE(m->m_module, Py_XNewRef(value));
    Py_END_CRITICAL_SECTION();
    Py_XDECREF(oldv);
    return 0;
}

static PyGetSetDef meth_getsets[] = {
    {"__doc__",  meth_get__doc__,  NULL, NULL},
    {"__name__", meth_get__name__, NULL, NULL},
    {"__qualname__", meth_get__qualname__, NULL, NULL},
    {"__self__", meth_get__self__, NULL, NULL},
    {"__text_signature__", meth_get__text_signature__, NULL, NULL},
    {"__module__", meth_get__module__, meth_set__module__, NULL},
    {0}
};

static PyObject *
meth_repr(PyObject *self)
{
    PyCFunctionObject *m = _PyCFunctionObject_CAST(self);
    if (self_is_none_or_module(m)) {
        return PyUnicode_FromFormat("<built-in function %s>",
                                    m->m_ml->ml_name);
    }

    PyObject *obj = _PyValue_AsObjectAt(m->m_self, BOX_SITE_REPR);
    if (obj == NULL) {
        return NULL;
    }
    PyObject *res = PyUnicode_FromFormat(
        "<built-in method %s of %s object at %p>",
        m->m_ml->ml_name, Py_TYPE(obj)->tp_name, obj);
    Py_DECREF(obj);
    return res;
}

static PyObject *
meth_richcompare(PyObject *self, PyObject *other, int op)
{
    PyCFunctionObject *a, *b;
    PyObject *res;
    int eq;

    if ((op != Py_EQ && op != Py_NE) ||
        !PyCFunction_Check(self) ||
        !PyCFunction_Check(other))
    {
        Py_RETURN_NOTIMPLEMENTED;
    }
    a = (PyCFunctionObject *)self;
    b = (PyCFunctionObject *)other;
    eq = PyValue_Is(a->m_self, b->m_self);
    if (eq)
        eq = a->m_ml->ml_meth == b->m_ml->ml_meth;
    if (op == Py_EQ)
        res = eq ? Py_True : Py_False;
    else
        res = eq ? Py_False : Py_True;
    return Py_NewRef(res);
}

static Py_hash_t
meth_hash(PyObject *self)
{
    PyCFunctionObject *a = _PyCFunctionObject_CAST(self);
    Py_hash_t x = _PyValue_IdentityHash(a->m_self);
    Py_hash_t y = Py_HashPointer((void*)(a->m_ml->ml_meth));
    x ^= y;
    if (x == -1) {
        x = -2;
    }
    return x;
}


_Py_VALUE_NOTIMPL_RICHCMP(meth_richcompare_value, meth_richcompare)

PyTypeObject PyCFunction_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "builtin_function_or_method",
    sizeof(PyCFunctionObject),
    0,
    meth_dealloc,                               /* tp_dealloc */
    offsetof(PyCFunctionObject, vectorcall),    /* tp_vectorcall_offset */
    0,                                          /* tp_getattr */
    0,                                          /* tp_setattr */
    0,                                          /* tp_as_async */
    meth_repr,                                  /* tp_repr */
    0,                                          /* tp_as_number */
    0,                                          /* tp_as_sequence */
    0,                                          /* tp_as_mapping */
    meth_hash,                                  /* tp_hash */
    cfunction_call,                             /* tp_call */
    0,                                          /* tp_str */
    PyObject_GenericGetAttr,                    /* tp_getattro */
    0,                                          /* tp_setattro */
    0,                                          /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC |
    Py_TPFLAGS_HAVE_VECTORCALL,                 /* tp_flags */
    0,                                          /* tp_doc */
    meth_traverse,                /* tp_traverse */
    0,                                          /* tp_clear */
    meth_richcompare,                           /* tp_richcompare */
    offsetof(PyCFunctionObject, m_weakreflist), /* tp_weaklistoffset */
    0,                                          /* tp_iter */
    0,                                          /* tp_iternext */
    meth_methods,                               /* tp_methods */
    0,                                          /* tp_members */
    meth_getsets,                               /* tp_getset */
    0,                                          /* tp_base */
    0,                                          /* tp_dict */
    .tp_value_vectorcall_offset = offsetof(PyCFunctionObject, m_value_vectorcall),
    .tp_value = {
        .richcompare = _Py_VALUE_SLOT_INIT(richcompare, meth_richcompare_value),
    },
};

PyTypeObject PyCMethod_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    .tp_name = "builtin_method",
    .tp_basicsize = sizeof(PyCMethodObject),
    .tp_base = &PyCFunction_Type,
};

/* Vectorcall functions for each of the PyCFunction calling conventions,
 * except for METH_VARARGS (possibly combined with METH_KEYWORDS) which
 * doesn't use vectorcall.
 *
 * First, common helpers
 */

static inline int
cfunction_check_kwargs(PyThreadState *tstate, PyObject *func, PyObject *kwnames)
{
    assert(!_PyErr_Occurred(tstate));
    assert(PyCFunction_Check(func));
    if (kwnames && PyTuple_GET_SIZE(kwnames)) {
        PyObject *funcstr = _PyObject_FunctionStr(func);
        if (funcstr != NULL) {
            _PyErr_Format(tstate, PyExc_TypeError,
                         "%U takes no keyword arguments", funcstr);
            Py_DECREF(funcstr);
        }
        return -1;
    }
    return 0;
}

typedef void (*funcptr)(void);

static inline funcptr
cfunction_enter_call(PyThreadState *tstate, PyObject *func)
{
    if (_Py_EnterRecursiveCallTstate(tstate, " while calling a Python object")) {
        return NULL;
    }
    return (funcptr)PyCFunction_GET_FUNCTION(func);
}

int
_PyCFunction_CallScoped(_PyNativeScope *scope, PyObject *callable,
                       _PyNativeResult *out)
{
    assert(!scope->ended);
    assert(out == &scope->result);
    assert(out->state == _Py_NATIVE_RESULT_EMPTY);
    /* As cfunction_call() and cfunction_check_kwargs() assert. */
    assert(!_PyErr_Occurred(scope->tstate));
    if (!PyCFunction_Check(callable)) {
        PyErr_SetString(PyExc_SystemError, "scoped call requires a C function");
        return -1;
    }
    if (scope->callable == NULL) {
        scope->callable = callable;
    }
    else if (scope->callable != callable) {
        PyErr_SetString(PyExc_SystemError, "native scope callable changed");
        return -1;
    }
    int flags = _PyCFunction_GET_RAW_FLAGS(callable) & _Py_METH_CALL_FLAGS;
    if (flags != METH_NOARGS && flags != METH_O) {
        PyErr_SetString(PyExc_SystemError,
                        "a native scope calls METH_NOARGS and METH_O functions only");
        return -1;
    }
    Py_ssize_t expected = flags == METH_NOARGS ? 0 : 1;
    if (scope->positional_count != expected)
    {
        PyObject *funcstr = _PyObject_FunctionStr(callable);
        if (funcstr != NULL) {
            if (flags == METH_NOARGS) {
                _PyErr_Format(scope->tstate, PyExc_TypeError,
                              "%U takes no arguments (%zd given)",
                              funcstr, scope->nargs);
            }
            else {
                _PyErr_Format(scope->tstate, PyExc_TypeError,
                              "%U takes exactly one argument (%zd given)",
                              funcstr, scope->nargs);
            }
            Py_DECREF(funcstr);
        }
        return -1;
    }
    /* VM self_or_null belongs to the argument window. This receiver is the
     * C function's independently pinned bound self, which may be absent. */
    if (scope->receiver_object != NULL) {
        PyErr_SetString(PyExc_SystemError,
                        "scoped C receiver must be captured by the gateway");
        return -1;
    }
    PyValueBorrow self = _PyCFunction_GET_SELF_VALUE(callable);
    if (!PyValue_IsNull(self) &&
        _PyNativeScope_SetReceiver(scope, self, callable) < 0)
    {
        return -1;
    }
    if (_Py_EnterRecursiveCallTstate(scope->tstate, " while calling a Python object")) {
        return -1;
    }
    PyObject *const *args;
    if (_PyNativeScope_Objects(scope, &args) < 0) {
        _Py_LeaveRecursiveCallTstate(scope->tstate);
        return -1;
    }
    PyCFunction method = PyCFunction_GET_FUNCTION(callable);
    PyObject *result;
    _PyBorrowMark mark = _PyBorrowScope_Enter(scope->tstate);
    result = _PyCFunction_TrampolineCall(
        method, scope->receiver_object, flags == METH_O ? args[0] : NULL);
    _PyBorrowScope_Exit(scope->tstate, mark);
    _Py_LeaveRecursiveCallTstate(scope->tstate);
    /* The standard check of a C function's return, as every other call path
       makes it.  A result returned with an exception set is released here. */
    result = _Py_CheckFunctionResult(scope->tstate, callable, result, NULL);
    if (result == NULL) {
        return -1;
    }
    return _PyNativeScope_StageResult(scope, result, out);
}

/* Now the actual vectorcall functions */
static PyObject *
cfunction_vectorcall_FASTCALL(
    PyObject *func, PyObject *const *args, size_t nargsf, PyObject *kwnames)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (cfunction_check_kwargs(tstate, func, kwnames)) {
        return NULL;
    }
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    PyCFunctionFast meth = (PyCFunctionFast)
                            cfunction_enter_call(tstate, func);
    if (meth == NULL) {
        return NULL;
    }
    _PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
    PyObject *self = _PyCFunction_SelfObject(func);
    if (self == NULL && _PyErr_Occurred(tstate)) {
        _PyBorrowScope_Exit(tstate, mark);
        _Py_LeaveRecursiveCallTstate(tstate);
        return NULL;
    }
    PyObject *result = meth(self, args, nargs);
    _PyBorrowScope_Exit(tstate, mark);
    _Py_LeaveRecursiveCallTstate(tstate);
    return result;
}

static PyObject *
cfunction_vectorcall_FASTCALL_KEYWORDS(
    PyObject *func, PyObject *const *args, size_t nargsf, PyObject *kwnames)
{
    PyThreadState *tstate = _PyThreadState_GET();
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    PyCFunctionFastWithKeywords meth = (PyCFunctionFastWithKeywords)
                                        cfunction_enter_call(tstate, func);
    if (meth == NULL) {
        return NULL;
    }
    _PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
    PyObject *self = _PyCFunction_SelfObject(func);
    if (self == NULL && _PyErr_Occurred(tstate)) {
        _PyBorrowScope_Exit(tstate, mark);
        _Py_LeaveRecursiveCallTstate(tstate);
        return NULL;
    }
    PyObject *result = meth(self, args, nargs, kwnames);
    _PyBorrowScope_Exit(tstate, mark);
    _Py_LeaveRecursiveCallTstate(tstate);
    return result;
}

static PyObject *
cfunction_vectorcall_FASTCALL_KEYWORDS_METHOD(
    PyObject *func, PyObject *const *args, size_t nargsf, PyObject *kwnames)
{
    PyThreadState *tstate = _PyThreadState_GET();
    PyTypeObject *cls = PyCFunction_GET_CLASS(func);
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    PyCMethod meth = (PyCMethod)cfunction_enter_call(tstate, func);
    if (meth == NULL) {
        return NULL;
    }
    _PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
    PyObject *self = _PyCFunction_SelfObject(func);
    if (self == NULL && _PyErr_Occurred(tstate)) {
        _PyBorrowScope_Exit(tstate, mark);
        _Py_LeaveRecursiveCallTstate(tstate);
        return NULL;
    }
    PyObject *result = meth(self, cls, args, nargs, kwnames);
    _PyBorrowScope_Exit(tstate, mark);
    _Py_LeaveRecursiveCallTstate(tstate);
    return result;
}

static PyObject *
cfunction_vectorcall_NOARGS(
    PyObject *func, PyObject *const *args, size_t nargsf, PyObject *kwnames)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (cfunction_check_kwargs(tstate, func, kwnames)) {
        return NULL;
    }
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    if (nargs != 0) {
        PyObject *funcstr = _PyObject_FunctionStr(func);
        if (funcstr != NULL) {
            _PyErr_Format(tstate, PyExc_TypeError,
                "%U takes no arguments (%zd given)", funcstr, nargs);
            Py_DECREF(funcstr);
        }
        return NULL;
    }
    PyCFunction meth = (PyCFunction)cfunction_enter_call(tstate, func);
    if (meth == NULL) {
        return NULL;
    }
    _PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
    PyObject *self = _PyCFunction_SelfObject(func);
    if (self == NULL && _PyErr_Occurred(tstate)) {
        _PyBorrowScope_Exit(tstate, mark);
        _Py_LeaveRecursiveCallTstate(tstate);
        return NULL;
    }
    PyObject *result = _PyCFunction_TrampolineCall(
        meth, self, NULL);
    _PyBorrowScope_Exit(tstate, mark);
    _Py_LeaveRecursiveCallTstate(tstate);
    return result;
}

static PyObject *
cfunction_vectorcall_O(
    PyObject *func, PyObject *const *args, size_t nargsf, PyObject *kwnames)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (cfunction_check_kwargs(tstate, func, kwnames)) {
        return NULL;
    }
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    if (nargs != 1) {
        PyObject *funcstr = _PyObject_FunctionStr(func);
        if (funcstr != NULL) {
            _PyErr_Format(tstate, PyExc_TypeError,
                "%U takes exactly one argument (%zd given)", funcstr, nargs);
            Py_DECREF(funcstr);
        }
        return NULL;
    }
    PyCFunction meth = (PyCFunction)cfunction_enter_call(tstate, func);
    if (meth == NULL) {
        return NULL;
    }
    _PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
    PyObject *self = _PyCFunction_SelfObject(func);
    if (self == NULL && _PyErr_Occurred(tstate)) {
        _PyBorrowScope_Exit(tstate, mark);
        _Py_LeaveRecursiveCallTstate(tstate);
        return NULL;
    }
    PyObject *result = _PyCFunction_TrampolineCall(
        meth, self, args[0]);
    _PyBorrowScope_Exit(tstate, mark);
    _Py_LeaveRecursiveCallTstate(tstate);
    return result;
}


static PyObject *
cfunction_call(PyObject *func, PyObject *args, PyObject *kwargs)
{
    assert(kwargs == NULL || PyDict_Check(kwargs));

    PyThreadState *tstate = _PyThreadState_GET();
    assert(!_PyErr_Occurred(tstate));

    int flags = _PyCFunction_GET_RAW_FLAGS(func);
    if (!(flags & METH_VARARGS)) {
        /* If this is not a METH_VARARGS function, delegate to vectorcall */
        return PyVectorcall_Call(func, args, kwargs);
    }

    /* For METH_VARARGS, we cannot use vectorcall as the vectorcall pointer
     * is NULL. This is intentional, since vectorcall would be slower. */
    PyCFunction meth = PyCFunction_GET_FUNCTION(func);
    PyObject *result;
    _PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
    PyObject *self = _PyCFunction_SelfObject(func);
    if (self == NULL && _PyErr_Occurred(tstate)) {
        _PyBorrowScope_Exit(tstate, mark);
        return NULL;
    }
    if (flags & METH_KEYWORDS) {
        result = _PyCFunctionWithKeywords_TrampolineCall(
            *_PyCFunctionWithKeywords_CAST(meth),
            self, args, kwargs);
    }
    else {
        if (kwargs != NULL && PyDict_GET_SIZE(kwargs) != 0) {
            _PyErr_Format(tstate, PyExc_TypeError,
                          "%.200s() takes no keyword arguments",
                          ((PyCFunctionObject*)func)->m_ml->ml_name);
            _PyBorrowScope_Exit(tstate, mark);
            return NULL;
        }
        result = _PyCFunction_TrampolineCall(meth, self, args);
    }
    _PyBorrowScope_Exit(tstate, mark);
    return _Py_CheckFunctionResult(tstate, func, result, NULL);
}

/* The value vectorcalls of METH_VALUE functions.  METH_VALUE takes positional
 * arguments only, as METH_FASTCALL does: the vectorcall rejects keywords with
 * the message of cfunction_vectorcall_FASTCALL and calls ml_meth with no
 * kwnames.  METH_VALUE | METH_KEYWORDS passes kwnames to ml_meth. */
static inline PyValue
cfunction_value_call(PyThreadState *tstate, PyObject *func,
                     const PyValue *args, size_t nargsf, PyObject *kwnames)
{
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    _PyCFunctionValue meth = (_PyCFunctionValue)(void(*)(void))
                             cfunction_enter_call(tstate, func);
    if (meth == NULL) {
        return PyValue_NULL;
    }
    PyValue result = meth(_PyCFunction_GET_SELF_VALUE(func), args, nargs,
                          kwnames);
    _Py_LeaveRecursiveCallTstate(tstate);
    return result;
}

static PyValue
cfunction_value_vectorcall(PyThreadState *tstate, PyObject *func,
                           const PyValue *args, size_t nargsf,
                           PyObject *kwnames)
{
    if (cfunction_check_kwargs(tstate, func, kwnames)) {
        return PyValue_NULL;
    }
    return cfunction_value_call(tstate, func, args, nargsf, NULL);
}

static PyValue
cfunction_value_vectorcall_KEYWORDS(PyThreadState *tstate, PyObject *func,
                                    const PyValue *args, size_t nargsf,
                                    PyObject *kwnames)
{
    return cfunction_value_call(tstate, func, args, nargsf, kwnames);
}

static PyValue
cfunction_value_vectorcall_METHOD(PyThreadState *tstate, PyObject *func,
                                  const PyValue *args, size_t nargsf,
                                  PyObject *kwnames)
{
    PyTypeObject *cls = PyCFunction_GET_CLASS(func);
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    _PyCMethodValue meth = (_PyCMethodValue)(void(*)(void))
                           cfunction_enter_call(tstate, func);
    if (meth == NULL) {
        return PyValue_NULL;
    }
    PyValue result = meth(_PyCFunction_GET_SELF_VALUE(func), cls, args, nargs,
                          kwnames);
    _Py_LeaveRecursiveCallTstate(tstate);
    return result;
}

/* METH_VALUE | METH_NOARGS and METH_VALUE | METH_O: the trampolines of
 * cfunction_vectorcall_NOARGS and _O, which check the keywords and the number
 * of arguments before the call, with the same messages. */
static PyValue
cfunction_value_vectorcall_checked(PyThreadState *tstate, PyObject *func,
                                   const PyValue *args, size_t nargsf,
                                   PyObject *kwnames, Py_ssize_t expected)
{
    if (cfunction_check_kwargs(tstate, func, kwnames)) {
        return PyValue_NULL;
    }
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    if (nargs != expected) {
        PyObject *funcstr = _PyObject_FunctionStr(func);
        if (funcstr != NULL) {
            _PyErr_Format(tstate, PyExc_TypeError,
                          expected == 0
                          ? "%U takes no arguments (%zd given)"
                          : "%U takes exactly one argument (%zd given)",
                          funcstr, nargs);
            Py_DECREF(funcstr);
        }
        return PyValue_NULL;
    }
    return cfunction_value_call(tstate, func, args, nargsf, kwnames);
}

static PyValue
cfunction_value_vectorcall_NOARGS(PyThreadState *tstate, PyObject *func,
                                  const PyValue *args, size_t nargsf,
                                  PyObject *kwnames)
{
    return cfunction_value_vectorcall_checked(tstate, func, args, nargsf,
                                              kwnames, 0);
}

static PyValue
cfunction_value_vectorcall_O(PyThreadState *tstate, PyObject *func,
                             const PyValue *args, size_t nargsf,
                             PyObject *kwnames)
{
    return cfunction_value_vectorcall_checked(tstate, func, args, nargsf,
                                              kwnames, 1);
}
