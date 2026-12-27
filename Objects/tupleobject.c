/* Tuple object implementation */

#include "Python.h"
#include "pycore_abstract.h"      // _PyIndex_Check()
#include "pycore_borrow.h"        // _PyValue_BorrowAsObject()
#include "pycore_bytesobject.h"   // _PyBytes_GET_CACHED_HASH()
#include "pycore_ceval.h"         // _PyEval_GetBuiltin()
#include "pycore_freelist.h"      // _Py_FREELIST_PUSH()
#include "pycore_gc.h"            // _PyObject_GC_IS_TRACKED()
#include "pycore_list.h"          // _Py_memory_repeat()
#include "pycore_long_value.h"    // _PyValue_IntAsSsize_t()
#include "pycore_modsupport.h"    // _PyArg_NoKwnames()
#include "pycore_object.h"        // _PyObject_GC_TRACK()
#include "pycore_finalizer_queue.h" // _PyObject_DecRefDraining()
#include "pycore_value_call.h"     // _PyValue_VectorcallThunk()
#include "pycore_value.h"         // PyValue ownership
#include "pycore_value_ops.h"
#include "pycore_tuple.h"         // _PyTupleIterObject
#include "pycore_value_api.h"     // _PyValue_AsObjectAt()
#include "pycore_value_slots.h"   // _PyValue_THUNK_EXIT()


/*[clinic input]
value_emission
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=eb7b17088bfd7215]*/

/*[clinic input]
class tuple "PyTupleObject *" "&PyTuple_Type"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=f051ba3cfdf9a189]*/

#include "clinic/tupleobject.c.h"


static inline int maybe_freelist_push(PyTupleObject *);


/* Allocate an uninitialized tuple object. Before making it public, following
   steps must be done:

   - Initialize its items.
   - Call _PyObject_GC_TRACK() on it.

   Because the empty tuple is always reused and it's already tracked by GC,
   this function must not be called with size == 0 (unless from PyTuple_New()
   which wraps this function).
*/
static Py_NO_INLINE PyTupleObject *
tuple_alloc_slow(Py_ssize_t size)
{
    if (size < 0) {
        PyErr_BadInternalCall();
        return NULL;
    }
    assert(size != 0);    // The empty tuple is statically allocated.
    /* Check for overflow */
    if ((size_t)size > ((size_t)PY_SSIZE_T_MAX - (sizeof(PyTupleObject) -
                sizeof(PyValue))) / sizeof(PyValue)) {
        return (PyTupleObject *)PyErr_NoMemory();
    }
    PyTupleObject *result = (PyTupleObject *)_PyObject_GC_NewVarUntracked(
        &PyTuple_Type, size);
    if (result != NULL) {
        _PyTuple_RESET_HASH_CACHE(result);
    }
    return result;
}

static inline PyTupleObject *
tuple_alloc(Py_ssize_t size)
{
    if (!Py_UNLIKELY((size_t)(size - 1) >= PyTuple_MAXSAVESIZE)) {
        PyTupleObject *op = (PyTupleObject *)_Py_FREELIST_POP_MEM(tuples[size - 1]);
        if (!Py_UNLIKELY(op == NULL)) {
            _PyTuple_RESET_HASH_CACHE(op);
            _Py_NewReferenceKnownGC_Uncounted((PyObject *)op);
            return op;
        }
    }
    return tuple_alloc_slow(size);
}

// The empty tuple singleton is not tracked by the GC.
// It does not contain any Python object.
// Note that tuple subclasses have their own empty instances.

static inline PyObject *
tuple_get_empty(void)
{
    return (PyObject *)&_Py_SINGLETON(tuple_empty);
}

PyObject *
PyTuple_New(Py_ssize_t size)
{
    PyTupleObject *op;
    if (size == 0) {
        return tuple_get_empty();
    }
    op = tuple_alloc(size);
    if (op == NULL) {
        return NULL;
    }
    for (Py_ssize_t i = 0; i < size; i++) {
        op->ob_item[i] = PyValue_NULL;
    }
    _PyObject_GC_TRACK(op);
    return (PyObject *) op;
}

Py_ssize_t
PyTuple_Size(PyObject *op)
{
    if (!PyTuple_Check(op)) {
        PyErr_BadInternalCall();
        return -1;
    }
    else
        return Py_SIZE(op);
}

PyValue
PyTuple_GetValue(PyObject *op, Py_ssize_t i)
{
    if (!PyTuple_Check(op)) {
        PyErr_BadInternalCall();
        return PyValue_NULL;
    }
    if (i < 0 || i >= Py_SIZE(op)) {
        PyErr_SetString(PyExc_IndexError, "tuple index out of range");
        return PyValue_NULL;
    }
    PyValueBorrow value = PyValue_Borrow(_PyTuple_CAST(op)->ob_item[i]);
    return PyValue_XDUP(value);
}

PyObject *
PyTuple_GetItemRef(PyObject *op, Py_ssize_t i)
{
    if (!PyTuple_Check(op)) {
        PyErr_BadInternalCall();
        return NULL;
    }
    if (i < 0 || i >= Py_SIZE(op)) {
        PyErr_SetString(PyExc_IndexError, "tuple index out of range");
        return NULL;
    }
    PyValueBorrow v = PyValue_Borrow(_PyTuple_CAST(op)->ob_item[i]);
    if (PyValue_IsObject(v)) {
        return Py_NewRef(PyValue_AsKnownObjectBorrow(v));
    }
    if (PyValue_IsNull(v)) {
        return NULL;
    }
    return _PyValue_THUNK_EXIT(PyValue_DUP(v), BOX_SITE_TUPLE);
}

PyAPI_FUNC(PyObject *)
_PyTuple_BorrowItem(PyObject *op, Py_ssize_t i)
{
    if (!PyTuple_Check(op)) {
        PyErr_BadInternalCall();
        return NULL;
    }
    if (i < 0 || i >= Py_SIZE(op)) {
        PyErr_SetString(PyExc_IndexError, "tuple index out of range");
        return NULL;
    }
    PyValueBorrow v = PyValue_Borrow(_PyTuple_CAST(op)->ob_item[i]);
    return _PyValue_BorrowAsObject(v);
}

PyAPI_FUNC(PyObject *)
_PyTuple_BorrowItemUnchecked(PyObject *op, Py_ssize_t i)
{
    PyTupleObject *tuple = _PyTuple_CAST(op);
    assert(0 <= i && i < Py_SIZE(tuple));
    PyValueBorrow v = PyValue_Borrow(tuple->ob_item[i]);
    return _PyValue_BorrowAsObject(v);
}

void
(PyTuple_SET_VALUE)(PyObject *op, Py_ssize_t i, PyValue value)
{
    PyTupleObject *tuple = _PyTuple_CAST(op);
    assert(0 <= i && i < Py_SIZE(tuple));
    assert(PyValue_IsNull(tuple->ob_item[i]));
    assert(PyValue_IsLanguageValue(value) || PyValue_IsNull(value));
    tuple->ob_item[i] = value;
    _PyValue_CheckHome(tuple->ob_item[i]);
}

void
(PyTuple_SET_ITEM)(PyObject *op, Py_ssize_t i, PyObject *item)
{
    PyTuple_SET_VALUE(op, i, PyValue_PrepareOwned(item));
}

int
PyTuple_SetValue(PyObject *op, Py_ssize_t i, PyValue value)
{
    assert(PyValue_IsLanguageValue(value) || PyValue_IsNull(value));
    if (!PyTuple_Check(op) || !_PyObject_IsUniquelyReferenced(op)) {
        _PyValue_XCloseDraining(value);
        PyErr_BadInternalCall();
        return -1;
    }
    if (i < 0 || i >= Py_SIZE(op)) {
        _PyValue_XCloseDraining(value);
        PyErr_SetString(PyExc_IndexError, "tuple assignment index out of range");
        return -1;
    }
    // a move: replaced below
    _PyObject_ClearNoCountedRefs(op);
    if (!_PyObject_GC_IS_TRACKED(op) && PyObject_IS_GC(op) &&
        (PyValue_IsNull(value) || _PyTuple_ValueMaybeTracked(value)))
    {
        _PyObject_GC_TRACK(op);
    }
    PyValue old = _PyTuple_CAST(op)->ob_item[i];
    _PyTuple_CAST(op)->ob_item[i] = value;
    _PyValue_CheckHome(_PyTuple_CAST(op)->ob_item[i]);
    _PyValue_XCloseDraining(old);
    return 0;
}

int
PyTuple_SetItem(PyObject *op, Py_ssize_t i, PyObject *item)
{
    PyObject *pinned;
    PyValue val = _PyBorrow_PrepareStolenItem(item, &pinned);
    return _PyBorrow_CommitStolenItem(PyTuple_SetValue(op, i, val), pinned);
}

void
_PyTuple_ReplaceTakeValue(PyObject *op, Py_ssize_t i, PyValue value)
{
    assert(PyTuple_CheckExact(op));
    assert(0 <= i && i < Py_SIZE(op));
    _PyObject_ClearNoCountedRefs(op);
    if (!_PyObject_GC_IS_TRACKED(op) &&
        (PyValue_IsNull(value) || _PyTuple_ValueMaybeTracked(value)))
    {
        _PyObject_GC_TRACK(op);
    }
    PyValue old = _PyTuple_CAST(op)->ob_item[i];
    _PyTuple_CAST(op)->ob_item[i] = value;
    _PyValue_CheckHome(_PyTuple_CAST(op)->ob_item[i]);
    _PyValue_XCloseDraining(old);
}

void
_PyTuple_ReplaceTakeRef(PyObject *op, Py_ssize_t i, PyObject *item)
{
    _PyTuple_ReplaceTakeValue(op, i, PyValue_PrepareOwned(item));
}

void
_PyTuple_MaybeUntrack(PyObject *op)
{
    PyTupleObject *t;
    Py_ssize_t i, n;

    if (!PyTuple_CheckExact(op) || !_PyObject_GC_IS_TRACKED(op))
        return;
    t = (PyTupleObject *) op;
    n = Py_SIZE(t);
    for (i = 0; i < n; i++) {
        PyValueBorrow elt = PyValue_Borrow(t->ob_item[i]);
        /* Tuple with NULL elements aren't
           fully constructed, don't untrack
           them yet. */
        if (PyValue_IsNull(elt) ||
            (PyValue_IsObject(elt) &&
             _PyObject_GC_MAY_BE_TRACKED(PyValue_AsKnownObjectBorrow(elt))))
            return;
    }
    _PyObject_GC_UNTRACK(op);
}

static inline bool
maybe_tracked(PyValue value)
{
#if SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    return _PyGC_ValueMayBeTracked(PyValue_Borrow(value));
#else
    return _PyTuple_ValueMaybeTracked(value);
#endif
}

static inline void
tuple_finish_track(PyTupleObject *tuple, bool track, bool has_counted)
{
    if (track) {
        _PyObject_GC_TRACK(tuple);
    }
    else if (!has_counted) {
        _PyObject_SetNoCountedRefs((PyObject *)tuple);
    }
}

PyObject *
_PyTuple_New2Untracked(void)
{
    PyTupleObject *op = tuple_alloc(2);
    if (op == NULL) {
        return NULL;
    }
    op->ob_item[0] = PyValue_NULL;
    op->ob_item[1] = PyValue_NULL;
    return (PyObject *)op;
}

PyObject *
_PyTuple_FromUntrackedValueArray(const PyValue *src, Py_ssize_t n)
{
    if (n == 0) {
        return tuple_get_empty();
    }
    PyTupleObject *tuple = tuple_alloc(n);
    if (tuple == NULL) {
        return NULL;
    }
    bool has_counted = false;
    for (Py_ssize_t i = 0; i < n; i++) {
        assert(PyValue_IsLanguageValue(src[i]));
        PyValue v = PyValue_DUP(src[i]);
        tuple->ob_item[i] = v;
        _PyValue_CheckHome(v);
        assert(!maybe_tracked(v));
        has_counted |= PyValue_RefcountOnObject(v);
    }
    if (!has_counted) {
        _PyObject_SetNoCountedRefs((PyObject *)tuple);
    }
    return (PyObject *)tuple;
}

PyObject *
PyTuple_Pack(Py_ssize_t n, ...)
{
    Py_ssize_t i;
    PyObject *o;
    PyValue *items;
    va_list vargs;
    bool track = false;
    bool has_counted = false;

    if (n == 0) {
        return tuple_get_empty();
    }

    va_start(vargs, n);
    PyTupleObject *result = tuple_alloc(n);
    if (result == NULL) {
        va_end(vargs);
        return NULL;
    }
    items = result->ob_item;
    for (i = 0; i < n; i++) {
        o = va_arg(vargs, PyObject *);
        PyValue v = PyValue_DUP(PyValue_FromObjectBorrow(o));
        items[i] = v;
        if (!track && maybe_tracked(v)) {
            track = true;
        }
        if (PyValue_RefcountOnObject(v)) {
            has_counted = true;
        }
    }
    va_end(vargs);
    tuple_finish_track(result, track, has_counted);
    return (PyObject *)result;
}

/* The value form of PyTuple_Pack(n, ...): each borrowed input is retained
   straight into its slot. The allocation runs no Python: it only schedules a
   collection for the next eval-breaker poll, and allocator hooks and
   reference tracers never run Python (the release contract in
   pycore_value.h). So nothing can release the owner of a borrow between the
   caller's read of it and its retention here. */
PyObject *
_PyTuple_PackValues(Py_ssize_t n, const PyValueBorrow *items)
{
    if (n == 0) {
        return tuple_get_empty();
    }
    if (n < 0) {
        PyErr_BadInternalCall();
        return NULL;
    }
    PyTupleObject *tuple = tuple_alloc(n);
    if (tuple == NULL) {
        return NULL;
    }
    bool track = false;
    bool has_counted = false;
    for (Py_ssize_t i = 0; i < n; i++) {
        assert(PyValue_IsLanguageValue(items[i]));
        PyValue v = PyValue_DUP(items[i]);
        tuple->ob_item[i] = v;
        _PyValue_CheckHome(v);
        track |= maybe_tracked(v);
        has_counted |= PyValue_RefcountOnObject(v);
    }
    tuple_finish_track(tuple, track, has_counted);
    return (PyObject *)tuple;
}

PyObject *
_PyTuple_FromPairTakeValue(PyValue first, PyValue second)
{
    PyTupleObject *tuple = tuple_alloc(2);
    if (tuple == NULL) {
        PyValue_CLOSE(first);
        PyValue_CLOSE(second);
        return NULL;
    }
    assert(PyValue_IsLanguageValue(first));
    assert(PyValue_IsLanguageValue(second));
    tuple->ob_item[0] = first;
    tuple->ob_item[1] = second;
    _PyValue_CheckHome(first);
    _PyValue_CheckHome(second);
    tuple_finish_track(tuple,
                       maybe_tracked(first) || maybe_tracked(second),
                       PyValue_RefcountOnObject(first) || PyValue_RefcountOnObject(second));
    return (PyObject *)tuple;
}

PyObject *
_PyTuple_FromPair(PyObject *first, PyObject *second)
{
    assert(first != NULL);
    assert(second != NULL);
    return _PyTuple_PackValues(2, (PyValueBorrow[]){
        PyValue_FromObjectBorrow(first), PyValue_FromObjectBorrow(second)});
}

PyObject *
_PyTuple_FromPairSteal(PyObject *first, PyObject *second)
{
    assert(first != NULL);
    assert(second != NULL);
    return _PyTuple_FromPairTakeValue(PyValue_FromObjectSteal(first),
                                      PyValue_FromObjectSteal(second));
}

/* Methods */

/*
 Free of a tuple where all contents have been stolen and
 is now untracked by GC. This operation is thus non-escaping.
 */
void
_PyStolenTuple_Free(PyObject *obj)
{
    assert(PyTuple_CheckExact(obj));
    PyTupleObject *op = _PyTuple_CAST(obj);
    assert(Py_SIZE(op) != 0);
    assert(!_PyObject_GC_IS_TRACKED(obj));
    // This will abort on the empty singleton (if there is one).
    if (!maybe_freelist_push(op)) {
        PyTuple_Type.tp_free((PyObject *)op);
    }
}

#if !defined(Py_GIL_DISABLED) && !defined(Py_REF_DEBUG) && !defined(Py_TRACE_REFS)
static Py_NO_INLINE void
tuple_dealloc_finish_dealloc(PyTupleObject *op, Py_ssize_t n,
                             Py_ssize_t idx, PyObject *dealloc_obj)
{
    _Py_Dealloc(dealloc_obj);
    while (--idx >= 0) {
        /* Finalizers and weakref callbacks are deferred by the finalizer
         * queue, so closing elements cannot re-enter Python to read op. */
        PyValue_XCLOSE(op->ob_item[idx]);
    }
    if (Py_UNLIKELY(!_Py_FREELIST_PUSH_UNCOUNTED_GC(tuples[n - 1], op, Py_tuple_MAXFREELIST))) {
        PyTuple_Type.tp_free((PyObject *)op);
    }
}
#endif

static Py_NO_INLINE void
tuple_dealloc_slow(PyTupleObject *op)
{
    Py_ssize_t n = Py_SIZE(op);
    if (n == 0) {
        /* The empty tuple is statically allocated. */
        if (op == &_Py_SINGLETON(tuple_empty)) {
#ifdef Py_DEBUG
            _Py_FatalRefcountError("deallocating the empty tuple singleton");
#else
            return;
#endif
        }
#ifdef Py_DEBUG
        /* tuple subclasses have their own empty instances. */
        assert(!PyTuple_CheckExact(op));
#endif
    }

    _PyObject_GC_UnTrackIfTracked(op);

    Py_ssize_t i = n;
    while (--i >= 0) {
        /* Finalizers and weakref callbacks are deferred by the finalizer
         * queue, so closing elements cannot re-enter Python to read op. */
        PyValue_XCLOSE(op->ob_item[i]);
    }
    // This will abort on the empty singleton (if there is one).
    if (!maybe_freelist_push(op)) {
        Py_TYPE(op)->tp_free((PyObject *)op);
    }
}

static void
tuple_dealloc(PyObject *self)
{
    PyTupleObject *op = _PyTuple_CAST(self);
    if (_PyObject_HasNoCountedRefs(self)) {
        assert(Py_SIZE(op) != 0);
        assert(Py_IS_TYPE(op, &PyTuple_Type));
        assert(!_PyObject_GC_IS_TRACKED(op));
#ifndef NDEBUG
        for (Py_ssize_t i = 0; i < Py_SIZE(op); i++) {
            assert(!PyValue_RefcountOnObject(op->ob_item[i]));
        }
#endif
        Py_ssize_t index = Py_SIZE(op) - 1;
        if (!Py_UNLIKELY((size_t)index >= PyTuple_MAXSAVESIZE)) {
            if (!Py_UNLIKELY(!_Py_FREELIST_PUSH_UNCOUNTED_GC(tuples[index], op, Py_tuple_MAXFREELIST))) {
                return;
            }
        }
        PyTuple_Type.tp_free(self);
        return;
    }
#if !defined(Py_GIL_DISABLED) && !defined(Py_REF_DEBUG) && !defined(Py_TRACE_REFS)
    Py_ssize_t n = Py_SIZE(op);
    if (!Py_UNLIKELY(!Py_IS_TYPE(op, &PyTuple_Type) ||
                     (size_t)(n - 1) >= PyTuple_MAXSAVESIZE))
    {
        _PyObject_GC_UnTrackIfTracked(op);
        for (Py_ssize_t i = n - 1; i >= 0; i--) {
            PyValue v = op->ob_item[i];
            if (PyValue_RefcountOnObject(v)) {
                PyObject *o = (PyObject *)_PyValue_BITS(v);
                assert(!_Py_IsStaticImmortal(o));
                _Py_DECREF_STAT_INC();
                if (Py_UNLIKELY(--o->ob_refcnt == 0)) {
                    tuple_dealloc_finish_dealloc(op, n, i, o);
                    return;
                }
            }
        }
        if (Py_UNLIKELY(!_Py_FREELIST_PUSH_UNCOUNTED_GC(tuples[n - 1], op, Py_tuple_MAXFREELIST))) {
            PyTuple_Type.tp_free(self);
        }
        return;
    }
#endif
    tuple_dealloc_slow(op);
}

static PyObject *
tuple_repr(PyObject *self)
{
    PyTupleObject *v = _PyTuple_CAST(self);
    Py_ssize_t n = PyTuple_GET_SIZE(v);
    if (n == 0) {
        return PyUnicode_FromString("()");
    }

    /* While not mutable, it is still possible to end up with a cycle in a
       tuple through an object that stores itself within a tuple (and thus
       infinitely asks for the repr of itself). This should only be
       possible within a type. */
    int res = Py_ReprEnter((PyObject *)v);
    if (res != 0) {
        return res > 0 ? PyUnicode_FromString("(...)") : NULL;
    }

    Py_ssize_t prealloc;
    if (n > 1) {
        // "(" + "1" + ", 2" * (len - 1) + ")"
        prealloc = 1 + 1 + (2 + 1) * (n - 1) + 1;
    }
    else {
        // "(1,)"
        prealloc = 4;
    }
    PyUnicodeWriter *writer = PyUnicodeWriter_Create(prealloc);
    if (writer == NULL) {
        goto error;
    }

    if (PyUnicodeWriter_WriteChar(writer, '(') < 0) {
        goto error;
    }

    /* Do repr() on each element. */
    for (Py_ssize_t i = 0; i < n; ++i) {
        if (i > 0) {
            if (PyUnicodeWriter_WriteChar(writer, ',') < 0) {
                goto error;
            }
            if (PyUnicodeWriter_WriteChar(writer, ' ') < 0) {
                goto error;
            }
        }

        /* A slot of a tuple from PyTuple_New() can still be NULL. */
        PyValueBorrow item = PyValue_Borrow(v->ob_item[i]);
        int result = PyValue_IsNull(item) ? PyUnicodeWriter_WriteRepr(writer, NULL)
                                          : _PyValue_WriteRepr(writer, item);
        if (result < 0) {
            goto error;
        }
    }

    if (n == 1) {
        if (PyUnicodeWriter_WriteChar(writer, ',') < 0) {
            goto error;
        }
    }
    if (PyUnicodeWriter_WriteChar(writer, ')') < 0) {
        goto error;
    }

    Py_ReprLeave((PyObject *)v);
    return PyUnicodeWriter_Finish(writer);

error:
    PyUnicodeWriter_Discard(writer);
    Py_ReprLeave((PyObject *)v);
    return NULL;
}


/* Hash for tuples. This is a slightly simplified version of the xxHash
   non-cryptographic hash:
   - we do not use any parallelism, there is only 1 accumulator.
   - we drop the final mixing since this is just a permutation of the
     output space: it does not help against collisions.
   - at the end, we mangle the length with a single constant.
   For the xxHash specification, see
   https://github.com/Cyan4973/xxHash/blob/master/doc/xxhash_spec.md

   The constants for the hash function are defined in pycore_tuple.h.

   If you update this code, update also frozendict_pair_hash() which copied
   this code.
*/

static Py_hash_t
tuple_hash(PyObject *op)
{
    PyTupleObject *v = _PyTuple_CAST(op);

    Py_uhash_t acc = FT_ATOMIC_LOAD_SSIZE_RELAXED(v->ob_hash);
    if (acc != (Py_uhash_t)-1) {
        return acc;
    }

    Py_ssize_t len = Py_SIZE(v);
    PyValue *item = v->ob_item;

    /* Fast path for exact 2-tuples of inline int51s, cached-hash exact strs,
       or cached-hash exact bytes: hashing cannot recurse or raise, avoiding
       recursion-depth accounting and generic _PyValue_Hash dispatch. */
    if (len == 2) {
        Py_uhash_t h0 = 0, h1 = 0;
        int fast_ok = 0;
        if (PyValue_IsInlineInt(item[0]) && PyValue_IsInlineInt(item[1])) {
            h0 = (Py_uhash_t)_PyLong_WordHash(PyValue_InlineInt64(item[0]));
            h1 = (Py_uhash_t)_PyLong_WordHash(PyValue_InlineInt64(item[1]));
            fast_ok = 1;
        }
        else if (PyValue_IsObject(item[0]) && PyValue_IsObject(item[1])) {
            PyObject *o0 = PyValue_AsKnownObjectBorrow(item[0]);
            PyObject *o1 = PyValue_AsKnownObjectBorrow(item[1]);
            if (PyUnicode_CheckExact(o0) && PyUnicode_CheckExact(o1)) {
                Py_hash_t sh0 = FT_ATOMIC_LOAD_SSIZE_RELAXED(
                    _PyASCIIObject_CAST(o0)->hash);
                Py_hash_t sh1 = FT_ATOMIC_LOAD_SSIZE_RELAXED(
                    _PyASCIIObject_CAST(o1)->hash);
                if (sh0 != -1 && sh1 != -1) {
                    h0 = (Py_uhash_t)sh0;
                    h1 = (Py_uhash_t)sh1;
                    fast_ok = 1;
                }
            }
            else if (PyBytes_CheckExact(o0) && PyBytes_CheckExact(o1)) {
                Py_hash_t sh0 = _PyBytes_GET_CACHED_HASH(_PyBytes_CAST(o0));
                Py_hash_t sh1 = _PyBytes_GET_CACHED_HASH(_PyBytes_CAST(o1));
                if (sh0 != -1 && sh1 != -1) {
                    h0 = (Py_uhash_t)sh0;
                    h1 = (Py_uhash_t)sh1;
                    fast_ok = 1;
                }
            }
        }
        if (fast_ok) {
            acc = _PyTuple_HASH_XXPRIME_5;
            acc += h0 * _PyTuple_HASH_XXPRIME_2;
            acc = _PyTuple_HASH_XXROTATE(acc);
            acc *= _PyTuple_HASH_XXPRIME_1;
            acc += h1 * _PyTuple_HASH_XXPRIME_2;
            acc = _PyTuple_HASH_XXROTATE(acc);
            acc *= _PyTuple_HASH_XXPRIME_1;
            acc += 2 ^ (_PyTuple_HASH_XXPRIME_5 ^ 3527539UL);
            if (acc == (Py_uhash_t)-1) {
                acc = 1546275796;
            }
            FT_ATOMIC_STORE_SSIZE_RELAXED(v->ob_hash, acc);
            return acc;
        }
    }

    /* Hashing an item recurses back into tuple_hash() when that item is
       itself a tuple, so guard the descent to raise RecursionError rather
       than overflow the C stack on a deeply nested tuple. */
    if (_Py_EnterRecursiveCall(" while hashing a tuple")) {
        return -1;
    }

    acc = _PyTuple_HASH_XXPRIME_5;
    for (Py_ssize_t i = 0; i < len; i++) {
        Py_uhash_t lane = _PyValue_Hash(item[i]);
        if (lane == (Py_uhash_t)-1) {
            _Py_LeaveRecursiveCall();
            return -1;
        }
        acc += lane * _PyTuple_HASH_XXPRIME_2;
        acc = _PyTuple_HASH_XXROTATE(acc);
        acc *= _PyTuple_HASH_XXPRIME_1;
    }
    _Py_LeaveRecursiveCall();

    /* Add input length, mangled to keep the historical value of hash(()). */
    acc += len ^ (_PyTuple_HASH_XXPRIME_5 ^ 3527539UL);

    if (acc == (Py_uhash_t)-1) {
        acc = 1546275796;
    }

    FT_ATOMIC_STORE_SSIZE_RELAXED(v->ob_hash, acc);

    return acc;
}

static Py_ssize_t
tuple_length(PyObject *self)
{
    PyTupleObject *a = _PyTuple_CAST(self);
    return Py_SIZE(a);
}

static int
tuple_contains_value(PyObject *self, PyValueBorrow query)
{
    PyTupleObject *a = _PyTuple_CAST(self);
    int cmp = 0;
    for (Py_ssize_t i = 0; cmp == 0 && i < Py_SIZE(a); ++i) {
        cmp = _PyValue_RichCompareBool(a->ob_item[i], query, Py_EQ);
    }
    return cmp;
}

_Py_VALUE_THUNK_CONTAINS(tuple_contains, tuple_contains_value)

static PyValue
tuple_item_value(PyObject *op, Py_ssize_t i)
{
    PyTupleObject *a = _PyTuple_CAST(op);
    if (i < 0 || i >= Py_SIZE(a)) {
        PyErr_SetString(PyExc_IndexError, "tuple index out of range");
        return PyValue_NULL;
    }
    return PyValue_DUP(a->ob_item[i]);
}

_Py_VALUE_THUNK_ITEM(tuple_item, tuple_item_value)

PyObject *
_PyTuple_FromValueArray(const PyValue *src, Py_ssize_t n)
{
    if (n == 0) {
        return tuple_get_empty();
    }
    PyTupleObject *tuple = tuple_alloc(n);
    if (tuple == NULL) {
        return NULL;
    }
    bool track = false;
    bool has_counted = false;
    for (Py_ssize_t i = 0; i < n; i++) {
        assert(PyValue_IsLanguageValue(src[i]));
        PyValue v = PyValue_DUP(src[i]);
        tuple->ob_item[i] = v;
        _PyValue_CheckHome(v);
        track |= maybe_tracked(v);
        has_counted |= PyValue_RefcountOnObject(v);
    }
    tuple_finish_track(tuple, track, has_counted);
    return (PyObject *)tuple;
}

PyObject *
PyTuple_FromArray(PyObject *const *src, Py_ssize_t n)
{
    if (n == 0) {
        return tuple_get_empty();
    }
    PyTupleObject *tuple = tuple_alloc(n);
    if (tuple == NULL) {
        return NULL;
    }
    bool track = false;
    bool has_counted = false;
    for (Py_ssize_t i = 0; i < n; i++) {
        PyValue v = PyValue_DUP(PyValue_FromObjectBorrow(src[i]));
        tuple->ob_item[i] = v;
        track |= maybe_tracked(v);
        has_counted |= PyValue_RefcountOnObject(v);
    }
    tuple_finish_track(tuple, track, has_counted);
    return (PyObject *)tuple;
}

PyObject *
_PyTuple_FromValueStealOnSuccess(const PyValue *src, Py_ssize_t n)
{
    if (n == 0) {
        return tuple_get_empty();
    }
    PyTupleObject *tuple = tuple_alloc(n);
    if (tuple == NULL) {
        return NULL;
    }
    bool track = false;
    bool has_counted = false;
    for (Py_ssize_t i = 0; i < n; i++) {
        assert(PyValue_IsLanguageValue(src[i]));
        PyValue v = src[i];
        tuple->ob_item[i] = v;
        _PyValue_CheckHome(v);
        track |= maybe_tracked(v);
        has_counted |= PyValue_RefcountOnObject(v);
    }
    tuple_finish_track(tuple, track, has_counted);
    return (PyObject *)tuple;
}

/* layouts.rop, layout Tuple alloc(_PyRop_TupleAlloc sets(size)): a tuple
 * of n items, untracked, whose items the caller sets before anything else
 * sees it (obj.InitField); the empty tuple for n == 0.  PyValue_NULL with
 * MemoryError set on failure. */
PyValue
_PyRop_TupleAlloc(Py_ssize_t n)
{
    if (Py_UNLIKELY(n == 0)) {
        return PyValue_FromNonNumberSteal(tuple_get_empty());
    }
    PyTupleObject *tuple = tuple_alloc(n);
    if (Py_UNLIKELY(tuple == NULL)) {
        return PyValue_NULL;
    }
    return PyValue_FromNonNumberSteal((PyObject *)tuple);
}

static inline int
tuple_track_check_item(PyValue v, bool *has_counted)
{
    _PyValue_CheckHome(v);
    assert(!PyValue_IsNull(v));
#if SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    if (_PyValue_OwnsCountNotNull(v)) {
        *has_counted = true;
        if (_PyGC_ValueMayBeTracked(PyValue_Borrow(v))) {
            return 1;
        }
    }
    return 0;
#else
    if (maybe_tracked(v)) {
        return 1;
    }
    *has_counted |= PyValue_RefcountOnObject(v);
    return 0;
#endif
}

/* @tuple_track: a tuple that _PyRop_TupleAlloc made, filled, is tracked
 * when an item may be, as _PyTuple_FromValueStealOnSuccess decides */
void
_PyRop_TupleTrack(PyTupleObject *tuple)
{
    Py_ssize_t n = Py_SIZE(tuple);
    PyValue *items = tuple->ob_item;
    bool has_counted = false;
    if (n == 2) {
        if (tuple_track_check_item(items[0], &has_counted) ||
            tuple_track_check_item(items[1], &has_counted)) {
            _PyObject_GC_TRACK(tuple);
            return;
        }
        if (!has_counted) {
            _PyObject_SetNoCountedRefs((PyObject *)tuple);
        }
        return;
    }
    if (n == 3) {
        if (tuple_track_check_item(items[0], &has_counted) ||
            tuple_track_check_item(items[1], &has_counted) ||
            tuple_track_check_item(items[2], &has_counted)) {
            _PyObject_GC_TRACK(tuple);
            return;
        }
        if (!has_counted) {
            _PyObject_SetNoCountedRefs((PyObject *)tuple);
        }
        return;
    }
    if (n == 4) {
        if (tuple_track_check_item(items[0], &has_counted) ||
            tuple_track_check_item(items[1], &has_counted) ||
            tuple_track_check_item(items[2], &has_counted) ||
            tuple_track_check_item(items[3], &has_counted)) {
            _PyObject_GC_TRACK(tuple);
            return;
        }
        if (!has_counted) {
            _PyObject_SetNoCountedRefs((PyObject *)tuple);
        }
        return;
    }
    for (Py_ssize_t i = 0; i < n; i++) {
        if (tuple_track_check_item(items[i], &has_counted)) {
            _PyObject_GC_TRACK(tuple);
            return;
        }
    }
    if (!has_counted) {
        _PyObject_SetNoCountedRefs((PyObject *)tuple);
    }
}

/* @obj.RefillPair: the items of a pair that only its owner holds, replaced
 * as enum_next_value replaced them: the hash and the collector's links are
 * reset before the old items close, since closing can run a finalizer. */
void
_PyRop_RefillPair(PyValue t, PyValue index, PyValue item)
{
    PyTupleObject *pair = (PyTupleObject *)PyValue_AsKnownObjectBorrow(PyValue_Borrow(t));
    assert(Py_SIZE(pair) == 2);
    PyValue old_index = pair->ob_item[0];
    PyValue old_item = pair->ob_item[1];
    pair->ob_item[0] = index;
    pair->ob_item[1] = item;
    _PyTuple_RecycleAfterFill((PyObject *)pair);
    if (!_PyObject_GC_IS_TRACKED(pair) &&
        !PyValue_RefcountOnObject(index) && !PyValue_RefcountOnObject(item)) {
        _PyObject_SetNoCountedRefs((PyObject *)pair);
    }
    PyValue_XCLOSE(old_index);
    PyValue_XCLOSE(old_item);
}

PyObject *
_PyTuple_FromArraySteal(PyObject *const *src, Py_ssize_t n)
{
    /* Acquire every destination owner before retiring any input. */
    PyObject *tuple = PyTuple_FromArray(src, n);
    for (Py_ssize_t i = 0; i < n; i++) {
        Py_DECREF(src[i]);
    }
    return tuple;
}

static PyObject *
tuple_slice(PyTupleObject *a, Py_ssize_t ilow,
           Py_ssize_t ihigh)
{
    if (ilow < 0)
        ilow = 0;
    if (ihigh > Py_SIZE(a))
        ihigh = Py_SIZE(a);
    if (ihigh < ilow)
        ihigh = ilow;
    if (ilow == 0 && ihigh == Py_SIZE(a) && PyTuple_CheckExact(a)) {
        return Py_NewRef(a);
    }
    return _PyTuple_FromValueArray(a->ob_item + ilow, ihigh - ilow);
}

PyObject *
_PyTuple_BinarySlice(PyObject *container, PyObject *start, PyObject *stop)
{
    assert(PyTuple_CheckExact(container));
    Py_ssize_t len = Py_SIZE(container);
    Py_ssize_t istart, istop;
    if (!_PyEval_UnpackIndices(start, stop, len, &istart, &istop)) {
        return NULL;
    }
    if (istart == 0 && istop == len) {
        return Py_NewRef(container);
    }
    if (istop < istart) {
        istop = istart;
    }
    return _PyTuple_FromValueArray(((PyTupleObject *)container)->ob_item + istart,
                             istop - istart);
}

PyObject *
PyTuple_GetSlice(PyObject *op, Py_ssize_t i, Py_ssize_t j)
{
    if (op == NULL || !PyTuple_Check(op)) {
        PyErr_BadInternalCall();
        return NULL;
    }
    return tuple_slice((PyTupleObject *)op, i, j);
}

PyObject *
_PyTuple_Concat(PyObject *aa, PyObject *bb)
{
    PyTupleObject *a = _PyTuple_CAST(aa);
    if (Py_SIZE(a) == 0 && PyTuple_CheckExact(bb)) {
        return Py_NewRef(bb);
    }
    if (!PyTuple_Check(bb)) {
        PyErr_Format(PyExc_TypeError,
             "can only concatenate tuple (not \"%.200s\") to tuple",
                 Py_TYPE(bb)->tp_name);
        return NULL;
    }
    PyTupleObject *b = (PyTupleObject *)bb;

    if (Py_SIZE(b) == 0 && PyTuple_CheckExact(a)) {
        return Py_NewRef(a);
    }
    assert((size_t)Py_SIZE(a) + (size_t)Py_SIZE(b) < PY_SSIZE_T_MAX);
    Py_ssize_t size = Py_SIZE(a) + Py_SIZE(b);
    if (size == 0) {
        return tuple_get_empty();
    }

    PyTupleObject *np = tuple_alloc(size);
    if (np == NULL) {
        return NULL;
    }

    bool track = false;
    bool has_counted = false;
    PyValue *src = a->ob_item;
    PyValue *dest = np->ob_item;
    for (Py_ssize_t i = 0; i < Py_SIZE(a); i++) {
        PyValue v = PyValue_DUP(PyValue_Borrow(src[i]));
        dest[i] = v;
        track |= maybe_tracked(v);
        has_counted |= PyValue_RefcountOnObject(v);
    }

    src = b->ob_item;
    dest = np->ob_item + Py_SIZE(a);
    for (Py_ssize_t i = 0; i < Py_SIZE(b); i++) {
        PyValue v = PyValue_DUP(PyValue_Borrow(src[i]));
        dest[i] = v;
        track |= maybe_tracked(v);
        has_counted |= PyValue_RefcountOnObject(v);
    }

    tuple_finish_track(np, track, has_counted);
    return (PyObject *)np;
}

PyObject *
_PyTuple_Repeat(PyObject *self, Py_ssize_t n)
{
    PyTupleObject *a = _PyTuple_CAST(self);
    const Py_ssize_t input_size = Py_SIZE(a);
    if (input_size == 0 || n == 1) {
        if (PyTuple_CheckExact(a)) {
            /* Since tuples are immutable, we can return a shared
               copy in this case */
            return Py_NewRef(a);
        }
    }
    if (input_size == 0 || n <= 0) {
        return tuple_get_empty();
    }
    assert(n>0);

    if (input_size > PY_SSIZE_T_MAX / n)
        return PyErr_NoMemory();
    Py_ssize_t output_size = input_size * n;

    PyTupleObject *np = tuple_alloc(output_size);
    if (np == NULL)
        return NULL;

    bool track = false;
    bool has_counted = false;
    PyValue *dest = np->ob_item;
    if (input_size == 1) {
        // The n copies' counts are added in bulk below.
        PyValue value = a->ob_item[0];
        if (PyValue_RefcountOnObject(value)) {
            _Py_RefcntAdd(PyValue_AsKnownObjectBorrow(value), n);
            has_counted = true;
        }
        track = maybe_tracked(value);
        PyValue *end = dest + output_size;
        while (dest < end) {
            *dest++ = value;
        }
    }
    else {
        for (Py_ssize_t i = 0; i < input_size; i++) {
            // The n copies' counts are added in bulk below.
            PyValue value = a->ob_item[i];
            if (PyValue_RefcountOnObject(value)) {
                _Py_RefcntAdd(PyValue_AsKnownObjectBorrow(value), n);
                has_counted = true;
            }
            track |= maybe_tracked(value);
            dest[i] = value;
        }
        _Py_memory_repeat((char *)dest, sizeof(PyValue) * output_size,
                          sizeof(PyValue) * input_size);
    }
    tuple_finish_track(np, track, has_counted);
    return (PyObject *) np;
}

/*[clinic input]
tuple.index

    value: object
    start: slice_index(accept={int}) = 0
    stop: slice_index(accept={int}, c_default="PY_SSIZE_T_MAX") = sys.maxsize
    /

Return first index of value.

Raises ValueError if the value is not present.
[clinic start generated code]*/

static PyValue
tuple_index_impl(PyTupleObject *self, PyValueBorrow value, Py_ssize_t start,
                 Py_ssize_t stop)
/*[clinic end generated code: output=87478834e7c8c6f9 input=fb39e9874a21fe3f]*/
{
    Py_ssize_t i;

    if (start < 0) {
        start += Py_SIZE(self);
        if (start < 0)
            start = 0;
    }
    if (stop < 0) {
        stop += Py_SIZE(self);
    }
    else if (stop > Py_SIZE(self)) {
        stop = Py_SIZE(self);
    }
    for (i = start; i < stop; i++) {
        int cmp = _PyValue_RichCompareBool(self->ob_item[i],
                                          value, Py_EQ);
        if (cmp > 0)
            return PyValue_FromInt64(i);
        else if (cmp < 0)
            return PyValue_NULL;
    }
    PyErr_SetString(PyExc_ValueError, "tuple.index(x): x not in tuple");
    return PyValue_NULL;
}

/*[clinic input]
tuple.count

     value: object
     /

Return number of occurrences of value.
[clinic start generated code]*/

static PyValue
tuple_count_impl(PyTupleObject *self, PyValueBorrow value)
/*[clinic end generated code: output=975501953c69033d input=531721aff65bd772]*/
{
    Py_ssize_t count = 0;
    Py_ssize_t i;

    for (i = 0; i < Py_SIZE(self); i++) {
        int cmp = _PyValue_RichCompareBool(self->ob_item[i],
                                          value, Py_EQ);
        if (cmp > 0)
            count++;
        else if (cmp < 0)
            return PyValue_NULL;
    }
    return PyValue_FromInt64(count);
}

static int
tuple_traverse(PyObject *self, visitproc visit, void *arg)
{
    PyTupleObject *o = _PyTuple_CAST(self);
    for (Py_ssize_t i = Py_SIZE(o); --i >= 0; ) {
        _Py_VISIT_VALUE(o->ob_item[i]);
    }
    return 0;
}

static PyObject *
tuple_richcompare(PyObject *v, PyObject *w, int op)
{
    PyTupleObject *vt, *wt;
    Py_ssize_t i;
    Py_ssize_t vlen, wlen;

    if (!PyTuple_Check(v) || !PyTuple_Check(w))
        Py_RETURN_NOTIMPLEMENTED;

    vt = (PyTupleObject *)v;
    wt = (PyTupleObject *)w;

    vlen = Py_SIZE(vt);
    wlen = Py_SIZE(wt);

    /* Note:  the corresponding code for lists has an "early out" test
     * here when op is EQ or NE and the lengths differ.  That pays there,
     * but Tim was unable to find any real code where EQ/NE tuple
     * compares don't have the same length, so testing for it here would
     * have cost without benefit.
     */

    /* Search for the first index where items are different.
     * Note that because tuples are immutable, it's safe to reuse
     * vlen and wlen across the comparison calls.
     */
    for (i = 0; i < vlen && i < wlen; i++) {
        PyValue vi = vt->ob_item[i];
        PyValue wi = wt->ob_item[i];
        if (PyValue_Is(vi, wi)) {
            /* Identical items are always equal in Python container comparisons
             * (including NaN and -0.0 == -0.0). */
            continue;
        }
        if (PyValue_IsInline(vi) && PyValue_IsInline(wi)) {
            /* Two inline values are exact int51s or non-NaN doubles; an int51
             * converts to double without precision loss, and -0.0 == 0.0
             * despite differing bit patterns. */
            if (PyValue_BothInlineInt(vi, wi)) {
                int64_t a = _PyValue_IntScaled(vi);
                int64_t b = _PyValue_IntScaled(wi);
                assert(a != b);
                Py_RETURN_RICHCOMPARE(a, b, op);
            }
            double a = 0.0, b = 0.0;
            bool floats = PyValue_FloatOperandValues(vi, wi, &a, &b);
            assert(floats);
            (void)floats;
            if (a == b) {
                continue;
            }
            Py_RETURN_RICHCOMPARE(a, b, op);
        }
        int k = _PyValue_RichCompareBool(vi, wi, Py_EQ);
        if (k < 0)
            return NULL;
        if (!k)
            break;
    }

    if (i >= vlen || i >= wlen) {
        /* No more items to compare -- compare sizes */
        Py_RETURN_RICHCOMPARE(vlen, wlen, op);
    }

    /* We have an item that differs -- shortcuts for EQ/NE */
    if (op == Py_EQ) {
        Py_RETURN_FALSE;
    }
    if (op == Py_NE) {
        Py_RETURN_TRUE;
    }

    /* Compare the final item again using the proper operator */
    return _PyValue_RichCompareObject(vt->ob_item[i], wt->ob_item[i], op);
}

static PyValue
tuple_subtype_new(PyTypeObject *type, PyValueBorrow iterable);

/*[clinic input]
@vectorcall
@classmethod
tuple.__new__ as tuple_new
    iterable: object(c_default="NULL") = ()
    /

Built-in immutable sequence.

If no argument is given, the constructor returns an empty tuple.
If iterable is specified the tuple is initialized from iterable's items.

If the argument is a tuple, the return value is the same object.
[clinic start generated code]*/

static PyValue
tuple_new_impl(PyTypeObject *type, PyValueBorrow iterable)
/*[clinic end generated code: output=fc7ab1c501916052 input=8fdda913493ebe48]*/
{
    if (type != &PyTuple_Type)
        return tuple_subtype_new(type, iterable);

    if (PyValue_IsNull(iterable)) {
        return _PyValue_FromObjectResult(tuple_get_empty());
    }
    else {
        return _PyValue_FromObjectResult(_PyValue_SequenceTuple(iterable));
    }
}

static PyValue
tuple_subtype_new(PyTypeObject *type, PyValueBorrow iterable)
{
    PyObject *tmp, *newobj;
    Py_ssize_t i, n;

    assert(PyType_IsSubtype(type, &PyTuple_Type));
    // tuple subclasses must implement the GC protocol
    assert(_PyType_IS_GC(type));

    PyValue tmp_value = tuple_new_impl(&PyTuple_Type, iterable);
    if (PyValue_IsNull(tmp_value))
        return PyValue_NULL;
    tmp = PyValue_AsKnownObjectSteal(tmp_value);
    assert(PyTuple_Check(tmp));
    /* This may allocate an empty tuple that is not the global one. */
    newobj = type->tp_alloc(type, n = PyTuple_GET_SIZE(tmp));
    if (newobj == NULL) {
        Py_DECREF(tmp);
        return PyValue_NULL;
    }
    for (i = 0; i < n; i++) {
        _PyTuple_CAST(newobj)->ob_item[i] =
            PyValue_DUP(_PyTuple_CAST(tmp)->ob_item[i]);
    }
    Py_DECREF(tmp);

    _PyTuple_RESET_HASH_CACHE(newobj);

    // Don't track if a subclass tp_alloc is PyType_GenericAlloc()
    if (!_PyObject_GC_IS_TRACKED(newobj)) {
        _PyObject_GC_TRACK(newobj);
    }
    return _PyValue_FromObjectResult(newobj);
}

static PyValue
tuple_concat_value(PyObject *aa, PyValueBorrow bb)
{
    if (!PyValue_IsObject(bb)
        || !PyTuple_Check(PyValue_AsKnownObjectBorrow(bb)))
    {
        PyErr_Format(PyExc_TypeError,
             "can only concatenate tuple (not \"%.200s\") to tuple",
                 PyValue_TYPE(bb)->tp_name);
        return PyValue_NULL;
    }
    return _PyValue_FromObjectResult(
        _PyTuple_Concat(aa, PyValue_AsKnownObjectBorrow(bb)));
}

_Py_VALUE_THUNK_CONCAT(tuple_concat, tuple_concat_value)

static PySequenceMethods tuple_as_sequence = {
    tuple_length,                               /* sq_length */
    tuple_concat,                               /* sq_concat */
    _PyTuple_Repeat,                            /* sq_repeat */
    tuple_item,                                 /* sq_item */
    0,                                          /* sq_slice */
    0,                                          /* sq_ass_item */
    0,                                          /* sq_ass_slice */
    tuple_contains,                             /* sq_contains */
};

_PyValueIndexPair
_PyTuple_IterValue(PyObject *obj, Py_ssize_t index)
{
    assert(index >= 0);
    if (index >= PyTuple_GET_SIZE(obj)) {
        return (_PyValueIndexPair) { .value = PyValue_NULL, .index = index };
    }
    PyValue result = PyValue_DUP(_PyTuple_CAST(obj)->ob_item[index]);
    return (_PyValueIndexPair) { .value = result, .index = index + 1 };
}

static PyValue
tuple_subscript_value(PyObject *op, PyValueBorrow item)
{
    PyTupleObject *self = _PyTuple_CAST(op);
    if (_PyValue_IndexCheck(item)) {
        Py_ssize_t i = _PyValue_AsSsize_t(item, PyExc_IndexError);
        if (i == -1 && PyErr_Occurred())
            return PyValue_NULL;
        if (i < 0)
            i += PyTuple_GET_SIZE(self);
        return tuple_item_value(op, i);
    }
    else if (PyValue_IsObject(item)
             && PySlice_Check(PyValue_AsKnownObjectBorrow(item)))
    {
        Py_ssize_t start, stop, step, slicelength, i;
        size_t cur;
        PyValue it;
        PyValue *src, *dest;

        if (PySlice_Unpack(PyValue_AsKnownObjectBorrow(item), &start, &stop, &step) < 0) {
            return PyValue_NULL;
        }
        slicelength = PySlice_AdjustIndices(PyTuple_GET_SIZE(self), &start,
                                            &stop, step);

        if (slicelength <= 0) {
            return _PyValue_FromObjectResult(tuple_get_empty());
        }
        else if (start == 0 && step == 1 &&
                 slicelength == PyTuple_GET_SIZE(self) &&
                 PyTuple_CheckExact(self)) {
            return PyValue_FromObjectSteal(Py_NewRef(self));
        }
        else {
            PyTupleObject* result = tuple_alloc(slicelength);
            if (!result) return PyValue_NULL;

            bool track = false;
            bool has_counted = false;
            src = self->ob_item;
            dest = result->ob_item;
            for (cur = start, i = 0; i < slicelength;
                 cur += step, i++) {
                it = PyValue_DUP(src[cur]);
                dest[i] = it;
                track |= maybe_tracked(it);
                has_counted |= PyValue_RefcountOnObject(it);
            }

            tuple_finish_track(result, track, has_counted);
            return PyValue_FromObjectSteal((PyObject *)result);
        }
    }
    else {
        PyErr_Format(PyExc_TypeError,
                     "tuple indices must be integers or slices, not %.200s",
                     PyValue_TYPE(item)->tp_name);
        return PyValue_NULL;
    }
}

_Py_VALUE_THUNK_SUBSCRIPT(tuple_subscript, tuple_subscript_value)

/*[clinic input]
tuple.__getnewargs__
[clinic start generated code]*/

static PyValue
tuple___getnewargs___impl(PyTupleObject *self)
/*[clinic end generated code: output=7e029464785606d2 input=1aeb4b286a21639a]*/
{
    return _PyValue_FromObjectResult(Py_BuildValue("(N)", tuple_slice(self, 0, Py_SIZE(self))));
}


PyDoc_STRVAR(tuple_class_getitem_doc,
"Tuples are generic over the types of their contents.\n\n\
For example, use ``tuple[int, str]`` for a pair whose first element\n\
is an int and second element is a string.\n\n\
Tuples also support the form ``tuple[T, ...]`` to indicate\n\
an arbitrary length tuple of elements of type T.");

static PyMethodDef tuple_methods[] = {
    TUPLE___GETNEWARGS___METHODDEF
    TUPLE_INDEX_METHODDEF
    TUPLE_COUNT_METHODDEF
    {"__class_getitem__", Py_GenericAlias, METH_O|METH_CLASS, tuple_class_getitem_doc},
    {NULL,              NULL}           /* sentinel */
};

static PyMappingMethods tuple_as_mapping = {
    tuple_length,
    tuple_subscript,
    0
};

static PyObject *tuple_iter(PyObject *seq);

_Py_VALUE_NOTIMPL_RICHCMP(tuple_richcompare_value, tuple_richcompare)

PyTypeObject PyTuple_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "tuple",
    sizeof(PyTupleObject) - sizeof(PyValue),
    sizeof(PyValue),
    tuple_dealloc,                              /* tp_dealloc */
    0,                                          /* tp_vectorcall_offset */
    0,                                          /* tp_getattr */
    0,                                          /* tp_setattr */
    0,                                          /* tp_as_async */
    tuple_repr,                                 /* tp_repr */
    0,                                          /* tp_as_number */
    &tuple_as_sequence,                         /* tp_as_sequence */
    &tuple_as_mapping,                          /* tp_as_mapping */
    tuple_hash,                                 /* tp_hash */
    0,                                          /* tp_call */
    0,                                          /* tp_str */
    PyObject_GenericGetAttr,                    /* tp_getattro */
    0,                                          /* tp_setattro */
    0,                                          /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC |
        Py_TPFLAGS_BASETYPE | Py_TPFLAGS_TUPLE_SUBCLASS |
        _Py_TPFLAGS_MATCH_SELF | Py_TPFLAGS_SEQUENCE,  /* tp_flags */
    tuple_new__doc__,                           /* tp_doc */
    tuple_traverse,                             /* tp_traverse */
    0,                                          /* tp_clear */
    tuple_richcompare,                          /* tp_richcompare */
    0,                                          /* tp_weaklistoffset */
    tuple_iter,                                 /* tp_iter */
    0,                                          /* tp_iternext */
    tuple_methods,                              /* tp_methods */
    0,                                          /* tp_members */
    0,                                          /* tp_getset */
    0,                                          /* tp_base */
    0,                                          /* tp_dict */
    0,                                          /* tp_descr_get */
    0,                                          /* tp_descr_set */
    0,                                          /* tp_dictoffset */
    0,                                          /* tp_init */
    0,                                          /* tp_alloc */
    tuple_new,                                  /* tp_new */
    PyObject_GC_Del,                            /* tp_free */
    .tp_vectorcall = _PyValue_VectorcallThunk,
    .tp_value_vectorcall = (_Py_valuefunc)tuple_vectorcall,
    .tp_version_tag = _Py_TYPE_VERSION_TUPLE,
    ._tp_iteritem = _PyTuple_IterValue,
    .tp_value = {
        .subscript = _Py_VALUE_SLOT_INIT(subscript, tuple_subscript_value),
        .contains = _Py_VALUE_SLOT_INIT(contains, tuple_contains_value),
        .item = _Py_VALUE_SLOT_INIT(item, tuple_item_value),
        .sq_concat = _Py_VALUE_SLOT_INIT(sq_concat, tuple_concat_value),
        .richcompare = _Py_VALUE_SLOT_INIT(richcompare, tuple_richcompare_value),
    },
};

/* The following function breaks the notion that tuples are immutable:
   it changes the size of a tuple.  We get away with this only if there
   is only one module referencing the object.  You can also think of it
   as creating a new tuple object and destroying the old one, only more
   efficiently.  In any case, don't use this if the tuple may already be
   known to some other part of the code. */

int
_PyTuple_Resize(PyObject **pv, Py_ssize_t newsize)
{
    PyTupleObject *v;
    PyTupleObject *sv;
    Py_ssize_t i;
    Py_ssize_t oldsize;

    v = (PyTupleObject *) *pv;
    if (v == NULL || !Py_IS_TYPE(v, &PyTuple_Type) || newsize < 0 ||
        (Py_SIZE(v) != 0 && !_PyObject_IsUniquelyReferenced(*pv))) {
        *pv = 0;
        Py_XDECREF(v);
        PyErr_BadInternalCall();
        return -1;
    }

    oldsize = Py_SIZE(v);
    if (oldsize == newsize) {
        return 0;
    }
    if (newsize == 0) {
        Py_DECREF(v);
        *pv = tuple_get_empty();
        return 0;
    }
    if (oldsize == 0) {
#ifdef Py_DEBUG
        assert(v == &_Py_SINGLETON(tuple_empty));
#endif
        /* The empty tuple is statically allocated so we never
           resize it in-place. */
        Py_DECREF(v);
        *pv = PyTuple_New(newsize);
        return *pv == NULL ? -1 : 0;
    }
    /* Check for overflow */
    if ((size_t)newsize > ((size_t)PY_SSIZE_T_MAX - (sizeof(PyTupleObject) -
                sizeof(PyValue))) / sizeof(PyValue)) {
        *pv = NULL;
        Py_DECREF(v);
        PyErr_NoMemory();
        return -1;
    }

    _PyObject_ClearNoCountedRefs((PyObject *)v);
    _PyObject_GC_UnTrackIfTracked(v);
#ifdef Py_TRACE_REFS
    _Py_ForgetReference((PyObject *) v);
#endif
    /* DECREF items deleted by shrinkage */
    for (i = newsize; i < oldsize; i++) {
        PyValue_CLEAR(v->ob_item[i]);
    }
    _PyReftracerTrack((PyObject *)v, PyRefTracer_DESTROY);
    sv = PyObject_GC_Resize(PyTupleObject, v, newsize);
    if (sv == NULL) {
        *pv = NULL;
#ifdef Py_REF_DEBUG
        _Py_DecRefTotal(_PyThreadState_GET());
#endif
        /* The failed reallocation leaves the original items owned by v. */
        i = oldsize;
        while (--i >= 0) {
            PyValue_CLEAR(v->ob_item[i]);
        }
        PyObject_GC_Del(v);
        return -1;
    }
    _Py_NewReferenceNoTotal((PyObject *) sv);
    /* Zero out items added by growing */
    for (i = oldsize; i < newsize; i++) {
        sv->ob_item[i] = PyValue_NULL;
    }
    *pv = (PyObject *) sv;
    _PyObject_GC_TRACK(sv);
    return 0;
}

/*********************** Tuple Iterator **************************/

#define _PyTupleIterObject_CAST(op) ((_PyTupleIterObject *)(op))

static void
tupleiter_dealloc(PyObject *self)
{
    _PyTupleIterObject *it = _PyTupleIterObject_CAST(self);
    _PyObject_GC_UNTRACK(it);
    Py_XDECREF(it->it_seq);
    assert(Py_IS_TYPE(self, &PyTupleIter_Type));
    _Py_FREELIST_FREE(tuple_iters, it, PyObject_GC_Del);
}

static int
tupleiter_traverse(PyObject *self, visitproc visit, void *arg)
{
    _PyTupleIterObject *it = _PyTupleIterObject_CAST(self);
    Py_VISIT(it->it_seq);
    return 0;
}

static _PyStatusValue
tupleiter_next_value(PyObject *self)
{
    _PyTupleIterObject *it = _PyTupleIterObject_CAST(self);
    PyTupleObject *seq = it->it_seq;
    if (seq == NULL) {
        return (_PyStatusValue){PYGEN_RETURN, PyValue_NULL};
    }
    assert(PyTuple_Check(seq));
    Py_ssize_t index = FT_ATOMIC_LOAD_SSIZE_RELAXED(it->it_index);
    if (index < PyTuple_GET_SIZE(seq)) {
        PyValue value = PyValue_DUP(seq->ob_item[index]);
        FT_ATOMIC_STORE_SSIZE_RELAXED(it->it_index, index + 1);
        return (_PyStatusValue){PYGEN_NEXT, value};
    }
    it->it_seq = NULL;
    _PyObject_DecRefDraining((PyObject *)seq);
    return (_PyStatusValue){PYGEN_RETURN, PyValue_NULL};
}

/* A failed box consumes the item (see listiter_next()). */
_Py_VALUE_THUNK_ITERNEXT(tupleiter_next, tupleiter_next_value)

static PyObject *
tupleiter_len(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    _PyTupleIterObject *it = _PyTupleIterObject_CAST(self);
    Py_ssize_t len = 0;
#ifdef Py_GIL_DISABLED
    Py_ssize_t idx = FT_ATOMIC_LOAD_SSIZE_RELAXED(it->it_index);
    Py_ssize_t seq_len = PyTuple_GET_SIZE(it->it_seq);
    if (idx < seq_len)
        len = seq_len - idx;
#else
    if (it->it_seq)
        len = PyTuple_GET_SIZE(it->it_seq) - it->it_index;
#endif
    return PyLong_FromSsize_t(len);
}

PyDoc_STRVAR(length_hint_doc, "Private method returning an estimate of len(list(it)).");

static PyObject *
tupleiter_reduce(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    PyObject *iter = _PyEval_GetBuiltin(&_Py_ID(iter));

    /* _PyEval_GetBuiltin can invoke arbitrary code,
     * call must be before access of iterator pointers.
     * see issue #101765 */
    _PyTupleIterObject *it = _PyTupleIterObject_CAST(self);

#ifdef Py_GIL_DISABLED
    Py_ssize_t idx = FT_ATOMIC_LOAD_SSIZE_RELAXED(it->it_index);
    if (idx < PyTuple_GET_SIZE(it->it_seq))
        return Py_BuildValue("N(O)n", iter, it->it_seq, idx);
#else
    if (it->it_seq)
        return Py_BuildValue("N(O)n", iter, it->it_seq, it->it_index);
#endif
    return Py_BuildValue("N(())", iter);
}

static PyObject *
tupleiter_setstate(PyObject *self, PyObject *state)
{
    _PyTupleIterObject *it = _PyTupleIterObject_CAST(self);
    Py_ssize_t index = _PyValue_IntAsSsize_t(PyValue_FromObjectBorrow(state));
    if (index == -1 && PyErr_Occurred())
        return NULL;
    if (it->it_seq != NULL) {
        if (index < 0)
            index = 0;
        else if (index > PyTuple_GET_SIZE(it->it_seq))
            index = PyTuple_GET_SIZE(it->it_seq); /* exhausted iterator */
        FT_ATOMIC_STORE_SSIZE_RELAXED(it->it_index, index);
    }
    Py_RETURN_NONE;
}

PyDoc_STRVAR(reduce_doc, "Return state information for pickling.");
PyDoc_STRVAR(setstate_doc, "Set state information for unpickling.");

static PyMethodDef tupleiter_methods[] = {
    {"__length_hint__", tupleiter_len, METH_NOARGS, length_hint_doc},
    {"__reduce__", tupleiter_reduce, METH_NOARGS, reduce_doc},
    {"__setstate__", tupleiter_setstate, METH_O, setstate_doc},
    {NULL, NULL, 0, NULL} /* sentinel */
};

PyTypeObject PyTupleIter_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "tuple_iterator",                           /* tp_name */
    sizeof(_PyTupleIterObject),                 /* tp_basicsize */
    0,                                          /* tp_itemsize */
    /* methods */
    tupleiter_dealloc,                          /* tp_dealloc */
    0,                                          /* tp_vectorcall_offset */
    0,                                          /* tp_getattr */
    0,                                          /* tp_setattr */
    0,                                          /* tp_as_async */
    0,                                          /* tp_repr */
    0,                                          /* tp_as_number */
    0,                                          /* tp_as_sequence */
    0,                                          /* tp_as_mapping */
    0,                                          /* tp_hash */
    0,                                          /* tp_call */
    0,                                          /* tp_str */
    PyObject_GenericGetAttr,                    /* tp_getattro */
    0,                                          /* tp_setattro */
    0,                                          /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,/* tp_flags */
    0,                                          /* tp_doc */
    tupleiter_traverse,                         /* tp_traverse */
    0,                                          /* tp_clear */
    0,                                          /* tp_richcompare */
    0,                                          /* tp_weaklistoffset */
    PyObject_SelfIter,                          /* tp_iter */
    tupleiter_next,                             /* tp_iternext */
    tupleiter_methods,                          /* tp_methods */
    0,
    .tp_value = {
        .iternext = _Py_VALUE_SLOT_INIT(iternext, tupleiter_next_value),
    },
};

static PyObject *
tuple_iter(PyObject *seq)
{
    if (!PyTuple_Check(seq)) {
        PyErr_BadInternalCall();
        return NULL;
    }
    _PyTupleIterObject *it = _Py_FREELIST_POP_KNOWN_GC(_PyTupleIterObject, tuple_iters, true);
    if (it == NULL) {
        it = PyObject_GC_New(_PyTupleIterObject, &PyTupleIter_Type);
        if (it == NULL)
            return NULL;
    }
    it->it_index = 0;
    it->it_seq = (PyTupleObject *)Py_NewRef(seq);
    _PyObject_GC_TRACK(it);
    return (PyObject *)it;
}


/*************
 * freelists *
 *************/

static inline int
maybe_freelist_push(PyTupleObject *op)
{
    if (!Py_IS_TYPE(op, &PyTuple_Type)) {
        return 0;
    }
    Py_ssize_t index = Py_SIZE(op) - 1;
    if (index < PyTuple_MAXSAVESIZE) {
        return _Py_FREELIST_PUSH_UNCOUNTED_GC(tuples[index], op, Py_tuple_MAXFREELIST);
    }
    return 0;
}

/* Print summary info about the state of the optimized allocator */
void
_PyTuple_DebugMallocStats(FILE *out)
{
    for (int i = 0; i < PyTuple_MAXSAVESIZE; i++) {
        int len = i + 1;
        char buf[128];
        PyOS_snprintf(buf, sizeof(buf),
                      "free %d-sized PyTupleObject", len);
        _PyDebugAllocatorStats(out, buf, _Py_FREELIST_SIZE(tuples[i]),
                               _PyType_PreHeaderSize(&PyTuple_Type) + _PyObject_VAR_SIZE(&PyTuple_Type, len));
    }
}
