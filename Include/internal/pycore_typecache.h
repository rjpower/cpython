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

static_assert(sizeof(struct _type_cache_l1_entry) == 32,
              "L1 type cache entry must be 32 bytes (no 64B cache-line splits)");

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

#define _Py_TYPECACHE_L1_HASH_MUL UINT64_C(11400714819323198485)

static inline uint32_t
_PyTypeCache_L1SetIndex(unsigned int version, PyObject *name)
{
    uint64_t x = ((uintptr_t)name >> 4)
               ^ ((uint64_t)version << 20)
               ^ (uint64_t)version;
    return (uint32_t)((x * _Py_TYPECACHE_L1_HASH_MUL) >> (64 - _Py_TYPECACHE_L1_SET_LOG2));
}

#ifndef Py_GIL_DISABLED
static inline const struct _type_cache_l1_entry *
_PyTypeCache_L1LookupEntry(PyInterpreterState *interp, unsigned int version,
                           PyObject *name)
{
    struct _type_cache_l1_entry *l1 = interp->types.type_cache_l1;
    if (l1 == NULL) {
        return NULL;
    }
    const struct _type_cache_l1_entry *set =
        &l1[_PyTypeCache_L1SetIndex(version, name) * _Py_TYPECACHE_L1_WAYS];
    const struct _type_cache_l1_entry *entry = set;
    if (!__builtin_expect(entry->version_tag == version && entry->name == name, 1)) {
        entry = set + 1;
        if (!(entry->version_tag == version && entry->name == name)) {
            return NULL;
        }
    }
    /* Every L1 entry was inserted from a live L2 table at `version`,
     * which owns a strong reference to an interned exact str `name`. */
    assert(_Py_TYPECACHE_CACHEABLE_NAME(name));
    return entry;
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
    struct _type_cache_l1_entry *set =
        &l1[_PyTypeCache_L1SetIndex(version, name) * _Py_TYPECACHE_L1_WAYS];
    struct _type_cache_l1_entry *entry;
    if ((set[0].version_tag == version && set[0].name == name) ||
        set[0].version_tag == 0)
    {
        entry = &set[0];
    }
    else if ((set[1].version_tag == version && set[1].name == name) ||
             set[1].version_tag == 0)
    {
        entry = &set[1];
    }
    else {
        /* Both ways occupied: demote way 0 to way 1 and place MRU in way 0. */
        set[1] = set[0];
        entry = &set[0];
    }
    entry->version_tag = version;
    entry->inst_basicsize = inst_basicsize;
    entry->inst_kind = inst_kind;
    entry->inst_ix = inst_ix;
    entry->name = name;
    entry->value_bits = value.bits;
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
