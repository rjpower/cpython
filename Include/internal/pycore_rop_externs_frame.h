/*
 * Frame, eval-breaker, cell, exception, generator, and counter ROP leaf
 * declarations and inline primitives backing Python/register_ops/{cells,
 * cleanup,exceptions,functions,resume,suspend}.rop.
 *
 * Frame observation, recursion guards, eval-breaker gates, and locking
 * primitives preserve interpreter state across evaluator and JIT boundaries.
 * Out-of-line frame leaf definitions live in Python/rop_externs_frame.c.
 */

#ifndef Py_INTERNAL_ROP_EXTERNS_FRAME_H
#define Py_INTERNAL_ROP_EXTERNS_FRAME_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_backoff.h"         // backoff_counter_triggers()
#include "pycore_cell.h"            // _PyCell_GetValue()
#include "pycore_ceval.h"           // _Py_HandlePending()
#include "pycore_code.h"            // _PyCodeExec
#include "pycore_emscripten_signal.h" // _Py_CHECK_EMSCRIPTEN_SIGNALS_PERIODICALLY()
#include "pycore_feedback.h"        // _PyFbHeader
#include "pycore_finalizer_queue.h" // _PyValue_XCloseDraining(), _PyObject_DecRefDraining()
#include "pycore_frame.h"           // _PyInterpreterFrame
#include "pycore_genobject.h"       // PyGenObject, _PyGen_CLAIM_BOUND
#include "pycore_instruments.h"     // _PyInstrumentation_MISSING
#include "pycore_interpframe.h"     // _PyFrame_Slots(), _PyFrame_ClearExceptCode()
#include "pycore_ir.h"              // _PyIRWord, _PyInstr
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_object.h"          // _PyObject_IsUniquelyReferenced()
#include "pycore_pyatomic_ft_wrappers.h" // FT_ATOMIC_*
#include "pycore_pyerrors.h"        // _PyErr_Occurred()
#include "pycore_pystate.h"         // _PyThreadStateImpl
#include "pycore_qsbr.h"            // _Py_qsbr_quiescent_state()
#include "pycore_rop_metadata.h"    // ROP_HANDLER_*
#include "pycore_rop_rows.h"        // _PyRop_IsObject(), _PyStatusValue
#include "pycore_value.h"           // PyValue, PyValueBorrow

#include <stdbool.h>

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


/* No-op in the interpreter; the method JIT lowers frame.MarkDeparture directly */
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
PYJIT_EXTERN(bool)
_PyFb_TickQuiet(_PyFbHeader *fb);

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
PYJIT_EXTERN(bool)
_PyRop_StartEntry(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  _PyInstr *resume);
static inline Py_ALWAYS_INLINE bool
_PyRop_StartEntry_inline(PyThreadState *tstate, _PyInterpreterFrame *frame,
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
#define _PyRop_StartEntry(...) _PyRop_StartEntry_inline(__VA_ARGS__)

/* The start's slow path: the frame's depth passed the thread's soft limit
 * (Thread.depth_soft). */
PYJIT_EXTERN(int)
_PyRop_StartSlow(PyThreadState *tstate, _PyInterpreterFrame *frame);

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


/* Core evaluator helper prototypes for frame/exception/intrinsic/suspend leaves */
int (_PyEval_CheckExceptTypeValidValue)(PyThreadState *tstate, PyValueBorrow right);
int (_PyEval_CheckExceptStarTypeValidValue)(PyThreadState *tstate, PyValueBorrow right);
Py_NO_INLINE PyValue (_PyEval_CallIntrinsic2)(PyThreadState *tstate, int oparg,
                                              PyValueBorrow value2, PyValueBorrow value1);
PyObject *(_PyEval_GetAwaitable)(PyValueBorrow iterable_value, int oparg);

PyAPI_FUNC(PyValue)
_PyEval_frame_clear_and_pop(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            PyValue result);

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

PYJIT_EXTERN(void)
_PyRop_RetireFrame(PyThreadState *tstate, _PyInterpreterFrame *dying);
static inline Py_ALWAYS_INLINE void
_PyRop_RetireFrame_inline(PyThreadState *tstate, _PyInterpreterFrame *dying)
{
    if (dying->owner != FRAME_OWNED_BY_THREAD) {
        (void)_PyEval_frame_clear_and_pop(tstate, dying, PyValue_NULL);
        return;
    }
    _PyThreadState_UpdateLastProfiledFrame(tstate, dying, tstate->current_frame);
    (void)retire_thread_frame(tstate, dying, PyValue_NULL, _PyFrame_NumSlots(dying));
}
#define _PyRop_RetireFrame(...) _PyRop_RetireFrame_inline(__VA_ARGS__)

PYJIT_EXTERN(bool)
_PyRop_FrameUnobserved(PyThreadState *tstate, _PyInterpreterFrame *dying);
static inline Py_ALWAYS_INLINE bool
_PyRop_FrameUnobserved_inline(PyThreadState *tstate, _PyInterpreterFrame *dying)
{
    return !_PyFrame_IsCold(dying) && tstate->last_profiled_frame != dying;
}
#define _PyRop_FrameUnobserved(...) _PyRop_FrameUnobserved_inline(__VA_ARGS__)

/* Out-of-line cold dealloc + finalizer drain for a value whose refcount just
 * hit zero under _PyValue_DropNoDealloc().  Keeps hot slot-retirement loops
 * (Return.Empty, inline SpendArgs, inline Unpack.Tuple) compact. */
Py_NO_INLINE _Py_COLD_FUNCTION PyAPI_FUNC(void)
_PyRop_CloseZeroDraining(PyValue v);

static inline Py_ALWAYS_INLINE void
_PyRop_CloseDisplaced(PyValue old, bool *drained)
{
#ifdef Py_GIL_DISABLED
    PyValue_XCLOSE(old);
    PyThreadState *tstate = _PyThreadState_GET();
    if (Py_UNLIKELY(_PyFinalizerQueue_Pending(tstate))) {
        _PyFinalizerQueue_Drain(tstate);
        *drained = true;
    }
#else
    if (Py_UNLIKELY(_PyValue_DropNoDealloc(old))) {
        _PyRop_CloseZeroDraining(old);
        *drained = true;
    }
#endif
}

static inline Py_ALWAYS_INLINE void
_PyRop_ClearRetiringSlotForAssert(PyValue *p)
{
#ifndef NDEBUG
    *p = PyValue_NULL;
#else
    (void)p;
#endif
}

static inline Py_ALWAYS_INLINE void
_PyRop_CloseRetiringValue(PyValue *p, PyValue v)
{
    if (!PyValue_IsNull(v)) {
        _PyRop_ClearRetiringSlotForAssert(p);
#ifdef Py_GIL_DISABLED
        _PyValue_XCloseDraining(v);
#else
        if (Py_UNLIKELY(_PyValue_DropNoDealloc(v))) {
            _PyRop_CloseZeroDraining(v);
        }
#endif
    }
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

PYJIT_EXTERN(void)
_PyRop_RetireFixed(PyThreadState *tstate, _PyInterpreterFrame *dying,
                   uint16_t nlocals, uint16_t nconst);
static inline Py_ALWAYS_INLINE void
_PyRop_RetireFixed_inline(PyThreadState *tstate, _PyInterpreterFrame *dying,
                          uint16_t nlocals, uint16_t nconst)
{
    assert(dying->owner == FRAME_OWNED_BY_THREAD);
    assert(tstate->current_frame != dying);
    assert(_PyDataStack_Address(dying->slots + _PyFrame_NumSlots(dying)) == tstate->datastack_top);
    assert(!_PyFrame_IsCold(dying));
    /* An external remote sampling profiler may asynchronously update
     * tstate->last_profiled_frame to dying via process_vm_writev after the
     * caller checked _PyRop_FrameUnobserved(); advance it safely rather than
     * tripping a TOCTOU assertion. */
    if (Py_UNLIKELY(tstate->last_profiled_frame == dying)) {
        _PyThreadState_UpdateLastProfiledFrame(tstate, dying, dying->previous);
    }
    assert(_PyFrame_GetLocalsObj(dying) == NULL);
    // Not cold: the code is borrowed
    assert(!_PyFrame_OwnsCode(dying));
    const _PyCodeExec *exec = _PyFrame_Exec(dying);
    (void)exec;
    PyValue *locals = dying->slots;
    PyValue *consts = locals + nlocals;
    PyValue *discard = consts + nconst;
    assert(nlocals <= exec->const_first);
    assert((uint32_t)nlocals + (uint32_t)nconst ==
           (uint32_t)exec->const_first + (uint32_t)exec->nconst);
    assert(discard + 1 == locals + exec->nfixed);
    // The zeroing writes the discard slot for an odd count: close it first
    _PyRop_CloseRetiringValue(discard, *discard);
#ifndef NDEBUG
    for (uint16_t s = nlocals; s < exec->const_first; s++) {
        assert(PyValue_IsNull(locals[s]));
    }
    if (exec->nconst) {
        _PyFrame_ZeroConstSlots(locals + exec->const_first, exec->nconst);
    }
#endif
#if defined(__clang__)
#  pragma clang loop unroll(disable)
#endif
    for (PyValue *p = consts; p-- > locals; ) {
        _PyRop_CloseRetiringValue(p, *p);
    }
    if (_PyFrame_HasBorrowedFunc(dying)) {
        dying->flags &= (uint8_t)~_PyFRAME_F_BORROWED_FUNC;
    }
    else {
#ifdef Py_GIL_DISABLED
        _PyObject_DecRefDraining((PyObject *)dying->f_funcobj);
#else
        PyValue func_v = PyValue_FromNonNumberSteal((PyObject *)dying->f_funcobj);
        if (Py_UNLIKELY(_PyValue_DropNoDealloc(func_v))) {
            _PyRop_CloseZeroDraining(func_v);
        }
#endif
    }
    _PyThreadState_PopFrame(tstate, dying);
}
#define _PyRop_RetireFixed(...) _PyRop_RetireFixed_inline(__VA_ARGS__)

/* cells.rop */
void _PyRop_UnboundCell(_PyInterpreterFrame *frame, uint16_t slot);
PyAPI_FUNC(PyValue) _PyRop_MakeCell(PyValue binding);
_PyStatusValue _PyRop_LoadFromDictCell(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                       PyValueBorrow mapping, uint16_t slot);

PYJIT_EXTERN(bool)
_PyRop_CellGet(PyValueBorrow c, PyValue *out);
static inline Py_ALWAYS_INLINE bool
_PyRop_CellGet_inline(PyValueBorrow c, PyValue *out)
{
    *out = _PyCell_GetValue((PyCellObject *)PyValue_AsKnownObjectBorrow(c));
    return !PyValue_IsNull(*out);
}
#define _PyRop_CellGet(...) _PyRop_CellGet_inline(__VA_ARGS__)

PYJIT_EXTERN(PyValue)
_PyRop_CellSwap(PyValueBorrow c, PyValue v);
static inline Py_ALWAYS_INLINE PyValue
_PyRop_CellSwap_inline(PyValueBorrow c, PyValue v)
{
    return _PyCell_SwapValue((PyCellObject *)PyValue_AsKnownObjectBorrow(c), v);
}
#define _PyRop_CellSwap(...) _PyRop_CellSwap_inline(__VA_ARGS__)

PYJIT_EXTERN(PyValue)
_PyRop_CellEmpty(PyValueBorrow c);
static inline Py_ALWAYS_INLINE PyValue
_PyRop_CellEmpty_inline(PyValueBorrow c)
{
    return _PyCell_SwapValue((PyCellObject *)PyValue_AsKnownObjectBorrow(c),
                             PyValue_NULL);
}
#define _PyRop_CellEmpty(...) _PyRop_CellEmpty_inline(__VA_ARGS__)

/* cleanup.rop */
PyAPI_FUNC(bool) _PyRop_IsStopIteration(PyValueBorrow exc);
PyAPI_FUNC(PyValue) _PyRop_StopIterationValue(PyValueBorrow exc);
PyAPI_FUNC(bool) _PyRop_IsStopAsyncIteration(PyValueBorrow exc);
Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_EndAsyncForEvent(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site);
PyAPI_FUNC(PyValue) _PyRop_WithExitCall(PyValueBorrow fn, PyValueBorrow self, PyValueBorrow exc);
PyAPI_FUNC(PyValue) _PyRop_WithExitBound(PyValueBorrow fn, PyValueBorrow exc);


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
/* Private Intrinsic.Unary selectors used by wide-unpack lowering in
 * Python/regcfg/{rules,translate}.c to stage an arbitrary iterable (passed as
 * a 2-tuple (source, spec)) into a mutable exact list in reverse target order
 * and transfer each slot out (clearing it to None) as targets materialize. */
#define _PyROP_INTRINSIC_UNPACK_STAGE 20
#define _PyROP_INTRINSIC_UNPACK_TAKE  21

PyAPI_FUNC(PyValue) _PyRop_IntrinsicBinary(PyThreadState *tstate, uint32_t id, PyValue x, PyValue y);
PyAPI_FUNC(PyValue) _PyRop_IntrinsicAttr(PyThreadState *tstate, uint32_t id, PyValue x, PyValue y);


/* namespaces.rop */
PyAPI_FUNC(PyValue) _PyRop_LoadName(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                    uint32_t index);
PyAPI_FUNC(PyValue) _PyRop_LoadLocals(PyThreadState *tstate, _PyInterpreterFrame *frame);
PyAPI_FUNC(PyValue) _PyRop_LoadBuildClass(PyThreadState *tstate, _PyInterpreterFrame *frame);
PyAPI_FUNC(_PyStatusValue) _PyRop_LoadFromDict(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                               PyValueBorrow mapping, uint32_t index);
PyAPI_FUNC(PyValue) _PyRop_LoadGlobalOrBuiltin(_PyInterpreterFrame *frame, uint32_t index);
PyAPI_FUNC(int) _PyRop_StoreName(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                 uint32_t index, PyValue v);
PyAPI_FUNC(int) _PyRop_DeleteName(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                  uint32_t index);
PyAPI_FUNC(int) _PyRop_StoreGlobal(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                   uint32_t index, PyValue v);
PyAPI_FUNC(int) _PyRop_DeleteGlobal(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                    uint32_t index);
PyAPI_FUNC(int) _PyRop_SetupAnnotations(PyThreadState *tstate, _PyInterpreterFrame *frame);
PyValue _PyRop_ImportName(PyThreadState *tstate, _PyInterpreterFrame *frame,
                          uint32_t name_idx, PyValueBorrow level,
                          PyValueBorrow fromlist, uint32_t kind);
PyAPI_FUNC(PyValue) _PyRop_ImportFrom(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                      PyValue module, uint32_t index);

/* resume.rop */
PYJIT_EXTERN(bool)
_PyRop_InstrumentationCurrent(PyThreadState *tstate, _PyInterpreterFrame *frame);
static inline Py_ALWAYS_INLINE bool
_PyRop_InstrumentationCurrent_inline(PyThreadState *tstate,
                                     _PyInterpreterFrame *frame)
{
    return _Py_EvalBreaker(tstate) == FRAME_CODE_INSTRUMENTATION_VERSION();
}
#define _PyRop_InstrumentationCurrent(...) _PyRop_InstrumentationCurrent_inline(__VA_ARGS__)

PYJIT_EXTERN(bool)
_PyRop_ResumePolls(uint32_t kind);
static inline Py_ALWAYS_INLINE bool
_PyRop_ResumePolls_inline(uint32_t kind)
{
    return kind < RESUME_AFTER_YIELD_FROM;
}
#define _PyRop_ResumePolls(...) _PyRop_ResumePolls_inline(__VA_ARGS__)

PYJIT_EXTERN(bool)
_PyRop_ObservingCurrent(PyThreadState *tstate, _PyInterpreterFrame *frame);
static inline Py_ALWAYS_INLINE bool
_PyRop_ObservingCurrent_inline(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    return (_Py_EvalBreaker(tstate) | _PyCode_OBSERVED_MARK) ==
           FRAME_CODE_INSTRUMENTATION_VERSION();
}
#define _PyRop_ObservingCurrent(...) _PyRop_ObservingCurrent_inline(__VA_ARGS__)

Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_InstrumentIfStale(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site);
Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_ObserveIfStale(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site);
Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_ResumeEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyInstr *site, uint32_t kind);


/* suspend.rop (and shared generator-entry frame helpers) */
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
    _PyCode_MaybeMarkResumeQuickenedAt(tstate, resumed->ir_words, resumed->instr_ptr);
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
    if (_PyFrame_HasLLTrace(level)) {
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
    _PyCode_MaybeMarkResumeQuickenedAt(tstate, child->ir_words, child->instr_ptr);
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

PYJIT_EXTERN(_PyInterpreterFrame *)
_PyRop_EnterGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                      PyValueBorrow receiver, PyValue sent);
PYJIT_EXTERN(_PyInterpreterFrame *)
_PyRop_EnterAsyncGen(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     PyValueBorrow receiver, PyValue sent);

static inline bool
rop_async_gen_try_claim_running(PyAsyncGenObject *agen)
{
#ifdef Py_GIL_DISABLED
    int8_t expected = 0;
    return _Py_atomic_compare_exchange_int8(&agen->ag_running_async,
                                            &expected, 1);
#else
    if (agen->ag_running_async) {
        return false;
    }
    agen->ag_running_async = 1;
    return true;
#endif
}

static inline _PyInterpreterFrame *
rop_enter_async_gen_impl(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         PyValueBorrow receiver, PyValue sent, bool use_chain)
{
    PyAsyncGenASend *o = _PyAsyncGenASend_CAST(PyValue_AsKnownObjectBorrow(receiver));
    PyAsyncGenObject *gen = o->ags_gen;
    assert(PyAsyncGen_CheckExact((PyObject *)gen));

    bool was_init = false;
    int8_t state = FT_ATOMIC_LOAD_INT8_RELAXED(o->ags_state);
#ifdef Py_GIL_DISABLED
    do {
        if (Py_UNLIKELY(state == AWAITABLE_STATE_CLOSED)) {
            PyValue_XCLOSE(sent);
            _PyErr_SetString(tstate, PyExc_RuntimeError,
                             "cannot reuse already awaited __anext__()/asend()");
            return NULL;
        }
        if (state == AWAITABLE_STATE_ITER) {
            goto state_ready;
        }
        assert(state == AWAITABLE_STATE_INIT);
    } while (!_Py_atomic_compare_exchange_int8(&o->ags_state, &state,
                                               AWAITABLE_STATE_ITER));
    was_init = true;
state_ready:
#else
    if (Py_UNLIKELY(state == AWAITABLE_STATE_CLOSED)) {
        PyValue_XCLOSE(sent);
        _PyErr_SetString(tstate, PyExc_RuntimeError,
                         "cannot reuse already awaited __anext__()/asend()");
        return NULL;
    }
    if (state == AWAITABLE_STATE_INIT) {
        o->ags_state = AWAITABLE_STATE_ITER;
        was_init = true;
    }
#endif

    if (was_init) {
        if (Py_UNLIKELY(!rop_async_gen_try_claim_running(gen))) {
            FT_ATOMIC_STORE_INT8_RELAXED(o->ags_state, AWAITABLE_STATE_CLOSED);
            PyValue_XCLOSE(sent);
            _PyErr_SetString(tstate, PyExc_RuntimeError,
                             "anext(): asynchronous generator is already running");
            return NULL;
        }
        if (PyValue_IsNull(sent) || PyValue_IsNone(sent)) {
            if (o->ags_sendval != NULL) {
                sent = PyValue_DUP(PyValue_FromObjectBorrow(o->ags_sendval));
            }
            else {
                sent = PyValue_None;
            }
        }
    }

    if (!gen_claim(tstate, (PyGenObject *)gen)) {
        PyObject *error = PyErr_GetRaisedException();
        PyValue_XCLOSE(sent);
        FT_ATOMIC_STORE_INT8_RELAXED(o->ags_state, AWAITABLE_STATE_CLOSED);
        FT_ATOMIC_STORE_INT8_RELEASE(gen->ag_running_async, 0);
        PyErr_SetRaisedException(error);
        return NULL;
    }

    if (Py_UNLIKELY(frame->depth >= tstate->py_recursion_limit) &&
        _Py_CheckRecursiveCallPy(tstate, frame->depth + 1))
    {
        PyObject *error = PyErr_GetRaisedException();
        PyValue_XCLOSE(sent);
        gen->ag_exc_state.previous_item = tstate->exc_info;
        tstate->exc_info = &gen->ag_exc_state;
        _PyEval_FrameClearGeneratorNoDrain(tstate, &gen->ag_iframe);
        FT_ATOMIC_STORE_INT8_RELAXED(o->ags_state, AWAITABLE_STATE_CLOSED);
        FT_ATOMIC_STORE_INT8_RELEASE(gen->ag_running_async, 0);
        PyErr_SetRaisedException(error);
        return NULL;
    }

    assert(gen->ag_async_step == NULL);
    gen->ag_async_step = o;
    _PyInterpreterFrame *linked = _PyRop_LinkFrame(tstate, frame, (PyGenObject *)gen);
    _PyInterpreterFrame *child = use_chain
        ? _PyRop_EnterChain(tstate, linked, PyValue_Borrow(sent))
        : linked;
    _PyFrame_SetReturnValue(child, sent);
    return child;
}

#if IR_OBSERVING
static inline _PyInterpreterFrame *
_PyRop_EnterGenerator_observing(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                PyValueBorrow receiver, PyValue sent)
{
    PyGenObject *gen = (PyGenObject *)PyValue_AsKnownObjectBorrow(receiver);
    if (!gen_claim(tstate, gen)) {
        PyObject *error = PyErr_GetRaisedException();
        PyValue_XCLOSE(sent);
        PyErr_SetRaisedException(error);
        return NULL;
    }
    if (Py_UNLIKELY(frame->depth >= tstate->py_recursion_limit) &&
        _Py_CheckRecursiveCallPy(tstate, frame->depth + 1))
    {
        PyObject *error = PyErr_GetRaisedException();
        PyValue_XCLOSE(sent);
        gen->gi_exc_state.previous_item = tstate->exc_info;
        tstate->exc_info = &gen->gi_exc_state;
        _PyEval_FrameClearGeneratorNoDrain(tstate, &gen->gi_iframe);
        PyErr_SetRaisedException(error);
        return NULL;
    }
    _PyInterpreterFrame *child = _PyRop_LinkFrame(tstate, frame, gen);
    _PyFrame_SetReturnValue(child, sent);
    return child;
}
#  define _PyRop_EnterGenerator(tstate, frame, receiver, sent) \
    _PyRop_EnterGenerator_observing((tstate), (frame), (receiver), (sent))

static inline _PyInterpreterFrame *
_PyRop_EnterAsyncGen_observing(PyThreadState *tstate, _PyInterpreterFrame *frame,
                               PyValueBorrow receiver, PyValue sent)
{
    return rop_enter_async_gen_impl(tstate, frame, receiver, sent, false);
}
#  define _PyRop_EnterAsyncGen(tstate, frame, receiver, sent) \
    _PyRop_EnterAsyncGen_observing((tstate), (frame), (receiver), (sent))
#endif

Py_NO_INLINE PyAPI_FUNC(bool)
_PyRop_ClaimGenerator(PyThreadState *tstate, PyValueBorrow receiver,
                      PyValueBorrow sent);
Py_NO_INLINE PyAPI_FUNC(_PyInterpreterFrame *)
_PyRop_EnterClaimed(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValueBorrow receiver, PyValue sent);

PYJIT_EXTERN(void)
_PyRop_CloseCompletedReceiver(PyValue receiver);

Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_ForIterLateExit(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       _PyInstr *site, PyValueBorrow receiver, PyValue value);

Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_YieldEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  _PyInstr *site, PyValueBorrow value);
PyAPI_FUNC(PyValue) _PyRop_GetAwaitable(PyValue x, uint32_t origin);
PyAPI_FUNC(PyValue) _PyRop_GetANext(PyValueBorrow aiter);

PYJIT_EXTERN(bool)
_PyRop_GeneratorReceiver(PyValueBorrow receiver);
PYJIT_EXTERN(bool)
_PyRop_AsyncGenReceiver(PyValueBorrow receiver);
PYJIT_EXTERN(bool)
_PyRop_ClaimableAsyncGen(PyValueBorrow receiver, PyValueBorrow sent);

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

extern PyStatus _PyRop_InitTypes(PyInterpreterState *interp);
extern void _PyRop_FiniTypes(PyInterpreterState *interp);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_ROP_EXTERNS_FRAME_H */
