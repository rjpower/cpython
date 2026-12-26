// Per-type canonical lookup cache. Names are owned interned strings; values
// borrow their semantic source and may only be promoted after version admission.

#include "Python.h"
#include "pycore_typecache.h"
#include "pycore_dict.h"
#include "pycore_interp.h"
#include "pycore_pymem.h"
#include "pycore_pystate.h"
#include "pycore_pyatomic_ft_wrappers.h"
#include "pycore_typeobject.h"
#include "pycore_stats.h"

// No entry of the shared empty sentinel is read: available and used are zero.
// Its entries are zero, which is an empty name and PyValue_NULL.
static struct type_cache empty_cache = {
    .mask = _Py_TYPECACHE_MINSIZE - 1,
    .version_tag = 0,
    .available = 0,
    .used = 0,
};

static inline uint32_t
cache_size(struct type_cache *cache)
{
    return cache->mask + 1;
}

static inline size_t
cache_nbytes(struct type_cache *cache)
{
    return offsetof(struct type_cache, hashtable)
        + (size_t)cache_size(cache) * sizeof(struct type_cache_entry);
}

static struct type_cache *
cache_allocate(uint32_t size)
{
    assert((size & (size - 1)) == 0);
    size_t nbytes = offsetof(struct type_cache, hashtable)
        + (size_t)size * sizeof(struct type_cache_entry);
    struct type_cache *cache = PyMem_Calloc(1, nbytes);
    if (cache == NULL) {
        return NULL;
    }
    cache->mask = size - 1;
    cache->available = size - (size >> 2);
    return cache;
}

// The cache owns strong references to its interned names. Releasing an
// interned string runs no Python, so nothing can reach the table meanwhile.
static void
cache_free_delayed(struct type_cache *cache)
{
    if (cache == NULL || cache == &empty_cache) {
        return;
    }
    for (uint32_t i = 0; i < cache_size(cache); i++) {
        Py_XDECREF(cache->hashtable[i].name);
    }
    // Delay the freeing of old cache for concurrent lock-free readers
    _PyMem_FreeDelayed(cache, cache_nbytes(cache));
}

static inline void **
cache_slot(PyTypeObject *type)
{
    if (type->tp_flags & _Py_TPFLAGS_STATIC_BUILTIN) {
        PyInterpreterState *interp = _PyInterpreterState_GET();
        managed_static_type_state *state = _PyStaticType_GetState(interp, type);
        assert(state != NULL && state->type == type);
        return &state->_tp_cache;
    }
    return &type->_tp_cache;
}

static inline struct type_cache *
cache_get(PyTypeObject *type)
{
    return (struct type_cache *)FT_ATOMIC_LOAD_PTR_ACQUIRE(*cache_slot(type));
}

static inline void
cache_set(PyTypeObject *type, struct type_cache *cache)
{
    FT_ATOMIC_STORE_PTR_RELEASE(*cache_slot(type), cache);
}

#ifndef Py_GIL_DISABLED
/* Resolve the inline-values slot metadata and immutable descriptor kind for
 * (type, name, val) at L1 store time.
 * Soundness:
 * - ht_cached_keys is append-only for the life of type, and every insertion via
 *   insert_split_key() calls _PyType_Modified_Unlocked(type) before mutating
 *   keys, clearing tp_version_tag (which is never reused).
 * - tp_dictoffset == 0 without INLINE_VALUES/MANAGED_DICT is immutable after
 *   PyType_Ready.
 * - DESCR_* flags are only recorded for PyValue_NULL, inline values, or objects
 *   whose type has Py_TPFLAGS_IMMUTABLETYPE (neither __class__ nor descriptor
 *   slots can ever change). */
static inline void
l1_compute_inst_info(PyTypeObject *type, PyObject *name, PyValueBorrow val,
                     uint16_t *basicsize_out, uint8_t *kind_out, uint8_t *ix_out,
                     uint8_t *meta_out)
{
    static_assert(SHARED_KEYS_MAX_SIZE <= _Py_TYPECACHE_META_IX_MASK + 1u,
                  "L1 compact meta inline-slot index assumes SHARED_KEYS_MAX_SIZE <= 32");
    uint8_t dkind = _Py_TYPECACHE_DESCR_UNKNOWN;
    PyObject *descr = PyValue_ObjectOrNull(val);
    if (descr == NULL) {
        dkind = _Py_TYPECACHE_DESCR_NONE;
    }
    else {
        PyTypeObject *dt = Py_TYPE(descr);
        if (dt == &PyFunction_Type) {
            dkind = _Py_TYPECACHE_DESCR_FUNC;
        }
        else if (dt == &PyMethodDescr_Type) {
            dkind = _Py_TYPECACHE_DESCR_METHOD;
        }
        else if ((dt->tp_flags & Py_TPFLAGS_IMMUTABLETYPE) &&
                 !PyType_IsSubtype(dt, &PyModule_Type))
        {
            if (dt->tp_descr_get == NULL && dt->tp_descr_set == NULL) {
                dkind = _Py_TYPECACHE_DESCR_NONE;
            }
            else if (dt->tp_descr_get != NULL && dt->tp_descr_set != NULL) {
                dkind = _Py_TYPECACHE_DESCR_DATA;
            }
        }
    }

    uint8_t ikind = _Py_TYPECACHE_INST_UNKNOWN;
    uint16_t bsize = 0;
    uint8_t ix_u8 = 0;
    if ((type->tp_flags & Py_TPFLAGS_INLINE_VALUES) &&
        type->tp_basicsize > 0 && type->tp_basicsize <= UINT16_MAX)
    {
        PyDictKeysObject *keys = ((PyHeapTypeObject *)type)->ht_cached_keys;
        if (keys != NULL) {
            Py_ssize_t ix = _PyDictKeys_StringLookupSplit(keys, name);
            bsize = (uint16_t)type->tp_basicsize;
            if (ix >= 0 && ix <= (Py_ssize_t)_Py_TYPECACHE_META_IX_MASK) {
                ikind = _Py_TYPECACHE_INST_INLINE_SLOT;
                ix_u8 = (uint8_t)ix;
            }
            else if (ix == DKIX_EMPTY) {
                ikind = _Py_TYPECACHE_INST_NOT_IN_KEYS;
            }
            else {
                bsize = 0;
            }
        }
    }
    else if (!(type->tp_flags & (Py_TPFLAGS_INLINE_VALUES | Py_TPFLAGS_MANAGED_DICT)) &&
             type->tp_dictoffset == 0)
    {
        ikind = _Py_TYPECACHE_INST_NO_DICT;
    }

    *basicsize_out = bsize;
    *kind_out = (uint8_t)(ikind | dkind);
    *ix_out = ix_u8;
    *meta_out = _PyTypeCache_EncodeMeta(
        ikind, dkind, ix_u8, bsize == (uint16_t)sizeof(PyObject));
}
#else
static inline void
l1_compute_inst_info(PyTypeObject *type, PyObject *name, PyValueBorrow val,
                     uint16_t *basicsize_out, uint8_t *kind_out, uint8_t *ix_out,
                     uint8_t *meta_out)
{
    (void)type; (void)name; (void)val;
    *basicsize_out = 0;
    *kind_out = _Py_TYPECACHE_INST_UNKNOWN;
    *ix_out = 0;
    *meta_out = _Py_TYPECACHE_META_NONINLINE_UNK_BASE;
}
#endif

#ifndef Py_GIL_DISABLED
struct _type_cache_l1_set *
_PyTypeCache_EnsureL1(PyInterpreterState *interp)
{
    struct _type_cache_l1_set *l1 = interp->types.type_cache_l1;
    if (l1 != NULL) {
        return l1;
    }
    size_t align_mask = _Py_TYPECACHE_L1_SET_ALIGN - 1u;
    size_t hdr_bytes = sizeof(struct _type_cache_l1_header);
    void *raw = PyMem_RawCalloc(
        1, hdr_bytes + _Py_TYPECACHE_L1_TOTAL_BYTES + align_mask);
    if (raw == NULL) {
        return NULL;
    }
    interp->types.type_cache_l1_raw = raw;
    uintptr_t aligned = ((uintptr_t)raw + hdr_bytes + align_mask) & ~(uintptr_t)align_mask;
    l1 = (struct _type_cache_l1_set *)aligned;
    assert(((uintptr_t)l1 & align_mask) == 0);
    assert((uintptr_t)_PyTypeCache_L1Header(l1) >= (uintptr_t)raw);
    interp->types.type_cache_l1 = l1;
    return l1;
}

struct _super_lookup_entry *
_PyTypeCache_EnsureSuperCache(PyInterpreterState *interp)
{
    struct _super_lookup_entry *sc = interp->types.super_cache;
    if (sc != NULL) {
        return sc;
    }
    size_t total = sizeof(struct _super_cache_header) +
                   (size_t)_Py_SUPER_CACHE_SIZE * sizeof(struct _super_lookup_entry);
    struct _super_cache_header *hdr = PyMem_RawCalloc(1, total);
    if (hdr == NULL) {
        return NULL;
    }
    sc = (struct _super_lookup_entry *)(hdr + 1);
    interp->types.super_cache = sc;
    return sc;
}
#endif

int
_PyTypeCache_InitInterp(PyInterpreterState *interp)
{
    /* L1 and super_cache are allocated lazily on first store so short-lived
     * startup/subprocess interpreters avoid eager 80 KiB page faults and
     * pay O(1) on empty invalidations. */
    (void)interp;
    return 0;
}

void
_PyTypeCache_FiniInterp(PyInterpreterState *interp)
{
    if (interp->types.type_cache_l1_raw != NULL) {
        PyMem_RawFree(interp->types.type_cache_l1_raw);
        interp->types.type_cache_l1_raw = NULL;
        interp->types.type_cache_l1 = NULL;
    }
#ifndef Py_GIL_DISABLED
    if (interp->types.super_cache != NULL) {
        PyMem_RawFree(_PySuperCache_Header(interp->types.super_cache));
        interp->types.super_cache = NULL;
    }
#endif
}

void
_PyTypeCache_ClearL1(PyInterpreterState *interp)
{
#ifndef Py_GIL_DISABLED
    struct _type_cache_l1_set *l1 = interp->types.type_cache_l1;
    if (l1 != NULL) {
        struct _type_cache_l1_header *hdr = _PyTypeCache_L1Header(l1);
        if (hdr->populated != 0) {
            memset(l1, 0, _Py_TYPECACHE_L1_TOTAL_BYTES);
            hdr->populated = 0;
        }
    }
    struct _super_lookup_entry *sc = interp->types.super_cache;
    if (sc != NULL) {
        struct _super_cache_header *sc_hdr = _PySuperCache_Header(sc);
        if (sc_hdr->populated != 0) {
            memset(sc, 0,
                   _Py_SUPER_CACHE_SIZE * sizeof(struct _super_lookup_entry));
            sc_hdr->populated = 0;
            memset(sc_hdr->ver_bloom, 0, sizeof(sc_hdr->ver_bloom));
        }
    }
#else
    (void)interp;
#endif
}

static void
l1_purge_version(PyInterpreterState *interp, unsigned int version,
                 const struct type_cache *cache)
{
    if (version == 0) {
        return;
    }
#ifndef Py_GIL_DISABLED
    /* Every entry stored in L1 for `version` in this interpreter was inserted
     * from this interpreter's L2 table `cache` at `cache->version_tag == version`
     * (append-only for that tag). When L1 is unallocated/clean or `cache` has
     * no entries at `version`, skip in O(1); otherwise probe only the sets
     * corresponding to `cache`'s populated names instead of scanning all 64 KiB. */
    struct _type_cache_l1_set *l1 = interp->types.type_cache_l1;
    if (l1 != NULL && _PyTypeCache_L1Header(l1)->populated != 0 &&
        cache != NULL && cache != &empty_cache &&
        cache->version_tag == version && cache->used > 0)
    {
        uint32_t csize = cache->mask + 1u;
        if (csize <= _Py_TYPECACHE_L1_SETS) {
            uint32_t remaining = cache->used;
            for (uint32_t i = 0; i < csize && remaining > 0; i++) {
                PyObject *entry_name = cache->hashtable[i].name;
                if (entry_name == NULL) {
                    continue;
                }
                remaining--;
                struct _type_cache_l1_set *set =
                    _PyTypeCache_L1SetPtr(l1, version, entry_name);
                for (uint32_t w = 0; w < _Py_TYPECACHE_L1_WAYS; w++) {
                    if (set->version_tag[w] == version) {
                        set->version_tag[w] = 0;
                    }
                }
            }
        }
        else {
            for (uint32_t s = 0; s < _Py_TYPECACHE_L1_SETS; s++) {
                for (uint32_t w = 0; w < _Py_TYPECACHE_L1_WAYS; w++) {
                    if (l1[s].version_tag[w] == version) {
                        l1[s].version_tag[w] = 0;
                    }
                }
            }
        }
    }
    struct _super_lookup_entry *sc = interp->types.super_cache;
    if (sc != NULL) {
        const struct _super_cache_header *sc_hdr = _PySuperCache_Header(sc);
        if (sc_hdr->populated != 0 &&
            _PySuperCache_BloomTest(sc_hdr, (uint32_t)version))
        {
            for (uint32_t i = 0; i < _Py_SUPER_CACHE_SIZE; i++) {
                if (sc[i].su_type_ver == version || sc[i].obj_type_ver == version) {
                    sc[i].obj_type_ver = 0;
                }
            }
        }
    }
#else
    (void)interp;
    (void)cache;
#endif
}

void
_PyTypeCache_InitType(PyTypeObject *type)
{
    *cache_slot(type) = &empty_cache;
}

static void
cache_insert(struct type_cache *cache, PyObject *name, _PyValueGuarded value)
{
    Py_hash_t hash = PyUnstable_Unicode_GET_CACHED_HASH(name);
    assert(hash != -1);
    uint32_t index = hash & cache->mask;
    for (;;) {
        if (cache->hashtable[index].name == NULL) {
            Py_INCREF(name);
            cache->hashtable[index].value = value;
            FT_ATOMIC_STORE_PTR_RELEASE(cache->hashtable[index].name, name);
            cache->used++;
            cache->available--;
            return;
        }
        if (cache->hashtable[index].name == name) {
            return;
        }
        index = (index + 1) & cache->mask;
    }
}

// Allocation, copying and retiring the old table run no Python (the release
// contract), so the table installed when the caller checked is still installed.
static void
cache_resize(PyTypeObject *type, uint32_t size, unsigned int expected)
{
    struct type_cache *replacement = cache_allocate(size);
    if (replacement == NULL) {
        return;
    }
    struct type_cache *current = cache_get(type);
    // Copying only increments names. A stale table's borrowed values are
    // never read.
    if (current != NULL && current != &empty_cache &&
        current->version_tag == expected) {
        for (uint32_t i = 0; i < cache_size(current); i++) {
            if (current->hashtable[i].name != NULL) {
                cache_insert(replacement, current->hashtable[i].name,
                             current->hashtable[i].value);
            }
        }
    }
    replacement->version_tag = expected;
    cache_set(type, replacement);
    OBJECT_STAT_INC(type_cache_resizes);
    cache_free_delayed(current);
}

void
(_PyTypeCache_Insert)(PyTypeObject *type, PyObject *name, PyValueBorrow value,
                      unsigned int expected_version)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (!_PyType_MatchesVersion(interp, type, expected_version)) {
        return;
    }
    struct type_cache *cache = cache_get(type);
    if (cache == NULL || cache == &empty_cache ||
        cache->version_tag != expected_version || cache->available == 0) {
        uint32_t size = _Py_TYPECACHE_MINSIZE;
        if (cache != NULL && cache != &empty_cache &&
            cache->version_tag == expected_version) {
            size = cache_size(cache) * 2;
        }
        if (size > _Py_TYPECACHE_MAXSIZE) {
            OBJECT_STAT_INC(type_cache_too_big);
            return;
        }
        cache_resize(type, size, expected_version);
        cache = cache_get(type);
        if (cache == NULL || cache->version_tag != expected_version ||
            cache->available == 0) {
            // out of memory, don't cache the value
            return;
        }
    }
    _PyValueGuarded guarded = _PyValueGuarded_FromBorrow(value);
    cache_insert(cache, name, guarded);
    uint16_t inst_basicsize = 0;
    uint8_t inst_kind = _Py_TYPECACHE_INST_UNKNOWN;
    uint8_t inst_ix = 0;
    uint8_t meta = _Py_TYPECACHE_META_NONINLINE_UNK_BASE;
    l1_compute_inst_info(type, name, value, &inst_basicsize, &inst_kind, &inst_ix, &meta);
    _PyTypeCache_L1Store(interp, expected_version, name, guarded, meta);
}

/* The lookup path reads the version tag and nothing else; it does not ask the
   type whether it is admitted. A nonzero cache->version_tag is stored only by
   _PyTypeCache_Insert(), which admits the type (typeobject.c,
   type_cache_admitted()) and installs the table for exactly the tag the type
   has. A cache hit therefore needs only cache->version_tag == the type's
   current tp_version_tag, nonzero. The rest of the proof is in typeobject.c
   at "Version tags and the lookup cache".

   A static builtin type shares its tag between interpreters but not its
   table, so the table is read from this interpreter's state. A state that
   does not belong to the type means the type is not ready here yet (or no
   longer): there is no table. */
static inline struct type_cache *
cache_get_for_lookup(PyTypeObject *type)
{
    if (type->tp_flags & _Py_TPFLAGS_STATIC_BUILTIN) {
        managed_static_type_state *state =
            _PyStaticType_GetState(_PyInterpreterState_GET(), type);
        if (state->type != type) {
            return NULL;
        }
        return (struct type_cache *)FT_ATOMIC_LOAD_PTR_ACQUIRE(state->_tp_cache);
    }
    return (struct type_cache *)FT_ATOMIC_LOAD_PTR_ACQUIRE(type->_tp_cache);
}

_PyTypeCacheResult
_PyTypeCache_LookupSlow(PyTypeObject *type, PyObject *name)
{
    _PyTypeCacheResult miss = {0, 0, 0, 0, PyValue_Borrow(PyValue_NULL)};
    if (!_Py_TYPECACHE_CACHEABLE_NAME(name)) {
        return miss;
    }
    unsigned int version = FT_ATOMIC_LOAD_UINT_RELAXED(type->tp_version_tag);
    if (version == 0) {
        return miss;
    }
    struct type_cache *cache = cache_get_for_lookup(type);
    if (cache == NULL || cache->version_tag != version) {
        return miss;
    }
    Py_hash_t hash = PyUnstable_Unicode_GET_CACHED_HASH(name);
    assert(hash != -1);
    uint32_t index = hash & cache->mask;
    for (;;) {
        PyObject *entry_name = cache->hashtable[index].name;
        if (entry_name == name) {
            // Match before touching a potentially dead borrowed value.
            _PyValueGuarded guarded = cache->hashtable[index].value;
            uint16_t inst_basicsize = 0;
            uint8_t inst_kind = _Py_TYPECACHE_INST_UNKNOWN;
            uint8_t inst_ix = 0;
            uint8_t meta = _Py_TYPECACHE_META_NONINLINE_UNK_BASE;
            PyValueBorrow val = _PyValueGuarded_Load(guarded);
            l1_compute_inst_info(type, name, val, &inst_basicsize, &inst_kind, &inst_ix, &meta);
            _PyTypeCache_L1Store(_PyInterpreterState_GET(), version, name, guarded, meta);
            OBJECT_STAT_INC_COND(type_cache_hits, !_PyType_IsDunderName(name));
            OBJECT_STAT_INC_COND(type_cache_dunder_hits, _PyType_IsDunderName(name));
            return (_PyTypeCacheResult){
                version, inst_basicsize, inst_kind, inst_ix, val
            };
        }
        if (entry_name == NULL) {
            return miss;
        }
        index = (index + 1) & cache->mask;
    }
}

unsigned int
_PyTypeCache_Lookup(PyTypeObject *type, PyObject *name, PyValueBorrow *out)
{
    return _PyTypeCache_LookupFast(type, name, out);
}

struct type_cache *
_PyTypeCache_Detach(PyTypeObject *type)
{
    OBJECT_STAT_INC(type_cache_invalidations);
    struct type_cache *cache = cache_get(type);
    unsigned int version = FT_ATOMIC_LOAD_UINT_RELAXED(type->tp_version_tag);
    if (version != 0) {
        /* Static builtin teardown (final == 0) or direct _PyTypeCache_Invalidate()
         * leaves tp_version_tag nonzero: purge matching entries from this
         * interpreter's L1/super caches so stale borrows cannot survive. */
        l1_purge_version(_PyInterpreterState_GET(), version, cache);
    }
    cache_set(type, &empty_cache);
    return cache;
}

void
_PyTypeCache_Retire(struct type_cache *cache)
{
    cache_free_delayed(cache);
}

void
_PyTypeCache_Invalidate(PyTypeObject *type)
{
    _PyTypeCache_Retire(_PyTypeCache_Detach(type));
}
