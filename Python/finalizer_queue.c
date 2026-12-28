/* The finalizer queue: the per-thread FIFO of the Python that deallocations
 * would run (pycore_finalizer_queue.h; pyjit/design/jit.md, section 2.5). */

#include "Python.h"
#include "pycore_ceval.h"         // _Py_set_eval_breaker_bit()
#include "pycore_finalizer_queue.h"
#include "pycore_gc.h"            // _PyGC_FINALIZED()
#include "pycore_honesty.h"       // _PyHonesty_NARROW()
#include "pycore_interp.h"        // _PyInterpreterState_GetFinalizing()
#include "pycore_object.h"        // _PyObject_ResurrectStart()
#include "pycore_pyerrors.h"      // _PyErr_GetRaisedException()
#include "pycore_pystate.h"       // _PyThreadState_GET(), _Py_RecursionLimit_GetMargin()
#include "pycore_runtime.h"       // _PyRuntime
#include "pycore_weakref.h"       // PyWeakReference

#define INITIAL_SIZE 16
#define RESERVE_SIZE _PyFinalizerQueue_RESERVE_SIZE

static inline _PyFinalizerQueue *
queue_of(PyThreadState *tstate)
{
    return &((_PyThreadStateImpl *)tstate)->finalizers;
}

/* Report an exception that an entry left set, as PyObject_CallFinalizer()'s
 * callers and the collector expect a finalizer to have done itself */
static void
report_left_exception(PyThreadState *tstate, const char *what, PyObject *obj)
{
    if (_PyErr_Occurred(tstate)) {
        PyErr_FormatUnraisable("Exception ignored while %s %R", what, obj);
    }
}

/* Object whose PyRefTracer_DESTROY was already emitted by py_dealloc_invoke()
 * immediately before invoking (*tp_dealloc)(op) on this OS thread.
 * _PyFinalizerQueue_PushDying() and _PyFinalizerQueue_PushDyingCall() check
 * this so an extension tp_dealloc that unexpectedly defers finalization never
 * emits a second DESTROY. */
static _Py_thread_local PyObject *tracked_in_dealloc;

PyObject *
_PyFinalizerQueue_SwapTrackedInDealloc(PyObject *op)
{
    PyObject *prev = tracked_in_dealloc;
    tracked_in_dealloc = op;
    return prev;
}

/* Markers stored in _PyFinalizerEntry.fn for _PyFinalizer_FINALIZE entries
 * queued from _PyFinalizerQueue_PushDying(), distinguishing them from cyclic
 * GC entries queued via _PyFinalizerQueue_PushFinalize() (fn == NULL, which
 * have not entered _Py_Dealloc yet):
 *   - dying_finalizer_marker: PyRefTracer_DESTROY was deferred in
 *     py_dealloc_invoke() and must fire once run_finalize() confirms the
 *     object was not rescued.
 *   - dying_finalizer_tracked_marker: PyRefTracer_DESTROY already fired
 *     before (*tp_dealloc)(op) (e.g. a C extension tp_dealloc calling
 *     PyObject_CallFinalizerFromDealloc()), so run_finalize() must not emit a
 *     second DESTROY. */
static void
dying_finalizer_marker(PyObject *Py_UNUSED(a), PyObject *Py_UNUSED(b))
{
    Py_UNREACHABLE();
}

static void
dying_finalizer_tracked_marker(PyObject *Py_UNUSED(a), PyObject *Py_UNUSED(b))
{
    Py_UNREACHABLE();
}

/* Sentinels stored in _PyFinalizerEntry.b for _PyFinalizer_CALL entries
 * queued from _PyFinalizerQueue_PushDyingCall(), so run_entry() passes NULL
 * as the second argument and drops e->a via release_finalized().
 * DYING_CALL_MARKER indicates PyRefTracer_DESTROY was deferred in py_dealloc()
 * and must fire once run_entry() confirms the object was not rescued;
 * DYING_CALL_TRACKED_MARKER indicates DESTROY already fired earlier (e.g. a
 * type with both tp_finalize and legacy tp_del where PushDyingCall ran inside
 * release_finalized()). */
_Alignas(PyObject) static unsigned char dying_call_sentinel;
_Alignas(PyObject) static unsigned char dying_call_tracked_sentinel;
#define DYING_CALL_MARKER ((PyObject *)&dying_call_sentinel)
#define DYING_CALL_TRACKED_MARKER ((PyObject *)&dying_call_tracked_sentinel)

static inline bool
is_dying_call_marker(PyObject *b)
{
    return b == DYING_CALL_MARKER || b == DYING_CALL_TRACKED_MARKER;
}

/* Drop the reference of op's finalize entry, after its finalizer ran or in
 * place of running it.  The deallocator that may run goes on without
 * queueing again: a GC object is marked finalized before its finalizer
 * runs, and an object without a GC header is the one being released. */
static void
release_finalized(PyThreadState *tstate, PyObject *op)
{
    _PyFinalizerQueue *q = queue_of(tstate);
    PyObject *prev = q->releasing;
    q->releasing = op;
    Py_DECREF(op);
    q->releasing = prev;
}

/* A finalizer runs at most once per GC object: the flag is set before the
 * call (upstream sets it after), so a deallocation that the finalizer
 * causes does not queue the object again.  Only entries queued from
 * _PyFinalizerQueue_PushDying() (from_dealloc == true) emit the deferred
 * PyRefTracer_DESTROY (once rescue is ruled out) and use release_finalized();
 * cyclic-GC entries from _PyFinalizerQueue_PushFinalize() have not yet
 * entered _Py_Dealloc() and already have _PyGC_FINALIZED set. */
static void
run_finalize(PyThreadState *tstate, PyObject *op,
             bool from_dealloc, bool needs_destroy_track)
{
    if (from_dealloc) {
        if (_Py_IsImmortal(op) || Py_REFCNT(op) > 1) {
            /* Rescued while waiting in the queue (e.g. via a weakref or
             * gc.get_objects() in an earlier finalizer): leave op unfinalized,
             * do not emit PyRefTracer_DESTROY, and drop only the queue's own
             * reference. */
            Py_DECREF(op);
            return;
        }
        if (needs_destroy_track) {
            _PyReftracerTrack(op, PyRefTracer_DESTROY);
        }
    }
    PyTypeObject *tp = Py_TYPE(op);
    destructor finalize = tp->tp_finalize;
    if (finalize != NULL) {
        if (!_PyType_IS_GC(tp)) {
            finalize(op);
        }
        else if (!_PyGC_FINALIZED(op)) {
            _PyGC_SET_FINALIZED(op);
            finalize(op);
        }
        report_left_exception(tstate, "finalizing", op);
    }
    if (from_dealloc) {
        release_finalized(tstate, op);
    }
    else {
        assert(_PyType_IS_GC(Py_TYPE(op)));
        Py_DECREF(op);
    }
}

static void
run_callback(PyObject *ref, PyObject *callback)
{
    PyObject *res = PyObject_CallOneArg(callback, ref);
    if (res == NULL) {
        PyErr_FormatUnraisable("Exception ignored while "
                               "calling weakref callback %R", callback);
    }
    else {
        Py_DECREF(res);
    }
    Py_DECREF(ref);
    Py_DECREF(callback);
}

static void
run_entry(PyThreadState *tstate, _PyFinalizerEntry *e)
{
    _PyHonesty_CHECK(_PyHonesty_PYTHON, "the finalizer drain");
    switch (e->kind) {
    case _PyFinalizer_FINALIZE:
        run_finalize(tstate, e->a,
                     e->fn == dying_finalizer_marker ||
                     e->fn == dying_finalizer_tracked_marker,
                     e->fn == dying_finalizer_marker);
        return;
    case _PyFinalizer_CALLBACK:
        run_callback(e->a, e->b);
        return;
    case _PyFinalizer_CALL:
        if (is_dying_call_marker(e->b)) {
            if (_Py_IsImmortal(e->a) || Py_REFCNT(e->a) > 1) {
                /* Rescued while waiting in the queue: skip the deferred
                 * deallocator call, do not emit PyRefTracer_DESTROY, and drop
                 * only the queue's own reference. */
                Py_DECREF(e->a);
                return;
            }
            if (e->b == DYING_CALL_MARKER) {
                _PyReftracerTrack(e->a, PyRefTracer_DESTROY);
            }
            e->fn(e->a, NULL);
            if (PyErr_Occurred()) {
                PyErr_FormatUnraisable("Exception ignored in a deferred "
                                       "deallocator call");
            }
            release_finalized(tstate, e->a);
            return;
        }
        e->fn(e->a, e->b);
        if (PyErr_Occurred()) {
            PyErr_FormatUnraisable("Exception ignored in a deferred "
                                   "deallocator call");
        }
        Py_XDECREF(e->a);
        Py_XDECREF(e->b);
        return;
    }
    Py_UNREACHABLE();
}

/* Run one entry where it was made.  Only where Python may run: the thread
 * has no thread state, so none of its frames runs, or the collector or a
 * thread state's hand-off, at a safe point, has no room to store it. */
static void
run_inline(PyThreadState *tstate, _PyFinalizerEntry *e)
{
    assert(tstate != NULL ||
           (e->kind != _PyFinalizer_FINALIZE &&
            !(e->kind == _PyFinalizer_CALL && is_dying_call_marker(e->b))));
    PyObject *exc = PyErr_GetRaisedException();
    run_entry(tstate, e);
    PyErr_SetRaisedException(exc);
}

static int
grow(_PyFinalizerQueue *q)
{
    Py_ssize_t size = q->size == 0 ? INITIAL_SIZE : q->size * 2;
    if (size > PY_SSIZE_T_MAX / (Py_ssize_t)sizeof(_PyFinalizerEntry)) {
        return -1;
    }
    _PyFinalizerEntry *items = PyMem_RawRealloc(
        q->items, size * sizeof(_PyFinalizerEntry));
    if (items == NULL) {
        return -1;
    }
    q->items = items;
    q->size = size;
    return 0;
}

/* Room in the array for one more entry, or -1 */
static int
reserve(_PyFinalizerQueue *q)
{
    if (q->length >= q->limit) {
        return -1;
    }
    return q->length < q->size ? 0 : grow(q);
}

static inline void
note_pending(PyThreadState *tstate, _PyFinalizerQueue *q)
{
    if (q->count++ == 0) {
        _Py_set_eval_breaker_bit(tstate, _PY_FINALIZERS_PENDING_BIT);
    }
}

/* Store e in the array, which has room */
static void
store(PyThreadState *tstate, _PyFinalizerQueue *q, _PyFinalizerEntry e)
{
    e.state = _PyFinalizer_WAITING;
    q->items[q->length++] = e;
    note_pending(tstate, q);
}

/* An entry that has no link of its own and that the array has no room for
 * goes to the reserve.  When the reserve is full too, the entry is lost: it
 * keeps its references for good and never runs, and the next drain reports
 * the count (report_lost()).  Only under memory exhaustion. */
static void
store_reserved_or_lose(PyThreadState *tstate, _PyFinalizerQueue *q,
                       _PyFinalizerEntry e)
{
    if (q->reserve != NULL && q->reserve_tail == RESERVE_SIZE &&
        q->reserve_head > 0)
    {
        Py_ssize_t n = q->reserve_tail - q->reserve_head;
        memmove(q->reserve, q->reserve + q->reserve_head, n * sizeof(e));
        q->reserve_head = 0;
        q->reserve_tail = n;
    }
    if (q->reserve != NULL && q->reserve_tail < RESERVE_SIZE) {
        e.state = _PyFinalizer_WAITING;
        q->reserve[q->reserve_tail++] = e;
    }
    else {
        q->lost++;
    }
    note_pending(tstate, q);
}

static int
unreserve(_PyFinalizerQueue *q, _PyFinalizerEntry *e)
{
    if (q->reserve_head == q->reserve_tail) {
        return 0;
    }
    *e = q->reserve[q->reserve_head++];
    if (q->reserve_head == q->reserve_tail) {
        q->reserve_head = q->reserve_tail = 0;
    }
    return 1;
}

/* The spill: where an entry goes when the array has no room for it and
 * cannot grow.  No entry runs inside the release that made it, so the
 * entries that a release makes most (a dying object's finalizer, a weakref
 * callback) link through their own objects and need no memory:
 *
 *   a dying GC object, through the pointer bits of its GC header's prev
 *   word (_PyGC_PREV_MASK), while it is untracked: the flag bits stay;
 *
 *   a cleared weak reference, through wr_next, which clearing emptied; its
 *   callback waits in wr_callback.
 *
 * A drain runs the spill after the array.  The order between the two is
 * not FIFO; an object's finalize entry still precedes its callbacks, which
 * only its release, after the finalizer, queues. */

#if !defined(Py_GIL_DISABLED) && !defined(_Py_NO_GC_HEAD)
static inline PyObject *
dying_next(PyObject *op)
{
    return (PyObject *)(_Py_AS_GC(op)->_gc_prev & _PyGC_PREV_MASK);
}

static inline void
set_dying_next(PyObject *op, PyObject *next)
{
    PyGC_Head *gc = _Py_AS_GC(op);
    assert(((uintptr_t)next & ~_PyGC_PREV_MASK) == 0);
    gc->_gc_prev = (gc->_gc_prev & ~_PyGC_PREV_MASK) | (uintptr_t)next;
}

/* op is resurrected, and the spill holds its count */
static void
spill_dying(PyThreadState *tstate, _PyFinalizerQueue *q, PyObject *op,
            bool already_tracked)
{
    _PyObject_GC_UNTRACK(op);
    set_dying_next(op, NULL);
    PyObject **head = already_tracked ? &q->dying_tracked_head : &q->dying_head;
    PyObject **tail = already_tracked ? &q->dying_tracked_tail : &q->dying_tail;
    if (*tail == NULL) {
        *head = op;
    }
    else {
        set_dying_next(*tail, op);
    }
    *tail = op;
    note_pending(tstate, q);
}

static PyObject *
unspill_dying(_PyFinalizerQueue *q, bool *already_tracked)
{
    PyObject *op = q->dying_head;
    if (op != NULL) {
        q->dying_head = dying_next(op);
        if (q->dying_head == NULL) {
            q->dying_tail = NULL;
        }
        set_dying_next(op, NULL);
        _PyObject_GC_TRACK(op);
        *already_tracked = false;
        return op;
    }
    op = q->dying_tracked_head;
    if (op != NULL) {
        q->dying_tracked_head = dying_next(op);
        if (q->dying_tracked_head == NULL) {
            q->dying_tracked_tail = NULL;
        }
        set_dying_next(op, NULL);
        _PyObject_GC_TRACK(op);
        *already_tracked = true;
        return op;
    }
    return NULL;
}
#elif !defined(Py_GIL_DISABLED) && defined(_Py_NO_GC_HEAD)
/* Headerless GC has no per-object PyGC_Head._gc_prev pointer word to chain
 * spilled dying objects. Instead, mark each untracked dying GC object in-place
 * with _PyGC_BITS_FINALIZER_SPILL (and _PyGC_BITS_FINALIZER_SPILL_TRACKED when
 * PyRefTracer_DESTROY already fired in py_dealloc_invoke()) with zero heap
 * allocation (ob_refcnt remains 1) and use q->dying_head as a non-NULL dirty
 * flag so _PyFinalizerQueue_Drain() and _PyFinalizerQueue_Visit() scan
 * mimalloc GC heaps only when spilled dying objects exist. */
static inline int
has_spilled_dying(const _PyFinalizerQueue *q)
{
    return q->dying_head != NULL;
}

static inline void
set_has_spilled_dying(_PyFinalizerQueue *q, int flag)
{
    q->dying_head = flag ? (PyObject *)(uintptr_t)1 : NULL;
}

static void
spill_dying(PyThreadState *tstate, _PyFinalizerQueue *q, PyObject *op,
            bool already_tracked)
{
    _PyObject_GC_UNTRACK(op);
    uint8_t bits = _PyGC_BITS_FINALIZER_SPILL;
    if (already_tracked) {
        bits |= _PyGC_BITS_FINALIZER_SPILL_TRACKED;
    }
    op->ob_gc_bits |= bits;
    set_has_spilled_dying(q, 1);
    note_pending(tstate, q);
}
#endif

static inline PyWeakReference *
as_ref(PyObject *ref)
{
    return (PyWeakReference *)ref;
}

/* Steals ref and callback */
static void
spill_callback(PyThreadState *tstate, _PyFinalizerQueue *q, PyObject *ref,
               PyObject *callback)
{
    PyWeakReference *wr = as_ref(ref);
    assert(wr->wr_object == Py_None && wr->wr_callback == NULL);
    assert(wr->wr_next == NULL && wr->wr_prev == NULL);
    wr->wr_callback = callback;
    if (q->callbacks_tail == NULL) {
        q->callbacks_head = ref;
    }
    else {
        as_ref(q->callbacks_tail)->wr_next = wr;
    }
    q->callbacks_tail = ref;
    note_pending(tstate, q);
}

/* Take the next entry of the reserve, else of the spill */
static int
take_set_aside(PyThreadState *tstate, _PyFinalizerQueue *q,
               _PyFinalizerEntry *e)
{
    if (unreserve(q, e)) {
        return 1;
    }
#if !defined(Py_GIL_DISABLED) && !defined(_Py_NO_GC_HEAD)
    bool already_tracked = false;
    PyObject *op = unspill_dying(q, &already_tracked);
    if (op != NULL) {
        *e = (_PyFinalizerEntry){
            .kind = _PyFinalizer_FINALIZE,
            .fn = already_tracked
                ? dying_finalizer_tracked_marker
                : dying_finalizer_marker,
            .a = op,
        };
        return 1;
    }
#elif !defined(Py_GIL_DISABLED) && defined(_Py_NO_GC_HEAD)
    if (has_spilled_dying(q)) {
        PyObject *buf[RESERVE_SIZE];
        uint8_t tracked_buf[RESERVE_SIZE];
        Py_ssize_t cap = (q->reserve != NULL) ? RESERVE_SIZE : 1;
        Py_ssize_t n = _PyGC_TakeSpilledFinalizers(tstate->interp, buf,
                                                   tracked_buf, cap);
        if (n < cap) {
            set_has_spilled_dying(q, 0);
        }
        if (n > 0) {
            if (n > 1) {
                assert(q->reserve != NULL);
                assert(q->reserve_head == 0 && q->reserve_tail == 0);
                for (Py_ssize_t i = 1; i < n; i++) {
                    q->reserve[q->reserve_tail++] = (_PyFinalizerEntry){
                        .kind = _PyFinalizer_FINALIZE,
                        .state = _PyFinalizer_WAITING,
                        .fn = tracked_buf[i]
                            ? dying_finalizer_tracked_marker
                            : dying_finalizer_marker,
                        .a = buf[i],
                    };
                }
            }
            *e = (_PyFinalizerEntry){
                .kind = _PyFinalizer_FINALIZE,
                .fn = tracked_buf[0]
                    ? dying_finalizer_tracked_marker
                    : dying_finalizer_marker,
                .a = buf[0],
            };
            return 1;
        }
    }
#endif
    PyObject *ref = q->callbacks_head;
    if (ref != NULL) {
        PyWeakReference *wr = as_ref(ref);
        q->callbacks_head = (PyObject *)wr->wr_next;
        if (q->callbacks_head == NULL) {
            q->callbacks_tail = NULL;
        }
        wr->wr_next = NULL;
        *e = (_PyFinalizerEntry){.kind = _PyFinalizer_CALLBACK, .a = ref,
                                 .b = wr->wr_callback};
        wr->wr_callback = NULL;
        return 1;
    }
    return 0;
}

static inline int
spilled(_PyFinalizerQueue *q)
{
    return q->reserve_head != q->reserve_tail ||
           q->dying_head != NULL ||
#if !defined(Py_GIL_DISABLED) && !defined(_Py_NO_GC_HEAD)
           q->dying_tracked_head != NULL ||
#endif
           q->callbacks_head != NULL;
}

/* Return true when tstate is inside C interpreter shutdown teardown and it is
 * safe to run finalizers/callbacks synchronously right inside the release
 * (matching upstream CPython's exact synchronous ordering across *_Fini(),
 * finalize_modules(), and interpreter_clear()).
 *
 * Preconditions:
 *  - interpreter is finalizing (_PyInterpreterState_GetFinalizing or
 *    clearing_immortals) — after make_pre_finalization_calls() has completed;
 *  - tstate is the current thread state and not yet marked cleared;
 *  - no Python/JIT frame or eval activation is on the stack;
 *  - cyclic GC is not actively collecting;
 *  - no drain is already active on this queue (nested pushes enqueue and are
 *    drained iteratively in O(1) C stack);
 *  - C stack has safe recursion margin above c_stack_soft_limit. */
static inline bool
can_run_sync_during_shutdown(PyThreadState *tstate, _PyFinalizerQueue *q)
{
    if (tstate == NULL || tstate->interp == NULL) {
        return false;
    }
    PyInterpreterState *interp = tstate->interp;
    if (!Py_UNLIKELY(_PyInterpreterState_GetFinalizing(interp) != NULL ||
                     interp->clearing_immortals))
    {
        return false;
    }
    if (tstate != _PyThreadState_GET() || tstate->_status.cleared) {
        return false;
    }
    if (interp->gc.collecting) {
        return false;
    }
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    if (q->sync_teardown_active) {
        if (q->draining != q->sync_teardown_draining ||
            q->releasing != q->sync_teardown_releasing ||
            tstate->current_frame != q->sync_teardown_frame ||
            impl->eval_activation != q->sync_teardown_activation)
        {
            return false;
        }
    }
    else {
        if (q->draining > 0 || q->releasing != NULL) {
            return false;
        }
        if ((tstate->current_frame != NULL &&
             tstate->current_frame != tstate->base_frame) ||
            impl->eval_activation != NULL)
        {
            return false;
        }
    }
    if (_Py_RecursionLimit_GetMargin(tstate) < 2) {
        return false;
    }
    return true;
}

_PyFinalizerSyncTeardownScope
_PyFinalizerQueue_EnterSyncTeardown(PyThreadState *tstate)
{
    _PyFinalizerSyncTeardownScope saved = {NULL, NULL, 0, NULL, 0};
    if (tstate == NULL) {
        return saved;
    }
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    _PyFinalizerQueue *q = &impl->finalizers;
    saved.prev_frame = q->sync_teardown_frame;
    saved.prev_activation = q->sync_teardown_activation;
    saved.prev_active = q->sync_teardown_active;
    saved.prev_releasing = q->sync_teardown_releasing;
    saved.prev_draining = q->sync_teardown_draining;
    q->sync_teardown_frame = tstate->current_frame;
    q->sync_teardown_activation = impl->eval_activation;
    q->sync_teardown_releasing = q->releasing;
    q->sync_teardown_draining = q->draining;
    q->sync_teardown_active = 1;
    return saved;
}

void
_PyFinalizerQueue_LeaveSyncTeardown(PyThreadState *tstate,
                                    _PyFinalizerSyncTeardownScope scope)
{
    if (tstate == NULL) {
        return;
    }
    _PyFinalizerQueue *q = queue_of(tstate);
    q->sync_teardown_frame = scope.prev_frame;
    q->sync_teardown_activation = scope.prev_activation;
    q->sync_teardown_releasing = scope.prev_releasing;
    q->sync_teardown_draining = scope.prev_draining;
    q->sync_teardown_active = scope.prev_active;
}

bool
_PyFinalizerQueue_CanRunSyncDuringShutdown(PyThreadState *tstate)
{
    if (tstate == NULL) {
        return false;
    }
    return can_run_sync_during_shutdown(tstate, queue_of(tstate));
}

int
_PyFinalizerQueue_RunDyingSync(PyThreadState *tstate, PyObject *op)
{
    assert(tstate != NULL);
    assert(Py_REFCNT(op) == 0);
    assert(Py_TYPE(op)->tp_finalize != NULL);
    _PyFinalizerQueue *q = queue_of(tstate);
    bool tracer_was_active = (_PyRuntime.ref_tracer.tracer_func != NULL);
    bool already_tracked = (q->releasing == op || tracked_in_dealloc == op);
    if (!already_tracked && tracer_was_active) {
        _PyReftracerTrack(op, PyRefTracer_DESTROY);
    }
    PyObject *exc = _PyErr_GetRaisedException(tstate);
    PyObject *prev_tracked = _PyFinalizerQueue_SwapTrackedInDealloc(NULL);
    _PyObject_ResurrectStart(op);
    PyTypeObject *tp = Py_TYPE(op);
    destructor finalize = tp->tp_finalize;
    if (finalize != NULL) {
        if (!_PyType_IS_GC(tp)) {
            finalize(op);
        }
        else if (!_PyGC_FINALIZED(op)) {
            _PyGC_SET_FINALIZED(op);
            finalize(op);
        }
        report_left_exception(tstate, "finalizing", op);
    }
    _PyFinalizerQueue_DrainPending(tstate);
    int resurrected = _PyObject_ResurrectEnd(op);
    /* If not resurrected, the caller's tp_dealloc proceeds immediately to
     * finalize/free op (e.g. legacy tp_del on a class with both tp_finalize
     * and tp_del). When tracer_was_active, py_dealloc_invoke() wraps this
     * tp_dealloc and will restore tracked_in_dealloc on return; record op so a
     * follow-up PushDyingCall cannot emit a second PyRefTracer_DESTROY. */
    _PyFinalizerQueue_SwapTrackedInDealloc(
        (!resurrected && tracer_was_active) ? op : prev_tracked);
    _PyErr_SetRaisedException(tstate, exc);
    return resurrected ? -1 : 0;
}

/* A push from a release: never runs the entry during normal execution; during
 * C interpreter shutdown teardown, drains synchronously to preserve upstream
 * CPython teardown ordering. */
static void
push(PyThreadState *tstate, _PyFinalizerEntry e)
{
    if (tstate == NULL) {
        run_inline(tstate, &e);
        return;
    }
    _PyFinalizerQueue *q = queue_of(tstate);
    {
        _PyHonesty_NARROW(_PyHonesty_PYTHON, "the finalizer queue's push");
        if (reserve(q) == 0) {
            store(tstate, q, e);
        }
        else {
            store_reserved_or_lose(tstate, q, e);
        }
    }
    if (Py_UNLIKELY(can_run_sync_during_shutdown(tstate, q))) {
        _PyFinalizerQueue_Drain(tstate);
    }
}

/* A push at a safe point, where the entry may run in place */
static void
push_at_safe_point(PyThreadState *tstate, _PyFinalizerEntry e)
{
    _PyFinalizerQueue *q = queue_of(tstate);
    if (reserve(q) == 0) {
        store(tstate, q, e);
    }
    else {
        run_inline(tstate, &e);
    }
}

void
_PyFinalizerQueue_PushDying(PyThreadState *tstate, PyObject *op)
{
    assert(Py_REFCNT(op) == 0);
    assert(Py_TYPE(op)->tp_finalize != NULL);
    _PyHonesty_NARROW(_PyHonesty_PYTHON, "the finalizer queue's push");
    _PyFinalizerQueue *q = queue_of(tstate);
    bool already_tracked = (q->releasing == op || tracked_in_dealloc == op);
    _PyFinalizerCall marker = already_tracked
        ? dying_finalizer_tracked_marker : dying_finalizer_marker;
    _PyObject_ResurrectStart(op);
    if (reserve(q) == 0) {
        store(tstate, q, (_PyFinalizerEntry){.kind = _PyFinalizer_FINALIZE,
                                             .fn = marker,
                                             .a = op});
        return;
    }
#if !defined(Py_GIL_DISABLED)
    if (_PyObject_IS_GC(op) && _PyObject_GC_IS_TRACKED(op)) {
        spill_dying(tstate, q, op, already_tracked);
        return;
    }
#endif
    store_reserved_or_lose(tstate, q, (_PyFinalizerEntry){
        .kind = _PyFinalizer_FINALIZE, .fn = marker, .a = op});
}

void
_PyFinalizerQueue_PushFinalize(PyThreadState *tstate, PyObject *op)
{
    assert(_PyType_IS_GC(Py_TYPE(op)));
    push_at_safe_point(tstate, (_PyFinalizerEntry){
        .kind = _PyFinalizer_FINALIZE, .a = Py_NewRef(op)});
}

void
_PyFinalizerQueue_PushCallbackNoDrain(PyThreadState *tstate, PyObject *ref,
                                      PyObject *callback)
{
    assert(tstate != NULL);
    _PyFinalizerEntry e = {.kind = _PyFinalizer_CALLBACK, .a = ref,
                           .b = callback};
    _PyFinalizerQueue *q = queue_of(tstate);
    _PyHonesty_NARROW(_PyHonesty_PYTHON, "the finalizer queue's push");
    if (reserve(q) == 0) {
        store(tstate, q, e);
    }
    else {
        spill_callback(tstate, q, ref, callback);
    }
}

void
_PyFinalizerQueue_PushCallback(PyThreadState *tstate, PyObject *ref,
                               PyObject *callback)
{
    if (tstate == NULL) {
        _PyFinalizerEntry e = {.kind = _PyFinalizer_CALLBACK, .a = ref,
                               .b = callback};
        run_inline(tstate, &e);
        return;
    }
    _PyFinalizerQueue_PushCallbackNoDrain(tstate, ref, callback);
    _PyFinalizerQueue *q = queue_of(tstate);
    if (Py_UNLIKELY(can_run_sync_during_shutdown(tstate, q))) {
        _PyFinalizerQueue_Drain(tstate);
    }
}

void
_PyFinalizerQueue_PushCollectedCallback(PyThreadState *tstate, PyObject *ref,
                                        PyObject *callback)
{
    push_at_safe_point(tstate, (_PyFinalizerEntry){
        .kind = _PyFinalizer_CALLBACK, .a = ref, .b = callback});
}

void
_PyFinalizerQueue_PushCall(PyThreadState *tstate, _PyFinalizerCall fn,
                           PyObject *a, PyObject *b)
{
    assert(!is_dying_call_marker(b));
    push(tstate, (_PyFinalizerEntry){.kind = _PyFinalizer_CALL, .fn = fn,
                                     .a = a, .b = b});
}

void
_PyFinalizerQueue_PushDyingCall(PyThreadState *tstate, _PyFinalizerCall fn,
                                PyObject *op)
{
    assert(tstate != NULL);
    assert(op != NULL);
    assert(Py_REFCNT(op) == 0);
    PyObject *marker = (_PyFinalizerQueue_IsReleasing(tstate, op) ||
                        tracked_in_dealloc == op)
        ? DYING_CALL_TRACKED_MARKER : DYING_CALL_MARKER;
    _PyObject_ResurrectStart(op);
    push(tstate, (_PyFinalizerEntry){.kind = _PyFinalizer_CALL, .fn = fn,
                                     .a = op, .b = marker});
}

/* The call of a queued unraisable report: exc is the exception, msg the
 * message or NULL */
static void
report_unraisable(PyObject *exc, PyObject *msg)
{
    PyErr_SetRaisedException(Py_NewRef(exc));
    if (msg != NULL) {
        PyErr_FormatUnraisable("%U", msg);
    }
    else {
        PyErr_FormatUnraisable(NULL);
    }
}

void
_PyErr_FormatUnraisableDeferred(const char *format, ...)
{
    PyObject *exc = PyErr_GetRaisedException();
    assert(exc != NULL);
    va_list va;
    va_start(va, format);
    PyObject *msg = PyUnicode_FromFormatV(format, va);
    va_end(va);
    if (msg == NULL) {
        PyErr_Clear();
    }
    _PyFinalizerQueue_PushCall(_PyThreadState_GET(), report_unraisable,
                               exc, msg);
}

/* The report of the entries lost since the last drain
 * (store_reserved_or_lose()) */
static void
report_lost(_PyFinalizerQueue *q)
{
    Py_ssize_t n = q->lost;
    if (n != 0) {
        q->lost = 0;
        PyErr_NoMemory();
        PyErr_FormatUnraisable("Exception ignored while queueing %zd "
                               "finalizers or deferred calls, which will "
                               "never run", n);
    }
}

/* A drain runs the entries from the floor up, in order, and those that they
 * add, then the reserve and the spill.  While an entry runs, the floor is
 * the queue's end: a drain point inside the entry (a finalizer's own `del`,
 * or its function's start, which polls) runs only what the entry queued, as
 * upstream would have run it inside the entry, and the reserve and the
 * spill; the older entries wait for this drain.  The inner drain leaves the
 * queue's end where it found it, so the run entries are always the top of
 * the array, which this drain drops when it ends. */
void
_PyFinalizerQueue_Drain(PyThreadState *tstate)
{
    _PyFinalizerQueue *q = queue_of(tstate);
    if (q->count != 0) {
        PyObject *exc = _PyErr_GetRaisedException(tstate);
        PyObject *prev_tracked = _PyFinalizerQueue_SwapTrackedInDealloc(NULL);
        Py_ssize_t start = q->floor;
        _PyFinalizerRunning running;
        q->draining++;
        do {
            Py_ssize_t i = start;
            for (;;) {
                if (i < q->length) {
                    /* Copied out: a push may move the array.  The entry stays
                     * in it while it runs, for the tracing verifier, and is
                     * emptied when its references are gone. */
                    _PyFinalizerEntry e = q->items[i];
                    q->items[i].state = _PyFinalizer_RUNNING;
                    q->floor = q->length;
                    q->count = 0;
                    run_entry(tstate, &e);
                    q->items[i].a = NULL;
                    q->items[i].b = NULL;
                    q->items[i].state = _PyFinalizer_DONE;
                    i++;
                }
                else if (take_set_aside(tstate, q, &running.entry)) {
                    /* A reserved or spilled entry runs from the C stack, where
                     * the tracing verifier finds it */
                    running.outer = q->running;
                    q->running = &running;
                    q->floor = q->length;
                    q->count = 0;
                    run_entry(tstate, &running.entry);
                    q->running = running.outer;
                }
                else {
                    break;
                }
            }
            q->length = start;
            q->floor = start;
            q->count = 0;
            report_lost(q);
        } while (q->count != 0);
        q->draining--;
        _PyFinalizerQueue_SwapTrackedInDealloc(prev_tracked);
        _PyErr_SetRaisedException(tstate, exc);
    }
    if (q->count == 0) {
        _Py_unset_eval_breaker_bit(tstate, _PY_FINALIZERS_PENDING_BIT);
    }
    _Py_RestoreDepthSoft(tstate);
}

void
_PyFinalizerQueue_DeallocDrain(PyObject *op)
{
    _Py_Dealloc(op);
    _PyFinalizerQueue_DrainPending(_PyThreadState_GET());
}

void
_PyFinalizerQueue_Init(PyThreadState *tstate)
{
    _PyFinalizerQueue *q = queue_of(tstate);
    q->limit = PY_SSIZE_T_MAX;
    q->reserve = PyMem_RawMalloc(RESERVE_SIZE * sizeof(_PyFinalizerEntry));
}

static int
visit_entry(const _PyFinalizerEntry *e, visitproc visit, void *arg)
{
    Py_VISIT(e->a);
    if (!is_dying_call_marker(e->b)) {
        Py_VISIT(e->b);
    }
    return 0;
}

int
_PyFinalizerQueue_Visit(PyThreadState *tstate, visitproc visit, void *arg)
{
    _PyFinalizerQueue *q = queue_of(tstate);
    for (Py_ssize_t i = 0; i < q->length; i++) {
        int err = visit_entry(&q->items[i], visit, arg);
        if (err) {
            return err;
        }
    }
    for (Py_ssize_t i = q->reserve_head; i < q->reserve_tail; i++) {
        int err = visit_entry(&q->reserve[i], visit, arg);
        if (err) {
            return err;
        }
    }
#if !defined(Py_GIL_DISABLED) && !defined(_Py_NO_GC_HEAD)
    for (PyObject *op = q->dying_head; op != NULL; op = dying_next(op)) {
        Py_VISIT(op);
    }
    for (PyObject *op = q->dying_tracked_head; op != NULL; op = dying_next(op)) {
        Py_VISIT(op);
    }
#elif !defined(Py_GIL_DISABLED) && defined(_Py_NO_GC_HEAD)
    if (has_spilled_dying(q)) {
        int err = _PyGC_VisitSpilledFinalizers(tstate->interp, visit, arg);
        if (err) {
            return err;
        }
    }
#endif
    /* A spilled callback is visited through its reference's wr_callback */
    for (PyWeakReference *wr = as_ref(q->callbacks_head); wr != NULL;
         wr = wr->wr_next) {
        Py_VISIT((PyObject *)wr);
    }
    for (_PyFinalizerRunning *r = q->running; r != NULL; r = r->outer) {
        int err = visit_entry(&r->entry, visit, arg);
        if (err) {
            return err;
        }
    }
    return 0;
}

/* A running entry belongs to the drain that runs it, which other's thread
 * stopped in: it is not run again, and keeps its references. */
static void
move_waiting(PyThreadState *tstate, _PyFinalizerQueue *from)
{
    _PyFinalizerQueue *q = queue_of(tstate);
    for (Py_ssize_t i = 0; i < from->length; i++) {
        if (from->items[i].state == _PyFinalizer_WAITING) {
            push_at_safe_point(tstate, from->items[i]);
        }
    }
    _PyFinalizerEntry e;
    while (unreserve(from, &e)) {
        push_at_safe_point(tstate, e);
    }
    /* The spill moves by linking its chains on */
#if !defined(Py_GIL_DISABLED) && !defined(_Py_NO_GC_HEAD)
    if (from->dying_head != NULL) {
        if (q->dying_tail == NULL) {
            q->dying_head = from->dying_head;
        }
        else {
            set_dying_next(q->dying_tail, from->dying_head);
        }
        q->dying_tail = from->dying_tail;
        note_pending(tstate, q);
    }
    if (from->dying_tracked_head != NULL) {
        if (q->dying_tracked_tail == NULL) {
            q->dying_tracked_head = from->dying_tracked_head;
        }
        else {
            set_dying_next(q->dying_tracked_tail, from->dying_tracked_head);
        }
        q->dying_tracked_tail = from->dying_tracked_tail;
        note_pending(tstate, q);
    }
#elif !defined(Py_GIL_DISABLED) && defined(_Py_NO_GC_HEAD)
    if (has_spilled_dying(from)) {
        set_has_spilled_dying(q, 1);
        note_pending(tstate, q);
    }
#endif
    if (from->callbacks_head != NULL) {
        if (q->callbacks_tail == NULL) {
            q->callbacks_head = from->callbacks_head;
        }
        else {
            as_ref(q->callbacks_tail)->wr_next = as_ref(from->callbacks_head);
        }
        q->callbacks_tail = from->callbacks_tail;
        note_pending(tstate, q);
    }
    if (from->lost != 0) {
        q->lost += from->lost;
        note_pending(tstate, q);
    }
    from->dying_head = from->dying_tail = NULL;
#if !defined(Py_GIL_DISABLED) && !defined(_Py_NO_GC_HEAD)
    from->dying_tracked_head = from->dying_tracked_tail = NULL;
#endif
    from->callbacks_head = from->callbacks_tail = NULL;
    from->lost = 0;
    from->length = from->floor = from->count = 0;
}

void
_PyFinalizerQueue_Adopt(PyThreadState *tstate, PyThreadState *other)
{
    assert(tstate != other);
    move_waiting(tstate, queue_of(other));
}

/* The pending call that runs the entries a freed thread state handed to the
 * interpreter: they join the queue of the thread that runs it, which drains
 * after its pending calls (_Py_HandlePending()) */
static int
run_handed_entries(void *arg)
{
    _PyFinalizerQueue *from = arg;
    move_waiting(_PyThreadState_GET(), from);
    PyMem_RawFree(from->items);
    PyMem_RawFree(from->reserve);
    PyMem_RawFree(from);
    return 0;
}

static void
free_queue_storage(_PyFinalizerQueue *q)
{
    PyMem_RawFree(q->items);
    PyMem_RawFree(q->reserve);
    q->items = NULL;
    q->reserve = NULL;
    q->reserve_head = q->reserve_tail = 0;
    q->count = q->length = q->floor = q->size = q->lost = 0;
    q->releasing = NULL;
    q->running = NULL;
    q->dying_head = q->dying_tail = NULL;
#if !defined(Py_GIL_DISABLED) && !defined(_Py_NO_GC_HEAD)
    q->dying_tracked_head = q->dying_tracked_tail = NULL;
#endif
    q->callbacks_head = q->callbacks_tail = NULL;
    q->draining = 0;
    q->sync_teardown_frame = NULL;
    q->sync_teardown_activation = NULL;
    q->sync_teardown_releasing = NULL;
    q->sync_teardown_draining = 0;
    q->sync_teardown_active = 0;
}

void
_PyFinalizerQueue_Abandon(PyThreadState *tstate)
{
    _PyFinalizerQueue *q = queue_of(tstate);
    free_queue_storage(q);
    _Py_unset_eval_breaker_bit(tstate, _PY_FINALIZERS_PENDING_BIT);
}

void
_PyFinalizerQueue_Free(PyThreadState *tstate)
{
    _PyFinalizerQueue *q = queue_of(tstate);
    bool waiting = spilled(q);
    for (Py_ssize_t i = 0; i < q->length; i++) {
        waiting |= q->items[i].state == _PyFinalizer_WAITING;
    }
    if (waiting) {
        /* Queued after the last drain of PyThreadState_Clear(): the thread
         * that frees tstate runs them, or else the interpreter's next
         * pending call does */
        PyThreadState *current = _PyThreadState_GET();
        if (current != NULL && current != tstate &&
            current->interp == tstate->interp)
        {
            move_waiting(current, q);
        }
        else {
            _PyFinalizerQueue *handed = PyMem_RawMalloc(sizeof(*handed));
            if (handed != NULL) {
                *handed = *q;
                if (_PyEval_AddPendingCall(tstate->interp, run_handed_entries,
                                           handed, 0) == _Py_ADD_PENDING_SUCCESS)
                {
                    q->items = NULL;
                    q->reserve = NULL;
                }
                else {
                    PyMem_RawFree(handed);
                }
            }
            /* Without memory the entries keep their references for good */
        }
    }
    free_queue_storage(q);
}
