/* The evaluator, a tail-calling interpreter (Python/ceval_tail.h), which
 * Python/ceval_normal.c compiles as the normal evaluator and
 * Python/ceval_observing.c compiles again, with IR_OBSERVING set, as the
 * observing one: the same handlers, labels and routines, each a function,
 * over the dispatch table of each (Python/ir_targets.h).  The observing
 * evaluator tests, before each word, what monitoring observes there: the
 * LINE and INSTRUCTION events, and whether the word runs its family's
 * observer (observe_word); its table sends every Resume word to Resume's
 * observer, which keeps the frame in the right evaluator.  A frame runs in
 * the evaluator that its code's observed mark asks for; it moves between
 * the two at the switch word (IR_H_SWITCH, _PyEval_SwitchLoop()) by a tail
 * call of the other evaluator's entry.
 *
 * The frame's instr_ptr stays the word that ran last, which a LINE event
 * compares its word with. */

#include "ir_targets.h"
#include "ceval_tail.h"

/* Every function of the interpreter, declared before the table and the
 * functions, which tail-call one another (an id without a handler repeats
 * its declaration).  The first declaration fixes the function's place in its
 * section (IR_TAIL_HEAD): the arms in IR_TARGET_LAYOUT's order come first,
 * hot families before the rest. */
#define IR_TAIL_LAYOUT(NAME) IR_TAIL_FN(NAME);
IR_TARGET_LAYOUT(IR_TAIL_LAYOUT)
#undef IR_TAIL_LAYOUT
#if defined(__clang__)
/* Clang ignores declarations: it places a static function where code first
 * refers to it, or else where it is defined.  This list, never read, refers
 * to the layout's functions in order before any other code does. */
static const _PyIRTailFn ir_tail_layout_order[] __attribute__((used)) = {
#define IR_TAIL_LAYOUT(NAME) IR_TAIL_ID(NAME),
IR_TARGET_LAYOUT(IR_TAIL_LAYOUT)
#undef IR_TAIL_LAYOUT
};
#endif
#define IR_TAIL_DECLARE(ID, NAME) IR_TAIL_FN(NAME);
IR_TARGETS(IR_TAIL_DECLARE)
#undef IR_TAIL_DECLARE
IR_TAIL_FN(start_frame);
IR_TAIL_FN(throw_error);
IR_TAIL_FN(process_error);
IR_TAIL_FN(gen_return);
IR_TAIL_FN(close_dispatch);
IR_TAIL_FN(drain_dispatch);
#if IR_OBSERVING
IR_TAIL_FN(observe_word);
#endif

static const _PyIRTailFn ir_tail_table[IR_TARGETS_COUNT] = {
#define IR_TAIL_TARGET(ID, NAME) [ID] = IR_TAIL_ID(NAME),
#if IR_OBSERVING
    IR_OBSERVING_TARGETS(IR_TAIL_TARGET)
#else
    IR_TARGETS(IR_TAIL_TARGET)
#endif
#undef IR_TAIL_TARGET
};

/* The bodies read some locals that only other bindings use (an
 * `int opcode` before a dispatch).  The observing table leaves out the arms
 * whose observer takes their ids. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wunused-function"
/* GCC warns of every local whose address an arm passed to a helper, such as
 * a checked sum's out-parameter: the helper has returned before the tail
 * call, and no tail call passes such an address. */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wmaybe-musttail-local-addr"
#endif
/* The entry of an arm's outlined cold region (IR_OUTLINED_FN) for the
 * stencils of the baseline JIT, which reach the normal evaluator's copy:
 * it closes the departure window, as the JIT's other exits below do. */
#if !IR_OBSERVING && defined(_PY_JIT_SUPPORTED)
#  define IR_OUTLINED_JIT_ENTRY(NAME) \
    extern Py_IR_TAIL_CC __attribute__((cold)) PyValue \
    _PyEval_JitOut_##NAME(Py_IR_TAIL_PARAMS); \
    Py_IR_TAIL_CC PyValue \
    _PyEval_JitOut_##NAME(Py_IR_TAIL_PARAMS) \
    { \
        ((_PyThreadStateImpl *)tstate)->jit_departing = 0; \
        IR_TAIL_GOTO(NAME); \
    }
/* A declared region (`outline`) is hot: compiled code tail-calls the
 * function itself, by a name of its own, after closing the window in the
 * copy (Python/jit_stencils.c, IR_OUTLINE_HOT_GOTO). */
#  define IR_OUTLINED_STR_(S) #S
#  define IR_OUTLINED_STR(S) IR_OUTLINED_STR_(S)
#  define IR_OUTLINED_HOT_JIT_ENTRY(NAME) \
    extern Py_IR_TAIL_CC PyValue _PyEval_JitOut_##NAME(Py_IR_TAIL_PARAMS) \
        __attribute__((alias(IR_OUTLINED_STR(IR_TAIL_ID(NAME)))));
#else
#  define IR_OUTLINED_JIT_ENTRY(NAME)
#  define IR_OUTLINED_HOT_JIT_ENTRY(NAME)
#endif
#include "ceval_labels.h"
#include "generated_rop_cases.c.h"
#include "ceval_routines.h"
#pragma GCC diagnostic pop

#if IR_OBSERVING
/* Monitoring observes the word at next_instr (_PyFrame_Observed()), or the
 * thread records a trace.  The recorder logs the word first
 * (Python/trace_record.c); when recording ends at the word, the frame goes
 * on in the evaluator that it now belongs to.  Then the word's LINE and
 * INSTRUCTION events run, then the word, under its family's observer where
 * a tool listens to it (_PyIR_OBSERVE_EVENTS).  The word is read again
 * after the events: a callback may have run the code, which specialises the
 * word, or changed what is observed. */
IR_TAIL_FN(observe_word)
{
    int opcode;
#if _Py_TRACE_RECORDING
    if (((_PyThreadStateImpl *)tstate)->trace_recording &&
        _PyTrace_RecordWord(tstate, frame, next_instr) &&
        _PyEval_SwitchesLoop(frame, IR_OBSERVING))
    {
        Py_MUSTTAIL return IR_OTHER_EVALUATOR(tstate, frame, next_instr, ir_word);
    }
#endif
    uint8_t observed = _PyFrame_Observed(frame, next_instr);
    if (observed & (_PyIR_OBSERVE_LINE | _PyIR_OBSERVE_INSTRUCTION)) {
        int status = _PyEval_LocationEvents(tstate, frame, next_instr);
        if (status < 0) {
            PROCESS_ERROR_AT(RAISE, 0, frame->instr_ptr);
        }
        if (status > 0) {
            IR_REDIRECT();
        }
        observed = _PyFrame_Observed(frame, next_instr);
    }
    NEXTOPARG();
    if (observed & _PyIR_OBSERVE_EVENTS) {
        opcode = _PyIR_ObservingHandler[opcode];
    }
    PRE_DISPATCH_GOTO();
    DISPATCH_GOTO();
}
#endif

/* Give the values that an arm's tail closes parked (ROP_TAIL_CLOSE,
 * Python/ceval_macros.h), which have no count, their last counts back
 * before any code runs, then close them in close order, and drain the
 * finalizer queue (pycore_finalizer_queue.h): the zero path of a close is a
 * drain point, after the arm published its frame.  The values leave the
 * activation first, so that the finalizers see none parked.  An arm whose
 * tail closes run every time (SliceWrite.Generic) runs this as often as
 * itself: close_dispatch inlines it, and the copies of the baseline JIT call
 * _PyEval_CloseParked(). */
static inline void
close_parked(PyThreadState *tstate)
{
    _PyEvalActivation *activation = IR_ACTIVATION();
    int n = activation->tail_closes;
    assert(0 < n && n <= _PyEval_TAIL_CLOSES);
    PyValue parked[_PyEval_TAIL_CLOSES];
    for (int i = 0; i < n; i++) {
        parked[i] = activation->tail_close[i];
        _PyValue_RestoreLast(parked[i]);
    }
    activation->tail_closes = 0;
    for (int i = 0; i < n; i++) {
        PyValue_XCLOSE(parked[i]);
    }
    _PyFinalizerQueue_DrainPending(tstate);
}

#if !IR_OBSERVING
void
_PyEval_CloseParked(PyThreadState *tstate)
{
    close_parked(tstate);
}
#endif

/* The exit of an arm's tail closes: close what it parked, then dispatch
 * next_instr */
IR_TAIL_FN(close_dispatch)
{
    close_parked(tstate);
    /* The cold exit of an outlined region that compiled code ran: the
     * frame goes back to its unit */
    IR_JIT_SWITCH();
    int opcode;
    DISPATCH();
}

/* The exit of an arm after a runs_python leaf whose finalizer queue has
 * entries (ROP_EXIT_DRAIN): drain, then dispatch next_instr */
IR_TAIL_FN(drain_dispatch)
{
    _PyFinalizerQueue_Drain(tstate);
    /* The cold exit of an outlined region that compiled code ran: the
     * frame goes back to its unit */
    IR_JIT_SWITCH();
    int opcode;
    DISPATCH();
}

/* The switch word: go on at the word that it stands for, in this
 * evaluator or the other one (_PyEval_SwitchesLoop()) */
IR_TAIL_FN(switch_loop)
{
    next_instr = _PyEval_SwitchLoop(tstate, frame);
    if (_PyEval_SwitchesLoop(frame, IR_OBSERVING)) {
        Py_MUSTTAIL return IR_OTHER_EVALUATOR(tstate, frame, next_instr, ir_word);
    }
    int opcode;
    DISPATCH();
}

#if !IR_OBSERVING
/* The driver's entries (ir_evaluate(), Python/ceval.c): run frame from its
 * start, or throw into it */
Py_IR_TAIL_CC PyValue
_PyEval_StartFrame(Py_IR_TAIL_PARAMS)
{
    IR_TAIL_GOTO(start_frame);
}

Py_IR_TAIL_CC PyValue
_PyEval_ThrowFrame(Py_IR_TAIL_PARAMS)
{
    IR_TAIL_GOTO(throw_error);
}
#endif

/* The entry of this evaluator, which the other one switched frame to: go on
 * at next_instr */
Py_IR_TAIL_CC PyValue
IR_THIS_EVALUATOR(Py_IR_TAIL_PARAMS)
{
    int opcode;
    DISPATCH();
}

#if !IR_OBSERVING && defined(_PY_JIT_SUPPORTED)
/* The baseline JIT's exits (Python/jit.c, bind_hole()): the functions that
 * compiled code tail-calls when it leaves a word for anything but the next
 * word's or the target's copy.  Each first closes the thread's departure
 * window (_PyJit_Reclaim()): control has left the unit's code, and a tail
 * call leaves no return address into it. */
#define IR_JIT_LEAVE() (((_PyThreadStateImpl *)tstate)->jit_departing = 0)
#define IR_JIT_EXIT_COUNT(KIND) (tstate->interp->ceval.jit_exits[(KIND)]++)

/* A frame switch, or a jump whose target has no copy: go on at next_instr
 * of frame, in its code's unit if the code has live entries, otherwise in
 * this evaluator */
Py_IR_TAIL_CC PyValue
_PyEval_JitDispatch(Py_IR_TAIL_PARAMS)
{
    IR_JIT_LEAVE();
#ifdef Py_STATS
    tstate->interp->ceval.jit_switches++;
#endif
    const void *const *ir_entries = _PyFrame_JitEntries(frame);
    if (ir_entries != NULL && next_instr != &_PyEval_SwitchWord &&
        !IR_JIT_TRACED()) {
        Py_MUSTTAIL return ((_PyIRTailFn)ir_entries[next_instr - frame->ir_words])(
            tstate, frame, next_instr, ir_word);
    }
    IR_JIT_EXIT_COUNT(_PyJIT_EXIT_SWITCH);
    int opcode;
    DISPATCH();
}

/* A redirect, or a word that runs again under the arm that it now names:
 * the word at next_instr, in this evaluator */
Py_IR_TAIL_CC PyValue
_PyEval_JitInterpret(Py_IR_TAIL_PARAMS)
{
    IR_JIT_LEAVE();
    IR_JIT_EXIT_COUNT(_PyJIT_EXIT_INTERPRET);
    int opcode;
    DISPATCH();
}

/* The copy of a word that changed its arm (Python/jit.c, divert_copy()):
 * the word at next_instr, in this evaluator, under its new arm */
Py_IR_TAIL_CC PyValue
_PyEval_JitDiverted(Py_IR_TAIL_PARAMS)
{
    IR_JIT_LEAVE();
    IR_JIT_EXIT_COUNT(_PyJIT_EXIT_DIVERTED);
    int opcode;
    DISPATCH();
}

/* The stub of a word that had not run when its unit compiled (Python/jit.c,
 * emit_unit()): the word runs in this evaluator, and the stub counts
 * toward the code's recompile (_PyJit_StubReached()) */
Py_IR_TAIL_CC PyValue
_PyEval_JitStub(Py_IR_TAIL_PARAMS)
{
    IR_JIT_LEAVE();
    IR_JIT_EXIT_COUNT(_PyJIT_EXIT_STUB);
    _PyJit_StubReached(tstate, frame, next_instr);
    int opcode;
    DISPATCH();
}

/* A guard of the word's arm failed with the word untouched, and the word
 * has no generic copy in its unit: its family's generic arm runs the word in
 * this evaluator, with ir_word the word, and the word's next compile gives
 * it a generic copy (_PyJit_MissReached()) */
Py_IR_TAIL_CC PyValue
_PyEval_JitMiss(Py_IR_TAIL_PARAMS)
{
    IR_JIT_LEAVE();
    IR_JIT_EXIT_COUNT(_PyJIT_EXIT_MISS);
    _PyJit_MissReached(frame, next_instr);
    int generic = _PyJit_GenericOf(IR_HANDLER(ir_word));
    Py_MUSTTAIL return ir_tail_table[generic](tstate, frame, next_instr, ir_word);
}

Py_IR_TAIL_CC PyValue
_PyEval_JitProcessError(Py_IR_TAIL_PARAMS)
{
    IR_JIT_LEAVE();
    IR_JIT_EXIT_COUNT(_PyJIT_EXIT_ERROR);
    IR_TAIL_GOTO(process_error);
}

Py_IR_TAIL_CC PyValue
_PyEval_JitCloseDispatch(Py_IR_TAIL_PARAMS)
{
    IR_JIT_LEAVE();
    IR_JIT_EXIT_COUNT(_PyJIT_EXIT_CLOSE);
    IR_TAIL_GOTO(close_dispatch);
}

Py_IR_TAIL_CC PyValue
_PyEval_JitGenReturn(Py_IR_TAIL_PARAMS)
{
    IR_JIT_LEAVE();
    IR_JIT_EXIT_COUNT(_PyJIT_EXIT_GEN_RETURN);
    IR_TAIL_GOTO(gen_return);
}

/* The counter of a backedge copy (Jump.Warm) reached zero: the trace
 * manager (Python/trace_manager.c) decides.  ir_word is the address of the
 * counter's slot, next_instr the backedge's target.  The frame goes on in
 * the trace, in the observing evaluator to record the loop, or as a frame
 * switch to the target does. */
Py_IR_TAIL_CC PyValue
_PyEval_JitTraceHot(Py_IR_TAIL_PARAMS)
{
    IR_JIT_LEAVE();
    _PyTrace *trace = NULL;
    switch (_PyTrace_Hot(tstate, frame, next_instr, (_PyTraceSlot *)(uintptr_t)ir_word,
                         &trace)) {
        case _PyTRACE_ENTER:
            Py_MUSTTAIL return ((_PyIRTailFn)trace->entry)(tstate, frame, next_instr, 0);
        case _PyTRACE_RECORD:
            Py_MUSTTAIL return _PyEval_EnterObserving(tstate, frame, next_instr, 0);
        case _PyTRACE_RESUME:
            break;
    }
    Py_MUSTTAIL return _PyEval_JitDispatch(tstate, frame, next_instr, 0);
}

/* The entry of an operand word, which no transfer names */
Py_IR_TAIL_CC PyValue
_PyEval_JitBadEntry(Py_IR_TAIL_PARAMS)
{
    Py_FatalError("baseline JIT: an operand word was entered");
}
#endif
