#ifndef PY_INTERNAL_TYPECACHE_H
#define PY_INTERNAL_TYPECACHE_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_interp_structs.h"
#include "pycore_pyatomic_ft_wrappers.h"
#include "pycore_pystate.h"
#include "pycore_stats.h"
#include "pycore_typeobject.h"
#include "pycore_value.h"


#define _Py_TYPECACHE_MINSIZE (1 << 3)
#define _Py_TYPECACHE_MAXSIZE (1 << 16)

/* L1 set-associative type-cache layout & hash geometry (single source of truth
 * for C runtime callers and Method-JIT inline probes). */
#define _Py_TYPECACHE_L1_WAY_BYTES   sizeof(struct _type_cache_l1_entry)
#define _Py_TYPECACHE_L1_SET_BYTES   (_Py_TYPECACHE_L1_WAY_BYTES * _Py_TYPECACHE_L1_WAYS)
#define _Py_TYPECACHE_L1_SET_ALIGN   _Py_TYPECACHE_L1_SET_BYTES
#define _Py_TYPECACHE_L1_SET_MASK    (_Py_TYPECACHE_L1_SETS - 1u)
#define _Py_TYPECACHE_L1_TOTAL_BYTES (_Py_TYPECACHE_L1_SIZE * _Py_TYPECACHE_L1_WAY_BYTES)
#define _Py_TYPECACHE_L1_WAY_OFFSET(w) ((size_t)(w) * _Py_TYPECACHE_L1_WAY_BYTES)
#define _Py_TYPECACHE_L1_SET_SHIFT \
    ((_Py_TYPECACHE_L1_SET_BYTES) == 32u ? 5 : \
     (_Py_TYPECACHE_L1_SET_BYTES) == 64u ? 6 : \
     (_Py_TYPECACHE_L1_SET_BYTES) == 128u ? 7 : \
     (_Py_TYPECACHE_L1_SET_BYTES) == 256u ? 8 : -1)
/* Number of ways residing in the first 64B cache line of a set. */
#define _Py_TYPECACHE_L1_HOT_WAYS \
    ((64u / _Py_TYPECACHE_L1_WAY_BYTES) < _Py_TYPECACHE_L1_WAYS \
        ? (64u / _Py_TYPECACHE_L1_WAY_BYTES) \
        : _Py_TYPECACHE_L1_WAYS)

#define _Py_TYPECACHE_L1_OFF_VERSION   offsetof(struct _type_cache_l1_entry, version_tag)
#define _Py_TYPECACHE_L1_OFF_BASICSIZE offsetof(struct _type_cache_l1_entry, inst_basicsize)
#define _Py_TYPECACHE_L1_OFF_INST_KIND offsetof(struct _type_cache_l1_entry, inst_kind)
#define _Py_TYPECACHE_L1_OFF_INST_IX   offsetof(struct _type_cache_l1_entry, inst_ix)
#define _Py_TYPECACHE_L1_OFF_NAME      offsetof(struct _type_cache_l1_entry, name)
#define _Py_TYPECACHE_L1_OFF_VALUE     offsetof(struct _type_cache_l1_entry, value_bits)

static_assert((_Py_TYPECACHE_L1_WAY_BYTES & (_Py_TYPECACHE_L1_WAY_BYTES - 1u)) == 0 &&
              _Py_TYPECACHE_L1_WAY_BYTES <= 64u,
              "L1 type cache entry must be a power of two <= 64 bytes (no cache-line splits)");
static_assert(_Py_TYPECACHE_L1_SET_SHIFT > 0 &&
              ((size_t)1u << _Py_TYPECACHE_L1_SET_SHIFT) == _Py_TYPECACHE_L1_SET_BYTES,
              "L1 type cache set size must be a supported power of two");
static_assert((_Py_TYPECACHE_L1_SET_ALIGN & (_Py_TYPECACHE_L1_SET_ALIGN - 1u)) == 0,
              "L1 type cache set alignment must be a power of two");

// Only interned exact strings are looked up and stored.
#define _Py_TYPECACHE_CACHEABLE_NAME(name) \
    (PyUnicode_CheckExact(name) && PyUnicode_CHECK_INTERNED(name))

/* The type dict (or a base's) owns the guarded word; _PyTypeCache_Lookup()
   checks the type version before loading it as a borrow. */
struct type_cache_entry {
    PyObject *name;     // name of the attribute or method, interned string, NULL if the entry is empty
    _PyValueGuarded value;  // canonical value, PyValue_NULL's word for a miss
};

// Per-type attribute lookup cache: speed up attribute and method lookups,
// see _PyTypeCache_Lookup().
struct type_cache {
    uint32_t mask;                                              // mask for indexing into hashtable, i.e. size of hashtable is mask + 1
    uint32_t available;                                         // number of available entries in hashtable
    uint32_t used;                                              // number of used entries in hashtable
    unsigned int version_tag;                                   // initialized from type->tp_version_tag
    struct type_cache_entry hashtable[_Py_TYPECACHE_MINSIZE];   // hashtable entries
};

extern int _PyTypeCache_InitInterp(PyInterpreterState *interp);
extern void _PyTypeCache_FiniInterp(PyInterpreterState *interp);
extern void _PyTypeCache_ClearL1(PyInterpreterState *interp);

extern void _PyTypeCache_InitType(PyTypeObject *type);
/* type, name and the canonical semantic result stay independently owned by
   the caller through allocation and cleanup. Insertion never steals them and
   checks the same expected nonzero version again after maintenance callouts. */
extern void _PyTypeCache_Insert(PyTypeObject *type, PyObject *name,
                                PyValueBorrow value, unsigned int expected_version);
#define _PyTypeCache_Insert(T, N, V, E) \
    (_PyTypeCache_Insert)(T, N, PyValue_Borrow(V), E)
/* Return the version tag the entry was found at, or 0 for a miss or a name
   that is not cacheable. A hit stores
   in *out a borrow of the entry's value (PyValue_NULL's word for a cached
   absence). The borrow is valid until Python code can run or a type is
   mutated: see "Version tags and the lookup cache" in typeobject.c. */
typedef struct {
    unsigned int version;
    uint16_t inst_basicsize;
    uint8_t inst_kind;
    uint8_t inst_ix;
    PyValueBorrow value;
} _PyTypeCacheResult;

static_assert(sizeof(_PyTypeCacheResult) == 16,
              "_PyTypeCacheResult must stay 16 bytes (2-register ABI return)");

PyAPI_FUNC(unsigned int) _PyTypeCache_Lookup(PyTypeObject *type, PyObject *name,
                                             PyValueBorrow *out);
PyAPI_FUNC(_PyTypeCacheResult) _PyTypeCache_LookupSlow(PyTypeObject *type,
                                                       PyObject *name);

#define _Py_TYPECACHE_L1_HASH_MUL        UINT64_C(11400714819323198485)
#define _Py_TYPECACHE_L1_HASH_VER_SHIFT  20
#define _Py_TYPECACHE_L1_HASH_NAME_SHIFT 4
#define _Py_TYPECACHE_L1_HASH_RSHIFT     (64 - _Py_TYPECACHE_L1_SET_LOG2)

static inline uint64_t
_PyTypeCache_L1NameHash(PyObject *name)
{
    return (uint64_t)((uintptr_t)name >> _Py_TYPECACHE_L1_HASH_NAME_SHIFT);
}

static inline uint32_t
_PyTypeCache_L1SetIndex(unsigned int version, PyObject *name)
{
    uint64_t x = _PyTypeCache_L1NameHash(name)
               ^ ((uint64_t)version << _Py_TYPECACHE_L1_HASH_VER_SHIFT)
               ^ (uint64_t)version;
    return (uint32_t)((x * _Py_TYPECACHE_L1_HASH_MUL) >> _Py_TYPECACHE_L1_HASH_RSHIFT);
}

static inline struct _type_cache_l1_entry *
_PyTypeCache_L1SetPtr(struct _type_cache_l1_entry *l1,
                      unsigned int version, PyObject *name)
{
    return &l1[_PyTypeCache_L1SetIndex(version, name) * _Py_TYPECACHE_L1_WAYS];
}

#ifndef Py_GIL_DISABLED
static inline const struct _type_cache_l1_entry *
_PyTypeCache_L1LookupSet(struct _type_cache_l1_entry *set,
                         unsigned int version, PyObject *name)
{
    if (__builtin_expect(set[0].version_tag == version && set[0].name == name, 1)) {
        /* Every L1 entry was inserted from a live L2 table at `version`,
         * which owns a strong reference to an interned exact str `name`. */
        assert(_Py_TYPECACHE_CACHEABLE_NAME(name));
        return &set[0];
    }
    for (uint32_t i = 1; i < _Py_TYPECACHE_L1_WAYS; i++) {
        if (__builtin_expect(set[i].version_tag == version && set[i].name == name,
                             i < _Py_TYPECACHE_L1_HOT_WAYS)) {
            assert(_Py_TYPECACHE_CACHEABLE_NAME(name));
            struct _type_cache_l1_entry hit = set[i];
            for (uint32_t j = i; j > 0; j--) {
                set[j] = set[j - 1];
            }
            set[0] = hit;
            return &set[0];
        }
    }
    return NULL;
}

static inline const struct _type_cache_l1_entry *
_PyTypeCache_L1LookupEntry(PyInterpreterState *interp, unsigned int version,
                           PyObject *name)
{
    struct _type_cache_l1_entry *l1 = interp->types.type_cache_l1;
    if (Py_UNLIKELY(l1 == NULL)) {
        return NULL;
    }
    return _PyTypeCache_L1LookupSet(
        _PyTypeCache_L1SetPtr(l1, version, name), version, name);
}

static inline bool
_PyTypeCache_L1Lookup(PyInterpreterState *interp, unsigned int version,
                      PyObject *name, _PyTypeCacheResult *out)
{
    const struct _type_cache_l1_entry *entry =
        _PyTypeCache_L1LookupEntry(interp, version, name);
    if (entry == NULL) {
        return false;
    }
    *out = (_PyTypeCacheResult){
        .version = version,
        .inst_basicsize = entry->inst_basicsize,
        .inst_kind = entry->inst_kind,
        .inst_ix = entry->inst_ix,
        .value = _PyValueGuarded_Load((_PyValueGuarded){entry->value_bits}),
    };
    return true;
}

static inline void
_PyTypeCache_L1Store(PyInterpreterState *interp, unsigned int version,
                     PyObject *name, _PyValueGuarded value,
                     uint16_t inst_basicsize, uint8_t inst_kind, uint8_t inst_ix)
{
    struct _type_cache_l1_entry *l1 = interp->types.type_cache_l1;
    if (l1 == NULL) {
        return;
    }
    assert(version != 0);
    assert(_Py_TYPECACHE_CACHEABLE_NAME(name));
    struct _type_cache_l1_entry *set = _PyTypeCache_L1SetPtr(l1, version, name);
    /* True N-way MRU shift: reuse an existing matching way if present, else
     * fill the first empty way, else evict LRU tail way; place MRU in way 0. */
    int pos = (int)_Py_TYPECACHE_L1_WAYS - 1;
    int empty = -1;
    for (int i = 0; i < (int)_Py_TYPECACHE_L1_WAYS; i++) {
        if (set[i].version_tag == version && set[i].name == name) {
            pos = i;
            empty = -1;
            break;
        }
        if (empty < 0 && set[i].version_tag == 0) {
            empty = i;
        }
    }
    if (empty >= 0) {
        pos = empty;
    }
    for (int i = pos; i > 0; i--) {
        set[i] = set[i - 1];
    }
    set[0].version_tag = version;
    set[0].inst_basicsize = inst_basicsize;
    set[0].inst_kind = inst_kind;
    set[0].inst_ix = inst_ix;
    set[0].name = name;
    set[0].value_bits = value.bits;
}
#else
static inline bool
_PyTypeCache_L1Lookup(PyInterpreterState *interp, unsigned int version,
                      PyObject *name, _PyTypeCacheResult *out)
{
    (void)interp; (void)version; (void)name; (void)out;
    return false;
}

static inline void
_PyTypeCache_L1Store(PyInterpreterState *interp, unsigned int version,
                     PyObject *name, _PyValueGuarded value,
                     uint16_t inst_basicsize, uint8_t inst_kind, uint8_t inst_ix)
{
    (void)interp; (void)version; (void)name; (void)value;
    (void)inst_basicsize; (void)inst_kind; (void)inst_ix;
}
#endif

static inline _PyTypeCacheResult
_PyTypeCache_LookupResult(PyTypeObject *type, PyObject *name)
{
    unsigned int version = FT_ATOMIC_LOAD_UINT_RELAXED(type->tp_version_tag);
    if (version == 0) {
        return (_PyTypeCacheResult){0, 0, 0, 0, PyValue_Borrow(PyValue_NULL)};
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    _PyTypeCacheResult res;
    if (_PyTypeCache_L1Lookup(interp, version, name, &res)) {
        OBJECT_STAT_INC_COND(type_cache_hits, !_PyType_IsDunderName(name));
        OBJECT_STAT_INC_COND(type_cache_dunder_hits, _PyType_IsDunderName(name));
        return res;
    }
    return _PyTypeCache_LookupSlow(type, name);
}

static inline unsigned int
_PyTypeCache_LookupFast(PyTypeObject *type, PyObject *name, PyValueBorrow *out)
{
    _PyTypeCacheResult res = _PyTypeCache_LookupResult(type, name);
    if (res.version != 0) {
        *out = res.value;
    }
    return res.version;
}

/* Detach publishes an empty table and transfers a private retirement owner.
   Retire consumes it after watcher notification; both are legal during teardown. */
extern struct type_cache *_PyTypeCache_Detach(PyTypeObject *type);
extern void _PyTypeCache_Retire(struct type_cache *cache);
PyAPI_FUNC(void) _PyTypeCache_Invalidate(PyTypeObject *type);

#ifdef __cplusplus
}
#endif
#endif /* PY_INTERNAL_TYPECACHE_H */
