/* The finalizer queue (Python/finalizer_queue.c).
 *
 * Python never runs inside a release: a deallocation is C only (decrement,
 * cascade, free).  Everything that would run Python goes to the current
 * thread's queue, a FIFO of entries:
 *
 *   finalize(object)    an object whose type has tp_finalize, resurrected
 *                       by the entry (PyObject_CallFinalizerFromDealloc) or
 *                       held by it (the cyclic collector);
 *   callback(ref, fn)   a weakref callback and the weak reference it is
 *                       called with (PyObject_ClearWeakRefs);
 *   call(fn, a, b)      a C function that runs Python, deferred by a
 *                       deallocator that would have called it directly.
 *
 * Entries run in FIFO order at the drain points: the zero path of an arm's
 * closes (close_dispatch, _PyValue_XCloseDraining()), process_error, the
 * return of a runs_python leaf (ROP_LEAF_DRAIN), polls (a push
 * sets _PY_FINALIZERS_PENDING_BIT), gc.collect() and the collector's
 * finalization pass, PyThreadState_Clear and interpreter
 * finalization.  A drain runs until the queue is empty, including entries
 * that it adds; it keeps the thread's pending exception, and an exception
 * raised by an entry goes to the unraisable hook.
 *
 * See pyjit/design/jit.md, section 2.5. */

#ifndef Py_INTERNAL_FINALIZER_QUEUE_H
#define Py_INTERNAL_FINALIZER_QUEUE_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_pystate.h"       // _PyThreadState_GET()
#include "pycore_tstate.h"        // _PyThreadStateImpl, _PyFinalizerQueue
#include "pycore_value.h"         // PyValue

/* The deferred C function of a call entry.  It runs with no exception set
 * and may leave one, which the drain reports as unraisable.  It does not
 * consume its arguments; the entry releases them after the call. */
typedef void (*_PyFinalizerCall)(PyObject *a, PyObject *b);

/* A push from a release never runs its entry: Python never runs inside a
 * release, even when the queue's array cannot grow.  An entry that does not
 * fit goes to the spill, which links it through its own object and needs no
 * memory: a dying GC object's finalize entry, a weakref callback.  Another
 * entry goes to the thread's reserve, a fixed array allocated with the
 * thread state; when that is full too, the entry is lost: it keeps its
 * references for good and never runs, and the next drain reports the count
 * as an unraisable MemoryError.  That needs memory exhaustion and a burst
 * beyond the reserve.  With no thread state, an entry runs where
 * it is made, as upstream: none of the thread's frames runs. */

/* Queue a finalize entry for op, a dying object whose count is zero and
 * whose type has tp_finalize: op is resurrected, and the entry holds the
 * count.  The caller returns from its deallocator at once, as after a
 * resurrection; the drain runs the finalizer and drops the count, and the
 * deallocator that runs then goes on without queueing again. */
extern void _PyFinalizerQueue_PushDying(PyThreadState *tstate, PyObject *op);

/* Saved sync-teardown bookmark for nested C shutdown teardown scopes. */
typedef struct {
    struct _PyInterpreterFrame *prev_frame;
    struct _PyEvalActivation *prev_activation;
    int prev_active;
    PyObject *prev_releasing;
    int prev_draining;
} _PyFinalizerSyncTeardownScope;

/* Bookmark tstate's current Python frame, eval activation, draining depth,
 * and releasing pointer as the baseline for C shutdown teardown so
 * can_run_sync_during_shutdown() allows synchronous finalizers at C teardown
 * depth even when Py_Exit() / Py_FinalizeEx() was invoked beneath an active
 * Python frame or finalizer drain. */
extern _PyFinalizerSyncTeardownScope
_PyFinalizerQueue_EnterSyncTeardown(PyThreadState *tstate);

extern void
_PyFinalizerQueue_LeaveSyncTeardown(PyThreadState *tstate,
                                    _PyFinalizerSyncTeardownScope scope);

/* True when tstate is in C interpreter shutdown teardown at the bookmarked
 * teardown frame/activation/draining/releasing baseline (or with no active
 * Python/JIT frame, eval activation, or drain outside a teardown scope), not
 * in GC collection, and with safe C stack headroom, so finalizers/callbacks
 * can run synchronously in upstream CPython order. */
extern bool _PyFinalizerQueue_CanRunSyncDuringShutdown(PyThreadState *tstate);

/* Synchronously run op's tp_finalize during C shutdown teardown (matching
 * upstream PyObject_CallFinalizerFromDealloc() semantics): emits deferred
 * PyRefTracer_DESTROY once if not already tracked, runs tp_finalize(op),
 * drains any nested entries queued by it, and returns -1 if op was
 * resurrected or 0 if the caller should proceed to deallocate op. */
extern int _PyFinalizerQueue_RunDyingSync(PyThreadState *tstate, PyObject *op);

/* Queue a weakref callback without triggering an immediate synchronous
 * shutdown drain.  Used by weakref clearing loops that must clear and detach
 * all peer weakrefs on an object before draining callbacks.  Steals both
 * references; caller must ensure tstate != NULL and drain afterward when
 * _PyFinalizerQueue_CanRunSyncDuringShutdown(tstate) is true. */
extern void _PyFinalizerQueue_PushCallbackNoDrain(PyThreadState *tstate,
                                                  PyObject *ref,
                                                  PyObject *callback);

/* Queue a weakref callback: callback(ref).  Steals both references. */
extern void _PyFinalizerQueue_PushCallback(PyThreadState *tstate,
                                           PyObject *ref, PyObject *callback);

/* Queue fn(a, b).  Steals the references to a and b (either may be
 * NULL). */
PyAPI_FUNC(void) _PyFinalizerQueue_PushCall(PyThreadState *tstate,
                                            _PyFinalizerCall fn,
                                            PyObject *a, PyObject *b);

/* Queue fn(op, NULL) for op, a dying object whose refcount is zero: op is
 * resurrected and held by the entry; unless PyRefTracer_DESTROY already fired
 * (releasing or tracked_in_dealloc), it is deferred until the drain confirms
 * op was not rescued.  After fn runs, the drain releases op via
 * release_finalized() so the follow-up deallocation suppresses duplicate
 * PyRefTracer_DESTROY and trashcan deferral. */
extern void _PyFinalizerQueue_PushDyingCall(PyThreadState *tstate,
                                            _PyFinalizerCall fn,
                                            PyObject *op);

/* Whether dealloc is one of typeobject.c's subtype_dealloc variants
 * (subtype_dealloc or subtype_inline_leaf_dealloc). */
extern bool _PyType_IsSubtypeDealloc(destructor dealloc);

/* Swap the current thread's tracked-in-dealloc object pointer used by
 * py_dealloc_invoke() to record objects whose PyRefTracer_DESTROY was emitted
 * before (*tp_dealloc)(op), preventing duplicate DESTROY if tp_dealloc defers
 * to the finalizer queue. */
extern PyObject *_PyFinalizerQueue_SwapTrackedInDealloc(PyObject *op);

/* The cyclic collector's pushes, at a safe point: an entry that the array
 * has no room for runs in place.  A finalize entry for op, which is alive
 * and unreachable: the entry takes a new reference.  A weakref callback,
 * stealing both references. */
extern void _PyFinalizerQueue_PushFinalize(PyThreadState *tstate, PyObject *op);
extern void _PyFinalizerQueue_PushCollectedCallback(PyThreadState *tstate,
                                                    PyObject *ref,
                                                    PyObject *callback);

/* Whether op is the object whose finalize entry the drain is releasing:
 * its deallocator goes on without queueing again.  Needed for an object
 * that has no GC header, and so no _PyGC_FINALIZED flag. */
static inline int
_PyFinalizerQueue_IsReleasing(PyThreadState *tstate, PyObject *op)
{
    return tstate != NULL &&
           ((_PyThreadStateImpl *)tstate)->finalizers.releasing == op;
}

/* Run the entries of tstate's queue until it is empty.  Cold: the drain
 * points call it only when something is queued. */
PyAPI_FUNC(void) _PyFinalizerQueue_Drain(PyThreadState *tstate) _Py_COLD_FUNCTION;

/* Whether tstate's queue has entries to run, spilled entries, or lost ones
 * to report */
static inline bool
_PyFinalizerQueue_Pending(PyThreadState *tstate)
{
    return ((_PyThreadStateImpl *)tstate)->finalizers.count != 0;
}

/* A drain point: drain if anything is queued.  One load and one branch,
 * not taken on the normal path, to the cold call. */
PYJIT_EXTERN(void)
_PyFinalizerQueue_DrainPending(PyThreadState *tstate);
static inline Py_ALWAYS_INLINE void
_PyFinalizerQueue_DrainPending_inline(PyThreadState *tstate)
{
    if (Py_UNLIKELY(_PyFinalizerQueue_Pending(tstate))) {
        _PyFinalizerQueue_Drain(tstate);
    }
}
#define _PyFinalizerQueue_DrainPending(...) _PyFinalizerQueue_DrainPending_inline(__VA_ARGS__)

/* The zero path of a draining close: deallocate op, then drain what that
 * queued.  Out of line and cold. */
PyAPI_FUNC(void) _PyFinalizerQueue_DeallocDrain(PyObject *op) _Py_COLD_FUNCTION;

/* Close an owner where the evaluator may drain: the end of an arm, once
 * the publication is done and nothing borrowed is used again (the release
 * run that Tools/cases_generator/rop_cgen.py emits, and the rows it calls
 * there).  The drain is on the zero path only: the normal path is
 * PyValue_XCLOSE()'s decrement and test.  A debug or free-threaded build,
 * whose decrement has no such path, tests the queue after the close. */
static inline Py_ALWAYS_INLINE void
_PyValue_XCloseDraining(PyValue ref)
{
#if defined(Py_GIL_DISABLED) || defined(Py_REF_DEBUG)
    PyValue_XCLOSE(ref);
    _PyFinalizerQueue_DrainPending(_PyThreadState_GET());
#else
    if (PyValue_RefcountOnObject(ref)) {
        PyObject *op = BITS_TO_PTR(ref);
        assert(!_Py_IsStaticImmortal(op));
        _Py_DECREF_STAT_INC();
        if (Py_UNLIKELY(--op->ob_refcnt == 0)) {
            _PyFinalizerQueue_DeallocDrain(op);
        }
    }
#endif
}

/* The same for an object reference */
static inline Py_ALWAYS_INLINE void
_PyObject_DecRefDraining(PyObject *op)
{
#if defined(Py_GIL_DISABLED) || defined(Py_REF_DEBUG)
    Py_DECREF(op);
    _PyFinalizerQueue_DrainPending(_PyThreadState_GET());
#else
    if (!_Py_IsImmortal(op)) {
        _Py_DECREF_STAT_INC();
        if (Py_UNLIKELY(--op->ob_refcnt == 0)) {
            _PyFinalizerQueue_DeallocDrain(op);
        }
    }
#endif
}

/* ... that may be NULL */
static inline Py_ALWAYS_INLINE void
_PyObject_XDecRefDraining(PyObject *op)
{
#if defined(Py_GIL_DISABLED) || defined(Py_REF_DEBUG)
    Py_XDECREF(op);
    _PyFinalizerQueue_DrainPending(_PyThreadState_GET());
#else
    if (op != NULL && !_Py_IsImmortal(op)) {
        _Py_DECREF_STAT_INC();
        if (Py_UNLIKELY(--op->ob_refcnt == 0)) {
            _PyFinalizerQueue_DeallocDrain(op);
        }
    }
#endif
}

/* Visit the references of tstate's entries, including the one that runs:
 * roots of the tracing verifier (Python/gc_verify.c) */
extern int _PyFinalizerQueue_Visit(PyThreadState *tstate, visitproc visit,
                                   void *arg);

/* Move the entries of other, a thread state that another thread clears,
 * to the end of tstate's queue. */
extern void _PyFinalizerQueue_Adopt(PyThreadState *tstate,
                                    PyThreadState *other);

/* The entries the reserve holds */
#define _PyFinalizerQueue_RESERVE_SIZE 64

/* Set up tstate's queue, with its reserve when memory allows */
extern void _PyFinalizerQueue_Init(PyThreadState *tstate);

/* Abandon all queued, reserved, spilled, and running entries of tstate
 * without running or adopting them (retaining their object references) and
 * free the queue's raw heap buffers.  Used in the child after fork() when
 * tearing down thread states whose OS threads still live in the parent. */
extern void _PyFinalizerQueue_Abandon(PyThreadState *tstate);

/* Free the queue's storage when tstate is freed.  PyThreadState_Clear()
 * and interpreter_clear() drained it last; an entry queued after that goes
 * to the queue of the thread that frees tstate, or to the interpreter's
 * pending calls.  A running entry, of a drain that tstate's thread stopped
 * in, keeps its references. */
extern void _PyFinalizerQueue_Free(PyThreadState *tstate);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_FINALIZER_QUEUE_H */
