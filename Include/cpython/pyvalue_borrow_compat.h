#ifndef Py_CPYTHON_PYVALUE_BORROW_COMPAT_H
#define Py_CPYTHON_PYVALUE_BORROW_COMPAT_H

/* Opt-in C-API compatibility shims for legacy borrowed container getters
 * removed by PyJIT's unboxed PyValue ABI.
 *
 * Enable by compiling an external C/C++ extension with -DPy_VALUE_BORROW_COMPAT
 * (or by including <cpython/pyvalue_borrow_compat.h> after <Python.h>).
 * Returned PyObject* pointers stay alive through the enclosing native call's
 * borrow scope (see PyBorrowScope in cpython/modsupport.h).  Tight loops that
 * index large containers should prefer the owned Py*_GetItemRef APIs or wrap
 * each iteration in Py_BEGIN_BORROW_SCOPE / Py_END_BORROW_SCOPE.
 */

#ifdef __cplusplus
extern "C" {
#endif

PyAPI_FUNC(PyObject *) _PyBorrow_Keep(PyObject *owned);

static inline PyObject *
_PyValueCompat_Borrow(PyObject *owned)
{
    return owned != NULL ? _PyBorrow_Keep(owned) : NULL;
}

static inline PyObject *
_PyValueCompat_ListGetItem(PyObject *op, Py_ssize_t i)
{
    return _PyValueCompat_Borrow(PyList_GetItemRef(op, i));
}

static inline PyObject *
_PyValueCompat_TupleGetItem(PyObject *op, Py_ssize_t i)
{
    return _PyValueCompat_Borrow(PyTuple_GetItemRef(op, i));
}

static inline PyObject *
_PyValueCompat_DictGetItemWithError(PyObject *mp, PyObject *key)
{
    PyObject *val = NULL;
    int rc = PyDict_GetItemRef(mp, key, &val);
    return rc > 0 ? _PyBorrow_Keep(val) : NULL;
}

static inline PyObject *
_PyValueCompat_DictGetItem(PyObject *mp, PyObject *key)
{
    PyObject *val = NULL;
    int rc = PyDict_GetItemRef(mp, key, &val);
    if (rc < 0) {
        PyErr_Clear();
        return NULL;
    }
    return rc > 0 ? _PyBorrow_Keep(val) : NULL;
}

static inline PyObject *
_PyValueCompat_DictGetItemString(PyObject *mp, const char *key)
{
    PyObject *val = NULL;
    int rc = PyDict_GetItemStringRef(mp, key, &val);
    if (rc < 0) {
        PyErr_Clear();
        return NULL;
    }
    return rc > 0 ? _PyBorrow_Keep(val) : NULL;
}

static inline PyObject *
_PyValueCompat_DictSetDefault(PyObject *mp, PyObject *key, PyObject *defval)
{
    PyObject *val = NULL;
    int rc = PyDict_SetDefaultRef(mp, key, defval, &val);
    return rc >= 0 ? _PyValueCompat_Borrow(val) : NULL;
}

static inline int
_PyValueCompat_DictNext(PyObject *mp, Py_ssize_t *ppos,
                        PyObject **pkey, PyObject **pvalue)
{
    PyObject *k = NULL, *v = NULL;
    int rc = PyDict_NextEntryRef(mp, ppos, pkey ? &k : NULL, pvalue ? &v : NULL);
    if (rc == 1) {
        if (pkey) {
            *pkey = _PyBorrow_Keep(k);
            if (*pkey == NULL) {
                Py_XDECREF(v);
                return 0;
            }
        }
        if (pvalue) {
            *pvalue = _PyBorrow_Keep(v);
            if (*pvalue == NULL) {
                return 0;
            }
        }
    }
    return rc;
}

static inline PyObject *
_PyValueCompat_SysGetObject(const char *name)
{
    PyObject *val = PySys_GetAttrString(name);
    if (val == NULL) {
        PyErr_Clear();
        return NULL;
    }
    return _PyBorrow_Keep(val);
}

static inline PyObject *
_PyValueCompat_CFunctionGetSelf(PyObject *func)
{
    return _PyValueCompat_Borrow(PyCFunction_GetSelfRef(func));
}

static inline PyObject *
_PyValueCompat_SeqFastGetItemRef(PyObject *seq, Py_ssize_t i)
{
    return PyList_Check(seq) ? PyList_GetItemRef(seq, i) : PyTuple_GetItemRef(seq, i);
}

static inline PyObject *
_PyValueCompat_SeqFastGetItem(PyObject *seq, Py_ssize_t i)
{
    return _PyValueCompat_Borrow(_PyValueCompat_SeqFastGetItemRef(seq, i));
}

#ifndef PyList_GetItem
#  define PyList_GetItem(op, i) _PyValueCompat_ListGetItem(_PyObject_CAST(op), (i))
#endif
#ifndef PyList_GET_ITEM
#  define PyList_GET_ITEM(op, i) _PyValueCompat_ListGetItem(_PyObject_CAST(op), (i))
#endif
#ifndef PyTuple_GetItem
#  define PyTuple_GetItem(op, i) _PyValueCompat_TupleGetItem(_PyObject_CAST(op), (i))
#endif
#ifndef PyTuple_GET_ITEM
#  define PyTuple_GET_ITEM(op, i) _PyValueCompat_TupleGetItem(_PyObject_CAST(op), (i))
#endif
#ifndef PyDict_GetItemWithError
#  define PyDict_GetItemWithError(mp, key) \
       _PyValueCompat_DictGetItemWithError(_PyObject_CAST(mp), _PyObject_CAST(key))
#endif
#ifndef PyDict_GetItem
#  define PyDict_GetItem(mp, key) \
       _PyValueCompat_DictGetItem(_PyObject_CAST(mp), _PyObject_CAST(key))
#endif
#ifndef PyDict_GetItemString
#  define PyDict_GetItemString(mp, key) \
       _PyValueCompat_DictGetItemString(_PyObject_CAST(mp), (key))
#endif
#ifndef PyDict_SetDefault
#  define PyDict_SetDefault(mp, key, defval) \
       _PyValueCompat_DictSetDefault(_PyObject_CAST(mp), _PyObject_CAST(key), _PyObject_CAST(defval))
#endif
#ifndef PyDict_Next
#  define PyDict_Next(mp, ppos, pkey, pvalue) \
       _PyValueCompat_DictNext(_PyObject_CAST(mp), (ppos), (pkey), (pvalue))
#endif
#ifndef PySys_GetObject
#  define PySys_GetObject(name) _PyValueCompat_SysGetObject((name))
#endif
#ifndef PyCFunction_GET_SELF
#  define PyCFunction_GET_SELF(func) _PyValueCompat_CFunctionGetSelf(_PyObject_CAST(func))
#endif
#undef PySequence_Fast_GET_ITEM
#define PySequence_Fast_GET_ITEM(o, i) _PyValueCompat_SeqFastGetItem(_PyObject_CAST(o), (i))

#ifdef __cplusplus
}
#endif
#endif /* !Py_CPYTHON_PYVALUE_BORROW_COMPAT_H */
