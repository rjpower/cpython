/* The VM routines (tiers87, C2): the shared paths of the interpreter that a
 * handler's transfer enters, the error routine and the plain generator
 * transfers (rule 13 keeps the others in the steps of
 * Python/ceval_generator.h).  Each routine is a function of the
 * interpreter, IR_TAIL_FN(NAME) (a tail call needs caller and callee of one
 * type), bound by the macros of Python/ceval_macros.h.  The routine's
 * operands, IR_ROUTINE_OPERAND(NAME), are the fields of the same names of
 * the activation, which the transfer that enters the routine writes.  A
 * routine leaves only through the macros that its binding defines:
 *
 *   GEN_DISPATCH()               run the word at next_instr in frame;
 *   GEN_STEP_JUMP(NAME, F, IP, V)
 *                                run a step of Python/ceval_generator.h and
 *                                what it returns;
 *   GEN_RAISED()                 unwind the error that a completion arm
 *                                reported in the activation;
 *   DISPATCH(), PROCESS_ERROR_AT(), IR_EXIT() and the IR_GEN_* transfers, as
 *                                in a handler.
 *
 * A chain of delegating frames is one transfer: a routine walks it in a loop,
 * tests the thread's share of the plain-transfer test once, and tests the
 * frame's share at each level.  The tables that tell the kind of transfer of
 * a word are in Python/ir_targets.h. */

/* The generator frame gen_dying has returned gen_value to frame, which
 * was current when it ran and is current again; the frame is unlinked and its
 * recursion debit is done.  Retire it, with the value held in C, and give the
 * value to the consumer.  A consumer that the evaluator entered from C takes it
 * as its return value.  The word of a frame that entered the generator is a
 * Send, whose completion arm runs in that frame with the value
 * (_PyEval_ir_complete, from the family's declaration, or its observer's in
 * the observing evaluator): it publishes the
 * completed value and the head to go on at, or raises or redirects
 * (IR_COMPLETED, which the completion of a plain frame, ROP_CALL_COMPLETE,
 * shares).  A
 * finalizer that runs during the retirement can redirect the resumer; a
 * changed pc or control generation is taken as a redirect. */
IR_ROUTINE(gen_return)
{
    _PyInterpreterFrame *dying = IR_ROUTINE_OPERAND(gen_dying);
    PyValue value = IR_ROUTINE_OPERAND(gen_value);
    int empty = IR_ROUTINE_OPERAND(gen_empty);
    _PyInstr *site = frame->instr_ptr;
    uint64_t generation = generator_control_generation(frame);
    _PyThreadState_UpdateLastProfiledFrame(tstate, dying, frame);
    PyGenObject *gen = _PyGen_GetGeneratorFromFrame(dying);
    PyAsyncGenASend *asend = gen->gi_async_step;
    gen->gi_async_step = NULL;
    FT_ATOMIC_STORE_INT8_RELEASE(gen->gi_frame_state, FRAME_CLEARED);
    assert(tstate->exc_info == &gen->gi_exc_state);
    tstate->exc_info = gen->gi_exc_state.previous_item;
    gen->gi_exc_state.previous_item = NULL;
    dying->previous = NULL;
    _PyFrame_ClearGenerator(gen, empty ? (int)_PyFrame_Exec(dying)->nfixed
                                       : _PyFrame_NumSlots(dying));
    /* The finalizers of the generator's slots (pycore_finalizer_queue.h),
     * with the consumer current; the checks below see what they changed.
     * They may run generators, so the return kind is set after them. */
    _PyFinalizerQueue_DrainPending(tstate);
    ((_PyThreadStateImpl *)tstate)->generator_return_kind = GENERATOR_RETURN;
    assert(frame == tstate->current_frame);
    if (Py_UNLIKELY(asend != NULL)) {
        PyAsyncGenObject *agen = (PyAsyncGenObject *)gen;
        FT_ATOMIC_STORE_INT8_RELAXED(agen->ag_closed, 1);
        FT_ATOMIC_STORE_INT8_RELAXED(asend->ags_state, AWAITABLE_STATE_CLOSED);
        FT_ATOMIC_STORE_INT8_RELEASE(agen->ag_running_async, 0);
        PyValue_XCLOSE(value);
        if (frame->owner == FRAME_OWNED_BY_INTERPRETER) {
            PyErr_SetNone(PyExc_StopAsyncIteration);
            _PyFrame_SetReturnValue(frame, PyValue_NULL);
            next_instr = frame->return_pc;
            LLTRACE_RESUME_FRAME();
            GEN_DISPATCH();
        }
        if (!_PyEval_MarkAsyncGenExhausted(tstate, frame)) {
            PyErr_SetNone(PyExc_StopAsyncIteration);
        }
        PROCESS_ERROR_AT(RAISE, 0, frame->instr_ptr);
    }
    if (frame->owner == FRAME_OWNED_BY_INTERPRETER) {
        _PyFrame_SetReturnValue(frame, value);
        next_instr = frame->return_pc;
        LLTRACE_RESUME_FRAME();
        GEN_DISPATCH();
    }
    if (frame->instr_ptr != site ||
        generator_control_generation(frame) != generation) {
        GEN_STEP_JUMP(GEN_REDIRECT_EFFECT, frame, frame->instr_ptr, value);
    }
    bool was_observed = IR_COMPLETIONS_OBSERVED(site);
    int status = _PyEval_ir_complete(tstate, frame, site, value, was_observed);
    if (!(status & _PyIR_RAISED)) {
        _PyFinalizerQueue_DrainPending(tstate);
    }
    if ((status & _PyIR_RAISED) || (status & _PyIR_REDIRECT) || was_observed) {
        IR_COMPLETED(site, status, GEN_DISPATCH);
    }
    else {
        _PyIRWord ir_consumer = FT_ATOMIC_LOAD_UINT64_RELAXED(*site);
        _PyInstr *ir_after = (status & _PyIR_BRANCH)
            ? site + 1 + _PyIR_FormatDistance(
                  _PyIR_FormatOf(IR_HANDLER(ir_consumer)), ir_consumer)
            : site + _PyIR_WordLength(ir_consumer);
        if (frame->return_pc == &_PyEval_SwitchWord) {
            _PyEval_SwitchDrop(tstate, frame);
        }
        frame->return_pc = ir_after;
        next_instr = frame->return_pc;
        LLTRACE_RESUME_FRAME();
        IR_SWITCH_TO_OBSERVING_AT(site, (status & _PyIR_BRANCH) != 0);
        GEN_DISPATCH();
    }
}

/* Direct `yield` from an async generator entered in-evaluator via
 * Send.AsyncGen: suspend the generator in FRAME_SUSPENDED, close its
 * PyAsyncGenASend awaitable and clear ag_running_async, then complete the
 * consumer's Send word directly with the yielded value. */
IR_ROUTINE(gen_async_yield)
{
    PyValue value = IR_ROUTINE_OPERAND(gen_value);
    _PyInterpreterFrame *yielding = frame;
    PyAsyncGenObject *agen = (PyAsyncGenObject *)_PyGen_GetGeneratorFromFrame(yielding);
    PyAsyncGenASend *asend = agen->ag_async_step;
    assert(asend != NULL);
    agen->ag_async_step = NULL;
    if (Py_UNLIKELY(agen->ag_yield_wrapped)) {
        value = _PyAsyncGen_UnwrapYieldValue(agen, value);
    }
    int suspend_state =
        (_PyIR_HandlerFamily[IR_HANDLER(yielding->instr_ptr[-1])] == IR_FAMILY_YieldFrom)
            ? FRAME_SUSPENDED_YIELD_FROM
            : FRAME_SUSPENDED;
    frame = _PyRop_SuspendFrame(tstate, yielding, yielding->instr_ptr, suspend_state);
    FT_ATOMIC_STORE_INT8_RELAXED(asend->ags_state, AWAITABLE_STATE_CLOSED);
    FT_ATOMIC_STORE_INT8_RELEASE(agen->ag_running_async, 0);
    assert(frame == tstate->current_frame);
    assert(frame->owner != FRAME_OWNED_BY_INTERPRETER);
    _PyInstr *site = frame->instr_ptr;
    bool was_observed = IR_COMPLETIONS_OBSERVED(site);
    int status = _PyEval_ir_complete(tstate, frame, site, value, was_observed);
    if (!(status & _PyIR_RAISED)) {
        _PyFinalizerQueue_DrainPending(tstate);
    }
    if ((status & _PyIR_RAISED) || (status & _PyIR_REDIRECT) || was_observed) {
        IR_COMPLETED(site, status, GEN_DISPATCH);
    }
    else {
        _PyIRWord ir_consumer = FT_ATOMIC_LOAD_UINT64_RELAXED(*site);
        _PyInstr *ir_after = (status & _PyIR_BRANCH)
            ? site + 1 + _PyIR_FormatDistance(
                  _PyIR_FormatOf(IR_HANDLER(ir_consumer)), ir_consumer)
            : site + _PyIR_WordLength(ir_consumer);
        if (frame->return_pc == &_PyEval_SwitchWord) {
            _PyEval_SwitchDrop(tstate, frame);
        }
        frame->return_pc = ir_after;
        next_instr = frame->return_pc;
        LLTRACE_RESUME_FRAME();
        IR_SWITCH_TO_OBSERVING_AT(site, (status & _PyIR_BRANCH) != 0);
        GEN_DISPATCH();
    }
}

/* An error at exit_next unwinds by the exception table, with the ingress
 * and checkpoint of exit_entry, and either runs the handler that it finds or
 * ends the activation. */
IR_ROUTINE(process_error)
{
    _PyIRErrorResult ir_error_result = _PyEval_ProcessError(
        tstate, frame, IR_ROUTINE_OPERAND(exit_next),
        IR_ROUTINE_OPERAND(exit_entry));
#if IR_OBSERVING && _Py_TRACE_RECORDING
    /* A raise in the recording activation aborts the recording */
    if (((_PyThreadStateImpl *)tstate)->trace_recording) {
        _PyTrace_RecordRaise(tstate,
                             ir_error_result.disposition == _PyIR_ERROR_HANDLED);
    }
#endif
    if (ir_error_result.disposition == _PyIR_ERROR_HANDLED) {
        frame = tstate->current_frame;
        next_instr = ir_error_result.next;
        /* A frame that unwound into the evaluator that its code does not
         * ask for goes on in the other one before any JIT handoff */
        IR_ERROR_SWITCH();
        /* A handler in code with live entries runs in its unit */
        IR_JIT_SWITCH();
        int opcode;
        DISPATCH();
    }
    IR_EXIT(PyValue_NULL);
}
