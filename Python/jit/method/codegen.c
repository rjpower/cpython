/*
 * Target-agnostic Method JIT CFG codegen, register-allocation driving,
 * cross-block carry planning, unwind assembly, and hot/cold code placement.
 * Lowers optimized MJMethod blocks into a sealed _PyJitUnit via jit_target.h
 * and core/asm/memory APIs.
 *
 * Cold guard exits must carry exact live homes for deferred temp snapshots
 * and flush dirty pinned locals whenever the target block does not preserve
 * them; nested fast_entry + leaf_entry C-stack usage stays below 64 KiB.
 * IR optimization passes live in passes/ and target encodings in target/.
 */

#include "Python.h"
#include "pycore_bitutils.h"        // _Py_popcount32()
#include "pycore_ceval.h"           // _PY_EVAL_EVENTS_MASK
#include "pycore_ceval_jit.h"       // _PyEval_JitBadEntry
#include "pycore_code.h"            // _PyCode_IRFixed()
#include "pycore_interpframe.h"
#include "pycore_ir_outcomes.h"
#include "pycore_jit_config.h"      // _PyTRACE_ALWAYS
#include "pycore_jit_memory.h"
#include "pycore_jit_unwind.h"
#include "jit_method.h"
#include "jit_osr.h"
#include "jit_policy.h"
#include "jit_target.h"

#ifdef _PY_JIT_SUPPORTED

#include "internal.h"
#include "opt.h"
#include "retire.h"
#include "snap.h"

/* Worst-case nested fast_entry (64 * 512 = 32 KiB) plus self-recursive
 * leaf_entry (64 * 256 = 16 KiB) = 48 KiB must stay below the 64 KiB
 * C-stack headroom enforced by _PyMethodJit_Compile / recursion checks. */
static_assert((size_t)MJ_FAST_CALL_MAX_DEPTH * MJ_FAST_ENTRY_MAX_FRAME +
              (size_t)MJ_LEAF_MAX_DEPTH * MJ_LEAF_MAX_FRAME < 65536u,
              "fast_entry + leaf_entry worst-case C-stack usage must stay < 64 KiB");

/* Per-block allocation results computed in Pass 1 and consumed in Pass 2 */
typedef struct {
    _PyJitLoc *loc;
    _PyJitLoc *cur;
    _PyJitHold *holds;
    uint32_t nholds;
    uint32_t *end;
    uint16_t *uses;
    uint32_t nspills;
    uint8_t *skip;              // optional [nins]: 1 => skip lowering ins k
} BlockAlloc;

typedef struct {
    int32_t pred;
    int8_t pred_case;
    uint16_t store_ins[MJ_MAX_CARRY];
    _PyJitRef src_ref[MJ_MAX_CARRY];
    uint8_t need_mem[MJ_MAX_CARRY];
    uint8_t is_second[MJ_MAX_CARRY];
    uint8_t starts_zero[MJ_MAX_CARRY];
} MJCarryEdge;

/* Cross-block register carry plan for a block B with 1..MJ_MAX_PHI_PREDS
 * providing predecessors.  Covers single-pred and multi-pred (phi-carry)
 * uniform home registers across CASES payload handoffs, JUMP/BRANCH
 * TplStore->TplLoad edges, and hot Frame.slots[s] carries.  When split_entry
 * is set, providing predecessors target carry_label while external entries,
 * cold/guard edges, and non-providing predecessors enter b->label (a cold
 * canonical reload stub jumping to carry_label). */
typedef struct {
    uint8_t npreds;
    uint8_t ncarry;
    uint8_t active;
    uint8_t split_entry;
    int carry_label;
    uint8_t is_frame_slot[MJ_MAX_CARRY];
    uint8_t has_deferred_mem[MJ_MAX_CARRY];
    uint16_t tpl_slot[MJ_MAX_CARRY];
    uint16_t load_ins[MJ_MAX_CARRY];
    uint16_t snap_until[MJ_MAX_CARRY];
    uint16_t overwrite_ins[MJ_MAX_CARRY];
    uint16_t skip_clear_ins[MJ_MAX_CARRY];
    MJCarryEdge edges[MJ_MAX_PHI_PREDS];
} MJCarry;

typedef struct {
    int label;
    int loop_body_label;
    _PyTraceSlot *loop_entry_slot;
} MJCodegenBlock;

static const MJCarryEdge *
mj_find_carry_edge(const MJCarry *cy, int32_t pred, int8_t pred_case);

static int
mj_edge_target_label(const MJCodegenBlock *cg_blocks, const MJCarry *carries,
                     int32_t src_bid, int8_t pred_case,
                     int32_t dst_bid, int *out_is_carry)
{
    if (carries != NULL && dst_bid >= 0) {
        const MJCarry *cy = &carries[dst_bid];
        if (cy->active && cy->split_entry) {
            if (mj_find_carry_edge(cy, src_bid, pred_case) != NULL) {
                *out_is_carry = 1;
                return cy->carry_label;
            }
            *out_is_carry = 0;
            return cg_blocks[dst_bid].label;
        }
    }
    *out_is_carry = 1;
    return cg_blocks[dst_bid].label;
}

static int
mj_target_label(_PyJitCodegen *c, const MJCodegenBlock *cg_blocks,
                const MJCarry *carries, int *exit_labels, uint32_t nexits,
                int32_t src_bid, int8_t pred_case,
                MJTarget dst, int *out_is_carry)
{
    if (mj_target_is_exit(dst)) {
        uint32_t eid = mj_target_exit(dst).v;
        assert(exit_labels != NULL && eid < nexits);
        if (exit_labels[eid] < 0) {
            exit_labels[eid] = _PyJitAsm_Label(&c->a);
        }
        if (out_is_carry != NULL) {
            *out_is_carry = 0;
        }
        return exit_labels[eid];
    }
    int dummy = 0;
    return mj_edge_target_label(cg_blocks, carries, src_bid, pred_case,
                                mj_target_block(dst).v,
                                out_is_carry != NULL ? out_is_carry : &dummy);
}

static const MJCarryEdge *
mj_find_carry_edge(const MJCarry *cy, int32_t pred, int8_t pred_case)
{
    if (cy == NULL) {
        return NULL;
    }
    for (uint8_t e = 0; e < cy->npreds; e++) {
        if (cy->edges[e].pred == pred && cy->edges[e].pred_case == pred_case) {
            return &cy->edges[e];
        }
    }
    return NULL;
}

/* Shared method-wide constant pool (deduplicated 64-bit values) */
typedef struct {
    uint64_t *vals;
    int *labels;
    uint32_t n, cap;
} ConstPool;

/* Dynamically grown map from _PyJitCodegen exit index to target block label */
typedef struct {
    int *items;
    int cap;
} ExitAliases;

/* Deduplicated cold flush stub for write-back pinned locals exiting a loop */
typedef struct {
    int tgt_label;
    uint8_t mask;
    int stub_label;
} MJFlushStub;

/* Compute the bitmask of tpl_slots live at boundary `stop` in block `b`
 * (scanning backward from `ir->nins` down to `stop`, excluding internal
 * cache/epoch slots that never hold Python objects or virtual state required
 * by the interpreter). */
static uint64_t
mj_tpl_live_mask_from(const MJMethod *m, JitBlockId bid, uint32_t stop,
                      const uint64_t *tpl_live_in,
                      const uint64_t *tpl_live_out)
{
    if (tpl_live_out == NULL || tpl_live_in == NULL) {
        return ~0ULL;
    }
    uint64_t live = tpl_live_out[bid.v];
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (stop > sp.n) {
        stop = sp.n;
    }
    for (uint32_t u = sp.n; u-- > stop;) {
        const _PyJitIns *ins = &sp.ins[u];
        if (ins->op == _PyJIT_OP_tpl_Store &&
            ins->imm >= 0 && ins->imm < MJ_EBB_MAX_TPL)
        {
            live &= ~(1ULL << ins->imm);
        }
        else if (ins->op == _PyJIT_OP_tpl_Load &&
                 ins->imm >= 0 && ins->imm < MJ_EBB_MAX_TPL)
        {
            live |= (1ULL << ins->imm);
        }
        if (ins->snap != _PyJIT_NO_SNAP) {
            int32_t gt = _PyMethodCfg_GuardTarget(m, bid, ins->snap).v;
            if (gt >= 0) {
                live |= tpl_live_in[gt];
            }
        }
    }
    live &= ~m->plan.cache_tpl_mask;
    if (m->plan.epoch_tpl_slot_plus1 != 0 &&
        m->plan.epoch_tpl_slot_plus1 <= MJ_EBB_MAX_TPL)
    {
        live &= ~(1ULL << (m->plan.epoch_tpl_slot_plus1 - 1u));
    }
    return live;
}

/* Return 1 when instruction `ins` writes observable Python/frame/heap state,
 * publishes Frame.instr_ptr, or may invoke refcount/reentrant effects. */
static int
mj_ins_has_observable_side_effect(const _PyJitIns *ins)
{
    uint16_t op = ins->op;
    if (_PyJitOp_IsTplSlot(op) || _PyJitOp_IsGuard(op)) {
        return 0;
    }
    if (_PyJitOp_IsRc(op) || _PyJitOp_IsStore(op)) {
        return 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    return (info->effects & (_PyJIT_EFFECT_writes |
                             _PyJIT_EFFECT_allocates |
                             _PyJIT_EFFECT_releases |
                             _PyJIT_EFFECT_runs_python |
                             _PyJIT_EFFECT_polls |
                             _PyJIT_EFFECT_switches_frame)) != 0;
}

/* Return 1 when instruction `ins_idx` in block `b` is a skipped zeroing store
 * of an incoming frame-slot carry whose memory slot is provably already NULL
 * on every entry path (via starts_zero on carry edges and explicit zeroing in
 * the external reload stub). */
static int
mj_is_carry_skip_clear(const MJCarry *carries, uint32_t bid, uint32_t ins_idx)
{
    if (carries == NULL) {
        return 0;
    }
    const MJCarry *cy = &carries[bid];
    if (!cy->active) {
        return 0;
    }
    for (uint8_t ci = 0; ci < cy->ncarry; ci++) {
        if (cy->is_frame_slot[ci] && cy->skip_clear_ins[ci] == ins_idx) {
            return 1;
        }
    }
    return 0;
}

static inline uint8_t
mj_block_viter_mask_u8(const MJMethod *m, JitBlockId bid)
{
    return (uint8_t)_PyMethodCfg_BlockViterMask(m, bid);
}

/* Return 1 when a post-dealloc / post-drain observer fence at instruction `k`
 * (or at block end when `k == ir->nins`) in block `bid` can safely transition
 * to the observing interpreter at `resume_w` (while preserving all live
 * caller-saved registers on the no-switch return path via `tramp_fast_drain`).
 *
 * Requires:
 * - No active buffer lease (`block_lease_mask == 0`); active virtual iterators
 *   are materialized lazily on the cold observer/deopt exit path in
 *   `_PyMethodJit_FastDrain` using the block's `block_viter_mask`;
 * - No live tpl_slots after `k` (no live PEA virtual objects or inline vframe);
 * - No un-overwritten skipped/deferred Frame.slots[] store spanning `k`
 *   (excluding carry skip_clear_ins whose slot is already NULL in memory);
 * - No owned SSA value live across `k` that is not already published in a
 *   Frame.slots[] home or that is closed by a later own.Close in `bid`. */
static int
mj_fence_can_switch_at_point(const MJMethod *m, JitBlockId bid,
                             const MJSnapPlan *snap_plan, const _PyJitIR *ir,
                             const BlockAlloc *ba, const MJCarry *carries,
                             const uint64_t *tpl_live_in,
                             const uint64_t *tpl_live_out, uint32_t k,
                             int before_ins, uint32_t resume_w)
{
    if (_PyMethodCfg_IsCold(m, bid) || resume_w >= m->nwords) {
        return 0;
    }
    if (_PyMethodCfg_BlockLeaseMask(m, bid) != 0) {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t after_stop = before_ins
        ? k : ((k < sp.n) ? (k + 1u) : sp.n);
    if (mj_tpl_live_mask_from(m, bid, after_stop, tpl_live_in, tpl_live_out) != 0) {
        return 0;
    }
    const MJSnapBlockPlan *bp = mj_snap_block_plan(snap_plan, (uint32_t)bid.v);
    for (uint32_t j = 0; j < k; j++) {
        MJStoreDecision dj = mj_block_store_decision(bp, j);
        int deferred_or_skipped =
            (dj == MJ_STORE_DEFERRED_TO_SNAP) ||
            (dj != MJ_STORE_ELIDED_REDUNDANT &&
             ba->skip != NULL && ba->skip[j] &&
             !mj_is_carry_skip_clear(carries, (uint32_t)bid.v, j));
        if (!deferred_or_skipped) {
            continue;
        }
        int sl = -1;
        if (!mj_is_cur_frame_slot_store(ir, &sp.ins[j], &sl)) {
            continue;
        }
        int overwritten = 0;
        for (uint32_t u = j + 1; u < k; u++) {
            MJStoreDecision du = mj_block_store_decision(bp, u);
            int u_skipped = mj_store_decision_is_skipped(du) ||
                            (ba->skip != NULL && ba->skip[u]);
            int usl = -1;
            if (!u_skipped &&
                mj_is_cur_frame_slot_store(ir, &sp.ins[u], &usl) &&
                usl == sl)
            {
                overwritten = 1;
                break;
            }
        }
        if (!overwritten) {
            return 0;
        }
    }
    uint32_t close_scan_start = before_ins ? k : (k + 1u);
    for (uint32_t j = 0; j < k; j++) {
        if (before_ins ? (ba->end[j] < k) : (ba->end[j] <= k)) {
            continue;
        }
        const _PyJitIns *jins = &sp.ins[j];
        if (_PyJitOp_IsBlockPrelude(jins->op)) {
            continue;
        }
        for (uint32_t u = close_scan_start; u < sp.n; u++) {
            const _PyJitIns *uins = &sp.ins[u];
            if (uins->op == _PyJIT_OP_own_Close && uins->nargs >= 1 &&
                _PyJitSpan_Operands(sp, uins)[0] == (_PyJitRef)j)
            {
                return 0;
            }
        }
        if (jins->own == _PyJIT_OWN_OWNED) {
            int slot = -1;
            uint32_t store_u = 0;
            for (uint32_t u = j + 1; u < k; u++) {
                int u_skipped =
                    mj_store_decision_is_skipped(mj_block_store_decision(bp, u)) ||
                    (ba->skip != NULL && ba->skip[u]);
                int usl = -1;
                if (!u_skipped &&
                    mj_is_cur_frame_slot_store(ir, &sp.ins[u], &usl) &&
                    _PyJitSpan_Operands(sp, &sp.ins[u])[1] == (_PyJitRef)j)
                {
                    slot = usl;
                    store_u = u;
                    break;
                }
            }
            if (slot < 0) {
                return 0;
            }
            for (uint32_t u = store_u + 1; u < k; u++) {
                int u_skipped =
                    mj_store_decision_is_skipped(mj_block_store_decision(bp, u)) ||
                    (ba->skip != NULL && ba->skip[u]);
                int usl = -1;
                if (!u_skipped &&
                    mj_is_cur_frame_slot_store(ir, &sp.ins[u], &usl) &&
                    usl == slot)
                {
                    return 0;
                }
            }
        }
    }
    return 1;
}

static int
mj_fence_can_switch_at(const MJMethod *m, JitBlockId bid,
                       const MJSnapPlan *snap_plan, const _PyJitIR *ir,
                       const BlockAlloc *ba, const MJCarry *carries,
                       const uint64_t *tpl_live_in,
                       const uint64_t *tpl_live_out, uint32_t k,
                       uint32_t resume_w)
{
    return mj_fence_can_switch_at_point(
        m, bid, snap_plan, ir, ba, carries, tpl_live_in, tpl_live_out,
        k, 0, resume_w);
}

static int
mj_fence_can_switch_before(const MJMethod *m, JitBlockId bid,
                           const MJSnapPlan *snap_plan, const _PyJitIR *ir,
                           const BlockAlloc *ba, const MJCarry *carries,
                           const uint64_t *tpl_live_in,
                           const uint64_t *tpl_live_out, uint32_t k,
                           uint32_t resume_w)
{
    return mj_fence_can_switch_at_point(
        m, bid, snap_plan, ir, ba, carries, tpl_live_in, tpl_live_out,
        k, 1, resume_w);
}

/* O(1) lookup of an explicit resume word attached via JIT_LOC_DRAIN on
 * `frame.DrainFinalizers` at `k` (replaces backward IR scanning). */
static uint32_t
mj_drain_loc_resume_word(const MJMethod *m, JitBlockId bid,
                         const _PyJitIR *ir, uint32_t k)
{
    const JitLocEntry *e = _PyJitLocTable_Get(
        m->loctab, _PyJitIR_InsLoc(ir, k));
    if (e == NULL || e->kind != (uint8_t)JIT_LOC_DRAIN || e->aux >= m->nwords) {
        return UINT32_MAX;
    }
    MJTermKind term = _PyMethodCfg_TermKind(m, bid);
    if (!_PyMethodCfg_IsCold(m, bid) &&
        (term == MJ_TERM_EXIT_INTERPRET ||
         term == MJ_TERM_EXIT_DISPATCH ||
         term == MJ_TERM_EXIT_RAISE ||
         term == MJ_TERM_EXIT_REDIRECT))
    {
        return UINT32_MAX;
    }
    return e->aux;
}

static uint16_t
const_pool_add(_PyJitZone *zone, ConstPool *cp, uint64_t v)
{
    for (uint32_t i = 0; i < cp->n; i++) {
        if (cp->vals[i] == v) {
            return (uint16_t)i;
        }
    }
    if (cp->n == cp->cap) {
        uint32_t want = cp->cap ? cp->cap * 2 : 32;
        uint64_t *nv = _PyJitZone_Grow(zone, cp->vals,
                                         (size_t)cp->cap * sizeof(uint64_t),
                                         (size_t)want * sizeof(uint64_t));
        int *nl = _PyJitZone_Grow(zone, cp->labels,
                                    (size_t)cp->cap * sizeof(int),
                                    (size_t)want * sizeof(int));
        if (nv == NULL || nl == NULL) {
            return UINT16_MAX;
        }
        cp->vals = nv;
        cp->labels = nl;
        cp->cap = want;
    }
    uint32_t idx = cp->n++;
    cp->vals[idx] = v;
    cp->labels[idx] = -1;
    return (uint16_t)idx;
}

static void
bind_block_alloc(_PyJitCodegen *c, const _PyJitIR *ir, const BlockAlloc *ba)
{
    c->ir = ir;
    c->end = ba->end;
    c->uses = ba->uses;
    c->loc = ba->loc;
    c->cur = NULL;
    c->holds = NULL;
    c->nholds = 0;
    c->consts = NULL;
    c->const_label = NULL;
    c->nconsts = 0;
    c->nspills = 0;
    c->loop = UINT32_MAX;
}

static void
bind_block_emit(_PyJitCodegen *c, const _PyJitIR *ir, const BlockAlloc *ba)
{
    c->ir = ir;
    c->end = ba != NULL ? ba->end : NULL;
    c->uses = ba != NULL ? ba->uses : NULL;
    c->loc = ba != NULL ? ba->loc : NULL;
    c->cur = ba != NULL ? ba->cur : NULL;
    c->holds = ba != NULL ? ba->holds : NULL;
    c->nholds = ba != NULL ? ba->nholds : 0;
    c->next_hold = 0;
    c->nlive = 0;
    c->slot_next = 0;
    c->has_facts = 0;
    c->facts = NULL;
    c->fused_value = _PyJIT_NO_REF;
    c->fuse_want = _PyJIT_NO_REF;
}

static void
extend_use(_PyJitCodegen *c, uint32_t nins, _PyJitRef v)
{
    if (v == _PyJIT_NO_REF || v >= nins) {
        return;
    }
    if (c->end[v] < nins) {
        c->end[v] = nins;
    }
    if (c->uses[v] != UINT16_MAX) {
        c->uses[v]++;
    }
}

static void
extend_carry_edge_uses(_PyJitCodegen *c, uint32_t nins, int32_t src_bid,
                       int32_t dst_bid, const MJCarry *carries)
{
    if (carries == NULL || dst_bid < 0) {
        return;
    }
    const MJCarry *cy = &carries[dst_bid];
    const MJCarryEdge *ce = mj_find_carry_edge(cy, src_bid, -1);
    if (ce == NULL) {
        return;
    }
    for (uint8_t i = 0; i < cy->ncarry; i++) {
        extend_use(c, nins, ce->src_ref[i]);
    }
}

static void
extend_term_uses(_PyJitCodegen *c, const MJMethod *m, JitBlockId bid,
                 const MJCarry *carries)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t nins = sp.n;
    MJTermKind term = _PyMethodCfg_TermKind(m, bid);
    switch (term) {
        case MJ_TERM_JUMP:
            extend_carry_edge_uses(c, nins, bid.v,
                                   _PyMethodCfg_Succ(m, bid, 0).v, carries);
            break;
        case MJ_TERM_BRANCH: {
            const MJTermBranch *br = _PyMethodCfg_TermBranch(m, bid);
            int32_t s0 = _PyMethodCfg_Succ(m, bid, 0).v;
            int32_t s1 = _PyMethodCfg_Succ(m, bid, 1).v;
            extend_use(c, nins, br->cond);
            extend_carry_edge_uses(c, nins, bid.v, s0, carries);
            if (s1 != s0) {
                extend_carry_edge_uses(c, nins, bid.v, s1, carries);
            }
            break;
        }
        case MJ_TERM_CASES: {
            const MJTermCases *cs = _PyMethodCfg_TermCases(m, bid);
            for (int i = 0; i < cs->call_nargs; i++) {
                extend_use(c, nins, cs->call_args[i]);
            }
            extend_use(c, nins, cs->call_out_slot);
            break;
        }
        case MJ_TERM_GEN_SUSPEND:
            extend_use(c, nins, _PyMethodCfg_TermGenSuspend(m, bid)->value);
            break;
        case MJ_TERM_GEN_RETURN:
            extend_use(c, nins, _PyMethodCfg_TermGenReturn(m, bid)->value);
            break;
        case MJ_TERM_EXIT_DISPATCH: {
            const MJTermDispatch *dp = _PyMethodCfg_TermDispatch(m, bid);
            extend_use(c, nins, dp->frame);
            if (!(dp->fast_call &&
                  dp->pc != _PyJIT_NO_REF &&
                  dp->pc < nins &&
                  sp.ins[dp->pc].op == _PyJIT_OP_core_Const)) {
                extend_use(c, nins, dp->pc);
            }
            break;
        }
        default:
            break;
    }
}

static int
sig_has_fpr_ret(const _PyTraceCSig *sig)
{
    _PyTraceCallLayout layout;
    if (_PyJitAbi_Classify(&_PyJitTarget_CAbi, sig, &layout) < 0) {
        return 1;
    }
    if (!layout.result_in_memory) {
        for (int r = 0; r < layout.nresult; r++) {
            if (layout.result[r].at.where == _PyJIT_LOC_FPR) {
                return 1;
            }
        }
    }
    return 0;
}

static void
emit_carry_moves(_PyJitCodegen *c, const MJMethod *m, const BlockAlloc *ballocs,
                 int32_t src_bid, int32_t dst_bid, const MJCarry *carries)
{
    if (carries == NULL || dst_bid < 0) {
        return;
    }
    const MJCarry *cy = &carries[dst_bid];
    if (!cy->active || cy->ncarry == 0) {
        return;
    }
    const MJCarryEdge *ce = mj_find_carry_edge(cy, src_bid, -1);
    if (ce == NULL) {
        return;
    }
    const _PyJitIR *dst_ir = _PyMethodCfg_BlockIR(m, jit_block_id(dst_bid));
    _PyJitMove moves[MJ_MAX_CARRY];
    int nm = 0;
    for (uint8_t i = 0; i < cy->ncarry; i++) {
        _PyJitLoc src_loc = c->loc[ce->src_ref[i]];
        _PyJitLoc dst_loc = ballocs[dst_bid].loc[cy->load_ins[i]];
        int cls = _PyJitCodegen_Class(dst_ir, cy->load_ins[i]);
        moves[nm++] = (_PyJitMove){dst_loc, src_loc, cls};
    }
    _PyJitAlloc_ParallelMove(c, moves, nm);
}

static void
record_exit_alias(_PyJitCodegen *c, _PyJitZone *zone, ExitAliases *ea,
                  int exit_idx, int label)
{
    if (exit_idx >= ea->cap) {
        int want = ea->cap ? ea->cap * 2 : 64;
        while (want <= exit_idx) {
            want *= 2;
        }
        int *more = _PyJitZone_Grow(zone, ea->items,
                                      (size_t)ea->cap * sizeof(int),
                                      (size_t)want * sizeof(int));
        if (more == NULL) {
            _PyJitAsm_Error(&c->a, "out of memory");
            return;
        }
        for (int i = ea->cap; i < want; i++) {
            more[i] = -1;
        }
        ea->items = more;
        ea->cap = want;
    }
    ea->items[exit_idx] = label;
}

static inline void
mj_verify_body_gates(const MJMethod *m, const uint8_t *reachable,
                     const uint32_t *body_gate_off,
                     const uint32_t *divert_stub_off)
{
#ifndef NDEBUG
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered && m->winfo[w].needs_gate) {
            int32_t eb = m->winfo[w].entry_block;
            if (eb < 0 || !reachable[eb]) {
                /* A no_ext_entry word whose block was folded unreachable emits
                 * no body code and needs no body gate. */
                assert(eb < 0 || _PyMethodCfg_NoExtEntry(m, jit_block_id(eb)));
                continue;
            }
            assert(body_gate_off[w] != UINT32_MAX);
            assert(divert_stub_off[w] != UINT32_MAX);
        }
    }
#else
    (void)m;
    (void)reachable;
    (void)body_gate_off;
    (void)divert_stub_off;
#endif
}

/* ---- Block lowering and CFG simplification ---- */

static int32_t
mj_cases_out_slot_off(const _PyJitCodegen *c, const MJMethod *m,
                      JitBlockId bid, const BlockAlloc *ba)
{
    _PyJitRef out_ref = _PyMethodCfg_TermCases(m, bid)->call_out_slot;
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (out_ref == _PyJIT_NO_REF || out_ref >= sp.n ||
        sp.ins[out_ref].op != _PyJIT_OP_core_Slot)
    {
        return -1;
    }
    uint32_t cursor = 0;
    for (uint32_t k = 0; k < sp.n; k++) {
        if (ba->skip != NULL && ba->skip[k]) {
            continue;
        }
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->op == _PyJIT_OP_core_Slot) {
            if (k == (uint32_t)out_ref) {
                return (int32_t)(c->slots_off + cursor);
            }
            int64_t sz = _PyJitV_core_Slot_in(ir, ins).size;
            if (sz > 0) {
                cursor += (uint32_t)_Py_SIZE_ROUND_UP(sz, 16);
            }
        }
    }
    return -1;
}

static void
mj_find_cases_carry_indices(const MJCarry *cy, const MJCarryEdge *ce,
                            int *out_pj, int *out_sj)
{
    int pj = -1, sj = -1;
    if (cy != NULL && cy->active && ce != NULL) {
        for (uint8_t j = 0; j < cy->ncarry; j++) {
            if (ce->is_second[j]) {
                sj = (int)j;
            }
            else {
                pj = (int)j;
            }
        }
    }
    *out_pj = pj;
    *out_sj = sj;
}

static void
emit_cases_payload(_PyJitCodegen *c, const MJMethod *m, JitBlockId bid, int ci,
                   const _PyJitOpInfo *info, const _PyJitLoc *parts,
                   const BlockAlloc *ballocs, const MJCarry *carries)
{
    const MJTermCases *cs = _PyMethodCfg_TermCases(m, bid);
    const _PyTraceCOutcome *o = &info->outcomes[ci];
    int32_t tgt = _PyMethodCfg_Succ(m, bid, ci).v;
    const MJCarry *cy = (tgt >= 0) ? &carries[tgt] : NULL;
    const MJCarryEdge *ce = (cy != NULL && cy->active && cy->ncarry >= 1)
        ? mj_find_carry_edge(cy, bid.v, (int8_t)ci) : NULL;
    int pj = -1, sj = -1;
    mj_find_cases_carry_indices(cy, ce, &pj, &sj);

    /* If second_slot is not carried, store it first: StoreTplSlot(..., deref=1)
     * uses only scratch regs so it preserves parts[o->payload] while reading
     * parts[_PyTRACE_PART_SLOT] before any payload carry move can overwrite a GPR. */
    if (cs->second_slot[ci] >= 0 && sj < 0) {
        _PyMethodTarget_StoreTplSlot(c, cs->second_slot[ci],
                                     parts[_PyTRACE_PART_SLOT],
                                     _PyJIT_GPR, 8, 0, 1);
    }

    if (cs->payload_slot[ci] >= 0 && o->payload != _PyTRACE_PART_NONE) {
        assert(o->payload < _PyTRACE_NPARTS);
        int cls = info->cases[ci] == _PyJIT_REP_F64 ? _PyJIT_FPR : _PyJIT_GPR;
        if (pj >= 0) {
            _PyJitLoc dst_loc = ballocs[tgt].loc[cy->load_ins[pj]];
            _PyJitTarget_MovePart(c, dst_loc, parts[o->payload], cls,
                                    o->width, o->is_signed);
            if (ce->need_mem[pj]) {
                _PyMethodTarget_StoreTplSlot(c, cs->payload_slot[ci], dst_loc,
                                             cls, 8, 0, 0);
            }
        }
        else {
            _PyMethodTarget_StoreTplSlot(c, cs->payload_slot[ci],
                                         parts[o->payload], cls,
                                         o->width, o->is_signed, 0);
        }
    }

    if (cs->second_slot[ci] >= 0 && sj >= 0) {
        int32_t out_off = mj_cases_out_slot_off(c, m, bid, &ballocs[bid.v]);
        assert(out_off >= 0 && (out_off % 8) == 0 &&
               (uint32_t)(out_off / 8) <= UINT16_MAX);
        _PyJitLoc sec_src = {_PyJIT_LOC_ARG, 0, (uint16_t)(out_off / 8)};
        _PyJitLoc dst_loc = ballocs[tgt].loc[cy->load_ins[sj]];
        _PyJitTarget_Move(c, dst_loc, sec_src, _PyJIT_GPR);
        if (ce->need_mem[sj]) {
            _PyMethodTarget_StoreTplSlot(c, cs->second_slot[ci], dst_loc,
                                         _PyJIT_GPR, 8, 0, 0);
        }
    }
}

static int
mj_op_can_reload_pinned(const _PyJitIns *ins)
{
    if (ins->op == _PyJIT_OP_own_Close) {
        return _PyJitClose_MayInvokeDealloc(ins);
    }
    if (ins->op == _PyJIT_OP_frame_DrainFinalizers) {
        return 1;
    }
    return _PyJit_Ops[ins->op].lowering == _PyJIT_LOWER_CALL &&
           mj_call_may_write_slots(ins->op);
}

static uint8_t
mj_op_wb_flush_mask(const _PyJitIR *ir, const _PyJitIns *ins,
                    uint8_t cur_dirty, uint8_t unc_mask)
{
    if (cur_dirty == 0) {
        return 0;
    }
    if (ins->op == _PyJIT_OP_own_Close) {
        if (!_PyJitClose_MayInvokeDealloc(ins)) {
            return 0;
        }
        /* Under Py_REF_DEBUG own.Close lowers as an inline C call; in release
         * builds the cold close stub flushes before _PyJit_Dealloc* calls. */
        return _PyTrace_OpRefDebugCalls(ins->op) ? cur_dirty : 0;
    }
    if (ins->op == _PyJIT_OP_frame_DrainFinalizers) {
        return cur_dirty;
    }
    int sl = -1;
    if (mj_is_cur_frame_slot_load(ir, ins, &sl) ||
        mj_is_cur_frame_slot_store(ir, ins, &sl)) {
        return 0;
    }
    if (ins->op == _PyJIT_OP_frame_SlotAddr ||
        (ins->op == _PyJIT_OP_obj_AddressAt &&
         ins->field == _PyJIT_FIELD_Frame_slots)) {
        return cur_dirty;
    }
    if (_PyJitOp_IsRawMem(ins->op) && !_PyJitOp_IsStore(ins->op)) {
        return cur_dirty;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (info->pure || info->effects == 0) {
        return 0;
    }
    if (_PyJitOp_MayTouchFrame(info) ||
        info->frame_args || info->binds_args || info->dead_frame ||
        (info->effects & (_PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_polls |
                          _PyJIT_EFFECT_switches_frame)) != 0 ||
        ((info->effects & _PyJIT_EFFECT_writes) != 0 &&
         _PyJitOp_WritesField(ins->op, _PyJIT_FIELD_Frame_slots))) {
        return cur_dirty;
    }
    if ((info->effects & _PyJIT_EFFECT_reads) != 0) {
        JitInsSpan sp = _PyJitIR_Span(ir);
        const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (a[i] < sp.n && sp.ins[a[i]].op == _PyJIT_OP_core_Frame) {
                return cur_dirty;
            }
        }
    }
    if ((info->effects & _PyJIT_EFFECT_allocates) != 0) {
        return (uint8_t)(cur_dirty & ~unc_mask);
    }
    return 0;
}

static uint8_t
mj_cases_wb_flush_mask(const MJMethod *m, JitBlockId bid, uint8_t cur_dirty,
                       uint8_t unc_mask)
{
    if (cur_dirty == 0) {
        return 0;
    }
    const MJTermCases *cs = _PyMethodCfg_TermCases(m, bid);
    const _PyJitOpInfo *info = &_PyJit_Ops[cs->call_op];
    if (cs->drain_after ||
        _PyJitOp_MayTouchFrame(info) ||
        info->frame_args || info->binds_args || info->dead_frame ||
        (info->effects & (_PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_polls |
                          _PyJIT_EFFECT_switches_frame)) != 0 ||
        ((info->effects & _PyJIT_EFFECT_writes) != 0 &&
         _PyJitOp_WritesField(cs->call_op, _PyJIT_FIELD_Frame_slots))) {
        return cur_dirty;
    }
    if ((info->effects & _PyJIT_EFFECT_reads) != 0) {
        JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, bid));
        for (int i = 0; i < cs->call_nargs; i++) {
            _PyJitRef a = cs->call_args[i];
            if (a < sp.n && sp.ins[a].op == _PyJIT_OP_core_Frame) {
                return cur_dirty;
            }
        }
    }
    if ((info->effects & _PyJIT_EFFECT_allocates) != 0) {
        return (uint8_t)(cur_dirty & ~unc_mask);
    }
    return 0;
}

/* Generic multi-way C call terminator (1..3 cases), sharing the same
 * _PyJitCodegen_Call / _PyJitTarget_Test contract as Python/jit/target/backend.c. */
/* Return 1 when every outcome of a drain_after CASES block jumps directly
 * (zero intervening IR, no payload store) into a block that unconditionally
 * drains finalizers (fast_drain_after, EXIT_RAISE, or GEN_RETURN). */
static int
mj_cases_can_skip_drain(const MJMethod *m, JitBlockId bid, const MJTermCases *cs)
{
    if (!cs->drain_after) {
        return 0;
    }
    for (int ci = 0; ci < cs->ncases; ci++) {
        JitBlockId sbid = _PyMethodCfg_Succ(m, bid, ci);
        if (!jit_block_is_valid(sbid) ||
            cs->payload_slot[ci] >= 0 || cs->second_slot[ci] >= 0 ||
            _PyJitIR_NIns(_PyMethodCfg_BlockIR(m, sbid)) != 0 ||
            _PyMethodCfg_NumGuards(m, sbid) != 0 ||
            _PyMethodCfg_HasBodyGate(m, sbid))
        {
            return 0;
        }
        MJTermKind sterm = _PyMethodCfg_TermKind(m, sbid);
        if (!((sterm == MJ_TERM_JUMP && _PyMethodCfg_FastDrainAfter(m, sbid)) ||
              sterm == MJ_TERM_EXIT_RAISE ||
              sterm == MJ_TERM_GEN_RETURN))
        {
            return 0;
        }
    }
    return 1;
}

static void
emit_cases_terminator(_PyJitCodegen *c, const MJMethod *m,
                      const _PyJitMethodEmit *me, JitBlockId bid,
                      const MJCodegenBlock *cg_blocks,
                      const BlockAlloc *ballocs, const MJCarry *carries,
                      int *exit_labels, uint32_t nexits,
                      MJTrampolines *tramps, int32_t next_bid,
                      uint8_t cur_dirty)
{
    const MJTermCases *cs = _PyMethodCfg_TermCases(m, bid);
    const _PyJitOpInfo *info = &_PyJit_Ops[cs->call_op];
    const _PyTraceCSig *sig = &info->csig;
    int to_area = info->out == _PyTRACE_OUT_AREA;
    assert(sig->nargs == cs->call_nargs + to_area && info->outcomes != NULL);

    _PyTraceCallArg args[_PyTRACE_MAX_C_ARGS];
    for (int i = 0; i < cs->call_nargs; i++) {
        args[i] = (_PyTraceCallArg){_PyTRACE_SRC_VALUE, c->loc[cs->call_args[i]], 0};
    }
    if (to_area) {
        args[cs->call_nargs] = (_PyTraceCallArg){
            _PyTRACE_SRC_STACK_ADDR, {0}, (int64_t)c->area_off
        };
    }

    _PyJitLoc slot = {_PyJIT_LOC_NONE, 0, 0};
    if (info->out == _PyTRACE_OUT_SLOT) {
        slot = c->loc[cs->call_args[cs->call_nargs - 1]];
        if (slot.where == _PyJIT_LOC_GPR &&
            !(_PyJitTarget_CAbi.preserved[_PyJIT_GPR] & (1u << slot.reg))) {
            assert(info->area == 0);
            _PyJitLoc kept = _PyJitCodegen_AreaLoc(c, 0);
            _PyJitTarget_Move(c, kept, slot, _PyJIT_GPR);
            slot = kept;
        }
    }

    _PyJitCodegen_EmitHonestyEnter(c, info);
    _PyTraceCallLayout layout;
    if (_PyJitCodegen_CallCValueArea(cs->call_op) >= 0) {
        if (_PyJitCodegen_CallCValue(c, cs->call_op, cs->call_args, &layout) < 0) {
            return;
        }
    }
    else {
        _PyTraceCallArg result = {_PyTRACE_SRC_STACK_ADDR, {0}, (int64_t)c->area_off};
        if (_PyJitCodegen_Call(c, info->call, sig, args, &result, &layout) < 0) {
            return;
        }
    }
    _PyJitCodegen_EmitHonestyLeave(c, info);
    if (m->plan.npinned_locals > 0 &&
        (cs->writes_slots_direct || mj_call_may_write_slots(cs->call_op)))
    {
        if (cs->writes_slots_direct || mj_call_writes_slots_directly(cs->call_op)) {
            _PyMethodTarget_ReloadPinnedLocals(c, me);
        }
        else {
            _PyMethodTarget_ReloadPinnedLocalsIfDisturbed(
                c, me, tramps, _PyMethodCfg_IsCold(m, bid));
        }
    }

    /* Drain pending finalizers ONCE right after the C call when results live
     * only in integer return registers or stack memory (preserving return
     * registers in the shared trampoline), instead of duplicating the check
     * across every case outcome. */
    int has_fpr_ret = 0;
    if (!layout.result_in_memory) {
        for (int r = 0; r < layout.nresult; r++) {
            if (layout.result[r].at.where == _PyJIT_LOC_FPR) {
                has_fpr_ret = 1;
            }
        }
    }
    int effective_drain = cs->drain_after && !mj_cases_can_skip_drain(m, bid, cs);
    int drain_once = effective_drain && !has_fpr_ret;
    if (drain_once) {
        _PyMethodTarget_EmitDrainCheck(c, tramps, 1);
    }

    _PyJitLoc parts[_PyTRACE_NPARTS];
    for (int p = 0; p < _PyTRACE_NPARTS; p++) {
        parts[p] = (_PyJitLoc){_PyJIT_LOC_NONE, 0, 0};
    }
    for (int r = 0; r < 2 && r < layout.nresult && !layout.result_in_memory; r++) {
        parts[_PyTRACE_PART_R0 + r] = layout.result[r].at;
    }
    for (uint32_t w = 0; w < 3 && 8 * w < info->area; w++) {
        parts[_PyTRACE_PART_M0 + w] = _PyJitCodegen_AreaLoc(c, (int)w);
    }
    parts[_PyTRACE_PART_SLOT] = slot;

    int32_t succ[MJ_MAX_CASES];
    int need_body[MJ_MAX_CASES];
    int case_lbl[MJ_MAX_CASES];
    int case_tgt_lbl[MJ_MAX_CASES];
    int case_is_carry[MJ_MAX_CASES];
    uint8_t case_flush[MJ_MAX_CASES];
    for (int ci = 0; ci < cs->ncases; ci++) {
        MJTarget stgt = _PyMethodCfg_SuccTarget(m, bid, ci);
        succ[ci] = mj_target_is_block(stgt) ? mj_target_block(stgt).v : -1;
        const _PyTraceCOutcome *o = &info->outcomes[ci];
        int has_payload = (cs->payload_slot[ci] >= 0 && o->payload != _PyTRACE_PART_NONE);
        if (has_payload && succ[ci] >= 0) {
            int32_t tgt = succ[ci];
            const MJCarry *cy = &carries[tgt];
            const MJCarryEdge *ce = (cy->active && cy->ncarry >= 1)
                ? mj_find_carry_edge(cy, bid.v, (int8_t)ci) : NULL;
            int pj = -1, sj = -1;
            mj_find_cases_carry_indices(cy, ce, &pj, &sj);
            if (pj >= 0 && !ce->need_mem[pj] &&
                o->width == 8 &&
                _PyJitLoc_Equal(ballocs[tgt].loc[cy->load_ins[pj]], parts[o->payload])) {
                has_payload = 0;
            }
        }
        int has_second = (cs->second_slot[ci] >= 0);
        int has_drain = (effective_drain && !drain_once);
        uint8_t fl = (succ[ci] >= 0)
            ? (uint8_t)(cur_dirty & ~_PyMethodCfg_WbMask(m, jit_block_id(succ[ci])))
            : cur_dirty;
        case_flush[ci] = fl;
        need_body[ci] = has_payload || has_second || has_drain || (fl != 0);
        case_tgt_lbl[ci] = mj_target_label(
            c, cg_blocks, carries, exit_labels, nexits, bid.v, (int8_t)ci, stgt,
            &case_is_carry[ci]);
        case_lbl[ci] = need_body[ci]
            ? _PyJitAsm_Label(&c->a)
            : case_tgt_lbl[ci];
    }

    /* Fast path for 2-case CASES when case 1 needs no slot-store body (the 95%
     * common case: case 0 is hot, case 1 is cold err/miss/due): invert case 0's
     * test to jump directly to succ[1], and fall straight through into case 0's
     * body and next_bid with zero extra jumps. */
    if (cs->ncases == 2 && !need_body[1] && info->outcomes[0].ntests > 0) {
        const _PyTraceCOutcome *o0 = &info->outcomes[0];
        for (int t = 0; t < o0->ntests; t++) {
            _PyJitTarget_Test(c, &o0->tests[t], parts[o0->tests[t].part],
                                0, 0, case_lbl[1]);
        }
        if (need_body[0]) {
            emit_cases_payload(c, m, bid, 0, info, parts, ballocs, carries);
            if (effective_drain && !drain_once) {
                _PyMethodTarget_EmitDrainCheck(c, tramps, 0);
            }
            if (case_flush[0] != 0) {
                _PyMethodTarget_FlushPinnedLocals(c, me, case_flush[0]);
            }
        }
        if (!(succ[0] == next_bid && case_is_carry[0])) {
            _PyJitTarget_Jump(c, case_tgt_lbl[0]);
        }
        return;
    }

    if (cs->ncases > 1) {
        for (int ci = 0; ci < cs->ncases; ci++) {
            const _PyTraceCOutcome *o = &info->outcomes[ci];
            if (ci == cs->ncases - 1 || o->ntests == 0) {
                if (!need_body[ci] && succ[ci] == next_bid && case_is_carry[ci]) {
                    /* Will fall straight through if no body stubs follow. */
                    int any_body = 0;
                    for (int k = 0; k < cs->ncases; k++) {
                        if (need_body[k]) {
                            any_body = 1;
                            break;
                        }
                    }
                    if (!any_body) {
                        break;
                    }
                }
                _PyJitTarget_Jump(c, case_lbl[ci]);
                break;
            }
            if (o->ntests == 1) {
                _PyJitTarget_Test(c, &o->tests[0], parts[o->tests[0].part],
                                    ci, 1, case_lbl[ci]);
            }
            else {
                int miss = _PyJitAsm_Label(&c->a);
                for (int t = 0; t < o->ntests; t++) {
                    _PyJitTarget_Test(c, &o->tests[t], parts[o->tests[t].part],
                                        ci, 0, miss);
                }
                _PyJitTarget_Jump(c, case_lbl[ci]);
                _PyJitAsm_Bind(&c->a, miss);
            }
        }
    }

    /* Emit only cases that need a body, placing any case whose succ matches
     * next_bid last so it falls straight through without a jump. */
    int body_order[MJ_MAX_CASES];
    int nbodies = 0;
    int fall_ci = -1;
    for (int ci = 0; ci < cs->ncases; ci++) {
        if (!need_body[ci]) {
            continue;
        }
        if (fall_ci < 0 && succ[ci] == next_bid && case_is_carry[ci]) {
            fall_ci = ci;
        }
        else {
            body_order[nbodies++] = ci;
        }
    }
    if (fall_ci >= 0) {
        body_order[nbodies++] = fall_ci;
    }
    for (int bi = 0; bi < nbodies; bi++) {
        int ci = body_order[bi];
        if (cs->ncases > 1) {
            _PyJitAsm_Bind(&c->a, case_lbl[ci]);
        }
        emit_cases_payload(c, m, bid, ci, info, parts, ballocs, carries);
        if (cs->drain_after && !drain_once) {
            _PyMethodTarget_EmitDrainCheck(c, tramps, 0);
        }
        if (case_flush[ci] != 0) {
            _PyMethodTarget_FlushPinnedLocals(c, me, case_flush[ci]);
        }
        int32_t tgt = succ[ci];
        if (!(bi == nbodies - 1 && tgt == next_bid && case_is_carry[ci])) {
            _PyJitTarget_Jump(c, case_tgt_lbl[ci]);
        }
    }
    if (cs->ncases == 1 && nbodies == 0 &&
        !(succ[0] == next_bid && case_is_carry[0]))
    {
        _PyJitTarget_Jump(c, case_tgt_lbl[0]);
    }
}

static void
mj_after_lower_pinned(_PyJitCodegen *c, const MJMethod *m,
                      const _PyJitMethodEmit *me,
                      MJTrampolines *tramps, int is_cold,
                      const _PyJitIR *ir, uint32_t k)
{
    if (m->plan.npinned_locals == 0) {
        return;
    }
    int wslot = -1;
    JitInsSpan sp = _PyJitIR_Span(ir);
    const _PyJitIns *ins = &sp.ins[k];
    if (mj_is_cur_frame_slot_store(ir, ins, &wslot)) {
        for (int p = 0; p < m->plan.npinned_locals; p++) {
            if (wslot == m->plan.pinned_slot[p]) {
                _PyJitRef vr = _PyJitSpan_Operands(sp, ins)[1];
                _PyMethodTarget_SyncPinnedStore(c, me, p, c->cur[vr]);
                return;
            }
        }
        return;
    }
    uint16_t op = ins->op;
    if (_PyJit_Ops[op].lowering == _PyJIT_LOWER_CALL &&
        mj_call_may_write_slots(op)) {
        if (mj_call_writes_slots_directly(op)) {
            _PyMethodTarget_ReloadPinnedLocals(c, me);
        }
        else {
            _PyMethodTarget_ReloadPinnedLocalsIfDisturbed(c, me, tramps, is_cold);
        }
    }
    else if (_PyTrace_OpRefDebugCalls(op) &&
             op == _PyJIT_OP_own_Close &&
             _PyJitClose_MayInvokeDealloc(ins)) {
        _PyMethodTarget_ReloadPinnedLocalsIfDisturbed(c, me, tramps, is_cold);
    }
}

typedef struct {
    MJFlushStub *stubs;
    uint32_t nstubs;
    uint32_t stubs_cap;
    uint8_t *cold_wb_flush;
    uint32_t cold_wb_cap;
    uint8_t *divert_wb_flush;
    int32_t *divert_gate_bid;
} MJWbEmit;

static int
mj_get_flush_stub(_PyJitCodegen *c, _PyJitZone *zone, MJWbEmit *wb,
                  int tgt_label, uint8_t mask)
{
    for (uint32_t i = 0; i < wb->nstubs; i++) {
        if (wb->stubs[i].tgt_label == tgt_label && wb->stubs[i].mask == mask) {
            return wb->stubs[i].stub_label;
        }
    }
    if (wb->nstubs == wb->stubs_cap) {
        uint32_t want = wb->stubs_cap ? wb->stubs_cap * 2 : 16;
        MJFlushStub *more = _PyJitZone_Grow(
            zone, wb->stubs,
            (size_t)wb->stubs_cap * sizeof(MJFlushStub),
            (size_t)want * sizeof(MJFlushStub));
        if (more == NULL) {
            _PyJitAsm_Error(&c->a, "out of memory");
            return tgt_label;
        }
        wb->stubs = more;
        wb->stubs_cap = want;
    }
    int stub_lbl = _PyJitAsm_Label(&c->a);
    wb->stubs[wb->nstubs++] = (MJFlushStub){
        .tgt_label = tgt_label,
        .mask = mask,
        .stub_label = stub_lbl,
    };
    return stub_lbl;
}

static void
mj_record_cold_wb_flush(_PyJitCodegen *c, _PyJitZone *zone, MJWbEmit *wb,
                        int idx, uint8_t mask)
{
    if ((uint32_t)idx >= wb->cold_wb_cap) {
        uint32_t want = wb->cold_wb_cap ? wb->cold_wb_cap * 2 : 64;
        while (want <= (uint32_t)idx) {
            want *= 2;
        }
        uint8_t *more = _PyJitZone_Grow(zone, wb->cold_wb_flush,
                                        (size_t)wb->cold_wb_cap, (size_t)want);
        if (more == NULL) {
            _PyJitAsm_Error(&c->a, "out of memory");
            return;
        }
        memset(more + wb->cold_wb_cap, 0, (size_t)(want - wb->cold_wb_cap));
        wb->cold_wb_flush = more;
        wb->cold_wb_cap = want;
    }
    wb->cold_wb_flush[idx] = mask;
}

/* Return 1 if lowering instruction j preserves CPU flags (used to fuse
 * single-use flag-producing compares with a following Guard, SameBool, or
 * MJ_TERM_BRANCH across skipped ops, leaf-mode RC elision, and target-owned
 * flag-preserving ops). */
static int
mj_ins_preserves_flags(const _PyJitCodegen *c, const _PyJitIR *ir,
                       const BlockAlloc *ba, uint32_t j, int leaf_mode)
{
    if (ba != NULL && ba->skip != NULL && ba->skip[j]) {
        return 1;
    }
    if (leaf_mode && (_PyJit_Ops[_PyJitIR_Span(ir).ins[j].op].aspects & _PyJIT_ASPECT_RC) != 0) {
        return 1;
    }
    return _PyMethodTarget_InsPreservesFlags(c, ir, j);
}

static int
mj_ref_is_carried_out(const MJMethod *m, JitBlockId bid,
                      const MJCarry *carries, _PyJitRef k)
{
    if (carries == NULL) {
        return 0;
    }
    int32_t succs[MJ_MAX_CASES];
    int ns = 0;
    _PyMethodCfg_BlockSuccs(m, bid, succs, &ns);
    for (int si = 0; si < ns; si++) {
        int32_t dst = succs[si];
        if (dst < 0) {
            continue;
        }
        const MJCarry *cy = &carries[dst];
        if (!cy->active || cy->ncarry == 0) {
            continue;
        }
        const MJCarryEdge *ce = mj_find_carry_edge(cy, bid.v, -1);
        if (ce == NULL) {
            continue;
        }
        for (uint8_t i = 0; i < cy->ncarry; i++) {
            if (ce->src_ref[i] == k) {
                return 1;
            }
        }
    }
    return 0;
}

/* Plan direct flag-only predicate fusion for instruction k:
 * returns 1 if every live use of k in block bid is a flag-only consumer
 * (trace.Guard, MJ_TERM_BRANCH, or final trace.ColdCallIfFalse / SameBool /
 * bool-constant Eq/Ne) and every intervening instruction preserves CPU flags.
 * In leaf_mode, restricts to single-use consumers handled directly by lower.c.
 * When returning 1, sets *out_last_use to the last consumer index (ir->nins
 * if MJ_TERM_BRANCH consumes k). */
static int
mj_plan_predicate_fuse(const _PyJitCodegen *c, const MJMethod *m,
                       JitBlockId bid, const _PyJitIR *ir,
                       const BlockAlloc *ba, const MJCarry *carries,
                       uint32_t k, int leaf_mode, int saw_deferred_close,
                       uint32_t *out_last_use)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint16_t op = sp.ins[k].op;
    if (c->uses == NULL || c->uses[k] == 0 || c->uses[k] == UINT16_MAX ||
        _PyTrace_IsStress(c->stress) ||
        sp.ins[k].rep != _PyJIT_REP_BOOL ||
        _PyJit_Ops[op].lowering != _PyJIT_LOWER_MACHINE ||
        (_PyJit_Machine[op].flags & _PyJIT_CON_FUSES) == 0 ||
        op == _PyJIT_OP_obj_ListEnsureRoom ||
        op == _PyJIT_OP_core_ColdCallIfFalse ||
        mj_ref_is_carried_out(m, bid, carries, (_PyJitRef)k))
    {
        return 0;
    }

    uint32_t end_hint = c->end[k];
    uint32_t branch_uses = 0;
    if (_PyMethodCfg_TermKind(m, bid) == MJ_TERM_BRANCH &&
        _PyMethodCfg_TermBranch(m, bid)->cond == k)
    {
        if (mj_target_eq(_PyMethodCfg_SuccTarget(m, bid, 0),
                         _PyMethodCfg_SuccTarget(m, bid, 1)))
        {
            return 0;
        }
        branch_uses = 1;
    }
    else if (mj_ref_used_by_term(m, bid, (_PyJitRef)k)) {
        return 0;
    }

    uint32_t last_use = 0;
    if (c->uses[k] == 1) {
        if (branch_uses) {
            if (end_hint != sp.n) {
                return 0;
            }
            last_use = sp.n;
        }
        else {
            if (end_hint >= sp.n || end_hint <= k ||
                (ba != NULL && ba->skip != NULL && ba->skip[end_hint]))
            {
                return 0;
            }
            const _PyJitIns *consumer = &sp.ins[end_hint];
            if (consumer->keeper == k) {
                return 0;
            }
            if (consumer->op == _PyJIT_OP_core_Guard) {
                if (_PyJitV_core_Guard_of(ir, (_PyJitRef)end_hint).cond != k) {
                    return 0;
                }
            }
            else if (!leaf_mode &&
                     consumer->op == _PyJIT_OP_core_ColdCallIfFalse)
            {
                _PyJitV_core_ColdCallIfFalse cv =
                    _PyJitV_core_ColdCallIfFalse_of(ir, (_PyJitRef)end_hint);
                if (cv.cond != k || cv.arg == k || cv.fn == k ||
                    sp.ins[cv.fn].op != _PyJIT_OP_core_Const)
                {
                    return 0;
                }
            }
            else if (_PyJitCodegen_MatchBoolConstCmp(
                         ir, consumer, (_PyJitRef)k, NULL))
            {
                /* Fusable into SameBool / Eq(bool, 0/1) / Ne(bool, 0/1). */
            }
            else {
                return 0;
            }
            last_use = end_hint;
        }
    }
    else {
        uint32_t scan_end = (end_hint < sp.n) ? (end_hint + 1u) : sp.n;
        uint32_t skipped_uses = 0;
        uint32_t guard_uses = 0;
        uint32_t final_ins_uses = 0;
        uint32_t last_ins_use = 0;
        for (uint32_t j = k + 1; j < scan_end; j++) {
            const _PyJitIns *jins = &sp.ins[j];
            if (jins->keeper == k) {
                return 0;
            }
            const _PyJitRef *a = _PyJitSpan_Operands(sp, jins);
            uint32_t cnt = 0;
            for (int oi = 0; oi < jins->nargs; oi++) {
                if (a[oi] == k) {
                    cnt++;
                }
            }
            if (cnt == 0) {
                continue;
            }
            if (ba != NULL && ba->skip != NULL && ba->skip[j]) {
                skipped_uses += cnt;
                continue;
            }
            if (cnt != 1 || final_ins_uses != 0) {
                return 0;
            }
            if (jins->op == _PyJIT_OP_core_Guard &&
                _PyJitV_core_Guard_of(ir, (_PyJitRef)j).cond == k)
            {
                guard_uses++;
                last_ins_use = j;
            }
            else if (!leaf_mode && jins->op == _PyJIT_OP_core_ColdCallIfFalse &&
                     branch_uses == 0)
            {
                _PyJitV_core_ColdCallIfFalse cv =
                    _PyJitV_core_ColdCallIfFalse_of(ir, (_PyJitRef)j);
                if (cv.cond != k || cv.arg == k || cv.fn == k ||
                    sp.ins[cv.fn].op != _PyJIT_OP_core_Const)
                {
                    return 0;
                }
                final_ins_uses = 1;
                last_ins_use = j;
            }
            else if (branch_uses == 0 &&
                     _PyJitCodegen_MatchBoolConstCmp(ir, jins, (_PyJitRef)k, NULL))
            {
                final_ins_uses = 1;
                last_ins_use = j;
            }
            else {
                return 0;
            }
        }
        uint32_t live_uses = guard_uses + final_ins_uses + branch_uses;
        if (live_uses == 0 || skipped_uses + live_uses != (uint32_t)c->uses[k]) {
            return 0;
        }
        if (leaf_mode && live_uses != 1) {
            return 0;
        }
        last_use = branch_uses ? sp.n : last_ins_use;
    }

    int deferred = saw_deferred_close;
    for (uint32_t j = k + 1; j < last_use; j++) {
        if (ba != NULL && ba->skip != NULL && ba->skip[j]) {
            continue;
        }
        const _PyJitIns *jins = &sp.ins[j];
        if (!leaf_mode && jins->op == _PyJIT_OP_core_Guard &&
            _PyJitV_core_Guard_of(ir, (_PyJitRef)j).cond == k)
        {
            /* Fused non-final trace.Guard emits only jcc and preserves flags. */
            continue;
        }
        if (jins->op == _PyJIT_OP_own_Close) {
            /* A second own.Close after an earlier (or newly) deferred close
             * may emit _PyMethodTarget_EmitFastDrainAndCheck, clobbering
             * CPU flags before last_use consumes them. */
            if (deferred) {
                return 0;
            }
            if (_PyJitClose_MayInvokeDealloc(jins)) {
                deferred = 1;
            }
        }
        else if (deferred && !leaf_mode &&
                 mj_ins_has_observable_side_effect(jins))
        {
            /* A deferred-close observer fence may flush right before `j`,
             * clobbering CPU flags across the live fused predicate. */
            return 0;
        }
        if (!mj_ins_preserves_flags(c, ir, ba, j, leaf_mode)) {
            return 0;
        }
    }
    if (branch_uses && !leaf_mode && deferred) {
        /* A pre-branch deferred-close fence clobbers CPU flags before
         * BranchCond; keep the branch condition materialized in a GPR. */
        return 0;
    }
    if (out_last_use != NULL) {
        *out_last_use = last_use;
    }
    return 1;
}

typedef struct {
    MJBlockAnnot *blocks;
    uint32_t nblocks;
    uint32_t blocks_cap;
    JitAnnotBuilder shared;
    uint8_t  failed;
    uint32_t cur_annot_flags;
} MJAnnotBuilder;

static inline uint32_t
mj_annot_stream_off(const MJAnnotBuilder *ab, uint32_t asm_len)
{
    return ab->shared.in_cold ? (asm_len - ab->shared.hot_base) : asm_len;
}

static void
mj_annot_push_span(MJAnnotBuilder *ab, uint32_t bid, uint32_t off_start,
                   uint32_t off_end, JitLocId loc, uint16_t op, int16_t slot,
                   uint8_t role)
{
    if (ab == NULL || ab->failed || off_end <= off_start) {
        return;
    }
    _PyJitAnnot_PushSpan(&ab->shared, (int32_t)bid, off_start, off_end,
                         loc, op, slot, role);
    if (ab->shared.failed) {
        ab->failed = 1;
    }
}

static void
mj_annot_classify_ins(const _PyJitIR *ir, uint32_t k,
                      uint8_t *out_role, int16_t *out_slot,
                      uint32_t *io_flags)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    const _PyJitIns *ins = &sp.ins[k];
    uint16_t op = ins->op;
    *out_slot = -1;
    int fsl = -1;
    if (mj_is_cur_frame_slot_store(ir, ins, &fsl) ||
        mj_is_cur_frame_slot_load(ir, ins, &fsl))
    {
        *out_role = (uint8_t)JIT_SPAN_FRAME_SYNC;
        *out_slot = (int16_t)fsl;
        return;
    }
    if (_PyJitOp_IsTplSlot(op)) {
        *out_role = (uint8_t)JIT_SPAN_TEMPLATE_SLOT;
        *out_slot = (int16_t)ins->imm;
        return;
    }
    if (_PyJitOp_IsFieldOp(op)) {
        if (ins->field == _PyJIT_FIELD_Dict_keys && _PyJitOp_IsStore(op)) {
            *io_flags |= MJ_ANNOT_F_FIXED_KEY_DICT;
        }
        else if (ins->field == _PyJIT_FIELD_DictKeys_index_bytes) {
            *io_flags |= MJ_ANNOT_F_INT_DICT_PROBE;
        }
        *out_role = (uint8_t)(_PyJitOp_IsFrameSlotOp(op)
            ? JIT_SPAN_FRAME_SYNC : JIT_SPAN_FIELD);
        *out_slot = (ins->imm >= -1 && ins->imm < 32767) ? (int16_t)ins->imm : -1;
        return;
    }
    if (_PyJitOp_IsRawMem(op)) {
        *out_role = (uint8_t)JIT_SPAN_FIELD;
        return;
    }
    if (op == _PyJIT_OP_obj_DictFirstProbe ||
        op == _PyJIT_OP_obj_DictSubscriptSlot ||
        op == _PyJIT_OP_obj_DictAssignSlot)
    {
        *io_flags |= MJ_ANNOT_F_INT_DICT_PROBE;
    }
    if (op == _PyJIT_OP_arith_AddDoubles || op == _PyJIT_OP_arith_SubDoubles ||
        op == _PyJIT_OP_arith_MulDoubles || op == _PyJIT_OP_arith_DivDoubles ||
        op == _PyJIT_OP_val_AsDouble || op == _PyJIT_OP_val_FloatWord)
    {
        *io_flags |= MJ_ANNOT_F_UNBOXED_F64;
    }
    if (op == _PyJIT_OP_core_Guard && ins->nargs >= 1) {
        _PyJitRef cr = _PyJitSpan_Operands(sp, ins)[0];
        if (cr < sp.n && sp.ins[cr].op == _PyJIT_OP_arith_LtU) {
            *io_flags |= MJ_ANNOT_F_BOUNDS_GUARD;
        }
        *out_role = (uint8_t)JIT_SPAN_GUARD;
        return;
    }
    if (op == _PyJIT_OP_arith_FloorDivChecked || op == _PyJIT_OP_arith_ModScaled ||
        op == _PyJIT_OP_arith_LshiftChecked || op == _PyJIT_OP_arith_RshiftScaled)
    {
        /* Only set MJ_ANNOT_F_CONST_SHIFT_DIV when the constant RHS
         * actually qualifies for the backend's constant power-of-2 / shift
         * fast lowering (matches backends/{x86_64,aarch64}/lower.c eligibility). */
        if (ins->imm == 0 && ins->nargs >= 2) {
            _PyJitRef rhs = _PyJitSpan_Operands(sp, ins)[1];
            if (rhs < sp.n && sp.ins[rhs].op == _PyJIT_OP_core_Const) {
                int64_t bimm = sp.ins[rhs].imm;
                if (_PyValue_FloorScaled(bimm) == bimm) {
                    int64_t b_un = _PyValue_UnscaleInt(bimm);
                    if (op == _PyJIT_OP_arith_FloorDivChecked ||
                        op == _PyJIT_OP_arith_ModScaled)
                    {
                        if (b_un > 0 &&
                            ((uint64_t)b_un & ((uint64_t)b_un - 1u)) == 0)
                        {
                            *io_flags |= MJ_ANNOT_F_CONST_SHIFT_DIV;
                        }
                    }
                    else if (b_un >= 0) {
                        *io_flags |= MJ_ANNOT_F_CONST_SHIFT_DIV;
                    }
                }
            }
        }
    }
    if (_PyJit_Ops[op].lowering == _PyJIT_LOWER_CALL) {
        *out_role = (uint8_t)JIT_SPAN_CALL;
        return;
    }
    *out_role = _PyJitAnnot_ClassifyIns(ir, k, out_slot);
}

static void
mj_annot_free(MJUnitAnnot *annot)
{
    if (annot != NULL) {
        PyMem_RawFree(annot->blocks);
        _PyJitAnnot_Free(annot->shared);
        PyMem_RawFree(annot);
    }
}

static void
mj_emit_block_record_exits(_PyJitCodegen *c, MJMethod *m, JitBlockId bid,
                           const MJCodegenBlock *cg_blocks,
                           int *exit_labels, uint32_t nexits,
                           int first_exit, uint8_t cur_dirty,
                           const uint8_t *exit_dirty,
                           const MJSnapCaptured *exit_snaps,
                           ExitAliases *exit_aliases, MJWbEmit *wb,
                           MJSnapStubList *snap_stubs)
{
    uint16_t nguards = _PyMethodCfg_NumGuards(m, bid);
    for (int e = first_exit; e < c->nexits && !c->a.failed; e++) {
        uint16_t g = c->exits[e].snap;
        assert(g < nguards);
        MJTarget tgt = _PyMethodCfg_GuardTargetEx(m, bid, g);
        int rel = e - first_exit;
        uint8_t ed = (rel >= 0 && rel < MJ_MAX_BLOCK_GUARDS)
            ? exit_dirty[rel] : cur_dirty;
        uint8_t tgt_wb = mj_target_is_block(tgt)
            ? _PyMethodCfg_WbMask(m, mj_target_block(tgt)) : 0u;
        int raw_lbl = mj_target_label(c, cg_blocks, NULL, exit_labels, nexits,
                                      bid.v, -1, tgt, NULL);
        uint8_t fl = (uint8_t)(ed & ~tgt_wb);
        int tgt_lbl = (fl != 0)
            ? mj_get_flush_stub(c, &m->zone, wb, raw_lbl, fl)
            : raw_lbl;
        if (exit_snaps != NULL && rel >= 0 && rel < (int)nguards &&
            exit_snaps[rel].nhomes > 0)
        {
            tgt_lbl = _PyMethodSnap_GetOrAddStub(
                c, &m->zone, snap_stubs, tgt_lbl, &exit_snaps[rel]);
        }
        record_exit_alias(c, &m->zone, exit_aliases, e, tgt_lbl);
    }
}

/* Per-block deferred-close tracking across emit_block().  When a deallocating
 * own.Close cannot attach an immediate observer-switch fence (e.g. due to a
 * live non-cache tpl_slot, deferred store, or intermediate close), track its
 * resume word so we flush at the earliest sound boundary before Frame.instr_ptr
 * is overwritten or the terminator runs. */
typedef struct {
    uint8_t active;
    uint8_t has_resume;
    uint8_t side_effect_after;
    uint32_t close_k;
    uint32_t resume_word;
} MJDeferredCloseState;

typedef enum {
    MJ_DEFERRED_FENCE_NONE = 0,
    MJ_DEFERRED_FENCE_PRE_TERM,
    MJ_DEFERRED_FENCE_BRANCH_EDGE,
} MJDeferredFenceKind;

typedef struct {
    MJDeferredFenceKind kind;
    uint32_t resume_word;
} MJDeferredFencePlan;

/* Lower one MJBlock into codegen stream `c`:
 * 1. Prologue: bind block label and optional loop-entry counter, diversion body
 *    gate (`body_gate_off` / `divert_wb_flush`), fast-tuple2, and fast-return
 *    arms (`has_fast_ret == 2` emits no body IR).
 * 2. Body loop: `cur_dirty` starts at `b->wb_mask` (unsynced pinned locals);
 *    before `ins[k]`, flush bits required by `mj_op_wb_flush_mask`; after
 *    lowering, tag cold-close stubs with `cur_dirty` (0 if non-deallocating)
 *    and capture `exit_dirty` + deferred temp snapshot homes before the next
 *    instruction mutates `cur_dirty` or overwrites home registers.
 * 3. Exits & terminator: chain guard exits through snapshot/flush stubs, then
 *    emit carry moves and flush `(cur_dirty & ~succ->wb_mask)` per edge
 *    (BRANCH sends taken-edge flushes to a cold stub to preserve fallthrough). */
static void
emit_block_terminator(_PyJitCodegen *c, MJMethod *m, const _PyJitMethodEmit *me,
                      JitBlockId bid, const MJCodegenBlock *cg_blocks,
                      const BlockAlloc *ballocs,
                      const MJCarry *carries, int *exit_labels, uint32_t nexits,
                      MJTrampolines *tramps,
                      int32_t next_bid, int inline_hot_dispatch,
                      MJSiteEmit *site_emits, MJWbEmit *wb, uint8_t cur_dirty,
                      MJDeferredFencePlan deferred_fence)
{
    uint8_t blk_vm = mj_block_viter_mask_u8(m, bid);
    if (deferred_fence.kind == MJ_DEFERRED_FENCE_PRE_TERM) {
        assert(c->fused_value == _PyJIT_NO_REF);
        assert(deferred_fence.resume_word < m->nwords);
        if (cur_dirty != 0) {
            _PyMethodTarget_FlushPinnedLocals(c, me, cur_dirty);
            cur_dirty = 0;
        }
        _PyMethodTarget_EmitFastDrainAndCheck(
            c, me, deferred_fence.resume_word, blk_vm, tramps);
    }
    /* Emit carry moves and edge writeback flushes; keep fallthrough contiguous. */
    int32_t term_next = (next_bid >= 0 && carries != NULL &&
                         carries[next_bid].active &&
                         carries[next_bid].split_entry)
        ? -1 : next_bid;
    const _PyJitMethodBlockEmit *eb = &me->blocks[bid.v];
    switch (_PyMethodCfg_TermKind(m, bid)) {
        case MJ_TERM_JUMP: {
            MJTarget s0_tgt = _PyMethodCfg_SuccTarget(m, bid, 0);
            int32_t s0 = mj_target_is_block(s0_tgt) ? mj_target_block(s0_tgt).v : -1;
            if (_PyMethodCfg_FastDrainAfter(m, bid)) {
                if (cur_dirty != 0) {
                    _PyMethodTarget_FlushPinnedLocals(c, me, cur_dirty);
                    cur_dirty = 0;
                }
                _PyMethodTarget_EmitFastDrainAndCheck(
                    c, me, mj_block_drain_word(m, bid), blk_vm, tramps);
            }
            if (s0 >= 0) {
                emit_carry_moves(c, m, ballocs, bid.v, s0, carries);
            }
            uint8_t s0_wb = (s0 >= 0) ? _PyMethodCfg_WbMask(m, jit_block_id(s0)) : 0u;
            uint8_t fl = (uint8_t)(cur_dirty & ~s0_wb);
            if (fl != 0) {
                _PyMethodTarget_FlushPinnedLocals(c, me, fl);
            }
            int is_carry = 0;
            int tgt_lbl = mj_target_label(
                c, cg_blocks, carries, exit_labels, nexits, bid.v, -1, s0_tgt,
                &is_carry);
            if (!(s0 >= 0 && s0 == next_bid && is_carry)) {
                _PyJitTarget_Jump(c, tgt_lbl);
            }
            break;
        }
        case MJ_TERM_BRANCH: {
            const MJTermBranch *br = _PyMethodCfg_TermBranch(m, bid);
            MJTarget t_tgt = _PyMethodCfg_SuccTarget(m, bid, 0);
            MJTarget f_tgt = _PyMethodCfg_SuccTarget(m, bid, 1);
            int32_t t_bid = mj_target_is_block(t_tgt) ? mj_target_block(t_tgt).v : -1;
            int32_t f_bid = mj_target_is_block(f_tgt) ? mj_target_block(f_tgt).v : -1;
            uint8_t t_wb = (t_bid >= 0) ? _PyMethodCfg_WbMask(m, jit_block_id(t_bid)) : 0u;
            uint8_t f_wb = (f_bid >= 0) ? _PyMethodCfg_WbMask(m, jit_block_id(f_bid)) : 0u;
            uint8_t fl_t = (uint8_t)(cur_dirty & ~t_wb);
            uint8_t fl_f = (uint8_t)(cur_dirty & ~f_wb);
            int t_is_carry = 0, f_is_carry = 0;
            int t_raw = mj_target_label(
                c, cg_blocks, carries, exit_labels, nexits, bid.v, -1, t_tgt,
                &t_is_carry);
            int f_raw = mj_target_label(
                c, cg_blocks, carries, exit_labels, nexits, bid.v, -1, f_tgt,
                &f_is_carry);
            int32_t t_pw = (t_bid >= 0) ? _PyMethodCfg_PyWord(m, jit_block_id(t_bid)) : -1;
            int32_t f_pw = (f_bid >= 0) ? _PyMethodCfg_PyWord(m, jit_block_id(f_bid)) : -1;
            int branch_edge_fence =
                (deferred_fence.kind == MJ_DEFERRED_FENCE_BRANCH_EDGE);
            if (mj_target_eq(t_tgt, f_tgt)) {
                c->fused_value = _PyJIT_NO_REF;
                c->fuse_want = _PyJIT_NO_REF;
                if (branch_edge_fence && t_pw >= 0) {
                    if (cur_dirty != 0) {
                        _PyMethodTarget_FlushPinnedLocals(c, me, cur_dirty);
                        cur_dirty = 0;
                        fl_t = 0;
                    }
                    _PyMethodTarget_EmitFastDrainAndCheck(
                        c, me, (uint32_t)t_pw, blk_vm, tramps);
                }
                if (fl_t != 0) {
                    _PyMethodTarget_FlushPinnedLocals(c, me, fl_t);
                }
                if (!(t_bid >= 0 && t_bid == next_bid && t_is_carry)) {
                    _PyJitTarget_Jump(c, t_raw);
                }
            }
            else if (branch_edge_fence && (t_pw >= 0 || f_pw >= 0)) {
                /* Emit per-edge observer fences AFTER _PyJitTarget_BranchCond
                 * consumes EFLAGS so predicate fusion stays valid and each
                 * edge switches at its exact target py_word. */
                int t_lbl;
                int t_drain_lbl = -1;
                if (t_pw >= 0) {
                    t_drain_lbl = _PyJitAsm_Label(&c->a);
                    t_lbl = t_drain_lbl;
                }
                else {
                    t_lbl = (fl_t != 0)
                        ? mj_get_flush_stub(c, &m->zone, wb, t_raw, fl_t)
                        : t_raw;
                }
                _PyJitTarget_BranchCond(c, br->cond, t_lbl, 1);
                if (f_pw >= 0) {
                    if (cur_dirty != 0) {
                        _PyMethodTarget_FlushPinnedLocals(c, me, cur_dirty);
                    }
                    _PyMethodTarget_EmitFastDrainAndCheck(
                        c, me, (uint32_t)f_pw, blk_vm, tramps);
                    if (f_bid >= 0) {
                        emit_carry_moves(c, m, ballocs, bid.v, f_bid, carries);
                    }
                }
                else {
                    if (f_bid >= 0) {
                        emit_carry_moves(c, m, ballocs, bid.v, f_bid, carries);
                    }
                    if (fl_f != 0) {
                        _PyMethodTarget_FlushPinnedLocals(c, me, fl_f);
                    }
                }
                _PyJitTarget_Jump(c, f_raw);
                if (t_drain_lbl >= 0) {
                    _PyJitAsm_Bind(&c->a, t_drain_lbl);
                    if (cur_dirty != 0) {
                        _PyMethodTarget_FlushPinnedLocals(c, me, cur_dirty);
                    }
                    _PyMethodTarget_EmitFastDrainAndCheck(
                        c, me, (uint32_t)t_pw, blk_vm, tramps);
                    if (t_bid >= 0) {
                        emit_carry_moves(c, m, ballocs, bid.v, t_bid, carries);
                    }
                    _PyJitTarget_Jump(c, t_raw);
                }
            }
            else if (f_bid >= 0 && f_bid == next_bid && f_is_carry) {
                int t_lbl = (fl_t != 0)
                    ? mj_get_flush_stub(c, &m->zone, wb, t_raw, fl_t)
                    : t_raw;
                _PyJitTarget_BranchCond(c, br->cond, t_lbl, 1);
                emit_carry_moves(c, m, ballocs, bid.v, f_bid, carries);
                if (fl_f != 0) {
                    _PyMethodTarget_FlushPinnedLocals(c, me, fl_f);
                }
            }
            else if (t_bid >= 0 && t_bid == next_bid && t_is_carry) {
                int f_lbl = (fl_f != 0)
                    ? mj_get_flush_stub(c, &m->zone, wb, f_raw, fl_f)
                    : f_raw;
                _PyJitTarget_BranchCond(c, br->cond, f_lbl, 0);
                emit_carry_moves(c, m, ballocs, bid.v, t_bid, carries);
                if (fl_t != 0) {
                    _PyMethodTarget_FlushPinnedLocals(c, me, fl_t);
                }
            }
            else {
                int t_lbl = (fl_t != 0)
                    ? mj_get_flush_stub(c, &m->zone, wb, t_raw, fl_t)
                    : t_raw;
                _PyJitTarget_BranchCond(c, br->cond, t_lbl, 1);
                if (f_bid >= 0) {
                    emit_carry_moves(c, m, ballocs, bid.v, f_bid, carries);
                }
                if (fl_f != 0) {
                    _PyMethodTarget_FlushPinnedLocals(c, me, fl_f);
                }
                _PyJitTarget_Jump(c, f_raw);
            }
            break;
        }
        case MJ_TERM_CASES: {
            uint8_t fl_call = mj_cases_wb_flush_mask(
                m, bid, cur_dirty, _PyMethodCfg_WbUncountedMask(m, bid));
            if (fl_call != 0) {
                _PyMethodTarget_FlushPinnedLocals(c, me, fl_call);
                cur_dirty &= ~fl_call;
            }
            emit_cases_terminator(c, m, me, bid, cg_blocks, ballocs, carries,
                                  exit_labels, nexits,
                                  tramps, next_bid, cur_dirty);
            break;
        }
        case MJ_TERM_JUMP_WARM:
            _PyMethodTarget_EmitTerminator(c, me, eb, tramps, term_next,
                                           inline_hot_dispatch, site_emits, cur_dirty);
            break;
        default:
            if (cur_dirty != 0) {
                _PyMethodTarget_FlushPinnedLocals(c, me, cur_dirty);
                cur_dirty = 0;
            }
            _PyMethodTarget_EmitTerminator(c, me, eb, tramps, term_next,
                                           inline_hot_dispatch, site_emits, 0);
            break;
    }
}

static void
mj_finish_close_fence(_PyJitCodegen *c, MJMethod *m,
                      const _PyJitMethodEmit *me, JitBlockId bid,
                      const MJSnapPlan *snap_plan, const _PyJitIR *ir,
                      const BlockAlloc *ba, const MJCarry *carries,
                      const uint64_t *tpl_live_in,
                      const uint64_t *tpl_live_out, MJTrampolines *tramps,
                      MJWbEmit *wb, uint32_t k, int prev_ncolds,
                      int32_t close_ip, uint8_t close_has_resume,
                      uint32_t close_resume_w, uint8_t *cur_dirty,
                      MJDeferredCloseState *dc)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    int close_may_dealloc = (sp.ins[k].op == _PyJIT_OP_own_Close)
        ? _PyJitClose_MayInvokeDealloc(&sp.ins[k]) : 1;
    if (sp.ins[k].op == _PyJIT_OP_own_Close &&
        close_may_dealloc && !close_has_resume &&
        close_ip >= 0 && !_PyMethodCfg_IsCold(m, bid) &&
        !_PyMethodCfg_FastDrainAfter(m, bid) &&
        k + 1 == sp.n &&
        _PyMethodCfg_TermKind(m, bid) == MJ_TERM_JUMP)
    {
        JitBlockId s0 = _PyMethodCfg_Succ(m, bid, 0);
        if (jit_block_is_valid(s0)) {
            int32_t spw = _PyMethodCfg_PyWord(m, s0);
            if (spw >= 0) {
                close_has_resume = 1;
                close_resume_w = (uint32_t)spw;
            }
        }
    }
    uint8_t close_fl = close_may_dealloc ? *cur_dirty : 0;
    uint8_t close_typed = (sp.ins[k].op == _PyJIT_OP_own_Close)
        ? _PyJitClose_TypeHint(sp.ins[k].imm) : 0;
    int close_can_switch = (sp.ins[k].op == _PyJIT_OP_own_Close &&
                            close_may_dealloc &&
                            close_has_resume &&
                            close_resume_w < m->nwords &&
                            mj_fence_can_switch_at(
                                m, bid, snap_plan, ir, ba, carries,
                                tpl_live_in, tpl_live_out,
                                k, close_resume_w));
    uint8_t blk_vm = mj_block_viter_mask_u8(m, bid);
    for (int ci = prev_ncolds; ci < c->ncolds; ci++) {
        if (c->colds[ci].kind != _PyJIT_COLD_CLOSE) {
            continue;
        }
        c->colds[ci].ip_word = close_ip;
        if (close_can_switch) {
            c->colds[ci].has_switch_word = 1;
            c->colds[ci].switch_word = close_resume_w;
            c->colds[ci].switch_viter_mask = blk_vm;
        }
        if (close_typed != 0 && c->colds[ci].typed_hint == 0) {
            c->colds[ci].typed_hint = close_typed;
        }
        if (!close_may_dealloc) {
            _PyJitColdClose_MarkSafeDealloc(&c->colds[ci]);
        }
        mj_record_cold_wb_flush(c, &m->zone, wb, ci, close_fl);
    }
    if (sp.ins[k].op == _PyJIT_OP_own_Close) {
        if (close_may_dealloc && !close_can_switch) {
            dc->active = 1;
            dc->has_resume = close_has_resume;
            dc->side_effect_after = 0;
            dc->close_k = k;
            dc->resume_word = close_resume_w;
        }
        else if (dc->active && close_has_resume &&
                 close_resume_w < m->nwords &&
                 mj_fence_can_switch_at(
                     m, bid, snap_plan, ir, ba, carries,
                     tpl_live_in, tpl_live_out,
                     k, close_resume_w))
        {
            if (*cur_dirty != 0) {
                _PyMethodTarget_FlushPinnedLocals(c, me, *cur_dirty);
                *cur_dirty = 0;
            }
            _PyMethodTarget_EmitFastDrainAndCheck(
                c, me, close_resume_w, blk_vm, tramps);
            dc->active = 0;
        }
    }
}

/* Plan the end-of-block observer fence for a deferred own.Close using an
 * exhaustive switch over MJTermKind so no terminator can silently discard
 * pending observer activation. */
static MJDeferredFencePlan
mj_block_deferred_close_end(const MJMethod *m, JitBlockId bid,
                            const MJSnapPlan *snap_plan, const _PyJitIR *ir,
                            const BlockAlloc *ba, const MJCarry *carries,
                            const uint64_t *tpl_live_in,
                            const uint64_t *tpl_live_out,
                            const MJDeferredCloseState *dc)
{
    MJDeferredFencePlan none = { MJ_DEFERRED_FENCE_NONE, UINT32_MAX };
    if (!dc->active || _PyMethodCfg_IsCold(m, bid)) {
        return none;
    }
    uint32_t nins = _PyJitIR_NIns(ir);
    int has_clean_pre_word = (dc->has_resume && !dc->side_effect_after &&
                              dc->resume_word < m->nwords);

    switch (_PyMethodCfg_TermKind(m, bid)) {
        case MJ_TERM_NONE:
            return none;

        case MJ_TERM_JUMP: {
            if (_PyMethodCfg_FastDrainAfter(m, bid)) {
                return none;
            }
            JitBlockId s0 = _PyMethodCfg_Succ(m, bid, 0);
            int32_t spw = jit_block_is_valid(s0) ? _PyMethodCfg_PyWord(m, s0) : -1;
            uint32_t rw = has_clean_pre_word
                ? dc->resume_word
                : ((spw >= 0) ? (uint32_t)spw : UINT32_MAX);
            if (rw < m->nwords &&
                mj_fence_can_switch_before(m, bid, snap_plan, ir, ba, carries,
                                           tpl_live_in, tpl_live_out,
                                           nins, rw))
            {
                return (MJDeferredFencePlan){ MJ_DEFERRED_FENCE_PRE_TERM, rw };
            }
            return none;
        }

        case MJ_TERM_BRANCH: {
            JitBlockId s0 = _PyMethodCfg_Succ(m, bid, 0);
            JitBlockId s1 = _PyMethodCfg_Succ(m, bid, 1);
            int32_t t_pw = jit_block_is_valid(s0) ? _PyMethodCfg_PyWord(m, s0) : -1;
            int32_t f_pw = jit_block_is_valid(s1) ? _PyMethodCfg_PyWord(m, s1) : -1;
            /* When an EBB fused a deferred own.Close with a following pure
             * branch word (`resume_word` precedes both branch targets), flush
             * BEFORE BranchCond at `resume_word` so the observing interpreter
             * executes the branch word and reports both LINE and BRANCH_* events. */
            if (has_clean_pre_word &&
                (int32_t)dc->resume_word != t_pw &&
                (int32_t)dc->resume_word != f_pw &&
                mj_fence_can_switch_before(m, bid, snap_plan, ir, ba, carries,
                                           tpl_live_in, tpl_live_out,
                                           nins, dc->resume_word))
            {
                return (MJDeferredFencePlan){
                    MJ_DEFERRED_FENCE_PRE_TERM, dc->resume_word
                };
            }
            uint32_t probe_rw = (t_pw >= 0) ? (uint32_t)t_pw
                : ((f_pw >= 0) ? (uint32_t)f_pw : UINT32_MAX);
            if (probe_rw < m->nwords &&
                mj_fence_can_switch_at(m, bid, snap_plan, ir, ba, carries,
                                       tpl_live_in, tpl_live_out,
                                       nins, probe_rw))
            {
                return (MJDeferredFencePlan){
                    MJ_DEFERRED_FENCE_BRANCH_EDGE, UINT32_MAX
                };
            }
            return none;
        }

        case MJ_TERM_JUMP_WARM: {
            const MJTermJumpWarm *jw = _PyMethodCfg_TermJumpWarm(m, bid);
            uint32_t rw = has_clean_pre_word
                ? dc->resume_word
                : ((jw->word < m->nwords) ? jw->word : jw->target);
            if (rw < m->nwords &&
                mj_fence_can_switch_before(m, bid, snap_plan, ir, ba, carries,
                                           tpl_live_in, tpl_live_out,
                                           nins, rw))
            {
                return (MJDeferredFencePlan){ MJ_DEFERRED_FENCE_PRE_TERM, rw };
            }
            return none;
        }

        case MJ_TERM_CASES:
        case MJ_TERM_TAKE_ARGS:
        case MJ_TERM_SPEND_ARGS:
        case MJ_TERM_ALLOC_INIT:
        case MJ_TERM_EXIT_DISPATCH: {
            if (has_clean_pre_word &&
                mj_fence_can_switch_before(m, bid, snap_plan, ir, ba, carries,
                                           tpl_live_in, tpl_live_out,
                                           nins, dc->resume_word))
            {
                return (MJDeferredFencePlan){
                    MJ_DEFERRED_FENCE_PRE_TERM, dc->resume_word
                };
            }
            return none;
        }

        case MJ_TERM_EXIT_INTERPRET:
        case MJ_TERM_EXIT_MISS: {
            const MJTermExit *ex = _PyMethodCfg_TermExit(m, bid);
            if (has_clean_pre_word &&
                dc->resume_word != ex->word &&
                mj_fence_can_switch_before(m, bid, snap_plan, ir, ba, carries,
                                           tpl_live_in, tpl_live_out,
                                           nins, dc->resume_word))
            {
                return (MJDeferredFencePlan){
                    MJ_DEFERRED_FENCE_PRE_TERM, dc->resume_word
                };
            }
            return none;
        }

        case MJ_TERM_MATERIALIZE:
        case MJ_TERM_GEN_SUSPEND:
        case MJ_TERM_GEN_RETURN:
        case MJ_TERM_EXIT_RAISE:
        case MJ_TERM_EXIT_REDIRECT:
            return none;
    }
    return none;
}

static void
emit_block(_PyJitCodegen *c, MJMethod *m, const _PyJitMethodEmit *me,
           JitBlockId bid, const MJCodegenBlock *cg_blocks,
           const BlockAlloc *ballocs, const MJCarry *carries,
           int *exit_labels, uint32_t nexits,
           const uint64_t *tpl_live_in, const uint64_t *tpl_live_out,
           MJTrampolines *tramps, int32_t next_bid, int inline_hot_dispatch,
           uint32_t *body_gate_off, MJSiteEmit *site_emits,
           ExitAliases *exit_aliases, MJWbEmit *wb,
           const MJSnapPlan *snap_plan, MJSnapStubList *snap_stubs,
           MJAnnotBuilder *ab)
{
    const _PyJitMethodBlockEmit *eb = &me->blocks[bid.v];
    const MJCodegenBlock *cgb = &cg_blocks[bid.v];
    const BlockAlloc *ba = &ballocs[bid.v];
    const MJCarry *self_cy = (carries != NULL) ? &carries[bid.v] : NULL;
    int entry_lbl = (self_cy != NULL && self_cy->active && self_cy->split_entry)
        ? self_cy->carry_label : cgb->label;
    _PyJitAsm_Bind(&c->a, entry_lbl);
    if (cgb->loop_entry_slot != NULL) {
        _PyMethodTarget_EmitLoopEntryCount(c, cgb->loop_entry_slot);
        _PyJitAsm_Bind(&c->a, cgb->loop_body_label);
    }
    int32_t py_word = _PyMethodCfg_PyWord(m, bid);
    uint8_t wb_mask = _PyMethodCfg_WbMask(m, bid);
    uint8_t wb_unc_mask = _PyMethodCfg_WbUncountedMask(m, bid);
    int is_cold = _PyMethodCfg_IsCold(m, bid);
    if (_PyMethodCfg_HasBodyGate(m, bid) && py_word >= 0) {
        body_gate_off[py_word] = c->a.len;
        wb->divert_wb_flush[py_word] = wb_mask;
        wb->divert_gate_bid[py_word] = bid.v;
        _PyMethodTarget_EmitBodyGate(c);
    }
    if (eb->fast_t2_bid >= 0 && m->plan.has_fast_tuple2) {
        _PyMethodTarget_EmitFastTuple2Branch(c, me, eb);
    }
    if (eb->has_fast_ret != 0 && m->plan.has_fast_entry) {
        _PyMethodTarget_EmitFastReturn(c, me, eb, tramps);
        if (eb->has_fast_ret == 2) {
            return;
        }
    }

    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    bind_block_emit(c, ir, ba);

    /* Track pinned locals dirty relative to Frame.slots[] across ins[0..nins). */
    uint8_t cur_dirty = wb_mask;
    uint8_t exit_dirty[MJ_MAX_BLOCK_GUARDS];
    MJSnapCaptured *exit_snaps = _PyMethodSnap_AllocCaptured(
        c, &m->zone, m, bid, snap_plan);
    if (c->a.failed) {
        return;
    }
    int first_exit = c->nexits;
    MJDeferredCloseState dc = {0};
    if (sp.n > 0) {
        int need_facts = 0;
        for (uint32_t k = 0; k < sp.n; k++) {
            uint16_t op = sp.ins[k].op;
            if (op == _PyJIT_OP_own_Dup || op == _PyJIT_OP_own_Close ||
                op == _PyJIT_OP_val_AsDouble ||
                op == _PyJIT_OP_val_FloatOperands ||
                op == _PyJIT_OP_val_BothInlineFloat) {
                need_facts = 1;
                break;
            }
        }
        if (need_facts && (c->facts = mj_facts_acquire(m, ir)) != NULL) {
            c->has_facts = 1;
            MJBlockSlotMasks sm = _PyMethodCfg_SlotMasks(m, bid);
            if ((sm.uncounted | sm.ints | sm.floats) != 0)
            {
                for (uint32_t fk = 0; fk < sp.n; fk++) {
                    int fsl = -1;
                    if (mj_is_cur_frame_slot_load(ir, &sp.ins[fk], &fsl) &&
                        fsl >= 0 && fsl < 64)
                    {
                        if (sm.ints & (1ULL << fsl)) {
                            _PyJitFacts_SeedFact(c->facts, (_PyJitRef)fk,
                                                 _PyJIT_FACT_INLINE_INT);
                        }
                        else if (sm.floats & (1ULL << fsl)) {
                            _PyJitFacts_SeedFact(c->facts, (_PyJitRef)fk,
                                                 _PyJIT_FACT_INLINE_FLOAT);
                        }
                        else if (sm.uncounted & (1ULL << fsl)) {
                            _PyJitFacts_SeedFact(c->facts, (_PyJitRef)fk,
                                                 _PyJIT_FACT_IMMORTAL);
                        }
                    }
                }
            }
        }
        memcpy(c->cur, c->loc, (size_t)sp.n * sizeof(_PyJitLoc));
        uint32_t fused_last_use = 0;
        for (uint32_t k = 0; k < sp.n && !c->a.failed; k++) {
            c->at = k;
            JitLocId ins_loc = _PyJitIR_InsLoc(ir, k);
            uint32_t sp_off0 = (ab != NULL) ? mj_annot_stream_off(ab, c->a.len) : 0;
            _PyJitAlloc_Enter(c, k);
            if (ab != NULL) {
                mj_annot_push_span(ab, (uint32_t)bid.v, sp_off0,
                                   mj_annot_stream_off(ab, c->a.len),
                                   ins_loc, UINT16_MAX, -1,
                                   (uint8_t)JIT_SPAN_SPILL);
            }
            if (ba->skip != NULL && ba->skip[k]) {
                assert(!mj_store_decision_is_commit(
                    mj_store_decision(snap_plan, (uint32_t)bid.v, k)));
                continue;
            }
            /* Flush a pending deferred-close observer fence right before the
             * first observable side effect or Frame.instr_ptr publish when
             * virtual/deferred state has become clean, preserving the prior
             * line's frame->instr_ptr for LINE event detection. */
            if (dc.active && dc.has_resume && !dc.side_effect_after &&
                k > dc.close_k && dc.resume_word < m->nwords &&
                c->fused_value == _PyJIT_NO_REF &&
                mj_ins_has_observable_side_effect(&sp.ins[k]) &&
                mj_fence_can_switch_before(m, bid, snap_plan, ir, ba, carries,
                                           tpl_live_in, tpl_live_out,
                                           k, dc.resume_word))
            {
                if (cur_dirty != 0) {
                    _PyMethodTarget_FlushPinnedLocals(c, me, cur_dirty);
                    cur_dirty = 0;
                }
                _PyMethodTarget_EmitFastDrainAndCheck(
                    c, me, dc.resume_word, mj_block_viter_mask_u8(m, bid), tramps);
                dc.active = 0;
            }
            /* Sync dirty pinned locals read or observed by ins[k] before lowering. */
            if (cur_dirty != 0) {
                uint8_t fl = mj_op_wb_flush_mask(ir, &sp.ins[k], cur_dirty,
                                                 wb_unc_mask);
                if (fl != 0) {
                    uint32_t fl_off0 = (ab != NULL) ? mj_annot_stream_off(ab, c->a.len) : 0;
                    _PyMethodTarget_FlushPinnedLocals(c, me, fl);
                    if (ab != NULL) {
                        mj_annot_push_span(ab, (uint32_t)bid.v, fl_off0,
                                           mj_annot_stream_off(ab, c->a.len),
                                           ins_loc, UINT16_MAX, -1,
                                           (uint8_t)JIT_SPAN_FRAME_SYNC);
                    }
                    cur_dirty &= ~fl;
                }
            }
            uint32_t next_fused_last = 0;
            int can_fuse_k = mj_plan_predicate_fuse(
                c, m, bid, ir, ba, carries, k, 0, dc.active,
                &next_fused_last);
            c->fuse_want = can_fuse_k ? (_PyJitRef)k : _PyJIT_NO_REF;
            int keep_fused_guard =
                (c->fused_value != _PyJIT_NO_REF && k < fused_last_use);
            uint8_t close_has_resume = 0;
            uint32_t close_resume_w = 0;
            int32_t close_ip = (sp.ins[k].op == _PyJIT_OP_own_Close)
                ? mj_close_ip_word(m, ir, k, &close_has_resume, &close_resume_w) : -1;
            int prev_ncolds = c->ncolds;
            int prev_nexits = c->nexits;
            uint32_t ins_off0 = (ab != NULL) ? mj_annot_stream_off(ab, c->a.len) : 0;
            int lowered_drain_fence = 0;
            if (sp.ins[k].op == _PyJIT_OP_frame_DrainFinalizers) {
                uint32_t drain_rw = mj_drain_loc_resume_word(m, bid, ir, k);
                if (drain_rw < m->nwords &&
                    (is_cold ||
                     mj_fence_can_switch_at(m, bid, snap_plan, ir, ba, carries,
                                            tpl_live_in, tpl_live_out,
                                            k, drain_rw)))
                {
                    _PyMethodTarget_EmitFastDrainAndCheck(
                        c, me, drain_rw, mj_block_viter_mask_u8(m, bid), tramps);
                    lowered_drain_fence = 1;
                    dc.active = 0;
                }
            }
            if (!lowered_drain_fence &&
                !_PyMethodTarget_LowerOp(c, me, eb, (_PyJitRef)k, tramps,
                                         close_ip, &cur_dirty,
                                         keep_fused_guard))
            {
                _PyJitCodegen_Lower(c, (_PyJitRef)k);
                mj_after_lower_pinned(c, m, me, tramps, is_cold, ir, k);
            }
            if (can_fuse_k && c->fused_value == (_PyJitRef)k) {
                fused_last_use = next_fused_last;
            }
            else if (c->fused_value == _PyJIT_NO_REF) {
                fused_last_use = 0;
            }
            if (ab != NULL) {
                uint8_t srole = (uint8_t)JIT_SPAN_BODY;
                int16_t sslot = -1;
                mj_annot_classify_ins(ir, k, &srole, &sslot, &ab->cur_annot_flags);
                mj_annot_push_span(ab, (uint32_t)bid.v, ins_off0,
                                   mj_annot_stream_off(ab, c->a.len),
                                   ins_loc, sp.ins[k].op, sslot, srole);
            }
            /* Tag cold closes with post-flush dirty mask and unified observer fence. */
            mj_finish_close_fence(c, m, me, bid, snap_plan, ir, ba, carries,
                                  tpl_live_in, tpl_live_out, tramps, wb, k,
                                  prev_ncolds, close_ip, close_has_resume,
                                  close_resume_w, &cur_dirty, &dc);
            if (dc.active && k > dc.close_k &&
                mj_ins_has_observable_side_effect(&sp.ins[k]))
            {
                dc.side_effect_after = 1;
            }
            for (int ei = prev_nexits; ei < c->nexits; ei++) {
                int rel = ei - first_exit;
                if (rel >= 0 && rel < MJ_MAX_BLOCK_GUARDS) {
                    exit_dirty[rel] = cur_dirty;
                }
            }
            if (exit_snaps != NULL && prev_nexits < c->nexits) {
                _PyMethodSnap_CaptureExits(c, m, bid, k, first_exit, prev_nexits,
                                           c->nexits, snap_plan->nfixed,
                                           exit_snaps);
            }
        }
        if (c->has_facts) {
            mj_facts_release(m, c->facts);
            c->facts = NULL;
            c->has_facts = 0;
        }
    }
    if (c->a.failed) {
        return;
    }

    /* Record label aliases for any guard/checked-op exits emitted in this block */
    mj_emit_block_record_exits(c, m, bid, cg_blocks, exit_labels, nexits,
                               first_exit, cur_dirty,
                               exit_dirty, exit_snaps, exit_aliases, wb,
                               snap_stubs);
    if (c->a.failed) {
        return;
    }
    MJDeferredFencePlan deferred_fence = mj_block_deferred_close_end(
        m, bid, snap_plan, ir, ba, carries, tpl_live_in, tpl_live_out, &dc);
    emit_block_terminator(c, m, me, bid, cg_blocks, ballocs, carries,
                          exit_labels, nexits, tramps,
                          next_bid, inline_hot_dispatch, site_emits, wb,
                          cur_dirty, deferred_fence);
}

static void
mj_fill_unit_tables(const MJMethod *m, uint32_t hot_len,
                    uint8_t *hot_base, uint8_t *cold_base,
                    const uint32_t *entry_off, const MJSiteEmit *site_emits,
                    const void **table)
{
    _PyJitUnit *unit = m->unit;

    for (uint32_t w = 0; w < m->nwords; w++) {
        table[w] = (const void *)_PyEval_JitBadEntry;
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head) {
            continue;
        }
        unit->arms[w] = m->winfo[w].lowered ? m->winfo[w].handler : 0;
        if (entry_off[w] != UINT32_MAX) {
            table[w] = (const void *)_PyJitAsm_ResolveOffset(
                entry_off[w], hot_len, hot_base, cold_base);
        }
        else {
            table[w] = (const void *)_PyEval_JitInterpret;
        }
    }

    if (m->plan.nsites > 0 && unit->sites != NULL) {
        PyInterpreterState *interp = _PyInterpreterState_GET();
        uint32_t out_sites = 0;
        for (uint32_t k = 0; k < m->plan.nsites; k++) {
            const MJSiteEmit *se = &site_emits[k];
            if (!se->emitted) {
                /* Dead/folded OSR backedge: omit from live unit->sites[] so
                 * trace/OSR patching can never touch offset 0 of hot_base. */
                if (unit->sites[k].slot != NULL) {
                    _PyTrace_SlotFree(interp, unit->sites[k].slot);
                    unit->sites[k].slot = NULL;
                }
                continue;
            }
            assert(se->jump_off != UINT32_MAX);
            assert(se->gate_off != UINT32_MAX && se->gate_off > 0);
            assert(se->tramp_off != UINT32_MAX);
            assert(se->bypass_off != UINT32_MAX && se->bypass_off > se->gate_off);
            _PyTraceSite site = unit->sites[k];
            site.jump = _PyJitAsm_ResolveOffset(
                se->jump_off, hot_len, hot_base, cold_base);
            site.gate = _PyJitAsm_ResolveOffset(
                se->gate_off, hot_len, hot_base, cold_base);
            site.trampoline = _PyJitAsm_ResolveOffset(
                se->tramp_off, hot_len, hot_base, cold_base);
            site.bypass = _PyJitAsm_ResolveOffset(
                se->bypass_off, hot_len, hot_base, cold_base);
            assert(site.gate != (void *)hot_base);
            assert((se->gate_off < hot_len)
                       ? ((uint8_t *)site.gate > hot_base)
                       : ((uint8_t *)site.gate > cold_base));
            assert(site.bypass != site.gate);
            unit->sites[out_sites++] = site;
        }
        unit->nsites = out_sites;
        if (out_sites == 0) {
            PyMem_RawFree(unit->sites);
            unit->sites = NULL;
        }
    }
}

/* Exact tpl_slots read mask for one materialized inlined frame, matching
 * materialize_one_frame() (jit.c) and _PyMethodJit_MaterializeCoro()
 * (genobject.c): vframe[0] (func), vframe[1] only when MJ_MAT_F_BOUND_OWNED,
 * and vframe[2 + s] only for non-constant slots s outside [const_first, cend).
 * Excludes unwritten constant slots so backward tpl liveness never smears
 * phantom live bits across loop backedges and suppresses observer fences. */
static uint64_t
mj_materialize_one_tpl_read_mask(const _PyCodeExec *callee_exec,
                                 uint16_t base, uint16_t count, uint8_t flags)
{
    uint64_t mask = 0;
    if (callee_exec == NULL || callee_exec->code == NULL) {
        for (uint16_t i = 0; i < count; i++) {
            uint32_t sl = (uint32_t)base + i;
            if (sl < 64u) {
                mask |= (1ULL << sl);
            }
        }
        return mask;
    }
    if (count > 0 && base < 64u) {
        mask |= (1ULL << base);
    }
    if ((flags & MJ_MAT_F_BOUND_OWNED) != 0 && count > 1 &&
        (uint32_t)base + 1u < 64u)
    {
        mask |= (1ULL << (base + 1u));
    }
    int nslots = _PyFrame_NumSlotsForCodeObject(callee_exec->code);
    int cfirst = (int)callee_exec->const_first;
    int cend = cfirst + (int)callee_exec->nconst;
    for (int s = 0; s < nslots && 2 + s < (int)count; s++) {
        if (s >= cfirst && s < cend) {
            continue;
        }
        uint32_t sl = (uint32_t)base + 2u + (uint32_t)s;
        if (sl < 64u) {
            mask |= (1ULL << sl);
        }
    }
    return mask;
}

static uint64_t
mj_materialize_tpl_read_mask(const MJMethod *m, JitBlockId bid)
{
    if (_PyMethodCfg_TermKind(m, bid) != MJ_TERM_MATERIALIZE) {
        return 0;
    }
    const MJMatDesc *md = _PyMethodCfg_TermMaterialize(m, bid)->desc;
    if (md == NULL) {
        return 0;
    }
    if ((md->flags & MJ_MAT_F_CHAIN) != 0) {
        const MJMatChain *ch = (const MJMatChain *)(const void *)md->callee_exec;
        if (ch == NULL) {
            return mj_materialize_one_tpl_read_mask(NULL, md->tpl_base,
                                                    md->tpl_count, md->flags);
        }
        uint64_t mask = 0;
        if (ch->outer_exec != NULL) {
            uint16_t off = ch->inner_vframe_off;
            uint16_t outer_n = (off < md->tpl_count) ? off : md->tpl_count;
            uint16_t inner_n = (off < md->tpl_count) ? (uint16_t)(md->tpl_count - off) : 0;
            mask = mj_materialize_one_tpl_read_mask(
                       ch->outer_exec, md->tpl_base, outer_n, ch->outer_flags) |
                   mj_materialize_one_tpl_read_mask(
                       ch->inner_exec, (uint16_t)(md->tpl_base + off),
                       inner_n, ch->inner_flags);
        }
        else {
            mask = mj_materialize_one_tpl_read_mask(
                ch->inner_exec, md->tpl_base, md->tpl_count, ch->inner_flags);
        }
        int extra_sl[MJ_MAT_MAX_POST_CLOSES + 1];
        int nextra = mj_mat_desc_extra_tpl_slots(
            md, extra_sl, MJ_MAT_MAX_POST_CLOSES + 1);
        for (int ei = 0; ei < nextra; ei++) {
            if (extra_sl[ei] >= 0 && extra_sl[ei] < 64) {
                mask |= (1ULL << extra_sl[ei]);
            }
        }
        return mask;
    }
    return mj_materialize_one_tpl_read_mask(
        md->callee_exec, md->tpl_base, md->tpl_count, md->flags);
}

static inline uint64_t
mj_cg_block_tpl_live_out(const MJMethod *m, JitBlockId bid,
                         const uint64_t *tpl_live_in, uint8_t *back_target)
{
    uint64_t live = 0;
    int nsucc = mj_term_nsucc(m, bid);
    for (int si = 0; si < nsucc; si++) {
        int32_t s = _PyMethodCfg_Succ(m, bid, si).v;
        if (s < 0) {
            continue;
        }
        if (back_target != NULL && s <= bid.v) {
            back_target[s] = 1;
        }
        uint64_t edge_live = tpl_live_in[s];
        uint64_t edge_defs = mj_term_edge_tpl_defs(m, bid, si);
        live |= (edge_live & ~edge_defs);
    }
    MJTermKind term = _PyMethodCfg_TermKind(m, bid);
    if (term == MJ_TERM_MATERIALIZE) {
        live |= mj_materialize_tpl_read_mask(m, bid);
    }
    else if ((mj_term_spec(term)->effects & MJ_TE_READS_TPL) != 0) {
        MJTermEffects te;
        mj_term_effects(m, bid, &te);
        live |= te.tpl_reads;
    }
    return live;
}

static inline uint64_t
mj_cg_block_fast_ret_use(const MJMethod *m, JitBlockId bid)
{
    MJFastRetInfo fr = _PyMethodCfg_FastRet(m, bid);
    uint64_t u = 0;
    if (fr.kind >= 1 && fr.slot0 >= 0 && fr.slot0 < 64) {
        u |= (1ULL << fr.slot0);
    }
    if (fr.kind == 2 && fr.slot1 >= 0 && fr.slot1 < 64) {
        u |= (1ULL << fr.slot1);
    }
    return u;
}

static uint64_t
mj_cg_scan_tpl_with_guards(const MJMethod *m, JitBlockId bid, uint64_t live,
                           const uint64_t *tpl_live_in)
{
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, bid));
    for (int32_t k = (int32_t)sp.n - 1; k >= 0; k--) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->snap != _PyJIT_NO_SNAP) {
            int32_t gt = _PyMethodCfg_GuardTarget(m, bid, ins->snap).v;
            if (gt >= 0) {
                live |= tpl_live_in[gt];
            }
        }
        uint16_t op = ins->op;
        if (op == _PyJIT_OP_tpl_Store && ins->imm >= 0 && ins->imm < 64) {
            live &= ~(1ULL << ins->imm);
        }
        else if (op == _PyJIT_OP_tpl_Load && ins->imm >= 0 && ins->imm < 64) {
            live |= (1ULL << ins->imm);
        }
    }
    return live;
}

typedef struct {
    const MJMethod *m;
    const uint32_t *active;
    uint32_t nactive;
    const uint64_t *blk_use;
    const uint64_t *blk_kill;
    const uint8_t *blk_guard;
    uint64_t *tpl_live_in;
    uint64_t *tpl_live_out;
} MJTplLiveSolveCtx;

static JitDataflowStep
mj_tpl_liveness_sweep(void *ctx_p, uint32_t iter)
{
    (void)iter;
    MJTplLiveSolveCtx *c = (MJTplLiveSolveCtx *)ctx_p;
    int changed = 0;
    for (uint32_t ai = 0; ai < c->nactive; ai++) {
        uint32_t bi = c->active[ai];
        JitBlockId bid = jit_block_id((int32_t)bi);
        uint64_t live_out = mj_cg_block_tpl_live_out(
            c->m, bid, c->tpl_live_in, NULL);
        c->tpl_live_out[bi] = live_out;
        uint64_t live_in;
        if (c->blk_guard[bi]) {
            int any_gt_live = 0;
            uint16_t ng = _PyMethodCfg_NumGuards(c->m, bid);
            for (uint16_t g = 0; g < ng; g++) {
                int32_t gt = _PyMethodCfg_GuardTarget(c->m, bid, g).v;
                if (gt >= 0 && c->tpl_live_in[gt] != 0) {
                    any_gt_live = 1;
                    break;
                }
            }
            live_in = any_gt_live
                ? (mj_cg_scan_tpl_with_guards(c->m, bid, live_out, c->tpl_live_in) |
                   mj_cg_block_fast_ret_use(c->m, bid))
                : (c->blk_use[bi] | (live_out & ~c->blk_kill[bi]));
        }
        else {
            live_in = c->blk_use[bi] | (live_out & ~c->blk_kill[bi]);
        }
        if (live_in != c->tpl_live_in[bi]) {
            c->tpl_live_in[bi] = live_in;
            changed = 1;
        }
    }
    return changed ? JIT_DF_CHANGED : JIT_DF_CONVERGED;
}

/* Exact backward template-slot liveness with precise MJ_TERM_MATERIALIZE
 * read masks (skipping unwritten callee constant slots). Returns
 * converged=false on OOM or fixpoint exhaustion (populating conservative
 * all-live masks when unconverged so callers fail closed). */
static JIT_MUST_USE JitConvergence mj_compute_tpl_liveness(
    MJMethod *m, const uint8_t *reachable,
    uint64_t *tpl_live_in, uint64_t *tpl_live_out)
{
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    memset(tpl_live_in, 0, (size_t)nb * sizeof(uint64_t));
    memset(tpl_live_out, 0, (size_t)nb * sizeof(uint64_t));
    if (m->plan.max_tpl_slots == 0 || nb == 0) {
        return jit_convergence(true);
    }

    uint64_t *blk_use = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint64_t));
    uint64_t *blk_kill = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint64_t));
    uint32_t *active = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    uint8_t *blk_guard = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint8_t *back_target = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    if (blk_use == NULL || blk_kill == NULL || active == NULL ||
        blk_guard == NULL || back_target == NULL)
    {
        m->failed = 1;
        return jit_convergence(false);
    }
    memset(back_target, 0, (size_t)nb);

    uint32_t nactive = 0;
    int need_fixpoint = 0;
    for (int32_t bi = (int32_t)nb - 1; bi >= 0; bi--) {
        if (!reachable[bi]) {
            continue;
        }
        JitBlockId bid = jit_block_id(bi);
        uint64_t use = 0, kill = 0;
        JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, bid));
        for (int32_t k = (int32_t)sp.n - 1; k >= 0; k--) {
            uint16_t op = sp.ins[k].op;
            if (op == _PyJIT_OP_tpl_Store &&
                sp.ins[k].imm >= 0 && sp.ins[k].imm < 64)
            {
                uint64_t bit = 1ULL << sp.ins[k].imm;
                use &= ~bit;
                kill |= bit;
            }
            else if (op == _PyJIT_OP_tpl_Load &&
                     sp.ins[k].imm >= 0 && sp.ins[k].imm < 64)
            {
                use |= (1ULL << sp.ins[k].imm);
            }
        }
        uint64_t fr_use = mj_cg_block_fast_ret_use(m, bid);
        use |= fr_use;
        blk_use[bi] = use;
        blk_kill[bi] = kill;

        uint64_t live_out = mj_cg_block_tpl_live_out(m, bid, tpl_live_in, back_target);
        tpl_live_out[bi] = live_out;

        uint8_t has_guard = 0;
        int any_gt_live = 0;
        uint16_t ng = _PyMethodCfg_NumGuards(m, bid);
        for (uint16_t g = 0; g < ng; g++) {
            JitBlockId gbid = _PyMethodCfg_GuardTarget(m, bid, g);
            int32_t gt = gbid.v;
            if (gt >= 0) {
                if (gt <= bi) {
                    back_target[gt] = 1;
                }
                if (!(_PyJitIR_NIns(_PyMethodCfg_BlockIR(m, gbid)) == 0 &&
                      _PyMethodCfg_FastRet(m, gbid).kind == 0 &&
                      (mj_term_spec(_PyMethodCfg_TermKind(m, gbid))->effects &
                       MJ_TE_PURE_EXIT) != 0))
                {
                    has_guard = 1;
                    if (tpl_live_in[gt] != 0) {
                        any_gt_live = 1;
                    }
                }
            }
        }
        blk_guard[bi] = has_guard;

        uint64_t live_in = any_gt_live
            ? (mj_cg_scan_tpl_with_guards(m, bid, live_out, tpl_live_in) | fr_use)
            : (use | (live_out & ~kill));
        tpl_live_in[bi] = live_in;
        if (live_in != 0 && back_target[bi]) {
            need_fixpoint = 1;
        }
        if (mj_term_nsucc(m, bid) > 0 || has_guard) {
            active[nactive++] = (uint32_t)bi;
        }
    }
    bool converged = true;
    if (need_fixpoint) {
        MJTplLiveSolveCtx sctx = {
            .m = m,
            .active = active,
            .nactive = nactive,
            .blk_use = blk_use,
            .blk_kill = blk_kill,
            .blk_guard = blk_guard,
            .tpl_live_in = tpl_live_in,
            .tpl_live_out = tpl_live_out,
        };
        uint32_t max_iters = (nactive + 2u > 64u) ? (nactive + 2u) : 64u;
        JitDataflowSpec spec = {
            .sweep = mj_tpl_liveness_sweep,
            .ctx = &sctx,
            .max_iters = max_iters - 1u,
        };
        converged = _PyJitDataflow_Solve(&spec, NULL).converged;
        if (!converged) {
            uint64_t all_tpl = (m->plan.max_tpl_slots >= 64u)
                ? ~UINT64_C(0)
                : ((UINT64_C(1) << m->plan.max_tpl_slots) - UINT64_C(1));
            for (uint32_t bi = 0; bi < nb; bi++) {
                if (reachable[bi]) {
                    tpl_live_in[bi] = all_tpl;
                    tpl_live_out[bi] = all_tpl;
                }
            }
        }
    }
    if (m->plan.epoch_tpl_slot_plus1 != 0) {
        uint16_t eslot = (uint16_t)(m->plan.epoch_tpl_slot_plus1 - 1u);
        if (eslot < 64u) {
            uint64_t ebit = 1ULL << eslot;
            for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
                if (reachable[bi]) {
                    tpl_live_in[bi] |= ebit;
                    tpl_live_out[bi] |= ebit;
                }
            }
        }
    }
    return jit_convergence(converged);
}

/* Strip dead TplStore-only jump blocks (e.g. after mj_fold_const_tpl_jumps) so
 * mj_thread_empty_jumps threads them completely out of the CFG. */
static int
mj_prune_dead_tpl_jump_blocks(MJMethod *m, const uint8_t *reachable,
                              const uint64_t *tpl_live_in)
{
    int pruned = 0;
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        if (!reachable[bi]) {
            continue;
        }
        JitBlockId bid = jit_block_id((int32_t)bi);
        _PyJitIR *ir = _PyMethodCfg_BlockIRMut(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        int32_t s0 = _PyMethodCfg_Succ(m, bid, 0).v;
        if (_PyMethodCfg_HasBodyGate(m, bid) ||
            _PyMethodCfg_NumGuards(m, bid) != 0 ||
            _PyMethodCfg_FastRet(m, bid).kind != 0 ||
            jit_block_is_valid(_PyMethodCfg_FastT2Bid(m, bid)) ||
            _PyMethodCfg_FastDrainAfter(m, bid) ||
            _PyMethodCfg_TermKind(m, bid) != MJ_TERM_JUMP ||
            s0 < 0 || sp.n == 0)
        {
            continue;
        }
        uint64_t succ_live = tpl_live_in[s0];
        int all_dead = 1;
        int has_store = 0;
        for (uint32_t k = 0; k < sp.n; k++) {
            const _PyJitIns *ins = &sp.ins[k];
            if (ins->op == _PyJIT_OP_core_Const) {
                continue;
            }
            if (ins->op == _PyJIT_OP_tpl_Store &&
                ins->imm >= 0 && ins->imm < 64 &&
                !(succ_live & (1ULL << ins->imm))) {
                has_store = 1;
                continue;
            }
            all_dead = 0;
            break;
        }
        if (all_dead && has_store) {
            _PyJitIR_Truncate(ir, 0);
            pruned = 1;
        }
    }
    return pruned;
}

/* Detect MJ_TERM_EXIT_DISPATCH sites entering a freshly pushed child frame at
 * word 0 (child->instr_ptr == child->ir_words, jit_departing == 0).  When
 * inline PushHead initialized both fields in this block, forward the words ref
 * directly into dispatch.pc to avoid a store-to-load reload of child->instr_ptr. */
static void
mj_analyze_dispatch_entry_zero(MJMethod *m, JitBlockId bid)
{
    if (_PyMethodCfg_TermKind(m, bid) != MJ_TERM_EXIT_DISPATCH) {
        return;
    }
    MJTermDispatch dp = *_PyMethodCfg_TermDispatch(m, bid);
    if (dp.leaf_call || dp.pc != _PyJIT_NO_REF || dp.frame == _PyJIT_NO_REF) {
        return;
    }
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (dp.frame >= sp.n) {
        return;
    }
    /* Case 1: Call.PolyExact / Call.PolyBoundExact freshly pushed child. */
    uint16_t def_op = sp.ins[dp.frame].op;
    if (def_op == _PyJIT_OP_call_PushPolyExact ||
        def_op == _PyJIT_OP_call_PushPolyBoundExact) {
        for (uint32_t k = dp.frame + 1; k < sp.n; k++) {
            const _PyJitIns *ins = &sp.ins[k];
            const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
            if (ins->op == _PyJIT_OP_frame_MarkDeparture ||
                (info->effects & (_PyJIT_EFFECT_runs_python |
                                  _PyJIT_EFFECT_switches_frame))) {
                return;
            }
        }
        dp.entry_zero = 1;
        _PyMethodCfg_UpdateDispatch(m, bid, &dp);
        return;
    }
    /* Case 2: Inline frame.PushHead stored identical words ref into both
     * child->instr_ptr and child->ir_words. */
    _PyJitRef ip_val = _PyJIT_NO_REF;
    _PyJitRef iw_val = _PyJIT_NO_REF;
    int64_t iw_off = (int64_t)offsetof(_PyInterpreterFrame, ir_words);
    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->op == _PyJIT_OP_frame_MarkDeparture) {
            return;
        }
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        if (info->lowering == _PyJIT_LOWER_CALL ||
            (info->effects & (_PyJIT_EFFECT_runs_python |
                              _PyJIT_EFFECT_switches_frame))) {
            ip_val = _PyJIT_NO_REF;
            iw_val = _PyJIT_NO_REF;
            continue;
        }
        if ((ins->op == _PyJIT_OP_frame_InitHdr || ins->op == _PyJIT_OP_frame_WriteHdr) &&
            ins->field == _PyJIT_FIELD_Frame_instr_ptr && ins->nargs == 2) {
            const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
            if (a[0] == dp.frame) {
                ip_val = a[1];
            }
        }
        else if (ins->op == _PyJIT_OP_mem_Store64 && ins->imm == iw_off && ins->nargs == 2) {
            const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
            if (a[0] == dp.frame) {
                iw_val = a[1];
            }
        }
    }
    if (ip_val != _PyJIT_NO_REF && ip_val == iw_val) {
        dp.pc = ip_val;
        dp.entry_zero = 1;
        _PyMethodCfg_UpdateDispatch(m, bid, &dp);
    }
}

/* Check whether tpl_slot sl is still needed in memory on any path through bid
 * other than the carried TplLoad at k_after (including guards before or after
 * k_after whose targets read sl from memory, and any other TplLoad of sl). */
static int
mj_tpl_live_after_ins(const MJMethod *m, JitBlockId bid, uint32_t k_after,
                      uint16_t sl, const uint64_t *tpl_live_in,
                      const uint64_t *tpl_live_out)
{
    if (sl >= 64) {
        return 1;
    }
    uint64_t bit = 1ULL << sl;
    uint64_t live = tpl_live_out[bid.v];
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, bid));
    for (int32_t k = (int32_t)sp.n - 1; k >= 0; k--) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->op == _PyJIT_OP_tpl_Store && ins->imm == sl) {
            live &= ~bit;
        }
        else if (k != (int32_t)k_after &&
                 ins->op == _PyJIT_OP_tpl_Load && ins->imm == sl)
        {
            live |= bit;
        }
        if (ins->snap != _PyJIT_NO_SNAP) {
            int32_t gt = _PyMethodCfg_GuardTarget(m, bid, ins->snap).v;
            if (gt >= 0) {
                live |= tpl_live_in[gt];
            }
        }
    }
    return (live & bit) != 0;
}

static uint8_t *
mj_ensure_skip(_PyJitZone *zone, BlockAlloc *ba, uint32_t nins)
{
    if (ba->skip == NULL && nins > 0) {
        ba->skip = _PyJitZone_Alloc(zone, (size_t)nins);
        if (ba->skip != NULL) {
            memset(ba->skip, 0, (size_t)nins);
        }
    }
    return ba->skip;
}

/* ---- Whole-method emission phases and driver ---- */

typedef struct {
    int32_t orig_bid;
    uint16_t ret_slot;
    uint8_t is_return;
    int label;
    BlockAlloc ba;
} MJLeafBlock;

typedef struct {
    MJMethod *m;
    _PyJitMethodEmit me;
    _PyJitCodegen c;
    char msg[128];

    /* Phase 1: CFG simplify, reachability, liveness, hot/cold ordering, entries */
    uint8_t *elided_jw_bid;
    uint32_t elided_jw_nb;
    uint8_t *reachable;
    uint64_t *tpl_live_in;
    uint64_t *tpl_live_out;
    uint32_t *order;
    int32_t *next_in_order;
    uint32_t nhot;
    uint32_t norder;
    uint32_t hot_dispatch_count;
    int32_t w0_entry_block;
    int w0_inline;
    MJWordEntryPlan *entry_plan;
    uint8_t *hot_entry;
    int32_t *block_hot_word;
    int has_hot_entries;

    /* Phase 2: cross-block carry plan & per-block alloc table */
    MJCarry *carries;
    BlockAlloc *ballocs;
    MJSnapPlan snap_plan;
    uint8_t pinned_owned_mask_reg;

    /* Phase 3: Pass 1 regalloc & frame sizing */
    ConstPool cpool;
    uint32_t max_out;
    uint32_t max_spills;
    uint32_t max_area;
    uint32_t max_slots;
    uint32_t max_live;
    uint32_t above;
    int total_exits;

    /* Speculative frameless leaf_entry plan & regalloc */
    MJLeafBlock *leaf_blocks;
    int32_t *orig_to_leaf;
    uint32_t nleaf_blocks;
    uint32_t leaf_saved_mask;
    int leaf_npushes;
    uint32_t leaf_frame_size;
    uint32_t leaf_tpl_off;
    int32_t leaf_r13_disp;
    uint32_t leaf_read_slots;
    int leaf_total_exits;

    /* Phase 4 -> Phase 5: emission outputs & metadata */
    MJCodegenBlock *cg_blocks;
    _PyJitMethodBlockEmit *emit_blocks;
    int *exit_labels;
    uint32_t nexits;
    uint32_t *body_gate_off;
    uint32_t *divert_stub_off;
    uint32_t *gate_word;
    uint32_t *entry_off;
    MJSiteEmit *site_emits;
    uint32_t fast_entry_off;
    uint32_t fast_entry_tuple2_off;
    uint32_t leaf_entry_off;
    uint32_t hot_bytes;
    uint32_t cold_bytes;
    MJCallPatchEmit *call_patches;
    uint32_t ncall_patches;
    MJUnitAnnot *annot;
} MJEmitCtx;

static uint64_t
mj_collect_used_tpl_mask(const MJMethod *m)
{
    uint64_t used = 0;
    if (m->plan.epoch_tpl_slot_plus1 != 0 &&
        m->plan.epoch_tpl_slot_plus1 <= MJ_EBB_MAX_TPL) {
        used |= (uint64_t)1 << (m->plan.epoch_tpl_slot_plus1 - 1u);
    }
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        if (ir != NULL) {
            JitInsSpan sp = _PyJitIR_Span(ir);
            for (uint32_t k = 0; k < sp.n; k++) {
                const _PyJitIns *ins = &sp.ins[k];
                if ((ins->op == _PyJIT_OP_tpl_Load ||
                     ins->op == _PyJIT_OP_tpl_Store) &&
                    ins->imm >= 0 && ins->imm < MJ_EBB_MAX_TPL) {
                    used |= (uint64_t)1 << ins->imm;
                }
            }
        }
        MJFastRetInfo fr = _PyMethodCfg_FastRet(m, bid);
        if (fr.kind >= 1 && fr.slot0 >= 0 && fr.slot0 < MJ_EBB_MAX_TPL) {
            used |= (uint64_t)1 << fr.slot0;
        }
        if (fr.kind >= 2 && fr.slot1 >= 0 && fr.slot1 < MJ_EBB_MAX_TPL) {
            used |= (uint64_t)1 << fr.slot1;
        }
        MJTermKind term = _PyMethodCfg_TermKind(m, bid);
        if (term == MJ_TERM_CASES) {
            const MJTermCases *cs = _PyMethodCfg_TermCases(m, bid);
            for (int ci = 0; ci < cs->ncases; ci++) {
                if (cs->payload_slot[ci] >= 0 &&
                    cs->payload_slot[ci] < MJ_EBB_MAX_TPL) {
                    used |= (uint64_t)1 << cs->payload_slot[ci];
                }
                if (cs->second_slot[ci] >= 0 &&
                    cs->second_slot[ci] < MJ_EBB_MAX_TPL) {
                    used |= (uint64_t)1 << cs->second_slot[ci];
                }
            }
        }
        else if (term == MJ_TERM_ALLOC_INIT) {
            int16_t rsl = _PyMethodCfg_TermAllocInit(m, bid)->result_slot;
            if (rsl >= 0 && rsl < MJ_EBB_MAX_TPL) {
                used |= (uint64_t)1 << rsl;
            }
        }
        else if (term == MJ_TERM_MATERIALIZE) {
            const MJMatDesc *md = _PyMethodCfg_TermMaterialize(m, bid)->desc;
            if (md != NULL) {
                uint16_t base = md->tpl_base;
                uint16_t cnt = md->tpl_count;
                for (uint32_t j = 0; j < cnt && (uint32_t)base + j < MJ_EBB_MAX_TPL; j++) {
                    used |= (uint64_t)1 << (base + j);
                }
                int extra_sl[MJ_MAT_MAX_POST_CLOSES + 1];
                int nextra = mj_mat_desc_extra_tpl_slots(
                    md, extra_sl, MJ_MAT_MAX_POST_CLOSES + 1);
                for (int ei = 0; ei < nextra; ei++) {
                    if (extra_sl[ei] >= 0 && extra_sl[ei] < MJ_EBB_MAX_TPL) {
                        used |= (uint64_t)1 << extra_sl[ei];
                    }
                }
            }
        }
        else if (term == MJ_TERM_EXIT_DISPATCH) {
            const MJTermDispatch *dp = _PyMethodCfg_TermDispatch(m, bid);
            if (dp->fast_call || dp->leaf_call) {
                if (dp->ret_tpl0 >= 0 && dp->ret_tpl0 < MJ_EBB_MAX_TPL) {
                    used |= (uint64_t)1 << dp->ret_tpl0;
                }
                if (dp->ret_tpl1 >= 0 && dp->ret_tpl1 < MJ_EBB_MAX_TPL) {
                    used |= (uint64_t)1 << dp->ret_tpl1;
                }
            }
        }
    }
    return used;
}

static int16_t
mj_alloc_codegen_tpl_slot(MJMethod *m, uint64_t *used_mask, int *mask_ready)
{
    if (m->plan.max_tpl_slots < MJ_EBB_MAX_TPL) {
        int16_t s = (int16_t)m->plan.max_tpl_slots++;
        *used_mask |= (uint64_t)1 << s;
        return s;
    }
    if (!*mask_ready) {
        *used_mask |= mj_collect_used_tpl_mask(m);
        *mask_ready = 1;
    }
    uint64_t free_bits = ~(*used_mask);
    if (free_bits != 0) {
        int16_t s = (int16_t)__builtin_ctzll(free_bits);
        *used_mask |= (uint64_t)1 << s;
        return s;
    }
    return -1;
}

static int
mj_build_leaf_call_ok(MJMethod *m, uint32_t bi, int16_t *fc_s0,
                      uint64_t *tpl_used, int *tpl_mask_ready)
{
    JitBlockId bid = jit_block_id((int32_t)bi);
    MJTermDispatch dp = *_PyMethodCfg_TermDispatch(m, bid);
    uint32_t call_w = dp.call_w;
    uint32_t ret_w = dp.ret_w;
    uint16_t dst_slot = dp.dst_slot;

    int32_t ret_bid = (dp.ret1_bid >= 0)
        ? dp.ret1_bid
        : _PyMethodJit_TargetWordBlock(m, ret_w);
    if (ret_bid < 0) {
        return -1;
    }
    _PyIRWord head = m->words[call_w];
    int nfixed = _PyCode_IRFixed(m->code);
    int dst_is_temp = ((int)dst_slot >= nfixed && (head & IR_F_LOCAL_A) == 0);

    int consumed[MJ_LEAF_MAX_ARGS + 3];
    int ncons = 0;
    int fn_consumed = ((head & IR_F_LOCAL_B) == 0);
    /* Match CPython callee-frame teardown order (reverse operand slots n-1..0,
     * then f_funcobj / bound method): positional args close last-to-first
     * before the callable (or bound method owning self and func). */
    int nops = _PyIR_CallSlotOperands(head);
    for (int oi = nops; oi-- > 0; ) {
        if (_PyIR_CallOperandIsLocal(&m->words[call_w], oi)) {
            continue;
        }
        int sl = _PyIR_CallOperand(&m->words[call_w], oi);
        int dup = 0;
        for (int ci = 0; ci < ncons; ci++) {
            if (consumed[ci] == sl) {
                dup = 1;
                break;
            }
        }
        if (!dup && ncons < MJ_LEAF_MAX_ARGS + 3) {
            consumed[ncons++] = sl;
        }
    }
    if (fn_consumed) {
        int sl = (int)IR_B(head);
        int dup = 0;
        for (int ci = 0; ci < ncons; ci++) {
            if (consumed[ci] == sl) {
                dup = 1;
                break;
            }
        }
        if (!dup && ncons < MJ_LEAF_MAX_ARGS + 3) {
            consumed[ncons++] = sl;
        }
    }

    if (dst_is_temp && ncons == 0) {
        dp.leaf_direct_ret = 1;
        dp.ret1_bid = ret_bid;
        dp.ret_tpl0 = -1;
        _PyMethodCfg_UpdateDispatch(m, bid, &dp);
        return 0;
    }

    if (*fc_s0 < 0) {
        int16_t s = mj_alloc_codegen_tpl_slot(m, tpl_used, tpl_mask_ready);
        if (s < 0) {
            return -1;
        }
        *fc_s0 = s;
    }
    JitBlockId ok_bid = _PyMethodCfg_AddBlock(m, -1, 0);
    if (!jit_block_is_valid(ok_bid)) {
        return -1;
    }
    MJBlockEmit obe;
    _PyMethodJit_BeInit(&obe, m, ok_bid.v, call_w, MJ_FRAME_LIVE, NULL);
    if (mj_retire_leaf_result(&obe, consumed, ncons, (uint16_t)(*fc_s0),
                              dst_slot, dst_is_temp) < 0)
    {
        return -1;
    }
    _PyMethodCfg_SetJump(m, ok_bid, jit_block_id(ret_bid));

    dp.leaf_direct_ret = 0;
    dp.ret1_bid = ok_bid.v;
    dp.ret_tpl0 = *fc_s0;
    _PyMethodCfg_UpdateDispatch(m, bid, &dp);
    return 0;
}

/* Detect a clean Retire.Close prefix on temp `dst_slot` at the start of `rbid`:
 *   [only pure core.Frame/core.Thread/core.Const prelude]
 *   k_ld:    %ld = frame.LoadSlot[dst_slot] %frame
 *   k_clr:   frame.WriteSlot[dst_slot] %frame, #0
 *   k_close: own.Close %ld
 * with zero guards or effects before k_close and %ld used only by k_close.
 * If matched, sets *out_k_close and *out_has_tail and returns 1. */
static int
mj_match_retire_close_prefix(const MJMethod *m, JitBlockId rbid,
                             uint16_t dst_slot,
                             uint32_t *out_k_close, int *out_has_tail)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, rbid);
    if (ir == NULL) {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (sp.n < 3 || _PyJitIR_NHomes(ir) != 0 || _PyJitIR_NReleases(ir) != 0 ||
        _PyMethodCfg_IsCold(m, rbid) ||
        _PyMethodCfg_TermKind(m, rbid) != MJ_TERM_JUMP ||
        !jit_block_is_valid(_PyMethodCfg_Succ(m, rbid, 0)) ||
        _PyMethodCfg_FastDrainAfter(m, rbid) ||
        _PyMethodCfg_FastRet(m, rbid).kind != 0 ||
        jit_block_is_valid(_PyMethodCfg_FastT2Bid(m, rbid)) ||
        _PyMethodCfg_ViterMatId(m, rbid) >= 0 ||
        _PyMethodCfg_ViterHdrId(m, rbid) >= 0 ||
        _PyMethodCfg_NumSunkCopies(m, rbid) != 0)
    {
        return 0;
    }
    uint32_t k_ld = UINT32_MAX;
    uint32_t k_clr = UINT32_MAX;
    uint32_t k_close = UINT32_MAX;
    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->snap != _PyJIT_NO_SNAP) {
            return 0;
        }
        if (_PyJitOp_IsBlockPrelude(ins->op)) {
            continue;
        }
        int sl = -1;
        if (mj_is_cur_frame_slot_load(ir, ins, &sl) && sl == (int)dst_slot &&
            k_ld == UINT32_MAX && k_clr == UINT32_MAX)
        {
            k_ld = k;
            continue;
        }
        if (mj_is_cur_frame_slot_store(ir, ins, &sl) && sl == (int)dst_slot &&
            k_ld != UINT32_MAX && k_clr == UINT32_MAX)
        {
            _PyJitRef cv = _PyJitSpan_Operands(sp, ins)[1];
            if (cv < k && sp.ins[cv].op == _PyJIT_OP_core_Const &&
                sp.ins[cv].imm == 0)
            {
                k_clr = k;
                continue;
            }
            return 0;
        }
        if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1 &&
            k_ld != UINT32_MAX && k_clr != UINT32_MAX &&
            _PyJitSpan_Operands(sp, ins)[0] == (_PyJitRef)k_ld)
        {
            k_close = k;
            break;
        }
        return 0;
    }
    if (k_close == UINT32_MAX) {
        return 0;
    }
    /* Ensure %ld has no use after k_close, and any instruction after k_close
     * only depends on ops > k_close or re-emittable core.Frame/Thread/Const. */
    int has_tail = 0;
    for (uint32_t k = k_close + 1; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->op != _PyJIT_OP_core_Const || ins->snap != _PyJIT_NO_SNAP) {
            has_tail = 1;
        }
        JitUseIter uit;
        JitUse u;
        _PyJitUseIter_Span(&uit, sp, k);
        while (_PyJitUseIter_Next(&uit, &u)) {
            if (u.value <= k_close) {
                uint16_t uop = sp.ins[u.value].op;
                if (u.value == k_ld || !_PyJitOp_IsBlockPrelude(uop)) {
                    return 0;
                }
            }
        }
    }
    if (mj_ref_used_by_term(m, rbid, (_PyJitRef)k_ld)) {
        return 0;
    }
    *out_k_close = k_close;
    *out_has_tail = has_tail;
    return 1;
}

/* Split `ret_bid` right after `k_close` so `ret_bid` keeps the cold-fallback
 * Retire.Close prefix (jumping to `tail_bid`) and `tail_bid` holds all suffix
 * instructions, guards, and optional body gate. Returns tail_bid or
 * -1 on failure. */
static int32_t
mj_split_retire_close_tail(MJMethod *m, int32_t ret_bid, uint32_t ret_w,
                           uint32_t k_close)
{
    JitBlockId rbid = jit_block_id(ret_bid);
    JitBlockId tbid = _PyMethodCfg_AddBlockFrom(m, -1, 0, rbid);
    if (!jit_block_is_valid(tbid)) {
        return -1;
    }
    _PyJitIR *old_ir = _PyMethodCfg_BlockIRMut(m, rbid);
    JitInsSpan old_sp = _PyJitIR_Span(old_ir);
    uint32_t old_n = old_sp.n;
    _PyJitIR *tir = NULL;
    JitRwHost host = {
        .zone = &m->zone,
        .copy_snaps = 0,
        .target_ir = &tir,
    };
    JitRewriter *rw = _PyJitRw_Begin(old_ir, JIT_RW_REBUILD, &host);
    if (rw == NULL) {
        return -1;
    }
    /* Re-emit any core.Frame/Thread/Const from [0..k_close] used by suffix. */
    for (uint32_t k = k_close + 1; k < old_n; k++) {
        JitUseIter uit;
        JitUse u;
        _PyJitUseIter_Span(&uit, old_sp, k);
        while (_PyJitUseIter_Next(&uit, &u)) {
            if (u.value <= k_close &&
                _PyJitRw_MapRef(rw, u.value) == _PyJIT_NO_REF)
            {
                if (_PyJitRw_Clone(rw, u.value) == _PyJIT_NO_REF) {
                    _PyJitRw_Abort(rw);
                    return -1;
                }
            }
        }
    }
    for (uint32_t k = k_close + 1; k < old_n; k++) {
        if (_PyJitRw_Clone(rw, k) == _PyJIT_NO_REF) {
            _PyJitRw_Abort(rw);
            return -1;
        }
    }
    if ((_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) || tir == NULL) {
        return -1;
    }
    /* Move guards/snapshots (all occur after k_close) to tail_bid. */
    _PyMethodCfg_ReplaceIR(m, tbid, tir);
    uint16_t ng = _PyMethodCfg_NumGuards(m, rbid);
    for (uint16_t g = 0; g < ng; g++) {
        MJTarget gt = _PyMethodCfg_GuardTargetEx(m, rbid, g);
        _PyJitSnap old_snap = *_PyMethodCfg_GuardSnap(m, rbid, g);
        int gi = _PyMethodCfg_AddGuardTarget(m, tbid, gt);
        if (gi < 0) {
            return -1;
        }
        *_PyMethodCfg_GuardSnap(m, tbid, (uint16_t)gi) = old_snap;
    }

    /* Move body gate to tail_bid so both cold (ret_bid) and hot (ret1_bid)
     * paths pass through it cleanly after Retire.Close has cleared dst_slot. */
    if (_PyMethodCfg_HasBodyGate(m, rbid)) {
        _PyMethodCfg_SetBodyGate(m, tbid, 1);
        _PyMethodCfg_SetPyWord(m, tbid, (int32_t)ret_w);
        _PyMethodCfg_SetBodyGate(m, rbid, 0);
    }
    else {
        _PyMethodCfg_SetPyWord(m, tbid, _PyMethodCfg_PyWord(m, rbid));
    }
    (void)_PyMethodCfg_MarkNoExtEntry(m, tbid);
    _PyMethodCfg_SetJumpTarget(m, tbid, _PyMethodCfg_SuccTarget(m, rbid, 0));

    /* Truncate ret_bid IR to [0..k_close] and link to tail_bid. */
    _PyMethodCfg_TruncateGuards(m, rbid, k_close + 1);
    _PyMethodCfg_SetJump(m, rbid, tbid);
    return tbid.v;
}

static int32_t
mj_build_fast_call_ret_init(MJMethod *m, const MJTermDispatch *dp,
                            JitBlockId rbid, int nfixed,
                            int16_t *fc_s0, uint64_t *tpl_used,
                            int *tpl_mask_ready)
{
    if (*fc_s0 < 0) {
        int16_t s = mj_alloc_codegen_tpl_slot(m, tpl_used, tpl_mask_ready);
        if (s < 0) {
            return -1;
        }
        *fc_s0 = s;
    }
    JitBlockId r1bid = _PyMethodCfg_AddBlock(m, -1, 0);
    JitBlockId bad_bid = _PyMethodCfg_AddBlock(m, -1, 1);
    if (!jit_block_is_valid(r1bid) || !jit_block_is_valid(bad_bid)) {
        return -1;
    }
    uint32_t call_w = dp->call_w;
    uint32_t ret_w = dp->ret_w;
    uint16_t dst_slot = dp->dst_slot;
    uint16_t fn_slot = dp->aux_slot;
    int dst_is_temp = ((int)dst_slot >= nfixed &&
                       (m->words[call_w] & IR_F_LOCAL_A) == 0);

    MJBlockEmit ebe;
    _PyMethodJit_BeInit(&ebe, m, bad_bid.v, call_w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef bad_rv = _PyMethodJit_BeLoadTpl(
        &ebe, jit_tpl_slot((uint16_t)(*fc_s0)), _PyJIT_REP_WORD);
    _PyJitRef ea[1] = {bad_rv};
    (void)_PyMethodJit_BeEmitOp(&ebe, _PyJIT_OP_call_InitResultError,
                                _PyJIT_REP_NONE, 0, 0, ea, 1);
    _PyMethodCfg_SetExitRaise(m, bad_bid, call_w, ROP_POINT_Call_InitFailed, 0);

    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, m, r1bid.v, call_w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef rv = _PyMethodJit_BeLoadTpl(
        &rbe, jit_tpl_slot((uint16_t)(*fc_s0)), _PyJIT_REP_WORD);
    _PyJitRef is_none = _PyMethodJit_BeEmitUnary(
        &rbe, _PyJIT_OP_val_OwnerIsNone, _PyJIT_REP_BOOL, rv);
    if (_PyMethodJit_BeEmitGuard(&rbe, is_none, bad_bid.v) < 0) {
        return -1;
    }
    int need_drain = 0;
    if (dst_slot != fn_slot) {
        _PyJitRef inst = _PyMethodJit_BeLoadHome(&rbe, fn_slot);
        _PyMethodJit_BeStoreHome(
            &rbe, fn_slot, _PyMethodJit_BeConst(&rbe, _PyJIT_REP_WORD, 0));
        if (dst_is_temp) {
            _PyMethodJit_BeStoreHome(&rbe, dst_slot, inst);
        }
        else {
            _PyJitRef old = _PyMethodJit_BeLoadHome(&rbe, dst_slot);
            _PyMethodJit_BeStoreHome(&rbe, dst_slot, inst);
            _PyMethodJit_BeCloseEx(&rbe, old, 1);
            need_drain = 1;
        }
    }
    if (m->failed) {
        return -1;
    }
    _PyMethodCfg_SetJump(m, r1bid, rbid);
    if (need_drain) {
        _PyMethodCfg_SetFastDrainAfter(m, r1bid, 1);
        _PyMethodCfg_SetTermLoc(m, r1bid, mj_make_drain_loc(m, call_w, ret_w));
    }
    return r1bid.v;
}

static int32_t
mj_build_fast_call_ret_property(MJMethod *m, const MJTermDispatch *dp,
                                JitBlockId rbid, int nfixed,
                                int16_t *fc_s0, uint64_t *tpl_used,
                                int *tpl_mask_ready, uint8_t *out_direct_ret1)
{
    uint32_t call_w = dp->call_w;
    uint32_t ret_w = dp->ret_w;
    uint16_t dst_slot = dp->dst_slot;
    uint16_t recv_slot = dp->aux_slot;
    int dst_is_temp = ((int)dst_slot >= nfixed &&
                       (m->words[call_w] & IR_F_LOCAL_A) == 0);
    if (recv_slot == UINT16_MAX && dst_is_temp) {
        *out_direct_ret1 = 1;
        return rbid.v;
    }
    *out_direct_ret1 = 0;
    if (*fc_s0 < 0) {
        int16_t s = mj_alloc_codegen_tpl_slot(m, tpl_used, tpl_mask_ready);
        if (s < 0) {
            return -1;
        }
        *fc_s0 = s;
    }
    JitBlockId r1bid = _PyMethodCfg_AddBlock(m, -1, 0);
    if (!jit_block_is_valid(r1bid)) {
        return -1;
    }
    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, m, r1bid.v, call_w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef rv = _PyMethodJit_BeLoadTpl(
        &rbe, jit_tpl_slot((uint16_t)(*fc_s0)), _PyJIT_REP_WORD);
    if (recv_slot == dst_slot) {
        _PyJitRef old = _PyMethodJit_BeLoadHome(&rbe, dst_slot);
        _PyMethodJit_BeStoreHome(&rbe, dst_slot, rv);
        _PyMethodJit_BeCloseEx(&rbe, old, 1);
    }
    else {
        if (recv_slot != UINT16_MAX) {
            _PyJitRef to = _PyMethodJit_BeLoadHome(&rbe, recv_slot);
            _PyMethodJit_BeStoreHome(
                &rbe, recv_slot, _PyMethodJit_BeConst(&rbe, _PyJIT_REP_WORD, 0));
            _PyMethodJit_BeCloseEx(&rbe, to, 1);
        }
        if (dst_is_temp) {
            _PyMethodJit_BeStoreHome(&rbe, dst_slot, rv);
        }
        else {
            _PyJitRef old = _PyMethodJit_BeLoadHome(&rbe, dst_slot);
            _PyMethodJit_BeStoreHome(&rbe, dst_slot, rv);
            _PyMethodJit_BeCloseEx(&rbe, old, 1);
        }
    }
    if (m->failed) {
        return -1;
    }
    _PyMethodCfg_SetJump(m, r1bid, rbid);
    _PyMethodCfg_SetFastDrainAfter(m, r1bid, 1);
    _PyMethodCfg_SetTermLoc(m, r1bid, mj_make_drain_loc(m, call_w, ret_w));
    return r1bid.v;
}

static int
mj_build_fast_call_returns(MJMethod *m, uint32_t bi,
                           int16_t *fc_s0, int16_t *fc_s1,
                           uint64_t *tpl_used, int *tpl_mask_ready)
{
    JitBlockId bid = jit_block_id((int32_t)bi);
    MJTermDispatch dp = *_PyMethodCfg_TermDispatch(m, bid);
    uint32_t call_w = dp.call_w;
    uint32_t ret_w = dp.ret_w;
    uint16_t dst_slot = dp.dst_slot;
    uint8_t post_kind = dp.post_kind;
    uint8_t has_u2 = (post_kind == MJ_FC_POST_UNPACK2) ? 1 : 0;
    uint32_t after_w = dp.after_unpack_w;
    uint16_t u_s0 = dp.unpack_slot0;
    uint16_t u_s1 = dp.unpack_slot1;

    int32_t ret_bid = (dp.ret1_bid >= 0)
        ? dp.ret1_bid
        : _PyMethodJit_TargetWordBlock(m, ret_w);
    if (ret_bid < 0) {
        return -1;
    }
    JitBlockId rbid = jit_block_id(ret_bid);
    int nfixed = _PyCode_IRFixed(m->code);

    if (post_kind == MJ_FC_POST_INIT) {
        int32_t ret1_bid = mj_build_fast_call_ret_init(
            m, &dp, rbid, nfixed, fc_s0, tpl_used, tpl_mask_ready);
        if (ret1_bid < 0) {
            return -1;
        }
        dp.direct_ret1 = 0;
        dp.direct_ret2 = 0;
        dp.ret1_bid = ret1_bid;
        dp.ret2_bid = -1;
        dp.ret_tpl0 = *fc_s0;
        dp.ret_tpl1 = -1;
        _PyMethodCfg_UpdateDispatch(m, bid, &dp);
        return 0;
    }
    if (post_kind == MJ_FC_POST_PROPERTY) {
        uint8_t direct_ret1 = 0;
        int32_t ret1_bid = mj_build_fast_call_ret_property(
            m, &dp, rbid, nfixed, fc_s0, tpl_used, tpl_mask_ready, &direct_ret1);
        if (ret1_bid < 0) {
            return -1;
        }
        dp.direct_ret1 = direct_ret1;
        dp.direct_ret2 = 0;
        dp.ret1_bid = ret1_bid;
        dp.ret2_bid = -1;
        dp.ret_tpl0 = direct_ret1 ? -1 : *fc_s0;
        dp.ret_tpl1 = -1;
        _PyMethodCfg_UpdateDispatch(m, bid, &dp);
        return 0;
    }

    uint8_t direct_ret1 = ((int)dst_slot >= nfixed &&
                           (m->words[call_w] & IR_F_LOCAL_A) == 0) ? 1 : 0;
    int32_t ret1_bid;

    /* Discarded call result fast path: when a temp-slot fast_call returns
     * straight into Retire.Close on dst_slot, pass RAX via tpl_slot directly to
     * own.Close, avoiding Frame.slots[dst_slot] store + reload + zero-clear
     * while keeping Frame.slots[dst_slot] == 0 for any __del__ observer. */
    uint32_t rc_k_close = 0;
    int rc_has_tail = 0;
    int can_discard_ret = 0;
    if (direct_ret1 && post_kind == MJ_FC_POST_NORMAL &&
        ret_w < m->nwords &&
        ret_bid == m->winfo[ret_w].entry_block &&
        m->winfo[ret_w].handler == ROP_HANDLER_Retire_Close &&
        !m->winfo[ret_w].needs_gate &&
        mj_match_retire_close_prefix(m, rbid, dst_slot,
                                     &rc_k_close, &rc_has_tail))
    {
        if (!_PyMethodCfg_HasBodyGate(m, rbid) ||
            (rc_has_tail && _PyMethodCfg_PyWord(m, rbid) == (int32_t)ret_w))
        {
            can_discard_ret = 1;
        }
    }
    if (can_discard_ret) {
        if (*fc_s0 < 0) {
            int16_t s = mj_alloc_codegen_tpl_slot(m, tpl_used, tpl_mask_ready);
            if (s < 0) {
                can_discard_ret = 0;
            }
            else {
                *fc_s0 = s;
            }
        }
    }
    if (can_discard_ret) {
        /* Copy exact own.Close flags and JitLocId provenance before any split. */
        const _PyJitIR *rir = _PyMethodCfg_BlockIR(m, rbid);
        JitInsSpan rsp = _PyJitIR_Span(rir);
        JitCloseMode close_mode = _PyJitClose_Mode(&rsp.ins[rc_k_close]);
        uint8_t close_hint = _PyJitClose_TypeHint(rsp.ins[rc_k_close].imm);
        JitLocId close_loc = _PyJitIR_InsLoc(rir, rc_k_close);
        int32_t cont_bid = rc_has_tail
            ? mj_split_retire_close_tail(m, ret_bid, ret_w, rc_k_close)
            : _PyMethodCfg_Succ(m, rbid, 0).v;
        if (cont_bid < 0) {
            return -1;
        }
        JitBlockId dbid = _PyMethodCfg_AddBlock(m, -1, 0);
        if (!jit_block_is_valid(dbid)) {
            return -1;
        }
        ret1_bid = dbid.v;
        MJBlockEmit dbe;
        _PyMethodJit_BeInit(&dbe, m, ret1_bid, ret_w, MJ_FRAME_LIVE, NULL);
        _PyJitRef rv = _PyMethodJit_BeLoadTpl(&dbe, jit_tpl_slot((uint16_t)(*fc_s0)), _PyJIT_REP_WORD);
        _PyMethodJit_BeClose(&dbe, rv);
        if (m->failed) {
            return -1;
        }
        _PyJitIR *dir = _PyMethodCfg_BlockIRMut(m, dbid);
        uint32_t ck = _PyJitIR_NIns(dir) - 1;
        _PyJitIR_SetCloseMode(dir, ck, close_mode);
        _PyJitIR_SetCloseTypeHint(dir, ck, close_hint);
        if (close_loc != JIT_LOC_NONE && _PyJitIR_HasLocs(dir)) {
            _PyJitIR_SetInsLoc(dir, ck, close_loc);
        }
        (void)_PyMethodCfg_MarkNoExtEntry(m, dbid);
        _PyMethodCfg_SetJump(m, dbid, jit_block_id(cont_bid));
        _PyMethodCfg_OrAnnotFlags(m, dbid, MJ_ANNOT_F_DEAD_STORE_ELIDED);
        m->stats.dead_stores_elided += 2;
        direct_ret1 = 0;
    }
    else if (direct_ret1) {
        /* Temp dst_slot is guaranteed NULL and never pinned: store RAX directly
         * in emit_fast_call_post_ret_raw with zero tpl spill/reload or Close. */
        ret1_bid = ret_bid;
    }
    else {
        if (*fc_s0 < 0) {
            int16_t s = mj_alloc_codegen_tpl_slot(m, tpl_used, tpl_mask_ready);
            if (s < 0) {
                return -1;
            }
            *fc_s0 = s;
        }
        JitBlockId r1bid = _PyMethodCfg_AddBlock(m, -1, 0);
        if (!jit_block_is_valid(r1bid)) {
            return -1;
        }
        ret1_bid = r1bid.v;
        MJBlockEmit rbe;
        _PyMethodJit_BeInit(&rbe, m, ret1_bid, call_w, MJ_FRAME_IP_PUBLISHED, NULL);
        _PyJitRef rv = _PyMethodJit_BeLoadTpl(&rbe, jit_tpl_slot((uint16_t)(*fc_s0)), _PyJIT_REP_WORD);
        _PyJitRef old = _PyMethodJit_BeLoadHome(&rbe, dst_slot);
        _PyMethodJit_BeStoreHome(&rbe, dst_slot, rv);
        _PyMethodJit_BeClose(&rbe, old);
        if (m->failed) {
            return -1;
        }
        _PyMethodCfg_SetFastDrainAfter(m, r1bid, 0);
        _PyMethodCfg_SetTermLoc(m, r1bid, mj_make_drain_loc(m, call_w, ret_w));
        _PyMethodCfg_SetJump(m, r1bid, rbid);
    }

    int32_t ret2_bid = -1;
    uint8_t direct_ret2 = 0;
    if (has_u2 && direct_ret1) {
        int32_t after_bid = (after_w < m->nwords && m->winfo[after_w].is_head &&
                             m->winfo[after_w].lowered)
            ? m->winfo[after_w].entry_block : -1;
        if (after_bid >= 0 &&
            !_PyMethodCfg_IsCold(m, jit_block_id(after_bid)) &&
            !_PyMethodCfg_NoExtEntry(m, jit_block_id(after_bid)))
        {
            int s0_temp = ((int)u_s0 >= nfixed);
            int s1_temp = ((int)u_s1 >= nfixed);
            if (s0_temp && s1_temp) {
                direct_ret2 = 1;
                ret2_bid = after_bid;
            }
            else {
                if (*fc_s0 < 0) {
                    int16_t s = mj_alloc_codegen_tpl_slot(m, tpl_used, tpl_mask_ready);
                    if (s < 0) {
                        has_u2 = 0;
                    }
                    else {
                        *fc_s0 = s;
                    }
                }
                if (has_u2 && *fc_s1 < 0) {
                    int16_t s = mj_alloc_codegen_tpl_slot(m, tpl_used, tpl_mask_ready);
                    if (s < 0) {
                        has_u2 = 0;
                    }
                    else {
                        *fc_s1 = s;
                    }
                }
                if (has_u2) {
                    JitBlockId r2bid = _PyMethodCfg_AddBlock(m, -1, 0);
                    if (!jit_block_is_valid(r2bid)) {
                        return -1;
                    }
                    ret2_bid = r2bid.v;
                    MJBlockEmit ube;
                    _PyMethodJit_BeInit(&ube, m, ret2_bid, ret_w, MJ_FRAME_LIVE, NULL);
                    /* Publish slot 0 and close its displaced owner before reading
                     * slot 1 so a finalizer on old0 observes slot 1's prior value
                     * and any f_locals mutation to slot 1 stays coherent. */
                    _PyJitRef rv0 = _PyMethodJit_BeLoadTpl(&ube, jit_tpl_slot((uint16_t)(*fc_s0)), _PyJIT_REP_WORD);
                    _PyJitRef old0 = s0_temp ? _PyJIT_NO_REF : _PyMethodJit_BeLoadHome(&ube, u_s0);
                    _PyMethodJit_BeStoreHome(&ube, u_s0, rv0);
                    if (!s0_temp) {
                        _PyMethodJit_BeClose(&ube, old0);
                    }
                    _PyJitRef rv1 = _PyMethodJit_BeLoadTpl(&ube, jit_tpl_slot((uint16_t)(*fc_s1)), _PyJIT_REP_WORD);
                    _PyJitRef old1 = s1_temp ? _PyJIT_NO_REF : _PyMethodJit_BeLoadHome(&ube, u_s1);
                    _PyMethodJit_BeStoreHome(&ube, u_s1, rv1);
                    if (!s1_temp) {
                        _PyMethodJit_BeClose(&ube, old1);
                    }
                    if (m->failed) {
                        return -1;
                    }
                    _PyMethodCfg_SetFastDrainAfter(m, r2bid, 0);
                    _PyMethodCfg_SetTermLoc(m, r2bid, mj_make_drain_loc(m, ret_w, after_w));
                    _PyMethodCfg_SetJump(m, r2bid, jit_block_id(after_bid));
                }
            }
        }
        else {
            has_u2 = 0;
        }
    }

    if (can_discard_ret) {
        post_kind = MJ_FC_POST_DISCARD;
    }
    else if (post_kind == MJ_FC_POST_UNPACK2 && !has_u2) {
        post_kind = MJ_FC_POST_NORMAL;
    }
    dp.post_kind = post_kind;
    dp.direct_ret1 = direct_ret1;
    dp.direct_ret2 = direct_ret2;
    dp.ret1_bid = ret1_bid;
    dp.ret2_bid = ret2_bid;
    dp.ret_tpl0 = (!direct_ret1 || (has_u2 && !direct_ret2)) ? *fc_s0 : -1;
    dp.ret_tpl1 = (has_u2 && !direct_ret2) ? *fc_s1 : -1;
    _PyMethodCfg_UpdateDispatch(m, bid, &dp);
    return 0;
}

static int
mj_leaf_collect_blocks(const MJMethod *m, int32_t *orig_to_leaf,
                       MJLeafBlock *lblocks, uint32_t *out_nleaf,
                       uint32_t *out_read, uint32_t *out_written,
                       int *out_is_rec, int *out_calls_other,
                       int *out_uses_fn, int *out_max_tpl);

static int
mj_can_keep_self_leaf(MJMethod *m)
{
    if (!m->plan.has_fast_entry || !m->plan.can_leaf_entry || m->nwords <= 2 ||
        !m->winfo[2].is_head || !m->winfo[2].lowered ||
        m->winfo[2].entry_block < 0 ||
        _PyMethodCfg_IsCold(m, jit_block_id(m->winfo[2].entry_block))) {
        return 0;
    }
    int32_t *orig_to_leaf = _PyJitZone_Alloc(
        &m->zone, (size_t)_PyMethodCfg_NumBlocks(m) * sizeof(int32_t));
    MJLeafBlock *lblocks = _PyJitZone_Alloc(
        &m->zone, (size_t)MJ_LEAF_MAX_BLOCKS * sizeof(MJLeafBlock));
    if (orig_to_leaf == NULL || lblocks == NULL) {
        return 0;
    }
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        orig_to_leaf[bi] = -1;
    }
    uint32_t nleaf = 0, read_slots = 0, written_slots = 0;
    int is_rec = 0, calls_other = 0, uses_fn = 0, max_tpl = -1;
    return mj_leaf_collect_blocks(m, orig_to_leaf, lblocks, &nleaf,
                                  &read_slots, &written_slots,
                                  &is_rec, &calls_other, &uses_fn, &max_tpl);
}

static int
mj_demote_self_leaf_calls(MJMethod *m, uint32_t orig_nb)
{
    m->plan.can_leaf_entry = 0;
    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (_PyMethodCfg_TermKind(m, bid) != MJ_TERM_EXIT_DISPATCH ||
            _PyMethodCfg_IsCold(m, bid)) {
            continue;
        }
        const MJTermDispatch *dp = _PyMethodCfg_TermDispatch(m, bid);
        if (!dp->leaf_call || !dp->leaf_is_self) {
            continue;
        }
        uint32_t call_w = dp->call_w;
        _PyMethodCfg_TruncateGuards(m, bid, 0);
        _PyMethodCfg_ClearTerm(m, bid);
        if (_PyMethodJit_ExpandTemplateWord(
                m, call_w, m->winfo[call_w].handler, (int32_t)bi,
                0, -1, NULL, UINT32_MAX, NULL) < 0 || m->failed) {
            return -1;
        }
    }
    return 0;
}

static int
mj_lower_fast_calls_and_tuple2(MJMethod *m)
{
    uint32_t orig_nb = _PyMethodCfg_NumBlocks(m);
    m->plan.has_fast_entry = 0;
    m->plan.has_fast_tuple2 = 0;
    if (m->plan.can_fast_entry) {
        int32_t w0_eb = (m->nwords > 0 && m->winfo[0].is_head && m->winfo[0].lowered)
            ? m->winfo[0].entry_block : -1;
        if (w0_eb >= 0 && !_PyMethodCfg_IsCold(m, jit_block_id(w0_eb))) {
            int has_gen = 0, has_ret_blk = 0;
            for (uint32_t bi = 0; bi < orig_nb; bi++) {
                JitBlockId bid = jit_block_id((int32_t)bi);
                MJTermKind term = _PyMethodCfg_TermKind(m, bid);
                if (term == MJ_TERM_GEN_SUSPEND || term == MJ_TERM_GEN_RETURN) {
                    has_gen = 1;
                    break;
                }
                if (_PyMethodCfg_FastRet(m, bid).kind == 1) {
                    has_ret_blk = 1;
                }
            }
            if (!has_gen && has_ret_blk) {
                m->plan.has_fast_entry = 1;
            }
        }
    }

    int has_self_leaf = 0;
    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (_PyMethodCfg_TermKind(m, bid) == MJ_TERM_EXIT_DISPATCH &&
            !_PyMethodCfg_IsCold(m, bid))
        {
            const MJTermDispatch *dp = _PyMethodCfg_TermDispatch(m, bid);
            if (dp->leaf_call && dp->leaf_is_self) {
                has_self_leaf = 1;
                break;
            }
        }
    }
    if (has_self_leaf && !mj_can_keep_self_leaf(m)) {
        if (mj_demote_self_leaf_calls(m, orig_nb) < 0) {
            return -1;
        }
        orig_nb = _PyMethodCfg_NumBlocks(m);
    }

    int16_t fc_s0 = -1, fc_s1 = -1;
    uint64_t tpl_used = 0;
    int tpl_mask_ready = 0;
    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (_PyMethodCfg_TermKind(m, bid) == MJ_TERM_EXIT_DISPATCH &&
            !_PyMethodCfg_IsCold(m, bid))
        {
            const MJTermDispatch *dp = _PyMethodCfg_TermDispatch(m, bid);
            if (dp->leaf_call) {
                if (mj_build_leaf_call_ok(m, bi, &fc_s0,
                                          &tpl_used, &tpl_mask_ready) < 0) {
                    return -1;
                }
            }
            else if (dp->fast_call) {
                if (mj_build_fast_call_returns(m, bi, &fc_s0, &fc_s1,
                                               &tpl_used, &tpl_mask_ready) < 0) {
                    return -1;
                }
            }
        }
    }

    if (!m->plan.has_fast_entry || !m->plan.can_fast_tuple2) {
        return 0;
    }
    int all_ok = 1;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].tuple2_ret_w != UINT32_MAX ||
            m->winfo[w].is_tuple2_const_ret ||
            m->winfo[w].is_tuple2_unpack_ret) {
            if (m->winfo[w].entry_block < 0) {
                all_ok = 0;
                break;
            }
        }
    }
    if (!all_ok) {
        return 0;
    }
    int16_t t2_s0 = mj_alloc_codegen_tpl_slot(m, &tpl_used, &tpl_mask_ready);
    int16_t t2_s1 = (t2_s0 >= 0)
        ? mj_alloc_codegen_tpl_slot(m, &tpl_used, &tpl_mask_ready) : -1;
    if (t2_s0 < 0 || t2_s1 < 0) {
        return 0;
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        uint32_t rw = m->winfo[w].tuple2_ret_w;
        int32_t t2_bid = -1;
        if (rw != UINT32_MAX) {
            t2_bid = _PyMethodJit_EmitTuple2FastReturn(
                m, w, rw, MJ_T2_BUILD, t2_s0, t2_s1);
        }
        else if (m->winfo[w].is_tuple2_const_ret) {
            t2_bid = _PyMethodJit_EmitTuple2FastReturn(
                m, w, w, MJ_T2_CONST, t2_s0, t2_s1);
        }
        else if (m->winfo[w].is_tuple2_unpack_ret) {
            t2_bid = _PyMethodJit_EmitTuple2FastReturn(
                m, w, w, MJ_T2_UNPACK, t2_s0, t2_s1);
        }
        else {
            continue;
        }
        if (t2_bid < 0) {
            return -1;
        }
        JitBlockId ebid = jit_block_id(m->winfo[w].entry_block);
        JitBlockId t2id = jit_block_id(t2_bid);
        _PyMethodCfg_SetFastT2Bid(m, ebid, t2id);
        if (_PyMethodCfg_IsCold(m, ebid)) {
            _PyMethodCfg_SetCold(m, t2id, 1);
        }
    }
    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (_PyMethodCfg_TermKind(m, bid) != MJ_TERM_EXIT_DISPATCH ||
            _PyMethodCfg_IsCold(m, bid))
        {
            continue;
        }
        MJTermDispatch dp = *_PyMethodCfg_TermDispatch(m, bid);
        if (dp.fast_call && dp.post_kind == MJ_FC_POST_TAIL_T2 && dp.direct_ret1) {
            uint32_t cw = dp.call_w;
            uint32_t rw = dp.ret_w;
            int32_t tail_bid = _PyMethodJit_EmitTuple2FastReturn(
                m, cw, rw, MJ_T2_TAIL, t2_s0, t2_s1);
            if (tail_bid < 0) {
                return -1;
            }
            dp.tail_t2_bid = tail_bid;
            dp.ret_tpl0 = t2_s0;
            dp.ret_tpl1 = t2_s1;
            _PyMethodCfg_UpdateDispatch(m, bid, &dp);
        }
    }
    m->plan.has_fast_tuple2 = 1;
    return 0;
}

static void
mj_compute_reachability_full(const MJMethod *m, uint8_t *reachable,
                             uint32_t *bfs_q)
{
    _PyMethodJit_ComputeReachability(m, reachable, bfs_q);
    uint32_t qh = 0, qt = 0;
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        if (reachable[bi]) {
            bfs_q[qt++] = bi;
        }
    }
    while (qh < qt) {
        uint32_t bi = bfs_q[qh++];
        JitBlockId bid = jit_block_id((int32_t)bi);
        int32_t extra[MJ_AUX_COUNT];
        (void)_PyMethodCfg_AuxEdges(m, bid, extra);
        for (int i = 0; i < MJ_AUX_COUNT; i++) {
            if (extra[i] >= 0 && !reachable[extra[i]]) {
                reachable[extra[i]] = 1;
                bfs_q[qt++] = (uint32_t)extra[i];
            }
        }
        int32_t succs[MJ_MAX_CASES];
        int ns = 0;
        _PyMethodCfg_BlockSuccs(m, bid, succs, &ns);
        for (int i = 0; i < ns; i++) {
            if (!reachable[succs[i]]) {
                reachable[succs[i]] = 1;
                bfs_q[qt++] = (uint32_t)succs[i];
            }
        }
        uint16_t ng = _PyMethodCfg_NumGuards(m, bid);
        for (uint16_t g = 0; g < ng; g++) {
            int32_t gt = _PyMethodCfg_GuardTarget(m, bid, g).v;
            if (gt >= 0 && !reachable[gt]) {
                reachable[gt] = 1;
                bfs_q[qt++] = (uint32_t)gt;
            }
        }
    }
}

/* Phase 1: simplify CFG, compute reachability & tpl liveness, propagate cold
 * blocks, and lay out greedy hot chains followed by cold blocks. */
/* A Jump.Warm backedge whose external entry is wrapped in a synthetic cold
 * dom-fact guard adapter (py_word < 0, is_cold, nguards > 0, MJ_TERM_JUMP)
 * bails to _PyEval_JitInterpret(w) on guard fail.  When _PyJit_WarmBackedge()
 * enters via entries[w] (because the loop body has an unlowered gap), bailing
 * back to word w re-invokes _PyJit_WarmBackedge() -> entries[w], livelocking.
 * Redirect the adapter's guard-fail exits from word w to the backedge's target
 * header word (ir_tail_Jump_Warm already polled eval_breaker before
 * dispatching to _PyJit_WarmBackedge). */
/* Return 1 if block `bid` (following up to 4 guardless unconditional jumps)
 * exits to MJ_TERM_EXIT_INTERPRET on `word`. */
static int
mj_block_reaches_interpret_word(const MJMethod *m, JitBlockId bid, uint32_t word)
{
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    for (int hop = 0; hop < 4; hop++) {
        if (!jit_block_is_valid(bid) || (uint32_t)bid.v >= nb) {
            return 0;
        }
        MJTermKind tk = _PyMethodCfg_TermKind(m, bid);
        if (tk == MJ_TERM_EXIT_INTERPRET) {
            return _PyMethodCfg_TermExit(m, bid)->word == word;
        }
        if (tk == MJ_TERM_JUMP && _PyMethodCfg_NumGuards(m, bid) == 0) {
            bid = _PyMethodCfg_Succ(m, bid, 0);
            continue;
        }
        return 0;
    }
    return 0;
}

static int
mj_fixup_jump_warm_ext_adapters(MJMethod *m)
{
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head || !m->winfo[w].lowered ||
            m->winfo[w].handler != ROP_HANDLER_Jump_Warm) {
            continue;
        }
        int32_t eb = m->winfo[w].entry_block;
        if (eb < 0 || (uint32_t)eb >= _PyMethodCfg_NumBlocks(m)) {
            continue;
        }
        JitBlockId ebid = jit_block_id(eb);
        uint16_t ng = _PyMethodCfg_NumGuards(m, ebid);
        if (!_PyMethodCfg_IsCold(m, ebid) || ng == 0) {
            continue;
        }
        int tgt = _PyIR_StaticTarget(m->words, w);
        if (tgt < 0 || (uint32_t)tgt >= m->nwords) {
            continue;
        }
        uint32_t target_w = (uint32_t)tgt;
        JitBlockId target_interp = JIT_BLOCK_NONE;
        JitBlockId target_sealed = JIT_BLOCK_NONE;
        MJExitId target_exit = MJ_EXIT_NONE;
        for (uint16_t g = 0; g < ng; g++) {
            MJTarget gt = _PyMethodCfg_GuardTargetEx(m, ebid, g);
            if (mj_target_is_exit(gt)) {
                const MJExitAction *act = _PyMethodCfg_ExitAction(m, mj_target_exit(gt));
                if (act->kind == MJ_EXIT_INTERPRET && act->word == w) {
                    if (target_exit.v == UINT32_MAX) {
                        MJExitAction nact = {
                            .word = target_w,
                            .kind = MJ_EXIT_INTERPRET,
                        };
                        target_exit = _PyMethodCfg_InternExit(m, &nact);
                        if (target_exit.v == UINT32_MAX) {
                            return -1;
                        }
                    }
                    _PyMethodCfg_SetGuardTargetEx(m, ebid, g,
                                                  mj_target_from_exit(target_exit));
                }
            }
            else if (mj_target_is_block(gt) &&
                     mj_block_reaches_interpret_word(m, mj_target_block(gt), w))
            {
                if (!jit_block_is_valid(target_interp)) {
                    target_interp = _PyMethodCfg_GetInterpretBlock(m, target_w);
                    if (!jit_block_is_valid(target_interp)) {
                        return -1;
                    }
                }
                if (_PyMethodCfg_TermKind(m, mj_target_block(gt)) ==
                    MJ_TERM_EXIT_INTERPRET)
                {
                    _PyMethodCfg_SetGuardTarget(m, ebid, g, target_interp);
                }
                else {
                    if (!jit_block_is_valid(target_sealed)) {
                        uint32_t vm = _PyMethodCfg_BlockViterMask(m, ebid) |
                                      _PyMethodCfg_HeaderOwnViterMask(m, ebid);
                        uint32_t lm = _PyMethodCfg_BlockLeaseMask(m, ebid);
                        target_sealed = _PyMethodCfg_SealExitForMasks(
                            m, target_interp, vm, lm);
                        if (!jit_block_is_valid(target_sealed)) {
                            return -1;
                        }
                    }
                    _PyMethodCfg_SetGuardTarget(m, ebid, g, target_sealed);
                }
            }
        }
    }
    return 0;
}

/* Lower MJ_TERM_{TAKE_ARGS,SPEND_ARGS,ALLOC_INIT} into canonical .rop extern
 * ops (frame.TakeCallArgs, frame.SpendArgs, call.AllocInit) + MJ_TERM_JUMP /
 * MJ_TERM_CASES so target backends need no bespoke terminator lowering.
 * Runs right after _PyMethodJit_OptimizeCFG so PEA-2A still sees
 * MJ_TERM_ALLOC_INIT before codegen. */
static int
mj_lower_helper_terminators(MJMethod *m)
{
    uint32_t orig_nb = _PyMethodCfg_NumBlocks(m);
    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        MJTermKind term = _PyMethodCfg_TermKind(m, bid);
        if (term != MJ_TERM_TAKE_ARGS &&
            term != MJ_TERM_SPEND_ARGS &&
            term != MJ_TERM_ALLOC_INIT) {
            continue;
        }
        MJBlockEmit be;
        uint32_t pw = (term == MJ_TERM_TAKE_ARGS)
            ? _PyMethodCfg_TermTakeArgs(m, bid)->word
            : (term == MJ_TERM_SPEND_ARGS)
                ? _PyMethodCfg_TermSpendArgs(m, bid)->word
                : _PyMethodCfg_TermAllocInit(m, bid)->word;
        _PyMethodJit_BeInit(&be, m, (int32_t)bi, pw, MJ_FRAME_LIVE, NULL);
        if (term == MJ_TERM_TAKE_ARGS) {
            MJTermTakeArgs ta = *_PyMethodCfg_TermTakeArgs(m, bid);
            JitBlockId succ0 = _PyMethodCfg_Succ(m, bid, 0);
            _PyJitRef args[6] = {
                _PyMethodJit_BeFrame(&be),
                ta.child,
                _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                     (int64_t)(uintptr_t)&m->words[ta.word]),
                ta.dst_off,
                ta.first,
                ta.count,
            };
            (void)_PyMethodJit_BeEmitOp(&be, _PyJIT_OP_frame_TakeCallArgs,
                                        _PyJIT_REP_NONE, 0, 0, args, 6);
            _PyMethodCfg_SetJump(m, bid, succ0);
        }
        else if (term == MJ_TERM_SPEND_ARGS) {
            MJTermSpendArgs sa = *_PyMethodCfg_TermSpendArgs(m, bid);
            JitBlockId succ0 = _PyMethodCfg_Succ(m, bid, 0);
            _PyJitRef args[3] = {
                _PyMethodJit_BeFrame(&be),
                _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                     (int64_t)(uintptr_t)&m->words[sa.word]),
                _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, sa.kept_slot),
            };
            (void)_PyMethodJit_BeEmitOp(&be, _PyJIT_OP_frame_SpendArgs,
                                        _PyJIT_REP_NONE, 0, 0, args, 3);
            _PyMethodCfg_SetJump(m, bid, succ0);
        }
        else {
            MJTermAllocInit ai = *_PyMethodCfg_TermAllocInit(m, bid);
            int32_t ok_bid = _PyMethodCfg_Succ(m, bid, 0).v;
            int32_t err_bid = _PyMethodCfg_Succ(m, bid, 1).v;
            if (ai.slots_tv != 0 && m->plan.max_tpl_slots < MJ_EBB_MAX_TPL) {
                PyTypeObject *init_tp = _PyType_LookupByVersion(ai.slots_tv);
                if (init_tp != NULL &&
                    (init_tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) == 0)
                {
                    int16_t cls_slot = (int16_t)m->plan.max_tpl_slots;
                    int fast = _PyMethodSpecial_EmitAllocSlotsInit(
                        m, ai.word, &be, init_tp, ai.cls, ai.word,
                        (int)ai.publish_ip, (int)ai.retire_operands,
                        cls_slot, ai.result_slot, ok_bid, err_bid);
                    if (fast < 0) {
                        return -1;
                    }
                    if (fast > 0) {
                        m->plan.max_tpl_slots++;
                        continue;
                    }
                }
            }
            if (ai.publish_ip) {
                _PyJitRef ip_args[2] = {
                    _PyMethodJit_BeFrame(&be),
                    _PyMethodJit_BeConst(
                        &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->words[ai.word]),
                };
                (void)_PyMethodJit_BeEmitOp(
                    &be, _PyJIT_OP_frame_WriteHdr, _PyJIT_REP_NONE,
                    _PyJIT_FIELD_Frame_instr_ptr, -1, ip_args, 2);
            }
            _PyJitRef args[4] = {
                _PyMethodJit_BeThread(&be),
                _PyMethodJit_BeFrame(&be),
                ai.cls,
                _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                     ai.retire_operands
                                         ? (int64_t)(uintptr_t)&m->words[ai.word]
                                         : 0),
            };
            int32_t succs[2] = { ok_bid, err_bid };
            int16_t pslots[2] = { ai.result_slot, -1 };
            int16_t sslots[2] = { -1, -1 };
            _PyMethodCfg_SetCases(m, bid, _PyJIT_OP_call_AllocInit,
                                  args, 4, _PyJIT_NO_REF, 2, 0,
                                  succs, pslots, sslots);
        }
        if (m->failed) {
            return -1;
        }
    }
    return 0;
}

/* Factor 2+ MJ_TERM_GEN_RETURN blocks with matching (is_cold, is_empty) into
 * site-specific Frame.instr_ptr/value prep + one shared MJ_TERM_GEN_RETURN
 * completion tail.  All-constant groups (e.g., Return.GeneratorEmpty returning
 * Py_None) avoid even a tpl spill slot. */
static int
mj_share_gen_return_tails(MJMethod *m)
{
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    if (nb < 2) {
        return 0;
    }
    for (int is_cold = 0; is_cold <= 1; is_cold++) {
        for (uint8_t is_empty = 0; is_empty <= 1; is_empty++) {
            uint32_t count = 0;
            uint32_t first_word = 0;
            int all_same_const = 1;
            int64_t common_imm = 0;
            uint16_t common_field = 0;
            for (uint32_t bi = 0; bi < nb; bi++) {
                JitBlockId bid = jit_block_id((int32_t)bi);
                if (_PyMethodCfg_TermKind(m, bid) != MJ_TERM_GEN_RETURN ||
                    _PyMethodCfg_IsCold(m, bid) != is_cold)
                {
                    continue;
                }
                const MJTermGenReturn *gr = _PyMethodCfg_TermGenReturn(m, bid);
                if (gr->is_empty != is_empty) {
                    continue;
                }
                if (_PyMethodCfg_BlockViterMask(m, bid) != 0 ||
                    _PyMethodCfg_BlockLeaseMask(m, bid) != 0)
                {
                    continue;
                }
                JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, bid));
                _PyJitRef v = gr->value;
                if (v == _PyJIT_NO_REF || v >= sp.n) {
                    continue;
                }
                const _PyJitIns *vi = &sp.ins[v];
                int is_pure_const = (vi->op == _PyJIT_OP_core_Const &&
                                     vi->own == _PyJIT_OWN_NONE &&
                                     vi->rep == _PyJIT_REP_WORD);
                if (count == 0) {
                    first_word = gr->word;
                    if (is_pure_const) {
                        common_imm = vi->imm;
                        common_field = vi->field;
                    }
                    else {
                        all_same_const = 0;
                    }
                }
                else if (all_same_const) {
                    if (!is_pure_const ||
                        vi->imm != common_imm || vi->field != common_field)
                    {
                        all_same_const = 0;
                    }
                }
                count++;
            }
            if (is_cold ? (count < 2)
                        : (count < 4 && !(count >= 3 && m->nwords >= 64)))
            {
                continue;
            }
            if (!all_same_const && m->plan.max_tpl_slots >= MJ_EBB_MAX_TPL) {
                continue;
            }
            uint16_t ret_slot = 0;
            if (!all_same_const) {
                ret_slot = (uint16_t)m->plan.max_tpl_slots;
                m->plan.max_tpl_slots++;
            }
            JitBlockId shared_bid = _PyMethodCfg_AddBlock(m, -1, (uint8_t)is_cold);
            if (!jit_block_is_valid(shared_bid)) {
                return -1;
            }
            MJBlockEmit sbe;
            _PyMethodJit_BeInit(&sbe, m, shared_bid.v, first_word,
                                MJ_FRAME_IP_PUBLISHED, NULL);
            _PyJitRef sval;
            if (all_same_const) {
                sval = _PyMethodJit_BeConstOrigin(
                    &sbe, _PyJIT_REP_WORD, common_imm,
                    (common_field == (uint16_t)MJ_CONST_IMMORTAL)
                        ? MJ_CONST_IMMORTAL
                        : (common_field == (uint16_t)MJ_CONST_PINNED
                               ? MJ_CONST_PINNED : MJ_CONST_IMMEDIATE));
            }
            else {
                sval = _PyMethodJit_BeLoadTpl(&sbe, jit_tpl_slot((uint16_t)(ret_slot)), _PyJIT_REP_WORD);
            }
            if (m->failed) {
                return -1;
            }
            MJTermGenReturn gr_spec = {
                .word = first_word,
                .value = sval,
                .is_empty = is_empty,
            };
            _PyMethodCfg_SetGenReturn(m, shared_bid, &gr_spec);

            for (uint32_t bi = 0; bi < nb; bi++) {
                JitBlockId bid = jit_block_id((int32_t)bi);
                if (_PyMethodCfg_TermKind(m, bid) != MJ_TERM_GEN_RETURN ||
                    _PyMethodCfg_IsCold(m, bid) != is_cold)
                {
                    continue;
                }
                MJTermGenReturn gr = *_PyMethodCfg_TermGenReturn(m, bid);
                if (gr.is_empty != is_empty) {
                    continue;
                }
                if (_PyMethodCfg_BlockViterMask(m, bid) != 0 ||
                    _PyMethodCfg_BlockLeaseMask(m, bid) != 0)
                {
                    continue;
                }
                _PyJitRef v = gr.value;
                if (v == _PyJIT_NO_REF ||
                    v >= _PyJitIR_NIns(_PyMethodCfg_BlockIR(m, bid)))
                {
                    continue;
                }
                if (!all_same_const) {
                    MJBlockEmit bbe;
                    _PyMethodJit_BeInit(&bbe, m, (int32_t)bi,
                                        gr.word,
                                        MJ_FRAME_IP_PUBLISHED, NULL);
                    _PyMethodJit_BeStoreTpl(&bbe, jit_tpl_slot((uint16_t)(ret_slot)), v);
                    if (m->failed) {
                        return -1;
                    }
                }
                _PyMethodCfg_SetJump(m, bid, shared_bid);
            }
        }
    }
    return 0;
}

typedef struct {
    int32_t bid;
    int16_t p0;
    int16_t p1;
    uint8_t is_cold;
} MJRetEmptyDeliver;

static int
mj_match_deliver_store_ops(const MJMethod *m, JitBlockId store_bid,
                           uint32_t start_k, int16_t *out_p0, int16_t *out_p1)
{
    if (_PyMethodCfg_TermKind(m, store_bid) != MJ_TERM_EXIT_DISPATCH) {
        return 0;
    }
    const MJTermDispatch *dp = _PyMethodCfg_TermDispatch(m, store_bid);
    JitInsSpan ssp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, store_bid));
    if (dp->fast_call || dp->leaf_call || dp->entry_zero ||
        dp->frame >= ssp.n || dp->pc >= ssp.n)
    {
        return 0;
    }
    int16_t p0 = -1, p1 = -1;
    int saw_write = 0, saw_close = 0, saw_ret_pc = 0;
    for (uint32_t k = start_k; k < ssp.n; k++) {
        const _PyJitIns *ins = &ssp.ins[k];
        switch (ins->op) {
            case _PyJIT_OP_tpl_Load:
                if (ins->imm < 0 || ins->imm >= MJ_EBB_MAX_TPL) {
                    return 0;
                }
                if (ins->rep == _PyJIT_REP_PTR) {
                    if (p0 >= 0 && p0 != (int16_t)ins->imm) {
                        return 0;
                    }
                    p0 = (int16_t)ins->imm;
                }
                else if (ins->rep == _PyJIT_REP_WORD) {
                    if (p1 >= 0 && p1 != (int16_t)ins->imm) {
                        return 0;
                    }
                    p1 = (int16_t)ins->imm;
                }
                else {
                    return 0;
                }
                break;
            case _PyJIT_OP_frame_LoadHdr:
                if (ins->field == _PyJIT_FIELD_Frame_return_pc) {
                    saw_ret_pc = 1;
                }
                else if (ins->field != _PyJIT_FIELD_Frame_return_slot) {
                    return 0;
                }
                break;
            case _PyJIT_OP_frame_LoadSlot:
                break;
            case _PyJIT_OP_frame_WriteSlot:
                saw_write = 1;
                break;
            case _PyJIT_OP_own_Close:
                saw_close = 1;
                break;
            case _PyJIT_OP_core_Const:
            case _PyJIT_OP_core_Thread:
                break;
            default:
                return 0;
        }
    }
    if (!saw_write || !saw_close || !saw_ret_pc ||
        p0 < 0 || p1 < 0 || p0 == p1 ||
        ssp.ins[dp->frame].op != _PyJIT_OP_tpl_Load ||
        ssp.ins[dp->frame].imm != p0)
    {
        return 0;
    }
    *out_p0 = p0;
    *out_p1 = p1;
    return 1;
}

static int
mj_match_return_empty_deliver(const MJMethod *m, const uint8_t *is_ext_entry,
                              JitBlockId bid, MJRetEmptyDeliver *out)
{
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    if ((uint32_t)bid.v >= nb || is_ext_entry[bid.v]) {
        return 0;
    }
    if (_PyMethodCfg_BlockViterMask(m, bid) != 0 ||
        _PyMethodCfg_BlockLeaseMask(m, bid) != 0 ||
        _PyMethodCfg_HasBodyGate(m, bid) ||
        _PyMethodCfg_FastT2Bid(m, bid).v >= 0 ||
        _PyMethodCfg_FastDrainAfter(m, bid))
    {
        return 0;
    }
    MJFastRetInfo fr = _PyMethodCfg_FastRet(m, bid);
    if (fr.kind > 1) {
        return 0;
    }
    MJTermKind term = _PyMethodCfg_TermKind(m, bid);
    if (_PyMethodCfg_NumGuards(m, bid) != 1) {
        return 0;
    }
    MJTarget gt = _PyMethodCfg_GuardTargetEx(m, bid, 0);
    if (!mj_target_is_block(gt)) {
        return 0;
    }
    JitBlockId drain_bid = mj_target_block(gt);
    if (!jit_block_is_valid(drain_bid) || (uint32_t)drain_bid.v >= nb ||
        is_ext_entry[drain_bid.v] || jit_block_eq(bid, drain_bid) ||
        _PyMethodCfg_BlockViterMask(m, drain_bid) != 0 ||
        _PyMethodCfg_BlockLeaseMask(m, drain_bid) != 0 ||
        _PyMethodCfg_HasBodyGate(m, drain_bid) ||
        _PyMethodCfg_FastRet(m, drain_bid).kind != 0 ||
        _PyMethodCfg_FastT2Bid(m, drain_bid).v >= 0 ||
        _PyMethodCfg_NumGuards(m, drain_bid) != 0)
    {
        return 0;
    }

    /* Check FinalizersPending prefix in bid up to (and including) core.Guard. */
    JitInsSpan bsp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, bid));
    uint32_t guard_k = UINT32_MAX;
    int saw_eb = 0;
    for (uint32_t k = 0; k < bsp.n; k++) {
        const _PyJitIns *ins = &bsp.ins[k];
        if (ins->op == _PyJIT_OP_core_Guard) {
            guard_k = k;
            break;
        }
        switch (ins->op) {
            case _PyJIT_OP_core_Thread:
            case _PyJIT_OP_core_Const:
            case _PyJIT_OP_arith_And:
            case _PyJIT_OP_arith_Eq:
            case _PyJIT_OP_arith_Ne:
                break;
            case _PyJIT_OP_thread_Load:
                if (ins->field != _PyJIT_FIELD_Thread_eval_breaker) {
                    return 0;
                }
                saw_eb = 1;
                break;
            default:
                return 0;
        }
    }
    if (!saw_eb || guard_k == UINT32_MAX) {
        return 0;
    }

    int16_t p0 = -1, p1 = -1;
    if (term == MJ_TERM_EXIT_DISPATCH) {
        /* Merged single-block ^Deliver + ^Store (standard post-expand shape):
         * bid finishes with frame.Deliver(tpl[p0], tpl[p1]) + dispatch, and
         * drain_bid drains finalizers and runs the matching Deliver+dispatch. */
        if (!mj_match_deliver_store_ops(m, bid, guard_k + 1, &p0, &p1)) {
            return 0;
        }
        JitInsSpan dsp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, drain_bid));
        uint32_t drain_k = UINT32_MAX;
        for (uint32_t k = 0; k < dsp.n; k++) {
            uint16_t op = dsp.ins[k].op;
            if (op == _PyJIT_OP_frame_DrainFinalizers) {
                drain_k = k;
                break;
            }
            if (op != _PyJIT_OP_core_Thread) {
                return 0;
            }
        }
        if (drain_k == UINT32_MAX) {
            return 0;
        }
        int16_t dp0 = -1, dp1 = -1;
        if (_PyMethodCfg_TermKind(m, drain_bid) == MJ_TERM_EXIT_DISPATCH) {
            if (!mj_match_deliver_store_ops(m, drain_bid, drain_k + 1,
                                            &dp0, &dp1) ||
                dp0 != p0 || dp1 != p1)
            {
                return 0;
            }
        }
        else {
            return 0;
        }
    }
    else if (term == MJ_TERM_JUMP && guard_k + 1 == bsp.n) {
        /* Split ^Deliver -> ^Store shape with ^Drain -> ^Store. */
        JitBlockId store_bid = _PyMethodCfg_Succ(m, bid, 0);
        if (!jit_block_is_valid(store_bid) || (uint32_t)store_bid.v >= nb ||
            is_ext_entry[store_bid.v] || jit_block_eq(bid, store_bid) ||
            jit_block_eq(drain_bid, store_bid) ||
            _PyMethodCfg_BlockViterMask(m, store_bid) != 0 ||
            _PyMethodCfg_BlockLeaseMask(m, store_bid) != 0 ||
            _PyMethodCfg_HasBodyGate(m, store_bid) ||
            _PyMethodCfg_FastRet(m, store_bid).kind != 0 ||
            _PyMethodCfg_FastT2Bid(m, store_bid).v >= 0 ||
            _PyMethodCfg_NumGuards(m, store_bid) != 0 ||
            _PyMethodCfg_TermKind(m, drain_bid) != MJ_TERM_JUMP ||
            !jit_block_eq(_PyMethodCfg_Succ(m, drain_bid, 0), store_bid))
        {
            return 0;
        }
        JitInsSpan dsp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, drain_bid));
        int saw_drain = 0;
        for (uint32_t k = 0; k < dsp.n; k++) {
            uint16_t op = dsp.ins[k].op;
            if (op == _PyJIT_OP_frame_DrainFinalizers) {
                saw_drain = 1;
            }
            else if (op != _PyJIT_OP_core_Thread) {
                return 0;
            }
        }
        if (!saw_drain ||
            !mj_match_deliver_store_ops(m, store_bid, 0, &p0, &p1))
        {
            return 0;
        }
    }
    else {
        return 0;
    }

    if (fr.kind == 1 && fr.slot0 != p1) {
        return 0;
    }
    *out = (MJRetEmptyDeliver){
        .bid = bid.v,
        .p0 = p0,
        .p1 = p1,
        .is_cold = (uint8_t)_PyMethodCfg_IsCold(m, bid),
    };
    return 1;
}

/* Factor 2+ Return.Empty ^Deliver -> (^Drain) -> ^Store tail-call return
 * epilogues into a single shared tail block.  Each fast_entry return site
 * retains its inline fast-return prologue (has_fast_ret == 1) and jumps to the
 * shared tail only when fast_mode == 0, cutting ~120-150 duplicated hot bytes
 * per extra return site with zero fast-path overhead. */
static int
mj_share_return_empty_tails(MJMethod *m)
{
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    if (nb < 4) {
        return 0;
    }
    uint8_t *is_ext_entry = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    MJRetEmptyDeliver *cands = _PyJitZone_Alloc(
        &m->zone, (size_t)nb * sizeof(MJRetEmptyDeliver));
    if (is_ext_entry == NULL || cands == NULL) {
        return -1;
    }
    memset(is_ext_entry, 0, (size_t)nb);
    for (uint32_t w = 0; w < m->nwords; w++) {
        int32_t eb = m->winfo[w].entry_block;
        if (eb >= 0 && (uint32_t)eb < nb) {
            is_ext_entry[eb] = 1;
        }
    }

    uint32_t ncands = 0;
    int any_hot = 0;
    int32_t canon_idx = -1;
    for (uint32_t bi = 0; bi < nb; bi++) {
        MJRetEmptyDeliver info;
        if (!mj_match_return_empty_deliver(
                m, is_ext_entry, jit_block_id((int32_t)bi), &info))
        {
            continue;
        }
        if (!info.is_cold) {
            if (!any_hot) {
                canon_idx = (int32_t)ncands;
            }
            any_hot = 1;
        }
        else if (canon_idx < 0) {
            canon_idx = (int32_t)ncands;
        }
        cands[ncands++] = info;
    }
    if (ncands < 2 || canon_idx < 0) {
        return 0;
    }

    MJRetEmptyDeliver canon = cands[canon_idx];
    uint8_t tail_cold = any_hot ? 0 : 1;
    JitBlockId canon_bid = jit_block_id(canon.bid);
    JitBlockId shared_tail = _PyMethodCfg_AddBlock(m, -1, tail_cold);
    if (!jit_block_is_valid(shared_tail)) {
        return -1;
    }
    if (_PyMethodCfg_MoveBodyTo(m, canon_bid, shared_tail) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(m, canon_bid, shared_tail);

    for (uint32_t ci = 0; ci < ncands; ci++) {
        if ((int32_t)ci == canon_idx) {
            continue;
        }
        JitBlockId bid = jit_block_id(cands[ci].bid);
        _PyMethodCfg_TruncateGuards(m, bid, 0);
        if (cands[ci].p0 != canon.p0 || cands[ci].p1 != canon.p1) {
            MJBlockEmit bbe;
            _PyMethodJit_BeInit(&bbe, m, bid.v, 0, MJ_FRAME_RETIRED, NULL);
            _PyJitRef dc = _PyMethodJit_BeLoadTpl(
                &bbe, jit_tpl_slot((uint16_t)cands[ci].p0), _PyJIT_REP_PTR);
            _PyJitRef dv = _PyMethodJit_BeLoadTpl(
                &bbe, jit_tpl_slot((uint16_t)cands[ci].p1), _PyJIT_REP_WORD);
            _PyMethodJit_BeStoreTpl(
                &bbe, jit_tpl_slot((uint16_t)canon.p0), dc);
            _PyMethodJit_BeStoreTpl(
                &bbe, jit_tpl_slot((uint16_t)canon.p1), dv);
            if (m->failed) {
                return -1;
            }
        }
        _PyMethodCfg_SetJump(m, bid, shared_tail);
    }
    return 0;
}

/* Return 1 when the loop spanning [hdr_w, loop_end) is statically unviable
 * for Trace-JIT admission (matching score_loop_pre_admission in trace/policy.c). */
static int
mj_osr_loop_is_unviable(const MJMethod *m, uint32_t hdr_w, uint32_t back_w)
{
    if (_PyJitOsr_BackedgeIsPermanentlyBlacklisted(m->exec, back_w)) {
        return 1;
    }
    if (hdr_w >= back_w || back_w >= m->nwords) {
        return 0;
    }
    uint32_t loop_end = back_w;
    uint32_t n_backedges = 0;
    for (uint32_t bj = 0; bj < _PyMethodCfg_NumBlocks(m); bj++) {
        JitBlockId bjid = jit_block_id((int32_t)bj);
        if (_PyMethodCfg_TermKind(m, bjid) != MJ_TERM_JUMP_WARM) {
            continue;
        }
        const MJTermJumpWarm *jw = _PyMethodCfg_TermJumpWarm(m, bjid);
        if (jw->target != hdr_w) {
            continue;
        }
        n_backedges++;
        if (jw->word > loop_end && jw->word < m->nwords) {
            loop_end = jw->word;
        }
    }
    if (loop_end - hdr_w > 128u) {
        return 1;
    }
    uint32_t n_branches = 0;
    for (uint32_t u = hdr_w; u < loop_end; u++) {
        if (!m->winfo[u].is_head) {
            continue;
        }
        if (m->winfo[u].buf_set2d_w != UINT32_MAX ||
            m->winfo[u].buf_get2d_w != UINT32_MAX ||
            m->winfo[u].buf_lease_end_w != UINT32_MAX ||
            m->winfo[u].buf_2d_opt)
        {
            return 1;
        }
        uint16_t h = m->winfo[u].handler;
        int fam = _PyIR_HandlerFamily[h];
        if (fam == IR_FAMILY_BranchTruth ||
            fam == IR_FAMILY_BranchNone ||
            fam == IR_FAMILY_TestBranch)
        {
            n_branches++;
        }
    }
    return (n_branches > 10u || (n_backedges >= 4u && n_branches >= 5u));
}

/* In default heat-gated trace mode (_PyTRACE_ON), convert statically
 * trace-unviable or permanently-blacklisted Tier-2 MJ_TERM_JUMP_WARM sites
 * into a lightweight eval_breaker periodic poll guard + MJ_TERM_JUMP and
 * compact unit->sites.
 *
 * Two-pass design (L3):
 *   Pass 1 (read-only on unmodified CFG): decide uniformly per loop/site which
 *           backedges are elided so eliding backedge #1 never changes the
 *           surviving backedge count seen by backedge #2 on multi-backedge
 *           dispatch loops.
 *   Pass 2: rewrite all decided MJ_TERM_JUMP_WARM blocks and compact sites. */
static int
mj_elide_dead_osr_sites(MJEmitCtx *ec)
{
    MJMethod *m = ec->m;
    if (m->plan.nsites > 0) {
        m->plan.had_osr_sites = 1;
    }
    if (m->tier != MJ_TIER_OPT || m->plan.nsites == 0 || m->unit == NULL ||
        m->unit->sites == NULL)
    {
        return 0;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (interp == NULL ||
        interp->ceval.jit_config.trace_mode != _PyTRACE_ON ||
        !_PyJitOsr_HeatGateEnabled(interp))
    {
        return 0;
    }

    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    uint8_t *elide_blk = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint8_t *site_blocked = _PyJitZone_Alloc(&m->zone, (size_t)m->plan.nsites);
    if (elide_blk == NULL || site_blocked == NULL) {
        return -1;
    }
    memset(elide_blk, 0, (size_t)nb);
    memset(site_blocked, 0, (size_t)m->plan.nsites);

    /* Pass 1: read-only loop-wide decision on the unmodified CFG. */
    int any_cand = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (_PyMethodCfg_TermKind(m, bid) != MJ_TERM_JUMP_WARM) {
            continue;
        }
        JitBlockId succ0 = _PyMethodCfg_Succ(m, bid, 0);
        if (!jit_block_is_valid(succ0)) {
            continue;
        }
        MJTermJumpWarm jw = *_PyMethodCfg_TermJumpWarm(m, bid);
        uint32_t sidx = jw.site_idx;
        if (sidx >= m->plan.nsites) {
            continue;
        }
        uint32_t back_w = jw.word;
        uint32_t hdr_w = jw.target;
        if (_PyJitOsr_BackedgeHasActiveTrace(m->exec, back_w) ||
            !mj_osr_loop_is_unviable(m, hdr_w, back_w) ||
            _PyMethodCfg_NumGuards(m, bid) >= MJ_MAX_BLOCK_GUARDS)
        {
            site_blocked[sidx] = 1;
            continue;
        }
        elide_blk[bi] = 1;
        any_cand = 1;
    }
    if (!any_cand) {
        return 0;
    }

    uint8_t *elide_site = _PyJitZone_Alloc(&m->zone, (size_t)m->plan.nsites);
    uint8_t *elided_jw = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    if (elide_site == NULL || elided_jw == NULL) {
        return -1;
    }
    memset(elide_site, 0, (size_t)m->plan.nsites);
    memset(elided_jw, 0, (size_t)nb);

    /* Pass 2: rewrite all decided MJ_TERM_JUMP_WARM blocks uniformly. */
    int any_elided = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!elide_blk[bi]) {
            continue;
        }
        JitBlockId bid = jit_block_id((int32_t)bi);
        MJTermJumpWarm jw = *_PyMethodCfg_TermJumpWarm(m, bid);
        uint32_t sidx = jw.site_idx;
        if (site_blocked[sidx]) {
            continue;
        }
        JitBlockId succ0 = _PyMethodCfg_Succ(m, bid, 0);
        uint32_t back_w = jw.word;
        JitBlockId poll_bid = _PyMethodCfg_GetInterpretBlock(m, back_w);
        if (!jit_block_is_valid(poll_bid)) {
            return -1;
        }
        MJBlockEmit be;
        _PyMethodJit_BeInit(&be, m, (int32_t)bi, back_w, MJ_FRAME_LIVE, NULL);
        _PyJitRef tstate = _PyMethodJit_BeThread(&be);
        _PyJitRef eb = _PyMethodJit_BeLoadFieldCached(
            &be, tstate, JIT_FIELD(Thread_eval_breaker), _PyJIT_REP_I64, -1);
        _PyJitRef mask = _PyMethodJit_BeConst(
            &be, _PyJIT_REP_I64, (int64_t)_PY_EVAL_EVENTS_MASK);
        _PyJitRef ev = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, eb, mask);
        _PyJitRef ok = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, ev,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0));
        if (_PyMethodJit_BeEmitGuard(&be, ok, poll_bid.v) < 0 || m->failed) {
            return -1;
        }
        _PyMethodCfg_SetJump(m, bid, succ0);
        elided_jw[bi] = 1;
        elide_site[sidx] = 1;
        if (back_w < m->nwords) {
            m->winfo[back_w].site_idx = UINT32_MAX;
        }
        any_elided = 1;
    }

    if (!any_elided) {
        return 0;
    }
    ec->elided_jw_bid = elided_jw;
    ec->elided_jw_nb = nb;

    /* Compact m->unit->sites[], freeing slots for elided sites. */
    uint32_t *remap = _PyJitZone_Alloc(&m->zone, (size_t)m->plan.nsites * sizeof(uint32_t));
    if (remap == NULL) {
        return -1;
    }
    uint32_t new_nsites = 0;
    for (uint32_t k = 0; k < m->plan.nsites; k++) {
        if (elide_site[k]) {
            remap[k] = UINT32_MAX;
            if (m->unit->sites[k].slot != NULL) {
                _PyTrace_SlotFree(interp, m->unit->sites[k].slot);
                m->unit->sites[k].slot = NULL;
            }
        }
        else {
            remap[k] = new_nsites;
            if (new_nsites != k) {
                m->unit->sites[new_nsites] = m->unit->sites[k];
            }
            new_nsites++;
        }
    }
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (_PyMethodCfg_TermKind(m, bid) == MJ_TERM_JUMP_WARM) {
            MJTermJumpWarm jw = *_PyMethodCfg_TermJumpWarm(m, bid);
            if (jw.site_idx < m->plan.nsites) {
                assert(remap[jw.site_idx] != UINT32_MAX);
                _PyMethodCfg_SetJumpWarm(m, bid, _PyMethodCfg_Succ(m, bid, 0),
                                         jw.word, jw.target, remap[jw.site_idx]);
            }
        }
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        uint32_t s = m->winfo[w].site_idx;
        if (s != UINT32_MAX && s < m->plan.nsites) {
            m->winfo[w].site_idx = remap[s];
        }
    }
    m->plan.nsites = new_nsites;
    m->unit->nsites = new_nsites;
    if (new_nsites == 0) {
        PyMem_RawFree(m->unit->sites);
        m->unit->sites = NULL;
    }
    return 0;
}

static int mj_build_word_entry_plan(MJEmitCtx *ec);

static void
mj_propagate_hot_reachability(MJMethod *m, int is_baseline,
                              const uint8_t *reachable, uint8_t *hot_reach,
                              uint32_t *bfs_q)
{
    /* Hot-only BFS: any block only reachable via cold blocks becomes cold.
     * On Tier-2 units where Start.Frame jumps unconditionally to word 2,
     * word 1 (Resume.Poll) is only reached via cold external entries[1],
     * so do not seed it as hot -- except for generators/coroutines/async
     * generators, whose newly created frames enter directly at word 1. */
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    int is_gen_like = (m->code->co_flags &
                       (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) != 0;
    int skip_w1_hot = (!is_baseline && !is_gen_like && m->nwords > 2 &&
                       m->winfo[0].is_head && m->winfo[0].lowered &&
                       m->winfo[0].handler == ROP_HANDLER_Start_Frame &&
                       m->winfo[1].is_head &&
                       m->winfo[1].handler == ROP_HANDLER_Resume_Poll &&
                       _PyIR_StaticTarget(m->words, 0) == 2);
    memset(hot_reach, 0, (size_t)nb);
    uint32_t qh = 0, qt = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (w == 1 && skip_w1_hot) {
            continue;
        }
        if (m->winfo[w].is_head && m->winfo[w].lowered && m->winfo[w].entry_block >= 0) {
            uint32_t eb = (uint32_t)m->winfo[w].entry_block;
            if (!_PyMethodCfg_IsCold(m, jit_block_id((int32_t)eb)) && !hot_reach[eb]) {
                hot_reach[eb] = 1;
                bfs_q[qt++] = eb;
            }
        }
    }
    while (qh < qt) {
        uint32_t bi = bfs_q[qh++];
        JitBlockId bid = jit_block_id((int32_t)bi);
        int32_t succs[MJ_MAX_CASES];
        int ns = 0;
        _PyMethodCfg_BlockSuccs(m, bid, succs, &ns);
        for (int i = 0; i < ns; i++) {
            uint32_t s = (uint32_t)succs[i];
            if (!_PyMethodCfg_IsCold(m, jit_block_id((int32_t)s)) && !hot_reach[s]) {
                hot_reach[s] = 1;
                bfs_q[qt++] = s;
            }
        }
        uint16_t ng = _PyMethodCfg_NumGuards(m, bid);
        for (uint16_t g = 0; g < ng; g++) {
            JitBlockId gs = _PyMethodCfg_GuardTarget(m, bid, g);
            if (jit_block_is_valid(gs) &&
                !_PyMethodCfg_IsCold(m, gs) && !hot_reach[gs.v])
            {
                hot_reach[gs.v] = 1;
                bfs_q[qt++] = (uint32_t)gs.v;
            }
        }
        int32_t extra_hot[MJ_AUX_COUNT];
        (void)_PyMethodCfg_AuxEdges(m, bid, extra_hot);
        for (int i = 0; i < MJ_AUX_COUNT; i++) {
            if (i == MJ_AUX_LEAF_FB || i == MJ_AUX_DIVERT) {
                continue;
            }
            if (extra_hot[i] >= 0 &&
                !_PyMethodCfg_IsCold(m, jit_block_id(extra_hot[i])) &&
                !hot_reach[extra_hot[i]]) {
                hot_reach[extra_hot[i]] = 1;
                bfs_q[qt++] = (uint32_t)extra_hot[i];
            }
        }
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (reachable[bi] && !hot_reach[bi]) {
            _PyMethodCfg_SetCold(m, jit_block_id((int32_t)bi), 1);
        }
    }
}

static uint64_t
mj_emit_ir_epochs_fp(const MJMethod *m)
{
    uint64_t h = 0xcbf29ce484222325ULL;
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    for (uint32_t bi = 0; bi < nb; bi++) {
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, jit_block_id((int32_t)bi));
        h ^= (uint64_t)_PyJitIR_Epoch(ir);
        h *= 0x100000001b3ULL;
    }
    return h;
}

static int
mj_emit_simplify_and_order(MJEmitCtx *ec)
{
    MJMethod *m = ec->m;
    MJCompileProfile prof = _PyMethodJit_CompileProfile(m);
    int is_baseline = !prof.run_opt_cfg;
    int folded = 0;
    uint64_t post_opt_ir_fp = 0;
    uint32_t post_opt_nb = 0;
    if (is_baseline) {
        _PyMethodJit_ThreadAndDedupCFG(m);
    }
    else {
        folded = _PyMethodJit_OptimizeCFG(m);
        if (folded < 0) {
            return -1;
        }
        post_opt_nb = _PyMethodCfg_NumBlocks(m);
        post_opt_ir_fp = mj_emit_ir_epochs_fp(m);
        if (mj_elide_dead_osr_sites(ec) < 0) {
            return -1;
        }
        if (mj_fixup_jump_warm_ext_adapters(m) < 0) {
            return -1;
        }
        if (mj_lower_fast_calls_and_tuple2(m) < 0) {
            return -1;
        }
    }
    if (mj_lower_helper_terminators(m) < 0) {
        return -1;
    }
    if (mj_share_gen_return_tails(m) < 0) {
        return -1;
    }
    if (!is_baseline && mj_share_return_empty_tails(m) < 0) {
        return -1;
    }
    if (!is_baseline &&
        (_PyMethodCfg_NumBlocks(m) != post_opt_nb ||
         mj_emit_ir_epochs_fp(m) != post_opt_ir_fp))
    {
        _PyMethodAn_InvalidateKnownZero(m);
    }
    _PyMethodJit_VerifyIR(m, MJ_VERIFY_PRE_CODEGEN, NULL);

    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    uint8_t *reachable = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint8_t *hot_reach = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint32_t *bfs_q = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    uint64_t *tpl_live_in = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint64_t));
    uint64_t *tpl_live_out = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint64_t));
    uint32_t *order = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    uint8_t *placed = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    int32_t *next_in_order = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(int32_t));
    if (reachable == NULL || hot_reach == NULL || bfs_q == NULL ||
        tpl_live_in == NULL || tpl_live_out == NULL ||
        order == NULL || placed == NULL || next_in_order == NULL) {
        return -1;
    }

    mj_compute_reachability_full(m, reachable, bfs_q);
    if (!is_baseline) {
        JitConvergence tpl_conv = mj_compute_tpl_liveness(
            m, reachable, tpl_live_in, tpl_live_out);
        if (m->failed) {
            return -1;
        }
        if ((tpl_conv.converged &&
             mj_prune_dead_tpl_jump_blocks(m, reachable, tpl_live_in)) ||
            folded)
        {
            _PyMethodJit_ThreadAndDedupCFG(m);
            nb = _PyMethodCfg_NumBlocks(m);
            mj_compute_reachability_full(m, reachable, bfs_q);
            JitConvergence tpl_conv2 = mj_compute_tpl_liveness(
                m, reachable, tpl_live_in, tpl_live_out);
            if (m->failed || !tpl_conv2.converged) {
                return -1;
            }
        }
    }

    mj_propagate_hot_reachability(m, is_baseline, reachable, hot_reach, bfs_q);
    if (prof.enable_pinned) {
        _PyMethodJit_AnnotateLoops(m);
    }
    m->plan.reachable = reachable;

    memset(placed, 0, (size_t)nb);
    for (uint32_t bi = 0; bi < nb; bi++) {
        next_in_order[bi] = -1;
    }

    /* Order reachable blocks BEFORE Pass 1 so carry analysis knows exact
     * fallthrough successors: greedy hot chains in word order, then cold. */
    uint32_t nhot = 0;
    uint32_t hot_dispatch_count = 0;
    int32_t w0_entry_block =
        (m->nwords > 0 && m->winfo[0].is_head && m->winfo[0].lowered)
        ? m->winfo[0].entry_block : -1;
    for (uint32_t pass = 0; pass < 2; pass++) {
        uint32_t bi_start = (pass == 0 && w0_entry_block >= 0) ? (uint32_t)w0_entry_block : 0;
        uint32_t bi_end = (pass == 0) ? (w0_entry_block >= 0 ? (uint32_t)w0_entry_block + 1 : 0) : nb;
        for (uint32_t bi = bi_start; bi < bi_end; bi++) {
            if (!reachable[bi] ||
                _PyMethodCfg_IsCold(m, jit_block_id((int32_t)bi)) || placed[bi]) {
                continue;
            }
            int32_t cur = (int32_t)bi;
            while (cur >= 0 && reachable[cur] &&
                   !_PyMethodCfg_IsCold(m, jit_block_id(cur)) && !placed[cur])
            {
                placed[cur] = 1;
                order[nhot++] = (uint32_t)cur;
                JitBlockId cbid = jit_block_id(cur);
                MJTermKind cterm = _PyMethodCfg_TermKind(m, cbid);
                if ((cterm == MJ_TERM_EXIT_DISPATCH &&
                     !_PyMethodCfg_TermDispatch(m, cbid)->fast_call &&
                     !_PyMethodCfg_TermDispatch(m, cbid)->leaf_call) ||
                    (cterm == MJ_TERM_GEN_SUSPEND &&
                     _PyMethodCfg_TermGenSuspend(m, cbid)->state != MJ_GEN_DIRECT_CRETURN) ||
                    cterm == MJ_TERM_GEN_RETURN)
                {
                    hot_dispatch_count++;
                }
                int32_t nxt = -1;
                if (cterm == MJ_TERM_JUMP) {
                    nxt = _PyMethodCfg_Succ(m, cbid, 0).v;
                }
                else if (cterm == MJ_TERM_EXIT_DISPATCH) {
                    const MJTermDispatch *dp = _PyMethodCfg_TermDispatch(m, cbid);
                    if (dp->leaf_call) {
                        if (dp->ret1_bid >= 0 &&
                            !_PyMethodCfg_IsCold(m, jit_block_id(dp->ret1_bid)) &&
                            !placed[dp->ret1_bid]) {
                            nxt = dp->ret1_bid;
                        }
                    }
                    else if (dp->fast_call) {
                        if (dp->post_kind == MJ_FC_POST_TAIL_T2 && dp->tail_t2_bid >= 0 &&
                            !_PyMethodCfg_IsCold(m, jit_block_id(dp->tail_t2_bid)) &&
                            !placed[dp->tail_t2_bid]) {
                            nxt = dp->tail_t2_bid;
                        }
                        else if (dp->ret2_bid >= 0 &&
                                 !_PyMethodCfg_IsCold(m, jit_block_id(dp->ret2_bid)) &&
                                 !placed[dp->ret2_bid]) {
                            nxt = dp->ret2_bid;
                        }
                        else if (dp->ret1_bid >= 0 &&
                                 !_PyMethodCfg_IsCold(m, jit_block_id(dp->ret1_bid)) &&
                                 !placed[dp->ret1_bid]) {
                            nxt = dp->ret1_bid;
                        }
                    }
                }
                else if (cterm == MJ_TERM_BRANCH) {
                    int32_t s0 = _PyMethodCfg_Succ(m, cbid, 0).v;
                    int32_t s1 = _PyMethodCfg_Succ(m, cbid, 1).v;
                    if (s0 >= 0 && !_PyMethodCfg_IsCold(m, jit_block_id(s0)) && !placed[s0]) {
                        nxt = s0;
                    }
                    else if (s1 >= 0 && !_PyMethodCfg_IsCold(m, jit_block_id(s1)) && !placed[s1]) {
                        nxt = s1;
                    }
                }
                else if (cterm == MJ_TERM_CASES &&
                         _PyMethodCfg_TermCases(m, cbid)->ncases > 0)
                {
                    int32_t s0 = _PyMethodCfg_Succ(m, cbid, 0).v;
                    if (s0 >= 0 && !_PyMethodCfg_IsCold(m, jit_block_id(s0)) && !placed[s0]) {
                        nxt = s0;
                    }
                }
                cur = nxt;
            }
        }
    }
    uint32_t norder = nhot;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!reachable[bi] || placed[bi] ||
            !_PyMethodCfg_IsCold(m, jit_block_id((int32_t)bi)))
        {
            continue;
        }
        int32_t cur = (int32_t)bi;
        while (cur >= 0 && reachable[cur] && !placed[cur] &&
               _PyMethodCfg_IsCold(m, jit_block_id(cur)))
        {
            placed[cur] = 1;
            order[norder++] = (uint32_t)cur;
            JitBlockId cbid = jit_block_id(cur);
            MJTermKind cterm = _PyMethodCfg_TermKind(m, cbid);
            int32_t nxt = -1;
            if (cterm == MJ_TERM_JUMP) {
                nxt = _PyMethodCfg_Succ(m, cbid, 0).v;
            }
            else if (cterm == MJ_TERM_BRANCH) {
                int32_t s0 = _PyMethodCfg_Succ(m, cbid, 0).v;
                int32_t s1 = _PyMethodCfg_Succ(m, cbid, 1).v;
                if (s0 >= 0 && _PyMethodCfg_IsCold(m, jit_block_id(s0)) && !placed[s0]) {
                    nxt = s0;
                }
                else if (s1 >= 0 && _PyMethodCfg_IsCold(m, jit_block_id(s1)) && !placed[s1]) {
                    nxt = s1;
                }
            }
            else if (cterm == MJ_TERM_CASES &&
                     _PyMethodCfg_TermCases(m, cbid)->ncases > 0)
            {
                int32_t s0 = _PyMethodCfg_Succ(m, cbid, 0).v;
                if (s0 >= 0 && _PyMethodCfg_IsCold(m, jit_block_id(s0)) && !placed[s0]) {
                    nxt = s0;
                }
            }
            cur = nxt;
        }
    }
    for (uint32_t oi = 0; oi + 1 < nhot; oi++) {
        next_in_order[order[oi]] = (int32_t)order[oi + 1];
    }
    for (uint32_t oi = nhot; oi + 1 < norder; oi++) {
        next_in_order[order[oi]] = (int32_t)order[oi + 1];
    }

    ec->reachable = reachable;
    ec->tpl_live_in = tpl_live_in;
    ec->tpl_live_out = tpl_live_out;
    ec->order = order;
    ec->next_in_order = next_in_order;
    ec->nhot = nhot;
    ec->norder = norder;
    ec->hot_dispatch_count = hot_dispatch_count;
    ec->w0_entry_block = w0_entry_block;
    if (mj_build_word_entry_plan(ec) < 0) {
        return -1;
    }
    return 0;
}

static int
mj_is_pinned_slot(const MJMethod *m, int slot)
{
    for (int p = 0; p < m->plan.npinned_locals; p++) {
        if (m->plan.pinned_slot[p] == (uint16_t)slot) {
            return 1;
        }
    }
    return 0;
}

/* Return 1 if own.Close at `k` in block `b` may invoke a deallocator that can
 * observe or mutate Frame.slots[], trigger GC, or run Python callbacks. */
static int
mj_close_may_observe_frame(const MJMethod *m, JitBlockId bid,
                           const MJSnapBlockPlan *bp,
                           const uint8_t *blk_skip, uint32_t k)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    const _PyJitIns *ins = &sp.ins[k];
    if (ins->op != _PyJIT_OP_own_Close) {
        return 0;
    }
    if (mj_store_decision_is_skipped(mj_block_store_decision(bp, k)) ||
        (blk_skip != NULL && blk_skip[k]))
    {
        return 0;
    }
    if (!_PyJitClose_MayInvokeDealloc(ins)) {
        return 0;
    }
    if (ins->nargs != 1) {
        return 1;
    }
    _PyJitRef v = _PyJitSpan_Operands(sp, ins)[0];
    if (v >= k) {
        return 1;
    }
    const _PyJitIns *vi = &sp.ins[v];
    if (vi->op == _PyJIT_OP_core_Const) {
        if (vi->imm == 0) {
            return 0;
        }
#ifndef Py_REF_DEBUG
        if (_PyMethodOpt_InsResultIsUncounted(vi)) {
            return 0;
        }
#endif
        return 1;
    }
#ifndef Py_REF_DEBUG
    if (_PyMethodOpt_InsResultIsUncounted(vi)) {
        return 0;
    }
    int sl = -1;
    MJBlockSlotMasks sm = _PyMethodCfg_SlotMasks(m, bid);
    if (mj_is_cur_frame_slot_load(ir, vi, &sl) && sl >= 0 && sl < 64 &&
        ((sm.uncounted | sm.ints | sm.floats) & (UINT64_C(1) << sl)) != 0)
    {
        return 0;
    }
#endif
    return 1;
}

static int
mj_op_clobbers_carry(const MJMethod *m, JitBlockId bid,
                     const MJSnapBlockPlan *bp,
                     const uint8_t *blk_skip, uint32_t k,
                     int is_frame_slot)
{
    if (mj_store_decision_is_skipped(mj_block_store_decision(bp, k)) ||
        (blk_skip != NULL && blk_skip[k]))
    {
        return 0;
    }
    const _PyJitIns *ins = &_PyJitIR_Span(_PyMethodCfg_BlockIR(m, bid)).ins[k];
    if ((_PyJit_Ops[ins->op].lowering == _PyJIT_LOWER_CALL &&
         !_PyJit_OpInlineNoCall[ins->op]) ||
        _PyTrace_OpRefDebugCalls(ins->op) ||
        ins->op == _PyJIT_OP_frame_DrainFinalizers) {
        return 1;
    }
    if (ins->op == _PyJIT_OP_own_Close) {
        return is_frame_slot && mj_close_may_observe_frame(m, bid, bp, blk_skip, k);
    }
    return 0;
}

static int
mj_collect_leading_loads(const MJEmitCtx *ec, JitBlockId bid,
                         int allow_frame_slots,
                         uint8_t *lead_is_fslot, uint16_t *lead_slot,
                         uint16_t *lead_ins)
{
    const MJMethod *m = ec->m;
    const MJSnapBlockPlan *bp = mj_snap_block_plan(&ec->snap_plan, (uint32_t)bid.v);
    const uint8_t *blk_skip = (ec->ballocs != NULL) ? ec->ballocs[bid.v].skip : NULL;
    int nlead = 0;
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (!allow_frame_slots) {
        for (uint32_t k = 0; k < sp.n && nlead < MJ_MAX_CARRY_CANDS; k++) {
            const _PyJitIns *ins = &sp.ins[k];
            if (_PyJitOp_IsBlockPrelude(ins->op) ||
                ins->op == _PyJIT_OP_val_AsObject) {
                continue;
            }
            if (ins->op != _PyJIT_OP_tpl_Load) {
                break;
            }
            if (ins->imm < 0 || ins->imm >= 64) {
                continue;
            }
            uint16_t sl = (uint16_t)ins->imm;
            int dup = 0;
            for (int j = 0; j < nlead; j++) {
                if (lead_slot[j] == sl) {
                    dup = 1;
                    break;
                }
            }
            if (!dup) {
                lead_is_fslot[nlead] = 0;
                lead_slot[nlead] = sl;
                lead_ins[nlead] = (uint16_t)k;
                nlead++;
            }
        }
        return nlead;
    }

    int nfixed = (m->code != NULL) ? _PyCode_IRFixed(m->code) : MJ_DEAD_STORE_SLOTS;
    uint64_t written_tpl = 0;
    uint64_t written_fslot[2] = {0, 0};
    int fixed_fslots_clobbered = 0;
    int all_fslots_clobbered = 0;
    for (uint32_t k = 0; k < sp.n && nlead < MJ_MAX_CARRY_CANDS; k++) {
        if (mj_store_decision_is_skipped(mj_block_store_decision(bp, k)) ||
            (blk_skip != NULL && blk_skip[k]))
        {
            continue;
        }
        const _PyJitIns *ins = &sp.ins[k];
        if (mj_op_clobbers_carry(m, bid, bp, blk_skip, k, 0)) {
            break;
        }
        if (ins->op == _PyJIT_OP_own_Close) {
            if (mj_close_may_observe_frame(m, bid, bp, blk_skip, k)) {
                /* Deallocators can mutate f_locals (< nfixed), never private temps. */
                fixed_fslots_clobbered = 1;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_frame_SlotAddr ||
            (ins->op == _PyJIT_OP_obj_AddressAt &&
             ins->field == _PyJIT_FIELD_Frame_slots)) {
            all_fslots_clobbered = 1;
            continue;
        }
        if (ins->op == _PyJIT_OP_tpl_Store) {
            if (ins->imm >= 0 && ins->imm < 64) {
                written_tpl |= (1ULL << ins->imm);
            }
            continue;
        }
        int wslot = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &wslot)) {
            if (wslot >= 0 && wslot < 128) {
                written_fslot[wslot >> 6] |= (1ULL << (wslot & 63));
            }
            continue;
        }
        if (mj_ins_may_write_frame_slots(ir, ins)) {
            all_fslots_clobbered = 1;
            continue;
        }
        uint8_t is_fs = 0;
        uint16_t sl = 0;
        int rslot = -1;
        if (ins->op == _PyJIT_OP_tpl_Load) {
            if (ins->imm < 0 || ins->imm >= 64 ||
                (written_tpl & (1ULL << ins->imm))) {
                continue;
            }
            is_fs = 0;
            sl = (uint16_t)ins->imm;
        }
        else if (!all_fslots_clobbered && mj_is_cur_frame_slot_load(ir, ins, &rslot)) {
            if (rslot < 0 || rslot >= 128 ||
                (rslot < nfixed && fixed_fslots_clobbered) ||
                mj_is_pinned_slot(m, rslot) ||
                (written_fslot[rslot >> 6] & (1ULL << (rslot & 63)))) {
                continue;
            }
            is_fs = 1;
            sl = (uint16_t)rslot;
        }
        else {
            continue;
        }
        int dup = 0;
        for (int j = 0; j < nlead; j++) {
            if (lead_is_fslot[j] == is_fs && lead_slot[j] == sl) {
                dup = 1;
                break;
            }
        }
        if (!dup) {
            lead_is_fslot[nlead] = is_fs;
            lead_slot[nlead] = sl;
            lead_ins[nlead] = (uint16_t)k;
            nlead++;
        }
    }
    return nlead;
}

/* Prove that Frame.slots[fslot] is overwritten in successor block `bid` (or its
 * single unconditional jump follow-on at depth 1) before any frame-slot
 * observer, deallocating close, or read of `fslot` other than `skip_load_k`.
 * At depth 0, guards strictly in (skip_load_k, k_overwrite) are permitted
 * because the deferred carry home `{fslot, skip_load_k}` is materialized on
 * those cold exits (and in bid's divert stub if has_body_gate is set). */
static int
mj_fslot_overwritten_before_observe(const MJEmitCtx *ec, JitBlockId bid,
                                    uint32_t skip_load_k, uint16_t fslot,
                                    int depth, int check_snap_cap,
                                    uint16_t *out_snap_until,
                                    uint16_t *out_overwrite_k)
{
    const MJMethod *m = ec->m;
    if ((depth > 0 && _PyMethodCfg_HasBodyGate(m, bid)) ||
        _PyMethodCfg_FastRet(m, bid).kind != 0 ||
        _PyMethodCfg_HasAuxEdges(m, bid))
    {
        return 0;
    }
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t nsnaps = _PyJitIR_NSnaps(ir);
    uint16_t ng = _PyMethodCfg_NumGuards(m, bid);
    const MJSnapBlockPlan *bp = mj_snap_block_plan(&ec->snap_plan, (uint32_t)bid.v);
    const uint8_t *blk_skip = (ec->ballocs != NULL) ? ec->ballocs[bid.v].skip : NULL;
    int saw_guard = 0;
    uint32_t last_guard_k = 0;
    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (mj_store_decision_is_skipped(mj_block_store_decision(bp, k))) {
            int ssl = -1;
            if (mj_is_cur_frame_slot_store(ir, ins, &ssl) && ssl == (int)fslot) {
                /* snap.c already manages intra-block deferral/elision for fslot here. */
                return 0;
            }
            continue;
        }
        if (blk_skip != NULL && blk_skip[k] && k != skip_load_k) {
            int bsl = -1;
            if (mj_is_cur_frame_slot_load(ir, ins, &bsl)) {
                continue;
            }
        }
        if (ins->snap != _PyJIT_NO_SNAP) {
            if (depth > 0 || skip_load_k == UINT32_MAX || k <= skip_load_k ||
                ng != nsnaps || ins->snap >= ng)
            {
                return 0;
            }
            if (check_snap_cap &&
                _PyMethodCfg_GuardSnap(m, bid, ins->snap)->nhomes >= MJ_SNAP_MAX_HOMES)
            {
                return 0;
            }
            saw_guard = 1;
            last_guard_k = k;
        }
        if (k == skip_load_k) {
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close) {
            if (mj_close_may_observe_frame(m, bid, bp, NULL, k)) {
                return 0;
            }
            if (skip_load_k != UINT32_MAX && ins->nargs >= 1 &&
                _PyJitSpan_Operands(sp, ins)[0] == (_PyJitRef)skip_load_k)
            {
                return 0;
            }
            continue;
        }
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            if (sl == (int)fslot) {
                if (ins->snap != _PyJIT_NO_SNAP ||
                    (skip_load_k != UINT32_MAX && k <= skip_load_k))
                {
                    return 0;
                }
                if (out_snap_until != NULL) {
                    if (saw_guard) {
                        uint32_t su = (last_guard_k + 1u < sp.n)
                            ? (last_guard_k + 1u) : sp.n;
                        *out_snap_until = (uint16_t)su;
                    }
                    else {
                        *out_snap_until = 0;
                    }
                }
                if (out_overwrite_k != NULL) {
                    *out_overwrite_k = (depth == 0) ? (uint16_t)k : UINT16_MAX;
                }
                return 1;
            }
            continue;
        }
        if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
            if (sl == (int)fslot) {
                return 0;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close ||
            mj_ins_may_observe_frame(ir, ins))
        {
            return 0;
        }
    }
    if (!saw_guard && depth == 0 && _PyMethodCfg_TermKind(m, bid) == MJ_TERM_JUMP &&
        !_PyMethodCfg_FastDrainAfter(m, bid))
    {
        JitBlockId sbid = _PyMethodCfg_Succ(m, bid, 0);
        if (jit_block_is_valid(sbid) && (uint32_t)sbid.v < _PyMethodCfg_NumBlocks(m) &&
            !_PyMethodCfg_HasBodyGate(m, sbid) &&
            _PyMethodCfg_FastRet(m, sbid).kind == 0 &&
            !_PyMethodCfg_HasAuxEdges(m, sbid))
        {
            return mj_fslot_overwritten_before_observe(
                ec, sbid, UINT32_MAX, fslot, 1, check_snap_cap,
                out_snap_until, out_overwrite_k);
        }
    }
    return 0;
}

static int
mj_pred_store_starts_zero(const MJMethod *m, JitBlockId pbid,
                          const uint64_t kz_in[2],
                          const MJSnapBlockPlan *pbp, const uint8_t *pblk_skip,
                          int nfixed, uint32_t store_k, uint16_t fslot)
{
    if (kz_in == NULL || (int)fslot < nfixed || fslot >= MJ_DEAD_STORE_SLOTS) {
        return 0;
    }
    uint64_t cur_kz[2] = {kz_in[0], kz_in[1]};
    const _PyJitIR *pir = _PyMethodCfg_BlockIR(m, pbid);
    JitInsSpan psp = _PyJitIR_Span(pir);
    for (uint32_t k = 0; k < store_k; k++) {
        if (mj_store_decision_is_skipped(mj_block_store_decision(pbp, k)) ||
            (pblk_skip != NULL && pblk_skip[k]))
        {
            continue;
        }
        _PyMethodOpt_KnownZeroTransferIns(pir, &psp.ins[k], nfixed, cur_kz);
    }
    return (cur_kz[fslot >> 6] & (UINT64_C(1) << (fslot & 63))) != 0;
}

static int
mj_pred_ref_safe_after_store(const MJMethod *m, JitBlockId pbid,
                             const MJSnapBlockPlan *pbp,
                             uint32_t pk, _PyJitRef v, int saw_close_after,
                             int v_pinned, int vsl)
{
    if (!saw_close_after && !v_pinned) {
        return 1;
    }
    const _PyJitIR *pir = _PyMethodCfg_BlockIR(m, pbid);
    JitInsSpan psp = _PyJitIR_Span(pir);
    for (uint32_t ck = pk + 1; ck < psp.n; ck++) {
        if (mj_store_decision_is_skipped(mj_block_store_decision(pbp, ck))) {
            continue;
        }
        const _PyJitIns *cins = &psp.ins[ck];
        if (cins->op == _PyJIT_OP_own_Close && cins->nargs >= 1 &&
            _PyJitSpan_Operands(psp, cins)[0] == v)
        {
            return 0;
        }
        if (v_pinned) {
            int csl = -1;
            if ((mj_is_cur_frame_slot_store(pir, cins, &csl) && csl == vsl) ||
                mj_close_may_observe_frame(m, pbid, pbp, NULL, ck))
            {
                return 0;
            }
        }
    }
    return 1;
}

static int
mj_match_edge_fslot_carry(const MJEmitCtx *ec, JitBlockId bid,
                          uint16_t load_ins, uint16_t fslot, int32_t p,
                          const uint64_t (*kz_in)[2], int can_drop_in_succ,
                          uint16_t *out_store, _PyJitRef *out_src,
                          uint8_t *out_need_mem, uint8_t *out_starts_zero)
{
    *out_starts_zero = 0;
    const MJMethod *m = ec->m;
    JitBlockId pbid = jit_block_id(p);
    MJTermKind pterm = _PyMethodCfg_TermKind(m, pbid);
    if (pterm == MJ_TERM_BRANCH) {
        if (jit_block_eq(_PyMethodCfg_Succ(m, pbid, 0),
                         _PyMethodCfg_Succ(m, pbid, 1)))
        {
            return 0;
        }
    }
    else if (pterm != MJ_TERM_JUMP) {
        return 0;
    }
    int nfixed = (m->code != NULL) ? _PyCode_IRFixed(m->code) : MJ_DEAD_STORE_SLOTS;
    int b_cls = _PyJitCodegen_Class(_PyMethodCfg_BlockIR(m, bid), load_ins);
    const _PyJitIR *pir = _PyMethodCfg_BlockIR(m, pbid);
    JitInsSpan psp = _PyJitIR_Span(pir);
    const MJSnapBlockPlan *pbp = mj_snap_block_plan(&ec->snap_plan, (uint32_t)p);
    const uint8_t *pblk_skip = (ec->ballocs != NULL) ? ec->ballocs[p].skip : NULL;
    int pred_obs_after = 0;
    int saw_close_after = 0;
    for (int32_t pk = (int32_t)psp.n - 1; pk >= 0; pk--) {
        MJStoreDecision pdec = mj_block_store_decision(pbp, (uint32_t)pk);
        if (mj_store_decision_is_skipped(pdec)) {
            int psl = -1;
            if (mj_is_cur_frame_slot_store(pir, &psp.ins[pk], &psl) &&
                psl == (int)fslot)
            {
                /* snap.c already deferred/elided this store in predecessor. */
                return 0;
            }
            continue;
        }
        if (pblk_skip != NULL && pblk_skip[pk]) {
            continue;
        }
        const _PyJitIns *pins = &psp.ins[pk];
        if (mj_op_clobbers_carry(m, pbid, pbp, pblk_skip, (uint32_t)pk, 0)) {
            break;
        }
        if (pins->op == _PyJIT_OP_own_Close) {
            int obs = mj_close_may_observe_frame(m, pbid, pbp, pblk_skip, (uint32_t)pk);
            if ((int)fslot < nfixed && obs) {
                break;
            }
            if (obs) {
                pred_obs_after = 1;
            }
            saw_close_after = 1;
            continue;
        }
        if (pins->op == _PyJIT_OP_frame_SlotAddr ||
            (pins->op == _PyJIT_OP_obj_AddressAt &&
             pins->field == _PyJIT_FIELD_Frame_slots)) {
            break;
        }
        if (pins->snap != _PyJIT_NO_SNAP) {
            pred_obs_after = 1;
        }
        int wslot = -1;
        if (mj_is_cur_frame_slot_store(pir, pins, &wslot)) {
            if (wslot == (int)fslot) {
                _PyJitRef v = _PyJitSpan_Operands(psp, pins)[1];
                if (_PyJitCodegen_Class(pir, v) != b_cls) {
                    return 0;
                }
                int vsl = -1;
                int v_pinned = (v < (uint32_t)pk &&
                                mj_is_cur_frame_slot_load(pir, &psp.ins[v], &vsl) &&
                                mj_is_pinned_slot(m, vsl));
                if (!mj_pred_ref_safe_after_store(m, pbid, pbp, (uint32_t)pk,
                                                  v, saw_close_after, v_pinned, vsl))
                {
                    return 0;
                }
                *out_store = (uint16_t)pk;
                *out_src = v;
                int branch_other_ok = 0;
                if (pterm == MJ_TERM_BRANCH) {
                    int32_t ps0 = _PyMethodCfg_Succ(m, pbid, 0).v;
                    int32_t ps1 = _PyMethodCfg_Succ(m, pbid, 1).v;
                    int32_t ob = (ps0 == bid.v) ? ps1 : ps0;
                    if (ob >= 0 && (uint32_t)ob < _PyMethodCfg_NumBlocks(m)) {
                        branch_other_ok = mj_fslot_overwritten_before_observe(
                            ec, jit_block_id(ob), UINT32_MAX, fslot,
                            1, 0, NULL, NULL);
                    }
                }
                int can_drop_mem = (can_drop_in_succ &&
                                    (pterm == MJ_TERM_JUMP || branch_other_ok) &&
                                    !_PyMethodCfg_FastDrainAfter(m, pbid) &&
                                    !pred_obs_after &&
                                    !mj_store_decision_is_commit(pdec) &&
                                    (int)fslot >= nfixed &&
                                    fslot < MJ_DEAD_STORE_SLOTS &&
                                    !mj_is_pinned_slot(m, (int)fslot));
                *out_need_mem = can_drop_mem ? 0 : 1;
                if (can_drop_mem && kz_in != NULL) {
                    *out_starts_zero = (uint8_t)mj_pred_store_starts_zero(
                        m, pbid, kz_in[p], pbp, pblk_skip, nfixed,
                        (uint32_t)pk, fslot);
                }
                return 1;
            }
            continue;
        }
        if (mj_ins_may_write_frame_slots(pir, pins)) {
            break;
        }
        int rslot = -1;
        if (mj_is_cur_frame_slot_load(pir, pins, &rslot)) {
            if (rslot == (int)fslot) {
                _PyJitRef v = (_PyJitRef)pk;
                if (_PyJitCodegen_Class(pir, v) != b_cls) {
                    return 0;
                }
                if (!mj_pred_ref_safe_after_store(m, pbid, pbp, (uint32_t)pk,
                                                  v, saw_close_after, 0, -1))
                {
                    return 0;
                }
                *out_store = UINT16_MAX;
                *out_src = v;
                *out_need_mem = 1;
                return 1;
            }
            continue;
        }
        if (pins->op == _PyJIT_OP_own_Close ||
            mj_ins_may_observe_frame(pir, pins))
        {
            pred_obs_after = 1;
        }
    }
    return 0;
}

static int
mj_match_edge_carry(const MJEmitCtx *ec, JitBlockId bid, uint16_t load_ins,
                    uint8_t is_fslot, uint16_t sl, int32_t p, int8_t pcase,
                    const uint64_t (*kz_in)[2], int can_drop_in_succ,
                    uint16_t *out_store, _PyJitRef *out_src,
                    uint8_t *out_need_mem, uint8_t *out_is_second,
                    uint8_t *out_starts_zero)
{
    *out_is_second = 0;
    *out_starts_zero = 0;
    if (is_fslot) {
        if (pcase >= 0) {
            return 0;
        }
        return mj_match_edge_fslot_carry(ec, bid, load_ins, sl, p,
                                         kz_in, can_drop_in_succ,
                                         out_store, out_src, out_need_mem,
                                         out_starts_zero);
    }
    const MJMethod *m = ec->m;
    JitBlockId pbid = jit_block_id(p);
    int b_cls = _PyJitCodegen_Class(_PyMethodCfg_BlockIR(m, bid), load_ins);
    int dst_live = mj_tpl_live_after_ins(m, bid, load_ins, sl,
                                         ec->tpl_live_in, ec->tpl_live_out);
    MJTermKind pterm = _PyMethodCfg_TermKind(m, pbid);
    if (pcase >= 0) {
        if (pterm != MJ_TERM_CASES) {
            return 0;
        }
        const MJTermCases *pcs = _PyMethodCfg_TermCases(m, pbid);
        const _PyJitOpInfo *info = &_PyJit_Ops[pcs->call_op];
        const _PyTraceCOutcome *o = &info->outcomes[pcase];
        if (pcs->drain_after && sig_has_fpr_ret(&info->csig)) {
            return 0;
        }
        if (pcs->payload_slot[pcase] == (int16_t)sl) {
            if (o->payload == _PyTRACE_PART_NONE) {
                return 0;
            }
            int p_cls = (info->cases[pcase] == _PyJIT_REP_F64) ? _PyJIT_FPR : _PyJIT_GPR;
            if (p_cls != b_cls) {
                return 0;
            }
            *out_store = UINT16_MAX;
            *out_src = _PyJIT_NO_REF;
            *out_need_mem = (uint8_t)dst_live;
            *out_is_second = 0;
            return 1;
        }
        if (pcs->second_slot[pcase] == (int16_t)sl) {
            JitInsSpan psp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, pbid));
            _PyJitRef out_ref = pcs->call_out_slot;
            if (b_cls != _PyJIT_GPR ||
                info->out != _PyTRACE_OUT_SLOT ||
                pcs->call_nargs == 0 ||
                out_ref == _PyJIT_NO_REF ||
                pcs->call_args[pcs->call_nargs - 1] != out_ref ||
                out_ref >= psp.n ||
                psp.ins[out_ref].op != _PyJIT_OP_core_Slot)
            {
                return 0;
            }
            *out_store = UINT16_MAX;
            *out_src = _PyJIT_NO_REF;
            *out_need_mem = (uint8_t)dst_live;
            *out_is_second = 1;
            return 1;
        }
        return 0;
    }

    int32_t other = -1;
    if (pterm == MJ_TERM_BRANCH) {
        int32_t ps0 = _PyMethodCfg_Succ(m, pbid, 0).v;
        int32_t ps1 = _PyMethodCfg_Succ(m, pbid, 1).v;
        if (ps0 == ps1) {
            return 0;
        }
        other = (ps0 == bid.v) ? ps1 : ps0;
    }
    else if (pterm != MJ_TERM_JUMP) {
        return 0;
    }
    const _PyJitIR *pir = _PyMethodCfg_BlockIR(m, pbid);
    JitInsSpan psp = _PyJitIR_Span(pir);
    const MJSnapBlockPlan *pbp = mj_snap_block_plan(&ec->snap_plan, (uint32_t)p);
    for (int32_t pk = (int32_t)psp.n - 1; pk >= 0; pk--) {
        const _PyJitIns *pins = &psp.ins[pk];
        if (mj_op_clobbers_carry(m, pbid, pbp, NULL, (uint32_t)pk, 0)) {
            break;
        }
        if (pins->op != _PyJIT_OP_tpl_Store || pins->imm != sl) {
            continue;
        }
        _PyJitRef v = _PyJitSpan_Operands(psp, pins)[0];
        if (_PyJitCodegen_Class(pir, v) != b_cls) {
            return 0;
        }
        int need_mem = dst_live;
        if (!need_mem && other >= 0 && (ec->tpl_live_in[other] & (1ULL << sl))) {
            need_mem = 1;
        }
        for (uint32_t gk = (uint32_t)pk + 1; !need_mem && gk < psp.n; gk++) {
            if (psp.ins[gk].snap != _PyJIT_NO_SNAP) {
                int32_t gt = _PyMethodCfg_GuardTarget(m, pbid, psp.ins[gk].snap).v;
                if (gt >= 0 && (ec->tpl_live_in[gt] & (1ULL << sl))) {
                    need_mem = 1;
                }
            }
        }
        *out_store = (uint16_t)pk;
        *out_src = v;
        *out_need_mem = (uint8_t)need_mem;
        return 1;
    }
    return 0;
}

static void
mj_plan_block_carry(MJEmitCtx *ec, uint32_t bi, const int32_t *preds,
                    const int8_t *pcases, uint8_t npreds, uint8_t split_entry,
                    const uint64_t (**kz_in_p)[2], int *kz_done)
{
    JitBlockId bid = jit_block_id((int32_t)bi);
    int any_cases = 0;
    for (uint8_t e = 0; e < npreds; e++) {
        if (pcases[e] >= 0) {
            any_cases = 1;
            break;
        }
    }
    uint8_t lead_is_fslot[MJ_MAX_CARRY_CANDS];
    uint16_t lead_slot[MJ_MAX_CARRY_CANDS];
    uint16_t lead_ins[MJ_MAX_CARRY_CANDS];
    int nlead = mj_collect_leading_loads(ec, bid, !any_cases,
                                         lead_is_fslot, lead_slot, lead_ins);
    if (nlead == 0) {
        return;
    }

    uint8_t max_carry = any_cases ? (MJ_MAX_CARRY < 2 ? MJ_MAX_CARRY : 2) : MJ_MAX_CARRY;

    MJCarry *cy = &ec->carries[bi];
    int nfixed = (ec->m->code != NULL) ? _PyCode_IRFixed(ec->m->code) : MJ_DEAD_STORE_SLOTS;
    for (int j = 0; j < nlead && cy->ncarry < max_carry; j++) {
        uint8_t is_fs = lead_is_fslot[j];
        uint16_t sl = lead_slot[j];
        uint16_t snap_until = 0;
        uint16_t overwrite_k = UINT16_MAX;
        int can_drop_in_succ = 0;
        if (is_fs && (int)sl >= nfixed && sl < MJ_DEAD_STORE_SLOTS &&
            !mj_is_pinned_slot(ec->m, (int)sl))
        {
            can_drop_in_succ = mj_fslot_overwritten_before_observe(
                ec, bid, (uint32_t)lead_ins[j], sl, 0, 1,
                &snap_until, &overwrite_k);
        }
        if (can_drop_in_succ && !(*kz_done) && ec->m->code != NULL) {
            *kz_done = 1;
            const _PyCodeIR *cir = _PyCode_IR(ec->m->code);
            int nslots = (cir != NULL) ? (int)cir->nslots : 0;
            if (nslots > MJ_DEAD_STORE_SLOTS) {
                nslots = MJ_DEAD_STORE_SLOTS;
            }
            if (nfixed >= 0 && nfixed < nslots) {
                *kz_in_p = _PyMethodAn_KnownZeroMethod(
                    ec->m, ec->reachable, _PyMethodCfg_NumBlocks(ec->m),
                    ec->w0_entry_block, nfixed, nslots);
            }
        }
        uint16_t stores[MJ_MAX_PHI_PREDS];
        _PyJitRef srcs[MJ_MAX_PHI_PREDS];
        uint8_t nmems[MJ_MAX_PHI_PREDS];
        uint8_t is_secs[MJ_MAX_PHI_PREDS];
        uint8_t szero[MJ_MAX_PHI_PREDS];
        int all_ok = 1;
        int any_drop = 0;
        for (uint8_t e = 0; e < npreds; e++) {
            if (!mj_match_edge_carry(ec, bid, lead_ins[j], is_fs, sl,
                                     preds[e], pcases[e], *kz_in_p,
                                     can_drop_in_succ,
                                     &stores[e], &srcs[e], &nmems[e],
                                     &is_secs[e], &szero[e]))
            {
                all_ok = 0;
                break;
            }
            if (!nmems[e]) {
                any_drop = 1;
            }
        }
        if (!all_ok) {
            continue;
        }
        uint8_t idx = cy->ncarry++;
        cy->npreds = npreds;
        cy->split_entry = split_entry;
        cy->carry_label = -1;
        cy->is_frame_slot[idx] = is_fs;
        cy->has_deferred_mem[idx] = (uint8_t)(is_fs && any_drop);
        cy->tpl_slot[idx] = sl;
        cy->load_ins[idx] = lead_ins[j];
        cy->snap_until[idx] = (is_fs && any_drop) ? snap_until : 0;
        cy->overwrite_ins[idx] = (is_fs && any_drop) ? overwrite_k : UINT16_MAX;
        cy->skip_clear_ins[idx] = UINT16_MAX;
        for (uint8_t e = 0; e < npreds; e++) {
            cy->edges[e].pred = preds[e];
            cy->edges[e].pred_case = pcases[e];
            cy->edges[e].store_ins[idx] = stores[e];
            cy->edges[e].src_ref[idx] = srcs[e];
            cy->edges[e].need_mem[idx] = nmems[e];
            cy->edges[e].is_second[idx] = is_secs[e];
            cy->edges[e].starts_zero[idx] = szero[e];
        }
    }
}

typedef struct {
    int32_t pred[MJ_MAX_PHI_PREDS];
    int8_t pcase[MJ_MAX_PHI_PREDS];
    uint8_t n;
    uint8_t overflow;
} MJPredList;

static void
mj_pred_list_add(MJPredList *pl, int32_t pred, int8_t pcase)
{
    if (pl->overflow || pl->n >= MJ_MAX_PHI_PREDS) {
        pl->overflow = 1;
        return;
    }
    pl->pred[pl->n] = pred;
    pl->pcase[pl->n] = pcase;
    pl->n++;
}

static void mj_allocate_pinned_budget(MJEmitCtx *ec);

static int
mj_ref_is_consumed_in_block(const MJMethod *m, JitBlockId bid, _PyJitRef ref)
{
    if (mj_ref_used_by_term(m, bid, ref)) {
        return 1;
    }
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    for (uint32_t k = (uint32_t)ref + 1; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->keeper == ref) {
            return 1;
        }
        const _PyJitRef *args = _PyJitSpan_Operands(sp, ins);
        int used = 0;
        for (int i = 0; i < ins->nargs; i++) {
            if (args[i] == ref) {
                used = 1;
                break;
            }
        }
        if (!used) {
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close) {
            return 1;
        }
        if (_PyJitOp_IsFieldOp(ins->op) && _PyJitOp_IsStore(ins->op) &&
            ins->field < _PyJIT_FIELD_COUNT &&
            (_PyJit_Fields[ins->field].owned ||
             ins->field == _PyJIT_FIELD_Object_type) &&
            ins->nargs >= 2 && args[ins->nargs - 1] == ref)
        {
            return 1;
        }
        if (ins->op == _PyJIT_OP_mem_Store64 && ins->nargs >= 2 &&
            args[1] == ref && _PyJitIR_Spends(ir, k, 1))
        {
            return 1;
        }
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        if (info->spends != 0) {
            for (int i = 0; i < ins->nargs; i++) {
                if ((info->spends & (1u << i)) != 0 && args[i] == ref) {
                    return 1;
                }
            }
        }
    }
    return 0;
}

static void
mj_forward_safe_temp_loads_block(MJEmitCtx *ec, uint32_t bi, int nfixed)
{
    MJMethod *m = ec->m;
    JitBlockId bid = jit_block_id((int32_t)bi);
    _PyJitIR *ir = _PyMethodCfg_BlockIRMut(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t nins = sp.n;
    if (nins < 3) {
        return;
    }
    int has_close = 0;
    for (uint32_t k = 0; k < nins; k++) {
        if (sp.ins[k].op == _PyJIT_OP_own_Close &&
            !_PyJitClose_MayInvokeDealloc(&sp.ins[k]))
        {
            has_close = 1;
            break;
        }
    }
    if (!has_close) {
        return;
    }
    _PyJitRef slot_val[MJ_DEAD_STORE_SLOTS];
    uint32_t slot_k[MJ_DEAD_STORE_SLOTS];
    uint64_t live[2] = {0, 0};
    for (uint32_t k = 0; k < nins; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            if (sl < nfixed || sl >= MJ_DEAD_STORE_SLOTS ||
                mj_is_pinned_slot(m, sl))
            {
                continue;
            }
            _PyJitRef v = _PyJitSpan_Operands(sp, ins)[1];
            int vsl = -1;
            int v_pinned = (v < k &&
                            mj_is_cur_frame_slot_load(ir, &sp.ins[v], &vsl) &&
                            mj_is_pinned_slot(m, vsl));
            if (v < k && !v_pinned && sp.ins[v].rep != _PyJIT_REP_NONE) {
                slot_val[sl] = v;
                slot_k[sl] = k;
                live[sl >> 6] |= (UINT64_C(1) << (sl & 63));
            }
            else {
                live[sl >> 6] &= ~(UINT64_C(1) << (sl & 63));
            }
            continue;
        }
        if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
            if (sl < nfixed || sl >= MJ_DEAD_STORE_SLOTS ||
                (live[sl >> 6] & (UINT64_C(1) << (sl & 63))) == 0 ||
                ins->snap != _PyJIT_NO_SNAP)
            {
                continue;
            }
            _PyJitRef v = slot_val[sl];
            if (k - slot_k[sl] <= 32u && sp.ins[v].rep == ins->rep &&
                _PyJitCodegen_Class(ir, v) == _PyJitCodegen_Class(ir, (_PyJitRef)k) &&
                !mj_ref_is_consumed_in_block(m, bid, (_PyJitRef)k))
            {
                JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
                if (rw != NULL) {
                    _PyJitRw_Replace(rw, (_PyJitRef)k, v);
                    _PyJitRw_Erase(rw, k);
                    JitChange ch = _PyJitRw_Commit(rw);
                    (void)ch;
                    if (sp.ins[v].op == _PyJIT_OP_core_Const &&
                        sp.ins[v].imm == 0)
                    {
                        _PyMethodAn_InvalidateKnownZero(m);
                    }
                    uint32_t nhomes = 0;
                    const _PyJitHome *homes = _PyJitIR_Homes(ir, &nhomes);
                    for (uint32_t h = 0; h < nhomes; h++) {
                        if (homes[h].value == (_PyJitRef)k) {
                            _PyJitIR_SetHomeValue(ir, h, v);
                        }
                    }
                    sp = _PyJitIR_Span(ir);
                }
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close && !_PyJitClose_MayInvokeDealloc(ins)) {
            if (ins->nargs >= 1 && (live[0] | live[1]) != 0) {
                _PyJitRef cv = _PyJitSpan_Operands(sp, ins)[0];
                for (int s = nfixed; s < MJ_DEAD_STORE_SLOTS; s++) {
                    if ((live[s >> 6] & (UINT64_C(1) << (s & 63))) != 0 &&
                        slot_val[s] == cv)
                    {
                        live[s >> 6] &= ~(UINT64_C(1) << (s & 63));
                    }
                }
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_frame_SlotAddr ||
            (ins->op == _PyJIT_OP_obj_AddressAt &&
             ins->field == _PyJIT_FIELD_Frame_slots) ||
            (_PyJit_Ops[ins->op].lowering == _PyJIT_LOWER_CALL &&
             !_PyJit_OpInlineNoCall[ins->op]) ||
            _PyTrace_OpRefDebugCalls(ins->op) ||
            ins->op == _PyJIT_OP_frame_DrainFinalizers ||
            mj_ins_may_write_frame_slots(ir, ins))
        {
            live[0] = 0;
            live[1] = 0;
        }
    }
}

/* Forward non-consuming intra-block private temp-slot loads across non-frame-
 * writing ops (including _PyJIT_CLOSE_SAFE_DEALLOC own.Close) BEFORE
 * _PyMethodSnap_BuildPlan and V66 verification so snap.c can defer and elide
 * the now-unread store + zero-clear pair. */
static void
mj_forward_safe_temp_loads(MJEmitCtx *ec)
{
    MJMethod *m = ec->m;
    if (m->code == NULL) {
        return;
    }
    int nfixed = _PyCode_IRFixed(m->code);
    if (nfixed < 0 || nfixed >= MJ_DEAD_STORE_SLOTS) {
        return;
    }
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        if (ec->reachable[bi] &&
            !_PyMethodCfg_IsCold(m, jit_block_id((int32_t)bi)))
        {
            mj_forward_safe_temp_loads_block(ec, bi, nfixed);
        }
    }
}

static void
mj_snap_mark_forwarded_reclaim(MJEmitCtx *ec, uint32_t bi, uint32_t load_k,
                               int sl)
{
    MJMethod *m = ec->m;
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, jit_block_id((int32_t)bi));
    JitInsSpan sp = _PyJitIR_Span(ir);
    const MJSnapBlockPlan *bp = mj_snap_block_plan(&ec->snap_plan, bi);
    for (uint32_t u = load_k + 1; u < sp.n; u++) {
        MJStoreDecision dec = mj_block_store_decision(bp, u);
        if (mj_store_decision_is_skipped(dec)) {
            continue;
        }
        const _PyJitIns *uins = &sp.ins[u];
        int usl = -1;
        if (mj_is_cur_frame_slot_store(ir, uins, &usl)) {
            if (usl == sl) {
                (void)_PyMethodSnap_MarkCommitPoint(
                    m, &ec->snap_plan, bi, u, MJ_STORE_F_RECLAIMS_OWNED);
                return;
            }
            continue;
        }
        if (mj_is_cur_frame_slot_load(ir, uins, &usl) && usl == sl) {
            return;
        }
        if (mj_ins_may_write_frame_slots(ir, uins)) {
            return;
        }
    }
}

static void
mj_forward_temp_slot_load_one(MJEmitCtx *ec, uint32_t bi, JitBlockId bid,
                              _PyJitIR *ir, JitInsSpan *sp,
                              const MJSnapBlockPlan **bp, uint32_t nins,
                              uint32_t k, int sl, _PyJitRef v, uint32_t st_k)
{
    MJMethod *m = ec->m;
    uint8_t *bsk = mj_ensure_skip(&m->zone, &ec->ballocs[bi], nins);
    if (bsk == NULL) {
        return;
    }
    JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
    if (rw == NULL) {
        return;
    }
    _PyJitRw_Replace(rw, (_PyJitRef)k, v);
    JitChange ch = _PyJitRw_Commit(rw);
    (void)ch;
    if ((*sp).ins[v].op == _PyJIT_OP_core_Const && (*sp).ins[v].imm == 0) {
        _PyMethodAn_InvalidateKnownZero(m);
    }
    uint32_t nhomes = 0;
    const _PyJitHome *homes = _PyJitIR_Homes(ir, &nhomes);
    for (uint32_t h = 0; h < nhomes; h++) {
        if (homes[h].value == (_PyJitRef)k) {
            _PyJitIR_SetHomeValue(ir, h, v);
        }
    }
    *sp = _PyJitIR_Span(ir);
    if (*bp != NULL && (*bp)->homes != NULL) {
        MJSnapHome *mhs = ec->snap_plan.blocks[bi].homes;
        uint32_t nh = ec->snap_plan.blocks[bi].nhomes;
        for (uint32_t h = 0; h < nh; h++) {
            if (mhs[h].val == (_PyJitRef)k) {
                mhs[h].val = v;
            }
        }
    }
    bsk[k] = 1;
    if ((mj_block_store_flags(*bp, st_k) & MJ_STORE_F_TRANSFERS_OWNED) != 0) {
        mj_snap_mark_forwarded_reclaim(ec, bi, k, sl);
        *bp = mj_snap_block_plan(&ec->snap_plan, bi);
    }
}

static void
mj_forward_temp_slot_loads_block(MJEmitCtx *ec, uint32_t bi, int nfixed)
{
    MJMethod *m = ec->m;
    JitBlockId bid = jit_block_id((int32_t)bi);
    _PyJitIR *ir = _PyMethodCfg_BlockIRMut(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t nins = sp.n;
    if (nins < 3) {
        return;
    }
    int has_close = 0;
    for (uint32_t k = 0; k < nins; k++) {
        if (sp.ins[k].op == _PyJIT_OP_own_Close) {
            has_close = 1;
            break;
        }
    }
    if (!has_close) {
        return;
    }
    const MJSnapBlockPlan *bp = mj_snap_block_plan(&ec->snap_plan, bi);
    _PyJitRef slot_val[MJ_DEAD_STORE_SLOTS];
    uint32_t slot_k[MJ_DEAD_STORE_SLOTS];
    uint64_t live[2] = {0, 0};
    for (uint32_t k = 0; k < nins; k++) {
        if (mj_store_decision_is_skipped(mj_block_store_decision(bp, k))) {
            continue;
        }
        const _PyJitIns *ins = &sp.ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            if (sl < nfixed || sl >= MJ_DEAD_STORE_SLOTS ||
                mj_is_pinned_slot(m, sl))
            {
                continue;
            }
            _PyJitRef v = _PyJitSpan_Operands(sp, ins)[1];
            int vsl = -1;
            int v_pinned = (v < k &&
                            mj_is_cur_frame_slot_load(ir, &sp.ins[v], &vsl) &&
                            mj_is_pinned_slot(m, vsl));
            if (v < k && !v_pinned && sp.ins[v].rep != _PyJIT_REP_NONE) {
                slot_val[sl] = v;
                slot_k[sl] = k;
                live[sl >> 6] |= (UINT64_C(1) << (sl & 63));
            }
            else {
                live[sl >> 6] &= ~(UINT64_C(1) << (sl & 63));
            }
            continue;
        }
        if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
            if (sl < nfixed || sl >= MJ_DEAD_STORE_SLOTS ||
                (live[sl >> 6] & (UINT64_C(1) << (sl & 63))) == 0 ||
                ins->snap != _PyJIT_NO_SNAP)
            {
                continue;
            }
            _PyJitRef v = slot_val[sl];
            if (k - slot_k[sl] > 32u || sp.ins[v].rep != ins->rep ||
                _PyJitCodegen_Class(ir, v) != _PyJitCodegen_Class(ir, (_PyJitRef)k))
            {
                continue;
            }
            mj_forward_temp_slot_load_one(ec, bi, bid, ir, &sp, &bp, nins,
                                          k, sl, v, slot_k[sl]);
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close) {
            if (ins->nargs >= 1 && (live[0] | live[1]) != 0) {
                _PyJitRef cv = _PyJitSpan_Operands(sp, ins)[0];
                for (int s = nfixed; s < MJ_DEAD_STORE_SLOTS; s++) {
                    if ((live[s >> 6] & (UINT64_C(1) << (s & 63))) != 0 &&
                        slot_val[s] == cv)
                    {
                        live[s >> 6] &= ~(UINT64_C(1) << (s & 63));
                    }
                }
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_frame_SlotAddr ||
            (ins->op == _PyJIT_OP_obj_AddressAt &&
             ins->field == _PyJIT_FIELD_Frame_slots) ||
            (_PyJit_Ops[ins->op].lowering == _PyJIT_LOWER_CALL &&
             !_PyJit_OpInlineNoCall[ins->op]) ||
            _PyTrace_OpRefDebugCalls(ins->op) ||
            ins->op == _PyJIT_OP_frame_DrainFinalizers ||
            mj_ins_may_write_frame_slots(ir, ins))
        {
            live[0] = 0;
            live[1] = 0;
        }
    }
}

/* Forward bounded intra-block private temp-slot stores (`slot >= nfixed`) to
 * subsequent loads in the same hot block across own.Close (which can never
 * mutate private temp slots).  Runs after V66 verification so deallocating
 * own.Close keeps the canonical memory store intact while eliminating the
 * redundant reload. */
static void
mj_forward_temp_slot_loads(MJEmitCtx *ec)
{
    MJMethod *m = ec->m;
    if (m->code == NULL) {
        return;
    }
    int nfixed = _PyCode_IRFixed(m->code);
    if (nfixed < 0 || nfixed >= MJ_DEAD_STORE_SLOTS) {
        return;
    }
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        if (ec->reachable[bi] &&
            !_PyMethodCfg_IsCold(m, jit_block_id((int32_t)bi)))
        {
            mj_forward_temp_slot_loads_block(ec, bi, nfixed);
        }
    }
}

/* Phase 2: build intra-block snapshot plan, select pinned locals, count block
 * predecessors, analyze entry-zero dispatches, and plan uniform and split-entry
 * cross-block register carries (phi-carry + hot Frame.slots[s] carries). */
static int
mj_emit_plan_carries(MJEmitCtx *ec)
{
    MJMethod *m = ec->m;
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    MJCarry *carries = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJCarry));
    BlockAlloc *ballocs = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(BlockAlloc));
    if (carries == NULL || ballocs == NULL) {
        return -1;
    }
    memset(carries, 0, (size_t)nb * sizeof(MJCarry));
    memset(ballocs, 0, (size_t)nb * sizeof(BlockAlloc));
    for (uint32_t bi = 0; bi < nb; bi++) {
        carries[bi].carry_label = -1;
        for (int j = 0; j < MJ_MAX_CARRY; j++) {
            carries[bi].overwrite_ins[j] = UINT16_MAX;
            carries[bi].skip_clear_ins[j] = UINT16_MAX;
        }
    }
    ec->carries = carries;
    ec->ballocs = ballocs;
    ec->pinned_owned_mask_reg = 0;
    MJCompileProfile prof = _PyMethodJit_CompileProfile(m);
    if (!prof.enable_snap && !prof.enable_carries && !prof.enable_pinned) {
        m->plan.npinned_locals = 0;
        return 0;
    }

    mj_allocate_pinned_budget(ec);
    mj_forward_safe_temp_loads(ec);

    if (_PyMethodSnap_BuildPlan(m, ec->reachable, ec->w0_entry_block,
                                &ec->snap_plan) < 0)
    {
        return -1;
    }
    _PyMethodJit_VerifySnapPlanV66(m, ec->reachable, &ec->snap_plan);

    mj_forward_temp_slot_loads(ec);
    MJPredList *plist = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJPredList));
    MJPredList *hlist = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJPredList));
    uint8_t *jw_target = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint8_t *hot_bad = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint8_t *is_hot_ext = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    if (plist == NULL || hlist == NULL ||
        jw_target == NULL || hot_bad == NULL || is_hot_ext == NULL)
    {
        return -1;
    }
    memset(plist, 0, (size_t)nb * sizeof(MJPredList));
    memset(hlist, 0, (size_t)nb * sizeof(MJPredList));
    memset(jw_target, 0, (size_t)nb);
    memset(hot_bad, 0, (size_t)nb);
    memset(is_hot_ext, 0, (size_t)nb);

    /* Drive external-entry zero-carry-in (E6) directly from the authoritative
     * MJWordEntryPlan table so carry planning and external entry emission can
     * never disagree. */
    for (uint32_t w = 0; w < m->nwords; w++) {
        const MJWordEntryPlan *ep = &ec->entry_plan[w];
        if (ep->want_ext_entry && ep->entry_bid >= 0 &&
            (uint32_t)ep->entry_bid < nb)
        {
            plist[ep->entry_bid].overflow = 1;
            if ((ep->entry_reasons &
                 (MJ_ENTRY_FUNC | MJ_ENTRY_CALL_CONT | MJ_ENTRY_GEN_RESUME)) != 0)
            {
                is_hot_ext[ep->entry_bid] = 1;
            }
        }
        else if (m->winfo[w].is_head && m->winfo[w].lowered &&
                 m->winfo[w].entry_block >= 0 &&
                 (uint32_t)m->winfo[w].entry_block < nb)
        {
            int32_t eb = m->winfo[w].entry_block;
            if (w == 0 || !_PyMethodCfg_NoExtEntry(m, jit_block_id(eb))) {
                plist[eb].overflow = 1;
            }
        }
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (ec->block_hot_word[bi] >= 0 ||
            _PyMethodCfg_TermKind(m, jit_block_id((int32_t)bi)) == MJ_TERM_GEN_SUSPEND)
        {
            is_hot_ext[bi] = 1;
        }
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!ec->reachable[bi]) {
            continue;
        }
        JitBlockId bid = jit_block_id((int32_t)bi);
        mj_analyze_dispatch_entry_zero(m, bid);
        if (_PyMethodCfg_FastRet(m, bid).kind != 0 ||
            _PyMethodCfg_FastDrainAfter(m, bid))
        {
            plist[bi].overflow = 1;
        }
        int is_cold = _PyMethodCfg_IsCold(m, bid);
        int32_t aux[MJ_AUX_COUNT];
        (void)_PyMethodCfg_AuxEdges(m, bid, aux);
        for (int ai = 0; ai < MJ_AUX_COUNT; ai++) {
            int32_t ax = aux[ai];
            if (ax < 0 || (uint32_t)ax >= nb) {
                continue;
            }
            if (ai == MJ_AUX_FAST_T2 || ai == MJ_AUX_RET1 ||
                ai == MJ_AUX_RET2 || ai == MJ_AUX_TAIL_T2)
            {
                plist[ax].overflow = 1;
                if (!is_cold) {
                    hot_bad[ax] = 1;
                }
                int32_t rs0 = (!is_cold && ai == MJ_AUX_RET1)
                    ? _PyMethodCfg_Succ(m, jit_block_id(ax), 0).v : -1;
                if (rs0 >= 0 && (uint32_t)rs0 < nb) {
                    hot_bad[rs0] = 1;
                }
            }
        }
        MJTermKind term = _PyMethodCfg_TermKind(m, bid);
        int32_t bpw = _PyMethodCfg_PyWord(m, bid);
        int is_elided_jw =
            (ec->elided_jw_bid != NULL && bi < ec->elided_jw_nb &&
             ec->elided_jw_bid[bi] != 0) ||
            (term == MJ_TERM_JUMP && bpw >= 0 && (uint32_t)bpw < m->nwords &&
             m->winfo[bpw].handler == ROP_HANDLER_Jump_Warm);
        if (term == MJ_TERM_JUMP_WARM || is_elided_jw) {
            int32_t s0 = _PyMethodCfg_Succ(m, bid, 0).v;
            if (s0 >= 0 && (uint32_t)s0 < nb) {
                jw_target[s0] = 1;
            }
        }
        if (term == MJ_TERM_CASES) {
            int ncases = _PyMethodCfg_TermCases(m, bid)->ncases;
            for (int ci = 0; ci < ncases; ci++) {
                int32_t s = _PyMethodCfg_Succ(m, bid, ci).v;
                if (s >= 0) {
                    mj_pred_list_add(&plist[s], (int32_t)bi, (int8_t)ci);
                    if (!is_cold && (uint32_t)s < nb) {
                        if (s == (int32_t)bi) {
                            hot_bad[s] = 1;
                        }
                        else {
                            mj_pred_list_add(&hlist[s], (int32_t)bi, (int8_t)ci);
                        }
                    }
                }
            }
        }
        else {
            int32_t succs[MJ_MAX_CASES];
            int ns = 0;
            _PyMethodCfg_BlockSuccs(m, bid, succs, &ns);
            int8_t pc = ((term == MJ_TERM_JUMP && !is_elided_jw &&
                          !_PyMethodCfg_FastDrainAfter(m, bid)) ||
                         term == MJ_TERM_BRANCH) ? -1 : -2;
            int dup_branch = (term == MJ_TERM_BRANCH &&
                              jit_block_eq(_PyMethodCfg_Succ(m, bid, 0),
                                           _PyMethodCfg_Succ(m, bid, 1)));
            for (int i = 0; i < ns; i++) {
                int32_t s = succs[i];
                mj_pred_list_add(&plist[s], (int32_t)bi, pc);
                if (!is_cold && s >= 0 && (uint32_t)s < nb) {
                    if (s == (int32_t)bi || dup_branch || pc == -2) {
                        hot_bad[s] = 1;
                    }
                    else {
                        mj_pred_list_add(&hlist[s], (int32_t)bi, pc);
                    }
                }
            }
        }
        uint16_t ng = _PyMethodCfg_NumGuards(m, bid);
        for (uint16_t g = 0; g < ng; g++) {
            int32_t s = _PyMethodCfg_GuardTarget(m, bid, g).v;
            if (s >= 0) {
                plist[s].overflow = 1;
                if (!is_cold && (uint32_t)s < nb &&
                    !_PyMethodCfg_IsCold(m, jit_block_id(s)))
                {
                    hot_bad[s] = 1;
                }
            }
        }
    }

    const uint64_t (*kz_in)[2] = NULL;
    int kz_done = 0;

    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!ec->reachable[bi]) {
            continue;
        }
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (_PyJitIR_NIns(_PyMethodCfg_BlockIR(m, bid)) == 0) {
            continue;
        }
        int uniform_ok = (!plist[bi].overflow && plist[bi].n > 0 &&
                          !_PyMethodCfg_HasBodyGate(m, bid) &&
                          !(_PyMethodCfg_PyWord(m, bid) >= 0 &&
                            !_PyMethodCfg_NoExtEntry(m, bid)));
        if (uniform_ok) {
            for (uint8_t e = 0; e < plist[bi].n; e++) {
                if (plist[bi].pred[e] < 0 || plist[bi].pred[e] == (int32_t)bi ||
                    plist[bi].pcase[e] == -2) {
                    uniform_ok = 0;
                    break;
                }
            }
        }
        if (uniform_ok) {
            mj_plan_block_carry(ec, bi, plist[bi].pred, plist[bi].pcase,
                                plist[bi].n, 0, &kz_in, &kz_done);
            continue;
        }
        if (!_PyMethodCfg_IsCold(m, bid) && (int32_t)bi != ec->w0_entry_block &&
            _PyMethodCfg_FastRet(m, bid).kind == 0 &&
            !jit_block_is_valid(_PyMethodCfg_FastT2Bid(m, bid)) &&
            !_PyMethodCfg_FastDrainAfter(m, bid) &&
            !jw_target[bi] && !is_hot_ext[bi] &&
            !hot_bad[bi] && !hlist[bi].overflow && hlist[bi].n > 0)
        {
            mj_plan_block_carry(ec, bi, hlist[bi].pred, hlist[bi].pcase,
                                hlist[bi].n, 1, &kz_in, &kz_done);
        }
    }
    return 0;
}

static int
mj_account_call_sizing(MJEmitCtx *ec, uint16_t op, int is_cases)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    uint32_t need = _PyJitCodegen_SigOutBytes(&info->csig);
    if (need == UINT32_MAX) {
        return -1;
    }
    int cv_need = _PyJitCodegen_CallCValueArea(op);
    if (cv_need > 0 && (uint32_t)cv_need > need) {
        need = (uint32_t)cv_need;
    }
    if (need > ec->max_out) {
        ec->max_out = need;
    }
    uint32_t area = info->area;
    if (is_cases && info->out == _PyTRACE_OUT_SLOT && area < 8) {
        area = 8;
    }
    uint32_t honesty_area = _PyJitCodegen_HonestyAreaBytes(info);
    if (honesty_area > area) {
        area = honesty_area;
    }
    if (area > ec->max_area) {
        ec->max_area = area;
    }
    return 0;
}

static void
mj_mark_dead_tpl_stores(MJEmitCtx *ec, uint32_t bi)
{
    const MJMethod *m = ec->m;
    JitBlockId bid = jit_block_id((int32_t)bi);
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, bid));
    uint64_t live = ec->tpl_live_out[bi];
    for (int32_t k = (int32_t)sp.n - 1; k >= 0; k--) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->snap != _PyJIT_NO_SNAP) {
            int32_t gt = _PyMethodCfg_GuardTarget(m, bid, ins->snap).v;
            if (gt >= 0) {
                live |= ec->tpl_live_in[gt];
            }
        }
        if (ins->op == _PyJIT_OP_tpl_Store && ins->imm >= 0 && ins->imm < 64) {
            uint64_t bit = 1ULL << ins->imm;
            if (!(live & bit)) {
                uint8_t *sk = mj_ensure_skip(&ec->m->zone, &ec->ballocs[bi], sp.n);
                if (sk != NULL) {
                    sk[k] = 1;
                }
            }
            live &= ~bit;
        }
        else if (ins->op == _PyJIT_OP_tpl_Load && ins->imm >= 0 && ins->imm < 64) {
            live |= (1ULL << ins->imm);
        }
    }
}

static int
mj_carry_dst_ok(const MJEmitCtx *ec, const _PyJitIR *ir, const BlockAlloc *ba,
                uint16_t load_ins, int pin_tstate, int pin_frame)
{
    const MJMethod *m = ec->m;
    if (ba->skip != NULL && ba->skip[load_ins]) {
        return 0;
    }
    _PyJitLoc dst = ba->loc[load_ins];
    int ok = (dst.where == _PyJIT_LOC_GPR &&
              dst.reg != pin_tstate && dst.reg != pin_frame) ||
             dst.where == _PyJIT_LOC_FPR;
    if (!ok) {
        return 0;
    }
    int dst_cls = (dst.where == _PyJIT_LOC_FPR) ? _PyJIT_FPR : _PyJIT_GPR;
    if (dst_cls == _PyJIT_GPR) {
        if (ec->pinned_owned_mask_reg != 0 &&
            dst.reg == ec->pinned_owned_mask_reg - 1) {
            return 0;
        }
        for (int p = 0; p < m->plan.npinned_locals; p++) {
            if (dst.reg == m->plan.pinned_reg[p]) {
                return 0;
            }
        }
    }
    JitInsSpan sp = _PyJitIR_Span(ir);
    for (uint16_t m_ins = 0; m_ins < load_ins; m_ins++) {
        if (_PyJitLoc_Equal(ba->loc[m_ins], dst)) {
            return 0;
        }
        if ((_PyJitTarget_Rows[sp.ins[m_ins].op].clobbers[dst_cls] &
             (1u << dst.reg)) != 0) {
            return 0;
        }
    }
    for (uint32_t hi = 0; hi < ba->nholds; hi++) {
        const _PyJitHold *h = &ba->holds[hi];
        if (h->value != (_PyJitRef)load_ins && h->reg >= 0 &&
            h->start <= load_ins && h->reg == dst.reg &&
            _PyJitCodegen_Class(ir, h->value) == dst_cls) {
            return 0;
        }
    }
    return 1;
}

/* Compute bitmask of plain CO_FAST_LOCAL parameter slots [0..nparams) that are
 * never written or evicted by this method's IR words (safe to pin as read-only
 * in callee-saved GPRs across the entire compiled method). */
static uint64_t
mj_compute_readonly_params(const MJMethod *m, int nparams)
{
    uint64_t ro = 0;
    PyCodeObject *co = m->code;
    for (int s = 0; s < nparams; s++) {
        if ((_PyLocals_GetKind(co->co_localspluskinds, s) & ~CO_FAST_ARG) == CO_FAST_LOCAL) {
            ro |= (1ULL << s);
        }
    }
    const _PyIRWord *words = m->words;
    for (uint32_t u = 0; u < m->nwords && ro != 0; ) {
        _PyIRWord word = words[u];
        uint32_t wlen = (uint32_t)_PyIR_WordLength(word);
        int handler = m->winfo[u].handler;
        ro &= ~_PyIR_WrittenHomeMask(&words[u], handler, nparams);
        u += wlen ? wlen : 1;
    }
    return ro;
}

typedef struct {
    int nlocals;
    uint64_t candidate;
    uint64_t ro_mask;
    uint32_t hot_loads[MJ_REG_BUDGET_MAX_LOCALS];
    uint32_t hot_stores[MJ_REG_BUDGET_MAX_LOCALS];
    uint32_t raw_loads[MJ_REG_BUDGET_MAX_LOCALS];
    uint32_t hot_blocks[MJ_REG_BUDGET_MAX_LOCALS];
    uint32_t loop_loads[MJ_REG_BUDGET_MAX_LOCALS];
    uint32_t loop_stores[MJ_REG_BUDGET_MAX_LOCALS];
    uint32_t hot_clobbers;
    uint32_t raw_clobbers;
    uint32_t loop_clobbers;
    uint32_t hot_mask_rc_ops;
    uint32_t raw_mask_rc_ops;
    uint32_t hot_mask_dup_ops;
} MJPinScan;

static int
mj_rc_op_needs_owned_mask(const MJMethod *m, JitBlockId bid,
                          const _PyJitIR *ir, const _PyJitIns *ins)
{
    uint16_t op = ins->op;
    if (op != _PyJIT_OP_own_Dup && op != _PyJIT_OP_own_Close) {
        return 0;
    }
    if (op == _PyJIT_OP_own_Close && ins->snap != _PyJIT_NO_SNAP) {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(ir);
    _PyJitRef v = (op == _PyJIT_OP_own_Dup)
        ? _PyJitV_own_Dup_in(ir, ins).value
        : _PyJitV_own_Close_in(ir, ins).value;
    if (v >= sp.n || sp.ins[v].rep != _PyJIT_REP_WORD ||
        sp.ins[v].op == _PyJIT_OP_core_Const)
    {
        return 0;
    }
    int fsl = -1;
    MJBlockSlotMasks sm = _PyMethodCfg_SlotMasks(m, bid);
    uint64_t unc_slots = sm.uncounted | sm.ints | sm.floats;
    if (unc_slots != 0 && mj_is_cur_frame_slot_load(ir, &sp.ins[v], &fsl) &&
        fsl >= 0 && fsl < 64 && (unc_slots & (UINT64_C(1) << fsl)) != 0)
    {
        return 0;
    }
    return 1;
}

static int
mj_slot_addr_may_bypass_pinned(const MJMethod *m, JitBlockId bid,
                               const _PyJitIR *ir, uint32_t k)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    const _PyJitIns *ins = &sp.ins[k];
    const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
    if (ins->nargs < 1 || a[0] >= sp.n ||
        sp.ins[a[0]].op != _PyJIT_OP_core_Frame)
    {
        return 0;
    }
    /* Terminal cold exit blocks (no CFG successors or guard targets) never
     * return to hot compiled code, and mj_ins_pinned_flush_mask() already
     * flushes dirty pinned locals to frame->slots before frame.SlotAddr. */
    if (_PyMethodCfg_IsCold(m, bid) && mj_term_nsucc(m, bid) == 0 &&
        _PyMethodCfg_NumGuards(m, bid) == 0)
    {
        return 0;
    }
    /* In non-terminal blocks, a raw mem.Store* or tpl.Store derived from
     * frame.SlotAddr could mutate frame->slots without reloading pinned
     * registers; C helper calls already flush before frame.SlotAddr and
     * reload after mj_call_may_write_slots(). */
    for (uint32_t u = k + 1; u < sp.n; u++) {
        const _PyJitIns *uins = &sp.ins[u];
        if (_PyJitOp_IsRawMem(uins->op) && _PyJitOp_IsStore(uins->op) &&
            _PyJitIR_RawStoreMayTouchFrameSlots(ir, uins))
        {
            return 1;
        }
        if (uins->op == _PyJIT_OP_tpl_Store && uins->nargs >= 1) {
            _PyJitRef v = _PyJitSpan_Operands(sp, uins)[0];
            if (v == (_PyJitRef)k ||
                (v < sp.n && sp.ins[v].op == _PyJIT_OP_obj_AddressAt &&
                 sp.ins[v].nargs >= 1 &&
                 _PyJitSpan_Operands(sp, &sp.ins[v])[0] == (_PyJitRef)k))
            {
                return 1;
            }
        }
    }
    return 0;
}

static void
mj_scan_pinned_block(const MJMethod *m, MJPinScan *ps, JitBlockId bid)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint8_t ldepth = _PyMethodCfg_LoopDepth(m, bid);
    int is_lp = ldepth > 0;
    uint32_t wt = (ldepth == 0) ? 1u : (ldepth == 1 ? 4u : 10u);
    int is_cold = _PyMethodCfg_IsCold(m, bid);
    MJTermKind term = _PyMethodCfg_TermKind(m, bid);
    int is_cold_retire = (is_cold && term == MJ_TERM_CASES &&
                          _PyMethodCfg_TermCases(m, bid)->call_op == _PyJIT_OP_own_RetireFixed);
    int seen_depart = 0;
    uint64_t seen_in_blk = 0;
    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->op == _PyJIT_OP_frame_MarkDeparture) {
            seen_depart = 1;
            continue;
        }
        if (ins->op == _PyJIT_OP_frame_SlotAddr) {
            if (mj_slot_addr_may_bypass_pinned(m, bid, ir, k)) {
                ps->candidate = 0;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_obj_AddressAt &&
            ins->field == _PyJIT_FIELD_Frame_slots) {
            if (ins->imm >= 0 && ins->imm < ps->nlocals) {
                ps->candidate &= ~(1ULL << ins->imm);
            }
            else {
                ps->candidate = 0;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_frame_WriteSlot) {
            const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
            if (ins->nargs >= 1 && a[0] < sp.n &&
                sp.ins[a[0]].op == _PyJIT_OP_core_Frame) {
                int wslot = -1;
                if (!mj_is_cur_frame_slot_store(ir, ins, &wslot)) {
                    if (ins->imm >= 0 && ins->imm < ps->nlocals) {
                        ps->candidate &= ~(1ULL << ins->imm);
                    }
                    else {
                        ps->candidate = 0;
                    }
                }
                else if (!seen_depart && !is_cold_retire && wslot < ps->nlocals) {
                    ps->ro_mask &= ~(1ULL << wslot);
                    if (!is_cold) {
                        ps->hot_stores[wslot] += wt;
                        ps->loop_stores[wslot] += (uint32_t)is_lp;
                    }
                }
            }
            continue;
        }
        if (is_cold) {
            continue;
        }
        if (mj_rc_op_needs_owned_mask(m, bid, ir, ins)) {
            ps->raw_mask_rc_ops++;
            ps->hot_mask_rc_ops += wt;
            if (ins->op == _PyJIT_OP_own_Dup) {
                ps->hot_mask_dup_ops += wt;
            }
        }
        int slot = -1;
        if (!seen_depart && mj_is_cur_frame_slot_load(ir, ins, &slot) &&
            slot < ps->nlocals && (ps->candidate & (1ULL << slot))) {
            ps->hot_loads[slot] += wt;
            ps->raw_loads[slot]++;
            ps->loop_loads[slot] += (uint32_t)is_lp;
            seen_in_blk |= (1ULL << slot);
        }
        if (_PyJit_Ops[ins->op].lowering == _PyJIT_LOWER_CALL &&
            mj_call_may_write_slots(ins->op)) {
            ps->hot_clobbers += wt;
            ps->raw_clobbers++;
            ps->loop_clobbers += (uint32_t)is_lp;
        }
    }
    if (!is_cold) {
        if (term == MJ_TERM_CASES &&
            mj_call_may_write_slots(_PyMethodCfg_TermCases(m, bid)->call_op))
        {
            ps->hot_clobbers += wt;
            ps->raw_clobbers++;
            ps->loop_clobbers += (uint32_t)is_lp;
        }
        for (int s = 0; s < ps->nlocals; s++) {
            if (seen_in_blk & (1ULL << s)) {
                ps->hot_blocks[s]++;
            }
        }
    }
}

/* Jointly allocate the shared callee-saved register pool across hot read-only
 * parameters, mutable loop locals, and the Py_OWNED_MASK RC tag-mask register
 * via the target-neutral MJRegBudget cost model. */
static void
mj_allocate_pinned_budget(MJEmitCtx *ec)
{
    MJMethod *m = ec->m;
    m->plan.npinned_locals = 0;
    ec->pinned_owned_mask_reg = 0;
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        _PyMethodCfg_SetWbMasks(m, jit_block_id((int32_t)bi), 0, 0);
    }

    int cap = 0;
    while (cap < MJ_MAX_PINNED_LOCALS && _PyMethodTarget_PinLocalReg(cap) >= 0) {
        cap++;
    }
    if (cap == 0) {
        return;
    }

    int target_wants_mask = 0;
#ifndef Py_REF_DEBUG
    if (_PyMethodTarget_PinOwnedMaskReg(0) >= 0) {
        target_wants_mask = 1;
    }
#endif

    MJPinScan ps;
    memset(&ps, 0, sizeof(ps));
    PyCodeObject *co = m->code;
    if (co->co_flags & CO_OPTIMIZED) {
        int nlocals = co->co_nlocalsplus;
        if (nlocals > MJ_REG_BUDGET_MAX_LOCALS) {
            nlocals = MJ_REG_BUDGET_MAX_LOCALS;
        }
        if (nlocals > 0) {
            int nparams = co->co_argcount + co->co_kwonlyargcount +
                          ((co->co_flags & CO_VARARGS) ? 1 : 0) +
                          ((co->co_flags & CO_VARKEYWORDS) ? 1 : 0);
            if (nparams > nlocals) {
                nparams = nlocals;
            }
            ps.nlocals = nlocals;
            for (int s = 0; s < nlocals; s++) {
                if ((_PyLocals_GetKind(co->co_localspluskinds, s) & ~CO_FAST_ARG) ==
                    CO_FAST_LOCAL)
                {
                    ps.candidate |= (1ULL << s);
                }
            }
            if (ps.candidate != 0) {
                ps.ro_mask = mj_compute_readonly_params(m, nparams);
            }
        }
    }
    if (ps.candidate == 0 && !target_wants_mask) {
        return;
    }

    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        if (!ec->reachable[bi]) {
            continue;
        }
        mj_scan_pinned_block(m, &ps, jit_block_id((int32_t)bi));
    }

    MJRegBudgetInput in;
    memset(&in, 0, sizeof(in));
    in.nlocals = ps.nlocals;
    in.capacity = cap;
    in.target_wants_owned_mask = target_wants_mask;
    in.hot_clobbers = ps.hot_clobbers;
    in.raw_clobbers = ps.raw_clobbers;
    in.loop_clobbers = ps.loop_clobbers;
    in.hot_mask_rc_ops = ps.hot_mask_rc_ops;
    in.raw_mask_rc_ops = ps.raw_mask_rc_ops;
    in.hot_mask_dup_ops = ps.hot_mask_dup_ops;
    for (int s = 0; s < ps.nlocals; s++) {
        uint64_t bit = UINT64_C(1) << s;
        in.locals[s] = (MJRegBudgetLocal){
            .hot_loads = ps.hot_loads[s],
            .hot_stores = ps.hot_stores[s],
            .raw_loads = ps.raw_loads[s],
            .hot_blocks = ps.hot_blocks[s],
            .loop_loads = ps.loop_loads[s],
            .loop_stores = ps.loop_stores[s],
            .eligible = (ps.candidate & bit) != 0,
            .is_ro = (ps.ro_mask & bit) != 0,
        };
    }

    MJRegBudgetPlan plan;
    _PyMethodTarget_SolveRegBudget(&in, &plan);
    int np = plan.npinned_locals;
    if (np < 0) {
        np = 0;
    }
    else if (np > cap) {
        np = cap;
    }
    for (int p = 0; p < np; p++) {
        int reg = _PyMethodTarget_PinLocalReg(p);
        assert(reg >= 0);
        m->plan.pinned_slot[p] = plan.pinned_slot[p];
        m->plan.pinned_reg[p] = (uint8_t)reg;
        m->plan.pinned_is_mut[p] = plan.pinned_is_mut[p];
    }
    m->plan.npinned_locals = np;
    if (plan.pin_owned_mask) {
        int mreg = _PyMethodTarget_PinOwnedMaskReg(m->plan.npinned_locals);
        if (mreg >= 0) {
            ec->pinned_owned_mask_reg = (uint8_t)(mreg + 1);
#ifndef NDEBUG
            for (int p = 0; p < m->plan.npinned_locals; p++) {
                assert(m->plan.pinned_reg[p] != (uint8_t)mreg);
            }
#endif
        }
    }

    /* Enable write-back mode on natural loops where a mutable pinned local is
     * stored and does not require in-loop flushes (uncounted across the loop or
     * loop has no allocating/frame-reading calls). */
    if (m->plan.npinned_locals == 0) {
        return;
    }
    uint8_t loop_wb[MJ_DOM_MAX_LOOPS] = {0};
    uint8_t loop_unc[MJ_DOM_MAX_LOOPS];
    uint8_t loop_flush[MJ_DOM_MAX_LOOPS] = {0};
    memset(loop_unc, 0xFF, sizeof(loop_unc));
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (!ec->reachable[bi] || _PyMethodCfg_IsCold(m, bid)) {
            continue;
        }
        int lid = _PyMethodCfg_LoopId(m, bid);
        if (_PyMethodCfg_LoopDepth(m, bid) == 0 || lid < 0 || lid >= MJ_DOM_MAX_LOOPS) {
            continue;
        }
        MJBlockSlotMasks sm = _PyMethodCfg_SlotMasks(m, bid);
        for (int p = 0; p < m->plan.npinned_locals; p++) {
            if (!m->plan.pinned_is_mut[p]) {
                continue;
            }
            if (!(sm.uncounted & (1ULL << m->plan.pinned_slot[p]))) {
                loop_unc[lid] &= (uint8_t)~(1u << p);
            }
        }
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        for (uint32_t k = 0; k < sp.n; k++) {
            int wslot = -1;
            if (mj_is_cur_frame_slot_store(ir, &sp.ins[k], &wslot)) {
                for (int p = 0; p < m->plan.npinned_locals; p++) {
                    if (m->plan.pinned_is_mut[p] && wslot == m->plan.pinned_slot[p]) {
                        loop_wb[lid] |= (uint8_t)(1u << p);
                    }
                }
            }
        }
    }
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (!ec->reachable[bi] || _PyMethodCfg_IsCold(m, bid)) {
            continue;
        }
        int lid = _PyMethodCfg_LoopId(m, bid);
        if (_PyMethodCfg_LoopDepth(m, bid) == 0 || lid < 0 || lid >= MJ_DOM_MAX_LOOPS) {
            continue;
        }
        uint8_t cand = loop_wb[lid];
        if (cand == 0) {
            continue;
        }
        uint8_t unc = (uint8_t)(cand & loop_unc[lid]);
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        for (uint32_t k = 0; k < sp.n; k++) {
            loop_flush[lid] |= mj_op_wb_flush_mask(ir, &sp.ins[k], cand, unc);
        }
        MJTermKind term = _PyMethodCfg_TermKind(m, bid);
        if (term == MJ_TERM_CASES) {
            loop_flush[lid] |= mj_cases_wb_flush_mask(m, bid, cand, unc);
        }
        else if (term == MJ_TERM_EXIT_DISPATCH) {
            loop_flush[lid] |= cand;
        }
    }
    for (int lid = 0; lid < MJ_DOM_MAX_LOOPS; lid++) {
        loop_wb[lid] &= (uint8_t)~loop_flush[lid];
    }
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (!ec->reachable[bi] || _PyMethodCfg_IsCold(m, bid)) {
            continue;
        }
        int lid = _PyMethodCfg_LoopId(m, bid);
        if (_PyMethodCfg_LoopDepth(m, bid) > 0 && lid >= 0 && lid < MJ_DOM_MAX_LOOPS) {
            _PyMethodCfg_SetWbMasks(
                m, bid, loop_wb[lid],
                (uint8_t)(loop_wb[lid] & loop_unc[lid]));
        }
    }
}

/* Rebind eligible Frame.slots[pinned_slot] loads in block ba directly to the
 * pinned callee-saved register, skipping the memory load and cancelling any
 * allocator hold on that load.  Write-through keeps pinned_reg synced on every
 * store to pinned_slot, so loads are safe whenever no reload or overwrite of
 * pinned_slot lies strictly inside (k, stop). */
static void
mj_bind_pinned_locals(MJMethod *m, const _PyJitIR *ir, BlockAlloc *ba)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (m->plan.npinned_locals == 0 || sp.n == 0) {
        return;
    }
    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        int slot = -1;
        if (!mj_is_cur_frame_slot_load(ir, ins, &slot)) {
            continue;
        }
        int pin = -1;
        for (int p = 0; p < m->plan.npinned_locals; p++) {
            if (slot == m->plan.pinned_slot[p]) {
                pin = p;
                break;
            }
        }
        if (pin < 0) {
            continue;
        }
        uint32_t stop = ba->end[k] < sp.n ? ba->end[k] : sp.n;
        int safe = 1;
        for (uint32_t j = k + 1; j < stop; j++) {
            int wslot = -1;
            if (mj_op_can_reload_pinned(&sp.ins[j]) ||
                (mj_is_cur_frame_slot_store(ir, &sp.ins[j], &wslot) &&
                 wslot == slot)) {
                safe = 0;
                break;
            }
        }
        if (!safe) {
            continue;
        }
        uint8_t *sk = mj_ensure_skip(&m->zone, ba, sp.n);
        if (sk == NULL) {
            return;
        }
        sk[k] = 1;
        ba->loc[k] = _PyJitLoc_Reg(_PyJIT_GPR, m->plan.pinned_reg[pin]);
        for (uint32_t hi = 0; hi < ba->nholds; hi++) {
            if (ba->holds[hi].value == (_PyJitRef)k) {
                ba->holds[hi].reg = -1;
            }
        }
    }
}

static int
mj_branch_edge_can_move(const MJEmitCtx *ec, int32_t pred, int32_t dst)
{
    JitBlockId pbid = jit_block_id(pred);
    if (_PyMethodCfg_TermKind(ec->m, pbid) != MJ_TERM_BRANCH) {
        return 1;
    }
    int32_t nxt = ec->next_in_order[pred];
    if (dst == nxt) {
        return 1;
    }
    /* When neither arm is fallthrough, emit_block emits moves before Jump(f_bid). */
    return _PyMethodCfg_Succ(ec->m, pbid, 0).v != nxt &&
           _PyMethodCfg_Succ(ec->m, pbid, 1).v == dst;
}

static void
mj_skip_dead_pure_ops(MJEmitCtx *ec, uint32_t bi)
{
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(ec->m, jit_block_id((int32_t)bi)));
    BlockAlloc *ba = &ec->ballocs[bi];
    if (sp.n == 0 || ba->uses == NULL) {
        return;
    }
    for (uint32_t k = 0; k < sp.n; k++) {
        if (ba->uses[k] != 0 || (ba->skip != NULL && ba->skip[k])) {
            continue;
        }
        const _PyJitIns *ins = &sp.ins[k];
        uint16_t op = ins->op;
        const _PyJitOpInfo *info = &_PyJit_Ops[op];
        if (ins->snap != _PyJIT_NO_SNAP ||
            !_PyJitCodegen_HasResult(ins) ||
            info->lowering != _PyJIT_LOWER_MACHINE ||
            info->effects != 0 ||
            (info->aspects & (_PyJIT_ASPECT_RC |
                              _PyJIT_ASPECT_METHOD_FORBIDDEN |
                              _PyJIT_ASPECT_LINK_WRITER)) != 0 ||
            (info->mem_kind != _PyJIT_MEMKIND_NONE &&
             op != _PyJIT_OP_tpl_Load) ||
            op == _PyJIT_OP_core_Const || op == _PyJIT_OP_core_Phi ||
            op == _PyJIT_OP_core_Slot || op == _PyJIT_OP_core_Thread ||
            op == _PyJIT_OP_core_Frame) {
            continue;
        }
        uint8_t *sk = mj_ensure_skip(&ec->m->zone, ba, sp.n);
        if (sk == NULL) {
            return;
        }
        sk[k] = 1;
    }
}

/* Cross-block backward dead frame-store elimination: skip any non-pinned
 * Frame.slots[s] store in a hot block that is must-overwritten on all
 * successor paths before any load, guard, own.Close, body gate, or
 * frame-observing op. */
static void
mj_dse_cross_block_frame_stores(MJEmitCtx *ec)
{
    MJMethod *m = ec->m;
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    if (nb <= 1) {
        return;
    }
    uint64_t (*ow_in)[2] = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint64_t[2]));
    uint64_t (*ow_out)[2] = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint64_t[2]));
    if (ow_in == NULL || ow_out == NULL) {
        return;
    }
    memset(ow_in, 0, (size_t)nb * sizeof(uint64_t[2]));
    memset(ow_out, 0, (size_t)nb * sizeof(uint64_t[2]));

    for (int iter = 0; iter < 8; iter++) {
        int changed = 0;
        for (uint32_t bi = 0; bi < nb; bi++) {
            if (!ec->reachable[bi]) {
                continue;
            }
            JitBlockId bid = jit_block_id((int32_t)bi);
            MJTermKind term = _PyMethodCfg_TermKind(m, bid);
            uint64_t out0 = 0, out1 = 0;
            if (term == MJ_TERM_JUMP && !_PyMethodCfg_FastDrainAfter(m, bid)) {
                int32_t s0 = _PyMethodCfg_Succ(m, bid, 0).v;
                if (s0 >= 0 && (uint32_t)s0 < nb) {
                    out0 = ow_in[s0][0];
                    out1 = ow_in[s0][1];
                }
            }
            else if (term == MJ_TERM_BRANCH) {
                int32_t s0 = _PyMethodCfg_Succ(m, bid, 0).v;
                int32_t s1 = _PyMethodCfg_Succ(m, bid, 1).v;
                if (s0 >= 0 && (uint32_t)s0 < nb &&
                    s1 >= 0 && (uint32_t)s1 < nb)
                {
                    out0 = ow_in[s0][0] & ow_in[s1][0];
                    out1 = ow_in[s0][1] & ow_in[s1][1];
                }
            }
            ow_out[bi][0] = out0;
            ow_out[bi][1] = out1;
            uint64_t in0 = out0, in1 = out1;
            if (_PyMethodCfg_HasBodyGate(m, bid) ||
                _PyMethodCfg_FastRet(m, bid).kind != 0 ||
                _PyMethodCfg_HasAuxEdges(m, bid))
            {
                in0 = 0;
                in1 = 0;
            }
            else {
                const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
                JitInsSpan sp = _PyJitIR_Span(ir);
                const uint8_t *sk = ec->ballocs[bi].skip;
                for (int32_t k = (int32_t)sp.n - 1; k >= 0; k--) {
                    if (sk != NULL && sk[k]) {
                        continue;
                    }
                    const _PyJitIns *ins = &sp.ins[k];
                    int sl = -1;
                    if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
                        if (ins->snap != _PyJIT_NO_SNAP) {
                            in0 = in1 = 0;
                        }
                        if (sl >= 0 && sl < 64) {
                            in0 |= UINT64_C(1) << sl;
                        }
                        else if (sl >= 64 && sl < 128) {
                            in1 |= UINT64_C(1) << (sl - 64);
                        }
                        continue;
                    }
                    if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
                        if (ins->snap != _PyJIT_NO_SNAP) {
                            in0 = in1 = 0;
                        }
                        else if (sl >= 0 && sl < 64) {
                            in0 &= ~(UINT64_C(1) << sl);
                        }
                        else if (sl >= 64 && sl < 128) {
                            in1 &= ~(UINT64_C(1) << (sl - 64));
                        }
                        continue;
                    }
                    if (mj_close_may_observe_frame(m, bid, NULL, sk, (uint32_t)k) ||
                        mj_ins_may_observe_frame(ir, ins))
                    {
                        in0 = in1 = 0;
                    }
                }
            }
            if (in0 != ow_in[bi][0] || in1 != ow_in[bi][1]) {
                ow_in[bi][0] = in0;
                ow_in[bi][1] = in1;
                changed = 1;
            }
        }
        if (!changed) {
            break;
        }
    }

    if (ec->snap_plan.blocks == NULL) {
        return;
    }

    for (uint32_t bi = 0; bi < nb; bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (!ec->reachable[bi] || _PyMethodCfg_IsCold(m, bid)) {
            continue;
        }
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        if (sp.n == 0 || (ow_out[bi][0] | ow_out[bi][1]) == 0) {
            continue;
        }
        uint64_t ow0 = ow_out[bi][0], ow1 = ow_out[bi][1];
        const MJSnapBlockPlan *bp = mj_snap_block_plan(&ec->snap_plan, bi);
        int b_skipped = 0;
        for (int32_t k = (int32_t)sp.n - 1; k >= 0; k--) {
            if (ec->ballocs[bi].skip != NULL && ec->ballocs[bi].skip[k]) {
                continue;
            }
            const _PyJitIns *ins = &sp.ins[k];
            int sl = -1;
            if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
                if (ins->snap != _PyJIT_NO_SNAP) {
                    break;
                }
                if (sl >= 0 && sl < 128) {
                    uint64_t bit = UINT64_C(1) << (sl & 63);
                    uint64_t cur = (sl < 64) ? ow0 : ow1;
                    MJStoreDecision dec = mj_block_store_decision(bp, (uint32_t)k);
                    uint8_t sflags = mj_block_store_flags(bp, (uint32_t)k);
                    if ((cur & bit) != 0 && !mj_is_pinned_slot(m, sl) &&
                        dec == MJ_STORE_NORMAL &&
                        (sflags & (MJ_STORE_F_TRANSFERS_OWNED |
                                   MJ_STORE_F_RECLAIMS_OWNED)) == 0)
                    {
                        uint8_t *sk = mj_ensure_skip(&m->zone, &ec->ballocs[bi], sp.n);
                        if (sk != NULL) {
                            sk[k] = 1;
                            _PyMethodCfg_OrAnnotFlags(m, bid, MJ_ANNOT_F_DEAD_STORE_ELIDED);
                            m->stats.dead_stores_elided++;
                            b_skipped = 1;
                        }
                    }
                    else if (sl < 64) {
                        ow0 |= bit;
                    }
                    else {
                        ow1 |= bit;
                    }
                }
                continue;
            }
            if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
                if (ins->snap != _PyJIT_NO_SNAP) {
                    break;
                }
                if (sl >= 0 && sl < 64) {
                    ow0 &= ~(UINT64_C(1) << sl);
                }
                else if (sl >= 64 && sl < 128) {
                    ow1 &= ~(UINT64_C(1) << (sl - 64));
                }
                continue;
            }
            if (mj_close_may_observe_frame(m, bid, NULL, ec->ballocs[bi].skip, (uint32_t)k) ||
                mj_ins_may_observe_frame(ir, ins))
            {
                break;
            }
        }
        if (b_skipped) {
            mj_skip_dead_pure_ops(ec, bi);
        }
    }
}

/* Intra-block dead/redundant frame-store elimination for blocks carrying
 * MJ_STORE_COMMIT_POINT decisions: preserves every commit-point store on the
 * hot path while still eliding overwritten/same-value MJ_STORE_NORMAL stores. */
static void
mj_mark_dead_frame_stores_respecting_commits(MJEmitCtx *ec, uint32_t bi)
{
    MJMethod *m = ec->m;
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, jit_block_id((int32_t)bi));
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t nins = sp.n;
    if (nins < 2) {
        return;
    }
    const MJSnapBlockPlan *bp = mj_snap_block_plan(&ec->snap_plan, bi);
    if (bp == NULL || bp->ncommits == 0) {
        _PyMethodJit_MarkDeadFrameStores(&m->zone, ir, &ec->ballocs[bi].skip);
        return;
    }
    uint64_t overwritten[2] = {0, 0};
    int nstores = 0;
    int nloads = 0;
    for (int32_t k = (int32_t)nins - 1; k >= 0; k--) {
        if (ec->ballocs[bi].skip != NULL && ec->ballocs[bi].skip[k]) {
            continue;
        }
        const _PyJitIns *ins = &sp.ins[k];
        int slot = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &slot)) {
            nstores++;
            if (ins->snap != _PyJIT_NO_SNAP) {
                overwritten[0] = 0;
                overwritten[1] = 0;
            }
            uint64_t bit = UINT64_C(1) << (slot & 63);
            MJStoreDecision dec = mj_block_store_decision(bp, (uint32_t)k);
            if ((overwritten[slot >> 6] & bit) && !mj_store_decision_is_commit(dec)) {
                uint8_t *sk = mj_ensure_skip(&m->zone, &ec->ballocs[bi], nins);
                if (sk != NULL) {
                    sk[k] = 1;
                }
            }
            else {
                overwritten[slot >> 6] |= bit;
            }
            continue;
        }
        if (mj_is_cur_frame_slot_load(ir, ins, &slot)) {
            nloads++;
            if (overwritten[0] | overwritten[1]) {
                if (ins->snap != _PyJIT_NO_SNAP) {
                    overwritten[0] = 0;
                    overwritten[1] = 0;
                }
                else {
                    overwritten[slot >> 6] &= ~(UINT64_C(1) << (slot & 63));
                }
            }
            continue;
        }
        if ((overwritten[0] | overwritten[1]) &&
            (ins->op == _PyJIT_OP_own_Close ||
             mj_ins_may_observe_frame(ir, ins)))
        {
            overwritten[0] = 0;
            overwritten[1] = 0;
        }
    }
    if (nstores == 0 || (nstores == 1 && nloads == 0)) {
        return;
    }
    uint64_t known[2] = {0, 0};
    _PyJitRef slot_val[MJ_DEAD_STORE_SLOTS];
    for (uint32_t k = 0; k < nins; k++) {
        if (ec->ballocs[bi].skip != NULL && ec->ballocs[bi].skip[k]) {
            continue;
        }
        const _PyJitIns *ins = &sp.ins[k];
        int slot = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &slot)) {
            _PyJitRef val = _PyJitSpan_Operands(sp, ins)[1];
            uint64_t bit = UINT64_C(1) << (slot & 63);
            MJStoreDecision dec = mj_block_store_decision(bp, k);
            if ((known[slot >> 6] & bit) && !mj_store_decision_is_commit(dec)) {
                _PyJitRef prev = slot_val[slot];
                if (prev == val ||
                    (prev < nins && val < nins &&
                     _PyJitOp_IsConst(sp.ins[prev].op) &&
                     _PyJitOp_IsConst(sp.ins[val].op) &&
                     sp.ins[prev].imm == sp.ins[val].imm))
                {
                    uint8_t *sk = mj_ensure_skip(&m->zone, &ec->ballocs[bi], nins);
                    if (sk != NULL) {
                        sk[k] = 1;
                    }
                    continue;
                }
            }
            slot_val[slot] = val;
            known[slot >> 6] |= bit;
            continue;
        }
        if (mj_is_cur_frame_slot_load(ir, ins, &slot)) {
            slot_val[slot] = (_PyJitRef)k;
            known[slot >> 6] |= UINT64_C(1) << (slot & 63);
            continue;
        }
        if ((known[0] | known[1]) && mj_ins_may_write_frame_slots(ir, ins)) {
            known[0] = 0;
            known[1] = 0;
        }
    }
}

/* Append `{fslot, load_ref}` to every guard snapshot strictly inside
 * `(load_ref, snap_until)` of block `bi`.  Pre-validates snapshot capacity and
 * liveness across all matching guards before mutating `b->ir->snaps[]` so
 * failures cleanly revert to `need_mem = 1`. */
static int
mj_carry_attach_snap_homes(MJEmitCtx *ec, uint32_t bi, uint16_t fslot,
                           _PyJitRef load_ref, uint16_t snap_until)
{
    MJMethod *m = ec->m;
    JitBlockId bid = jit_block_id((int32_t)bi);
    _PyJitIR *ir = _PyMethodCfg_BlockIRMut(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint16_t ng = _PyMethodCfg_NumGuards(m, bid);
    const BlockAlloc *ba = &ec->ballocs[bi];
    if (snap_until == 0 || snap_until > sp.n || ng != _PyJitIR_NSnaps(ir)) {
        return 0;
    }
    int nfixed = (m->code != NULL) ? _PyCode_IRFixed(m->code) : MJ_DEAD_STORE_SLOTS;
    if ((int)fslot < nfixed || fslot >= MJ_DEAD_STORE_SLOTS) {
        return 0;
    }
    int any_guard = 0;
    for (uint32_t k = (uint32_t)load_ref + 1; k < snap_until; k++) {
        uint16_t g = sp.ins[k].snap;
        if (g == _PyJIT_NO_SNAP) {
            continue;
        }
        if (g >= ng || ba->end[load_ref] <= k) {
            return 0;
        }
        const _PyJitSnap *s = _PyMethodCfg_GuardSnap(m, bid, g);
        if (s->nhomes >= MJ_SNAP_MAX_HOMES) {
            return 0;
        }
        const _PyJitHome *shomes = _PyJitIR_SnapHomes(ir, g);
        for (uint32_t h = 0; h < s->nhomes; h++) {
            if (shomes[h].slot == fslot) {
                return 0;
            }
        }
        any_guard = 1;
    }
    if (!any_guard) {
        return 1;
    }
    if (ec->snap_plan.blocks == NULL) {
        MJSnapBlockPlan *blocks = _PyJitZone_Alloc(
            &m->zone, (size_t)_PyMethodCfg_NumBlocks(m) * sizeof(MJSnapBlockPlan));
        if (blocks == NULL) {
            return 0;
        }
        memset(blocks, 0, (size_t)_PyMethodCfg_NumBlocks(m) * sizeof(MJSnapBlockPlan));
        ec->snap_plan.blocks = blocks;
        ec->snap_plan.nblocks = _PyMethodCfg_NumBlocks(m);
        ec->snap_plan.nfixed = nfixed;
    }
    for (uint32_t k = (uint32_t)load_ref + 1; k < snap_until; k++) {
        uint16_t g = sp.ins[k].snap;
        if (g == _PyJIT_NO_SNAP) {
            continue;
        }
        if (_PyMethodSnap_AppendCarryHome(
                m, &ec->snap_plan, bi, g, fslot, load_ref) < 0)
        {
            return 0;
        }
        _PyJitHome home = {
            .slot = fslot,
            .frame = 0,
            .restore = _PyJIT_RESTORE_STORE,
            .value = load_ref,
        };
        if (_PyJitIR_AppendSnapHome(ir, g, home) < 0) {
            return 0;
        }
    }
    ec->snap_plan.blocks[bi].has_snaps = 1;
    return 1;
}

static void
mj_finalize_block_carries(MJEmitCtx *ec, uint32_t bi, uint8_t kept)
{
    MJMethod *m = ec->m;
    JitBlockId bid = jit_block_id((int32_t)bi);
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    MJCarry *cy = &ec->carries[bi];
    uint8_t *bsk = mj_ensure_skip(&m->zone, &ec->ballocs[bi], sp.n);
    if (bsk == NULL) {
        cy->ncarry = 0;
        cy->split_entry = 0;
        return;
    }
    for (uint8_t j = 0; j < kept; j++) {
        bsk[cy->load_ins[j]] = 1;
        cy->skip_clear_ins[j] = UINT16_MAX;
        if (cy->is_frame_slot[j] && cy->has_deferred_mem[j] &&
            cy->snap_until[j] > 0 &&
            !mj_carry_attach_snap_homes(ec, bi, cy->tpl_slot[j],
                                        cy->load_ins[j], cy->snap_until[j]))
        {
            /* Snapshot capacity exceeded: keep carry, revert to need_mem=1. */
            cy->has_deferred_mem[j] = 0;
            cy->snap_until[j] = 0;
            cy->overwrite_ins[j] = UINT16_MAX;
            for (uint8_t e = 0; e < cy->npreds; e++) {
                cy->edges[e].need_mem[j] = 1;
            }
        }
        int all_drop_zero = (cy->is_frame_slot[j] && cy->has_deferred_mem[j]);
        for (uint8_t e = 0; e < cy->npreds; e++) {
            const MJCarryEdge *ce = &cy->edges[e];
            if (ce->pred_case >= 0 || ce->need_mem[j] || !ce->starts_zero[j]) {
                all_drop_zero = 0;
            }
            if (ce->pred_case >= 0 || ce->need_mem[j]) {
                continue;
            }
            JitBlockId pbid = jit_block_id(ce->pred);
            uint8_t *psk = mj_ensure_skip(
                &m->zone, &ec->ballocs[ce->pred],
                _PyJitIR_NIns(_PyMethodCfg_BlockIR(m, pbid)));
            if (psk == NULL) {
                all_drop_zero = 0;
                continue;
            }
            if (!psk[ce->store_ins[j]]) {
                psk[ce->store_ins[j]] = 1;
                if (cy->is_frame_slot[j]) {
                    _PyMethodCfg_OrAnnotFlags(m, pbid, MJ_ANNOT_F_DEAD_STORE_ELIDED);
                    m->stats.dead_stores_elided++;
                }
            }
        }
        if (!all_drop_zero || cy->overwrite_ins[j] == UINT16_MAX ||
            cy->overwrite_ins[j] >= sp.n)
        {
            continue;
        }
        uint16_t ow_k = cy->overwrite_ins[j];
        const _PyJitIns *ow_ins = &sp.ins[ow_k];
        int ow_sl = -1;
        if (bsk[ow_k] || ow_ins->snap != _PyJIT_NO_SNAP ||
            !mj_is_cur_frame_slot_store(ir, ow_ins, &ow_sl) ||
            ow_sl != (int)cy->tpl_slot[j] ||
            mj_store_decision(&ec->snap_plan, bi, ow_k) != MJ_STORE_NORMAL)
        {
            continue;
        }
        _PyJitRef ow_val = _PyJitSpan_Operands(sp, ow_ins)[1];
        if (ow_val < ow_k &&
            sp.ins[ow_val].op == _PyJIT_OP_core_Const &&
            sp.ins[ow_val].imm == 0)
        {
            bsk[ow_k] = 1;
            cy->skip_clear_ins[j] = ow_k;
            _PyMethodCfg_OrAnnotFlags(m, bid, MJ_ANNOT_F_DEAD_STORE_ELIDED);
            m->stats.dead_stores_elided++;
        }
    }
    _PyMethodCfg_OrAnnotFlags(m, bid, MJ_ANNOT_F_EDGE_CARRY);
    cy->active = 1;
}

static void
mj_validate_carries_and_skips(MJEmitCtx *ec, int pin_tstate, int pin_frame)
{
    MJMethod *m = ec->m;
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    /* Finalize edge carries FIRST so carry-skipped predecessor stores are
     * already marked in ballocs[*].skip before intra-block dead-store
     * elimination runs (otherwise MarkDeadFrameStores could elide an earlier
     * zero-store assuming a carry-elided later store would commit the slot). */
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!ec->reachable[bi]) {
            continue;
        }
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, jit_block_id((int32_t)bi));
        MJCarry *cy = &ec->carries[bi];
        if (cy->ncarry == 0 || cy->npreds == 0) {
            cy->split_entry = 0;
            continue;
        }
        uint8_t kept = 0;
        for (uint8_t j = 0; j < cy->ncarry; j++) {
            _PyJitLoc dst = ec->ballocs[bi].loc[cy->load_ins[j]];
            if (!mj_carry_dst_ok(ec, ir, &ec->ballocs[bi], cy->load_ins[j],
                                 pin_tstate, pin_frame)) {
                continue;
            }
            int dup_dst = 0;
            for (uint8_t q = 0; q < kept; q++) {
                if (_PyJitLoc_Equal(ec->ballocs[bi].loc[cy->load_ins[q]], dst)) {
                    dup_dst = 1;
                    break;
                }
            }
            if (dup_dst) {
                continue;
            }
            int all_edges_ok = 1;
            for (uint8_t e = 0; e < cy->npreds; e++) {
                const MJCarryEdge *ce = &cy->edges[e];
                if (ce->pred_case >= 0) {
                    if (ce->is_second[j] && ec->max_slots >= 32768u) {
                        all_edges_ok = 0;
                        break;
                    }
                    continue;
                }
                _PyJitLoc src = ec->ballocs[ce->pred].loc[ce->src_ref[j]];
                int src_ok = (src.where == _PyJIT_LOC_GPR ||
                              src.where == _PyJIT_LOC_FPR ||
                              src.where == _PyJIT_LOC_CONST);
                if (!src_ok) {
                    all_edges_ok = 0;
                    break;
                }
                if (!mj_branch_edge_can_move(ec, ce->pred, (int32_t)bi) &&
                    !_PyJitLoc_Equal(src, dst)) {
                    all_edges_ok = 0;
                    break;
                }
            }
            if (!all_edges_ok) {
                continue;
            }
            if (kept != j) {
                cy->is_frame_slot[kept] = cy->is_frame_slot[j];
                cy->has_deferred_mem[kept] = cy->has_deferred_mem[j];
                cy->tpl_slot[kept] = cy->tpl_slot[j];
                cy->load_ins[kept] = cy->load_ins[j];
                cy->snap_until[kept] = cy->snap_until[j];
                cy->overwrite_ins[kept] = cy->overwrite_ins[j];
                cy->skip_clear_ins[kept] = cy->skip_clear_ins[j];
                for (uint8_t e = 0; e < cy->npreds; e++) {
                    cy->edges[e].store_ins[kept] = cy->edges[e].store_ins[j];
                    cy->edges[e].src_ref[kept] = cy->edges[e].src_ref[j];
                    cy->edges[e].need_mem[kept] = cy->edges[e].need_mem[j];
                    cy->edges[e].is_second[kept] = cy->edges[e].is_second[j];
                    cy->edges[e].starts_zero[kept] = cy->edges[e].starts_zero[j];
                }
            }
            kept++;
        }
        cy->ncarry = kept;
        if (kept == 0) {
            cy->split_entry = 0;
            continue;
        }
        mj_finalize_block_carries(ec, bi, kept);
    }

    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!ec->reachable[bi]) {
            continue;
        }
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, jit_block_id((int32_t)bi));
        if (_PyJitIR_NIns(ir) > 0) {
            mj_mark_dead_frame_stores_respecting_commits(ec, bi);
            mj_mark_dead_tpl_stores(ec, bi);
            mj_skip_dead_pure_ops(ec, bi);
        }
    }

    mj_dse_cross_block_frame_stores(ec);

#if !defined(NDEBUG) || defined(Py_DEBUG)
    /* Verifier V60: pre-emission validation of finalized edge-carry skip plan.
     * Any carried frame slot whose predecessor memory store is skipped
     * (!need_mem) must have a valid overwrite before any frame observer and
     * must not be an MJ_STORE_COMMIT_POINT. */
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!ec->reachable[bi] || !ec->carries[bi].active) {
            continue;
        }
        JitBlockId bid = jit_block_id((int32_t)bi);
        const MJCarry *cy = &ec->carries[bi];
        for (uint8_t j = 0; j < cy->ncarry; j++) {
            if (!cy->is_frame_slot[j]) {
                continue;
            }
            for (uint8_t e = 0; e < cy->npreds; e++) {
                const MJCarryEdge *ce = &cy->edges[e];
                if (ce->pred_case < 0 && !ce->need_mem[j]) {
                    assert(mj_fslot_overwritten_before_observe(
                        ec, bid, (uint32_t)cy->load_ins[j], cy->tpl_slot[j],
                        0, 0, NULL, NULL));
                    assert(!mj_store_decision_is_commit(
                        mj_store_decision(&ec->snap_plan,
                                          (uint32_t)ce->pred,
                                          ce->store_ins[j])));
                }
            }
        }
    }
    /* Verify MJStoreDecision hot-path invariants directly after edge-carry
     * and intra/cross-block DSE: every MJ_STORE_COMMIT_POINT must remain
     * emitted, and every deferred/redundant decision must be skipped. */
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!ec->reachable[bi]) {
            continue;
        }
        const MJSnapBlockPlan *bp = mj_snap_block_plan(&ec->snap_plan, bi);
        if (bp == NULL || bp->decisions == NULL) {
            continue;
        }
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, jit_block_id((int32_t)bi));
        uint32_t nins = _PyJitIR_NIns(ir);
        const uint8_t *sk = ec->ballocs[bi].skip;
        for (uint32_t k = 0; k < nins; k++) {
            MJStoreDecision dec = (MJStoreDecision)bp->decisions[k];
            if (dec == MJ_STORE_COMMIT_POINT) {
                assert(sk == NULL || !sk[k]);
            }
            else if (mj_store_decision_is_skipped(dec)) {
                assert(sk != NULL && sk[k]);
            }
        }
    }
#endif
}

/* Remap a tpl_slot bitmask through `remap[0..orig_max)` atomically. */
static uint64_t
mj_remap_tpl_mask(uint64_t mask, const int16_t *remap, uint32_t orig_max)
{
    uint64_t out = 0;
    for (uint32_t s = 0; s < orig_max && s < MJ_EBB_MAX_TPL; s++) {
        if ((mask & (1ULL << s)) != 0 &&
            remap[s] >= 0 && remap[s] < MJ_EBB_MAX_TPL)
        {
            out |= (1ULL << (uint32_t)remap[s]);
        }
    }
    return out;
}

/* Compact template spill slot indices after dead-store and carry skipping so
 * unused slots do not inflate every call's C stack frame.  Assigns physical
 * stack slots [0..phys_slots) first, then distinct logical indices
 * [phys_slots..virt_slots) for carry-only skipped tpl_slots, and remaps every
 * instruction immediate, carry slot, cache/epoch metadata, and liveness mask
 * atomically through the same mapping. */
static void
mj_compact_tpl_slots(MJEmitCtx *ec)
{
    MJMethod *m = ec->m;
    uint32_t orig_max = m->plan.max_tpl_slots;
    if (orig_max == 0) {
        return;
    }
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (ec->reachable[bi] &&
            _PyMethodCfg_TermKind(m, jit_block_id((int32_t)bi)) == MJ_TERM_MATERIALIZE)
        {
            return;
        }
    }
    int16_t *remap = _PyJitZone_Alloc(&m->zone, (size_t)orig_max * sizeof(int16_t));
    if (remap == NULL) {
        return;
    }
    for (uint32_t i = 0; i < orig_max; i++) {
        remap[i] = -1;
    }
    int16_t next_slot = 0;
#define MJ_MARK_TPL_SLOT(sl)                                            \
    do {                                                                \
        int16_t _s = (sl);                                              \
        if (_s >= 0 && (uint32_t)_s < orig_max && remap[_s] < 0) {      \
            remap[_s] = next_slot++;                                    \
        }                                                               \
    } while (0)
    /* When leaf_entry may be emitted, mj_alloc_leaf_entry / mj_emit_leaf_entry
     * re-emits hot blocks without Pass 1's ba->skip[] carry elision, so every
     * TplStore/TplLoad (including ones skipped in normal codegen) must share
     * the same compacted slot mapping.  Visit hot blocks before cold blocks so
     * hot/leaf tpl slots receive the lowest compacted indices. */
    int keep_skipped = (m->plan.can_leaf_entry != 0);
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t bi = 0; bi < nb; bi++) {
            if (!ec->reachable[bi]) {
                continue;
            }
            JitBlockId bid = jit_block_id((int32_t)bi);
            if (_PyMethodCfg_IsCold(m, bid) != pass) {
                continue;
            }
            const BlockAlloc *ba = &ec->ballocs[bi];
            JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, bid));
            for (uint32_t k = 0; k < sp.n; k++) {
                if (!keep_skipped && ba->skip != NULL && ba->skip[k]) {
                    continue;
                }
                uint16_t op = sp.ins[k].op;
                if (op == _PyJIT_OP_tpl_Store || op == _PyJIT_OP_tpl_Load) {
                    MJ_MARK_TPL_SLOT((int16_t)sp.ins[k].imm);
                }
            }
            const MJCarry *cy = &ec->carries[bi];
            if (cy->active && cy->split_entry) {
                for (uint8_t j = 0; j < cy->ncarry; j++) {
                    if (!cy->is_frame_slot[j]) {
                        MJ_MARK_TPL_SLOT((int16_t)sp.ins[cy->load_ins[j]].imm);
                    }
                }
            }
            MJFastRetInfo fr = _PyMethodCfg_FastRet(m, bid);
            if (fr.kind >= 1) {
                MJ_MARK_TPL_SLOT(fr.slot0);
            }
            if (fr.kind == 2) {
                MJ_MARK_TPL_SLOT(fr.slot1);
            }
            MJTermKind term = _PyMethodCfg_TermKind(m, bid);
            if (term == MJ_TERM_EXIT_DISPATCH) {
                const MJTermDispatch *dp = _PyMethodCfg_TermDispatch(m, bid);
                if (dp->fast_call || dp->leaf_call) {
                    MJ_MARK_TPL_SLOT(dp->ret_tpl0);
                    MJ_MARK_TPL_SLOT(dp->ret_tpl1);
                }
            }
            else if (term == MJ_TERM_CASES) {
                const MJTermCases *cs = _PyMethodCfg_TermCases(m, bid);
                for (int ci = 0; ci < cs->ncases; ci++) {
                    MJ_MARK_TPL_SLOT(cs->payload_slot[ci]);
                    MJ_MARK_TPL_SLOT(cs->second_slot[ci]);
                }
            }
        }
    }
    int16_t phys_slots = next_slot;
    if ((uint32_t)phys_slots >= orig_max) {
        return;
    }
    /* Assign distinct logical indices above phys_slots (never consuming stack
     * frame space) to any remaining skipped/carry-only tpl_slots so neither
     * skipped IR immediates nor tpl_live_in/out masks can collide with
     * compacted physical indices. */
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!ec->reachable[bi]) {
            continue;
        }
        JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, jit_block_id((int32_t)bi)));
        for (uint32_t k = 0; k < sp.n; k++) {
            uint16_t op = sp.ins[k].op;
            if (op == _PyJIT_OP_tpl_Store || op == _PyJIT_OP_tpl_Load) {
                MJ_MARK_TPL_SLOT((int16_t)sp.ins[k].imm);
            }
        }
        const MJCarry *cy = &ec->carries[bi];
        if (cy->active) {
            for (uint8_t j = 0; j < cy->ncarry; j++) {
                if (!cy->is_frame_slot[j]) {
                    MJ_MARK_TPL_SLOT((int16_t)cy->tpl_slot[j]);
                }
            }
        }
    }
#ifndef NDEBUG
    int16_t virt_slots = next_slot;
#endif
#undef MJ_MARK_TPL_SLOT
#define MJ_REMAP_TPL_SLOT(sl)                                           \
    do {                                                                \
        if ((sl) >= 0 && (uint32_t)(sl) < orig_max && remap[(sl)] >= 0) \
            (sl) = remap[(sl)];                                         \
    } while (0)
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!ec->reachable[bi]) {
            continue;
        }
        JitBlockId bid = jit_block_id((int32_t)bi);
        _PyJitIR *ir = _PyMethodCfg_BlockIRMut(m, bid);
        _PyJitIR_RemapTplSlots(ir, remap, orig_max);
        MJFastRetInfo fr = _PyMethodCfg_FastRet(m, bid);
        if (fr.kind >= 1) {
            int16_t s0 = fr.slot0;
            int16_t s1 = fr.slot1;
            MJ_REMAP_TPL_SLOT(s0);
            if (fr.kind == 2) {
                MJ_REMAP_TPL_SLOT(s1);
            }
            if (s0 != fr.slot0 || s1 != fr.slot1) {
                _PyMethodCfg_SetFastRet(m, bid, fr.kind, s0, s1);
            }
        }
        MJTermKind term = _PyMethodCfg_TermKind(m, bid);
        if (term == MJ_TERM_EXIT_DISPATCH) {
            MJTermDispatch dp = *_PyMethodCfg_TermDispatch(m, bid);
            if (dp.fast_call || dp.leaf_call) {
                int16_t old0 = dp.ret_tpl0;
                int16_t old1 = dp.ret_tpl1;
                MJ_REMAP_TPL_SLOT(dp.ret_tpl0);
                MJ_REMAP_TPL_SLOT(dp.ret_tpl1);
                if (dp.ret_tpl0 != old0 || dp.ret_tpl1 != old1) {
                    _PyMethodCfg_UpdateDispatch(m, bid, &dp);
                }
            }
        }
        else if (term == MJ_TERM_CASES) {
            MJTermCases cs = *_PyMethodCfg_TermCases(m, bid);
            int32_t succs[MJ_MAX_CASES];
            int changed_cs = 0;
            for (int ci = 0; ci < cs.ncases; ci++) {
                succs[ci] = _PyMethodCfg_SuccTarget(m, bid, ci).raw;
                int16_t op0 = cs.payload_slot[ci];
                int16_t os0 = cs.second_slot[ci];
                MJ_REMAP_TPL_SLOT(cs.payload_slot[ci]);
                MJ_REMAP_TPL_SLOT(cs.second_slot[ci]);
                if (cs.payload_slot[ci] != op0 || cs.second_slot[ci] != os0) {
                    changed_cs = 1;
                }
            }
            if (changed_cs) {
                _PyMethodCfg_SetCases(m, bid, cs.call_op, cs.call_args,
                                      cs.call_nargs, cs.call_out_slot,
                                      cs.ncases, cs.drain_after, succs,
                                      cs.payload_slot, cs.second_slot);
                if (cs.writes_slots_direct) {
                    _PyMethodCfg_MarkCasesWritesSlotsDirect(m, bid);
                }
            }
        }
        MJCarry *cy = &ec->carries[bi];
        if (cy->active) {
            for (uint8_t j = 0; j < cy->ncarry; j++) {
                if (!cy->is_frame_slot[j]) {
                    uint16_t s = cy->tpl_slot[j];
                    if ((uint32_t)s < orig_max && remap[s] >= 0) {
                        cy->tpl_slot[j] = (uint16_t)remap[s];
                    }
                }
            }
        }
    }
#undef MJ_REMAP_TPL_SLOT
    m->plan.cache_tpl_mask = mj_remap_tpl_mask(m->plan.cache_tpl_mask, remap, orig_max);
    if (m->plan.epoch_tpl_slot_plus1 != 0) {
        uint32_t es = (uint32_t)(m->plan.epoch_tpl_slot_plus1 - 1u);
        if (es < orig_max && remap[es] >= 0) {
            m->plan.epoch_tpl_slot_plus1 = (uint16_t)(remap[es] + 1);
        }
        else {
            m->plan.epoch_tpl_slot_plus1 = 0;
        }
    }
    if (ec->tpl_live_in != NULL && ec->tpl_live_out != NULL) {
        for (uint32_t bi = 0; bi < nb; bi++) {
            ec->tpl_live_in[bi] = mj_remap_tpl_mask(
                ec->tpl_live_in[bi], remap, orig_max);
            ec->tpl_live_out[bi] = mj_remap_tpl_mask(
                ec->tpl_live_out[bi], remap, orig_max);
        }
    }
    m->plan.max_tpl_slots = (uint32_t)phys_slots;
#ifndef NDEBUG
    uint64_t valid_mask = ((uint32_t)virt_slots >= MJ_EBB_MAX_TPL)
        ? ~0ULL
        : ((1ULL << (uint32_t)virt_slots) - 1u);
    assert((m->plan.cache_tpl_mask & ~valid_mask) == 0);
    if (ec->tpl_live_in != NULL && ec->tpl_live_out != NULL) {
        for (uint32_t bi = 0; bi < nb; bi++) {
            assert((ec->tpl_live_in[bi] & ~valid_mask) == 0);
            assert((ec->tpl_live_out[bi] & ~valid_mask) == 0);
        }
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!ec->reachable[bi]) {
            continue;
        }
        const BlockAlloc *ba = &ec->ballocs[bi];
        JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, jit_block_id((int32_t)bi)));
        for (uint32_t k = 0; k < sp.n; k++) {
            if (!keep_skipped && ba->skip != NULL && ba->skip[k]) {
                continue;
            }
            uint16_t op = sp.ins[k].op;
            if (op == _PyJIT_OP_tpl_Store || op == _PyJIT_OP_tpl_Load) {
                assert(sp.ins[k].imm >= 0 &&
                       (uint32_t)sp.ins[k].imm < m->plan.max_tpl_slots);
            }
        }
    }
#endif
}

static int
mj_leaf_check_block_ir(const MJMethod *m, JitBlockId bid,
                       uint32_t *read_slots, uint32_t *written_slots,
                       uint32_t *closed_slots, int *closed_unknown,
                       int *uses_fn, int *max_tpl)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t nins = sp.n;
    for (uint32_t k = 0; k < nins; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        uint16_t op = ins->op;
        const _PyJitOpInfo *info = &_PyJit_Ops[op];
        if (info->lowering != _PyJIT_LOWER_MACHINE ||
            (info->aspects & (_PyJIT_ASPECT_METHOD_FORBIDDEN |
                              _PyJIT_ASPECT_LINK_WRITER)) != 0 ||
            (info->mem_kind == _PyJIT_MEMKIND_RAW &&
             info->mem_role != _PyJIT_MEM_LOAD) ||
            op == _PyJIT_OP_frame_MarkDeparture ||
            op == _PyJIT_OP_frame_Allocate ||
            (info->effects & (_PyJIT_EFFECT_runs_python |
                              _PyJIT_EFFECT_switches_frame |
                              _PyJIT_EFFECT_allocates |
                              _PyJIT_EFFECT_polls)) != 0) {
            return 0;
        }
        if (info->mem_kind == _PyJIT_MEMKIND_TPL) {
            if (ins->imm < 0 || ins->imm >= 8) {
                return 0;
            }
            if ((int)ins->imm > *max_tpl) {
                *max_tpl = (int)ins->imm;
            }
            continue;
        }
        const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
        if (op == _PyJIT_OP_own_Close) {
            int tracked = 0;
            if (ins->nargs >= 1 && a[0] < k) {
                const _PyJitIns *src = &sp.ins[a[0]];
                if (src->op == _PyJIT_OP_frame_LoadSlot &&
                    src->imm >= 0 && src->imm < 32) {
                    const _PyJitRef *sa = _PyJitSpan_Operands(sp, src);
                    if (src->nargs >= 1 && sa[0] < a[0] &&
                        sp.ins[sa[0]].op == _PyJIT_OP_core_Frame) {
                        *closed_slots |= (1u << (uint32_t)src->imm);
                        tracked = 1;
                    }
                }
            }
            if (!tracked) {
                *closed_unknown = 1;
            }
        }
        int is_rc = (info->aspects & _PyJIT_ASPECT_RC) != 0;
        if (!is_rc && (info->effects & _PyJIT_EFFECT_writes) != 0) {
            if (!(op == _PyJIT_OP_frame_WriteSlot &&
                  ins->nargs == 2 && a[0] < nins &&
                  sp.ins[a[0]].op == _PyJIT_OP_core_Frame &&
                  ins->imm >= 0 && ins->imm < m->plan.leaf_nslots)) {
                return 0;
            }
            *written_slots |= (1u << (uint32_t)ins->imm);
        }
        for (uint8_t j = 0; j < ins->nargs; j++) {
            if (a[j] >= nins) {
                continue;
            }
            uint16_t aop = sp.ins[a[j]].op;
            if (aop == _PyJIT_OP_core_Frame) {
                if (j == 0 && _PyJitOp_IsFrameSlotOp(op) &&
                    ins->imm >= 0 && ins->imm < m->plan.leaf_nslots) {
                    if (op == _PyJIT_OP_frame_LoadSlot ||
                        (op == _PyJIT_OP_frame_WriteSlot &&
                         ins->rep != _PyJIT_REP_NONE)) {
                        *read_slots |= (1u << (uint32_t)ins->imm);
                    }
                    if (op == _PyJIT_OP_frame_WriteSlot) {
                        *written_slots |= (1u << (uint32_t)ins->imm);
                    }
                }
                else if (j == 0 && op == _PyJIT_OP_frame_LoadHdr &&
                         ins->field == _PyJIT_FIELD_Frame_funcobj) {
                    *uses_fn = 1;
                }
                else {
                    return 0;
                }
            }
            else if (aop == _PyJIT_OP_core_Thread) {
                if (!(j == 0 && op == _PyJIT_OP_thread_Load)) {
                    return 0;
                }
            }
        }
    }
    return 1;
}

static int
mj_leaf_enqueue(const MJMethod *m, int32_t *orig_to_leaf, MJLeafBlock *lblocks,
                uint32_t *nleaf, int32_t bid)
{
    if (bid < 0 || _PyMethodCfg_IsCold(m, jit_block_id(bid)) ||
        orig_to_leaf[bid] >= 0) {
        return 1;
    }
    if (*nleaf >= MJ_LEAF_MAX_BLOCKS) {
        return 0;
    }
    orig_to_leaf[bid] = (int32_t)(*nleaf);
    lblocks[(*nleaf)++] = (MJLeafBlock){ .orig_bid = bid, .label = -1 };
    return 1;
}

static int
mj_leaf_collect_blocks(const MJMethod *m, int32_t *orig_to_leaf,
                       MJLeafBlock *lblocks, uint32_t *out_nleaf,
                       uint32_t *out_read, uint32_t *out_written,
                       int *out_is_rec, int *out_calls_other,
                       int *out_uses_fn, int *out_max_tpl)
{
    uint32_t nleaf = 0, nrets = 0, read_slots = 0, written_slots = 0;
    uint32_t closed_slots = 0;
    int closed_unknown = 0;
    int is_rec = 0, calls_other = 0, uses_fn = 0, max_tpl = -1;
    (void)mj_leaf_enqueue(m, orig_to_leaf, lblocks, &nleaf, m->winfo[2].entry_block);

    for (uint32_t li = 0; li < nleaf; li++) {
        MJLeafBlock *lb = &lblocks[li];
        JitBlockId bid = jit_block_id(lb->orig_bid);
        int32_t bpw = _PyMethodCfg_PyWord(m, bid);
        if (bpw >= 0 &&
            m->winfo[bpw].handler == ROP_HANDLER_Return_Empty) {
            uint16_t rslot = (uint16_t)IR_A(m->words[bpw]);
            if (rslot >= m->plan.leaf_nslots) {
                return 0;
            }
            lb->is_return = 1;
            lb->ret_slot = rslot;
            read_slots |= (1u << rslot);
            nrets++;
            continue;
        }
        if (!mj_leaf_check_block_ir(m, bid, &read_slots, &written_slots,
                                    &closed_slots, &closed_unknown,
                                    &uses_fn, &max_tpl)) {
            return 0;
        }
        uint16_t ng = _PyMethodCfg_NumGuards(m, bid);
        for (uint16_t g = 0; g < ng; g++) {
            if (!mj_leaf_enqueue(m, orig_to_leaf, lblocks, &nleaf,
                                 _PyMethodCfg_GuardTarget(m, bid, g).v)) {
                return 0;
            }
        }
        switch (_PyMethodCfg_TermKind(m, bid)) {
            case MJ_TERM_JUMP:
                if (!mj_leaf_enqueue(m, orig_to_leaf, lblocks, &nleaf,
                                     _PyMethodCfg_Succ(m, bid, 0).v)) {
                    return 0;
                }
                break;
            case MJ_TERM_JUMP_WARM: {
                PyInterpreterState *interp = _PyInterpreterState_GET();
                if (interp != NULL &&
                    interp->ceval.jit_config.trace_mode == _PyTRACE_ALWAYS) {
                    return 0;
                }
                if (_PyJitOsr_BackedgeHasActiveTrace(
                        m->exec, _PyMethodCfg_TermJumpWarm(m, bid)->word)) {
                    return 0;
                }
                if (!mj_leaf_enqueue(m, orig_to_leaf, lblocks, &nleaf,
                                     _PyMethodCfg_Succ(m, bid, 0).v)) {
                    return 0;
                }
                break;
            }
            case MJ_TERM_BRANCH:
                if (!mj_leaf_enqueue(m, orig_to_leaf, lblocks, &nleaf,
                                     _PyMethodCfg_Succ(m, bid, 0).v) ||
                    !mj_leaf_enqueue(m, orig_to_leaf, lblocks, &nleaf,
                                     _PyMethodCfg_Succ(m, bid, 1).v)) {
                    return 0;
                }
                break;
            case MJ_TERM_EXIT_INTERPRET:
            case MJ_TERM_EXIT_MISS:
            case MJ_TERM_EXIT_RAISE:
            case MJ_TERM_EXIT_REDIRECT:
                break;
            case MJ_TERM_EXIT_DISPATCH: {
                const MJTermDispatch *dp = _PyMethodCfg_TermDispatch(m, bid);
                if (!dp->leaf_call ||
                    dp->dst_slot >= m->plan.leaf_nslots ||
                    dp->ret_w >= m->nwords ||
                    !m->winfo[dp->ret_w].is_head ||
                    !m->winfo[dp->ret_w].lowered ||
                    m->winfo[dp->ret_w].entry_block < 0) {
                    return 0;
                }
                if (dp->leaf_is_self) {
                    if (calls_other) {
                        return 0;
                    }
                    is_rec = 1;
                }
                else {
                    if (is_rec || dp->leaf_callee_exec == NULL ||
                        !dp->leaf_callee_exec->jit_leaf_pure) {
                        return 0;
                    }
                    calls_other = 1;
                }
                written_slots |= (1u << dp->dst_slot);
                uint8_t f0 = dp->leaf_is_bound ? 1 : 0;
                for (uint8_t ai = f0; ai < dp->leaf_argc; ai++) {
                    if (dp->leaf_arg_slots[ai] >= m->plan.leaf_nslots) {
                        return 0;
                    }
                    read_slots |= (1u << dp->leaf_arg_slots[ai]);
                }
                if (!mj_leaf_enqueue(m, orig_to_leaf, lblocks, &nleaf,
                                     m->winfo[dp->ret_w].entry_block)) {
                    return 0;
                }
                break;
            }
            default:
                return 0;
        }
    }
    if (nrets == 0) {
        return 0;
    }
    /* Leaf execution elides all own.Dup/own.Close ops and runs strictly
     * borrowed.  Because a leaf cannot allocate or mutate heap containers, the
     * only way an elided own.Close could drop an object's refcount to zero is
     * when a parameter slot (potentially holding a uniquely-referenced caller
     * temporary) is overwritten without being statically proven uncounted. */
    uint32_t param_mask = (m->code->co_argcount >= 32)
        ? ~0u : ((1u << (uint32_t)m->code->co_argcount) - 1u);
    if ((written_slots & param_mask) != 0 &&
        (closed_unknown || (closed_slots & param_mask) != 0)) {
        return 0;
    }
    uint32_t leaf_nins = 0;
    for (uint32_t li = 0; li < nleaf; li++) {
        if (!lblocks[li].is_return) {
            leaf_nins += _PyJitIR_NIns(_PyMethodCfg_BlockIR(
                m, jit_block_id(lblocks[li].orig_bid)));
        }
    }
    if (is_rec ? (nleaf > 24 || leaf_nins > 300)
               : (nleaf > 16 || leaf_nins > 180)) {
        return 0;
    }
    *out_nleaf = nleaf;
    *out_read = read_slots;
    *out_written = written_slots;
    *out_is_rec = is_rec;
    *out_calls_other = calls_other;
    *out_uses_fn = uses_fn;
    *out_max_tpl = max_tpl;
    return 1;
}

static void
mj_alloc_leaf_entry(MJEmitCtx *ec, int pin_tstate, int pin_frame,
                    uint32_t base_reserved)
{
    MJMethod *m = ec->m;
    _PyJitCodegen *c = &ec->c;
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    m->plan.has_leaf_entry = 0;
    m->plan.leaf_is_recursive = 0;
    m->plan.leaf_calls_other = 0;
    m->plan.leaf_uses_funcobj = 0;
    ec->nleaf_blocks = 0;
    ec->leaf_total_exits = 0;
    if (!m->plan.has_fast_entry || !m->plan.can_leaf_entry || m->nwords <= 2 ||
        !m->winfo[2].is_head || !m->winfo[2].lowered ||
        m->winfo[2].entry_block < 0 ||
        _PyMethodCfg_IsCold(m, jit_block_id(m->winfo[2].entry_block))) {
        return;
    }
    int32_t *orig_to_leaf = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(int32_t));
    MJLeafBlock *lblocks = _PyJitZone_Alloc(
        &m->zone, (size_t)MJ_LEAF_MAX_BLOCKS * sizeof(MJLeafBlock));
    if (orig_to_leaf == NULL || lblocks == NULL) {
        return;
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        orig_to_leaf[bi] = -1;
    }
    uint32_t nleaf = 0, read_slots = 0, written_slots = 0;
    int is_rec = 0, calls_other = 0, uses_fn = 0, max_tpl = -1;
    if (!mj_leaf_collect_blocks(m, orig_to_leaf, lblocks, &nleaf,
                                &read_slots, &written_slots,
                                &is_rec, &calls_other, &uses_fn, &max_tpl)) {
        return;
    }

    uint32_t leaf_reserved = (1u << pin_tstate) | (1u << pin_frame);
    uint32_t sysv_callees = (_PyJitTarget_CAbi.preserved[_PyJIT_GPR] &
                             _PyJitTarget_Regs[_PyJIT_GPR].allocatable) &
                            ~leaf_reserved;
    leaf_reserved |= is_rec ? (1u << _PyMethodTarget_PinLocalReg(1)) : sysv_callees;
    c->reserved_gprs = leaf_reserved;
    uint32_t leaf_used_gpr = 0, leaf_max_spills = 0;
    int leaf_exits = 0, alloc_ok = 1;
    for (uint32_t li = 0; li < nleaf && alloc_ok; li++) {
        MJLeafBlock *lb = &lblocks[li];
        if (lb->is_return) {
            continue;
        }
        JitBlockId bid = jit_block_id(lb->orig_bid);
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        uint32_t nins = _PyJitIR_NIns(ir);
        leaf_exits += (int)_PyMethodCfg_NumGuards(m, bid);
        if (nins == 0) {
            continue;
        }
        BlockAlloc *lba = &lb->ba;
        lba->end = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(uint32_t));
        lba->uses = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(uint16_t));
        lba->loc = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(_PyJitLoc));
        if (lba->end == NULL || lba->uses == NULL || lba->loc == NULL) {
            alloc_ok = 0;
            break;
        }
        memset(lba->uses, 0, (size_t)nins * sizeof(uint16_t));
        bind_block_alloc(c, ir, lba);
        _PyJitAlloc_Intervals(c);
        extend_term_uses(c, m, bid, NULL);
        _PyJitAlloc_Allocate(c);
        if (c->a.failed) {
            c->a.failed = 0;
            alloc_ok = 0;
            break;
        }
        lba->cur = c->cur;
        lba->holds = c->holds;
        lba->nholds = c->nholds;
        lba->nspills = c->nspills;
        for (uint32_t k = 0; k < nins; k++) {
            if (lba->loc[k].where == _PyJIT_LOC_GPR) {
                leaf_used_gpr |= (1u << lba->loc[k].reg);
            }
            else if (lba->loc[k].where == _PyJIT_LOC_CONST) {
                uint16_t gi = const_pool_add(&m->zone, &ec->cpool,
                                             c->consts[lba->loc[k].spill]);
                if (gi == UINT16_MAX) {
                    alloc_ok = 0;
                    break;
                }
                lba->loc[k].spill = gi;
            }
        }
        for (uint32_t hi = 0; hi < lba->nholds; hi++) {
            if (lba->holds[hi].reg >= 0 &&
                _PyJitCodegen_Class(ir, lba->holds[hi].value) == _PyJIT_GPR) {
                leaf_used_gpr |= (1u << lba->holds[hi].reg);
            }
        }
        if (c->nspills > leaf_max_spills) {
            leaf_max_spills = c->nspills;
        }
        if (c->nholds > ec->max_live) {
            ec->max_live = c->nholds;
        }
    }
    c->reserved_gprs = base_reserved;
    if (!alloc_ok) {
        return;
    }

    uint32_t lsaved = _PyJitTarget_SavedRegs(&_PyJitTarget_TailAbi) |
                      (1u << pin_frame) | (leaf_used_gpr & sysv_callees);
    if (is_rec) {
        lsaved |= (1u << _PyMethodTarget_PinLocalReg(1));
    }
    int lnpushes = _Py_popcount32(lsaved);
    uint32_t used_mask = read_slots | written_slots |
        ((m->plan.leaf_argc > 0) ? ((1u << m->plan.leaf_argc) - 1u) : 0u);
    uint32_t max_slot = 0;
    for (uint32_t s = 0; s < m->plan.leaf_nslots; s++) {
        if (used_mask & (1u << s)) {
            max_slot = s + 1;
        }
    }
    uint32_t base_off = (leaf_max_spills > 0)
        ? (uint32_t)_Py_SIZE_ROUND_UP(_PyTRACE_FRAME_SPILLS + 8 * leaf_max_spills, 16)
        : 0;
    uint32_t leaf_ntpl = (max_tpl >= 0) ? (uint32_t)(max_tpl + 1) : 0u;
    uint32_t leaf_tpl_off = base_off;
    uint32_t frame_data_off = leaf_tpl_off + 8u * leaf_ntpl;
    int need_hdr = uses_fn || calls_other;
#if SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    static_assert(offsetof(_PyInterpreterFrame, f_funcobj) == 16 &&
                  offsetof(_PyInterpreterFrame, slots) == 64,
                  "leaf fake-frame layout assumes f_funcobj at +16 and slots at +64");
#endif
    uint32_t lslots_off = need_hdr ? (frame_data_off + 48u) : frame_data_off;
    int32_t lr13_disp = need_hdr
        ? ((int32_t)frame_data_off - (int32_t)offsetof(_PyInterpreterFrame, f_funcobj))
        : ((int32_t)frame_data_off - (int32_t)offsetof(_PyInterpreterFrame, slots));
    uint32_t raw_leaf = lslots_off + 8u * max_slot;
    uint32_t labove = _PyJIT_TARGET_ENTRY_BYTES + 8u * (uint32_t)lnpushes;
    uint32_t lfsize = (!is_rec && !calls_other && raw_leaf == 0 &&
                       (labove & 15u) == 0)
        ? 0
        : (uint32_t)_Py_SIZE_ROUND_UP(labove + raw_leaf, 16) - labove;
    if (labove + lfsize > MJ_LEAF_MAX_FRAME) {
        return;
    }
    m->plan.has_leaf_entry = 1;
    m->plan.leaf_is_recursive = (uint8_t)is_rec;
    m->plan.leaf_calls_other = (uint8_t)calls_other;
    m->plan.leaf_uses_funcobj = (uint8_t)uses_fn;
    ec->leaf_blocks = lblocks;
    ec->orig_to_leaf = orig_to_leaf;
    ec->nleaf_blocks = nleaf;
    ec->leaf_saved_mask = lsaved;
    ec->leaf_npushes = lnpushes;
    ec->leaf_frame_size = lfsize;
    ec->leaf_tpl_off = leaf_tpl_off;
    ec->leaf_r13_disp = lr13_disp;
    ec->leaf_read_slots = read_slots;
    ec->leaf_total_exits = leaf_exits;
}

static void
mj_emit_leaf_stream(MJEmitCtx *ec, MJTrampolines *tramps,
                    ExitAliases *exit_aliases, int restore_cie)
{
    MJMethod *m = ec->m;
    _PyJitCodegen *c = &ec->c;
    if (c->a.failed || !m->plan.has_leaf_entry || ec->nleaf_blocks == 0) {
        return;
    }
    int leaf_rec_lbl = m->plan.leaf_is_recursive ? _PyJitAsm_Label(&c->a) : -1;
    int leaf_ret_lbl = _PyJitAsm_Label(&c->a);
    int leaf_bail_lbl = _PyJitAsm_Label(&c->a);
    int leaf_bail_early_lbl = _PyJitAsm_Label(&c->a);
    for (uint32_t li = 0; li < ec->nleaf_blocks; li++) {
        ec->leaf_blocks[li].label = _PyJitAsm_Label(&c->a);
    }
    uint32_t saved_frame_size = c->frame_size;
    uint32_t saved_out_bytes = c->out_bytes;
    uint32_t saved_spill_base = c->spill_base_off;
    int saved_npushes = c->npushes;
    uint8_t saved_pinned_owned_mask_reg = c->pinned_owned_mask_reg;
    c->frame_size = ec->leaf_frame_size;
    c->out_bytes = 0;
    c->spill_base_off = ec->leaf_tpl_off;
    c->npushes = ec->leaf_npushes;
    /* Frameless leaf prologues do not initialize pinned_owned_mask_reg
     * (and recursive leaves repurpose R14 for depth budget), so leaf lowering
     * must never read the outer method's pinned_owned_mask_reg. */
    c->pinned_owned_mask_reg = 0;
    _PyMethodTarget_EmitLeafOuterPrologue(
        c, &ec->me, tramps, restore_cie,
        ec->leaf_saved_mask, ec->leaf_npushes,
        ec->leaf_frame_size, ec->leaf_r13_disp, ec->leaf_read_slots,
        leaf_rec_lbl, leaf_bail_early_lbl, &ec->leaf_entry_off);
    for (uint32_t li = 0; li < ec->nleaf_blocks && !c->a.failed; li++) {
        const MJLeafBlock *lb = &ec->leaf_blocks[li];
        int next_lbl = (li + 1 < ec->nleaf_blocks)
            ? ec->leaf_blocks[li + 1].label : leaf_ret_lbl;
        _PyJitAsm_Bind(&c->a, lb->label);
        if (lb->is_return) {
            _PyMethodTarget_EmitLeafReturnBlock(
                c, lb->ret_slot, leaf_ret_lbl, next_lbl == leaf_ret_lbl);
            continue;
        }
        JitBlockId bid = jit_block_id(lb->orig_bid);
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        bind_block_emit(c, ir, &lb->ba);
        int first_exit = c->nexits;
        if (sp.n > 0) {
            memcpy(c->cur, c->loc, (size_t)sp.n * sizeof(_PyJitLoc));
            for (uint32_t k = 0; k < sp.n && !c->a.failed; k++) {
                c->at = k;
                _PyJitAlloc_Enter(c, k);
                if (_PyJit_Ops[sp.ins[k].op].aspects & _PyJIT_ASPECT_RC) {
                    if (sp.ins[k].rep != _PyJIT_REP_NONE) {
                        _PyJitRef v = _PyJitSpan_Operands(sp, &sp.ins[k])[0];
                        _PyJitTarget_Move(c, c->cur[k], c->cur[v], _PyJIT_GPR);
                    }
                    continue;
                }
                c->fuse_want = mj_plan_predicate_fuse(
                    c, m, bid, ir, NULL, NULL, k, 1, 0, NULL)
                    ? (_PyJitRef)k : _PyJIT_NO_REF;
                _PyJitCodegen_Lower(c, (_PyJitRef)k);
            }
        }
        uint16_t ng = _PyMethodCfg_NumGuards(m, bid);
        for (int e = first_exit; e < c->nexits; e++) {
            uint16_t snap = c->exits[e].snap;
            int32_t tgt_bid = (snap < ng) ? _PyMethodCfg_GuardTarget(m, bid, snap).v : -1;
            int32_t lidx = (tgt_bid >= 0) ? ec->orig_to_leaf[tgt_bid] : -1;
            int tgt_lbl = (lidx >= 0) ? ec->leaf_blocks[lidx].label : leaf_bail_lbl;
            record_exit_alias(c, &m->zone, exit_aliases, e, tgt_lbl);
        }
        if (c->a.failed) {
            break;
        }
        switch (_PyMethodCfg_TermKind(m, bid)) {
            case MJ_TERM_JUMP: {
                int32_t s0 = _PyMethodCfg_Succ(m, bid, 0).v;
                int32_t lidx = (s0 >= 0) ? ec->orig_to_leaf[s0] : -1;
                int tgt_lbl = (lidx >= 0) ? ec->leaf_blocks[lidx].label : leaf_bail_lbl;
                if (tgt_lbl != next_lbl) {
                    _PyJitTarget_Jump(c, tgt_lbl);
                }
                break;
            }
            case MJ_TERM_BRANCH: {
                int32_t s0 = _PyMethodCfg_Succ(m, bid, 0).v;
                int32_t s1 = _PyMethodCfg_Succ(m, bid, 1).v;
                int32_t tl = (s0 >= 0) ? ec->orig_to_leaf[s0] : -1;
                int32_t fl = (s1 >= 0) ? ec->orig_to_leaf[s1] : -1;
                int t_lbl = (tl >= 0) ? ec->leaf_blocks[tl].label : leaf_bail_lbl;
                int f_lbl = (fl >= 0) ? ec->leaf_blocks[fl].label : leaf_bail_lbl;
                _PyJitRef cond = _PyMethodCfg_TermBranch(m, bid)->cond;
                if (t_lbl == f_lbl) {
                    c->fused_value = _PyJIT_NO_REF;
                    c->fuse_want = _PyJIT_NO_REF;
                    if (t_lbl != next_lbl) {
                        _PyJitTarget_Jump(c, t_lbl);
                    }
                }
                else if (f_lbl == next_lbl) {
                    _PyJitTarget_BranchCond(c, cond, t_lbl, 1);
                }
                else if (t_lbl == next_lbl) {
                    _PyJitTarget_BranchCond(c, cond, f_lbl, 0);
                }
                else {
                    _PyJitTarget_BranchCond(c, cond, t_lbl, 1);
                    _PyJitTarget_Jump(c, f_lbl);
                }
                break;
            }
            case MJ_TERM_JUMP_WARM: {
                int32_t s0 = _PyMethodCfg_Succ(m, bid, 0).v;
                int32_t lidx = (s0 >= 0) ? ec->orig_to_leaf[s0] : -1;
                int tgt_lbl = (lidx >= 0) ? ec->leaf_blocks[lidx].label : leaf_bail_lbl;
                _PyMethodTarget_EmitLeafPollJump(c, leaf_bail_lbl, tgt_lbl, next_lbl);
                break;
            }
            case MJ_TERM_EXIT_DISPATCH: {
                const MJTermDispatch *dp = _PyMethodCfg_TermDispatch(m, bid);
                assert(dp->leaf_call);
                int32_t rbid = m->winfo[dp->ret_w].entry_block;
                int32_t lidx = (rbid >= 0) ? ec->orig_to_leaf[rbid] : -1;
                int tgt_lbl = (lidx >= 0) ? ec->leaf_blocks[lidx].label : leaf_bail_lbl;
                const _PyJitMethodBlockEmit *eb = &ec->me.blocks[bid.v];
                if (dp->leaf_is_self) {
                    _PyMethodTarget_EmitLeafSelfCall(
                        c, &ec->me, eb, leaf_rec_lbl, leaf_bail_lbl, tgt_lbl, next_lbl);
                }
                else {
                    _PyMethodTarget_EmitLeafOtherCall(
                        c, &ec->me, eb, tramps, leaf_bail_lbl, tgt_lbl, next_lbl);
                }
                break;
            }
            default:
                _PyJitTarget_Jump(c, leaf_bail_lbl);
                break;
        }
    }
    bind_block_emit(c, NULL, NULL);
    _PyMethodTarget_EmitLeafEpilogues(
        c, &ec->me, ec->leaf_saved_mask, ec->leaf_npushes, ec->leaf_frame_size,
        leaf_ret_lbl, leaf_bail_lbl, leaf_bail_early_lbl);
    c->frame_size = saved_frame_size;
    c->out_bytes = saved_out_bytes;
    c->spill_base_off = saved_spill_base;
    c->npushes = saved_npushes;
    c->pinned_owned_mask_reg = saved_pinned_owned_mask_reg;
}

static void
mj_sync_emit_desc(MJEmitCtx *ec, const _PyJitMethodWordEntry *word_entries)
{
    const MJMethod *m = ec->m;
    _PyJitMethodEmit *me = &ec->me;
    me->exec = m->exec;
    me->unit = m->unit;
    me->words = m->words;
    me->nwords = m->nwords;
    me->blocks = ec->emit_blocks;
    me->nblocks = (ec->emit_blocks != NULL) ? _PyMethodCfg_NumBlocks(m) : 0u;
    me->word_entries = word_entries;
    me->npinned_locals = m->plan.npinned_locals;
    for (int i = 0; i < MJ_MAX_PINNED_LOCALS; i++) {
        me->pinned_slot[i] = m->plan.pinned_slot[i];
        me->pinned_reg[i] = m->plan.pinned_reg[i];
    }
    me->pinned_owned_mask_reg = ec->pinned_owned_mask_reg;
    me->epoch_tpl_slot_plus1 = m->plan.epoch_tpl_slot_plus1;
    me->has_fast_entry = m->plan.has_fast_entry;
    me->has_fast_tuple2 = m->plan.has_fast_tuple2;
    me->fast_saved_mask = m->plan.fast_saved_mask;
    me->fast_mode_off = m->plan.fast_mode_off;
    me->has_leaf_entry = m->plan.has_leaf_entry;
    me->leaf_is_recursive = m->plan.leaf_is_recursive;
    me->leaf_calls_other = m->plan.leaf_calls_other;
    me->leaf_uses_funcobj = m->plan.leaf_uses_funcobj;
    me->leaf_argc = m->plan.leaf_argc;
    me->leaf_nslots = m->plan.leaf_nslots;
    me->has_viters = (m->regions.nviter_loops > 0) ? 1u : 0u;
    me->block_viter_mask = _PyMethodCfg_ViterMaskTable(m, &me->block_viter_cap);
}

static int
mj_compute_frame_layout(MJEmitCtx *ec, int has_any_call,
                        uint32_t used_gpr_mask, int *out_npushes,
                        uint32_t *out_area_off, uint32_t *out_slots_off,
                        uint32_t *out_spill_base_off)
{
    MJMethod *m = ec->m;
    int npushes;
    if (m->plan.has_fast_entry) {
        mj_sync_emit_desc(ec, NULL);
        m->plan.fast_saved_mask = _PyMethodTarget_ComputeFastSavedMask(&ec->me, used_gpr_mask);
        npushes = _Py_popcount32(m->plan.fast_saved_mask);
    }
    else {
        m->plan.fast_saved_mask = _PyJitTarget_SavedRegs(&_PyJitTarget_TailAbi);
        npushes = _Py_popcount32(m->plan.fast_saved_mask);
    }
    uint32_t spills_off = ec->max_out + _PyTRACE_FRAME_SPILLS;
    uint32_t area_off = spills_off + 8 * ec->max_spills;
    uint32_t slots_off;
    uint32_t spill_base_off;
    if (m->plan.has_fast_entry) {
        /* Method JIT pins tstate (R12) and frame (R13) and never touches the
         * trace-JIT [out..out+32) header slots.  Place fast_mode at max_out
         * (0 on x86-64) for compact [rsp] encodings and zero extra stack bytes
         * whenever spills/area are present. */
        m->plan.fast_mode_off = ec->max_out;
        if (ec->max_spills == 0 && ec->max_area == 0) {
            if (ec->max_slots > 0) {
                slots_off = (uint32_t)_Py_SIZE_ROUND_UP(ec->max_out + 8, 16);
                spill_base_off = (uint32_t)_Py_SIZE_ROUND_UP(slots_off + ec->max_slots, 16);
            }
            else {
                slots_off = ec->max_out + 8;
                spill_base_off = ec->max_out + 8;
            }
        }
        else {
            slots_off = (uint32_t)_Py_SIZE_ROUND_UP(area_off + ec->max_area, 16);
            spill_base_off = (uint32_t)_Py_SIZE_ROUND_UP(slots_off + ec->max_slots, 16);
        }
    }
    else {
        m->plan.fast_mode_off = 0;
        slots_off = (ec->max_spills == 0 && ec->max_area == 0)
            ? ec->max_out
            : (uint32_t)_Py_SIZE_ROUND_UP(area_off + ec->max_area, 16);
        spill_base_off = (uint32_t)_Py_SIZE_ROUND_UP(slots_off + ec->max_slots, 16);
    }
    uint32_t tpl_end_off = spill_base_off + 8 * m->plan.max_tpl_slots;
    uint32_t raw_frame = (uint32_t)_Py_SIZE_ROUND_UP(tpl_end_off, 16);
    uint32_t above = _PyJIT_TARGET_ENTRY_BYTES + 8 * (uint32_t)npushes;
    uint32_t frame_size = (!has_any_call && raw_frame == 0)
        ? 0
        : (uint32_t)_Py_SIZE_ROUND_UP(above + raw_frame, 16) - above;
    if (m->plan.has_fast_entry && above + frame_size > MJ_FAST_ENTRY_MAX_FRAME) {
        m->plan.has_fast_entry = 0;
        m->plan.has_fast_tuple2 = 0;
        m->plan.fast_saved_mask = _PyJitTarget_SavedRegs(&_PyJitTarget_TailAbi);
        npushes = _Py_popcount32(m->plan.fast_saved_mask);
        m->plan.fast_mode_off = 0;
        slots_off = (ec->max_spills == 0 && ec->max_area == 0)
            ? ec->max_out
            : (uint32_t)_Py_SIZE_ROUND_UP(area_off + ec->max_area, 16);
        spill_base_off = (uint32_t)_Py_SIZE_ROUND_UP(slots_off + ec->max_slots, 16);
        tpl_end_off = spill_base_off + 8 * m->plan.max_tpl_slots;
        raw_frame = (uint32_t)_Py_SIZE_ROUND_UP(tpl_end_off, 16);
        above = _PyJIT_TARGET_ENTRY_BYTES + 8 * (uint32_t)npushes;
        frame_size = (!has_any_call && raw_frame == 0)
            ? 0
            : (uint32_t)_Py_SIZE_ROUND_UP(above + raw_frame, 16) - above;
    }
    if (above + frame_size > MJ_MAX_FRAME) {
        return -1;
    }
    m->plan.frame_size = frame_size;
    ec->above = above;
    *out_npushes = npushes;
    *out_area_off = area_off;
    *out_slots_off = slots_off;
    *out_spill_base_off = spill_base_off;
    return 0;
}

static int
mj_cases_payload_abi_reg(const MJMethod *m, JitBlockId pbid,
                         int8_t pcase, int want_cls)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[_PyMethodCfg_TermCases(m, pbid)->call_op];
    if (info->outcomes == NULL || pcase < 0 || pcase >= info->ncases) {
        return -1;
    }
    const _PyTraceCOutcome *o = &info->outcomes[pcase];
    if (o->payload != _PyTRACE_PART_R0 && o->payload != _PyTRACE_PART_R1) {
        return -1;
    }
    _PyTraceCallLayout layout;
    if (_PyJitAbi_Classify(&_PyJitTarget_CAbi, &info->csig, &layout) < 0 ||
        layout.result_in_memory)
    {
        return -1;
    }
    int ridx = o->payload - _PyTRACE_PART_R0;
    if (ridx < 0 || ridx >= layout.nresult) {
        return -1;
    }
    _PyJitLoc at = layout.result[ridx].at;
    int cls = (at.where == _PyJIT_LOC_FPR) ? _PyJIT_FPR
            : (at.where == _PyJIT_LOC_GPR ? _PyJIT_GPR : -1);
    return (cls == want_cls) ? (int)at.reg : -1;
}

static int
mj_build_block_carry_hints(const MJEmitCtx *ec, uint32_t bi,
                           int8_t *hint_buf, uint32_t nins)
{
    const MJMethod *m = ec->m;
    JitBlockId bid = jit_block_id((int32_t)bi);
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    int any = 0;

    /* 1. Incoming carry preferences from predecessors (CASES ABI return regs
     *    and already-allocated JUMP/BRANCH predecessors, prioritizing
     *    non-fallthrough branch edges that cannot emit edge moves). */
    const MJCarry *cy = &ec->carries[bi];
    if (cy->ncarry > 0 && cy->npreds > 0) {
        for (uint8_t j = 0; j < cy->ncarry; j++) {
            uint16_t ld = cy->load_ins[j];
            if (ld >= nins) {
                continue;
            }
            int dst_cls = _PyJitCodegen_Class(ir, ld);
            int best_reg = -1;
            int best_prio = 0;
            for (uint8_t e = 0; e < cy->npreds; e++) {
                const MJCarryEdge *ce = &cy->edges[e];
                JitBlockId pbid = jit_block_id(ce->pred);
                if (ce->pred_case >= 0) {
                    if (!ce->is_second[j]) {
                        int r = mj_cases_payload_abi_reg(
                            m, pbid, ce->pred_case, dst_cls);
                        if (r >= 0 && 2 > best_prio) {
                            best_reg = r;
                            best_prio = 2;
                        }
                    }
                    continue;
                }
                const BlockAlloc *pba = &ec->ballocs[ce->pred];
                if (pba->loc == NULL ||
                    ce->src_ref[j] >= _PyJitIR_NIns(_PyMethodCfg_BlockIR(m, pbid)))
                {
                    continue;
                }
                _PyJitLoc sloc = pba->loc[ce->src_ref[j]];
                int scls = (sloc.where == _PyJIT_LOC_FPR) ? _PyJIT_FPR
                         : (sloc.where == _PyJIT_LOC_GPR ? _PyJIT_GPR : -1);
                if (scls != dst_cls) {
                    continue;
                }
                int prio = !mj_branch_edge_can_move(ec, ce->pred, (int32_t)bi) ? 3
                         : (!_PyMethodCfg_IsCold(m, pbid) ? 2 : 1);
                if (prio > best_prio) {
                    best_reg = (int)sloc.reg;
                    best_prio = prio;
                }
            }
            if (best_reg >= 0) {
                if (!any) {
                    memset(hint_buf, 0xFF, nins);
                    any = 1;
                }
                hint_buf[ld] = (int8_t)best_reg;
            }
        }
    }

    /* 2. Outgoing carry preferences toward already-allocated successors
     *    (e.g., loop headers when allocating a loop latch/backedge). */
    MJTermKind term = _PyMethodCfg_TermKind(m, bid);
    if (term == MJ_TERM_JUMP || term == MJ_TERM_BRANCH) {
        int ns = (term == MJ_TERM_BRANCH) ? 2 : 1;
        for (int si = 0; si < ns; si++) {
            int32_t dst = _PyMethodCfg_Succ(m, bid, si).v;
            if (dst < 0 || ec->ballocs[dst].loc == NULL) {
                continue;
            }
            const MJCarry *dcy = &ec->carries[dst];
            if (dcy->ncarry == 0) {
                continue;
            }
            const MJCarryEdge *ce = mj_find_carry_edge(dcy, (int32_t)bi, -1);
            if (ce == NULL) {
                continue;
            }
            for (uint8_t j = 0; j < dcy->ncarry; j++) {
                _PyJitRef sr = ce->src_ref[j];
                if (sr >= nins) {
                    continue;
                }
                _PyJitLoc dloc = ec->ballocs[dst].loc[dcy->load_ins[j]];
                int dcls = (dloc.where == _PyJIT_LOC_FPR) ? _PyJIT_FPR
                         : (dloc.where == _PyJIT_LOC_GPR ? _PyJIT_GPR : -1);
                if (dcls != _PyJitCodegen_Class(ir, sr)) {
                    continue;
                }
                if (!any) {
                    memset(hint_buf, 0xFF, nins);
                    any = 1;
                }
                if (hint_buf[sr] < 0 || !mj_branch_edge_can_move(ec, (int32_t)bi, dst)) {
                    hint_buf[sr] = (int8_t)dloc.reg;
                }
            }
        }
    }
    return any;
}

static void
mj_apply_snap_decisions(MJEmitCtx *ec)
{
    MJMethod *m = ec->m;
    const MJSnapPlan *plan = &ec->snap_plan;
    if (plan->blocks == NULL) {
        return;
    }
    uint32_t nb = plan->nblocks < _PyMethodCfg_NumBlocks(m) ? plan->nblocks : _PyMethodCfg_NumBlocks(m);
    for (uint32_t bi = 0; bi < nb; bi++) {
        const MJSnapBlockPlan *bp = &plan->blocks[bi];
        if (bp->decisions == NULL || bp->nskipped == 0) {
            continue;
        }
        JitBlockId bid = jit_block_id((int32_t)bi);
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        BlockAlloc *ba = &ec->ballocs[bi];
        if (sp.n == 0 || ba->uses == NULL) {
            continue;
        }
        uint8_t *sk = mj_ensure_skip(&m->zone, ba, sp.n);
        if (sk == NULL) {
            return;
        }
        for (uint32_t k = 0; k < sp.n; k++) {
            MJStoreDecision dec = (MJStoreDecision)bp->decisions[k];
            if (!mj_store_decision_is_skipped(dec) || sk[k]) {
                continue;
            }
            sk[k] = 1;
            const _PyJitIns *ins = &sp.ins[k];
            if (ins->op == _PyJIT_OP_own_Close) {
                assert(dec == MJ_STORE_ELIDED_REDUNDANT);
                _PyMethodCfg_OrAnnotFlags(m, bid, MJ_ANNOT_F_RC_ELIDED);
                m->stats.rc_ops_elided++;
                /* If the closed value was a single-use Frame.slots load, skip
                 * that dead load too. */
                if (ins->nargs == 1) {
                    _PyJitRef v = _PyJitSpan_Operands(sp, ins)[0];
                    int lsl = -1;
                    if (v < k && !sk[v] && ba->uses[v] == 1 &&
                        mj_is_cur_frame_slot_load(ir, &sp.ins[v], &lsl))
                    {
                        sk[v] = 1;
                    }
                }
            }
            else {
                _PyMethodCfg_OrAnnotFlags(m, bid, MJ_ANNOT_F_DEAD_STORE_ELIDED);
                m->stats.dead_stores_elided++;
            }
        }
    }
}

/* When a planned carry target load at `load_ins > 0` collides with registers
 * used by instructions `[0, load_ins)`, reassign it to an unused, unclobbered
 * GPR across `[0, end[load_ins]]` without re-allocating or adding spills. */
static void
mj_reassign_carry_dst_reg(MJEmitCtx *ec, uint32_t bi,
                          int pin_tstate, int pin_frame,
                          uint32_t base_reserved, uint32_t sysv_extra,
                          uint32_t used_gpr_mask)
{
    const MJMethod *m = ec->m;
    const MJCarry *cy = &ec->carries[bi];
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, jit_block_id((int32_t)bi));
    JitInsSpan sp = _PyJitIR_Span(ir);
    BlockAlloc *ba = &ec->ballocs[bi];
    uint32_t nins = sp.n;
    uint32_t allocable = _PyJitTarget_Regs[_PyJIT_GPR].allocatable;
    uint32_t preserved = _PyJitTarget_CAbi.preserved[_PyJIT_GPR];
    for (uint8_t j = 0; j < cy->ncarry; j++) {
        uint16_t li = cy->load_ins[j];
        if (li == 0 || li >= nins || ba->loc[li].where != _PyJIT_LOC_GPR ||
            (ba->skip != NULL && ba->skip[li]))
        {
            continue;
        }
        if (mj_carry_dst_ok(ec, ir, ba, li, pin_tstate, pin_frame)) {
            continue;
        }
        int has_hold = 0;
        for (uint32_t hi = 0; hi < ba->nholds; hi++) {
            if (ba->holds[hi].value == (_PyJitRef)li) {
                has_hold = 1;
                break;
            }
        }
        if (has_hold) {
            continue;
        }
        uint32_t end_k = ba->end[li];
        if (end_k <= li) {
            end_k = (uint32_t)li + 1u;
        }
        uint32_t lim = (end_k < nins) ? (end_k + 1u) : nins;
        uint32_t busy = base_reserved;
        for (uint8_t q = 0; q < cy->ncarry; q++) {
            if (q != j && cy->load_ins[q] < nins &&
                ba->loc[cy->load_ins[q]].where == _PyJIT_LOC_GPR)
            {
                busy |= (1u << ba->loc[cy->load_ins[q]].reg);
            }
        }
        int crosses_call = 0;
        for (uint32_t k = 0; k < lim; k++) {
            if (k != li && ba->loc[k].where == _PyJIT_LOC_GPR) {
                busy |= (1u << ba->loc[k].reg);
            }
            uint16_t op = sp.ins[k].op;
            busy |= _PyJitTarget_Rows[op].clobbers[_PyJIT_GPR];
            if ((_PyJit_Ops[op].lowering == _PyJIT_LOWER_CALL &&
                 !_PyJit_OpInlineNoCall[op]) ||
                _PyTrace_OpRefDebugCalls(op))
            {
                crosses_call = 1;
            }
        }
        for (uint32_t hi = 0; hi < ba->nholds; hi++) {
            const _PyJitHold *h = &ba->holds[hi];
            if (h->reg >= 0 && h->start < lim &&
                _PyJitCodegen_Class(ir, h->value) == _PyJIT_GPR)
            {
                busy |= (1u << h->reg);
            }
        }
        uint32_t avail = allocable & ~busy;
        if (crosses_call) {
            avail &= preserved;
        }
        if (avail == 0) {
            continue;
        }
        uint32_t pref = avail & (~sysv_extra | used_gpr_mask);
        if (pref == 0 && m->plan.has_fast_entry) {
            continue;
        }
        uint32_t pick = pref ? pref : avail;
        int r = 0;
        while ((pick & (1u << r)) == 0) {
            r++;
        }
        ba->loc[li] = _PyJitLoc_Reg(_PyJIT_GPR, (int8_t)r);
    }
}

static void
mj_extend_carry_snap_liveness(MJEmitCtx *ec, uint32_t bi, uint32_t nins)
{
    if (ec->carries == NULL || ec->carries[bi].ncarry == 0) {
        return;
    }
    const MJCarry *cy = &ec->carries[bi];
    _PyJitCodegen *c = &ec->c;
    for (uint8_t j = 0; j < cy->ncarry; j++) {
        if (cy->is_frame_slot[j] && cy->snap_until[j] > 0 &&
            cy->load_ins[j] < nins)
        {
            uint16_t ld = cy->load_ins[j];
            uint32_t su = cy->snap_until[j];
            if (su > nins) {
                su = nins;
            }
            if (c->end[ld] < su) {
                c->end[ld] = su;
            }
            if (c->uses[ld] == 0) {
                c->uses[ld] = 1;
            }
        }
    }
}

static int
mj_size_block_calls_and_slots(MJEmitCtx *ec, JitBlockId bid,
                              const _PyJitIR *ir, int *has_any_call)
{
    const MJMethod *m = ec->m;
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t nins = sp.n;
    uint32_t blk_slots = 0;
    for (uint32_t k = 0; k < nins; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->op == _PyJIT_OP_core_Slot) {
            int64_t sz = _PyJitV_core_Slot_in(ir, ins).size;
            if (sz > 0) {
                blk_slots += (uint32_t)_Py_SIZE_ROUND_UP(sz, 16);
            }
        }
        if (_PyTrace_OpRefDebugCalls(ins->op) ||
            ins->op == _PyJIT_OP_own_Close ||
            ins->op == _PyJIT_OP_core_ColdCallIfFalse ||
            ins->op == _PyJIT_OP_frame_DrainFinalizers)
        {
            *has_any_call = 1;
        }
        if (_PyJit_Ops[ins->op].lowering == _PyJIT_LOWER_CALL &&
            !_PyJit_OpInlineNoCall[ins->op]) {
            *has_any_call = 1;
            if (mj_account_call_sizing(ec, ins->op, 0) < 0) {
                return -1;
            }
        }
    }
    MJTermKind term = _PyMethodCfg_TermKind(m, bid);
    if (term == MJ_TERM_MATERIALIZE ||
        term == MJ_TERM_GEN_SUSPEND || term == MJ_TERM_GEN_RETURN ||
        term == MJ_TERM_TAKE_ARGS || term == MJ_TERM_SPEND_ARGS ||
        term == MJ_TERM_ALLOC_INIT ||
        _PyMethodCfg_FastDrainAfter(m, bid) ||
        (term == MJ_TERM_EXIT_DISPATCH &&
         (_PyMethodCfg_TermDispatch(m, bid)->fast_call ||
          _PyMethodCfg_TermDispatch(m, bid)->leaf_call))) {
        *has_any_call = 1;
    }
    if (term == MJ_TERM_JUMP_WARM) {
        JitBlockId s0 = _PyMethodCfg_Succ(m, bid, 0);
        if (m->plan.has_fast_entry ||
            (jit_block_is_valid(s0) && _PyMethodCfg_NoExtEntry(m, s0))) {
            *has_any_call = 1;
            if (ec->max_area < 8) {
                ec->max_area = 8;
            }
        }
    }
    if (term == MJ_TERM_CASES) {
        *has_any_call = 1;
        if (mj_account_call_sizing(ec, _PyMethodCfg_TermCases(m, bid)->call_op, 1) < 0) {
            return -1;
        }
    }
    if (blk_slots > ec->max_slots) {
        ec->max_slots = blk_slots;
    }
    return 0;
}

/* Phase 3: Pass 1 per-block register allocation, carry validation, dead-store
 * skipping, and method-wide stack frame layout sizing. */
static int
mj_emit_alloc_and_size(MJEmitCtx *ec)
{
    MJMethod *m = ec->m;
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    ec->max_out = _PyMethodTarget_MinHelperOutBytes();
    if (ec->max_out == UINT32_MAX) {
        return -1;
    }

    int pin_tstate = _PyJitTarget_PinnedThreadReg();
    int pin_frame = _PyJitTarget_PinnedFrameReg();
    _PyJitCodegen *c = &ec->c;
    c->a.zone = &m->zone;
    c->a.msg = ec->msg;
    c->a.msg_size = sizeof(ec->msg);
    c->has_facts = 0;
    c->facts = NULL;
    c->linear_fuse = 1;
    c->owned_mask_label = -1;
    c->fuse_want = _PyJIT_NO_REF;
    c->fused_value = _PyJIT_NO_REF;
    uint32_t base_reserved = (1u << pin_tstate) | (1u << pin_frame);
    for (int p = 0; p < m->plan.npinned_locals; p++) {
        base_reserved |= (1u << m->plan.pinned_reg[p]);
    }
    if (ec->pinned_owned_mask_reg != 0) {
        base_reserved |= (1u << (ec->pinned_owned_mask_reg - 1));
    }
    c->pinned_owned_mask_reg = ec->pinned_owned_mask_reg;
    c->reserved_gprs = base_reserved;
    c->pinned_thread = (uint8_t)(pin_tstate + 1);
    c->pinned_frame = (uint8_t)(pin_frame + 1);

    int w0_inline = (ec->w0_entry_block >= 0 && ec->nhot > 0 &&
                     ec->order[0] == (uint32_t)ec->w0_entry_block);
    if (m->plan.has_fast_entry && !w0_inline) {
        m->plan.has_fast_entry = 0;
        m->plan.has_fast_tuple2 = 0;
    }
    uint32_t sysv_extra = (_PyJitTarget_CAbi.preserved[_PyJIT_GPR] &
                           _PyJitTarget_Regs[_PyJIT_GPR].allocatable) &
                          ~base_reserved;

    int has_any_call = 0;
    uint32_t used_gpr_mask = 0;
    /* Allocate hot blocks first (`cold_pass == 0`) in layout order so
     * predecessors propagate carry register hints to successors, then cold
     * blocks (`cold_pass == 1`). For fast_entry units, reserve any SysV
     * callee-saved GPRs unused by hot blocks when allocating cold blocks so
     * cold code never forces extra push/pop instructions into the hot
     * fast_entry prologue/epilogue. */
    int8_t hint_stack[256];
    int8_t *hint_heap = NULL;
    uint32_t hint_cap = 0;
    for (int cold_pass = 0; cold_pass < 2; cold_pass++) {
        if (cold_pass == 1 && m->plan.has_fast_entry) {
            c->reserved_gprs = base_reserved | (sysv_extra & ~used_gpr_mask);
        }
        else {
            c->reserved_gprs = base_reserved;
        }
        uint32_t oi_start = (cold_pass == 0) ? 0 : ec->nhot;
        uint32_t oi_end = (cold_pass == 0) ? ec->nhot : ec->norder;
        for (uint32_t oi = oi_start; oi < oi_end; oi++) {
            uint32_t bi = ec->order[oi];
            JitBlockId bid = jit_block_id((int32_t)bi);
            BlockAlloc *ba = &ec->ballocs[bi];
            const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
            uint32_t nins = _PyJitIR_NIns(ir);
            ec->total_exits += (int)_PyMethodCfg_NumGuards(m, bid);

            if (mj_size_block_calls_and_slots(ec, bid, ir, &has_any_call) < 0) {
                return -1;
            }
            if (nins == 0) {
                continue;
            }

            ba->end = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(uint32_t));
            ba->uses = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(uint16_t));
            ba->loc = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(_PyJitLoc));
            if (ba->end == NULL || ba->uses == NULL || ba->loc == NULL) {
                return -1;
            }
            memset(ba->uses, 0, (size_t)nins * sizeof(uint16_t));

            bind_block_alloc(c, ir, ba);
            _PyJitAlloc_Intervals(c);
            if (ec->snap_plan.blocks != NULL && bi < ec->snap_plan.nblocks &&
                ec->snap_plan.blocks[bi].has_snaps)
            {
                _PyMethodSnap_ExtendLiveness(m, bid, c->end, c->uses,
                                             ec->snap_plan.nfixed);
            }
            mj_extend_carry_snap_liveness(ec, bi, nins);
            extend_term_uses(c, m, bid, ec->carries);
            const int8_t *ext_hint = NULL;
            MJCompileProfile prof = _PyMethodJit_CompileProfile(m);
            if (prof.enable_carries) {
                int8_t *hbuf = hint_stack;
                if (nins > sizeof(hint_stack)) {
                    if (nins > hint_cap) {
                        hint_heap = _PyJitZone_AllocRaw(&m->zone, nins);
                        hint_cap = (hint_heap != NULL) ? nins : 0;
                    }
                    hbuf = hint_heap;
                }
                if (hbuf != NULL && mj_build_block_carry_hints(ec, bi, hbuf, nins)) {
                    ext_hint = hbuf;
                }
            }
            _PyJitAlloc_AllocateWithHints(c, ext_hint);
            if (c->a.failed) {
                return -1;
            }
            ba->cur = c->cur;
            ba->holds = c->holds;
            ba->nholds = c->nholds;
            ba->nspills = c->nspills;
            mj_bind_pinned_locals(m, ir, ba);
            if (cold_pass == 0 && prof.enable_carries &&
                ec->carries != NULL && ec->carries[bi].ncarry > 0)
            {
                mj_reassign_carry_dst_reg(ec, bi, pin_tstate, pin_frame,
                                          base_reserved, sysv_extra,
                                          used_gpr_mask);
            }
            for (uint32_t k = 0; k < nins; k++) {
                if (ba->loc[k].where == _PyJIT_LOC_GPR) {
                    used_gpr_mask |= (1u << ba->loc[k].reg);
                }
            }
            for (uint32_t hi = 0; hi < ba->nholds; hi++) {
                if (ba->holds[hi].reg >= 0 &&
                    _PyJitCodegen_Class(ir, ba->holds[hi].value) == _PyJIT_GPR) {
                    used_gpr_mask |= (1u << ba->holds[hi].reg);
                }
            }
            if (c->nspills > ec->max_spills) {
                ec->max_spills = c->nspills;
            }
            if (c->nholds > ec->max_live) {
                ec->max_live = c->nholds;
            }

            /* Remap block-local constant indices into method-wide ConstPool */
            for (uint32_t k = 0; k < nins; k++) {
                if (ba->loc[k].where == _PyJIT_LOC_CONST) {
                    uint16_t gi = const_pool_add(&m->zone, &ec->cpool,
                                                 c->consts[ba->loc[k].spill]);
                    if (gi == UINT16_MAX) {
                        return -1;
                    }
                    ba->loc[k].spill = gi;
                }
            }
        }
    }
    c->reserved_gprs = base_reserved;

    MJCompileProfile alloc_prof = _PyMethodJit_CompileProfile(m);
    if (alloc_prof.enable_snap) {
        mj_apply_snap_decisions(ec);
    }
    if (alloc_prof.enable_carries) {
        mj_validate_carries_and_skips(ec, pin_tstate, pin_frame);
    }
    mj_compact_tpl_slots(ec);

    /* Compute method-wide stack frame layout */
    int npushes = 0;
    uint32_t area_off = 0, slots_off = 0, spill_base_off = 0;
    if (mj_compute_frame_layout(ec, has_any_call, used_gpr_mask, &npushes,
                                &area_off, &slots_off, &spill_base_off) < 0) {
        return -1;
    }

    /* Analyze and register-allocate speculative frameless leaf_entry if eligible. */
    mj_alloc_leaf_entry(ec, pin_tstate, pin_frame, base_reserved);
    if (!m->plan.has_leaf_entry) {
        for (uint32_t bi = 0; bi < nb; bi++) {
            JitBlockId bid = jit_block_id((int32_t)bi);
            if (ec->reachable[bi] && !_PyMethodCfg_IsCold(m, bid) &&
                _PyMethodCfg_TermKind(m, bid) == MJ_TERM_EXIT_DISPATCH)
            {
                const MJTermDispatch *dp = _PyMethodCfg_TermDispatch(m, bid);
                if (dp->leaf_call && dp->leaf_is_self) {
                    m->plan.leaf_self_rejected = 1;
                    return -1;
                }
            }
        }
    }

    bind_block_emit(c, NULL, NULL);
    c->npushes = npushes;
    c->out_bytes = ec->max_out;
    c->frame_size = m->plan.frame_size;
    c->area_off = area_off;
    c->area_size = ec->max_area;
    c->slots_off = slots_off;
    c->slots_size = ec->max_slots;
    c->spill_base_off = spill_base_off;
    c->consts = ec->cpool.vals;
    c->const_label = ec->cpool.labels;
    c->nconsts = ec->cpool.n;
    c->max_exits = ec->total_exits + ec->leaf_total_exits + 64;
    if (ec->max_live > 0) {
        c->live = _PyJitZone_Alloc(&m->zone, (size_t)ec->max_live * sizeof(uint32_t));
        if (c->live == NULL) {
            return -1;
        }
    }
    return 0;
}

static uint8_t
mj_prev_word_resume_reason(const MJMethod *m, uint32_t w)
{
    const MJWordInfo *wi = &m->winfo[w];
    if (wi->buf_set2d_consumed) {
        return 0;
    }
    uint16_t h = wi->handler;
    int fam = _PyIR_HandlerFamily[h];
    if (fam == IR_FAMILY_Yield || fam == IR_FAMILY_YieldFrom ||
        fam == IR_FAMILY_Send || fam == IR_FAMILY_Resume ||
        h == ROP_HANDLER_ForIter_Gen || h == ROP_HANDLER_ForIter_Generic)
    {
        return (uint8_t)MJ_ENTRY_GEN_RESUME;
    }
    if (fam == IR_FAMILY_Start) {
        return (uint8_t)MJ_ENTRY_CALL_CONT_COLD;
    }
    if (!wi->lowered) {
        return (uint8_t)MJ_ENTRY_CALL_CONT;
    }
    int pushes = ((_PyIR_FormatOf(h)->effects & _PyIR_PUSHES_FRAME) != 0);
    int arm_switches = (h >= ROP_FIRST_HANDLER &&
                        (uint32_t)(h - ROP_FIRST_HANDLER) < ROP_NUM_ARMS &&
                        (_PyRop_ArmEffects[h - ROP_FIRST_HANDLER] &
                         _PyROP_ARM_EFF_SWITCHES_FRAME) != 0);
    if (!pushes && !arm_switches) {
        return 0;
    }
    int32_t eb = wi->entry_block;
    if (eb >= 0) {
        JitBlockId ebid = jit_block_id(eb);
        if (_PyMethodCfg_IsCold(m, ebid)) {
            return (uint8_t)MJ_ENTRY_CALL_CONT_COLD;
        }
        MJTermKind term = _PyMethodCfg_TermKind(m, ebid);
        if (term == MJ_TERM_EXIT_DISPATCH) {
            const MJTermDispatch *dp = _PyMethodCfg_TermDispatch(m, ebid);
            return (dp->fast_call || dp->leaf_call)
                ? (uint8_t)MJ_ENTRY_CALL_CONT_COLD
                : (uint8_t)MJ_ENTRY_CALL_CONT;
        }
        /* Inlined call (JUMP/BRANCH into inlined callee): external return via
         * entries[next_w] only occurs on cold materialization fallback. */
        if (term != MJ_TERM_CASES) {
            return (uint8_t)MJ_ENTRY_CALL_CONT_COLD;
        }
    }
    return (uint8_t)MJ_ENTRY_CALL_CONT;
}

/* Return 1 if `bid` unconditionally bails to _PyEval_JitInterpret without
 * performing any guards or side-effecting instructions (L1/V80 guard). */
static int
mj_entry_block_is_uncond_interpret_bail(const MJMethod *m, JitBlockId bid)
{
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    for (int hop = 0; hop < 4; hop++) {
        if (!jit_block_is_valid(bid) || (uint32_t)bid.v >= nb) {
            return 0;
        }
        if (_PyMethodCfg_NumGuards(m, bid) != 0) {
            return 0;
        }
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        for (uint32_t k = 0; k < sp.n; k++) {
            uint16_t op = sp.ins[k].op;
            if (op != _PyJIT_OP_core_Const &&
                op != _PyJIT_OP_core_Frame &&
                op != _PyJIT_OP_core_Thread)
            {
                return 0;
            }
        }
        MJTermKind tk = _PyMethodCfg_TermKind(m, bid);
        if (tk == MJ_TERM_EXIT_INTERPRET) {
            return 1;
        }
        if (tk == MJ_TERM_JUMP) {
            bid = _PyMethodCfg_Succ(m, bid, 0);
            continue;
        }
        return 0;
    }
    return 0;
}

/* Build the single authoritative per-word external entry plan (MJWordEntryPlan)
 * right after CFG simplification, dead-OSR elision, Jump.Warm adapter fixups,
 * and hot/cold ordering.  IsCold is layout-only: it controls .hot vs .cold
 * stub placement (is_hot) and never suppresses required loop/OSR or resume
 * external entries. */
static int
mj_build_word_entry_plan(MJEmitCtx *ec)
{
    MJMethod *m = ec->m;
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    MJWordEntryPlan *plan = _PyJitZone_Alloc(
        &m->zone, (size_t)m->nwords * sizeof(MJWordEntryPlan));
    uint8_t *hot_entry = _PyJitZone_Alloc(&m->zone, (size_t)m->nwords);
    int32_t *block_hot_word = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(int32_t));
    if (plan == NULL || hot_entry == NULL || block_hot_word == NULL) {
        return -1;
    }
    memset(plan, 0, (size_t)m->nwords * sizeof(MJWordEntryPlan));
    memset(hot_entry, 0, (size_t)m->nwords);
    for (uint32_t w = 0; w < m->nwords; w++) {
        plan[w].entry_bid = -1;
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        block_hot_word[bi] = -1;
    }

    /* Pass 1: collect entry_reasons[] across all head words. */
    uint8_t prev_resume_reason = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head) {
            continue;
        }
        uint16_t h = m->winfo[w].handler;
        int fam = _PyIR_HandlerFamily[h];
        if (w == 0) {
            plan[w].entry_reasons |= (uint8_t)MJ_ENTRY_FUNC;
        }
        if (fam == IR_FAMILY_Resume) {
            plan[w].entry_reasons |= (uint8_t)MJ_ENTRY_GEN_RESUME;
        }
        plan[w].entry_reasons |= prev_resume_reason;
        prev_resume_reason = mj_prev_word_resume_reason(m, w);

        if (m->winfo[w].is_exc_handler) {
            plan[w].entry_reasons |= (uint8_t)MJ_ENTRY_EXC_HANDLER;
        }
        /* _PyJit_WarmBackedge() re-enters unit->entries[this_w] directly on a
         * Jump.Warm backedge when the loop body has unlowered gaps, even after
         * dead OSR sites are elided from unit->sites[]. */
        if (h == ROP_HANDLER_Jump_Warm && m->winfo[w].lowered) {
            plan[w].entry_reasons |= (uint8_t)MJ_ENTRY_CALL_CONT_COLD;
        }
        if (m->winfo[w].is_leader) {
            plan[w].entry_reasons |= (uint8_t)((m->plan.nsites > 0 ||
                                                m->plan.had_osr_sites)
                                               ? MJ_ENTRY_TRACE_EXIT
                                               : MJ_ENTRY_LEADER_COLD);
        }

        int32_t eb = m->winfo[w].entry_block;
        int is_cold_eb = (eb >= 0 && (uint32_t)eb < nb &&
                          _PyMethodCfg_IsCold(m, jit_block_id(eb)));
        /* Send.* and ForIter.* resume their static completion target via
         * external entries[tgt] when a child generator/coroutine returns.
         * IsCold only chooses hot vs cold placement, never entry retention. */
        if (m->winfo[w].lowered &&
            (fam == IR_FAMILY_Send || fam == IR_FAMILY_ForIter))
        {
            int32_t tgt = _PyIR_StaticTarget(m->words, w);
            if (tgt > 0 && (uint32_t)tgt < m->nwords &&
                m->winfo[tgt].is_head && m->winfo[tgt].lowered)
            {
                int32_t teb = m->winfo[tgt].entry_block;
                if (teb >= 0 && (uint32_t)teb < nb &&
                    !_PyMethodCfg_NoExtEntry(m, jit_block_id(teb)))
                {
                    int hot_ok = (!is_cold_eb &&
                                  !_PyMethodCfg_IsCold(m, jit_block_id(teb)) &&
                                  (fam == IR_FAMILY_Send ||
                                   h == ROP_HANDLER_ForIter_Gen ||
                                   h == ROP_HANDLER_ForIter_Generic));
                    plan[tgt].entry_reasons |= hot_ok
                        ? (uint8_t)MJ_ENTRY_GEN_RESUME
                        : (uint8_t)MJ_ENTRY_CALL_CONT_COLD;
                }
            }
        }
        /* Backward jump / Jump.Warm loop headers can be entered via OSR or
         * interpreter/trace rejoin (even when the backedge was merged into an
         * EBB or the header is fronted by a cold dom-fact entry adapter).
         * IsCold is strictly layout-only and never suppresses the entry. */
        if (m->winfo[w].lowered &&
            (h == ROP_HANDLER_Jump_Warm || fam == IR_FAMILY_Jump))
        {
            int32_t tgt = _PyIR_StaticTarget(m->words, w);
            if (tgt >= 0 && (uint32_t)tgt <= w &&
                m->winfo[tgt].is_head && m->winfo[tgt].lowered)
            {
                int32_t teb = m->winfo[tgt].entry_block;
                if (teb >= 0 && (uint32_t)teb < nb &&
                    !_PyMethodCfg_NoExtEntry(m, jit_block_id(teb)))
                {
                    uint8_t rbit = (!_PyMethodCfg_IsCold(m, jit_block_id(teb)) &&
                                    !is_cold_eb)
                        ? (uint8_t)MJ_ENTRY_OSR_LOOP
                        : (uint8_t)MJ_ENTRY_CALL_CONT_COLD;
                    plan[tgt].entry_reasons |= rbit;
                }
            }
        }
    }

    /* Pass 2: finalize want_ext_entry, can_rejoin, is_guarded_adapter, and
     * layout-only is_hot / block_hot_word from the single plan table. */
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head || !m->winfo[w].lowered) {
            continue;
        }
        int32_t eb = m->winfo[w].entry_block;
        if (eb < 0 || (uint32_t)eb >= nb || !ec->reachable[eb]) {
            continue;
        }
        JitBlockId ebid = jit_block_id(eb);
        if (_PyMethodCfg_NoExtEntry(m, ebid)) {
            continue;
        }
        plan[w].entry_bid = eb;
        plan[w].is_uncond_bail =
            (uint8_t)mj_entry_block_is_uncond_interpret_bail(m, ebid);
        plan[w].is_guarded_adapter =
            (m->winfo[w].handler == ROP_HANDLER_Jump_Warm &&
             _PyMethodCfg_IsCold(m, ebid) &&
             _PyMethodCfg_NumGuards(m, ebid) > 0) ? 1u : 0u;
        if ((plan[w].entry_reasons & MJ_ENTRY_KEEP_MASK) != 0 &&
            !plan[w].is_uncond_bail)
        {
            plan[w].want_ext_entry = 1;
            if (_PyIR_HandlerFamily[m->winfo[w].handler] != IR_FAMILY_Return &&
                !plan[w].is_guarded_adapter)
            {
                plan[w].can_rejoin = 1;
            }
        }
    }

    int w0_inline = (m->nwords > 0 && ec->w0_entry_block >= 0 &&
                     ec->nhot > 0 && ec->order[0] == (uint32_t)ec->w0_entry_block &&
                     plan[0].want_ext_entry);
    int has_hot_entries = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!plan[w].want_ext_entry || (w == 0 && w0_inline)) {
            continue;
        }
        int32_t eb = plan[w].entry_bid;
        JitBlockId ebid = jit_block_id(eb);
        if (_PyMethodCfg_IsCold(m, ebid)) {
            continue;
        }
        uint8_t hot_bits = (uint8_t)(plan[w].entry_reasons & MJ_ENTRY_HOT_MASK);
        if (hot_bits == 0) {
            continue;
        }
        plan[w].is_hot = hot_bits;
        hot_entry[w] = hot_bits;
        has_hot_entries = 1;
        uint16_t h = m->winfo[w].handler;
        int is_gen_w1_resume = (w == 1 && h == ROP_HANDLER_Resume_Poll &&
            (m->code->co_flags &
             (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) != 0);
        if ((hot_bits & (MJ_ENTRY_CALL_CONT | MJ_ENTRY_GEN_RESUME)) != 0 &&
            block_hot_word[eb] < 0 &&
            _PyMethodCfg_TermKind(m, ebid) != MJ_TERM_GEN_SUSPEND &&
            h != ROP_HANDLER_Yield_Ordinary &&
            h != ROP_HANDLER_YieldFrom_Delegated &&
            (h != ROP_HANDLER_Resume_Poll || is_gen_w1_resume) &&
            h != ROP_HANDLER_Resume_Warm)
        {
            block_hot_word[eb] = (int32_t)w;
        }
    }

    ec->w0_inline = w0_inline;
    ec->entry_plan = plan;
    ec->hot_entry = hot_entry;
    ec->block_hot_word = block_hot_word;
    ec->has_hot_entries = has_hot_entries;
    return 0;
}

static void
mj_emit_divert_stubs(MJEmitCtx *ec, MJTrampolines *tramps, const MJWbEmit *wb)
{
    MJMethod *m = ec->m;
    _PyJitCodegen *c = &ec->c;
    /* Precompute word -> viter_divert_bid in a single O(nblocks) pass so the
     * per-word divert loop below never falls back to O(nwords * nblocks). */
    int32_t *word_viter_divert = NULL;
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        int32_t bpw = _PyMethodCfg_PyWord(m, bid);
        if (!ec->reachable[bi] || !_PyMethodCfg_HasBodyGate(m, bid) ||
            !_PyMethodCfg_HasViterDivert(m, bid) ||
            bpw < 0 || (uint32_t)bpw >= m->nwords)
        {
            continue;
        }
        if (word_viter_divert == NULL) {
            word_viter_divert = _PyJitZone_ReserveArrayRaw(
                &m->zone, m->nwords, sizeof(int32_t));
            if (word_viter_divert == NULL) {
                _PyJitAsm_Error(&c->a, "out of memory");
                return;
            }
            for (uint32_t wi = 0; wi < m->nwords; wi++) {
                word_viter_divert[wi] = -1;
            }
        }
        uint32_t pw = (uint32_t)bpw;
        if (word_viter_divert[pw] < 0) {
            word_viter_divert[pw] = _PyMethodCfg_ViterDivertBid(m, bid).v;
        }
    }
    for (uint32_t w = 0; w < m->nwords && !c->a.failed; w++) {
        if (ec->body_gate_off[w] == UINT32_MAX) {
            continue;
        }
        int32_t dbid = -1;
        int32_t ebid = m->winfo[w].entry_block;
        if (ebid >= 0 && (uint32_t)ebid < _PyMethodCfg_NumBlocks(m) &&
            ec->reachable[ebid] &&
            _PyMethodCfg_HasBodyGate(m, jit_block_id(ebid)) &&
            _PyMethodCfg_PyWord(m, jit_block_id(ebid)) == (int32_t)w &&
            _PyMethodCfg_HasViterDivert(m, jit_block_id(ebid)))
        {
            dbid = _PyMethodCfg_ViterDivertBid(m, jit_block_id(ebid)).v;
        }
        else if (word_viter_divert != NULL) {
            dbid = word_viter_divert[w];
        }
        int32_t gbid = wb->divert_gate_bid[w];
        const MJCarry *gcy = (gbid >= 0 && (uint32_t)gbid < _PyMethodCfg_NumBlocks(m) &&
                              ec->carries != NULL && ec->carries[gbid].active)
            ? &ec->carries[gbid] : NULL;
        int has_deferred_carry = 0;
        if (gcy != NULL) {
            for (uint8_t j = 0; j < gcy->ncarry; j++) {
                if (gcy->is_frame_slot[j] && gcy->has_deferred_mem[j]) {
                    has_deferred_carry = 1;
                    break;
                }
            }
        }
        uint8_t nsunk = (gbid >= 0 && (uint32_t)gbid < _PyMethodCfg_NumBlocks(m))
            ? _PyMethodCfg_NumSunkCopies(m, jit_block_id(gbid)) : 0;
        if (has_deferred_carry || nsunk > 0) {
            uint32_t off = c->a.len;
            if (has_deferred_carry) {
                const BlockAlloc *gba = &ec->ballocs[gbid];
                for (uint8_t j = 0; j < gcy->ncarry; j++) {
                    if (gcy->is_frame_slot[j] && gcy->has_deferred_mem[j]) {
                        _PyMethodTarget_EmitFrameSlotStoreLoc(
                            c, gcy->tpl_slot[j], gba->loc[gcy->load_ins[j]], 0, 0);
                    }
                }
            }
            if (wb->divert_wb_flush[w] != 0) {
                _PyMethodTarget_FlushPinnedLocals(c, &ec->me, wb->divert_wb_flush[w]);
            }
            for (uint8_t si = 0; si < nsunk; si++) {
                uint16_t sdst = 0, ssrc = 0;
                _PyMethodCfg_GetSunkCopy(m, jit_block_id(gbid), si, &sdst, &ssrc);
                _PyMethodTarget_EmitFrameSlotCopy(c, sdst, ssrc);
            }
            if (dbid >= 0) {
                assert((uint32_t)dbid < _PyMethodCfg_NumBlocks(m) && ec->reachable[dbid] &&
                       ec->cg_blocks[dbid].label >= 0);
                (void)_PyMethodTarget_EmitDivertToLabel(
                    c, &ec->me, ec->cg_blocks[dbid].label, 0);
            }
            else {
                (void)_PyMethodTarget_EmitDivertStub(c, &ec->me, w, tramps, 0);
            }
            ec->divert_stub_off[w] = off;
        }
        else if (dbid >= 0) {
            assert((uint32_t)dbid < _PyMethodCfg_NumBlocks(m) && ec->reachable[dbid] &&
                   ec->cg_blocks[dbid].label >= 0);
            ec->divert_stub_off[w] = _PyMethodTarget_EmitDivertToLabel(
                c, &ec->me, ec->cg_blocks[dbid].label, wb->divert_wb_flush[w]);
        }
        else {
            ec->divert_stub_off[w] = _PyMethodTarget_EmitDivertStub(
                c, &ec->me, w, tramps, wb->divert_wb_flush[w]);
        }
        ec->gate_word[w] = w;
    }
    for (uint32_t w = 0; w < m->nwords && !c->a.failed; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered &&
            m->winfo[w].needs_gate && m->winfo[w].gate_word != w) {
            int32_t eb = m->winfo[w].entry_block;
            if (eb < 0 || !ec->reachable[eb]) {
                continue;
            }
            uint32_t gw = m->winfo[w].gate_word;
            assert(gw < m->nwords && ec->body_gate_off[gw] != UINT32_MAX &&
                   ec->divert_stub_off[gw] != UINT32_MAX);
            ec->body_gate_off[w] = ec->body_gate_off[gw];
            ec->divert_stub_off[w] = ec->divert_stub_off[gw];
            ec->gate_word[w] = gw;
        }
    }
}

/* Return 1 if [hdr_w, backedge_w) contains lowered specialized numeric
 * arithmetic (Binary.Int*, Binary.Float*, or Add.Float*) that benefits from
 * Trace-JIT unboxing; ignores cold-pruned branches and generic/string ops so
 * Band 1/2 non-numeric loops skip hot _PyTraceSlot entry-counter traffic. */
static int
mj_loop_is_numeric_compute(const MJMethod *m, uint32_t hdr_w,
                           uint32_t backedge_w)
{
    const _PyIRWord *words = m->words;
    uint32_t end = backedge_w < m->nwords ? backedge_w : m->nwords;
    for (uint32_t u = hdr_w; u < end; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(words[u]);
        if (ulen == 0) {
            break;
        }
        if (m->winfo[u].is_head && m->winfo[u].lowered) {
            int h = (int)IR_HANDLER(words[u]);
            if ((h >= ROP_HANDLER_Binary_Int_NB_INPLACE_ADD_LLL &&
                 h <= ROP_HANDLER_Binary_Float_NB_INPLACE_POWER) ||
                h == ROP_HANDLER_Add_Float ||
                h == ROP_HANDLER_Add_Float_TTT)
            {
                return 1;
            }
        }
        u += ulen;
    }
    return 0;
}

static int
mj_prepare_code_stream_targets(MJEmitCtx *ec)
{
    MJMethod *m = ec->m;
    _PyJitCodegen *c = &ec->c;
    PyInterpreterState *interp = _PyInterpreterState_GET();
    int trace_enabled = (interp != NULL &&
                         interp->ceval.jit_config.trace_mode != _PyTRACE_OFF);
    MJCodegenBlock *cg_blocks = _PyJitZone_Alloc(
        &m->zone, (size_t)_PyMethodCfg_NumBlocks(m) * sizeof(MJCodegenBlock));
    _PyJitMethodBlockEmit *emit_blocks = _PyJitZone_Alloc(
        &m->zone, (size_t)_PyMethodCfg_NumBlocks(m) * sizeof(_PyJitMethodBlockEmit));
    if (cg_blocks == NULL || emit_blocks == NULL) {
        return -1;
    }
    ec->cg_blocks = cg_blocks;
    ec->emit_blocks = emit_blocks;
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        cg_blocks[bi].label = ec->reachable[bi] ? _PyJitAsm_Label(&c->a) : -1;
        cg_blocks[bi].loop_body_label = -1;
        cg_blocks[bi].loop_entry_slot = NULL;
        if (ec->carries != NULL) {
            ec->carries[bi].carry_label =
                (ec->reachable[bi] && ec->carries[bi].active &&
                 ec->carries[bi].split_entry)
                ? _PyJitAsm_Label(&c->a) : -1;
        }
    }
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        if (!ec->reachable[bi]) {
            continue;
        }
        JitBlockId bid = jit_block_id((int32_t)bi);
        MJTermKind term = _PyMethodCfg_TermKind(m, bid);
        if (term == MJ_TERM_JUMP_WARM) {
            int32_t s0 = _PyMethodCfg_Succ(m, bid, 0).v;
            if (s0 >= 0) {
                const MJTermJumpWarm *jw = _PyMethodCfg_TermJumpWarm(m, bid);
                _PyTraceSite *site = &m->unit->sites[jw->site_idx];
                _PyTraceSlot *slot = site->slot;
                uint32_t hdr_w = jw->target;
                slot->header = hdr_w;
                /* Expose compiler-derived Tier-2 2D buffer optimization metadata
                 * (fused Build.Tuple+SetItem, hoisted 2D buffer leases, or inline
                 * 2D memoryview fast paths with PEA-eliminated index tuples) to
                 * trace admission so JIT-T does not replace a zero-alloc Tier-2
                 * CFG loop with a tuple-allocating linear trace. */
                if (m->tier == MJ_TIER_OPT &&
                    hdr_w < slot->word && slot->word < m->nwords)
                {
                    for (uint32_t u = hdr_w; u < slot->word; u++) {
                        if (!m->winfo[u].is_head) {
                            continue;
                        }
                        if (m->winfo[u].buf_set2d_w != UINT32_MAX ||
                            m->winfo[u].buf_get2d_w != UINT32_MAX ||
                            m->winfo[u].buf_lease_end_w != UINT32_MAX ||
                            m->winfo[u].buf_2d_opt)
                        {
                            site->mj_loop_flags |= _PyJIT_OSR_LOOP_OPT_BUFFER;
                            break;
                        }
                    }
                }
                /* Known-length ForIter loops (list/tuple/str/bytes/range/dictitems/
                 * indexed/gen) already expose exact container length / remaining
                 * items directly to prefilter_short_foriter() at _PyTrace_Hot time,
                 * so skip emitting hot loop-header _PyTraceSlot entry increments on
                 * those headers (eliminating 14B/header bloat + cold slot-page
                 * dTLB traffic across 0/1-trip loops).  Keep preheader entry
                 * counters for while loops and opaque iterators (ForIter.Slot /
                 * ForIter.Generic) so check_loop_mean_trip() still rejects short
                 * trips before recording. */
                int hdr_h = (hdr_w < m->nwords) ? (int)IR_HANDLER(m->words[hdr_w]) : 0;
                int is_peekable_for_iter =
                    (hdr_h == ROP_HANDLER_ForIter_List ||
                     hdr_h == ROP_HANDLER_ForIter_Tuple ||
                     hdr_h == ROP_HANDLER_ForIter_Range ||
                     hdr_h == ROP_HANDLER_ForIter_Dict ||
                     hdr_h == ROP_HANDLER_ForIter_DictItems ||
                     hdr_h == ROP_HANDLER_ForIter_DictValues ||
                     hdr_h == ROP_HANDLER_ForIter_Set ||
                     hdr_h == ROP_HANDLER_ForIter_FrozenSet ||
                     hdr_h == ROP_HANDLER_ForIter_Indexed ||
                     hdr_h == ROP_HANDLER_ForIter_Gen);
                int skip_entry_slot =
                    (interp != NULL &&
                     interp->ceval.jit_config.trace_mode == _PyTRACE_ON &&
                     ((site->mj_loop_flags & _PyJIT_OSR_LOOP_OPT_BUFFER) != 0 ||
                      _PyJitOsr_BackedgeIsPermanentlyBlacklisted(m->exec, slot->word) ||
                      (_PyJitPolicy_SpendBand(interp) >= 1u &&
                       !mj_loop_is_numeric_compute(m, hdr_w, slot->word))));
                if (trace_enabled && !is_peekable_for_iter && !skip_entry_slot &&
                    cg_blocks[s0].loop_entry_slot == NULL &&
                    s0 != ec->w0_entry_block) {
                    cg_blocks[s0].loop_entry_slot = slot;
                    cg_blocks[s0].loop_body_label = _PyJitAsm_Label(&c->a);
                }
                int emitted_counter = (cg_blocks[s0].loop_entry_slot == slot);
                site->has_entry_counter = (uint8_t)emitted_counter;
                site->trip_source = emitted_counter
                    ? _PyJIT_TRIP_COUNTER
                    : (is_peekable_for_iter ? _PyJIT_TRIP_PEEK
                                            : _PyJIT_TRIP_UNKNOWN);
            }
        }
        if (term == MJ_TERM_EXIT_DISPATCH) {
            MJTermDispatch dp = *_PyMethodCfg_TermDispatch(m, bid);
            if (dp.fast_call && dp.ret1_bid >= 0) {
                JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, bid));
                _PyCodeExec *direct_callee = NULL;
                if (dp.direct_callee != NULL) {
                    if (mj_callee_exec_is_stable(dp.direct_callee) &&
                        _PyMethodPlan_CodeCanFastEntry(dp.direct_callee)) {
                        direct_callee = dp.direct_callee;
                    }
                }
                else if (dp.pc != _PyJIT_NO_REF &&
                         dp.pc < sp.n &&
                         sp.ins[dp.pc].op == _PyJIT_OP_core_Const)
                {
                    uintptr_t waddr = (uintptr_t)sp.ins[dp.pc].imm;
                    if (waddr != 0) {
                        _PyCodeExec *cand = (_PyCodeExec *)waddr - 1;
                        if (mj_callee_exec_is_stable(cand) &&
                            _PyMethodPlan_CodeCanFastEntry(cand)) {
                            direct_callee = cand;
                        }
                    }
                }
                if (dp.direct_callee != direct_callee) {
                    dp.direct_callee = direct_callee;
                    _PyMethodCfg_UpdateDispatch(m, bid, &dp);
                }
            }
        }
    }
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        _PyMethodCfg_FillBlockEmit(
            m, jit_block_id((int32_t)bi),
            cg_blocks[bi].label, cg_blocks[bi].loop_body_label,
            &emit_blocks[bi]);
    }
    _PyJitMethodWordEntry *word_entries = _PyJitZone_Alloc(
        &m->zone, (size_t)m->nwords * sizeof(_PyJitMethodWordEntry));
    if (word_entries == NULL) {
        return -1;
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        const MJWordEntryPlan *ep = &ec->entry_plan[w];
        word_entries[w].is_head = m->winfo[w].is_head;
        word_entries[w].lowered = m->winfo[w].lowered;
        word_entries[w].want_ext_entry = ep->want_ext_entry;
        word_entries[w].entry_block = ep->want_ext_entry ? ep->entry_bid : -1;
    }
    mj_sync_emit_desc(ec, word_entries);
    return 0;
}

/* Phase 4: Pass 2 hot and cold code emission, stubs, trampolines, and fixups. */
static MJAnnotBuilder *
mj_annot_begin_method(MJEmitCtx *ec, MJAnnotBuilder *storage,
                      uint8_t **out_is_loop_hdr)
{
    MJMethod *m = ec->m;
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    *out_is_loop_hdr = NULL;
    if (!m->stats.record_annotations) {
        return NULL;
    }
    memset(storage, 0, sizeof(*storage));
    _PyJitAnnot_Init(&storage->shared);
    storage->blocks_cap = ec->norder ? ec->norder : 1u;
    storage->blocks = PyMem_RawMalloc(
        (size_t)storage->blocks_cap * sizeof(MJBlockAnnot));
    uint8_t *is_loop_hdr = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint32_t *ord_pos = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    if (storage->blocks == NULL || is_loop_hdr == NULL || ord_pos == NULL) {
        PyMem_RawFree(storage->blocks);
        storage->blocks = NULL;
        return NULL;
    }
    memset(is_loop_hdr, 0, (size_t)nb);
    for (uint32_t i = 0; i < nb; i++) {
        ord_pos[i] = UINT32_MAX;
    }
    for (uint32_t oi = 0; oi < ec->norder; oi++) {
        ord_pos[ec->order[oi]] = oi;
    }
    for (uint32_t oi = 0; oi < ec->nhot; oi++) {
        uint32_t bi = ec->order[oi];
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (_PyMethodCfg_TermKind(m, bid) == MJ_TERM_JUMP_WARM) {
            int32_t s0 = _PyMethodCfg_Succ(m, bid, 0).v;
            if (s0 >= 0 && (uint32_t)s0 < nb) {
                is_loop_hdr[s0] = 1;
            }
        }
        int32_t ss[MJ_MAX_CASES];
        int nss = 0;
        _PyMethodCfg_BlockSuccs(m, bid, ss, &nss);
        for (int si = 0; si < nss; si++) {
            if (ss[si] >= 0 && (uint32_t)ss[si] < nb &&
                ord_pos[ss[si]] <= oi &&
                _PyMethodCfg_LoopDepth(m, jit_block_id(ss[si])) > 0)
            {
                is_loop_hdr[ss[si]] = 1;
            }
        }
    }
    *out_is_loop_hdr = is_loop_hdr;
    return storage;
}

static void
mj_annot_record_hot_block(const MJEmitCtx *ec, MJAnnotBuilder *ab,
                          const uint8_t *is_loop_hdr, uint32_t bi,
                          uint32_t blk_off0, uint32_t blk_off1)
{
    if (ab == NULL || ab->failed || ab->nblocks >= ab->blocks_cap) {
        return;
    }
    const MJMethod *m = ec->m;
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    JitBlockId bid = jit_block_id((int32_t)bi);
    uint8_t wb_mask = _PyMethodCfg_WbMask(m, bid);
    uint8_t nsunk = _PyMethodCfg_NumSunkCopies(m, bid);
    uint8_t ldepth = _PyMethodCfg_LoopDepth(m, bid);
    int16_t lid = _PyMethodCfg_LoopId(m, bid);
    MJTermKind term = _PyMethodCfg_TermKind(m, bid);
    uint32_t flags = ab->cur_annot_flags;
    uint8_t nci = (ec->carries != NULL && ec->carries[bi].active)
        ? ec->carries[bi].ncarry : 0;
    if (nci > 0) {
        flags |= MJ_ANNOT_F_EDGE_CARRY;
    }
    if (wb_mask != 0) {
        flags |= MJ_ANNOT_F_FRAME_WB;
    }
    if (nsunk > 0) {
        flags |= MJ_ANNOT_F_SUNK_TEMP_COPY;
    }
    if (m->stats.pea_tuples_sunk > 0 && term == MJ_TERM_MATERIALIZE) {
        flags |= MJ_ANNOT_F_PEA_SUNK;
    }
    int32_t bpw = _PyMethodCfg_PyWord(m, bid);
    uint8_t role = MJ_BLK_ROLE_BODY;
    if ((int32_t)bi == ec->w0_entry_block) {
        role = MJ_BLK_ROLE_PROLOGUE;
    }
    else if (term == MJ_TERM_JUMP_WARM) {
        role = MJ_BLK_ROLE_LOOP_LATCH;
    }
    else if (is_loop_hdr[bi]) {
        role = MJ_BLK_ROLE_LOOP_HEADER;
    }
    else if (ldepth > 0) {
        int jumps_hdr = 0;
        int32_t ss[MJ_MAX_CASES];
        int nss = 0;
        _PyMethodCfg_BlockSuccs(m, bid, ss, &nss);
        for (int si = 0; si < nss; si++) {
            if (ss[si] >= 0 && (uint32_t)ss[si] < nb &&
                is_loop_hdr[ss[si]] &&
                _PyMethodCfg_LoopId(m, jit_block_id(ss[si])) == lid)
            {
                jumps_hdr = 1;
                break;
            }
        }
        role = jumps_hdr ? MJ_BLK_ROLE_LOOP_LATCH : MJ_BLK_ROLE_LOOP_BODY;
    }
    else if (_PyMethodCfg_FastRet(m, bid).kind != 0 ||
             term == MJ_TERM_EXIT_REDIRECT ||
             term == MJ_TERM_GEN_RETURN ||
             (bpw >= 0 && (uint32_t)bpw < m->nwords &&
              _PyIR_HandlerFamily[m->winfo[bpw].handler] == IR_FAMILY_Return))
    {
        role = MJ_BLK_ROLE_EPILOGUE;
    }
    ab->blocks[ab->nblocks++] = (MJBlockAnnot){
        .bid = bi,
        .is_cold = 0,
        .role = role,
        .loop_depth = ldepth,
        .wb_mask = wb_mask,
        .ncarry_in = nci,
        .nsunk_copies = nsunk,
        .nguards = _PyMethodCfg_NumGuards(m, bid),
        .off_start = blk_off0,
        .off_end = blk_off1,
        .annot_flags = flags,
    };
}

static void
mj_annot_record_cold_block(const MJEmitCtx *ec, MJAnnotBuilder *ab,
                           uint32_t bi, uint32_t blk_off0, uint32_t blk_off1)
{
    if (ab == NULL || ab->failed || ab->nblocks >= ab->blocks_cap) {
        return;
    }
    const MJMethod *m = ec->m;
    JitBlockId bid = jit_block_id((int32_t)bi);
    MJTermKind term = _PyMethodCfg_TermKind(m, bid);
    uint32_t flags = ab->cur_annot_flags;
    if (term == MJ_TERM_MATERIALIZE) {
        flags |= MJ_ANNOT_F_PEA_SUNK;
    }
    uint8_t role = (term >= MJ_TERM_EXIT_INTERPRET ||
                    term == MJ_TERM_MATERIALIZE)
        ? MJ_BLK_ROLE_COLD_DEOPT : MJ_BLK_ROLE_GUARD_EXIT;
    ab->blocks[ab->nblocks++] = (MJBlockAnnot){
        .bid = bi,
        .is_cold = 1,
        .role = role,
        .loop_depth = _PyMethodCfg_LoopDepth(m, bid),
        .wb_mask = _PyMethodCfg_WbMask(m, bid),
        .ncarry_in = 0,
        .nsunk_copies = _PyMethodCfg_NumSunkCopies(m, bid),
        .nguards = _PyMethodCfg_NumGuards(m, bid),
        .off_start = blk_off0,
        .off_end = blk_off1,
        .annot_flags = flags,
    };
}

static void
mj_annot_finish_method(MJEmitCtx *ec, MJAnnotBuilder *ab, uint32_t annot_nhot)
{
    if (ab == NULL) {
        return;
    }
    MJMethod *m = ec->m;
    if (!ab->failed && !ab->shared.failed) {
        uint8_t tier = (m->tier == MJ_TIER_OPT)
            ? (uint8_t)JIT_ANNOT_TIER_METHOD_OPT
            : (uint8_t)JIT_ANNOT_TIER_METHOD_BASELINE;
        JitUnitAnnot *shared = _PyJitAnnot_Finish(
            &ab->shared, m->loctab, ec->hot_bytes, ec->cold_bytes, tier);
        MJUnitAnnot *ua = (shared != NULL)
            ? PyMem_RawCalloc(1, sizeof(MJUnitAnnot)) : NULL;
        if (ua != NULL) {
            ua->nblocks = ab->nblocks;
            ua->nhot_blocks = annot_nhot;
            ua->ncold_blocks = ab->nblocks - annot_nhot;
            ua->npinned = (uint8_t)m->plan.npinned_locals;
            ua->tier = m->tier;
            for (int p = 0; p < m->plan.npinned_locals && p < MJ_MAX_PINNED_LOCALS; p++) {
                ua->pinned_slots[p] = m->plan.pinned_slot[p];
            }
            ua->dead_stores_elided = m->stats.dead_stores_elided;
            ua->const_guards_folded = m->stats.const_guards_folded;
            ua->sunk_temp_copies = m->stats.sunk_temp_copies;
            ua->rc_ops_elided = m->stats.rc_ops_elided;
            ua->pea_tuples_sunk = m->stats.pea_tuples_sunk;
            ua->blocks = ab->blocks;
            ua->shared = shared;
            ec->annot = ua;
            return;
        }
        _PyJitAnnot_Free(shared);
    }
    PyMem_RawFree(ab->blocks);
    _PyJitAnnot_Abort(&ab->shared);
}

static int
mj_prev_falls_to_block(const MJMethod *m, JitBlockId prev_bid, uint32_t bi)
{
    MJTermKind term = _PyMethodCfg_TermKind(m, prev_bid);
    if (_PyMethodCfg_Succ(m, prev_bid, 0).v == (int32_t)bi ||
        _PyMethodCfg_Succ(m, prev_bid, 1).v == (int32_t)bi)
    {
        return 1;
    }
    if (term == MJ_TERM_CASES &&
        _PyMethodCfg_TermCases(m, prev_bid)->ncases > 2 &&
        _PyMethodCfg_Succ(m, prev_bid, 2).v == (int32_t)bi)
    {
        return 1;
    }
    if (term == MJ_TERM_EXIT_DISPATCH) {
        const MJTermDispatch *dp = _PyMethodCfg_TermDispatch(m, prev_bid);
        if ((dp->fast_call || dp->leaf_call) &&
            (dp->ret1_bid == (int32_t)bi ||
             dp->ret2_bid == (int32_t)bi ||
             dp->tail_t2_bid == (int32_t)bi))
        {
            return 1;
        }
    }
    return 0;
}

static void
mj_emit_hot_blocks(MJEmitCtx *ec, MJTrampolines *tramps,
                   ExitAliases *exit_aliases, MJWbEmit *wb,
                   MJSnapStubList *snap_stubs,
                   MJAnnotBuilder *ab, const uint8_t *is_loop_hdr,
                   const int32_t *block_hot_word, int inline_rest_prologues,
                   int needs_prologue, int inline_hot_dispatch)
{
    MJMethod *m = ec->m;
    _PyJitCodegen *c = &ec->c;
    const _PyJitMethodEmit *me = &ec->me;
    for (uint32_t oi = 0; oi < ec->nhot && !c->a.failed; oi++) {
        uint32_t bi = ec->order[oi];
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (oi > 0 && inline_rest_prologues && block_hot_word[bi] >= 0 &&
            !mj_prev_falls_to_block(m, jit_block_id((int32_t)ec->order[oi - 1]), bi))
        {
            uint32_t hw = (uint32_t)block_hot_word[bi];
            bind_block_emit(c, NULL, NULL);
            ec->entry_off[hw] = _PyMethodTarget_EmitW0InlineEntry(
                c, me, needs_prologue ? MJ_ENTRY_MID_PROLOGUE : MJ_ENTRY_BARE);
        }
        int32_t next_bid = (oi + 1 < ec->nhot) ? (int32_t)ec->order[oi + 1] : -1;
        uint32_t blk_off0 = (ab != NULL) ? c->a.len : 0;
        if (ab != NULL) {
            ab->cur_annot_flags = _PyMethodCfg_AnnotFlags(m, bid);
        }
        emit_block(c, m, me, bid, ec->cg_blocks, ec->ballocs, ec->carries,
                   ec->exit_labels, ec->nexits,
                   ec->tpl_live_in, ec->tpl_live_out, tramps,
                   next_bid, inline_hot_dispatch, ec->body_gate_off,
                   ec->site_emits, exit_aliases, wb, &ec->snap_plan,
                   snap_stubs, ab);
        mj_annot_record_hot_block(ec, ab, is_loop_hdr, bi, blk_off0, c->a.len);
    }
}

static void
mj_emit_carry_reload_stubs(MJEmitCtx *ec)
{
    MJMethod *m = ec->m;
    _PyJitCodegen *c = &ec->c;
    for (uint32_t oi = 0; oi < ec->nhot && !c->a.failed; oi++) {
        uint32_t bi = ec->order[oi];
        const MJCarry *cy = &ec->carries[bi];
        if (!cy->active || !cy->split_entry) {
            continue;
        }
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, jit_block_id((int32_t)bi));
        const BlockAlloc *ba = &ec->ballocs[bi];
        _PyJitAsm_Bind(&c->a, ec->cg_blocks[bi].label);
        bind_block_emit(c, ir, ba);
        _PyJitCodegen_ClearScratchCache(c);
        memcpy(c->cur, c->loc, (size_t)_PyJitIR_NIns(ir) * sizeof(_PyJitLoc));
        for (uint8_t j = 0; j < cy->ncarry; j++) {
            uint16_t li = cy->load_ins[j];
            c->at = li;
            _PyJitCodegen_Lower(c, (_PyJitRef)li);
            if (cy->is_frame_slot[j] && cy->skip_clear_ins[j] != UINT16_MAX) {
                _PyMethodTarget_EmitFrameSlotStoreLoc(
                    c, cy->tpl_slot[j], (_PyJitLoc){0}, 1, 0);
            }
        }
        _PyJitTarget_Jump(c, cy->carry_label);
    }
    bind_block_emit(c, NULL, NULL);
}

static void
mj_emit_cold_blocks(MJEmitCtx *ec, MJTrampolines *tramps,
                    ExitAliases *exit_aliases, MJWbEmit *wb,
                    MJAnnotBuilder *ab)
{
    MJMethod *m = ec->m;
    _PyJitCodegen *c = &ec->c;
    const _PyJitMethodEmit *me = &ec->me;
    for (uint32_t oi = ec->nhot; oi < ec->norder && !c->a.failed; oi++) {
        uint32_t bi = ec->order[oi];
        JitBlockId bid = jit_block_id((int32_t)bi);
        int32_t next_bid = (oi + 1 < ec->norder) ? (int32_t)ec->order[oi + 1] : -1;
        uint32_t blk_off0 = (ab != NULL) ? mj_annot_stream_off(ab, c->a.len) : 0;
        if (ab != NULL) {
            ab->cur_annot_flags = _PyMethodCfg_AnnotFlags(m, bid);
        }
        emit_block(c, m, me, bid, ec->cg_blocks, ec->ballocs, ec->carries,
                   ec->exit_labels, ec->nexits,
                   ec->tpl_live_in, ec->tpl_live_out, tramps, next_bid,
                   0, ec->body_gate_off, ec->site_emits, exit_aliases, wb,
                   NULL, NULL, ab);
        if (ab != NULL) {
            mj_annot_record_cold_block(ec, ab, bi, blk_off0,
                                       mj_annot_stream_off(ab, c->a.len));
        }
    }
}

static int
mj_init_code_stream_state(MJEmitCtx *ec, ExitAliases *exit_aliases, MJWbEmit *wb)
{
    MJMethod *m = ec->m;
    _PyJitCodegen *c = &ec->c;

    exit_aliases->items =
        _PyJitZone_Alloc(&m->zone, (size_t)c->max_exits * sizeof(int));
    exit_aliases->cap = c->max_exits;
    ec->body_gate_off = PyMem_RawMalloc((size_t)m->nwords * sizeof(uint32_t));
    ec->divert_stub_off = PyMem_RawMalloc((size_t)m->nwords * sizeof(uint32_t));
    ec->gate_word = PyMem_RawMalloc((size_t)m->nwords * sizeof(uint32_t));
    ec->entry_off = _PyJitZone_Alloc(&m->zone, (size_t)m->nwords * sizeof(uint32_t));
    ec->site_emits = m->plan.nsites
        ? _PyJitZone_Alloc(&m->zone, (size_t)m->plan.nsites * sizeof(MJSiteEmit))
        : NULL;
    wb->divert_wb_flush = _PyJitZone_Alloc(&m->zone, (size_t)m->nwords);
    wb->divert_gate_bid =
        _PyJitZone_Alloc(&m->zone, (size_t)m->nwords * sizeof(int32_t));
    if (exit_aliases->items == NULL || ec->body_gate_off == NULL ||
        ec->divert_stub_off == NULL || ec->gate_word == NULL ||
        ec->entry_off == NULL ||
        wb->divert_wb_flush == NULL || wb->divert_gate_bid == NULL ||
        (m->plan.nsites && ec->site_emits == NULL)) {
        return -1;
    }
    memset(wb->divert_wb_flush, 0, (size_t)m->nwords);
    for (uint32_t w = 0; w < m->nwords; w++) {
        wb->divert_gate_bid[w] = -1;
        ec->body_gate_off[w] = UINT32_MAX;
        ec->divert_stub_off[w] = UINT32_MAX;
        ec->gate_word[w] = UINT32_MAX;
        ec->entry_off[w] = UINT32_MAX;
    }
    for (int i = 0; i < exit_aliases->cap; i++) {
        exit_aliases->items[i] = -1;
    }
    for (uint32_t k = 0; k < m->plan.nsites; k++) {
        ec->site_emits[k] = (MJSiteEmit){
            .poll_lbl = -1,
            .hot_lbl = -1,
            .gate_off = UINT32_MAX,
            .bypass_off = UINT32_MAX,
            .tramp_off = UINT32_MAX,
            .jump_off = UINT32_MAX,
            .target_bid = -1,
        };
    }

    ec->nexits = _PyMethodCfg_NumExits(m);
    ec->exit_labels = (ec->nexits > 0)
        ? _PyJitZone_AllocRaw(&m->zone, (size_t)ec->nexits * sizeof(int))
        : NULL;
    if (ec->nexits > 0 && ec->exit_labels == NULL) {
        return -1;
    }
    for (uint32_t ei = 0; ei < ec->nexits; ei++) {
        ec->exit_labels[ei] = -1;
    }
    return 0;
}

static void
mj_emit_outlined_exits(MJEmitCtx *ec, MJTrampolines *tramps)
{
    MJMethod *m = ec->m;
    _PyJitCodegen *c = &ec->c;
    if (c->a.failed || ec->nexits == 0) {
        return;
    }
    _PyJitMethodOutlinedExit *oexits = _PyJitZone_AllocRaw(
        &m->zone, (size_t)ec->nexits * sizeof(_PyJitMethodOutlinedExit));
    if (oexits == NULL) {
        _PyJitAsm_Error(&c->a, "out of memory");
        return;
    }
    for (uint32_t ei = 0; ei < ec->nexits; ei++) {
        const MJExitAction *act = _PyMethodCfg_ExitAction(m, (MJExitId){ei});
        oexits[ei] = (_PyJitMethodOutlinedExit){
            .word = act->word,
            .entry = act->entry,
            .kind = act->kind,
            .use_frame_ip = act->use_frame_ip,
        };
    }
    _PyMethodTarget_EmitOutlinedExits(c, &ec->me, tramps, oexits,
                                      ec->exit_labels, ec->nexits);
}

static int
mj_emit_code_streams(MJEmitCtx *ec)
{
    MJMethod *m = ec->m;
    _PyJitCodegen *c = &ec->c;

    ExitAliases exit_aliases = {0};
    MJWbEmit wb = {0};
    MJSnapStubList snap_stubs = {0};
    if (mj_init_code_stream_state(ec, &exit_aliases, &wb) < 0) {
        return -1;
    }

    if (mj_prepare_code_stream_targets(ec) < 0) {
        return -1;
    }
    const _PyJitMethodEmit *me = &ec->me;
    /* Inline direct dispatch at every hot call/return site when tail-call
     * epilogues need no register pops (gives every call & return site its own
     * IBP slot, eliminating shared tramp_dispatch thrashing). */
    int inline_hot_dispatch =
        _PyMethodTarget_CanInlineHotDispatch(c, ec->hot_dispatch_count);

    ec->fast_entry_off = UINT32_MAX;
    ec->fast_entry_tuple2_off = UINT32_MAX;
    ec->leaf_entry_off = UINT32_MAX;

    MJTrampolines tramps = {
        .shared_prologue      = _PyJitAsm_Label(&c->a),
        .tramp_interpret      = _PyJitAsm_Label(&c->a),
        .tramp_diverted       = _PyJitAsm_Label(&c->a),
        .tramp_miss           = _PyJitAsm_Label(&c->a),
        .tramp_dispatch       = _PyJitAsm_Label(&c->a),
        .tramp_trace_hot      = _PyJitAsm_Label(&c->a),
        .tramp_redirect       = _PyJitAsm_Label(&c->a),
        .tramp_raise          = _PyJitAsm_Label(&c->a),
        .tramp_raise_word     = _PyJitAsm_Label(&c->a),
        .tramp_drain          = _PyJitAsm_Label(&c->a),
        .tramp_drain_preserve = _PyJitAsm_Label(&c->a),
        .tramp_fast_bail      = _PyJitAsm_Label(&c->a),
        .tramp_fast_drain     = _PyJitAsm_Label(&c->a),
        .tramp_fast_ret_bail  = _PyJitAsm_Label(&c->a),
        .tramp_fast_ret_bail_word = _PyJitAsm_Label(&c->a),
        .fast1_fb_ret0_lbl    = -1,
        .fast2_fb_ret0_lbl    = -1,
        .leaf_fb_ret0_lbl     = -1,
        .fast_entry_lbl       = m->plan.has_fast_entry ? _PyJitAsm_Label(&c->a) : -1,
        .fast_entry_body_lbl  = m->plan.has_fast_entry ? _PyJitAsm_Label(&c->a) : -1,
        .fast_entry_t2_lbl    = m->plan.has_fast_tuple2 ? _PyJitAsm_Label(&c->a) : -1,
        .fast_entry_t2_body_lbl = m->plan.has_fast_tuple2 ? _PyJitAsm_Label(&c->a) : -1,
        .leaf_entry_lbl       = m->plan.has_leaf_entry ? _PyJitAsm_Label(&c->a) : -1,
        .leaf_entry_body_lbl  = m->plan.has_leaf_entry ? _PyJitAsm_Label(&c->a) : -1,
        .double_offset_lbl    = -1,
        .int_base_lbl         = -1,
    };

    int needs_prologue = _PyMethodTarget_NeedsSharedPrologue(c, me);
    int w0_inline = ec->w0_inline;
    int inline_rest_prologues =
        _PyMethodTarget_CanInlineRestPrologues(c, ec->above);

    /* 1. Entry 0 direct fallthrough (or shared prologue fallback when w0 is
     * not lowered/hot). */
    int shared_prologue_emitted = 0;
    if (w0_inline) {
        if (m->plan.has_fast_entry) {
            _PyMethodTarget_EmitW0FastEntries(
                c, me, ec->cg_blocks[ec->w0_entry_block].label, &tramps,
                &ec->entry_off[0], &ec->fast_entry_off,
                &ec->fast_entry_tuple2_off);
        }
        else {
            ec->entry_off[0] = _PyMethodTarget_EmitW0InlineEntry(
                c, me, needs_prologue ? MJ_ENTRY_PROLOGUE : MJ_ENTRY_BARE);
        }
    }
    else if (needs_prologue) {
        _PyMethodTarget_EmitSharedPrologue(c, me, tramps.shared_prologue);
        shared_prologue_emitted = 1;
    }

    /* 1b. Reuse the authoritative entry classification from Phase 1: only
     * FUNC / CALL_CONT / GEN_RESUME / OSR_LOOP emit hot trampolines; all
     * other legally enterable words stay populated in exec->jit_entries[]
     * via compact cold stubs. */
    const uint8_t *hot_entry = ec->hot_entry;
    const int32_t *block_hot_word = ec->block_hot_word;
    int has_hot_entries = ec->has_hot_entries;

    MJAnnotBuilder annot_builder;
    uint8_t *is_loop_hdr = NULL;
    MJAnnotBuilder *ab = mj_annot_begin_method(ec, &annot_builder, &is_loop_hdr);

    /* 2. Hot blocks */
    mj_emit_hot_blocks(ec, &tramps, &exit_aliases, &wb, &snap_stubs, ab,
                       is_loop_hdr, block_hot_word, inline_rest_prologues,
                       needs_prologue, inline_hot_dispatch);

    /* 2b. Hot shared dispatch trampoline (when used by hot blocks) */
    bind_block_emit(c, NULL, NULL);
    int hot_dispatched = 0;
    if (!c->a.failed && (!inline_hot_dispatch || tramps.hot_dispatch_used) &&
        (tramps.used & MJ_TRAMP_DISPATCH)) {
        _PyMethodTarget_EmitDispatchTrampoline(c, me, &tramps);
        hot_dispatched = 1;
    }

    /* 2c. Remaining hot external resume entries not inlined in section 2. */
    if (!c->a.failed && has_hot_entries) {
        _PyMethodTarget_EmitExternalEntries(c, me, &tramps, needs_prologue,
                                            w0_inline, inline_rest_prologues,
                                            ec->above, hot_entry, 1,
                                            &shared_prologue_emitted,
                                            ec->entry_off);
    }

    /* 2d. Speculative frameless register-arg leaf_entry body (in .hot). */
    mj_emit_leaf_stream(ec, &tramps, &exit_aliases,
                        needs_prologue && !has_hot_entries);

    ec->hot_bytes = c->a.len;

    /* Switch to cold stream for cold blocks, cold closes, stubs, trampolines,
     * remaining external entries, and constant pool. */
    _PyJitAsm_BeginCold(&c->a);
    _PyMethodTarget_BeginCold(c, me, needs_prologue);
    uint32_t annot_nhot = (ab != NULL) ? ab->nblocks : 0;
    if (ab != NULL) {
        _PyJitAnnot_BeginCold(&ab->shared, ec->hot_bytes);
    }

    /* 3. Cold blocks */
    mj_emit_cold_blocks(ec, &tramps, &exit_aliases, &wb, ab);

    /* 4. Deferred cold closes */
    bind_block_emit(c, NULL, NULL);
    if (!c->a.failed && c->ncolds > 0) {
        _PyMethodTarget_EmitColdCloses(c, me, wb.cold_wb_flush, &tramps);
    }

    /* 4b. Cold write-back flush stubs and guard-snapshot stubs */
    for (uint32_t fi = 0; fi < wb.nstubs && !c->a.failed; fi++) {
        _PyJitAsm_Bind(&c->a, wb.stubs[fi].stub_label);
        _PyMethodTarget_FlushPinnedLocals(c, me, wb.stubs[fi].mask);
        _PyJitTarget_Jump(c, wb.stubs[fi].tgt_label);
    }
    if (!c->a.failed && snap_stubs.nstubs > 0) {
        _PyMethodSnap_EmitStubs(c, &snap_stubs);
    }

    /* 4c. Cold canonical reload stubs for split-entry carries */
    mj_emit_carry_reload_stubs(ec);

    /* 5. Per-word cold divert stubs and merged-word gate propagation */
    mj_emit_divert_stubs(ec, &tramps, &wb);

    /* 6. Per-site Jump.Warm cold stubs */
    for (uint32_t k = 0; k < m->plan.nsites && !c->a.failed; k++) {
        if (!ec->site_emits[k].emitted) {
            continue;
        }
        _PyMethodTarget_EmitOsrSiteStubs(c, me, k, &ec->site_emits[k], &tramps);
    }

    /* 6b. Deduplicated outlined empty terminal exit stubs */
    mj_emit_outlined_exits(ec, &tramps);

    /* 7. Shared exit trampolines */
    if (!c->a.failed) {
        _PyMethodTarget_EmitTrampolines(c, me, &tramps, ec->above, !hot_dispatched);
    }

    /* Alias outlined REDIRECT exits now that tramp_redirect is bound. */
    if (!c->a.failed && ec->nexits > 0) {
        for (uint32_t ei = 0; ei < ec->nexits; ei++) {
            if (ec->exit_labels[ei] >= 0 &&
                _PyMethodCfg_ExitAction(m, (MJExitId){ei})->kind == MJ_EXIT_REDIRECT)
            {
                _PyJitAsm_AliasLabel(&c->a, jit_label_from_raw(ec->exit_labels[ei]),
                                     jit_label_from_raw(tramps.tramp_redirect));
            }
        }
    }

    /* 8. Remaining (cold) external entry stubs */
    if (!c->a.failed) {
        _PyMethodTarget_EmitExternalEntries(c, me, &tramps, needs_prologue,
                                            w0_inline, inline_rest_prologues,
                                            ec->above, hot_entry, 0,
                                            &shared_prologue_emitted,
                                            ec->entry_off);
    }

    /* 9. Constant pool */
    if (!c->a.failed) {
        _PyJitTarget_Constants(c);
    }
    if (c->a.failed) {
        if (ab != NULL) {
            PyMem_RawFree(ab->blocks);
            _PyJitAnnot_Abort(&ab->shared);
        }
        return -1;
    }

    mj_verify_body_gates(m, ec->reachable, ec->body_gate_off, ec->divert_stub_off);

    /* Resolve exit label aliases */
    for (int e = 0; e < c->nexits; e++) {
        assert(e < exit_aliases.cap);
        if (e < exit_aliases.cap && exit_aliases.items[e] >= 0) {
            c->a.labels[c->exits[e].label] = c->a.labels[exit_aliases.items[e]];
        }
    }
    ec->cold_bytes = c->a.len - ec->hot_bytes;
    ec->call_patches = tramps.call_patches;
    ec->ncall_patches = tramps.ncall_patches;
    mj_annot_finish_method(ec, ab, annot_nhot);
    return 0;
}

/* Patch direct-call sites targeting already-compiled callees while hot/cold
 * pages are still RW inside _PyJitAsm_PlaceSplit(), avoiding an immediate
 * post-seal unseal/reseal pair on every compile with live direct callees. */
static int
mj_pre_seal_direct_calls(const _PyJitCode *hot, const _PyJitCode *cold,
                         void *vctx)
{
    MJEmitCtx *ec = (MJEmitCtx *)vctx;
    const _PyCodeExec *self_exec = ec->m->exec;
    for (uint32_t pi = 0; pi < ec->ncall_patches; pi++) {
        const MJCallPatchEmit *pe = &ec->call_patches[pi];
        if (pe->callee == NULL || pe->callee == self_exec) {
            continue;
        }
        const void *tgt = _PyMethodJit_CallSiteTarget(pe->callee, pe->kind);
        if (tgt == NULL) {
            continue;
        }
        uint8_t *call_at = _PyJitAsm_ResolveOffset(
            pe->call_off, ec->hot_bytes, hot->start, cold->start);
        (void)_PyMethodTarget_PatchDirectCallUnsealed(call_at, tgt);
    }
    return 0;
}

/* Split W^X placement into hot/cold pools and attach dispatch tables and
 * method-JIT metadata to m->unit. */
static int
mj_emit_place_and_attach(MJEmitCtx *ec)
{
    MJMethod *m = ec->m;
    _PyJitUnit *unit = m->unit;
    _PyJitPlaceOpts place_opts = {
        .pool = _PyJIT_MEM_HOT,
        .with_unwind = 1,
        .pre_seal = ec->ncall_patches > 0 ? mj_pre_seal_direct_calls : NULL,
        .pre_seal_ctx = ec->ncall_patches > 0 ? ec : NULL,
    };
    if (_PyJitAsm_PlaceSplit(&ec->c.a, &place_opts, &unit->code, &unit->cold_code,
                             &unit->unwind) < 0) {
        return -1;
    }

    /* Allocate dispatch pointer table and method-JIT metadata in non-RX heap */
    const void **entries = PyMem_RawMalloc((size_t)m->nwords * sizeof(const void *));
    MJUnitMeta *meta = PyMem_RawMalloc(sizeof(MJUnitMeta));
    uint64_t *rejoin_bits = (m->nwords <= 64)
        ? &unit->rejoin_inline
        : PyMem_RawCalloc(((size_t)m->nwords + 63u) / 64u, sizeof(uint64_t));
    MJCallPatchSite *call_sites = (ec->ncall_patches > 0)
        ? PyMem_RawCalloc((size_t)ec->ncall_patches, sizeof(MJCallPatchSite))
        : NULL;
    MJViterDesc *viter_descs = (m->regions.nviter_loops > 0)
        ? PyMem_RawCalloc((size_t)m->regions.nviter_loops, sizeof(MJViterDesc))
        : NULL;
    if (entries == NULL || meta == NULL || rejoin_bits == NULL ||
        (ec->ncall_patches > 0 && call_sites == NULL) ||
        (m->regions.nviter_loops > 0 && viter_descs == NULL)) {
        _PyJitUnwind_FreeBuf(&unit->unwind);
        _PyJitMemory_Free(&unit->code);
        _PyJitMemory_Free(&unit->cold_code);
        PyMem_RawFree(entries);
        PyMem_RawFree(meta);
        PyMem_RawFree(call_sites);
        PyMem_RawFree(viter_descs);
        if (rejoin_bits != NULL && rejoin_bits != &unit->rejoin_inline) {
            PyMem_RawFree(rejoin_bits);
        }
        return -1;
    }
    for (int vid = 0; vid < m->regions.nviter_loops; vid++) {
        const MJVirtualIterLoop *vl = &m->regions.viters[vid];
        if (!vl->expanded) {
            continue;
        }
        viter_descs[vid] = (MJViterDesc){
            .kind = vl->kind,
            .has_const_start = vl->has_const_start,
            .slice_open_stop = vl->slice_open_stop,
            .has_unpack2 = vl->has_unpack2,
            .it_slot = vl->it_slot,
            .cur_slot = vl->cur_slot,
            .dst0_slot = vl->dst0_slot,
            .dst1_slot = vl->dst1_slot,
            .item_slot = vl->item_slot,
            .const_start = vl->const_start,
            .const_stop = vl->const_stop,
        };
    }

    mj_fill_unit_tables(m, ec->hot_bytes, unit->code.start, unit->cold_code.start,
                        ec->entry_off, ec->site_emits, entries);

    for (uint32_t pi = 0; pi < ec->ncall_patches; pi++) {
        const MJCallPatchEmit *pe = &ec->call_patches[pi];
        assert(pe->fb_lbl >= 0 && pe->fb_lbl < ec->c.a.nlabels);
        const _PyJitLabel *lbl = &ec->c.a.labels[pe->fb_lbl];
        assert(lbl->off != UINT32_MAX);
        call_sites[pi].call_at = _PyJitAsm_ResolveOffset(
            pe->call_off, ec->hot_bytes, unit->code.start, unit->cold_code.start);
        call_sites[pi].fallback =
            (lbl->is_cold ? unit->cold_code.start : unit->code.start) + lbl->off;
        call_sites[pi].callee = pe->callee;
        call_sites[pi].kind = pe->kind;
    }

    if (rejoin_bits == &unit->rejoin_inline) {
        unit->rejoin_inline = 0;
    }
    const void *shared_interp_stub = NULL;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head) {
            continue;
        }
        const MJWordEntryPlan *ep = &ec->entry_plan[w];
        if (!ep->want_ext_entry) {
            if (shared_interp_stub == NULL && ec->entry_off[w] != UINT32_MAX) {
                shared_interp_stub = entries[w];
            }
            continue;
        }
        if (ep->can_rejoin) {
            rejoin_bits[w >> 6] |= (uint64_t)1 << (w & 63);
        }
    }
    meta->nwords = m->nwords;
    meta->body_gate_off = ec->body_gate_off;
    meta->divert_stub_off = ec->divert_stub_off;
    meta->gate_word = ec->gate_word;
    meta->shared_interpret_stub = shared_interp_stub;
    meta->globals_cell = m->plan.globals_cell;
    meta->builtins_cell = m->plan.builtins_cell;
    meta->mat_chains = m->regions.mat_chains;
    meta->call_sites = call_sites;
    meta->ncall_sites = ec->ncall_patches;
    meta->viters = viter_descs;
    meta->nviters = (uint8_t)m->regions.nviter_loops;
    meta->pea_tuples_sunk = m->stats.pea_tuples_sunk;
    meta->dead_stores_elided = m->stats.dead_stores_elided;
    meta->const_guards_folded = m->stats.const_guards_folded;
    meta->sunk_temp_copies = m->stats.sunk_temp_copies;
    meta->rc_ops_elided = m->stats.rc_ops_elided;
    meta->annot = ec->annot;
    ec->annot = NULL;
    ec->body_gate_off = NULL;
    ec->divert_stub_off = NULL;
    ec->gate_word = NULL;
    m->plan.globals_cell = NULL;
    m->plan.builtins_cell = NULL;
    m->regions.mat_chains = NULL;
    unit->method_meta = meta;
    unit->entries = (const void *const *)entries;
    unit->fast_entry = (ec->fast_entry_off != UINT32_MAX)
        ? (const void *)_PyJitAsm_ResolveOffset(
            ec->fast_entry_off, ec->hot_bytes,
            unit->code.start, unit->cold_code.start)
        : NULL;
    unit->fast_entry_tuple2 = (ec->fast_entry_tuple2_off != UINT32_MAX)
        ? (const void *)_PyJitAsm_ResolveOffset(
            ec->fast_entry_tuple2_off, ec->hot_bytes,
            unit->code.start, unit->cold_code.start)
        : NULL;
    unit->leaf_entry = (ec->leaf_entry_off != UINT32_MAX)
        ? (const void *)_PyJitAsm_ResolveOffset(
            ec->leaf_entry_off, ec->hot_bytes,
            unit->code.start, unit->cold_code.start)
        : NULL;
    unit->leaf_pure = (ec->leaf_entry_off != UINT32_MAX &&
                       !m->plan.leaf_is_recursive && !m->plan.leaf_calls_other) ? 1 : 0;
    unit->rejoin_bits = rejoin_bits;
    unit->hot_bytes = ec->hot_bytes;
    unit->cold_bytes = ec->cold_bytes;
    if (meta->ncall_sites > 0) {
        _PyMethodJit_AttachCallSites(unit, m->exec, /*pre_patched=*/1);
    }
#if !defined(NDEBUG) || defined(Py_DEBUG)
    {
        uint32_t nb = _PyMethodCfg_NumBlocks(m);
        uint8_t *block_carry_in = (nb > 0)
            ? _PyJitZone_Alloc(&m->zone, (size_t)nb) : NULL;
        if (block_carry_in != NULL) {
            for (uint32_t bi = 0; bi < nb; bi++) {
                if (ec->carries != NULL && ec->carries[bi].active) {
                    block_carry_in[bi] = ec->carries[bi].split_entry
                        ? (uint8_t)MJ_CARRY_IN_SPLIT
                        : (uint8_t)MJ_CARRY_IN_UNIFORM;
                }
                else {
                    block_carry_in[bi] = (uint8_t)MJ_CARRY_IN_NONE;
                }
            }
        }
        _PyMethodJit_VerifyPublishedUnit(m, ec->entry_plan, ec->reachable,
                                         block_carry_in, ec->block_hot_word,
                                         ec->w0_entry_block);
    }
#endif
    return 0;
}

#if !defined(NDEBUG) || defined(Py_DEBUG)
/* Helper for V65: return 1 iff skipped instruction `k` is a value-producing
 * load whose value remains live in a register (pinned local or active carry). */
static int
mj_v65_is_value_skip(const MJMethod *m, JitBlockId bid,
                     const BlockAlloc *ba, const MJCarry *cy, uint32_t k)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    int matched = 0;
    if (ba->loc == NULL || k >= sp.n) {
        return matched;
    }
    int slot = -1;
    if (mj_is_cur_frame_slot_load(ir, &sp.ins[k], &slot) &&
        ba->loc[k].where == _PyJIT_LOC_GPR)
    {
        for (int p = 0; p < m->plan.npinned_locals; p++) {
            if (slot == m->plan.pinned_slot[p] &&
                ba->loc[k].reg == m->plan.pinned_reg[p])
            {
                matched = 1;
                break;
            }
        }
    }
    if (!matched && cy != NULL && cy->active) {
        for (uint8_t j = 0; j < cy->ncarry; j++) {
            if ((uint32_t)cy->load_ins[j] == k &&
                (ba->loc[k].where == _PyJIT_LOC_GPR ||
                 ba->loc[k].where == _PyJIT_LOC_FPR))
            {
                matched = 1;
                break;
            }
        }
    }
    return matched;
}

/* Verifier V65: Pre-emission plan verification run right before native
 * machine-code generation (`mj_emit_code_streams`). Independently validates
 * finalized `skip[]`, guard/snapshot coupling & home availability, cross-block
 * edge carries, and `wb_mask` coherence. */
static void
mj_v65_verify_case_carry_edge(const MJEmitCtx *ec, uint32_t bi,
                              const _PyJitIR *ir, const MJCarry *cy,
                              const MJCarryEdge *ce, uint8_t j,
                              uint32_t li, _PyJitLoc dloc)
{
    const MJMethod *m = ec->m;
    assert(!cy->is_frame_slot[j]);
    JitBlockId pbid = jit_block_id(ce->pred);
    assert(_PyMethodCfg_TermKind(m, pbid) == MJ_TERM_CASES);
    const MJTermCases *pcs = _PyMethodCfg_TermCases(m, pbid);
    assert(ce->pred_case < pcs->ncases);
    assert(_PyMethodCfg_Succ(m, pbid, ce->pred_case).v == (int32_t)bi);
    const _PyJitOpInfo *pinfo = &_PyJit_Ops[pcs->call_op];
    assert(pinfo->outcomes != NULL && ce->pred_case < pinfo->ncases);
    int dst_cls = (dloc.where == _PyJIT_LOC_FPR) ? _PyJIT_FPR : _PyJIT_GPR;
    assert(dst_cls == _PyJitCodegen_Class(ir, li));
    if (!ce->is_second[j]) {
        assert(pcs->payload_slot[ce->pred_case] == (int16_t)cy->tpl_slot[j]);
        const _PyTraceCOutcome *o = &pinfo->outcomes[ce->pred_case];
        assert(o->payload != _PyTRACE_PART_NONE);
        int p_cls = (pinfo->cases[ce->pred_case] == _PyJIT_REP_F64)
            ? _PyJIT_FPR : _PyJIT_GPR;
        assert(p_cls == dst_cls);
        _PyTraceCallLayout layout;
        assert(_PyJitAbi_Classify(&_PyJitTarget_CAbi, &pinfo->csig, &layout) == 0);
        if ((o->payload == _PyTRACE_PART_R0 || o->payload == _PyTRACE_PART_R1) &&
            !layout.result_in_memory)
        {
            int ridx = o->payload - _PyTRACE_PART_R0;
            assert(ridx >= 0 && ridx < layout.nresult);
            assert(layout.result[ridx].at.where == _PyJIT_LOC_GPR ||
                   layout.result[ridx].at.where == _PyJIT_LOC_FPR);
            (void)ridx;
            /* On AAPCS64 (agg_hfa_only=1), mixed 16B structs such as
             * _PyRopCaseDouble return an f64 payload in a GPR (x1), which
             * _PyJitTarget_Move transfers to FPR via fmov. */
            if (!_PyJitTarget_CAbi.agg_hfa_only || dst_cls != _PyJIT_FPR) {
                assert(mj_cases_payload_abi_reg(m, pbid, ce->pred_case, dst_cls) >= 0);
            }
        }
        return;
    }
    assert(pcs->second_slot[ce->pred_case] == (int16_t)cy->tpl_slot[j]);
    assert(dst_cls == _PyJIT_GPR);
    assert(ec->max_slots < 32768u);
    JitInsSpan psp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, pbid));
    _PyJitRef out_ref = pcs->call_out_slot;
    assert(pinfo->out == _PyTRACE_OUT_SLOT &&
           pcs->call_nargs > 0 &&
           out_ref != _PyJIT_NO_REF &&
           pcs->call_args[pcs->call_nargs - 1] == out_ref &&
           out_ref < psp.n &&
           psp.ins[out_ref].op == _PyJIT_OP_core_Slot);
}

static void
_PyMethodJit_VerifyEmissionPlan(const MJEmitCtx *ec)
{
    const MJMethod *m = ec->m;
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    uint8_t mut_pin_mask = 0;
    for (int p = 0; p < m->plan.npinned_locals && p < MJ_MAX_PINNED_LOCALS; p++) {
        if (m->plan.pinned_is_mut[p]) {
            mut_pin_mask |= (uint8_t)(1u << p);
        }
    }

    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!ec->reachable[bi]) {
            continue;
        }
        JitBlockId bid = jit_block_id((int32_t)bi);
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        const BlockAlloc *ba = &ec->ballocs[bi];
        const MJCarry *cy = &ec->carries[bi];
        uint8_t wb_mask = _PyMethodCfg_WbMask(m, bid);
        uint8_t wb_unc_mask = _PyMethodCfg_WbUncountedMask(m, bid);
        uint16_t nguards = _PyMethodCfg_NumGuards(m, bid);

        /* 1. wb_mask coherence */
        assert((wb_mask & (uint8_t)~mut_pin_mask) == 0);
        assert((wb_unc_mask & (uint8_t)~wb_mask) == 0);
        if (_PyMethodCfg_IsCold(m, bid)) {
            assert(wb_mask == 0 && wb_unc_mask == 0);
        }
        else if (wb_mask != 0) {
            assert(_PyMethodCfg_LoopDepth(m, bid) > 0 &&
                   _PyMethodCfg_LoopId(m, bid) >= 0 &&
                   _PyMethodCfg_LoopId(m, bid) < MJ_DOM_MAX_LOOPS);
        }

        /* 2. Guard / snapshot coupling & snapshot home availability */
        assert(nguards == _PyJitIR_NSnaps(ir));
        uint8_t guard_seen_ins[MJ_MAX_BLOCK_GUARDS];
        if (nguards > 0) {
            assert(nguards <= MJ_MAX_BLOCK_GUARDS);
            memset(guard_seen_ins, 0, nguards);
            for (uint16_t g = 0; g < nguards; g++) {
                MJTarget gt = _PyMethodCfg_GuardTargetEx(m, bid, g);
                assert((mj_target_is_block(gt) && (uint32_t)mj_target_block(gt).v < nb) ||
                       (mj_target_is_exit(gt) &&
                        mj_target_exit(gt).v < _PyMethodCfg_NumExits(m)));
            }
        }
        for (uint32_t k = 0; k < sp.n; k++) {
            const _PyJitIns *ins = &sp.ins[k];
            if (ins->snap == _PyJIT_NO_SNAP) {
                continue;
            }
            assert(ins->snap < nguards);
            assert(!guard_seen_ins[ins->snap]);
            guard_seen_ins[ins->snap] = 1;
            assert(ba->skip == NULL || !ba->skip[k]);
            const _PyJitSnap *s = _PyMethodCfg_GuardSnap(m, bid, ins->snap);
            if (s->nhomes == 0) {
                continue;
            }
            assert(s->nhomes <= MJ_SNAP_MAX_HOMES);
            assert(s->homes + s->nhomes <= _PyJitIR_NHomes(ir));
            assert(ec->snap_plan.blocks != NULL && bi < ec->snap_plan.nblocks &&
                   ec->snap_plan.blocks[bi].has_snaps);
            assert(ba->loc != NULL && ba->end != NULL);
            const _PyJitHome *shomes = _PyJitIR_SnapHomes(ir, ins->snap);
            for (uint32_t h = 0; h < s->nhomes; h++) {
                const _PyJitHome *hm = &shomes[h];
                _PyJitRef v = hm->value;
                assert(hm->frame == 0);
                assert(hm->restore == _PyJIT_RESTORE_STORE);
                assert((int)hm->slot >= ec->snap_plan.nfixed &&
                       hm->slot < MJ_DEAD_STORE_SLOTS);
                assert(v < k && sp.ins[v].rep == _PyJIT_REP_WORD);
                assert(ba->skip == NULL || !ba->skip[v] ||
                       mj_v65_is_value_skip(m, bid, ba, cy, v));
                if (sp.ins[v].op != _PyJIT_OP_core_Const &&
                    ba->loc[v].where != _PyJIT_LOC_CONST)
                {
                    assert(ba->loc[v].where == _PyJIT_LOC_GPR ||
                           ba->loc[v].where == _PyJIT_LOC_SPILL);
                    assert(ba->end[v] > k);
                }
            }
        }

        /* 3. skip[] coherence: no non-value skipped instruction may be live-used */
        if (ba->skip != NULL && sp.n > 0) {
            for (uint32_t k = 0; k < sp.n; k++) {
                if (ba->skip[k]) {
                    assert(sp.ins[k].snap == _PyJIT_NO_SNAP);
                    continue;
                }
                const _PyJitIns *ins = &sp.ins[k];
                const _PyJitRef *args = _PyJitSpan_Operands(sp, ins);
                for (int i = 0; i < ins->nargs; i++) {
                    _PyJitRef r = args[i];
                    if (r < sp.n && ba->skip[r]) {
                        assert(mj_v65_is_value_skip(m, bid, ba, cy, r));
                    }
                }
                if (ins->keeper != _PyJIT_NO_REF && ins->keeper < sp.n &&
                    ba->skip[ins->keeper])
                {
                    assert(mj_v65_is_value_skip(m, bid, ba, cy, ins->keeper));
                }
            }
            MJTermUseIter tit = _PyMethodCfg_TermUses(m, bid);
            _PyJitRef r;
            while (mj_term_use_next(&tit, &r)) {
                if (r < sp.n && ba->skip[r]) {
                    assert(mj_v65_is_value_skip(m, bid, ba, cy, r));
                }
            }
        }

        /* 4. Edge-carry coherence (extends V60 to full pre-emission state) */
        if (cy->active) {
            assert(cy->ncarry > 0 && cy->ncarry <= MJ_MAX_CARRY);
            assert(cy->npreds > 0 && cy->npreds <= MJ_MAX_PHI_PREDS);
            assert(ba->skip != NULL && ba->loc != NULL);
            for (uint8_t j = 0; j < cy->ncarry; j++) {
                uint32_t li = (uint32_t)cy->load_ins[j];
                assert(li < sp.n && ba->skip[li] == 1);
                _PyJitLoc dloc = ba->loc[li];
                assert(dloc.where == _PyJIT_LOC_GPR ||
                       dloc.where == _PyJIT_LOC_FPR);
                for (uint8_t e = 0; e < cy->npreds; e++) {
                    const MJCarryEdge *ce = &cy->edges[e];
                    assert(ce->pred >= 0 && (uint32_t)ce->pred < nb &&
                           ec->reachable[ce->pred]);
                    if (ce->pred_case >= 0) {
                        mj_v65_verify_case_carry_edge(ec, bi, ir, cy, ce, j, li, dloc);
                        continue;
                    }
                    JitBlockId pbid = jit_block_id(ce->pred);
                    uint32_t pir_nins = _PyJitIR_NIns(_PyMethodCfg_BlockIR(m, pbid));
                    const BlockAlloc *pba = &ec->ballocs[ce->pred];
                    _PyJitRef sr = ce->src_ref[j];
                    assert(sr < pir_nins && pba->loc != NULL);
                    assert(pba->skip == NULL || !pba->skip[sr] ||
                           mj_v65_is_value_skip(m, pbid, pba,
                                                &ec->carries[ce->pred], sr));
                    _PyJitLoc sloc = pba->loc[sr];
                    assert(sloc.where == _PyJIT_LOC_GPR ||
                           sloc.where == _PyJIT_LOC_FPR ||
                           sloc.where == _PyJIT_LOC_CONST);
                    if (!mj_branch_edge_can_move(ec, ce->pred, (int32_t)bi)) {
                        assert(_PyJitLoc_Equal(sloc, dloc));
                    }
                    if (!ce->need_mem[j]) {
                        assert((uint32_t)ce->store_ins[j] < pir_nins);
                        assert(pba->skip != NULL &&
                               pba->skip[ce->store_ins[j]] == 1);
                        if (cy->is_frame_slot[j]) {
                            assert(mj_fslot_overwritten_before_observe(
                                ec, bid, li, cy->tpl_slot[j], 0, 0, NULL, NULL));
                        }
                    }
                }
            }
        }
    }

    /* 5. E6 pre-emission check: every word marked want_ext_entry in
     * MJWordEntryPlan must have zero register carries on entry (no uniform
     * carry; split-entry reload stubs must never be attached to hot/inline
     * entry prologues). */
    if (ec->entry_plan != NULL) {
        for (uint32_t w = 0; w < m->nwords; w++) {
            const MJWordEntryPlan *ep = &ec->entry_plan[w];
            if (!ep->want_ext_entry) {
                continue;
            }
            assert(ep->entry_bid >= 0 && (uint32_t)ep->entry_bid < nb);
            assert(ec->reachable[ep->entry_bid]);
            const MJCarry *ecy = &ec->carries[ep->entry_bid];
            if (ecy->active) {
                assert(ecy->split_entry);
                assert(ec->block_hot_word[ep->entry_bid] < 0);
                assert(ep->entry_bid != ec->w0_entry_block);
                assert((ep->entry_reasons &
                        (MJ_ENTRY_FUNC | MJ_ENTRY_CALL_CONT |
                         MJ_ENTRY_GEN_RESUME)) == 0);
            }
        }
    }
}
#endif

int
_PyMethodJit_EmitMethod(MJMethod *m)
{
    MJEmitCtx ec = {.m = m};
    if (mj_emit_simplify_and_order(&ec) < 0 ||
        mj_emit_plan_carries(&ec) < 0 ||
        mj_emit_alloc_and_size(&ec) < 0) {
        PyMem_RawFree(ec.body_gate_off);
        PyMem_RawFree(ec.divert_stub_off);
        PyMem_RawFree(ec.gate_word);
        mj_annot_free(ec.annot);
        return -1;
    }
#if !defined(NDEBUG) || defined(Py_DEBUG)
    _PyMethodJit_VerifyEmissionPlan(&ec);
#endif
    if (mj_emit_code_streams(&ec) < 0 ||
        mj_emit_place_and_attach(&ec) < 0) {
        PyMem_RawFree(ec.body_gate_off);
        PyMem_RawFree(ec.divert_stub_off);
        PyMem_RawFree(ec.gate_word);
        mj_annot_free(ec.annot);
        return -1;
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
