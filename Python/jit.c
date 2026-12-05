/* The baseline JIT: units, warm-up and frame switches
 * (Include/internal/pycore_jit.h).
 *
 * A unit is a copy of each head word's stencil, the interpreter's own arm
 * compiled once more with the word's fields and the arm's exits as holes
 * (Python/jit_stencils.c), in word order, with the holes patched
 * (bind_hole()).  The copies run in the evaluator's tail-call convention on
 * the driver's frame; code memory is Python/jit_memory.c's. */

#include "Python.h"
#include "pycore_ceval.h"           // _PyEvalActivation
#include "pycore_initconfig.h"      // _Py_GetEnv()
#include "pycore_interpframe.h"     // _PyFrame_Exec()
#include "pycore_ir.h"
#include "pycore_jit.h"
#include "pycore_jit_unwind.h"
#include "pycore_method_jit.h"
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "pycore_rop_metadata.h"    // ROP_HANDLER_Resume_Warm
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

static int
tier_named(const char *value)
{
    if (strcmp(value, "cnp") == 0) {
        return _PyJIT_TIER_BASELINE;
    }
    if (strcmp(value, "method") == 0) {
        return _PyJIT_TIER_METHOD;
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
    int tier = _PyJIT_TIER_BASELINE;
    const wchar_t *tier_opt = _Py_get_xoption(&config->xoptions, L"jit_tier");
    if (tier_opt != NULL) {
        const wchar_t *sep = wcschr(tier_opt, L'=');
        char tval[16] = "";
        if (sep != NULL && wcslen(sep + 1) < sizeof(tval)) {
            for (size_t i = 0; sep[1 + i] != L'\0'; i++) {
                tval[i] = sep[1 + i] < 128 ? (char)sep[1 + i] : '?';
            }
        }
        tier = tier_named(tval);
        if (tier < 0) {
            return _PyStatus_ERR("-X jit_tier: expected cnp or method");
        }
    }
    else {
        const char *tenv = _Py_GetEnv(config->use_environment, "PYTHON_JIT_TIER");
        if (tenv != NULL) {
            tier = tier_named(tenv);
            if (tier < 0) {
                return _PyStatus_ERR("PYTHON_JIT_TIER: expected cnp or method");
            }
        }
    }
    interp->ceval.jit_tier = tier;
#ifdef _PY_JIT_SUPPORTED
    PyStatus method_status = _PyMethodJit_InitConfig(config);
    if (_PyStatus_EXCEPTION(method_status)) {
        return method_status;
    }
#endif
    interp->ceval.jit_warmup = mode == _PyJIT_ALWAYS ? 1 : _PyJIT_WARMUP;
    interp->ceval.jit_max_deopts = mode == _PyJIT_ALWAYS
        ? _PyJIT_MAX_COMPILES : _PyJIT_MAX_DEOPTS_ON;
    interp->ceval.jit_warmup_over = _PyJIT_WARMUP_OVER;
    interp->ceval.jit_code_budget = mode == _PyJIT_ON ? _PyJIT_CODE_BUDGET : UINT64_MAX;
    /* Measurement knobs, honoured under on: PYTHON_JIT_WARMUP=N, the
     * warm-up events before a code compiles; PYTHON_JIT_WARMUP_OVER=N, the
     * warm-up once the copies pass PYTHON_JIT_CODE_BUDGET=N bytes (0: no
     * budget) */
    uint64_t value;
    int rc = env_number(config, "PYTHON_JIT_WARMUP", 1, UINT32_MAX, &value);
    if (rc < 0) {
        return _PyStatus_ERR("PYTHON_JIT_WARMUP: expected an integer in 1..2**32-1");
    }
    if (rc > 0 && mode == _PyJIT_ON) {
        interp->ceval.jit_warmup = (uint32_t)value;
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

/* The baseline JIT's word copies: the interpreter's arms, compiled once more
 * as stencils (Python/jit_stencils.c, Tools/jit/stencils.py) */
#include "ceval_tail.h"             // _PyEval_JitDispatch() and the other exits
#include "pycore_jit_support.h"     // _PyJit_StencilTable, the support image

static_assert(_PyJIT_EXIT_KINDS <= Py_ARRAY_LENGTH(((struct _ceval_state *)0)->jit_exits),
              "interp->ceval.jit_exits holds every exit kind");

/* The code of exec compiles no more: it failed to place, or was declined */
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

/* The static target of the word at i, a head word, or -1 */
static int
static_target(const _PyIRWord *words, uint32_t i)
{
    _PyIRWord w = words[i];
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(w));
    if (fmt->flags & _PyIR_NAMES_TARGET) {
        return -1;
    }
    if (fmt->flags & _PyIR_JUMPS) {
        return (int)IR_CD(w);
    }
    if (fmt->flags & _PyIR_FORWARD) {
        return (int)i + 1 + _PyIR_FormatDistance(fmt, w);
    }
    return -1;
}

int
_PyJit_GenericOf(int handler)
{
    int generic = _PyJit_StencilTable[handler].generic;
    /* A word that the family's generic arm names runs that arm */
    return generic >= 0 ? generic : handler;
}

/* A stub's rows at offset base: the CIE's rule, which holds at every
 * copy's start */
static void
stub_rows(_PyJitUnwind *u, size_t *at, uint32_t *saved, size_t base)
{
    assert(base >= *at);
    _PyJitUnwind_Advance(u, (uint32_t)(base - *at));
    *at = base;
    for (unsigned reg = 0; reg < 32; reg++) {
        if (reg != DWRF_REG_RA && (*saved & (1u << reg))) {
            _PyJitUnwind_Restore(u, reg);
        }
    }
    *saved = 0;
    _PyJitUnwind_DefCfa(u, DWRF_REG_SP, 8);
}

/* Where one copy of a stencil goes in the unit */
typedef struct {
    const _PyJitStencil *stencil;   // NULL: no such copy
    uint32_t hot;                   // offsets in the block
    uint32_t cold;
    uint32_t data;
    uint32_t hot_size;              // the hot part as copied (trimmed)
} placement;

/* Where each head word's copies go in the unit, by word index */
typedef struct {
    /* The word's copy: its stencil is NULL for a stub (STUB below), whose
     * hot offset is set, and for a declared gap */
    placement copy;
    /* The copy of its family's generic stencil that its MISS goes to
     * (word_has_missed()), or none */
    placement miss;
    uint8_t stub;
    /* The copy's backedge counter (Jump.Warm), taken from the trace
     * manager's slab, or NULL */
    _PyTraceSlot *slot;
} word_copy;

/* The hot part of stencil ends in jmp _JIT_CONTINUE: a copy that the next
 * word's copy follows leaves the jump out */
static int
ends_in_continue(const _PyJitStencil *st)
{
    const _PyJitPart *hot = &st->parts[_PyJit_PART_HOT];
    for (uint16_t k = 0; k < st->nholes; k++) {
        const _PyJitHole *h = &st->holes[k];
        if (h->part == _PyJit_PART_HOT && h->kind == _PyJit_HOLE_CONTINUE &&
            h->offset + 4 == hot->size && hot->bytes[h->offset - 1] == 0xE9)
        {
            return 1;
        }
    }
    return 0;
}

/* The stub of a word that had not run when its unit compiled: the
 * endbr64 that every copy starts with, so that divert_copy() can patch it as
 * any copy, and a jmp to _PyEval_JitStub() */
#define STUB_SIZE 9

/* The state of one unit's compilation */
typedef struct {
    PyCodeObject *code;
    _PyCodeExec *exec;
    int stubs;                      // compile the words that have not run as stubs
    const _PyIRWord *words;
    uint32_t nwords;
    word_copy *copies;
    uint8_t *base;                  // the block
    uint64_t via_plt;
    uint32_t nstubs;
    uint32_t nmiss;                 // the generic copies that misses go to
} _PyJitCompiler;

/* The address of word j's copy, or 0 if it has none */
static uintptr_t
copy_of(const _PyJitCompiler *c, int64_t j)
{
    if (j < 0 || j >= c->nwords ||
        (c->copies[j].copy.stencil == NULL && !c->copies[j].stub)) {
        return 0;
    }
    return (uintptr_t)(c->base + c->copies[j].copy.hot);
}

/* What hole h of a copy of word i, placed at pl, is bound to (the plan's
 * section 2): the word's fields, the copies of its successors, the support
 * image and libpython, and the exits into the normal evaluator
 * (Python/ceval_evaluator.h), each of which closes the departure window.
 * Both copies of a word bind alike, but for MISS: the word's copy misses to
 * its generic copy if it has one.  Returns 0 for a hole that
 * _PyJit_PatchExtern() binds. */
static uintptr_t
bind_hole(const _PyJitCompiler *c, uint32_t i, const placement *pl,
          const _PyJitHole *h)
{
    _PyIRWord w = c->words[i];
    const word_copy *wc = &c->copies[i];
    uintptr_t dispatch = (uintptr_t)_PyEval_JitDispatch;
    switch ((_PyJitHoleKind)h->kind) {
        case _PyJit_HOLE_FIELD_A: return IR_A(w);
        case _PyJit_HOLE_FIELD_B: return IR_B(w);
        case _PyJit_HOLE_FIELD_C: return IR_C(w);
        case _PyJit_HOLE_FIELD_D: return IR_D(w);
        case _PyJit_HOLE_CONTINUE: {
            uintptr_t next = copy_of(c, (int64_t)i + _PyIR_WordLength(w));
            return next ? next : dispatch;
        }
        case _PyJit_HOLE_TARGET: {
            uintptr_t target = copy_of(c, static_target(c->words, i));
            return target ? target : dispatch;
        }
        case _PyJit_HOLE_COUNTER:
            assert(wc->slot != NULL);
            return (uintptr_t)wc->slot;
        case _PyJit_HOLE_SWITCH: return dispatch;
        case _PyJit_HOLE_REDIRECT:
        case _PyJit_HOLE_AGAIN: return (uintptr_t)_PyEval_JitInterpret;
        case _PyJit_HOLE_MISS:
            if (pl == &wc->copy && wc->miss.stencil != NULL) {
                return (uintptr_t)(c->base + wc->miss.hot);
            }
            return (uintptr_t)_PyEval_JitMiss;
        case _PyJit_HOLE_PROCESS_ERROR: return (uintptr_t)_PyEval_JitProcessError;
        case _PyJit_HOLE_CLOSE_DISPATCH: return (uintptr_t)_PyEval_JitCloseDispatch;
        case _PyJit_HOLE_GEN_RETURN: return (uintptr_t)_PyEval_JitGenReturn;
        case _PyJit_HOLE_EXTERN: return 0;
        case _PyJit_HOLE_TPOFF: return (uintptr_t)_PyJitSupport_Tpoff(h->symbol);
        case _PyJit_HOLE_PART: {
            uint32_t at = h->target == _PyJit_PART_HOT ? pl->hot
                        : h->target == _PyJit_PART_COLD ? pl->cold : pl->data;
            return (uintptr_t)(c->base + at);
        }
        case _PyJit_HOLE_SUPPORT: return _PyJitSupport_Base();
    }
    Py_UNREACHABLE();
}

/* Copy the parts of a copy of word i, placed at pl, into the block and patch
 * their holes; -1 if a hole does not reach */
static int
copy_word(_PyJitCompiler *c, uint32_t i, const placement *pl)
{
    const _PyJitStencil *st = pl->stencil;
    uint8_t *at[3] = {c->base + pl->hot, c->base + pl->cold, c->base + pl->data};
    memcpy(at[_PyJit_PART_HOT], st->parts[_PyJit_PART_HOT].bytes, pl->hot_size);
    for (int p = _PyJit_PART_COLD; p <= _PyJit_PART_DATA; p++) {
        if (st->parts[p].bytes != NULL) {
            memcpy(at[p], st->parts[p].bytes, st->parts[p].size);
        }
    }
    for (uint16_t k = 0; k < st->nholes; k++) {
        const _PyJitHole *h = &st->holes[k];
        if (h->part == _PyJit_PART_HOT && h->offset >= pl->hot_size) {
            continue;       // the left-out jump to the next copy
        }
        int rc = h->kind == _PyJit_HOLE_EXTERN
            ? _PyJit_PatchExtern(at[h->part], h, &c->via_plt)
            : _PyJit_PatchHole(at[h->part], h, bind_hole(c, i, pl, h));
        if (rc < 0) {
            return -1;
        }
    }
    return 0;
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

static inline void
assert_compiled_sync(const _PyCodeExec *exec)
{
    if (exec->jit_entries != NULL && exec->jit_unit != NULL && exec->jit_unit->nwords > 0) {
        assert(exec->compiled_tier == exec->jit_unit->tier);
        assert(_PyCodeExec_CompiledEntry(exec) == exec->jit_entries[0]);
    }
    else {
        assert(exec->compiled_tier == _PyJIT_TIER_NONE);
        assert(_PyCodeExec_CompiledEntry(exec) == NULL);
    }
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
    if (unit->nwords > 0) {
        _PyCodeExec_SetCompiled(exec, (_PyJitTier)unit->tier, unit->entries[0]);
    }
    else {
        _PyCodeExec_ClearCompiled(exec);
    }
    assert_compiled_sync(exec);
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
    _PyCodeExec_ClearCompiled(exec);
    assert_compiled_sync(exec);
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

/* The bytes that start every copy: the stencils are functions, and GCC opens
 * each with endbr64 */
static const uint8_t ENDBR64[4] = {0xF3, 0x0F, 0x1E, 0xFA};

/* The bytes of a jmp at at to target, which every unit reaches by rel32
 * (_PyJit_PatchHole()) */
static void
jmp_to(uint8_t jmp[5], const uint8_t *at, const void *target)
{
    int64_t rel = (int64_t)((uintptr_t)target - (uintptr_t)(at + 5));
    assert(rel == (int32_t)rel);
    int32_t rel32 = (int32_t)rel;
    jmp[0] = 0xE9;
    memcpy(jmp + 1, &rel32, sizeof(rel32));
}

/* Whether the copy at start begins with a jmp to target after its endbr64 */
static int
jumps_to(const void *start, const void *target)
{
    const uint8_t *at = (const uint8_t *)start + sizeof(ENDBR64);
    int32_t rel32;
    memcpy(&rel32, at + 1, sizeof(rel32));
    return at[0] == 0xE9 && (uintptr_t)(at + 5) + (intptr_t)rel32 == (uintptr_t)target;
}

/* Send each entry to word i's copy in unit to the evaluator: a jmp to
 * _PyEval_JitDiverted(), which runs the word under the arm that it names,
 * over the copy's first instruction after its endbr64.  Every way into the
 * copy (an entry, the copy before it, a branch) arrives at its start with
 * next_instr at the word.  A thread that is inside the copy, at a call that
 * changed the word, returns to a later instruction: no branch of a stencil
 * goes to the bytes that the jmp takes (test_jit_stencils). */
static void
divert_copy(_PyJitUnit *unit, uint32_t i)
{
    if (unit->tier == _PyJIT_TIER_METHOD) {
        _PyMethodJit_DivertWord(unit, i);
        return;
    }
    uint8_t *start = (uint8_t *)unit->entries[i];
    assert(start >= unit->code.start && start < unit->code.start + unit->code.size);
    assert(memcmp(start, ENDBR64, sizeof(ENDBR64)) == 0);
    uint8_t *at = start + sizeof(ENDBR64);
    uint8_t jmp[5];
    jmp_to(jmp, at, (const void *)_PyEval_JitDiverted);
    if (memcmp(at, jmp, sizeof(jmp)) == 0) {
        return;
    }
    if (_PyJitMemory_Patch(at, jmp, sizeof(jmp)) < 0) {
        Py_FatalError("baseline JIT: a changed word's copy cannot be diverted");
    }
}

int
_PyJit_IsDiverted(const _PyJitUnit *unit, uint32_t i)
{
    return unit->arms[i] != 0 &&
           jumps_to(unit->entries[i], (const void *)_PyEval_JitDiverted);
}

int
_PyJit_IsStub(const _PyJitUnit *unit, uint32_t i)
{
    return unit->arms[i] != 0 &&
           jumps_to(unit->entries[i], (const void *)_PyEval_JitStub);
}

/* Whether word i of exec, the executing copy of code, has run since its
 * code was lowered.  It has unless it names the generic arm that lowering
 * chose and its own feedback entry is as lowering left it: cold, with the
 * warm-up counter, which a generic arm advances at its first run, and no
 * stub reached.  A word without an entry of its own counts as run. */
static int
word_has_run(PyCodeObject *code, _PyCodeExec *exec, uint32_t i)
{
    _PyIRWord w = exec->words[i];
    if (_PyIR_DeclaredArm(IR_HANDLER(w)) !=
        _PyIR_DeclaredArm(_PyCode_InstrHandler(code, (int)i))) {
        return 1;
    }
    _PyFbHeader *h = _PyIR_InstrFeedback(code, exec, &exec->words[i]);
    if (h == NULL || h == _PyIR_FbEntry(exec->words, IR_FB_SHARED)) {
        return 1;
    }
    return h->state != FB_COLD || h->jit_reached ||
           h->counter.value_and_backoff != adaptive_counter_warmup().value_and_backoff;
}

/* The generic stencil that word i of exec, the executing copy of code,
 * misses to in its unit, or NULL.  A specialised word whose entry shows
 * misses since its specialisation has one: the entry is polymorphic or
 * megamorphic, its counter has left the cooldown value that the
 * specialisation set (each miss runs the generic arm, which advances it),
 * or a miss of a compiled copy marked it (_PyJit_MissReached()).  Its MISS
 * then goes to a copy of the family's generic stencil, so that the frame
 * stays in compiled code; other misses leave for the evaluator. */
static const _PyJitStencil *
word_has_missed(PyCodeObject *code, _PyCodeExec *exec, uint32_t i)
{
    int handler = IR_HANDLER(exec->words[i]);
    int generic = _PyJit_GenericOf(handler);
    if (generic == handler || _PyJit_StencilTable[generic].name == NULL) {
        return NULL;
    }
    _PyFbHeader *h = _PyIR_InstrFeedback(code, exec, &exec->words[i]);
    if (h == NULL || h == _PyIR_FbEntry(exec->words, IR_FB_SHARED)) {
        return NULL;
    }
    int missed = h->state == FB_POLY || h->state == FB_MEGA || h->jit_missed ||
        h->counter.value_and_backoff != adaptive_counter_cooldown().value_and_backoff;
    return missed ? &_PyJit_StencilTable[generic] : NULL;
}

/* A compiled copy of the word at instr missed.  The word's entry records it
 * (jit_missed), so that the code's next compile gives the word a miss copy
 * (word_has_missed()).  A word that misses for the first time also asks for
 * that compile: the unit is stale, and the next warm-up event recompiles.
 * Such recompiles have a cap of their own per code
 * (_PyJIT_MAX_MISS_RECOMPILES), apart from the deopts, so that a word that
 * starts missing after the deopts are used still gets its copy. */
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

void
_PyJit_StubReached(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   const _PyInstr *instr)
{
    PyCodeObject *code = _PyFrame_GetCode(frame);
    _PyCodeExec *exec = _PyFrame_Exec(frame);
    _PyFbHeader *h = _PyIR_InstrFeedback(code, exec, instr);
    assert(h != NULL);
    h->jit_reached = 1;
    _PyJitUnit *unit = exec->jit_unit;
    if (unit == NULL || unit->invalid != 0 ||
        !compiles_left(exec)) {
        return;
    }
    /* The unit stays published until the stubs reached earn a warm-up;
     * then it is stale with that warm-up earned, and the next warm-up
     * event recompiles (_PyJit_Event()) */
    if (++exec->jit_heat >= tstate->interp->ceval.jit_warmup) {
        mark_stale(unit);
    }
}

/* Word instr of exec's code changed its arm (set_opcode() in
 * Python/specialize.c).  The code's unit compiled the old arm, whose copy
 * reads the feedback as the old arm left it: the copy goes to the evaluator
 * from now on (a unit that a recompile superseded has every copy diverted
 * already, supersede()).  The unit is stale and the next warm-up event
 * recompiles the code.
 * The recompile waits until the code earns another warm-up, so that a code
 * whose words are still settling compiles once they have (V8 backs off
 * reoptimisation the same way).  A code that has used its compiles, or a
 * word that deoptimises once the code has used its recompiles for those
 * (jit_max_deopts), leaves the unit as it is: it runs on, its changed
 * words in the evaluator.  A word whose entry has gone polymorphic or
 * megamorphic (forward) moves up the feedback lattice: to its poly arm, or
 * to its generic arm for good (Python/specialize.c, toward_generic()).
 * The recompile that answers it is not counted against the deopts: the
 * lattice bounds such moves to two per word, and a code whose words settle
 * one by one still compiles them all. */
void
_PyJit_MarkWordChanged(_PyCodeExec *exec, const _PyInstr *instr, int forward)
{
    assert(instr >= exec->words && instr < exec->words + exec->nwords);
    uint32_t i = (uint32_t)(instr - exec->words);
    _PyJitUnit *unit = exec->jit_unit;
    /* No arm is 0: a word without a copy (a gap) has nothing to divert */
    if (unit != NULL && unit->arms[i] != 0 && unit->arms[i] != IR_HANDLER(*instr)) {
        divert_copy(unit, i);
    }
    if (unit == NULL || (unit->invalid & _PyJIT_STALE) ||
        !compiles_left(exec)) {
        return;
    }
    /* A word that the unit compiled as its family's generic arm (or as a
     * stub) has new feedback, as a stub reached has; one that leaves a
     * specialised arm deoptimises, which only jit_max_deopts recompiles
     * answer */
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

/* The hole of kind in a part of st, or NULL */
static const _PyJitHole *
find_hole(const _PyJitStencil *st, _PyJitHoleKind kind, int part)
{
    for (uint16_t k = 0; k < st->nholes; k++) {
        if (st->holes[k].kind == kind && st->holes[k].part == part) {
            return &st->holes[k];
        }
    }
    return NULL;
}

/* Whether the copy counts its executions for the trace manager: only a
 * Jump.Warm copy does, though the stencil of Resume.Warm shares the binding
 * (a code's Resume.Warm heads compile as Resume.Poll) */
static int
counts_backedges(const _PyJitStencil *st)
{
    return find_hole(st, _PyJit_HOLE_COUNTER, _PyJit_PART_HOT) != NULL ||
           find_hole(st, _PyJit_HOLE_COUNTER, _PyJit_PART_COLD) != NULL;
}

/* Take a slot for each counting copy, and make the unit's sites from them:
 * the rel32 of the copy's jump is set once the copies are written */
static int
take_slots(_PyJitCompiler *c, _PyJitUnit *unit, PyInterpreterState *interp)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < c->nwords; i += _PyIR_WordLength(c->words[i])) {
        const _PyJitStencil *st = c->copies[i].copy.stencil;
        n += st != NULL && counts_backedges(st);
    }
    if (n == 0) {
        return 0;
    }
    unit->sites = PyMem_RawCalloc(n, sizeof(unit->sites[0]));
    if (unit->sites == NULL) {
        return -1;
    }
    for (uint32_t i = 0; i < c->nwords; i += _PyIR_WordLength(c->words[i])) {
        const _PyJitStencil *st = c->copies[i].copy.stencil;
        if (st == NULL || !counts_backedges(st)) {
            continue;
        }
        _PyTraceSlot *slot = _PyTrace_SlotAlloc(interp);
        if (slot == NULL) {
            return -1;
        }
        slot->count = INT32_MAX;
        slot->word = i;
        c->copies[i].slot = slot;
        unit->sites[unit->nsites++].slot = slot;
    }
    return 0;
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

/* The jump of each site's copy: the rel32 of its one TARGET hole, which the
 * trace manager rewrites to enter a trace */
static int
locate_jumps(_PyJitCompiler *c, _PyJitUnit *unit)
{
    for (uint32_t k = 0; k < unit->nsites; k++) {
        const word_copy *wc = &c->copies[unit->sites[k].slot->word];
        const _PyJitHole *h = find_hole(wc->copy.stencil, _PyJit_HOLE_TARGET,
                                        _PyJit_PART_HOT);
        if (h == NULL || h->offset < 1 ||
            c->base[wc->copy.hot + h->offset - 1] != 0xE9)
        {
            return -1;
        }
        unit->sites[k].jump = c->base + wc->copy.hot + h->offset;
    }
    return 0;
}

/* The unit's code: each head word's copy, in word order (hot parts, then
 * cold parts), the generic copies that misses go to (hot parts, then cold
 * parts), the jump tables, the entry table, then the unwind info.  Fills
 * unit->code, entries and the byte counts; returns the frame's offset in
 * the block, or 0 if the unit cannot be placed or a hole does not reach. */
static size_t
emit_unit(_PyJitCompiler *c, _PyJitUnit *unit)
{
    const _PyIRWord *words = c->words;
    uint32_t nwords = c->nwords;
    size_t hot = 0, ncfa = 0, nparts = 0;
    for (uint32_t i = 0; i < nwords; i += _PyIR_WordLength(words[i])) {
        word_copy *wc = &c->copies[i];
        const _PyJitStencil *st = &_PyJit_StencilTable[IR_HANDLER(words[i])];
        if (st->name == NULL) {
            /* A declared gap: holes and entries that name the word go to
             * the evaluator, which runs it */
            continue;
        }
        unit->arms[i] = (uint16_t)IR_HANDLER(words[i]);
        wc->copy.hot = (uint32_t)hot;
        if (c->stubs && !word_has_run(c->code, c->exec, i)) {
            wc->stub = 1;
            wc->copy.hot_size = STUB_SIZE;
            hot += STUB_SIZE;
            nparts++;
            continue;
        }
        wc->copy.stencil = st;
        wc->copy.hot_size = st->parts[_PyJit_PART_HOT].size;
        uint32_t next = i + (uint32_t)_PyIR_WordLength(words[i]);
        if (next < nwords && _PyJit_StencilTable[IR_HANDLER(words[next])].name != NULL &&
            ends_in_continue(st))
        {
            wc->copy.hot_size -= 5;
        }
        hot += wc->copy.hot_size;
        wc->miss.stencil = word_has_missed(c->code, c->exec, i);
        if (wc->miss.stencil != NULL) {
            wc->miss.hot_size = wc->miss.stencil->parts[_PyJit_PART_HOT].size;
            c->nmiss++;
        }
        for (int m = 0; m < 2; m++) {
            const _PyJitStencil *s = m ? wc->miss.stencil : st;
            for (int p = _PyJit_PART_HOT; s != NULL && p <= _PyJit_PART_COLD; p++) {
                ncfa += s->parts[p].ncfa;
                nparts += s->parts[p].bytes != NULL;
            }
        }
    }
    /* The runs after the hot copies, each in word order: the copies' cold
     * parts, the generic copies' hot parts and their cold parts */
    size_t cold = _Py_SIZE_ROUND_UP(hot, 16), cold_start = cold;
    for (int run = 0; run < 3; run++) {
        int part = run == 1 ? _PyJit_PART_HOT : _PyJit_PART_COLD;
        for (uint32_t i = 0; i < nwords; i += _PyIR_WordLength(words[i])) {
            placement *pl = run == 0 ? &c->copies[i].copy : &c->copies[i].miss;
            if (pl->stencil == NULL || pl->stencil->parts[part].bytes == NULL) {
                continue;
            }
            if (part == _PyJit_PART_HOT) {
                pl->hot = (uint32_t)cold;
            }
            else {
                pl->cold = (uint32_t)cold;
            }
            cold += pl->stencil->parts[part].size;
        }
    }
    size_t data = _Py_SIZE_ROUND_UP(cold, 4);
    for (int m = 0; m < 2; m++) {
        for (uint32_t i = 0; i < nwords; i += _PyIR_WordLength(words[i])) {
            placement *pl = m ? &c->copies[i].miss : &c->copies[i].copy;
            if (pl->stencil != NULL && pl->stencil->parts[_PyJit_PART_DATA].bytes != NULL) {
                data = _Py_SIZE_ROUND_UP(data, 4);
                pl->data = (uint32_t)data;
                data += pl->stencil->parts[_PyJit_PART_DATA].size;
            }
        }
    }
    size_t entries = _Py_SIZE_ROUND_UP(data, 8);
    size_t code_size = entries + nwords * sizeof(void *);
    if (code_size > UINT32_MAX) {
        return 0;
    }
    /* On failure the caller gives the slots back (compile()) */
    if (take_slots(c, unit, _PyInterpreterState_GET()) < 0) {
        return 0;
    }

    /* The unwind info: every part's own rows, at its place, in the order of
     * the layout */
    size_t bound = _PyJit_FrameBound(nparts, ncfa);
    uint8_t *frame = PyMem_RawMalloc(bound);
    if (frame == NULL) {
        return 0;
    }
    _PyJitUnwind u;
    size_t at = 0;
    uint32_t saved = 0;
    _PyJitUnwind_Begin(&u, frame, code_size);
    for (int run = 0; run < 4; run++) {
        int p = run % 2 ? _PyJit_PART_COLD : _PyJit_PART_HOT;
        for (uint32_t i = 0; i < nwords; i += _PyIR_WordLength(words[i])) {
            const word_copy *wc = &c->copies[i];
            const placement *pl = run < 2 ? &wc->copy : &wc->miss;
            if (run == 0 && wc->stub) {
                stub_rows(&u, &at, &saved, wc->copy.hot);
                continue;
            }
            if (pl->stencil == NULL || pl->stencil->parts[p].bytes == NULL) {
                continue;
            }
            const _PyJitPart *part = &pl->stencil->parts[p];
            if (p == _PyJit_PART_HOT) {
                _PyJit_PartRows(&u, &at, &saved, pl->hot, part, pl->hot_size);
            }
            else {
                _PyJit_PartRows(&u, &at, &saved, pl->cold, part, part->size);
            }
        }
    }
    _PyJitUnwind_End(&u);
    size_t frame_size = _PyJitUnwind_Terminate(&u);
    assert(frame_size <= bound);
    size_t frame_offset = _Py_SIZE_ROUND_UP(code_size, 8);

    if (_PyJitMemory_Alloc(frame_offset + frame_size, &unit->code) < 0) {
        PyMem_RawFree(frame);
        return 0;
    }
    c->base = unit->code.start;
    memset(c->base, 0xCC, frame_offset);
    for (uint32_t i = 0; i < nwords; i += _PyIR_WordLength(words[i])) {
        const word_copy *wc = &c->copies[i];
        if (wc->stub) {
            uint8_t *at = c->base + wc->copy.hot;
            memcpy(at, ENDBR64, sizeof(ENDBR64));
            jmp_to(at + sizeof(ENDBR64), at + sizeof(ENDBR64),
                   (const void *)_PyEval_JitStub);
            c->nstubs++;
            continue;
        }
        if ((wc->copy.stencil != NULL && copy_word(c, i, &wc->copy) < 0) ||
            (wc->miss.stencil != NULL && copy_word(c, i, &wc->miss) < 0))
        {
            PyMem_RawFree(frame);
            _PyJitMemory_Free(&unit->code);
            return 0;
        }
    }
    const void **table = (const void **)(c->base + entries);
    for (uint32_t i = 0; i < nwords; i++) {
        table[i] = (const void *)_PyEval_JitBadEntry;
    }
    for (uint32_t i = 0; i < nwords; i += _PyIR_WordLength(words[i])) {
        uintptr_t copy = copy_of(c, i);
        table[i] = copy ? (const void *)copy : (const void *)_PyEval_JitInterpret;
    }
    memcpy(c->base + frame_offset, frame, frame_size);
    PyMem_RawFree(frame);
    if (locate_jumps(c, unit) < 0) {
        _PyJitMemory_Free(&unit->code);
        return 0;
    }
    if (_PyJitMemory_Seal(&unit->code) < 0) {
        _PyJitMemory_Free(&unit->code);
        return 0;
    }
    unit->entries = (const void *const *)table;
    unit->hot_bytes = (uint32_t)hot;
    unit->cold_bytes = (uint32_t)(data - cold_start);
    unit->miss_copies = c->nmiss;
    return frame_offset;
}

static void
free_unit(PyInterpreterState *interp, _PyJitUnit *unit)
{
    /* The unwinder reads the frame to forget it: deregister before freeing */
    _PyJitUnwind_Deregister(&unit->unwind);
    _PyJitMemory_Free(&unit->code);
    if (interp != NULL) {
        release_sites(interp, unit);
    }
    else {
        /* The slab goes with the interpreter's manager */
        PyMem_RawFree(unit->sites);
    }
    if (unit->tier == _PyJIT_TIER_METHOD) {
        _PyMethodJit_FreeUnit(unit);
    }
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
 * observing evaluator, or cannot be placed. */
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
    int use_method = interp->ceval.jit_tier == _PyJIT_TIER_METHOD;
    if (!use_method && _PyJitSupport_Init() < 0) {
        /* No code memory, or the support image does not reach: no unit
         * will compile */
        never_again(exec);
        return NULL;
    }
    if (use_method && _PyJitMemory_Init() < 0) {
        never_again(exec);
        return NULL;
    }
    const _PyIRWord *words = exec->words;
    uint32_t nwords = exec->nwords;
    _PyJitUnit *unit = PyMem_RawCalloc(1, sizeof(_PyJitUnit));
    word_copy *copies = use_method ? NULL : PyMem_RawCalloc(nwords, sizeof(word_copy));
    uint16_t *arms = PyMem_RawCalloc(nwords, sizeof(uint16_t));
    if (unit == NULL || (!use_method && copies == NULL) || arms == NULL) {
        PyMem_RawFree(unit);
        PyMem_RawFree(copies);
        PyMem_RawFree(arms);
        return NULL;
    }
    unit->tier = (uint8_t)(use_method ? _PyJIT_TIER_METHOD : _PyJIT_TIER_BASELINE);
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
    /* always, a test mode, compiles every word */
    size_t frame_offset = 0;
    uint64_t via_plt = 0;
    if (use_method) {
        frame_offset = _PyMethodJit_Compile(code, exec, unit);
    }
    else {
        _PyJitCompiler c = {.code = code, .exec = exec,
                            .stubs = interp->ceval.jit == _PyJIT_ON,
                            .words = words, .nwords = nwords, .copies = copies};
        frame_offset = emit_unit(&c, unit);
        via_plt = c.via_plt;
        PyMem_RawFree(copies);
    }
    exec->jit_compiles++;
    interp->ceval.jit_compiled_codes += exec->jit_compiles == 1;
    interp->ceval.jit_compiles++;
    interp->ceval.jit_compiled_words += nwords;
    if (frame_offset == 0) {
        /* Out of code memory, or a hole that does not reach: do not try
         * this code again */
        never_again(exec);
        if (unit->warm_heads) {
            rewrite_heads(exec, ROP_HANDLER_Resume_Poll, ROP_HANDLER_Resume_Warm);
        }
        if (live != NULL) {
            publish(exec, live);
        }
        release_sites(interp, unit);
        if (unit->tier == _PyJIT_TIER_METHOD) {
            _PyMethodJit_FreeUnit(unit);
        }
        PyMem_RawFree(unit->arms);
        PyMem_RawFree(unit);
        return NULL;
    }
    interp->ceval.jit_hot_bytes += unit->hot_bytes;
    interp->ceval.jit_cold_bytes += unit->cold_bytes;
    /* A process that has compiled its budget compiles only very hot code
     * from now on */
    if (interp->ceval.jit_hot_bytes + interp->ceval.jit_cold_bytes >
        interp->ceval.jit_code_budget)
    {
        interp->ceval.jit_warmup = Py_MAX(interp->ceval.jit_warmup,
                                          interp->ceval.jit_warmup_over);
    }
    interp->ceval.jit_plt_holes += via_plt;
    _PyJitUnit *old = exec->jit_unit;
    exec->jit_unit = unit;
    publish(exec, unit);
    /* The trace manager binds the new copies, and a trace linked at the
     * old unit's copy moves to the new unit's */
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

/* The most hot bytes of a straight run of copies inside a loop of exec: the
 * copies (or stubs) of consecutive head words between a backward jump's
 * target and the jump, from a branch target or the word after a branch to
 * the next branch, from the stencil table.  A run that is entered runs to
 * its end, so a run longer than the L1i fetches its copies from beyond it
 * each time, and each copy predicts its branches on its own: compiled, it
 * runs slower than the interpreter's one copy of each arm.  Returns 0 if
 * the runs cannot be measured (no memory). */
static size_t
loop_run_bytes(PyCodeObject *code, _PyCodeExec *exec)
{
    const _PyIRWord *words = exec->words;
    uint32_t nwords = exec->nwords;
    /* target[i]: word i is a branch target; loops[i]: the loops that start
     * at word i less those that end before it */
    uint8_t *target = PyMem_RawCalloc(nwords + 1, sizeof(uint8_t));
    int32_t *loops = PyMem_RawCalloc(nwords + 1, sizeof(int32_t));
    if (target == NULL || loops == NULL) {
        PyMem_RawFree(target);
        PyMem_RawFree(loops);
        return 0;
    }
    for (uint32_t i = 0; i < nwords; i += _PyIR_WordLength(words[i])) {
        int t = static_target(words, i);
        if (t < 0) {
            continue;
        }
        target[t] = 1;
        if ((uint32_t)t <= i) {
            loops[t]++;
            loops[i + _PyIR_WordLength(words[i])]--;
        }
    }
    int32_t depth = 0;
    size_t run = 0, most = 0;
    for (uint32_t i = 0; i < nwords; i += _PyIR_WordLength(words[i])) {
        depth += loops[i];
        if (target[i]) {
            run = 0;
        }
        const _PyJitStencil *st = &_PyJit_StencilTable[IR_HANDLER(words[i])];
        if (depth > 0 && st->name != NULL) {
            run += word_has_run(code, exec, i)
                   ? st->parts[_PyJit_PART_HOT].size : STUB_SIZE;
            most = Py_MAX(most, run);
        }
        if (static_target(words, i) >= 0) {
            run = 0;
        }
    }
    PyMem_RawFree(target);
    PyMem_RawFree(loops);
    return most;
}

_PyJitUnit *
_PyJit_Event(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    _PyCodeExec *exec = _PyFrame_Exec(frame);
    assert_compiled_sync(exec);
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
    /* Under on, a code with a straight run of copies in a loop that would
     * not fit the L1i is declined (V8 declines to optimise a function over a
     * size limit), at its first compile or at a recompile whose words grew:
     * a stale unit is retired, so that the code runs in the evaluator
     * rather than through its diverted copies */
    if (tstate->interp->ceval.jit == _PyJIT_ON &&
        tstate->interp->ceval.jit_tier != _PyJIT_TIER_METHOD &&
        loop_run_bytes(code, exec) > _PyJIT_MAX_RUN_BYTES) {
        if (unit != NULL) {
            _PyJit_Retire(exec);
        }
        never_again(exec);
        tstate->interp->ceval.jit_declined++;
        return NULL;
    }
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
 * a frame chain runs no copy: it goes on through the published entries
 * when control returns to it. */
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

/* Send every copy of unit to the evaluator at its start, as divert_copy()
 * does, in one write of the block */
static void
divert_all(_PyJitUnit *unit)
{
    if (unit->tier == _PyJIT_TIER_METHOD) {
        _PyMethodJit_DivertAll(unit);
        return;
    }
    if (_PyJitMemory_Unseal(&unit->code) < 0) {
        Py_FatalError("baseline JIT: a superseded unit cannot be diverted");
    }
    for (uint32_t i = 0; i < unit->nwords; i++) {
        if (unit->arms[i] == 0) {
            continue;
        }
        uint8_t *at = (uint8_t *)unit->entries[i] + sizeof(ENDBR64);
        jmp_to(at, at, (const void *)_PyEval_JitDiverted);
    }
    if (_PyJitMemory_Seal(&unit->code) < 0) {
        Py_FatalError("baseline JIT: a superseded unit cannot be sealed");
    }
}

/* A recompile replaced unit (pycore_jit.h): free it now if no thread can
 * run it, otherwise divert its copies and leave it on the dead list */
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
    divert_all(unit);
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
    _PyCodeExec_ClearCompiled(exec);
    assert_compiled_sync(exec);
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
