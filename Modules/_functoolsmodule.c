#ifndef Py_BUILD_CORE_BUILTIN
#  define Py_BUILD_CORE_MODULE 1
#endif
#define Py_VALUE_CORE 1
#include "Python.h"
#include "pycore_call.h"          // _PyObject_CallNoArgs()
#include "pycore_dict.h"          // _PyDict_Pop_KnownHash()
#include "pycore_finalizer_queue.h" // _PyObject_DecRefDraining(), _PyObject_XDecRefDraining()
#include "pycore_long.h"          // _PyLong_GetZero()
#include "pycore_modsupport.h"    // _PyArg_CheckPositional()
#include "pycore_moduleobject.h"  // _PyModule_GetState()
#include "pycore_object.h"        // _PyObject_GC_TRACK
#include "pycore_pyatomic_ft_wrappers.h"
#include "pycore_pystate.h"       // _PyThreadState_GET()
#include "pycore_slots.h"         // _Py_value_call
#include "pycore_tuple.h"         // _PyTuple_Recycle()
#include "pycore_value_slots.h"// _PyValue_FromObjectResult()
#include "pycore_weakref.h"       // FT_CLEAR_WEAKREFS()
#include "pycore_value.h"         // PyValue
#include "pycore_value_api.h"     // _PyValue_AsObjectAt()
#include "pycore_value_call.h"    // _PyValue_Vectorcall()
#include "pycore_value_ops.h"     // _PyValue_RichCompare()


#include "clinic/_functoolsmodule.c.h"
/*[clinic input]
value_emission
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=eb7b17088bfd7215]*/

/*[clinic input]
module _functools
class _functools._lru_cache_wrapper "PyObject *" "&lru_cache_type_spec"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=bece4053896b09c0]*/

/* _functools module written and maintained
   by Hye-Shik Chang <perky@FreeBSD.org>
   with adaptations by Raymond Hettinger <python@rcn.com>
   Copyright (c) 2004 Python Software Foundation.
   All rights reserved.
*/

typedef struct _functools_state {
    /* this object is used delimit args and keywords in the cache keys */
    PyObject *kwd_mark;
    PyTypeObject *placeholder_type;
    PyObject *placeholder;  // strong reference (singleton)
    PyTypeObject *partial_type;
    PyTypeObject *keyobject_type;
    PyTypeObject *lru_list_elem_type;
} _functools_state;

static inline _functools_state *
get_functools_state(PyObject *module)
{
    void *state = _PyModule_GetState(module);
    assert(state != NULL);
    return (_functools_state *)state;
}

/* partial object **********************************************************/


// The 'Placeholder' singleton indicates which formal positional
// parameters are to be bound first when using a 'partial' object.

typedef struct {
    PyObject_HEAD
} placeholderobject;

static inline _functools_state *
get_functools_state_by_type(PyTypeObject *type);

PyDoc_STRVAR(placeholder_doc,
"The type of the Placeholder singleton.\n\n"
"Used as a placeholder for partial arguments.");

static PyObject *
placeholder_repr(PyObject *op)
{
    return PyUnicode_FromString("Placeholder");
}

static PyObject *
placeholder_reduce(PyObject *op, PyObject *Py_UNUSED(ignored))
{
    return PyUnicode_FromString("Placeholder");
}

static PyMethodDef placeholder_methods[] = {
    {"__reduce__", placeholder_reduce, METH_NOARGS, NULL},
    {NULL, NULL}
};

static void
placeholder_dealloc(PyObject* self)
{
    PyObject_GC_UnTrack(self);
    PyTypeObject *tp = Py_TYPE(self);
    tp->tp_free((PyObject*)self);
    Py_DECREF(tp);
}

static PyObject *
placeholder_new(PyTypeObject *type, PyObject *args, PyObject *kwargs)
{
    if (PyTuple_GET_SIZE(args) || (kwargs && PyDict_GET_SIZE(kwargs))) {
        PyErr_SetString(PyExc_TypeError, "PlaceholderType takes no arguments");
        return NULL;
    }
    _functools_state *state = get_functools_state_by_type(type);
    if (state->placeholder != NULL) {
        return Py_NewRef(state->placeholder);
    }

    PyObject *placeholder = PyType_GenericNew(type, NULL, NULL);
    if (placeholder == NULL) {
        return NULL;
    }

    if (state->placeholder == NULL) {
        state->placeholder = Py_NewRef(placeholder);
    }
    return placeholder;
}

static PyType_Slot placeholder_type_slots[] = {
    {Py_tp_dealloc, placeholder_dealloc},
    {Py_tp_repr, placeholder_repr},
    {Py_tp_doc, (void *)placeholder_doc},
    {Py_tp_methods, placeholder_methods},
    {Py_tp_new, placeholder_new},
    {Py_tp_traverse, _PyObject_VisitType},
    {0, 0}
};

static PyType_Spec placeholder_type_spec = {
    .name = "functools._PlaceholderType",
    .basicsize = sizeof(placeholderobject),
    .flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_IMMUTABLETYPE | Py_TPFLAGS_HAVE_GC,
    .slots = placeholder_type_slots
};


typedef struct {
    PyObject_HEAD
    PyObject *fn;
    PyObject *args;
    PyObject *kw;
    PyObject *dict;        /* __dict__ */
    PyObject *weakreflist; /* List of weak references */
    PyObject *placeholder; /* Placeholder for positional arguments */
    Py_ssize_t phcount;    /* Number of placeholders */
    vectorcallfunc vectorcall;
    _Py_vectorcallvaluefunc value_vectorcall;
} partialobject;

// cast a PyObject pointer PTR to a partialobject pointer (no type checks)
#define partialobject_CAST(op)  ((partialobject *)(op))

static void partial_setvectorcall(partialobject *pto);
static struct PyModuleDef _functools_module;
static PyObject *
partial_call(PyObject *pto, PyObject *args, PyObject *kwargs);

static inline _functools_state *
get_functools_state_by_type(PyTypeObject *type)
{
    PyObject *module = PyType_GetModuleByDef(type, &_functools_module);
    if (module == NULL) {
        return NULL;
    }
    return get_functools_state(module);
}

// Not converted to argument clinic, because of `*args, **kwargs` arguments.
static PyObject *
partial_new(PyTypeObject *type, PyObject *args, PyObject *kw)
{
    PyObject *func, *pto_args, *new_args, *pto_kw, *phold;
    partialobject *pto;
    Py_ssize_t pto_phcount = 0;
    Py_ssize_t new_nargs = PyTuple_GET_SIZE(args) - 1;

    if (new_nargs < 0) {
        PyErr_SetString(PyExc_TypeError,
                        "type 'partial' takes at least one argument");
        return NULL;
    }
    PyValue func_value = PyTuple_GetValue(args, 0);
    if (PyValue_IsNull(func_value)) {
        return NULL;
    }
    /* A callable is never an inline scalar, and args keeps it alive. */
    if (!(PyValue_IsObject(func_value)
          && PyCallable_Check(PyValue_AsKnownObjectBorrow(func_value)))) {
        PyValue_CLOSE(func_value);
        PyErr_SetString(PyExc_TypeError,
                        "the first argument must be callable");
        return NULL;
    }
    func = PyValue_AsKnownObjectBorrow(func_value);
    PyValue_CLOSE(func_value);

    _functools_state *state = get_functools_state_by_type(type);
    if (state == NULL) {
        return NULL;
    }
    phold = state->placeholder;

    /* Placeholder restrictions */
    if (new_nargs) {
        PyValueBorrow last = PyTuple_GET_VALUE(args, new_nargs);
        if (PyValue_IsObject(last) && PyValue_AsKnownObjectBorrow(last) == phold) {
            PyErr_SetString(PyExc_TypeError,
                            "trailing Placeholders are not allowed");
            return NULL;
        }
    }

    /* keyword Placeholder prohibition */
    if (kw != NULL) {
        PyValue val;
        Py_ssize_t pos = 0;
        int status;
        while ((status = PyDict_NextValue(kw, &pos, NULL, &val)) > 0) {
            int is_phold = (PyValue_IsObject(val)
                            && PyValue_AsKnownObjectBorrow(val) == phold);
            PyValue_CLOSE(val);
            if (is_phold) {
                PyErr_SetString(PyExc_TypeError,
                                "Placeholder cannot be passed as a keyword argument");
                return NULL;
            }
        }
        if (status < 0) {
            return NULL;
        }
    }

    /* check wrapped function / object */
    pto_args = pto_kw = NULL;
    int res = PyObject_TypeCheck(func, state->partial_type);
    if (res == -1) {
        return NULL;
    }
    if (res == 1) {
        // We can use its underlying function directly and merge the arguments.
        partialobject *part = (partialobject *)func;
        if (part->dict == NULL) {
            pto_args = part->args;
            pto_kw = part->kw;
            func = part->fn;
            pto_phcount = part->phcount;
            assert(PyTuple_Check(pto_args));
            assert(PyDict_Check(pto_kw));
        }
    }

    /* create partialobject structure */
    pto = (partialobject *)type->tp_alloc(type, 0);
    if (pto == NULL)
        return NULL;

    pto->fn = Py_NewRef(func);
    pto->placeholder = phold;

    new_args = PyTuple_GetSlice(args, 1, new_nargs + 1);
    if (new_args == NULL) {
        Py_DECREF(pto);
        return NULL;
    }

    /* Count placeholders */
    Py_ssize_t phcount = 0;
    for (Py_ssize_t i = 0; i < new_nargs - 1; i++) {
        PyValueBorrow item = PyTuple_GET_VALUE(new_args, i);
        if (PyValue_IsObject(item) && PyValue_AsKnownObjectBorrow(item) == phold) {
            phcount++;
        }
    }
    /* merge args with args of `func` which is `partial` */
    if (pto_phcount > 0 && new_nargs > 0) {
        Py_ssize_t npargs = PyTuple_GET_SIZE(pto_args);
        Py_ssize_t tot_nargs = npargs;
        if (new_nargs > pto_phcount) {
            tot_nargs += new_nargs - pto_phcount;
        }
        PyValue item;
        PyObject *tot_args = PyTuple_New(tot_nargs);
        if (tot_args == NULL) {
            Py_DECREF(new_args);
            Py_DECREF(pto);
            return NULL;
        }
        for (Py_ssize_t i = 0, j = 0; i < tot_nargs; i++) {
            if (i < npargs) {
                item = PyTuple_GetValue(pto_args, i);
                if (!PyValue_IsNull(item) && j < new_nargs
                    && PyValue_IsObject(item)
                    && PyValue_AsKnownObjectBorrow(item) == phold) {
                    PyValue_CLOSE(item);
                    item = PyTuple_GetValue(new_args, j);
                    j++;
                    pto_phcount--;
                }
            }
            else {
                item = PyTuple_GetValue(new_args, j);
                j++;
            }
            if (PyValue_IsNull(item)) {
                Py_DECREF(tot_args);
                Py_DECREF(new_args);
                Py_DECREF(pto);
                return NULL;
            }
            PyTuple_SET_VALUE(tot_args, i, item);
        }
        pto->args = tot_args;
        pto->phcount = pto_phcount + phcount;
        Py_DECREF(new_args);
    }
    else if (pto_args == NULL) {
        pto->args = new_args;
        pto->phcount = phcount;
    }
    else {
        PyValue item_v = _PyValue_SequenceConcat(PyValue_FromObjectBorrow(pto_args), PyValue_FromObjectBorrow(new_args));
        pto->args = PyValue_IsNull(item_v) ? NULL : _PyValue_AsObjectStealAt(item_v, BOX_SITE_TUPLE);
        pto->phcount = pto_phcount + phcount;
        Py_DECREF(new_args);
        if (pto->args == NULL) {
            Py_DECREF(pto);
            return NULL;
        }
        assert(PyTuple_Check(pto->args));
    }

    if (pto_kw == NULL || PyDict_GET_SIZE(pto_kw) == 0) {
        if (kw == NULL) {
            pto->kw = PyDict_New();
        }
        else if (_PyObject_IsUniquelyReferenced(kw)) {
            pto->kw = Py_NewRef(kw);
        }
        else {
            pto->kw = PyDict_Copy(kw);
        }
    }
    else {
        pto->kw = PyDict_Copy(pto_kw);
        if (kw != NULL && pto->kw != NULL) {
            if (PyDict_Merge(pto->kw, kw, 1) != 0) {
                Py_DECREF(pto);
                return NULL;
            }
        }
    }
    if (pto->kw == NULL) {
        Py_DECREF(pto);
        return NULL;
    }

    partial_setvectorcall(pto);
    return (PyObject *)pto;
}

static int
partial_clear(PyObject *self)
{
    partialobject *pto = partialobject_CAST(self);
    Py_CLEAR(pto->fn);
    Py_CLEAR(pto->args);
    Py_CLEAR(pto->kw);
    Py_CLEAR(pto->dict);
    return 0;
}

static int
partial_traverse(PyObject *self, visitproc visit, void *arg)
{
    partialobject *pto = partialobject_CAST(self);
    Py_VISIT(Py_TYPE(pto));
    Py_VISIT(pto->fn);
    Py_VISIT(pto->args);
    Py_VISIT(pto->kw);
    Py_VISIT(pto->dict);
    return 0;
}

static void
partial_dealloc(PyObject *self)
{
    PyTypeObject *tp = Py_TYPE(self);
    /* bpo-31095: UnTrack is needed before calling any callbacks */
    PyObject_GC_UnTrack(self);
    FT_CLEAR_WEAKREFS(self, partialobject_CAST(self)->weakreflist);
    (void)partial_clear(self);
    tp->tp_free(self);
    Py_DECREF(tp);
}

static PyObject *
partial_descr_get(PyObject *self, PyObject *obj, PyObject *type)
{
    if (obj == Py_None || obj == NULL) {
        return Py_NewRef(self);
    }
    return PyMethod_New(self, obj);
}

static int
partial_merge_call_args(partialobject *pto, PyObject *args, PyObject *kwargs,
                        PyObject **tot_args_out, PyObject **tot_kw_out);
static PyObject *
partial_call(PyObject *self, PyObject *args, PyObject *kwargs);

static int
is_operator_call_fn(PyObject *fn)
{
    if (!PyCFunction_CheckExact(fn) ||
        _PyCFunction_GET_RAW_FLAGS(fn) != (METH_VALUE | METH_KEYWORDS)) {
        return 0;
    }
    PyValueBorrow self_v = _PyCFunction_GET_SELF_VALUE(fn);
    if (PyValue_IsNull(self_v) || !PyValue_IsObject(self_v)) {
        return 0;
    }
    PyObject *self = PyValue_AsKnownObjectBorrow(self_v);
    if (!PyModule_Check(self)) {
        return 0;
    }
    PyModuleDef *def = PyModule_GetDef(self);
    if (def == NULL || def->m_name == NULL || strcmp(def->m_name, "_operator") != 0) {
        return 0;
    }
    const char *name = ((PyCFunctionObject *)fn)->m_ml->ml_name;
    return name != NULL && strcmp(name, "call") == 0;
}

static int
unwrap_operator_call_non_str_kw(PyThreadState *tstate,
                                PyObject **cur_fn, PyObject **cur_args)
{
    Py_ssize_t nargs = PyTuple_GET_SIZE(*cur_args);
    if (!_PyArg_CheckPositional("call", nargs, 1, PY_SSIZE_T_MAX)) {
        return -1;
    }
    PyValue target_v = PyTuple_GetValue(*cur_args, 0);
    if (PyValue_IsNull(target_v)) {
        return -1;
    }
    if (!PyValue_IsObject(target_v)) {
        (void)_PyValue_NotCallable(tstate, PyValue_Borrow(target_v));
        PyValue_CLOSE(target_v);
        return -1;
    }
    PyObject *next_fn = PyValue_AsKnownObjectSteal(target_v);
    PyObject *next_args = PyTuple_GetSlice(*cur_args, 1, nargs);
    if (next_args == NULL) {
        Py_DECREF(next_fn);
        return -1;
    }
    Py_SETREF(*cur_fn, next_fn);
    Py_SETREF(*cur_args, next_args);
    return 0;
}

static int
unwrap_bound_method_non_str_kw(PyObject **cur_fn, PyObject **cur_args)
{
    PyValueBorrow self_v = _PyMethod_GET_SELF_VALUE(*cur_fn);
    PyObject *func_obj = PyMethod_GET_FUNCTION(*cur_fn);
    Py_ssize_t nargs = PyTuple_GET_SIZE(*cur_args);
    PyObject *next_args = PyTuple_New(nargs + 1);
    if (next_args == NULL) {
        return -1;
    }
    PyTuple_SET_VALUE(next_args, 0, PyValue_DUP(self_v));
    for (Py_ssize_t i = 0; i < nargs; i++) {
        PyValue item = PyTuple_GetValue(*cur_args, i);
        if (PyValue_IsNull(item)) {
            Py_DECREF(next_args);
            return -1;
        }
        PyTuple_SET_VALUE(next_args, i + 1, item);
    }
    Py_SETREF(*cur_fn, Py_NewRef(func_obj));
    Py_SETREF(*cur_args, next_args);
    return 0;
}

static PyObject *
call_method_descr_non_str_kw(PyObject *fn, PyObject *tot_args, PyObject *tot_kw)
{
    Py_ssize_t nargs = PyTuple_GET_SIZE(tot_args);
    if (nargs == 0) {
        return PyObject_Call(fn, tot_args, NULL);
    }
    PyValue self_v = PyTuple_GetValue(tot_args, 0);
    if (PyValue_IsNull(self_v)) {
        return NULL;
    }
    PyObject *self_obj = _PyValue_AsObjectStealAt(self_v, BOX_SITE_CALL);
    if (self_obj == NULL) {
        return NULL;
    }
    PyObject *bound = Py_TYPE(fn)->tp_descr_get(
        fn, self_obj, (PyObject *)Py_TYPE(self_obj));
    Py_DECREF(self_obj);
    if (bound == NULL) {
        return NULL;
    }
    PyObject *rest = PyTuple_GetSlice(tot_args, 1, nargs);
    if (rest == NULL) {
        Py_DECREF(bound);
        return NULL;
    }
    PyObject *res = PyObject_Call(bound, rest, tot_kw);
    Py_DECREF(rest);
    Py_DECREF(bound);
    return res;
}

static PyObject *
call_leaf_non_str_kw(PyObject *fn, PyObject *tot_args, PyObject *tot_kw)
{
    if (fn == (PyObject *)&PyDict_Type) {
        PyObject *d = PyObject_Call(fn, tot_args, NULL);
        if (d != NULL && tot_kw != NULL && PyDict_Merge(d, tot_kw, 1) < 0) {
            Py_CLEAR(d);
        }
        return d;
    }
    if (fn == (PyObject *)&PyFrozenDict_Type) {
        if (!_PyArg_CheckPositional("frozendict",
                                    PyTuple_GET_SIZE(tot_args), 0, 1)) {
            return NULL;
        }
        PyObject *d = PyObject_Call((PyObject *)&PyDict_Type, tot_args, NULL);
        if (d == NULL) {
            return NULL;
        }
        if (tot_kw != NULL && PyDict_Merge(d, tot_kw, 1) < 0) {
            Py_DECREF(d);
            return NULL;
        }
        PyObject *fd = PyFrozenDict_New(d);
        Py_DECREF(d);
        return fd;
    }
    if (Py_IS_TYPE(fn, &PyMethodDescr_Type) &&
        (PyMethodDescr_GetFlags(fn) & (METH_VARARGS | METH_KEYWORDS)) ==
            (METH_VARARGS | METH_KEYWORDS))
    {
        return call_method_descr_non_str_kw(fn, tot_args, tot_kw);
    }
    return PyObject_Call(fn, tot_args, tot_kw);
}

/* Forward a partial_vectorcall invocation whose stored partial.keywords holds
 * non-str keys (and thus cannot be placed in vectorcall kwnames without
 * violating PyJIT's object/str kwnames invariant) while matching upstream
 * CPython's partial_vectorcall behavior through forwarding wrappers (nested
 * non-flattened partials, operator.call, bound methods, GenericAlias) and
 * targets (dict, frozendict, METH_VARARGS|METH_KEYWORDS method descriptors). */
static PyObject *
call_partial_vectorcall_non_str_kw(PyObject *fn, PyObject *tot_args,
                                   PyObject *tot_kw)
{
    PyThreadState *tstate = _PyThreadState_GET();
    PyObject *cur_fn = Py_NewRef(fn);
    PyObject *cur_args = Py_NewRef(tot_args);
    PyObject *cur_kw = Py_XNewRef(tot_kw);
    PyObject *res = NULL;
    Py_ssize_t depth = 0;

    for (;;) {
        if (is_operator_call_fn(cur_fn)) {
            if (unwrap_operator_call_non_str_kw(tstate, &cur_fn, &cur_args) < 0) {
                goto done;
            }
        }
        else if (Py_TYPE(cur_fn)->tp_call == partial_call) {
            partialobject *inner = partialobject_CAST(cur_fn);
            PyObject *next_args = NULL, *next_kw = NULL;
            if (partial_merge_call_args(inner, cur_args, cur_kw,
                                        &next_args, &next_kw) < 0) {
                goto done;
            }
            PyObject *next_fn = Py_NewRef(inner->fn);
            Py_SETREF(cur_fn, next_fn);
            Py_SETREF(cur_args, next_args);
            Py_XSETREF(cur_kw, next_kw);
        }
        else if (PyMethod_Check(cur_fn)) {
            if (unwrap_bound_method_non_str_kw(&cur_fn, &cur_args) < 0) {
                goto done;
            }
        }
        else if (Py_IS_TYPE(cur_fn, &Py_GenericAliasType)) {
            PyObject *origin = PyObject_GetAttrString(cur_fn, "__origin__");
            if (origin == NULL) {
                goto done;
            }
            if (_Py_EnterRecursiveCallTstate(tstate, " while calling a Python object")) {
                Py_DECREF(origin);
                goto done;
            }
            res = call_partial_vectorcall_non_str_kw(origin, cur_args, cur_kw);
            _Py_LeaveRecursiveCallTstate(tstate);
            Py_DECREF(origin);
            if (res != NULL && PyObject_SetAttrString(res, "__orig_class__", cur_fn) < 0) {
                if (PyErr_ExceptionMatches(PyExc_AttributeError) ||
                    PyErr_ExceptionMatches(PyExc_TypeError)) {
                    PyErr_Clear();
                }
                else {
                    Py_CLEAR(res);
                }
            }
            goto done;
        }
        else {
            res = call_leaf_non_str_kw(cur_fn, cur_args, cur_kw);
            goto done;
        }
        if (_Py_EnterRecursiveCallTstate(tstate, " while calling a Python object")) {
            goto done;
        }
        depth++;
    }

 done:
    while (depth-- > 0) {
        _Py_LeaveRecursiveCallTstate(tstate);
    }
    Py_DECREF(cur_fn);
    Py_DECREF(cur_args);
    Py_XDECREF(cur_kw);
    return res;
}

/* The call of a partial: the value vectorcall, which the object vectorcall
 * reaches through _PyValue_VectorcallThunk. The stack holds an owner of each
 * argument, and the callee gets the words without a box. */
static PyValue
partial_vectorcall(PyThreadState *tstate, PyObject *self,
                   const PyValue *args, size_t nargsf, PyObject *kwnames)
{
    partialobject *pto = partialobject_CAST(self);
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);

    /* Placeholder check */
    Py_ssize_t pto_phcount = pto->phcount;
    if (nargs < pto_phcount) {
        PyErr_Format(PyExc_TypeError,
                     "missing positional arguments in 'partial' call; "
                     "expected at least %zd, got %zd", pto_phcount, nargs);
        return PyValue_NULL;
    }

    PyValue result = PyValue_NULL;
    PyObject *partial_function = Py_NewRef(pto->fn);
    PyObject *partial_args = Py_NewRef(pto->args);
    PyObject *partial_keywords = Py_NewRef(pto->kw);

    Py_ssize_t pto_nargs = PyTuple_GET_SIZE(partial_args);
    Py_ssize_t pto_nkwds = PyDict_GET_SIZE(partial_keywords);
    Py_ssize_t nkwds = kwnames == NULL ? 0 : PyTuple_GET_SIZE(kwnames);

    /* Special cases */
    if (!pto_nkwds) {
        /* Use PY_VECTORCALL_ARGUMENTS_OFFSET to prepend a single
         * positional argument. */
        if (pto_nargs == 1 && (nargsf & PY_VECTORCALL_ARGUMENTS_OFFSET)) {
            result = _PyValue_VectorcallPrepend(
                tstate, PyValue_FromObjectBorrow(partial_function),
                PyTuple_GET_VALUE(partial_args, 0), args, nargsf, kwnames);
            goto done;
        }
    }

    /* Total sizes */
    Py_ssize_t tot_nargs = pto_nargs + nargs - pto_phcount;
    Py_ssize_t tot_nkwds = pto_nkwds + nkwds;
    Py_ssize_t tot_nargskw = tot_nargs + tot_nkwds;

    PyObject *pto_kw_merged = NULL;  // pto_kw with duplicates merged (if any)
    PyObject *tot_kwnames;

    /* Allocate Stack
     * Note, _PY_FASTCALL_SMALL_STACK is optimal for positional only
     * This case might have keyword arguments
     *  furthermore, it might use extra stack space for temporary key storage
     *  thus, double small_stack size is used, which is 10 * 8 = 80 bytes */
    PyValue small_stack[_PY_FASTCALL_SMALL_STACK * 2];
    PyValue *tmp_stack, *stack;
    Py_ssize_t init_stack_size = tot_nargskw;
    if (pto_nkwds) {
        // If pto_nkwds, allocate additional space for temporary new keys
        init_stack_size += nkwds;
    }
    if (init_stack_size <= (Py_ssize_t)Py_ARRAY_LENGTH(small_stack)) {
        stack = small_stack;
    }
    else {
        stack = PyMem_Malloc(init_stack_size * sizeof(PyValue));
        if (stack == NULL) {
            PyErr_NoMemory();
            goto done;
        }
    }

    /* The stack owns each of its first nstack entries; until the tail keys
     * move into tot_kwnames, nstack also covers their temporary slots. */
    Py_ssize_t nstack = init_stack_size;
    for (Py_ssize_t i = 0; i < nstack; i++) {
        stack[i] = PyValue_NULL;
    }

    /* Copy keywords to stack */
    if (!pto_nkwds) {
        tot_kwnames = kwnames;
        if (nkwds) {
            /* if !pto_nkwds & nkwds, then simply append kw */
            for (Py_ssize_t i = 0; i < nkwds; i++) {
                stack[tot_nargs + i] = PyValue_DUP(PyValue_Borrow(args[nargs + i]));
            }
        }
    }
    else {
        /* stack is now         [<positionals>, <pto_kwds>, <kwds>, <kwds_keys>]
         * Will resize later to [<positionals>, <merged_kwds>] */

        /* Merge kw to pto_kw or add to tail (if not duplicate) */
        Py_ssize_t n_tail = 0;
        for (Py_ssize_t i = 0; i < nkwds; ++i) {
            PyValue key = PyTuple_GetValue(kwnames, i);
            if (PyValue_IsNull(key)) {
                Py_XDECREF(pto_kw_merged);
                goto clean_stack;
            }
            PyValueBorrow val = PyValue_Borrow(args[nargs + i]);
            int contains = PyDict_ContainsValue(partial_keywords, key);
            if (contains < 0) {
                PyValue_CLOSE(key);
                Py_XDECREF(pto_kw_merged);
                goto clean_stack;
            }
            else if (contains == 1) {
                if (pto_kw_merged == NULL) {
                    pto_kw_merged = PyDict_Copy(partial_keywords);
                    if (pto_kw_merged == NULL) {
                        PyValue_CLOSE(key);
                        goto clean_stack;
                    }
                }
                int err = PyDict_SetValue(pto_kw_merged, key, val);
                PyValue_CLOSE(key);
                if (err < 0) {
                    Py_DECREF(pto_kw_merged);
                    goto clean_stack;
                }
            }
            else {
                /* Copy keyword tail to stack */
                stack[tot_nargs + pto_nkwds + n_tail] = PyValue_DUP(val);
                stack[tot_nargskw + n_tail] = key;
                n_tail++;
            }
        }
        Py_ssize_t n_merges = nkwds - n_tail;

        /* Create total kwnames */
        tot_kwnames = PyTuple_New(tot_nkwds - n_merges);
        if (tot_kwnames == NULL) {
            Py_XDECREF(pto_kw_merged);
            goto clean_stack;
        }
        for (Py_ssize_t i = 0; i < n_tail; ++i) {
            /* The tuple takes over the owned key. */
            PyTuple_SET_VALUE(tot_kwnames, pto_nkwds + i,
                              stack[tot_nargskw + i]);
            stack[tot_nargskw + i] = PyValue_NULL;
        }
        nstack = tot_nargskw - n_merges;

        /* Copy pto_keywords with overlapping call keywords merged
         * Note, tail is already coppied. */
        Py_ssize_t pos = 0, i = 0;
        PyObject *keyword_dict = n_merges ? pto_kw_merged : partial_keywords;
        int status;
        int has_non_str_key = 0;
        Py_BEGIN_CRITICAL_SECTION(keyword_dict);
        PyValue key_value, val_value;
        while ((status = PyDict_NextValue(keyword_dict, &pos, &key_value, &val_value)) > 0) {
            assert(i < pto_nkwds);
            if (!PyValue_IsObject(key_value) ||
                !PyUnicode_Check(PyValue_AsKnownObjectBorrow(key_value))) {
                has_non_str_key = 1;
                PyValue_CLOSE(key_value);
                PyValue_CLOSE(val_value);
                break;
            }
            PyTuple_SET_VALUE(tot_kwnames, i, key_value);
            stack[tot_nargs + i] = val_value;
            i++;
        }
        Py_END_CRITICAL_SECTION();
        Py_XDECREF(pto_kw_merged);
        if (has_non_str_key) {
            Py_DECREF(tot_kwnames);
            /* Vectorcall kwnames require str objects; merge into (tot_args,
             * tot_kw) and dispatch matching upstream partial_vectorcall
             * semantics for dict, frozendict, and VARARGS|KEYWORDS descr. */
            PyObject *args_tuple = _PyTuple_FromValueArray(args, nargs);
            if (args_tuple == NULL) {
                goto clean_stack;
            }
            PyObject *kw_dict = NULL;
            if (nkwds != 0) {
                kw_dict = _PyValue_StackAsDict(args + nargs, kwnames);
                if (kw_dict == NULL) {
                    Py_DECREF(args_tuple);
                    goto clean_stack;
                }
            }
            PyObject *tot_args = NULL;
            PyObject *tot_kw = NULL;
            PyObject *obj_res = NULL;
            if (partial_merge_call_args(pto, args_tuple, kw_dict,
                                        &tot_args, &tot_kw) == 0) {
                obj_res = call_partial_vectorcall_non_str_kw(
                    partial_function, tot_args, tot_kw);
                Py_DECREF(tot_args);
                Py_XDECREF(tot_kw);
            }
            Py_XDECREF(kw_dict);
            Py_DECREF(args_tuple);
            result = _PyValue_FromObjectResult(obj_res);
            goto clean_stack;
        }
        if (status < 0) {
            Py_DECREF(tot_kwnames);
            goto clean_stack;
        }
        assert(i == pto_nkwds);

        /* Resize Stack if the removing overallocation saves some noticable memory
         * NOTE: This whole block can be removed without breaking anything */
        Py_ssize_t noveralloc = n_merges + nkwds;
        if (stack != small_stack && noveralloc > 6 && noveralloc > init_stack_size / 10) {
            tmp_stack = PyMem_Realloc(stack, (tot_nargskw - n_merges) * sizeof(PyValue));
            if (tmp_stack == NULL) {
                Py_DECREF(tot_kwnames);
                PyErr_NoMemory();
                goto clean_stack;
            }
            stack = tmp_stack;
        }
    }

    /* Copy Positionals to stack */
    if (pto_phcount) {
        Py_ssize_t j = 0;       // New args index
        for (Py_ssize_t i = 0; i < pto_nargs; i++) {
            PyValue item = PyTuple_GetValue(partial_args, i);
            if (PyValue_IsNull(item)) {
                goto clean_kwnames;
            }
            if (PyValue_IsObject(item)
                && PyValue_AsKnownObjectBorrow(item) == pto->placeholder)
            {
                PyValue_CLOSE(item);
                item = PyValue_DUP(PyValue_Borrow(args[j]));
                j += 1;
            }
            stack[i] = item;
        }
        assert(j == pto_phcount);
        /* Add remaining args from new_args */
        if (nargs > pto_phcount) {
            for (Py_ssize_t i = j; i < nargs; i++) {
                stack[pto_nargs + i - j] = PyValue_DUP(PyValue_Borrow(args[i]));
            }
        }
    }
    else {
        for (Py_ssize_t i = 0; i < pto_nargs; i++) {
            stack[i] = PyTuple_GetValue(partial_args, i);
            if (PyValue_IsNull(stack[i])) {
                goto clean_kwnames;
            }
        }
        for (Py_ssize_t i = 0; i < nargs; i++) {
            stack[pto_nargs + i] = PyValue_DUP(PyValue_Borrow(args[i]));
        }
    }

    result = _PyValue_VectorcallTstate(tstate,
                                       PyValue_FromObjectBorrow(partial_function),
                                       stack, tot_nargs, tot_kwnames);

 clean_kwnames:
    if (pto_nkwds) {
        Py_DECREF(tot_kwnames);
    }

 clean_stack:
    for (Py_ssize_t i = 0; i < nstack; i++) {
        PyValue_XCLOSE(stack[i]);
    }
    if (stack != small_stack) {
        PyMem_Free(stack);
    }

 done:
    Py_DECREF(partial_function);
    Py_DECREF(partial_args);
    Py_DECREF(partial_keywords);
    return result;
}

/* Set pto->vectorcall depending on the parameters of the partial object */
static void
partial_setvectorcall(partialobject *pto)
{
    if (PyVectorcall_Function(pto->fn) == NULL) {
        /* Don't use vectorcall if the underlying function doesn't support it */
        pto->vectorcall = NULL;
        pto->value_vectorcall = NULL;
    }
    /* We could have a special case if there are no arguments,
     * but that is unlikely (why use partial without arguments?),
     * so we don't optimize that */
    else {
        pto->value_vectorcall = partial_vectorcall;
        pto->vectorcall = _PyValue_VectorcallThunk;
    }
}


static int
partial_merge_call_args(partialobject *pto, PyObject *args, PyObject *kwargs,
                        PyObject **tot_args_out, PyObject **tot_kw_out)
{
    assert(PyCallable_Check(pto->fn));
    assert(PyTuple_Check(pto->args));
    assert(PyDict_Check(pto->kw));

    Py_ssize_t nargs = PyTuple_GET_SIZE(args);
    Py_ssize_t pto_phcount = pto->phcount;
    if (nargs < pto_phcount) {
        PyErr_Format(PyExc_TypeError,
                     "missing positional arguments in 'partial' call; "
                     "expected at least %zd, got %zd", pto_phcount, nargs);
        return -1;
    }

    /* Merge keywords */
    PyObject *tot_kw;
    if (PyDict_GET_SIZE(pto->kw) == 0) {
        /* kwargs can be NULL */
        tot_kw = Py_XNewRef(kwargs);
    }
    else {
        /* bpo-27840, bpo-29318: dictionary of keyword parameters must be
           copied, because a function using "**kwargs" can modify the
           dictionary. */
        tot_kw = PyDict_Copy(pto->kw);
        if (tot_kw == NULL) {
            return -1;
        }

        if (kwargs != NULL) {
            if (PyDict_Merge(tot_kw, kwargs, 1) != 0) {
                Py_DECREF(tot_kw);
                return -1;
            }
        }
    }

    /* Merge positional arguments */
    PyObject *tot_args;
    if (pto_phcount) {
        Py_ssize_t pto_nargs = PyTuple_GET_SIZE(pto->args);
        Py_ssize_t tot_nargs = pto_nargs + nargs - pto_phcount;
        assert(tot_nargs >= 0);
        tot_args = PyTuple_New(tot_nargs);
        if (tot_args == NULL) {
            Py_XDECREF(tot_kw);
            return -1;
        }
        PyObject *pto_args = pto->args;
        PyValue item;
        Py_ssize_t j = 0;   // New args index
        for (Py_ssize_t i = 0; i < pto_nargs; i++) {
            item = PyTuple_GetValue(pto_args, i);
            if (!PyValue_IsNull(item) && PyValue_IsObject(item)
                && PyValue_AsKnownObjectBorrow(item) == pto->placeholder) {
                PyValue_CLOSE(item);
                item = PyTuple_GetValue(args, j);
                j += 1;
            }
            if (PyValue_IsNull(item)) {
                Py_DECREF(tot_args);
                Py_XDECREF(tot_kw);
                return -1;
            }
            PyTuple_SET_VALUE(tot_args, i, item);
        }
        assert(j == pto_phcount);
        for (Py_ssize_t i = pto_nargs; i < tot_nargs; i++) {
            item = PyTuple_GetValue(args, j);
            if (PyValue_IsNull(item)) {
                Py_DECREF(tot_args);
                Py_XDECREF(tot_kw);
                return -1;
            }
            PyTuple_SET_VALUE(tot_args, i, item);
            j += 1;
        }
    }
    else {
        /* Note: tupleconcat() is optimized for empty tuples */
        PyValue tot_args_v = _PyValue_SequenceConcat(PyValue_FromObjectBorrow(pto->args), PyValue_FromObjectBorrow(args));
        tot_args = PyValue_IsNull(tot_args_v) ? NULL : _PyValue_AsObjectStealAt(tot_args_v, BOX_SITE_TUPLE);
        if (tot_args == NULL) {
            Py_XDECREF(tot_kw);
            return -1;
        }
    }

    *tot_args_out = tot_args;
    *tot_kw_out = tot_kw;
    return 0;
}

// Not converted to argument clinic, because of `*args, **kwargs` arguments.
static PyObject *
partial_call(PyObject *self, PyObject *args, PyObject *kwargs)
{
    partialobject *pto = partialobject_CAST(self);
    PyObject *tot_args, *tot_kw;
    if (partial_merge_call_args(pto, args, kwargs, &tot_args, &tot_kw) < 0) {
        return NULL;
    }

    PyObject *res = PyObject_Call(pto->fn, tot_args, tot_kw);
    Py_DECREF(tot_args);
    Py_XDECREF(tot_kw);
    return res;
}

PyDoc_STRVAR(partial_doc,
"partial(func, /, *args, **keywords)\n--\n\n\
Create a new function with partial application of the given arguments\n\
and keywords.");

#define OFF(x) offsetof(partialobject, x)
static PyMemberDef partial_memberlist[] = {
    {"func",            _Py_T_OBJECT,       OFF(fn),        Py_READONLY,
     "function object to use in future partial calls"},
    {"args",            _Py_T_OBJECT,       OFF(args),      Py_READONLY,
     "tuple of arguments to future partial calls"},
    {"keywords",        _Py_T_OBJECT,       OFF(kw),        Py_READONLY,
     "dictionary of keyword arguments to future partial calls"},
    {"__weaklistoffset__", Py_T_PYSSIZET,
     offsetof(partialobject, weakreflist), Py_READONLY},
    {"__dictoffset__", Py_T_PYSSIZET,
     offsetof(partialobject, dict), Py_READONLY},
    {"__vectorcalloffset__", Py_T_PYSSIZET,
     offsetof(partialobject, vectorcall), Py_READONLY},
    {"__valuevectorcalloffset__", Py_T_PYSSIZET,
     offsetof(partialobject, value_vectorcall), Py_READONLY},
    {NULL}  /* Sentinel */
};

static PyGetSetDef partial_getsetlist[] = {
    {"__dict__", PyObject_GenericGetDict, PyObject_GenericSetDict},
    {NULL} /* Sentinel */
};

static PyObject *
partial_repr(PyObject *self)
{
    partialobject *pto = partialobject_CAST(self);
    PyObject *result = NULL;
    PyObject *arglist = NULL;
    PyObject *mod = NULL;
    PyObject *name = NULL;
    Py_ssize_t i, n;
    PyObject *key, *value;
    int status;

    status = Py_ReprEnter(self);
    if (status != 0) {
        if (status < 0) {
            return NULL;
        }
        return PyUnicode_FromString("...");
    }
    /* Reference arguments in case they change */
    PyObject *fn = Py_NewRef(pto->fn);
    PyObject *args = Py_NewRef(pto->args);
    PyObject *kw = Py_NewRef(pto->kw);
    assert(PyTuple_Check(args));
    assert(PyDict_Check(kw));

    arglist = Py_GetConstant(Py_CONSTANT_EMPTY_STR);
    if (arglist == NULL) {
        goto done;
    }
    /* Pack positional arguments */
    n = PyTuple_GET_SIZE(args);
    for (i = 0; i < n; i++) {
        PyValue arg_v = PyTuple_GetValue(args, i);
        PyObject *arg = PyValue_IsNull(arg_v) ? NULL : _PyValue_AsObjectStealAt(arg_v, BOX_SITE_TUPLE);
        if (arg == NULL) {
            goto done;
        }
        Py_SETREF(arglist, PyUnicode_FromFormat("%U, %R", arglist, arg));
        Py_DECREF(arg);
        if (arglist == NULL) {
            goto done;
        }
    }
    /* Pack keyword arguments */
    int error = 0;
    i = 0;
    Py_BEGIN_CRITICAL_SECTION(kw);
    PyValue key_value, value_value;
    while ((status = PyDict_NextValue(kw, &i, &key_value, &value_value)) > 0) {
        key = _PyValue_AsObjectStealAt(key_value, BOX_SITE_DICT);
        if (key == NULL) {
            PyValue_CLOSE(value_value);
            error = 1;
            break;
        }
        value = _PyValue_AsObjectStealAt(value_value, BOX_SITE_DICT);
        if (value == NULL) {
            Py_DECREF(key);
            error = 1;
            break;
        }
        /* The owned entry keeps key.__str__ from deleting the value. */
        Py_SETREF(arglist, PyUnicode_FromFormat("%U, %S=%R", arglist,
                                                key, value));
        Py_DECREF(key);
        Py_DECREF(value);
        if (arglist == NULL) {
            error = 1;
            break;
        }
    }
    if (status < 0) {
        error = 1;
    }
    Py_END_CRITICAL_SECTION();
    if (error) {
        goto done;
    }

    mod = PyType_GetModuleName(Py_TYPE(pto));
    if (mod == NULL) {
        goto done;
    }

    name = PyType_GetQualName(Py_TYPE(pto));
    if (name == NULL) {
        goto done;
    }

    result = PyUnicode_FromFormat("%S.%S(%R%U)", mod, name, fn, arglist);
done:
    Py_XDECREF(name);
    Py_XDECREF(mod);
    Py_XDECREF(arglist);
    Py_DECREF(fn);
    Py_DECREF(args);
    Py_DECREF(kw);
    Py_ReprLeave(self);
    return result;
}

/* Pickle strategy:
   __reduce__ by itself doesn't support getting kwargs in the unpickle
   operation so we define a __setstate__ that replaces all the information
   about the partial.  If we only replaced part of it someone would use
   it as a hook to do strange things.
 */

static PyObject *
partial_reduce(PyObject *self, PyObject *Py_UNUSED(args))
{
    partialobject *pto = partialobject_CAST(self);
    return Py_BuildValue("O(O)(OOOO)", Py_TYPE(pto), pto->fn, pto->fn,
                         pto->args, pto->kw,
                         pto->dict ? pto->dict : Py_None);
}

static PyObject *
partial_setstate(PyObject *self, PyObject *state)
{
    partialobject *pto = partialobject_CAST(self);
    PyObject *fn, *fnargs, *kw, *dict;

    if (!PyTuple_Check(state)) {
        PyErr_SetString(PyExc_TypeError, "invalid partial state");
        return NULL;
    }
    if (!PyArg_ParseTuple(state, "OOOO", &fn, &fnargs, &kw, &dict) ||
        !PyCallable_Check(fn) ||
        !PyTuple_Check(fnargs) ||
        (kw != Py_None && !PyDict_Check(kw)) ||
        (dict != Py_None && !PyDict_Check(dict)))
    {
        PyErr_SetString(PyExc_TypeError, "invalid partial state");
        return NULL;
    }

    Py_ssize_t nargs = PyTuple_GET_SIZE(fnargs);
    if (nargs) {
        PyValueBorrow last = PyTuple_GET_VALUE(fnargs, nargs - 1);
        if (PyValue_IsObject(last) &&
            PyValue_AsKnownObjectBorrow(last) == pto->placeholder) {
            PyErr_SetString(PyExc_TypeError,
                            "trailing Placeholders are not allowed");
            return NULL;
        }
    }
    /* Count placeholders */
    Py_ssize_t phcount = 0;
    for (Py_ssize_t i = 0; i < nargs - 1; i++) {
        PyValueBorrow item = PyTuple_GET_VALUE(fnargs, i);
        if (PyValue_IsObject(item) &&
            PyValue_AsKnownObjectBorrow(item) == pto->placeholder) {
            phcount++;
        }
    }

    if(!PyTuple_CheckExact(fnargs))
        fnargs = _PyValue_SequenceTuple(PyValue_FromObjectBorrow(fnargs));
    else
        Py_INCREF(fnargs);
    if (fnargs == NULL)
        return NULL;

    if (kw == Py_None)
        kw = PyDict_New();
    else if(!PyDict_CheckExact(kw))
        kw = PyDict_Copy(kw);
    else
        Py_INCREF(kw);
    if (kw == NULL) {
        Py_DECREF(fnargs);
        return NULL;
    }

    if (dict == Py_None)
        dict = NULL;
    else
        Py_INCREF(dict);
    Py_SETREF(pto->fn, Py_NewRef(fn));
    Py_SETREF(pto->args, fnargs);
    Py_SETREF(pto->kw, kw);
    pto->phcount = phcount;
    Py_XSETREF(pto->dict, dict);
    partial_setvectorcall(pto);
    Py_RETURN_NONE;
}

static PyMethodDef partial_methods[] = {
    {"__reduce__", partial_reduce, METH_NOARGS},
    {"__setstate__", partial_setstate, METH_O},
    {"__class_getitem__",    Py_GenericAlias,
    METH_O|METH_CLASS,
    PyDoc_STR("partial is generic over the wrapped function's return type")},
    {NULL,              NULL}           /* sentinel */
};

static PyType_Slot partial_type_slots[] = {
    {Py_tp_dealloc, partial_dealloc},
    {Py_tp_repr, partial_repr},
    {Py_tp_call, partial_call},
    {Py_tp_getattro, PyObject_GenericGetAttr},
    {Py_tp_setattro, PyObject_GenericSetAttr},
    {Py_tp_doc, (void *)partial_doc},
    {Py_tp_traverse, partial_traverse},
    {Py_tp_clear, partial_clear},
    {Py_tp_methods, partial_methods},
    {Py_tp_members, partial_memberlist},
    {Py_tp_getset, partial_getsetlist},
    {Py_tp_descr_get, partial_descr_get},
    {Py_tp_new, partial_new},
    {Py_tp_free, PyObject_GC_Del},
    {0, 0}
};

static PyType_Spec partial_type_spec = {
    .name = "functools.partial",
    .basicsize = sizeof(partialobject),
    .flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC |
             Py_TPFLAGS_BASETYPE | Py_TPFLAGS_HAVE_VECTORCALL |
             Py_TPFLAGS_IMMUTABLETYPE,
    .slots = partial_type_slots
};


/* cmp_to_key ***************************************************************/

typedef struct {
    PyObject_HEAD
    PyObject *cmp;
    PyValue object;     /* optional: PyValue_NULL until the key is called */
} keyobject;

#define keyobject_CAST(op)  ((keyobject *)(op))

static int
keyobject_clear(PyObject *op)
{
    keyobject *ko = keyobject_CAST(op);
    Py_CLEAR(ko->cmp);
    PyValue_CLEAR(ko->object);
    return 0;
}

static void
keyobject_dealloc(PyObject *ko)
{
    PyTypeObject *tp = Py_TYPE(ko);
    PyObject_GC_UnTrack(ko);
    (void)keyobject_clear(ko);
    tp->tp_free(ko);
    Py_DECREF(tp);
}

static int
keyobject_traverse(PyObject *op, visitproc visit, void *arg)
{
    keyobject *ko = keyobject_CAST(op);
    Py_VISIT(Py_TYPE(ko));
    Py_VISIT(ko->cmp);
    _Py_VISIT_VALUE(ko->object);
    return 0;
}

static PyMemberDef keyobject_members[] = {
    {"obj", _Py_T_VALUE,
     offsetof(keyobject, object), 0,
     PyDoc_STR("Value wrapped by a key function.")},
    {NULL}
};

static PyObject *
keyobject_text_signature(PyObject *Py_UNUSED(self), void *Py_UNUSED(ignored))
{
    return PyUnicode_FromString("(obj)");
}

static PyGetSetDef keyobject_getset[] = {
    {"__text_signature__", keyobject_text_signature, NULL},
    {NULL}
};

static PyObject *
keyobject_call(PyObject *ko, PyObject *args, PyObject *kwds);

static PyObject *
keyobject_richcompare(PyObject *ko, PyObject *other, int op);

static PyType_Slot keyobject_type_slots[] = {
    {Py_tp_dealloc, keyobject_dealloc},
    {Py_tp_call, keyobject_call},
    {Py_tp_getattro, PyObject_GenericGetAttr},
    {Py_tp_traverse, keyobject_traverse},
    {Py_tp_clear, keyobject_clear},
    {Py_tp_richcompare, keyobject_richcompare},
    {Py_tp_members, keyobject_members},
    {Py_tp_getset, keyobject_getset},
    {0, 0}
};

static PyType_Spec keyobject_type_spec = {
    .name = "functools.KeyWrapper",
    .basicsize = sizeof(keyobject),
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION |
              Py_TPFLAGS_HAVE_GC | Py_TPFLAGS_IMMUTABLETYPE),
    .slots = keyobject_type_slots
};

static PyObject *
keyobject_call(PyObject *self, PyObject *args, PyObject *kwds)
{
    PyObject *object;
    keyobject *result;
    static char *kwargs[] = {"obj", NULL};
    keyobject *ko = keyobject_CAST(self);

    if (!PyArg_ParseTupleAndKeywords(args, kwds, "O:K", kwargs, &object))
        return NULL;

    result = PyObject_GC_New(keyobject, Py_TYPE(ko));
    if (result == NULL) {
        return NULL;
    }
    result->cmp = Py_NewRef(ko->cmp);
    result->object = PyValue_DUP(PyValue_FromObjectBorrow(object));
    _PyValue_CheckHome(result->object);
    PyObject_GC_Track(result);
    return (PyObject *)result;
}

static PyObject *
keyobject_richcompare(PyObject *self, PyObject *other, int op)
{
    if (!Py_IS_TYPE(other, Py_TYPE(self))) {
        PyErr_Format(PyExc_TypeError, "other argument must be K instance");
        return NULL;
    }

    keyobject *lhs = keyobject_CAST(self);
    keyobject *rhs = keyobject_CAST(other);

    PyObject *compare = lhs->cmp;
    assert(compare != NULL);
    if (PyValue_IsNull(lhs->object) || PyValue_IsNull(rhs->object)) {
        PyErr_Format(PyExc_AttributeError, "object");
        return NULL;
    }

    /* Call the user's comparison function and translate the 3-way
     * result into true or false (or error).
     */
    const PyValue args[2] = {lhs->object, rhs->object};
    PyValue res = _PyValue_Vectorcall(PyValue_FromObjectBorrow(compare), args,
                                      2, NULL);
    if (PyValue_IsNull(res)) {
        return NULL;
    }

    PyValue answer = _PyValue_RichCompare(res, PyValue_FromInt64(0), op);
    PyValue_CLOSE(res);
    if (PyValue_IsNull(answer)) {
        return NULL;
    }
    return _PyValue_AsObjectStealAt(answer, BOX_SITE_COMPARE);
}

/*[clinic input]
_functools.cmp_to_key

    mycmp: object
        Function that compares two objects.

Convert a cmp= function into a key= function.
[clinic start generated code]*/

static PyValue
_functools_cmp_to_key_impl(PyObject *module, PyValueBorrow mycmp)
/*[clinic end generated code: output=d092282b48ca1dd8 input=d1b76f231c0dfeb3]*/
{
    keyobject *object;
    _functools_state *state;

    state = get_functools_state(module);
    object = PyObject_GC_New(keyobject, state->keyobject_type);
    if (!object)
        return PyValue_NULL;
    object->cmp = _PyValue_AsObjectAt(mycmp, BOX_SITE_FIELD);
    if (object->cmp == NULL) {
        object->object = PyValue_NULL;
        Py_DECREF(object);
        return PyValue_NULL;
    }
    object->object = PyValue_NULL;
    PyObject_GC_Track(object);
    return _PyValue_FromObjectResult((PyObject *)object);
}

/* reduce (used to be a builtin) ********************************************/

/*[clinic input]
@permit_long_summary
_functools.reduce

    function as func: object
    iterable as seq: object
    /
    initial as result: object(c_default="NULL") = functools._initial_missing

Apply a function of two arguments cumulatively to the items of an iterable, from left to right.

This effectively reduces the iterable to a single value.  If initial is
present, it is placed before the items of the iterable in the
calculation, and serves as a default when the iterable is empty.

For example, reduce(lambda x, y: x+y, [1, 2, 3, 4, 5])
calculates ((((1 + 2) + 3) + 4) + 5).
[clinic start generated code]*/

static PyValue
_functools_reduce_impl(PyObject *module, PyValueBorrow func,
                       PyValueBorrow seq, PyValueBorrow result)
/*[clinic end generated code: output=ebf743b9789c138f input=ff4d5c73100e72e8]*/
{
    PyObject *args, *it;
    PyObject *res = NULL;
    PyObject *func_o;

    if (!PyValue_IsNull(result)) {
        res = _PyValue_AsObjectAt(result, BOX_SITE_PARSER);
        if (res == NULL)
            return PyValue_NULL;
    }

    it = _PyValue_GetIter(seq);
    if (it == NULL) {
        if (PyErr_ExceptionMatches(PyExc_TypeError))
            PyErr_SetString(PyExc_TypeError,
                            "reduce() arg 2 must support iteration");
        Py_XDECREF(res);
        return PyValue_NULL;
    }

    func_o = _PyValue_AsObjectAt(func, BOX_SITE_PARSER);
    if (func_o == NULL) {
        Py_XDECREF(res);
        Py_DECREF(it);
        return PyValue_NULL;
    }

    if ((args = PyTuple_New(2)) == NULL)
        goto Fail;

    for (;;) {
        PyObject *op2;

        if (!_PyObject_IsUniquelyReferenced(args)) {
            Py_DECREF(args);
            if ((args = PyTuple_New(2)) == NULL)
                goto Fail;
        }

        op2 = PyIter_Next(it);
        if (op2 == NULL) {
            if (PyErr_Occurred())
                goto Fail;
            break;
        }

        if (res == NULL)
            res = op2;
        else {
            /* Update the args tuple in-place */
            assert(Py_REFCNT(args) == 1);
            /* PyTuple_SetItem steals both references, even on failure. */
            int err = PyTuple_SetValue(args, 0, PyValue_PrepareOwned(res));
            res = NULL;
            if (PyTuple_SetValue(args, 1, PyValue_PrepareOwned(op2)) < 0 || err < 0) {
                goto Fail;
            }
            if ((res = PyObject_Call(func_o, args, NULL)) == NULL) {
                goto Fail;
            }
            // bpo-42536: The GC may have untracked this args tuple. Since we're
            // recycling it, make sure it's tracked again:
            _PyTuple_Recycle(args);
        }
    }

    _PyObject_DecRefDraining(args);

    if (res == NULL)
        PyErr_SetString(PyExc_TypeError,
                        "reduce() of empty iterable with no initial value");

    _PyObject_DecRefDraining(it);
    _PyObject_DecRefDraining(func_o);
    return _PyValue_FromObjectResult(res);

Fail:
    _PyObject_XDecRefDraining(args);
    _PyObject_XDecRefDraining(res);
    _PyObject_DecRefDraining(it);
    _PyObject_DecRefDraining(func_o);
    return PyValue_NULL;
}

/* lru_cache object **********************************************************/

/* There are four principal algorithmic differences from the pure python version:

   1). The C version relies on the GIL instead of having its own reentrant lock.

   2). The prev/next link fields use borrowed references.

   3). For a full cache, the pure python version rotates the location of the
       root entry so that it never has to move individual links and it can
       limit updates to just the key and result fields.  However, in the C
       version, links are temporarily removed while the cache dict updates are
       occurring. Afterwards, they are appended or prepended back into the
       doubly-linked lists.

   4)  In the Python version, the _HashSeq class is used to prevent __hash__
       from being called more than once.  In the C version, the "known hash"
       variants of dictionary calls as used to the same effect.

*/

struct lru_list_elem;
struct lru_cache_object;

typedef struct lru_list_elem {
    PyObject_HEAD
    struct lru_list_elem *prev, *next;  /* borrowed links */
    Py_hash_t hash;
    PyValue key, result;     /* required homes once the link is built */
    uint8_t mark;            /* transient membership mark during reconcile */
} lru_list_elem;

#define lru_list_elem_CAST(op)  ((lru_list_elem *)(op))

static int
lru_list_elem_tp_clear(PyObject *op)
{
    lru_list_elem *link = lru_list_elem_CAST(op);
    PyValue key = link->key;
    PyValue result = link->result;
    link->key = PyValue_NULL;
    link->result = PyValue_NULL;
    PyValue_XCLOSE(key);
    PyValue_XCLOSE(result);
    return 0;
}

static void
lru_list_elem_dealloc(PyObject *op)
{
    lru_list_elem *link = lru_list_elem_CAST(op);
    PyTypeObject *tp = Py_TYPE(link);
    PyObject_GC_UnTrack(link);
    (void)lru_list_elem_tp_clear(op);
    tp->tp_free(link);
    Py_DECREF(tp);
}

static int
lru_list_elem_traverse(PyObject *op, visitproc visit, void *arg)
{
    lru_list_elem *self = lru_list_elem_CAST(op);
    Py_VISIT(Py_TYPE(self));
    _Py_VISIT_VALUE(self->key);
    _Py_VISIT_VALUE(self->result);
    return 0;
}

static PyType_Slot lru_list_elem_type_slots[] = {
    {Py_tp_traverse, lru_list_elem_traverse},
    {Py_tp_clear, lru_list_elem_tp_clear},
    {Py_tp_dealloc, lru_list_elem_dealloc},
    {0, 0}
};

static PyType_Spec lru_list_elem_type_spec = {
    .name = "functools._lru_list_elem",
    .basicsize = sizeof(lru_list_elem),
    .flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC |
             Py_TPFLAGS_DISALLOW_INSTANTIATION |
             Py_TPFLAGS_IMMUTABLETYPE,
    .slots = lru_list_elem_type_slots
};


typedef PyObject *(*lru_cache_ternaryfunc)(struct lru_cache_object *, PyObject *, PyObject *);

typedef struct lru_cache_object {
    lru_list_elem root;  /* includes PyObject_HEAD */
    lru_cache_ternaryfunc wrapper;
    _Py_vectorcallvaluefunc value_call;
    int typed;
    PyObject *cache;
    Py_ssize_t hits;
    PyObject *func;
    Py_ssize_t maxsize;
    Py_ssize_t misses;
    /* the kwd_mark is used delimit args and keywords in the cache keys */
    PyObject *kwd_mark;
    PyTypeObject *lru_list_elem_type;
    PyObject *cache_info_type;
    PyObject *dict;
    PyObject *weakreflist;
    uint64_t clear_gen;
    uint64_t mod_gen;
} lru_cache_object;

#define lru_cache_object_CAST(op)   ((lru_cache_object *)(op))

static PyObject *
lru_cache_make_key(PyObject *kwd_mark, PyObject *args,
                   PyObject *kwds, int typed)
{
    PyObject *key;
    PyValue keyword, value;
    Py_ssize_t key_size, pos, key_pos, kwds_size;

    kwds_size = kwds ? PyDict_GET_SIZE(kwds) : 0;

    /* short path, key will match args anyway, which is a tuple */
    if (!typed && !kwds_size) {
        if (PyTuple_GET_SIZE(args) == 1) {
            PyValueBorrow arg_value = PyTuple_GET_VALUE(args, 0);
            if (PyValue_IsInlineInt(arg_value) ||
                (PyValue_IsObject(arg_value) &&
                 (PyUnicode_CheckExact(PyValue_AsKnownObjectBorrow(arg_value)) ||
                  PyLong_CheckExact(PyValue_AsKnownObjectBorrow(arg_value))))) {
                /* For common scalar keys, save space by
                   dropping the enclosing args tuple  */
                return PyValue_AsObject(arg_value);
            }
        }
        return Py_NewRef(args);
    }

    key_size = PyTuple_GET_SIZE(args);
    if (kwds_size)
        key_size += kwds_size * 2 + 1;
    if (typed)
        key_size += PyTuple_GET_SIZE(args) + kwds_size;

    key = PyTuple_New(key_size);
    if (key == NULL)
        return NULL;

    key_pos = 0;
    for (pos = 0; pos < PyTuple_GET_SIZE(args); ++pos) {
        PyTuple_SET_VALUE(key, key_pos++, PyTuple_GetValue(args, pos));
    }
    if (kwds_size) {
        PyTuple_SET_VALUE(key, key_pos++, PyValue_DUP(PyValue_FromObjectBorrow(kwd_mark)));
        for (pos = 0; _PyDict_NextValue((PyDictObject *)kwds, &pos, &keyword, &value, NULL) > 0;) {
            PyTuple_SET_VALUE(key, key_pos++, keyword);
            PyTuple_SET_VALUE(key, key_pos++, value);
        }
        assert(key_pos == PyTuple_GET_SIZE(args) + kwds_size * 2 + 1);
    }
    if (typed) {
        for (pos = 0; pos < PyTuple_GET_SIZE(args); ++pos) {
            PyObject *item = (PyObject *)PyValue_TYPE(PyTuple_GET_VALUE(args, pos));
            PyTuple_SET_VALUE(key, key_pos++, PyValue_DUP(PyValue_FromObjectBorrow(item)));
        }
        if (kwds_size) {
            for (pos = 0; _PyDict_NextValue((PyDictObject *)kwds, &pos, NULL, &value, NULL) > 0;) {
                PyObject *item = Py_NewRef((PyObject *)PyValue_TYPE(value));
                PyValue_CLOSE(value);
                PyTuple_SET_VALUE(key, key_pos++, PyValue_PrepareOwned(item));
            }
        }
    }
    assert(key_pos == key_size);
    return key;
}

static PyObject *
uncached_lru_cache_wrapper(lru_cache_object *self, PyObject *args, PyObject *kwds)
{
    PyObject *result;

    FT_ATOMIC_ADD_SSIZE(self->misses, 1);
    result = PyObject_Call(self->func, args, kwds);
    if (!result)
        return NULL;
    return result;
}

static PyObject *
infinite_lru_cache_wrapper(lru_cache_object *self, PyObject *args, PyObject *kwds)
{
    PyObject *result;
    Py_hash_t hash;
    PyObject *key = lru_cache_make_key(self->kwd_mark, args, kwds, self->typed);
    if (!key)
        return NULL;
    hash = _PyValue_Hash(PyValue_FromObjectBorrow(key));
    if (hash == -1) {
        Py_DECREF(key);
        return NULL;
    }
    PyValue cached = PyValue_NULL;
    int res = _PyDict_GetValue_KnownHash((PyDictObject *)self->cache, PyValue_FromObjectBorrow(key), hash, &cached);
    if (res > 0) {
        FT_ATOMIC_ADD_SSIZE(self->hits, 1);
        Py_DECREF(key);
        return _PyValue_AsObjectStealAt(cached, BOX_SITE_DICT);
    }
    if (res < 0) {
        Py_DECREF(key);
        return NULL;
    }
    FT_ATOMIC_ADD_SSIZE(self->misses, 1);
    result = PyObject_Call(self->func, args, kwds);
    if (!result) {
        Py_DECREF(key);
        return NULL;
    }
    if (_PyDict_SetValue_KnownHash((PyDictObject *)self->cache, PyValue_FromObjectBorrow(key), PyValue_FromObjectBorrow(result), hash) < 0) {
        Py_DECREF(result);
        Py_DECREF(key);
        return NULL;
    }
    Py_DECREF(key);
    return result;
}

static lru_list_elem *lru_cache_unlink_list(lru_cache_object *self);
static void lru_cache_clear_list(lru_list_elem *link);

static void
lru_cache_extract_link(lru_list_elem *link)
{
    lru_list_elem *link_prev = link->prev;
    lru_list_elem *link_next = link->next;
    if (link_prev != NULL) {
        link_prev->next = link_next;
        link_next->prev = link_prev;
        link->prev = NULL;
        link->next = NULL;
    }
}

static void
lru_cache_append_link(lru_cache_object *self, lru_list_elem *link)
{
    assert(link->prev == NULL && link->next == NULL);
    lru_list_elem *root = &self->root;
    lru_list_elem *last = root->prev;
    last->next = root->prev = link;
    link->prev = last;
    link->next = root;
}

static void
lru_cache_prepend_link(lru_cache_object *self, lru_list_elem *link)
{
    assert(link->prev == NULL && link->next == NULL);
    lru_list_elem *root = &self->root;
    lru_list_elem *first = root->next;
    first->prev = root->next = link;
    link->prev = root;
    link->next = first;
}

static int
lru_cache_dict_contains_link_lock_held(lru_cache_object *self,
                                       lru_list_elem *target)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(self);
    Py_ssize_t pos = 0;
    PyValueBorrow val;
    while (_PyDict_NextBorrowed(self->cache, &pos, NULL, &val)) {
        if (PyValue_IsObject(val) &&
            PyValue_AsKnownObjectBorrow(val) == (PyObject *)target)
        {
            return 1;
        }
    }
    return 0;
}

static void
lru_cache_reset_on_error_lock_held(lru_cache_object *self,
                                   lru_list_elem *detached_victim)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(self);
    PyObject *exc = PyErr_GetRaisedException();
    lru_list_elem *list = lru_cache_unlink_list(self);
    _PyDict_Clear_LockHeld(self->cache);
    lru_cache_clear_list(list);
    Py_XDECREF(detached_victim);
    PyErr_SetRaisedException(exc);
}

/* Reconcile bounded LRU invariants after a reentrant callback mutated the
 * cache during eviction or insertion: prune orphan list nodes not present in
 * the cache dictionary by identity, then evict oldest entries by value
 * identity without invoking user __eq__ callbacks.  Defer all key and node
 * decrefs until currsize <= maxsize and list membership are coherent so no
 * __del__ callback can observe an over-capacity cache. */
static void
lru_cache_reconcile_lock_held(lru_cache_object *self)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(self);
    for (;;) {
        for (lru_list_elem *cur = self->root.next;
             cur != &self->root;
             cur = cur->next)
        {
            cur->mark = 0;
        }
        Py_ssize_t pos = 0;
        PyValueBorrow dval;
        while (_PyDict_NextBorrowed(self->cache, &pos, NULL, &dval)) {
            if (PyValue_IsObject(dval)) {
                PyObject *obj = PyValue_AsKnownObjectBorrow(dval);
                if (Py_IS_TYPE(obj, self->lru_list_elem_type)) {
                    lru_list_elem_CAST(obj)->mark = 1;
                }
            }
        }
        lru_list_elem *to_free = NULL;
        for (lru_list_elem *cur = self->root.next; cur != &self->root; ) {
            lru_list_elem *next = cur->next;
            if (!cur->mark) {
                lru_cache_extract_link(cur);
                cur->next = to_free;
                to_free = cur;
            }
            cur = next;
        }

        PyValue stack_keys[16];
        PyValue *deferred_keys = stack_keys;
        Py_ssize_t nkeys = 0;
        Py_ssize_t keys_cap = (Py_ssize_t)Py_ARRAY_LENGTH(stack_keys);

        while (PyDict_GET_SIZE(self->cache) > self->maxsize &&
               self->root.next != &self->root)
        {
            lru_list_elem *victim = self->root.next;
            lru_cache_extract_link(victim);
            PyValue removed_key = PyValue_NULL;
            PyObject *removed_val = NULL;
            int removed = _PyDict_PopByValueIdentity_KnownHash_LockHeld(
                (PyDictObject *)self->cache, victim->hash,
                (PyObject *)victim, &removed_key, &removed_val);
            if (removed > 0) {
                assert(removed_val == (PyObject *)victim);
                assert(Py_REFCNT(removed_val) >= 2);
                /* Drop the dict's reference while the extracted list reference
                 * still keeps victim alive so no dealloc runs yet. */
                Py_DECREF(removed_val);
                if (!PyValue_IsNull(removed_key)) {
                    if (nkeys == keys_cap) {
                        Py_ssize_t new_cap = keys_cap * 2;
                        PyValue *grown = (deferred_keys == stack_keys)
                            ? PyMem_Malloc(sizeof(PyValue) * (size_t)new_cap)
                            : PyMem_Realloc(deferred_keys,
                                            sizeof(PyValue) * (size_t)new_cap);
                        if (grown != NULL) {
                            if (deferred_keys == stack_keys) {
                                memcpy(grown, stack_keys,
                                       sizeof(PyValue) * (size_t)nkeys);
                            }
                            deferred_keys = grown;
                            keys_cap = new_cap;
                        }
                    }
                    if (nkeys < keys_cap) {
                        deferred_keys[nkeys++] = removed_key;
                    }
                    else {
                        PyValue_XCLOSE(removed_key);
                    }
                }
            }
            victim->next = to_free;
            to_free = victim;
        }

        if (to_free == NULL && nkeys == 0) {
            return;
        }

        uint64_t mod_gen_before = self->mod_gen;
        for (Py_ssize_t i = 0; i < nkeys; i++) {
            PyValue_XCLOSE(deferred_keys[i]);
        }
        if (deferred_keys != stack_keys) {
            PyMem_Free(deferred_keys);
        }
        lru_cache_clear_list(to_free);
        if (self->mod_gen == mod_gen_before &&
            PyDict_GET_SIZE(self->cache) <= self->maxsize)
        {
            return;
        }
    }
}

/* General note on reentrancy:

   There are four dictionary calls in the bounded_lru_cache_wrapper():
   1) The initial check for a cache match.  2) The post user-function
   check for a cache match.  3) The deletion of the oldest entry.
   4) The addition of the newest entry.

   In all four calls, we have a known hash which lets us avoid a call
   to __hash__().  That leaves only __eq__ as a possible source of a
   reentrant call.

   The __eq__ method call is always made for a cache hit (dict access #1).
   Accordingly, we must not modify the cache state prior to this call.

   For accesses #2, #3, and #4, calls to __eq__ can still occur whenever
   another entry in the probe chain has an equal 64-bit hash (or when a
   non-reflexive or stateful __eq__ does not match by identity).  So we
   perform access #2 before mutating cache state, track mutation and clear
   generations across accesses #3 and #4, verify link membership when #3
   pops a different entry or fails, and reconcile invariants after #4.

   Another possible source of reentrancy is a decref which can trigger
   arbitrary code execution.  To make the code easier to reason about,
   the decrefs are deferred to the end of each possible code path
   so that we know the cache is in a consistent state.
 */

static int
bounded_lru_cache_get_lock_held(lru_cache_object *self, PyObject *args, PyObject *kwds,
                                PyObject **result, PyObject **key, Py_hash_t *hash)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(self);
    lru_list_elem *link;

    PyObject *key_ = *key = lru_cache_make_key(self->kwd_mark, args, kwds, self->typed);
    if (!key_)
        return -1;
    Py_hash_t hash_ = *hash = _PyValue_Hash(PyValue_FromObjectBorrow(key_));
    if (hash_ == -1) {
        Py_DECREF(key_);  /* dead reference left in *key, is not used */
        return -1;
    }
    int res = _PyDict_GetItemRef_KnownHash_LockHeld((PyDictObject *)self->cache, key_, hash_,
                                                    (PyObject **)&link);
    if (res > 0) {
        if (link->prev != NULL) {
            lru_cache_extract_link(link);
            lru_cache_append_link(self, link);
        }
        FT_ATOMIC_ADD_SSIZE(self->hits, 1);
        /* An object exit: the cached result goes to the caller. */
        *result = _PyValue_AsObjectAt(link->result, BOX_SITE_FIELD);
        Py_DECREF(link);
        Py_DECREF(key_);
        if (*result == NULL) {
            return -1;
        }
        return 1;
    }
    if (res < 0) {
        Py_DECREF(key_);
        return -1;
    }
    FT_ATOMIC_ADD_SSIZE(self->misses, 1);
    return 0;
}

static PyObject *
bounded_lru_cache_update_lock_held(lru_cache_object *self,
                                   PyObject *result, PyObject *key, Py_hash_t hash)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(self);
    lru_list_elem *link;
    PyObject *testresult;
    int res;

    if (!result) {
        Py_DECREF(key);
        return NULL;
    }
    res = _PyDict_GetItemRef_KnownHash_LockHeld((PyDictObject *)self->cache, key, hash,
                                                &testresult);
    if (res > 0) {
        /* Getting here means that this same key was added to the cache
           during the PyObject_Call().  Since the link update is already
           done, we need only return the computed result. */
        Py_DECREF(testresult);
        Py_DECREF(key);
        return result;
    }
    if (res < 0) {
        /* This is an unusual case since this same lookup
           did not previously trigger an error during lookup.
           Treat it the same as an error in user function
           and return with the error set. */
        Py_DECREF(key);
        Py_DECREF(result);
        return NULL;
    }
    /* This is the normal case.  The new key wasn't found before
       user function call and it is still not there.  So we
       proceed normally and update the cache with the new result. */

    assert(self->maxsize > 0);
    if (PyDict_GET_SIZE(self->cache) < self->maxsize ||
        self->root.next == &self->root)
    {
        /* Cache is not full, so put the result in a new link */
        link = PyObject_GC_New(lru_list_elem, self->lru_list_elem_type);
        if (link == NULL) {
            Py_DECREF(key);
            Py_DECREF(result);
            return NULL;
        }

        link->prev = NULL;
        link->next = NULL;
        link->hash = hash;
        link->key = PyValue_DUP(PyValue_FromObjectBorrow(key));
        link->result = PyValue_DUP(PyValue_FromObjectBorrow(result));
        link->mark = 0;
        _PyValue_CheckHome(link->key);
        _PyValue_CheckHome(link->result);
        PyObject_GC_Track(link);
        uint64_t clear_gen = self->clear_gen;
        uint64_t mod_gen = self->mod_gen;
        if (_PyDict_SetItem_KnownHash_LockHeld((PyDictObject *)self->cache, key,
                                               (PyObject *)link, hash) < 0) {
            Py_DECREF(link);
            Py_DECREF(key);
            Py_DECREF(result);
            return NULL;
        }
        self->mod_gen++;
        lru_cache_append_link(self, link);
        if (Py_UNLIKELY(self->mod_gen != mod_gen + 1 ||
                        self->clear_gen != clear_gen ||
                        PyDict_GET_SIZE(self->cache) > self->maxsize))
        {
            lru_cache_reconcile_lock_held(self);
        }
        /* The link holds its own counts. */
        Py_DECREF(key);
        return result;
    }
    /* Since the cache is full, we need to evict an old key and add
       a new key.  Rather than free the old link and allocate a new
       one, we reuse the link for the new key and result and move it
       to front of the cache to mark it as recently used.

       We try to assure all code paths (including errors) leave all
       of the links in place.  Either the link is successfully
       updated and moved or it is restored to its old position.
       However if an unrecoverable error is found, it doesn't
       make sense to reinsert the link, so we leave it out
       and the cache will no longer register as full.
    */
    PyValue oldkey, oldresult;
    PyObject *popresult;

    /* Extract the oldest item and capture mutation/clear generations before
       popping so reentrant __eq__ mutations during eviction are detected. */
    assert(self->root.next != &self->root);
    link = self->root.next;
    lru_cache_extract_link(link);
    uint64_t clear_gen = self->clear_gen;
    uint64_t mod_gen = self->mod_gen;
    /* Remove it from the cache.
       The cache dict holds one reference to the link.
       We created one other reference when the link was created.
       The linked list only has borrowed references. */
    PyObject *linkkey = _PyValue_AsObjectAt(link->key, BOX_SITE_FIELD);
    if (linkkey == NULL) {
        lru_cache_prepend_link(self, link);
        Py_DECREF(key);
        Py_DECREF(result);
        return NULL;
    }
    res = _PyDict_Pop_KnownHash((PyDictObject*)self->cache, linkkey,
                                link->hash, &popresult);
    Py_DECREF(linkkey);
    if (res < 0) {
        /* An error arose while trying to remove the oldest key (the one
           being evicted) from the cache.  Restore the link only if the cache
           was not cleared, remains within capacity, and still holds this
           exact link in the dictionary. */
        if (PyDict_GET_SIZE(self->cache) > self->maxsize) {
            lru_cache_reset_on_error_lock_held(self, link);
        }
        else if (self->clear_gen == clear_gen &&
                 lru_cache_dict_contains_link_lock_held(self, link))
        {
            lru_cache_prepend_link(self, link);
        }
        else {
            Py_DECREF(link);
        }
        Py_DECREF(key);
        Py_DECREF(result);
        return NULL;
    }
    if (res == 0) {
        /* Getting here means that the user function call, a reentrant callback,
           or non-reflexive __eq__ left the key unpopped.  Restore link only if
           it is still mapped in self->cache; otherwise drop the orphan ref. */
        assert(popresult == NULL);
        if (self->clear_gen == clear_gen &&
            lru_cache_dict_contains_link_lock_held(self, link))
        {
            lru_cache_prepend_link(self, link);
        }
        else {
            Py_DECREF(link);
        }
        Py_DECREF(key);
        return result;
    }

    /* Keep a reference to the old key and old result to prevent their
       ref counts from going to zero during the update. That will
       prevent potentially arbitrary object clean-up code (i.e. __del__)
       from running while we're still adjusting the links. */
    assert(popresult != NULL);
    bool reused_link = true;
    if (popresult != (PyObject *)link) {
        lru_list_elem *popped = lru_list_elem_CAST(popresult);
        if (popped->prev != NULL) {
            lru_cache_extract_link(popped);
            Py_DECREF(popped);
        }
        if (lru_cache_dict_contains_link_lock_held(self, link)) {
            /* Stateful or non-transitive __eq__ popped a colliding entry while
               leaving link still mapped in self->cache.  Restore link and
               allocate a fresh node so the remaining entry is not corrupted. */
            lru_cache_prepend_link(self, link);
            lru_list_elem *fresh = PyObject_GC_New(lru_list_elem,
                                                   self->lru_list_elem_type);
            if (fresh == NULL) {
                PyObject *exc = PyErr_GetRaisedException();
                if (self->mod_gen != mod_gen ||
                    self->clear_gen != clear_gen ||
                    PyDict_GET_SIZE(self->cache) > self->maxsize)
                {
                    lru_cache_reconcile_lock_held(self);
                }
                Py_DECREF(popresult);
                Py_DECREF(key);
                Py_DECREF(result);
                PyErr_SetRaisedException(exc);
                return NULL;
            }
            fresh->prev = NULL;
            fresh->next = NULL;
            fresh->mark = 0;
            link = fresh;
            reused_link = false;
        }
    }
    if (reused_link) {
        oldkey = link->key;
        oldresult = link->result;
    }
    else {
        oldkey = PyValue_NULL;
        oldresult = PyValue_NULL;
    }

    link->hash = hash;
    link->key = PyValue_DUP(PyValue_FromObjectBorrow(key));
    link->result = PyValue_DUP(PyValue_FromObjectBorrow(result));
    _PyValue_CheckHome(link->key);
    _PyValue_CheckHome(link->result);
    if (!reused_link) {
        PyObject_GC_Track(link);
    }
    /* Note:  The link is being added to the cache dict without the
       prev and next fields set to valid values.   We have to wait
       for successful insertion in the cache dict before adding the
       link to the linked list.  Otherwise, the potentially reentrant
       __eq__ call could cause the then orphan link to be visited. */
    if (_PyDict_SetItem_KnownHash_LockHeld((PyDictObject *)self->cache, key,
                                           (PyObject *)link, hash) < 0) {
        /* Somehow the cache dict update failed.  We no longer can
           restore the old link.  Let the error propagate upward and
           leave the cache short one link. */
        Py_DECREF(popresult);
        Py_DECREF(link);
        PyValue_XCLOSE(oldkey);
        PyValue_XCLOSE(oldresult);
        Py_DECREF(key);
        Py_DECREF(result);
        return NULL;
    }
    self->mod_gen++;
    lru_cache_append_link(self, link);
    if (Py_UNLIKELY(self->mod_gen != mod_gen + 1 ||
                    self->clear_gen != clear_gen ||
                    PyDict_GET_SIZE(self->cache) > self->maxsize))
    {
        lru_cache_reconcile_lock_held(self);
    }
    /* The link holds its own counts; result is returned. */
    Py_DECREF(key);
    Py_DECREF(popresult);
    PyValue_XCLOSE(oldkey);
    PyValue_XCLOSE(oldresult);
    return result;
}

static PyObject *
bounded_lru_cache_wrapper(lru_cache_object *self, PyObject *args, PyObject *kwds)
{
    PyObject *key, *result;
    Py_hash_t hash;
    int res;

    Py_BEGIN_CRITICAL_SECTION(self);
    res = bounded_lru_cache_get_lock_held(self, args, kwds, &result, &key, &hash);
    Py_END_CRITICAL_SECTION();

    if (res < 0) {
        return NULL;
    }
    if (res > 0) {
        return result;
    }

    result = PyObject_Call(self->func, args, kwds);

    Py_BEGIN_CRITICAL_SECTION(self);
    /* Note:  key will be stolen in the below function, and
       result may be stolen or sometimes re-returned as a passthrough.
       Treat both as being stolen.
     */
    result = bounded_lru_cache_update_lock_held(self, result, key, hash);
    Py_END_CRITICAL_SECTION();

    return result;
}

static PyValue
lru_cache_make_key_vectorcall(PyObject *kwd_mark, const PyValue *args,
                              Py_ssize_t nargs, PyObject *kwnames, int typed)
{
    Py_ssize_t kwds_size = kwnames ? PyTuple_GET_SIZE(kwnames) : 0;

    if (!typed && !kwds_size) {
        if (nargs == 1) {
            PyValueBorrow arg_value = PyValue_Borrow(args[0]);
            if (PyValue_IsInlineInt(arg_value) ||
                (PyValue_IsObject(arg_value) &&
                 (PyUnicode_CheckExact(PyValue_AsKnownObjectBorrow(arg_value)) ||
                  PyLong_CheckExact(PyValue_AsKnownObjectBorrow(arg_value))))) {
                return PyValue_DUP(arg_value);
            }
        }
        PyObject *key = PyTuple_New(nargs);
        if (key == NULL) {
            return PyValue_NULL;
        }
        for (Py_ssize_t pos = 0; pos < nargs; ++pos) {
            PyTuple_SET_VALUE(key, pos, PyValue_DUP(args[pos]));
        }
        return PyValue_FromObjectSteal(key);
    }

    Py_ssize_t key_size = nargs;
    if (kwds_size) {
        key_size += kwds_size * 2 + 1;
    }
    if (typed) {
        key_size += nargs + kwds_size;
    }

    PyObject *key = PyTuple_New(key_size);
    if (key == NULL) {
        return PyValue_NULL;
    }

    Py_ssize_t key_pos = 0;
    for (Py_ssize_t pos = 0; pos < nargs; ++pos) {
        PyTuple_SET_VALUE(key, key_pos++, PyValue_DUP(args[pos]));
    }
    if (kwds_size) {
        PyTuple_SET_VALUE(key, key_pos++,
                          PyValue_DUP(PyValue_FromObjectBorrow(kwd_mark)));
        for (Py_ssize_t pos = 0; pos < kwds_size; ++pos) {
            PyTuple_SET_VALUE(key, key_pos++, PyTuple_GetValue(kwnames, pos));
            PyTuple_SET_VALUE(key, key_pos++, PyValue_DUP(args[nargs + pos]));
        }
        assert(key_pos == nargs + kwds_size * 2 + 1);
    }
    if (typed) {
        for (Py_ssize_t pos = 0; pos < nargs; ++pos) {
            PyObject *item = (PyObject *)PyValue_TYPE(PyValue_Borrow(args[pos]));
            PyTuple_SET_VALUE(key, key_pos++,
                              PyValue_DUP(PyValue_FromObjectBorrow(item)));
        }
        for (Py_ssize_t pos = 0; pos < kwds_size; ++pos) {
            PyObject *item = (PyObject *)PyValue_TYPE(
                PyValue_Borrow(args[nargs + pos]));
            PyTuple_SET_VALUE(key, key_pos++,
                              PyValue_DUP(PyValue_FromObjectBorrow(item)));
        }
    }
    assert(key_pos == key_size);
    return PyValue_FromObjectSteal(key);
}

static PyValue
uncached_lru_cache_value_vectorcall(PyThreadState *tstate, PyObject *op,
                                    const PyValue *args, size_t nargsf,
                                    PyObject *kwnames)
{
    lru_cache_object *self = lru_cache_object_CAST(op);
    FT_ATOMIC_ADD_SSIZE(self->misses, 1);
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    return _PyValue_VectorcallTstate(tstate, PyValue_FromObjectBorrow(self->func),
                                     args, (size_t)nargs, kwnames);
}

static PyValue
infinite_lru_cache_value_vectorcall(PyThreadState *tstate, PyObject *op,
                                    const PyValue *args, size_t nargsf,
                                    PyObject *kwnames)
{
    lru_cache_object *self = lru_cache_object_CAST(op);
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    PyValue key = lru_cache_make_key_vectorcall(self->kwd_mark, args, nargs,
                                                kwnames, self->typed);
    if (PyValue_IsNull(key)) {
        return PyValue_NULL;
    }
    Py_hash_t hash = _PyValue_Hash(key);
    if (hash == -1) {
        PyValue_CLOSE(key);
        return PyValue_NULL;
    }
    PyValue cached = PyValue_NULL;
    int res = _PyDict_GetValue_KnownHash((PyDictObject *)self->cache,
                                         key, hash, &cached);
    if (res > 0) {
        FT_ATOMIC_ADD_SSIZE(self->hits, 1);
        PyValue_CLOSE(key);
        return cached;
    }
    if (res < 0) {
        PyValue_CLOSE(key);
        return PyValue_NULL;
    }
    FT_ATOMIC_ADD_SSIZE(self->misses, 1);
    PyValue result = _PyValue_VectorcallTstate(tstate, PyValue_FromObjectBorrow(self->func),
                                               args, (size_t)nargs, kwnames);
    if (PyValue_IsNull(result)) {
        PyValue_CLOSE(key);
        return PyValue_NULL;
    }
    if (_PyDict_SetValue_KnownHash((PyDictObject *)self->cache,
                                   key, result, hash) < 0) {
        PyValue_CLOSE(result);
        PyValue_CLOSE(key);
        return PyValue_NULL;
    }
    PyValue_CLOSE(key);
    return result;
}

static int
bounded_lru_cache_get_value_lock_held(lru_cache_object *self,
                                      const PyValue *args, Py_ssize_t nargs,
                                      PyObject *kwnames,
                                      PyValue *result, PyValue *key,
                                      Py_hash_t *hash)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(self);

    PyValue key_ = *key = lru_cache_make_key_vectorcall(
        self->kwd_mark, args, nargs, kwnames, self->typed);
    if (PyValue_IsNull(key_)) {
        return -1;
    }
    Py_hash_t hash_ = *hash = _PyValue_Hash(key_);
    if (hash_ == -1) {
        PyValue_CLOSE(key_);
        return -1;
    }
    PyValue link_val = PyValue_NULL;
    int res = _PyDict_GetValue_KnownHash((PyDictObject *)self->cache,
                                         key_, hash_, &link_val);
    if (res > 0) {
        assert(PyValue_IsObject(link_val));
        lru_list_elem *link = (lru_list_elem *)PyValue_AsKnownObjectBorrow(link_val);
        if (link->prev != NULL) {
            lru_cache_extract_link(link);
            lru_cache_append_link(self, link);
        }
        FT_ATOMIC_ADD_SSIZE(self->hits, 1);
        *result = PyValue_DUP(link->result);
        PyValue_CLOSE(link_val);
        PyValue_CLOSE(key_);
        return 1;
    }
    if (res < 0) {
        PyValue_CLOSE(key_);
        return -1;
    }
    FT_ATOMIC_ADD_SSIZE(self->misses, 1);
    return 0;
}

static PyValue
bounded_lru_cache_update_value_lock_held(lru_cache_object *self,
                                         PyValue result, PyValue key,
                                         Py_hash_t hash)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(self);
    lru_list_elem *link;
    PyValue testresult = PyValue_NULL;
    int res;

    if (PyValue_IsNull(result)) {
        PyValue_CLOSE(key);
        return PyValue_NULL;
    }
    res = _PyDict_GetValue_KnownHash((PyDictObject *)self->cache,
                                     key, hash, &testresult);
    if (res > 0) {
        PyValue_CLOSE(testresult);
        PyValue_CLOSE(key);
        return result;
    }
    if (res < 0) {
        PyValue_CLOSE(key);
        PyValue_CLOSE(result);
        return PyValue_NULL;
    }

    assert(self->maxsize > 0);
    if (PyDict_GET_SIZE(self->cache) < self->maxsize ||
        self->root.next == &self->root)
    {
        link = PyObject_GC_New(lru_list_elem, self->lru_list_elem_type);
        if (link == NULL) {
            PyValue_CLOSE(key);
            PyValue_CLOSE(result);
            return PyValue_NULL;
        }

        link->prev = NULL;
        link->next = NULL;
        link->hash = hash;
        link->key = PyValue_DUP(key);
        link->result = PyValue_DUP(result);
        link->mark = 0;
        _PyValue_CheckHome(link->key);
        _PyValue_CheckHome(link->result);
        PyObject_GC_Track(link);
        uint64_t clear_gen = self->clear_gen;
        uint64_t mod_gen = self->mod_gen;
        if (_PyDict_SetValue_KnownHash((PyDictObject *)self->cache, key,
                                       PyValue_FromObjectBorrow((PyObject *)link),
                                       hash) < 0) {
            Py_DECREF(link);
            PyValue_CLOSE(key);
            PyValue_CLOSE(result);
            return PyValue_NULL;
        }
        self->mod_gen++;
        lru_cache_append_link(self, link);
        if (Py_UNLIKELY(self->mod_gen != mod_gen + 1 ||
                        self->clear_gen != clear_gen ||
                        PyDict_GET_SIZE(self->cache) > self->maxsize))
        {
            lru_cache_reconcile_lock_held(self);
        }
        PyValue_CLOSE(key);
        return result;
    }

    PyValue oldkey, oldresult;
    PyObject *popresult;

    assert(self->root.next != &self->root);
    link = self->root.next;
    lru_cache_extract_link(link);
    uint64_t clear_gen = self->clear_gen;
    uint64_t mod_gen = self->mod_gen;
    PyObject *linkkey = _PyValue_AsObjectAt(link->key, BOX_SITE_FIELD);
    if (linkkey == NULL) {
        lru_cache_prepend_link(self, link);
        PyValue_CLOSE(key);
        PyValue_CLOSE(result);
        return PyValue_NULL;
    }
    res = _PyDict_Pop_KnownHash((PyDictObject *)self->cache, linkkey,
                                link->hash, &popresult);
    Py_DECREF(linkkey);
    if (res < 0) {
        if (PyDict_GET_SIZE(self->cache) > self->maxsize) {
            lru_cache_reset_on_error_lock_held(self, link);
        }
        else if (self->clear_gen == clear_gen &&
                 lru_cache_dict_contains_link_lock_held(self, link))
        {
            lru_cache_prepend_link(self, link);
        }
        else {
            Py_DECREF(link);
        }
        PyValue_CLOSE(key);
        PyValue_CLOSE(result);
        return PyValue_NULL;
    }
    if (res == 0) {
        assert(popresult == NULL);
        if (self->clear_gen == clear_gen &&
            lru_cache_dict_contains_link_lock_held(self, link))
        {
            lru_cache_prepend_link(self, link);
        }
        else {
            Py_DECREF(link);
        }
        PyValue_CLOSE(key);
        return result;
    }

    assert(popresult != NULL);
    bool reused_link = true;
    if (popresult != (PyObject *)link) {
        lru_list_elem *popped = lru_list_elem_CAST(popresult);
        if (popped->prev != NULL) {
            lru_cache_extract_link(popped);
            Py_DECREF(popped);
        }
        if (lru_cache_dict_contains_link_lock_held(self, link)) {
            lru_cache_prepend_link(self, link);
            lru_list_elem *fresh = PyObject_GC_New(lru_list_elem,
                                                   self->lru_list_elem_type);
            if (fresh == NULL) {
                PyObject *exc = PyErr_GetRaisedException();
                if (self->mod_gen != mod_gen ||
                    self->clear_gen != clear_gen ||
                    PyDict_GET_SIZE(self->cache) > self->maxsize)
                {
                    lru_cache_reconcile_lock_held(self);
                }
                Py_DECREF(popresult);
                PyValue_CLOSE(key);
                PyValue_CLOSE(result);
                PyErr_SetRaisedException(exc);
                return PyValue_NULL;
            }
            fresh->prev = NULL;
            fresh->next = NULL;
            fresh->mark = 0;
            link = fresh;
            reused_link = false;
        }
    }
    if (reused_link) {
        oldkey = link->key;
        oldresult = link->result;
    }
    else {
        oldkey = PyValue_NULL;
        oldresult = PyValue_NULL;
    }

    link->hash = hash;
    link->key = PyValue_DUP(key);
    link->result = PyValue_DUP(result);
    _PyValue_CheckHome(link->key);
    _PyValue_CheckHome(link->result);
    if (!reused_link) {
        PyObject_GC_Track(link);
    }
    if (_PyDict_SetValue_KnownHash((PyDictObject *)self->cache, key,
                                   PyValue_FromObjectBorrow((PyObject *)link),
                                   hash) < 0) {
        Py_DECREF(popresult);
        Py_DECREF(link);
        PyValue_XCLOSE(oldkey);
        PyValue_XCLOSE(oldresult);
        PyValue_CLOSE(key);
        PyValue_CLOSE(result);
        return PyValue_NULL;
    }
    self->mod_gen++;
    lru_cache_append_link(self, link);
    if (Py_UNLIKELY(self->mod_gen != mod_gen + 1 ||
                    self->clear_gen != clear_gen ||
                    PyDict_GET_SIZE(self->cache) > self->maxsize))
    {
        lru_cache_reconcile_lock_held(self);
    }
    PyValue_CLOSE(key);
    Py_DECREF(popresult);
    PyValue_XCLOSE(oldkey);
    PyValue_XCLOSE(oldresult);
    return result;
}

static PyValue
bounded_lru_cache_value_vectorcall(PyThreadState *tstate, PyObject *op,
                                   const PyValue *args, size_t nargsf,
                                   PyObject *kwnames)
{
    lru_cache_object *self = lru_cache_object_CAST(op);
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    PyValue key = PyValue_NULL;
    PyValue result = PyValue_NULL;
    Py_hash_t hash = 0;
    int res;

    Py_BEGIN_CRITICAL_SECTION(self);
    res = bounded_lru_cache_get_value_lock_held(self, args, nargs, kwnames,
                                                &result, &key, &hash);
    Py_END_CRITICAL_SECTION();

    if (res < 0) {
        return PyValue_NULL;
    }
    if (res > 0) {
        return result;
    }

    result = _PyValue_VectorcallTstate(tstate, PyValue_FromObjectBorrow(self->func),
                                       args, (size_t)nargs, kwnames);

    Py_BEGIN_CRITICAL_SECTION(self);
    result = bounded_lru_cache_update_value_lock_held(self, result, key, hash);
    Py_END_CRITICAL_SECTION();

    return result;
}

static PyValue
lru_cache_value_call(PyThreadState *tstate, PyObject *op,
                     const PyValue *args, size_t nargsf, PyObject *kwnames)
{
    lru_cache_object *self = lru_cache_object_CAST(op);
    return self->value_call(tstate, op, args, nargsf, kwnames);
}

static PyObject *
lru_cache_new(PyTypeObject *type, PyObject *args, PyObject *kw)
{
    PyObject *func, *maxsize_O, *cache_info_type, *cachedict;
    int typed;
    lru_cache_object *obj;
    Py_ssize_t maxsize;
    PyObject *(*wrapper)(lru_cache_object *, PyObject *, PyObject *);
    _Py_vectorcallvaluefunc value_vectorcall;
    _functools_state *state;
    static char *keywords[] = {"user_function", "maxsize", "typed",
                               "cache_info_type", NULL};

    if (!PyArg_ParseTupleAndKeywords(args, kw, "OOpO:lru_cache", keywords,
                                     &func, &maxsize_O, &typed,
                                     &cache_info_type)) {
        return NULL;
    }

    if (!PyCallable_Check(func)) {
        PyErr_SetString(PyExc_TypeError,
                        "the first argument must be callable");
        return NULL;
    }

    state = get_functools_state_by_type(type);
    if (state == NULL) {
        return NULL;
    }

    /* select the caching function, and make/inc maxsize_O */
    if (maxsize_O == Py_None) {
        wrapper = infinite_lru_cache_wrapper;
        value_vectorcall = infinite_lru_cache_value_vectorcall;
        /* use this only to initialize lru_cache_object attribute maxsize */
        maxsize = -1;
    } else if (PyIndex_Check(maxsize_O)) {
        maxsize = _PyValue_AsSsize_t(PyValue_FromObjectBorrow(maxsize_O), PyExc_OverflowError);
        if (maxsize == -1 && PyErr_Occurred())
            return NULL;
        if (maxsize < 0) {
            maxsize = 0;
        }
        if (maxsize == 0) {
            wrapper = uncached_lru_cache_wrapper;
            value_vectorcall = uncached_lru_cache_value_vectorcall;
        }
        else {
            wrapper = bounded_lru_cache_wrapper;
            value_vectorcall = bounded_lru_cache_value_vectorcall;
        }
    } else {
        PyErr_SetString(PyExc_TypeError, "maxsize should be integer or None");
        return NULL;
    }

    if (!(cachedict = PyDict_New()))
        return NULL;

    obj = (lru_cache_object *)type->tp_alloc(type, 0);
    if (obj == NULL) {
        Py_DECREF(cachedict);
        return NULL;
    }

    obj->root.prev = &obj->root;
    obj->root.next = &obj->root;
    obj->wrapper = wrapper;
    obj->value_call = value_vectorcall;
    obj->typed = typed;
    obj->cache = cachedict;
    obj->func = Py_NewRef(func);
    obj->misses = obj->hits = 0;
    obj->maxsize = maxsize;
    obj->kwd_mark = Py_NewRef(state->kwd_mark);
    obj->lru_list_elem_type = (PyTypeObject*)Py_NewRef(state->lru_list_elem_type);
    obj->cache_info_type = Py_NewRef(cache_info_type);
    obj->dict = NULL;
    obj->weakreflist = NULL;
    obj->clear_gen = 0;
    obj->mod_gen = 0;
    return (PyObject *)obj;
}

static lru_list_elem *
lru_cache_unlink_list(lru_cache_object *self)
{
    lru_list_elem *root = &self->root;
    self->clear_gen++;
    self->mod_gen++;
    lru_list_elem *link = root->next;
    if (link == root)
        return NULL;
    root->prev->next = NULL;
    root->next = root->prev = root;
    for (lru_list_elem *cur = link; cur != NULL; cur = cur->next) {
        cur->prev = NULL;
    }
    return link;
}

static void
lru_cache_clear_list(lru_list_elem *link)
{
    while (link != NULL) {
        lru_list_elem *next = link->next;
        Py_SETREF(link, next);
    }
}

static int
lru_cache_tp_clear(PyObject *op)
{
    lru_cache_object *self = lru_cache_object_CAST(op);
    lru_list_elem *list = lru_cache_unlink_list(self);
    Py_CLEAR(self->cache);
    Py_CLEAR(self->func);
    Py_CLEAR(self->kwd_mark);
    Py_CLEAR(self->lru_list_elem_type);
    Py_CLEAR(self->cache_info_type);
    Py_CLEAR(self->dict);
    lru_cache_clear_list(list);
    return 0;
}

static void
lru_cache_dealloc(PyObject *op)
{
    lru_cache_object *obj = lru_cache_object_CAST(op);
    PyTypeObject *tp = Py_TYPE(obj);
    /* bpo-31095: UnTrack is needed before calling any callbacks */
    PyObject_GC_UnTrack(obj);
    FT_CLEAR_WEAKREFS(op, obj->weakreflist);

    (void)lru_cache_tp_clear(op);
    tp->tp_free(obj);
    Py_DECREF(tp);
}

static PyObject *
lru_cache_call(PyObject *op, PyObject *args, PyObject *kwds)
{
    lru_cache_object *self = lru_cache_object_CAST(op);
    PyObject *result;
    result = self->wrapper(self, args, kwds);
    return result;
}

static PyObject *
lru_cache_descr_get(PyObject *self, PyObject *obj, PyObject *type)
{
    if (obj == Py_None || obj == NULL) {
        return Py_NewRef(self);
    }
    return PyMethod_New(self, obj);
}

/*[clinic input]
@critical_section
_functools._lru_cache_wrapper.cache_info

Report cache statistics
[clinic start generated code]*/

static PyValue
_functools__lru_cache_wrapper_cache_info_impl(PyObject *self)
/*[clinic end generated code: output=bf8475911506cbbb input=00e1acb31aa21ecc]*/
{
    lru_cache_object *_self = (lru_cache_object *) self;
    if (_self->cache_info_type == NULL) {
        PyErr_SetString(PyExc_RuntimeError,
                        "lru_cache_wrapper has been cleared");
        return PyValue_NULL;
    }
    Py_ssize_t currsize = _self->cache != NULL ? PyDict_GET_SIZE(_self->cache) : 0;
    if (_self->maxsize == -1) {
        return _PyValue_FromObjectResult(PyObject_CallFunction(_self->cache_info_type, "nnOn",
                                     FT_ATOMIC_LOAD_SSIZE_RELAXED(_self->hits),
                                     FT_ATOMIC_LOAD_SSIZE_RELAXED(_self->misses),
                                     Py_None,
                                     currsize));
    }
    return _PyValue_FromObjectResult(PyObject_CallFunction(_self->cache_info_type, "nnnn",
                                 FT_ATOMIC_LOAD_SSIZE_RELAXED(_self->hits),
                                 FT_ATOMIC_LOAD_SSIZE_RELAXED(_self->misses),
                                 _self->maxsize,
                                 currsize));
}

/*[clinic input]
@critical_section
_functools._lru_cache_wrapper.cache_clear

Clear the cache and cache statistics
[clinic start generated code]*/

static PyValue
_functools__lru_cache_wrapper_cache_clear_impl(PyObject *self)
/*[clinic end generated code: output=facc0f2908d017c1 input=dfa33acbecf8b4b2]*/
{
    lru_cache_object *_self = (lru_cache_object *) self;
    lru_list_elem *list = lru_cache_unlink_list(_self);
    FT_ATOMIC_STORE_SSIZE_RELAXED(_self->hits, 0);
    FT_ATOMIC_STORE_SSIZE_RELAXED(_self->misses, 0);
    if (_self->cache != NULL) {
        if (_self->wrapper == bounded_lru_cache_wrapper) {
            /* The critical section on the lru cache itself protects the dictionary
               for bounded_lru_cache instances. */
            _PyDict_Clear_LockHeld(_self->cache);
        } else {
            PyDict_Clear(_self->cache);
        }
    }
    lru_cache_clear_list(list);
    return PyValue_None;
}

static PyObject *
lru_cache_reduce(PyObject *self, PyObject *Py_UNUSED(dummy))
{
    return PyObject_GetAttrString(self, "__qualname__");
}

/*[clinic input]
_functools._lru_cache_wrapper.__copy__

Return a copy of the wrapper, which is the wrapper itself.
[clinic start generated code]*/

static PyValue
_functools__lru_cache_wrapper___copy___impl(PyObject *self)
/*[clinic end generated code: output=e8d611a05268693b input=41d000bde05efb2b]*/
{
    return PyValue_DUP(PyValue_FromObjectBorrow(self));
}

/*[clinic input]
_functools._lru_cache_wrapper.__deepcopy__

    memo: object
    /

Return a deep copy of the wrapper, which is the wrapper itself.
[clinic start generated code]*/

static PyValue
_functools__lru_cache_wrapper___deepcopy___impl(PyObject *self,
                                                PyValueBorrow memo)
/*[clinic end generated code: output=08961a6c156a91e3 input=84f706565f55ce46]*/
{
    return PyValue_DUP(PyValue_FromObjectBorrow(self));
}

static int
lru_cache_tp_traverse(PyObject *op, visitproc visit, void *arg)
{
    lru_cache_object *self = lru_cache_object_CAST(op);
    Py_VISIT(Py_TYPE(self));
    lru_list_elem *link = self->root.next;
    while (link != &self->root) {
        lru_list_elem *next = link->next;
        /* Each link is GC-tracked and traverses its own key, result, and type;
           the list visits only the reference owned by the doubly-linked list. */
        Py_VISIT(link);
        link = next;
    }
    Py_VISIT(self->cache);
    Py_VISIT(self->func);
    Py_VISIT(self->kwd_mark);
    Py_VISIT(self->lru_list_elem_type);
    Py_VISIT(self->cache_info_type);
    Py_VISIT(self->dict);
    return 0;
}


PyDoc_STRVAR(lru_cache_doc,
"Create a cached callable that wraps another function.\n\
\n\
user_function:      the function being cached\n\
\n\
maxsize:  0         for no caching\n\
          None      for unlimited cache size\n\
          n         for a bounded cache\n\
\n\
typed:    False     cache f(3) and f(3.0) as identical calls\n\
          True      cache f(3) and f(3.0) as distinct calls\n\
\n\
cache_info_type:    namedtuple class with the fields:\n\
                        hits misses currsize maxsize\n"
);

static PyMethodDef lru_cache_methods[] = {
    _FUNCTOOLS__LRU_CACHE_WRAPPER_CACHE_INFO_METHODDEF
    _FUNCTOOLS__LRU_CACHE_WRAPPER_CACHE_CLEAR_METHODDEF
    {"__reduce__", lru_cache_reduce, METH_NOARGS},
    _FUNCTOOLS__LRU_CACHE_WRAPPER___COPY___METHODDEF
    _FUNCTOOLS__LRU_CACHE_WRAPPER___DEEPCOPY___METHODDEF
    {NULL}
};

static PyGetSetDef lru_cache_getsetlist[] = {
    {"__dict__", PyObject_GenericGetDict, PyObject_GenericSetDict},
    {NULL}
};

static PyMemberDef lru_cache_memberlist[] = {
    {"__dictoffset__", Py_T_PYSSIZET,
     offsetof(lru_cache_object, dict), Py_READONLY},
    {"__weaklistoffset__", Py_T_PYSSIZET,
     offsetof(lru_cache_object, weakreflist), Py_READONLY},
    {NULL}  /* Sentinel */
};

static PyType_Slot lru_cache_type_slots[] = {
    {Py_tp_dealloc, lru_cache_dealloc},
    {Py_tp_call, lru_cache_call},
    {_Py_value_call, lru_cache_value_call},
    {Py_tp_doc, (void *)lru_cache_doc},
    {Py_tp_traverse, lru_cache_tp_traverse},
    {Py_tp_clear, lru_cache_tp_clear},
    {Py_tp_methods, lru_cache_methods},
    {Py_tp_members, lru_cache_memberlist},
    {Py_tp_getset, lru_cache_getsetlist},
    {Py_tp_descr_get, lru_cache_descr_get},
    {Py_tp_new, lru_cache_new},
    {0, 0}
};

static PyType_Spec lru_cache_type_spec = {
    .name = "functools._lru_cache_wrapper",
    .basicsize = sizeof(lru_cache_object),
    .flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC |
             Py_TPFLAGS_METHOD_DESCRIPTOR | Py_TPFLAGS_IMMUTABLETYPE,
    .slots = lru_cache_type_slots
};


/* module level code ********************************************************/

PyDoc_STRVAR(_functools_doc,
"Tools that operate on functions.");

static PyMethodDef _functools_methods[] = {
    _FUNCTOOLS_REDUCE_METHODDEF
    _FUNCTOOLS_CMP_TO_KEY_METHODDEF
    {NULL,              NULL}           /* sentinel */
};

static int
_functools_exec(PyObject *module)
{
    _functools_state *state = get_functools_state(module);
    state->kwd_mark = _PyObject_CallNoArgs((PyObject *)&PyBaseObject_Type);
    if (state->kwd_mark == NULL) {
        return -1;
    }

    state->placeholder_type = (PyTypeObject *)PyType_FromModuleAndSpec(module,
        &placeholder_type_spec, NULL);
    if (state->placeholder_type == NULL) {
        return -1;
    }
    if (PyModule_AddType(module, state->placeholder_type) < 0) {
        return -1;
    }

    PyObject *placeholder = PyObject_CallNoArgs((PyObject *)state->placeholder_type);
    if (placeholder == NULL) {
        return -1;
    }
    if (PyModule_AddObjectRef(module, "Placeholder", placeholder) < 0) {
        Py_DECREF(placeholder);
        return -1;
    }
    Py_DECREF(placeholder);

    state->partial_type = (PyTypeObject *)PyType_FromModuleAndSpec(module,
        &partial_type_spec, NULL);
    if (state->partial_type == NULL) {
        return -1;
    }
    if (PyModule_AddType(module, state->partial_type) < 0) {
        return -1;
    }

    PyObject *lru_cache_type = PyType_FromModuleAndSpec(module,
        &lru_cache_type_spec, NULL);
    if (lru_cache_type == NULL) {
        return -1;
    }
    if (PyModule_AddType(module, (PyTypeObject *)lru_cache_type) < 0) {
        Py_DECREF(lru_cache_type);
        return -1;
    }
    Py_DECREF(lru_cache_type);

    state->keyobject_type = (PyTypeObject *)PyType_FromModuleAndSpec(module,
        &keyobject_type_spec, NULL);
    if (state->keyobject_type == NULL) {
        return -1;
    }
    // keyobject_type is used only internally.
    // So we don't expose it in module namespace.

    state->lru_list_elem_type = (PyTypeObject *)PyType_FromModuleAndSpec(
        module, &lru_list_elem_type_spec, NULL);
    if (state->lru_list_elem_type == NULL) {
        return -1;
    }
    // lru_list_elem is used only in _lru_cache_wrapper.
    // So we don't expose it in module namespace.

    return 0;
}

static int
_functools_traverse(PyObject *module, visitproc visit, void *arg)
{
    _functools_state *state = get_functools_state(module);
    Py_VISIT(state->kwd_mark);
    Py_VISIT(state->placeholder_type);
    Py_VISIT(state->placeholder);
    Py_VISIT(state->partial_type);
    Py_VISIT(state->keyobject_type);
    Py_VISIT(state->lru_list_elem_type);
    return 0;
}

static int
_functools_clear(PyObject *module)
{
    _functools_state *state = get_functools_state(module);
    Py_CLEAR(state->kwd_mark);
    Py_CLEAR(state->placeholder_type);
    Py_CLEAR(state->placeholder);
    Py_CLEAR(state->partial_type);
    Py_CLEAR(state->keyobject_type);
    Py_CLEAR(state->lru_list_elem_type);
    return 0;
}

static void
_functools_free(void *module)
{
    (void)_functools_clear((PyObject *)module);
}

static struct PyModuleDef_Slot _functools_slots[] = {
    _Py_ABI_SLOT,
    {Py_mod_exec, _functools_exec},
    {Py_mod_multiple_interpreters, Py_MOD_PER_INTERPRETER_GIL_SUPPORTED},
    {Py_mod_gil, Py_MOD_GIL_NOT_USED},
    {0, NULL}
};

static struct PyModuleDef _functools_module = {
    PyModuleDef_HEAD_INIT,
    .m_name = "_functools",
    .m_doc = _functools_doc,
    .m_size = sizeof(_functools_state),
    .m_methods = _functools_methods,
    .m_slots = _functools_slots,
    .m_traverse = _functools_traverse,
    .m_clear = _functools_clear,
    .m_free = _functools_free,
};

PyMODINIT_FUNC
PyInit__functools(void)
{
    return PyModuleDef_Init(&_functools_module);
}
