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
 * tail closes (close_dispatch), process_error, the end of a runs_python
 * leaf, polls (a push sets _PY_FINALIZERS_PENDING_BIT), gc.collect() and the
 * collector's finalization pass, PyThreadState_Clear and interpreter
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

#include "pycore_tstate.h"        // _PyThreadStateImpl, _PyFinalizerQueue

/* The deferred C function of a call entry.  It runs with no exception set
 * and may leave one, which the drain reports as unraisable.  It does not
 * consume its arguments; the entry releases them after the call. */
typedef void (*_PyFinalizerCall)(PyObject *a, PyObject *b);

/* Queue a finalize entry for op, a dying object whose count is zero and
 * whose type has tp_finalize: op is resurrected, and the entry holds the
 * count.  The caller returns from its deallocator at once, as after a
 * resurrection; the drain runs the finalizer and drops the count, and the
 * deallocator that runs then goes on without queueing again. */
extern void _PyFinalizerQueue_PushDying(PyThreadState *tstate, PyObject *op);

/* Queue a finalize entry for op, which is alive: the entry takes a new
 * reference.  The cyclic collector's path for unreachable objects. */
extern void _PyFinalizerQueue_PushFinalize(PyThreadState *tstate, PyObject *op);

/* Queue a weakref callback: callback(ref).  Steals both references. */
extern void _PyFinalizerQueue_PushCallback(PyThreadState *tstate,
                                           PyObject *ref, PyObject *callback);

/* Queue fn(a, b).  Steals the references to a and b (either may be
 * NULL). */
PyAPI_FUNC(void) _PyFinalizerQueue_PushCall(PyThreadState *tstate,
                                            _PyFinalizerCall fn,
                                            PyObject *a, PyObject *b);

/* Whether op is the object whose finalize entry the drain is releasing:
 * its deallocator goes on without queueing again.  Needed for an object
 * that has no GC header, and so no _PyGC_FINALIZED flag. */
static inline int
_PyFinalizerQueue_IsReleasing(PyThreadState *tstate, PyObject *op)
{
    return tstate != NULL &&
           ((_PyThreadStateImpl *)tstate)->finalizers.releasing == op;
}

/* Run the entries of tstate's queue until it is empty. */
PyAPI_FUNC(void) _PyFinalizerQueue_Drain(PyThreadState *tstate);

/* A drain point: drain if anything is queued.  One load and one branch. */
static inline void
_PyFinalizerQueue_DrainPending(PyThreadState *tstate)
{
    if (((_PyThreadStateImpl *)tstate)->finalizers.count != 0) {
        _PyFinalizerQueue_Drain(tstate);
    }
}

/* Visit the references of tstate's entries, including the one that runs:
 * roots of the tracing verifier (Python/gc_trace.c) */
extern int _PyFinalizerQueue_Visit(PyThreadState *tstate, visitproc visit,
                                   void *arg);

/* Move the entries of other, a thread state that another thread clears,
 * to the end of tstate's queue. */
extern void _PyFinalizerQueue_Adopt(PyThreadState *tstate,
                                    PyThreadState *other);

/* Free the queue's storage when tstate is freed.  PyThreadState_Clear()
 * and interpreter_clear() drained it last; an entry queued after that holds
 * its references for good, since a freed thread state cannot release
 * them. */
extern void _PyFinalizerQueue_Free(PyThreadState *tstate);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_FINALIZER_QUEUE_H */
