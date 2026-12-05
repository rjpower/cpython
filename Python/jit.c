/* The method JIT lifecycle: units, warm-up, diversion, and reclamation
 * (Include/internal/pycore_jit.h).
 *
 * Units are compiled directly by the flat-CFG SSA method JIT
 * (Python/method_jit.c, Python/method_expand.c, Python/method_inline.c,
 * Python/method_codegen.c) into code memory managed by Python/jit_memory.c. */

#include "Python.h"
#include "pycore_ceval.h"           // _PyEvalActivation
#include "pycore_initconfig.h"      // _Py_GetEnv()
#include "pycore_interpframe.h"     // _PyFrame_Exec()
#include "pycore_ir.h"
#include "pycore_jit.h"
#include "pycore_jit_log.h"
#include "pycore_jit_unwind.h"
#include "pycore_method_jit.h"
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "pycore_rop_metadata.h"    // ROP_HANDLER_Resume_Warm, _PyRop_Arms
#include "pycore_trace.h"           // _PyTrace_UnitPublished()

#include <ctype.h>                  // isdigit()
#include <errno.h>
#include <wchar.h>

/* The mode named by value, or -1.  Upstream's PYTHON_JIT=0 and 1 are off
 * and on. */
static int
mode_named(const char *value)
{
    if (strcmp(value, "off") == 0 || strcmp(value, "0") == 0) {
        return _PyJIT_OFF;
    }
    if (strcmp(value, "on") == 0 || strcmp(value, "1") == 0) {
        return _PyJIT_ON;
    }
    if (strcmp(value, "always") == 0) {
        return _PyJIT_ALWAYS;
    }
    return -1;
}

/* The integer in the environment variable name, in lo..hi: 1 if it is set
 * and valid (stored in *value), 0 if it is not set, -1 if it is invalid */
static int
env_number(const PyConfig *config, const char *name, uint64_t lo, uint64_t hi,
           uint64_t *value)
{
    const char *text = _Py_GetEnv(config->use_environment, name);
    if (text == NULL) {
        return 0;
    }
    char *end = NULL;
    errno = 0;
    unsigned long long n = isdigit((unsigned char)text[0])
                           ? strtoull(text, &end, 10) : 0;
    if (end == NULL || *end != '\0' || errno != 0 || n < lo || n > hi) {
        return -1;
    }
    *value = n;
    return 1;
}

PyStatus
_PyJit_InitInterpreter(PyInterpreterState *interp)
{
    const PyConfig *config = &interp->config;
    const wchar_t *option = _Py_get_xoption(&config->xoptions, L"jit");
    int mode = _PyJIT_OFF;
    if (option != NULL) {
        const wchar_t *sep = wcschr(option, L'=');
        char value[8] = "";
        if (sep != NULL && wcslen(sep + 1) < sizeof(value)) {
            for (size_t i = 0; sep[1 + i] != L'\0'; i++) {
                value[i] = sep[1 + i] < 128 ? (char)sep[1 + i] : '?';
            }
        }
        mode = mode_named(value);
        if (mode < 0) {
            return _PyStatus_ERR("-X jit: expected off, on or always");
        }
    }
    else {
        const char *env = _Py_GetEnv(config->use_environment, "PYTHON_JIT");
        if (env != NULL) {
            mode = mode_named(env);
            if (mode < 0) {
                return _PyStatus_ERR("PYTHON_JIT: expected off, on, always, 0 or 1");
            }
        }
    }
    if (mode != _PyJIT_OFF && !_PyJit_IsAvailable()) {
        mode = _PyJIT_OFF;
    }
    interp->ceval.jit = mode;
    PyStatus log_status = _PyJitLog_Init(interp);
    if (_PyStatus_EXCEPTION(log_status)) {
        return log_status;
    }
    interp->ceval.jit_warmup = mode == _PyJIT_ALWAYS ? 1 : _PyJIT_WARMUP;
    interp->ceval.jit_warmup_base = interp->ceval.jit_warmup;
    interp->ceval.jit_max_deopts = mode == _PyJIT_ALWAYS
        ? _PyJIT_MAX_COMPILES : _PyJIT_MAX_DEOPTS_ON;
    interp->ceval.jit_warmup_over = _PyJIT_WARMUP_OVER;
    interp->ceval.jit_code_budget = mode == _PyJIT_ON ? _PyJIT_CODE_BUDGET : UINT64_MAX;
    interp->ceval.jit_live_bytes = 0;
    /* Measurement knobs, honoured under on: PYTHON_JIT_WARMUP=N, the
     * warm-up events before a code compiles; PYTHON_JIT_WARMUP_OVER=N, the
     * warm-up while live compiled bytes exceed PYTHON_JIT_CODE_BUDGET=N
     * bytes (0: no budget) */
    uint64_t value;
    int rc = env_number(config, "PYTHON_JIT_WARMUP", 1, UINT32_MAX, &value);
    if (rc < 0) {
        return _PyStatus_ERR("PYTHON_JIT_WARMUP: expected an integer in 1..2**32-1");
    }
    if (rc > 0 && mode == _PyJIT_ON) {
        interp->ceval.jit_warmup = (uint32_t)value;
        interp->ceval.jit_warmup_base = (uint32_t)value;
    }
    rc = env_number(config, "PYTHON_JIT_WARMUP_OVER", 1, UINT32_MAX, &value);
    if (rc < 0) {
        return _PyStatus_ERR("PYTHON_JIT_WARMUP_OVER: expected an integer in 1..2**32-1");
    }
    if (rc > 0) {
        interp->ceval.jit_warmup_over = (uint32_t)value;
    }
    rc = env_number(config, "PYTHON_JIT_CODE_BUDGET", 0, UINT64_MAX, &value);
    if (rc < 0) {
        return _PyStatus_ERR("PYTHON_JIT_CODE_BUDGET: expected an integer in 0..2**64-1");
    }
    if (rc > 0 && mode == _PyJIT_ON) {
        interp->ceval.jit_code_budget = value == 0 ? UINT64_MAX : value;
    }
    return _PyStatus_OK();
}

#ifndef _PY_JIT_SUPPORTED

int
_PyJit_IsAvailable(void)
{
    return 0;
}

#else

int
_PyJit_IsAvailable(void)
{
    return _PyJitMemory_Init() == 0;
}

#include "ceval_tail.h"             // _PyEval_JitDiverted()

static_assert(_PyJIT_EXIT_KINDS <= Py_ARRAY_LENGTH(((struct _ceval_state *)0)->jit_exits),
              "interp->ceval.jit_exits holds every exit kind");

/* The code of exec compiles no more: it failed to compile or place */
static void
never_again(_PyCodeExec *exec)
{
    exec->jit_compiles = UINT8_MAX;
}

/* The code of exec may compile again: its compiles are under the cap, which
 * the recompiles that newly missing words asked for (_PyJit_MissReached())
 * raise, so that they take no compile from the code's other changes */
static inline int
compiles_left(const _PyCodeExec *exec)
{
    return exec->jit_compiles < _PyJIT_MAX_COMPILES + exec->jit_miss_recompiles;
}

int
_PyJit_GenericOf(int handler)
{
    if (handler >= ROP_FIRST_HANDLER && handler < IR_NUM_HANDLERS) {
        int family = _PyRop_Arms[handler - ROP_FIRST_HANDLER].family;
        int generic = _PyRop_Families[family].generic;
        if (generic >= 0) {
            return generic;
        }
    }
    return handler;
}

/* The executing copy whose words unit compiled: its header lies before
 * them (_PyFrame_Exec()) */
static _PyCodeExec *
exec_of(const _PyJitUnit *unit)
{
    return (_PyCodeExec *)unit->words - 1;
}

/* Rewrite every head of exec whose handler is from to the handler to, which
 * has the same format; returns how many.  Resume.Warm and Resume.Poll are
 * the only pair: a code lowered for the JIT has Resume.Warm heads (the frame
 * start and each yield-from loop's resume), and no specialisation rewrites
 * them. */
static int
rewrite_heads(_PyCodeExec *exec, int from, int to)
{
    int n = 0;
    for (uint32_t i = 0; i < exec->nwords; i += _PyIR_WordLength(exec->words[i])) {
        if (IR_HANDLER(exec->words[i]) == from) {
            _PyIR_SetHandler(&exec->words[i], to);
            n++;
        }
    }
    return n;
}

/* Every frame switch to the words of exec goes through the entries of its
 * valid newest unit, which a compile or a stale unit's reprieve at the cap
 * publishes.  While they are published, the code's Resume.Warm heads are
 * Resume.Poll: the code has nothing left to warm up, so a frame start and a
 * delegation chain skip them as they skip any Resume.Poll that would do
 * nothing (_PyRop_StartSkips()), and the start goes on through the entries
 * (IR_JIT_SWITCH() in IR_RUN_FRAME(), or the unit's own switch). */
static void
publish(_PyCodeExec *exec, _PyJitUnit *unit)
{
    assert(exec->jit_unit == unit && unit->invalid == 0);
    if (unit->warm_heads) {
        rewrite_heads(exec, ROP_HANDLER_Resume_Warm, ROP_HANDLER_Resume_Poll);
    }
    exec->jit_entries = unit->entries;
}

/* The newest unit of exec is invalid (retired, stale) or replaced: switches
 * to its words go to the driver, which decides by the warm-up event
 * (_PyJit_Event()), and its heads are Resume.Warm again, so that frame
 * starts count warm-up events and recompile. */
static void
unpublish(_PyCodeExec *exec)
{
    if (exec->jit_entries != NULL && exec->jit_unit->warm_heads) {
        rewrite_heads(exec, ROP_HANDLER_Resume_Poll, ROP_HANDLER_Resume_Warm);
    }
    exec->jit_entries = NULL;
}

/* STALE into the unit's invalid byte, RETIRED kept, and the newest unit's
 * entries unpublished: the next switch to the code recompiles it */
static void
mark_stale(_PyJitUnit *unit)
{
    unit->invalid |= _PyJIT_STALE;
    _PyCodeExec *exec = exec_of(unit);
    if (exec->jit_unit == unit) {
        unpublish(exec);
    }
}

/* External entries begin with endbr64; diversion patches a jmp rel32 after it */
#define ENDBR64_SIZE 4

static int
jumps_to(const void *start, const void *target)
{
    const uint8_t *at = (const uint8_t *)start + ENDBR64_SIZE;
    int32_t rel32;
    memcpy(&rel32, at + 1, sizeof(rel32));
    return at[0] == 0xE9 && (uintptr_t)(at + 5) + (intptr_t)rel32 == (uintptr_t)target;
}

int
_PyJit_IsDiverted(const _PyJitUnit *unit, uint32_t i)
{
    return unit->arms[i] != 0 &&
           jumps_to(unit->entries[i], (const void *)_PyEval_JitDiverted);
}

/* A compiled word at instr missed.  The word's entry records it (jit_missed),
 * so that the code's next compile gives the word a generic fallback.  A word
 * that misses for the first time also asks for that compile: the unit is
 * stale, and the next warm-up event recompiles.  Such recompiles have a cap
 * of their own per code (_PyJIT_MAX_MISS_RECOMPILES), apart from the deopts,
 * so that a word that starts missing after the deopts are used still gets
 * its fallback. */
void
_PyJit_MissReached(_PyInterpreterFrame *frame, const _PyInstr *instr)
{
    _PyCodeExec *exec = _PyFrame_Exec(frame);
    _PyFbHeader *h = _PyIR_InstrFeedback(_PyFrame_GetCode(frame), exec, instr);
    if (h == NULL || h == _PyIR_FbEntry(exec->words, IR_FB_SHARED) ||
        h->jit_missed) {
        return;
    }
    h->jit_missed = 1;
    _PyJitUnit *unit = exec->jit_unit;
    if (unit == NULL || unit->invalid != 0 ||
        exec->jit_miss_recompiles >= _PyJIT_MAX_MISS_RECOMPILES) {
        return;
    }
    /* The recompile raises the cap that it is under: a code at the cap
     * still recompiles, one that compiles no more does not */
    exec->jit_miss_recompiles++;
    if (!compiles_left(exec)) {
        return;
    }
    exec->jit_heat = 0;
    mark_stale(unit);
}

/* Adjust the effective warm-up threshold from current live code bytes */
static void
update_jit_warmup(PyInterpreterState *interp)
{
    if (interp->ceval.jit_live_bytes > interp->ceval.jit_code_budget) {
        interp->ceval.jit_warmup = Py_MAX(interp->ceval.jit_warmup_base,
                                          interp->ceval.jit_warmup_over);
    }
    else {
        interp->ceval.jit_warmup = interp->ceval.jit_warmup_base;
    }
}

/* Word instr of exec's code changed its arm (set_opcode() in
 * Python/specialize.c).  The code's unit compiled the old arm, whose code
 * reads the feedback as the old arm left it: its entry and internal body
 * gate are diverted to the evaluator from now on.  The unit is stale and
 * the next warm-up event recompiles the code. */
void
_PyJit_MarkWordChanged(_PyCodeExec *exec, const _PyInstr *instr, int forward)
{
    assert(instr >= exec->words && instr < exec->words + exec->nwords);
    uint32_t i = (uint32_t)(instr - exec->words);
    _PyJitUnit *unit = exec->jit_unit;
    /* No arm is 0: a word not lowered into the unit has nothing to divert */
    int diverted = 0;
    int diverted_gate = 1;
    if (unit != NULL && unit->arms[i] != 0 && unit->arms[i] != IR_HANDLER(*instr)) {
        diverted = 1;
        diverted_gate = _PyMethodJit_DivertWord(unit, i);
    }
    if (unit == NULL || (unit->invalid & _PyJIT_STALE)) {
        return;
    }
    /* If a lowered word changed without an internal body gate, unpublish and
     * mark stale unconditionally so the stale arm can never stay live. */
    if (diverted && !diverted_gate) {
        exec->jit_heat = 0;
        mark_stale(unit);
        return;
    }
    if (!compiles_left(exec)) {
        return;
    }
    /* A word that the unit compiled as its family's generic arm has new
     * feedback; one that leaves a specialised arm deoptimises, which only
     * jit_max_deopts recompiles answer */
    int old = unit->arms[i];
    int deopt = old != 0 && _PyJit_GenericOf(old) != old && !forward;
    if (deopt &&
        exec->jit_deopts >= _PyInterpreterState_GET()->ceval.jit_max_deopts) {
        return;
    }
    exec->jit_deopts += deopt;
    /* The recompile waits for the code to earn another warm-up */
    exec->jit_heat = 0;
    mark_stale(unit);
}

/* Give the unit's slots back and drop its sites */
static void
release_sites(PyInterpreterState *interp, _PyJitUnit *unit)
{
    for (uint32_t k = 0; k < unit->nsites; k++) {
        _PyTrace_SlotFree(interp, unit->sites[k].slot);
    }
    PyMem_RawFree(unit->sites);
    unit->sites = NULL;
    unit->nsites = 0;
}

static void
free_unit(PyInterpreterState *interp, _PyJitUnit *unit)
{
    /* The unwinder reads the frame to forget it: deregister before freeing */
    _PyJitUnwind_Deregister(&unit->unwind);
    _PyJitMemory_Free(&unit->code);
    if (interp != NULL) {
        uint64_t bytes = (uint64_t)unit->hot_bytes + unit->cold_bytes;
        assert(interp->ceval.jit_live_bytes >= bytes);
        interp->ceval.jit_live_bytes -= bytes;
        update_jit_warmup(interp);
        release_sites(interp, unit);
    }
    else {
        /* The slab goes with the interpreter's manager */
        PyMem_RawFree(unit->sites);
    }
    _PyMethodJit_FreeUnit(unit);
    PyMem_RawFree(unit->arms);
    PyMem_RawFree(unit);
}

static _PyJitUnit *compile(PyCodeObject *code, _PyCodeExec *exec,
                           _PyInterpreterFrame *evaluating);
static void reclaim(PyInterpreterState *interp, _PyInterpreterFrame *evaluating);
static void supersede(PyInterpreterState *interp, _PyJitUnit *unit,
                      _PyInterpreterFrame *evaluating);

/* Compile the words of exec, the executing copy of code, into a new unit
 * and make it the exec's; the unit it replaces is superseded.  evaluating
 * is the frame whose warm-up event compiles, which runs in the evaluator,
 * or NULL.  Returns NULL if the code is observed, which runs in the
 * observing evaluator, or cannot be compiled. */
static _PyJitUnit *
compile(PyCodeObject *code, _PyCodeExec *exec, _PyInterpreterFrame *evaluating)
{
    if (_PyCode_IsObserved(code)) {
        return NULL;
    }
    /* Units are made only here, so draining here bounds the dead list by
     * the compile rate */
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (interp->ceval.jit_dead != NULL) {
        reclaim(interp, evaluating);
    }
    if (_PyJitMemory_Init() < 0) {
        never_again(exec);
        return NULL;
    }
    const _PyIRWord *words = exec->words;
    uint32_t nwords = exec->nwords;
    _PyJitUnit *unit = PyMem_RawCalloc(1, sizeof(_PyJitUnit));
    uint16_t *arms = PyMem_RawCalloc(nwords, sizeof(uint16_t));
    if (unit == NULL || arms == NULL) {
        PyMem_RawFree(unit);
        PyMem_RawFree(arms);
        return NULL;
    }
    unit->arms = arms;
    unit->nwords = nwords;
    unit->words = words;
    /* The unit compiles the heads as Resume.Poll, as they are while its
     * entries are published; a live unit that this compile replaces gives
     * its heads back first */
    _PyJitUnit *live = exec->jit_entries != NULL ? exec->jit_unit : NULL;
    unpublish(exec);
    unit->warm_heads = rewrite_heads(exec, ROP_HANDLER_Resume_Warm,
                                     ROP_HANDLER_Resume_Poll) > 0;
    size_t frame_offset = 0;
    _PyMethodJitCompileStatus status =
        _PyMethodJit_Compile(code, exec, unit, &frame_offset);
    if (status != _PyMJ_COMPILE_OK) {
        if (status == _PyMJ_COMPILE_UNCOMPILABLE) {
            /* Out of code memory or uncompilable: do not try this code again */
            exec->jit_compiles++;
            interp->ceval.jit_compiled_codes += exec->jit_compiles == 1;
            interp->ceval.jit_compiles++;
            interp->ceval.jit_compiled_words += nwords;
            never_again(exec);
        }
        else {
            /* Deferred (e.g. near C stack soft limit): retry once headroom returns */
            exec->jit_heat = 0;
        }
        if (unit->warm_heads) {
            rewrite_heads(exec, ROP_HANDLER_Resume_Poll, ROP_HANDLER_Resume_Warm);
        }
        if (live != NULL) {
            publish(exec, live);
        }
        release_sites(interp, unit);
        _PyMethodJit_FreeUnit(unit);
        PyMem_RawFree(unit->arms);
        PyMem_RawFree(unit);
        return NULL;
    }
    exec->jit_compiles++;
    interp->ceval.jit_compiled_codes += exec->jit_compiles == 1;
    interp->ceval.jit_compiles++;
    interp->ceval.jit_compiled_words += nwords;
    interp->ceval.jit_hot_bytes += unit->hot_bytes;
    interp->ceval.jit_cold_bytes += unit->cold_bytes;
    interp->ceval.jit_live_bytes += (uint64_t)unit->hot_bytes + unit->cold_bytes;
    update_jit_warmup(interp);
    _PyJitUnit *old = exec->jit_unit;
    exec->jit_unit = unit;
    publish(exec, unit);
    /* The trace manager binds the new sites, and a trace linked at the
     * old unit's site moves to the new unit's */
    if (old != NULL) {
        _PyTrace_UnitSuperseded(interp, exec);
    }
    _PyTrace_UnitPublished(interp, exec, unit->sites, unit->nsites);
    if (old != NULL) {
        _PyTrace_UnitBound(interp, exec);
    }
    /* The unit's name for gdb and for the perf map */
    const char *prefix = "py::jit";
    char name[512];
    PyOS_snprintf(name, sizeof(name), "%s", prefix);
    PyObject *exc = PyErr_GetRaisedException();
    const char *qualname = PyUnicode_AsUTF8(code->co_qualname);
    const char *filename = PyUnicode_AsUTF8(code->co_filename);
    if (qualname != NULL && filename != NULL) {
        PyOS_snprintf(name, sizeof(name), "%s:%s:%s", prefix, qualname, filename);
    }
    PyErr_Clear();
    PyErr_SetRaisedException(exc);
    _PyJitUnwind_Register(&unit->unwind, &unit->code, frame_offset, name);
    if (_PyJit_PerfMapEnabled(interp)) {
        PyUnstable_WritePerfMapEntry(unit->code.start,
                                     (unsigned int)frame_offset, name);
    }
    if (old != NULL) {
        supersede(interp, old, evaluating);
    }
    return unit;
}

_PyJitUnit *
_PyJit_Event(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    _PyCodeExec *exec = _PyFrame_Exec(frame);
    _PyJitUnit *unit = exec->jit_unit;
    if (unit != NULL && unit->invalid == 0) {
        return unit;
    }
    if (tstate->interp->ceval.jit == _PyJIT_OFF) {
        /* A code lowered with the JIT on may run in an interpreter that has
         * it off. */
        return NULL;
    }
    if (unit != NULL && unit->invalid == _PyJIT_STALE && !compiles_left(exec)) {
        unit->invalid = 0;
        publish(exec, unit);
        return unit;
    }
    /* A first compile, or a stale unit's recompile, once the code has
     * earned a warm-up since it went stale */
    if (++exec->jit_heat < tstate->interp->ceval.jit_warmup || !compiles_left(exec)) {
        return NULL;
    }
    exec->jit_heat = 0;
    PyCodeObject *code = _PyFrame_GetCode(frame);
    return compile(code, exec, frame);
}

_PyJitUnit *
_PyJit_Compile(PyCodeObject *code)
{
    _PyCodeExec *exec = _PyCode_GetExec(code);
    if (exec == NULL) {
        return NULL;
    }
    return compile(code, exec, NULL);
}

void
_PyJit_Retire(_PyCodeExec *exec)
{
    if (exec->jit_unit != NULL) {
        exec->jit_unit->invalid |= _PyJIT_RETIRED;
        unpublish(exec);
    }
}

static void
free_chain(PyInterpreterState *interp, _PyJitUnit *unit)
{
    while (unit != NULL) {
        _PyJitUnit *older = unit->older;
        free_unit(interp, unit);
        unit = older;
    }
}

/* Whether a thread of interp is in a departure window: its flag, or the
 * flag that one of its activations saved, is set.  The caller holds the
 * GIL, so every other thread is stopped where its flag is published: a
 * thread sets it before it can release the GIL and clears it only while
 * holding the GIL. */
static bool
in_departure_window(PyInterpreterState *interp)
{
    bool found = false;
    HEAD_LOCK(interp->runtime);
    _Py_FOR_EACH_TSTATE_UNLOCKED(interp, ts) {
        _PyThreadStateImpl *impl = (_PyThreadStateImpl *)ts;
        found = impl->jit_departing;
        for (_PyEvalActivation *a = impl->eval_activation;
             a != NULL && !found; a = a->previous)
        {
            found = a->jit_departing;
        }
        if (found) {
            break;
        }
    }
    HEAD_UNLOCK(interp->runtime);
    return found;
}

/* Whether a thread of interp runs a frame of the code whose words are
 * words as an activation's running frame, other than evaluating: the
 * newest activation's is the thread's current frame, and each older one's
 * is the frame that the next newer one started from.  A frame elsewhere on
 * a frame chain runs no compiled code: it goes on through the published
 * entries when control returns to it. */
static bool
frame_running(PyInterpreterState *interp, const _PyIRWord *words,
              const _PyInterpreterFrame *evaluating)
{
    bool found = false;
    HEAD_LOCK(interp->runtime);
    _Py_FOR_EACH_TSTATE_UNLOCKED(interp, ts) {
        _PyThreadStateImpl *impl = (_PyThreadStateImpl *)ts;
        const _PyInterpreterFrame *f = ts->current_frame;
        found = f != NULL && f != evaluating && f->ir_words == words;
        for (_PyEvalActivation *a = impl->eval_activation;
             a != NULL && !found; a = a->previous)
        {
            f = a->entry.frame.previous;
            found = f != NULL && f != evaluating && f->ir_words == words;
        }
        if (found) {
            break;
        }
    }
    HEAD_UNLOCK(interp->runtime);
    return found;
}

/* Whether a thread of interp may still run unit, which is on the dead list
 * or superseded */
static bool
may_run(PyInterpreterState *interp, const _PyJitUnit *unit,
        const _PyInterpreterFrame *evaluating)
{
    return in_departure_window(interp) ||
           (unit->superseded && frame_running(interp, unit->words, evaluating));
}

/* A recompile replaced unit (pycore_jit.h): free it now if no thread can
 * run it, otherwise divert its entries and leave it on the dead list */
static void
supersede(PyInterpreterState *interp, _PyJitUnit *unit,
          _PyInterpreterFrame *evaluating)
{
    assert(unit->older == NULL);
    unit->superseded = 1;
    if (!may_run(interp, unit, evaluating)) {
        free_unit(interp, unit);
        return;
    }
    _PyMethodJit_DivertAll(unit);
    unit->older = interp->ceval.jit_dead;
    interp->ceval.jit_dead = unit;
}

static void
reclaim(PyInterpreterState *interp, _PyInterpreterFrame *evaluating)
{
    _PyJitUnit **link = &interp->ceval.jit_dead;
    while (*link != NULL) {
        _PyJitUnit *unit = *link;
        if (may_run(interp, unit, evaluating)) {
            link = &unit->older;
            continue;
        }
        *link = unit->older;
        free_unit(interp, unit);
    }
}

void
_PyJit_Reclaim(PyInterpreterState *interp)
{
    reclaim(interp, NULL);
    _PyTrace_Reclaim(interp);
}

int
_PyJit_ThreadsMayRun(PyInterpreterState *interp, const _PyIRWord *const *words,
                     Py_ssize_t nwords)
{
    if (in_departure_window(interp)) {
        return 1;
    }
    for (Py_ssize_t i = 0; i < nwords; i++) {
        if (frame_running(interp, words[i], NULL)) {
            return 1;
        }
    }
    return 0;
}

void
_PyJit_FreeUnits(_PyCodeExec *exec)
{
    _PyJitUnit *unit = exec->jit_unit;
    assert(unit != NULL || exec->trace_entries == NULL);
    /* The words go with the exec: no head to give back */
    exec->jit_entries = NULL;
    exec->jit_unit = NULL;
    if (unit == NULL) {
        return;
    }
    PyThreadState *tstate = _PyThreadState_GET();
    if (tstate == NULL) {
        /* No thread runs Python */
        free_chain(NULL, unit);
        return;
    }
    _PyTrace_CodeDied(tstate->interp, exec);
    /* A thread in a departure window may still run it: it waits on the
     * dead list (_PyJit_Reclaim()) */
    assert(unit->older == NULL);
    PyInterpreterState *interp = tstate->interp;
    unit->older = interp->ceval.jit_dead;
    interp->ceval.jit_dead = unit;
}

void
_PyJit_FiniInterpreter(PyInterpreterState *interp)
{
    free_chain(interp, interp->ceval.jit_dead);
    interp->ceval.jit_dead = NULL;
}

#endif  /* _PY_JIT_SUPPORTED */
