#ifndef Py_INTERNAL_GC_H
#define Py_INTERNAL_GC_H
#ifdef _Py_NO_GC_HEAD
#  include "pycore_mimalloc.h"    // _mi_ptr_page()
#endif
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_interp_structs.h" // PyGC_Head
#include "pycore_pystate.h"       // _PyInterpreterState_GET()
#include "pycore_typedefs.h"      // _PyInterpreterFrame
#if SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
#  include "pycore_pyvalue.h"     // PyValue_Borrow(), PyValue_IsObject()
#endif


/* Get an object's GC head */
static inline PyGC_Head* _Py_AS_GC(PyObject *op) {
    char *gc = ((char*)op) - sizeof(PyGC_Head);
    return (PyGC_Head*)gc;
}

/* Get the object given the GC head */
static inline PyObject* _Py_FROM_GC(PyGC_Head *gc) {
    char *op = ((char *)gc) + sizeof(PyGC_Head);
    return (PyObject *)op;
}


/* Bit flags for ob_gc_bits (in Py_GIL_DISABLED builds)
 *
 * Setting the bits requires a relaxed store. The per-object lock must also be
 * held, except when the object is only visible to a single thread (e.g. during
 * object initialization or destruction).
 *
 * Reading the bits requires using a relaxed load, but does not require holding
 * the per-object lock.
 */
#ifdef Py_GIL_DISABLED
#  define _PyGC_BITS_TRACKED        (1<<0)     // Tracked by the GC
#  define _PyGC_BITS_FINALIZED      (1<<1)     // tp_finalize was called
#  define _PyGC_BITS_UNREACHABLE    (1<<2)
#  define _PyGC_BITS_FROZEN         (1<<3)
#  define _PyGC_BITS_SHARED         (1<<4)
#  define _PyGC_BITS_ALIVE          (1<<5)    // Reachable from a known root.
#  define _PyGC_BITS_DEFERRED       (1<<6)    // Use deferred reference counting
#elif defined(_Py_NO_GC_HEAD)
/* Bit flags for PyObject.ob_gc_bits on 64-bit WITH_MIMALLOC GIL builds.
 * Stored in byte 5 of PyObject (upper half of ob_overflow), completely
 * disjoint from ob_flags (bytes 6..7) used by str/set/list/immortal flags. */
#  define _PyGC_BITS_TRACKED        ((uint8_t)(1u << 0))
#  define _PyGC_BITS_FINALIZED      ((uint8_t)(1u << 1))
#  define _PyGC_BITS_COLLECTING     ((uint8_t)(1u << 2))
#  define _PyGC_BITS_HAS_EDGE       ((uint8_t)(1u << 3))
#  define _PyGC_BITS_GEN_SHIFT      4
#  define _PyGC_BITS_GEN_MASK       ((uint8_t)(0x3u << _PyGC_BITS_GEN_SHIFT))
#  define _PyGC_GEN_0               ((uint8_t)(0u << _PyGC_BITS_GEN_SHIFT))
#  define _PyGC_GEN_1               ((uint8_t)(1u << _PyGC_BITS_GEN_SHIFT))
#  define _PyGC_GEN_2               ((uint8_t)(2u << _PyGC_BITS_GEN_SHIFT))
#  define _PyGC_GEN_FROZEN          ((uint8_t)(3u << _PyGC_BITS_GEN_SHIFT))
/* Temporary collection-only bit: set during deduce_unreachable_vec Step 2
 * when a container references any object that may be GC-tracked (across all
 * generations). Cleared before deduce_unreachable_vec returns. */
#  define _PyGC_BITS_HAS_GC_REF     ((uint8_t)(1u << 6))
/* Zero-allocation OOM finalizer-spill marks on an untracked GC object
 * (_PyGC_BITS_TRACKED == 0). Reuses bits 6 (_PyGC_BITS_HAS_GC_REF) and 3
 * (_PyGC_BITS_HAS_EDGE), which are only used transiently during
 * deduce_unreachable_vec() on tracked objects. */
#  define _PyGC_BITS_FINALIZER_SPILL         _PyGC_BITS_HAS_GC_REF
#  define _PyGC_BITS_FINALIZER_SPILL_TRACKED _PyGC_BITS_HAS_EDGE
/* Set on GC objects allocated untracked without bumping generations[0].count;
 * cleared (and counted) if the object later transitions to tracked, or
 * inspected by PyObject_GC_Del so freeing never underflows count. */
#  define _PyGC_BITS_UNCOUNTED      ((uint8_t)(1u << 7))
#  define _PyGC_REFS_OVERFLOW       UINT8_MAX

PyAPI_FUNC(Py_ssize_t) _PyGC_GetHeapSize(PyInterpreterState *interp);
PyAPI_FUNC(void) _PyGC_CountUncountedObject(PyObject *op);
extern Py_ssize_t _PyGC_TakeSpilledFinalizers(PyInterpreterState *interp,
                                              PyObject **buf,
                                              uint8_t *tracked_buf,
                                              Py_ssize_t capacity);
extern int _PyGC_VisitSpilledFinalizers(PyInterpreterState *interp,
                                        visitproc visit, void *arg);

/* Decrement generations[0].count when a counted GC container is pushed onto an
 * uncounted container freelist (before bytes 0..7 are overwritten by next). */
static inline void
_PyGC_UncountForFreeList(PyObject *op)
{
    if ((op->ob_gc_bits & _PyGC_BITS_UNCOUNTED) == 0) {
        struct _gc_runtime_state *gcstate = &_PyInterpreterState_GET()->gc;
        if (gcstate->generations[0].count > 0) {
            gcstate->generations[0].count--;
        }
    }
}
#endif

PyAPI_FUNC(void) _PyObject_GC_TrackAndCount(PyObject *op);
PyAPI_FUNC(void) _PyObject_GC_DelUncounted(void *op);
PyAPI_FUNC(PyObject *) _PyObject_GC_NewUntracked(PyTypeObject *tp);
PyAPI_FUNC(PyVarObject *) _PyObject_GC_NewVarUntracked(PyTypeObject *tp, Py_ssize_t nitems);
extern PyObject *_PyTuple_FromUntrackedValueArray(const PyValue *src, Py_ssize_t n);
extern PyObject *_PyTuple_New2Untracked(void);

#ifdef Py_GIL_DISABLED

static inline void
_PyObject_SET_GC_BITS(PyObject *op, uint8_t new_bits)
{
    uint8_t bits = _Py_atomic_load_uint8_relaxed(&op->ob_gc_bits);
    _Py_atomic_store_uint8_relaxed(&op->ob_gc_bits, bits | new_bits);
}

static inline int
_PyObject_HAS_GC_BITS(PyObject *op, uint8_t bits)
{
    return (_Py_atomic_load_uint8_relaxed(&op->ob_gc_bits) & bits) != 0;
}

static inline void
_PyObject_CLEAR_GC_BITS(PyObject *op, uint8_t bits_to_clear)
{
    uint8_t bits = _Py_atomic_load_uint8_relaxed(&op->ob_gc_bits);
    _Py_atomic_store_uint8_relaxed(&op->ob_gc_bits, bits & ~bits_to_clear);
}

#endif

/* True if the object is currently tracked by the GC. */
static inline int _PyObject_GC_IS_TRACKED(PyObject *op) {
#if defined(Py_GIL_DISABLED)
    return _PyObject_HAS_GC_BITS(op, _PyGC_BITS_TRACKED);
#elif defined(_Py_NO_GC_HEAD)
    return (op->ob_gc_bits & _PyGC_BITS_TRACKED) != 0;
#else
    PyGC_Head *gc = _Py_AS_GC(op);
    return (gc->_gc_next != 0);
#endif
}
#define _PyObject_GC_IS_TRACKED(op) _PyObject_GC_IS_TRACKED(_Py_CAST(PyObject*, op))

/* True if the object may be tracked by the GC in the future, or already is.
   This can be useful to implement some optimizations. */
static inline int _PyObject_GC_MAY_BE_TRACKED(PyObject *obj) {
    if (!PyObject_IS_GC(obj)) {
        return 0;
    }
    if (PyTuple_CheckExact(obj)) {
        return _PyObject_GC_IS_TRACKED(obj);
    }
    return 1;
}

#ifdef Py_GIL_DISABLED

/* True if memory the object references is shared between
 * multiple threads and needs special purpose when freeing
 * those references due to the possibility of in-flight
 * lock-free reads occurring.  The object is responsible
 * for calling _PyMem_FreeDelayed on the referenced
 * memory. */
static inline int _PyObject_GC_IS_SHARED(PyObject *op) {
    return _PyObject_HAS_GC_BITS(op, _PyGC_BITS_SHARED);
}
#define _PyObject_GC_IS_SHARED(op) _PyObject_GC_IS_SHARED(_Py_CAST(PyObject*, op))

static inline void _PyObject_GC_SET_SHARED(PyObject *op) {
    _PyObject_SET_GC_BITS(op, _PyGC_BITS_SHARED);
}
#define _PyObject_GC_SET_SHARED(op) _PyObject_GC_SET_SHARED(_Py_CAST(PyObject*, op))

#endif

/* Bit flags for _gc_prev */
/* Bit 0 is set when tp_finalize is called */
#define _PyGC_PREV_MASK_FINALIZED  ((uintptr_t)1)
/* Bit 1 is set when the object is in generation which is GCed currently. */
#define _PyGC_PREV_MASK_COLLECTING ((uintptr_t)2)

#define _PyGC_PREV_SHIFT           2
#define _PyGC_PREV_MASK            (((uintptr_t) -1) << _PyGC_PREV_SHIFT)

/* set for debugging information */
#define _PyGC_DEBUG_STATS             (1<<0) /* print collection statistics */
#define _PyGC_DEBUG_COLLECTABLE       (1<<1) /* print collectable objects */
#define _PyGC_DEBUG_UNCOLLECTABLE     (1<<2) /* print uncollectable objects */
#define _PyGC_DEBUG_SAVEALL           (1<<5) /* save all garbage in gc.garbage */
#define _PyGC_DEBUG_LEAK              _PyGC_DEBUG_COLLECTABLE | \
                                      _PyGC_DEBUG_UNCOLLECTABLE | \
                                      _PyGC_DEBUG_SAVEALL

typedef enum {
    // GC was triggered by heap allocation
    _Py_GC_REASON_HEAP,

    // GC was called during shutdown
    _Py_GC_REASON_SHUTDOWN,

    // GC was called by gc.collect() or PyGC_Collect()
    _Py_GC_REASON_MANUAL
} _PyGC_Reason;

// Lowest bit of _gc_next is used for flags only in GC.
// But it is always 0 for normal code.
static inline PyGC_Head* _PyGCHead_NEXT(PyGC_Head *gc) {
    uintptr_t next = gc->_gc_next;
    return (PyGC_Head*)next;
}
static inline void _PyGCHead_SET_NEXT(PyGC_Head *gc, PyGC_Head *next) {
    gc->_gc_next = (uintptr_t)next;
}

// Lowest two bits of _gc_prev is used for _PyGC_PREV_MASK_* flags.
static inline PyGC_Head* _PyGCHead_PREV(PyGC_Head *gc) {
    uintptr_t prev = (gc->_gc_prev & _PyGC_PREV_MASK);
    return (PyGC_Head*)prev;
}

static inline void _PyGCHead_SET_PREV(PyGC_Head *gc, PyGC_Head *prev) {
    uintptr_t uprev = (uintptr_t)prev;
    assert((uprev & ~_PyGC_PREV_MASK) == 0);
    gc->_gc_prev = ((gc->_gc_prev & ~_PyGC_PREV_MASK) | uprev);
}

static inline int _PyGC_FINALIZED(PyObject *op) {
#if defined(Py_GIL_DISABLED)
    return _PyObject_HAS_GC_BITS(op, _PyGC_BITS_FINALIZED);
#elif defined(_Py_NO_GC_HEAD)
    return (op->ob_gc_bits & _PyGC_BITS_FINALIZED) != 0;
#else
    PyGC_Head *gc = _Py_AS_GC(op);
    return ((gc->_gc_prev & _PyGC_PREV_MASK_FINALIZED) != 0);
#endif
}
static inline void _PyGC_SET_FINALIZED(PyObject *op) {
#if defined(Py_GIL_DISABLED)
    _PyObject_SET_GC_BITS(op, _PyGC_BITS_FINALIZED);
#elif defined(_Py_NO_GC_HEAD)
    op->ob_gc_bits |= _PyGC_BITS_FINALIZED;
#else
    PyGC_Head *gc = _Py_AS_GC(op);
    gc->_gc_prev |= _PyGC_PREV_MASK_FINALIZED;
#endif
}
static inline void _PyGC_CLEAR_FINALIZED(PyObject *op) {
#if defined(Py_GIL_DISABLED)
    _PyObject_CLEAR_GC_BITS(op, _PyGC_BITS_FINALIZED);
#elif defined(_Py_NO_GC_HEAD)
    op->ob_gc_bits &= (uint8_t)~_PyGC_BITS_FINALIZED;
#else
    PyGC_Head *gc = _Py_AS_GC(op);
    gc->_gc_prev &= ~_PyGC_PREV_MASK_FINALIZED;
#endif
}

extern void _Py_ScheduleGC(PyThreadState *tstate);


/* Tell the GC to track this object.
 *
 * The object must not be tracked by the GC.
 *
 * NB: While the object is tracked by the collector, it must be safe to call the
 * ob_traverse method.
 *
 * Internal note: interp->gc.generation0->_gc_prev doesn't have any bit flags
 * because it's not an object header. So we don't use _PyGCHead_PREV() and
 * _PyGCHead_SET_PREV() for it to avoid unnecessary bitwise operations.
 *
 * See also the public PyObject_GC_Track() function.
 */
static inline void _PyObject_GC_TRACK(
// The preprocessor removes _PyObject_ASSERT_FROM() calls if NDEBUG is defined
#ifndef NDEBUG
    const char *filename, int lineno,
#endif
    PyObject *op)
{
    _PyObject_ASSERT_FROM(op, !_PyObject_GC_IS_TRACKED(op),
                          "object already tracked by the garbage collector",
                          filename, lineno, __func__);
#if defined(Py_GIL_DISABLED)
    _PyObject_SET_GC_BITS(op, _PyGC_BITS_TRACKED);
#elif defined(_Py_NO_GC_HEAD)
    _PyObject_ASSERT_FROM(op, (op->ob_flags & _Py_OBJ_HAVE_GC) != 0,
                          "tracked object missing _Py_OBJ_HAVE_GC",
                          filename, lineno, __func__);
    _PyObject_ASSERT_FROM(op,
                          (op->ob_gc_bits & _PyGC_BITS_COLLECTING) == 0,
                          "object is in generation which is garbage collected",
                          filename, lineno, __func__);
    if (Py_UNLIKELY((op->ob_gc_bits & _PyGC_BITS_UNCOUNTED) != 0)) {
        _PyGC_CountUncountedObject(op);
    }
    op->ob_gc_bits = (uint8_t)((op->ob_gc_bits & _PyGC_BITS_FINALIZED) | _PyGC_BITS_TRACKED);
    /* Inline segment->page lookup without mi_assert_internal so shared
     * Py_BUILD_CORE_MODULE extensions do not reference hidden _mi_assert_fail. */
    mi_segment_t *seg = (mi_segment_t *)(((uintptr_t)op - 1) & ~MI_SEGMENT_MASK);
    ptrdiff_t diff = (uint8_t *)op - (uint8_t *)seg;
    size_t idx = (size_t)diff >> MI_SEGMENT_SLICE_SHIFT;
    mi_slice_t *slice0 = (mi_slice_t *)&seg->slices[idx];
    mi_page_t *page = (mi_page_t *)((uint8_t *)slice0 - slice0->slice_offset);
    uint64_t card_bit = (uint64_t)1u << (((uintptr_t)op >> (MI_SMALL_PAGE_SHIFT - 6)) & 63u);
    if (Py_UNLIKELY((page->py_gen0_cards & card_bit) == 0)) {
        page->py_gen0_cards |= card_bit;
    }
#else
    PyGC_Head *gc = _Py_AS_GC(op);
    _PyObject_ASSERT_FROM(op,
                          (gc->_gc_prev & _PyGC_PREV_MASK_COLLECTING) == 0,
                          "object is in generation which is garbage collected",
                          filename, lineno, __func__);

    struct _gc_runtime_state *gcstate = &_PyInterpreterState_GET()->gc;
    PyGC_Head *generation0 = gcstate->generation0;
    PyGC_Head *last = (PyGC_Head*)(generation0->_gc_prev);
    _PyGCHead_SET_NEXT(last, gc);
    _PyGCHead_SET_PREV(gc, last);
    _PyGCHead_SET_NEXT(gc, generation0);
    generation0->_gc_prev = (uintptr_t)gc;
    gcstate->heap_size++;
#endif
}

/* Tell the GC to stop tracking this object.
 *
 * Internal note: This may be called while GC. So _PyGC_PREV_MASK_COLLECTING
 * must be cleared. But _PyGC_PREV_MASK_FINALIZED bit is kept.
 *
 * The object must be tracked by the GC.
 *
 * See also the public PyObject_GC_UnTrack() which accept an object which is
 * not tracked.
 */
static inline void _PyObject_GC_UNTRACK(
// The preprocessor removes _PyObject_ASSERT_FROM() calls if NDEBUG is defined
#ifndef NDEBUG
    const char *filename, int lineno,
#endif
    PyObject *op)
{
    _PyObject_ASSERT_FROM(op, _PyObject_GC_IS_TRACKED(op),
                          "object not tracked by the garbage collector",
                          filename, lineno, __func__);

#if defined(Py_GIL_DISABLED)
    _PyObject_CLEAR_GC_BITS(op, _PyGC_BITS_TRACKED);
#elif defined(_Py_NO_GC_HEAD)
    op->ob_gc_bits &= _PyGC_BITS_FINALIZED;
#else
    PyGC_Head *gc = _Py_AS_GC(op);
    PyGC_Head *prev = _PyGCHead_PREV(gc);
    PyGC_Head *next = _PyGCHead_NEXT(gc);
    _PyGCHead_SET_NEXT(prev, next);
    _PyGCHead_SET_PREV(next, prev);
    gc->_gc_next = 0;
    gc->_gc_prev &= _PyGC_PREV_MASK_FINALIZED;
    struct _gc_runtime_state *gcstate = &_PyInterpreterState_GET()->gc;
    gcstate->heap_size--;
#endif
}

/* Inline fast-path version of PyObject_GC_UnTrack(): avoid an out-of-line
 * call when op is already untracked, and untrack inline when it is tracked. */
static inline void
_PyObject_GC_UnTrackIfTracked(
#ifndef NDEBUG
    const char *filename, int lineno,
#endif
    PyObject *op)
{
    if (_PyObject_GC_IS_TRACKED(op)) {
#ifndef NDEBUG
        (_PyObject_GC_UNTRACK)(filename, lineno, op);
#else
        (_PyObject_GC_UNTRACK)(op);
#endif
    }
}

#ifdef NDEBUG
#  define _PyObject_GC_UnTrackIfTracked(op) \
        (_PyObject_GC_UnTrackIfTracked)(_PyObject_CAST(op))
#else
#  define _PyObject_GC_UnTrackIfTracked(op) \
        (_PyObject_GC_UnTrackIfTracked)(__FILE__, __LINE__, _PyObject_CAST(op))
#endif

#if SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
/* Unified GC tracking check for container elements (list, dict, tuple, set).
 * Returns false for non-objects (inline int51/float/NULL), immortals,
 * non-_Py_OBJ_HAVE_GC objects, and untracked exact tuples (immutable).
 * Returns true for all other _Py_OBJ_HAVE_GC heap objects, including
 * untracked mutable containers (list/dict), for nested-cycle soundness. */
static inline bool
_PyGC_ValueMayBeTracked(PyValueBorrow v)
{
    /* Py_OWNED_MASK == (((uintptr_t)0xFFFF << 48) | 3): non-zero for inline
     * values, immortals, and tagged borrows. */
    if (v.bits == 0 || (v.bits & (((uintptr_t)0xFFFF << 48) | (uintptr_t)3)) != 0) {
        return false;
    }
    PyObject *op = (PyObject *)v.bits;
    if ((op->ob_flags & _Py_OBJ_HAVE_GC) == 0) {
        return false;
    }
    if (PyTuple_CheckExact(op)) {
        return _PyObject_GC_IS_TRACKED(op) != 0;
    }
    return true;
}

#ifdef _Py_NO_GC_HEAD
static inline void
_PyGC_MaintainTracking(PyObject *container, PyValueBorrow v)
{
    if (Py_UNLIKELY(!_PyObject_GC_IS_TRACKED(container) &&
                    _PyGC_ValueMayBeTracked(v)))
    {
        _PyObject_GC_TrackAndCount(container);
    }
}

static inline void
_PyGC_MaintainTrackingArray(PyObject *container, const PyValue *items,
                            Py_ssize_t n)
{
    if (Py_UNLIKELY(!_PyObject_GC_IS_TRACKED(container))) {
        for (Py_ssize_t i = 0; i < n; i++) {
            if (_PyGC_ValueMayBeTracked(PyValue_Borrow(items[i]))) {
                _PyObject_GC_TrackAndCount(container);
                break;
            }
        }
    }
}
#else
static inline void
_PyGC_MaintainTracking(PyObject *container, PyValueBorrow v)
{
    (void)container;
    (void)v;
}

static inline void
_PyGC_MaintainTrackingArray(PyObject *container, const PyValue *items,
                            Py_ssize_t n)
{
    (void)container;
    (void)items;
    (void)n;
}
#endif /* _Py_NO_GC_HEAD */
#endif /* SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED) */



/*
   NOTE: about untracking of mutable objects.

   Certain types of container cannot participate in a reference cycle, and
   so do not need to be tracked by the garbage collector. Untracking these
   objects reduces the cost of garbage collections. However, determining
   which objects may be untracked is not free, and the costs must be
   weighed against the benefits for garbage collection.

   There are two possible strategies for when to untrack a container:

   i) When the container is created.
   ii) When the container is examined by the garbage collector.

   Tuples containing only immutable objects (integers, strings etc, and
   recursively, tuples of immutable objects) do not need to be tracked.
   The interpreter creates a large number of tuples, many of which will
   not survive until garbage collection. It is therefore not worthwhile
   to untrack eligible tuples at creation time.

   Instead, all tuples except the empty tuple are tracked when created.
   During garbage collection it is determined whether any surviving tuples
   can be untracked. A tuple can be untracked if all of its contents are
   already not tracked. Tuples are examined for untracking in all garbage
   collection cycles. It may take more than one cycle to untrack a tuple.

   Dictionaries containing only immutable objects also do not need to be
   tracked. Dictionaries are untracked when created. If a tracked item is
   inserted into a dictionary (either as a key or value), the dictionary
   becomes tracked. During a full garbage collection (all generations),
   the collector will untrack any dictionaries whose contents are not
   tracked.

   The module provides the python function is_tracked(obj), which returns
   the CURRENT tracking status of the object. Subsequent garbage
   collections may change the tracking status of the object.

   Untracking of certain containers was introduced in issue #4688, and
   the algorithm was refined in response to issue #14775.
*/

extern void _PyGC_InitState(struct _gc_runtime_state *);

extern Py_ssize_t _PyGC_Collect(PyThreadState *tstate, int generation, _PyGC_Reason reason);
extern void _PyGC_CollectNoFail(PyThreadState *tstate);

/* Freeze objects tracked by the GC and ignore them in future collections. */
extern void _PyGC_Freeze(PyInterpreterState *interp);
/* Unfreezes objects placing them in the oldest generation */
extern void _PyGC_Unfreeze(PyInterpreterState *interp);
/* Number of frozen objects */
extern Py_ssize_t _PyGC_GetFreezeCount(PyInterpreterState *interp);

extern PyObject *_PyGC_GetObjects(PyInterpreterState *interp, int generation);
extern PyObject *_PyGC_GetReferrers(PyInterpreterState *interp, PyObject *objs);

// Functions to clear types free lists
extern void _PyGC_ClearAllFreeLists(PyInterpreterState *interp);
extern void _Py_RunGC(PyThreadState *tstate);

// GC visit callback for tracked interpreter frames
// GH-150766: exported for greenlet
PyAPI_FUNC(int) _PyGC_VisitFrameStack(_PyInterpreterFrame *frame, visitproc visit, void *arg);

/* Visit a reference that cannot be part of a cycle, such as a string, and
   that only the tracing collector (Python/gc_verify.c) needs.  Immortal
   objects are skipped: they are roots of the tracing mark, and visiting
   them would only slow the cycle collector. */
#define _Py_VISIT_ATOMIC(op)                                        \
    do {                                                            \
        PyObject *_atomic_op = _PyObject_CAST(op);                  \
        if (_atomic_op != NULL && !_Py_IsImmortal(_atomic_op)) {    \
            int _atomic_vret = visit(_atomic_op, arg);              \
            if (_atomic_vret) {                                     \
                return _atomic_vret;                                \
            }                                                       \
        }                                                           \
    } while (0)
#ifdef Py_GIL_DISABLED
PyAPI_FUNC(int) _PyGC_VisitValue(PyValue *ref, visitproc visit, void *arg);
#else
// The cycle collector's callback that subtracts references; _PyGC_VisitValue()
// (pycore_value.h) skips values that own no count when it is the visitor.
PyAPI_FUNC(int) _PyGC_VisitDecref(PyObject *op, void *parent);
#endif

#ifdef Py_GIL_DISABLED
extern void _PyGC_VisitObjectsWorldStopped(PyInterpreterState *interp,
                                           gcvisitobjects_t callback, void *arg);
#endif

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_GC_H */
