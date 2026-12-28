/*
 * Out-of-line runtime leaves for frame lifecycle, eval-breaker checks, cells,
 * cleanup, exceptions, functions, namespaces, generators (resume/suspend),
 * monitoring events, and value-span helpers declared in
 * Include/internal/pycore_rop_externs_frame.h.
 *
 * Frame links, stack-owned RopGenEvalScope activations, borrow floors, and
 * generator claim states must stay consistent across evaluator entries, JIT
 * handoffs, and re-entrant Python callbacks. Arithmetic, container, and
 * attribute leaves live in Python/rop_externs_{ops,attr}.c.
 */

#include "ceval_shared.h"
#include "ceval_tail.h"           // _PyEval_StartFrame(), _PyIRTailFn
#include "pycore_finalizer_queue.h"
#include "pycore_genobject.h"     // _PyGen_EvalSendDirect(), _PyGen_DrainToList()
#include "pycore_initconfig.h"    // _PyStatus_OK(), _PyStatus_ERR()
#include "pycore_tuple.h"         // _PyTuple_FromValueStealOnSuccess()
#include "pycore_typeobject.h"    // _PyStaticType_InitBuiltin()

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
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    if (_Py_eval_breaker_bit_is_set(tstate, _PY_EVAL_LOOP_SWITCH_BIT) ||
        (impl->eval_activation != NULL &&
         !impl->eval_activation->observing &&
         _PyObserver_FenceRequired(tstate, frame)))
    {
        _Py_unset_eval_breaker_bit(tstate, _PY_EVAL_LOOP_SWITCH_BIT);
        if (impl->eval_activation != NULL) {
            impl->eval_activation->switch_pending = 0;
        }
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

static inline _PyStatusValue
rop_load_from_dict(PyThreadState *tstate, PyValueBorrow mapping, PyObject *name)
{
    if (!PyValue_IsObject(mapping)) {
        return _PyValue_GetOptionalItem(mapping, PyValue_FromObjectBorrow(name));
    }
    return _PyEval_value_load_from_dict(
        tstate, PyValue_AsKnownObjectBorrow(mapping), name);
}

_PyStatusValue
_PyRop_LoadFromDictCell(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        PyValueBorrow mapping, uint16_t slot)
{
    PyObject *name = _PyTuple_GET_OBJECT(
        _PyFrame_GetCode(frame)->co_localsplusnames, slot);
    return rop_load_from_dict(tstate, mapping, name);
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
        frame->instr_ptr = result.next != NULL ? result.next : site;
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
    PyObject *exc_value = PyValue_ObjectOrNull(held_exc);
    PyObject *boxed_exc = NULL;
    if (exc_value == NULL) {
        /* A custom ExceptionGroup.split() can return an inline scalar as rest;
         * materialize it so _PyEval_ExceptionGroupMatch preserves it for
         * _PyExc_PrepReraiseStar to validate and raise ValueError. */
        boxed_exc = _PyValue_AsObjectAt(held_exc, BOX_SITE_INTERPRETER);
        if (boxed_exc == NULL) {
            PyValue_CLOSE(held_type);
            PyValue_CLOSE(held_exc);
            return PyValue_NULL;
        }
        exc_value = boxed_exc;
    }
    PyObject *match_type = PyValue_AsKnownObjectBorrow(held_type);
    _PyObjectPair matched = value_exception_group_match(frame, exc_value, match_type);
    Py_XDECREF(boxed_exc);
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

/* Private internal staging container for wide unpacks (>= 256 targets).
 * Unlike an ordinary PyListObject, this type exposes no Python mutators
 * (.clear(), __setitem__, etc.), so Python code running during target
 * evaluation cannot mutate or empty staged slots via gc.get_objects().
 * It remains GC-tracked with tp_traverse/tp_clear so cycles involving a
 * suspended generator frame and its staged elements are collected cleanly. */
typedef struct {
    PyObject_VAR_HEAD
    PyValue ob_item[1];
} RopUnpackStageObject;

static int
rop_unpack_stage_clear(PyObject *op)
{
    RopUnpackStageObject *self = (RopUnpackStageObject *)op;
    Py_ssize_t n = Py_SIZE(self);
    /* Close remaining staged elements in reverse index order (= LIFO stack
     * unwind order, matching CPython's frame teardown). */
    while (n > 0) {
        PyValue v = self->ob_item[--n];
        self->ob_item[n] = PyValue_None;
        PyValue_XCLOSE(v);
    }
    return 0;
}

static void
rop_unpack_stage_dealloc(PyObject *op)
{
    PyObject_GC_UnTrack(op);
    (void)rop_unpack_stage_clear(op);
    PyObject_GC_Del(op);
}

static int
rop_unpack_stage_traverse(PyObject *op, visitproc visit, void *arg)
{
    RopUnpackStageObject *self = (RopUnpackStageObject *)op;
    Py_ssize_t n = Py_SIZE(self);
    for (Py_ssize_t i = 0; i < n; i++) {
        _Py_VISIT_VALUE(self->ob_item[i]);
    }
    return 0;
}

static PyTypeObject _PyRopUnpackStage_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    .tp_name = "_rop_unpack_stage",
    .tp_basicsize = offsetof(RopUnpackStageObject, ob_item),
    .tp_itemsize = sizeof(PyValue),
    .tp_dealloc = rop_unpack_stage_dealloc,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC |
                Py_TPFLAGS_DISALLOW_INSTANTIATION,
    .tp_traverse = rop_unpack_stage_traverse,
    .tp_clear = rop_unpack_stage_clear,
};

PyStatus
_PyRop_InitTypes(PyInterpreterState *interp)
{
    if (_PyStaticType_InitBuiltin(interp, &_PyRopUnpackStage_Type) < 0) {
        return _PyStatus_ERR("Can't initialize _rop_unpack_stage type");
    }
    return _PyStatus_OK();
}

void
_PyRop_FiniTypes(PyInterpreterState *interp)
{
    _PyStaticType_FiniBuiltin(interp, &_PyRopUnpackStage_Type);
}

/* Wide unpack staging helper invoked via Intrinsic.Unary with
 * id == _PyROP_INTRINSIC_UNPACK_STAGE.  `pair_v` is an exact 2-tuple
 * (source, spec) where `spec` encodes (is_star, before, after):
 *   bit 0 == 0: UNPACK_SEQUENCE, count = spec >> 1
 *   bit 0 == 1: UNPACK_EX, before = (spec >> 1) & 0xFF, after = spec >> 9
 * Returns a private _rop_unpack_stage object holding the unpacked elements
 * in reverse target order (so each slot can be moved out via
 * _PyROP_INTRINSIC_UNPACK_TAKE and any exception unwind closes remaining
 * elements in CPython's LIFO stack order), or NULL with the exact CPython
 * TypeError/ValueError set. */
static PyValue
rop_unpack_stage_pair(PyThreadState *tstate, PyValueBorrow pair_v)
{
    PyObject *pair_o = PyValue_ObjectOrNull(pair_v);
    assert(pair_o != NULL && PyTuple_CheckExact(pair_o) &&
           PyTuple_GET_SIZE(pair_o) == 2);
    PyValueBorrow source = PyTuple_GET_VALUE(pair_o, 0);
    PyValueBorrow spec_v = PyTuple_GET_VALUE(pair_o, 1);
    int64_t spec;
    if (PyValue_IsInlineInt(spec_v)) {
        spec = PyValue_InlineInt64(spec_v);
    }
    else {
        spec = _PyValue_AsLongLong(spec_v);
        if (spec == -1 && _PyErr_Occurred(tstate)) {
            return PyValue_NULL;
        }
    }
    int before, after;
    Py_ssize_t count;
    if (spec & 1) {
        before = (int)((spec >> 1) & 0xFF);
        after = (int)(spec >> 9);
        count = (Py_ssize_t)before + 1 + (Py_ssize_t)after;
    }
    else {
        before = (int)(spec >> 1);
        after = -1;
        count = (Py_ssize_t)before;
    }
    PyObject *staged = _PyRop_StageIterable(source, before, after, count);
    if (staged == NULL) {
        return PyValue_NULL;
    }
    RopUnpackStageObject *stage = PyObject_GC_NewVar(
        RopUnpackStageObject, &_PyRopUnpackStage_Type, count);
    if (stage == NULL) {
        Py_DECREF(staged);
        return PyValue_NULL;
    }
    PyValue *src_items = _PyTuple_ITEMS(staged);
    for (Py_ssize_t i = 0; i < count; i++) {
        stage->ob_item[count - 1 - i] = src_items[i];
        src_items[i] = PyValue_None;
    }
    _PyObject_GC_TRACK(stage);
    Py_DECREF(staged);
    return PyValue_FromNonNumberSteal((PyObject *)stage);
}

/* Wide unpack slot transfer helper invoked via Intrinsic.Unary with
 * id == _PyROP_INTRINSIC_UNPACK_TAKE.  `pair_v` is an exact 2-tuple
 * (stage, index).  Moves the owned value out of stage->ob_item[index]
 * and replaces the slot with immortal None so the stage container does not
 * extend any unpacked element's lifetime past its target assignment. */
static PyValue
rop_unpack_take_pair(PyValueBorrow pair_v)
{
    PyObject *pair_o = PyValue_ObjectOrNull(pair_v);
    assert(pair_o != NULL && PyTuple_CheckExact(pair_o) &&
           PyTuple_GET_SIZE(pair_o) == 2);
    PyObject *stage_o = PyValue_ObjectOrNull(PyTuple_GET_VALUE(pair_o, 0));
    PyValueBorrow idx_v = PyTuple_GET_VALUE(pair_o, 1);
    assert(stage_o != NULL && Py_IS_TYPE(stage_o, &_PyRopUnpackStage_Type));
    RopUnpackStageObject *stage = (RopUnpackStageObject *)stage_o;
    Py_ssize_t idx = PyValue_IsInlineInt(idx_v)
        ? (Py_ssize_t)PyValue_InlineInt64(idx_v)
        : _PyValue_IntAsSsize_t(idx_v);
    assert(idx >= 0 && idx < Py_SIZE(stage));
    PyValue val = stage->ob_item[idx];
    stage->ob_item[idx] = PyValue_None;
    return val;
}

PyValue
_PyRop_IntrinsicUnary(PyThreadState *tstate, uint32_t id, PyValue x)
{
    if (id == _PyROP_INTRINSIC_UNPACK_STAGE) {
        PyValue res = rop_unpack_stage_pair(tstate, PyValue_Borrow(x));
        PyValue_XCLOSE(x);
        return res;
    }
    if (id == _PyROP_INTRINSIC_UNPACK_TAKE) {
        PyValue res = rop_unpack_take_pair(PyValue_Borrow(x));
        PyValue_XCLOSE(x);
        return res;
    }
    if (id == ROP_INTRINSICID_INTRINSIC_ASYNC_GEN_WRAP) {
        PyObject *res_o = _PyAsyncGenValueWrapperNewValueSteal(tstate, x);
        if (res_o != NULL && tstate->current_frame != NULL &&
            tstate->current_frame->owner == FRAME_OWNED_BY_GENERATOR)
        {
            PyGenObject *gen = _PyGen_GetGeneratorFromFrame(tstate->current_frame);
            if (PyAsyncGen_CheckExact((PyObject *)gen)) {
                gen->gi_yield_wrapped = 1;
            }
        }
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
    if (IS_PEP523_HOOKED(tstate) || !PyValue_IsObject(receiver) ||
        Py_UNLIKELY(tstate->current_frame != NULL &&
                    tstate->current_frame->depth >= tstate->py_recursion_limit))
    {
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
    if (entries == NULL || exec->observe != NULL ||
        _PyCode_IsObserved(exec->code)) {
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

/* Caller-owned evaluator activation and borrow-stack scope shared by
 * _PyGen_EvalSendDirect, _PyGen_DrainToList, _PyGen_DrainToTuple, and
 * _PyGen_ConsumeBool.
 *
 * The caller MUST allocate RopGenEvalScope on its own stack frame:
 * _PyEvalActivation participates in stack-order assertions and gdb frame
 * walks, so a helper cannot allocate it on an inner stack frame and return. */
typedef _PyObserverActivation RopGenEvalScope;

static inline void
gen_eval_scope_enter(RopGenEvalScope *scope, PyThreadState *tstate)
{
    _PyEval_ScopeEnter(scope, tstate, 1,
                       (_PyInstr *)_Py_INTERPRETER_TRAMPOLINE_INSTRUCTIONS_PTR);
}

static inline void
gen_eval_scope_leave(RopGenEvalScope *scope)
{
    _PyEval_ScopeLeave(scope);
}

static inline PyValue
gen_eval_dispatch(const RopGenEvalScope *scope, _PyInterpreterFrame *target)
{
#if defined(_PY_JIT_SUPPORTED)
    _PyInstr *next_instr;
    _PyIRTailFn entry_fn = eval_gen_jit_entry(
        scope->tstate, target, scope->activation.entry.frame.previous,
        &next_instr);
    if (entry_fn != NULL) {
        scope->tstate->interp->ceval.jit_handoffs++;
        return rop_call_gen_jit_entry(scope->tstate, target, next_instr,
                                      entry_fn);
    }
#endif
    return rop_call_gen_start_frame(scope->tstate, target);
}

#ifndef Py_GIL_DISABLED
static inline int
gen_drain_enter_recursion(PyThreadState *tstate, PyGenObject *gen)
{
    gen->gi_frame_state = FRAME_EXECUTING;
    if (Py_UNLIKELY(_Py_EnterRecursiveCallTstate(tstate, ""))) {
        gen->gi_exc_state.previous_item = tstate->exc_info;
        tstate->exc_info = &gen->gi_exc_state;
        _PyEval_FrameClearAndPop(tstate, &gen->gi_iframe);
        return -1;
    }
    return 0;
}

/* Resume one step of a pinned-chain generator drain loop. If a depth-1
 * sub-generator suspended back to this loop on the previous yield, resume it
 * directly atop root_frame; otherwise link root_frame and descend yield-from. */
static inline PyValue
gen_drain_resume(RopGenEvalScope *scope, PyGenObject *gen,
                 _PyInterpreterFrame *root_frame,
                 _PyInterpreterFrame **pinned_leaf, bool *root_claimed)
{
    PyThreadState *tstate = scope->tstate;
    _PyEntryFrame *entry = &scope->activation.entry;
    _PyInterpreterFrame *target;

    if (*pinned_leaf != NULL) {
        assert(tstate->current_frame == root_frame);
        assert(gen->gi_frame_state == FRAME_EXECUTING);
        PyGenObject *leaf_gen = _PyGen_GetGeneratorFromFrame(*pinned_leaf);
        assert(!PyAsyncGen_CheckExact((PyObject *)leaf_gen));
        assert(leaf_gen->gi_frame_state < _PyGen_CLAIM_BOUND);
        leaf_gen->gi_frame_state = FRAME_EXECUTING;
        (*pinned_leaf)->previous = root_frame;
        (*pinned_leaf)->depth = root_frame->depth + 1;
        leaf_gen->gi_exc_state.previous_item = tstate->exc_info;
        tstate->exc_info = &leaf_gen->gi_exc_state;
        target = *pinned_leaf;
        *pinned_leaf = NULL;
        if (root_frame->return_pc != NULL) {
            _PyCode_MaybeMarkResumeQuickenedAt(tstate, root_frame->ir_words,
                                               root_frame->return_pc + 1);
        }
        _PyCode_MaybeMarkResumeQuickenedAt(tstate, target->ir_words, target->instr_ptr);
    }
    else {
        if (!*root_claimed) {
            assert(gen->gi_frame_state < _PyGen_CLAIM_BOUND);
            gen->gi_frame_state = FRAME_EXECUTING;
            *root_claimed = true;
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
    return gen_eval_dispatch(scope, target);
}

/* Capture suspension state after a GENERATOR_YIELD step. */
static inline void
gen_drain_record_yield(RopGenEvalScope *scope, PyGenObject *gen,
                       _PyInterpreterFrame *root_frame,
                       _PyInterpreterFrame **pinned_leaf, bool *root_claimed)
{
    PyThreadState *tstate = scope->tstate;
    _PyEntryFrame *entry = &scope->activation.entry;

    assert(!_PyErr_Occurred(tstate));
    if (tstate->current_frame == root_frame) {
        memcpy(pinned_leaf, &entry->frame.slots[0], sizeof(*pinned_leaf));
        entry->frame.slots[0] = PyValue_NULL;
        assert(*pinned_leaf != NULL);
        assert(!PyAsyncGen_CheckExact(
            (PyObject *)_PyGen_GetGeneratorFromFrame(*pinned_leaf)));
        assert(gen->gi_frame_state == FRAME_EXECUTING);
    }
    else {
        *pinned_leaf = NULL;
        *root_claimed = false;
        assert(tstate->current_frame == entry->frame.previous);
        assert(FRAME_STATE_SUSPENDED(gen->gi_frame_state));
    }
}

/* Suspend the pinned delegating root back to its caller frame before exiting
 * the drain loop or invoking arbitrary Python/GC callbacks. */
static inline void
gen_drain_suspend_leaf(RopGenEvalScope *scope, _PyInterpreterFrame *root_frame,
                       _PyInterpreterFrame **pinned_leaf, bool *root_claimed)
{
    if (*pinned_leaf != NULL) {
        _PyInterpreterFrame *top = _PyRop_SuspendFrame(
            scope->tstate, root_frame, root_frame->return_pc + 1,
            FRAME_SUSPENDED_YIELD_FROM);
        assert(top == &scope->activation.entry.frame);
        scope->tstate->current_frame = top->previous;
        *pinned_leaf = NULL;
        *root_claimed = false;
    }
}

/* Re-check generator and evaluator-hook state after a callback/GC pause.
 * Returns 0 to continue draining (re-arming gi_drain_pinned), 1 to hand off
 * to the fallback loop (eval_frame hook installed), 2 if finished, or -1
 * with ValueError set if re-entrantly executing. */
static inline int
gen_drain_revalidate(PyThreadState *tstate, PyGenObject *gen)
{
    if (Py_UNLIKELY(tstate->interp->eval_frame != NULL)) {
        return 1;
    }
    int8_t st = gen->gi_frame_state;
    if (FRAME_STATE_FINISHED(st)) {
        return 2;
    }
    if (Py_UNLIKELY(st == FRAME_EXECUTING)) {
        PyErr_SetString(PyExc_ValueError, "generator already executing");
        return -1;
    }
    gen->gi_drain_pinned = 1;
    return 0;
}
#endif  /* !Py_GIL_DISABLED */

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

    RopGenEvalScope scope;
    gen_eval_scope_enter(&scope, tstate);

    _PyEntryFrame *entry = &scope.activation.entry;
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

    PyValue result = gen_eval_dispatch(&scope, target);

    assert(tstate->exc_info == prev_exc_info);
    gen_eval_scope_leave(&scope);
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

    if (Py_UNLIKELY(gen_drain_enter_recursion(tstate, gen) < 0)) {
        return -1;
    }

    RopGenEvalScope scope;
    gen_eval_scope_enter(&scope, tstate);

    /* Pin root so a delegating depth-1 sub-generator can suspend directly back
     * here without unlinking/re-linking root on every yield. */
    assert(gen->gi_drain_pinned == 0);
    gen->gi_drain_pinned = 1;

    _PyInterpreterFrame *root_frame = &gen->gi_iframe;
    int rc = 0;
    _PyInterpreterFrame *pinned_leaf = NULL;
    bool root_claimed = true;

    for (;;) {
        PyValue result = gen_drain_resume(&scope, gen, root_frame,
                                          &pinned_leaf, &root_claimed);
        if (Py_UNLIKELY(PyValue_IsNull(result))) {
            assert(scope.impl->generator_return_kind == GENERATOR_RETURN);
            assert(tstate->current_frame == scope.activation.entry.frame.previous);
            assert(gen->gi_frame_state == FRAME_CLEARED);
            rc = -1;
            break;
        }
        if (scope.impl->generator_return_kind == GENERATOR_YIELD) {
            gen_drain_record_yield(&scope, gen, root_frame,
                                   &pinned_leaf, &root_claimed);
            if (Py_UNLIKELY(_PyList_AppendTakeValue(list, result) < 0)) {
                gen_drain_suspend_leaf(&scope, root_frame,
                                       &pinned_leaf, &root_claimed);
                rc = -1;
                break;
            }
            if (Py_UNLIKELY(tstate->interp->eval_frame != NULL)) {
                gen_drain_suspend_leaf(&scope, root_frame,
                                       &pinned_leaf, &root_claimed);
                rc = 1;
                break;
            }
            continue;
        }

        assert(scope.impl->generator_return_kind == GENERATOR_RETURN);
        assert(tstate->current_frame == scope.activation.entry.frame.previous);
        assert(gen->gi_frame_state == FRAME_CLEARED);
        PyValue_CLOSE(result);
        rc = 0;
        break;
    }

    gen->gi_drain_pinned = 0;
    gen_eval_scope_leave(&scope);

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

    if (Py_UNLIKELY(gen_drain_enter_recursion(tstate, gen) < 0)) {
        return NULL;
    }

    RopGenEvalScope scope;
    gen_eval_scope_enter(&scope, tstate);

    assert(gen->gi_drain_pinned == 0);
    gen->gi_drain_pinned = 1;

    _PyInterpreterFrame *root_frame = &gen->gi_iframe;
    PyValue buffer[8];
    Py_ssize_t n = 0;
    PyListObject *list = NULL;
    int rc = 0;
    _PyInterpreterFrame *pinned_leaf = NULL;
    bool root_claimed = true;

    for (;;) {
        PyValue result = gen_drain_resume(&scope, gen, root_frame,
                                          &pinned_leaf, &root_claimed);
        if (Py_UNLIKELY(PyValue_IsNull(result))) {
            assert(scope.impl->generator_return_kind == GENERATOR_RETURN);
            assert(tstate->current_frame == scope.activation.entry.frame.previous);
            assert(gen->gi_frame_state == FRAME_CLEARED);
            rc = -1;
            break;
        }
        if (scope.impl->generator_return_kind == GENERATOR_YIELD) {
            gen_drain_record_yield(&scope, gen, root_frame,
                                   &pinned_leaf, &root_claimed);
            if (list == NULL) {
                if (n < 8) {
                    buffer[n++] = result;
                }
                else {
                    /* Spilling to a GC-tracked list may trigger cyclic GC
                     * callbacks; unpin first so any re-entrant access sees
                     * a consistent suspended generator state. */
                    gen_drain_suspend_leaf(&scope, root_frame,
                                           &pinned_leaf, &root_claimed);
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
                    int reval = gen_drain_revalidate(tstate, gen);
                    if (reval != 0) {
                        rc = (reval == 2) ? 0 : reval;
                        break;
                    }
                    continue;
                }
            }
            else if (Py_UNLIKELY(_PyList_AppendTakeValue(list, result) < 0)) {
                gen_drain_suspend_leaf(&scope, root_frame,
                                       &pinned_leaf, &root_claimed);
                rc = -1;
                break;
            }
            if (Py_UNLIKELY(tstate->interp->eval_frame != NULL)) {
                gen_drain_suspend_leaf(&scope, root_frame,
                                       &pinned_leaf, &root_claimed);
                rc = 1;
                break;
            }
            continue;
        }

        assert(scope.impl->generator_return_kind == GENERATOR_RETURN);
        assert(tstate->current_frame == scope.activation.entry.frame.previous);
        assert(gen->gi_frame_state == FRAME_CLEARED);
        PyValue_CLOSE(result);
        rc = 0;
        break;
    }

    gen->gi_drain_pinned = 0;
    gen_eval_scope_leave(&scope);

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
        _PyValue_XCloseDraining(item.value);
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

    if (Py_UNLIKELY(gen_drain_enter_recursion(tstate, gen) < 0)) {
        return PyValue_NULL;
    }

    RopGenEvalScope scope;
    gen_eval_scope_enter(&scope, tstate);

    assert(gen->gi_drain_pinned == 0);
    gen->gi_drain_pinned = 1;

    _PyInterpreterFrame *root_frame = &gen->gi_iframe;
    PyValue out = stop_on_true ? PyValue_False : PyValue_True;
    PyValue return_val = PyValue_NULL;
    int need_fallback = 0;
    _PyInterpreterFrame *pinned_leaf = NULL;
    bool root_claimed = true;

    for (;;) {
        PyValue result = gen_drain_resume(&scope, gen, root_frame,
                                          &pinned_leaf, &root_claimed);
        if (Py_UNLIKELY(PyValue_IsNull(result))) {
            assert(scope.impl->generator_return_kind == GENERATOR_RETURN);
            assert(tstate->current_frame == scope.activation.entry.frame.previous);
            assert(gen->gi_frame_state == FRAME_CLEARED);
            out = PyValue_NULL;
            break;
        }
        if (scope.impl->generator_return_kind == GENERATOR_YIELD) {
            gen_drain_record_yield(&scope, gen, root_frame,
                                   &pinned_leaf, &root_claimed);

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
                    gen_drain_suspend_leaf(&scope, root_frame,
                                           &pinned_leaf, &root_claimed);
                    out = stop_on_true ? PyValue_True : PyValue_False;
                    break;
                }
                if (Py_UNLIKELY(tstate->interp->eval_frame != NULL)) {
                    gen_drain_suspend_leaf(&scope, root_frame,
                                           &pinned_leaf, &root_claimed);
                    need_fallback = 1;
                    break;
                }
                continue;
            }

            /* General object: __bool__ / __len__ / __del__ may run arbitrary
             * Python (including re-entrant next(gen) / gen.close()). Unpin
             * before invoking Python and re-validate generator state after. */
            gen_drain_suspend_leaf(&scope, root_frame,
                                   &pinned_leaf, &root_claimed);
            gen->gi_drain_pinned = 0;
            cmp = _PyValue_IsTrue(result);
            _PyValue_XCloseDraining(result);
            if (cmp < 0) {
                out = PyValue_NULL;
                break;
            }
            if (stop_on_true ? (cmp > 0) : (cmp == 0)) {
                out = stop_on_true ? PyValue_True : PyValue_False;
                break;
            }
            int reval = gen_drain_revalidate(tstate, gen);
            if (reval != 0) {
                if (reval == 1) {
                    need_fallback = 1;
                }
                else if (reval == 2) {
                    out = stop_on_true ? PyValue_False : PyValue_True;
                }
                else {
                    out = PyValue_NULL;
                }
                break;
            }
            continue;
        }

        assert(scope.impl->generator_return_kind == GENERATOR_RETURN);
        assert(tstate->current_frame == scope.activation.entry.frame.previous);
        assert(gen->gi_frame_state == FRAME_CLEARED);
        return_val = result;
        out = stop_on_true ? PyValue_False : PyValue_True;
        break;
    }

    gen->gi_drain_pinned = 0;
    gen_eval_scope_leave(&scope);
    _PyValue_XCloseDraining(return_val);

    if (Py_UNLIKELY(need_fallback)) {
        return consume_gen_bool_fallback(gen, stop_on_true);
    }
    return out;
#endif
}

/* ---- Python/register_ops/namespaces.rop ---- */

_PyStatusValue
_PyRop_LoadFromDict(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValueBorrow mapping, uint32_t index)
{
    return rop_load_from_dict(tstate, mapping, _PyRop_NameAt(frame, index));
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
                  uint32_t name_idx, PyValueBorrow level,
                  PyValueBorrow fromlist, uint32_t kind)
{
    PyObject *name = _PyRop_NameAt(frame, name_idx);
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
        if (!observing && tstate->tracing == 0) {
            _PyCodeExec *exec = _PyFrame_Exec(frame);
            if (site > frame->ir_words + exec->first_traceable) {
                uint32_t idx = (uint32_t)(site - frame->ir_words);
                _PyCode_MarkResumeQuickenedSlow(tstate, exec, idx);
            }
        }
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
        if (tstate->tracing == 0 && kind != RESUME_AT_FUNC_START) {
            _PyCode_MarkResumeQuickenedWord(
                _PyFrame_Exec(frame), (uint32_t)(site - frame->ir_words));
        }
        return 0;
    }
    uint64_t before_gen = frame->frame_obj ? frame->frame_obj->f_lineno_generation : 0;
    int err = _Py_call_instrumentation(
        tstate, kind == RESUME_AT_FUNC_START ? PY_MONITORING_EVENT_PY_START
                                             : PY_MONITORING_EVENT_PY_RESUME,
        frame, site);
    if (err) {
        return -1;
    }
    uint64_t after_gen = frame->frame_obj ? frame->frame_obj->f_lineno_generation : 0;
    if (frame->instr_ptr != site || after_gen != before_gen) {
        frame->return_pc = frame->instr_ptr;
        return 1;
    }
    return 0;
}

/* ---- Python/register_ops/iteration.rop ---- */

/* Late monitoring check on Python-reentrant ForIter exhaustion: if the step
 * dynamically armed STOP_ITERATION / BRANCH_RIGHT on this site before
 * exhausting, fire those events before the arm retires the iterator pair.
 * Consumes and closes `value` on every path. */
Py_NO_INLINE int
_PyRop_ForIterLateExit(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       _PyInstr *site, PyValueBorrow receiver, PyValue value)
{
    const _PyCodeExec *exec = _PyFrame_Exec(frame);
    int was_observed = Py_UNLIKELY(
        exec->observe != NULL &&
        (_PyFrame_Observed(frame, site) & _PyIR_OBSERVE_EVENTS) != 0);
    if (!was_observed) {
        frame->instr_ptr = site;
        _PyValue_XCloseDraining(value);
        /* Closing a generator's StopIteration return value may run __del__
         * and dynamically arm BRANCH_RIGHT on this ForIter site. */
        exec = _PyFrame_Exec(frame);
        if (!Py_UNLIKELY(
                exec->observe != NULL &&
                (_PyFrame_Observed(frame, site) & _PyIR_OBSERVE_EVENTS) != 0))
        {
            return 0;
        }
    }
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(*site));
    _PyInstr *next = site + 1 + _PyIR_FormatDistance(fmt, *site);
    frame->instr_ptr = site;
    frame->return_pc = next;
    if (was_observed) {
        int stop_res = _PyIR_ObserveStopIteration(
            tstate, frame, site, next, receiver, PyValue_Borrow(value));
        PyObject *error = stop_res < 0 ? PyErr_GetRaisedException() : NULL;
        _PyValue_XCloseDraining(value);
        if (stop_res < 0) {
            PyErr_SetRaisedException(error);
            return -1;
        }
        if (stop_res > 0) {
            frame->return_pc = frame->instr_ptr;
            return 1;
        }
    }
    _PyIRObserverResult br = _PyIR_ObserveCommittedBranch(
        tstate, frame, site, site, next,
        PY_MONITORING_EVENT_BRANCH_RIGHT, _PyIR_EDGE_TAKEN);
    if (br.status < 0) {
        PyObject *exc = PyErr_GetRaisedException();
        frame->instr_ptr = br.next;
        PyErr_SetRaisedException(exc);
        return -1;
    }
    if (br.status > 0) {
        frame->return_pc = br.next;
        return 1;
    }
    return 0;
}

/* ---- Python/register_ops/suspend.rop ---- */

/* The row of Yield.Observed and YieldFrom.Observed: the PY_YIELD event, which
 * fires before the generator suspends.  The yielded value is snapshotted before
 * the callback runs and returned on ok (status 0) so mutating frame.f_locals
 * inside PY_YIELD cannot corrupt what gets yielded.  On redirect (status 1) or
 * error (status -1), the snapshot is closed and the home stays intact. */
Py_NO_INLINE _PyStatusValue
_PyRop_YieldEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  _PyInstr *site, PyValueBorrow value)
{
    uint64_t before_gen = frame->frame_obj ? frame->frame_obj->f_lineno_generation : 0;
    PyValue val = PyValue_DUP(value);
    PyValueBorrow event_arg = PyValue_Borrow(val);
    PyObject *wrapped = NULL;
    PyCodeObject *code = _PyFrame_GetCode(frame);
    /* Preserve exact upstream PY_YIELD observability for async generators:
     * wrap direct `yield` values on demand while PY_YIELD monitoring is
     * active (including when user code yields an already-captured
     * async_generator_wrapped_value), unless unelided INTRINSIC_ASYNC_GEN_WRAP
     * already wrapped this yield. Delegated `await` (`YieldFrom`) values stay
     * raw. */
    PyGenObject *ygen = (frame->owner == FRAME_OWNED_BY_GENERATOR)
        ? _PyGen_GetGeneratorFromFrame(frame) : NULL;
    if (Py_UNLIKELY((code->co_flags & CO_ASYNC_GENERATOR) != 0) &&
        _PyIR_HandlerFamily[IR_HANDLER(*site)] == IR_FAMILY_Yield &&
        (ygen == NULL || !ygen->gi_yield_wrapped))
    {
        wrapped = _PyAsyncGenValueWrapperNewValue(tstate, event_arg);
        if (wrapped == NULL) {
            PyValue_CLOSE(val);
            return (_PyStatusValue){-1, PyValue_NULL};
        }
        event_arg = PyValue_FromObjectBorrow(wrapped);
    }
    int err = _Py_call_instrumentation_arg(
        tstate, PY_MONITORING_EVENT_PY_YIELD, frame, site, event_arg);
    if (err) {
        if (ygen != NULL) {
            ygen->gi_yield_wrapped = 0;
        }
        PyObject *exc = PyErr_GetRaisedException();
        Py_XDECREF(wrapped);
        PyValue_CLOSE(val);
        PyErr_SetRaisedException(exc);
        return (_PyStatusValue){-1, PyValue_NULL};
    }
    Py_XDECREF(wrapped);
    uint64_t after_gen = frame->frame_obj ? frame->frame_obj->f_lineno_generation : 0;
    if (frame->instr_ptr != site || after_gen != before_gen) {
        if (ygen != NULL) {
            ygen->gi_yield_wrapped = 0;
        }
        PyValue_CLOSE(val);
        frame->return_pc = frame->instr_ptr;
        return (_PyStatusValue){1, PyValue_NULL};
    }
    return (_PyStatusValue){0, val};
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
    PyObject *rcv = PyValue_AsKnownObjectBorrow(receiver);
    _PyStatusValue result;
    if (PyAsyncGenASend_CheckExact(rcv)) {
        int exhausted = 0;
        result = _PyAsyncGenASend_SendDirect(rcv, sent, &exhausted);
        if (exhausted) {
            if (!_PyEval_MarkAsyncGenExhausted(tstate, frame)) {
                PyErr_SetNone(PyExc_StopAsyncIteration);
            }
            return (_PyStatusValue){-1, PyValue_NULL};
        }
    }
    else {
        result = (_PyValue_Send)(rcv, sent);
    }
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

/* The gathers of the value spans (Tools/cases_generator/rop_generator.py) */
#define ROP_SPAN_DEFINITIONS
#include "generated_rop_spans.h"

/* ---- Canonical PYJIT_EXTERN frame, call, and generator definitions ---- */

PYJIT_EXTERN(void)
(_PyFinalizerQueue_DrainPending)(PyThreadState *tstate)
{
    _PyFinalizerQueue_DrainPending_inline(tstate);
}

PYJIT_EXTERN(_PyInterpreterFrame *)
(_PyThreadState_PushFrameUnchecked)(PyThreadState *tstate, int nslots)
{
    return _PyThreadState_PushFrameUnchecked_inline(tstate, nslots);
}

PYJIT_EXTERN(void)
(_PyRop_frame_InitImage)(_PyInterpreterFrame *frame)
{
    _PyRop_frame_InitImage_inline(frame);
}

PYJIT_EXTERN(_PyInterpreterFrame *)
(_PyRop_frame_Materialize)(PyThreadState *tstate, _PyInterpreterFrame *prev,
                           PyValue func, const PyCodeObject *code)
{
    return _PyRop_frame_Materialize_inline(tstate, prev, func, code);
}

PYJIT_EXTERN(int)
(_PyRop_CallBound1)(const _PyRopBinding *b, PyValueBorrow a0, PyValue *out)
{
    return _PyRop_CallBound1_inline(b, a0, out);
}

PYJIT_EXTERN(int)
(_PyRop_CallBound2)(const _PyRopBinding *b, PyValueBorrow a0, PyValueBorrow a1,
                    PyValue *out)
{
    return _PyRop_CallBound2_inline(b, a0, a1, out);
}

PYJIT_EXTERN(bool)
_PyFb_TickQuiet(_PyFbHeader *fb)
{
    if (_PyFb_CounterTriggers(fb)) {
        return false;
    }
    _PyFb_AdvanceCounter(fb);
    return true;
}

PYJIT_EXTERN(bool)
(_PyRop_StartEntry)(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    _PyInstr *resume)
{
    return _PyRop_StartEntry_inline(tstate, frame, resume);
}

PYJIT_EXTERN(int)
_PyRop_StartSlow(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    if (_Py_EnterRecursivePy(tstate, frame)) {
        return -1;
    }
    _Py_RestoreDepthSoft(tstate);
    return 0;
}

PYJIT_EXTERN(void)
(_PyRop_RetireFrame)(PyThreadState *tstate, _PyInterpreterFrame *dying)
{
    _PyRop_RetireFrame_inline(tstate, dying);
}

PYJIT_EXTERN(bool)
(_PyRop_FrameUnobserved)(PyThreadState *tstate, _PyInterpreterFrame *dying)
{
    return _PyRop_FrameUnobserved_inline(tstate, dying);
}

PYJIT_EXTERN(void)
(_PyRop_RetireFixed)(PyThreadState *tstate, _PyInterpreterFrame *dying,
                     uint16_t nlocals, uint16_t nconst)
{
    _PyRop_RetireFixed_inline(tstate, dying, nlocals, nconst);
}

PYJIT_EXTERN(bool)
(_PyRop_CellGet)(PyValueBorrow c, PyValue *out)
{
    return _PyRop_CellGet_inline(c, out);
}

PYJIT_EXTERN(PyValue)
(_PyRop_CellSwap)(PyValueBorrow c, PyValue v)
{
    return _PyRop_CellSwap_inline(c, v);
}

PYJIT_EXTERN(PyValue)
(_PyRop_CellEmpty)(PyValueBorrow c)
{
    return _PyRop_CellEmpty_inline(c);
}

PYJIT_EXTERN(bool)
(_PyRop_InstrumentationCurrent)(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    return _PyRop_InstrumentationCurrent_inline(tstate, frame);
}

PYJIT_EXTERN(bool)
(_PyRop_ResumePolls)(uint32_t kind)
{
    return _PyRop_ResumePolls_inline(kind);
}

PYJIT_EXTERN(bool)
(_PyRop_ObservingCurrent)(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    return _PyRop_ObservingCurrent_inline(tstate, frame);
}

PYJIT_EXTERN(_PyInterpreterFrame *)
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
    /* Compiled Send.Gen dispatches directly to the generator's Resume entry
     * without passing through IR_START_FRAME(); enforce the Python recursion
     * limit here and clear the claimed generator on overflow. */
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
    _PyInterpreterFrame *child = _PyRop_EnterChain(
        tstate, _PyRop_LinkFrame(tstate, frame, gen), PyValue_Borrow(sent));
    _PyFrame_SetReturnValue(child, sent);
    return child;
}

PYJIT_EXTERN(_PyInterpreterFrame *)
_PyRop_EnterAsyncGen(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     PyValueBorrow receiver, PyValue sent)
{
    return rop_enter_async_gen_impl(tstate, frame, receiver, sent, true);
}

PYJIT_EXTERN(void)
_PyRop_CloseCompletedReceiver(PyValue receiver)
{
    if (PyValue_RefcountOnObject(PyValue_Borrow(receiver)) &&
        _PyGen_TryCloseClearedNoReentry(PyValue_AsKnownObjectBorrow(receiver))) {
        return;
    }
    PyValue_XCLOSE(receiver);
}

PYJIT_EXTERN(bool)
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

PYJIT_EXTERN(bool)
_PyRop_AsyncGenReceiver(PyValueBorrow receiver)
{
    if (!_PyRop_IsObject(receiver) ||
        _PyInterpreterState_CallsHooked(_PyInterpreterState_GET()))
    {
        return false;
    }
    return PyAsyncGenASend_CheckExact(PyValue_AsKnownObjectBorrow(receiver));
}

PYJIT_EXTERN(bool)
_PyRop_ClaimableAsyncGen(PyValueBorrow receiver, PyValueBorrow sent)
{
    if (!_PyRop_IsObject(receiver)) {
        return false;
    }
    PyObject *object = PyValue_AsKnownObjectBorrow(receiver);
    if (!PyAsyncGenASend_CheckExact(object)) {
        return false;
    }
    PyAsyncGenASend *o = _PyAsyncGenASend_CAST(object);
    int8_t astate = FT_ATOMIC_LOAD_INT8_RELAXED(o->ags_state);
    if (astate == AWAITABLE_STATE_CLOSED) {
        return false;
    }
    PyAsyncGenObject *gen = o->ags_gen;
    assert(PyAsyncGen_CheckExact((PyObject *)gen));
    if (astate == AWAITABLE_STATE_INIT &&
        FT_ATOMIC_LOAD_INT8_RELAXED(gen->ag_running_async) != 0)
    {
        return false;
    }
    int8_t fstate = FT_ATOMIC_LOAD_INT8_RELAXED(gen->ag_frame_state);
    if (fstate >= _PyGen_CLAIM_BOUND) {
        return false;
    }
    if (fstate == FRAME_CREATED) {
        if (astate == AWAITABLE_STATE_INIT &&
            (PyValue_IsNull(sent) || PyValue_IsNone(sent)))
        {
            if (o->ags_sendval != NULL && !Py_IsNone(o->ags_sendval)) {
                return false;
            }
        }
        else if (!PyValue_IsNull(sent) && !PyValue_IsNone(sent)) {
            return false;
        }
    }
    return true;
}

PYJIT_EXTERN(void)
(_PyRop_ReleaseCallable)(_PyInterpreterFrame *frame, PyValue *fn,
                         const _PyIRWord *head)
{
    _PyRop_ReleaseCallable_inline(frame, fn, head);
}

PYJIT_EXTERN(void)
(_PyRop_RecordCallTarget)(PyValueBorrow fn, _PyFbCall *entry)
{
    _PyRop_RecordCallTarget_inline(fn, entry);
}

PYJIT_EXTERN(bool)
(_PyRop_CallHasSelf)(const _PyIRWord *head)
{
    return _PyRop_CallHasSelf_inline(head);
}

PYJIT_EXTERN(PyValueBorrow)
(_PyRop_CallSelfOperand)(_PyInterpreterFrame *frame, const _PyIRWord *head)
{
    return _PyRop_CallSelfOperand_inline(frame, head);
}

PYJIT_EXTERN(Py_ssize_t)
(_PyRop_CallOperands)(const _PyIRWord *head)
{
    return _PyRop_CallOperands_inline(head);
}

PYJIT_EXTERN(PyValueBorrow)
(_PyRop_CallArg)(_PyInterpreterFrame *frame, const _PyIRWord *head, Py_ssize_t k)
{
    return _PyRop_CallArg_inline(frame, head, k);
}

PYJIT_EXTERN(void)
(_PyRop_PushHead)(_PyInterpreterFrame *child, const _PyFbCallee *callee)
{
    _PyRop_PushHead_inline(child, callee);
}

PYJIT_EXTERN(void)
_PyRop_RetireFailedArgs(_PyInterpreterFrame *frame, PyValue *fn,
                        const _PyIRWord *head)
{
    assert(fn == &_PyFrame_Slots(frame)[IR_B(head[0])]);
    (void)fn;
    _PyEval_rop_call_retire_operands(frame, head);
}

PYJIT_EXTERN(bool)
_PyRop_IsWeakBoundMethod(_PyInterpreterFrame *frame, PyValueBorrow fn,
                         const _PyIRWord *head)
{
    return _PyRop_IsWeakBoundMethod_inline(frame, fn, head);
}

PYJIT_EXTERN(int)
_PyRop_ClassifyGenericTarget(PyThreadState *tstate, _PyInterpreterFrame *frame,
                             PyValueBorrow fn, const _PyIRWord *head)
{
    if (!_PyRop_IsObject(fn)) {
        return 0;
    }
    PyObject *obj = _PyValue_AsKnownObjectBorrowPointer(fn);
    PyTypeObject *tp = Py_TYPE(obj);
    if (tp == &PyFunction_Type) {
        if (IS_PEP523_HOOKED(tstate) ||
            ((PyFunctionObject *)obj)->vectorcall != _PyFunction_Vectorcall)
        {
            return 0;
        }
        return code_creates_generator(
            (PyCodeObject *)((PyFunctionObject *)obj)->func_code) ? 0 : 1;
    }
    if (tp == &PyMethod_Type) {
        if (rop_call_self_state(frame, head) == 0) {
            if (Py_UNLIKELY(((PyMethodObject *)obj)->im_weakreflist != NULL) &&
                (head[0] & IR_F_LOCAL_B) == 0)
            {
                return 2;
            }
            PyObject *im_func = ((PyMethodObject *)obj)->im_func;
            if (im_func != NULL && Py_IS_TYPE(im_func, &PyFunction_Type) &&
                !IS_PEP523_HOOKED(tstate) &&
                ((PyFunctionObject *)im_func)->vectorcall == _PyFunction_Vectorcall &&
                !code_creates_generator(
                    (PyCodeObject *)((PyFunctionObject *)im_func)->func_code))
            {
                return 1;
            }
        }
        return 0;
    }
    return 0;
}

PYJIT_EXTERN(bool)
_PyRop_PythonTarget(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValueBorrow fn, const _PyIRWord *head)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyObject *obj = _PyValue_AsKnownObjectBorrowPointer(fn);
    PyTypeObject *tp = Py_TYPE(obj);
    if (tp == &PyFunction_Type) {
        if (IS_PEP523_HOOKED(tstate) ||
            ((PyFunctionObject *)obj)->vectorcall != _PyFunction_Vectorcall)
        {
            return false;
        }
        return !code_creates_generator(
            (PyCodeObject *)((PyFunctionObject *)obj)->func_code);
    }
    if (tp == &PyMethod_Type) {
        if (IR_IS_EX_WORD(head[0])) {
            /* Match upstream CALL_FUNCTION_EX: keep a bound method with
             * weakrefs alive across callee execution via the native CallEx
             * path so its weakref callbacks run in the caller frame after the
             * callee returns. */
            if (Py_UNLIKELY(((PyMethodObject *)obj)->im_weakreflist != NULL)) {
                return false;
            }
        }
        else if (rop_call_self_state(frame, head) != 0 ||
                 (Py_UNLIKELY(((PyMethodObject *)obj)->im_weakreflist != NULL) &&
                  (head[0] & IR_F_LOCAL_B) == 0))
        {
            return false;
        }
        PyObject *im_func = ((PyMethodObject *)obj)->im_func;
        if (im_func == NULL || !Py_IS_TYPE(im_func, &PyFunction_Type) ||
            IS_PEP523_HOOKED(tstate) ||
            ((PyFunctionObject *)im_func)->vectorcall != _PyFunction_Vectorcall)
        {
            return false;
        }
        return !code_creates_generator(
            (PyCodeObject *)((PyFunctionObject *)im_func)->func_code);
    }
    return false;
}

PYJIT_EXTERN(int)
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
        if (!_PyFunction_IsVersionValid(ver)) {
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
        if (!_PyFunction_IsVersionValid(ver)) {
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

PYJIT_EXTERN(_PyInterpreterFrame *)
(_PyRop_PushPolyExact)(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       PyValue func, const _PyIRWord *head,
                       const _PyFbCallee *ce)
{
    return _PyRop_PushPolyExact_inline(tstate, frame, func, head, ce);
}

PYJIT_EXTERN(_PyInterpreterFrame *)
(_PyRop_PushPolyBoundExact)(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            PyValue fn, const _PyIRWord *head,
                            const _PyFbCallee *ce)
{
    return _PyRop_PushPolyBoundExact_inline(tstate, frame, fn, head, ce);
}

PYJIT_EXTERN(bool)
(_PyRop_PlanFits)(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  PyValueBorrow fn, const _PyIRWord *head, const _PyFbCall *fb)
{
    return _PyRop_PlanFits_inline(tstate, frame, fn, head, fb);
}

PYJIT_EXTERN(bool)
(_PyRop_NotPythonCallable)(PyValueBorrow fn)
{
    return _PyRop_NotPythonCallable_inline(fn);
}

PYJIT_EXTERN(bool)
(_PyRop_PyCallableEx)(PyValueBorrow fn)
{
    return _PyRop_PyCallableEx_inline(fn);
}

PYJIT_EXTERN(bool)
(_PyRop_NotPyCallableEx)(PyValueBorrow fn)
{
    return _PyRop_NotPyCallableEx_inline(fn);
}

PYJIT_EXTERN(void)
_PyRop_RetireFailedHeldEx(_PyInterpreterFrame *frame, PyValue *fn, PyValue fo,
                          PyValue ko, const _PyIRWord *head)
{
    PyValue_XCLOSE(ko);
    PyValue_XCLOSE(fo);
    _PyRop_RetireFailedArgs(frame, fn, head);
}

PYJIT_EXTERN(int)
_PyRop_Poll(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site)
{
    _Py_CHECK_EMSCRIPTEN_SIGNALS_PERIODICALLY();
    QSBR_QUIESCENT_STATE(tstate);
    if (_Py_EvalBreakerHasEvents(tstate)) {
        return _PyRop_HandlePoll(tstate, frame, site);
    }
    return 0;
}

PYJIT_EXTERN(int)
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

PYJIT_EXTERN(bool)
(_PyRop_GeneratorFrame)(_PyInterpreterFrame *frame)
{
    return _PyRop_GeneratorFrame_inline(frame);
}

PYJIT_EXTERN(void)
(_PyRop_LeaveActivation)(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    _PyRop_LeaveActivation_inline(tstate, frame);
}

PYJIT_EXTERN(bool)
(_PyRop_RecursionClear)(PyThreadState *tstate)
{
    return _PyRop_RecursionClear_inline(tstate);
}

PYJIT_EXTERN(PyValue)
(_PyRop_CallType1)(PyValueBorrow arg)
{
    return _PyRop_CallType1_inline(arg);
}

PYJIT_EXTERN(PyValue)
(_PyRop_CallStr1)(PyValueBorrow arg)
{
    return _PyRop_CallStr1_inline(arg);
}

PYJIT_EXTERN(PyValue)
(_PyRop_CallTuple1)(PyValueBorrow arg)
{
    return _PyRop_CallTuple1_inline(arg);
}

_Py_ROP_CALL_NO_STACK_PROTECTOR PYJIT_EXTERN(PyValue)
_PyRop_CallBuiltinValues(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         PyValueBorrow fn, const _PyIRWord *head)
{
    assert(PyValue_IsObject(fn));
    _PyIRWord word = head[0];
    assert(!IR_IS_EX_WORD(word));
    int total = (int)IR_C(word);
    if (Py_UNLIKELY(total > IR_OPERANDS_PER_WORD)) {
        return _PyEval_call_vector(tstate, frame, head, fn);
    }
    PyCFunctionObject *func =
        (PyCFunctionObject *)_PyValue_AsKnownObjectBorrowPointer(fn);
    int flags = _PyCFunction_GET_RAW_FLAGS(func);
    const PyValue *slots = _PyFrame_Slots(frame);
    int first = 0;
    uint64_t fields = 0;
    _PyIRWord ops = 0;
    if (total > 0) {
        ops = head[1];
        fields = ops >> 16;
        if (!(word & IR_F_NO_SELF) &&
            PyValue_IsNull(slots[fields & IR_FIELD_MAX]))
        {
            first = 1;
            fields >>= 12;
        }
    }
    int n = total - first;
    assert(!(flags & (METH_O | METH_NOARGS)) || n == ((flags & METH_O) ? 1 : 0));
    if (flags & METH_VALUE) {
        _PyCFunctionValue meth = (_PyCFunctionValue)(void(*)(void))
                                 func->m_ml->ml_meth;
        if (n == 0) {
            PyValue result = meth(_PyCFunction_GET_SELF_VALUE((PyObject *)func),
                                  NULL, 0, NULL);
            _PyValue_ASSERT_RESULT(tstate, result);
            return result;
        }
        if (n == 1 && !((ops >> (9 + first)) & 1u)) {
            PyValue result = meth(_PyCFunction_GET_SELF_VALUE((PyObject *)func),
                                  &slots[fields & IR_FIELD_MAX], 1, NULL);
            _PyValue_ASSERT_RESULT(tstate, result);
            return result;
        }
        PyValue args_buf[IR_OPERANDS_PER_WORD];
        call_gather_fields(slots, fields, n, args_buf);
        PyValue result = meth(_PyCFunction_GET_SELF_VALUE((PyObject *)func),
                              args_buf, n, NULL);
        _PyValue_ASSERT_RESULT(tstate, result);
        return result;
    }
    PyValue args_buf[IR_OPERANDS_PER_WORD];
    const PyValue *args = NULL;
    if (n > 0) {
        call_gather_fields(slots, fields, n, args_buf);
        args = args_buf;
    }
    return _PyValue_CallAdapter(
        tstate, (PyObject *)func, func->vectorcall, args, (size_t)n, NULL);
}

_Py_ROP_CALL_NO_STACK_PROTECTOR PYJIT_EXTERN(PyValue)
_PyRop_CallClassValues(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       PyValueBorrow fn, const _PyIRWord *head)
{
    assert(PyValue_IsObject(fn));
    _PyIRWord word = head[0];
    assert(!IR_IS_EX_WORD(word));
    int total = (int)IR_C(word);
    if (Py_UNLIKELY(total > IR_OPERANDS_PER_WORD)) {
        return _PyEval_call_vector(tstate, frame, head, fn);
    }
    PyTypeObject *cls = (PyTypeObject *)_PyValue_AsKnownObjectBorrowPointer(fn);
    const PyValue *slots = _PyFrame_Slots(frame);
    int first = 0;
    uint64_t fields = 0;
    _PyIRWord ops = 0;
    if (total > 0) {
        ops = head[1];
        fields = ops >> 16;
        if (!(word & IR_F_NO_SELF) &&
            PyValue_IsNull(slots[fields & IR_FIELD_MAX]))
        {
            first = 1;
            fields >>= 12;
        }
    }
    int n = total - first;
    _Py_vectorcallvaluefunc value_call;
    memcpy(&value_call, &cls->tp_value_vectorcall, sizeof(value_call));
    if (value_call != NULL) {
        if (n == 0) {
            PyValue result = value_call(tstate, (PyObject *)cls, NULL, 0, NULL);
            _PyValue_ASSERT_RESULT(tstate, result);
            return result;
        }
        if (n == 1 && !((ops >> (9 + first)) & 1u)) {
            PyValue result = value_call(tstate, (PyObject *)cls,
                                        &slots[fields & IR_FIELD_MAX], 1, NULL);
            _PyValue_ASSERT_RESULT(tstate, result);
            return result;
        }
        PyValue args_buf[IR_OPERANDS_PER_WORD];
        call_gather_fields(slots, fields, n, args_buf);
        PyValue result = value_call(tstate, (PyObject *)cls, args_buf,
                                    (size_t)n, NULL);
        _PyValue_ASSERT_RESULT(tstate, result);
        return result;
    }
    PyValue args_buf[IR_OPERANDS_PER_WORD];
    const PyValue *args = NULL;
    if (n > 0) {
        call_gather_fields(slots, fields, n, args_buf);
        args = args_buf;
    }
    return _PyValue_CallAdapter(tstate, (PyObject *)cls, cls->tp_vectorcall,
                                args, (size_t)n, NULL);
}

_Py_ROP_CALL_NO_STACK_PROTECTOR PYJIT_EXTERN(PyValue)
_PyRop_CallDescriptorValues(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            PyValueBorrow fn, const _PyIRWord *head)
{
    assert(PyValue_IsObject(fn));
    _PyIRWord word = head[0];
    assert(!IR_IS_EX_WORD(word));
    int total = (int)IR_C(word);
    if (Py_UNLIKELY(total > IR_OPERANDS_PER_WORD)) {
        return _PyEval_call_vector(tstate, frame, head, fn);
    }
    assert(total > 0);
    const PyValue *slots = _PyFrame_Slots(frame);
    _PyIRWord ops = head[1];
    uint64_t fields = ops >> 16;
    PyValue self = slots[fields & IR_FIELD_MAX];
    int first = 0;
    if (!(word & IR_F_NO_SELF) && PyValue_IsNull(self)) {
        first = 1;
        fields >>= 12;
        self = slots[fields & IR_FIELD_MAX];
    }
    int n = total - first;
    PyMethodDescrObject *descr =
        (PyMethodDescrObject *)_PyValue_AsKnownObjectBorrowPointer(fn);
    int flags = _PyMethodDescr_GET_RAW_FLAGS(descr);
    assert(n > 0);
    assert(!(flags & (METH_O | METH_NOARGS)) || n == ((flags & METH_O) ? 2 : 1));
    assert(PyValue_TYPE(self) == descr->d_common.d_type);
    if (flags & METH_VALUE) {
        _PyCFunctionValue meth = (_PyCFunctionValue)(void(*)(void))
                                 descr->d_method->ml_meth;
        if (n == 1) {
            PyValue result = meth(PyValue_Borrow(self), NULL, 0, NULL);
            _PyValue_ASSERT_RESULT(tstate, result);
            return result;
        }
        if (n == 2 && !((ops >> (9 + first)) & 2u)) {
            PyValue result = meth(PyValue_Borrow(self),
                                  &slots[(fields >> 12) & IR_FIELD_MAX], 1, NULL);
            _PyValue_ASSERT_RESULT(tstate, result);
            return result;
        }
        PyValue args[IR_OPERANDS_PER_WORD - 1];
        args[0] = slots[(fields >> 12) & IR_FIELD_MAX];
        if (n > 2) {
            args[1] = slots[(fields >> 24) & IR_FIELD_MAX];
            if (n > 3) {
                args[2] = slots[(fields >> 36) & IR_FIELD_MAX];
            }
        }
        PyValue result = meth(PyValue_Borrow(self), args, n - 1, NULL);
        _PyValue_ASSERT_RESULT(tstate, result);
        return result;
    }
    PyValue args[IR_OPERANDS_PER_WORD];
    args[0] = self;
    if (n > 1) {
        args[1] = slots[(fields >> 12) & IR_FIELD_MAX];
        if (n > 2) {
            args[2] = slots[(fields >> 24) & IR_FIELD_MAX];
            if (n > 3) {
                args[3] = slots[(fields >> 36) & IR_FIELD_MAX];
            }
        }
    }
    return _PyValue_CallAdapter(
        tstate, (PyObject *)descr, descr->vectorcall, args, (size_t)n, NULL);
}

PYJIT_EXTERN(PyValue)
(_PyRop_CallCValue0)(void *meth, PyValueBorrow self)
{
    return _PyRop_CallCValue0_inline(meth, self);
}

PYJIT_EXTERN(PyValue)
(_PyRop_CallCValue1)(void *meth, PyValueBorrow self, PyValueBorrow a0)
{
    return _PyRop_CallCValue1_inline(meth, self, a0);
}

PYJIT_EXTERN(PyValue)
(_PyRop_CallCValue2)(void *meth, PyValueBorrow self, PyValueBorrow a0,
                     PyValueBorrow a1)
{
    return _PyRop_CallCValue2_inline(meth, self, a0, a1);
}

PYJIT_EXTERN(PyValue)
(_PyRop_CallCValue3)(void *meth, PyValueBorrow self, PyValueBorrow a0,
                     PyValueBorrow a1, PyValueBorrow a2)
{
    return _PyRop_CallCValue3_inline(meth, self, a0, a1, a2);
}

PYJIT_EXTERN(PyValue)
(_PyRop_CallCValue4)(void *meth, PyValueBorrow self, PyValueBorrow a0,
                     PyValueBorrow a1, PyValueBorrow a2, PyValueBorrow a3)
{
    return _PyRop_CallCValue4_inline(meth, self, a0, a1, a2, a3);
}

PYJIT_EXTERN(PyValue)
_PyRop_CallMethodDescrO(PyThreadState *tstate, void *meth,
                        PyValueBorrow self, PyValueBorrow arg)
{
    return (_PyEval_CallMethodDescriptorO)(
        tstate, (PyCFunction)(void(*)(void))meth, self, arg);
}

PYJIT_EXTERN(PyValue)
_PyRop_CallMethodDescrNoargs(PyThreadState *tstate, void *meth,
                             PyValueBorrow self)
{
    return (_PyEval_CallMethodDescriptorNoArgs)(
        tstate, (PyCFunction)(void(*)(void))meth, self);
}
