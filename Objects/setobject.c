
/* set object implementation

   Written and maintained by Raymond D. Hettinger <python@rcn.com>
   Derived from Objects/dictobject.c.

   The basic lookup function used by all operations.
   This is based on Algorithm D from Knuth Vol. 3, Sec. 6.4.

   The initial probe index is computed as hash mod the table size.
   Subsequent probe indices are computed as explained in Objects/dictobject.c.

   To improve cache locality, each probe inspects a series of consecutive
   nearby entries before moving on to probes elsewhere in memory.  This leaves
   us with a hybrid of linear probing and randomized probing.  The linear probing
   reduces the cost of hash collisions because consecutive memory accesses
   tend to be much cheaper than scattered probes.  After LINEAR_PROBES steps,
   we then use more of the upper bits from the hash value and apply a simple
   linear congruential random number generator.  This helps break-up long
   chains of collisions.

   All arithmetic on hash should ignore overflow.

   Unlike the dictionary implementation, the lookkey function can return
   NULL if the rich comparison returns an error.

   Use cases for sets differ considerably from dictionaries where looked-up
   keys are more likely to be present.  In contrast, sets are primarily
   about membership testing where the presence of an element is not known in
   advance.  Accordingly, the set implementation needs to optimize for both
   the found and not-found case.
*/

#include "Python.h"
#include "pycore_ceval.h"               // _PyEval_GetBuiltin()
#include "pycore_critical_section.h"    // Py_BEGIN_CRITICAL_SECTION, Py_END_CRITICAL_SECTION
#include "pycore_dict.h"                // _PyDict_Contains_KnownHash()
#include "pycore_freelist.h"            // _Py_FREELIST_POP_UNCOUNTED_GC()
#include "pycore_gc.h"                  // _PyGC_ValueMayBeTracked(), _PyObject_GC_UnTrackIfTracked()
#include "pycore_long_value.h"          // _PyLong_WordHash()
#include "pycore_modsupport.h"          // _PyArg_NoKwnames()
#include "pycore_object.h"              // _PyObject_GC_UNTRACK()
#include "pycore_pyatomic_ft_wrappers.h"  // FT_ATOMIC_LOAD_SSIZE_RELAXED()
#include "pycore_pyerrors.h"            // _PyErr_SetKeyError()
#include "pycore_pyhash.h"              // _Py_HashPointerInline()
#include "pycore_setobject.h"           // _PySet_NextEntry() definition
#include "pycore_tuple.h"         // _PyTuple_PackValues()
#include "pycore_finalizer_queue.h" // _PyFinalizerQueue_DrainPending(), _PyObject_DecRefDraining(), _PyValue_XCloseDraining()
#include "pycore_value_call.h"    // _PyValue_VectorcallThunk()
#include "pycore_value_api.h"     // _PyValue_AsObjectAt()
#include "pycore_value_slots.h"   // _PyValue_THUNK_EXIT()
#include "pycore_weakref.h"             // FT_CLEAR_WEAKREFS()
#include "pycore_value_ops.h"

#include "stringlib/eq.h"               // unicode_eq()
#include <stddef.h>                     // offsetof()
#include "clinic/setobject.c.h"

/*[clinic input]
value_emission
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=eb7b17088bfd7215]*/

/*[clinic input]
class set "PySetObject *" "&PySet_Type"
class frozenset "PySetObject *" "&PyFrozenSet_Type"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=97ad1d3e9f117079]*/

/*[python input]
class setobject_converter(self_converter):
    type = "PySetObject *"
[python start generated code]*/
/*[python end generated code: output=da39a3ee5e6b4b0d input=33a44506d4d57793]*/

/* Object used as dummy key to fill deleted entries */
static PyObject _dummy_struct;

#define dummy _PyValue_SENTINEL(&_dummy_struct)

static inline int
set_key_active(PyValue key)
{
    return !PyValue_IsNull(key) && !_PyValue_IsSameWord(key, dummy);
}

#if SIZEOF_VOID_P > 4 && !defined(Py_GIL_DISABLED)
/* Aliases for the shared 2-bit ASCII bitmap state constants in
 * Include/internal/pycore_setobject.h. */
#define SET_ASCII_UNKNOWN   _Py_SET_ASCII_STATE_UNKNOWN
#define SET_ASCII_NONE      _Py_SET_ASCII_STATE_NONE
#define SET_ASCII_MASK64    _Py_SET_ASCII_STATE_MASK64
#define SET_ASCII_MASK128   _Py_SET_ASCII_STATE_MASK128
#define SET_ASCII_READY_BIT _Py_SET_ASCII_STATE_READY_BIT

static inline void
set_ascii_set_state(PySetObject *so, uint16_t state)
{
    PyObject *op = (PyObject *)so;
    op->ob_flags = (uint16_t)((op->ob_flags & ~_Py_SET_ASCII_STATE_MASK) | state);
}

static inline void
set_ascii_invalidate(PySetObject *so)
{
    ((PyObject *)so)->ob_flags &= (uint16_t)~_Py_SET_ASCII_STATE_MASK;
}

static Py_NO_INLINE _Py_COLD_FUNCTION uint16_t
set_ascii_try_build(PySetObject *so)
{
    /* Cap table size so sparse formerly-large sets (used <= 128, huge mask)
     * do not scan the entire backing table on every add/discard/lookup. */
    if (so->used <= 0 || so->used > 128 || so->mask >= 1024) {
        set_ascii_set_state(so, SET_ASCII_NONE);
        return SET_ASCII_NONE;
    }
    int can_mask128 = (so->table != so->smalltable);
    int can_mask64 = PyFrozenSet_CheckExact(so);
    if (!can_mask128 && !can_mask64) {
        set_ascii_set_state(so, SET_ASCII_NONE);
        return SET_ASCII_NONE;
    }
    uint64_t mask[2] = {0, 0};
    setentry *entry = so->table;
    setentry *limit = entry + so->mask;
    for (; entry <= limit; entry++) {
        PyValue key = entry->key;
        if (!set_key_active(key)) {
            continue;
        }
        if (!PyValue_IsPointerSpace(key)) {
            set_ascii_set_state(so, SET_ASCII_NONE);
            return SET_ASCII_NONE;
        }
        PyObject *o = PyValue_AsKnownObjectBorrow(PyValue_Borrow(key));
        if (!PyUnicode_CheckExact(o) ||
            PyUnicode_GET_LENGTH(o) != 1 ||
            !PyUnicode_IS_COMPACT_ASCII(o))
        {
            set_ascii_set_state(so, SET_ASCII_NONE);
            return SET_ASCII_NONE;
        }
        unsigned int c = PyUnicode_1BYTE_DATA(o)[0];
        assert(c < 128);
        mask[c >> 6] |= (uint64_t)1u << (c & 63);
    }
    if (can_mask128) {
        static_assert(sizeof(so->smalltable) >= sizeof(mask),
                      "smalltable must fit 128-bit ASCII bitmap");
        memcpy(&so->smalltable[0], mask, sizeof(mask));
        set_ascii_set_state(so, SET_ASCII_MASK128);
        return SET_ASCII_MASK128;
    }
    if (can_mask64 && mask[1] == 0) {
        so->finger = (Py_ssize_t)mask[0];
        set_ascii_set_state(so, SET_ASCII_MASK64);
        return SET_ASCII_MASK64;
    }
    set_ascii_set_state(so, SET_ASCII_NONE);
    return SET_ASCII_NONE;
}

static inline int
set_contains_ascii_lookup(PySetObject *so, PyObject *ko, uint16_t state)
{
    if (PyUnicode_GET_LENGTH(ko) != 1 || !PyUnicode_IS_COMPACT_ASCII(ko)) {
        return 0;
    }
    unsigned int ch = PyUnicode_1BYTE_DATA(ko)[0];
    if (!Py_UNLIKELY(state != SET_ASCII_MASK128)) {
        /* Branchless indexed load of the low/high 64-bit word directly from
         * so->smalltable[0] (avoiding both 128-bit stack spill and a
         * data-dependent branch on ch < 64 in mixed-ASCII parsers). */
        assert(ch < 128);
        uint64_t word;
        memcpy(&word,
               (const char *)&so->smalltable[0] + ((size_t)(ch >> 6) << 3),
               sizeof(word));
        return (int)((word >> (ch & 63)) & 1u);
    }
    assert(state == SET_ASCII_MASK64);
    if (ch >= 64) {
        return 0;
    }
    return (int)(((uint64_t)so->finger >> ch) & 1u);
}

/* Leaf fast path: checks an already-built ASCII bitmap without any calls or
 * stack frame. Returns 0/1 on hit, -1 to fall through to the slow path. */
static inline int
set_contains_ascii_hit(PySetObject *so, PyValueBorrow key)
{
    uint16_t state = ((PyObject *)so)->ob_flags & _Py_SET_ASCII_STATE_MASK;
    if (!Py_UNLIKELY((state & SET_ASCII_READY_BIT) == 0)) {
        if (!PyValue_IsPointerSpace(key)) {
            return -1;
        }
        PyObject *ko = _PyValue_AsKnownObjectBorrowPointer(key);
        if (!PyUnicode_CheckExact(ko)) {
            return -1;
        }
        return set_contains_ascii_lookup(so, ko, state);
    }
    return -1;
}

/* Slow-path lazy build: builds the ASCII bitmap once on the first exact-str
 * lookup of an UNKNOWN set. */
static inline int
set_contains_ascii_try_build_and_hit(PySetObject *so, PyValueBorrow key)
{
    uint16_t state = ((PyObject *)so)->ob_flags & _Py_SET_ASCII_STATE_MASK;
    if (Py_UNLIKELY(state == SET_ASCII_UNKNOWN)) {
        if (!PyValue_IsPointerSpace(key)) {
            return -1;
        }
        PyObject *ko = _PyValue_AsKnownObjectBorrowPointer(key);
        if (!PyUnicode_CheckExact(ko)) {
            return -1;
        }
        state = set_ascii_try_build(so);
        if (state & SET_ASCII_READY_BIT) {
            return set_contains_ascii_lookup(so, ko, state);
        }
    }
    return -1;
}
#else
static inline void
set_ascii_invalidate(PySetObject *Py_UNUSED(so))
{
}

static inline int
set_contains_ascii_hit(PySetObject *Py_UNUSED(so), PyValueBorrow Py_UNUSED(key))
{
    return -1;
}

static inline int
set_contains_ascii_try_build_and_hit(PySetObject *Py_UNUSED(so),
                                     PyValueBorrow Py_UNUSED(key))
{
    return -1;
}
#endif

static inline int
(set_unicode_eq)(PyValueBorrow left, PyValueBorrow right)
{
    if (!PyValue_IsObject(left) || !PyValue_IsObject(right)) {
        return 0;
    }
    PyObject *a = PyValue_AsKnownObjectBorrow(left);
    PyObject *b = PyValue_AsKnownObjectBorrow(right);
    return PyUnicode_CheckExact(a) && PyUnicode_CheckExact(b) && unicode_eq(a, b);
}

#define set_unicode_eq(L, R) \
    (set_unicode_eq)(PyValue_Borrow(L), PyValue_Borrow(R))

#define SET_LOOKKEY_FOUND 1
#define SET_LOOKKEY_NO_MATCH 0
#define SET_LOOKKEY_ERROR (-1)
#define SET_LOOKKEY_CHANGED (-2)
#define SET_LOOKKEY_EMPTY (-3)

typedef int (*compare_func)(PySetObject *so, setentry *table, setentry *ep,
                            PyValueBorrow key, Py_hash_t hash);

#ifdef Py_GIL_DISABLED

#define SET_IS_SHARED(so) _PyObject_GC_IS_SHARED(so)
#define SET_MARK_SHARED(so) _PyObject_GC_SET_SHARED(so)

static void
ensure_shared_on_read(PySetObject *so)
{
    if (!_Py_IsOwnedByCurrentThread((PyObject *)so) && !SET_IS_SHARED(so)) {
        // The first time we access a set from a non-owning thread we mark it
        // as shared. This ensures that a concurrent resize operation will
        // delay freeing the old entries using QSBR, which is necessary
        // to safely allow concurrent reads without locking...
        Py_BEGIN_CRITICAL_SECTION(so);
        if (!SET_IS_SHARED(so)) {
            SET_MARK_SHARED(so);
        }
        Py_END_CRITICAL_SECTION();
    }
}

static inline Py_ALWAYS_INLINE int
set_compare_threadsafe(PySetObject *so, setentry *table, setentry *ep,
                       PyObject *key, Py_hash_t hash)
{
    PyObject *startkey = FT_ATOMIC_LOAD_PTR_ACQUIRE(ep->key);
    if (startkey == NULL) {
        return SET_LOOKKEY_EMPTY;
    }
    if (startkey == key) {
        return SET_LOOKKEY_FOUND;
    }
    Py_ssize_t ep_hash = FT_ATOMIC_LOAD_SSIZE_ACQUIRE(ep->hash);
    if (ep_hash == hash) {
        if (!_Py_TryIncrefCompare(&ep->key, startkey)) {
            return SET_LOOKKEY_CHANGED;
        }
        int cmp = PyObject_RichCompareBool(startkey, key, Py_EQ);
        Py_DECREF(startkey);
        if (cmp < 0) {
            return SET_LOOKKEY_ERROR;
        }
        if (table == FT_ATOMIC_LOAD_PTR_ACQUIRE(so->table) &&
            startkey == FT_ATOMIC_LOAD_PTR_ACQUIRE(ep->key)) {
            assert(cmp == SET_LOOKKEY_FOUND || cmp == SET_LOOKKEY_NO_MATCH);
            return cmp;
        }
        else {
            /* The set was mutated, restart */
            return SET_LOOKKEY_CHANGED;
        }
    }
    return SET_LOOKKEY_NO_MATCH;
}

#else

#define SET_IS_SHARED(so) 0
#define SET_MARK_SHARED(so)

#endif

static inline Py_ALWAYS_INLINE int
set_compare_entry_lock_held(PySetObject *so, setentry *table, setentry *entry,
                            PyValueBorrow key, Py_hash_t hash)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(so);
    if (entry->hash == 0 && PyValue_IsNull(entry->key))
        return SET_LOOKKEY_EMPTY;
    if (entry->hash == hash) {
        PyValueBorrow startkey = PyValue_Borrow(entry->key);
        assert(!_PyValue_IsSameWord(startkey, dummy));
        if (PyValue_Is(startkey, key)) {
            return SET_LOOKKEY_FOUND;
        }
        if (set_unicode_eq(startkey, key)) {
            return SET_LOOKKEY_FOUND;
        }
        table = so->table;
        PyValue owned_key = PyValue_DUP(startkey);
        int cmp = _PyValue_RichCompareBool(owned_key, key, Py_EQ);
        /* Compare the location while our snapshot still owns its object.
           If it is unchanged, the table retains an owner through CLOSE. */
        int changed = table != so->table || !_PyValue_IsSameWord(entry->key, owned_key);
        PyValue_XCLOSE(owned_key);
        if (cmp < 0)
            return SET_LOOKKEY_ERROR;
        if (changed)
            return SET_LOOKKEY_CHANGED;
        if (cmp > 0)
            return SET_LOOKKEY_FOUND;
    }
    return SET_LOOKKEY_NO_MATCH;
}

// This is similar to set_compare_entry_lock_held() but we don't need to
// incref startkey before comparing and we don't need to check if the set has
// changed.  This also omits the PyUnicode_CheckExact() special case since it
// doesn't help much for frozensets.
static inline Py_ALWAYS_INLINE int
set_compare_frozenset(PySetObject *so, setentry *table, setentry *ep,
                                 PyValueBorrow key, Py_hash_t hash)
{
    assert(PyFrozenSet_Check(so));
    PyValueBorrow startkey = PyValue_Borrow(ep->key);
    if (PyValue_IsNull(startkey)) {
        return SET_LOOKKEY_EMPTY;
    }
    if (PyValue_Is(startkey, key)) {
        return SET_LOOKKEY_FOUND;
    }
    Py_ssize_t ep_hash = ep->hash;
    if (ep_hash == hash) {
        int cmp = _PyValue_RichCompareBool(startkey, key, Py_EQ);
        if (cmp < 0) {
            return SET_LOOKKEY_ERROR;
        }
        assert(cmp == SET_LOOKKEY_FOUND || cmp == SET_LOOKKEY_NO_MATCH);
        return cmp;
    }
    return SET_LOOKKEY_NO_MATCH;
}

static void
set_zero_table(setentry *table, size_t size)
{
#ifdef Py_GIL_DISABLED
    for (size_t i = 0; i < size; i++) {
        setentry *entry = &table[i];
        FT_ATOMIC_STORE_SSIZE_RELAXED(entry->hash, 0);
        FT_ATOMIC_STORE_PTR_RELEASE(entry->key, NULL);
    }
#else
    for (size_t i = 0; i < size; i++) {
        table[i].key = PyValue_NULL;
        table[i].hash = 0;
    }
#endif
}

/* ======================================================================== */
/* ======= Begin logic for probing the hash table ========================= */

/* Set this to zero to turn-off linear probing */
#ifndef LINEAR_PROBES
#define LINEAR_PROBES _PySET_LINEAR_PROBES
#endif
static_assert(LINEAR_PROBES == _PySET_LINEAR_PROBES,
              "LINEAR_PROBES must match _PySET_LINEAR_PROBES in pycore_setobject.h");

/* This must be >= 1 */
#define PERTURB_SHIFT 5

static int
(set_do_lookup)(PySetObject *so, setentry *table, size_t mask,
                PyValueBorrow key, Py_hash_t hash, setentry **epp,
                compare_func compare_entry)
{
    setentry *entry;
    size_t perturb = hash;
    size_t i = _PyHash_MixIndex(hash) & mask; /* Unsigned for defined overflow behavior */
    int probes;
    int status;

    while (1) {
        entry = &table[i];
        probes = (i + LINEAR_PROBES <= mask) ? LINEAR_PROBES: 0;
        do {
            status = compare_entry(so, table, entry, key, hash);
            if (status != SET_LOOKKEY_NO_MATCH) {
                if (status == SET_LOOKKEY_EMPTY) {
                    return SET_LOOKKEY_NO_MATCH;
                }
                *epp = entry;
                return status;
            }
            entry++;
        } while (probes--);
        perturb >>= PERTURB_SHIFT;
        i = (i * 5 + 1 + perturb) & mask;
    }
    Py_UNREACHABLE();
}

#define set_do_lookup(S, T, M, K, H, E, C) \
    (set_do_lookup)(S, T, M, PyValue_Borrow(K), H, E, C)

static inline void
set_maintain_tracking(PySetObject *so, PyValueBorrow key)
{
#ifdef _Py_NO_GC_HEAD
    if (Py_UNLIKELY(!_PyObject_GC_IS_TRACKED(so) &&
                    (PySet_CheckExact(so) || PyFrozenSet_CheckExact(so))))
    {
        if (_PyGC_ValueMayBeTracked(key)) {
            _PyObject_GC_TrackAndCount((PyObject *)so);
        }
    }
#else
    (void)so;
    (void)key;
#endif
}

static inline void
set_finish_tracking(PyObject *op)
{
#ifdef _Py_NO_GC_HEAD
    if (_PyObject_GC_IS_TRACKED(op)) {
        return;
    }
    if (!PySet_CheckExact(op) && !PyFrozenSet_CheckExact(op)) {
        _PyObject_GC_TRACK(op);
        return;
    }
    PySetObject *so = (PySetObject *)op;
    if (so->used == 0) {
        return;
    }
    setentry *entry = so->table;
    setentry *limit = entry + so->mask;
    for (; entry <= limit; entry++) {
        PyValue key = entry->key;
        if (set_key_active(key) &&
            _PyGC_ValueMayBeTracked(PyValue_Borrow(key)))
        {
            _PyObject_GC_TrackAndCount(op);
            return;
        }
    }
#else
    if (!_PyObject_GC_IS_TRACKED(op)) {
        _PyObject_GC_TRACK(op);
    }
#endif
}

static Py_NO_INLINE int set_table_resize(PySetObject *, Py_ssize_t);

/* Rare hash-collision rich comparison for set_add_entry_takeref().
 * Returns 1 if equal, 0 if not equal and table unchanged, 2 if table changed
 * (caller must restart), or -1 on error. */
static Py_NO_INLINE int
set_add_entry_compare_slow(PySetObject *so, setentry *entry,
                           PyValueBorrow startkey, PyValueBorrow key)
{
    setentry *table = so->table;
    PyValue owned_key = PyValue_DUP(startkey);
    int cmp = _PyValue_RichCompareBool(owned_key, key, Py_EQ);
    int changed = table != so->table ||
                  !_PyValue_IsSameWord(entry->key, owned_key);
    PyValue_XCLOSE(owned_key);
    if (cmp > 0) {
        return 1;
    }
    if (cmp < 0) {
        return -1;
    }
    return changed ? 2 : 0;
}

static int
set_add_entry_takeref_ex(PySetObject *so, PyValue key, Py_hash_t hash,
                         bool close_on_error, bool track)
{
    setentry *freeslot;
    setentry *entry;
    size_t perturb;
    size_t mask;
    size_t i;                       /* Unsigned for defined overflow behavior */
    int probes;

    _PyValue_CheckHome(key);

  restart:

    mask = so->mask;
    i = _PyHash_MixIndex(hash) & mask;
    freeslot = NULL;
    perturb = hash;

    while (1) {
        entry = &so->table[i];
        probes = (i + LINEAR_PROBES <= mask) ? LINEAR_PROBES: 0;
        do {
            if (PyValue_IsNull(entry->key))
                goto found_unused_or_dummy;
            if (entry->hash == hash) {
                PyValueBorrow startkey = PyValue_Borrow(entry->key);
                assert(!_PyValue_IsSameWord(startkey, dummy));
                if (PyValue_Is(startkey, key))
                    goto found_active;
                if (set_unicode_eq(startkey, key))
                    goto found_active;
                int cmp = set_add_entry_compare_slow(so, entry, startkey,
                                                     PyValue_Borrow(key));
                if (cmp == 1)
                    goto found_active;
                if (cmp < 0)
                    goto comparison_error;
                if (cmp == 2)
                    goto restart;
                mask = so->mask;
            }
            else if (entry->hash == -1) {
                assert(_PyValue_IsSameWord(entry->key, dummy));
                freeslot = entry;
            }
            entry++;
        } while (probes--);
        perturb >>= PERTURB_SHIFT;
        i = (i * 5 + 1 + perturb) & mask;
    }

  found_unused_or_dummy:
    if (freeslot == NULL)
        goto found_unused;
    if (freeslot->hash != -1) {
        goto restart;
    }
    if (track) {
        set_maintain_tracking(so, PyValue_Borrow(key));
    }
    FT_ATOMIC_STORE_SSIZE_RELAXED(so->used, so->used + 1);
    FT_ATOMIC_STORE_SSIZE_RELAXED(freeslot->hash, hash);
    FT_ATOMIC_STORE_PTR_RELEASE(freeslot->key, key);
    set_ascii_invalidate(so);
    return 1;

  found_unused:
    if (track) {
        set_maintain_tracking(so, PyValue_Borrow(key));
    }
    so->fill++;
    FT_ATOMIC_STORE_SSIZE_RELAXED(so->used, so->used + 1);
    FT_ATOMIC_STORE_SSIZE_RELAXED(entry->hash, hash);
    FT_ATOMIC_STORE_PTR_RELEASE(entry->key, key);
    set_ascii_invalidate(so);
    if ((size_t)so->fill*5 < mask*3)
        return 1;
    Py_ssize_t minused = (mask <= PySet_MINSIZE * 2 - 1)
        ? so->used * 2
        : (so->used > 50000 ? so->used * 2 : so->used * 4);
    if (set_table_resize(so, minused) < 0) {
        /* entry->key already owns key in so->table; signal consumed-on-error
         * (-2) to close_on_error==false callers so they do not double-close. */
        return close_on_error ? -1 : -2;
    }
    return 1;

  found_active:
    PyValue_XCLOSE(key);
    return 0;

  comparison_error:
    if (close_on_error) {
        PyValue_XCLOSE(key);
    }
    return -1;
}

static int
set_add_entry_takeref(PySetObject *so, PyValue key, Py_hash_t hash)
{
    return set_add_entry_takeref_ex(so, key, hash, true, true) < 0 ? -1 : 0;
}

static int
(set_add_entry_ex)(PySetObject *so, PyValueBorrow key, Py_hash_t hash,
                   bool track)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(so);

    return set_add_entry_takeref_ex(so, PyValue_DUP(key), hash,
                                    true, track) < 0 ? -1 : 0;
}
#define set_add_entry_ex(S, K, H, T) \
    (set_add_entry_ex)(S, PyValue_Borrow(K), H, T)

static int
(set_add_entry)(PySetObject *so, PyValueBorrow key, Py_hash_t hash)
{
    return (set_add_entry_ex)(so, key, hash, true);
}
#define set_add_entry(S, K, H) (set_add_entry)(S, PyValue_Borrow(K), H)

static void
(set_unhashable_type)(PyValueBorrow key)
{
    PyObject *exc = PyErr_GetRaisedException();
    assert(exc != NULL);
    if (!Py_IS_TYPE(exc, (PyTypeObject*)PyExc_TypeError)) {
        PyErr_SetRaisedException(exc);
        return;
    }

    PyErr_Format(PyExc_TypeError,
                 "cannot use '%vT' as a set element (%S)",
                 key, exc);
    Py_XDECREF(exc);
}
#define set_unhashable_type(K) (set_unhashable_type)(PyValue_Borrow(K))

static int
set_add_value_takeref_on_success_ex(PySetObject *so, PyValue key, bool track)
{
    Py_hash_t hash;
    if (PyValue_IsInlineInt(key)) {
        hash = _PyLong_WordHash(PyValue_InlineInt64(key));
    }
    else if (PyValue_IsPointerSpace(key)
             && PyUnicode_CheckExact(_PyValue_AsKnownObjectBorrowPointer(key)))
    {
        PyObject *ko = _PyValue_AsKnownObjectBorrowPointer(key);
        hash = PyUnstable_Unicode_GET_CACHED_HASH(ko);
        if (Py_UNLIKELY(hash == -1)) {
            hash = PyUnicode_Type.tp_hash(ko);
        }
    }
    else {
        hash = _PyValue_Hash(key);
        if (hash == -1) {
            set_unhashable_type(key);
            return -1;
        }
    }
    return set_add_entry_takeref_ex(so, key, hash, false, track);
}

/* Return 1 if key was newly inserted, 0 if an equal key was already present,
 * or -1 on error. Always consumes key. */
static inline int
set_add_value_takeref_status(PySetObject *so, PyValue key)
{
    int rc = set_add_value_takeref_on_success_ex(so, key, true);
    if (rc < 0) {
        if (rc == -1) {
            PyValue_XCLOSE(key);
        }
        return -1;
    }
    return rc;
}

int
_PySet_AddValueTakeRef(PySetObject *so, PyValue key)
{
    return set_add_value_takeref_status(so, key) < 0 ? -1 : 0;
}

int
_PySet_AddTakeRef(PySetObject *so, PyObject *key)
{
    return _PySet_AddValueTakeRef(so, PyValue_PrepareOwned(key));
}

/*
Internal routine used by set_table_resize() to insert an item which is
known to be absent from the set.  Besides the performance benefit,
there is also safety benefit since using set_add_entry() risks making
a callback in the middle of a set_table_resize(), see issue 1456209.
The caller is responsible for updating the key's reference count and
the setobject's fill and used fields.
*/
static void
set_insert_clean(setentry *table, size_t mask, PyValue key, Py_hash_t hash)
{
    setentry *entry;
    size_t perturb = hash;
    size_t i = _PyHash_MixIndex(hash) & mask;
    size_t j;

    while (1) {
        entry = &table[i];
        if (PyValue_IsNull(entry->key))
            goto found_null;
        if (i + LINEAR_PROBES <= mask) {
            for (j = 0; j < LINEAR_PROBES; j++) {
                entry++;
                if (PyValue_IsNull(entry->key))
                    goto found_null;
            }
        }
        perturb >>= PERTURB_SHIFT;
        i = (i * 5 + 1 + perturb) & mask;
    }
  found_null:
    FT_ATOMIC_STORE_SSIZE_RELAXED(entry->hash, hash);
    FT_ATOMIC_STORE_PTR_RELEASE(entry->key, key);
}

/* ======== End logic for probing the hash table ========================== */
/* ======================================================================== */

static int
(set_lookkey)(PySetObject *so, PyValueBorrow key, Py_hash_t hash,
              setentry **epp)
{
    int status;
    if (PyFrozenSet_CheckExact(so)) {
        status = set_do_lookup(so, so->table, so->mask, key, hash, epp,
                               set_compare_frozenset);
    }
    else {
        Py_BEGIN_CRITICAL_SECTION(so);
        do {
            status = set_do_lookup(so, so->table, so->mask, key, hash, epp,
                                   set_compare_entry_lock_held);
        } while (status == SET_LOOKKEY_CHANGED);
        Py_END_CRITICAL_SECTION();
    }
    assert(status == SET_LOOKKEY_FOUND ||
           status == SET_LOOKKEY_NO_MATCH ||
           status == SET_LOOKKEY_ERROR);
    return status;
}
#define set_lookkey(S, K, H, E) (set_lookkey)(S, PyValue_Borrow(K), H, E)

#ifdef Py_GIL_DISABLED
static int
set_lookkey_threadsafe(PySetObject *so, PyObject *key, Py_hash_t hash)
{
    int status;
    setentry *entry;
    if (PyFrozenSet_CheckExact(so)) {
        status = set_do_lookup(so, so->table, so->mask, key, hash, &entry,
                               set_compare_frozenset);
        assert(status == SET_LOOKKEY_FOUND ||
               status == SET_LOOKKEY_NO_MATCH ||
               status == SET_LOOKKEY_ERROR);
        return status;
    }
    ensure_shared_on_read(so);
    setentry *table = FT_ATOMIC_LOAD_PTR_ACQUIRE(so->table);
    size_t mask = FT_ATOMIC_LOAD_SSIZE_ACQUIRE(so->mask);
    if (table == NULL || table != FT_ATOMIC_LOAD_PTR_ACQUIRE(so->table)) {
        return set_lookkey(so, key, hash, &entry);
    }
    status = set_do_lookup(so, table, mask, key, hash, &entry,
                           set_compare_threadsafe);
    if (status == SET_LOOKKEY_CHANGED) {
        return set_lookkey(so, key, hash, &entry);
    }
    assert(status == SET_LOOKKEY_FOUND ||
           status == SET_LOOKKEY_NO_MATCH ||
           status == SET_LOOKKEY_ERROR);
    return status;
}
#endif

#define SET_FREELIST_TABLE_SIZE (PySet_MINSIZE * 2)

static void free_entries(setentry *entries, size_t size, bool use_qsbr)
{
#ifdef Py_GIL_DISABLED
    if (use_qsbr) {
        _PyMem_FreeDelayed(entries, size * sizeof(setentry));
        return;
    }
#endif
    PyMem_Free(entries);
}

/*
Restructure the table by allocating a new table and reinserting all
keys again.  When entries have been deleted, the new table may
actually be smaller than the old one.
*/
static Py_NO_INLINE int
set_table_resize(PySetObject *so, Py_ssize_t minused)
{
    setentry *oldtable, *newtable, *entry;
    Py_ssize_t oldmask = so->mask;
    Py_ssize_t oldsize = (size_t)oldmask + 1;
    size_t newmask;
    int is_oldtable_malloced;
    setentry small_copy[PySet_MINSIZE];

    assert(minused >= 0);

    /* Find the smallest table size > minused. */
    /* XXX speed-up with intrinsics */
    size_t newsize = PySet_MINSIZE;
    while (newsize <= (size_t)minused) {
        newsize <<= 1; // The largest possible value is PY_SSIZE_T_MAX + 1.
    }

    /* Get space for a new table. */
    oldtable = so->table;
    assert(oldtable != NULL);
    is_oldtable_malloced = oldtable != so->smalltable;

    if (newsize == PySet_MINSIZE) {
        /* A large table is shrinking, or we can't get any smaller. */
        newtable = so->smalltable;
        if (newtable == oldtable) {
            if (so->fill == so->used) {
                /* No dummies, so no point doing anything. */
                return 0;
            }
            /* We're not going to resize it, but rebuild the
               table anyway to purge old dummy entries.
               Subtle:  This is *necessary* if fill==size,
               as set_lookkey needs at least one virgin slot to
               terminate failing searches.  If fill < size, it's
               merely desirable, as dummies slow searches. */
            assert(so->fill > so->used);
            memcpy(small_copy, oldtable, sizeof(small_copy));
            oldtable = small_copy;
        }
    }
    else {
        // A zero-filled table is empty: every key is PyValue_NULL, hash 0.
        if (newsize == SET_FREELIST_TABLE_SIZE) {
            newtable = _Py_FREELIST_POP_MEM(settables);
            if (newtable != NULL) {
                /* Tables pushed to settables are already zero-filled except
                 * for the freelist link stored in newtable[0].key. */
                newtable[0].key = PyValue_NULL;
                assert(newtable[0].hash == 0);
            }
            else {
                newtable = PyMem_Calloc(newsize, sizeof(setentry));
            }
        }
        else {
            newtable = PyMem_Calloc(newsize, sizeof(setentry));
        }
        if (newtable == NULL) {
            PyErr_NoMemory();
            return -1;
        }
    }

    /* Make the set empty, using the new table. */
    assert(newtable != oldtable);
    set_ascii_invalidate(so);
    if (newtable == so->smalltable) {
        set_zero_table(newtable, newsize);
    }
    FT_ATOMIC_STORE_PTR_RELEASE(so->table, NULL);
    FT_ATOMIC_STORE_SSIZE_RELEASE(so->mask, newsize - 1);

    /* Copy the data over; this is refcount-neutral for active entries;
       dummy entries aren't copied over, of course */
    newmask = (size_t)so->mask;
    if (so->fill == so->used) {
        for (entry = oldtable; entry <= oldtable + oldmask; entry++) {
            if (!PyValue_IsNull(entry->key)) {
                set_insert_clean(newtable, newmask, entry->key, entry->hash);
            }
        }
    } else {
        so->fill = so->used;
        for (entry = oldtable; entry <= oldtable + oldmask; entry++) {
            if (set_key_active(entry->key)) {
                set_insert_clean(newtable, newmask, entry->key, entry->hash);
            }
        }
    }

    FT_ATOMIC_STORE_PTR_RELEASE(so->table, newtable);

    if (is_oldtable_malloced)
        free_entries(oldtable, oldsize, SET_IS_SHARED(so));
    return 0;
}

static int
(set_contains_entry)(PySetObject *so, PyValueBorrow key, Py_hash_t hash)
{
#ifdef Py_GIL_DISABLED
    return set_lookkey_threadsafe(so, key, hash);
#else
    setentry *entry; // unused
    return set_lookkey(so, key, hash, &entry);
#endif
}

#define set_contains_entry(S, K, H) \
    (set_contains_entry)(S, PyValue_Borrow(K), H)

#define DISCARD_NOTFOUND 0
#define DISCARD_FOUND 1

static int
(set_discard_entry)(PySetObject *so, PyValueBorrow key, Py_hash_t hash)
{
    setentry *entry;
    PyValue old_key;
    int status = set_lookkey(so, key, hash, &entry);
    if (status < 0) {
        return -1;
    }
    if (status == SET_LOOKKEY_NO_MATCH) {
        return DISCARD_NOTFOUND;
    }
    assert(status == SET_LOOKKEY_FOUND);
    old_key = entry->key;
    FT_ATOMIC_STORE_SSIZE_RELAXED(entry->hash, -1);
    FT_ATOMIC_STORE_SSIZE_RELAXED(so->used, so->used - 1);
    FT_ATOMIC_STORE_PTR_RELEASE(entry->key, dummy);
    set_ascii_invalidate(so);
    _PyValue_XCloseDraining(old_key);
    return DISCARD_FOUND;
}
#define set_discard_entry(S, K, H) \
    (set_discard_entry)(S, PyValue_Borrow(K), H)

static int
(set_contains_value)(PySetObject *so, PyValueBorrow key)
{
    int ascii_rv = set_contains_ascii_hit(so, key);
    if (ascii_rv >= 0) {
        return ascii_rv;
    }
    ascii_rv = set_contains_ascii_try_build_and_hit(so, key);
    if (ascii_rv >= 0) {
        return ascii_rv;
    }
    /* The caller owns key for the whole call, as upstream. An exact str
       with its hash cached, the common key, needs no dispatch. */
    Py_hash_t hash = -1;
    if (PyValue_IsPointerSpace(key)
        && PyUnicode_CheckExact(PyValue_AsKnownObjectBorrow(key)))
    {
        hash = PyUnstable_Unicode_GET_CACHED_HASH(
            PyValue_AsKnownObjectBorrow(key));
    }
    if (hash == -1) {
        hash = _PyValue_Hash(key);
    }
    if (hash == -1) {
        set_unhashable_type(key);
        return -1;
    }
    return set_contains_entry(so, key, hash);
}
#define set_contains_value(S, K) (set_contains_value)(S, PyValue_Borrow(K))

static int
(set_discard_value)(PySetObject *so, PyValueBorrow key)
{
    /* The caller owns key for the whole call, as upstream. */
    Py_hash_t hash;
    if (PyValue_IsInlineInt(key)) {
        hash = _PyLong_WordHash(PyValue_InlineInt64(key));
    }
    else {
        hash = _PyValue_Hash(key);
        if (hash == -1) {
            set_unhashable_type(key);
            return -1;
        }
    }
    return set_discard_entry(so, key, hash);
}
#define set_discard_value(S, K) (set_discard_value)(S, PyValue_Borrow(K))

static int
set_contains_key(PySetObject *so, PyObject *key)
{
    return set_contains_value(so, PyValue_FromObjectBorrow(key));
}

static int
set_discard_key(PySetObject *so, PyObject *key)
{
    return set_discard_value(so, PyValue_FromObjectBorrow(key));
}

static void
set_empty_to_minsize(PySetObject *so)
{
    set_ascii_invalidate(so);
    FT_ATOMIC_STORE_PTR_RELEASE(so->table, NULL);
    set_zero_table(so->smalltable, PySet_MINSIZE);
    so->fill = 0;
    FT_ATOMIC_STORE_SSIZE_RELAXED(so->used, 0);
    FT_ATOMIC_STORE_SSIZE_RELEASE(so->mask, PySet_MINSIZE - 1);
    FT_ATOMIC_STORE_SSIZE_RELAXED(so->hash, -1);
    FT_ATOMIC_STORE_PTR_RELEASE(so->table, so->smalltable);
}

static int
set_clear_internal_ex(PyObject *self, bool drain)
{
    PySetObject *so = _PySet_CAST(self);
    setentry *entry;
    setentry *table = so->table;
    Py_ssize_t fill = so->fill;
    Py_ssize_t used = so->used;
    Py_ssize_t oldsize = (size_t)so->mask + 1;
    int table_is_malloced = table != so->smalltable;
    setentry small_copy[PySet_MINSIZE];

    assert (PyAnySet_Check(so));
    assert(table != NULL);

    /* This is delicate.  During the process of clearing the set,
     * decrefs can cause the set to mutate.  To avoid fatal confusion
     * (voice of experience), we have to make the set empty before
     * clearing the slots, and never refer to anything via so->ref while
     * clearing.
     */
    if (table_is_malloced)
        set_empty_to_minsize(so);

    else if (fill > 0) {
        /* It's a small table with something that needs to be cleared.
         * Afraid the only safe way is to copy the set entries into
         * another small table first.
         */
        memcpy(small_copy, table, sizeof(small_copy));
        table = small_copy;
        set_empty_to_minsize(so);
    }
    /* else it's a small table that's already empty */

    /* Now we can finally clear things.  If C had refcounts, we could
     * assert that the refcount on table is 1 now, i.e. that this function
     * has unique access to it, so decref side-effects can't alter it.
     */
    for (entry = table; used > 0; entry++) {
        if (set_key_active(entry->key)) {
            used--;
            if (drain) {
                _PyValue_XCloseDraining(entry->key);
            }
            else {
                PyValue_CLOSE(entry->key);
            }
        }
    }

    if (table_is_malloced)
        free_entries(table, oldsize, SET_IS_SHARED(so));
    return 0;
}

static int
set_clear_internal(PyObject *self)
{
    return set_clear_internal_ex(self, false);
}

/*
 * Iterate over a set table.  Use like so:
 *
 *     Py_ssize_t pos;
 *     setentry *entry;
 *     pos = 0;   # important!  pos should not otherwise be changed by you
 *     while (set_next(yourset, &pos, &entry)) {
 *              Refer to borrowed reference in entry->key.
 *     }
 *
 * CAUTION:  In general, it isn't safe to use set_next in a loop that
 * mutates the table.
 */
static int
set_next(PySetObject *so, Py_ssize_t *pos_ptr, setentry **entry_ptr)
{
    Py_ssize_t i;
    Py_ssize_t mask;
    setentry *entry;

    assert (PyAnySet_Check(so));
    i = *pos_ptr;
    assert(i >= 0);
    mask = so->mask;
    entry = &so->table[i];
    while (i <= mask && !set_key_active(entry->key)) {
        i++;
        entry++;
    }
    *pos_ptr = i+1;
    if (i > mask)
        return 0;
    assert(entry != NULL);
    *entry_ptr = entry;
    return 1;
}

static void
set_dealloc(PyObject *self)
{
    PySetObject *so = _PySet_CAST(self);
    setentry *entry;
    Py_ssize_t used = so->used;
    Py_ssize_t oldsize = (size_t)so->mask + 1;
    bool table_zeroed = false;

    /* bpo-31095: UnTrack is needed before calling any callbacks */
    _PyObject_GC_UnTrackIfTracked(so);
    FT_CLEAR_WEAKREFS(self, so->weakreflist);

    if (used > 0) {
        if (so->fill == used) {
            for (entry = so->table; used > 0; entry++) {
                PyValue key = entry->key;
                if (!PyValue_IsNull(key)) {
                    entry->key = PyValue_NULL;
                    entry->hash = 0;
                    used--;
                    PyValue_CLOSE(key);
                }
            }
            table_zeroed = true;
        }
        else {
            for (entry = so->table; used > 0; entry++) {
                if (set_key_active(entry->key)) {
                    used--;
                    PyValue_CLOSE(entry->key);
                }
            }
        }
    }
    else if (so->fill == 0) {
        table_zeroed = true;
    }
    if (so->table != so->smalltable) {
        if (table_zeroed && !SET_IS_SHARED(so) &&
            (size_t)oldsize == SET_FREELIST_TABLE_SIZE)
        {
            _Py_FREELIST_FREE(settables, so->table, PyMem_Free);
        }
        else {
            free_entries(so->table, oldsize, SET_IS_SHARED(so));
        }
    }
    if (Py_IS_TYPE(so, &PySet_Type)) {
        _Py_FREELIST_FREE_UNCOUNTED_GC(sets, so, Py_TYPE(so)->tp_free);
    }
    else {
        Py_TYPE(so)->tp_free(so);
    }
}

/*[clinic input]
@critical_section
set.__repr__

    so: setobject
[clinic start generated code]*/

static PyObject *
set_repr_impl(PySetObject *so)
/*[clinic end generated code: output=5dfbb5e7f7c947ad input=f6743ec76163d7b3]*/
{
    PyObject *result=NULL, *keys, *listrepr, *tmp;
    int status = Py_ReprEnter((PyObject*)so);

    if (status != 0) {
        if (status < 0)
            return NULL;
        return PyUnicode_FromFormat("%s(...)", Py_TYPE(so)->tp_name);
    }

    /* shortcut for the empty set */
    if (!so->used) {
        Py_ReprLeave((PyObject*)so);
        return PyUnicode_FromFormat("%s()", Py_TYPE(so)->tp_name);
    }

    // gh-129967: avoid PySequence_List because it might re-lock the object
    // lock or the GIL and allow something to clear the set from underneath us.
    keys = PyList_New(so->used);
    if (keys == NULL) {
        goto done;
    }

    Py_ssize_t pos = 0, idx = 0;
    setentry *entry;
    while (set_next(so, &pos, &entry)) {
        PyList_SET_VALUE(keys, idx++, PyValue_DUP(entry->key));
    }

    /* repr(keys)[1:-1] */
    listrepr = _PyValue_Repr(PyValue_FromObjectBorrow(keys));
    Py_DECREF(keys);
    if (listrepr == NULL)
        goto done;
    tmp = PyUnicode_Substring(listrepr, 1, PyUnicode_GET_LENGTH(listrepr)-1);
    Py_DECREF(listrepr);
    if (tmp == NULL)
        goto done;
    listrepr = tmp;

    if (!PySet_CheckExact(so))
        result = PyUnicode_FromFormat("%s({%U})",
                                      Py_TYPE(so)->tp_name,
                                      listrepr);
    else
        result = PyUnicode_FromFormat("{%U}", listrepr);
    Py_DECREF(listrepr);
done:
    Py_ReprLeave((PyObject*)so);
    return result;
}

static Py_ssize_t
set_len(PyObject *self)
{
    PySetObject *so = _PySet_CAST(self);
    return FT_ATOMIC_LOAD_SSIZE_RELAXED(so->used);
}

static int
set_merge_lock_held_ex(PySetObject *so, PyObject *otherset, bool track)
{
    PySetObject *other;
    PyValue key;
    Py_ssize_t i;
    setentry *so_entry;
    setentry *other_entry;

    assert (PyAnySet_Check(so));
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(so);
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(otherset);

    other = _PySet_CAST(otherset);
    if (other == so || other->used == 0)
        /* a.update(a) or a.update(set()); nothing to do */
        return 0;
    /* Do one big resize at the start, rather than
     * incrementally resizing as we insert new keys.  Expect
     * that there will be no (or few) overlapping keys.
     */
    if ((so->fill + other->used)*5 >= so->mask*3) {
        if (set_table_resize(so, (so->used + other->used)*2) != 0)
            return -1;
    }
    so_entry = so->table;
    other_entry = other->table;

    /* If our table is empty, and both tables have the same size, and
       there are no dummies to eliminate, then just copy the pointers. */
    if (so->fill == 0 && so->mask == other->mask && other->fill == other->used) {
        for (i = 0; i <= other->mask; i++, so_entry++, other_entry++) {
            key = other_entry->key;
            if (!PyValue_IsNull(key)) {
                assert(PyValue_IsNull(so_entry->key));
                FT_ATOMIC_STORE_SSIZE_RELAXED(so_entry->hash, other_entry->hash);
                FT_ATOMIC_STORE_PTR_RELEASE(so_entry->key, PyValue_DUP(key));
            }
        }
        so->fill = other->fill;
        FT_ATOMIC_STORE_SSIZE_RELAXED(so->used, other->used);
        set_ascii_invalidate(so);
#ifdef _Py_NO_GC_HEAD
        if (track &&
            Py_UNLIKELY(!_PyObject_GC_IS_TRACKED(so) &&
                        (PySet_CheckExact(so) || PyFrozenSet_CheckExact(so))))
        {
            if ((!PySet_CheckExact(other) && !PyFrozenSet_CheckExact(other)) ||
                _PyObject_GC_IS_TRACKED(other))
            {
                _PyObject_GC_TrackAndCount((PyObject *)so);
            }
        }
#endif
        return 0;
    }

    /* If our table is empty, we can use set_insert_clean() */
    if (so->fill == 0 && other->used <= so->mask) {
        setentry *newtable = so->table;
        size_t newmask = (size_t)so->mask;
        so->fill = other->used;
        FT_ATOMIC_STORE_SSIZE_RELAXED(so->used, other->used);
        set_ascii_invalidate(so);
        for (i = other->mask + 1; i > 0 ; i--, other_entry++) {
            key = other_entry->key;
            if (set_key_active(key)) {
                _PyValue_CheckHome(key);
                set_insert_clean(newtable, newmask, PyValue_DUP(key),
                                 other_entry->hash);
            }
        }
#ifdef _Py_NO_GC_HEAD
        if (track &&
            Py_UNLIKELY(!_PyObject_GC_IS_TRACKED(so) &&
                        (PySet_CheckExact(so) || PyFrozenSet_CheckExact(so))))
        {
            if ((!PySet_CheckExact(other) && !PyFrozenSet_CheckExact(other)) ||
                _PyObject_GC_IS_TRACKED(other))
            {
                _PyObject_GC_TrackAndCount((PyObject *)so);
            }
        }
#endif
        return 0;
    }

    /* We can't assure there are no duplicates, so do normal insertions */
    for (i = 0; i <= other->mask; i++) {
        other_entry = &other->table[i];
        key = other_entry->key;
        if (set_key_active(key)) {
            if (set_add_entry_ex(so, key, other_entry->hash, track))
                return -1;
        }
    }
    return 0;
}

/*[clinic input]
@critical_section
set.pop
    so: setobject

Remove and return an arbitrary set element.

Raises KeyError if the set is empty.
[clinic start generated code]*/

static PyValue
set_pop_impl(PySetObject *so)
/*[clinic end generated code: output=2ab8f2d5846a6255 input=9296c84921125060]*/
{
    /* Make sure the search finger is in bounds */
    setentry *entry = so->table + (so->finger & so->mask);
    setentry *limit = so->table + so->mask;

    if (so->used == 0) {
        PyErr_SetString(PyExc_KeyError, "pop from an empty set");
        return PyValue_NULL;
    }
    while (!set_key_active(entry->key)) {
        entry++;
        if (entry > limit)
            entry = so->table;
    }
    /* Box before removing, so that a failed box removes nothing. A box
       that succeeds runs no Python, so the entry is still the one found. A
       failed box can (it may free a pending exception), but then the set is
       not touched. */
    PyObject *key = _PyValue_AsObjectAt(entry->key, BOX_SITE_SET);
    if (key == NULL) {
        return PyValue_NULL;
    }
    // a move: replaced by dummy below
    PyValue stored = entry->key;
    FT_ATOMIC_STORE_SSIZE_RELAXED(entry->hash, -1);
    FT_ATOMIC_STORE_SSIZE_RELAXED(so->used, so->used - 1);
    FT_ATOMIC_STORE_PTR_RELEASE(entry->key, dummy);
    set_ascii_invalidate(so);
    so->finger = entry - so->table + 1;   /* next place to start */
    PyValue_CLOSE(stored);
    return _PyValue_FromObjectResult(key);
}

static PyValue
set_pop_value(PySetObject *so)
{
    /* Make sure the search finger is in bounds */
    setentry *entry = so->table + (so->finger & so->mask);
    setentry *limit = so->table + so->mask;
    PyValue key;

    if (so->used == 0) {
        PyErr_SetString(PyExc_KeyError, "pop from an empty set");
        return PyValue_NULL;
    }
    while (!set_key_active(entry->key)) {
        entry++;
        if (entry > limit)
            entry = so->table;
    }
    FT_ATOMIC_STORE_SSIZE_RELAXED(entry->hash, -1);
    FT_ATOMIC_STORE_SSIZE_RELAXED(so->used, so->used - 1);
    key = entry->key;
    FT_ATOMIC_STORE_PTR_RELEASE(entry->key, dummy);
    set_ascii_invalidate(so);
    so->finger = entry - so->table + 1;   /* next place to start */
    return key;
}

static int
set_traverse(PyObject *self, visitproc visit, void *arg)
{
    PySetObject *so = _PySet_CAST(self);
    Py_ssize_t pos = 0;
    setentry *entry;

    while (set_next(so, &pos, &entry))
        _Py_VISIT_VALUE(entry->key);
    return 0;
}

/* Work to increase the bit dispersion for closely spaced hash values.
   This is important because some use cases have many combinations of a
   small number of elements with nearby hashes so that many distinct
   combinations collapse to only a handful of distinct hash values. */

static Py_uhash_t
_shuffle_bits(Py_uhash_t h)
{
    return ((h ^ 89869747UL) ^ (h << 16)) * 3644798167UL;
}

/* Most of the constants in this hash algorithm are randomly chosen
   large primes with "interesting bit patterns" and that passed tests
   for good collision statistics on a variety of problematic datasets
   including powersets and graph structures (such as David Eppstein's
   graph recipes in Lib/test/test_set.py).

   This hash algorithm can be used on either a frozenset or a set.
   When it is used on a set, it computes the hash value of the equivalent
   frozenset without creating a new frozenset object.

   If you update this code, update also frozendict_hash() which copied this
   code. */

static Py_hash_t
frozenset_hash_impl(PyObject *self)
{
    PySetObject *so = _PySet_CAST(self);
    Py_uhash_t hash = 0;
    setentry *entry;

    /* Xor-in shuffled bits from every entry's hash field because xor is
       commutative and a frozenset hash should be independent of order.

       For speed, include null entries and dummy entries and then
       subtract out their effect afterwards so that the final hash
       depends only on active entries.  This allows the code to be
       vectorized by the compiler and it saves the unpredictable
       branches that would arise when trying to exclude null and dummy
       entries on every iteration. */

    for (entry = so->table; entry <= &so->table[so->mask]; entry++)
        hash ^= _shuffle_bits(entry->hash);

    /* Remove the effect of an odd number of NULL entries */
    if ((so->mask + 1 - so->fill) & 1)
        hash ^= _shuffle_bits(0);

    /* Remove the effect of an odd number of dummy entries */
    if ((so->fill - so->used) & 1)
        hash ^= _shuffle_bits(-1);

    /* Factor in the number of active entries */
    hash ^= ((Py_uhash_t)PySet_GET_SIZE(self) + 1) * 1927868237UL;

    /* Disperse patterns arising in nested frozensets */
    hash ^= (hash >> 11) ^ (hash >> 25);
    hash = hash * 69069U + 907133923UL;

    /* -1 is reserved as an error code */
    if (hash == (Py_uhash_t)-1)
        hash = 590923713UL;

    return (Py_hash_t)hash;
}

static Py_hash_t
frozenset_hash(PyObject *self)
{
    PySetObject *so = _PySet_CAST(self);
    Py_uhash_t hash;

    if (FT_ATOMIC_LOAD_SSIZE_RELAXED(so->hash) != -1) {
        return FT_ATOMIC_LOAD_SSIZE_ACQUIRE(so->hash);
    }

    hash = frozenset_hash_impl(self);
    FT_ATOMIC_STORE_SSIZE_RELEASE(so->hash, hash);
    return hash;
}

/***** Set iterator type ***********************************************/

typedef _PySetIterObject setiterobject;

static void
setiter_dealloc(PyObject *self)
{
    setiterobject *si = (setiterobject*)self;
    /* bpo-31095: UnTrack is needed before calling any callbacks */
    _PyObject_GC_UNTRACK(si);
    Py_XDECREF(si->si_set);
    PyObject_GC_Del(si);
}

static int
setiter_traverse(PyObject *self, visitproc visit, void *arg)
{
    setiterobject *si = (setiterobject*)self;
    Py_VISIT(si->si_set);
    return 0;
}

static PyObject *
setiter_len(PyObject *op, PyObject *Py_UNUSED(ignored))
{
    setiterobject *si = (setiterobject*)op;
    Py_ssize_t len = 0;
    if (si->si_set != NULL && si->si_used == si->si_set->used)
        len = si->len;
    return PyLong_FromSsize_t(len);
}

PyDoc_STRVAR(length_hint_doc, "Private method returning an estimate of len(list(it)).");

static PyObject *
setiter_reduce(PyObject *op, PyObject *Py_UNUSED(ignored))
{
    setiterobject *si = (setiterobject*)op;

    /* copy the iterator state */
    setiterobject tmp = *si;
    Py_XINCREF(tmp.si_set);

    /* iterate the temporary into a list */
    PyObject *list = _PyValue_SequenceList(PyValue_FromObjectBorrow((PyObject*)&tmp));
    Py_XDECREF(tmp.si_set);
    if (list == NULL) {
        return NULL;
    }
    return Py_BuildValue("N(N)", _PyEval_GetBuiltin(&_Py_ID(iter)), list);
}

PyDoc_STRVAR(reduce_doc, "Return state information for pickling.");

static PyMethodDef setiter_methods[] = {
    {"__length_hint__", setiter_len, METH_NOARGS, length_hint_doc},
    {"__reduce__", setiter_reduce, METH_NOARGS, reduce_doc},
    {NULL,              NULL}           /* sentinel */
};

static _PyStatusValue
setiter_iternext_value(PyObject *self)
{
    setiterobject *si = (setiterobject*)self;
    PyValue key = PyValue_NULL;
    Py_ssize_t i, mask;
    setentry *entry;
    PySetObject *so = si->si_set;

    if (so == NULL)
        return (_PyStatusValue){PYGEN_RETURN, PyValue_NULL};
    assert (PyAnySet_Check(so));

    Py_ssize_t so_used = FT_ATOMIC_LOAD_SSIZE_RELAXED(so->used);
    Py_ssize_t si_used = FT_ATOMIC_LOAD_SSIZE_RELAXED(si->si_used);
    if (si_used != so_used) {
        PyErr_SetString(PyExc_RuntimeError,
                        "Set changed size during iteration");
        si->si_used = -1; /* Make this state sticky */
        return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
    }

    Py_BEGIN_CRITICAL_SECTION(so);
    i = si->si_pos;
    assert(i>=0);
    entry = so->table;
    mask = so->mask;
    while (i <= mask && !set_key_active(entry[i].key)) {
        i++;
    }
    if (i <= mask) {
        key = PyValue_DUP(entry[i].key);
    }
    Py_END_CRITICAL_SECTION();
    si->si_pos = i+1;
    if (PyValue_IsNull(key)) {
        si->si_set = NULL;
        _PyObject_DecRefDraining((PyObject *)so);
        return (_PyStatusValue){PYGEN_RETURN, PyValue_NULL};
    }
    si->len--;
    return (_PyStatusValue){PYGEN_NEXT, key};
}

/* A failed box consumes the element (see listiter_next()). */
_Py_VALUE_THUNK_ITERNEXT(setiter_iternext, setiter_iternext_value)

PyTypeObject PySetIter_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "set_iterator",                             /* tp_name */
    sizeof(setiterobject),                      /* tp_basicsize */
    0,                                          /* tp_itemsize */
    /* methods */
    setiter_dealloc,                            /* tp_dealloc */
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
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,    /* tp_flags */
    0,                                          /* tp_doc */
    setiter_traverse,                           /* tp_traverse */
    0,                                          /* tp_clear */
    0,                                          /* tp_richcompare */
    0,                                          /* tp_weaklistoffset */
    PyObject_SelfIter,                          /* tp_iter */
    setiter_iternext,                           /* tp_iternext */
    setiter_methods,                            /* tp_methods */
    0,
    .tp_value = {
        .iternext = _Py_VALUE_SLOT_INIT(iternext, setiter_iternext_value),
    },
};

static PyObject *
set_iter(PyObject *so)
{
    Py_INCREF(so);
    setiterobject *si = PyObject_GC_New(setiterobject, &PySetIter_Type);
    if (si == NULL) {
        Py_XDECREF(so);
        return NULL;
    }
    Py_ssize_t size = set_len(so);
    si->si_set = (PySetObject*)so;
    si->si_used = size;
    si->si_pos = 0;
    si->len = size;
    _PyObject_GC_TRACK(si);
    return (PyObject *)si;
}

static int
set_update_dict_lock_held_ex(PySetObject *so, PyObject *other, bool track)
{
    assert(PyAnyDict_CheckExact(other));

    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(so);
#ifdef Py_DEBUG
    if (!PyFrozenDict_CheckExact(other)) {
        _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(other);
    }
#endif

    /* Do one big resize at the start, rather than
    * incrementally resizing as we insert new keys.  Expect
    * that there will be no (or few) overlapping keys.
    */
    Py_ssize_t dictsize = PyDict_GET_SIZE(other);
    if ((so->fill + dictsize)*5 >= so->mask*3) {
        if (set_table_resize(so, (so->used + dictsize)*2) != 0) {
            return -1;
        }
    }

    Py_ssize_t pos = 0;
    PyValue key;
    Py_hash_t hash;
    int status;
    while ((status = _PyDict_NextValue((PyDictObject *)other, &pos, &key, NULL, &hash)) == 1) {
        int added = set_add_entry_takeref_ex(so, key, hash, true, track);
        if (added < 0) {
            return -1;
        }
    }
    return status;
}

static int
set_update_iterable_lock_held_ex(PySetObject *so, PyObject *other, bool track)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(so);

    PyObject *it = _PyValue_GetIter(PyValue_FromObjectBorrow(other));
    if (it == NULL) {
        return -1;
    }

    PyThreadState *tstate = _PyThreadState_GET();
    for (;;) {
        _PyStatusValue step = _PyValue_IterNext(it);
        if (step.status == PYGEN_ERROR) {
            _PyObject_DecRefDraining(it);
            return -1;
        }
        if (step.status == PYGEN_RETURN) {
            break;
        }
        int rc = set_add_value_takeref_on_success_ex(so, step.value, track);
        if (rc < 0) {
            _PyObject_DecRefDraining(it);
            if (rc == -1) {
                _PyValue_XCloseDraining(step.value);
            }
            return -1;
        }
        _PyFinalizerQueue_DrainPending(tstate);
    }
    _PyObject_DecRefDraining(it);
    return 0;
}

static int
set_update_lock_held_ex(PySetObject *so, PyObject *other, bool track)
{
    if (PyAnySet_Check(other)) {
        return set_merge_lock_held_ex(so, other, track);
    }
    else if (PyAnyDict_CheckExact(other)) {
        return set_update_dict_lock_held_ex(so, other, track);
    }
    return set_update_iterable_lock_held_ex(so, other, track);
}

// set_update for a `so` that is only visible to the current thread and not yet
// GC-tracked; callers must invoke set_finish_tracking(so) once construction is
// complete.
static Py_NO_INLINE int
set_update_local(PySetObject *so, PyObject *other)
{
    assert(Py_REFCNT(so) == 1);
    if (PyAnySet_Check(other)) {
        int rv;
        Py_BEGIN_CRITICAL_SECTION(other);
        rv = set_merge_lock_held_ex(so, other, false);
        Py_END_CRITICAL_SECTION();
        return rv;
    }
    else if (PyDict_CheckExact(other)) {
        int rv;
        Py_BEGIN_CRITICAL_SECTION(other);
        rv = set_update_dict_lock_held_ex(so, other, false);
        Py_END_CRITICAL_SECTION();
        return rv;
    }
    else if (PyFrozenDict_CheckExact(other)) {
        return set_update_dict_lock_held_ex(so, other, false);
    }
    return set_update_iterable_lock_held_ex(so, other, false);
}

static int
set_update_internal(PySetObject *so, PyObject *other)
{
    if (PyAnySet_Check(other)) {
        if (Py_Is((PyObject *)so, other)) {
            return 0;
        }
        int rv;
        Py_BEGIN_CRITICAL_SECTION2(so, other);
        rv = set_merge_lock_held_ex(so, other, true);
        Py_END_CRITICAL_SECTION2();
        return rv;
    }
    else if (PyDict_CheckExact(other)) {
        int rv;
        Py_BEGIN_CRITICAL_SECTION2(so, other);
        rv = set_update_dict_lock_held_ex(so, other, true);
        Py_END_CRITICAL_SECTION2();
        return rv;
    }
    else if (PyFrozenDict_CheckExact(other)) {
        int rv;
        Py_BEGIN_CRITICAL_SECTION(so);
        rv = set_update_dict_lock_held_ex(so, other, true);
        Py_END_CRITICAL_SECTION();
        return rv;
    }
    else {
        int rv;
        Py_BEGIN_CRITICAL_SECTION(so);
        rv = set_update_iterable_lock_held_ex(so, other, true);
        Py_END_CRITICAL_SECTION();
        return rv;
    }
}

/*[clinic input]
set.update
    so: setobject
    *others: array

Update the set, adding elements from all others.
[clinic start generated code]*/

static PyValue
set_update_impl(PySetObject *so, const PyValue *others,
                Py_ssize_t others_length)
/*[clinic end generated code: output=e3e1e5d4101ba4f5 input=ed5d78885b076636]*/
{
    Py_ssize_t i;

    for (i = 0; i < others_length; i++) {
        PyObject *other = _PyValue_AsObjectAt(others[i], BOX_SITE_PARSER);
        if (other == NULL) {
            return PyValue_NULL;
        }
        int rv = set_update_internal(so, other);
        Py_DECREF(other);
        if (rv) {
            return PyValue_NULL;
        }
    }
    return PyValue_None;
}

/* XXX Todo:
   If aligned memory allocations become available, make the
   set object 64 byte aligned so that most of the fields
   can be retrieved or updated in a single cache line.
*/

// Build a set/frozenset left GC-untracked; subclasses must be tracked via
// set_finish_tracking(), while exact sets/frozensets under _Py_NO_GC_HEAD
// stay untracked until a GC-may-be-tracked element is inserted.
static PyObject *
make_new_set_untracked(PyTypeObject *type, PyObject *iterable)
{
    assert(PyType_Check(type));
    PySetObject *so;

    if (type == &PySet_Type) {
        so = _Py_FREELIST_ALLOC_UNCOUNTED_GC(
            PySetObject, sets, &PySet_Type, false);
        if (so == NULL) {
            return NULL;
        }
        assert(Py_IS_TYPE(so, &PySet_Type));
        set_ascii_invalidate(so);
        memset(so->smalltable, 0, sizeof(so->smalltable));
    }
#ifdef _Py_NO_GC_HEAD
    else if (type == &PyFrozenSet_Type) {
        so = (PySetObject *)_PyObject_GC_NewUntracked(&PyFrozenSet_Type);
        if (so == NULL) {
            return NULL;
        }
        memset(so->smalltable, 0, sizeof(so->smalltable));
    }
#endif
    else {
        so = (PySetObject *)_PyType_AllocNoTrack(type, 0);
        if (so == NULL) {
            return NULL;
        }
    }

    so->fill = 0;
    so->used = 0;
    so->mask = PySet_MINSIZE - 1;
    so->table = so->smalltable;
    so->hash = -1;
    so->finger = 0;
    so->weakreflist = NULL;

    if (iterable != NULL) {
        if (set_update_local(so, iterable)) {
            Py_XDECREF((PyObject *)so);
            return NULL;
        }
    }

    return (PyObject *)so;
}

static PyObject *
make_new_set(PyTypeObject *type, PyObject *iterable)
{
    PyObject *so = make_new_set_untracked(type, iterable);
    if (so != NULL) {
        set_finish_tracking(so);
    }
    return so;
}

static PyObject *
make_new_set_basetype_untracked(PyTypeObject *type, PyObject *iterable)
{
    if (type != &PySet_Type && type != &PyFrozenSet_Type) {
        if (PyType_IsSubtype(type, &PySet_Type))
            type = &PySet_Type;
        else
            type = &PyFrozenSet_Type;
    }
    return make_new_set_untracked(type, iterable);
}

static PyObject *
make_new_set_basetype(PyTypeObject *type, PyObject *iterable)
{
    PyObject *so = make_new_set_basetype_untracked(type, iterable);
    if (so != NULL) {
        set_finish_tracking(so);
    }
    return so;
}

// gh-140232: check whether a frozenset can be untracked from the GC
static void
_PyFrozenSet_MaybeUntrack(PyObject *op)
{
    assert(op != NULL);
    // subclasses of a frozenset can generate reference cycles, so do not untrack
    if (!PyFrozenSet_CheckExact(op) || !_PyObject_GC_IS_TRACKED(op)) {
        return;
    }
    // if no elements of a frozenset are tracked by the GC, we untrack the object
    Py_ssize_t pos = 0;
    setentry *entry;
    while (set_next((PySetObject *)op, &pos, &entry)) {
        if (PyValue_IsObject(entry->key) &&
            _PyObject_GC_MAY_BE_TRACKED(PyValue_AsKnownObjectBorrow(entry->key))) {
            return;
        }
    }
    _PyObject_GC_UNTRACK(op);
}

static PyObject *
make_new_frozenset(PyTypeObject *type, PyObject *iterable)
{
    if (type != &PyFrozenSet_Type) {
        return make_new_set(type, iterable);
    }

    if (iterable != NULL && PyFrozenSet_CheckExact(iterable)) {
        /* frozenset(f) is idempotent */
        return Py_NewRef(iterable);
    }
    PyObject *obj = make_new_set(type, iterable);
    if (obj != NULL) {
        _PyFrozenSet_MaybeUntrack(obj);
    }
    return obj;
}

static PyObject *
frozenset_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    PyObject *iterable = NULL;

    if ((type == &PyFrozenSet_Type ||
         type->tp_init == PyFrozenSet_Type.tp_init) &&
        !_PyArg_NoKeywords("frozenset", kwds)) {
        return NULL;
    }

    if (!PyArg_UnpackTuple(args, type->tp_name, 0, 1, &iterable)) {
        return NULL;
    }

    return make_new_frozenset(type, iterable);
}

static PyValue
frozenset_vectorcall(PyThreadState *tstate, PyObject *type,
                     const PyValue *args, size_t nargsf, PyObject *kwnames)
{
    if (!_PyArg_NoKwnames("frozenset", kwnames)) {
        return PyValue_NULL;
    }

    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    if (!_PyArg_CheckPositional("frozenset", nargs, 0, 1)) {
        return PyValue_NULL;
    }

    // An inline value is not iterable: the object only carries its type.
    PyObject *iterable = NULL;
    if (nargs) {
        iterable = _PyValue_AsObjectAt(PyValue_Borrow(args[0]), BOX_SITE_CALL);
        if (iterable == NULL) {
            return PyValue_NULL;
        }
    }
    PyObject *result = make_new_frozenset(_PyType_CAST(type), iterable);
    Py_XDECREF(iterable);
    return _PyValue_FromObjectResult(result);
}

static PyObject *
set_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    return make_new_set(type, NULL);
}

#ifdef Py_GIL_DISABLED
static void
copy_small_table(setentry *dest, setentry *src)
{
    for (Py_ssize_t i = 0; i < PySet_MINSIZE; i++) {
        _Py_atomic_store_ptr_release(&dest[i].key, src[i].key);
        _Py_atomic_store_ssize_relaxed(&dest[i].hash, src[i].hash);
    }
}
#endif

/* set_swap_bodies() switches the contents of any two sets by moving their
   internal data pointers and, if needed, copying the internal smalltables.
   Semantically equivalent to:

     t=set(a); a.clear(); a.update(b); b.clear(); b.update(t); del t

   The function always succeeds and it leaves both objects in a stable state.
   Useful for operations that update in-place (by allowing an intermediate
   result to be swapped into one of the original inputs).
*/

static void
set_swap_bodies(PySetObject *a, PySetObject *b)
{
    Py_ssize_t t;
    setentry *u;
    setentry tab[PySet_MINSIZE];
    Py_hash_t h;

    setentry *a_table = a->table;
    setentry *b_table = b->table;
    set_ascii_invalidate(a);
    set_ascii_invalidate(b);
    FT_ATOMIC_STORE_PTR_RELEASE(a->table, NULL);
    FT_ATOMIC_STORE_PTR_RELEASE(b->table, NULL);

    t = a->fill;     a->fill   = b->fill;        b->fill  = t;
    t = a->used;
    FT_ATOMIC_STORE_SSIZE_RELAXED(a->used, b->used);
    FT_ATOMIC_STORE_SSIZE_RELAXED(b->used, t);
    t = a->mask;
    FT_ATOMIC_STORE_SSIZE_RELEASE(a->mask, b->mask);
    FT_ATOMIC_STORE_SSIZE_RELEASE(b->mask, t);

    u = a_table;
    if (a_table == a->smalltable)
        u = b->smalltable;
    a_table  = b_table;
    if (b_table == b->smalltable)
        a_table = a->smalltable;
    b_table = u;

    if (a_table == a->smalltable || b_table == b->smalltable) {
        memcpy(tab, a->smalltable, sizeof(tab));
#ifndef Py_GIL_DISABLED
        memcpy(a->smalltable, b->smalltable, sizeof(tab));
        memcpy(b->smalltable, tab, sizeof(tab));
#else
        copy_small_table(a->smalltable, b->smalltable);
        copy_small_table(b->smalltable, tab);
#endif
    }

    if (PyType_IsSubtype(Py_TYPE(a), &PyFrozenSet_Type)  &&
        PyType_IsSubtype(Py_TYPE(b), &PyFrozenSet_Type)) {
        h = FT_ATOMIC_LOAD_SSIZE_RELAXED(a->hash);
        FT_ATOMIC_STORE_SSIZE_RELAXED(a->hash, FT_ATOMIC_LOAD_SSIZE_RELAXED(b->hash));
        FT_ATOMIC_STORE_SSIZE_RELAXED(b->hash, h);
    } else {
        FT_ATOMIC_STORE_SSIZE_RELAXED(a->hash, -1);
        FT_ATOMIC_STORE_SSIZE_RELAXED(b->hash, -1);
    }
    if (!SET_IS_SHARED(b) && SET_IS_SHARED(a)) {
        SET_MARK_SHARED(b);
    }
    if (!SET_IS_SHARED(a) && SET_IS_SHARED(b)) {
        SET_MARK_SHARED(a);
    }
    FT_ATOMIC_STORE_PTR_RELEASE(a->table, a_table);
    FT_ATOMIC_STORE_PTR_RELEASE(b->table, b_table);
#ifdef _Py_NO_GC_HEAD
    bool a_tracked = _PyObject_GC_IS_TRACKED(a) != 0;
    bool b_tracked = _PyObject_GC_IS_TRACKED(b) != 0;
    if (Py_UNLIKELY(a_tracked != b_tracked)) {
        if (!a_tracked && (PySet_CheckExact(a) || PyFrozenSet_CheckExact(a))) {
            _PyObject_GC_TrackAndCount((PyObject *)a);
        }
        if (!b_tracked && (PySet_CheckExact(b) || PyFrozenSet_CheckExact(b))) {
            _PyObject_GC_TrackAndCount((PyObject *)b);
        }
    }
#endif
}

PyObject *
_PySet_Freeze(PyObject *set)
{
    assert(set != NULL);
    assert(PySet_CheckExact(set));
    assert(_PyObject_IsUniquelyReferenced(set));
    set->ob_type = &PyFrozenSet_Type;
    return Py_NewRef(set);
}

static PyObject *
set_copy_untracked_lock_held(PySetObject *so)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(so);
    PyObject *copy = make_new_set_basetype_untracked(Py_TYPE(so), NULL);
    if (copy == NULL) {
        return NULL;
    }
    if (set_merge_lock_held_ex((PySetObject *)copy, (PyObject *)so, false) < 0) {
        Py_XDECREF((PyObject *)copy);
        return NULL;
    }
    return copy;
}

/*[clinic input]
@critical_section
set.copy
    so: setobject

Return a shallow copy of a set.
[clinic start generated code]*/

static PyValue
set_copy_impl(PySetObject *so)
/*[clinic end generated code: output=b8809d7e8f156058 input=c169a4fbb8209257]*/
{
    PyObject *copy = set_copy_untracked_lock_held(so);
    if (copy != NULL) {
        set_finish_tracking(copy);
    }
    return _PyValue_FromObjectResult(copy);
}

/*[clinic input]
@critical_section
frozenset.copy
    so: setobject

Return a shallow copy of a set.
[clinic start generated code]*/

static PyValue
frozenset_copy_impl(PySetObject *so)
/*[clinic end generated code: output=de86375eec87f1d8 input=fbf5bef131268dd7]*/
{
    if (PyFrozenSet_CheckExact(so)) {
        return PyValue_DUP(PyValue_FromObjectBorrow(so));
    }
    return set_copy_impl(so);
}

// The object of a method result, for the C slots that return PyObject *.
static PyObject *
set_result_object(PyValue result)
{
    if (PyValue_IsNull(result)) {
        return NULL;
    }
    return _PyValue_AsObjectStealAt(result, BOX_SITE_PARSER);
}

/*[clinic input]
@critical_section
set.clear
    so: setobject

Remove all elements from this set.
[clinic start generated code]*/

static PyValue
set_clear_impl(PySetObject *so)
/*[clinic end generated code: output=d2aa6d4373c9556c input=c6f831b366111950]*/
{
    if (set_clear_internal_ex((PyObject*)so, true) < 0) {
        return PyValue_NULL;
    }
    return PyValue_None;
}

/*[clinic input]
set.union
    so: setobject
    *others: array

Return a new set with elements from the set and all others.
[clinic start generated code]*/

static PyValue
set_union_impl(PySetObject *so, const PyValue *others,
               Py_ssize_t others_length)
/*[clinic end generated code: output=610f37e93083af7d input=55a2e81db6347a4f]*/
{
    PySetObject *result;
    PyObject *other;
    Py_ssize_t i;

    result = (PySetObject *)make_new_set_basetype_untracked(Py_TYPE(so),
                                                            (PyObject *)so);
    if (result == NULL)
        return PyValue_NULL;

    for (i = 0; i < others_length; i++) {
        int boxed = !PyValue_IsObject(others[i]);
        other = boxed ? _PyValue_AsObjectAt(others[i], BOX_SITE_PARSER)
                      : PyValue_AsKnownObjectBorrow(others[i]);
        if (other == NULL) {
            Py_XDECREF((PyObject *)result);
            return PyValue_NULL;
        }
        if ((PyObject *)so == other) {
            if (boxed) {
                Py_DECREF(other);
            }
            continue;
        }
        int rv = set_update_local(result, other);
        if (boxed) {
            Py_DECREF(other);
        }
        if (rv) {
            Py_XDECREF((PyObject *)result);
            return PyValue_NULL;
        }
    }
    set_finish_tracking((PyObject *)result);
    return _PyValue_FromObjectResult((PyObject *)result);
}

static PyObject *
set_or(PyObject *self, PyObject *other)
{
    PySetObject *result;

    if (!PyAnySet_Check(self) || !PyAnySet_Check(other))
        Py_RETURN_NOTIMPLEMENTED;

    Py_BEGIN_CRITICAL_SECTION(self);
    result = (PySetObject *)set_copy_untracked_lock_held((PySetObject *)self);
    Py_END_CRITICAL_SECTION();
    if (result == NULL) {
        return NULL;
    }
    if (!Py_Is(self, other) && set_update_local(result, other)) {
        Py_XDECREF((PyObject *)result);
        return NULL;
    }
    set_finish_tracking((PyObject *)result);
    return (PyObject *)result;
}

static PyObject *
set_ior(PyObject *self, PyObject *other)
{
    if (!PyAnySet_Check(other))
        Py_RETURN_NOTIMPLEMENTED;
    PySetObject *so = _PySet_CAST(self);

    if (set_update_internal(so, other)) {
        return NULL;
    }
    return Py_NewRef(so);
}

#ifndef Py_GIL_DISABLED
/* Return 1 if every key in `so` is guaranteed callback-free when compared
 * against exact str keys (cannot invoke Python __eq__/__hash__, mutate, or
 * emit BytesWarning under -b/-bb). */
static int
set_all_keys_callback_free_against_unicode(PySetObject *so)
{
    int bytes_warning = _Py_GetConfig()->bytes_warning;
    Py_ssize_t pos = 0;
    setentry *entry;
    while (set_next(so, &pos, &entry)) {
        if (!PyValue_IsObject(entry->key)) {
            continue;
        }
        PyObject *o = PyValue_AsKnownObjectBorrow(entry->key);
        if (PyUnicode_CheckExact(o) ||
            PyLong_CheckExact(o) ||
            PyFloat_CheckExact(o) ||
            (PyBytes_CheckExact(o) && !bytes_warning) ||
            o == Py_True || o == Py_False || o == Py_None)
        {
            continue;
        }
        return 0;
    }
    return 1;
}
#endif

static PyObject *
set_intersection(PySetObject *so, PyObject *other)
{
    PySetObject *result;
    PyObject *key, *it, *tmp;
    Py_hash_t hash;
    int rv;

    if ((PyObject *)so == other) {
        PyValue copy = set_copy_impl(so);
        if (PyValue_IsNull(copy)) {
            return NULL;
        }
        return PyValue_AsKnownObjectSteal(copy);
    }

    result = (PySetObject *)make_new_set_basetype_untracked(Py_TYPE(so), NULL);
    if (result == NULL)
        return NULL;

    if (PyAnySet_Check(other)) {
        Py_ssize_t pos = 0;
        setentry *entry;

        if (PySet_GET_SIZE(other) > PySet_GET_SIZE(so)) {
            tmp = (PyObject *)so;
            so = (PySetObject *)other;
            other = tmp;
        }

        while (set_next((PySetObject *)other, &pos, &entry)) {
            PyValue value = PyValue_DUP(entry->key);
            hash = entry->hash;
            rv = set_contains_entry(so, value, hash);
            if (rv < 0) {
                Py_XDECREF((PyObject *)result);
                PyValue_XCLOSE(value);
                return NULL;
            }
            if (rv) {
                if (set_add_entry_ex(result, value, hash, false)) {
                    Py_XDECREF((PyObject *)result);
                    PyValue_XCLOSE(value);
                    return NULL;
                }
            }
            PyValue_XCLOSE(value);
        }
        set_finish_tracking((PyObject *)result);
        return (PyObject *)result;
    }

    if (PyAnyDict_CheckExact(other)) {
        PyDictObject *other_dict = (PyDictObject *)other;
        if (PyDict_GET_SIZE(other_dict) == 0) {
            set_finish_tracking((PyObject *)result);
            return (PyObject *)result;
        }
#ifndef Py_GIL_DISABLED
        if (other_dict->ma_keys->dk_kind != DICT_KEYS_GENERAL) {
            if (PySet_GET_SIZE(so) == 0) {
                set_finish_tracking((PyObject *)result);
                return (PyObject *)result;
            }
            if (PySet_GET_SIZE(so) <= PyDict_GET_SIZE(other_dict) &&
                set_all_keys_callback_free_against_unicode(so))
            {
                Py_ssize_t pos = 0;
                setentry *entry;
                while (set_next(so, &pos, &entry)) {
                    if (!PyValue_IsObject(entry->key) ||
                        !PyUnicode_CheckExact(PyValue_AsKnownObjectBorrow(entry->key)))
                    {
                        continue;
                    }
                    PyObject *dict_key = _PyDict_FindUnicodeKey_KnownHash(
                        other_dict, PyValue_AsKnownObjectBorrow(entry->key),
                        entry->hash);
                    if (dict_key != NULL) {
                        if (set_add_entry_ex(result, PyValue_FromObjectBorrow(dict_key),
                                             entry->hash, false))
                        {
                            Py_XDECREF((PyObject *)result);
                            return NULL;
                        }
                    }
                }
                set_finish_tracking((PyObject *)result);
                return (PyObject *)result;
            }
        }
#endif
    }

    it = _PyValue_GetIter(PyValue_FromObjectBorrow(other));
    if (it == NULL) {
        Py_XDECREF((PyObject *)result);
        return NULL;
    }

    while ((key = PyIter_Next(it)) != NULL) {
        hash = _PyValue_Hash(PyValue_FromObjectBorrow(key));
        if (hash == -1)
            goto error;
        rv = set_contains_entry(so, PyValue_FromObjectBorrow(key), hash);
        if (rv < 0)
            goto error;
        if (rv) {
            if (set_add_entry_ex(result, PyValue_FromObjectBorrow(key), hash, false))
                goto error;
            if (PySet_GET_SIZE(result) >= PySet_GET_SIZE(so)) {
                PyObject *old_key = key;
                key = NULL;
                _PyObject_DecRefDraining(old_key);
                break;
            }
        }
        PyObject *old_key = key;
        key = NULL;
        _PyObject_DecRefDraining(old_key);
    }
    _PyObject_DecRefDraining(it);
    if (PyErr_Occurred()) {
        _PyObject_XDecRefDraining((PyObject *)result);
        return NULL;
    }
    set_finish_tracking((PyObject *)result);
    return (PyObject *)result;
  error:
    _PyObject_XDecRefDraining(it);
    _PyObject_XDecRefDraining((PyObject *)result);
    _PyObject_XDecRefDraining(key);
    return NULL;
}

/*[clinic input]
set.intersection as set_intersection_multi
    so: setobject
    *others: array

Return a new set with elements common to the set and all others.
[clinic start generated code]*/

static PyValue
set_intersection_multi_impl(PySetObject *so, const PyValue *others,
                            Py_ssize_t others_length)
/*[clinic end generated code: output=ebfa85ccb1bf28bd input=36c7b615694cadae]*/
{
    Py_ssize_t i;

    if (others_length == 0) {
        return set_copy(PyValue_FromObjectBorrow(so), NULL, 0, NULL);
    }

    PyObject *result = Py_NewRef(so);
    for (i = 0; i < others_length; i++) {
        PyObject *other = _PyValue_AsObjectAt(others[i], BOX_SITE_PARSER);
        if (other == NULL) {
            Py_DECREF(result);
            return PyValue_NULL;
        }
        PyObject *newresult;
        Py_BEGIN_CRITICAL_SECTION2(result, other);
        newresult = set_intersection((PySetObject *)result, other);
        Py_END_CRITICAL_SECTION2();
        Py_DECREF(other);
        if (newresult == NULL) {
            Py_XDECREF((PyObject *)result);
            return PyValue_NULL;
        }
        PyObject *previous = result;
        result = newresult;
        Py_XDECREF(previous);
    }
    return _PyValue_FromObjectResult(result);
}

static PyObject *
set_intersection_update(PySetObject *so, PyObject *other)
{
    PyObject *tmp;

    tmp = set_intersection(so, other);
    if (tmp == NULL)
        return NULL;
    set_swap_bodies(so, (PySetObject *)tmp);
    Py_XDECREF(tmp);
    Py_RETURN_NONE;
}

/*[clinic input]
set.intersection_update as set_intersection_update_multi
    so: setobject
    *others: array

Update the set, keeping only elements found in it and all others.
[clinic start generated code]*/

static PyValue
set_intersection_update_multi_impl(PySetObject *so, const PyValue *others,
                                   Py_ssize_t others_length)
/*[clinic end generated code: output=c3dcc47b4440afb2 input=782e422fc370e4fc]*/
{
    PyObject *tmp;

    PyValue tmp_value = set_intersection_multi_impl(so, others, others_length);
    if (PyValue_IsNull(tmp_value))
        return PyValue_NULL;
    tmp = PyValue_AsKnownObjectSteal(tmp_value);
    Py_BEGIN_CRITICAL_SECTION(so);
    set_swap_bodies(so, (PySetObject *)tmp);
    Py_END_CRITICAL_SECTION();
    Py_XDECREF(tmp);
    return PyValue_None;
}

static PyObject *
set_and(PyObject *self, PyObject *other)
{
    if (!PyAnySet_Check(self) || !PyAnySet_Check(other))
        Py_RETURN_NOTIMPLEMENTED;
    PySetObject *so = _PySet_CAST(self);

    PyObject *rv;
    Py_BEGIN_CRITICAL_SECTION2(so, other);
    rv = set_intersection(so, other);
    Py_END_CRITICAL_SECTION2();

    return rv;
}

static PyObject *
set_iand(PyObject *self, PyObject *other)
{
    PyObject *result;

    if (!PyAnySet_Check(other))
        Py_RETURN_NOTIMPLEMENTED;
    PySetObject *so = _PySet_CAST(self);

    Py_BEGIN_CRITICAL_SECTION2(so, other);
    result = set_intersection_update(so, other);
    Py_END_CRITICAL_SECTION2();

    if (result == NULL)
        return NULL;
    Py_DECREF(result);
    return Py_NewRef(so);
}

/*[clinic input]
@critical_section so other
set.isdisjoint
    so: setobject
    other: object
    /

Return True if two sets have a null intersection.
[clinic start generated code]*/

static PyValue
set_isdisjoint_impl(PySetObject *so, PyValueBorrow other)
/*[clinic end generated code: output=ee8e952ae94c3994 input=32f8dcab5e0fc7d6]*/
{
    PyObject *it;
    int rv;

    if (PyValue_Is(PyValue_FromObjectBorrow(so), other)) {
        if (PySet_GET_SIZE(so) == 0)
            return PyValue_True;
        else
            return PyValue_False;
    }

    if ((PyValue_IsObject(other) && PyAnySet_CheckExact(PyValue_AsKnownObjectBorrow(other)))) {
        Py_ssize_t pos = 0;
        setentry *entry;
        PySetObject *other_set = (PySetObject *)PyValue_AsKnownObjectBorrow(other);

        if (PySet_GET_SIZE(other_set) > PySet_GET_SIZE(so)) {
            PySetObject *tmp = so;
            so = other_set;
            other_set = tmp;
        }
        while (set_next(other_set, &pos, &entry)) {
            PyValue key = PyValue_DUP(entry->key);
            rv = set_contains_entry(so, key, entry->hash);
            PyValue_XCLOSE(key);
            if (rv < 0) {
                return PyValue_NULL;
            }
            if (rv) {
                return PyValue_False;
            }
        }
        return PyValue_True;
    }

    if ((PyValue_IsObject(other) && PyAnyDict_CheckExact(PyValue_AsKnownObjectBorrow(other)))) {
        PyDictObject *other_dict = (PyDictObject *)PyValue_AsKnownObjectBorrow(other);
        if (PyDict_GET_SIZE(other_dict) == 0) {
            return PyValue_True;
        }
#ifndef Py_GIL_DISABLED
        if (other_dict->ma_keys->dk_kind != DICT_KEYS_GENERAL) {
            if (PySet_GET_SIZE(so) == 0) {
                return PyValue_True;
            }
            if (PySet_GET_SIZE(so) <= PyDict_GET_SIZE(other_dict) &&
                set_all_keys_callback_free_against_unicode(so))
            {
                Py_ssize_t pos = 0;
                setentry *entry;
                while (set_next(so, &pos, &entry)) {
                    if (!PyValue_IsObject(entry->key) ||
                        !PyUnicode_CheckExact(PyValue_AsKnownObjectBorrow(entry->key)))
                    {
                        continue;
                    }
                    if (_PyDict_FindUnicodeKey_KnownHash(
                            other_dict, PyValue_AsKnownObjectBorrow(entry->key),
                            entry->hash) != NULL)
                    {
                        return PyValue_False;
                    }
                }
                return PyValue_True;
            }
        }
#endif
    }

    it = _PyValue_GetIter(other);
    if (it == NULL)
        return PyValue_NULL;

    for (;;) {
        _PyStatusValue step = _PyValue_IterNext(it);
        if (step.status == PYGEN_ERROR) {
            _PyObject_DecRefDraining(it);
            return PyValue_NULL;
        }
        if (step.status == PYGEN_RETURN) {
            break;
        }
        rv = set_contains_value(so, step.value);
        _PyValue_XCloseDraining(step.value);
        if (rv < 0) {
            _PyObject_DecRefDraining(it);
            return PyValue_NULL;
        }
        if (rv) {
            _PyObject_DecRefDraining(it);
            return PyValue_False;
        }
    }
    _PyObject_DecRefDraining(it);
    return PyValue_True;
}

static int
set_difference_update_internal(PySetObject *so, PyObject *other)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(so);
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(other);

    if ((PyObject *)so == other)
        return set_clear_internal_ex((PyObject*)so, true);

    PyThreadState *tstate = _PyThreadState_GET();
    if (PyAnySet_Check(other)) {
        if (PySet_GET_SIZE(other) == 0) {
            return 0;
        }
        setentry *entry;
        Py_ssize_t pos = 0;

        /* Optimization:  When the other set is more than 8 times
           larger than the base set, replace the other set with
           intersection of the two sets.
        */
        if ((PySet_GET_SIZE(other) >> 3) > PySet_GET_SIZE(so)) {
            other = set_intersection(so, other);
            if (other == NULL)
                return -1;
        } else {
            Py_INCREF(other);
        }

        while (set_next((PySetObject *)other, &pos, &entry)) {
            PyValue key = PyValue_DUP(entry->key);
            if (set_discard_entry(so, key, entry->hash) < 0) {
                _PyObject_XDecRefDraining(other);
                _PyValue_XCloseDraining(key);
                _PyFinalizerQueue_DrainPending(tstate);
                return -1;
            }
            _PyValue_XCloseDraining(key);
            _PyFinalizerQueue_DrainPending(tstate);
        }

        _PyObject_XDecRefDraining(other);
    } else {
        PyObject *it;
        it = _PyValue_GetIter(PyValue_FromObjectBorrow(other));
        if (it == NULL)
            return -1;

        for (;;) {
            _PyStatusValue step = _PyValue_IterNext(it);
            if (step.status == PYGEN_ERROR) {
                _PyObject_DecRefDraining(it);
                return -1;
            }
            if (step.status == PYGEN_RETURN) {
                break;
            }
            int rv = set_discard_value(so, step.value);
            if (rv < 0) {
                _PyObject_DecRefDraining(it);
                _PyValue_XCloseDraining(step.value);
                return -1;
            }
            _PyValue_XCloseDraining(step.value);
            _PyFinalizerQueue_DrainPending(tstate);
        }
        _PyObject_DecRefDraining(it);
    }
    /* If more than 1/4th are dummies, then resize them away. */
    if ((size_t)(so->fill - so->used) <= (size_t)so->mask / 4)
        return 0;
    return set_table_resize(so, so->used>50000 ? so->used*2 : so->used*4);
}

/*[clinic input]
set.difference_update
    so: setobject
    *others: array

Update the set, removing elements found in others.
[clinic start generated code]*/

static PyValue
set_difference_update_impl(PySetObject *so, const PyValue *others,
                           Py_ssize_t others_length)
/*[clinic end generated code: output=e1d5860da3dcd84e input=93ac28ba5b233696]*/
{
    Py_ssize_t i;

    for (i = 0; i < others_length; i++) {
        PyObject *other = _PyValue_AsObjectAt(others[i], BOX_SITE_PARSER);
        if (other == NULL) {
            return PyValue_NULL;
        }
        int rv;
        Py_BEGIN_CRITICAL_SECTION2(so, other);
        rv = set_difference_update_internal(so, other);
        Py_END_CRITICAL_SECTION2();
        Py_DECREF(other);
        if (rv) {
            return PyValue_NULL;
        }
    }
    return PyValue_None;
}

static PyObject *
set_copy_and_difference_untracked(PySetObject *so, PyObject *other)
{
    PyObject *result;

    result = set_copy_untracked_lock_held(so);
    if (result == NULL)
        return NULL;
    if (set_difference_update_internal((PySetObject *) result, other) == 0)
        return result;
    Py_XDECREF((PyObject *)result);
    return NULL;
}

static PyObject *
set_difference_untracked(PySetObject *so, PyObject *other)
{
    PyObject *result;
    PyValue key;
    Py_hash_t hash;
    setentry *entry;
    Py_ssize_t pos = 0, other_size;
    int rv;

    if (PyAnySet_Check(other)) {
        other_size = PySet_GET_SIZE(other);
    }
    else if (PyAnyDict_CheckExact(other)) {
        other_size = PyDict_GET_SIZE(other);
    }
    else {
        return set_copy_and_difference_untracked(so, other);
    }

    if (other_size == 0) {
        return set_copy_untracked_lock_held(so);
    }
    if (PySet_GET_SIZE(so) == 0) {
        return make_new_set_basetype_untracked(Py_TYPE(so), NULL);
    }

    /* If len(so) much more than len(other), it's more efficient to simply copy
     * so and then iterate other looking for common elements. */
    if ((PySet_GET_SIZE(so) >> 2) > other_size) {
        return set_copy_and_difference_untracked(so, other);
    }

    result = make_new_set_basetype_untracked(Py_TYPE(so), NULL);
    if (result == NULL)
        return NULL;

    if (PyAnyDict_CheckExact(other)) {
        PyDictObject *other_dict = (PyDictObject *)other;
        while (set_next(so, &pos, &entry)) {
            hash = entry->hash;
#ifndef Py_GIL_DISABLED
            if (other_dict->ma_keys->dk_kind != DICT_KEYS_GENERAL &&
                PyValue_IsObject(entry->key) &&
                PyUnicode_CheckExact(PyValue_AsKnownObjectBorrow(entry->key)))
            {
                rv = _PyDict_ContainsValue_KnownHash(other_dict, entry->key, hash);
                assert(rv >= 0);
                if (rv) {
                    continue;
                }
                key = PyValue_DUP(entry->key);
                int add_err = set_add_entry_ex((PySetObject *)result, key, hash, false);
                PyValue_XCLOSE(key);
                if (add_err) {
                    Py_XDECREF(result);
                    return NULL;
                }
                continue;
            }
#endif
            key = PyValue_DUP(entry->key);
            rv = _PyDict_ContainsValue_KnownHash(other_dict, key, hash);
            if (rv < 0) {
                Py_XDECREF(result);
                PyValue_XCLOSE(key);
                return NULL;
            }
            if (!rv) {
                if (set_add_entry_ex((PySetObject *)result, key, hash, false)) {
                    Py_XDECREF(result);
                    PyValue_XCLOSE(key);
                    return NULL;
                }
            }
            PyValue_XCLOSE(key);
        }
        return result;
    }

    /* Iterate over so, checking for common elements in other. */
    while (set_next(so, &pos, &entry)) {
        key = PyValue_DUP(entry->key);
        hash = entry->hash;
        rv = set_contains_entry((PySetObject *)other, key, hash);
        if (rv < 0) {
            Py_XDECREF(result);
            PyValue_XCLOSE(key);
            return NULL;
        }
        if (!rv) {
            if (set_add_entry_ex((PySetObject *)result, key, hash, false)) {
                Py_XDECREF(result);
                PyValue_XCLOSE(key);
                return NULL;
            }
        }
        PyValue_XCLOSE(key);
    }
    return result;
}

/*[clinic input]
@permit_long_summary
set.difference as set_difference_multi
    so: setobject
    *others: array

Return a new set with elements in the set that are not in the others.
[clinic start generated code]*/

static PyValue
set_difference_multi_impl(PySetObject *so, const PyValue *others,
                          Py_ssize_t others_length)
/*[clinic end generated code: output=30fa2648939003dc input=e0fbedbf79d91d4e]*/
{
    Py_ssize_t i;
    PyObject *result, *other;

    if (others_length == 0) {
        return set_copy(PyValue_FromObjectBorrow(so), NULL, 0, NULL);
    }

    int boxed0 = !PyValue_IsObject(others[0]);
    other = boxed0 ? _PyValue_AsObjectAt(others[0], BOX_SITE_PARSER)
                   : PyValue_AsKnownObjectBorrow(others[0]);
    if (other == NULL) {
        return PyValue_NULL;
    }
    Py_BEGIN_CRITICAL_SECTION2(so, other);
    result = set_difference_untracked(so, other);
    Py_END_CRITICAL_SECTION2();
    if (boxed0) {
        Py_DECREF(other);
    }
    if (result == NULL)
        return PyValue_NULL;

    for (i = 1; i < others_length; i++) {
        int boxed = !PyValue_IsObject(others[i]);
        other = boxed ? _PyValue_AsObjectAt(others[i], BOX_SITE_PARSER)
                      : PyValue_AsKnownObjectBorrow(others[i]);
        if (other == NULL) {
            Py_XDECREF((PyObject *)result);
            return PyValue_NULL;
        }
        int rv;
        Py_BEGIN_CRITICAL_SECTION(other);
        rv = set_difference_update_internal((PySetObject *)result, other);
        Py_END_CRITICAL_SECTION();
        if (boxed) {
            Py_DECREF(other);
        }
        if (rv) {
            Py_XDECREF((PyObject *)result);
            return PyValue_NULL;
        }
    }
    set_finish_tracking(result);
    return _PyValue_FromObjectResult(result);
}

static PyObject *
set_sub(PyObject *self, PyObject *other)
{
    if (!PyAnySet_Check(self) || !PyAnySet_Check(other))
        Py_RETURN_NOTIMPLEMENTED;
    PySetObject *so = _PySet_CAST(self);

    PyObject *rv;
    Py_BEGIN_CRITICAL_SECTION2(so, other);
    rv = set_difference_untracked(so, other);
    Py_END_CRITICAL_SECTION2();
    if (rv != NULL) {
        set_finish_tracking(rv);
    }
    return rv;
}

static PyObject *
set_isub(PyObject *self, PyObject *other)
{
    if (!PyAnySet_Check(other))
        Py_RETURN_NOTIMPLEMENTED;
    PySetObject *so = _PySet_CAST(self);

    int rv;
    Py_BEGIN_CRITICAL_SECTION2(so, other);
    rv = set_difference_update_internal(so, other);
    Py_END_CRITICAL_SECTION2();
    if (rv < 0) {
        return NULL;
    }
    return Py_NewRef(so);
}

static int
set_symmetric_difference_update_dict(PySetObject *so, PyObject *other)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(so);
#ifdef Py_DEBUG
    if (!PyFrozenDict_CheckExact(other)) {
        _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(other);
    }
#endif

    PyThreadState *tstate = _PyThreadState_GET();
    Py_ssize_t pos = 0;
    PyValue key;
    Py_hash_t hash;
    int status;
    while ((status = _PyDict_NextValue((PyDictObject *)other, &pos, &key, NULL, &hash)) == 1) {
        int rv = set_discard_entry(so, key, hash);
        if (rv < 0) {
            _PyValue_XCloseDraining(key);
            _PyFinalizerQueue_DrainPending(tstate);
            return -1;
        }
        if (rv == DISCARD_NOTFOUND) {
            if (set_add_entry(so, key, hash)) {
                _PyValue_XCloseDraining(key);
                _PyFinalizerQueue_DrainPending(tstate);
                return -1;
            }
        }
        _PyValue_XCloseDraining(key);
        _PyFinalizerQueue_DrainPending(tstate);
    }
    return status;
}

static int
set_symmetric_difference_update_set_ex(PySetObject *so, PySetObject *other,
                                       bool track)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(so);
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(other);

    PyThreadState *tstate = _PyThreadState_GET();
    Py_ssize_t pos = 0;
    setentry *entry;
    while (set_next(other, &pos, &entry)) {
        PyValue key = PyValue_DUP(entry->key);
        Py_hash_t hash = entry->hash;
        int rv = set_discard_entry(so, key, hash);
        if (rv < 0) {
            _PyValue_XCloseDraining(key);
            _PyFinalizerQueue_DrainPending(tstate);
            return -1;
        }
        if (rv == DISCARD_NOTFOUND) {
            if (set_add_entry_ex(so, key, hash, track)) {
                _PyValue_XCloseDraining(key);
                _PyFinalizerQueue_DrainPending(tstate);
                return -1;
            }
        }
        _PyValue_XCloseDraining(key);
        _PyFinalizerQueue_DrainPending(tstate);
    }
    return 0;
}

/*[clinic input]
@permit_long_summary
set.symmetric_difference_update
    so: setobject
    other: object
    /

Update the set, keeping only elements found in either set, but not in both.
[clinic start generated code]*/

static PyValue
set_symmetric_difference_update_impl(PySetObject *so, PyValueBorrow other)
/*[clinic end generated code: output=a068cd2f63923ca5 input=86a3dddac9bfb15e]*/
{
    if (PyValue_Is(PyValue_FromObjectBorrow(so), other)) {
        return set_clear(PyValue_FromObjectBorrow(so), NULL, 0, NULL);
    }

    // The dict and set types are never inline, so other_object is only
    // non-NULL for an object.
    PyObject *other_object =
        PyValue_IsObject(other) ? PyValue_AsKnownObjectBorrow(other) : NULL;
    int rv;
    if (other_object != NULL && PyDict_CheckExact(other_object)) {
        Py_BEGIN_CRITICAL_SECTION2(so, other_object);
        rv = set_symmetric_difference_update_dict(so, other_object);
        Py_END_CRITICAL_SECTION2();
    }
    else if (other_object != NULL && PyFrozenDict_CheckExact(other_object)) {
        Py_BEGIN_CRITICAL_SECTION(so);
        rv = set_symmetric_difference_update_dict(so, other_object);
        Py_END_CRITICAL_SECTION();
    }
    else if (other_object != NULL && PyAnySet_Check(other_object)) {
        Py_BEGIN_CRITICAL_SECTION2(so, other_object);
        rv = set_symmetric_difference_update_set_ex(
            so, (PySetObject *)other_object, true);
        Py_END_CRITICAL_SECTION2();
    }
    else {
        PyObject *iterable = _PyValue_AsObjectAt(other, BOX_SITE_PARSER);
        if (iterable == NULL) {
            return PyValue_NULL;
        }
        PySetObject *otherset =
            (PySetObject *)make_new_set_basetype(Py_TYPE(so), iterable);
        Py_DECREF(iterable);
        if (otherset == NULL) {
            return PyValue_NULL;
        }

        Py_BEGIN_CRITICAL_SECTION(so);
        rv = set_symmetric_difference_update_set_ex(so, otherset, true);
        Py_END_CRITICAL_SECTION();

        Py_XDECREF((PyObject *)otherset);
    }
    if (rv < 0) {
        return PyValue_NULL;
    }
    return PyValue_None;
}

/*[clinic input]
@permit_long_summary
@critical_section so other
set.symmetric_difference
    so: setobject
    other: object
    /

Return a new set with elements in either the set or other but not both.
[clinic start generated code]*/

static PyValue
set_symmetric_difference_impl(PySetObject *so, PyValueBorrow other)
/*[clinic end generated code: output=0c713f456556055d input=8c29b0be90d47feb]*/
{
    PySetObject *result =
        (PySetObject *)make_new_set_basetype_untracked(Py_TYPE(so), NULL);
    if (result == NULL) {
        return PyValue_NULL;
    }
    PyObject *other_object = _PyValue_AsObjectAt(other, BOX_SITE_PARSER);
    if (other_object == NULL) {
        Py_XDECREF((PyObject *)result);
        return PyValue_NULL;
    }
    int rv = set_update_lock_held_ex(result, other_object, false);
    Py_DECREF(other_object);
    if (rv < 0) {
        Py_XDECREF((PyObject *)result);
        return PyValue_NULL;
    }
    if (set_symmetric_difference_update_set_ex(result, so, false) < 0) {
        Py_XDECREF((PyObject *)result);
        return PyValue_NULL;
    }
    set_finish_tracking((PyObject *)result);
    return _PyValue_FromObjectResult((PyObject *)result);
}

static PyObject *
set_xor(PyObject *self, PyObject *other)
{
    if (!PyAnySet_Check(self) || !PyAnySet_Check(other))
        Py_RETURN_NOTIMPLEMENTED;
    PySetObject *so = _PySet_CAST(self);
    PyValue rv;
    Py_BEGIN_CRITICAL_SECTION2(so, other);
    rv = set_symmetric_difference_impl(so, PyValue_FromObjectBorrow(other));
    Py_END_CRITICAL_SECTION2();
    return set_result_object(rv);
}

static PyObject *
set_ixor(PyObject *self, PyObject *other)
{
    PyValue result;

    if (!PyAnySet_Check(other))
        Py_RETURN_NOTIMPLEMENTED;
    PySetObject *so = _PySet_CAST(self);

    result = set_symmetric_difference_update_impl(
        so, PyValue_FromObjectBorrow(other));
    if (PyValue_IsNull(result))
        return NULL;
    PyValue_CLOSE(result);
    return Py_NewRef(so);
}

/*[clinic input]
@critical_section so other
set.issubset
    so: setobject
    other: object
    /

Report whether another set contains this set.
[clinic start generated code]*/

static PyValue
set_issubset_impl(PySetObject *so, PyValueBorrow other)
/*[clinic end generated code: output=753583dd41829ac2 input=f2a4fd0f2537758b]*/
{
    setentry *entry;
    Py_ssize_t pos = 0;
    int rv;

    if (!(PyValue_IsObject(other) && PyAnySet_Check(PyValue_AsKnownObjectBorrow(other)))) {
        PyObject *other_object = _PyValue_AsObjectAt(other, BOX_SITE_PARSER);
        if (other_object == NULL) {
            return PyValue_NULL;
        }
        PyObject *tmp = set_intersection(so, other_object);
        Py_DECREF(other_object);
        if (tmp == NULL) {
            return PyValue_NULL;
        }
        int result = (PySet_GET_SIZE(tmp) == PySet_GET_SIZE(so));
        Py_XDECREF(tmp);
        if (result < 0) {
            return PyValue_NULL;
        }
        return PyValue_FromBool(result);
    }
    PySetObject *other_set = (PySetObject *)PyValue_AsKnownObjectBorrow(other);
    if (PySet_GET_SIZE(so) > PySet_GET_SIZE(other_set))
        return PyValue_False;

    while (set_next(so, &pos, &entry)) {
        PyValue key = PyValue_DUP(entry->key);
        rv = set_contains_entry(other_set, key, entry->hash);
        PyValue_XCLOSE(key);
        if (rv < 0) {
            return PyValue_NULL;
        }
        if (!rv) {
            return PyValue_False;
        }
    }
    return PyValue_True;
}

/*[clinic input]
@critical_section so other
set.issuperset
    so: setobject
    other: object
    /

Report whether this set contains another set.
[clinic start generated code]*/

static PyValue
set_issuperset_impl(PySetObject *so, PyValueBorrow other)
/*[clinic end generated code: output=aec4a1f47d943e4a input=5f2e1f262e6e4ccc]*/
{
    if ((PyValue_IsObject(other) && PyAnySet_Check(PyValue_AsKnownObjectBorrow(other)))) {
        // Both locks are held by the caller's critical section.
        return set_issubset_impl(
            (PySetObject *)PyValue_AsKnownObjectBorrow(other),
            PyValue_FromObjectBorrow(so));
    }

    PyObject *it = _PyValue_GetIter(other);
    if (it == NULL) {
        return PyValue_NULL;
    }
    for (;;) {
        _PyStatusValue step = _PyValue_IterNext(it);
        if (step.status == PYGEN_ERROR) {
            _PyObject_DecRefDraining(it);
            return PyValue_NULL;
        }
        if (step.status == PYGEN_RETURN) {
            break;
        }
        int rv = set_contains_value(so, step.value);
        _PyValue_XCloseDraining(step.value);
        if (rv < 0) {
            _PyObject_DecRefDraining(it);
            return PyValue_NULL;
        }
        if (!rv) {
            _PyObject_DecRefDraining(it);
            return PyValue_False;
        }
    }
    _PyObject_DecRefDraining(it);
    return PyValue_True;
}

static PyObject *
set_issubset_object(PySetObject *v, PyObject *w)
{
    PyValue rv;
    Py_BEGIN_CRITICAL_SECTION2(v, w);
    rv = set_issubset_impl(v, PyValue_FromObjectBorrow(w));
    Py_END_CRITICAL_SECTION2();
    return set_result_object(rv);
}

static PyObject *
set_issuperset_object(PySetObject *v, PyObject *w)
{
    PyValue rv;
    Py_BEGIN_CRITICAL_SECTION2(v, w);
    rv = set_issuperset_impl(v, PyValue_FromObjectBorrow(w));
    Py_END_CRITICAL_SECTION2();
    return set_result_object(rv);
}

static PyObject *
set_richcompare(PyObject *self, PyObject *w, int op)
{
    PySetObject *v = _PySet_CAST(self);
    PyObject *r1;
    int r2;

    if(!PyAnySet_Check(w))
        Py_RETURN_NOTIMPLEMENTED;

    switch (op) {
    case Py_EQ:
        if (PySet_GET_SIZE(v) != PySet_GET_SIZE(w))
            Py_RETURN_FALSE;
        Py_hash_t v_hash = FT_ATOMIC_LOAD_SSIZE_RELAXED(v->hash);
        Py_hash_t w_hash = FT_ATOMIC_LOAD_SSIZE_RELAXED(((PySetObject *)w)->hash);
        if (v_hash != -1 && w_hash != -1 && v_hash != w_hash)
            Py_RETURN_FALSE;
        return set_issubset_object(v, w);
    case Py_NE:
        r1 = set_richcompare((PyObject*)v, w, Py_EQ);
        if (r1 == NULL)
            return NULL;
        r2 = _PyValue_IsTrue(PyValue_FromObjectBorrow(r1));
        Py_XDECREF(r1);
        if (r2 < 0)
            return NULL;
        return PyBool_FromLong(!r2);
    case Py_LE:
        return set_issubset_object(v, w);
    case Py_GE:
        return set_issuperset_object(v, w);
    case Py_LT:
        if (PySet_GET_SIZE(v) >= PySet_GET_SIZE(w))
            Py_RETURN_FALSE;
        return set_issubset_object(v, w);
    case Py_GT:
        if (PySet_GET_SIZE(v) <= PySet_GET_SIZE(w))
            Py_RETURN_FALSE;
        return set_issuperset_object(v, w);
    }
    Py_RETURN_NOTIMPLEMENTED;
}

/*[clinic input]
@critical_section
set.add
    so: setobject
    object as key: object
    /

Add an element to a set.

This has no effect if the element is already present.
[clinic start generated code]*/

static PyValue
set_add_impl(PySetObject *so, PyValueBorrow key)
/*[clinic end generated code: output=4064977b6c3e09ec input=03baf62cb0e66514]*/
{
    if (_PySet_AddValueTakeRef(so, PyValue_DUP(key)))
        return PyValue_NULL;
    return PyValue_None;
}

#ifndef Py_GIL_DISABLED
/* Direct leaf probe for identity-hashed keys (inline ints and objects whose
 * tp_hash == PyObject_GenericHash, e.g. types, functions, instances): probes
 * so->table without entering set_lookkey(). Falls back to set_contains_entry()
 * only on equal-hash non-identical entries (e.g. 1.0, True, custom __eq__). */
static inline int
set_contains_identity_leaf(PySetObject *so, PyValueBorrow key, Py_hash_t hash)
{
    setentry *table = so->table;
    size_t mask = (size_t)so->mask;
    size_t i = _PyHash_MixIndex(hash) & mask;
    size_t perturb = (size_t)hash;
    while (1) {
        setentry *entry = &table[i];
        int probes = (i + LINEAR_PROBES <= mask) ? LINEAR_PROBES : 0;
        do {
            PyValue ek = entry->key;
            if (PyValue_IsNull(ek)) {
                return 0;
            }
            if (entry->hash == hash) {
                if (!Py_UNLIKELY(!_PyValue_IsSameWord(ek, key))) {
                    return 1;
                }
                return set_contains_entry(so, key, hash);
            }
            entry++;
        } while (probes--);
        perturb >>= PERTURB_SHIFT;
        i = (i * 5 + 1 + perturb) & mask;
    }
}

/* Direct leaf probe for exact-str keys with a known cached hash: avoids
 * set_lookkey()'s frame setup and frozenset dispatch on common string sets. */
static inline int
set_contains_unicode_known_hash(PySetObject *so, PyValueBorrow key,
                                PyObject *ko, Py_hash_t hash)
{
    setentry *table = so->table;
    size_t mask = (size_t)so->mask;
    size_t i = _PyHash_MixIndex(hash) & mask;
    size_t perturb = (size_t)hash;
    while (1) {
        setentry *entry = &table[i];
        int probes = (i + LINEAR_PROBES <= mask) ? LINEAR_PROBES : 0;
        do {
            PyValue ek = entry->key;
            if (PyValue_IsNull(ek)) {
                return 0;
            }
            if (entry->hash == hash) {
                if (_PyValue_IsSameWord(ek, key)) {
                    return 1;
                }
                if (!Py_UNLIKELY(!PyValue_IsPointerSpace(ek))) {
                    PyObject *eo = _PyValue_AsKnownObjectBorrowPointer(ek);
                    if (!Py_UNLIKELY(!PyUnicode_CheckExact(eo))) {
                        if (unicode_eq(eo, ko)) {
                            return 1;
                        }
                        entry++;
                        continue;
                    }
                }
                return set_contains_entry(so, key, hash);
            }
            entry++;
        } while (probes--);
        perturb >>= PERTURB_SHIFT;
        i = (i * 5 + 1 + perturb) & mask;
    }
}
#endif

static Py_NO_INLINE int
(set_contains_borrowed_slow)(PySetObject *so, PyValueBorrow key)
{
    int ascii_rv = set_contains_ascii_try_build_and_hit(so, key);
    if (ascii_rv >= 0) {
        return ascii_rv;
    }

    Py_hash_t hash = -1;
    if (PyValue_IsPointerSpace(key)) {
        PyObject *ko = _PyValue_AsKnownObjectBorrowPointer(key);
        if (PyUnicode_CheckExact(ko)) {
            hash = PyUnstable_Unicode_GET_CACHED_HASH(ko);
#ifndef Py_GIL_DISABLED
            if (!Py_UNLIKELY(hash == -1)) {
                return set_contains_unicode_known_hash(so, key, ko, hash);
            }
#endif
        }
    }
    if (hash == -1) {
        hash = _PyValue_Hash(key);
    }
    if (hash == -1) {
        if (!(PyValue_IsObject(key) && PySet_Check(PyValue_AsKnownObjectBorrow(key)))
            || !PyErr_ExceptionMatches(PyExc_TypeError)) {
            set_unhashable_type(key);
            return -1;
        }
        PyErr_Clear();
        // Note that 'key' could be a set() or frozenset() object.  Unlike most
        // container types, set allows membership testing with a set key, even
        // though it is not hashable.
        PyObject *key_object = PyValue_AsKnownObjectBorrow(key);
        Py_BEGIN_CRITICAL_SECTION(key_object);
        hash = frozenset_hash_impl(key_object);
        Py_END_CRITICAL_SECTION();
    }
    return set_contains_entry(so, key, hash);
}

static inline int
(set_contains_borrowed)(PySetObject *so, PyValueBorrow key)
{
    assert(so);
    int ascii_rv = set_contains_ascii_hit(so, key);
    if (ascii_rv >= 0) {
        return ascii_rv;
    }
#ifndef Py_GIL_DISABLED
    if (PyValue_IsPointerSpace(key)) {
        PyObject *ko = _PyValue_AsKnownObjectBorrowPointer(key);
        if (Py_TYPE(ko)->tp_hash == PyObject_GenericHash) {
            return set_contains_identity_leaf(so, key, _Py_HashPointerInline(ko));
        }
    }
    else if (PyValue_IsInlineInt(key)) {
        return set_contains_identity_leaf(
            so, key, _PyLong_WordHash(PyValue_InlineInt64(key)));
    }
#endif
    return (set_contains_borrowed_slow)(so, key);
}
#define set_contains_borrowed(S, K) \
    (set_contains_borrowed)(S, PyValue_Borrow(K))

int
(_PySet_Contains)(PySetObject *so, PyValueBorrow key)
{
    return set_contains_borrowed(so, key);
}

static int
set_contains_slot(PyObject *self, PyValueBorrow key)
{
    PySetObject *so = _PySet_CAST(self);
    return set_contains_borrowed(so, key);
}
_Py_VALUE_THUNK_CONTAINS(set_contains, set_contains_slot)

/*[clinic input]
@coexist
set.__contains__
    so: setobject
    object as key: object
    /

x.__contains__(y) <==> y in x.
[clinic start generated code]*/

static PyValue
set___contains___impl(PySetObject *so, PyValueBorrow key)
/*[clinic end generated code: output=a2aee974e95e6b5b input=cf4c72db704e4cf0]*/
{
    long result;

    result = set_contains_borrowed(so, key);
    if (result < 0)
        return PyValue_NULL;
    return PyValue_FromBool(result);
}

/*[clinic input]
@coexist
frozenset.__contains__
    so: setobject
    object as key: object
    /

x.__contains__(y) <==> y in x.
[clinic start generated code]*/

static Py_NO_INLINE PyValue
frozenset_contains_slow(PySetObject *so, PyValueBorrow key)
{
    int ascii_rv = set_contains_ascii_try_build_and_hit(so, key);
    if (ascii_rv >= 0) {
        return PyValue_FromBool(ascii_rv);
    }
    Py_hash_t hash = -1;
    if (PyValue_IsPointerSpace(key)) {
        PyObject *ko = _PyValue_AsKnownObjectBorrowPointer(key);
        if (PyUnicode_CheckExact(ko)) {
            hash = PyUnstable_Unicode_GET_CACHED_HASH(ko);
#ifndef Py_GIL_DISABLED
            if (!Py_UNLIKELY(hash == -1)) {
                int r = set_contains_unicode_known_hash(so, key, ko, hash);
                return r < 0 ? PyValue_NULL : PyValue_FromBool(r);
            }
#endif
        }
    }
    if (hash == -1) {
        hash = _PyValue_Hash(key);
    }
    if (hash == -1) {
        if (!(PyValue_IsObject(key) && PySet_Check(PyValue_AsKnownObjectBorrow(key))) || !PyErr_ExceptionMatches(PyExc_TypeError)) {
            set_unhashable_type(key);
            return PyValue_NULL;
        }
        PyErr_Clear();
        PyObject *key_object = PyValue_AsKnownObjectBorrow(key);
        Py_BEGIN_CRITICAL_SECTION(key_object);
        hash = frozenset_hash_impl(key_object);
        Py_END_CRITICAL_SECTION();
    }
    setentry *entry; // unused
    int status = set_do_lookup(so, so->table, so->mask,
                               key, hash, &entry,
                               set_compare_frozenset);
    if (status < 0)
        return PyValue_NULL;
    return PyValue_FromBool(status);
}

static PyValue
frozenset___contains___impl(PySetObject *so, PyValueBorrow key)
/*[clinic end generated code: output=2b5d48a41122b67a input=2f04922a98d8bab7]*/
{
    int ascii_rv = set_contains_ascii_hit(so, key);
    if (ascii_rv >= 0) {
        return PyValue_FromBool(ascii_rv);
    }
#ifndef Py_GIL_DISABLED
    if (PyValue_IsPointerSpace(key)) {
        PyObject *ko = _PyValue_AsKnownObjectBorrowPointer(key);
        if (Py_TYPE(ko)->tp_hash == PyObject_GenericHash) {
            int r = set_contains_identity_leaf(so, key, _Py_HashPointerInline(ko));
            return r < 0 ? PyValue_NULL : PyValue_FromBool(r);
        }
    }
    else if (PyValue_IsInlineInt(key)) {
        int r = set_contains_identity_leaf(
            so, key, _PyLong_WordHash(PyValue_InlineInt64(key)));
        return r < 0 ? PyValue_NULL : PyValue_FromBool(r);
    }
#endif
    return frozenset_contains_slow(so, key);
}

/*[clinic input]
@critical_section
set.remove
    so: setobject
    object as key: object
    /

Remove an element from a set; it must be a member.

If the element is not a member, raise a KeyError.
[clinic start generated code]*/

static PyValue
set_remove_impl(PySetObject *so, PyValueBorrow key)
/*[clinic end generated code: output=7fcdf3d6189cb047 input=893e1cb1df98227a]*/
{
    int rv;

    rv = set_discard_value(so, key);
    if (rv < 0) {
        if (!(PyValue_IsObject(key) && PySet_Check(PyValue_AsKnownObjectBorrow(key))) || !PyErr_ExceptionMatches(PyExc_TypeError))
            return PyValue_NULL;
        PyErr_Clear();
        Py_hash_t hash;
        PyObject *key_object = PyValue_AsKnownObjectBorrow(key);
        Py_BEGIN_CRITICAL_SECTION(key_object);
        hash = frozenset_hash_impl(key_object);
        Py_END_CRITICAL_SECTION();
        rv = set_discard_entry(so, key, hash);
        if (rv < 0)
            return PyValue_NULL;
    }

    if (rv == DISCARD_NOTFOUND) {
        _PyErr_SetKeyErrorValue(key);
        return PyValue_NULL;
    }
    return PyValue_None;
}

/*[clinic input]
@critical_section
set.discard
    so: setobject
    object as key: object
    /

Remove an element from a set if it is a member.

Unlike set.remove(), the discard() method does not raise
an exception when an element is missing from the set.
[clinic start generated code]*/

static PyValue
set_discard_impl(PySetObject *so, PyValueBorrow key)
/*[clinic end generated code: output=2f8df3fed41a07e0 input=861cb7fb69b4def0]*/
{
    int rv;

    rv = set_discard_value(so, key);
    if (rv < 0) {
        if (!(PyValue_IsObject(key) && PySet_Check(PyValue_AsKnownObjectBorrow(key))) || !PyErr_ExceptionMatches(PyExc_TypeError))
            return PyValue_NULL;
        PyErr_Clear();
        Py_hash_t hash;
        PyObject *key_object = PyValue_AsKnownObjectBorrow(key);
        Py_BEGIN_CRITICAL_SECTION(key_object);
        hash = frozenset_hash_impl(key_object);
        Py_END_CRITICAL_SECTION();
        rv = set_discard_entry(so, key, hash);
        if (rv < 0)
            return PyValue_NULL;
    }
    return PyValue_None;
}

/*[clinic input]
@critical_section
set.__reduce__
    so: setobject

Return state information for pickling.
[clinic start generated code]*/

static PyValue
set___reduce___impl(PySetObject *so)
/*[clinic end generated code: output=39ac2ff564fed37f input=59405a4249e82f71]*/
{
    PyObject *keys=NULL, *args=NULL, *result=NULL, *state=NULL;
    int status;

    keys = _PyValue_SequenceList(_PyValue_FromObjectKnown((PyObject *)so));
    if (keys == NULL)
        goto done;
    args = _PyTuple_PackValues(1, (PyValueBorrow[]){PyValue_FromObjectBorrow(keys)});
    if (args == NULL)
        goto done;
    state = _PyObject_GetState((PyObject *)so);
    if (state == NULL)
        goto done;
    result = _PyTuple_PackValues(3, (PyValueBorrow[]){_PyValue_FromObjectKnown(_PyObject_CAST(Py_TYPE(so))), PyValue_FromObjectBorrow(args), PyValue_FromObjectBorrow(state)});
done:
    status = result == NULL ? -1 : 0;
    Py_XDECREF(args);
    Py_XDECREF(keys);
    Py_XDECREF(state);
    if (status < 0) {
        Py_XDECREF(result);
        result = NULL;
    }
    return _PyValue_FromObjectResult(result);
}

/*[clinic input]
@critical_section
set.__sizeof__
    so: setobject

S.__sizeof__() -> size of S in memory, in bytes.
[clinic start generated code]*/

static PyValue
set___sizeof___impl(PySetObject *so)
/*[clinic end generated code: output=82a4ca96ac03d9bb input=09e1a09f168eaa23]*/
{
    size_t res = _PyObject_SIZE(Py_TYPE(so));
    if (so->table != so->smalltable) {
        res += ((size_t)so->mask + 1) * sizeof(setentry);
    }
    // res is an object size, far below INT64_MAX.
    return PyValue_FromInt64((int64_t)res);
}

static int
set_init(PyObject *so, PyObject *args, PyObject *kwds)
{
    PySetObject *self = _PySet_CAST(so);
    PyObject *iterable = NULL;

    if (!_PyArg_NoKeywords("set", kwds))
        return -1;
    if (!PyArg_UnpackTuple(args, Py_TYPE(self)->tp_name, 0, 1, &iterable))
        return -1;

    if (_PyObject_IsUniquelyReferenced((PyObject *)self) && self->fill == 0) {
        self->hash = -1;
        if (iterable == NULL) {
            return 0;
        }
        int rv = set_update_local(self, iterable);
        /* Finish GC tracking on both success and error: self is already
         * published to the caller and may retain elements added before error. */
        set_finish_tracking((PyObject *)self);
        return rv;
    }
    Py_BEGIN_CRITICAL_SECTION(self);
    if (self->fill)
        set_clear_internal_ex((PyObject*)self, true);
    self->hash = -1;
    Py_END_CRITICAL_SECTION();

    if (iterable == NULL)
        return 0;
    return set_update_internal(self, iterable);
}

static PyValue
set_vectorcall(PyThreadState *tstate, PyObject *type, const PyValue *args,
               size_t nargsf, PyObject *kwnames)
{
    assert(PyType_Check(type));

    if (!_PyArg_NoKwnames("set", kwnames)) {
        return PyValue_NULL;
    }

    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    if (!_PyArg_CheckPositional("set", nargs, 0, 1)) {
        return PyValue_NULL;
    }

    PyObject *iterable = NULL;
    if (nargs) {
        iterable = _PyValue_AsObjectAt(PyValue_Borrow(args[0]), BOX_SITE_CALL);
        if (iterable == NULL) {
            return PyValue_NULL;
        }
    }
    PyObject *result = make_new_set(_PyType_CAST(type), iterable);
    Py_XDECREF(iterable);
    return _PyValue_FromObjectResult(result);
}

static PySequenceMethods set_as_sequence = {
    set_len,                            /* sq_length */
    0,                                  /* sq_concat */
    0,                                  /* sq_repeat */
    0,                                  /* sq_item */
    0,                                  /* sq_slice */
    0,                                  /* sq_ass_item */
    0,                                  /* sq_ass_slice */
    set_contains,                       /* sq_contains */
};

/* set object ********************************************************/

static PyMethodDef set_methods[] = {
    SET_ADD_METHODDEF
    SET_CLEAR_METHODDEF
    SET___CONTAINS___METHODDEF
    SET_COPY_METHODDEF
    SET_DISCARD_METHODDEF
    SET_DIFFERENCE_MULTI_METHODDEF
    SET_DIFFERENCE_UPDATE_METHODDEF
    SET_INTERSECTION_MULTI_METHODDEF
    SET_INTERSECTION_UPDATE_MULTI_METHODDEF
    SET_ISDISJOINT_METHODDEF
    SET_ISSUBSET_METHODDEF
    SET_ISSUPERSET_METHODDEF
    SET_POP_METHODDEF
    SET___REDUCE___METHODDEF
    SET_REMOVE_METHODDEF
    SET___SIZEOF___METHODDEF
    SET_SYMMETRIC_DIFFERENCE_METHODDEF
    SET_SYMMETRIC_DIFFERENCE_UPDATE_METHODDEF
    SET_UNION_METHODDEF
    SET_UPDATE_METHODDEF
    {"__class_getitem__", Py_GenericAlias, METH_O|METH_CLASS,
     PyDoc_STR("sets are generic over the type of their elements")},
    {NULL,              NULL}   /* sentinel */
};

static PyNumberMethods set_as_number = {
    0,                                  /*nb_add*/
    set_sub,                            /*nb_subtract*/
    0,                                  /*nb_multiply*/
    0,                                  /*nb_remainder*/
    0,                                  /*nb_divmod*/
    0,                                  /*nb_power*/
    0,                                  /*nb_negative*/
    0,                                  /*nb_positive*/
    0,                                  /*nb_absolute*/
    0,                                  /*nb_bool*/
    0,                                  /*nb_invert*/
    0,                                  /*nb_lshift*/
    0,                                  /*nb_rshift*/
    set_and,                            /*nb_and*/
    set_xor,                            /*nb_xor*/
    set_or,                             /*nb_or*/
    0,                                  /*nb_int*/
    0,                                  /*nb_reserved*/
    0,                                  /*nb_float*/
    0,                                  /*nb_inplace_add*/
    set_isub,                           /*nb_inplace_subtract*/
    0,                                  /*nb_inplace_multiply*/
    0,                                  /*nb_inplace_remainder*/
    0,                                  /*nb_inplace_power*/
    0,                                  /*nb_inplace_lshift*/
    0,                                  /*nb_inplace_rshift*/
    set_iand,                           /*nb_inplace_and*/
    set_ixor,                           /*nb_inplace_xor*/
    set_ior,                            /*nb_inplace_or*/
};

PyDoc_STRVAR(set_doc,
"set(iterable=(), /)\n\
--\n\
\n\
Build an unordered collection of unique elements.");

_Py_VALUE_NOTIMPL_BINARY(set_and_value, set_and)

_Py_VALUE_NOTIMPL_BINARY(set_iand_value, set_iand)

_Py_VALUE_NOTIMPL_BINARY(set_ior_value, set_ior)

_Py_VALUE_NOTIMPL_BINARY(set_isub_value, set_isub)

_Py_VALUE_NOTIMPL_BINARY(set_ixor_value, set_ixor)

_Py_VALUE_NOTIMPL_BINARY(set_or_value, set_or)

_Py_VALUE_NOTIMPL_BINARY(set_sub_value, set_sub)

_Py_VALUE_NOTIMPL_BINARY(set_xor_value, set_xor)

_Py_VALUE_NOTIMPL_RICHCMP(set_richcompare_value, set_richcompare)

PyTypeObject PySet_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "set",                              /* tp_name */
    sizeof(PySetObject),                /* tp_basicsize */
    0,                                  /* tp_itemsize */
    /* methods */
    set_dealloc,                        /* tp_dealloc */
    0,                                  /* tp_vectorcall_offset */
    0,                                  /* tp_getattr */
    0,                                  /* tp_setattr */
    0,                                  /* tp_as_async */
    set_repr,                           /* tp_repr */
    &set_as_number,                     /* tp_as_number */
    &set_as_sequence,                   /* tp_as_sequence */
    0,                                  /* tp_as_mapping */
    PyObject_HashNotImplemented,        /* tp_hash */
    0,                                  /* tp_call */
    0,                                  /* tp_str */
    PyObject_GenericGetAttr,            /* tp_getattro */
    0,                                  /* tp_setattro */
    0,                                  /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC |
        Py_TPFLAGS_BASETYPE |
        _Py_TPFLAGS_MATCH_SELF,         /* tp_flags */
    set_doc,                            /* tp_doc */
    set_traverse,                       /* tp_traverse */
    set_clear_internal,                 /* tp_clear */
    set_richcompare,                    /* tp_richcompare */
    offsetof(PySetObject, weakreflist), /* tp_weaklistoffset */
    set_iter,                           /* tp_iter */
    0,                                  /* tp_iternext */
    set_methods,                        /* tp_methods */
    0,                                  /* tp_members */
    0,                                  /* tp_getset */
    0,                                  /* tp_base */
    0,                                  /* tp_dict */
    0,                                  /* tp_descr_get */
    0,                                  /* tp_descr_set */
    0,                                  /* tp_dictoffset */
    set_init,                           /* tp_init */
    _PyType_AllocNoTrack,               /* tp_alloc */
    set_new,                            /* tp_new */
    PyObject_GC_Del,                    /* tp_free */
    .tp_vectorcall = _PyValue_VectorcallThunk,
    .tp_value_vectorcall = (_Py_valuefunc)set_vectorcall,
    .tp_version_tag = _Py_TYPE_VERSION_SET,
    .tp_value = {
        .contains = _Py_VALUE_SLOT_INIT(contains, set_contains_slot),
        .richcompare = _Py_VALUE_SLOT_INIT(richcompare, set_richcompare_value),
        .nb_subtract = _Py_VALUE_SLOT_INIT(nb_subtract, set_sub_value),
        .nb_and = _Py_VALUE_SLOT_INIT(nb_and, set_and_value),
        .nb_xor = _Py_VALUE_SLOT_INIT(nb_xor, set_xor_value),
        .nb_or = _Py_VALUE_SLOT_INIT(nb_or, set_or_value),
        .nb_inplace_subtract = _Py_VALUE_SLOT_INIT(nb_inplace_subtract, set_isub_value),
        .nb_inplace_and = _Py_VALUE_SLOT_INIT(nb_inplace_and, set_iand_value),
        .nb_inplace_xor = _Py_VALUE_SLOT_INIT(nb_inplace_xor, set_ixor_value),
        .nb_inplace_or = _Py_VALUE_SLOT_INIT(nb_inplace_or, set_ior_value),
    },
};

/* frozenset object ********************************************************/


static PyMethodDef frozenset_methods[] = {
    FROZENSET___CONTAINS___METHODDEF
    FROZENSET_COPY_METHODDEF
    SET_DIFFERENCE_MULTI_METHODDEF
    SET_INTERSECTION_MULTI_METHODDEF
    SET_ISDISJOINT_METHODDEF
    SET_ISSUBSET_METHODDEF
    SET_ISSUPERSET_METHODDEF
    SET___REDUCE___METHODDEF
    SET___SIZEOF___METHODDEF
    SET_SYMMETRIC_DIFFERENCE_METHODDEF
    SET_UNION_METHODDEF
    {"__class_getitem__", Py_GenericAlias, METH_O|METH_CLASS,
     PyDoc_STR("frozensets are generic over the type of their elements")},
    {NULL,              NULL}   /* sentinel */
};

static PyNumberMethods frozenset_as_number = {
    0,                                  /*nb_add*/
    set_sub,                            /*nb_subtract*/
    0,                                  /*nb_multiply*/
    0,                                  /*nb_remainder*/
    0,                                  /*nb_divmod*/
    0,                                  /*nb_power*/
    0,                                  /*nb_negative*/
    0,                                  /*nb_positive*/
    0,                                  /*nb_absolute*/
    0,                                  /*nb_bool*/
    0,                                  /*nb_invert*/
    0,                                  /*nb_lshift*/
    0,                                  /*nb_rshift*/
    set_and,                            /*nb_and*/
    set_xor,                            /*nb_xor*/
    set_or,                             /*nb_or*/
};

PyDoc_STRVAR(frozenset_doc,
"frozenset(iterable=(), /)\n\
--\n\
\n\
Build an immutable unordered collection of unique elements.");

PyTypeObject PyFrozenSet_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "frozenset",                        /* tp_name */
    sizeof(PySetObject),                /* tp_basicsize */
    0,                                  /* tp_itemsize */
    /* methods */
    set_dealloc,                        /* tp_dealloc */
    0,                                  /* tp_vectorcall_offset */
    0,                                  /* tp_getattr */
    0,                                  /* tp_setattr */
    0,                                  /* tp_as_async */
    set_repr,                           /* tp_repr */
    &frozenset_as_number,               /* tp_as_number */
    &set_as_sequence,                   /* tp_as_sequence */
    0,                                  /* tp_as_mapping */
    frozenset_hash,                     /* tp_hash */
    0,                                  /* tp_call */
    0,                                  /* tp_str */
    PyObject_GenericGetAttr,            /* tp_getattro */
    0,                                  /* tp_setattro */
    0,                                  /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC |
        Py_TPFLAGS_BASETYPE |
        _Py_TPFLAGS_MATCH_SELF,         /* tp_flags */
    frozenset_doc,                      /* tp_doc */
    set_traverse,                       /* tp_traverse */
    set_clear_internal,                 /* tp_clear */
    set_richcompare,                    /* tp_richcompare */
    offsetof(PySetObject, weakreflist), /* tp_weaklistoffset */
    set_iter,                           /* tp_iter */
    0,                                  /* tp_iternext */
    frozenset_methods,                  /* tp_methods */
    0,                                  /* tp_members */
    0,                                  /* tp_getset */
    0,                                  /* tp_base */
    0,                                  /* tp_dict */
    0,                                  /* tp_descr_get */
    0,                                  /* tp_descr_set */
    0,                                  /* tp_dictoffset */
    0,                                  /* tp_init */
    _PyType_AllocNoTrack,               /* tp_alloc */
    frozenset_new,                      /* tp_new */
    PyObject_GC_Del,                    /* tp_free */
    .tp_vectorcall = _PyValue_VectorcallThunk,
    .tp_value_vectorcall = (_Py_valuefunc)frozenset_vectorcall,
    .tp_version_tag = _Py_TYPE_VERSION_FROZEN_SET,
    .tp_value = {
        .contains = _Py_VALUE_SLOT_INIT(contains, set_contains_slot),
        .richcompare = _Py_VALUE_SLOT_INIT(richcompare, set_richcompare_value),
        .nb_subtract = _Py_VALUE_SLOT_INIT(nb_subtract, set_sub_value),
        .nb_and = _Py_VALUE_SLOT_INIT(nb_and, set_and_value),
        .nb_xor = _Py_VALUE_SLOT_INIT(nb_xor, set_xor_value),
        .nb_or = _Py_VALUE_SLOT_INIT(nb_or, set_or_value),
    },
};


/***** C API functions *************************************************/

PyObject *
PySet_New(PyObject *iterable)
{
    return make_new_set(&PySet_Type, iterable);
}

PyObject *
PyFrozenSet_New(PyObject *iterable)
{
    PyObject *result = make_new_set(&PyFrozenSet_Type, iterable);
    if (result != NULL) {
        _PyFrozenSet_MaybeUntrack(result);
    }
    return result;
}

Py_ssize_t
PySet_Size(PyObject *anyset)
{
    if (!PyAnySet_Check(anyset)) {
        PyErr_BadInternalCall();
        return -1;
    }
    return set_len(anyset);
}

int
PySet_Clear(PyObject *set)
{
    if (!PySet_Check(set)) {
        PyErr_BadInternalCall();
        return -1;
    }
    return set_clear_internal(set);
}

void
_PySet_ClearInternal(PySetObject *so)
{
    (void)set_clear_internal((PyObject*)so);
}

int
PySet_Contains(PyObject *anyset, PyObject *key)
{
    if (!PyAnySet_Check(anyset)) {
        PyErr_BadInternalCall();
        return -1;
    }

    return set_contains_key((PySetObject *)anyset, key);
}

int
(_PySet_ContainsValue)(PySetObject *so, PyValueBorrow key)
{
    assert(PyAnySet_Check(so));
    return set_contains_value(so, key);
}

int
(PySet_ContainsValue)(PyObject *anyset, PyValueBorrow key)
{
    if (!PyAnySet_Check(anyset)) {
        PyErr_BadInternalCall();
        return -1;
    }
    return _PySet_ContainsValue((PySetObject *)anyset, key);
}

int
(_PySet_DiscardValue)(PySetObject *so, PyValueBorrow key)
{
    assert(PySet_Check(so));
    return set_discard_value(so, key);
}

/* For a set (never a frozenset): the frozenset case of PySet_AddValue() is the
   build-time fill of a unique frozenset, which needs the checked entry. */
int
(_PySet_AddValue)(PySetObject *so, PyValueBorrow key)
{
    assert(PySet_Check(so));
    return _PySet_AddValueTakeRef(so, PyValue_DUP(key));
}

int
(PySet_DiscardValue)(PyObject *set, PyValueBorrow key)
{
    if (!PySet_Check(set)) {
        PyErr_BadInternalCall();
        return -1;
    }
    return _PySet_DiscardValue((PySetObject *)set, key);
}

int
(PySet_AddValue)(PyObject *anyset, PyValueBorrow key)
{
    if (!PySet_Check(anyset) &&
        !(PyFrozenSet_Check(anyset) && _PyObject_IsUniquelyReferenced(anyset))) {
        PyErr_BadInternalCall();
        return -1;
    }
    if (PyFrozenSet_CheckExact(anyset) && !PyObject_GC_IsTracked(anyset) &&
        PyValue_IsObject(key) &&
        PyObject_GC_IsTracked(PyValue_AsKnownObjectBorrow(key))) {
        _PyObject_GC_TrackAndCount(anyset);
    }
    return _PySet_AddValueTakeRef((PySetObject *)anyset, PyValue_DUP(key));
}

PyValue
PySet_PopValue(PyObject *set)
{
    if (!PySet_Check(set)) {
        PyErr_BadInternalCall();
        return PyValue_NULL;
    }
    return set_pop_value((PySetObject *)set);
}

int
PySet_Discard(PyObject *set, PyObject *key)
{
    if (!PySet_Check(set)) {
        PyErr_BadInternalCall();
        return -1;
    }

    int rv;
    Py_BEGIN_CRITICAL_SECTION(set);
    rv = set_discard_key((PySetObject *)set, key);
    Py_END_CRITICAL_SECTION();
    return rv;
}

int
PySet_Add(PyObject *anyset, PyObject *key)
{
    if (PySet_Check(anyset)) {
        PySetObject *so = (PySetObject *)anyset;
        if (key != NULL && PyUnicode_CheckExact(key)) {
            Py_hash_t hash = PyUnstable_Unicode_GET_CACHED_HASH(key);
            if (Py_UNLIKELY(hash == -1)) {
                hash = PyUnicode_Type.tp_hash(key);
            }
            int rv;
            Py_BEGIN_CRITICAL_SECTION(anyset);
            rv = set_add_entry_takeref(so, PyValue_DUP(_PyValue_PointerBorrow(key)), hash);
            Py_END_CRITICAL_SECTION();
            return rv;
        }
        PyValueBorrow kv = PyValue_FromObjectBorrow(key);
        int rv;
        Py_BEGIN_CRITICAL_SECTION(anyset);
        rv = set_add_value_takeref_status(so, PyValue_XDUP(kv));
        Py_END_CRITICAL_SECTION();
        if (rv < 0) {
            return -1;
        }
        /* Only a newly inserted entry would have taken a reference to key in
         * object-backed sets; duplicate hits (rv == 0) never owned key. */
        if (rv > 0 && _PyBorrow_PinIfInline(key, kv) < 0) {
            return -1;
        }
        return 0;
    }

    if (PyFrozenSet_Check(anyset) && _PyObject_IsUniquelyReferenced(anyset)) {
        // We can only change frozensets if they are uniquely referenced. The
        // API limits the usage of `PySet_Add` to "fill in the values of brand
        // new frozensets before they are exposed to other code". In this case,
        // this can be done without a lock.
        // Since another key is added to the set, we must track the frozenset
        // if needed.
        if (PyFrozenSet_CheckExact(anyset) && !PyObject_GC_IsTracked(anyset) && PyObject_GC_IsTracked(key)) {
            _PyObject_GC_TrackAndCount(anyset);
        }
        PyValueBorrow kv = PyValue_FromObjectBorrow(key);
        int rv = set_add_value_takeref_status((PySetObject *)anyset, PyValue_XDUP(kv));
        if (rv < 0) {
            return -1;
        }
        if (rv > 0 && _PyBorrow_PinIfInline(key, kv) < 0) {
            return -1;
        }
        return 0;
    }

    PyErr_BadInternalCall();
    return -1;
}

int
_PySet_NextValue(PySetObject *set, Py_ssize_t *pos, PyValue *key, Py_hash_t *hash)
{
    assert(PyAnySet_Check(set));
    *key = PyValue_NULL;
    setentry *entry;
    if (!set_next(set, pos, &entry)) {
        return 0;
    }
    *key = PyValue_DUP(entry->key);
    if (hash != NULL) {
        *hash = entry->hash;
    }
    return 1;
}

int
_PySet_NextBorrowed(PyObject *set, Py_ssize_t *pos, PyValueBorrow *key)
{
    assert(PyAnySet_Check(set));
    setentry *entry;
    if (!set_next((PySetObject *)set, pos, &entry)) {
        return 0;
    }
    *key = PyValue_Borrow(entry->key);
    return 1;
}

int
_PySet_NextEntryRef(PyObject *set, Py_ssize_t *pos, PyObject **key, Py_hash_t *hash)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(set);
    if (!PyAnySet_Check(set)) {
        PyErr_BadInternalCall();
        return -1;
    }
    PyValue value;
    Py_hash_t saved_hash;
    int status = _PySet_NextValue((PySetObject *)set, pos, &value, &saved_hash);
    if (status != 1) {
        return status;
    }
    /* A failed box consumes the entry, as in the set iterator. */
    PyObject *boxed = _PyValue_THUNK_EXIT(value, BOX_SITE_SET);
    if (boxed == NULL) {
        return -1;
    }
    *key = boxed;
    *hash = saved_hash;
    return 1;
}

PyObject *
PySet_Pop(PyObject *set)
{
    if (!PySet_Check(set)) {
        PyErr_BadInternalCall();
        return NULL;
    }
    return set_result_object(
        set_pop(PyValue_FromObjectBorrow(set), NULL, 0, NULL));
}

int
_PySet_Update(PyObject *set, PyObject *iterable)
{
    if (!PySet_Check(set)) {
        PyErr_BadInternalCall();
        return -1;
    }
    return set_update_internal((PySetObject *)set, iterable);
}

/* Exported for the gdb plugin's benefit. */
PyObject *_PySet_Dummy = &_dummy_struct;

/***** Dummy Struct  *************************************************/

static PyObject *
dummy_repr(PyObject *op)
{
    return PyUnicode_FromString("<dummy key>");
}

static void _Py_NO_RETURN
dummy_dealloc(PyObject* ignore)
{
    Py_FatalError("deallocating <dummy key>");
}

static PyTypeObject _PySetDummy_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "<dummy key> type",
    0,
    0,
    dummy_dealloc,      /*tp_dealloc*/ /*never called*/
    0,                  /*tp_vectorcall_offset*/
    0,                  /*tp_getattr*/
    0,                  /*tp_setattr*/
    0,                  /*tp_as_async*/
    dummy_repr,         /*tp_repr*/
    0,                  /*tp_as_number*/
    0,                  /*tp_as_sequence*/
    0,                  /*tp_as_mapping*/
    0,                  /*tp_hash */
    0,                  /*tp_call */
    0,                  /*tp_str */
    0,                  /*tp_getattro */
    0,                  /*tp_setattro */
    0,                  /*tp_as_buffer */
    Py_TPFLAGS_DEFAULT, /*tp_flags */
};

static PyObject _dummy_struct = _PyObject_HEAD_INIT(&_PySetDummy_Type);
