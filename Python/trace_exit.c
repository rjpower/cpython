/* A compiled trace's exits, its stress modes and its test entry
 * (Include/internal/pycore_trace.h; pyjit/design/jit.md 6.5, 6.10).
 *
 * An exit's handler (Python/trace_x64.c) saves the trace's registers and
 * calls _PyTrace_Exit(), which turns the values of the exit's snapshot into
 * the interpreter state of the word the exit resumes at.
 *
 * The dirty homes: a home the trace writes stays in its value's register or
 * spill slot until an exit stores it; meanwhile the frame's slot still holds
 * the old owner, which the trace has already closed.  That is sound because
 * nothing reads the homes in that window: the collector runs only at polls
 * (jit.md 2.8), which exit first, Python runs only after trace.Flush, and a
 * deallocator reads no home and runs no Python.  What a deallocation would
 * run goes to the finalizer queue, whose pushes from a release never run
 * their entry, even when the queue cannot grow (Python/finalizer_queue.c),
 * so _PyTrace_Dealloc() can test the queue after the deallocation.  The exit stores every dirty home over its
 * slot without closing what the slot held; a committed home (stored by a
 * trace.Flush since its last write) is not stored again, so that a write
 * through f_locals during a call stays.
 *
 * A continuation exit (CONT) then runs the rest of the word's template in
 * the evaluation mode and resumes where the template leaves: the next word,
 * a target, the frame's return_pc, or the error routine at a raise.  The
 * frame's disturbed bit is taken first: the template reads the homes. */

#include "Python.h"
#include "pycore_ceval.h"           // _PyEvalActivation
#include "pycore_finalizer_queue.h" // _PyValue_XCloseDraining()
#include "pycore_interpframe.h"     // _PyFrame_JitEntries()
#include "pycore_jit.h"
#include "pycore_pystate.h"         // _PyThreadState_GET()
#include "pycore_rop_rows.h"        // _PyRop_RetireFailedSrcs()
#include "pycore_trace.h"
#include "pycore_trace_ir.h"        // _PyTRACE_CONT_RETURNED
#include "pycore_trace_target.h"    // _PyTraceExitState
#include "pycore_tstate.h"          // _PyThreadStateImpl
#include "pycore_value.h"


#ifdef _PY_JIT_SUPPORTED

#include "ceval_tail.h"             // _PyEval_JitDispatch()

#ifndef Py_MUSTTAIL
#  define Py_MUSTTAIL __attribute__((musttail))
#endif

static uint64_t
read_loc(const _PyCompiledTrace *trace, const _PyTraceExitState *state, _PyTraceLoc loc)
{
    switch (loc.where) {
        case _PyTRACE_LOC_GPR:
            return state->gpr[loc.reg];
        case _PyTRACE_LOC_FPR:
            return state->fpr[loc.reg];
        case _PyTRACE_LOC_SPILL:
            return state->spills[loc.spill];
        case _PyTRACE_LOC_CONST:
            return trace->consts[loc.spill];
    }
    Py_UNREACHABLE();
}

/* The word that the home's value is in the interpreter, by its restore
 * action.  A double is PyValue_FromDouble's word, as leaf.box_float makes
 * it: inline, or for a NaN an immortal float.  No restore allocates or
 * fails. */
static PyValue
home_word(const _PyTraceExitHome *home, uint64_t bits)
{
    switch (home->restore) {
        case _PyTRACE_RESTORE_STORE:
            return (PyValue){bits};
        case _PyTRACE_RESTORE_DUP:
            return PyValue_XDUP((PyValue){bits});
        case _PyTRACE_RESTORE_INT:
            return _PyValue_FromIntScaled((int64_t)bits);
        case _PyTRACE_RESTORE_INDEX:
            return PyValue_TagIndex((intptr_t)bits);
        case _PyTRACE_RESTORE_BOOL:
            return PyValue_FromBool(bits != 0);
        case _PyTRACE_RESTORE_DOUBLE: {
            double d;
            memcpy(&d, &bits, sizeof(d));
            return PyValue_FromDouble(d);
        }
    }
    Py_UNREACHABLE();
}

/* A virtual frame of an exit's stack (Python/trace_vframe.c): its frame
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

static const void *
resume_at(PyThreadState *tstate, _PyInterpreterFrame *frame, uint32_t word,
          _PyTraceExitState *state)
{
    _PyInstr *next = frame->ir_words + word;
    state->out_frame = frame;
    state->out_next = next;
    state->out_word = *next;
    const void *const *entries = _PyFrame_JitEntries(frame);
    if (entries != NULL && entries[word] != NULL) {
        return entries[word];
    }
    return (const void *)_PyEval_JitDispatch;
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
            if (cont->parts[k].where != _PyTRACE_LOC_NONE) {
                parts[k] = read_loc(trace, state, cont->parts[k]);
            }
        }
        _PyTraceRet ret = {-1, 0};
        (void)_PyTrace_CallOutcome(cont->call_op, parts, &ret);
        index = (uint64_t)ret.index;
        payload = ret.payload;
        if (cont->out.where != _PyTRACE_LOC_NONE) {
            payload2 = *(const uint64_t *)(uintptr_t)read_loc(trace, state, cont->out);
        }
    }
    else if (cont->payload.where != _PyTRACE_LOC_NONE) {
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
        case 0:
            return resume_at(tstate, frame, next, state);
        case 2:
            return raise_at(tstate, frame, next, entry, state);
        case 3:
            return redirect_to(frame, state);
    }
    /* The compiler admits only continuations the evaluation mode runs to
     * the word's end; the word's effects cannot be undone */
    Py_FatalError(r == 1 ? "trace exit: a continuation restarted its word" : why);
}

/* The exit's link step (jit.md 6.11): the trace that the exit goes on in
 * once the homes are in memory, whose start reloads them, or NULL.  A
 * compiled transfer at a patched stub would replace this step and the
 * handler's path to it; the tree logic sets only info->link. */
static inline const void *
link_step(const _PyTraceExitInfo *info)
{
    return info->link;
}

const void *
_PyTrace_Exit(PyThreadState *tstate, _PyInterpreterFrame *frame,
              _PyCompiledTrace *trace, uint32_t exit, _PyTraceExitState *state)
{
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
    for (uint32_t i = 1; i < info->nframes; i++) {
        const _PyTraceExitFrame *f = &info->frames[i];
        if (f->exec != NULL) {
            frames[i] = materialize(tstate, frames[i - 1], funcs[i], f);
            continue;
        }
        frames[i] = (_PyInterpreterFrame *)(uintptr_t)read_loc(trace, state, f->frame);
        assert(frames[i]->previous == frames[i - 1]);
    }
    /* Each dirty home over its slot, whose old content is not closed: the
     * trace closed a dirty home's old owner, and a pushed or materialized
     * frame's slot holds NULL, its image's constant, or an owner the trace
     * moved out */
    for (uint32_t h = 0; h < info->nhomes; h++) {
        const _PyTraceExitHome *home = &info->homes[h];
        if (home->slot != _PyTRACE_SLOT_FUNC) {
            frames[home->frame]->slots[home->slot] =
                home_word(home, read_loc(trace, state, home->loc));
        }
    }
    /* The callers' instr_ptr, return_slot and return_pc are their call
     * words', which the trace's enter stored */
    frame = frames[info->nframes - 1];
    _PyInstr *next = frame->ir_words + info->word;
    frame->instr_ptr = next;
    tstate->current_frame = frame;
    for (uint32_t r = 0; r < info->nreleases; r++) {
        _PyValue_XCloseDraining((PyValue){read_loc(trace, state, info->releases[r])});
    }
    /* What a dropped payload queued (_PyTrace_DropPayload()) */
    _PyFinalizerQueue_DrainPending(tstate);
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
    if (info->kind == _PyTRACE_SNAP_CONT) {
        /* The rest of the word, then the interpreter's copy; a continuation
         * exit has no side trace (it starts inside the word) */
        mgr->exits_to_copy++;
        if (mgr->mode == _PyTRACE_ON && trace->base.tree != NULL) {
            (void)_PyTrace_TreeExit(tstate->interp, (_PyCompiledTrace *)trace->base.tree);
        }
        /* The template reads the homes, which a write through f_locals into
         * any frame of the stack has reached: every frame's bit is taken */
        for (uint32_t i = 0; i < info->nframes; i++) {
            (void)_PyFrame_TakeDisturbed(frames[i]);
        }
        return run_continuation(tstate, frame, trace, info, state);
    }
    if (info->kind == _PyTRACE_SNAP_RAISE) {
        mgr->exits_to_copy++;
        if (mgr->mode == _PyTRACE_ON && trace->base.tree != NULL) {
            (void)_PyTrace_TreeExit(tstate->interp, (_PyCompiledTrace *)trace->base.tree);
        }
        return raise_at(tstate, frame, info->word, info->raise_entry, state);
    }
    if (info->kind == _PyTRACE_SNAP_COMPLETE) {
        mgr->exits_to_copy++;
        if (mgr->mode == _PyTRACE_ON && trace->base.tree != NULL) {
            (void)_PyTrace_TreeExit(tstate->interp, (_PyCompiledTrace *)trace->base.tree);
        }
        return complete_at(frame, state);
    }
    const void *link = link_step(info);
    if (link != NULL) {
        /* Linked exits stay in compiled trace code (into a side trace or back
         * to the root) and do not charge thrash — including virtual-frame
         * inlined side traces (e.g. richards' schedule() -> isTaskHoldingOrWaiting()),
         * whose code growth is governed by per-tree/global side and byte budgets. */
        mgr->exits_linked++;
        state->out_frame = frames[0];
        return link;
    }
    /* A hot exit records its side trace from the word, in the observing
     * evaluator (which resumes in frames[nframes - 1]) */
    if (info->side_count > 0 && --info->side_count == 0 &&
        _PyTrace_SideHot(tstate, frames, info->nframes, trace, exit)) {
        return (const void *)_PyEval_EnterObserving;
    }
    if (info->nframes > 1) {
        mgr->side_inlined++;
    }
    mgr->exits_to_copy++;
    if (mgr->mode == _PyTRACE_ON && trace->base.tree != NULL) {
        (void)_PyTrace_TreeExit(tstate->interp, (_PyCompiledTrace *)trace->base.tree);
    }
    return resume_at(tstate, frame, info->word, state);
}

int
_PyTrace_Dealloc(PyObject *op)
{
    _Py_Dealloc(op);
    return _PyFinalizerQueue_Pending(_PyThreadState_GET());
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
    return _PyFinalizerQueue_Pending(_PyThreadState_GET());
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

/* ---- Test entry --------------------------------------------------------- */

#define ENDBR64_SIZE 4
#define JMP_SIZE 5

static struct {
    _PyCompiledTrace *trace;
    uint8_t *at;                    // the patched bytes of the copy
    uint8_t saved[JMP_SIZE];
    uint8_t *gate;                  // M8 OSR gate (NULL for copy-and-patch)
    uint8_t saved_gate[JMP_SIZE];
    int entered;
} armed;

Py_IR_TAIL_CC PyValue _PyTrace_TestEnter(Py_IR_TAIL_PARAMS);

Py_IR_TAIL_CC PyValue
_PyTrace_TestEnter(Py_IR_TAIL_PARAMS)
{
    if (armed.gate != NULL &&
        _PyJitMemory_Patch(armed.gate, armed.saved_gate, JMP_SIZE) < 0) {
        Py_FatalError("trace test entry: the M8 gate cannot be restored");
    }
    if (_PyJitMemory_Patch(armed.at, armed.saved, JMP_SIZE) < 0) {
        Py_FatalError("trace test entry: the copy cannot be restored");
    }
    armed.entered = 1;
    if (tstate->interp->ceval.jit == 0) {
        /* JIT off: the exits go to the evaluator */
        _PyJit_Retire((_PyCodeExec *)frame->ir_words - 1);
    }
    _PyIRTailFn entry = (_PyIRTailFn)armed.trace->base.entry;
    Py_MUSTTAIL return entry(tstate, frame, next_instr, ir_word);
}

int
_PyTrace_TestArm(_PyCompiledTrace *trace, _PyJitUnit *unit, uint32_t jump)
{
    if (armed.at != NULL || jump >= unit->nwords || unit->entries[jump] == NULL) {
        return -1;
    }
    uint8_t *at = (uint8_t *)unit->entries[jump] + ENDBR64_SIZE;
    uint8_t *gate = NULL;
    uint8_t *tramp = NULL;
    if (unit->tier == _PyJIT_TIER_METHOD) {
        for (uint32_t k = 0; k < unit->nsites; k++) {
            if (unit->sites[k].slot != NULL &&
                unit->sites[k].slot->word == jump &&
                unit->sites[k].gate != NULL &&
                unit->sites[k].trampoline != NULL &&
                unit->sites[k].jump != NULL) {
                at = unit->sites[k].jump - 1;
                gate = unit->sites[k].gate;
                tramp = unit->sites[k].trampoline;
                break;
            }
        }
    }
    int64_t rel = (int64_t)((uintptr_t)_PyTrace_TestEnter - (uintptr_t)(at + JMP_SIZE));
    if (rel != (int32_t)rel) {
        return -1;
    }
    uint8_t jmp[JMP_SIZE] = {0xE9};
    int32_t rel32 = (int32_t)rel;
    memcpy(jmp + 1, &rel32, sizeof(rel32));
    memcpy(armed.saved, at, JMP_SIZE);
    if (_PyJitMemory_Patch(at, jmp, JMP_SIZE) < 0) {
        return -1;
    }
    if (gate != NULL) {
        int64_t grel = (int64_t)((uintptr_t)tramp - (uintptr_t)(gate + JMP_SIZE));
        if (grel != (int32_t)grel) {
            (void)_PyJitMemory_Patch(at, armed.saved, JMP_SIZE);
            return -1;
        }
        uint8_t gjmp[JMP_SIZE] = {0xE9};
        int32_t grel32 = (int32_t)grel;
        memcpy(gjmp + 1, &grel32, sizeof(grel32));
        memcpy(armed.saved_gate, gate, JMP_SIZE);
        if (_PyJitMemory_Patch(gate, gjmp, JMP_SIZE) < 0) {
            (void)_PyJitMemory_Patch(at, armed.saved, JMP_SIZE);
            return -1;
        }
    }
    armed.trace = trace;
    armed.at = at;
    armed.gate = gate;
    armed.entered = 0;
    return 0;
}

int
_PyTrace_TestDisarm(void)
{
    int entered = armed.entered;
    if (armed.at != NULL && !entered) {
        if (armed.gate != NULL) {
            (void)_PyJitMemory_Patch(armed.gate, armed.saved_gate, JMP_SIZE);
        }
        (void)_PyJitMemory_Patch(armed.at, armed.saved, JMP_SIZE);
    }
    armed.at = NULL;
    armed.gate = NULL;
    armed.trace = NULL;
    armed.entered = 0;
    return entered;
}

#endif  /* _PY_JIT_SUPPORTED */
