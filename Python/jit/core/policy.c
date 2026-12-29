/*
 * Cross-tier compilation admission, calibrated linear payback warmup,
 * V8/Warp feedback-maturity gating, static LIGHT/FULL effort selection,
 * hard executable code-byte cap, and 4-state repair arbitration implementing
 * core/api/jit_policy.h.
 *
 * All per-code policy state lives directly in _PyCodeExec.jit_state (embedded
 * with the execution image — zero shadow hash tables, zero eviction bugs, and
 * zero recycled-pointer corruption). Loop-level trace admission, post-opt
 * profitability, and OSR blacklisting live in trace/policy.c.
 */

#include "Python.h"
#include "pycore_ceval.h"           // _PyIsPerfTrampolineActive()
#include "pycore_code.h"            // _PyCode_IsObserved()
#include "pycore_interp.h"          // PyInterpreterState
#include "pycore_jit.h"
#include "pycore_jit_config.h"
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "jit_policy.h"

#include <limits.h>
#include <string.h>

void
_PyJit_BumpPolicyGen(PyInterpreterState *interp)
{
    uint64_t next = interp->ceval.jit_policy_gen + 1ULL;
    if (next == 0ULL) {
        next = 1ULL;
    }
    interp->ceval.jit_policy_gen = next;
}

static inline int
is_importing(const PyInterpreterState *interp)
{
    return interp != NULL && interp->imports.find_and_load.import_level > 0;
}

static inline int
has_global_monitors(const PyInterpreterState *interp)
{
    for (int e = 0; e < _PY_MONITORING_UNGROUPED_EVENTS; e++) {
        if (interp->monitors.tools[e] != 0) {
            return 1;
        }
    }
    return 0;
}

static inline int
has_pep523_eval_hook(const PyInterpreterState *interp)
{
    /* The built-in Linux perf trampoline installs itself in interp->eval_frame
     * solely for frame-symbol emission; JIT units emit their own py::jit:
     * entries and must remain enabled under -X perf. */
    return interp->eval_frame != NULL && !_PyIsPerfTrampolineActive();
}

/* Frozen importlib bootstrap modules run import plumbing during startup and
 * rarely dominate steady-state user workloads; under default jit=on we skip
 * JIT-compiling them. Under jit=always (test mode) they compile normally. */
static int
is_frozen_importlib(const PyCodeObject *co)
{
    if (co == NULL || co->co_filename == NULL || !PyUnicode_Check(co->co_filename)) {
        return 0;
    }
    if (!PyUnicode_IS_ASCII(co->co_filename)) {
        return 0;
    }
    Py_ssize_t len = PyUnicode_GET_LENGTH(co->co_filename);
    static const char prefix[] = "<frozen importlib.";
    const Py_ssize_t plen = (Py_ssize_t)(sizeof(prefix) - 1);
    if (len < plen) {
        return 0;
    }
    return memcmp(PyUnicode_1BYTE_DATA(co->co_filename), prefix, (size_t)plen) == 0;
}

_PyJitLowerMode
_PyJitPolicy_LowerMode(const PyInterpreterState *interp, const PyCodeObject *co)
{
    if (co == NULL) {
        return _PyJIT_LOWER_OPT;
    }
    if (interp != NULL) {
        const _PyJitConfig *cfg = &interp->ceval.jit_config;
        if (cfg->regcfg_dump || has_global_monitors(interp)) {
            return _PyJIT_LOWER_OPT;
        }
    }
    if ((co->co_flags & CO_OPTIMIZED) == 0) {
        return _PyJIT_LOWER_FAST;
    }
    if (interp != NULL && interp->ceval.jit_config.jit == _PyJIT_ALWAYS) {
        return _PyJIT_LOWER_OPT;
    }
#ifndef Py_GIL_DISABLED
    if (interp != NULL &&
        (co->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) == 0 &&
        co->_co_monitoring == NULL &&
        !_PyCode_IsObserved((PyCodeObject *)co) &&
        !has_global_monitors(interp))
    {
        if (interp->ceval.jit_config.jit == _PyJIT_ON) {
            if (is_frozen_importlib(co)) {
                return _PyJIT_LOWER_FAST;
            }
            return _PyJIT_LOWER_FAST_LOOPFREE;
        }
        if (interp->ceval.jit_config.jit == _PyJIT_OFF) {
            if (is_frozen_importlib(co)) {
                return _PyJIT_LOWER_FAST;
            }
            if (interp->imports.find_and_load.import_level > 0) {
                return _PyJIT_LOWER_FAST_LOOPFREE;
            }
        }
    }
#endif
    return _PyJIT_LOWER_OPT;
}

int
_PyJit_UseFastLowering(const PyInterpreterState *interp, const PyCodeObject *co)
{
    _PyJitLowerMode mode = _PyJitPolicy_LowerMode(interp, co);
    if (mode == _PyJIT_LOWER_FAST) {
        return 1;
    }
    if (mode == _PyJIT_LOWER_FAST_LOOPFREE) {
        return 2;
    }
    return 0;
}

#ifdef _PY_JIT_SUPPORTED

/* ---- Calibrated Method-JIT Policy Constants ---- */

/* Hard per-method IR word ceiling enforced even under PYTHON_JIT=always. */
#define _PyJIT_METHOD_MAX_WORDS           8192u

/* Empirical linear payback admission:
 *   credit_words = clamp(exec->nwords, 16, 128)
 *   target       = clamp(predicted_blocks * 6000 / credit_words, 1024, 65536)
 * Empirically calibrated: pre-opt predicted_blocks is ~1.5x post-opt blocks,
 * so PAYBACK=6000 on predicted_blocks matches ~9000 on post-opt blocks. */
#define _PyJIT_PAYBACK_RATIO              6000ULL
#define _PyJIT_PAYBACK_MIN_WORDS            16u
#define _PyJIT_PAYBACK_MAX_WORDS           128u
#define _PyJIT_WARMUP_MIN                 1024u
#define _PyJIT_WARMUP_MAX                65536u

/* 4x compiled-caller boundary credit: quarter admission threshold (down to
 * _PyJIT_WARMUP_MIN) for small/medium callees (<= 512 pre-opt predicted
 * blocks, ~<= 340 post-opt blocks) once >= 16 compiled->interpreted
 * EXIT_SWITCH crossings have occurred. Keeping PAYBACK=6000 untouched for
 * isolated callers protects cold setup/one-shot workloads (sqlalchemy, 2to3),
 * while 4x boundary credit eliminates compiled->interpreted EXIT_SWITCH bleed
 * across hot call graphs (html5lib, dulwich, django_template, argparse). */
#define _PyJIT_BOUNDARY_CREDIT_HITS         16u
#define _PyJIT_BOUNDARY_CREDIT_MAX_BLOCKS  512u
#define _PyJIT_BOUNDARY_CREDIT_SHIFT         2u

/* V8/Warp feedback-maturity delay: if feedback mutated in the final 1/8 of
 * the warmup window, extend threshold by 1/4 (at most 2 extensions). */
#define _PyJIT_MAX_MATURITY_DELAYS           2u

/* Static LIGHT vs FULL optimization effort cutoff (expanded CFG blocks).
 * LIGHT keeps linear O(N) PinnedLocals, ForwardSlots, KnownZero, and
 * _PyMethodJit_AnnotateLoops ON, skipping only quadratic passes
 * (DomOpt / PEA / ElideRcPost / SinkCopies). */
#define _PyJIT_EFFORT_LIGHT_BLOCKS        1024u
#define _PyJIT_EFFORT_ALWAYS_LIGHT_BLOCKS 2048u

/* Weighted repair-credit contributions for the 4-state repair machine. */
#define _PyJIT_CREDIT_MISS                   8u
#define _PyJIT_CREDIT_DIVERT                16u
#define _PyJIT_REPAIR_CREDIT_MIN_BLOCKS     64u
#define _PyJIT_REPAIR_CREDIT_PER_BLOCK       4ULL
#define _PyJIT_REPAIR_CREDIT_MAX         65536ULL

/* ---- Minimal per-interpreter compile-time telemetry ---- */

#define JIT_POLICY_MAX_INTERPS 16

typedef struct {
    int64_t  interp_id;
    uint8_t  in_use;
    uint64_t compile_ns;
} JitInterpStats;

static JitInterpStats jit_policy_interps[JIT_POLICY_MAX_INTERPS];

static JitInterpStats *
policy_interp_find(const PyInterpreterState *interp, int create)
{
    if (interp == NULL) {
        return NULL;
    }
    int64_t id = interp->id;
    if (id == 0) {
        JitInterpStats *s0 = &jit_policy_interps[0];
        if (!s0->in_use && create) {
            s0->interp_id = 0;
            s0->in_use = 1;
            s0->compile_ns = 0;
        }
        return s0->in_use ? s0 : NULL;
    }
    int free_idx = -1;
    for (int i = 1; i < JIT_POLICY_MAX_INTERPS; i++) {
        if (jit_policy_interps[i].in_use) {
            if (jit_policy_interps[i].interp_id == id) {
                return &jit_policy_interps[i];
            }
        }
        else if (free_idx < 0) {
            free_idx = i;
        }
    }
    if (!create || free_idx < 0) {
        return NULL;
    }
    JitInterpStats *slot = &jit_policy_interps[free_idx];
    slot->interp_id = id;
    slot->in_use = 1;
    slot->compile_ns = 0;
    return slot;
}

void
_PyJitPolicy_InitInterpreter(const PyInterpreterState *interp)
{
    JitInterpStats *slot = policy_interp_find(interp, 1);
    if (slot != NULL) {
        slot->compile_ns = 0;
    }
}

void
_PyJitPolicy_FiniInterpreter(const PyInterpreterState *interp)
{
    JitInterpStats *slot = policy_interp_find(interp, 0);
    if (slot != NULL) {
        slot->in_use = 0;
        slot->interp_id = 0;
        slot->compile_ns = 0;
    }
}

uint64_t
_PyJitPolicy_MethodCompileNs(const PyInterpreterState *interp)
{
    const JitInterpStats *s = policy_interp_find(interp, 0);
    return s != NULL ? s->compile_ns : 0ULL;
}

uint32_t
_PyJit_GetSpendBand(const PyInterpreterState *Py_UNUSED(interp))
{
    return 0u;
}

uint64_t
_PyJit_GetTotalCompileUs(const PyInterpreterState *interp)
{
    return _PyJitPolicy_MethodCompileNs(interp) / 1000ULL;
}

const char *
_PyJit_EffortName(uint8_t effort)
{
    switch ((_PyJitCompileEffort)effort) {
        case _PyJIT_EFFORT_LIGHT:
            return "light";
        case _PyJIT_EFFORT_FULL:
        default:
            return "full";
    }
}

const char *
_PyJit_StateName(uint8_t state)
{
    switch ((_PyJitExecLifecycleState)state) {
        case _PyJIT_STATE_COUNTING:
            return "counting";
        case _PyJIT_STATE_COMPILED:
            return "compiled";
        case _PyJIT_STATE_PARKED:
            return "parked";
        case _PyJIT_STATE_DEAD:
            return "dead";
        default:
            return "unknown";
    }
}

/* ---- Hard executable code-byte cap ---- */

static int
over_code_cap(const PyInterpreterState *interp)
{
    if (interp == NULL) {
        return 0;
    }
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    if (cfg->jit_code_budget == UINT64_MAX) {
        return 0;
    }
    return interp->ceval.jit_live_hot_bytes > cfg->jit_code_budget ||
           interp->ceval.jit_live_cold_bytes > _PyJIT_COLD_BUDGET;
}

void
_PyJitPolicy_UpdateWarmup(PyInterpreterState *interp)
{
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    if (cfg->jit == _PyJIT_OFF) {
        return;
    }
    uint32_t over = over_code_cap(interp) ? 1u : 0u;
    uint32_t old_warmup = interp->ceval.jit_warmup;
    interp->ceval.jit_warmup = over
        ? Py_MAX(cfg->jit_warmup_base, cfg->jit_warmup_over)
        : cfg->jit_warmup_base;
    if (over != interp->ceval.jit_policy_band ||
        interp->ceval.jit_warmup != old_warmup)
    {
        interp->ceval.jit_policy_band = over;
        _PyJit_BumpPolicyGen(interp);
    }
}

/* Default linear payback admission applies under normal jit=on when the user
 * did not override PYTHON_JIT_WARMUP or enable PYTHON_TRACE=always. */
static int
default_admission_active(const PyInterpreterState *interp)
{
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    return cfg->jit == _PyJIT_ON &&
           cfg->jit_warmup_base == _PyJIT_WARMUP &&
           cfg->trace_mode < _PyTRACE_ALWAYS;
}

/* ---- Per-code compile cap & effort selection ---- */

static uint32_t
policy_exec_compile_cap(const PyInterpreterState *interp,
                        const _PyCodeExec *exec)
{
    int default_on = (interp != NULL &&
                      interp->ceval.jit_config.jit == _PyJIT_ON &&
                      interp->ceval.jit_warmup >= _PyJIT_WARMUP);
    if (!default_on) {
        /* Test modes (jit=always or explicit low warmup) preserve the full
         * test cap plus 1 miss-repair slot. */
        return _PyJIT_MAX_COMPILES +
               ((exec != NULL && exec->jit_miss_recompiles > 0) ? 1u : 0u);
    }
    /* Default jit=on: 4 compiles, plus 1 final repair slot when Step 3
     * disables inlining so the caller always completes its no-inline compile. */
    uint32_t cap = _PyJIT_MAX_COMPILES_ON;
    if (exec != NULL &&
        (exec->jit_state.flags & _PyJIT_EXEC_F_DISABLE_INLINE) != 0)
    {
        cap += 1u;
    }
    return cap;
}

int
_PyJitPolicy_CompilesLeft(const _PyCodeExec *exec)
{
    if (exec == NULL ||
        exec->jit_state.state == _PyJIT_STATE_DEAD ||
        exec->jit_state.state == _PyJIT_STATE_PARKED)
    {
        return 0;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    return exec->jit_compiles < policy_exec_compile_cap(interp, exec);
}

_PyJitCompileEffort
_PyJitPolicy_SelectEffort(const PyInterpreterState *interp,
                          const _PyCodeExec *Py_UNUSED(exec),
                          uint32_t expanded_blocks,
                          uint32_t Py_UNUSED(loop_sites))
{
    if (interp == NULL) {
        return _PyJIT_EFFORT_FULL;
    }
    if (!default_admission_active(interp)) {
        return expanded_blocks > _PyJIT_EFFORT_ALWAYS_LIGHT_BLOCKS
            ? _PyJIT_EFFORT_LIGHT : _PyJIT_EFFORT_FULL;
    }
    /* One static CFG-size cutoff: <= 1024 expanded blocks -> FULL, > 1024 -> LIGHT. */
    return expanded_blocks > _PyJIT_EFFORT_LIGHT_BLOCKS
        ? _PyJIT_EFFORT_LIGHT : _PyJIT_EFFORT_FULL;
}

void
_PyJitPolicy_RecordMethodCompile(PyInterpreterState *interp,
                                 _PyCodeExec *exec,
                                 uint64_t compile_ns,
                                 uint32_t expanded_blocks,
                                 _PyJitCompileEffort Py_UNUSED(effort),
                                 int succeeded)
{
    if (interp == NULL) {
        return;
    }
    JitInterpStats *s = policy_interp_find(interp, 1);
    if (s != NULL) {
        s->compile_ns += compile_ns;
    }
    if (exec != NULL) {
        uint64_t us = compile_ns / 1000ULL;
        exec->jit_state.last_compile_us = us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
        exec->jit_state.last_blocks = expanded_blocks > UINT16_MAX
            ? UINT16_MAX : (uint16_t)expanded_blocks;
        if (succeeded) {
            exec->jit_state.repair_credit = 0u;
        }
    }
    _PyJitPolicy_UpdateWarmup(interp);
}

int
_PyJitPolicy_DisableInlining(const PyInterpreterState *Py_UNUSED(interp),
                             const _PyCodeExec *exec)
{
    return exec != NULL &&
           (exec->jit_state.flags & _PyJIT_EXEC_F_DISABLE_INLINE) != 0;
}

/* ---- Linear Payback Admission & Feedback Maturity ---- */

static uint32_t
linear_payback_threshold(const _PyCodeExec *exec, uint32_t predicted_blocks)
{
    uint32_t credit_words = exec->nwords;
    if (credit_words < _PyJIT_PAYBACK_MIN_WORDS) {
        credit_words = _PyJIT_PAYBACK_MIN_WORDS;
    }
    else if (credit_words > _PyJIT_PAYBACK_MAX_WORDS) {
        credit_words = _PyJIT_PAYBACK_MAX_WORDS;
    }
    uint64_t t = (uint64_t)predicted_blocks * _PyJIT_PAYBACK_RATIO / credit_words;
    /* 4x compiled-caller boundary credit: quarter threshold (down to floor
     * _PyJIT_WARMUP_MIN) for small/medium (<= 512 predicted-block) callees
     * once >= 16 compiled->interpreted EXIT_SWITCH crossings have occurred. */
    uint8_t sw_hits = FT_ATOMIC_LOAD_UINT8_RELAXED(exec->jit_switch_boundary);
    if (sw_hits >= _PyJIT_BOUNDARY_CREDIT_HITS &&
        predicted_blocks <= _PyJIT_BOUNDARY_CREDIT_MAX_BLOCKS)
    {
        t >>= _PyJIT_BOUNDARY_CREDIT_SHIFT;
    }
    if (t < _PyJIT_WARMUP_MIN) {
        t = _PyJIT_WARMUP_MIN;
    }
    else if (t > _PyJIT_WARMUP_MAX) {
        t = _PyJIT_WARMUP_MAX;
    }
    return (uint32_t)t;
}

/* V8/Warp feedback-maturity check: if feedback mutated in the final 1/8 of
 * the warmup window, extend threshold by 1/4 (at most 2 extensions) so we do
 * not compile mid-specialization. */
static int
policy_delay_for_feedback_maturity(PyInterpreterState *interp,
                                   _PyCodeExec *exec,
                                   uint32_t threshold)
{
    _PyJitExecState *st = &exec->jit_state;
    if (st->maturity_delays >= _PyJIT_MAX_MATURITY_DELAYS) {
        return 0;
    }
    if (st->feedback_changes <= st->last_fb_changes) {
        return 0;
    }
    uint32_t recent_win = threshold >> 3;
    if (recent_win < 1u) {
        recent_win = 1u;
    }
    if (exec->jit_heat < st->last_fb_heat ||
        (exec->jit_heat - st->last_fb_heat) > recent_win)
    {
        return 0;
    }
    st->maturity_delays++;
    st->last_fb_changes = st->feedback_changes;
    uint32_t ext = threshold >> 2;
    if (ext < 64u) {
        ext = 64u;
    }
    uint64_t next = (uint64_t)threshold + ext;
    if (next > _PyJIT_WARMUP_MAX) {
        next = _PyJIT_WARMUP_MAX;
    }
    st->threshold = (uint32_t)next;
    exec->jit_eff_warmup = (uint32_t)next;
    exec->jit_policy_gen = interp->ceval.jit_policy_gen;
    return 1;
}

/* ---- 4-State Repair Machine (COUNTING / COMPILED / PARKED / DEAD) ---- */

static uint32_t
repair_credit_threshold(const _PyCodeExec *exec)
{
    uint32_t blocks = exec->jit_state.last_blocks;
    if (blocks < _PyJIT_REPAIR_CREDIT_MIN_BLOCKS) {
        blocks = _PyJIT_REPAIR_CREDIT_MIN_BLOCKS;
    }
    uint32_t step = exec->jit_state.repair_step;
    if (step > 3u) {
        step = 3u;
    }
    uint64_t thresh = (uint64_t)blocks * _PyJIT_REPAIR_CREDIT_PER_BLOCK << step;
    if (thresh > _PyJIT_REPAIR_CREDIT_MAX) {
        thresh = _PyJIT_REPAIR_CREDIT_MAX;
    }
    return (uint32_t)thresh;
}

static inline void
add_repair_credit(_PyJitExecState *st, uint32_t weight)
{
    if (st->repair_credit < UINT32_MAX - weight) {
        st->repair_credit += weight;
    }
    else {
        st->repair_credit = UINT32_MAX;
    }
}

_PyJitRecompileAction
_PyJitPolicy_RequestRecompile(PyInterpreterState *interp,
                              _PyCodeExec *exec,
                              const _PyJitUnit *unit,
                              _PyJitRecompileReason reason,
                              const _PyJitRecompileRequest *req,
                              int32_t *backoff_out)
{
    if (backoff_out != NULL) {
        *backoff_out = 0;
    }
    if (interp == NULL || exec == NULL) {
        return _PyJIT_RECOMP_SILENCE;
    }
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    if (cfg->jit == _PyJIT_OFF) {
        return _PyJIT_RECOMP_SILENCE;
    }
    _PyJitExecState *st = &exec->jit_state;
    if (st->state == _PyJIT_STATE_DEAD) {
        return _PyJIT_RECOMP_SILENCE;
    }
    if (st->state == _PyJIT_STATE_PARKED) {
        return reason == _PyJIT_RECOMPILE_INTERPRET_REPAIR
            ? _PyJIT_RECOMP_SILENCE : _PyJIT_RECOMP_DENY;
    }

    int default_on = (cfg->jit == _PyJIT_ON &&
                      interp->ceval.jit_warmup >= _PyJIT_WARMUP);
    uint32_t cap = policy_exec_compile_cap(interp, exec);

    switch (reason) {
        case _PyJIT_RECOMPILE_SPEC_UPGRADE: {
            if (exec->jit_compiles >= cap) {
                return _PyJIT_RECOMP_DENY;
            }
            int deopt = (req != NULL && (req->flags & _PyJIT_RECOMP_F_DEOPT) != 0);
            if (deopt && exec->jit_deopts >= cfg->jit_max_deopts) {
                return _PyJIT_RECOMP_DENY;
            }
            exec->jit_deopts += (uint8_t)deopt;
            if (st->repair_step == 0u) {
                st->repair_step = 1u;
            }
            st->repair_credit = 0u;
            st->state = _PyJIT_STATE_COUNTING;
            return _PyJIT_RECOMP_ALLOW;
        }

        case _PyJIT_RECOMPILE_MISS_REPAIR: {
            if (!default_on) {
                if (exec->jit_miss_recompiles >= 1u || exec->jit_compiles >= cap) {
                    return _PyJIT_RECOMP_DENY;
                }
                exec->jit_miss_recompiles++;
                st->state = _PyJIT_STATE_COUNTING;
                return _PyJIT_RECOMP_ALLOW;
            }
            int inlined_miss = (req != NULL &&
                                (req->flags & _PyJIT_RECOMP_F_INLINED_MISS) != 0);
            add_repair_credit(st, _PyJIT_CREDIT_MISS);
            if (st->repair_credit < repair_credit_threshold(exec)) {
                return _PyJIT_RECOMP_DENY;
            }
            /* Step progression:
             *   (1) current feedback -> (2) generic at missed sites ->
             *   (3) disable_inline -> (4) PARKED (keep valid unit published). */
            if (inlined_miss && (st->flags & _PyJIT_EXEC_F_DISABLE_INLINE) == 0) {
                if (st->inlined_miss_repairs == 0u &&
                    exec->jit_compiles < _PyJIT_MAX_COMPILES_ON)
                {
                    st->inlined_miss_repairs++;
                    if (st->repair_step < 2u) {
                        st->repair_step++;
                    }
                    st->repair_credit = 0u;
                    st->state = _PyJIT_STATE_COUNTING;
                    if (exec->jit_miss_recompiles < UINT8_MAX) {
                        exec->jit_miss_recompiles++;
                    }
                    return _PyJIT_RECOMP_ALLOW;
                }
                /* Step 3: disable callee inlining on this caller instead of
                 * abandoning or demoting the compiled caller. */
                st->flags |= _PyJIT_EXEC_F_DISABLE_INLINE;
                st->inlined_miss_repairs++;
                st->repair_step = 3u;
                st->repair_credit = 0u;
                st->state = _PyJIT_STATE_COUNTING;
                if (exec->jit_miss_recompiles < UINT8_MAX) {
                    exec->jit_miss_recompiles++;
                }
                return _PyJIT_RECOMP_ALLOW;
            }
            if (st->repair_step < 3u &&
                exec->jit_compiles < cap &&
                exec->jit_miss_recompiles < _PyJIT_MAX_MISS_RECOMPILES)
            {
                st->repair_step++;
                st->repair_credit = 0u;
                st->state = _PyJIT_STATE_COUNTING;
                exec->jit_miss_recompiles++;
                return _PyJIT_RECOMP_ALLOW;
            }
            /* Step 4: PARKED — keep valid compiled unit published! */
            st->repair_step = 4u;
            st->repair_credit = 0u;
            st->state = _PyJIT_STATE_PARKED;
            return _PyJIT_RECOMP_SILENCE;
        }

        case _PyJIT_RECOMPILE_DIVERT_REPAIR: {
            if (!default_on || unit == NULL) {
                return _PyJIT_RECOMP_DENY;
            }
            add_repair_credit(st, _PyJIT_CREDIT_DIVERT);
            if (st->repair_credit < repair_credit_threshold(exec)) {
                return _PyJIT_RECOMP_DENY;
            }
            if (!unit->stale_nongated &&
                st->repair_step < 3u &&
                exec->jit_compiles < cap)
            {
                st->repair_step++;
                st->repair_credit = 0u;
                st->state = _PyJIT_STATE_COUNTING;
                return _PyJIT_RECOMP_ALLOW;
            }
            /* Step 4: PARKED — keep valid compiled unit published! */
            st->repair_step = 4u;
            st->repair_credit = 0u;
            st->state = _PyJIT_STATE_PARKED;
            return _PyJIT_RECOMP_SILENCE;
        }

        case _PyJIT_RECOMPILE_INTERPRET_REPAIR: {
            if (!default_on || req == NULL) {
                return _PyJIT_RECOMP_SILENCE;
            }
            int repairable = (req->flags & _PyJIT_RECOMP_F_REPAIRABLE) != 0;
            /* Never charge pruned non-rejoinable external entries (!CanRejoin). */
            if (!repairable && unit != NULL &&
                req->word_idx < unit->nwords &&
                !_PyJitUnit_CanRejoin(unit, req->word_idx))
            {
                return _PyJIT_RECOMP_DENY;
            }
            /* Unrepairable interpret site or a word that stayed unlowered
             * after a prior repair attempt (e.g. CallKw / DELETE_ATTR /
             * getattr_static): silence polling locally and transition to
             * PARKED while keeping the valid compiled unit published! */
            if (!repairable ||
                st->last_interp_word_p1 == req->word_idx + 1u ||
                st->repair_step >= 3u ||
                exec->jit_compiles >= cap)
            {
                st->repair_credit = 0u;
                st->state = _PyJIT_STATE_PARKED;
                return _PyJIT_RECOMP_SILENCE;
            }
            uint32_t stride = req->evidence_hits > 0
                ? req->evidence_hits : _PyJIT_INTERPRET_SAMPLE_STRIDE;
            add_repair_credit(st, stride);
            if (st->repair_credit < repair_credit_threshold(exec)) {
                return _PyJIT_RECOMP_DENY;
            }
            st->last_interp_word_p1 = req->word_idx + 1u;
            st->repair_step++;
            st->repair_credit = 0u;
            st->state = _PyJIT_STATE_COUNTING;
            return _PyJIT_RECOMP_ALLOW;
        }

        case _PyJIT_RECOMPILE_WARMUP:
        default:
            return exec->jit_compiles < cap
                ? _PyJIT_RECOMP_ALLOW : _PyJIT_RECOMP_DENY;
    }
}

uint32_t
_PyJitPolicy_MethodWarmup(const PyInterpreterState *interp,
                          const PyCodeObject *co)
{
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    if (cfg->jit == _PyJIT_ALWAYS) {
        return interp->ceval.jit_warmup;
    }
    uint64_t warmup = interp->ceval.jit_warmup;
    if (co != NULL) {
        if (is_frozen_importlib(co)) {
            return UINT32_MAX;
        }
        if ((co->co_flags & CO_OPTIMIZED) == 0) {
            warmup *= 8ULL;
        }
    }
    return warmup >= (uint64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)warmup;
}

_PyJitMethodDecision
_PyJitPolicy_OnMethodEvent(PyInterpreterState *interp,
                           const PyCodeObject *co,
                           _PyCodeExec *exec)
{
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    uint64_t pkey = interp->ceval.jit_policy_gen;
    if (cfg->jit == _PyJIT_OFF) {
        if (co != NULL && (co->co_flags & CO_OPTIMIZED) != 0 &&
            (exec->jit_lower_flags &
             (_PyEXEC_F_FAST_LOWERED | _PyEXEC_F_FAST_PINNED |
              _PyEXEC_F_OPT_UPGRADE)) == _PyEXEC_F_FAST_LOWERED)
        {
            if (exec->jit_heat < UINT32_MAX) {
                ++exec->jit_heat;
            }
            if (exec->jit_heat >= _PyJIT_OPT_UPGRADE_WARMUP) {
                exec->jit_lower_flags |= _PyEXEC_F_OPT_UPGRADE;
                exec->jit_eff_warmup = UINT32_MAX;
                exec->jit_policy_gen = pkey;
            }
            else {
                exec->jit_eff_warmup = _PyJIT_OPT_UPGRADE_WARMUP;
                exec->jit_policy_gen = pkey;
            }
            return _PyJIT_DECISION_STAY;
        }
        if (exec->jit_unit == NULL) {
            exec->jit_eff_warmup = UINT32_MAX;
            exec->jit_policy_gen = pkey;
        }
        return _PyJIT_DECISION_STAY;
    }
    if (has_pep523_eval_hook(interp)) {
        if (exec->jit_heat < UINT32_MAX) {
            ++exec->jit_heat;
        }
        if (co != NULL && (co->co_flags & CO_OPTIMIZED) != 0 &&
            (exec->jit_lower_flags &
             (_PyEXEC_F_FAST_LOWERED | _PyEXEC_F_FAST_PINNED)) ==
            _PyEXEC_F_FAST_LOWERED &&
            exec->jit_heat >= _PyJIT_OPT_UPGRADE_WARMUP)
        {
            exec->jit_lower_flags |= _PyEXEC_F_OPT_UPGRADE;
        }
        exec->jit_policy_gen = 0;
        return _PyJIT_DECISION_STAY;
    }
    _PyJitUnit *unit = exec->jit_unit;
    if (exec->jit_state.state == _PyJIT_STATE_DEAD) {
        exec->jit_eff_warmup = UINT32_MAX;
        exec->jit_policy_gen = pkey;
        return _PyJIT_DECISION_STAY;
    }
    if (unit != NULL && unit->invalid == _PyJIT_STALE &&
        !unit->stale_nongated &&
        (!_PyJitPolicy_CompilesLeft(exec) ||
         (default_admission_active(interp) && over_code_cap(interp))))
    {
        return _PyJIT_DECISION_REPRIEVE;
    }
    if (!_PyJitPolicy_CompilesLeft(exec)) {
        if (unit == NULL) {
            exec->jit_eff_warmup = UINT32_MAX;
            exec->jit_policy_gen = pkey;
        }
        return _PyJIT_DECISION_STAY;
    }
    if (unit == NULL && exec->nwords > _PyJIT_METHOD_MAX_WORDS) {
        exec->jit_state.state = _PyJIT_STATE_DEAD;
        exec->jit_eff_warmup = UINT32_MAX;
        exec->jit_policy_gen = pkey;
        return _PyJIT_DECISION_STAY;
    }
    if (cfg->jit == _PyJIT_ON && is_importing(interp)) {
        exec->jit_policy_gen = 0;
        return _PyJIT_DECISION_STAY;
    }
    if (exec->jit_heat < UINT32_MAX) {
        ++exec->jit_heat;
    }
    if (co != NULL && (co->co_flags & CO_OPTIMIZED) != 0 &&
        (exec->jit_lower_flags & (_PyEXEC_F_FAST_LOWERED | _PyEXEC_F_FAST_PINNED)) ==
        _PyEXEC_F_FAST_LOWERED)
    {
        if (exec->jit_heat >= _PyJIT_OPT_UPGRADE_WARMUP) {
            exec->jit_lower_flags |= _PyEXEC_F_OPT_UPGRADE;
        }
    }
    int default_pol = (default_admission_active(interp) &&
                       co != NULL &&
                       (co->co_flags & CO_OPTIMIZED) != 0 &&
                       !is_frozen_importlib(co));
    /* Hard executable code-byte cap under default jit=on: cleanly stop
     * admitting new compiles until live hot code drops back below cap. */
    if (default_pol && unit == NULL && over_code_cap(interp)) {
        exec->jit_eff_warmup = UINT32_MAX;
        exec->jit_policy_gen = pkey;
        return _PyJIT_DECISION_STAY;
    }

    uint32_t threshold;
    if (default_pol) {
        if (unit == NULL && exec->jit_compiles == 0) {
            if ((exec->jit_state.flags & _PyJIT_EXEC_F_ESTIMATED) == 0) {
                threshold = _PyJIT_WARMUP_MIN;
            }
            else {
                uint32_t target = linear_payback_threshold(
                    exec, (uint32_t)exec->jit_state.est_blocks);
                if (exec->jit_state.maturity_delays > 0 &&
                    exec->jit_state.threshold > target)
                {
                    threshold = exec->jit_state.threshold;
                }
                else {
                    exec->jit_state.threshold = target;
                    threshold = target;
                }
            }
        }
        else {
            /* Recompile threshold: a unit that already passed linear payback
             * admission only needs a bounded settle window to recompile
             * instead of sitting unpublished for a full initial payback window. */
            int is_repair = (unit != NULL &&
                             (unit->stale_reason == _PyJIT_STALE_REASON_MISS ||
                              unit->stale_reason == _PyJIT_STALE_REASON_INTERPRET ||
                              unit->stale_reason == _PyJIT_STALE_REASON_DIVERT ||
                              unit->stale_nongated));
            if (is_repair) {
                uint32_t shift = exec->jit_state.repair_step > 2u ? 1u : 0u;
                threshold = _PyJIT_WARMUP_MIN << shift;
            }
            else {
                uint32_t shift = exec->jit_compiles < 2u
                    ? (uint32_t)exec->jit_compiles : 2u;
                threshold = _PyJIT_WARMUP_MIN << shift;
            }
        }
    }
    else {
        threshold = _PyJitPolicy_MethodWarmup(interp, co);
    }

    if (exec->jit_heat < threshold) {
        if (unit == NULL) {
            uint32_t eff = threshold;
            if ((exec->jit_lower_flags &
                 (_PyEXEC_F_FAST_LOWERED | _PyEXEC_F_FAST_PINNED |
                  _PyEXEC_F_OPT_UPGRADE)) == _PyEXEC_F_FAST_LOWERED &&
                eff > _PyJIT_OPT_UPGRADE_WARMUP)
            {
                eff = _PyJIT_OPT_UPGRADE_WARMUP;
            }
            exec->jit_eff_warmup = eff;
            exec->jit_policy_gen = pkey;
        }
        return _PyJIT_DECISION_STAY;
    }

    if (default_pol && unit == NULL && exec->jit_compiles == 0 &&
        (exec->jit_state.flags & _PyJIT_EXEC_F_ESTIMATED) == 0)
    {
        return _PyJIT_DECISION_ESTIMATE_T2;
    }
    if (default_pol && unit == NULL && exec->jit_compiles == 0) {
        if (policy_delay_for_feedback_maturity(interp, exec, threshold)) {
            return _PyJIT_DECISION_STAY;
        }
    }

    exec->jit_heat = 0;
    FT_ATOMIC_STORE_UINT8_RELAXED(exec->jit_switch_boundary, 0u);
    exec->jit_policy_gen = 0;
    return _PyJIT_DECISION_COMPILE_T2;
}

int
_PyJitPolicy_AcceptCompileEstimate(PyInterpreterState *interp,
                                   const PyCodeObject *Py_UNUSED(co),
                                   _PyCodeExec *exec,
                                   const _PyJitCompileEstimate *est)
{
    uint32_t pred_blocks = est->predicted_blocks > 0u ? est->predicted_blocks : 1u;
    exec->jit_state.est_blocks = pred_blocks > UINT16_MAX
        ? UINT16_MAX : (uint16_t)pred_blocks;
    exec->jit_state.flags |= _PyJIT_EXEC_F_ESTIMATED;

    if (default_admission_active(interp)) {
        if (over_code_cap(interp)) {
            exec->jit_eff_warmup = UINT32_MAX;
            exec->jit_policy_gen = interp->ceval.jit_policy_gen;
            return 0;
        }
        uint32_t target = linear_payback_threshold(exec, pred_blocks);
        exec->jit_state.threshold = target;
        if (exec->jit_heat < target) {
            exec->jit_eff_warmup = target;
            exec->jit_policy_gen = interp->ceval.jit_policy_gen;
            return 0;
        }
        if (policy_delay_for_feedback_maturity(interp, exec, target)) {
            return 0;
        }
    }

    exec->jit_heat = 0;
    FT_ATOMIC_STORE_UINT8_RELAXED(exec->jit_switch_boundary, 0u);
    exec->jit_policy_gen = 0;
    return 1;
}

int
_PyJitPolicy_AllowTraceRoot(const PyInterpreterState *interp,
                            const PyCodeObject *co)
{
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    if (cfg->jit == _PyJIT_OFF || has_pep523_eval_hook(interp)) {
        return 0;
    }
    if (cfg->jit == _PyJIT_ON && cfg->trace_mode == _PyTRACE_ON &&
        (is_frozen_importlib(co) || is_importing(interp)))
    {
        return 0;
    }
    return 1;
}

#endif  /* _PY_JIT_SUPPORTED */
