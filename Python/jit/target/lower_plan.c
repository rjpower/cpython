/*
 * Target-neutral lowering plans and shared backend policy helpers used by both
 * x86-64 and AArch64 backends (Python/jit/backends/{x86_64,aarch64}/).
 *
 * Centralizes integer comparison decoding (_PyJitTarget_PlanCompare), the
 * Method-JIT pinned-local / guard-fusion preamble (_PyMethodTarget_LowerCommonOp),
 * shared close-stub placement and lookup (_PyJitTarget_GetTypedCloseStub /
 * _PyJitTarget_GetDeallocTrampoline), and trace exit fast-link lifecycle
 * (_PyTraceTarget_LinkExit / LinkMethodExit / UnlinkExit / CommitExitLink).
 */

#include "Python.h"
#include "pycore_jit_memory.h"
#include "pycore_lock.h"

#ifdef _PY_JIT_SUPPORTED

#include "jit_asm.h"
#include "jit_ir.h"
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

/* ---- Shared Method-JIT pinned-local and guard-fusion preamble ---- */

_PyMethodLowerCommonResult
_PyMethodTarget_LowerCommonOp(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                              const MJBlock *b, _PyJitRef k,
                              uint8_t *cur_dirty, int *out_fused_neg)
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
    if (ins->op == _PyJIT_OP_trace_Guard) {
        _PyJitRef cond = _PyJitV_trace_Guard_of(c->ir, k).cond;
        if (c->fused_value == cond && c->fused_cc == -2) {
            c->fused_value = _PyJIT_NO_REF;
            return _PyJIT_LOWER_COMMON_DONE;
        }
        return _PyJIT_LOWER_COMMON_DEFER;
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
