#include "parts.h"
#include "util.h"

static PyObject *
dict_containsstring(PyObject *self, PyObject *args)
{
    PyObject *obj;
    const char *key;
    Py_ssize_t size;
    if (!PyArg_ParseTuple(args, "Oz#", &obj, &key, &size)) {
        return NULL;
    }
    NULLABLE(obj);
    RETURN_INT(PyDict_ContainsString(obj, key));
}

static PyObject *
dict_getitemref(PyObject *self, PyObject *args)
{
    PyObject *obj, *attr_name, *value = UNINITIALIZED_PTR;
    if (!PyArg_ParseTuple(args, "OO", &obj, &attr_name)) {
        return NULL;
    }
    NULLABLE(obj);
    NULLABLE(attr_name);

    switch (PyDict_GetItemRef(obj, attr_name, &value)) {
        case -1:
            assert(value == NULL);
            return NULL;
        case 0:
            assert(value == NULL);
            return Py_NewRef(PyExc_KeyError);
        case 1:
            return value;
        default:
            Py_FatalError("PyMapping_GetItemRef() returned invalid code");
            Py_UNREACHABLE();
    }
}

static PyObject *
dict_getitemstringref(PyObject *self, PyObject *args)
{
    PyObject *obj, *value = UNINITIALIZED_PTR;
    const char *attr_name;
    Py_ssize_t size;
    if (!PyArg_ParseTuple(args, "Oz#", &obj, &attr_name, &size)) {
        return NULL;
    }
    NULLABLE(obj);

    switch (PyDict_GetItemStringRef(obj, attr_name, &value)) {
        case -1:
            assert(value == NULL);
            return NULL;
        case 0:
            assert(value == NULL);
            return Py_NewRef(PyExc_KeyError);
        case 1:
            return value;
        default:
            Py_FatalError("PyDict_GetItemStringRef() returned invalid code");
            Py_UNREACHABLE();
    }
}

static PyObject *
dict_setdefaultref(PyObject *self, PyObject *args)
{
    PyObject *obj, *key, *default_value, *result = UNINITIALIZED_PTR;
    if (!PyArg_ParseTuple(args, "OOO", &obj, &key, &default_value)) {
        return NULL;
    }
    NULLABLE(obj);
    NULLABLE(key);
    NULLABLE(default_value);
    switch (PyDict_SetDefaultRef(obj, key, default_value, &result)) {
        case -1:
            assert(result == NULL);
            return NULL;
        case 0:
            assert(result == default_value);
            return result;
        case 1:
            return result;
        default:
            Py_FatalError("PyDict_SetDefaultRef() returned invalid code");
            Py_UNREACHABLE();
    }
}

static PyObject *
dict_next(PyObject *self, PyObject *args)
{
    PyObject *mapping, *key = UNINITIALIZED_PTR, *value = UNINITIALIZED_PTR;
    Py_ssize_t pos;
    if (!PyArg_ParseTuple(args, "On", &mapping, &pos)) {
        return NULL;
    }
    NULLABLE(mapping);
    int rc = PyDict_NextEntryRef(mapping, &pos, &key, &value);
    if (rc < 0) {
        return NULL;
    }
    if (rc == 0) {
        assert(key == NULL);
        assert(value == NULL);
        Py_RETURN_NONE;
    }
    PyObject *res = Py_BuildValue("inOO", rc, pos, key, value);
    Py_DECREF(key);
    Py_DECREF(value);
    return res;
}

static PyObject *
dict_pop(PyObject *self, PyObject *args)
{
    // Test PyDict_Pop(dict, key, &value)
    PyObject *dict, *key;
    if (!PyArg_ParseTuple(args, "OO", &dict, &key)) {
        return NULL;
    }
    NULLABLE(dict);
    NULLABLE(key);
    PyObject *result = UNINITIALIZED_PTR;
    int res = PyDict_Pop(dict, key,  &result);
    if (res < 0) {
        assert(result == NULL);
        return NULL;
    }
    if (res == 0) {
        assert(result == NULL);
        result = Py_NewRef(Py_None);
    }
    else {
        assert(result != NULL);
    }
    return Py_BuildValue("iN", res, result);
}

static PyObject *
dict_pop_null(PyObject *self, PyObject *args)
{
    // Test PyDict_Pop(dict, key, NULL)
    PyObject *dict, *key;
    if (!PyArg_ParseTuple(args, "OO", &dict, &key)) {
        return NULL;
    }
    NULLABLE(dict);
    NULLABLE(key);
    RETURN_INT(PyDict_Pop(dict, key,  NULL));
}

static PyObject *
dict_popstring(PyObject *self, PyObject *args)
{
    PyObject *dict;
    const char *key;
    Py_ssize_t key_size;
    if (!PyArg_ParseTuple(args, "Oz#", &dict, &key, &key_size)) {
        return NULL;
    }
    NULLABLE(dict);
    PyObject *result = UNINITIALIZED_PTR;
    int res = PyDict_PopString(dict, key,  &result);
    if (res < 0) {
        assert(result == NULL);
        return NULL;
    }
    if (res == 0) {
        assert(result == NULL);
        result = Py_NewRef(Py_None);
    }
    else {
        assert(result != NULL);
    }
    return Py_BuildValue("iN", res, result);
}

static PyObject *
dict_popstring_null(PyObject *self, PyObject *args)
{
    PyObject *dict;
    const char *key;
    Py_ssize_t key_size;
    if (!PyArg_ParseTuple(args, "Oz#", &dict, &key, &key_size)) {
        return NULL;
    }
    NULLABLE(dict);
    RETURN_INT(PyDict_PopString(dict, key,  NULL));
}


static int
test_dict_inner(PyObject *self, int count)
{
    Py_ssize_t pos = 0, iterations = 0;
    int i;
    PyObject *dict = PyDict_New();
    PyObject *v, *k;

    if (dict == NULL)
        return -1;

    for (i = 0; i < count; i++) {
        v = PyLong_FromLong(i);
        if (v == NULL) {
            goto error;
        }
        if (PyDict_SetItem(dict, v, v) < 0) {
            Py_DECREF(v);
            goto error;
        }
        Py_DECREF(v);
    }

    int rc;
    while ((rc = PyDict_NextEntryRef(dict, &pos, &k, &v)) > 0) {
        PyObject *o;
        iterations++;

        i = PyLong_AS_LONG(v) + 1;
        o = PyLong_FromLong(i);
        if (o == NULL) {
            Py_DECREF(k);
            Py_DECREF(v);
            goto error;
        }
        int err = PyDict_SetItem(dict, k, o);
        Py_DECREF(o);
        Py_DECREF(k);
        Py_DECREF(v);
        if (err < 0) {
            goto error;
        }
    }
    if (rc < 0) {
        goto error;
    }

    Py_DECREF(dict);

    if (iterations != count) {
        PyErr_SetString(
            PyExc_AssertionError,
            "test_dict_iteration: dict iteration went wrong ");
        return -1;
    } else {
        return 0;
    }
error:
    Py_DECREF(dict);
    return -1;
}


static PyObject*
test_dict_iteration(PyObject* self, PyObject *Py_UNUSED(ignored))
{
    int i;

    for (i = 0; i < 200; i++) {
        if (test_dict_inner(self, i) < 0) {
            return NULL;
        }
    }

    Py_RETURN_NONE;
}


static PyObject *
frozendict_check(PyObject *self, PyObject *obj)
{
    NULLABLE(obj);
    return PyLong_FromLong(PyFrozenDict_Check(obj));
}

static PyObject *
frozendict_checkexact(PyObject *self, PyObject *obj)
{
    NULLABLE(obj);
    return PyLong_FromLong(PyFrozenDict_CheckExact(obj));
}

static PyObject *
anydict_check(PyObject *self, PyObject *obj)
{
    NULLABLE(obj);
    return PyLong_FromLong(PyAnyDict_Check(obj));
}

static PyObject *
anydict_checkexact(PyObject *self, PyObject *obj)
{
    NULLABLE(obj);
    return PyLong_FromLong(PyAnyDict_CheckExact(obj));
}


static PyObject *
frozendict_new(PyObject *self, PyObject *obj)
{
    NULLABLE(obj);
    return PyFrozenDict_New(obj);
}

/* Call the dict API named by the first argument with an unrelated exception
 * pending. With keys that run no Python, the API behaves as with none
 * pending and keeps that exception. Return (status, result or None). */
static PyObject *
dict_with_pending_exception(PyObject *self, PyObject *args)
{
    const char *api;
    PyObject *dict, *key, *value;
    if (!PyArg_ParseTuple(args, "sOOO", &api, &dict, &key, &value)) {
        return NULL;
    }
    const char *name = PyUnicode_AsUTF8(key);
    if (name == NULL) {
        return NULL;
    }
    PyObject *marker = PyObject_CallFunction(PyExc_ValueError, "s", "pending");
    if (marker == NULL) {
        return NULL;
    }
    PyObject *result = NULL;
    int status;
    PyErr_SetRaisedException(Py_NewRef(marker));
    if (strcmp(api, "GetItemRef") == 0) {
        status = PyDict_GetItemRef(dict, key, &result);
    }
    else if (strcmp(api, "GetItemStringRef") == 0) {
        status = PyDict_GetItemStringRef(dict, name, &result);
    }
    else if (strcmp(api, "Contains") == 0) {
        status = PyDict_Contains(dict, key);
    }
    else if (strcmp(api, "ContainsString") == 0) {
        status = PyDict_ContainsString(dict, name);
    }
    else if (strcmp(api, "SetItem") == 0) {
        status = PyDict_SetItem(dict, key, value);
    }
    else if (strcmp(api, "SetItemString") == 0) {
        status = PyDict_SetItemString(dict, name, value);
    }
    else if (strcmp(api, "DelItem") == 0) {
        status = PyDict_DelItem(dict, key);
    }
    else if (strcmp(api, "DelItemString") == 0) {
        status = PyDict_DelItemString(dict, name);
    }
    else if (strcmp(api, "SetDefaultRef") == 0) {
        status = PyDict_SetDefaultRef(dict, key, value, &result);
    }
    else if (strcmp(api, "Pop") == 0) {
        status = PyDict_Pop(dict, key, &result);
    }
    else if (strcmp(api, "PopString") == 0) {
        status = PyDict_PopString(dict, name, &result);
    }
    else if (strcmp(api, "GenericGetDict") == 0) {
        result = PyObject_GenericGetDict(dict, NULL);
        status = result == NULL ? -1 : 0;
    }
    else {
        PyErr_Clear();
        Py_DECREF(marker);
        PyErr_Format(PyExc_ValueError, "unknown dict API %s", api);
        return NULL;
    }
    PyObject *observed = PyErr_GetRaisedException();
    PyObject *report = NULL;
    if (observed == marker) {
        report = Py_BuildValue("iO", status, result != NULL ? result : Py_None);
    }
    else if (observed == NULL) {
        PyErr_SetString(PyExc_AssertionError, "the pending exception was lost");
    }
    else {
        PyErr_Format(PyExc_AssertionError,
                     "the pending exception was replaced by %R", observed);
    }
    Py_XDECREF(observed);
    Py_XDECREF(result);
    Py_DECREF(marker);
    return report;
}

/* ---- Iter 30A public C-API compatibility & unboxed scalar tests -------- */
#include "cpython/pyvalue_borrow_compat.h"

typedef struct {
    PyMemAllocatorEx saved;
    Py_ssize_t fail_at;   /* 1-based allocation index to fail; 0 = never fail */
    Py_ssize_t count;     /* total allocations observed while installed */
    int failed;
} Iter30AllocHook;

static int
iter30_alloc_should_fail(Iter30AllocHook *h)
{
    h->count++;
    if (h->fail_at > 0 && h->count == h->fail_at) {
        h->failed = 1;
        return 1;
    }
    return 0;
}

static void *
iter30_malloc(void *ctx, size_t size)
{
    Iter30AllocHook *h = (Iter30AllocHook *)ctx;
    if (iter30_alloc_should_fail(h)) return NULL;
    return h->saved.malloc(h->saved.ctx, size);
}

static void *
iter30_calloc(void *ctx, size_t nelem, size_t elsize)
{
    Iter30AllocHook *h = (Iter30AllocHook *)ctx;
    if (iter30_alloc_should_fail(h)) return NULL;
    return h->saved.calloc(h->saved.ctx, nelem, elsize);
}

static void *
iter30_realloc(void *ctx, void *ptr, size_t new_size)
{
    Iter30AllocHook *h = (Iter30AllocHook *)ctx;
    if (iter30_alloc_should_fail(h)) return NULL;
    return h->saved.realloc(h->saved.ctx, ptr, new_size);
}

static void
iter30_free(void *ctx, void *ptr)
{
    Iter30AllocHook *h = (Iter30AllocHook *)ctx;
    h->saved.free(h->saved.ctx, ptr);
}

static void
iter30_alloc_install(Iter30AllocHook *h, Py_ssize_t fail_at)
{
    PyMem_GetAllocator(PYMEM_DOMAIN_OBJ, &h->saved);
    h->fail_at = fail_at;
    h->count = 0;
    h->failed = 0;
    PyMemAllocatorEx hooks = {
        h, iter30_malloc, iter30_calloc, iter30_realloc, iter30_free
    };
    PyMem_SetAllocator(PYMEM_DOMAIN_OBJ, &hooks);
}

static void
iter30_alloc_uninstall(Iter30AllocHook *h)
{
    PyMem_SetAllocator(PYMEM_DOMAIN_OBJ, &h->saved);
}

/* C01: Verify PyCell_SET matches CPython's zero-refcount-adjustment raw setter
 * contract (neither dups incoming ref nor closes displaced owner). */
static PyObject *
iter30a_test_cell_set_ownership(PyObject *Py_UNUSED(self), PyObject *Py_UNUSED(args))
{
    PyObject *lst = PyList_New(0);
    if (lst == NULL) {
        return NULL;
    }
    PyObject *cell = PyCell_New(lst);
    if (cell == NULL) {
        Py_DECREF(lst);
        return NULL;
    }
    /* Drop our local reference so cell is the SOLE owner of lst (refcnt == 1). */
    Py_DECREF(lst);
    if (Py_REFCNT(lst) != 1) {
        Py_DECREF(cell);
        PyErr_SetString(PyExc_AssertionError, "expected sole cell ownership (refcnt == 1)");
        return NULL;
    }

    /* Classic CPython raw-setter ownership-transfer sequence:
     * old = PyCell_GET(cell); PyCell_SET(cell, NULL); Py_XDECREF(old); */
    PyObject *old = PyCell_GET(cell);
    if (old != lst || Py_REFCNT(old) != 1) {
        Py_DECREF(cell);
        PyErr_SetString(PyExc_AssertionError, "PyCell_GET did not return sole-owned object");
        return NULL;
    }
    PyCell_SET(cell, NULL);
    if (Py_REFCNT(old) != 1) {
        Py_DECREF(cell);
        PyErr_SetString(PyExc_AssertionError, "PyCell_SET closed displaced owner");
        return NULL;
    }
    if (PyCell_GET(cell) != NULL) {
        Py_DECREF(old);
        Py_DECREF(cell);
        PyErr_SetString(PyExc_AssertionError, "PyCell_SET(cell, NULL) did not clear cell");
        return NULL;
    }
    Py_XDECREF(old);  /* Frees lst once; double-free if PyCell_SET decref'd it. */

    /* Transfer a brand-new heap reference into the empty cell: refcnt must stay 1. */
    PyObject *fresh1 = PyList_New(0);
    if (fresh1 == NULL) {
        Py_DECREF(cell);
        return NULL;
    }
    PyCell_SET(cell, fresh1);
    if (Py_REFCNT(fresh1) != 1) {
        Py_DECREF(cell);
        PyErr_SetString(PyExc_AssertionError, "PyCell_SET unexpectedly incremented refcnt");
        return NULL;
    }

    /* Replace fresh1 with fresh2 using raw ownership transfer. */
    PyObject *fresh2 = PyList_New(0);
    if (fresh2 == NULL) {
        Py_DECREF(cell);
        return NULL;
    }
    PyObject *displaced = PyCell_GET(cell);
    PyCell_SET(cell, fresh2);
    if (displaced != fresh1 || Py_REFCNT(displaced) != 1 || Py_REFCNT(fresh2) != 1) {
        Py_DECREF(cell);
        PyErr_SetString(PyExc_AssertionError, "PyCell_SET replacement refcount mismatch");
        return NULL;
    }
    Py_DECREF(displaced);

    /* Replace fresh2 with immortal Py_None (no refcnt change, valid home tag). */
    PyObject *displaced2 = PyCell_GET(cell);
    PyCell_SET(cell, Py_None);
    if (displaced2 != fresh2 || Py_REFCNT(displaced2) != 1) {
        Py_DECREF(cell);
        PyErr_SetString(PyExc_AssertionError, "PyCell_SET(Py_None) displaced refcnt mismatch");
        return NULL;
    }
    Py_DECREF(displaced2);
    if (PyCell_GET(cell) != Py_None) {
        Py_DECREF(cell);
        PyErr_SetString(PyExc_AssertionError, "PyCell_GET after PyCell_SET(Py_None) failed");
        return NULL;
    }

    /* Transfer a newly boxed inline float into cell: canonicalized without leak. */
    PyObject *fbox = PyFloat_FromDouble(3.5);
    if (fbox == NULL) {
        Py_DECREF(cell);
        return NULL;
    }
    PyCell_SET(cell, fbox);
    PyObject *got = PyCell_Get(cell);
    if (got == NULL) {
        Py_DECREF(cell);
        return NULL;
    }
    double val = PyFloat_AsDouble(got);
    Py_DECREF(got);
    Py_DECREF(cell);
    if (val != 3.5) {
        PyErr_SetString(PyExc_AssertionError, "cell inline float round-trip mismatch");
        return NULL;
    }
    Py_RETURN_TRUE;
}

/* C10: Normal PyDict_Next compat iteration over inline ints/floats and objects. */
static PyObject *
iter30a_dict_borrow_next_all(PyObject *Py_UNUSED(self), PyObject *dict)
{
    PyObject *out = PyList_New(0);
    if (out == NULL) {
        return NULL;
    }
    Py_ssize_t pos = 0;
    PyObject *key = NULL;
    PyObject *value = NULL;
    while (PyDict_Next(dict, &pos, &key, &value)) {
        PyObject *pair = PyTuple_Pack(2, key, value);
        if (pair == NULL) {
            Py_DECREF(out);
            return NULL;
        }
        if (PyList_Append(out, pair) < 0) {
            Py_DECREF(pair);
            Py_DECREF(out);
            return NULL;
        }
        Py_DECREF(pair);
    }
    if (PyErr_Occurred()) {
        Py_DECREF(out);
        return NULL;
    }
    return out;
}

/* C10: Inject PYMEM_DOMAIN_OBJ OOM during PyDict_Next scalar boxing and verify
 * pos, *pkey, and *pvalue are untouched and MemoryError is set cleanly. */
static PyObject *
iter30a_dict_borrow_next_oom(PyObject *Py_UNUSED(self), PyObject *args)
{
    PyObject *dict;
    Py_ssize_t fail_at;
    if (!PyArg_ParseTuple(args, "On", &dict, &fail_at)) {
        return NULL;
    }
    PyObject *sentinel_k = PyLong_FromLong(111111);
    PyObject *sentinel_v = PyLong_FromLong(222222);
    if (sentinel_k == NULL || sentinel_v == NULL) {
        Py_XDECREF(sentinel_k);
        Py_XDECREF(sentinel_v);
        return NULL;
    }
    Py_ssize_t pos = 0;
    PyObject *key = sentinel_k;
    PyObject *value = sentinel_v;
    Iter30AllocHook hook;
    iter30_alloc_install(&hook, fail_at);
    int rc = PyDict_Next(dict, &pos, &key, &value);
    iter30_alloc_uninstall(&hook);

    int had_oom = PyErr_ExceptionMatches(PyExc_MemoryError);
    PyErr_Clear();
    int k_untouched = (key == sentinel_k);
    int v_untouched = (value == sentinel_v);
    Py_DECREF(sentinel_k);
    Py_DECREF(sentinel_v);
    return Py_BuildValue("(iniiii)", rc, pos, k_untouched, v_untouched, had_oom, hook.failed);
}

/* C05/C08/C09: Direct PyObject_Call((PyObject *)&PyDict_Type, args, kwargs). */
static PyObject *
iter30a_call_dict(PyObject *Py_UNUSED(self), PyObject *args)
{
    PyObject *call_args;
    PyObject *call_kwargs;
    if (!PyArg_ParseTuple(args, "OO", &call_args, &call_kwargs)) {
        return NULL;
    }
    return PyObject_Call((PyObject *)&PyDict_Type, call_args,
                         call_kwargs == Py_None ? NULL : call_kwargs);
}

/* Pre-Wheel #1: Verify zero heap allocations on inline int/float extraction
 * via PyList_GetValue / PyTuple_GetValue / PyValue_AsInt64 / PyValue_AsDouble
 * / PyValue_Close and direct PyList_GetInt64 / PyList_GetDouble /
 * PyTuple_GetInt64 / PyTuple_GetDouble (both checked and unchecked). */
static PyObject *
iter30a_scalar_zero_box_check(PyObject *Py_UNUSED(self), PyObject *args)
{
    PyObject *int_list, *int_tuple, *flt_list, *flt_tuple;
    if (!PyArg_ParseTuple(args, "OOOO", &int_list, &int_tuple, &flt_list, &flt_tuple)) {
        return NULL;
    }
    Py_ssize_t ni = PyList_GET_SIZE(int_list);
    Py_ssize_t nf = PyList_GET_SIZE(flt_list);
    int64_t sum_il = 0, sum_it = 0, sum_il_dir = 0, sum_it_dir = 0;
    double sum_fl = 0.0, sum_ft = 0.0, sum_fl_dir = 0.0, sum_ft_dir = 0.0;
    int inline_ok = 1;

    Iter30AllocHook hook;
    iter30_alloc_install(&hook, 1);  /* Fail on very first object allocation! */

    for (Py_ssize_t i = 0; i < ni; i++) {
        PyValue vl = PyList_GetValue(int_list, i);
        PyValue vt = PyTuple_GetValue(int_tuple, i);
        if (!PyValue_IsInlineInt(vl) || !PyValue_IsInlineInt(vt) ||
            PyValue_IsNull(vl) || PyValue_IsObject(vl) || PyValue_IsInlineFloat(vl))
        {
            inline_ok = 0;
        }
        int64_t a = 0, b = 0, c = 0, d = 0;
        if (PyValue_AsInt64(vl, &a) < 0 || PyValue_AsInt64(vt, &b) < 0) {
            PyValue_Close(vl);
            PyValue_Close(vt);
            iter30_alloc_uninstall(&hook);
            return NULL;
        }
        PyValue_Close(vl);
        PyValue_Close(vt);
        sum_il += a;
        sum_it += b;

        if (PyList_GetInt64(int_list, i, &c) < 0 ||
            PyTuple_GetInt64(int_tuple, i, &d) < 0)
        {
            iter30_alloc_uninstall(&hook);
            return NULL;
        }
        sum_il_dir += c;
        sum_it_dir += d;

        int64_t e = 0, f = 0;
        if (PyList_GET_INT64(int_list, i, &e) < 0 ||
            PyTuple_GET_INT64(int_tuple, i, &f) < 0 ||
            e != c || f != d)
        {
            iter30_alloc_uninstall(&hook);
            if (!PyErr_Occurred()) {
                PyErr_SetString(PyExc_AssertionError, "GET_INT64 mismatch");
            }
            return NULL;
        }
    }

    for (Py_ssize_t i = 0; i < nf; i++) {
        PyValue vl = PyList_GET_VALUE(flt_list, i);
        PyValue vt = PyTuple_GET_VALUE(flt_tuple, i);
        if (!PyValue_IsInlineFloat(vl) || !PyValue_IsInlineFloat(vt) ||
            PyValue_IsNull(vl) || PyValue_IsObject(vl) || PyValue_IsInlineInt(vl))
        {
            inline_ok = 0;
        }
        double a = PyValue_AsDouble(vl);
        double b = PyValue_AsDouble(vt);
        PyValue_Close(vl);
        PyValue_Close(vt);
        sum_fl += a;
        sum_ft += b;

        double c = PyList_GetDouble(flt_list, i);
        double d = PyTuple_GetDouble(flt_tuple, i);
        double e = PyList_GET_DOUBLE(flt_list, i);
        double f = PyTuple_GET_DOUBLE(flt_tuple, i);
        if (e != c || f != d) {
            iter30_alloc_uninstall(&hook);
            PyErr_SetString(PyExc_AssertionError, "GET_DOUBLE mismatch");
            return NULL;
        }
        sum_fl_dir += c;
        sum_ft_dir += d;
    }

    iter30_alloc_uninstall(&hook);
    if (PyErr_Occurred()) {
        return NULL;
    }
    return Py_BuildValue("(iLLddLLddn)", inline_ok,
                         (long long)sum_il, (long long)sum_it, sum_fl, sum_ft,
                         (long long)sum_il_dir, (long long)sum_it_dir,
                         sum_fl_dir, sum_ft_dir, hook.count);
}

/* Pre-Wheel #1: Direct checked scalar extractors for fallback/error/mutation tests. */
static PyObject *
iter30a_list_get_int64(PyObject *Py_UNUSED(self), PyObject *args)
{
    PyObject *seq;
    Py_ssize_t i;
    if (!PyArg_ParseTuple(args, "On", &seq, &i)) return NULL;
    int64_t val = 0;
    if (PyList_GetInt64(seq, i, &val) < 0) return NULL;
    return PyLong_FromLongLong(val);
}

static PyObject *
iter30a_list_get_double(PyObject *Py_UNUSED(self), PyObject *args)
{
    PyObject *seq;
    Py_ssize_t i;
    if (!PyArg_ParseTuple(args, "On", &seq, &i)) return NULL;
    double val = PyList_GetDouble(seq, i);
    if (val == -1.0 && PyErr_Occurred()) return NULL;
    return PyFloat_FromDouble(val);
}

static PyObject *
iter30a_tuple_get_int64(PyObject *Py_UNUSED(self), PyObject *args)
{
    PyObject *seq;
    Py_ssize_t i;
    if (!PyArg_ParseTuple(args, "On", &seq, &i)) return NULL;
    int64_t val = 0;
    if (PyTuple_GetInt64(seq, i, &val) < 0) return NULL;
    return PyLong_FromLongLong(val);
}

static PyObject *
iter30a_tuple_get_double(PyObject *Py_UNUSED(self), PyObject *args)
{
    PyObject *seq;
    Py_ssize_t i;
    if (!PyArg_ParseTuple(args, "On", &seq, &i)) return NULL;
    double val = PyTuple_GetDouble(seq, i);
    if (val == -1.0 && PyErr_Occurred()) return NULL;
    return PyFloat_FromDouble(val);
}

/* Pre-Wheel #1: 1M-element unboxed sum microbenchmark + alloc counter. */
static PyObject *
iter30a_bench_scalar_sum(PyObject *Py_UNUSED(self), PyObject *args)
{
    PyObject *seq;
    const char *kind;
    if (!PyArg_ParseTuple(args, "Os", &seq, &kind)) return NULL;

    Iter30AllocHook hook;
    iter30_alloc_install(&hook, 0);  /* Count only, never fail. */

    if (strcmp(kind, "list_float") == 0) {
        Py_ssize_t n = PyList_GET_SIZE(seq);
        double total = 0.0;
        for (Py_ssize_t i = 0; i < n; i++) {
            total += PyList_GET_DOUBLE(seq, i);
        }
        iter30_alloc_uninstall(&hook);
        if (PyErr_Occurred()) return NULL;
        return Py_BuildValue("(dn)", total, hook.count);
    }
    if (strcmp(kind, "tuple_float") == 0) {
        Py_ssize_t n = PyTuple_GET_SIZE(seq);
        double total = 0.0;
        for (Py_ssize_t i = 0; i < n; i++) {
            total += PyTuple_GET_DOUBLE(seq, i);
        }
        iter30_alloc_uninstall(&hook);
        if (PyErr_Occurred()) return NULL;
        return Py_BuildValue("(dn)", total, hook.count);
    }
    if (strcmp(kind, "list_int") == 0) {
        Py_ssize_t n = PyList_GET_SIZE(seq);
        int64_t total = 0;
        for (Py_ssize_t i = 0; i < n; i++) {
            int64_t x = 0;
            if (PyList_GET_INT64(seq, i, &x) < 0) {
                iter30_alloc_uninstall(&hook);
                return NULL;
            }
            total += x;
        }
        iter30_alloc_uninstall(&hook);
        return Py_BuildValue("(Ln)", (long long)total, hook.count);
    }
    if (strcmp(kind, "tuple_int") == 0) {
        Py_ssize_t n = PyTuple_GET_SIZE(seq);
        int64_t total = 0;
        for (Py_ssize_t i = 0; i < n; i++) {
            int64_t x = 0;
            if (PyTuple_GET_INT64(seq, i, &x) < 0) {
                iter30_alloc_uninstall(&hook);
                return NULL;
            }
            total += x;
        }
        iter30_alloc_uninstall(&hook);
        return Py_BuildValue("(Ln)", (long long)total, hook.count);
    }
    iter30_alloc_uninstall(&hook);
    PyErr_SetString(PyExc_ValueError, "unknown kind");
    return NULL;
}


static PyMethodDef test_methods[] = {
    {"dict_containsstring", dict_containsstring, METH_VARARGS},
    {"dict_getitemref", dict_getitemref, METH_VARARGS},
    {"dict_getitemstringref", dict_getitemstringref, METH_VARARGS},
    {"dict_setdefaultref", dict_setdefaultref, METH_VARARGS},
    {"dict_next", dict_next, METH_VARARGS},
    {"dict_pop", dict_pop, METH_VARARGS},
    {"dict_pop_null", dict_pop_null, METH_VARARGS},
    {"dict_popstring", dict_popstring, METH_VARARGS},
    {"dict_popstring_null", dict_popstring_null, METH_VARARGS},
    {"test_dict_iteration",     test_dict_iteration,             METH_NOARGS},
    {"frozendict_check", frozendict_check, METH_O},
    {"frozendict_checkexact", frozendict_checkexact, METH_O},
    {"anydict_check", anydict_check, METH_O},
    {"anydict_checkexact", anydict_checkexact, METH_O},
    {"frozendict_new", frozendict_new, METH_O},
    {"dict_with_pending_exception", dict_with_pending_exception, METH_VARARGS},
    {"iter30a_test_cell_set_ownership", iter30a_test_cell_set_ownership, METH_NOARGS},
    {"iter30a_dict_borrow_next_all", iter30a_dict_borrow_next_all, METH_O},
    {"iter30a_dict_borrow_next_oom", iter30a_dict_borrow_next_oom, METH_VARARGS},
    {"iter30a_call_dict", iter30a_call_dict, METH_VARARGS},
    {"iter30a_scalar_zero_box_check", iter30a_scalar_zero_box_check, METH_VARARGS},
    {"iter30a_list_get_int64", iter30a_list_get_int64, METH_VARARGS},
    {"iter30a_list_get_double", iter30a_list_get_double, METH_VARARGS},
    {"iter30a_tuple_get_int64", iter30a_tuple_get_int64, METH_VARARGS},
    {"iter30a_tuple_get_double", iter30a_tuple_get_double, METH_VARARGS},
    {"iter30a_bench_scalar_sum", iter30a_bench_scalar_sum, METH_VARARGS},
    {NULL},
};

int
_PyTestCapi_Init_Dict(PyObject *m)
{
    if (PyModule_AddFunctions(m, test_methods) < 0) {
        return -1;
    }

    return 0;
}
