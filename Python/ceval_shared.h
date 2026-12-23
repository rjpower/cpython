/* The state that Python/ceval.c, the evaluator, and Python/ceval_steps.c,
 * its out-of-line steps, share: the includes, the types and macros of the
 * register rows, the helpers that both inline, and the prototypes of the
 * out-of-line helpers that Python/ceval.c defines. */
#ifndef Py_CEVAL_SHARED_H
#define Py_CEVAL_SHARED_H

#include "ceval.h"
#include "pycore_attr_recipe.h"   // _PyAttrRecipe
#include "pycore_global_recipe.h" // _PyGlobalRecipe
#include "pycore_descrobject.h"   // _PyGetSet_ValueRead()
#include "pycore_dict.h"          // PyDict_GetValue()
#include "pycore_finalizer_queue.h" // _PyFinalizerQueue_DrainPending()
#include "pycore_honesty.h"      // _PyRop_Extern()
#include "pycore_function.h"      // FUNC_VERSION_FIRST_VALID
#include "pycore_jit.h"           // _PyJitUnit
#include "pycore_jit_trace.h"     // _PyTrace_Hot(), _PyTrace_RecordWord()
#include "pycore_interpolation.h" // _PyInterpolation_BuildValue()
#include "pycore_list.h"          // PyList_AppendValue()
#include "pycore_long.h"
#include "pycore_long_value.h"    // _PyValue_AsInt()
#include "pycore_native_scope.h"
#include "pycore_rop_leaves.h"    // shared ROP leaf declarations and inline helpers
#include "pycore_rop_macros.h"    // _PyRop_RecursionBudget()
#include "pycore_rop_metadata.h"  // ROP_HANDLER_*
#include "pycore_rop_rows.h"      // _PyRop_RetireFailedCall()
#include "pycore_setobject.h"     // PySet_AddValue()
#include "pycore_tuple.h"         // _PyTuple_PackValues()
#include "pycore_template.h"      // _PyTemplate_Build()
#include "pycore_value_call.h"    // _PyValue_VectorcallTstate()
#include "pycore_value_ops.h"     // _PyValue_AsSsize_t()

/* The prefix of Python/ceval.c: helpers that the rows call */

typedef struct {
    PyValue first;
    PyValue second;
} _PyValuePair;

typedef struct {
    int status;
    PyObject *object;
} _PyStatusObject;

typedef struct {
    int status;
    _PyInterpreterFrame *child;
} _PyCallResult;

typedef struct {
    PyObject *match;
    PyObject *rest;
} _PyObjectPair;

/* The flags of a generic call (call_run_*()): what the handler is and what it
 * knows of its word, in its register local call_state.  CALL_EFFECTS marks a
 * call that specialization already acted on, which finishes on its word
 * generically. */
#define CALL_EFFECTS 1
#define CALL_INSTRUMENTED 8
#define CALL_PERIODIC 16
#define CALL_KWARGS_PRESENT 64
/* The callable operand is a bound method whose function and receiver the
 * push takes in its place: the operands stay the method and NULL. */
#define CALL_EXPANDED 256

/* What a call handler reads from its word: whether the call has a self
 * operand (CALL and CALL_KW), whether it has a kwargs operand
 * (CALL_FUNCTION_EX), and the number of words of the instruction.  The
 * operands are read through the words after the head (pycore_ir.h):
 * IR_OPERAND(k) is the slot of operand k, a view that the handler reads once
 * and does not close. */
/* The self operand of a method call that LOAD_ATTR resolved to a plain
 * attribute (a module member, a class attribute) is NULL at run time: the
 * call then has no self. */
#define IR_CALL_SELF_STATE(W) \
    ((((W) & IR_F_NO_SELF) || PyValue_IsNull(IR_OPERAND(0))) \
     ? 0 : CALL_SELF_PRESENT)
#define IR_CALL_KWARGS_STATE(W) (((W) & IR_F_NO_KW) ? 0 : CALL_KWARGS_PRESENT)
#define IR_CALL_LENGTH(W) _PyIR_CallWordLength(W)
#define IR_CALL_HAS_SELF(W) (!((W) & IR_F_NO_SELF))
#define IR_OPERAND(K) IR_SLOT(_PyIR_CallOperand(this_instr, (K)))
/* Argument K of the call as the specialized handlers count them: the self
 * when there is one, else the first argument, which follows the self
 * operand's slot if the word has one that is NULL at run time. */
#define IR_CALL_ARG(K) \
    IR_OPERAND((K) + ((call_state & CALL_SELF_PRESENT) ? 0 : IR_CALL_HAS_SELF(ir_word)))
/* The first operand that a native handler passes to the callee: operand 0,
 * or operand 1 when the word has a self operand that is NULL at run time. */
#define IR_CALL_FIRST() \
    ((call_state & CALL_SELF_PRESENT) ? 0 : IR_CALL_HAS_SELF(ir_word))
/* The tuple of a CALL_KW's keyword names: its last operand is the index in
 * co_consts, which the code keeps alive. */
#define IR_CALL_KWNAMES() \
    _PyIR_AdoptTemp(PyTuple_GET_VALUE(FRAME_CO_CONSTS, \
        _PyIR_CallOperand(this_instr, (int)IR_C(ir_word) - 1)))

typedef enum {
    CALL_SELF_ABSENT,
    CALL_SELF_SUPPLIED,
} _PyCallSelfRole;

void
_PyEval_value_revalidation_error(const char *message);

/* Whether frame is still the thread's current frame and still runs the
 * executing copy of its code.  An operation can run Python; the frame and
 * its code are values the handler keeps in registers, so the check needs
 * no record of them (R-b). */
static inline int
value_frame_is_current(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    if (tstate->current_frame != frame) {
        return 0;
    }
    _PyCodeExec *exec = _PyFrame_GetCode(frame)->_co_exec;
    return exec != NULL && frame->ir_words == exec->words;
}

/* IMPORT_NAME's level as a C int, PyLong_AsInt() of it: -1 with an exception
 * set on error.  The compiler's level is an inline int. */
static inline int
value_import_level(PyValue level)
{
    if (PyValue_IsInlineInt(level)) {
        int64_t i = PyValue_InlineInt64(level);
        if (INT_MIN <= i && i <= INT_MAX) {
            return (int)i;
        }
    }
    PyObject *level_o = PyValue_AsObject(level);
    if (level_o == NULL) {
        return -1;
    }
    int ilevel = _PyValue_AsInt(PyValue_FromObjectBorrow(level_o));
    Py_DECREF(level_o);
    return ilevel;
}

/* namespace[name] for the load rows, with a lazy import reified (Python/ceval.c) */
Py_NO_INLINE _PyStatusValue
_PyEval_value_load_from_dict(PyThreadState *tstate, PyObject *namespace,
                             PyObject *name);

/* The wrappers below keep a runtime-API out-parameter in their own C frame,
 * so that the handler that calls them takes the address of none of its
 * locals (spec 3.5, R-c).  Py_NO_INLINE keeps the address from returning to
 * the handler. */




#include "ceval_macros.h"


/* Helper functions to keep the size of the largest uops down */

/* The value that a frame returns or yields to the entry frame lands in
 * entry.stack[0], slot 1 of the entry frame. */
static_assert(offsetof(_PyEntryFrame, stack) ==
              offsetof(_PyInterpreterFrame, slots) + sizeof(PyValue),
              "the entry frame's stack must follow slots[0]");

/* The entry frame's words: the Return arm of the entry frame
 * (Return.External).  Its slot 1 is a temporary, which the arm takes, so the
 * word carries no slot-class flag; the header precedes the words, as in
 * every executing copy, for IR_IS_LOCAL(). */
#define _Py_INTERPRETER_TRAMPOLINE_INSTRUCTIONS (entry_trampoline.words)




/* _PyEval_EvalFrameDefault is too large to optimize for speed with PGO on MSVC.
 */
#if (defined(_MSC_VER) && \
     (_MSC_VER < 1943) && \
     defined(_Py_USING_PGO))
#define DO_NOT_OPTIMIZE_INTERP_LOOP
#endif

#ifdef DO_NOT_OPTIMIZE_INTERP_LOOP
#  pragma optimize("t", off)
/* This setting is reversed below following _PyEval_EvalFrameDefault */
#endif


/* The iterator of iterable and its index: {iterable, tagged index 0} when
   the interpreter indexes it, {iterator, PyValue_NULL} otherwise, and
   {PyValue_NULL, PyValue_NULL} with an exception set.  Consumes iterable.
   Both come back in registers (spec 3.5, R-a); out of line, as when it was
   exported. */

int (_PyEval_StoreName)(PyThreadState *tstate, PyValueBorrow v, PyObject *name, PyObject* ns);

/* The wrappers below keep the address of a C local out of the interpreter
   handlers (spec 3.5, R-c): each runtime API with an out-parameter runs in
   its own C frame and returns its outputs by value. */


/* Out of line: _PyEval_LoadGlobalValue writes the value through a pointer.
   Returns PyValue_NULL, with an exception set, on error. */

/* The next item of iter: {1, item} (owned), {0, PyValue_NULL} at the end
   with no exception set, {-1, PyValue_NULL} with an exception set.  The
   index lives in the caller's frame slot, *index_ptr, which it updates
   (spec 3.5, R-a and R-d). */
static inline Py_ALWAYS_INLINE _PyForIterStep
_PyForIter_VirtualIteratorNextInline(PyThreadState *tstate,
                                     _PyInterpreterFrame *frame,
                                     PyValueBorrow iter, PyValue cursor);

int _PyForIter_StopIsExhaustion(PyThreadState *tstate,
                                         _PyInterpreterFrame *frame);

#if (defined(__GNUC__) && __GNUC__ >= 10 && !defined(__clang__)) && defined(__x86_64__)
/*
 * gh-129987: The SLP autovectorizer can cause poor code generation for
 * opcode dispatch in some GCC versions (observed in GCCs 12 through 15,
 * probably caused by https://gcc.gnu.org/bugzilla/show_bug.cgi?id=115777),
 * negating any benefit we get from vectorization elsewhere in the
 * interpreter loop. Disabling it significantly affected older GCC versions
 * (prior to GCC 9, 40% performance drop), so we have to selectively disable
 * it.
 */
#define DONT_SLP_VECTORIZE __attribute__((optimize ("no-tree-slp-vectorize", "no-omit-frame-pointer")))
#else
#define DONT_SLP_VECTORIZE
#endif

#ifdef WITH_DTRACE
static void
dtrace_function_entry(_PyInterpreterFrame *frame)
{
    const char *filename;
    const char *funcname;
    int lineno;

    PyCodeObject *code = _PyFrame_GetCode(frame);
    PyObject *exc = PyErr_GetRaisedException();
    filename = PyUnicode_AsUTF8(code->co_filename);
    funcname = PyUnicode_AsUTF8(code->co_name);
    PyErr_SetRaisedException(exc);
    if (filename == NULL) {
        filename = "<unknown>";
    }
    if (funcname == NULL) {
        funcname = "<unknown>";
    }
    lineno = PyUnstable_InterpreterFrame_GetLine(frame);

    PyDTrace_FUNCTION_ENTRY(filename, funcname, lineno);
}

void
_PyEval_dtrace_function_return(_PyInterpreterFrame *frame);
#endif

#ifndef NDEBUG
/* Whether the instrumentation of code, which a running frame of tstate
 * executes, is as the eval loop keeps it.  Setting events re-instruments
 * every code object with a frame on a thread's stack
 * (instrument_all_executing_code_objects), and a frame's RESUME
 * re-instruments its code when it starts, except while tracing in the
 * default build (_MAYBE_INSTRUMENT).  A walk that fails stops with the error
 * set; once Python code has handled the error, the frames the walk did not
 * reach run code older than the version that failed, until a later walk
 * completes. */
static int
instrumentation_is_current(PyThreadState *tstate, PyCodeObject *code)
{
    uintptr_t epoch = _Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker) &
                      ~_PY_EVAL_EVENTS_MASK;
    uintptr_t version = FT_ATOMIC_LOAD_UINTPTR_ACQUIRE(code->_co_instrumentation_version)
                        & ~_PyCode_OBSERVED_MARK;
    uintptr_t failed = FT_ATOMIC_LOAD_UINTPTR_ACQUIRE(
        tstate->interp->ceval.instrumentation_failed_version);
    if (version == epoch || version < failed || PyErr_Occurred()) {
        return 1;
    }
#ifdef Py_GIL_DISABLED
    return 0;
#else
    return tstate->tracing != 0;
#endif
}
#endif

Py_NO_INLINE int
_PyEval_value_operation_refresh_failed(PyThreadState *tstate,
                               _PyInterpreterFrame *frame, _PyInstr *current,
                               PyValue failed_result);

static inline Py_ALWAYS_INLINE int
value_operation_refresh(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        _PyInstr *current, PyValue failed_result)
{
    if (tstate->current_frame != frame) {
        return _PyEval_value_operation_refresh_failed(tstate, frame, current,
                                              failed_result);
    }
    PyCodeObject *code = _PyFrame_GetCode(frame);
    _PyCodeExec *exec = code->_co_exec;
    if (exec == NULL || frame->ir_words != exec->words ||
        current < exec->words || current >= exec->words + exec->nwords) {
        return _PyEval_value_operation_refresh_failed(tstate, frame, current,
                                              failed_result);
    }
    assert(instrumentation_is_current(tstate, code));
    frame->instr_ptr = current;
    return 0;
}

/* The two evaluators (Python/ceval_evaluator.h) and their switch.  A frame
 * moves to the other evaluator at the switch word (_PyEval_SwitchWord,
 * Include/internal/pycore_ceval.h).  The redirections happen where a frame
 * starts or resumes (RESUME), at a poll after a monitoring change, and for
 * the frames already on a stack, during the stop-the-world change
 * (_PyEval_RedirectFrames()).  Each evaluator's entry
 * (_PyEval_EnterNormal(), _PyEval_EnterObserving()) is declared with the
 * interpreter's functions (Python/ceval_tail.h). */

/* Whether frame, which runs in the evaluator that observing names, goes on
 * in the other one: the one that its code's observed mark asks for, or the
 * observing one for a frame of the activation that records a trace
 * (pycore_trace.h).  A generator frame does not leave the observing
 * evaluator, since its return goes on in its consumer through a completion
 * (gen_return) in the evaluator that it ran in, and the consumer may be
 * observed. */
static inline bool
_PyEval_SwitchesLoop(_PyInterpreterFrame *frame, int observing)
{
    if (frame->owner == FRAME_OWNED_BY_INTERPRETER) {
        return false;
    }
    /* The exec's code: the frame may be unstarted */
    if (_PyCode_IsObserved(_PyFrame_Exec(frame)->code)) {
        return !observing;
    }
#if _Py_TRACE_RECORDING
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)_PyThreadState_GET();
    if (impl->trace_recording && impl->eval_activation == impl->trace_activation) {
        return !observing;
    }
#endif
    return observing && frame->owner != FRAME_OWNED_BY_GENERATOR;
}

static inline uint64_t
_PyEval_LoadObserverEpoch(void)
{
    return _Py_atomic_load_uint64_acquire(&_PyEval_ObserverEpoch);
}

/* Unified stack-allocated evaluator activation, entry-frame, borrow-scope, and
 * monotonic observer-epoch lifecycle shared by _PyEval_EvalFrameLoop
 * (Python/ceval.c), direct C->JIT entries (Python/ceval_call.c), and
 * generator direct/drain scopes (Python/rop_externs_frame.c).
 *
 * Callers MUST allocate _PyObserverActivation on their own stack frame because
 * _PyEvalActivation participates in stack-order assertions and debugger walks. */
typedef struct {
    PyThreadState *tstate;
    _PyThreadStateImpl *impl;
    _PyEvalActivation activation;
    _PyBorrowStack *borrow;
    PyObject **floor;
    PyObject **outer_floor;
    uint64_t admitted_epoch;
    int outer_request;
    int outer_in_call;
} _PyObserverActivation;

static inline Py_ALWAYS_INLINE void
_PyEval_ScopeEnter(_PyObserverActivation *scope, PyThreadState *tstate,
                   int clear_in_call, _PyInstr *trampoline)
{
    _PyThreadStateImpl *tstate_impl = (_PyThreadStateImpl *)tstate;
    _PyBorrowStack *borrow = &tstate_impl->borrow;

    scope->tstate = tstate;
    scope->impl = tstate_impl;
    scope->borrow = borrow;
    scope->outer_floor = borrow->eval_floor;
    scope->outer_request = _Py_eval_breaker_bit_is_set(
        tstate, _PY_BORROW_RELEASE_BIT);
    scope->floor = borrow->top;
    borrow->eval_floor = scope->floor;
    scope->outer_in_call = borrow->in_call;
    if (clear_in_call) {
        borrow->in_call = 0;
    }
    scope->admitted_epoch = _PyEval_LoadObserverEpoch();

    _PyEvalActivation *act = &scope->activation;
    act->previous = tstate_impl->eval_activation;
    act->source_error_frame = NULL;
    act->source_error_handler = (_PyExceptionHandler){0};
    act->source_error_offset = -1;
    act->foriter_late_observed_frame = NULL;
    act->foriter_late_observed_site = NULL;
    act->observer_context = NULL;
    act->jit_departing = tstate_impl->jit_departing;
    act->observing = 0;
    act->switch_pending = 0;
    tstate_impl->jit_departing = 0;
#ifdef Py_STATS
    act->last_handler = 0;
#endif
    _PyEval_LinkActivation(tstate_impl, act);
#if _Py_STACK_GROWS_DOWN
    assert(_Py_get_machine_stack_pointer() <= (uintptr_t)act);
    assert(act->previous == NULL ||
           (uintptr_t)act < (uintptr_t)act->previous);
#else
    assert(_Py_get_machine_stack_pointer() >= (uintptr_t)act);
    assert(act->previous == NULL ||
           (uintptr_t)act > (uintptr_t)act->previous);
#endif

    _PyEntryFrame *entry = &act->entry;
    entry->frame.slots[0] = PyValue_NULL;
    entry->stack[0] = PyValue_NULL;
#if defined(Py_DEBUG)
    /* Set this to an invalid but identifiable value for debugging. */
    entry->frame.frame_obj = (PyFrameObject *)0xaaa2;
#endif
    entry->frame.f_executable = NULL;
    entry->frame.f_funcobj = NULL;
    entry->frame.instr_ptr = trampoline;
    entry->frame.ir_words = trampoline;
    entry->frame.owner = FRAME_OWNED_BY_INTERPRETER;
    entry->frame.flags = 0;
    entry->frame.return_slot = 1;
    entry->frame.return_pc = trampoline;
    entry->frame.previous = tstate->current_frame;
    entry->frame.depth = _PyThreadState_FrameDepth(tstate);
}

static inline Py_ALWAYS_INLINE void
_PyEval_ScopeLeave(_PyObserverActivation *scope)
{
    PyThreadState *tstate = scope->tstate;
    _PyThreadStateImpl *tstate_impl = scope->impl;
    _PyEvalActivation *act = &scope->activation;
    _PyBorrowStack *borrow = scope->borrow;

    assert(tstate_impl->eval_activation == act);
    assert(tstate_impl->trace_activation != act);
    _PyEval_UnlinkActivation(tstate_impl, act);
    tstate_impl->jit_departing = act->jit_departing;
    if (Py_UNLIKELY(tstate->interp->ceval.suspended_codes != NULL)) {
        _PyFrame_DrainSuspendedCodes(tstate->interp);
    }
    if (Py_UNLIKELY(act->previous == NULL &&
                    (tstate->interp->ceval.jit_dead != NULL ||
                     _PyTrace_HasDead(tstate->interp->ceval.trace))))
    {
        _PyJit_Reclaim(tstate->interp);
    }
    assert(borrow->eval_floor == scope->floor);
    _PyBorrowScope_Exit(tstate, scope->floor);
    borrow->eval_floor = scope->outer_floor;
    borrow->in_call = scope->outer_in_call;
    if (Py_UNLIKELY(scope->outer_request &&
                    scope->outer_floor != NULL &&
                    borrow->top != scope->outer_floor))
    {
        _PyBorrow_RequestRelease(tstate);
    }
    if (Py_UNLIKELY(_PyEval_LoadObserverEpoch() != scope->admitted_epoch ||
                    (act->previous != NULL && act->previous->switch_pending)))
    {
        /* Non-consumable epoch propagation: an observer mutation inside this
         * activation (or already pending on an outer activation) must survive
         * nested C-callback exits even if an inner activation consumed the
         * wake-up bit. */
        if (act->previous != NULL && !act->previous->observing) {
            act->previous->switch_pending = 1;
        }
        _Py_set_eval_breaker_bit(tstate, _PY_EVAL_LOOP_SWITCH_BIT);
    }
}

/* The word that frame goes on at, whose resume point the switch word
 * stands in for: the switch's newest entry for frame, which this removes.
 * An entry frame's switch passes the switch on to the frame that called the
 * activation, at its next poll. */
_PyInstr *_PyEval_SwitchLoop(PyThreadState *tstate, _PyInterpreterFrame *frame);

/* Drop the switch of frame, an error unwinds into it */
void _PyEval_SwitchDrop(PyThreadState *tstate, _PyInterpreterFrame *frame);

/* The LINE and INSTRUCTION events of the word at site, which the observing
 * evaluator runs before the word where they are observed
 * (_PyIR_OBSERVE_LINE, _PyIR_OBSERVE_INSTRUCTION).  0 goes on to the word,
 * 1 means a LINE callback moved the frame (return_pc names the word to run)
 * and -1 that a callback raised. */
Py_NO_INLINE int
_PyEval_LocationEvents(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       _PyInstr *site);

Py_NO_INLINE _PyIRErrorResult
_PyEval_ProcessError(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     _PyInstr *origin, uint32_t entry);

/* The caller holds value in C, which is an external reference to the cyclic
 * collector. Every frame write precedes the first close. */
/* The helper of an outlined handler (CALL_INTRINSIC_1), in line in the
 * function that runs it. Defined below, with the code it shares. */
static inline Py_ALWAYS_INLINE PyValue
(_PyEval_CallIntrinsic1)(PyThreadState *tstate, int oparg, PyValueBorrow value);

/* The evaluation loop: one activation.  It is a borrow scope with a floor
 * (pyjit/design/native-boundary.md, section 2).
 *
 * The release invariant: when _Py_HandlePending() releases the entries above
 * eval_floor, no live C frame between the floor and the current instruction
 * holds a mark or a borrow.  Every caller of _Py_HandlePending() is at an
 * instruction boundary of this activation, where all native code it called
 * has returned.  So the floor is set here, around the evaluator, and not in
 * _PyEval_EvalFrame(): a PEP 523 hook runs C code between the two, and
 * anything it pushed would be released while still live.
 *
 * The loop sets up the activation and calls the evaluator, ir_evaluate(),
 * which runs the frames until INTERPRETER_EXIT or an unhandled error leaves
 * it.  It keeps an external name so that debuggers and profilers
 * (Tools/gdb/libpython.py) can find its frames. */
PyValue _PyEval_EvalFrameLoop(PyThreadState *tstate,
                              _PyInterpreterFrame *frame, int throwflag);

Py_NO_INLINE PyValue _Py_HOT_FUNCTION DONT_SLP_VECTORIZE
_PyEval_EvalFrameLoop(PyThreadState *tstate, _PyInterpreterFrame *frame, int throwflag);

#ifdef DO_NOT_OPTIMIZE_INTERP_LOOP
#  pragma optimize("", on)
#endif

/* The evaluation loop for callers that take the value of the frame as it is
 * (the value vectorcall of a Python function, generators).  A PEP 523 hook
 * returns an object, which it steals back. */
static inline Py_ALWAYS_INLINE PyValue
eval_frame_value(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 int throwflag)
{
    if (tstate->interp->eval_frame == NULL) {
        EVAL_CALL_STAT_INC(EVAL_CALL_TOTAL);
        return _PyEval_EvalFrameLoop(tstate, frame, throwflag);
    }
    return _PyValue_FromObjectResult(_PyEval_EvalFrame(tstate, frame, throwflag));
}

static inline Py_ALWAYS_INLINE _PyIRStepResult
complete_step_impl(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyInstr *site, int base, int destination,
                   _PyInstr *exit, PyValue value, enum _PyIRStepKind kind)
{
    assert(_PyValue_IsHome(value));
    PyValue *window = frame->slots + base;
    PyValue receiver = window[0];
    PyCodeObject *code = _PyFrame_GetCode(frame);
    frame->instr_ptr = site;
    if (code->_co_monitoring != NULL && PyValue_IsObject(receiver)) {
        PyObject *object = PyValue_AsKnownObjectBorrow(receiver);
        if (PyGen_CheckExact(object) || PyCoro_CheckExact(object)) {
            _PyIRStepResult observed = _PyIR_ObserveStep(
                tstate, frame, site, exit, PyValue_Borrow(value), kind, 0);
            if (observed.status < 0) {
                PyObject *error = PyErr_GetRaisedException();
                assert(error != NULL);
                PyValue_XCLOSE(value);
                PyErr_SetRaisedException(error);
                observed.next = frame->instr_ptr + 1;
                return observed;
            }
            if (observed.status == _PY_IR_STEP_REDIRECT) {
                PyValue_XCLOSE(value);
                observed.next = frame->instr_ptr;
                return observed;
            }
        }
    }

    /* A nonredirecting PRE callback cannot move the active frame or mutate
     * its scratch window. Its homes anchor receiver throughout observation;
     * a redirect returned above, before any cached input is reused.
     *
     * Commit the outcome without callbacks. A SEND destination may overlap
     * any input; detach the whole window before publishing it. */
    PyValue cursor = window[1];
    PyValue sent = kind != _PY_IR_FOR_ITER ? window[2] : PyValue_NULL;
    window[0] = window[1] = PyValue_NULL;
    if (kind != _PY_IR_FOR_ITER) {
        window[2] = PyValue_NULL;
    }
    PyValue displaced = PyValue_NULL;
    if (kind != _PY_IR_FOR_ITER) {
        assert(destination < _PyFrame_NumSlots(frame));
        displaced = frame->slots[destination];
        assert(destination < (int)_PyFrame_Exec(frame)->nfixed ||
               destination == _PyFrame_DiscardSlot(frame) ||
               PyValue_IsNull(displaced));
        frame->slots[destination] = value;
        _PyValue_CheckHome(value);
        value = PyValue_NULL;
    }
    frame->return_pc = exit;
    _PyIRStepResult observed = {exit, _PY_IR_STEP_EXIT};
    if (code->_co_monitoring != NULL) {
        observed = _PyIR_ObserveStep(
            tstate, frame, site, exit, PyValue_Borrow(PyValue_None), kind, 1);
    }
    /* POST callbacks run at the semantic operation for exception attribution.
     * Once they succeed, finalizers see its completed continuation. */
    if (observed.status >= 0) {
        frame->instr_ptr = observed.next;
    }
    PyObject *error = observed.status < 0 ? PyErr_GetRaisedException() : NULL;
    assert(observed.status >= 0 || error != NULL);
    PyValue_XCLOSE(sent);
    PyValue_XCLOSE(cursor);
    PyValue_XCLOSE(receiver);
    PyValue_XCLOSE(displaced);
    PyValue_XCLOSE(value);
    if (observed.status < 0) {
        PyErr_SetRaisedException(error);
        observed.next = frame->instr_ptr + 1;
        return observed;
    }
    observed.next = frame->instr_ptr;
    return observed;
}

Py_VALUE_ENTRY PyObject *
_PyFunction_Vectorcall(PyObject *func, PyObject *const *stack, size_t nargsf,
                       PyObject *kwnames);

/* Logic for matching an exception in an except* clause (too
   complicated for inlining).
*/


/* Iterate v (borrowed) argcnt times and store the results in out[0], out[1],
   ... in the order they come.  Return 1 for success, 0 if error: the values
   already stored are closed.

   If argcntafter == -1, do a simple unpack. If it is >= 0, do an unpack
   with a variable target, whose list is stored after the argcnt values,
   followed by the argcntafter values that end the iterable.
*/











































/* Extract a slice index from a PyLong or an object with the
   nb_index slot defined, and store in *pi.
   Silently reduce values larger than PY_SSIZE_T_MAX to PY_SSIZE_T_MAX,
   and silently boost values less than PY_SSIZE_T_MIN to PY_SSIZE_T_MIN.
   Return 0 on error, 1 on success.
*/



#define CANNOT_CATCH_MSG "catching classes that do not inherit from "\
                         "BaseException is not allowed"

#define CANNOT_EXCEPT_STAR_EG "catching ExceptionGroup with except* "\
                              "is not allowed. Use except instead."


/* The intrinsics of CALL_INTRINSIC_1 other than unary plus take objects.
   Only PRINT and ASYNC_GEN_WRAP can get a number: this boxes it here, in a
   record that the handler does not carry. Returns the result, or
   PyValue_NULL with an exception set. */
static inline Py_ALWAYS_INLINE PyValue
(_PyEval_CallIntrinsic1)(PyThreadState *tstate, int oparg, PyValueBorrow value)
{
    if (oparg == INTRINSIC_ASYNC_GEN_WRAP) {
        PyObject *res_o = _PyAsyncGenValueWrapperNewValue(tstate, value);
        return res_o == NULL ? PyValue_NULL : PyValue_FromObjectSteal(res_o);
    }
    if (PyValue_IsPointerSpace(value)) {
        // An object goes to the intrinsic as it is; only a number needs a box
        PyObject *res_o = _PyIntrinsics_UnaryFunctions[oparg].func(
            tstate, PyValue_AsKnownObjectBorrow(value));
        return res_o == NULL ? PyValue_NULL : PyValue_FromObjectSteal(res_o);
    }
    PyObject *boxes[1];
    _PyValueTemps temps = {boxes, 0, 1};
    PyValue res = PyValue_NULL;
    PyObject *value_o = _PyValueTemps_Object(&temps, value);
    if (value_o != NULL) {
        PyObject *res_o = _PyIntrinsics_UnaryFunctions[oparg].func(tstate, value_o);
        if (res_o != NULL) {
            res = PyValue_FromObjectSteal(res_o);
        }
    }
    _PyValueTemps_Close(&temps);
    return res;
}

/* The call protocol, then the leaf bodies */
#include "ceval_call.h"
#include "ceval_leaves.h"
#include "generated_rop_spans.h"   // _PyRopSpan_<leaf>(), the gathers of value spans

/* The compiler's number of each member of IntrinsicId, in declaration order */
static const uint8_t rop_intrinsic_number[] = {
    INTRINSIC_PRINT, INTRINSIC_IMPORT_STAR, INTRINSIC_STOPITERATION_ERROR,
    INTRINSIC_ASYNC_GEN_WRAP,
    INTRINSIC_LIST_TO_TUPLE, INTRINSIC_TYPEVAR, INTRINSIC_PARAMSPEC,
    INTRINSIC_TYPEVARTUPLE, INTRINSIC_SUBSCRIPT_GENERIC,
    INTRINSIC_TYPEALIAS, INTRINSIC_BUILD_FROZENSET,
    INTRINSIC_PREP_RERAISE_STAR, INTRINSIC_TYPEVAR_WITH_BOUND,
    INTRINSIC_TYPEVAR_WITH_CONSTRAINTS, INTRINSIC_SET_FUNCTION_TYPE_PARAMS,
    INTRINSIC_SET_TYPEPARAM_DEFAULT, INTRINSIC_ADD_CONDITIONAL_ANNOTATION,
    INTRINSIC_MATCH_CLASS_ISINSTANCE,
    INTRINSIC_GETATTR, INTRINSIC_SETATTR,
};

void
(_PyEval_FormatKwargsError)(PyThreadState *tstate, PyValueBorrow func, PyObject *kwargs, PyObject *dupkey);

/* FOR_ITER's step: the item and 1, the completion value and 0, or the
 * error and -1; a StopIteration is the completion.  The cursor goes in and
 * comes out, advanced by an item of an index-protocol iterator. */
static inline Py_ALWAYS_INLINE _PyForIterStep
_PyForIter_VirtualIteratorNextInline(PyThreadState *tstate,
                                     _PyInterpreterFrame *frame,
                                     PyValueBorrow iter, PyValue cursor)
{
    _PyForIterStep result = {0, PyValue_NULL, cursor};
    PyObject *iter_o = PyValue_AsKnownObjectBorrow(iter);
    PyValueBorrow index = PyValue_Borrow(cursor);
    if (PyValue_IsTaggedIndex(index)) {
        intptr_t i = PyValue_UntagIndex(index);
        assert(i >= 0);
        _PyValueIndexPair next_index = Py_TYPE(iter_o)->_tp_iteritem(iter_o, i);
        i = next_index.index;
        result.value = next_index.value;
        if (PyValue_IsNull(next_index.value)) {
            result.status = i < 0 ? -1 : 0;
            return result;
        }
        result.cursor = PyValue_TagIndex(i);
        result.status = 1;
        return result;
    }
    PyTypeObject *iter_type = Py_TYPE(iter_o);
    _Py_iternextvaluefunc next_value = _PyType_VALUE_SLOT(iter_type, iternext);
    _PyStatusValue step;
    if (next_value != NULL) {
        _PyType_CHECK_VALUE_ROW(iter_type, _Py_VALUE_SLOT_INDEX_iternext);
        step = next_value(iter_o);
        assert(step.status != PYGEN_NEXT || !PyValue_IsNull(step.value));
        assert(step.status != PYGEN_ERROR || PyValue_IsNull(step.value));
    }
    else {
        step = _PyValue_IterStep(iter_o);
    }
    /* An item, or the semantic completion, which reports an implicit
     * StopIteration once and keeps the returned owner without fabricating
     * a separate RAISE. Both are the caller's status and value as they are. */
    if (step.status != PYGEN_ERROR) {
        result.status = step.status;
        result.value = step.value;
        return result;
    }
    if (_PyForIter_StopIsExhaustion(tstate, frame)) {
        return result;
    }
    result.status = -1;
    return result;
}

Py_NO_INLINE int
_PyForIter_StopIsExhaustion(PyThreadState *tstate, _PyInterpreterFrame *frame);

/* The rows that the register arms always inline, wherever the arms run */
#include "generated_rop_inline.h"

/* The completion of the word that entered a generator, an arm that runs in
 * the consumer's frame with the generator's value (Python/ceval_steps.c).
 * It returns 0, the word completed and goes on at the next one, or: RAISED
 * the word raised, its raise checkpoint in force; BRANCH it completed at
 * its static target; REDIRECT it completed and the frame's control moved
 * while it ran (a debugger's jump, or a switch of evaluator), so its
 * successor is frame->return_pc. */
#define _PyIR_RAISED    1
#define _PyIR_BRANCH    2
#define _PyIR_REDIRECT  4
typedef int (*_PyRopCompletion)(PyThreadState *, _PyInterpreterFrame *,
                                _PyIRWord *, PyValue);

extern const _PyRopCompletion _PyRop_Completions[ROP_NUM_HANDLERS];

/* The observing evaluator's: an observer's for each arm of an event family */
extern const _PyRopCompletion _PyRop_ObservingCompletions[ROP_NUM_HANDLERS];

/* The completion of the consumer's word at site (Python/ceval_steps.c) */
int _PyEval_ir_complete(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        _PyInstr *site, PyValue value, int observed);

/* The event of an instrumented branch (Python/ceval_steps.c), which the
 * evaluator calls */
Py_NO_INLINE _PyIRTransfer
_PyEval_ir_event_edge(PyThreadState *tstate, _PyInterpreterFrame *frame,
              _PyInstr *this_instr, _PyInstr *source, _PyInstr *next,
              int event, int edge);

Py_NO_INLINE _PyIRTransfer
_PyEval_ir_switch_branch(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         _PyInstr *site, _PyInstr *next, int taken);

_PyIRTransfer _PyEval_ir_GEN_REDIRECT_EFFECT(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                     _PyInstr *next_instr, _PyIRWord ir_word);

#endif /* Py_CEVAL_SHARED_H */
