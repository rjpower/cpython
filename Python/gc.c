//  This implements the reference cycle garbage collector.
//  The Python module interface to the collector is in gcmodule.c.
//  See InternalDocs/garbage_collector.md for more infromation.

#include "Python.h"
#include "pycore_ceval.h"         // _Py_set_eval_breaker_bit()
#include "pycore_classobject.h"   // PyMethodObject
#include "pycore_dict.h"          // _PyInlineValuesSize()
#include "pycore_exceptions.h"    // _PyException_MaterializeLazy()
#include "pycore_finalizer_queue.h" // _PyFinalizerQueue_Drain()
#include "pycore_genobject.h"     // _PyGen_FinalizerIsNoop()
#include "pycore_initconfig.h"    // _PyStatus_OK()
#include "pycore_context.h"
#include "pycore_interp.h"        // PyInterpreterState.gc
#include "pycore_interpframe.h"   // _PyFrame_GetLocalsArray()
#include "pycore_list.h"          // PyList_AppendValue()
#include "pycore_methodobject.h"  // PyCFunctionObject, PyCMethodObject
#include "pycore_mimalloc.h"      // _mi_heap_visit_gc_blocks()
#include "pycore_moduleobject.h"  // PyModuleObject
#include "pycore_object.h"
#include "pycore_gc_verify.h"       // _PyGC_TraceAfterCollect()
#include "pycore_object_alloc.h"  // _PyObject_MallocWithType()
#include "pycore_pyerrors.h"
#include "pycore_pymem.h"         // _PyMem_DebugEnabled()
#include "pycore_pystate.h"       // _PyThreadState_GET()
#include "pycore_tstate.h"        // _PyThreadStateImpl
#include "pycore_tuple.h"         // _PyTuple_MaybeUntrack()
#include "pycore_typeobject.h"    // _PyType_GetSubtypeTraverse()
#include "pycore_value_api.h"     // _PyValue_AsObjectAt()
#include "pycore_weakref.h"       // _PyWeakref_ClearRef()
#include "pydtrace.h"

#if !defined(Py_GIL_DISABLED)

typedef struct _gc_runtime_state GCState;

#ifdef Py_DEBUG
#  define GC_DEBUG
#endif

// Automatically choose the generation that needs collecting.
#define GENERATION_AUTO (-1)

static GCState *
get_gc_state(void)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    return &interp->gc;
}

/* Return true if object has a pre-PEP 442 finalization method. */
static int
has_legacy_finalizer(PyObject *op)
{
    return Py_TYPE(op)->tp_del != NULL;
}

static void
debug_cycle(const char *msg, PyObject *op)
{
    PySys_FormatStderr("gc: %s <%s %p>\n",
                       msg, Py_TYPE(op)->tp_name, op);
}

/* Every slot of a frame is a canonical value or NULL whenever the collector
 * can run, so the scan needs no knowledge of the frame's state. Values that a
 * handler holds in C are external references.  The constant slots are not
 * visited: they hold no count (co_consts has it), so a visit would
 * subtract a reference that does not exist. */
int
_PyGC_VisitFrameStack(_PyInterpreterFrame *frame, visitproc visit, void *arg)
{
    PyValue *locals = _PyFrame_GetLocalsArray(frame);
    const _PyCodeExec *exec = _PyFrame_Exec(frame);
    PyValue *consts = locals + exec->const_first;
    PyValue *end = locals + _PyFrame_NumSlots(frame);
    for (PyValue *ref = locals; ref < end; ref++) {
        if (ref == consts) {
            ref += exec->nconst;
            if (ref == end) {
                break;
            }
        }
        if (!PyValue_IsTaggedIndex(*ref)) {
            _PyValue_RecheckHome(*ref);
        }
        _Py_VISIT_VALUE(*ref);
    }
    return 0;
}

static int
referrersvisit(PyObject* obj, void *arg)
{
    PyObject *objs = arg;
    Py_ssize_t i;
    for (i = 0; i < PyTuple_GET_SIZE(objs); i++) {
        // Compare identity only: a scalar stored inline cannot be a referent.
        PyValueBorrow item = PyTuple_GET_VALUE(objs, i);
        if (PyValue_IsObject(item) && PyValue_AsKnownObjectBorrow(item) == obj) {
            return 1;
        }
    }
    return 0;
}

/* Raw libc-allocated dynamic PyObject* vector (never touches mimalloc GC heaps
 * or PyMem_Raw allocator hooks such as tracemalloc, so persistent GC scratch
 * buffers cannot cross allocator hook lifetimes or skew traced memory stats,
 * and raw-pointer scans can collect strong references without allocating
 * Python objects or firing PyRefTracer_CREATE). */
typedef struct {
    PyObject **items;
    Py_ssize_t count;
    Py_ssize_t capacity;
} gc_objvec;

#define GC_OBJVEC_INIT_CAP 256
#define GC_OBJVEC_MAX_CAP (PY_SSIZE_T_MAX / (Py_ssize_t)sizeof(PyObject *))

static inline void
gc_objvec_init(gc_objvec *v)
{
    v->items = NULL;
    v->count = 0;
    v->capacity = 0;
}

static inline void
gc_objvec_fini(gc_objvec *v)
{
    free(v->items);
    v->items = NULL;
    v->count = 0;
    v->capacity = 0;
}

static bool
gc_objvec_reserve(gc_objvec *v, Py_ssize_t min_cap)
{
    if (min_cap <= v->capacity) {
        return true;
    }
    if (min_cap > GC_OBJVEC_MAX_CAP) {
        return false;
    }
    Py_ssize_t new_cap = (v->capacity == 0) ? GC_OBJVEC_INIT_CAP : v->capacity;
    while (new_cap < min_cap) {
        if (new_cap > GC_OBJVEC_MAX_CAP / 2) {
            new_cap = min_cap;
            break;
        }
        new_cap *= 2;
    }
    PyObject **items = realloc(v->items, (size_t)new_cap * sizeof(PyObject *));
    if (items == NULL) {
        return false;
    }
    v->items = items;
    v->capacity = new_cap;
    return true;
}

static inline bool
gc_objvec_grow(gc_objvec *v)
{
    if (v->capacity >= GC_OBJVEC_MAX_CAP) {
        return false;
    }
    Py_ssize_t min_cap = (v->capacity == 0) ? GC_OBJVEC_INIT_CAP : v->capacity + 1;
    return gc_objvec_reserve(v, min_cap);
}

static inline bool
gc_objvec_push(gc_objvec *v, PyObject *op)
{
    if (Py_UNLIKELY(v->count == v->capacity)) {
        if (!gc_objvec_grow(v)) {
            return false;
        }
    }
    v->items[v->count++] = op;
    return true;
}

#ifdef _Py_NO_GC_HEAD

/* =========================================================================
 * Headerless GC (64-bit WITH_MIMALLOC GIL builds)
 *
 * GC objects have no 16-byte PyGC_Head pre-header:
 *   - Tracked/finalized/collecting/generation bits live in PyObject.ob_gc_bits
 *     (byte 5 of PyObject, disjoint from ob_flags at bytes 6..7).
 *   - Temporary gc_refs during deduce_unreachable live in PyObject.ob_gc_refs
 *     (byte 4, spilling counts >= 255 to a small raw-allocated hash table).
 *   - Objects are enumerated by walking mimalloc's _Py_MIMALLOC_HEAP_GC and
 *     _Py_MIMALLOC_HEAP_GC_PRE heaps (+ abandoned segments), with a per-page
 *     64-bit 1 KiB card mask (py_gen0_cards) and py_has_gen1 bit allowing
 *     gen0/gen1 collections to skip old-only pages and clean cards in O(1).
 * ========================================================================= */

static inline uint8_t
gc_get_gen(const PyObject *op)
{
    return (uint8_t)((op->ob_gc_bits & _PyGC_BITS_GEN_MASK) >> _PyGC_BITS_GEN_SHIFT);
}

static inline uint64_t
gc_card_bit(const PyObject *op)
{
    return (uint64_t)1u << (((uintptr_t)op >> (MI_SMALL_PAGE_SHIFT - 6)) & 63u);
}

static inline void
gc_set_gen_bits(PyObject *op, uint8_t gen_bits)
{
    op->ob_gc_bits = (uint8_t)((op->ob_gc_bits & ~_PyGC_BITS_GEN_MASK) | gen_bits);
    if (gen_bits == _PyGC_GEN_1) {
        mi_page_t *page = _mi_ptr_page(op);
        if (Py_UNLIKELY(page->py_has_gen1 == 0)) {
            page->py_has_gen1 = 1;
        }
    }
}

/* Interpreter-local bounded scratch buffer reuse for candidate and BFS
 * vectors across collections (avoids repeated realloc/free churn in gen0/gen1
 * while releasing oversized buffers after large gen2 collections, with zero
 * cross-interpreter locking or GIL detachment during reachability analysis). */
#define GC_SCRATCH_MAX_CAP 16384

static inline void
gc_scratch_take(struct _gc_scratch_buf *slot, gc_objvec *out)
{
    out->items = slot->items;
    out->count = 0;
    out->capacity = slot->capacity;
    slot->items = NULL;
    slot->capacity = 0;
}

static inline void
gc_scratch_put(struct _gc_scratch_buf *slot, gc_objvec *vec)
{
    if (vec->items == NULL) {
        vec->count = 0;
        vec->capacity = 0;
        return;
    }
    if (vec->capacity <= GC_SCRATCH_MAX_CAP && slot->items == NULL) {
        slot->items = vec->items;
        slot->capacity = vec->capacity;
        gc_objvec_init(vec);
        return;
    }
    gc_objvec_fini(vec);
}

static void
gc_scratch_fini(GCState *gcstate)
{
    free(gcstate->scratch_candidates.items);
    gcstate->scratch_candidates.items = NULL;
    gcstate->scratch_candidates.capacity = 0;
    free(gcstate->scratch_bfs.items);
    gcstate->scratch_bfs.items = NULL;
    gcstate->scratch_bfs.capacity = 0;
}

/* Flat open-addressed overflow table for gc_refs >= _PyGC_REFS_OVERFLOW (255).
 * Keys are non-NULL PyObject* addresses (0 marks an empty slot); entries are
 * only inserted during candidate setup, decremented during edge subtraction,
 * read during root classification, and freed together in gc_refs_fini().
 * No deletions occur, so no tombstones are needed. */
#define GC_REFS_INIT_CAP 64

typedef struct {
    uintptr_t key;
    Py_ssize_t refs;
} gc_refs_entry;

typedef struct {
    gc_refs_entry *entries;
    size_t mask;          /* capacity - 1 (0 when entries == NULL) */
    size_t used;
    uintptr_t last_key;   /* 1-entry MRU cache for repeated edges to same obj */
    gc_refs_entry *last_entry;
    bool oom;
} gc_refs_table;

static inline void
gc_refs_init(gc_refs_table *rt)
{
    rt->entries = NULL;
    rt->mask = 0;
    rt->used = 0;
    rt->last_key = 0;
    rt->last_entry = NULL;
    rt->oom = false;
}

static inline void
gc_refs_fini(gc_refs_table *rt)
{
    if (rt->entries != NULL) {
        PyMem_RawFree(rt->entries);
        rt->entries = NULL;
    }
    rt->mask = 0;
    rt->used = 0;
    rt->last_key = 0;
    rt->last_entry = NULL;
}

static inline size_t
gc_refs_hash(uintptr_t key, size_t mask)
{
#if SIZEOF_VOID_P >= 8
    uint64_t h = (uint64_t)key * UINT64_C(0x9e3779b97f4a7c15);
    return (size_t)(h ^ (h >> 32)) & mask;
#else
    uint32_t h = (uint32_t)key * UINT32_C(0x9e3779b1);
    return (size_t)(h ^ (h >> 16)) & mask;
#endif
}

static Py_NO_INLINE bool
gc_refs_grow(gc_refs_table *rt)
{
    size_t old_cap = (rt->entries == NULL) ? 0 : (rt->mask + 1);
    size_t new_cap;
    if (old_cap == 0) {
        new_cap = GC_REFS_INIT_CAP;
    }
    else {
        if (old_cap > SIZE_MAX / (2 * sizeof(gc_refs_entry))) {
            rt->oom = true;
            return false;
        }
        new_cap = old_cap * 2;
    }
    gc_refs_entry *new_entries = PyMem_RawCalloc(new_cap, sizeof(gc_refs_entry));
    if (new_entries == NULL) {
        rt->oom = true;
        return false;
    }
    size_t new_mask = new_cap - 1;
    if (rt->entries != NULL) {
        gc_refs_entry *old_entries = rt->entries;
        for (size_t i = 0; i < old_cap; i++) {
            uintptr_t key = old_entries[i].key;
            if (key != 0) {
                size_t idx = gc_refs_hash(key, new_mask);
                while (new_entries[idx].key != 0) {
                    idx = (idx + 1) & new_mask;
                }
                new_entries[idx].key = key;
                new_entries[idx].refs = old_entries[i].refs;
            }
        }
        PyMem_RawFree(old_entries);
    }
    rt->entries = new_entries;
    rt->mask = new_mask;
    rt->last_key = 0;
    rt->last_entry = NULL;
    return true;
}

static bool
gc_refs_set_initial(gc_refs_table *rt, PyObject *op, Py_ssize_t refs)
{
    assert(refs >= 0);
    assert(op->ob_gc_refs == 0);
    if (!Py_UNLIKELY(refs >= _PyGC_REFS_OVERFLOW)) {
        op->ob_gc_refs = (uint8_t)refs;
        return true;
    }
    /* Maintain load factor <= 50% (used * 2 <= cap after insert). */
    if (Py_UNLIKELY(rt->entries == NULL || rt->used * 2 > rt->mask)) {
        if (!gc_refs_grow(rt)) {
            return false;
        }
    }
    uintptr_t key = (uintptr_t)op;
    size_t mask = rt->mask;
    size_t idx = gc_refs_hash(key, mask);
    gc_refs_entry *entries = rt->entries;
    while (entries[idx].key != 0) {
        assert(entries[idx].key != key);
        idx = (idx + 1) & mask;
    }
    entries[idx].key = key;
    entries[idx].refs = refs;
    rt->used++;
    op->ob_gc_refs = _PyGC_REFS_OVERFLOW;
    return true;
}

static Py_NO_INLINE gc_refs_entry *
gc_refs_find_slow(gc_refs_table *rt, uintptr_t key)
{
    assert(rt->entries != NULL);
    size_t mask = rt->mask;
    size_t idx = gc_refs_hash(key, mask);
    gc_refs_entry *entries = rt->entries;
    while (entries[idx].key != key) {
        assert(entries[idx].key != 0);
        idx = (idx + 1) & mask;
    }
    gc_refs_entry *entry = &entries[idx];
    rt->last_key = key;
    rt->last_entry = entry;
    return entry;
}

static inline gc_refs_entry *
gc_refs_find(gc_refs_table *rt, const PyObject *op)
{
    uintptr_t key = (uintptr_t)op;
    if (rt->last_key == key) {
        return rt->last_entry;
    }
    return gc_refs_find_slow(rt, key);
}

static inline Py_ssize_t
gc_get_refs(gc_refs_table *rt, const PyObject *op)
{
    uint8_t r = op->ob_gc_refs;
    if (!Py_UNLIKELY(r == _PyGC_REFS_OVERFLOW)) {
        return (Py_ssize_t)r;
    }
    return gc_refs_find(rt, op)->refs;
}

static inline void
gc_decref(gc_refs_table *rt, PyObject *op)
{
    _PyObject_ASSERT_WITH_MSG(op, gc_get_refs(rt, op) > 0,
                              "refcount is too small");
    uint8_t r = op->ob_gc_refs;
    if (!Py_UNLIKELY(r == _PyGC_REFS_OVERFLOW)) {
        op->ob_gc_refs = (uint8_t)(r - 1);
        return;
    }
    gc_refs_entry *entry = gc_refs_find(rt, op);
    entry->refs--;
}

/* Walk all GC heaps (all threads + abandoned segments) of interp.
 * NOTE: Caller must NOT allocate from or free to mimalloc GC heaps inside
 * callbacks. */
static inline bool
gc_can_skip_free_map(void)
{
#if !defined(Py_GIL_DISABLED) && defined(_Py_NO_GC_HEAD) && \
    SIZEOF_VOID_P == 8 && !PY_BIG_ENDIAN && \
    !defined(MI_ENCODE_FREELIST) && !MI_PADDING && !MI_GUARDED && \
    (MI_DEBUG == 0) && (MI_SECURE == 0)
    static_assert(offsetof(PyObject, ob_flags) == 6 &&
                  sizeof(((PyObject *)0)->ob_flags) == 2 &&
                  offsetof(PyObject, ob_refcnt_full) == 0 &&
                  sizeof(((PyObject *)0)->ob_refcnt_full) == 8,
                  "fast GC page scan requires 64-bit little-endian PyObject header layout");
    return !_PyMem_DebugEnabled();
#else
    return false;
#endif
}

static int
gc_visit_heaps(PyInterpreterState *interp, const mi_py_gc_visit_t *visit,
               Py_ssize_t *offset_out)
{
    mi_py_gc_visit_t v = *visit;
    v.skip_free_map = !v.verify_skipped_pages && gc_can_skip_free_map();

    Py_ssize_t offset_base = 0;
    if (_PyMem_DebugEnabled()) {
        // The debug allocator adds two words at the beginning of each block.
        offset_base += 2 * sizeof(size_t);
    }
    Py_ssize_t offset_pre = offset_base + 2 * sizeof(PyObject *);
#ifdef _Py_OUT_OF_LINE_MANAGED_WEAKREF
    Py_ssize_t offset_pre8 = offset_base + sizeof(PyObject *);
#endif

    int err = 0;
    HEAD_LOCK(&_PyRuntime);
    _Py_FOR_EACH_TSTATE_UNLOCKED(interp, p) {
        struct _mimalloc_thread_state *m = &((_PyThreadStateImpl *)p)->mimalloc;
        if (!_Py_atomic_load_int(&m->initialized) || m->current_object_heap == NULL) {
            continue;
        }
        *offset_out = offset_base;
        if (!_mi_heap_visit_gc_blocks(&m->heaps[_Py_MIMALLOC_HEAP_GC], &v)) {
            err = -1;
            goto done;
        }
        *offset_out = offset_pre;
        if (!_mi_heap_visit_gc_blocks(&m->heaps[_Py_MIMALLOC_HEAP_GC_PRE], &v)) {
            err = -1;
            goto done;
        }
#ifdef _Py_OUT_OF_LINE_MANAGED_WEAKREF
        *offset_out = offset_pre8;
        if (!_mi_heap_visit_gc_blocks(&m->heaps[_Py_MIMALLOC_HEAP_GC_PRE8], &v)) {
            err = -1;
            goto done;
        }
#endif
    }

    mi_subproc_t *subproc = interp->mimalloc.subproc;
    *offset_out = offset_base;
    if (!_mi_abandoned_visit_gc_blocks(subproc, _Py_MIMALLOC_HEAP_GC, &v)) {
        err = -1;
        goto done;
    }
    *offset_out = offset_pre;
    if (!_mi_abandoned_visit_gc_blocks(subproc, _Py_MIMALLOC_HEAP_GC_PRE, &v)) {
        err = -1;
        goto done;
    }
#ifdef _Py_OUT_OF_LINE_MANAGED_WEAKREF
    *offset_out = offset_pre8;
    if (!_mi_abandoned_visit_gc_blocks(subproc, _Py_MIMALLOC_HEAP_GC_PRE8, &v)) {
        err = -1;
        goto done;
    }
#endif

done:
    HEAD_UNLOCK(&_PyRuntime);
    return err;
}

void
_PyGC_InitState(GCState *gcstate)
{
    for (int i = 0; i < NUM_GENERATIONS; i++) {
        assert(gcstate->generations[i].count == 0);
    }
    gcstate->scratch_candidates.items = NULL;
    gcstate->scratch_candidates.capacity = 0;
    gcstate->scratch_bfs.items = NULL;
    gcstate->scratch_bfs.capacity = 0;
}

PyStatus
_PyGC_Init(PyInterpreterState *interp)
{
    GCState *gcstate = &interp->gc;

    gcstate->generation_stats = PyMem_RawCalloc(1, sizeof(struct gc_stats));
    if (gcstate->generation_stats == NULL) {
        return _PyStatus_NO_MEMORY();
    }

    gcstate->garbage = PyList_New(0);
    if (gcstate->garbage == NULL) {
        return _PyStatus_NO_MEMORY();
    }

    PyStatus status = _PyGC_TraceInit(interp);
    if (_PyStatus_EXCEPTION(status)) {
        return status;
    }

    gcstate->callbacks = PyList_New(0);
    if (gcstate->callbacks == NULL) {
        return _PyStatus_NO_MEMORY();
    }

    return _PyStatus_OK();
}

#define GC_PREFETCH_RING_SIZE 16
#define GC_PREFETCH_RING_MASK (GC_PREFETCH_RING_SIZE - 1u)

typedef struct {
    uintptr_t parent_tagged;  /* (uintptr_t)parent | (is_untrackable ? 1u : 0u) */
    PyObject *child;
} gc_edge_slot;

typedef struct {
    gc_edge_slot slots[GC_PREFETCH_RING_SIZE];
    unsigned idx;
    gc_refs_table *rt;
    Py_ssize_t has_edge_count;
} gc_decref_ring;

static inline void
gc_decref_ring_process(gc_decref_ring *ring, gc_edge_slot prev)
{
    PyObject *child = prev.child;
    PyObject *parent = (PyObject *)(prev.parent_tagged & ~(uintptr_t)1);
    _PyObject_ASSERT(parent, !_PyObject_IsFreed(child));
    if (child->ob_gc_bits & _PyGC_BITS_COLLECTING) {
        _PyObject_ASSERT(child, _PyObject_IS_GC(child));
        gc_decref(ring->rt, child);
        uint8_t pbits = parent->ob_gc_bits;
        if (!(pbits & _PyGC_BITS_HAS_EDGE)) {
            parent->ob_gc_bits = (uint8_t)(pbits | _PyGC_BITS_HAS_EDGE | _PyGC_BITS_HAS_GC_REF);
            ring->has_edge_count++;
        }
    }
    else if ((prev.parent_tagged & 1u) && (child->ob_flags & _Py_OBJ_HAVE_GC)) {
        if (!(parent->ob_gc_bits & _PyGC_BITS_HAS_GC_REF)) {
            if (!PyTuple_CheckExact(child) ||
                _PyObject_GC_IS_TRACKED(child))
            {
                parent->ob_gc_bits |= _PyGC_BITS_HAS_GC_REF;
            }
        }
    }
}

static inline void
gc_decref_ring_push_tagged(gc_decref_ring *ring, uintptr_t parent_tagged, PyObject *child)
{
    OBJECT_STAT_INC(object_visits);
    __builtin_prefetch(child, 0, 3);
    unsigned idx = ring->idx;
    gc_edge_slot prev = ring->slots[idx];
    ring->slots[idx].parent_tagged = parent_tagged;
    ring->slots[idx].child = child;
    ring->idx = (idx + 1u) & GC_PREFETCH_RING_MASK;
    if (prev.child != NULL) {
        gc_decref_ring_process(ring, prev);
    }
}

/* Direct check for L1-hot non-untrackable children (e.g. heap type `tp` of
 * an instance) without consuming a prefetch-ring slot. */
static inline void
gc_decref_direct_nountrack(gc_decref_ring *ring, PyObject *parent, PyObject *child)
{
    OBJECT_STAT_INC(object_visits);
    _PyObject_ASSERT(parent, !_PyObject_IsFreed(child));
    if (Py_UNLIKELY(child->ob_gc_bits & _PyGC_BITS_COLLECTING)) {
        _PyObject_ASSERT(child, _PyObject_IS_GC(child));
        gc_decref(ring->rt, child);
        uint8_t pbits = parent->ob_gc_bits;
        if (!(pbits & _PyGC_BITS_HAS_EDGE)) {
            parent->ob_gc_bits = (uint8_t)(pbits | _PyGC_BITS_HAS_EDGE | _PyGC_BITS_HAS_GC_REF);
            ring->has_edge_count++;
        }
    }
}

static inline void
gc_decref_ring_drain(gc_decref_ring *ring)
{
    for (unsigned i = 0; i < GC_PREFETCH_RING_SIZE; i++) {
        gc_edge_slot prev = ring->slots[i];
        if (prev.child != NULL) {
            ring->slots[i].child = NULL;
            gc_decref_ring_process(ring, prev);
        }
    }
}

typedef struct {
    Py_ssize_t surviving;
    Py_ssize_t reached;
    uint8_t next_gen_bits;
    bool promote;
    gc_objvec *resurrected;
} gc_reach_state;

/* Finalize a newly-confirmed reachable object: clear HAS_EDGE/HAS_GC_REF,
 * untrack eligible primitive-only dicts/lists/tuples, promote surviving
 * tracked objects directly to next_gen_bits, and optionally record in
 * resurrected (for post-finalizer resurrection checks). Kept out-of-line so
 * hot edge-traversal helpers inline cleanly into deduce_unreachable_vec(). */
static Py_NO_INLINE void
gc_finalize_reachable(gc_reach_state *st, PyObject *op)
{
    uint8_t bits = op->ob_gc_bits;
    if (bits & _PyGC_BITS_HAS_GC_REF) {
        bits &= (uint8_t)~(_PyGC_BITS_HAS_EDGE | _PyGC_BITS_HAS_GC_REF);
        if (st->promote && (bits & _PyGC_BITS_TRACKED)) {
            bits = (uint8_t)((bits & ~_PyGC_BITS_GEN_MASK) | st->next_gen_bits);
        }
        op->ob_gc_bits = bits;
        if (Py_TYPE(op) == &PyTuple_Type) {
            _PyTuple_MaybeUntrack(op);
        }
        if (op->ob_gc_bits & _PyGC_BITS_TRACKED) {
            assert(!st->promote || st->next_gen_bits != _PyGC_GEN_1 ||
                   _mi_ptr_page(op)->py_has_gen1 == 1);
            st->surviving++;
        }
    }
    else {
        PyTypeObject *tp = Py_TYPE(op);
        if ((tp == &PyDict_Type || tp == &PyList_Type || tp == &PyTuple_Type) &&
            (bits & _PyGC_BITS_TRACKED))
        {
            _PyObject_GC_UNTRACK(op);
        }
        else if (bits & _PyGC_BITS_TRACKED) {
            bits &= (uint8_t)~_PyGC_BITS_HAS_EDGE;
            if (st->promote) {
                bits = (uint8_t)((bits & ~_PyGC_BITS_GEN_MASK) | st->next_gen_bits);
                assert(st->next_gen_bits != _PyGC_GEN_1 ||
                       _mi_ptr_page(op)->py_has_gen1 == 1);
            }
            op->ob_gc_bits = bits;
            st->surviving++;
        }
        else {
            op->ob_gc_bits = (uint8_t)(bits & ~_PyGC_BITS_HAS_EDGE);
        }
    }
    if (Py_UNLIKELY(st->resurrected != NULL)) {
        assert(st->resurrected->count < st->resurrected->capacity);
        st->resurrected->items[st->resurrected->count++] = op;
    }
}

typedef struct {
    PyObject *slots[GC_PREFETCH_RING_SIZE];
    unsigned idx;
    gc_objvec *bfs_queue;
    gc_reach_state *state;
} gc_reach_ring;

static inline Py_ALWAYS_INLINE void
gc_reach_mark(gc_reach_ring *ring, PyObject *prev)
{
    if (Py_UNLIKELY(prev->ob_gc_bits & _PyGC_BITS_COLLECTING)) {
        _PyObject_ASSERT(prev, _PyObject_IS_GC(prev));
        _PyObject_ASSERT(prev, _PyObject_GC_IS_TRACKED(prev));
        prev->ob_gc_bits &= (uint8_t)~_PyGC_BITS_COLLECTING;
        ring->state->reached++;
        if (prev->ob_gc_bits & _PyGC_BITS_HAS_EDGE) {
            assert(ring->bfs_queue->count < ring->bfs_queue->capacity);
            ring->bfs_queue->items[ring->bfs_queue->count++] = prev;
        }
        else {
            gc_finalize_reachable(ring->state, prev);
        }
    }
}

static inline Py_ALWAYS_INLINE void
gc_reach_ring_push(gc_reach_ring *ring, PyObject *child)
{
    OBJECT_STAT_INC(object_visits);
    __builtin_prefetch(child, 0, 3);
    unsigned idx = ring->idx;
    PyObject *prev = ring->slots[idx];
    ring->slots[idx] = child;
    ring->idx = (idx + 1u) & GC_PREFETCH_RING_MASK;
    if (prev != NULL) {
        gc_reach_mark(ring, prev);
    }
}

static inline void
gc_reach_direct(gc_reach_ring *ring, PyObject *child)
{
    OBJECT_STAT_INC(object_visits);
    if (Py_UNLIKELY(child->ob_gc_bits & _PyGC_BITS_COLLECTING)) {
        gc_reach_mark(ring, child);
    }
}

static inline void
gc_reach_ring_drain(gc_reach_ring *ring)
{
    for (unsigned i = 0; i < GC_PREFETCH_RING_SIZE; i++) {
        PyObject *prev = ring->slots[i];
        if (prev != NULL) {
            ring->slots[i] = NULL;
            gc_reach_mark(ring, prev);
        }
    }
}

struct gc_subtract_ctx {
    uintptr_t parent_tagged;
    gc_decref_ring *ring;
};

int
_PyGC_VisitDecref(PyObject *op, void *arg)
{
    struct gc_subtract_ctx *ctx = (struct gc_subtract_ctx *)arg;
    gc_decref_ring_push_tagged(ctx->ring, ctx->parent_tagged, op);
    return 0;
}

struct gc_reachable_ctx {
    gc_objvec *reachable;
    bool oom;
};

static int
visit_reachable_vec(PyObject *op, void *arg)
{
    gc_reach_ring_push((gc_reach_ring *)arg, op);
    return 0;
}

static int
visit_move_vec(PyObject *op, void *arg)
{
    OBJECT_STAT_INC(object_visits);
    if (op->ob_gc_bits & _PyGC_BITS_COLLECTING) {
        _PyObject_ASSERT(op, _PyObject_IS_GC(op));
        struct gc_reachable_ctx *ctx = (struct gc_reachable_ctx *)arg;
        op->ob_gc_bits &= (uint8_t)~_PyGC_BITS_COLLECTING;
        if (!gc_objvec_push(ctx->reachable, op)) {
            ctx->oom = true;
            return 1;
        }
    }
    return 0;
}

static inline void
gc_visit_decref_val_tagged(uintptr_t parent_tagged, gc_decref_ring *ring, PyValue v)
{
    if (PyValue_RefcountOnObject(v)) {
        gc_decref_ring_push_tagged(ring, parent_tagged, PyValue_AsKnownObjectBorrow(v));
    }
}

static inline Py_ALWAYS_INLINE void
gc_visit_reachable_val_fast(gc_reach_ring *ring, PyValue v)
{
    if (PyValue_RefcountOnObject(v)) {
        gc_reach_ring_push(ring, PyValue_AsKnownObjectBorrow(v));
    }
}

static inline void
gc_visit_decref_opt_nountrack(PyObject *parent, gc_decref_ring *ring, PyObject *child)
{
    if (child != NULL) {
        gc_decref_ring_push_tagged(ring, (uintptr_t)parent, child);
    }
}

static inline Py_ALWAYS_INLINE void
gc_visit_reachable_opt(gc_reach_ring *ring, PyObject *child)
{
    if (child != NULL) {
        gc_reach_ring_push(ring, child);
    }
}

static inline void
gc_prefetch_container_backing(PyObject *op)
{
    PyTypeObject *tp = Py_TYPE(op);
    if (tp == &PyDict_Type) {
        PyDictObject *mp = (PyDictObject *)op;
        if (mp->ma_used != 0) {
            __builtin_prefetch(mp->ma_keys, 0, 3);
            if (mp->ma_values != NULL) {
                __builtin_prefetch(mp->ma_values, 0, 3);
            }
            else {
                __builtin_prefetch((const char *)mp->ma_keys + 64, 0, 1);
            }
        }
    }
    else if (tp == &PyList_Type) {
        PyListObject *lst = (PyListObject *)op;
        if (Py_SIZE(lst) != 0) {
            __builtin_prefetch(lst->ob_item, 0, 3);
        }
    }
    else if (tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) {
        return;
    }
    else if (tp == &PyFrozenDict_Type) {
        PyDictObject *mp = (PyDictObject *)op;
        if (mp->ma_used != 0) {
            __builtin_prefetch(mp->ma_keys, 0, 3);
        }
    }
    else if (tp == &PySet_Type || tp == &PyFrozenSet_Type) {
        PySetObject *so = (PySetObject *)op;
        if (so->used != 0) {
            __builtin_prefetch(so->table, 0, 3);
        }
    }
    else if (tp == &PyFunction_Type) {
        __builtin_prefetch((const char *)op + 64, 0, 3);
        __builtin_prefetch((const char *)op + 128, 0, 3);
    }
}

static Py_NO_INLINE void
gc_visit_subtype_decref_slow(PyObject *op, PyTypeObject *tp, traverseproc subtype_trav,
                             gc_decref_ring *ring, struct gc_subtract_ctx *sctx)
{
    uintptr_t ptag = (uintptr_t)op;
    PyTypeObject *base = tp;
    traverseproc basetraverse;
    while ((basetraverse = base->tp_traverse) == subtype_trav) {
        Py_ssize_t n = Py_SIZE(base);
        if (n != 0) {
            assert(_PyType_HasFeature(Py_TYPE(base), Py_TPFLAGS_ITEMS_AT_END));
            PyMemberDef *mp = (PyMemberDef *)((char *)base + Py_TYPE(base)->tp_basicsize);
            if (!Py_UNLIKELY(tp->tp_itemsize != 0)) {
                for (Py_ssize_t j = 0; j < n; j++, mp++) {
                    if (mp->type == _Py_T_VALUE_EX || mp->type == _Py_T_VALUE) {
                        PyValue slot = *(PyValue *)((unsigned char *)op + mp->offset);
                        _PyValue_RecheckHome(slot);
                        gc_visit_decref_val_tagged(ptag, ring, slot);
                    }
                    else if (mp->type == Py_T_OBJECT_EX) {
                        PyObject *obj = *(PyObject **)((unsigned char *)op + mp->offset);
                        if (obj != NULL) {
                            gc_decref_ring_push_tagged(ring, ptag, obj);
                        }
                    }
                }
            }
            else {
                size_t items_bytes = _Py_SIZE_ROUND_UP(
                    Py_SIZE(op) * tp->tp_itemsize, SIZEOF_VOID_P);
                for (Py_ssize_t j = 0; j < n; j++, mp++) {
                    unsigned char *addr = (unsigned char *)op + mp->offset;
                    if (mp->flags & _Py_AFTER_ITEMS) {
                        addr += items_bytes;
                    }
                    if (mp->type == _Py_T_VALUE_EX || mp->type == _Py_T_VALUE) {
                        PyValue slot = *(PyValue *)addr;
                        _PyValue_RecheckHome(slot);
                        gc_visit_decref_val_tagged(ptag, ring, slot);
                    }
                    else if (mp->type == Py_T_OBJECT_EX) {
                        PyObject *obj = *(PyObject **)addr;
                        if (obj != NULL) {
                            gc_decref_ring_push_tagged(ring, ptag, obj);
                        }
                    }
                }
            }
        }
        base = base->tp_base;
        assert(base != NULL);
    }

    if (tp->tp_dictoffset != base->tp_dictoffset) {
        assert(base->tp_dictoffset == 0);
        if (tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) {
            assert(tp->tp_dictoffset == -1);
            PyDictObject *dict = _PyObject_ManagedDictPointer(op)->dict;
            if (dict != NULL) {
                gc_decref_ring_push_tagged(ring, ptag, (PyObject *)dict);
            }
            else if (tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) {
                PyDictValues *values = _PyObject_InlineValues(op);
                if (values->valid) {
                    Py_ssize_t cap = values->capacity;
                    PyValue *vals = values->values;
                    for (Py_ssize_t j = 0; j < cap; j++) {
                        gc_visit_decref_val_tagged(ptag, ring, vals[j]);
                    }
                }
            }
        }
        else {
            PyObject **dictptr = _PyObject_ComputedDictPointer(op);
            if (dictptr != NULL && *dictptr != NULL) {
                gc_decref_ring_push_tagged(ring, ptag, *dictptr);
            }
        }
    }

    if ((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) &&
        (!basetraverse || !(base->tp_flags & Py_TPFLAGS_HEAPTYPE)))
    {
        gc_decref_direct_nountrack(ring, op, (PyObject *)tp);
    }

    if (basetraverse != NULL) {
        sctx->parent_tagged = ptag;
        (void)basetraverse(op, _PyGC_VisitDecref, sctx);
    }
}

static inline void
gc_visit_subtype_decref(PyObject *op, PyTypeObject *tp, traverseproc subtype_trav,
                        gc_decref_ring *ring, struct gc_subtract_ctx *sctx)
{
    if (Py_SIZE(tp) == 0 && tp->tp_base == &PyBaseObject_Type &&
        (tp->tp_flags & (Py_TPFLAGS_MANAGED_DICT | Py_TPFLAGS_INLINE_VALUES)) ==
        (Py_TPFLAGS_MANAGED_DICT | Py_TPFLAGS_INLINE_VALUES))
    {
        uintptr_t ptag = (uintptr_t)op;
        PyDictObject *dict = _PyObject_ManagedDictPointer(op)->dict;
        if (dict == NULL) {
            PyDictValues *values = _PyObject_InlineValues(op);
            if (values->valid) {
                Py_ssize_t cap = values->capacity;
                PyValue *vals = values->values;
                for (Py_ssize_t j = 0; j < cap; j++) {
                    gc_visit_decref_val_tagged(ptag, ring, vals[j]);
                }
            }
        }
        else {
            gc_decref_ring_push_tagged(ring, ptag, (PyObject *)dict);
        }
        if (tp->tp_flags & Py_TPFLAGS_HEAPTYPE) {
            gc_decref_direct_nountrack(ring, op, (PyObject *)tp);
        }
        return;
    }
    gc_visit_subtype_decref_slow(op, tp, subtype_trav, ring, sctx);
}

static Py_NO_INLINE void
gc_visit_subtype_reachable_slow(PyObject *op, PyTypeObject *tp, traverseproc subtype_trav,
                                gc_reach_ring *ring)
{
    PyTypeObject *base = tp;
    traverseproc basetraverse;
    while ((basetraverse = base->tp_traverse) == subtype_trav) {
        Py_ssize_t n = Py_SIZE(base);
        if (n != 0) {
            assert(_PyType_HasFeature(Py_TYPE(base), Py_TPFLAGS_ITEMS_AT_END));
            PyMemberDef *mp = (PyMemberDef *)((char *)base + Py_TYPE(base)->tp_basicsize);
            if (!Py_UNLIKELY(tp->tp_itemsize != 0)) {
                for (Py_ssize_t j = 0; j < n; j++, mp++) {
                    if (mp->type == _Py_T_VALUE_EX || mp->type == _Py_T_VALUE) {
                        PyValue slot = *(PyValue *)((unsigned char *)op + mp->offset);
                        _PyValue_RecheckHome(slot);
                        gc_visit_reachable_val_fast(ring, slot);
                    }
                    else if (mp->type == Py_T_OBJECT_EX) {
                        PyObject *obj = *(PyObject **)((unsigned char *)op + mp->offset);
                        if (obj != NULL) {
                            gc_reach_ring_push(ring, obj);
                        }
                    }
                }
            }
            else {
                size_t items_bytes = _Py_SIZE_ROUND_UP(
                    Py_SIZE(op) * tp->tp_itemsize, SIZEOF_VOID_P);
                for (Py_ssize_t j = 0; j < n; j++, mp++) {
                    unsigned char *addr = (unsigned char *)op + mp->offset;
                    if (mp->flags & _Py_AFTER_ITEMS) {
                        addr += items_bytes;
                    }
                    if (mp->type == _Py_T_VALUE_EX || mp->type == _Py_T_VALUE) {
                        PyValue slot = *(PyValue *)addr;
                        _PyValue_RecheckHome(slot);
                        gc_visit_reachable_val_fast(ring, slot);
                    }
                    else if (mp->type == Py_T_OBJECT_EX) {
                        PyObject *obj = *(PyObject **)addr;
                        if (obj != NULL) {
                            gc_reach_ring_push(ring, obj);
                        }
                    }
                }
            }
        }
        base = base->tp_base;
        assert(base != NULL);
    }

    if (tp->tp_dictoffset != base->tp_dictoffset) {
        assert(base->tp_dictoffset == 0);
        if (tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) {
            assert(tp->tp_dictoffset == -1);
            PyDictObject *dict = _PyObject_ManagedDictPointer(op)->dict;
            if (dict != NULL) {
                gc_reach_ring_push(ring, (PyObject *)dict);
            }
            else if (tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) {
                PyDictValues *values = _PyObject_InlineValues(op);
                if (values->valid) {
                    Py_ssize_t cap = values->capacity;
                    PyValue *vals = values->values;
                    for (Py_ssize_t j = 0; j < cap; j++) {
                        gc_visit_reachable_val_fast(ring, vals[j]);
                    }
                }
            }
        }
        else {
            PyObject **dictptr = _PyObject_ComputedDictPointer(op);
            if (dictptr != NULL && *dictptr != NULL) {
                gc_reach_ring_push(ring, *dictptr);
            }
        }
    }

    if ((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) &&
        (!basetraverse || !(base->tp_flags & Py_TPFLAGS_HEAPTYPE)))
    {
        gc_reach_direct(ring, (PyObject *)tp);
    }

    if (basetraverse != NULL) {
        (void)basetraverse(op, visit_reachable_vec, ring);
    }
}

static inline void
gc_visit_subtype_reachable(PyObject *op, PyTypeObject *tp, traverseproc subtype_trav,
                           gc_reach_ring *ring)
{
    if (Py_SIZE(tp) == 0 && tp->tp_base == &PyBaseObject_Type &&
        (tp->tp_flags & (Py_TPFLAGS_MANAGED_DICT | Py_TPFLAGS_INLINE_VALUES)) ==
        (Py_TPFLAGS_MANAGED_DICT | Py_TPFLAGS_INLINE_VALUES))
    {
        PyDictObject *dict = _PyObject_ManagedDictPointer(op)->dict;
        if (dict == NULL) {
            PyDictValues *values = _PyObject_InlineValues(op);
            if (values->valid) {
                Py_ssize_t cap = values->capacity;
                PyValue *vals = values->values;
                for (Py_ssize_t j = 0; j < cap; j++) {
                    gc_visit_reachable_val_fast(ring, vals[j]);
                }
            }
        }
        else {
            gc_reach_ring_push(ring, (PyObject *)dict);
        }
        if (tp->tp_flags & Py_TPFLAGS_HEAPTYPE) {
            gc_reach_direct(ring, (PyObject *)tp);
        }
        return;
    }
    gc_visit_subtype_reachable_slow(op, tp, subtype_trav, ring);
}

/* Partition `candidates` into reachable (finalized/untracked/promoted in-place
 * with _PyGC_BITS_COLLECTING cleared, and appended to `resurrected_out` when
 * non-NULL) and `unreachable_out` (with _PyGC_BITS_COLLECTING set).
 * Always resets ob_gc_refs = 0 on every candidate before returning.
 * When `pre_rt` is non-NULL, `gather_page_visitor` already initialized
 * ob_gc_refs and _PyGC_BITS_COLLECTING on every candidate; ownership of
 * `pre_rt` is consumed by this call.
 * When `held_ref` is true, each candidate has +1 ref held by the caller.
 * Returns 0 on success, -1 on OOM (leaving all bits/refs cleanly reset). */
static int
deduce_unreachable_vec(GCState *gcstate, gc_objvec *candidates,
                       gc_objvec *resurrected_out,
                       gc_objvec *unreachable_out, Py_ssize_t *surviving_out,
                       gc_refs_table *pre_rt, uint8_t next_gen_bits,
                       bool promote, bool held_ref)
{
    gc_refs_table local_rt;
    gc_refs_table *rt;
    if (pre_rt != NULL) {
        rt = pre_rt;
    }
    else {
        gc_refs_init(&local_rt);
        rt = &local_rt;
    }
    traverseproc subtype_trav = _PyType_GetSubtypeTraverse();

    Py_ssize_t n = candidates->count;
    PyObject **citems = candidates->items;

    // Step 1: Initialize gc_refs and mark all candidates COLLECTING
    // (skipped when gather_page_visitor already initialized them in L1).
    if (pre_rt == NULL) {
        for (Py_ssize_t i = 0; i < n; i++) {
            if (i + 24 < n) {
                __builtin_prefetch(citems[i + 24], 0, 1);
            }
            if (i + 8 < n) {
                __builtin_prefetch(citems[i + 8], 1, 3);
            }
            PyObject *op = citems[i];
            _PyObject_ASSERT(op, !_Py_IsImmortal(op));
            _PyObject_ASSERT(op, (op->ob_gc_bits & (_PyGC_BITS_COLLECTING | _PyGC_BITS_HAS_EDGE | _PyGC_BITS_HAS_GC_REF)) == 0);
            Py_ssize_t rc = Py_REFCNT(op);
            if (held_ref) {
                _PyObject_ASSERT(op, rc >= 1);
                rc -= 1;
            }
            else {
                _PyObject_ASSERT(op, rc > 0);
            }
            op->ob_gc_bits |= _PyGC_BITS_COLLECTING;
            if (!gc_refs_set_initial(rt, op, rc)) {
                goto oom_before_step3;
            }
        }
    }

    // Step 2: Subtract internal references (devirtualized top types + 16-way prefetch ring).
    gc_decref_ring dring = { .idx = 0, .rt = rt, .has_edge_count = 0 };
    struct gc_subtract_ctx sctx = { .parent_tagged = 0, .ring = &dring };
    for (Py_ssize_t i = 0; i < n; i++) {
        if (i + 8 < n) {
            __builtin_prefetch(citems[i + 8], 0, 3);
        }
        if (i + 4 < n) {
            gc_prefetch_container_backing(citems[i + 4]);
        }
        PyObject *op = citems[i];
        PyTypeObject *tp = Py_TYPE(op);
        if (tp == &PyDict_Type) {
            PyDictObject *mp = (PyDictObject *)op;
            if (mp->ma_used == 0) {
                continue;
            }
            uintptr_t ptag = (uintptr_t)op | 1u;
            PyDictKeysObject *keys = mp->ma_keys;
            Py_ssize_t dn = keys->dk_nentries;
            if (keys->dk_kind != DICT_KEYS_GENERAL) {
                if (mp->ma_values != NULL) {
                    PyValue *vals = mp->ma_values->values;
                    for (Py_ssize_t j = 0; j < dn; j++) {
                        gc_visit_decref_val_tagged(ptag, &dring, vals[j]);
                    }
                }
                else {
                    PyDictUnicodeEntry *entries = (PyDictUnicodeEntry *)(
                        (char *)keys->dk_indices + ((size_t)1 << keys->dk_log2_index_bytes));
                    for (Py_ssize_t j = 0; j < dn; j++) {
                        gc_visit_decref_val_tagged(ptag, &dring, entries[j].me_value);
                    }
                }
            }
            else {
                PyDictKeyEntry *entries = (PyDictKeyEntry *)(
                    (char *)keys->dk_indices + ((size_t)1 << keys->dk_log2_index_bytes));
                for (Py_ssize_t j = 0; j < dn; j++) {
                    PyValue mv = entries[j].me_value;
                    if (!PyValue_IsNull(mv)) {
                        gc_visit_decref_val_tagged(ptag, &dring, mv);
                        gc_visit_decref_val_tagged(ptag, &dring, entries[j].me_key);
                    }
                }
            }
        }
        else if (tp == &PyList_Type) {
            PyListObject *lst = (PyListObject *)op;
            Py_ssize_t ln = Py_SIZE(lst);
            if (ln == 0) {
                continue;
            }
            uintptr_t ptag = (uintptr_t)op | 1u;
            PyValue *items = lst->ob_item;
            for (Py_ssize_t j = 0; j < ln; j++) {
                PyValue lv = items[j];
                if (Py_UNLIKELY(PyValue_IsNull(lv))) {
                    /* Partially-constructed list (e.g. PyList_New(n) before C
                     * code fills it via PyList_SET_ITEM): keep tracked so
                     * subsequent raw item stores cannot hide a cycle. */
                    op->ob_gc_bits |= _PyGC_BITS_HAS_GC_REF;
                }
                else {
                    gc_visit_decref_val_tagged(ptag, &dring, lv);
                }
            }
        }
        else if (tp->tp_traverse == subtype_trav) {
            gc_visit_subtype_decref(op, tp, subtype_trav, &dring, &sctx);
        }
        else if (tp == &PyTuple_Type) {
            if (_PyObject_HasNoCountedRefs(op)) {
                continue;
            }
            uintptr_t ptag = (uintptr_t)op | 1u;
            PyTupleObject *tup = (PyTupleObject *)op;
            Py_ssize_t tn = Py_SIZE(tup);
            for (Py_ssize_t j = 0; j < tn; j++) {
                PyValue tv = tup->ob_item[j];
                if (PyValue_IsNull(tv)) {
                    op->ob_gc_bits |= _PyGC_BITS_HAS_GC_REF;
                }
                else {
                    gc_visit_decref_val_tagged(ptag, &dring, tv);
                }
            }
        }
        else if (tp == &PyFunction_Type) {
            PyFunctionObject *f = (PyFunctionObject *)op;
            gc_visit_decref_opt_nountrack(op, &dring, f->func_code);
            gc_visit_decref_opt_nountrack(op, &dring, f->func_globals);
            gc_visit_decref_opt_nountrack(op, &dring, f->func_defaults);
            gc_visit_decref_opt_nountrack(op, &dring, f->func_builtins);
            gc_visit_decref_opt_nountrack(op, &dring, f->func_kwdefaults);
            gc_visit_decref_opt_nountrack(op, &dring, f->func_closure);
            gc_visit_decref_opt_nountrack(op, &dring, f->func_name);
            gc_visit_decref_opt_nountrack(op, &dring, f->func_qualname);
            gc_visit_decref_opt_nountrack(op, &dring, f->func_doc);
            gc_visit_decref_opt_nountrack(op, &dring, f->func_dict);
            gc_visit_decref_opt_nountrack(op, &dring, f->func_module);
            gc_visit_decref_opt_nountrack(op, &dring, f->func_annotations);
            gc_visit_decref_opt_nountrack(op, &dring, f->func_annotate);
            gc_visit_decref_opt_nountrack(op, &dring, f->func_typeparams);
        }
        else if (tp == &PyCell_Type) {
            gc_visit_decref_val_tagged((uintptr_t)op, &dring, ((PyCellObject *)op)->ob_ref);
        }
        else if (tp == &PyMethod_Type) {
            PyMethodObject *im = (PyMethodObject *)op;
            gc_visit_decref_opt_nountrack(op, &dring, im->im_func);
            gc_visit_decref_val_tagged((uintptr_t)op, &dring, im->im_self);
        }
        else if (tp == &PySet_Type || tp == &PyFrozenSet_Type) {
            PySetObject *so = (PySetObject *)op;
            if (so->used == 0) {
                continue;
            }
            uintptr_t ptag = (uintptr_t)op;
            setentry *table = so->table;
            Py_ssize_t mask = so->mask;
            for (Py_ssize_t j = 0; j <= mask; j++) {
                if (table[j].hash != -1) {
                    gc_visit_decref_val_tagged(ptag, &dring, table[j].key);
                }
            }
        }
        else if (tp == &PyFrozenDict_Type) {
            PyDictObject *mp = (PyDictObject *)op;
            if (mp->ma_used == 0) {
                continue;
            }
            uintptr_t ptag = (uintptr_t)op;
            PyDictKeysObject *keys = mp->ma_keys;
            Py_ssize_t dn = keys->dk_nentries;
            if (keys->dk_kind != DICT_KEYS_GENERAL) {
                PyDictUnicodeEntry *entries = (PyDictUnicodeEntry *)(
                    (char *)keys->dk_indices + ((size_t)1 << keys->dk_log2_index_bytes));
                for (Py_ssize_t j = 0; j < dn; j++) {
                    gc_visit_decref_val_tagged(ptag, &dring, entries[j].me_value);
                }
            }
            else {
                PyDictKeyEntry *entries = (PyDictKeyEntry *)(
                    (char *)keys->dk_indices + ((size_t)1 << keys->dk_log2_index_bytes));
                for (Py_ssize_t j = 0; j < dn; j++) {
                    PyValue mv = entries[j].me_value;
                    if (!PyValue_IsNull(mv)) {
                        gc_visit_decref_val_tagged(ptag, &dring, mv);
                        gc_visit_decref_val_tagged(ptag, &dring, entries[j].me_key);
                    }
                }
            }
        }
        else if (tp == &PyMethodDescr_Type || tp == &PyWrapperDescr_Type ||
                 tp == &PyMemberDescr_Type || tp == &PyGetSetDescr_Type ||
                 tp == &PyClassMethodDescr_Type)
        {
            PyObject *dtype = (PyObject *)((PyDescrObject *)op)->d_type;
            if (dtype != NULL) {
                gc_decref_direct_nountrack(&dring, op, dtype);
            }
        }
        else if (tp == &_PyWeakref_RefType || tp == &_PyWeakref_ProxyType ||
                 tp == &_PyWeakref_CallableProxyType)
        {
            gc_visit_decref_opt_nountrack(op, &dring, ((PyWeakReference *)op)->wr_callback);
        }
        else if (tp == &PyCFunction_Type || tp == &PyCMethod_Type) {
            PyCFunctionObject *cm = (PyCFunctionObject *)op;
            if (tp == &PyCMethod_Type) {
                gc_visit_decref_opt_nountrack(op, &dring, (PyObject *)((PyCMethodObject *)cm)->mm_class);
            }
            gc_visit_decref_val_tagged((uintptr_t)op, &dring, cm->m_self);
            gc_visit_decref_opt_nountrack(op, &dring, cm->m_module);
        }
        else if (tp == &PyModule_Type) {
            PyModuleObject *mod = (PyModuleObject *)op;
            if (mod->md_state_traverse &&
                (mod->md_state_size <= 0 || mod->md_state != NULL))
            {
                sctx.parent_tagged = (uintptr_t)op;
                (void)mod->md_state_traverse(op, _PyGC_VisitDecref, &sctx);
            }
            gc_visit_decref_opt_nountrack(op, &dring, mod->md_dict);
        }
        else {
            sctx.parent_tagged = (uintptr_t)op;
            (void)tp->tp_traverse(op, _PyGC_VisitDecref, &sctx);
        }
    }
    gc_decref_ring_drain(&dring);

    // Pre-reserve bfs_queue to hold ONLY objects with HAS_EDGE (at most
    // dring.has_edge_count) and optional resurrected_out (at most n) BEFORE
    // mutating candidates in Step 3 so Steps 3 & 4 cannot fail with OOM.
    gc_objvec bfs_queue;
    gc_scratch_take(&gcstate->scratch_bfs, &bfs_queue);
    if (dring.has_edge_count > 0 &&
        !gc_objvec_reserve(&bfs_queue, dring.has_edge_count))
    {
        gc_scratch_put(&gcstate->scratch_bfs, &bfs_queue);
        goto oom_before_step3;
    }
    if (resurrected_out != NULL &&
        (!gc_objvec_reserve(resurrected_out, resurrected_out->count + n) ||
         !gc_objvec_reserve(unreachable_out, unreachable_out->count + n)))
    {
        gc_scratch_put(&gcstate->scratch_bfs, &bfs_queue);
        goto oom_before_step3;
    }

    // Step 3: Seed BFS with directly reachable HAS_EDGE roots, finalize
    // leaf reachable objects immediately (clearing ob_gc_refs & promoting
    // in the same L1 hit), and compact zero-ref candidates in-place.
    gc_reach_state rstate = {
        .surviving = 0,
        .reached = 0,
        .next_gen_bits = next_gen_bits,
        .promote = promote,
        .resurrected = resurrected_out,
    };
    PyObject **qitems = bfs_queue.items;
    Py_ssize_t qcount = 0;
    Py_ssize_t zero_count = 0;
    for (Py_ssize_t i = 0; i < n; i++) {
        if (i + 24 < n) {
            __builtin_prefetch(citems[i + 24], 0, 1);
        }
        if (i + 8 < n) {
            __builtin_prefetch(citems[i + 8], 1, 3);
        }
        PyObject *op = citems[i];
        uint8_t r = op->ob_gc_refs;
        bool is_root;
        if ((uint8_t)(r - 1u) < (uint8_t)(_PyGC_REFS_OVERFLOW - 1u)) {
            is_root = true;
        }
        else if (r == 0) {
            is_root = false;
        }
        else {
            is_root = (gc_get_refs(rt, op) > 0);
        }
        op->ob_gc_refs = 0;
        if (is_root) {
            uint8_t bits = (uint8_t)(op->ob_gc_bits & ~_PyGC_BITS_COLLECTING);
            op->ob_gc_bits = bits;
            rstate.reached++;
            if (bits & _PyGC_BITS_HAS_EDGE) {
                assert(qcount < bfs_queue.capacity);
                qitems[qcount++] = op;
            }
            else {
                gc_finalize_reachable(&rstate, op);
            }
        }
        else {
            citems[zero_count++] = op;
        }
    }
    bfs_queue.count = qcount;
    gc_refs_fini(rt);

    // Step 4: Transitive closure from HAS_EDGE roots only.
    // Early-exit as soon as all n candidates are reached.
    Py_ssize_t ri = 0;
    if (rstate.reached < n && bfs_queue.count > 0) {
        gc_reach_ring rring = {
            .idx = 0,
            .bfs_queue = &bfs_queue,
            .state = &rstate,
        };
        for (;;) {
            if (rstate.reached == n) {
                break;
            }
            if (ri >= bfs_queue.count) {
                Py_ssize_t prev_reached = rstate.reached;
                gc_reach_ring_drain(&rring);
                if (rstate.reached == prev_reached) {
                    break;
                }
                continue;
            }
            if (ri + 8 < bfs_queue.count) {
                __builtin_prefetch(bfs_queue.items[ri + 8], 0, 3);
            }
            if (ri + 4 < bfs_queue.count) {
                gc_prefetch_container_backing(bfs_queue.items[ri + 4]);
            }
            PyObject *op = bfs_queue.items[ri++];
            PyTypeObject *tp = Py_TYPE(op);
            if (tp == &PyDict_Type) {
                PyDictObject *mp = (PyDictObject *)op;
                if (mp->ma_used != 0) {
                    PyDictKeysObject *keys = mp->ma_keys;
                    Py_ssize_t dn = keys->dk_nentries;
                    if (keys->dk_kind != DICT_KEYS_GENERAL) {
                        if (mp->ma_values != NULL) {
                            PyValue *vals = mp->ma_values->values;
                            for (Py_ssize_t j = 0; j < dn; j++) {
                                gc_visit_reachable_val_fast(&rring, vals[j]);
                            }
                        }
                        else {
                            PyDictUnicodeEntry *entries = (PyDictUnicodeEntry *)(
                                (char *)keys->dk_indices + ((size_t)1 << keys->dk_log2_index_bytes));
                            for (Py_ssize_t j = 0; j < dn; j++) {
                                gc_visit_reachable_val_fast(&rring, entries[j].me_value);
                            }
                        }
                    }
                    else {
                        PyDictKeyEntry *entries = (PyDictKeyEntry *)(
                            (char *)keys->dk_indices + ((size_t)1 << keys->dk_log2_index_bytes));
                        for (Py_ssize_t j = 0; j < dn; j++) {
                            PyValue mv = entries[j].me_value;
                            if (!PyValue_IsNull(mv)) {
                                gc_visit_reachable_val_fast(&rring, mv);
                                gc_visit_reachable_val_fast(&rring, entries[j].me_key);
                            }
                        }
                    }
                }
            }
            else if (tp == &PyList_Type) {
                PyListObject *lst = (PyListObject *)op;
                Py_ssize_t ln = Py_SIZE(lst);
                PyValue *items = lst->ob_item;
                for (Py_ssize_t j = 0; j < ln; j++) {
                    gc_visit_reachable_val_fast(&rring, items[j]);
                }
            }
            else if (tp->tp_traverse == subtype_trav) {
                gc_visit_subtype_reachable(op, tp, subtype_trav, &rring);
            }
            else if (tp == &PyTuple_Type) {
                if (!_PyObject_HasNoCountedRefs(op)) {
                    PyTupleObject *tup = (PyTupleObject *)op;
                    Py_ssize_t tn = Py_SIZE(tup);
                    for (Py_ssize_t j = 0; j < tn; j++) {
                        gc_visit_reachable_val_fast(&rring, tup->ob_item[j]);
                    }
                }
            }
            else if (tp == &PyFunction_Type) {
                PyFunctionObject *f = (PyFunctionObject *)op;
                gc_visit_reachable_opt(&rring, f->func_code);
                gc_visit_reachable_opt(&rring, f->func_globals);
                gc_visit_reachable_opt(&rring, f->func_defaults);
                gc_visit_reachable_opt(&rring, f->func_builtins);
                gc_visit_reachable_opt(&rring, f->func_kwdefaults);
                gc_visit_reachable_opt(&rring, f->func_closure);
                gc_visit_reachable_opt(&rring, f->func_name);
                gc_visit_reachable_opt(&rring, f->func_qualname);
                gc_visit_reachable_opt(&rring, f->func_doc);
                gc_visit_reachable_opt(&rring, f->func_dict);
                gc_visit_reachable_opt(&rring, f->func_module);
                gc_visit_reachable_opt(&rring, f->func_annotations);
                gc_visit_reachable_opt(&rring, f->func_annotate);
                gc_visit_reachable_opt(&rring, f->func_typeparams);
            }
            else if (tp == &PyCell_Type) {
                gc_visit_reachable_val_fast(&rring, ((PyCellObject *)op)->ob_ref);
            }
            else if (tp == &PyMethod_Type) {
                PyMethodObject *im = (PyMethodObject *)op;
                gc_visit_reachable_opt(&rring, im->im_func);
                gc_visit_reachable_val_fast(&rring, im->im_self);
            }
            else if (tp == &PySet_Type || tp == &PyFrozenSet_Type) {
                PySetObject *so = (PySetObject *)op;
                if (so->used != 0) {
                    setentry *table = so->table;
                    Py_ssize_t mask = so->mask;
                    for (Py_ssize_t j = 0; j <= mask; j++) {
                        if (table[j].hash != -1) {
                            gc_visit_reachable_val_fast(&rring, table[j].key);
                        }
                    }
                }
            }
            else if (tp == &PyFrozenDict_Type) {
                PyDictObject *mp = (PyDictObject *)op;
                if (mp->ma_used != 0) {
                    PyDictKeysObject *keys = mp->ma_keys;
                    Py_ssize_t dn = keys->dk_nentries;
                    if (keys->dk_kind != DICT_KEYS_GENERAL) {
                        PyDictUnicodeEntry *entries = (PyDictUnicodeEntry *)(
                            (char *)keys->dk_indices + ((size_t)1 << keys->dk_log2_index_bytes));
                        for (Py_ssize_t j = 0; j < dn; j++) {
                            gc_visit_reachable_val_fast(&rring, entries[j].me_value);
                        }
                    }
                    else {
                        PyDictKeyEntry *entries = (PyDictKeyEntry *)(
                            (char *)keys->dk_indices + ((size_t)1 << keys->dk_log2_index_bytes));
                        for (Py_ssize_t j = 0; j < dn; j++) {
                            PyValue mv = entries[j].me_value;
                            if (!PyValue_IsNull(mv)) {
                                gc_visit_reachable_val_fast(&rring, mv);
                                gc_visit_reachable_val_fast(&rring, entries[j].me_key);
                            }
                        }
                    }
                }
            }
            else if (tp == &PyMethodDescr_Type || tp == &PyWrapperDescr_Type ||
                     tp == &PyMemberDescr_Type || tp == &PyGetSetDescr_Type ||
                     tp == &PyClassMethodDescr_Type)
            {
                PyObject *dtype = (PyObject *)((PyDescrObject *)op)->d_type;
                if (dtype != NULL) {
                    gc_reach_direct(&rring, dtype);
                }
            }
            else if (tp == &_PyWeakref_RefType || tp == &_PyWeakref_ProxyType ||
                     tp == &_PyWeakref_CallableProxyType)
            {
                gc_visit_reachable_opt(&rring, ((PyWeakReference *)op)->wr_callback);
            }
            else if (tp == &PyCFunction_Type || tp == &PyCMethod_Type) {
                PyCFunctionObject *cm = (PyCFunctionObject *)op;
                if (tp == &PyCMethod_Type) {
                    gc_visit_reachable_opt(&rring, (PyObject *)((PyCMethodObject *)cm)->mm_class);
                }
                gc_visit_reachable_val_fast(&rring, cm->m_self);
                gc_visit_reachable_opt(&rring, cm->m_module);
            }
            else if (tp == &PyModule_Type) {
                PyModuleObject *mod = (PyModuleObject *)op;
                if (mod->md_state_traverse &&
                    (mod->md_state_size <= 0 || mod->md_state != NULL))
                {
                    (void)mod->md_state_traverse(op, visit_reachable_vec, &rring);
                }
                gc_visit_reachable_opt(&rring, mod->md_dict);
            }
            else {
                (void)tp->tp_traverse(op, visit_reachable_vec, &rring);
            }
            /* Every BFS item had HAS_EDGE (hence HAS_GC_REF) set: finalize
             * directly using already-loaded tp without redundant checks. */
            uint8_t fbits = (uint8_t)(op->ob_gc_bits & ~(_PyGC_BITS_HAS_EDGE | _PyGC_BITS_HAS_GC_REF));
            if (promote && (fbits & _PyGC_BITS_TRACKED)) {
                fbits = (uint8_t)((fbits & ~_PyGC_BITS_GEN_MASK) | next_gen_bits);
            }
            op->ob_gc_bits = fbits;
            if (Py_UNLIKELY(tp == &PyTuple_Type)) {
                _PyTuple_MaybeUntrack(op);
            }
            if (op->ob_gc_bits & _PyGC_BITS_TRACKED) {
                assert(!promote || next_gen_bits != _PyGC_GEN_1 ||
                       _mi_ptr_page(op)->py_has_gen1 == 1);
                rstate.surviving++;
            }
            if (Py_UNLIKELY(resurrected_out != NULL)) {
                assert(resurrected_out->count < resurrected_out->capacity);
                resurrected_out->items[resurrected_out->count++] = op;
            }
        }
    }

    // Finalize any BFS roots that did not need traversal (early-exit reached == n).
    for (; ri < bfs_queue.count; ri++) {
        if (ri + 8 < bfs_queue.count) {
            __builtin_prefetch(bfs_queue.items[ri + 8], 1, 3);
        }
        gc_finalize_reachable(&rstate, bfs_queue.items[ri]);
    }
    gc_scratch_put(&gcstate->scratch_bfs, &bfs_queue);

    // Step 5: Collect unreachable objects ONLY when reached < n, scanning
    // only the compacted zero-ref subset citems[0..zero_count-1].
    if (rstate.reached < n) {
        Py_ssize_t unreach_n = n - rstate.reached;
        if (!gc_objvec_reserve(unreachable_out, unreachable_out->count + unreach_n)) {
            for (Py_ssize_t i = 0; i < zero_count; i++) {
                PyObject *op = citems[i];
                if (op->ob_gc_bits & _PyGC_BITS_COLLECTING) {
                    op->ob_gc_bits &= (uint8_t)~(_PyGC_BITS_COLLECTING | _PyGC_BITS_HAS_EDGE | _PyGC_BITS_HAS_GC_REF);
                    uint8_t gen = gc_get_gen(op);
                    if (gen == 0) {
                        _mi_ptr_page(op)->py_gen0_cards |= gc_card_bit(op);
                    }
                    else if (gen == 1) {
                        _mi_ptr_page(op)->py_has_gen1 = 1;
                    }
                }
            }
            candidates->count = 0;
            unreachable_out->count = 0;
            *surviving_out = rstate.surviving;
            return -1;
        }
        PyObject **uitems = unreachable_out->items;
        Py_ssize_t ucount = unreachable_out->count;
        for (Py_ssize_t i = 0; i < zero_count; i++) {
            if (i + 16 < zero_count) {
                __builtin_prefetch(citems[i + 16], 0, 1);
            }
            PyObject *op = citems[i];
            if (op->ob_gc_bits & _PyGC_BITS_COLLECTING) {
                op->ob_gc_bits &= (uint8_t)~(_PyGC_BITS_HAS_EDGE | _PyGC_BITS_HAS_GC_REF);
                uitems[ucount++] = op;
            }
        }
        unreachable_out->count = ucount;
    }

    *surviving_out = rstate.surviving;
    return 0;

oom_before_step3:
    for (Py_ssize_t i = 0; i < n; i++) {
        PyObject *op = candidates->items[i];
        op->ob_gc_refs = 0;
        op->ob_gc_bits &= (uint8_t)~(_PyGC_BITS_COLLECTING | _PyGC_BITS_HAS_EDGE | _PyGC_BITS_HAS_GC_REF);
    }
    gc_refs_fini(rt);
    if (resurrected_out != NULL) {
        resurrected_out->count = 0;
    }
    unreachable_out->count = 0;
    *surviving_out = 0;
    return -1;
}

static int
move_legacy_finalizers_vec(gc_objvec *unreachable, gc_objvec *finalizers)
{
    for (Py_ssize_t i = 0; i < unreachable->count; i++) {
        PyObject *op = unreachable->items[i];
        if (has_legacy_finalizer(op)) {
            op->ob_gc_bits &= (uint8_t)~_PyGC_BITS_COLLECTING;
            if (!gc_objvec_push(finalizers, op)) {
                return -1;
            }
        }
    }
    struct gc_reachable_ctx fctx = { .reachable = finalizers, .oom = false };
    for (Py_ssize_t i = 0; i < finalizers->count; i++) {
        PyObject *op = finalizers->items[i];
        (void)Py_TYPE(op)->tp_traverse(op, visit_move_vec, &fctx);
        if (fctx.oom) {
            return -1;
        }
    }
    // Compact unreachable to keep only objects still marked COLLECTING.
    Py_ssize_t write = 0;
    for (Py_ssize_t i = 0; i < unreachable->count; i++) {
        PyObject *op = unreachable->items[i];
        if (op->ob_gc_bits & _PyGC_BITS_COLLECTING) {
            unreachable->items[write++] = op;
        }
    }
    unreachable->count = write;
    return 0;
}

static int
handle_weakref_callbacks_vec(PyThreadState *tstate, gc_objvec *unreachable,
                             uint8_t next_gen_bits,
                             bool *needs_resurrection_check)
{
    gc_objvec wrcb_to_call;
    gc_objvec_init(&wrcb_to_call);
    int num_freed = 0;

    for (Py_ssize_t i = 0; i < unreachable->count; i++) {
        PyObject *op = unreachable->items[i];
        if (!_PyType_SUPPORTS_WEAKREFS(Py_TYPE(op))) {
            continue;
        }
#ifdef _Py_OUT_OF_LINE_MANAGED_WEAKREF
        PyWeakReference *wr = _PyWeakref_GetHead(op);
#else
        PyWeakReference **wrlist = _PyObject_GET_WEAKREFS_LISTPTR_FROM_OFFSET(op);
        PyWeakReference *wr = *wrlist;
#endif
        PyWeakReference *next_wr;
        for (; wr != NULL; wr = next_wr) {
            next_wr = wr->wr_next;
            if (wr->wr_callback == NULL) {
                continue;
            }
            _PyObject_ASSERT((PyObject *)wr, wr->wr_object == op);
            _PyWeakref_ClearRef(wr);
            _PyObject_ASSERT((PyObject *)wr, wr->wr_object == Py_None);

            if (_PyObject_IsInTrashcan((PyObject *)wr) ||
                Py_REFCNT((PyObject *)wr) == 0 ||
                (((PyObject *)wr)->ob_gc_bits & _PyGC_BITS_COLLECTING))
            {
                continue;
            }
            if (gc_objvec_push(&wrcb_to_call, (PyObject *)wr)) {
                Py_INCREF(wr);
            }
            else {
                // OOM fallback: queue directly without tracking num_freed.
                *needs_resurrection_check = true;
                _PyFinalizerQueue_PushCollectedCallback(
                    tstate, Py_NewRef((PyObject *)wr),
                    Py_NewRef(wr->wr_callback));
            }
        }
    }

    if (wrcb_to_call.count > 0) {
        *needs_resurrection_check = true;
        for (Py_ssize_t i = 0; i < wrcb_to_call.count; i++) {
            PyObject *op = wrcb_to_call.items[i];
            _PyObject_ASSERT(op, PyWeakref_Check(op));
            PyWeakReference *wr = (PyWeakReference *)op;
            _PyObject_ASSERT(op, wr->wr_callback != NULL);
            _PyFinalizerQueue_PushCollectedCallback(
                tstate, Py_NewRef(op), Py_NewRef(wr->wr_callback));
        }
        _PyFinalizerQueue_Drain(tstate);

        for (Py_ssize_t i = 0; i < wrcb_to_call.count; i++) {
            PyObject *op = wrcb_to_call.items[i];
            if (Py_REFCNT(op) == 1) {
                num_freed++;
            }
            else if (_PyObject_GC_IS_TRACKED(op) &&
                     gc_get_gen(op) < (next_gen_bits >> _PyGC_BITS_GEN_SHIFT))
            {
                gc_set_gen_bits(op, next_gen_bits);
            }
            Py_DECREF(op);
        }
        if (num_freed > 0) {
            _PyFinalizerQueue_Drain(tstate);
        }
    }

    gc_objvec_fini(&wrcb_to_call);
    return num_freed;
}

static void
clear_weakrefs_vec(gc_objvec *unreachable)
{
    for (Py_ssize_t i = 0; i < unreachable->count; i++) {
        PyObject *op = unreachable->items[i];
        if (PyWeakref_Check(op)) {
            _PyWeakref_ClearRef((PyWeakReference *)op);
        }
        if (!_PyType_SUPPORTS_WEAKREFS(Py_TYPE(op))) {
            continue;
        }
#ifdef _Py_OUT_OF_LINE_MANAGED_WEAKREF
        if (Py_TYPE(op)->tp_flags & Py_TPFLAGS_MANAGED_WEAKREF) {
            if (Py_UNLIKELY(op->ob_flags & _Py_OBJ_HAS_WEAKREFS)) {
                _PyWeakref_ClearWeakRefsNoCallbacks(op);
            }
            continue;
        }
#endif
        PyWeakReference **wrlist = _PyObject_GET_WEAKREFS_LISTPTR_FROM_OFFSET(op);
        for (PyWeakReference *wr = *wrlist; wr != NULL; wr = *wrlist) {
            _PyObject_ASSERT((PyObject *)wr, wr->wr_object == op);
            _PyWeakref_ClearRef(wr);
            _PyObject_ASSERT((PyObject *)wr, wr->wr_object == Py_None);
        }
    }
}

static void
finalize_garbage_vec(PyThreadState *tstate, gc_objvec *collectable,
                     bool *needs_resurrection_check)
{
    for (Py_ssize_t i = 0; i < collectable->count; i++) {
        PyObject *op = collectable->items[i];
        if (!_PyGC_FINALIZED(op) && Py_TYPE(op)->tp_finalize != NULL) {
            if (_PyGen_FinalizerIsNoop(op)) {
                _PyGC_SET_FINALIZED(op);
                continue;
            }
            *needs_resurrection_check = true;
            _PyFinalizerQueue_PushFinalize(tstate, op);
        }
    }
    _PyFinalizerQueue_Drain(tstate);
    assert(!_PyErr_Occurred(tstate));
}

static void
drop_dead_held_vec(PyThreadState *tstate, gc_objvec *vec, bool check_tracked)
{
    bool dropped;
    do {
        dropped = false;
        Py_ssize_t write = 0;
        for (Py_ssize_t i = 0; i < vec->count; i++) {
            PyObject *op = vec->items[i];
            if (Py_REFCNT(op) == 1 ||
                (check_tracked && (!_PyObject_GC_IS_TRACKED(op) || _Py_IsImmortal(op))))
            {
                op->ob_gc_bits &= (uint8_t)~_PyGC_BITS_COLLECTING;
                Py_DECREF(op);
                dropped = true;
            }
            else {
                vec->items[write++] = op;
            }
        }
        vec->count = write;
        if (dropped) {
            _PyFinalizerQueue_Drain(tstate);
        }
    } while (dropped);
}

static void
delete_garbage_vec(PyThreadState *tstate, GCState *gcstate,
                   gc_objvec *collectable, uint8_t next_gen_bits)
{
    assert(!_PyErr_Occurred(tstate));

    for (Py_ssize_t i = 0; i < collectable->count; i++) {
        PyObject *op = collectable->items[i];
        op->ob_gc_bits &= (uint8_t)~_PyGC_BITS_COLLECTING;
        _PyObject_ASSERT_WITH_MSG(op, Py_REFCNT(op) > 0, "refcount is too small");

        if (gcstate->debug & _PyGC_DEBUG_SAVEALL) {
            assert(gcstate->garbage != NULL);
            if (PyList_AppendValue(gcstate->garbage, PyValue_FromObjectBorrow(op)) < 0) {
                _PyErr_Clear(tstate);
            }
            if (_PyObject_GC_IS_TRACKED(op)) {
                gc_set_gen_bits(op, next_gen_bits);
            }
        }
        else {
            inquiry clear = Py_TYPE(op)->tp_clear;
            if (clear != NULL) {
                (void)clear(op);
                if (_PyErr_Occurred(tstate)) {
                    PyErr_FormatUnraisable("Exception ignored in tp_clear of %s",
                                           Py_TYPE(op)->tp_name);
                }
            }
            if (Py_REFCNT(op) > 1 && _PyObject_GC_IS_TRACKED(op)) {
                gc_set_gen_bits(op, next_gen_bits);
            }
        }
        Py_DECREF(op);
    }
    collectable->count = 0;
}

static void
handle_legacy_finalizers_vec(PyThreadState *tstate, GCState *gcstate,
                             gc_objvec *finalizers, uint8_t next_gen_bits)
{
    assert(!_PyErr_Occurred(tstate));
    assert(gcstate->garbage != NULL);

    for (Py_ssize_t i = 0; i < finalizers->count; i++) {
        PyObject *op = finalizers->items[i];
        if ((gcstate->debug & _PyGC_DEBUG_SAVEALL) || has_legacy_finalizer(op)) {
            if (PyList_AppendValue(gcstate->garbage, PyValue_FromObjectBorrow(op)) < 0) {
                _PyErr_Clear(tstate);
            }
        }
        if (_PyObject_GC_IS_TRACKED(op)) {
            gc_set_gen_bits(op, next_gen_bits);
        }
        Py_DECREF(op);
    }
    finalizers->count = 0;
}

/* Heap-walk visitors for collection, stats, freeze/unfreeze, get_objects, etc. */

/* Inline loop over all used blocks in a mimalloc page (no indirect call per block). */
#define GC_FOR_EACH_USED_BLOCK(PSTART, CAPACITY, BSIZE, FREE_MAP, BLOCK_VAR, BODY) \
    do { \
        if ((FREE_MAP) == NULL) { \
            uint8_t *BLOCK_VAR = (PSTART); \
            for (size_t _gc_i = 0; _gc_i < (CAPACITY); _gc_i++, BLOCK_VAR += (BSIZE)) { \
                BODY \
            } \
        } \
        else { \
            size_t _gc_bmap = ((CAPACITY) + MI_INTPTR_BITS - 1) / MI_INTPTR_BITS; \
            uint8_t *_gc_base = (PSTART); \
            for (size_t _gc_w = 0; _gc_w < _gc_bmap; _gc_w++) { \
                uintptr_t _gc_m = ~(FREE_MAP)[_gc_w]; \
                if (_gc_m == ~(uintptr_t)0) { \
                    uint8_t *BLOCK_VAR = _gc_base; \
                    for (size_t _gc_j = 0; _gc_j < MI_INTPTR_BITS; _gc_j++, BLOCK_VAR += (BSIZE)) { \
                        BODY \
                    } \
                } \
                else { \
                    while (_gc_m != 0) { \
                        unsigned _gc_bit = (unsigned)__builtin_ctzll(_gc_m); \
                        _gc_m &= _gc_m - 1; \
                        uint8_t *BLOCK_VAR = _gc_base + (size_t)_gc_bit * (BSIZE); \
                        BODY \
                    } \
                } \
                _gc_base += (BSIZE) * MI_INTPTR_BITS; \
            } \
        } \
    } while (0)

struct gc_gather_args {
    Py_ssize_t offset;
    gc_objvec *candidates;
    gc_refs_table *rt;
    int generation;
    bool oom;
    Py_ssize_t total_tracked;
};

static inline bool
gather_push_candidate(struct gc_gather_args *a, PyObject *op)
{
    _PyObject_ASSERT(op, !_Py_IsImmortal(op));
    _PyObject_ASSERT(op, (op->ob_gc_bits & (_PyGC_BITS_COLLECTING | _PyGC_BITS_HAS_EDGE | _PyGC_BITS_HAS_GC_REF)) == 0);
    _PyObject_ASSERT(op, op->ob_gc_refs == 0);
    Py_ssize_t rc = Py_REFCNT(op);
    _PyObject_ASSERT(op, rc > 0);
    if (Py_UNLIKELY(!gc_objvec_push(a->candidates, op))) {
        a->oom = true;
        return false;
    }
    op->ob_gc_bits |= _PyGC_BITS_COLLECTING;
    if (Py_UNLIKELY(!gc_refs_set_initial(a->rt, op, rc))) {
        op->ob_gc_bits &= (uint8_t)~_PyGC_BITS_COLLECTING;
        a->oom = true;
        return false;
    }
    return true;
}

static inline bool
gather_gen0_block(struct gc_gather_args *a, uint8_t *block, bool *found_gen0)
{
    PyObject *op = (PyObject *)(block + a->offset);
    if ((op->ob_flags & _Py_OBJ_HAVE_GC) &&
        (op->ob_gc_bits & (_PyGC_BITS_TRACKED | _PyGC_BITS_GEN_MASK)) == _PyGC_BITS_TRACKED)
    {
        if (Py_UNLIKELY(_Py_IsImmortal(op))) {
            assert(!_Py_IsStaticImmortal(op));
            op->ob_gc_bits &= _PyGC_BITS_FINALIZED;
            return true;
        }
        *found_gen0 = true;
        return gather_push_candidate(a, op);
    }
    return true;
}

static inline bool
gc_card_run_block_range(const uint8_t *page_base, const uint8_t *first_op,
                        unsigned c_start, unsigned c_end,
                        size_t bsize, size_t capacity,
                        size_t *out_start, size_t *out_end)
{
    const size_t card_size = MI_SMALL_PAGE_SIZE / 64;
    const uint8_t *lo = page_base + (size_t)c_start * card_size;
    const uint8_t *hi = page_base + (size_t)c_end * card_size;
    if (hi <= first_op) {
        return false;
    }
    size_t i_start, i_end;
    if ((bsize & (bsize - 1)) == 0) {
        unsigned shift = (unsigned)__builtin_ctzll((unsigned long long)bsize);
        size_t bmask = bsize - 1;
        i_start = (lo <= first_op) ? 0
                  : (((size_t)(lo - first_op) + bmask) >> shift);
        i_end = ((size_t)(hi - first_op) + bmask) >> shift;
    }
    else {
        i_start = (lo <= first_op) ? 0
                  : ((size_t)(lo - first_op) + bsize - 1) / bsize;
        i_end = ((size_t)(hi - first_op) + bsize - 1) / bsize;
    }
    if (i_end > capacity) {
        i_end = capacity;
    }
    *out_start = i_start;
    *out_end = i_end;
    return i_start < i_end;
}

#ifdef Py_DEBUG
static inline bool
gc_card_block_range(const uint8_t *page_base, const uint8_t *first_op,
                    unsigned card_idx, size_t bsize, size_t capacity,
                    size_t *out_start, size_t *out_end)
{
    return gc_card_run_block_range(page_base, first_op, card_idx, card_idx + 1u,
                                   bsize, capacity, out_start, out_end);
}
#endif

static inline bool
gather_scan_dirty_cards_gen0(struct gc_gather_args *a,
                             const uint8_t *page_base, const uint8_t *first_op,
                             uint8_t *pstart, size_t capacity, size_t bsize,
                             const uintptr_t *free_map, uint64_t cards,
                             bool *found_gen0)
{
    while (cards != 0) {
        unsigned c_start = (unsigned)__builtin_ctzll(cards);
        uint64_t shifted = cards >> c_start;
        unsigned run_len = (shifted == UINT64_MAX)
            ? (64u - c_start)
            : (unsigned)__builtin_ctzll(~shifted);
        unsigned c_end = c_start + run_len;
        if (c_end >= 64u) {
            cards = 0;
        }
        else {
            cards &= ~(((uint64_t)1u << c_end) - ((uint64_t)1u << c_start));
        }

        size_t i_start, i_end;
        if (!gc_card_run_block_range(page_base, first_op, c_start, c_end,
                                     bsize, capacity, &i_start, &i_end))
        {
            continue;
        }
        if (free_map == NULL) {
            uint8_t *blk = pstart + i_start * bsize;
            for (size_t i = i_start; i < i_end; i++, blk += bsize) {
                if (!gather_gen0_block(a, blk, found_gen0)) {
                    return false;
                }
            }
        }
        else {
            size_t w_start = i_start / MI_INTPTR_BITS;
            size_t w_end = (i_end - 1) / MI_INTPTR_BITS;
            for (size_t w = w_start; w <= w_end; w++) {
                uintptr_t mask = ~(uintptr_t)0;
                if (w == w_start) {
                    unsigned lo_bit = (unsigned)(i_start % MI_INTPTR_BITS);
                    mask &= (~(uintptr_t)0) << lo_bit;
                }
                if (w == w_end) {
                    unsigned hi_bit = (unsigned)(i_end % MI_INTPTR_BITS);
                    if (hi_bit != 0) {
                        mask &= ((uintptr_t)1u << hi_bit) - 1u;
                    }
                }
                uintptr_t used = (~free_map[w]) & mask;
                if (used == 0) {
                    continue;
                }
                uint8_t *wbase = pstart + (w * MI_INTPTR_BITS) * bsize;
                while (used != 0) {
                    unsigned bit = (unsigned)__builtin_ctzll(used);
                    used &= used - 1;
                    if (!gather_gen0_block(a, wbase + (size_t)bit * bsize, found_gen0)) {
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

static bool
gather_page_visitor(mi_page_t *page, uint8_t *pstart, size_t capacity,
                    size_t bsize, const uintptr_t *free_map, void *arg)
{
    struct gc_gather_args *a = (struct gc_gather_args *)arg;
    Py_ssize_t offset = a->offset;

    if (a->generation == 0) {
        uint64_t cards = page->py_gen0_cards;
        bool found_gen0 = false;

        if (page->slice_count == 1) {
            const uint8_t *page_base =
                (const uint8_t *)((uintptr_t)pstart & ~(uintptr_t)(MI_SMALL_PAGE_SIZE - 1));
            const uint8_t *first_op = pstart + offset;

#ifdef Py_DEBUG
            // Assert every skipped 1 KiB card contains zero live tracked gen0 objects.
            uint64_t skipped = ~cards;
            while (skipped != 0) {
                unsigned c = (unsigned)__builtin_ctzll(skipped);
                skipped &= skipped - 1;
                size_t i_start, i_end;
                if (!gc_card_block_range(page_base, first_op, c, bsize, capacity,
                                         &i_start, &i_end)) {
                    continue;
                }
                for (size_t i = i_start; i < i_end; i++) {
                    if (free_map != NULL &&
                        (free_map[i / MI_INTPTR_BITS] & ((uintptr_t)1u << (i % MI_INTPTR_BITS))) != 0)
                    {
                        continue;
                    }
                    PyObject *op = (PyObject *)(pstart + i * bsize + offset);
                    if ((op->ob_flags & _Py_OBJ_HAVE_GC) &&
                        (op->ob_gc_bits & (_PyGC_BITS_TRACKED | _PyGC_BITS_GEN_MASK)) == _PyGC_BITS_TRACKED &&
                        !_Py_IsImmortal(op))
                    {
                        _PyObject_ASSERT_WITH_MSG(
                            op, 0,
                            "gen0 GC object found on card with py_gen0_cards bit == 0");
                    }
                }
            }
#endif
            if (cards == 0) {
                return true;
            }
            if (cards == UINT64_MAX) {
                GC_FOR_EACH_USED_BLOCK(pstart, capacity, bsize, free_map, blk, {
                    if (!gather_gen0_block(a, blk, &found_gen0)) {
                        return false;
                    }
                });
            }
            else if (!gather_scan_dirty_cards_gen0(a, page_base, first_op,
                                                   pstart, capacity, bsize,
                                                   free_map, cards, &found_gen0))
            {
                return false;
            }
        }
        else {
            // Medium / large / huge page: few blocks, scan all used.
            if (cards == 0) {
#ifdef Py_DEBUG
                GC_FOR_EACH_USED_BLOCK(pstart, capacity, bsize, free_map, blk, {
                    PyObject *op = (PyObject *)(blk + offset);
                    if ((op->ob_flags & _Py_OBJ_HAVE_GC) &&
                        (op->ob_gc_bits & (_PyGC_BITS_TRACKED | _PyGC_BITS_GEN_MASK)) == _PyGC_BITS_TRACKED &&
                        !_Py_IsImmortal(op))
                    {
                        _PyObject_ASSERT_WITH_MSG(
                            op, 0,
                            "gen0 GC object found on large page with py_gen0_cards == 0");
                    }
                });
#endif
                return true;
            }
            GC_FOR_EACH_USED_BLOCK(pstart, capacity, bsize, free_map, blk, {
                if (!gather_gen0_block(a, blk, &found_gen0)) {
                    return false;
                }
            });
        }

        page->py_gen0_cards = 0;
        if (found_gen0) {
            page->py_has_gen1 = 1;
        }
        return true;
    }

    // generation == 1 or generation == 2
    uint64_t orig_cards = page->py_gen0_cards;
    uint8_t orig_gen1 = page->py_has_gen1;
    bool matches = (a->generation >= 2 || orig_cards != 0 || orig_gen1 != 0);
    int max_gen = a->generation;

    // Gen-1 fast path: page has only gen0 dirty cards and zero gen1 objects.
    if (a->generation == 1 && orig_gen1 == 0 && page->slice_count == 1 &&
        orig_cards != UINT64_MAX)
    {
        const uint8_t *page_base =
            (const uint8_t *)((uintptr_t)pstart & ~(uintptr_t)(MI_SMALL_PAGE_SIZE - 1));
        const uint8_t *first_op = pstart + offset;
#ifdef Py_DEBUG
        uint64_t skipped = ~orig_cards;
        while (skipped != 0) {
            unsigned c = (unsigned)__builtin_ctzll(skipped);
            skipped &= skipped - 1;
            size_t i_start, i_end;
            if (!gc_card_block_range(page_base, first_op, c, bsize, capacity,
                                     &i_start, &i_end)) {
                continue;
            }
            for (size_t i = i_start; i < i_end; i++) {
                if (free_map != NULL &&
                    (free_map[i / MI_INTPTR_BITS] & ((uintptr_t)1u << (i % MI_INTPTR_BITS))) != 0)
                {
                    continue;
                }
                PyObject *op = (PyObject *)(pstart + i * bsize + offset);
                if ((op->ob_flags & _Py_OBJ_HAVE_GC) &&
                    (op->ob_gc_bits & _PyGC_BITS_TRACKED) &&
                    !_Py_IsImmortal(op))
                {
                    uint8_t gen = (uint8_t)((op->ob_gc_bits & _PyGC_BITS_GEN_MASK) >> _PyGC_BITS_GEN_SHIFT);
                    _PyObject_ASSERT_WITH_MSG(
                        op, gen > 1,
                        "gen0/gen1 GC object found on clean card during gen1 scan");
                }
            }
        }
#endif
        if (orig_cards == 0) {
            return true;
        }
        bool dummy = false;
        if (!gather_scan_dirty_cards_gen0(a, page_base, first_op,
                                          pstart, capacity, bsize,
                                          free_map, orig_cards, &dummy))
        {
            return false;
        }
        page->py_gen0_cards = 0;
        return true;
    }

    GC_FOR_EACH_USED_BLOCK(pstart, capacity, bsize, free_map, blk, {
        PyObject *op = (PyObject *)(blk + offset);
        if (!(op->ob_flags & _Py_OBJ_HAVE_GC)) {
            continue;
        }
        uint8_t bits = op->ob_gc_bits;
        if (!(bits & _PyGC_BITS_TRACKED)) {
            continue;
        }
        if (Py_UNLIKELY(_Py_IsImmortal(op))) {
            assert(!_Py_IsStaticImmortal(op));
            op->ob_gc_bits = (uint8_t)(bits & _PyGC_BITS_FINALIZED);
            continue;
        }
        a->total_tracked++;
        uint8_t gen = (uint8_t)((bits & _PyGC_BITS_GEN_MASK) >> _PyGC_BITS_GEN_SHIFT);
#ifdef Py_DEBUG
        if (gen == 0) {
            if (page->slice_count == 1) {
                _PyObject_ASSERT_WITH_MSG(
                    op, (orig_cards & gc_card_bit(op)) != 0,
                    "gen0 GC object missing py_gen0_cards bit");
            }
            else {
                _PyObject_ASSERT_WITH_MSG(
                    op, orig_cards != 0,
                    "gen0 GC object on large page with py_gen0_cards == 0");
            }
        }
        else if (gen == 1) {
            _PyObject_ASSERT_WITH_MSG(
                op, orig_gen1 != 0,
                "gen1 GC object found on page with py_has_gen1 == 0");
        }
#endif
        if ((int)gen <= max_gen) {
            if (Py_UNLIKELY(!gather_push_candidate(a, op))) {
                return false;
            }
        }
    });

    if (matches) {
        page->py_gen0_cards = 0;
        page->py_has_gen1 = 0;
    }
    return true;
}

static void
gc_restore_page_gens(gc_objvec *vec)
{
    for (Py_ssize_t i = 0; i < vec->count; i++) {
        PyObject *op = vec->items[i];
        uint8_t gen = gc_get_gen(op);
        if (gen == 0) {
            _mi_ptr_page(op)->py_gen0_cards |= gc_card_bit(op);
        }
        else if (gen == 1) {
            _mi_ptr_page(op)->py_has_gen1 = 1;
        }
    }
}

struct gc_count_args {
    Py_ssize_t offset;
    Py_ssize_t counts[NUM_GENERATIONS + 1]; // 0, 1, 2, frozen
};

static bool
count_page_visitor(mi_page_t *page, uint8_t *pstart, size_t capacity,
                   size_t bsize, const uintptr_t *free_map, void *arg)
{
    (void)page;
    struct gc_count_args *a = (struct gc_count_args *)arg;
    Py_ssize_t offset = a->offset;
    GC_FOR_EACH_USED_BLOCK(pstart, capacity, bsize, free_map, blk, {
        PyObject *op = (PyObject *)(blk + offset);
        if ((op->ob_flags & _Py_OBJ_HAVE_GC) && (op->ob_gc_bits & _PyGC_BITS_TRACKED)) {
            a->counts[gc_get_gen(op)]++;
        }
    });
    return true;
}

static void
show_stats_each_generations_interp(PyInterpreterState *interp)
{
    struct gc_count_args a = { 0 };
    mi_py_gc_visit_t visit = {
        .page_visitor = count_page_visitor,
        .arg = &a,
        .gen_mask = 0,
    };
    (void)gc_visit_heaps(interp, &visit, &a.offset);

    char buf[100];
    size_t pos = 0;
    for (int i = 0; i < NUM_GENERATIONS && pos < sizeof(buf); i++) {
        pos += PyOS_snprintf(buf + pos, sizeof(buf) - pos, " %zd", a.counts[i]);
    }
    PySys_FormatStderr(
        "gc: objects in each generation:%s\n"
        "gc: objects in permanent generation: %zd\n",
        buf, a.counts[NUM_GENERATIONS]);
}

Py_ssize_t
_PyGC_GetHeapSize(PyInterpreterState *interp)
{
    struct gc_count_args a = { 0 };
    mi_py_gc_visit_t visit = {
        .page_visitor = count_page_visitor,
        .arg = &a,
        .gen_mask = 0,
    };
    (void)gc_visit_heaps(interp, &visit, &a.offset);
    return a.counts[0] + a.counts[1] + a.counts[2] + a.counts[3];
}

struct gc_collect_objs_args {
    Py_ssize_t offset;
    gc_objvec *vec;
    int target_gen;      // -2 = all including frozen, -1 = all non-frozen, 0..2 = exact gen
    PyObject *exclude;
    bool oom;
};

static bool
collect_objs_page_visitor(mi_page_t *page, uint8_t *pstart, size_t capacity,
                          size_t bsize, const uintptr_t *free_map, void *arg)
{
    (void)page;
    struct gc_collect_objs_args *a = (struct gc_collect_objs_args *)arg;
    Py_ssize_t offset = a->offset;
    GC_FOR_EACH_USED_BLOCK(pstart, capacity, bsize, free_map, blk, {
        PyObject *op = (PyObject *)(blk + offset);
        if (!(op->ob_flags & _Py_OBJ_HAVE_GC) || !(op->ob_gc_bits & _PyGC_BITS_TRACKED)) {
            continue;
        }
        if (op->ob_gc_bits & _PyGC_BITS_COLLECTING) {
            continue;
        }
        if (op == a->exclude) {
            continue;
        }
        int gen = (int)gc_get_gen(op);
        if (a->target_gen == -1) {
            if (gen >= NUM_GENERATIONS) {
                continue;
            }
        }
        else if (a->target_gen >= 0) {
            if (gen != a->target_gen) {
                continue;
            }
        }
        if (!gc_objvec_push(a->vec, op)) {
            a->oom = true;
            return false;
        }
    });
    return true;
}

static bool
freeze_page_visitor(mi_page_t *page, uint8_t *pstart, size_t capacity,
                    size_t bsize, const uintptr_t *free_map, void *arg)
{
    Py_ssize_t offset = *(Py_ssize_t *)arg;
    GC_FOR_EACH_USED_BLOCK(pstart, capacity, bsize, free_map, blk, {
        PyObject *op = (PyObject *)(blk + offset);
        if ((op->ob_flags & _Py_OBJ_HAVE_GC) && (op->ob_gc_bits & _PyGC_BITS_TRACKED)) {
            gc_set_gen_bits(op, _PyGC_GEN_FROZEN);
        }
    });
    page->py_gen0_cards = 0;
    page->py_has_gen1 = 0;
    return true;
}

static bool
unfreeze_page_visitor(mi_page_t *page, uint8_t *pstart, size_t capacity,
                      size_t bsize, const uintptr_t *free_map, void *arg)
{
    (void)page;
    Py_ssize_t offset = *(Py_ssize_t *)arg;
    GC_FOR_EACH_USED_BLOCK(pstart, capacity, bsize, free_map, blk, {
        PyObject *op = (PyObject *)(blk + offset);
        if ((op->ob_flags & _Py_OBJ_HAVE_GC) &&
            (op->ob_gc_bits & _PyGC_BITS_TRACKED) &&
            (op->ob_gc_bits & _PyGC_BITS_GEN_MASK) == _PyGC_GEN_FROZEN)
        {
            gc_set_gen_bits(op, _PyGC_GEN_2);
        }
    });
    return true;
}

struct gc_spill_take_args {
    Py_ssize_t offset;
    PyObject **buf;
    uint8_t *tracked_buf;
    Py_ssize_t capacity;
    Py_ssize_t count;
};

static bool
take_spilled_page_visitor(mi_page_t *page, uint8_t *pstart, size_t capacity,
                          size_t bsize, const uintptr_t *free_map, void *arg)
{
    (void)page;
    struct gc_spill_take_args *a = (struct gc_spill_take_args *)arg;
    Py_ssize_t offset = a->offset;
    GC_FOR_EACH_USED_BLOCK(pstart, capacity, bsize, free_map, blk, {
        PyObject *op = (PyObject *)(blk + offset);
        if ((op->ob_flags & _Py_OBJ_HAVE_GC) &&
            (op->ob_gc_bits & (_PyGC_BITS_TRACKED | _PyGC_BITS_FINALIZER_SPILL)) ==
                _PyGC_BITS_FINALIZER_SPILL)
        {
            uint8_t was_tracked =
                (op->ob_gc_bits & _PyGC_BITS_FINALIZER_SPILL_TRACKED) != 0;
            op->ob_gc_bits &= (uint8_t)~(_PyGC_BITS_FINALIZER_SPILL |
                                         _PyGC_BITS_FINALIZER_SPILL_TRACKED);
            a->buf[a->count] = op;
            a->tracked_buf[a->count] = was_tracked;
            a->count++;
            if (a->count >= a->capacity) {
                return false;
            }
        }
    });
    return true;
}

/* Zero-allocation scan of mimalloc GC heaps to reclaim up to `capacity`
 * dying GC objects marked with _PyGC_BITS_FINALIZER_SPILL under OOM. */
Py_ssize_t
_PyGC_TakeSpilledFinalizers(PyInterpreterState *interp,
                            PyObject **buf, uint8_t *tracked_buf,
                            Py_ssize_t capacity)
{
    if (capacity <= 0) {
        return 0;
    }
    struct gc_spill_take_args a = {
        .offset = 0,
        .buf = buf,
        .tracked_buf = tracked_buf,
        .capacity = capacity,
        .count = 0,
    };
    mi_py_gc_visit_t visit = {
        .page_visitor = take_spilled_page_visitor,
        .arg = &a,
        .gen_mask = 0,
        .clear_empty = false,
        .skip_free_map = false,
        .verify_skipped_pages = false,
    };
    (void)gc_visit_heaps(interp, &visit, &a.offset);
    for (Py_ssize_t i = 0; i < a.count; i++) {
        _PyObject_GC_TRACK(a.buf[i]);
    }
    return a.count;
}

struct gc_spill_visit_args {
    Py_ssize_t offset;
    visitproc visit;
    void *arg;
    int err;
};

static bool
visit_spilled_page_visitor(mi_page_t *page, uint8_t *pstart, size_t capacity,
                           size_t bsize, const uintptr_t *free_map, void *arg)
{
    (void)page;
    struct gc_spill_visit_args *a = (struct gc_spill_visit_args *)arg;
    Py_ssize_t offset = a->offset;
    GC_FOR_EACH_USED_BLOCK(pstart, capacity, bsize, free_map, blk, {
        PyObject *op = (PyObject *)(blk + offset);
        if ((op->ob_flags & _Py_OBJ_HAVE_GC) &&
            (op->ob_gc_bits & (_PyGC_BITS_TRACKED | _PyGC_BITS_FINALIZER_SPILL)) ==
                _PyGC_BITS_FINALIZER_SPILL)
        {
            int err = a->visit(op, a->arg);
            if (err != 0) {
                a->err = err;
                return false;
            }
        }
    });
    return true;
}

int
_PyGC_VisitSpilledFinalizers(PyInterpreterState *interp,
                             visitproc visit, void *arg)
{
    struct gc_spill_visit_args a = {
        .offset = 0,
        .visit = visit,
        .arg = arg,
        .err = 0,
    };
    mi_py_gc_visit_t v = {
        .page_visitor = visit_spilled_page_visitor,
        .arg = &a,
        .gen_mask = 0,
        .clear_empty = false,
        .skip_free_map = false,
        .verify_skipped_pages = false,
    };
    (void)gc_visit_heaps(interp, &v, &a.offset);
    return a.err;
}

#else  // !_Py_NO_GC_HEAD

#define GC_NEXT _PyGCHead_NEXT
#define GC_PREV _PyGCHead_PREV

// update_refs() set this bit for all objects in current generation.
// subtract_refs() and move_unreachable() uses this to distinguish
// visited object is in GCing or not.
//
// move_unreachable() removes this flag from reachable objects.
// Only unreachable objects have this flag.
//
// No objects in interpreter have this flag after GC ends.
#define PREV_MASK_COLLECTING   _PyGC_PREV_MASK_COLLECTING

// Lowest bit of _gc_next is used for UNREACHABLE flag.
//
// This flag represents the object is in unreachable list in move_unreachable()
//
// Although this flag is used only in move_unreachable(), move_unreachable()
// doesn't clear this flag to skip unnecessary iteration.
// move_legacy_finalizers() removes this flag instead.
// Between them, unreachable list is not normal list and we can not use
// most gc_list_* functions for it.
#define NEXT_MASK_UNREACHABLE  (1)

#define AS_GC(op) _Py_AS_GC(op)
#define FROM_GC(gc) _Py_FROM_GC(gc)

// Automatically choose the generation that needs collecting.
static inline int
gc_is_collecting(PyGC_Head *g)
{
    return (g->_gc_prev & PREV_MASK_COLLECTING) != 0;
}

static inline void
gc_clear_collecting(PyGC_Head *g)
{
    g->_gc_prev &= ~PREV_MASK_COLLECTING;
}

static inline Py_ssize_t
gc_get_refs(PyGC_Head *g)
{
    return (Py_ssize_t)(g->_gc_prev >> _PyGC_PREV_SHIFT);
}

static inline void
gc_set_refs(PyGC_Head *g, Py_ssize_t refs)
{
    g->_gc_prev = (g->_gc_prev & ~_PyGC_PREV_MASK)
        | ((uintptr_t)(refs) << _PyGC_PREV_SHIFT);
}

static inline void
gc_reset_refs(PyGC_Head *g, Py_ssize_t refs)
{
    g->_gc_prev = (g->_gc_prev & _PyGC_PREV_MASK_FINALIZED)
        | PREV_MASK_COLLECTING
        | ((uintptr_t)(refs) << _PyGC_PREV_SHIFT);
}

static inline void
gc_decref(PyGC_Head *g)
{
    _PyObject_ASSERT_WITH_MSG(FROM_GC(g),
                              gc_get_refs(g) > 0,
                              "refcount is too small");
    g->_gc_prev -= 1 << _PyGC_PREV_SHIFT;
}


#define GEN_HEAD(gcstate, n) (&(gcstate)->generations[n].head)


void
_PyGC_InitState(GCState *gcstate)
{
#define INIT_HEAD(GEN) \
    do { \
        GEN.head._gc_next = (uintptr_t)&GEN.head; \
        GEN.head._gc_prev = (uintptr_t)&GEN.head; \
    } while (0)

    for (int i = 0; i < NUM_GENERATIONS; i++) {
        assert(gcstate->generations[i].count == 0);
        INIT_HEAD(gcstate->generations[i]);
    };
    gcstate->generation0 = GEN_HEAD(gcstate, 0);
    INIT_HEAD(gcstate->permanent_generation);

#undef INIT_HEAD
}


PyStatus
_PyGC_Init(PyInterpreterState *interp)
{
    GCState *gcstate = &interp->gc;

    gcstate->generation_stats = PyMem_RawCalloc(1, sizeof(struct gc_stats));
    if (gcstate->generation_stats == NULL) {
        return _PyStatus_NO_MEMORY();
    }

    gcstate->garbage = PyList_New(0);
    if (gcstate->garbage == NULL) {
        return _PyStatus_NO_MEMORY();
    }

    PyStatus status = _PyGC_TraceInit(interp);
    if (_PyStatus_EXCEPTION(status)) {
        return status;
    }

    gcstate->callbacks = PyList_New(0);
    if (gcstate->callbacks == NULL) {
        return _PyStatus_NO_MEMORY();
    }

    return _PyStatus_OK();
}


/*
_gc_prev values
---------------

Between collections, _gc_prev is used for doubly linked list.

Lowest two bits of _gc_prev are used for flags.
PREV_MASK_COLLECTING is used only while collecting and cleared before GC ends
or _PyObject_GC_UNTRACK() is called.

During a collection, _gc_prev is temporary used for gc_refs, and the gc list
is singly linked until _gc_prev is restored.

gc_refs
    At the start of a collection, update_refs() copies the true refcount
    to gc_refs, for each object in the generation being collected.
    subtract_refs() then adjusts gc_refs so that it equals the number of
    times an object is referenced directly from outside the generation
    being collected.

PREV_MASK_COLLECTING
    Objects in generation being collected are marked PREV_MASK_COLLECTING in
    update_refs().


_gc_next values
---------------

_gc_next takes these values:

0
    The object is not tracked

!= 0
    Pointer to the next object in the GC list.
    Additionally, lowest bit is used temporary for
    NEXT_MASK_UNREACHABLE flag described below.

NEXT_MASK_UNREACHABLE
    move_unreachable() then moves objects not reachable (whether directly or
    indirectly) from outside the generation into an "unreachable" set and
    set this flag.

    Objects that are found to be reachable have gc_refs set to 1.
    When this flag is set for the reachable object, the object must be in
    "unreachable" set.
    The flag is unset and the object is moved back to "reachable" set.

    move_legacy_finalizers() will remove this flag from "unreachable" set.
*/

/*** list functions ***/

static inline void
gc_list_init(PyGC_Head *list)
{
    // List header must not have flags.
    // We can assign pointer by simple cast.
    list->_gc_prev = (uintptr_t)list;
    list->_gc_next = (uintptr_t)list;
}

static inline int
gc_list_is_empty(PyGC_Head *list)
{
    return (list->_gc_next == (uintptr_t)list);
}

/* Append `node` to `list`. */
static inline void
gc_list_append(PyGC_Head *node, PyGC_Head *list)
{
    PyGC_Head *last = (PyGC_Head *)list->_gc_prev;

    // last <-> node
    _PyGCHead_SET_PREV(node, last);
    _PyGCHead_SET_NEXT(last, node);

    // node <-> list
    _PyGCHead_SET_NEXT(node, list);
    list->_gc_prev = (uintptr_t)node;
}

/* Remove `node` from the gc list it's currently in. */
static inline void
gc_list_remove(PyGC_Head *node)
{
    PyGC_Head *prev = GC_PREV(node);
    PyGC_Head *next = GC_NEXT(node);

    _PyGCHead_SET_NEXT(prev, next);
    _PyGCHead_SET_PREV(next, prev);

    node->_gc_next = 0; /* object is not currently tracked */
}

/* Move `node` from the gc list it's currently in (which is not explicitly
 * named here) to the end of `list`.  This is semantically the same as
 * gc_list_remove(node) followed by gc_list_append(node, list).
 */
static void
gc_list_move(PyGC_Head *node, PyGC_Head *list)
{
    /* Unlink from current list. */
    PyGC_Head *from_prev = GC_PREV(node);
    PyGC_Head *from_next = GC_NEXT(node);
    _PyGCHead_SET_NEXT(from_prev, from_next);
    _PyGCHead_SET_PREV(from_next, from_prev);

    /* Relink at end of new list. */
    // list must not have flags.  So we can skip macros.
    PyGC_Head *to_prev = (PyGC_Head*)list->_gc_prev;
    _PyGCHead_SET_PREV(node, to_prev);
    _PyGCHead_SET_NEXT(to_prev, node);
    list->_gc_prev = (uintptr_t)node;
    _PyGCHead_SET_NEXT(node, list);
}

/* append list `from` onto list `to`; `from` becomes an empty list */
static void
gc_list_merge(PyGC_Head *from, PyGC_Head *to)
{
    assert(from != to);
    if (!gc_list_is_empty(from)) {
        PyGC_Head *to_tail = GC_PREV(to);
        PyGC_Head *from_head = GC_NEXT(from);
        PyGC_Head *from_tail = GC_PREV(from);
        assert(from_head != from);
        assert(from_tail != from);

        _PyGCHead_SET_NEXT(to_tail, from_head);
        _PyGCHead_SET_PREV(from_head, to_tail);

        _PyGCHead_SET_NEXT(from_tail, to);
        _PyGCHead_SET_PREV(to, from_tail);
    }
    gc_list_init(from);
}

static Py_ssize_t
gc_list_size(PyGC_Head *list)
{
    PyGC_Head *gc;
    Py_ssize_t n = 0;
    for (gc = GC_NEXT(list); gc != list; gc = GC_NEXT(gc)) {
        n++;
    }
    return n;
}

/* Walk the list and mark all objects as non-collecting */
static inline void
gc_list_clear_collecting(PyGC_Head *collectable)
{
    PyGC_Head *gc;
    for (gc = GC_NEXT(collectable); gc != collectable; gc = GC_NEXT(gc)) {
        gc_clear_collecting(gc);
    }
}

/* Append objects in a GC list to a Python list.
 * Return 0 if all OK, < 0 if error (out of memory for list)
 */
static int
append_objects(PyObject *py_list, PyGC_Head *gc_list)
{
    PyGC_Head *gc;
    for (gc = GC_NEXT(gc_list); gc != gc_list; gc = GC_NEXT(gc)) {
        PyObject *op = FROM_GC(gc);
        if (op != py_list) {
            if (PyList_AppendValue(py_list, PyValue_FromObjectBorrow(op))) {
                return -1; /* exception */
            }
        }
    }
    return 0;
}

// Constants for validate_list's flags argument.
enum flagstates {collecting_clear_unreachable_clear,
                 collecting_clear_unreachable_set,
                 collecting_set_unreachable_clear,
                 collecting_set_unreachable_set};

#ifdef GC_DEBUG
// validate_list checks list consistency.  And it works as document
// describing when flags are expected to be set / unset.
// `head` must be a doubly-linked gc list, although it's fine (expected!) if
// the prev and next pointers are "polluted" with flags.
// What's checked:
// - The `head` pointers are not polluted.
// - The objects' PREV_MASK_COLLECTING and NEXT_MASK_UNREACHABLE flags are all
//   `set or clear, as specified by the 'flags' argument.
// - The prev and next pointers are mutually consistent.
static void
validate_list(PyGC_Head *head, enum flagstates flags)
{
    assert((head->_gc_prev & PREV_MASK_COLLECTING) == 0);
    assert((head->_gc_next & NEXT_MASK_UNREACHABLE) == 0);
    uintptr_t prev_value = 0, next_value = 0;
    switch (flags) {
        case collecting_clear_unreachable_clear:
            break;
        case collecting_set_unreachable_clear:
            prev_value = PREV_MASK_COLLECTING;
            break;
        case collecting_clear_unreachable_set:
            next_value = NEXT_MASK_UNREACHABLE;
            break;
        case collecting_set_unreachable_set:
            prev_value = PREV_MASK_COLLECTING;
            next_value = NEXT_MASK_UNREACHABLE;
            break;
        default:
            assert(! "bad internal flags argument");
    }
    PyGC_Head *prev = head;
    PyGC_Head *gc = GC_NEXT(head);
    while (gc != head) {
        PyGC_Head *trueprev = GC_PREV(gc);
        PyGC_Head *truenext = (PyGC_Head *)(gc->_gc_next  & ~NEXT_MASK_UNREACHABLE);
        assert(truenext != NULL);
        assert(trueprev == prev);
        assert((gc->_gc_prev & PREV_MASK_COLLECTING) == prev_value);
        assert((gc->_gc_next & NEXT_MASK_UNREACHABLE) == next_value);
        prev = gc;
        gc = truenext;
    }
    assert(prev == GC_PREV(head));
}
#else
#define validate_list(x, y) do{}while(0)
#endif

/*** end of list stuff ***/


/* Set all gc_refs = ob_refcnt.  After this, gc_refs is > 0 and
 * PREV_MASK_COLLECTING bit is set for all objects in containers.
 */
static Py_ssize_t
update_refs(PyGC_Head *containers)
{
    PyGC_Head *next;
    PyGC_Head *gc = GC_NEXT(containers);
    Py_ssize_t candidates = 0;

    while (gc != containers) {
        next = GC_NEXT(gc);
        PyObject *op = FROM_GC(gc);
        if (_Py_IsImmortal(op)) {
            assert(!_Py_IsStaticImmortal(op));
            _PyObject_GC_UNTRACK(op);
            gc = next;
            continue;
        }
        gc_reset_refs(gc, Py_REFCNT(op));
        /* Python's cyclic gc should never see an incoming refcount
         * of 0:  if something decref'ed to 0, it should have been
         * deallocated immediately at that time.
         * Possible cause (if the assert triggers):  a tp_dealloc
         * routine left a gc-aware object tracked during its teardown
         * phase, and did something-- or allowed something to happen --
         * that called back into Python.  gc can trigger then, and may
         * see the still-tracked dying object.  Before this assert
         * was added, such mistakes went on to allow gc to try to
         * delete the object again.  In a debug build, that caused
         * a mysterious segfault, when _Py_ForgetReference tried
         * to remove the object from the doubly-linked list of all
         * objects a second time.  In a release build, an actual
         * double deallocation occurred, which leads to corruption
         * of the allocator's internal bookkeeping pointers.  That's
         * so serious that maybe this should be a release-build
         * check instead of an assert?
         */
        _PyObject_ASSERT(op, gc_get_refs(gc) != 0);
        gc = next;
        candidates++;
    }
    return candidates;
}

/* A traversal callback for subtract_refs. */
int
_PyGC_VisitDecref(PyObject *op, void *parent)
{
    OBJECT_STAT_INC(object_visits);
    _PyObject_ASSERT(_PyObject_CAST(parent), !_PyObject_IsFreed(op));

    if (_PyObject_IS_GC(op)) {
        PyGC_Head *gc = AS_GC(op);
        /* We're only interested in gc_refs for objects in the
         * generation being collected, which can be recognized
         * because only they have positive gc_refs.
         */
        if (gc_is_collecting(gc)) {
            gc_decref(gc);
        }
    }
    return 0;
}

/* Subtract internal references from gc_refs.  After this, gc_refs is >= 0
 * for all objects in containers. The ones with gc_refs > 0 are directly
 * reachable from outside containers, and so can't be collected.
 */
static void
subtract_refs(PyGC_Head *containers)
{
    traverseproc traverse;
    PyGC_Head *gc = GC_NEXT(containers);
    for (; gc != containers; gc = GC_NEXT(gc)) {
        PyObject *op = FROM_GC(gc);
        traverse = Py_TYPE(op)->tp_traverse;
        (void) traverse(op,
                        _PyGC_VisitDecref,
                        op);
    }
}

/* A traversal callback for move_unreachable. */
static int
visit_reachable(PyObject *op, void *arg)
{
    PyGC_Head *reachable = arg;
    OBJECT_STAT_INC(object_visits);
    if (!_PyObject_IS_GC(op)) {
        return 0;
    }

    PyGC_Head *gc = AS_GC(op);
    const Py_ssize_t gc_refs = gc_get_refs(gc);

    // Ignore objects in other generation.
    // This also skips objects "to the left" of the current position in
    // move_unreachable's scan of the 'young' list - they've already been
    // traversed, and no longer have the PREV_MASK_COLLECTING flag.
    if (! gc_is_collecting(gc)) {
        return 0;
    }
    // It would be a logic error elsewhere if the collecting flag were set on
    // an untracked object.
    _PyObject_ASSERT(op, gc->_gc_next != 0);

    if (gc->_gc_next & NEXT_MASK_UNREACHABLE) {
        /* This had gc_refs = 0 when move_unreachable got
         * to it, but turns out it's reachable after all.
         * Move it back to move_unreachable's 'young' list,
         * and move_unreachable will eventually get to it
         * again.
         */
        // Manually unlink gc from unreachable list because the list functions
        // don't work right in the presence of NEXT_MASK_UNREACHABLE flags.
        PyGC_Head *prev = GC_PREV(gc);
        PyGC_Head *next = (PyGC_Head*)(gc->_gc_next & ~NEXT_MASK_UNREACHABLE);
        _PyObject_ASSERT(FROM_GC(prev),
                         prev->_gc_next & NEXT_MASK_UNREACHABLE);
        _PyObject_ASSERT(FROM_GC(next),
                         next->_gc_next & NEXT_MASK_UNREACHABLE);
        prev->_gc_next = gc->_gc_next;  // copy NEXT_MASK_UNREACHABLE
        _PyGCHead_SET_PREV(next, prev);

        gc_list_append(gc, reachable);
        gc_set_refs(gc, 1);
    }
    else if (gc_refs == 0) {
        /* This is in move_unreachable's 'young' list, but
         * the traversal hasn't yet gotten to it.  All
         * we need to do is tell move_unreachable that it's
         * reachable.
         */
        gc_set_refs(gc, 1);
    }
    /* Else there's nothing to do.
     * If gc_refs > 0, it must be in move_unreachable's 'young'
     * list, and move_unreachable will eventually get to it.
     */
    else {
        _PyObject_ASSERT_WITH_MSG(op, gc_refs > 0, "refcount is too small");
    }
    return 0;
}

/* Move the unreachable objects from young to unreachable.  After this,
 * all objects in young don't have PREV_MASK_COLLECTING flag and
 * unreachable have the flag.
 * All objects in young after this are directly or indirectly reachable
 * from outside the original young; and all objects in unreachable are
 * not.
 *
 * This function restores _gc_prev pointer.  young and unreachable are
 * doubly linked list after this function.
 * But _gc_next in unreachable list has NEXT_MASK_UNREACHABLE flag.
 * So we can not gc_list_* functions for unreachable until we remove the flag.
 */
static Py_ssize_t
move_unreachable(PyGC_Head *young, PyGC_Head *unreachable)
{
    Py_ssize_t reachable = 0;
    // previous elem in the young list, used for restore gc_prev.
    PyGC_Head *prev = young;
    PyGC_Head *gc = GC_NEXT(young);

    /* Invariants:  all objects "to the left" of us in young are reachable
     * (directly or indirectly) from outside the young list as it was at entry.
     *
     * All other objects from the original young "to the left" of us are in
     * unreachable now, and have NEXT_MASK_UNREACHABLE.  All objects to the
     * left of us in 'young' now have been scanned, and no objects here
     * or to the right have been scanned yet.
     */

    while (gc != young) {
        if (gc_get_refs(gc)) {
            /* gc is definitely reachable from outside the
             * original 'young'.  Mark it as such, and traverse
             * its pointers to find any other objects that may
             * be directly reachable from it.  Note that the
             * call to tp_traverse may append objects to young,
             * so we have to wait until it returns to determine
             * the next object to visit.
             */
            PyObject *op = FROM_GC(gc);
            traverseproc traverse = Py_TYPE(op)->tp_traverse;
            _PyObject_ASSERT_WITH_MSG(op, gc_get_refs(gc) > 0,
                                      "refcount is too small");
            // NOTE: visit_reachable may change gc->_gc_next when
            // young->_gc_prev == gc.  Don't do gc = GC_NEXT(gc) before!
            (void) traverse(op,
                    visit_reachable,
                    (void *)young);
            // relink gc_prev to prev element.
            _PyGCHead_SET_PREV(gc, prev);
            // gc is not COLLECTING state after here.
            gc_clear_collecting(gc);
            if (PyTuple_CheckExact(op)) {
                // Untracking gc overwrites the gc_refs of the next object.
                PyGC_Head *next = GC_NEXT(gc);
                uintptr_t next_refs = next->_gc_prev;
                _PyTuple_MaybeUntrack(op);
                next->_gc_prev = next_refs;
                if (gc->_gc_next != 0) {
                    prev = gc;
                    reachable++;
                }
            }
            else {
                prev = gc;
                reachable++;
            }
        }
        else {
            /* This *may* be unreachable.  To make progress,
             * assume it is.  gc isn't directly reachable from
             * any object we've already traversed, but may be
             * reachable from an object we haven't gotten to yet.
             * visit_reachable will eventually move gc back into
             * young if that's so, and we'll see it again.
             */
            // Move gc to unreachable.
            // No need to gc->next->prev = prev because it is single linked.
            prev->_gc_next = gc->_gc_next;

            // We can't use gc_list_append() here because we use
            // NEXT_MASK_UNREACHABLE here.
            PyGC_Head *last = GC_PREV(unreachable);
            // NOTE: Since all objects in unreachable set has
            // NEXT_MASK_UNREACHABLE flag, we set it unconditionally.
            // But this may pollute the unreachable list head's 'next' pointer
            // too. That's semantically senseless but expedient here - the
            // damage is repaired when this function ends.
            last->_gc_next = (NEXT_MASK_UNREACHABLE | (uintptr_t)gc);
            _PyGCHead_SET_PREV(gc, last);
            gc->_gc_next = (NEXT_MASK_UNREACHABLE | (uintptr_t)unreachable);
            unreachable->_gc_prev = (uintptr_t)gc;
        }
        gc = (PyGC_Head*)prev->_gc_next;
    }
    // young->_gc_prev must be last element remained in the list.
    young->_gc_prev = (uintptr_t)prev;
    // don't let the pollution of the list head's next pointer leak
    unreachable->_gc_next &= ~NEXT_MASK_UNREACHABLE;
    return reachable;
}

/* Move the objects in unreachable with tp_del slots into `finalizers`.
 *
 * This function also removes NEXT_MASK_UNREACHABLE flag
 * from _gc_next in unreachable.
 */
static void
move_legacy_finalizers(PyGC_Head *unreachable, PyGC_Head *finalizers)
{
    PyGC_Head *gc, *next;
    _PyObject_ASSERT(
        FROM_GC(unreachable),
        (unreachable->_gc_next & NEXT_MASK_UNREACHABLE) == 0);

    /* March over unreachable.  Move objects with finalizers into
     * `finalizers`.
     */
    for (gc = GC_NEXT(unreachable); gc != unreachable; gc = next) {
        PyObject *op = FROM_GC(gc);

        _PyObject_ASSERT(op, gc->_gc_next & NEXT_MASK_UNREACHABLE);
        gc->_gc_next &= ~NEXT_MASK_UNREACHABLE;
        next = (PyGC_Head*)gc->_gc_next;

        if (has_legacy_finalizer(op)) {
            gc_clear_collecting(gc);
            gc_list_move(gc, finalizers);
        }
    }
}

static inline void
clear_unreachable_mask(PyGC_Head *unreachable)
{
    /* Check that the list head does not have the unreachable bit set */
    _PyObject_ASSERT(
        FROM_GC(unreachable),
        ((uintptr_t)unreachable & NEXT_MASK_UNREACHABLE) == 0);
    _PyObject_ASSERT(
        FROM_GC(unreachable),
        (unreachable->_gc_next & NEXT_MASK_UNREACHABLE) == 0);

    PyGC_Head *gc, *next;
    for (gc = GC_NEXT(unreachable); gc != unreachable; gc = next) {
        _PyObject_ASSERT((PyObject*)FROM_GC(gc), gc->_gc_next & NEXT_MASK_UNREACHABLE);
        gc->_gc_next &= ~NEXT_MASK_UNREACHABLE;
        next = (PyGC_Head*)gc->_gc_next;
    }
    validate_list(unreachable, collecting_set_unreachable_clear);
}

/* A traversal callback for move_legacy_finalizer_reachable. */
static int
visit_move(PyObject *op, void *arg)
{
    PyGC_Head *tolist = arg;
    OBJECT_STAT_INC(object_visits);
    if (_PyObject_IS_GC(op)) {
        PyGC_Head *gc = AS_GC(op);
        if (gc_is_collecting(gc)) {
            gc_list_move(gc, tolist);
            gc_clear_collecting(gc);
        }
    }
    return 0;
}

/* Move objects that are reachable from finalizers, from the unreachable set
 * into finalizers set.
 */
static void
move_legacy_finalizer_reachable(PyGC_Head *finalizers)
{
    traverseproc traverse;
    PyGC_Head *gc = GC_NEXT(finalizers);
    for (; gc != finalizers; gc = GC_NEXT(gc)) {
        /* Note that the finalizers list may grow during this. */
        traverse = Py_TYPE(FROM_GC(gc))->tp_traverse;
        (void) traverse(FROM_GC(gc),
                        visit_move,
                        (void *)finalizers);
    }
}

/* Handle weakref callbacks.  Note that it's possible for such weakrefs to be
 * outside the unreachable set -- indeed, those are precisely the weakrefs
 * whose callbacks must be invoked.  See gc_weakref.txt for overview & some
 * details.
 *
 * The clearing of weakrefs is suble and must be done carefully, as there was
 * previous bugs related to this.  First, weakrefs to the unreachable set of
 * objects must be cleared before we start calling `tp_clear`.  If we don't,
 * those weakrefs can reveal unreachable objects to Python-level code and that
 * is not safe.  Many objects are not usable after `tp_clear` has been called
 * and could even cause crashes if accessed (see bpo-38006 and gh-91636 as
 * example bugs).
 *
 * Weakrefs with callbacks always need to be cleared before executing the
 * callback.  That's because sometimes a callback will call the ref object,
 * to check if the reference is actually dead (KeyedRef does this, for
 * example).  We want to indicate that it is dead, even though it is possible
 * a finalizer might resurrect it.  Clearing also prevents the callback from
 * executing more than once.
 *
 * Since Python 2.3, all weakrefs to cyclic garbage have been cleared *before*
 * calling finalizers.  However, since tp_subclasses started being necessary
 * to invalidate caches (e.g. by PyType_Modified), that clearing has created
 * a bug.  If the weakref to the subclass is cleared before a finalizer is
 * called, the cache may not be correctly invalidated.  That can lead to
 * segfaults since the caches can refer to deallocated objects (GH-135552
 * is an example).  Now, we delay the clear of weakrefs without callbacks
 * until *after* finalizers have been executed.  That means weakrefs without
 * callbacks are still usable while finalizers are being executed.
 *
 * The weakrefs that are inside the unreachable set must also be cleared.
 * The reason this is required is not immediately obvious.  If the weakref
 * refers to an object outside of the unreachable set, that object might go
 * away when we start clearing objects.  Normally, the object should also be
 * part of the unreachable set but that's not true in the case of incomplete
 * or missing `tp_traverse` methods.  When that object goes away, the callback
 * for weakref can be executed and that could reveal unreachable objects to
 * Python-level code.  See bpo-38006 as an example bug.
 */
static int
handle_weakref_callbacks(PyGC_Head *unreachable, PyGC_Head *old,
                        bool *needs_resurrection_check)
{
    PyGC_Head *gc;
    PyGC_Head wrcb_to_call;     /* weakrefs with callbacks to call */
    PyGC_Head *next;
    int num_freed = 0;

    gc_list_init(&wrcb_to_call);

    /* Find all weakrefs with callbacks and move into `wrcb_to_call` if the
     * callback needs to be invoked. We make another pass over wrcb_to_call,
     * invoking callbacks, after this pass completes.
     */
    for (gc = GC_NEXT(unreachable); gc != unreachable; gc = next) {
        PyWeakReference **wrlist;

        PyObject *op = FROM_GC(gc);
        next = GC_NEXT(gc);

        if (! _PyType_SUPPORTS_WEAKREFS(Py_TYPE(op))) {
            continue;
        }

        /* It supports weakrefs.  Does it have any?
         *
         * This is never triggered for static types so we can avoid the
         * (slightly) more costly _PyObject_GET_WEAKREFS_LISTPTR().
         */
        wrlist = _PyObject_GET_WEAKREFS_LISTPTR_FROM_OFFSET(op);

        /* `op` may have some weakrefs.  March over the list and move the
         * weakrefs with callbacks that must be called into wrcb_to_call.
         */
        PyWeakReference *next_wr;
        for (PyWeakReference *wr = *wrlist; wr != NULL; wr = next_wr) {
            // Get the next list element to get iterator progress if we omit
            // clearing of the weakref (because _PyWeakref_ClearRef changes
            // next pointer in the wrlist).
            next_wr = wr->wr_next;

            if (wr->wr_callback == NULL) {
                /* no callback */
                continue;
            }

            // Clear the weakref.  See the comments above this function for
            // reasons why we need to clear weakrefs that have callbacks.
            // Note that _PyWeakref_ClearRef clears the weakref but leaves the
            // callback pointer intact.  Obscure: it also changes *wrlist.
            _PyObject_ASSERT((PyObject *)wr, wr->wr_object == op);
            _PyWeakref_ClearRef(wr);
            _PyObject_ASSERT((PyObject *)wr, wr->wr_object == Py_None);

            /* Headache time.  `op` is going away, and is weakly referenced by
             * `wr`, which has a callback.  Should the callback be invoked?  If wr
             * is also trash, no:
             *
             * 1. There's no need to call it.  The object and the weakref are
             *    both going away, so it's legitimate to pretend the weakref is
             *    going away first.  The user has to ensure a weakref outlives its
             *    referent if they want a guarantee that the wr callback will get
             *    invoked.
             *
             * 2. It may be catastrophic to call it.  If the callback is also in
             *    cyclic trash (CT), then although the CT is unreachable from
             *    outside the current generation, CT may be reachable from the
             *    callback.  Then the callback could resurrect insane objects.
             *
             * Since the callback is never needed and may be unsafe in this
             * case, wr is simply left in the unreachable set.  Note that
             * clear_weakrefs() will ensure its callback will not trigger
             * inside delete_garbage().
             *
             * OTOH, if wr isn't part of CT, we should invoke the callback:  the
             * weakref outlived the trash.  Note that since wr isn't CT in this
             * case, its callback can't be CT either -- wr acted as an external
             * root to this generation, and therefore its callback did too.  So
             * nothing in CT is reachable from the callback either, so it's hard
             * to imagine how calling it later could create a problem for us.  wr
             * is moved to wrcb_to_call in this case.
             */
            if (_PyObject_IsInTrashcan((PyObject *)wr) ||
                Py_REFCNT((PyObject *)wr) == 0 ||
                gc_is_collecting(AS_GC((PyObject *)wr)))
            {
                continue;
            }

            /* Create a new reference so that wr can't go away
             * before we can process it again.
             */
            Py_INCREF(wr);

            /* Move wr to wrcb_to_call, for the next pass. */
            PyGC_Head *wrasgc = AS_GC((PyObject *)wr);
            // wrasgc is reachable, but next isn't, so they can't be the same
            _PyObject_ASSERT((PyObject *)wr, wrasgc != next);
            gc_list_move(wrasgc, &wrcb_to_call);
        }
    }

    /* Queue the callbacks we decided to honor and drain the queue
     * (pycore_finalizer_queue.h).  It's safe to invoke them because they
     * can't reference unreachable objects.  Each entry takes the reference
     * we created in the first pass.
     */
    if (!*needs_resurrection_check) {
        *needs_resurrection_check = !gc_list_is_empty(&wrcb_to_call);
    }
    PyThreadState *tstate = _PyThreadState_GET();
    int num_queued = 0;
    for (gc = GC_NEXT(&wrcb_to_call); gc != &wrcb_to_call; gc = next) {
        next = GC_NEXT(gc);
        PyObject *op = FROM_GC(gc);
        _PyObject_ASSERT(op, PyWeakref_Check(op));
        PyWeakReference *wr = (PyWeakReference *)op;
        _PyObject_ASSERT(op, wr->wr_callback != NULL);
        _PyFinalizerQueue_PushCollectedCallback(tstate, op, Py_NewRef(wr->wr_callback));
        num_queued++;
    }
    _PyFinalizerQueue_Drain(tstate);

    /* The weakrefs still in wrcb_to_call outlived their callbacks; the
     * others were freed when their entries dropped the last reference.
     * Example: a reachable weak value dict maps some key to this reachable
     * weakref, and the callback removes this key->weakref mapping from the
     * dict, leaving no other references to the weakref (excepting ours).
     */
    int num_alive = 0;
    while (!gc_list_is_empty(&wrcb_to_call)) {
        gc_list_move(GC_NEXT(&wrcb_to_call), old);
        num_alive++;
    }
    num_freed = num_queued - num_alive;

    return num_freed;
}

/* Clear all weakrefs to unreachable objects.  When this returns, no object in
 * `unreachable` is weakly referenced anymore.  See the comments above
 * handle_weakref_callbacks() for why these weakrefs need to be cleared.
 */
static void
clear_weakrefs(PyGC_Head *unreachable)
{
    PyGC_Head *gc;
    PyGC_Head *next;

    for (gc = GC_NEXT(unreachable); gc != unreachable; gc = next) {
        PyWeakReference **wrlist;

        PyObject *op = FROM_GC(gc);
        next = GC_NEXT(gc);

        if (PyWeakref_Check(op)) {
            /* A weakref inside the unreachable set is always cleared. See
             * the comments above handle_weakref_callbacks() for why these
             * must be cleared.
             */
            _PyWeakref_ClearRef((PyWeakReference *)op);
        }

        if (! _PyType_SUPPORTS_WEAKREFS(Py_TYPE(op))) {
            continue;
        }

        /* It supports weakrefs.  Does it have any?
         *
         * This is never triggered for static types so we can avoid the
         * (slightly) more costly _PyObject_GET_WEAKREFS_LISTPTR().
         */
        wrlist = _PyObject_GET_WEAKREFS_LISTPTR_FROM_OFFSET(op);

        /* `op` may have some weakrefs.  March over the list, clear
         * all the weakrefs.
         */
        for (PyWeakReference *wr = *wrlist; wr != NULL; wr = *wrlist) {
            /* _PyWeakref_ClearRef clears the weakref but leaves
             * the callback pointer intact.  Obscure:  it also
             * changes *wrlist.
             */
            _PyObject_ASSERT((PyObject *)wr, wr->wr_object == op);
            _PyWeakref_ClearRef(wr);
            _PyObject_ASSERT((PyObject *)wr, wr->wr_object == Py_None);
        }
    }
}

/* Handle uncollectable garbage (cycles with tp_del slots, and stuff reachable
 * only from such cycles).
 * If _PyGC_DEBUG_SAVEALL, all objects in finalizers are appended to the module
 * garbage list (a Python list), else only the objects in finalizers with
 * __del__ methods are appended to garbage.  All objects in finalizers are
 * merged into the old list regardless.
 */
static void
handle_legacy_finalizers(PyThreadState *tstate,
                         GCState *gcstate,
                         PyGC_Head *finalizers, PyGC_Head *old)
{
    assert(!_PyErr_Occurred(tstate));
    assert(gcstate->garbage != NULL);

    PyGC_Head *gc = GC_NEXT(finalizers);
    for (; gc != finalizers; gc = GC_NEXT(gc)) {
        PyObject *op = FROM_GC(gc);

        if ((gcstate->debug & _PyGC_DEBUG_SAVEALL) || has_legacy_finalizer(op)) {
            if (PyList_AppendValue(gcstate->garbage, PyValue_FromObjectBorrow(op)) < 0) {
                _PyErr_Clear(tstate);
                break;
            }
        }
    }

    gc_list_merge(finalizers, old);
}

/* Run first-time finalizers (if any) on all the objects in collectable.
 * Note that this may remove some (or even all) of the objects from the
 * list, due to refcounts falling to 0.
 */
static void
finalize_garbage(PyThreadState *tstate, PyGC_Head *collectable,
                 bool *needs_resurrection_check)
{
    PyGC_Head seen;

    /* The finalizers run from the queue (pycore_finalizer_queue.h), which
     * this drains.  While they run, they may cause objects to be reclaimed
     * via refcounts falling to 0, so we move each object to a temporary
     * `seen` list as we queue it.  If objects vanish from the `collectable`
     * and `seen` lists we don't care.  A no-op generator finalizer is only
     * marked done.
     */
    gc_list_init(&seen);

    while (!gc_list_is_empty(collectable)) {
        PyGC_Head *gc = GC_NEXT(collectable);
        PyObject *op = FROM_GC(gc);
        gc_list_move(gc, &seen);
        if (!_PyGC_FINALIZED(op) && Py_TYPE(op)->tp_finalize != NULL) {
            if (_PyGen_FinalizerIsNoop(op)) {
                _PyGC_SET_FINALIZED(op);
                continue;
            }
            *needs_resurrection_check = true;
            _PyFinalizerQueue_PushFinalize(tstate, op);
        }
    }
    _PyFinalizerQueue_Drain(tstate);
    assert(!_PyErr_Occurred(tstate));
    gc_list_merge(&seen, collectable);
}

/* Break reference cycles by clearing the containers involved.  This is
 * tricky business as the lists can be changing and we don't know which
 * objects may be freed.  It is possible I screwed something up here.
 */
static void
delete_garbage(PyThreadState *tstate, GCState *gcstate,
               PyGC_Head *collectable, PyGC_Head *old)
{
    assert(!_PyErr_Occurred(tstate));

    while (!gc_list_is_empty(collectable)) {
        PyGC_Head *gc = GC_NEXT(collectable);
        PyObject *op = FROM_GC(gc);

        _PyObject_ASSERT_WITH_MSG(op, Py_REFCNT(op) > 0,
                                  "refcount is too small");

        if (gcstate->debug & _PyGC_DEBUG_SAVEALL) {
            assert(gcstate->garbage != NULL);
            if (PyList_AppendValue(gcstate->garbage, PyValue_FromObjectBorrow(op)) < 0) {
                _PyErr_Clear(tstate);
            }
        }
        else {
            inquiry clear;
            if ((clear = Py_TYPE(op)->tp_clear) != NULL) {
                Py_INCREF(op);
                (void) clear(op);
                if (_PyErr_Occurred(tstate)) {
                    PyErr_FormatUnraisable("Exception ignored in tp_clear of %s",
                                           Py_TYPE(op)->tp_name);
                }
                Py_DECREF(op);
            }
        }
        if (GC_NEXT(collectable) == gc) {
            /* object is still alive, move it, it may die later */
            gc_clear_collecting(gc);
            gc_list_move(gc, old);
        }
    }
}


// Show stats for objects in each generations
static void
show_stats_each_generations(GCState *gcstate)
{
    char buf[100];
    size_t pos = 0;

    for (int i = 0; i < NUM_GENERATIONS && pos < sizeof(buf); i++) {
        pos += PyOS_snprintf(buf+pos, sizeof(buf)-pos,
                             " %zd",
                             gc_list_size(GEN_HEAD(gcstate, i)));
    }

    PySys_FormatStderr(
        "gc: objects in each generation:%s\n"
        "gc: objects in permanent generation: %zd\n",
        buf, gc_list_size(&gcstate->permanent_generation.head));
}

/* Deduce which objects among "base" are unreachable from outside the list
   and move them to 'unreachable'. The process consist in the following steps:

1. Copy all reference counts to a different field (gc_prev is used to hold
   this copy to save memory).
2. Traverse all objects in "base" and visit all referred objects using
   "tp_traverse" and for every visited object, subtract 1 to the reference
   count (the one that we copied in the previous step). After this step, all
   objects that can be reached directly from outside must have strictly positive
   reference count, while all unreachable objects must have a count of exactly 0.
3. Identify all unreachable objects (the ones with 0 reference count) and move
   them to the "unreachable" list. This step also needs to move back to "base" all
   objects that were initially marked as unreachable but are referred transitively
   by the reachable objects (the ones with strictly positive reference count).

Contracts:

    * The "base" has to be a valid list with no mask set.

    * The "unreachable" list must be uninitialized (this function calls
      gc_list_init over 'unreachable').

IMPORTANT: This function leaves 'unreachable' with the NEXT_MASK_UNREACHABLE
flag set but it does not clear it to skip unnecessary iteration. Before the
flag is cleared (for example, by using 'clear_unreachable_mask' function or
by a call to 'move_legacy_finalizers'), the 'unreachable' list is not a normal
list and we can not use most gc_list_* functions for it. */
static inline Py_ssize_t
deduce_unreachable(PyGC_Head *base, PyGC_Head *unreachable,
                   Py_ssize_t *reachable) {
    validate_list(base, collecting_clear_unreachable_clear);
    /* Using ob_refcnt and gc_refs, calculate which objects in the
     * container set are reachable from outside the set (i.e., have a
     * refcount greater than 0 when all the references within the
     * set are taken into account).
     */
    Py_ssize_t candidates = update_refs(base);  // gc_prev is used for gc_refs
    subtract_refs(base);

    /* Leave everything reachable from outside base in base, and move
     * everything else (in base) to unreachable.
     *
     * NOTE:  This used to move the reachable objects into a reachable
     * set instead.  But most things usually turn out to be reachable,
     * so it's more efficient to move the unreachable things.  It "sounds slick"
     * to move the unreachable objects, until you think about it - the reason it
     * pays isn't actually obvious.
     *
     * Suppose we create objects A, B, C in that order.  They appear in the young
     * generation in the same order.  If B points to A, and C to B, and C is
     * reachable from outside, then the adjusted refcounts will be 0, 0, and 1
     * respectively.
     *
     * When move_unreachable finds A, A is moved to the unreachable list.  The
     * same for B when it's first encountered.  Then C is traversed, B is moved
     * _back_ to the reachable list.  B is eventually traversed, and then A is
     * moved back to the reachable list.
     *
     * So instead of not moving at all, the reachable objects B and A are moved
     * twice each.  Why is this a win?  A straightforward algorithm to move the
     * reachable objects instead would move A, B, and C once each.
     *
     * The key is that this dance leaves the objects in order C, B, A - it's
     * reversed from the original order.  On all _subsequent_ scans, none of
     * them will move.  Since most objects aren't in cycles, this can save an
     * unbounded number of moves across an unbounded number of later collections.
     * It can cost more only the first time the chain is scanned.
     *
     * Drawback:  move_unreachable is also used to find out what's still trash
     * after finalizers may resurrect objects.  In _that_ case most unreachable
     * objects will remain unreachable, so it would be more efficient to move
     * the reachable objects instead.  But this is a one-time cost, probably not
     * worth complicating the code to speed just a little.
     */
    gc_list_init(unreachable);
    // gc_prev is pointer again
    *reachable = move_unreachable(base, unreachable);
    validate_list(base, collecting_clear_unreachable_clear);
    validate_list(unreachable, collecting_set_unreachable_set);
    return candidates;
}

/* Handle objects that may have resurrected after a call to 'finalize_garbage', moving
   them to 'old_generation' and placing the rest on 'still_unreachable'.

   Contracts:
       * After this function 'unreachable' must not be used anymore and 'still_unreachable'
         will contain the objects that did not resurrect.

       * The "still_unreachable" list must be uninitialized (this function calls
         gc_list_init over 'still_unreachable').

IMPORTANT: After a call to this function, the 'still_unreachable' set will have the
PREV_MARK_COLLECTING set, but the objects in this set are going to be removed so
we can skip the expense of clearing the flag to avoid extra iteration. */
static inline void
handle_resurrected_objects(PyGC_Head *unreachable, PyGC_Head* still_unreachable,
                           PyGC_Head *old_generation)
{
    // Remove the PREV_MASK_COLLECTING from unreachable
    // to prepare it for a new call to 'deduce_unreachable'
    gc_list_clear_collecting(unreachable);

    // After the call to deduce_unreachable, the 'still_unreachable' set will
    // have the PREV_MARK_COLLECTING set, but the objects are going to be
    // removed so we can skip the expense of clearing the flag.
    PyGC_Head* resurrected = unreachable;
    Py_ssize_t reachable;
    deduce_unreachable(resurrected, still_unreachable, &reachable);
    clear_unreachable_mask(still_unreachable);

    // Move the resurrected objects to the old generation for future collection.
    gc_list_merge(resurrected, old_generation);
}

#endif  // _Py_NO_GC_HEAD


/* Invoke progress callbacks to notify clients that garbage collection
 * is starting or stopping
 */
static void
invoke_gc_callback(PyThreadState *tstate, const char *phase,
                   int generation, struct gc_generation_stats *stats)
{
    assert(!_PyErr_Occurred(tstate));

    /* we may get called very early */
    GCState *gcstate = &tstate->interp->gc;
    if (gcstate->callbacks == NULL) {
        return;
    }

    /* The local variable cannot be rebound, check it for sanity */
    assert(PyList_CheckExact(gcstate->callbacks));
    PyObject *info = NULL;
    if (PyList_GET_SIZE(gcstate->callbacks) != 0) {
        info = Py_BuildValue("{sisnsnsnsd}",
            "generation", generation,
            "collected", stats->collected,
            "uncollectable", stats->uncollectable,
            "candidates", stats->candidates,
            "duration", stats->duration);
        if (info == NULL) {
            PyErr_FormatUnraisable("Exception ignored on invoking gc callbacks");
            return;
        }
    }

    PyObject *phase_obj = PyUnicode_FromString(phase);
    if (phase_obj == NULL) {
        Py_XDECREF(info);
        PyErr_FormatUnraisable("Exception ignored on invoking gc callbacks");
        return;
    }

    PyObject *stack[] = {phase_obj, info};
    for (Py_ssize_t i=0; i<PyList_GET_SIZE(gcstate->callbacks); i++) {
        PyValue cb_v = PyList_GetValue(gcstate->callbacks, i);
        PyObject *r, *cb = PyValue_IsNull(cb_v) ? NULL : _PyValue_AsObjectAt(cb_v, BOX_SITE_LIST);
        PyValue_XCLOSE(cb_v);
        if (cb == NULL) {
            PyErr_FormatUnraisable("Exception ignored on invoking gc callbacks");
            break;
        }
        r = PyObject_Vectorcall(cb, stack, 2, NULL);
        if (r == NULL) {
            PyErr_FormatUnraisable("Exception ignored while "
                                   "calling GC callback %R", cb);
        }
        else {
            Py_DECREF(r);
        }
        Py_DECREF(cb);
    }
    Py_DECREF(phase_obj);
    Py_XDECREF(info);
    assert(!_PyErr_Occurred(tstate));
}


/* Find the oldest generation (highest numbered) where the count
 * exceeds the threshold.  Objects in the that generation and
 * generations younger than it will be collected. */
static int
gc_select_generation(GCState *gcstate)
{
    for (int i = NUM_GENERATIONS-1; i >= 0; i--) {
        if (gcstate->generations[i].count > gcstate->generations[i].threshold) {
            /* Avoid quadratic performance degradation in number
               of tracked objects (see also issue #4074):

               To limit the cost of garbage collection, there are two strategies;
                 - make each collection faster, e.g. by scanning fewer objects
                 - do less collections
               This heuristic is about the latter strategy.

               In addition to the various configurable thresholds, we only trigger a
               full collection if the ratio

                long_lived_pending / long_lived_total

               is above a given value (hardwired to 25%).

               The reason is that, while "non-full" collections (i.e., collections of
               the young and middle generations) will always examine roughly the same
               number of objects -- determined by the aforementioned thresholds --,
               the cost of a full collection is proportional to the total number of
               long-lived objects, which is virtually unbounded.

               Indeed, it has been remarked that doing a full collection every
               <constant number> of object creations entails a dramatic performance
               degradation in workloads which consist in creating and storing lots of
               long-lived objects (e.g. building a large list of GC-tracked objects would
               show quadratic performance, instead of linear as expected: see issue #4074).

               Using the above ratio, instead, yields amortized linear performance in
               the total number of objects (the effect of which can be summarized
               thusly: "each full garbage collection is more and more costly as the
               number of objects grows, but we do fewer and fewer of them").

               This heuristic was suggested by Martin von Löwis on python-dev in
               June 2008. His original analysis and proposal can be found at:
               http://mail.python.org/pipermail/python-dev/2008-June/080579.html
            */
            if (i == NUM_GENERATIONS - 1
                && gcstate->long_lived_pending < gcstate->long_lived_total / 4)
            {
                continue;
            }
            return i;
        }
    }
    return -1;
}

static struct gc_generation_stats *
gc_get_stats(GCState *gcstate, int gen)
{
    if (gen == 0) {
        struct gc_young_stats_buffer *buffer = &gcstate->generation_stats->young;
        buffer->index = (buffer->index + 1) % GC_YOUNG_STATS_SIZE;
        struct gc_generation_stats *stats = &buffer->items[buffer->index];
        return stats;
    }
    else {
        struct gc_old_stats_buffer *buffer = &gcstate->generation_stats->old[gen - 1];
        buffer->index = (buffer->index + 1) % GC_OLD_STATS_SIZE;
        struct gc_generation_stats *stats = &buffer->items[buffer->index];
        return stats;
    }
}

static struct gc_generation_stats *
gc_get_prev_stats(GCState *gcstate, int gen)
{
    if (gen == 0) {
        struct gc_young_stats_buffer *buffer = &gcstate->generation_stats->young;
        struct gc_generation_stats *stats = &buffer->items[buffer->index];
        return stats;
    }
    else {
        struct gc_old_stats_buffer *buffer = &gcstate->generation_stats->old[gen - 1];
        struct gc_generation_stats *stats = &buffer->items[buffer->index];
        return stats;
    }
}

static void
add_stats(GCState *gcstate, int gen, struct gc_generation_stats *stats)
{
    struct gc_stats *generation_stats = gcstate->generation_stats;
    uint32_t seq = _Py_atomic_load_uint32_relaxed(&generation_stats->update_seq);
    assert((seq & 1) == 0);
    /* Odd seq tells the reader that an update is in progress. */
    _Py_atomic_store_uint32_relaxed(&generation_stats->update_seq, seq + 1);
    _Py_atomic_fence_seq_cst();

    struct gc_generation_stats *prev_stats = gc_get_prev_stats(gcstate, gen);
    struct gc_generation_stats *cur_stats = gc_get_stats(gcstate, gen);

    memcpy(cur_stats, prev_stats, sizeof(struct gc_generation_stats));

    cur_stats->ts_start = stats->ts_start;
    cur_stats->collections += 1;
    cur_stats->collected += stats->collected;
    cur_stats->uncollectable += stats->uncollectable;
    cur_stats->candidates += stats->candidates;

    cur_stats->duration += stats->duration;
    cur_stats->heap_size = stats->heap_size;
    cur_stats->ts_stop = stats->ts_stop;
    _Py_atomic_store_uint32_release(&generation_stats->update_seq, seq + 2);
}

/* This is the main function.  Read this to understand how the
 * collection process works. */
static Py_ssize_t
gc_collect_main(PyThreadState *tstate, int generation, _PyGC_Reason reason)
{
    int i;
#ifndef _Py_NO_GC_HEAD
    PyGC_Head *young; /* the generation we are examining */
    PyGC_Head *old; /* next older generation */
    PyGC_Head unreachable; /* non-problematic unreachable trash */
    PyGC_Head finalizers;  /* objects with, & reachable from, __del__ */
    PyGC_Head *gc;
#endif
    GCState *gcstate = &tstate->interp->gc;

    // gc_collect_main() must not be called before _PyGC_Init
    // or after _PyGC_Fini()
    assert(gcstate->garbage != NULL);
    assert(!_PyErr_Occurred(tstate));

    if (Py_UNLIKELY(tstate->interp->ceval.suspended_codes != NULL)) {
        _PyFrame_DrainSuspendedCodes(tstate->interp);
    }

    int expected = 0;
    if (!_Py_atomic_compare_exchange_int(&gcstate->collecting, &expected, 1)) {
        // Don't start a garbage collection if one is already in progress.
        return 0;
    }
    gcstate->frame = tstate->current_frame;

    if (generation == GENERATION_AUTO) {
        // Select the oldest generation that needs collecting. We will collect
        // objects from that generation and all generations younger than it.
        generation = gc_select_generation(gcstate);
        if (generation < 0) {
            // No generation needs to be collected.
            _Py_atomic_store_int(&gcstate->collecting, 0);
            return 0;
        }
    }

    assert(generation >= 0 && generation < NUM_GENERATIONS);

#ifdef Py_STATS
    {
        PyStats *s = _PyStats_GET();
        if (s) {
            s->object_stats.object_visits = 0;
        }
    }
#endif

    GC_STAT_ADD(generation, collections, 1);

    struct gc_generation_stats stats = { 0 };
    if (reason != _Py_GC_REASON_SHUTDOWN) {
        invoke_gc_callback(tstate, "start", generation, &stats);
    }

    stats.heap_size = gcstate->heap_size;
    // ignore error: don't interrupt the GC if reading the clock fails
    (void)PyTime_PerfCounterRaw(&stats.ts_start);
    if (gcstate->debug & _PyGC_DEBUG_STATS) {
        PySys_WriteStderr("gc: collecting generation %d...\n", generation);
#ifdef _Py_NO_GC_HEAD
        show_stats_each_generations_interp(tstate->interp);
#else
        show_stats_each_generations(gcstate);
#endif
    }

    if (PyDTrace_GC_START_ENABLED()) {
        PyDTrace_GC_START(generation);
    }

    /* update collection and allocation counters */
    if (generation+1 < NUM_GENERATIONS) {
        gcstate->generations[generation+1].count += 1;
    }
    for (i = 0; i <= generation; i++) {
        gcstate->generations[i].count = 0;
    }

#ifdef _Py_NO_GC_HEAD
    {
        uint8_t next_gen_bits = (generation < NUM_GENERATIONS - 1)
            ? (uint8_t)((generation + 1) << _PyGC_BITS_GEN_SHIFT)
            : _PyGC_GEN_2;

        gc_objvec candidates, unreachable, finalizers;
        gc_objvec final_unreachable, resurrected;
        gc_scratch_take(&gcstate->scratch_candidates, &candidates);
        gc_objvec_init(&unreachable);
        gc_objvec_init(&finalizers);
        gc_objvec_init(&final_unreachable);
        gc_objvec_init(&resurrected);

        gc_refs_table gather_rt;
        gc_refs_init(&gather_rt);
        struct gc_gather_args gather = {
            .offset = 0,
            .candidates = &candidates,
            .rt = &gather_rt,
            .generation = generation,
            .oom = false,
            .total_tracked = 0,
        };
        uint8_t gen_mask = (generation == 0) ? 1 : (generation == 1) ? 3 : 0;
        mi_py_gc_visit_t visit = {
            .page_visitor = gather_page_visitor,
            .arg = &gather,
            .gen_mask = gen_mask,
            .clear_empty = true,
#  ifdef Py_DEBUG
            .verify_skipped_pages = true,
#  else
            .verify_skipped_pages = false,
#  endif
        };
        if (gc_visit_heaps(tstate->interp, &visit, &gather.offset) < 0 || gather.oom) {
            for (Py_ssize_t idx = 0; idx < candidates.count; idx++) {
                PyObject *op = candidates.items[idx];
                op->ob_gc_refs = 0;
                op->ob_gc_bits &= (uint8_t)~_PyGC_BITS_COLLECTING;
            }
            gc_refs_fini(&gather_rt);
            gc_restore_page_gens(&candidates);
            gc_scratch_put(&gcstate->scratch_candidates, &candidates);
            goto nohead_done;
        }
        if (generation == NUM_GENERATIONS - 1) {
            gcstate->heap_size = gather.total_tracked;
            stats.heap_size = gather.total_tracked;
        }

        stats.candidates = candidates.count;
        Py_ssize_t reachable = 0;
        if (deduce_unreachable_vec(gcstate, &candidates, NULL, &unreachable,
                                   &reachable, &gather_rt, next_gen_bits,
                                   true, false) < 0)
        {
            gc_restore_page_gens(&candidates);
            goto nohead_cleanup;
        }
        gc_scratch_put(&gcstate->scratch_candidates, &candidates);

        if (generation < NUM_GENERATIONS - 1) {
            if (generation == NUM_GENERATIONS - 2) {
                gcstate->long_lived_pending += reachable;
            }
        }
        else {
            gcstate->long_lived_pending = 0;
            gcstate->long_lived_total = reachable;
        }

        if (unreachable.count > 0) {
            if (move_legacy_finalizers_vec(&unreachable, &finalizers) < 0) {
                for (Py_ssize_t idx = 0; idx < unreachable.count; idx++) {
                    unreachable.items[idx]->ob_gc_bits &= (uint8_t)~_PyGC_BITS_COLLECTING;
                }
                goto nohead_cleanup;
            }

            // Hold strong references for the duration of callbacks, finalizers,
            // and tp_clear so no vector element can be freed underneath us.
            for (Py_ssize_t idx = 0; idx < unreachable.count; idx++) {
                Py_INCREF(unreachable.items[idx]);
            }
            for (Py_ssize_t idx = 0; idx < finalizers.count; idx++) {
                Py_INCREF(finalizers.items[idx]);
            }

            bool needs_resurrection_check = false;

            if (gcstate->debug & _PyGC_DEBUG_COLLECTABLE) {
                needs_resurrection_check = true;
                for (Py_ssize_t idx = 0; idx < unreachable.count; idx++) {
                    debug_cycle("collectable", unreachable.items[idx]);
                }
            }

            stats.collected += handle_weakref_callbacks_vec(
                tstate, &unreachable, next_gen_bits, &needs_resurrection_check);

            finalize_garbage_vec(tstate, &unreachable, &needs_resurrection_check);

            if (needs_resurrection_check) {
                // Release objects whose cycle was already broken during
                // weakref callbacks or finalization.
                drop_dead_held_vec(tstate, &unreachable, true);

                for (Py_ssize_t idx = 0; idx < unreachable.count; idx++) {
                    unreachable.items[idx]->ob_gc_bits &= (uint8_t)~_PyGC_BITS_COLLECTING;
                }
                Py_ssize_t res_surviving = 0;
                if (deduce_unreachable_vec(gcstate, &unreachable, &resurrected,
                                           &final_unreachable,
                                           &res_surviving, NULL, 0,
                                           false, true) < 0)
                {
                    // OOM during resurrection check: treat all remaining as resurrected.
                    for (Py_ssize_t idx = 0; idx < unreachable.count; idx++) {
                        PyObject *op = unreachable.items[idx];
                        if (_PyObject_GC_IS_TRACKED(op)) {
                            gc_set_gen_bits(op, next_gen_bits);
                        }
                        Py_DECREF(op);
                    }
                    unreachable.count = 0;
                }
                else {
                    unreachable.count = 0;
                    for (Py_ssize_t idx = 0; idx < resurrected.count; idx++) {
                        PyObject *op = resurrected.items[idx];
                        if (_PyObject_GC_IS_TRACKED(op)) {
                            gc_set_gen_bits(op, next_gen_bits);
                        }
                        Py_DECREF(op);
                    }
                    resurrected.count = 0;
                }
            }
            else {
                final_unreachable = unreachable;
                gc_objvec_init(&unreachable);
            }

            clear_weakrefs_vec(&final_unreachable);
            stats.collected += final_unreachable.count;
            delete_garbage_vec(tstate, gcstate, &final_unreachable, next_gen_bits);
            _PyFinalizerQueue_Drain(tstate);

            // Some objects in finalizers may have been freed by breaking cycles
            // in final_unreachable.
            drop_dead_held_vec(tstate, &finalizers, false);
            for (Py_ssize_t idx = 0; idx < finalizers.count; idx++) {
                if (gcstate->debug & _PyGC_DEBUG_UNCOLLECTABLE) {
                    debug_cycle("uncollectable", finalizers.items[idx]);
                }
            }
            stats.uncollectable = finalizers.count;
        }

        (void)PyTime_PerfCounterRaw(&stats.ts_stop);
        stats.duration = PyTime_AsSecondsDouble(stats.ts_stop - stats.ts_start);
        if (gcstate->debug & _PyGC_DEBUG_STATS) {
            PySys_WriteStderr(
                "gc: done, %zd unreachable, %zd uncollectable, %.4fs elapsed\n",
                stats.uncollectable + stats.collected, stats.uncollectable,
                stats.duration);
        }

        if (finalizers.count > 0) {
            handle_legacy_finalizers_vec(tstate, gcstate, &finalizers, next_gen_bits);
        }

    nohead_cleanup:
        gc_scratch_put(&gcstate->scratch_candidates, &candidates);
        gc_objvec_fini(&unreachable);
        gc_objvec_fini(&finalizers);
        gc_objvec_fini(&final_unreachable);
        gc_objvec_fini(&resurrected);
    nohead_done:
        ;
    }
#else  // !_Py_NO_GC_HEAD
    /* merge younger generations with one we are currently collecting */
    for (i = 0; i < generation; i++) {
        gc_list_merge(GEN_HEAD(gcstate, i), GEN_HEAD(gcstate, generation));
    }

    /* handy references */
    young = GEN_HEAD(gcstate, generation);
    if (generation < NUM_GENERATIONS-1) {
        old = GEN_HEAD(gcstate, generation+1);
    }
    else {
        old = young;
    }
    validate_list(old, collecting_clear_unreachable_clear);

    Py_ssize_t reachable;
    stats.candidates = deduce_unreachable(young, &unreachable, &reachable);

    /* Move reachable objects to next generation. */
    if (young != old) {
        if (generation == NUM_GENERATIONS - 2) {
            gcstate->long_lived_pending += reachable;
        }
        gc_list_merge(young, old);
    }
    else {
        // In Python <= 3.13, we called untrack_dicts(young) here to untrack
        // atomic-only dicts (see issue #14775). Python 3.14 removed the lazy
        // dict tracking machinery entirely (GH-127010) -- dicts are always
        // tracked from creation and never untracked by GC. That way, we don't
        // have to restore MAINTAIN_TRACKING across every PyDict_SetItem call
        // site; the cost is slightly more work for full collections on dicts
        // with only atomic values.
        gcstate->long_lived_pending = 0;
        gcstate->long_lived_total = reachable;
    }

    /* All objects in unreachable are trash, but objects reachable from
     * legacy finalizers (e.g. tp_del) can't safely be deleted.
     */
    gc_list_init(&finalizers);
    // NEXT_MASK_UNREACHABLE is cleared here.
    // After move_legacy_finalizers(), unreachable is normal list.
    move_legacy_finalizers(&unreachable, &finalizers);
    /* finalizers contains the unreachable objects with a legacy finalizer;
     * unreachable objects reachable *from* those are also uncollectable,
     * and we move those into the finalizers list too.
     */
    move_legacy_finalizer_reachable(&finalizers);

    validate_list(&finalizers, collecting_clear_unreachable_clear);
    validate_list(&unreachable, collecting_set_unreachable_clear);

    bool needs_resurrection_check = false;

    /* Print debugging information. */
    if (gcstate->debug & _PyGC_DEBUG_COLLECTABLE) {
        /* sys.stderr.write() can resurrect objects. */
        needs_resurrection_check = true;
        for (gc = GC_NEXT(&unreachable); gc != &unreachable; gc = GC_NEXT(gc)) {
            debug_cycle("collectable", FROM_GC(gc));
        }
    }

    /* Clear weakrefs and invoke callbacks as necessary. */
    stats.collected += handle_weakref_callbacks(&unreachable, old,
                                               &needs_resurrection_check);
    validate_list(old, collecting_clear_unreachable_clear);
    validate_list(&unreachable, collecting_set_unreachable_clear);

    /* Call tp_finalize on objects which have one. */
    finalize_garbage(tstate, &unreachable, &needs_resurrection_check);

    /* Handle any objects that may have resurrected after the call
     * to 'finalize_garbage' and continue the collection with the
     * objects that are still unreachable */
    PyGC_Head final_unreachable;
    if (needs_resurrection_check) {
        handle_resurrected_objects(&unreachable, &final_unreachable, old);
    }
    else {
        /* No Python code ran during finalization, so the original
         * unreachable set is still valid. */
        gc_list_init(&final_unreachable);
        gc_list_merge(&unreachable, &final_unreachable);
    }

    /* Clear weakrefs to objects in the unreachable set.  No Python-level
     * code must be allowed to access those unreachable objects.  During
     * delete_garbage(), finalizers outside the unreachable set might run
     * and create new weakrefs.  If those weakrefs were not cleared, they
     * could reveal unreachable objects.  Callbacks are not executed.
     */
    clear_weakrefs(&final_unreachable);

    /* Call tp_clear on objects in the final_unreachable set.  This will cause
    * the reference cycles to be broken.  It may also cause some objects
    * in finalizers to be freed.
    */
    stats.collected += gc_list_size(&final_unreachable);
    delete_garbage(tstate, gcstate, &final_unreachable, old);
    /* The finalizers and callbacks of objects that the clears released */
    _PyFinalizerQueue_Drain(tstate);

    /* Collect statistics on uncollectable objects found and print
     * debugging information. */
    Py_ssize_t n = 0;
    for (gc = GC_NEXT(&finalizers); gc != &finalizers; gc = GC_NEXT(gc)) {
        n++;
        if (gcstate->debug & _PyGC_DEBUG_UNCOLLECTABLE)
            debug_cycle("uncollectable", FROM_GC(gc));
    }
    stats.uncollectable = n;
    (void)PyTime_PerfCounterRaw(&stats.ts_stop);
    stats.duration = PyTime_AsSecondsDouble(stats.ts_stop - stats.ts_start);
    if (gcstate->debug & _PyGC_DEBUG_STATS) {
        PySys_WriteStderr(
            "gc: done, %zd unreachable, %zd uncollectable, %.4fs elapsed\n",
            stats.uncollectable+stats.collected, stats.uncollectable,
            stats.duration);
    }

    /* Append instances in the uncollectable set to a Python
     * reachable list of garbage.  The programmer has to deal with
     * this if they insist on creating this type of structure.
     */
    handle_legacy_finalizers(tstate, gcstate, &finalizers, old);
    validate_list(old, collecting_clear_unreachable_clear);
#endif  // _Py_NO_GC_HEAD

    /* Clear free list only during the collection of the highest
     * generation */
    if (generation == NUM_GENERATIONS-1) {
        _PyGC_ClearAllFreeLists(tstate->interp);
    }

    if (_PyErr_Occurred(tstate)) {
        if (reason == _Py_GC_REASON_SHUTDOWN) {
            _PyErr_Clear(tstate);
        }
        else {
            PyErr_FormatUnraisable("Exception ignored in garbage collection");
        }
    }

    /* Update stats */
    add_stats(gcstate, generation, &stats);
    GC_STAT_ADD(generation, objects_collected, stats.collected);

#ifdef Py_STATS
    {
        PyStats *s = _PyStats_GET();
        if (s) {
            GC_STAT_ADD(generation, object_visits,
                s->object_stats.object_visits);
            s->object_stats.object_visits = 0;
        }
    }
#endif

    if (PyDTrace_GC_DONE_ENABLED()) {
        PyDTrace_GC_DONE(stats.uncollectable + stats.collected);
    }

    if (reason != _Py_GC_REASON_SHUTDOWN) {
        // Check that a tracing collector would reach everything that
        // survived (Python/gc_verify.c).
        _PyGC_TraceAfterCollect(tstate, generation,
                                reason == _Py_GC_REASON_MANUAL);
        invoke_gc_callback(tstate, "stop", generation, &stats);
    }

    assert(!_PyErr_Occurred(tstate));
    gcstate->frame = NULL;
    _Py_atomic_store_int(&gcstate->collecting, 0);
    return stats.uncollectable + stats.collected;
}

#ifdef _Py_NO_GC_HEAD
static int
materialize_lazy_attr_errors_in_vec(PyInterpreterState *interp,
                                    gc_objvec *vec,
                                    struct gc_collect_objs_args *a,
                                    mi_py_gc_visit_t *visit)
{
    /* Collect strong references into a raw C gc_objvec without allocating any
     * Python object while vec->items still holds un-refcounted heap pointers
     * (PyList_New() would fire PyRefTracer_CREATE mid-scan). */
    gc_objvec lazy;
    gc_objvec_init(&lazy);
    for (Py_ssize_t i = 0; i < vec->count; i++) {
        PyObject *obj = vec->items[i];
        if (Py_IS_TYPE(obj, (PyTypeObject *)PyExc_AttributeError) &&
            ((PyAttributeErrorObject *)obj)->lazy_tp != 0)
        {
            if (!gc_objvec_push(&lazy, obj)) {
                gc_objvec_fini(vec);
                for (Py_ssize_t j = 0; j < lazy.count; j++) {
                    Py_DECREF(lazy.items[j]);
                }
                gc_objvec_fini(&lazy);
                PyErr_NoMemory();
                return -1;
            }
            Py_INCREF(obj);
        }
    }
    if (lazy.count == 0) {
        return 0;
    }
    /* Release raw heap pointers before materializing (which allocates Python
     * objects and may invoke PyRefTracer_CREATE or GC callbacks), materialize
     * the strong-referenced lazy AttributeError instances, and rescan once. */
    gc_objvec_fini(vec);
    int err = 0;
    for (Py_ssize_t i = 0; i < lazy.count; i++) {
        PyObject *obj = lazy.items[i];
        if (err == 0 && _PyException_MaterializeLazy(obj) < 0) {
            err = -1;
        }
        Py_DECREF(obj);
    }
    gc_objvec_fini(&lazy);
    if (err < 0) {
        return -1;
    }
    if (_PyException_MaterializeAllLazyTBs(interp) < 0) {
        return -1;
    }
    a->offset = 0;
    a->oom = false;
    if (gc_visit_heaps(interp, visit, &a->offset) < 0 || a->oom) {
        PyErr_NoMemory();
        return -1;
    }
    return 0;
}
#else
static int
materialize_lazy_attr_errors_in_list(PyGC_Head *list)
{
    /* Collect strong references into a raw C gc_objvec before materializing
     * so no Python allocation / PyRefTracer_CREATE / GC callback runs while
     * walking the live PyGC_Head doubly-linked list. */
    gc_objvec lazy;
    gc_objvec_init(&lazy);
    for (PyGC_Head *gc = GC_NEXT(list); gc != list; gc = GC_NEXT(gc)) {
        PyObject *obj = FROM_GC(gc);
        if (Py_IS_TYPE(obj, (PyTypeObject *)PyExc_AttributeError) &&
            ((PyAttributeErrorObject *)obj)->lazy_tp != 0)
        {
            if (!gc_objvec_push(&lazy, obj)) {
                for (Py_ssize_t j = 0; j < lazy.count; j++) {
                    Py_DECREF(lazy.items[j]);
                }
                gc_objvec_fini(&lazy);
                PyErr_NoMemory();
                return -1;
            }
            Py_INCREF(obj);
        }
    }
    if (lazy.count == 0) {
        return 0;
    }
    int err = 0;
    for (Py_ssize_t i = 0; i < lazy.count; i++) {
        PyObject *obj = lazy.items[i];
        if (err == 0 && _PyException_MaterializeLazy(obj) < 0) {
            err = -1;
        }
        Py_DECREF(obj);
    }
    gc_objvec_fini(&lazy);
    return err;
}

static int
gc_referrers_for(PyObject *objs, PyGC_Head *list, PyObject *resultlist)
{
    PyGC_Head *gc;
    PyObject *obj;
    traverseproc traverse;
    for (gc = GC_NEXT(list); gc != list; gc = GC_NEXT(gc)) {
        obj = FROM_GC(gc);
        traverse = Py_TYPE(obj)->tp_traverse;
        if (obj == objs || obj == resultlist) {
            continue;
        }
        if (traverse(obj, referrersvisit, objs)) {
            if (PyList_AppendValue(resultlist, PyValue_FromObjectBorrow(obj)) < 0) {
                return 0; /* error */
            }
        }
    }
    return 1; /* no error */
}
#endif

PyObject *
_PyGC_GetReferrers(PyInterpreterState *interp, PyObject *objs)
{
    if (_PyException_MaterializeAllLazyTBs(interp) < 0) {
        return NULL;
    }
    PyObject *result = PyList_New(0);
    if (!result) {
        return NULL;
    }

#ifdef _Py_NO_GC_HEAD
    gc_objvec vec;
    gc_objvec_init(&vec);
    struct gc_collect_objs_args a = {
        .offset = 0,
        .vec = &vec,
        .target_gen = -1,
        .exclude = result,
        .oom = false,
    };
    mi_py_gc_visit_t visit = {
        .page_visitor = collect_objs_page_visitor,
        .arg = &a,
        .gen_mask = 0,
    };
    if (gc_visit_heaps(interp, &visit, &a.offset) < 0 || a.oom) {
        gc_objvec_fini(&vec);
        Py_DECREF(result);
        return PyErr_NoMemory();
    }
    if (materialize_lazy_attr_errors_in_vec(interp, &vec, &a, &visit) < 0) {
        gc_objvec_fini(&vec);
        Py_DECREF(result);
        return NULL;
    }
    for (Py_ssize_t i = 0; i < vec.count; i++) {
        PyObject *obj = vec.items[i];
        if (obj == objs || obj == result) {
            continue;
        }
        traverseproc traverse = Py_TYPE(obj)->tp_traverse;
        if (traverse != NULL && traverse(obj, referrersvisit, objs)) {
            if (PyList_AppendValue(result, PyValue_FromObjectBorrow(obj)) < 0) {
                gc_objvec_fini(&vec);
                Py_DECREF(result);
                return NULL;
            }
        }
    }
    gc_objvec_fini(&vec);
    return result;
#else
    GCState *gcstate = &interp->gc;
    for (int i = 0; i < NUM_GENERATIONS; i++) {
        if (materialize_lazy_attr_errors_in_list(GEN_HEAD(gcstate, i)) < 0) {
            Py_DECREF(result);
            return NULL;
        }
    }
    if (_PyException_MaterializeAllLazyTBs(interp) < 0) {
        Py_DECREF(result);
        return NULL;
    }
    for (int i = 0; i < NUM_GENERATIONS; i++) {
        if (!(gc_referrers_for(objs, GEN_HEAD(gcstate, i), result))) {
            Py_DECREF(result);
            return NULL;
        }
    }
    return result;
#endif
}

PyObject *
_PyGC_GetObjects(PyInterpreterState *interp, int generation)
{
    assert(generation >= -1 && generation < NUM_GENERATIONS);

    if (_PyException_MaterializeAllLazyTBs(interp) < 0) {
        return NULL;
    }
    PyObject *result = PyList_New(0);
    if (result == NULL) {
        return NULL;
    }

#ifdef _Py_NO_GC_HEAD
    gc_objvec vec;
    gc_objvec_init(&vec);
    struct gc_collect_objs_args a = {
        .offset = 0,
        .vec = &vec,
        .target_gen = generation,
        .exclude = result,
        .oom = false,
    };
    mi_py_gc_visit_t visit = {
        .page_visitor = collect_objs_page_visitor,
        .arg = &a,
        .gen_mask = 0,
    };
    if (gc_visit_heaps(interp, &visit, &a.offset) < 0 || a.oom) {
        gc_objvec_fini(&vec);
        Py_DECREF(result);
        return PyErr_NoMemory();
    }
    if (materialize_lazy_attr_errors_in_vec(interp, &vec, &a, &visit) < 0) {
        gc_objvec_fini(&vec);
        goto error;
    }
    for (Py_ssize_t i = 0; i < vec.count; i++) {
        if (PyList_AppendValue(result, PyValue_FromObjectBorrow(vec.items[i])) < 0) {
            gc_objvec_fini(&vec);
            goto error;
        }
    }
    gc_objvec_fini(&vec);
    return result;
#else
    GCState *gcstate = &interp->gc;
    if (generation == -1) {
        for (int i = 0; i < NUM_GENERATIONS; i++) {
            if (materialize_lazy_attr_errors_in_list(GEN_HEAD(gcstate, i)) < 0) {
                goto error;
            }
        }
    }
    else {
        if (materialize_lazy_attr_errors_in_list(GEN_HEAD(gcstate, generation)) < 0) {
            goto error;
        }
    }
    if (_PyException_MaterializeAllLazyTBs(interp) < 0) {
        goto error;
    }
    if (generation == -1) {
        /* If generation is -1, get all objects from all generations */
        for (int i = 0; i < NUM_GENERATIONS; i++) {
            if (append_objects(result, GEN_HEAD(gcstate, i))) {
                goto error;
            }
        }
    }
    else {
        if (append_objects(result, GEN_HEAD(gcstate, generation))) {
            goto error;
        }
    }

    return result;
#endif
error:
    Py_DECREF(result);
    return NULL;
}

void
_PyGC_Freeze(PyInterpreterState *interp)
{
    GCState *gcstate = &interp->gc;
#ifdef _Py_NO_GC_HEAD
    Py_ssize_t offset = 0;
    mi_py_gc_visit_t visit = {
        .page_visitor = freeze_page_visitor,
        .arg = &offset,
        .gen_mask = 0,
        .clear_empty = true,
    };
    (void)gc_visit_heaps(interp, &visit, &offset);
    for (int i = 0; i < NUM_GENERATIONS; ++i) {
        gcstate->generations[i].count = 0;
    }
#else
    for (int i = 0; i < NUM_GENERATIONS; ++i) {
        gc_list_merge(GEN_HEAD(gcstate, i), &gcstate->permanent_generation.head);
        gcstate->generations[i].count = 0;
    }
#endif
}

void
_PyGC_Unfreeze(PyInterpreterState *interp)
{
#ifdef _Py_NO_GC_HEAD
    Py_ssize_t offset = 0;
    mi_py_gc_visit_t visit = {
        .page_visitor = unfreeze_page_visitor,
        .arg = &offset,
        .gen_mask = 0,
    };
    (void)gc_visit_heaps(interp, &visit, &offset);
#else
    GCState *gcstate = &interp->gc;
    gc_list_merge(&gcstate->permanent_generation.head,
                  GEN_HEAD(gcstate, NUM_GENERATIONS-1));
#endif
}

Py_ssize_t
_PyGC_GetFreezeCount(PyInterpreterState *interp)
{
#ifdef _Py_NO_GC_HEAD
    struct gc_count_args a = { 0 };
    mi_py_gc_visit_t visit = {
        .page_visitor = count_page_visitor,
        .arg = &a,
        .gen_mask = 0,
    };
    (void)gc_visit_heaps(interp, &visit, &a.offset);
    return a.counts[NUM_GENERATIONS];
#else
    GCState *gcstate = &interp->gc;
    return gc_list_size(&gcstate->permanent_generation.head);
#endif
}

/* C API for controlling the state of the garbage collector */
int
PyGC_Enable(void)
{
    GCState *gcstate = get_gc_state();
    int old_state = gcstate->enabled;
    gcstate->enabled = 1;
    return old_state;
}

int
PyGC_Disable(void)
{
    GCState *gcstate = get_gc_state();
    int old_state = gcstate->enabled;
    gcstate->enabled = 0;
    return old_state;
}

int
PyGC_IsEnabled(void)
{
    GCState *gcstate = get_gc_state();
    return gcstate->enabled;
}

/* Public API to invoke gc.collect() from C */
Py_ssize_t
PyGC_Collect(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
    GCState *gcstate = &tstate->interp->gc;

    if (!gcstate->enabled) {
        return 0;
    }

    Py_ssize_t n;
    PyObject *exc = _PyErr_GetRaisedException(tstate);
    n = gc_collect_main(tstate, NUM_GENERATIONS - 1, _Py_GC_REASON_MANUAL);
    _PyErr_SetRaisedException(tstate, exc);

    return n;
}

Py_ssize_t
_PyGC_Collect(PyThreadState *tstate, int generation, _PyGC_Reason reason)
{
    return gc_collect_main(tstate, generation, reason);
}

void
_PyGC_CollectNoFail(PyThreadState *tstate)
{
    /* Ideally, this function is only called on interpreter shutdown,
       and therefore not recursively.  Unfortunately, when there are daemon
       threads, a daemon thread can start a cyclic garbage collection
       during interpreter shutdown (and then never finish it).
       See http://bugs.python.org/issue8713#msg195178 for an example.
       */
    gc_collect_main(tstate, NUM_GENERATIONS - 1, _Py_GC_REASON_SHUTDOWN);
}

void
_PyGC_DumpShutdownStats(PyInterpreterState *interp)
{
    GCState *gcstate = &interp->gc;
    if (!(gcstate->debug & _PyGC_DEBUG_SAVEALL)
        && gcstate->garbage != NULL && PyList_GET_SIZE(gcstate->garbage) > 0) {
        const char *message;
        if (gcstate->debug & _PyGC_DEBUG_UNCOLLECTABLE) {
            message = "gc: %zd uncollectable objects at shutdown";
        }
        else {
            message = "gc: %zd uncollectable objects at shutdown; " \
                "use gc.set_debug(gc.DEBUG_UNCOLLECTABLE) to list them";
        }
        /* PyErr_WarnFormat does too many things and we are at shutdown,
           the warnings module's dependencies (e.g. linecache) may be gone
           already. */
        if (PyErr_WarnExplicitFormat(PyExc_ResourceWarning, "gc", 0,
                                     "gc", NULL, message,
                                     PyList_GET_SIZE(gcstate->garbage)))
        {
            PyErr_FormatUnraisable("Exception ignored in GC shutdown");
        }
        if (gcstate->debug & _PyGC_DEBUG_UNCOLLECTABLE) {
            PyObject *repr = NULL, *bytes = NULL;
            repr = _PyValue_Repr(PyValue_FromObjectBorrow(gcstate->garbage));
            if (!repr || !(bytes = PyUnicode_EncodeFSDefault(repr))) {
                PyErr_FormatUnraisable("Exception ignored in GC shutdown "
                                       "while formatting garbage");
            }
            else {
                PySys_WriteStderr(
                    "      %s\n",
                    PyBytes_AS_STRING(bytes)
                    );
            }
            Py_XDECREF(repr);
            Py_XDECREF(bytes);
        }
    }
}

#ifndef _Py_NO_GC_HEAD
static void
finalize_unlink_gc_head(PyGC_Head *gc) {
    PyGC_Head *prev = GC_PREV(gc);
    PyGC_Head *next = GC_NEXT(gc);
    _PyGCHead_SET_NEXT(prev, next);
    _PyGCHead_SET_PREV(next, prev);
}
#endif

void
_PyGC_Fini(PyInterpreterState *interp)
{
    GCState *gcstate = &interp->gc;
    Py_CLEAR(gcstate->garbage);
    Py_CLEAR(gcstate->callbacks);
    PyMem_RawFree(gcstate->generation_stats);
    gcstate->generation_stats = NULL;
    _PyGC_TraceFini(interp);
#ifdef _Py_NO_GC_HEAD
    gc_scratch_fini(gcstate);
#endif

#ifndef _Py_NO_GC_HEAD
    /* Prevent a subtle bug that affects sub-interpreters that use basic
     * single-phase init extensions (m_size == -1).  Those extensions cause objects
     * to be shared between interpreters, via the PyDict_Update(mdict, m_copy) call
     * in import_find_extension().
     *
     * If they are GC objects, their GC head next or prev links could refer to
     * the interpreter _gc_runtime_state PyGC_Head nodes.  Those nodes go away
     * when the interpreter structure is freed and so pointers to them become
     * invalid.  If those objects are still used by another interpreter and
     * UNTRACK is called on them, a crash will happen.  We untrack the nodes
     * here to avoid that.
     *
     * This bug was originally fixed when reported as gh-90228.  The bug was
     * re-introduced in gh-94673.
     */
    for (int i = 0; i < NUM_GENERATIONS; i++) {
        finalize_unlink_gc_head(&gcstate->generations[i].head);
    }
    finalize_unlink_gc_head(&gcstate->permanent_generation.head);
#endif
}

/* for debugging */
void
_PyGC_Dump(PyGC_Head *g)
{
    PyObject_Dump(_Py_FROM_GC(g));
}


#ifdef Py_DEBUG
static int
visit_validate(PyObject *op, void *parent_raw)
{
    PyObject *parent = _PyObject_CAST(parent_raw);
    if (_PyObject_IsFreed(op)) {
        _PyObject_ASSERT_FAILED_MSG(parent,
                                    "PyObject_GC_Track() object is not valid");
    }
    return 0;
}
#endif


/* extension modules might be compiled with GC support so these
   functions must always be available */

void
PyObject_GC_Track(void *op_raw)
{
    PyObject *op = _PyObject_CAST(op_raw);
    if (_PyObject_GC_IS_TRACKED(op)) {
        _PyObject_ASSERT_FAILED_MSG(op,
                                    "object already tracked "
                                    "by the garbage collector");
    }
    _PyObject_GC_TRACK(op);

#ifdef Py_DEBUG
    /* Check that the object is valid: validate objects traversed
       by tp_traverse() */
    traverseproc traverse = Py_TYPE(op)->tp_traverse;
    (void)traverse(op, visit_validate, op);
#endif
}

void
PyObject_GC_UnTrack(void *op_raw)
{
    PyObject *op = _PyObject_CAST(op_raw);
    /* The code for some objects, such as tuples, is a bit
     * sloppy about when the object is tracked and untracked. */
    if (_PyObject_GC_IS_TRACKED(op)) {
        _PyObject_GC_UNTRACK(op);
    }
}

int
PyObject_IS_GC(PyObject *obj)
{
    return _PyObject_IS_GC(obj);
}

void
_Py_ScheduleGC(PyThreadState *tstate)
{
    if (!_Py_eval_breaker_bit_is_set(tstate, _PY_GC_SCHEDULED_BIT))
    {
        _Py_set_eval_breaker_bit(tstate, _PY_GC_SCHEDULED_BIT);
    }
}

void
_PyObject_GC_Link(PyObject *op)
{
#ifndef _Py_NO_GC_HEAD
    PyGC_Head *gc = AS_GC(op);
    // gc must be correctly aligned
    _PyObject_ASSERT(op, ((uintptr_t)gc & (sizeof(uintptr_t)-1)) == 0);
    gc->_gc_next = 0;
    gc->_gc_prev = 0;
#else
    (void)op;
#endif

    PyThreadState *tstate = _PyThreadState_GET();
    GCState *gcstate = &tstate->interp->gc;
    gcstate->generations[0].count++; /* number of allocated GC objects */
    if (gcstate->generations[0].count > gcstate->generations[0].threshold &&
        gcstate->enabled &&
        gcstate->generations[0].threshold &&
        !_Py_atomic_load_int_relaxed(&gcstate->collecting) &&
        !_PyErr_Occurred(tstate))
    {
        _Py_ScheduleGC(tstate);
    }
}

#ifdef _Py_NO_GC_HEAD
void
_PyGC_CountUncountedObject(PyObject *op)
{
    _PyObject_ASSERT(op, (op->ob_gc_bits & _PyGC_BITS_UNCOUNTED) != 0);
    op->ob_gc_bits &= (uint8_t)~_PyGC_BITS_UNCOUNTED;
    _PyObject_GC_Link(op);
}
#endif

void
_PyObject_GC_TrackAndCount(PyObject *op)
{
    if (!_PyObject_GC_IS_TRACKED(op)) {
        _PyObject_GC_TRACK(op);
    }
}

void
_Py_RunGC(PyThreadState *tstate)
{
    GCState *gcstate = get_gc_state();
    if (!gcstate->enabled) {
        return;
    }
    gc_collect_main(tstate, GENERATION_AUTO, _Py_GC_REASON_HEAP);
}

static PyObject *
gc_alloc_ex(PyTypeObject *tp, size_t basicsize, size_t presize, bool link)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (basicsize > PY_SSIZE_T_MAX - presize) {
        return _PyErr_NoMemory(tstate);
    }
    size_t size = presize + basicsize;
    char *mem = _PyObject_MallocWithType(tp, size);
    if (mem == NULL) {
        return _PyErr_NoMemory(tstate);
    }
    PyObject *op = (PyObject *)(mem + presize);
    if (presize) {
#ifdef _Py_OUT_OF_LINE_MANAGED_WEAKREF
        ((PyObject **)op)[-1] = NULL;
#ifdef Py_DEBUG
        if (presize > sizeof(PyObject *)) {
            ((PyObject **)mem)[0] = NULL;
        }
#endif
#else
        ((PyObject **)mem)[0] = NULL;
        ((PyObject **)mem)[1] = NULL;
#endif
    }
    if (link) {
        _PyObject_GC_Link(op);
    }
    return op;
}

static PyObject *
gc_alloc(PyTypeObject *tp, size_t basicsize, size_t presize)
{
    return gc_alloc_ex(tp, basicsize, presize, true);
}


PyObject *
_PyObject_GC_New(PyTypeObject *tp)
{
    size_t presize = _PyType_PreHeaderSize(tp);
    size_t size = _PyObject_SIZE(tp);
    if (_PyType_HasFeature(tp, Py_TPFLAGS_INLINE_VALUES)) {
        size += _PyInlineValuesSize(tp);
    }
    PyObject *op = gc_alloc(tp, size, presize);
    if (op == NULL) {
        return NULL;
    }
    _PyObject_Init(op, tp);
    if (tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) {
        _PyObject_InitInlineValues(op, tp);
    }
    return op;
}

PyObject *
_PyObject_GC_NewUntracked(PyTypeObject *tp)
{
#ifdef _Py_NO_GC_HEAD
    size_t presize = _PyType_PreHeaderSize(tp);
    size_t size = _PyObject_SIZE(tp);
    if (_PyType_HasFeature(tp, Py_TPFLAGS_INLINE_VALUES)) {
        size += _PyInlineValuesSize(tp);
    }
    PyObject *op = gc_alloc_ex(tp, size, presize, false);
    if (op == NULL) {
        return NULL;
    }
    _PyObject_Init(op, tp);
    if (tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) {
        _PyObject_InitInlineValues(op, tp);
    }
    op->ob_gc_bits = _PyGC_BITS_UNCOUNTED;
    return op;
#else
    return _PyObject_GC_New(tp);
#endif
}

PyVarObject *
_PyObject_GC_NewVar(PyTypeObject *tp, Py_ssize_t nitems)
{
    PyVarObject *op;

    if (nitems < 0) {
        PyErr_BadInternalCall();
        return NULL;
    }
    size_t presize = _PyType_PreHeaderSize(tp);
    size_t size = _PyObject_VAR_SIZE(tp, nitems);
    op = (PyVarObject *)gc_alloc(tp, size, presize);
    if (op == NULL) {
        return NULL;
    }
    _PyObject_InitVar(op, tp, nitems);
    return op;
}

PyVarObject *
_PyObject_GC_NewVarUntracked(PyTypeObject *tp, Py_ssize_t nitems)
{
#ifdef _Py_NO_GC_HEAD
    if (nitems < 0) {
        PyErr_BadInternalCall();
        return NULL;
    }
    size_t presize = _PyType_PreHeaderSize(tp);
    size_t size = _PyObject_VAR_SIZE(tp, nitems);
    PyVarObject *op = (PyVarObject *)gc_alloc_ex(tp, size, presize, false);
    if (op == NULL) {
        return NULL;
    }
    _PyObject_InitVar(op, tp, nitems);
    ((PyObject *)op)->ob_gc_bits = _PyGC_BITS_UNCOUNTED;
    return op;
#else
    return _PyObject_GC_NewVar(tp, nitems);
#endif
}

PyObject *
PyUnstable_Object_GC_NewWithExtraData(PyTypeObject *tp, size_t extra_size)
{
    size_t presize = _PyType_PreHeaderSize(tp);
    size_t size = _PyObject_SIZE(tp) + extra_size;
    PyObject *op = gc_alloc(tp, size, presize);
    if (op == NULL) {
        return NULL;
    }
    memset((char *)op + sizeof(PyObject), 0, size - sizeof(PyObject));
    _PyObject_Init(op, tp);
    return op;
}

PyVarObject *
_PyObject_GC_Resize(PyVarObject *op, Py_ssize_t nitems)
{
    const size_t basicsize = _PyObject_VAR_SIZE(Py_TYPE(op), nitems);
    const size_t presize = _PyType_PreHeaderSize(Py_TYPE(op));
    _PyObject_ASSERT((PyObject *)op, !_PyObject_GC_IS_TRACKED(op));
    if (basicsize > (size_t)PY_SSIZE_T_MAX - presize) {
        return (PyVarObject *)PyErr_NoMemory();
    }
    char *mem = (char *)op - presize;
    mem = (char *)_PyObject_ReallocWithType(Py_TYPE(op), mem, presize + basicsize);
    if (mem == NULL) {
        return (PyVarObject *)PyErr_NoMemory();
    }
    op = (PyVarObject *) (mem + presize);
    Py_SET_SIZE(op, nitems);
    return op;
}

void
PyObject_GC_Del(void *op)
{
    size_t presize = _PyType_PreHeaderSize(Py_TYPE(op));
    if (_PyObject_GC_IS_TRACKED(op)) {
#ifdef _Py_NO_GC_HEAD
        _PyObject_GC_UNTRACK(op);
#else
        PyGC_Head *g = AS_GC(op);
        gc_list_remove(g);
        GCState *gcstate = get_gc_state();
        gcstate->heap_size--;
#endif
#ifdef Py_DEBUG
        PyObject *exc = PyErr_GetRaisedException();
        if (PyErr_WarnExplicitFormat(PyExc_ResourceWarning, "gc", 0,
                                     "gc", NULL,
                                     "Object of type %s is not untracked "
                                     "before destruction",
                                     Py_TYPE(op)->tp_name))
        {
            PyErr_FormatUnraisable("Exception ignored on object deallocation");
        }
        PyErr_SetRaisedException(exc);
#endif
    }
#ifdef _Py_NO_GC_HEAD
    if ((((PyObject *)op)->ob_gc_bits & _PyGC_BITS_UNCOUNTED) == 0) {
        GCState *gcstate = get_gc_state();
        if (gcstate->generations[0].count > 0) {
            gcstate->generations[0].count--;
        }
    }
#else
    GCState *gcstate = get_gc_state();
    if (gcstate->generations[0].count > 0) {
        gcstate->generations[0].count--;
    }
#endif
    PyObject_Free(((char *)op)-presize);
}

void
_PyObject_GC_DelUncounted(void *op)
{
    /* Container-freelist entries are already uncounted and bytes 0..7 hold the
     * freelist next pointer rather than ob_gc_bits, so free directly without
     * inspecting ob_gc_bits or touching generations[0].count. */
    size_t presize = _PyType_PreHeaderSize(Py_TYPE(op));
    PyObject_Free(((char *)op) - presize);
}

int
PyObject_GC_IsTracked(PyObject* obj)
{
    if (_PyObject_IS_GC(obj) && _PyObject_GC_IS_TRACKED(obj)) {
        return 1;
    }
    return 0;
}

int
PyObject_GC_IsFinalized(PyObject *obj)
{
    if (_PyObject_IS_GC(obj) && _PyGC_FINALIZED(obj)) {
         return 1;
    }
    return 0;
}

#ifndef _Py_NO_GC_HEAD
static int
visit_generation(gcvisitobjects_t callback, void *arg, struct gc_generation *gen)
{
    PyGC_Head *gc_list, *gc;
    gc_list = &gen->head;
    for (gc = GC_NEXT(gc_list); gc != gc_list; gc = GC_NEXT(gc)) {
        PyObject *op = FROM_GC(gc);
        Py_INCREF(op);
        int res = callback(op, arg);
        Py_DECREF(op);
        if (!res) {
            return -1;
        }
    }
    return 0;
}
#endif

void
PyUnstable_GC_VisitObjects(gcvisitobjects_t callback, void *arg)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    GCState *gcstate = &interp->gc;
    int original_state = gcstate->enabled;
    gcstate->enabled = 0;
#ifdef _Py_NO_GC_HEAD
    gc_objvec vec;
    gc_objvec_init(&vec);
    struct gc_collect_objs_args a = {
        .offset = 0,
        .vec = &vec,
        .target_gen = -2, // all tracked objects including frozen
        .exclude = NULL,
        .oom = false,
    };
    mi_py_gc_visit_t visit = {
        .page_visitor = collect_objs_page_visitor,
        .arg = &a,
        .gen_mask = 0,
    };
    if (gc_visit_heaps(interp, &visit, &a.offset) == 0 && !a.oom) {
        for (Py_ssize_t i = 0; i < vec.count; i++) {
            Py_INCREF(vec.items[i]);
        }
        bool stopped = false;
        for (Py_ssize_t i = 0; i < vec.count; i++) {
            if (!stopped && !callback(vec.items[i], arg)) {
                stopped = true;
            }
            Py_DECREF(vec.items[i]);
        }
    }
    gc_objvec_fini(&vec);
#else
    for (size_t i = 0; i < NUM_GENERATIONS; i++) {
        if (visit_generation(callback, arg, &gcstate->generations[i]) < 0) {
            goto done;
        }
    }
    visit_generation(callback, arg, &gcstate->permanent_generation);
done:
#endif
    gcstate->enabled = original_state;
}

#endif  // !Py_GIL_DISABLED
