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

/* L1 set-associative SoA type-cache layout & hash geometry (single source of
 * truth for C runtime callers and Method-JIT inline probes). */
#define _Py_TYPECACHE_L1_SET_BYTES   sizeof(struct _type_cache_l1_set)
#define _Py_TYPECACHE_L1_SET_ALIGN   _Py_TYPECACHE_L1_SET_BYTES
#define _Py_TYPECACHE_L1_SET_MASK    (_Py_TYPECACHE_L1_SETS - 1u)
#define _Py_TYPECACHE_L1_TOTAL_BYTES (_Py_TYPECACHE_L1_SETS * _Py_TYPECACHE_L1_SET_BYTES)
#define _Py_TYPECACHE_L1_SET_SHIFT \
    ((_Py_TYPECACHE_L1_SET_BYTES) == 32u ? 5 : \
     (_Py_TYPECACHE_L1_SET_BYTES) == 64u ? 6 : \
     (_Py_TYPECACHE_L1_SET_BYTES) == 128u ? 7 : \
     (_Py_TYPECACHE_L1_SET_BYTES) == 256u ? 8 : -1)
/* All ways reside inside the single 64B cache line of a set. */
#define _Py_TYPECACHE_L1_HOT_WAYS    _Py_TYPECACHE_L1_WAYS

#define _Py_TYPECACHE_L1_OFF_VERSION(w) \
    (offsetof(struct _type_cache_l1_set, version_tag) + (size_t)(w) * sizeof(unsigned int))
#define _Py_TYPECACHE_L1_OFF_META(w) \
    (offsetof(struct _type_cache_l1_set, meta) + (size_t)(w) * sizeof(uint8_t))
#define _Py_TYPECACHE_L1_OFF_NAME(w) \
    (offsetof(struct _type_cache_l1_set, name) + (size_t)(w) * sizeof(PyObject *))
#define _Py_TYPECACHE_L1_OFF_VALUE(w) \
    (offsetof(struct _type_cache_l1_set, value_bits) + (size_t)(w) * sizeof(uintptr_t))

static_assert(sizeof(struct _type_cache_l1_set) == 64u,
              "L1 type cache set must fit in exactly one 64B cache line");
static_assert(_Py_TYPECACHE_L1_TOTAL_BYTES == 65536u,
              "L1 type cache total footprint must be 64 KiB");
static_assert(_Py_TYPECACHE_L1_SET_SHIFT == 6 &&
              ((size_t)1u << _Py_TYPECACHE_L1_SET_SHIFT) == _Py_TYPECACHE_L1_SET_BYTES,
              "L1 type cache set size must be 64 bytes (shift 6)");
static_assert((_Py_TYPECACHE_L1_SET_ALIGN & (_Py_TYPECACHE_L1_SET_ALIGN - 1u)) == 0,
              "L1 type cache set alignment must be a power of two");
#if SIZEOF_VOID_P == 8
static_assert(offsetof(struct _type_cache_l1_set, version_tag) == 0u &&
              offsetof(struct _type_cache_l1_set, meta) == 12u &&
              offsetof(struct _type_cache_l1_set, name) == 16u &&
              offsetof(struct _type_cache_l1_set, value_bits) == 40u,
              "L1 SoA set offsets must keep name[] and value_bits[] 8B-aligned in 64B");
#endif
static_assert(_Py_TYPECACHE_META_NOT_IN_KEYS_NONE ==
              (_Py_TYPECACHE_META_NONINLINE_NONE_BASE | _Py_TYPECACHE_INST_NOT_IN_KEYS) &&
              _Py_TYPECACHE_META_NO_DICT_NONE ==
              (_Py_TYPECACHE_META_NONINLINE_NONE_BASE | _Py_TYPECACHE_INST_NO_DICT),
              "L1 meta NOT_IN_KEYS/NO_DICT NONE constants must match inst_kind low bits");
static_assert(((_Py_TYPECACHE_META_NONINLINE_FUNC_BASE | _Py_TYPECACHE_INST_NOT_IN_KEYS) &
               _Py_TYPECACHE_META_GETMETHOD_MASK) == _Py_TYPECACHE_META_GETMETHOD_VAL &&
              ((_Py_TYPECACHE_META_NONINLINE_FUNC_BASE | _Py_TYPECACHE_INST_NO_DICT) &
               _Py_TYPECACHE_META_GETMETHOD_MASK) == _Py_TYPECACHE_META_GETMETHOD_VAL &&
              ((_Py_TYPECACHE_META_NONINLINE_METH_BASE | _Py_TYPECACHE_INST_NOT_IN_KEYS) &
               _Py_TYPECACHE_META_GETMETHOD_MASK) == _Py_TYPECACHE_META_GETMETHOD_VAL &&
              ((_Py_TYPECACHE_META_NONINLINE_METH_BASE | _Py_TYPECACHE_INST_NO_DICT) &
               _Py_TYPECACHE_META_GETMETHOD_MASK) == _Py_TYPECACHE_META_GETMETHOD_VAL,
              "L1 meta GetMethod mask must match non-inline FUNC/METHOD NOT_IN_KEYS/NO_DICT");
static_assert(((_Py_TYPECACHE_META_NONINLINE_FUNC_BASE | _Py_TYPECACHE_INST_NOT_IN_KEYS) &
               _Py_TYPECACHE_META_GETMETHOD_NODICT_BIT) == 0 &&
              ((_Py_TYPECACHE_META_NONINLINE_FUNC_BASE | _Py_TYPECACHE_INST_NO_DICT) &
               _Py_TYPECACHE_META_GETMETHOD_NODICT_BIT) != 0 &&
              ((_Py_TYPECACHE_META_NONINLINE_METH_BASE | _Py_TYPECACHE_INST_NOT_IN_KEYS) &
               _Py_TYPECACHE_META_GETMETHOD_NODICT_BIT) == 0 &&
              ((_Py_TYPECACHE_META_NONINLINE_METH_BASE | _Py_TYPECACHE_INST_NO_DICT) &
               _Py_TYPECACHE_META_GETMETHOD_NODICT_BIT) != 0,
              "L1 meta GetMethod NODICT_BIT must distinguish NO_DICT from NOT_IN_KEYS");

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

#ifndef Py_GIL_DISABLED
/* 64B header placed immediately before the 64B-aligned type_cache_l1 table
 * (inside type_cache_l1_raw) so empty/cleared L1 tables skip invalidation and
 * clear scans in O(1) without changing PyInterpreterState layout. */
struct _type_cache_l1_header {
    uint64_t populated;
    uint64_t _pad[7];
};
static_assert(sizeof(struct _type_cache_l1_header) == _Py_TYPECACHE_L1_SET_ALIGN,
              "L1 type cache header must match 64B set alignment");

extern struct _type_cache_l1_set *_PyTypeCache_EnsureL1(PyInterpreterState *interp);

static inline struct _type_cache_l1_header *
_PyTypeCache_L1Header(struct _type_cache_l1_set *l1)
{
    return ((struct _type_cache_l1_header *)l1) - 1;
}
#endif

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

static inline uint8_t
_PyTypeCache_EncodeMeta(uint8_t ikind, uint8_t dkind, uint8_t ix,
                        int bsize_is_pyobject)
{
    if (dkind == _Py_TYPECACHE_DESCR_DATA) {
        return _Py_TYPECACHE_META_DESCR_DATA;
    }
    if (ikind == _Py_TYPECACHE_INST_INLINE_SLOT) {
        assert(ix <= _Py_TYPECACHE_META_IX_MASK);
        switch (dkind) {
            case _Py_TYPECACHE_DESCR_NONE:
                return (uint8_t)((bsize_is_pyobject
                    ? _Py_TYPECACHE_META_INLINE_NONE_16_BASE
                    : _Py_TYPECACHE_META_INLINE_NONE_GEN_BASE) | ix);
            case _Py_TYPECACHE_DESCR_METHOD:
                return (uint8_t)(_Py_TYPECACHE_META_INLINE_METHOD_BASE | ix);
            case _Py_TYPECACHE_DESCR_FUNC:
                return (uint8_t)(_Py_TYPECACHE_META_INLINE_FUNC_BASE | ix);
            default:
                return (uint8_t)(_Py_TYPECACHE_META_INLINE_UNK_BASE | ix);
        }
    }
    assert((ikind & ~_Py_TYPECACHE_INST_MASK) == 0);
    switch (dkind) {
        case _Py_TYPECACHE_DESCR_FUNC:
            return (uint8_t)(_Py_TYPECACHE_META_NONINLINE_FUNC_BASE | ikind);
        case _Py_TYPECACHE_DESCR_METHOD:
            return (uint8_t)(_Py_TYPECACHE_META_NONINLINE_METH_BASE | ikind);
        case _Py_TYPECACHE_DESCR_NONE:
            return (uint8_t)(_Py_TYPECACHE_META_NONINLINE_NONE_BASE | ikind);
        default:
            return (uint8_t)(_Py_TYPECACHE_META_NONINLINE_UNK_BASE | ikind);
    }
}

static inline uint8_t
_PyTypeCache_MetaToInstKind(uint8_t meta)
{
    if (meta < _Py_TYPECACHE_META_NONINLINE_FUNC_BASE) {
        if (meta < _Py_TYPECACHE_META_INLINE_NONE_END) {
            return (uint8_t)(_Py_TYPECACHE_INST_INLINE_SLOT | _Py_TYPECACHE_DESCR_NONE);
        }
        if (meta < _Py_TYPECACHE_META_INLINE_FUNC_BASE) {
            return (uint8_t)(_Py_TYPECACHE_INST_INLINE_SLOT | _Py_TYPECACHE_DESCR_METHOD);
        }
        return (uint8_t)(_Py_TYPECACHE_INST_INLINE_SLOT | _Py_TYPECACHE_DESCR_FUNC);
    }
    if (meta >= _Py_TYPECACHE_META_INLINE_UNK_BASE) {
        return (uint8_t)(_Py_TYPECACHE_INST_INLINE_SLOT | _Py_TYPECACHE_DESCR_UNKNOWN);
    }
    if (meta == _Py_TYPECACHE_META_DESCR_DATA) {
        return (uint8_t)(_Py_TYPECACHE_INST_UNKNOWN | _Py_TYPECACHE_DESCR_DATA);
    }
    uint8_t ik = meta & _Py_TYPECACHE_INST_MASK;
    if (meta < _Py_TYPECACHE_META_NONINLINE_METH_BASE) {
        return (uint8_t)(ik | _Py_TYPECACHE_DESCR_FUNC);
    }
    if (meta < _Py_TYPECACHE_META_NONINLINE_NONE_BASE) {
        return (uint8_t)(ik | _Py_TYPECACHE_DESCR_METHOD);
    }
    if (meta < _Py_TYPECACHE_META_DESCR_DATA) {
        return (uint8_t)(ik | _Py_TYPECACHE_DESCR_NONE);
    }
    return (uint8_t)(ik | _Py_TYPECACHE_DESCR_UNKNOWN);
}

static inline uint8_t
_PyTypeCache_MetaToInstIx(uint8_t meta)
{
    if (meta < _Py_TYPECACHE_META_NONINLINE_FUNC_BASE ||
        meta >= _Py_TYPECACHE_META_INLINE_UNK_BASE)
    {
        return (uint8_t)(meta & _Py_TYPECACHE_META_IX_MASK);
    }
    return 0u;
}

static inline struct _type_cache_l1_set *
_PyTypeCache_L1SetPtr(struct _type_cache_l1_set *l1,
                      unsigned int version, PyObject *name)
{
    return &l1[_PyTypeCache_L1SetIndex(version, name)];
}

#ifndef Py_GIL_DISABLED
static inline void
_PyTypeCache_L1PromoteWay(struct _type_cache_l1_set *set, uint32_t w)
{
    assert(w > 0 && w < _Py_TYPECACHE_L1_WAYS);
    unsigned int ver = set->version_tag[w];
    uint8_t meta = set->meta[w];
    PyObject *name = set->name[w];
    uintptr_t val = set->value_bits[w];
    if (w == 1u) {
        set->version_tag[1] = set->version_tag[0];
        set->meta[1] = set->meta[0];
        set->name[1] = set->name[0];
        set->value_bits[1] = set->value_bits[0];
    }
    else {
        for (uint32_t j = w; j > 0; j--) {
            set->version_tag[j] = set->version_tag[j - 1];
            set->meta[j] = set->meta[j - 1];
            set->name[j] = set->name[j - 1];
            set->value_bits[j] = set->value_bits[j - 1];
        }
    }
    set->version_tag[0] = ver;
    set->meta[0] = meta;
    set->name[0] = name;
    set->value_bits[0] = val;
}

static inline bool
_PyTypeCache_L1LookupSet(struct _type_cache_l1_set *set,
                         unsigned int version, PyObject *name)
{
    if (__builtin_expect(set->version_tag[0] == version && set->name[0] == name, 1)) {
        /* Every L1 entry was inserted from a live L2 table at `version`,
         * which owns a strong reference to an interned exact str `name`. */
        assert(_Py_TYPECACHE_CACHEABLE_NAME(name));
        return true;
    }
    for (uint32_t i = 1; i < _Py_TYPECACHE_L1_WAYS; i++) {
        if (set->version_tag[i] == version && set->name[i] == name) {
            assert(_Py_TYPECACHE_CACHEABLE_NAME(name));
            _PyTypeCache_L1PromoteWay(set, i);
            return true;
        }
    }
    return false;
}

static inline const struct _type_cache_l1_set *
_PyTypeCache_L1LookupEntry(PyInterpreterState *interp, unsigned int version,
                           PyObject *name)
{
    struct _type_cache_l1_set *l1 = interp->types.type_cache_l1;
    if (Py_UNLIKELY(l1 == NULL)) {
        return NULL;
    }
    struct _type_cache_l1_set *set = _PyTypeCache_L1SetPtr(l1, version, name);
    return _PyTypeCache_L1LookupSet(set, version, name) ? set : NULL;
}

static inline bool
_PyTypeCache_L1Lookup(PyInterpreterState *interp, PyTypeObject *type,
                      unsigned int version, PyObject *name,
                      _PyTypeCacheResult *out)
{
    const struct _type_cache_l1_set *set =
        _PyTypeCache_L1LookupEntry(interp, version, name);
    if (set == NULL) {
        return false;
    }
    uint8_t meta = set->meta[0];
    uint8_t inst_kind = _PyTypeCache_MetaToInstKind(meta);
    uint8_t ik = _Py_TYPECACHE_INST_KIND(inst_kind);
    uint16_t bsize = 0;
    if (type != NULL &&
        (ik == _Py_TYPECACHE_INST_INLINE_SLOT ||
         ik == _Py_TYPECACHE_INST_NOT_IN_KEYS))
    {
        bsize = (uint16_t)type->tp_basicsize;
    }
    *out = (_PyTypeCacheResult){
        .version = version,
        .inst_basicsize = bsize,
        .inst_kind = inst_kind,
        .inst_ix = _PyTypeCache_MetaToInstIx(meta),
        .value = _PyValueGuarded_Load((_PyValueGuarded){set->value_bits[0]}),
    };
    return true;
}

static inline void
_PyTypeCache_L1Store(PyInterpreterState *interp, unsigned int version,
                     PyObject *name, _PyValueGuarded value, uint8_t meta)
{
    struct _type_cache_l1_set *l1 = interp->types.type_cache_l1;
    if (Py_UNLIKELY(l1 == NULL)) {
        l1 = _PyTypeCache_EnsureL1(interp);
        if (l1 == NULL) {
            return;
        }
    }
    _PyTypeCache_L1Header(l1)->populated = 1;
    assert(version != 0);
    assert(_Py_TYPECACHE_CACHEABLE_NAME(name));
    struct _type_cache_l1_set *set = _PyTypeCache_L1SetPtr(l1, version, name);
    /* True N-way MRU shift: reuse an existing matching way if present, else
     * fill the first empty way, else evict LRU tail way; place MRU in way 0. */
    int pos = (int)_Py_TYPECACHE_L1_WAYS - 1;
    int empty = -1;
    for (int i = 0; i < (int)_Py_TYPECACHE_L1_WAYS; i++) {
        if (set->version_tag[i] == version && set->name[i] == name) {
            pos = i;
            empty = -1;
            break;
        }
        if (empty < 0 && set->version_tag[i] == 0) {
            empty = i;
        }
    }
    if (empty >= 0) {
        pos = empty;
    }
    for (int i = pos; i > 0; i--) {
        set->version_tag[i] = set->version_tag[i - 1];
        set->meta[i] = set->meta[i - 1];
        set->name[i] = set->name[i - 1];
        set->value_bits[i] = set->value_bits[i - 1];
    }
    set->version_tag[0] = version;
    set->meta[0] = meta;
    set->name[0] = name;
    set->value_bits[0] = value.bits;
}
#else
static inline bool
_PyTypeCache_L1Lookup(PyInterpreterState *interp, PyTypeObject *type,
                      unsigned int version, PyObject *name,
                      _PyTypeCacheResult *out)
{
    (void)interp; (void)type; (void)version; (void)name; (void)out;
    return false;
}

static inline void
_PyTypeCache_L1Store(PyInterpreterState *interp, unsigned int version,
                     PyObject *name, _PyValueGuarded value, uint8_t meta)
{
    (void)interp; (void)version; (void)name; (void)value; (void)meta;
}
#endif

#ifndef Py_GIL_DISABLED
/* Per-interpreter direct-mapped super() descriptor lookup cache.
 * Keyed by (su_type_ver, obj_type_ver, name) where both version tags are
 * nonzero and name/descr are borrowed from the owner class's tp_dict.
 * Soundness: PyType_Modified() recursively zeroes tp_version_tag on all
 * subclasses whenever any class in obj_type's MRO is mutated (and tags are
 * never reused), so matching nonzero tags guarantee both the MRO and the
 * owner dict entry (key and value) remain live and unchanged. */
#define _Py_SUPER_CACHE_BITS        9
#define _Py_SUPER_CACHE_SIZE        (1u << _Py_SUPER_CACHE_BITS)
#define _Py_SUPER_CACHE_MASK        (_Py_SUPER_CACHE_SIZE - 1u)
#define _Py_SUPER_CACHE_ENTRY_SHIFT 5
#define _Py_SUPER_CACHE_HASH_SHIFT  17
#define _Py_SUPER_CACHE_HASH_MUL    0x9e3779b97f4a7c15ULL
#define _Py_SUPER_CACHE_HASH_RSHIFT (64 - _Py_SUPER_CACHE_BITS)

#define _Py_SUPER_CACHE_FLAG_IMMUTABLE_METHOD_DESCR 1u
#define _Py_SUPER_CACHE_FLAG_IMMUTABLE_NO_DESCR     2u

struct _super_lookup_entry {
    uint32_t su_type_ver;
    uint32_t obj_type_ver;
    PyObject *name;
    PyValue descr;
    uint32_t flags;
    uint32_t _pad;
};

static_assert(sizeof(struct _super_lookup_entry) == (1u << _Py_SUPER_CACHE_ENTRY_SHIFT),
              "_super_lookup_entry must stay 32 bytes for shift-indexed JIT probes");

static inline uint32_t
_PySuperCache_Index(uint32_t su_type_ver, uint32_t obj_type_ver, PyObject *name)
{
    uint64_t h = ((uint64_t)obj_type_ver << _Py_SUPER_CACHE_HASH_SHIFT) ^
                 (uint64_t)su_type_ver ^
                 ((uint64_t)(uintptr_t)name >> 3);
    h *= _Py_SUPER_CACHE_HASH_MUL;
    return (uint32_t)((h >> _Py_SUPER_CACHE_HASH_RSHIFT) & _Py_SUPER_CACHE_MASK);
}

/* 64B header placed immediately before interp->types.super_cache so unused or
 * version-disjoint super_cache tables skip invalidation scans in O(1). */
struct _super_cache_header {
    uint64_t populated;
    uint64_t ver_bloom[4];
    uint64_t _pad[3];
};
static_assert(sizeof(struct _super_cache_header) == 64u,
              "super_cache header must stay 64 bytes for 32B/64B alignment");

extern struct _super_lookup_entry *_PyTypeCache_EnsureSuperCache(PyInterpreterState *interp);

static inline struct _super_cache_header *
_PySuperCache_Header(struct _super_lookup_entry *sc)
{
    return ((struct _super_cache_header *)sc) - 1;
}

static inline void
_PySuperCache_BloomAdd(struct _super_cache_header *hdr, uint32_t ver)
{
    uint32_t h1 = (ver * UINT32_C(2654435761)) >> 24;
    uint32_t h2 = (ver * UINT32_C(2246822519)) >> 24;
    hdr->ver_bloom[h1 >> 6] |= UINT64_C(1) << (h1 & 63u);
    hdr->ver_bloom[h2 >> 6] |= UINT64_C(1) << (h2 & 63u);
}

static inline bool
_PySuperCache_BloomTest(const struct _super_cache_header *hdr, uint32_t ver)
{
    uint32_t h1 = (ver * UINT32_C(2654435761)) >> 24;
    uint32_t h2 = (ver * UINT32_C(2246822519)) >> 24;
    return ((hdr->ver_bloom[h1 >> 6] >> (h1 & 63u)) & 1u) != 0 &&
           ((hdr->ver_bloom[h2 >> 6] >> (h2 & 63u)) & 1u) != 0;
}

static inline void
_PyTypeCache_SuperCacheStore(PyInterpreterState *interp, uint32_t idx,
                             struct _super_lookup_entry entry)
{
    struct _super_lookup_entry *sc = interp->types.super_cache;
    if (Py_UNLIKELY(sc == NULL)) {
        sc = _PyTypeCache_EnsureSuperCache(interp);
        if (sc == NULL) {
            return;
        }
    }
    struct _super_cache_header *hdr = _PySuperCache_Header(sc);
    hdr->populated = 1;
    _PySuperCache_BloomAdd(hdr, entry.su_type_ver);
    _PySuperCache_BloomAdd(hdr, entry.obj_type_ver);
    sc[idx] = entry;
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
    if (_PyTypeCache_L1Lookup(interp, type, version, name, &res)) {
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
