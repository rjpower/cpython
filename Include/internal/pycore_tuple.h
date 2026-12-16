#ifndef Py_INTERNAL_TUPLE_H
#define Py_INTERNAL_TUPLE_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_object.h"        // _PyObject_GC_IS_TRACKED
#include "pycore_structs.h"       // PyValue
#include "pycore_value_ops.h"     // _PyValueIndexPair

extern void _PyTuple_MaybeUntrack(PyObject *);
extern void _PyTuple_DebugMallocStats(FILE *out);

/* runtime lifecycle */

extern PyStatus _PyTuple_InitGlobalObjects(PyInterpreterState *);


/* other API */

PyAPI_FUNC(void) _PyStolenTuple_Free(PyObject *self);

#define _PyTuple_ITEMS(op) _Py_RVALUE(_PyTuple_CAST(op)->ob_item)

PyAPI_FUNC(PyObject *)_PyTuple_FromValueStealOnSuccess(const PyValue *, Py_ssize_t);
/* Source storage must remain stable across allocation. Values are borrowed. */
PyAPI_FUNC(PyObject *) _PyTuple_FromValueArray(const PyValue *, Py_ssize_t);
PyAPI_FUNC(PyObject *)_PyTuple_FromArraySteal(PyObject *const *, Py_ssize_t);
PyAPI_FUNC(PyObject *) _PyTuple_BinarySlice(PyObject *, PyObject *, PyObject *);
PyAPI_FUNC(PyObject *) _PyTuple_Concat(PyObject *, PyObject *);
PyAPI_FUNC(PyObject *) _PyTuple_Repeat(PyObject *self, Py_ssize_t n);

Py_VALUE_COMPAT(_PyTuple_PackValues)
PyAPI_FUNC(PyObject *) _PyTuple_FromPair(PyObject *, PyObject *);
Py_VALUE_COMPAT(_PyTuple_FromPairTakeValue)
PyAPI_FUNC(PyObject *) _PyTuple_FromPairSteal(PyObject *, PyObject *);

/* The value forms of PyTuple_Pack(n, ...), _PyTuple_FromPair() and
   _PyTuple_FromPairSteal(). PyTuple_Pack is variadic, and a PyValue must not
   reach a variadic call, so PackValues takes the n borrowed inputs as an
   array, written as a compound literal at the call:
       _PyTuple_PackValues(2, (PyValueBorrow[]){PyValue_Borrow(a), b});
   It retains them into the new tuple, which is safe because the allocation
   runs no Python. FromPairTakeValue consumes both
   owners on every exit. Each returns a new tuple, or NULL with an
   exception. */
PyAPI_FUNC(PyObject *) _PyTuple_PackValues(Py_ssize_t n,
                                           const PyValueBorrow *items);
PyAPI_FUNC(PyObject *) _PyTuple_FromPairTakeValue(PyValue, PyValue);

/* The Tuple layout's allocator and the tracking of a filled tuple
 * (layouts.rop, Build.Tuple).  Declared here, where tupleobject.c sees
 * the export, because the evaluator's leaf table calls them. */
PyAPI_FUNC(PyValue) _PyRop_TupleAlloc(Py_ssize_t n);
PyAPI_FUNC(void) _PyRop_TupleTrack(PyTupleObject *tuple);
PyAPI_FUNC(void) _PyRop_RefillPair(PyValue pair, PyValue index, PyValue item);

extern _PyValueIndexPair _PyTuple_IterValue(PyObject *, Py_ssize_t);

/* A borrow rooted by the tuple. Retain it (PyValue_DUP()) before a callback
   can remove its owner. Generic object-form reads use the owning
   PyTuple_GetItemRef(). */
#undef PyTuple_GET_VALUE
static inline PyValueBorrow
PyTuple_GET_VALUE(PyObject *op, Py_ssize_t index)
{
    PyTupleObject *tuple = _PyTuple_CAST(op);
    assert(0 <= index && index < Py_SIZE(tuple));
    return PyValue_Borrow(tuple->ob_item[index]);
}
#define PyTuple_GET_VALUE(op, index) \
    PyTuple_GET_VALUE(_PyObject_CAST(op), (index))

/* PyTuple_GetValue() for a caller that holds a tuple and an index it has
   already bounded: the owner of item index, with no type or range check. */
static inline PyValue
_PyTuple_GetValue(PyObject *op, Py_ssize_t index)
{
    assert(PyTuple_Check(op));
    return PyValue_XDUP(PyTuple_GET_VALUE(op, index));
}

/* Proven object-only metadata, such as a code object's tuple of names. This
   cannot be used for an arbitrary constant, argument or container element. */
static inline PyObject *
_PyTuple_GET_OBJECT(PyObject *tuple, Py_ssize_t index)
{
    PyValueBorrow value = PyTuple_GET_VALUE(tuple, index);
    assert(PyValue_IsObject(value));
    return PyValue_AsKnownObjectBorrow(value);
}

/* Replace item i of a result tuple that an iterator recycles, taking the
   reference to item and releasing the old one. The caller takes its own
   reference to the tuple first, so a destructor that re-enters the iterator
   sees a shared tuple and builds a new one; call _PyTuple_Recycle() after
   the last replacement. PyTuple_SetItem() refuses a shared tuple. */
Py_VALUE_COMPAT(_PyTuple_ReplaceTakeValue)
PyAPI_FUNC(void) _PyTuple_ReplaceTakeRef(PyObject *tuple, Py_ssize_t i, PyObject *item);
PyAPI_FUNC(void) _PyTuple_ReplaceTakeValue(PyObject *tuple, Py_ssize_t i, PyValue item);

typedef struct {
    PyObject_HEAD
    Py_ssize_t it_index;
    PyTupleObject *it_seq; /* Set to NULL when iterator is exhausted */
} _PyTupleIterObject;

#define _PyTuple_RESET_HASH_CACHE(op)       \
    do {                                    \
        assert(op != NULL);                 \
        _PyTuple_CAST(op)->ob_hash = -1;    \
    } while (0)

/* Fast, conservative check if a value may participate in a reference cycle. */
static inline bool
_PyTuple_ValueMaybeTracked(PyValue value)
{
    return PyValue_IsObject(value) &&
           _PyType_IS_GC(Py_TYPE(_PyValue_AsKnownObjectBorrowPointer(value)));
}

/* bpo-42536: If reusing a tuple object, reset its hash cache, clear any
   no-counted-refs flag, and re-track with GC (callers may write items after). */
static inline void
_PyTuple_Recycle(PyObject *op)
{
    if (Py_SIZE(op) == 0) {
        return;
    }
    _PyTuple_RESET_HASH_CACHE(op);
    _PyObject_ClearNoCountedRefs(op);
    if (!_PyObject_GC_IS_TRACKED(op)) {
        _PyObject_GC_TRACK(op);
    }
}

/* Variant of _PyTuple_Recycle() for callers that have already written all
   replacement items: skips GC tracking when no item may be tracked. */
static inline void
_PyTuple_RecycleAfterFill(PyObject *op)
{
    _PyTuple_RESET_HASH_CACHE(op);
    _PyObject_ClearNoCountedRefs(op);
    if (!_PyObject_GC_IS_TRACKED(op)) {
        PyTupleObject *tuple = _PyTuple_CAST(op);
        Py_ssize_t n = Py_SIZE(tuple);
        for (Py_ssize_t i = 0; i < n; i++) {
            if (_PyTuple_ValueMaybeTracked(tuple->ob_item[i])) {
                _PyObject_GC_TRACK(op);
                break;
            }
        }
    }
}

/* Below are the official constants from the xxHash specification. Optimizing
   compilers should emit a single "rotate" instruction for the
   _PyTuple_HASH_XXROTATE() expansion. If that doesn't happen for some important
   platform, the macro could be changed to expand to a platform-specific rotate
   spelling instead.
*/
#if SIZEOF_PY_UHASH_T > 4
#define _PyTuple_HASH_XXPRIME_1 ((Py_uhash_t)11400714785074694791ULL)
#define _PyTuple_HASH_XXPRIME_2 ((Py_uhash_t)14029467366897019727ULL)
#define _PyTuple_HASH_XXPRIME_5 ((Py_uhash_t)2870177450012600261ULL)
#define _PyTuple_HASH_XXROTATE(x) ((x << 31) | (x >> 33))  /* Rotate left 31 bits */
#else
#define _PyTuple_HASH_XXPRIME_1 ((Py_uhash_t)2654435761UL)
#define _PyTuple_HASH_XXPRIME_2 ((Py_uhash_t)2246822519UL)
#define _PyTuple_HASH_XXPRIME_5 ((Py_uhash_t)374761393UL)
#define _PyTuple_HASH_XXROTATE(x) ((x << 13) | (x >> 19))  /* Rotate left 13 bits */
#endif
#define _PyTuple_HASH_EMPTY (_PyTuple_HASH_XXPRIME_5 + (_PyTuple_HASH_XXPRIME_5 ^ 3527539UL))

#ifdef __cplusplus
}
#endif
#endif   /* !Py_INTERNAL_TUPLE_H */
