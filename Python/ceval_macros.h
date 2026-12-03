// Macros and other things needed by ceval.c and the generated arms

/* The compilation of the evaluator (Python/ceval_evaluator.h): 0 for the
 * normal one in Python/ceval_normal.c, 1 for the observing evaluator in
 * Python/ceval_observing.c. */
#ifndef IR_OBSERVING
#  define IR_OBSERVING 0
#endif
/* IR_COMPLETIONS_OBSERVED(SITE): whether the completion of the consumer's
 * word at SITE is its family's observer's, which the observing evaluator
 * runs where a tool observes the word (_PyEval_ir_complete) */
#if IR_OBSERVING
#  define IR_COMPLETIONS_OBSERVED(SITE) \
    ((_PyFrame_Observed(frame, (SITE)) & _PyIR_OBSERVE_EVENTS) != 0)
#else
#  define IR_COMPLETIONS_OBSERVED(SITE) 0
#endif

/* Use macros rather than inline functions, to make it as clear as possible
 * to the C compiler that the tracing check is a simple test then branch.
 * We want to be sure that the compiler knows this before it generates
 * the CFG.
 */

#ifdef WITH_DTRACE
#define OR_DTRACE_LINE | (PyDTrace_LINE_ENABLED() ? 255 : 0)
#else
#define OR_DTRACE_LINE
#endif

#ifdef Py_STATS
/* Count the entered handler, including IR-only and specialized targets.  The
 * previous handler, for pair counts, is the activation's. */
#define INSTRUCTION_STATS(op) \
    do { \
        int entry_opcode = (op); \
        int *last_handler = &IR_ACTIVATION()->last_handler; \
        assert(entry_opcode >= 0 && entry_opcode < IR_NUM_HANDLERS); \
        assert(_PyIR_HandlerFlags[entry_opcode] & _PyIR_H_DISPATCH); \
        assert(*last_handler >= 0 && *last_handler < IR_NUM_HANDLERS); \
        assert(*last_handler == 0 || \
               (_PyIR_HandlerFlags[*last_handler] & _PyIR_H_DISPATCH)); \
        PyStats *s = _PyStats_GET(); \
        if (s != NULL) { \
            s->opcode_stats[entry_opcode].execution_count++; \
            s->opcode_stats[*last_handler].pair_count[entry_opcode]++; \
        } \
        *last_handler = entry_opcode; \
    } while (0)
#else
#define INSTRUCTION_STATS(op) ((void)0)
#endif

/* The interpreter is a set of functions, one per handler, label and VM
 * routine, of one type (Python/ceval_tail.h), and dispatch is a guaranteed
 * tail call through the table of the evaluator's compilation
 * (Python/ceval_evaluator.h).  The interpreter's state is the functions'
 * parameters, which the calling convention keeps in registers, so a handler
 * that makes a call on a cold path costs nothing on its fast path.  The
 * state is:
 *
 *   frame       the executing frame, tstate->current_frame; a handler that
 *               switches frames assigns it before it dispatches;
 *   tstate      the thread state;
 *   next_instr  the word to run next;
 *   ir_word     the word of the instruction, which dispatch loads and from
 *               which the handler decodes its fields, IR_A(ir_word) and so
 *               on (Include/internal/pycore_ir.h).
 *
 * None has its address taken: that would put it in memory in every handler
 * and add a stack-protector canary.  A handler never reloads one after a
 * call that cannot change it.  Helpers take values and return a value, a
 * status or a {frame, next} pair; none jumps into the interpreter.
 *
 * A handler that runs another on the same word, as a specialisation that
 * deoptimises to its family head does, tail-calls it with ir_word
 * unchanged, so the other handler finds the same fields.
 *
 * The bodies leave only through the transfer macros below, which this file
 * binds for the evaluator; the evaluator's shared paths are the VM routines
 * of Python/ceval_routines.h. */

#define TARGET(op) IR_TAIL_FN(op)

/* The evaluator's binding of the VM routines (Python/ceval_routines.h): a
 * routine is a function of the interpreter, and its operands
 * (IR_ROUTINE_OPERAND), and the error routine's origin and entry, travel in
 * the activation. */
#define IR_ROUTINE(NAME) IR_TAIL_FN(NAME)
#define IR_ROUTINE_OPERAND(NAME) (IR_ACTIVATION()->NAME)
/* A routine's dispatch follows a frame switch (a generator's return to its
 * resumer): in the frame's unit if its code has live entries */
#define GEN_DISPATCH() \
    do { \
        int opcode; \
        IR_JIT_SWITCH(); \
        DISPATCH(); \
    } while (0)
#define GEN_STEP_JUMP(NAME, F, IP, V) \
    IR_STEP_DONE(_PyEval_ir_##NAME(tstate, (F), (IP), _PyValue_ToTransferWord(V)))
/* The error that a completion arm reported in the activation: unwind it */
#define GEN_RAISED() JUMP_TO_LABEL(process_error)

/* The consumer's word at SITE has completed with STATUS (a completion arm of
 * Python/ceval_steps.c): it raised, or the frame's control moved (a redirect:
 * go on at return_pc), or the frame goes on at the word after the word, at
 * its target after a branch, with its pc and return_pc there.  GO() goes on
 * at return_pc: the tail of gen_return (GEN_DISPATCH) and of a plain frame's
 * completion (ROP_CALL_COMPLETE, IR_REDIRECT, which a compiled copy's
 * stencil may leave by). */
#define IR_COMPLETED(SITE, STATUS, GO) \
    do { \
        if ((STATUS) & _PyIR_RAISED) { \
            GEN_RAISED(); \
        } \
        if (!((STATUS) & _PyIR_REDIRECT)) { \
            _PyIRWord ir_consumer = FT_ATOMIC_LOAD_UINT64_RELAXED(*(SITE)); \
            _PyInstr *ir_after = ((STATUS) & _PyIR_BRANCH) \
                ? (SITE) + 1 + _PyIR_FormatDistance( \
                      _PyIR_FormatOf(IR_HANDLER(ir_consumer)), ir_consumer) \
                : (SITE) + _PyIR_WordLength(ir_consumer); \
            frame->instr_ptr = frame->return_pc = ir_after; \
        } \
        next_instr = frame->return_pc; \
        LLTRACE_RESUME_FRAME(); \
        GO(); \
    } while (0)

/* ROP_CALL_COMPLETE: the transfer row frame.CompleteCall.  The value that
 * the child left in the caller's discard slot is the child's: the completion
 * of the word at the caller's pc (a word that entered the child with
 * `complete A`) takes it, as gen_return's does for a generator. */
#define ROP_CALL_COMPLETE(CALLER) \
    do { \
        _PyInterpreterFrame *ir_consumer_frame = (CALLER); \
        _PyInstr *ir_site = ir_consumer_frame->instr_ptr; \
        PyValue *ir_home = &_PyFrame_Slots(ir_consumer_frame)[ \
            _PyFrame_DiscardSlot(ir_consumer_frame)]; \
        PyValue ir_result = *ir_home; \
        *ir_home = PyValue_NULL; \
        int ir_done = _PyEval_ir_complete(tstate, ir_consumer_frame, ir_site, \
                                          ir_result, IR_COMPLETIONS_OBSERVED(ir_site)); \
        /* The completion's closes queued their finalizers, which run before \
         * the frame goes on, as after the deliver of a return */ \
        if (!(ir_done & _PyIR_RAISED)) { \
            ROP_LEAF_DRAIN(); \
        } \
        IR_COMPLETED(ir_site, ir_done, IR_COMPLETE_GO); \
    } while (0)

/* The completion's static word runs in the evaluator: the frame goes on at
 * return_pc in its code's unit, as a generator's resumer does (GEN_DISPATCH),
 * so that a loop that calls a completing word stays in its unit */
#define IR_COMPLETE_GO() \
    do { \
        IR_JIT_SWITCH(); \
        IR_REDIRECT(); \
    } while (0)

/* The generator transfers.  The plain send, yield and return of a delegation
 * chain run in the VM routine gen_return (Python/ceval_routines.h): a
 * handler passes the routine its operands, in the activation.  A transfer
 * that is not plain, because a callback or a hook must
 * observe it, runs the steps of
 * Python/ceval_generator.h (rule 13): functions that take the value that
 * they transfer as the word of their call, and return the frame and next
 * word to run.  A handler calls one with IR_GEN_JUMP() by name and runs what
 * it returns. */
#define IR_STEP_DONE(STEP) \
    do { \
        _PyIRTransfer ir_t = (STEP); \
        frame = ir_t.frame; \
        next_instr = ir_t.next; \
        if (next_instr == NULL) { \
            JUMP_TO_LABEL(process_error); \
        } \
        int opcode; \
        IR_DISPATCH_SWITCHED(); \
    } while (0)
#define IR_GEN_JUMP(NAME, F, IP, V) \
    IR_STEP_DONE(_PyEval_ir_##NAME(tstate, (F), (IP), _PyValue_ToTransferWord(V)))

/* The generator frame DYING has returned V and been unlinked and debited;
 * frame is its resumer.  EMPTY: the return is the certified
 * RETURN_VALUE_EMPTY, so that only the locals of DYING own values. */
#define IR_GEN_RETURN(V, DYING, EMPTY) \
    do { \
        _PyEvalActivation *ir_gen = IR_ACTIVATION(); \
        ir_gen->gen_value = (V); \
        ir_gen->gen_dying = (DYING); \
        ir_gen->gen_empty = (EMPTY); \
        JUMP_TO_LABEL(gen_return); \
    } while (0)

/* The frame transfers of the register instructions (Python/register_ops),
 * over the evaluator's bindings of DISPATCH_INLINED, DISPATCH and
 * IR_GEN_RETURN.
 *
 * ROP_ENTER: `exit enter(NEW) resume P`, after frame.EnterLinks
 * (Python/register_ops/lib/thread.rop) linked NEW under the caller and took
 * its unit of the budget: NEW starts.
 * ROP_RETURN: `exit return(CALLER, HEAD)`.  The value is in the caller's
 * slot already, and the caller goes on at HEAD, in its code's unit if it
 * has live entries (IR_JIT_SWITCH()).
 * ROP_GEN_RETURN: `tail generator_return(CALLER, V, DYING)`;
 * ROP_GEN_RETURN_EMPTY: generator_return_empty's, for a frame whose scratch
 * is vacant, whose retirement clears only its fixed slots. */
#define ROP_ENTER(NEW) DISPATCH_INLINED(NEW)
#define ROP_RETURN(CALLER, HEAD) \
    do { \
        frame = (CALLER); \
        next_instr = (HEAD); \
        IR_JIT_SWITCH(); \
        LLTRACE_RESUME_FRAME(); \
        IR_DISPATCH_SWITCHED(); \
    } while (0)
#define ROP_GEN_RETURN(CALLER, V, DYING) \
    do { \
        frame = (CALLER); \
        IR_GEN_RETURN((V), (DYING), 0); \
    } while (0)
#define ROP_GEN_RETURN_EMPTY(CALLER, V, DYING) \
    do { \
        frame = (CALLER); \
        IR_GEN_RETURN((V), (DYING), 1); \
    } while (0)

/* ROP_YIELD: `exit yield(V) resume P` of a Yield word, ROP_YIELD_FROM of a
 * YieldFrom word (a delegation, which suspends in the state that a throw into
 * it must forward).  The generator suspends and V goes to its consumer's
 * return slot, as the consumer's frame, which the generator's return_slot
 * and its next word record for the resumption: SLOT is the home that the
 * value sent in takes when it resumes, P's definition.  The suspension is a
 * delegation chain's (pyjit G4): every plain consumer that would run its
 * yield-from loop's chain(resume) word suspends too, and V goes to the last
 * consumer (_PyRop_SuspendChain, Python/ceval_leaves.h). */
#define ROP_SUSPEND(V, SLOT, STATE) \
    do { \
        PyValue rop_yielded = (V); \
        DTRACE_FUNCTION_RETURN(); \
        frame->return_slot = (uint16_t)(SLOT); \
        ((_PyThreadStateImpl *)tstate)->generator_return_kind = GENERATOR_YIELD; \
        frame = _PyRop_SuspendFrame(tstate, frame, this_instr + 1, (STATE)); \
        frame = _PyRop_SuspendChain(tstate, frame); \
        next_instr = frame->return_pc; \
        LLTRACE_RESUME_FRAME(); \
        IR_STORE_RETURN(rop_yielded); \
        IR_DISPATCH_SWITCHED(); \
    } while (0)
#define ROP_YIELD(V, SLOT) ROP_SUSPEND((V), (SLOT), FRAME_SUSPENDED)
#define ROP_YIELD_FROM(V, SLOT) ROP_SUSPEND((V), (SLOT), FRAME_SUSPENDED_YIELD_FROM)

/* A call in place of a jump, which must not grow the C stack: a chain of
 * deoptimisations or frame entries stays one C frame deep. */
#define Py_MUSTTAIL __attribute__((musttail))

/* The frame's pc (instr_ptr), rule HT-R1: the generator publishes it before
 * the first escape point of an arm's path (a call that may allocate, raise,
 * release, poll, run Python or switch frames, a row that takes the frame, a
 * close that may deallocate, an exit to a routine that reads it), not on
 * entry: what reads it (a traceback, f_lineno, tracemalloc, a finalizer, the
 * call protocol) runs only from there.  An arm without one, such as an
 * integer add, never stores it.  The observing evaluator stores it on entry
 * for every arm, as its LINE events compare the word with the one that ran
 * last, and needs no other store. */
#if IR_OBSERVING
#  define IR_PUBLISH_IP() ((void)0)
#  define IR_PUBLISH_IP_ENTRY() (frame->instr_ptr = next_instr)
#else
#  define IR_PUBLISH_IP() (frame->instr_ptr = this_instr)
#  define IR_PUBLISH_IP_ENTRY() ((void)0)
#endif
/* The word's frame had its control moved while it ran (a callback's jump of
 * the frame, with the continuation in return_pc): go on there.  The word's
 * results were discarded before. */
#define IR_REDIRECT() \
    do { \
        next_instr = frame->return_pc; \
        IR_DISPATCH_REDIRECTED(); \
    } while (0)
/* A register instruction's branch or jump: go on at the word its target
 * operand names (a stub reports BRANCH instead, Tools/cases_generator/rop_generator.py) */
#define IR_BRANCH(TARGET) \
    do { \
        next_instr = (TARGET); \
        DISPATCH(); \
    } while (0)
#define DISPATCH_GOTO() \
    do { \
        Py_MUSTTAIL return ir_tail_table[opcode](tstate, frame, next_instr, ir_word); \
    } while (0)
/* The closes before an arm's dispatching exit (Tools/cases_generator/rop_cgen.py,
 * lower_tail_closes).  Each drops its count inline
 * (_PyValue_DropNoDealloc()); a value left with no count is not
 * deallocated, and the arm goes to its cold block COLD, which parks it, and
 * each later close's value left with no count, in the activation and
 * leaves through the VM routine close_dispatch (Python/ceval_evaluator.h),
 * which gives them their last counts back and closes them in order, then
 * dispatches.  No code runs between the decrement and the restore, and no
 * arm calls on its way to its next word. */
#define ROP_TAIL_CLOSE(V, COLD) \
    do { \
        if (Py_UNLIKELY(_PyValue_DropNoDealloc(V))) { \
            goto COLD; \
        } \
    } while (0)
#define ROP_TAIL_PARK_FIRST(V) \
    do { \
        _PyEvalActivation *ir_tail = IR_ACTIVATION(); \
        ir_tail->tail_close[0] = (V); \
        ir_tail->tail_closes = 1; \
    } while (0)
#define ROP_TAIL_PARK(V) \
    do { \
        PyValue ir_parked = (V); \
        if (_PyValue_DropNoDealloc(ir_parked)) { \
            _PyEvalActivation *ir_tail = IR_ACTIVATION(); \
            ir_tail->tail_close[ir_tail->tail_closes++] = ir_parked; \
        } \
    } while (0)
/* The drain point of a runs_python leaf (pycore_finalizer_queue.h), right
 * after the leaf returns */
#define ROP_LEAF_DRAIN() _PyFinalizerQueue_DrainPending(tstate)
#define ROP_TAIL_DISPATCH() JUMP_TO_LABEL(close_dispatch)
#define ROP_TAIL_BRANCH(T) \
    do { \
        next_instr = (T); \
        JUMP_TO_LABEL(close_dispatch); \
    } while (0)
/* An error leaves the handler for the routine process_error, which unwinds
 * by the exception table and either dispatches at the handler found or ends
 * the activation. */
#define PROCESS_ERROR_AT(ingress, checkpoint, origin) \
    do { \
        _PyEvalActivation *ir_exit = IR_ACTIVATION(); \
        ir_exit->exit_next = (origin); \
        ir_exit->exit_entry = \
            _PyIR_ERROR_ENTRY(_PyIR_ERROR_INGRESS_##ingress, checkpoint); \
        JUMP_TO_LABEL(process_error); \
    } while (0)
/* The activation ends with the value V (INTERPRETER_EXIT, or an error that no
 * handler catches).  In the observing evaluator, the end of the recording
 * activation ends its recording (Python/trace_record.c). */
#if IR_OBSERVING && _Py_TRACE_RECORDING
#  define IR_EXIT(V) \
    do { \
        if (((_PyThreadStateImpl *)tstate)->trace_recording) { \
            _PyTrace_RecordExit(tstate); \
        } \
        return (V); \
    } while (0)
#else
#  define IR_EXIT(V) return (V)
#endif
#define JUMP_TO_LABEL(name) IR_TAIL_GOTO(name)
/* A specialisation deoptimises to its family head, which runs the word
 * again from its start.  The observing evaluator tells a recording that the
 * generic arm runs the word (Python/trace_record.c). */
#if IR_OBSERVING && _Py_TRACE_RECORDING
#  define JUMP_TO_PREDICTED(name) \
    do { \
        if (Py_UNLIKELY(((_PyThreadStateImpl *)tstate)->trace_recording)) { \
            _PyTrace_RecordMiss(tstate, frame, this_instr, ROP_HANDLER_##name); \
        } \
        Py_MUSTTAIL return IR_TAIL_ID(name)(tstate, frame, this_instr, ir_word); \
    } while (0)
#else
#  define JUMP_TO_PREDICTED(name) \
    do { \
        Py_MUSTTAIL return IR_TAIL_ID(name)(tstate, frame, this_instr, ir_word); \
    } while (0)
#endif

/* The activation of the evaluation loop that runs the handler
 * (_PyEvalActivation, Include/internal/pycore_ceval.h) */
#define IR_ACTIVATION() (((_PyThreadStateImpl *)tstate)->eval_activation)

/* Whether frame runs the executing copy of its code, as it must at every
 * dispatch (pyjit/design/register-ir.md 1.10).  An entry frame runs the
 * trampoline's words and has no code.  A frame at its Start word may be
 * unstarted, with no code yet: its exec names the code. */
#define IR_EXECUTING_COPY_OK(frame) \
    (_PyIR_IsStartWord(*(frame)->instr_ptr) \
     ? ((const _PyCodeExec *)(frame)->ir_words - 1)->code->_co_exec == \
           (const _PyCodeExec *)(frame)->ir_words - 1 \
     : ((frame)->owner == FRAME_OWNED_BY_INTERPRETER || \
        (_PyFrame_GetCode(frame)->_co_exec != NULL && \
         (frame)->ir_words == _PyFrame_GetCode(frame)->_co_exec->words)))

/* PRE_DISPATCH_GOTO() checks the handlers' state and does lltrace if
 * enabled, in a debug build.  Normally a no-op.  The first check fails if a
 * handler switches frames without assigning the new one to frame. */
#ifdef Py_DEBUG
#define PRE_DISPATCH_GOTO() \
    assert(frame == tstate->current_frame); \
    assert(IR_EXECUTING_COPY_OK(frame)); \
    if (frame->lltrace >= 5) { \
        lltrace_instruction(frame, next_instr, opcode); }
#else
#define PRE_DISPATCH_GOTO() ((void)0)
#endif

#ifdef Py_DEBUG
#define LLTRACE_RESUME_FRAME() \
do { \
    int lltrace = maybe_lltrace_resume_frame(frame, GLOBALS()); \
    frame->lltrace = lltrace; \
} while (0)
#else
#define LLTRACE_RESUME_FRAME() ((void)0)
#endif

#ifdef Py_GIL_DISABLED
#define QSBR_QUIESCENT_STATE(tstate) _Py_qsbr_quiescent_state(((_PyThreadStateImpl *)tstate)->qsbr)
#else
#define QSBR_QUIESCENT_STATE(tstate)
#endif


/* Dispatch the word at next_instr.  The observing evaluator first tests
 * what monitoring observes at the word and the thread's recording bit
 * (observe_word, Python/ceval_evaluator.h): one load and one OR more than
 * the observed test.  The normal one reads neither.  The switch word and
 * the completion word are no words of the code, and nothing observes or
 * records them. */
#if IR_OBSERVING && _Py_TRACE_RECORDING
#define DISPATCH() \
    { \
        NEXTOPARG(); \
        PRE_DISPATCH_GOTO(); \
        if (opcode != IR_H_SWITCH && opcode != ROP_HANDLER_Completion_Call && \
            (_PyFrame_Observed(frame, next_instr) | \
             ((_PyThreadStateImpl *)tstate)->trace_recording)) { \
            JUMP_TO_LABEL(observe_word); \
        } \
        DISPATCH_GOTO(); \
    }
#elif IR_OBSERVING
#define DISPATCH() \
    { \
        NEXTOPARG(); \
        PRE_DISPATCH_GOTO(); \
        if (opcode != IR_H_SWITCH && opcode != ROP_HANDLER_Completion_Call && \
            _PyFrame_Observed(frame, next_instr)) { \
            JUMP_TO_LABEL(observe_word); \
        } \
        DISPATCH_GOTO(); \
    }
#else
#define DISPATCH() \
    { \
        NEXTOPARG(); \
        PRE_DISPATCH_GOTO(); \
        DISPATCH_GOTO(); \
    }
#endif

/* A leaf's case edge whose outcome leaves no mark on the next word or the
 * logged facts (Tools/cases_generator/rop_record.py): the observing
 * evaluator appends K to the word's case trail while the thread records
 * (Python/trace_record.c); every other compilation expands it to nothing. */
#if IR_OBSERVING && _Py_TRACE_RECORDING
#  define IR_LOG_CASE(K) \
    do { \
        if (Py_UNLIKELY(((_PyThreadStateImpl *)tstate)->trace_recording)) { \
            _PyTrace_LogCase(tstate, (K)); \
        } \
    } while (0)
#else
#  define IR_LOG_CASE(K) ((void)0)
#endif

/* A monitoring callback redirected the frame (a debugger's f_lineno jump):
 * the word leaves for frame->instr_ptr, the redirect exit */
#define DISPATCH_REDIRECT() \
    do { \
        next_instr = frame->instr_ptr; \
        IR_DISPATCH_REDIRECTED(); \
    } while (0)

#define DISPATCH_SAME_OPARG() \
    { \
        opcode = IR_HANDLER(*next_instr); \
        PRE_DISPATCH_GOTO(); \
        DISPATCH_GOTO(); \
    }

/* The event of an instrumented instruction that follows its effect (rule 12)
 * runs in a cold function, _PyEval_ir_event_edge(), which returns the word to run or
 * no word for an error that the activation describes. */
#define IR_OBSERVE_EDGE(SOURCE, NEXT, EVENT, EDGE) \
    IR_STEP_DONE(_PyEval_ir_event_edge(tstate, frame, this_instr, \
                                       (SOURCE), (NEXT), (EVENT), (EDGE)))

/* Whether NEW, the frame that an arm enters, is linked below frame: its
 * child, the child of an __init__ call's cleanup frame, or the deepest
 * frame of a delegation chain (_PyRop_EnterChain) */
static inline bool
_PyRop_EntersBelow(_PyInterpreterFrame *new_frame, _PyInterpreterFrame *frame)
{
    for (_PyInterpreterFrame *f = new_frame->previous; f != NULL; f = f->previous) {
        if (f == frame) {
            return true;
        }
    }
    return false;
}

#define DISPATCH_INLINED(NEW_FRAME)                              \
    do {                                                         \
        assert(!IS_PEP523_HOOKED(tstate));                       \
        assert(_PyRop_EntersBelow((NEW_FRAME), frame));          \
        frame = (NEW_FRAME);                                     \
        assert(tstate->current_frame == frame);                  \
        CALL_STAT_INC(inlined_py_calls);                         \
        IR_ENTER_FRAME();                                        \
    } while (0)

/* Code access macros */

#define NEXTOPARG()  do { \
        ir_word = FT_ATOMIC_LOAD_UINT64_RELAXED(*next_instr); \
        opcode = IR_HANDLER(ir_word); \
    } while (0)

/* JUMPBY makes the generator identify the instruction as a jump. SKIP_OVER is
 * for advancing to the next instruction, taking into account cache entries
 * and skipped instructions.
 */
#define JUMPBY(x)       (next_instr += (x))
/* The word at absolute index T, the target of a jump, and a jump there. */
#define JUMP_TARGET(T)  (IR_CHECK_BLOCK(), frame->ir_words + (T))
#define JUMPTO(T)       (next_instr = JUMP_TARGET(T))
#define SKIP_OVER(x)    (next_instr += (x))



/* Data access macros */
#define FRAME_CO_CONSTS (_PyFrame_GetCode(frame)->co_consts)

/* Local variable macros */

/* The frame's slots, which the IR's fields index.  Handlers read them from
 * the frame where used: a register for them would be one more value live
 * across every dispatch. */
#define IR_SLOTS()      (frame->base)
#define GETLOCAL(i)     (IR_SLOTS()[i])



// Try to lock an object in the free threading build, if it's not already
// locked. Use with a DEOPT_IF() to deopt if the object is already locked.
// These are no-ops in the default GIL build. The general pattern is:
//
// DEOPT_IF(!LOCK_OBJECT(op));
// if (/* condition fails */) {
//     UNLOCK_OBJECT(op);
//     DEOPT_IF(true);
//  }
//  ...
//  UNLOCK_OBJECT(op);
//
// NOTE: The object must be unlocked on every exit code path and you should
// avoid any potentially escaping calls (like PyValue_CLOSE) while the
// object is locked.
#ifdef Py_GIL_DISABLED
#  define LOCK_OBJECT(op) PyMutex_LockFast(&(_PyObject_CAST(op))->ob_mutex)
#  define UNLOCK_OBJECT(op) PyMutex_Unlock(&(_PyObject_CAST(op))->ob_mutex)
#else
#  define LOCK_OBJECT(op) (1)
#  define UNLOCK_OBJECT(op) ((void)0)
#endif

#define GLOBALS() frame->f_globals
#define BUILTINS() _PyFrame_GetBuiltins(frame)
#define LOCALS() frame->f_locals

#if defined(WITH_DTRACE) && !defined(Py_BUILD_CORE_MODULE)
static void dtrace_function_entry(_PyInterpreterFrame *);
void _PyEval_dtrace_function_return(_PyInterpreterFrame *);

#define DTRACE_FUNCTION_ENTRY()  \
    if (PyDTrace_FUNCTION_ENTRY_ENABLED()) { \
        dtrace_function_entry(frame); \
    }

#define DTRACE_FUNCTION_RETURN() \
    if (PyDTrace_FUNCTION_RETURN_ENABLED()) { \
        _PyEval_dtrace_function_return(frame); \
    }
#define DTRACE_FUNCTION_RETURN_EXPR() \
    (PyDTrace_FUNCTION_RETURN_ENABLED() ? _PyEval_dtrace_function_return(frame) \
                                        : (void)0)
#else
#define DTRACE_FUNCTION_ENTRY() ((void)0)
#define DTRACE_FUNCTION_RETURN() ((void)0)
#define DTRACE_FUNCTION_RETURN_EXPR() ((void)0)
#endif

/* Counters live in feedback entries (pycore_feedback.h).  fb is the entry
 * header of the instruction, or NULL if it has none, which never triggers.
 * Entry 0, the header that the sites without an entry share, never triggers
 * either: its counter is unreachable (make_exec() in ir.c), which
 * backoff_counter_triggers() never reports, so nothing after a trigger
 * writes past a header there (asserted where a handler gets its entry,
 * IR_FB()).  Every specializing op tests and advances its
 * counter with these two functions. */
static inline int
_PyFb_CounterTriggers(_PyFbHeader *fb)
{
    return fb != NULL && backoff_counter_triggers(fb->counter);
}

static inline void
_PyFb_AdvanceCounter(_PyFbHeader *fb)
{
    if (fb == NULL) {
        return;
    }
#ifdef Py_GIL_DISABLED
    /* Counters are unreachable when thread-local bytecode is disabled,
     * so there is no need to update them. */
    if (backoff_counter_is_unreachable(fb->counter)) {
        return;
    }
#endif
    fb->counter = advance_backoff_counter(fb->counter);
}

/* The `tick` row (Python/register_ops/lib/call.rop): quiet when the counter has
 * not triggered, which advances it. */
static inline bool
_PyFb_TickQuiet(_PyFbHeader *fb)
{
    if (_PyFb_CounterTriggers(fb)) {
        return false;
    }
    _PyFb_AdvanceCounter(fb);
    return true;
}

#define UNBOUNDLOCAL_ERROR_MSG \
    "cannot access local variable '%s' where it is not associated with a value"
#define UNBOUNDFREE_ERROR_MSG \
    "cannot access free variable '%s' where it is not associated with a value" \
    " in enclosing scope"
#define NAME_ERROR_MSG "name '%.200s' is not defined"

/* The start of frame: past the recursion limit, RecursionError (or a fatal
 * error past the headroom of a handler) */
static inline int _Py_EnterRecursivePy(PyThreadState *tstate,
                                       _PyInterpreterFrame *frame) {
    return Py_UNLIKELY(frame->depth > tstate->py_recursion_limit) &&
        _Py_CheckRecursiveCallPy(tstate, frame->depth);
}

/* Implementation of "macros" that modify the instruction pointer,
 * stack pointer, or frame pointer. */

#define LOAD_IP(OFFSET) do { \
        next_instr = frame->instr_ptr + (OFFSET); \
    } while (0)

/* There's no STORE_IP(), it's inlined by the code generator. */


/* Value/object bridge macros */

static inline bool
IS_PEP523_HOOKED(PyThreadState *tstate)
{
    return tstate->interp->eval_frame != NULL;
}

/* Store the attribute that SET_FUNCTION_ATTRIBUTE's oparg selects into its
 * slot of the function, which takes the attribute's reference. */
static inline void
_PyFunction_StoreAttribute(PyFunctionObject *func, int oparg, PyObject *attr)
{
    size_t offset = _Py_FunctionAttributeOffsets[oparg];
    assert(offset != 0);
    PyObject **ptr = (PyObject **)(((char *)func) + offset);
    assert(*ptr == NULL);
    *ptr = attr;
}

/* Whether the thread has an event for _Py_HandlePending(): one load and test
 * of its eval breaker, the periodic checks' fast path. */
static inline bool
_Py_EvalBreakerHasEvents(PyThreadState *tstate)
{
    return (_Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker) & _PY_EVAL_EVENTS_MASK) != 0;
}

/* The thread's eval breaker: its event bits and the global instrumentation
 * version, by a relaxed load as _Py_EvalBreakerHasEvents() reads it.  The
 * entry check of a frame (_RESUME_CHECK) compares it with the frame's
 * code's version: equal when no event is pending and the code is
 * instrumented as the interpreter is. */
static inline uintptr_t
_Py_EvalBreaker(PyThreadState *tstate)
{
    return _Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker);
}

/* The instrumentation version of the code that frame runs, by an acquire
 * load.  It has no event bits, so the eval breaker equals it only when no
 * event is pending. */
static inline uintptr_t
_PyFrame_CodeInstrumentationVersion(_PyInterpreterFrame *frame)
{
    uintptr_t version = FT_ATOMIC_LOAD_UINTPTR_ACQUIRE(
        _PyFrame_GetCode(frame)->_co_instrumentation_version);
    assert((version & _PY_EVAL_EVENTS_MASK) == 0);
    return version;
}
#define FRAME_CODE_INSTRUMENTATION_VERSION() _PyFrame_CodeInstrumentationVersion(frame)

static inline int
check_periodics(PyThreadState *tstate) {
    _Py_CHECK_EMSCRIPTEN_SIGNALS_PERIODICALLY();
    QSBR_QUIESCENT_STATE(tstate);
    if (_Py_EvalBreakerHasEvents(tstate)) {
        return _Py_HandlePending(tstate);
    }
    return 0;
}

/* The handling of a pending event after an instruction: the flag test stays
 * in the handler and the rest runs here, out of line. */
static Py_NO_INLINE _Py_COLD_FUNCTION int
handle_periodics_at_end(PyThreadState *tstate, _PyInterpreterFrame *frame) {
    return _Py_HandlePending(tstate);
}

static inline int
check_periodics_at_end(PyThreadState *tstate, _PyInterpreterFrame *frame) {
    _Py_CHECK_EMSCRIPTEN_SIGNALS_PERIODICALLY();
    QSBR_QUIESCENT_STATE(tstate);
    if (Py_UNLIKELY(_Py_EvalBreakerHasEvents(tstate))) {
        return handle_periodics_at_end(tstate, frame);
    }
    return 0;
}

// Mark the generator as executing. Returns true if the state was changed,
// false if it was already executing or finished.
static inline bool
gen_try_set_executing(PyGenObject *gen)
{
#ifdef Py_GIL_DISABLED
    if (!_PyObject_IsUniquelyReferenced((PyObject *)gen)) {
        int8_t frame_state = _Py_atomic_load_int8_relaxed(&gen->gi_frame_state);
        while (frame_state < FRAME_SUSPENDED_YIELD_FROM_LOCKED) {
            if (_Py_atomic_compare_exchange_int8(&gen->gi_frame_state,
                                                 &frame_state,
                                                 FRAME_EXECUTING)) {
                return true;
            }
        }
        // NB: We return false for FRAME_SUSPENDED_YIELD_FROM_LOCKED as well.
        // That case is rare enough that we can just handle it in the deopt.
        return false;
    }
#endif
    // Use faster non-atomic modifications in the GIL-enabled build and when
    // the object is uniquely referenced in the free-threaded build.
    if (gen->gi_frame_state < FRAME_EXECUTING) {
        assert(gen->gi_frame_state != FRAME_SUSPENDED_YIELD_FROM_LOCKED);
        gen->gi_frame_state = FRAME_EXECUTING;
        return true;
    }
    return false;
}

/* Whether a specialized send or loop step can claim gen for the frame that
 * it pushes: gen is created or suspended, and no other thread holds it.  A
 * read, for the handler's guard; gen_claim() then claims it. */
static inline bool
gen_may_claim(PyGenObject *gen)
{
    int8_t frame_state = FT_ATOMIC_LOAD_INT8_RELAXED(gen->gi_frame_state);
#ifndef Py_GIL_DISABLED
    assert(frame_state != FRAME_SUSPENDED_YIELD_FROM_LOCKED);
#endif
    return frame_state < _PyGen_CLAIM_BOUND;
}

/* Claim gen, which gen_may_claim() accepted.  With the GIL the claim is a
 * store.  Free-threaded, another thread can claim gen between the guard and
 * the claim; gen is then executing, and the claim raises what the generic
 * send raises for an executing generator, and returns 0. */
static inline int
gen_claim(PyThreadState *tstate, PyGenObject *gen)
{
#ifdef Py_GIL_DISABLED
    if (!gen_try_set_executing(gen)) {
        _PyErr_SetString(tstate, PyExc_ValueError,
                         PyCoro_CheckExact(gen) ? "coroutine already executing"
                                                : "generator already executing");
        return 0;
    }
#else
    (void)tstate;
    gen->gi_frame_state = FRAME_EXECUTING;
#endif
    return 1;
}

/* Operands of the register IR handlers (Python/register_ops).
 * F is the value of a field, IR_A(ir_word) and so on.  The result and input
 * macros take the word W and the letter X of the field instead, so that they
 * test the word's slot-class flag. */

/* The slot that a slot field names, an lvalue. */
#define IR_SLOT(F) (IR_SLOTS()[(F)])

/* The reads and writes of home H, the slot I after the one that field X of
 * the word names (H is &IR_SLOT(IR_X(ir_word) + I)).  The baseline JIT's
 * stencils address the home by its displacement in the frame's slots, a
 * hole of the field (Python/jit_stencils.c). */
#define IR_HOME_LOAD(H, X, I) (*(H))
#define IR_HOME_WRITE(H, X, I, V) _PyFrame_WriteHome(frame, (H), (V))
#define IR_HOME_TAKE(H, X, I) _PyFrame_TakeHome(frame, (H))

/* Whether field F names a local, a cell, a free variable or the frame's
 * discard slot (a hidden local) rather than a temporary: the executing copy
 * keeps the count of such slots in its header.  An input read through
 * a local is borrowed in place and never released; one read through a
 * temporary dies with the instruction, and the handler detaches it
 * (IR_DETACH) after its effect.  A result written through a local or the
 * discard slot releases the slot's old value (IR_STORE_DST). */
#define IR_NFIXED() \
    ((int)(((const _PyCodeExec *)frame->ir_words) - 1)->nfixed)
#define IR_IS_LOCAL(F) ((int)(F) < IR_NFIXED())

/* The value of field X of word W */
#define IR_FIELD(W, X) IR_##X(W)

/* IR_IS_LOCAL(IR_FIELD(W, X)) from the slot-class flag of W, an executing
 * word, which saves the loads of the header (_PyIR_ExecLocalFlags()). */
#define IR_IS_LOCAL_FIELD(W, X) \
    (assert(!((W) & IR_F_LOCAL_##X) == !IR_IS_LOCAL(IR_FIELD(W, X))), \
     ((W) & IR_F_LOCAL_##X) != 0)

/* The view of an input that the handler reads through field F, which may
 * name a local (the instruction's borrow_mask): the slot's bits, as a
 * PyValueBorrow, which only C locals hold and nothing releases.  The one
 * load of the slot (pyjit/design/proposals/register-ir-v2-a5b.md, 4.2).
 * Reads borrow: the input stays in its slot, where the collector and the
 * unwinder see it, until the handler detaches it. */
#define IR_VIEW(F) PyValue_Borrow(IR_SLOT(F))

/* Detach, after the effect: the input V that the handler read through field
 * X of W dies with the instruction if it is a temporary.  Its owner moves to
 * a C local and its slot becomes NULL.  A local keeps its value, so it
 * yields PyValue_NULL, which owns nothing.  The handler closes the owner
 * after it stored its results. */
#define IR_DETACH(W, X, V) \
    (IR_IS_LOCAL_FIELD(W, X) ? PyValue_NULL \
        : _PyFrame_TakeKnownHome(frame, &IR_SLOT(IR_FIELD(W, X)), PyValue_Borrow(V)))

/* The DSL's TAKE(V) of view V whose field's owner is OWN, detached before:
 * a value with a count of its own, for a home that the handler stores
 * elsewhere.  A dying input's count moves, and OWN is empty after, so the
 * handler's close of it does nothing; a local's value, whose OWN is NULL,
 * gets a new count. */
static inline PyValue
_PyIR_Taken(PyValueBorrow view, PyValue *owner)
{
    PyValue taken = *owner;
    if (PyValue_IsNull(taken)) {
        return PyValue_XDUP(view);
    }
    *owner = PyValue_NULL;
    return taken;
}
#define IR_TAKEN(V, OWN) _PyIR_Taken(PyValue_Borrow(V), &(OWN))

/* A handler writes a temporary of its window, or one that it wrote
 * before. */
#define IR_SET_TEMP(SLOT, V) \
    do { \
        (SLOT) = (V); \
        _PyValue_CheckTemp(SLOT); \
    } while (0)

/* The releasing write of result V to dst field X of W, a temporary, a local
 * or the discard slot, which one test of the old value serves: the old value
 * moves to the handler's ir_old, and the handler closes it after its last
 * store, as STORE_FAST does.  A temporary's old value is NULL. */
#define IR_STORE_DST(W, X, V) \
    do { \
        ir_old = IR_SLOT(IR_FIELD(W, X)); \
        assert(IR_IS_LOCAL_FIELD(W, X) || PyValue_IsNull(ir_old)); \
        IR_SLOT(IR_FIELD(W, X)) = (V); \
        _PyValue_CheckHome(IR_SLOT(IR_FIELD(W, X))); \
    } while (0)

/* A window-style handler whose dst field X of W may name a local or the
 * discard slot moves its result from SLOT of its window there, with the
 * releasing write of IR_STORE_DST.  A temporary dst is SLOT itself. */
#define IR_MOVE_TO_DST(W, X, SLOT) \
    do { \
        if (IR_IS_LOCAL_FIELD(W, X)) { \
            ir_old = IR_SLOT(IR_FIELD(W, X)); \
            assert(_PyValue_IsHome(SLOT)); \
            IR_SLOT(IR_FIELD(W, X)) = (SLOT); \
            _PyValue_CheckHome(IR_SLOT(IR_FIELD(W, X))); \
            (SLOT) = PyValue_NULL; \
        } \
    } while (0)

/* Close the N owners in WINDOW, which are the old values of the locals that
 * received the elements, detaching each before it closes it.  The first
 * local's old value goes first, as the STORE_FASTs that the unpack replaces
 * would close it. */
static inline void
_PyIR_CloseWindow(PyValue *window, int n)
{
    for (int i = n; i-- > 0;) {
        PyValue owner = window[i];
        window[i] = PyValue_NULL;
        PyValue_XCLOSE(owner);
    }
}
#define IR_CLOSE_WINDOW(W, N) _PyIR_CloseWindow((W), (N))

/* The frame's view of its executing copy: frame->ir_words follows the copy
 * that instr_ptr points into. */
#define IR_CHECK_BLOCK() \
    assert(frame->ir_words == _PyFrame_Exec(frame)->words)

/* The feedback entry at index F.  Entry 0 (field IR_FB_SHARED), the header
 * that the sites without an entry of their own share, never triggers: its
 * counter is unreachable from make_exec() on, and nothing makes it
 * reachable (advancing and pausing keep its backoff bits).  The counter
 * functions take no frame, so the invariant is checked here, where a
 * handler gets its entry. */
static inline void *
_PyIR_FbOfHandler(_PyFbHeader *entry, uint32_t field)
{
    assert(field != IR_FB_SHARED || !backoff_counter_triggers(entry->counter));
    (void)field;
    return entry;
}
#define IR_FB(F) \
    (IR_CHECK_BLOCK(), _PyIR_FbOfHandler(_PyIR_FbEntry(frame->ir_words, (F)), (F)))

/* The poly row of the site whose entry header is H that records the
 * receiver type version VERSION, or -1.  WORDS is the frame's ir_words; the
 * block of the poly tables precedes the executing copy's header
 * (_PyIR_FbBlock()).  VERSION is not zero, which an unused row holds.  Every
 * form that executes a poly table finds its row here and then checks its
 * own payload. */
static inline int
poly_row_index(const _PyIRWord *words, const _PyFbHeader *h, uint32_t version)
{
    const _PyFbPoly *poly = _PyFb_PolyOf(_PyIR_FbBlock(words), h);
    assert(version != 0);
    for (int i = 0; i < FB_POLY_SIZE; i++) {
        if (poly->type_version[i] == version) {
            return i;
        }
    }
    return -1;
}

/* Every executable shape row was nominated by the checked managed-shape lookup
 * (fb_shape_read_set()): its handler is GetAttr.Shape and its aux is a
 * shape.  No pointer from the bank escapes this callback-free selection. */
static inline int64_t
shape_read_offset(const _PyIRWord *words, _PyFbAttr *entry, PyObject *owner)
{
#ifdef Py_SHAPES
    const _PyFbHeader *h = &entry->h;
    uint32_t version = Py_TYPE(owner)->tp_version_tag;
    int i = version != 0 ? poly_row_index(words, h, version) : -1;
    if (i < 0) {
        return -1;
    }
    const _PyFbPoly *poly = _PyFb_PolyOf(_PyIR_FbBlock(words), h);
    assert(poly->payload[i].read_kind == _Py_FB_READ_SHAPE);
    if (_PyObject_Shape(owner) != poly->aux[i]) {
        return -1;
    }
    return poly->index[i];
#else
    (void)words;
    (void)entry;
    (void)owner;
    return -1;
#endif
}

/* On entry to a frame at next_instr, its instr_ptr: if the word there is a
 * RESUME that would do nothing, because the eval breaker has nothing pending
 * and the code's instrumentation is current, start at the word after it, as
 * if it had run.  An instrumented RESUME always runs. */
#if defined(__EMSCRIPTEN__)
#  define ROP_ENTER_GATE_EMSCRIPTEN() \
    (_Py_emscripten_signal_clock != 0 && \
     (_Py_emscripten_signal_clock -= Py_EMSCRIPTEN_SIGNAL_HANDLING, 1))
#else
#  define ROP_ENTER_GATE_EMSCRIPTEN() 1
#endif
#ifdef Py_GIL_DISABLED
#  define ROP_ENTER_GATE_TLBC() \
    (frame->tlbc_index == ((_PyThreadStateImpl *)tstate)->tlbc_index)
#else
#  define ROP_ENTER_GATE_TLBC() 1
#endif
/* Whether the start of frame skips the word at RESUME, its instr_ptr: a
 * Resume.Poll that would do nothing.  One test per fact, each a predicted
 * branch, not arithmetic on the loads: dispatch from the next word does not
 * wait on them.  The frame start (ROP_ENTER_GATE()) and a delegation chain's
 * entry (_PyRop_EnterChain, Python/ceval_shared.h), which runs a level's
 * words only where its start would skip them, both test it.  The observing
 * evaluator never skips: RESUME's observer reports PY_START, and the RESUME
 * of code that is not observed sends the frame back to the normal
 * evaluator. */
static inline bool
_PyRop_StartSkips(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  _PyInstr *resume)
{
#if IR_OBSERVING
    (void)tstate;
    (void)frame;
    (void)resume;
    return false;
#else
    if (IR_HANDLER(*resume) != ROP_HANDLER_Resume_Poll) {
        return false;
    }
    if (_Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker) !=
        FT_ATOMIC_LOAD_UINTPTR_ACQUIRE(
            _PyFrame_GetCode(frame)->_co_instrumentation_version)) {
        return false;
    }
    return ROP_ENTER_GATE_TLBC() && ROP_ENTER_GATE_EMSCRIPTEN();
#endif
}
/* Whether a frame's Start word (py.Start.Frame) goes on past the entry
 * RESUME, the word at resume: a Resume.Poll.  The start's depth compare
 * (frame.StartFast) has seen nothing pending, and the Start.Frame arm on
 * word 0 says that the code's instrumentation is current and the code is not
 * observed (_Py_SetStartWord).  The observing evaluator never skips. */
static inline bool
_PyRop_StartEntry(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  _PyInstr *resume)
{
#if IR_OBSERVING
    (void)tstate;
    (void)frame;
    (void)resume;
    return false;
#else
    (void)frame;
    return IR_HANDLER(*resume) == ROP_HANDLER_Resume_Poll &&
           ROP_ENTER_GATE_TLBC() && ROP_ENTER_GATE_EMSCRIPTEN();
#endif
}

/* The start's slow path: the frame's depth passed the thread's soft limit
 * (Thread.depth_soft).  Past the recursion limit, RecursionError in the
 * frame (fatal past a handler's headroom); otherwise an event is pending,
 * and the soft limit comes back if none is still.  The frame then goes on
 * at its entry RESUME, which polls. */
static inline int
_PyRop_StartSlow(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    if (_Py_EnterRecursivePy(tstate, frame)) {
        return -1;
    }
    _Py_RestoreDepthSoft(tstate);
    return 0;
}

#define ROP_ENTER_GATE() \
    do { \
        assert(next_instr == frame->instr_ptr); \
        if (_PyRop_StartSkips(tstate, frame, next_instr)) { \
            next_instr++; \
        } \
    } while (0)
/* The start of frame, which has just become the current frame: the word at
 * its instr_ptr, in its code's unit if the code has live entries
 * (IR_JIT_SWITCH(): a compiled code's heads are Resume.Poll, which no longer
 * counts the event that entered the unit).  A linked frame is at its Start
 * word (py.Start), which writes its header, compares its depth with the
 * soft limit (RecursionError and pending events on the slow path) and skips
 * a RESUME that would do nothing.  A frame that C built whole is past it:
 * here it compares its depth with the recursion limit, which raises
 * RecursionError in the frame before its first word runs, and the gate
 * skips that RESUME (ROP_ENTER_GATE()).  An arm that
 * enters a frame runs it in place (DISPATCH_INLINED); the start_frame label
 * runs it for the C entry (Python/ceval_labels.h). */
#ifdef Py_DEBUG
/* A pushed frame's Start word sets it (_PyRop_StartImage) */
#  define IR_START_FRAME_LLTRACE() \
    do { \
        if (_PyIR_IsStartWord(*frame->instr_ptr)) { \
            break; \
        } \
        int lltrace = maybe_lltrace_resume_frame(frame, GLOBALS()); \
        if (lltrace < 0) { \
            PROCESS_ERROR_AT(EXIT, 0, frame->instr_ptr); \
        } \
        frame->lltrace = lltrace; \
        assert(!_PyErr_Occurred(tstate)); \
    } while (0)
#else
#  define IR_START_FRAME_LLTRACE() ((void)0)
#endif
#define IR_START_FRAME() \
    do { \
        if (!_PyIR_IsStartWord(*frame->instr_ptr) && \
            _Py_EnterRecursivePy(tstate, frame)) { \
            PROCESS_ERROR_AT(EXIT_NOTRACE, 0, frame->instr_ptr); \
        } \
        IR_RUN_FRAME(); \
    } while (0)
/* The start of a frame that an arm entered: its push wrote its depth */
#define IR_ENTER_FRAME() IR_START_FRAME()
#define IR_RUN_FRAME() \
    do { \
        DTRACE_FUNCTION_ENTRY(); \
        next_instr = frame->instr_ptr; \
        ROP_ENTER_GATE(); \
        IR_START_FRAME_LLTRACE(); \
        IR_JIT_SWITCH(); \
        int opcode; \
        IR_DISPATCH_SWITCHED(); \
    } while (0)

/* After a frame switch, V goes to the slot of the frame that control came
 * back to (frame->return_slot), and the frame goes on in its code's unit if
 * it has live entries (IR_JIT_SWITCH()). */
#define IR_STORE_RETURN(V) \
    do { \
        assert(_PyValue_IsHome(V)); \
        _PyFrame_SetReturnValue(frame, (V)); \
        IR_JIT_SWITCH(); \
    } while (0)

/* The baseline JIT's hand-offs from the evaluator (Python/jit.c): a tail
 * call of the copy of the word at next_instr in the code's unit, through the
 * entries that the code publishes, with the evaluator's own state.  Compiled
 * code runs on the driver's frame, as the arms do, and leaves by a tail call
 * of an interpreter function, so no hand-off returns.  IR_JIT_EVENT(), the
 * end of Resume.Warm and Jump.Warm, is a warm-up event of the frame's code;
 * once the code has a valid unit, the frame goes on in it at NEXT.
 * IR_JIT_SWITCH(): control has switched to frame at next_instr, and the
 * frame goes on in its code's unit if the code has live entries.  The
 * switch word lies in no executing copy and has no entry: it stays with the
 * evaluator (_PyEval_SwitchWord).  A debug build keeps a frame that lltrace
 * traces in the evaluator.  Each hand-off counts in jit_handoffs, which
 * measures how often compiled code falls back to the evaluator.  The
 * observing evaluator hands nothing to a unit: compiled code leaves into the
 * normal evaluator, which would run an observed frame that a unit returns or
 * yields to unobserved.  The stencils (Python/jit_stencils.c) bind both to
 * nothing. */
#if defined(_PY_JIT_SUPPORTED) && !IR_OBSERVING
/* A declared region's function (IR_SHARED_REGION) makes the frame switch of
 * every compiled copy of its arm: it counts with the copies' switches
 * (Py_STATS), not as a hand-off, also when the evaluator's arm runs it. */
#ifdef Py_STATS
#  define IR_JIT_SWITCH_STAT() (tstate->interp->ceval.jit_switches++)
#else
#  define IR_JIT_SWITCH_STAT() ((void)0)
#endif
#define IR_JIT_HANDOFF_STAT() \
    do { \
        if (IR_SHARED_REGION) { \
            IR_JIT_SWITCH_STAT(); \
        } \
        else { \
            tstate->interp->ceval.jit_handoffs++; \
        } \
    } while (0)
#ifdef Py_DEBUG
#  define IR_JIT_TRACED() (frame->lltrace >= 5)
#else
#  define IR_JIT_TRACED() 0
#endif
#define IR_JIT_ENTER(ENTRIES, NEXT) \
    do { \
        IR_JIT_HANDOFF_STAT(); \
        Py_MUSTTAIL return ((_PyIRTailFn)(ENTRIES)[(NEXT) - frame->ir_words])( \
            tstate, frame, (NEXT), ir_word); \
    } while (0)
#define IR_JIT_EVENT() IR_JIT_EVENT_AT(next_instr)
#define IR_JIT_EVENT_AT(NEXT) \
    do { \
        _PyCodeExec *ir_exec = _PyFrame_Exec(frame); \
        /* Most events count a code that has no unit and is not yet warm, \
         * which needs no call */ \
        if (ir_exec->jit_unit == NULL && \
            ir_exec->jit_heat + 1 < tstate->interp->ceval.jit_warmup) { \
            ir_exec->jit_heat++; \
        } \
        else { \
            _PyJitUnit *ir_unit = _PyJit_Event(tstate, frame); \
            if (ir_unit != NULL && !IR_JIT_TRACED()) { \
                IR_JIT_ENTER(ir_unit->entries, (NEXT)); \
            } \
        } \
    } while (0)
#define IR_JIT_SWITCH() \
    do { \
        const void *const *ir_entries = _PyFrame_JitEntries(frame); \
        if (ir_entries != NULL && !IR_IS_STATIC_WORD(next_instr) && \
            !IR_JIT_TRACED()) { \
            IR_JIT_ENTER(ir_entries, next_instr); \
        } \
    } while (0)
#else
#define IR_JIT_EVENT() ((void)0)
#define IR_JIT_EVENT_AT(NEXT) ((void)(NEXT))
#define IR_JIT_SWITCH() ((void)0)
#endif

/* The end of an outlined region (Tools/cases_generator/rop_cgen.py,
 * rejoin()) that goes on at the word's next word or its target: in the
 * frame's unit if its code has one, otherwise in this evaluator.  A
 * compiled copy that went to the region for a rare case so goes back to
 * compiled code at once.  It counts as a rejoin (interp->ceval.jit_exits),
 * not as a hand-off. */
#if defined(_PY_JIT_SUPPORTED) && !IR_OBSERVING
#define IR_JIT_REJOIN() \
    do { \
        const void *const *ir_entries = _PyFrame_JitEntries(frame); \
        if (ir_entries != NULL && !IR_IS_STATIC_WORD(next_instr) && \
            !IR_JIT_TRACED()) { \
            tstate->interp->ceval.jit_exits[_PyJIT_EXIT_REJOIN]++; \
            Py_MUSTTAIL return ((_PyIRTailFn)ir_entries[next_instr - frame->ir_words])( \
                tstate, frame, next_instr, ir_word); \
        } \
    } while (0)
#else
#define IR_JIT_REJOIN() ((void)0)
#endif
#define IR_OUTLINE_DISPATCH() \
    do { \
        IR_JIT_REJOIN(); \
        DISPATCH(); \
    } while (0)
#define IR_OUTLINE_BRANCH(TARGET) \
    do { \
        next_instr = (TARGET); \
        IR_OUTLINE_DISPATCH(); \
    } while (0)

/* A backward jump's warm-up event (Jump.Warm): go on at TARGET in the
 * code's unit if it has one, otherwise in the evaluator.  The forms and
 * stubs do nothing for the event. */
#define ROP_JIT_WARM(TARGET) \
    do { \
        _PyInstr *rop_target = (TARGET); \
        IR_JIT_EVENT_AT(rop_target); \
        IR_BRANCH(rop_target); \
    } while (0)

/* A departing arm opens the thread's departure window after its last guard
 * (Python/jit.c, _PyJit_Reclaim()).  The evaluator runs in no unit: nothing
 * to mark.  The stencils (Python/jit_stencils.c) bind it to the thread's
 * flag. */
#define IR_MARK_DEPARTURE() ((void)0)

/* frame.Departed %f (Python/register_ops/lib/thread.rop): F, the frame the
 * arm runs in, has left the thread's chain.  Its DTrace return probe, and the
 * departure mark of a baseline unit (a return marks by departing). */
#define IR_DEPARTED(F) \
    (assert((F) == frame), DTRACE_FUNCTION_RETURN_EXPR(), IR_MARK_DEPARTURE(), (F))

/* The feedback entry of another instruction of the frame. */
#define _PyIR_FbHeaderOf(FRAME, INSTR, HANDLER) \
    ((void)(HANDLER), \
     _PyIR_InstrFeedback(_PyFrame_GetCode(FRAME), _PyFrame_Exec(FRAME), (INSTR)))

/* The two dispatches that do not go to the word after this one or to the
 * word's own target: after a frame transfer (an entry, a return, a
 * suspension), control goes to a word of
 * another frame or one that a callee chose; after a redirect, to the word
 * that a debugger's jump named.  Each evaluator dispatches both through its
 * table; the stencils of the baseline JIT (Python/jit_stencils.c) bind them
 * apart from DISPATCH(), which there goes on at the next word. */
#define IR_DISPATCH_SWITCHED() DISPATCH()
#define IR_DISPATCH_REDIRECTED() DISPATCH()

/* An arm's cold region, outlined (Tools/cases_generator/rop_cgen.py,
 * outline_cold()): a region that only declared cold edges enter (rop_cgen.py,
 * cold_blocks()) and which makes a call is a function
 * Cold_<arm>_<head> of the evaluator's type, which the arm tail-calls at
 * the region's head with this_instr as next_instr, after it leaves the
 * values that the region reads in the activation (IR_OUTLINE_IN).  The
 * region's code is out of the arm, so the arm's hot path holds none of it
 * and keeps no register or frame for it.  The stencils of the baseline JIT
 * (Python/jit_stencils.c) bind IR_OUTLINE_GOTO() to the entry for compiled
 * code, IR_OUTLINED_JIT_ENTRY (Python/ceval_evaluator.h). */
#define IR_OUTLINED_FN(NAME) IR_TAIL_FN(NAME)
/* Set around a declared region's function by the generated cases */
#define IR_SHARED_REGION 0
#define IR_OUTLINE_GOTO(NAME) \
    do { \
        Py_MUSTTAIL return IR_TAIL_ID(NAME)(tstate, frame, this_instr, ir_word); \
    } while (0)
/* A declared region (`outline`) is outlined in the same way; the stencils
 * bind its tail call apart, as a hot one (IR_OUTLINED_HOT_JIT_ENTRY). */
#define IR_OUTLINE_HOT_GOTO(NAME) IR_OUTLINE_GOTO(NAME)
#define IR_OUTLINE_IN(TYPE) ((TYPE *)(void *)IR_ACTIVATION()->outline_in)
#define IR_OUTLINE_IN_SIZE _PyEval_OUTLINE_IN_SIZE
