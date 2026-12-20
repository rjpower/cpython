/*
 * Core CFG and IR optimization passes for the Method JIT, driven by pass.c:
 * CFG threading and exit deduplication (_PyMethodPass_ThreadCfg), constant
 * TplStore jump folding (_PyMethodPass_FoldTplJumps), forward dominator-fact
 * propagation and simplification (_PyMethodPass_DomOpt), ForIter range
 * specialization (_PyMethodPass_ForIterIdx), slot forwarding and dead-store
 * cleanup (_PyMethodPass_ForwardSlots, _PyMethodPass_LateCleanup), and
 * known-zero temp-copy sinking (_PyMethodPass_SinkTempCopies).
 *
 * Also provides frame-slot alias/observation queries and the canonical
 * known-zero must-analysis (_PyMethodOpt_ComputeKnownZero) shared with
 * snap.c. Frame observation barriers, guard departure points, and own.Close
 * boundaries are preserved across every rewrite, and known-zero analysis
 * fails closed if fixed-point iteration does not converge. Dominator setup,
 * LICM, RC elision, and PEA live in dom.c, licm.c, rc.c, and pea.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_bitutils.h"        // _Py_popcount64()
#include "pycore_code.h"            // _PyCode_IRFixed()
#include "pycore_interpframe.h"
#include "jit_simplify.h"           // _PyJitFacts, _PyJitFold_*, _PyJitSimplify_*
#include "jit_method.h"
#include "pycore_object.h"          // _Py_IsImmortal()
#include "pycore_pystate.h"         // _PyStackChunk
#include "jit_ir.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "opt.h"

/* ---- CFG reachability, threading, and exit deduplication ---- */

static int
mj_ir_is_const_only(const _PyJitIR *ir)
{
    for (uint32_t k = 0; k < ir->nins; k++) {
        if (ir->ins[k].op != _PyJIT_OP_trace_Const) {
            return 0;
        }
    }
    return 1;
}

static int
mj_is_viter_boundary(const MJMethod *m, int32_t bid)
{
    if (m->nviter_loops <= 0 || bid < 0) {
        return 0;
    }
    const MJBlock *b = &m->blocks[bid];
    if (b->viter_mat_id >= 0 || b->viter_hdr_id >= 0) {
        return 1;
    }
    for (int vid = 0; vid < m->nviter_loops; vid++) {
        const MJVirtualIterLoop *vl = &m->viters[vid];
        if (!vl->expanded) {
            continue;
        }
        if (bid == vl->header_bid || bid == vl->step_bid ||
            bid == vl->body_entry_bid || bid == vl->done_bid)
        {
            return 1;
        }
    }
    return 0;
}

static int
mj_is_empty_jump(const MJMethod *m, int32_t bid)
{
    if (bid < 0) {
        return 0;
    }
    const MJBlock *b = &m->blocks[bid];
    return !b->has_body_gate && b->nguards == 0 &&
           b->has_fast_ret == 0 && !_PyMethodOpt_BlockHasAuxEdges(b) &&
           b->fast_drain_after == 0 &&
           !mj_is_viter_boundary(m, bid) &&
           b->term == MJ_TERM_JUMP && b->succ[0] >= 0 && b->succ[0] != bid &&
           mj_ir_is_const_only(b->ir);
}

static int32_t
mj_resolve_empty(const MJMethod *m, int32_t bid)
{
    int32_t slow = bid, fast = bid;
    while (mj_is_empty_jump(m, fast)) {
        fast = m->blocks[fast].succ[0];
        if (!mj_is_empty_jump(m, fast)) {
            return fast;
        }
        fast = m->blocks[fast].succ[0];
        slow = m->blocks[slow].succ[0];
        if (fast == slow) {
            return bid;
        }
    }
    return fast;
}

static int32_t
mj_thread_map_cb(int32_t target, void *vctx)
{
    return mj_resolve_empty((const MJMethod *)vctx, target);
}

static int
mj_thread_empty_jumps(MJMethod *m)
{
    int changed = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered && m->winfo[w].entry_block >= 0) {
            int32_t eb = m->winfo[w].entry_block;
            int32_t resolved = mj_resolve_empty(m, eb);
            if (resolved != eb &&
                (!m->blocks[eb].no_ext_entry || m->blocks[resolved].no_ext_entry))
            {
                m->winfo[w].entry_block = resolved;
                changed = 1;
            }
        }
    }
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        if (_PyMethodOpt_BlockRemapEdges(&m->blocks[bi], mj_thread_map_cb, m)) {
            changed = 1;
        }
    }
    return changed;
}

static inline uint64_t
mj_hash_empty_exit(const MJBlock *b)
{
    uint64_t h = (uint64_t)b->term * 0x9e3779b97f4a7c15ULL;
    if (b->term == MJ_TERM_EXIT_RAISE) {
        h ^= (((uint64_t)b->u.exit_raise.word << 32) |
              (uint64_t)b->u.exit_raise.entry) ^
             ((uint64_t)b->u.exit_raise.use_frame_ip << 63);
    }
    else {
        h ^= (uint64_t)b->u.exit.word;
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return h;
}

static int32_t
mj_dedup_map_cb(int32_t target, void *vctx)
{
    const int32_t *remap = (const int32_t *)vctx;
    return remap[target];
}

static int
mj_dedup_empty_exits(MJMethod *m)
{
    uint32_t nb = m->nblocks;
    uint32_t ncand = 0;
    uint32_t nredir = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        const MJBlock *b = &m->blocks[bi];
        if (b->ir->nins != 0 || b->has_body_gate ||
            b->has_fast_ret != 0 || _PyMethodOpt_BlockHasAuxEdges(b) ||
            b->fast_drain_after != 0 ||
            mj_is_viter_boundary(m, (int32_t)bi)) {
            continue;
        }
        if (b->term == MJ_TERM_EXIT_REDIRECT) {
            nredir++;
        }
        else if (b->term == MJ_TERM_EXIT_RAISE ||
                 b->term == MJ_TERM_EXIT_MISS ||
                 b->term == MJ_TERM_EXIT_INTERPRET) {
            ncand++;
        }
    }
    if (ncand <= 1 && nredir <= 1) {
        return 0;
    }
    int32_t *remap = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(int32_t));
    if (remap == NULL) {
        return 0;
    }
    int32_t ht_stack[256];
    int32_t *ht = NULL;
    uint32_t ht_mask = 0;
    if (ncand >= 2) {
        uint32_t ht_cap = 16;
        uint32_t need = (ncand <= (UINT32_MAX >> 2)) ? (ncand * 2u) : ncand;
        while (ht_cap < need && ht_cap < (1u << 30)) {
            ht_cap <<= 1;
        }
        if (ht_cap <= 256) {
            ht = ht_stack;
        }
        else {
            ht = _PyJitZone_Alloc(&m->zone, (size_t)ht_cap * sizeof(int32_t));
            if (ht == NULL) {
                return 0;
            }
        }
        memset(ht, 0xFF, (size_t)ht_cap * sizeof(int32_t));
        ht_mask = ht_cap - 1u;
    }
    int32_t canon_redirect = -1;
    int changed = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        remap[bi] = (int32_t)bi;
        const MJBlock *b = &m->blocks[bi];
        if (b->ir->nins != 0 || b->has_body_gate ||
            b->has_fast_ret != 0 || _PyMethodOpt_BlockHasAuxEdges(b) ||
            b->fast_drain_after != 0 ||
            mj_is_viter_boundary(m, (int32_t)bi)) {
            continue;
        }
        if (b->term == MJ_TERM_EXIT_REDIRECT) {
            if (canon_redirect < 0) {
                canon_redirect = (int32_t)bi;
            }
            else {
                remap[bi] = canon_redirect;
                changed = 1;
            }
        }
        else if (ht != NULL &&
                 (b->term == MJ_TERM_EXIT_RAISE ||
                  b->term == MJ_TERM_EXIT_MISS ||
                  b->term == MJ_TERM_EXIT_INTERPRET)) {
            uint32_t slot = (uint32_t)mj_hash_empty_exit(b) & ht_mask;
            for (;;) {
                int32_t prev = ht[slot];
                if (prev < 0) {
                    ht[slot] = (int32_t)bi;
                    break;
                }
                const MJBlock *p = &m->blocks[prev];
                if (p->term == b->term) {
                    int same = (b->term == MJ_TERM_EXIT_RAISE)
                        ? (p->u.exit_raise.word == b->u.exit_raise.word &&
                           p->u.exit_raise.entry == b->u.exit_raise.entry &&
                           p->u.exit_raise.use_frame_ip == b->u.exit_raise.use_frame_ip)
                        : (p->u.exit.word == b->u.exit.word);
                    if (same) {
                        remap[bi] = prev;
                        changed = 1;
                        break;
                    }
                }
                slot = (slot + 1u) & ht_mask;
            }
        }
    }
    if (!changed) {
        return 0;
    }
    int edge_changed = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered && m->winfo[w].entry_block >= 0) {
            int32_t old_eb = m->winfo[w].entry_block;
            int32_t new_eb = remap[old_eb];
            if (new_eb != old_eb) {
                m->winfo[w].entry_block = new_eb;
                edge_changed = 1;
            }
        }
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (_PyMethodOpt_BlockRemapEdges(&m->blocks[bi], mj_dedup_map_cb, remap)) {
            edge_changed = 1;
        }
    }
    return edge_changed;
}

void
_PyMethodJit_ThreadAndDedupCFG(MJMethod *m)
{
    (void)mj_thread_empty_jumps(m);
    (void)mj_dedup_empty_exits(m);
}

int
_PyMethodPass_ThreadCfg(MJMethod *m, MJPassCtx *ctx)
{
    (void)ctx;
    int c1 = mj_thread_empty_jumps(m);
    int c2 = mj_dedup_empty_exits(m);
    return (c1 || c2) ? MJ_PASS_CHANGED_CFG : MJ_PASS_UNCHANGED;
}

typedef struct {
    uint8_t  *reachable;
    uint32_t *bfs_q;
    uint32_t *qt;
} MJReachCtx;

static void
mj_reach_edge_cb(const MJBlockEdge *edge, void *vctx)
{
    MJReachCtx *rc = (MJReachCtx *)vctx;
    if (edge->target >= 0) {
        uint32_t s = (uint32_t)edge->target;
        if (!rc->reachable[s]) {
            rc->reachable[s] = 1;
            rc->bfs_q[(*rc->qt)++] = s;
        }
    }
}

void
_PyMethodJit_ComputeReachability(const MJMethod *m, uint8_t *reachable,
                                 uint32_t *bfs_q)
{
    memset(reachable, 0, (size_t)m->nblocks);
    uint32_t qh = 0, qt = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered && m->winfo[w].entry_block >= 0) {
            uint32_t eb = (uint32_t)m->winfo[w].entry_block;
            if (!reachable[eb]) {
                reachable[eb] = 1;
                bfs_q[qt++] = eb;
            }
        }
    }
    MJReachCtx rctx = { .reachable = reachable, .bfs_q = bfs_q, .qt = &qt };
    while (qh < qt) {
        uint32_t bi = bfs_q[qh++];
        _PyMethodOpt_BlockForEachEdge(&m->blocks[bi], mj_reach_edge_cb, &rctx);
    }
}

/* ---- Constant-TplStore jump folding ---- */

/* Fold constant-TplStore jump adapters into pure MJ_TERM_BRANCH targets:
 * e.g. B_yes: TplStore(1, #0); jump(B_test) + B_test: Eq(TplLoad #0, 0) ? F : T
 * redirects B_yes directly to T (and B_no directly to F).  Subsequent backward
 * tpl_slot liveness deletes the now-dead TplStore and threads the empty jump. */
int
_PyMethodPass_FoldTplJumps(MJMethod *m, MJPassCtx *ctx)
{
    (void)ctx;
    int changed = 0;
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        MJBlock *p = &m->blocks[bi];
        if (p->has_body_gate || p->nguards != 0 || p->term != MJ_TERM_JUMP) {
            continue;
        }
        int32_t tbid = p->succ[0];
        if (tbid < 0 || tbid == (int32_t)bi) {
            continue;
        }
        const MJBlock *t = &m->blocks[tbid];
        if (t->has_body_gate || t->ir->nins == 0 || t->ir->nins > 64) {
            continue;
        }
        int is_pure_branch = (t->nguards == 0 && t->term == MJ_TERM_BRANCH &&
                              t->u.branch.cond != _PyJIT_NO_REF &&
                              t->u.branch.cond < t->ir->nins);
        /* P must contain only trace.Const and trace.TplStore(const, slot<64). */
        uint64_t has_slot = 0;
        int64_t slot_val[64];
        const _PyJitIR *pir = p->ir;
        int p_ok = 1;
        for (uint32_t k = 0; k < pir->nins; k++) {
            const _PyJitIns *ins = &pir->ins[k];
            if (ins->op == _PyJIT_OP_trace_Const) {
                continue;
            }
            if (ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1 &&
                ins->imm >= 0 && ins->imm < 64) {
                _PyJitRef v = _PyJitIR_Operands(pir, ins)[0];
                if (v < pir->nins && pir->ins[v].op == _PyJIT_OP_trace_Const) {
                    has_slot |= (1ULL << ins->imm);
                    slot_val[ins->imm] = pir->ins[v].imm;
                    continue;
                }
            }
            p_ok = 0;
            break;
        }
        if (!p_ok || has_slot == 0) {
            continue;
        }
        /* Symbolically evaluate pure prefix of T using P's constant tpl_slots.
         * Handles both guaranteed-failing leading trace.Guard(0) and pure
         * MJ_TERM_BRANCH targets. */
        const _PyJitIR *tir = t->ir;
        uint8_t t_has[64];
        int64_t t_val[64];
        int t_ok = 1;
        int redirected = 0;
        for (uint32_t k = 0; k < tir->nins; k++) {
            const _PyJitIns *ins = &tir->ins[k];
            t_has[k] = 0;
            if (ins->op == _PyJIT_OP_trace_Guard && ins->nargs == 1 &&
                ins->snap != _PyJIT_NO_SNAP) {
                _PyJitRef cond = _PyJitIR_Operands(tir, ins)[0];
                if (cond < k && t_has[cond] && t_val[cond] == 0) {
                    p->succ[0] = t->guard_targets[ins->snap];
                    changed = 1;
                    redirected = 1;
                    break;
                }
                t_ok = 0;
                break;
            }
            if (ins->op == _PyJIT_OP_trace_Const) {
                t_has[k] = 1;
                t_val[k] = ins->imm;
            }
            else if (ins->op == _PyJIT_OP_trace_TplLoad &&
                     ins->imm >= 0 && ins->imm < 64 &&
                     (has_slot & (1ULL << ins->imm))) {
                t_has[k] = 1;
                t_val[k] = slot_val[ins->imm];
            }
            else if (ins->nargs > 0 && ins->nargs <= _PyJIT_MAX_ARGS &&
                     _PyJit_Ops[ins->op].pure && _PyJit_Ops[ins->op].ncases == 1 &&
                     _PyJit_Ops[ins->op].nrequires == 0) {
                const _PyJitRef *a = _PyJitIR_Operands(tir, ins);
                uint64_t cv[_PyJIT_MAX_ARGS] = {0};
                int all_c = 1;
                for (int j = 0; j < ins->nargs; j++) {
                    if (a[j] >= k || !t_has[a[j]]) {
                        all_c = 0;
                        break;
                    }
                    cv[j] = (uint64_t)t_val[a[j]];
                }
                int64_t out = 0;
                if (all_c && _PyJitFold_EvalPureOp(ins->op, cv, ins->nargs, &out)) {
                    t_has[k] = 1;
                    t_val[k] = out;
                }
                else {
                    t_ok = 0;
                    break;
                }
            }
            else {
                t_ok = 0;
                break;
            }
        }
        if (!redirected && is_pure_branch && t_ok && t_has[t->u.branch.cond]) {
            p->succ[0] = (t_val[t->u.branch.cond] != 0) ? t->succ[0] : t->succ[1];
            changed = 1;
        }
    }
    return changed;
}

/* ---- Frame-slot helpers & dead/redundant store elimination ---- */

static uint8_t *
mj_ensure_skip_buf(_PyJitZone *zone, uint8_t **skip_ptr, uint32_t nins)
{
    if (*skip_ptr == NULL && nins > 0) {
        *skip_ptr = _PyJitZone_Alloc(zone, (size_t)nins);
        if (*skip_ptr != NULL) {
            memset(*skip_ptr, 0, (size_t)nins);
        }
    }
    return *skip_ptr;
}

static int
mj_ptr_may_alias_cur_frame_slots(const _PyJitIR *ir, _PyJitRef r, int depth)
{
    if (depth > 8 || ir == NULL || r >= ir->nins) {
        return 1;
    }
    const _PyJitIns *ins = &ir->ins[r];
    if (ins->op == _PyJIT_OP_trace_Frame) {
        return 1;
    }
    if (ins->op == _PyJIT_OP_obj_AddressAt) {
        if (ins->field == _PyJIT_FIELD_Frame_slots) {
            return 1;
        }
        return ins->nargs >= 1
            ? mj_ptr_may_alias_cur_frame_slots(
                  ir, _PyJitIR_Operands(ir, ins)[0], depth + 1)
            : 1;
    }
    if (ins->op == _PyJIT_OP_arith_Add ||
        ins->op == _PyJIT_OP_arith_Sub ||
        ins->op == _PyJIT_OP_arith_And)
    {
        if (ins->nargs == 2) {
            const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
            return mj_ptr_may_alias_cur_frame_slots(ir, a[0], depth + 1) ||
                   mj_ptr_may_alias_cur_frame_slots(ir, a[1], depth + 1);
        }
        return 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (ins->rep != _PyJIT_REP_PTR ||
        info->new_frame != 0 ||
        info->fresh != 0 ||
        _PyJitOp_IsBlockPrelude(ins->op) ||
        ins->op == _PyJIT_OP_trace_Slot ||
        ins->op == _PyJIT_OP_val_AsObject)
    {
        return 0;
    }
    if (_PyJitOp_IsLoad(ins->op)) {
        if (_PyJitOp_IsFieldOp(ins->op)) {
            if (ins->field == _PyJIT_FIELD_Thread_current_frame) {
                return 1;
            }
            if (ins->field == _PyJIT_FIELD_Frame_slots) {
                /* obj.LoadField(frame, Frame.slots, -1) yields a pointer
                 * directly to Frame.slots[]; only a fresh child frame cannot alias. */
                if (ins->nargs >= 1) {
                    _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
                    if (base < ir->nins &&
                        _PyJit_Ops[ir->ins[base].op].new_frame != 0)
                    {
                        return 0;
                    }
                }
                return 1;
            }
            return 0;
        }
        /* Raw mem.Load* returning a pointer has unknown provenance. */
        return 1;
    }
    return 1;
}

int
_PyMethodEffects_PtrMayAliasCurFrameSlots(const _PyJitIR *ir, _PyJitRef r)
{
    return mj_ptr_may_alias_cur_frame_slots(ir, r, 0);
}

int
_PyMethodEffects_RawMemCanWriteFrameSlots(const _PyJitIR *ir, const _PyJitIns *ins)
{
    if (ir != NULL && ins->nargs >= 1) {
        _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
        if (base < ir->nins && ir->ins[base].op == _PyJIT_OP_trace_Frame) {
            int64_t width = _PyJit_Ops[ins->op].mem_width
                ? (int64_t)_PyJit_Ops[ins->op].mem_width : 8;
            return ins->imm < 0 ||
                   ins->imm + width > (int64_t)offsetof(_PyInterpreterFrame, slots);
        }
        return mj_ptr_may_alias_cur_frame_slots(ir, base, 0);
    }
    return 1;
}

int
_PyMethodEffects_OpMayObserveFrameSlots(const _PyJitIns *ins)
{
    if (_PyJitOp_IsTplSlot(ins->op)) {
        return 0;
    }
    if (_PyJitOp_IsFieldOp(ins->op)) {
        return ins->field == _PyJIT_FIELD_Frame_slots;
    }
    if (_PyJitOp_IsRawMem(ins->op)) {
        return !_PyJitOp_IsStore(ins->op);
    }
    return (_PyJit_OpEffectAspects[ins->op] & _PyJIT_EFF_READS_FRAME_SLOTS) != 0;
}

int
_PyMethodEffects_InsMayReadFrameSlots(const _PyJitIR *ir, const _PyJitIns *ins)
{
    uint16_t op = ins->op;
    if (_PyJitOp_IsTplSlot(op)) {
        return 0;
    }
    if (_PyJitOp_IsRawMem(op)) {
        if (_PyJitOp_IsStore(op)) {
            return 0;
        }
        /* Raw memory loads (mem.Load*) may read through direct or derived
         * Frame.slots pointers (LoadField Frame.slots + AddressAt); prove
         * non-aliasing via mj_ptr_may_alias_cur_frame_slots(). */
        if (ir != NULL && ins->nargs >= 1) {
            _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
            if (ins->nargs == 1 && base < ir->nins &&
                ir->ins[base].op == _PyJIT_OP_trace_Frame)
            {
                int64_t width = _PyJit_Ops[op].mem_width
                    ? (int64_t)_PyJit_Ops[op].mem_width : 8;
                return ins->imm < 0 ||
                       ins->imm + width > (int64_t)offsetof(_PyInterpreterFrame, slots);
            }
            return mj_ptr_may_alias_cur_frame_slots(ir, base, 0);
        }
        return 1;
    }
    if (_PyJitOp_IsFieldOp(op)) {
        if (ins->field != _PyJIT_FIELD_Frame_slots) {
            return 0;
        }
        if (ir != NULL && ins->nargs >= 1) {
            _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
            if (base < ir->nins && _PyJit_Ops[ir->ins[base].op].new_frame != 0) {
                return 0;
            }
        }
        return 1;
    }
    if ((_PyJit_OpEffectAspects[op] & _PyJIT_EFF_READS_FRAME_SLOTS) == 0) {
        return 0;
    }
    if (ir != NULL) {
        const _PyJitOpInfo *info = &_PyJit_Ops[op];
        if (info->reentry == _PyJIT_REENTRY_NONE &&
            (info->effects & ~_PyJIT_EFFECT_reads) == 0 &&
            !info->frame_args && !info->binds_args && !info->dead_frame)
        {
            const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
            for (int i = 0; i < ins->nargs; i++) {
                if (mj_ptr_may_alias_cur_frame_slots(ir, args[i], 0)) {
                    return 1;
                }
            }
            return 0;
        }
    }
    return 1;
}

int
_PyMethodEffects_InsMayWriteFrameSlots(const _PyJitIR *ir, const _PyJitIns *ins)
{
    uint16_t op = ins->op;
    if (_PyJitOp_IsRawMem(op)) {
        return _PyJitOp_IsStore(op)
            ? _PyMethodEffects_RawMemCanWriteFrameSlots(ir, ins)
            : 0;
    }
    if (_PyJitOp_IsTplSlot(op)) {
        return 0;
    }
    if (_PyJitOp_IsFieldOp(op)) {
        if (!_PyJitOp_IsStore(op) || ins->field != _PyJIT_FIELD_Frame_slots) {
            return 0;
        }
        if (ir != NULL && ins->nargs >= 1) {
            _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
            if (base < ir->nins && _PyJit_Ops[ir->ins[base].op].new_frame != 0) {
                return 0;
            }
        }
        return 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (info->pure || info->effects == 0) {
        return 0;
    }
    if (_PyJitOp_IsLinkWriter(op) &&
        info->reentry == _PyJIT_REENTRY_NONE &&
        (info->effects & ~_PyJIT_EFFECT_writes) == 0)
    {
        return 0;
    }
    if (op == _PyJIT_OP_own_Close) {
        return _PyJitClose_MayInvokeDealloc(ins);
    }
    if (info->reentry >= _PyJIT_REENTRY_DRAINS ||
        (info->effects & (_PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_polls |
                          _PyJIT_EFFECT_switches_frame |
                          _PyJIT_EFFECT_releases)) != 0 ||
        info->binds_args || info->dead_frame)
    {
        return 1;
    }
    return (info->effects & _PyJIT_EFFECT_writes) != 0 &&
           _PyJitOp_WritesField(op, _PyJIT_FIELD_Frame_slots);
}

int
_PyMethodEffects_InsMayObserveFrame(const _PyJitIR *ir, const _PyJitIns *ins)
{
    if (ins->snap != _PyJIT_NO_SNAP) {
        return 1;
    }
    return _PyMethodEffects_InsMayReadFrameSlots(ir, ins);
}

void
_PyMethodEffects_SummarizeIns(const _PyJitIR *ir, const _PyJitIns *ins,
                              MJEffects *out)
{
    out->reads = mj_slotset_empty();
    out->writes = mj_slotset_empty();
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    int may_read = _PyMethodEffects_InsMayReadFrameSlots(ir, ins);
    int may_write = _PyMethodEffects_InsMayWriteFrameSlots(ir, ins);
    out->may_exit = (uint8_t)(ins->snap != _PyJIT_NO_SNAP);
    out->observes_frame = (uint8_t)(out->may_exit || may_read);
    out->writes_frame = (uint8_t)(may_write != 0);
    out->may_dealloc = (uint8_t)(
        ins->op == _PyJIT_OP_own_Close
            ? _PyJitClose_MayInvokeDealloc(ins)
            : ((info->effects & _PyJIT_EFFECT_releases) != 0));
    out->drains_finalizers = (uint8_t)(
        ins->op == _PyJIT_OP_own_Close
            ? (((ins->imm & _PyJIT_CLOSE_NODRAIN) != 0) ? 0 : 1)
            : (info->reentry >= _PyJIT_REENTRY_DRAINS ||
               ins->op == _PyJIT_OP_frame_DrainFinalizers));
    out->may_run_python = (uint8_t)(
        (info->effects & (_PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_polls |
                          _PyJIT_EFFECT_switches_frame)) != 0 ||
        out->drains_finalizers || out->may_dealloc);

    int sl = -1;
    if (ir != NULL && mj_is_cur_frame_slot_store(ir, ins, &sl)) {
        mj_slotset_add(&out->writes, sl);
    }
    else if (ins->op == _PyJIT_OP_obj_AddressAt &&
             ins->field == _PyJIT_FIELD_Frame_slots)
    {
        mj_slotset_add_i64(&out->reads, ins->imm);
        mj_slotset_add_i64(&out->writes, ins->imm);
    }
    else {
        if (ir != NULL && mj_is_cur_frame_slot_load(ir, ins, &sl)) {
            mj_slotset_add(&out->reads, sl);
        }
        else if (out->observes_frame) {
            out->reads = mj_slotset_all();
        }
        if (may_write) {
            out->writes = mj_slotset_all();
        }
    }
}

int
_PyMethodJit_OpCanWriteFrameSlots(const _PyJitIns *ins)
{
    return _PyMethodEffects_InsMayWriteFrameSlots(NULL, ins);
}

int
_PyMethodJit_InsCanObserveFrameSlots(const _PyJitIR *ir, const _PyJitIns *ins)
{
    return _PyMethodEffects_InsMayReadFrameSlots(ir, ins);
}

/* Eliminate intra-block dead (immediately overwritten) and redundant
 * (same-value, e.g. duplicate zero) stores to Frame.slots[slot] via *skip_ptr. */
void
_PyMethodJit_MarkDeadFrameStores(_PyJitZone *zone, const _PyJitIR *ir,
                                 uint8_t **skip_ptr)
{
    uint32_t nins = ir->nins;
    if (nins < 2) {
        return;
    }
    /* 1. Backward dead-store elimination: skip a Frame.slots[s] store if a
     * later store overwrites slot s before any guard, read, or observable op. */
    uint64_t overwritten[2] = {0, 0};
    int nstores = 0;
    int nloads = 0;
    for (int32_t k = (int32_t)nins - 1; k >= 0; k--) {
        if (*skip_ptr != NULL && (*skip_ptr)[k]) {
            continue;
        }
        const _PyJitIns *ins = &ir->ins[k];
        int slot = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &slot)) {
            nstores++;
            if (ins->snap != _PyJIT_NO_SNAP) {
                overwritten[0] = 0;
                overwritten[1] = 0;
            }
            uint64_t bit = UINT64_C(1) << (slot & 63);
            if (overwritten[slot >> 6] & bit) {
                uint8_t *sk = mj_ensure_skip_buf(zone, skip_ptr, nins);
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
        if (overwritten[0] | overwritten[1]) {
            if (mj_ins_may_observe_frame(ir, ins)) {
                overwritten[0] = 0;
                overwritten[1] = 0;
            }
        }
    }

    /* Fast-skip Pass 2 when the block has zero Frame.slots stores (or a single
     * store with zero loads, which can never match a prior value). */
    if (nstores == 0 || (nstores == 1 && nloads == 0)) {
        return;
    }

    /* 2. Forward redundant-store elimination: skip a Frame.slots[s] store when
     * slot s already holds the exact same ref or 64-bit constant (even across
     * guards or loads). */
    uint64_t known[2] = {0, 0};
    _PyJitRef slot_val[MJ_DEAD_STORE_SLOTS];
    for (uint32_t k = 0; k < nins; k++) {
        if (*skip_ptr != NULL && (*skip_ptr)[k]) {
            continue;
        }
        const _PyJitIns *ins = &ir->ins[k];
        int slot = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &slot)) {
            _PyJitRef val = _PyJitIR_Operands(ir, ins)[1];
            uint64_t bit = UINT64_C(1) << (slot & 63);
            if (known[slot >> 6] & bit) {
                _PyJitRef prev = slot_val[slot];
                if (prev == val ||
                    (prev < nins && val < nins &&
                     _PyJitOp_IsConst(ir->ins[prev].op) &&
                     _PyJitOp_IsConst(ir->ins[val].op) &&
                     ir->ins[prev].imm == ir->ins[val].imm)) {
                    uint8_t *sk = mj_ensure_skip_buf(zone, skip_ptr, nins);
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
        if ((known[0] | known[1]) && _PyMethodEffects_InsMayWriteFrameSlots(ir, ins)) {
            known[0] = 0;
            known[1] = 0;
        }
    }
}


MJSlotObjFact *
_PyMethodOpt_DomFindObj(MJDomFacts *f, int slot, int create)
{
    for (uint8_t i = 0; i < f->nobj; i++) {
        if (f->obj[i].slot == (int16_t)slot) {
            return &f->obj[i];
        }
    }
    if (!create || f->nobj >= MJ_DOM_MAX_TRACKED) {
        return NULL;
    }
    MJSlotObjFact *o = &f->obj[f->nobj++];
    *o = (MJSlotObjFact){.slot = (int16_t)slot};
    return o;
}

const MJSlotObjFact *
_PyMethodOpt_DomFindObjConst(const MJDomFacts *f, int slot)
{
    for (uint8_t i = 0; i < f->nobj; i++) {
        if (f->obj[i].slot == (int16_t)slot) {
            return &f->obj[i];
        }
    }
    return NULL;
}

static void
mj_dom_clear_slot(MJDomFacts *f, int slot)
{
    if (slot < 0 || slot >= MJ_DOM_MAX_SLOTS) {
        return;
    }
    uint64_t mask = ~(1ULL << slot);
    f->slot_is_int &= mask;
    f->slot_is_float &= mask;
    f->slot_is_obj &= mask;
    f->slot_is_tagged_index &= mask;
    f->slot_is_uncounted &= mask;
    f->slot_epoch_tentative &= mask;
    for (uint8_t i = 0; i < f->nobj; i++) {
        if (f->obj[i].slot == (int16_t)slot) {
            f->obj[i] = f->obj[--f->nobj];
            break;
        }
    }
}

static void
mj_dom_clear_slots_mask(MJDomFacts *f, uint64_t written)
{
    uint64_t keep = ~written;
    f->slot_is_int &= keep;
    f->slot_is_float &= keep;
    f->slot_is_obj &= keep;
    f->slot_is_tagged_index &= keep;
    f->slot_is_uncounted &= keep;
    f->slot_epoch_tentative &= keep;
    uint8_t out = 0;
    for (uint8_t i = 0; i < f->nobj; i++) {
        if (f->obj[i].slot >= 0 && f->obj[i].slot < MJ_DOM_MAX_SLOTS &&
            (keep & (1ULL << f->obj[i].slot))) {
            f->obj[out++] = f->obj[i];
        }
    }
    f->nobj = out;
}

/* Across a Python/draining call that cannot directly overwrite Frame.slots,
 * preserve slot_is_obj / exact_tp / type_ver on read-only parameter slots
 * (clearing shape and all non-object/uncounted facts) and mark them
 * epoch_tentative so a single post-call (DISTURBED == 0 && type_epoch == saved)
 * check can re-establish them on demand. */
static void
mj_dom_mark_call_tentative(MJDomFacts *f, uint64_t ro_slots,
                           uint64_t cmask, uint8_t heff)
{
    uint64_t preserve = ro_slots & cmask;
    uint64_t kill = cmask & ~preserve;
    f->slot_is_int &= ~cmask;
    f->slot_is_float &= ~cmask;
    f->slot_is_tagged_index &= ~cmask;
    f->slot_is_uncounted &= ~cmask;
    f->slot_is_obj &= ~kill;
    f->slot_epoch_tentative &= ~kill;
    if (heff & (MJ_HEAP_CONTAINERS | MJ_HEAP_PYTHON)) {
        f->globals_valid_ok = 0;
        f->builtins_valid_ok = 0;
    }
    int kill_py = (heff & MJ_HEAP_PYTHON) != 0;
    int kill_sh = (heff & (MJ_HEAP_SHAPES | MJ_HEAP_PYTHON)) != 0;
    uint64_t preserved_obj = f->slot_is_obj & preserve;
    uint8_t out = 0;
    for (uint8_t i = 0; i < f->nobj; i++) {
        MJSlotObjFact o = f->obj[i];
        if (o.slot < 0 || o.slot >= MJ_DOM_MAX_SLOTS) {
            continue;
        }
        uint64_t bit = 1ULL << o.slot;
        if (kill & bit) {
            continue;
        }
        if (preserve & bit) {
            if (!(f->slot_is_obj & bit)) {
                continue;
            }
            o.shape = 0;
            if (o.exact_tp != NULL || o.type_ver != 0) {
                f->obj[out++] = o;
                preserved_obj |= bit;
            }
            continue;
        }
        if (kill_sh) {
            o.shape = 0;
        }
        if (kill_py) {
            o.type_ver = 0;
            if (o.exact_tp != NULL && !_PyMethodOpt_TypeIsImmutableClass(o.exact_tp)) {
                o.exact_tp = NULL;
            }
        }
        if (o.exact_tp != NULL || o.type_ver != 0 || o.shape != 0) {
            f->obj[out++] = o;
        }
    }
    f->nobj = out;
    f->slot_epoch_tentative |= preserved_obj;
}

static void
mj_dom_make_fc_tentative(MJDomFacts *f, uint64_t ro_slots)
{
    MJDomFacts out = {0};
    out.slot_is_obj = f->slot_is_obj & ro_slots;
    uint64_t has = out.slot_is_obj;
    for (uint8_t i = 0; i < f->nobj; i++) {
        int sl = f->obj[i].slot;
        if (sl < 0 || sl >= MJ_DOM_MAX_SLOTS ||
            !(ro_slots & (1ULL << sl)) ||
            !(out.slot_is_obj & (1ULL << sl))) {
            continue;
        }
        MJSlotObjFact o = f->obj[i];
        o.shape = 0;
        if (o.exact_tp != NULL &&
            (((const PyTypeObject *)o.exact_tp)->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
            o.exact_tp = NULL;
        }
        if (o.exact_tp != NULL &&
            (o.exact_tp == (const void *)&PyLong_Type ||
             o.exact_tp == (const void *)&PyFloat_Type) &&
            (o.slot < 0 || o.slot >= MJ_DOM_MAX_SLOTS ||
             !(f->slot_is_obj & (1ULL << o.slot))))
        {
            o.exact_tp = NULL;
        }
        if (o.exact_tp != NULL || o.type_ver != 0) {
            out.obj[out.nobj++] = o;
            has |= (1ULL << sl);
        }
    }
    out.slot_epoch_tentative = has;
    *f = out;
}

static void
mj_dom_clear_heap(MJDomFacts *f, uint8_t eff)
{
    if (eff == MJ_HEAP_NONE) {
        return;
    }
    if (eff & (MJ_HEAP_CONTAINERS | MJ_HEAP_PYTHON)) {
        f->globals_valid_ok = 0;
        f->builtins_valid_ok = 0;
    }
    if ((eff & (MJ_HEAP_SHAPES | MJ_HEAP_PYTHON)) == 0) {
        return;
    }
    int kill_py = (eff & MJ_HEAP_PYTHON) != 0;
    uint8_t out = 0;
    for (uint8_t i = 0; i < f->nobj; i++) {
        MJSlotObjFact o = f->obj[i];
        o.shape = 0;
        if (kill_py) {
            o.type_ver = 0;
            if (o.exact_tp != NULL && !_PyMethodOpt_TypeIsImmutableClass(o.exact_tp)) {
                o.exact_tp = NULL;
            }
        }
        if (o.exact_tp != NULL || o.type_ver != 0 || o.shape != 0) {
            f->obj[out++] = o;
        }
    }
    f->nobj = out;
}

static void
mj_dom_facts_meet(MJDomFacts *dst, const MJDomFacts *src)
{
    dst->slot_is_int &= src->slot_is_int;
    dst->slot_is_float &= src->slot_is_float;
    dst->slot_is_obj &= src->slot_is_obj;
    dst->slot_is_tagged_index &= src->slot_is_tagged_index;
    dst->slot_is_uncounted &= src->slot_is_uncounted;
    dst->tpl_is_int &= src->tpl_is_int;
    dst->tpl_is_float &= src->tpl_is_float;
    dst->tpl_is_uncounted &= src->tpl_is_uncounted;
    dst->globals_checked &= src->globals_checked;
    dst->builtins_checked &= src->builtins_checked;
    dst->globals_valid_ok &= src->globals_valid_ok;
    dst->builtins_valid_ok &= src->builtins_valid_ok;
    uint8_t out = 0;
    for (uint8_t i = 0; i < dst->nobj; i++) {
        const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(src, dst->obj[i].slot);
        if (so == NULL) {
            continue;
        }
        MJSlotObjFact m = dst->obj[i];
        if (m.exact_tp != so->exact_tp) {
            m.exact_tp = NULL;
        }
        if (m.type_ver != so->type_ver) {
            m.type_ver = 0;
        }
        if (m.shape != so->shape) {
            m.shape = 0;
        }
        if (m.exact_tp != NULL || m.type_ver != 0 || m.shape != 0) {
            dst->obj[out++] = m;
        }
    }
    dst->nobj = out;
    uint64_t live_obj = dst->slot_is_obj;
    for (uint8_t i = 0; i < dst->nobj; i++) {
        if (dst->obj[i].slot >= 0 && dst->obj[i].slot < MJ_DOM_MAX_SLOTS) {
            live_obj |= (1ULL << dst->obj[i].slot);
        }
    }
    dst->slot_epoch_tentative =
        (dst->slot_epoch_tentative | src->slot_epoch_tentative) & live_obj;
}

static int
mj_dom_facts_equal(const MJDomFacts *a, const MJDomFacts *b)
{
    if (a->slot_is_int != b->slot_is_int ||
        a->slot_is_float != b->slot_is_float ||
        a->slot_is_obj != b->slot_is_obj ||
        a->slot_is_tagged_index != b->slot_is_tagged_index ||
        a->slot_is_uncounted != b->slot_is_uncounted ||
        a->slot_epoch_tentative != b->slot_epoch_tentative ||
        a->tpl_is_int != b->tpl_is_int ||
        a->tpl_is_float != b->tpl_is_float ||
        a->tpl_is_uncounted != b->tpl_is_uncounted ||
        a->globals_checked != b->globals_checked ||
        a->builtins_checked != b->builtins_checked ||
        a->globals_valid_ok != b->globals_valid_ok ||
        a->builtins_valid_ok != b->builtins_valid_ok ||
        a->nobj != b->nobj) {
        return 0;
    }
    for (uint8_t i = 0; i < a->nobj; i++) {
        const MJSlotObjFact *ao = &a->obj[i];
        const MJSlotObjFact *bo = (b->obj[i].slot == ao->slot)
            ? &b->obj[i] : _PyMethodOpt_DomFindObjConst(b, ao->slot);
        if (bo == NULL ||
            bo->exact_tp != ao->exact_tp ||
            bo->type_ver != ao->type_ver ||
            bo->shape != ao->shape) {
            return 0;
        }
    }
    return 1;
}

static _PyJitFactSet
mj_dom_word_const_facts(int64_t bits, const void **out_tp)
{
    PyValue w = {(uintptr_t)bits};
    *out_tp = NULL;
    if (PyValue_IsNull(w)) {
        return _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL);
    }
    if (PyValue_IsInlineInt(w)) {
        *out_tp = &PyLong_Type;
        return _PyJit_Facts[_PyJIT_FACT_INLINE_INT].implies;
    }
    if (PyValue_IsInlineFloat(w)) {
        *out_tp = &PyFloat_Type;
        return _PyJit_Facts[_PyJIT_FACT_INLINE_FLOAT].implies;
    }
    if (PyValue_IsTaggedIndex(w)) {
        return _PyJit_Facts[_PyJIT_FACT_TAGGED_INDEX].implies;
    }
    if (PyValue_IsPointerSpace(w) && !PyValue_IsMalformed(w)) {
        PyObject *o = PyValue_AsKnownObjectBorrow(w);
        PyTypeObject *tp = Py_TYPE(o);
        _PyJitFactSet fs = _PyJit_Facts[_PyJIT_FACT_OBJECT].implies;
        if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
            *out_tp = tp;
            fs |= _PyJIT_FACT_BIT(_PyJIT_FACT_EXACT);
        }
        if (_Py_IsImmortal(o)) {
            fs |= _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL);
        }
        return fs;
    }
    return 0;
}

static _PyJitFactSet
mj_dom_fact_implies(uint8_t fact, const void *type, const void **out_tp)
{
    _PyJitFactSet fs = _PyJit_Facts[fact].implies;
    if (fact != _PyJIT_FACT_EXACT) {
        type = _PyJit_Facts[fact].type;
    }
    if (type != NULL) {
        for (int i = 0; i < _PyJIT_EXACT_TYPES; i++) {
            if (_PyJit_ExactTypes[i].type == type) {
                fs |= _PyJit_ExactTypes[i].implies;
                break;
            }
        }
        fs |= _PyJIT_FACT_BIT(_PyJIT_FACT_EXACT) |
              _PyJIT_FACT_BIT(_PyJIT_FACT_PRESENT);
        if (!(((const PyTypeObject *)type)->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
            *out_tp = type;
        }
    }
    return fs;
}

static void
mj_dom_sync_slot_from_ref(MJDomFacts *cur, int slot, _PyJitFactSet fs,
                          uint8_t uncounted, const void *exact_tp)
{
    if (slot < 0 || slot >= MJ_DOM_MAX_SLOTS) {
        return;
    }
    uint64_t bit = 1ULL << slot;
    if (fs & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT)) {
        cur->slot_is_int |= bit;
        cur->slot_is_uncounted |= bit;
    }
    if (fs & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT)) {
        cur->slot_is_float |= bit;
        cur->slot_is_uncounted |= bit;
    }
    if (fs & _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT)) {
        cur->slot_is_obj |= bit;
    }
    if (fs & _PyJIT_FACT_BIT(_PyJIT_FACT_TAGGED_INDEX)) {
        cur->slot_is_tagged_index |= bit;
        cur->slot_is_uncounted |= bit;
    }
    if (uncounted || (fs & _PyJIT_FACTS_UNCOUNTED)) {
        cur->slot_is_uncounted |= bit;
    }
    /* Only record exact_tp in MJSlotObjFact for heap PyObject* slots
     * (slot_is_obj).  Inline ints and inline floats are NOT PyValue_IsObject
     * and already restore &PyLong_Type / &PyFloat_Type via slot_is_int /
     * slot_is_float; storing them in cur->obj[] would cause tentative call
     * preservation to emit an always-failing IsObject guard in ext_H. */
    if (exact_tp != NULL && (cur->slot_is_obj & bit) != 0) {
        MJSlotObjFact *so = _PyMethodOpt_DomFindObj(cur, slot, 1);
        if (so != NULL) {
            so->exact_tp = exact_tp;
        }
    }
}

typedef struct {
    int16_t slot;          /* -1 for Frame/Thread-rooted, else Frame.slots[slot] */
    uint16_t base_field;   /* _PyJIT_FIELD_COUNT for 1-hop, else immutable 1st hop */
    uint16_t field;        /* immutable (init) 2nd-hop or 1-hop field */
    uint16_t cmp_op;       /* _PyJIT_OP_arith_{Eq,Ne,LtU} */
    uint64_t mask;         /* 0 = unmasked, nonzero = (val & mask) */
    uint64_t uval;         /* RHS constant */
} MJDomInitFact;

typedef struct {
    MJDomInitFact items[MJ_DOM_MAX_TRACKED];
    uint8_t n;
    uint16_t from_in_mask; /* bit i set iff items[i] was inherited from block entry */
} MJDomInitSet;

static inline int
mj_dom_field_is_init(uint16_t field)
{
    return _PyJitField_IsImmutable(field) ||
           field == _PyJIT_FIELD_Frame_funcobj ||
           field == _PyJIT_FIELD_Frame_previous;
}

static int
mj_dom_init_find(const MJDomInitSet *s, int16_t slot, uint16_t base_field,
                 uint16_t field, uint16_t cmp_op, uint64_t mask, uint64_t uval)
{
    if (s == NULL) {
        return -1;
    }
    for (uint8_t i = 0; i < s->n; i++) {
        const MJDomInitFact *f = &s->items[i];
        if (f->slot == slot && f->base_field == base_field &&
            f->field == field && f->cmp_op == cmp_op &&
            f->mask == mask && f->uval == uval) {
            return (int)i;
        }
    }
    return -1;
}

static void
mj_dom_init_add(MJDomInitSet *s, int16_t slot, uint16_t base_field,
                uint16_t field, uint16_t cmp_op, uint64_t mask, uint64_t uval)
{
    if (s == NULL) {
        return;
    }
    int idx = mj_dom_init_find(s, slot, base_field, field, cmp_op, mask, uval);
    if (idx >= 0) {
        s->from_in_mask &= (uint16_t)~(1u << idx);
        return;
    }
    if (s->n < MJ_DOM_MAX_TRACKED) {
        uint8_t i = s->n++;
        s->items[i] = (MJDomInitFact){
            .slot = slot,
            .base_field = base_field,
            .field = field,
            .cmp_op = cmp_op,
            .mask = mask,
            .uval = uval,
        };
        s->from_in_mask &= (uint16_t)~(1u << i);
    }
}

static void
mj_dom_init_clear_slot(MJDomInitSet *s, int slot)
{
    if (s == NULL || s->n == 0 || slot < 0 || slot >= MJ_DOM_MAX_SLOTS) {
        return;
    }
    uint8_t out = 0;
    uint16_t mask = 0;
    for (uint8_t i = 0; i < s->n; i++) {
        if (s->items[i].slot != (int16_t)slot) {
            if (s->from_in_mask & (1u << i)) {
                mask |= (uint16_t)(1u << out);
            }
            s->items[out++] = s->items[i];
        }
    }
    s->n = out;
    s->from_in_mask = mask;
}

static void
mj_dom_init_clear_slots_mask(MJDomInitSet *s, uint64_t written)
{
    if (s == NULL || s->n == 0 || written == 0) {
        return;
    }
    uint8_t out = 0;
    uint16_t mask = 0;
    for (uint8_t i = 0; i < s->n; i++) {
        int16_t sl = s->items[i].slot;
        if (sl < 0 || sl >= MJ_DOM_MAX_SLOTS || !(written & (1ULL << sl))) {
            if (s->from_in_mask & (1u << i)) {
                mask |= (uint16_t)(1u << out);
            }
            s->items[out++] = s->items[i];
        }
    }
    s->n = out;
    s->from_in_mask = mask;
}

static void
mj_dom_init_meet(MJDomInitSet *dst, const MJDomInitSet *src)
{
    uint8_t out = 0;
    for (uint8_t i = 0; i < dst->n; i++) {
        const MJDomInitFact *f = &dst->items[i];
        if (mj_dom_init_find(src, f->slot, f->base_field, f->field,
                             f->cmp_op, f->mask, f->uval) >= 0) {
            dst->items[out++] = *f;
        }
    }
    dst->n = out;
    dst->from_in_mask = 0;
}

static int
mj_dom_init_equal(const MJDomInitSet *a, const MJDomInitSet *b)
{
    if (a->n != b->n) {
        return 0;
    }
    for (uint8_t i = 0; i < a->n; i++) {
        const MJDomInitFact *f = &a->items[i];
        if (mj_dom_init_find(b, f->slot, f->base_field, f->field,
                             f->cmp_op, f->mask, f->uval) < 0) {
            return 0;
        }
    }
    return 1;
}

typedef struct {
    uint32_t k;
    int32_t guard_target;
} MJEpochCheck;

typedef struct {
    const MJMethod *m;
    MJBlock *b;
    const MJDomFacts *in_f;
    MJDomFacts cur;
    MJDomInitSet cur_init;
    uint8_t use_init;
    uint8_t frame_departed;
    _PyJitFactSet *rf;
    const void **rtp;
    uint8_t *runc;
    uint8_t *rfrom_in;
    uint8_t *rdup_live;
    uint8_t *rattr_borrowed;
    int16_t *rslot;
    uint16_t *rgen;
    int16_t *rtpl;
    uint16_t *rtgen;
    uint16_t slot_gen[MJ_DOM_MAX_SLOTS];
    uint16_t tpl_gen[64];
    _PyJitRef slot_src[MJ_DOM_MAX_SLOTS];
    _PyJitRef tpl_src[64];
    uint64_t in_slot_active;
    uint64_t ro_slots;
    int16_t *epoch_slot_io;
    MJEpochCheck epoch_checks[MJ_DOM_MAX_EPOCH_CHECKS];
    uint8_t nepoch_checks;
    uint8_t in_gchk;
    uint8_t in_bchk;
    uint8_t in_gval;
    uint8_t in_bval;
    uint8_t has_mutable_rtp;
    uint8_t has_dup_live;
    uint8_t has_attr_borrowed;
    uint64_t always_unc;
    uint64_t always_int;
    uint64_t always_flt;
    uint64_t in_tpl_active;
} MJDomBlockState;

/* Edge-refined facts leaving a conditional MJ_TERM_BRANCH block along its
 * true (succ[0]) and false (succ[1]) edges. */
typedef struct {
    MJDomFacts f_true;
    MJDomFacts f_false;
    MJDomInitSet init_true;
    MJDomInitSet init_false;
    uint8_t has_true;
    uint8_t has_false;
} MJDomBranchOut;

static inline void
mj_dom_bump_slot_gens(MJDomBlockState *st, uint64_t mask)
{
    while (mask != 0) {
        int s = __builtin_ctzll(mask);
        st->slot_gen[s]++;
        st->slot_src[s] = _PyJIT_NO_REF;
        mask &= mask - 1ULL;
    }
}

static inline void
mj_dom_init_home_srcs(MJDomBlockState *st)
{
    memset(st->slot_gen, 0, sizeof(st->slot_gen));
    memset(st->tpl_gen, 0, sizeof(st->tpl_gen));
    for (int i = 0; i < MJ_DOM_MAX_SLOTS; i++) {
        st->slot_src[i] = _PyJIT_NO_REF;
    }
    for (int i = 0; i < 64; i++) {
        st->tpl_src[i] = _PyJIT_NO_REF;
    }
}

static inline void
mj_dom_clear_dup_live(MJDomBlockState *st, uint32_t limit)
{
    if (st->has_dup_live) {
        memset(st->rdup_live, 0, (size_t)limit);
        st->has_dup_live = 0;
    }
}

static inline void
mj_dom_clear_attr_borrowed(MJDomBlockState *st, uint32_t limit)
{
    if (st->has_attr_borrowed) {
        memset(st->rattr_borrowed, 0, (size_t)limit);
        st->has_attr_borrowed = 0;
    }
}

static inline void
mj_dom_set_rtp(MJDomBlockState *st, _PyJitRef r, const void *tp)
{
    st->rtp[r] = tp;
    if (tp != NULL && !_PyMethodOpt_TypeIsImmutableClass(tp)) {
        st->has_mutable_rtp = 1;
    }
}

static void
mj_dom_clear_mutable_rtp(MJDomBlockState *st, uint32_t limit)
{
    if (!st->has_mutable_rtp) {
        return;
    }
    for (uint32_t j = 0; j < limit; j++) {
        if (st->rtp[j] != NULL && !_PyMethodOpt_TypeIsImmutableClass(st->rtp[j])) {
            st->rtp[j] = NULL;
            st->rf[j] &= ~_PyJIT_FACT_BIT(_PyJIT_FACT_EXACT);
        }
    }
    st->has_mutable_rtp = 0;
}

static int
mj_dom_ref_is_live_slot(const MJDomBlockState *st, _PyJitRef r)
{
    if (r >= st->b->ir->nins) {
        return -1;
    }
    int sl = st->rslot[r];
    if (sl >= 0 && sl < MJ_DOM_MAX_SLOTS && st->rgen[r] == st->slot_gen[sl]) {
        return sl;
    }
    return -1;
}

static int
mj_dom_ref_is_live_tpl(const MJDomBlockState *st, _PyJitRef r)
{
    if (r >= st->b->ir->nins || st->rtpl == NULL) {
        return -1;
    }
    int tl = st->rtpl[r];
    if (tl >= 0 && tl < 64 && st->rtgen[r] == st->tpl_gen[tl]) {
        return tl;
    }
    return -1;
}

/* Mortal leaf types for which own.Close sets _PyJIT_CLOSE_SAFE_DEALLOC.
 * Branch-edge exact-type refinement skips these so downstream own.Close
 * ops never acquire SAFE_DEALLOC without a trace.Guard proof recognized by
 * verify.c's V63 check. */
static inline int
mj_dom_is_mortal_leaf_tp(const void *tp)
{
    return tp == (const void *)&PyUnicode_Type ||
           tp == (const void *)&PyBytes_Type ||
           tp == (const void *)&PyLong_Type ||
           tp == (const void *)&PyFloat_Type ||
           tp == (const void *)&PyRange_Type ||
           tp == (const void *)&PyRangeIter_Type;
}

static void
mj_dom_sync_tpl_from_ref(MJDomBlockState *st, int tl, _PyJitFactSet fs,
                         uint8_t uncounted)
{
    if (tl < 0 || tl >= 64) {
        return;
    }
    uint64_t tbit = 1ULL << tl;
    if (fs & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT)) {
        st->cur.tpl_is_int |= tbit;
        st->cur.tpl_is_uncounted |= tbit;
    }
    if (fs & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT)) {
        st->cur.tpl_is_float |= tbit;
        st->cur.tpl_is_uncounted |= tbit;
    }
    if (uncounted || (fs & _PyJIT_FACTS_UNCOUNTED)) {
        st->cur.tpl_is_uncounted |= tbit;
    }
    st->in_tpl_active &= ~tbit;
}

static void
mj_dom_sync_ref_to_homes(MJDomBlockState *st, _PyJitRef a,
                         _PyJitFactSet fs, uint8_t uncounted,
                         const void *exact_tp)
{
    int sl = mj_dom_ref_is_live_slot(st, a);
    if (sl >= 0) {
        uint64_t bit = 1ULL << sl;
        mj_dom_sync_slot_from_ref(&st->cur, sl, fs, uncounted, exact_tp);
        st->cur.slot_epoch_tentative &= ~bit;
        st->in_slot_active &= ~bit;
    }
    int tl = mj_dom_ref_is_live_tpl(st, a);
    if (tl >= 0) {
        mj_dom_sync_tpl_from_ref(st, tl, fs, uncounted);
    }
    for (int s = 0; s < MJ_DOM_MAX_SLOTS; s++) {
        if (st->slot_src[s] == a && s != sl) {
            uint64_t bit = 1ULL << s;
            mj_dom_sync_slot_from_ref(&st->cur, s, fs, uncounted, exact_tp);
            st->cur.slot_epoch_tentative &= ~bit;
            st->in_slot_active &= ~bit;
        }
    }
    for (int t = 0; t < 64; t++) {
        if (st->tpl_src[t] == a && t != tl) {
            mj_dom_sync_tpl_from_ref(st, t, fs, uncounted);
        }
    }
}

_PyJitRef
_PyMethodOpt_DomUnwrapAsObj(const _PyJitIR *ir, _PyJitRef r)
{
    if (r < ir->nins && ir->ins[r].op == _PyJIT_OP_val_AsObject &&
        ir->ins[r].nargs == 1) {
        return _PyJitIR_Operands(ir, &ir->ins[r])[0];
    }
    return r;
}

static int
mj_dom_fact_query(const void *ctx, uint8_t fact, const void *type,
                  _PyJitRef ref, int *out_from_in)
{
    const MJDomBlockState *st = (const MJDomBlockState *)ctx;
    if (ref >= st->b->ir->nins) {
        return -1;
    }
    if (fact == _PyJIT_FACT_EXACT) {
        if (type != NULL && st->rtp[ref] != NULL) {
            if (out_from_in != NULL) {
                *out_from_in = st->rfrom_in[ref];
            }
            return st->rtp[ref] == type ? 1 : 0;
        }
        return -1;
    }
    uint32_t rf = st->rf[ref];
    if (rf & _PyJIT_FACT_BIT(fact)) {
        if (out_from_in != NULL) {
            *out_from_in = st->rfrom_in[ref];
        }
        return 1;
    }
    const uint32_t classes =
        _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT) |
        _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT) |
        _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT) |
        _PyJIT_FACT_BIT(_PyJIT_FACT_TAGGED_INDEX);
    if ((fact == _PyJIT_FACT_INLINE_INT ||
         fact == _PyJIT_FACT_INLINE_FLOAT ||
         fact == _PyJIT_FACT_OBJECT ||
         fact == _PyJIT_FACT_TAGGED_INDEX) &&
        (rf & (classes & ~_PyJIT_FACT_BIT(fact))) != 0) {
        if (out_from_in != NULL) {
            *out_from_in = st->rfrom_in[ref];
        }
        return 0;
    }
    if (fact == _PyJIT_FACT_INLINE_NUMBER &&
        (rf & (_PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT) |
               _PyJIT_FACT_BIT(_PyJIT_FACT_TAGGED_INDEX))) != 0) {
        if (out_from_in != NULL) {
            *out_from_in = st->rfrom_in[ref];
        }
        return 0;
    }
    return -1;
}

static int
mj_dom_cond_proven_true(const MJDomBlockState *st, _PyJitRef cond, int *out_from_in)
{
    const _PyJitIR *ir = st->b->ir;
    if (cond >= ir->nins) {
        return 0;
    }
    const _PyJitIns *ci = &ir->ins[cond];
    if (ci->op == _PyJIT_OP_trace_Const && ci->imm != 0) {
        if (out_from_in != NULL) {
            *out_from_in = st->rfrom_in[cond];
        }
        return 1;
    }
    const _PyJitRef *ca = _PyJitIR_Operands(ir, ci);
    return _PyJitFold_TestByFacts(&_PyJit_Ops[ci->op], ca, ci->nargs,
                                  mj_dom_fact_query, st, out_from_in, NULL) == 1;
}

int
_PyMethodOpt_DomExtractCmpConst(const _PyJitIR *ir, const _PyJitIns *ci,
                         _PyJitRef *out_lhs, int64_t *out_imm)
{
    if (ci->nargs != 2) {
        return 0;
    }
    const _PyJitRef *ca = _PyJitIR_Operands(ir, ci);
    if (ca[0] >= ir->nins || ca[1] >= ir->nins) {
        return 0;
    }
    if (ir->ins[ca[1]].op == _PyJIT_OP_trace_Const) {
        *out_lhs = ca[0];
        *out_imm = ir->ins[ca[1]].imm;
        return 1;
    }
    if (ir->ins[ca[0]].op == _PyJIT_OP_trace_Const) {
        *out_lhs = ca[1];
        *out_imm = ir->ins[ca[0]].imm;
        return 1;
    }
    return 0;
}

static int
mj_dom_cond_proven_false(const MJDomBlockState *st, _PyJitRef cond, int *out_from_in)
{
    const _PyJitIR *ir = st->b->ir;
    if (cond >= ir->nins) {
        return 0;
    }
    const _PyJitIns *ci = &ir->ins[cond];
    if (ci->op == _PyJIT_OP_trace_Const && ci->imm == 0) {
        if (out_from_in != NULL) {
            *out_from_in = st->rfrom_in[cond];
        }
        return 1;
    }
    const _PyJitRef *ca = _PyJitIR_Operands(ir, ci);
    if (ci->op == _PyJIT_OP_arith_Eq && ci->nargs == 2) {
        MJGuardFact gf;
        if (_PyMethodOpt_ParseGuardFact(st->m, ir, cond, &gf) &&
            gf.kind == MJ_GFACT_EXACT_TYPE &&
            gf.val_ref < ir->nins && st->rtp[gf.val_ref] != NULL &&
            (uint64_t)(uintptr_t)st->rtp[gf.val_ref] != gf.uval)
        {
            *out_from_in = st->rfrom_in[gf.val_ref];
            return 1;
        }
        return 0;
    }
    return _PyJitFold_TestByFacts(&_PyJit_Ops[ci->op], ca, ci->nargs,
                                  mj_dom_fact_query, st, out_from_in, NULL) == 0;
}

static int
mj_dom_arith_guard_check(MJDomBlockState *st, _PyJitRef cond, int record,
                         int is_branch_edge, int *out_from_in)
{
    const _PyJitIR *ir = st->b->ir;
    MJGuardFact gf;
    if (!_PyMethodOpt_ParseGuardFact(st->m, ir, cond, &gf)) {
        return 0;
    }
    switch (gf.kind) {
        case MJ_GFACT_GLOBALS_VALID:
            if (!record) {
                if (st->cur.globals_valid_ok) {
                    *out_from_in = st->in_gval;
                    return 1;
                }
                return 0;
            }
            st->cur.globals_valid_ok = 1;
            st->in_gval = 0;
            return 0;
        case MJ_GFACT_BUILTINS_VALID:
            if (!record) {
                if (st->cur.builtins_valid_ok) {
                    *out_from_in = st->in_bval;
                    return 1;
                }
                return 0;
            }
            st->cur.builtins_valid_ok = 1;
            st->in_bval = 0;
            return 0;
        case MJ_GFACT_GLOBALS_DICT:
            if (!record) {
                if (st->cur.globals_checked) {
                    *out_from_in = st->in_gchk;
                    return 1;
                }
                return 0;
            }
            st->cur.globals_checked = 1;
            st->in_gchk = 0;
            return 0;
        case MJ_GFACT_BUILTINS_DICT:
            if (!record) {
                if (st->cur.builtins_checked) {
                    *out_from_in = st->in_bchk;
                    return 1;
                }
                return 0;
            }
            st->cur.builtins_checked = 1;
            st->in_bchk = 0;
            return 0;
        case MJ_GFACT_TYPE_VERSION: {
            int sl = mj_dom_ref_is_live_slot(st, gf.val_ref);
            if (sl >= 0) {
                uint64_t bit = 1ULL << sl;
                if (!record) {
                    if (st->cur.slot_epoch_tentative & bit) {
                        return 0;
                    }
                    const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(&st->cur, sl);
                    if (so != NULL && so->type_ver == (uint32_t)gf.uval) {
                        *out_from_in = (st->in_slot_active & bit) != 0;
                        return 1;
                    }
                    return 0;
                }
                MJSlotObjFact *so = _PyMethodOpt_DomFindObj(&st->cur, sl, 1);
                if (so != NULL) {
                    if (st->cur.slot_epoch_tentative & bit) {
                        so->exact_tp = NULL;
                        so->shape = 0;
                        st->cur.slot_epoch_tentative &= ~bit;
                    }
                    so->type_ver = (uint32_t)gf.uval;
                }
                st->in_slot_active &= ~bit;
            }
            return 0;
        }
        case MJ_GFACT_EXACT_TYPE: {
            const PyTypeObject *tp = (const PyTypeObject *)(uintptr_t)gf.uval;
            _PyJitRef v = gf.val_ref;
            if (!record) {
                if (st->rtp[v] == tp) {
                    *out_from_in = st->rfrom_in[v];
                    return 1;
                }
                return 0;
            }
            if (is_branch_edge && mj_dom_is_mortal_leaf_tp(tp)) {
                st->rf[v] |= _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT);
                mj_dom_sync_ref_to_homes(st, v, st->rf[v], st->runc[v], NULL);
                return 0;
            }
            mj_dom_set_rtp(st, v, tp);
            const void *ign = NULL;
            st->rf[v] |= _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT) |
                         mj_dom_fact_implies(_PyJIT_FACT_EXACT, tp, &ign);
            int sl = mj_dom_ref_is_live_slot(st, v);
            if (sl >= 0) {
                uint64_t bit = 1ULL << sl;
                if (st->cur.slot_epoch_tentative & bit) {
                    MJSlotObjFact *so = _PyMethodOpt_DomFindObj(&st->cur, sl, 0);
                    if (so != NULL) {
                        so->type_ver = 0;
                        so->shape = 0;
                    }
                    st->cur.slot_epoch_tentative &= ~bit;
                }
                mj_dom_sync_slot_from_ref(&st->cur, sl, st->rf[v], st->runc[v], tp);
                st->in_slot_active &= ~bit;
            }
            mj_dom_sync_ref_to_homes(st, v, st->rf[v], st->runc[v], tp);
            return 0;
        }
        case MJ_GFACT_SHAPE: {
            int sl = mj_dom_ref_is_live_slot(st, gf.val_ref);
            if (sl >= 0) {
                uint64_t bit = 1ULL << sl;
                if (!record) {
                    if (st->cur.slot_epoch_tentative & bit) {
                        return 0;
                    }
                    const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(&st->cur, sl);
                    if (so != NULL && so->shape == gf.uval) {
                        *out_from_in = (st->in_slot_active & bit) != 0;
                        return 1;
                    }
                    return 0;
                }
                MJSlotObjFact *so = _PyMethodOpt_DomFindObj(&st->cur, sl, 1);
                if (so != NULL) {
                    so->shape = gf.uval;
                }
                st->in_slot_active &= ~bit;
            }
            return 0;
        }
        case MJ_GFACT_FIELD_CONST: {
            if (!st->use_init || !mj_dom_field_is_init(gf.field) ||
                (gf.base_field != _PyJIT_FIELD_COUNT &&
                 !mj_dom_field_is_init(gf.base_field)))
            {
                return 0;
            }
            int16_t sl = -2;
            if (gf.val_ref < ir->nins &&
                (ir->ins[gf.val_ref].op == _PyJIT_OP_trace_Frame ||
                 ir->ins[gf.val_ref].op == _PyJIT_OP_trace_Thread))
            {
                sl = -1;
            }
            else {
                int lsl = mj_dom_ref_is_live_slot(st, gf.val_ref);
                if (lsl >= 0) {
                    sl = (int16_t)lsl;
                }
            }
            if (sl < -1) {
                return 0;
            }
            if (!record) {
                if (sl >= 0 && (st->cur.slot_epoch_tentative & (1ULL << sl))) {
                    return 0;
                }
                int idx = mj_dom_init_find(&st->cur_init, sl, gf.base_field,
                                           gf.field, gf.cmp_op, gf.mask, gf.uval);
                if (idx >= 0) {
                    *out_from_in = (st->cur_init.from_in_mask & (1u << idx)) != 0;
                    return 1;
                }
                return 0;
            }
            mj_dom_init_add(&st->cur_init, sl, gf.base_field,
                            gf.field, gf.cmp_op, gf.mask, gf.uval);
            return 0;
        }
        default:
            return 0;
    }
}

static int
mj_dom_block_has_later_type_guard(const MJDomBlockState *st, uint32_t start_k,
                                  int want_sl)
{
    const _PyJitIR *ir = st->b->ir;
    const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(&st->cur, want_sl);
    if (so == NULL || (so->type_ver == 0 && so->exact_tp == NULL)) {
        return 0;
    }
    for (uint32_t j = start_k; j < ir->nins; j++) {
        const _PyJitIns *ins = &ir->ins[j];
        if ((_PyMethodOpt_InsHeapEffects(ins) & MJ_HEAP_PYTHON) != 0) {
            break;
        }
        if (ins->op != _PyJIT_OP_trace_Guard || ins->nargs != 1) {
            continue;
        }
        _PyJitRef cond = _PyJitIR_Operands(ir, ins)[0];
        if (cond >= j) {
            continue;
        }
        MJGuardFact gf;
        if (!_PyMethodOpt_ParseGuardFact(st->m, ir, cond, &gf)) {
            continue;
        }
        _PyJitRef v = _PyJIT_NO_REF;
        if (gf.kind == MJ_GFACT_TYPE_VERSION && so->type_ver != 0 &&
            gf.uval == (uint64_t)so->type_ver)
        {
            v = gf.val_ref;
        }
        else if (gf.kind == MJ_GFACT_EXACT_TYPE && so->exact_tp != NULL &&
                 gf.uval == (uint64_t)(uintptr_t)so->exact_tp)
        {
            v = gf.val_ref;
        }
        if (v < start_k && mj_dom_ref_is_live_slot(st, v) == want_sl) {
            return 1;
        }
        if (v >= start_k && v < j) {
            int lsl = -1;
            if (mj_is_cur_frame_slot_load(ir, &ir->ins[v], &lsl) && lsl == want_sl) {
                return 1;
            }
        }
    }
    return 0;
}

static int
mj_dom_guard_matches_tentative(const MJDomBlockState *st, uint32_t k,
                               _PyJitRef cond)
{
    const _PyJitIR *ir = st->b->ir;
    if (st->cur.slot_epoch_tentative == 0 || cond >= k) {
        return 0;
    }
    const _PyJitIns *ci = &ir->ins[cond];
    if (ci->op == _PyJIT_OP_arith_Eq) {
        MJGuardFact gf;
        if (_PyMethodOpt_ParseGuardFact(st->m, ir, cond, &gf)) {
            if (gf.kind == MJ_GFACT_TYPE_VERSION) {
                int sl = mj_dom_ref_is_live_slot(st, gf.val_ref);
                if (sl >= 0 && (st->cur.slot_epoch_tentative & (1ULL << sl))) {
                    const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(&st->cur, sl);
                    if (so != NULL && so->type_ver == (uint32_t)gf.uval) {
                        return 1;
                    }
                }
            }
            else if (gf.kind == MJ_GFACT_EXACT_TYPE) {
                int sl = mj_dom_ref_is_live_slot(st, gf.val_ref);
                if (sl >= 0 && (st->cur.slot_epoch_tentative & (1ULL << sl))) {
                    const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(&st->cur, sl);
                    if (so != NULL && so->exact_tp == (const void *)(uintptr_t)gf.uval) {
                        return 1;
                    }
                }
            }
        }
        return 0;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ci->op];
    if (!info->tests_decide || info->ntests != 1 || info->tests[0].arg >= ci->nargs) {
        return 0;
    }
    _PyJitRef a = _PyJitIR_Operands(ir, ci)[info->tests[0].arg];
    int sl = mj_dom_ref_is_live_slot(st, a);
    if (sl < 0 || !(st->cur.slot_epoch_tentative & (1ULL << sl))) {
        return 0;
    }
    uint8_t fact = info->tests[0].fact;
    if (fact == _PyJIT_FACT_EXACT && info->tests[0].type != NULL) {
        const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(&st->cur, sl);
        return so != NULL && so->exact_tp == info->tests[0].type;
    }
    if (fact == _PyJIT_FACT_OBJECT &&
        (st->cur.slot_is_obj & (1ULL << sl)) != 0 &&
        mj_dom_block_has_later_type_guard(st, k + 1, sl))
    {
        return 1;
    }
    return 0;
}

static void
mj_dom_promote_tentative(MJDomBlockState *st, uint32_t k, int *used_in)
{
    uint64_t prom = st->cur.slot_epoch_tentative;
    st->cur.slot_epoch_tentative = 0;
    if ((st->in_slot_active & prom) != 0) {
        *used_in = 1;
    }
    for (uint32_t j = 0; j < k; j++) {
        int sl = mj_dom_ref_is_live_slot(st, (_PyJitRef)j);
        if (sl < 0 || !(prom & (1ULL << sl))) {
            continue;
        }
        uint64_t bit = 1ULL << sl;
        if (st->cur.slot_is_obj & bit) {
            st->rf[j] |= _PyJit_Facts[_PyJIT_FACT_OBJECT].implies;
        }
        const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(&st->cur, sl);
        if (so != NULL && so->exact_tp != NULL) {
            mj_dom_set_rtp(st, (_PyJitRef)j, so->exact_tp);
            const void *ign = NULL;
            st->rf[j] |= mj_dom_fact_implies(_PyJIT_FACT_EXACT, so->exact_tp, &ign);
        }
    }
}

/* Unwrap boolean negations (arith.Xor(bool, 1) / arith.Eq(bool, 0) /
 * arith.Ne(bool, 0)) so guard and branch-edge fact refinement see the
 * underlying predicate. */
static _PyJitRef
mj_dom_unwrap_bool_cond(const _PyJitIR *ir, _PyJitRef cond, int *truth_io)
{
    for (int depth = 0; depth < 4 && cond < ir->nins; depth++) {
        const _PyJitIns *ci = &ir->ins[cond];
        if ((ci->op == _PyJIT_OP_arith_Eq || ci->op == _PyJIT_OP_arith_Ne ||
             ci->op == _PyJIT_OP_arith_Xor) &&
            ci->nargs == 2)
        {
            _PyJitRef lhs = _PyJIT_NO_REF;
            int64_t imm = 0;
            if (_PyMethodOpt_DomExtractCmpConst(ir, ci, &lhs, &imm) &&
                lhs < cond && ir->ins[lhs].rep == _PyJIT_REP_BOOL)
            {
                if (ci->op == _PyJIT_OP_arith_Xor && imm == 1) {
                    cond = lhs;
                    *truth_io = !(*truth_io);
                    continue;
                }
                if ((ci->op == _PyJIT_OP_arith_Eq || ci->op == _PyJIT_OP_arith_Ne) &&
                    imm == 0)
                {
                    cond = lhs;
                    if (ci->op == _PyJIT_OP_arith_Eq) {
                        *truth_io = !(*truth_io);
                    }
                    continue;
                }
            }
        }
        break;
    }
    return cond;
}

/* Return 1 if `v` (or the live frame slot it aliases) holds an owned SSA
 * temporary created earlier in this same block.  Intra-block uncounted proofs
 * not independently derived by _PyJitFacts_Build (such as immortal pointer
 * equality) must not erase a matching own.Close on a locally owned SSA ref
 * without also retiring its producer, preserving V66 block owner balance. */
static int
mj_dom_ref_is_local_owned(const MJDomBlockState *st, _PyJitRef v)
{
    const _PyJitIR *ir = st->b->ir;
    if (v >= ir->nins) {
        return 0;
    }
    if (ir->ins[v].own == _PyJIT_OWN_OWNED) {
        return 1;
    }
    int sl = mj_dom_ref_is_live_slot(st, v);
    if (sl >= 0 && st->slot_src[sl] < ir->nins &&
        ir->ins[st->slot_src[sl]].own == _PyJIT_OWN_OWNED)
    {
        return 1;
    }
    return 0;
}

static void
mj_dom_record_cond_facts(MJDomBlockState *st, _PyJitRef cond,
                         int truth, int is_branch_edge)
{
    const _PyJitIR *ir = st->b->ir;
    cond = mj_dom_unwrap_bool_cond(ir, cond, &truth);
    if (cond >= ir->nins) {
        return;
    }
    const _PyJitIns *ci = &ir->ins[cond];
    const _PyJitRef *ca = _PyJitIR_Operands(ir, ci);

    if (!truth) {
        /* Negative branch/guard proofs: !val.IsObject(v) implies (v >> 48) != 0
         * (inline int, inline float, or tagged index), and !val.Present(v) or
         * !(v != 0) implies PyValue_NULL; all are uncounted. */
        _PyJitRef v = _PyJIT_NO_REF;
        _PyJitFactSet extra_fs = 0;
        if (ci->op == _PyJIT_OP_val_IsObject && ci->nargs == 1) {
            v = ca[0];
        }
        else if (ci->op == _PyJIT_OP_val_Present && ci->nargs == 1) {
            v = ca[0];
            extra_fs = _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL);
        }
        else if (ci->op == _PyJIT_OP_val_NotNone && ci->nargs == 1) {
            v = ca[0];
            extra_fs = _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL) |
                       _PyJit_Facts[_PyJIT_FACT_OBJECT].implies;
        }
        else if (ci->op == _PyJIT_OP_arith_Ne && ci->nargs == 2) {
            _PyJitRef lhs = _PyJIT_NO_REF;
            int64_t imm = 0;
            if (_PyMethodOpt_DomExtractCmpConst(ir, ci, &lhs, &imm) &&
                imm == 0 && lhs < cond && ir->ins[lhs].rep == _PyJIT_REP_WORD)
            {
                v = lhs;
                extra_fs = _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL);
            }
        }
        if (v < cond && (is_branch_edge || !mj_dom_ref_is_local_owned(st, v))) {
            if (!is_branch_edge) {
                st->rf[v] |= extra_fs;
                st->runc[v] = 1;
                st->rfrom_in[v] = 0;
            }
            mj_dom_sync_ref_to_homes(st, v, extra_fs, 1, NULL);
        }
        return;
    }

    const _PyJitOpInfo *info = &_PyJit_Ops[ci->op];
    for (int ti = 0; ti < info->ntests; ti++) {
        if (info->tests[ti].arg >= ci->nargs) {
            continue;
        }
        _PyJitRef a = ca[info->tests[ti].arg];
        if (a >= ir->nins) {
            continue;
        }
        const void *tp = NULL;
        _PyJitFactSet add = mj_dom_fact_implies(
            info->tests[ti].fact, info->tests[ti].type, &tp);
        if (is_branch_edge && tp != NULL && mj_dom_is_mortal_leaf_tp(tp)) {
            tp = NULL;
            add &= ~_PyJIT_FACT_BIT(_PyJIT_FACT_EXACT);
        }
        st->rf[a] |= add;
        if (tp != NULL && st->rtp[a] == NULL) {
            mj_dom_set_rtp(st, a, tp);
        }
        if (add & _PyJIT_FACTS_UNCOUNTED) {
            st->runc[a] = 1;
        }
        st->rfrom_in[a] = 0;
        mj_dom_sync_ref_to_homes(st, a, st->rf[a], st->runc[a], st->rtp[a]);
    }

    /* Immortal object pointer / uncounted word equality:
     *   arith.Eq(val.AsObject(v), Const #immortal_ptr)
     *   arith.Eq(v, Const #word) / val.Same(a, b) */
    if ((ci->op == _PyJIT_OP_arith_Eq || ci->op == _PyJIT_OP_val_Same) &&
        ci->nargs == 2 && ca[0] < cond && ca[1] < cond)
    {
        for (int side = 0; side < 2; side++) {
            _PyJitRef lhs = ca[side];
            _PyJitRef rhs = ca[1 - side];
            if (ir->ins[rhs].op != _PyJIT_OP_trace_Const) {
                continue;
            }
            if (ci->op == _PyJIT_OP_arith_Eq &&
                ir->ins[rhs].rep == _PyJIT_REP_PTR &&
                ir->ins[lhs].op == _PyJIT_OP_val_AsObject &&
                ir->ins[lhs].nargs == 1)
            {
                uintptr_t ptr = (uintptr_t)ir->ins[rhs].imm;
                if (ptr != 0 && (ptr & 7u) == 0 &&
                    _Py_IsImmortal((PyObject *)ptr))
                {
                    _PyJitRef v = _PyJitIR_Operands(ir, &ir->ins[lhs])[0];
                    if (v < lhs &&
                        (is_branch_edge || !mj_dom_ref_is_local_owned(st, v)))
                    {
                        st->rf[v] |= _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL) |
                                     _PyJit_Facts[_PyJIT_FACT_OBJECT].implies;
                        st->runc[v] = 1;
                        st->rfrom_in[v] = 0;
                        mj_dom_sync_ref_to_homes(st, v, st->rf[v], 1, st->rtp[v]);
                    }
                }
            }
            else if (ir->ins[rhs].rep == _PyJIT_REP_WORD &&
                     ir->ins[lhs].rep == _PyJIT_REP_WORD)
            {
                const void *ctp = NULL;
                _PyJitFactSet cfs = mj_dom_word_const_facts(ir->ins[rhs].imm, &ctp);
                if (is_branch_edge && ctp != NULL && mj_dom_is_mortal_leaf_tp(ctp)) {
                    ctp = NULL;
                    cfs &= ~_PyJIT_FACT_BIT(_PyJIT_FACT_EXACT);
                }
                if (cfs != 0 &&
                    (is_branch_edge || !(cfs & _PyJIT_FACTS_UNCOUNTED) ||
                     !mj_dom_ref_is_local_owned(st, lhs)))
                {
                    st->rf[lhs] |= cfs;
                    if (ctp != NULL && st->rtp[lhs] == NULL) {
                        mj_dom_set_rtp(st, lhs, ctp);
                    }
                    if (cfs & _PyJIT_FACTS_UNCOUNTED) {
                        st->runc[lhs] = 1;
                    }
                    st->rfrom_in[lhs] = 0;
                    mj_dom_sync_ref_to_homes(st, lhs, st->rf[lhs], st->runc[lhs],
                                             st->rtp[lhs]);
                }
            }
        }
        if (ci->op == _PyJIT_OP_val_Same) {
            _PyJitRef a = ca[0], b = ca[1];
            _PyJitFactSet comb_rf = st->rf[a] | st->rf[b];
            uint8_t comb_unc = (uint8_t)(st->runc[a] | st->runc[b]);
            if ((comb_rf != st->rf[a] || comb_unc != st->runc[a]) &&
                (is_branch_edge || !comb_unc || !mj_dom_ref_is_local_owned(st, a)))
            {
                st->rf[a] = comb_rf;
                st->runc[a] = comb_unc;
                st->rfrom_in[a] = 0;
                mj_dom_sync_ref_to_homes(st, a, st->rf[a], st->runc[a], st->rtp[a]);
            }
            if ((comb_rf != st->rf[b] || comb_unc != st->runc[b]) &&
                (is_branch_edge || !comb_unc || !mj_dom_ref_is_local_owned(st, b)))
            {
                st->rf[b] = comb_rf;
                st->runc[b] = comb_unc;
                st->rfrom_in[b] = 0;
                mj_dom_sync_ref_to_homes(st, b, st->rf[b], st->runc[b], st->rtp[b]);
            }
        }
    }

    int dummy = 0;
    (void)mj_dom_arith_guard_check(st, cond, 1, is_branch_edge, &dummy);
}

static void
mj_dom_record_guard_facts(MJDomBlockState *st, _PyJitRef cond)
{
    mj_dom_record_cond_facts(st, cond, 1, 0);
}

static void
mj_dom_step_own_close(MJDomBlockState *st, uint32_t k, uint64_t local_mask,
                      int rewrite, int *changed, int *used_in)
{
    _PyJitIR *ir = st->b->ir;
    const _PyJitIns *ins = &ir->ins[k];
    _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
    if (v < k && (st->runc[v] || (st->rf[v] & _PyJIT_FACTS_UNCOUNTED))) {
        if (rewrite) {
            mj_erase_ins(ir, k);
            *changed = 1;
            if (st->rfrom_in[v]) {
                *used_in = 1;
            }
        }
        return;
    }
    const void *vtp = (v < k) ? st->rtp[v] : NULL;
    int leaf_nofin = (vtp != NULL &&
                      (vtp == (const void *)&PyUnicode_Type ||
                       vtp == (const void *)&PyBytes_Type ||
                       vtp == (const void *)&PyLong_Type ||
                       vtp == (const void *)&PyFloat_Type ||
                       vtp == (const void *)&PyBool_Type ||
                       vtp == (const void *)&_PyNone_Type ||
                       vtp == (const void *)&PyRange_Type ||
                       vtp == (const void *)&PyRangeIter_Type));
    if (leaf_nofin) {
        int64_t want_imm = _PyJIT_CLOSE_NODRAIN | _PyJIT_CLOSE_SAFE_DEALLOC |
            ((vtp == (const void *)&PyUnicode_Type)
                ? (_PyJIT_CLOSE_TYPE_UNICODE << _PyJIT_CLOSE_TYPE_SHIFT) : 0);
        if (rewrite && ins->imm != want_imm) {
            ir->ins[k].imm = want_imm;
            *changed = 1;
            if (st->rfrom_in[v]) {
                *used_in = 1;
            }
        }
        return;
    }
    if (vtp == (const void *)&PyTuple_Type) {
        int64_t want_imm = (ins->imm & (_PyJIT_CLOSE_NODRAIN | _PyJIT_CLOSE_SAFE_DEALLOC)) |
                           (_PyJIT_CLOSE_TYPE_TUPLE << _PyJIT_CLOSE_TYPE_SHIFT);
        if (rewrite && ins->imm != want_imm) {
            ir->ins[k].imm = want_imm;
            *changed = 1;
            if (st->rfrom_in[v]) {
                *used_in = 1;
            }
        }
    }
    /* An own.Close on a value with another guaranteed live owner (refcnt >= 2)
     * cannot reach 0, so it never deallocates, drains finalizers, or runs
     * Python.  Three sound cases:
     *   1. Another own.Dup(v) ran in this block with no intervening close or
     *      releasing/python op (e.g. list.append storing dup(arg) into list).
     *   2. v is own.Dup(src) and src is still live in an unmodified frame slot.
     *   3. v is own.Dup(src) and src is a borrowed AttrEntry.class_value load
     *      with no intervening Python/shape/dict mutation. */
    int non_dealloc = 0;
    if (v < k) {
        if (st->rdup_live[v]) {
            non_dealloc = 1;
        }
        else if (ir->ins[v].op == _PyJIT_OP_own_Dup && ir->ins[v].nargs == 1) {
            _PyJitRef orig = _PyJitIR_Operands(ir, &ir->ins[v])[0];
            if (mj_dom_ref_is_live_slot(st, orig) >= 0 ||
                (orig < k && st->rattr_borrowed[orig]))
            {
                non_dealloc = 1;
            }
        }
    }
    mj_dom_clear_dup_live(st, k);
    if (non_dealloc) {
        int64_t add_flags = _PyJIT_CLOSE_NODRAIN | _PyJIT_CLOSE_SAFE_DEALLOC;
        if (rewrite && (ins->imm & add_flags) != add_flags) {
            ir->ins[k].imm |= add_flags;
            *changed = 1;
        }
        return;
    }
    if (_PyJitClose_MayInvokeDealloc(ins)) {
        /* Once frame.MarkDeparture has run in an unobserved return epilogue,
         * dying->slots[] is detached from tstate->current_frame and has no
         * PyFrameObject; a _PyJIT_CLOSE_NODRAIN close cannot mutate any other
         * slot of dying->slots[].  Heap facts are still invalidated. */
        int retired_nodrain = st->frame_departed &&
                              (ins->imm & _PyJIT_CLOSE_NODRAIN) != 0;
        if (retired_nodrain) {
            mj_dom_clear_heap(&st->cur, MJ_HEAP_ALL);
            /* Clear mortal exact_tp/object facts and slot_gen so subsequent
             * mortal closes in the retiring block cannot gain SAFE_DEALLOC
             * beyond verify.c V63's independent leaf proof; preserve uncounted
             * inline slot facts so proven-inline slot closes are elided. */
            st->cur.nobj = 0;
            st->cur.slot_is_obj &= ~local_mask;
            mj_dom_init_clear_slots_mask(&st->cur_init, local_mask);
            mj_dom_bump_slot_gens(st, local_mask);
        }
        else if (st->ro_slots != 0) {
            uint64_t preserve = st->ro_slots & local_mask;
            mj_dom_mark_call_tentative(&st->cur, st->ro_slots, local_mask, MJ_HEAP_ALL);
            st->in_slot_active &= ~(local_mask & ~preserve);
            mj_dom_init_clear_slots_mask(&st->cur_init, local_mask);
            mj_dom_bump_slot_gens(st, local_mask);
            st->always_unc &= ~local_mask;
        }
        else {
            mj_dom_clear_slots_mask(&st->cur, local_mask);
            mj_dom_clear_heap(&st->cur, MJ_HEAP_ALL);
            st->in_slot_active &= ~local_mask;
            mj_dom_init_clear_slots_mask(&st->cur_init, local_mask);
            mj_dom_bump_slot_gens(st, local_mask);
            st->always_unc &= ~local_mask;
        }
        mj_dom_clear_mutable_rtp(st, k);
        mj_dom_clear_attr_borrowed(st, k);
        st->in_gval = 0;
        st->in_bval = 0;
    }
}

static void
mj_dom_step_guard(MJDomBlockState *st, uint32_t k,
                  int rewrite, int *changed, int *used_in)
{
    MJBlock *b = st->b;
    _PyJitIR *ir = b->ir;
    const _PyJitIns *ins = &ir->ins[k];
    _PyJitRef cond = _PyJitIR_Operands(ir, ins)[0];
    int from_in = 0;
    if (mj_dom_cond_proven_true(st, cond, &from_in) ||
        mj_dom_arith_guard_check(st, cond, 0, 0, &from_in)) {
        if (rewrite) {
            mj_erase_ins(ir, k);
            ((MJMethod *)st->m)->const_guards_folded++;
            b->annot_flags |= MJ_ANNOT_F_CONST_GUARD_FOLD;
            *changed = 1;
            if (from_in) {
                *used_in = 1;
            }
        }
        return;
    }
    if (st->ro_slots != 0 && ins->snap != _PyJIT_NO_SNAP &&
        mj_dom_guard_matches_tentative(st, k, cond))
    {
        int can_emit = 1;
        if (rewrite) {
            if (st->epoch_slot_io == NULL ||
                st->nepoch_checks >= MJ_DOM_MAX_EPOCH_CHECKS ||
                b->nguards + (uint16_t)(st->nepoch_checks + 1u) * 2u > MJ_MAX_BLOCK_GUARDS ||
                ir->nins + (uint32_t)(st->nepoch_checks + 1u) * 14u >= _PyJIT_MAX_INS)
            {
                can_emit = 0;
            }
            else if (*st->epoch_slot_io < 0) {
                MJMethod *mm = (MJMethod *)st->m;
                if (mm->max_tpl_slots >= MJ_EBB_MAX_TPL) {
                    can_emit = 0;
                }
                else {
                    *st->epoch_slot_io = (int16_t)mm->max_tpl_slots++;
                }
            }
        }
        if (can_emit) {
            mj_dom_promote_tentative(st, k, used_in);
            if (rewrite) {
                st->epoch_checks[st->nepoch_checks++] = (MJEpochCheck){
                    .k = k,
                    .guard_target = b->guard_targets[ins->snap],
                };
                mj_erase_ins(ir, k);
                *changed = 1;
            }
            return;
        }
    }
    mj_dom_record_guard_facts(st, cond);
}

/* Try applying declarative rules.rop pattern simplification in place during
 * dominator-tree fact propagation.  Returns 1 if instruction k was eliminated
 * or replaced by a constant (caller should return early), else 0. */
static int
mj_dom_try_simplify_ins(MJDomBlockState *st, uint32_t k,
                        int *changed, int *used_in)
{
    MJBlock *b = st->b;
    _PyJitIR *ir = b->ir;
    const _PyJitIns *ins = &ir->ins[k];
    const _PyJitRef *pa = _PyJitIR_Operands(ir, ins);
    if (ins->nargs > 0 && ins->nargs <= _PyJIT_MAX_ARGS) {
        uint64_t cv[_PyJIT_MAX_ARGS] = {0};
        int all_c = 1;
        int any_from_in = 0;
        for (int j = 0; j < ins->nargs; j++) {
            if (pa[j] >= k || ir->ins[pa[j]].op != _PyJIT_OP_trace_Const) {
                all_c = 0;
                break;
            }
            cv[j] = (uint64_t)ir->ins[pa[j]].imm;
            any_from_in |= st->rfrom_in[pa[j]];
        }
        int64_t out = 0;
        if (all_c && _PyJitFold_EvalPureOp(ins->op, cv, ins->nargs, &out)) {
            uint8_t rep = ins->rep;
            ir->ins[k] = (_PyJitIns){
                .op = _PyJIT_OP_trace_Const,
                .rep = rep,
                .nargs = 0,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .field = _PyJIT_FIELD_COUNT,
                .imm = out,
            };
            if (rep == _PyJIT_REP_WORD) {
                const void *tp = NULL;
                st->rf[k] = mj_dom_word_const_facts(out, &tp);
                mj_dom_set_rtp(st, (_PyJitRef)k, tp);
                if (st->rf[k] & _PyJIT_FACTS_UNCOUNTED) {
                    st->runc[k] = 1;
                }
            }
            st->rfrom_in[k] = (uint8_t)any_from_in;
            *changed = 1;
            if (any_from_in) {
                *used_in = 1;
            }
            return 1;
        }
    }
    if (!_PyJitSimplify_OpHasPattern(ins->op)) {
        return 0;
    }
    int pat_from_in = 0;
    _PyJitFactQuery fq = {mj_dom_fact_query, st, &pat_from_in};
    _PyJitRewrite rw;
    if (!_PyJitSimplify_Pattern(ir, ins, pa, &fq, &rw)) {
        return 0;
    }
    if (rw.kind == _PyJIT_REWRITE_REF && rw.ref < k &&
        ir->ins[rw.ref].rep == ins->rep)
    {
        mj_replace_ref(b, (_PyJitRef)k, rw.ref);
        mj_erase_ins(ir, k);
        st->rf[k] = st->rf[rw.ref];
        st->rtp[k] = st->rtp[rw.ref];
        st->runc[k] = st->runc[rw.ref];
        st->rfrom_in[k] = st->rfrom_in[rw.ref] | (uint8_t)pat_from_in;
        *changed = 1;
        if (pat_from_in) {
            *used_in = 1;
        }
        return 1;
    }
    if (rw.kind == _PyJIT_REWRITE_CONST && rw.rep == ins->rep) {
        ir->ins[k] = (_PyJitIns){
            .op = _PyJIT_OP_trace_Const,
            .rep = rw.rep,
            .nargs = 0,
            .own = _PyJIT_OWN_NONE,
            .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP,
            .field = _PyJIT_FIELD_COUNT,
            .imm = rw.imm,
        };
        if (rw.rep == _PyJIT_REP_WORD) {
            const void *tp = NULL;
            st->rf[k] = mj_dom_word_const_facts(rw.imm, &tp);
            mj_dom_set_rtp(st, (_PyJitRef)k, tp);
            if (st->rf[k] & _PyJIT_FACTS_UNCOUNTED) {
                st->runc[k] = 1;
            }
        }
        *changed = 1;
        if (pat_from_in) {
            *used_in = 1;
        }
        return 1;
    }
    if (rw.kind == _PyJIT_REWRITE_OPS && rw.nops == 1 &&
        rw.ops[0].rep == ins->rep && rw.ops[0].nargs <= ins->nargs)
    {
        const _PyJitRewriteOp *o = &rw.ops[0];
        for (uint8_t j = 0; j < o->nargs; j++) {
            if (o->args[j] >= k) {
                return 0;
            }
        }
        _PyJitIns *mins = &ir->ins[k];
        _PyJitRef *dst = &ir->operands[mins->args];
        int same = (mins->op == o->op && mins->nargs == o->nargs &&
                    mins->field == _PyJIT_FIELD_COUNT && mins->imm == 0);
        for (uint8_t j = 0; same && j < o->nargs; j++) {
            if (dst[j] != o->args[j]) {
                same = 0;
            }
        }
        if (same) {
            return 0;
        }
        mins->op = o->op;
        mins->field = _PyJIT_FIELD_COUNT;
        mins->imm = 0;
        mins->nargs = o->nargs;
        for (uint8_t j = 0; j < o->nargs; j++) {
            dst[j] = o->args[j];
        }
        *changed = 1;
        if (pat_from_in) {
            *used_in = 1;
        }
    }
    return 0;
}

/* Apply slot/heap/owner effect invalidations for instruction k after its
 * per-op fact transfer and optional simplification. */
static void
mj_dom_step_effects(MJDomBlockState *st, uint32_t k, const _PyJitIns *ins,
                    const _PyJitOpInfo *info, uint64_t local_mask)
{
    const _PyJitIR *ir = st->b->ir;
    uint8_t heff = _PyMethodOpt_InsHeapEffects(ins);
    int did_tentative_heap = 0;
    if (ins->op == _PyJIT_OP_obj_AddressAt &&
        ins->field == _PyJIT_FIELD_Frame_slots) {
        if (ins->imm >= 0 && ins->imm < MJ_DOM_MAX_SLOTS) {
            mj_dom_clear_slot(&st->cur, (int)ins->imm);
            mj_dom_init_clear_slot(&st->cur_init, (int)ins->imm);
            st->slot_gen[ins->imm]++;
            st->slot_src[ins->imm] = _PyJIT_NO_REF;
            st->in_slot_active &= ~(1ULL << ins->imm);
            st->always_unc &= ~(1ULL << ins->imm);
            st->always_int &= ~(1ULL << ins->imm);
            st->always_flt &= ~(1ULL << ins->imm);
        }
        else {
            mj_dom_clear_slots_mask(&st->cur, ~0ULL);
            mj_dom_init_clear_slots_mask(&st->cur_init, ~0ULL);
            mj_dom_bump_slot_gens(st, ~0ULL);
            st->in_slot_active = 0;
            st->always_unc = 0;
            st->always_int = 0;
            st->always_flt = 0;
        }
    }
    else if (_PyMethodEffects_InsMayWriteFrameSlots(ir, ins)) {
        int is_direct = info->binds_args || info->dead_frame ||
                        _PyJitOp_WritesField(ins->op, _PyJIT_FIELD_Frame_slots) ||
                        _PyJitOp_IsRawMem(ins->op);
        uint64_t cmask = is_direct ? ~0ULL : local_mask;
        if (!is_direct && st->ro_slots != 0 && (heff & MJ_HEAP_PYTHON) != 0) {
            uint64_t preserve = st->ro_slots & cmask;
            mj_dom_mark_call_tentative(&st->cur, st->ro_slots, cmask, heff);
            st->in_slot_active &= ~(cmask & ~preserve);
            did_tentative_heap = 1;
        }
        else {
            mj_dom_clear_slots_mask(&st->cur, cmask);
            st->in_slot_active &= ~cmask;
        }
        mj_dom_init_clear_slots_mask(&st->cur_init, cmask);
        mj_dom_bump_slot_gens(st, cmask);
        st->always_unc &= ~cmask;
        st->always_int &= ~cmask;
        st->always_flt &= ~cmask;
    }
    if (info->reentry >= _PyJIT_REENTRY_DRAINS ||
        (info->effects & (_PyJIT_EFFECT_releases |
                          _PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_polls |
                          _PyJIT_EFFECT_switches_frame)) != 0)
    {
        mj_dom_clear_dup_live(st, k);
    }
    if (heff != MJ_HEAP_NONE) {
        if (!did_tentative_heap) {
            mj_dom_clear_heap(&st->cur, heff);
        }
        if (heff & (MJ_HEAP_CONTAINERS | MJ_HEAP_PYTHON)) {
            st->in_gval = 0;
            st->in_bval = 0;
        }
        if (heff & (MJ_HEAP_PYTHON | MJ_HEAP_SHAPES)) {
            mj_dom_clear_attr_borrowed(st, k);
        }
        else if ((heff & MJ_HEAP_CONTAINERS) != 0 &&
                 st->has_attr_borrowed &&
                 ins->op != _PyJIT_OP_obj_ListEnsureRoom &&
                 ins->op != _PyJIT_OP_obj_ListPlaceItem &&
                 !(_PyJitOp_IsFieldOp(ins->op) &&
                   ins->field == _PyJIT_FIELD_List_size))
        {
            mj_dom_clear_attr_borrowed(st, k);
        }
        if (heff & MJ_HEAP_PYTHON) {
            mj_dom_clear_mutable_rtp(st, k);
        }
    }
}

static void
mj_dom_apply_result_ensures(MJDomBlockState *st, uint32_t k,
                            const _PyJitIns *ins, const _PyJitOpInfo *info)
{
    int fall_case = (info->ncases == 1) ? 0
        : ((info->lowering == _PyJIT_LOWER_MACHINE &&
            ins->snap != _PyJIT_NO_SNAP &&
            ins->imm >= 0 && ins->imm < info->ncases)
           ? (int)ins->imm : -1);
    if (fall_case < 0) {
        return;
    }
    for (int ei = 0; ei < info->nensures; ei++) {
        if (info->ensures[ei].ncase == fall_case &&
            info->ensures[ei].subject == _PyJIT_FACT_RESULT) {
            const void *tp = NULL;
            st->rf[k] |= mj_dom_fact_implies(
                info->ensures[ei].fact, info->ensures[ei].type, &tp);
            if (tp != NULL && st->rtp[k] == NULL) {
                mj_dom_set_rtp(st, (_PyJitRef)k, tp);
            }
            if (st->rf[k] & _PyJIT_FACTS_UNCOUNTED) {
                st->runc[k] = 1;
            }
        }
    }
}

static int
mj_dom_is_cur_frame_funcobj(const _PyJitIR *ir, _PyJitRef ref)
{
    const _PyJitIns *ins = &ir->ins[ref];
    if (ins->op != _PyJIT_OP_obj_LoadField ||
        ins->field != _PyJIT_FIELD_Frame_funcobj || ins->nargs != 1)
    {
        return 0;
    }
    _PyJitRef fr = _PyJitIR_Operands(ir, ins)[0];
    return fr < ref && ir->ins[fr].op == _PyJIT_OP_trace_Frame;
}

static int
mj_dom_try_fold_init_load(MJDomBlockState *st, uint32_t k,
                          int *changed, int *used_in)
{
    _PyJitIR *ir = st->b->ir;
    const _PyJitIns *ins = &ir->ins[k];
    if (ins->op != _PyJIT_OP_obj_LoadField || ins->nargs != 1 ||
        ins->own != _PyJIT_OWN_NONE || ins->snap != _PyJIT_NO_SNAP ||
        ins->rep != _PyJIT_REP_PTR)
    {
        return 0;
    }
    _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
    if (base >= k) {
        return 0;
    }
    uintptr_t cval = 0;
    int fold_const = 0;
    int fold_from_in = 0;
    if (ins->field == _PyJIT_FIELD_Frame_executable &&
        ir->ins[base].op == _PyJIT_OP_trace_Frame &&
        st->m->code != NULL)
    {
        cval = (uintptr_t)st->m->code;
        fold_const = 1;
    }
    else if (ins->field == _PyJIT_FIELD_Code_consts &&
             ir->ins[base].op == _PyJIT_OP_trace_Const &&
             st->m->code != NULL &&
             (uintptr_t)ir->ins[base].imm == (uintptr_t)st->m->code &&
             st->m->code->co_consts != NULL &&
             PyTuple_CheckExact(st->m->code->co_consts))
    {
        cval = (uintptr_t)st->m->code->co_consts;
        fold_const = 1;
    }
    else if (mj_dom_is_cur_frame_funcobj(ir, base)) {
        if (ins->field == _PyJIT_FIELD_Function_globals &&
            st->cur.globals_checked && st->m->compile_globals != NULL)
        {
            cval = (uintptr_t)st->m->compile_globals;
            fold_const = 1;
            fold_from_in = st->in_gchk;
        }
        else if (ins->field == _PyJIT_FIELD_Function_builtins &&
                 st->cur.builtins_checked && st->m->compile_builtins != NULL)
        {
            cval = (uintptr_t)st->m->compile_builtins;
            fold_const = 1;
            fold_from_in = st->in_bchk;
        }
    }
    if (!fold_const) {
        return 0;
    }
    ir->ins[k] = (_PyJitIns){
        .op = _PyJIT_OP_trace_Const,
        .rep = _PyJIT_REP_PTR,
        .nargs = 0,
        .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
        .imm = (int64_t)cval,
    };
    *changed = 1;
    if (fold_from_in) {
        *used_in = 1;
    }
    return 1;
}

static int
mj_dom_step_tpl_op(MJDomBlockState *st, uint32_t k, const _PyJitIns *ins)
{
    _PyJitIR *ir = st->b->ir;
    if (ins->op == _PyJIT_OP_trace_TplLoad && ins->rep == _PyJIT_REP_WORD &&
        ins->imm >= 0 && ins->imm < 64)
    {
        int tl = (int)ins->imm;
        uint64_t tbit = 1ULL << tl;
        st->rtpl[k] = (int16_t)tl;
        st->rtgen[k] = st->tpl_gen[tl];
        if (st->cur.tpl_is_int & tbit) {
            st->rf[k] |= _PyJit_Facts[_PyJIT_FACT_INLINE_INT].implies;
            st->rtp[k] = &PyLong_Type;
            st->runc[k] = 1;
        }
        if (st->cur.tpl_is_float & tbit) {
            st->rf[k] |= _PyJit_Facts[_PyJIT_FACT_INLINE_FLOAT].implies;
            st->rtp[k] = &PyFloat_Type;
            st->runc[k] = 1;
        }
        if (st->cur.tpl_is_uncounted & tbit) {
            st->runc[k] = 1;
        }
        st->rfrom_in[k] = (st->in_tpl_active & tbit) != 0;
        return 1;
    }
    if (ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1 &&
        ins->imm >= 0 && ins->imm < 64)
    {
        int tl = (int)ins->imm;
        uint64_t tbit = 1ULL << tl;
        st->tpl_gen[tl]++;
        st->tpl_src[tl] = _PyJIT_NO_REF;
        st->cur.tpl_is_int &= ~tbit;
        st->cur.tpl_is_float &= ~tbit;
        st->cur.tpl_is_uncounted &= ~tbit;
        st->in_tpl_active &= ~tbit;
        _PyJitRef val = _PyJitIR_Operands(ir, ins)[0];
        if (val < k && ir->ins[val].rep == _PyJIT_REP_WORD) {
            st->tpl_src[tl] = val;
            if (st->rf[val] & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT)) {
                st->cur.tpl_is_int |= tbit;
                st->cur.tpl_is_uncounted |= tbit;
            }
            if (st->rf[val] & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT)) {
                st->cur.tpl_is_float |= tbit;
                st->cur.tpl_is_uncounted |= tbit;
            }
            if (st->runc[val] || (st->rf[val] & _PyJIT_FACTS_UNCOUNTED)) {
                st->cur.tpl_is_uncounted |= tbit;
            }
            if (st->rfrom_in[val]) {
                st->in_tpl_active |= tbit;
            }
        }
        return 1;
    }
    return 0;
}

static void
mj_dom_step_ins(MJDomBlockState *st, uint32_t k, uint64_t local_mask,
                int rewrite, int *changed, int *used_in)
{
    MJBlock *b = st->b;
    _PyJitIR *ir = b->ir;
    st->rf[k] = 0;
    st->rtp[k] = NULL;
    st->runc[k] = 0;
    st->rfrom_in[k] = 0;
    st->rdup_live[k] = 0;
    st->rattr_borrowed[k] = 0;
    st->rslot[k] = -1;
    st->rgen[k] = 0;
    st->rtpl[k] = -1;
    st->rtgen[k] = 0;

    const _PyJitIns *ins = &ir->ins[k];
    if (ins->op == _PyJIT_OP_trace_Const && ins->rep == _PyJIT_REP_WORD) {
        const void *tp = NULL;
        st->rf[k] = mj_dom_word_const_facts(ins->imm, &tp);
        mj_dom_set_rtp(st, (_PyJitRef)k, tp);
        if (st->rf[k] & _PyJIT_FACTS_UNCOUNTED) {
            st->runc[k] = 1;
        }
        return;
    }
    if (ins->op == _PyJIT_OP_val_None) {
        st->rf[k] = _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL) |
                    _PyJit_Facts[_PyJIT_FACT_OBJECT].implies;
        mj_dom_set_rtp(st, (_PyJitRef)k, &_PyNone_Type);
        st->runc[k] = 1;
        return;
    }
    if (mj_dom_step_tpl_op(st, k, ins)) {
        return;
    }
    int sl = -1;
    if (mj_is_cur_frame_slot_load(ir, ins, &sl) && sl < MJ_DOM_MAX_SLOTS) {
        st->rslot[k] = (int16_t)sl;
        st->rgen[k] = st->slot_gen[sl];
        uint64_t bit = 1ULL << sl;
        if (!(st->cur.slot_epoch_tentative & bit)) {
            if (st->cur.slot_is_int & bit) {
                st->rf[k] |= _PyJit_Facts[_PyJIT_FACT_INLINE_INT].implies;
                st->rtp[k] = &PyLong_Type;
                st->runc[k] = 1;
            }
            if (st->cur.slot_is_float & bit) {
                st->rf[k] |= _PyJit_Facts[_PyJIT_FACT_INLINE_FLOAT].implies;
                st->rtp[k] = &PyFloat_Type;
                st->runc[k] = 1;
            }
            if (st->cur.slot_is_obj & bit) {
                st->rf[k] |= _PyJit_Facts[_PyJIT_FACT_OBJECT].implies;
            }
            if (st->cur.slot_is_tagged_index & bit) {
                st->rf[k] |= _PyJit_Facts[_PyJIT_FACT_TAGGED_INDEX].implies;
                st->runc[k] = 1;
            }
            if (st->cur.slot_is_uncounted & bit) {
                st->runc[k] = 1;
            }
            const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(&st->cur, sl);
            if (so != NULL && so->exact_tp != NULL) {
                mj_dom_set_rtp(st, (_PyJitRef)k, so->exact_tp);
                const void *ign = NULL;
                st->rf[k] |= mj_dom_fact_implies(_PyJIT_FACT_EXACT, so->exact_tp, &ign);
            }
        }
        st->rfrom_in[k] = (st->in_slot_active & bit) != 0;
        return;
    }
    if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
        if (sl < MJ_DOM_MAX_SLOTS) {
            _PyJitRef val = _PyJitIR_Operands(ir, ins)[1];
            mj_dom_clear_slot(&st->cur, sl);
            mj_dom_init_clear_slot(&st->cur_init, sl);
            st->slot_gen[sl]++;
            st->slot_src[sl] = _PyJIT_NO_REF;
            st->in_slot_active &= ~(1ULL << sl);
            if (val < k) {
                st->slot_src[sl] = val;
                mj_dom_sync_slot_from_ref(&st->cur, sl, st->rf[val],
                                          st->runc[val], st->rtp[val]);
                if (st->rfrom_in[val]) {
                    st->in_slot_active |= (1ULL << sl);
                }
                if (!st->runc[val] && !(st->rf[val] & _PyJIT_FACTS_UNCOUNTED)) {
                    st->always_unc &= ~(1ULL << sl);
                }
                if (!(st->rf[val] & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT))) {
                    st->always_int &= ~(1ULL << sl);
                }
                if (!(st->rf[val] & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT))) {
                    st->always_flt &= ~(1ULL << sl);
                }
            }
            else {
                st->always_unc &= ~(1ULL << sl);
                st->always_int &= ~(1ULL << sl);
                st->always_flt &= ~(1ULL << sl);
            }
        }
        return;
    }
    if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1) {
        _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
        if (v < k) {
            st->rf[k] = st->rf[v];
            st->rtp[k] = st->rtp[v];
            st->runc[k] = st->runc[v];
            st->rfrom_in[k] = st->rfrom_in[v];
            st->rslot[k] = st->rslot[v];
            st->rgen[k] = st->rgen[v];
            st->rtpl[k] = st->rtpl[v];
            st->rtgen[k] = st->rtgen[v];
            if (st->runc[v] || (st->rf[v] & _PyJIT_FACTS_UNCOUNTED)) {
                if (rewrite) {
                    mj_replace_ref(b, (_PyJitRef)k, v);
                    mj_erase_ins(ir, k);
                    *changed = 1;
                    if (st->rfrom_in[v]) {
                        *used_in = 1;
                    }
                }
            }
            else {
                st->rdup_live[v] = 1;
                st->has_dup_live = 1;
            }
        }
        return;
    }
    if (ins->op == _PyJIT_OP_mem_Load64 && ins->nargs == 1 && ins->imm == 0) {
        _PyJitRef p = _PyJitIR_Operands(ir, ins)[0];
        if (p < k && ir->ins[p].op == _PyJIT_OP_obj_LoadField &&
            ir->ins[p].field == _PyJIT_FIELD_AttrEntry_class_value)
        {
            st->rattr_borrowed[k] = 1;
            st->has_attr_borrowed = 1;
        }
    }
    if (ins->op == _PyJIT_OP_val_FromObject && ins->nargs == 1) {
        _PyJitRef p = _PyJitIR_Operands(ir, ins)[0];
        if (p < k && st->rtp[p] != NULL) {
            const PyTypeObject *ptp = (const PyTypeObject *)st->rtp[p];
            if (ptp != &PyLong_Type && ptp != &PyFloat_Type) {
                st->rf[k] |= _PyJit_Facts[_PyJIT_FACT_OBJECT].implies;
                st->rtp[k] = st->rtp[p];
                const void *ign = NULL;
                st->rf[k] |= mj_dom_fact_implies(_PyJIT_FACT_EXACT, st->rtp[p], &ign);
            }
        }
        return;
    }
    if (ins->op == _PyJIT_OP_obj_InitField &&
        ins->field == _PyJIT_FIELD_Object_type && ins->nargs == 2) {
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        if (a[0] < k && a[1] < k && ir->ins[a[1]].op == _PyJIT_OP_trace_Const &&
            ir->ins[a[1]].imm != 0) {
            mj_dom_set_rtp(st, a[0], (const void *)(uintptr_t)ir->ins[a[1]].imm);
        }
    }
    if (ins->op == _PyJIT_OP_frame_MarkDeparture) {
        st->frame_departed = 1;
        return;
    }
    if (rewrite && mj_dom_try_fold_init_load(st, k, changed, used_in)) {
        return;
    }
    if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
        mj_dom_step_own_close(st, k, local_mask, rewrite, changed, used_in);
        if (ir->ins[k].op == _PyJIT_OP_own_Close &&
            !(st->frame_departed && (ir->ins[k].imm & _PyJIT_CLOSE_NODRAIN))) {
            /* Any surviving own.Close in a live frame (even with
             * _PyJIT_CLOSE_NODRAIN) must not be assumed to preserve local slot
             * type facts. */
            st->always_int &= ~local_mask;
            st->always_flt &= ~local_mask;
        }
        return;
    }
    if (ins->op == _PyJIT_OP_trace_Guard && ins->nargs == 1) {
        mj_dom_step_guard(st, k, rewrite, changed, used_in);
        return;
    }
    if (ins->op == _PyJIT_OP_val_UntagIndex && ins->nargs == 1) {
        _PyJitRef a = _PyJitIR_Operands(ir, ins)[0];
        if (a < k) {
            st->rf[a] |= _PyJit_Facts[_PyJIT_FACT_TAGGED_INDEX].implies;
            st->runc[a] = 1;
            int asl = mj_dom_ref_is_live_slot(st, a);
            if (asl >= 0) {
                mj_dom_sync_slot_from_ref(&st->cur, asl, st->rf[a], 1, NULL);
                st->in_slot_active &= ~(1ULL << asl);
            }
        }
        return;
    }

    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (rewrite && ins->op != _PyJIT_OP_trace_Const &&
        ins->own == _PyJIT_OWN_NONE && info->pure && info->ncases == 1)
    {
        if (mj_dom_try_simplify_ins(st, k, changed, used_in)) {
            return;
        }
        info = &_PyJit_Ops[ir->ins[k].op];
    }
    mj_dom_apply_result_ensures(st, k, &ir->ins[k], info);
    mj_dom_step_effects(st, k, &ir->ins[k], info, local_mask);
}

static int
mj_dom_emit_one_epoch_check(MJMethod *m, MJBlock *b, _PyJitIR *nir,
                            uint16_t epoch_slot, int32_t guard_target)
{
    int snap1 = _PyMethodJit_AddGuard(m, b, guard_target);
    int snap2 = _PyMethodJit_AddGuard(m, b, guard_target);
    if (snap1 < 0 || snap2 < 0) {
        return -1;
    }
    _PyJitRef dummy = 0;
    _PyJitIns ins_fr = {
        .op = _PyJIT_OP_trace_Frame, .rep = _PyJIT_REP_PTR,
        .nargs = 0, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef fr = _PyJitIR_Emit(nir, &ins_fr, &dummy);
    _PyJitIns ins_fl = {
        .op = _PyJIT_OP_obj_LoadField, .rep = _PyJIT_REP_I64,
        .nargs = 1, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_Frame_flags, .imm = -1,
    };
    _PyJitRef fl = _PyJitIR_Emit(nir, &ins_fl, &fr);
    _PyJitIns ins_mk = {
        .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_I64,
        .nargs = 0, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT, .imm = (int64_t)_PyFRAME_F_DISTURBED,
    };
    _PyJitRef mk = _PyJitIR_Emit(nir, &ins_mk, &dummy);
    _PyJitRef and_args[2] = {fl, mk};
    _PyJitIns ins_and = {
        .op = _PyJIT_OP_arith_And, .rep = _PyJIT_REP_I64,
        .nargs = 2, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef dbit = _PyJitIR_Emit(nir, &ins_and, and_args);
    _PyJitIns ins_z = {
        .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_I64,
        .nargs = 0, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT, .imm = 0,
    };
    _PyJitRef zero = _PyJitIR_Emit(nir, &ins_z, &dummy);
    _PyJitRef eq1_args[2] = {dbit, zero};
    _PyJitIns ins_eq1 = {
        .op = _PyJIT_OP_arith_Eq, .rep = _PyJIT_REP_BOOL,
        .nargs = 2, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef ok1 = _PyJitIR_Emit(nir, &ins_eq1, eq1_args);
    _PyJitIns ins_g1 = {
        .op = _PyJIT_OP_trace_Guard, .rep = _PyJIT_REP_NONE,
        .nargs = 1, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = (uint16_t)snap1,
        .field = _PyJIT_FIELD_COUNT,
    };
    (void)_PyJitIR_Emit(nir, &ins_g1, &ok1);

    _PyJitIns ins_ts = {
        .op = _PyJIT_OP_trace_Thread, .rep = _PyJIT_REP_PTR,
        .nargs = 0, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef ts = _PyJitIR_Emit(nir, &ins_ts, &dummy);
    _PyJitIns ins_ip = {
        .op = _PyJIT_OP_obj_LoadField, .rep = _PyJIT_REP_PTR,
        .nargs = 1, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_Thread_interp, .imm = -1,
    };
    _PyJitRef interp = _PyJitIR_Emit(nir, &ins_ip, &ts);
    _PyJitIns ins_ce = {
        .op = _PyJIT_OP_mem_Load64, .rep = _PyJIT_REP_I64,
        .nargs = 1, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
        .imm = (int64_t)offsetof(PyInterpreterState, types.type_epoch),
    };
    _PyJitRef cur_e = _PyJitIR_Emit(nir, &ins_ce, &interp);
    _PyJitIns ins_se = {
        .op = _PyJIT_OP_trace_TplLoad, .rep = _PyJIT_REP_I64,
        .nargs = 0, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT, .imm = (int64_t)epoch_slot,
    };
    _PyJitRef sav_e = _PyJitIR_Emit(nir, &ins_se, &dummy);
    _PyJitRef eq2_args[2] = {cur_e, sav_e};
    _PyJitIns ins_eq2 = {
        .op = _PyJIT_OP_arith_Eq, .rep = _PyJIT_REP_BOOL,
        .nargs = 2, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef ok2 = _PyJitIR_Emit(nir, &ins_eq2, eq2_args);
    _PyJitIns ins_g2 = {
        .op = _PyJIT_OP_trace_Guard, .rep = _PyJIT_REP_NONE,
        .nargs = 1, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = (uint16_t)snap2,
        .field = _PyJIT_FIELD_COUNT,
    };
    (void)_PyJitIR_Emit(nir, &ins_g2, &ok2);
    return nir->error ? -1 : 0;
}

static int
mj_dom_insert_epoch_checks(MJMethod *m, MJBlock *b, uint16_t epoch_slot,
                           const MJEpochCheck *checks, uint8_t nchecks)
{
    _PyJitIR *old_ir = b->ir;
    uint32_t old_n = old_ir->nins;
    _PyJitIR *nir = _PyJitIR_New(&m->zone, 0);
    _PyJitRef *map = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(_PyJitRef));
    if (nir == NULL || map == NULL) {
        return -1;
    }
    uint8_t ci = 0;
    for (uint32_t k = 0; k < old_n; k++) {
        if (ci < nchecks && checks[ci].k == k) {
            if (mj_dom_emit_one_epoch_check(m, b, nir, epoch_slot,
                                            checks[ci].guard_target) < 0) {
                return -1;
            }
            ci++;
        }
        const _PyJitIns *ins = &old_ir->ins[k];
        const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
        _PyJitRef na[_PyJIT_MAX_ARGS];
        for (int i = 0; i < ins->nargs && i < _PyJIT_MAX_ARGS; i++) {
            na[i] = (oa[i] < old_n) ? map[oa[i]] : oa[i];
        }
        _PyJitIns copy = *ins;
        if (copy.keeper < old_n) {
            copy.keeper = map[copy.keeper];
        }
        map[k] = _PyJitIR_Emit(nir, &copy, na);
        if (map[k] == _PyJIT_NO_REF || nir->error) {
            return -1;
        }
    }
    _PyJitRef *trefs[MJ_MAX_TERM_REFS];
    int nt = mj_block_term_refs(b, trefs);
    for (int i = 0; i < nt; i++) {
        if (*trefs[i] < old_n) {
            *trefs[i] = map[*trefs[i]];
        }
    }
    for (uint16_t idx = 0; idx < b->nclose_ips; idx++) {
        if (b->close_ips[idx].ins_idx < old_n) {
            b->close_ips[idx].ins_idx = (uint16_t)map[b->close_ips[idx].ins_idx];
        }
    }
    nir->snaps = old_ir->snaps;
    nir->nsnaps = old_ir->nsnaps;
    nir->snaps_cap = old_ir->snaps_cap;
    b->ir = nir;
    return 0;
}

static void
mj_dom_emit_save_epoch_be(MJBlockEmit *be, uint16_t epoch_slot)
{
    _PyJitRef ts = _PyMethodJit_BeThread(be);
    _PyJitRef interp = _PyMethodJit_BeLoadFieldCached(
        be, ts, _PyJIT_FIELD_Thread_interp, _PyJIT_REP_PTR, -1);
    _PyJitRef cur_e = _PyMethodJit_BeLoadAtOff(
        be, interp, (int64_t)offsetof(PyInterpreterState, types.type_epoch),
        _PyJIT_REP_I64);
    _PyMethodJit_BeStoreTpl(be, epoch_slot, cur_e);
}

static int
mj_dom_prepend_save_epoch(MJMethod *m, MJBlock *b, uint16_t epoch_slot)
{
    _PyJitIR *old_ir = b->ir;
    uint32_t old_n = old_ir->nins;
    if (old_n + 4u >= _PyJIT_MAX_INS) {
        return -1;
    }
    _PyJitIR *nir = _PyJitIR_New(&m->zone, 0);
    if (nir == NULL) {
        return -1;
    }
    _PyJitRef dummy = 0;
    _PyJitIns ins_ts = {
        .op = _PyJIT_OP_trace_Thread, .rep = _PyJIT_REP_PTR,
        .nargs = 0, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef ts = _PyJitIR_Emit(nir, &ins_ts, &dummy);
    _PyJitIns ins_ip = {
        .op = _PyJIT_OP_obj_LoadField, .rep = _PyJIT_REP_PTR,
        .nargs = 1, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_Thread_interp, .imm = -1,
    };
    _PyJitRef interp = _PyJitIR_Emit(nir, &ins_ip, &ts);
    _PyJitIns ins_ce = {
        .op = _PyJIT_OP_mem_Load64, .rep = _PyJIT_REP_I64,
        .nargs = 1, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
        .imm = (int64_t)offsetof(PyInterpreterState, types.type_epoch),
    };
    _PyJitRef cur_e = _PyJitIR_Emit(nir, &ins_ce, &interp);
    _PyJitIns ins_st = {
        .op = _PyJIT_OP_trace_TplStore, .rep = _PyJIT_REP_NONE,
        .nargs = 1, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT, .imm = (int64_t)epoch_slot,
    };
    (void)_PyJitIR_Emit(nir, &ins_st, &cur_e);
    if (nir->error) {
        return -1;
    }
    const uint32_t shift = nir->nins;
    for (uint32_t k = 0; k < old_n; k++) {
        const _PyJitIns *ins = &old_ir->ins[k];
        const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
        _PyJitRef na[_PyJIT_MAX_ARGS];
        for (int i = 0; i < ins->nargs && i < _PyJIT_MAX_ARGS; i++) {
            na[i] = (oa[i] < old_n) ? (_PyJitRef)(oa[i] + shift) : oa[i];
        }
        _PyJitIns copy = *ins;
        if (copy.keeper < old_n) {
            copy.keeper = (_PyJitRef)(copy.keeper + shift);
        }
        if (_PyJitIR_Emit(nir, &copy, na) == _PyJIT_NO_REF || nir->error) {
            return -1;
        }
    }
    _PyJitRef *trefs[MJ_MAX_TERM_REFS];
    int nt = mj_block_term_refs(b, trefs);
    for (int i = 0; i < nt; i++) {
        if (*trefs[i] < old_n) {
            *trefs[i] = (_PyJitRef)(*trefs[i] + shift);
        }
    }
    for (uint16_t idx = 0; idx < b->nclose_ips; idx++) {
        if (b->close_ips[idx].ins_idx < old_n) {
            b->close_ips[idx].ins_idx = (uint16_t)(b->close_ips[idx].ins_idx + shift);
        }
    }
    nir->snaps = old_ir->snaps;
    nir->nsnaps = old_ir->nsnaps;
    nir->snaps_cap = old_ir->snaps_cap;
    b->ir = nir;
    return 0;
}

static void
mj_dom_apply_term_effects(MJDomBlockState *st, const MJBlock *b,
                          uint64_t ro_slots, uint64_t local_mask)
{
    if (b->term == MJ_TERM_CASES) {
        for (int ci = 0; ci < b->u.cases.ncases; ci++) {
            int16_t ps = b->u.cases.payload_slot[ci];
            if (ps >= 0 && ps < 64) {
                uint64_t tmask = ~(1ULL << ps);
                st->cur.tpl_is_int &= tmask;
                st->cur.tpl_is_float &= tmask;
                st->cur.tpl_is_uncounted &= tmask;
            }
            int16_t ss = b->u.cases.second_slot[ci];
            if (ss >= 0 && ss < 64) {
                uint64_t tmask = ~(1ULL << ss);
                st->cur.tpl_is_int &= tmask;
                st->cur.tpl_is_float &= tmask;
                st->cur.tpl_is_uncounted &= tmask;
            }
        }
        int writes_slots = b->u.cases.drain_after ||
                           mj_call_may_write_slots(b->u.cases.call_op);
        uint8_t cheff = b->u.cases.drain_after
            ? MJ_HEAP_ALL
            : _PyMethodOpt_CallHeapEffects(b->u.cases.call_op);
        int is_direct = mj_call_writes_slots_directly(b->u.cases.call_op);
        if (writes_slots && !is_direct && ro_slots != 0 &&
            (cheff & MJ_HEAP_PYTHON) != 0)
        {
            mj_dom_mark_call_tentative(&st->cur, ro_slots, local_mask, cheff);
            st->always_unc &= ~local_mask;
            st->always_int &= ~local_mask;
            st->always_flt &= ~local_mask;
        }
        else {
            if (writes_slots) {
                uint64_t cmask = is_direct ? ~0ULL : local_mask;
                mj_dom_clear_slots_mask(&st->cur, cmask);
                mj_dom_init_clear_slots_mask(&st->cur_init, cmask);
                st->always_unc &= ~cmask;
                st->always_int &= ~cmask;
                st->always_flt &= ~cmask;
            }
            if (cheff != MJ_HEAP_NONE) {
                mj_dom_clear_heap(&st->cur, cheff);
            }
        }
        if (writes_slots && !is_direct && ro_slots != 0 &&
            (cheff & MJ_HEAP_PYTHON) != 0)
        {
            mj_dom_init_clear_slots_mask(&st->cur_init, local_mask);
        }
    }
    else if (b->term == MJ_TERM_SPEND_ARGS || b->term == MJ_TERM_ALLOC_INIT) {
        if (b->term == MJ_TERM_ALLOC_INIT) {
            int16_t rs = b->u.alloc_init.result_slot;
            if (rs >= 0 && rs < 64) {
                uint64_t tmask = ~(1ULL << rs);
                st->cur.tpl_is_int &= tmask;
                st->cur.tpl_is_float &= tmask;
                st->cur.tpl_is_uncounted &= tmask;
            }
        }
        if (ro_slots != 0) {
            mj_dom_mark_call_tentative(&st->cur, ro_slots, ~0ULL, MJ_HEAP_ALL);
        }
        else {
            mj_dom_clear_slots_mask(&st->cur, ~0ULL);
            mj_dom_clear_heap(&st->cur, MJ_HEAP_ALL);
        }
        mj_dom_init_clear_slots_mask(&st->cur_init, ~0ULL);
        st->always_unc = 0;
        st->always_int = 0;
        st->always_flt = 0;
    }
    else if (b->term == MJ_TERM_TAKE_ARGS) {
        mj_dom_clear_slots_mask(&st->cur, ~0ULL);
        mj_dom_init_clear_slots_mask(&st->cur_init, ~0ULL);
        st->always_unc = 0;
        st->always_int = 0;
        st->always_flt = 0;
    }
}

static int
mj_dom_transfer_block_ex(MJMethod *m, MJBlock *b, const MJDomFacts *in_f,
                         MJDomFacts *out_f, int rewrite, int *out_used_in,
                         uint64_t ro_slots, int16_t *epoch_slot_io,
                         const MJDomInitSet *in_init, MJDomInitSet *out_init,
                         MJDomBranchOut *br_out)
{
    _PyJitIR *ir = b->ir;
    uint32_t nins = ir->nins;
    MJDomBlockState st;
    mj_dom_init_home_srcs(&st);
    st.m = m;
    st.b = b;
    st.in_f = in_f;
    st.cur = *in_f;
    st.use_init = (in_init != NULL || out_init != NULL) ? 1 : 0;
    if (in_init != NULL) {
        st.cur_init = *in_init;
        st.cur_init.from_in_mask = (in_init->n > 0)
            ? (uint16_t)((1u << in_init->n) - 1u) : 0;
    }
    else {
        st.cur_init = (MJDomInitSet){0};
    }
    st.frame_departed = 0;
    st.ro_slots = ro_slots;
    st.epoch_slot_io = epoch_slot_io;
    st.nepoch_checks = 0;
    st.in_slot_active = in_f->slot_is_int | in_f->slot_is_float |
                        in_f->slot_is_obj | in_f->slot_is_tagged_index |
                        in_f->slot_is_uncounted;
    for (uint8_t i = 0; i < in_f->nobj; i++) {
        if (in_f->obj[i].slot >= 0 && in_f->obj[i].slot < MJ_DOM_MAX_SLOTS) {
            st.in_slot_active |= (1ULL << in_f->obj[i].slot);
        }
    }
    st.in_gchk = in_f->globals_checked;
    st.in_bchk = in_f->builtins_checked;
    st.in_gval = in_f->globals_valid_ok;
    st.in_bval = in_f->builtins_valid_ok;
    st.has_mutable_rtp = 0;
    st.has_dup_live = 0;
    st.has_attr_borrowed = 0;
    st.always_unc = in_f->slot_is_uncounted;
    st.always_int = in_f->slot_is_int;
    st.always_flt = in_f->slot_is_float;
    st.in_tpl_active = in_f->tpl_is_int | in_f->tpl_is_float | in_f->tpl_is_uncounted;

    _PyJitFactSet rf_stack[256];
    const void *rtp_stack[256];
    uint8_t runc_stack[256];
    uint8_t rfrom_stack[256];
    uint8_t rdup_stack[256];
    uint8_t rattr_stack[256];
    int16_t rslot_stack[256];
    uint16_t rgen_stack[256];
    int16_t rtpl_stack[256];
    uint16_t rtgen_stack[256];
    if (nins <= 256) {
        st.rf = rf_stack;
        st.rtp = rtp_stack;
        st.runc = runc_stack;
        st.rfrom_in = rfrom_stack;
        st.rdup_live = rdup_stack;
        st.rattr_borrowed = rattr_stack;
        st.rslot = rslot_stack;
        st.rgen = rgen_stack;
        st.rtpl = rtpl_stack;
        st.rtgen = rtgen_stack;
    }
    else {
        st.rf = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(_PyJitFactSet));
        st.rtp = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(const void *));
        st.runc = _PyJitZone_Alloc(&m->zone, (size_t)nins);
        st.rfrom_in = _PyJitZone_Alloc(&m->zone, (size_t)nins);
        st.rdup_live = _PyJitZone_Alloc(&m->zone, (size_t)nins);
        st.rattr_borrowed = _PyJitZone_Alloc(&m->zone, (size_t)nins);
        st.rslot = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(int16_t));
        st.rgen = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(uint16_t));
        st.rtpl = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(int16_t));
        st.rtgen = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(uint16_t));
        if (st.rf == NULL || st.rtp == NULL || st.runc == NULL ||
            st.rfrom_in == NULL || st.rdup_live == NULL ||
            st.rattr_borrowed == NULL || st.rslot == NULL || st.rgen == NULL ||
            st.rtpl == NULL || st.rtgen == NULL) {
            *out_f = (MJDomFacts){0};
            if (br_out != NULL) {
                br_out->has_true = 0;
                br_out->has_false = 0;
            }
            return 0;
        }
    }

    int changed = 0;
    int used_in = 0;
    int nfixed = (m->code != NULL) ? _PyCode_IRFixed(m->code) : MJ_DOM_MAX_SLOTS;
    uint64_t local_mask = (nfixed >= MJ_DOM_MAX_SLOTS) ? ~0ULL
                        : (nfixed <= 0 ? 0ULL : ((1ULL << nfixed) - 1ULL));
    for (uint32_t k = 0; k < nins; k++) {
        mj_dom_step_ins(&st, k, local_mask, rewrite, &changed, &used_in);
    }

    if (rewrite && st.nepoch_checks > 0 && epoch_slot_io != NULL &&
        *epoch_slot_io >= 0)
    {
        if (mj_dom_insert_epoch_checks(m, b, (uint16_t)(*epoch_slot_io),
                                       st.epoch_checks, st.nepoch_checks) < 0)
        {
            m->failed = 1;
            *out_f = (MJDomFacts){0};
            return 0;
        }
        ir = b->ir;
        nins = ir->nins;
    }
    else if (rewrite && b->term == MJ_TERM_BRANCH && b->u.branch.cond < nins) {
        int from_in = 0;
        if (mj_dom_cond_proven_true(&st, b->u.branch.cond, &from_in)) {
            _PyMethodOpt_BlockSetTermJump(m, (int32_t)b->id, b->succ[0]);
            changed = 1;
            if (from_in) {
                used_in = 1;
            }
        }
        else if (mj_dom_cond_proven_false(&st, b->u.branch.cond, &from_in)) {
            _PyMethodOpt_BlockSetTermJump(m, (int32_t)b->id, b->succ[1]);
            changed = 1;
            if (from_in) {
                used_in = 1;
            }
        }
    }

    mj_dom_apply_term_effects(&st, b, ro_slots, local_mask);

    if (rewrite) {
        b->always_uncounted_slots = st.always_unc & st.cur.slot_is_uncounted;
        b->always_int_slots = st.always_int & st.cur.slot_is_int;
        b->always_float_slots = st.always_flt & st.cur.slot_is_float;
    }
    *out_f = st.cur;
    if (out_init != NULL) {
        *out_init = st.cur_init;
        out_init->from_in_mask = 0;
    }
    if (br_out != NULL) {
        br_out->has_true = 0;
        br_out->has_false = 0;
        if (b->term == MJ_TERM_BRANCH && b->u.branch.cond < nins &&
            b->succ[0] >= 0 && b->succ[1] >= 0 && b->succ[0] != b->succ[1])
        {
            MJDomFacts base_cur = st.cur;
            MJDomInitSet base_init = st.cur_init;
            /* Evaluate false edge first so st.rf/st.rtp remain unmutated. */
            mj_dom_record_cond_facts(&st, b->u.branch.cond, 0, 1);
            if (!mj_dom_facts_equal(&st.cur, &base_cur) ||
                (st.use_init && !mj_dom_init_equal(&st.cur_init, &base_init)))
            {
                br_out->has_false = 1;
                br_out->f_false = st.cur;
                br_out->init_false = st.cur_init;
                br_out->init_false.from_in_mask = 0;
            }
            st.cur = base_cur;
            st.cur_init = base_init;
            mj_dom_record_cond_facts(&st, b->u.branch.cond, 1, 1);
            if (!mj_dom_facts_equal(&st.cur, &base_cur) ||
                (st.use_init && !mj_dom_init_equal(&st.cur_init, &base_init)))
            {
                br_out->has_true = 1;
                br_out->f_true = st.cur;
                br_out->init_true = st.cur_init;
                br_out->init_true.from_in_mask = 0;
            }
        }
    }
    if (out_used_in != NULL) {
        *out_used_in = used_in;
    }
    return changed;
}

int
_PyMethodOpt_DomTransferBlock(MJMethod *m, MJBlock *b, const MJDomFacts *in_f,
                              MJDomFacts *out_f, int rewrite, int *out_used_in)
{
    return mj_dom_transfer_block_ex(m, b, in_f, out_f, rewrite, out_used_in,
                                    0, NULL, NULL, NULL, NULL);
}

int
_PyMethodOpt_DomFactsEmpty(const MJDomFacts *f)
{
    return f->slot_is_int == 0 && f->slot_is_float == 0 &&
           f->slot_is_obj == 0 && f->slot_is_tagged_index == 0 &&
           f->slot_is_uncounted == 0 &&
           !f->globals_checked && !f->builtins_checked &&
           !f->globals_valid_ok && !f->builtins_valid_ok &&
           f->nobj == 0;
}

/* Keep only facts that an external entry guard adapter (ext_H) can check. */
void
_PyMethodOpt_DomFilterGuardableFacts(MJDomFacts *f)
{
    uint64_t guardable_unc = f->slot_is_int | f->slot_is_float |
                             f->slot_is_tagged_index;
    uint8_t out = 0;
    for (uint8_t i = 0; i < f->nobj; i++) {
        MJSlotObjFact o = f->obj[i];
        if (o.exact_tp != NULL &&
            (((const PyTypeObject *)o.exact_tp)->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
            o.exact_tp = NULL;
        }
        /* Inline ints/floats are not pointer-space objects, so exact_tp ==
         * PyLong_Type / PyFloat_Type cannot be guarded via val.IsObject unless
         * slot_is_obj is proven (slot_is_int/slot_is_float are guarded via
         * BothInlineInt/BothInlineFloat directly). */
        if ((o.exact_tp == (const void *)&PyLong_Type ||
             o.exact_tp == (const void *)&PyFloat_Type) &&
            (o.slot < 0 || o.slot >= MJ_DOM_MAX_SLOTS ||
             !(f->slot_is_obj & (1ULL << o.slot)))) {
            o.exact_tp = NULL;
        }
        if (o.exact_tp == (const void *)&_PyNone_Type ||
            o.exact_tp == (const void *)&PyBool_Type) {
            if (o.slot >= 0 && o.slot < MJ_DOM_MAX_SLOTS) {
                guardable_unc |= (1ULL << o.slot);
            }
        }
        if (o.shape != 0 && o.exact_tp == NULL && o.type_ver == 0) {
            o.shape = 0;
        }
        if (o.exact_tp != NULL || o.type_ver != 0 || o.shape != 0) {
            f->obj[out++] = o;
        }
    }
    f->nobj = out;
    f->slot_is_uncounted &= guardable_unc;
    uint64_t live_obj = f->slot_is_obj;
    for (uint8_t i = 0; i < f->nobj; i++) {
        if (f->obj[i].slot >= 0 && f->obj[i].slot < MJ_DOM_MAX_SLOTS) {
            live_obj |= (1ULL << f->obj[i].slot);
        }
    }
    f->slot_epoch_tentative &= live_obj;
}

/* Emit guards for all facts in *f into *be, bailing to bail_bid on miss. */
int
_PyMethodOpt_DomEmitFactGuards(MJBlockEmit *be, const MJDomFacts *f, int32_t bail_bid)
{
    MJMethod *m = be->m;
    _PyJitRef frame = _PyMethodJit_BeFrame(be);

    if (f->globals_checked && m->compile_globals != NULL) {
        _PyJitRef fn = _PyMethodJit_BeLoadFieldCached(
            be, frame, _PyJIT_FIELD_Frame_funcobj, _PyJIT_REP_PTR, -1);
        _PyJitRef g = _PyMethodJit_BeLoadFieldCached(
            be, fn, _PyJIT_FIELD_Function_globals, _PyJIT_REP_PTR, -1);
        _PyJitRef want = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)m->compile_globals);
        _PyJitRef ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, g, want);
        if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
            return -1;
        }
    }
    if (f->builtins_checked && m->compile_builtins != NULL) {
        _PyJitRef fn = _PyMethodJit_BeLoadFieldCached(
            be, frame, _PyJIT_FIELD_Frame_funcobj, _PyJIT_REP_PTR, -1);
        _PyJitRef b = _PyMethodJit_BeLoadFieldCached(
            be, fn, _PyJIT_FIELD_Function_builtins, _PyJIT_REP_PTR, -1);
        _PyJitRef want = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)m->compile_builtins);
        _PyJitRef ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, b, want);
        if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
            return -1;
        }
    }
    if (f->globals_valid_ok && m->globals_cell != NULL) {
        _PyJitRef p = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->globals_cell->valid);
        _PyJitRef v = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_mem_Load8, _PyJIT_REP_I64, _PyJIT_FIELD_COUNT, 0, &p, 1);
        _PyJitRef ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, v,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
        if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
            return -1;
        }
    }
    if (f->builtins_valid_ok && m->builtins_cell != NULL) {
        _PyJitRef p = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->builtins_cell->valid);
        _PyJitRef v = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_mem_Load8, _PyJIT_REP_I64, _PyJIT_FIELD_COUNT, 0, &p, 1);
        _PyJitRef ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, v,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
        if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
            return -1;
        }
    }

    uint64_t all_slots = f->slot_is_int | f->slot_is_float | f->slot_is_obj |
                         f->slot_is_tagged_index;
    for (uint8_t i = 0; i < f->nobj; i++) {
        if (f->obj[i].slot >= 0 && f->obj[i].slot < MJ_DOM_MAX_SLOTS) {
            all_slots |= (1ULL << f->obj[i].slot);
        }
    }
    while (all_slots != 0) {
        int sl = __builtin_ctzll(all_slots);
        all_slots &= all_slots - 1;
        uint64_t bit = 1ULL << sl;
        _PyJitRef v = _PyMethodJit_BeLoadHome(be, sl);
        if (f->slot_is_int & bit) {
            _PyJitRef ok = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, v, v);
            if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
                return -1;
            }
            continue;
        }
        if (f->slot_is_float & bit) {
            _PyJitRef ok = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_val_BothInlineFloat, _PyJIT_REP_BOOL, v, v);
            if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
                return -1;
            }
            continue;
        }
        if (f->slot_is_tagged_index & bit) {
            _PyJitRef ok = _PyMethodJit_BeEmitUnary(
                be, _PyJIT_OP_val_IsTaggedIndex, _PyJIT_REP_BOOL, v);
            if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
                return -1;
            }
            continue;
        }
        const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(f, sl);
        int need_obj = ((f->slot_is_obj & bit) != 0) ||
                       (so != NULL && (so->exact_tp != NULL ||
                                       so->type_ver != 0 || so->shape != 0));
        if (need_obj) {
            _PyJitRef is_o = _PyMethodJit_BeEmitUnary(
                be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, v);
            if (_PyMethodJit_BeEmitGuard(be, is_o, bail_bid) < 0) {
                return -1;
            }
            if (so != NULL && (so->exact_tp != NULL || so->type_ver != 0 || so->shape != 0)) {
                _PyJitRef obj = _PyMethodJit_BeEmitUnary(
                    be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, v);
                _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
                    be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
                if (so->exact_tp != NULL) {
                    _PyJitRef want = _PyMethodJit_BeConst(
                        be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)so->exact_tp);
                    _PyJitRef ok = _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, tp, want);
                    if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
                        return -1;
                    }
                }
                if (so->type_ver != 0) {
                    _PyJitRef tv = _PyMethodJit_BeLoadFieldCached(
                        be, tp, _PyJIT_FIELD_Type_version, _PyJIT_REP_I64, -1);
                    _PyJitRef want = _PyMethodJit_BeConst(
                        be, _PyJIT_REP_I64, (int64_t)so->type_ver);
                    _PyJitRef ok = _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, tv, want);
                    if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
                        return -1;
                    }
                }
                if (so->shape != 0) {
                    _PyJitRef bsize = _PyMethodJit_BeLoadFieldCached(
                        be, tp, _PyJIT_FIELD_Type_basicsize, _PyJIT_REP_SIZE, -1);
                    _PyJitRef iv = _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, obj, bsize);
                    _PyJitRef sh = _PyMethodJit_BeLoadFieldCached(
                        be, iv, _PyJIT_FIELD_InlineValues_shape, _PyJIT_REP_I64, -1);
                    _PyJitRef want = _PyMethodJit_BeConst(
                        be, _PyJIT_REP_I64, (int64_t)so->shape);
                    _PyJitRef ok = _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, sh, want);
                    if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
                        return -1;
                    }
                }
            }
        }
    }
    return 0;
}

/* Emit a cold external-entry guard adapter for a specialized Jump.Warm loop
 * header H: checks in_f[H] (exiting to interpreter on miss) and jumps to H.
 * Internal preheader/backedge jumps still target H directly with zero cost. */
static int32_t
mj_dom_emit_hdr_ext_adapter(MJMethod *m, uint32_t h_bid, const MJDomFacts *f)
{
    int32_t py_word = m->blocks[h_bid].py_word;
    if (py_word < 0 || (uint32_t)py_word >= m->nwords) {
        return -1;
    }
    int32_t interp_bid = _PyMethodJit_GetInterpretBlock(m, (uint32_t)py_word);
    int32_t ext_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (interp_bid < 0 || ext_bid < 0) {
        return -1;
    }
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, ext_bid, (uint32_t)py_word, MJ_FRAME_LIVE, NULL);
    if (_PyMethodOpt_DomEmitFactGuards(&be, f, interp_bid) < 0) {
        return -1;
    }
    uint64_t guarded_unc = f->slot_is_int | f->slot_is_float |
                           f->slot_is_tagged_index;
    for (uint8_t i = 0; i < f->nobj; i++) {
        if ((f->obj[i].exact_tp == (const void *)&_PyNone_Type ||
             f->obj[i].exact_tp == (const void *)&PyBool_Type) &&
            f->obj[i].slot >= 0 && f->obj[i].slot < MJ_DOM_MAX_SLOTS)
        {
            guarded_unc |= (1ULL << f->obj[i].slot);
        }
    }
    uint64_t extra_unc = f->slot_is_uncounted & ~guarded_unc;
    while (extra_unc != 0) {
        int sl = __builtin_ctzll(extra_unc);
        extra_unc &= extra_unc - 1ULL;
        if (m->blocks[ext_bid].ir->nins + 16u >= _PyJIT_MAX_INS ||
            m->blocks[ext_bid].nguards + 2u >= MJ_MAX_BLOCK_GUARDS)
        {
            return -1;
        }
        if (_PyMethodJit_BeEmitSlotNoObjectCloseGuard(&be, sl, interp_bid) < 0) {
            return -1;
        }
    }
    if (m->epoch_tpl_slot_plus1 != 0) {
        mj_dom_emit_save_epoch_be(&be, (uint16_t)(m->epoch_tpl_slot_plus1 - 1u));
    }
    m->blocks[ext_bid].term = MJ_TERM_JUMP;
    m->blocks[ext_bid].succ[0] = (int32_t)h_bid;
    return m->failed ? -1 : ext_bid;
}

typedef struct {
    uint32_t call_bi;
    uint32_t ret_bi;
} MJFcEdge;

typedef struct {
    MJFcEdge *edges;
    uint32_t nedges;
    uint8_t *is_fc_ret;
    int has_fc_ret;
} MJFcMap;

static void
mj_dom_collect_fc_edges(const MJMethod *m, const MJDomTree *dt,
                        MJFcMap *fc)
{
    memset(fc, 0, sizeof(*fc));
    uint32_t nb = dt->nb;
    uint32_t count = 0;
    int any_cand = 0;
    for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
        uint32_t bi = dt->rpo_order[ri];
        const MJBlock *b = &m->blocks[bi];
        if (b->term == MJ_TERM_EXIT_DISPATCH && b->u.dispatch.fast_call &&
            !b->u.dispatch.tail_tuple2 && !b->is_cold) {
            count++;
            any_cand = 1;
        }
        if (dt->is_must_ext[bi] && !b->is_cold && b->py_word > 0 &&
            !dt->is_jw_hdr[bi] && !dt->is_cold_rejoin[bi]) {
            any_cand = 1;
        }
    }
    if (!any_cand) {
        return;
    }
    if (count > 0) {
        fc->edges = _PyJitZone_Alloc(&((MJMethod *)m)->zone,
                                     (size_t)count * sizeof(MJFcEdge));
        if (fc->edges == NULL) {
            return;
        }
    }
    fc->is_fc_ret = _PyJitZone_Alloc(&((MJMethod *)m)->zone, (size_t)nb);
    uint8_t *disallowed = _PyJitZone_Alloc(&((MJMethod *)m)->zone, (size_t)nb);
    if (fc->is_fc_ret == NULL || disallowed == NULL) {
        fc->edges = NULL;
        fc->is_fc_ret = NULL;
        return;
    }
    memset(fc->is_fc_ret, 0, (size_t)nb);
    memset(disallowed, 0, (size_t)nb);
    /* Disallow blocks targeted by guards, Resume.Poll, or exc handlers. */
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!dt->reach[bi]) {
            continue;
        }
        const MJBlock *b = &m->blocks[bi];
        for (uint16_t g = 0; g < b->nguards; g++) {
            int32_t gt = b->guard_targets[g];
            if (gt >= 0 && (uint32_t)gt < nb) {
                disallowed[gt] = 1;
            }
        }
    }
    int prev_is_resume = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head) {
            continue;
        }
        int32_t eb = m->winfo[w].entry_block;
        if (eb >= 0 && (uint32_t)eb < nb &&
            (w == 0 || prev_is_resume || m->winfo[w].is_exc_handler ||
             m->winfo[w].tuple2_ret_w != UINT32_MAX ||
             m->winfo[w].is_tuple2_const_ret ||
             m->winfo[w].is_tuple2_unpack_ret)) {
            disallowed[eb] = 1;
        }
        prev_is_resume = (_PyIR_HandlerFamily[m->winfo[w].handler] == IR_FAMILY_Resume);
    }
    for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
        uint32_t bi = dt->rpo_order[ri];
        const MJBlock *b = &m->blocks[bi];
        if (b->term == MJ_TERM_EXIT_DISPATCH && b->u.dispatch.fast_call &&
            !b->u.dispatch.tail_tuple2 && !b->is_cold) {
            uint32_t rw = b->u.dispatch.ret_w;
            if (rw == 0 || rw >= m->nwords || !m->winfo[rw].is_head ||
                !m->winfo[rw].lowered) {
                continue;
            }
            int32_t rb = m->winfo[rw].entry_block;
            if (rb < 0 || (uint32_t)rb >= nb || m->blocks[rb].is_cold ||
                m->blocks[rb].py_word != (int32_t)rw ||
                !dt->is_must_ext[rb] || dt->is_jw_hdr[rb] ||
                dt->is_cold_rejoin[rb] || disallowed[rb]) {
                continue;
            }
            fc->edges[fc->nedges++] = (MJFcEdge){ .call_bi = bi, .ret_bi = (uint32_t)rb };
            fc->is_fc_ret[rb] = 1;
            fc->has_fc_ret = 1;
            continue;
        }
        /* Also catch call-return blocks whose hot predecessor was inlined
         * (so the hot path jumps directly to bi, while cold slow-path calls
         * return via winfo[py_word].entry_block = ext_bi). */
        if (dt->is_must_ext[bi] && !b->is_cold && b->py_word > 0 &&
            (uint32_t)b->py_word < m->nwords &&
            m->winfo[b->py_word].entry_block == (int32_t)bi &&
            !dt->is_jw_hdr[bi] && !dt->is_cold_rejoin[bi] && !disallowed[bi])
        {
            for (uint32_t pi = dt->pred_off[bi]; pi < dt->pred_off[bi + 1]; pi++) {
                uint32_t p = dt->pred_edges[pi];
                if (p != dt->root && p < nb && !m->blocks[p].is_cold) {
                    fc->is_fc_ret[bi] = 1;
                    fc->has_fc_ret = 1;
                    break;
                }
            }
        }
    }
}

static int
mj_dom_install_ext_adapter(MJMethod *m, uint32_t nb, uint32_t u,
                           const MJDomTree *dt, const MJDomFacts *in_u,
                           const int32_t *licm_ph_of_hdr, uint32_t licm_ph_len,
                           const MJFcMap *fc, int is_fc_r, uint8_t *fc_has_ext)
{
    if (m->blocks[u].py_word < 0) {
        return 0;
    }
    int changed = 0;
    if (!m->blocks[u].no_ext_entry) {
        m->blocks[u].no_ext_entry = 1;
        changed = 1;
    }
    int32_t ph = (licm_ph_of_hdr != NULL && u < licm_ph_len)
        ? licm_ph_of_hdr[u] : -1;
    int32_t cur_eb = m->winfo[m->blocks[u].py_word].entry_block;
    if (!(dt->is_jw_hdr[u] || is_fc_r) ||
        (cur_eb != (int32_t)u && (ph < 0 || cur_eb != ph))) {
        return changed;
    }
    int32_t ext_bid = mj_dom_emit_hdr_ext_adapter(m, u, in_u);
    if (ext_bid < 0) {
        return changed;
    }
    if (ph >= 0) {
        m->blocks[ext_bid].succ[0] = ph;
    }
    m->winfo[m->blocks[u].py_word].entry_block = ext_bid;
    _PyMethodOpt_RedirectColdEdgesTo(m, nb, (int32_t)u, ext_bid);
    if (ph >= 0) {
        _PyMethodOpt_RedirectColdEdgesTo(m, nb, ph, ext_bid);
    }
    if (is_fc_r) {
        if (fc_has_ext != NULL) {
            fc_has_ext[u] = 1;
        }
        for (uint32_t fi = 0; fi < fc->nedges; fi++) {
            if (fc->edges[fi].ret_bi == u) {
                _PyMethodOpt_BlockSetDispatchRet1(m, fc->edges[fi].call_bi,
                                                  (int32_t)u);
            }
        }
    }
    return 1;
}

static int
mj_dom_mark_no_ext_entries(MJMethod *m, const MJDomTree *dt,
                           const MJDomFacts *in_f,
                           const MJDomInitSet *init_in,
                           const uint8_t *used_cross,
                           const int32_t *licm_ph_of_hdr, uint32_t licm_ph_len,
                           const MJFcMap *fc, uint8_t *fc_has_ext)
{
    uint32_t nb = dt->nb;
    uint8_t *vis = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint32_t *q = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    if (vis == NULL || q == NULL) {
        return 0;
    }
    memset(vis, 0, (size_t)nb);
    uint32_t qh = 0, qt = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        int is_fc_r = (fc != NULL && fc->is_fc_ret != NULL && fc->is_fc_ret[bi]);
        int rejoin_ok = !dt->is_cold_rejoin[bi] ||
            (dt->cold_rejoin_safe != NULL && dt->cold_rejoin_safe[bi]);
        int has_in = !_PyMethodOpt_DomFactsEmpty(&in_f[bi]) ||
                     (init_in != NULL && init_in[bi].n != 0);
        if (used_cross[bi] && (!dt->is_must_ext[bi] || is_fc_r) && rejoin_ok &&
            has_in) {
            vis[bi] = 1;
            q[qt++] = bi;
        }
    }
    int added_blocks = 0;
    while (qh < qt) {
        uint32_t u = q[qh++];
        int is_fc_r = (fc != NULL && fc->is_fc_ret != NULL && fc->is_fc_ret[u]);
        if (mj_dom_install_ext_adapter(m, nb, u, dt, &in_f[u],
                                       licm_ph_of_hdr, licm_ph_len,
                                       fc, is_fc_r, fc_has_ext)) {
            added_blocks = 1;
        }
        if (is_fc_r) {
            for (uint32_t fi = 0; fi < fc->nedges; fi++) {
                if (fc->edges[fi].ret_bi == u) {
                    uint32_t p = fc->edges[fi].call_bi;
                    int p_fc = (fc->is_fc_ret[p] != 0);
                    int p_has = !_PyMethodOpt_DomFactsEmpty(&in_f[p]) ||
                                (init_in != NULL && init_in[p].n != 0);
                    if (p < nb && !vis[p] && (!dt->is_must_ext[p] || p_fc) &&
                        p_has) {
                        vis[p] = 1;
                        q[qt++] = p;
                    }
                }
            }
        }
        for (uint32_t pi = dt->pred_off[u]; pi < dt->pred_off[u + 1]; pi++) {
            uint32_t p = dt->pred_edges[pi];
            int p_fc = (fc != NULL && fc->is_fc_ret != NULL && p < nb && fc->is_fc_ret[p]);
            int p_ok = (p < nb && !m->blocks[p].is_cold) &&
                (!dt->is_cold_rejoin[p] ||
                 (dt->cold_rejoin_safe != NULL && dt->cold_rejoin_safe[p]));
            int p_has = (p < nb) &&
                (!_PyMethodOpt_DomFactsEmpty(&in_f[p]) ||
                 (init_in != NULL && init_in[p].n != 0));
            if (p_ok && !vis[p] && (!dt->is_must_ext[p] || p_fc) && p_has) {
                vis[p] = 1;
                q[qt++] = p;
            }
        }
        if (dt->is_cold_rejoin[u] && dt->cold_rejoin_safe != NULL &&
            dt->cold_rejoin_safe[u]) {
            int32_t d = (dt->cold_rejoin_dom != NULL)
                ? dt->cold_rejoin_dom[u] : dt->idom[u];
            int d_fc = (fc != NULL && fc->is_fc_ret != NULL && d >= 0 &&
                        (uint32_t)d < nb && fc->is_fc_ret[d]);
            int d_has = (d >= 0 && (uint32_t)d < nb) &&
                (!_PyMethodOpt_DomFactsEmpty(&in_f[d]) ||
                 (init_in != NULL && init_in[d].n != 0));
            if (d >= 0 && (uint32_t)d < nb && !vis[d] &&
                (!dt->is_must_ext[d] || d_fc) &&
                (!dt->is_cold_rejoin[d] || dt->cold_rejoin_safe[d]) &&
                d_has) {
                vis[d] = 1;
                q[qt++] = (uint32_t)d;
            }
        }
    }
    /* Any loop header that had LICM PH created without getting an ext_H
     * adapter still needs external entry and cold edges routed through PH. */
    if (licm_ph_of_hdr != NULL) {
        for (uint32_t h = 0; h < licm_ph_len; h++) {
            if (licm_ph_of_hdr[h] >= 0 && m->blocks[h].py_word >= 0 &&
                m->winfo[m->blocks[h].py_word].entry_block == (int32_t)h) {
                m->blocks[h].no_ext_entry = 1;
                m->winfo[m->blocks[h].py_word].entry_block = licm_ph_of_hdr[h];
                _PyMethodOpt_RedirectColdEdgesTo(m, nb, (int32_t)h, licm_ph_of_hdr[h]);
            }
        }
    }
    return added_blocks;
}

static void
mj_dom_seed_entry_facts(const MJMethod *m, const MJDomTree *dt,
                        uint32_t bi, MJDomFacts *cur_in)
{
    PyCodeObject *co = m->code;
    if (co == NULL || !(co->co_flags & CO_OPTIMIZED) ||
        (co->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) != 0 ||
        m->nwords == 0 || m->winfo[0].handler != ROP_HANDLER_Start_Frame) {
        return;
    }
    int32_t b0 = m->winfo[0].entry_block;
    int32_t b1 = -1;
    int32_t b2 = -1;
    int is_entry = ((int32_t)bi == b0);
    int is_poll = 0;
    int is_body_entry = 0;
    if (m->nwords > 1 && m->winfo[1].handler == ROP_HANDLER_Resume_Poll) {
        b1 = m->winfo[1].entry_block;
        is_poll = (b1 == (int32_t)bi);
        uint32_t w2 = 1u + (uint32_t)_PyIR_WordLength(m->words[1]);
        if (w2 < m->nwords && m->winfo[w2].is_head &&
            !m->winfo[w2].is_exc_handler &&
            m->winfo[w2].entry_block == (int32_t)bi &&
            !dt->is_cold_rejoin[bi]) {
            b2 = m->winfo[w2].entry_block;
            is_body_entry = 1;
        }
    }
    if (!is_entry && !is_poll && !is_body_entry) {
        return;
    }
    for (uint32_t pi = dt->pred_off[bi]; pi < dt->pred_off[bi + 1]; pi++) {
        uint32_t p = dt->pred_edges[pi];
        if (p == dt->root) {
            continue;
        }
        if ((is_poll || is_body_entry) && (int32_t)p == b0) {
            continue;
        }
        if (is_body_entry && b1 >= 0 && (int32_t)p == b1) {
            continue;
        }
        return;
    }
    (void)b2;
    int nparams = co->co_argcount + co->co_kwonlyargcount +
                  ((co->co_flags & CO_VARARGS) ? 1 : 0) +
                  ((co->co_flags & CO_VARKEYWORDS) ? 1 : 0);
    int nfixed = _PyCode_IRFixed(co);
    int llimit = co->co_nlocalsplus;
    if (llimit > nfixed) {
        llimit = nfixed;
    }
    if (llimit > MJ_DOM_MAX_SLOTS) {
        llimit = MJ_DOM_MAX_SLOTS;
    }
    for (int s = nparams; s < llimit; s++) {
        if (_PyLocals_GetKind(co->co_localspluskinds, s) == CO_FAST_LOCAL) {
            cur_in->slot_is_uncounted |= (1ULL << s);
        }
    }
    const _PyCodeIR *cir = _PyCode_IR(co);
    int nslots = (int)cir->nslots;
    if (nslots > MJ_DOM_MAX_SLOTS) {
        nslots = MJ_DOM_MAX_SLOTS;
    }
    int disc_slot = nfixed - 1;
    if (disc_slot >= co->co_nlocalsplus + (int)cir->nconst &&
        disc_slot < nslots)
    {
        cur_in->slot_is_uncounted |= (1ULL << disc_slot);
    }
    for (int s = nfixed; s < nslots; s++) {
        cur_in->slot_is_uncounted |= (1ULL << s);
    }
}

static int
mj_dom_facts_before_ins(MJMethod *m, MJBlock *b, const MJDomFacts *start_f,
                        uint32_t stop_k, uint64_t ro_slots, MJDomFacts *out_f);

static int
mj_dom_branch_out_equal(const MJDomBranchOut *a, const MJDomBranchOut *b)
{
    if (a->has_true != b->has_true || a->has_false != b->has_false) {
        return 0;
    }
    if (a->has_true &&
        (!mj_dom_facts_equal(&a->f_true, &b->f_true) ||
         !mj_dom_init_equal(&a->init_true, &b->init_true)))
    {
        return 0;
    }
    if (a->has_false &&
        (!mj_dom_facts_equal(&a->f_false, &b->f_false) ||
         !mj_dom_init_equal(&a->init_false, &b->init_false)))
    {
        return 0;
    }
    return 1;
}

/* Return 1 if `p` reaches `bi` exclusively via its MJ_TERM_BRANCH succ[arm]
 * (not via the opposite branch arm, a guard target, or an auxiliary edge). */
static int
mj_dom_pred_is_pure_branch_arm(const MJBlock *p, uint32_t bi, int arm)
{
    if (p->term != MJ_TERM_BRANCH || p->succ[0] == p->succ[1] ||
        p->succ[arm] != (int32_t)bi)
    {
        return 0;
    }
    for (uint16_t g = 0; g < p->nguards; g++) {
        if (p->guard_targets[g] == (int32_t)bi) {
            return 0;
        }
    }
    int32_t aux[MJ_AUX_COUNT];
    (void)_PyMethodOpt_BlockAuxEdges(p, aux);
    for (int ai = 0; ai < MJ_AUX_COUNT; ai++) {
        if (aux[ai] == (int32_t)bi) {
            return 0;
        }
    }
    return 1;
}

/* Keep at most `max_extra` extra uncounted-only slot bits in `f` for cold
 * Jump.Warm external-entry adapters so ext_H stays bounded. */
static void
mj_dom_filter_jw_hdr_facts(MJDomFacts *f, uint64_t slot_rc_mask)
{
    uint64_t raw_unc = f->slot_is_uncounted & slot_rc_mask;
    _PyMethodOpt_DomFilterGuardableFacts(f);
    uint64_t extra = raw_unc & ~f->slot_is_uncounted;
    if (extra == 0) {
        return;
    }
    uint64_t existing = f->slot_is_int | f->slot_is_float |
                        f->slot_is_obj | f->slot_is_tagged_index;
    for (uint8_t i = 0; i < f->nobj; i++) {
        if (f->obj[i].slot >= 0 && f->obj[i].slot < MJ_DOM_MAX_SLOTS) {
            existing |= (1ULL << f->obj[i].slot);
        }
    }
    int nexisting = _Py_popcount32((uint32_t)existing) +
                    _Py_popcount32((uint32_t)(existing >> 32));
    int budget = 32 - nexisting;
    if (budget > 12) {
        budget = 12;
    }
    while (extra != 0 && budget > 0) {
        int sl = __builtin_ctzll(extra);
        extra &= extra - 1ULL;
        f->slot_is_uncounted |= (1ULL << sl);
        budget--;
    }
}

static uint64_t
mj_dom_compute_rc_slot_mask(const MJMethod *m, const MJDomTree *dt)
{
    uint64_t mask = 0;
    int hwm = (m->exec != NULL && m->exec->const_first <= 64)
        ? (int)m->exec->const_first : 64;
    int discard = (m->exec != NULL)
        ? (int)(m->exec->const_first + m->exec->nconst) : -1;
    for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
        uint32_t bi = dt->rpo_order[ri];
        const _PyJitIR *ir = m->blocks[bi].ir;
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if ((ins->op == _PyJIT_OP_own_Close || ins->op == _PyJIT_OP_own_Dup) &&
                ins->nargs == 1)
            {
                _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
                int sl = -1;
                if (v < k && mj_is_cur_frame_slot_load(ir, &ir->ins[v], &sl) &&
                    sl >= 0 && sl < MJ_DOM_MAX_SLOTS)
                {
                    mask |= (1ULL << sl);
                }
            }
            else if (ins->op == _PyJIT_OP_own_RetireFixed) {
                if (hwm == 64) {
                    mask |= ~0ULL;
                }
                else if (hwm > 0) {
                    mask |= ((1ULL << hwm) - 1ULL);
                }
                if (discard >= 0 && discard < MJ_DOM_MAX_SLOTS) {
                    mask |= (1ULL << discard);
                }
            }
        }
    }
    return mask;
}

static void
mj_dom_meet_preds(const MJMethod *m, const MJDomTree *dt, uint32_t bi,
                  const MJDomFacts *in_f, const MJDomFacts *out_f,
                  const int32_t *br_idx, const MJDomBranchOut *br_out,
                  const MJDomInitSet *init_in, const MJDomInitSet *init_out,
                  const uint8_t *computed, int widen,
                  uint64_t ro_slots, uint64_t slot_rc_mask, const MJFcMap *fc,
                  MJDomFacts *cur_in, MJDomInitSet *cur_init_in,
                  int *any_skipped)
{
    *cur_in = (MJDomFacts){0};
    if (cur_init_in != NULL) {
        *cur_init_in = (MJDomInitSet){0};
    }
    int is_fc_r = (ro_slots != 0 && fc != NULL && fc->is_fc_ret != NULL &&
                   fc->is_fc_ret[bi]);
    if (dt->is_must_ext[bi] && !is_fc_r) {
        mj_dom_seed_entry_facts(m, dt, bi, cur_in);
        return;
    }
    int have = 0;
    int have_init = 0;
    if (is_fc_r) {
        for (uint32_t fi = 0; fi < fc->nedges; fi++) {
            if (fc->edges[fi].ret_bi != bi) {
                continue;
            }
            uint32_t p = fc->edges[fi].call_bi;
            if (!computed[p]) {
                *any_skipped = 1;
                continue;
            }
            MJDomFacts tmp = out_f[p];
            mj_dom_make_fc_tentative(&tmp, ro_slots);
            if (!have) {
                *cur_in = tmp;
                have = 1;
            }
            else {
                mj_dom_facts_meet(cur_in, &tmp);
            }
        }
    }
    if (dt->is_cold_rejoin[bi]) {
        if (dt->cold_rejoin_safe == NULL || !dt->cold_rejoin_safe[bi]) {
            return;
        }
        uint32_t d = (uint32_t)((dt->cold_rejoin_dom != NULL)
            ? dt->cold_rejoin_dom[bi] : dt->idom[bi]);
        if (!computed[d]) {
            *any_skipped = 1;
            return;
        }
        MJDomFacts cold_f;
        MJDomInitSet cold_init = {0};
        if (dt->cold_rejoin_from_out[bi]) {
            cold_f = out_f[d];
            if (init_out != NULL) {
                cold_init = init_out[d];
            }
        }
        else if (dt->cold_rejoin_dom_k != NULL && dt->cold_rejoin_dom_k[bi] > 0) {
            if (!mj_dom_facts_before_ins((MJMethod *)m, &((MJMethod *)m)->blocks[d],
                                         &in_f[d], dt->cold_rejoin_dom_k[bi],
                                         ro_slots, &cold_f))
            {
                cold_f = in_f[d];
            }
            if (init_in != NULL) {
                cold_init = init_in[d];
            }
        }
        else {
            cold_f = in_f[d];
            if (init_in != NULL) {
                cold_init = init_in[d];
            }
        }
        uint64_t ckill = mj_slotset_lo_mask(&dt->cold_kill_slots[bi]);
        if (ro_slots != 0 && (dt->cold_kill_heap[bi] & MJ_HEAP_PYTHON) != 0) {
            mj_dom_mark_call_tentative(&cold_f, ro_slots, ckill,
                                       dt->cold_kill_heap[bi]);
        }
        else {
            mj_dom_clear_slots_mask(&cold_f, ckill);
            if (dt->cold_kill_heap[bi] != MJ_HEAP_NONE) {
                mj_dom_clear_heap(&cold_f, dt->cold_kill_heap[bi]);
            }
        }
        mj_dom_init_clear_slots_mask(&cold_init, ckill);
        cold_f.tpl_is_int = 0;
        cold_f.tpl_is_float = 0;
        cold_f.tpl_is_uncounted = 0;
        *cur_in = cold_f;
        have = 1;
        if (cur_init_in != NULL) {
            *cur_init_in = cold_init;
            have_init = 1;
        }
    }
    for (uint32_t pi = dt->pred_off[bi]; pi < dt->pred_off[bi + 1]; pi++) {
        uint32_t p = dt->pred_edges[pi];
        if (p == dt->root) {
            if (is_fc_r) {
                continue;
            }
            *cur_in = (MJDomFacts){0};
            if (cur_init_in != NULL) {
                *cur_init_in = (MJDomInitSet){0};
            }
            return;
        }
        if (m->blocks[p].is_cold) {
            continue;
        }
        if (!computed[p]) {
            *any_skipped = 1;
            continue;
        }
        const MJDomFacts *pf = &out_f[p];
        const MJDomInitSet *pi_init = (init_out != NULL) ? &init_out[p] : NULL;
        if (br_idx != NULL && br_out != NULL && br_idx[p] >= 0) {
            const MJDomBranchOut *bo = &br_out[br_idx[p]];
            const MJBlock *pb = &m->blocks[p];
            if (bo->has_true && mj_dom_pred_is_pure_branch_arm(pb, bi, 0)) {
                pf = &bo->f_true;
                if (pi_init != NULL) {
                    pi_init = &bo->init_true;
                }
            }
            else if (bo->has_false && mj_dom_pred_is_pure_branch_arm(pb, bi, 1)) {
                pf = &bo->f_false;
                if (pi_init != NULL) {
                    pi_init = &bo->init_false;
                }
            }
        }
        if (!have) {
            *cur_in = *pf;
            have = 1;
        }
        else {
            mj_dom_facts_meet(cur_in, pf);
        }
        if (cur_init_in != NULL && pi_init != NULL) {
            if (!have_init) {
                *cur_init_in = *pi_init;
                have_init = 1;
            }
            else {
                mj_dom_init_meet(cur_init_in, pi_init);
            }
        }
    }
    if (widen && have && dt->loop_id_of_hdr != NULL) {
        int16_t lid = dt->loop_id_of_hdr[bi];
        if (lid >= 0) {
            uint64_t lws = mj_slotset_lo_mask(&dt->loop_writes_slot[lid]);
            uint8_t lmh = dt->loop_may_mutate_heap[lid];
            if (ro_slots != 0 && (lmh & MJ_HEAP_PYTHON) != 0) {
                mj_dom_mark_call_tentative(cur_in, ro_slots, lws, lmh);
            }
            else {
                mj_dom_clear_slots_mask(cur_in, lws);
                if (lmh != MJ_HEAP_NONE) {
                    mj_dom_clear_heap(cur_in, lmh);
                }
            }
            if (cur_init_in != NULL) {
                mj_dom_init_clear_slots_mask(cur_init_in, lws);
            }
        }
    }
    if (have && (dt->is_jw_hdr[bi] || is_fc_r)) {
        if (dt->is_jw_hdr[bi] && !is_fc_r) {
            mj_dom_filter_jw_hdr_facts(cur_in, slot_rc_mask);
        }
        else {
            _PyMethodOpt_DomFilterGuardableFacts(cur_in);
        }
        if (cur_init_in != NULL) {
            *cur_init_in = (MJDomInitSet){0};
        }
    }
}

static int
mj_dom_run_cyclic_df(MJMethod *m, const MJDomTree *dt,
                     MJDomFacts *in_f, MJDomFacts *out_f,
                     const int32_t *br_idx, MJDomBranchOut *br_out,
                     MJDomInitSet *init_in, MJDomInitSet *init_out,
                     uint8_t *computed, uint64_t ro_slots,
                     uint64_t slot_rc_mask, const MJFcMap *fc)
{
    uint32_t nb = dt->nb;
    memset(computed, 0, (size_t)nb);
    for (int iter = 0; iter < 6; iter++) {
        int widen = (iter >= 3);
        int df_changed = 0;
        int any_skipped = 0;
        for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
            uint32_t bi = dt->rpo_order[ri];
            MJDomFacts cur_in;
            MJDomInitSet cur_init_in;
            mj_dom_meet_preds(m, dt, bi, in_f, out_f, br_idx, br_out,
                              init_in, init_out, computed, widen, ro_slots,
                              slot_rc_mask, fc, &cur_in,
                              init_in != NULL ? &cur_init_in : NULL,
                              &any_skipped);
            int was_computed = computed[bi];
            if (was_computed && mj_dom_facts_equal(&in_f[bi], &cur_in) &&
                (init_in == NULL || mj_dom_init_equal(&init_in[bi], &cur_init_in)))
            {
                /* Transfer is pure deterministic in (block, in_f, init_in):
                 * unchanged inputs guarantee identical outputs. */
                continue;
            }
            in_f[bi] = cur_in;
            if (init_in != NULL) {
                init_in[bi] = cur_init_in;
            }
            df_changed = 1;
            MJDomFacts next_out;
            MJDomInitSet next_init_out;
            MJDomBranchOut next_br = {0};
            MJDomBranchOut *cur_br = (br_idx != NULL && br_out != NULL && br_idx[bi] >= 0)
                ? &br_out[br_idx[bi]] : NULL;
            (void)mj_dom_transfer_block_ex(
                m, &m->blocks[bi], &in_f[bi], &next_out, 0, NULL,
                ro_slots, NULL,
                init_in != NULL ? &init_in[bi] : NULL,
                init_out != NULL ? &next_init_out : NULL,
                cur_br != NULL ? &next_br : NULL);
            if (!was_computed || !mj_dom_facts_equal(&out_f[bi], &next_out) ||
                (init_out != NULL &&
                 !mj_dom_init_equal(&init_out[bi], &next_init_out)) ||
                (cur_br != NULL && !mj_dom_branch_out_equal(cur_br, &next_br)))
            {
                out_f[bi] = next_out;
                if (init_out != NULL) {
                    init_out[bi] = next_init_out;
                }
                if (cur_br != NULL) {
                    *cur_br = next_br;
                }
                computed[bi] = 1;
            }
        }
        if (!df_changed && !any_skipped) {
            return 1;
        }
    }
    return 0;
}

static int
mj_emit_inline_retire_close(MJBlockEmit *be, _PyJitRef val, const void *exact_tp)
{
    int64_t imm = _PyJIT_CLOSE_NODRAIN;
    if (exact_tp == (const void *)&PyUnicode_Type) {
        imm |= _PyJIT_CLOSE_SAFE_DEALLOC |
               ((int64_t)_PyJIT_CLOSE_TYPE_UNICODE << _PyJIT_CLOSE_TYPE_SHIFT);
    }
    else if (exact_tp == (const void *)&PyTuple_Type) {
        imm |= ((int64_t)_PyJIT_CLOSE_TYPE_TUPLE << _PyJIT_CLOSE_TYPE_SHIFT);
    }
    _PyJitIns ins = {
        .op = _PyJIT_OP_own_Close,
        .rep = _PyJIT_REP_NONE,
        .nargs = 1,
        .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP,
        .imm = imm,
    };
    (void)_PyMethodJit_BeEmit(be, &ins, &val);
    return be->m->failed ? -1 : 0;
}

static int
mj_dom_facts_before_ins(MJMethod *m, MJBlock *b, const MJDomFacts *start_f,
                        uint32_t stop_k, uint64_t ro_slots, MJDomFacts *out_f)
{
    _PyJitIR *ir = b->ir;
    uint32_t nins = ir->nins;
    if (stop_k > nins) {
        stop_k = nins;
    }
    MJDomBlockState st;
    mj_dom_init_home_srcs(&st);
    st.m = m;
    st.b = b;
    st.in_f = start_f;
    st.cur = *start_f;
    st.cur_init = (MJDomInitSet){0};
    st.use_init = 0;
    st.frame_departed = 0;
    st.ro_slots = ro_slots;
    st.epoch_slot_io = NULL;
    st.nepoch_checks = 0;
    st.in_slot_active = start_f->slot_is_int | start_f->slot_is_float |
                        start_f->slot_is_obj | start_f->slot_is_tagged_index |
                        start_f->slot_is_uncounted;
    for (uint8_t i = 0; i < start_f->nobj; i++) {
        if (start_f->obj[i].slot >= 0 && start_f->obj[i].slot < MJ_DOM_MAX_SLOTS) {
            st.in_slot_active |= (1ULL << start_f->obj[i].slot);
        }
    }
    st.in_gchk = start_f->globals_checked;
    st.in_bchk = start_f->builtins_checked;
    st.in_gval = start_f->globals_valid_ok;
    st.in_bval = start_f->builtins_valid_ok;
    st.has_mutable_rtp = 0;
    st.has_dup_live = 0;
    st.has_attr_borrowed = 0;
    st.always_unc = start_f->slot_is_uncounted;
    st.always_int = start_f->slot_is_int;
    st.always_flt = start_f->slot_is_float;
    st.in_tpl_active = start_f->tpl_is_int | start_f->tpl_is_float | start_f->tpl_is_uncounted;

    _PyJitFactSet rf_stack[256];
    const void *rtp_stack[256];
    uint8_t runc_stack[256];
    uint8_t rfrom_stack[256];
    uint8_t rdup_stack[256];
    uint8_t rattr_stack[256];
    int16_t rslot_stack[256];
    uint16_t rgen_stack[256];
    int16_t rtpl_stack[256];
    uint16_t rtgen_stack[256];
    if (stop_k <= 256) {
        st.rf = rf_stack;
        st.rtp = rtp_stack;
        st.runc = runc_stack;
        st.rfrom_in = rfrom_stack;
        st.rdup_live = rdup_stack;
        st.rattr_borrowed = rattr_stack;
        st.rslot = rslot_stack;
        st.rgen = rgen_stack;
        st.rtpl = rtpl_stack;
        st.rtgen = rtgen_stack;
    }
    else {
        st.rf = _PyJitZone_Alloc(&m->zone, (size_t)stop_k * sizeof(_PyJitFactSet));
        st.rtp = _PyJitZone_Alloc(&m->zone, (size_t)stop_k * sizeof(const void *));
        st.runc = _PyJitZone_Alloc(&m->zone, (size_t)stop_k);
        st.rfrom_in = _PyJitZone_Alloc(&m->zone, (size_t)stop_k);
        st.rdup_live = _PyJitZone_Alloc(&m->zone, (size_t)stop_k);
        st.rattr_borrowed = _PyJitZone_Alloc(&m->zone, (size_t)stop_k);
        st.rslot = _PyJitZone_Alloc(&m->zone, (size_t)stop_k * sizeof(int16_t));
        st.rgen = _PyJitZone_Alloc(&m->zone, (size_t)stop_k * sizeof(uint16_t));
        st.rtpl = _PyJitZone_Alloc(&m->zone, (size_t)stop_k * sizeof(int16_t));
        st.rtgen = _PyJitZone_Alloc(&m->zone, (size_t)stop_k * sizeof(uint16_t));
        if (st.rf == NULL || st.rtp == NULL || st.runc == NULL ||
            st.rfrom_in == NULL || st.rdup_live == NULL ||
            st.rattr_borrowed == NULL || st.rslot == NULL || st.rgen == NULL ||
            st.rtpl == NULL || st.rtgen == NULL) {
            *out_f = (MJDomFacts){0};
            return 0;
        }
    }

    int dummy_changed = 0;
    int dummy_used = 0;
    int nfixed = (m->code != NULL) ? _PyCode_IRFixed(m->code) : MJ_DOM_MAX_SLOTS;
    uint64_t local_mask = (nfixed >= MJ_DOM_MAX_SLOTS) ? ~0ULL
                        : (nfixed <= 0 ? 0ULL : ((1ULL << nfixed) - 1ULL));
    for (uint32_t k = 0; k < stop_k; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        mj_dom_step_ins(&st, k, local_mask, 0, &dummy_changed, &dummy_used);
        if (ins->op == _PyJIT_OP_obj_AddressAt &&
            ins->field == _PyJIT_FIELD_Frame_slots) {
            /* Conservatively kill all slot facts if any pointer into
             * Frame.slots is formed before own.RetireFixed. */
            mj_dom_clear_slots_mask(&st.cur, ~0ULL);
            st.in_slot_active = 0;
            st.always_unc = 0;
        }
    }
    *out_f = st.cur;
    return 1;
}

static int
mj_emit_inline_retire_blocks(MJMethod *m, const MJDomFacts *rf_facts,
                             uint32_t py_w,
                             int64_t hwm, int64_t nconst_adj,
                             uint64_t live_mask, uint8_t disc_may_write,
                             int32_t hot_bid, int32_t pop_bid,
                             int32_t cold_bid, int32_t orig_succ,
                             int *out_used_exact_tp)
{
    /* Cold fallback: chunk-head frame calls _PyRop_RetireFixed -> orig_succ */
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, cold_bid, py_w, MJ_FRAME_RETIRED, NULL);
    _PyJitRef c_args[4] = {
        _PyMethodJit_BeThread(&cbe),
        _PyMethodJit_BeFrame(&cbe),
        _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, hwm),
        _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, nconst_adj),
    };
    _PyJitIns c_ins = {
        .op = _PyJIT_OP_own_RetireFixed, .rep = _PyJIT_REP_NONE,
        .nargs = 4, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
    };
    (void)_PyMethodJit_BeEmit(&cbe, &c_ins, c_args);
    m->blocks[cold_bid].term = MJ_TERM_JUMP;
    m->blocks[cold_bid].succ[0] = orig_succ;

    /* Hot path: guard non-chunk-head, close discard + live counted locals +
     * f_funcobj (skipping when _PyFRAME_F_BORROWED_FUNC), then pop frame. */
    MJBlockEmit hbe;
    _PyMethodJit_BeInit(&hbe, m, hot_bid, py_w, MJ_FRAME_RETIRED, NULL);
    _PyJitRef tstate_ref = _PyMethodJit_BeThread(&hbe);
    _PyJitRef dying_ref = _PyMethodJit_BeFrame(&hbe);
    _PyJitRef chunk = _PyMethodJit_BeLoadAtOff(
        &hbe, tstate_ref, (int64_t)offsetof(PyThreadState, datastack_chunk),
        _PyJIT_REP_PTR);
    _PyJitRef data0 = _PyMethodJit_BeEmitBinop(
        &hbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, chunk,
        _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64,
                             (int64_t)offsetof(_PyStackChunk, data)));
    _PyJitRef not_head = _PyMethodJit_BeEmitBinop(
        &hbe, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, dying_ref, data0);
    if (_PyMethodJit_BeEmitGuard(&hbe, not_head, cold_bid) < 0) {
        return -1;
    }

    int c_nlocals = (int)m->exec->const_first;
    int c_nconst = (int)m->exec->nconst;
    int discard = c_nlocals + c_nconst;
    if (disc_may_write) {
        _PyJitRef dv = _PyMethodJit_BeLoadHome(&hbe, discard);
#ifndef NDEBUG
        _PyMethodJit_BeStoreHome(&hbe, discard,
                                 _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD, 0));
#endif
        if (mj_emit_inline_retire_close(&hbe, dv, NULL) < 0) {
            return -1;
        }
    }
#ifndef NDEBUG
    if (c_nconst > 0) {
        _PyJitRef zw = _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD, 0);
        for (int ci = 0; ci < c_nconst; ci++) {
            _PyMethodJit_BeStoreHome(&hbe, c_nlocals + ci, zw);
        }
        if (!disc_may_write) {
            _PyMethodJit_BeStoreHome(&hbe, discard, zw);
        }
    }
#endif
    for (int s = 0; s < (int)hwm; s++) {
        if ((live_mask & (1ULL << s)) == 0) {
            continue;
        }
        _PyJitRef lv = _PyMethodJit_BeLoadHome(&hbe, s);
#ifndef NDEBUG
        _PyMethodJit_BeStoreHome(&hbe, s,
                                 _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD, 0));
#endif
        const void *exact_tp = NULL;
        if (rf_facts != NULL) {
            const MJSlotObjFact *sf = _PyMethodOpt_DomFindObjConst(rf_facts, s);
            if (sf != NULL &&
                (sf->exact_tp == (const void *)&PyUnicode_Type ||
                 sf->exact_tp == (const void *)&PyTuple_Type)) {
                exact_tp = sf->exact_tp;
                if (out_used_exact_tp != NULL) {
                    *out_used_exact_tp = 1;
                }
            }
        }
        if (mj_emit_inline_retire_close(&hbe, lv, exact_tp) < 0) {
            return -1;
        }
    }

    static_assert(_Py_IMMORTAL_MINIMUM_REFCNT == (1ULL << 31),
                  "immortal refcnt check assumes bit 31 in ob_refcnt");
    _PyJitRef fbyte = _PyMethodJit_BeLoadFieldCached(
        &hbe, dying_ref, _PyJIT_FIELD_Frame_flags, _PyJIT_REP_I64, -1);
    _PyJitRef bbit = _PyMethodJit_BeEmitBinop(
        &hbe, _PyJIT_OP_arith_And, _PyJIT_REP_I64, fbyte,
        _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64, (int64_t)_PyFRAME_F_BORROWED_FUNC));
    _PyJitRef not_borrowed = _PyMethodJit_BeEmitBinop(
        &hbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, bbit,
        _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(&hbe, not_borrowed, pop_bid) < 0) {
        return -1;
    }
    _PyJitRef funcobj = _PyMethodJit_BeLoadAtOff(
        &hbe, dying_ref, (int64_t)offsetof(_PyInterpreterFrame, f_funcobj),
        _PyJIT_REP_WORD);
    _PyJitRef funcobj_ptr = _PyMethodJit_BeEmitUnary(
        &hbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, funcobj);
    _PyJitRef rc32 = _PyMethodJit_BeEmitOp(
        &hbe, _PyJIT_OP_mem_Load32, _PyJIT_REP_I64, _PyJIT_FIELD_COUNT,
        (int64_t)offsetof(PyObject, ob_refcnt), &funcobj_ptr, 1);
    _PyJitRef imm_bit = _PyMethodJit_BeEmitBinop(
        &hbe, _PyJIT_OP_arith_And, _PyJIT_REP_I64, rc32,
        _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64,
                             (int64_t)_Py_IMMORTAL_MINIMUM_REFCNT));
    _PyJitRef is_mortal = _PyMethodJit_BeEmitBinop(
        &hbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, imm_bit,
        _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(&hbe, is_mortal, pop_bid) < 0) {
        return -1;
    }
    if (mj_emit_inline_retire_close(&hbe, funcobj, NULL) < 0) {
        return -1;
    }
    m->blocks[hot_bid].term = MJ_TERM_JUMP;
    m->blocks[hot_bid].succ[0] = pop_bid;

    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, pop_bid, py_w, MJ_FRAME_RETIRED, NULL);
    _PyMethodJit_BeInitField(&pbe, _PyMethodJit_BeThread(&pbe),
                             _PyJIT_FIELD_Thread_datastack_top, -1,
                             _PyMethodJit_BeFrame(&pbe));
    m->blocks[pop_bid].term = MJ_TERM_JUMP;
    m->blocks[pop_bid].succ[0] = orig_succ;
    return m->failed ? -1 : 1;
}

static int
mj_retire_const_arg(const _PyJitIR *ir, _PyJitRef r, uint32_t limit,
                    int64_t *out)
{
    if (r >= limit || ir->ins[r].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    *out = ir->ins[r].imm;
    return 1;
}

static int
mj_try_inline_retire_block(MJMethod *m, const MJDomTree *dt,
                           const MJDomFacts *in_f, uint32_t bi,
                           uint8_t *used_cross, int *any_cross)
{
    MJBlock *b = &m->blocks[bi];
    if (b->is_cold || b->term != MJ_TERM_JUMP || b->succ[0] < 0 ||
        b->py_word < 0 || (uint32_t)b->py_word >= m->nwords ||
        m->tier == MJ_TIER_BASELINE || m->exec == NULL ||
        m->exec->const_first > 64 || m->exec->nconst > 128 ||
        m->exec->const_first + m->exec->nconst + 1 != _PyCode_IRFixed(m->code))
    {
        return 0;
    }
    _PyJitIR *ir = b->ir;
    int32_t rf_k = -1;
    for (uint32_t k = 0; k < ir->nins; k++) {
        if (ir->ins[k].op == _PyJIT_OP_own_RetireFixed && ir->ins[k].nargs == 4) {
            rf_k = (int32_t)k;
            break;
        }
    }
    if (rf_k < 0) {
        return 0;
    }
    const _PyJitRef *a = _PyJitIR_Operands(ir, &ir->ins[rf_k]);
    int64_t hwm = 0, nconst_adj = 0;
    if (a[0] >= (uint32_t)rf_k || ir->ins[a[0]].op != _PyJIT_OP_trace_Thread ||
        a[1] >= (uint32_t)rf_k || ir->ins[a[1]].op != _PyJIT_OP_trace_Frame ||
        !mj_retire_const_arg(ir, a[2], (uint32_t)rf_k, &hwm) ||
        !mj_retire_const_arg(ir, a[3], (uint32_t)rf_k, &nconst_adj))
    {
        return 0;
    }
    if (hwm < 0 || hwm > (int64_t)m->exec->const_first ||
        hwm + nconst_adj != (int64_t)m->exec->const_first + (int64_t)m->exec->nconst)
    {
        return 0;
    }
    for (uint32_t j = (uint32_t)rf_k + 1; j < ir->nins; j++) {
        if (ir->ins[j].op != _PyJIT_OP_trace_TplStore || ir->ins[j].nargs != 1) {
            return 0;
        }
        _PyJitRef v = _PyJitIR_Operands(ir, &ir->ins[j])[0];
        if (v >= (uint32_t)rf_k) {
            return 0;
        }
    }

    uint64_t may_write = (hwm == 64) ? ~0ULL
        : (hwm > 0 ? ((1ULL << hwm) - 1ULL) : 0ULL);
    uint8_t disc_may_write = 1;
    if (hwm > 0 && _PyMethodPlan_EnsureLocalMayWrite(m)) {
        may_write &= m->local_may_write[b->py_word];
        disc_may_write = m->discard_may_write[b->py_word];
    }
    int can_use_dom_unc = (b->no_ext_entry || !dt->is_must_ext[bi]);
    MJDomFacts empty_f = {0};
    MJDomFacts rf_facts = {0};
    int have_rf_facts = mj_dom_facts_before_ins(
        m, b, can_use_dom_unc ? &in_f[bi] : &empty_f,
        (uint32_t)rf_k, 0, &rf_facts);
    uint64_t unc_mask = have_rf_facts ? rf_facts.slot_is_uncounted : 0ULL;
    uint64_t live_mask = may_write & ~unc_mask;
    int used_unc = ((may_write & unc_mask) != 0);
    int discard = (int)(m->exec->const_first + m->exec->nconst);
    if (disc_may_write && discard < MJ_DOM_MAX_SLOTS &&
        (unc_mask & (1ULL << discard)) != 0)
    {
        disc_may_write = 0;
        used_unc = 1;
    }
    int nlive = _Py_popcount32((uint32_t)live_mask) +
                _Py_popcount32((uint32_t)(live_mask >> 32));
    if (nlive > 24) {
        return 0;
    }

    int32_t orig_succ = b->succ[0];
    uint32_t py_w = (uint32_t)b->py_word;
    /* Place wide (nlive > 16) inline retire sequences out-of-line in the
     * function's cold tail so 200+ bytes of slot closes never split hot
     * branches/loops in L1i while still avoiding _PyRop_RetireFixed. */
    uint8_t out_cold = (nlive > 16) ? 1 : 0;
    int32_t hot_bid = _PyMethodJit_NewBlock(m, -1, out_cold);
    int32_t pop_bid = _PyMethodJit_NewBlock(m, -1, out_cold);
    int32_t cold_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (hot_bid < 0 || pop_bid < 0 || cold_bid < 0) {
        return -1;
    }
    b = &m->blocks[bi];
    mj_erase_ins(b->ir, (uint32_t)rf_k);
    b->succ[0] = hot_bid;
    int used_exact_tp = 0;
    int r = mj_emit_inline_retire_blocks(
        m, have_rf_facts ? &rf_facts : NULL, py_w, hwm, nconst_adj,
        live_mask, disc_may_write, hot_bid, pop_bid, cold_bid, orig_succ,
        &used_exact_tp);
    if (r > 0 && (used_unc || used_exact_tp) && can_use_dom_unc &&
        !_PyMethodOpt_DomFactsEmpty(&in_f[bi])) {
        used_cross[bi] = 1;
        *any_cross = 1;
    }
    return r;
}

static int
mj_inline_hot_retire_fixed(MJMethod *m, const MJDomTree *dt,
                           const MJDomFacts *in_f,
                           uint8_t *used_cross, int *any_cross)
{
    int changed = 0;
    int ninlined = 0;
    for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
        uint32_t bi = dt->rpo_order[ri];
        int r = mj_try_inline_retire_block(m, dt, in_f, bi,
                                           used_cross, any_cross);
        if (r < 0) {
            return -1;
        }
        if (r > 0) {
            changed = 1;
            if (++ninlined >= 4) {
                break;
            }
        }
    }
    return changed;
}

static int
mj_dom_seed_entry_epochs(MJMethod *m, const MJDomTree *dt,
                         const uint8_t *fc_has_ext, uint16_t epoch_slot)
{
    /* All external method entries (entry0, fast_entry*, shared_prologue,
     * inline hot prologues) seed epoch_slot once in their prologue. Here we
     * only need to refresh epoch_slot at unsafe in-method cold rejoins where
     * a cold path may have mutated types and jumped back into hot code. */
    for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
        uint32_t bi = dt->rpo_order[ri];
        int needs_seed = dt->is_cold_rejoin[bi] &&
            (dt->cold_rejoin_safe == NULL || !dt->cold_rejoin_safe[bi]);
        if (!needs_seed || (fc_has_ext != NULL && fc_has_ext[bi])) {
            continue;
        }
        MJBlock *b = &m->blocks[bi];
        if (b->is_cold) {
            continue;
        }
        if (mj_dom_prepend_save_epoch(m, b, epoch_slot) < 0) {
            return -1;
        }
    }
    return 0;
}

static void
mj_dom_alloc_branch_table(MJMethod *m, const MJDomTree *dt,
                          int32_t **out_br_idx, MJDomBranchOut **out_br_out)
{
    uint32_t nb = dt->nb;
    uint32_t nbranch = 0;
    for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
        uint32_t bi = dt->rpo_order[ri];
        const MJBlock *b = &m->blocks[bi];
        if (b->term == MJ_TERM_BRANCH && b->succ[0] >= 0 && b->succ[1] >= 0 &&
            b->succ[0] != b->succ[1])
        {
            nbranch++;
        }
    }
    if (nbranch == 0) {
        *out_br_idx = NULL;
        *out_br_out = NULL;
        return;
    }
    int32_t *idx = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(int32_t));
    MJDomBranchOut *arr = _PyJitZone_Alloc(&m->zone,
                                           (size_t)nbranch * sizeof(MJDomBranchOut));
    if (idx == NULL || arr == NULL) {
        *out_br_idx = NULL;
        *out_br_out = NULL;
        return;
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        idx[bi] = -1;
    }
    uint32_t cur = 0;
    for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
        uint32_t bi = dt->rpo_order[ri];
        const MJBlock *b = &m->blocks[bi];
        if (b->term == MJ_TERM_BRANCH && b->succ[0] >= 0 && b->succ[1] >= 0 &&
            b->succ[0] != b->succ[1])
        {
            idx[bi] = (int32_t)cur++;
        }
    }
    *out_br_idx = idx;
    *out_br_out = arr;
}

int
_PyMethodPass_DomOpt(MJMethod *m, MJPassCtx *ctx)
{
    if (!(ctx->valid_an & MJ_AN_DOM)) {
        return MJ_PASS_UNCHANGED;
    }
    MJDomTree dt = ctx->dt;
    uint32_t nb = dt.nb;
    MJDomFacts *in_f = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomFacts));
    MJDomFacts *out_f = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomFacts));
    MJDomInitSet *init_in = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomInitSet));
    MJDomInitSet *init_out = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomInitSet));
    uint8_t *computed = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint8_t *used_cross = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    if (in_f == NULL || out_f == NULL || init_in == NULL || init_out == NULL ||
        computed == NULL || used_cross == NULL) {
        return MJ_PASS_UNCHANGED;
    }
    memset(computed, 0, (size_t)nb);
    memset(used_cross, 0, (size_t)nb);

    int32_t *br_idx = NULL;
    MJDomBranchOut *br_out = NULL;
    mj_dom_alloc_branch_table(m, &dt, &br_idx, &br_out);
    uint64_t slot_rc_mask = (m->tier == MJ_TIER_BASELINE)
        ? 0ULL : mj_dom_compute_rc_slot_mask(m, &dt);

    uint64_t ro_slots = (m->tier == MJ_TIER_BASELINE)
        ? 0ULL : _PyMethodOpt_ComputeRoSlots(m);
    if (ro_slots != 0) {
        /* Disable epoch persistence if any entry block lacks IR headroom for
         * prepending the 4-instruction saved_epoch store. */
        for (uint32_t ri = 1; ri < dt.nrpo; ri++) {
            uint32_t bi = dt.rpo_order[ri];
            if ((dt.is_must_ext[bi] || dt.is_cold_rejoin[bi]) &&
                m->blocks[bi].ir->nins + 4u >= _PyJIT_MAX_INS) {
                ro_slots = 0;
                break;
            }
        }
    }
    MJFcMap fc = {0};
    if (ro_slots != 0) {
        mj_dom_collect_fc_edges(m, &dt, &fc);
    }

    int any_changed = 0;
    int any_cross = 0;
    int cfg_changed = 0;
    int converged = 1;
    int32_t *licm_ph_of_hdr = NULL;
    uint32_t licm_ph_len = 0;
    int16_t epoch_slot = (m->epoch_tpl_slot_plus1 != 0)
        ? (int16_t)(m->epoch_tpl_slot_plus1 - 1u) : -1;

    if (dt.nloops == 0 && !fc.has_fc_ret && !dt.has_cold_dom_k) {
        /* Acyclic hot CFG without fast_call returns: single RPO pass */
        int dummy_skip = 0;
        for (uint32_t ri = 1; ri < dt.nrpo; ri++) {
            uint32_t bi = dt.rpo_order[ri];
            mj_dom_meet_preds(m, &dt, bi, in_f, out_f, br_idx, br_out,
                              init_in, init_out, computed, 0, ro_slots,
                              slot_rc_mask, NULL, &in_f[bi], &init_in[bi],
                              &dummy_skip);
            int used_in = 0;
            MJTermKind old_term = m->blocks[bi].term;
            uint16_t old_nguards = m->blocks[bi].nguards;
            MJDomBranchOut *cur_br = (br_idx != NULL && br_out != NULL && br_idx[bi] >= 0)
                ? &br_out[br_idx[bi]] : NULL;
            if (mj_dom_transfer_block_ex(m, &m->blocks[bi], &in_f[bi],
                                         &out_f[bi], 1, &used_in,
                                         ro_slots, &epoch_slot,
                                         &init_in[bi], &init_out[bi],
                                         cur_br)) {
                _PyMethodOpt_CompactBlockGuards(&m->blocks[bi]);
                _PyMethodOpt_DceBlock(&m->zone, &m->blocks[bi]);
                any_changed = 1;
                if (m->blocks[bi].term != old_term ||
                    m->blocks[bi].nguards != old_nguards) {
                    cfg_changed = 1;
                }
                if (used_in) {
                    used_cross[bi] = 1;
                    any_cross = 1;
                }
            }
            if ((m->blocks[bi].always_uncounted_slots & in_f[bi].slot_is_uncounted) != 0 ||
                (m->blocks[bi].always_int_slots & in_f[bi].slot_is_int) != 0 ||
                (m->blocks[bi].always_float_slots & in_f[bi].slot_is_float) != 0)
            {
                used_cross[bi] = 1;
                any_cross = 1;
            }
            computed[bi] = 1;
        }
    }
    else {
        /* Cyclic or fast_call CFG: fixed-point facts -> LICM -> re-converge & rewrite */
        converged = mj_dom_run_cyclic_df(m, &dt, in_f, out_f, br_idx, br_out,
                                         init_in, init_out, computed,
                                         ro_slots, slot_rc_mask, &fc);
        if (converged && dt.nloops > 0) {
            licm_ph_len = nb;
            licm_ph_of_hdr = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(int32_t));
            if (licm_ph_of_hdr != NULL) {
                for (uint32_t i = 0; i < nb; i++) {
                    licm_ph_of_hdr[i] = -1;
                }
            }
            int hoisted = _PyMethodOpt_DomLicm(m, &dt, in_f, out_f, licm_ph_of_hdr);
            if (hoisted < 0) {
                return -1;
            }
            if (hoisted > 0) {
                any_changed = 1;
                cfg_changed = 1;
                if (m->nviter_loops > 0 &&
                    (_PyMethodSpecial_FinalizeVirtualIters(m) < 0 || m->failed))
                {
                    return -1;
                }
                if (_PyMethodOpt_DomBuild(m, &dt, MJ_DOM_F_FULL) <= 0) {
                    return -1;
                }
                nb = dt.nb;
                in_f = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomFacts));
                out_f = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomFacts));
                init_in = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomInitSet));
                init_out = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomInitSet));
                computed = _PyJitZone_Alloc(&m->zone, (size_t)nb);
                used_cross = _PyJitZone_Alloc(&m->zone, (size_t)nb);
                if (in_f == NULL || out_f == NULL || init_in == NULL ||
                    init_out == NULL || computed == NULL || used_cross == NULL) {
                    return -1;
                }
                memset(used_cross, 0, (size_t)nb);
                mj_dom_alloc_branch_table(m, &dt, &br_idx, &br_out);
                if (m->tier != MJ_TIER_BASELINE) {
                    slot_rc_mask = mj_dom_compute_rc_slot_mask(m, &dt);
                }
                if (ro_slots != 0) {
                    mj_dom_collect_fc_edges(m, &dt, &fc);
                }
                converged = mj_dom_run_cyclic_df(m, &dt, in_f, out_f, br_idx, br_out,
                                                 init_in, init_out, computed,
                                                 ro_slots, slot_rc_mask, &fc);
            }
        }
        if (converged) {
            for (uint32_t ri = 1; ri < dt.nrpo; ri++) {
                uint32_t bi = dt.rpo_order[ri];
                MJDomFacts tmp_out;
                MJDomInitSet tmp_init_out;
                int used_in = 0;
                MJTermKind old_term = m->blocks[bi].term;
                uint16_t old_nguards = m->blocks[bi].nguards;
                if (mj_dom_transfer_block_ex(m, &m->blocks[bi], &in_f[bi],
                                             &tmp_out, 1, &used_in,
                                             ro_slots, &epoch_slot,
                                             &init_in[bi], &tmp_init_out,
                                             NULL)) {
                    _PyMethodOpt_CompactBlockGuards(&m->blocks[bi]);
                    _PyMethodOpt_DceBlock(&m->zone, &m->blocks[bi]);
                    any_changed = 1;
                    if (m->blocks[bi].term != old_term ||
                        m->blocks[bi].nguards != old_nguards) {
                        cfg_changed = 1;
                    }
                    if (used_in) {
                        used_cross[bi] = 1;
                        any_cross = 1;
                    }
                }
                if ((m->blocks[bi].always_uncounted_slots & in_f[bi].slot_is_uncounted) != 0 ||
                    (m->blocks[bi].always_int_slots & in_f[bi].slot_is_int) != 0 ||
                    (m->blocks[bi].always_float_slots & in_f[bi].slot_is_float) != 0) {
                    used_cross[bi] = 1;
                    any_cross = 1;
                }
            }
        }
    }

    int newly_allocated_epoch = (epoch_slot >= 0 && m->epoch_tpl_slot_plus1 == 0);
    if (newly_allocated_epoch) {
        m->epoch_tpl_slot_plus1 = (uint16_t)(epoch_slot + 1);
    }

    if (converged) {
        int retire_inlined = mj_inline_hot_retire_fixed(
            m, &dt, in_f, used_cross, &any_cross);
        if (retire_inlined < 0) {
            return -1;
        }
        if (retire_inlined > 0) {
            any_changed = 1;
            cfg_changed = 1;
        }
    }
    uint8_t *fc_has_ext = NULL;
    if (any_cross || licm_ph_of_hdr != NULL) {
        if (newly_allocated_epoch && fc.has_fc_ret) {
            fc_has_ext = _PyJitZone_Alloc(&m->zone, (size_t)nb);
            if (fc_has_ext != NULL) {
                memset(fc_has_ext, 0, (size_t)nb);
            }
        }
        if (mj_dom_mark_no_ext_entries(m, &dt, in_f, init_in, used_cross,
                                       licm_ph_of_hdr, licm_ph_len,
                                       &fc, fc_has_ext)) {
            cfg_changed = 1;
        }
    }
    if (newly_allocated_epoch) {
        if (mj_dom_seed_entry_epochs(m, &dt, fc_has_ext, (uint16_t)epoch_slot) < 0) {
            return -1;
        }
    }
    if (cfg_changed && m->nviter_loops > 0) {
        if (_PyMethodSpecial_FinalizeVirtualIters(m) < 0 || m->failed) {
            return -1;
        }
    }
    int rc = MJ_PASS_UNCHANGED;
    if (any_changed || newly_allocated_epoch) {
        rc |= MJ_PASS_CHANGED_IR;
    }
    if (cfg_changed) {
        rc |= MJ_PASS_CHANGED_CFG;
    }
    return rc;
}


/* Return 1 if SSA ref `r` (or a val.AsObject / val.FromObject alias of it)
 * is an owned SSA temporary whose ownership is consumed by its transfer. */
static int
mj_ref_carries_owned(const _PyJitIR *ir, _PyJitRef r)
{
    while (r < ir->nins) {
        const _PyJitIns *ins = &ir->ins[r];
        if (ins->own == _PyJIT_OWN_OWNED) {
            return 1;
        }
        if ((ins->op == _PyJIT_OP_val_AsObject ||
             ins->op == _PyJIT_OP_val_FromObject) &&
            ins->nargs == 1)
        {
            _PyJitRef next = _PyJitIR_Operands(ir, ins)[0];
            if (next >= r) {
                return 1;
            }
            r = next;
            continue;
        }
        return 0;
    }
    return 0;
}

/* Forward intra-block Frame.slots loads past own.Close:
 *   - Temp slots (>= nfixed) survive ALL own.Close ops (Python __del__ / f_locals
 *     cannot read or mutate temp slots).
 *   - Local slots (< nfixed) survive ONLY proven-safe own.Close ops
 *     (_PyJIT_CLOSE_SAFE_DEALLOC: leaf builtin or refcnt >= 2); plain
 *     _PyJIT_CLOSE_NODRAIN may still invoke a GIL-releasing C tp_dealloc!
 *   - Never forward an owned SSA temp from a Frame.slots store into a later
 *     borrowed reload: that store already consumed the owned temp, so reusing
 *     it downstream would double-consume or use-after-close it.
 * Eliminates immediate store-then-own.Close-then-reload sequences. */
static int
mj_forward_block_frame_slots(MJBlock *b, uint64_t lmask_lo, uint64_t lmask_hi,
                             int *has_frame_store)
{
    _PyJitIR *ir = b->ir;
    uint32_t nins = ir->nins;
    *has_frame_store = 0;
    if (nins < 2) {
        return 0;
    }
    uint64_t known[2] = {0, 0};
    _PyJitRef sval[MJ_DEAD_STORE_SLOTS];
    int changed = 0;

    for (uint32_t k = 0; k < nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            *has_frame_store = 1;
            _PyJitRef val = _PyJitIR_Operands(ir, ins)[1];
            if (val < k && ir->ins[val].rep == _PyJIT_REP_WORD &&
                !mj_ref_carries_owned(ir, val))
            {
                sval[sl] = val;
                known[sl >> 6] |= (UINT64_C(1) << (sl & 63));
            }
            else {
                known[sl >> 6] &= ~(UINT64_C(1) << (sl & 63));
            }
            continue;
        }
        if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
            uint64_t bit = UINT64_C(1) << (sl & 63);
            if ((known[sl >> 6] & bit) != 0) {
                _PyJitRef prev = sval[sl];
                if (prev < k && ir->ins[prev].rep == _PyJIT_REP_WORD &&
                    !mj_ref_carries_owned(ir, prev))
                {
                    mj_replace_ref(b, (_PyJitRef)k, prev);
                    mj_erase_ins(ir, k);
                    changed = 1;
                    continue;
                }
            }
            sval[sl] = (_PyJitRef)k;
            known[sl >> 6] |= bit;
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
            _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
            if (v < k && ir->ins[v].op == _PyJIT_OP_trace_Const &&
                ir->ins[v].rep == _PyJIT_REP_WORD) {
                const void *ign = NULL;
                if (mj_dom_word_const_facts(ir->ins[v].imm, &ign) &
                    _PyJIT_FACTS_UNCOUNTED) {
                    mj_erase_ins(ir, k);
                    changed = 1;
                    continue;
                }
            }
            if (_PyJitClose_MayInvokeDealloc(ins)) {
                known[0] &= ~lmask_lo;
                known[1] &= ~lmask_hi;
            }
            /* Invalidate any slot whose tracked ref is the closed value. */
            for (int half = 0; half < 2; half++) {
                uint64_t mask = known[half];
                while (mask != 0) {
                    uint64_t lsb = mask & (0ULL - mask);
                    int s = (half << 6) + (_Py_bit_length(lsb) - 1);
                    if (sval[s] == v) {
                        known[half] &= ~lsb;
                    }
                    mask ^= lsb;
                }
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_obj_AddressAt &&
            ins->field == _PyJIT_FIELD_Frame_slots) {
            if (ins->imm >= 0 && ins->imm < MJ_DEAD_STORE_SLOTS) {
                known[ins->imm >> 6] &= ~(UINT64_C(1) << (ins->imm & 63));
            }
            else {
                known[0] = 0;
                known[1] = 0;
            }
            continue;
        }
        if (_PyJitOp_IsFieldOp(ins->op) && _PyJitOp_IsStore(ins->op) &&
            ins->field == _PyJIT_FIELD_Frame_slots) {
            known[0] = 0;
            known[1] = 0;
            continue;
        }
        if ((known[0] | known[1]) && _PyMethodEffects_InsMayWriteFrameSlots(ir, ins)) {
            const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
            if (info->binds_args || info->dead_frame ||
                _PyJitOp_WritesField(ins->op, _PyJIT_FIELD_Frame_slots) ||
                _PyJitOp_IsRawMem(ins->op)) {
                known[0] = 0;
                known[1] = 0;
            }
            else {
                known[0] &= ~lmask_lo;
                known[1] &= ~lmask_hi;
            }
        }
    }
    return changed;
}

static int
mj_rebuild_block_with_rewrite(MJMethod *m, MJBlock *b, uint32_t target_k,
                              const _PyJitRewrite *rw, uint32_t *out_new_k)
{
    _PyJitIR *old_ir = b->ir;
    uint32_t old_n = old_ir->nins;
    if (rw->kind != _PyJIT_REWRITE_OPS || rw->nops == 0 || rw->nops > 2 ||
        old_n + 6u >= _PyJIT_MAX_INS ||
        rw->ops[rw->nops - 1].rep != old_ir->ins[target_k].rep)
    {
        return 0;
    }
    for (uint8_t s = 0; s < rw->nops; s++) {
        const _PyJitRewriteOp *o = &rw->ops[s];
        for (uint8_t j = 0; j < o->nargs; j++) {
            _PyJitRef a = o->args[j];
            if (a == _PyJIT_REWRITE_IMM) {
                continue;
            }
            if (a == _PyJIT_REWRITE_TEMP0) {
                if (s == 0) {
                    return 0;
                }
                continue;
            }
            if (a >= target_k) {
                return 0;
            }
        }
    }
    _PyJitIR *nir = _PyJitIR_New(&m->zone, 0);
    _PyJitRef *map = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(_PyJitRef));
    if (nir == NULL || map == NULL) {
        return 0;
    }
    _PyJitRef dummy = 0;
    for (uint32_t k = 0; k < old_n; k++) {
        if (k == target_k) {
            _PyJitRef prev = _PyJIT_NO_REF;
            for (uint8_t s = 0; s < rw->nops; s++) {
                const _PyJitRewriteOp *o = &rw->ops[s];
                _PyJitRef na[_PyJIT_MAX_ARGS];
                for (uint8_t j = 0; j < o->nargs; j++) {
                    _PyJitRef a = o->args[j];
                    if (a == _PyJIT_REWRITE_TEMP0) {
                        na[j] = prev;
                    }
                    else if (a == _PyJIT_REWRITE_IMM) {
                        _PyJitIns ci = {
                            .op = _PyJIT_OP_trace_Const,
                            .rep = o->const_rep[j],
                            .nargs = 0,
                            .own = _PyJIT_OWN_NONE,
                            .keeper = _PyJIT_NO_REF,
                            .snap = _PyJIT_NO_SNAP,
                            .field = _PyJIT_FIELD_COUNT,
                            .imm = o->const_val[j],
                        };
                        na[j] = _PyJitIR_Emit(nir, &ci, &dummy);
                    }
                    else {
                        na[j] = map[a];
                    }
                    if (na[j] == _PyJIT_NO_REF || nir->error) {
                        return 0;
                    }
                }
                _PyJitIns oi = {
                    .op = o->op,
                    .rep = o->rep,
                    .nargs = o->nargs,
                    .own = _PyJIT_OWN_NONE,
                    .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP,
                    .field = _PyJIT_FIELD_COUNT,
                };
                prev = _PyJitIR_Emit(nir, &oi, na);
                if (prev == _PyJIT_NO_REF || nir->error) {
                    return 0;
                }
            }
            map[k] = prev;
            continue;
        }
        const _PyJitIns *ins = &old_ir->ins[k];
        const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
        _PyJitRef na[_PyJIT_MAX_ARGS];
        for (int i = 0; i < ins->nargs && i < _PyJIT_MAX_ARGS; i++) {
            na[i] = (oa[i] < old_n) ? map[oa[i]] : oa[i];
        }
        _PyJitIns copy = *ins;
        if (copy.keeper < old_n) {
            copy.keeper = map[copy.keeper];
        }
        map[k] = _PyJitIR_Emit(nir, &copy, na);
        if (map[k] == _PyJIT_NO_REF || nir->error) {
            return 0;
        }
    }
    _PyJitRef *trefs[MJ_MAX_TERM_REFS];
    int nt = mj_block_term_refs(b, trefs);
    for (int i = 0; i < nt; i++) {
        if (*trefs[i] < old_n) {
            *trefs[i] = map[*trefs[i]];
        }
    }
    for (uint16_t idx = 0; idx < b->nclose_ips; idx++) {
        if (b->close_ips[idx].ins_idx < old_n) {
            b->close_ips[idx].ins_idx = (uint16_t)map[b->close_ips[idx].ins_idx];
        }
    }
    nir->snaps = old_ir->snaps;
    nir->nsnaps = old_ir->nsnaps;
    nir->snaps_cap = old_ir->snaps_cap;
    b->ir = nir;
    *out_new_k = map[target_k];
    return 1;
}

static int
mj_const_fact_query(const void *ctx, uint8_t fact, const void *type,
                    _PyJitRef ref, int *out_from_in)
{
    (void)out_from_in;
    const _PyJitIR *ir = (const _PyJitIR *)ctx;
    if (ref >= ir->nins) {
        return -1;
    }
    const _PyJitIns *ins = &ir->ins[ref];
    _PyJitFactSet fs = 0;
    const void *tp = NULL;
    if (ins->op == _PyJIT_OP_trace_Const && ins->rep == _PyJIT_REP_WORD) {
        fs = mj_dom_word_const_facts(ins->imm, &tp);
    }
    else if (ins->op == _PyJIT_OP_trace_Const && ins->rep == _PyJIT_REP_F64) {
        double d;
        memcpy(&d, &ins->imm, sizeof(d));
        if (fact == _PyJIT_FACT_NOT_NAN) {
            return (d == d) ? 1 : 0;
        }
        return -1;
    }
    else {
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        int64_t ncase = _PyJitIR_Case(ins);
        for (int ei = 0; ei < info->nensures; ei++) {
            if (info->ensures[ei].ncase != ncase ||
                info->ensures[ei].subject != _PyJIT_FACT_RESULT)
            {
                continue;
            }
            const void *etp = NULL;
            fs |= mj_dom_fact_implies(info->ensures[ei].fact,
                                      info->ensures[ei].type, &etp);
            if (etp != NULL) {
                tp = etp;
            }
        }
    }
    if (fact == _PyJIT_FACT_EXACT) {
        if (type != NULL && tp != NULL) {
            return (tp == type) ? 1 : 0;
        }
        return -1;
    }
    if (fs & _PyJIT_FACT_BIT(fact)) {
        return 1;
    }
    const uint32_t classes =
        _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT) |
        _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT) |
        _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT) |
        _PyJIT_FACT_BIT(_PyJIT_FACT_TAGGED_INDEX);
    if ((fact == _PyJIT_FACT_INLINE_INT ||
         fact == _PyJIT_FACT_INLINE_FLOAT ||
         fact == _PyJIT_FACT_OBJECT ||
         fact == _PyJIT_FACT_TAGGED_INDEX) &&
        (fs & (classes & ~_PyJIT_FACT_BIT(fact))) != 0)
    {
        return 0;
    }
    if (fact == _PyJIT_FACT_INLINE_NUMBER &&
        (fs & (_PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT) |
               _PyJIT_FACT_BIT(_PyJIT_FACT_TAGGED_INDEX))) != 0)
    {
        return 0;
    }
    return -1;
}

static int
mj_simplify_block_patterns(MJMethod *m, MJBlock *b)
{
    _PyJitIR *ir = b->ir;
    int changed = 0;
    int rebuilds = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        _PyJitIns *ins = &ir->ins[k];
        uint16_t op = ins->op;
        if (op == _PyJIT_OP_trace_Const || ins->own != _PyJIT_OWN_NONE ||
            !_PyJit_Ops[op].pure || _PyJit_Ops[op].ncases != 1)
        {
            continue;
        }
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        if (ins->nargs > 0 && ins->nargs <= _PyJIT_MAX_ARGS) {
            uint64_t cv[_PyJIT_MAX_ARGS] = {0};
            int all_c = 1;
            for (int j = 0; j < ins->nargs; j++) {
                if (a[j] >= k || ir->ins[a[j]].op != _PyJIT_OP_trace_Const) {
                    all_c = 0;
                    break;
                }
                cv[j] = (uint64_t)ir->ins[a[j]].imm;
            }
            int64_t out = 0;
            if (all_c && _PyJitFold_EvalPureOp(op, cv, ins->nargs, &out)) {
                uint8_t rep = ins->rep;
                *ins = (_PyJitIns){
                    .op = _PyJIT_OP_trace_Const,
                    .rep = rep,
                    .nargs = 0,
                    .own = _PyJIT_OWN_NONE,
                    .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP,
                    .field = _PyJIT_FIELD_COUNT,
                    .imm = out,
                };
                changed = 1;
                continue;
            }
        }

        if (!_PyJitSimplify_OpHasPattern(ins->op)) {
            continue;
        }
        _PyJitFactQuery fq = {mj_const_fact_query, ir, NULL};
        _PyJitRewrite rw;
        if (!_PyJitSimplify_Pattern(ir, ins, a, &fq, &rw)) {
            continue;
        }
        if (rw.kind == _PyJIT_REWRITE_REF && rw.ref < k &&
            ir->ins[rw.ref].rep == ins->rep)
        {
            mj_replace_ref(b, (_PyJitRef)k, rw.ref);
            mj_erase_ins(ir, k);
            changed = 1;
        }
        else if (rw.kind == _PyJIT_REWRITE_CONST && rw.rep == ins->rep) {
            *ins = (_PyJitIns){
                .op = _PyJIT_OP_trace_Const,
                .rep = rw.rep,
                .nargs = 0,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .field = _PyJIT_FIELD_COUNT,
                .imm = rw.imm,
            };
            changed = 1;
        }
        else if (rw.kind == _PyJIT_REWRITE_OPS) {
            int did_inplace = 0;
            if (rw.nops == 1 && rw.ops[0].rep == ins->rep &&
                rw.ops[0].nargs <= ins->nargs)
            {
                const _PyJitRewriteOp *o = &rw.ops[0];
                int ok = 1;
                for (uint8_t j = 0; j < o->nargs; j++) {
                    if (o->args[j] >= k) {
                        ok = 0;
                        break;
                    }
                }
                if (ok) {
                    _PyJitRef *dst = &ir->operands[ins->args];
                    int same = (ins->op == o->op && ins->nargs == o->nargs &&
                                ins->field == _PyJIT_FIELD_COUNT && ins->imm == 0);
                    for (uint8_t j = 0; same && j < o->nargs; j++) {
                        if (dst[j] != o->args[j]) {
                            same = 0;
                        }
                    }
                    if (!same) {
                        ins->op = o->op;
                        ins->field = _PyJIT_FIELD_COUNT;
                        ins->imm = 0;
                        ins->nargs = o->nargs;
                        for (uint8_t j = 0; j < o->nargs; j++) {
                            dst[j] = o->args[j];
                        }
                        changed = 1;
                    }
                    did_inplace = 1;
                }
            }
            if (!did_inplace && rebuilds < 8) {
                uint32_t new_k = k;
                if (mj_rebuild_block_with_rewrite(m, b, k, &rw, &new_k)) {
                    ir = b->ir;
                    k = new_k;
                    rebuilds++;
                    changed = 1;
                }
            }
        }
    }
    return changed;
}

int
_PyMethodPass_ForwardSlots(MJMethod *m, MJPassCtx *ctx)
{
    const uint8_t *reach = (ctx->valid_an & MJ_AN_DOM) ? ctx->dt.reach : NULL;
    if (m->code == NULL || m->nblocks == 0) {
        return 0;
    }
    int nfixed = _PyCode_IRFixed(m->code);
    uint64_t lmask_lo = (nfixed >= 64) ? ~0ULL
        : (nfixed <= 0 ? 0ULL : ((UINT64_C(1) << nfixed) - 1ULL));
    uint64_t lmask_hi = (nfixed <= 64) ? 0ULL
        : (nfixed >= 128 ? ~0ULL : ((UINT64_C(1) << (nfixed - 64)) - 1ULL));
    int any = 0;
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        if ((reach != NULL && !reach[bi]) || m->blocks[bi].is_cold) {
            continue;
        }
        MJBlock *b = &m->blocks[bi];
        int has_frame_store = 0;
        int bchg = mj_forward_block_frame_slots(b, lmask_lo, lmask_hi,
                                                &has_frame_store);
        if (mj_simplify_block_patterns(m, b)) {
            bchg = 1;
        }
        /* Erase provably dead Frame.slots stores before DCE so dead producer
         * chains (such as val.FromIntScaled re-tags) are eliminated too. */
        if (has_frame_store) {
            uint8_t *skip = NULL;
            _PyMethodJit_MarkDeadFrameStores(&m->zone, b->ir, &skip);
            if (skip != NULL) {
                for (uint32_t k = 0; k < b->ir->nins; k++) {
                    if (skip[k]) {
                        mj_erase_ins(b->ir, k);
                        bchg = 1;
                    }
                }
            }
        }
        if (bchg) {
            _PyMethodOpt_DceBlock(&m->zone, b);
            any = 1;
        }
    }
    return any;
}

static int
mj_late_op_is_commutative(uint16_t op)
{
    switch (op) {
        case _PyJIT_OP_arith_Add:
        case _PyJIT_OP_arith_Mul:
        case _PyJIT_OP_arith_Or:
        case _PyJIT_OP_arith_Xor:
        case _PyJIT_OP_arith_SameBool:
        case _PyJIT_OP_arith_AddDoubles:
        case _PyJIT_OP_arith_MulDoubles:
            return 1;
        default:
            return 0;
    }
}

static int
mj_late_op_can_cse(const _PyJitIns *ins)
{
    uint16_t op = ins->op;
    if (ins->snap != _PyJIT_NO_SNAP || ins->own != _PyJIT_OWN_NONE ||
        ins->rep == _PyJIT_REP_NONE)
    {
        return 0;
    }
    if (op == _PyJIT_OP_trace_Const) {
        return 1;
    }
    if (_PyJitOp_IsBlockPrelude(op) || _PyJitOp_IsFieldOp(op) ||
        _PyJitOp_IsRawMem(op) || _PyJitOp_IsTplSlot(op) ||
        _PyJitOp_IsRc(op))
    {
        return 0;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    return info->lowering == _PyJIT_LOWER_MACHINE &&
           info->pure && info->ncases == 1 && info->effects == 0 &&
           ins->nargs <= 2;
}

static int
mj_late_ins_equal(const _PyJitIR *ir, const _PyJitIns *a, const _PyJitIns *b)
{
    if (a->op != b->op || a->rep != b->rep || a->nargs != b->nargs ||
        a->imm != b->imm || a->field != b->field)
    {
        return 0;
    }
    if (a->nargs == 0) {
        return 1;
    }
    const _PyJitRef *oa = _PyJitIR_Operands(ir, a);
    const _PyJitRef *ob = _PyJitIR_Operands(ir, b);
    if (a->nargs == 1) {
        return oa[0] == ob[0];
    }
    if (oa[0] == ob[0] && oa[1] == ob[1]) {
        return 1;
    }
    return mj_late_op_is_commutative(a->op) && oa[0] == ob[1] && oa[1] == ob[0];
}

#define MJ_LATE_MAX_FIELDS 64

typedef struct {
    uint32_t k;
    uint16_t field;
    uint8_t rep;
    _PyJitRef obj;
    int64_t imm;
} MJLateField;

static int
mj_late_field_is_cseable(uint16_t field, int64_t imm)
{
    if (field >= _PyJIT_FIELD_COUNT) {
        return 0;
    }
    if (mj_dom_field_is_init(field)) {
        return 1;
    }
    if (field == _PyJIT_FIELD_List_items) {
        return imm == -1;
    }
    if (field == _PyJIT_FIELD_Object_refcnt_full ||
        field == _PyJIT_FIELD_Object_gc_bits ||
        field == _PyJIT_FIELD_Object_ob_flags)
    {
        return 0;
    }
    const _PyJitFieldInfo *f = &_PyJit_Fields[field];
    return f->shape == _PyJIT_SHAPE_SCALAR && !f->owned &&
           f->heap_class != _PyJIT_HEAP_NONE;
}

static void
mj_late_invalidate_fields(MJLateField *fields, uint32_t *nfields,
                          const _PyJitIns *ins)
{
    uint32_t n = *nfields;
    if (n == 0) {
        return;
    }
    uint16_t op = ins->op;
    if (_PyJitOp_IsTplSlot(op) || op == _PyJIT_OP_frame_MarkDeparture ||
        op == _PyJIT_OP_fb_RecordCallTarget)
    {
        return;
    }
    if (_PyJitOp_IsFieldOp(op)) {
        if (!_PyJitOp_IsStore(op) || ins->field == _PyJIT_FIELD_Frame_slots) {
            return;
        }
        uint32_t out = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (mj_dom_field_is_init(fields[i].field) ||
                fields[i].field != ins->field)
            {
                fields[out++] = fields[i];
            }
        }
        *nfields = out;
        return;
    }
    if (_PyJitOp_IsRawMem(op)) {
        if (!_PyJitOp_IsStore(op)) {
            return;
        }
        uint32_t out = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (mj_dom_field_is_init(fields[i].field)) {
                fields[out++] = fields[i];
            }
        }
        *nfields = out;
        return;
    }
    if (op == _PyJIT_OP_own_Close) {
        if (!_PyJitClose_MayInvokeDealloc(ins)) {
            return;
        }
        uint32_t out = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (mj_dom_field_is_init(fields[i].field)) {
                fields[out++] = fields[i];
            }
        }
        *nfields = out;
        return;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (info->pure) {
        return;
    }
    if (info->reentry >= _PyJIT_REENTRY_DRAINS ||
        (info->effects & (_PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_polls |
                          _PyJIT_EFFECT_switches_frame |
                          _PyJIT_EFFECT_releases)) != 0)
    {
        uint32_t out = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (mj_dom_field_is_init(fields[i].field)) {
                fields[out++] = fields[i];
            }
        }
        *nfields = out;
        return;
    }
    if ((info->effects & _PyJIT_EFFECT_writes) != 0) {
        uint32_t out = 0;
        for (uint32_t i = 0; i < n; i++) {
            uint16_t f = fields[i].field;
            if (mj_dom_field_is_init(f) || !_PyJitOp_WritesField(op, f)) {
                fields[out++] = fields[i];
            }
        }
        *nfields = out;
    }
}

static inline int
mj_late_same_base(const _PyJitIR *ir, _PyJitRef a, _PyJitRef b)
{
    if (a == b) {
        return 1;
    }
    if (a >= ir->nins || b >= ir->nins) {
        return 0;
    }
    uint16_t oa = ir->ins[a].op;
    uint16_t ob = ir->ins[b].op;
    return (oa == ob) &&
           (oa == _PyJIT_OP_trace_Frame || oa == _PyJIT_OP_trace_Thread);
}

/* Match `trace.Guard(arith.Eq(arith.And(LoadField Thread.eval_breaker, mask), 0))`
 * or unmasked `trace.Guard(arith.Eq(LoadField Thread.eval_breaker, 0))` at `k`. */
static int
mj_late_match_eb_guard(const MJBlock *b, uint32_t k,
                       uint64_t *out_mask, int32_t *out_tgt)
{
    const _PyJitIR *ir = b->ir;
    const _PyJitIns *ins = &ir->ins[k];
    if (ins->op != _PyJIT_OP_trace_Guard || ins->nargs != 1 ||
        ins->snap == _PyJIT_NO_SNAP || ins->snap >= b->nguards)
    {
        return 0;
    }
    _PyJitRef cond = _PyJitIR_Operands(ir, ins)[0];
    if (cond >= k || ir->ins[cond].op != _PyJIT_OP_arith_Eq) {
        return 0;
    }
    _PyJitRef lhs = _PyJIT_NO_REF;
    int64_t eq_imm = 0;
    if (!_PyMethodOpt_DomExtractCmpConst(ir, &ir->ins[cond], &lhs, &eq_imm) ||
        eq_imm != 0 || lhs >= cond)
    {
        return 0;
    }
    uint64_t mask = ~UINT64_C(0);
    _PyJitRef eb_r = lhs;
    if (ir->ins[lhs].op == _PyJIT_OP_arith_And) {
        int64_t mval = 0;
        if (!_PyMethodOpt_DomExtractCmpConst(ir, &ir->ins[lhs], &eb_r, &mval) ||
            mval == 0 || eb_r >= lhs)
        {
            return 0;
        }
        mask = (uint64_t)mval;
    }
    const _PyJitIns *ebi = &ir->ins[eb_r];
    if (ebi->op != _PyJIT_OP_obj_LoadField ||
        ebi->field != _PyJIT_FIELD_Thread_eval_breaker || ebi->nargs != 1)
    {
        return 0;
    }
    _PyJitRef th = _PyJitIR_Operands(ir, ebi)[0];
    if (th >= eb_r || ir->ins[th].op != _PyJIT_OP_trace_Thread) {
        return 0;
    }
    *out_mask = mask;
    *out_tgt = b->guard_targets[ins->snap];
    return 1;
}

static int
mj_late_ins_kills_eb(const _PyJitIns *ins)
{
    uint16_t op = ins->op;
    if (op == _PyJIT_OP_own_Close) {
        return _PyJitClose_MayInvokeDealloc(ins);
    }
    if (_PyJitOp_IsTplSlot(op) || _PyJitOp_IsBlockPrelude(op)) {
        return 0;
    }
    if (_PyJitOp_IsFieldOp(op)) {
        return _PyJitOp_IsStore(op) &&
               ins->field == _PyJIT_FIELD_Thread_eval_breaker;
    }
    if (_PyJitOp_IsRawMem(op)) {
        return _PyJitOp_IsStore(op);
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    return _PyJitOp_MayRelease(op) ||
           info->reentry >= _PyJIT_REENTRY_DRAINS ||
           (info->effects & (_PyJIT_EFFECT_runs_python |
                             _PyJIT_EFFECT_polls |
                             _PyJIT_EFFECT_switches_frame |
                             _PyJIT_EFFECT_releases |
                             _PyJIT_EFFECT_raises)) != 0;
}

static int
mj_late_ins_pure_between_eb(const _PyJitIns *ins)
{
    if (ins->snap != _PyJIT_NO_SNAP || ins->own != _PyJIT_OWN_NONE) {
        return 0;
    }
    uint16_t op = ins->op;
    if (_PyJitOp_IsBlockPrelude(op) ||
        op == _PyJIT_OP_arith_And || op == _PyJIT_OP_arith_Eq)
    {
        return 1;
    }
    return _PyJitOp_IsFieldOp(op) && !_PyJitOp_IsStore(op) &&
           ins->field == _PyJIT_FIELD_Thread_eval_breaker;
}

/* Fold adjacent straight-line Thread.eval_breaker guards in `b`:
 *  - A dominating wider-or-equal mask `(eb & M1) == 0` subsumes a later
 *    `(eb & M2) == 0` with `(M2 & ~M1) == 0` when no intervening op can
 *    release, poll, run Python, invoke dealloc, or write eval_breaker.
 *  - A narrower `(eb & M1) == 0 -> T` immediately followed (with only pure
 *    eval_breaker test ops between) by `(eb & M2) == 0 -> T` with
 *    `(M1 & ~M2) == 0` is subsumed by the wider check at the same target `T`. */
static int
mj_late_fold_eb_guards(MJMethod *m, MJBlock *b)
{
    _PyJitIR *ir = b->ir;
    if (b->nguards < 2) {
        return 0;
    }
    int changed = 0;
    int32_t prev_k = -1;
    uint64_t prev_mask = 0;
    int32_t prev_tgt = -1;
    int pure_since = 0;

    for (uint32_t k = 0; k < ir->nins; k++) {
        uint64_t mask = 0;
        int32_t tgt = -1;
        if (mj_late_match_eb_guard(b, k, &mask, &tgt)) {
            if (prev_k >= 0 && (mask & ~prev_mask) == 0) {
                mj_erase_ins(ir, k);
                m->const_guards_folded++;
                b->annot_flags |= MJ_ANNOT_F_CONST_GUARD_FOLD;
                changed = 1;
                continue;
            }
            if (prev_k >= 0 && pure_since && tgt == prev_tgt &&
                (prev_mask & ~mask) == 0)
            {
                mj_erase_ins(ir, (uint32_t)prev_k);
                m->const_guards_folded++;
                b->annot_flags |= MJ_ANNOT_F_CONST_GUARD_FOLD;
                changed = 1;
            }
            prev_k = (int32_t)k;
            prev_mask = mask;
            prev_tgt = tgt;
            pure_since = 1;
            continue;
        }
        if (prev_k >= 0) {
            const _PyJitIns *ins = &ir->ins[k];
            if (mj_late_ins_kills_eb(ins)) {
                prev_k = -1;
                prev_mask = 0;
                prev_tgt = -1;
                pure_since = 0;
            }
            else if (pure_since && !mj_late_ins_pure_between_eb(ins)) {
                pure_since = 0;
            }
        }
    }
    return changed;
}

static int
mj_late_slot_stable_in_range(const _PyJitIR *ir, int slot, uint32_t lo_incl,
                             uint32_t hi_excl, uint64_t local_mask)
{
    uint64_t bit = (slot >= 0 && slot < 64) ? (1ULL << slot) : 0ULL;
    for (uint32_t k = lo_incl; k < hi_excl; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            if (sl == slot) {
                return 0;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close) {
            if ((bit & local_mask) != 0) {
                return 0;
            }
            continue;
        }
        if (_PyMethodEffects_InsMayWriteFrameSlots(ir, ins) ||
            _PyJitOp_MayRelease(ins->op))
        {
            return 0;
        }
    }
    return 1;
}

typedef struct {
    uint32_t *preds;
    uint32_t nb;
} MJLatePredCtx;

static void
mj_late_count_pred_cb(const MJBlockEdge *edge, void *vctx)
{
    MJLatePredCtx *pc = (MJLatePredCtx *)vctx;
    if (edge->target >= 0 && (uint32_t)edge->target < pc->nb) {
        pc->preds[edge->target]++;
    }
}

/* Re-propagate single-predecessor branch slot facts (inline int / inline float
 * / uncounted) onto post-PEA hot blocks that were cloned after dom_opt ran so
 * codegen seeds _PyJIT_FACT_INLINE_{INT,FLOAT} and avoids integer fallback
 * dispatch on proven-float/int arms. */
static int
mj_late_propagate_branch_slot_facts(MJMethod *m, const uint8_t *reach,
                                    uint32_t reach_nb)
{
    if (m->code == NULL || reach_nb == 0) {
        return 0;
    }
    uint32_t *preds = _PyJitZone_Alloc(&m->zone, (size_t)reach_nb * sizeof(uint32_t));
    if (preds == NULL) {
        return 0;
    }
    memset(preds, 0, (size_t)reach_nb * sizeof(uint32_t));
    MJLatePredCtx pctx = { .preds = preds, .nb = reach_nb };
    for (uint32_t bi = 0; bi < reach_nb; bi++) {
        if (reach != NULL && !reach[bi]) {
            continue;
        }
        _PyMethodOpt_BlockForEachEdge(&m->blocks[bi], mj_late_count_pred_cb, &pctx);
    }
    int nfixed = _PyCode_IRFixed(m->code);
    uint64_t local_mask = (nfixed >= 64) ? ~0ULL
        : (nfixed <= 0 ? 0ULL : ((1ULL << nfixed) - 1ULL));

    int changed = 0;
    for (uint32_t bi = 0; bi < reach_nb; bi++) {
        if ((reach != NULL && !reach[bi]) || m->blocks[bi].is_cold) {
            continue;
        }
        const MJBlock *p = &m->blocks[bi];
        if (p->term != MJ_TERM_BRANCH ||
            p->succ[0] < 0 || p->succ[1] < 0 || p->succ[0] == p->succ[1] ||
            (uint32_t)p->succ[0] >= reach_nb)
        {
            continue;
        }
        MJBlock *tb = &m->blocks[p->succ[0]];
        if (tb->is_cold || tb->py_word >= 0 || preds[p->succ[0]] != 1) {
            continue;
        }
        const _PyJitIR *pir = p->ir;
        int truth = 1;
        _PyJitRef cond = mj_dom_unwrap_bool_cond(pir, p->u.branch.cond, &truth);
        if (!truth || cond >= pir->nins) {
            continue;
        }
        const _PyJitIns *ci = &pir->ins[cond];
        const _PyJitOpInfo *info = &_PyJit_Ops[ci->op];
        const _PyJitRef *ca = _PyJitIR_Operands(pir, ci);
        for (int ti = 0; ti < info->ntests; ti++) {
            uint8_t fact = info->tests[ti].fact;
            if (fact != _PyJIT_FACT_INLINE_FLOAT &&
                fact != _PyJIT_FACT_INLINE_INT)
            {
                continue;
            }
            if (info->tests[ti].arg >= ci->nargs) {
                continue;
            }
            _PyJitRef a = ca[info->tests[ti].arg];
            int sl = -1;
            if (a >= cond || !mj_is_cur_frame_slot_load(pir, &pir->ins[a], &sl) ||
                sl < 0 || sl >= MJ_DOM_MAX_SLOTS)
            {
                continue;
            }
            uint64_t bit = 1ULL << sl;
            if (!mj_late_slot_stable_in_range(pir, sl, (uint32_t)a + 1,
                                              pir->nins, local_mask) ||
                !mj_late_slot_stable_in_range(tb->ir, sl, 0,
                                              tb->ir->nins, local_mask))
            {
                continue;
            }
            if (fact == _PyJIT_FACT_INLINE_FLOAT &&
                !(tb->always_float_slots & bit))
            {
                tb->always_float_slots |= bit;
                tb->always_uncounted_slots |= bit;
                changed = 1;
            }
            else if (fact == _PyJIT_FACT_INLINE_INT &&
                     !(tb->always_int_slots & bit))
            {
                tb->always_int_slots |= bit;
                tb->always_uncounted_slots |= bit;
                changed = 1;
            }
        }
    }
    return changed;
}

/* Post-fwd_slots late local cleanup:
 *  1. Fold val.AsDouble(val.FloatWord/DoubleWord(x)) -> x round trips.
 *  2. Local pure-op CSE + effect-aware obj.LoadField CSE (init fields survive
 *     all ops/calls; mutable scalar fields survive non-aliasing ops per .rop
 *     write effects) + constant unification.
 *  3. Erase surviving Guard(Const != 0), duplicate Guard(%cond), and redundant
 *     adjacent Thread.eval_breaker bitmask guards, then compact guards & DCE. */
int
_PyMethodPass_LateCleanup(MJMethod *m, MJPassCtx *ctx)
{
    const uint8_t *reach = (ctx->valid_an & MJ_AN_DOM) ? ctx->dt.reach : NULL;
    if (m->nblocks == 0) {
        return MJ_PASS_UNCHANGED;
    }

    int any_ir = 0;
    int any_cfg = 0;
    uint8_t proven_stk[256];
    uint32_t cse_stk[256];

    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        if ((reach != NULL && !reach[bi]) || m->blocks[bi].is_cold) {
            continue;
        }
        MJBlock *b = &m->blocks[bi];
        _PyJitIR *ir = b->ir;
        uint32_t nins = ir->nins;
        if (nins < 2) {
            continue;
        }
        uint8_t *proven = nins <= 256 ? proven_stk : _PyJitZone_Alloc(&m->zone, nins);
        uint32_t *cse_list = nins <= 256 ? cse_stk : _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(uint32_t));
        if (proven == NULL || cse_list == NULL) {
            return -1;
        }
        memset(proven, 0, nins);
        uint32_t ncse = 0;
        MJLateField fields[MJ_LATE_MAX_FIELDS];
        uint32_t nfields = 0;
        int bchg = 0;
        int guards_chg = 0;

        for (uint32_t k = 0; k < nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->op == _PyJIT_OP_trace_Guard && ins->nargs == 1) {
                _PyJitRef cond = _PyJitIR_Operands(ir, ins)[0];
                if (cond < k) {
                    const _PyJitIns *ci = &ir->ins[cond];
                    if (ci->op == _PyJIT_OP_trace_Const && ci->imm != 0) {
                        mj_erase_ins(ir, k);
                        m->const_guards_folded++;
                        b->annot_flags |= MJ_ANNOT_F_CONST_GUARD_FOLD;
                        bchg = 1;
                        guards_chg = 1;
                        continue;
                    }
                    if (proven[cond]) {
                        mj_erase_ins(ir, k);
                        bchg = 1;
                        guards_chg = 1;
                        continue;
                    }
                    proven[cond] = 1;
                }
                continue;
            }
            if (ins->op == _PyJIT_OP_val_AsDouble && ins->nargs == 1) {
                _PyJitRef w = _PyJitIR_Operands(ir, ins)[0];
                if (w < k &&
                    (ir->ins[w].op == _PyJIT_OP_val_FloatWord ||
                     ir->ins[w].op == _PyJIT_OP_val_DoubleWord) &&
                    ir->ins[w].nargs == 1)
                {
                    _PyJitRef x = _PyJitIR_Operands(ir, &ir->ins[w])[0];
                    if (x < w && ir->ins[x].rep == _PyJIT_REP_F64) {
                        mj_replace_ref(b, (_PyJitRef)k, x);
                        mj_erase_ins(ir, k);
                        bchg = 1;
                        continue;
                    }
                }
            }
            if (ins->op == _PyJIT_OP_obj_LoadField && ins->nargs == 1 &&
                ins->snap == _PyJIT_NO_SNAP && ins->own == _PyJIT_OWN_NONE &&
                ins->rep != _PyJIT_REP_NONE &&
                mj_late_field_is_cseable(ins->field, ins->imm))
            {
                _PyJitRef obj = _PyJitIR_Operands(ir, ins)[0];
                uint32_t fmatch = UINT32_MAX;
                for (uint32_t fi = 0; fi < nfields; fi++) {
                    if (fields[fi].field == ins->field &&
                        fields[fi].imm == ins->imm &&
                        fields[fi].rep == ins->rep &&
                        mj_late_same_base(ir, fields[fi].obj, obj))
                    {
                        fmatch = fields[fi].k;
                        break;
                    }
                }
                if (fmatch != UINT32_MAX) {
                    mj_replace_ref(b, (_PyJitRef)k, (_PyJitRef)fmatch);
                    mj_erase_ins(ir, k);
                    bchg = 1;
                    continue;
                }
                if (nfields < MJ_LATE_MAX_FIELDS) {
                    fields[nfields++] = (MJLateField){
                        .k = k,
                        .field = ins->field,
                        .rep = ins->rep,
                        .obj = obj,
                        .imm = ins->imm,
                    };
                }
                continue;
            }
            if (mj_late_op_can_cse(ins)) {
                /* Skip erased tombstones (Const #0 with 0 uses will be DCE'd;
                 * don't pollute cse_list with redundant zero constants, though
                 * unifying Const #0 is harmless and fast). */
                uint32_t match = UINT32_MAX;
                uint32_t scan_start = (ncse > 64) ? (ncse - 64) : 0;
                for (uint32_t ci = scan_start; ci < ncse; ci++) {
                    uint32_t pk = cse_list[ci];
                    if (mj_late_ins_equal(ir, &ir->ins[pk], ins)) {
                        match = pk;
                        break;
                    }
                }
                if (match != UINT32_MAX) {
                    mj_replace_ref(b, (_PyJitRef)k, (_PyJitRef)match);
                    mj_erase_ins(ir, k);
                    bchg = 1;
                    continue;
                }
                cse_list[ncse++] = k;
                continue;
            }
            mj_late_invalidate_fields(fields, &nfields, ins);
        }

        if (mj_late_fold_eb_guards(m, b)) {
            bchg = 1;
            guards_chg = 1;
        }
        if (guards_chg) {
            uint16_t old_ng = b->nguards;
            _PyMethodOpt_CompactBlockGuards(b);
            if (b->nguards != old_ng) {
                any_cfg = 1;
            }
        }
        if (bchg) {
            _PyMethodOpt_DceBlock(&m->zone, b);
            any_ir = 1;
        }
    }
    if (mj_late_propagate_branch_slot_facts(m, reach, m->nblocks)) {
        any_ir = 1;
    }
    if (!any_ir && !any_cfg) {
        return MJ_PASS_UNCHANGED;
    }
    return (any_ir ? MJ_PASS_CHANGED_IR : 0) |
           (any_cfg ? MJ_PASS_CHANGED_CFG : 0);
}

typedef struct {
    uint32_t *pred_count;
    uint32_t nb;
} MJSinkPredCtx;

static void
mj_sink_count_pred_cb(const MJBlockEdge *edge, void *vctx)
{
    MJSinkPredCtx *pc = (MJSinkPredCtx *)vctx;
    if (edge->target >= 0 && (uint32_t)edge->target < pc->nb) {
        pc->pred_count[edge->target]++;
    }
}

typedef struct {
    int depart_ins;
    int32_t target;
} MJKzGuardEdge;

typedef struct {
    const uint8_t *reachable;
    uint32_t *queue;
    uint8_t *in_queue;
    uint32_t cap;
    uint32_t head;
    uint32_t tail;
    uint32_t count;
} MJKzWorklist;

static inline void
mj_kz_wl_push(MJKzWorklist *wl, uint32_t b)
{
    if (wl == NULL || !wl->reachable[b] || wl->in_queue[b]) {
        return;
    }
    wl->in_queue[b] = 1;
    wl->queue[wl->tail] = b;
    wl->tail++;
    if (wl->tail == wl->cap) {
        wl->tail = 0;
    }
    wl->count++;
}

typedef struct {
    int32_t succs[MJ_MAX_CASES];
    int nsuccs;
    MJKzGuardEdge guards[MJ_MAX_BLOCK_GUARDS];
    int nguards;
    uint64_t (*kz_in)[2];
    uint32_t nb;
    MJKzWorklist *wl;
    int changed;
} MJKzEdgeCtx;

static inline void
mj_kz_meet_target(uint64_t (*kz_in)[2], uint32_t nb, int32_t target,
                  const uint64_t src[2], MJKzWorklist *wl, int *changed)
{
    if (target < 0 || (uint32_t)target >= nb) {
        return;
    }
    uint32_t t = (uint32_t)target;
    uint64_t o0 = kz_in[t][0], o1 = kz_in[t][1];
    kz_in[t][0] &= src[0];
    kz_in[t][1] &= src[1];
    if (kz_in[t][0] != o0 || kz_in[t][1] != o1) {
        *changed = 1;
        mj_kz_wl_push(wl, t);
    }
}

static void
mj_kz_collect_edge_cb(const MJBlockEdge *edge, void *vctx)
{
    MJKzEdgeCtx *ec = (MJKzEdgeCtx *)vctx;
    if (edge->target < 0 || (uint32_t)edge->target >= ec->nb) {
        return;
    }
    static const uint64_t empty_kz[2] = {0, 0};
    if (edge->kind == MJ_EDGE_SUCC) {
        if (ec->nsuccs < MJ_MAX_CASES) {
            ec->succs[ec->nsuccs++] = edge->target;
        }
        else {
            mj_kz_meet_target(ec->kz_in, ec->nb, edge->target,
                              empty_kz, ec->wl, &ec->changed);
        }
    }
    else if (edge->kind == MJ_EDGE_GUARD && edge->depart_ins >= 0 &&
             ec->nguards < MJ_MAX_BLOCK_GUARDS)
    {
        int pos = ec->nguards++;
        while (pos > 0 && ec->guards[pos - 1].depart_ins > edge->depart_ins) {
            ec->guards[pos] = ec->guards[pos - 1];
            pos--;
        }
        ec->guards[pos].depart_ins = edge->depart_ins;
        ec->guards[pos].target = edge->target;
    }
    else {
        /* MJ_EDGE_AUX (body-gate diversion, fast-call continuations, etc.) or
         * unattached guard edge (depart_ins < 0): conservatively transfer
         * empty known-zero state. */
        mj_kz_meet_target(ec->kz_in, ec->nb, edge->target,
                          empty_kz, ec->wl, &ec->changed);
    }
}

void
_PyMethodOpt_KnownZeroTransferIns(const _PyJitIR *ir, const _PyJitIns *ins,
                                  int nfixed, uint64_t kz[2])
{
    int sl = -1;
    if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
        if (sl >= nfixed && sl < MJ_DEAD_STORE_SLOTS) {
            _PyJitRef val = _PyJitIR_Operands(ir, ins)[1];
            uint64_t bit = UINT64_C(1) << (sl & 63);
            if (val < ir->nins && ir->ins[val].op == _PyJIT_OP_trace_Const &&
                ir->ins[val].imm == 0)
            {
                kz[sl >> 6] |= bit;
            }
            else {
                kz[sl >> 6] &= ~bit;
            }
        }
        return;
    }
    if (ins->op == _PyJIT_OP_obj_AddressAt &&
        ins->field == _PyJIT_FIELD_Frame_slots)
    {
        if (ins->imm >= nfixed && ins->imm < MJ_DEAD_STORE_SLOTS) {
            kz[ins->imm >> 6] &= ~(UINT64_C(1) << (ins->imm & 63));
        }
        else if (ins->imm < 0 || ins->imm >= MJ_DEAD_STORE_SLOTS) {
            kz[0] = 0;
            kz[1] = 0;
        }
        return;
    }
    if ((kz[0] | kz[1]) == 0) {
        return;
    }
    if (_PyJitOp_IsFieldOp(ins->op) && _PyJitOp_IsStore(ins->op) &&
        ins->field == _PyJIT_FIELD_Frame_slots)
    {
        kz[0] = 0;
        kz[1] = 0;
        return;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (info->binds_args || info->dead_frame ||
        ((info->effects & _PyJIT_EFFECT_writes) != 0 &&
         _PyJitOp_WritesField(ins->op, _PyJIT_FIELD_Frame_slots)) ||
        (_PyJitOp_IsRawMem(ins->op) && _PyJitOp_IsStore(ins->op) &&
         _PyMethodEffects_RawMemCanWriteFrameSlots(ir, ins)))
    {
        kz[0] = 0;
        kz[1] = 0;
    }
}

static void
mj_kz_transfer_and_meet(const MJBlock *b, int nfixed,
                        const uint64_t in_kz[2],
                        uint64_t (*kz_in)[2], uint32_t nb,
                        MJKzWorklist *wl, int *changed)
{
    uint64_t out_kz[2] = { in_kz[0], in_kz[1] };
    MJKzEdgeCtx ectx;
    ectx.nsuccs = 0;
    ectx.nguards = 0;
    ectx.kz_in = kz_in;
    ectx.nb = nb;
    ectx.wl = wl;
    ectx.changed = 0;
    _PyMethodOpt_BlockForEachEdge(b, mj_kz_collect_edge_cb, &ectx);
    *changed |= ectx.changed;

    const _PyJitIR *ir = b->ir;
    int gi = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        /* Guard edges depart BEFORE instruction k completes, routed directly
         * via MJBlockEdge.depart_ins. */
        while (gi < ectx.nguards && ectx.guards[gi].depart_ins == (int)k) {
            mj_kz_meet_target(kz_in, nb, ectx.guards[gi].target,
                              out_kz, wl, changed);
            gi++;
        }
        _PyMethodOpt_KnownZeroTransferIns(ir, &ir->ins[k], nfixed, out_kz);
    }
    while (gi < ectx.nguards) {
        static const uint64_t empty_kz[2] = {0, 0};
        mj_kz_meet_target(kz_in, nb, ectx.guards[gi].target,
                          empty_kz, wl, changed);
        gi++;
    }
    if (b->term == MJ_TERM_CASES) {
        if (mj_call_writes_slots_directly(b->u.cases.call_op)) {
            out_kz[0] = 0;
            out_kz[1] = 0;
        }
    }
    else if (b->term == MJ_TERM_SPEND_ARGS || b->term == MJ_TERM_ALLOC_INIT ||
             b->term == MJ_TERM_TAKE_ARGS || b->term == MJ_TERM_MATERIALIZE ||
             b->term == MJ_TERM_EXIT_DISPATCH || b->term == MJ_TERM_GEN_SUSPEND)
    {
        out_kz[0] = 0;
        out_kz[1] = 0;
    }
    for (int si = 0; si < ectx.nsuccs; si++) {
        mj_kz_meet_target(kz_in, nb, ectx.succs[si], out_kz, wl, changed);
    }
}

uint64_t (*
_PyMethodOpt_ComputeKnownZero(MJMethod *m, const uint8_t *reachable,
                              uint32_t nb, int32_t w0_entry_block,
                              const MJDomTree *dt_opt,
                              int nfixed, int nslots))[2]
{
    uint64_t (*kz_in)[2] = _PyJitZone_ReserveArray(&m->zone, nb, sizeof(uint64_t[2]));
    if (kz_in == NULL) {
        return NULL;
    }
    if (nb == 0) {
        return kz_in;
    }
    uint64_t temp_mask[2] = {0, 0};
    for (int s = nfixed; s < nslots; s++) {
        temp_mask[s >> 6] |= UINT64_C(1) << (s & 63);
    }

    MJDomTree local_dt;
    const MJDomTree *dt = dt_opt;
    if (dt == NULL) {
        /* Only need reachability, external-entry classification (is_must_ext),
         * warm-header marks (is_jw_hdr), and RPO order; skip IDOM, loops,
         * cold-rejoin analysis, and block summaries. */
        memset(&local_dt, 0, sizeof(local_dt));
        if (_PyMethodOpt_DomBuild(m, &local_dt, 0) > 0) {
            dt = &local_dt;
        }
    }
    int have_dom = (dt != NULL && dt->nb == nb && dt->is_must_ext != NULL);

    uint8_t *ext_entry = NULL;
    if (!have_dom) {
        ext_entry = _PyJitZone_Alloc(&m->zone, (size_t)nb);
        if (ext_entry != NULL) {
            for (uint32_t w = 0; w < m->nwords; w++) {
                if (m->winfo[w].is_head && m->winfo[w].lowered &&
                    m->winfo[w].entry_block >= 0)
                {
                    uint32_t eb = (uint32_t)m->winfo[w].entry_block;
                    if (eb < nb && (w == 0 || !m->blocks[eb].no_ext_entry)) {
                        ext_entry[eb] = 1;
                    }
                }
            }
        }
    }

    uint32_t nreach = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!reachable[bi]) {
            kz_in[bi][0] = kz_in[bi][1] = 0;
            continue;
        }
        nreach++;
        if ((int32_t)bi == w0_entry_block) {
            kz_in[bi][0] = temp_mask[0];
            kz_in[bi][1] = temp_mask[1];
        }
        else if (have_dom) {
            if (dt->is_must_ext[bi] &&
                (dt->is_jw_hdr == NULL || !dt->is_jw_hdr[bi]))
            {
                kz_in[bi][0] = kz_in[bi][1] = 0;
            }
            else {
                kz_in[bi][0] = temp_mask[0];
                kz_in[bi][1] = temp_mask[1];
            }
        }
        else if ((ext_entry != NULL && ext_entry[bi]) ||
                 (m->blocks[bi].py_word >= 0 && !m->blocks[bi].no_ext_entry))
        {
            kz_in[bi][0] = kz_in[bi][1] = 0;
        }
        else {
            kz_in[bi][0] = temp_mask[0];
            kz_in[bi][1] = temp_mask[1];
        }
        /* Conservatively clear any slot with sunk copies from predecessor. */
        for (uint8_t si = 0; si < m->blocks[bi].nsunk_copies; si++) {
            uint16_t d = m->blocks[bi].sunk_dst[si];
            if (d < MJ_DEAD_STORE_SLOTS) {
                kz_in[bi][d >> 6] &= ~(UINT64_C(1) << (d & 63));
            }
        }
    }

    /* Worklist fixpoint: seed every reachable block once (in RPO order when
     * available so forward facts settle in ~1 pass) and re-enqueue a target
     * block only when its incoming known-zero bitset strictly shrinks. */
    uint32_t *wl_q = _PyJitZone_ReserveArrayRaw(&m->zone, nb, sizeof(uint32_t));
    uint8_t *in_wl = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    if (wl_q == NULL || in_wl == NULL) {
        return NULL;
    }
    MJKzWorklist wl = {
        .reachable = reachable,
        .queue = wl_q,
        .in_queue = in_wl,
        .cap = nb,
        .head = 0,
        .tail = 0,
        .count = 0,
    };
    if (have_dom && dt->rpo_order != NULL) {
        for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
            uint32_t bi = dt->rpo_order[ri];
            if (bi < nb) {
                mj_kz_wl_push(&wl, bi);
            }
        }
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        mj_kz_wl_push(&wl, bi);
    }

    uint64_t max_iters = (nb + 2u > 64u) ? (uint64_t)(nb + 2u) : 64u;
    if (max_iters > 256u) {
        max_iters = 256u;
    }
    uint64_t max_pops = (uint64_t)(nreach ? nreach : 1u) * max_iters;
    uint64_t pops = 0;
    while (wl.count > 0 && pops < max_pops) {
        uint32_t bi = wl.queue[wl.head];
        wl.head++;
        if (wl.head == wl.cap) {
            wl.head = 0;
        }
        wl.count--;
        wl.in_queue[bi] = 0;
        pops++;
        int dummy_changed = 0;
        mj_kz_transfer_and_meet(&m->blocks[bi], nfixed, kz_in[bi],
                                kz_in, nb, &wl, &dummy_changed);
    }
    int kz_converged = (wl.count == 0);
    if (!kz_converged) {
        /* Optimistic known-zero must-analysis failed to converge; fail closed
         * by clearing all known-zero facts so no clear is erased. */
        memset(kz_in, 0, (size_t)nb * sizeof(uint64_t[2]));
    }
#if !defined(NDEBUG) || defined(Py_DEBUG)
    else {
        /* Verifier V64: confirm converged known-zero facts are a true fixpoint
         * across every reachable SUCC, mid-block GUARD, and AUX edge. */
        int verify_changed = 0;
        for (uint32_t bi = 0; bi < nb; bi++) {
            if (!reachable[bi]) {
                continue;
            }
            mj_kz_transfer_and_meet(&m->blocks[bi], nfixed, kz_in[bi],
                                    kz_in, nb, NULL, &verify_changed);
        }
        assert(!verify_changed);
    }
#endif

    /* Re-apply conservative sunk_dst clearing after fixed point. */
    for (uint32_t bi = 0; bi < nb; bi++) {
        for (uint8_t si = 0; si < m->blocks[bi].nsunk_copies; si++) {
            uint16_t d = m->blocks[bi].sunk_dst[si];
            if (d < MJ_DEAD_STORE_SLOTS) {
                kz_in[bi][d >> 6] &= ~(UINT64_C(1) << (d & 63));
            }
        }
    }
    return kz_in;
}

static int
mj_sink_is_cold_exit_only(const MJMethod *m, int32_t gt)
{
    if (gt < 0 || (uint32_t)gt >= m->nblocks || !m->blocks[gt].is_cold) {
        return 0;
    }
    const MJBlock *gb = &m->blocks[gt];
    if (gb->term >= MJ_TERM_EXIT_INTERPRET || gb->term == MJ_TERM_MATERIALIZE) {
        return 1;
    }
    if (gb->term == MJ_TERM_JUMP && gb->succ[0] >= 0 &&
        (uint32_t)gb->succ[0] < m->nblocks &&
        m->blocks[gb->succ[0]].is_cold)
    {
        MJTermKind st = m->blocks[gb->succ[0]].term;
        if (st >= MJ_TERM_EXIT_INTERPRET || st == MJ_TERM_MATERIALIZE) {
            return 1;
        }
    }
    return 0;
}

typedef struct {
    uint32_t st[MJ_MAX_SUNK_COPIES];
    uint32_t clr[MJ_MAX_SUNK_COPIES];
    uint16_t dst[MJ_MAX_SUNK_COPIES];
    uint16_t src[MJ_MAX_SUNK_COPIES];
    uint8_t  was_zero[MJ_MAX_SUNK_COPIES];
    int      n;
} MJSinkGroup;

static int
mj_sink_slot_unmodified_after(const _PyJitIR *pir, uint32_t after_k, int ssl)
{
    for (uint32_t j = after_k; j < pir->nins; j++) {
        const _PyJitIns *ji = &pir->ins[j];
        int jsl = -1;
        if (mj_is_cur_frame_slot_store(pir, ji, &jsl)) {
            if (jsl == ssl) {
                return 0;
            }
            continue;
        }
        if (ji->op == _PyJIT_OP_own_Close ||
            (ji->op == _PyJIT_OP_obj_AddressAt &&
             ji->field == _PyJIT_FIELD_Frame_slots) ||
            _PyMethodEffects_InsMayWriteFrameSlots(pir, ji))
        {
            return 0;
        }
    }
    return 1;
}

static void
mj_sink_collect_p_cands(const MJMethod *m, uint32_t pi, uint32_t bi,
                        int nfixed, MJSinkGroup *grp)
{
    const _PyJitIR *pir = m->blocks[pi].ir;
    uint64_t unc_mask = m->blocks[pi].always_uncounted_slots |
                        m->blocks[bi].always_uncounted_slots;
    uint64_t touched_after[2] = {0, 0};
    grp->n = 0;

    for (int32_t pk = (int32_t)pir->nins - 1;
         pk >= 0 && grp->n < MJ_MAX_SUNK_COPIES; pk--)
    {
        const _PyJitIns *pins = &pir->ins[pk];
        if (pins->op == _PyJIT_OP_own_Close) {
            break;
        }
        if (pins->snap != _PyJIT_NO_SNAP) {
            uint16_t g = pins->snap;
            int32_t gt = (g < m->blocks[pi].nguards)
                ? m->blocks[pi].guard_targets[g] : -1;
            if (!mj_sink_is_cold_exit_only(m, gt)) {
                break;
            }
        }
        if (pins->op == _PyJIT_OP_obj_AddressAt &&
            pins->field == _PyJIT_FIELD_Frame_slots)
        {
            break;
        }
        int wsl = -1;
        if (mj_is_cur_frame_slot_store(pir, pins, &wsl)) {
            uint64_t wbit = UINT64_C(1) << (wsl & 63);
            if (wsl >= nfixed && wsl < MJ_DEAD_STORE_SLOTS &&
                (touched_after[wsl >> 6] & wbit) == 0)
            {
                _PyJitRef v = _PyJitIR_Operands(pir, pins)[1];
                int ssl = -1;
                if (v < (uint32_t)pk &&
                    mj_is_cur_frame_slot_load(pir, &pir->ins[v], &ssl) &&
                    ssl >= 0 && ssl < 64 && ssl != wsl &&
                    (unc_mask & (UINT64_C(1) << ssl)) != 0 &&
                    mj_sink_slot_unmodified_after(pir, (uint32_t)v + 1, ssl))
                {
                    int idx = grp->n++;
                    grp->st[idx] = (uint32_t)pk;
                    grp->clr[idx] = UINT32_MAX;
                    grp->dst[idx] = (uint16_t)wsl;
                    grp->src[idx] = (uint16_t)ssl;
                    grp->was_zero[idx] = 0;
                }
            }
            touched_after[wsl >> 6] |= wbit;
            continue;
        }
        int rsl = -1;
        if (mj_is_cur_frame_slot_load(pir, pins, &rsl)) {
            if (rsl >= 0 && rsl < MJ_DEAD_STORE_SLOTS) {
                touched_after[rsl >> 6] |= UINT64_C(1) << (rsl & 63);
            }
            continue;
        }
        if (_PyMethodEffects_OpMayObserveFrameSlots(pins) ||
            _PyMethodEffects_InsMayWriteFrameSlots(pir, pins))
        {
            break;
        }
    }
}

static int
mj_sink_b_allows_cand(const _PyJitIR *bir, uint16_t T, uint16_t S,
                      uint64_t tpl_may_alias_frame)
{
    int32_t last_need_s = -1;
    for (uint32_t bk = 0; bk < bir->nins; bk++) {
        const _PyJitIns *bins = &bir->ins[bk];
        int bsl = -1;
        if (bins->snap != _PyJIT_NO_SNAP) {
            last_need_s = (int32_t)bk;
        }
        if (mj_is_cur_frame_slot_load(bir, bins, &bsl)) {
            if (bsl == (int)T) {
                last_need_s = (int32_t)bk;
            }
            continue;
        }
        if (mj_is_cur_frame_slot_store(bir, bins, &bsl)) {
            if (bsl == (int)T || bsl == (int)S) {
                return 0;
            }
            continue;
        }
        if (bins->op == _PyJIT_OP_own_Close ||
            (bins->op == _PyJIT_OP_obj_AddressAt &&
             bins->field == _PyJIT_FIELD_Frame_slots))
        {
            return 0;
        }
        if (_PyJitOp_IsRawMem(bins->op)) {
            if (!_PyJitOp_IsStore(bins->op) && bins->nargs >= 1) {
                _PyJitRef base = _PyJitIR_Operands(bir, bins)[0];
                if (base < bir->nins &&
                    bir->ins[base].op == _PyJIT_OP_obj_AddressAt &&
                    bir->ins[base].field != _PyJIT_FIELD_Frame_slots &&
                    bir->ins[base].nargs >= 1)
                {
                    _PyJitRef b0 = _PyJitIR_Operands(bir, &bir->ins[base])[0];
                    if (b0 < base &&
                        bir->ins[b0].op == _PyJIT_OP_trace_TplLoad &&
                        bir->ins[b0].imm >= 0 && bir->ins[b0].imm < 64 &&
                        (tpl_may_alias_frame & (UINT64_C(1) << bir->ins[b0].imm)) == 0)
                    {
                        continue;
                    }
                }
                if (mj_ptr_may_alias_cur_frame_slots(bir, base, 0)) {
                    return 0;
                }
            }
            continue;
        }
        if (_PyMethodEffects_OpMayObserveFrameSlots(bins)) {
            return 0;
        }
    }
    for (int32_t bk = 0; bk <= last_need_s; bk++) {
        const _PyJitIns *bins = &bir->ins[bk];
        int bsl = -1;
        if (mj_is_cur_frame_slot_store(bir, bins, &bsl) ||
            mj_is_cur_frame_slot_load(bir, bins, &bsl))
        {
            continue;
        }
        if (_PyMethodEffects_InsMayWriteFrameSlots(bir, bins)) {
            return 0;
        }
    }
    return 1;
}

static uint32_t
mj_sink_find_r_zero(const _PyJitIR *rir, uint16_t T)
{
    for (uint32_t rk = 0; rk < rir->nins; rk++) {
        const _PyJitIns *rins = &rir->ins[rk];
        if (rins->snap != _PyJIT_NO_SNAP ||
            rins->op == _PyJIT_OP_own_Close ||
            (rins->op == _PyJIT_OP_obj_AddressAt &&
             rins->field == _PyJIT_FIELD_Frame_slots))
        {
            break;
        }
        int rsl = -1;
        if (mj_is_cur_frame_slot_load(rir, rins, &rsl)) {
            if (rsl == (int)T) {
                break;
            }
            continue;
        }
        if (mj_is_cur_frame_slot_store(rir, rins, &rsl)) {
            if (rsl == (int)T) {
                _PyJitRef cv = _PyJitIR_Operands(rir, rins)[1];
                if (cv < rk && rir->ins[cv].op == _PyJIT_OP_trace_Const &&
                    rir->ins[cv].imm == 0)
                {
                    return rk;
                }
                break;
            }
            continue;
        }
        if (_PyMethodEffects_OpMayObserveFrameSlots(rins) ||
            _PyMethodEffects_InsMayWriteFrameSlots(rir, rins))
        {
            break;
        }
    }
    return UINT32_MAX;
}

static int32_t
mj_sink_emit_cold_stub(MJMethod *m, uint32_t owner_bid, int32_t gt,
                       const MJSinkGroup *grp, uint32_t mask)
{
    int32_t stub_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (stub_bid < 0) {
        return -1;
    }
    m->blocks[stub_bid].no_ext_entry = 1;
    MJBlockEmit sbe;
    uint32_t pw = (m->blocks[owner_bid].py_word >= 0)
        ? (uint32_t)m->blocks[owner_bid].py_word : 0u;
    _PyMethodJit_BeInit(&sbe, m, stub_bid, pw, MJ_FRAME_LIVE, NULL);
    for (int ci = 0; ci < grp->n; ci++) {
        if (mask & (1u << ci)) {
            _PyJitRef sv = _PyMethodJit_BeLoadHome(&sbe, grp->src[ci]);
            _PyMethodJit_BeStoreHome(&sbe, grp->dst[ci], sv);
        }
    }
    if (m->failed) {
        return -1;
    }
    m->blocks[stub_bid].term = MJ_TERM_JUMP;
    m->blocks[stub_bid].succ[0] = gt;
    return stub_bid;
}

static int
mj_sink_commit_group(MJMethod *m, uint32_t pi, uint32_t bi, uint32_t ri,
                     int nfixed, const uint64_t kz_in_p[2],
                     MJSinkGroup *grp, int *any_cfg)
{
    const _PyJitIR *pir = m->blocks[pi].ir;
    int b_guards_cold_exit = 1;
    for (uint16_t g = 0; g < m->blocks[bi].nguards; g++) {
        if (!mj_sink_is_cold_exit_only(m, m->blocks[bi].guard_targets[g])) {
            b_guards_cold_exit = 0;
            break;
        }
    }

    if (m->blocks[pi].nguards > 0) {
        uint8_t p_snap_seen[MJ_MAX_BLOCK_GUARDS];
        uint32_t p_snap_mask[MJ_MAX_BLOCK_GUARDS];
        memset(p_snap_seen, 0, sizeof(p_snap_seen));
        uint32_t bad_cands = 0;
        for (uint32_t pk = 0; pk < pir->nins; pk++) {
            uint16_t g = pir->ins[pk].snap;
            if (g == _PyJIT_NO_SNAP || g >= m->blocks[pi].nguards) {
                continue;
            }
            uint32_t mask = 0;
            for (int ci = 0; ci < grp->n; ci++) {
                if (grp->st[ci] < pk) {
                    mask |= (1u << ci);
                }
            }
            if (!p_snap_seen[g]) {
                p_snap_seen[g] = 1;
                p_snap_mask[g] = mask;
            }
            else if (p_snap_mask[g] != mask) {
                bad_cands |= (p_snap_mask[g] ^ mask);
            }
        }
        if (bad_cands != 0) {
            int w = 0;
            for (int ci = 0; ci < grp->n; ci++) {
                if ((bad_cands & (1u << ci)) == 0) {
                    grp->st[w] = grp->st[ci];
                    grp->clr[w] = grp->clr[ci];
                    grp->dst[w] = grp->dst[ci];
                    grp->src[w] = grp->src[ci];
                    grp->was_zero[w] = grp->was_zero[ci];
                    w++;
                }
            }
            grp->n = w;
            if (grp->n == 0) {
                return 0;
            }
        }
    }

    uint64_t pkz[2] = { kz_in_p[0], kz_in_p[1] };
    for (uint32_t pk = 0; pk < pir->nins; pk++) {
        for (int ci = 0; ci < grp->n; ci++) {
            if (grp->st[ci] == pk && b_guards_cold_exit) {
                uint16_t T = grp->dst[ci];
                if ((pkz[T >> 6] & (UINT64_C(1) << (T & 63))) != 0) {
                    grp->was_zero[ci] = 1;
                }
            }
        }
        _PyMethodOpt_KnownZeroTransferIns(pir, &pir->ins[pk], nfixed, pkz);
    }

    uint16_t png = m->blocks[pi].nguards;
    if (png > 0) {
        uint8_t p_snap_done[MJ_MAX_BLOCK_GUARDS];
        memset(p_snap_done, 0, sizeof(p_snap_done));
        uint32_t pir_nins = m->blocks[pi].ir->nins;
        for (uint32_t pk = 0; pk < pir_nins; pk++) {
            uint16_t g = m->blocks[pi].ir->ins[pk].snap;
            if (g == _PyJIT_NO_SNAP || g >= png || p_snap_done[g]) {
                continue;
            }
            p_snap_done[g] = 1;
            uint32_t mask = 0;
            for (int ci = 0; ci < grp->n; ci++) {
                if (grp->st[ci] < pk) {
                    mask |= (1u << ci);
                }
            }
            if (mask == 0) {
                continue;
            }
            int32_t gt = m->blocks[pi].guard_targets[g];
            int32_t stub_bid = mj_sink_emit_cold_stub(m, pi, gt, grp, mask);
            if (stub_bid < 0) {
                return -1;
            }
            m->blocks[pi].guard_targets[g] = stub_bid;
            *any_cfg = 1;
        }
    }

    _PyJitIR *bir_mut = m->blocks[bi].ir;
    _PyJitIR *pir_mut = m->blocks[pi].ir;
    _PyJitIR *rir_mut = m->blocks[ri].ir;
    for (int ci = 0; ci < grp->n; ci++) {
        uint16_t T = grp->dst[ci];
        uint16_t S = grp->src[ci];
        for (uint32_t bk = 0; bk < bir_mut->nins; bk++) {
            int bsl = -1;
            if (mj_is_cur_frame_slot_load(bir_mut, &bir_mut->ins[bk], &bsl) &&
                bsl == (int)T)
            {
                bir_mut->ins[bk].imm = (int64_t)S;
            }
        }
        mj_erase_ins(pir_mut, grp->st[ci]);
        m->dead_stores_elided++;
        m->sunk_temp_copies++;
        if (grp->was_zero[ci]) {
            mj_erase_ins(rir_mut, grp->clr[ci]);
            m->dead_stores_elided++;
        }
        uint8_t idx = m->blocks[bi].nsunk_copies++;
        m->blocks[bi].sunk_dst[idx] = T;
        m->blocks[bi].sunk_src[idx] = S;
    }
    m->blocks[pi].annot_flags |= MJ_ANNOT_F_DEAD_STORE_ELIDED;
    m->blocks[bi].annot_flags |= MJ_ANNOT_F_SUNK_TEMP_COPY;
    m->blocks[ri].annot_flags |= MJ_ANNOT_F_DEAD_STORE_ELIDED;
    _PyMethodOpt_DceBlock(&m->zone, &m->blocks[pi]);
    _PyMethodOpt_DceBlock(&m->zone, &m->blocks[ri]);

    uint16_t ng = m->blocks[bi].nguards;
    if (ng > 0) {
        int32_t orig_tgts[MJ_MAX_BLOCK_GUARDS];
        int32_t stub_tgts[MJ_MAX_BLOCK_GUARDS];
        uint16_t ndistinct = 0;
        uint32_t all_mask = (1u << grp->n) - 1u;
        for (uint16_t g = 0; g < ng; g++) {
            int32_t gt = m->blocks[bi].guard_targets[g];
            int32_t stub_bid = -1;
            for (uint16_t d = 0; d < ndistinct; d++) {
                if (orig_tgts[d] == gt) {
                    stub_bid = stub_tgts[d];
                    break;
                }
            }
            if (stub_bid < 0) {
                stub_bid = mj_sink_emit_cold_stub(m, bi, gt, grp, all_mask);
                if (stub_bid < 0) {
                    return -1;
                }
                orig_tgts[ndistinct] = gt;
                stub_tgts[ndistinct] = stub_bid;
                ndistinct++;
            }
            m->blocks[bi].guard_targets[g] = stub_bid;
        }
        if (ndistinct > 0) {
            *any_cfg = 1;
        }
    }
    return 1;
}

static uint64_t
mj_sink_compute_tpl_alias_mask(const MJMethod *m, const uint8_t *reach,
                               uint32_t reach_nb)
{
    uint64_t tpl_may_alias_frame = 0;
    for (uint32_t bi = 0; bi < reach_nb; bi++) {
        if (!reach[bi]) {
            continue;
        }
        const _PyJitIR *ir = m->blocks[bi].ir;
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1 &&
                ins->imm >= 0 && ins->imm < 64)
            {
                _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
                if (v < ir->nins && ir->ins[v].rep == _PyJIT_REP_PTR &&
                    mj_ptr_may_alias_cur_frame_slots(ir, v, 0))
                {
                    tpl_may_alias_frame |= UINT64_C(1) << ins->imm;
                }
            }
        }
        if (m->blocks[bi].term == MJ_TERM_CASES) {
            for (int ci = 0; ci < m->blocks[bi].u.cases.ncases; ci++) {
                int16_t ps = m->blocks[bi].u.cases.payload_slot[ci];
                if (ps >= 0 && ps < 64) {
                    tpl_may_alias_frame |= UINT64_C(1) << ps;
                }
                int16_t ss = m->blocks[bi].u.cases.second_slot[ci];
                if (ss >= 0 && ss < 64) {
                    tpl_may_alias_frame |= UINT64_C(1) << ss;
                }
            }
        }
    }
    return tpl_may_alias_frame;
}

/* Recovery-aware dead temp-copy store sinking; never treats own.Close (even
 * with _PyJIT_CLOSE_NODRAIN) as frame-stable or non-observing. */
int
_PyMethodPass_SinkTempCopies(MJMethod *m, MJPassCtx *ctx)
{
    uint32_t orig_nb = m->nblocks;
    if (orig_nb < 3 || m->code == NULL) {
        return MJ_PASS_UNCHANGED;
    }
    int nfixed = _PyCode_IRFixed(m->code);
    const _PyCodeIR *cir = _PyCode_IR(m->code);
    int nslots = (cir != NULL) ? (int)cir->nslots : 0;
    if (nslots > MJ_DEAD_STORE_SLOTS) {
        nslots = MJ_DEAD_STORE_SLOTS;
    }
    if (nfixed >= nslots) {
        return MJ_PASS_UNCHANGED;
    }

    const MJDomTree *dt = (ctx != NULL && (ctx->valid_an & MJ_AN_DOM) &&
                           ctx->dt.nb == orig_nb && ctx->dt.reach != NULL)
        ? &ctx->dt : NULL;
    const uint8_t *reach;
    if (dt != NULL) {
        reach = dt->reach;
    }
    else {
        uint8_t *reach_buf = _PyJitZone_Alloc(&m->zone, (size_t)orig_nb);
        uint32_t *bfs_q = _PyJitZone_ReserveArrayRaw(&m->zone, orig_nb, sizeof(uint32_t));
        if (reach_buf == NULL || bfs_q == NULL) {
            return -1;
        }
        _PyMethodJit_ComputeReachability(m, reach_buf, bfs_q);
        reach = reach_buf;
    }
    uint32_t *pred_count = _PyJitZone_ReserveArray(&m->zone, orig_nb, sizeof(uint32_t));
    if (pred_count == NULL) {
        return -1;
    }

    int32_t w0_entry = (m->nwords > 0 && m->winfo[0].is_head && m->winfo[0].lowered)
        ? m->winfo[0].entry_block : -1;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered &&
            m->winfo[w].entry_block >= 0)
        {
            uint32_t eb = (uint32_t)m->winfo[w].entry_block;
            if (eb < orig_nb && (w == 0 || !m->blocks[eb].no_ext_entry)) {
                pred_count[eb]++;
            }
        }
    }
    MJSinkPredCtx pctx = { .pred_count = pred_count, .nb = orig_nb };
    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        if (reach[bi]) {
            _PyMethodOpt_BlockForEachEdge(&m->blocks[bi], mj_sink_count_pred_cb, &pctx);
        }
    }

    uint64_t (*kz_in)[2] = _PyMethodOpt_ComputeKnownZero(
        m, reach, orig_nb, w0_entry, dt, nfixed, nslots);
    if (kz_in == NULL) {
        return -1;
    }

    uint64_t tpl_may_alias_frame = mj_sink_compute_tpl_alias_mask(m, reach, orig_nb);
    int any_ir = 0;
    int any_cfg = 0;

    for (uint32_t pi = 0; pi < orig_nb; pi++) {
        if (!reach[pi] || m->blocks[pi].is_cold ||
            m->blocks[pi].term != MJ_TERM_JUMP ||
            m->blocks[pi].fast_drain_after ||
            m->blocks[pi].has_fast_ret != 0 ||
            _PyMethodOpt_BlockHasAuxEdges(&m->blocks[pi]))
        {
            continue;
        }
        int32_t b_id = m->blocks[pi].succ[0];
        if (b_id < 0 || (uint32_t)b_id >= orig_nb || (uint32_t)b_id == pi) {
            continue;
        }
        uint32_t bi = (uint32_t)b_id;
        if (m->blocks[bi].is_cold || !m->blocks[bi].no_ext_entry ||
            pred_count[bi] != 1 || m->blocks[bi].term != MJ_TERM_JUMP ||
            m->blocks[bi].fast_drain_after || m->blocks[bi].has_fast_ret != 0 ||
            _PyMethodOpt_BlockHasAuxEdges(&m->blocks[bi]) ||
            m->blocks[bi].nsunk_copies != 0)
        {
            continue;
        }
        int32_t r_id = m->blocks[bi].succ[0];
        if (r_id < 0 || (uint32_t)r_id >= orig_nb ||
            (uint32_t)r_id == pi || (uint32_t)r_id == bi)
        {
            continue;
        }
        uint32_t ri = (uint32_t)r_id;
        if (m->blocks[ri].is_cold || !m->blocks[ri].no_ext_entry ||
            pred_count[ri] != 1 || m->blocks[ri].has_body_gate ||
            m->blocks[ri].fast_drain_after || m->blocks[ri].has_fast_ret != 0 ||
            _PyMethodOpt_BlockHasAuxEdges(&m->blocks[ri]))
        {
            continue;
        }
        int all_guards_cold = 1;
        for (uint16_t g = 0; g < m->blocks[bi].nguards; g++) {
            int32_t gt = m->blocks[bi].guard_targets[g];
            if (gt < 0 || (uint32_t)gt >= m->nblocks || !m->blocks[gt].is_cold) {
                all_guards_cold = 0;
                break;
            }
        }
        if (!all_guards_cold) {
            continue;
        }

        MJSinkGroup grp;
        mj_sink_collect_p_cands(m, pi, bi, nfixed, &grp);
        if (grp.n == 0) {
            continue;
        }
        int kept = 0;
        for (int ci = 0; ci < grp.n; ci++) {
            if (!mj_sink_b_allows_cand(m->blocks[bi].ir, grp.dst[ci], grp.src[ci],
                                       tpl_may_alias_frame))
            {
                continue;
            }
            uint32_t clr_k = mj_sink_find_r_zero(m->blocks[ri].ir, grp.dst[ci]);
            if (clr_k == UINT32_MAX) {
                continue;
            }
            grp.st[kept] = grp.st[ci];
            grp.clr[kept] = clr_k;
            grp.dst[kept] = grp.dst[ci];
            grp.src[kept] = grp.src[ci];
            grp.was_zero[kept] = 0;
            kept++;
        }
        grp.n = kept;
        if (grp.n == 0) {
            continue;
        }
        int rc = mj_sink_commit_group(m, pi, bi, ri, nfixed, kz_in[pi],
                                      &grp, &any_cfg);
        if (rc < 0) {
            return -1;
        }
        if (rc > 0) {
            any_ir = 1;
        }
    }

    if (!any_ir && !any_cfg) {
        return MJ_PASS_UNCHANGED;
    }
    return (any_ir ? MJ_PASS_CHANGED_IR : 0) |
           (any_cfg ? MJ_PASS_CHANGED_CFG : 0);
}

/* Check whether block `b` is a pure FbHeader.counter tick block (e.g. from
 * Binary.Generic) that reads/writes no frame slots and jumps to b->succ[0]. */
static int
mj_is_pure_fb_tick_block(const MJBlock *b)
{
    if (b->is_cold || b->term != MJ_TERM_JUMP || b->succ[0] < 0) {
        return 0;
    }
    const _PyJitIR *ir = b->ir;
    int saw_fb = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        switch (ins->op) {
            case _PyJIT_OP_trace_Const:
            case _PyJIT_OP_arith_Le:
            case _PyJIT_OP_arith_Sub:
            case _PyJIT_OP_trace_Guard:
                break;
            case _PyJIT_OP_obj_LoadField:
            case _PyJIT_OP_obj_StoreField:
                if (ins->field != _PyJIT_FIELD_FbHeader_counter) {
                    return 0;
                }
                saw_fb = 1;
                break;
            default:
                return 0;
        }
    }
    return saw_fb;
}

/* Extract non-negative int51 constant mask M (0 <= M <= Py_INT_MAX) from a
 * trace.Const holding an inline PyValue word. */
static int
mj_const_inline_int51_mask(const _PyJitIR *ir, _PyJitRef r, int64_t *out_mask)
{
    if (r >= ir->nins || ir->ins[r].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    PyValueBorrow v = {(uint64_t)ir->ins[r].imm};
    if (!PyValue_IsInlineInt(v)) {
        return 0;
    }
    int64_t m = PyValue_InlineInt64(v);
    if (m < 0 || m > Py_INT_MAX) {
        return 0;
    }
    *out_mask = m;
    return 1;
}

/* Extract non-negative int51 mask M from a Scaled51 operand (either
 * val.IntScaled(const_inline_int) or a trace.Const holding M << Py_INT_SHIFT). */
static int
mj_scaled_const_mask(const _PyJitIR *ir, _PyJitRef r, int64_t *out_mask)
{
    if (r >= ir->nins) {
        return 0;
    }
    const _PyJitIns *ins = &ir->ins[r];
    if (ins->op == _PyJIT_OP_val_IntScaled && ins->nargs == 1) {
        return mj_const_inline_int51_mask(ir, _PyJitIR_Operands(ir, ins)[0], out_mask);
    }
    if (ins->op == _PyJIT_OP_trace_Const && ins->rep == _PyJIT_REP_SCALED) {
        int64_t s = ins->imm;
        if (s < 0 || (s & (((int64_t)1 << Py_INT_SHIFT) - 1)) != 0) {
            return 0;
        }
        int64_t m = s >> Py_INT_SHIFT;
        if (m < 0 || m > Py_INT_MAX) {
            return 0;
        }
        *out_mask = m;
        return 1;
    }
    return 0;
}

/* Shared soundness guard for any peephole that mutates a value stored in
 * Frame.slots[slot] prior to a downstream consumer: proves that Frame.slots[slot]
 * is overwritten/cleared inside `b` starting at `start_k` with ZERO intervening
 * deopt guards (except an optional proven-redundant `allow_guard_k`), raising
 * ops, or frame-slot observers. */
int
_PyMethodOpt_SlotConsumedBeforeGuard(const MJBlock *b, int slot,
                                     uint32_t start_k,
                                     int32_t allow_guard_k,
                                     int32_t *out_load_k,
                                     int32_t *out_clear_k)
{
    const _PyJitIR *ir = b->ir;
    int32_t load_k = -1;
    int32_t clear_k = -1;

    for (uint32_t k = start_k; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl) && sl == slot) {
            clear_k = (int32_t)k;
            break;
        }
        if (mj_is_cur_frame_slot_load(ir, ins, &sl) && sl == slot) {
            if (load_k < 0) {
                load_k = (int32_t)k;
            }
            continue;
        }
        if (ins->snap != _PyJIT_NO_SNAP && (int32_t)k != allow_guard_k) {
            return 0;
        }
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        if ((info->effects & (_PyJIT_EFFECT_raises |
                              _PyJIT_EFFECT_runs_python |
                              _PyJIT_EFFECT_polls |
                              _PyJIT_EFFECT_switches_frame)) != 0 ||
            info->reentry >= _PyJIT_REENTRY_DRAINS)
        {
            return 0;
        }
        if (ins->op == _PyJIT_OP_own_Close &&
            _PyJitClose_MayInvokeDealloc(ins))
        {
            return 0;
        }
        if (_PyMethodEffects_OpMayObserveFrameSlots(ins)) {
            return 0;
        }
    }
    if (clear_k < 0) {
        return 0;
    }
    if (out_load_k != NULL) {
        *out_load_k = load_k;
    }
    if (out_clear_k != NULL) {
        *out_clear_k = clear_k;
    }
    return 1;
}

typedef struct {
    int32_t ld_k;
    int32_t both_k;
    int32_t guard_k;
    int32_t scaled_k;
    int32_t and_k;
    int32_t from_k;
    int32_t clear_k;
    int     and_uses;
    int64_t mask;
} MJMaskConsumeInfo;

/* Check whether `b` consumes Frame.slots[tmp_slot] solely as one operand of
 * `(tmp & M)` with constant 0 <= M <= Py_INT_MAX and then clears/overwrites
 * Frame.slots[tmp_slot] before ANY deopt guard (except the single redundant
 * BothInlineInt(ld_k, const_inline_int) guard), raising op, or observer. */
static int
mj_block_consumes_slot_and_mask(const MJBlock *b, int tmp_slot,
                                MJMaskConsumeInfo *out)
{
    if (b->is_cold) {
        return 0;
    }
    const _PyJitIR *ir = b->ir;
    MJMaskConsumeInfo info = {
        .ld_k = -1, .both_k = -1, .guard_k = -1, .scaled_k = -1,
        .and_k = -1, .from_k = -1, .clear_k = -1, .and_uses = 0, .mask = -1,
    };

    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        int sl = -1;
        if (mj_is_cur_frame_slot_load(ir, ins, &sl) && sl == tmp_slot) {
            if (info.ld_k >= 0 || info.clear_k >= 0) {
                return 0;
            }
            info.ld_k = (int32_t)k;
            continue;
        }
        if (info.ld_k < 0) {
            continue;
        }
        if (info.clear_k < 0 && mj_is_cur_frame_slot_store(ir, ins, &sl) &&
            sl == tmp_slot)
        {
            if (info.and_k < 0) {
                return 0;
            }
            if ((a[1] < k && ir->ins[a[1]].op == _PyJIT_OP_trace_Const &&
                 ir->ins[a[1]].imm == 0) ||
                (info.from_k >= 0 && a[1] == (_PyJitRef)info.from_k))
            {
                info.clear_k = (int32_t)k;
                continue;
            }
            return 0;
        }
        if (ins->keeper == (_PyJitRef)info.ld_k ||
            (info.from_k >= 0 && ins->keeper == (_PyJitRef)info.from_k))
        {
            return 0;
        }
        for (int j = 0; j < ins->nargs; j++) {
            if (a[j] == (_PyJitRef)info.ld_k) {
                if (ins->op == _PyJIT_OP_val_BothInlineInt && ins->nargs == 2) {
                    if (info.both_k == (int32_t)k) {
                        continue;
                    }
                    if (info.both_k < 0) {
                        _PyJitRef other = (j == 0) ? a[1] : a[0];
                        int64_t dummy_m = 0;
                        if (other == (_PyJitRef)info.ld_k ||
                            mj_const_inline_int51_mask(ir, other, &dummy_m))
                        {
                            info.both_k = (int32_t)k;
                            continue;
                        }
                    }
                    return 0;
                }
                if (ins->op == _PyJIT_OP_val_IntScaled && info.scaled_k < 0) {
                    info.scaled_k = (int32_t)k;
                    continue;
                }
                return 0;
            }
            if (info.both_k >= 0 && a[j] == (_PyJitRef)info.both_k &&
                ins->op == _PyJIT_OP_trace_Guard && ins->nargs == 1 &&
                info.guard_k < 0)
            {
                info.guard_k = (int32_t)k;
                continue;
            }
            if (info.scaled_k >= 0 && a[j] == (_PyJitRef)info.scaled_k) {
                if (ins->op == _PyJIT_OP_arith_And && ins->nargs == 2 &&
                    info.and_k < 0)
                {
                    _PyJitRef other = (j == 0) ? a[1] : a[0];
                    if (mj_scaled_const_mask(ir, other, &info.mask)) {
                        info.and_k = (int32_t)k;
                        continue;
                    }
                }
                return 0;
            }
            if (info.and_k >= 0 && a[j] == (_PyJitRef)info.and_k) {
                info.and_uses++;
                if (info.from_k < 0 && ins->op == _PyJIT_OP_val_FromIntScaled &&
                    ins->nargs == 1)
                {
                    info.from_k = (int32_t)k;
                }
            }
        }
    }
    if (info.clear_k < 0 || info.and_k < 0 || info.mask < 0) {
        return 0;
    }
    /* Prove zero intervening guards (e.g. LoadGlobal dict-version guard),
     * raising ops, or frame-slot observers anywhere from block entry to clear_k. */
    int32_t v_load_k = -1, v_clear_k = -1;
    if (!_PyMethodOpt_SlotConsumedBeforeGuard(
            b, tmp_slot, 0, info.guard_k, &v_load_k, &v_clear_k) ||
        v_load_k != info.ld_k || v_clear_k != info.clear_k)
    {
        return 0;
    }
    /* Make sure ld_k / scaled_k do not escape through the terminator. */
    _PyJitRef *trefs[MJ_MAX_TERM_REFS];
    int nt = mj_block_term_refs((MJBlock *)b, trefs);
    for (int i = 0; i < nt; i++) {
        if (*trefs[i] == (_PyJitRef)info.ld_k ||
            (info.scaled_k >= 0 && *trefs[i] == (_PyJitRef)info.scaled_k))
        {
            return 0;
        }
    }
    *out = info;
    return 1;
}

/* Extract a signed int51 constant from a Scaled51 operand (either
 * val.IntScaled(const_inline_int) or trace.Const(SCALED)). */
static int
mj_scaled_const_i64(const _PyJitIR *ir, _PyJitRef r, int64_t *out_val)
{
    if (r >= ir->nins) {
        return 0;
    }
    const _PyJitIns *ins = &ir->ins[r];
    if (ins->op == _PyJIT_OP_val_IntScaled && ins->nargs == 1) {
        _PyJitRef src = _PyJitIR_Operands(ir, ins)[0];
        if (src < ir->nins && ir->ins[src].op == _PyJIT_OP_trace_Const) {
            PyValueBorrow v = {(uint64_t)ir->ins[src].imm};
            if (PyValue_IsInlineInt(v)) {
                *out_val = PyValue_InlineInt64(v);
                return 1;
            }
        }
        return 0;
    }
    if (ins->op == _PyJIT_OP_trace_Const && ins->rep == _PyJIT_REP_SCALED) {
        *out_val = Py_ARITHMETIC_RIGHT_SHIFT(int64_t, ins->imm, Py_INT_SHIFT);
        return 1;
    }
    return 0;
}

/* Rewrite `b` replacing `mul_k` (arith.MulChecked(a, b) with snap `mul_snap`)
 * with 64-bit wrapping `(ScaledIndex(a) * ScaledIndex(b)) & mask`, removing
 * its overflow guard.  When `and_k >= 0` (same-block Case 1), also elides
 * the redundant `arith.And` at `and_k`. */
static int
mj_rewrite_mul_checked_masked(MJMethod *m, MJBlock *b, uint32_t mul_k,
                              int32_t from_k, int32_t and_k, int64_t mask)
{
    _PyJitIR *old_ir = b->ir;
    uint32_t old_n = old_ir->nins;
    if (old_n + 8 >= _PyJIT_MAX_INS) {
        return 0;
    }
    uint16_t mul_snap = old_ir->ins[mul_k].snap;
    if (mul_snap == _PyJIT_NO_SNAP || mul_snap >= b->nguards) {
        return 0;
    }
    _PyJitIR *nir = _PyJitIR_New(&m->zone, 0);
    _PyJitRef *map = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(_PyJitRef));
    if (nir == NULL || map == NULL) {
        return -1;
    }
    _PyJitRef masked_word_ref = _PyJIT_NO_REF;
    for (uint32_t k = 0; k < old_n; k++) {
        const _PyJitIns *ins = &old_ir->ins[k];
        const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
        if (k == mul_k) {
            _PyJitRef a0 = map[oa[0]];
            _PyJitRef a1 = map[oa[1]];
            _PyJitRef dummy = 0;
            _PyJitIns i_au = {
                .op = _PyJIT_OP_val_ScaledIndex, .rep = _PyJIT_REP_SIZE,
                .nargs = 1, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            };
            int64_t cval = 0;
            _PyJitRef r_au;
            if (mj_scaled_const_i64(old_ir, oa[0], &cval)) {
                _PyJitIns i_c0 = {
                    .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_I64,
                    .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                    .imm = cval,
                };
                r_au = _PyJitIR_Emit(nir, &i_c0, &dummy);
            }
            else {
                r_au = _PyJitIR_Emit(nir, &i_au, &a0);
            }
            _PyJitRef r_bu;
            if (mj_scaled_const_i64(old_ir, oa[1], &cval)) {
                _PyJitIns i_c1 = {
                    .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_I64,
                    .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                    .imm = cval,
                };
                r_bu = _PyJitIR_Emit(nir, &i_c1, &dummy);
            }
            else {
                r_bu = _PyJitIR_Emit(nir, &i_au, &a1);
            }
            _PyJitRef mul_args[2] = {r_au, r_bu};
            _PyJitIns i_mul = {
                .op = _PyJIT_OP_arith_Mul, .rep = _PyJIT_REP_I64,
                .nargs = 2, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            };
            _PyJitRef r_prod = _PyJitIR_Emit(nir, &i_mul, mul_args);
            _PyJitIns i_cm = {
                .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_I64,
                .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                .imm = mask,
            };
            _PyJitRef r_cm = _PyJitIR_Emit(nir, &i_cm, &dummy);
            _PyJitRef and_args[2] = {r_prod, r_cm};
            _PyJitIns i_and = {
                .op = _PyJIT_OP_arith_And, .rep = _PyJIT_REP_I64,
                .nargs = 2, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            };
            _PyJitRef r_masked = _PyJitIR_Emit(nir, &i_and, and_args);
            _PyJitIns i_fi = {
                .op = _PyJIT_OP_val_FromInlineInt, .rep = _PyJIT_REP_WORD,
                .nargs = 1, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            };
            masked_word_ref = _PyJitIR_Emit(nir, &i_fi, &r_masked);
            _PyJitIns i_sc = {
                .op = _PyJIT_OP_val_IntScaled, .rep = _PyJIT_REP_SCALED,
                .nargs = 1, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            };
            map[k] = _PyJitIR_Emit(nir, &i_sc, &masked_word_ref);
            if (map[k] == _PyJIT_NO_REF || nir->error) {
                return -1;
            }
            continue;
        }
        if (from_k >= 0 && k == (uint32_t)from_k && masked_word_ref != _PyJIT_NO_REF) {
            map[k] = masked_word_ref;
            continue;
        }
        if (and_k >= 0 && k == (uint32_t)and_k) {
            map[k] = map[mul_k];
            continue;
        }
        assert(ins->nargs <= _PyJIT_MAX_ARGS);
        _PyJitRef na[_PyJIT_MAX_ARGS];
        for (int i = 0; i < ins->nargs && i < _PyJIT_MAX_ARGS; i++) {
            na[i] = (oa[i] < old_n) ? map[oa[i]] : oa[i];
        }
        _PyJitIns copy = *ins;
        if (copy.keeper < old_n) {
            copy.keeper = map[copy.keeper];
        }
        if (copy.snap != _PyJIT_NO_SNAP && copy.snap > mul_snap) {
            copy.snap--;
        }
        map[k] = _PyJitIR_Emit(nir, &copy, na);
        if (map[k] == _PyJIT_NO_REF || nir->error) {
            return -1;
        }
    }
    _PyJitRef *trefs[MJ_MAX_TERM_REFS];
    int nt = mj_block_term_refs(b, trefs);
    for (int i = 0; i < nt; i++) {
        if (*trefs[i] < old_n) {
            *trefs[i] = map[*trefs[i]];
        }
    }
    for (uint16_t ci = 0; ci < b->nclose_ips; ci++) {
        if (b->close_ips[ci].ins_idx < old_n) {
            b->close_ips[ci].ins_idx = (uint16_t)map[b->close_ips[ci].ins_idx];
        }
    }
    /* Compact snaps and guard_targets by removing mul_snap. */
    for (uint16_t g = mul_snap; g + 1 < b->nguards; g++) {
        b->guard_targets[g] = b->guard_targets[g + 1];
        old_ir->snaps[g] = old_ir->snaps[g + 1];
    }
    nir->snaps = old_ir->snaps;
    nir->nsnaps = old_ir->nsnaps - 1;
    nir->snaps_cap = old_ir->snaps_cap;
    b->nguards = (uint16_t)nir->nsnaps;
    b->ir = nir;
    _PyMethodOpt_DceBlock(&m->zone, b);
    return 1;
}

typedef struct {
    int32_t target;
    int     cnt;
} MJPredTargetCtx;

static void
mj_count_target_cb(const MJBlockEdge *edge, void *vctx)
{
    MJPredTargetCtx *pc = (MJPredTargetCtx *)vctx;
    if (edge->target == pc->target) {
        pc->cnt++;
    }
}

/* Count incoming edges (succ[], guard_targets[], aux_edges) to `target` from
 * all blocks except `ignore1` and `ignore2`. */
static int
mj_count_preds_excluding(const MJMethod *m, int32_t target,
                         int32_t ignore1, int32_t ignore2)
{
    MJPredTargetCtx pc = { .target = target, .cnt = 0 };
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        if ((int32_t)bi == ignore1 || (int32_t)bi == ignore2) {
            continue;
        }
        _PyMethodOpt_BlockForEachEdge(&m->blocks[bi], mj_count_target_cb, &pc);
    }
    return pc.cnt;
}

/* Append `and_b`'s body (with the redundant `BothInlineInt` guard and
 * `arith.And` + `FromIntScaled` elided) directly into `b` when `and_b` has no
 * other guards and terminates in MJ_TERM_JUMP; otherwise, if `and_b` has `b`
 * as sole predecessor, simplify `and_b` in place.  Leaves `and_b` untouched
 * whenever external rejoin paths (e.g. Binary.Generic tick block) still reach
 * `and_b`. */
static int
mj_elide_redundant_and_block(MJMethod *m, const MJDomTree *dt,
                             int32_t b_id, int32_t ovf_bid, int32_t ovf_ok,
                             int32_t next_bid, int bypass_tick,
                             int32_t and_bid, const MJMaskConsumeInfo *mi)
{
    if (mi->from_k < 0 || mi->and_uses != 1) {
        return 0;
    }
    MJBlock *b = &m->blocks[b_id];
    MJBlock *and_b = &m->blocks[and_bid];
    if (and_b->has_body_gate ||
        mj_ref_used_by_term(and_b, (_PyJitRef)mi->and_k))
    {
        return 0;
    }
    /* Fast path 1: inline guardless JUMP `and_b` directly into `b` so
     * ForwardSlots can also forward `ld_k` and eliminate the temp-slot store
     * without disturbing `and_b` for any external rejoin path. */
    uint16_t expected_guards = (mi->guard_k >= 0) ? 1u : 0u;
    if (and_b->term == MJ_TERM_JUMP && and_b->succ[0] >= 0 &&
        and_b->nguards == expected_guards &&
        and_b->has_fast_ret == 0 && !_PyMethodOpt_BlockHasAuxEdges(and_b) &&
        b->ir->nins + and_b->ir->nins + 4u < _PyJIT_MAX_INS)
    {
        const _PyJitIR *air = and_b->ir;
        uint32_t an = air->nins;
        _PyJitRef *amap = _PyJitZone_Alloc(&m->zone, (size_t)an * sizeof(_PyJitRef));
        if (amap == NULL) {
            return -1;
        }
        for (uint32_t k = 0; k < an; k++) {
            amap[k] = _PyJIT_NO_REF;
        }
        for (uint32_t k = 0; k < an; k++) {
            if ((int32_t)k == mi->guard_k) {
                continue;
            }
            if ((int32_t)k == mi->from_k) {
                amap[k] = amap[mi->ld_k];
                continue;
            }
            const _PyJitIns *ins = &air->ins[k];
            const _PyJitRef *oa = _PyJitIR_Operands(air, ins);
            assert(ins->nargs <= _PyJIT_MAX_ARGS);
            _PyJitRef na[_PyJIT_MAX_ARGS];
            for (int i = 0; i < ins->nargs && i < _PyJIT_MAX_ARGS; i++) {
                na[i] = (oa[i] < an && amap[oa[i]] != _PyJIT_NO_REF)
                    ? amap[oa[i]] : oa[i];
            }
            _PyJitIns copy = *ins;
            copy.snap = _PyJIT_NO_SNAP;
            if (copy.keeper < an && amap[copy.keeper] != _PyJIT_NO_REF) {
                copy.keeper = amap[copy.keeper];
            }
            amap[k] = _PyJitIR_Emit(b->ir, &copy, na);
            if (amap[k] == _PyJIT_NO_REF || b->ir->error) {
                return -1;
            }
        }
        if (and_b->nclose_ips > 0) {
            uint16_t need = (uint16_t)(b->nclose_ips + and_b->nclose_ips);
            if (need > b->close_ips_cap) {
                MJCloseIp *nc = _PyJitZone_Alloc(
                    &m->zone, (size_t)need * sizeof(MJCloseIp));
                if (nc == NULL) {
                    return -1;
                }
                if (b->nclose_ips > 0) {
                    memcpy(nc, b->close_ips,
                           (size_t)b->nclose_ips * sizeof(MJCloseIp));
                }
                b->close_ips = nc;
                b->close_ips_cap = need;
            }
            for (uint16_t ci = 0; ci < and_b->nclose_ips; ci++) {
                uint16_t oi = and_b->close_ips[ci].ins_idx;
                if (oi < an && amap[oi] != _PyJIT_NO_REF) {
                    b->close_ips[b->nclose_ips++] = (MJCloseIp){
                        .ins_idx = (uint16_t)amap[oi],
                        .py_word = and_b->close_ips[ci].py_word,
                    };
                }
            }
        }
        b->succ[0] = and_b->succ[0];
        _PyMethodOpt_DceBlock(&m->zone, b);
        return 1;
    }

    /* Fast path 2: in-place elision when `b` is the sole remaining live
     * predecessor of `and_bid` and external entry can be disabled. */
    if (dt == NULL || dt->is_must_ext[and_bid] || and_b->py_word == 0 ||
        (and_b->py_word > 0 && m->winfo[and_b->py_word].is_exc_handler))
    {
        return 0;
    }
    if (mj_count_preds_excluding(m, ovf_bid, -1, -1) != 0 ||
        mj_count_preds_excluding(m, ovf_ok, ovf_bid, -1) != 0)
    {
        return 0;
    }
    int32_t ign2 = -1;
    if (bypass_tick) {
        if (dt->is_must_ext[next_bid] ||
            m->blocks[next_bid].py_word <= 0 ||
            m->winfo[m->blocks[next_bid].py_word].is_exc_handler ||
            mj_count_preds_excluding(m, next_bid, ovf_ok, -1) != 0)
        {
            return 0;
        }
        ign2 = next_bid;
    }
    if (mj_count_preds_excluding(m, and_bid, ovf_ok, ign2) != 1) {
        return 0;
    }
    if (bypass_tick) {
        m->blocks[next_bid].no_ext_entry = 1;
    }
    and_b->no_ext_entry = 1;
    mj_replace_ref(and_b, (_PyJitRef)mi->from_k, (_PyJitRef)mi->ld_k);
    if (mi->guard_k >= 0) {
        mj_erase_ins(and_b->ir, (uint32_t)mi->guard_k);
        _PyMethodOpt_CompactBlockGuards(and_b);
    }
    _PyMethodOpt_DceBlock(&m->zone, and_b);
    return 1;
}

/* Fuse 64-bit `(a * b) & mask` where `0 <= mask <= Py_INT_MAX` across
 * `Binary.Int_NB_MULTIPLY` + `Binary.{Int_NB_AND,Generic}` (both same-block
 * and cross-block), eliminating int51 multiply overflow boxing and exits. */
typedef struct {
    int32_t from_k;
    int32_t and_k;
    int64_t mask;
    int     tmp_slot;
    int     store_k;
    int     guard_after_mul;
} MJMulUseScan;

static int
mj_scan_mul_uses(const _PyJitIR *ir, uint32_t mul_k, MJMulUseScan *out)
{
    out->from_k = -1;
    out->and_k = -1;
    out->mask = -1;
    out->tmp_slot = -1;
    out->store_k = -1;
    out->guard_after_mul = 0;

    for (uint32_t j = mul_k + 1; j < ir->nins; j++) {
        const _PyJitIns *u = &ir->ins[j];
        const _PyJitRef *ua = _PyJitIR_Operands(ir, u);
        if (u->snap != _PyJIT_NO_SNAP) {
            out->guard_after_mul = 1;
        }
        if (out->store_k >= 0) {
            const _PyJitOpInfo *uinfo = &_PyJit_Ops[u->op];
            if ((uinfo->effects & (_PyJIT_EFFECT_raises |
                                   _PyJIT_EFFECT_runs_python |
                                   _PyJIT_EFFECT_polls |
                                   _PyJIT_EFFECT_switches_frame)) != 0 ||
                uinfo->reentry >= _PyJIT_REENTRY_DRAINS ||
                (u->op == _PyJIT_OP_own_Close &&
                 _PyJitClose_MayInvokeDealloc(u)))
            {
                out->guard_after_mul = 1;
            }
        }
        for (int ai = 0; ai < u->nargs; ai++) {
            if (ua[ai] == (_PyJitRef)mul_k) {
                if (u->op == _PyJIT_OP_val_FromIntScaled && out->from_k < 0) {
                    out->from_k = (int32_t)j;
                    continue;
                }
                if (u->op == _PyJIT_OP_arith_And && u->nargs == 2 &&
                    out->and_k < 0 && !out->guard_after_mul)
                {
                    _PyJitRef other = (ai == 0) ? ua[1] : ua[0];
                    if (mj_scaled_const_mask(ir, other, &out->mask)) {
                        out->and_k = (int32_t)j;
                        continue;
                    }
                }
                return 0;
            }
            if (out->from_k >= 0 && ua[ai] == (_PyJitRef)out->from_k) {
                int sl = -1;
                if (mj_is_cur_frame_slot_store(ir, u, &sl) &&
                    ai == 1 && out->store_k < 0)
                {
                    out->tmp_slot = sl;
                    out->store_k = (int32_t)j;
                    continue;
                }
                return 0;
            }
        }
    }
    return 1;
}

static int
mj_fuse_mul_and_mask(MJMethod *m, const MJDomTree *dt)
{
    uint32_t nb = m->nblocks;
    int any = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (dt != NULL && !dt->reach[bi]) {
            continue;
        }
        MJBlock *b = &m->blocks[bi];
        if (b->is_cold || b->nguards == 0) {
            continue;
        }
        const _PyJitIR *ir = b->ir;
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->op != _PyJIT_OP_arith_MulChecked || ins->nargs != 2 ||
                ins->imm != 0 || ins->snap == _PyJIT_NO_SNAP ||
                ins->snap >= b->nguards)
            {
                continue;
            }
            int32_t ovf_bid = b->guard_targets[ins->snap];
            if (ovf_bid < 0 || (uint32_t)ovf_bid >= nb) {
                continue;
            }
            const MJBlock *ovf = &m->blocks[ovf_bid];
            if (!ovf->is_cold || ovf->term != MJ_TERM_CASES ||
                ovf->u.cases.call_op != _PyJIT_OP_arith_MultiplyWide)
            {
                continue;
            }

            /* Find uses of mul_k in b: check both same-block `arith.And` and
             * cross-block `FromIntScaled -> Frame.slots[tmp]`. */
            MJMulUseScan sc;
            if (!mj_scan_mul_uses(ir, k, &sc)) {
                continue;
            }
            int32_t from_k = sc.from_k;
            int32_t and_k = sc.and_k;
            int64_t mask = sc.mask;
            int tmp_slot = sc.tmp_slot;
            int guard_after_mul = sc.guard_after_mul;
            /* Ensure mul_k/from_k don't escape via terminator. */
            int bad_use = 0;
            _PyJitRef *trefs[MJ_MAX_TERM_REFS];
            int nt = mj_block_term_refs(b, trefs);
            for (int ti = 0; ti < nt; ti++) {
                if (*trefs[ti] == (_PyJitRef)k ||
                    (from_k >= 0 && *trefs[ti] == (_PyJitRef)from_k))
                {
                    bad_use = 1;
                    break;
                }
            }
            if (bad_use) {
                continue;
            }

            /* Case 1: Same-block `MulChecked` + `And(const_mask)` where the
             * temp slot (if stored) is overwritten/cleared before ANY guard,
             * raising op, or frame-slot observer. */
            if (and_k >= 0 && mask >= 0) {
                int slot_safe = (tmp_slot < 0);
                if (!slot_safe && sc.store_k >= 0) {
                    int32_t clear_k = -1;
                    slot_safe = _PyMethodOpt_SlotConsumedBeforeGuard(
                        b, tmp_slot, (uint32_t)sc.store_k + 1u, -1,
                        NULL, &clear_k);
                }
                if (slot_safe) {
                    int r = mj_rewrite_mul_checked_masked(
                        m, b, k, from_k, and_k, mask);
                    if (r < 0) {
                        return -1;
                    }
                    if (r > 0) {
                        any = 1;
                    }
                    break;
                }
            }

            /* Case 2: Cross-block `MulChecked -> Frame.slots[tmp_slot] -> jump`
             * followed by `[pure fb.Tick] -> And(slots[tmp_slot], mask)`. */
            if (guard_after_mul || b->term != MJ_TERM_JUMP || b->succ[0] < 0 ||
                tmp_slot < 0 || from_k < 0)
            {
                continue;
            }
            int32_t next_bid = b->succ[0];
            if ((uint32_t)next_bid >= nb) {
                continue;
            }
            /* Verify ovf's success block joins the same next_bid. */
            int32_t ovf_ok = ovf->succ[0];
            if (ovf_ok < 0 || (uint32_t)ovf_ok >= nb ||
                m->blocks[ovf_ok].term != MJ_TERM_JUMP ||
                m->blocks[ovf_ok].succ[0] != next_bid)
            {
                continue;
            }
            int32_t and_bid = next_bid;
            int bypass_tick = 0;
            if (mj_is_pure_fb_tick_block(&m->blocks[next_bid])) {
                int32_t after_tick = m->blocks[next_bid].succ[0];
                if (after_tick < 0 || (uint32_t)after_tick >= nb) {
                    continue;
                }
                and_bid = after_tick;
                bypass_tick = 1;
            }
            MJMaskConsumeInfo mi;
            if (!mj_block_consumes_slot_and_mask(&m->blocks[and_bid],
                                                 tmp_slot, &mi))
            {
                continue;
            }
            int r = mj_rewrite_mul_checked_masked(
                m, b, k, from_k, -1, mi.mask);
            if (r < 0) {
                return -1;
            }
            if (r > 0) {
                if (bypass_tick) {
                    b->succ[0] = and_bid;
                }
                if (mj_elide_redundant_and_block(
                        m, dt, (int32_t)bi, ovf_bid, ovf_ok,
                        next_bid, bypass_tick, and_bid, &mi) < 0)
                {
                    return -1;
                }
                any = 1;
            }
            break;
        }
    }
    return any;
}

static int
mj_foriter_rewrite_step(MJMethod *m, MJBlock *hdr, MJBlock *step,
                        _PyJitRef tword_ref, uint32_t tag_k)
{
    if (m->max_tpl_slots >= MJ_EBB_MAX_TPL ||
        hdr->ir->nins + 1 >= _PyJIT_MAX_INS ||
        step->ir->nins + 3 >= _PyJIT_MAX_INS) {
        return 0;
    }
    uint16_t t_tagged = (uint16_t)m->max_tpl_slots++;
    _PyJitIns ts = {
        .op = _PyJIT_OP_trace_TplStore,
        .rep = _PyJIT_REP_NONE,
        .nargs = 1,
        .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
        .imm = (int64_t)t_tagged,
    };
    if (_PyJitIR_Emit(hdr->ir, &ts, &tword_ref) == _PyJIT_NO_REF || hdr->ir->error) {
        return -1;
    }

    _PyJitIR *old_ir = step->ir;
    uint32_t old_n = old_ir->nins;
    _PyJitIR *nir = _PyJitIR_New(&m->zone, 0);
    _PyJitRef *map = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(_PyJitRef));
    if (nir == NULL || map == NULL) {
        return -1;
    }
    for (uint32_t k = 0; k < old_n; k++) {
        if (k == tag_k) {
            _PyJitRef dummy = 0;
            _PyJitIns ld = {
                .op = _PyJIT_OP_trace_TplLoad,
                .rep = _PyJIT_REP_WORD,
                .nargs = 0,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .field = _PyJIT_FIELD_COUNT,
                .imm = (int64_t)t_tagged,
            };
            _PyJitRef ld_r = _PyJitIR_Emit(nir, &ld, &dummy);
            _PyJitIns c1 = {
                .op = _PyJIT_OP_trace_Const,
                .rep = _PyJIT_REP_I64,
                .nargs = 0,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .field = _PyJIT_FIELD_COUNT,
                .imm = 1,
            };
            _PyJitRef c1_r = _PyJitIR_Emit(nir, &c1, &dummy);
            _PyJitRef add_args[2] = {ld_r, c1_r};
            _PyJitIns add_ins = {
                .op = _PyJIT_OP_arith_Add,
                .rep = _PyJIT_REP_WORD,
                .nargs = 2,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .field = _PyJIT_FIELD_COUNT,
            };
            map[k] = _PyJitIR_Emit(nir, &add_ins, add_args);
            if (map[k] == _PyJIT_NO_REF || nir->error) {
                return -1;
            }
            continue;
        }
        const _PyJitIns *ins = &old_ir->ins[k];
        const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
        assert(ins->nargs <= _PyJIT_MAX_ARGS);
        _PyJitRef na[_PyJIT_MAX_ARGS];
        for (int i = 0; i < ins->nargs && i < _PyJIT_MAX_ARGS; i++) {
            na[i] = (oa[i] < old_n) ? map[oa[i]] : oa[i];
        }
        _PyJitIns copy = *ins;
        if (copy.keeper < old_n) {
            copy.keeper = map[copy.keeper];
        }
        map[k] = _PyJitIR_Emit(nir, &copy, na);
        if (map[k] == _PyJIT_NO_REF || nir->error) {
            return -1;
        }
    }
    _PyJitRef *trefs[MJ_MAX_TERM_REFS];
    int nt = mj_block_term_refs(step, trefs);
    for (int i = 0; i < nt; i++) {
        if (*trefs[i] < old_n) {
            *trefs[i] = map[*trefs[i]];
        }
    }
    for (uint16_t ci = 0; ci < step->nclose_ips; ci++) {
        if (step->close_ips[ci].ins_idx < old_n) {
            step->close_ips[ci].ins_idx = (uint16_t)map[step->close_ips[ci].ins_idx];
        }
    }
    step->ir = nir;
    _PyMethodOpt_DceBlock(&m->zone, step);
    return 1;
}

/* Check whether header branch condition `cond` proves that advancing the
 * tagged cursor `tword_r` by 1 (`TagIndex(UntagIndex(tword_r) + 1)`) cannot
 * overflow 47-bit PyValue_TagIndex:
 *   - List / Tuple: `arith.LtU(val.UntagIndex(tword_r), List.size | Tuple.size)`
 *   - Dict / DictView / Set packed cursor `(used:23 | pos:24)`:
 *     `arith.LtU(arith.And(val.UntagIndex(tword_r), 0xFFFFFF), ...)` where
 *     `pos < exp_used < 2^23` guarantees `raw + 1` stays within 47 bits and
 *     cannot carry from pos into used. */
static int
mj_foriter_match_hdr_untag(const _PyJitIR *hir, _PyJitRef cond,
                           _PyJitRef *out_untag, _PyJitRef *out_tword)
{
    if (cond >= hir->nins || hir->ins[cond].op != _PyJIT_OP_arith_LtU ||
        hir->ins[cond].nargs != 2)
    {
        return 0;
    }
    const _PyJitRef *ca = _PyJitIR_Operands(hir, &hir->ins[cond]);
    _PyJitRef lhs = ca[0], rhs = ca[1];
    if (lhs >= hir->nins || rhs >= hir->nins) {
        return 0;
    }
    _PyJitRef untag_r = _PyJIT_NO_REF;
    if (hir->ins[lhs].op == _PyJIT_OP_val_UntagIndex &&
        hir->ins[lhs].nargs == 1 &&
        hir->ins[rhs].op == _PyJIT_OP_obj_LoadField &&
        (hir->ins[rhs].field == _PyJIT_FIELD_List_size ||
         hir->ins[rhs].field == _PyJIT_FIELD_Tuple_size))
    {
        untag_r = lhs;
    }
    else if (hir->ins[lhs].op == _PyJIT_OP_arith_And &&
             hir->ins[lhs].nargs == 2)
    {
        const _PyJitRef *aa = _PyJitIR_Operands(hir, &hir->ins[lhs]);
        for (int s = 0; s < 2; s++) {
            _PyJitRef u = aa[s], m = aa[1 - s];
            if (u < hir->nins && m < hir->nins &&
                hir->ins[u].op == _PyJIT_OP_val_UntagIndex &&
                hir->ins[u].nargs == 1 &&
                hir->ins[m].op == _PyJIT_OP_trace_Const &&
                hir->ins[m].imm == 0xFFFFFF)
            {
                untag_r = u;
                break;
            }
        }
    }
    if (untag_r == _PyJIT_NO_REF) {
        return 0;
    }
    _PyJitRef tword_r = _PyJitIR_Operands(hir, &hir->ins[untag_r])[0];
    int idx_slot = -1;
    if (tword_r >= untag_r ||
        !mj_is_cur_frame_slot_load(hir, &hir->ins[tword_r], &idx_slot))
    {
        return 0;
    }
    *out_untag = untag_r;
    *out_tword = tword_r;
    return 1;
}

typedef struct {
    uint32_t *pred_cnt;
    uint32_t  nb;
} MJForIterPredCtx;

static void
mj_foriter_pred_cb(const MJBlockEdge *edge, void *vctx)
{
    MJForIterPredCtx *pc = (MJForIterPredCtx *)vctx;
    if (edge->target >= 0 && (uint32_t)edge->target < pc->nb) {
        pc->pred_cnt[edge->target]++;
    }
}

/* Eliminate redundant val.TagIndex re-tagging in ForIter step blocks (List,
 * Tuple, Dict, DictView, Set) and fuse 64-bit `(a * b) & mask` multiplies. */
int
_PyMethodPass_ForIterIdx(MJMethod *m, MJPassCtx *ctx)
{
    const MJDomTree *dt = (ctx->valid_an & MJ_AN_DOM) ? &ctx->dt : NULL;
    int rc = MJ_PASS_UNCHANGED;
    int mr = mj_fuse_mul_and_mask(m, dt);
    if (mr < 0) {
        return -1;
    }
    if (mr > 0) {
        rc |= MJ_PASS_CHANGED_IR | MJ_PASS_CHANGED_CFG;
        /* mj_fuse_mul_and_mask can rewire succ[0] and remove guards, so do
         * not rely on the pre-rewrite dominator reachability below. */
        dt = NULL;
    }
    uint32_t nb = m->nblocks;
    if (nb < 2 || m->max_tpl_slots >= MJ_EBB_MAX_TPL || !m->exec->jit_has_loop) {
        return rc;
    }
    uint32_t pc_s[256];
    uint32_t *pred_cnt = NULL;

    for (uint32_t bi = 0; bi < nb; bi++) {
        if (dt != NULL && !dt->reach[bi]) {
            continue;
        }
        MJBlock *hdr = &m->blocks[bi];
        if (hdr->is_cold || hdr->term != MJ_TERM_BRANCH) {
            continue;
        }
        int32_t s0 = hdr->succ[0];
        if (s0 < 0 || (uint32_t)s0 == bi || (uint32_t)s0 >= nb) {
            continue;
        }
        MJBlock *step = &m->blocks[s0];
        if (step->is_cold || step->has_body_gate || step->nguards != 0 ||
            step->py_word >= 0) {
            continue;
        }
        const _PyJitIR *hir = hdr->ir;
        _PyJitRef untag_r = _PyJIT_NO_REF, tword_r = _PyJIT_NO_REF;
        if (!mj_foriter_match_hdr_untag(hir, hdr->u.branch.cond,
                                        &untag_r, &tword_r)) {
            continue;
        }
        if (pred_cnt == NULL) {
            pred_cnt = nb <= 256 ? pc_s
                : _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
            if (pred_cnt == NULL) {
                return rc;
            }
            memset(pred_cnt, 0, (size_t)nb * sizeof(uint32_t));
            MJForIterPredCtx fpc = { .pred_cnt = pred_cnt, .nb = nb };
            for (uint32_t pi = 0; pi < nb; pi++) {
                if (dt != NULL && !dt->reach[pi]) {
                    continue;
                }
                _PyMethodOpt_BlockForEachEdge(&m->blocks[pi], mj_foriter_pred_cb, &fpc);
            }
        }
        if (pred_cnt[s0] != 1) {
            continue;
        }
        int32_t t_idx = -1;
        for (uint32_t k = (uint32_t)untag_r + 1; k < hir->nins; k++) {
            const _PyJitIns *ins = &hir->ins[k];
            if (ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1) {
                if (_PyJitIR_Operands(hir, ins)[0] == untag_r) {
                    t_idx = (int32_t)ins->imm;
                }
                else if (t_idx >= 0 && ins->imm == t_idx) {
                    t_idx = -1;
                }
            }
        }
        if (t_idx < 0) {
            continue;
        }
        const _PyJitIR *sir = step->ir;
        int32_t tld_k = -1, add_k = -1, tag_k = -1;
        for (uint32_t k = 0; k < sir->nins; k++) {
            const _PyJitIns *ins = &sir->ins[k];
            if (tld_k < 0) {
                if (ins->op == _PyJIT_OP_trace_TplStore && ins->imm == t_idx) {
                    break;
                }
                if (ins->op == _PyJIT_OP_trace_TplLoad && ins->imm == t_idx) {
                    tld_k = (int32_t)k;
                }
                continue;
            }
            if (add_k < 0 && ins->op == _PyJIT_OP_arith_Add && ins->nargs == 2) {
                const _PyJitRef *aa = _PyJitIR_Operands(sir, ins);
                if ((aa[0] == (_PyJitRef)tld_k && aa[1] < k &&
                     sir->ins[aa[1]].op == _PyJIT_OP_trace_Const &&
                     sir->ins[aa[1]].imm == 1) ||
                    (aa[1] == (_PyJitRef)tld_k && aa[0] < k &&
                     sir->ins[aa[0]].op == _PyJIT_OP_trace_Const &&
                     sir->ins[aa[0]].imm == 1)) {
                    add_k = (int32_t)k;
                }
                continue;
            }
            if (add_k >= 0 && ins->op == _PyJIT_OP_val_TagIndex && ins->nargs == 1 &&
                _PyJitIR_Operands(sir, ins)[0] == (_PyJitRef)add_k) {
                tag_k = (int32_t)k;
                break;
            }
        }
        if (tag_k < 0) {
            continue;
        }
        int r = mj_foriter_rewrite_step(m, hdr, step, tword_r, (uint32_t)tag_k);
        if (r < 0) {
            return -1;
        }
        if (r > 0) {
            rc |= MJ_PASS_CHANGED_IR;
        }
    }
    return rc;
}

static int
mj_ins_is_immortal_field_load(const _PyJitIns *ins)
{
    /* All entries in interp->common_consts[] are immortalized at init. */
    return ins->op == _PyJIT_OP_obj_LoadField &&
           ins->field == _PyJIT_FIELD_Interp_common_consts;
}

int
_PyMethodOpt_InsResultIsUncounted(const _PyJitIns *ins)
{
    if (ins->op == _PyJIT_OP_trace_Const && ins->rep == _PyJIT_REP_WORD) {
        PyValueBorrow v = { (uintptr_t)ins->imm };
        return PyValue_IsNull(v) || !PyValue_RefcountOnObject(v);
    }
    if (ins->op == _PyJIT_OP_val_None || mj_ins_is_immortal_field_load(ins)) {
        return 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    int64_t ncase = _PyJitIR_Case(ins);
    for (int i = 0; i < info->nensures; i++) {
        if (info->ensures[i].ncase != ncase ||
            info->ensures[i].subject != _PyJIT_FACT_RESULT)
        {
            continue;
        }
        uint8_t f = info->ensures[i].fact;
        if ((_PyJit_Facts[f].implies & _PyJIT_FACTS_UNCOUNTED) != 0) {
            return 1;
        }
        if (f == _PyJIT_FACT_EXACT && info->ensures[i].type != NULL) {
            for (int e = 0; e < _PyJIT_EXACT_TYPES; e++) {
                if (_PyJit_ExactTypes[e].type == info->ensures[i].type) {
                    if ((_PyJit_ExactTypes[e].implies & _PyJIT_FACTS_UNCOUNTED) != 0) {
                        return 1;
                    }
                    break;
                }
            }
        }
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
