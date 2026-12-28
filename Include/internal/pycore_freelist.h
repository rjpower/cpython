#ifndef Py_INTERNAL_FREELIST_H
#define Py_INTERNAL_FREELIST_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_freelist_state.h"      // struct _Py_freelists
#include "pycore_gc.h"                  // _PyGC_BITS_UNCOUNTED
#include "pycore_interp_structs.h"      // PyInterpreterState
#include "pycore_object.h"              // _Py_NewReferenceKnownGC
#include "pycore_pyatomic_ft_wrappers.h" // FT_ATOMIC_STORE_PTR_RELAXED()
#include "pycore_pystate.h"             // _PyThreadState_GET
#include "pycore_stats.h"               // OBJECT_STAT_INC

static inline struct _Py_freelists *
_Py_freelists_GET(void)
{
#ifdef Py_DEBUG
    _Py_AssertHoldsTstate();
#endif

#ifdef Py_GIL_DISABLED
    PyThreadState *tstate = _PyThreadState_GET();
    return &((_PyThreadStateImpl*)tstate)->freelists;
#else
    PyInterpreterState *interp = _PyInterpreterState_GET();
    return &interp->object_state.freelists;
#endif
}

// Pushes `op` to the freelist, calls `freefunc` if the freelist is full
#define _Py_FREELIST_FREE(NAME, op, freefunc) \
    _PyFreeList_Free(&_Py_freelists_GET()->NAME, _PyObject_CAST(op), \
                     Py_ ## NAME ## _MAXFREELIST, freefunc)
// Pushes `op` to the freelist, returns 1 if successful, 0 if the freelist is full
#define _Py_FREELIST_PUSH(NAME, op, limit) \
    _PyFreeList_Push(&_Py_freelists_GET()->NAME, _PyObject_CAST(op), limit)

// Pops a PyObject from the freelist, returns NULL if the freelist is empty.
#define _Py_FREELIST_POP(TYPE, NAME) \
    _Py_CAST(TYPE*, _PyFreeList_Pop(&_Py_freelists_GET()->NAME))

// Pops a non-PyObject data structure from the freelist, returns NULL if the
// freelist is empty.
#define _Py_FREELIST_POP_MEM(NAME) \
    _PyFreeList_PopMem(&_Py_freelists_GET()->NAME)

// Pushes `op` to an uncounted container GC freelist, calling `freefunc` if full
#define _Py_FREELIST_FREE_UNCOUNTED_GC(NAME, op, freefunc) \
    _PyFreeList_FreeUncountedGC(&_Py_freelists_GET()->NAME, _PyObject_CAST(op), \
                                Py_ ## NAME ## _MAXFREELIST, freefunc)
// Pushes `op` to an uncounted container GC freelist, returns 1 if pushed, 0 if full
#define _Py_FREELIST_PUSH_UNCOUNTED_GC(NAME, op, limit) \
    _PyFreeList_PushUncountedGC(&_Py_freelists_GET()->NAME, _PyObject_CAST(op), limit)
// Pops a PyObject from an uncounted container GC freelist with _PyGC_BITS_UNCOUNTED set
#define _Py_FREELIST_POP_UNCOUNTED_GC(TYPE, NAME) \
    _Py_CAST(TYPE *, _PyFreeList_PopUncountedGC(_Py_FREELIST_POP_MEM(NAME)))
// Pops from an uncounted GC freelist or allocates a fresh GC object of `TP`.
#define _Py_FREELIST_ALLOC_UNCOUNTED_GC(TYPE, NAME, TP, TRACK) \
    _Py_CAST(TYPE *, _PyFreeList_AllocUncountedGC(             \
        &_Py_freelists_GET()->NAME, (TP), (TRACK)))
// Pops from an uncounted GC var-object freelist or allocates with `NITEMS`.
#define _Py_FREELIST_ALLOC_VAR_UNCOUNTED_GC(TYPE, NAME, TP, NITEMS) \
    _Py_CAST(TYPE *, _PyFreeList_AllocVarUncountedGC(               \
        &_Py_freelists_GET()->NAME, (TP), (NITEMS)))

#define _Py_FREELIST_SIZE(NAME) (int)((_Py_freelists_GET()->NAME).size)

/* PyJIT-only freelists (inline_instances, ascii_48/64, functions, sets,
 * settables, base_exceptions, attr_errors, stop_iterations, generators_small,
 * generators_med) do not exist in upstream CPython.  Bypass them whenever
 * tracemalloc is active so allocations and deallocations flow through the
 * traced allocator (matching upstream tracebacks), while keeping upstream
 * builtin freelists (lists, dicts, tuples, etc.) unchanged with zero extra
 * checks (constant-folded at compile time). */
static inline bool
_PyFreeList_BypassForTracemalloc(const struct _Py_freelist *fl)
{
    const char *base = (const char *)_Py_freelists_GET();
    uintptr_t off = (uintptr_t)((const char *)fl - base);
    bool is_pyjit_only =
        off == offsetof(struct _Py_freelists, settables) ||
        (off >= offsetof(struct _Py_freelists, inline_instances) &&
         off < sizeof(struct _Py_freelists) &&
         off != offsetof(struct _Py_freelists, lists) &&
         off != offsetof(struct _Py_freelists, embedded_lists) &&
         off != offsetof(struct _Py_freelists, dicts));
    if (!is_pyjit_only) {
        return false;
    }
    return Py_UNLIKELY(
        _Py_atomic_load_int_relaxed(&_PyRuntime.tracemalloc.config.tracing) != 0);
}

static inline int
_PyFreeList_Push(struct _Py_freelist *fl, void *obj, Py_ssize_t maxsize)
{
    if (_PyFreeList_BypassForTracemalloc(fl)) {
        return 0;
    }
    if (fl->size < maxsize && fl->size >= 0) {
        FT_ATOMIC_STORE_PTR_RELAXED(*(void **)obj, fl->freelist);
        fl->freelist = obj;
        fl->size++;
        OBJECT_STAT_INC(to_freelist);
        return 1;
    }
    return 0;
}

static inline void
_PyFreeList_Free(struct _Py_freelist *fl, void *obj, Py_ssize_t maxsize,
                 freefunc dofree)
{
    if (!_PyFreeList_Push(fl, obj, maxsize)) {
        dofree(obj);
    }
}

static inline void *
_PyFreeList_PopNoStats(struct _Py_freelist *fl)
{
    void *obj = fl->freelist;
    if (obj != NULL) {
        assert(fl->size > 0);
        fl->freelist = *(void **)obj;
        fl->size--;
    }
    return obj;
}

static inline PyObject *
_PyFreeList_Pop(struct _Py_freelist *fl)
{
    if (_PyFreeList_BypassForTracemalloc(fl)) {
        return NULL;
    }
    PyObject *op = _PyFreeList_PopNoStats(fl);
    if (op != NULL) {
        OBJECT_STAT_INC(from_freelist);
        _Py_NewReference(op);
    }
    return op;
}

static inline void *
_PyFreeList_PopMem(struct _Py_freelist *fl)
{
    if (_PyFreeList_BypassForTracemalloc(fl)) {
        return NULL;
    }
    void *op = _PyFreeList_PopNoStats(fl);
    if (op != NULL) {
        OBJECT_STAT_INC(from_freelist);
    }
    return op;
}

static inline int
_PyFreeList_PushUncountedGC(struct _Py_freelist *fl, PyObject *op, Py_ssize_t maxsize)
{
    if (_PyFreeList_BypassForTracemalloc(fl)) {
        return 0;
    }
    if (fl->size < maxsize && fl->size >= 0) {
#ifdef _Py_NO_GC_HEAD
        _PyGC_UncountForFreeList(op);
#endif
        FT_ATOMIC_STORE_PTR_RELAXED(*(void **)op, fl->freelist);
        fl->freelist = op;
        fl->size++;
        OBJECT_STAT_INC(to_freelist);
        return 1;
    }
    return 0;
}

static inline void
_PyFreeList_FreeUncountedGC(struct _Py_freelist *fl, PyObject *op,
                            Py_ssize_t maxsize, freefunc dofree)
{
    if (!_PyFreeList_PushUncountedGC(fl, op, maxsize)) {
        dofree(op);
    }
}

/* Re-initialize a popped container-freelist GC object as uncounted in a single
 * 64-bit ob_refcnt_full store (zero extra instructions). */
static inline void
_Py_NewReferenceKnownGC_Uncounted(PyObject *op)
{
#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4 && !defined(Py_TRACE_REFS) && defined(_Py_NO_GC_HEAD)
    _PyHonesty_CHECK(_PyHonesty_ALLOC, "the object allocator");
#ifdef Py_REF_DEBUG
    _Py_IncRefTotal(_PyThreadState_GET());
#endif
    assert(Py_TYPE(op) != NULL);
    assert((Py_TYPE(op)->tp_flags & Py_TPFLAGS_HAVE_GC) != 0);
    static_assert(offsetof(PyObject, ob_gc_bits) == 5,
                  "uncounted refcnt_full expects ob_gc_bits at byte 5");
    op->ob_refcnt_full = ((int64_t)1
                          | ((int64_t)_PyGC_BITS_UNCOUNTED << 40)
                          | ((int64_t)_Py_OBJ_HAVE_GC << 48));
    assert(op->ob_refcnt == 1);
    assert(op->ob_gc_bits == _PyGC_BITS_UNCOUNTED);
    assert(op->ob_flags == _Py_OBJ_HAVE_GC);
    if (Py_UNLIKELY(_PyRuntime.ref_tracer.tracer_func != NULL)) {
        _Py_NewReference_ReftracerSlow(op);
    }
#else
    _Py_NewReferenceKnownGC(op, true);
#ifdef _Py_NO_GC_HEAD
    op->ob_gc_bits = _PyGC_BITS_UNCOUNTED;
#endif
#endif
}

static inline PyObject *
_PyFreeList_PopUncountedGC(void *mem)
{
    if (mem != NULL) {
        _Py_NewReferenceKnownGC_Uncounted((PyObject *)mem);
    }
    return (PyObject *)mem;
}

static inline PyObject *
_PyFreeList_AllocUncountedGC(struct _Py_freelist *fl, PyTypeObject *type,
                             bool track)
{
    void *mem = _PyFreeList_PopMem(fl);
    if (mem != NULL) {
        PyObject *op = (PyObject *)mem;
        if (Py_TYPE(op) != type) {
            assert(_Py_IsImmortal(type));
            Py_SET_TYPE(op, type);
        }
        _Py_NewReferenceKnownGC_Uncounted(op);
        return op;
    }
#ifdef _Py_NO_GC_HEAD
    if (!track) {
        return _PyObject_GC_NewUntracked(type);
    }
#else
    (void)track;
#endif
    return _PyObject_GC_New(type);
}

static inline PyObject *
_PyFreeList_AllocVarUncountedGC(struct _Py_freelist *fl, PyTypeObject *type,
                                Py_ssize_t nitems)
{
    void *mem = _PyFreeList_PopMem(fl);
    if (mem != NULL) {
        PyObject *op = (PyObject *)mem;
        if (Py_TYPE(op) != type) {
            assert(_Py_IsImmortal(type));
            Py_SET_TYPE(op, type);
        }
        _Py_NewReferenceKnownGC_Uncounted(op);
        return op;
    }
#ifdef _Py_NO_GC_HEAD
    return (PyObject *)_PyObject_GC_NewVarUntracked(type, nitems);
#else
    return (PyObject *)_PyObject_GC_NewVar(type, nitems);
#endif
}

extern void _PyObject_ClearFreeLists(struct _Py_freelists *freelists, int is_finalization);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_FREELIST_H */
