/* Shared ROP leaf declarations and minimal inline leaf helpers used by both
 * the evaluator (Python/ceval_shared.h) and the trace IR op table
 * (Python/trace_ir.c -> Python/generated_trace_ops.c.h). */
#ifndef Py_INTERNAL_ROP_LEAVES_H
#define Py_INTERNAL_ROP_LEAVES_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_attr_recipe.h"     // _PyAttrRecipe
#include "pycore_backoff.h"         // backoff_counter_triggers()
#include "pycore_call.h"            // _Py_METH_CALL_FLAGS
#include "pycore_cell.h"            // _PyCell_GetValue()
#include "pycore_ceval.h"           // _Py_HandlePending()
#include "pycore_code.h"            // _PyCodeExec
#include "pycore_dict.h"            // _PyDict_SetValue()
#include "pycore_emscripten_signal.h" // _Py_CHECK_EMSCRIPTEN_SIGNALS_PERIODICALLY()
#include "pycore_feedback.h"        // _PyFbHeader, _PyFbCall
#include "pycore_frame.h"           // _PyInterpreterFrame
#include "pycore_function.h"        // _PyFunction_Vectorcall()
#include "pycore_genobject.h"       // PyGenObject, _PyGen_CLAIM_BOUND
#include "pycore_global_recipe.h"   // _PyGlobalRecipe
#include "pycore_honesty.h"         // _PyRop_Extern()
#include "pycore_instruments.h"     // _PyInstrumentation_MISSING
#include "pycore_interpframe.h"     // _PyFrame_Slots(), _PyFrame_PushUnchecked()
#include "pycore_ir.h"              // _PyIRWord, _PyIR_CallOperand()
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_list.h"            // _PyList_BinarySlice(), _PyList_SliceSubscript()
#include "pycore_object.h"          // _PyObject_IsUniquelyReferenced()
#include "pycore_pyatomic_ft_wrappers.h" // FT_ATOMIC_*
#include "pycore_pyerrors.h"        // _PyErr_Occurred()
#include "pycore_pystate.h"         // _PyThreadStateImpl
#include "pycore_pystats.h"         // CALL_STAT_INC()
#include "pycore_qsbr.h"            // _Py_qsbr_quiescent_state()
#include "pycore_range.h"           // PyRangeIter_Type
#include "pycore_rop_macros.h"      // _PyRop_RecursionBudget()
#include "pycore_rop_metadata.h"    // ROP_HANDLER_*
#include "pycore_rop_rows.h"        // _PyRop_IsObject(), _PyStatusValue
#include "pycore_tuple.h"           // _PyTuple_BinarySlice()
#include "pycore_unicodeobject.h"   // _PyUnicode_BinarySlice()
#include "pycore_value.h"           // PyValue, PyValueBorrow
#include "pycore_value_call.h"      // _PyValue_CallAdapter()
#include "pycore_value_ops.h"       // _PyValue_GetItem(), _PyValue_SetItem()

#include <stdbool.h>
#include <string.h>

/* ---- Shared evaluator/leaf primitives ---- */

#ifndef IR_OBSERVING
#  define IR_OBSERVING 0
#endif

#ifdef Py_GIL_DISABLED
#  define QSBR_QUIESCENT_STATE(tstate) _Py_qsbr_quiescent_state(((_PyThreadStateImpl *)tstate)->qsbr)
#else
#  define QSBR_QUIESCENT_STATE(tstate)
#endif

// Try to lock an object in the free threading build, if it's not already
// locked. Use with a DEOPT_IF() to deopt if the object is already locked.
// These are no-ops in the default GIL build.
#ifdef Py_GIL_DISABLED
#  define LOCK_OBJECT(op) PyMutex_LockFast(&(_PyObject_CAST(op))->ob_mutex)
#  define UNLOCK_OBJECT(op) PyMutex_Unlock(&(_PyObject_CAST(op))->ob_mutex)
#else
#  define LOCK_OBJECT(op) (1)
#  define UNLOCK_OBJECT(op) ((void)0)
#endif

/* Call flag bit shared between call helpers and evaluator */
#ifndef CALL_SELF_PRESENT
#  define CALL_SELF_PRESENT 32
#endif

/* Baseline stencils (Python/jit_stencils.c) redefine this to mark departure */
#ifndef IR_MARK_DEPARTURE
#  define IR_MARK_DEPARTURE() ((void)0)
#endif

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

/* Counters live in feedback entries (pycore_feedback.h).  fb is the entry
 * header of the instruction, or NULL if it has none, which never triggers.
 * Entry 0, the header that the sites without an entry share, never triggers
 * either: its counter is unreachable (make_exec() in ir.c), which
 * backoff_counter_triggers() never reports. */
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

int _Py_CheckRecursiveCallPy(PyThreadState *tstate, int depth);

/* The start of frame: past the recursion limit, RecursionError (or a fatal
 * error past the headroom of a handler) */
static inline int
_Py_EnterRecursivePy(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    return Py_UNLIKELY(frame->depth > tstate->py_recursion_limit) &&
        _Py_CheckRecursiveCallPy(tstate, frame->depth);
}

static inline bool
IS_PEP523_HOOKED(PyThreadState *tstate)
{
    return tstate->interp->eval_frame != NULL;
}

/* Whether the thread has an event for _Py_HandlePending(): one load and test
 * of its eval breaker, the periodic checks' fast path. */
static inline bool
_Py_EvalBreakerHasEvents(PyThreadState *tstate)
{
    return (_Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker) & _PY_EVAL_EVENTS_MASK) != 0;
}

/* The thread's eval breaker: its event bits and the global instrumentation
 * version, by a relaxed load as _Py_EvalBreakerHasEvents() reads it. */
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
 * it pushes: gen is created or suspended, and no other thread holds it. */
static inline bool
gen_may_claim(PyGenObject *gen)
{
    int8_t frame_state = FT_ATOMIC_LOAD_INT8_RELAXED(gen->gi_frame_state);
#ifndef Py_GIL_DISABLED
    assert(frame_state != FRAME_SUSPENDED_YIELD_FROM_LOCKED);
#endif
    return frame_state < _PyGen_CLAIM_BOUND;
}

/* Claim gen, which gen_may_claim() accepted. */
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

/* Whether the start of frame skips the word at RESUME, its instr_ptr: a
 * Resume.Poll that would do nothing. */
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
 * RESUME, the word at resume: a Resume.Poll. */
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
 * (Thread.depth_soft). */
static inline int
_PyRop_StartSlow(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    if (_Py_EnterRecursivePy(tstate, frame)) {
        return -1;
    }
    _Py_RestoreDepthSoft(tstate);
    return 0;
}

/* A frame whose code has live entries goes on in the code's unit when its
 * child returns, so it needs no switch. */
static inline bool
_PyEval_SwitchSkips(_PyInterpreterFrame *frame)
{
#ifdef _PY_JIT_SUPPORTED
    return frame->owner != FRAME_OWNED_BY_INTERPRETER &&
           _PyFrame_JitEntries(frame) != NULL;
#else
    (void)frame;
    return false;
#endif
}

/* Make frame go on at real through the switch word: push the switch and
 * redirect return_pc.  Returns 1, the status of a redirect. */
PyAPI_FUNC(int) _PyEval_SwitchAt(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                 _PyInstr *real);

/* Core evaluator helper prototypes referenced by leaf rows */
PyAPI_FUNC(PyValue) _PyEval_value_subscript(PyValueBorrow container, PyValueBorrow key);
PyAPI_FUNC(PyValue) _PyEval_value_binary_op(uint32_t oparg, PyValueBorrow lhs, PyValueBorrow rhs);
PyAPI_FUNC(PyValue) _PyEval_value_binary_after_first(uint32_t oparg, PyValueBorrow lhs, PyValueBorrow rhs);
PyAPI_FUNC(PyValue) _PyEval_GetAIter(PyThreadState *tstate, PyValue obj);
PyAPI_FUNC(PyObject *) _PyEval_slice_of_bounds(PyValueBorrow start, PyValueBorrow stop);

/* The bounds of a slice with no step, as PySlice_Unpack() gives them, if
   start and stop are each an inline int or None, and one is an inline int. */
static inline bool
inline_slice_bounds(PyValueBorrow start, PyValueBorrow stop,
                    Py_ssize_t *istart, Py_ssize_t *istop)
{
    if (!PyValue_IsInlineInt(start) && !PyValue_IsInlineInt(stop)) {
        return false;
    }
    if (PyValue_IsInlineInt(start)) {
        *istart = PyValue_InlineInt64(start);
    }
    else if (PyValue_IsNone(start)) {
        *istart = 0;
    }
    else {
        return false;
    }
    if (PyValue_IsInlineInt(stop)) {
        *istop = PyValue_InlineInt64(stop);
    }
    else if (PyValue_IsNone(stop)) {
        *istop = PY_SSIZE_T_MAX;
    }
    else {
        return false;
    }
    return true;
}

/* container[start:stop], for BINARY_SLICE: an owner of the item, or
 * PyValue_NULL with an exception set. */
static inline Py_ALWAYS_INLINE PyValue
(_PyEval_BinarySlice)(PyValueBorrow container_st, PyValueBorrow start_st, PyValueBorrow stop_st)
{
    if (PyValue_IsPointerSpace(container_st)) {
        PyObject *container = PyValue_AsKnownObjectBorrow(container_st);
        PyObject *res = NULL;
        Py_ssize_t start, stop;
        if (inline_slice_bounds(start_st, stop_st, &start, &stop)) {
            if (PyList_CheckExact(container)) {
                PySlice_AdjustIndices(PyList_GET_SIZE(container), &start, &stop, 1);
                res = PyList_GetSlice(container, start, stop);
                goto done;
            }
            if (PyTuple_CheckExact(container)) {
                PySlice_AdjustIndices(PyTuple_GET_SIZE(container), &start, &stop, 1);
                res = PyTuple_GetSlice(container, start, stop);
                goto done;
            }
            if (PyUnicode_CheckExact(container)) {
                PySlice_AdjustIndices(PyUnicode_GET_LENGTH(container), &start, &stop, 1);
                res = PyUnicode_Substring(container, start, stop);
                goto done;
            }
        }
        else if (PyValue_IsPointerSpace(start_st) &&
                 PyValue_IsPointerSpace(stop_st))
        {
            /* Object bounds (None, or an object with __index__): the type's
               own slicing reads them without a slice object. */
            PyObject *start_o = PyValue_AsKnownObjectBorrow(start_st);
            PyObject *stop_o = PyValue_AsKnownObjectBorrow(stop_st);
            if (PyList_CheckExact(container)) {
                res = _PyList_BinarySlice(container, start_o, stop_o);
                goto done;
            }
            if (PyTuple_CheckExact(container)) {
                res = _PyTuple_BinarySlice(container, start_o, stop_o);
                goto done;
            }
            if (PyUnicode_CheckExact(container)) {
                res = _PyUnicode_BinarySlice(container, start_o, stop_o);
                goto done;
            }
        }
        goto generic;
done:
        return res == NULL ? PyValue_NULL : PyValue_FromObjectSteal(res);
    }
generic:;
    PyObject *slice = _PyEval_slice_of_bounds(start_st, stop_st);
    if (slice == NULL) {
        return PyValue_NULL;
    }
    PyValue res = _PyValue_GetItem(container_st, PyValue_FromObjectBorrow(slice));
    Py_DECREF(slice);
    return res;
}

#define _PyEval_BinarySlice(V0, V1, V2) \
    (_PyEval_BinarySlice)(PyValue_Borrow(V0), PyValue_Borrow(V1), PyValue_Borrow(V2))

int (_PyEval_StoreSlice)(PyValueBorrow v_st, PyValueBorrow container_st,
                         PyValueBorrow start_st, PyValueBorrow stop_st);
int (_PyEval_CheckExceptTypeValidValue)(PyThreadState *tstate, PyValueBorrow right);
int (_PyEval_CheckExceptStarTypeValidValue)(PyThreadState *tstate, PyValueBorrow right);
Py_NO_INLINE PyValue (_PyEval_CallIntrinsic2)(PyThreadState *tstate, int oparg,
                                              PyValueBorrow value2, PyValueBorrow value1);
Py_NO_INLINE PyValue (_PyEval_CallMethodDescriptorO)(PyThreadState *tstate, PyCFunction cfunc,
                                                     PyValueBorrow self, PyValueBorrow arg);
Py_NO_INLINE PyValue (_PyEval_CallMethodDescriptorNoArgs)(PyThreadState *tstate, PyCFunction cfunc,
                                                          PyValueBorrow self);
PyObject *(_PyEval_GetAwaitable)(PyValueBorrow iterable_value, int oparg);

/* ---- Shared call-protocol leaf helpers & prototypes ---- */

/* Copy N (0..IR_OPERANDS_PER_WORD) operands of the call at HEAD, from
 * operand FIRST on, to ARGS. */
static inline Py_ALWAYS_INLINE void
call_native_gather(const _PyIRWord *head, const PyValue *slots,
                   int first, int n, PyValue *args)
{
    static_assert(IR_OPERANDS_PER_WORD == 4, "unrolled for 4 operands per word");
    assert(n >= 0 && n <= IR_OPERANDS_PER_WORD);
    if (n <= 0) {
        return;
    }
    uint64_t fields = head[1] >> (16 + 12 * first);
    args[0] = slots[fields & IR_FIELD_MAX];
    if (n > 1) {
        args[1] = slots[(fields >> 12) & IR_FIELD_MAX];
        if (n > 2) {
            args[2] = slots[(fields >> 24) & IR_FIELD_MAX];
            if (n > 3) {
                args[3] = slots[(fields >> 36) & IR_FIELD_MAX];
            }
        }
    }
}
#define CALL_NATIVE_GATHER(HEAD, SLOTS, FIRST, N, ARGS) \
    call_native_gather((HEAD), (SLOTS), (FIRST), (N), (ARGS))

Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyEval_call_vector(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    const _PyIRWord *head, PyValueBorrow callable);

Py_NO_INLINE PyAPI_FUNC(void)
_PyEval_rop_call_retire_operands(_PyInterpreterFrame *frame, const _PyIRWord *head);

PyAPI_FUNC(PyValue)
_PyEval_frame_clear_and_pop(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            PyValue result);

static inline Py_ALWAYS_INLINE PyValue
call_builtin_values(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    const _PyIRWord *head, _PyIRWord word,
                    PyValueBorrow callable, int first)
{
    PyCFunctionObject *func =
        (PyCFunctionObject *)PyValue_AsKnownObjectBorrow(callable);
    int flags = func->m_ml->ml_flags;
    int n = (int)IR_C(word) - first;
    assert(!(flags & (METH_O | METH_NOARGS)) || n == ((flags & METH_O) ? 1 : 0));
    if (Py_UNLIKELY(first + n > IR_OPERANDS_PER_WORD)) {
        return _PyEval_call_vector(tstate, frame, head, callable);
    }
    PyValue args_buf[IR_OPERANDS_PER_WORD];
    const PyValue *args = NULL;
    if (n == 1) {
        args_buf[0] = _PyFrame_Slots(frame)[(head[1] >> (16 + 12 * first)) & IR_FIELD_MAX];
        args = args_buf;
    }
    else if (n > 1) {
        CALL_NATIVE_GATHER(head, _PyFrame_Slots(frame), first, n, args_buf);
        args = args_buf;
    }
    if (flags & METH_VALUE) {
        _PyCFunctionValue meth = (_PyCFunctionValue)(void(*)(void))
                                 func->m_ml->ml_meth;
        PyValue result = meth(_PyCFunction_GET_SELF_VALUE((PyObject *)func),
                              args, n, NULL);
        _PyValue_ASSERT_RESULT(tstate, result);
        return result;
    }
    return _PyValue_CallAdapter(
        tstate, (PyObject *)func, func->vectorcall, args, (size_t)n, NULL);
}

static inline Py_ALWAYS_INLINE PyValue
call_class_values(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  const _PyIRWord *head, _PyIRWord word, PyValueBorrow callable,
                  int first)
{
    int n = (int)IR_C(word) - first;
    if (Py_UNLIKELY(first + n > IR_OPERANDS_PER_WORD)) {
        return _PyEval_call_vector(tstate, frame, head, callable);
    }
    PyValue args_buf[IR_OPERANDS_PER_WORD];
    const PyValue *args = NULL;
    if (n == 1) {
        args_buf[0] = _PyFrame_Slots(frame)[(head[1] >> (16 + 12 * first)) & IR_FIELD_MAX];
        args = args_buf;
    }
    else if (n > 1) {
        CALL_NATIVE_GATHER(head, _PyFrame_Slots(frame), first, n, args_buf);
        args = args_buf;
    }
    PyTypeObject *cls = (PyTypeObject *)PyValue_AsKnownObjectBorrow(callable);
    _Py_vectorcallvaluefunc value_call;
    memcpy(&value_call, &cls->tp_value_vectorcall, sizeof(value_call));
    if (value_call != NULL) {
        PyValue result = value_call(tstate, (PyObject *)cls, args, (size_t)n,
                                    NULL);
        _PyValue_ASSERT_RESULT(tstate, result);
        return result;
    }
    return _PyValue_CallAdapter(tstate, (PyObject *)cls, cls->tp_vectorcall,
                                args, (size_t)n, NULL);
}

static inline Py_ALWAYS_INLINE PyValue
call_descriptor_values(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       const _PyIRWord *head, _PyIRWord word,
                       PyValueBorrow callable, int first)
{
    PyMethodDescrObject *descr =
        (PyMethodDescrObject *)PyValue_AsKnownObjectBorrow(callable);
    int flags = descr->d_method->ml_flags;
    int n = (int)IR_C(word) - first;
    assert(n > 0);
    assert(!(flags & (METH_O | METH_NOARGS)) || n == ((flags & METH_O) ? 2 : 1));
    PyValue *slots = _PyFrame_Slots(frame);
    assert(PyValue_TYPE(slots[_PyIR_CallOperand(head, first)]) ==
           descr->d_common.d_type);
    if (Py_UNLIKELY(first + n > IR_OPERANDS_PER_WORD)) {
        return _PyEval_call_vector(tstate, frame, head, callable);
    }
    PyValue args[IR_OPERANDS_PER_WORD];
    if (n == 1) {
        PyValue self = slots[(head[1] >> (16 + 12 * first)) & IR_FIELD_MAX];
        if (flags & METH_VALUE) {
            _PyCFunctionValue meth = (_PyCFunctionValue)(void(*)(void))
                                     descr->d_method->ml_meth;
            PyValue result = meth(PyValue_Borrow(self), NULL, 0, NULL);
            _PyValue_ASSERT_RESULT(tstate, result);
            return result;
        }
        args[0] = self;
        return _PyValue_CallAdapter(
            tstate, (PyObject *)descr, descr->vectorcall, args, 1, NULL);
    }
    CALL_NATIVE_GATHER(head, slots, first, n, args);
    if (flags & METH_VALUE) {
        _PyCFunctionValue meth = (_PyCFunctionValue)(void(*)(void))
                                 descr->d_method->ml_meth;
        PyValue result = meth(PyValue_Borrow(args[0]), args + 1, n - 1, NULL);
        _PyValue_ASSERT_RESULT(tstate, result);
        return result;
    }
    return _PyValue_CallAdapter(
        tstate, (PyObject *)descr, descr->vectorcall, args, (size_t)n, NULL);
}

/* Release the callable operand of a call, a temporary that the call owns. */
static inline void
call_release_callable(_PyInterpreterFrame *frame, _PyIRWord word)
{
    if (!(word & IR_F_LOCAL_B)) {
        PyValue *home = &_PyFrame_Slots(frame)[IR_B(word)];
        PyValue owner = *home;
        *home = PyValue_NULL;
        PyValue_XCLOSE(owner);
    }
}

/* @release_callable (Python/register_ops/calls.rop) */
static inline Py_ALWAYS_INLINE void
_PyRop_ReleaseCallable(_PyInterpreterFrame *frame, PyValue *fn, const _PyIRWord *head)
{
    assert(fn == &_PyFrame_Slots(frame)[IR_B(head[0])]);
    (void)fn;
    call_release_callable(frame, head[0]);
}

/* The generic call arms record what they call. */
static inline Py_ALWAYS_INLINE void
_PyRop_RecordCallTarget(PyValueBorrow fn, _PyFbCall *entry)
{
    _PyFbCallTarget *seen = &entry->seen;
    if (entry->h.kind != FB_CALL) {
        return;
    }
    if (_PyValue_Word(fn) != FT_ATOMIC_LOAD_UINTPTR_RELAXED(seen->last) &&
        FT_ATOMIC_LOAD_UINT32_RELAXED(seen->key) != _PyFbCallKey_MEGA)
    {
        _PyRop_RecordCallTargetChange(seen, fn);
        return;
    }
    uint32_t count = FT_ATOMIC_LOAD_UINT32_RELAXED(seen->count);
    FT_ATOMIC_STORE_UINT32_RELAXED(seen->count, count + (count != UINT32_MAX));
}

/* The call_state of the call at head: whether its self is present at run time */
static inline int
rop_call_self_state(_PyInterpreterFrame *frame, const _PyIRWord *head)
{
    if (!_PyIR_CallHasSelf(head[0])) {
        return 0;
    }
    PyValue self = _PyFrame_Slots(frame)[_PyIR_CallOperand(head, 0)];
    return PyValue_IsNull(self) ? 0 : CALL_SELF_PRESENT;
}

/* frame.HasSelf and frame.SelfOperand (Python/register_ops/lib/call.rop) */
static inline Py_ALWAYS_INLINE bool
_PyRop_CallHasSelf(const _PyIRWord *head)
{
    return _PyIR_CallHasSelf(head[0]);
}

static inline Py_ALWAYS_INLINE PyValueBorrow
_PyRop_CallSelfOperand(_PyInterpreterFrame *frame, const _PyIRWord *head)
{
    assert(_PyIR_CallHasSelf(head[0]));
    return PyValue_Borrow(_PyFrame_Slots(frame)[_PyIR_CallOperand(head, 0)]);
}

/* The number of arguments the callee receives: the operands, less a self
 * that is NULL at run time */
static inline int
rop_call_argcount(_PyInterpreterFrame *frame, const _PyIRWord *head)
{
    _PyIRWord word = head[0];
    int n = (int)IR_C(word);
    if (!(word & IR_F_NO_SELF) && !rop_call_self_state(frame, head)) {
        n--;
    }
    return n;
}

/* The first operand that the callee receives (IR_CALL_FIRST) */
static inline int
rop_call_first(_PyInterpreterFrame *frame, const _PyIRWord *head)
{
    return rop_call_self_state(frame, head) ? 0 : _PyIR_CallHasSelf(head[0]);
}

/* The operand that the callee receives as its argument k */
static inline PyValue
rop_call_arg(_PyInterpreterFrame *frame, const _PyIRWord *head, int k)
{
    return _PyFrame_Slots(frame)[_PyIR_CallOperand(head, rop_call_first(frame, head) + k)];
}

/* The fields of a new frame that its start reads, beside those that
 * frame.PushExact set */
static inline Py_ALWAYS_INLINE void
_PyRop_PushHead(_PyInterpreterFrame *child, const _PyFbCallee *callee)
{
    CALL_STAT_INC(frames_pushed);
    PyFunctionObject *func = child->f_funcobj;
    assert(callee->exec == ((PyCodeObject *)func->func_code)->_co_exec);
    assert(callee->nslots == _PyFrame_NumSlotsForCodeObject(callee->exec->code));
    _PyFrame_InitPushHead(child, func, callee->exec);
}

static inline void
_PyRop_RetireFailedArgs(_PyInterpreterFrame *frame, PyValue *fn,
                        const _PyIRWord *head)
{
    assert(fn == &_PyFrame_Slots(frame)[IR_B(head[0])]);
    (void)fn;
    _PyEval_rop_call_retire_operands(frame, head);
}

static inline PyValue
retire_thread_frame(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValue result, int extent)
{
    assert(frame->owner == FRAME_OWNED_BY_THREAD);
    assert(_PyDataStack_Address(frame->slots + _PyFrame_NumSlots(frame)) == tstate->datastack_top);
    assert(frame->frame_obj == NULL || frame->frame_obj->f_frame == frame);
#ifndef NDEBUG
    _PyStackChunk *chunk = tstate->datastack_chunk;
    PyObject **top = tstate->datastack_top;
    PyObject **limit = tstate->datastack_limit;
#endif
    _PyFrame_ClearExceptCode(frame, extent);
    _PyFrame_ReleaseThreadCode(frame);
#ifndef NDEBUG
    assert(tstate->datastack_chunk == chunk);
    assert(tstate->datastack_top == top);
    assert(tstate->datastack_limit == limit);
#endif
    _PyThreadState_PopFrame(tstate, frame);
    return result;
}

static inline Py_ALWAYS_INLINE void
_PyRop_RetireFrame(PyThreadState *tstate, _PyInterpreterFrame *dying)
{
    if (dying->owner != FRAME_OWNED_BY_THREAD) {
        (void)_PyEval_frame_clear_and_pop(tstate, dying, PyValue_NULL);
        return;
    }
    _PyThreadState_UpdateLastProfiledFrame(tstate, dying, tstate->current_frame);
    (void)retire_thread_frame(tstate, dying, PyValue_NULL, _PyFrame_NumSlots(dying));
}

static inline bool
_PyRop_FrameUnobserved(PyThreadState *tstate, _PyInterpreterFrame *dying)
{
    return !dying->cold && tstate->last_profiled_frame != dying;
}

static inline Py_ALWAYS_INLINE void
_PyRop_CloseSlot(PyValue *p)
{
    PyValue v = *p;
    if (PyValue_IsNull(v)) {
        return;
    }
    *p = PyValue_NULL;
    PyValue_XCLOSE(v);
}

static inline Py_ALWAYS_INLINE void
_PyRop_RetireFixed(PyThreadState *tstate, _PyInterpreterFrame *dying,
                   uint16_t nlocals, uint16_t nconst)
{
    assert(dying->owner == FRAME_OWNED_BY_THREAD);
    assert(tstate->current_frame != dying);
    assert(_PyDataStack_Address(dying->slots + _PyFrame_NumSlots(dying)) == tstate->datastack_top);
    assert(_PyRop_FrameUnobserved(tstate, dying));
    assert(dying->f_locals == NULL);
    // Not cold: the code is borrowed
    assert(!dying->owns_code);
    PyValue *locals = dying->slots;
    PyValue *consts = locals + nlocals;
    PyValue *discard = consts + nconst;
    assert(nlocals == _PyFrame_Exec(dying)->const_first);
    assert(nconst == _PyFrame_Exec(dying)->nconst);
    assert(discard + 1 == locals + _PyFrame_Exec(dying)->nfixed);
    // The zeroing writes the discard slot for an odd count: close it first
    _PyRop_CloseSlot(discard);
#ifndef NDEBUG
    if (nconst) {
        _PyFrame_ZeroConstSlots(consts, nconst);
    }
#endif
    for (PyValue *p = locals; p < consts; p++) {
        _PyRop_CloseSlot(p);
    }
    Py_DECREF((PyObject *)dying->f_funcobj);
    _PyThreadState_PopFrame(tstate, dying);
}

/* Whether a call of the function creates an object (a generator, coroutine or
 * async generator) instead of running its code in a frame. */
static inline int
code_creates_generator(PyCodeObject *code)
{
    return (code->co_flags &
            (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) != 0;
}

static inline Py_ALWAYS_INLINE int
call_skipped_operands(const PyValue *slots, const _PyIRWord *head,
                      _PyIRWord word)
{
    return (word & IR_F_NO_SELF) == 0 &&
        PyValue_IsNull(slots[_PyIR_CallOperand(head, 0)]);
}

static inline Py_ALWAYS_INLINE PyValueBorrow
call_expand_method(PyValueBorrow callable, int flags, PyValue *receiver)
{
    *receiver = PyValue_NULL;
    if ((flags & CALL_SELF_PRESENT) ||
        PyValue_TYPE(callable) != &PyMethod_Type) {
        return callable;
    }
    PyMethodObject *method = (PyMethodObject *)PyValue_AsKnownObjectBorrow(callable);
    *receiver = method->im_self;
    return PyValue_Borrow(PyValue_FromObjectBorrow(method->im_func));
}

/* Whether callable is a plain Python function that a call may push a frame
 * for: PEP 523 is not hooked and it runs through _PyFunction_Vectorcall. */
static inline Py_ALWAYS_INLINE int
call_is_python_function(PyThreadState *tstate, PyValueBorrow callable)
{
    if (!PyValue_IsObject(callable) || IS_PEP523_HOOKED(tstate)) {
        return 0;
    }
    PyObject *object = PyValue_AsKnownObjectBorrow(callable);
    return Py_TYPE(object) == &PyFunction_Type &&
        ((PyFunctionObject *)object)->vectorcall == _PyFunction_Vectorcall;
}

static inline bool
_PyRop_PythonTarget(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValueBorrow fn, const _PyIRWord *head)
{
    PyValue receiver;
    PyValueBorrow callable = call_expand_method(fn, rop_call_self_state(frame, head),
                                                &receiver);
    if (!call_is_python_function(tstate, callable)) {
        return false;
    }
    PyFunctionObject *func = (PyFunctionObject *)PyValue_AsKnownObjectBorrow(callable);
    return !code_creates_generator((PyCodeObject *)func->func_code);
}

/* Probe a Call.PolyExact site's 4-entry poly table for an exact Python
 * function (case 0) or bound exact Python method (case 1), returning 2 on
 * miss.  Also verifies self presence, no weakrefs (for bound methods), and
 * frame stack space so the caller can push the frame directly in-place. */
static inline int
_PyRop_PolyProbe(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 PyValueBorrow fn, const _PyIRWord *head,
                 const _PyFbCall *fb, _PyFbCallee **out)
{
    if (!PyValue_IsObject(fn) || fb->h.poly == 0) {
        return 2;
    }
    PyObject *obj = PyValue_AsKnownObjectBorrow(fn);
    _PyFbPoly *poly = _PyFb_PolyOf(_PyIR_FbBlock(frame->ir_words), &fb->h);
    if (Py_IS_TYPE(obj, &PyFunction_Type)) {
        uint32_t ver = ((PyFunctionObject *)obj)->func_version;
        if (ver == 0) {
            return 2;
        }
        int self_slot = (head[0] & IR_F_NO_SELF) == 0;
        int self_present = self_slot && !PyValue_IsNull(
            _PyFrame_Slots(frame)[_PyIR_CallOperand(head, 0)]);
        for (int i = 0; i < FB_POLY_SIZE; i++) {
            uint16_t h = FT_ATOMIC_LOAD_UINT16_RELAXED(poly->handler[i]);
            if (h == 0) {
                break;
            }
            if (h == ROP_HANDLER_Call_Exact && poly->type_version[i] == ver) {
                _PyFbCallee *ce = &poly->payload[i].callee;
                if (self_present != (int)ce->self_present ||
                    !_PyThreadState_HasFrameSpace(tstate, ce->nslots))
                {
                    return 2;
                }
                *out = ce;
                return 0;
            }
        }
        return 2;
    }
    if (Py_IS_TYPE(obj, &PyMethod_Type)) {
        if (rop_call_self_state(frame, head)) {
            return 2;
        }
        PyMethodObject *method = (PyMethodObject *)obj;
        if (method->im_weakreflist != NULL ||
            !Py_IS_TYPE(method->im_func, &PyFunction_Type))
        {
            return 2;
        }
        uint32_t ver = ((PyFunctionObject *)method->im_func)->func_version;
        if (ver == 0) {
            return 2;
        }
        for (int i = 0; i < FB_POLY_SIZE; i++) {
            uint16_t h = FT_ATOMIC_LOAD_UINT16_RELAXED(poly->handler[i]);
            if (h == 0) {
                break;
            }
            if (h == ROP_HANDLER_Call_BoundExact && poly->type_version[i] == ver) {
                _PyFbCallee *ce = &poly->payload[i].callee;
                if (!_PyThreadState_HasFrameSpace(tstate, ce->nslots)) {
                    return 2;
                }
                *out = ce;
                return 1;
            }
        }
        return 2;
    }
    return 2;
}

/* Move or count the first count (at most four) operands of fields, the twelve
 * bit slot fields of an operand word, and locals, its local bits, into dest:
 * a local is counted, a temporary moves out of its home. */
static inline Py_ALWAYS_INLINE void
call_take_fields(PyValue *slots, uint64_t fields, unsigned int locals,
                 int count, PyValue *dest)
{
#define CALL_TAKE(K) \
    if (count > (K)) { \
        PyValue *home = &slots[(fields >> (12 * (K))) & IR_FIELD_MAX]; \
        PyValue value = *home; \
        if (locals & (1u << (K))) { \
            value = PyValue_DUP(value); \
        } \
        else { \
            *home = PyValue_NULL; \
        } \
        dest[K] = value; \
    }
    CALL_TAKE(0)
    CALL_TAKE(1)
    CALL_TAKE(2)
    CALL_TAKE(3)
#undef CALL_TAKE
}

Py_NO_INLINE PyAPI_FUNC(void)
_PyEval_call_take_loop(PyValue *slots, const _PyIRWord *head, int first, int count,
                       PyValue *dest);

static inline Py_ALWAYS_INLINE void
call_take_operands(PyValue *slots, const _PyIRWord *head, int first, int count,
                   PyValue *dest)
{
    if (!Py_UNLIKELY(first + count > IR_OPERANDS_PER_WORD)) {
        _PyIRWord ops = head[1];
        call_take_fields(slots, ops >> (16 + 12 * first),
                         (unsigned int)(ops >> (9 + first)), count, dest);
        return;
    }
    _PyEval_call_take_loop(slots, head, first, count, dest);
}

static inline Py_ALWAYS_INLINE void
_PyRop_TakeRange(_PyInterpreterFrame *frame, const _PyIRWord *head, int first, int count,
                 PyValue *dest)
{
    call_take_operands(_PyFrame_Slots(frame), head, first, count, dest);
}

static inline Py_ALWAYS_INLINE _PyInterpreterFrame *
_PyRop_PushPolyExact(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     PyValue func, const _PyIRWord *head,
                     const _PyFbCallee *ce)
{
    _PyInterpreterFrame *c = _PyThreadState_PushFrameUnchecked(tstate, (int)ce->nslots);
    c->previous = frame;
    c->depth = frame->depth + 1;
    c->f_funcobj = (PyFunctionObject *)_PyValue_ObjectOwnerSteal(func);
    c->f_locals = NULL;
    c->frame_obj = NULL;
    _PyRop_TakeRange(frame, head, (int)ce->first, (int)ce->operands, &c->slots[0]);
    _PyRop_PushHead(c, ce);
    return c;
}

static inline Py_ALWAYS_INLINE _PyInterpreterFrame *
_PyRop_PushPolyBoundExact(PyThreadState *tstate, _PyInterpreterFrame *frame,
                          PyValue fn, const _PyIRWord *head,
                          const _PyFbCallee *ce)
{
    PyMethodObject *m = (PyMethodObject *)PyValue_AsKnownObjectBorrow(PyValue_Borrow(fn));
    PyValue func = PyValue_DUP(PyValue_FromObjectBorrow(m->im_func));
    PyValue receiver = PyValue_DUP(PyValue_Borrow(m->im_self));
    _PyInterpreterFrame *c = _PyThreadState_PushFrameUnchecked(tstate, (int)ce->nslots);
    c->previous = frame;
    c->depth = frame->depth + 1;
    c->f_funcobj = (PyFunctionObject *)PyValue_AsKnownObjectSteal(func);
    c->f_locals = NULL;
    c->frame_obj = NULL;
    c->slots[0] = receiver;
    _PyValue_CheckHome(c->slots[0]);
    PyValue_CLOSE(fn);
    _PyRop_TakeRange(frame, head, (int)ce->first, (int)ce->operands, &c->slots[1]);
    _PyRop_PushHead(c, ce);
    return c;
}

static inline Py_ALWAYS_INLINE bool
_PyRop_PlanFits(PyThreadState *tstate, _PyInterpreterFrame *frame,
                PyValueBorrow fn, const _PyIRWord *head, const _PyFbCall *fb)
{
#ifdef Py_GIL_DISABLED
    return false;
#else
    const _PyBindPlan *plan = &fb->plan;
    int bits = plan->flags;
    if (!(bits & _Py_CALL_BIND_VALID)) {
        return false;
    }
    _PyIRWord word = head[0];
    PyFunctionObject *func =
        (PyFunctionObject *)PyValue_AsKnownObjectBorrow(fn);
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    if (call_skipped_operands(_PyFrame_Slots(frame), head, word) !=
        !!(bits & _Py_CALL_BIND_SKIP)) {
        return false;
    }
    /* A generator's frame lives in its object, not in the arena */
    if (!(bits & _Py_CALL_BIND_GENERATOR) &&
        !_PyThreadState_HasStackSpace(tstate, code->co_framesize)) {
        return false;
    }
    int argcount = code->co_argcount;
    int need = plan->need;
    PyObject *defaults = func->func_defaults;
    Py_ssize_t ndefaults = defaults == NULL ? 0 : PyTuple_GET_SIZE(defaults);
    if ((size_t)(ndefaults - need) > (size_t)(argcount - need)) {
        return false;
    }
    unsigned int kwonly_mask = (bits & _Py_CALL_BIND_GENERAL)
        ? plan->kwonly_mask : 0;
    if (!kwonly_mask) {
        return true;
    }
    PyObject *kwdefs = func->func_kwdefaults;
    if (kwdefs == NULL || !PyDict_CheckExact(kwdefs) ||
        !DK_IS_UNICODE(((PyDictObject *)kwdefs)->ma_keys)) {
        return false;
    }
    for (unsigned int rest = kwonly_mask; rest; rest &= rest - 1) {
        PyObject *name = _PyTuple_GET_OBJECT(code->co_localsplusnames,
                                             argcount + __builtin_ctz(rest));
        PyValue value;
        if (PyUnstable_Unicode_GET_CACHED_HASH(name) == -1 ||
            !_PyDict_GetUnicodeValue((PyDictObject *)kwdefs, name, &value)) {
            return false;
        }
    }
    return true;
#endif
}

static inline Py_ALWAYS_INLINE bool
_PyRop_NotPythonCallable(PyValueBorrow fn)
{
    if (!_PyRop_IsObject(fn)) {
        return true;
    }
    PyObject *callable = PyValue_AsKnownObjectBorrow(fn);
    return !PyFunction_Check(callable) && Py_TYPE(callable) != &PyMethod_Type;
}

static inline Py_ALWAYS_INLINE bool
_PyRop_PyCallableEx(PyValueBorrow fn)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyObject *func = PyValue_AsKnownObjectBorrow(fn);
    return PyFunction_Check(func) &&
        ((PyFunctionObject *)func)->vectorcall == _PyFunction_Vectorcall;
}

static inline Py_ALWAYS_INLINE bool
_PyRop_NotPyCallableEx(PyValueBorrow fn)
{
    return !_PyRop_PyCallableEx(fn);
}

static inline void
_PyRop_RetireFailedHeldEx(_PyInterpreterFrame *frame, PyValue *fn, PyValue fo,
                          PyValue ko, const _PyIRWord *head)
{
    PyValue_XCLOSE(ko);
    PyValue_XCLOSE(fo);
    _PyRop_RetireFailedArgs(frame, fn, head);
}

static inline void
_PyRop_RetireFailedHeld(_PyInterpreterFrame *frame, PyValue *fn, PyValue fo,
                        const _PyIRWord *head)
{
    PyValue_XCLOSE(fo);
    _PyRop_RetireFailedArgs(frame, fn, head);
}

/* External call-protocol leaf prototypes (defined in Python/ceval_call.c) */
Py_NO_INLINE PyAPI_FUNC(_PyInterpreterFrame *)
_PyRop_PushInit(PyThreadState *tstate, _PyInterpreterFrame *frame,
                PyValueBorrow cls, const _PyIRWord *head);
Py_NO_INLINE PyAPI_FUNC(_PyInterpreterFrame *)
_PyRop_PushPython(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  PyValue *fn, const _PyIRWord *head);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_CallNative(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  PyValueBorrow fn, const _PyIRWord *head);
Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_CallEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 _PyInstr *site, PyValueBorrow fn, const _PyIRWord *head);
PyAPI_FUNC(PyValue)
_PyRop_StarTuple(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 PyValueBorrow fn, const _PyIRWord *head);
PyAPI_FUNC(_PyInterpreterFrame *)
_PyRop_PushPythonEx(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValue *fn, PyValue fo, PyValue ko, PyValue tup,
                    const _PyIRWord *head, const _PyFbCall *fb);
PyAPI_FUNC(PyValue)
_PyRop_CallNativeEx(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValue fo, PyValue ko, PyValue tup, const _PyIRWord *head);
PyAPI_FUNC(PyValue)
_PyRop_CallEventEx(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyInstr *site, PyValue fo, PyValue tup, const _PyIRWord *head);
PyAPI_FUNC(PyValue)
_PyRop_CallNativeObservedEx(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            _PyInstr *site, PyValue fo, PyValue ko, PyValue tup,
                            const _PyIRWord *head);
PyAPI_FUNC(bool)
_PyRop_PythonTargetHeld(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        PyValue fo, const _PyIRWord *head);
PyAPI_FUNC(_PyInterpreterFrame *)
_PyRop_PushPythonHeld(PyThreadState *tstate, _PyInterpreterFrame *frame,
                      PyValue *fn, PyValue fo, const _PyIRWord *head);
PyAPI_FUNC(PyValue)
_PyRop_CallNativeObservedHeld(PyThreadState *tstate, _PyInterpreterFrame *frame,
                              _PyInstr *site, PyValue fo, const _PyIRWord *head);
PyAPI_FUNC(PyValue)
_PyRop_HoldKwargs(_PyInterpreterFrame *frame, const _PyIRWord *head);
Py_NO_INLINE PyAPI_FUNC(_PyInterpreterFrame *)
_PyRop_PushPlan(PyThreadState *tstate, _PyInterpreterFrame *frame,
                PyValue *fn, const _PyIRWord *head, const _PyFbCall *fb);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_PlanGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     PyValue *fn, const _PyIRWord *head, const _PyFbCall *fb);
PyAPI_FUNC(bool) _PyRop_KwargsPending(_PyInterpreterFrame *frame);
PyAPI_FUNC(PyValue) _PyRop_NewKwargs(_PyInterpreterFrame *frame);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_NewIterGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        PyValueBorrow iterable);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_NewGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValue *fn, const _PyIRWord *head);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_CallBuiltinO(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValueBorrow fn, const _PyIRWord *head);

/* ---- Shared ROP leaf declarations & inline helpers by .rop family ---- */

/* lib/arith.rop */
static inline Py_ssize_t
_PyRop_FoldFromEnd(Py_ssize_t index, Py_ssize_t size)
{
    return index < 0 ? index + size : index;
}

/* lib/call.rop */
Py_NO_INLINE _Py_COLD_FUNCTION PyAPI_FUNC(int)
_PyRop_HandlePoll(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  _PyInstr *real);

PyAPI_FUNC(void)
_PyRop_RestoreException(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        _PyInstr *at, PyValueBorrow home);

Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_BranchEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyInstr *site, bool taken);

static inline int
_PyRop_Poll(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site)
{
    _Py_CHECK_EMSCRIPTEN_SIGNALS_PERIODICALLY();
    QSBR_QUIESCENT_STATE(tstate);
    if (_Py_EvalBreakerHasEvents(tstate)) {
        return _PyRop_HandlePoll(tstate, frame, site);
    }
    return 0;
}

PyAPI_FUNC(int) _PyRop_ListAppend(PyValueBorrow list, PyValue item);

/* lib/val.rop */
static inline bool
_PyRop_IntOutsideInline(int64_t v)
{
    return !_PyValue_IntFitsInline(v);
}

static inline Py_ssize_t
_PyRop_IntIndex(PyValueBorrow k)
{
    return PyValue_InlineInt64(k);
}

/* attrs.rop */
Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_SetAttr(PyValueBorrow owner, PyObject *name, PyValueBorrow value);
Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_DelAttr(PyValueBorrow owner, PyObject *name);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_SuperLookup(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                   PyValueBorrow global_super, PyValueBorrow cls,
                   PyValueBorrow self, PyObject *name);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_SuperLookupObserved(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                           PyValueBorrow global_super, PyValueBorrow cls,
                           PyValueBorrow self, PyObject *name);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_SuperLookupExplicit(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                           PyValueBorrow global_super, PyValueBorrow cls,
                           PyValueBorrow self, PyObject *name);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_SuperLookupExplicitObserved(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                                   PyValueBorrow global_super, PyValueBorrow cls,
                                   PyValueBorrow self, PyObject *name);

static inline bool
_PyRop_SuperBuiltinReady(PyValueBorrow sup, PyValueBorrow cls)
{
    return _PyRop_IsObject(sup) && _PyRop_IsObject(cls)
        && PyValue_AsKnownObjectBorrow(sup) == (PyObject *)&PySuper_Type
        && PyType_Check(PyValue_AsKnownObjectBorrow(cls));
}

static inline int
_PyRop_ClassifySuper(PyValueBorrow sup, PyValueBorrow cls, _PyInstr *site,
                     const _PyFbUnary *fb)
{
    (void)site;
    (void)fb;
    return _PyRop_SuperBuiltinReady(sup, cls) ? 0 : 1;
}

Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_SuperLookupBuiltin(PyValueBorrow global_super, PyValueBorrow cls,
                          PyValueBorrow self, PyObject *name);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_SuperLookupBuiltinMethod(PyValueBorrow global_super, PyValueBorrow cls,
                                PyValueBorrow self, PyObject *name,
                                PyValue *self_out);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_LookupSpecial(PyValueBorrow obj, uint32_t which, PyValue *self);

static inline bool
_PyRop_ValuesSlotReady(PyObject *o, _PyAttrRecipe r)
{
    if (!PyValue_IsNull(*_PyObject_ValueSlot(o, r.offset))) {
        return true;
    }
    return !_PyAttr_ShapeTransitionMissing(o, r);
}

static inline void
_PyRop_MaybeAppendValuesSlot(PyValueBorrow owner, _PyAttrRecipe r, PyValue old)
{
    if (PyValue_IsNull(old)) {
        _PyAttr_AppendValuesSlot(owner, r);
    }
}

static inline bool
_PyRop_StoreHintedLocked(PyValueBorrow owner, PyObject *name,
                         _PyAttrRecipe r, PyValueBorrow x, PyValue *old)
{
    PyObject *o = PyValue_AsKnownObjectBorrow(owner);
    PyDictObject *dict = _PyObject_GetManagedDict(o);
    if (dict == NULL || !LOCK_OBJECT(dict)) {
        return false;
    }
    if (!_PyAttr_InstanceVersion(o, r) || !_PyAttr_HintStoreReady(o, name, r)) {
        UNLOCK_OBJECT(dict);
        return false;
    }
    *old = _PyAttr_StoreHinted(owner, r, x);
    UNLOCK_OBJECT(dict);
    return true;
}

PyAPI_FUNC(PyValue)
_PyRop_SuperMethod(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                   PyValueBorrow global_super, PyValueBorrow cls, PyValueBorrow self_in,
                   PyObject *attr_name, PyValue *self);
PyAPI_FUNC(PyValue)
_PyRop_SuperMethodObserved(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                           PyValueBorrow global_super, PyValueBorrow cls, PyValueBorrow self_in,
                           PyObject *attr_name, PyValue *self);
PyAPI_FUNC(PyValue)
_PyRop_SuperMethodExplicit(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                           PyValueBorrow global_super, PyValueBorrow cls, PyValueBorrow self_in,
                           PyObject *attr_name, PyValue *self);
PyAPI_FUNC(PyValue)
_PyRop_SuperMethodExplicitObserved(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                                   PyValueBorrow global_super, PyValueBorrow cls, PyValueBorrow self_in,
                                   PyObject *attr_name, PyValue *self);

/* calls.rop */
static inline int
_PyRop_EndPoll(PyThreadState *tstate, _PyInterpreterFrame *frame,
               _PyInstr *next)
{
    _Py_CHECK_EMSCRIPTEN_SIGNALS_PERIODICALLY();
    QSBR_QUIESCENT_STATE(tstate);
    if (Py_UNLIKELY(_Py_EvalBreakerHasEvents(tstate))) {
        return _PyRop_HandlePoll(tstate, frame, next);
    }
    return 0;
}

Py_NO_INLINE PyAPI_FUNC(void) _PyRop_InitResultError(PyValue value);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_ReturnEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyInstr *site, PyValue value);

static inline bool
_PyRop_GeneratorFrame(_PyInterpreterFrame *frame)
{
    return frame->owner == FRAME_OWNED_BY_GENERATOR;
}

static inline void
_PyRop_LeaveActivation(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    assert(frame->owner == FRAME_OWNED_BY_INTERPRETER);
    assert(_PyFrame_IsIncomplete(frame));
    assert(!_PyErr_Occurred(tstate));
    tstate->current_frame = frame->previous;
}

static inline bool
_PyRop_RecursionClear(PyThreadState *tstate)
{
    return !_Py_ReachedRecursionLimit(tstate);
}

static inline bool
_PyRop_CalleeIsType(PyValueBorrow fn)
{
    return _PyValue_NamesObject(fn, (PyObject *)&PyType_Type);
}

static inline bool
_PyRop_CalleeIsStr(PyValueBorrow fn)
{
    return _PyValue_NamesObject(fn, (PyObject *)&PyUnicode_Type);
}

static inline bool
_PyRop_CalleeIsTuple(PyValueBorrow fn)
{
    return _PyValue_NamesObject(fn, (PyObject *)&PyTuple_Type);
}

static inline bool
_PyRop_BuiltinClass(PyValueBorrow fn)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyObject *callable = PyValue_AsKnownObjectBorrow(fn);
    return PyType_Check(callable) &&
        ((PyTypeObject *)callable)->tp_vectorcall != NULL;
}

static inline bool
_PyRop_BuiltinOCallable(_PyInterpreterFrame *frame, PyValueBorrow fn,
                        const _PyIRWord *head)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyObject *callable = PyValue_AsKnownObjectBorrow(fn);
    return PyCFunction_CheckExact(callable) &&
        (PyCFunction_GET_FLAGS(callable) & _Py_METH_CALL_FLAGS) == METH_O &&
        rop_call_argcount(frame, head) == 1;
}

static inline bool
_PyRop_BuiltinFastCallable(_PyInterpreterFrame *frame, PyValueBorrow fn,
                           const _PyIRWord *head)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyObject *callable = PyValue_AsKnownObjectBorrow(fn);
    if (!PyCFunction_CheckExact(callable)) {
        return false;
    }
    int flags = PyCFunction_GET_FLAGS(callable) & _Py_METH_CALL_FLAGS;
    if (flags != METH_FASTCALL && (flags & ~(METH_NOARGS | METH_O)) != METH_VALUE) {
        return false;
    }
    int n = (int)IR_C(head[0]) - rop_call_first(frame, head);
    return !((flags & (METH_O | METH_NOARGS)) && n != ((flags & METH_O) ? 1 : 0));
}

static inline bool
_PyRop_BuiltinFastKeywordsCallable(PyValueBorrow fn)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyObject *callable = PyValue_AsKnownObjectBorrow(fn);
    if (!PyCFunction_CheckExact(callable)) {
        return false;
    }
    int flags = PyCFunction_GET_FLAGS(callable) & _Py_METH_CALL_FLAGS;
    return flags == (METH_FASTCALL | METH_KEYWORDS) ||
           flags == (METH_VALUE | METH_KEYWORDS);
}

static inline bool
rop_descriptor_receiver(_PyInterpreterFrame *frame, const _PyIRWord *head,
                        PyMethodDescrObject *method)
{
    return PyValue_TYPE(rop_call_arg(frame, head, 0)) == method->d_common.d_type;
}

static inline bool
_PyRop_DescriptorOCallable(_PyInterpreterFrame *frame, PyValueBorrow fn,
                           const _PyIRWord *head)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyMethodDescrObject *method =
        (PyMethodDescrObject *)PyValue_AsKnownObjectBorrow(fn);
    return Py_IS_TYPE(method, &PyMethodDescr_Type) &&
        (method->d_method->ml_flags & _Py_METH_CALL_FLAGS) == METH_O &&
        rop_call_argcount(frame, head) == 2 &&
        rop_descriptor_receiver(frame, head, method);
}

static inline bool
_PyRop_DescriptorNoargsCallable(_PyInterpreterFrame *frame, PyValueBorrow fn,
                                const _PyIRWord *head)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyMethodDescrObject *method =
        (PyMethodDescrObject *)PyValue_AsKnownObjectBorrow(fn);
    return Py_IS_TYPE(method, &PyMethodDescr_Type) &&
        (method->d_method->ml_flags & _Py_METH_CALL_FLAGS) == METH_NOARGS &&
        rop_call_argcount(frame, head) == 1 &&
        rop_descriptor_receiver(frame, head, method);
}

static inline bool
_PyRop_DescriptorFastCallable(_PyInterpreterFrame *frame, PyValueBorrow fn,
                              const _PyIRWord *head)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyMethodDescrObject *method =
        (PyMethodDescrObject *)PyValue_AsKnownObjectBorrow(fn);
    if (!Py_IS_TYPE(method, &PyMethodDescr_Type)) {
        return false;
    }
    int flags = method->d_method->ml_flags & _Py_METH_CALL_FLAGS;
    if (flags != METH_FASTCALL && (flags & ~(METH_NOARGS | METH_O)) != METH_VALUE) {
        return false;
    }
    int n = (int)IR_C(head[0]) - rop_call_first(frame, head);
    if (n == 0 ||
        ((flags & (METH_O | METH_NOARGS)) && n != ((flags & METH_O) ? 2 : 1))) {
        return false;
    }
    return rop_descriptor_receiver(frame, head, method);
}

static inline bool
_PyRop_DescriptorFastKeywordsCallable(_PyInterpreterFrame *frame,
                                      PyValueBorrow fn, const _PyIRWord *head)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyMethodDescrObject *method =
        (PyMethodDescrObject *)PyValue_AsKnownObjectBorrow(fn);
    if (!Py_IS_TYPE(method, &PyMethodDescr_Type)) {
        return false;
    }
    int flags = method->d_method->ml_flags & _Py_METH_CALL_FLAGS;
    if (flags != (METH_FASTCALL | METH_KEYWORDS) &&
        flags != (METH_VALUE | METH_KEYWORDS)) {
        return false;
    }
    return (int)IR_C(head[0]) - rop_call_first(frame, head) != 0 &&
        rop_descriptor_receiver(frame, head, method);
}

static inline Py_ALWAYS_INLINE PyValue
_PyRop_CallType1(PyValueBorrow arg)
{
    return PyValue_DUP(_PyValue_PointerBorrow((PyObject *)PyValue_TYPE(arg)));
}

static inline Py_ALWAYS_INLINE PyValue
_PyRop_CallStr1(PyValueBorrow arg)
{
    PyObject *result = _PyValue_Str(arg);
    return result == NULL ? PyValue_NULL : PyValue_FromObjectSteal(result);
}

static inline Py_ALWAYS_INLINE PyValue
_PyRop_CallTuple1(PyValueBorrow arg)
{
    PyObject *result = _PyValue_SequenceTuple(arg);
    return result == NULL ? PyValue_NULL : PyValue_FromObjectSteal(result);
}

static inline PyValue
_PyRop_CallBuiltinValues(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         PyValueBorrow fn, const _PyIRWord *head)
{
    return call_builtin_values(tstate, frame, head, head[0], fn,
                               rop_call_first(frame, head));
}

static inline PyValue
_PyRop_CallClassValues(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       PyValueBorrow fn, const _PyIRWord *head)
{
    return call_class_values(tstate, frame, head, head[0], fn,
                             rop_call_first(frame, head));
}

static inline PyValue
_PyRop_CallDescriptorValues(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            PyValueBorrow fn, const _PyIRWord *head)
{
    return call_descriptor_values(tstate, frame, head, head[0], fn,
                                  rop_call_first(frame, head));
}

static inline PyValue
_PyRop_CallDescriptorO(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       PyValueBorrow fn, const _PyIRWord *head)
{
    PyMethodDescrObject *method =
        (PyMethodDescrObject *)PyValue_AsKnownObjectBorrow(fn);
    return _PyEval_CallMethodDescriptorO(
        tstate, method->d_method->ml_meth, rop_call_arg(frame, head, 0),
        rop_call_arg(frame, head, 1));
}

static inline PyValue
_PyRop_CallDescriptorNoargs(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            PyValueBorrow fn, const _PyIRWord *head)
{
    PyMethodDescrObject *method =
        (PyMethodDescrObject *)PyValue_AsKnownObjectBorrow(fn);
    return _PyEval_CallMethodDescriptorNoArgs(
        tstate, method->d_method->ml_meth, rop_call_arg(frame, head, 0));
}

/* cells.rop */
void _PyRop_UnboundCell(_PyInterpreterFrame *frame, uint16_t slot);
PyAPI_FUNC(PyValue) _PyRop_MakeCell(PyValue binding);
_PyStatusValue _PyRop_LoadFromDictCell(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                       PyValueBorrow mapping, uint16_t slot);

static inline Py_ALWAYS_INLINE bool
_PyRop_CellGet(PyValueBorrow c, PyValue *out)
{
    *out = _PyCell_GetValue((PyCellObject *)PyValue_AsKnownObjectBorrow(c));
    return !PyValue_IsNull(*out);
}

static inline Py_ALWAYS_INLINE PyValue
_PyRop_CellSwap(PyValueBorrow c, PyValue v)
{
    return _PyCell_SwapValue((PyCellObject *)PyValue_AsKnownObjectBorrow(c), v);
}

static inline Py_ALWAYS_INLINE PyValue
_PyRop_CellEmpty(PyValueBorrow c)
{
    return _PyCell_SwapValue((PyCellObject *)PyValue_AsKnownObjectBorrow(c),
                             PyValue_NULL);
}

/* cleanup.rop */
PyAPI_FUNC(bool) _PyRop_IsStopIteration(PyValueBorrow exc);
PyAPI_FUNC(PyValue) _PyRop_StopIterationValue(PyValueBorrow exc);
PyAPI_FUNC(bool) _PyRop_IsStopAsyncIteration(PyValueBorrow exc);
Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_EndAsyncForEvent(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site);
PyAPI_FUNC(PyValue) _PyRop_WithExitCall(PyValueBorrow fn, PyValueBorrow self, PyValueBorrow exc);
PyAPI_FUNC(PyValue) _PyRop_WithExitBound(PyValueBorrow fn, PyValueBorrow exc);

/* displays.rop */
PyAPI_FUNC(int) _PyRop_SetAdd(PyValueBorrow set, PyValue item);
PyAPI_FUNC(int) _PyRop_DictPut(PyValueBorrow dict, PyValue key, PyValue value);
PyAPI_FUNC(int) _PyRop_ListExtend(PyValueBorrow list, PyValueBorrow it);
PyAPI_FUNC(int) _PyRop_SetUnion(PyValueBorrow set, PyValueBorrow it);
PyAPI_FUNC(int) _PyRop_DictOverlay(PyValueBorrow dict, PyValueBorrow update);
PyAPI_FUNC(int) _PyRop_MergeKeywords(PyValueBorrow fn, PyValueBorrow dict, PyValueBorrow update);

/* exceptions.rop */
PyAPI_FUNC(int) _PyRop_RaiseArgs(PyThreadState *tstate, PyValue *vals, Py_ssize_t n);
PyAPI_FUNC(void) _PyRop_ReraisePending(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *at);
PyAPI_FUNC(void) _PyRop_SetOrigin(_PyInterpreterFrame *frame, PyValueBorrow home);
PyAPI_FUNC(void) _PyRop_RetireFailedOperand(_PyInterpreterFrame *frame, PyValue *home);
PyAPI_FUNC(PyValue) _PyRop_SwapHandled(PyThreadState *tstate, PyValueBorrow home);
PyAPI_FUNC(void) _PyRop_RestoreHandled(PyThreadState *tstate, PyValue x);
PyAPI_FUNC(int) _PyRop_CheckExceptType(PyThreadState *tstate, PyValueBorrow home);
PyAPI_FUNC(bool) _PyRop_ExceptionMatches(PyValueBorrow exc, PyValueBorrow pattern);
PyAPI_FUNC(int) _PyRop_CheckExceptStarType(PyThreadState *tstate, PyValueBorrow home);
PyAPI_FUNC(PyValue) _PyRop_GroupMatch(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                      PyValue exc, PyValue pattern, PyValue *rest);

/* functions.rop */
PyAPI_FUNC(PyValue) _PyRop_FunctionMake(_PyInterpreterFrame *frame, PyValue code,
                                        PyValue *vals, Py_ssize_t n, uint8_t present);
PyAPI_FUNC(PyValue) _PyRop_IntrinsicUnary(PyThreadState *tstate, uint32_t id, PyValue x);
PyAPI_FUNC(PyValue) _PyRop_IntrinsicImportStar(PyThreadState *tstate, PyValue x);
PyAPI_FUNC(PyValue) _PyRop_IntrinsicStopIteration(PyThreadState *tstate, PyValue x);
PyAPI_FUNC(PyValue) _PyRop_IntrinsicBinary(PyThreadState *tstate, uint32_t id, PyValue x, PyValue y);
PyAPI_FUNC(PyValue) _PyRop_IntrinsicAttr(PyThreadState *tstate, uint32_t id, PyValue x, PyValue y);

/* getattr.rop */
PyAPI_FUNC(bool) _PyAttr_PolyInstanceReady(_PyInstr *site, const _PyFbAttr *fb);

static inline bool
_PyAttr_PolyInstance(_PyInterpreterFrame *frame, const _PyFbAttr *fb,
                     PyObject *o, _PyAttrRecipe *out)
{
    uint32_t version = FT_ATOMIC_LOAD_UINT_RELAXED(Py_TYPE(o)->tp_version_tag);
    if (version == 0 || fb->h.poly == 0) {
        return false;
    }
    const _PyFbPoly *poly = _PyFb_PolyOf(_PyIR_FbBlock(frame->ir_words), &fb->h);
    for (int i = 0; i < FB_POLY_SIZE && poly->handler[i] != 0; i++) {
        if (poly->type_version[i] == version &&
            (poly->handler[i] == ROP_HANDLER_GetAttr_Shape ||
             poly->handler[i] == ROP_HANDLER_GetAttr_Instance))
        {
            out->type_version = version;
            out->aux = 0;
            out->offset = poly->index[i];
            out->read_kind = 0;
            out->values_layout = true;
            return true;
        }
    }
    return false;
}

static inline bool
_PyAttr_FrameReady(PyThreadState *tstate, _PyAttrRecipe r)
{
    PyFunctionObject *func = (PyFunctionObject *)PyValue_AsKnownObjectBorrow(
        _PyValueGuarded_LoadObject(r.class_value));
    return func->func_version == r.aux &&
        _PyThreadState_HasStackSpace(
            tstate, ((PyCodeObject *)func->func_code)->co_framesize);
}

static inline _PyInterpreterFrame *
_PyAttr_PushFunction(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     PyValue owner, PyObject *func, PyObject *name)
{
    _PyInterpreterFrame *pushed = _PyFrame_PushUnchecked(
        tstate, PyValue_DUP(PyValue_FromObjectBorrow(func)), frame);
    pushed->slots[0] = owner;
    if (name != NULL) {
        pushed->slots[1] = PyValue_DUP(PyValue_FromObjectBorrow(name));
    }
    return pushed;
}

static inline _PyInterpreterFrame *
_PyAttr_PushProperty(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     PyValue owner, _PyAttrRecipe r)
{
    return _PyAttr_PushFunction(
        tstate, frame, owner,
        PyValue_AsKnownObjectBorrow(_PyValueGuarded_LoadObject(r.class_value)),
        NULL);
}

static inline _PyInterpreterFrame *
_PyAttr_PushGetattribute(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         PyValue owner, PyObject *name, _PyAttrRecipe r)
{
    return _PyAttr_PushFunction(
        tstate, frame, owner,
        PyValue_AsKnownObjectBorrow(_PyValueGuarded_LoadObject(r.class_value)),
        name);
}

static inline bool
_PyAttr_FrameClaimable(PyThreadState *tstate, PyValueBorrow owner, PyObject *name)
{
    if (!_PyRop_IsObject(owner) || IS_PEP523_HOOKED(tstate) ||
        !_PyRop_RecursionBudget(tstate, tstate->current_frame))
    {
        return false;
    }
    PyObject *owner_o = PyValue_AsKnownObjectBorrow(owner);
    bool getattribute;
    if (!_PyAttr_FrameTargetPossible(owner_o, name)) {
        assert(_PyAttr_FrameTarget(owner_o, name, &getattribute) == NULL);
        return false;
    }
    PyObject *func = _PyAttr_FrameTarget(owner_o, name, &getattribute);
    return func != NULL && _PyThreadState_HasStackSpace(
        tstate, ((PyCodeObject *)((PyFunctionObject *)func)->func_code)->co_framesize);
}

static inline _PyInterpreterFrame *
_PyAttr_PushFrame(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  PyValue owner, PyObject *name)
{
    bool getattribute;
    PyObject *func = _PyAttr_FrameTarget(PyValue_AsKnownObjectBorrow(owner), name,
                                         &getattribute);
    assert(func != NULL);
    return _PyAttr_PushFunction(tstate, frame, owner, func,
                                getattribute ? name : NULL);
}

/* items.rop */
static inline PyValue
_PyRop_Subscript(PyValueBorrow container, PyValueBorrow key)
{
    return _PyEval_value_subscript(container, key);
}

static inline int
_PyRop_SetItem(PyValueBorrow container, PyValueBorrow key, PyValueBorrow value)
{
    return _PyValue_SetItem(container, key, value);
}

static inline int
_PyRop_DelItem(PyValueBorrow container, PyValueBorrow key)
{
    return _PyValue_DelItem(container, key);
}

static inline PyValue
_PyRop_BinarySlice(PyValueBorrow container, PyValueBorrow start, PyValueBorrow stop)
{
    return (_PyEval_BinarySlice)(container, start, stop);
}

static inline int
_PyRop_StoreSlice(PyValueBorrow container, PyValueBorrow start, PyValueBorrow stop,
                  PyValueBorrow value)
{
    return (_PyEval_StoreSlice)(value, container, start, stop);
}

static inline bool
_PyRop_CompactAsciiStr(PyValueBorrow v)
{
    if (!_PyRop_IsObject(v)) {
        return false;
    }
    PyObject *o = PyValue_AsKnownObjectBorrow(v);
    return PyUnicode_CheckExact(o) && PyUnicode_IS_COMPACT_ASCII(o);
}

static inline bool
_PyRop_StrInBounds(PyValueBorrow v, PyValueBorrow k)
{
    Py_ssize_t index = PyValue_InlineInt64(k);
    return 0 <= index && index < PyUnicode_GET_LENGTH(PyValue_AsKnownObjectBorrow(v));
}

static inline PyValueBorrow
_PyRop_AsciiChar(PyValueBorrow v, PyValueBorrow k)
{
    PyObject *str = PyValue_AsKnownObjectBorrow(v);
    uint8_t c = PyUnicode_1BYTE_DATA(str)[PyValue_InlineInt64(k)];
    assert(c < 128);
    return PyValue_FromObjectBorrow((PyObject *)&_Py_SINGLETON(strings).ascii[c]);
}

static inline PyValueBorrow
_PyRop_UnicodeAsciiChar(PyValueBorrow v, PyValueBorrow k)
{
    PyObject *str = PyValue_AsKnownObjectBorrow(v);
    Py_UCS4 c = PyUnicode_READ_CHAR(str, PyValue_InlineInt64(k));
    if (Py_ARRAY_LENGTH(_Py_SINGLETON(strings).ascii) <= c) {
        return PyValue_Borrow(PyValue_NULL);
    }
    return PyValue_FromObjectBorrow((PyObject *)&_Py_SINGLETON(strings).ascii[c]);
}

static inline bool
_PyRop_DictSubscriptSlot(PyValueBorrow v)
{
    if (!_PyRop_IsObject(v)) {
        return false;
    }
    PyTypeObject *tp = Py_TYPE(PyValue_AsKnownObjectBorrow(v));
    return tp->tp_as_mapping != NULL
        && tp->tp_as_mapping->mp_subscript == _PyDict_Subscript;
}

static inline bool
_PyRop_DictAssignSlot(PyValueBorrow v)
{
    if (!_PyRop_IsObject(v)) {
        return false;
    }
    PyTypeObject *tp = Py_TYPE(PyValue_AsKnownObjectBorrow(v));
    return tp->tp_as_mapping != NULL
        && tp->tp_as_mapping->mp_ass_subscript == _PyDict_StoreSubscript;
}

static inline bool
_PyRop_DictFirstProbe(PyValueBorrow v, PyValueBorrow k, PyValueBorrow *out)
{
    PyValueBorrow hit = _PyDict_TryGetFastBorrow(v, k);
    if (PyValue_IsNull(hit)) {
        return false;
    }
    *out = hit;
    return true;
}

static inline PyValue
_PyRop_ListSlice(PyValueBorrow v, PyValueBorrow s)
{
    PyObject *res = _PyList_SliceSubscript(PyValue_AsKnownObjectBorrow(v),
                                           PyValue_AsKnownObjectBorrow(s));
    return res == NULL ? PyValue_NULL : PyValue_FromNonNumberSteal(res);
}

static inline int
_PyRop_DictStore(PyValueBorrow v, PyValueBorrow k, PyValueBorrow x)
{
    return _PyDict_SetValue((PyDictObject *)PyValue_AsKnownObjectBorrow(v), k, x);
}

PyAPI_FUNC(PyValue) _PyRop_SliceFromParts(PyValue *parts, Py_ssize_t n);

static inline PyFunctionObject *
_PyRop_CachedGetItem(PyValueBorrow owner)
{
    if (!PyValue_IsObject(owner)) {
        return NULL;
    }
    PyTypeObject *tp = Py_TYPE(PyValue_AsKnownObjectBorrow(owner));
    if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
        return NULL;
    }
    PyHeapTypeObject *ht = (PyHeapTypeObject *)tp;
    PyFunctionObject *getitem = (PyFunctionObject *)
        FT_ATOMIC_LOAD_PTR_ACQUIRE(ht->_spec_cache.getitem);
    if (getitem == NULL ||
        getitem->func_version !=
            FT_ATOMIC_LOAD_UINT32_RELAXED(ht->_spec_cache.getitem_version))
    {
        return NULL;
    }
    return getitem;
}

static inline _PyInterpreterFrame *
_PyRop_PushGetItem(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   PyValue container, PyValue sub)
{
    PyFunctionObject *getitem = _PyRop_CachedGetItem(PyValue_Borrow(container));
    assert(getitem != NULL);
    _PyInterpreterFrame *pushed = _PyFrame_PushUnchecked(
        tstate, PyValue_DUP(PyValue_FromObjectBorrow((PyObject *)getitem)), frame);
    pushed->slots[0] = container;
    pushed->slots[1] = sub;
    return pushed;
}

static inline _PyInterpreterFrame *
_PyRop_PushBinary(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  const _PyFbBinary *fb, PyValueBorrow lhs, PyValueBorrow rhs)
{
    PyObject *func = (PyObject *)fb->method;
    assert(func != NULL);
    _PyInterpreterFrame *pushed = _PyFrame_PushUnchecked(
        tstate, PyValue_DUP(PyValue_FromObjectBorrow(func)), frame);
    pushed->slots[0] = PyValue_DUP(lhs);
    pushed->slots[1] = PyValue_DUP(rhs);
    return pushed;
}

/* iteration.rop & suspend.rop */
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_OpenIter(_PyInterpreterFrame *frame, PyValueBorrow source, uint32_t mode);
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_ForIterStep(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   PyValueBorrow iter, PyValueBorrow cursor, PyValue *next);

static inline bool
_PyRop_IterByIndex(PyValueBorrow v)
{
    return _PyType_IteratesByIndex(PyValue_TYPE(v));
}

static inline bool
_PyRop_IterSelf(PyValueBorrow v)
{
    return PyValue_TYPE(v)->tp_iter == PyObject_SelfIter;
}

static inline bool
_PyRop_ExactRangeIter(PyValueBorrow v)
{
    if (!_PyRop_IsObject(v)
        || Py_TYPE(PyValue_AsKnownObjectBorrow(v)) != &PyRangeIter_Type) {
        return false;
    }
#ifdef Py_GIL_DISABLED
    return _PyObject_IsUniquelyReferenced(PyValue_AsKnownObjectBorrow(v));
#else
    return true;
#endif
}

static inline bool
_PyRop_PairIdle(const PyObject *pair)
{
    return _PyObject_IsUniquelyReferenced((PyObject *)pair);
}

static inline bool
_PyRop_CursorIsIndex(PyValueBorrow c)
{
    return PyValue_IsTaggedIndex(c);
}

static inline bool
_PyRop_CursorIsVacant(PyValueBorrow c)
{
    return PyValue_IsNull(c);
}

static inline bool
_PyRop_HasIternextValue(PyValueBorrow v)
{
    return _PyRop_IsObject(v)
        && _PyType_VALUE_SLOT(Py_TYPE(PyValue_AsKnownObjectBorrow(v)), iternext) != NULL;
}

Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_IndexedStep(PyValueBorrow iter, PyValueBorrow cursor, PyValue *next);
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_SlotStep(PyThreadState *tstate, _PyInterpreterFrame *frame,
                PyValueBorrow iter);
Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_StopIterationEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                          _PyInstr *site, PyValueBorrow receiver,
                          PyValue value);

static inline bool
_PyRop_ClaimableUnhooked(PyValueBorrow receiver, PyValueBorrow sent)
{
    if (!_PyRop_IsObject(receiver)) {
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
    return gen_may_claim(gen);
}

static inline _PyInterpreterFrame *
_PyRop_LinkFrame(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 PyGenObject *gen)
{
    _PyInterpreterFrame *resumed = &gen->gi_iframe;
    resumed->previous = frame;
    resumed->depth = frame->depth + 1;
    gen->gi_exc_state.previous_item = tstate->exc_info;
    tstate->exc_info = &gen->gi_exc_state;
    return resumed;
}

static inline _PyInterpreterFrame *
_PyRop_LinkGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     PyGenObject *gen, PyValue sent)
{
    _PyInterpreterFrame *resumed = _PyRop_LinkFrame(tstate, frame, gen);
    _PyFrame_SetReturnValue(resumed, sent);
    return resumed;
}

static inline bool
_PyRop_ChainThreadPlain(void)
{
#if defined(Py_GIL_DISABLED)
    return false;
#elif defined(WITH_DTRACE)
    return !PyDTrace_FUNCTION_ENTRY_ENABLED() && !PyDTrace_FUNCTION_RETURN_ENABLED();
#else
    return true;
#endif
}

static inline Py_ALWAYS_INLINE _PyInstr *
_PyRop_ChainSend(PyThreadState *tstate, _PyInterpreterFrame *level,
                 PyValueBorrow sent)
{
    _PyInstr *resume = level->instr_ptr;
    if (!_PyRop_ChainResumes(IR_HANDLER(resume[-1])) ||
        level->depth >= tstate->py_recursion_limit) {
        return NULL;
    }
#ifdef Py_DEBUG
    if (level->lltrace) {
        return NULL;
    }
#endif
    _PyInstr *send = resume - 2;
    assert(send >= level->ir_words);
    _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(*send);
    if (!_PyRop_ChainSends(IR_HANDLER(word))) {
        return NULL;
    }
    assert(IR_HANDLER(resume[1]) == ROP_HANDLER_Jump_Direct);
    assert(IR_B(word) + 2 == level->return_slot);
    if (!_PyRop_ClaimableUnhooked(PyValue_Borrow(level->slots[IR_B(word)]), sent) ||
        !_PyRop_StartSkips(tstate, level, resume)) {
        return NULL;
    }
    return send;
}

static inline Py_ALWAYS_INLINE _PyInterpreterFrame *
_PyRop_EnterChain(PyThreadState *tstate, _PyInterpreterFrame *child,
                  PyValueBorrow sent)
{
    if (!_PyRop_ChainThreadPlain()) {
        return child;
    }
    assert(!IS_PEP523_HOOKED(tstate));
    _PyInstr *send;
    while ((send = _PyRop_ChainSend(tstate, child, sent)) != NULL) {
        assert(PyValue_IsNull(child->slots[child->return_slot]));
        child->instr_ptr = send;
        child->return_pc = send + 1;
        PyGenObject *gen = (PyGenObject *)PyValue_AsKnownObjectBorrow(
            child->slots[IR_B(*send)]);
        int claimed = gen_claim(tstate, gen);
        assert(claimed);
        (void)claimed;
        child = _PyRop_LinkFrame(tstate, child, gen);
    }
    return child;
}

static inline _PyInterpreterFrame *
_PyRop_EnterGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                      PyValueBorrow receiver, PyValue sent)
{
    PyGenObject *gen = (PyGenObject *)PyValue_AsKnownObjectBorrow(receiver);
    if (!gen_claim(tstate, gen)) {
        PyObject *error = PyErr_GetRaisedException();
        PyValue_XCLOSE(sent);
        PyErr_SetRaisedException(error);
        return NULL;
    }
    _PyInterpreterFrame *child = _PyRop_EnterChain(
        tstate, _PyRop_LinkFrame(tstate, frame, gen), PyValue_Borrow(sent));
    _PyFrame_SetReturnValue(child, sent);
    return child;
}

Py_NO_INLINE PyAPI_FUNC(bool)
_PyRop_ClaimGenerator(PyThreadState *tstate, PyValueBorrow receiver,
                      PyValueBorrow sent);
Py_NO_INLINE PyAPI_FUNC(_PyInterpreterFrame *)
_PyRop_EnterClaimed(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValueBorrow receiver, PyValue sent);

static inline bool
_PyRop_ExactGeneratorIter(PyValueBorrow receiver)
{
    return _PyRop_IsObject(receiver) &&
        !_PyInterpreterState_CallsHooked(_PyInterpreterState_GET()) &&
        Py_TYPE(PyValue_AsKnownObjectBorrow(receiver)) == &PyGen_Type;
}

static inline bool
_PyRop_ClaimForGenerator(PyThreadState *tstate, PyValueBorrow receiver)
{
    if (IS_PEP523_HOOKED(tstate) || !_PyRop_IsObject(receiver)) {
        return false;
    }
    PyObject *object = PyValue_AsKnownObjectBorrow(receiver);
    return Py_TYPE(object) == &PyGen_Type &&
        gen_try_set_executing((PyGenObject *)object);
}

static inline _PyInterpreterFrame *
_PyRop_EnterForClaimed(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       PyValueBorrow receiver)
{
    PyGenObject *gen = (PyGenObject *)PyValue_AsKnownObjectBorrow(receiver);
    return _PyRop_LinkGenerator(tstate, frame, gen, PyValue_None);
}

static inline _PyInterpreterFrame *
_PyRop_EnterForGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         PyValueBorrow receiver)
{
    PyGenObject *gen = (PyGenObject *)PyValue_AsKnownObjectBorrow(receiver);
    if (!gen_claim(tstate, gen)) {
        return NULL;
    }
    _PyInterpreterFrame *child = _PyRop_EnterChain(
        tstate, _PyRop_LinkFrame(tstate, frame, gen), PyValue_Borrow(PyValue_None));
    _PyFrame_SetReturnValue(child, PyValue_None);
    return child;
}

static inline void
_PyRop_CloseCompletedReceiver(PyValue receiver)
{
    if (PyValue_RefcountOnObject(PyValue_Borrow(receiver)) &&
        _PyGen_TryCloseClearedNoReentry(PyValue_AsKnownObjectBorrow(receiver))) {
        return;
    }
    PyValue_XCLOSE(receiver);
}

/* namespaces.rop */
PyAPI_FUNC(PyValue) _PyRop_LoadName(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                    uint16_t index);
PyAPI_FUNC(void) _PyRop_NoLocals(PyThreadState *tstate);
PyAPI_FUNC(PyValue) _PyRop_LoadBuildClass(PyThreadState *tstate, _PyInterpreterFrame *frame);
PyAPI_FUNC(_PyStatusValue) _PyRop_LoadFromDict(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                               PyValueBorrow mapping, uint16_t index);
PyAPI_FUNC(PyValue) _PyRop_LoadGlobalOrBuiltin(_PyInterpreterFrame *frame, uint16_t index);
PyAPI_FUNC(int) _PyRop_StoreName(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                 uint16_t index, PyValue v);
PyAPI_FUNC(int) _PyRop_DeleteName(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                  uint16_t index);
PyAPI_FUNC(int) _PyRop_StoreGlobal(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                   uint16_t index, PyValue v);
PyAPI_FUNC(int) _PyRop_DeleteGlobal(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                    uint16_t index);
PyAPI_FUNC(int) _PyRop_SetupAnnotations(PyThreadState *tstate, _PyInterpreterFrame *frame);
PyValue _PyRop_ImportName(PyThreadState *tstate, _PyInterpreterFrame *frame,
                          PyObject *name, PyValue level, PyValue fromlist,
                          uint32_t kind);
PyAPI_FUNC(PyValue) _PyRop_ImportFrom(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                      PyValue module, uint16_t index);

/* numeric.rop */
PyAPI_FUNC(PyValue) _PyRop_UnaryOp(uint32_t op, PyValue x);
PyAPI_FUNC(PyValue) _PyRop_AppendText(PyValue left, PyValueBorrow right);

/* patterns.rop */
PyAPI_FUNC(PyValue) _PyRop_ValueLength(PyValueBorrow v);
PyAPI_FUNC(bool) _PyRop_TypeHasFlag(uint32_t kind, PyValueBorrow v);
PyAPI_FUNC(PyValue) _PyRop_MatchClass(uint16_t count, PyValueBorrow subject, PyValueBorrow type,
                                      PyValueBorrow names);
PyAPI_FUNC(PyValue) _PyRop_MatchKeys(PyValueBorrow subject, PyValueBorrow keys);

/* resume.rop */
static inline bool
_PyRop_InstrumentationCurrent(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    return _Py_EvalBreaker(tstate) == FRAME_CODE_INSTRUMENTATION_VERSION();
}

static inline bool
_PyRop_ResumePolls(uint32_t kind)
{
    return kind < RESUME_AFTER_YIELD_FROM;
}

static inline bool
_PyRop_ObservingCurrent(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    return (_Py_EvalBreaker(tstate) | _PyCode_OBSERVED_MARK) ==
           FRAME_CODE_INSTRUMENTATION_VERSION();
}

Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_InstrumentIfStale(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site);
Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_ObserveIfStale(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site);
Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_ResumeEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyInstr *site, uint32_t kind);

/* suspend.rop */
Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_YieldEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  _PyInstr *site, PyValueBorrow value);
PyAPI_FUNC(PyValue) _PyRop_GetAwaitable(PyValue x, uint32_t origin);
PyAPI_FUNC(PyValue) _PyRop_GetANext(PyValueBorrow aiter);

static inline bool
_PyRop_GeneratorReceiver(PyValueBorrow receiver)
{
    if (!_PyRop_IsObject(receiver) ||
        _PyInterpreterState_CallsHooked(_PyInterpreterState_GET()))
    {
        return false;
    }
    PyTypeObject *type = Py_TYPE(PyValue_AsKnownObjectBorrow(receiver));
    return type == &PyGen_Type || type == &PyCoro_Type;
}

Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_SendVirtual(PyValueBorrow receiver, PyValueBorrow cursor, PyValue *next);
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_SendStep(PyThreadState *tstate, _PyInterpreterFrame *frame,
                PyValueBorrow receiver, PyValueBorrow cursor,
                PyValueBorrow sent, PyValue *next);
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_SendStopEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     _PyInstr *site, PyValueBorrow receiver, PyValue value);
Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_SendExitEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     _PyInstr *site);

/* text.rop */
PyAPI_FUNC(PyValue) _PyRop_ConvertValue(uint32_t kind, PyValueBorrow v);
PyAPI_FUNC(PyValue) _PyRop_FormatPlain(PyValueBorrow v);
PyAPI_FUNC(PyValue) _PyRop_FormatValue(PyValueBorrow v, PyValueBorrow spec);

/* truth.rop */
Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_JumpEvent(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site);

static inline bool
_PyRop_GoesBack(_PyInstr *site, _PyInstr *target)
{
    return target <= site;
}

/* values.rop */
PyAPI_FUNC(void) _PyRop_UnboundLocal(_PyInterpreterFrame *frame, uint16_t slot);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_ROP_LEAVES_H */
