/* Stable storage for exact coroutine objects, including their owned frame.
   All calls hold the GIL. The collector's normal object publication bitmap,
   header flags, dead records and lifecycle machinery remain authoritative.
   Descriptors contain allocator metadata, not managed references to payloads. */
#include "Python.h"
#include "pycore_gc_span.h"
#ifdef WITH_MIMALLOC
#include "pycore_gc.h"
#include "pycore_gc_trace.h"
#include "pycore_interp.h"
#include "pycore_mimalloc.h"
#include "pycore_pymem.h"
#include "pycore_pystate.h"
#include "pycore_tstate.h"

#include <stdlib.h>
#ifdef _Py_ADDRESS_SANITIZER
#  include <sanitizer/asan_interface.h>
#endif

#define SPAN_BYTES (64 * 1024)
#define SPAN_MAX_RAW 4096
#define SPAN_REDZONE _PyGC_SPAN_REDZONE
#define SPAN_MAX_SLOTS (SPAN_BYTES / (16 + 2 * SPAN_REDZONE))
#define SPAN_CLASSES (SPAN_MAX_RAW / 8)
#define SPAN_FREE_WORDS ((SPAN_MAX_SLOTS + MI_SIZE_BITS - 1) / MI_SIZE_BITS)

typedef struct gc_span gc_span;
typedef struct gc_span_state {
    PyInterpreterState *interp;
    gc_span *head;
    gc_span *available[2 * SPAN_CLASSES];
    uint64_t allocations, requested, retired, retired_bytes, backing_allocations;
#ifdef Py_DEBUG
    int fault;
    uint64_t failure[7]; // consumed point; before/after MARKED, SHALLOW, DEAD
#endif
} gc_span_state;

struct gc_span {
    gc_span_state *state;
    gc_span *next, *prev;
    gc_span *free_next, *free_prev;
    unsigned char *backing;
    size_t stride, offset, capacity, used, bucket, free_word, accounted;
    size_t free_bits[SPAN_FREE_WORDS];
    size_t quarantine_bits[SPAN_FREE_WORDS];
    /* Zero means a free slot. Nonzero is the raw requested extent, not the
       initialized-object bit. This also covers constructor reservations and
       quarantined storage after publication has been cleared. */
    uint16_t requested[SPAN_MAX_SLOTS];
};

/* Sorted by the real backing base, not an assumed 64 KiB alignment. C-heap
   metadata is not traversed by the collector; no payload address is cached
   in a conservatively scanned thread/interpreter structure. */
static gc_span **span_index;
static size_t span_count, span_capacity;

int
_PyGC_SpanSetFault(PyInterpreterState *interp, int point)
{
#ifdef Py_DEBUG
    gc_span_state *state = interp->gc.coroutine_spans;
    if (state != NULL && point >= 0 && point <= 7) {
        int previous = state->fault;
        state->fault = point;
        if (point != 0) {
            memset(state->failure, 0, sizeof(state->failure));
        }
        return previous;
    }
#endif
    return -1;
}

void
_PyGC_SpanFailure(PyInterpreterState *interp, uint64_t out[7])
{
    memset(out, 0, 7 * sizeof(*out));
#ifdef Py_DEBUG
    gc_span_state *state = interp->gc.coroutine_spans;
    if (state != NULL) {
        memcpy(out, state->failure, sizeof(state->failure));
    }
#endif
}

int
_PyGC_SpanFault(PyInterpreterState *interp, int point)
{
#ifdef Py_DEBUG
    gc_span_state *state = interp != NULL ? interp->gc.coroutine_spans : NULL;
    if (state != NULL && state->fault == point) {
        state->fault = 0;
        state->failure[0] = point;
        if (point == 5) {
            uint64_t stats[_PyGC_SPAN_STATS_COUNT];
            _PyGC_SpanStats(interp, stats);
            state->failure[1] = stats[21];
            state->failure[2] = stats[25];
            state->failure[3] = stats[22];
        }
        return 1;
    }
#endif
    return 0;
}

static void
span_available_remove(gc_span *s)
{
    if (s->free_prev != NULL) {
        s->free_prev->free_next = s->free_next;
    }
    else {
        assert(s->state->available[s->bucket] == s);
        s->state->available[s->bucket] = s->free_next;
    }
    if (s->free_next != NULL) {
        s->free_next->free_prev = s->free_prev;
    }
    s->free_prev = s->free_next = NULL;
}

static void
span_available_add(gc_span *s)
{
    s->free_next = s->state->available[s->bucket];
    if (s->free_next != NULL) {
        s->free_next->free_prev = s;
    }
    s->state->available[s->bucket] = s;
}

#ifdef Py_DEBUG
/* These bytes deliberately remain ASan redzones, including in quarantine. */
static void _Py_NO_SANITIZE_ADDRESS
span_check_guards(const gc_span *s, size_t slot)
{
    const unsigned char *base = s->backing + slot * s->stride;
    size_t size = s->requested[slot];
    for (size_t i = 0; i < s->stride; i++) {
        if ((i < SPAN_REDZONE || i >= SPAN_REDZONE + size)
            && base[i] != PYMEM_FORBIDDENBYTE)
        {
            Py_FatalError("coroutine span slot redzone overwritten");
        }
    }
}
#endif

static size_t
span_position(uintptr_t addr)
{
    size_t lo = 0, hi = span_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if ((uintptr_t)span_index[mid]->backing <= addr) {
            lo = mid + 1;
        }
        else {
            hi = mid;
        }
    }
    return lo;
}

static gc_span *
span_find(uintptr_t addr)
{
    if (span_count == 0
        || addr < (uintptr_t)span_index[0]->backing
        || addr >= (uintptr_t)span_index[span_count - 1]->backing + SPAN_BYTES)
    {
        return NULL;
    }
    size_t pos = span_position(addr);
    if (pos == 0) {
        return NULL;
    }
    gc_span *s = span_index[pos - 1];
    return addr - (uintptr_t)s->backing < SPAN_BYTES ? s : NULL;
}

int
_PyGC_SpanLookup(uintptr_t addr, _PyGCSpanInfo *info)
{
    gc_span *s = span_find(addr);
    if (s == NULL) {
        return 0;
    }
    size_t displacement = addr - (uintptr_t)s->backing;
    size_t slot = displacement / s->stride;
    size_t within = displacement % s->stride;
    if (slot >= s->capacity || within < SPAN_REDZONE
        || s->requested[slot] == 0
        || within - SPAN_REDZONE >= s->requested[slot])
    {
        return -1;
    }
    unsigned char *raw = s->backing + slot * s->stride + SPAN_REDZONE;
    *info = (_PyGCSpanInfo){s->state->interp, raw,
                          (PyObject *)(raw + s->offset), s->requested[slot]};
    return 1;
}

size_t
_PyGC_SpanRawSize(void *ptr)
{
    _PyGCSpanInfo info;
    int found = _PyGC_SpanLookup((uintptr_t)ptr, &info);
    if (found == 0) {
        return 0;
    }
    if (found < 0 || ptr != info.raw) {
        Py_FatalError("invalid coroutine span storage address");
    }
#ifdef Py_DEBUG
    gc_span *s = span_find((uintptr_t)ptr);
    span_check_guards(s, ((uintptr_t)ptr - (uintptr_t)s->backing) / s->stride);
#endif
    return info.size;
}

int
_PyGC_SpanTestSameBacking(void *left, void *right)
{
    _PyGCSpanInfo a, b;
    if (_PyGC_SpanLookup((uintptr_t)left, &a) != 1
        || _PyGC_SpanLookup((uintptr_t)right, &b) != 1
        || a.object != left || b.object != right || left == right)
    {
        return 0;
    }
    gc_span *s = span_find((uintptr_t)left);
    gc_span *t = span_find((uintptr_t)right);
    return s == t && s->offset == t->offset && a.size == b.size;
}

static int
span_index_reserve(void)
{
    if (span_count < span_capacity) {
        return 0;
    }
    size_t cap = span_capacity ? span_capacity * 2 : 16;
    if (cap < span_capacity || cap > SIZE_MAX / sizeof(*span_index)) {
        return -1;
    }
    gc_span **index = realloc(span_index, cap * sizeof(*index));
    if (index == NULL) {
        return -1;
    }
    span_index = index;
    span_capacity = cap;
    return 0;
}

void *
_PyGC_SpanAlloc(size_t size, size_t offset)
{
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)_PyThreadState_GET();
    if (size < sizeof(PyObject) || size > SPAN_MAX_RAW
        || (size & 7) != 0
        || offset > size - sizeof(PyObject) || ts == NULL
        || (offset != 0 && offset != 2 * sizeof(size_t))
        || ts->base.interp->gc.live == NULL
        || !_Py_IsMainInterpreter(ts->base.interp)
        || ts->mimalloc.current_object_heap == NULL
        || ts->mimalloc.heaps[_Py_MIMALLOC_HEAP_NOSCAN].thread_id
                                                        != _mi_thread_id())
    {
        return NULL;  // caller falls back to its ordinary GC-visible heap
    }
    PyInterpreterState *interp = ts->base.interp;
    if (_PyGC_SpanFault(interp, 1)) {
        return NULL;
    }
    gc_span_state *state = interp->gc.coroutine_spans;
    if (state == NULL) {
        state = calloc(1, sizeof(*state));
        if (state == NULL) {
            return NULL;
        }
        state->interp = interp;
        interp->gc.coroutine_spans = state;
    }
    size_t stride = ((size + 15) & ~(size_t)15) + 2 * SPAN_REDZONE;
    size_t bucket = size / 8 - 1
        + (offset != 0 ? SPAN_CLASSES : 0);
    gc_span *s = state->available[bucket];
    if (s == NULL) {
        if (_PyGC_SpanFault(interp, 4) || span_index_reserve() < 0) {
            return NULL;
        }
        s = _PyGC_SpanFault(interp, 2) ? NULL : calloc(1, sizeof(*s));
        if (s == NULL) {
            return NULL;
        }
        s->backing = _PyGC_SpanFault(interp, 3)
            ? NULL : _PyMem_NoScanMalloc(SPAN_BYTES);
        if (s->backing == NULL) {
            free(s);
            return NULL;
        }
        assert(_Py_IS_ALIGNED(s->backing, 16));
        s->state = state;
        s->stride = stride;
        s->offset = offset;
        s->bucket = bucket;
        s->accounted = mi_good_size(size) - MI_PADDING_SIZE;
        s->capacity = SPAN_BYTES / stride;
        assert(s->capacity <= SPAN_MAX_SLOTS);
        s->next = state->head;
        if (s->next != NULL) {
            s->next->prev = s;
        }
        state->head = s;
        for (size_t i = 0; i < s->capacity; i++) {
            s->free_bits[i / MI_SIZE_BITS] |= (size_t)1 << (i % MI_SIZE_BITS);
        }
        span_available_add(s);
        size_t pos = span_position((uintptr_t)s->backing);
        memmove(span_index + pos + 1, span_index + pos,
                (span_count - pos) * sizeof(*span_index));
        span_index[pos] = s;
        span_count++;
#ifdef Py_DEBUG
        state->backing_allocations++;
#endif
#ifdef _Py_ADDRESS_SANITIZER
        ASAN_POISON_MEMORY_REGION(s->backing, SPAN_BYTES);
#endif
    }
    while (s->free_bits[s->free_word] == 0) {
        s->free_word++;
    }
    size_t slot = s->free_word * MI_SIZE_BITS + mi_ctz(s->free_bits[s->free_word]);
    assert(slot < s->capacity);
    s->free_bits[s->free_word] &= ~((size_t)1 << (slot % MI_SIZE_BITS));
    s->requested[slot] = (uint16_t)size;
    s->used++;
    if (s->used == s->capacity) {
        span_available_remove(s);
    }
#ifdef Py_DEBUG
    state->allocations++;
    state->requested += size;
#endif
    void *raw = s->backing + slot * stride + SPAN_REDZONE;
#ifdef _Py_ADDRESS_SANITIZER
    ASAN_UNPOISON_MEMORY_REGION(s->backing + slot * stride, stride);
#endif
#ifdef Py_DEBUG
    memset(s->backing + slot * stride, PYMEM_FORBIDDENBYTE, stride);
#endif
#ifdef _Py_ADDRESS_SANITIZER
    ASAN_POISON_MEMORY_REGION(s->backing + slot * stride, stride);
    ASAN_UNPOISON_MEMORY_REGION(raw, size);
#endif
    return raw;
}

int
_PyGC_SpanFree(void *ptr)
{
    size_t size = _PyGC_SpanRawSize(ptr);
    if (size == 0) {
        return 0;
    }
    gc_span *s = span_find((uintptr_t)ptr);
    size_t slot = ((uintptr_t)ptr - (uintptr_t)s->backing) / s->stride;
    _PyGC_ObjectMapClear((PyObject *)((char *)ptr + s->offset));
#ifdef _Py_ADDRESS_SANITIZER
    /* Every entry, including quarantine OOM/release, owns this raw extent.
       Do not assume the caller has already unpoisoned it. */
    ASAN_UNPOISON_MEMORY_REGION(ptr, size);
#endif
    memset(ptr, PYMEM_DEADBYTE, size);
#ifdef _Py_ADDRESS_SANITIZER
    ASAN_POISON_MEMORY_REGION(ptr, size);
#endif
    if (s->used == s->capacity) {
        span_available_add(s);
    }
    s->requested[slot] = 0;
    size_t word = slot / MI_SIZE_BITS;
    s->free_bits[word] |= (size_t)1 << (slot % MI_SIZE_BITS);
    s->quarantine_bits[word] &= ~((size_t)1 << (slot % MI_SIZE_BITS));
    s->free_word = Py_MIN(s->free_word, word);
    s->used--;
#ifdef Py_DEBUG
    s->state->retired++;
    s->state->retired_bytes += size;
#endif
    if (s->used != 0) {
        return 1;
    }
    /* Retirement occurs at the existing final block-free boundary, after
       every lifecycle/dead-record consumer. No allocation can fail here. */
    gc_span_state *state = s->state;
    span_available_remove(s);
    if (s->prev != NULL) {
        s->prev->next = s->next;
    }
    else {
        state->head = s->next;
    }
    if (s->next != NULL) {
        s->next->prev = s->prev;
    }
    size_t pos = span_position((uintptr_t)s->backing) - 1;
    assert(span_index[pos] == s);
    memmove(span_index + pos, span_index + pos + 1,
            (span_count - pos - 1) * sizeof(*span_index));
    span_count--;
#ifdef _Py_ADDRESS_SANITIZER
    ASAN_UNPOISON_MEMORY_REGION(s->backing, SPAN_BYTES);
#endif
    _PyMem_NoScanFree(s->backing);
    free(s);
    if (state->interp == NULL && state->head == NULL) {
        free(state);
    }
    if (span_count == 0) {
        free(span_index);
        span_index = NULL;
        span_capacity = 0;
    }
    return 1;
}

void
_PyGC_SpanQuarantined(void *ptr)
{
    if (_PyGC_SpanRawSize(ptr) == 0) {
        return;
    }
    gc_span *s = span_find((uintptr_t)ptr);
    size_t slot = ((uintptr_t)ptr - (uintptr_t)s->backing) / s->stride;
    size_t bit = (size_t)1 << (slot % MI_SIZE_BITS);
    if (s->quarantine_bits[slot / MI_SIZE_BITS] & bit) {
        Py_FatalError("coroutine span slot quarantined twice");
    }
    s->quarantine_bits[slot / MI_SIZE_BITS] |= bit;
    _PyGC_ObjectMapClear((PyObject *)((char *)ptr + s->offset));
}

int
_PyGC_SpanVisit(PyInterpreterState *interp, _PyGCSpanVisit visit, void *arg)
{
    gc_span_state *state = interp->gc.coroutine_spans;
    for (gc_span *s = state != NULL ? state->head : NULL; s != NULL; s = s->next) {
        for (size_t word = 0; word * MI_SIZE_BITS < s->capacity; word++) {
            size_t remaining = s->capacity - word * MI_SIZE_BITS;
            size_t mask = remaining < MI_SIZE_BITS
                ? ((size_t)1 << remaining) - 1 : SIZE_MAX;
            size_t occupied = ~s->free_bits[word] & mask;
            while (occupied != 0) {
                size_t i = word * MI_SIZE_BITS + mi_ctz(occupied);
                occupied &= occupied - 1;
                assert(s->requested[i] != 0);
                void *raw = s->backing + i * s->stride + SPAN_REDZONE;
                if (!visit(raw, s->requested[i], s->offset, s->accounted, arg)) {
                    return -1;
                }
            }
        }
    }
    return 0;
}

void
_PyGC_SpanClearMarks(PyInterpreterState *interp)
{
    gc_span_state *state = interp->gc.coroutine_spans;
    for (gc_span *s = state != NULL ? state->head : NULL; s != NULL; s = s->next) {
        for (size_t i = 0; i < s->capacity; i++) {
            if (s->requested[i] == 0) {
                continue;
            }
            PyObject *op = (PyObject *)(s->backing + i * s->stride
                                       + SPAN_REDZONE + s->offset);
            if (_PyGC_IsHeapObject(op)) {
                op->ob_flags &= ~(_Py_GC_MARKED_FLAG | _Py_GC_SHALLOW_FLAG
                                  | _Py_GC_DEAD_FLAG);
            }
        }
    }
#ifdef Py_DEBUG
    if (state != NULL && state->failure[0] == 5) {
        uint64_t stats[_PyGC_SPAN_STATS_COUNT];
        _PyGC_SpanStats(interp, stats);
        state->failure[4] = stats[21];
        state->failure[5] = stats[25];
        state->failure[6] = stats[22];
    }
#endif
}

void
_PyGC_SpanClose(PyInterpreterState *interp)
{
    gc_span_state *state = interp->gc.coroutine_spans;
    interp->gc.coroutine_spans = NULL;
    if (state != NULL) {
        /* Remaining externally retained storage still has ownership/free
           dispatch after the interpreter's collector has closed. */
        state->interp = NULL;
        if (state->head == NULL) {
            free(state);
        }
    }
    if (span_count == 0) {
        free(span_index);
        span_index = NULL;
        span_capacity = 0;
    }
}

void
_PyGC_SpanStats(PyInterpreterState *interp,
                uint64_t out[_PyGC_SPAN_STATS_COUNT])
{
    memset(out, 0, _PyGC_SPAN_STATS_COUNT * sizeof(*out));
    gc_span_state *state = interp->gc.coroutine_spans;
    if (state == NULL) {
        return;
    }
    out[0] = state->allocations;
    out[1] = state->requested;
    out[2] = state->retired;
    out[3] = state->backing_allocations;
    out[6] = sizeof(*state);
    out[23] = state->retired_bytes;
    for (gc_span *s = state->head; s != NULL; s = s->next) {
        out[4]++;                         // current spans
        out[5] += SPAN_BYTES;              // requested backing, not RSS
        out[6] += sizeof(*s);              // descriptor bytes
        out[7] += s->capacity - s->used;    // reusable slots
        out[17] = out[17] == 0 ? s->stride : Py_MIN(out[17], s->stride);
        out[18] = Py_MAX(out[18], s->stride);
        out[19] += s->used * s->stride;
        for (size_t i = 0; i < s->capacity; i++) {
            if (s->requested[i] == 0) {
                continue;
            }
            out[8]++;                     // occupied, including unpublished/Q
            out[9] += s->requested[i];
            PyObject *op = (PyObject *)(s->backing + i * s->stride
                                       + SPAN_REDZONE + s->offset);
            out[24] += s->accounted;
            if (s->quarantine_bits[i / MI_SIZE_BITS]
                & ((size_t)1 << (i % MI_SIZE_BITS)))
            {
                out[13]++;
                out[14] += s->requested[i];
            }
            else if (_PyGC_IsHeapObject(op)) {
                out[10]++;
                out[12] += s->requested[i];
                out[21] += (op->ob_flags & _Py_GC_MARKED_FLAG) != 0;
                out[22] += (op->ob_flags & _Py_GC_DEAD_FLAG) != 0;
                out[25] += (op->ob_flags & _Py_GC_SHALLOW_FLAG) != 0;
            }
            else {
                out[15]++;
                out[16] += s->requested[i];
            }
        }
    }
    out[11] = span_capacity * sizeof(*span_index); // process-wide index bytes
    out[20] = out[5] - out[9];
}

/* Headerless reservation/retirement witness. It runs no Python code and
   cannot collect while unpublished reservations are in its C array. */
int
_PyGC_SpanTestStorage(void)
{
    void *slots[4] = {NULL, NULL, NULL, NULL};
    int result = 0;
    _PyGCSpanInfo info;
    const size_t size = 16;
    if ((size_t)PyCoro_Type.tp_basicsize <= size) {
        return -9;
    }
    for (int i = 0; i < 3; i++) {
        slots[i] = _PyGC_SpanAlloc(size, 0);
        if (slots[i] == NULL) {
            goto done;
        }
    }
    /* This private reservation class cannot hold a real coroutine. The
       keeper proves the old address is free before any possible reuse. */
    if (span_find((uintptr_t)slots[1]) != span_find((uintptr_t)slots[2])) {
        result = -1;
        goto done;
    }
    uintptr_t raw = (uintptr_t)slots[1];
    if (_PyGC_SpanLookup(raw + size - 1, &info) != 1 || info.raw != slots[1]
        || _PyGC_IsHeapObject(info.object)
        || _PyGC_SpanLookup(raw - 1, &info) != -1
        || _PyGC_SpanLookup(raw + size, &info) != -1)
    {
        result = -2;
        goto done;
    }
    (void)_PyGC_SpanFree(slots[1]);
    slots[1] = NULL;
    if (_PyGC_SpanLookup(raw, &info) != -1) {
        result = -3;
        goto done;
    }
    slots[1] = _PyGC_SpanAlloc(size, 0);
    if ((uintptr_t)slots[1] != raw) {
        result = -4;
        goto done;
    }
    slots[3] = _PyGC_SpanAlloc(256, 2 * sizeof(size_t));
    if (slots[3] == NULL) {
        goto done;
    }
    if (_PyGC_SpanLookup((uintptr_t)slots[3] + 2 * sizeof(size_t), &info) != 1
        || info.object != (PyObject *)((char *)slots[3] + 2 * sizeof(size_t))
        || _PyGC_IsHeapObject(info.object))
    {
        result = -5;
        goto done;
    }
#ifdef Py_DEBUG
    PyInterpreterState *interp = _PyInterpreterState_GET();
    gc_span_state *state = interp->gc.coroutine_spans;
    size_t bucket = (sizeof(PyObject) + 7) / 8 - 1;
    while (bucket < SPAN_CLASSES && state->available[bucket] != NULL) {
        bucket++;
    }
    if (bucket == SPAN_CLASSES) {
        result = -6;  // missing fresh-class witness, never a silent pass
        goto done;
    }
    for (int point = 2; point <= 4; point++) {
        (void)_PyGC_SpanSetFault(interp, point);
        void *p = _PyGC_SpanAlloc((bucket + 1) * 8, 0);
        if (p != NULL) {
            (void)_PyGC_SpanFree(p);
            result = -7;
            goto done;
        }
        if (state->fault != 0 || state->failure[0] != (uint64_t)point) {
            result = -8;
            goto done;
        }
    }
#endif
    result = 1;
done:
    for (int i = 0; i < 4; i++) {
        if (slots[i] != NULL) {
            (void)_PyGC_SpanFree(slots[i]);
        }
    }
    return result;
}

int
_PyGC_SpanTestCollectWithRoute(void)
{
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)_PyThreadState_GET();
    struct _mimalloc_thread_state *m = &ts->mimalloc;
    mi_heap_t *heap = m->current_object_heap;
    int previous = m->coroutine_span_route;
    m->current_object_heap = &m->heaps[_Py_MIMALLOC_HEAP_GC];
    m->coroutine_span_route = 1;
    /* Keep the hidden collector entry in the core, across the test-module
       boundary, while automatic collection remains disabled. */
    Py_ssize_t collected = _PyGC_Collect(
        _PyThreadState_GET(), NUM_GENERATIONS - 1, _Py_GC_REASON_MANUAL);
    int restored = m->coroutine_span_route == 1;
    m->coroutine_span_route = previous;
    m->current_object_heap = heap;
    if (collected == -1 && PyErr_Occurred()) {
        return -1;
    }
    if (!restored) {
        PyErr_SetString(PyExc_AssertionError, "typed route was not restored");
        return -1;
    }
    return 0;
}

Py_NO_INLINE int
_PyGC_SpanTestPartialFailure(void)
{
#ifdef Py_DEBUG
    /* A real published-but-untracked constructor prefix. Only this opaque
       C frame holds it, so the conservative path must mark it SHALLOW. No
       generator deallocator may inspect its unfinished payload. */
    PyObject *volatile partial = (PyObject *)_PyObject_GC_NewVar(&PyCoro_Type, 32);
    if (partial == NULL) {
        return 0;
    }
    _PyGCSpanInfo info;
    if (_PyGC_SpanLookup((uintptr_t)partial, &info) != 1) {
        PyObject_GC_Del(partial);
        return 0;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    (void)_PyGC_SpanSetFault(interp, 5);
    /* The constructor fixture disables automatic GC; this is a manual pass. */
    Py_ssize_t collected = _PyGC_Collect(
        _PyThreadState_GET(), NUM_GENERATIONS - 1, _Py_GC_REASON_MANUAL);
    uint64_t out[7];
    _PyGC_SpanFailure(interp, out);
    (void)_PyGC_SpanSetFault(interp, 0);
    if (collected == -1 && PyErr_Occurred()) {
        PyObject_GC_Del(partial);
        return -1;
    }
    int ok = out[0] == 5 && out[1] > 0 && out[2] > 0
        && out[4] == 0 && out[5] == 0 && out[6] == 0
        && !(partial->ob_flags & (_Py_GC_MARKED_FLAG | _Py_GC_SHALLOW_FLAG
                                  | _Py_GC_DEAD_FLAG));
    PyObject_GC_Del(partial);
    return ok ? 1 : -1;
#else
    return 0;
#endif
}

int
_PyGC_SpanTestQuarantine(int fail, uintptr_t *address)
{
#ifdef Py_DEBUG
    PyThreadState *ts = _PyThreadState_GET();
    int extra;
    if (_PyGC_TraceGetVerifyMode(ts->interp, &extra) != 2) {
        return 0;
    }
    void *raw = _PyGC_SpanAlloc(256, 0);
    if (raw == NULL) {
        return 0;
    }
    *address = (uintptr_t)raw;
    PyThreadState *previous = _PyGC_quarantine_tstate;
    _PyGC_quarantine_tstate = ts;
    if (fail) {
        (void)_PyGC_SpanSetFault(ts->interp, 6);
    }
    _PyGC_Quarantine(raw);
    _PyGC_quarantine_tstate = previous;
    _PyGCSpanInfo info;
    int found = _PyGC_SpanLookup((uintptr_t)raw, &info);
    if (fail) {
        uint64_t out[7];
        _PyGC_SpanFailure(ts->interp, out);
        return found != 1 && out[0] == 6 ? 1 : -1;
    }
    /* The ordinary quarantine receipt owns it until quarantine_release;
       freeing here would leave that receipt naming retired storage. */
    return found == 1 && !_PyGC_IsHeapObject(info.object) ? 1 : -1;
#else
    return 0;
#endif
}

int
_PyGC_SpanAddressState(uintptr_t address)
{
    _PyGCSpanInfo info;
    int found = _PyGC_SpanLookup(address, &info);
    if (found != 1) {
        return found;
    }
    gc_span *s = span_find(address);
    size_t slot = (address - (uintptr_t)s->backing) / s->stride;
    if (s->quarantine_bits[slot / MI_SIZE_BITS]
        & ((size_t)1 << (slot % MI_SIZE_BITS)))
    {
        return 3;
    }
    return _PyGC_IsHeapObject(info.object) ? 2 : 1;
}

int _Py_NO_SANITIZE_ADDRESS
_PyGC_SpanTestInvalid(PyObject *op, int guard)
{
    _PyGCSpanInfo info;
    if (_PyGC_SpanLookup((uintptr_t)op, &info) != 1 || info.object != op) {
        return 0;
    }
    if (guard) {
#ifdef Py_DEBUG
        ((unsigned char *)info.raw)[-1] = 0;
        (void)_PyGC_SpanFree(info.raw);
#endif
    }
    else {
        (void)_PyGC_SpanFree((char *)info.raw + 1);
    }
    return -1;
}
#else
int _PyGC_SpanKnownAllocator(void) { return 0; }
int _PyGC_SpanLookup(uintptr_t addr, _PyGCSpanInfo *info) { return 0; }
void *_PyGC_SpanAlloc(size_t size, size_t offset) { return NULL; }
int _PyGC_SpanFree(void *ptr) { return 0; }
size_t _PyGC_SpanRawSize(void *ptr) { return 0; }
void _PyGC_SpanQuarantined(void *ptr) { }
int _PyGC_SpanVisit(PyInterpreterState *i, _PyGCSpanVisit v, void *a) { return 0; }
void _PyGC_SpanClose(PyInterpreterState *interp) { }
void _PyGC_SpanStats(PyInterpreterState *i, uint64_t out[_PyGC_SPAN_STATS_COUNT])
{ memset(out, 0, _PyGC_SPAN_STATS_COUNT * sizeof(*out)); }
int _PyGC_SpanSetFault(PyInterpreterState *i, int p) { return -1; }
void _PyGC_SpanFailure(PyInterpreterState *i, uint64_t out[7])
{ memset(out, 0, 7 * sizeof(*out)); }
int _PyGC_SpanFault(PyInterpreterState *i, int p) { return 0; }
void _PyGC_SpanClearMarks(PyInterpreterState *i) { }
int _PyGC_SpanTestStorage(void) { return 0; }
int _PyGC_SpanTestRealloc(void) { return 0; }
int _PyGC_SpanTestSameBacking(void *a, void *b) { return 0; }
int _PyGC_SpanTestCollectWithRoute(void) { return 0; }
int _PyGC_SpanTestPartialFailure(void) { return 0; }
int _PyGC_SpanTestQuarantine(int f, uintptr_t *p) { return 0; }
int _PyGC_SpanAddressState(uintptr_t p) { return 0; }
int _PyGC_SpanTestInvalid(PyObject *o, int g) { return 0; }
#endif
