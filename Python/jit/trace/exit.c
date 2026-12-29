/*
 * Compiled trace exit handler (_PyTrace_Exit), dirty-home restoration,
 * refcount/dealloc runtime helpers, and test entry points (_PyTrace_TestEnter,
 * _PyTrace_TestArm, _PyTrace_TestDisarm).
 *
 * Backend exit stubs (Python/jit/backends/<arch>/trace.c) save registers into
 * _PyTraceExitState and transfer here to rebuild interpreter frames from exit
 * snapshots and materialize virtual frames (passes/vframe.c). Dirty homes
 * overwrite slots without closing old owners because GC polls exit first,
 * Python runs only after trace.Flush, and queued finalizers defer execution;
 * CONT exits hand off to eval.c after taking the frame's disturbed bit.
 */

#include "Python.h"
#include "pycore_ceval.h"           // _PyEvalActivation
#include "pycore_enumobject.h"      // enumobject
#include "pycore_finalizer_queue.h" // _PyValue_XCloseDraining()
#include "pycore_instruments.h"     // _PyIR_ObserveSwitchBranch()
#include "pycore_interpframe.h"     // _PyFrame_JitEntries()
#include "pycore_jit.h"
#include "pycore_list.h"            // _PyListIterObject
#include "pycore_pyerrors.h"        // _PyErr_GetRaisedException()
#include "pycore_pystate.h"         // _PyThreadState_GET()
#include "pycore_rop_rows.h"        // _PyRop_RetireFailedSrcs()
#include "pycore_tstate.h"          // _PyThreadStateImpl
#include "pycore_tuple.h"           // _PyTuple_ReplaceTakeValue()
#include "pycore_value.h"
#ifdef _PY_JIT_SUPPORTED
#include "pycore_ceval_jit.h"       // _PyEval_JitDispatch(), _PyEval_JitInterpret(), Py_MUSTTAIL
#endif
#include "manager.h"
#include "jit_trace.h"
#include "jit_ir.h"        // _PyTRACE_CONT_RETURNED
#include "jit_target.h"    // _PyTraceExitState


#ifdef _PY_JIT_SUPPORTED

static uint64_t
read_loc(const _PyCompiledTrace *trace, const _PyTraceExitState *state, _PyJitLoc loc)
{
    switch (loc.where) {
        case _PyJIT_LOC_GPR:
            return state->gpr[loc.reg];
        case _PyJIT_LOC_FPR:
            return state->fpr[loc.reg];
        case _PyJIT_LOC_SPILL:
            return state->spills[loc.spill];
        case _PyJIT_LOC_CONST:
            return trace->consts[loc.spill];
    }
    Py_UNREACHABLE();
}

/* The word that the home's value is in the interpreter, by its restore
 * action.  A double is PyValue_FromDouble()'s word, as arith.BoxFloat makes
 * it: inline for finite/infinite values, or for a NaN a freshly allocated
 * float object with an immortal _PyFloat_NaN fallback on OOM.  Restores
 * therefore never fail. */
static PyValue
home_word(const _PyTraceExitHome *home, uint64_t bits)
{
    switch (home->restore) {
        case _PyJIT_RESTORE_STORE:
            return (PyValue){bits};
        case _PyJIT_RESTORE_DUP:
            return PyValue_XDUP((PyValue){bits});
        case _PyJIT_RESTORE_INT:
            return _PyValue_FromIntScaled((int64_t)bits);
        case _PyJIT_RESTORE_INDEX:
            return PyValue_TagIndex((intptr_t)bits);
        case _PyJIT_RESTORE_BOOL:
            return PyValue_FromBool(bits != 0);
        case _PyJIT_RESTORE_DOUBLE: {
            double d;
            memcpy(&d, &bits, sizeof(d));
            return PyValue_FromDouble(d);
        }
    }
    Py_UNREACHABLE();
}

/* A virtual frame of an exit's stack (Python/jit/trace/passes/vframe.c): its frame
 * under prev, which the trace's guards gave room, with the function (an
 * owner it takes), then prev's links to it: prev waits at its call word,
 * the frame's result goes to its return slot and prev goes on at its return
 * head.  No allocation, no error, no Python. */
static _PyInterpreterFrame *
materialize(PyThreadState *tstate, _PyInterpreterFrame *prev, PyValue func,
            const _PyTraceExitFrame *f)
{
    assert(_PyThreadState_HasFrameSpace(tstate, _PyFrame_NumSlotsForCodeObject(f->exec->code)));
    _PyInterpreterFrame *frame = _PyFrame_Materialize(tstate, prev, func, f->exec);
    prev->instr_ptr = prev->ir_words + f->call_word;
    prev->return_slot = f->return_slot;
    prev->return_pc = f->complete ? IR_COMPLETE_HEAD : prev->ir_words + f->ret_word;
    return frame;
}

static inline int
frame_lltraced(const _PyInterpreterFrame *frame)
{
#ifdef Py_DEBUG
    return _PyFrame_HasLLTraceFull(frame);
#else
    (void)frame;
    return 0;
#endif
}

static const void *
resume_at(PyThreadState *tstate, _PyInterpreterFrame *frame, uint32_t word,
          _PyTraceExitState *state)
{
    _PyInstr *next = frame->ir_words + word;
    state->out_frame = frame;
    state->out_next = next;
    state->out_word = *next;
    const _PyCodeExec *exec = (const _PyCodeExec *)frame->ir_words - 1;
    const void *const *entries = exec->jit_entries;
    if (entries != NULL && !frame_lltraced(frame) &&
        (_Py_atomic_load_uint8_relaxed(&frame->flags) & _PyFRAME_F_DISTURBED) == 0 &&
        !_Py_eval_breaker_bit_is_set(tstate, _PY_EVAL_LOOP_SWITCH_BIT) &&
        !_PyObserver_FenceRequired(tstate, frame) &&
        _PyJitUnit_CanRejoin(exec->jit_unit, word))
    {
        return entries[word];
    }
    return (const void *)_PyEval_JitInterpret;
}

/* The word's frame goes on at its return_pc, as IR_REDIRECT(): after a
 * loop switch (the end_poll of a call that runs Python) the switch word,
 * which has no entry, so the evaluator dispatches it */
static const void *
redirect_to(_PyInterpreterFrame *frame, _PyTraceExitState *state)
{
    _PyInstr *next = frame->return_pc;
    state->out_frame = frame;
    state->out_next = next;
    state->out_word = *next;
    return (const void *)_PyEval_JitDispatch;
}

/* The frame's callee returned and its result waits in the discard slot: the
 * completion word runs it, from the call word at instr_ptr */
static const void *
complete_at(_PyInterpreterFrame *frame, _PyTraceExitState *state)
{
    _PyInstr *next = IR_COMPLETE_HEAD;
    state->out_frame = frame;
    state->out_next = next;
    state->out_word = *next;
    return (const void *)_PyEval_JitDispatch;
}

static const void *
raise_at(PyThreadState *tstate, _PyInterpreterFrame *frame, uint32_t origin, uint32_t entry,
         _PyTraceExitState *state)
{
    assert(PyErr_Occurred());
    _PyInstr *next = frame->ir_words + origin;
    state->out_frame = frame;
    state->out_next = next;
    state->out_word = *next;
    _PyEvalActivation *activation = ((_PyThreadStateImpl *)tstate)->eval_activation;
    activation->exit_next = next;
    activation->exit_entry = entry;
    return (const void *)_PyEval_JitProcessError;
}

/* The rest of the word from a continuation exit, in the innermost frame,
 * whose callers wait at their call words */
static const void *
run_continuation(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 const _PyCompiledTrace *trace, const _PyTraceExitInfo *info,
                 _PyTraceExitState *state)
{
    const _PyTraceExitCont *cont = info->cont;
    uint64_t index = cont->ncase, payload = 0, payload2 = 0;
    if (cont->start == _PyTRACE_CONT_RETURNED) {
        /* The case and payload that the call took, from the parts it left,
         * and the word it left at its out slot, a trace-owned region of the
         * trace's frame, which the exit has not left */
        uint64_t parts[_PyTRACE_NPARTS] = {0};
        for (int k = 0; k < _PyTRACE_NPARTS; k++) {
            if (cont->parts[k].where != _PyJIT_LOC_NONE) {
                parts[k] = read_loc(trace, state, cont->parts[k]);
            }
        }
        _PyTraceRet ret = {-1, 0};
        (void)_PyTrace_CallOutcome(cont->call_op, parts, &ret);
        index = (uint64_t)ret.index;
        payload = ret.payload;
        if (cont->out.where != _PyJIT_LOC_NONE) {
            payload2 = *(const uint64_t *)(uintptr_t)read_loc(trace, state, cont->out);
        }
    }
    else if (cont->payload.where != _PyJIT_LOC_NONE) {
        payload = read_loc(trace, state, cont->payload);
    }
    uint64_t values[_PyTRACE_MAX_CONT_VALUES];
    for (uint32_t i = 0; i < cont->nvalues; i++) {
        values[i] = read_loc(trace, state, cont->values[i]);
    }
    uint32_t next = 0, entry = 0;
    char why[256];
    int r = _PyTrace_EvalContinuation(tstate, frame, info->word, cont->handler, cont->block,
                                      cont->op, cont->start, index, payload, payload2,
                                      cont->index, values, cont->nvalues, &next, &entry, why,
                                      sizeof(why));
    switch (r) {
        case 0: {
            if (_PyCode_IsObserved(_PyFrame_GetCode(frame))) {
                _PyInstr *site = frame->ir_words + info->word;
                _PyInstr *dest = frame->ir_words + next;
                bool taken = next != info->word + (uint32_t)_PyIR_WordLength(*site);
                _PyIRObserverResult br = _PyIR_ObserveSwitchBranch(
                    tstate, frame, site, dest, taken);
                if (br.status < 0) {
                    uint32_t err_word = (uint32_t)(br.next - frame->ir_words);
                    return raise_at(tstate, frame, err_word,
                                    0 /* _PyIR_ERROR_INGRESS_RAISE, checkpoint 0 */,
                                    state);
                }
                next = (uint32_t)(br.next - frame->ir_words);
            }
            return resume_at(tstate, frame, next, state);
        }
        case 2:
            return raise_at(tstate, frame, next, entry, state);
        case 3:
            return redirect_to(frame, state);
        case 4:
            return complete_at(frame, state);
    }
    /* The compiler admits only continuations the evaluation mode runs to
     * the word's end; the word's effects cannot be undone */
    Py_FatalError(r == 1 ? "trace exit: a continuation restarted its word" : why);
}

/* Restore en->en_result on a cold trace exit when guard_escaped_enumerate_pairs
 * deferred synchronization for an unescaped temporary enumerate iterator over a
 * non-mutated list. */
static void
sync_unescaped_enumerate_result(const _PyCompiledTrace *trace,
                                _PyInterpreterFrame *root_frame)
{
    int slot = trace->enum_sync_slot;
    if (slot < 0) {
        return;
    }
    PyValueBorrow en_v = PyValue_Borrow(root_frame->slots[slot]);
    if (!PyValue_IsObject(en_v)) {
        return;
    }
    PyObject *en_obj = PyValue_AsKnownObjectBorrow(en_v);
    if (!Py_IS_TYPE(en_obj, &PyEnum_Type)) {
        return;
    }
    enumobject *en = (enumobject *)en_obj;
    if (en->en_longindex != NULL || en->en_sit == NULL ||
        !Py_IS_TYPE(en->en_sit, &PyListIter_Type))
    {
        return;
    }
    _PyListIterObject *li = (_PyListIterObject *)en->en_sit;
    if (li->it_seq == NULL || li->it_index <= 0 ||
        li->it_index > PyList_GET_SIZE(li->it_seq))
    {
        return;
    }
    PyObject *res = en->en_result;
    if (res == NULL || !PyTuple_CheckExact(res) ||
        PyTuple_GET_SIZE(res) != 2 || !_PyObject_IsUniquelyReferenced(res))
    {
        return;
    }
    PyValue v0 = PyValue_FromInt64((int64_t)(en->en_index - 1));
    if (PyValue_IsNull(v0)) {
        PyErr_Clear();
        return;
    }
    PyValue v1 = PyValue_DUP(
        PyValue_Borrow(((PyListObject *)li->it_seq)->ob_item[li->it_index - 1]));
    _PyTuple_ReplaceTakeValue(res, 0, v0);
    _PyTuple_ReplaceTakeValue(res, 1, v1);
    _PyTuple_RecycleAfterFill(res);
}

const void *
_PyTrace_Exit(PyThreadState *tstate, _PyInterpreterFrame *frame,
              _PyCompiledTrace *trace, uint32_t exit, _PyTraceExitState *state)
{
    /* Convert any deferred fast asyncgen-exhaustion handoff into a real
     * StopAsyncIteration before releasing values, draining finalizers, or
     * evaluating a continuation/raise exit. */
    _PyEval_MaterializeAsyncGenFastStop(tstate);
    /* Preserve any pending exception across dirty-home restoration (e.g. NaN
     * fallback), release closing, and finalizer draining so destructors cannot
     * clobber an active error such as MemoryError from a failing allocation. */
    PyObject *pending_exc = _PyErr_Occurred(tstate)
        ? _PyErr_GetRaisedException(tstate) : NULL;
    assert(exit < trace->nexits);
    _PyTraceExitInfo *info = &trace->exits[exit];
    info->count++;
    /* The snapshot's frames, the root (the trace's) first: the real ones,
     * which the trace pushed and linked, then the virtual ones, outermost
     * first, each built under its caller (materialize()) */
    assert(info->nframes >= 1 && info->nframes <= _PyTrace_MAX_DEPTH + 1);
    _PyInterpreterFrame *frames[_PyTrace_MAX_DEPTH + 1];
    PyValue funcs[_PyTrace_MAX_DEPTH + 1];
    frames[0] = frame;
    for (uint32_t h = 0; h < info->nhomes; h++) {
        const _PyTraceExitHome *home = &info->homes[h];
        if (home->slot == _PyTRACE_SLOT_FUNC) {
            funcs[home->frame] = home_word(home, read_loc(trace, state, home->loc));
        }
    }
    int materialized = 0;
    for (uint32_t i = 1; i < info->nframes; i++) {
        const _PyTraceExitFrame *f = &info->frames[i];
        if (f->exec != NULL) {
            frames[i] = materialize(tstate, frames[i - 1], funcs[i], f);
            materialized = 1;
            if (trace->base.tree != NULL) {
                trace->base.tree->mat_frames++;
            }
            continue;
        }
        frames[i] = (_PyInterpreterFrame *)(uintptr_t)read_loc(trace, state, f->frame);
        assert(frames[i]->previous == frames[i - 1]);
    }
    /* Each dirty home over its slot, whose old content is not closed: the
     * trace closed a dirty home's old owner, and a pushed or materialized
     * frame's slot holds NULL, its image's constant, or an owner the trace
     * moved out.  When multiple _PyJIT_RESTORE_DOUBLE homes alias the same
     * machine location and hold NaN, reuse the first boxed PyFloatObject so
     * `x is y` and `[x] == [y]` identity semantics are preserved. */
    for (uint32_t h = 0; h < info->nhomes; h++) {
        const _PyTraceExitHome *home = &info->homes[h];
        if (home->slot != _PyTRACE_SLOT_FUNC) {
            PyValue val;
            if (home->restore == _PyJIT_RESTORE_DOUBLE) {
                uint64_t bits = read_loc(trace, state, home->loc);
                double d;
                memcpy(&d, &bits, sizeof(d));
                if (isnan(d)) {
                    PyValue reused = PyValue_NULL;
                    for (uint32_t p = 0; p < h; p++) {
                        const _PyTraceExitHome *prev = &info->homes[p];
                        if (prev->slot != _PyTRACE_SLOT_FUNC &&
                            prev->restore == _PyJIT_RESTORE_DOUBLE &&
                            _PyJitLoc_Equal(prev->loc, home->loc))
                        {
                            reused = PyValue_DUP(
                                frames[prev->frame]->slots[prev->slot]);
                            break;
                        }
                    }
                    val = !PyValue_IsNull(reused)
                        ? reused
                        : PyValue_FromDouble(d);
                }
                else {
                    val = PyValue_FromDouble(d);
                }
            }
            else {
                val = home_word(home, read_loc(trace, state, home->loc));
            }
            frames[home->frame]->slots[home->slot] = val;
        }
    }
    if (info->sync_enum && trace->enum_sync_slot >= 0) {
        sync_unescaped_enumerate_result(trace, frames[0]);
    }
    /* The callers' instr_ptr, return_slot and return_pc are their call
     * words', which the trace's enter stored.  For a post-word close exit
     * (_PyJIT_SNAP_AT with recorded origin word), expose the completing word
     * as frame->instr_ptr during release/finalizer draining so __del__ sees
     * the true line and _Py_call_instrumentation_line observes the exact
     * prev -> next transition (including elided source-only lines like try:). */
    frame = frames[info->nframes - 1];
    _PyInstr *next = frame->ir_words + info->word;
    _PyInstr *prev_ip = next;
    if (info->kind == _PyJIT_SNAP_AT && info->raise_entry != 0) {
        uint32_t orig_w = info->raise_entry - 1;
        assert(orig_w < _PyFrame_Exec(frame)->nwords);
        prev_ip = frame->ir_words + orig_w;
    }
    frame->instr_ptr = prev_ip;
    tstate->current_frame = frame;
    /* Close pre-drain releases (remaining elements of a sunk container whose
     * close triggered this exit) without draining so every element of that
     * container closes before its queued finalizers run, matching tupledealloc. */
    assert(info->npre_releases <= info->nreleases);
    for (uint32_t r = 0; r < info->npre_releases; r++) {
        PyValue_XCLOSE((PyValue){read_loc(trace, state, info->releases[r])});
    }
    /* Drain anything queued by the exiting close (or a dropped payload via
     * _PyTrace_DropPayload()) BEFORE releasing remaining pending owners so
     * earlier finalizers observe later operands still alive. */
    _PyFinalizerQueue_DrainPending(tstate);
    for (uint32_t r = info->npre_releases; r < info->nreleases; r++) {
        _PyValue_XCloseDraining((PyValue){read_loc(trace, state, info->releases[r])});
    }
    if (pending_exc != NULL) {
        _PyErr_SetRaisedException(tstate, pending_exc);
    }
    bool observer_fence = _Py_eval_breaker_bit_is_set(tstate, _PY_EVAL_LOOP_SWITCH_BIT);
    if (!observer_fence) {
        for (uint32_t i = 0; i < info->nframes; i++) {
            if (_PyObserver_FenceRequired(tstate, frames[i])) {
                observer_fence = true;
                break;
            }
        }
    }
    if (!observer_fence || info->kind != _PyJIT_SNAP_AT) {
        frame->instr_ptr = next;
    }
    if (trace->stress_state != NULL) {
        /* exits: the next forced exit, 1 to 16 guards on (xorshift32);
         * deopt: this exit's guard is forced no more */
        uint32_t s = trace->stress_state->seed;
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        trace->stress_state->seed = s;
        trace->stress_state->countdown = 1 + (s & 15);
        trace->stress_state->taken[exit] = 1;
    }
    state->out_frame = frame;
    state->out_next = next;
    state->out_word = *next;
    _PyTraceManager *mgr = tstate->interp->ceval.trace;
    if (info->kind == _PyJIT_SNAP_CONT) {
        /* The rest of the word, then the method unit or evaluator; a
         * continuation exit has no side trace (it starts inside the word) */
        (void)_PyTrace_TreeExit(tstate->interp, trace);
        /* The template reads the homes, which a write through f_locals into
         * any frame of the stack has reached: every frame's bit is taken */
        for (uint32_t i = 0; i < info->nframes; i++) {
            (void)_PyFrame_TakeDisturbed(frames[i]);
        }
        return run_continuation(tstate, frame, trace, info, state);
    }
    if (info->kind == _PyJIT_SNAP_RAISE) {
        (void)_PyTrace_TreeExit(tstate->interp, trace);
        return raise_at(tstate, frame, info->word, info->raise_entry, state);
    }
    if (info->kind == _PyJIT_SNAP_COMPLETE) {
        (void)_PyTrace_TreeExit(tstate->interp, trace);
        return complete_at(frame, state);
    }
    if (_PyErr_Occurred(tstate)) {
        /* A fallible pre-word operation (such as obj.AllocTuple for
         * Build.Tuple or inlined *args packing) exited via a non-RAISE
         * snapshot with an active exception set. Propagate the exception at
         * info->word instead of resuming bytecode or entering a side trace.
         * Note: on _PyJIT_SNAP_AT snapshots, info->raise_entry stores
         * orig_w + 1 (not an error-ingress code), so pass 0. */
        (void)_PyTrace_TreeExit(tstate->interp, trace);
        uint32_t entry = (info->kind == _PyJIT_SNAP_AT) ? 0 : info->raise_entry;
        return raise_at(tstate, frame, info->word, entry, state);
    }
    if (observer_fence) {
        if (info->kind == _PyJIT_SNAP_AT && info->raise_entry != 0 &&
            _PyCode_IsObserved(_PyFrame_GetCode(frame)))
        {
            bool taken = next != prev_ip + _PyIR_WordLength(*prev_ip);
            _PyIRObserverResult br = _PyIR_ObserveSwitchBranch(
                tstate, frame, prev_ip, next, taken);
            if (br.status < 0) {
                (void)_PyTrace_TreeExit(tstate->interp, trace);
                uint32_t err_word = (uint32_t)(br.next - frame->ir_words);
                return raise_at(tstate, frame, err_word, 0, state);
            }
            if (br.status > 0) {
                next = br.next;
                state->out_next = next;
                state->out_word = *next;
            }
        }
        (void)_PyTrace_TreeExit(tstate->interp, trace);
        return resume_at(tstate, frame, (uint32_t)(next - frame->ir_words), state);
    }
    if (info->link != NULL) {
        /* Linked exits stay in compiled trace code (into a side trace or back
         * to the root).  However, a linked exit that materialized virtual
         * frame(s) paid full C-exit and frame-materialization cost and must
         * still advance tree retirement accounting so materializing root/side
         * cycles cannot evade thrash detection indefinitely. */
        assert(info->side_state == _PyTRACE_SIDE_LINKED);
        _PyTrace_NoteExitLinked(mgr);
        if (materialized) {
            if (_PyTrace_TreeMaterializedExit(tstate->interp, trace)) {
                return resume_at(tstate, frame, info->word, state);
            }
        }
        state->out_frame = frames[0];
        return info->link;
    }
    /* A hot exit records its side trace from the word, in the observing
     * evaluator (which resumes in frames[nframes - 1]) */
    if (info->side_state == _PyTRACE_SIDE_COUNTING &&
        info->side_count > 0 && --info->side_count == 0 &&
        _PyTrace_SideHot(tstate, frames, info->nframes, trace, exit)) {
        return (const void *)_PyEval_EnterObserving;
    }
    if (info->nframes > 1) {
        _PyTrace_NoteSideInlined(mgr);
    }
    int unlinked = _PyTrace_TreeExit(tstate->interp, trace);
    const void *dest = resume_at(tstate, frame, info->word, state);
    if (!unlinked &&
        dest != (const void *)_PyEval_JitInterpret &&
        dest != (const void *)_PyEval_JitDispatch &&
        _PyTracePolicy_CanLinkMethodExit(mgr, trace, info))
    {
        _PyCodeExec *exec = (_PyCodeExec *)frame->ir_words - 1;
        _PyTraceTarget_LinkMethodExit(mgr, trace, exit, exec, dest);
        if (info->fast_link.size > 0) {
            if (trace->base.tree != NULL) {
                trace->base.tree->method_links++;
            }
            _PyTrace_AccountExitCode(mgr, trace, info->fast_link.size);
            _PyTracePolicy_OnMethodExitLinked(mgr, trace, exit);
        }
    }
    return dest;
}

static inline int
trace_close_needs_exit(PyThreadState *tstate)
{
    if (_PyFinalizerQueue_Pending(tstate) ||
        _Py_eval_breaker_bit_is_set(tstate, _PY_EVAL_LOOP_SWITCH_BIT)) {
        return 1;
    }
    return _PyObserver_FenceRequired(tstate, tstate->current_frame) ? 1 : 0;
}

int
_PyTrace_Dealloc(PyObject *op)
{
    _Py_Dealloc(op);
    return trace_close_needs_exit(_PyThreadState_GET());
}

void
_PyTrace_DropPayload(int64_t index, uint64_t payload, uint32_t owned)
{
    if (index >= 0 && index < 32 && (owned >> index & 1)) {
        PyValue_XCLOSE((PyValue){payload});
    }
}

void
_PyTrace_DropCall(uint64_t r0, uint64_t r1, const uint64_t *area, uint32_t op, uint32_t owned)
{
    uint64_t parts[_PyTRACE_NPARTS] = {r0, r1, area[0], area[1], area[2], 0};
    _PyTraceRet ret;
    if (_PyTrace_CallOutcome((int)op, parts, &ret) == 0) {
        _PyTrace_DropPayload(ret.index, ret.payload, owned);
    }
}

uint64_t
_PyTrace_RefDup(uint64_t word)
{
    PyValue v = {word};
    (void)PyValue_XDUP(v);
    return word;
}

int
_PyTrace_RefClose(uint64_t word)
{
    PyValue_XCLOSE((PyValue){word});
    return trace_close_needs_exit(_PyThreadState_GET());
}

void
_PyJit_DeallocAndDrain(PyThreadState *tstate, PyObject *op)
{
    if (_PyTrace_Dealloc(op)) {
        _PyFinalizerQueue_DrainPending(tstate);
    }
}

void
_PyJit_DeallocNoDrain(PyThreadState *Py_UNUSED(tstate), PyObject *op)
{
    (void)_PyTrace_Dealloc(op);
}

#ifdef Py_REF_DEBUG
void
_PyJit_RefCloseAndDrain(PyThreadState *tstate, uint64_t word)
{
    if (_PyTrace_RefClose(word)) {
        _PyFinalizerQueue_DrainPending(tstate);
    }
}

void
_PyJit_RefCloseNoDrain(PyThreadState *Py_UNUSED(tstate), uint64_t word)
{
    (void)_PyTrace_RefClose(word);
}
#endif

void
_PyJit_DrainFinalizers(PyThreadState *tstate)
{
    _PyFinalizerQueue_DrainPending(tstate);
}

uint64_t
_PyTrace_HomeWord(const PyValue *home)
{
    return home->bits;
}

uint64_t
_PyTrace_TakeHomeWord(_PyInterpreterFrame *frame, PyValue *home)
{
    return _PyFrame_TakeHome(frame, home).bits;
}

void
_PyTrace_RetireFailed(_PyInterpreterFrame *frame, const uint32_t *slots, const uint8_t *local,
                      int n)
{
    assert(n <= _PY_ROP_MAX_SRCS);
    _PyRopSrcs s = {.frame = frame, .n = (uint8_t)n};
    for (int i = 0; i < n; i++) {
        s.local[i] = local[i];
        s.home[i] = &frame->slots[slots[i]];
    }
    _PyRop_RetireFailedSrcs(&s);
}

void
_PyTrace_WriteHomeWord(_PyInterpreterFrame *frame, PyValue *home, uint64_t word)
{
    _PyFrame_WriteHome(frame, home, (PyValue){word});
}

uint64_t
_PyTrace_ObjectOfWord(uint64_t word)
{
    return (uint64_t)(uintptr_t)PyValue_AsKnownObjectBorrow(PyValue_Borrow((PyValue){word}));
}

uint64_t
_PyTrace_OwnedObjectOfWord(uint64_t word)
{
    PyValue owner = (PyValue){word};
    if (PyValue_IsNull(owner)) {
        return 0;
    }
    return (uint64_t)(uintptr_t)_PyValue_ObjectOwnerSteal(owner);
}

/* ---- Test entry ---- */

Py_IR_TAIL_CC PyValue _PyTrace_TestEnter(Py_IR_TAIL_PARAMS);

static void
test_restore_armed(_PyTraceTestArmed *armed, int must_succeed)
{
    if (armed->gate_slot != NULL) {
        if (must_succeed) {
            _PyJitTarget_UnlinkOsrSite(armed->jump_slot, armed->gate_slot, &armed->saved);
        }
        else {
            (void)_PyJitTarget_TryUnlinkOsrSite(armed->jump_slot, armed->gate_slot, &armed->saved);
        }
    }
    else {
        if (must_succeed) {
            _PyJitTarget_RestorePatch(armed->entry_code, &armed->saved);
        }
        else {
            (void)_PyJitTarget_TryRestorePatch(armed->entry_code, &armed->saved);
        }
    }
}

Py_IR_TAIL_CC PyValue
_PyTrace_TestEnter(Py_IR_TAIL_PARAMS)
{
    _PyTraceManager *mgr = tstate->interp->ceval.trace;
    assert(mgr != NULL);
    _PyTraceTestArmed *armed = _PyTrace_TestArmed(mgr);
    test_restore_armed(armed, 1);
    armed->entered = 1;
    if (tstate->interp->ceval.jit_config.jit == 0) {
        /* JIT off: the exits go to the evaluator */
        _PyJit_Retire((_PyCodeExec *)frame->ir_words - 1);
    }
    _PyIRTailFn entry = (_PyIRTailFn)(uintptr_t)armed->trace->base.entry;
    Py_MUSTTAIL return entry(tstate, frame, next_instr, ir_word);
}

int
_PyTrace_TestArm(_PyCompiledTrace *trace, _PyJitUnit *unit, uint32_t jump)
{
    _PyTraceManager *mgr = _PyInterpreterState_GET()->ceval.trace;
    if (mgr == NULL) {
        return -1;
    }
    _PyTraceTestArmed *armed = _PyTrace_TestArmed(mgr);
    if (armed->armed || jump >= unit->nwords || unit->entries[jump] == NULL) {
        return -1;
    }
    void *jump_slot = NULL;
    void *gate_slot = NULL;
    void *tramp = NULL;
    for (uint32_t k = 0; k < unit->nsites; k++) {
        if (unit->sites[k].slot != NULL &&
            unit->sites[k].slot->word == jump &&
            unit->sites[k].gate != NULL &&
            unit->sites[k].trampoline != NULL &&
            unit->sites[k].jump != NULL) {
            jump_slot = unit->sites[k].jump;
            gate_slot = unit->sites[k].gate;
            tramp = unit->sites[k].trampoline;
            break;
        }
    }
    if (gate_slot != NULL) {
        if (_PyJitTarget_SaveOsrSite(jump_slot, gate_slot, &armed->saved) < 0 ||
            _PyJitTarget_LinkOsrSite(jump_slot, gate_slot, tramp,
                                     (const void *)_PyTrace_TestEnter) < 0) {
            return -1;
        }
        armed->entry_code = NULL;
        armed->jump_slot = jump_slot;
        armed->gate_slot = gate_slot;
    }
    else {
        void *entry_code = (void *)(uintptr_t)unit->entries[jump];
        if (_PyJitTarget_ArmTestEntry(entry_code,
                                      (const void *)_PyTrace_TestEnter,
                                      &armed->saved) < 0) {
            return -1;
        }
        armed->entry_code = entry_code;
        armed->jump_slot = NULL;
        armed->gate_slot = NULL;
    }
    armed->trace = trace;
    armed->armed = 1;
    armed->entered = 0;
    return 0;
}

int
_PyTrace_TestDisarm(void)
{
    _PyTraceManager *mgr = _PyInterpreterState_GET()->ceval.trace;
    if (mgr == NULL) {
        return 0;
    }
    _PyTraceTestArmed *armed = _PyTrace_TestArmed(mgr);
    int entered = armed->entered;
    if (armed->armed && !entered) {
        test_restore_armed(armed, 0);
    }
    armed->entry_code = NULL;
    armed->jump_slot = NULL;
    armed->gate_slot = NULL;
    armed->trace = NULL;
    armed->armed = 0;
    armed->entered = 0;
    return entered;
}

#endif  /* _PY_JIT_SUPPORTED */
