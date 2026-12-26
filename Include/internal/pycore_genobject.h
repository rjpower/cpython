#ifndef Py_INTERNAL_GENOBJECT_H
#define Py_INTERNAL_GENOBJECT_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_frame.h"         // FRAME_STATE_FINISHED()
#include "pycore_interpframe_structs.h" // _PyGenObject

#include <stddef.h>               // offsetof()


static inline
PyGenObject *_PyGen_GetGeneratorFromFrame(_PyInterpreterFrame *frame)
{
    assert(frame->owner == FRAME_OWNED_BY_GENERATOR);
    size_t offset_in_gen = offsetof(PyGenObject, gi_iframe);
    return (PyGenObject *)(((char *)frame) - offset_in_gen);
}

// The generator finalizer is a no-op once its frame is cleared.
static inline int
_PyGen_FinalizerIsNoop(PyObject *op)
{
    return Py_TYPE(op)->tp_finalize == PyGen_Type.tp_finalize &&
        FRAME_STATE_FINISHED(((PyGenObject *)op)->gi_frame_state);
}

/* The generator, coroutine or async generator that a call of a function
 * creates: no frame of the thread runs before the object exists.  Its frame
 * is ready but for the arguments, which the caller moves into
 * gen->gi_iframe.base at once, and then the prologue of the code (the
 * evaluator's gen_prologue(), for the cells and the iterator of a generator
 * expression; the free variables are copied here).  Consumes function and
 * locals, the mapping
 * of an unoptimized code's frame (NULL for optimized code); NULL with an
 * exception set on failure.  _PyGen_DiscardCall() abandons it when the
 * arguments or the prologue fail. */
extern PyGenObject *_PyGen_NewCall(
    PyThreadState *tstate, PyValue function, PyObject *locals,
    PyCodeObject *code, _PyInterpreterFrame *caller);
extern void _PyGen_DiscardCall(PyGenObject *gen);

PyAPI_FUNC(PyObject *)_PyGen_yf(PyGenObject *);
extern int _PyGen_ClearFrame(PyGenObject *self);
/* Pinned-chain C drain flag on PyGenObject (dedicated byte in _PyGenObject_HEAD
 * padding, distinct from ag_running_async). When non-zero on an executing
 * delegating generator inside _PyGen_DrainToList, a yielding sub-generator
 * suspends directly back to the C drain loop while keeping this delegating
 * parent linked on the frame stack. */
#define _PyGen_DRAIN_PINNED_OFFSET offsetof(PyGenObject, gi_drain_pinned)
#define _PyGen_ASYNC_STEP_OFFSET offsetof(PyGenObject, gi_async_step)

typedef enum {
    AWAITABLE_STATE_INIT,   /* new awaitable, has not yet been iterated */
    AWAITABLE_STATE_ITER,   /* being iterated */
    AWAITABLE_STATE_CLOSED, /* closed */
} AwaitableState;

typedef struct PyAsyncGenASend {
    PyObject_HEAD
    PyAsyncGenObject *ags_gen;

    /* Can be NULL, when in the __anext__() mode
       (equivalent of "asend(None)") */
    PyObject *ags_sendval;

    int8_t ags_state;
} PyAsyncGenASend;

#define _PyAsyncGenASend_CAST(op) \
    _Py_CAST(PyAsyncGenASend*, (op))

/* Consume a last owner only when cleared-container destruction cannot reenter.
 * False leaves the owner intact. */
PyAPI_FUNC(bool) _PyGen_TryCloseClearedNoReentry(PyObject *self);

/* Fast close for a completed generator/coroutine receiver from inline JIT-M
 * generator return: uses _PyGen_TryCloseClearedNoReentry when possible,
 * otherwise falls back to Py_DECREF + _PyFinalizerQueue_DrainPending. */
extern void _PyGen_CloseCompleted(PyThreadState *tstate, PyObject *rcv);

/* Direct C->JIT entry with _PyRop_EnterChain for non-throwing, unhooked
 * gen_send_value_ex calls (defined in Python/rop_externs_frame.c). */
extern PyValue _PyGen_EvalSendDirect(PyThreadState *tstate, PyGenObject *gen,
                                     PyValueBorrow arg);

/* Amortized C-consumer drain loop with pinned-chain delegation for
 * list_extend_iter_lock_held ("".join(gen), list(gen), tuple(gen), etc.;
 * defined in Python/rop_externs_frame.c). Returns 0 on success, -1 on error. */
extern int _PyGen_DrainToList(PyGenObject *gen, PyListObject *list);

/* Amortized C-consumer drain loop building a tuple directly from an exact
 * generator (stack buffer for <= 8 items; defined in Python/rop_externs_frame.c). */
extern PyObject *_PyGen_DrainToTuple(PyGenObject *gen);

/* Amortized C-consumer boolean reduction for builtin any() (stop_on_true=1)
 * and all() (stop_on_true=0) on an exact generator (Python/rop_externs_frame.c). */
extern PyValue _PyGen_ConsumeBool(PyGenObject *gen, int stop_on_true);

/* Set StopIteration(value), or a bare StopIteration for PyValue_NULL.
   Return 0, or -1 with another exception set. StopIteration's value field
   is an object, so an inline value is boxed (value-api-m1b-m2.md, B6).
   Export for '_asyncio' shared extension. */
PyAPI_FUNC(int) _PyGen_SetStopIterationValue(PyValueBorrow value);
#define _PyGen_SetStopIterationValue(V) \
    (_PyGen_SetStopIterationValue)(PyValue_Borrow(V))

/* Fetch and clear a pending StopIteration and return its value, None if
   it has none or if no exception is set. With another exception set,
   return PyValue_NULL and leave it.
   Export for '_asyncio' shared extension. */
PyAPI_FUNC(PyValue) _PyGen_FetchStopIterationValue(void);
// Set the exception passed to throw(typ[, val[, tb]]).
// Return 0 on success, -1 on failure.
extern int _PyGen_SetException(PyObject *typ, PyObject *val, PyObject *tb);

PyAPI_FUNC(PyObject *)_PyCoro_GetAwaitableIter(PyObject *o);
PyAPI_FUNC(PyObject *)_PyAsyncGenValueWrapperNew(PyThreadState *state, PyObject *);
extern PyObject *_PyAsyncGenValueWrapperNewValue(PyThreadState *tstate,
                                                 PyValueBorrow val);
extern PyObject *_PyAsyncGenValueWrapperNewValueSteal(PyThreadState *tstate,
                                                      PyValue val);
extern PyValue _PyAsyncGen_UnwrapYieldValue(PyAsyncGenObject *agen,
                                            PyValue val);

/* Cold materialization of a sync-inlined coroutine frame (MJ_MAT_F_SYNC_CORO).
 * Allocates a PyCoroObject from the 2-bucket uncounted freelist, populates its
 * embedded frame from vframe[2..2+nslots-1], installs it in caller's Send
 * window at send_w, and returns &coro->gi_iframe.  On OOM, releases all owned
 * vframe references, leaves MemoryError set with caller->instr_ptr and
 * eval_activation->exit_next aimed at send_w, and returns NULL. */
extern _PyInterpreterFrame *_PyMethodJit_MaterializeCoro(
    PyThreadState *tstate, _PyInterpreterFrame *caller,
    const _PyCodeExec *callee_exec, uint32_t send_w,
    int fn_owned, int bound_owned, int is_raise, int do_drain,
    uint32_t resume_cw, uint32_t raise_entry, uint64_t *vframe);

// Exported for external JIT support
PyAPI_FUNC(PyObject *) _PyCoro_ComputeOrigin(int origin_depth, _PyInterpreterFrame *current_frame);

extern PyTypeObject _PyCoroWrapper_Type;
extern PyTypeObject _PyAsyncGenWrappedValue_Type;
extern PyTypeObject _PyAsyncGenAThrow_Type;

PyAPI_FUNC(PySendResult) _PyAsyncGenASend_Send(PyObject *iter, PyObject *arg, PyObject **result);

/* Internal direct send for exact PyAsyncGenASend receivers in _PyRop_SendStep.
 * When the async generator reaches normal completion (PYGEN_RETURN), closes
 * the awaitable and generator without creating a StopAsyncIteration object,
 * sets *out_exhausted = 1, and returns {PYGEN_ERROR, PyValue_NULL}. */
extern _PyStatusValue _PyAsyncGenASend_SendDirect(
    PyObject *self, PyValueBorrow arg, int *out_exhausted);

/* Attempt to hand off a proven normal PyAsyncGenASend exhaustion directly to
 * _PyEval_ProcessError without allocating StopAsyncIteration. Returns 1 if
 * the enclosing handler is canonical EndAsyncFor.Generic and no monitoring or
 * tracing observes the exception; otherwise returns 0 so the caller sets
 * StopAsyncIteration normally. */
extern int _PyEval_MarkAsyncGenExhausted(
    PyThreadState *tstate, _PyInterpreterFrame *frame);

/* Direct exception-free async-generator exhaustion for in-evaluator
 * Send.AsyncGen. Passing UINT32_MAX for expected_handler_w accepts any valid
 * enclosing EndAsyncFor.Generic handler. */
extern int _PyEval_FastAsyncGenExhaust(
    PyThreadState *tstate, _PyInterpreterFrame *frame,
    uint32_t expected_handler_w);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_GENOBJECT_H */
