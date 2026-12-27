#ifndef Py_INTERNAL_TYPEOBJECT_H
#define Py_INTERNAL_TYPEOBJECT_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_interp_structs.h" // managed_static_type_state
#include "pycore_moduleobject.h"  // PyModuleObject
#include "pycore_pyatomic_ft_wrappers.h" // FT_ATOMIC_LOAD_UINT8()
#include "pycore_structs.h"       // PyValue

extern int _PyType_IsGenericCallPair(PyTypeObject *type);

/* tp_iter of a type whose __iter__ is a Python function (or None, or falls
 * back to __getitem__). */
PyAPI_FUNC(PyObject *) _PyType_SlotIter(PyObject *);

/* Whether iterating an instance of type indexes it through _tp_iteritem. A
 * subtype inherits _tp_iteritem with its base's tp_iter; defining __iter__
 * later replaces tp_iter, not _tp_iteritem, so loops already running keep
 * their cursor. */
static inline int
_PyType_IteratesByIndex(PyTypeObject *type)
{
    return type->_tp_iteritem != NULL && type->tp_iter != _PyType_SlotIter;
}


/* state */


#define _Py_TYPE_VERSION_INT 1
#define _Py_TYPE_VERSION_FLOAT 2
#define _Py_TYPE_VERSION_LIST 3
#define _Py_TYPE_VERSION_TUPLE 4
#define _Py_TYPE_VERSION_STR 5
#define _Py_TYPE_VERSION_SET 6
#define _Py_TYPE_VERSION_FROZEN_SET 7
#define _Py_TYPE_VERSION_DICT 8
#define _Py_TYPE_VERSION_BYTEARRAY 9
#define _Py_TYPE_VERSION_BYTES 10
#define _Py_TYPE_VERSION_COMPLEX 11
#define _Py_TYPE_VERSION_FROZENDICT 12
#define _Py_TYPE_VERSION_MEMORYVIEW 13

#define _Py_TYPE_VERSION_NEXT 16


#define _Py_TYPE_BASE_VERSION_TAG (2<<16)
#define _Py_MAX_GLOBAL_TYPE_VERSION_TAG (_Py_TYPE_BASE_VERSION_TAG - 1)


/* _PyType_LookupRef[AndVersion] are owning, fallible object bridges: NULL can
   mean absence or a lookup/boxing/cleanup exception. Canonical lookup avoids
   boxing; advertised nonzero versions are revalidated after owner cleanup. */
/* One nonallocating admission rule for caches, guards and version producers.
   Zero is never an admitted expected version. Static admission also requires
   this interpreter's complete publication, independently of shared tags. */
extern unsigned int _PyType_GetVersionForCurrentState(
    PyInterpreterState *interp, PyTypeObject *type);
// A "__x__" name, for the type cache statistics and slot updates.
extern int _PyType_IsDunderName(PyObject *name);
extern int _PyType_MatchesVersion(PyInterpreterState *interp,
                                  PyTypeObject *type, unsigned int expected);

/* Positive-refcount mutation receiver. Keep this C-local scope active through
   writes, rollback and all displaced-owner cleanup. Begin only closes admission;
   the actual writer invalidates before publishing live metadata. */
typedef struct {
    PyInterpreterState *interp;
    PyTypeObject *type;
    int active;
} _PyTypeMutation;

PyAPI_FUNC(int) _PyTypeMutation_Begin(_PyTypeMutation *, PyTypeObject *);
PyAPI_FUNC(void) _PyTypeMutation_End(_PyTypeMutation *);
extern void _PyType_InvalidatePropertyOwners(PyObject *prop);

/* runtime lifecycle */

extern PyStatus _PyTypes_InitTypes(PyInterpreterState *);
extern void _PyTypes_FiniTypes(PyInterpreterState *);
extern void _PyTypes_FiniExtTypes(PyInterpreterState *interp);
extern void _PyTypes_Fini(PyInterpreterState *);
extern void _PyTypes_FiniCachedDescriptors(PyInterpreterState *);

static inline PyObject **
_PyStaticType_GET_WEAKREFS_LISTPTR(managed_static_type_state *state)
{
    assert(state != NULL);
    return &state->tp_weaklist;
}

extern int _PyStaticType_InitBuiltin(
    PyInterpreterState *interp,
    PyTypeObject *type);
extern void _PyStaticType_FiniBuiltin(
    PyInterpreterState *interp,
    PyTypeObject *type);
extern void _PyStaticType_ClearWeakRefs(
    PyInterpreterState *interp,
    PyTypeObject *type);
// Exported for external JIT support
PyAPI_FUNC(managed_static_type_state *) _PyStaticType_GetState(
    PyInterpreterState *interp,
    PyTypeObject *type);

// Export for '_datetime' shared extension.
PyAPI_FUNC(int) _PyStaticType_InitForExtension(
    PyInterpreterState *interp,
     PyTypeObject *self);

// Export for _testinternalcapi extension.
PyAPI_FUNC(PyObject *) _PyStaticType_GetBuiltins(void);


/* Like PyType_GetModuleState, but skips verification
 * that type is a heap type with an associated module */
static inline void *
_PyType_GetModuleState(PyTypeObject *type)
{
    assert(PyType_Check(type));
    assert(type->tp_flags & Py_TPFLAGS_HEAPTYPE);
    PyHeapTypeObject *et = (PyHeapTypeObject *)type;
    assert(et->ht_module);
    PyModuleObject *mod = (PyModuleObject *)(et->ht_module);
    assert(mod != NULL);
    return mod->md_state;
}


// Export for 'math' shared extension, used via _PyType_IsReady() static inline
// function
PyAPI_FUNC(PyObject *) _PyType_GetDict(PyTypeObject *);
/* 1: eligible native lookup (NULL value means absent); 0: decline. Never fails. */
PyAPI_FUNC(int) _PyType_TryLookupValueNoAlloc(
    PyTypeObject *, PyObject *, PyValue *, unsigned int *);
/* Whether obj.__class__ is Py_TYPE(obj) for an instance of the type, by the
   type cache alone (typeobject.c). */
PyAPI_FUNC(int) _PyType_HasObjectClass(PyTypeObject *);
/* Whether a class of this metaclass is tested by type.__instancecheck__ (the
   metaclass's own is type's), by the type cache alone (typeobject.c). */
PyAPI_FUNC(int) _PyType_HasPlainInstanceCheck(PyTypeObject *);
// Visit what a static type refers to; for the tracing verifier.
extern int _PyType_TraverseStatic(PyTypeObject *, visitproc, void *);

PyAPI_FUNC(PyObject *) _PyType_LookupSubclasses(PyTypeObject *);
PyAPI_FUNC(PyObject *) _PyType_InitSubclasses(PyTypeObject *);

extern PyObject * _PyType_GetBases(PyTypeObject *type);
extern PyObject* _PyType_GetSubclasses(PyTypeObject *);
extern int _PyType_HasSubclasses(PyTypeObject *);

// Export for _testinternalcapi extension.
PyAPI_FUNC(PyObject *) _PyType_GetSlotWrapperNames(void);

// PyType_Ready() must be called if _PyType_IsReady() is false.
// See also the Py_TPFLAGS_READY flag.
static inline int
_PyType_IsReady(PyTypeObject *type)
{
    return _PyType_GetDict(type) != NULL;
}

/* type's getattro: the value slot, its object thunk, and the body, which
   can suppress a missing attribute's AttributeError. */
// Export the pair for '_testinternalcapi' shared extension
PyAPI_FUNC(PyValue) _Py_type_getattro_value(PyValueBorrow type, PyObject *name);
PyAPI_FUNC(PyObject*) _Py_type_getattro(PyObject *type, PyObject *name);
extern PyValue _Py_type_getattro_impl(PyTypeObject *type, PyObject *name,
                                      int *suppress_missing_attribute);

Py_VALUE_ENTRY extern PyObject* _Py_BaseObject_RichCompare(PyObject* self, PyObject* other, int op);

// Export the pairs for '_testinternalcapi' shared extension
int _Py_object_init(PyObject *, PyObject *, PyObject *);
int _Py_object_init_value(PyValueBorrow, const PyValue *, Py_ssize_t, PyObject *);
int _Py_slot_tp_init(PyObject *, PyObject *, PyObject *);
int _Py_slot_tp_init_value(PyValueBorrow, const PyValue *, Py_ssize_t, PyObject *);
PyObject *_Py_type_call(PyObject *, PyObject *, PyObject *);
PyValue _Py_type_call_value(PyThreadState *, PyObject *, const PyValue *,
                            size_t, PyObject *);
int _PyType_CallWithOriginalDict(PyThreadState *, PyObject *, PyObject *,
                                PyObject *, PyValue *);
PyObject *_Py_slot_tp_new(PyTypeObject *, PyObject *, PyObject *);
PyValue _Py_slot_tp_new_value(PyTypeObject *, const PyValue *, Py_ssize_t, PyObject *);

PyAPI_FUNC(PyObject*) _Py_slot_tp_getattro(PyObject *self, PyObject *name);
PyAPI_FUNC(PyObject*) _Py_slot_tp_getattr_hook(PyObject *self, PyObject *name);
/* Their value sides; the pair table names the first, which the hook
   installs in place of itself. */
PyAPI_FUNC(PyValue) _Py_slot_tp_getattro_value(PyValueBorrow self,
                                               PyObject *name);
PyAPI_FUNC(PyValue) _Py_slot_tp_getattr_hook_value(PyValueBorrow self,
                                                   PyObject *name);

extern int _PyType_HasSlotTpIternext(PyTypeObject *type);
extern traverseproc _PyType_GetSubtypeTraverse(void);

extern PyTypeObject _PyBufferWrapper_Type;

/* Whether releasing a buffer of obj runs Python: its class defines
 * __release_buffer__, or it wraps a buffer that __buffer__ returned.  A
 * deallocation queues such a release (pycore_finalizer_queue.h). */
extern int _PyBuffer_ReleaseRunsPython(PyObject *obj);

/* Whether tp implements the buffer protocol purely in C (non-NULL
 * bf_getbuffer, neither PEP 688 __buffer__/__release_buffer__ Python slots
 * nor _PyBufferWrapper_Type).  Safe for non-reentrant C fast paths. */
extern int _PyBuffer_IsPureC(const PyTypeObject *tp);

PyAPI_FUNC(PyObject*) _PySuper_Lookup(PyTypeObject *su_type, PyObject *su_obj,
                                 PyObject *name, int *meth_found);

extern PyObject *_PySuper_LookupDescr(PyTypeObject *su_type,
                                     PyTypeObject *su_obj_type,
                                     PyObject *name);

extern PyObject* _PyType_GetFullyQualifiedName(PyTypeObject *type, char sep);

// Perform the following operation, in a thread-safe way when required by the
// build mode.
//
// self->tp_flags = (self->tp_flags & ~mask) | flags;
extern void _PyType_SetFlags(PyTypeObject *self, unsigned long mask,
                             unsigned long flags);
extern int _PyType_AddMethod(PyTypeObject *, PyMethodDef *);

// Like _PyType_SetFlags(), but apply the operation to self and any of its
// subclasses without Py_TPFLAGS_IMMUTABLETYPE set.
extern void _PyType_SetFlagsRecursive(PyTypeObject *self, unsigned long mask,
                                      unsigned long flags);

// Raise PyType_Modified with the type lock already held.
extern void _PyType_Modified_Unlocked(PyTypeObject *type);

PyAPI_FUNC(void) _PyType_SetVersion(PyTypeObject *tp, unsigned int version);
PyTypeObject *_PyType_LookupByVersion(unsigned int version);

// Function pointer type for user-defined validation function that will be
// called by _PyType_Validate().
// It should return 0 if the validation is passed, otherwise it will return -1.
typedef int (*_py_validate_type)(PyTypeObject *);

// It will verify the ``ty`` through user-defined validation function ``validate``,
// and if the validation is passed, it will set the ``tp_version`` as valid
// tp_version_tag from the ``ty``.
// Exported for external JIT support
int _PyType_Validate(PyTypeObject *ty, _py_validate_type validate, unsigned int *tp_version);
int _PyType_CacheGetItemForSpecialization(PyHeapTypeObject *ht, PyObject *descriptor, uint32_t tp_version);
int _PyType_CacheIterForSpecialization(PyHeapTypeObject *ht, PyObject *descriptor, uint32_t tp_version);

// Precalculates count of non-unique slots and fills wrapperbase.name_count.
extern int _PyType_InitSlotDefs(PyInterpreterState *interp);

// Like PyType_GetBaseByToken, but does not modify refcounts.
// Cannot fail; arguments must be valid.
PyAPI_FUNC(int)
_PyType_GetBaseByToken_Borrow(PyTypeObject *type, void *token, PyTypeObject **result);

/* Cached MRO attribute summary bits in PyTypeObject._tp_attr_flags.
 * Valid only while tp_version_tag != 0; cleared whenever tp_version_tag is
 * cleared (set_version_unlocked(tp, 0)).
 *
 * _Py_TPATTR_VALID:
 *   _tp_attr_flags and _tp_prop_bloom have been computed for the current
 *   type version.
 * _Py_TPATTR_NO_FRAME_TARGET:
 *   _PyAttr_FrameTarget(owner, name) is guaranteed NULL for every attribute
 *   name on instances of this type.
 * _Py_TPATTR_PROP_BLOOM:
 *   _PyAttr_FrameTarget(owner, name) can only be non-NULL for an exact str
 *   whose cached hash hits _tp_prop_bloom. */
#define _Py_TPATTR_VALID               (1u << 0)
#define _Py_TPATTR_NO_FRAME_TARGET     (1u << 1)
#define _Py_TPATTR_PROP_BLOOM          (1u << 2)
#define _Py_TPATTR_OBJECT_CLASS        (1u << 3)
#define _Py_TPATTR_PLAIN_INSTANCECHECK (1u << 4)
#define _Py_TPATTR_GENERIC_GETATTRO    (1u << 5)

/* CHA slot-shadow tracking flags in PyTypeObject._tp_slot_flags.
 * _Py_TPSLOT_HAS_MEMBERS:
 *   This heap type's own tp_dict contains at least one PyMemberDescrObject
 *   (e.g. __slots__).
 * _Py_TPSLOT_SUBCLASS_SHADOW:
 *   At least one subclass has defined an attribute shadowing a member
 *   descriptor on this type; BaseSlot PIC must not anchor on this type.
 * _Py_TPSLOT_BASE_GUARDED:
 *   At least one compiled JIT BaseSlot guard currently depends on this type's
 *   tp_version_tag implying no subclass shadow; setting SUBCLASS_SHADOW clears
 *   this bit and invalidates tp_version_tag via _PyType_Modified_Unlocked(). */
#define _Py_TPSLOT_HAS_MEMBERS         (1u << 0)
#define _Py_TPSLOT_SUBCLASS_SHADOW     (1u << 1)
#define _Py_TPSLOT_BASE_GUARDED        (1u << 2)
#define _Py_TPSLOT_DIRECT_BUFFER_STORE (1u << 3)
#define _Py_TPSLOT_DIRECT_BUFFER_LOAD  (1u << 4)
/* Set when this type's tp_version_tag was cleared to 0 while at least one
 * subclass still holds a non-zero tp_version_tag (or this flag itself), e.g.
 * after a type watcher re-armed a subclass.  Subsequent mutations of this type
 * re-version those subclasses' lookup/JIT caches without firing extra watchers. */
#define _Py_TPSLOT_STALE_SUBCLASS_TAGS (1u << 5)
/* Temporary TYPE_LOCK-only visited marks used exclusively when a stack-backed
 * type_visit_table hits OOM on >192 diamond merge nodes; always cleared before
 * releasing TYPE_LOCK. */
#define _Py_TPSLOT_SCAN_VISITED        (1u << 6)
#define _Py_TPSLOT_REV_VISITED         (1u << 7)

extern int _PyType_MarkBaseSlotGuarded(PyTypeObject *base_tp,
                                       unsigned int expected_ver);
extern int _PyType_IsNativeBufferStoreEligible(PyTypeObject *tp);
extern int _PyType_IsNativeBufferLoadEligible(PyTypeObject *tp);

static inline uint32_t
_PyType_PropBloomBit(Py_hash_t hash)
{
    return 1u << ((uint32_t)hash & 31u);
}

/* O(1) inline fast path for PyType_IsSubtype(a, b) using the primary-supers
 * display on PyTypeObject.  Resolves both positive primary-chain matches and
 * negative single-inheritance checks without an MRO tuple walk or call. */
static inline int
_PyType_IsSubtypeFast(PyTypeObject *a, PyTypeObject *b)
{
    uint8_t b_depth = b->tp_primary_depth;
    if (!Py_UNLIKELY((unsigned int)(b_depth - 1u) >= _Py_PRIMARY_SUPERS_DEPTH)) {
        if (a->tp_primary_supers[b_depth - 1u] == b) {
            return 1;
        }
        if (!Py_UNLIKELY(a->tp_mro_in_primary == 0)) {
            return 0;
        }
    }
    return PyType_IsSubtype(a, b);
}

/* O(1) inline fast path for _PyType_HasObjectClass(tp) using the cached
 * _Py_TPATTR_OBJECT_CLASS bit in _tp_attr_flags. */
static inline int
_PyType_HasObjectClassFast(PyTypeObject *tp)
{
    if (!Py_UNLIKELY((FT_ATOMIC_LOAD_UINT8(tp->_tp_attr_flags) &
                      _Py_TPATTR_OBJECT_CLASS) == 0))
    {
        return 1;
    }
    return _PyType_HasObjectClass(tp);
}

/* O(1) inline fast path for _PyType_HasPlainInstanceCheck(meta) using the
 * cached _Py_TPATTR_PLAIN_INSTANCECHECK bit in meta->_tp_attr_flags. */
static inline int
_PyType_HasPlainInstanceCheckFast(PyTypeObject *meta)
{
    if (!Py_UNLIKELY((FT_ATOMIC_LOAD_UINT8(meta->_tp_attr_flags) &
                      _Py_TPATTR_PLAIN_INSTANCECHECK) == 0))
    {
        return 1;
    }
    return _PyType_HasPlainInstanceCheck(meta);
}

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_TYPEOBJECT_H */
