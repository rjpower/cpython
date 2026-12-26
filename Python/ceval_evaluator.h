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
#if IR_OBSERVING
#define IR_TAIL_LAYOUT(NAME) IR_TAIL_FN(NAME);
IR_OBSERVING_TARGET_LAYOUT(IR_TAIL_LAYOUT)
#undef IR_TAIL_LAYOUT
#if defined(__clang__)
/* Clang ignores declarations: it places a static function where code first
 * refers to it, or else where it is defined.  This list, never read, refers
 * to the layout's functions in order before any other code does. */
static const _PyIRTailFn ir_tail_layout_order[] __attribute__((used)) = {
#define IR_TAIL_LAYOUT(NAME) IR_TAIL_ID(NAME),
IR_OBSERVING_TARGET_LAYOUT(IR_TAIL_LAYOUT)
#undef IR_TAIL_LAYOUT
};
#endif
#define IR_TAIL_DECLARE(ID, NAME) IR_TAIL_FN(NAME);
IR_OBSERVING_TARGETS(IR_TAIL_DECLARE)
#undef IR_TAIL_DECLARE
#else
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
#endif
IR_TAIL_FN(start_frame);
IR_TAIL_FN(throw_error);
IR_TAIL_FN(process_error);
IR_TAIL_FN(gen_return);
IR_TAIL_FN(gen_async_yield);
IR_TAIL_FN(close_dispatch);
IR_TAIL_FN(close_dispatch_branch);
#if IR_OBSERVING
IR_TAIL_FN(observe_word);
/* Before an unobserved frame leaves the observing evaluator for the normal
 * evaluator, walk the ancestor chain and install the switch word on the first
 * observed ancestor (stopping at any ancestor already protected by
 * &_PyEval_SwitchWord) so returning to an observed ancestor always re-enters
 * the observing evaluator even across multi-frame chains. */
static inline bool
_PyEval_PrepareLeaveObserving(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    for (_PyInterpreterFrame *anc = frame->previous;
         anc != NULL && anc->owner != FRAME_OWNED_BY_INTERPRETER;
         anc = anc->previous)
    {
        if (anc->return_pc == &_PyEval_SwitchWord) {
            break;
        }
        if (_PyEval_SwitchSkips(anc)) {
            continue;
        }
        if (!_PyEval_SwitchesLoop(anc, 1)) {
            if (_PyEval_SwitchAt(tstate, anc, anc->return_pc) < 0) {
                PyErr_Clear();
                return false;
            }
            break;
        }
    }
    return true;
}
#elif defined(_PY_JIT_SUPPORTED)
IR_TAIL_FN(jit_rejoin);
IR_TAIL_FN(jit_switch);
IR_TAIL_FN(jit_switch_shared);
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
/* File-scope shadows for functions without INSTRUCTION_STATS (IR_OUTLINED_FN
 * and VM routines already switch via IR_OUTLINE_DISPATCH / close_dispatch /
 * IR_ERROR_SWITCH / GEN_DISPATCH). */
static const int ir_leaf_drained = 0;
static _PyIRWord *const this_instr = NULL;
#if IR_OBSERVING
/* Specialized arms collapsed to their family's generic handler in the
 * observing evaluator.  Maps collapsed handler id -> generic handler id (0
 * otherwise) so _PyFb_TickQuiet() keeps fb.Tick quiet when an already-
 * specialized word runs its generic handler without having genuinely missed. */
static const uint16_t ir_observing_collapsed_generic[IR_TARGETS_COUNT] = {
#define IR_COLLAPSED_ENTRY(ID, GEN) [ID] = (GEN),
    IR_OBSERVING_COLLAPSED_GENERIC(IR_COLLAPSED_ENTRY)
#undef IR_COLLAPSED_ENTRY
};
#define _PyFb_TickQuiet(H) \
    (ir_observing_collapsed_generic[IR_HANDLER(*this_instr)] != 0 \
     ? true : (_PyFb_TickQuiet)(H))
#endif
#include "ceval_labels.h"
#include "generated_rop_cases.c.h"
#include "ceval_routines.h"
#if IR_OBSERVING
#undef _PyFb_TickQuiet
#endif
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
    if (Py_UNLIKELY(((_PyThreadStateImpl *)tstate)->trace_recording)) {
        (void)_PyTrace_RecordWord(tstate, frame, next_instr);
        if (Py_UNLIKELY(_PyEval_SwitchesLoop(frame, IR_OBSERVING) &&
                        _PyEval_PrepareLeaveObserving(tstate, frame))) {
            Py_MUSTTAIL return IR_OTHER_EVALUATOR(tstate, frame, next_instr, ir_word);
        }
    }
#endif
    uint8_t observed = _PyFrame_Observed(frame, next_instr);
    if (observed & (_PyIR_OBSERVE_LINE | _PyIR_OBSERVE_INSTRUCTION)) {
        int status = _PyEval_LocationEvents(tstate, frame, next_instr, &observed);
        if (status < 0) {
            PROCESS_ERROR_AT(RAISE, 0, frame->instr_ptr);
        }
        if (status > 0) {
            IR_REDIRECT();
        }
        /* Reload after callbacks: a callback may have specialised the word or
         * changed what is observed. */
        NEXTOPARG();
    }
    else {
        opcode = IR_HANDLER(ir_word);
    }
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
 * activation first, so that the finalizers see none parked. */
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
        _PyFinalizerQueue_DrainPending(tstate);
    }
}

/* The exit of an arm's tail closes: close what it parked, then dispatch
 * next_instr */
IR_TAIL_FN(close_dispatch)
{
    close_parked(tstate);
    IR_SWITCH_TO_OBSERVING_AT(frame->instr_ptr, false);
    /* The cold exit of an outlined region that compiled code ran: the
     * frame goes back to its unit */
    IR_JIT_SWITCH();
    int opcode;
    DISPATCH_NO_REJOIN();
}

IR_TAIL_FN(close_dispatch_branch)
{
    close_parked(tstate);
    IR_SWITCH_TO_OBSERVING_AT(frame->instr_ptr, true);
    IR_JIT_SWITCH();
    int opcode;
    DISPATCH_NO_REJOIN();
}

/* The switch word: go on at the word that it stands for, in this
 * evaluator or the other one (_PyEval_SwitchesLoop()) */
IR_TAIL_FN(switch_loop)
{
    next_instr = _PyEval_SwitchLoop(tstate, frame);
    if (_PyEval_SwitchesLoop(frame, IR_OBSERVING)) {
#if IR_OBSERVING
        if (!_PyEval_PrepareLeaveObserving(tstate, frame)) {
            int opcode;
            DISPATCH();
        }
#endif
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
    IR_ACTIVATION()->observing = IR_OBSERVING;
#if IR_OBSERVING
    if (Py_UNLIKELY(IR_ACTIVATION()->switch_pending == 2)) {
        IR_ACTIVATION()->switch_pending = 0;
        next_instr = frame->return_pc;
    }
    else {
        IR_ACTIVATION()->switch_pending = 0;
    }
    if (Py_UNLIKELY(_PyErr_Occurred(tstate))) {
        JUMP_TO_LABEL(process_error);
    }
#endif
    IR_SWITCH_TO_OBSERVING();
#if !IR_OBSERVING && defined(_PY_JIT_SUPPORTED)
    if (frame->owner != FRAME_OWNED_BY_INTERPRETER) {
        IR_JIT_SWITCH();
    }
#endif
    int opcode;
    DISPATCH();
}

#if !IR_OBSERVING && defined(_PY_JIT_SUPPORTED)
/* The method JIT's exits (Python/jit.c): the functions that
 * compiled code tail-calls when it leaves a word for anything outside the
 * compiled unit.  Each first closes the thread's departure
 * window (_PyJit_Reclaim()): control has left the unit's code, and a tail
 * call leaves no return address into it. */
#define IR_JIT_LEAVE() (((_PyThreadStateImpl *)tstate)->jit_departing = 0)
#define IR_JIT_EXIT_COUNT(KIND) (tstate->interp->ceval.jit_exits[(KIND)]++)

/* Rejoin compiled method-JIT code at next_instr when the frame's code has a
 * live unit and next_instr has a live compiled native entry (never bouncing on
 * unlowered, EBB-interior, or diverted words). */
IR_TAIL_FN(jit_rejoin)
{
    const _PyCodeExec *ir_exec = (const _PyCodeExec *)frame->ir_words - 1;
    const void *const *ir_entries = ir_exec->jit_entries;
    if (ir_entries != NULL && !IR_IS_STATIC_WORD(next_instr) &&
        (_Py_atomic_load_uint8_relaxed(&frame->flags) & _PyFRAME_F_DISTURBED) == 0 &&
        !IR_JIT_TRACED()) {
        uint32_t ir_idx = (uint32_t)(next_instr - frame->ir_words);
        if (_PyJitUnit_CanRejoin(ir_exec->jit_unit, ir_idx)) {
            IR_JIT_EXIT_COUNT(_PyJIT_EXIT_REJOIN);
            Py_MUSTTAIL return ((_PyIRTailFn)ir_entries[ir_idx])(
                tstate, frame, next_instr, ir_word);
        }
    }
    int opcode;
    DISPATCH_INTERP();
}

/* Hand off to compiled method-JIT code after a frame switch (Return, Call,
 * Yield, Send, close_dispatch, evaluator switch).  Isolates the dynamic
 * indirect tail jump from hot interpreter handlers so LLVM-BOLT can instrument
 * and optimize them. */
IR_TAIL_FN(jit_switch)
{
    const _PyCodeExec *ir_exec = (const _PyCodeExec *)frame->ir_words - 1;
    const void *const *ir_entries = ir_exec->jit_entries;
    if (ir_entries != NULL && !IR_IS_STATIC_WORD(next_instr) &&
        (_Py_atomic_load_uint8_relaxed(&frame->flags) & _PyFRAME_F_DISTURBED) == 0 &&
        !IR_JIT_TRACED()) {
        uint32_t ir_idx = (uint32_t)(next_instr - frame->ir_words);
        if (_PyJitUnit_CanRejoin(ir_exec->jit_unit, ir_idx)) {
            tstate->interp->ceval.jit_handoffs++;
            Py_MUSTTAIL return ((_PyIRTailFn)ir_entries[ir_idx])(
                tstate, frame, next_instr, ir_word);
        }
    }
    int opcode;
    DISPATCH_INTERP();
}

/* Same as jit_switch for declared shared regions (IR_SHARED_REGION == 1),
 * counting the transfer as a unit switch rather than a handoff. */
IR_TAIL_FN(jit_switch_shared)
{
    const _PyCodeExec *ir_exec = (const _PyCodeExec *)frame->ir_words - 1;
    const void *const *ir_entries = ir_exec->jit_entries;
    if (ir_entries != NULL && !IR_IS_STATIC_WORD(next_instr) &&
        (_Py_atomic_load_uint8_relaxed(&frame->flags) & _PyFRAME_F_DISTURBED) == 0 &&
        !IR_JIT_TRACED()) {
        uint32_t ir_idx = (uint32_t)(next_instr - frame->ir_words);
        if (_PyJitUnit_CanRejoin(ir_exec->jit_unit, ir_idx)) {
            IR_JIT_SWITCH_STAT();
            Py_MUSTTAIL return ((_PyIRTailFn)ir_entries[ir_idx])(
                tstate, frame, next_instr, ir_word);
        }
    }
    int opcode;
    DISPATCH_INTERP();
}

/* A frame switch, or a jump whose target has no copy: go on at next_instr
 * of frame, in its code's unit if the code has live entries, otherwise in
 * this evaluator.  A return into the completion word (IR_COMPLETE_HEAD) of
 * a frame with live entries runs Completion.Call here and re-enters the
 * frame's unit (IR_COMPLETE_GO()), so it is not counted as an exit to code
 * without entries. */
Py_IR_TAIL_CC PyValue
_PyEval_JitDispatch(Py_IR_TAIL_PARAMS)
{
    IR_JIT_LEAVE();
    IR_JIT_SWITCH_STAT();
    /* Entering or resuming a generator/coroutine from compiled Send.Gen skips
     * Start.Frame and IR_START_FRAME(); enforce the Python recursion limit here
     * before dispatching into either JIT entries or the interpreter. */
    if (Py_UNLIKELY(frame->depth > tstate->py_recursion_limit) &&
        frame->owner == FRAME_OWNED_BY_GENERATOR &&
        !IR_IS_STATIC_WORD(next_instr) &&
        _PyIR_HandlerFamily[IR_HANDLER(*next_instr)] == IR_FAMILY_Resume &&
        _Py_EnterRecursivePy(tstate, frame))
    {
        PROCESS_ERROR_AT(EXIT_NOTRACE, 0, frame->instr_ptr);
    }
    if (Py_UNLIKELY(_PyEval_SwitchesLoop(frame, 0))) {
        Py_MUSTTAIL return IR_OTHER_EVALUATOR(tstate, frame, next_instr, ir_word);
    }
    const void *const *ir_entries = _PyFrame_JitEntries(frame);
    if (ir_entries != NULL &&
        (_Py_atomic_load_uint8_relaxed(&frame->flags) & _PyFRAME_F_DISTURBED) == 0 &&
        !IR_JIT_TRACED()) {
        if (!IR_IS_STATIC_WORD(next_instr)) {
            Py_MUSTTAIL return ((_PyIRTailFn)ir_entries[next_instr - frame->ir_words])(
                tstate, frame, next_instr, ir_word);
        }
        if (next_instr == IR_COMPLETE_HEAD) {
            int opcode;
            DISPATCH_INTERP();
        }
    }
    IR_JIT_EXIT_COUNT(_PyJIT_EXIT_SWITCH);
    if (ir_entries == NULL && frame->owner != FRAME_OWNED_BY_INTERPRETER &&
        (next_instr == frame->ir_words ||
         frame->owner == FRAME_OWNED_BY_GENERATOR))
    {
        _PyJitPolicy_NoteSwitchBoundary((_PyCodeExec *)frame->ir_words - 1);
    }
    int opcode;
    DISPATCH_INTERP();
}

/* Proven-null jit_entries handoff from compiled Method-JIT dispatch: the
 * caller already loaded frame's _PyCodeExec.jit_entries and branched here
 * only when it was NULL, so skip the redundant reload and NULL/static checks
 * while preserving the departure-window close and switch accounting. */
extern Py_IR_TAIL_CC PyValue _PyEval_JitDispatchInterp(Py_IR_TAIL_PARAMS);

Py_IR_TAIL_CC PyValue
_PyEval_JitDispatchInterp(Py_IR_TAIL_PARAMS)
{
    assert(_PyFrame_JitEntries(frame) == NULL);
    IR_JIT_LEAVE();
    IR_JIT_SWITCH_STAT();
    if (Py_UNLIKELY(frame->depth > tstate->py_recursion_limit) &&
        frame->owner == FRAME_OWNED_BY_GENERATOR &&
        !IR_IS_STATIC_WORD(next_instr) &&
        _PyIR_HandlerFamily[IR_HANDLER(*next_instr)] == IR_FAMILY_Resume &&
        _Py_EnterRecursivePy(tstate, frame))
    {
        PROCESS_ERROR_AT(EXIT_NOTRACE, 0, frame->instr_ptr);
    }
    if (Py_UNLIKELY(_PyEval_SwitchesLoop(frame, 0))) {
        Py_MUSTTAIL return IR_OTHER_EVALUATOR(tstate, frame, next_instr, ir_word);
    }
    IR_JIT_EXIT_COUNT(_PyJIT_EXIT_SWITCH);
    if (frame->owner != FRAME_OWNED_BY_INTERPRETER &&
        (next_instr == frame->ir_words ||
         frame->owner == FRAME_OWNED_BY_GENERATOR))
    {
        _PyJitPolicy_NoteSwitchBoundary((_PyCodeExec *)frame->ir_words - 1);
    }
    int opcode;
    DISPATCH_INTERP();
}

/* A redirect, or a word that runs again under the arm that it now names:
 * the word at next_instr, in this evaluator */
Py_IR_TAIL_CC PyValue
_PyEval_JitInterpret(Py_IR_TAIL_PARAMS)
{
    IR_JIT_LEAVE();
    IR_JIT_EXIT_COUNT(_PyJIT_EXIT_INTERPRET);
    if (!IR_IS_STATIC_WORD(next_instr)) {
        _PyJitUnit *ir_u = _PyFrame_Exec(frame)->jit_unit;
        if (ir_u != NULL && ir_u->invalid == 0 &&
            ir_u->interpret_hits != UINT16_MAX)
        {
            uint16_t hits = ++ir_u->interpret_hits;
            if (Py_UNLIKELY((hits & _PyJIT_INTERPRET_SAMPLE_MASK) == 0)) {
                _PyJit_InterpretReached(frame, next_instr);
            }
        }
    }
    IR_SWITCH_TO_OBSERVING();
    int opcode;
    DISPATCH_INTERP();
}

/* Word-0 entry trampoline installed temporarily on burst-downgraded
 * COMPACT/NORMAL units while jit_tier2_countdown > 0; counts entries across
 * both interpreter and compiled callers and promotes once to FULL. */
static Py_IR_TAIL_CC PyValue
_PyEval_JitPromoteEntry(Py_IR_TAIL_PARAMS)
{
    IR_JIT_LEAVE();
    _PyCodeExec *ir_exec = _PyFrame_Exec(frame);
    _PyJitUnit *ir_unit = ir_exec->jit_unit;
    if (ir_unit != NULL && ir_unit->invalid == 0) {
        if (ir_exec->jit_tier2_countdown > 0 &&
            --ir_exec->jit_tier2_countdown == 0)
        {
            frame->instr_ptr = next_instr;
            _PyJitUnit *promoted = _PyJit_PromoteTier2(tstate, frame);
            if (promoted != NULL && promoted->invalid == 0 &&
                promoted->entries != NULL && !IR_IS_STATIC_WORD(next_instr))
            {
                const void *ep = promoted->entries[next_instr - frame->ir_words];
                if (ep != (const void *)_PyEval_JitPromoteEntry) {
                    Py_MUSTTAIL return ((_PyIRTailFn)ep)(
                        tstate, frame, next_instr, ir_word);
                }
                if (promoted->entry0_saved != NULL) {
                    Py_MUSTTAIL return ((_PyIRTailFn)promoted->entry0_saved)(
                        tstate, frame, next_instr, ir_word);
                }
            }
        }
        else if (ir_unit->entry0_saved != NULL) {
            Py_MUSTTAIL return ((_PyIRTailFn)ir_unit->entry0_saved)(
                tstate, frame, next_instr, ir_word);
        }
    }
    int opcode;
    DISPATCH_INTERP();
}

const void *
_PyEval_JitPromoteEntryAddr(void)
{
    return (const void *)_PyEval_JitPromoteEntry;
}

/* The entry of a word that changed its arm (Python/method_jit.c):
 * the word at next_instr, in this evaluator, under its new arm */
Py_IR_TAIL_CC PyValue
_PyEval_JitDiverted(Py_IR_TAIL_PARAMS)
{
    IR_JIT_LEAVE();
    IR_JIT_EXIT_COUNT(_PyJIT_EXIT_DIVERTED);
    _PyJit_DivertReached(frame);
    IR_SWITCH_TO_OBSERVING();
    int opcode;
    DISPATCH_INTERP();
}

/* A guard of the word's arm failed with the word untouched, and the word
 * has no generic fallback in its unit: its family's generic arm runs the word
 * in this evaluator, with ir_word the word, and the word's next compile gives
 * it a generic fallback (_PyJit_MissReached()) */
Py_IR_TAIL_CC PyValue
_PyEval_JitMiss(Py_IR_TAIL_PARAMS)
{
    IR_JIT_LEAVE();
    IR_JIT_EXIT_COUNT(_PyJIT_EXIT_MISS);
    _PyJit_MissReached(frame, next_instr);
    IR_SWITCH_TO_OBSERVING();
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

/* The counter of a backedge copy (Jump.Warm) reached zero: the trace
 * manager (Python/trace_manager.c) decides.  ir_word is the address of the
 * counter's slot, next_instr the backedge's target.  The frame goes on in
 * the trace, in the observing evaluator to record the loop, or as a frame
 * switch to the target does. */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-musttail-local-addr"
#endif
Py_IR_TAIL_CC PyValue
_PyEval_JitTraceHot(Py_IR_TAIL_PARAMS)
{
    IR_JIT_LEAVE();
    struct _PyTrace *trace = NULL;
    switch (_PyTrace_Hot(tstate, frame, next_instr,
                         (struct _PyTraceSlot *)(uintptr_t)ir_word,
                         &trace)) {
        case _PyTRACE_ENTER:
            Py_MUSTTAIL return ((_PyIRTailFn)_PyTrace_Entry(trace))(tstate, frame, next_instr, 0);
        case _PyTRACE_RECORD:
            Py_MUSTTAIL return _PyEval_EnterObserving(tstate, frame, next_instr, 0);
        case _PyTRACE_RESUME:
            break;
    }
    Py_MUSTTAIL return _PyEval_JitDispatch(tstate, frame, next_instr, 0);
}
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

/* The entry of an operand word, which no transfer names */
Py_IR_TAIL_CC PyValue
_PyEval_JitBadEntry(Py_IR_TAIL_PARAMS)
{
    Py_FatalError("method JIT: an operand word was entered");
}
#endif
