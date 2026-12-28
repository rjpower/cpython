/* Dictionary object implementation using a hash table */

/* The distribution includes a separate file, Objects/dictnotes.txt,
   describing explorations into dictionary design and optimization.
   It covers typical dictionary use patterns, the parameters for
   tuning dictionaries, and several ideas for possible optimizations.
*/

/* PyDictKeysObject

This implements the dictionary's hashtable.

As of Python 3.6, this is compact and ordered. Basic idea is described here:
* https://mail.python.org/pipermail/python-dev/2012-December/123028.html
* https://morepypy.blogspot.com/2015/01/faster-more-memory-efficient-and-more.html

layout:

+---------------------+
| dk_refcnt           |
| dk_log2_size        |
| dk_log2_index_bytes |
| dk_kind             |
| dk_version          |
| dk_usable           |
| dk_nentries         |
+---------------------+
| dk_indices[]        |
|                     |
+---------------------+
| dk_entries[]        |
|                     |
+---------------------+

dk_indices is actual hashtable.  It holds index in entries, or DKIX_EMPTY(-1)
or DKIX_DUMMY(-2).
Size of indices is dk_size.  Type of each index in indices varies with dk_size:

* int8  for          dk_size <= 128
* int16 for 256   <= dk_size <= 2**15
* int32 for 2**16 <= dk_size <= 2**31
* int64 for 2**32 <= dk_size

dk_entries is array of PyDictKeyEntry when dk_kind == DICT_KEYS_GENERAL or
PyDictUnicodeEntry otherwise. Its length is USABLE_FRACTION(dk_size).

NOTE: Since negative value is used for DKIX_EMPTY and DKIX_DUMMY, type of
dk_indices entry is signed integer and int16 is used for table which
dk_size == 256.
*/


/*
The DictObject can be in one of two forms.

Either:
  A combined table:
    ma_values == NULL, dk_refcnt == 1.
    Values are stored in the me_value field of the PyDictKeyEntry.
Or:
  A split table:
    ma_values != NULL, dk_refcnt >= 1
    Values are stored in the ma_values array.
    Only string (unicode) keys are allowed.

There are four kinds of slots in the table (slot is index, and
DK_ENTRIES(keys)[index] if index >= 0):

1. Unused.  index == DKIX_EMPTY
   Does not hold an active (key, value) pair now and never did.  Unused can
   transition to Active upon key insertion.  This is each slot's initial state.

2. Active.  index >= 0, me_key != NULL and me_value != NULL
   Holds an active (key, value) pair.  Active can transition to Dummy or
   Pending upon key deletion (for combined and split tables respectively).
   This is the only case in which me_value != NULL.

3. Dummy.  index == DKIX_DUMMY  (combined only)
   Previously held an active (key, value) pair, but that was deleted and an
   active pair has not yet overwritten the slot.  Dummy can transition to
   Active upon key insertion.  Dummy slots cannot be made Unused again
   else the probe sequence in case of collision would have no way to know
   they were once active.
   In free-threaded builds dummy slots are not re-used to allow lock-free
   lookups to proceed safely.

4. Pending. index >= 0, key != NULL, and value == NULL  (split only)
   Not yet inserted in split-table.
*/

/*
Preserving insertion order

It's simple for combined table.  Since dk_entries is mostly append only, we can
get insertion order by just iterating dk_entries.

One exception is .popitem().  It removes last item in dk_entries and decrement
dk_nentries to achieve amortized O(1).  Since there are DKIX_DUMMY remains in
dk_indices, we can't increment dk_usable even though dk_nentries is
decremented.

To preserve the order in a split table, a bit vector is used to record the
insertion order. When a key is inserted the bit vector is shifted up by 4 bits
and the index of the key is stored in the low 4 bits.
As a consequence of this, split keys have a maximum size of 16.
*/

/* PyDict_MINSIZE is the starting size for any new dict.
 * 8 allows dicts with no more than 5 active entries; experiments suggested
 * this suffices for the majority of dicts (consisting mostly of usually-small
 * dicts created to pass keyword arguments).
 * Making this 8, rather than 4 reduces the number of resizes for most
 * dictionaries, without any significant extra memory use.
 */
#define PyDict_LOG_MINSIZE 3
#define PyDict_MINSIZE 8

#include "Python.h"
#include "pycore_bitutils.h"      // _Py_bit_length
#include "pycore_borrow.h"        // _PyValue_BorrowAsObject()
#include "pycore_bytesobject.h"   // _PyBytes_GET_CACHED_HASH()
#include "pycore_call.h"          // _PyObject_CallNoArgs()
#include "pycore_ceval.h"         // _PyEval_GetBuiltin()
#include "pycore_code.h"          // stats
#include "pycore_critical_section.h" // Py_BEGIN_CRITICAL_SECTION, Py_END_CRITICAL_SECTION
#include "pycore_dict.h"          // export _PyDict_SizeOf()
#include "pycore_freelist.h"      // _PyFreeListState_GET()
#include "pycore_gc.h"            // _PyObject_GC_IS_TRACKED()
#include "pycore_long_value.h"    // _PyLong_ValueHash()
#include "pycore_list.h"          // PyList_GET_VALUE()
#include "pycore_object.h"        // _PyObject_GC_TRACK(), _PyDebugAllocatorStats()
#include "pycore_pyatomic_ft_wrappers.h" // FT_ATOMIC_LOAD_SSIZE_RELAXED
#include "pycore_pyerrors.h"      // _PyErr_GetRaisedException()
#include "pycore_pyhash.h"        // _PyHash_MixIndex()
#include "pycore_pystate.h"       // _PyThreadState_GET()
#include "pycore_setobject.h"     // _PySet_NextEntry()
#include "pycore_finalizer_queue.h" // _PyFinalizerQueue_DrainPending(), _PyObject_XDecRefDraining(), _PyValue_XCloseDraining()
#include "pycore_value_ops.h"
#include "pycore_tuple.h"         // _PyTuple_Recycle()
#include "pycore_unicodeobject.h" // _PyUnicode_InternImmortal()
#include "pycore_value_api.h"     // _PyValue_AsObjectAt()
#include "pycore_value_call.h"    // _PyValue_CallOneArg()
#include "pycore_value_slots.h"   // _PyValue_THUNK_EXIT()

#include "stringlib/eq.h"                // unicode_eq()
#include <stdbool.h>

// Forward declarations
static PyObject* frozendict_new(PyTypeObject *type, PyObject *args,
                                PyObject *kwds);
static PyObject* frozendict_new_untracked(PyTypeObject *type);
static PyObject* dict_new(PyTypeObject *type, PyObject *args, PyObject *kwds);
static PyObject* dict_new_untracked(PyTypeObject *type);
static int dict_merge(PyObject *a, PyObject *b, int override, PyObject **dupkey);
static int dict_contains(PyObject *op, PyObject *key);
static int dict_merge_from_seq2(PyObject *d, PyObject *seq2, int override);


/*[clinic input]
value_emission
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=eb7b17088bfd7215]*/

/*[clinic input]
class dict "PyDictObject *" "&PyDict_Type"
class frozendict "PyFrozenDictObject *" "&PyFrozenDict_Type"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=5dfa93bac68e7c54]*/


/*
To ensure the lookup algorithm terminates, there must be at least one Unused
slot (NULL key) in the table.
To avoid slowing down lookups on a near-full table, we resize the table when
it's USABLE_FRACTION (currently two-thirds) full.
*/


#define ASSERT_DICT_LOCKED(op)
#define ASSERT_WORLD_STOPPED_OR_DICT_LOCKED(op)
#define ASSERT_WORLD_STOPPED_OR_OBJ_LOCKED(op)
#define LOCK_KEYS(keys)
#define UNLOCK_KEYS(keys)
#define ASSERT_KEYS_LOCKED(keys)
#define LOAD_SHARED_KEY(key) key
#define STORE_SHARED_KEY(key, value) key = value
#define INCREF_KEYS(dk)  dk->dk_refcnt++
#define DECREF_KEYS(dk)  dk->dk_refcnt--
#define LOAD_KEYS_NENTRIES(keys) keys->dk_nentries
#define INCREF_KEYS_FT(dk)
#define DECREF_KEYS_FT(dk, shared)
#define LOCK_KEYS_IF_SPLIT(keys, kind)
#define UNLOCK_KEYS_IF_SPLIT(keys, kind)
#define IS_DICT_SHARED(mp) (false)
#define SET_DICT_SHARED(mp)
#define LOAD_INDEX(keys, size, idx) ((const int##size##_t*)(keys->dk_indices))[idx]
#define STORE_INDEX(keys, size, idx, value) ((int##size##_t*)(keys->dk_indices))[idx] = (int##size##_t)value

static inline void split_keys_entry_added(PyDictKeysObject *keys)
{
    keys->dk_usable--;
    keys->dk_nentries++;
}

static inline void
set_keys(PyDictObject *mp, PyDictKeysObject *keys)
{
    mp->ma_keys = keys;
}

static inline void
set_values(PyDictObject *mp, PyDictValues *values)
{
    mp->ma_values = values;
}

static inline Py_ssize_t
load_keys_nentries(PyDictObject *mp)
{
    return mp->ma_keys->dk_nentries;
}



#ifndef NDEBUG
// Check if it's possible to modify a dictionary.
// Usage: assert(can_modify_dict(mp)).
static inline int
can_modify_dict(PyDictObject *mp)
{
    if (PyFrozenDict_Check(mp)) {
        // gh-151722: A frozendict must not be tracked by the GC
        // when it's being modified.
        assert(!_PyObject_GC_IS_TRACKED(mp));

        // No locking required to modify a newly created frozendict
        // since it's only accessible from the current thread.
        assert(PyUnstable_Object_IsUniquelyReferenced(_PyObject_CAST(mp)));
    }
    else {
        // Locking is only required if the dictionary is not
        // uniquely referenced.
        ASSERT_DICT_LOCKED(mp);
    }
    return 1;
}
#endif

#define _PyAnyDict_CAST(op) \
    (assert(PyAnyDict_Check(op)), _Py_CAST(PyDictObject*, op))

#define GET_USED(ep) FT_ATOMIC_LOAD_SSIZE_RELAXED((ep)->ma_used)

#define STORE_KEY(ep, key) FT_ATOMIC_STORE_PTR_RELEASE((ep)->me_key, key)
#define STORE_VALUE(ep, value) FT_ATOMIC_STORE_PTR_RELEASE((ep)->me_value, value)
#define STORE_SPLIT_VALUE(mp, idx, value) FT_ATOMIC_STORE_PTR_RELEASE(mp->ma_values->values[idx], value)
#define STORE_HASH(ep, hash) FT_ATOMIC_STORE_SSIZE_RELAXED((ep)->me_hash, hash)
#define STORE_KEYS_USABLE(keys, usable) FT_ATOMIC_STORE_INT_RELAXED((keys)->dk_usable, (int32_t)(usable))
#define STORE_KEYS_NENTRIES(keys, nentries) FT_ATOMIC_STORE_SSIZE_RELAXED(keys->dk_nentries, nentries)
#define STORE_USED(mp, used) FT_ATOMIC_STORE_SSIZE_RELAXED(mp->ma_used, used)

#ifdef _Py_NO_GC_HEAD
static Py_NO_INLINE _Py_COLD_FUNCTION void
dict_maintain_tracking_value_slow(PyDictObject *mp, PyValueBorrow value)
{
    if (PyDict_CheckExact(mp) && _PyGC_ValueMayBeTracked(value)) {
        _PyObject_GC_TrackAndCount((PyObject *)mp);
    }
}

static Py_NO_INLINE _Py_COLD_FUNCTION void
dict_maintain_tracking_slow(PyDictObject *mp, PyValueBorrow key,
                            PyValueBorrow value)
{
    if (PyDict_CheckExact(mp) &&
        (_PyGC_ValueMayBeTracked(value) || _PyGC_ValueMayBeTracked(key)))
    {
        _PyObject_GC_TrackAndCount((PyObject *)mp);
    }
}
#endif

static inline void
dict_maintain_tracking_value(PyDictObject *mp, PyValueBorrow value)
{
#ifdef _Py_NO_GC_HEAD
    if (Py_UNLIKELY(!_PyObject_GC_IS_TRACKED(mp)) &&
        PyValue_RefcountOnObject(value) &&
        Py_UNLIKELY((PyValue_AsKnownObjectBorrow(value)->ob_flags & _Py_OBJ_HAVE_GC) != 0))
    {
        dict_maintain_tracking_value_slow(mp, value);
    }
#else
    (void)mp;
    (void)value;
#endif
}

static inline void
dict_maintain_tracking(PyDictObject *mp, PyValueBorrow key, PyValueBorrow value)
{
#ifdef _Py_NO_GC_HEAD
    if (Py_UNLIKELY(!_PyObject_GC_IS_TRACKED(mp))) {
        if ((PyValue_RefcountOnObject(value) &&
             (PyValue_AsKnownObjectBorrow(value)->ob_flags & _Py_OBJ_HAVE_GC) != 0) ||
            (PyValue_RefcountOnObject(key) &&
             (PyValue_AsKnownObjectBorrow(key)->ob_flags & _Py_OBJ_HAVE_GC) != 0))
        {
            dict_maintain_tracking_slow(mp, key, value);
        }
    }
#else
    (void)mp;
    (void)key;
    (void)value;
#endif
}

#define PERTURB_SHIFT 5


#define value_is_exact_unicode(V) (value_is_exact_unicode)(PyValue_Borrow(V))
static inline int
(value_is_exact_unicode)(PyValueBorrow value)
{
    return PyValue_IsObject(value) &&
           PyUnicode_CheckExact(PyValue_AsKnownObjectBorrow(value));
}

/* A proven Unicode key is already canonical. Transfer its existing owner
   when a combined table changes from Unicode metadata to generic values. */
static inline PyValue
dict_take_unicode_key(PyObject *key)
{
    assert(PyUnicode_CheckExact(key));
    return PyValue_PrepareOwned(key);
}

/*
Major subtleties ahead:  Most hash schemes depend on having a "good" hash
function, in the sense of simulating randomness.  Python doesn't:  its most
important hash functions (for ints) are very regular in common
cases:

  >>>[hash(i) for i in range(4)]
  [0, 1, 2, 3]

This isn't necessarily bad!  To the contrary, in a table of size 2**i, taking
the low-order i bits as the initial table index is extremely fast, and there
are no collisions at all for dicts indexed by a contiguous range of ints. So
this gives better-than-random behavior in common cases, and that's very
desirable.

OTOH, when collisions occur, the tendency to fill contiguous slices of the
hash table makes a good collision resolution strategy crucial.  Taking only
the last i bits of the hash code is also vulnerable:  for example, consider
the list [i << 16 for i in range(20000)] as a set of keys.  Since ints are
their own hash codes, and this fits in a dict of size 2**15, the last 15 bits
 of every hash code are all 0:  they *all* map to the same table index.

But catering to unusual cases should not slow the usual ones, so we just take
the last i bits anyway.  It's up to collision resolution to do the rest.  If
we *usually* find the key we're looking for on the first try (and, it turns
out, we usually do -- the table load factor is kept under 2/3, so the odds
are solidly in our favor), then it makes best sense to keep the initial index
computation dirt cheap.

The first half of collision resolution is to visit table indices via this
recurrence:

    j = ((5*j) + 1) mod 2**i

For any initial j in range(2**i), repeating that 2**i times generates each
int in range(2**i) exactly once (see any text on random-number generation for
proof).  By itself, this doesn't help much:  like linear probing (setting
j += 1, or j -= 1, on each loop trip), it scans the table entries in a fixed
order.  This would be bad, except that's not the only thing we do, and it's
actually *good* in the common cases where hash keys are consecutive.  In an
example that's really too small to make this entirely clear, for a table of
size 2**3 the order of indices is:

    0 -> 1 -> 6 -> 7 -> 4 -> 5 -> 2 -> 3 -> 0 [and here it's repeating]

If two things come in at index 5, the first place we look after is index 2,
not 6, so if another comes in at index 6 the collision at 5 didn't hurt it.
Linear probing is deadly in this case because there the fixed probe order
is the *same* as the order consecutive keys are likely to arrive.  But it's
extremely unlikely hash codes will follow a 5*j+1 recurrence by accident,
and certain that consecutive hash codes do not.

The other half of the strategy is to get the other bits of the hash code
into play.  This is done by initializing a (unsigned) vrbl "perturb" to the
full hash code, and changing the recurrence to:

    perturb >>= PERTURB_SHIFT;
    j = (5*j) + 1 + perturb;
    use j % 2**i as the next table index;

Now the probe sequence depends (eventually) on every bit in the hash code,
and the pseudo-scrambling property of recurring on 5*j+1 is more valuable,
because it quickly magnifies small differences in the bits that didn't affect
the initial index.  Note that because perturb is unsigned, if the recurrence
is executed often enough perturb eventually becomes and remains 0.  At that
point (very rarely reached) the recurrence is on (just) 5*j+1 again, and
that's certain to find an empty slot eventually (since it generates every int
in range(2**i), and we make sure there's always at least one empty slot).

Selecting a good value for PERTURB_SHIFT is a balancing act.  You want it
small so that the high bits of the hash code continue to affect the probe
sequence across iterations; but you want it large so that in really bad cases
the high-order hash bits have an effect on early iterations.  5 was "the
best" in minimizing total collisions across experiments Tim Peters ran (on
both normal and pathological cases), but 4 and 6 weren't significantly worse.

Historical: Reimer Behrends contributed the idea of using a polynomial-based
approach, using repeated multiplication by x in GF(2**n) where an irreducible
polynomial for each table size was chosen such that x was a primitive root.
Christian Tismer later extended that to use division by x instead, as an
efficient way to get the high bits of the hash code into play.  This scheme
also gave excellent collision statistics, but was more expensive:  two
if-tests were required inside the loop; computing "the next" index took about
the same number of operations but without as much potential parallelism
(e.g., computing 5*j can go on at the same time as computing 1+perturb in the
above, and then shifting perturb can be done while the table index is being
masked); and the PyDictObject struct required a member to hold the table's
polynomial.  In Tim's experiments the current scheme ran faster, produced
equally good collision statistics, needed less code & used less memory.

*/

static int dictresize(PyDictObject *mp, uint8_t log_newsize, int unicode);

static PyObject* dict_iter(PyObject *dict);

static int
setitem_lock_held(PyDictObject *mp, PyObject *key, PyObject *value);

static int (dict_setdefault_value_lock_held)(PyDictObject *, PyValueBorrow,
                                           PyValueBorrow, Py_hash_t,
                                           PyValue *);
#define dict_setdefault_value_lock_held(V0, V1, V2, V3, V4) \
    (dict_setdefault_value_lock_held)(V0, PyValue_Borrow(V1), \
                                      PyValue_Borrow(V2), V3, V4)

#ifndef NDEBUG
static int _PyObject_InlineValuesConsistencyCheck(PyObject *obj);
#endif

#include "clinic/dictobject.c.h"


static inline Py_hash_t
unicode_get_hash(PyObject *o)
{
    return PyUnstable_Unicode_GET_CACHED_HASH(o);
}

/* Print summary info about the state of the optimized allocator */
void
_PyDict_DebugMallocStats(FILE *out)
{
    _PyDebugAllocatorStats(out, "free PyDictObject",
                           _Py_FREELIST_SIZE(dicts),
                           _PyType_PreHeaderSize(&PyDict_Type) + sizeof(PyDictObject));
    _PyDebugAllocatorStats(out, "free PyDictKeysObject",
                           _Py_FREELIST_SIZE(dictkeys),
                           sizeof(PyDictKeysObject));
}

#define DK_MASK(dk) (DK_SIZE(dk)-1)

static inline size_t
dict_initial_index(const PyDictKeysObject *dk, Py_hash_t hash, size_t mask)
{
    return (dk->dk_kind == DICT_KEYS_GENERAL
            ? _PyHash_MixIndex(hash)
            : (size_t)hash) & mask;
}

#define _Py_DICT_IMMORTAL_INITIAL_REFCNT INT32_MIN

static void free_keys_object(PyDictKeysObject *keys, bool use_qsbr);

/* PyDictKeysObject has refcounts like PyObject does, so we have the
   following two functions to mirror what Py_INCREF() and Py_DECREF() do.
   (Keep in mind that PyDictKeysObject isn't actually a PyObject.)
   Likewise a PyDictKeysObject can be immortal (e.g. Py_EMPTY_KEYS),
   so we apply a naive version of what Py_INCREF() and Py_DECREF() do
   for immortal objects. */

static inline void
dictkeys_incref(PyDictKeysObject *dk)
{
    int32_t rc = FT_ATOMIC_LOAD_INT_RELAXED(dk->dk_refcnt);
    if (rc < 0) {
        assert(rc == _Py_DICT_IMMORTAL_INITIAL_REFCNT);
        return;
    }
    if (Py_UNLIKELY(rc == INT32_MAX)) {
        FT_ATOMIC_STORE_INT_RELAXED(dk->dk_refcnt, _Py_DICT_IMMORTAL_INITIAL_REFCNT);
        return;
    }
#ifdef Py_REF_DEBUG
    _Py_IncRefTotal(_PyThreadState_GET());
#endif
    INCREF_KEYS(dk);
}

static inline void
dictkeys_decref_ex(PyDictKeysObject *dk, bool use_qsbr, bool drain)
{
    int32_t rc = FT_ATOMIC_LOAD_INT_RELAXED(dk->dk_refcnt);
    if (rc < 0) {
        assert(rc == _Py_DICT_IMMORTAL_INITIAL_REFCNT);
        return;
    }
    assert(FT_ATOMIC_LOAD_INT(dk->dk_refcnt) > 0);
#ifdef Py_REF_DEBUG
    _Py_DecRefTotal(_PyThreadState_GET());
#endif
    if (DECREF_KEYS(dk) == 1) {
        if (DK_IS_UNICODE(dk)) {
            PyDictUnicodeEntry *entries = DK_UNICODE_ENTRIES(dk);
            Py_ssize_t i, n;
            for (i = 0, n = dk->dk_nentries; i < n; i++) {
                if (drain) {
                    _PyObject_XDecRefDraining(entries[i].me_key);
                    _PyValue_XCloseDraining(entries[i].me_value);
                }
                else {
                    Py_XDECREF(entries[i].me_key);
                    PyValue_XCLOSE(entries[i].me_value);
                }
            }
        }
        else {
            PyDictKeyEntry *entries = DK_ENTRIES(dk);
            Py_ssize_t i, n;
            for (i = 0, n = dk->dk_nentries; i < n; i++) {
                if (drain) {
                    _PyValue_XCloseDraining(entries[i].me_key);
                    _PyValue_XCloseDraining(entries[i].me_value);
                }
                else {
                    PyValue_XCLOSE(entries[i].me_key);
                    PyValue_XCLOSE(entries[i].me_value);
                }
            }
        }
        free_keys_object(dk, use_qsbr);
    }
}

static inline void
dictkeys_decref(PyDictKeysObject *dk, bool use_qsbr)
{
    dictkeys_decref_ex(dk, use_qsbr, false);
}

/* lookup indices.  returns DKIX_EMPTY, DKIX_DUMMY, or ix >=0 */
static inline Py_ssize_t
dictkeys_get_index(const PyDictKeysObject *keys, Py_ssize_t i)
{
    int log2size = DK_LOG_SIZE(keys);
    Py_ssize_t ix;

    if (!Py_UNLIKELY(log2size >= 8)) {
        ix = LOAD_INDEX(keys, 8, i);
    }
    else if (log2size < 16) {
        ix = LOAD_INDEX(keys, 16, i);
    }
#if SIZEOF_VOID_P > 4
    else if (log2size >= 32) {
        ix = LOAD_INDEX(keys, 64, i);
    }
#endif
    else {
        ix = LOAD_INDEX(keys, 32, i);
    }
    assert(ix >= DKIX_DUMMY);
    return ix;
}

/* Non-reentering dict lookup helpers live right after
 * unicodekeys_lookup_unicode() so they share its exact probe logic. */

/* write to indices. */
static inline void
dictkeys_set_index(PyDictKeysObject *keys, Py_ssize_t i, Py_ssize_t ix)
{
    int log2size = DK_LOG_SIZE(keys);

    assert(ix >= DKIX_DUMMY);
    assert(keys->dk_version == 0);

    if (log2size < 8) {
        assert(ix <= 0x7f);
        STORE_INDEX(keys, 8, i, ix);
    }
    else if (log2size < 16) {
        assert(ix <= 0x7fff);
        STORE_INDEX(keys, 16, i, ix);
    }
#if SIZEOF_VOID_P > 4
    else if (log2size >= 32) {
        STORE_INDEX(keys, 64, i, ix);
    }
#endif
    else {
        assert(ix <= 0x7fffffff);
        STORE_INDEX(keys, 32, i, ix);
    }
}


/* USABLE_FRACTION is the maximum dictionary load.
 * Increasing this ratio makes dictionaries more dense resulting in more
 * collisions.  Decreasing it improves sparseness at the expense of spreading
 * indices over more cache lines and at the cost of total memory consumed.
 *
 * USABLE_FRACTION must obey the following:
 *     (0 < USABLE_FRACTION(n) < n) for all n >= 2
 *
 * USABLE_FRACTION should be quick to calculate.
 * Fractions around 1/2 to 2/3 seem to work well in practice.
 */
#define USABLE_FRACTION(n) (((n) << 1)/3)

/* Find the smallest dk_size >= minsize. */
static inline uint8_t
calculate_log2_keysize(Py_ssize_t minsize)
{
#if SIZEOF_LONG == SIZEOF_SIZE_T
    minsize = Py_MAX(minsize, PyDict_MINSIZE);
    return _Py_bit_length(minsize - 1);
#elif defined(_MSC_VER)
    // On 64bit Windows, sizeof(long) == 4. We cannot use _Py_bit_length.
    minsize = Py_MAX(minsize, PyDict_MINSIZE);
    unsigned long msb;
    _BitScanReverse64(&msb, (uint64_t)minsize - 1);
    return (uint8_t)(msb + 1);
#else
    uint8_t log2_size;
    for (log2_size = PyDict_LOG_MINSIZE;
            (((Py_ssize_t)1) << log2_size) < minsize;
            log2_size++)
        ;
    return log2_size;
#endif
}

/* estimate_keysize is reverse function of USABLE_FRACTION.
 *
 * This can be used to reserve enough size to insert n entries without
 * resizing.
 */
static inline uint8_t
estimate_log2_keysize(Py_ssize_t n)
{
    return calculate_log2_keysize((n*3 + 1) / 2);
}


/* GROWTH_RATE. Growth rate upon hitting maximum load.
 * Currently set to used*3.
 * This means that dicts double in size when growing without deletions,
 * but have more head room when the number of deletions is on a par with the
 * number of insertions.  See also bpo-17563 and bpo-33205.
 *
 * GROWTH_RATE was set to used*4 up to version 3.2.
 * GROWTH_RATE was set to used*2 in version 3.3.0
 * GROWTH_RATE was set to used*2 + capacity/2 in 3.4.0-3.6.0.
 */
#define GROWTH_RATE(d) ((d)->ma_used*3)

/* This immutable, empty PyDictKeysObject is used for PyDict_Clear()
 * (which cannot fail and thus can do no allocation).
 *
 * See https://github.com/python/cpython/pull/127568#discussion_r1868070614
 * for the rationale of using dk_log2_index_bytes=3 instead of 0.
 */
static PyDictKeysObject empty_keys_struct = {
        .dk_refcnt = _Py_DICT_IMMORTAL_INITIAL_REFCNT,
        .dk_version = 1,
        .dk_log2_size = 0,
        .dk_log2_index_bytes = 3,
        .dk_kind = DICT_KEYS_UNICODE,
        .dk_usable = 0, /* immutable */
        .dk_nentries = 0,
        .dk_indices = {DKIX_EMPTY, DKIX_EMPTY, DKIX_EMPTY, DKIX_EMPTY,
                       DKIX_EMPTY, DKIX_EMPTY, DKIX_EMPTY, DKIX_EMPTY},
};

#define Py_EMPTY_KEYS &empty_keys_struct

PyDictKeysObject *
_PyDict_EmptyKeys(void)
{
    return Py_EMPTY_KEYS;
}

/* Uncomment to check the dict content in _PyDict_CheckConsistency() */
// #define DEBUG_PYDICT

#ifdef DEBUG_PYDICT
#  define ASSERT_CONSISTENT(op) assert(_PyDict_CheckConsistency((PyObject *)(op), 1))
#else
#  define ASSERT_CONSISTENT(op) assert(_PyDict_CheckConsistency((PyObject *)(op), 0))
#endif

#ifdef Py_SHAPES
static inline int
reconstruct_embedded_order(PyDictKeysObject *keys, const PyDictValues *values,
                           uint8_t *out)
{
    assert(values->embedded);
    _PyTypeShapes *shapes = _PyDictKeys_AsSharedKeys(keys)->dsk_shapes;
    assert(shapes != NULL);
    uint8_t s = values->order_shape;
    assert(s != _Py_SHAPE_NONE && s < shapes->nshapes);
    uint8_t tmp[SHARED_KEYS_MAX_SIZE];
    int len = 0;
    while (s != _Py_SHAPE_ROOT) {
        assert(s < shapes->nshapes);
        assert(len < SHARED_KEYS_MAX_SIZE);
        uint8_t slot = shapes->shapes[s].slot;
        if (!values->order_has_holes || !PyValue_IsNull(values->values[slot])) {
            tmp[len++] = slot;
        }
        s = shapes->shapes[s].parent;
    }
    assert(len == values->size);
    for (int i = 0; i < len; i++) {
        out[i] = tmp[len - 1 - i];
    }
    return len;
}

static inline bool
prepare_embedded_split_add(PyDictObject *mp, Py_ssize_t ix,
                           uint8_t *next_shape_out)
{
    PyDictValues *values = mp->ma_values;
    if (!values->embedded) {
        *next_shape_out = _Py_SHAPE_NONE;
        return true;
    }
    if (values->order_has_holes || values->order_shape == _Py_SHAPE_NONE) {
        return false;
    }
    struct _instancekeysobject *shared = _PyDictKeys_AsSharedKeys(mp->ma_keys);
    PyTypeObject *tp = shared->dsk_owning_type;
    if (tp == NULL || shared->dsk_shapes == NULL) {
        return false;
    }
    uint8_t next = _PyShape_Add(tp, values->order_shape, ix);
    if (next == _Py_SHAPE_NONE) {
        return false;
    }
    *next_shape_out = next;
    return true;
}

static inline void
commit_embedded_split_add(PyDictValues *values, uint8_t next_shape)
{
    if (values->embedded) {
        assert(next_shape != _Py_SHAPE_NONE);
        values->order_shape = next_shape;
    }
}
#else
static inline bool
prepare_embedded_split_add(PyDictObject *mp, Py_ssize_t ix,
                           uint8_t *next_shape_out)
{
    (void)mp;
    (void)ix;
    *next_shape_out = _Py_SHAPE_NONE;
    return true;
}

static inline void
commit_embedded_split_add(PyDictValues *values, uint8_t next_shape)
{
    (void)values;
    (void)next_shape;
}
#endif

#ifdef Py_SHAPES
static Py_NO_INLINE int
get_index_from_order_embedded(PyDictObject *mp, Py_ssize_t i)
{
    uint8_t order[SHARED_KEYS_MAX_SIZE];
    int len = reconstruct_embedded_order(mp->ma_keys, mp->ma_values, order);
    assert(i < len);
    (void)len;
    return order[i];
}
#endif

static inline int
get_index_from_order(PyDictObject *mp, Py_ssize_t i)
{
    assert(mp->ma_used <= SHARED_KEYS_MAX_SIZE);
    assert(i < mp->ma_values->size);
#ifdef Py_SHAPES
    if (mp->ma_values->embedded) {
        return get_index_from_order_embedded(mp, i);
    }
#endif
    uint8_t *array = get_insertion_order_array(mp->ma_values);
    return array[i];
}

#ifdef DEBUG_PYDICT
static void
dump_entries(PyDictKeysObject *dk)
{
    for (Py_ssize_t i = 0; i < dk->dk_nentries; i++) {
        if (DK_IS_UNICODE(dk)) {
            PyDictUnicodeEntry *ep = &DK_UNICODE_ENTRIES(dk)[i];
            printf("key=%p value=%#llx\n", (void *)ep->me_key,
                   (unsigned long long)_PyValue_Word(ep->me_value));
        }
        else {
            PyDictKeyEntry *ep = &DK_ENTRIES(dk)[i];
            printf("key=%#llx hash=%lx value=%#llx\n",
                   (unsigned long long)_PyValue_Word(ep->me_key), ep->me_hash,
                   (unsigned long long)_PyValue_Word(ep->me_value));
        }
    }
}
#endif

int
_PyDict_CheckConsistency(PyObject *op, int check_content)
{
    ASSERT_WORLD_STOPPED_OR_DICT_LOCKED(op);

#define CHECK(expr) \
    do { if (!(expr)) { _PyObject_ASSERT_FAILED_MSG(op, Py_STRINGIFY(expr)); } } while (0)

    assert(op != NULL);
    CHECK(PyAnyDict_Check(op));
    PyDictObject *mp = (PyDictObject *)op;

    PyDictKeysObject *keys = mp->ma_keys;
    int splitted = _PyDict_HasSplitTable(mp);
    Py_ssize_t usable = USABLE_FRACTION(DK_SIZE(keys));

    // In the free-threaded build, shared keys may be concurrently modified,
    // so use atomic loads.
    Py_ssize_t dk_usable = FT_ATOMIC_LOAD_SSIZE_ACQUIRE(keys->dk_usable);
    Py_ssize_t dk_nentries = FT_ATOMIC_LOAD_SSIZE_ACQUIRE(keys->dk_nentries);

    CHECK(0 <= mp->ma_used && mp->ma_used <= usable);
    CHECK(0 <= dk_usable && dk_usable <= usable);
    CHECK(0 <= dk_nentries && dk_nentries <= usable);
    CHECK(dk_usable + dk_nentries <= usable);

    if (!splitted) {
        /* combined table */
        CHECK(keys->dk_kind != DICT_KEYS_SPLIT);
        CHECK(keys->dk_refcnt == 1 || keys == Py_EMPTY_KEYS);
    }
    else {
        CHECK(keys->dk_kind == DICT_KEYS_SPLIT);
        CHECK(mp->ma_used <= SHARED_KEYS_MAX_SIZE);
        if (mp->ma_values->embedded) {
            CHECK(mp->ma_values->embedded == 1);
            CHECK(mp->ma_values->valid == 1);
        }
    }

    if (check_content) {
        LOCK_KEYS_IF_SPLIT(keys, keys->dk_kind);
        for (Py_ssize_t i=0; i < DK_SIZE(keys); i++) {
            Py_ssize_t ix = dictkeys_get_index(keys, i);
            CHECK(DKIX_DUMMY <= ix && ix <= usable);
        }

        if (keys->dk_kind == DICT_KEYS_GENERAL) {
            PyDictKeyEntry *entries = DK_ENTRIES(keys);
            for (Py_ssize_t i=0; i < dk_nentries; i++) {
                PyDictKeyEntry *entry = &entries[i];
                PyValueBorrow key = PyValue_Borrow(entry->me_key);

                if (!PyValue_IsNull(key)) {
                    CHECK(PyValue_IsLanguageValue(key) && _PyValue_IsHome(key));
                    /* test_dict fails if PyObject_Hash() is called again */
                    CHECK(entry->me_hash != -1);
                    CHECK(PyValue_IsLanguageValue(entry->me_value) &&
                          _PyValue_IsHome(entry->me_value));

                    if (value_is_exact_unicode(key)) {
                        Py_hash_t hash = unicode_get_hash(PyValue_AsKnownObjectBorrow(key));
                        CHECK(entry->me_hash == hash);
                    }
                }
            }
        }
        else {
            PyDictUnicodeEntry *entries = DK_UNICODE_ENTRIES(keys);
            for (Py_ssize_t i=0; i < dk_nentries; i++) {
                PyDictUnicodeEntry *entry = &entries[i];
                PyObject *key = entry->me_key;

                if (key != NULL) {
                    CHECK(PyUnicode_CheckExact(key));
                    Py_hash_t hash = unicode_get_hash(key);
                    CHECK(hash != -1);
                    if (!splitted) {
                        CHECK(PyValue_IsLanguageValue(entry->me_value) &&
                              _PyValue_IsHome(entry->me_value));
                    }
                }

                if (splitted) {
                    CHECK(PyValue_IsNull(entry->me_value));
                }
            }
        }

        if (splitted) {
            CHECK(mp->ma_used <= SHARED_KEYS_MAX_SIZE);
            /* splitted table */
            int duplicate_check = 0;
            for (Py_ssize_t i=0; i < mp->ma_used; i++) {
                int index = get_index_from_order(mp, i);
                CHECK((duplicate_check & (1<<index)) == 0);
                duplicate_check |= (1<<index);
                CHECK(PyValue_IsLanguageValue(mp->ma_values->values[index]) &&
                      _PyValue_IsHome(mp->ma_values->values[index]));
            }
        }
        UNLOCK_KEYS_IF_SPLIT(keys, keys->dk_kind);
    }
    return 1;

#undef CHECK
}


static inline int
get_log2_bytes(uint8_t log2_size)
{
    int log2_bytes;
    assert(log2_size >= PyDict_LOG_MINSIZE);

    if (log2_size < 8) {
        log2_bytes = log2_size;
    }
    else if (log2_size < 16) {
        log2_bytes = log2_size + 1;
    }
#if SIZEOF_VOID_P > 4
    else if (log2_size >= 32) {
        log2_bytes = log2_size + 3;
    }
#endif
    else {
        log2_bytes = log2_size + 2;
    }

    return log2_bytes;
}

static inline void
init_keys_object(PyDictKeysObject* dk, uint8_t log2_size, int log2_bytes, int kind,
                 Py_ssize_t usable, Py_ssize_t entry_size)
{
#ifdef Py_REF_DEBUG
    _Py_IncRefTotal(_PyThreadState_GET());
#endif
    dk->dk_refcnt = 1;
    dk->dk_log2_size = log2_size;
    dk->dk_log2_index_bytes = log2_bytes;
    dk->dk_kind = kind;
    dk->dk_nentries = 0;
    assert(usable >= 0 && usable <= INT32_MAX);
    dk->dk_usable = (int32_t)usable;
    dk->dk_version = 0;
    if (log2_size == PyDict_LOG_MINSIZE) {
        static_assert(PyDict_MINSIZE == 8,
                      "min-size dict fast init assumes 8-byte dk_indices");
        uint64_t empty_indices = UINT64_MAX;
        memcpy(&dk->dk_indices[0], &empty_indices, sizeof(empty_indices));
        if (kind == DICT_KEYS_SPLIT) {
            memset(DK_UNICODE_ENTRIES(dk), 0,
                   (size_t)usable * sizeof(PyDictUnicodeEntry));
        }
        else {
            /* Combined tables never read dk_entries[i] for i >= dk_nentries.
             * Zero only the first word after dk_indices so branchless u16
             * index loads at slot 7 remain sanitizer-clean when empty. */
            uint64_t zero = 0;
            memcpy(&dk->dk_indices[8], &zero, sizeof(zero));
        }
        return;
    }
    memset(&dk->dk_indices[0], 0xff, ((size_t)1 << log2_bytes));
    if (kind == DICT_KEYS_SPLIT) {
        memset(DK_UNICODE_ENTRIES(dk), 0,
               (size_t)usable * sizeof(PyDictUnicodeEntry));
    }
    /* Combined tables never read dk_entries[i] for i >= dk_nentries, and every
     * insert initializes all entry fields before advancing dk_nentries. */
}

/* The body is inline so that insert_to_emptydict(), whose size is a constant,
   folds the sizes and the entry loops away. */
static inline Py_ALWAYS_INLINE PyDictKeysObject*
new_keys_object_inline(uint8_t log2_size, bool unicode)
{
    Py_ssize_t usable = USABLE_FRACTION((size_t)1<<log2_size);
    if (Py_UNLIKELY(usable > INT32_MAX)) {
        PyErr_NoMemory();
        return NULL;
    }
    size_t entry_size = unicode ? sizeof(PyDictUnicodeEntry) : sizeof(PyDictKeyEntry);

    int log2_bytes = get_log2_bytes(log2_size);

    PyDictKeysObject *dk = NULL;
    if (log2_size == PyDict_LOG_MINSIZE && unicode) {
        dk = _Py_FREELIST_POP_MEM(dictkeys);
    }
    if (dk == NULL) {
        dk = PyMem_Malloc(sizeof(PyDictKeysObject)
                          + ((size_t)1 << log2_bytes)
                          + entry_size * usable);
        if (dk == NULL) {
            PyErr_NoMemory();
            return NULL;
        }
    }
    init_keys_object(dk, log2_size, log2_bytes,
                     unicode ? DICT_KEYS_UNICODE : DICT_KEYS_GENERAL,
                     usable, entry_size);
    return dk;
}

static PyDictKeysObject*
new_keys_object(uint8_t log2_size, bool unicode)
{
    return new_keys_object_inline(log2_size, unicode);
}

static void
free_keys_object(PyDictKeysObject *keys, bool use_qsbr)
{
    void *ptr = keys;
    if (keys->dk_kind == DICT_KEYS_SPLIT) {
        ptr = _PyDictKeys_AsSharedKeys(keys);
    }
    if (DK_LOG_SIZE(keys) == PyDict_LOG_MINSIZE && keys->dk_kind == DICT_KEYS_UNICODE) {
        _Py_FREELIST_FREE(dictkeys, keys, PyMem_Free);
    }
    else {
        PyMem_Free(ptr);
    }
}

static size_t
values_size_from_count(size_t count)
{
    assert(count >= 1);
    size_t suffix_size = _Py_SIZE_ROUND_UP(count, sizeof(PyObject *));
    assert(suffix_size < 128);
    assert(suffix_size % sizeof(PyObject *) == 0);
    return offsetof(PyDictValues, values) + count * sizeof(PyValue) + suffix_size;
}

#define CACHED_KEYS(tp) (((PyHeapTypeObject*)tp)->ht_cached_keys)

static inline PyDictValues*
new_values(size_t size)
{
    size_t n = values_size_from_count(size);
    PyDictValues *res = (PyDictValues *)PyMem_Malloc(n);
    if (res == NULL) {
        return NULL;
    }
    res->embedded = 0;
    res->size = 0;
    _PyDictValues_SetShape(res, _Py_SHAPE_NONE);
#ifdef Py_SHAPES
    res->order_shape = _Py_SHAPE_NONE;
    res->order_has_holes = 0;
#endif
    res->alloc_bucket = 0;
    assert(size < 256);
    res->capacity = (uint8_t)size;
    res->valid = 1;
    for (size_t i = 0; i < size; i++) res->values[i] = PyValue_NULL;
    return res;
}

static inline void
free_values(PyDictValues *values, bool use_qsbr)
{
    assert(values->embedded == 0);
    PyMem_Free(values);
}

static inline PyObject *
new_dict_impl(PyDictObject *mp, PyDictKeysObject *keys,
              PyDictValues *values, Py_ssize_t used,
              int free_values_on_failure, int frozendict, int gc_track)
{
    assert(keys != NULL);
    if (mp == NULL) {
        dictkeys_decref(keys, false);
        if (free_values_on_failure) {
            free_values(values, false);
        }
        return NULL;
    }

    mp->ma_keys = keys;
    mp->ma_values = values;
    mp->ma_used = used;
    mp->_ma_watcher_tag = 0;
    if (frozendict) {
        ((PyFrozenDictObject *)mp)->ma_hash = -1;
    }
    ASSERT_CONSISTENT(mp);
    if (gc_track) {
        _PyObject_GC_TRACK(mp);
    }
    return (PyObject *)mp;
}

/* Consumes a reference to the keys object */
static PyObject*
new_dict(PyDictKeysObject *keys, PyDictValues *values,
         Py_ssize_t used, int free_values_on_failure)
{
    PyDictObject *mp = _Py_FREELIST_ALLOC_UNCOUNTED_GC(
        PyDictObject, dicts, &PyDict_Type, true);
    assert(mp == NULL || Py_IS_TYPE(mp, &PyDict_Type));

    return new_dict_impl(mp, keys, values, used, free_values_on_failure, 0, 1);
}

/* Consumes a reference to the keys object */
static PyObject*
new_dict_untracked(PyDictKeysObject *keys, PyDictValues *values,
                   Py_ssize_t used, int free_values_on_failure)
{
    PyDictObject *mp = _Py_FREELIST_ALLOC_UNCOUNTED_GC(
        PyDictObject, dicts, &PyDict_Type, false);
    assert(mp == NULL || Py_IS_TYPE(mp, &PyDict_Type));

    return new_dict_impl(mp, keys, values, used, free_values_on_failure, 0, 0);
}

/* Consumes a reference to the keys object */
static PyObject*
new_frozendict_untracked(PyDictKeysObject *keys, PyDictValues *values,
                         Py_ssize_t used, int free_values_on_failure)
{
    PyDictObject *mp = (PyDictObject *)_PyObject_GC_NewUntracked(&PyFrozenDict_Type);
    return new_dict_impl(mp, keys, values, used, free_values_on_failure, 1, 0);
}

static PyObject *
new_dict_with_shared_keys(PyDictKeysObject *keys)
{
    dictkeys_incref(keys);
    PyDictValues *values = new_values(shared_keys_usable_size(keys));
    if (values == NULL) {
        PyErr_NoMemory();
        dictkeys_decref(keys, false);
        return NULL;
    }
    return new_dict(keys, values, 0, 1);
}


static PyDictKeysObject *
clone_combined_dict_keys(PyDictObject *orig)
{
    assert(PyAnyDict_Check(orig));
    assert(Py_TYPE(orig)->tp_iter == dict_iter);
    assert(orig->ma_values == NULL);
    assert(orig->ma_keys != Py_EMPTY_KEYS);
    assert(orig->ma_keys->dk_refcnt == 1);

    size_t keys_size = _PyDict_KeysSize(orig->ma_keys);
    PyDictKeysObject *keys = PyMem_Malloc(keys_size);
    if (keys == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    memcpy(keys, orig->ma_keys, keys_size);
    keys->dk_refcnt = 1;
    keys->dk_version = 0;
    for (Py_ssize_t i = 0; i < keys->dk_nentries; i++) {
        if (DK_IS_UNICODE(keys)) {
            PyDictUnicodeEntry *entry = &DK_UNICODE_ENTRIES(keys)[i];
            if (entry->me_key != NULL) {
                Py_INCREF(entry->me_key);
            }
            if (!PyValue_IsNull(entry->me_value)) {
                entry->me_value = PyValue_DUP(entry->me_value);
            }
            _PyValue_CheckHome(entry->me_value);
        }
        else {
            PyDictKeyEntry *entry = &DK_ENTRIES(keys)[i];
            if (!PyValue_IsNull(entry->me_key)) {
                entry->me_key = PyValue_DUP(entry->me_key);
            }
            if (!PyValue_IsNull(entry->me_value)) {
                entry->me_value = PyValue_DUP(entry->me_value);
            }
            _PyValue_CheckHome(entry->me_key);
            _PyValue_CheckHome(entry->me_value);
        }
    }
#ifdef Py_REF_DEBUG
    _Py_IncRefTotal(_PyThreadState_GET());
#endif
    return keys;
}

static PyDictKeysObject *
clone_combined_dict_keys_with_value(PyDictObject *orig, PyValueBorrow value,
                                    bool *need_track_out)
{
    assert(PyAnyDict_Check(orig));
    assert(orig->ma_values == NULL);
    assert(orig->ma_keys != Py_EMPTY_KEYS);
    assert(orig->ma_keys->dk_refcnt == 1);
    assert(PyValue_IsLanguageValue(value));
    _PyValue_CheckHome(value);

    size_t keys_size = _PyDict_KeysSize(orig->ma_keys);
    PyDictKeysObject *keys = PyMem_Malloc(keys_size);
    if (keys == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    memcpy(keys, orig->ma_keys, keys_size);
    keys->dk_refcnt = 1;
    keys->dk_version = 0;

    Py_ssize_t n = keys->dk_nentries;
    bool need_track = _PyGC_ValueMayBeTracked(value);
    if (DK_IS_UNICODE(keys)) {
        PyDictUnicodeEntry *entries = DK_UNICODE_ENTRIES(keys);
        if (orig->ma_used == n) {
            for (Py_ssize_t i = 0; i < n; i++) {
                Py_INCREF(entries[i].me_key);
                entries[i].me_value = PyValue_DUP(value);
            }
        }
        else {
            for (Py_ssize_t i = 0; i < n; i++) {
                PyDictUnicodeEntry *entry = &entries[i];
                if (entry->me_key != NULL) {
                    Py_INCREF(entry->me_key);
                    entry->me_value = PyValue_DUP(value);
                }
            }
        }
    }
    else {
        PyDictKeyEntry *entries = DK_ENTRIES(keys);
        for (Py_ssize_t i = 0; i < n; i++) {
            PyDictKeyEntry *entry = &entries[i];
            if (!PyValue_IsNull(entry->me_key)) {
                entry->me_key = PyValue_DUP(entry->me_key);
                entry->me_value = PyValue_DUP(value);
                _PyValue_CheckHome(entry->me_key);
                if (!need_track &&
                    _PyGC_ValueMayBeTracked(PyValue_Borrow(entry->me_key)))
                {
                    need_track = true;
                }
            }
        }
    }
    *need_track_out = need_track;
#ifdef Py_REF_DEBUG
    _Py_IncRefTotal(_PyThreadState_GET());
#endif
    return keys;
}

PyObject *
PyDict_New(void)
{
    /* We don't incref Py_EMPTY_KEYS here because it is immortal. */
#ifdef _Py_NO_GC_HEAD
    return new_dict_untracked(Py_EMPTY_KEYS, NULL, 0, 0);
#else
    return new_dict(Py_EMPTY_KEYS, NULL, 0, 0);
#endif
}

/* Search index of hash table from offset of entry table */
static Py_ssize_t
lookdict_index(PyDictKeysObject *k, Py_hash_t hash, Py_ssize_t index)
{
    size_t mask = DK_MASK(k);
    size_t perturb = (size_t)hash;
    size_t i = dict_initial_index(k, hash, mask);

    for (;;) {
        Py_ssize_t ix = dictkeys_get_index(k, i);
        if (ix == index) {
            return i;
        }
        if (ix == DKIX_EMPTY) {
            return DKIX_EMPTY;
        }
        perturb >>= PERTURB_SHIFT;
        i = mask & (i*5 + perturb + 1);
    }
    Py_UNREACHABLE();
}

/* key is a pointer to the PyValueBorrow key read by the comparison callback. */
static inline Py_ALWAYS_INLINE Py_ssize_t
do_lookup(PyDictObject *mp, PyDictKeysObject *dk, const void *key, Py_hash_t hash,
          int (*check_lookup)(PyDictObject *, PyDictKeysObject *, void *, Py_ssize_t ix, const void *key, Py_hash_t))
{
    void *ep0 = _DK_ENTRIES(dk);
    size_t mask = DK_MASK(dk);
    size_t perturb = hash;
    size_t i = dict_initial_index(dk, hash, mask);
    Py_ssize_t ix;
    for (;;) {
        ix = dictkeys_get_index(dk, i);
        if (ix >= 0) {
            int cmp = check_lookup(mp, dk, ep0, ix, key, hash);
            if (cmp < 0) {
                return cmp;
            } else if (cmp) {
                return ix;
            }
        }
        else if (ix == DKIX_EMPTY) {
            return DKIX_EMPTY;
        }
        perturb >>= PERTURB_SHIFT;
        i = mask & (i*5 + perturb + 1);

        // Manual loop unrolling
        ix = dictkeys_get_index(dk, i);
        if (ix >= 0) {
            int cmp = check_lookup(mp, dk, ep0, ix, key, hash);
            if (cmp < 0) {
                return cmp;
            } else if (cmp) {
                return ix;
            }
        }
        else if (ix == DKIX_EMPTY) {
            return DKIX_EMPTY;
        }
        perturb >>= PERTURB_SHIFT;
        i = mask & (i*5 + perturb + 1);
    }
    Py_UNREACHABLE();
}

static inline int
compare_unicode_generic(PyDictObject *mp, PyDictKeysObject *dk,
                        void *ep0, Py_ssize_t ix, const void *key_ptr, Py_hash_t hash)
{
    PyValueBorrow key = *(const PyValueBorrow *)key_ptr;
    PyDictUnicodeEntry *ep = &((PyDictUnicodeEntry *)ep0)[ix];
    assert(ep->me_key != NULL);
    assert(PyUnicode_CheckExact(ep->me_key));
    assert(!value_is_exact_unicode(key));

    if (unicode_get_hash(ep->me_key) == hash) {
        if (PyValue_IsInlineInt(key) || !PyValue_IsObject(key)) {
            return 0;
        }
        PyObject *ko = _PyValue_AsKnownObjectBorrowPointer(key);
        if ((PyBytes_CheckExact(ko) && !_Py_GetConfig()->bytes_warning) ||
            ko == Py_None || PyTuple_CheckExact(ko) ||
            (Py_TYPE(ko)->tp_richcompare == PyBaseObject_Type.tp_richcompare &&
             !PyUnicode_Check(ko)) ||
            (PyType_FastSubclass(Py_TYPE(ko), Py_TPFLAGS_LONG_SUBCLASS) &&
             Py_TYPE(ko)->tp_richcompare == PyLong_Type.tp_richcompare))
        {
            return 0;
        }
        PyObject *startkey = ep->me_key;
        Py_INCREF(startkey);
        int cmp = _PyValue_RichCompareBool(_PyValue_PointerBorrow(startkey), key, Py_EQ);
        Py_DECREF(startkey);
        if (cmp < 0) {
            return DKIX_ERROR;
        }
        if (dk == mp->ma_keys && ep->me_key == startkey) {
            return cmp;
        }
        else {
            /* The dict was mutated, restart */
            return DKIX_KEY_CHANGED;
        }
    }
    return 0;
}

// Search non-Unicode key from Unicode table
static Py_ssize_t
unicodekeys_lookup_generic(PyDictObject *mp, PyDictKeysObject* dk, PyValueBorrow key, Py_hash_t hash)
{
    return do_lookup(mp, dk, &key, hash, compare_unicode_generic);
}

#if defined(__GNUC__) || defined(__clang__)
#  define DICT_PREFETCH_READ(addr) __builtin_prefetch((addr), 0, 1)
#  define DICT_PREFETCH_WRITE(addr) __builtin_prefetch((addr), 1, 1)
#else
#  define DICT_PREFETCH_READ(addr) ((void)0)
#  define DICT_PREFETCH_WRITE(addr) ((void)0)
#endif

static Py_NO_INLINE int
dict_unicode_eq(PyObject *str1, PyObject *str2)
{
    return unicode_eq(str1, str2);
}

static Py_NO_INLINE Py_ssize_t _Py_HOT_FUNCTION
unicodekeys_lookup_unicode_probe1_u8(PyDictKeysObject *dk, PyObject *key,
                                     Py_hash_t hash, size_t i, size_t perturb)
{
    const int8_t *indices = (const int8_t *)dk->dk_indices;
    PyDictUnicodeEntry *ep0 = DK_UNICODE_ENTRIES(dk);
    size_t mask = DK_MASK(dk);
    for (;;) {
        Py_ssize_t ix = indices[i];
        assert(ix >= DKIX_DUMMY);
        if (ix >= 0) {
            PyObject *ep_key = FT_ATOMIC_LOAD_PTR_CONSUME(ep0[ix].me_key);
            assert(ep_key != NULL);
            assert(PyUnicode_CheckExact(ep_key));
            if (ep_key == key ||
                (unicode_get_hash(ep_key) == hash && dict_unicode_eq(ep_key, key))) {
                return ix;
            }
        }
        else if (ix == DKIX_EMPTY) {
            return DKIX_EMPTY;
        }
        perturb >>= PERTURB_SHIFT;
        i = mask & (i * 5 + perturb + 1);
    }
}

static Py_NO_INLINE Py_ssize_t _Py_HOT_FUNCTION
unicodekeys_lookup_unicode_probe1_u16(PyDictKeysObject *dk, PyObject *key,
                                      Py_hash_t hash, size_t i, size_t perturb)
{
    const int16_t *indices = (const int16_t *)dk->dk_indices;
    PyDictUnicodeEntry *ep0 = DK_UNICODE_ENTRIES(dk);
    size_t mask = DK_MASK(dk);
    bool do_prefetch = mask >= 4095;
    for (;;) {
        Py_ssize_t ix = indices[i];
        assert(ix >= DKIX_DUMMY);
        if (ix >= 0) {
            size_t next_perturb = perturb >> PERTURB_SHIFT;
            size_t next_i = mask & (i * 5 + next_perturb + 1);
            if (do_prefetch) {
                DICT_PREFETCH_READ(&indices[next_i]);
            }
            PyObject *ep_key = FT_ATOMIC_LOAD_PTR_CONSUME(ep0[ix].me_key);
            assert(ep_key != NULL);
            assert(PyUnicode_CheckExact(ep_key));
            if (ep_key == key ||
                (unicode_get_hash(ep_key) == hash && dict_unicode_eq(ep_key, key))) {
                return ix;
            }
            perturb = next_perturb;
            i = next_i;
            continue;
        }
        else if (ix == DKIX_EMPTY) {
            return DKIX_EMPTY;
        }
        perturb >>= PERTURB_SHIFT;
        i = mask & (i * 5 + perturb + 1);
    }
}

static Py_NO_INLINE Py_ssize_t _Py_HOT_FUNCTION
unicodekeys_lookup_unicode_probe1_u32(PyDictKeysObject *dk, PyObject *key,
                                      Py_hash_t hash, size_t i, size_t perturb)
{
    const int32_t *indices = (const int32_t *)dk->dk_indices;
    PyDictUnicodeEntry *ep0 = DK_UNICODE_ENTRIES(dk);
    size_t mask = DK_MASK(dk);
    for (;;) {
        Py_ssize_t ix = indices[i];
        assert(ix >= DKIX_DUMMY);
        if (ix >= 0) {
            size_t next_perturb = perturb >> PERTURB_SHIFT;
            size_t next_i = mask & (i * 5 + next_perturb + 1);
            DICT_PREFETCH_READ(&indices[next_i]);
            PyObject *ep_key = FT_ATOMIC_LOAD_PTR_CONSUME(ep0[ix].me_key);
            assert(ep_key != NULL);
            assert(PyUnicode_CheckExact(ep_key));
            if (ep_key == key ||
                (unicode_get_hash(ep_key) == hash && dict_unicode_eq(ep_key, key))) {
                return ix;
            }
            perturb = next_perturb;
            i = next_i;
            continue;
        }
        if (ix == DKIX_EMPTY) {
            return DKIX_EMPTY;
        }
        perturb >>= PERTURB_SHIFT;
        i = mask & (i * 5 + perturb + 1);
    }
}

#if SIZEOF_VOID_P > 4
static Py_NO_INLINE Py_ssize_t
unicodekeys_lookup_unicode_probe1_u64(PyDictKeysObject *dk, PyObject *key,
                                      Py_hash_t hash, size_t i, size_t perturb)
{
    const int64_t *indices = (const int64_t *)dk->dk_indices;
    PyDictUnicodeEntry *ep0 = DK_UNICODE_ENTRIES(dk);
    size_t mask = DK_MASK(dk);
    for (;;) {
        Py_ssize_t ix = indices[i];
        assert(ix >= DKIX_DUMMY);
        if (ix >= 0) {
            size_t next_perturb = perturb >> PERTURB_SHIFT;
            size_t next_i = mask & (i * 5 + next_perturb + 1);
            DICT_PREFETCH_READ(&indices[next_i]);
            PyObject *ep_key = FT_ATOMIC_LOAD_PTR_CONSUME(ep0[ix].me_key);
            assert(ep_key != NULL);
            assert(PyUnicode_CheckExact(ep_key));
            if (ep_key == key ||
                (unicode_get_hash(ep_key) == hash && dict_unicode_eq(ep_key, key))) {
                return ix;
            }
            perturb = next_perturb;
            i = next_i;
            continue;
        }
        if (ix == DKIX_EMPTY) {
            return DKIX_EMPTY;
        }
        perturb >>= PERTURB_SHIFT;
        i = mask & (i * 5 + perturb + 1);
    }
}
#endif

static inline Py_ALWAYS_INLINE Py_ssize_t
unicodekeys_lookup_unicode_probe1_dispatch(PyDictKeysObject *dk, PyObject *key,
                                           Py_hash_t hash, int log2size,
                                           size_t i1, size_t perturb1)
{
    if (!Py_UNLIKELY(log2size >= 8)) {
        return unicodekeys_lookup_unicode_probe1_u8(dk, key, hash, i1, perturb1);
    }
    if (log2size < 16) {
        return unicodekeys_lookup_unicode_probe1_u16(dk, key, hash, i1, perturb1);
    }
#if SIZEOF_VOID_P > 4
    if (Py_UNLIKELY(log2size >= 32)) {
        return unicodekeys_lookup_unicode_probe1_u64(dk, key, hash, i1, perturb1);
    }
#endif
    return unicodekeys_lookup_unicode_probe1_u32(dk, key, hash, i1, perturb1);
}

/* Inline Probe-0 fast path for exact str in a Unicode/split dict keys table:
 * resolves first-probe empty misses, pointer-identical hits, and equal-string
 * hits inline, then dispatches directly to width-specialized probe-1+ helpers
 * with zero duplicate Probe 0 and zero per-iteration width switch. */
static inline Py_ALWAYS_INLINE Py_ssize_t
unicodekeys_lookup_unicode_fast(PyDictKeysObject *dk, PyObject *key,
                                Py_hash_t hash)
{
    assert(PyUnicode_CheckExact(key));
    int log2size = DK_LOG_SIZE(dk);
    size_t mask = ((size_t)1 << log2size) - 1;
    size_t i = (size_t)hash & mask;
    Py_ssize_t ix;
    if (!Py_UNLIKELY(log2size >= 8)) {
        ix = LOAD_INDEX(dk, 8, i);
    }
    else if (log2size < 16) {
        ix = LOAD_INDEX(dk, 16, i);
    }
#if SIZEOF_VOID_P > 4
    else if (Py_UNLIKELY(log2size >= 32)) {
        ix = LOAD_INDEX(dk, 64, i);
    }
#endif
    else {
        ix = LOAD_INDEX(dk, 32, i);
    }
    assert(ix >= DKIX_DUMMY);
    if (ix == DKIX_EMPTY) {
        return DKIX_EMPTY;
    }
    PyObject *ep_key = NULL;
    if (ix >= 0) {
        PyDictUnicodeEntry *ep = &DK_UNICODE_ENTRIES(dk)[ix];
        ep_key = FT_ATOMIC_LOAD_PTR_CONSUME(ep->me_key);
        if (ep_key == key) {
            return ix;
        }
    }
    size_t perturb = (size_t)hash >> PERTURB_SHIFT;
    size_t i1 = mask & (i * 5 + perturb + 1);
    if (ep_key != NULL) {
        if (Py_UNLIKELY(log2size >= 12)) {
            if (log2size < 16) {
                DICT_PREFETCH_READ(&((const int16_t *)dk->dk_indices)[i1]);
            }
#if SIZEOF_VOID_P > 4
            else if (Py_UNLIKELY(log2size >= 32)) {
                DICT_PREFETCH_READ(&((const int64_t *)dk->dk_indices)[i1]);
            }
#endif
            else {
                DICT_PREFETCH_READ(&((const int32_t *)dk->dk_indices)[i1]);
            }
        }
        if (unicode_get_hash(ep_key) == hash && dict_unicode_eq(ep_key, key)) {
            return ix;
        }
    }
    return unicodekeys_lookup_unicode_probe1_dispatch(
        dk, key, hash, log2size, i1, perturb);
}

static Py_ssize_t _Py_HOT_FUNCTION
unicodekeys_lookup_unicode(PyDictKeysObject* dk, PyObject *key, Py_hash_t hash)
{
    assert(PyUnicode_CheckExact(key));
    return unicodekeys_lookup_unicode_fast(dk, key, hash);
}

static inline int
dict_bytes_eq(PyObject *aa, PyObject *bb)
{
    PyBytesObject *a = _PyBytes_CAST(aa);
    PyBytesObject *b = _PyBytes_CAST(bb);
    Py_ssize_t len = Py_SIZE(a);
    if (Py_SIZE(b) != len) {
        return 0;
    }
    if (a->ob_sval[0] != b->ob_sval[0]) {
        return 0;
    }
    return memcmp(a->ob_sval, b->ob_sval, (size_t)len) == 0;
}

#ifndef Py_GIL_DISABLED
static inline Py_hash_t
unicode_get_or_compute_hash_noreentry(PyObject *key)
{
    assert(PyUnicode_CheckExact(key));
    Py_hash_t hash = unicode_get_hash(key);
    if (hash == -1) {
        hash = Py_HashBuffer(PyUnicode_DATA(key),
                             PyUnicode_GET_LENGTH(key) * PyUnicode_KIND(key));
        assert(hash != -1);
        _PyASCIIObject_CAST(key)->hash = hash;
    }
    return hash;
}

static inline Py_hash_t
bytes_get_or_compute_hash_noreentry(PyObject *key)
{
    assert(PyBytes_CheckExact(key));
    PyBytesObject *a = _PyBytes_CAST(key);
    Py_hash_t hash = _PyBytes_GET_CACHED_HASH(a);
    if (hash == -1) {
        hash = Py_HashBuffer(a->ob_sval, Py_SIZE(a));
        assert(hash != -1);
_Py_COMP_DIAG_PUSH
_Py_COMP_DIAG_IGNORE_DEPR_DECLS
        a->ob_shash = hash;
_Py_COMP_DIAG_POP
    }
    return hash;
}
#endif

static inline Py_ALWAYS_INLINE Py_ssize_t
dict_lookup_unicode_miss_impl(PyDictObject *mp, PyObject *key_obj, Py_hash_t hash,
                              size_t i, Py_ssize_t ix, PyObject *ep_key,
                              PyValueBorrow *value_addr)
{
    PyDictKeysObject *dk = mp->ma_keys;
    int log2size = DK_LOG_SIZE(dk);
    size_t mask = ((size_t)1 << log2size) - 1;
    size_t perturb = (size_t)hash >> PERTURB_SHIFT;
    size_t i1 = mask & (i * 5 + perturb + 1);
    if (ix >= 0) {
        if (Py_UNLIKELY(log2size >= 12)) {
            if (log2size < 16) {
                DICT_PREFETCH_READ(&((const int16_t *)dk->dk_indices)[i1]);
            }
#if SIZEOF_VOID_P > 4
            else if (Py_UNLIKELY(log2size >= 32)) {
                DICT_PREFETCH_READ(&((const int64_t *)dk->dk_indices)[i1]);
            }
#endif
            else {
                DICT_PREFETCH_READ(&((const int32_t *)dk->dk_indices)[i1]);
            }
        }
        if (ep_key == NULL) {
            ep_key = FT_ATOMIC_LOAD_PTR_CONSUME(DK_UNICODE_ENTRIES(dk)[ix].me_key);
        }
        if (unicode_get_hash(ep_key) == hash && dict_unicode_eq(ep_key, key_obj)) {
            goto found;
        }
    }
    ix = unicodekeys_lookup_unicode_probe1_dispatch(
        dk, key_obj, hash, log2size, i1, perturb);
    if (ix < 0) {
        *value_addr = PyValue_Borrow(PyValue_NULL);
        return ix;
    }
found:
    if (dk->dk_kind == DICT_KEYS_SPLIT) {
        *value_addr = PyValue_Borrow(mp->ma_values->values[ix]);
    }
    else {
        *value_addr = PyValue_Borrow(DK_UNICODE_ENTRIES(dk)[ix].me_value);
    }
    return ix;
}

#ifndef Py_GIL_DISABLED
static Py_NO_INLINE PyValueBorrow _Py_HOT_FUNCTION
dict_try_get_fast_borrow_unicode_miss(PyDictObject *dict, PyObject *key_obj,
                                      Py_hash_t hash, size_t i, Py_ssize_t ix,
                                      PyObject *ep_key)
{
    PyValueBorrow val = PyValue_Borrow(PyValue_NULL);
    Py_ssize_t found = dict_lookup_unicode_miss_impl(
        dict, key_obj, hash, i, ix, ep_key, &val);
    if (found < 0 || PyValue_IsNull(val)) {
        return PyValue_Borrow(PyValue_NULL);
    }
    assert(_PyValue_IsHome(val));
    return val;
}

static Py_NO_INLINE PyValueBorrow
dict_try_get_fast_borrow_str_slow(PyDictObject *dict, PyDictKeysObject *keys,
                                  PyValueBorrow key, PyObject *key_obj)
{
    Py_hash_t hash = unicode_get_or_compute_hash_noreentry(key_obj);
    if (keys->dk_kind != DICT_KEYS_GENERAL) {
        Py_ssize_t ix = unicodekeys_lookup_unicode_fast(keys, key_obj, hash);
        if (ix < 0) {
            return PyValue_Borrow(PyValue_NULL);
        }
        assert(ix < keys->dk_nentries);
        PyValue val = dict->ma_values != NULL
            ? dict->ma_values->values[ix]
            : DK_UNICODE_ENTRIES(keys)[ix].me_value;
        if (PyValue_IsNull(val)) {
            return PyValue_Borrow(PyValue_NULL);
        }
        assert(_PyValue_IsHome(val));
        return PyValue_Borrow(val);
    }
    if (dict->ma_values != NULL) {
        return PyValue_Borrow(PyValue_NULL);
    }
    size_t mask = DK_MASK(keys);
    size_t perturb = (size_t)hash;
    size_t i = _PyHash_MixIndex(hash) & mask;
    PyDictKeyEntry *ep0 = DK_ENTRIES(keys);
    for (;;) {
        Py_ssize_t index = dictkeys_get_index(keys, i);
        if (index >= 0) {
            assert(index < keys->dk_nentries);
            PyDictKeyEntry *entry = &ep0[index];
            if (PyValue_Is(entry->me_key, key)) {
                if (PyValue_IsNull(entry->me_value)) {
                    return PyValue_Borrow(PyValue_NULL);
                }
                assert(_PyValue_IsHome(entry->me_value));
                return PyValue_Borrow(entry->me_value);
            }
            if (entry->me_hash == hash) {
                if (!PyValue_IsObject(entry->me_key)) {
                    return PyValue_Borrow(PyValue_NULL);
                }
                PyObject *ep_key = PyValue_AsKnownObjectBorrow(entry->me_key);
                if (!PyUnicode_CheckExact(ep_key)) {
                    /* Could be a str subclass or custom __eq__. */
                    return PyValue_Borrow(PyValue_NULL);
                }
                if (unicode_eq(ep_key, key_obj)) {
                    if (PyValue_IsNull(entry->me_value)) {
                        return PyValue_Borrow(PyValue_NULL);
                    }
                    assert(_PyValue_IsHome(entry->me_value));
                    return PyValue_Borrow(entry->me_value);
                }
            }
        }
        else if (index == DKIX_EMPTY) {
            return PyValue_Borrow(PyValue_NULL);
        }
        perturb >>= PERTURB_SHIFT;
        i = mask & (i * 5 + perturb + 1);
    }
}

static Py_NO_INLINE PyValueBorrow
dict_try_get_fast_borrow_int_miss(PyDictKeysObject *keys, PyValueBorrow key,
                                  Py_hash_t hash, size_t i)
{
    size_t mask = DK_MASK(keys);
    size_t perturb = (size_t)hash;
    PyDictKeyEntry *ep0 = DK_ENTRIES(keys);
    for (;;) {
        perturb >>= PERTURB_SHIFT;
        i = mask & (i * 5 + perturb + 1);
        Py_ssize_t index = dictkeys_get_index(keys, i);
        if (index >= 0) {
            assert(index < keys->dk_nentries);
            PyDictKeyEntry *entry = &ep0[index];
            if (_PyValue_IsSameWord(entry->me_key, key)) {
                PyValue val = entry->me_value;
                assert(PyValue_IsNull(val) || _PyValue_IsHome(val));
                return PyValue_Borrow(val);
            }
            if (entry->me_hash == hash && !PyValue_IsInlineInt(entry->me_key)) {
                /* Could be float/bool/custom __eq__; defer to Python path. */
                return PyValue_Borrow(PyValue_NULL);
            }
        }
        else if (index == DKIX_EMPTY) {
            return PyValue_Borrow(PyValue_NULL);
        }
    }
}
static inline int
dict_tuple_leaf_compact_int(PyValueBorrow v, int64_t *out)
{
    if (PyValue_IsInlineInt(v)) {
        *out = PyValue_InlineInt64(v);
        return 1;
    }
    if (PyValue_IsObject(v)) {
        PyObject *o = _PyValue_AsKnownObjectBorrowPointer(v);
        PyTypeObject *tp = Py_TYPE(o);
        if (PyType_FastSubclass(tp, Py_TPFLAGS_LONG_SUBCLASS) &&
            tp->tp_hash == PyLong_Type.tp_hash &&
            tp->tp_richcompare == PyLong_Type.tp_richcompare) {
            const PyLongObject *lo = (const PyLongObject *)o;
            if (_PyLong_IsCompact(lo)) {
                *out = (int64_t)_PyLong_CompactValue(lo);
                return 1;
            }
        }
    }
    return 0;
}

/* Types whose hash/equality are pure object identity and that cannot
 * compare equal to compact ints or exact strings via reflected int.__eq__ /
 * str.__eq__ (a str or int subclass inheriting object.__eq__ still compares
 * equal to exact str / int through the base type's richcompare). */
static inline int
dict_tuple_is_identity_leaf_type(PyTypeObject *tp)
{
    return tp->tp_hash == PyBaseObject_Type.tp_hash &&
           tp->tp_richcompare == PyBaseObject_Type.tp_richcompare &&
           !PyType_FastSubclass(tp, Py_TPFLAGS_LONG_SUBCLASS |
                                    Py_TPFLAGS_UNICODE_SUBCLASS);
}

static inline int
dict_tuple_is_leaf(PyValue v)
{
    int64_t iv;
    if (dict_tuple_leaf_compact_int(PyValue_Borrow(v), &iv)) {
        return 1;
    }
    if (!PyValue_IsObject(v)) {
        return 0;
    }
    PyObject *o = PyValue_AsKnownObjectBorrow(v);
    if (PyUnicode_CheckExact(o) || o == Py_None) {
        return 1;
    }
    return dict_tuple_is_identity_leaf_type(Py_TYPE(o));
}

static inline int
dict_tuple_leaf_hash(PyValue v, Py_hash_t *out_hash)
{
    int64_t iv;
    if (dict_tuple_leaf_compact_int(PyValue_Borrow(v), &iv)) {
        *out_hash = _PyLong_WordHash(iv);
        return 1;
    }
    if (!PyValue_IsObject(v)) {
        return 0;
    }
    PyObject *o = PyValue_AsKnownObjectBorrow(v);
    if (PyUnicode_CheckExact(o)) {
        *out_hash = unicode_get_or_compute_hash_noreentry(o);
        return 1;
    }
    if (o == Py_None) {
        *out_hash = 0xFCA86420;
        return 1;
    }
    if (dict_tuple_is_identity_leaf_type(Py_TYPE(o))) {
        *out_hash = Py_HashPointer(o);
        return 1;
    }
    return 0;
}

/* Compare pure-leaf tuple element `a` (proven in the closed leaf set) against
 * stored element `b`. Returns 1 if equal, 0 if definitely unequal, -1 to
 * decline to the full Python path. */
static inline int
dict_tuple_leaf_eq(PyValue a, PyValue b)
{
    if (_PyValue_IsSameWord(a, b)) {
        return 1;
    }
    int64_t bv;
    if (dict_tuple_leaf_compact_int(PyValue_Borrow(b), &bv)) {
        int64_t av;
        if (dict_tuple_leaf_compact_int(PyValue_Borrow(a), &av)) {
            return av == bv ? 1 : 0;
        }
        return 0;
    }
    if (!PyValue_IsObject(b)) {
        return -1;
    }
    PyObject *bo = PyValue_AsKnownObjectBorrow(b);
    if (PyUnicode_CheckExact(bo)) {
        if (PyValue_IsObject(a)) {
            PyObject *ao = PyValue_AsKnownObjectBorrow(a);
            if (PyUnicode_CheckExact(ao)) {
                return unicode_eq(ao, bo) ? 1 : 0;
            }
        }
        return 0;
    }
    if (bo == Py_None) {
        return 0;
    }
    if (dict_tuple_is_identity_leaf_type(Py_TYPE(bo))) {
        return 0;
    }
    return -1;
}

/* Non-reentering equality for a 2-tuple leaf element `a` known to be exact str,
 * exact bytes, or inline int51 against stored element `b`. Returns 1 if equal,
 * 0 if definitely unequal, -1 to defer to full Python comparison (preserving
 * BytesWarning, memoryview/bytearray equality, and custom __eq__). */
static inline int
dict_tuple2_leaf_elem_eq(PyValue a, PyValue b)
{
    if (_PyValue_IsSameWord(a, b)) {
        return 1;
    }
    if (PyValue_IsInlineInt(a)) {
        if (PyValue_IsInlineInt(b)) {
            return 0;
        }
        if (PyValue_IsObject(b)) {
            PyObject *bo = PyValue_AsKnownObjectBorrow(b);
            if (PyUnicode_CheckExact(bo) || bo == Py_None) {
                return 0;
            }
        }
        return -1;
    }
    assert(PyValue_IsObject(a));
    PyObject *ao = PyValue_AsKnownObjectBorrow(a);
    if (PyUnicode_CheckExact(ao)) {
        if (PyValue_IsInlineInt(b) || PyValue_IsInlineFloat(b)) {
            return 0;
        }
        if (PyValue_IsObject(b)) {
            PyObject *bo = PyValue_AsKnownObjectBorrow(b);
            if (PyUnicode_CheckExact(bo)) {
                if (PyUnicode_GET_LENGTH(ao) != PyUnicode_GET_LENGTH(bo)) {
                    return 0;
                }
                Py_hash_t ha = unicode_get_hash(ao);
                Py_hash_t hb = unicode_get_hash(bo);
                if (ha != -1 && hb != -1 && ha != hb) {
                    return 0;
                }
                return unicode_eq(ao, bo) ? 1 : 0;
            }
            if (PyLong_CheckExact(bo) || PyFloat_CheckExact(bo) ||
                PyBool_Check(bo) || bo == Py_None) {
                return 0;
            }
        }
        return -1;
    }
    assert(PyBytes_CheckExact(ao));
    if (PyValue_IsObject(b)) {
        PyObject *bo = PyValue_AsKnownObjectBorrow(b);
        if (PyBytes_CheckExact(bo)) {
            if (Py_SIZE(ao) != Py_SIZE(bo)) {
                return 0;
            }
            Py_hash_t ha = _PyBytes_GET_CACHED_HASH(_PyBytes_CAST(ao));
            Py_hash_t hb = _PyBytes_GET_CACHED_HASH(_PyBytes_CAST(bo));
            if (ha != -1 && hb != -1 && ha != hb) {
                return 0;
            }
            return dict_bytes_eq(ao, bo) ? 1 : 0;
        }
    }
    return -1;
}

/* Compute or reuse cached hash for an exact 2-tuple whose elements are each
 * exact str, exact bytes, or inline int51. Returns 1 and writes *out_hash, or
 * 0 otherwise. */
static inline int
dict_tuple2_leaf_hash(PyTupleObject *tup, Py_hash_t *out_hash)
{
    PyValue k0 = tup->ob_item[0];
    PyValue k1 = tup->ob_item[1];
    int kind0 = 0, kind1 = 0; /* 0: int51, 1: str, 2: bytes */
    PyObject *o0 = NULL, *o1 = NULL;
    if (!PyValue_IsInlineInt(k0)) {
        if (!PyValue_IsObject(k0)) {
            return 0;
        }
        o0 = PyValue_AsKnownObjectBorrow(k0);
        if (PyUnicode_CheckExact(o0)) {
            kind0 = 1;
        }
        else if (PyBytes_CheckExact(o0)) {
            kind0 = 2;
        }
        else {
            return 0;
        }
    }
    if (!PyValue_IsInlineInt(k1)) {
        if (!PyValue_IsObject(k1)) {
            return 0;
        }
        o1 = PyValue_AsKnownObjectBorrow(k1);
        if (PyUnicode_CheckExact(o1)) {
            kind1 = 1;
        }
        else if (PyBytes_CheckExact(o1)) {
            kind1 = 2;
        }
        else {
            return 0;
        }
    }
    Py_uhash_t cached = FT_ATOMIC_LOAD_SSIZE_RELAXED(tup->ob_hash);
    if (cached != (Py_uhash_t)-1) {
        *out_hash = (Py_hash_t)cached;
        return 1;
    }
    Py_uhash_t h0 = kind0 == 0
        ? (Py_uhash_t)_PyLong_WordHash(PyValue_InlineInt64(k0))
        : (kind0 == 1
           ? (Py_uhash_t)unicode_get_or_compute_hash_noreentry(o0)
           : (Py_uhash_t)bytes_get_or_compute_hash_noreentry(o0));
    Py_uhash_t h1 = kind1 == 0
        ? (Py_uhash_t)_PyLong_WordHash(PyValue_InlineInt64(k1))
        : (kind1 == 1
           ? (Py_uhash_t)unicode_get_or_compute_hash_noreentry(o1)
           : (Py_uhash_t)bytes_get_or_compute_hash_noreentry(o1));
    Py_uhash_t acc = _PyTuple_HASH_XXPRIME_5;
    acc += h0 * _PyTuple_HASH_XXPRIME_2;
    acc = _PyTuple_HASH_XXROTATE(acc);
    acc *= _PyTuple_HASH_XXPRIME_1;
    acc += h1 * _PyTuple_HASH_XXPRIME_2;
    acc = _PyTuple_HASH_XXROTATE(acc);
    acc *= _PyTuple_HASH_XXPRIME_1;
    acc += (Py_uhash_t)2 ^ (_PyTuple_HASH_XXPRIME_5 ^ 3527539UL);
    if (acc == (Py_uhash_t)-1) {
        acc = 1546275796;
    }
    FT_ATOMIC_STORE_SSIZE_RELAXED(tup->ob_hash, (Py_hash_t)acc);
    *out_hash = (Py_hash_t)acc;
    return 1;
}

static Py_NO_INLINE PyValueBorrow
dict_try_get_fast_borrow_tuple(PyDictObject *dict, PyDictKeysObject *keys,
                               PyValueBorrow key, PyObject *key_obj)
{
    if (keys->dk_kind != DICT_KEYS_GENERAL || dict->ma_values != NULL) {
        return PyValue_Borrow(PyValue_NULL);
    }
    PyTupleObject *tup = _PyTuple_CAST(key_obj);
    Py_ssize_t len = Py_SIZE(tup);
    if (len == 2) {
        Py_hash_t hash;
        if (dict_tuple2_leaf_hash(tup, &hash)) {
            PyValue k0 = tup->ob_item[0];
            PyValue k1 = tup->ob_item[1];
            size_t mask = DK_MASK(keys);
            size_t perturb = (size_t)hash;
            size_t i = _PyHash_MixIndex(hash) & mask;
            PyDictKeyEntry *ep0 = DK_ENTRIES(keys);
            for (;;) {
                Py_ssize_t index = dictkeys_get_index(keys, i);
                if (index >= 0) {
                    assert(index < keys->dk_nentries);
                    PyDictKeyEntry *entry = &ep0[index];
                    if (PyValue_Is(entry->me_key, key)) {
                        if (PyValue_IsNull(entry->me_value)) {
                            return PyValue_Borrow(PyValue_NULL);
                        }
                        assert(_PyValue_IsHome(entry->me_value));
                        return PyValue_Borrow(entry->me_value);
                    }
                    if (entry->me_hash == hash) {
                        if (!PyValue_IsObject(entry->me_key)) {
                            return PyValue_Borrow(PyValue_NULL);
                        }
                        PyObject *ep_key = PyValue_AsKnownObjectBorrow(entry->me_key);
                        if (!PyTuple_CheckExact(ep_key)) {
                            return PyValue_Borrow(PyValue_NULL);
                        }
                        PyTupleObject *ep_tup = _PyTuple_CAST(ep_key);
                        if (Py_SIZE(ep_tup) == 2) {
                            int r0 = dict_tuple2_leaf_elem_eq(k0, ep_tup->ob_item[0]);
                            if (r0 < 0) {
                                return PyValue_Borrow(PyValue_NULL);
                            }
                            if (r0 > 0) {
                                int r1 = dict_tuple2_leaf_elem_eq(k1, ep_tup->ob_item[1]);
                                if (r1 < 0) {
                                    return PyValue_Borrow(PyValue_NULL);
                                }
                                if (r1 > 0) {
                                    if (PyValue_IsNull(entry->me_value)) {
                                        return PyValue_Borrow(PyValue_NULL);
                                    }
                                    assert(_PyValue_IsHome(entry->me_value));
                                    return PyValue_Borrow(entry->me_value);
                                }
                            }
                        }
                        else if (Py_SIZE(ep_tup) != 0) {
                            return PyValue_Borrow(PyValue_NULL);
                        }
                    }
                }
                else if (index == DKIX_EMPTY) {
                    return PyValue_Borrow(PyValue_NULL);
                }
                perturb >>= PERTURB_SHIFT;
                i = mask & (i * 5 + perturb + 1);
            }
        }
    }
    if (len <= 0 || len > 4) {
        return PyValue_Borrow(PyValue_NULL);
    }
    const PyValue *items = tup->ob_item;
    Py_uhash_t cached = FT_ATOMIC_LOAD_SSIZE_RELAXED(tup->ob_hash);
    Py_hash_t hash;
    if (cached != (Py_uhash_t)-1) {
        /* Always honor a tuple's cached hash (element __class__ mutation can
         * change future leaf hashes while the cached tuple hash stays fixed),
         * while still requiring every element to be in the closed leaf set so
         * dict_tuple_leaf_eq() stays exact. */
        for (Py_ssize_t j = 0; j < len; j++) {
            if (!dict_tuple_is_leaf(items[j])) {
                return PyValue_Borrow(PyValue_NULL);
            }
        }
        hash = (Py_hash_t)cached;
    }
    else {
        Py_uhash_t acc = _PyTuple_HASH_XXPRIME_5;
        for (Py_ssize_t j = 0; j < len; j++) {
            Py_hash_t lane;
            if (!dict_tuple_leaf_hash(items[j], &lane)) {
                return PyValue_Borrow(PyValue_NULL);
            }
            acc += (Py_uhash_t)lane * _PyTuple_HASH_XXPRIME_2;
            acc = _PyTuple_HASH_XXROTATE(acc);
            acc *= _PyTuple_HASH_XXPRIME_1;
        }
        acc += (Py_uhash_t)len ^ (_PyTuple_HASH_XXPRIME_5 ^ 3527539UL);
        if (acc == (Py_uhash_t)-1) {
            acc = 1546275796;
        }
        hash = (Py_hash_t)acc;
        FT_ATOMIC_STORE_SSIZE_RELAXED(tup->ob_hash, hash);
    }

    size_t mask = DK_MASK(keys);
    size_t perturb = (size_t)hash;
    size_t i = _PyHash_MixIndex(hash) & mask;
    PyDictKeyEntry *ep0 = DK_ENTRIES(keys);
    for (;;) {
        Py_ssize_t index = dictkeys_get_index(keys, i);
        if (index >= 0) {
            assert(index < keys->dk_nentries);
            PyDictKeyEntry *entry = &ep0[index];
            if (PyValue_Is(entry->me_key, key)) {
                if (PyValue_IsNull(entry->me_value)) {
                    return PyValue_Borrow(PyValue_NULL);
                }
                assert(_PyValue_IsHome(entry->me_value));
                return PyValue_Borrow(entry->me_value);
            }
            if (entry->me_hash == hash) {
                if (!PyValue_IsObject(entry->me_key)) {
                    return PyValue_Borrow(PyValue_NULL);
                }
                PyObject *ep_key = PyValue_AsKnownObjectBorrow(entry->me_key);
                if (!PyTuple_CheckExact(ep_key)) {
                    return PyValue_Borrow(PyValue_NULL);
                }
                PyTupleObject *ep_tup = _PyTuple_CAST(ep_key);
                if (Py_SIZE(ep_tup) == len) {
                    int eq = 1;
                    for (Py_ssize_t j = 0; j < len; j++) {
                        int r = dict_tuple_leaf_eq(items[j], ep_tup->ob_item[j]);
                        if (r < 0) {
                            return PyValue_Borrow(PyValue_NULL);
                        }
                        if (r == 0) {
                            eq = 0;
                            break;
                        }
                    }
                    if (eq) {
                        if (PyValue_IsNull(entry->me_value)) {
                            return PyValue_Borrow(PyValue_NULL);
                        }
                        assert(_PyValue_IsHome(entry->me_value));
                        return PyValue_Borrow(entry->me_value);
                    }
                }
                else if (Py_SIZE(ep_tup) != 0) {
                    return PyValue_Borrow(PyValue_NULL);
                }
            }
        }
        else if (index == DKIX_EMPTY) {
            return PyValue_Borrow(PyValue_NULL);
        }
        perturb >>= PERTURB_SHIFT;
        i = mask & (i * 5 + perturb + 1);
    }
}
#endif

/* Non-reentering lookup for an inline int, exact str, or pure-leaf exact tuple
 * key in an exact dict. Returns a borrowed value on hit, or NULL on decline
 * without touching inputs, table, or exception state. */
PyValueBorrow
_PyDict_TryGetFastBorrow(PyValueBorrow container, PyValueBorrow key)
{
#ifdef Py_GIL_DISABLED
    (void)container;
    (void)key;
    return PyValue_Borrow(PyValue_NULL);
#else
    if (Py_UNLIKELY(!PyValue_IsObject(container))) {
        return PyValue_Borrow(PyValue_NULL);
    }
    PyObject *object = PyValue_AsKnownObjectBorrow(container);
    PyTypeObject *tp = Py_TYPE(object);
    if (Py_UNLIKELY(tp != &PyDict_Type)) {
        if (!(tp->tp_flags & Py_TPFLAGS_DICT_SUBCLASS) ||
            tp->tp_as_mapping == NULL ||
            tp->tp_as_mapping->mp_subscript != _PyDict_Subscript)
        {
            return PyValue_Borrow(PyValue_NULL);
        }
    }
    PyDictObject *dict = (PyDictObject *)object;
    PyDictKeysObject *keys = dict->ma_keys;

    if (PyValue_IsObject(key)) {
        PyObject *key_obj = PyValue_AsKnownObjectBorrow(key);
        if (Py_UNLIKELY(!PyUnicode_CheckExact(key_obj))) {
            if (PyTuple_CheckExact(key_obj)) {
                return dict_try_get_fast_borrow_tuple(dict, keys, key, key_obj);
            }
            return PyValue_Borrow(PyValue_NULL);
        }
        if (!Py_UNLIKELY(keys->dk_kind == DICT_KEYS_GENERAL)) {
            Py_hash_t hash = unicode_get_hash(key_obj);
            if (!Py_UNLIKELY(hash == -1)) {
                size_t i = (size_t)hash & DK_MASK(keys);
                Py_ssize_t ix = dictkeys_get_index(keys, i);
                if (ix == DKIX_EMPTY) {
                    return PyValue_Borrow(PyValue_NULL);
                }
                if (ix >= 0) {
                    PyDictUnicodeEntry *ep = &DK_UNICODE_ENTRIES(keys)[ix];
                    PyObject *ep_key = ep->me_key;
                    if (ep_key == key_obj) {
                        assert(ix < keys->dk_nentries);
                        PyValue val = dict->ma_values != NULL
                            ? dict->ma_values->values[ix]
                            : ep->me_value;
                        assert(PyValue_IsNull(val) || _PyValue_IsHome(val));
                        return PyValue_Borrow(val);
                    }
                    return dict_try_get_fast_borrow_unicode_miss(
                        dict, key_obj, hash, i, ix, ep_key);
                }
                return dict_try_get_fast_borrow_unicode_miss(
                    dict, key_obj, hash, i, ix, NULL);
            }
        }
        return dict_try_get_fast_borrow_str_slow(dict, keys, key, key_obj);
    }

    if (PyValue_IsInlineInt(key)) {
        if (Py_UNLIKELY(keys->dk_kind != DICT_KEYS_GENERAL || dict->ma_values != NULL)) {
            return PyValue_Borrow(PyValue_NULL);
        }
        Py_hash_t hash = _PyLong_WordHash(PyValue_InlineInt64(key));
        size_t i = _PyHash_MixIndex(hash) & DK_MASK(keys);
        Py_ssize_t ix = dictkeys_get_index(keys, i);
        if (ix == DKIX_EMPTY) {
            return PyValue_Borrow(PyValue_NULL);
        }
        if (ix >= 0) {
            assert(ix < keys->dk_nentries);
            PyDictKeyEntry *entry = &DK_ENTRIES(keys)[ix];
            if (_PyValue_IsSameWord(entry->me_key, key)) {
                PyValue val = entry->me_value;
                assert(PyValue_IsNull(val) || _PyValue_IsHome(val));
                return PyValue_Borrow(val);
            }
            if (entry->me_hash == hash && !PyValue_IsInlineInt(entry->me_key)) {
                return PyValue_Borrow(PyValue_NULL);
            }
        }
        return dict_try_get_fast_borrow_int_miss(keys, key, hash, i);
    }

    return PyValue_Borrow(PyValue_NULL);
#endif
}

static inline int
dict_fast_borrowed_elem_eq(PyValue a, PyValue b)
{
    if (PyValue_IsInlineInt(a)) {
        if (PyValue_IsInlineInt(b)) {
            return _PyValue_Word(a) == _PyValue_Word(b) ? 1 : 0;
        }
        return -1;
    }
    if (!PyValue_IsObject(a) || !PyValue_IsObject(b)) {
        return -1;
    }
    PyObject *ao = PyValue_AsKnownObjectBorrow(a);
    PyObject *bo = PyValue_AsKnownObjectBorrow(b);
    if (ao == bo) {
        return 1;
    }
    if (PyUnicode_CheckExact(ao) && PyUnicode_CheckExact(bo)) {
        if (PyUnicode_GET_LENGTH(ao) != PyUnicode_GET_LENGTH(bo)) {
            return 0;
        }
        Py_hash_t ha = unicode_get_hash(ao);
        Py_hash_t hb = unicode_get_hash(bo);
        if (ha != -1 && hb != -1 && ha != hb) {
            return 0;
        }
        return dict_unicode_eq(ao, bo) ? 1 : 0;
    }
    if (PyBytes_CheckExact(ao) && PyBytes_CheckExact(bo)) {
        return dict_bytes_eq(ao, bo) ? 1 : 0;
    }
    return -1;
}

static inline int
value_is_exact_int2_tuple(PyValueBorrow v, uintptr_t *k0, uintptr_t *k1)
{
    if (!PyValue_IsObject(v)) {
        return 0;
    }
    PyObject *o = _PyValue_AsKnownObjectBorrowPointer(v);
    if (!PyTuple_CheckExact(o) || Py_SIZE(o) != 2) {
        return 0;
    }
    PyTupleObject *t = (PyTupleObject *)o;
    PyValue e0 = t->ob_item[0];
    PyValue e1 = t->ob_item[1];
    if (!PyValue_IsInlineInt(e0) || !PyValue_IsInlineInt(e1)) {
        return 0;
    }
    *k0 = _PyValue_Word(e0);
    *k1 = _PyValue_Word(e1);
    return 1;
}

static inline int
value_is_exact_int3_tuple(PyValueBorrow v, uintptr_t *k0, uintptr_t *k1,
                          uintptr_t *k2)
{
    if (!PyValue_IsObject(v)) {
        return 0;
    }
    PyObject *o = _PyValue_AsKnownObjectBorrowPointer(v);
    if (!PyTuple_CheckExact(o) || Py_SIZE(o) != 3) {
        return 0;
    }
    PyTupleObject *t = (PyTupleObject *)o;
    PyValue e0 = t->ob_item[0];
    PyValue e1 = t->ob_item[1];
    PyValue e2 = t->ob_item[2];
    if (!PyValue_IsInlineInt(e0) || !PyValue_IsInlineInt(e1) ||
        !PyValue_IsInlineInt(e2))
    {
        return 0;
    }
    *k0 = _PyValue_Word(e0);
    *k1 = _PyValue_Word(e1);
    *k2 = _PyValue_Word(e2);
    return 1;
}

/* Return an owned value when a non-reentering lookup proves a hit for an
 * inline int or exact str key in an exact dict.  Declining leaves the inputs,
 * table, and exception state untouched. */
PyValue
_PyDict_TryGetFirstProbeValue(PyValueBorrow container, PyValueBorrow key)
{
    PyValueBorrow hit = _PyDict_TryGetFastBorrow(container, key);
    if (PyValue_IsNull(hit)) {
        return PyValue_NULL;
    }
    return PyValue_DUP(hit);
}

static inline int
compare_generic(PyDictObject *mp, PyDictKeysObject *dk,
                void *ep0, Py_ssize_t ix, const void *key_ptr, Py_hash_t hash)
{
    PyValueBorrow key = *(const PyValueBorrow *)key_ptr;
    PyDictKeyEntry *ep = &((PyDictKeyEntry *)ep0)[ix];
    assert(!PyValue_IsNull(ep->me_key));
    if (PyValue_Is(ep->me_key, key)) return 1;
    if (ep->me_hash == hash) {
        if (PyValue_IsInlineInt(key) && PyValue_IsInlineInt(ep->me_key)) {
            return 0;
        }
        if (PyValue_IsObject(key) && PyValue_IsObject(ep->me_key)) {
            PyObject *ko = _PyValue_AsKnownObjectBorrowPointer(key);
            PyObject *eo = _PyValue_AsKnownObjectBorrowPointer(ep->me_key);
            if (PyUnicode_CheckExact(ko) && PyUnicode_CheckExact(eo)) {
                return dict_unicode_eq(eo, ko) ? 1 : 0;
            }
            if (PyBytes_CheckExact(ko) && PyBytes_CheckExact(eo)) {
                return dict_bytes_eq(eo, ko) ? 1 : 0;
            }
            if (PyTuple_CheckExact(ko) && PyTuple_CheckExact(eo)) {
                Py_ssize_t n = Py_SIZE(ko);
                Py_ssize_t en = Py_SIZE(eo);
                if (n != en) {
                    if (n == 0 || en == 0) {
                        return 0;
                    }
                }
                else if (n == 2) {
                    PyTupleObject *kt = (PyTupleObject *)ko;
                    PyTupleObject *et = (PyTupleObject *)eo;
                    int r0 = dict_fast_borrowed_elem_eq(kt->ob_item[0], et->ob_item[0]);
                    if (r0 == 0) {
                        return 0;
                    }
                    if (r0 > 0) {
                        int r1 = dict_fast_borrowed_elem_eq(kt->ob_item[1], et->ob_item[1]);
                        if (r1 >= 0) {
                            return r1;
                        }
                    }
                }
                else if (n == 3) {
                    PyTupleObject *kt = (PyTupleObject *)ko;
                    PyTupleObject *et = (PyTupleObject *)eo;
                    int r0 = dict_fast_borrowed_elem_eq(kt->ob_item[0], et->ob_item[0]);
                    if (r0 == 0) {
                        return 0;
                    }
                    if (r0 > 0) {
                        int r1 = dict_fast_borrowed_elem_eq(kt->ob_item[1], et->ob_item[1]);
                        if (r1 == 0) {
                            return 0;
                        }
                        if (r1 > 0) {
                            int r2 = dict_fast_borrowed_elem_eq(kt->ob_item[2], et->ob_item[2]);
                            if (r2 >= 0) {
                                return r2;
                            }
                        }
                    }
                }
            }
        }
        PyValue startkey = PyValue_DUP(ep->me_key);
        uintptr_t startkey_word = _PyValue_Word(startkey);
        int cmp = _PyValue_RichCompareBool(startkey, key, Py_EQ);
        PyValue_CLOSE(startkey);
        if (cmp < 0) return DKIX_ERROR;
        if (dk == mp->ma_keys && _PyValue_Word(ep->me_key) == startkey_word) return cmp;
        return DKIX_KEY_CHANGED;
    }
    return 0;
}

static Py_ssize_t
dictkeys_generic_lookup(PyDictObject *mp, PyDictKeysObject* dk, PyValueBorrow key, Py_hash_t hash)
{
    return do_lookup(mp, dk, &key, hash, compare_generic);
}

static bool
check_keys_unicode(PyDictKeysObject *dk, PyObject *key)
{
    return PyUnicode_CheckExact(key) && (dk->dk_kind != DICT_KEYS_GENERAL);
}

static Py_NO_INLINE Py_hash_t
compute_unicode_key_hash(PyObject *key)
{
    assert(PyUnicode_CheckExact(key));
    Py_hash_t hash = PyUnicode_Type.tp_hash(key);
    assert(hash != -1);
    return hash;
}

static inline Py_hash_t
hash_unicode_key(PyObject *key)
{
    assert(PyUnicode_CheckExact(key));
    Py_hash_t hash = unicode_get_hash(key);
    if (Py_UNLIKELY(hash == -1)) {
        hash = compute_unicode_key_hash(key);
    }
    return hash;
}


static Py_ssize_t
unicodekeys_lookup_split(PyDictKeysObject* dk, PyObject *key, Py_hash_t hash)
{
    Py_ssize_t ix;
    assert(dk->dk_kind == DICT_KEYS_SPLIT);
    assert(PyUnicode_CheckExact(key));

    ix = unicodekeys_lookup_unicode(dk, key, hash);
    return ix;
}

/* Lookup a string in a (all unicode) dict keys.
 * Returns DKIX_ERROR if key is not a string,
 * or if the dict keys is not all strings.
 * If the keys is present then return the index of key.
 * If the key is not present then return DKIX_EMPTY.
 */
Py_ssize_t
_PyDictKeys_StringLookup(PyDictKeysObject* dk, PyObject *key)
{
    if (!check_keys_unicode(dk, key)) {
        return DKIX_ERROR;
    }
    Py_hash_t hash = hash_unicode_key(key);
    return unicodekeys_lookup_unicode(dk, key, hash);
}

Py_ssize_t
_PyDictKeys_StringLookupAndVersion(PyDictKeysObject *dk, PyObject *key, uint32_t *version)
{
    if (!check_keys_unicode(dk, key)) {
        return DKIX_ERROR;
    }
    Py_ssize_t ix;
    Py_hash_t hash = hash_unicode_key(key);
    LOCK_KEYS(dk);
    ix = unicodekeys_lookup_unicode(dk, key, hash);
    *version = _PyDictKeys_GetVersionForCurrentState(_PyInterpreterState_GET(), dk);
    UNLOCK_KEYS(dk);
    return ix;
}

/* Like _PyDictKeys_StringLookup() but only works on split keys.  Note
 * that in free-threaded builds this locks the keys object as required.
 */
Py_ssize_t
_PyDictKeys_StringLookupSplit(PyDictKeysObject* dk, PyObject *key)
{
    assert(dk->dk_kind == DICT_KEYS_SPLIT);
    assert(PyUnicode_CheckExact(key));
    Py_hash_t hash = unicode_get_hash(key);
    if (hash == -1) {
        hash = _PyValue_Hash(PyValue_FromObjectBorrow(key));
        if (hash == -1) {
            PyErr_Clear();
            return DKIX_ERROR;
        }
    }
    return unicodekeys_lookup_split(dk, key, hash);
}

/*
The basic lookup function used by all operations.
This is based on Algorithm D from Knuth Vol. 3, Sec. 6.4.
Open addressing is preferred over chaining since the link overhead for
chaining would be substantial (100% with typical malloc overhead).

The initial probe index is computed as hash mod the table size. Subsequent
probe indices are computed as explained earlier.

All arithmetic on hash should ignore overflow.

_Py_dict_lookup() is general-purpose, and may return DKIX_ERROR if (and only if) a
comparison raises an exception.
When the key isn't found a DKIX_EMPTY is returned.
*/
/* The lookups that compare keys through the general path: a general table,
   or a key that is not an exact str in a table of str keys. A comparison can
   run Python code that changes the table, and then the lookup starts again
   from _Py_dict_lookup(). */
static Py_NO_INLINE Py_ssize_t
dict_lookup_general_slow(PyDictObject *mp, PyValueBorrow key, Py_hash_t hash,
                         PyValueBorrow *value_addr)
{
    PyDictKeysObject *dk = mp->ma_keys;
    DictKeysKind kind = dk->dk_kind;
    Py_ssize_t ix;

    if (kind != DICT_KEYS_GENERAL) {
        assert(!value_is_exact_unicode(key));
        INCREF_KEYS_FT(dk);
        LOCK_KEYS_IF_SPLIT(dk, kind);

        ix = unicodekeys_lookup_generic(mp, dk, key, hash);

        UNLOCK_KEYS_IF_SPLIT(dk, kind);
        DECREF_KEYS_FT(dk, IS_DICT_SHARED(mp));
        if (ix == DKIX_KEY_CHANGED) {
            return (_Py_dict_lookup)(mp, key, hash, value_addr);
        }

        if (ix >= 0) {
            if (kind == DICT_KEYS_SPLIT) {
                *value_addr = PyValue_Borrow(mp->ma_values->values[ix]);
            }
            else {
                *value_addr = PyValue_Borrow(DK_UNICODE_ENTRIES(dk)[ix].me_value);
            }
        }
        else {
            *value_addr = PyValue_Borrow(PyValue_NULL);
        }
        return ix;
    }

    ix = dictkeys_generic_lookup(mp, dk, key, hash);
    if (ix == DKIX_KEY_CHANGED) {
        return (_Py_dict_lookup)(mp, key, hash, value_addr);
    }
    if (ix >= 0) {
        *value_addr = PyValue_Borrow(DK_ENTRIES(dk)[ix].me_value);
    }
    else {
        *value_addr = PyValue_Borrow(PyValue_NULL);
    }
    return ix;
}

static Py_NO_INLINE Py_ssize_t _Py_HOT_FUNCTION
dict_lookup_general_tuple3(PyDictObject *mp, PyValueBorrow key,
                           Py_hash_t hash, Py_ssize_t ix,
                           PyValueBorrow *value_addr)
{
    PyDictKeysObject *dk = mp->ma_keys;
    size_t mask = DK_MASK(dk);
    size_t i = _PyHash_MixIndex(hash) & mask;
    PyDictKeyEntry *ep0 = DK_ENTRIES(dk);
    PyTupleObject *kt = (PyTupleObject *)_PyValue_AsKnownObjectBorrowPointer(key);
    assert(PyTuple_CheckExact(kt) && Py_SIZE(kt) == 3);
    size_t perturb = (size_t)hash;
    PyValue k0 = kt->ob_item[0];
    PyValue k1 = kt->ob_item[1];
    PyValue k2 = kt->ob_item[2];
    if (PyValue_IsInlineInt(k0) && PyValue_IsInlineInt(k1) &&
        PyValue_IsInlineInt(k2))
    {
        uintptr_t w0 = _PyValue_Word(k0);
        uintptr_t w1 = _PyValue_Word(k1);
        uintptr_t w2 = _PyValue_Word(k2);
        for (;;) {
            if (ix >= 0) {
                PyDictKeyEntry *ep = &ep0[ix];
                if (PyValue_Is(ep->me_key, key)) {
                    *value_addr = PyValue_Borrow(ep->me_value);
                    return ix;
                }
                if (ep->me_hash == hash) {
                    uintptr_t e0, e1, e2;
                    if (value_is_exact_int3_tuple(PyValue_Borrow(ep->me_key),
                                                  &e0, &e1, &e2))
                    {
                        if (e0 == w0 && e1 == w1 && e2 == w2) {
                            *value_addr = PyValue_Borrow(ep->me_value);
                            return ix;
                        }
                    }
                    else {
                        return dict_lookup_general_slow(mp, key, hash, value_addr);
                    }
                }
            }
            else if (ix == DKIX_EMPTY) {
                *value_addr = PyValue_Borrow(PyValue_NULL);
                return DKIX_EMPTY;
            }
            perturb >>= PERTURB_SHIFT;
            i = mask & (i * 5 + perturb + 1);
            ix = dictkeys_get_index(dk, i);
        }
    }
    for (;;) {
        if (ix >= 0) {
            PyDictKeyEntry *ep = &ep0[ix];
            if (PyValue_Is(ep->me_key, key)) {
                *value_addr = PyValue_Borrow(ep->me_value);
                return ix;
            }
            if (ep->me_hash == hash) {
                if (PyValue_IsObject(ep->me_key)) {
                    PyObject *eo = _PyValue_AsKnownObjectBorrowPointer(ep->me_key);
                    if (PyTuple_CheckExact(eo)) {
                        if (Py_SIZE(eo) == 0) {
                            goto next_t3_probe;
                        }
                        if (Py_SIZE(eo) == 3) {
                            PyTupleObject *et = (PyTupleObject *)eo;
                            int eq0 = dict_fast_borrowed_elem_eq(et->ob_item[0], k0);
                            if (eq0 == 0) {
                                goto next_t3_probe;
                            }
                            if (eq0 == 1) {
                                int eq1 = dict_fast_borrowed_elem_eq(et->ob_item[1], k1);
                                if (eq1 == 0) {
                                    goto next_t3_probe;
                                }
                                if (eq1 == 1) {
                                    int eq2 = dict_fast_borrowed_elem_eq(et->ob_item[2], k2);
                                    if (eq2 == 1) {
                                        *value_addr = PyValue_Borrow(ep->me_value);
                                        return ix;
                                    }
                                    if (eq2 == 0) {
                                        goto next_t3_probe;
                                    }
                                }
                            }
                        }
                    }
                }
                return dict_lookup_general_slow(mp, key, hash, value_addr);
            }
        }
        else if (ix == DKIX_EMPTY) {
            *value_addr = PyValue_Borrow(PyValue_NULL);
            return DKIX_EMPTY;
        }
    next_t3_probe:
        perturb >>= PERTURB_SHIFT;
        i = mask & (i * 5 + perturb + 1);
        ix = dictkeys_get_index(dk, i);
    }
}

static Py_NO_INLINE Py_ssize_t _Py_HOT_FUNCTION
dict_lookup_general(PyDictObject *mp, PyValueBorrow key, Py_hash_t hash,
                    PyValueBorrow *value_addr)
{
    PyDictKeysObject *dk = mp->ma_keys;
    if (dk->dk_kind == DICT_KEYS_GENERAL) {
        size_t mask = DK_MASK(dk);
        size_t i = _PyHash_MixIndex(hash) & mask;
        Py_ssize_t ix = dictkeys_get_index(dk, i);
        if (ix == DKIX_EMPTY) {
            *value_addr = PyValue_Borrow(PyValue_NULL);
            return DKIX_EMPTY;
        }
        PyDictKeyEntry *ep0 = DK_ENTRIES(dk);
        if (ix >= 0) {
            PyDictKeyEntry *ep = &ep0[ix];
            if (PyValue_Is(ep->me_key, key)) {
                *value_addr = PyValue_Borrow(ep->me_value);
                return ix;
            }
        }
        if (PyValue_IsInlineInt(key)) {
            if (ix >= 0 && ep0[ix].me_hash == hash &&
                !PyValue_IsInlineInt(ep0[ix].me_key))
            {
                return dict_lookup_general_slow(mp, key, hash, value_addr);
            }
            size_t perturb = (size_t)hash;
            for (;;) {
                perturb >>= PERTURB_SHIFT;
                i = mask & (i * 5 + perturb + 1);
                ix = dictkeys_get_index(dk, i);
                if (ix >= 0) {
                    PyDictKeyEntry *ep = &ep0[ix];
                    if (PyValue_Is(ep->me_key, key)) {
                        *value_addr = PyValue_Borrow(ep->me_value);
                        return ix;
                    }
                    if (ep->me_hash == hash && !PyValue_IsInlineInt(ep->me_key)) {
                        return dict_lookup_general_slow(mp, key, hash, value_addr);
                    }
                }
                else if (ix == DKIX_EMPTY) {
                    *value_addr = PyValue_Borrow(PyValue_NULL);
                    return DKIX_EMPTY;
                }
            }
        }
        if (PyValue_IsObject(key)) {
            PyObject *ko = _PyValue_AsKnownObjectBorrowPointer(key);
            if (PyUnicode_CheckExact(ko)) {
                size_t perturb = (size_t)hash;
                for (;;) {
                    if (ix >= 0) {
                        PyDictKeyEntry *ep = &ep0[ix];
                        if (PyValue_Is(ep->me_key, key)) {
                            *value_addr = PyValue_Borrow(ep->me_value);
                            return ix;
                        }
                        if (ep->me_hash == hash) {
                            if (value_is_exact_unicode(ep->me_key)) {
                                PyObject *eo = _PyValue_AsKnownObjectBorrowPointer(ep->me_key);
                                if (PyUnicode_GET_LENGTH(eo) == PyUnicode_GET_LENGTH(ko) &&
                                    dict_unicode_eq(eo, ko))
                                {
                                    *value_addr = PyValue_Borrow(ep->me_value);
                                    return ix;
                                }
                            }
                            else {
                                return dict_lookup_general_slow(mp, key, hash, value_addr);
                            }
                        }
                    }
                    else if (ix == DKIX_EMPTY) {
                        *value_addr = PyValue_Borrow(PyValue_NULL);
                        return DKIX_EMPTY;
                    }
                    perturb >>= PERTURB_SHIFT;
                    i = mask & (i * 5 + perturb + 1);
                    ix = dictkeys_get_index(dk, i);
                }
            }
            if (PyTuple_CheckExact(ko)) {
                Py_ssize_t n = Py_SIZE(ko);
                if (n == 2) {
                    PyTupleObject *kt = (PyTupleObject *)ko;
                    PyValue k0 = kt->ob_item[0];
                    PyValue k1 = kt->ob_item[1];
                    size_t perturb = (size_t)hash;
                    if (PyValue_IsInlineInt(k0) && PyValue_IsInlineInt(k1)) {
                        uintptr_t w0 = _PyValue_Word(k0);
                        uintptr_t w1 = _PyValue_Word(k1);
                        for (;;) {
                            if (ix >= 0) {
                                PyDictKeyEntry *ep = &ep0[ix];
                                if (PyValue_Is(ep->me_key, key)) {
                                    *value_addr = PyValue_Borrow(ep->me_value);
                                    return ix;
                                }
                                if (ep->me_hash == hash) {
                                    uintptr_t e0, e1;
                                    if (value_is_exact_int2_tuple(
                                            PyValue_Borrow(ep->me_key), &e0, &e1))
                                    {
                                        if (e0 == w0 && e1 == w1) {
                                            *value_addr = PyValue_Borrow(ep->me_value);
                                            return ix;
                                        }
                                    }
                                    else {
                                        /* Colliding non-(int51,int51) key (e.g. (1.0, True) or
                                           custom __eq__): defer to full general lookup. */
                                        return dict_lookup_general_slow(
                                            mp, key, hash, value_addr);
                                    }
                                }
                            }
                            else if (ix == DKIX_EMPTY) {
                                *value_addr = PyValue_Borrow(PyValue_NULL);
                                return DKIX_EMPTY;
                            }
                            perturb >>= PERTURB_SHIFT;
                            i = mask & (i * 5 + perturb + 1);
                            ix = dictkeys_get_index(dk, i);
                        }
                    }
                    if (PyValue_IsObject(k0) && PyValue_IsObject(k1)) {
                        PyObject *s0 = _PyValue_AsKnownObjectBorrowPointer(k0);
                        PyObject *s1 = _PyValue_AsKnownObjectBorrowPointer(k1);
                        if (PyUnicode_CheckExact(s0) && PyUnicode_CheckExact(s1)) {
                            Py_ssize_t l0 = PyUnicode_GET_LENGTH(s0);
                            Py_ssize_t l1 = PyUnicode_GET_LENGTH(s1);
                            Py_hash_t h0 = unicode_get_hash(s0);
                            Py_hash_t h1 = unicode_get_hash(s1);
                            for (;;) {
                                if (ix >= 0) {
                                    PyDictKeyEntry *ep = &ep0[ix];
                                    if (PyValue_Is(ep->me_key, key)) {
                                        *value_addr = PyValue_Borrow(ep->me_value);
                                        return ix;
                                    }
                                    if (ep->me_hash == hash) {
                                        if (PyValue_IsObject(ep->me_key)) {
                                            PyObject *eo =
                                                _PyValue_AsKnownObjectBorrowPointer(ep->me_key);
                                            if (PyTuple_CheckExact(eo)) {
                                                if (Py_SIZE(eo) == 0) {
                                                    goto next_str2_probe;
                                                }
                                                if (Py_SIZE(eo) != 2) {
                                                    return dict_lookup_general_slow(
                                                        mp, key, hash, value_addr);
                                                }
                                                PyTupleObject *et = (PyTupleObject *)eo;
                                                PyValue e0 = et->ob_item[0];
                                                if (!_PyValue_IsSameWord(e0, k0)) {
                                                    if (!PyValue_IsObject(e0)) {
                                                        if (PyValue_IsInlineInt(e0) ||
                                                            PyValue_IsInlineFloat(e0)) {
                                                            goto next_str2_probe;
                                                        }
                                                        return dict_lookup_general_slow(
                                                            mp, key, hash, value_addr);
                                                    }
                                                    PyObject *eo0 =
                                                        _PyValue_AsKnownObjectBorrowPointer(e0);
                                                    if (!PyUnicode_CheckExact(eo0)) {
                                                        if (PyLong_CheckExact(eo0) ||
                                                            PyFloat_CheckExact(eo0) ||
                                                            PyBool_Check(eo0) ||
                                                            eo0 == Py_None) {
                                                            goto next_str2_probe;
                                                        }
                                                        return dict_lookup_general_slow(
                                                            mp, key, hash, value_addr);
                                                    }
                                                    if (PyUnicode_GET_LENGTH(eo0) != l0) {
                                                        goto next_str2_probe;
                                                    }
                                                    Py_hash_t eh0 = unicode_get_hash(eo0);
                                                    if (h0 != -1 && eh0 != -1 && eh0 != h0) {
                                                        goto next_str2_probe;
                                                    }
                                                    if (!dict_unicode_eq(eo0, s0)) {
                                                        goto next_str2_probe;
                                                    }
                                                }
                                                PyValue e1 = et->ob_item[1];
                                                if (!_PyValue_IsSameWord(e1, k1)) {
                                                    if (!PyValue_IsObject(e1)) {
                                                        if (PyValue_IsInlineInt(e1) ||
                                                            PyValue_IsInlineFloat(e1)) {
                                                            goto next_str2_probe;
                                                        }
                                                        return dict_lookup_general_slow(
                                                            mp, key, hash, value_addr);
                                                    }
                                                    PyObject *eo1 =
                                                        _PyValue_AsKnownObjectBorrowPointer(e1);
                                                    if (!PyUnicode_CheckExact(eo1)) {
                                                        if (PyLong_CheckExact(eo1) ||
                                                            PyFloat_CheckExact(eo1) ||
                                                            PyBool_Check(eo1) ||
                                                            eo1 == Py_None) {
                                                            goto next_str2_probe;
                                                        }
                                                        return dict_lookup_general_slow(
                                                            mp, key, hash, value_addr);
                                                    }
                                                    if (PyUnicode_GET_LENGTH(eo1) != l1) {
                                                        goto next_str2_probe;
                                                    }
                                                    Py_hash_t eh1 = unicode_get_hash(eo1);
                                                    if (h1 != -1 && eh1 != -1 && eh1 != h1) {
                                                        goto next_str2_probe;
                                                    }
                                                    if (!dict_unicode_eq(eo1, s1)) {
                                                        goto next_str2_probe;
                                                    }
                                                }
                                                *value_addr = PyValue_Borrow(ep->me_value);
                                                return ix;
                                            }
                                        }
                                        return dict_lookup_general_slow(
                                            mp, key, hash, value_addr);
                                    }
                                }
                                else if (ix == DKIX_EMPTY) {
                                    *value_addr = PyValue_Borrow(PyValue_NULL);
                                    return DKIX_EMPTY;
                                }
                            next_str2_probe:
                                perturb >>= PERTURB_SHIFT;
                                i = mask & (i * 5 + perturb + 1);
                                ix = dictkeys_get_index(dk, i);
                            }
                        }
#ifndef Py_GIL_DISABLED
                        else if (PyBytes_CheckExact(s0) && PyBytes_CheckExact(s1)) {
                            Py_ssize_t l0 = Py_SIZE(s0);
                            Py_ssize_t l1 = Py_SIZE(s1);
                            Py_hash_t h0 = _PyBytes_GET_CACHED_HASH(_PyBytes_CAST(s0));
                            Py_hash_t h1 = _PyBytes_GET_CACHED_HASH(_PyBytes_CAST(s1));
                            for (;;) {
                                if (ix >= 0) {
                                    PyDictKeyEntry *ep = &ep0[ix];
                                    if (PyValue_Is(ep->me_key, key)) {
                                        *value_addr = PyValue_Borrow(ep->me_value);
                                        return ix;
                                    }
                                    if (ep->me_hash == hash) {
                                        if (PyValue_IsObject(ep->me_key)) {
                                            PyObject *eo =
                                                _PyValue_AsKnownObjectBorrowPointer(ep->me_key);
                                            if (PyTuple_CheckExact(eo)) {
                                                if (Py_SIZE(eo) == 0) {
                                                    goto next_bytes2_probe;
                                                }
                                                if (Py_SIZE(eo) != 2) {
                                                    return dict_lookup_general_slow(
                                                        mp, key, hash, value_addr);
                                                }
                                                PyTupleObject *et = (PyTupleObject *)eo;
                                                PyValue e0 = et->ob_item[0];
                                                if (!_PyValue_IsSameWord(e0, k0)) {
                                                    if (!PyValue_IsObject(e0)) {
                                                        return dict_lookup_general_slow(
                                                            mp, key, hash, value_addr);
                                                    }
                                                    PyObject *eo0 =
                                                        _PyValue_AsKnownObjectBorrowPointer(e0);
                                                    if (!PyBytes_CheckExact(eo0)) {
                                                        return dict_lookup_general_slow(
                                                            mp, key, hash, value_addr);
                                                    }
                                                    if (Py_SIZE(eo0) != l0) {
                                                        goto next_bytes2_probe;
                                                    }
                                                    Py_hash_t eh0 = _PyBytes_GET_CACHED_HASH(
                                                        _PyBytes_CAST(eo0));
                                                    if (h0 != -1 && eh0 != -1 && eh0 != h0) {
                                                        goto next_bytes2_probe;
                                                    }
                                                    if (!dict_bytes_eq(eo0, s0)) {
                                                        goto next_bytes2_probe;
                                                    }
                                                }
                                                PyValue e1 = et->ob_item[1];
                                                if (!_PyValue_IsSameWord(e1, k1)) {
                                                    if (!PyValue_IsObject(e1)) {
                                                        return dict_lookup_general_slow(
                                                            mp, key, hash, value_addr);
                                                    }
                                                    PyObject *eo1 =
                                                        _PyValue_AsKnownObjectBorrowPointer(e1);
                                                    if (!PyBytes_CheckExact(eo1)) {
                                                        return dict_lookup_general_slow(
                                                            mp, key, hash, value_addr);
                                                    }
                                                    if (Py_SIZE(eo1) != l1) {
                                                        goto next_bytes2_probe;
                                                    }
                                                    Py_hash_t eh1 = _PyBytes_GET_CACHED_HASH(
                                                        _PyBytes_CAST(eo1));
                                                    if (h1 != -1 && eh1 != -1 && eh1 != h1) {
                                                        goto next_bytes2_probe;
                                                    }
                                                    if (!dict_bytes_eq(eo1, s1)) {
                                                        goto next_bytes2_probe;
                                                    }
                                                }
                                                *value_addr = PyValue_Borrow(ep->me_value);
                                                return ix;
                                            }
                                        }
                                        return dict_lookup_general_slow(
                                            mp, key, hash, value_addr);
                                    }
                                }
                                else if (ix == DKIX_EMPTY) {
                                    *value_addr = PyValue_Borrow(PyValue_NULL);
                                    return DKIX_EMPTY;
                                }
                            next_bytes2_probe:
                                perturb >>= PERTURB_SHIFT;
                                i = mask & (i * 5 + perturb + 1);
                                ix = dictkeys_get_index(dk, i);
                            }
                        }
#endif
                    }
                    for (;;) {
                        if (ix >= 0) {
                            PyDictKeyEntry *ep = &ep0[ix];
                            if (PyValue_Is(ep->me_key, key)) {
                                *value_addr = PyValue_Borrow(ep->me_value);
                                return ix;
                            }
                            if (ep->me_hash == hash) {
                                if (PyValue_IsObject(ep->me_key)) {
                                    PyObject *eo =
                                        _PyValue_AsKnownObjectBorrowPointer(ep->me_key);
                                    if (PyTuple_CheckExact(eo)) {
                                        if (Py_SIZE(eo) == 0) {
                                            goto next_t2_probe;
                                        }
                                        if (Py_SIZE(eo) != 2) {
                                            return dict_lookup_general_slow(
                                                mp, key, hash, value_addr);
                                        }
                                        PyTupleObject *et = (PyTupleObject *)eo;
                                        int eq0 = dict_fast_borrowed_elem_eq(
                                            et->ob_item[0], k0);
                                        if (eq0 == 0) {
                                            goto next_t2_probe;
                                        }
                                        if (eq0 == 1) {
                                            int eq1 = dict_fast_borrowed_elem_eq(
                                                et->ob_item[1], k1);
                                            if (eq1 == 1) {
                                                *value_addr = PyValue_Borrow(ep->me_value);
                                                return ix;
                                            }
                                            if (eq1 == 0) {
                                                goto next_t2_probe;
                                            }
                                        }
                                    }
                                }
                                return dict_lookup_general_slow(
                                    mp, key, hash, value_addr);
                            }
                        }
                        else if (ix == DKIX_EMPTY) {
                            *value_addr = PyValue_Borrow(PyValue_NULL);
                            return DKIX_EMPTY;
                        }
                    next_t2_probe:
                        perturb >>= PERTURB_SHIFT;
                        i = mask & (i * 5 + perturb + 1);
                        ix = dictkeys_get_index(dk, i);
                    }
                }
                if (n == 3) {
                    return dict_lookup_general_tuple3(
                        mp, key, hash, ix, value_addr);
                }
            }
        }
    }
    return dict_lookup_general_slow(mp, key, hash, value_addr);
}

static Py_NO_INLINE Py_ssize_t _Py_HOT_FUNCTION
dict_lookup_unicode_miss(PyDictObject *mp, PyObject *key_obj, Py_hash_t hash,
                         size_t i, Py_ssize_t ix, PyObject *ep_key,
                         PyValueBorrow *value_addr)
{
    return dict_lookup_unicode_miss_impl(
        mp, key_obj, hash, i, ix, ep_key, value_addr);
}

static inline Py_ALWAYS_INLINE Py_ssize_t
dict_lookup_inline(PyDictObject *mp, PyValueBorrow key, Py_hash_t hash,
                   PyValueBorrow *value_addr)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(mp);
    PyDictKeysObject *dk = mp->ma_keys;
    DictKeysKind kind = dk->dk_kind;
    if (Py_UNLIKELY(kind == DICT_KEYS_GENERAL || !value_is_exact_unicode(key))) {
        return dict_lookup_general(mp, key, hash, value_addr);
    }
    /* An exact str in a table of str keys: no comparison can run Python. */
    PyObject *key_obj = _PyValue_AsKnownObjectBorrowPointer(key);
    size_t i = (size_t)hash & DK_MASK(dk);
    Py_ssize_t ix = dictkeys_get_index(dk, i);
    if (ix == DKIX_EMPTY) {
        *value_addr = PyValue_Borrow(PyValue_NULL);
        return DKIX_EMPTY;
    }
    PyObject *ep_key = NULL;
    if (ix >= 0) {
        PyDictUnicodeEntry *ep = &DK_UNICODE_ENTRIES(dk)[ix];
        ep_key = FT_ATOMIC_LOAD_PTR_CONSUME(ep->me_key);
        if (ep_key == key_obj) {
            if (kind == DICT_KEYS_SPLIT) {
                *value_addr = PyValue_Borrow(mp->ma_values->values[ix]);
            }
            else {
                *value_addr = PyValue_Borrow(ep->me_value);
            }
            return ix;
        }
    }
    return dict_lookup_unicode_miss(mp, key_obj, hash, i, ix, ep_key, value_addr);
}

Py_ssize_t
(_Py_dict_lookup)(PyDictObject *mp, PyValueBorrow key, Py_hash_t hash,
                  PyValueBorrow *value_addr)
{
    return dict_lookup_inline(mp, key, hash, value_addr);
}

/* The caller keeps the dictionary and query alive through equality callbacks.
 * Acquire the result before returning to any input-owner cleanup. */
static int
dict_lookup_value(PyDictObject *mp, PyValueBorrow key, Py_hash_t hash,
                  PyValue *result)
{
    *result = PyValue_NULL;
    PyValueBorrow value = PyValue_Borrow(PyValue_NULL);
    Py_ssize_t ix = dict_lookup_inline(mp, key, hash, &value);
    if (ix == DKIX_ERROR) {
        return -1;
    }
    if (PyValue_IsNull(value)) {
        return 0;
    }
    assert(ix >= 0);
    assert(PyValue_IsLanguageValue(value));
    _PyValue_RecheckHome(value);
    *result = PyValue_DUP(value);
    return 1;
}

#ifndef Py_GIL_DISABLED
/* The value of the exact str key (with a cached hash) in a dictionary whose
 * keys are all str, as an owner in *result: 1, or 0 and PyValue_NULL if the
 * key is absent.  No comparison can run Python, so the caller needs no pins. */
int
_PyDict_GetUnicodeValue(PyDictObject *mp, PyObject *key, PyValue *result)
{
    PyDictKeysObject *dk = mp->ma_keys;
    assert(PyDict_CheckExact(mp));
    assert(dk->dk_kind != DICT_KEYS_GENERAL);
    assert(PyUnicode_CheckExact(key));
    Py_hash_t hash = PyUnstable_Unicode_GET_CACHED_HASH(key);
    assert(hash != -1);
    Py_ssize_t ix = unicodekeys_lookup_unicode_fast(dk, key, hash);
    if (ix < 0) {
        *result = PyValue_NULL;
        return 0;
    }
    PyValue value = dk->dk_kind == DICT_KEYS_SPLIT
        ? mp->ma_values->values[ix]
        : DK_UNICODE_ENTRIES(dk)[ix].me_value;
    if (PyValue_IsNull(value)) {
        *result = PyValue_NULL;
        return 0;
    }
    _PyValue_RecheckHome(value);
    *result = PyValue_DUP(value);
    return 1;
}
#endif

/* The value of the exact str key (with a cached hash) in any dict or
 * frozendict, as an owner in *result: 1, or 0 and PyValue_NULL if the key is
 * absent, or -1 on an error from comparing a non-str key. */
int
_PyDict_GetStrValue(PyDictObject *mp, PyObject *key, PyValue *result)
{
    assert(PyAnyDict_Check(mp));
    assert(PyUnicode_CheckExact(key));
    Py_hash_t hash = PyUnstable_Unicode_GET_CACHED_HASH(key);
    assert(hash != -1);
#ifndef Py_GIL_DISABLED
    PyDictKeysObject *dk = mp->ma_keys;
    if (dk->dk_kind != DICT_KEYS_GENERAL) {
        Py_ssize_t ix = unicodekeys_lookup_unicode_fast(dk, key, hash);
        if (ix < 0) {
            *result = PyValue_NULL;
            return 0;
        }
        PyValue value = dk->dk_kind == DICT_KEYS_SPLIT
            ? mp->ma_values->values[ix]
            : DK_UNICODE_ENTRIES(dk)[ix].me_value;
        if (PyValue_IsNull(value)) {
            *result = PyValue_NULL;
            return 0;
        }
        _PyValue_RecheckHome(value);
        *result = PyValue_DUP(value);
        return 1;
    }
#endif
    return dict_lookup_value(mp, PyValue_FromObjectBorrow(key), hash, result);
}

int
(_PyDict_GetValue_KnownHash)(PyDictObject *mp, PyValueBorrow key, Py_hash_t hash,
                           PyValue *result)
{
    *result = PyValue_NULL;
    assert(PyAnyDict_Check(mp));
    assert(PyValue_IsLanguageValue(key));
    assert(hash != -1);
    return dict_lookup_value(mp, key, hash, result);
}

int
(_PyDict_ContainsValue_KnownHash)(PyDictObject *mp, PyValueBorrow key,
                                  Py_hash_t hash)
{
    assert(PyAnyDict_Check(mp));
    assert(PyValue_IsLanguageValue(key));
    assert(hash != -1);
#ifndef Py_GIL_DISABLED
    PyDictKeysObject *dk = mp->ma_keys;
    if (dk->dk_kind != DICT_KEYS_GENERAL && PyValue_IsObject(key) &&
        PyUnicode_CheckExact(PyValue_AsKnownObjectBorrow(key)))
    {
        Py_ssize_t ix = unicodekeys_lookup_unicode_fast(
            dk, _PyValue_AsKnownObjectBorrowPointer(key), hash);
        if (ix < 0) {
            return 0;
        }
        PyValue value = dk->dk_kind == DICT_KEYS_SPLIT
            ? mp->ma_values->values[ix]
            : DK_UNICODE_ENTRIES(dk)[ix].me_value;
        return !PyValue_IsNull(value);
    }
#endif
    PyValueBorrow value = PyValue_Borrow(PyValue_NULL);
    Py_ssize_t ix = dict_lookup_inline(mp, key, hash, &value);
    if (ix == DKIX_ERROR) {
        return -1;
    }
    return !PyValue_IsNull(value);
}

#ifndef Py_GIL_DISABLED
PyObject *
_PyDict_FindUnicodeKey_KnownHash(PyDictObject *mp, PyObject *key, Py_hash_t hash)
{
    assert(PyAnyDict_CheckExact(mp));
    assert(PyUnicode_CheckExact(key));
    assert(hash != -1);
    PyDictKeysObject *dk = mp->ma_keys;
    assert(dk->dk_kind != DICT_KEYS_GENERAL);
    Py_ssize_t ix = unicodekeys_lookup_unicode_fast(dk, key, hash);
    if (ix < 0) {
        return NULL;
    }
    PyValue value = dk->dk_kind == DICT_KEYS_SPLIT
        ? mp->ma_values->values[ix]
        : DK_UNICODE_ENTRIES(dk)[ix].me_value;
    if (PyValue_IsNull(value)) {
        return NULL;
    }
    return DK_UNICODE_ENTRIES(dk)[ix].me_key;
}
#endif


static inline void
ensure_shared_on_resize(PyDictObject *mp)
{
}

static inline void
ensure_shared_on_keys_version_assignment(PyDictObject *mp)
{
    ASSERT_DICT_LOCKED((PyObject *) mp);
}



Py_ssize_t
_Py_dict_lookup_threadsafe_value(PyDictObject *mp, PyObject *key, Py_hash_t hash, PyValue *value_addr)
{
    PyValueBorrow value;
    Py_ssize_t ix = _Py_dict_lookup(mp, PyValue_FromObjectBorrow(key), hash, &value);
    *value_addr = PyValue_XDUP(value);
    return ix;
}


// Looks up the unicode key `key` in the dictionary. Note that `*method` may
// already contain a valid value! See _PyValue_GetMethod().
int
_PyDict_GetMethodValue(PyDictObject *mp, PyObject *key, PyValue *method)
{
    assert(PyUnicode_CheckExact(key));
    Py_hash_t hash = hash_unicode_key(key);
    PyValue value;
    Py_INCREF(mp);
    Py_ssize_t ix = _Py_dict_lookup_threadsafe_value(mp, key, hash, &value);
    Py_DECREF(mp);
    if (ix == DKIX_ERROR) {
        PyValue_CLEAR(*method);
        return -1;
    }
    if (!PyValue_IsNull(value)) {
        PyValue_XSETREF(*method, value);
        return 1;
    }
    return 0;
}

int
_PyDict_HasOnlyStringKeys(PyObject *dict)
{
    assert(PyDict_Check(dict));
    PyDictKeysObject *keys = ((PyDictObject *)dict)->ma_keys;
    if (keys->dk_kind != DICT_KEYS_GENERAL) {
        return 1;
    }
    /* No callbacks or owner cleanup may invalidate this local table scan. */
    PyDictKeyEntry *entries = DK_ENTRIES(keys);
    for (Py_ssize_t i = 0; i < keys->dk_nentries; i++) {
        if (PyValue_IsNull(entries[i].me_value)) {
            continue;
        }
        PyValueBorrow key = PyValue_Borrow(entries[i].me_key);
        if (!PyValue_IsObject(key) || !PyUnicode_Check(PyValue_AsKnownObjectBorrow(key))) {
            return 0;
        }
    }
    return 1;
}

void
_PyDict_EnablePerThreadRefcounting(PyObject *op)
{
    assert(PyDict_Check(op));
}

static inline int
is_unusable_slot(Py_ssize_t ix)
{
    return ix >= 0;
}

/* Internal function to find slot for an item from its hash
   when it is known that the key is not present in the dict.
 */
static inline Py_ALWAYS_INLINE Py_ssize_t
find_empty_slot(PyDictKeysObject *keys, Py_hash_t hash)
{
    assert(keys != NULL);

    const int log2size = DK_LOG_SIZE(keys);
    const size_t mask = ((size_t)1 << log2size) - 1;
    size_t i = dict_initial_index(keys, hash, mask);
    size_t perturb = (size_t)hash;
    if (log2size < 8) {
        const int8_t *indices = (const int8_t *)keys->dk_indices;
        while (indices[i] >= 0) {
            perturb >>= PERTURB_SHIFT;
            i = (i * 5 + perturb + 1) & mask;
        }
        return (Py_ssize_t)i;
    }
    if (log2size < 16) {
        const int16_t *indices = (const int16_t *)keys->dk_indices;
        while (indices[i] >= 0) {
            perturb >>= PERTURB_SHIFT;
            i = (i * 5 + perturb + 1) & mask;
        }
        return (Py_ssize_t)i;
    }
    Py_ssize_t ix = dictkeys_get_index(keys, i);
    while (is_unusable_slot(ix)) {
        perturb >>= PERTURB_SHIFT;
        i = (i * 5 + perturb + 1) & mask;
        ix = dictkeys_get_index(keys, i);
    }
    return (Py_ssize_t)i;
}

static int
insertion_resize(PyDictObject *mp, int unicode)
{
    return dictresize(mp, calculate_log2_keysize(GROWTH_RATE(mp)), unicode);
}

static inline Py_ALWAYS_INLINE int
insert_combined_dict(PyDictObject *mp, Py_hash_t hash, Py_ssize_t hashpos,
                     PyValue key, PyValue value)
{
    /* Caller has revalidated absence and capacity without a subsequent call,
     * and hashpos is the first free index slot of the key's probe sequence
     * (find_empty_slot()). This pure commit consumes key and value only on
     * success. */
    assert(mp->ma_values == NULL);
    assert(mp->ma_keys->dk_usable > 0);
    assert(PyValue_IsLanguageValue(key) && PyValue_IsLanguageValue(value));
    _PyValue_CheckHome(key);
    _PyValue_CheckHome(value);
    FT_ATOMIC_STORE_UINT32_RELAXED(mp->ma_keys->dk_version, 0);
    Py_ssize_t ix = mp->ma_keys->dk_nentries;
    if (DK_IS_UNICODE(mp->ma_keys)) {
        assert(value_is_exact_unicode(key));
        dict_maintain_tracking_value(mp, PyValue_Borrow(value));
        PyDictUnicodeEntry *ep = &DK_UNICODE_ENTRIES(mp->ma_keys)[ix];
        STORE_KEY(ep, PyValue_AsKnownObjectSteal(key));
        STORE_VALUE(ep, value);
    }
    else {
        dict_maintain_tracking(mp, PyValue_Borrow(key), PyValue_Borrow(value));
        PyDictKeyEntry *ep = &DK_ENTRIES(mp->ma_keys)[ix];
        STORE_KEY(ep, key);
        STORE_VALUE(ep, value);
        STORE_HASH(ep, hash);
    }
    dictkeys_set_index(mp->ma_keys, hashpos, ix);
    STORE_KEYS_USABLE(mp->ma_keys, mp->ma_keys->dk_usable - 1);
    STORE_KEYS_NENTRIES(mp->ma_keys, ix + 1);
    STORE_USED(mp, mp->ma_used + 1);
    return 0;
}

static Py_ssize_t
insert_split_key(PyDictKeysObject *keys, PyObject *key, Py_hash_t hash)
{
    assert(PyUnicode_CheckExact(key));
    dictkeys_incref(keys);
    Py_ssize_t ix = unicodekeys_lookup_unicode(keys, key, hash);
    PyTypeObject *type = NULL;
    if (ix == DKIX_EMPTY && keys->dk_usable > 0) {
        struct _instancekeysobject *shared = _PyDictKeys_AsSharedKeys(keys);
        type = shared->dsk_owning_type;
        Py_XINCREF(type);
        if (type != NULL) {
            _PyType_Modified_Unlocked(type);
        }
        /* Type invalidation and its watchers can reenter. The pinned keys
         * remain live, but neither their capacity nor this lookup is cached. */
        ix = unicodekeys_lookup_unicode(keys, key, hash);
        if (ix == DKIX_EMPTY && keys->dk_usable > 0) {
            FT_ATOMIC_STORE_UINT32_RELAXED(keys->dk_version, 0);
            Py_ssize_t hashpos = find_empty_slot(keys, hash);
            ix = keys->dk_nentries;
            DK_UNICODE_ENTRIES(keys)[ix].me_key = Py_NewRef(key);
            DK_UNICODE_ENTRIES(keys)[ix].me_value = PyValue_NULL;
            dictkeys_set_index(keys, hashpos, ix);
            split_keys_entry_added(keys);
            if (type != NULL &&
                FT_ATOMIC_LOAD_UINT_RELAXED(type->tp_version_tag) != 0)
            {
                _PyType_Modified_Unlocked(type);
            }
        }
    }
    Py_XDECREF((PyObject *)type);
    dictkeys_decref(keys, false);
    return ix;
}

int
_PyDict_InsertSplitValue(PyDictObject *mp, PyValue key, PyValue value,
                         Py_ssize_t ix)
{
    assert(value_is_exact_unicode(key));
    /* ix was selected before a possible callback. The checked provider owns
     * fresh inputs and re-probes instead of writing through that old index. */
    (void)ix;
    return _PyDict_SetValue_KnownHash(mp, key, value,
                                    hash_unicode_key(PyValue_AsKnownObjectBorrow(key)));
}

// Replace a value at an existing entry. Steals the new value reference.
static inline Py_ALWAYS_INLINE void
replace_value_impl(PyDictObject *mp, PyValueBorrow key, Py_ssize_t ix,
                   PyValueBorrow old_value, PyValue value, int *stored_out,
                   PyValue *displaced_out)
{
    assert(can_modify_dict(mp));
    assert(PyValue_IsLanguageValue(value));
    _PyValue_CheckHome(value);
    dict_maintain_tracking_value(mp, PyValue_Borrow(value));
    /* The entry's owner moves out of the table and is closed below, or
       transferred to *displaced_out when requested by the caller. It is
       still old_value, the value that the caller looked up. */
    PyValue owner;
    if (_PyDict_HasSplitTable(mp)) {
        owner = mp->ma_values->values[ix];
        STORE_SPLIT_VALUE(mp, ix, value);
    }
    else if (DK_IS_UNICODE(mp->ma_keys)) {
        owner = DK_UNICODE_ENTRIES(mp->ma_keys)[ix].me_value;
        STORE_VALUE(&DK_UNICODE_ENTRIES(mp->ma_keys)[ix], value);
    }
    else {
        owner = DK_ENTRIES(mp->ma_keys)[ix].me_value;
        STORE_VALUE(&DK_ENTRIES(mp->ma_keys)[ix], value);
    }
    assert(PyValue_IsLanguageValue(owner));
    assert(_PyValue_IsSameWord(owner, old_value));
    if (stored_out != NULL) {
        FT_ATOMIC_STORE_INT(*stored_out, 1);
    }
    if (displaced_out != NULL) {
        *displaced_out = owner;
    }
    else {
        /* The replacement owner is published before this callback boundary. */
        PyValue_XCLOSE(owner);
    }
}

static void
replace_value(PyDictObject *mp, PyValueBorrow key, Py_ssize_t ix,
              PyValueBorrow old_value, PyValue value)
{
    replace_value_impl(mp, key, ix, old_value, value, NULL, NULL);
}

/* Fill the empty slot IX of a split table, which has its key already.
   Steals the value reference. */
static inline void
fill_split_value(PyDictObject *mp, Py_ssize_t ix, PyValue value,
                 uint8_t next_shape)
{
    assert(_PyDict_HasSplitTable(mp));
    assert(PyValue_IsNull(mp->ma_values->values[ix]));
    _PyValue_CheckHome(value);
    dict_maintain_tracking_value(mp, PyValue_Borrow(value));
    STORE_SPLIT_VALUE(mp, ix, value);
    _PyDictValues_AddToInsertionOrder(mp->ma_values, ix);
    commit_embedded_split_add(mp->ma_values, next_shape);
    STORE_USED(mp, mp->ma_used + 1);
}

/* The full table of insertdict_unicode_key(): grow it, find the free slot
   again and store the pair. Returns 1, or -1 on a memory error, consuming key
   and value either way. */
static Py_NO_INLINE int
insertdict_unicode_key_grow(PyDictObject *mp, Py_hash_t hash, PyValue key,
                            PyValue value)
{
    if (insertion_resize(mp, 1) < 0) {
        PyValue_CLOSE(key);
        PyValue_CLOSE(value);
        return -1;
    }
    insert_combined_dict(mp, hash, find_empty_slot(mp->ma_keys, hash), key,
                         value);
    return 1;
}

/* One-pass insert of an exact str key into an unwatched combined table of
   str keys: one probe finds either the entry to replace or the slot to fill.
   Returns 1 if it stored the pair, consuming key and value; -1 on a memory
   error while growing the table, consuming them too; and 0 with nothing
   consumed when the general insertdict() must run: a split table, a watched
   dict or a generic table. A table that is full, or the empty keys of a new
   dict, grows first. Growth moves the entries and runs no Python code, so the
   probe's miss stays valid and only the free slot is found again.

   Nothing runs Python code between the probe and the store. Comparing two
   exact str keys is a pointer test, a hash test and unicode_eq(), and a
   watcher would be the only callback (none is set). So the probe cannot be
   invalidated mid-way, which is what the retry loop of insertdict() guards
   against. Only the release of a replaced value can run Python, and it comes
   after the replacement is published, as in replace_value(). The slot to fill
   is the first one in the probe sequence that is not in use, as
   find_empty_slot() gives. */
/* Out-of-line collision probe loop for insertdict_unicode_key(), keeping
   setitem_take2_lock_held() compact and free of register spills on probe-0. */
static Py_NO_INLINE int
insertdict_unicode_key_probe(PyDictObject *mp, PyValue key, Py_hash_t hash,
                             PyValue value, size_t i, Py_ssize_t free_slot)
{
    PyDictKeysObject *keys = mp->ma_keys;
    PyObject *key_object = PyValue_AsKnownObjectBorrow(key);
    PyDictUnicodeEntry *entries = DK_UNICODE_ENTRIES(keys);
    const int log2size = DK_LOG_SIZE(keys);
    const size_t mask = ((size_t)1 << log2size) - 1;
    size_t perturb = (size_t)hash;
    Py_ssize_t match_ix = -1;

    if (log2size < 8) {
        const int8_t *indices = (const int8_t *)keys->dk_indices;
        for (;;) {
            perturb >>= PERTURB_SHIFT;
            i = mask & (i * 5 + perturb + 1);
            Py_ssize_t ix = indices[i];
            if (ix >= 0) {
                PyObject *ep_key = entries[ix].me_key;
                if (ep_key == key_object ||
                    (unicode_get_hash(ep_key) == hash &&
                     dict_unicode_eq(ep_key, key_object)))
                {
                    match_ix = ix;
                    break;
                }
            }
            else {
                if (free_slot < 0) {
                    free_slot = (Py_ssize_t)i;
                }
                if (ix == DKIX_EMPTY) {
                    break;
                }
            }
        }
    }
    else if (log2size < 16) {
        const int16_t *indices = (const int16_t *)keys->dk_indices;
        for (;;) {
            perturb >>= PERTURB_SHIFT;
            i = mask & (i * 5 + perturb + 1);
            Py_ssize_t ix = indices[i];
            if (ix >= 0) {
                PyObject *ep_key = entries[ix].me_key;
                if (ep_key == key_object ||
                    (unicode_get_hash(ep_key) == hash &&
                     dict_unicode_eq(ep_key, key_object)))
                {
                    match_ix = ix;
                    break;
                }
            }
            else {
                if (free_slot < 0) {
                    free_slot = (Py_ssize_t)i;
                }
                if (ix == DKIX_EMPTY) {
                    break;
                }
            }
        }
    }
    else {
        for (;;) {
            perturb >>= PERTURB_SHIFT;
            i = mask & (i * 5 + perturb + 1);
            Py_ssize_t ix = dictkeys_get_index(keys, i);
            if (ix >= 0) {
                PyObject *ep_key = entries[ix].me_key;
                if (ep_key == key_object ||
                    (unicode_get_hash(ep_key) == hash &&
                     dict_unicode_eq(ep_key, key_object)))
                {
                    match_ix = ix;
                    break;
                }
            }
            else {
                if (free_slot < 0) {
                    free_slot = (Py_ssize_t)i;
                }
                if (ix == DKIX_EMPTY) {
                    break;
                }
            }
        }
    }

    if (match_ix >= 0) {
        replace_value(mp, PyValue_Borrow(key), match_ix,
                      PyValue_Borrow(entries[match_ix].me_value), value);
        PyValue_CLOSE(key);
        return 1;
    }
    if (keys->dk_usable <= 0) {
        return insertdict_unicode_key_grow(mp, hash, key, value);
    }
    insert_combined_dict(mp, hash, free_slot, key, value);
    return 1;
}

static inline Py_ALWAYS_INLINE int
insertdict_unicode_key(PyDictObject *mp, PyValue key, Py_hash_t hash,
                       PyValue value)
{
    PyDictKeysObject *keys = mp->ma_keys;
    if (!DK_IS_UNICODE(keys) || mp->ma_values != NULL
        || (mp->_ma_watcher_tag & DICT_WATCHER_MASK)
        || !value_is_exact_unicode(key))
    {
        return 0;
    }
    PyObject *key_object = PyValue_AsKnownObjectBorrow(key);
    PyDictUnicodeEntry *entries = DK_UNICODE_ENTRIES(keys);
    const int log2size = DK_LOG_SIZE(keys);
    const size_t mask = ((size_t)1 << log2size) - 1;
    size_t i = (size_t)hash & mask;
    /* Probe-0 fast path: empty slot insert or exact match update. */
    Py_ssize_t ix0 = (log2size < 8)
        ? ((const int8_t *)keys->dk_indices)[i]
        : (log2size < 16)
            ? ((const int16_t *)keys->dk_indices)[i]
            : dictkeys_get_index(keys, i);
    if (ix0 == DKIX_EMPTY) {
        if (Py_UNLIKELY(keys->dk_usable <= 0)) {
            return insertdict_unicode_key_grow(mp, hash, key, value);
        }
        insert_combined_dict(mp, hash, (Py_ssize_t)i, key, value);
        return 1;
    }
    Py_ssize_t free_slot = -1;
    if (ix0 >= 0) {
        PyObject *ep_key = entries[ix0].me_key;
        if (ep_key == key_object ||
            (unicode_get_hash(ep_key) == hash && dict_unicode_eq(ep_key, key_object)))
        {
            replace_value(mp, PyValue_Borrow(key), ix0,
                          PyValue_Borrow(entries[ix0].me_value), value);
            PyValue_CLOSE(key);
            return 1;
        }
    }
    else {
        free_slot = (Py_ssize_t)i;
    }
    return insertdict_unicode_key_probe(mp, key, hash, value, i, free_slot);
}

/* The one-pass insert for an unwatched split table whose shared keys hold an
   exact str key: the probe finds the slot, and the value replaces the old one
   or fills the empty slot. Returns 1 if it stored the pair, consuming key and
   value, and 0 with nothing consumed otherwise: another kind of table, a
   watched dict, or a key the shared keys lack, which needs them to grow.
   Nothing between the probe and the store runs Python code. */
static inline Py_ALWAYS_INLINE int
insertdict_split_key(PyDictObject *mp, PyValue key, Py_hash_t hash,
                     PyValue value)
{
    if (mp->ma_values == NULL || (mp->_ma_watcher_tag & DICT_WATCHER_MASK)
        || !value_is_exact_unicode(key))
    {
        return 0;
    }
    Py_ssize_t ix = unicodekeys_lookup_unicode(
        mp->ma_keys, PyValue_AsKnownObjectBorrow(key), hash);
    if (ix < 0) {
        return 0;
    }
    PyValue *slot = &mp->ma_values->values[ix];
    if (PyValue_IsNull(*slot)) {
        uint8_t next_shape = _Py_SHAPE_NONE;
        if (!prepare_embedded_split_add(mp, ix, &next_shape)) {
            return 0;
        }
        fill_split_value(mp, ix, value, next_shape);
    }
    else {
        replace_value(mp, PyValue_Borrow(key), ix, PyValue_Borrow(*slot), value);
    }
    PyValue_CLOSE(key);
    return 1;
}

/*
The general insert of insertdict(): any key and table kind, watched dicts and
split tables included. Returns -1 if an error occurred, or 0 on success.
Consumes key and value references.
*/
static Py_NO_INLINE int
insertdict_general(PyDictObject *mp, PyValue key, Py_hash_t hash, PyValue value,
                   int *stored_out, PyValue *displaced_out)
{
    if (stored_out == NULL && displaced_out == NULL &&
        insertdict_split_key(mp, key, hash, value))
    {
        return 0;
    }
    int notified = 0, classified = 0;
    PyDict_WatchEvent event = PyDict_EVENT_ADDED;
    int status = -1;
    for (;;) {
        uint8_t next_shape = _Py_SHAPE_NONE;
        PyValueBorrow old_value = PyValue_Borrow(PyValue_NULL);
        Py_ssize_t ix = dict_lookup_inline(mp, PyValue_Borrow(key), hash, &old_value);
        if (ix == DKIX_ERROR) {
            break;
        }
        if (stored_out != NULL && FT_ATOMIC_LOAD_INT(*stored_out) < 0) {
            status = 0;
            break;
        }
        if (!classified) {
            classified = 1;
            event = PyValue_IsNull(old_value) ?
                PyDict_EVENT_ADDED : PyDict_EVENT_MODIFIED;
        }
        /* Match upstream replace_value(): storing the identical value into a
         * combined table is a no-op and does not emit PyDict_EVENT_MODIFIED
         * (split tables still notify, matching _PyDict_InsertSplitValue()). */
        if (!PyValue_IsNull(old_value) &&
            !_PyDict_HasSplitTable(mp) &&
            PyValue_Is(old_value, value))
        {
            if (stored_out != NULL) {
                FT_ATOMIC_STORE_INT(*stored_out, 1);
            }
            status = 0;
            break;
        }
        if (PyValue_IsNull(old_value)) {
            if (mp->ma_keys == Py_EMPTY_KEYS && !notified &&
                (mp->_ma_watcher_tag & DICT_WATCHER_MASK))
            {
                /* Match upstream insert_to_emptydict(): allocate the new keys
                 * table before notifying (so OOM does not emit ADDED), while
                 * keeping mp->ma_keys == Py_EMPTY_KEYS across
                 * _PyDict_NotifyEvent so a watcher calling d.clear() sees an
                 * empty dict and does not spuriously emit CLEARED. */
                bool unicode = value_is_exact_unicode(key);
                PyDictKeysObject *newkeys = new_keys_object_inline(
                    PyDict_LOG_MINSIZE, unicode);
                if (newkeys == NULL) {
                    break;
                }
                notified = 1;
                _PyDict_NotifyEvent(event, mp, key, value);
                if (stored_out != NULL && FT_ATOMIC_LOAD_INT(*stored_out) < 0) {
                    dictkeys_decref(newkeys, false);
                    status = 0;
                    break;
                }
                if (mp->ma_keys == Py_EMPTY_KEYS && mp->ma_values == NULL) {
                    _PyValue_CheckHome(key);
                    _PyValue_CheckHome(value);
                    dictkeys_set_index(
                        newkeys,
                        (unicode ? (size_t)hash : _PyHash_MixIndex(hash)) &
                        (PyDict_MINSIZE - 1),
                        0);
                    if (unicode) {
                        dict_maintain_tracking_value(mp, PyValue_Borrow(value));
                        PyDictUnicodeEntry *ep = DK_UNICODE_ENTRIES(newkeys);
                        STORE_KEY(ep, PyValue_AsKnownObjectSteal(key));
                        STORE_VALUE(ep, value);
                    }
                    else {
                        dict_maintain_tracking(mp, PyValue_Borrow(key),
                                               PyValue_Borrow(value));
                        PyDictKeyEntry *ep = DK_ENTRIES(newkeys);
                        STORE_KEY(ep, key);
                        STORE_VALUE(ep, value);
                        STORE_HASH(ep, hash);
                    }
                    STORE_KEYS_USABLE(newkeys, newkeys->dk_usable - 1);
                    STORE_KEYS_NENTRIES(newkeys, 1);
                    STORE_USED(mp, 1);
                    set_keys(mp, newkeys);
                    if (stored_out != NULL) {
                        FT_ATOMIC_STORE_INT(*stored_out, 1);
                    }
                    key = value = PyValue_NULL;
                    status = 0;
                    break;
                }
                dictkeys_decref(newkeys, false);
                continue;
            }
            if (_PyDict_HasSplitTable(mp) && value_is_exact_unicode(key)) {
                if (ix == DKIX_EMPTY) {
                    ix = insert_split_key(mp->ma_keys,
                                          PyValue_AsKnownObjectBorrow(key), hash);
                    if (ix == DKIX_ERROR) {
                        break;
                    }
                    if (stored_out != NULL && FT_ATOMIC_LOAD_INT(*stored_out) < 0) {
                        status = 0;
                        break;
                    }
                    /* Adding a shared key notifies type watchers, which can
                       run Python code, so look the key up again. */
                    if (ix >= 0) {
                        continue;
                    }
                    /* No room in the shared keys. Type watchers may have run
                       in insert_split_key() before it found that, so look the
                       key up again in the combined table. */
                    if (insertion_resize(mp, 1) < 0) {
                        break;
                    }
                    continue;
                }
                if (!prepare_embedded_split_add(mp, ix, &next_shape)) {
                    if (insertion_resize(mp, 1) < 0) {
                        break;
                    }
                }
            }
            else if (_PyDict_HasSplitTable(mp) ||
                     (DK_IS_UNICODE(mp->ma_keys) && !value_is_exact_unicode(key)) ||
                     mp->ma_keys->dk_usable <= 0) {
                /* Growth moves the entries and runs no Python code, so the
                   miss stays valid: insert into an empty slot without a
                   second lookup, which would call __eq__ again. */
                if (insertion_resize(mp, value_is_exact_unicode(key)) < 0) {
                    break;
                }
                assert(!_PyDict_HasSplitTable(mp));
                assert(mp->ma_keys->dk_usable > 0);
            }
        }
        if (!notified) {
            notified = 1;
            /* Keep the first lookup's event even if a type watcher changed
             * the dictionary. Required allocation still precedes notification. */
            if (mp->_ma_watcher_tag & DICT_WATCHER_MASK) {
                PyDictKeysObject *saved_keys = mp->ma_keys;
                PyDictValues *saved_values = mp->ma_values;
                Py_ssize_t saved_nentries = saved_keys->dk_nentries;
                Py_ssize_t saved_used = mp->ma_used;
                _PyDict_NotifyEvent(event, mp, key, value);
                if (stored_out != NULL && FT_ATOMIC_LOAD_INT(*stored_out) < 0) {
                    status = 0;
                    break;
                }
                /* Only re-lookup if the watcher mutated the dict structure
                 * (or on split tables, where keys are exact str and never
                 * invoke __eq__). Skipping redundant re-lookup on unchanged
                 * combined tables avoids invoking __eq__ twice. */
                if (_PyDict_HasSplitTable(mp) ||
                    mp->ma_keys != saved_keys ||
                    mp->ma_values != saved_values ||
                    saved_keys->dk_nentries != saved_nentries ||
                    mp->ma_used != saved_used)
                {
                    continue;
                }
                if (!PyValue_IsNull(old_value)) {
                    PyValueBorrow cur = DK_IS_UNICODE(saved_keys)
                        ? PyValue_Borrow(DK_UNICODE_ENTRIES(saved_keys)[ix].me_value)
                        : PyValue_Borrow(DK_ENTRIES(saved_keys)[ix].me_value);
                    if (PyValue_IsNull(cur)) {
                        continue;
                    }
                    old_value = cur;
                }
            }
        }
        if (!PyValue_IsNull(old_value)) {
            replace_value_impl(mp, PyValue_Borrow(key), ix, old_value, value,
                               stored_out, displaced_out);
            value = PyValue_NULL;
        }
        else if (_PyDict_HasSplitTable(mp)) {
            assert(ix >= 0);
            fill_split_value(mp, ix, value, next_shape);
            if (stored_out != NULL) {
                FT_ATOMIC_STORE_INT(*stored_out, 1);
            }
            value = PyValue_NULL;
        }
        else {
            insert_combined_dict(mp, hash, find_empty_slot(mp->ma_keys, hash),
                                 key, value);
            if (stored_out != NULL) {
                FT_ATOMIC_STORE_INT(*stored_out, 1);
            }
            key = value = PyValue_NULL;
        }
        status = 0;
        break;
    }
    PyValue_XCLOSE(value);
    PyValue_XCLOSE(key);
    return status;
}

static Py_NO_INLINE int
insertdict_inline_int_key_grow(PyDictObject *mp, Py_hash_t hash, PyValue key,
                               PyValue value)
{
    if (insertion_resize(mp, 0) < 0) {
        PyValue_CLOSE(key);
        PyValue_CLOSE(value);
        return -1;
    }
    insert_combined_dict(mp, hash, find_empty_slot(mp->ma_keys, hash), key,
                         value);
    return 1;
}

static inline Py_ALWAYS_INLINE int
insertdict_inline_int_key(PyDictObject *mp, PyValue key, Py_hash_t hash,
                          PyValue value)
{
    PyDictKeysObject *keys = mp->ma_keys;
    if (!PyValue_IsInlineInt(key) || keys->dk_kind != DICT_KEYS_GENERAL
        || mp->ma_values != NULL
        || (mp->_ma_watcher_tag & DICT_WATCHER_MASK))
    {
        return 0;
    }
    PyDictKeyEntry *entries = DK_ENTRIES(keys);
    const int log2size = DK_LOG_SIZE(keys);
    const size_t mask = ((size_t)1 << log2size) - 1;
    size_t i = _PyHash_MixIndex(hash) & mask;
    Py_ssize_t ix0 = (log2size < 8)
        ? ((const int8_t *)keys->dk_indices)[i]
        : (log2size < 16)
            ? ((const int16_t *)keys->dk_indices)[i]
            : dictkeys_get_index(keys, i);
    if (ix0 == DKIX_EMPTY) {
        if (Py_UNLIKELY(keys->dk_usable <= 0)) {
            return insertdict_inline_int_key_grow(mp, hash, key, value);
        }
        insert_combined_dict(mp, hash, (Py_ssize_t)i, key, value);
        return 1;
    }
    Py_ssize_t free_slot = -1;
    if (ix0 >= 0) {
        if (_PyValue_IsSameWord(entries[ix0].me_key, key)) {
            replace_value(mp, PyValue_Borrow(key), ix0,
                          PyValue_Borrow(entries[ix0].me_value), value);
            return 1;
        }
        if (entries[ix0].me_hash == hash && !PyValue_IsInlineInt(entries[ix0].me_key)) {
            /* May match float/bool/custom __eq__; defer to general path. */
            return 0;
        }
    }
    else {
        free_slot = (Py_ssize_t)i;
    }
    size_t perturb = (size_t)hash;
    if (log2size < 8) {
        const int8_t *indices = (const int8_t *)keys->dk_indices;
        for (;;) {
            perturb >>= PERTURB_SHIFT;
            i = mask & (i * 5 + perturb + 1);
            Py_ssize_t ix = indices[i];
            if (ix >= 0) {
                if (_PyValue_IsSameWord(entries[ix].me_key, key)) {
                    replace_value(mp, PyValue_Borrow(key), ix,
                                  PyValue_Borrow(entries[ix].me_value), value);
                    return 1;
                }
                if (entries[ix].me_hash == hash && !PyValue_IsInlineInt(entries[ix].me_key)) {
                    return 0;
                }
            }
            else {
                if (free_slot < 0) {
                    free_slot = (Py_ssize_t)i;
                }
                if (ix == DKIX_EMPTY) {
                    break;
                }
            }
        }
    }
    else if (log2size < 16) {
        const int16_t *indices = (const int16_t *)keys->dk_indices;
        for (;;) {
            perturb >>= PERTURB_SHIFT;
            i = mask & (i * 5 + perturb + 1);
            Py_ssize_t ix = indices[i];
            if (ix >= 0) {
                if (_PyValue_IsSameWord(entries[ix].me_key, key)) {
                    replace_value(mp, PyValue_Borrow(key), ix,
                                  PyValue_Borrow(entries[ix].me_value), value);
                    return 1;
                }
                if (entries[ix].me_hash == hash && !PyValue_IsInlineInt(entries[ix].me_key)) {
                    return 0;
                }
            }
            else {
                if (free_slot < 0) {
                    free_slot = (Py_ssize_t)i;
                }
                if (ix == DKIX_EMPTY) {
                    break;
                }
            }
        }
    }
    else {
        for (;;) {
            perturb >>= PERTURB_SHIFT;
            i = mask & (i * 5 + perturb + 1);
            Py_ssize_t ix = dictkeys_get_index(keys, i);
            if (ix >= 0) {
                if (_PyValue_IsSameWord(entries[ix].me_key, key)) {
                    replace_value(mp, PyValue_Borrow(key), ix,
                                  PyValue_Borrow(entries[ix].me_value), value);
                    return 1;
                }
                if (entries[ix].me_hash == hash && !PyValue_IsInlineInt(entries[ix].me_key)) {
                    return 0;
                }
            }
            else {
                if (free_slot < 0) {
                    free_slot = (Py_ssize_t)i;
                }
                if (ix == DKIX_EMPTY) {
                    break;
                }
            }
        }
    }
    if (Py_UNLIKELY(keys->dk_usable <= 0)) {
        return insertdict_inline_int_key_grow(mp, hash, key, value);
    }
    insert_combined_dict(mp, hash, free_slot, key, value);
    return 1;
}

static int
insertdict(PyDictObject *mp, PyValue key, Py_hash_t hash, PyValue value)
{
    assert(can_modify_dict(mp));
    assert(PyValue_IsLanguageValue(key) && PyValue_IsLanguageValue(value));
    int fast = insertdict_unicode_key(mp, key, hash, value);
    if (fast != 0) {
        return fast < 0 ? -1 : 0;
    }
    fast = insertdict_inline_int_key(mp, key, hash, value);
    if (fast != 0) {
        return fast < 0 ? -1 : 0;
    }
    return insertdict_general(mp, key, hash, value, NULL, NULL);
}

// Same as insertdict but specialized for ma_keys == Py_EMPTY_KEYS: the entry
// goes to the first slot of a new table of the minimum size. A watched dict
// takes insertdict(), which notifies the watchers before it stores.
// Consumes key and value references.
static Py_NO_INLINE int
insert_to_emptydict(PyDictObject *mp, PyValue key, Py_hash_t hash,
                    PyValue value)
{
    assert(mp->ma_keys == Py_EMPTY_KEYS);
    assert(mp->ma_values == NULL);
    assert(mp->ma_used == 0);
    if (mp->_ma_watcher_tag & DICT_WATCHER_MASK) {
        return insertdict(mp, key, hash, value);
    }
    bool unicode = value_is_exact_unicode(key);
    PyDictKeysObject *newkeys = new_keys_object_inline(PyDict_LOG_MINSIZE, unicode);
    if (newkeys == NULL) {
        PyValue_CLOSE(key);
        PyValue_CLOSE(value);
        return -1;
    }
    _PyValue_CheckHome(key);
    _PyValue_CheckHome(value);
    dictkeys_set_index(
        newkeys,
        (unicode ? (size_t)hash : _PyHash_MixIndex(hash)) & (PyDict_MINSIZE - 1),
        0);
    if (unicode) {
        dict_maintain_tracking_value(mp, PyValue_Borrow(value));
        PyDictUnicodeEntry *ep = DK_UNICODE_ENTRIES(newkeys);
        STORE_KEY(ep, PyValue_AsKnownObjectSteal(key));
        STORE_VALUE(ep, value);
    }
    else {
        dict_maintain_tracking(mp, PyValue_Borrow(key), PyValue_Borrow(value));
        PyDictKeyEntry *ep = DK_ENTRIES(newkeys);
        STORE_KEY(ep, key);
        STORE_VALUE(ep, value);
        STORE_HASH(ep, hash);
    }
    STORE_KEYS_USABLE(newkeys, newkeys->dk_usable - 1);
    STORE_KEYS_NENTRIES(newkeys, 1);
    STORE_USED(mp, 1);
    // The empty keys are immortal, so there is no count to release.
    set_keys(mp, newkeys);
    return 0;
}

/*
Internal routine used by dictresize() to build a hashtable of entries.
*/
#define BUILD_INDICES_LOOP(INDEX_TYPE, HASH_EXPR, INIT_IDX_EXPR)              \
    do {                                                                      \
        INDEX_TYPE *indices = (INDEX_TYPE *)keys->dk_indices;                 \
        for (Py_ssize_t ix = 0; ix != n; ix++, ep++) {                        \
            Py_hash_t hash = (HASH_EXPR);                                     \
            size_t i = (INIT_IDX_EXPR) & mask;                                \
            for (size_t perturb = (size_t)hash; indices[i] != DKIX_EMPTY;) {  \
                perturb >>= PERTURB_SHIFT;                                    \
                i = mask & (i * 5 + perturb + 1);                             \
            }                                                                 \
            indices[i] = (INDEX_TYPE)ix;                                      \
        }                                                                     \
    } while (0)

static void
build_indices_generic(PyDictKeysObject *keys, PyDictKeyEntry *ep, Py_ssize_t n)
{
    size_t mask = DK_MASK(keys);
    int log2size = DK_LOG_SIZE(keys);
    if (log2size < 8) {
        BUILD_INDICES_LOOP(int8_t, ep->me_hash, _PyHash_MixIndex(hash));
    }
    else if (log2size < 16) {
        BUILD_INDICES_LOOP(int16_t, ep->me_hash, _PyHash_MixIndex(hash));
    }
#if SIZEOF_VOID_P > 4
    else if (log2size >= 32) {
        BUILD_INDICES_LOOP(int64_t, ep->me_hash, _PyHash_MixIndex(hash));
    }
#endif
    else {
        BUILD_INDICES_LOOP(int32_t, ep->me_hash, _PyHash_MixIndex(hash));
    }
}

static void
build_indices_unicode(PyDictKeysObject *keys, PyDictUnicodeEntry *ep, Py_ssize_t n)
{
    size_t mask = DK_MASK(keys);
    int log2size = DK_LOG_SIZE(keys);
    if (log2size < 8) {
        BUILD_INDICES_LOOP(int8_t, (assert(unicode_get_hash(ep->me_key) != -1),
                                    unicode_get_hash(ep->me_key)), (size_t)hash);
    }
    else if (log2size < 16) {
        BUILD_INDICES_LOOP(int16_t, (assert(unicode_get_hash(ep->me_key) != -1),
                                     unicode_get_hash(ep->me_key)), (size_t)hash);
    }
#if SIZEOF_VOID_P > 4
    else if (log2size >= 32) {
        BUILD_INDICES_LOOP(int64_t, (assert(unicode_get_hash(ep->me_key) != -1),
                                     unicode_get_hash(ep->me_key)), (size_t)hash);
    }
#endif
    else {
        BUILD_INDICES_LOOP(int32_t, (assert(unicode_get_hash(ep->me_key) != -1),
                                     unicode_get_hash(ep->me_key)), (size_t)hash);
    }
}

#undef BUILD_INDICES_LOOP

static void
invalidate_and_clear_inline_values(PyDictValues *values)
{
    assert(values->embedded);
    if (Py_UNLIKELY(values->alloc_bucket & DICTVALUES_PRELOWER_TRACKED_BIT)) {
        _PyDictValues_InvalidatePrelowerTracked(values);
    }
    FT_ATOMIC_STORE_UINT8(values->valid, 0);
    _PyDictValues_SetShape(values, _Py_SHAPE_NONE);
    for (int i = 0; i < values->capacity; i++) {
        FT_ATOMIC_STORE_PTR_RELEASE(values->values[i], PyValue_NULL);
    }
}

/*
Restructure the table by allocating a new table and reinserting all
items again.  When entries have been deleted, the new table may
actually be smaller than the old one.
If a table is split (its keys and hashes are shared, its values are not),
then the values are temporarily copied into the table, it is resized as
a combined table, then the me_value slots in the old table are NULLed out.
After resizing, a table is always combined.

This function supports:
 - Unicode split -> Unicode combined or Generic
 - Unicode combined -> Unicode combined or Generic
 - Generic -> Generic
*/
static int
dictresize(PyDictObject *mp, uint8_t log2_newsize, int unicode)
{
    assert(can_modify_dict(mp));
    if (log2_newsize >= SIZEOF_SIZE_T * 8) {
        PyErr_NoMemory();
        return -1;
    }
    assert(log2_newsize >= PyDict_LOG_MINSIZE);

    if (!DK_IS_UNICODE(mp->ma_keys)) {
        unicode = 0;
    }
    /* Allocate a new table. */
    PyDictKeysObject *newkeys = new_keys_object(log2_newsize, unicode);
    if (newkeys == NULL) {
        return -1;
    }
    // New table must be large enough.
    assert(newkeys->dk_usable >= mp->ma_used);

    PyDictKeysObject *oldkeys = mp->ma_keys;
    PyDictValues *oldvalues = mp->ma_values;
    Py_ssize_t numentries = mp->ma_used;
    bool shared = IS_DICT_SHARED(mp);
    bool embedded = oldvalues != NULL && oldvalues->embedded;
    assert(oldvalues != NULL || oldkeys == Py_EMPTY_KEYS || oldkeys->dk_refcnt == 1);
    ensure_shared_on_resize(mp);

    if (oldvalues != NULL) {
        PyDictUnicodeEntry *oldentries = DK_UNICODE_ENTRIES(oldkeys);
        uint8_t order_buf[SHARED_KEYS_MAX_SIZE];
        const uint8_t *order = NULL;
#ifdef Py_SHAPES
        if (embedded) {
            reconstruct_embedded_order(oldkeys, oldvalues, order_buf);
            order = order_buf;
        }
        else {
            order = get_insertion_order_array(oldvalues);
        }
#else
        (void)order_buf;
        order = get_insertion_order_array(oldvalues);
#endif
        if (newkeys->dk_kind == DICT_KEYS_GENERAL) {
            PyDictKeyEntry *entries = DK_ENTRIES(newkeys);
            for (Py_ssize_t i = 0; i < numentries; i++) {
                int index = order[i];
                PyObject *key = oldentries[index].me_key;
                entries[i].me_key = PyValue_DUP(_PyValue_PointerBorrow(key));
                entries[i].me_hash = unicode_get_hash(key);
                entries[i].me_value = oldvalues->values[index];
                oldvalues->values[index] = PyValue_NULL;
            }
            build_indices_generic(newkeys, entries, numentries);
        }
        else {
            PyDictUnicodeEntry *entries = DK_UNICODE_ENTRIES(newkeys);
            for (Py_ssize_t i = 0; i < numentries; i++) {
                int index = order[i];
                entries[i].me_key = Py_NewRef(oldentries[index].me_key);
                entries[i].me_value = oldvalues->values[index];
                oldvalues->values[index] = PyValue_NULL;
            }
            build_indices_unicode(newkeys, entries, numentries);
        }
        if (embedded) {
            invalidate_and_clear_inline_values(oldvalues);
        }
    }
    else if (oldkeys->dk_kind == DICT_KEYS_GENERAL) {
        assert(newkeys->dk_kind == DICT_KEYS_GENERAL);
        PyDictKeyEntry *oldentries = DK_ENTRIES(oldkeys);
        PyDictKeyEntry *entries = DK_ENTRIES(newkeys);
        if (oldkeys->dk_nentries == numentries) {
            memcpy(entries, oldentries, numentries * sizeof(PyDictKeyEntry));
        }
        else {
            Py_ssize_t next = 0;
            for (Py_ssize_t i = 0; i < oldkeys->dk_nentries; i++) {
                if (!PyValue_IsNull(oldentries[i].me_value)) {
                    entries[next++] = oldentries[i];
                }
            }
            assert(next == numentries);
        }
        build_indices_generic(newkeys, entries, numentries);
    }
    else {
        PyDictUnicodeEntry *oldentries = DK_UNICODE_ENTRIES(oldkeys);
        if (newkeys->dk_kind == DICT_KEYS_GENERAL) {
            // combined unicode -> generic: the keys move as owners
            PyDictKeyEntry *entries = DK_ENTRIES(newkeys);
            Py_ssize_t next = 0;
            for (Py_ssize_t i = 0; i < oldkeys->dk_nentries; i++) {
                if (PyValue_IsNull(oldentries[i].me_value)) {
                    continue;
                }
                entries[next].me_hash = unicode_get_hash(oldentries[i].me_key);
                entries[next].me_key = dict_take_unicode_key(oldentries[i].me_key);
                entries[next].me_value = oldentries[i].me_value;
                next++;
            }
            assert(next == numentries);
            build_indices_generic(newkeys, entries, numentries);
        }
        else {
            PyDictUnicodeEntry *entries = DK_UNICODE_ENTRIES(newkeys);
            if (oldkeys->dk_nentries == numentries) {
                memcpy(entries, oldentries, numentries * sizeof(PyDictUnicodeEntry));
            }
            else {
                Py_ssize_t next = 0;
                for (Py_ssize_t i = 0; i < oldkeys->dk_nentries; i++) {
                    if (!PyValue_IsNull(oldentries[i].me_value)) {
                        entries[next++] = oldentries[i];
                    }
                }
                assert(next == numentries);
            }
            build_indices_unicode(newkeys, entries, numentries);
        }
    }

    newkeys->dk_usable -= numentries;
    newkeys->dk_nentries = numentries;
    set_keys(mp, newkeys);
    set_values(mp, NULL);
    if (oldvalues != NULL && !embedded) {
        free_values(oldvalues, shared);
    }
    if (oldkeys == Py_EMPTY_KEYS) {
        return 0;
    }
    if (oldvalues != NULL) {
        // The shared keys of a split table stay alive for the other instances.
        dictkeys_decref(oldkeys, shared);
    }
    else {
        // A combined table's entries now belong to the new table, and its
        // deleted entries own nothing, so there is nothing to walk.
        assert(oldkeys->dk_refcnt == 1);
#ifdef Py_REF_DEBUG
        _Py_DecRefTotal(_PyThreadState_GET());
#endif
        free_keys_object(oldkeys, shared);
    }
    return 0;
}

static PyObject *
dict_new_presized(Py_ssize_t minused, bool unicode)
{
    const uint8_t log2_max_presize = 17;
    const Py_ssize_t max_presize = ((Py_ssize_t)1) << log2_max_presize;
    uint8_t log2_newsize;
    PyDictKeysObject *new_keys;

    if (minused <= USABLE_FRACTION(PyDict_MINSIZE)) {
        return PyDict_New();
    }
    /* There are no strict guarantee that returned dict can contain minused
     * items without resize.  So we create medium size dict instead of very
     * large dict or MemoryError.
     */
    if (minused > USABLE_FRACTION(max_presize)) {
        log2_newsize = log2_max_presize;
    }
    else {
        log2_newsize = estimate_log2_keysize(minused);
    }

    new_keys = new_keys_object(log2_newsize, unicode);
    if (new_keys == NULL)
        return NULL;
#ifdef _Py_NO_GC_HEAD
    return new_dict_untracked(new_keys, NULL, 0, 0);
#else
    return new_dict(new_keys, NULL, 0, 0);
#endif
}

PyObject *
_PyDict_NewPresized(Py_ssize_t minused)
{
    return dict_new_presized(minused, false);
}

PyObject *
_PyDict_NewPresizedUnicode(Py_ssize_t minused)
{
    return dict_new_presized(minused, true);
}

PyObject *
_PyDict_FromValueItems(const PyValue *keys, Py_ssize_t key_stride,
                       const PyValue *values, Py_ssize_t value_stride,
                       Py_ssize_t count)
{
    /* The interpreter passes its own value window, as upstream's
       _PyDict_FromItems(): the arguments are asserted, not tested. */
    assert(count >= 0 && key_stride >= 0 && value_stride >= 0);
    assert(count == 0 || (keys != NULL && values != NULL));
    /* The caller's independently owning snapshot has stable address and
     * contents through this entire call, including allocation and hashing. */
    bool unicode = true;
    for (Py_ssize_t i = 0; i < count; i++) {
        assert(PyValue_IsLanguageValue(keys[i * key_stride]));
        assert(PyValue_IsLanguageValue(values[i * value_stride]));
        unicode = unicode && value_is_exact_unicode(keys[i * key_stride]);
    }
    PyObject *dict = dict_new_presized(count, unicode);
    if (dict == NULL) {
        return NULL;
    }
    for (Py_ssize_t i = 0; i < count; i++) {
        PyValue key = PyValue_DUP(keys[i * key_stride]);
        PyValue value = PyValue_DUP(values[i * value_stride]);
        if (_PyDict_SetValue_Take2((PyDictObject *)dict, key, value) < 0) {
            Py_XDECREF(dict);
            return NULL;
        }
    }
    return dict;
}

int
_PyDict_BuildFixedKeysDesc(PyObject *const *keys, Py_ssize_t n,
                           _PyDictFixedKeysDesc *desc)
{
    if (keys == NULL || desc == NULL || n < 1 || n > 8) {
        return 0;
    }
    Py_hash_t hashes[8];
    for (Py_ssize_t i = 0; i < n; i++) {
        PyObject *ko = keys[i];
        if (ko == NULL || !PyUnicode_CheckExact(ko)) {
            return 0;
        }
        Py_hash_t h = unicode_get_hash(ko);
        if (h == -1) {
            h = PyUnicode_Type.tp_hash(ko);
            if (h == -1) {
                PyErr_Clear();
                return 0;
            }
        }
        for (Py_ssize_t j = 0; j < i; j++) {
            if (desc->keys[j] == ko ||
                (hashes[j] == h && _PyUnicode_Equal(desc->keys[j], ko)))
            {
                return 0;
            }
        }
        desc->keys[i] = ko;
        hashes[i] = h;
    }

    uint8_t log2_size = (n <= (Py_ssize_t)USABLE_FRACTION((size_t)1 << PyDict_LOG_MINSIZE))
        ? PyDict_LOG_MINSIZE : (PyDict_LOG_MINSIZE + 1);
    size_t table_size = (size_t)1 << log2_size;
    size_t mask = table_size - 1;
    Py_ssize_t usable = USABLE_FRACTION(table_size);
    assert(n <= usable && table_size <= sizeof(desc->indices));

    memset(desc->indices, DKIX_EMPTY, sizeof(desc->indices));
    for (Py_ssize_t i = 0; i < n; i++) {
        size_t perturb = (size_t)hashes[i];
        size_t slot = perturb & mask;
        while (desc->indices[slot] != DKIX_EMPTY) {
            perturb >>= PERTURB_SHIFT;
            slot = (slot * 5u + perturb + 1u) & mask;
        }
        desc->indices[slot] = (int8_t)i;
    }

    desc->n = (uint8_t)n;
    desc->log2_size = log2_size;
    desc->log2_index_bytes = log2_size;
    desc->usable_rem = (uint8_t)(usable - n);
    return 1;
}

PyObject *
_PyDict_FromItems(PyObject *const *keys, Py_ssize_t keys_offset,
                  PyObject *const *values, Py_ssize_t values_offset,
                  Py_ssize_t length)
{
    bool unicode = true;
    PyObject *const *ks = keys;

    for (Py_ssize_t i = 0; i < length; i++) {
        if (!PyUnicode_CheckExact(*ks)) {
            unicode = false;
            break;
        }
        ks += keys_offset;
    }

    PyObject *dict = dict_new_presized(length, unicode);
    if (dict == NULL) {
        return NULL;
    }

    ks = keys;
    PyObject *const *vs = values;

    for (Py_ssize_t i = 0; i < length; i++) {
        PyObject *key = *ks;
        PyObject *value = *vs;
        if (setitem_lock_held((PyDictObject *)dict, key, value) < 0) {
            Py_DECREF(dict);
            return NULL;
        }
        ks += keys_offset;
        vs += values_offset;
    }

    return dict;
}


static void
dict_unhashable_type(PyObject *op, PyObject *key)
{
    PyObject *exc = PyErr_GetRaisedException();
    assert(exc != NULL);
    if (!Py_IS_TYPE(exc, (PyTypeObject*)PyExc_TypeError)) {
        PyErr_SetRaisedException(exc);
        return;
    }

    const char *errmsg;
    if (PyFrozenDict_Check(op)) {
        errmsg = "cannot use '%T' as a frozendict key (%S)";
    }
    else {
        errmsg = "cannot use '%T' as a dict key (%S)";
    }
    PyErr_Format(PyExc_TypeError, errmsg, key, exc);
    Py_DECREF(exc);
}

/* The cached hash of an exact str key, or -1 if key is not one or has none
   (the dictionary fast path of _PyObject_HashDictKey()). */
static inline Py_hash_t
cached_str_hash(PyValueBorrow key)
{
    PyObject *object = PyValue_ObjectOrNull(key);
    if (object == NULL || !PyUnicode_CheckExact(object)) {
        return -1;
    }
    return PyUnstable_Unicode_GET_CACHED_HASH(object);
}

static inline int
can_use_cached_str_lookup(PyDictObject *mp, Py_hash_t cached)
{
#ifndef Py_GIL_DISABLED
    /* A Unicode-only table compares exact strings without callbacks.
     * Mixed tables may call a stored key's Python equality method. */
    return cached != -1 && mp->ma_keys->dk_kind != DICT_KEYS_GENERAL;
#else
    /* Do not classify a mutable keys table without its synchronization. */
    (void)mp;
    (void)cached;
    return 0;
#endif
}

/* Fast inline hash for dict keys: handles cached exact str and inline int
   without an out-of-line call to _PyValue_Hash(). */
static inline Py_hash_t
dict_fast_value_hash(PyValueBorrow key)
{
    if (PyValue_IsObject(key)) {
        PyObject *object = PyValue_AsKnownObjectBorrow(key);
        if (PyUnicode_CheckExact(object)) {
            Py_hash_t hash = PyUnstable_Unicode_GET_CACHED_HASH(object);
            if (hash != -1) {
                return hash;
            }
        }
        else if (PyTuple_CheckExact(object)) {
            Py_hash_t hash = FT_ATOMIC_LOAD_SSIZE_RELAXED(
                _PyTuple_CAST(object)->ob_hash);
            if (hash != -1) {
                return hash;
            }
        }
        else if (PyBytes_CheckExact(object)) {
            Py_hash_t hash = _PyBytes_GET_CACHED_HASH(_PyBytes_CAST(object));
            if (hash != -1) {
                return hash;
            }
        }
    }
    else if (PyValue_IsInlineInt(key)) {
        return _PyLong_WordHash(PyValue_InlineInt64(key));
    }
    return _PyValue_Hash(key);
}

static Py_NO_INLINE _PyStatusValue
dict_get_value_slow(PyDictObject *mp, PyValueBorrow key)
{
    /* The caller owns the dictionary and the key for the whole call, so
     * hashing and equality need no pins here. */
    Py_hash_t hash = dict_fast_value_hash(key);
    if (hash != -1) {
        PyValue result = PyValue_NULL;
        int status = dict_lookup_value(mp, key, hash, &result);
        return (_PyStatusValue){status, result};
    }
    if (PyValue_IsObject(key)) {
        dict_unhashable_type((PyObject *)mp, PyValue_AsKnownObjectBorrow(key));
    }
    return (_PyStatusValue){-1, PyValue_NULL};
}

#ifndef Py_GIL_DISABLED
static Py_NO_INLINE _PyStatusValue _Py_HOT_FUNCTION
dict_get_value_unicode_miss(PyDictObject *mp, PyObject *key_obj,
                            Py_hash_t hash, size_t i, Py_ssize_t ix,
                            PyObject *ep_key)
{
    PyValueBorrow val = PyValue_Borrow(PyValue_NULL);
    Py_ssize_t found = dict_lookup_unicode_miss_impl(
        mp, key_obj, hash, i, ix, ep_key, &val);
    if (found < 0 || PyValue_IsNull(val)) {
        return (_PyStatusValue){0, PyValue_NULL};
    }
    _PyValue_RecheckHome(val);
    return (_PyStatusValue){1, PyValue_DUP(val)};
}
#endif

static inline _PyStatusValue
dict_get_value_status(PyDictObject *mp, PyValueBorrow key)
{
    assert(!PyValue_IsNull(key));
#ifndef Py_GIL_DISABLED
    PyDictKeysObject *dk = mp->ma_keys;
    if (!Py_UNLIKELY(dk->dk_kind == DICT_KEYS_GENERAL || !PyValue_IsPointerSpace(key))) {
        PyObject *key_obj = _PyValue_AsKnownObjectBorrowPointer(key);
        if (!Py_UNLIKELY(!PyUnicode_CheckExact(key_obj))) {
            Py_hash_t hash = unicode_get_hash(key_obj);
            if (!Py_UNLIKELY(hash == -1)) {
                size_t i = (size_t)hash & DK_MASK(dk);
                Py_ssize_t ix = dictkeys_get_index(dk, i);
                if (ix == DKIX_EMPTY) {
                    return (_PyStatusValue){0, PyValue_NULL};
                }
                PyObject *ep_key = NULL;
                if (ix >= 0) {
                    PyDictUnicodeEntry *ep = &DK_UNICODE_ENTRIES(dk)[ix];
                    ep_key = ep->me_key;
                    if (ep_key == key_obj) {
                        PyValue val = mp->ma_values != NULL
                            ? mp->ma_values->values[ix]
                            : ep->me_value;
                        if (PyValue_IsNull(val)) {
                            return (_PyStatusValue){0, PyValue_NULL};
                        }
                        _PyValue_RecheckHome(val);
                        return (_PyStatusValue){1, PyValue_DUP(val)};
                    }
                }
                return dict_get_value_unicode_miss(mp, key_obj, hash, i, ix, ep_key);
            }
        }
    }
#endif
    return dict_get_value_slow(mp, key);
}

static inline int
dict_get_value(PyDictObject *mp, PyValueBorrow key, PyValue *result)
{
    _PyStatusValue sv = dict_get_value_status(mp, key);
    *result = sv.value;
    return sv.status;
}

int
(PyDict_GetValue)(PyObject *op, PyValueBorrow key, PyValue *result)
{
    *result = PyValue_NULL;
    if (!PyAnyDict_Check(op) || !PyValue_IsLanguageValue(key)) {
        PyErr_BadInternalCall();
        return -1;
    }
    return dict_get_value((PyDictObject *)op, key, result);
}

int
(_PyDict_GetValue)(PyDictObject *mp, PyValueBorrow key, PyValue *result)
{
    assert(PyAnyDict_Check(mp));
    assert(PyValue_IsLanguageValue(key));
    return dict_get_value(mp, key, result);
}

int
PyDict_GetValueString(PyObject *op, const char *key, PyValue *result)
{
    *result = PyValue_NULL;
    if (!PyAnyDict_Check(op)) {
        PyErr_BadInternalCall();
        return -1;
    }
    PyObject *name = PyUnicode_FromString(key);
    if (name == NULL) {
        return -1;
    }
    int status = dict_get_value((PyDictObject *)op, PyValue_FromObjectBorrow(name), result);
    Py_DECREF(name);
    return status;
}

int
(_PyDict_ContainsValue)(PyDictObject *mp, PyValueBorrow key)
{
    assert(PyAnyDict_Check(mp));
    assert(PyValue_IsLanguageValue(key));
    Py_hash_t cached = cached_str_hash(key);
    if (can_use_cached_str_lookup(mp, cached)) {
        /* One probe of the keys, which compares exact strings without
         * callbacks; the value is only tested for presence (a split
         * table keeps the key of a deleted entry). */
        PyDictKeysObject *dk = mp->ma_keys;
        Py_ssize_t ix = unicodekeys_lookup_unicode_fast(
            dk, _PyValue_AsKnownObjectBorrowPointer(key), cached);
        if (ix < 0) {
            return 0;
        }
        PyValue value = dk->dk_kind == DICT_KEYS_SPLIT
            ? mp->ma_values->values[ix]
            : DK_UNICODE_ENTRIES(dk)[ix].me_value;
        return !PyValue_IsNull(value);
    }
    PyValue value = PyValue_NULL;
    int status = dict_get_value(mp, key, &value);
    PyValue_XCLOSE(value);
    return status;
}

int
(PyDict_ContainsValue)(PyObject *op, PyValueBorrow key)
{
    if (!PyAnyDict_Check(op) || !PyValue_IsLanguageValue(key)) {
        PyErr_BadInternalCall();
        return -1;
    }
    return _PyDict_ContainsValue((PyDictObject *)op, key);
}

int
PyDict_NextValue(PyObject *op, Py_ssize_t *position,
                 PyValue *key, PyValue *value)
{
    if (key != NULL) {
        *key = PyValue_NULL;
    }
    if (value != NULL) {
        *value = PyValue_NULL;
    }
    if (key != NULL && key == value) {
        PyErr_SetString(PyExc_ValueError, "dictionary outputs must be distinct");
        return -1;
    }
    if (!PyAnyDict_Check(op)) {
        PyErr_BadInternalCall();
        return -1;
    }
    return _PyDict_NextValue((PyDictObject *)op, position, key, value, NULL);
}

Py_ssize_t
_PyDict_LookupIndexAndOwnedValue(PyDictObject *mp, PyObject *name, PyValue *out)
{
    *out = PyValue_NULL;
    assert(PyDict_CheckExact(mp));
    assert(PyUnicode_CheckExact(name));
    /* Caller retains the dictionary and exact Unicode metadata name. The
     * returned index remains usable only with the same current keys/layout. */
    PyValueBorrow query = PyValue_FromObjectBorrow(name);
    PyValueBorrow value = PyValue_Borrow(PyValue_NULL);
    Py_hash_t hash = unicode_get_hash(name);
    if (hash == -1) {
        hash = _PyValue_Hash(query);
    }
    Py_ssize_t index = hash == -1 ? DKIX_ERROR : dict_lookup_inline(mp, query, hash, &value);
    if (index >= 0 && !PyValue_IsNull(value)) {
        *out = PyValue_DUP(value);
    }
    return index;
}


Py_ssize_t
_PyDict_LookupIndex(PyDictObject *mp, PyObject *key)
{
    assert(PyDict_CheckExact(mp));
    assert(PyUnicode_CheckExact(key));
    /* The caller roots the exact metadata name and dictionary. No owned
     * value is released after selecting the returned index. */
    Py_hash_t hash = unicode_get_hash(key);
    if (hash == -1) {
        hash = _PyObject_HashDictKey(key);
        if (hash == -1) {
            return DKIX_ERROR;
        }
    }
    PyValueBorrow value = PyValue_Borrow(PyValue_NULL);
    return dict_lookup_inline(mp, PyValue_FromObjectBorrow(key), hash, &value);
}


/* The entries below pass the box argument of their caller (THUNK). */
static int
dict_getitemref_owned(PyObject *op, PyObject *key, Py_hash_t hash,
                      PyObject **result _PyBox_AT_PARAM)
{
    *result = NULL;
    PyValueBorrow query = PyValue_FromObjectBorrow(key);
    PyValue value = PyValue_NULL;
    PyObject *object = NULL;
    int status = -1;
    if (hash == -1) {
        if (PyUnicode_CheckExact(key)) {
            hash = unicode_get_hash(key);
        }
        if (hash == -1) {
            hash = _PyValue_Hash(query);
            if (hash == -1) {
                dict_unhashable_type(op, key);
                goto done;
            }
        }
    }
    status = dict_lookup_value((PyDictObject *)op, query, hash, &value);
    if (status == 1) {
        object = _PyValue_AsObjectFor(value, at);
        if (object == NULL) {
            status = -1;
        }
    }
done:
    PyValue_XCLOSE(value);
    if (status < 0) {
        Py_XDECREF(object);
        return -1;
    }
    *result = object;
    return status;
}

/* Gets an item and provides a new reference if the value is present.
 * Returns 1 if the key is present, 0 if the key is missing, and -1 if an
 * exception occurred.
*/
int
_PyDict_GetItemRef_KnownHash_LockHeld(PyDictObject *op, PyObject *key,
                                      Py_hash_t hash, PyObject **result)
{
    return dict_getitemref_owned(
        (PyObject *)op, key, hash, result
        _PyBox_AT_ARG(_PyValue_THUNK_AT(BOX_SITE_DICT)));
}

/* Gets an item and provides a new reference if the value is present.
 * Returns 1 if the key is present, 0 if the key is missing, and -1 if an
 * exception occurred.
*/
int
_PyDict_GetItemRef_KnownHash(PyDictObject *op, PyObject *key,
                            Py_hash_t hash, PyObject **result)
{
    return dict_getitemref_owned(
        (PyObject *)op, key, hash, result
        _PyBox_AT_ARG(_PyValue_THUNK_AT(BOX_SITE_DICT)));
}

int
PyDict_GetItemRef(PyObject *op, PyObject *key, PyObject **result)
{
    if (!PyAnyDict_Check(op)) {
        *result = NULL;
        PyErr_BadInternalCall();
        return -1;
    }
    return dict_getitemref_owned(
        op, key, -1, result _PyBox_AT_ARG(_PyValue_THUNK_AT(BOX_SITE_DICT)));
}

int
_PyDict_GetItemRef_Unicode_LockHeld(PyDictObject *op, PyObject *key,
                                    PyObject **result)
{
    ASSERT_DICT_LOCKED(op);
    assert(PyUnicode_CheckExact(key));
    return dict_getitemref_owned(
        (PyObject *)op, key, -1, result
        _PyBox_AT_ARG(_PyValue_THUNK_AT(BOX_SITE_DICT)));
}

static PyObject *
dict_borrow_item_knownhash(PyObject *op, PyObject *key, Py_hash_t hash)
{
    PyDictObject *mp = (PyDictObject *)op;
    if (PyUnicode_CheckExact(key)) {
        if (hash == -1) {
            hash = hash_unicode_key(key);
        }
#ifndef Py_GIL_DISABLED
        PyDictKeysObject *dk = mp->ma_keys;
        if (dk->dk_kind != DICT_KEYS_GENERAL) {
            Py_ssize_t ix = unicodekeys_lookup_unicode_fast(dk, key, hash);
            if (ix < 0) {
                return NULL;
            }
            PyValueBorrow val = dk->dk_kind == DICT_KEYS_SPLIT
                ? PyValue_Borrow(mp->ma_values->values[ix])
                : PyValue_Borrow(DK_UNICODE_ENTRIES(dk)[ix].me_value);
            return _PyValue_BorrowAsObject(val);
        }
#endif
    }
    else if (hash == -1) {
        PyValueBorrow query = PyValue_FromObjectBorrow(key);
        hash = _PyValue_Hash(query);
        if (hash == -1) {
            dict_unhashable_type(op, key);
            return NULL;
        }
    }
    PyValueBorrow value = PyValue_Borrow(PyValue_NULL);
    Py_ssize_t ix = dict_lookup_inline(mp, PyValue_FromObjectBorrow(key), hash, &value);
    if (ix < 0 || PyValue_IsNull(value)) {
        return NULL;
    }
    return _PyValue_BorrowAsObject(value);
}

PyAPI_FUNC(PyObject *)
_PyDict_BorrowItemWithError(PyObject *op, PyObject *key)
{
    if (!PyAnyDict_Check(op)) {
        PyErr_BadInternalCall();
        return NULL;
    }
    return dict_borrow_item_knownhash(op, key, -1);
}

PyAPI_FUNC(PyObject *)
_PyDict_BorrowItemKnownHash(PyObject *op, PyObject *key, Py_hash_t hash)
{
    if (!PyAnyDict_Check(op)) {
        PyErr_BadInternalCall();
        return NULL;
    }
    assert(hash != -1);
    return dict_borrow_item_knownhash(op, key, hash);
}

PyAPI_FUNC(PyObject *)
_PyDict_BorrowItem(PyObject *op, PyObject *key)
{
    if (!PyAnyDict_Check(op)) {
        return NULL;
    }
#ifndef Py_GIL_DISABLED
    if (PyUnicode_CheckExact(key)) {
        PyDictObject *mp = (PyDictObject *)op;
        PyDictKeysObject *dk = mp->ma_keys;
        if (dk->dk_kind != DICT_KEYS_GENERAL) {
            Py_hash_t hash = hash_unicode_key(key);
            Py_ssize_t ix = unicodekeys_lookup_unicode_fast(dk, key, hash);
            if (ix < 0) {
                return NULL;
            }
            PyValueBorrow val = dk->dk_kind == DICT_KEYS_SPLIT
                ? PyValue_Borrow(mp->ma_values->values[ix])
                : PyValue_Borrow(DK_UNICODE_ENTRIES(dk)[ix].me_value);
            if (PyValue_IsNull(val)) {
                return NULL;
            }
            if (PyValue_IsObject(val)) {
                return PyValue_AsKnownObjectBorrow(val);
            }
            if (PyValue_IsInlineInt(val)) {
                int64_t ival = PyValue_InlineInt64(val);
                if (_PY_IS_SMALL_INT(ival)) {
                    return (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + ival];
                }
            }
            PyThreadState *tstate = _PyThreadState_GET();
            PyObject *exc = _PyErr_GetRaisedException(tstate);
            PyObject *res = _PyValue_BorrowAsObject(val);
            if (res == NULL && _PyErr_Occurred(tstate)) {
                _PyErr_Clear(tstate);
            }
            if (exc != NULL) {
                _PyErr_SetRaisedException(tstate, exc);
            }
            return res;
        }
    }
#endif
    PyThreadState *tstate = _PyThreadState_GET();
    PyObject *exc = _PyErr_GetRaisedException(tstate);
    PyObject *res = dict_borrow_item_knownhash(op, key, -1);
    if (res == NULL && _PyErr_Occurred(tstate)) {
        _PyErr_Clear(tstate);
    }
    if (exc != NULL) {
        _PyErr_SetRaisedException(tstate, exc);
    }
    return res;
}

PyAPI_FUNC(PyObject *)
_PyDict_BorrowItemString(PyObject *op, const char *key)
{
    if (!PyAnyDict_Check(op)) {
        return NULL;
    }
    PyThreadState *tstate = _PyThreadState_GET();
    PyObject *exc = _PyErr_GetRaisedException(tstate);
    PyObject *kv = PyUnicode_FromString(key);
    if (kv == NULL) {
        _PyErr_Clear(tstate);
        if (exc != NULL) {
            _PyErr_SetRaisedException(tstate, exc);
        }
        return NULL;
    }
    PyObject *res = _PyDict_BorrowItem(op, kv);
    Py_DECREF(kv);
    if (exc != NULL) {
        _PyErr_SetRaisedException(tstate, exc);
    }
    return res;
}


PyObject *
_PyDict_LoadGlobalValue(PyDictObject *globals, PyDictObject *builtins, PyObject *key, PyValue *res)
{
    Py_ssize_t ix;
    Py_hash_t hash;

    hash = _PyObject_HashDictKey(key);
    if (hash == -1) {
        *res = PyValue_NULL;
        return NULL;
    }

    /* namespace 1: globals */
    ix = _Py_dict_lookup_threadsafe_value(globals, key, hash, res);
    if (ix == DKIX_ERROR) {
        return NULL;
    }
    if (ix != DKIX_EMPTY && !PyValue_IsNull(*res)) {
        return (PyObject *)globals;
    }

    /* namespace 2: builtins */
    ix = _Py_dict_lookup_threadsafe_value(builtins, key, hash, res);
    assert(ix >= 0 || PyValue_IsNull(*res));
    return PyValue_IsNull(*res) ? NULL : (PyObject *)builtins;
}

PyObject *
_PyDict_LoadBuiltinsFromGlobals(PyObject *globals)
{
    if (!PyAnyDict_Check(globals)) {
        PyErr_BadInternalCall();
        return NULL;
    }

    PyDictObject *mp = (PyDictObject *)globals;
    PyValue ref;
    int found = _PyDict_GetStrValue(mp, &_Py_ID(__builtins__), &ref);
    if (found < 0) {
        return NULL;
    }
    if (!found) {
        return Py_NewRef(PyEval_GetBuiltins());
    }
    PyObject *object = _PyValue_AsObjectAt(ref, BOX_SITE_DICT);
    if (object == NULL) {
        PyValue_XCLOSE(ref);
        return NULL;
    }
    PyObject *builtins = object;
    if (PyModule_Check(builtins)) {
        builtins = _PyModule_GetDict(builtins);
        assert(builtins != NULL);
    }
    _Py_INCREF_BUILTINS(builtins);
    Py_XDECREF(object);
    PyValue_XCLOSE(ref);
    return builtins;
}

#define frozendict_does_not_support(WHAT) \
    PyErr_SetString(PyExc_TypeError, "frozendict object does " \
                    "not support item " WHAT)

/* Consumes references to key and value */
static int
setitem_take2_lock_held_known_hash(PyDictObject *mp, PyValue key,
                                   PyValue value, Py_hash_t hash)
{
    assert(PyValue_IsLanguageValue(key) && PyValue_IsLanguageValue(value));
    assert(PyAnyDict_Check(mp));
    assert(can_modify_dict(mp));
    assert(hash != -1);
    if (mp->ma_keys == Py_EMPTY_KEYS) {
        return insert_to_emptydict(mp, key, hash, value);
    }
    return insertdict(mp, key, hash, value);
}

/* The key has no hash: report it and release both owners. */
static _Py_COLD_FUNCTION Py_NO_INLINE int
setitem_unhashable(PyDictObject *mp, PyValue key, PyValue value)
{
    if (PyValue_IsObject(key)) {
        dict_unhashable_type((PyObject *)mp, PyValue_AsKnownObjectBorrow(key));
    }
    PyValue_XCLOSE(value);
    PyValue_XCLOSE(key);
    return -1;
}

static int
setitem_take2_lock_held(PyDictObject *mp, PyValue key, PyValue value)
{
    assert(PyValue_IsLanguageValue(key) && PyValue_IsLanguageValue(value));
    assert(PyAnyDict_Check(mp));
    Py_hash_t hash;
    if (value_is_exact_unicode(key)) {
        hash = hash_unicode_key(PyValue_AsKnownObjectBorrow(key));
        if (Py_UNLIKELY(hash == -1)) {
            return setitem_unhashable(mp, key, value);
        }
    }
    else if (PyValue_IsInlineInt(key)) {
        hash = _PyLong_WordHash(PyValue_InlineInt64(key));
    }
    else {
        hash = _PyValue_Hash(key);
        if (hash == -1) {
            return setitem_unhashable(mp, key, value);
        }
    }
    return setitem_take2_lock_held_known_hash(mp, key, value, hash);
}

int
_PyDict_SetValue_Take2(PyDictObject *mp, PyValue key, PyValue value)
{
    int status;
    Py_BEGIN_CRITICAL_SECTION(mp);
    status = setitem_take2_lock_held(mp, key, value);
    Py_END_CRITICAL_SECTION();
    return status;
}

int
_PyDict_SetValue_Take2_KnownHash(PyDictObject *mp, PyValue key, PyValue value,
                              Py_hash_t hash)
{
    int status;
    Py_BEGIN_CRITICAL_SECTION(mp);
    status = setitem_take2_lock_held_known_hash(mp, key, value, hash);
    Py_END_CRITICAL_SECTION();
    return status;
}

int
(PyDict_SetValue)(PyObject *op, PyValueBorrow key, PyValueBorrow value)
{
    assert(PyValue_IsLanguageValue(key) && PyValue_IsLanguageValue(value));
    if (!PyDict_Check(op)) {
        if (PyFrozenDict_Check(op)) {
            frozendict_does_not_support("assignment");
        }
        else {
            PyErr_BadInternalCall();
        }
        return -1;
    }
    return _PyDict_SetValue((PyDictObject *)op, key, value);
}

int
(_PyDict_SetValueReportStore)(PyObject *op, PyValueBorrow key,
                              PyValueBorrow value, int *stored_out,
                              PyValue *displaced_out)
{
    assert(PyValue_IsLanguageValue(key) && PyValue_IsLanguageValue(value));
    if (stored_out != NULL) {
        FT_ATOMIC_STORE_INT(*stored_out, 0);
    }
    if (displaced_out != NULL) {
        *displaced_out = PyValue_NULL;
    }
    if (!PyDict_Check(op)) {
        if (PyFrozenDict_Check(op)) {
            frozendict_does_not_support("assignment");
        }
        else {
            PyErr_BadInternalCall();
        }
        return -1;
    }
    PyDictObject *mp = (PyDictObject *)op;
    PyValue owned_key = PyValue_DUP(key);
    PyValue owned_val = PyValue_DUP(value);
    int status;
    Py_BEGIN_CRITICAL_SECTION(mp);
    assert(can_modify_dict(mp));
    Py_hash_t hash;
    if (value_is_exact_unicode(owned_key)) {
        hash = hash_unicode_key(PyValue_AsKnownObjectBorrow(owned_key));
        if (Py_UNLIKELY(hash == -1)) {
            status = setitem_unhashable(mp, owned_key, owned_val);
            goto done;
        }
    }
    else if (PyValue_IsInlineInt(owned_key)) {
        hash = _PyLong_WordHash(PyValue_InlineInt64(owned_key));
    }
    else {
        hash = _PyValue_Hash(owned_key);
        if (hash == -1) {
            status = setitem_unhashable(mp, owned_key, owned_val);
            goto done;
        }
    }
    status = insertdict_general(mp, owned_key, hash, owned_val,
                                stored_out, displaced_out);
done:;
    Py_END_CRITICAL_SECTION();
    return status;
}

#ifndef Py_GIL_DISABLED
static Py_NO_INLINE int
insertdict_tuple2_leaf(PyDictObject *mp, PyValueBorrow key,
                       PyTupleObject *tup, PyValueBorrow value)
{
    assert(!(mp->_ma_watcher_tag & DICT_WATCHER_MASK));
    assert(mp->ma_values == NULL);
    Py_hash_t hash;
    if (!dict_tuple2_leaf_hash(tup, &hash)) {
        return _PyDict_SetValue_Take2(mp, PyValue_DUP(key), PyValue_DUP(value));
    }
    PyDictKeysObject *keys = mp->ma_keys;
    if (keys == Py_EMPTY_KEYS) {
        PyDictKeysObject *newkeys = new_keys_object_inline(
            PyDict_LOG_MINSIZE, false);
        if (newkeys == NULL) {
            return -1;
        }
        dict_maintain_tracking(mp, key, value);
        PyValue owned_key = PyValue_DUP(key);
        PyValue owned_val = PyValue_DUP(value);
        _PyValue_CheckHome(owned_key);
        _PyValue_CheckHome(owned_val);
        ((int8_t *)newkeys->dk_indices)[_PyHash_MixIndex(hash) & (PyDict_MINSIZE - 1)] = 0;
        PyDictKeyEntry *ep = DK_ENTRIES(newkeys);
        ep->me_key = owned_key;
        ep->me_value = owned_val;
        ep->me_hash = hash;
        newkeys->dk_usable--;
        newkeys->dk_nentries = 1;
        mp->ma_used = 1;
        set_keys(mp, newkeys);
        return 0;
    }
    if (keys->dk_kind == DICT_KEYS_GENERAL) {
        PyValue k0 = tup->ob_item[0];
        PyValue k1 = tup->ob_item[1];
        size_t mask = DK_MASK(keys);
        size_t perturb = (size_t)hash;
        size_t i = _PyHash_MixIndex(hash) & mask;
        PyDictKeyEntry *entries = DK_ENTRIES(keys);
        Py_ssize_t free_slot = -1;
        for (;;) {
            Py_ssize_t ix = dictkeys_get_index(keys, i);
            if (ix >= 0) {
                PyDictKeyEntry *ep = &entries[ix];
                if (PyValue_Is(ep->me_key, key)) {
                    replace_value(mp, key, ix,
                                  PyValue_Borrow(ep->me_value),
                                  PyValue_DUP(value));
                    return 0;
                }
                if (ep->me_hash == hash) {
                    if (PyValue_IsObject(ep->me_key)) {
                        PyObject *eo = PyValue_AsKnownObjectBorrow(ep->me_key);
                        if (PyTuple_CheckExact(eo)) {
                            if (Py_SIZE(eo) == 0) {
                                goto next_ins_t2;
                            }
                            if (Py_SIZE(eo) == 2) {
                                PyTupleObject *et = _PyTuple_CAST(eo);
                                int r0 = dict_tuple2_leaf_elem_eq(
                                    k0, et->ob_item[0]);
                                if (r0 == 0) {
                                    goto next_ins_t2;
                                }
                                if (r0 > 0) {
                                    int r1 = dict_tuple2_leaf_elem_eq(
                                        k1, et->ob_item[1]);
                                    if (r1 == 0) {
                                        goto next_ins_t2;
                                    }
                                    if (r1 > 0) {
                                        replace_value(
                                            mp, key, ix,
                                            PyValue_Borrow(ep->me_value),
                                            PyValue_DUP(value));
                                        return 0;
                                    }
                                }
                            }
                        }
                    }
                    return _PyDict_SetValue_Take2_KnownHash(
                        mp, PyValue_DUP(key), PyValue_DUP(value), hash);
                }
            }
            else {
                if (free_slot < 0) {
                    free_slot = (Py_ssize_t)i;
                }
                if (ix == DKIX_EMPTY) {
                    break;
                }
            }
        next_ins_t2:
            perturb >>= PERTURB_SHIFT;
            i = mask & (i * 5 + perturb + 1);
        }
        if (Py_UNLIKELY(keys->dk_usable <= 0)) {
            if (insertion_resize(mp, 0) < 0) {
                return -1;
            }
            free_slot = find_empty_slot(mp->ma_keys, hash);
        }
        insert_combined_dict(mp, hash, free_slot,
                             PyValue_DUP(key), PyValue_DUP(value));
        return 0;
    }
    return _PyDict_SetValue_Take2_KnownHash(
        mp, PyValue_DUP(key), PyValue_DUP(value), hash);
}
#endif

static Py_NO_INLINE int
dict_set_value_slow(PyDictObject *mp, PyValueBorrow key, PyValueBorrow value)
{
#ifndef Py_GIL_DISABLED
    if (!Py_UNLIKELY((mp->_ma_watcher_tag & DICT_WATCHER_MASK) != 0 ||
                     mp->ma_values != NULL) &&
        PyValue_IsInlineInt(key))
    {
        PyDictKeysObject *keys = mp->ma_keys;
        Py_hash_t hash = _PyLong_WordHash(PyValue_InlineInt64(key));
        if (keys == Py_EMPTY_KEYS) {
            PyDictKeysObject *newkeys = new_keys_object_inline(PyDict_LOG_MINSIZE, false);
            if (newkeys == NULL) {
                return -1;
            }
            dict_maintain_tracking_value(mp, value);
            PyValue owned_val = PyValue_DUP(value);
            _PyValue_CheckHome(owned_val);
            ((int8_t *)newkeys->dk_indices)[_PyHash_MixIndex(hash) & (PyDict_MINSIZE - 1)] = 0;
            PyDictKeyEntry *ep = DK_ENTRIES(newkeys);
            ep->me_key = PyValue_DUP(key);
            ep->me_value = owned_val;
            ep->me_hash = hash;
            newkeys->dk_usable--;
            newkeys->dk_nentries = 1;
            mp->ma_used = 1;
            set_keys(mp, newkeys);
            return 0;
        }
        if (keys->dk_kind == DICT_KEYS_GENERAL) {
            PyValue owned_key = PyValue_DUP(key);
            PyValue owned_val = PyValue_DUP(value);
            int fast = insertdict_inline_int_key(mp, owned_key, hash, owned_val);
            if (fast != 0) {
                return fast < 0 ? -1 : 0;
            }
            return _PyDict_SetValue_Take2_KnownHash(mp, owned_key, owned_val, hash);
        }
        return _PyDict_SetValue_Take2_KnownHash(mp, PyValue_DUP(key),
                                                PyValue_DUP(value), hash);
    }
    if (!Py_UNLIKELY((mp->_ma_watcher_tag & DICT_WATCHER_MASK) != 0 ||
                     mp->ma_values != NULL) &&
        PyValue_IsObject(key))
    {
        PyObject *ko = PyValue_AsKnownObjectBorrow(key);
        if (PyTuple_CheckExact(ko) && Py_SIZE(ko) == 2) {
            return insertdict_tuple2_leaf(mp, key, _PyTuple_CAST(ko), value);
        }
    }
#endif
    return _PyDict_SetValue_Take2(mp, PyValue_DUP(key), PyValue_DUP(value));
}

#ifndef Py_GIL_DISABLED
static Py_NO_INLINE int
dict_set_value_dealloc_old(PyObject *old_obj)
{
    _Py_Dealloc(old_obj);
    return 0;
}

static Py_NO_INLINE int
dict_set_value_knownhash_slow(PyDictObject *mp, PyValueBorrow key,
                              PyValueBorrow value, Py_hash_t hash)
{
    assert(!(mp->_ma_watcher_tag & DICT_WATCHER_MASK));
    assert(mp->ma_values == NULL);
    assert(value_is_exact_unicode(key));
    assert(DK_IS_UNICODE(mp->ma_keys));
    assert(hash != -1);
    PyDictKeysObject *keys = mp->ma_keys;
    if (keys == Py_EMPTY_KEYS) {
        PyDictKeysObject *newkeys = new_keys_object_inline(PyDict_LOG_MINSIZE, true);
        if (newkeys == NULL) {
            return -1;
        }
        dict_maintain_tracking_value(mp, value);
        PyValue owned_key = PyValue_DUP(key);
        PyValue owned_val = PyValue_DUP(value);
        _PyValue_CheckHome(owned_key);
        _PyValue_CheckHome(owned_val);
        ((int8_t *)newkeys->dk_indices)[(size_t)hash & (PyDict_MINSIZE - 1)] = 0;
        PyDictUnicodeEntry *ep = DK_UNICODE_ENTRIES(newkeys);
        ep->me_key = PyValue_AsKnownObjectSteal(owned_key);
        ep->me_value = owned_val;
        newkeys->dk_usable--;
        newkeys->dk_nentries = 1;
        mp->ma_used = 1;
        set_keys(mp, newkeys);
        return 0;
    }
    PyObject *key_obj = PyValue_AsKnownObjectBorrow(key);
    PyDictUnicodeEntry *entries = DK_UNICODE_ENTRIES(keys);
    const int log2size = DK_LOG_SIZE(keys);
    const size_t mask = ((size_t)1 << log2size) - 1;
    size_t i = (size_t)hash & mask;
    size_t perturb = (size_t)hash;
    Py_ssize_t free_slot = -1;
    if (log2size < 8) {
        const int8_t *indices = (const int8_t *)keys->dk_indices;
        for (;;) {
            Py_ssize_t ix = indices[i];
            if (ix >= 0) {
                PyObject *ep_key = entries[ix].me_key;
                if (ep_key == key_obj ||
                    (unicode_get_hash(ep_key) == hash &&
                     dict_unicode_eq(ep_key, key_obj)))
                {
                    replace_value(mp, key, ix,
                                  PyValue_Borrow(entries[ix].me_value),
                                  PyValue_DUP(value));
                    return 0;
                }
            }
            else {
                if (free_slot < 0) {
                    free_slot = (Py_ssize_t)i;
                }
                if (ix == DKIX_EMPTY) {
                    break;
                }
            }
            perturb >>= PERTURB_SHIFT;
            i = mask & (i * 5 + perturb + 1);
        }
    }
    else if (log2size < 16) {
        const int16_t *indices = (const int16_t *)keys->dk_indices;
        for (;;) {
            Py_ssize_t ix = indices[i];
            if (ix >= 0) {
                PyObject *ep_key = entries[ix].me_key;
                if (ep_key == key_obj ||
                    (unicode_get_hash(ep_key) == hash &&
                     dict_unicode_eq(ep_key, key_obj)))
                {
                    replace_value(mp, key, ix,
                                  PyValue_Borrow(entries[ix].me_value),
                                  PyValue_DUP(value));
                    return 0;
                }
            }
            else {
                if (free_slot < 0) {
                    free_slot = (Py_ssize_t)i;
                }
                if (ix == DKIX_EMPTY) {
                    break;
                }
            }
            perturb >>= PERTURB_SHIFT;
            i = mask & (i * 5 + perturb + 1);
        }
    }
    else {
        for (;;) {
            Py_ssize_t ix = dictkeys_get_index(keys, i);
            if (ix >= 0) {
                PyObject *ep_key = entries[ix].me_key;
                if (ep_key == key_obj ||
                    (unicode_get_hash(ep_key) == hash &&
                     dict_unicode_eq(ep_key, key_obj)))
                {
                    replace_value(mp, key, ix,
                                  PyValue_Borrow(entries[ix].me_value),
                                  PyValue_DUP(value));
                    return 0;
                }
            }
            else {
                if (free_slot < 0) {
                    free_slot = (Py_ssize_t)i;
                }
                if (ix == DKIX_EMPTY) {
                    break;
                }
            }
            perturb >>= PERTURB_SHIFT;
            i = mask & (i * 5 + perturb + 1);
        }
    }
    if (keys->dk_usable <= 0) {
        return insertdict_unicode_key_grow(mp, hash, PyValue_DUP(key),
                                           PyValue_DUP(value)) < 0 ? -1 : 0;
    }
    insert_combined_dict(mp, hash, free_slot, PyValue_DUP(key),
                         PyValue_DUP(value));
    return 0;
}

static Py_NO_INLINE int
dict_set_value_unicode_unhashed(PyDictObject *mp, PyValueBorrow key,
                                PyValueBorrow value)
{
    PyObject *key_obj = PyValue_AsKnownObjectBorrow(key);
    Py_hash_t hash = compute_unicode_key_hash(key_obj);
    PyDictKeysObject *keys = mp->ma_keys;
    if (keys == Py_EMPTY_KEYS) {
        return insert_to_emptydict(mp, PyValue_DUP(key), hash,
                                   PyValue_DUP(value));
    }
    int fast = insertdict_unicode_key(mp, PyValue_DUP(key), hash,
                                      PyValue_DUP(value));
    assert(fast != 0);
    return fast < 0 ? -1 : 0;
}
#endif

int
(_PyDict_SetValue)(PyDictObject *mp, PyValueBorrow key, PyValueBorrow value)
{
    assert(PyDict_Check(mp));
    assert(PyValue_IsLanguageValue(key) && PyValue_IsLanguageValue(value));
#ifndef Py_GIL_DISABLED
    if (!Py_UNLIKELY((mp->_ma_watcher_tag & DICT_WATCHER_MASK) != 0 ||
                     mp->ma_values != NULL)) {
        PyDictKeysObject *keys = mp->ma_keys;
        if (value_is_exact_unicode(key) && DK_IS_UNICODE(keys)) {
            PyObject *key_obj = PyValue_AsKnownObjectBorrow(key);
            Py_hash_t hash = unicode_get_hash(key_obj);
            if (Py_UNLIKELY(hash == -1)) {
                return dict_set_value_unicode_unhashed(mp, key, value);
            }
            int log2size = DK_LOG_SIZE(keys);
            if (Py_UNLIKELY(log2size >= 16)) {
                return dict_set_value_knownhash_slow(mp, key, value, hash);
            }
            size_t i = (size_t)hash & (((size_t)1 << log2size) - 1);
            Py_ssize_t ix0 = (log2size < 8)
                ? ((const int8_t *)keys->dk_indices)[i]
                : ((const int16_t *)keys->dk_indices)[i];
            if (ix0 == DKIX_EMPTY) {
                if (keys->dk_usable > 0) {
                    dict_maintain_tracking_value(mp, value);
                    PyValue owned_key = PyValue_DUP(key);
                    PyValue owned_val = PyValue_DUP(value);
                    _PyValue_CheckHome(owned_key);
                    _PyValue_CheckHome(owned_val);
                    keys->dk_version = 0;
                    Py_ssize_t ix = keys->dk_nentries;
                    PyDictUnicodeEntry *ep = &DK_UNICODE_ENTRIES(keys)[ix];
                    ep->me_key = PyValue_AsKnownObjectSteal(owned_key);
                    ep->me_value = owned_val;
                    if (log2size < 8) {
                        ((int8_t *)keys->dk_indices)[i] = (int8_t)ix;
                    }
                    else {
                        ((int16_t *)keys->dk_indices)[i] = (int16_t)ix;
                    }
                    keys->dk_usable--;
                    keys->dk_nentries = ix + 1;
                    mp->ma_used++;
                    return 0;
                }
                return dict_set_value_knownhash_slow(mp, key, value, hash);
            }
            if (ix0 >= 0) {
                PyDictUnicodeEntry *ep = &DK_UNICODE_ENTRIES(keys)[ix0];
                if (ep->me_key == key_obj) {
                    dict_maintain_tracking_value(mp, value);
                    PyValue owned_val = PyValue_DUP(value);
                    _PyValue_CheckHome(owned_val);
                    PyValue owner = ep->me_value;
                    ep->me_value = owned_val;
                    if (PyValue_RefcountOnObject(owner)) {
                        PyObject *old_obj = PyValue_AsKnownObjectSteal(owner);
#if !defined(Py_REF_DEBUG) && !defined(Py_TRACE_REFS) && !defined(Py_STATS)
                        assert(!_Py_IsStaticImmortal(old_obj));
                        if (Py_UNLIKELY(--old_obj->ob_refcnt == 0)) {
                            return dict_set_value_dealloc_old(old_obj);
                        }
#else
                        Py_DECREF_MORTAL(old_obj);
#endif
                    }
                    return 0;
                }
            }
            return dict_set_value_knownhash_slow(mp, key, value, hash);
        }
    }
#endif
    return dict_set_value_slow(mp, key, value);
}

int
(_PyDict_SetValue_KnownHash)(PyDictObject *mp, PyValueBorrow key, PyValueBorrow value,
                              Py_hash_t hash)
{
    assert(PyDict_Check(mp));
    assert(PyValue_IsLanguageValue(key) && PyValue_IsLanguageValue(value));
    return _PyDict_SetValue_Take2_KnownHash(mp, PyValue_DUP(key),
                                            PyValue_DUP(value), hash);
}

int
_PyDict_SetItem_Take2(PyDictObject *mp, PyObject *key, PyObject *value)
{
    PyValue key_value = PyValue_PrepareOwned(key);
    PyValue value_value = PyValue_PrepareOwned(value);
    return _PyDict_SetValue_Take2(mp, key_value, value_value);
}

int
_PyDict_SetItem_Take2_KnownHash(PyDictObject *mp, PyObject *key,
                              PyObject *value, Py_hash_t hash)
{
    PyValue key_value = PyValue_PrepareOwned(key);
    PyValue value_value = PyValue_PrepareOwned(value);
    return _PyDict_SetValue_Take2_KnownHash(mp, key_value, value_value, hash);
}

/* CAUTION: PyDict_SetItem() must guarantee that it won't resize the
 * dictionary if it's merely replacing the value for an existing key.
 * This means that it's safe to loop over a dictionary with PyDict_NextEntryRef()
 * and occasionally replace a value -- but you can't insert new keys or
 * remove them.
 */
int
PyDict_SetItem(PyObject *op, PyObject *key, PyObject *value)
{
    assert(key != NULL && value != NULL);
    if (PyDict_CheckExact(op) && PyUnicode_CheckExact(key)) {
        PyValueBorrow k = _PyValue_PointerBorrow(key);
        PyValueBorrow v = PyValue_FromObjectBorrow(value);
        int res = _PyDict_SetValue((PyDictObject *)op, k, v);
        if (res == 0 && PyValue_IsInline(v) &&
            _PyBorrow_PinIfInline(value, v) < 0)
        {
            return -1;
        }
        return res;
    }
    PyValueBorrow k = PyValue_FromObjectBorrow(key);
    PyValueBorrow v = PyValue_FromObjectBorrow(value);
    int res = PyDict_SetValue(op, k, v);
    if (res == 0) {
        if (_PyBorrow_PinIfInline(value, v) < 0 ||
            _PyBorrow_PinIfInline(key, k) < 0)
        {
            return -1;
        }
    }
    return res;
}

static int
_PyAnyDict_SetItem(PyObject *op, PyObject *key, PyObject *value)
{
    assert(PyAnyDict_Check(op));
    return _PyDict_SetValue_Take2((PyDictObject *)op,
        PyValue_DUP(PyValue_FromObjectBorrow(key)),
        PyValue_DUP(PyValue_FromObjectBorrow(value)));
}

static int
setitem_lock_held(PyDictObject *mp, PyObject *key, PyObject *value)
{
    return setitem_take2_lock_held(mp,
        PyValue_DUP(PyValue_FromObjectBorrow(key)),
        PyValue_DUP(PyValue_FromObjectBorrow(value)));
}


int
_PyDict_SetItem_KnownHash_LockHeld(PyDictObject *mp, PyObject *key,
                                  PyObject *value, Py_hash_t hash)
{
    return setitem_take2_lock_held_known_hash(mp,
        PyValue_DUP(PyValue_FromObjectBorrow(key)),
        PyValue_DUP(PyValue_FromObjectBorrow(value)), hash);
}

int
_PyDict_SetItem_KnownHash(PyObject *op, PyObject *key, PyObject *value,
                          Py_hash_t hash)
{
    if (!PyDict_Check(op)) {
        if (PyFrozenDict_Check(op)) {
            frozendict_does_not_support("assignment");
        }
        else {
            PyErr_BadInternalCall();
        }
        return -1;
    }
    return _PyDict_SetValue_KnownHash((PyDictObject *)op,
                                      PyValue_FromObjectBorrow(key),
                                      PyValue_FromObjectBorrow(value), hash);
}

static void
delete_index_from_values(PyDictValues *values, Py_ssize_t ix)
{
    uint8_t *array = get_insertion_order_array(values);
    int size = values->size;
    assert(size <= values->capacity);
    int i;
    for (i = 0; array[i] != ix; i++) {
        assert(i < size);
    }
    assert(i < size);
    size--;
    for (; i < size; i++) {
        FT_ATOMIC_STORE_UINT8_RELAXED(array[i], array[i+1]);
    }
    FT_ATOMIC_STORE_UINT8_RELEASE(values->size, size);
}

static void
delitem_common(PyDictObject *mp, Py_hash_t hash, Py_ssize_t ix,
               PyValueBorrow selected)
{
    assert(can_modify_dict(mp));
    PyValue old_key = PyValue_NULL;
    /* The entry's value owner moves out of the table and is closed below. It
       is still selected, the value that the caller looked up. */
    PyValue old_value;
    if (_PyDict_HasSplitTable(mp)) {
        old_value = mp->ma_values->values[ix];
        STORE_SPLIT_VALUE(mp, ix, PyValue_NULL);
#ifdef Py_SHAPES
        if (mp->ma_values->embedded) {
            PyDictValues *values = mp->ma_values;
            uint8_t new_size = values->size - 1;
            FT_ATOMIC_STORE_UINT8_RELEASE(values->size, new_size);
            if (new_size == 0) {
                values->order_shape = _Py_SHAPE_ROOT;
                values->order_has_holes = 0;
            }
            else {
                values->order_has_holes = 1;
            }
        }
        else {
            delete_index_from_values(mp->ma_values, ix);
        }
#else
        delete_index_from_values(mp->ma_values, ix);
#endif
    }
    else {
        Py_ssize_t hashpos = lookdict_index(mp->ma_keys, hash, ix);
        assert(hashpos >= 0);
        FT_ATOMIC_STORE_UINT32_RELAXED(mp->ma_keys->dk_version, 0);
        if (DK_IS_UNICODE(mp->ma_keys)) {
            PyDictUnicodeEntry *ep = &DK_UNICODE_ENTRIES(mp->ma_keys)[ix];
            old_key = dict_take_unicode_key(ep->me_key);
            old_value = ep->me_value;
            STORE_KEY(ep, NULL);
            STORE_VALUE(ep, PyValue_NULL);
        }
        else {
            PyDictKeyEntry *ep = &DK_ENTRIES(mp->ma_keys)[ix];
            old_key = ep->me_key;
            old_value = ep->me_value;
            STORE_KEY(ep, PyValue_NULL);
            STORE_VALUE(ep, PyValue_NULL);
            STORE_HASH(ep, 0);
        }
        dictkeys_set_index(mp->ma_keys, hashpos, DKIX_DUMMY);
    }
    assert(_PyValue_IsSameWord(old_value, selected));
    STORE_USED(mp, mp->ma_used - 1);
    /* Publish vacancy, order and count before either original owner dies. */
    PyValue_XCLOSE(old_key);
    PyValue_XCLOSE(old_value);
}

/* Borrow the stored key only until the next callback. */
static PyValueBorrow
dict_entry_key(PyDictObject *mp, Py_ssize_t ix)
{
    if (DK_IS_UNICODE(mp->ma_keys)) {
        return _PyValue_PointerBorrow(DK_UNICODE_ENTRIES(mp->ma_keys)[ix].me_key);
    }
    return PyValue_Borrow(DK_ENTRIES(mp->ma_keys)[ix].me_key);
}

/* Never dereference a saved table/value-array pointer after a callback. An
 * address may have been reused: read only the current allocation, with its
 * current kind/bounds, and compare independently pinned key/value identities.
 * Identical inline values reappearing at this current slot remain a valid
 * selection; no user equality call is needed just to validate that fact. */
static int
dict_selection_matches(PyDictObject *mp, PyDictKeysObject *saved_keys,
                       Py_ssize_t ix, Py_hash_t hash, PyValue key, PyValue value)
{
    PyDictKeysObject *keys = mp->ma_keys;
    if (keys != saved_keys || ix < 0 || ix >= keys->dk_nentries) {
        return 0;
    }
    PyValue current_value;
    if (mp->ma_values != NULL) {
        if (ix >= mp->ma_values->capacity) {
            return 0;
        }
        current_value = mp->ma_values->values[ix];
    }
    else if (DK_IS_UNICODE(keys)) {
        current_value = DK_UNICODE_ENTRIES(keys)[ix].me_value;
    }
    else {
        current_value = DK_ENTRIES(keys)[ix].me_value;
    }
    if (PyValue_IsNull(current_value) || !_PyValue_IsSameWord(current_value, value)) {
        return 0;
    }
    if (DK_IS_UNICODE(keys)) {
        /* A Unicode table holds its keys as objects, and a word rebuilt from
           one tags it if it is immortal now. The key may have become
           immortal (interned) since it was selected and retained, so compare
           the objects, not the words. If saved_keys was freed and reused as a
           Unicode table while key was an inline value, it cannot match. */
        if (!PyValue_IsObject(key) ||
            DK_UNICODE_ENTRIES(keys)[ix].me_key
                != PyValue_AsKnownObjectBorrow(key)) {
            return 0;
        }
    }
    else if (!_PyValue_IsSameWord(DK_ENTRIES(keys)[ix].me_key, key)) {
        return 0;
    }
    Py_hash_t current_hash = DK_IS_UNICODE(keys) ?
        unicode_get_hash(DK_UNICODE_ENTRIES(keys)[ix].me_key) :
        DK_ENTRIES(keys)[ix].me_hash;
    return current_hash == hash && lookdict_index(keys, hash, ix) >= 0;
}

static void
dict_value_keyerror(PyValueBorrow key)
{
    _PyErr_SetKeyErrorValue(key);
}

#define delvalue_knownhash_lock_held(V0, V1, V2) \
    (delvalue_knownhash_lock_held)(V0, PyValue_Borrow(V1), V2)
static int
(delvalue_knownhash_lock_held)(PyDictObject *mp, PyValueBorrow key, Py_hash_t hash)
{
    PyValueBorrow value = PyValue_Borrow(PyValue_NULL);
    Py_ssize_t ix = _Py_dict_lookup(mp, key, hash, &value);
    if (ix == DKIX_ERROR) {
        return -1;
    }
    if (PyValue_IsNull(value)) {
        dict_value_keyerror(key);
        return -1;
    }
    if (mp->_ma_watcher_tag & DICT_WATCHER_MASK) {
        PyDictKeysObject *keys = mp->ma_keys;
        PyValue selected = PyValue_DUP(value);
        PyValue selected_key = PyValue_DUP(dict_entry_key(mp, ix));
        _PyDict_NotifyEvent(PyDict_EVENT_DELETED, mp, key, PyValue_NULL);
        /* A dict watcher can run Python that mutates mp: only re-lookup if
         * the selected entry moved or changed, avoiding duplicate __eq__
         * calls on unchanged dicts. */
        int matches = dict_selection_matches(mp, keys, ix, hash,
                                             selected_key, selected);
        PyValue_XCLOSE(selected_key);
        PyValue_XCLOSE(selected);
        if (!matches) {
            ix = _Py_dict_lookup(mp, key, hash, &value);
            if (ix == DKIX_ERROR) {
                return -1;
            }
        }
    }
    if (!PyValue_IsNull(value)) {
        delitem_common(mp, hash, ix, value);
    }
    return 0;  /* A dict watcher may already have removed this key. */
}

int
(PyDict_DelValue)(PyObject *op, PyValueBorrow key)
{
    assert(PyValue_IsLanguageValue(key));
    if (!PyDict_Check(op)) {
        if (PyFrozenDict_Check(op)) {
            frozendict_does_not_support("deletion");
        }
        else {
            PyErr_BadInternalCall();
        }
        return -1;
    }
    return _PyDict_DelValue((PyDictObject *)op, key);
}

int
(_PyDict_DelValue)(PyDictObject *mp, PyValueBorrow key)
{
    assert(PyDict_Check(mp));
    assert(PyValue_IsLanguageValue(key));
    Py_hash_t hash = dict_fast_value_hash(key);
    if (hash != -1) {
        return delvalue_knownhash_lock_held(mp, key, hash);
    }
    if (PyValue_IsObject(key)) {
        dict_unhashable_type((PyObject *)mp, PyValue_AsKnownObjectBorrow(key));
    }
    return -1;
}


int
PyDict_DelItem(PyObject *op, PyObject *key)
{
    assert(key != NULL);
    return PyDict_DelValue(op, PyValue_FromObjectBorrow(key));
}

int
_PyDict_DelItem_KnownHash_LockHeld(PyObject *op, PyObject *key, Py_hash_t hash)
{
    if (!PyDict_Check(op)) {
        if (PyFrozenDict_Check(op)) {
            frozendict_does_not_support("deletion");
        }
        else {
            PyErr_BadInternalCall();
        }
        return -1;
    }
    return delvalue_knownhash_lock_held((PyDictObject *)op,
                                        PyValue_FromObjectBorrow(key), hash);
}

int
_PyDict_DelItem_KnownHash(PyObject *op, PyObject *key, Py_hash_t hash)
{
    int res;
    Py_BEGIN_CRITICAL_SECTION(op);
    res = _PyDict_DelItem_KnownHash_LockHeld(op, key, hash);
    Py_END_CRITICAL_SECTION();
    return res;
}

static int
delitemif_lock_held(PyObject *op, PyValueBorrow key,
                    int (*predicate)(PyObject *value, void *arg), void *arg)
{
    PyDictObject *mp = _PyAnyDict_CAST(op);
    PyValueBorrow query = key;
    PyValue selected = PyValue_NULL, selected_key = PyValue_NULL;
    PyObject *object = NULL;
    int status = -1;
    Py_hash_t hash = _PyValue_Hash(query);
    if (hash == -1) {
        goto done;
    }
    PyValueBorrow value = PyValue_Borrow(PyValue_NULL);
    Py_ssize_t ix = _Py_dict_lookup(mp, query, hash, &value);
    if (ix == DKIX_ERROR) {
        goto done;
    }
    if (PyValue_IsNull(value)) {
        status = 0;
        goto done;
    }
    selected = PyValue_DUP(value);
    selected_key = PyValue_DUP(dict_entry_key(mp, ix));
    PyDictKeysObject *keys = mp->ma_keys;
    object = _PyValue_AsObjectAt(selected, BOX_SITE_DICT);
    if (object == NULL) {
        goto done;
    }
    /* As upstream, the predicate must not reenter. */
    status = predicate(object, arg);
    Py_XDECREF(object);
    object = NULL;
    if (status < 0) {
        status = -1;
        goto done;
    }
    if (status == 0) {
        goto done;
    }
    status = 0;
    if (mp->_ma_watcher_tag & DICT_WATCHER_MASK) {
        _PyDict_NotifyEvent(PyDict_EVENT_DELETED, mp, query, PyValue_NULL);
        /* A dict watcher can run Python that mutates mp: if the selected
         * entry moved, look it up again. */
        if (!dict_selection_matches(mp, keys, ix, hash, selected_key, selected)) {
            ix = _Py_dict_lookup(mp, query, hash, &value);
            if (ix == DKIX_ERROR) {
                status = -1;
                goto done;
            }
            keys = mp->ma_keys;
        }
    }
    if (dict_selection_matches(mp, keys, ix, hash, selected_key, selected)) {
        PyValue_XCLOSE(selected_key);
        selected_key = PyValue_NULL;  /* Current table still owns the key. */
        delitem_common(mp, hash, ix, PyValue_Borrow(selected));
        status = 1;
    }
done:
    Py_XDECREF(object);
    PyValue_XCLOSE(selected);
    PyValue_XCLOSE(selected_key);
    return status;
}
/* This function promises that the predicate -> deletion sequence is atomic
 * (i.e. protected by the GIL or the per-dict mutex in free threaded builds),
 * assuming the predicate itself doesn't release the GIL (or cause re-entrancy
 * which would release the per-dict mutex)
 */
int
_PyDict_DelItemIfValue(PyObject *op, PyValueBorrow key,
                       int (*predicate)(PyObject *value, void *arg),
                       void *arg)
{
    assert(PyDict_Check(op));
    int res;
    Py_BEGIN_CRITICAL_SECTION(op);
    res = delitemif_lock_held(op, key, predicate, arg);
    Py_END_CRITICAL_SECTION();
    return res;
}

int
_PyDict_DelItemIf(PyObject *op, PyObject *key,
                  int (*predicate)(PyObject *value, void *arg),
                  void *arg)
{
    return _PyDict_DelItemIfValue(op, PyValue_FromObjectBorrow(key),
                                  predicate, arg);
}

int
_PyDict_ReplaceItemIf(PyObject *op, PyObject *key,
                      PyObject *expected, PyObject *replacement)
{
    assert(PyDict_Check(op));
    PyDictObject *mp = (PyDictObject *)op;
    PyValueBorrow query = PyValue_FromObjectBorrow(key);
    PyValueBorrow expected_value = PyValue_FromObjectBorrow(expected);
    PyValueBorrow new_value = PyValue_FromObjectBorrow(replacement);
    Py_hash_t hash = _PyValue_Hash(query);
    if (hash == -1) {
        return -1;
    }
    PyValueBorrow value = PyValue_Borrow(PyValue_NULL);
    Py_ssize_t ix = _Py_dict_lookup(mp, query, hash, &value);
    if (ix == DKIX_ERROR) {
        return -1;
    }
    if (PyValue_IsNull(value) || !PyValue_Is(value, expected_value)) {
        return 0;
    }
    if (!PyValue_Is(value, new_value) &&
        (mp->_ma_watcher_tag & DICT_WATCHER_MASK)) {
        PyDictKeysObject *keys = mp->ma_keys;
        PyValue selected = PyValue_DUP(value);
        PyValue selected_key = PyValue_DUP(dict_entry_key(mp, ix));
        _PyDict_NotifyEvent(PyDict_EVENT_MODIFIED, mp, query, new_value);
        /* Only re-lookup if the watcher mutated mp and invalidated the
         * selected entry, avoiding duplicate __eq__ calls. */
        int matches = dict_selection_matches(mp, keys, ix, hash,
                                             selected_key, selected);
        PyValue_XCLOSE(selected_key);
        PyValue_XCLOSE(selected);
        if (!matches) {
            ix = _Py_dict_lookup(mp, query, hash, &value);
            if (ix == DKIX_ERROR) {
                return -1;
            }
        }
    }
    if (PyValue_IsNull(value) || !PyValue_Is(value, expected_value)) {
        return 0;
    }
    replace_value(mp, query, ix, value, PyValue_DUP(new_value));
    return 1;
}

static void
clear_embedded_values_ex(PyDictValues *values, Py_ssize_t nentries, bool drain)
{
    PyValue refs[SHARED_KEYS_MAX_SIZE];
    assert(nentries <= SHARED_KEYS_MAX_SIZE);
    for (Py_ssize_t i = 0; i < nentries; i++) {
        refs[i] = values->values[i];
        FT_ATOMIC_STORE_PTR_RELEASE(values->values[i], PyValue_NULL);
    }
    FT_ATOMIC_STORE_UINT8_RELEASE(values->size, 0);
#ifdef Py_SHAPES
    values->order_shape = _Py_SHAPE_ROOT;
    values->order_has_holes = 0;
#endif
    for (Py_ssize_t i = 0; i < nentries; i++) {
        if (drain) {
            _PyValue_XCloseDraining(refs[i]);
        }
        else {
            PyValue_XCLOSE(refs[i]);
        }
    }
}

static void
clear_lock_held_ex(PyObject *op, bool drain)
{
    if (!PyDict_Check(op)) {
        return;
    }
    PyDictObject *mp = (PyDictObject *)op;
    assert(can_modify_dict(mp));

    PyDictKeysObject *oldkeys;
    PyDictValues *oldvalues;
    Py_ssize_t i, n;

    if (mp->ma_keys == Py_EMPTY_KEYS) {
        return;
    }
    /* Empty the dict... */
    _PyDict_NotifyEvent(PyDict_EVENT_CLEARED, mp, PyValue_NULL, PyValue_NULL);
    /* A dict watcher, and the unraisable hook that reports its error, can
     * run Python. Reacquire both storage pointers before inspecting or
     * detaching the current table. */
    oldkeys = mp->ma_keys;
    oldvalues = mp->ma_values;
    if (oldkeys == Py_EMPTY_KEYS) {
        return;
    }
    // We don't inc ref empty keys because they're immortal
    ensure_shared_on_resize(mp);
    STORE_USED(mp, 0);
    if (oldvalues == NULL) {
        set_keys(mp, Py_EMPTY_KEYS);
        assert(oldkeys->dk_refcnt == 1);
        dictkeys_decref_ex(oldkeys, IS_DICT_SHARED(mp), drain);
    }
    else if (oldvalues->embedded) {
        clear_embedded_values_ex(oldvalues, oldkeys->dk_nentries, drain);
    }
    else {
        set_values(mp, NULL);
        set_keys(mp, Py_EMPTY_KEYS);
        n = oldkeys->dk_nentries;
        for (i = 0; i < n; i++) {
            // a move: cleared below
            PyValue tmp = oldvalues->values[i];
            FT_ATOMIC_STORE_PTR_RELEASE(oldvalues->values[i], PyValue_NULL);
            if (drain) {
                _PyValue_XCloseDraining(tmp);
            }
            else {
                PyValue_XCLOSE(tmp);
            }
        }
        free_values(oldvalues, IS_DICT_SHARED(mp));
        dictkeys_decref_ex(oldkeys, IS_DICT_SHARED(mp), drain);
    }
    ASSERT_CONSISTENT(mp);
}

static void
clear_lock_held(PyObject *op)
{
    clear_lock_held_ex(op, false);
}

void
_PyDict_Clear_LockHeld(PyObject *op) {
    clear_lock_held(op);
}

void
PyDict_Clear(PyObject *op)
{
    Py_BEGIN_CRITICAL_SECTION(op);
    clear_lock_held(op);
    Py_END_CRITICAL_SECTION();
}

/* Find the entry at or after *ppos without changing ownership: on success
 * store the dict's own key, value and hash, advance *ppos past the entry and
 * return 1; return 0 at the end. The key of a split or unicode table is an
 * exact str, which has no inline form, so it is borrowed without the number
 * test of PyValue_FromObjectBorrow(). */
static inline Py_ALWAYS_INLINE int
dict_next_stored(PyDictObject *mp, Py_ssize_t *ppos, PyValueBorrow *pkey,
                 PyValueBorrow *pvalue, Py_hash_t *phash)
{
    Py_ssize_t i = *ppos;
    PyValueBorrow key, value;
    Py_hash_t hash;
    if (_PyDict_HasSplitTable(mp)) {
        assert(mp->ma_used <= SHARED_KEYS_MAX_SIZE);
        if (i < 0 || i >= mp->ma_used) {
            return 0;
        }
        int index = get_index_from_order(mp, i);
        value = PyValue_Borrow(mp->ma_values->values[index]);
        PyObject *key_object = LOAD_SHARED_KEY(
            DK_UNICODE_ENTRIES(mp->ma_keys)[index].me_key);
        key = _PyValue_PointerBorrow(key_object);
        hash = unicode_get_hash(key_object);
    }
    else {
        Py_ssize_t n = mp->ma_keys->dk_nentries;
        if (i < 0 || i >= n) {
            return 0;
        }
        if (DK_IS_UNICODE(mp->ma_keys)) {
            PyDictUnicodeEntry *entries = DK_UNICODE_ENTRIES(mp->ma_keys);
            while (i < n && PyValue_IsNull(entries[i].me_value)) {
                i++;
            }
            if (i >= n) {
                return 0;
            }
            key = _PyValue_PointerBorrow(entries[i].me_key);
            value = PyValue_Borrow(entries[i].me_value);
            hash = unicode_get_hash(entries[i].me_key);
        }
        else {
            PyDictKeyEntry *entries = DK_ENTRIES(mp->ma_keys);
            while (i < n && PyValue_IsNull(entries[i].me_value)) {
                i++;
            }
            if (i >= n) {
                return 0;
            }
            key = PyValue_Borrow(entries[i].me_key);
            value = PyValue_Borrow(entries[i].me_value);
            hash = entries[i].me_hash;
        }
    }
    assert(PyValue_IsLanguageValue(key));
    assert(PyValue_IsLanguageValue(value));
    _PyValue_RecheckHome(key);
    _PyValue_RecheckHome(value);
    *pkey = key;
    *pvalue = value;
    *phash = hash;
    *ppos = i + 1;
    return 1;
}

int
_PyDict_NextValue(PyDictObject *mp, Py_ssize_t *ppos, PyValue *pkey,
                  PyValue *pvalue, Py_hash_t *phash)
{
    assert(PyAnyDict_Check(mp));
    assert(pkey == NULL || pvalue == NULL || pkey != pvalue);
    if (pkey != NULL) {
        *pkey = PyValue_NULL;
    }
    if (pvalue != NULL) {
        *pvalue = PyValue_NULL;
    }

    PyValueBorrow key, value;
    Py_hash_t hash;
    if (!dict_next_stored(mp, ppos, &key, &value, &hash)) {
        return 0;
    }
    /* Capturing owners is pure: no table pointer crosses a callback. */
    if (pkey != NULL) {
        *pkey = PyValue_DUP(key);
    }
    if (pvalue != NULL) {
        *pvalue = PyValue_DUP(value);
    }
    if (phash != NULL) {
        *phash = hash;
    }
    return 1;
}

int
_PyDict_NextBorrowed(PyObject *op, Py_ssize_t *ppos, PyValueBorrow *pkey,
                     PyValueBorrow *pvalue)
{
    assert(PyAnyDict_Check(op));
    PyValueBorrow key, value;
    Py_hash_t hash;
    if (!dict_next_stored((PyDictObject *)op, ppos, &key, &value, &hash)) {
        return 0;
    }
    if (pkey != NULL) {
        *pkey = key;
    }
    if (pvalue != NULL) {
        *pvalue = value;
    }
    return 1;
}

/* A snapshot's value as a new reference to an object: the box argument is
   that of the entry that calls (THUNK, owned by its caller). */
static inline PyObject *
dict_exit_owned(PyValue value _PyBox_AT_PARAM)
{
    if (PyValue_IsNull(value)) {
        return NULL;
    }
    if (PyValue_IsInline(value)) {
        return _PyValue_AsObjectFor(value, at);
    }
    return PyValue_AsKnownObjectSteal(value);
}

/* The object form of _PyDict_NextValue(), the body of the two thunks
   below: owned object snapshots, boxed through the thunk exit. The box
   argument is that of the entry that calls (THUNK, owned by its caller). */
static int
dict_next_entry_ref(PyObject *op, Py_ssize_t *position,
                    PyObject **out_key, PyObject **out_value,
                    Py_hash_t *out_hash _PyBox_AT_PARAM)
{
    if (out_key != NULL) {
        *out_key = NULL;
    }
    if (out_value != NULL) {
        *out_value = NULL;
    }
    if (out_hash != NULL) {
        *out_hash = -1;
    }
    if (out_key != NULL && out_key == out_value) {
        PyErr_SetString(PyExc_ValueError, "owned dictionary outputs must be distinct");
        return -1;
    }
    if (!PyAnyDict_Check(op) || position == NULL) {
        PyErr_BadInternalCall();
        return -1;
    }
    PyValue key = PyValue_NULL, value = PyValue_NULL;
    Py_hash_t hash = -1;
    int status = _PyDict_NextValue((PyDictObject *)op, position,
                                   out_key != NULL ? &key : NULL,
                                   out_value != NULL ? &value : NULL, &hash);
    PyObject *key_object = NULL, *value_object = NULL;
    if (status > 0 && out_key != NULL) {
        key_object = dict_exit_owned(key _PyBox_AT_ARG(at));
        key = PyValue_NULL;
        if (key_object == NULL) {
            status = -1;
        }
    }
    if (status > 0 && out_value != NULL) {
        value_object = dict_exit_owned(value _PyBox_AT_ARG(at));
        value = PyValue_NULL;
        if (value_object == NULL) {
            status = -1;
        }
    }
    PyValue_XCLOSE(key);
    PyValue_XCLOSE(value);
    if (status < 0) {
        Py_XDECREF(key_object);
        Py_XDECREF(value_object);
        return -1;
    }
    if (out_key != NULL) {
        *out_key = key_object;
    }
    if (out_value != NULL) {
        *out_value = value_object;
    }
    if (status > 0 && out_hash != NULL) {
        *out_hash = hash;
    }
    return status;
}

int
_PyDict_NextEntryRefKnownHash(PyObject *op, Py_ssize_t *position,
                              PyObject **key, PyObject **value,
                              Py_hash_t *hash)
{
    return dict_next_entry_ref(
        op, position, key, value, hash
        _PyBox_AT_ARG(_PyValue_THUNK_AT(BOX_SITE_DICT)));
}

int
PyDict_NextEntryRef(PyObject *op, Py_ssize_t *position,
                    PyObject **key, PyObject **value)
{
    return dict_next_entry_ref(
        op, position, key, value, NULL
        _PyBox_AT_ARG(_PyValue_THUNK_AT(BOX_SITE_DICT)));
}

PyAPI_FUNC(int)
_PyDict_BorrowNext(PyObject *op, Py_ssize_t *ppos,
                   PyObject **pkey, PyObject **pvalue)
{
    if (!PyAnyDict_Check(op) || ppos == NULL) {
        return 0;
    }
    Py_ssize_t next_pos = *ppos;
    PyValueBorrow key, value;
    Py_hash_t hash;
    if (!dict_next_stored((PyDictObject *)op, &next_pos, &key, &value, &hash)) {
        return 0;
    }
    /* Stage both conversions before advancing *ppos or publishing outputs so
     * that scalar boxing / borrow-stack OOM never leaves a drifted cursor,
     * a partial output, or an orphaned temporary box on the borrow stack. */
    PyThreadState *tstate = _PyThreadState_GET();
    _PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
    PyObject *k = NULL;
    PyObject *v = NULL;
    if (pkey != NULL) {
        k = _PyValue_BorrowAsObject(key);
        if (k == NULL) {
            _PyBorrowScope_Exit(tstate, mark);
            return 0;
        }
    }
    if (pvalue != NULL) {
        v = _PyValue_BorrowAsObject(value);
        if (v == NULL) {
            _PyBorrowScope_Exit(tstate, mark);
            return 0;
        }
    }
    *ppos = next_pos;
    if (pkey != NULL) {
        *pkey = k;
    }
    if (pvalue != NULL) {
        *pvalue = v;
    }
    return 1;
}


/* Remove key from mp and give the removed value: as an owner in *value_out,
   or boxed in *object_out, boxed before the removal so that an allocation
   failure consumes no item. At most one of the outputs is non-NULL; each is
   set to NULL on a miss or an error. Return 1, 0 if absent, -1 on error. */
static int
dict_pop_knownhash(PyDictObject *mp, PyValueBorrow key, Py_hash_t hash,
                   PyValue *value_out, PyObject **object_out)
{
    assert(value_out == NULL || object_out == NULL);
    if (value_out != NULL) {
        *value_out = PyValue_NULL;
    }
    if (object_out != NULL) {
        *object_out = NULL;
    }
    assert(can_modify_dict(mp));
    PyValueBorrow query = key;
    PyValue selected = PyValue_NULL, selected_key = PyValue_NULL;
    PyObject *object = NULL;
    int notified = 0, status = -1;
    for (;;) {
        PyValueBorrow value = PyValue_Borrow(PyValue_NULL);
        Py_ssize_t ix = _Py_dict_lookup(mp, query, hash, &value);
        if (ix == DKIX_ERROR) {
            break;
        }
        if (PyValue_IsNull(value)) {
            status = 0;
            break;
        }
        selected = PyValue_DUP(value);
        selected_key = PyValue_DUP(dict_entry_key(mp, ix));
        PyDictKeysObject *keys = mp->ma_keys;
        if (object_out != NULL) {
            /* Box before removal: allocation failure consumes no item. */
            object = _PyValue_AsObjectAt(selected, BOX_SITE_DICT);
            if (object == NULL) {
                break;
            }
        }
        int matches = 1;
        if (!notified && (mp->_ma_watcher_tag & DICT_WATCHER_MASK)) {
            notified = 1;
            _PyDict_NotifyEvent(PyDict_EVENT_DELETED, mp, query, PyValue_NULL);
            /* A dict watcher can run Python that mutates mp: delete the
             * selected entry only if it is still in place, else look again. */
            matches = dict_selection_matches(mp, keys, ix, hash,
                                              selected_key, selected);
        }
        if (matches) {
            /* Drop only the extra pin while the current table still owns the
             * key, retaining original key-before-value finalizer ordering. */
            PyValue_XCLOSE(selected_key);
            selected_key = PyValue_NULL;
            delitem_common(mp, hash, ix, PyValue_Borrow(selected));
            status = 1;
            break;
        }
        _PyObject_XDecRefDraining(object);
        object = NULL;
        _PyValue_XCloseDraining(selected);
        selected = PyValue_NULL;
        _PyValue_XCloseDraining(selected_key);
        selected_key = PyValue_NULL;
    }
    if (status == 1 && value_out != NULL) {
        *value_out = selected;
        selected = PyValue_NULL;
    }
    PyValue_XCLOSE(selected);
    PyValue_XCLOSE(selected_key);
    if (status == 1 && object_out != NULL) {

        *object_out = object;
        object = NULL;
    }
    Py_XDECREF(object);
    return status;
}

/* Internal version of dict.pop(). */
int
_PyDict_Pop_KnownHash(PyDictObject *mp, PyObject *key, Py_hash_t hash,
                      PyObject **result)
{
    return dict_pop_knownhash(mp, PyValue_FromObjectBorrow(key), hash,
                              NULL, result);
}

int
(_PyDict_PopValue_KnownHash)(PyDictObject *mp, PyValueBorrow key,
                             Py_hash_t hash, PyValue *result)
{
    return dict_pop_knownhash(mp, key, hash, result, NULL);
}

int
_PyDict_PopByValueIdentity_KnownHash_LockHeld(PyDictObject *mp,
                                              Py_hash_t hash,
                                              PyObject *expected_value,
                                              PyValue *key_out,
                                              PyObject **value_out)
{
    assert(PyDict_CheckExact(mp));
    assert(!_PyDict_HasSplitTable(mp));
    assert(can_modify_dict(mp));
    if (key_out != NULL) {
        *key_out = PyValue_NULL;
    }
    if (value_out != NULL) {
        *value_out = NULL;
    }
    if (mp->ma_used == 0) {
        return 0;
    }
    PyDictKeysObject *dk = mp->ma_keys;
    size_t mask = DK_MASK(dk);
    size_t perturb = (size_t)hash;
    size_t i = dict_initial_index(dk, hash, mask);
    PyValueBorrow expected = PyValue_FromObjectBorrow(expected_value);
    for (;;) {
        Py_ssize_t ix = dictkeys_get_index(dk, i);
        if (ix == DKIX_EMPTY) {
            return 0;
        }
        if (ix >= 0) {
            PyValue old_key = PyValue_NULL;
            PyValue old_val = PyValue_NULL;
            int matched = 0;
            if (DK_IS_UNICODE(dk)) {
                PyDictUnicodeEntry *ep = &DK_UNICODE_ENTRIES(dk)[ix];
                if (_PyValue_IsSameWord(ep->me_value, expected) &&
                    unicode_get_hash(ep->me_key) == hash)
                {
                    old_key = dict_take_unicode_key(ep->me_key);
                    old_val = ep->me_value;
                    FT_ATOMIC_STORE_UINT32_RELAXED(dk->dk_version, 0);
                    STORE_KEY(ep, NULL);
                    STORE_VALUE(ep, PyValue_NULL);
                    matched = 1;
                }
            }
            else {
                PyDictKeyEntry *ep = &DK_ENTRIES(dk)[ix];
                if (ep->me_hash == hash &&
                    _PyValue_IsSameWord(ep->me_value, expected))
                {
                    old_key = ep->me_key;
                    old_val = ep->me_value;
                    FT_ATOMIC_STORE_UINT32_RELAXED(dk->dk_version, 0);
                    STORE_KEY(ep, PyValue_NULL);
                    STORE_VALUE(ep, PyValue_NULL);
                    STORE_HASH(ep, 0);
                    matched = 1;
                }
            }
            if (matched) {
                dictkeys_set_index(dk, i, DKIX_DUMMY);
                STORE_USED(mp, mp->ma_used - 1);
                if (mp->_ma_watcher_tag & DICT_WATCHER_MASK) {
                    _PyDict_NotifyEvent(PyDict_EVENT_DELETED, mp,
                                        PyValue_Borrow(old_key),
                                        PyValue_NULL);
                }
                if (key_out != NULL) {
                    *key_out = old_key;
                }
                else {
                    PyValue_XCLOSE(old_key);
                }
                if (value_out != NULL) {
                    *value_out = PyValue_AsKnownObjectSteal(old_val);
                }
                else {
                    PyValue_XCLOSE(old_val);
                }
                return 1;
            }
        }
        perturb >>= PERTURB_SHIFT;
        i = mask & (i * 5 + perturb + 1);
    }
}

static int
pop_lock_held(PyDictObject *dict, PyValueBorrow key, PyValue *value_out,
              PyObject **object_out)
{
    assert(PyDict_Check(dict));
    if (value_out != NULL) {
        *value_out = PyValue_NULL;
    }
    if (object_out != NULL) {
        *object_out = NULL;
    }
    assert(can_modify_dict(dict));

    if (dict->ma_used == 0) {
        return 0;
    }

    Py_hash_t hash = dict_fast_value_hash(key);
    if (hash == -1) {
        if (PyValue_IsObject(key)) {
            dict_unhashable_type((PyObject *)dict, PyValue_AsKnownObjectBorrow(key));
        }
        return -1;
    }
    return dict_pop_knownhash(dict, key, hash, value_out, object_out);
}

/* The public pop entries accept any object: a frozendict raises TypeError and
 * anything else is a bad internal call. Both clear the outputs first. */
static int
pop_check_dict(PyObject *op, PyValue *value_out, PyObject **object_out)
{
    if (PyDict_Check(op)) {
        return 0;
    }
    if (value_out != NULL) {
        *value_out = PyValue_NULL;
    }
    if (object_out != NULL) {
        *object_out = NULL;
    }
    if (PyFrozenDict_Check(op)) {
        frozendict_does_not_support("deletion");
    }
    else {
        PyErr_BadInternalCall();
    }
    return -1;
}

int
(_PyDict_PopValue)(PyDictObject *mp, PyValueBorrow key, PyValue *result)
{
    assert(PyValue_IsLanguageValue(key));
    int err;
    Py_BEGIN_CRITICAL_SECTION(mp);
    err = pop_lock_held(mp, key, result, NULL);
    Py_END_CRITICAL_SECTION();
    return err;
}

int
(PyDict_PopValue)(PyObject *op, PyValueBorrow key, PyValue *result)
{
    assert(PyValue_IsLanguageValue(key));
    if (pop_check_dict(op, result, NULL) < 0) {
        return -1;
    }
    return _PyDict_PopValue((PyDictObject *)op, key, result);
}

int
PyDict_Pop(PyObject *op, PyObject *key, PyObject **result)
{
    if (pop_check_dict(op, NULL, result) < 0) {
        return -1;
    }
    int err;
    Py_BEGIN_CRITICAL_SECTION(op);
    err = pop_lock_held((PyDictObject *)op, PyValue_FromObjectBorrow(key), NULL, result);
    Py_END_CRITICAL_SECTION();

    return err;
}


int
PyDict_PopValueString(PyObject *op, const char *key, PyValue *result)
{
    PyObject *key_obj = PyUnicode_FromString(key);
    if (key_obj == NULL) {
        if (result != NULL) {
            *result = PyValue_NULL;
        }
        return -1;
    }

    int res = PyDict_PopValue(op, _PyValue_FromObjectKnown(key_obj), result);
    Py_DECREF(key_obj);
    return res;
}

int
PyDict_PopString(PyObject *op, const char *key, PyObject **result)
{
    PyObject *key_obj = PyUnicode_FromString(key);
    if (key_obj == NULL) {
        if (result != NULL) {
            *result = NULL;
        }
        return -1;
    }

    int res;
    if (pop_check_dict(op, NULL, result) < 0) {
        Py_DECREF(key_obj);
        return -1;
    }
    Py_BEGIN_CRITICAL_SECTION(op);
    res = pop_lock_held((PyDictObject *)op, _PyValue_FromObjectKnown(key_obj),
                        NULL, result);
    Py_END_CRITICAL_SECTION();
    Py_DECREF(key_obj);
    return res;
}


static PyObject *
dict_pop_default(PyObject *dict, PyObject *key, PyObject *default_value)
{
    PyObject *result;
    int status;
    if (pop_check_dict(dict, NULL, &result) < 0) {
        return NULL;
    }
    Py_BEGIN_CRITICAL_SECTION(dict);
    status = pop_lock_held((PyDictObject *)dict, PyValue_FromObjectBorrow(key),
                           NULL, &result);
    Py_END_CRITICAL_SECTION();
    if (status == 0) {
        if (default_value != NULL) {
            return Py_NewRef(default_value);
        }
        _PyErr_SetKeyError(key);
        return NULL;
    }
    return result;
}

PyObject *
_PyDict_Pop(PyObject *dict, PyObject *key, PyObject *default_value)
{
    return dict_pop_default(dict, key, default_value);
}

static int
dict_clone_keys_fromkeys_lock_held(PyDictObject *mp, PyDictObject *src,
                                   PyValueBorrow value)
{
    assert(mp->ma_keys == Py_EMPTY_KEYS && mp->ma_used == 0 && mp->ma_values == NULL);
    assert((mp->_ma_watcher_tag & DICT_WATCHER_MASK) == 0);
    bool need_track = false;
    PyDictKeysObject *keys = clone_combined_dict_keys_with_value(src, value, &need_track);
    if (keys == NULL) {
        return -1;
    }
    set_keys(mp, keys);
    STORE_USED(mp, src->ma_used);
#ifdef _Py_NO_GC_HEAD
    if (need_track && PyDict_CheckExact(mp) && !_PyObject_GC_IS_TRACKED(mp)) {
        _PyObject_GC_TrackAndCount((PyObject *)mp);
    }
#endif
    ASSERT_CONSISTENT(mp);
    return 0;
}

static PyDictObject *
dict_dict_fromkeys(PyDictObject *mp, PyObject *iterable, PyObject *value)
{
    PyDictObject *src = (PyDictObject *)iterable;
    PyValueBorrow default_value = PyValue_FromObjectBorrow(value);
    if (mp->ma_keys == Py_EMPTY_KEYS && mp->ma_used == 0 && mp->ma_values == NULL) {
        if (src->ma_used == 0) {
            return mp;
        }
        if ((mp->_ma_watcher_tag & DICT_WATCHER_MASK) == 0 &&
            src->ma_values == NULL &&
            src->ma_keys != Py_EMPTY_KEYS &&
            src->ma_keys->dk_refcnt == 1 &&
            src->ma_used >= (src->ma_keys->dk_nentries * 2) / 3)
        {
            if (dict_clone_keys_fromkeys_lock_held(mp, src, default_value) < 0) {
                goto error;
            }
            return mp;
        }
    }
    uint8_t size = Py_MAX(estimate_log2_keysize(PyDict_GET_SIZE(iterable)),
                         DK_LOG_SIZE(mp->ma_keys));
    int unicode = DK_IS_UNICODE(src->ma_keys);
    if (dictresize(mp, size, unicode) < 0) {
        goto error;
    }
    Py_ssize_t pos = 0;
    PyValue key;
    Py_hash_t hash;
    int found;
    while ((found = _PyDict_NextValue(src, &pos, &key, NULL, &hash)) > 0) {
        if (insertdict(mp, key, hash, PyValue_DUP(default_value)) < 0) {
            goto error;
        }
    }
    if (found < 0) {
        goto error;
    }
    return mp;
error:
    Py_XDECREF((PyObject *)mp);
    return NULL;
}

static PyDictObject *
dict_set_fromkeys(PyDictObject *mp, PyObject *iterable, PyObject *value)
{
    PyValueBorrow default_value = PyValue_FromObjectBorrow(value);
    uint8_t size = Py_MAX(estimate_log2_keysize(PySet_GET_SIZE(iterable)),
                         DK_LOG_SIZE(mp->ma_keys));
    if (dictresize(mp, size, 0) < 0) {
        goto error;
    }
    Py_ssize_t pos = 0;
    PyValue key;
    Py_hash_t hash;
    int found;
    while ((found = _PySet_NextValue((PySetObject *)iterable, &pos, &key, &hash)) > 0) {
        if (insertdict(mp, key, hash, PyValue_DUP(default_value)) < 0) {
            goto error;
        }
    }
    if (found < 0) {
        goto error;
    }
    return mp;
error:
    Py_XDECREF((PyObject *)mp);
    return NULL;
}

/* Side-effect-free presize hint for _PyDict_FromKeys: only inspect exact
 * built-in containers whose size is a direct C field read, matching upstream
 * dict.fromkeys() which never invokes user __len__ or __length_hint__.
 * Cap byte/ASCII/Latin-1 inputs at their maximum distinct key count and skip
 * presizing when a quick sample of a list/tuple detects repeated keys. */
static Py_ssize_t
fromkeys_exact_size_hint(PyObject *iterable)
{
    if (PyList_CheckExact(iterable)) {
        Py_ssize_t n = PyList_GET_SIZE(iterable);
#ifndef Py_GIL_DISABLED
        if (n > USABLE_FRACTION(PyDict_MINSIZE)) {
            PyValueBorrow first = PyList_GET_VALUE(iterable, 0);
            if (PyValue_Is(first, PyList_GET_VALUE(iterable, 1)) &&
                PyValue_Is(first, PyList_GET_VALUE(iterable, n - 1)))
            {
                return 0;
            }
        }
#endif
        return n;
    }
    if (PyTuple_CheckExact(iterable)) {
        Py_ssize_t n = PyTuple_GET_SIZE(iterable);
        if (n > USABLE_FRACTION(PyDict_MINSIZE)) {
            PyValueBorrow first = PyTuple_GET_VALUE(iterable, 0);
            if (PyValue_Is(first, PyTuple_GET_VALUE(iterable, 1)) &&
                PyValue_Is(first, PyTuple_GET_VALUE(iterable, n - 1)))
            {
                return 0;
            }
        }
        return n;
    }
    if (PyAnySet_CheckExact(iterable)) {
        return PySet_GET_SIZE(iterable);
    }
    if (PyAnyDict_CheckExact(iterable)) {
        return PyDict_GET_SIZE(iterable);
    }
    if (PyUnicode_CheckExact(iterable)) {
        Py_ssize_t n = PyUnicode_GET_LENGTH(iterable);
        if (PyUnicode_IS_ASCII(iterable)) {
            return Py_MIN(n, 128);
        }
        if (PyUnicode_KIND(iterable) == PyUnicode_1BYTE_KIND) {
            return Py_MIN(n, 256);
        }
        return n;
    }
    if (PyBytes_CheckExact(iterable)) {
        return Py_MIN(PyBytes_GET_SIZE(iterable), 256);
    }
    if (PyByteArray_CheckExact(iterable)) {
        return Py_MIN(PyByteArray_GET_SIZE(iterable), 256);
    }
    return 0;
}

static void
fromkeys_shrink_if_sparse_lock_held(PyDictObject *mp)
{
    if (mp->ma_values != NULL ||
        mp->ma_keys == Py_EMPTY_KEYS ||
        mp->ma_keys->dk_refcnt != 1)
    {
        return;
    }
    uint8_t needed = mp->ma_used == 0
        ? PyDict_LOG_MINSIZE
        : estimate_log2_keysize(mp->ma_used);
    if (DK_LOG_SIZE(mp->ma_keys) > needed) {
        if (dictresize(mp, needed, DK_IS_UNICODE(mp->ma_keys)) < 0) {
            /* Shrinking is purely an optimization; preserve the valid dict
             * on memory exhaustion. */
            PyErr_Clear();
        }
    }
}

/* Internal version of dict.from_keys().  It is subclass-friendly. */
PyObject *
_PyDict_FromKeys(PyObject *cls, PyObject *iterable, PyObject *value)
{
    PyObject *it = NULL;       /* iter(iterable) */
    PyObject *d;
    int need_copy = 0;

    if (cls == (PyObject *)&PyDict_Type) {
        d = PyDict_New();
    }
    else if (cls == (PyObject*)&PyFrozenDict_Type) {
        // gh-151722: Create a frozendict which is not tracked by the GC.
        d = frozendict_new_untracked(&PyFrozenDict_Type);
    }
    else {
        // Dict subclass, or frozendict subclass which overrides
        // the constructor.
        d = _PyObject_CallNoArgs(cls);
    }
    if (d == NULL) {
        return NULL;
    }

    // gh-151722: If cls constructor returns a frozendict which is tracked by
    // the GC, create a frozendict copy which is not tracked by the GC.
    //
    // At the function exit, return cls(fd) where fd is a frozendict.
    //
    // Untracking the frozendict requires tracking again the frozendict on
    // error which is more complicated. It's easier to work on a copy.
    if (PyFrozenDict_Check(d) && _PyObject_GC_IS_TRACKED(d)) {
        need_copy = 1;

        PyObject *copy = frozendict_new_untracked(&PyFrozenDict_Type);
        if (copy == NULL) {
            goto Fail;
        }
        if (dict_merge(copy, d, 1, NULL) < 0) {
            Py_DECREF(copy);
            goto Fail;
        }
        Py_SETREF(d, copy);
    }
    if (PyFrozenDict_Check(d)) {
        assert(can_modify_dict((PyDictObject*)d));
    }

    if (PyDict_CheckExact(d)) {
        if (PyDict_CheckExact(iterable)) {
            PyDictObject *mp = (PyDictObject *)d;

            Py_BEGIN_CRITICAL_SECTION2(d, iterable);
            d = (PyObject *)dict_dict_fromkeys(mp, iterable, value);
            Py_END_CRITICAL_SECTION2();
            goto Done;
        }
        else if (PyFrozenDict_CheckExact(iterable)) {
            PyDictObject *mp = (PyDictObject *)d;

            Py_BEGIN_CRITICAL_SECTION(d);
            d = (PyObject *)dict_dict_fromkeys(mp, iterable, value);
            Py_END_CRITICAL_SECTION();
            goto Done;
        }
        else if (PyAnySet_CheckExact(iterable)) {
            PyDictObject *mp = (PyDictObject *)d;

            Py_BEGIN_CRITICAL_SECTION2(d, iterable);
            d = (PyObject *)dict_set_fromkeys(mp, iterable, value);
            Py_END_CRITICAL_SECTION2();
            goto Done;
        }
    }
    else if (PyFrozenDict_CheckExact(d)) {
        if (PyDict_CheckExact(iterable)) {
            PyDictObject *mp = (PyDictObject *)d;

            Py_BEGIN_CRITICAL_SECTION(iterable);
            d = (PyObject *)dict_dict_fromkeys(mp, iterable, value);
            Py_END_CRITICAL_SECTION();
            goto Done;
        }
        else if (PyFrozenDict_CheckExact(iterable)) {
            PyDictObject *mp = (PyDictObject *)d;
            d = (PyObject *)dict_dict_fromkeys(mp, iterable, value);
            goto Done;
        }
        else if (PyAnySet_CheckExact(iterable)) {
            PyDictObject *mp = (PyDictObject *)d;

            Py_BEGIN_CRITICAL_SECTION(iterable);
            d = (PyObject *)dict_set_fromkeys(mp, iterable, value);
            Py_END_CRITICAL_SECTION();
            goto Done;
        }
    }

    it = _PyValue_GetIter(PyValue_FromObjectBorrow(iterable));
    if (it == NULL){
        goto Fail;
    }

    PyValueBorrow val = PyValue_FromObjectBorrow(value);

    if (Py_IS_TYPE(it, &PyDictIterKey_Type) &&
        (PyDict_CheckExact(d) || PyFrozenDict_CheckExact(d)))
    {
        PyDictObject *mp = (PyDictObject *)d;
        _PyDictIterObject *di = (_PyDictIterObject *)it;
        PyDictObject *src = di->di_dict;
        if (src != NULL &&
            mp->ma_keys == Py_EMPTY_KEYS &&
            mp->ma_used == 0 &&
            mp->ma_values == NULL &&
            (mp->_ma_watcher_tag & DICT_WATCHER_MASK) == 0)
        {
            Py_INCREF(src);
            int cloned = 0;
            PyDictObject *exhaust_src = NULL;
            Py_BEGIN_CRITICAL_SECTION2(d, src);
            if (di->di_dict == src &&
                di->di_pos == 0 &&
                di->di_used == src->ma_used &&
                di->len == src->ma_used &&
                (mp->_ma_watcher_tag & DICT_WATCHER_MASK) == 0 &&
                src->ma_used > 0 &&
                src->ma_values == NULL &&
                src->ma_keys != Py_EMPTY_KEYS &&
                src->ma_keys->dk_refcnt == 1 &&
                src->ma_used >= (src->ma_keys->dk_nentries * 2) / 3)
            {
                if (dict_clone_keys_fromkeys_lock_held(mp, src, val) < 0) {
                    cloned = -1;
                }
                else {
                    di->di_pos = src->ma_keys->dk_nentries;
                    di->len = 0;
                    exhaust_src = di->di_dict;
                    di->di_dict = NULL;
                    cloned = 1;
                }
            }
            Py_END_CRITICAL_SECTION2();
            Py_XDECREF(exhaust_src);
            Py_DECREF(src);
            if (cloned < 0) {
                goto Fail;
            }
            if (cloned > 0) {
                Py_DECREF(it);
                goto Done;
            }
        }
    }

    if (PyDict_CheckExact(d)) {
        PyDictObject *mp = (PyDictObject *)d;
        Py_ssize_t hint = 0;
        if (mp->ma_keys == Py_EMPTY_KEYS && mp->ma_used == 0 && mp->ma_values == NULL) {
            hint = fromkeys_exact_size_hint(iterable);
        }

        _PyStatusValue first = _PyValue_IterNext(it);
        if (first.status == PYGEN_ERROR) {
            goto Fail;
        }
        if (first.status == PYGEN_NEXT) {
            bool did_presize = false;
            if (hint > USABLE_FRACTION(PyDict_MINSIZE) &&
                mp->ma_keys == Py_EMPTY_KEYS && mp->ma_used == 0 && mp->ma_values == NULL)
            {
                const uint8_t log2_max_presize = 17;
                const Py_ssize_t max_presize = USABLE_FRACTION(((Py_ssize_t)1) << log2_max_presize);
                uint8_t log2_size = (hint > max_presize)
                    ? log2_max_presize
                    : estimate_log2_keysize(hint);
                bool presize_unicode = value_is_exact_unicode(first.value);
                PyDictKeysObject *new_keys = new_keys_object(log2_size, presize_unicode);
                if (new_keys == NULL) {
                    _PyValue_XCloseDraining(first.value);
                    goto Fail;
                }
                Py_BEGIN_CRITICAL_SECTION(d);
                if (mp->ma_keys == Py_EMPTY_KEYS && mp->ma_used == 0 && mp->ma_values == NULL) {
                    set_keys(mp, new_keys);
                    new_keys = NULL;
                    did_presize = true;
                }
                Py_END_CRITICAL_SECTION();
                if (new_keys != NULL) {
                    dictkeys_decref(new_keys, false);
                }
            }

            int status = 0;
            PyThreadState *tstate = _PyThreadState_GET();
            Py_BEGIN_CRITICAL_SECTION(d);
            status = setitem_take2_lock_held(mp, first.value, PyValue_DUP(val));
            _PyFinalizerQueue_DrainPending(tstate);
            while (status == 0) {
                _PyStatusValue step = _PyValue_IterNext(it);
                if (step.status != PYGEN_NEXT) {
                    status = step.status == PYGEN_ERROR ? -1 : 0;
                    break;
                }
                status = setitem_take2_lock_held(mp, step.value, PyValue_DUP(val));
                _PyFinalizerQueue_DrainPending(tstate);
            }
            if (status == 0 && did_presize) {
                fromkeys_shrink_if_sparse_lock_held(mp);
            }
            Py_END_CRITICAL_SECTION();

            if (status < 0) {
                goto Fail;
            }
        }
    }
    else if (PyFrozenDict_Check(d)) {
        PyDictObject *mp = (PyDictObject *)d;
        Py_ssize_t hint = 0;
        bool can_presize = (PyFrozenDict_CheckExact(d) &&
                            mp->ma_keys == Py_EMPTY_KEYS &&
                            mp->ma_used == 0 && mp->ma_values == NULL);
        if (can_presize) {
            hint = fromkeys_exact_size_hint(iterable);
        }

        _PyStatusValue first = _PyValue_IterNext(it);
        if (first.status == PYGEN_ERROR) {
            goto Fail;
        }
        if (first.status == PYGEN_NEXT) {
            bool did_presize = false;
            if (can_presize && hint > USABLE_FRACTION(PyDict_MINSIZE) &&
                mp->ma_keys == Py_EMPTY_KEYS && mp->ma_used == 0 && mp->ma_values == NULL)
            {
                const uint8_t log2_max_presize = 17;
                const Py_ssize_t max_presize = USABLE_FRACTION(((Py_ssize_t)1) << log2_max_presize);
                uint8_t log2_size = (hint > max_presize)
                    ? log2_max_presize
                    : estimate_log2_keysize(hint);
                bool presize_unicode = value_is_exact_unicode(first.value);
                PyDictKeysObject *new_keys = new_keys_object(log2_size, presize_unicode);
                if (new_keys == NULL) {
                    _PyValue_XCloseDraining(first.value);
                    goto Fail;
                }
                set_keys(mp, new_keys);
                did_presize = true;
            }
            PyThreadState *tstate = _PyThreadState_GET();
            int status = _PyDict_SetValue_Take2(mp, first.value, PyValue_DUP(val));
            _PyFinalizerQueue_DrainPending(tstate);
            if (status < 0) {
                goto Fail;
            }
            while (1) {
                _PyStatusValue step = _PyValue_IterNext(it);
                if (step.status == PYGEN_ERROR) {
                    goto Fail;
                }
                if (step.status == PYGEN_RETURN) {
                    break;
                }
                status = _PyDict_SetValue_Take2(mp, step.value, PyValue_DUP(val));
                _PyFinalizerQueue_DrainPending(tstate);
                if (status < 0) {
                    goto Fail;
                }
            }
            if (did_presize) {
                fromkeys_shrink_if_sparse_lock_held(mp);
            }
        }
    }
    else {
        while (1) {
            _PyStatusValue step = _PyValue_IterNext(it);
            if (step.status == PYGEN_ERROR) {
                goto Fail;
            }
            if (step.status == PYGEN_RETURN) {
                break;
            }
            int status = _PyValue_SetItem(PyValue_FromObjectBorrow(d), step.value, val);
            _PyValue_XCloseDraining(step.value);
            if (status < 0) {
                goto Fail;
            }
        }
    }

    assert(!PyErr_Occurred());
    _PyObject_DecRefDraining(it);
    goto Done;

Fail:
    assert(PyErr_Occurred());
    _PyObject_XDecRefDraining(it);
    _PyObject_DecRefDraining(d);
    return NULL;

Done:
    if (d == NULL) {
        return NULL;
    }

    if (need_copy) {
        PyObject *copy = _PyObject_CallOneArg(cls, d);
        Py_SETREF(d, copy);
    }
#ifdef _Py_NO_GC_HEAD
    else if (!PyDict_CheckExact(d) && !_PyObject_GC_IS_TRACKED(d)) {
        _PyObject_GC_TRACK(d);
    }
#else
    else if (!_PyObject_GC_IS_TRACKED(d)) {
        _PyObject_GC_TRACK(d);
    }
#endif
    return d;
}

/* Methods */

static void
dict_dealloc(PyObject *self)
{
    PyDictObject *mp = (PyDictObject *)self;
    uint64_t watcher_tag = FT_ATOMIC_LOAD_UINT64_ACQUIRE(mp->_ma_watcher_tag);
    if (Py_UNLIKELY(watcher_tag & (DICT_WATCHER_MASK | DICT_DEALLOC_HOOK_BIT |
                                   DICT_PRELOWER_TRACKED_BIT)))
    {
        if (watcher_tag & DICT_WATCHER_MASK) {
            _PyObject_ResurrectStart(self);
            _PyDict_NotifyEvent(PyDict_EVENT_DEALLOCATED, mp, PyValue_NULL, PyValue_NULL);
            if (_PyObject_ResurrectEnd(self)) {
                return;
            }
        }
        if (FT_ATOMIC_LOAD_UINT64_ACQUIRE(mp->_ma_watcher_tag) &
            DICT_PRELOWER_TRACKED_BIT)
        {
            _PyDict_InvalidatePrelowerTracked(mp);
        }
        if (FT_ATOMIC_LOAD_UINT64_ACQUIRE(mp->_ma_watcher_tag) &
            DICT_DEALLOC_HOOK_BIT)
        {
            PyInterpreterState *interp = _PyInterpreterState_GET();
            _PyDict_DeallocHook hook = FT_ATOMIC_LOAD_PTR_ACQUIRE(
                interp->dict_state.dealloc_hook);
            if (hook != NULL) {
                hook(self);
            }
        }
    }
    PyDictValues *values = mp->ma_values;
    PyDictKeysObject *keys = mp->ma_keys;
    Py_ssize_t i, n;

    /* bpo-31095: UnTrack is needed before calling any callbacks */
    _PyObject_GC_UnTrackIfTracked(mp);
    mp->ma_values = NULL;
    mp->ma_keys = Py_EMPTY_KEYS;
    mp->ma_used = 0;
    if (values != NULL) {
        if (values->embedded == 0) {
            for (i = 0, n = values->capacity; i < n; i++) {
                // a move: cleared below
                PyValue value = values->values[i];
                values->values[i] = PyValue_NULL;
                PyValue_XCLOSE(value);
            }
            free_values(values, false);
        }
        dictkeys_decref(keys, false);
    }
    else if (keys != NULL) {
        assert(keys->dk_refcnt == 1 || keys == Py_EMPTY_KEYS);
        dictkeys_decref(keys, false);
    }
    if (Py_IS_TYPE(mp, &PyDict_Type)) {
        _Py_FREELIST_FREE_UNCOUNTED_GC(dicts, mp, Py_TYPE(mp)->tp_free);
    }
    else {
        Py_TYPE(mp)->tp_free((PyObject *)mp);
    }
}


static PyObject *
anydict_repr_impl(PyObject *self)
{
    int entered = Py_ReprEnter(self);
    if (entered != 0) {
        return entered > 0 ? PyUnicode_FromString("{...}") : NULL;
    }
    PyDictObject *mp = (PyDictObject *)self;
    PyUnicodeWriter *writer = PyUnicodeWriter_Create(
        1 + 4 + 6 * (mp->ma_used > 0 ? mp->ma_used - 1 : 0) + 1);
    PyValue key = PyValue_NULL, value = PyValue_NULL;
    PyObject *key_object = NULL, *value_object = NULL;
    if (writer == NULL || PyUnicodeWriter_WriteChar(writer, '{') < 0) {
        goto error;
    }
    Py_ssize_t pos = 0;
    int first = 1, found;
    while ((found = _PyDict_NextValue((PyDictObject *)self, &pos, &key, &value, NULL)) > 0) {
        key_object = _PyValue_AsObjectAt(key, BOX_SITE_REPR);
        if (key_object == NULL) {
            goto error;
        }
        value_object = _PyValue_AsObjectAt(value, BOX_SITE_REPR);
        if (value_object == NULL) {
            goto error;
        }
        if ((!first && PyUnicodeWriter_WriteASCII(writer, ", ", 2) < 0) ||
            PyUnicodeWriter_WriteRepr(writer, key_object) < 0 ||
            PyUnicodeWriter_WriteASCII(writer, ": ", 2) < 0 ||
            PyUnicodeWriter_WriteRepr(writer, value_object) < 0)
        {
            goto error;
        }
        first = 0;
        Py_XDECREF(key_object);
        key_object = NULL;
        Py_XDECREF(value_object);
        value_object = NULL;
        PyValue_XCLOSE(key);
        key = PyValue_NULL;
        PyValue_XCLOSE(value);
        value = PyValue_NULL;
    }
    if (found < 0 || PyUnicodeWriter_WriteChar(writer, '}') < 0) {
        goto error;
    }
    Py_ReprLeave(self);
    PyObject *result = PyUnicodeWriter_Finish(writer);
    return result;
error:
    Py_ReprLeave(self);
    PyUnicodeWriter_Discard(writer);
    Py_XDECREF(key_object);
    Py_XDECREF(value_object);
    PyValue_XCLOSE(key);
    PyValue_XCLOSE(value);
    return NULL;
}

/*[clinic input]
@critical_section
dict.__repr__

    self: self(type="PyObject *")
[clinic start generated code]*/

static PyObject *
dict_repr_impl(PyObject *self)
/*[clinic end generated code: output=059263af818a321d input=f9c423cbdf534674]*/
{
    ASSERT_DICT_LOCKED((PyDictObject *)self);
    return anydict_repr_impl(self);
}

static Py_ssize_t
dict_length(PyObject *self)
{
    return GET_USED(_PyAnyDict_CAST(self));
}

static Py_ssize_t
frozendict_length(PyObject *self)
{
    return _PyAnyDict_CAST(self)->ma_used;
}

static PyValue
dict_subscript_value(PyObject *self, PyValueBorrow key)
{
    assert(PyAnyDict_Check(self));
    assert(PyValue_IsLanguageValue(key));
    _PyStatusValue sv = dict_get_value_status((PyDictObject *)self, key);
    if (sv.status != 0) {
        return sv.status > 0 ? sv.value : PyValue_NULL;
    }
    if (!PyAnyDict_CheckExact(self)) {
        PyObject *missing = _PyObject_LookupSpecial(self, &_Py_ID(__missing__));
        if (missing != NULL) {
            PyValue result = _PyValue_CallOneArg(
                _PyThreadState_GET(), PyValue_FromObjectBorrow(missing), key);
            Py_DECREF(missing);
            return result;
        }
        if (PyErr_Occurred()) {
            return PyValue_NULL;
        }
    }
    _PyErr_SetKeyErrorValue(key);
    return PyValue_NULL;
}

static PyValue
dict_getitem_value(PyValueBorrow self, const PyValue *args,
                   Py_ssize_t Py_UNUSED(nargs), PyObject *Py_UNUSED(kwnames))
{
    return dict_subscript_value(PyValue_AsKnownObjectBorrow(self),
                                PyValue_Borrow(args[0]));
}

/* Identify the value method that corresponds to the two builtin dict slots. */
int
_PyDict_IsBuiltinGetItemDescriptor(PyObject *descr)
{
    if (!Py_IS_TYPE(descr, &PyMethodDescr_Type)) {
        return 0;
    }
    PyTypeObject *owner = PyDescr_TYPE(descr);
    return (owner == &PyDict_Type || owner == &PyFrozenDict_Type) &&
        ((PyMethodDescrObject *)descr)->d_method->ml_meth ==
            _PyCFunction_CAST(dict_getitem_value);
}

Py_VALUE_ENTRY PyObject *
_PyDict_Subscript(PyObject *self, PyObject *key)
{
    return _PyValue_THUNK_EXIT(dict_subscript_value(self, _Py_VALUE_ARG(key)),
                               BOX_SITE_DICT);
}

static int
dict_ass_subscript_value(PyObject *mp, PyValueBorrow key, PyValueBorrow value)
{
    if (PyValue_IsNull(value)) {
        return PyDict_DelValue(mp, key);
    }
    return PyDict_SetValue(mp, key, value);
}

Py_VALUE_ENTRY int
_PyDict_StoreSubscript(PyObject *mp, PyObject *v, PyObject *w)
{
    return dict_ass_subscript_value(mp, _Py_VALUE_ARG(v), _Py_VALUE_ARG(w));
}

static PyMappingMethods dict_as_mapping = {
    dict_length, /*mp_length*/
    _PyDict_Subscript, /*mp_subscript*/
    _PyDict_StoreSubscript, /*mp_ass_subscript*/
};

static PyObject *
dict_snapshot_values(PyObject *dict, int kind)
{
    if (dict == NULL || !PyAnyDict_Check(dict)) {
        PyErr_BadInternalCall();
        return NULL;
    }
    PyDictObject *mp = (PyDictObject *)dict;
    PyObject *result;
    for (;;) {
        Py_ssize_t count = mp->ma_used;
        result = PyList_New(count);
        if (result == NULL) {
            return NULL;
        }
        if (kind == 2) {
            for (Py_ssize_t i = 0; i < count; i++) {
                PyObject *pair = _PyTuple_New2Untracked();
                if (pair == NULL) {
                    goto error;
                }
                PyList_SET_VALUE(result, i, PyValue_FromObjectSteal(pair));
            }
        }
        if (mp->ma_used != count) {
            /* As upstream: if the allocations changed the dict's size,
             * start over. */
            Py_DECREF(result);
            continue;
        }
        Py_ssize_t pos = 0, index = 0;
        PyValueBorrow key, value;
        bool dict_untracked = PyDict_CheckExact(mp) && !_PyObject_GC_IS_TRACKED(mp);
        /* Borrowed iteration: the body only retains each word into the list
           or pair made above, which allocates nothing and runs no Python, so
           the dict cannot change under the borrow. */
        while (_PyDict_NextBorrowed(dict, &pos,
                                    kind != 1 ? &key : NULL,
                                    kind != 0 ? &value : NULL))
        {
            assert(index < count);
            if (kind == 2) {
                PyValueBorrow pair_value = PyList_GET_VALUE(result, index);
                PyObject *pair = PyValue_AsKnownObjectBorrow(pair_value);
                PyValue dup_key = PyValue_DUP(key);
                PyValue dup_val = PyValue_DUP(value);
                PyTuple_SET_VALUE(pair, 0, dup_key);
                PyTuple_SET_VALUE(pair, 1, dup_val);
                if (!dict_untracked &&
                    (_PyGC_ValueMayBeTracked(key) ||
                     _PyGC_ValueMayBeTracked(value)))
                {
                    _PyObject_GC_TrackAndCount(pair);
                }
                else if (!PyValue_RefcountOnObject(dup_key) &&
                         !PyValue_RefcountOnObject(dup_val))
                {
                    _PyObject_SetNoCountedRefs(pair);
                }
            }
            else {
                PyList_SET_VALUE(result, index,
                                 PyValue_DUP(kind == 0 ? key : value));
            }
            index++;
        }
        assert(index == count);
        return result;
    }
error:
    Py_DECREF(result);
    return NULL;
}

static PyObject *
keys_lock_held(PyObject *dict)
{
    ASSERT_DICT_LOCKED(dict);
    return dict_snapshot_values(dict, 0);
}

PyObject *
PyDict_Keys(PyObject *dict)
{
    PyObject *res;
    Py_BEGIN_CRITICAL_SECTION(dict);
    res = keys_lock_held(dict);
    Py_END_CRITICAL_SECTION();

    return res;
}

static PyObject *
values_lock_held(PyObject *dict)
{
    ASSERT_DICT_LOCKED(dict);
    return dict_snapshot_values(dict, 1);
}

PyObject *
PyDict_Values(PyObject *dict)
{
    PyObject *res;
    Py_BEGIN_CRITICAL_SECTION(dict);
    res = values_lock_held(dict);
    Py_END_CRITICAL_SECTION();
    return res;
}

static PyObject *
items_lock_held(PyObject *dict)
{
    ASSERT_DICT_LOCKED(dict);
    return dict_snapshot_values(dict, 2);
}

PyObject *
PyDict_Items(PyObject *dict)
{
    PyObject *res;
    Py_BEGIN_CRITICAL_SECTION(dict);
    res = items_lock_held(dict);
    Py_END_CRITICAL_SECTION();

    return res;
}

/*[clinic input]
@permit_long_summary
@classmethod
dict.fromkeys
    iterable: object
    value: object=None
    /

Create a new dictionary with keys from iterable and values set to value.
[clinic start generated code]*/

static PyValue
dict_fromkeys_impl(PyTypeObject *type, PyValueBorrow iterable,
                   PyValueBorrow value)
/*[clinic end generated code: output=943e0896c77c1f7d input=3903715eb48b287e]*/
{
    PyObject *iterable_object = _PyValue_AsObjectAt(iterable, BOX_SITE_PARSER);
    if (iterable_object == NULL) {
        return PyValue_NULL;
    }
    PyObject *value_object = _PyValue_AsObjectAt(value, BOX_SITE_PARSER);
    if (value_object == NULL) {
        Py_DECREF(iterable_object);
        return PyValue_NULL;
    }
    PyObject *res = _PyDict_FromKeys((PyObject *)type, iterable_object,
                                     value_object);
    Py_DECREF(iterable_object);
    Py_DECREF(value_object);
    return _PyValue_FromObjectResult(res);
}

/* Single-arg dict update; used by dict_update_common and operators. */
static int
dict_update_arg(PyObject *self, PyObject *arg)
{
    if (PyAnyDict_CheckExact(arg)) {
        return dict_merge(self, arg, 1, NULL);
    }
    int has_keys = PyObject_HasAttrWithError(arg, &_Py_ID(keys));
    if (has_keys < 0) {
        return -1;
    }
    if (has_keys) {
        return dict_merge(self, arg, 1, NULL);
    }
    return dict_merge_from_seq2(self, arg, 1);
}

static int
dict_update_arg_value(PyObject *self, PyValueBorrow arg)
{
    if (PyValue_IsObject(arg)) {
        return dict_update_arg(self, PyValue_AsKnownObjectBorrow(arg));
    }
    /* Inline numbers have no keys method and are not iterable. */
    PyObject *iter = _PyValue_GetIter(arg);
    assert(iter == NULL);
    Py_XDECREF(iter);
    return -1;
}

static int
dict_update_common(PyObject *self, PyObject *args, PyObject *kwds,
                   const char *methname)
{
    PyObject *arg = NULL;
    int result = 0;

    if (!PyArg_UnpackTuple(args, methname, 0, 1, &arg)) {
        result = -1;
    }
    else if (arg != NULL) {
        result = dict_update_arg(self, arg);
    }

    if (result == 0 && kwds != NULL) {
        if (PyArg_ValidateKeywordArguments(kwds))
            result = dict_merge(self, kwds, 1, NULL);
        else
            result = -1;
    }
    return result;
}

/* Note: dict.update() uses the METH_VARARGS|METH_KEYWORDS calling convention.
   Using METH_FASTCALL|METH_KEYWORDS would make dict.update(**dict2) calls
   slower, see the issue #29312. */
static PyObject *
dict_update(PyObject *self, PyObject *args, PyObject *kwds)
{
    if (dict_update_common(self, args, kwds, "update") != -1) {
        Py_RETURN_NONE;
    }
    return NULL;
}

/* Update unconditionally replaces existing items.
   Merge has a 3rd argument 'override'; if set, it acts like Update,
   otherwise it leaves existing items unchanged.

   PyDict_{Update,Merge} update/merge from a mapping object.

   PyDict_MergeFromSeq2 updates/merges from any iterable object
   producing iterable objects of length 2.
*/

static int
merge_from_seq2_lock_held(PyObject *d, PyObject *seq2, int override)
{
    PyObject *iterator = _PyValue_GetIter(PyValue_FromObjectBorrow(seq2));
    if (iterator == NULL) {
        return -1;
    }
    Py_ssize_t index = 0;
    int status = 0;
    for (;;) {
        _PyStatusValue step = _PyValue_IterNext(iterator);
        if (step.status != PYGEN_NEXT) {
            status = step.status == PYGEN_ERROR ? -1 : 0;
            break;
        }
        PyObject *pair = _PyValue_SequenceFast(step.value, "object is not iterable");
        if (pair == NULL) {
            if (PyErr_ExceptionMatches(PyExc_TypeError)) {
                _PyErr_FormatNote("Cannot convert dictionary update sequence element #%zd to a sequence", index);
            }
            _PyValue_XCloseDraining(step.value);
            status = -1;
            break;
        }
        Py_ssize_t size = PySequence_Fast_GET_SIZE(pair);
        if (size != 2) {
            PyErr_Format(PyExc_ValueError,
                         "dictionary update sequence element #%zd has length %zd; 2 is required",
                         index, size);
            _PyObject_XDecRefDraining(pair);
            _PyValue_XCloseDraining(step.value);
            status = -1;
            break;
        }
        PyValue key = PyList_Check(pair) ? PyList_GetValue(pair, 0) : PyTuple_GetValue(pair, 0);
        PyValue value = PyList_Check(pair) ? PyList_GetValue(pair, 1) : PyTuple_GetValue(pair, 1);
        if (PyValue_IsNull(key) || PyValue_IsNull(value)) {
            status = -1;
        }
        else if (override) {
            status = _PyDict_SetValue_Take2((PyDictObject *)d, key, value);
            key = value = PyValue_NULL;
        }
        else {
            status = _PyDict_SetDefaultValue(d, key, value, NULL);
            if (status >= 0) {
                status = 0;
            }
        }
        _PyValue_XCloseDraining(value);
        _PyValue_XCloseDraining(key);
        _PyObject_XDecRefDraining(pair);
        _PyValue_XCloseDraining(step.value);
        _PyFinalizerQueue_DrainPending(_PyThreadState_GET());
        if (status < 0) {
            break;
        }
        index++;
    }
    _PyObject_XDecRefDraining(iterator);
    return status;
}

static int
dict_merge_from_seq2(PyObject *d, PyObject *seq2, int override)
{
    int res;
    Py_BEGIN_CRITICAL_SECTION(d);
    res = merge_from_seq2_lock_held(d, seq2, override);
    Py_END_CRITICAL_SECTION();

    return res;
}

int
PyDict_MergeFromSeq2(PyObject *d, PyObject *seq2, int override)
{
    assert(d != NULL);
    assert(seq2 != NULL);
    if (!PyDict_Check(d)) {
        if (PyFrozenDict_Check(d)) {
            frozendict_does_not_support("assignment");
        }
        else {
            PyErr_BadInternalCall();
        }
        return -1;
    }

    return dict_merge_from_seq2(d, seq2, override);
}

static int
dict_dict_merge(PyDictObject *mp, PyDictObject *other, int override, PyObject **dupkey)
{
    assert(can_modify_dict(mp));
    if (other == mp || other->ma_used == 0) {
        return 0;
    }
    if (mp->ma_used == 0) {
        PyDictKeysObject *keys = other->ma_keys;
        if (mp->ma_values == NULL && other->ma_values == NULL &&
            other->ma_used == keys->dk_nentries &&
            (DK_LOG_SIZE(keys) == PyDict_LOG_MINSIZE ||
             USABLE_FRACTION(DK_SIZE(keys) / 2) < other->ma_used)) {
            _PyDict_NotifyEvent(PyDict_EVENT_CLONED, mp,
                                PyValue_FromObjectBorrow((PyObject *)other), PyValue_NULL);
            /* A dict watcher can run Python that mutates either dict or
             * changes other's class: clone only if that did not happen. */
            if (mp->ma_used == 0 && mp->ma_values == NULL &&
                other->ma_values == NULL && other->ma_used != 0 &&
                Py_TYPE(other)->tp_iter == dict_iter) {
                PyDictKeysObject *clone = clone_combined_dict_keys(other);
                if (clone == NULL) {
                    return -1;
                }
                ensure_shared_on_resize(mp);
                dictkeys_decref(mp->ma_keys, IS_DICT_SHARED(mp));
                set_keys(mp, clone);
                STORE_USED(mp, other->ma_used);
#ifdef _Py_NO_GC_HEAD
                if (Py_UNLIKELY(!_PyObject_GC_IS_TRACKED(mp) &&
                                PyDict_CheckExact(mp)))
                {
                    if (!PyDict_CheckExact(other) ||
                        _PyObject_GC_IS_TRACKED(other))
                    {
                        _PyObject_GC_TrackAndCount((PyObject *)mp);
                    }
                }
#endif
                ASSERT_CONSISTENT(mp);
                return 0;
            }
        }
    }
    /* See above: a dict watcher can change other's class. */
    if (Py_TYPE(other)->tp_iter != dict_iter) {
        return dict_merge((PyObject *)mp, (PyObject *)other, override, dupkey);
    }
    if (USABLE_FRACTION(DK_SIZE(mp->ma_keys)) < other->ma_used) {
        if (dictresize(mp, estimate_log2_keysize(mp->ma_used + other->ma_used),
                       DK_IS_UNICODE(other->ma_keys)) < 0) {
            return -1;
        }
    }
    Py_ssize_t original_size = other->ma_used, position = 0;
    for (;;) {
        PyValue key = PyValue_NULL, value = PyValue_NULL;
        Py_hash_t hash;
        int next = _PyDict_NextValue((PyDictObject *)other, &position, &key, &value, &hash);
        if (next <= 0) {
            return next < 0 ? -1 : 0;
        }
        int status = 0;
        if (override == 1) {
            status = _PyDict_SetValue_Take2_KnownHash(mp, key, value, hash);
            key = value = PyValue_NULL;
        }
        else if (override == 0) {
            status = dict_setdefault_value_lock_held(mp, key, value, hash, NULL);
            if (status >= 0) {
                status = 0;
            }
        }
        else {
            PyValue found = PyValue_NULL;
            int present = _PyDict_GetValue_KnownHash(mp, key, hash, &found);
            PyValue_XCLOSE(found);
            if (present < 0) {
                status = -1;
            }
            else if (present) {
                if (dupkey != NULL) {
                    *dupkey = _PyValue_AsObjectAt(key, BOX_SITE_DICT);
                    status = *dupkey == NULL ? -1 : -2;
                }
            }
            else {
                status = _PyDict_SetValue_Take2_KnownHash(mp, key, value, hash);
                key = value = PyValue_NULL;
            }
        }
        _PyValue_XCloseDraining(value);
        _PyValue_XCloseDraining(key);
        _PyFinalizerQueue_DrainPending(_PyThreadState_GET());
        if (status != 0) {
            return status;
        }
        if (original_size != other->ma_used) {
            PyErr_SetString(PyExc_RuntimeError, "dict mutated during update");
            return -1;
        }
    }
}

static int
dict_merge(PyObject *a, PyObject *b, int override, PyObject **dupkey)
{
    assert(a != NULL && b != NULL);
    assert(0 <= override && override <= 2);
    PyDictObject *mp = _PyAnyDict_CAST(a);
    if (PyAnyDict_Check(b) && Py_TYPE(b)->tp_iter == dict_iter) {
        int status;
        Py_BEGIN_CRITICAL_SECTION2(a, b);
        status = dict_dict_merge(mp, (PyDictObject *)b, override, dupkey);
        Py_END_CRITICAL_SECTION2();
        return status;
    }
    PyObject *keys = _PyValue_MappingKeys(PyValue_FromObjectBorrow(b));
    if (keys == NULL) {
        return -1;
    }
    PyObject *iterator = _PyValue_GetIter(PyValue_FromObjectBorrow(keys));
    _PyObject_XDecRefDraining(keys);
    if (iterator == NULL) {
        return -1;
    }
    int status = 0;
    for (;;) {
        PyObject *key = PyIter_Next(iterator);
        if (key == NULL) {
            status = PyErr_Occurred() ? -1 : 0;
            break;
        }
        PyValueBorrow query = PyValue_FromObjectBorrow(key);
        PyValue found = PyValue_NULL;
        PyValue value = PyValue_NULL;
        Py_hash_t hash = -1;
        int skip = 0;
        if (override != 1) {
            hash = _PyValue_Hash(query);
            if (hash == -1 && PyValue_IsObject(query)) {
                dict_unhashable_type(a, key);
            }
            int present = hash == -1 ? -1 :
                _PyDict_GetValue_KnownHash(mp, query, hash, &found);
            PyValue_XCLOSE(found);
            found = PyValue_NULL;
            if (present < 0) {
                status = -1;
            }
            else if (present) {
                skip = 1;
                if (override == 2 && dupkey != NULL) {
                    *dupkey = Py_NewRef(key);
                    status = -2;
                }
            }
        }
        if (status == 0 && !skip) {
            value = _PyValue_GetItem(PyValue_FromObjectBorrow(b),
                                    PyValue_FromObjectBorrow(key));
            if (PyValue_IsNull(value)) {
                status = -1;
            }
            else {
                /* Unconditional mapping update historically hashes after
                 * __getitem__; conditional modes retain their earlier hash. */
                if (override == 1) {
                    hash = _PyValue_Hash(query);
                }
                if (hash == -1) {
                    if (override == 1 && PyValue_IsObject(query)) {
                        dict_unhashable_type(a, key);
                    }
                    status = -1;
                }
                else if (override == 1) {
                    status = _PyDict_SetValue_Take2_KnownHash(mp,
                        PyValue_DUP(query), PyValue_DUP(value), hash);
                }
                else {
                    /* __getitem__ can populate the target. Re-probe using
                     * conditional insertion, never an unconditional Set. */
                    status = dict_setdefault_value_lock_held(mp, query,
                        value, hash, NULL);
                    if (status == 1 && override == 2 && dupkey != NULL) {
                        *dupkey = Py_NewRef(key);
                        status = -2;
                    }
                    else if (status >= 0) {
                        status = 0;
                    }
                }
            }
        }
        _PyValue_XCloseDraining(value);
        _PyObject_XDecRefDraining(key);
        _PyFinalizerQueue_DrainPending(_PyThreadState_GET());
        if (status != 0) {
            break;
        }
    }
    _PyObject_XDecRefDraining(iterator);
    return status;
}

static int
dict_merge_api(PyObject *a, PyObject *b, int override, PyObject **dupkey)
{
    /* We accept for the argument either a concrete dictionary object,
     * or an abstract "mapping" object.  For the former, we can do
     * things quite efficiently.  For the latter, we only require that
     * PyMapping_Keys() and PyObject_GetItem() be supported.
     */
    if (a == NULL || !PyDict_Check(a) || b == NULL) {
        if (a != NULL && PyFrozenDict_Check(a)) {
            frozendict_does_not_support("assignment");
        }
        else {
            PyErr_BadInternalCall();
        }
        return -1;
    }

    int res = dict_merge(a, b, override, dupkey);
#ifndef _Py_NO_GC_HEAD
    assert(_PyObject_GC_IS_TRACKED(a));
#endif
    return res;
}

int
PyDict_Update(PyObject *a, PyObject *b)
{
    return dict_merge_api(a, b, 1, NULL);
}

int
PyDict_Merge(PyObject *a, PyObject *b, int override)
{
    /* XXX Deprecate override not in (0, 1). */
    return dict_merge_api(a, b, override != 0, NULL);
}

int
_PyDict_MergeUniq(PyObject *a, PyObject *b, PyObject **dupkey)
{
    return dict_merge_api(a, b, 2, dupkey);
}

/*[clinic input]
dict.copy

Return a shallow copy of the dict.
[clinic start generated code]*/

static PyValue
dict_copy_impl(PyDictObject *self)
/*[clinic end generated code: output=631fd9d7bdc37042 input=73935f042b639de4]*/
{
    return _PyValue_FromObjectResult(PyDict_Copy((PyObject *)self));
}

/* Duplicate a stable source into already allocated detached storage. */
static void
copy_values(PyDictValues *destination, PyDictKeysObject *keys,
            const PyDictValues *source)
{
    /* Both arrays are stable here: this pure copy allocates and closes nothing.
     * Every destination value acquires its own canonical strong owner. */
    assert(destination->capacity >= source->capacity);
    destination->size = source->size;
    _PyDictValues_SetShape(destination, _Py_SHAPE_NONE);
#ifdef Py_SHAPES
    if (source->embedded) {
        reconstruct_embedded_order(keys, source,
                                   get_insertion_order_array(destination));
    }
    else {
        memcpy(get_insertion_order_array(destination),
               get_insertion_order_array((PyDictValues *)source), source->size);
    }
#else
    (void)keys;
    memcpy(get_insertion_order_array(destination),
           get_insertion_order_array((PyDictValues *)source), source->size);
#endif
    for (size_t i = 0; i < source->capacity; i++) {
        PyValueBorrow value = PyValue_Borrow(source->values[i]);
        destination->values[i] = PyValue_IsNull(value) ? PyValue_NULL :
            PyValue_DUP(value);
        _PyValue_CheckHome(destination->values[i]);
    }
}

static PyObject *
copy_lock_held_untracked(PyObject *o, int as_frozendict)
{
    PyDictObject *mp = (PyDictObject *)o;
    PyObject *copy = as_frozendict ?
        frozendict_new_untracked(&PyFrozenDict_Type) :
        dict_new_untracked(&PyDict_Type);
    if (copy == NULL) {
        return NULL;
    }
    if (mp->ma_used == 0) {
        return copy;
    }
    PyDictObject *result = (PyDictObject *)copy;
    if (_PyDict_HasSplitTable(mp)) {
        PyDictValues *values = new_values(mp->ma_values->capacity);
        if (values == NULL) {
            PyErr_NoMemory();
            Py_DECREF(copy);
            return NULL;
        }
        dictkeys_incref(mp->ma_keys);
        copy_values(values, mp->ma_keys, mp->ma_values);
        result->ma_keys = mp->ma_keys;
        result->ma_values = values;
        result->ma_used = mp->ma_used;
        ASSERT_CONSISTENT(result);
        return copy;
    }
    if (Py_TYPE(mp)->tp_iter == dict_iter &&
        mp->ma_used >= (mp->ma_keys->dk_nentries * 2) / 3) {
        PyDictKeysObject *keys = clone_combined_dict_keys(mp);
        if (keys == NULL) {
            Py_DECREF(copy);
            return NULL;
        }
        result->ma_keys = keys;
        result->ma_used = mp->ma_used;
        ASSERT_CONSISTENT(result);
        return copy;
    }
    if (dict_merge(copy, o, 1, NULL) < 0) {
        Py_DECREF(copy);
        return NULL;
    }
    return copy;
}

PyObject *
PyDict_Copy(PyObject *o)
{
    if (o == NULL || !PyDict_Check(o)) {
        PyErr_BadInternalCall();
        return NULL;
    }

    PyObject *res;
    Py_BEGIN_CRITICAL_SECTION(o);
    res = copy_lock_held_untracked(o, 0);
    Py_END_CRITICAL_SECTION();
    if (res != NULL) {
#ifdef _Py_NO_GC_HEAD
        if (!_PyObject_GC_IS_TRACKED(res) &&
            (!PyDict_CheckExact(o) || _PyObject_GC_IS_TRACKED(o)))
        {
            _PyObject_GC_TrackAndCount(res);
        }
#else
        _PyObject_GC_TRACK(res);
#endif
    }
    return res;
}

// Similar to PyDict_Copy(), but return a frozendict if the argument
// is a frozendict.
static PyObject *
anydict_copy_untracked(PyObject *o)
{
    assert(PyAnyDict_Check(o));

    PyObject *res;
    if (PyFrozenDict_Check(o)) {
        res = copy_lock_held_untracked(o, 1);
    }
    else {
        Py_BEGIN_CRITICAL_SECTION(o);
        res = copy_lock_held_untracked(o, 0);
        Py_END_CRITICAL_SECTION();
    }
    return res;
}

// Similar to PyDict_Copy(), but accept also frozendict:
// convert frozendict to a new dict.
PyObject*
_PyDict_CopyAsDict(PyObject *o)
{
    assert(PyAnyDict_Check(o));

    PyObject *res;
    if (PyFrozenDict_Check(o)) {
        res = copy_lock_held_untracked(o, 0);
    }
    else {
        Py_BEGIN_CRITICAL_SECTION(o);
        res = copy_lock_held_untracked(o, 0);
        Py_END_CRITICAL_SECTION();
    }
    if (res != NULL && !_PyObject_GC_IS_TRACKED(res)) {
        _PyObject_GC_TRACK(res);
    }
    return res;
}

Py_ssize_t
PyDict_Size(PyObject *mp)
{
    if (mp == NULL || !PyAnyDict_Check(mp)) {
        PyErr_BadInternalCall();
        return -1;
    }
    return GET_USED((PyDictObject *)mp);
}

/* Return 1 if dicts equal, 0 if not, -1 if error.
 * Gets out as soon as any difference is detected.
 * Uses only Py_EQ comparison.
 */
static int
dict_equal_lock_held(PyDictObject *a, PyDictObject *b)
{
    ASSERT_DICT_LOCKED(a);
    ASSERT_DICT_LOCKED(b);

    if (a->ma_used != b->ma_used) {
        /* can't be equal if # of entries differ */
        return 0;
    }
    /* Same # of entries -- check all of 'em by key-table index (matching
     * upstream so deleting a visited key in a split table during __eq__
     * does not shift and skip the next entry).  Exit early on any diff. */
    for (Py_ssize_t i = 0; i < LOAD_KEYS_NENTRIES(a->ma_keys); i++) {
        PyValueBorrow key_b = PyValue_Borrow(PyValue_NULL);
        PyValueBorrow left_b = PyValue_Borrow(PyValue_NULL);
        Py_hash_t hash = 0;
        if (DK_IS_UNICODE(a->ma_keys)) {
            PyDictUnicodeEntry *ep = &DK_UNICODE_ENTRIES(a->ma_keys)[i];
            PyObject *key_obj = LOAD_SHARED_KEY(ep->me_key);
            if (key_obj == NULL) {
                continue;
            }
            key_b = _PyValue_PointerBorrow(key_obj);
            hash = unicode_get_hash(key_obj);
            if (_PyDict_HasSplitTable(a)) {
                if (i >= a->ma_values->capacity) {
                    break;
                }
                left_b = PyValue_Borrow(a->ma_values->values[i]);
            }
            else {
                left_b = PyValue_Borrow(ep->me_value);
            }
        }
        else {
            PyDictKeyEntry *ep = &DK_ENTRIES(a->ma_keys)[i];
            key_b = PyValue_Borrow(ep->me_key);
            left_b = PyValue_Borrow(ep->me_value);
            hash = ep->me_hash;
        }
        if (!PyValue_IsNull(left_b)) {
            PyValue key = PyValue_DUP(key_b);
            PyValue left = PyValue_DUP(left_b);
            PyValue right = PyValue_NULL;
            int present = _PyDict_GetValue_KnownHash(b, key, hash, &right);
            int equal = present > 0 ? _PyValue_RichCompareBool(left, right, Py_EQ) : present;
            PyValue_CLOSE(key);
            PyValue_CLOSE(left);
            PyValue_XCLOSE(right);
            if (equal <= 0) {
                return equal;
            }
        }
    }
    return 1;
}

static int
dict_equal(PyDictObject *a, PyDictObject *b)
{
    int res;
    Py_BEGIN_CRITICAL_SECTION2(a, b);
    res = dict_equal_lock_held(a, b);
    Py_END_CRITICAL_SECTION2();

    return res;
}

static PyObject *
dict_richcompare(PyObject *v, PyObject *w, int op)
{
    int cmp;
    PyObject *res;

    if (!PyAnyDict_Check(v) || !PyAnyDict_Check(w)) {
        res = Py_NotImplemented;
    }
    else if (op == Py_EQ || op == Py_NE) {
        cmp = dict_equal((PyDictObject *)v, (PyDictObject *)w);
        if (cmp < 0)
            return NULL;
        res = (cmp == (op == Py_EQ)) ? Py_True : Py_False;
    }
    else
        res = Py_NotImplemented;
    return Py_NewRef(res);
}

/*[clinic input]

@coexist
dict.__contains__

  key: object
  /

True if the dictionary has the specified key, else False.
[clinic start generated code]*/

static PyValue
dict___contains___impl(PyDictObject *self, PyValueBorrow key)
/*[clinic end generated code: output=bd89a53d942697b8 input=fe1cb42ad831e820]*/
{
    int contains = PyDict_ContainsValue((PyObject *)self, key);
    if (contains < 0) {
        return PyValue_NULL;
    }
    if (contains) {
        return PyValue_True;
    }
    return PyValue_False;
}

/*[clinic input]
dict.get

    key: object
    default: object = None
    /

Return the value for key if key is in the dictionary, else default.
[clinic start generated code]*/

static PyValue
dict_get_impl(PyDictObject *self, PyValueBorrow key,
              PyValueBorrow default_value)
/*[clinic end generated code: output=9d509cf2f3d049dd input=279ddb5790b6b107]*/
{
    _PyStatusValue sv = dict_get_value_status(self, key);
    if (sv.status < 0) {
        return PyValue_NULL;
    }
    if (sv.status > 0) {
        return sv.value;
    }
    return PyValue_DUP(default_value);
}

static int
(dict_setdefault_value_lock_held)(PyDictObject *mp, PyValueBorrow key_arg,
                                  PyValueBorrow value_arg, Py_hash_t hash,
                                  PyValue *result)
{
    if (result != NULL) {
        *result = PyValue_NULL;
    }
    /* The caller owns both arguments; references are taken at the store. */
    PyValueBorrow key = key_arg;
    PyValueBorrow value = value_arg;
    PyValue output = PyValue_NULL;
    int notified = 0, status = -1;
    for (;;) {
        uint8_t next_shape = _Py_SHAPE_NONE;
        PyValueBorrow found = PyValue_Borrow(PyValue_NULL);
        Py_ssize_t ix = _Py_dict_lookup(mp, key, hash, &found);
        if (ix == DKIX_ERROR) {
            break;
        }
        if (!PyValue_IsNull(found)) {
            output = result == NULL ? PyValue_NULL : PyValue_DUP(found);
            status = 1;
            break;
        }
        if (_PyDict_HasSplitTable(mp) && value_is_exact_unicode(key)) {
            if (ix == DKIX_EMPTY) {
                ix = insert_split_key(mp->ma_keys, PyValue_AsKnownObjectBorrow(key), hash);
                if (ix == DKIX_ERROR) {
                    break;
                }
                if (ix >= 0) {
                    /* insert_split_key() notifies type watchers, which can
                     * run Python: look the key up again. */
                    continue;
                }
                /* No room in the shared keys. The watchers may have run
                 * before insert_split_key() found that: look the key up
                 * again in the combined table. */
                if (insertion_resize(mp, 1) < 0) {
                    break;
                }
                continue;
            }
            if (!prepare_embedded_split_add(mp, ix, &next_shape)) {
                if (insertion_resize(mp, 1) < 0) {
                    break;
                }
            }
        }
        else if (_PyDict_HasSplitTable(mp) || mp->ma_keys->dk_usable <= 0 ||
                 (DK_IS_UNICODE(mp->ma_keys) && !value_is_exact_unicode(key))) {
            if (insertion_resize(mp, value_is_exact_unicode(key)) < 0) {
                break;
            }
        }
        if (!notified) {
            notified = 1;
            if (mp->_ma_watcher_tag & DICT_WATCHER_MASK) {
                PyDictKeysObject *saved_keys = mp->ma_keys;
                PyDictValues *saved_values = mp->ma_values;
                Py_ssize_t saved_nentries = saved_keys->dk_nentries;
                Py_ssize_t saved_used = mp->ma_used;
                _PyDict_NotifyEvent(PyDict_EVENT_ADDED, mp, key, value);
                /* Only re-lookup if the watcher mutated the dict structure
                 * (or on split tables, where keys are exact str and never
                 * invoke __eq__). Skipping redundant re-lookup on unchanged
                 * combined tables avoids invoking __eq__ twice. */
                if (_PyDict_HasSplitTable(mp) ||
                    mp->ma_keys != saved_keys ||
                    mp->ma_values != saved_values ||
                    saved_keys->dk_nentries != saved_nentries ||
                    mp->ma_used != saved_used)
                {
                    continue;
                }
            }
        }
        output = result == NULL ? PyValue_NULL : PyValue_DUP(value);
        if (_PyDict_HasSplitTable(mp)) {
            _PyValue_CheckHome(value);
            dict_maintain_tracking_value(mp, value);
            STORE_SPLIT_VALUE(mp, ix, PyValue_DUP(value));
            _PyDictValues_AddToInsertionOrder(mp->ma_values, ix);
            commit_embedded_split_add(mp->ma_values, next_shape);
            STORE_USED(mp, mp->ma_used + 1);
        }
        else {
            insert_combined_dict(mp, hash, find_empty_slot(mp->ma_keys, hash),
                                 PyValue_DUP(key), PyValue_DUP(value));
        }
        status = 0;
        break;
    }
    if (status < 0) {
        PyValue_XCLOSE(output);
        return -1;
    }
    if (result != NULL) {
        *result = output;
    }
    return status;
}

#ifndef Py_GIL_DISABLED
/* Probe-0 fast path for _PyDict_SetDefaultValue / dict.setdefault on combined
 * unicode-key dicts (exact str with cached hash) and combined general dicts
 * (inline int key).  Returns 1 on hit, 0 on empty-slot insert, or -2 to fall
 * back to dict_setdefault_value_lock_held(). */
static inline int
dict_setdefault_value_fast(PyDictObject *mp, PyValueBorrow key_in,
                           PyValueBorrow value_in, PyValue *result)
{
    PyDictKeysObject *keys = mp->ma_keys;
    if (keys->dk_kind == DICT_KEYS_UNICODE) {
        if (!PyValue_IsPointerSpace(key_in)) {
            return -2;
        }
        PyObject *key_obj = _PyValue_AsKnownObjectBorrowPointer(key_in);
        if (!PyUnicode_CheckExact(key_obj)) {
            return -2;
        }
        Py_hash_t hash = unicode_get_hash(key_obj);
        if (hash == -1) {
            return -2;
        }
        size_t i = (size_t)hash & DK_MASK(keys);
        Py_ssize_t ix0 = dictkeys_get_index(keys, i);
        if (ix0 >= 0) {
            PyDictUnicodeEntry *ep = &DK_UNICODE_ENTRIES(keys)[ix0];
            PyObject *ep_key = ep->me_key;
            if (ep_key == key_obj ||
                (unicode_get_hash(ep_key) == hash &&
                 dict_unicode_eq(ep_key, key_obj)))
            {
                assert(!PyValue_IsNull(ep->me_value));
                if (result != NULL) {
                    *result = PyValue_DUP(ep->me_value);
                }
                return 1;
            }
            return -2;
        }
        if (ix0 == DKIX_EMPTY && keys->dk_usable > 0 &&
            !(mp->_ma_watcher_tag & DICT_WATCHER_MASK))
        {
            if (result != NULL) {
                *result = PyValue_DUP(value_in);
            }
            insert_combined_dict(mp, hash, (Py_ssize_t)i,
                                 PyValue_DUP(key_in), PyValue_DUP(value_in));
            return 0;
        }
        return -2;
    }
    if (keys->dk_kind == DICT_KEYS_GENERAL && PyValue_IsInlineInt(key_in)) {
        Py_hash_t hash = _PyLong_WordHash(PyValue_InlineInt64(key_in));
        size_t i = _PyHash_MixIndex(hash) & DK_MASK(keys);
        Py_ssize_t ix0 = dictkeys_get_index(keys, i);
        if (ix0 >= 0) {
            PyDictKeyEntry *ep = &DK_ENTRIES(keys)[ix0];
            if (PyValue_Is(ep->me_key, key_in)) {
                assert(!PyValue_IsNull(ep->me_value));
                if (result != NULL) {
                    *result = PyValue_DUP(ep->me_value);
                }
                return 1;
            }
            return -2;
        }
        if (ix0 == DKIX_EMPTY && keys->dk_usable > 0 &&
            !(mp->_ma_watcher_tag & DICT_WATCHER_MASK))
        {
            if (result != NULL) {
                *result = PyValue_DUP(value_in);
            }
            insert_combined_dict(mp, hash, (Py_ssize_t)i,
                                 PyValue_DUP(key_in), PyValue_DUP(value_in));
            return 0;
        }
    }
    return -2;
}
#endif

int
(_PyDict_SetDefaultValue)(PyObject *op, PyValueBorrow key_in,
                          PyValueBorrow value_in, PyValue *result)
{
    if (result != NULL) {
        *result = PyValue_NULL;
    }
    assert(PyValue_IsLanguageValue(key_in) && PyValue_IsLanguageValue(value_in));
    if (!PyAnyDict_Check(op)) {
        PyErr_BadInternalCall();
        return -1;
    }
    assert(can_modify_dict((PyDictObject *)op));
#ifndef Py_GIL_DISABLED
    int fast = dict_setdefault_value_fast((PyDictObject *)op, key_in,
                                          value_in, result);
    if (fast >= 0) {
        return fast;
    }
#endif
    Py_hash_t hash = dict_fast_value_hash(key_in);
    if (hash != -1) {
        return dict_setdefault_value_lock_held((PyDictObject *)op, key_in,
                                               value_in, hash, result);
    }
    if (PyValue_IsObject(key_in)) {
        // Only an object can fail to hash.
        dict_unhashable_type(op, PyValue_AsKnownObjectBorrow(key_in));
    }
    return -1;
}

static int
dict_setdefault_object_owned(PyObject *op, PyObject *key, PyObject *default_value,
                            PyObject **result _PyBox_AT_PARAM)
{
    if (result != NULL) {
        *result = NULL;
    }
    if (!PyDict_Check(op)) {
        if (PyFrozenDict_Check(op)) {
            frozendict_does_not_support("assignment");
        }
        else {
            PyErr_BadInternalCall();
        }
        return -1;
    }
    PyValueBorrow query = PyValue_FromObjectBorrow(key);
    PyValueBorrow fallback = PyValue_FromObjectBorrow(default_value);
    PyObject *object = NULL;
    PyValue output = PyValue_NULL;
    int status = -1;
    Py_hash_t hash = _PyValue_Hash(query);
    if (hash == -1) {
        dict_unhashable_type(op, key);
    }
    else {
        status = dict_setdefault_value_lock_held((PyDictObject *)op, query, fallback,
                    hash, result == NULL ? NULL : &output);
    }
    if (status == 0 && result != NULL) {
        /* The inserted value is the supplied default object. */
        object = Py_NewRef(default_value);
    }
    else if (status == 1 && result != NULL) {
        object = _PyValue_AsObjectFor(output, at);
        if (object == NULL) {
            status = -1;
        }
    }
    PyValue_XCLOSE(output);
    if (status < 0) {

        Py_XDECREF(object);
        return -1;
    }
    if (result != NULL) {
        *result = object;
    }
    return status;
}


int
PyDict_SetDefaultRef(PyObject *d, PyObject *key, PyObject *default_value,
                     PyObject **result)
{
    int res;
    Py_BEGIN_CRITICAL_SECTION(d);
    res = dict_setdefault_object_owned(
        d, key, default_value, result
        _PyBox_AT_ARG(_PyValue_THUNK_AT(BOX_SITE_DICT)));
    Py_END_CRITICAL_SECTION();
    return res;
}

PyAPI_FUNC(PyObject *)
_PyDict_BorrowSetDefault(PyObject *op, PyObject *key, PyObject *default_value)
{
    if (!PyDict_Check(op)) {
        if (PyFrozenDict_Check(op)) {
            frozendict_does_not_support("assignment");
        }
        else {
            PyErr_BadInternalCall();
        }
        return NULL;
    }
    PyValueBorrow query = PyValue_FromObjectBorrow(key);
    PyValueBorrow fallback = PyValue_FromObjectBorrow(default_value);
    Py_hash_t hash = _PyValue_Hash(query);
    if (hash == -1) {
        dict_unhashable_type(op, key);
        return NULL;
    }
    PyValue output = PyValue_NULL;
    int status = dict_setdefault_value_lock_held((PyDictObject *)op, query,
                                                 fallback, hash, &output);
    if (status < 0) {
        PyValue_XCLOSE(output);
        return NULL;
    }
    if (status == 0) {
        PyValue_XCLOSE(output);
        if (PyValue_IsInline(fallback) && !_Py_IsImmortal(default_value)) {
            return _PyBorrow_Keep(Py_NewRef(default_value));
        }
        return default_value;
    }
    /* Key was already present: output owns a snapshot from the dict. */
    if (PyValue_IsObject(output)) {
        PyObject *obj = PyValue_AsKnownObjectBorrow(output);
        if (_Py_IsImmortal(obj)) {
            return obj;
        }
        if (Py_REFCNT(obj) > 1) {
            PyValue_CLOSE(output);
            return obj;
        }
        return _PyBorrow_Keep(PyValue_AsKnownObjectSteal(output));
    }
    PyObject *res = _PyValue_BorrowAsObject(PyValue_Borrow(output));
    PyValue_XCLOSE(output);
    return res;
}


/*[clinic input]
@critical_section
dict.setdefault

    key: object
    default: object = None
    /

Insert key with a value of default if key is not in the dictionary.

Return the value for key if key is in the dictionary, else default.
[clinic start generated code]*/

static PyValue
dict_setdefault_impl(PyDictObject *self, PyValueBorrow key,
                     PyValueBorrow default_value)
/*[clinic end generated code: output=12ff2eaedbe0f293 input=9237af9a0a224302]*/
{
#ifndef Py_GIL_DISABLED
    PyValue fast_val = PyValue_NULL;
    int fast = dict_setdefault_value_fast(self, key, default_value, &fast_val);
    if (fast >= 0) {
        return fast_val;
    }
#endif
    Py_hash_t hash = dict_fast_value_hash(key);
    if (hash == -1) {
        // Only an object can fail to hash.
        if (PyValue_IsObject(key)) {
            dict_unhashable_type((PyObject *)self,
                                 PyValue_AsKnownObjectBorrow(key));
        }
        return PyValue_NULL;
    }
    PyValue val;
    if (dict_setdefault_value_lock_held(self, key, default_value, hash,
                                        &val) < 0)
    {
        return PyValue_NULL;
    }
    return val;
}


/*[clinic input]
dict.clear

Remove all items from the dict.
[clinic start generated code]*/

static PyValue
dict_clear_impl(PyDictObject *self)
/*[clinic end generated code: output=34e269c180128c75 input=0bf729baba97a4c2]*/
{
    Py_BEGIN_CRITICAL_SECTION(self);
    clear_lock_held_ex((PyObject *)self, true);
    Py_END_CRITICAL_SECTION();
    return PyValue_None;
}

/*[clinic input]
@permit_long_summary
dict.pop

    key: object
    default: object = NULL
    /

D.pop(k[,d]) -> v, remove specified key and return the corresponding value.

If the key is not found, return the default if given; otherwise,
raise a KeyError.
[clinic start generated code]*/

static PyValue
dict_pop_impl(PyDictObject *self, PyValueBorrow key,
              PyValueBorrow default_value)
/*[clinic end generated code: output=d94f479863ae624e input=d409c7eb2de67e38]*/
{
    PyValue result;
    int status = PyDict_PopValue((PyObject *)self, key, &result);
    if (status < 0) {
        return PyValue_NULL;
    }
    if (status == 0) {
        if (!PyValue_IsNull(default_value)) {
            return PyValue_DUP(default_value);
        }
        _PyErr_SetKeyErrorValue(key);
        return PyValue_NULL;
    }
    return result;
}

/*[clinic input]
@critical_section
dict.popitem

Remove and return a (key, value) pair as a 2-tuple.

Pairs are returned in LIFO (last-in, first-out) order.
Raises KeyError if the dict is empty.
[clinic start generated code]*/

static PyValue
dict_popitem_impl(PyDictObject *self)
/*[clinic end generated code: output=8ff069e526686e72 input=ef28b4da5f0f762e]*/
{
    assert(can_modify_dict(self));
    int notified = 0;
    for (;;) {
        if (self->ma_used == 0) {
            PyErr_SetString(PyExc_KeyError, "popitem(): dictionary is empty");
            return PyValue_NULL;
        }
        if (_PyDict_HasSplitTable(self)) {
            if (dictresize(self, DK_LOG_SIZE(self->ma_keys), 1) < 0) {
                return PyValue_NULL;
            }
            continue;
        }
        PyDictKeysObject *keys = self->ma_keys;
        Py_ssize_t ix = keys->dk_nentries - 1;
        PyValue value;
        for (;;) {
            assert(ix >= 0);
            value = DK_IS_UNICODE(keys) ? DK_UNICODE_ENTRIES(keys)[ix].me_value :
                DK_ENTRIES(keys)[ix].me_value;
            if (!PyValue_IsNull(value)) {
                break;
            }
            ix--;
        }
        PyValue key = PyValue_DUP(dict_entry_key(self, ix));
        value = PyValue_DUP(value);
        Py_hash_t hash = DK_IS_UNICODE(keys) ?
            unicode_get_hash(DK_UNICODE_ENTRIES(keys)[ix].me_key) :
            DK_ENTRIES(keys)[ix].me_hash;
        if (!notified && (self->_ma_watcher_tag & DICT_WATCHER_MASK)) {
            notified = 1;
            _PyDict_NotifyEvent(PyDict_EVENT_DELETED, self, key, PyValue_NULL);
            /* A dict watcher can run Python that mutates the dict: if the
             * last entry changed, select again. */
            if (!dict_selection_matches(self, keys, ix, hash, key, value)) {
                PyValue_XCLOSE(value);
                PyValue_XCLOSE(key);
                continue;
            }
        }
        /* Allocate the result pair before mutating self so OOM leaves self
         * unchanged; tuple allocation runs no Python. */
        PyObject *result = _PyTuple_FromPairTakeValue(key, value);
        if (result == NULL) {
            return PyValue_NULL;
        }
        /* This block allocates/releases nothing. Tuple and dict become valid
         * together before the original table owners can run finalizers. */
        PyValue old_key, old_value;
        if (DK_IS_UNICODE(keys)) {
            PyDictUnicodeEntry *entry = &DK_UNICODE_ENTRIES(keys)[ix];
            old_key = dict_take_unicode_key(entry->me_key);
            old_value = entry->me_value;
            STORE_KEY(entry, NULL);
            STORE_VALUE(entry, PyValue_NULL);
        }
        else {
            PyDictKeyEntry *entry = &DK_ENTRIES(keys)[ix];
            old_key = entry->me_key;
            old_value = entry->me_value;
            STORE_KEY(entry, PyValue_NULL);
            STORE_VALUE(entry, PyValue_NULL);
            STORE_HASH(entry, -1);
        }
        Py_ssize_t hashpos = lookdict_index(keys, hash, ix);
        assert(hashpos >= 0);
        dictkeys_set_index(keys, hashpos, DKIX_DUMMY);
        keys->dk_version = 0;
        /* Match upstream dict_popitem_impl: shrink dk_nentries only to the
         * popped slot `ix` (not past earlier deleted holes), so live dict
         * iterators still detect subsequent inserts that change keys, while
         * preserving any entries appended past `ix` by a re-entrant watcher. */
        Py_ssize_t end = keys->dk_nentries;
        while (end > ix) {
            PyValue tail = DK_IS_UNICODE(keys) ?
                DK_UNICODE_ENTRIES(keys)[end - 1].me_value :
                DK_ENTRIES(keys)[end - 1].me_value;
            if (!PyValue_IsNull(tail)) {
                break;
            }
            end--;
        }
        STORE_KEYS_NENTRIES(keys, end);
        STORE_USED(self, self->ma_used - 1);
        PyValue_XCLOSE(old_key);
        PyValue_XCLOSE(old_value);
        return _PyValue_FromObjectResult(result);
    }
}

static int
dict_traverse(PyObject *op, visitproc visit, void *arg)
{
    PyDictObject *mp = (PyDictObject *)op;
    PyDictKeysObject *keys = mp->ma_keys;
    Py_ssize_t i, n = keys->dk_nentries;

    /* The keys of a unicode-keyed table are strings, which are never part of
       a cycle.  The tracing verifier visits them with
       _PyDict_TraverseUnicodeKeys(). */
    if (DK_IS_UNICODE(keys)) {
        PyDictUnicodeEntry *entries = DK_UNICODE_ENTRIES(keys);
        if (_PyDict_HasSplitTable(mp)) {
            for (i = 0; i < n; i++) {
                _Py_VISIT_VALUE(mp->ma_values->values[i]);
            }
        }
        else {
            for (i = 0; i < n; i++) {
                _Py_VISIT_VALUE(entries[i].me_value);
            }
        }
    }
    else {
        PyDictKeyEntry *entries = DK_ENTRIES(keys);
        for (i = 0; i < n; i++) {
            if (!PyValue_IsNull(entries[i].me_value)) {
                _Py_VISIT_VALUE(entries[i].me_value);
                _Py_VISIT_VALUE(entries[i].me_key);
            }
        }
    }
    return 0;
}

/* Visit the keys that dict_traverse() leaves out, for the tracing verifier
   (Python/gc_verify.c), which must see every reference an object owns.  A
   split table's keys are shared and owned by the keys object; visiting them
   from each dict is harmless. */
int
_PyDict_TraverseUnicodeKeys(PyObject *op, visitproc visit, void *arg)
{
    PyDictKeysObject *keys = ((PyDictObject *)op)->ma_keys;
    if (!DK_IS_UNICODE(keys)) {
        return 0;
    }
    PyDictUnicodeEntry *entries = DK_UNICODE_ENTRIES(keys);
    for (Py_ssize_t i = 0, n = keys->dk_nentries; i < n; i++) {
        _Py_VISIT_ATOMIC(entries[i].me_key);
    }
    return 0;
}

static int
dict_tp_clear(PyObject *op)
{
    PyDict_Clear(op);
    return 0;
}

static PyObject *dictiter_new(PyDictObject *, PyTypeObject *);

Py_ssize_t
_PyDict_SizeOf_LockHeld(PyDictObject *mp)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(mp);

    size_t res = _PyObject_SIZE(Py_TYPE(mp));
    if (_PyDict_HasSplitTable(mp)) {
        res += shared_keys_usable_size(mp->ma_keys) * sizeof(PyObject*);
    }
    /* If the dictionary is split, the keys portion is accounted-for
       in the type object. */
    if (mp->ma_keys->dk_refcnt == 1) {
        res += _PyDict_KeysSize(mp->ma_keys);
    }
    assert(res <= (size_t)PY_SSIZE_T_MAX);
    return (Py_ssize_t)res;
}

void
_PyDict_ClearKeysVersionLockHeld(PyObject *op)
{
    PyDictObject *mp = _PyAnyDict_CAST(op);
    assert(can_modify_dict(mp));

    FT_ATOMIC_STORE_UINT32_RELAXED(mp->ma_keys->dk_version, 0);
}

Py_ssize_t
_PyDict_SizeOf(PyDictObject *mp)
{
    Py_ssize_t res;
    Py_BEGIN_CRITICAL_SECTION(mp);
    res = _PyDict_SizeOf_LockHeld(mp);
    Py_END_CRITICAL_SECTION();

    return res;
}

size_t
_PyDict_KeysSize(PyDictKeysObject *keys)
{
    size_t es = (keys->dk_kind == DICT_KEYS_GENERAL
                 ? sizeof(PyDictKeyEntry) : sizeof(PyDictUnicodeEntry));
    size_t size = sizeof(PyDictKeysObject);
    size += (size_t)1 << keys->dk_log2_index_bytes;
    size += USABLE_FRACTION((size_t)DK_SIZE(keys)) * es;
    return size;
}

/*[clinic input]
dict.__sizeof__

Return the size of the dict in memory, in bytes.
[clinic start generated code]*/

static PyValue
dict___sizeof___impl(PyDictObject *self)
/*[clinic end generated code: output=221223be7d50b225 input=4fec4ddfc44a4d1a]*/
{
    return PyValue_FromInt64(_PyDict_SizeOf(self));
}

PyObject *
_PyDict_Or(PyObject *self, PyObject *other)
{
    if (!PyAnyDict_Check(self) || !PyAnyDict_Check(other)) {
        Py_RETURN_NOTIMPLEMENTED;
    }
    PyObject *new = anydict_copy_untracked(self);
    if (new == NULL) {
        return NULL;
    }
    if (dict_update_arg(new, other)) {
        Py_DECREF(new);
        return NULL;
    }
#ifdef _Py_NO_GC_HEAD
    if (!_PyObject_GC_IS_TRACKED(new) &&
        (!PyDict_CheckExact(new) || !PyDict_CheckExact(self) ||
         _PyObject_GC_IS_TRACKED(self)))
    {
        _PyObject_GC_TrackAndCount(new);
    }
#else
    if (!_PyObject_GC_IS_TRACKED(new)) {
        _PyObject_GC_TRACK(new);
    }
#endif
    return new;
}

static PyObject *
frozendict_or(PyObject *self, PyObject *other)
{
    if (PyFrozenDict_CheckExact(self)) {
        // frozendict() | frozendict(...) => frozendict(...)
        if (GET_USED((PyDictObject *)self) == 0
            && PyFrozenDict_CheckExact(other))
        {
            return Py_NewRef(other);
        }

        // frozendict(...) | frozendict() => frozendict(...)
        if (PyAnyDict_CheckExact(other)
            && GET_USED((PyDictObject *)other) == 0)
        {
            return Py_NewRef(self);
        }
    }

    return _PyDict_Or(self, other);
}


PyObject *
_PyDict_IOr(PyObject *self, PyObject *other)
{
    if (dict_update_arg(self, other)) {
        return NULL;
    }
    return Py_NewRef(self);
}

/* d | other has an object other only: NotImplemented for any other value. */
_Py_VALUE_NOTIMPL_BINARY(dict_or_value, _PyDict_Or)
_Py_VALUE_NOTIMPL_BINARY(frozendict_or_value, frozendict_or)

/* d |= other takes any iterable of pairs or mapping; an inline other is
   boxed to fail as a value that is not one. */
static PyValue
dict_ior_value(PyValueBorrow self, PyValueBorrow other)
{
    PyObject *other_object = _PyValue_AsObjectAt(other, BOX_SITE_DICT);
    if (other_object == NULL) {
        return PyValue_NULL;
    }
    PyObject *result = _PyDict_IOr(PyValue_AsKnownObjectBorrow(self),
                                   other_object);
    Py_DECREF(other_object);
    return _PyValue_FromObjectResult(result);
}

PyDoc_STRVAR(getitem__doc__,
"__getitem__($self, key, /)\n--\n\nReturn self[key].");

PyDoc_STRVAR(update__doc__,
"D.update([E, ]**F) -> None.  Update D from mapping/iterable E and F.\n\
If E is present and has a .keys() method, then does:  for k in E.keys(): D[k] = E[k]\n\
If E is present and lacks a .keys() method, then does:  for k, v in E: D[k] = v\n\
In either case, this is followed by: for k in F:  D[k] = F[k]");

/* Forward */

static PyMethodDef mapp_methods[] = {
    DICT___CONTAINS___METHODDEF
    {"__getitem__",     _PyCFunction_CAST(dict_getitem_value),
                        METH_VALUE | METH_O | METH_COEXIST,
     getitem__doc__},
    DICT___SIZEOF___METHODDEF
    DICT_GET_METHODDEF
    DICT_SETDEFAULT_METHODDEF
    DICT_POP_METHODDEF
    DICT_POPITEM_METHODDEF
    DICT_KEYS_METHODDEF
    DICT_ITEMS_METHODDEF
    DICT_VALUES_METHODDEF
    {"update",          _PyCFunction_CAST(dict_update), METH_VARARGS | METH_KEYWORDS,
     update__doc__},
    DICT_FROMKEYS_METHODDEF
    DICT_CLEAR_METHODDEF
    DICT_COPY_METHODDEF
    DICT___REVERSED___METHODDEF
    {"__class_getitem__", Py_GenericAlias, METH_O|METH_CLASS,
     PyDoc_STR("dicts are generic over two types, signifying (respectively) the types of their keys and values")},
    {NULL,              NULL}   /* sentinel */
};

static int
dict_contains_value(PyObject *op, PyValueBorrow key)
{
    return PyDict_ContainsValue(op, key);
}

_Py_VALUE_THUNK_CONTAINS(dict_contains, dict_contains_value)

/* Return 1 if `key` is in dict `op`, 0 if not, and -1 on error. */
int
PyDict_Contains(PyObject *op, PyObject *key)
{
    if (!PyAnyDict_Check(op)) {
        PyErr_BadInternalCall();
        return -1;
    }

    return dict_contains_value(op, PyValue_FromObjectBorrow(key));
}

int
PyDict_ContainsString(PyObject *op, const char *key)
{
    PyObject *key_obj = PyUnicode_FromString(key);
    if (key_obj == NULL) {
        return -1;
    }
    int res = PyDict_ContainsValue(op, _PyValue_FromObjectKnown(key_obj));
    Py_DECREF(key_obj);
    return res;
}

/* Internal version of PyDict_Contains used when the hash value is already known */
int
_PyDict_Contains_KnownHash(PyObject *op, PyObject *key, Py_hash_t hash)
{
    return _PyDict_ContainsValue_KnownHash((PyDictObject *)op,
                                           PyValue_FromObjectBorrow(key),
                                           hash);
}

/* Hack to implement "key in dict" */
static PySequenceMethods dict_as_sequence = {
    0,                          /* sq_length */
    0,                          /* sq_concat */
    0,                          /* sq_repeat */
    0,                          /* sq_item */
    0,                          /* sq_slice */
    0,                          /* sq_ass_item */
    0,                          /* sq_ass_slice */
    dict_contains,              /* sq_contains */
    0,                          /* sq_inplace_concat */
    0,                          /* sq_inplace_repeat */
};

static PyNumberMethods dict_as_number = {
    .nb_or = _PyDict_Or,
    .nb_inplace_or = _PyDict_IOr,
};

static PyObject*
anydict_new_untracked(PyTypeObject *type)
{
    assert(type != NULL);
    // dict and frozendict subclasses must implement the GC protocol
    assert(_PyType_IS_GC(type));

    PyObject *self = (type == &PyDict_Type || type == &PyFrozenDict_Type)
        ? _PyObject_GC_NewUntracked(type)
        : _PyType_AllocNoTrack(type, 0);
    if (self == NULL) {
        return NULL;
    }
    PyDictObject *d = (PyDictObject *)self;

    d->ma_used = 0;
    d->_ma_watcher_tag = 0;
    // We don't inc ref empty keys because they're immortal
    assert((Py_EMPTY_KEYS)->dk_refcnt == _Py_DICT_IMMORTAL_INITIAL_REFCNT);
    d->ma_keys = Py_EMPTY_KEYS;
    d->ma_values = NULL;
    ASSERT_CONSISTENT(d);
    return self;
}

static PyObject*
dict_new_untracked(PyTypeObject *type)
{
    assert(PyObject_IsSubclass((PyObject*)type, (PyObject*)&PyDict_Type));

    return anydict_new_untracked(type);
}

static PyObject *
dict_new(PyTypeObject *type, PyObject *Py_UNUSED(args), PyObject *Py_UNUSED(kwds))
{
    /* tp_new ignores args/kwds; args/kwds are consumed by dict_init (tp_init). */
#ifdef _Py_NO_GC_HEAD
    if (type == &PyDict_Type) {
        return new_dict_untracked(Py_EMPTY_KEYS, NULL, 0, 0);
    }
#endif
    PyObject *self = dict_new_untracked(type);
    if (self == NULL) {
        return NULL;
    }
    _PyObject_GC_TRACK(self);
    return self;
}

static int
dict_init(PyObject *self, PyObject *args, PyObject *kwds)
{
    return dict_update_common(self, args, kwds, "dict");
}

static PyValue
dict_vectorcall(PyThreadState *tstate, PyObject *type, const PyValue *args,
                size_t nargsf, PyObject *kwnames)
{
    assert(_PyType_CAST(type)->tp_new == dict_new);
    assert(_PyType_CAST(type)->tp_init == dict_init);
    assert(PyType_HasFeature(_PyType_CAST(type), Py_TPFLAGS_IMMUTABLETYPE));
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    if (!_PyArg_CheckPositional("dict", nargs, 0, 1)) {
        return PyValue_NULL;
    }

    PyObject *self = dict_new(_PyType_CAST(type), NULL, NULL);
    if (self == NULL) {
        return PyValue_NULL;
    }
    if (nargs == 1) {
        if (dict_update_arg_value(self, PyValue_Borrow(args[0])) < 0) {
            Py_DECREF(self);
            return PyValue_NULL;
        }
        args++;
    }
    if (kwnames != NULL) {
        for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(kwnames); i++) {
            if (PyDict_SetValue(self, PyTuple_GET_VALUE(kwnames, i),
                                PyValue_Borrow(args[i])) < 0) {
                Py_DECREF(self);
                return PyValue_NULL;
            }
            _PyFinalizerQueue_DrainPending(tstate);
        }
    }
    return PyValue_FromObjectSteal(self);
}

int
_PyDict_CallEx(PyThreadState *tstate, PyObject *args, PyObject *kwargs,
               PyValue *result_out)
{
    (void)tstate;
    assert(PyTuple_CheckExact(args));
    assert(kwargs != NULL && PyDict_CheckExact(kwargs));

    PyDictObject *kwmp = (PyDictObject *)kwargs;
    Py_ssize_t nkw = kwmp->ma_used;
    /* C09: DICT_KEYS_GENERAL may hold str subclasses with custom __hash__ or
     * non-string keys. Fall back to the general vectorcall path so every key
     * is validated and inserted through PyDict_SetValue(). */
    if (nkw != 0 && kwmp->ma_keys->dk_kind == DICT_KEYS_GENERAL) {
        return 0;
    }

    Py_ssize_t nargs = PyTuple_GET_SIZE(args);
    if (nargs > 1) {
        return 0;
    }

    if (nargs == 0) {
        PyObject *self = nkw == 0
            ? dict_new(&PyDict_Type, NULL, NULL)
            : PyDict_Copy(kwargs);
        if (self == NULL) {
            *result_out = PyValue_NULL;
            return 1;
        }
        *result_out = PyValue_FromObjectSteal(self);
        return 1;
    }

    /* C05: Only bypass the vectorcall keyword snapshot when arg0 is also an
     * exact dict with exact Unicode keys, guaranteeing neither PyDict_Copy()
     * nor dict_merge() can execute Python code or mutate kwargs. Otherwise
     * fall back to the vectorcall snapshot path so kwargs are captured before
     * arg0 is processed. */
    PyValueBorrow arg0 = PyValue_Borrow(PyTuple_GET_VALUE(args, 0));
    if (!PyValue_IsObject(arg0)) {
        return 0;
    }
    PyObject *arg0_obj = PyValue_AsKnownObjectBorrow(arg0);
    if (!PyDict_CheckExact(arg0_obj) ||
        ((PyDictObject *)arg0_obj)->ma_keys->dk_kind == DICT_KEYS_GENERAL)
    {
        return 0;
    }

    PyObject *self = PyDict_Copy(arg0_obj);
    if (self == NULL) {
        *result_out = PyValue_NULL;
        return 1;
    }
    if (nkw != 0 && dict_merge(self, kwargs, 1, NULL) < 0) {
        Py_DECREF(self);
        *result_out = PyValue_NULL;
        return 1;
    }
    *result_out = PyValue_FromObjectSteal(self);
    return 1;
}

static PyValue
frozendict_vectorcall(PyThreadState *tstate, PyObject *type, const PyValue *args,
                      size_t nargsf, PyObject *kwnames)
{
    assert(_PyType_CAST(type)->tp_new == frozendict_new);
    assert(_PyType_CAST(type)->tp_init == PyBaseObject_Type.tp_init);
    assert(PyType_HasFeature(_PyType_CAST(type), Py_TPFLAGS_IMMUTABLETYPE));
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    if (!_PyArg_CheckPositional("frozendict", nargs, 0, 1)) {
        return PyValue_NULL;
    }

    if (nargs == 1 && kwnames == NULL
        && PyValue_IsObject(PyValue_Borrow(args[0]))
        && PyFrozenDict_CheckExact(PyValue_AsKnownObjectBorrow(PyValue_Borrow(args[0])))
        && Py_Is((PyTypeObject*)type, &PyFrozenDict_Type))
    {
        // frozendict(frozendict) returns the same object unmodified
        return PyValue_DUP(args[0]);
    }

    /* gh-151722: Keep the frozendict untracked until it is fully built,
       so a half-built object is never reachable from another thread (using the gc module). */
    PyObject *self = frozendict_new_untracked(_PyType_CAST(type));
    if (self == NULL) {
        return PyValue_NULL;
    }
    if (nargs == 1) {
        if (dict_update_arg_value(self, PyValue_Borrow(args[0])) < 0) {
            Py_DECREF(self);
            return PyValue_NULL;
        }
        args++;
    }
    if (kwnames != NULL) {
        for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(kwnames); i++) {
            if (_PyDict_SetValue_Take2((PyDictObject *)self,
                                       PyValue_DUP(PyTuple_GET_VALUE(kwnames, i)),
                                       PyValue_DUP(PyValue_Borrow(args[i]))) < 0) {
                Py_DECREF(self);
                return PyValue_NULL;
            }
            _PyFinalizerQueue_DrainPending(tstate);
        }
    }

    _PyObject_GC_TRACK(self);
    return PyValue_FromObjectSteal(self);
}

static PyObject *
dict_iter(PyObject *self)
{
    PyDictObject *dict = (PyDictObject *)self;
    return dictiter_new(dict, &PyDictIterKey_Type);
}

PyDoc_STRVAR(dictionary_doc,
"dict() -> new empty dictionary\n"
"dict(mapping) -> new dictionary initialized from a mapping object's\n"
"    (key, value) pairs\n"
"dict(iterable) -> new dictionary initialized as if via:\n"
"    d = {}\n"
"    for k, v in iterable:\n"
"        d[k] = v\n"
"dict(**kwargs) -> new dictionary initialized with the name=value pairs\n"
"    in the keyword argument list.  For example:  dict(one=1, two=2)");

_Py_VALUE_NOTIMPL_RICHCMP(dict_richcompare_value, dict_richcompare)

PyTypeObject PyDict_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "dict",
    sizeof(PyDictObject),
    0,
    dict_dealloc,                               /* tp_dealloc */
    0,                                          /* tp_vectorcall_offset */
    0,                                          /* tp_getattr */
    0,                                          /* tp_setattr */
    0,                                          /* tp_as_async */
    dict_repr,                                  /* tp_repr */
    &dict_as_number,                            /* tp_as_number */
    &dict_as_sequence,                          /* tp_as_sequence */
    &dict_as_mapping,                           /* tp_as_mapping */
    PyObject_HashNotImplemented,                /* tp_hash */
    0,                                          /* tp_call */
    0,                                          /* tp_str */
    PyObject_GenericGetAttr,                    /* tp_getattro */
    0,                                          /* tp_setattro */
    0,                                          /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC |
        Py_TPFLAGS_BASETYPE | Py_TPFLAGS_DICT_SUBCLASS |
        _Py_TPFLAGS_MATCH_SELF | Py_TPFLAGS_MAPPING,  /* tp_flags */
    dictionary_doc,                             /* tp_doc */
    dict_traverse,                              /* tp_traverse */
    dict_tp_clear,                              /* tp_clear */
    dict_richcompare,                           /* tp_richcompare */
    0,                                          /* tp_weaklistoffset */
    dict_iter,                                  /* tp_iter */
    0,                                          /* tp_iternext */
    mapp_methods,                               /* tp_methods */
    0,                                          /* tp_members */
    0,                                          /* tp_getset */
    0,                                          /* tp_base */
    0,                                          /* tp_dict */
    0,                                          /* tp_descr_get */
    0,                                          /* tp_descr_set */
    0,                                          /* tp_dictoffset */
    dict_init,                                  /* tp_init */
    _PyType_AllocNoTrack,                       /* tp_alloc */
    dict_new,                                   /* tp_new */
    PyObject_GC_Del,                            /* tp_free */
    .tp_vectorcall = _PyValue_VectorcallThunk,
    .tp_value_vectorcall = (_Py_valuefunc)dict_vectorcall,
    .tp_version_tag = _Py_TYPE_VERSION_DICT,
    .tp_value = {
        .nb_or = _Py_VALUE_SLOT_INIT(nb_or, dict_or_value),
        .nb_inplace_or = _Py_VALUE_SLOT_INIT(nb_inplace_or, dict_ior_value),
        .subscript = _Py_VALUE_SLOT_INIT(subscript, dict_subscript_value),
        .ass_subscript = _Py_VALUE_SLOT_INIT(ass_subscript,
                                             dict_ass_subscript_value),
        .contains = _Py_VALUE_SLOT_INIT(contains, dict_contains_value),
        .richcompare = _Py_VALUE_SLOT_INIT(richcompare, dict_richcompare_value),
    },
};


int
PyDict_GetItemStringRef(PyObject *v, const char *key, PyObject **result)
{
    PyObject *key_obj = PyUnicode_FromString(key);
    if (key_obj == NULL) {
        *result = NULL;
        return -1;
    }
    int res;
    if (!PyAnyDict_Check(v)) {
        *result = NULL;
        PyErr_BadInternalCall();
        res = -1;
    }
    else {
        res = dict_getitemref_owned(
            v, key_obj, -1, result
            _PyBox_AT_ARG(_PyValue_THUNK_AT(BOX_SITE_DICT)));
    }
    Py_DECREF(key_obj);
    return res;
}

int
(PyDict_SetValueString)(PyObject *v, const char *key, PyValueBorrow item)
{
    PyObject *kv;
    int err;
    kv = PyUnicode_FromString(key);
    if (kv == NULL)
        return -1;
    PyInterpreterState *interp = _PyInterpreterState_GET();
    _PyUnicode_InternImmortal(interp, &kv); /* XXX Should we really? */
    err = PyDict_SetValue(v, _PyValue_FromObjectKnown(kv), item);
    Py_DECREF(kv);
    return err;
}

int
PyDict_SetItemString(PyObject *v, const char *key, PyObject *item)
{
    assert(item != NULL);
    PyValueBorrow val = PyValue_FromObjectBorrow(item);
    int res = PyDict_SetValueString(v, key, val);
    if (res == 0 && _PyBorrow_PinIfInline(item, val) < 0) {
        return -1;
    }
    return res;
}

int
PyDict_DelItemString(PyObject *v, const char *key)
{
    PyObject *kv;
    int err;
    kv = PyUnicode_FromString(key);
    if (kv == NULL)
        return -1;
    err = PyDict_DelValue(v, _PyValue_FromObjectKnown(kv));
    Py_DECREF(kv);
    return err;
}

/* Dictionary iterator types */

typedef _PyDictIterObject dictiterobject;

static PyObject *
dictiter_new(PyDictObject *dict, PyTypeObject *itertype)
{
    Py_ssize_t used;
    dictiterobject *di;
    di = PyObject_GC_New(dictiterobject, itertype);
    if (di == NULL) {
        return NULL;
    }
    di->di_dict = (PyDictObject*)Py_NewRef(dict);
    used = GET_USED(dict);
    di->di_used = used;
    di->len = used;
    di->di_result = NULL;
    if (itertype == &PyDictRevIterKey_Type ||
         itertype == &PyDictRevIterItem_Type ||
         itertype == &PyDictRevIterValue_Type) {
        if (_PyDict_HasSplitTable(dict)) {
            di->di_pos = used - 1;
        }
        else {
            di->di_pos = load_keys_nentries(dict) - 1;
        }
    }
    else {
        di->di_pos = 0;
    }
    _PyObject_GC_TRACK(di);
    return (PyObject *)di;
}

static void
dictiter_dealloc(PyObject *self)
{
    dictiterobject *di = (dictiterobject *)self;
    /* bpo-31095: UnTrack is needed before calling any callbacks */
    _PyObject_GC_UNTRACK(di);
    Py_XDECREF(di->di_dict);
    Py_XDECREF(di->di_result);
    PyObject_GC_Del(di);
}

static int
dictiter_traverse(PyObject *self, visitproc visit, void *arg)
{
    dictiterobject *di = (dictiterobject *)self;
    Py_VISIT(di->di_dict);
    Py_VISIT(di->di_result);
    return 0;
}

static PyObject *
dictiter_len(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    dictiterobject *di = (dictiterobject *)self;
    Py_ssize_t len = 0;
    if (di->di_dict != NULL && di->di_used == GET_USED(di->di_dict))
        len = FT_ATOMIC_LOAD_SSIZE_RELAXED(di->len);
    return PyLong_FromSize_t(len);
}

PyDoc_STRVAR(length_hint_doc,
             "Private method returning an estimate of len(list(it)).");

static PyObject *
dictiter_reduce(PyObject *di, PyObject *Py_UNUSED(ignored));

PyDoc_STRVAR(reduce_doc, "Return state information for pickling.");

static PyMethodDef dictiter_methods[] = {
    {"__length_hint__", dictiter_len,                   METH_NOARGS,
     length_hint_doc},
     {"__reduce__",     dictiter_reduce,                METH_NOARGS,
     reduce_doc},
    {NULL,              NULL}           /* sentinel */
};



static bool acquire_iter_result(PyObject *result);

static Py_NO_INLINE _Py_COLD_FUNCTION int
dictiter_size_changed_err(dictiterobject *di)
{
    PyErr_SetString(PyExc_RuntimeError,
                    "dictionary changed size during iteration");
    di->di_used = -1;
    return -1;
}

static Py_NO_INLINE int
dictiter_exhausted_cold(dictiterobject *di, PyDictObject *d, int status)
{
    if (status < 0) {
        PyErr_SetString(PyExc_RuntimeError,
                        "dictionary keys changed during iteration");
    }
    di->di_dict = NULL;
    _PyObject_XDecRefDraining((PyObject *)d);
    return status;
}

/* Advance di over d: return 1 with the next entry, 0 at the end (where di
 * releases d) or -1 with an exception set. Each iterator type's slot inlines
 * it with its direction and the entry parts it takes constant. */
static inline Py_ALWAYS_INLINE int
dictiter_capture(PyDictObject *d, dictiterobject *di, int reverse,
                  PyValue *out_key, PyValue *out_value)
{
    if (out_key != NULL) {
        *out_key = PyValue_NULL;
    }
    if (out_value != NULL) {
        *out_value = PyValue_NULL;
    }
    if (Py_UNLIKELY(di->di_used != d->ma_used)) {
        return dictiter_size_changed_err(di);
    }
    Py_ssize_t i = di->di_pos;
    PyValueBorrow key = PyValue_Borrow(PyValue_NULL);
    PyValueBorrow value = PyValue_Borrow(PyValue_NULL);
    if (Py_UNLIKELY(_PyDict_HasSplitTable(d))) {
        if (i < 0 || i >= d->ma_used) {
            return dictiter_exhausted_cold(di, d, 0);
        }
        int index = get_index_from_order(d, i);
        if (out_key != NULL) {
            key = _PyValue_PointerBorrow(DK_UNICODE_ENTRIES(d->ma_keys)[index].me_key);
        }
        value = PyValue_Borrow(d->ma_values->values[index]);
        assert(!PyValue_IsNull(value));
    }
    else {
        PyDictKeysObject *dk = d->ma_keys;
        Py_ssize_t n = dk->dk_nentries;
        Py_ssize_t step = reverse ? -1 : 1;
#ifdef Py_GIL_DISABLED
#  define DICTITER_PREFETCH(addr) DICT_PREFETCH_READ(addr)
#else
#  define DICTITER_PREFETCH(addr) DICT_PREFETCH_WRITE(addr)
#endif
        if (DK_IS_UNICODE(dk)) {
            PyDictUnicodeEntry *ep0 = DK_UNICODE_ENTRIES(dk);
            while (i >= 0 && i < n) {
                value = PyValue_Borrow(ep0[i].me_value);
                if (!PyValue_IsNull(value)) {
                    if (out_key != NULL) {
                        key = _PyValue_PointerBorrow(ep0[i].me_key);
                    }
                    if (!reverse && i + 4 < n) {
                        if (out_key != NULL && ep0[i + 4].me_key != NULL) {
                            DICTITER_PREFETCH(ep0[i + 4].me_key);
                        }
                        if (out_value != NULL && PyValue_IsObject(ep0[i + 4].me_value)) {
                            DICTITER_PREFETCH(
                                _PyValue_AsKnownObjectBorrowPointer(ep0[i + 4].me_value));
                        }
                    }
                    break;
                }
                i += step;
            }
        }
        else {
            PyDictKeyEntry *ep0 = DK_ENTRIES(dk);
            while (i >= 0 && i < n) {
                value = PyValue_Borrow(ep0[i].me_value);
                if (!PyValue_IsNull(value)) {
                    if (out_key != NULL) {
                        key = PyValue_Borrow(ep0[i].me_key);
                    }
                    if (!reverse && i + 4 < n) {
                        if (out_key != NULL && PyValue_IsObject(ep0[i + 4].me_key)) {
                            DICTITER_PREFETCH(
                                _PyValue_AsKnownObjectBorrowPointer(ep0[i + 4].me_key));
                        }
                        if (out_value != NULL && PyValue_IsObject(ep0[i + 4].me_value)) {
                            DICTITER_PREFETCH(
                                _PyValue_AsKnownObjectBorrowPointer(ep0[i + 4].me_value));
                        }
                    }
                    break;
                }
                i += step;
            }
        }
#undef DICTITER_PREFETCH
        if (Py_UNLIKELY(i < 0 || i >= n)) {
            return dictiter_exhausted_cold(di, d, 0);
        }
    }
    if (Py_UNLIKELY(di->len == 0)) {
        return dictiter_exhausted_cold(di, d, -1);
    }
    if (out_key != NULL) {
        *out_key = PyValue_DUP(key);
    }
    if (out_value != NULL) {
        *out_value = PyValue_DUP(value);
    }
    di->di_pos = i + (reverse ? -1 : 1);
    di->len--;
    return 1;
}

static PyValue
dictiter_pair(dictiterobject *di, PyValue key, PyValue value)
{
    PyObject *result = di->di_result;
    if (result != NULL && acquire_iter_result(result)) {
        PyTupleObject *pair = (PyTupleObject *)result;
        // a move: replaced below
        PyValue old_key = pair->ob_item[0];
        // a move: replaced below
        PyValue old_value = pair->ob_item[1];
        pair->ob_item[0] = key;
        pair->ob_item[1] = value;
        /* Hash and GC state are part of publication, before either release. */
        _PyTuple_RESET_HASH_CACHE(result);
        _PyObject_ClearNoCountedRefs(result);
        if (!_PyObject_GC_IS_TRACKED(result)) {
            if (_PyGC_ValueMayBeTracked(PyValue_Borrow(key)) ||
                _PyGC_ValueMayBeTracked(PyValue_Borrow(value)))
            {
                _PyObject_GC_TrackAndCount(result);
            }
            else if (!PyValue_RefcountOnObject(key) &&
                     !PyValue_RefcountOnObject(value))
            {
                _PyObject_SetNoCountedRefs(result);
            }
        }
        _PyValue_XCloseDraining(old_key);
        _PyValue_XCloseDraining(old_value);
    }
    else {
        PyObject *fresh = _PyTuple_FromPairTakeValue(key, value);
        if (fresh != NULL && result == NULL) {
            // The first pair is the iterator's result for the next. A
            // loop that unpacks its items never reaches this.
            di->di_result = Py_NewRef(fresh);
        }
        result = fresh;
    }
    if (result == NULL) {
        return PyValue_NULL;
    }
    return PyValue_FromObjectSteal(result);
}

/* The value slot of the six dict iterator types. The reversed iterators
 * run under the dict's critical section, as their object slot did. */
enum { DICTITER_KEYS, DICTITER_VALUES, DICTITER_ITEMS };

static inline Py_ALWAYS_INLINE _PyStatusValue
dictiter_next_value_impl(PyObject *self, dictiterobject *di, PyDictObject *d,
                         int kind, int reverse)
{
    int keys = kind == DICTITER_KEYS;
    int values = kind == DICTITER_VALUES;
    int items = kind == DICTITER_ITEMS;
    PyValue key = PyValue_NULL, value = PyValue_NULL;
    int found = dictiter_capture(d, di, reverse,
                                 keys || items ? &key : NULL,
                                 values || items ? &value : NULL);
    if (found < 0) {
        return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
    }
    if (found == 0) {
        return (_PyStatusValue){PYGEN_RETURN, PyValue_NULL};
    }
    if (items) {
        /* dictiter_pair() returns NULL only when the pair allocation fails,
           with MemoryError set. */
        PyValue pair = dictiter_pair(di, key, value);
        if (PyValue_IsNull(pair)) {
            return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
        }
        return (_PyStatusValue){PYGEN_NEXT, pair};
    }
    return (_PyStatusValue){PYGEN_NEXT, keys ? key : value};
}

/* Each iterator type has its own slot, so its kind is a constant, as in
   upstream's one function per kind. */
static inline Py_ALWAYS_INLINE _PyStatusValue
dictiter_next_value(PyObject *self, int kind, int reverse)
{
    dictiterobject *di = (dictiterobject *)self;
    PyDictObject *d = di->di_dict;
    if (d == NULL) {
        return (_PyStatusValue){PYGEN_RETURN, PyValue_NULL};
    }
    if (!reverse) {
        return dictiter_next_value_impl(self, di, d, kind, 0);
    }
    _PyStatusValue result;
    Py_BEGIN_CRITICAL_SECTION(d);
    result = dictiter_next_value_impl(self, di, d, kind, 1);
    Py_END_CRITICAL_SECTION();
    return result;
}

/* A failed box or pair allocation consumes the entry (see listiter_next()). */
#define DICTITER_NEXT(NAME, KIND, REVERSE) \
    static _PyStatusValue \
    NAME##_value(PyObject *self) \
    { \
        return dictiter_next_value(self, (KIND), (REVERSE)); \
    } \
    _Py_VALUE_THUNK_ITERNEXT(NAME, NAME##_value)

DICTITER_NEXT(dictiter_next_key, DICTITER_KEYS, 0)
DICTITER_NEXT(dictiter_next_val, DICTITER_VALUES, 0)
DICTITER_NEXT(dictiter_next_item, DICTITER_ITEMS, 0)
DICTITER_NEXT(dictreviter_next_key, DICTITER_KEYS, 1)
DICTITER_NEXT(dictreviter_next_val, DICTITER_VALUES, 1)
DICTITER_NEXT(dictreviter_next_item, DICTITER_ITEMS, 1)
#undef DICTITER_NEXT

/* @obj.DictItemsStep: the step of an exact dict item iterator for a loop that
 * unpacks each item: status 0 with the pair (the iterator's own, refilled in
 * place when nothing else holds it), 1 at the end with None, -1 with an
 * exception set (a dict that changed size or keys during the iteration, or a
 * failed pair allocation). */
_PyStatusValue
_PyRop_DictItemsStep(PyValueBorrow iter)
{
    PyObject *self = PyValue_AsKnownObjectBorrow(iter);
    assert(Py_IS_TYPE(self, &PyDictIterItem_Type));
    _PyStatusValue step = dictiter_next_value(self, DICTITER_ITEMS, 0);
    if (step.status == PYGEN_NEXT) {
        return (_PyStatusValue){0, step.value};
    }
    if (step.status == PYGEN_RETURN) {
        return (_PyStatusValue){1, PyValue_None};
    }
    return (_PyStatusValue){-1, PyValue_NULL};
}

PyTypeObject PyDictIterKey_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "dict_keyiterator",                         /* tp_name */
    sizeof(dictiterobject),                     /* tp_basicsize */
    0,                                          /* tp_itemsize */
    /* methods */
    dictiter_dealloc,                           /* tp_dealloc */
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
    dictiter_traverse,                          /* tp_traverse */
    0,                                          /* tp_clear */
    0,                                          /* tp_richcompare */
    0,                                          /* tp_weaklistoffset */
    PyObject_SelfIter,                          /* tp_iter */
    dictiter_next_key,                       /* tp_iternext */
    dictiter_methods,                           /* tp_methods */
    0,
    .tp_value = {
        .iternext = _Py_VALUE_SLOT_INIT(iternext, dictiter_next_key_value),
    },
};


PyTypeObject PyDictIterValue_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "dict_valueiterator",                       /* tp_name */
    sizeof(dictiterobject),                     /* tp_basicsize */
    0,                                          /* tp_itemsize */
    /* methods */
    dictiter_dealloc,                           /* tp_dealloc */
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
    dictiter_traverse,                          /* tp_traverse */
    0,                                          /* tp_clear */
    0,                                          /* tp_richcompare */
    0,                                          /* tp_weaklistoffset */
    PyObject_SelfIter,                          /* tp_iter */
    dictiter_next_val,                       /* tp_iternext */
    dictiter_methods,                           /* tp_methods */
    0,
    .tp_value = {
        .iternext = _Py_VALUE_SLOT_INIT(iternext, dictiter_next_val_value),
    },
};

static bool
acquire_iter_result(PyObject *result)
{
    if (_PyObject_IsUniquelyReferenced(result)) {
        Py_INCREF(result);
        return true;
    }
    return false;
}

PyTypeObject PyDictIterItem_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "dict_itemiterator",                        /* tp_name */
    sizeof(dictiterobject),                     /* tp_basicsize */
    0,                                          /* tp_itemsize */
    /* methods */
    dictiter_dealloc,                           /* tp_dealloc */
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
    dictiter_traverse,                          /* tp_traverse */
    0,                                          /* tp_clear */
    0,                                          /* tp_richcompare */
    0,                                          /* tp_weaklistoffset */
    PyObject_SelfIter,                          /* tp_iter */
    dictiter_next_item,                       /* tp_iternext */
    dictiter_methods,                           /* tp_methods */
    0,
    .tp_value = {
        .iternext = _Py_VALUE_SLOT_INIT(iternext, dictiter_next_item_value),
    },
};


/* dictreviter */

PyTypeObject PyDictRevIterKey_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "dict_reversekeyiterator",
    sizeof(dictiterobject),
    .tp_dealloc = dictiter_dealloc,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,
    .tp_traverse = dictiter_traverse,
    .tp_iter = PyObject_SelfIter,
    .tp_iternext = dictreviter_next_key,
    .tp_value = {
        .iternext = _Py_VALUE_SLOT_INIT(iternext, dictreviter_next_key_value),
    },
    .tp_methods = dictiter_methods
};


/*[clinic input]
dict.__reversed__

Return a reverse iterator over the dict keys.
[clinic start generated code]*/

static PyValue
dict___reversed___impl(PyDictObject *self)
/*[clinic end generated code: output=d26df897111a5a28 input=23210ef3477d8c4d]*/
{
    assert (PyAnyDict_Check(self));
    return _PyValue_FromObjectResult(dictiter_new(self, &PyDictRevIterKey_Type));
}

static PyObject *
dictiter_reduce(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    dictiterobject *di = (dictiterobject *)self;
    /* copy the iterator state; detach di_result so draining tmp never aliases
     * di->di_result and any lazily-allocated tmp.di_result is closed below. */
    dictiterobject tmp = *di;
    tmp.di_result = NULL;
    Py_XINCREF(tmp.di_dict);
    PyObject *list = _PyValue_SequenceList(PyValue_FromObjectBorrow((PyObject*)&tmp));
    Py_XDECREF(tmp.di_result);
    Py_XDECREF(tmp.di_dict);
    if (list == NULL) {
        return NULL;
    }
    return Py_BuildValue("N(N)", _PyEval_GetBuiltin(&_Py_ID(iter)), list);
}

PyTypeObject PyDictRevIterItem_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "dict_reverseitemiterator",
    sizeof(dictiterobject),
    .tp_dealloc = dictiter_dealloc,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,
    .tp_traverse = dictiter_traverse,
    .tp_iter = PyObject_SelfIter,
    .tp_iternext = dictreviter_next_item,
    .tp_value = {
        .iternext = _Py_VALUE_SLOT_INIT(iternext, dictreviter_next_item_value),
    },
    .tp_methods = dictiter_methods
};

PyTypeObject PyDictRevIterValue_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "dict_reversevalueiterator",
    sizeof(dictiterobject),
    .tp_dealloc = dictiter_dealloc,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,
    .tp_traverse = dictiter_traverse,
    .tp_iter = PyObject_SelfIter,
    .tp_iternext = dictreviter_next_val,
    .tp_value = {
        .iternext = _Py_VALUE_SLOT_INIT(iternext, dictreviter_next_val_value),
    },
    .tp_methods = dictiter_methods
};

/***********************************************/
/* View objects for keys(), items(), values(). */
/***********************************************/

/* The instance lay-out is the same for all three; but the type differs. */

static void
dictview_dealloc(PyObject *self)
{
    _PyDictViewObject *dv = (_PyDictViewObject *)self;
    /* bpo-31095: UnTrack is needed before calling any callbacks */
    _PyObject_GC_UNTRACK(dv);
    Py_XDECREF(dv->dv_dict);
    PyObject_GC_Del(dv);
}

static int
dictview_traverse(PyObject *self, visitproc visit, void *arg)
{
    _PyDictViewObject *dv = (_PyDictViewObject *)self;
    Py_VISIT(dv->dv_dict);
    return 0;
}

static Py_ssize_t
dictview_len(PyObject *self)
{
    _PyDictViewObject *dv = (_PyDictViewObject *)self;
    Py_ssize_t len = 0;
    if (dv->dv_dict != NULL)
        len = GET_USED(dv->dv_dict);
    return len;
}

PyObject *
_PyDictView_New(PyObject *dict, PyTypeObject *type)
{
    _PyDictViewObject *dv;
    if (dict == NULL) {
        PyErr_BadInternalCall();
        return NULL;
    }
    if (!PyAnyDict_Check(dict)) {
        /* XXX Get rid of this restriction later */
        PyErr_Format(PyExc_TypeError,
                     "%s() requires a dict argument, not '%s'",
                     type->tp_name, Py_TYPE(dict)->tp_name);
        return NULL;
    }
    dv = PyObject_GC_New(_PyDictViewObject, type);
    if (dv == NULL)
        return NULL;
    dv->dv_dict = (PyDictObject *)Py_NewRef(dict);
    _PyObject_GC_TRACK(dv);
    return (PyObject *)dv;
}

static PyObject *
dictview_mapping(PyObject *view, void *Py_UNUSED(ignored)) {
    assert(view != NULL);
    assert(PyDictKeys_Check(view)
           || PyDictValues_Check(view)
           || PyDictItems_Check(view));
    PyObject *mapping = (PyObject *)((_PyDictViewObject *)view)->dv_dict;
    return PyDictProxy_New(mapping);
}

static PyGetSetDef dictview_getset[] = {
    {"mapping", dictview_mapping, NULL,
     PyDoc_STR("dictionary that this view refers to"), NULL},
    {0}
};

/* TODO(guido): The views objects are not complete:

 * support more set operations
 * support arbitrary mappings?
   - either these should be static or exported in dictobject.h
   - if public then they should probably be in builtins
*/

/* Return 1 if self is a subset of other, iterating over self;
   0 if not; -1 if an error occurred. */
static int
all_contained_in(PyObject *self, PyObject *other)
{
    PyObject *iter = _PyValue_GetIter(PyValue_FromObjectBorrow(self));
    int ok = 1;

    if (iter == NULL)
        return -1;
    for (;;) {
        PyObject *next = PyIter_Next(iter);
        if (next == NULL) {
            if (PyErr_Occurred())
                ok = -1;
            break;
        }
        ok = _PyValue_Contains(PyValue_FromObjectBorrow(other), PyValue_FromObjectBorrow(next));
        _PyObject_DecRefDraining(next);
        if (ok <= 0)
            break;
    }
    _PyObject_DecRefDraining(iter);
    return ok;
}

static PyObject *
dictview_richcompare(PyObject *self, PyObject *other, int op)
{
    Py_ssize_t len_self, len_other;
    int ok;
    PyObject *result;

    assert(self != NULL);
    assert(PyDictViewSet_Check(self));
    assert(other != NULL);

    if (!PyAnySet_Check(other) && !PyDictViewSet_Check(other))
        Py_RETURN_NOTIMPLEMENTED;

    len_self = _PyValue_Size(PyValue_FromObjectBorrow(self));
    if (len_self < 0)
        return NULL;
    len_other = _PyValue_Size(PyValue_FromObjectBorrow(other));
    if (len_other < 0)
        return NULL;

    ok = 0;
    switch(op) {

    case Py_NE:
    case Py_EQ:
        if (len_self == len_other)
            ok = all_contained_in(self, other);
        if (op == Py_NE && ok >= 0)
            ok = !ok;
        break;

    case Py_LT:
        if (len_self < len_other)
            ok = all_contained_in(self, other);
        break;

      case Py_LE:
          if (len_self <= len_other)
              ok = all_contained_in(self, other);
          break;

    case Py_GT:
        if (len_self > len_other)
            ok = all_contained_in(other, self);
        break;

    case Py_GE:
        if (len_self >= len_other)
            ok = all_contained_in(other, self);
        break;

    }
    if (ok < 0)
        return NULL;
    result = ok ? Py_True : Py_False;
    return Py_NewRef(result);
}

static PyObject *
dictview_repr(PyObject *self)
{
    _PyDictViewObject *dv = (_PyDictViewObject *)self;
    PyObject *seq;
    PyObject *result = NULL;
    Py_ssize_t rc;

    rc = Py_ReprEnter((PyObject *)dv);
    if (rc != 0) {
        return rc > 0 ? PyUnicode_FromString("...") : NULL;
    }
    seq = _PyValue_SequenceList(_PyValue_FromObjectKnown((PyObject *)dv));
    if (seq == NULL) {
        goto Done;
    }
    result = PyUnicode_FromFormat("%s(%R)", Py_TYPE(dv)->tp_name, seq);
    Py_DECREF(seq);

Done:
    Py_ReprLeave((PyObject *)dv);
    return result;
}

/*** dict_keys ***/

static PyObject *
dictkeys_iter(PyObject *self)
{
    _PyDictViewObject *dv = (_PyDictViewObject *)self;
    if (dv->dv_dict == NULL) {
        Py_RETURN_NONE;
    }
    return dictiter_new(dv->dv_dict, &PyDictIterKey_Type);
}

static int
dictkeys_contains_value(PyObject *self, PyValueBorrow obj)
{
    _PyDictViewObject *dv = (_PyDictViewObject *)self;
    if (dv->dv_dict == NULL)
        return 0;
    return dict_contains_value((PyObject *)dv->dv_dict, obj);
}
_Py_VALUE_THUNK_CONTAINS(dictkeys_contains, dictkeys_contains_value)

static PySequenceMethods dictkeys_as_sequence = {
    dictview_len,                       /* sq_length */
    0,                                  /* sq_concat */
    0,                                  /* sq_repeat */
    0,                                  /* sq_item */
    0,                                  /* sq_slice */
    0,                                  /* sq_ass_item */
    0,                                  /* sq_ass_slice */
    dictkeys_contains,                  /* sq_contains */
};

// Create a set object from dictviews object.
// Returns a new reference.
// This utility function is used by set operations.
static PyObject*
dictviews_to_set(PyObject *self)
{
    PyObject *left = self;
    if (PyDictKeys_Check(self)) {
        // PySet_New() has fast path for the dict object.
        PyObject *dict = (PyObject *)((_PyDictViewObject *)self)->dv_dict;
        if (PyAnyDict_CheckExact(dict)) {
            left = dict;
        }
    }
    return PySet_New(left);
}

static PyObject*
dictviews_sub(PyObject *self, PyObject *other)
{
    PyObject *result = dictviews_to_set(self);
    if (result == NULL) {
        return NULL;
    }

    PyObject *tmp = PyObject_CallMethodOneArg(
            result, &_Py_ID(difference_update), other);
    if (tmp == NULL) {
        Py_DECREF(result);
        return NULL;
    }

    Py_DECREF(tmp);
    return result;
}

static int
dictitems_contains(PyObject *dv, PyObject *obj);

PyObject *
_PyDictView_Intersect(PyObject* self, PyObject *other)
{
    PyObject *result;
    PyObject *it;
    PyObject *key;
    Py_ssize_t len_self;
    int rv;
    objobjproc dict_contains;

    /* Python interpreter swaps parameters when dict view
       is on right side of & */
    if (!PyDictViewSet_Check(self)) {
        PyObject *tmp = other;
        other = self;
        self = tmp;
    }

    len_self = dictview_len(self);

    /* if other is a set and self is smaller than other,
       reuse set intersection logic */
    if (PySet_CheckExact(other) && len_self <= _PyValue_Size(PyValue_FromObjectBorrow(other))) {
        return PyObject_CallMethodObjArgs(
                other, &_Py_ID(intersection), self, NULL);
    }

    /* if other is another dict view, and it is bigger than self,
       swap them */
    if (PyDictViewSet_Check(other)) {
        Py_ssize_t len_other = dictview_len(other);
        if (len_other > len_self) {
            PyObject *tmp = other;
            other = self;
            self = tmp;
        }
    }

    /* at this point, two things should be true
       1. self is a dictview
       2. if other is a dictview then it is smaller than self */
    result = PySet_New(NULL);
    if (result == NULL)
        return NULL;

    it = _PyValue_GetIter(PyValue_FromObjectBorrow(other));
    if (it == NULL) {
        Py_DECREF(result);
        return NULL;
    }

    if (PyDictKeys_Check(self)) {
        dict_contains = dictkeys_contains;
    }
    /* else PyDictItems_Check(self) */
    else {
        dict_contains = dictitems_contains;
    }

    while ((key = PyIter_Next(it)) != NULL) {
        rv = dict_contains(self, key);
        if (rv < 0) {
            goto error;
        }
        if (rv) {
            if (PySet_AddValue(result, PyValue_FromObjectBorrow(key))) {
                goto error;
            }
        }
        _PyObject_DecRefDraining(key);
    }
    _PyObject_DecRefDraining(it);
    if (PyErr_Occurred()) {
        _PyObject_DecRefDraining(result);
        return NULL;
    }
    return result;

error:
    _PyObject_DecRefDraining(it);
    _PyObject_DecRefDraining(result);
    _PyObject_DecRefDraining(key);
    return NULL;
}

static PyObject*
dictviews_or(PyObject* self, PyObject *other)
{
    PyObject *result = dictviews_to_set(self);
    if (result == NULL) {
        return NULL;
    }

    if (_PySet_Update(result, other) < 0) {
        Py_DECREF(result);
        return NULL;
    }
    return result;
}

static PyObject *
dictitems_xor_lock_held(PyObject *d1, PyObject *d2)
{
    ASSERT_DICT_LOCKED(d1);
    ASSERT_DICT_LOCKED(d2);
    PyObject *temp_dict = copy_lock_held_untracked(d1, 0);
    if (temp_dict == NULL) {
        return NULL;
    }
    if (!_PyObject_GC_IS_TRACKED(temp_dict)) {
        _PyObject_GC_TRACK(temp_dict);
    }
    PyObject *result_set = PySet_New(NULL);
    if (result_set == NULL) {
        Py_XDECREF(temp_dict);
        return NULL;
    }
    PyValue key = PyValue_NULL, val1 = PyValue_NULL, val2 = PyValue_NULL;
    Py_ssize_t pos = 0;
    Py_hash_t hash;
    int found;
    while ((found = _PyDict_NextValue((PyDictObject *)d2, &pos, &key, &val2, &hash)) > 0) {
        int present = _PyDict_GetValue_KnownHash((PyDictObject *)temp_dict, key, hash, &val1);
        if (present < 0) {
            goto error;
        }
        int to_delete = present ? _PyValue_RichCompareBool(val1, val2, Py_EQ) : 0;
        PyValue_XCLOSE(val1);
        val1 = PyValue_NULL;
        if (to_delete < 0) {
            goto error;
        }
        if (to_delete) {
            PyValue_XCLOSE(val2);
            val2 = PyValue_NULL;
            if (delvalue_knownhash_lock_held((PyDictObject *)temp_dict, key, hash) < 0) {
                goto error;
            }
            PyValue_XCLOSE(key);
            key = PyValue_NULL;
        }
        else {
            PyObject *pair = _PyTuple_FromPairTakeValue(key, val2);
            key = val2 = PyValue_NULL;
            if (pair == NULL) {
                goto error;
            }
            if (_PySet_AddValueTakeRef((PySetObject *)result_set,
                                     PyValue_FromObjectSteal(pair)) < 0)
            {
                goto error;
            }
        }
    }
    if (found < 0) {
        goto error;
    }
    PyObject *remaining_pairs = PyObject_CallMethodNoArgs(temp_dict, &_Py_ID(items));
    if (remaining_pairs == NULL) {
        goto error;
    }
    int status = _PySet_Update(result_set, remaining_pairs);
    Py_XDECREF(remaining_pairs);
    if (status < 0) {
        goto error;
    }
    Py_XDECREF(temp_dict);
    return result_set;
error:
    PyValue_XCLOSE(key);
    PyValue_XCLOSE(val1);
    PyValue_XCLOSE(val2);
    Py_XDECREF(temp_dict);
    Py_XDECREF(result_set);
    return NULL;
}

static PyObject *
dictitems_xor(PyObject *self, PyObject *other)
{
    assert(PyDictItems_Check(self));
    assert(PyDictItems_Check(other));
    PyObject *d1 = (PyObject *)((_PyDictViewObject *)self)->dv_dict;
    PyObject *d2 = (PyObject *)((_PyDictViewObject *)other)->dv_dict;

    PyObject *res;
    Py_BEGIN_CRITICAL_SECTION2(d1, d2);
    res = dictitems_xor_lock_held(d1, d2);
    Py_END_CRITICAL_SECTION2();

    return res;
}

static PyObject*
dictviews_xor(PyObject* self, PyObject *other)
{
    if (PyDictItems_Check(self) && PyDictItems_Check(other)) {
        return dictitems_xor(self, other);
    }
    PyObject *result = dictviews_to_set(self);
    if (result == NULL) {
        return NULL;
    }

    PyObject *tmp = PyObject_CallMethodOneArg(
            result, &_Py_ID(symmetric_difference_update), other);
    if (tmp == NULL) {
        Py_DECREF(result);
        return NULL;
    }

    Py_DECREF(tmp);
    return result;
}

static PyNumberMethods dictviews_as_number = {
    0,                                  /*nb_add*/
    dictviews_sub,                      /*nb_subtract*/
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
    _PyDictView_Intersect,              /*nb_and*/
    dictviews_xor,                      /*nb_xor*/
    dictviews_or,                       /*nb_or*/
};

static PyObject*
dictviews_isdisjoint(PyObject *self, PyObject *other)
{
    PyObject *it;
    PyObject *item = NULL;

    if (self == other) {
        if (dictview_len(self) == 0)
            Py_RETURN_TRUE;
        else
            Py_RETURN_FALSE;
    }

    /* Iterate over the shorter object (only if other is a set,
     * because PySequence_Contains may be expensive otherwise): */
    if (PyAnySet_Check(other) || PyDictViewSet_Check(other)) {
        Py_ssize_t len_self = dictview_len(self);
        Py_ssize_t len_other = _PyValue_Size(PyValue_FromObjectBorrow(other));
        if (len_other == -1)
            return NULL;

        if ((len_other > len_self)) {
            PyObject *tmp = other;
            other = self;
            self = tmp;
        }
    }

    it = _PyValue_GetIter(PyValue_FromObjectBorrow(other));
    if (it == NULL)
        return NULL;

    while ((item = PyIter_Next(it)) != NULL) {
        int contains = _PyValue_Contains(PyValue_FromObjectBorrow(self), PyValue_FromObjectBorrow(item));
        _PyObject_DecRefDraining(item);
        if (contains == -1) {
            _PyObject_DecRefDraining(it);
            return NULL;
        }

        if (contains) {
            _PyObject_DecRefDraining(it);
            Py_RETURN_FALSE;
        }
    }
    _PyObject_DecRefDraining(it);
    if (PyErr_Occurred())
        return NULL; /* PyIter_Next raised an exception. */
    Py_RETURN_TRUE;
}

PyDoc_STRVAR(isdisjoint_doc,
"Return True if the view and the given iterable have a null intersection.");

static PyObject* dictkeys_reversed(PyObject *dv, PyObject *Py_UNUSED(ignored));

PyDoc_STRVAR(reversed_keys_doc,
"Return a reverse iterator over the dict keys.");

static PyMethodDef dictkeys_methods[] = {
    {"isdisjoint",      dictviews_isdisjoint,           METH_O,
     isdisjoint_doc},
    {"__reversed__",    dictkeys_reversed,              METH_NOARGS,
     reversed_keys_doc},
    {NULL,              NULL}           /* sentinel */
};

_Py_VALUE_NOTIMPL_RICHCMP(dictview_richcompare_value, dictview_richcompare)

PyTypeObject PyDictKeys_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "dict_keys",                                /* tp_name */
    sizeof(_PyDictViewObject),                  /* tp_basicsize */
    0,                                          /* tp_itemsize */
    /* methods */
    dictview_dealloc,                           /* tp_dealloc */
    0,                                          /* tp_vectorcall_offset */
    0,                                          /* tp_getattr */
    0,                                          /* tp_setattr */
    0,                                          /* tp_as_async */
    dictview_repr,                              /* tp_repr */
    &dictviews_as_number,                       /* tp_as_number */
    &dictkeys_as_sequence,                      /* tp_as_sequence */
    0,                                          /* tp_as_mapping */
    0,                                          /* tp_hash */
    0,                                          /* tp_call */
    0,                                          /* tp_str */
    PyObject_GenericGetAttr,                    /* tp_getattro */
    0,                                          /* tp_setattro */
    0,                                          /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,/* tp_flags */
    0,                                          /* tp_doc */
    dictview_traverse,                          /* tp_traverse */
    0,                                          /* tp_clear */
    dictview_richcompare,                       /* tp_richcompare */
    0,                                          /* tp_weaklistoffset */
    dictkeys_iter,                              /* tp_iter */
    0,                                          /* tp_iternext */
    dictkeys_methods,                           /* tp_methods */
    .tp_getset = dictview_getset,
    .tp_value = {
        .richcompare = _Py_VALUE_SLOT_INIT(richcompare, dictview_richcompare_value),
        .contains = _Py_VALUE_SLOT_INIT(contains, dictkeys_contains_value),
    },
};

/*[clinic input]
dict.keys

Return a set-like object providing a view on the dict's keys.
[clinic start generated code]*/

static PyValue
dict_keys_impl(PyDictObject *self)
/*[clinic end generated code: output=9d9e6484a19538fd input=42f48a7a771212a7]*/
{
    return _PyValue_FromObjectResult(_PyDictView_New((PyObject *)self, &PyDictKeys_Type));
}

static PyObject *
dictkeys_reversed(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    _PyDictViewObject *dv = (_PyDictViewObject *)self;
    if (dv->dv_dict == NULL) {
        Py_RETURN_NONE;
    }
    return dictiter_new(dv->dv_dict, &PyDictRevIterKey_Type);
}

/*** dict_items ***/

static PyObject *
dictitems_iter(PyObject *self)
{
    _PyDictViewObject *dv = (_PyDictViewObject *)self;
    if (dv->dv_dict == NULL) {
        Py_RETURN_NONE;
    }
    return dictiter_new(dv->dv_dict, &PyDictIterItem_Type);
}

static int
dictitems_contains_value(PyObject *self, PyValueBorrow obj)
{
    _PyDictViewObject *dv = (_PyDictViewObject *)self;
    if (dv->dv_dict == NULL || !PyValue_IsObject(obj)) {
        return 0;
    }
    PyObject *item = PyValue_AsKnownObjectBorrow(obj);
    if (!PyTuple_Check(item) || PyTuple_GET_SIZE(item) != 2) {
        return 0;
    }
    /* The caller owns the view and the tuple; the view's dictionary and the
     * tuple's items stay in place for the call, as upstream. */
    PyObject *dict = (PyObject *)dv->dv_dict;
    PyValueBorrow key = PyValue_Borrow(PyTuple_GET_VALUE(item, 0));
    PyValueBorrow value = PyValue_Borrow(PyTuple_GET_VALUE(item, 1));
    PyValue found = PyValue_NULL;
    Py_hash_t hash = dict_fast_value_hash(key);
    int result = -1;
    if (hash != -1) {
        result = _PyDict_GetValue_KnownHash((PyDictObject *)dict, key, hash, &found);
        if (result == 1) {
            result = _PyValue_RichCompareBool(found, value, Py_EQ);
        }
    }
    else if (PyValue_IsObject(key)) {
        dict_unhashable_type(dict, PyValue_AsKnownObjectBorrow(key));
    }
    PyValue_XCLOSE(found);
    return result;
}
_Py_VALUE_THUNK_CONTAINS(dictitems_contains, dictitems_contains_value)


static PySequenceMethods dictitems_as_sequence = {
    dictview_len,                       /* sq_length */
    0,                                  /* sq_concat */
    0,                                  /* sq_repeat */
    0,                                  /* sq_item */
    0,                                  /* sq_slice */
    0,                                  /* sq_ass_item */
    0,                                  /* sq_ass_slice */
    dictitems_contains,                 /* sq_contains */
};

static PyObject* dictitems_reversed(PyObject *dv, PyObject *Py_UNUSED(ignored));

PyDoc_STRVAR(reversed_items_doc,
"Return a reverse iterator over the dict items.");

static PyMethodDef dictitems_methods[] = {
    {"isdisjoint",      dictviews_isdisjoint,           METH_O,
     isdisjoint_doc},
    {"__reversed__",    dictitems_reversed,             METH_NOARGS,
     reversed_items_doc},
    {NULL,              NULL}           /* sentinel */
};

PyTypeObject PyDictItems_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "dict_items",                               /* tp_name */
    sizeof(_PyDictViewObject),                  /* tp_basicsize */
    0,                                          /* tp_itemsize */
    /* methods */
    dictview_dealloc,                           /* tp_dealloc */
    0,                                          /* tp_vectorcall_offset */
    0,                                          /* tp_getattr */
    0,                                          /* tp_setattr */
    0,                                          /* tp_as_async */
    dictview_repr,                              /* tp_repr */
    &dictviews_as_number,                       /* tp_as_number */
    &dictitems_as_sequence,                     /* tp_as_sequence */
    0,                                          /* tp_as_mapping */
    0,                                          /* tp_hash */
    0,                                          /* tp_call */
    0,                                          /* tp_str */
    PyObject_GenericGetAttr,                    /* tp_getattro */
    0,                                          /* tp_setattro */
    0,                                          /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,/* tp_flags */
    0,                                          /* tp_doc */
    dictview_traverse,                          /* tp_traverse */
    0,                                          /* tp_clear */
    dictview_richcompare,                       /* tp_richcompare */
    0,                                          /* tp_weaklistoffset */
    dictitems_iter,                             /* tp_iter */
    0,                                          /* tp_iternext */
    dictitems_methods,                          /* tp_methods */
    .tp_getset = dictview_getset,
    .tp_value = {
        .richcompare = _Py_VALUE_SLOT_INIT(richcompare, dictview_richcompare_value),
        .contains = _Py_VALUE_SLOT_INIT(contains, dictitems_contains_value),
    },
};

/*[clinic input]
dict.items

Return a set-like object providing a view on the dict's items.
[clinic start generated code]*/

static PyValue
dict_items_impl(PyDictObject *self)
/*[clinic end generated code: output=aa7dd632a434e260 input=87c822872eb71f5a]*/
{
    return _PyValue_FromObjectResult(_PyDictView_New((PyObject *)self, &PyDictItems_Type));
}

static PyObject *
dictitems_reversed(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    _PyDictViewObject *dv = (_PyDictViewObject *)self;
    if (dv->dv_dict == NULL) {
        Py_RETURN_NONE;
    }
    return dictiter_new(dv->dv_dict, &PyDictRevIterItem_Type);
}

/*** dict_values ***/

static PyObject *
dictvalues_iter(PyObject *self)
{
    _PyDictViewObject *dv = (_PyDictViewObject *)self;
    if (dv->dv_dict == NULL) {
        Py_RETURN_NONE;
    }
    return dictiter_new(dv->dv_dict, &PyDictIterValue_Type);
}

static PySequenceMethods dictvalues_as_sequence = {
    dictview_len,                       /* sq_length */
    0,                                  /* sq_concat */
    0,                                  /* sq_repeat */
    0,                                  /* sq_item */
    0,                                  /* sq_slice */
    0,                                  /* sq_ass_item */
    0,                                  /* sq_ass_slice */
    0,                                  /* sq_contains */
};

static PyObject* dictvalues_reversed(PyObject *dv, PyObject *Py_UNUSED(ignored));

PyDoc_STRVAR(reversed_values_doc,
"Return a reverse iterator over the dict values.");

static PyMethodDef dictvalues_methods[] = {
    {"__reversed__",    dictvalues_reversed,            METH_NOARGS,
     reversed_values_doc},
    {NULL,              NULL}           /* sentinel */
};

PyTypeObject PyDictValues_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "dict_values",                              /* tp_name */
    sizeof(_PyDictViewObject),                  /* tp_basicsize */
    0,                                          /* tp_itemsize */
    /* methods */
    dictview_dealloc,                           /* tp_dealloc */
    0,                                          /* tp_vectorcall_offset */
    0,                                          /* tp_getattr */
    0,                                          /* tp_setattr */
    0,                                          /* tp_as_async */
    dictview_repr,                              /* tp_repr */
    0,                                          /* tp_as_number */
    &dictvalues_as_sequence,                    /* tp_as_sequence */
    0,                                          /* tp_as_mapping */
    0,                                          /* tp_hash */
    0,                                          /* tp_call */
    0,                                          /* tp_str */
    PyObject_GenericGetAttr,                    /* tp_getattro */
    0,                                          /* tp_setattro */
    0,                                          /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,/* tp_flags */
    0,                                          /* tp_doc */
    dictview_traverse,                          /* tp_traverse */
    0,                                          /* tp_clear */
    0,                                          /* tp_richcompare */
    0,                                          /* tp_weaklistoffset */
    dictvalues_iter,                            /* tp_iter */
    0,                                          /* tp_iternext */
    dictvalues_methods,                         /* tp_methods */
    .tp_getset = dictview_getset,
};

/*[clinic input]
dict.values

Return an object providing a view on the dict's values.
[clinic start generated code]*/

static PyValue
dict_values_impl(PyDictObject *self)
/*[clinic end generated code: output=deac5c3698afa626 input=b46944f85493b230]*/
{
    return _PyValue_FromObjectResult(_PyDictView_New((PyObject *)self, &PyDictValues_Type));
}

static PyObject *
dictvalues_reversed(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    _PyDictViewObject *dv = (_PyDictViewObject *)self;
    if (dv->dv_dict == NULL) {
        Py_RETURN_NONE;
    }
    return dictiter_new(dv->dv_dict, &PyDictRevIterValue_Type);
}


#ifdef Py_SHAPES

#define SHAPES_INITIAL_CAPACITY 4

static _PyTypeShapes *
new_type_shapes(void)
{
    _PyTypeShapes *shapes = PyMem_Malloc(
        sizeof(_PyTypeShapes) + SHAPES_INITIAL_CAPACITY * sizeof(_PyShape));
    if (shapes == NULL) {
        return NULL;
    }
    shapes->nshapes = 1;
    shapes->capacity = SHAPES_INITIAL_CAPACITY;
    shapes->shapes[_Py_SHAPE_ROOT] = (_PyShape){
        .present = 0, .parent = _Py_SHAPE_NONE, .slot = 0,
    };
    return shapes;
}

uint8_t
_PyShape_Add(PyTypeObject *tp, uint8_t from, Py_ssize_t slot)
{
    struct _instancekeysobject *shared_keys = _PyDictKeys_AsSharedKeys(CACHED_KEYS(tp));
    _PyTypeShapes *shapes = shared_keys->dsk_shapes;
    assert(from < shapes->nshapes);
    assert(0 <= slot && slot < SHARED_KEYS_MAX_SIZE);
    assert(!_PyShape_HasSlot(tp, from, slot));
    // A shape is always added after its parent.
    for (int i = from + 1; i < shapes->nshapes; i++) {
        _PyShape *s = &shapes->shapes[i];
        if (s->parent == from && s->slot == slot) {
            return (uint8_t)i;
        }
    }
    if (shapes->nshapes == _Py_SHAPE_MAX_PER_TYPE) {
        return _Py_SHAPE_NONE;
    }
    if (shapes->nshapes == shapes->capacity) {
        int capacity = Py_MIN(2 * shapes->capacity, _Py_SHAPE_MAX_PER_TYPE);
        shapes = PyMem_Realloc(
            shapes, sizeof(_PyTypeShapes) + capacity * sizeof(_PyShape));
        if (shapes == NULL) {
            return _Py_SHAPE_NONE;
        }
        shapes->capacity = (uint8_t)capacity;
        shared_keys->dsk_shapes = shapes;
    }
    _PyShape *parent = &shapes->shapes[from];
    uint8_t index = shapes->nshapes++;
    shapes->shapes[index] = (_PyShape){
        .present = parent->present | (1u << slot), .parent = from,
        .slot = (uint8_t)slot,
    };
    return index;
}

#ifndef NDEBUG
static int
shape_matches_order(PyTypeObject *tp, PyDictValues *values)
{
    if (values->shape == _Py_SHAPE_NONE) {
        return 1;
    }
    if (values->embedded) {
        return values->shape == values->order_shape && !values->order_has_holes;
    }
    _PyTypeShapes *shapes = _PyType_Shapes(tp);
    uint8_t *order = get_insertion_order_array(values);
    uint8_t shape = values->shape;
    for (int i = values->size - 1; i >= 0; i--) {
        if (shape == _Py_SHAPE_NONE || shapes->shapes[shape].slot != order[i]) {
            return 0;
        }
        shape = shapes->shapes[shape].parent;
    }
    return shape == _Py_SHAPE_ROOT;
}
#endif

static void
shape_after_delete_from_order(PyTypeObject *tp, PyDictValues *values,
                              const uint8_t *order, int old_len,
                              Py_ssize_t deleted_ix)
{
    if (values->size == 0) {
        values->shape = _Py_SHAPE_ROOT;
        values->order_shape = _Py_SHAPE_ROOT;
        values->order_has_holes = 0;
        return;
    }
    if (values->shape == _Py_SHAPE_NONE) {
        values->order_has_holes = 1;
        return;
    }
    uint8_t shape = _Py_SHAPE_ROOT;
    for (int i = 0; i < old_len && shape != _Py_SHAPE_NONE; i++) {
        if (order[i] != deleted_ix) {
            shape = _PyShape_Add(tp, shape, order[i]);
        }
    }
    if (shape != _Py_SHAPE_NONE) {
        values->shape = shape;
        values->order_shape = shape;
        values->order_has_holes = 0;
    }
    else {
        values->shape = _Py_SHAPE_NONE;
        values->order_has_holes = 1;
    }
    assert(shape_matches_order(tp, values));
}

#else

static inline void
shape_after_delete(PyTypeObject *tp, PyDictValues *values)
{
}

#endif  /* Py_SHAPES */

/* Returns NULL if cannot allocate a new PyDictKeysObject,
   but does not set an error */
PyDictKeysObject *
_PyDict_NewKeysForClass(PyHeapTypeObject *cls)
{
    int log2_bytes = get_log2_bytes(NEXT_LOG2_SHARED_KEYS_MAX_SIZE);
    Py_ssize_t usable = USABLE_FRACTION((size_t)1 << NEXT_LOG2_SHARED_KEYS_MAX_SIZE);
    struct _instancekeysobject *shared = PyMem_Malloc(sizeof(*shared) +
        ((size_t)1 << log2_bytes) + sizeof(PyDictUnicodeEntry) * usable);
    PyDictKeysObject *keys = NULL;
    PyValue attrs = PyValue_NULL;
    if (shared == NULL) {
        goto done;
    }
    shared->dsk_owning_type = (PyTypeObject *)cls;
    shared->dsk_slack_countdown = 512;
#ifdef Py_SHAPES
    shared->dsk_shapes = NULL;
    if (cls->ht_type.tp_itemsize == 0) {
        shared->dsk_shapes = new_type_shapes();
        if (shared->dsk_shapes == NULL) {
            PyMem_Free(shared);
            goto done;
        }
    }
#endif
    keys = &shared->dsk_keys;
    init_keys_object(keys, NEXT_LOG2_SHARED_KEYS_MAX_SIZE, log2_bytes,
                     DICT_KEYS_SPLIT, SHARED_KEYS_MAX_SIZE, sizeof(PyDictUnicodeEntry));
    if (cls->ht_type.tp_dict != NULL) {
        Py_hash_t hash = _PyValue_Hash(_PyValue_FromObjectKnown(&_Py_ID(__static_attributes__)));
        int found = hash == -1 ? -1 : _PyDict_GetValue_KnownHash(
            (PyDictObject *)cls->ht_type.tp_dict, PyValue_FromObjectBorrow(&_Py_ID(__static_attributes__)),
            hash, &attrs);
        if (found < 0) {
            if (PyErr_ExceptionMatches(PyExc_KeyError)) {
                PyErr_Clear();
            }
            else if (PyErr_Occurred()) {
                PyErr_FormatUnraisable(
                    "Exception ignored in PyDict_GetItem(); "
                    "consider using PyDict_GetItemRef() or PyDict_GetItemWithError()");
            }
            attrs = PyValue_NULL;
            goto done;
        }
        if (found && PyValue_IsObject(attrs) &&
            PyTuple_Check(PyValue_AsKnownObjectBorrow(attrs))) {
            PyObject *tuple = PyValue_AsKnownObjectBorrow(attrs);
            for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(tuple); i++) {
                PyValue key = _PyTuple_GetValue(tuple, i);
                if (!PyValue_IsNull(key) && value_is_exact_unicode(key)) {
                    PyObject *name = PyValue_AsKnownObjectBorrow(key);
                    Py_hash_t key_hash = _PyValue_Hash(PyValue_FromObjectBorrow(name));
                    if (key_hash == -1) {
                        PyErr_Clear();
                        PyValue_XCLOSE(key);
                        continue;
                    }
                    Py_ssize_t ix = insert_split_key(keys, name, key_hash);
                    PyValue_XCLOSE(key);
                    if (ix == DKIX_EMPTY) {
                        break;
                    }
                }
                else {
                    PyValue_XCLOSE(key);
                }
            }
        }
    }
done:
    PyValue_XCLOSE(attrs);
    if (keys == NULL) {
        /* This optional metadata constructor reports failure by NULL
         * without an exception, as upstream's does. */
        PyErr_Clear();
    }
    return keys;
}

/* Visit the keys of a class's shared keys object, which instances with
   inline values use without a dict; for the tracing collector. */
int
_PyDict_TraverseKeysForClass(PyHeapTypeObject *cls, visitproc visit, void *arg)
{
    PyDictKeysObject *keys = cls->ht_cached_keys;
    if (keys == NULL) {
        return 0;
    }
    assert(DK_IS_UNICODE(keys));
    PyDictUnicodeEntry *entries = DK_UNICODE_ENTRIES(keys);
    Py_ssize_t n = keys->dk_nentries;
    for (Py_ssize_t i = 0; i < n; i++) {
        _Py_VISIT_ATOMIC(entries[i].me_key);
    }
    return 0;
}

void
_PyDict_RemoveKeysForClass(PyHeapTypeObject *cls)
{
    struct _instancekeysobject *shared_keys = _PyDictKeys_AsSharedKeys(cls->ht_cached_keys);
    FT_ATOMIC_STORE_PTR_RELEASE(shared_keys->dsk_owning_type, NULL);
#ifdef Py_SHAPES
    // No instance of the type is left to use its shapes.
    PyMem_Free(shared_keys->dsk_shapes);
    shared_keys->dsk_shapes = NULL;
#endif

    _PyDictKeys_DecRef(cls->ht_cached_keys);
}

void
_PyObject_InitInlineValues(PyObject *obj, PyTypeObject *tp)
{
    assert(tp->tp_flags & Py_TPFLAGS_HEAPTYPE);
    assert(tp->tp_flags & Py_TPFLAGS_INLINE_VALUES);
    assert(tp->tp_flags & Py_TPFLAGS_MANAGED_DICT);
    PyDictKeysObject *keys = CACHED_KEYS(tp);
    assert(keys != NULL);
    OBJECT_STAT_INC(inline_values);
    if (keys->dk_usable > 1) {
        keys->dk_usable--;
    }
    else if (keys->dk_usable == 1 && keys->dk_nentries > 0) {
        struct _instancekeysobject *shared = _PyDictKeys_AsSharedKeys(keys);
        if (shared->dsk_slack_countdown > 0) {
            shared->dsk_slack_countdown--;
        }
        else {
            keys->dk_usable = 0;
        }
    }
    size_t size = shared_keys_usable_size(keys);
    PyDictValues *values = _PyObject_InlineValues(obj);
    assert(size < 256);
    values->capacity = (uint8_t)size;
    values->size = 0;
    values->embedded = 1;
    values->valid = 1;
    _PyDictValues_SetShape(values, _Py_SHAPE_ROOT);
#ifdef Py_SHAPES
    values->order_has_holes = 0;
#endif
    values->alloc_bucket = 0;
    for (size_t i = 0; i < size; i++) {
        values->values[i] = PyValue_NULL;
    }
    _PyObject_ManagedDictPointer(obj)->dict = NULL;
}

static PyDictObject *
make_dict_from_instance_attributes(PyObject *obj)
{
    /* Return obj's borrowed dictionary, creating one that aliases its valid
     * inline values if it has none. */
    PyDictObject *current = _PyObject_GetManagedDict(obj);
    if (current != NULL) {
        return current;
    }
    PyDictObject *dict = (PyDictObject *)PyDict_New();
    if (dict == NULL) {
        return NULL;
    }
    PyDictValues *values = (Py_TYPE(obj)->tp_flags & Py_TPFLAGS_INLINE_VALUES) ?
        _PyObject_InlineValues(obj) : NULL;
    if (values != NULL && values->valid) {
        if (Py_UNLIKELY(values->alloc_bucket & DICTVALUES_PRELOWER_TRACKED_BIT)) {
            _PyDictValues_InvalidatePrelowerTracked(values);
        }
        PyDictKeysObject *keys = CACHED_KEYS(Py_TYPE(obj));
        dictkeys_incref(keys);
        dict->ma_keys = keys;
        dict->ma_values = values;
        dict->ma_used = values->size;
        _PyDictValues_SetShape(values, _Py_SHAPE_NONE);
        _PyGC_MaintainTrackingArray((PyObject *)dict, values->values, values->capacity);
    }
    _PyObject_ManagedDictPointer(obj)->dict = dict;
    ASSERT_CONSISTENT(dict);
    return dict;
}

PyDictObject *
_PyObject_MaterializeManagedDict_LockHeld(PyObject *obj)
{
    ASSERT_WORLD_STOPPED_OR_OBJ_LOCKED(obj);
    OBJECT_STAT_INC(dict_materialized_on_request);
    return make_dict_from_instance_attributes(obj);
}

PyDictObject *
_PyObject_MaterializeManagedDict(PyObject *obj)
{
    PyDictObject *dict = _PyObject_GetManagedDict(obj);
    if (dict != NULL) {
        return dict;
    }

    Py_BEGIN_CRITICAL_SECTION(obj);

    dict = _PyObject_MaterializeManagedDict_LockHeld(obj);

    Py_END_CRITICAL_SECTION();
    return dict;
}

int
_PyDict_SetItem_LockHeld(PyDictObject *dict, PyObject *name, PyObject *value)
{
    if (!PyDict_Check(dict)) {
        if (PyFrozenDict_Check(dict)) {
            if (value == NULL) {
                frozendict_does_not_support("deletion");
            }
            else {
                frozendict_does_not_support("assignment");
            }
        }
        else {
            PyErr_BadInternalCall();
        }
        return -1;
    }

    if (value == NULL) {
        Py_hash_t hash = _PyObject_HashDictKey(name);
        if (hash == -1) {
            dict_unhashable_type((PyObject*)dict, name);
            return -1;
        }
        return _PyDict_DelItem_KnownHash_LockHeld((PyObject *)dict, name, hash);
    } else {
        return setitem_lock_held(dict, name, value);
    }
}

/* The caller holds the type dictionary lock and supplies an exact name. */
int
_PyDict_SetValue_LockHeld(PyDictObject *dict, PyObject *name,
                          PyValueBorrow value)
{
    ASSERT_DICT_LOCKED(dict);
    assert(PyDict_Check(dict));
    assert(PyUnicode_CheckExact(name));
    if (PyValue_IsNull(value)) {
        Py_hash_t hash = _PyObject_HashDictKey(name);
        if (hash == -1) {
            dict_unhashable_type((PyObject *)dict, name);
            return -1;
        }
        return delvalue_knownhash_lock_held(dict, PyValue_FromObjectBorrow(name), hash);
    }
    return setitem_take2_lock_held(dict, PyValue_DUP(PyValue_FromObjectBorrow(name)),
                                    PyValue_DUP(value));
}

// Called with either the object's lock or the dict's lock held
// depending on whether or not a dict has been materialized for
// the object.
static int
store_instance_attr_lock_held(PyObject *obj, PyObject *name, PyValueBorrow value)
{
    for (;;) {
        PyDictObject *dict = _PyObject_GetManagedDict(obj);
        PyDictValues *values = (Py_TYPE(obj)->tp_flags & Py_TPFLAGS_INLINE_VALUES) ?
            _PyObject_InlineValues(obj) : NULL;
        if (dict != NULL || values == NULL || !values->valid || !PyUnicode_CheckExact(name)) {
            if (dict == NULL) {
                dict = (PyDictObject *)PyObject_GenericGetDict(obj, NULL);
                if (dict == NULL) {
                    return -1;
                }
            }
            else {
                Py_INCREF(dict);
            }
            int status = PyValue_IsNull(value) ?
                PyDict_DelValue((PyObject *)dict, PyValue_FromObjectBorrow(name)) :
                PyDict_SetValue((PyObject *)dict, PyValue_FromObjectBorrow(name), value);
            Py_XDECREF((PyObject *)dict);
            return status;
        }
        PyTypeObject *type = Py_TYPE(obj);
        Py_INCREF(type);
        PyDictKeysObject *keys = CACHED_KEYS(type);
        dictkeys_incref(keys);
        Py_hash_t hash = _PyValue_Hash(PyValue_FromObjectBorrow(name));
        Py_ssize_t ix = hash == -1 ? DKIX_ERROR : insert_split_key(keys, name, hash);
        /* insert_split_key() notifies type watchers, which can run Python that
         * changes obj's class, the class's keys or obj's dictionary; start
         * again if one did. While nothing changed, the releases below are not
         * final (obj owns type, and type owns keys). */
        int unchanged = Py_TYPE(obj) == type && CACHED_KEYS(type) == keys &&
            _PyObject_GetManagedDict(obj) == NULL &&
            _PyObject_InlineValues(obj)->valid;
        dictkeys_decref(keys, false);
        Py_XDECREF((PyObject *)type);
        if (ix == DKIX_ERROR) {
            return -1;
        }
        if (!unchanged) {
            continue;
        }
        values = _PyObject_InlineValues(obj);
        if (ix == DKIX_EMPTY || ix >= values->capacity) {
            if (_PyObject_MaterializeManagedDict_LockHeld(obj) == NULL) {
                return -1;
            }
            continue;
        }
        // a move: replaced below
        PyValue old_value = values->values[ix];
        if (PyValue_IsNull(old_value) && PyValue_IsNull(value)) {
            PyErr_Format(PyExc_AttributeError, "'%.100s' object has no attribute '%U'",
                         Py_TYPE(obj)->tp_name, name);
            (void)_PyObject_SetAttributeErrorContext(obj, name);
            return -1;
        }
        if (Py_UNLIKELY(values->alloc_bucket & DICTVALUES_PRELOWER_TRACKED_BIT)) {
            _PyDictValues_InvalidatePrelowerTracked(values);
        }
        if (PyValue_IsNull(old_value)) {
#ifdef Py_SHAPES
            uint8_t next_shape = _Py_SHAPE_NONE;
            if (values->shape != _Py_SHAPE_NONE) {
                next_shape = _PyShape_Add(Py_TYPE(obj), values->shape, ix);
            }
            if (next_shape == _Py_SHAPE_NONE) {
                if (_PyObject_MaterializeManagedDict_LockHeld(obj) == NULL) {
                    return -1;
                }
                continue;
            }
            values->values[ix] = PyValue_XDUP(value);
            _PyValue_CheckHome(values->values[ix]);
            _PyDictValues_AddToInsertionOrder(values, ix);
            _PyDictValues_SetShape(values, next_shape);
#else
            values->values[ix] = PyValue_XDUP(value);
            _PyValue_CheckHome(values->values[ix]);
            _PyDictValues_AddToInsertionOrder(values, ix);
            _PyDictValues_ShapeAfterAdd(Py_TYPE(obj), values, ix);
#endif
        }
        else if (PyValue_IsNull(value)) {
#ifdef Py_SHAPES
            uint8_t order[SHARED_KEYS_MAX_SIZE];
            int old_len = reconstruct_embedded_order(CACHED_KEYS(Py_TYPE(obj)),
                                                     values, order);
            values->values[ix] = PyValue_NULL;
            FT_ATOMIC_STORE_UINT8_RELEASE(values->size, values->size - 1);
            shape_after_delete_from_order(Py_TYPE(obj), values, order, old_len, ix);
#else
            values->values[ix] = PyValue_NULL;
            delete_index_from_values(values, ix);
            shape_after_delete(Py_TYPE(obj), values);
#endif
        }
        else {
            values->values[ix] = PyValue_XDUP(value);
            _PyValue_CheckHome(values->values[ix]);
        }
        PyValue_XCLOSE(old_value);
        return 0;
    }
}

static inline int
store_instance_attr_dict(PyObject *obj, PyDictObject *dict,
                         PyObject *name, PyValue value)
{
    /* Once a dictionary is visible, use its watched/reentrant transaction. */
    return PyValue_IsNull(value) ?
        PyDict_DelValue((PyObject *)dict, PyValue_FromObjectBorrow(name)) :
        PyDict_SetValue((PyObject *)dict, PyValue_FromObjectBorrow(name), value);
}

int
(_PyObject_StoreInstanceValue)(PyObject *obj, PyObject *name, PyValueBorrow value)
{
    assert(_PyValue_IsHome(value));
    assert(PyValue_IsLanguageValue(value) || PyValue_IsNull(value));
    return store_instance_attr_lock_held(obj, name, value);
}

int
_PyObject_TryGetInstanceValue(PyObject *obj, PyObject *name, PyValue *out)
{
    *out = PyValue_NULL;
    assert(PyUnicode_CheckExact(name));
    PyDictValues *values = _PyObject_InlineValues(obj);
    if (!values->valid) {
        return 0;
    }
    PyDictKeysObject *keys = CACHED_KEYS(Py_TYPE(obj));
    Py_ssize_t ix = _PyDictKeys_StringLookupSplit(keys, name);
    if (ix >= 0 && ix < values->capacity) {
        PyValueBorrow value = PyValue_Borrow(values->values[ix]);
        if (!PyValue_IsNull(value)) {
            *out = PyValue_DUP(value);
        }
    }
    return 1;
}

int
_PyObject_StoreInstanceAttribute(PyObject *obj, PyObject *name, PyObject *value)
{
    return _PyObject_StoreInstanceValue(obj, name, value == NULL ? PyValue_Borrow(PyValue_NULL) :
                                      PyValue_FromObjectBorrow(value));
}

/* Sanity check for managed dicts */
#if 0
#define CHECK(val) assert(val); if (!(val)) { return 0; }

int
_PyObject_ManagedDictValidityCheck(PyObject *obj)
{
    PyTypeObject *tp = Py_TYPE(obj);
    CHECK(tp->tp_flags & Py_TPFLAGS_MANAGED_DICT);
    PyManagedDictPointer *managed_dict = _PyObject_ManagedDictPointer(obj);
    if (_PyManagedDictPointer_IsValues(*managed_dict)) {
        PyDictValues *values = _PyManagedDictPointer_GetValues(*managed_dict);
        int size = ((uint8_t *)values)[-2];
        int count = 0;
        PyDictKeysObject *keys = CACHED_KEYS(tp);
        for (Py_ssize_t i = 0; i < keys->dk_nentries; i++) {
            if (values->values[i] != NULL) {
                count++;
            }
        }
        CHECK(size == count);
    }
    else {
        if (managed_dict->dict != NULL) {
            CHECK(PyDict_Check(managed_dict->dict));
        }
    }
    return 1;
}
#endif

// Attempts to get an instance attribute from the inline values. Returns true
// if successful, or false if the caller needs to lookup in the dictionary.
bool
_PyObject_TryGetInstanceAttribute(PyObject *obj, PyObject *name, PyObject **attr)
{
    *attr = NULL;
    PyValue value = PyValue_NULL;
    int handled = _PyObject_TryGetInstanceValue(obj, name, &value);
    if (handled <= 0) {
        return handled < 0;
    }
    if (!PyValue_IsNull(value)) {
        *attr = _PyValue_AsObjectAt(value, BOX_SITE_ATTRIBUTE);
        PyValue_XCLOSE(value);
    }
    return true;
}

int
_PyObject_IsInstanceDictEmpty(PyObject *obj)
{
    PyTypeObject *type = Py_TYPE(obj);
    if (type->tp_dictoffset == 0) {
        return 1;
    }
    PyDictObject *dict;
    if (type->tp_flags & Py_TPFLAGS_INLINE_VALUES) {
        PyDictValues *values = _PyObject_InlineValues(obj);
        if (values->valid) {
            return values->size == 0;
        }
        dict = _PyObject_GetManagedDict(obj);
    }
    else if (type->tp_flags & Py_TPFLAGS_MANAGED_DICT) {
        dict = _PyObject_GetManagedDict(obj);
    }
    else {
        dict = (PyDictObject *)*_PyObject_ComputedDictPointer(obj);
    }
    return dict == NULL || GET_USED(dict) == 0;
}

int
PyObject_VisitManagedDict(PyObject *obj, visitproc visit, void *arg)
{
    PyTypeObject *tp = Py_TYPE(obj);
    if((tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) == 0) {
        return 0;
    }
    PyDictObject *dict = _PyObject_ManagedDictPointer(obj)->dict;
    if (dict != NULL) {
        // GH-130327: If there's a managed dictionary available, we should
        // *always* traverse it. The dict is responsible for traversing the
        // inline values if it points to them.
        Py_VISIT(dict);
    }
    else if (tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) {
        PyDictValues *values = _PyObject_InlineValues(obj);
        if (values->valid) {
            for (Py_ssize_t i = 0; i < values->capacity; i++) {
                _Py_VISIT_VALUE(values->values[i]);
            }
        }
    }
    return 0;
}

static void
clear_inline_values(PyDictValues *values)
{
    if (Py_UNLIKELY(values->alloc_bucket & DICTVALUES_PRELOWER_TRACKED_BIT)) {
        _PyDictValues_InvalidatePrelowerTracked(values);
    }
    if (!values->valid) {
        return;
    }
    /* Once invalid, no reader looks at a slot: each one is emptied before
     * its owner is closed, and the close can run Python code. */
    FT_ATOMIC_STORE_UINT8(values->valid, 0);
    _PyDictValues_SetShape(values, _Py_SHAPE_NONE);
    FT_ATOMIC_STORE_UINT8_RELEASE(values->size, 0);
    for (Py_ssize_t i = 0; i < values->capacity; i++) {
        PyValue owner = values->values[i];
        values->values[i] = PyValue_NULL;
        PyValue_XCLOSE(owner);
    }
}

static void
set_dict_inline_values(PyObject *obj, PyDictObject *new_dict)
{
    Py_XINCREF(new_dict);
    PyDictObject *old = _PyObject_GetManagedDict(obj);
    _PyObject_ManagedDictPointer(obj)->dict = new_dict;
    clear_inline_values(_PyObject_InlineValues(obj));
    Py_XDECREF((PyObject *)old);
}


static void
decref_maybe_delay(PyObject *obj, bool delay)
{
    if (delay) {
        _PyObject_XDecRefDelayed(obj);
    }
    else {
        Py_XDECREF(obj);
    }
}

static int detach_dict_from_object(PyDictObject *, PyObject *);

int
_PyObject_SetManagedDict(PyObject *obj, PyObject *new_dict)
{
    assert(Py_TYPE(obj)->tp_flags & Py_TPFLAGS_MANAGED_DICT);
    PyDictObject *old = _PyObject_GetManagedDict(obj);
    if (Py_TYPE(obj)->tp_flags & Py_TPFLAGS_INLINE_VALUES) {
        if (old != NULL && detach_dict_from_object(old, obj) < 0) {
            return -1;
        }
        set_dict_inline_values(obj, (PyDictObject *)new_dict);
        return 0;
    }
    FT_ATOMIC_STORE_PTR_RELEASE(_PyObject_ManagedDictPointer(obj)->dict,
        (PyDictObject *)Py_XNewRef(new_dict));
    decref_maybe_delay((PyObject *)old, true);
    return 0;
}

static int
detach_dict_from_object(PyDictObject *mp, PyObject *obj)
{
    assert(_PyObject_GetManagedDict(obj) == mp);
    PyDictValues *inline_values = _PyObject_InlineValues(obj);
    if (mp->ma_values != inline_values) {
        return 0;
    }
    assert(inline_values->valid);
    PyDictValues *values = new_values(inline_values->capacity);
    if (values == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    values->size = inline_values->size;
#ifdef Py_SHAPES
    reconstruct_embedded_order(mp->ma_keys, inline_values,
                               get_insertion_order_array(values));
#else
    memcpy(get_insertion_order_array(values),
           get_insertion_order_array(inline_values), inline_values->size);
#endif
    for (size_t i = 0; i < inline_values->capacity; i++) {
        values->values[i] = inline_values->values[i];
        inline_values->values[i] = PyValue_NULL;
    }
    /* MOVE: the detached array takes each owner; the old array owns none. */
    inline_values->valid = 0;
    inline_values->size = 0;
    _PyDictValues_SetShape(inline_values, _Py_SHAPE_NONE);
    mp->ma_values = values;
    ASSERT_CONSISTENT(mp);
    return 0;
}


/* DICT aliases the inline values of an object that is going away. Make it
 * an empty dict of its own, so that clearing the values leaves it consistent. */
static void
unlink_dict_from_inline_values(PyDictObject *dict)
{
    PyDictKeysObject *keys = dict->ma_keys;
    dict->ma_keys = Py_EMPTY_KEYS;
    dict->ma_values = NULL;
    STORE_USED(dict, 0);
    dictkeys_decref(keys, false);
}

/* The object holds DICT, which aliases its inline values, and someone else
 * holds it too: the values move into storage of the dict's own. */
static Py_NO_INLINE void
detach_escaped_dict(PyDictObject *dict, PyObject *obj)
{
    /* The detach can fail (out of memory), and that failure is reported as
     * unraisable; a deallocator must leave the current exception as it found
     * it (gh-89373), so set the caller's exception aside first.  The report
     * is queued: a deallocator calls this, and Python never runs inside a
     * release (pycore_finalizer_queue.h). */
    PyObject *entry_error = PyErr_GetRaisedException();
    Py_INCREF(dict);
    if (detach_dict_from_object(dict, obj) < 0) {
        _PyErr_FormatUnraisableDeferred("Exception ignored while clearing an object managed dict");
        PyDictValues *values = _PyObject_InlineValues(obj);
        if (_PyObject_GetManagedDict(obj) == dict && dict->ma_values == values) {
            unlink_dict_from_inline_values(dict);
            clear_inline_values(values);
        }
    }
    Py_DECREF(dict);
    PyErr_SetRaisedException(entry_error);
}

void
PyObject_ClearManagedDict(PyObject *obj)
{
    /* The object is being freed, or cleared by the GC, so nothing else reaches
     * it. subtype_dealloc can pass a refcount-zero instance: never INCREF it. */
    PyDictObject *dict = _PyObject_GetManagedDict(obj);
    if (Py_TYPE(obj)->tp_flags & Py_TPFLAGS_INLINE_VALUES) {
        PyDictValues *values = _PyObject_InlineValues(obj);
        if (dict != NULL && dict->ma_values == values) {
            if (Py_REFCNT(dict) > 1 ||
                (FT_ATOMIC_LOAD_UINT64_ACQUIRE(dict->_ma_watcher_tag) &
                 DICT_WATCHER_MASK))
            {
                detach_escaped_dict(dict, obj);
            }
            else {
                /* Only the object holds the dict and no watcher observes it:
                 * no one can see its values after the object, so they need
                 * no copy. */
                unlink_dict_from_inline_values(dict);
            }
        }
        clear_inline_values(values);
    }
    /* Clearing the values can run Python, which may have made a dict. */
    PyDictObject *current = _PyObject_GetManagedDict(obj);
    if (current != NULL) {
        _PyObject_ManagedDictPointer(obj)->dict = NULL;
        Py_DECREF((PyObject *)current);
    }
}

int
_PyDict_DetachFromObject(PyDictObject *mp, PyObject *obj)
{
    ASSERT_WORLD_STOPPED_OR_OBJ_LOCKED(obj);

    return detach_dict_from_object(mp, obj);
}

static inline PyObject *
ensure_managed_dict(PyObject *obj)
{
    for (;;) {
        PyDictObject *dict = _PyObject_GetManagedDict(obj);
        if (dict != NULL) {
            return (PyObject *)dict;
        }
        PyTypeObject *type = Py_TYPE(obj);
        if (type->tp_flags & Py_TPFLAGS_INLINE_VALUES) {
            return (PyObject *)_PyObject_MaterializeManagedDict(obj);
        }
        Py_INCREF(type);
        PyDictKeysObject *keys = CACHED_KEYS(type);
        dict = (PyDictObject *)new_dict_with_shared_keys(keys);
        Py_XDECREF((PyObject *)type);
        if (dict == NULL) {
            return NULL;
        }
        if (_PyObject_GetManagedDict(obj) != NULL || Py_TYPE(obj) != type) {
            Py_XDECREF((PyObject *)dict);
            continue;
        }
        _PyObject_ManagedDictPointer(obj)->dict = dict;
        return (PyObject *)dict;
    }
}

static inline PyObject *
ensure_nonmanaged_dict(PyObject *obj, PyObject **dictptr)
{
    for (;;) {
        PyObject *dict = *dictptr;
        if (dict != NULL) {
            return dict;
        }
        PyTypeObject *type = Py_TYPE(obj);
        Py_INCREF(type);
        PyDictKeysObject *keys = PyType_HasFeature(type, Py_TPFLAGS_HEAPTYPE) ?
            CACHED_KEYS(type) : NULL;
        dict = keys == NULL ? PyDict_New() : new_dict_with_shared_keys(keys);
        Py_XDECREF((PyObject *)type);
        if (dict == NULL) {
            return NULL;
        }
        /* The generic setattr also stores a managed dict without inline
           values through here. */
        PyObject **current = (Py_TYPE(obj)->tp_flags & Py_TPFLAGS_MANAGED_DICT) ?
            (PyObject **)&_PyObject_ManagedDictPointer(obj)->dict :
            _PyObject_ComputedDictPointer(obj);
        if (current == NULL) {
            Py_XDECREF(dict);
            PyErr_SetString(PyExc_AttributeError, "This object has no __dict__");
            return NULL;
        }
        if (current != dictptr || *current != NULL || Py_TYPE(obj) != type) {
            Py_XDECREF(dict);
            dictptr = current;
            continue;
        }
        *current = dict;
        return dict;
    }
}

PyObject *
PyObject_GenericGetDict(PyObject *obj, void *context)
{
    PyObject *dict;
    if (Py_TYPE(obj)->tp_flags & Py_TPFLAGS_MANAGED_DICT) {
        dict = ensure_managed_dict(obj);
    }
    else {
        PyObject **pointer = _PyObject_ComputedDictPointer(obj);
        if (pointer == NULL) {
            PyErr_SetString(PyExc_AttributeError, "This object has no __dict__");
            dict = NULL;
        }
        else {
            dict = ensure_nonmanaged_dict(obj, pointer);
        }
    }
    return Py_XNewRef(dict);
}

int
(_PyObjectDict_SetValue)(PyTypeObject *tp, PyObject *obj, PyObject **dictptr,
                         PyObject *key, PyValueBorrow value)
{
    PyObject *dict;
    int res;

    assert(dictptr != NULL);
    dict = ensure_nonmanaged_dict(obj, dictptr);
    if (dict == NULL) {
        return -1;
    }

    Py_INCREF(dict);  /* The attribute store can replace obj's dictionary. */
    res = PyValue_IsNull(value) ?
        PyDict_DelValue(dict, PyValue_FromObjectBorrow(key)) :
        PyDict_SetValue(dict, PyValue_FromObjectBorrow(key), value);
    ASSERT_CONSISTENT(dict);
    Py_XDECREF(dict);
    return res;
}

void
_PyDictKeys_DecRef(PyDictKeysObject *keys)
{
    dictkeys_decref(keys, false);
}

static inline uint32_t
get_next_dict_keys_version(PyInterpreterState *interp)
{
    if (interp->dict_state.next_keys_version == 0) {
        return 0;
    }
    uint32_t v = interp->dict_state.next_keys_version++;
    return v;
}

// In free-threaded builds the caller must ensure that the keys object is not
// being mutated concurrently by another thread.
uint32_t
_PyDictKeys_GetVersionForCurrentState(PyInterpreterState *interp,
                                      PyDictKeysObject *dictkeys)
{
    uint32_t dk_version = FT_ATOMIC_LOAD_UINT32_RELAXED(dictkeys->dk_version);
    if (dk_version != 0) {
        return dk_version;
    }
    dk_version = get_next_dict_keys_version(interp);
    FT_ATOMIC_STORE_UINT32_RELAXED(dictkeys->dk_version, dk_version);
    return dk_version;
}

uint32_t
_PyDict_GetKeysVersionForCurrentState(PyInterpreterState *interp,
                                      PyDictObject *dict)
{
    ASSERT_DICT_LOCKED((PyObject *) dict);
    uint32_t dk_version =
        _PyDictKeys_GetVersionForCurrentState(interp, dict->ma_keys);
    ensure_shared_on_keys_version_assignment(dict);
    return dk_version;
}

static inline int
validate_watcher_id(PyInterpreterState *interp, int watcher_id)
{
    if (watcher_id < 0 || watcher_id >= DICT_MAX_WATCHERS) {
        PyErr_Format(PyExc_ValueError, "Invalid dict watcher ID %d", watcher_id);
        return -1;
    }
    PyDict_WatchCallback cb = FT_ATOMIC_LOAD_PTR_RELAXED(
        interp->dict_state.watchers[watcher_id]);
    if (cb == NULL) {
        PyErr_Format(PyExc_ValueError, "No dict watcher set for ID %d", watcher_id);
        return -1;
    }
    return 0;
}

// In free-threaded builds, Add/Clear serialize on watcher_mutex and publish
// callbacks with release stores. SendEvent reads them lock-free using
// acquire loads.

int
PyDict_Watch(int watcher_id, PyObject* dict)
{
    if (!PyDict_Check(dict)) {
        PyErr_SetString(PyExc_ValueError, "Cannot watch non-dictionary");
        return -1;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (validate_watcher_id(interp, watcher_id)) {
        return -1;
    }
    if (watcher_id == MODULE_WATCHER_ID) {
        PyDictObject *mp = (PyDictObject *)dict;
#ifdef Py_GIL_DISABLED
        uint64_t tag = FT_ATOMIC_LOAD_UINT64_RELAXED(mp->_ma_watcher_tag);
        for (;;) {
            uint64_t next = (tag | (UINT64_C(1) << MODULE_WATCHER_ID)) &
                            ~DICT_PRELOWER_OWNED_WATCHER_BIT;
            if (_Py_atomic_compare_exchange_uint64(&mp->_ma_watcher_tag, &tag, next)) {
                break;
            }
        }
#else
        mp->_ma_watcher_tag = (mp->_ma_watcher_tag |
                               (UINT64_C(1) << MODULE_WATCHER_ID)) &
                              ~DICT_PRELOWER_OWNED_WATCHER_BIT;
#endif
    }
    else {
        FT_ATOMIC_OR_UINT64(((PyDictObject*)dict)->_ma_watcher_tag,
                            1ULL << watcher_id);
    }
    return 0;
}

int
PyDict_Unwatch(int watcher_id, PyObject* dict)
{
    if (!PyDict_Check(dict)) {
        PyErr_SetString(PyExc_ValueError, "Cannot watch non-dictionary");
        return -1;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (validate_watcher_id(interp, watcher_id)) {
        return -1;
    }
    if (watcher_id == MODULE_WATCHER_ID &&
        (FT_ATOMIC_LOAD_UINT64_ACQUIRE(((PyDictObject *)dict)->_ma_watcher_tag) &
         DICT_PRELOWER_TRACKED_BIT))
    {
        _PyDict_InvalidatePrelowerTracked((PyDictObject *)dict);
    }
    FT_ATOMIC_AND_UINT64(((PyDictObject*)dict)->_ma_watcher_tag,
                         ~(1ULL << watcher_id));
    return 0;
}

void
_PyDict_InvalidatePrelowerTracked(PyDictObject *mp)
{
    assert(PyDict_Check(mp));
#ifdef Py_GIL_DISABLED
    uint64_t tag = FT_ATOMIC_LOAD_UINT64_ACQUIRE(mp->_ma_watcher_tag);
    for (;;) {
        if ((tag & DICT_PRELOWER_TRACKED_BIT) == 0) {
            return;
        }
        uint64_t clear = DICT_PRELOWER_TRACKED_BIT;
        if ((tag & DICT_PRELOWER_OWNED_WATCHER_BIT) != 0) {
            clear |= DICT_PRELOWER_OWNED_WATCHER_BIT |
                     (UINT64_C(1) << MODULE_WATCHER_ID);
        }
        uint64_t next = tag & ~clear;
        if (_Py_atomic_compare_exchange_uint64(&mp->_ma_watcher_tag, &tag, next)) {
            break;
        }
    }
    PyThreadState *tstate = _PyThreadState_GET();
    if (tstate != NULL && tstate->interp != NULL) {
        _Py_atomic_add_uint64(&tstate->interp->prelower_cache.dict_epoch, 1);
    }
#else
    uint64_t tag = mp->_ma_watcher_tag;
    if ((tag & DICT_PRELOWER_TRACKED_BIT) == 0) {
        return;
    }
    uint64_t clear = DICT_PRELOWER_TRACKED_BIT;
    if ((tag & DICT_PRELOWER_OWNED_WATCHER_BIT) != 0) {
        clear |= DICT_PRELOWER_OWNED_WATCHER_BIT |
                 (UINT64_C(1) << MODULE_WATCHER_ID);
    }
    mp->_ma_watcher_tag = tag & ~clear;
    PyThreadState *tstate = _PyThreadState_GET();
    if (tstate != NULL && tstate->interp != NULL) {
        tstate->interp->prelower_cache.dict_epoch++;
    }
#endif
}

void
_PyDictValues_InvalidatePrelowerTracked(PyDictValues *values)
{
    assert(values != NULL);
    uint8_t b = FT_ATOMIC_LOAD_UINT8(values->alloc_bucket);
    if ((b & DICTVALUES_PRELOWER_TRACKED_BIT) == 0) {
        return;
    }
    FT_ATOMIC_STORE_UINT8_RELEASE(values->alloc_bucket,
                                  (uint8_t)(b & DICTVALUES_ALLOC_BUCKET_MASK));
    PyThreadState *tstate = _PyThreadState_GET();
    if (tstate != NULL && tstate->interp != NULL) {
#ifdef Py_GIL_DISABLED
        _Py_atomic_add_uint64(&tstate->interp->prelower_cache.dict_epoch, 1);
#else
        tstate->interp->prelower_cache.dict_epoch++;
#endif
    }
}

int
PyDict_AddWatcher(PyDict_WatchCallback callback)
{
    int watcher_id = -1;
    PyInterpreterState *interp = _PyInterpreterState_GET();

    FT_MUTEX_LOCK_FLAGS(&interp->dict_state.watcher_mutex,
                        _Py_LOCK_DONT_DETACH);
    /* Some watchers are reserved for CPython, start at the first available one */
    for (int i = FIRST_AVAILABLE_WATCHER; i < DICT_MAX_WATCHERS; i++) {
        if (!interp->dict_state.watchers[i]) {
            FT_ATOMIC_STORE_PTR_RELEASE(interp->dict_state.watchers[i], callback);
            watcher_id = i;
            goto done;
        }
    }
    PyErr_SetString(PyExc_RuntimeError, "no more dict watcher IDs available");
done:
    FT_MUTEX_UNLOCK(&interp->dict_state.watcher_mutex);
    return watcher_id;
}

int
PyDict_ClearWatcher(int watcher_id)
{
    int res = 0;
    PyInterpreterState *interp = _PyInterpreterState_GET();
    FT_MUTEX_LOCK_FLAGS(&interp->dict_state.watcher_mutex,
                        _Py_LOCK_DONT_DETACH);
    if (validate_watcher_id(interp, watcher_id)) {
        res = -1;
        goto done;
    }
    FT_ATOMIC_STORE_PTR_RELEASE(interp->dict_state.watchers[watcher_id], NULL);
done:
    FT_MUTEX_UNLOCK(&interp->dict_state.watcher_mutex);
    return res;
}

void
_PyDict_SetDeallocHook(_PyDict_DeallocHook hook)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    FT_ATOMIC_STORE_PTR_RELEASE(interp->dict_state.dealloc_hook, hook);
}

void
_PyDict_SetDeallocHookBit(PyObject *dict)
{
    assert(PyDict_Check(dict));
    FT_ATOMIC_OR_UINT64(((PyDictObject *)dict)->_ma_watcher_tag,
                        DICT_DEALLOC_HOOK_BIT);
}

void
_PyDict_ClearDeallocHookBit(PyObject *dict)
{
    assert(PyDict_Check(dict));
    FT_ATOMIC_AND_UINT64(((PyDictObject *)dict)->_ma_watcher_tag,
                         ~DICT_DEALLOC_HOOK_BIT);
}

static const char *
dict_event_name(PyDict_WatchEvent event) {
    switch (event) {
        #define CASE(op)                \
        case PyDict_EVENT_##op:         \
            return "PyDict_EVENT_" #op;
        PY_FOREACH_DICT_EVENT(CASE)
        #undef CASE
    }
    Py_UNREACHABLE();
}

void
_PyDict_SendEvent(int watcher_bits, PyDict_WatchEvent event,
                  PyDictObject *mp, PyValueBorrow key, PyValueBorrow value)
{
    /* As upstream, a callback can be called with an exception pending and
     * must leave it pending (PyDict_WatchCallback). Every caller owns key
     * and value across the callbacks, as upstream. */
    PyInterpreterState *interp = _PyInterpreterState_GET();
    /* mp follows the existing metadata/resurrection protocol. In particular,
     * DEALLOCATED must not acquire an ordinary owner of a refcount-zero dict. */
    for (int i = 0; i < DICT_MAX_WATCHERS; i++) {
        if (watcher_bits & 1) {
            PyDict_WatchCallback cb = interp->dict_state.watchers[i];
            if (cb != NULL) {
                int status = cb(event, (PyObject *)mp, key, value);
                if (status < 0) {
                    /* A deallocating dict's report is queued: Python never
                     * runs inside a release (pycore_finalizer_queue.h) */
                    if (event == PyDict_EVENT_DEALLOCATED) {
                        _PyErr_FormatUnraisableDeferred(
                            "Exception ignored in %s watcher callback for <dict at %p>",
                            dict_event_name(event), mp);
                    }
                    else {
                        PyErr_FormatUnraisable(
                            "Exception ignored in %s watcher callback for <dict at %p>",
                            dict_event_name(event), mp);
                    }
                }
            }
        }
        watcher_bits >>= 1;
    }
}

#ifndef NDEBUG
static int
_PyObject_InlineValuesConsistencyCheck(PyObject *obj)
{
    if ((Py_TYPE(obj)->tp_flags & Py_TPFLAGS_INLINE_VALUES) == 0) {
        return 1;
    }
    assert(Py_TYPE(obj)->tp_flags & Py_TPFLAGS_MANAGED_DICT);
    PyDictObject *dict = _PyObject_GetManagedDict(obj);
    if (dict == NULL) {
        return 1;
    }
    if (dict->ma_values == _PyObject_InlineValues(obj) ||
        _PyObject_InlineValues(obj)->valid == 0) {
        return 1;
    }
    assert(0);
    return 0;
}
#endif

// --- frozendict implementation ---------------------------------------------

static PyObject *
frozendict_getnewargs(PyObject *op, PyObject *Py_UNUSED(dummy))
{
    // Call dict(op): convert 'op' frozendict to a dict
    PyObject *arg = PyObject_CallOneArg((PyObject*)&PyDict_Type, op);
    if (arg == NULL) {
        return NULL;
    }
    return Py_BuildValue("(N)", arg);
}


static PyNumberMethods frozendict_as_number = {
    .nb_or = frozendict_or,
};

static PyMappingMethods frozendict_as_mapping = {
    .mp_length = frozendict_length,
    .mp_subscript = _PyDict_Subscript,
};

static PyMethodDef frozendict_methods[] = {
    DICT___CONTAINS___METHODDEF
    {"__getitem__", _PyCFunction_CAST(dict_getitem_value),
     METH_VALUE | METH_O | METH_COEXIST, getitem__doc__},
    DICT___SIZEOF___METHODDEF
    DICT_GET_METHODDEF
    DICT_KEYS_METHODDEF
    DICT_ITEMS_METHODDEF
    DICT_VALUES_METHODDEF
    DICT_FROMKEYS_METHODDEF
    FROZENDICT_COPY_METHODDEF
    DICT___REVERSED___METHODDEF
    {"__class_getitem__", Py_GenericAlias, METH_O|METH_CLASS,
     PyDoc_STR("frozendicts are generic over two types, signifying (respectively) the types of the frozendict's keys and values")},
    {"__getnewargs__", frozendict_getnewargs, METH_NOARGS},
    {NULL,              NULL}   /* sentinel */
};


static PyObject *
frozendict_repr(PyObject *self)
{
    PyDictObject *mp = _PyAnyDict_CAST(self);
    if (mp->ma_used == 0) {
        return PyUnicode_FromFormat("%s()", Py_TYPE(self)->tp_name);
    }

    PyObject *repr = anydict_repr_impl(self);
    if (repr == NULL) {
        return NULL;
    }
    assert(PyUnicode_Check(repr));

    PyObject *res = PyUnicode_FromFormat("%s(%U)",
                                         Py_TYPE(self)->tp_name,
                                         repr);
    Py_DECREF(repr);
    return res;
}

static Py_uhash_t
_shuffle_bits(Py_uhash_t h)
{
    return ((h ^ 89869747UL) ^ (h << 16)) * 3644798167UL;
}

// Compute hash((key, value)).
// Code copied from tuple_hash().
static Py_hash_t
frozendict_pair_hash(Py_hash_t key_hash, PyValue value)
{
    assert(key_hash != -1);

    const Py_ssize_t len = 2;
    Py_uhash_t acc = _PyTuple_HASH_XXPRIME_5;

    Py_uhash_t lane = key_hash;
    acc += lane * _PyTuple_HASH_XXPRIME_2;
    acc = _PyTuple_HASH_XXROTATE(acc);
    acc *= _PyTuple_HASH_XXPRIME_1;

    lane = _PyValue_Hash(value);
    if (lane == (Py_uhash_t)-1) {
        return -1;
    }
    acc += lane * _PyTuple_HASH_XXPRIME_2;
    acc = _PyTuple_HASH_XXROTATE(acc);
    acc *= _PyTuple_HASH_XXPRIME_1;

    /* Add input length, mangled to keep the historical value of hash(()). */
    acc += len ^ (_PyTuple_HASH_XXPRIME_5 ^ 3527539UL);

    if (acc == (Py_uhash_t)-1) {
        acc = 1546275796;
    }
    return acc;
}


// Code copied from frozenset_hash()
static Py_hash_t
frozendict_hash(PyObject *op)
{
    PyFrozenDictObject *self = _PyFrozenDictObject_CAST(op);
    Py_hash_t shash = FT_ATOMIC_LOAD_SSIZE_RELAXED(self->ma_hash);
    if (shash != -1) {
        return shash;
    }

    PyDictObject *mp = _PyAnyDict_CAST(op);
    Py_uhash_t hash = 0;

    /* Hashing a value recurses back into frozendict_hash() when that value
       is itself a frozendict, so guard the descent to raise RecursionError
       rather than overflow the C stack on a deeply nested frozendict.  Keys
       are safe: their hashes are already computed at construction time. */
    if (_Py_EnterRecursiveCall(" while hashing a frozendict")) {
        return -1;
    }

    PyValue value;
    Py_ssize_t pos = 0;
    Py_hash_t key_hash;
    int found;
    while ((found = _PyDict_NextValue((PyDictObject *)op, &pos, NULL, &value, &key_hash)) > 0) {
        Py_hash_t pair_hash = frozendict_pair_hash(key_hash, value);
        PyValue_XCLOSE(value);
        if (pair_hash == -1) {
            _Py_LeaveRecursiveCall();
            return -1;
        }
        hash ^= _shuffle_bits(pair_hash);
    }
    _Py_LeaveRecursiveCall();
    if (found < 0) {
        return -1;
    }

    /* Factor in the number of active entries */
    hash ^= ((Py_uhash_t)mp->ma_used + 1) * 1927868237UL;

    /* Disperse patterns arising in nested frozendicts */
    hash ^= (hash >> 11) ^ (hash >> 25);
    hash = hash * 69069U + 907133923UL;

    /* -1 is reserved as an error code */
    if (hash == (Py_uhash_t)-1) {
        hash = 590923713UL;
    }

    FT_ATOMIC_STORE_SSIZE_RELAXED(self->ma_hash, (Py_hash_t)hash);
    return (Py_hash_t)hash;
}


/* Allocate an empty, GC-untracked frozendict; the constructor tracks it once
   fully built. */
static PyObject *
frozendict_new_untracked(PyTypeObject *type)
{
    assert(PyObject_IsSubclass((PyObject*)type, (PyObject*)&PyFrozenDict_Type));

    PyObject *d = anydict_new_untracked(type);
    if (d == NULL) {
        return NULL;
    }
    assert(can_modify_dict(_PyAnyDict_CAST(d)));
    _PyFrozenDictObject_CAST(d)->ma_hash = -1;
    return d;
}

static PyObject *
frozendict_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    PyObject *d = frozendict_new_untracked(type);
    if (d == NULL) {
        return NULL;
    }

    if (args != NULL) {
        if (dict_update_common(d, args, kwds, "frozendict") < 0) {
            Py_DECREF(d);
            return NULL;
        }
    }
    else {
        assert(kwds == NULL);
    }

    _PyObject_GC_TRACK(d);
    return d;
}


PyObject*
PyFrozenDict_New(PyObject *iterable)
{
    if (iterable != NULL) {
        if (PyFrozenDict_CheckExact(iterable)) {
            // PyFrozenDict_New(frozendict) returns the same object unmodified
            return Py_NewRef(iterable);
        }

        PyObject *args = _PyTuple_PackValues(1, (PyValueBorrow[]){PyValue_FromObjectBorrow(iterable)});
        if (args == NULL) {
            return NULL;
        }
        PyObject *frozendict = frozendict_new(&PyFrozenDict_Type, args, NULL);
        Py_DECREF(args);
        return frozendict;
    }
    else {
        PyObject *args = Py_GetConstantBorrowed(Py_CONSTANT_EMPTY_TUPLE);
        return frozendict_new(&PyFrozenDict_Type, args, NULL);
    }
}

/*[clinic input]
frozendict.copy

Return a shallow copy of the frozendict.
[clinic start generated code]*/

static PyValue
frozendict_copy_impl(PyFrozenDictObject *self)
/*[clinic end generated code: output=4deece76550d0b8e input=35f6abeaa08fd4bc]*/
{
    assert(PyFrozenDict_Check(self));

    if (PyFrozenDict_CheckExact(self)) {
        return PyValue_DUP(PyValue_FromObjectBorrow(self));
    }

    PyObject *copy = anydict_copy_untracked((PyObject*)self);
    if (copy != NULL) {
        _PyObject_GC_TRACK(copy);
    }
    return _PyValue_FromObjectResult(copy);
}

PyDoc_STRVAR(frozendict_doc,
"frozendict() -> new empty immutable dictionary\n"
"frozendict(mapping) -> new immutable dictionary initialized from a mapping\n"
"    object's (key, value) pairs\n"
"frozendict(iterable) -> new immutable dictionary initialized as if via:\n"
"    d = {}\n"
"    for k, v in iterable:\n"
"        d[k] = v\n"
"    d = frozendict(d)\n"
"frozendict(**kwargs) -> new immutable dictionary initialized with the name=value\n"
"    pairs in the keyword argument list.  For example:  frozendict(one=1, two=2)");

PyTypeObject PyFrozenDict_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    .tp_name = "frozendict",
    .tp_basicsize = sizeof(PyFrozenDictObject),
    .tp_dealloc = dict_dealloc,
    .tp_repr = frozendict_repr,
    .tp_as_number = &frozendict_as_number,
    .tp_as_sequence = &dict_as_sequence,
    .tp_as_mapping = &frozendict_as_mapping,
    .tp_hash = frozendict_hash,
    .tp_getattro = PyObject_GenericGetAttr,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC
                | Py_TPFLAGS_BASETYPE
                | _Py_TPFLAGS_MATCH_SELF | Py_TPFLAGS_MAPPING,
    .tp_doc = frozendict_doc,
    .tp_traverse = dict_traverse,
    .tp_clear = dict_tp_clear,
    .tp_richcompare = dict_richcompare,
    .tp_iter = dict_iter,
    .tp_methods = frozendict_methods,
    .tp_alloc = _PyType_AllocNoTrack,
    .tp_new = frozendict_new,
    .tp_free = PyObject_GC_Del,
    .tp_vectorcall = _PyValue_VectorcallThunk,
    .tp_value_vectorcall = (_Py_valuefunc)frozendict_vectorcall,
    .tp_version_tag = _Py_TYPE_VERSION_FROZENDICT,
    .tp_value = {
        .nb_or = _Py_VALUE_SLOT_INIT(nb_or, frozendict_or_value),
        .subscript = _Py_VALUE_SLOT_INIT(subscript, dict_subscript_value),
        .contains = _Py_VALUE_SLOT_INIT(contains, dict_contains_value),
        .richcompare = _Py_VALUE_SLOT_INIT(richcompare, dict_richcompare_value),
    },
};
