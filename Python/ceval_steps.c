/* The out-of-line steps of the interpreter, which return the frame and next
 * word to run (a _PyIRTransfer) or no word for an exit that the activation
 * describes, and the completion arms of gen_return, which return a status.
 * The evaluator (Python/ceval.c) calls the steps and dispatches the result. */

#include "ceval_shared.h"

#undef DISPATCH
#undef PROCESS_ERROR_AT
#define DISPATCH() return (_PyIRTransfer){frame, next_instr}
#define PROCESS_ERROR_AT(ingress, checkpoint, origin) \
    do { \
        _PyEvalActivation *ir_exit = IR_ACTIVATION(); \
        ir_exit->exit_kind = _PyIR_EXIT_RAISE; \
        ir_exit->exit_next = (origin); \
        ir_exit->exit_entry = \
            _PyIR_ERROR_ENTRY(_PyIR_ERROR_INGRESS_##ingress, checkpoint); \
        return (_PyIRTransfer){frame, NULL}; \
    } while (0)

/* The event of an observed branch, jump or loop step, after the effect
 * (rule 12).  It is out of the evaluator, where the observers only call
 * it.  Its result is the word to run (the callbacks can redirect
 * it) or no word for an error. */
Py_NO_INLINE _PyIRTransfer
_PyEval_ir_event_edge(PyThreadState *tstate, _PyInterpreterFrame *frame,
              _PyInstr *this_instr, _PyInstr *source, _PyInstr *next,
              int event, int edge)
{
    frame->return_pc = next;
    _PyIRObserverResult result = _PyIR_ObserveCommittedBranch(
        tstate, frame, this_instr, source, next, event, edge);
    PyObject *exception = result.status < 0 ? PyErr_GetRaisedException() : NULL;
    assert(result.status >= 0 || exception != NULL);
    frame->instr_ptr = result.next;
    if (result.status < 0) {
        PyErr_SetRaisedException(exception);
        PROCESS_ERROR_AT(RAISE, 0, result.next);
    }
    return (_PyIRTransfer){frame, result.next};
}

Py_NO_INLINE _PyIRTransfer
_PyEval_ir_switch_branch(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         _PyInstr *site, _PyInstr *next, int taken)
{
    _PyIRObserverResult result = _PyIR_ObserveSwitchBranch(
        tstate, frame, site, next, taken);
    if (result.status < 0) {
        PROCESS_ERROR_AT(RAISE, 0, result.next);
    }
    return (_PyIRTransfer){frame, result.next};
}

#include "ceval_generator.h"


#undef DISPATCH
#undef PROCESS_ERROR_AT

/* The completion arms (Python/register_ops), which gen_return runs in the
 * consumer's frame: each returns the status that the routine reads, 0 for a
 * word that completed and goes on at the next one, _PyIR_BRANCH at its
 * target, _PyIR_REDIRECT when the frame's control moved while it ran (the
 * word's successor is frame->return_pc), or _PyIR_RAISED. */
#undef IR_REDIRECT
#undef IR_BRANCH
#undef ROP_TAIL_CLOSE
#undef ROP_TAIL_PARK_FIRST
#undef ROP_TAIL_PARK
#undef ROP_TAIL_DISPATCH
#undef ROP_TAIL_BRANCH
#undef ROP_LEAF_DRAIN
#define ROP_LEAF_DRAIN() _PyFinalizerQueue_DrainPending(tstate)
#undef ROP_MARK_DRAINED
#define ROP_MARK_DRAINED() ((void)0)
#undef ROP_CLEAR_DRAINED
#define ROP_CLEAR_DRAINED() ((void)0)
#define DISPATCH() return 0
#define PROCESS_ERROR_AT(ingress, checkpoint, origin) \
    do { \
        _PyEvalActivation *ir_exit = IR_ACTIVATION(); \
        ir_exit->exit_kind = _PyIR_EXIT_RAISE; \
        ir_exit->exit_next = (origin); \
        ir_exit->exit_entry = \
            _PyIR_ERROR_ENTRY(_PyIR_ERROR_INGRESS_##ingress, checkpoint); \
        return _PyIR_RAISED; \
    } while (0)
#define IR_BRANCH(TARGET) return _PyIR_BRANCH
#define IR_REDIRECT() return _PyIR_REDIRECT
/* A tail close happens where it stands; the parking blocks are never entered */
#define ROP_TAIL_CLOSE(V, COLD) \
    do { \
        PyValue_XCLOSE(V); \
        if (0) { \
            goto COLD; \
        } \
    } while (0)
#define ROP_TAIL_PARK_FIRST(V) ((void)(V))
#define ROP_TAIL_PARK(V) ((void)(V))
#define ROP_TAIL_DISPATCH() DISPATCH()
#define ROP_TAIL_BRANCH(T) IR_BRANCH(T)

#include "generated_rop_completions.c.h"

/* The completion of the consumer's word at site with value, which a child it
 * entered returned (gen_return, ROP_CALL_COMPLETE): the arm of the word's
 * handler as it is now, so a word respecialized or instrumented while the
 * child ran completes as it now is.  Returns the arm's status. */
int
_PyEval_ir_complete(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    _PyInstr *site, PyValue value, int observed)
{
    int handler = IR_HANDLER(FT_ATOMIC_LOAD_UINT64_RELAXED(*site));
    assert(handler >= ROP_FIRST_HANDLER);
    const _PyRopCompletion *table = observed ? _PyRop_ObservingCompletions
                                             : _PyRop_Completions;
    assert(table[handler - ROP_FIRST_HANDLER] != NULL);
    return table[handler - ROP_FIRST_HANDLER](tstate, frame, site, value);
}

#ifdef _PY_JIT_SUPPORTED
#include "pycore_jit_method.h"

static _PyInterpreterFrame *
method_jit_complete_consumer(PyThreadState *tstate,
                             _PyInterpreterFrame *frame,
                             _PyInstr *site,
                             PyValue value)
{
    int observed = _PyCode_IsObserved(_PyFrame_GetCode(frame)) &&
                   ((_PyFrame_Observed(frame, site) & _PyIR_OBSERVE_EVENTS) != 0);
    int status = _PyEval_ir_complete(tstate, frame, site, value, observed);
    if (status & _PyIR_RAISED) {
        return NULL;
    }
    _PyFinalizerQueue_DrainPending(tstate);
    if (!(status & _PyIR_REDIRECT)) {
        _PyIRWord consumer = FT_ATOMIC_LOAD_UINT64_RELAXED(*site);
        _PyInstr *after = (status & _PyIR_BRANCH)
            ? site + 1 + _PyIR_FormatDistance(
                  _PyIR_FormatOf(IR_HANDLER(consumer)), consumer)
            : site + _PyIR_WordLength(consumer);
        if (frame->return_pc == &_PyEval_SwitchWord) {
            _PyEval_SwitchDrop(tstate, frame);
        }
        if (!observed && _PyEval_SwitchesLoop(frame, 0)) {
            _PyIRObserverResult br = _PyIR_ObserveSwitchBranch(
                tstate, frame, site, after, (status & _PyIR_BRANCH) != 0);
            if (br.status < 0) {
                _PyEvalActivation *ir_exit = IR_ACTIVATION();
                ir_exit->exit_kind = _PyIR_EXIT_RAISE;
                ir_exit->exit_next = br.next;
                ir_exit->exit_entry =
                    _PyIR_ERROR_ENTRY(_PyIR_ERROR_INGRESS_RAISE, 0);
                return NULL;
            }
            after = br.next;
        }
        frame->return_pc = after;
    }
    return frame;
}

_PyInterpreterFrame *
_PyMethodJit_SuspendGenerator(PyThreadState *tstate,
                              _PyInterpreterFrame *frame,
                              _PyInstr *next_pc,
                              uint64_t val_word,
                              uint64_t packed_slot_state)
{
    PyValue yielded = _PyValue_FromTransferWord(val_word);
    uint16_t slot = (uint16_t)(packed_slot_state & 0xFFFFu);
    int state = (int)(packed_slot_state >> 16);
    ((_PyThreadStateImpl *)tstate)->jit_departing = 1;
    PyGenObject *gen = _PyGen_GetGeneratorFromFrame(frame);
    PyAsyncGenASend *asend = gen->gi_async_step;
    gen->gi_async_step = NULL;
    frame->return_slot = slot;
    frame = _PyRop_SuspendFrame(tstate, frame, next_pc, state);
    int is_async_yield = (asend != NULL) &&
        (state == FRAME_SUSPENDED ||
         (!PyValue_IsInline(yielded) &&
          Py_IS_TYPE(PyValue_AsKnownObjectBorrow(yielded),
                     &_PyAsyncGenWrappedValue_Type)));
    if (Py_UNLIKELY(is_async_yield)) {
        PyAsyncGenObject *agen = (PyAsyncGenObject *)gen;
        if (Py_UNLIKELY(agen->ag_yield_wrapped || state != FRAME_SUSPENDED)) {
            yielded = _PyAsyncGen_UnwrapYieldValue(agen, yielded);
        }
        FT_ATOMIC_STORE_INT8_RELAXED(asend->ags_state, AWAITABLE_STATE_CLOSED);
        FT_ATOMIC_STORE_INT8_RELEASE(agen->ag_running_async, 0);
        assert(frame == tstate->current_frame &&
               frame->owner != FRAME_OWNED_BY_INTERPRETER);
        return method_jit_complete_consumer(tstate, frame, frame->instr_ptr,
                                            yielded);
    }
    frame = _PyRop_SuspendChain(tstate, frame);
    _PyFrame_SetReturnValue(frame, yielded);
    _PyFinalizerQueue_DrainPending(tstate);
    ((_PyThreadStateImpl *)tstate)->generator_return_kind = GENERATOR_YIELD;
    return frame;
}

_PyInterpreterFrame *
_PyMethodJit_GenReturn(PyThreadState *tstate,
                       _PyInterpreterFrame *dying,
                       uint64_t val_word,
                       int64_t empty)
{
    PyValue value = _PyValue_FromTransferWord(val_word);
    _PyInterpreterFrame *frame = dying->previous;
    tstate->current_frame = frame;
    ((_PyThreadStateImpl *)tstate)->jit_departing = 1;
    _PyInstr *site = frame->instr_ptr;
    uint64_t generation = generator_control_generation(frame);
    _PyThreadState_UpdateLastProfiledFrame(tstate, dying, frame);
    PyGenObject *gen = _PyGen_GetGeneratorFromFrame(dying);
    PyAsyncGenASend *asend = gen->gi_async_step;
    gen->gi_async_step = NULL;
    gen->gi_yield_wrapped = 0;
    FT_ATOMIC_STORE_INT8_RELEASE(gen->gi_frame_state, FRAME_CLEARED);
    assert(tstate->exc_info == &gen->gi_exc_state);
    tstate->exc_info = gen->gi_exc_state.previous_item;
    gen->gi_exc_state.previous_item = NULL;
    dying->previous = NULL;
    _PyFrame_ClearGenerator(gen, empty ? (int)_PyFrame_Exec(dying)->nfixed
                                       : _PyFrame_NumSlots(dying));
    _PyFinalizerQueue_DrainPending(tstate);
    ((_PyThreadStateImpl *)tstate)->generator_return_kind = GENERATOR_RETURN;
    assert(frame == tstate->current_frame);
    if (Py_UNLIKELY(asend != NULL)) {
        PyAsyncGenObject *agen = (PyAsyncGenObject *)gen;
        FT_ATOMIC_STORE_INT8_RELAXED(agen->ag_closed, 1);
        FT_ATOMIC_STORE_INT8_RELAXED(asend->ags_state, AWAITABLE_STATE_CLOSED);
        FT_ATOMIC_STORE_INT8_RELEASE(agen->ag_running_async, 0);
        PyValue_XCLOSE(value);
        if (frame->owner != FRAME_OWNED_BY_INTERPRETER) {
            int fast = _PyEval_FastAsyncGenExhaust(tstate, frame, UINT32_MAX);
            if (fast != 0) {
                if (frame->return_pc == &_PyEval_SwitchWord) {
                    _PyEval_SwitchDrop(tstate, frame);
                }
                if (fast == 1) {
                    frame->return_pc = frame->instr_ptr;
                }
                return frame;
            }
        }
        if (!_PyErr_Occurred(tstate)) {
            PyErr_SetNone(PyExc_StopAsyncIteration);
        }
        _PyEvalActivation *ir_exit = IR_ACTIVATION();
        ir_exit->exit_kind = _PyIR_EXIT_RAISE;
        ir_exit->exit_next = frame->instr_ptr;
        ir_exit->exit_entry = _PyIR_ERROR_ENTRY(_PyIR_ERROR_INGRESS_RAISE, 0);
        return NULL;
    }
    if (frame->owner == FRAME_OWNED_BY_INTERPRETER) {
        _PyFrame_SetReturnValue(frame, value);
        return frame;
    }
    if (frame->instr_ptr != site ||
        generator_control_generation(frame) != generation) {
        _PyIRTransfer t = _PyEval_ir_GEN_REDIRECT_EFFECT(
            tstate, frame, frame->instr_ptr, _PyValue_ToTransferWord(value));
        if (t.next == NULL) {
            return NULL;
        }
        t.frame->return_pc = t.next;
        return t.frame;
    }
    return method_jit_complete_consumer(tstate, frame, site, value);
}
#endif  /* _PY_JIT_SUPPORTED */
