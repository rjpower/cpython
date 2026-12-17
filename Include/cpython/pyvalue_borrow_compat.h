#ifndef Py_CPYTHON_PYVALUE_BORROW_COMPAT_H
#define Py_CPYTHON_PYVALUE_BORROW_COMPAT_H

/* Opt-in C-API compatibility shims for legacy borrowed container getters
 * removed by PyJIT's unboxed PyValue ABI.
 *
 * Enable by compiling an external C/C++ extension with -DPy_VALUE_BORROW_COMPAT
 * (or by including <cpython/pyvalue_borrow_compat.h> after <Python.h>).
 *
 * Lifetime contract:
 *  - Heap objects returned by PyList_GET_ITEM / PyTuple_GET_ITEM /
 *    PySequence_Fast_GET_ITEM (and their checked variants) follow standard
 *    CPython borrowed-reference container lifetime: the pointer remains valid
 *    only while the container retains that item.
 *  - Boxed inline scalars (and other newly materialized wrappers) are kept
 *    alive by the enclosing native call's borrow scope (see PyBorrowScope in
 *    cpython/modsupport.h).
 * Tight loops that index large containers should prefer the owned
 * Py*_GetItemRef APIs or wrap each iteration in
 * Py_BEGIN_BORROW_SCOPE / Py_END_BORROW_SCOPE.
 */

#ifdef __cplusplus
extern "C" {
#endif

PyAPI_FUNC(PyObject *) _PyBorrow_Keep(PyObject *owned);
PyAPI_FUNC(PyObject *) _PyType_LookupRef(PyTypeObject *type, PyObject *name);
PyAPI_FUNC(PyObject *) _PyList_BorrowItem(PyObject *op, Py_ssize_t i);
PyAPI_FUNC(PyObject *) _PyList_BorrowItemUnchecked(PyObject *op, Py_ssize_t i);
PyAPI_FUNC(PyObject *) _PyTuple_BorrowItem(PyObject *op, Py_ssize_t i);
PyAPI_FUNC(PyObject *) _PyTuple_BorrowItemUnchecked(PyObject *op, Py_ssize_t i);
PyAPI_FUNC(PyObject *) _PyDict_BorrowItemWithError(PyObject *mp, PyObject *key);
PyAPI_FUNC(PyObject *) _PyDict_BorrowItem(PyObject *mp, PyObject *key);
PyAPI_FUNC(PyObject *) _PyDict_BorrowItemString(PyObject *mp, const char *key);
PyAPI_FUNC(PyObject *) _PyDict_BorrowItemKnownHash(PyObject *mp, PyObject *key,
                                                   Py_hash_t hash);
PyAPI_FUNC(PyObject *) _PyDict_BorrowSetDefault(PyObject *mp, PyObject *key,
                                                PyObject *defval);
PyAPI_FUNC(int) _PyDict_BorrowNext(PyObject *mp, Py_ssize_t *ppos,
                                   PyObject **pkey, PyObject **pvalue);
PyAPI_FUNC(PyObject *) _PySys_BorrowObject(const char *name);
PyAPI_FUNC(PyObject *) _PyCFunction_BorrowSelf(PyObject *func);
PyAPI_FUNC(PyObject *) _PyCFunction_BorrowSelfUnchecked(PyObject *func);
PyAPI_FUNC(PyObject *) _PyMethod_BorrowSelf(PyObject *meth);
PyAPI_FUNC(PyObject *) _PyMethod_BorrowSelfUnchecked(PyObject *meth);
PyAPI_FUNC(PyObject *) _PyCell_BorrowGet(PyObject *cell);
PyAPI_FUNC(void) _PyCell_SetRaw(PyObject *cell, PyObject *value);
PyAPI_FUNC(PyObject *) _PyType_BorrowLookup(PyTypeObject *type, PyObject *name);

static inline PyObject *
_PyValueCompat_Borrow(PyObject *owned)
{
    return owned != NULL ? _PyBorrow_Keep(owned) : NULL;
}

static inline PyObject *
_PyValueCompat_ListGetItemUnchecked(PyObject *op, Py_ssize_t i)
{
#if !defined(Py_LIMITED_API) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    PyListObject *list = _PyList_CAST(op);
    assert(0 <= i && i < PyList_GET_SIZE(op));
    uintptr_t w;
    memcpy(&w, &list->ob_item[i], sizeof(w));
    if (w > _PyValue_TAG_INVALID && w < _PyValue_PTR_LIMIT &&
        (w & _PyValue_TAG_INVALID) == 0) {
        return (PyObject *)(w & ~_PyValue_TAG_REFCNT);
    }
#endif
    return _PyList_BorrowItemUnchecked(op, i);
}

static inline PyObject *
_PyValueCompat_ListGetItem(PyObject *op, Py_ssize_t i)
{
#if !defined(Py_LIMITED_API) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    if (PyList_Check(op) && (size_t)i < (size_t)PyList_GET_SIZE(op)) {
        return _PyValueCompat_ListGetItemUnchecked(op, i);
    }
#endif
    return _PyList_BorrowItem(op, i);
}

static inline PyObject *
_PyValueCompat_TupleGetItemUnchecked(PyObject *op, Py_ssize_t i)
{
#if !defined(Py_LIMITED_API) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    PyTupleObject *tuple = _PyTuple_CAST(op);
    assert(0 <= i && i < PyTuple_GET_SIZE(op));
    uintptr_t w;
    memcpy(&w, &tuple->ob_item[i], sizeof(w));
    if (w > _PyValue_TAG_INVALID && w < _PyValue_PTR_LIMIT &&
        (w & _PyValue_TAG_INVALID) == 0) {
        return (PyObject *)(w & ~_PyValue_TAG_REFCNT);
    }
#endif
    return _PyTuple_BorrowItemUnchecked(op, i);
}

static inline PyObject *
_PyValueCompat_TupleGetItem(PyObject *op, Py_ssize_t i)
{
#if !defined(Py_LIMITED_API) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    if (PyTuple_Check(op) && (size_t)i < (size_t)PyTuple_GET_SIZE(op)) {
        return _PyValueCompat_TupleGetItemUnchecked(op, i);
    }
#endif
    return _PyTuple_BorrowItem(op, i);
}

static inline PyObject *
_PyValueCompat_DictGetItemWithError(PyObject *mp, PyObject *key)
{
    return _PyDict_BorrowItemWithError(mp, key);
}

static inline PyObject *
_PyValueCompat_DictGetItem(PyObject *mp, PyObject *key)
{
    return _PyDict_BorrowItem(mp, key);
}

static inline PyObject *
_PyValueCompat_DictGetItemString(PyObject *mp, const char *key)
{
    return _PyDict_BorrowItemString(mp, key);
}

static inline PyObject *
_PyValueCompat_DictGetItemKnownHash(PyObject *mp, PyObject *key, Py_hash_t hash)
{
    return _PyDict_BorrowItemKnownHash(mp, key, hash);
}

static inline PyObject *
_PyValueCompat_DictSetDefault(PyObject *mp, PyObject *key, PyObject *defval)
{
    return _PyDict_BorrowSetDefault(mp, key, defval);
}

/* Note: The legacy Boolean PyDict_Next() protocol returns 0 both on exhaustion
 * and if scalar boxing or borrow-stack growth fails (leaving *ppos, *pkey, and
 * *pvalue unchanged with MemoryError set). Callers should check PyErr_Occurred()
 * after the loop, or migrate to PyDict_NextEntryRef() for an explicit < 0
 * error status. */
static inline int
_PyValueCompat_DictNext(PyObject *mp, Py_ssize_t *ppos,
                        PyObject **pkey, PyObject **pvalue)
{
    return _PyDict_BorrowNext(mp, ppos, pkey, pvalue);
}

static inline PyObject *
_PyValueCompat_SysGetObject(const char *name)
{
    return _PySys_BorrowObject(name);
}

static inline PyObject *
_PyValueCompat_CFunctionGetSelf(PyObject *func)
{
    return _PyCFunction_BorrowSelf(func);
}

static inline PyObject *
_PyValueCompat_CFunctionGetSelfUnchecked(PyObject *func)
{
    return _PyCFunction_BorrowSelfUnchecked(func);
}

static inline PyObject *
_PyValueCompat_MethodGetSelf(PyObject *meth)
{
    return _PyMethod_BorrowSelf(meth);
}

static inline PyObject *
_PyValueCompat_MethodGetSelfUnchecked(PyObject *meth)
{
    return _PyMethod_BorrowSelfUnchecked(meth);
}

static inline PyObject *
_PyValueCompat_TypeLookup(PyTypeObject *type, PyObject *name)
{
    return _PyType_BorrowLookup(type, name);
}

static inline PyObject *
_PyValueCompat_CellGet(PyObject *cell)
{
    return _PyCell_BorrowGet(cell);
}

/* Raw ownership-transfer setter matching CPython's PyCell_SET() contract:
 * transfers the caller's reference to `val` (or NULL) into `cell` without
 * incrementing `val` and without closing the displaced cell owner. When the
 * displaced value was an inline scalar boxed by PyCell_GET(cell), ownership
 * of that temporary box transfers out of the borrow stack so the classic
 * `old = PyCell_GET(c); PyCell_SET(c, v); Py_XDECREF(old)` idiom is safe. */
static inline void
_PyValueCompat_CellSet(PyObject *cell, PyObject *val)
{
    _PyCell_SetRaw(cell, val);
}

static inline PyObject *
_PyValueCompat_SeqFastGetItemRef(PyObject *seq, Py_ssize_t i)
{
    return PyList_Check(seq) ? PyList_GetItemRef(seq, i) : PyTuple_GetItemRef(seq, i);
}

static inline PyObject *
_PyValueCompat_SeqFastGetItem(PyObject *seq, Py_ssize_t i)
{
    return PyList_Check(seq)
        ? _PyValueCompat_ListGetItemUnchecked(seq, i)
        : _PyValueCompat_TupleGetItemUnchecked(seq, i);
}

/* Public value-aware scalar inspection and extraction API.
 * Pairs with PyList_GetValue() and PyTuple_GetValue() (cpython/listobject.h,
 * cpython/tupleobject.h) to read inline ints and floats without boxing or PLT
 * calls on the fast path. Release every owned non-null PyValue with
 * PyValue_Close(). */
PyAPI_FUNC(int) _PyValue_IsNullPublic(PyValue value);
PyAPI_FUNC(int) _PyValue_IsObjectPublic(PyValue value);
PyAPI_FUNC(int) _PyValue_IsInlineIntPublic(PyValue value);
PyAPI_FUNC(int) _PyValue_IsInlineFloatPublic(PyValue value);
PyAPI_FUNC(int) PyValue_AsInt64(PyValue value, int64_t *result);
PyAPI_FUNC(double) PyValue_AsDouble(PyValue value);
PyAPI_FUNC(void) PyValue_Close(PyValue value);

static inline int
_PyValueCompat_IsNull(PyValue value)
{
#if !defined(Py_LIMITED_API) && defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    return value.bits == 0;
#else
    return _PyValue_IsNullPublic(value);
#endif
}

static inline int
_PyValueCompat_IsObject(PyValue value)
{
#if !defined(Py_LIMITED_API) && defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    return value.bits > _PyValue_TAG_INVALID &&
           value.bits < _PyValue_PTR_LIMIT &&
           (value.bits & _PyValue_TAG_INVALID) == 0;
#else
    return _PyValue_IsObjectPublic(value);
#endif
}

static inline int
_PyValueCompat_IsInlineInt(PyValue value)
{
#if !defined(Py_LIMITED_API) && defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    return value.bits >= _PyValue_INT_BASE;
#else
    return _PyValue_IsInlineIntPublic(value);
#endif
}

static inline int
_PyValueCompat_IsInlineFloat(PyValue value)
{
#if !defined(Py_LIMITED_API) && defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    return value.bits - _PyValue_DOUBLE_OFFSET <
           _PyValue_INT_BASE - _PyValue_DOUBLE_OFFSET;
#else
    return _PyValue_IsInlineFloatPublic(value);
#endif
}

#if !defined(Py_LIMITED_API) && defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
static inline int64_t
_PyValueCompat_InlineInt64(PyValue value)
{
    int64_t scaled = (int64_t)((uint64_t)value.bits << _PyValue_INT_SHIFT);
    return Py_ARITHMETIC_RIGHT_SHIFT(int64_t, scaled, _PyValue_INT_SHIFT);
}

static inline double
_PyValueCompat_InlineDouble(PyValue value)
{
    uint64_t u = (uint64_t)value.bits - (uint64_t)_PyValue_DOUBLE_OFFSET;
    double d;
    memcpy(&d, &u, sizeof(d));
    return d;
}
#endif

static inline int
_PyValueCompat_AsInt64(PyValue value, int64_t *result)
{
#if !defined(Py_LIMITED_API) && defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    if (_PyValueCompat_IsInlineInt(value)) {
        *result = _PyValueCompat_InlineInt64(value);
        return 0;
    }
#endif
    return (PyValue_AsInt64)(value, result);
}

static inline double
_PyValueCompat_AsDouble(PyValue value)
{
#if !defined(Py_LIMITED_API) && defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    if (_PyValueCompat_IsInlineFloat(value)) {
        return _PyValueCompat_InlineDouble(value);
    }
    if (_PyValueCompat_IsInlineInt(value)) {
        return (double)_PyValueCompat_InlineInt64(value);
    }
#endif
    return (PyValue_AsDouble)(value);
}

static inline void
_PyValueCompat_Close(PyValue value)
{
#if !defined(Py_LIMITED_API) && defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    if (value.bits == 0 ||
        value.bits >= _PyValue_PTR_LIMIT ||
        (value.bits & _PyValue_TAG_BITS) != 0) {
        return;
    }
    Py_DECREF((PyObject *)value.bits);
#else
    (PyValue_Close)(value);
#endif
}

static inline PyValue
_PyValueCompat_ListGetValueUnchecked(PyObject *op, Py_ssize_t i)
{
#if !defined(Py_LIMITED_API) && defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    PyListObject *list = _PyList_CAST(op);
    assert(0 <= i && i < PyList_GET_SIZE(op));
    PyValue v;
    memcpy(&v, &list->ob_item[i], sizeof(v));
    if (v.bits != 0 && v.bits < _PyValue_PTR_LIMIT &&
        (v.bits & _PyValue_TAG_BITS) == 0) {
        Py_INCREF((PyObject *)v.bits);
    }
    return v;
#else
    return (PyList_GetValue)(op, i);
#endif
}

static inline PyValue
_PyValueCompat_ListGetValue(PyObject *op, Py_ssize_t i)
{
#if !defined(Py_LIMITED_API) && defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    if (PyList_Check(op) && (size_t)i < (size_t)PyList_GET_SIZE(op)) {
        return _PyValueCompat_ListGetValueUnchecked(op, i);
    }
#endif
    return (PyList_GetValue)(op, i);
}

static inline PyValue
_PyValueCompat_TupleGetValueUnchecked(PyObject *op, Py_ssize_t i)
{
#if !defined(Py_LIMITED_API) && defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    PyTupleObject *tuple = _PyTuple_CAST(op);
    assert(0 <= i && i < PyTuple_GET_SIZE(op));
    PyValue v;
    memcpy(&v, &tuple->ob_item[i], sizeof(v));
    if (v.bits != 0 && v.bits < _PyValue_PTR_LIMIT &&
        (v.bits & _PyValue_TAG_BITS) == 0) {
        Py_INCREF((PyObject *)v.bits);
    }
    return v;
#else
    return (PyTuple_GetValue)(op, i);
#endif
}

static inline PyValue
_PyValueCompat_TupleGetValue(PyObject *op, Py_ssize_t i)
{
#if !defined(Py_LIMITED_API) && defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    if (PyTuple_Check(op) && (size_t)i < (size_t)PyTuple_GET_SIZE(op)) {
        return _PyValueCompat_TupleGetValueUnchecked(op, i);
    }
#endif
    return (PyTuple_GetValue)(op, i);
}

/* Direct unboxed scalar extractors for lists and tuples. On inline int/float
 * hits these execute zero PLT calls, zero refcount ops, and zero heap boxes;
 * on heap objects (big ints, subclasses, __index__/__float__, NaN) they take
 * an independent owned PyValue before invoking conversion so container
 * mutation during callbacks remains memory-safe. */
static inline int
_PyValueCompat_ListGetInt64Unchecked(PyObject *op, Py_ssize_t i, int64_t *result)
{
#if !defined(Py_LIMITED_API) && defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    PyListObject *list = _PyList_CAST(op);
    assert(0 <= i && i < PyList_GET_SIZE(op));
    PyValue v;
    memcpy(&v, &list->ob_item[i], sizeof(v));
    if (_PyValueCompat_IsInlineInt(v)) {
        *result = _PyValueCompat_InlineInt64(v);
        return 0;
    }
#endif
    PyValue owned = (PyList_GetValue)(op, i);
    if (_PyValueCompat_IsNull(owned)) {
        if (!PyErr_Occurred()) {
            PyErr_BadArgument();
        }
        return -1;
    }
    int rc = (PyValue_AsInt64)(owned, result);
    _PyValueCompat_Close(owned);
    return rc;
}

static inline int
_PyValueCompat_ListGetInt64(PyObject *op, Py_ssize_t i, int64_t *result)
{
#if !defined(Py_LIMITED_API) && defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    if (PyList_Check(op) && (size_t)i < (size_t)PyList_GET_SIZE(op)) {
        return _PyValueCompat_ListGetInt64Unchecked(op, i, result);
    }
#endif
    PyValue owned = (PyList_GetValue)(op, i);
    if (_PyValueCompat_IsNull(owned)) {
        if (!PyErr_Occurred()) {
            PyErr_BadArgument();
        }
        return -1;
    }
    int rc = (PyValue_AsInt64)(owned, result);
    _PyValueCompat_Close(owned);
    return rc;
}

static inline double
_PyValueCompat_ListGetDoubleUnchecked(PyObject *op, Py_ssize_t i)
{
#if !defined(Py_LIMITED_API) && defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    PyListObject *list = _PyList_CAST(op);
    assert(0 <= i && i < PyList_GET_SIZE(op));
    PyValue v;
    memcpy(&v, &list->ob_item[i], sizeof(v));
    if (_PyValueCompat_IsInlineFloat(v)) {
        return _PyValueCompat_InlineDouble(v);
    }
    if (_PyValueCompat_IsInlineInt(v)) {
        return (double)_PyValueCompat_InlineInt64(v);
    }
#endif
    PyValue owned = (PyList_GetValue)(op, i);
    if (_PyValueCompat_IsNull(owned)) {
        if (!PyErr_Occurred()) {
            PyErr_BadArgument();
        }
        return -1.0;
    }
    double d = (PyValue_AsDouble)(owned);
    _PyValueCompat_Close(owned);
    return d;
}

static inline double
_PyValueCompat_ListGetDouble(PyObject *op, Py_ssize_t i)
{
#if !defined(Py_LIMITED_API) && defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    if (PyList_Check(op) && (size_t)i < (size_t)PyList_GET_SIZE(op)) {
        return _PyValueCompat_ListGetDoubleUnchecked(op, i);
    }
#endif
    PyValue owned = (PyList_GetValue)(op, i);
    if (_PyValueCompat_IsNull(owned)) {
        if (!PyErr_Occurred()) {
            PyErr_BadArgument();
        }
        return -1.0;
    }
    double d = (PyValue_AsDouble)(owned);
    _PyValueCompat_Close(owned);
    return d;
}

static inline int
_PyValueCompat_TupleGetInt64Unchecked(PyObject *op, Py_ssize_t i, int64_t *result)
{
#if !defined(Py_LIMITED_API) && defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    PyTupleObject *tuple = _PyTuple_CAST(op);
    assert(0 <= i && i < PyTuple_GET_SIZE(op));
    PyValue v;
    memcpy(&v, &tuple->ob_item[i], sizeof(v));
    if (_PyValueCompat_IsInlineInt(v)) {
        *result = _PyValueCompat_InlineInt64(v);
        return 0;
    }
#endif
    PyValue owned = (PyTuple_GetValue)(op, i);
    if (_PyValueCompat_IsNull(owned)) {
        if (!PyErr_Occurred()) {
            PyErr_BadArgument();
        }
        return -1;
    }
    int rc = (PyValue_AsInt64)(owned, result);
    _PyValueCompat_Close(owned);
    return rc;
}

static inline int
_PyValueCompat_TupleGetInt64(PyObject *op, Py_ssize_t i, int64_t *result)
{
#if !defined(Py_LIMITED_API) && defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    if (PyTuple_Check(op) && (size_t)i < (size_t)PyTuple_GET_SIZE(op)) {
        return _PyValueCompat_TupleGetInt64Unchecked(op, i, result);
    }
#endif
    PyValue owned = (PyTuple_GetValue)(op, i);
    if (_PyValueCompat_IsNull(owned)) {
        if (!PyErr_Occurred()) {
            PyErr_BadArgument();
        }
        return -1;
    }
    int rc = (PyValue_AsInt64)(owned, result);
    _PyValueCompat_Close(owned);
    return rc;
}

static inline double
_PyValueCompat_TupleGetDoubleUnchecked(PyObject *op, Py_ssize_t i)
{
#if !defined(Py_LIMITED_API) && defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    PyTupleObject *tuple = _PyTuple_CAST(op);
    assert(0 <= i && i < PyTuple_GET_SIZE(op));
    PyValue v;
    memcpy(&v, &tuple->ob_item[i], sizeof(v));
    if (_PyValueCompat_IsInlineFloat(v)) {
        return _PyValueCompat_InlineDouble(v);
    }
    if (_PyValueCompat_IsInlineInt(v)) {
        return (double)_PyValueCompat_InlineInt64(v);
    }
#endif
    PyValue owned = (PyTuple_GetValue)(op, i);
    if (_PyValueCompat_IsNull(owned)) {
        if (!PyErr_Occurred()) {
            PyErr_BadArgument();
        }
        return -1.0;
    }
    double d = (PyValue_AsDouble)(owned);
    _PyValueCompat_Close(owned);
    return d;
}

static inline double
_PyValueCompat_TupleGetDouble(PyObject *op, Py_ssize_t i)
{
#if !defined(Py_LIMITED_API) && defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    if (PyTuple_Check(op) && (size_t)i < (size_t)PyTuple_GET_SIZE(op)) {
        return _PyValueCompat_TupleGetDoubleUnchecked(op, i);
    }
#endif
    PyValue owned = (PyTuple_GetValue)(op, i);
    if (_PyValueCompat_IsNull(owned)) {
        if (!PyErr_Occurred()) {
            PyErr_BadArgument();
        }
        return -1.0;
    }
    double d = (PyValue_AsDouble)(owned);
    _PyValueCompat_Close(owned);
    return d;
}

#ifndef Py_BUILD_CORE
#ifndef PyValue_IsNull
#  define PyValue_IsNull(v) _PyValueCompat_IsNull((v))
#endif
#ifndef PyValue_IsObject
#  define PyValue_IsObject(v) _PyValueCompat_IsObject((v))
#endif
#ifndef PyValue_IsInlineInt
#  define PyValue_IsInlineInt(v) _PyValueCompat_IsInlineInt((v))
#endif
#ifndef PyValue_IsInlineFloat
#  define PyValue_IsInlineFloat(v) _PyValueCompat_IsInlineFloat((v))
#endif
#ifndef PyValue_AsInt64
#  define PyValue_AsInt64(v, result) _PyValueCompat_AsInt64((v), (result))
#endif
#ifndef PyValue_AsDouble
#  define PyValue_AsDouble(v) _PyValueCompat_AsDouble((v))
#endif
#ifndef PyValue_Close
#  define PyValue_Close(v) _PyValueCompat_Close((v))
#endif
#ifndef PyList_GetValue
#  define PyList_GetValue(op, i) _PyValueCompat_ListGetValue(_PyObject_CAST(op), (i))
#endif
#ifndef PyList_GET_VALUE
#  define PyList_GET_VALUE(op, i) _PyValueCompat_ListGetValueUnchecked(_PyObject_CAST(op), (i))
#endif
#ifndef PyTuple_GetValue
#  define PyTuple_GetValue(op, i) _PyValueCompat_TupleGetValue(_PyObject_CAST(op), (i))
#endif
#ifndef PyTuple_GET_VALUE
#  define PyTuple_GET_VALUE(op, i) _PyValueCompat_TupleGetValueUnchecked(_PyObject_CAST(op), (i))
#endif
#ifndef PyList_GetInt64
#  define PyList_GetInt64(op, i, result) \
       _PyValueCompat_ListGetInt64(_PyObject_CAST(op), (i), (result))
#endif
#ifndef PyList_GET_INT64
#  define PyList_GET_INT64(op, i, result) \
       _PyValueCompat_ListGetInt64Unchecked(_PyObject_CAST(op), (i), (result))
#endif
#ifndef PyList_GetDouble
#  define PyList_GetDouble(op, i) \
       _PyValueCompat_ListGetDouble(_PyObject_CAST(op), (i))
#endif
#ifndef PyList_GET_DOUBLE
#  define PyList_GET_DOUBLE(op, i) \
       _PyValueCompat_ListGetDoubleUnchecked(_PyObject_CAST(op), (i))
#endif
#ifndef PyTuple_GetInt64
#  define PyTuple_GetInt64(op, i, result) \
       _PyValueCompat_TupleGetInt64(_PyObject_CAST(op), (i), (result))
#endif
#ifndef PyTuple_GET_INT64
#  define PyTuple_GET_INT64(op, i, result) \
       _PyValueCompat_TupleGetInt64Unchecked(_PyObject_CAST(op), (i), (result))
#endif
#ifndef PyTuple_GetDouble
#  define PyTuple_GetDouble(op, i) \
       _PyValueCompat_TupleGetDouble(_PyObject_CAST(op), (i))
#endif
#ifndef PyTuple_GET_DOUBLE
#  define PyTuple_GET_DOUBLE(op, i) \
       _PyValueCompat_TupleGetDoubleUnchecked(_PyObject_CAST(op), (i))
#endif
#endif /* !Py_BUILD_CORE */

/* Owned-reference helpers shared across ports (no borrow-stack growth). */
static inline int
_PyValueCompat_SliceGetComponents(PyObject *slice, PyObject **start,
                                  PyObject **stop, PyObject **step)
{
    *start = PyObject_GetAttrString(slice, "start");
    if (*start == NULL) {
        *stop = NULL;
        *step = NULL;
        return -1;
    }
    *stop = PyObject_GetAttrString(slice, "stop");
    if (*stop == NULL) {
        Py_CLEAR(*start);
        *step = NULL;
        return -1;
    }
    *step = PyObject_GetAttrString(slice, "step");
    if (*step == NULL) {
        Py_CLEAR(*start);
        Py_CLEAR(*stop);
        return -1;
    }
    return 0;
}

static inline int
_PyValueCompat_SeqFastCopyItemRefs(PyObject *seq, Py_ssize_t n,
                                   PyObject **stack_buf, Py_ssize_t stack_cap,
                                   PyObject ***out_items)
{
    PyObject **items = (n <= stack_cap)
        ? stack_buf
        : (PyObject **)PyMem_Malloc(sizeof(PyObject *) * (size_t)n);
    if (n > 0 && items == NULL) {
        PyErr_NoMemory();
        *out_items = NULL;
        return -1;
    }
    for (Py_ssize_t i = 0; i < n; i++) {
        items[i] = _PyValueCompat_SeqFastGetItemRef(seq, i);
        if (items[i] == NULL) {
            for (Py_ssize_t j = 0; j < i; j++) {
                Py_DECREF(items[j]);
            }
            if (items != stack_buf) {
                PyMem_Free(items);
            }
            *out_items = NULL;
            return -1;
        }
    }
    *out_items = items;
    return 0;
}

static inline void
_PyValueCompat_SeqFastFreeItemRefs(PyObject **items, Py_ssize_t n,
                                   PyObject **stack_buf)
{
    if (items == NULL) {
        return;
    }
    for (Py_ssize_t i = 0; i < n; i++) {
        Py_XDECREF(items[i]);
    }
    if (items != stack_buf) {
        PyMem_Free(items);
    }
}

#ifndef Py_VALUE_NO_BORROW_MACROS
#ifndef PyList_GetItem
#  define PyList_GetItem(op, i) _PyValueCompat_ListGetItem(_PyObject_CAST(op), (i))
#endif
#ifndef PyList_GET_ITEM
#  define PyList_GET_ITEM(op, i) _PyValueCompat_ListGetItemUnchecked(_PyObject_CAST(op), (i))
#endif
#ifndef PyTuple_GetItem
#  define PyTuple_GetItem(op, i) _PyValueCompat_TupleGetItem(_PyObject_CAST(op), (i))
#endif
#ifndef PyTuple_GET_ITEM
#  define PyTuple_GET_ITEM(op, i) _PyValueCompat_TupleGetItemUnchecked(_PyObject_CAST(op), (i))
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
#ifndef _PyDict_GetItem_KnownHash
#  define _PyDict_GetItem_KnownHash(mp, key, hash) \
       _PyValueCompat_DictGetItemKnownHash(_PyObject_CAST(mp), _PyObject_CAST(key), (hash))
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
#  define PyCFunction_GET_SELF(func) _PyValueCompat_CFunctionGetSelfUnchecked(_PyObject_CAST(func))
#endif
#ifndef PyCFunction_GetSelf
#  define PyCFunction_GetSelf(func) _PyValueCompat_CFunctionGetSelf(_PyObject_CAST(func))
#endif
#ifndef PyMethod_GET_SELF
#  define PyMethod_GET_SELF(meth) _PyValueCompat_MethodGetSelfUnchecked(_PyObject_CAST(meth))
#endif
#ifndef PyMethod_Self
#  define PyMethod_Self(meth) _PyValueCompat_MethodGetSelf(_PyObject_CAST(meth))
#endif
#ifndef _PyType_Lookup
#  define _PyType_Lookup(type, name) _PyValueCompat_TypeLookup((type), _PyObject_CAST(name))
#endif
#ifndef PyCell_GET
#  define PyCell_GET(cell) _PyValueCompat_CellGet(_PyObject_CAST(cell))
#endif
#ifndef PyCell_SET
#  define PyCell_SET(cell, val) _PyValueCompat_CellSet(_PyObject_CAST(cell), _PyObject_CAST(val))
#endif
#undef PySequence_Fast_GET_ITEM
#define PySequence_Fast_GET_ITEM(o, i) _PyValueCompat_SeqFastGetItem(_PyObject_CAST(o), (i))
#endif /* !Py_VALUE_NO_BORROW_MACROS */

#ifdef __cplusplus
}
#endif
#endif /* !Py_CPYTHON_PYVALUE_BORROW_COMPAT_H */
