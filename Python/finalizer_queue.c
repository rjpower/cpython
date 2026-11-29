/* The finalizer queue: the per-thread FIFO of the Python that deallocations
 * would run (pycore_finalizer_queue.h; pyjit/design/jit.md, section 2.5). */

#include "Python.h"
#include "pycore_ceval.h"         // _Py_set_eval_breaker_bit()
#include "pycore_finalizer_queue.h"
#include "pycore_gc.h"            // _PyGC_FINALIZED()
#include "pycore_object.h"        // _PyObject_ResurrectStart()
#include "pycore_pyerrors.h"      // _PyErr_GetRaisedException()
#include "pycore_pystate.h"       // _PyThreadState_GET()

#define INITIAL_SIZE 16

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
 * causes does not queue the object again. */
static void
run_finalize(PyThreadState *tstate, PyObject *op)
{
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
    release_finalized(tstate, op);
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
    switch (e->kind) {
    case _PyFinalizer_FINALIZE:
        run_finalize(tstate, e->a);
        return;
    case _PyFinalizer_CALLBACK:
        run_callback(e->a, e->b);
        return;
    case _PyFinalizer_CALL:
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

/* Run one entry where it was made: the thread has no thread state (no
 * finalize entry is made then), or its queue cannot grow.  This is
 * upstream's timing, inside the release. */
static void
run_inline(PyThreadState *tstate, _PyFinalizerEntry *e)
{
    assert(tstate != NULL || e->kind != _PyFinalizer_FINALIZE);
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

static void
push(PyThreadState *tstate, _PyFinalizerEntry e)
{
    if (tstate == NULL) {
        run_inline(tstate, &e);
        return;
    }
    _PyFinalizerQueue *q = queue_of(tstate);
    if (q->length == q->size && grow(q) < 0) {
        run_inline(tstate, &e);
        return;
    }
    q->items[q->length++] = e;
    if (q->count++ == 0) {
        _Py_set_eval_breaker_bit(tstate, _PY_FINALIZERS_PENDING_BIT);
    }
}

void
_PyFinalizerQueue_PushDying(PyThreadState *tstate, PyObject *op)
{
    assert(Py_REFCNT(op) == 0);
    assert(Py_TYPE(op)->tp_finalize != NULL);
    _PyObject_ResurrectStart(op);
    push(tstate, (_PyFinalizerEntry){_PyFinalizer_FINALIZE, NULL, op, NULL});
}

void
_PyFinalizerQueue_PushFinalize(PyThreadState *tstate, PyObject *op)
{
    push(tstate, (_PyFinalizerEntry){_PyFinalizer_FINALIZE, NULL,
                                     Py_NewRef(op), NULL});
}

void
_PyFinalizerQueue_PushCallback(PyThreadState *tstate, PyObject *ref,
                               PyObject *callback)
{
    push(tstate, (_PyFinalizerEntry){_PyFinalizer_CALLBACK, NULL,
                                     ref, callback});
}

void
_PyFinalizerQueue_PushCall(PyThreadState *tstate, _PyFinalizerCall fn,
                           PyObject *a, PyObject *b)
{
    push(tstate, (_PyFinalizerEntry){_PyFinalizer_CALL, fn, a, b});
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

/* A drain runs the entries from the floor up, in order, and those that they
 * add.  While an entry runs, the floor is the queue's end: a drain point
 * inside the entry (a finalizer's own `del`, or its function's start, which
 * polls) runs only what the entry queued, as upstream would have run it
 * inside the entry, and the older entries wait for this drain.  The inner
 * drain leaves the queue's end where it found it, so the run entries are
 * always the top of the array, which this drain drops when it ends. */
void
_PyFinalizerQueue_Drain(PyThreadState *tstate)
{
    _PyFinalizerQueue *q = queue_of(tstate);
    if (q->count != 0) {
        PyObject *exc = _PyErr_GetRaisedException(tstate);
        Py_ssize_t start = q->floor;
        for (Py_ssize_t i = start; i < q->length; i++) {
            /* Copied out: a push may move the array.  The entry stays in
             * it while it runs, for the tracing verifier, and is emptied
             * when its references are gone. */
            _PyFinalizerEntry e = q->items[i];
            q->floor = q->length;
            q->count = 0;
            run_entry(tstate, &e);
            q->items[i].a = NULL;
            q->items[i].b = NULL;
        }
        q->length = start;
        q->floor = start;
        q->count = 0;
        _PyErr_SetRaisedException(tstate, exc);
    }
    _Py_unset_eval_breaker_bit(tstate, _PY_FINALIZERS_PENDING_BIT);
}

void
_PyFinalizerQueue_DeallocDrain(PyObject *op)
{
    _Py_Dealloc(op);
    _PyFinalizerQueue_DrainPending(_PyThreadState_GET());
}

int
_PyFinalizerQueue_Visit(PyThreadState *tstate, visitproc visit, void *arg)
{
    _PyFinalizerQueue *q = queue_of(tstate);
    for (Py_ssize_t i = 0; i < q->length; i++) {
        Py_VISIT(q->items[i].a);
        Py_VISIT(q->items[i].b);
    }
    return 0;
}

void
_PyFinalizerQueue_Adopt(PyThreadState *tstate, PyThreadState *other)
{
    assert(tstate != other);
    _PyFinalizerQueue *from = queue_of(other);
    for (Py_ssize_t i = 0; i < from->length; i++) {
        if (from->items[i].a != NULL || from->items[i].b != NULL) {
            push(tstate, from->items[i]);
        }
    }
    from->length = from->floor = from->count = 0;
}

void
_PyFinalizerQueue_Free(PyThreadState *tstate)
{
    _PyFinalizerQueue *q = queue_of(tstate);
    PyMem_RawFree(q->items);
    q->items = NULL;
    q->count = q->length = q->floor = q->size = 0;
}
