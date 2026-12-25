/*
 * Dead instruction and redundant own.DrainFence elimination (_PyTracePass_Dce)
 * on finished trace IR, running after refcount simplification (rc.c) and
 * before NaN-check placement (nan.c) and loop unrolling (unroll.c).
 *
 * First tracks finalizer-pending state linearly across the trace and its loop
 * backedge (mirroring ir/verify.c's drain_pending rules) to erase provably
 * redundant own.DrainFence(FINALIZERS) guards via JitRewriter without
 * weakening drain soundness or removing SWITCH fences. Then delegates backward
 * liveness marking (DCE roots, snapshot homes/releases/keepers, core.Phi
 * backedges, arguments, and borrow keepers) to _PyJitIR_MarkDead() so values
 * kept alive solely by erased fences are reclaimed in the same compaction.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_ceval.h"           // _PY_FINALIZERS_PENDING_BIT
#include "jit_rewrite.h"
#include "jit_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

/* ---- Redundant own.DrainFence elision ---- */

typedef struct {
    int eb_clean;          /* 1: (eval_breaker & FINALIZERS_PENDING) == 0 is proven */
    int v67_pending;       /* 1: undrained nodrain op active (ir/verify.c rule) */
    int has_dirty;         /* 1: last_dirty holds the latest dirtying position */
    uint32_t last_dirty;
    uint32_t v67_set_at;
} TraceDrainState;

/* Matches ir/verify.c's ins_sets_drain_pending(): true when ins can queue
 * finalizers without draining on the followed path. */
static int
ins_sets_v67_drain_pending(JitInsSpan sp, uint32_t k)
{
    const _PyJitIns *ins = &sp.ins[k];
    if (ins->op == _PyJIT_OP_own_Close) {
        if (_PyJitClose_Mode(ins) != JIT_CLOSE_NODRAIN) {
            return 0;
        }
        _PyJitRef val = _PyJitV_own_Close_sp(sp, k).value;
        return val >= sp.n || sp.ins[val].own != _PyJIT_OWN_UNCOUNTED;
    }
    switch (ins->op) {
        case _PyJIT_OP_obj_JoinText:
        case _PyJIT_OP_own_RetireFailedArgs:
        case _PyJIT_OP_own_RetireFailedHeld:
        case _PyJIT_OP_own_RetireFailedHeldEx:
        case _PyJIT_OP_own_RetireFailedOperand:
        case _PyJIT_OP_own_RetireFailedCall:
            return 1;
        default:
            return 0;
    }
}

/* Conservative superset of ins_sets_v67_drain_pending(): true when ins may
 * invoke dealloc, enqueue finalizers, reenter Python, or overwrite
 * Thread.eval_breaker on the followed path. */
static int
ins_may_enqueue_finalizer(const _PyJitIR *ir, JitInsSpan sp, uint32_t k)
{
    const _PyJitIns *ins = &sp.ins[k];
    uint16_t op = ins->op;
    if (op == _PyJIT_OP_own_Close) {
        if (!_PyJitClose_MayInvokeDealloc(ins)) {
            return 0;
        }
        _PyJitRef val = _PyJitV_own_Close_sp(sp, k).value;
        return val >= sp.n || sp.ins[val].own != _PyJIT_OWN_UNCOUNTED;
    }
    if (op == _PyJIT_OP_own_DrainFence ||
        op == _PyJIT_OP_trace_PollGuard ||
        op == _PyJIT_OP_frame_DrainFinalizers)
    {
        return 0;
    }
    if (op == _PyJIT_OP_own_CloseCompletedReceiver ||
        ins_sets_v67_drain_pending(sp, k))
    {
        return 1;
    }
    if (_PyJitOp_IsFieldOp(op)) {
        return _PyJitOp_IsStore(op) &&
               ins->field == _PyJIT_FIELD_Thread_eval_breaker;
    }
    if (_PyJitOp_IsRawMem(op)) {
        if (!_PyJitOp_IsStore(op)) {
            return 0;
        }
        _PyJitMemAccess ma;
        if (_PyJitIR_MemAccess(ir, (_PyJitRef)k, &ma)) {
            _PyJitRef root = _PyJitIR_ObjectRoot(ir, ma.base);
            if (root < sp.n && sp.ins[root].op == _PyJIT_OP_core_Slot) {
                return 0;
            }
            if (_PyJitIR_ClassifyRawAccess(ir, &ma, k) == _PyJIT_RAWMEM_DATA_BUF) {
                return 0;
            }
        }
        return 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    return _PyJitOp_MayRunPython(info) ||
           (info->effects & (_PyJIT_EFFECT_runs_python |
                             _PyJIT_EFFECT_polls |
                             _PyJIT_EFFECT_switches_frame |
                             _PyJIT_EFFECT_releases)) != 0;
}

/* Match core.Guard proving (Thread.eval_breaker & mask) == 0 with
 * _PY_FINALIZERS_PENDING_BIT set in mask; return 1 with *out_ld set to the
 * thread.Load position. */
static int
guard_tests_finalizers_empty(JitInsSpan sp, uint32_t k, uint32_t *out_ld)
{
    const _PyJitIns *ins = &sp.ins[k];
    if (ins->op != _PyJIT_OP_core_Guard || ins->nargs != 1) {
        return 0;
    }
    _PyJitRef cond = _PyJitV_core_Guard_sp(sp, k).cond;
    if (cond >= k || sp.ins[cond].op != _PyJIT_OP_arith_Eq ||
        sp.ins[cond].nargs != 2)
    {
        return 0;
    }
    _PyJitV_arith_Eq eq = _PyJitV_arith_Eq_sp(sp, cond);
    _PyJitRef and_ref = _PyJIT_NO_REF;
    if (eq.a < cond && eq.b < cond) {
        if (sp.ins[eq.b].op == _PyJIT_OP_core_Const &&
            _PyJitV_core_Const_sp(sp, eq.b).value == 0)
        {
            and_ref = eq.a;
        }
        else if (sp.ins[eq.a].op == _PyJIT_OP_core_Const &&
                 _PyJitV_core_Const_sp(sp, eq.a).value == 0)
        {
            and_ref = eq.b;
        }
    }
    if (and_ref == _PyJIT_NO_REF || sp.ins[and_ref].op != _PyJIT_OP_arith_And ||
        sp.ins[and_ref].nargs != 2)
    {
        return 0;
    }
    _PyJitV_arith_And ba = _PyJitV_arith_And_sp(sp, and_ref);
    _PyJitRef ld_ref = _PyJIT_NO_REF;
    if (ba.a < and_ref && ba.b < and_ref) {
        if (sp.ins[ba.b].op == _PyJIT_OP_core_Const &&
            ((uint64_t)_PyJitV_core_Const_sp(sp, ba.b).value &
             _PY_FINALIZERS_PENDING_BIT) != 0)
        {
            ld_ref = ba.a;
        }
        else if (sp.ins[ba.a].op == _PyJIT_OP_core_Const &&
                 ((uint64_t)_PyJitV_core_Const_sp(sp, ba.a).value &
                  _PY_FINALIZERS_PENDING_BIT) != 0)
        {
            ld_ref = ba.b;
        }
    }
    if (ld_ref == _PyJIT_NO_REF) {
        return 0;
    }
    const _PyJitIns *li = &sp.ins[ld_ref];
    if (li->op != _PyJIT_OP_thread_Load ||
        li->field != _PyJIT_FIELD_Thread_eval_breaker)
    {
        return 0;
    }
    *out_ld = ld_ref;
    return 1;
}

static void
drain_step(const _PyJitIR *ir, JitInsSpan sp, uint32_t k, TraceDrainState *st,
           int allow_elide, JitRewriter *rw, _PyTraceOptStats *stats)
{
    const _PyJitIns *ins = &sp.ins[k];
    uint16_t op = ins->op;
    if (op == _PyJIT_OP_own_DrainFence) {
        /* Never elide SWITCH fences or any fence when finalizers may be
         * pending (either from a nodrain op or from any preceding close/call). */
        if (allow_elide && ins->imm == _PyJIT_DRAIN_FENCE_FINALIZERS &&
            st->eb_clean && !st->v67_pending)
        {
            _PyJitRw_Erase(rw, k);
            stats->dead++;
            return;
        }
        st->eb_clean = 1;
        st->v67_pending = 0;
        return;
    }
    if (op == _PyJIT_OP_frame_DrainFinalizers) {
        st->eb_clean = 1;
        st->v67_pending = 0;
        return;
    }
    if (op == _PyJIT_OP_trace_PollGuard) {
        /* PollGuard tests _PY_EVAL_EVENTS_MASK (which includes
         * _PY_FINALIZERS_PENDING_BIT), but ir/verify.c does not let it clear
         * v67_pending; only mark eb_clean when v67_pending is already 0. */
        if (!st->v67_pending) {
            st->eb_clean = 1;
        }
        return;
    }
    if (op == _PyJIT_OP_core_Guard) {
        uint32_t ld_ref = 0;
        if (guard_tests_finalizers_empty(sp, k, &ld_ref)) {
            if (st->v67_pending && ld_ref > st->v67_set_at) {
                st->v67_pending = 0;
            }
            if (!st->has_dirty || ld_ref > st->last_dirty) {
                st->eb_clean = 1;
            }
        }
        return;
    }
    if (ins_sets_v67_drain_pending(sp, k)) {
        st->v67_pending = 1;
        st->v67_set_at = k;
        st->eb_clean = 0;
        st->has_dirty = 1;
        st->last_dirty = k;
        return;
    }
    if (ins_may_enqueue_finalizer(ir, sp, k)) {
        st->eb_clean = 0;
        st->has_dirty = 1;
        st->last_dirty = k;
    }
}

/* Elide own.DrainFence(FINALIZERS) instructions that are provably redundant
 * along both straight-line execution and the loop backedge. */
static void
elide_dead_drain_fences(_PyTracePass *p)
{
    const _PyJitIR *ir = _PyTracePass_IR(p);
    JitInsSpan sp = _PyTracePass_Span(p);
    JitRewriter *rw = _PyTracePass_Rw(p);
    _PyTraceOptStats *stats = _PyTracePass_Stats(p);
    uint32_t loop = _PyTracePass_Loop(p);
    int has_fence = 0;
    _PyTracePass_ForIns(p, k) {
        if (sp.ins[k].op == _PyJIT_OP_own_DrainFence &&
            sp.ins[k].imm == _PyJIT_DRAIN_FENCE_FINALIZERS)
        {
            has_fence = 1;
            break;
        }
    }
    if (!has_fence) {
        return;
    }

    uint32_t pre_end = loop != UINT32_MAX ? loop : sp.n;
    TraceDrainState st = {0};
    for (uint32_t k = 0; k < pre_end; k++) {
        _PyTrace_Work.steps++;
        drain_step(ir, sp, k, &st, 1, rw, stats);
    }
    if (loop == UINT32_MAX) {
        return;
    }

    /* Compute the exact greatest fixed point across the loop backedge:
     * simulate one pass over [loop + 1 .. n) from pre-loop state and meet
     * pre-loop entry with backedge exit. */
    TraceDrainState pre = st;
    TraceDrainState sim = pre;
    if (!sim.eb_clean) {
        sim.has_dirty = 1;
        sim.last_dirty = loop;
    }
    if (sim.v67_pending) {
        sim.v67_set_at = loop;
    }
    for (uint32_t k = loop + 1; k < sp.n; k++) {
        _PyTrace_Work.steps++;
        drain_step(ir, sp, k, &sim, 0, rw, stats);
    }

    TraceDrainState loop_in = {0};
    loop_in.eb_clean = pre.eb_clean && sim.eb_clean;
    loop_in.v67_pending = pre.v67_pending || sim.v67_pending;
    if (!loop_in.eb_clean || pre.has_dirty || sim.has_dirty) {
        loop_in.has_dirty = 1;
        loop_in.last_dirty = loop;
    }
    if (loop_in.v67_pending) {
        loop_in.v67_set_at = loop;
    }

    st = loop_in;
    for (uint32_t k = loop + 1; k < sp.n; k++) {
        _PyTrace_Work.steps++;
        drain_step(ir, sp, k, &st, 1, rw, stats);
    }
}

/* ---- Pass entry point ---- */

int
_PyTracePass_Dce(_PyTracePass *p)
{
    const _PyJitIR *ir = _PyTracePass_IR(p);
    JitInsSpan sp = _PyTracePass_Span(p);
    JitRewriter *rw = _PyTracePass_Rw(p);
    _PyTraceOptStats *stats = _PyTracePass_Stats(p);
    elide_dead_drain_fences(p);
    uint8_t *dead = _PyJitZone_Alloc(_PyJitIR_Zone(ir), sp.n + 1);
    if (dead == NULL) {
        return -1;
    }
    uint32_t ndead = 0;
    if (_PyJitIR_MarkDead(ir, NULL, NULL, NULL, NULL,
                          _PyJitRw_ErasedMask(rw), dead, &ndead) < 0) {
        return -1;
    }
    _PyTrace_Work.steps += sp.n;
    if (ndead == 0) {
        return 0;
    }
    _PyTracePass_ForInsBackward(p, k) {
        if (dead[k]) {
            _PyJitRw_Erase(rw, k);
            stats->dead++;
            stats->dead_loads += _PyJitOp_IsHeapLoad(sp.ins[k].op);
        }
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
