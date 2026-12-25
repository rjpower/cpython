/*
 * Target-neutral lowering plans and shared backend policy helpers used by both
 * x86-64 and AArch64 backends (Python/jit/backends/{x86_64,aarch64}/).
 *
 * Centralizes integer comparison decoding (_PyJitTarget_PlanCompare), the
 * unified callee-saved register budget (_PyMethodTarget_SolveRegBudget),
 * uncounted-constant and val.AsObject tag-strip planning, the Method-JIT
 * pinned-local / multi-use predicate-fusion preamble
 * (_PyMethodTarget_LowerCommonOp), shared close-stub placement and lookup
 * (_PyJitTarget_GetTypedCloseStub / _PyJitTarget_GetDeallocTrampoline), and
 * trace exit fast-link lifecycle (_PyTraceTarget_LinkExit / LinkMethodExit /
 * UnlinkExit / CommitExitLink).
 */

#include "Python.h"
#include "pycore_jit_memory.h"
#include "pycore_lock.h"
#include "pycore_value.h"           // PyValue, PyValue_IsNull, _PyValue_OwnsCountNotNull

#ifdef _PY_JIT_SUPPORTED

#include "jit_asm.h"
#define PYJIT_ALLOW_IR_IMPL 1
#include "ir_impl.h"
#include "jit_method_target.h"
#include "jit_target.h"
#include "jit_trace_target.h"
#include "jit_zone.h"
#include "generated_jit_views.h"

/* ---- Shared integer comparison lowering plan ---- */

int
_PyJitTarget_PlanCompare(const _PyJitIR *ir, _PyJitRef k,
                         const _PyJitIns *ins, _PyJitComparePlan *out)
{
    switch (ins->op) {
        case _PyJIT_OP_arith_Eq: {
            _PyJitV_arith_Eq v = _PyJitV_arith_Eq_of(ir, k);
            out->a = v.a;
            out->b = v.b;
            out->cmp = _PyJIT_CMP_EQ;
            out->bool_fusible = 1;
            return 1;
        }
        case _PyJIT_OP_arith_Ne: {
            _PyJitV_arith_Ne v = _PyJitV_arith_Ne_of(ir, k);
            out->a = v.a;
            out->b = v.b;
            out->cmp = _PyJIT_CMP_NE;
            out->bool_fusible = 1;
            return 1;
        }
        case _PyJIT_OP_arith_Lt: {
            _PyJitV_arith_Lt v = _PyJitV_arith_Lt_of(ir, k);
            out->a = v.a;
            out->b = v.b;
            out->cmp = _PyJIT_CMP_LT;
            out->bool_fusible = 0;
            return 1;
        }
        case _PyJIT_OP_arith_Le: {
            _PyJitV_arith_Le v = _PyJitV_arith_Le_of(ir, k);
            out->a = v.a;
            out->b = v.b;
            out->cmp = _PyJIT_CMP_LE;
            out->bool_fusible = 0;
            return 1;
        }
        case _PyJIT_OP_arith_LtU: {
            _PyJitV_arith_LtU v = _PyJitV_arith_LtU_of(ir, k);
            out->a = v.a;
            out->b = v.b;
            out->cmp = _PyJIT_CMP_LTU;
            out->bool_fusible = 0;
            return 1;
        }
        default:
            return 0;
    }
}

/* ---- Unified callee-saved register budget (pinned locals + RC tag mask) ---- */

static uint32_t
reg_budget_mask_score(const MJRegBudgetInput *in)
{
    if (!in->target_wants_owned_mask ||
        in->raw_mask_rc_ops < 4u || in->hot_mask_rc_ops < 12u)
    {
        return 0u;
    }
    /* Physical memory-op scale shared across all budget candidates:
     *   1 unit = read-only L1D constant load (test r, [rip+disp] -> test r, reg)
     *   2 units = data-dependent Frame.slots load or write-back Frame.slots store.
     * Fixed prologue movabs/save overhead is 8 units; zero call-clobber cost. */
    uint32_t benefit = in->hot_mask_rc_ops;
    const uint32_t overhead = 8u;
    return (benefit > overhead) ? (benefit - overhead) : 0u;
}

static uint32_t
reg_budget_local_score(const MJRegBudgetInput *in, int slot,
                       int picked_locals, int budget_idx)
{
    const MJRegBudgetLocal *lc = &in->locals[slot];
    if (!lc->eligible) {
        return 0u;
    }
    uint32_t loop_ops = lc->loop_loads + lc->loop_stores;
    /* Reserve the final callee-saved register for loop-active values. */
    if (budget_idx >= 2 && loop_ops < 2u) {
        return 0u;
    }
    /* Going from 0 -> 1 pinned locals adds a _PyFRAME_F_DISTURBED flags test
     * at every call site that may write frame slots; subsequent locals share it. */
    uint32_t first_local_cost = (picked_locals == 0) ? (in->raw_clobbers / 2u) : 0u;
    if (lc->is_ro) {
        uint32_t min_raw = (picked_locals == 0) ? 4u : 6u;
        uint32_t min_loop = (picked_locals == 0) ? 2u : 3u;
        uint32_t min_blks = (lc->loop_loads >= min_loop) ? 1u : 2u;
        if ((lc->raw_loads < min_raw && lc->loop_loads < min_loop) ||
            lc->hot_blocks < min_blks)
        {
            return 0u;
        }
        uint32_t benefit = lc->hot_loads * 2u + 1u;
        uint32_t call_pressure = (in->loop_clobbers > 0u)
            ? (in->hot_clobbers / 2u)
            : (in->raw_clobbers / 2u);
        uint32_t overhead = first_local_cost + call_pressure;
        if (lc->loop_loads < min_loop &&
            lc->hot_loads < (picked_locals == 0 ? 3u : 5u) + (in->raw_clobbers / 2u))
        {
            return 0u;
        }
        return (benefit > overhead) ? (benefit - overhead) : 0u;
    }
    /* Mutable local: write-back eligible when loop has no clobbering calls
     * (eliminates both Frame.slots loads and store-to-load forwarding stalls). */
    if (loop_ops < 2u || lc->loop_loads < 1u) {
        return 0u;
    }
    int loop_hot_clean = (in->loop_clobbers == 0u);
    uint32_t benefit = lc->hot_loads * 2u +
        (loop_hot_clean ? lc->hot_stores * 2u : 0u);
    uint32_t overhead = loop_hot_clean
        ? (first_local_cost + (in->raw_clobbers / 2u))
        : (in->hot_clobbers * 2u + in->raw_clobbers + 2u);
    return (benefit > overhead) ? (benefit - overhead) : 0u;
}

void
_PyMethodTarget_SolveRegBudget(const MJRegBudgetInput *in,
                               MJRegBudgetPlan *out)
{
    memset(out, 0, sizeof(*out));
    int cap = in->capacity;
    if (cap <= 0) {
        return;
    }
    if (cap > MJ_MAX_PINNED_LOCALS) {
        cap = MJ_MAX_PINNED_LOCALS;
    }
    int nlocals = in->nlocals;
    if (nlocals > MJ_REG_BUDGET_MAX_LOCALS) {
        nlocals = MJ_REG_BUDGET_MAX_LOCALS;
    }
    /* Rising reserve cost per callee-saved register; taking the 3rd (last)
     * callee-saved GPR when loops contain calls adds cross-call spill pressure
     * for linear-scan, while call-free numeric loops claim all 3 freely. */
    uint32_t slot_cost[MJ_MAX_PINNED_LOCALS] = {
        6u,
        10u,
        (in->loop_clobbers == 0u) ? 10u : 20u,
    };
    uint64_t picked_mask = 0;
    for (int idx = 0; idx < cap; idx++) {
        int best_is_mask = 0;
        int best_local = -1;
        uint32_t best_score = slot_cost[idx];

        if (!out->pin_owned_mask) {
            uint32_t mscore = reg_budget_mask_score(in);
            if (mscore > best_score) {
                best_score = mscore;
                best_is_mask = 1;
            }
        }
        for (int s = 0; s < nlocals; s++) {
            if (picked_mask & (UINT64_C(1) << s)) {
                continue;
            }
            uint32_t lscore = reg_budget_local_score(
                in, s, out->npinned_locals, idx);
            if (lscore > best_score) {
                best_score = lscore;
                best_is_mask = 0;
                best_local = s;
            }
        }
        if (!best_is_mask && best_local < 0) {
            break;
        }
#ifndef NDEBUG
        /* Verify greedy optimality against every remaining candidate at idx. */
        if (!best_is_mask && !out->pin_owned_mask) {
            assert(reg_budget_mask_score(in) <= best_score);
        }
        for (int s = 0; s < nlocals; s++) {
            if (!(picked_mask & (UINT64_C(1) << s))) {
                assert(reg_budget_local_score(in, s, out->npinned_locals, idx) <=
                       best_score);
            }
        }
#endif
        if (best_is_mask) {
            out->pin_owned_mask = 1;
        }
        else {
            picked_mask |= (UINT64_C(1) << best_local);
            int p = out->npinned_locals++;
            out->pinned_slot[p] = (uint16_t)best_local;
            out->pinned_is_mut[p] = !in->locals[best_local].is_ro;
        }
    }
    assert(out->npinned_locals + (int)out->pin_owned_mask <= cap);
}

/* ---- Shared uncounted-constant & val.AsObject tag-strip planning ---- */

int
_PyMethodTarget_ConstBitsUncounted(uint64_t bits)
{
    PyValue w = {(uintptr_t)bits};
    if (PyValue_IsNull(w) || !_PyValue_OwnsCountNotNull(w)) {
        return 1;
    }
    if (PyValue_IsPointerSpace(w)) {
        PyObject *o = PyValue_AsKnownObjectBorrow(w);
        return _Py_IsImmortal(o) != 0;
    }
    return 0;
}

int
_PyMethodTarget_PlanValAsObject(const _PyJitCodegen *c, _PyJitRef v,
                                uint64_t *const_obj_out)
{
    if (_PyJitCodegen_FactHas(c, v, _PyJIT_FACT_BIT(_PyJIT_FACT_COUNTED))) {
        return 1;
    }
    if (c->ir->ins[v].op == _PyJIT_OP_core_Const) {
        PyValue w = {(uintptr_t)_PyJitV_core_Const_of(c->ir, v).value};
        if (!PyValue_IsNull(w) && PyValue_IsPointerSpace(w)) {
            if (const_obj_out != NULL) {
                *const_obj_out =
                    (uint64_t)(uintptr_t)PyValue_AsKnownObjectBorrow(w);
            }
            return 2;
        }
    }
    return 0;
}

/* ---- Shared Method-JIT pinned-local and guard-fusion preamble ---- */

_PyMethodLowerCommonResult
_PyMethodTarget_LowerCommonOp(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                              const _PyJitMethodBlockEmit *b, _PyJitRef k,
                              uint8_t *cur_dirty, int keep_fused_guard,
                              int *out_fused_neg)
{
    const _PyJitIns *ins = &c->ir->ins[k];
    if (m->npinned_locals > 0) {
        int slot = -1;
        if (mj_is_cur_frame_slot_load(c->ir, ins, &slot)) {
            for (int p = 0; p < m->npinned_locals; p++) {
                if (slot == m->pinned_slot[p]) {
                    _PyMethodTarget_LoadPinnedToLoc(c, m, p, c->cur[k]);
                    _PyJitCodegen_Define(c, k);
                    return _PyJIT_LOWER_COMMON_DONE;
                }
            }
        }
        else if (b->wb_mask != 0 &&
                 mj_is_cur_frame_slot_store(c->ir, ins, &slot))
        {
            for (int p = 0; p < m->npinned_locals; p++) {
                if (slot == m->pinned_slot[p] && (b->wb_mask & (1u << p))) {
                    _PyJitRef vr = _PyJitIR_Operands(c->ir, ins)[1];
                    _PyMethodTarget_SyncPinnedStore(c, m, p, c->cur[vr]);
                    *cur_dirty |= (uint8_t)(1u << p);
                    return _PyJIT_LOWER_COMMON_DONE;
                }
            }
        }
    }
    if (ins->op == _PyJIT_OP_core_Guard) {
        _PyJitRef cond = _PyJitV_core_Guard_of(c->ir, k).cond;
        if (c->fused_value == cond && c->fused_cc == -2) {
            c->fused_value = _PyJIT_NO_REF;
            return _PyJIT_LOWER_COMMON_DONE;
        }
        if (keep_fused_guard && c->fused_value == cond && c->fused_cc >= 0) {
            return _PyJIT_LOWER_COMMON_FUSED_GUARD_KEEP;
        }
        return _PyJIT_LOWER_COMMON_DEFER;
    }
    if (ins->op == _PyJIT_OP_core_ColdCallIfFalse &&
        c->fused_cc >= 0 && c->fused_value != _PyJIT_NO_REF)
    {
        _PyJitV_core_ColdCallIfFalse v =
            _PyJitV_core_ColdCallIfFalse_of(c->ir, k);
        if (v.cond == c->fused_value &&
            c->ir->ins[v.fn].op == _PyJIT_OP_core_Const)
        {
            c->fused_value = _PyJIT_NO_REF;
            return _PyJIT_LOWER_COMMON_FUSED_COLD_CALL;
        }
    }
    if (c->fused_cc >= 0 && c->fused_value != _PyJIT_NO_REF) {
        int neg = 0;
        if (_PyJitCodegen_MatchBoolConstCmp(c->ir, ins, c->fused_value, &neg)) {
            c->fused_value = _PyJIT_NO_REF;
            *out_fused_neg = neg;
            return _PyJIT_LOWER_COMMON_FUSED_BOOL;
        }
    }
    return _PyJIT_LOWER_COMMON_UNHANDLED;
}

/* ---- Shared close-stub and trace-dealloc trampoline lifecycle ---- */

#ifndef Py_REF_DEBUG
static PyMutex close_stubs_lock = {0};
static int close_stubs_state = 0; /* 0=uninit, 1=ready, -1=failed */
static _PyJitCode close_stubs_code;
static _PyJitUnwindEntry close_stubs_unwind;
static const void *typed_close_fl_fn[3]; /* [1]=tuple, [2]=unicode */
static const void *trace_dealloc_fn[3];  /* [0]=generic, [1]=tuple, [2]=unicode */

static int
ensure_close_stubs(void)
{
    int st = _Py_atomic_load_int_acquire(&close_stubs_state);
    if (st != 0) {
        return st;
    }

    PyMutex_Lock(&close_stubs_lock);
    st = _Py_atomic_load_int_relaxed(&close_stubs_state);
    if (st == 0) {
        _PyJitZone zone = {0};
        _PyJitAsm a = {.zone = &zone};
        _PyJitCloseStubOffsets offs = {0};
        _PyJitTarget_EmitCloseStubs(&a, &offs);

        _PyJitPlaceOpts opts = {
            .pool = _PyJIT_MEM_HOT,
            .with_unwind = 1,
        };
        if (!a.failed &&
            _PyJitAsm_Place(&a, &opts, &close_stubs_code,
                            &close_stubs_unwind) == 0)
        {
            _PyJitUnwind_Register(&close_stubs_unwind, &close_stubs_code, NULL,
                                  "py::jit:__jit_close_stubs");
            trace_dealloc_fn[0] =
                close_stubs_code.start + offs.off_trace_generic;
            trace_dealloc_fn[_PyJIT_CLOSE_TYPE_TUPLE] =
                close_stubs_code.start + offs.off_trace_tuple;
            trace_dealloc_fn[_PyJIT_CLOSE_TYPE_UNICODE] =
                close_stubs_code.start + offs.off_trace_unicode;
            if (offs.have_fl) {
                typed_close_fl_fn[_PyJIT_CLOSE_TYPE_TUPLE] =
                    close_stubs_code.start + offs.off_leaf_tuple;
                typed_close_fl_fn[_PyJIT_CLOSE_TYPE_UNICODE] =
                    close_stubs_code.start + offs.off_leaf_unicode;
            }
            st = 1;
        }
        else {
            st = -1;
        }
        _PyJitZone_Fini(&zone);
        _Py_atomic_store_int_release(&close_stubs_state, st);
    }
    PyMutex_Unlock(&close_stubs_lock);
    return st;
}

const void *
_PyJitTarget_GetTypedCloseStub(uint8_t typed)
{
    if (typed != _PyJIT_CLOSE_TYPE_TUPLE && typed != _PyJIT_CLOSE_TYPE_UNICODE) {
        return NULL;
    }
    return ensure_close_stubs() == 1 ? typed_close_fl_fn[typed] : NULL;
}

const void *
_PyJitTarget_GetDeallocTrampoline(uint8_t typed)
{
    if (typed > _PyJIT_CLOSE_TYPE_UNICODE) {
        typed = 0;
    }
    return ensure_close_stubs() == 1 ? trace_dealloc_fn[typed] : NULL;
}
#else
const void *
_PyJitTarget_GetTypedCloseStub(uint8_t Py_UNUSED(typed))
{
    return NULL;
}

const void *
_PyJitTarget_GetDeallocTrampoline(uint8_t Py_UNUSED(typed))
{
    return NULL;
}
#endif

/* ---- Shared trace exit fast-link placement and lifecycle ---- */

void
_PyTraceTarget_CommitExitLink(_PyJitAsm *a, _PyJitZone *zone,
                              _PyTraceExitInfo *info,
                              int (*patch_fn)(void *, const void *))
{
    _PyJitCode block = {0};
    _PyJitPlaceOpts opts = {.pool = _PyJIT_MEM_COLD, .with_unwind = 0};
    if (_PyJitAsm_Place(a, &opts, &block, NULL) < 0) {
        _PyJitZone_Fini(zone);
        return;
    }
    if (patch_fn(info->stub, block.start) < 0) {
        _PyJitMemory_Free(&block);
        _PyJitZone_Fini(zone);
        return;
    }
    info->fast_link = block;
    _PyJitZone_Fini(zone);
}

void
_PyTraceTarget_LinkExit(struct _PyTraceManager *mgr, _PyCompiledTrace *trace,
                        uint32_t exit, const void *target)
{
    _PyTraceTarget_EmitExitLink(mgr, trace, exit, NULL, target);
}

void
_PyTraceTarget_LinkMethodExit(struct _PyTraceManager *mgr,
                              _PyCompiledTrace *trace,
                              uint32_t exit, _PyCodeExec *exec,
                              const void *target)
{
    if (!_PyTraceCodegen_CanLinkMethodExit(trace, exit, exec, target)) {
        return;
    }
    _PyTraceTarget_EmitExitLink(mgr, trace, exit, exec, target);
}

void
_PyTraceTarget_UnlinkExit(_PyCompiledTrace *trace, uint32_t exit)
{
    assert(exit < trace->nexits);
    _PyTraceExitInfo *info = &trace->exits[exit];
    if (info->fast_link.start != NULL && info->stub != NULL) {
        (void)_PyTraceTarget_PatchExitNop(info->stub);
    }
}

#endif  /* _PY_JIT_SUPPORTED */
