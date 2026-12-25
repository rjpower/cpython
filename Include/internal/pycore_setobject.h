#ifndef Py_INTERNAL_SETOBJECT_H
#define Py_INTERNAL_SETOBJECT_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

// Owns the returned key; no scalar boxing.
PyAPI_FUNC(int) _PySet_NextValue(
    PySetObject *set,
    Py_ssize_t *pos,
    PyValue *key,
    Py_hash_t *hash);

// Borrowed iteration for core code that must not allocate, fail or touch
// reference counts (fault dumps): 1 with a borrowed key view, 0 at the end.
PyAPI_FUNC(int) _PySet_NextBorrowed(PyObject *set, Py_ssize_t *pos, PyValueBorrow *key);

// Export for '_pickle' shared extension
Py_VALUE_COMPAT(_PySet_NextValue)
PyAPI_FUNC(int) _PySet_NextEntryRef(
    PyObject *set,
    Py_ssize_t *pos,
    PyObject **key,
    Py_hash_t *hash);

// Export for '_pickle' shared extension
PyAPI_FUNC(int) _PySet_Update(PyObject *set, PyObject *iterable);

// Export for the gdb plugin's (python-gdb.py) benefit
PyAPI_DATA(PyObject *) _PySet_Dummy;

typedef struct {
    PyObject_HEAD
    PySetObject *si_set; /* Set to NULL when iterator is exhausted */
    Py_ssize_t si_used;
    Py_ssize_t si_pos;
    Py_ssize_t len;
} _PySetIterObject;

// The value forms of PySet_Contains(), PySet_Add() and PySet_Discard(): they
// borrow the key (AddValue takes a count of its own). Internal, like every
// function that takes or returns a PyValueBorrow; each reader macro lets the
// core pass owners and borrows alike.
PyAPI_FUNC(int) PySet_ContainsValue(PyObject *anyset, PyValueBorrow key);
#define PySet_ContainsValue(S, K) (PySet_ContainsValue)(S, PyValue_Borrow(K))
PyAPI_FUNC(int) PySet_AddValue(PyObject *set, PyValueBorrow key);
#define PySet_AddValue(S, K) (PySet_AddValue)(S, PyValue_Borrow(K))
PyAPI_FUNC(int) PySet_DiscardValue(PyObject *set, PyValueBorrow key);
#define PySet_DiscardValue(S, K) (PySet_DiscardValue)(S, PyValue_Borrow(K))
// The same for a caller that holds the set (a local, or a field the core fills
// only with a set): they assert the type instead of testing it.
// _PySet_AddValue() is for a set, not a frozenset.
PyAPI_FUNC(int) _PySet_ContainsValue(PySetObject *so, PyValueBorrow key);
#define _PySet_ContainsValue(S, K) (_PySet_ContainsValue)(S, PyValue_Borrow(K))
// The membership test of the `in` operator: as _PySet_ContainsValue(), and a
// set or frozenset key, which is unhashable, is looked up by its contents.
PyAPI_FUNC(int) _PySet_Contains(PySetObject *so, PyValueBorrow key);
#define _PySet_Contains(S, K) (_PySet_Contains)(S, PyValue_Borrow(K))
PyAPI_FUNC(int) _PySet_AddValue(PySetObject *so, PyValueBorrow key);
#define _PySet_AddValue(S, K) (_PySet_AddValue)(S, PyValue_Borrow(K))
PyAPI_FUNC(int) _PySet_DiscardValue(PySetObject *so, PyValueBorrow key);
#define _PySet_DiscardValue(S, K) (_PySet_DiscardValue)(S, PyValue_Borrow(K))

// Clears the set without acquiring locks. Used by _PyCode_Fini.
extern void _PySet_ClearInternal(PySetObject *so);

Py_VALUE_COMPAT(_PySet_AddValueTakeRef)
PyAPI_FUNC(int) _PySet_AddTakeRef(PySetObject *so, PyObject *key);
PyAPI_FUNC(int) _PySet_AddValueTakeRef(PySetObject *so, PyValue key);

PyObject *
_PySet_Freeze(PyObject *set);

#if SIZEOF_VOID_P > 4 && !defined(Py_GIL_DISABLED)
/* 2-bit ASCII single-character bitmap cache state in PyObject.ob_flags:
 *   UNKNOWN: not yet scanned (initial state and after any mutation)
 *   NONE:    not eligible (empty, >128 items, non-(1-char ASCII) element, or
 *            no free inline storage available)
 *   MASK64:  exact frozenset with all elements 1-char ASCII < 64; 64-bit
 *            bitmap stored in so->finger (unused by frozenset)
 *   MASK128: set or frozenset with table != smalltable and all elements
 *            1-char ASCII < 128; 128-bit bitmap stored in so->smalltable[0]
 */
/* Bit positions match _Py_SET_ASCII_STATE_SHIFT (6) in Include/object.h;
 * evaluated as enum constants so jit_pass_poison.h can poison raw
 * _Py_SET_ASCII_STATE_SHIFT shifts in JIT code regardless of include order. */
enum {
    _Py_SET_ASCII_STATE_UNKNOWN   = (int)((uint16_t)(0u << 6)),
    _Py_SET_ASCII_STATE_NONE      = (int)((uint16_t)(1u << 6)),
    _Py_SET_ASCII_STATE_MASK64    = (int)((uint16_t)(2u << 6)),
    _Py_SET_ASCII_STATE_MASK128   = (int)((uint16_t)(3u << 6)),
    _Py_SET_ASCII_STATE_READY_BIT = (int)((uint16_t)(2u << 6)),
};

static_assert((_Py_SET_ASCII_STATE_UNKNOWN & _Py_SET_ASCII_STATE_READY_BIT) == 0 &&
              (_Py_SET_ASCII_STATE_NONE & _Py_SET_ASCII_STATE_READY_BIT) == 0 &&
              (_Py_SET_ASCII_STATE_MASK64 & _Py_SET_ASCII_STATE_READY_BIT) != 0 &&
              (_Py_SET_ASCII_STATE_MASK128 & _Py_SET_ASCII_STATE_READY_BIT) != 0,
              "_Py_SET_ASCII_STATE_READY_BIT must distinguish MASK64/MASK128");
#endif

/* Canonical linear probe count for set open-addressing fast paths (P1-8).
 * Matches LINEAR_PROBES in Objects/setobject.c (default 9; 0 disables linear
 * probing). */
#ifndef _PySET_LINEAR_PROBES
#  ifdef LINEAR_PROBES
#    define _PySET_LINEAR_PROBES LINEAR_PROBES
#  else
#    define _PySET_LINEAR_PROBES 9
#  endif
#endif

#ifdef __cplusplus
}
#endif
#endif  // !Py_INTERNAL_SETOBJECT_H
