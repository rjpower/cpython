/*
 * Compiled Method-JIT unit lifecycle, entry warmup/promotion/diversion, and
 * deferred unit reclamation across interpreter threads.
 *
 * Coordinates interpreter init/fini, _PyJit_Event() / _PyJit_WarmBackedge()
 * warmup and Tier-2 promotion, _PyJit_MissReached() / _PyJit_DivertReached()
 * / _PyJit_MarkWordChanged() invalidation and diversion, and
 * _PyJit_Reclaim() deferred freeing.
 *
 * Superseded or retired units move to interp->ceval.jit_dead with their
 * entries diverted to _PyEval_JitDiverted and are freed only when no thread
 * is in a departure window, holds suspended activations, or has a live frame
 * still executing unit->words. IR building and codegen live in method/ and
 * backends/.
 */

#include "Python.h"
#include "pycore_ceval.h"           // _PyEvalActivation
#include "pycore_ceval_jit.h"       // _PyEval_JitDiverted()
#include "pycore_function.h"        // _PyFunction_IsVersionValid()
#include "pycore_interpframe.h"     // _PyFrame_Exec()
#include "pycore_ir.h"
#include "pycore_jit.h"
#include "pycore_jit_config.h"
#include "pycore_jit_trace.h"
#include "pycore_jit_unwind.h"
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "pycore_rop_metadata.h"    // ROP_HANDLER_Resume_Warm, _PyRop_Arms
#include "jit_intrinsics.h"         // _PyJitIntrinsic_FiniInterpreter()
#include "jit_log.h"
#include "jit_method.h"
#include "jit_osr.h"
#include "jit_policy.h"
#include "jit_target.h"             // _PyJitTarget_IsEntryDiverted()
#include "jit_trace.h"              // _PyTrace_UnitTransition()

PyStatus
_PyJit_InitInterpreter(PyInterpreterState *interp)
{
    PyStatus status = _PyJitConfig_Init(interp);
    if (PyStatus_Exception(status)) {
        return status;
    }
    interp->ceval.jit_warmup = interp->ceval.jit_config.jit_warmup_base;
    interp->ceval.jit_policy_gen = 1u;
    interp->ceval.jit_policy_band = UINT32_MAX;
    interp->ceval.jit_live_hot_bytes = 0;
    interp->ceval.jit_live_cold_bytes = 0;
    interp->ceval.jit_live_tier1_hot_bytes = 0;
#ifdef _PY_JIT_SUPPORTED
    interp->ceval.jit_config.cpu_has_sse41 = (uint8_t)_PyJitTarget_HasSse41();
    _PyJitPolicy_InitInterpreter(interp);
    _PyJitPolicy_UpdateWarmup(interp);
#endif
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

void
_PyJit_SyncCallSites(_PyCodeExec *exec)
{
    _PyMethodJit_SyncCallSites(exec);
}

static_assert(_PyJIT_EXIT_KINDS <= Py_ARRAY_LENGTH(((struct _ceval_state *)0)->jit_exits),
              "interp->ceval.jit_exits holds every exit kind");

/* The code of exec compiles no more: it failed to compile or place */
static void
never_again(_PyCodeExec *exec)
{
    exec->jit_compiles = UINT8_MAX;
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
void
_PyJit_SyncEntry0(_PyCodeExec *exec)
{
    const void *entry0 = NULL;
    if (exec->jit_entries != NULL &&
        exec->observe == NULL &&
        exec->code != NULL &&
        (exec->code->co_flags & CO_OPTIMIZED) != 0 &&
        exec->jit_unit != NULL &&
        _PyJitUnit_CanRejoin(exec->jit_unit, 0) &&
        exec->nwords > 0 &&
        IR_HANDLER(exec->words[0]) == ROP_HANDLER_Start_Frame)
    {
        entry0 = exec->jit_entries[0];
    }
    exec->jit_entry0 = entry0;
}

static void
publish(_PyCodeExec *exec, _PyJitUnit *unit)
{
    assert(exec->jit_unit == unit && unit->invalid == 0);
    if (unit->warm_heads) {
        rewrite_heads(exec, ROP_HANDLER_Resume_Warm, ROP_HANDLER_Resume_Poll);
    }
    int track_promote = (unit->burst_downgraded != 0 &&
                         exec->jit_tier2_countdown > 0);
    if (track_promote) {
        if (unit->entries != NULL && unit->nwords > 0 &&
            unit->entry0_saved == NULL &&
            _PyJitUnit_CanRejoin(unit, 0))
        {
            unit->entry0_saved = unit->entries[0];
            ((const void **)unit->entries)[0] = _PyEval_JitPromoteEntryAddr();
        }
    }
    else if (unit->entry0_saved != NULL) {
        if (unit->entries != NULL && unit->nwords > 0) {
            ((const void **)unit->entries)[0] = unit->entry0_saved;
        }
        unit->entry0_saved = NULL;
    }
    exec->jit_entries = unit->entries;
    _PyJit_SyncEntry0(exec);
    /* Always keep direct native fast_entry/leaf_entry paths intact even while
     * a burst-downgraded unit counts interpreter/dispatch entries toward
     * promotion: never pessimize compiled callers during promotion countdown. */
    exec->jit_fast_entry = unit->fast_entry;
    exec->jit_fast_entry_tuple2 = unit->fast_entry_tuple2;
    exec->jit_leaf_entry = unit->leaf_entry;
    exec->jit_leaf_pure = unit->leaf_pure;
    _PyMethodJit_SyncCallSites(exec);
}

/* The newest unit of exec is invalid (retired, stale) or replaced: switches
 * to its words go to the driver, which decides by the warm-up event
 * (_PyJit_Event()), and its heads are Resume.Warm again, so that frame
 * starts count warm-up events and recompile. */
static void
unpublish(_PyCodeExec *exec)
{
    if (exec->jit_unit != NULL && exec->jit_unit->entry0_saved != NULL) {
        _PyJitUnit *u = exec->jit_unit;
        if (u->entries != NULL && u->nwords > 0) {
            ((const void **)u->entries)[0] = u->entry0_saved;
        }
        u->entry0_saved = NULL;
    }
    if (exec->jit_entries != NULL && exec->jit_unit->warm_heads) {
        rewrite_heads(exec, ROP_HANDLER_Resume_Poll, ROP_HANDLER_Resume_Warm);
    }
    exec->jit_entries = NULL;
    exec->jit_entry0 = NULL;
    exec->jit_fast_entry = NULL;
    exec->jit_fast_entry_tuple2 = NULL;
    exec->jit_leaf_entry = NULL;
    exec->jit_leaf_pure = 0;
    _PyMethodJit_SyncCallSites(exec);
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

/* Whether any backedge OSR site of unit currently hosts an active Trace-JIT
 * trace (either compiled or recording).  Demoting such a unit would unlink
 * its winning trace loop, so high-exit demotion defers while a trace is live. */
static int
unit_has_active_trace(const _PyCodeExec *exec, const _PyJitUnit *unit)
{
    if (exec == NULL || unit == NULL || unit->sites == NULL) {
        return 0;
    }
    for (uint32_t i = 0; i < unit->nsites; i++) {
        const _PyTraceSlot *slot = unit->sites[i].slot;
        if (slot != NULL && _PyJitOsr_BackedgeHasActiveTrace(exec, slot->word)) {
            return 1;
        }
    }
    return 0;
}

/* Unpublish and divert an unprofitable unit that exhausted repairs and kept
 * bleeding sustained exits.  Setting _PyJIT_STALE | _PyJIT_RETIRED |
 * _PyJIT_DEMOTED prevents compile-cap reprieve, marks sys._jit.is_active()
 * false, and keeps exec->jit_unit attached until code death or cooldown
 * recompile so trace_entries invariants remain intact. */
static void
demote_unit(PyInterpreterState *interp, _PyCodeExec *exec, _PyJitUnit *unit,
            int32_t backoff)
{
    int was_retired = (unit->invalid & _PyJIT_RETIRED) != 0;
    unit->invalid |= (_PyJIT_STALE | _PyJIT_RETIRED | _PyJIT_DEMOTED);
    unit->interpret_hits = UINT16_MAX;
    unit->burst_downgraded = 0;
    if (exec->jit_unit == unit) {
        unpublish(exec);
        _PyTrace_UnitTransition(interp, exec, NULL, 0);
    }
    if (!was_retired && unit->method_meta != NULL) {
        _PyMethodJit_DivertAll(unit);
    }
    exec->jit_heat = 0;
    exec->jit_miss_count = 0;
    exec->jit_divert_hits = 0;
    exec->jit_tier2_countdown = 0;
    if (backoff == INT32_MAX || backoff <= 0) {
        never_again(exec);
        exec->jit_eff_warmup = UINT32_MAX;
    }
    else {
        exec->jit_eff_warmup = (uint32_t)backoff;
    }
    exec->jit_policy_gen = interp != NULL ? interp->ceval.jit_policy_gen : 0ULL;
}

/* Find the live compiled enclosing caller when a materialized inlined callee
 * frame (whose own exec->jit_entries == NULL) takes a guard miss via
 * _PyMethodJit_MaterializeInlined -> _PyEval_JitMiss.  Walks at most two
 * frames to cover 2-deep MJ_MAT_F_CHAIN inlining. */
static _PyInterpreterFrame *
find_inlined_miss_caller(_PyInterpreterFrame *frame)
{
    _PyInterpreterFrame *cur = frame->previous;
    for (int depth = 0; depth < 2 && cur != NULL; depth++, cur = cur->previous) {
        if (cur->owner >= FRAME_OWNED_BY_INTERPRETER || cur->ir_words == NULL) {
            return NULL;
        }
        _PyCodeExec *cexec = _PyFrame_Exec(cur);
        if (cexec->jit_entries != NULL &&
            cexec->jit_unit != NULL &&
            cexec->jit_unit->invalid == 0)
        {
            return cur;
        }
    }
    return NULL;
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
 * its fallback.  When an unpublished frame misses after being materialized by
 * an inlining caller, attribute the miss to that enclosing compiled caller so
 * broken inlined guards repair or demote instead of bleeding forever. */
void
_PyJit_MissReached(_PyInterpreterFrame *frame, const _PyInstr *instr)
{
    _PyCodeExec *exec = _PyFrame_Exec(frame);
    _PyFbHeader *h = _PyIR_InstrFeedback(_PyFrame_GetCode(frame), exec, instr);
    PyInterpreterState *interp = _PyInterpreterState_GET();
    int use_backoff = (interp != NULL &&
                       interp->ceval.jit_config.jit == _PyJIT_ON &&
                       interp->ceval.jit_warmup >= _PyJIT_WARMUP);
    if (h != NULL && h != _PyIR_FbEntry(exec->words, IR_FB_SHARED)) {
        if (!use_backoff && h->jit_missed) {
            return;
        }
        h->jit_missed = 1;
    }
    else if (!use_backoff) {
        return;
    }

    _PyCodeExec *target_exec = exec;
    _PyJitUnit *unit = exec->jit_unit;
    uint32_t word_idx = (uint32_t)(instr - exec->words);
    uint8_t flags = 0u;
    if (unit == NULL || unit->invalid != 0 || exec->jit_entries == NULL) {
        if (!use_backoff || exec->jit_entries != NULL) {
            return;
        }
        _PyInterpreterFrame *caller = find_inlined_miss_caller(frame);
        if (caller == NULL) {
            return;
        }
        target_exec = _PyFrame_Exec(caller);
        unit = target_exec->jit_unit;
        word_idx = (!IR_IS_STATIC_WORD(caller->instr_ptr) &&
                    caller->instr_ptr >= target_exec->words &&
                    caller->instr_ptr < target_exec->words + target_exec->nwords)
            ? (uint32_t)(caller->instr_ptr - target_exec->words)
            : UINT32_MAX;
        flags |= _PyJIT_RECOMP_F_INLINED_MISS;
    }
    if (unit_has_active_trace(target_exec, unit)) {
        flags |= _PyJIT_RECOMP_F_HAS_TRACE;
    }
    _PyJitRecompileRequest req = {
        .word_idx = word_idx,
        .evidence_hits = 1u,
        .flags = flags,
    };
    int32_t backoff = 0;
    _PyJitRecompileAction act = _PyJitPolicy_RequestRecompile(
        interp, target_exec, unit, _PyJIT_RECOMPILE_MISS_REPAIR, &req, &backoff);
    if (act == _PyJIT_RECOMP_DEMOTE) {
        demote_unit(interp, target_exec, unit, backoff);
        return;
    }
    if (act != _PyJIT_RECOMP_ALLOW) {
        return;
    }
    target_exec->jit_heat = 0;
    unit->stale_reason = _PyJIT_STALE_REASON_MISS;
    mark_stale(unit);
}

void
_PyJit_InterpretReached(_PyInterpreterFrame *frame, const _PyInstr *instr)
{
    if (IR_IS_STATIC_WORD(instr)) {
        return;
    }
    _PyCodeExec *exec = _PyFrame_Exec(frame);
    _PyJitUnit *unit = exec->jit_unit;
    if (unit == NULL || unit->invalid != 0 || unit->arms == NULL) {
        return;
    }
    uint32_t w = (uint32_t)(instr - exec->words);
    if (w >= unit->nwords) {
        return;
    }
    /* Word 0 (Start.Frame) exits to _PyEval_JitInterpret solely on its
     * frame->depth <= tstate->depth_soft guard (eval-breaker soft interrupt
     * or recursion-limit slow path).  When the compiled Start.Frame arm has
     * not drifted, those transient bounces are never evidence of an unhealthy
     * unit and must not accumulate toward unit-health demotion. */
    if (w == 0 && unit->arms[0] == ROP_HANDLER_Start_Frame &&
        IR_HANDLER(exec->words[0]) == ROP_HANDLER_Start_Frame)
    {
        if (unit->interpret_hits >= 32768u) {
            unit->interpret_hits = 0;
        }
        return;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    /* Distinguish repairable exits (cold-pruned unlowered gap words or words
     * whose IR handler drifted from the compiled arm) from unrepairable exits
     * on compiled words with unchanged arms (e.g. non-rejoinable interiors or
     * guard/redirect bailouts) so unrepairable sites evaluate demotion or
     * silence cleanly without blinding repairable words elsewhere in the unit. */
    int repairable = (unit->arms[w] == 0) ||
                     (unit->arms[w] != IR_HANDLER(exec->words[w]));
    uint8_t flags = repairable ? _PyJIT_RECOMP_F_REPAIRABLE : 0u;
    if (unit_has_active_trace(exec, unit)) {
        flags |= _PyJIT_RECOMP_F_HAS_TRACE;
    }
    _PyJitRecompileRequest req = {
        .word_idx = w,
        .evidence_hits = _PyJIT_INTERPRET_SAMPLE_STRIDE,
        .flags = flags,
    };
    int32_t backoff = 0;
    _PyJitRecompileAction act = _PyJitPolicy_RequestRecompile(
        interp, exec, unit, _PyJIT_RECOMPILE_INTERPRET_REPAIR, &req, &backoff);
    if (act == _PyJIT_RECOMP_DEMOTE) {
        demote_unit(interp, exec, unit, backoff);
        return;
    }
    if (act == _PyJIT_RECOMP_SILENCE) {
        unit->interpret_hits = UINT16_MAX;
        return;
    }
    if (act != _PyJIT_RECOMP_ALLOW) {
        /* Prevent the sampling counter from saturating into UINT16_MAX while
         * repairable sites or health windows are still accumulating evidence. */
        if (unit->interpret_hits >= 32768u) {
            unit->interpret_hits = 0;
        }
        return;
    }
    unit->interpret_hits = 0;
    exec->jit_heat = 0;
    unit->stale_reason = _PyJIT_STALE_REASON_INTERPRET;
    mark_stale(unit);
}

void
_PyJit_DivertReached(_PyInterpreterFrame *frame)
{
    _PyCodeExec *exec = _PyFrame_Exec(frame);
    _PyJitUnit *unit = exec->jit_unit;
    if (unit == NULL || unit->invalid != 0) {
        return;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    uint8_t flags = unit_has_active_trace(exec, unit)
        ? _PyJIT_RECOMP_F_HAS_TRACE : 0u;
    _PyJitRecompileRequest req = {
        .word_idx = UINT32_MAX,
        .evidence_hits = 1u,
        .flags = flags,
    };
    int32_t backoff = 0;
    _PyJitRecompileAction act = _PyJitPolicy_RequestRecompile(
        interp, exec, unit, _PyJIT_RECOMPILE_DIVERT_REPAIR, &req, &backoff);
    if (act == _PyJIT_RECOMP_DEMOTE) {
        demote_unit(interp, exec, unit, backoff);
        return;
    }
    if (act != _PyJIT_RECOMP_ALLOW) {
        return;
    }
    exec->jit_heat = 0;
    unit->stale_reason = _PyJIT_STALE_REASON_DIVERT;
    mark_stale(unit);
}

static inline void
jit_live_add(PyInterpreterState *interp, const _PyJitUnit *unit)
{
    interp->ceval.jit_live_hot_bytes += unit->hot_bytes;
    interp->ceval.jit_live_cold_bytes += unit->cold_bytes;
    if (unit->tier == _PyJIT_TIER_BASELINE) {
        interp->ceval.jit_live_tier1_hot_bytes += unit->hot_bytes;
    }
}

static inline void
jit_live_sub_tier1(PyInterpreterState *interp, const _PyJitUnit *unit)
{
    if (unit->tier == _PyJIT_TIER_BASELINE) {
        assert(interp->ceval.jit_live_tier1_hot_bytes >= unit->hot_bytes);
        interp->ceval.jit_live_tier1_hot_bytes -= unit->hot_bytes;
    }
}

static inline void
jit_live_sub(PyInterpreterState *interp, const _PyJitUnit *unit)
{
    assert(interp->ceval.jit_live_hot_bytes >= unit->hot_bytes);
    assert(interp->ceval.jit_live_cold_bytes >= unit->cold_bytes);
    interp->ceval.jit_live_hot_bytes -= unit->hot_bytes;
    interp->ceval.jit_live_cold_bytes -= unit->cold_bytes;
    if (!unit->superseded) {
        jit_live_sub_tier1(interp, unit);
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
    if (unit == NULL || (unit->invalid & _PyJIT_DEMOTED) != 0) {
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
        /* Do not wipe accumulated recompile heat if the unit is already
         * stale (e.g. a second word changes while waiting to recompile). */
        if ((unit->invalid & _PyJIT_STALE) == 0) {
            exec->jit_heat = 0;
            unit->stale_reason = _PyJIT_STALE_REASON_DIVERT;
            mark_stale(unit);
        }
        return;
    }
    if (unit->invalid & _PyJIT_STALE) {
        return;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    int deopt = old_specialized && !forward;
    _PyJitRecompileRequest req = {
        .word_idx = i,
        .evidence_hits = 1u,
        .flags = deopt ? _PyJIT_RECOMP_F_DEOPT : 0u,
    };
    if (_PyJitPolicy_RequestRecompile(interp, exec, unit,
                                      _PyJIT_RECOMPILE_SPEC_UPGRADE,
                                      &req, NULL) != _PyJIT_RECOMP_ALLOW)
    {
        return;
    }
    /* The recompile waits for the code to earn another warm-up */
    exec->jit_heat = 0;
    exec->jit_miss_count = 0;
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
    /* Unlink outgoing call-site patches before freeing RX code memory. */
    _PyMethodJit_UnlinkCallSites(unit);
    /* The unwinder reads the frame to forget it: deregister before freeing */
    _PyJitUnwind_Deregister(&unit->unwind);
    _PyJitMemory_Free(&unit->code);
    _PyJitMemory_Free(&unit->cold_code);
    if (interp != NULL) {
        jit_live_sub(interp, unit);
        _PyJitPolicy_UpdateWarmup(interp);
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
                           _PyInterpreterFrame *evaluating, _PyJitTier tier);
static void reclaim(PyInterpreterState *interp, _PyInterpreterFrame *evaluating);
static void supersede(PyInterpreterState *interp, _PyJitUnit *unit,
                      _PyInterpreterFrame *evaluating);

/* Compile the words of exec, the executing copy of code, into a new unit
 * and make it the exec's; the unit it replaces is superseded.  evaluating
 * is the frame whose warm-up event compiles, which runs in the evaluator,
 * or NULL.  Returns NULL if the code is observed, which runs in the
 * observing evaluator, or cannot be compiled. */
static _PyJitUnit *
compile(PyCodeObject *code, _PyCodeExec *exec, _PyInterpreterFrame *evaluating,
        _PyJitTier tier)
{
    if (_PyCode_IsObserved(code)) {
        return NULL;
    }
    /* If an OPT upgrade was already requested (e.g. a recursive function whose
     * live frame prevented upgrading before reaching compile warmup), leave
     * _PyEXEC_F_OPT_UPGRADE pending so it upgrades once active frames drain
     * rather than permanently pinning FAST IR.  Otherwise pin the image. */
    if ((exec->jit_lower_flags &
         (_PyEXEC_F_FAST_LOWERED | _PyEXEC_F_FAST_PINNED |
          _PyEXEC_F_OPT_UPGRADE)) !=
        (_PyEXEC_F_FAST_LOWERED | _PyEXEC_F_OPT_UPGRADE))
    {
        _PyCode_PinExecImage(exec);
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
    unit->tier = (uint8_t)tier;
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
            _PyJit_ResetWarmupEntries(exec);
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
    exec->jit_miss_count = 0;
    exec->jit_divert_hits = 0;
    if (tier == _PyJIT_TIER_BASELINE) {
        exec->jit_tier2_countdown =
            (int32_t)interp->ceval.jit_config.jit_tier2_promote;
    }
    else if (unit->burst_downgraded) {
        exec->jit_tier2_countdown = _PyJIT_EFFORT_PROMOTE_HEAT;
    }
    else {
        exec->jit_tier2_countdown = 0;
    }
    interp->ceval.jit_compiled_codes += exec->jit_compiles == 1;
    interp->ceval.jit_compiles++;
    interp->ceval.jit_compiled_words += nwords;
    interp->ceval.jit_hot_bytes += unit->hot_bytes;
    interp->ceval.jit_cold_bytes += unit->cold_bytes;
    jit_live_add(interp, unit);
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
    _PyJitPolicy_UpdateWarmup(interp);
    return unit;
}

_PyJitUnit *
_PyJit_Event(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    _PyCodeExec *exec = _PyFrame_Exec(frame);
    PyInterpreterState *interp = tstate->interp;
    if ((exec->jit_lower_flags & (_PyEXEC_F_FAST_LOWERED | _PyEXEC_F_FAST_PINNED)) !=
        _PyEXEC_F_FAST_LOWERED)
    {
        _PyMethodJit_TrackLiveExec(interp, exec);
    }
    if (frame->f_funcobj != NULL && PyFunction_Check(frame->f_funcobj)) {
        PyFunctionObject *fn = (PyFunctionObject *)frame->f_funcobj;
        uint32_t fver = fn->func_version;
        if (_PyFunction_IsVersionValid(fver)) {
            struct _func_version_cache_item *slot =
                &interp->func_state.func_version_cache[fver % FUNC_VERSION_CACHE_SIZE];
            slot->func = fn;
            slot->code = fn->func_code;
        }
    }
    _PyJitUnit *unit = exec->jit_unit;
    if (unit != NULL && unit->invalid == 0) {
        if (unit->burst_downgraded != 0 &&
            unit->effort < _PyJIT_EFFORT_FULL &&
            exec->jit_tier2_countdown > 0)
        {
            if (--exec->jit_tier2_countdown == 0) {
                return _PyJit_PromoteTier2(tstate, frame);
            }
        }
        return unit;
    }
    PyCodeObject *code = _PyFrame_GetCode(frame);
    int is_entry = _PyJit_IsWarmupEntry(frame);
    switch (_PyJitPolicy_OnMethodEvent(interp, code, exec, is_entry)) {
        case _PyJIT_DECISION_STAY:
            return NULL;
        case _PyJIT_DECISION_REPRIEVE:
            unit->invalid = 0;
            publish(exec, unit);
            return unit;
        case _PyJIT_DECISION_COMPILE_T1:
            return compile(code, exec, frame, _PyJIT_TIER_BASELINE);
        case _PyJIT_DECISION_COMPILE_T2:
            return compile(code, exec, frame, _PyJIT_TIER_OPT);
        case _PyJIT_DECISION_ESTIMATE_T2: {
            _PyJitCompileEstimate est;
            _PyMethodPlan_EstimateCompile(exec, &est);
            if (!_PyJitPolicy_AcceptCompileEstimate(interp, code, exec, &est)) {
                return NULL;
            }
            return compile(code, exec, frame, _PyJIT_TIER_OPT);
        }
    }
    return NULL;
}

_PyJitUnit *
_PyJit_PromoteTier2(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    _PyCodeExec *exec = _PyFrame_Exec(frame);
    _PyJitUnit *unit = exec->jit_unit;
    if (unit == NULL || unit->invalid != 0) {
        return unit;
    }
    int is_effort_promote = (unit->tier == _PyJIT_TIER_OPT &&
                             unit->burst_downgraded &&
                             unit->effort < _PyJIT_EFFORT_FULL);
    if (unit->tier != _PyJIT_TIER_BASELINE && !is_effort_promote) {
        return unit;
    }
    PyInterpreterState *interp = tstate->interp;
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    int32_t backoff = 0;
    if (is_effort_promote) {
        _PyJitRecompileRequest req = {
            .word_idx = UINT32_MAX,
            .evidence_hits = _PyJIT_EFFORT_PROMOTE_HEAT,
            .flags = 0u,
        };
        _PyJitRecompileAction act = _PyJitPolicy_RequestRecompile(
            interp, exec, unit, _PyJIT_RECOMPILE_BURST_PROMOTE, &req, &backoff);
        if (act != _PyJIT_RECOMP_ALLOW) {
            if (act == _PyJIT_RECOMP_SILENCE || backoff == INT32_MAX) {
                exec->jit_tier2_countdown = 0;
                unit->burst_downgraded = 0;
                publish(exec, unit);
            }
            else {
                exec->jit_tier2_countdown = backoff;
            }
            return unit;
        }
        _PyJitUnit *promoted = compile(_PyFrame_GetCode(frame), exec, frame,
                                       _PyJIT_TIER_OPT);
        if (promoted != NULL) {
            return promoted;
        }
        if (exec->jit_unit == unit && unit->invalid == 0) {
            exec->jit_tier2_countdown = 0;
            unit->burst_downgraded = 0;
            publish(exec, unit);
            return unit;
        }
        return NULL;
    }
    if (!_PyJitPolicy_CanPromoteTier2(interp, exec, unit, &backoff)) {
        exec->jit_tier2_countdown = backoff;
        publish(exec, unit);
        return unit;
    }
    _PyJitUnit *tier2 = compile(_PyFrame_GetCode(frame), exec, frame, _PyJIT_TIER_OPT);
    if (tier2 != NULL) {
        return tier2;
    }
    if (exec->jit_unit == unit && unit->invalid == 0) {
        exec->jit_tier2_countdown = _PyJitPolicy_CompilesLeft(exec)
            ? (int32_t)cfg->jit_tier2_promote : INT32_MAX;
        publish(exec, unit);
        return unit;
    }
    return NULL;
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

static int
backedge_needs_osr_reentry(PyThreadState *tstate, const _PyCodeExec *exec,
                           const _PyJitUnit *unit, uint32_t this_w)
{
    if (unit->tier == _PyJIT_TIER_BASELINE) {
        return 1;
    }
    if (tstate->interp->ceval.trace == NULL || unit->nsites == 0) {
        return 0;
    }
    if (_PyJitOsr_BackedgeHasActiveTrace(exec, this_w)) {
        return 1;
    }
    for (uint32_t i = 0; i < unit->nsites; i++) {
        const _PyTraceSlot *slot = unit->sites[i].slot;
        if (slot != NULL && slot->word == this_w) {
            return slot->count != INT32_MAX;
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
        if ((unit->tier == _PyJIT_TIER_BASELINE ||
             (unit->burst_downgraded && unit->effort < _PyJIT_EFFORT_FULL)) &&
            exec->jit_tier2_countdown <= 0)
        {
            *resume_at = next_instr;
            return _PyJit_PromoteTier2(tstate, frame);
        }
        if (unit->tier != _PyJIT_TIER_BASELINE && unit->warm_heads &&
            IR_HANDLER(*this_instr) == ROP_HANDLER_Resume_Warm) {
            _PyIR_SetHandler(this_instr, ROP_HANDLER_Resume_Poll);
        }
        uint32_t this_w = (uint32_t)(this_instr - frame->ir_words);
        uint32_t next_w = (uint32_t)(next_instr - frame->ir_words);
        if (unit->arms[this_w] == ROP_HANDLER_Jump_Warm &&
            backedge_needs_osr_reentry(tstate, exec, unit, this_w) &&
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
    return compile(code, exec, NULL, _PyJIT_TIER_OPT);
}

void
_PyJit_Retire(_PyCodeExec *exec)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (tstate != NULL && tstate->interp != NULL) {
        _PyMethodJit_UntrackLiveExec(tstate->interp, exec);
    }
    if (exec->jit_unit != NULL) {
        int was_retired = (exec->jit_unit->invalid & _PyJIT_RETIRED) != 0;
        exec->jit_unit->invalid |= _PyJIT_RETIRED;
        unpublish(exec);
        if (!was_retired && exec->jit_unit->method_meta != NULL) {
            _PyMethodJit_DivertAll(exec->jit_unit);
        }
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

/* Whether a thread of interp has a live frame of the code whose words are
 * words, other than evaluating, on any activation's frame chain.  Non-top
 * frames can still resume compiled code directly (e.g. via fast_entry), so
 * every live frame on the current and older activation chains is checked. */
static bool
frame_running(PyInterpreterState *interp, const _PyIRWord *words,
              const _PyInterpreterFrame *evaluating)
{
    bool found = false;
    HEAD_LOCK(interp->runtime);
    _Py_FOR_EACH_TSTATE_UNLOCKED(interp, ts) {
        _PyThreadStateImpl *impl = (_PyThreadStateImpl *)ts;
        for (const _PyInterpreterFrame *f = ts->current_frame;
             f != NULL && !found; f = f->previous)
        {
            if (f != evaluating && f->ir_words == words) {
                found = true;
            }
        }
        for (_PyEvalActivation *a = impl->eval_activation;
             a != NULL && !found; a = a->previous)
        {
            for (const _PyInterpreterFrame *f = a->entry.frame.previous;
                 f != NULL && !found; f = f->previous)
            {
                if (f != evaluating && f->ir_words == words) {
                    found = true;
                }
            }
        }
        if (found) {
            break;
        }
    }
    HEAD_UNLOCK(interp->runtime);
    return found;
}

/* Whether a thread of interp may still run unit, which is on the dead list
 * or superseded. Checks frame_running for all units (not only superseded
 * ones) so a retired or invalidated unit with a live native fast_call
 * ancestor on any thread's frame chain is never unmapped prematurely. */
static bool
may_run(PyInterpreterState *interp, const _PyJitUnit *unit,
        const _PyInterpreterFrame *evaluating)
{
    return in_departure_window(interp) ||
           _PyEval_HasSuspendedActivations(interp) ||
           (unit->words != NULL &&
            frame_running(interp, unit->words, evaluating));
}

/* A recompile replaced unit (pycore_jit.h): free it now if no thread can
 * run it, otherwise divert its entries and leave it on the dead list */
static void
supersede(PyInterpreterState *interp, _PyJitUnit *unit,
          _PyInterpreterFrame *evaluating)
{
    assert(unit->older == NULL && !unit->superseded);
    jit_live_sub_tier1(interp, unit);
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
    if (in_departure_window(interp) || _PyEval_HasSuspendedActivations(interp)) {
        return;
    }
    _PyJitUnit **link = &interp->ceval.jit_dead;
    while (*link != NULL) {
        _PyJitUnit *unit = *link;
        if (unit->words != NULL &&
            frame_running(interp, unit->words, evaluating))
        {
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
    if (in_departure_window(interp) || _PyEval_HasSuspendedActivations(interp)) {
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
_PyJit_RetireUnitForUpgrade(_PyCodeExec *exec)
{
    if (exec == NULL) {
        return;
    }
    if (exec->jit_unit != NULL && !exec->jit_unit->superseded) {
        PyThreadState *tstate = _PyThreadState_GET();
        if (tstate != NULL && tstate->interp != NULL) {
            jit_live_sub_tier1(tstate->interp, exec->jit_unit);
        }
        exec->jit_unit->superseded = 1;
    }
    _PyJit_FreeUnits(exec);
}

void
_PyJit_FreeUnits(_PyCodeExec *exec)
{
    _PyJitUnit *unit = exec->jit_unit;
    assert(unit != NULL || exec->trace_entries == NULL);
    /* The words go with the exec: no head to give back */
    exec->jit_entries = NULL;
    exec->jit_entry0 = NULL;
    exec->jit_fast_entry = NULL;
    exec->jit_fast_entry_tuple2 = NULL;
    exec->jit_leaf_entry = NULL;
    exec->jit_leaf_pure = 0;
    exec->jit_unit = NULL;
    _PyMethodJit_DetachCallSites(exec);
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

int
_PyJit_IsLiveExec(PyInterpreterState *interp, const _PyCodeExec *exec)
{
    return _PyMethodJit_IsLiveExec(interp, exec);
}

void
_PyJit_FiniInterpreter(PyInterpreterState *interp)
{
    free_chain(interp, interp->ceval.jit_dead);
    interp->ceval.jit_dead = NULL;
    _PyJitIntrinsic_FiniInterpreter(interp);
    _PyMethodJit_FiniInterpreter(interp);
}

#endif  /* _PY_JIT_SUPPORTED */
