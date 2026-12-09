/* The method JIT lifecycle: units, warm-up, diversion, and reclamation
 * (Include/internal/pycore_jit.h).
 *
 * Units are compiled directly by the flat-CFG SSA method JIT
 * (Python/method_jit.c, Python/method_expand.c, Python/method_inline.c,
 * Python/method_codegen.c) into code memory managed by Python/jit_memory.c. */

#include "Python.h"
#include "pycore_ceval.h"           // _PyEvalActivation
#include "pycore_function.h"        // _PyFunction_IsVersionValid()
#include "pycore_interpframe.h"     // _PyFrame_Exec()
#include "pycore_ir.h"
#include "pycore_jit.h"
#include "pycore_jit_config.h"
#include "pycore_jit_log.h"
#include "pycore_jit_unwind.h"
#include "pycore_method_jit.h"
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "pycore_rop_metadata.h"    // ROP_HANDLER_Resume_Warm, _PyRop_Arms
#include "pycore_trace.h"           // _PyTrace_UnitTransition()
#include "pycore_jit_target.h"    // _PyJitTarget_IsEntryDiverted()

PyStatus
_PyJit_InitInterpreter(PyInterpreterState *interp)
{
    PyStatus status = _PyJitConfig_Init(interp);
    if (PyStatus_Exception(status)) {
        return status;
    }
    interp->ceval.jit_warmup = interp->ceval.jit_config.jit_warmup_base;
    interp->ceval.jit_live_bytes = 0;
    return PyStatus_Ok();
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

int
_PyJit_IsDiverted(const _PyJitUnit *unit, uint32_t i)
{
    return unit->arms[i] != 0 &&
           _PyJitTarget_IsEntryDiverted(unit->entries[i],
                                        (const void *)_PyEval_JitDiverted);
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

/* Pack live hot bytes (low 32 bits) and live cold bytes (high 32 bits) inside
 * interp->ceval.jit_live_bytes so hot-only _PyJIT_CODE_BUDGET accounting and
 * the separate _PyJIT_COLD_BUDGET cap need no interpreter-struct ABI change. */
static inline uint64_t
jit_live_hot(const PyInterpreterState *interp)
{
    return (uint64_t)(uint32_t)(interp->ceval.jit_live_bytes & UINT32_MAX);
}

static inline uint64_t
jit_live_cold(const PyInterpreterState *interp)
{
    return interp->ceval.jit_live_bytes >> 32;
}

static inline void
jit_live_add(PyInterpreterState *interp, uint32_t hot, uint32_t cold)
{
    uint64_t cur_hot = jit_live_hot(interp) + hot;
    uint64_t cur_cold = jit_live_cold(interp) + cold;
    assert(cur_hot <= UINT32_MAX && cur_cold <= UINT32_MAX);
    interp->ceval.jit_live_bytes = (cur_cold << 32) | cur_hot;
}

static inline void
jit_live_sub(PyInterpreterState *interp, uint32_t hot, uint32_t cold)
{
    uint64_t cur_hot = jit_live_hot(interp);
    uint64_t cur_cold = jit_live_cold(interp);
    assert(cur_hot >= hot && cur_cold >= cold);
    interp->ceval.jit_live_bytes = ((cur_cold - cold) << 32) | (cur_hot - hot);
}

/* Adjust the effective warm-up threshold from current live hot/cold code bytes */
static void
update_jit_warmup(PyInterpreterState *interp)
{
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    uint64_t live_hot = jit_live_hot(interp);
    uint64_t live_cold = jit_live_cold(interp);
    if (live_hot > cfg->jit_code_budget ||
        (cfg->jit_code_budget != UINT64_MAX && live_cold > _PyJIT_COLD_BUDGET)) {
        interp->ceval.jit_warmup = Py_MAX(cfg->jit_warmup_base,
                                          cfg->jit_warmup_over);
    }
    else {
        interp->ceval.jit_warmup = cfg->jit_warmup_base;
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
    int old = unit != NULL ? unit->arms[i] : 0;
    int old_specialized = old != 0 && _PyJit_GenericOf(old) != old;
    int diverted = 0;
    int diverted_gate = 1;
    if (old != 0 && old != IR_HANDLER(*instr)) {
        diverted = 1;
        diverted_gate = _PyMethodJit_DivertWord(unit, i);
    }
    if (unit == NULL) {
        return;
    }
    /* If a lowered word changed without an internal body gate, unpublish and
     * mark stale unconditionally.  When the changed word was a specialized arm
     * (whose feedback layout may have been overwritten), forbid compile-cap
     * reprieve so the stale specialized arm can never run again; a generic arm
     * reads no specialized feedback fields and stays sound if reprieved. */
    if (diverted && !diverted_gate) {
        if (old_specialized) {
            unit->stale_nongated = 1;
        }
        exec->jit_heat = 0;
        mark_stale(unit);
        return;
    }
    if (unit->invalid & _PyJIT_STALE) {
        return;
    }
    if (!compiles_left(exec)) {
        return;
    }
    /* A word that the unit compiled as its family's generic arm has new
     * feedback; one that leaves a specialised arm deoptimises, which only
     * jit_max_deopts recompiles answer */
    int deopt = old_specialized && !forward;
    if (deopt &&
        exec->jit_deopts >= _PyInterpreterState_GET()->ceval.jit_config.jit_max_deopts) {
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
    _PyJitMemory_Free(&unit->cold_code);
    if (interp != NULL) {
        jit_live_sub(interp, unit->hot_bytes, unit->cold_bytes);
        update_jit_warmup(interp);
        release_sites(interp, unit);
    }
    else {
        /* The slab goes with the interpreter's manager */
        PyMem_RawFree(unit->sites);
    }
    _PyMethodJit_FreeUnit(unit);
    PyMem_RawFree((void *)unit->entries);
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
    _PyMethodJitCompileStatus status =
        _PyMethodJit_Compile(code, exec, unit, evaluating);
    if (status != _PyMJ_COMPILE_OK) {
        if (status == _PyMJ_COMPILE_UNCOMPILABLE) {
            /* Out of code memory or uncompilable: do not try this code again
             * and do not inflate compile counters for a failed compile. */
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
        PyMem_RawFree((void *)unit->entries);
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
    jit_live_add(interp, unit->hot_bytes, unit->cold_bytes);
    update_jit_warmup(interp);
    _PyJitUnit *old = exec->jit_unit;
    exec->jit_unit = unit;
    publish(exec, unit);
    /* Atomically transition trace OSR bindings from any previous unit to the
     * newly published unit, re-linking live traces and unlinking vanished sites. */
    _PyTrace_UnitTransition(interp, exec, unit->sites, unit->nsites);
    /* The unit's name for gdb and for the perf map */
    char name[512];
    _PyJitLog_FormatCodeSymbol(name, sizeof(name), "py::jit", code, 0, 0);
    _PyJitUnwind_Register(&unit->unwind, &unit->code, &unit->cold_code, name);
    if (_PyJit_PerfMapEnabled(interp)) {
        if (unit->code.start != NULL && unit->code.size > 0) {
            PyUnstable_WritePerfMapEntry(unit->code.start,
                                         (unsigned int)unit->code.size, name);
        }
        if (unit->cold_code.start != NULL && unit->cold_code.size > 0) {
            char cold_name[520];
            PyOS_snprintf(cold_name, sizeof(cold_name), "%s.cold", name);
            PyUnstable_WritePerfMapEntry(unit->cold_code.start,
                                         (unsigned int)unit->cold_code.size,
                                         cold_name);
        }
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
    _PyMethodJit_TrackLiveExec(tstate->interp, exec);
#ifndef Py_GIL_DISABLED
    if (frame->f_funcobj != NULL && PyFunction_Check(frame->f_funcobj)) {
        PyFunctionObject *fn = (PyFunctionObject *)frame->f_funcobj;
        uint32_t fver = fn->func_version;
        if (_PyFunction_IsVersionValid(fver)) {
            struct _func_version_cache_item *slot =
                &tstate->interp->func_state.func_version_cache[fver % FUNC_VERSION_CACHE_SIZE];
            slot->func = fn;
            slot->code = fn->func_code;
        }
    }
#endif
    _PyJitUnit *unit = exec->jit_unit;
    if (unit != NULL && unit->invalid == 0) {
        return unit;
    }
    if (tstate->interp->ceval.jit_config.jit == _PyJIT_OFF) {
        /* A code lowered with the JIT on may run in an interpreter that has
         * it off. */
        return NULL;
    }
    if (unit != NULL && unit->invalid == _PyJIT_STALE &&
        !unit->stale_nongated && !compiles_left(exec)) {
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

static int
loop_has_gap(const _PyJitUnit *unit, const _PyIRWord *words,
             uint32_t target, uint32_t backedge)
{
    for (uint32_t i = target; i < backedge; i += _PyIR_WordLength(words[i])) {
        if (unit->arms[i] == 0) {
            return 1;
        }
    }
    return 0;
}

_PyJitUnit *
_PyJit_WarmBackedge(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    _PyInstr *this_instr, _PyInstr *next_instr,
                    _PyInstr **resume_at)
{
    _PyCodeExec *exec = _PyFrame_Exec(frame);
    _PyJitUnit *unit = exec->jit_unit;
    if (unit != NULL && unit->invalid == 0 && exec->jit_entries != NULL) {
        uint32_t this_w = (uint32_t)(this_instr - frame->ir_words);
        uint32_t next_w = (uint32_t)(next_instr - frame->ir_words);
        if (unit->arms[this_w] == ROP_HANDLER_Jump_Warm &&
            loop_has_gap(unit, frame->ir_words, next_w, this_w)) {
            *resume_at = this_instr;
            return unit;
        }
    }
    *resume_at = next_instr;
    return _PyJit_Event(tstate, frame);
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
    PyThreadState *tstate = _PyThreadState_GET();
    if (tstate != NULL && tstate->interp != NULL) {
        _PyMethodJit_UntrackLiveExec(tstate->interp, exec);
    }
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
    PyThreadState *tstate = _PyThreadState_GET();
    if (tstate != NULL && tstate->interp != NULL) {
        _PyMethodJit_UntrackLiveExec(tstate->interp, exec);
    }
    if (unit == NULL) {
        return;
    }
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
    _PyMethodJit_FiniInterpreter(interp);
}

#endif  /* _PY_JIT_SUPPORTED */
