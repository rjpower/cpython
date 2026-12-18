/*
 * Owns out-of-line frame, eval-breaker, cell, generator, exception, and span ROP leaves.
 * Layer 1 — implements pycore_rop_externs_frame.h runtime leaves shared across evaluator and JIT exits.
 * Invariant — frame links, generator claims, and observer notifications maintain stack and refcount soundness.
 * Excludes arithmetic, container, and attribute leaves, which live in Python/rop_externs_{ops,attr}.c.
 */

/* Out-of-line ROP leaf externs for frame, eval-breaker, monitoring events,
 * cells, cleanup, exceptions, functions, namespaces, resume, suspend, and
 * value-span operations. */

#include "ceval_shared.h"
#include "ceval_tail.h"           // _PyEval_StartFrame(), _PyIRTailFn
#include "pycore_genobject.h"     // _PyGen_EvalSendDirect(), _PyGen_DrainToList()
#include "pycore_tuple.h"         // _PyTuple_FromValueStealOnSuccess()

/* ---- Internal helpers ---- */

/* _PyEval_ExceptionGroupMatch returns its two results through
 * out-parameters.  Returns {match, rest} as new references; match is NULL
 * when the match raised (an exception is set). */
static Py_NO_INLINE _PyObjectPair
value_exception_group_match(_PyInterpreterFrame *frame, PyObject *exc_value,
                            PyObject *match_type)
{
    PyObject *match = NULL;
    PyObject *rest = NULL;
    _PyObjectPair result = {NULL, NULL};
    if (_PyEval_ExceptionGroupMatch(frame, exc_value, match_type,
                                    &match, &rest) < 0) {
        return result;
    }
    assert((match == NULL) == (rest == NULL));
    result.match = match;
    result.rest = rest;
    return result;
}

/* ---- Python/register_ops/lib/call.rop ---- */

/* The pending events of a poll, with the loop switch first: the poll's word
 * runs again at the switch word, real, and the other events wait for it */
Py_NO_INLINE _Py_COLD_FUNCTION int
_PyRop_HandlePoll(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  _PyInstr *real)
{
    if (_Py_eval_breaker_bit_is_set(tstate, _PY_EVAL_LOOP_SWITCH_BIT)) {
        _Py_unset_eval_breaker_bit(tstate, _PY_EVAL_LOOP_SWITCH_BIT);
        if (!_PyEval_SwitchSkips(frame)) {
            return _PyEval_SwitchAt(tstate, frame, real);
        }
        /* If an ancestor frame in this activation is redirected to the switch
         * word (e.g. a fast_entry caller waiting on native `ret`), leave any
         * native fast_entry chain so returns pass through frame->return_pc. */
        for (_PyInterpreterFrame *p = frame->previous;
             p != NULL && p->owner != FRAME_OWNED_BY_INTERPRETER;
             p = p->previous)
        {
            if (p->return_pc == &_PyEval_SwitchWord) {
                return _PyEval_SwitchAt(tstate, frame, real);
            }
        }
    }
    return _Py_HandlePending(tstate);
}

static int _PyRop_EdgeEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            _PyInstr *site, bool taken, int event);

/* The row of BranchTruth.Observed and BranchNone.Observed: the event of the
 * edge the word took, as _PyEval_ir_event_edge() fires it. */
Py_NO_INLINE int
_PyRop_BranchEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyInstr *site, bool taken)
{
    return _PyRop_EdgeEvent(tstate, frame, site, taken,
                            taken ? PY_MONITORING_EVENT_BRANCH_RIGHT
                                  : PY_MONITORING_EVENT_BRANCH_LEFT);
}

/* ---- Python/register_ops/calls.rop ---- */

/* __init__'s result that is not None: the TypeError that EXIT_INIT_CHECK
 * raises, the value closed */
Py_NO_INLINE PyAPI_FUNC(void)
_PyRop_InitResultError(PyValue value)
{
    PyErr_Format(PyExc_TypeError,
                 "__init__() should return None, not '%.200s'",
                 PyValue_TYPE(value)->tp_name);
    PyValue_CLOSE(value);
}

Py_NO_INLINE PyValue
_PyRop_ReturnEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyInstr *site, PyValue value)
{
    if (_Py_call_instrumentation_arg(tstate, PY_MONITORING_EVENT_PY_RETURN,
                                     frame, site, value)) {
        PyValue_CLOSE(value);
        return PyValue_NULL;
    }
    return value;
}

/* ---- Python/register_ops/cells.rop ---- */

/* The rows of the cell families (Python/register_ops/cells.rop) */
void
_PyRop_UnboundCell(_PyInterpreterFrame *frame, uint16_t slot)
{
    _PyEval_FormatExcUnbound(_PyThreadState_GET(), _PyFrame_GetCode(frame), slot);
}

_PyStatusValue
_PyRop_LoadFromDictCell(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        PyValueBorrow mapping, uint16_t slot)
{
    assert(PyValue_IsObject(mapping));
    PyObject *name = _PyTuple_GET_OBJECT(
        _PyFrame_GetCode(frame)->co_localsplusnames, slot);
    return _PyEval_value_load_from_dict(tstate, PyValue_AsKnownObjectBorrow(mapping), name);
}

/* ---- Python/register_ops/cleanup.rop ---- */

/* The BRANCH_RIGHT event of END_ASYNC_FOR, reported at the SEND of its loop
 * that the word names (the former INSTRUMENTED_JUMP of _MONITOR_END_ASYNC_FOR).
 * A callback that moves the frame leaves the word to run in frame->return_pc,
 * where the redirect exit goes on. */
Py_NO_INLINE int
_PyRop_EndAsyncForEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        _PyInstr *site)
{
    if (tstate->tracing) {
        return 0;
    }
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(*site));
    _PyInstr *send = site + 1 + _PyIR_FormatDistance(fmt, *site);
    _PyInstr *dest = site + 1 + fmt->fixed_words;
    frame->return_pc = dest;
    _PyIRObserverResult result = _Py_call_instrumentation_jump(
        site, tstate, PY_MONITORING_EVENT_BRANCH_RIGHT, frame, send, dest);
    if (result.status < 0) {
        return -1;
    }
    if (result.status > 0) {
        frame->return_pc = result.next;
    }
    return result.status;
}

/* ---- Python/register_ops/exceptions.rop ---- */

/* RAISE_VARARGS: the exception and the cause, if any, are spent.  Returns 0
 * for a bare raise that found a handled exception, now pending, and -1 for
 * every other outcome, with an exception pending. */
int
_PyRop_RaiseArgs(PyThreadState *tstate, PyValue *vals, Py_ssize_t n)
{
    assert(n < 3);
    PyObject *exc = NULL;
    PyObject *cause = NULL;
    bool bad_exc = false;
    bool cause_is_number = false;
    if (n > 0) {
        // A number is not an exception
        exc = PyValue_ObjectOrNull(vals[0]);
        bad_exc = exc == NULL;
    }
    // A number is not a cause: do_raise reports it after the exception is made
    if (n == 2) {
        cause = PyValue_ObjectOrNull(vals[1]);
        cause_is_number = cause == NULL;
    }
    // do_raise consumes owners of its own, made before the operands close
    PyObject *exc_owner = Py_XNewRef(exc);
    PyObject *cause_owner = Py_XNewRef(cause);
    rop_close_items(vals, n);
    if (bad_exc) {
        _PyErr_SetString(tstate, PyExc_TypeError,
                         "exceptions must derive from BaseException");
        Py_XDECREF(cause_owner);
        return -1;
    }
    return do_raise(tstate, exc_owner, cause_owner, cause_is_number) ? 0 : -1;
}

/* The match is returned, the rest through *rest.  Both operands are spent. */
PyValue
_PyRop_GroupMatch(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  PyValue held_exc, PyValue held_type, PyValue *rest)
{
    // The exception being handled is an object
    PyObject *exc_value = PyValue_AsKnownObjectBorrow(held_exc);
    PyObject *match_type = PyValue_AsKnownObjectBorrow(held_type);
    _PyObjectPair matched = value_exception_group_match(frame, exc_value, match_type);
    PyValue_CLOSE(held_type);
    PyValue_CLOSE(held_exc);
    // A null match is an error, including a failed match
    if (matched.match == NULL) {
        return PyValue_NULL;
    }
    if (!Py_IsNone(matched.match)) {
        PyErr_SetHandledException(matched.match);
    }
    *rest = PyValue_FromObjectSteal(matched.rest);
    return PyValue_FromObjectSteal(matched.match);
}

/* ---- Python/register_ops/functions.rop ---- */

/* The function over the code, and the attributes of `present`: bit k is
 * the compiler's flag 1 << k, and the span holds the attributes in the order
 * of their bits.  The code and every attribute are spent on both outcomes. */
Py_NO_INLINE PyValue
_PyRop_FunctionMake(_PyInterpreterFrame *frame, PyValue code,
                    PyValue *vals, Py_ssize_t n, uint8_t present)
{
    PyObject *codeobj = PyValue_AsKnownObjectBorrow(code);
    PyFunctionObject *func_obj = (PyFunctionObject *)
        PyFunction_New(codeobj, _PyFrame_GetGlobals(frame));
    if (func_obj == NULL) {
        // Close the owners with the exception set aside
        PyObject *exc = PyErr_GetRaisedException();
        PyValue_XCLOSE(code);
        rop_close_items(vals, n);
        PyErr_SetRaisedException(exc);
        return PyValue_NULL;
    }
    _PyFunction_SetVersion(
        func_obj, ((PyCodeObject *)func_obj->func_code)->co_version);
    PyValue_XCLOSE(code);
    int i = 0;
    for (uint32_t bits = present; bits != 0; bits &= bits - 1) {
        _PyFunction_StoreAttribute(func_obj, bits & -bits,
                                   PyValue_AsKnownObjectSteal(vals[i++]));
    }
    assert(i == n);
    return PyValue_FromObjectSteal((PyObject *)func_obj);
}

PyValue
_PyRop_IntrinsicUnary(PyThreadState *tstate, uint32_t id, PyValue x)
{
    if (id == ROP_INTRINSICID_INTRINSIC_ASYNC_GEN_WRAP) {
        PyObject *res_o = _PyAsyncGenValueWrapperNewValueSteal(tstate, x);
        return res_o == NULL ? PyValue_NULL : PyValue_FromObjectSteal(res_o);
    }
    PyValue value = x;
    // The intrinsics take objects: the helper boxes a number
    PyValue res = _PyEval_CallIntrinsic1(tstate, rop_intrinsic_number[id],
                                         value);
    PyValue_XCLOSE(value);
    return res;
}

PyValue
_PyRop_IntrinsicImportStar(PyThreadState *tstate, PyValue x)
{
    PyValue value = x;
    PyValue res = _PyEval_CallIntrinsic1(tstate, INTRINSIC_IMPORT_STAR, value);
    PyValue_XCLOSE(value);
    return res;
}

PyValue
_PyRop_IntrinsicStopIteration(PyThreadState *tstate, PyValue x)
{
    PyValue value = x;
    PyValue res = _PyEval_CallIntrinsic1(tstate, INTRINSIC_STOPITERATION_ERROR,
                                         value);
    PyValue_XCLOSE(value);
    return res;
}

/* ---- Python/register_ops/suspend.rop (generator claim & entry) ---- */

/* Send.Generic: the claim of the old generic _SEND.  A receiver that is not
 * claimable, or that another thread has claimed or is reading (its state is
 * SUSPENDED_YIELD_FROM_LOCKED), is stepped by _PyValue_Send, which waits. */
Py_NO_INLINE PyAPI_FUNC(bool)
_PyRop_ClaimGenerator(PyThreadState *tstate, PyValueBorrow receiver,
                      PyValueBorrow sent)
{
    if (IS_PEP523_HOOKED(tstate) || !PyValue_IsObject(receiver)) {
        return false;
    }
    PyObject *object = PyValue_AsKnownObjectBorrow(receiver);
    if (Py_TYPE(object) != &PyGen_Type && Py_TYPE(object) != &PyCoro_Type) {
        return false;
    }
    PyGenObject *gen = (PyGenObject *)object;
    if (FT_ATOMIC_LOAD_INT8_RELAXED(gen->gi_frame_state) == FRAME_CREATED &&
        !PyValue_IsNone(sent)) {
        return false;
    }
    return gen_try_set_executing(gen);
}

/* Link the generator that _PyRop_ClaimGenerator claimed */
Py_NO_INLINE PyAPI_FUNC(_PyInterpreterFrame *)
_PyRop_EnterClaimed(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValueBorrow receiver, PyValue sent)
{
    PyGenObject *gen = (PyGenObject *)PyValue_AsKnownObjectBorrow(receiver);
    return _PyRop_LinkGenerator(tstate, frame, gen, sent);
}

/* ---- Direct C-to-JIT generator entry and pinned-chain drain ---- */

#if defined(_PY_JIT_SUPPORTED)
static inline Py_ALWAYS_INLINE _PyIRTailFn
eval_gen_jit_entry(PyThreadState *tstate, _PyInterpreterFrame *target,
                   _PyInterpreterFrame *caller_frame,
                   _PyInstr **out_next_instr)
{
    if (Py_UNLIKELY(target->depth > tstate->py_recursion_limit) ||
        Py_UNLIKELY(((_PyThreadStateImpl *)tstate)->trace_recording) ||
        Py_UNLIKELY(tstate->interp->eval_frame != NULL))
    {
        return NULL;
    }
#ifdef WITH_DTRACE
    if (Py_UNLIKELY(PyDTrace_FUNCTION_ENTRY_ENABLED())) {
        return NULL;
    }
#endif
#ifdef Py_DEBUG
    if (Py_UNLIKELY(_PyFrame_HasLLTrace(target)) ||
        Py_UNLIKELY(caller_frame != NULL &&
                    (caller_frame->flags & _PyFRAME_F_LLTRACE)) ||
        Py_UNLIKELY(Py_GETENV("PYTHON_LLTRACE") != NULL))
    {
        return NULL;
    }
#else
    (void)caller_frame;
#endif
    const _PyCodeExec *exec = _PyFrame_Exec(target);
    const void *const *entries = exec->jit_entries;
    if (entries == NULL || exec->observe != NULL) {
        return NULL;
    }
    _PyInstr *next_instr = target->instr_ptr;
    if (_PyRop_StartSkips(tstate, target, next_instr)) {
        next_instr++;
    }
    if (IR_IS_STATIC_WORD(next_instr)) {
        return NULL;
    }
    uint32_t idx = (uint32_t)(next_instr - target->ir_words);
    if (idx >= exec->nwords || !_PyJitUnit_CanRejoin(exec->jit_unit, idx)) {
        return NULL;
    }
    *out_next_instr = next_instr;
    return (_PyIRTailFn)entries[idx];
}

static Py_NO_INLINE PyValue
rop_call_gen_jit_entry(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       _PyInstr *next_instr, _PyIRTailFn entry_fn)
{
    return entry_fn(tstate, frame, next_instr, 0);
}
#endif

static Py_NO_INLINE PyValue
rop_call_gen_start_frame(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    return _PyEval_StartFrame(tstate, frame, frame->instr_ptr, 0);
}

/* Direct C->JIT entry for non-throwing, unhooked gen_send_value_ex calls:
 * links the generator, descends any yield-from delegation chain via
 * _PyRop_EnterChain, and jumps straight into a live JIT-M compiled entry
 * without bouncing through _PyEval_EvalFrameLoop -> ir_tail_start_frame.
 *
 * Invariants match _PyEval_EvalFrameLoop (Python/ceval.c) and
 * eval_vector_jit_direct (Python/ceval_call.c). */
Py_NO_INLINE _Py_NO_STACK_PROTECTOR PyValue
_PyGen_EvalSendDirect(PyThreadState *tstate, PyGenObject *gen,
                      PyValueBorrow arg)
{
    _Py_EnsureTstateNotNULL(tstate);
    check_invalid_reentrancy();
    _PyHonesty_CHECK(_PyHonesty_PYTHON, "the evaluator's entry");
    EVAL_CALL_STAT_INC(EVAL_CALL_TOTAL);
    CALL_STAT_INC(pyeval_calls);

    _PyInterpreterFrame *frame = &gen->gi_iframe;
    if (Py_UNLIKELY(_Py_EnterRecursiveCallTstate(tstate, ""))) {
        gen->gi_exc_state.previous_item = tstate->exc_info;
        tstate->exc_info = &gen->gi_exc_state;
        _PyEval_FrameClearAndPop(tstate, frame);
        return PyValue_NULL;
    }

    _PyThreadStateImpl *tstate_impl = (_PyThreadStateImpl *)tstate;
    _PyBorrowStack *borrow = &tstate_impl->borrow;
    PyObject **outer_floor = borrow->eval_floor;
    int outer_request = _Py_eval_breaker_bit_is_set(tstate,
                                                    _PY_BORROW_RELEASE_BIT);
    PyObject **floor = borrow->top;
    borrow->eval_floor = floor;
    int outer_in_call = borrow->in_call;
    borrow->in_call = 0;

    _PyEvalActivation activation;
    activation.previous = tstate_impl->eval_activation;
    activation.source_error_frame = NULL;
    activation.source_error_handler = (_PyExceptionHandler){0};
    activation.observer_context = NULL;
    activation.jit_departing = tstate_impl->jit_departing;
    tstate_impl->jit_departing = 0;
#ifdef Py_STATS
    activation.last_handler = 0;
#endif
    _PyEval_LinkActivation(tstate_impl, &activation);
#if _Py_STACK_GROWS_DOWN
    assert(_Py_get_machine_stack_pointer() <= (uintptr_t)&activation);
    assert(activation.previous == NULL ||
           (uintptr_t)&activation < (uintptr_t)activation.previous);
#else
    assert(_Py_get_machine_stack_pointer() >= (uintptr_t)&activation);
    assert(activation.previous == NULL ||
           (uintptr_t)&activation > (uintptr_t)activation.previous);
#endif

    _PyEntryFrame *entry = &activation.entry;
    entry->frame.slots[0] = PyValue_NULL;
    entry->stack[0] = PyValue_NULL;
#if defined(Py_DEBUG)
    entry->frame.frame_obj = (PyFrameObject *)0xaaa2;
#endif
    entry->frame.f_executable = NULL;
    entry->frame.f_funcobj = NULL;
    _PyInstr *tramp = (_PyInstr *)_Py_INTERPRETER_TRAMPOLINE_INSTRUCTIONS_PTR;
    entry->frame.instr_ptr = tramp;
    entry->frame.ir_words = tramp;
    entry->frame.owner = FRAME_OWNED_BY_INTERPRETER;
    entry->frame.flags = 0;
    entry->frame.return_slot = 1;
    entry->frame.return_pc = tramp;
    entry->frame.previous = tstate->current_frame;
    entry->frame.depth = _PyThreadState_FrameDepth(tstate);

    frame->previous = &entry->frame;
    frame->depth = entry->frame.depth + 1;
    _PyErr_StackItem *prev_exc_info = tstate->exc_info;
    gen->gi_exc_state.previous_item = prev_exc_info;
    tstate->exc_info = &gen->gi_exc_state;

    PyValue sent = PyValue_IsNull(arg) ? PyValue_None : PyValue_DUP(arg);
    _PyInterpreterFrame *target = _PyRop_EnterChain(
        tstate, frame, PyValue_Borrow(sent));
    _PyFrame_SetReturnValue(target, sent);
    tstate->current_frame = target;

    PyValue result;
#if defined(_PY_JIT_SUPPORTED)
    _PyInstr *next_instr;
    _PyIRTailFn entry_fn = eval_gen_jit_entry(
        tstate, target, entry->frame.previous, &next_instr);
    if (entry_fn != NULL) {
        tstate->interp->ceval.jit_handoffs++;
        result = rop_call_gen_jit_entry(tstate, target, next_instr, entry_fn);
    }
    else
#endif
    {
        result = rop_call_gen_start_frame(tstate, target);
    }

    assert(tstate->exc_info == prev_exc_info);
    assert(tstate_impl->eval_activation == &activation);
    assert(tstate_impl->trace_activation != &activation);
    _PyEval_UnlinkActivation(tstate_impl, &activation);
    tstate_impl->jit_departing = activation.jit_departing;
    if (Py_UNLIKELY(activation.previous == NULL &&
                    (tstate->interp->ceval.jit_dead != NULL ||
                     _PyTrace_HasDead(tstate->interp->ceval.trace))))
    {
        _PyJit_Reclaim(tstate->interp);
    }
    assert(borrow->eval_floor == floor);
    _PyBorrowScope_Exit(tstate, floor);
    borrow->eval_floor = outer_floor;
    borrow->in_call = outer_in_call;
    if (Py_UNLIKELY(outer_request && outer_floor != NULL && borrow->top != outer_floor)) {
        _PyBorrow_RequestRelease(tstate);
    }
    return result;
}

static int
drain_gen_fallback(PyGenObject *gen, PyListObject *list)
{
    for (;;) {
        _PyStatusValue step = _PyValue_IterNext((PyObject *)gen);
        if (step.status == PYGEN_ERROR) {
            return -1;
        }
        if (step.status == PYGEN_RETURN) {
            return 0;
        }
        if (_PyList_AppendTakeValue(list, step.value) < 0) {
            return -1;
        }
    }
}

/* Amortized C-consumer drain loop with pinned-chain yield-from delegation for
 * list_extend_iter_lock_held ("".join(gen), list(gen), tuple(gen), etc.). */
Py_NO_INLINE _Py_NO_STACK_PROTECTOR int
_PyGen_DrainToList(PyGenObject *gen, PyListObject *list)
{
#ifdef Py_GIL_DISABLED
    return drain_gen_fallback(gen, list);
#else
    assert(PyGen_CheckExact((PyObject *)gen));
    int8_t frame_state = gen->gi_frame_state;
    if (FRAME_STATE_FINISHED(frame_state)) {
        return 0;
    }
    if (Py_UNLIKELY(frame_state == FRAME_EXECUTING)) {
        PyErr_SetString(PyExc_ValueError, "generator already executing");
        return -1;
    }

    PyThreadState *tstate = _PyThreadState_GET();
    if (Py_UNLIKELY(tstate->interp->eval_frame != NULL)) {
        return drain_gen_fallback(gen, list);
    }

    _Py_EnsureTstateNotNULL(tstate);
    check_invalid_reentrancy();
    _PyHonesty_CHECK(_PyHonesty_PYTHON, "the evaluator's entry");

    gen->gi_frame_state = FRAME_EXECUTING;
    _PyInterpreterFrame *root_frame = &gen->gi_iframe;
    if (Py_UNLIKELY(_Py_EnterRecursiveCallTstate(tstate, ""))) {
        gen->gi_exc_state.previous_item = tstate->exc_info;
        tstate->exc_info = &gen->gi_exc_state;
        _PyEval_FrameClearAndPop(tstate, root_frame);
        return -1;
    }

    _PyThreadStateImpl *tstate_impl = (_PyThreadStateImpl *)tstate;
    _PyBorrowStack *borrow = &tstate_impl->borrow;
    PyObject **outer_floor = borrow->eval_floor;
    int outer_request = _Py_eval_breaker_bit_is_set(tstate,
                                                    _PY_BORROW_RELEASE_BIT);
    PyObject **floor = borrow->top;
    borrow->eval_floor = floor;
    int outer_in_call = borrow->in_call;
    borrow->in_call = 0;

    _PyEvalActivation activation;
    activation.previous = tstate_impl->eval_activation;
    activation.source_error_frame = NULL;
    activation.source_error_handler = (_PyExceptionHandler){0};
    activation.observer_context = NULL;
    activation.jit_departing = tstate_impl->jit_departing;
    tstate_impl->jit_departing = 0;
#ifdef Py_STATS
    activation.last_handler = 0;
#endif
    _PyEval_LinkActivation(tstate_impl, &activation);
#if _Py_STACK_GROWS_DOWN
    assert(_Py_get_machine_stack_pointer() <= (uintptr_t)&activation);
    assert(activation.previous == NULL ||
           (uintptr_t)&activation < (uintptr_t)activation.previous);
#else
    assert(_Py_get_machine_stack_pointer() >= (uintptr_t)&activation);
    assert(activation.previous == NULL ||
           (uintptr_t)&activation > (uintptr_t)activation.previous);
#endif

    _PyEntryFrame *entry = &activation.entry;
    entry->frame.slots[0] = PyValue_NULL;
    entry->stack[0] = PyValue_NULL;
#if defined(Py_DEBUG)
    entry->frame.frame_obj = (PyFrameObject *)0xaaa2;
#endif
    entry->frame.f_executable = NULL;
    entry->frame.f_funcobj = NULL;
    _PyInstr *tramp = (_PyInstr *)_Py_INTERPRETER_TRAMPOLINE_INSTRUCTIONS_PTR;
    entry->frame.instr_ptr = tramp;
    entry->frame.ir_words = tramp;
    entry->frame.owner = FRAME_OWNED_BY_INTERPRETER;
    entry->frame.flags = 0;
    entry->frame.return_slot = 1;
    entry->frame.return_pc = tramp;
    entry->frame.previous = tstate->current_frame;
    entry->frame.depth = _PyThreadState_FrameDepth(tstate);

    /* Pin root so a delegating depth-1 sub-generator can suspend directly back
     * here without unlinking/re-linking root on every yield. */
    assert(gen->gi_drain_pinned == 0);
    gen->gi_drain_pinned = 1;

    int rc = 0;
    _PyInterpreterFrame *pinned_leaf = NULL;
    bool root_claimed = true;

    for (;;) {
        _PyInterpreterFrame *target;
        if (pinned_leaf != NULL) {
            assert(tstate->current_frame == root_frame);
            assert(gen->gi_frame_state == FRAME_EXECUTING);
            PyGenObject *leaf_gen = _PyGen_GetGeneratorFromFrame(pinned_leaf);
            assert(leaf_gen->gi_frame_state < _PyGen_CLAIM_BOUND);
            leaf_gen->gi_frame_state = FRAME_EXECUTING;
            pinned_leaf->previous = root_frame;
            pinned_leaf->depth = root_frame->depth + 1;
            leaf_gen->gi_exc_state.previous_item = tstate->exc_info;
            tstate->exc_info = &leaf_gen->gi_exc_state;
            target = pinned_leaf;
            pinned_leaf = NULL;
        }
        else {
            if (!root_claimed) {
                assert(gen->gi_frame_state < _PyGen_CLAIM_BOUND);
                gen->gi_frame_state = FRAME_EXECUTING;
                root_claimed = true;
            }
            root_frame->previous = &entry->frame;
            root_frame->depth = entry->frame.depth + 1;
            gen->gi_exc_state.previous_item = tstate->exc_info;
            tstate->exc_info = &gen->gi_exc_state;
            target = _PyRop_EnterChain(tstate, root_frame,
                                       PyValue_Borrow(PyValue_None));
        }
        _PyFrame_SetReturnValue(target, PyValue_None);
        tstate->current_frame = target;

        EVAL_CALL_STAT_INC(EVAL_CALL_GENERATOR);
        EVAL_CALL_STAT_INC(EVAL_CALL_TOTAL);
        CALL_STAT_INC(pyeval_calls);

        /* Inline MJ_TERM_GEN_SUSPEND writes the suspended leaf frame into
         * entry->frame.slots[0] and leaves tstate->current_frame == root_frame
         * iff it took the pinned-chain fast path. */
        entry->frame.slots[0] = PyValue_NULL;

        PyValue result;
#if defined(_PY_JIT_SUPPORTED)
        _PyInstr *next_instr;
        _PyIRTailFn entry_fn = eval_gen_jit_entry(
            tstate, target, entry->frame.previous, &next_instr);
        if (entry_fn != NULL) {
            tstate->interp->ceval.jit_handoffs++;
            result = rop_call_gen_jit_entry(tstate, target, next_instr, entry_fn);
        }
        else
#endif
        {
            result = rop_call_gen_start_frame(tstate, target);
        }

        if (Py_UNLIKELY(PyValue_IsNull(result))) {
            assert(tstate_impl->generator_return_kind == GENERATOR_RETURN);
            assert(tstate->current_frame == entry->frame.previous);
            assert(gen->gi_frame_state == FRAME_CLEARED);
            rc = -1;
            break;
        }
        int return_kind = tstate_impl->generator_return_kind;
        if (return_kind == GENERATOR_YIELD) {
            assert(!_PyErr_Occurred(tstate));
            if (tstate->current_frame == root_frame) {
                memcpy(&pinned_leaf, &entry->frame.slots[0], sizeof(pinned_leaf));
                entry->frame.slots[0] = PyValue_NULL;
                assert(pinned_leaf != NULL);
                assert(gen->gi_frame_state == FRAME_EXECUTING);
            }
            else {
                pinned_leaf = NULL;
                root_claimed = false;
                assert(tstate->current_frame == entry->frame.previous);
                assert(FRAME_STATE_SUSPENDED(gen->gi_frame_state));
            }
            if (Py_UNLIKELY(_PyList_AppendTakeValue(list, result) < 0)) {
                if (pinned_leaf != NULL) {
                    _PyInterpreterFrame *top = _PyRop_SuspendFrame(
                        tstate, root_frame, root_frame->return_pc + 1,
                        FRAME_SUSPENDED_YIELD_FROM);
                    assert(top == &entry->frame);
                    tstate->current_frame = top->previous;
                }
                rc = -1;
                break;
            }
            if (Py_UNLIKELY(tstate->interp->eval_frame != NULL)) {
                if (pinned_leaf != NULL) {
                    _PyInterpreterFrame *top = _PyRop_SuspendFrame(
                        tstate, root_frame, root_frame->return_pc + 1,
                        FRAME_SUSPENDED_YIELD_FROM);
                    assert(top == &entry->frame);
                    tstate->current_frame = top->previous;
                }
                rc = 1;
                break;
            }
            continue;
        }

        assert(return_kind == GENERATOR_RETURN);
        assert(tstate->current_frame == entry->frame.previous);
        assert(gen->gi_frame_state == FRAME_CLEARED);
        if (PyValue_IsNull(result)) {
            rc = -1;
        }
        else {
            PyValue_CLOSE(result);
            rc = 0;
        }
        break;
    }

    gen->gi_drain_pinned = 0;

    assert(tstate_impl->eval_activation == &activation);
    assert(tstate_impl->trace_activation != &activation);
    _PyEval_UnlinkActivation(tstate_impl, &activation);
    tstate_impl->jit_departing = activation.jit_departing;
    if (Py_UNLIKELY(activation.previous == NULL &&
                    (tstate->interp->ceval.jit_dead != NULL ||
                     _PyTrace_HasDead(tstate->interp->ceval.trace))))
    {
        _PyJit_Reclaim(tstate->interp);
    }
    assert(borrow->eval_floor == floor);
    _PyBorrowScope_Exit(tstate, floor);
    borrow->eval_floor = outer_floor;
    borrow->in_call = outer_in_call;
    if (Py_UNLIKELY(outer_request && outer_floor != NULL && borrow->top != outer_floor)) {
        _PyBorrow_RequestRelease(tstate);
    }

    if (Py_UNLIKELY(rc == 1)) {
        return drain_gen_fallback(gen, list);
    }
    return rc;
#endif
}

static PyObject *
drain_gen_to_tuple_fallback(PyGenObject *gen)
{
    Py_ssize_t n;
    PyValue buffer[8];
    for (n = 0; n < 8; n++) {
        _PyStatusValue item = _PyValue_IterNext((PyObject *)gen);
        if (item.status == PYGEN_ERROR) {
            goto fail;
        }
        if (item.status != PYGEN_NEXT) {
            PyObject *tuple = _PyTuple_FromValueStealOnSuccess(buffer, n);
            if (tuple == NULL) {
                goto fail;
            }
            return tuple;
        }
        buffer[n] = item.value;
    }
    PyListObject *list = (PyListObject *)PyList_New(16);
    if (list == NULL) {
        goto fail;
    }
    Py_SET_SIZE(list, n);
    for (Py_ssize_t j = 0; j < n; j++) {
        PyList_SET_VALUE(list, j, buffer[j]);
    }
    if (drain_gen_fallback(gen, list) < 0) {
        Py_DECREF(list);
        return NULL;
    }
    PyObject *tuple = PyList_AsTuple((PyObject *)list);
    Py_DECREF(list);
    return tuple;
fail:
    while (n > 0) {
        PyValue_CLOSE(buffer[--n]);
    }
    return NULL;
}

/* Amortized C-consumer drain loop building a tuple directly from an exact
 * generator (tuple(genexpr), tuple(custom_iter_gen), etc.). */
Py_NO_INLINE _Py_NO_STACK_PROTECTOR PyObject *
_PyGen_DrainToTuple(PyGenObject *gen)
{
#ifdef Py_GIL_DISABLED
    return drain_gen_to_tuple_fallback(gen);
#else
    assert(PyGen_CheckExact((PyObject *)gen));
    int8_t frame_state = gen->gi_frame_state;
    if (FRAME_STATE_FINISHED(frame_state)) {
        return _PyTuple_FromValueStealOnSuccess(NULL, 0);
    }
    if (Py_UNLIKELY(frame_state == FRAME_EXECUTING)) {
        PyErr_SetString(PyExc_ValueError, "generator already executing");
        return NULL;
    }

    PyThreadState *tstate = _PyThreadState_GET();
    if (Py_UNLIKELY(tstate->interp->eval_frame != NULL)) {
        return drain_gen_to_tuple_fallback(gen);
    }

    _Py_EnsureTstateNotNULL(tstate);
    check_invalid_reentrancy();
    _PyHonesty_CHECK(_PyHonesty_PYTHON, "the evaluator's entry");

    gen->gi_frame_state = FRAME_EXECUTING;
    _PyInterpreterFrame *root_frame = &gen->gi_iframe;
    if (Py_UNLIKELY(_Py_EnterRecursiveCallTstate(tstate, ""))) {
        gen->gi_exc_state.previous_item = tstate->exc_info;
        tstate->exc_info = &gen->gi_exc_state;
        _PyEval_FrameClearAndPop(tstate, root_frame);
        return NULL;
    }

    _PyThreadStateImpl *tstate_impl = (_PyThreadStateImpl *)tstate;
    _PyBorrowStack *borrow = &tstate_impl->borrow;
    PyObject **outer_floor = borrow->eval_floor;
    int outer_request = _Py_eval_breaker_bit_is_set(tstate,
                                                    _PY_BORROW_RELEASE_BIT);
    PyObject **floor = borrow->top;
    borrow->eval_floor = floor;
    int outer_in_call = borrow->in_call;
    borrow->in_call = 0;

    _PyEvalActivation activation;
    activation.previous = tstate_impl->eval_activation;
    activation.source_error_frame = NULL;
    activation.source_error_handler = (_PyExceptionHandler){0};
    activation.observer_context = NULL;
    activation.jit_departing = tstate_impl->jit_departing;
    tstate_impl->jit_departing = 0;
#ifdef Py_STATS
    activation.last_handler = 0;
#endif
    _PyEval_LinkActivation(tstate_impl, &activation);
#if _Py_STACK_GROWS_DOWN
    assert(_Py_get_machine_stack_pointer() <= (uintptr_t)&activation);
    assert(activation.previous == NULL ||
           (uintptr_t)&activation < (uintptr_t)activation.previous);
#else
    assert(_Py_get_machine_stack_pointer() >= (uintptr_t)&activation);
    assert(activation.previous == NULL ||
           (uintptr_t)&activation > (uintptr_t)activation.previous);
#endif

    _PyEntryFrame *entry = &activation.entry;
    entry->frame.slots[0] = PyValue_NULL;
    entry->stack[0] = PyValue_NULL;
#if defined(Py_DEBUG)
    entry->frame.frame_obj = (PyFrameObject *)0xaaa2;
#endif
    entry->frame.f_executable = NULL;
    entry->frame.f_funcobj = NULL;
    _PyInstr *tramp = (_PyInstr *)_Py_INTERPRETER_TRAMPOLINE_INSTRUCTIONS_PTR;
    entry->frame.instr_ptr = tramp;
    entry->frame.ir_words = tramp;
    entry->frame.owner = FRAME_OWNED_BY_INTERPRETER;
    entry->frame.flags = 0;
    entry->frame.return_slot = 1;
    entry->frame.return_pc = tramp;
    entry->frame.previous = tstate->current_frame;
    entry->frame.depth = _PyThreadState_FrameDepth(tstate);

    assert(gen->gi_drain_pinned == 0);
    gen->gi_drain_pinned = 1;

    PyValue buffer[8];
    Py_ssize_t n = 0;
    PyListObject *list = NULL;
    int rc = 0;
    _PyInterpreterFrame *pinned_leaf = NULL;
    bool root_claimed = true;

    for (;;) {
        _PyInterpreterFrame *target;
        if (pinned_leaf != NULL) {
            assert(tstate->current_frame == root_frame);
            assert(gen->gi_frame_state == FRAME_EXECUTING);
            PyGenObject *leaf_gen = _PyGen_GetGeneratorFromFrame(pinned_leaf);
            assert(leaf_gen->gi_frame_state < _PyGen_CLAIM_BOUND);
            leaf_gen->gi_frame_state = FRAME_EXECUTING;
            pinned_leaf->previous = root_frame;
            pinned_leaf->depth = root_frame->depth + 1;
            leaf_gen->gi_exc_state.previous_item = tstate->exc_info;
            tstate->exc_info = &leaf_gen->gi_exc_state;
            target = pinned_leaf;
            pinned_leaf = NULL;
        }
        else {
            if (!root_claimed) {
                assert(gen->gi_frame_state < _PyGen_CLAIM_BOUND);
                gen->gi_frame_state = FRAME_EXECUTING;
                root_claimed = true;
            }
            root_frame->previous = &entry->frame;
            root_frame->depth = entry->frame.depth + 1;
            gen->gi_exc_state.previous_item = tstate->exc_info;
            tstate->exc_info = &gen->gi_exc_state;
            target = _PyRop_EnterChain(tstate, root_frame,
                                       PyValue_Borrow(PyValue_None));
        }
        _PyFrame_SetReturnValue(target, PyValue_None);
        tstate->current_frame = target;

        EVAL_CALL_STAT_INC(EVAL_CALL_GENERATOR);
        EVAL_CALL_STAT_INC(EVAL_CALL_TOTAL);
        CALL_STAT_INC(pyeval_calls);

        entry->frame.slots[0] = PyValue_NULL;

        PyValue result;
#if defined(_PY_JIT_SUPPORTED)
        _PyInstr *next_instr;
        _PyIRTailFn entry_fn = eval_gen_jit_entry(
            tstate, target, entry->frame.previous, &next_instr);
        if (entry_fn != NULL) {
            tstate->interp->ceval.jit_handoffs++;
            result = rop_call_gen_jit_entry(tstate, target, next_instr, entry_fn);
        }
        else
#endif
        {
            result = rop_call_gen_start_frame(tstate, target);
        }

        if (Py_UNLIKELY(PyValue_IsNull(result))) {
            assert(tstate_impl->generator_return_kind == GENERATOR_RETURN);
            assert(tstate->current_frame == entry->frame.previous);
            assert(gen->gi_frame_state == FRAME_CLEARED);
            rc = -1;
            break;
        }
        int return_kind = tstate_impl->generator_return_kind;
        if (return_kind == GENERATOR_YIELD) {
            assert(!_PyErr_Occurred(tstate));
            if (tstate->current_frame == root_frame) {
                memcpy(&pinned_leaf, &entry->frame.slots[0], sizeof(pinned_leaf));
                entry->frame.slots[0] = PyValue_NULL;
                assert(pinned_leaf != NULL);
                assert(gen->gi_frame_state == FRAME_EXECUTING);
            }
            else {
                pinned_leaf = NULL;
                root_claimed = false;
                assert(tstate->current_frame == entry->frame.previous);
                assert(FRAME_STATE_SUSPENDED(gen->gi_frame_state));
            }
            if (list == NULL) {
                if (n < 8) {
                    buffer[n++] = result;
                }
                else {
                    /* Spilling to a GC-tracked list may trigger cyclic GC
                     * callbacks; unpin first so any re-entrant access sees
                     * a consistent suspended generator state. */
                    if (pinned_leaf != NULL) {
                        _PyInterpreterFrame *top = _PyRop_SuspendFrame(
                            tstate, root_frame, root_frame->return_pc + 1,
                            FRAME_SUSPENDED_YIELD_FROM);
                        assert(top == &entry->frame);
                        tstate->current_frame = top->previous;
                        pinned_leaf = NULL;
                        root_claimed = false;
                    }
                    gen->gi_drain_pinned = 0;
                    list = (PyListObject *)PyList_New(16);
                    if (list == NULL) {
                        PyValue_CLOSE(result);
                        rc = -1;
                        break;
                    }
                    Py_SET_SIZE(list, 9);
                    for (Py_ssize_t j = 0; j < 8; j++) {
                        PyList_SET_VALUE(list, j, buffer[j]);
                    }
                    PyList_SET_VALUE(list, 8, result);
                    n = 0;
                    if (Py_UNLIKELY(tstate->interp->eval_frame != NULL)) {
                        rc = 1;
                        break;
                    }
                    int8_t st = gen->gi_frame_state;
                    if (FRAME_STATE_FINISHED(st)) {
                        rc = 0;
                        break;
                    }
                    if (Py_UNLIKELY(st == FRAME_EXECUTING)) {
                        PyErr_SetString(PyExc_ValueError,
                                        "generator already executing");
                        rc = -1;
                        break;
                    }
                    gen->gi_drain_pinned = 1;
                    continue;
                }
            }
            else if (Py_UNLIKELY(_PyList_AppendTakeValue(list, result) < 0)) {
                if (pinned_leaf != NULL) {
                    _PyInterpreterFrame *top = _PyRop_SuspendFrame(
                        tstate, root_frame, root_frame->return_pc + 1,
                        FRAME_SUSPENDED_YIELD_FROM);
                    assert(top == &entry->frame);
                    tstate->current_frame = top->previous;
                }
                rc = -1;
                break;
            }
            if (Py_UNLIKELY(tstate->interp->eval_frame != NULL)) {
                if (pinned_leaf != NULL) {
                    _PyInterpreterFrame *top = _PyRop_SuspendFrame(
                        tstate, root_frame, root_frame->return_pc + 1,
                        FRAME_SUSPENDED_YIELD_FROM);
                    assert(top == &entry->frame);
                    tstate->current_frame = top->previous;
                }
                rc = 1;
                break;
            }
            continue;
        }

        assert(return_kind == GENERATOR_RETURN);
        assert(tstate->current_frame == entry->frame.previous);
        assert(gen->gi_frame_state == FRAME_CLEARED);
        if (PyValue_IsNull(result)) {
            rc = -1;
        }
        else {
            PyValue_CLOSE(result);
            rc = 0;
        }
        break;
    }

    gen->gi_drain_pinned = 0;

    assert(tstate_impl->eval_activation == &activation);
    assert(tstate_impl->trace_activation != &activation);
    _PyEval_UnlinkActivation(tstate_impl, &activation);
    tstate_impl->jit_departing = activation.jit_departing;
    if (Py_UNLIKELY(activation.previous == NULL &&
                    (tstate->interp->ceval.jit_dead != NULL ||
                     _PyTrace_HasDead(tstate->interp->ceval.trace))))
    {
        _PyJit_Reclaim(tstate->interp);
    }
    assert(borrow->eval_floor == floor);
    _PyBorrowScope_Exit(tstate, floor);
    borrow->eval_floor = outer_floor;
    borrow->in_call = outer_in_call;
    if (Py_UNLIKELY(outer_request && outer_floor != NULL && borrow->top != outer_floor)) {
        _PyBorrow_RequestRelease(tstate);
    }

    if (Py_UNLIKELY(rc < 0)) {
        if (list != NULL) {
            Py_DECREF(list);
        }
        else {
            while (n > 0) {
                PyValue_CLOSE(buffer[--n]);
            }
        }
        return NULL;
    }
    if (Py_UNLIKELY(rc == 1)) {
        if (list == NULL) {
            list = (PyListObject *)PyList_New(n);
            if (list == NULL) {
                while (n > 0) {
                    PyValue_CLOSE(buffer[--n]);
                }
                return NULL;
            }
            for (Py_ssize_t j = 0; j < n; j++) {
                PyList_SET_VALUE(list, j, buffer[j]);
            }
        }
        if (drain_gen_fallback(gen, list) < 0) {
            Py_DECREF(list);
            return NULL;
        }
    }
    if (list != NULL) {
        PyObject *tuple = PyList_AsTuple((PyObject *)list);
        Py_DECREF(list);
        return tuple;
    }
    PyObject *tuple = _PyTuple_FromValueStealOnSuccess(buffer, n);
    if (tuple == NULL) {
        while (n > 0) {
            PyValue_CLOSE(buffer[--n]);
        }
    }
    return tuple;
#endif
}

static PyValue
consume_gen_bool_fallback(PyGenObject *gen, int stop_on_true)
{
    for (;;) {
        _PyStatusValue item = _PyValue_IterNext((PyObject *)gen);
        if (item.status != PYGEN_NEXT) {
            if (item.status == PYGEN_ERROR) {
                return PyValue_NULL;
            }
            return stop_on_true ? PyValue_False : PyValue_True;
        }
        int cmp = _PyValue_IsTrue(item.value);
        PyValue_CLOSE(item.value);
        if (cmp < 0) {
            return PyValue_NULL;
        }
        if (stop_on_true ? (cmp > 0) : (cmp == 0)) {
            return stop_on_true ? PyValue_True : PyValue_False;
        }
    }
}

/* Amortized C-consumer boolean reduction for builtin any() (stop_on_true=1)
 * and all() (stop_on_true=0) on an exact generator. */
Py_NO_INLINE _Py_NO_STACK_PROTECTOR PyValue
_PyGen_ConsumeBool(PyGenObject *gen, int stop_on_true)
{
#ifdef Py_GIL_DISABLED
    return consume_gen_bool_fallback(gen, stop_on_true);
#else
    assert(PyGen_CheckExact((PyObject *)gen));
    int8_t frame_state = gen->gi_frame_state;
    if (FRAME_STATE_FINISHED(frame_state)) {
        return stop_on_true ? PyValue_False : PyValue_True;
    }
    if (Py_UNLIKELY(frame_state == FRAME_EXECUTING)) {
        PyErr_SetString(PyExc_ValueError, "generator already executing");
        return PyValue_NULL;
    }

    PyThreadState *tstate = _PyThreadState_GET();
    if (Py_UNLIKELY(tstate->interp->eval_frame != NULL)) {
        return consume_gen_bool_fallback(gen, stop_on_true);
    }

    _Py_EnsureTstateNotNULL(tstate);
    check_invalid_reentrancy();
    _PyHonesty_CHECK(_PyHonesty_PYTHON, "the evaluator's entry");

    gen->gi_frame_state = FRAME_EXECUTING;
    _PyInterpreterFrame *root_frame = &gen->gi_iframe;
    if (Py_UNLIKELY(_Py_EnterRecursiveCallTstate(tstate, ""))) {
        gen->gi_exc_state.previous_item = tstate->exc_info;
        tstate->exc_info = &gen->gi_exc_state;
        _PyEval_FrameClearAndPop(tstate, root_frame);
        return PyValue_NULL;
    }

    _PyThreadStateImpl *tstate_impl = (_PyThreadStateImpl *)tstate;
    _PyBorrowStack *borrow = &tstate_impl->borrow;
    PyObject **outer_floor = borrow->eval_floor;
    int outer_request = _Py_eval_breaker_bit_is_set(tstate,
                                                    _PY_BORROW_RELEASE_BIT);
    PyObject **floor = borrow->top;
    borrow->eval_floor = floor;
    int outer_in_call = borrow->in_call;
    borrow->in_call = 0;

    _PyEvalActivation activation;
    activation.previous = tstate_impl->eval_activation;
    activation.source_error_frame = NULL;
    activation.source_error_handler = (_PyExceptionHandler){0};
    activation.observer_context = NULL;
    activation.jit_departing = tstate_impl->jit_departing;
    tstate_impl->jit_departing = 0;
#ifdef Py_STATS
    activation.last_handler = 0;
#endif
    _PyEval_LinkActivation(tstate_impl, &activation);
#if _Py_STACK_GROWS_DOWN
    assert(_Py_get_machine_stack_pointer() <= (uintptr_t)&activation);
    assert(activation.previous == NULL ||
           (uintptr_t)&activation < (uintptr_t)activation.previous);
#else
    assert(_Py_get_machine_stack_pointer() >= (uintptr_t)&activation);
    assert(activation.previous == NULL ||
           (uintptr_t)&activation > (uintptr_t)activation.previous);
#endif

    _PyEntryFrame *entry = &activation.entry;
    entry->frame.slots[0] = PyValue_NULL;
    entry->stack[0] = PyValue_NULL;
#if defined(Py_DEBUG)
    entry->frame.frame_obj = (PyFrameObject *)0xaaa2;
#endif
    entry->frame.f_executable = NULL;
    entry->frame.f_funcobj = NULL;
    _PyInstr *tramp = (_PyInstr *)_Py_INTERPRETER_TRAMPOLINE_INSTRUCTIONS_PTR;
    entry->frame.instr_ptr = tramp;
    entry->frame.ir_words = tramp;
    entry->frame.owner = FRAME_OWNED_BY_INTERPRETER;
    entry->frame.flags = 0;
    entry->frame.return_slot = 1;
    entry->frame.return_pc = tramp;
    entry->frame.previous = tstate->current_frame;
    entry->frame.depth = _PyThreadState_FrameDepth(tstate);

    assert(gen->gi_drain_pinned == 0);
    gen->gi_drain_pinned = 1;

    PyValue out = stop_on_true ? PyValue_False : PyValue_True;
    int need_fallback = 0;
    _PyInterpreterFrame *pinned_leaf = NULL;
    bool root_claimed = true;

    for (;;) {
        _PyInterpreterFrame *target;
        if (pinned_leaf != NULL) {
            assert(tstate->current_frame == root_frame);
            assert(gen->gi_frame_state == FRAME_EXECUTING);
            PyGenObject *leaf_gen = _PyGen_GetGeneratorFromFrame(pinned_leaf);
            assert(leaf_gen->gi_frame_state < _PyGen_CLAIM_BOUND);
            leaf_gen->gi_frame_state = FRAME_EXECUTING;
            pinned_leaf->previous = root_frame;
            pinned_leaf->depth = root_frame->depth + 1;
            leaf_gen->gi_exc_state.previous_item = tstate->exc_info;
            tstate->exc_info = &leaf_gen->gi_exc_state;
            target = pinned_leaf;
            pinned_leaf = NULL;
        }
        else {
            if (!root_claimed) {
                assert(gen->gi_frame_state < _PyGen_CLAIM_BOUND);
                gen->gi_frame_state = FRAME_EXECUTING;
                root_claimed = true;
            }
            root_frame->previous = &entry->frame;
            root_frame->depth = entry->frame.depth + 1;
            gen->gi_exc_state.previous_item = tstate->exc_info;
            tstate->exc_info = &gen->gi_exc_state;
            target = _PyRop_EnterChain(tstate, root_frame,
                                       PyValue_Borrow(PyValue_None));
        }
        _PyFrame_SetReturnValue(target, PyValue_None);
        tstate->current_frame = target;

        EVAL_CALL_STAT_INC(EVAL_CALL_GENERATOR);
        EVAL_CALL_STAT_INC(EVAL_CALL_TOTAL);
        CALL_STAT_INC(pyeval_calls);

        entry->frame.slots[0] = PyValue_NULL;

        PyValue result;
#if defined(_PY_JIT_SUPPORTED)
        _PyInstr *next_instr;
        _PyIRTailFn entry_fn = eval_gen_jit_entry(
            tstate, target, entry->frame.previous, &next_instr);
        if (entry_fn != NULL) {
            tstate->interp->ceval.jit_handoffs++;
            result = rop_call_gen_jit_entry(tstate, target, next_instr, entry_fn);
        }
        else
#endif
        {
            result = rop_call_gen_start_frame(tstate, target);
        }

        if (Py_UNLIKELY(PyValue_IsNull(result))) {
            assert(tstate_impl->generator_return_kind == GENERATOR_RETURN);
            assert(tstate->current_frame == entry->frame.previous);
            assert(gen->gi_frame_state == FRAME_CLEARED);
            out = PyValue_NULL;
            break;
        }
        int return_kind = tstate_impl->generator_return_kind;
        if (return_kind == GENERATOR_YIELD) {
            assert(!_PyErr_Occurred(tstate));
            if (tstate->current_frame == root_frame) {
                memcpy(&pinned_leaf, &entry->frame.slots[0], sizeof(pinned_leaf));
                entry->frame.slots[0] = PyValue_NULL;
                assert(pinned_leaf != NULL);
                assert(gen->gi_frame_state == FRAME_EXECUTING);
            }
            else {
                pinned_leaf = NULL;
                root_claimed = false;
                assert(tstate->current_frame == entry->frame.previous);
                assert(FRAME_STATE_SUSPENDED(gen->gi_frame_state));
            }

            /* Fast callback-free truthiness test for inline scalars and common
             * built-in values whose close cannot execute Python. */
            int cmp = -2;
            if (!PyValue_IsObject(result)) {
                cmp = PyValue_IsInlineInt(result)
                    ? (PyValue_InlineInt64(result) != 0)
                    : (PyValue_InlineFloat(result) != 0.0);
            }
            else {
                PyObject *o = PyValue_AsKnownObjectBorrow(result);
                if (o == Py_True) {
                    cmp = 1;
                }
                else if (o == Py_False || o == Py_None) {
                    cmp = 0;
                }
                else if (PyUnicode_CheckExact(o)) {
                    cmp = PyUnicode_GET_LENGTH(o) != 0;
                }
                else if (PyBytes_CheckExact(o)) {
                    cmp = PyBytes_GET_SIZE(o) != 0;
                }
                else if (Py_REFCNT(o) > 1) {
                    if (PyList_CheckExact(o) || PyTuple_CheckExact(o)) {
                        cmp = Py_SIZE(o) != 0;
                    }
                    else if (PyDict_CheckExact(o)) {
                        cmp = PyDict_GET_SIZE(o) != 0;
                    }
                    else if (PyAnySet_CheckExact(o)) {
                        cmp = PySet_GET_SIZE(o) != 0;
                    }
                }
            }

            if (cmp != -2) {
                PyValue_CLOSE(result);
                if (stop_on_true ? (cmp > 0) : (cmp == 0)) {
                    if (pinned_leaf != NULL) {
                        _PyInterpreterFrame *top = _PyRop_SuspendFrame(
                            tstate, root_frame, root_frame->return_pc + 1,
                            FRAME_SUSPENDED_YIELD_FROM);
                        assert(top == &entry->frame);
                        tstate->current_frame = top->previous;
                    }
                    out = stop_on_true ? PyValue_True : PyValue_False;
                    break;
                }
                if (Py_UNLIKELY(tstate->interp->eval_frame != NULL)) {
                    if (pinned_leaf != NULL) {
                        _PyInterpreterFrame *top = _PyRop_SuspendFrame(
                            tstate, root_frame, root_frame->return_pc + 1,
                            FRAME_SUSPENDED_YIELD_FROM);
                        assert(top == &entry->frame);
                        tstate->current_frame = top->previous;
                    }
                    need_fallback = 1;
                    break;
                }
                continue;
            }

            /* General object: __bool__ / __len__ / __del__ may run arbitrary
             * Python (including re-entrant next(gen) / gen.close()). Unpin
             * before invoking Python and re-validate generator state after. */
            if (pinned_leaf != NULL) {
                _PyInterpreterFrame *top = _PyRop_SuspendFrame(
                    tstate, root_frame, root_frame->return_pc + 1,
                    FRAME_SUSPENDED_YIELD_FROM);
                assert(top == &entry->frame);
                tstate->current_frame = top->previous;
                pinned_leaf = NULL;
                root_claimed = false;
            }
            gen->gi_drain_pinned = 0;
            cmp = _PyValue_IsTrue(result);
            PyValue_CLOSE(result);
            if (cmp < 0) {
                out = PyValue_NULL;
                break;
            }
            if (stop_on_true ? (cmp > 0) : (cmp == 0)) {
                out = stop_on_true ? PyValue_True : PyValue_False;
                break;
            }
            if (Py_UNLIKELY(tstate->interp->eval_frame != NULL)) {
                need_fallback = 1;
                break;
            }
            int8_t st = gen->gi_frame_state;
            if (FRAME_STATE_FINISHED(st)) {
                out = stop_on_true ? PyValue_False : PyValue_True;
                break;
            }
            if (Py_UNLIKELY(st == FRAME_EXECUTING)) {
                PyErr_SetString(PyExc_ValueError, "generator already executing");
                out = PyValue_NULL;
                break;
            }
            gen->gi_drain_pinned = 1;
            continue;
        }

        assert(return_kind == GENERATOR_RETURN);
        assert(tstate->current_frame == entry->frame.previous);
        assert(gen->gi_frame_state == FRAME_CLEARED);
        if (PyValue_IsNull(result)) {
            out = PyValue_NULL;
        }
        else {
            PyValue_CLOSE(result);
            out = stop_on_true ? PyValue_False : PyValue_True;
        }
        break;
    }

    gen->gi_drain_pinned = 0;

    assert(tstate_impl->eval_activation == &activation);
    assert(tstate_impl->trace_activation != &activation);
    _PyEval_UnlinkActivation(tstate_impl, &activation);
    tstate_impl->jit_departing = activation.jit_departing;
    if (Py_UNLIKELY(activation.previous == NULL &&
                    (tstate->interp->ceval.jit_dead != NULL ||
                     _PyTrace_HasDead(tstate->interp->ceval.trace))))
    {
        _PyJit_Reclaim(tstate->interp);
    }
    assert(borrow->eval_floor == floor);
    _PyBorrowScope_Exit(tstate, floor);
    borrow->eval_floor = outer_floor;
    borrow->in_call = outer_in_call;
    if (Py_UNLIKELY(outer_request && outer_floor != NULL && borrow->top != outer_floor)) {
        _PyBorrow_RequestRelease(tstate);
    }

    if (Py_UNLIKELY(need_fallback)) {
        return consume_gen_bool_fallback(gen, stop_on_true);
    }
    return out;
#endif
}

/* ---- Python/register_ops/namespaces.rop ---- */

_PyStatusValue
_PyRop_LoadFromDict(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValueBorrow mapping, uint16_t index)
{
    assert(PyValue_IsObject(mapping));
    return _PyEval_value_load_from_dict(tstate, PyValue_AsKnownObjectBorrow(mapping),
                                _PyRop_NameAt(frame, index));
}

int
_PyRop_SetupAnnotations(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    PyObject *locals = _PyFrame_GetLocalsObj(frame);
    if (locals == NULL) {
        _PyErr_Format(tstate, PyExc_SystemError,
                      "no locals found when setting up annotations");
        return -1;
    }
    /* check if __annotations__ in locals()... */
    _PyStatusValue found = _PyValue_GetOptionalItem(
        PyValue_FromObjectBorrow(locals),
        PyValue_FromObjectBorrow(&_Py_ID(__annotations__)));
    if (found.status < 0) {
        return -1;
    }
    if (found.status > 0) {
        PyValue_CLOSE(found.value);
        return 0;
    }
    PyObject *ann_dict = PyDict_New();
    if (ann_dict == NULL) {
        return -1;
    }
    int err = _PyValue_SetItem(PyValue_FromObjectBorrow(locals),
                               PyValue_FromObjectBorrow(&_Py_ID(__annotations__)),
                               PyValue_FromObjectBorrow(ann_dict));
    Py_DECREF(ann_dict);
    return err ? -1 : 0;
}

PyValue
_PyRop_ImportName(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  PyObject *name, PyValue level, PyValue fromlist,
                  uint32_t kind)
{
    // The compiler loads fromlist from a constant: None or a tuple of str
    PyObject *fromlist_o = PyValue_AsKnownObjectBorrow(fromlist);
    // The level is an inline int: read it without a box
    int ilevel = value_import_level(level);
    PyObject *res_o = NULL;
    if (ilevel != -1 || !_PyErr_Occurred(tstate)) {
        PyObject *globals = _PyFrame_GetGlobals(frame);
        PyObject *locals = _PyFrame_GetLocalsObj(frame);
        if (kind != ROP_IMPORTKIND_IMPORT_EAGER) {
            res_o = _PyEval_LazyImportName(tstate, _PyFrame_GetBuiltins(frame),
                                           globals, locals,
                                           name, fromlist_o, ilevel,
                                           kind == ROP_IMPORTKIND_IMPORT_LAZY);
        }
        else {
            res_o = _PyEval_ImportName(tstate, _PyFrame_GetBuiltins(frame),
                                       globals, locals,
                                       name, fromlist_o, ilevel);
        }
    }
    PyValue_XCLOSE(level);
    PyValue_XCLOSE(fromlist);
    return res_o == NULL ? PyValue_NULL : PyValue_FromObjectSteal(res_o);
}

/* ---- Python/register_ops/resume.rop ---- */

/* Instrument the code if its version is out of date, as _MAYBE_INSTRUMENT,
 * and switch the frame to the other evaluator if it goes on there
 * (_PyEval_SwitchesLoop()): the RESUME word runs again there.  The caller
 * then goes on in the evaluator that it ran in, through the switch word. */
static int
instrument_if_stale(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    _PyInstr *site, int observing)
{
#ifdef Py_GIL_DISABLED
    // For thread-safety, the instrumentation version is checked even when
    // tracing: another thread may rewrite the bytecode while this one runs.
    int check_instrumentation = 1;
#else
    int check_instrumentation = (tstate->tracing == 0);
#endif
    PyCodeObject *code = _PyFrame_GetCode(frame);
    if (check_instrumentation) {
        uintptr_t global_version = _Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker)
                                   & ~_PY_EVAL_EVENTS_MASK;
        uintptr_t code_version = FT_ATOMIC_LOAD_UINTPTR_ACQUIRE(
            code->_co_instrumentation_version) & ~_PyCode_OBSERVED_MARK;
        if (code_version != global_version && _Py_Instrument(code, tstate->interp)) {
            return -1;
        }
    }
    if (!_PyEval_SwitchesLoop(frame, observing)) {
        return 0;
    }
    _PyInterpreterFrame *caller = frame->previous;
    if (caller->owner != FRAME_OWNED_BY_INTERPRETER &&
        caller->return_pc != &_PyEval_SwitchWord &&
        !_PyEval_SwitchSkips(caller) &&
        !_PyEval_SwitchesLoop(caller, observing) &&
        _PyEval_SwitchAt(tstate, caller, caller->return_pc) < 0)
    {
        return -1;
    }
    return _PyEval_SwitchAt(tstate, frame, site);
}

/* A positive result means the frame goes on in the other evaluator:
 * return_pc is the switch word */
Py_NO_INLINE int
_PyRop_InstrumentIfStale(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         _PyInstr *site)
{
    return instrument_if_stale(tstate, frame, site, 0);
}

Py_NO_INLINE int
_PyRop_ObserveIfStale(PyThreadState *tstate, _PyInterpreterFrame *frame,
                      _PyInstr *site)
{
    return instrument_if_stale(tstate, frame, site, 1);
}

/* PY_START at a frame's start, PY_RESUME at any other resume point, where
 * a tool listens (the observing evaluator runs every Resume word's observer
 * for its switch).  A callback that moves the frame leaves the word to run
 * in return_pc. */
Py_NO_INLINE int
_PyRop_ResumeEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyInstr *site, uint32_t kind)
{
    if (!(_PyFrame_Observed(frame, site) & _PyIR_OBSERVE_EVENTS)) {
        return 0;
    }
    int err = _Py_call_instrumentation(
        tstate, kind == RESUME_AT_FUNC_START ? PY_MONITORING_EVENT_PY_START
                                             : PY_MONITORING_EVENT_PY_RESUME,
        frame, site);
    if (err) {
        return -1;
    }
    if (frame->instr_ptr != site) {
        frame->return_pc = frame->instr_ptr;
        return 1;
    }
    return 0;
}

/* ---- Python/register_ops/suspend.rop ---- */

/* The row of Yield.Observed and YieldFrom.Observed: the PY_YIELD event, which
 * fires before the generator suspends.  The value stays in its home, which
 * the callback may not reach: a count of it is held across the call.  A
 * callback that moves the frame leaves the word to run in frame->return_pc,
 * where the redirect exit goes on. */
Py_NO_INLINE int
_PyRop_YieldEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  _PyInstr *site, PyValueBorrow value)
{
    PyValue val = PyValue_DUP(value);
    int err = _Py_call_instrumentation_arg(
        tstate, PY_MONITORING_EVENT_PY_YIELD, frame, site,
        PyValue_Borrow(val));
    PyValue_CLOSE(val);
    if (err) {
        return -1;
    }
    if (frame->instr_ptr != site) {
        frame->return_pc = frame->instr_ptr;
        return 1;
    }
    return 0;
}

/* Send.Virtual: the next item of an index-protocol receiver, the step of
 * the old _SEND_VIRTUAL.  1 yielded (the next cursor in *next), 0 returned
 * (None), -1 raised. */
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_SendVirtual(PyValueBorrow receiver, PyValueBorrow cursor, PyValue *next)
{
    PyObject *iter = PyValue_AsKnownObjectBorrow(receiver);
    Py_ssize_t position = PyValue_UntagIndex(cursor);
    _PyValueIndexPair item = Py_TYPE(iter)->_tp_iteritem(iter, position);
    if (PyValue_IsNull(item.value)) {
        if (item.index < 0) {
            return (_PyStatusValue){-1, PyValue_NULL};
        }
        return (_PyStatusValue){0, PyValue_None};
    }
    *next = PyValue_TagIndex(item.index);
    return (_PyStatusValue){1, item.value};
}

/* One step of a receiver that is not entered: the cursor's next item for a
 * None sent to an index-protocol receiver, else what the receiver's send
 * returns.  1 yielded (the next cursor in *next), 0 returned, -1 raised. */
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_SendStep(PyThreadState *tstate, _PyInterpreterFrame *frame,
                PyValueBorrow receiver, PyValueBorrow cursor,
                PyValueBorrow sent, PyValue *next)
{
    if (!PyValue_IsNull(cursor) && PyValue_IsNone(sent)) {
        return _PyRop_ForIterStep(tstate, frame, receiver, cursor, next);
    }
    _PyStatusValue result = (_PyValue_Send)(PyValue_AsKnownObjectBorrow(receiver), sent);
    switch (result.status) {
    case PYGEN_ERROR:
        return (_PyStatusValue){-1, PyValue_NULL};
    case PYGEN_RETURN:
        return (_PyStatusValue){0, result.value};
    default:
        // The cursor is a tagged index or nothing: it stays as it is
        *next = PyValue_IsNull(cursor) ? PyValue_NULL
                                       : PyValue_TagIndex(PyValue_UntagIndex(cursor));
        return (_PyStatusValue){1, result.value};
    }
}

/* The STOP_ITERATION event of Send.Observed's completions, before the window
 * is retired.  The value is given back (0), or closed (1 moved the frame, -1
 * raised). */
Py_NO_INLINE _PyStatusValue
_PyRop_SendStopEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     _PyInstr *site, PyValueBorrow receiver, PyValue value)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(*site));
    _PyInstr *dest = site + 1 + _PyIR_FormatDistance(fmt, *site);
    frame->instr_ptr = site;
    frame->return_pc = dest;
    int status = _PyIR_ObserveStopIteration(tstate, frame, site, dest,
                                            receiver, PyValue_Borrow(value));
    if (status == 0) {
        return (_PyStatusValue){0, value};
    }
    PyObject *error = status < 0 ? PyErr_GetRaisedException() : NULL;
    PyValue_XCLOSE(value);
    if (status < 0) {
        PyErr_SetRaisedException(error);
        return (_PyStatusValue){-1, PyValue_NULL};
    }
    frame->return_pc = frame->instr_ptr;
    return (_PyStatusValue){1, PyValue_NULL};
}

/* BRANCH_LEFT and the line events of the exit, once the window is retired:
 * the second phase of the old complete_step_impl */
Py_NO_INLINE int
_PyRop_SendExitEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     _PyInstr *site)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(*site));
    _PyInstr *dest = site + 1 + _PyIR_FormatDistance(fmt, *site);
    frame->instr_ptr = site;
    frame->return_pc = dest;
    _PyIRStepResult observed = _PyIR_ObserveStep(
        tstate, frame, site, dest, PyValue_Borrow(PyValue_None), _PY_IR_SEND, 1);
    if (observed.status < 0) {
        return -1;
    }
    frame->instr_ptr = observed.next;
    if (observed.status == _PY_IR_STEP_REDIRECT) {
        frame->return_pc = frame->instr_ptr;
        return 1;
    }
    return 0;
}

/* ---- Python/register_ops/truth.rop ---- */

/* The row of Jump.Observed: the JUMP event of the word's one edge */
Py_NO_INLINE int
_PyRop_JumpEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 _PyInstr *site)
{
    return _PyRop_EdgeEvent(tstate, frame, site, true, PY_MONITORING_EVENT_JUMP);
}

/* ---- Python/register_ops/values.rop ---- */

void
_PyRop_RotateHomes(_PyInterpreterFrame *frame, const _PyRopSpan *homes)
{
    int last = _PyRopSpan_Slot(homes, homes->count - 1);
    PyValue held = _PyFrame_TakeHome(frame, &frame->slots[last]);
    for (int i = homes->count - 1; i > 0; i--) {
        int to = _PyRopSpan_Slot(homes, i);
        int from = _PyRopSpan_Slot(homes, i - 1);
        _PyFrame_WriteHome(frame, &frame->slots[to],
                           _PyFrame_TakeHome(frame, &frame->slots[from]));
    }
    _PyFrame_WriteHome(frame, &frame->slots[_PyRopSpan_Slot(homes, 0)], held);
}

/* ---- Shared frame/span and event helpers ---- */

/* The owners of the items of a span, in order: a temporary's owner moves out
 * of its home, and a local's binding gets an owner of its own.  Every home
 * of a temporary is vacant on return. */
void
_PyEval_rop_take_items(const _PyRopSpan *span, PyValue *vals)
{
    _PyInterpreterFrame *frame = span->frame;
    int nlocals = _PyCode_IRFixed(_PyFrame_GetCode(frame));
    for (int i = 0; i < span->count; i++) {
        int slot = _PyRopSpan_Slot(span, i);
        PyValue *home = &frame->slots[slot];
        vals[i] = slot < nlocals ? PyValue_DUP(PyValue_Borrow(*home))
                                 : _PyFrame_TakeHome(frame, home);
    }
}

/* The borrowed values of the items of a span, in order */
void
_PyEval_rop_borrow_items(const _PyRopSpan *span, PyValueBorrow *vals)
{
    _PyInterpreterFrame *frame = span->frame;
    for (int i = 0; i < span->count; i++) {
        vals[i] = PyValue_Borrow(frame->slots[_PyRopSpan_Slot(span, i)]);
    }
}

/* The event of the edge of the branch or jump word at site that the word
 * has committed to.  A callback that moves the frame leaves the word to run
 * in frame->return_pc, where the redirect exit goes on. */
static int
_PyRop_EdgeEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 _PyInstr *site, bool taken, int event)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(*site));
    _PyInstr *dest = taken ? site + 1 + _PyIR_FormatDistance(fmt, *site)
                           : site + 1 + fmt->fixed_words;
    frame->return_pc = dest;
    _PyIRObserverResult result = _PyIR_ObserveCommittedBranch(
        tstate, frame, site, site, dest, event,
        taken ? _PyIR_EDGE_TAKEN : _PyIR_EDGE_FALLTHROUGH);
    PyObject *exception = result.status < 0 ? PyErr_GetRaisedException() : NULL;
    frame->instr_ptr = result.next;
    if (result.status < 0) {
        PyErr_SetRaisedException(exception);
        return -1;
    }
    if (result.status > 0) {
        frame->return_pc = result.next;
    }
    return result.status;
}

/* A span has at most IR_FIELD_MAX + 1 homes, whose owners a close holds in an
 * array on the stack; a frame of that size is probed page by page on entry
 * (-fstack-clash-protection), a hundred instructions for a close of one
 * home.  The usual span is short, so it has the short array and the rare
 * long one its own function. */
#define CLOSE_SPAN_SHORT 8

#define CLOSE_SPAN_BODY(N) \
    PyValue taken[N]; \
    for (int i = 0; i < s->count; i++) { \
        int slot = _PyRopSpan_Slot(s, i); \
        taken[i] = _PyFrame_TakeHome(s->frame, &s->frame->slots[slot]); \
    } \
    for (int i = 0; i < s->count; i++) { \
        _PyValue_XCloseDraining(taken[i]); \
    }

static Py_NO_INLINE void
close_span_long(const _PyRopSpan *s)
{
    // Every home is cleared before any close runs a finalizer
    CLOSE_SPAN_BODY(IR_FIELD_MAX + 1)
}

void
_PyRop_CloseSpan(const _PyRopSpan *s)
{
    if (s->count > CLOSE_SPAN_SHORT) {
        close_span_long(s);
        return;
    }
    // Every home is cleared before any close runs a finalizer
    CLOSE_SPAN_BODY(CLOSE_SPAN_SHORT)
}

_PyRopSrcs
_PyRop_SrcsOfSpan(const _PyRopSpan *span)
{
    _PyInterpreterFrame *frame = span->frame;
    int nlocals = _PyCode_IRFixed(_PyFrame_GetCode(frame));
    assert(span->count <= _PY_ROP_MAX_SRCS);
    _PyRopSrcs s = {.frame = frame, .n = (uint8_t)span->count};
    for (int i = 0; i < span->count; i++) {
        int slot = _PyRopSpan_Slot(span, i);
        s.home[i] = &frame->slots[slot];
        s.local[i] = slot < nlocals;
    }
    return s;
}

Py_NO_INLINE PyAPI_FUNC(void)
_PyRop_RetireSources(const _PyRopSpan *span)
{
    _PyRopSrcs s = _PyRop_SrcsOfSpan(span);
    for (int i = 0; i < s.n; i++) {
        if (!s.local[i]) {
            PyValue_XCLOSE(_PyFrame_TakeHome(s.frame, s.home[i]));
        }
    }
}

/* The rest of the publish `d[] = v` (_PyRop_PublishItems()) from element
 * i, whose home displaced last, a value that _PyValue_DropNoDealloc() left
 * with no count, which gets it back before any code runs: up to a
 * park of homes at a time, every home is written before any value it
 * displaced is closed, so no code runs until the park is published (a
 * longer span's items are a held tuple's). */
Py_NO_INLINE void
_PyRop_PublishItemsRest(_PyInterpreterFrame *frame, const _PyIRWord *head,
                        int first, int count, int nhead, int fixed,
                        const PyValue *items, PyValue hold, int i,
                        PyValue last)
{
    _PyRopSpan d = {frame, head, first, count, nhead, fixed};
    _PyValue_RestoreLast(last);
    PyValue park[_PY_ROP_PARK];
    int parked = 0;
    park[parked++] = last;
    for (i++; i < d.count; i++) {
        if (parked == _PY_ROP_PARK) {
            for (int p = 0; p < parked; p++) {
                PyValue_XCLOSE(park[p]);
            }
            parked = 0;
        }
        PyValue *home = &d.frame->slots[_PyRopSpan_Slot(&d, i)];
        park[parked++] = _PyFrame_TakeHome(d.frame, home);
        _PyFrame_WriteHome(d.frame, home,
                           PyValue_DUP(PyValue_Borrow(items[i])));
    }
    for (int p = 0; p < parked; p++) {
        PyValue_XCLOSE(park[p]);
    }
    PyValue_XCLOSE(hold);
    /* The publish is done: the finalizers of what it displaced run */
    _PyFinalizerQueue_DrainPending(_PyThreadState_GET());
}

/* The gathers of the value spans (Tools/cases_generator/rop_generator.py) */
#define ROP_SPAN_DEFINITIONS
#include "generated_rop_spans.h"
