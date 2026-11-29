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
 * deallocator reads no home.  trace.Flush is not lowered, so the verifier
 * refuses a call of a row that runs Python or polls (_PyTraceIR_Verify()).
 * The exit stores every dirty home over its slot without closing what the
 * slot held. */

#include "Python.h"
#include "pycore_ceval.h"           // _PyEvalActivation
#include "pycore_finalizer_queue.h" // _PyValue_XCloseDraining()
#include "pycore_initconfig.h"      // _Py_get_xoption(), _Py_GetEnv()
#include "pycore_interpframe.h"     // _PyFrame_JitEntries()
#include "pycore_jit.h"
#include "pycore_pystate.h"         // _PyThreadState_GET()
#include "pycore_trace.h"
#include "pycore_tstate.h"          // _PyThreadStateImpl
#include "pycore_value.h"

#include <wchar.h>                  // wcscmp()

/* -X trace, else PYTHON_TRACE, as the trace manager reads them
 * (Python/trace_manager.c) */
_PyTraceStress
_PyTrace_StressMode(void)
{
    static int mode = -1;
    if (mode >= 0) {
        return (_PyTraceStress)mode;
    }
    mode = _PyTRACE_STRESS_OFF;
    const PyConfig *config = &_PyInterpreterState_GET()->config;
    const wchar_t *option = _Py_get_xoption(&config->xoptions, L"trace");
    if (option != NULL) {
        const wchar_t *sep = wcschr(option, L'=');
        if (sep != NULL && wcscmp(sep + 1, L"exits") == 0) {
            mode = _PyTRACE_STRESS_EXITS;
        }
        else if (sep != NULL && wcscmp(sep + 1, L"deopt") == 0) {
            mode = _PyTRACE_STRESS_DEOPT;
        }
        return (_PyTraceStress)mode;
    }
    const char *value = _Py_GetEnv(config->use_environment, "PYTHON_TRACE");
    if (value != NULL && strcmp(value, "exits") == 0) {
        mode = _PyTRACE_STRESS_EXITS;
    }
    else if (value != NULL && strcmp(value, "deopt") == 0) {
        mode = _PyTRACE_STRESS_DEOPT;
    }
    return (_PyTraceStress)mode;
}

#ifdef _PY_JIT_SUPPORTED

#include "ceval_tail.h"             // _PyEval_JitDispatch()

#ifndef Py_MUSTTAIL
#  define Py_MUSTTAIL __attribute__((musttail))
#endif

static uint64_t
read_loc(const _PyTraceExitState *state, _PyTraceLoc loc)
{
    switch (loc.where) {
        case _PyTRACE_LOC_GPR:
            return state->gpr[loc.reg];
        case _PyTRACE_LOC_XMM:
            return state->xmm[loc.reg];
        case _PyTRACE_LOC_SPILL:
            return state->spills[loc.spill];
    }
    Py_UNREACHABLE();
}

/* The word that the home's value is in the interpreter: a double as the
 * float rows write it (PyValue_FromDouble(): inline, or a box for NaN) */
static PyValue
home_word(const _PyTraceExitHome *home, uint64_t bits)
{
    switch (home->rep) {
        case _PyTRACE_REP_WORD: {
            PyValue v = {bits};
            return home->own == _PyTRACE_OWN_BORROWED ? PyValue_XDUP(v) : v;
        }
        case _PyTRACE_REP_SCALED:
            return _PyValue_FromIntScaled((int64_t)bits);
        case _PyTRACE_REP_SIZE:
            return PyValue_TagIndex((intptr_t)bits);
        case _PyTRACE_REP_BOOL:
            return PyValue_FromBool(bits != 0);
        case _PyTRACE_REP_F64: {
            double d;
            memcpy(&d, &bits, sizeof(d));
            PyValue v;
            if (_PyValue_FloatWord(d, &v)) {
                return v;
            }
            /* The exit cannot fail: the interpreter state it writes is the
             * only state there is */
            PyObject *exc = PyErr_GetRaisedException();
            v = _PyValue_BoxDouble(d);
            if (PyValue_IsNull(v)) {
                Py_FatalError("trace exit: no memory to box a NaN");
            }
            PyErr_SetRaisedException(exc);
            return v;
        }
    }
    Py_UNREACHABLE();
}

const void *
_PyTrace_Exit(PyThreadState *tstate, _PyInterpreterFrame *frame,
              _PyCompiledTrace *trace, uint32_t exit, _PyTraceExitState *state)
{
    assert(exit < trace->nexits);
    _PyTraceExitInfo *info = &trace->exits[exit];
    info->count++;
    for (uint32_t h = 0; h < info->nhomes; h++) {
        const _PyTraceExitHome *home = &info->homes[h];
        frame->base[home->slot] = home_word(home, read_loc(state, home->loc));
    }
    _PyInstr *next = frame->ir_words + info->word;
    frame->instr_ptr = next;
    tstate->current_frame = frame;
    for (uint32_t r = 0; r < info->nreleases; r++) {
        _PyValue_XCloseDraining((PyValue){read_loc(state, info->releases[r])});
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
    if (info->kind == _PyTRACE_SNAP_RAISE) {
        assert(PyErr_Occurred());
        _PyEvalActivation *activation = ((_PyThreadStateImpl *)tstate)->eval_activation;
        activation->exit_next = next;
        activation->exit_entry = info->raise_entry;
        return (const void *)_PyEval_JitProcessError;
    }
    const void *const *entries = _PyFrame_JitEntries(frame);
    if (entries != NULL) {
        return entries[info->word];
    }
    return (const void *)_PyEval_JitDispatch;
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
_PyTrace_RefDup(uint64_t word)
{
    PyValue v = {word};
    (void)PyValue_XDUP(v);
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
_PyTrace_WriteHomeWord(_PyInterpreterFrame *frame, PyValue *home, uint64_t word)
{
    _PyFrame_WriteHome(frame, home, (PyValue){word});
}

uint64_t
_PyTrace_ObjectOfWord(uint64_t word)
{
    return (uint64_t)(uintptr_t)PyValue_AsKnownObjectBorrow(PyValue_Borrow((PyValue){word}));
}

/* ---- Test entry --------------------------------------------------------- */

#define ENDBR64_SIZE 4
#define JMP_SIZE 5

static struct {
    _PyCompiledTrace *trace;
    uint8_t *at;                    // the patched bytes of the copy
    uint8_t saved[JMP_SIZE];
    int entered;
} armed;

Py_IR_TAIL_CC PyValue _PyTrace_TestEnter(Py_IR_TAIL_PARAMS);

Py_IR_TAIL_CC PyValue
_PyTrace_TestEnter(Py_IR_TAIL_PARAMS)
{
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
    armed.trace = trace;
    armed.at = at;
    armed.entered = 0;
    return 0;
}

int
_PyTrace_TestDisarm(void)
{
    int entered = armed.entered;
    if (armed.at != NULL && !entered) {
        (void)_PyJitMemory_Patch(armed.at, armed.saved, JMP_SIZE);
    }
    armed.at = NULL;
    armed.trace = NULL;
    armed.entered = 0;
    return entered;
}

#endif  /* _PY_JIT_SUPPORTED */
