#ifndef Py_INTERNAL_DICT_H
#define Py_INTERNAL_DICT_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_object.h"               // PyManagedDictPointer
#include "pycore_pyatomic_ft_wrappers.h" // FT_ATOMIC_LOAD_SSIZE_ACQUIRE
#include "pycore_value.h"             // PyValue
#include "pycore_stats.h"

// The caller keeps both borrowed inputs alive throughout this nonescaping
// lookup.  A hit returns an owned canonical value; NULL declines without
// changing either input, the table, or the current exception.
PyAPI_FUNC(PyValue) _PyDict_TryGetFirstProbeValue(PyValueBorrow container,
                                                 PyValueBorrow key);

// Same nonescaping lookup as _PyDict_TryGetFirstProbeValue, returning a
// borrowed value (NULL on decline) so callers can duplicate only when needed.
PyAPI_FUNC(PyValueBorrow) _PyDict_TryGetFastBorrow(PyValueBorrow container,
                                                   PyValueBorrow key);

// Delete an item from a dict if a predicate is true
// Returns -1 on error, 1 if the item was deleted, 0 otherwise
// Export for '_asyncio' shared extension
PyAPI_FUNC(int) _PyDict_DelItemIf(PyObject *mp, PyObject *key,
                                  int (*predicate)(PyObject *value, void *arg),
                                  void *arg);
PyAPI_FUNC(int) _PyDict_DelItemIfValue(PyObject *mp, PyValueBorrow key,
                                       int (*predicate)(PyObject *value, void *arg),
                                       void *arg);

// Atomically replace an existing value if it is expected (by identity).
// Return 1 if replaced, 0 if absent or different, or -1 on error.
extern int _PyDict_ReplaceItemIf(PyObject *dict, PyObject *key,
                               PyObject *expected, PyObject *replacement);

// "KnownHash" variants
// Export for '_asyncio' shared extension
Py_VALUE_COMPAT(_PyDict_SetValue_KnownHash)
PyAPI_FUNC(int) _PyDict_SetItem_KnownHash(PyObject *mp, PyObject *key,
                                          PyObject *item, Py_hash_t hash);
// Export for '_asyncio' shared extension
PyAPI_FUNC(int) _PyDict_DelItem_KnownHash(PyObject *mp, PyObject *key,
                                          Py_hash_t hash);

// Exported for external JIT support
PyAPI_FUNC(int) _PyDict_DelItem_KnownHash_LockHeld(PyObject *mp, PyObject *key,
                                              Py_hash_t hash);

extern int _PyDict_Contains_KnownHash(PyObject *, PyObject *, Py_hash_t);

extern void _PyDict_ClearKeysVersionLockHeld(PyObject *mp);

extern int _PyDict_HasOnlyStringKeys(PyObject *mp);

PyAPI_FUNC(PyObject *) _PyDict_Subscript(PyObject *self, PyObject *key);
PyAPI_FUNC(int) _PyDict_StoreSubscript(PyObject *self, PyObject *key, PyObject *value);

// Export for '_ctypes' shared extension
PyAPI_FUNC(Py_ssize_t) _PyDict_SizeOf(PyDictObject *);

extern Py_ssize_t _PyDict_SizeOf_LockHeld(PyDictObject *);

#define _PyDict_HasSplitTable(d) ((d)->ma_values != NULL)

/* Like PyDict_Merge, but override can be 0, 1 or 2.  If override is 0,
   the first occurrence of a key wins, if override is 1, the last occurrence
   of a key wins, if override is 2, a KeyError with conflicting key as
   argument is raised.
*/
PyAPI_FUNC(int) _PyDict_MergeUniq(PyObject *mp, PyObject *other, PyObject **dupkey);

extern void _PyDict_DebugMallocStats(FILE *out);


/* _PyDictView */

typedef struct {
    PyObject_HEAD
    PyDictObject *dv_dict;
} _PyDictViewObject;

typedef struct {
    PyObject_HEAD
    PyDictObject *di_dict; /* Set to NULL when iterator is exhausted */
    Py_ssize_t di_used;
    Py_ssize_t di_pos;
    PyObject *di_result;   /* reusable result tuple for iteritems, made with the first pair */
    Py_ssize_t len;
} _PyDictIterObject;

extern PyObject* _PyDictView_New(PyObject *, PyTypeObject *);
extern PyObject* _PyDictView_Intersect(PyObject* self, PyObject *other);

/* Borrowed live dict/key inputs; hash must match the canonical language key.
 * Return 1 with an independently owned value, 0 if absent, -1 on error.
 * The output is NULL1 on absence/error; caller owns any prior output contents.
 * Like PyDict_GetItemRef(), a lookup whose keys run no Python succeeds with
 * an unrelated exception pending and leaves it pending. */
PyAPI_FUNC(int) _PyDict_GetValue_KnownHash(PyDictObject *, PyValueBorrow, Py_hash_t, PyValue *);
#define _PyDict_GetValue_KnownHash(D, K, H, R) \
    (_PyDict_GetValue_KnownHash)(D, PyValue_Borrow(K), H, R)

/* Presence-only known-hash lookup: returns 1 if present, 0 if absent, -1 on error,
 * without acquiring or releasing the mapped value. */
PyAPI_FUNC(int) _PyDict_ContainsValue_KnownHash(PyDictObject *, PyValueBorrow, Py_hash_t);
#define _PyDict_ContainsValue_KnownHash(D, K, H) \
    (_PyDict_ContainsValue_KnownHash)(D, PyValue_Borrow(K), H)

#ifndef Py_GIL_DISABLED
/* Callback-free lookup in a Unicode-only exact dict (dk_kind != DICT_KEYS_GENERAL):
 * returns the borrowed dict key if present, or NULL if absent. */
PyAPI_FUNC(PyObject *) _PyDict_FindUnicodeKey_KnownHash(
    PyDictObject *, PyObject *, Py_hash_t);
#endif

/* The value forms that take a borrowed key: as PyDict_GetItemRef(),
 * PyDict_SetItem(), PyDict_DelItem() and PyDict_Contains(). They are internal,
 * like every function that takes or returns a PyValueBorrow: the operations
 * that make, read or retain a borrow are internal. GetValue initializes its
 * output to PyValue_NULL and returns 1 with an owned value, 0 if absent, or
 * -1 with an exception; SetValue retains its borrowed inputs. Each has a
 * reader macro, so the core passes owners and borrows alike. */
PyAPI_FUNC(int) PyDict_GetValue(PyObject *, PyValueBorrow, PyValue *);
PyAPI_FUNC(int) PyDict_SetValue(PyObject *, PyValueBorrow, PyValueBorrow);
PyAPI_FUNC(int) PyDict_DelValue(PyObject *, PyValueBorrow);
PyAPI_FUNC(int) PyDict_ContainsValue(PyObject *, PyValueBorrow);
/* Like PyDict_SetValue(), but also stores 1 into *stored_out at the exact
 * moment the new value is published in the dict table (after all pre-store
 * dict watchers and key __eq__ callbacks, and before releasing any displaced
 * old value). Initializes *stored_out = 0 on entry when stored_out != NULL.
 * When displaced_out != NULL, initializes *displaced_out = PyValue_NULL on
 * entry and transfers ownership of any displaced old value into *displaced_out
 * instead of closing it inside the store. */
PyAPI_FUNC(int) _PyDict_SetValueReportStore(PyObject *, PyValueBorrow,
                                            PyValueBorrow, int *, PyValue *);
#define PyDict_GetValue(D, K, R) (PyDict_GetValue)(D, PyValue_Borrow(K), R)
#define PyDict_SetValue(D, K, V) \
    (PyDict_SetValue)(D, PyValue_Borrow(K), PyValue_Borrow(V))
#define _PyDict_SetValueReportStore(D, K, V, S, R) \
    (_PyDict_SetValueReportStore)(D, PyValue_Borrow(K), PyValue_Borrow(V), S, R)
#define PyDict_DelValue(D, K) (PyDict_DelValue)(D, PyValue_Borrow(K))
#define PyDict_ContainsValue(D, K) (PyDict_ContainsValue)(D, PyValue_Borrow(K))
/* The same operations for a caller that has proven the container: a dict or
 * frozendict for the readers, a dict for SetValue and DelValue, with a
 * language-value key. They assert what the public entries test. */
PyAPI_FUNC(int) _PyDict_GetValue(PyDictObject *, PyValueBorrow, PyValue *);
#ifndef Py_GIL_DISABLED
PyAPI_FUNC(int) _PyDict_GetUnicodeValue(PyDictObject *, PyObject *, PyValue *);
#endif
PyAPI_FUNC(int) _PyDict_GetStrValue(PyDictObject *, PyObject *, PyValue *);
PyAPI_FUNC(int) _PyDict_SetValue(PyDictObject *, PyValueBorrow, PyValueBorrow);
PyAPI_FUNC(int) _PyDict_DelValue(PyDictObject *, PyValueBorrow);
PyAPI_FUNC(int) _PyDict_ContainsValue(PyDictObject *, PyValueBorrow);
#define _PyDict_GetValue(D, K, R) (_PyDict_GetValue)(D, PyValue_Borrow(K), R)
#define _PyDict_SetValue(D, K, V) \
    (_PyDict_SetValue)(D, PyValue_Borrow(K), PyValue_Borrow(V))
#define _PyDict_DelValue(D, K) (_PyDict_DelValue)(D, PyValue_Borrow(K))
#define _PyDict_ContainsValue(D, K) (_PyDict_ContainsValue)(D, PyValue_Borrow(K))
/* As PyDict_Pop(): 1 with the removed value as an owner in *result (which may
 * be NULL), 0 if absent, -1 with an exception. */
PyAPI_FUNC(int) PyDict_PopValue(PyObject *, PyValueBorrow, PyValue *);
PyAPI_FUNC(int) _PyDict_PopValue(PyDictObject *, PyValueBorrow, PyValue *);
PyAPI_FUNC(int) _PyDict_PopValue_KnownHash(PyDictObject *, PyValueBorrow, Py_hash_t, PyValue *);
#define PyDict_PopValue(D, K, R) (PyDict_PopValue)(D, PyValue_Borrow(K), R)
#define _PyDict_PopValue(D, K, R) (_PyDict_PopValue)(D, PyValue_Borrow(K), R)
#define _PyDict_PopValue_KnownHash(D, K, H, R) \
    (_PyDict_PopValue_KnownHash)(D, PyValue_Borrow(K), H, R)
/* As PyDict_SetItemString(): retains its borrowed value. */
PyAPI_FUNC(int) PyDict_SetValueString(PyObject *, const char *, PyValueBorrow);
#define PyDict_SetValueString(D, S, V) \
    (PyDict_SetValueString)(D, S, PyValue_Borrow(V))
/* Return 1 with independent owners for requested key/value outputs, 0 at end,
 * or -1 on error. Optional output slots must be distinct; non-success sets
 * them to NULL1. Capture is allocation-free; only success advances the cursor.
 * As with dict iteration, owners do not make key mutation during iteration
 * safe. The borrowed dict must remain live throughout each call. */
PyAPI_FUNC(int) _PyDict_NextValue(PyDictObject *, Py_ssize_t *, PyValue *, PyValue *, Py_hash_t *);
/* The step of an exact dict item iterator (PyDictIterItem_Type) for the
 * interpreter's loop word: status 0 the pair, 1 the end, -1 raised. */
PyAPI_FUNC(_PyStatusValue) _PyRop_DictItemsStep(PyValueBorrow);
/* Borrowed iteration for core code that must not allocate or fail, such as
 * finalization and fault dumps: return 1 with borrowed key/value views, or 0
 * at the end. Never sets an exception. The views are valid only while the
 * entry stays in the dict, so the caller must not run code that can mutate
 * it between reading and using them. */
PyAPI_FUNC(int) _PyDict_NextBorrowed(PyObject *, Py_ssize_t *, PyValueBorrow *, PyValueBorrow *);
/* Same owned-entry contract, with a snapshot of the cached source key hash. */
Py_VALUE_COMPAT(_PyDict_NextValue)
PyAPI_FUNC(int) _PyDict_NextEntryRefKnownHash(
    PyObject *, Py_ssize_t *, PyObject **, PyObject **, Py_hash_t *);
/* KnownHash borrows canonical key/value; Take2 variants consume two independent
 * strong owners on EVERY exit, including validation/hash/allocation failures.
 * Return 0/-1. An error after publication does not roll back the mutation. */
/* 0 inserted and 1 existing are BOTH successful; requested output is owned.
 * Only -1 is an error and guarantees NULL1 output. Inputs are borrowed. */
PyAPI_FUNC(int) _PyDict_SetDefaultValue(PyObject *, PyValueBorrow, PyValueBorrow, PyValue *);
#define _PyDict_SetDefaultValue(D, K, V, R) \
    (_PyDict_SetDefaultValue)(D, PyValue_Borrow(K), PyValue_Borrow(V), R)

PyAPI_FUNC(int) _PyDict_SetValue_KnownHash(PyDictObject *, PyValueBorrow, PyValueBorrow, Py_hash_t);
#define _PyDict_SetValue_KnownHash(D, K, V, H) \
    (_PyDict_SetValue_KnownHash)(D, PyValue_Borrow(K), PyValue_Borrow(V), H)
PyAPI_FUNC(int) _PyDict_SetValue_Take2(PyDictObject *, PyValue, PyValue);
PyAPI_FUNC(int) _PyDict_SetValue_Take2_KnownHash(PyDictObject *, PyValue, PyValue, Py_hash_t);
/* Borrow independently owning snapshots with stable address/contents through
 * every callback. Strides are nonnegative PyValue element counts (zero is
 * allowed). Return a new dict or NULL with an error; never consume the arrays. */
PyAPI_FUNC(PyObject *) _PyDict_FromValueItems(const PyValue *, Py_ssize_t,
                                            const PyValue *, Py_ssize_t, Py_ssize_t);
PyAPI_FUNC(PyObject *) _PyDict_NewPresizedUnicode(Py_ssize_t minused);

/* Immutable descriptor for constructing a small combined exact-Unicode dict
 * with 1..8 distinct pre-hashed compile-time string keys without probing. */
typedef struct _PyDictFixedKeysDesc {
    uint8_t n;
    uint8_t log2_size;
    uint8_t log2_index_bytes;
    uint8_t usable_rem;
    int8_t indices[16];
    PyObject *keys[8];
} _PyDictFixedKeysDesc;

/* Validate 1..8 distinct exact-Unicode keys, ensure cached hashes, and
 * populate *desc using CPython's authoritative dict sizing and probing
 * recurrence. Returns 1 on success, 0 if ineligible (non-exact/duplicate). */
PyAPI_FUNC(int) _PyDict_BuildFixedKeysDesc(PyObject *const *keys,
                                           Py_ssize_t n,
                                           _PyDictFixedKeysDesc *desc);

/* other API */

typedef struct {
    /* Cached hash code of me_key. */
    Py_hash_t me_hash;
    PyValue me_key;
    PyValue me_value; /* This field is only meaningful for combined tables */
} PyDictKeyEntry;

typedef struct {
    PyObject *me_key;   /* The key must be Unicode and have hash. */
    PyValue me_value; /* This field is only meaningful for combined tables */
} PyDictUnicodeEntry;

extern PyDictKeysObject *_PyDict_EmptyKeys(void);
extern PyDictKeysObject *_PyDict_NewKeysForClass(PyHeapTypeObject *);
extern void _PyDict_RemoveKeysForClass(PyHeapTypeObject *);
extern int _PyDict_TraverseKeysForClass(PyHeapTypeObject *, visitproc, void *);
extern int _PyDict_TraverseUnicodeKeys(PyObject *, visitproc, void *);
extern PyObject *_PyDict_FromKeys(PyObject *, PyObject *, PyObject *);

/* Implementations of the `|` and `|=` operators for dict, used by the
 * specializing interpreter. */
extern PyObject *_PyDict_Or(PyObject *self, PyObject *other);
extern PyObject *_PyDict_IOr(PyObject *self, PyObject *other);

/* Gets a version number unique to the current state of the keys of dict, if possible.
 * Returns the version number, or zero if it was not possible to get a version number.
 * Exported for external JIT support */
PyAPI_FUNC(uint32_t) _PyDictKeys_GetVersionForCurrentState(
        PyInterpreterState *interp, PyDictKeysObject *dictkeys);

/* Gets a version number unique to the current state of the keys of dict, if possible.
 *
 * In free-threaded builds ensures that the dict can be used for lock-free
 * reads if a version was assigned.
 *
 * The caller must hold the per-object lock on dict.
 *
 * Returns the version number, or zero if it was not possible to get a version number.
 * Exported for external JIT support */
PyAPI_FUNC(uint32_t) _PyDict_GetKeysVersionForCurrentState(
        PyInterpreterState *interp, PyDictObject *dict);

extern size_t _PyDict_KeysSize(PyDictKeysObject *keys);

extern void _PyDictKeys_DecRef(PyDictKeysObject *keys);

/* _Py_dict_lookup() returns index of entry which can be used like DK_ENTRIES(dk)[index].
 * -1 when no entry found, -3 when compare raises error.
 * Exported for external JIT support
 */
PyAPI_FUNC(Py_ssize_t) _Py_dict_lookup(PyDictObject *mp, PyValueBorrow key, Py_hash_t hash, PyValueBorrow *value_addr);
#define _Py_dict_lookup(MP, K, H, V) (_Py_dict_lookup)(MP, PyValue_Borrow(K), H, V)
extern Py_ssize_t _Py_dict_lookup_threadsafe_value(PyDictObject *mp, PyObject *key, Py_hash_t hash, PyValue *value_addr);

extern int _PyDict_GetMethodValue(PyDictObject *dict, PyObject *name, PyValue *method);

// Exported for external JIT support
/* Exact Unicode metadata name; owned output/NULL1, DKIX index/error codes.
 * Caller roots both inputs and validates current keys/layout before using ix. */
PyAPI_FUNC(Py_ssize_t) _PyDict_LookupIndexAndOwnedValue(PyDictObject *, PyObject *, PyValue *);
PyAPI_FUNC(Py_ssize_t) _PyDict_LookupIndex(PyDictObject *, PyObject *);
PyAPI_FUNC(Py_ssize_t) _PyDictKeys_StringLookup(PyDictKeysObject* dictkeys, PyObject *key);

/* Look up a string key in an all unicode dict keys, assign the keys object a version, and
 * store it in version.
 *
 * Returns DKIX_ERROR if key is not a string or if the keys object is not all
 * strings.
 *
 * Returns DKIX_EMPTY if the key is not present.
 *
 * Exported for external JIT support
 */
PyAPI_FUNC(Py_ssize_t) _PyDictKeys_StringLookupAndVersion(PyDictKeysObject* dictkeys, PyObject *key, uint32_t *version);
PyAPI_FUNC(Py_ssize_t) _PyDictKeys_StringLookupSplit(PyDictKeysObject* dictkeys, PyObject *key);
// Return the borrowed source dictionary, or NULL if absent or on error.
PyAPI_FUNC(PyObject *) _PyDict_LoadGlobalValue(PyDictObject *, PyDictObject *, PyObject *, PyValue *);

// Loads the __builtins__ object from the globals dict. Returns a new reference.
// Every caller takes `globals` from a public entry (PyEval_EvalCode*,
// PyFrame_New, PyFunction_NewWithQualName), so this keeps its check.
extern PyObject *_PyDict_LoadBuiltinsFromGlobals(PyObject *globals);

/* Consumes references to key and value */
Py_VALUE_COMPAT(_PyDict_SetValue_Take2)
PyAPI_FUNC(int) _PyDict_SetItem_Take2(PyDictObject *op, PyObject *key, PyObject *value);
Py_VALUE_COMPAT(_PyDict_SetValue_Take2_KnownHash)
PyAPI_FUNC(int) _PyDict_SetItem_Take2_KnownHash(PyDictObject *op, PyObject *key, PyObject *value, Py_hash_t hash);
// Exported for external JIT support
extern int _PyDict_IsBuiltinGetItemDescriptor(PyObject *descr);
PyAPI_FUNC(int) _PyDict_SetItem_LockHeld(PyDictObject *dict, PyObject *name, PyObject *value);
PyAPI_FUNC(int) _PyDict_SetValue_LockHeld(PyDictObject *dict, PyObject *name, PyValueBorrow value);
// Export for '_asyncio' shared extension
PyAPI_FUNC(int) _PyDict_SetItem_KnownHash_LockHeld(PyDictObject *mp, PyObject *key,
                                                   PyObject *value, Py_hash_t hash);
// Export for '_asyncio' shared extension
Py_VALUE_ENTRY PyAPI_FUNC(int) _PyDict_GetItemRef_KnownHash_LockHeld(PyDictObject *op, PyObject *key, Py_hash_t hash, PyObject **result);
Py_VALUE_COMPAT(_PyDict_GetValue_KnownHash)
PyAPI_FUNC(int) _PyDict_GetItemRef_KnownHash(PyDictObject *op, PyObject *key, Py_hash_t hash, PyObject **result);
Py_VALUE_ENTRY extern int _PyDict_GetItemRef_Unicode_LockHeld(PyDictObject *op, PyObject *key, PyObject **result);
/* Store value (PyValue_NULL deletes) under name in the non-managed instance
   dict at dictptr, creating the dict if needed. */
PyAPI_FUNC(int) _PyObjectDict_SetValue(PyTypeObject *tp, PyObject *obj, PyObject **dictptr, PyObject *name, PyValueBorrow value);
#define _PyObjectDict_SetValue(T, O, P, N, V) \
    (_PyObjectDict_SetValue)(T, O, P, N, PyValue_Borrow(V))

extern int _PyDict_Pop_KnownHash(
    PyDictObject *dict,
    PyObject *key,
    Py_hash_t hash,
    PyObject **result);

/* Remove the entry in a combined dict whose cached hash matches hash and
 * whose mapped value is expected_value by object identity, without invoking
 * user __eq__ callbacks.  Transfers owned removed key/value into *key_out /
 * *value_out when non-NULL so callers can defer decrefs until invariants are
 * restored.  Returns 1 if removed, 0 if absent. */
PyAPI_FUNC(int) _PyDict_PopByValueIdentity_KnownHash_LockHeld(
    PyDictObject *dict,
    Py_hash_t hash,
    PyObject *expected_value,
    PyValue *key_out,
    PyObject **value_out);

extern void _PyDict_Clear_LockHeld(PyObject *op);

#ifdef Py_GIL_DISABLED
PyAPI_FUNC(void) _PyDict_EnsureSharedOnRead(PyDictObject *mp);
#endif

// Export for '_elementtree' shared extension
PyAPI_FUNC(PyObject*) _PyDict_CopyAsDict(PyObject *op);

#define DKIX_EMPTY (-1)
#define DKIX_DUMMY (-2)  /* Used internally */
#define DKIX_ERROR (-3)
#define DKIX_KEY_CHANGED (-4) /* Used internally */

typedef enum {
    DICT_KEYS_GENERAL = 0,
    DICT_KEYS_UNICODE = 1,
    DICT_KEYS_SPLIT = 2
} DictKeysKind;

/* See dictobject.c for actual layout of DictKeysObject.
 * Packed to a 24-byte header on 64-bit so a minimum 8-slot Unicode table
 * (24B header + 8B indices + 5 * 16B entries = 112B) fits in the 112B
 * mimalloc bin with entries[0..1] 16-byte aligned inside cache line 0. */
struct _dictkeysobject {
    int32_t dk_refcnt;

    /* Version number -- Reset to 0 by any modification to keys */
    uint32_t dk_version;

    /* Size of the hash table (dk_indices). It must be a power of 2. */
    uint8_t dk_log2_size;

    /* Size of the hash table (dk_indices) by bytes. */
    uint8_t dk_log2_index_bytes;

    /* Kind of keys */
    uint8_t dk_kind;

#ifdef Py_GIL_DISABLED
    /* Lock used to protect shared keys */
    PyMutex dk_mutex;
#endif

    /* Number of usable entries in dk_entries. */
    int32_t dk_usable;

    /* Number of used entries in dk_entries. */
    Py_ssize_t dk_nentries;


    /* Actual hash table of dk_size entries. It holds indices in dk_entries,
       or DKIX_EMPTY(-1) or DKIX_DUMMY(-2).

       Indices must be: 0 <= indice < USABLE_FRACTION(dk_size).

       The size in bytes of an indice depends on dk_size:

       - 1 byte if dk_size <= 0xff (char*)
       - 2 bytes if dk_size <= 0xffff (int16_t*)
       - 4 bytes if dk_size <= 0xffffffff (int32_t*)
       - 8 bytes otherwise (int64_t*)

       Dynamically sized, SIZEOF_VOID_P is minimum. */
    char dk_indices[];  /* char is required to avoid strict aliasing. */

    /* "PyDictKeyEntry or PyDictUnicodeEntry dk_entries[USABLE_FRACTION(DK_SIZE(dk))];" array follows:
       see the DK_ENTRIES() / DK_UNICODE_ENTRIES() functions below */
};

#if SIZEOF_VOID_P == 8
static_assert(sizeof(struct _dictkeysobject) == 24,
              "PyDictKeysObject header should stay 24 bytes on 64-bit");
static_assert(offsetof(struct _dictkeysobject, dk_indices) == 24,
              "PyDictKeysObject.dk_indices should start at offset 24 on 64-bit");
#endif

/* Shapes, built with Py_SHAPES.
 *
 * Each type with inline values owns a table of shapes.  A shape stands for
 * the attributes an instance has and the order in which they were added: it
 * is a path of transitions from the root, and shape i adds slot
 * shapes[i].slot to shape shapes[i].parent.  A slot is an index into the
 * type's shared keys, so a name has the same slot in every shape of a type.
 *
 * An instance keeps the index of its shape in PyDictValues.shape.  While the
 * instance has valid inline values and no __dict__, the shape describes the
 * insertion order bytes exactly.  Otherwise, and past the per-type limit, the
 * shape is _Py_SHAPE_NONE.  Specialised LOAD_ATTR and STORE_ATTR guard the
 * type version and then the shape, which proves the cached slot filled.
 */
#define _Py_SHAPE_ROOT 0
#define _Py_SHAPE_NONE 0xFF
#define _Py_SHAPE_MAX_PER_TYPE 64

typedef struct {
    uint32_t present;       // bit i is set when slot i holds a value
    uint8_t parent;         // _Py_SHAPE_NONE for the root
    uint8_t slot;           // the slot added to the parent
} _PyShape;

typedef struct {
    uint8_t nshapes;
    uint8_t capacity;
    _PyShape shapes[];
} _PyTypeShapes;

struct _instancekeysobject {
    PyTypeObject* dsk_owning_type;
#ifdef Py_SHAPES
    _PyTypeShapes *dsk_shapes;  // NULL for types without inline values
#endif
    // Remaining steady-state instances before dk_usable drops from 1 to 0.
    uint16_t dsk_slack_countdown;
    struct _dictkeysobject dsk_keys;
};

static inline struct _instancekeysobject *_PyDictKeys_AsSharedKeys(struct _dictkeysobject *keys)
{
    assert(keys->dk_kind == DICT_KEYS_SPLIT);
    return _Py_CONTAINER_OF(keys, struct _instancekeysobject, dsk_keys);
}

/* This must be no more than 250, for the prefix size to fit in one byte. */
#define SHARED_KEYS_MAX_SIZE 30
#define NEXT_LOG2_SHARED_KEYS_MAX_SIZE 6

/* Layout of dict values:
 *
 * The owning PyValue entries are preceded by an array of bytes holding
 * the insertion order and size.
 * [-1] = prefix size. [-2] = used size. size[-2-n...] = insertion order.
 */
struct _dictvalues {
    uint8_t capacity;
    uint8_t size;
    uint8_t embedded;
    uint8_t valid;
    // An index into the type's shapes, or _Py_SHAPE_NONE.  Every build has
    // it (it sits in the padding before values); only a shapes build sets
    // anything but _Py_SHAPE_NONE.
    uint8_t shape;
#ifdef Py_SHAPES
    // Order-tracking shape for embedded inline values (which omit the trailing
    // insertion_order[] byte array).  Preserved even when shape becomes
    // _Py_SHAPE_NONE upon __dict__ materialization.
    uint8_t order_shape;
    // Non-zero when embedded inline values had an entry deleted without
    // creating a new shape; reconstruct_embedded_order() skips NULL slots.
    uint8_t order_has_holes;
#endif
    // 1-based freelist size-class bucket (0 = not bucketed, 1 = 64B, 2 = 80B,
    // 3 = 96B) in bits 0..6; bit 7 (DICTVALUES_PRELOWER_TRACKED_BIT) is set
    // when prelower_cache tracks mutations to these inline values.
    uint8_t alloc_bucket;
    PyValue values[1];
};

#define DICTVALUES_ALLOC_BUCKET_MASK    0x7Fu
#define DICTVALUES_PRELOWER_TRACKED_BIT 0x80u

#if SIZEOF_VOID_P == 8
// The shape byte sits in the padding before values: shapes or not, the
// header is one word
static_assert(offsetof(PyDictValues, values) == 8,
              "PyDictValues.values follows a one-word header");
#endif

#define DK_LOG_SIZE(dk)  _Py_RVALUE((dk)->dk_log2_size)
#if SIZEOF_VOID_P > 4
#define DK_SIZE(dk)      (((int64_t)1)<<DK_LOG_SIZE(dk))
#else
#define DK_SIZE(dk)      (1<<DK_LOG_SIZE(dk))
#endif

static inline void* _DK_ENTRIES(PyDictKeysObject *dk) {
    int8_t *indices = (int8_t*)(dk->dk_indices);
    size_t index = (size_t)1 << dk->dk_log2_index_bytes;
    return (&indices[index]);
}

static inline PyDictKeyEntry* DK_ENTRIES(PyDictKeysObject *dk) {
    assert(dk->dk_kind == DICT_KEYS_GENERAL);
    return (PyDictKeyEntry*)_DK_ENTRIES(dk);
}
static inline PyDictUnicodeEntry* DK_UNICODE_ENTRIES(PyDictKeysObject *dk) {
    assert(dk->dk_kind != DICT_KEYS_GENERAL);
    return (PyDictUnicodeEntry*)_DK_ENTRIES(dk);
}

#define DK_IS_UNICODE(dk) ((dk)->dk_kind != DICT_KEYS_GENERAL)

#define DICT_VERSION_INCREMENT (1 << (DICT_MAX_WATCHERS + DICT_WATCHED_MUTATION_BITS))
#define DICT_WATCHER_MASK ((1 << DICT_MAX_WATCHERS) - 1)
#define DICT_WATCHER_AND_MODIFICATION_MASK ((1 << (DICT_MAX_WATCHERS + DICT_WATCHED_MUTATION_BITS)) - 1)
#define DICT_UNIQUE_ID_SHIFT (32)
#define DICT_UNIQUE_ID_MAX ((UINT64_C(1) << (64 - DICT_UNIQUE_ID_SHIFT)) - 1)

/* Internal one-shot bits in _ma_watcher_tag for prelower memo invalidation.
 * Uses bits 29..30, disjoint from DICT_WATCHER_MASK (bits 0..7),
 * DICT_WATCHED_MUTATION_BITS (bits 8..11), DICT_DEALLOC_HOOK_BIT (bit 31),
 * and DICT_UNIQUE_ID_SHIFT (bits 32..63). */
#define DICT_PRELOWER_OWNED_WATCHER_BIT (UINT64_C(1) << 29)
#define DICT_PRELOWER_TRACKED_BIT       (UINT64_C(1) << 30)

/* Internal bit in _ma_watcher_tag for deallocation-only hooks (e.g. _ctypes).
 * Uses bit 31, disjoint from DICT_WATCHER_MASK (bits 0..7),
 * DICT_WATCHED_MUTATION_BITS (bits 8..11), and DICT_UNIQUE_ID_SHIFT (bits 32..63). */
#define DICT_DEALLOC_HOOK_BIT (UINT64_C(1) << 31)

/* Export for '_ctypes' shared extension */
PyAPI_FUNC(void) _PyDict_SetDeallocHook(_PyDict_DeallocHook hook);
PyAPI_FUNC(void) _PyDict_SetDeallocHookBit(PyObject *dict);
PyAPI_FUNC(void) _PyDict_ClearDeallocHookBit(PyObject *dict);
PyAPI_FUNC(void) _PyDict_InvalidatePrelowerTracked(PyDictObject *mp);
PyAPI_FUNC(void) _PyDictValues_InvalidatePrelowerTracked(PyDictValues *values);

/* The first three dict watcher IDs are reserved for CPython,
 * so we don't need to check that they haven't been used */
#define BUILTINS_WATCHER_ID     0
#define GLOBALS_WATCHER_ID      1
#define MODULE_WATCHER_ID       2
#define FIRST_AVAILABLE_WATCHER 3
#define DICT_RESERVED_WATCHERS_MASK ((1 << FIRST_AVAILABLE_WATCHER) - 1)

static inline void
_PyDict_SetPrelowerTrackedBit(PyObject *dict)
{
    assert(PyDict_Check(dict));
    PyDictObject *mp = (PyDictObject *)dict;
    uint64_t tag = FT_ATOMIC_LOAD_UINT64_RELAXED(mp->_ma_watcher_tag);
    if ((tag & DICT_PRELOWER_TRACKED_BIT) != 0) {
        return;
    }
#ifdef Py_GIL_DISABLED
    for (;;) {
        if ((tag & DICT_PRELOWER_TRACKED_BIT) != 0) {
            return;
        }
        uint64_t next = tag | DICT_PRELOWER_TRACKED_BIT;
        if ((tag & (UINT64_C(1) << MODULE_WATCHER_ID)) == 0) {
            next |= (UINT64_C(1) << MODULE_WATCHER_ID) |
                    DICT_PRELOWER_OWNED_WATCHER_BIT;
        }
        if (_Py_atomic_compare_exchange_uint64(&mp->_ma_watcher_tag, &tag, next)) {
            return;
        }
    }
#else
    uint64_t add = DICT_PRELOWER_TRACKED_BIT;
    if ((tag & (UINT64_C(1) << MODULE_WATCHER_ID)) == 0) {
        add |= (UINT64_C(1) << MODULE_WATCHER_ID) |
               DICT_PRELOWER_OWNED_WATCHER_BIT;
    }
    mp->_ma_watcher_tag = tag | add;
#endif
}

#ifdef Py_SHAPES
static inline void
_PyDictValues_SetPrelowerTrackedBit(PyDictValues *values)
{
    uint8_t b = FT_ATOMIC_LOAD_UINT8(values->alloc_bucket);
    if ((b & DICTVALUES_PRELOWER_TRACKED_BIT) != 0) {
        return;
    }
    /* Clear shape to _Py_SHAPE_NONE (preserving order_shape) so shape-guarded
     * AttrWrite fast paths route through store_instance_attr_lock_held(), and
     * _PyRop_ValuesSlotReady() rejects AttrWrite.Instance while bit 7 is set. */
    FT_ATOMIC_STORE_UINT8(values->shape, _Py_SHAPE_NONE);
    FT_ATOMIC_STORE_UINT8(values->alloc_bucket,
                          (uint8_t)(b | DICTVALUES_PRELOWER_TRACKED_BIT));
}
#endif


PyAPI_FUNC(void)
_PyDict_SendEvent(int watcher_bits,
                  PyDict_WatchEvent event,
                  PyDictObject *mp,
                  PyValueBorrow key,
                  PyValueBorrow value);

static inline void
_PyDict_NotifyEvent(PyDict_WatchEvent event,
                    PyDictObject *mp,
                    PyValueBorrow key,
                    PyValueBorrow value)
{
    assert(Py_REFCNT((PyObject*)mp) > 0);
    uint64_t tag = FT_ATOMIC_LOAD_UINT64_ACQUIRE(mp->_ma_watcher_tag);
    int watcher_bits = (int)(tag & DICT_WATCHER_MASK);
    if (Py_UNLIKELY(tag & DICT_PRELOWER_TRACKED_BIT)) {
        if ((tag & DICT_PRELOWER_OWNED_WATCHER_BIT) != 0) {
            watcher_bits &= ~(1 << MODULE_WATCHER_ID);
        }
        if (watcher_bits) {
            RARE_EVENT_STAT_INC(watched_dict_modification);
            _PyDict_SendEvent(watcher_bits, event, mp, key, value);
        }
        _PyDict_InvalidatePrelowerTracked(mp);
        return;
    }
    if (watcher_bits) {
        RARE_EVENT_STAT_INC(watched_dict_modification);
        _PyDict_SendEvent(watcher_bits, event, mp, key, value);
    }
}
#define _PyDict_NotifyEvent(E, MP, K, V) \
    (_PyDict_NotifyEvent)(E, MP, PyValue_Borrow(K), PyValue_Borrow(V))

extern PyDictObject *_PyObject_MaterializeManagedDict(PyObject *obj);

PyAPI_FUNC(PyObject *)_PyDict_FromItems(
        PyObject *const *keys, Py_ssize_t keys_offset,
        PyObject *const *values, Py_ssize_t values_offset,
        Py_ssize_t length);

static inline uint8_t *
get_insertion_order_array(PyDictValues *values)
{
    return (uint8_t *)&values->values[values->capacity];
}

static inline void
_PyDictValues_AddToInsertionOrder(PyDictValues *values, Py_ssize_t ix)
{
    assert(ix < SHARED_KEYS_MAX_SIZE);
    int size = values->size;
    assert(size < values->capacity);
    assert(((uint8_t)ix) == ix);
#ifdef Py_SHAPES
    if (!values->embedded) {
        uint8_t *array = get_insertion_order_array(values);
        FT_ATOMIC_STORE_UINT8_RELAXED(array[size], (uint8_t)ix);
    }
#else
    uint8_t *array = get_insertion_order_array(values);
    FT_ATOMIC_STORE_UINT8_RELAXED(array[size], (uint8_t)ix);
#endif
    FT_ATOMIC_STORE_UINT8_RELEASE(values->size, size+1);
}

static inline void
_PyDictValues_SetShape(PyDictValues *values, uint8_t shape)
{
#ifdef Py_SHAPES
    values->shape = shape;
    if (shape != _Py_SHAPE_NONE) {
        values->order_shape = shape;
    }
#else
    (void)shape;
    values->shape = _Py_SHAPE_NONE;
#endif
}

// Without Py_SHAPES no instance has a shape.
static inline uint32_t
_PyObject_Shape(PyObject *obj)
{
#ifdef Py_SHAPES
    return _PyObject_InlineValues(obj)->shape;
#else
    (void)obj;
    return _Py_SHAPE_NONE;
#endif
}

/* The shape handlers' read of the slot at offset, a new count.  The
   current type and shape guards prove that the slot is filled. */
static inline PyValue
_PyObject_ShapeReadDup(PyObject *owner, uint32_t offset)
{
    PyValueBorrow found = PyValue_Borrow(*_PyObject_ValueSlot(owner, offset));
    assert(!PyValue_IsNull(found));
    return PyValue_DUP(found);
}

#ifdef Py_SHAPES
static_assert(SHARED_KEYS_MAX_SIZE <= 32, "_PyShape.present is 32 bits wide");
static_assert(_Py_SHAPE_MAX_PER_TYPE < _Py_SHAPE_NONE, "shape index overflow");

static inline _PyTypeShapes *
_PyType_Shapes(PyTypeObject *tp)
{
    PyDictKeysObject *keys = ((PyHeapTypeObject *)tp)->ht_cached_keys;
    return _PyDictKeys_AsSharedKeys(keys)->dsk_shapes;
}

static inline int
_PyShape_HasSlot(PyTypeObject *tp, uint8_t shape, Py_ssize_t slot)
{
    assert(shape < _PyType_Shapes(tp)->nshapes);
    return (_PyType_Shapes(tp)->shapes[shape].present >> slot) & 1;
}

// The shape reached from FROM by adding SLOT, or _Py_SHAPE_NONE past the
// per-type limit.  Never sets an exception.  Exported for the test cases of
// _testinternalcapi.
PyAPI_FUNC(uint8_t) _PyShape_Add(PyTypeObject *tp, uint8_t from, Py_ssize_t slot);

/* Nomination and an already committed VM store must not grow metadata. */
static inline uint8_t
_PyShape_FindTransition(PyTypeObject *tp, uint8_t from, Py_ssize_t slot)
{
    if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
        !(tp->tp_flags & Py_TPFLAGS_INLINE_VALUES)) {
        return _Py_SHAPE_NONE;
    }
    PyDictKeysObject *keys = ((PyHeapTypeObject *)tp)->ht_cached_keys;
    if (keys == NULL || keys->dk_kind != DICT_KEYS_SPLIT) {
        return _Py_SHAPE_NONE;
    }
    _PyTypeShapes *shapes = _PyDictKeys_AsSharedKeys(keys)->dsk_shapes;
    if (shapes == NULL || from >= shapes->nshapes) {
        return _Py_SHAPE_NONE;
    }
    for (int i = from + 1; i < shapes->nshapes; i++) {
        _PyShape *shape = &shapes->shapes[i];
        if (shape->parent == from && shape->slot == slot) {
            return (uint8_t)i;
        }
    }
    return _Py_SHAPE_NONE;
}

/* Whether adding SLOT to an instance in shape FROM needs a transition that
 * does not exist yet and that _PyShape_Add() can still create.  A store that
 * must not grow metadata leaves such an addition to one that may. */
static inline bool
_PyShape_TransitionMissing(PyTypeObject *tp, uint8_t from, Py_ssize_t slot)
{
    return from == _Py_SHAPE_NONE ||
        _PyShape_FindTransition(tp, from, slot) == _Py_SHAPE_NONE;
}
#endif

// Follow the addition of slot IX to the inline VALUES of an instance of TP.
static inline void
_PyDictValues_ShapeAfterAdd(PyTypeObject *tp, PyDictValues *values, Py_ssize_t ix)
{
#ifdef Py_SHAPES
    if (values->shape != _Py_SHAPE_NONE) {
        values->shape = _PyShape_Add(tp, values->shape, ix);
    }
#else
    (void)tp;
    (void)values;
    (void)ix;
#endif
}

// Exported for external JIT support
/* Borrowed canonical inputs; return 0/-1 after fresh checked lookup. */
PyAPI_FUNC(int)
_PyDict_InsertSplitValue(PyDictObject *mp, PyValue key, PyValue value, Py_ssize_t ix);

static inline size_t
shared_keys_usable_size(PyDictKeysObject *keys)
{
    // dk_usable will decrease for each instance that is created and each
    // value that is added.  dk_nentries will increase for each value that
    // is added.  We want to always return the right value or larger.
    // We therefore increase dk_nentries first and we decrease dk_usable
    // second, and conversely here we read dk_usable first and dk_entries
    // second (to avoid the case where we read entries before the increment
    // and read usable after the decrement)
    Py_ssize_t dk_usable = (Py_ssize_t)FT_ATOMIC_LOAD_INT(keys->dk_usable);
    Py_ssize_t dk_nentries = FT_ATOMIC_LOAD_SSIZE_ACQUIRE(keys->dk_nentries);
    return dk_nentries + dk_usable;
}

static inline size_t
_PyInlineValuesSize(PyTypeObject *tp)
{
    PyDictKeysObject *keys = ((PyHeapTypeObject*)tp)->ht_cached_keys;
    assert(keys != NULL);
    size_t size = shared_keys_usable_size(keys);
#ifdef Py_SHAPES
    return offsetof(PyDictValues, values) + size * sizeof(PyValue);
#else
    size_t prefix_size = _Py_SIZE_ROUND_UP(size, sizeof(PyValue));
    assert(prefix_size < 256);
    return prefix_size + offsetof(PyDictValues, values) + size * sizeof(PyValue);
#endif
}

int
_PyDict_DetachFromObject(PyDictObject *dict, PyObject *obj);

// Enables per-thread ref counting on this dict in the free threading build
extern void _PyDict_EnablePerThreadRefcounting(PyObject *op);

PyDictObject *_PyObject_MaterializeManagedDict_LockHeld(PyObject *);

// See `_Py_INCREF_TYPE()` in pycore_object.h
#ifndef Py_GIL_DISABLED
#  define _Py_INCREF_DICT Py_INCREF
#  define _Py_DECREF_DICT Py_DECREF
#  define _Py_INCREF_BUILTINS Py_INCREF
#  define _Py_DECREF_BUILTINS Py_DECREF
#else
static inline Py_ssize_t
_PyDict_UniqueId(PyDictObject *mp)
{
    return (Py_ssize_t)(FT_ATOMIC_LOAD_UINT64_RELAXED(mp->_ma_watcher_tag) >> DICT_UNIQUE_ID_SHIFT);
}

static inline void
_Py_INCREF_DICT(PyObject *op)
{
    assert(PyAnyDict_Check(op));
    Py_ssize_t id = _PyDict_UniqueId((PyDictObject *)op);
    _Py_THREAD_INCREF_OBJECT(op, id);
}

static inline void
_Py_DECREF_DICT(PyObject *op)
{
    assert(PyAnyDict_Check(op));
    Py_ssize_t id = _PyDict_UniqueId((PyDictObject *)op);
    _Py_THREAD_DECREF_OBJECT(op, id);
}

// Like `_Py_INCREF_DICT`, but also handles non-dict objects because builtins
// may not be a dict.
static inline void
_Py_INCREF_BUILTINS(PyObject *op)
{
    if (PyDict_CheckExact(op)) {
        _Py_INCREF_DICT(op);
    }
    else {
        Py_INCREF(op);
    }
}

static inline void
_Py_DECREF_BUILTINS(PyObject *op)
{
    if (PyDict_CheckExact(op)) {
        _Py_DECREF_DICT(op);
    }
    else {
        Py_DECREF(op);
    }
}
#endif

PYJIT_EXTERN(bool)
_PyDict_HintedValuePresent(const PyDictObject *d,
                           const PyDictUnicodeEntry *e, uint32_t i);
static inline Py_ALWAYS_INLINE bool
_PyDict_HintedValuePresent_inline(const PyDictObject *d,
                                  const PyDictUnicodeEntry *e, uint32_t i)
{
    PyValue v = d->ma_values != NULL ? d->ma_values->values[i] : e->me_value;
    return !PyValue_IsNull(v);
}
#define _PyDict_HintedValuePresent(...) _PyDict_HintedValuePresent_inline(__VA_ARGS__)

/* Direct dict(*args, **kwargs) fast path for exact-dict kwargs with exact
 * Unicode keys (Objects/dictobject.c). Returns 1 if handled (result or
 * PyValue_NULL with exception in *result_out), or 0 to fall back to the
 * general vectorcall snapshot path. */
extern int _PyDict_CallEx(PyThreadState *tstate, PyObject *args,
                          PyObject *kwargs, PyValue *result_out);

/* frozendict */
typedef struct {
    PyDictObject ob_base;
    Py_hash_t ma_hash;
} PyFrozenDictObject;

#define _PyFrozenDictObject_CAST(op) \
    (assert(PyFrozenDict_Check(op)), _Py_CAST(PyFrozenDictObject*, (op)))

#ifdef __cplusplus
}
#endif
#endif   /* !Py_INTERNAL_DICT_H */
