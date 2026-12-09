/* CFG and IR optimization passes for the direct-lowering flat-CFG SSA
 * method JIT (Python/method_opt.c):
 *   - Empty-jump threading and empty-exit block deduplication
 *   - Constant-TplStore jump folding
 *   - Borrowed-RC elision and intra/cross-block own.Dup/own.Close cancellation
 *   - Intra-block dead and redundant Frame.slots store elimination */

#include "Python.h"
#include "pycore_code.h"            // _PyCode_IRFixed()
#include "pycore_interpframe.h"
#include "pycore_jit_pass.h"        // _PyJitFacts, _PyJitFold_EvalPureOp()
#include "pycore_method_jit.h"
#include "pycore_object.h"          // _Py_IsImmortal()
#include "pycore_trace.h"
#include "pycore_jit_ir.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "method_jit_internal.h"

/* Typed own.Close immediate hint bits (bit 0 = _PyJIT_CLOSE_NODRAIN,
 * bits 1..3 = exact-type tag mirrored in Python/trace_x64_lower.c). */
#define MJ_CLOSE_TYPE_SHIFT   1
#define MJ_CLOSE_TYPE_TUPLE   1
#define MJ_CLOSE_TYPE_UNICODE 2

/* ---- CFG successor, reachability, threading, and exit deduplication ---- */

void
_PyMethodJit_BlockSuccs(const MJBlock *b, int32_t out[MJ_MAX_CASES], int *nout)
{
    int n = 0;
    switch (b->term) {
        case MJ_TERM_JUMP:
        case MJ_TERM_JUMP_WARM:
        case MJ_TERM_TAKE_ARGS:
        case MJ_TERM_SPEND_ARGS:
            if (b->succ[0] >= 0) {
                out[n++] = b->succ[0];
            }
            break;
        case MJ_TERM_BRANCH:
        case MJ_TERM_ALLOC_INIT:
            if (b->succ[0] >= 0) {
                out[n++] = b->succ[0];
            }
            if (b->succ[1] >= 0) {
                out[n++] = b->succ[1];
            }
            break;
        case MJ_TERM_CASES:
            for (int ci = 0; ci < b->u.cases.ncases; ci++) {
                if (b->succ[ci] >= 0) {
                    out[n++] = b->succ[ci];
                }
            }
            break;
        default:
            break;
    }
    *nout = n;
}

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
mj_is_empty_jump(const MJMethod *m, int32_t bid)
{
    if (bid < 0) {
        return 0;
    }
    const MJBlock *b = &m->blocks[bid];
    return !b->has_body_gate && b->nguards == 0 &&
           b->has_fast_ret == 0 && b->fast_t2_bid < 0 &&
           b->fast_drain_after == 0 &&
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

static void
mj_thread_empty_jumps(MJMethod *m)
{
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered && m->winfo[w].entry_block >= 0) {
            m->winfo[w].entry_block = mj_resolve_empty(m, m->winfo[w].entry_block);
        }
    }
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        MJBlock *b = &m->blocks[bi];
        switch (b->term) {
            case MJ_TERM_JUMP:
            case MJ_TERM_JUMP_WARM:
            case MJ_TERM_TAKE_ARGS:
            case MJ_TERM_SPEND_ARGS:
                b->succ[0] = mj_resolve_empty(m, b->succ[0]);
                break;
            case MJ_TERM_BRANCH:
            case MJ_TERM_ALLOC_INIT:
                b->succ[0] = mj_resolve_empty(m, b->succ[0]);
                b->succ[1] = mj_resolve_empty(m, b->succ[1]);
                break;
            case MJ_TERM_CASES:
                for (int ci = 0; ci < b->u.cases.ncases; ci++) {
                    b->succ[ci] = mj_resolve_empty(m, b->succ[ci]);
                }
                break;
            default:
                break;
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            b->guard_targets[g] = mj_resolve_empty(m, b->guard_targets[g]);
        }
        if (b->fast_t2_bid >= 0) {
            b->fast_t2_bid = mj_resolve_empty(m, b->fast_t2_bid);
        }
        if (b->term == MJ_TERM_EXIT_DISPATCH && b->u.dispatch.fast_call) {
            if (b->u.dispatch.ret1_bid >= 0) {
                b->u.dispatch.ret1_bid = mj_resolve_empty(m, b->u.dispatch.ret1_bid);
            }
            if (b->u.dispatch.ret2_bid >= 0) {
                b->u.dispatch.ret2_bid = mj_resolve_empty(m, b->u.dispatch.ret2_bid);
            }
            if (b->u.dispatch.tail_t2_bid >= 0) {
                b->u.dispatch.tail_t2_bid = mj_resolve_empty(m, b->u.dispatch.tail_t2_bid);
            }
        }
        else if (b->term == MJ_TERM_EXIT_DISPATCH && b->u.dispatch.leaf_call) {
            if (b->u.dispatch.ret1_bid >= 0) {
                b->u.dispatch.ret1_bid = mj_resolve_empty(m, b->u.dispatch.ret1_bid);
            }
            if (b->u.dispatch.leaf_fb_bid >= 0) {
                b->u.dispatch.leaf_fb_bid = mj_resolve_empty(m, b->u.dispatch.leaf_fb_bid);
            }
        }
    }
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

static void
mj_dedup_empty_exits(MJMethod *m)
{
    uint32_t nb = m->nblocks;
    uint32_t ncand = 0;
    uint32_t nredir = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        const MJBlock *b = &m->blocks[bi];
        if (b->ir->nins != 0 || b->has_body_gate ||
            b->has_fast_ret != 0 || b->fast_t2_bid >= 0 ||
            b->fast_drain_after != 0) {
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
        return;
    }
    int32_t *remap = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(int32_t));
    if (remap == NULL) {
        return;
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
                return;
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
            b->has_fast_ret != 0 || b->fast_t2_bid >= 0 ||
            b->fast_drain_after != 0) {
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
        return;
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered && m->winfo[w].entry_block >= 0) {
            m->winfo[w].entry_block = remap[m->winfo[w].entry_block];
        }
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        MJBlock *b = &m->blocks[bi];
        switch (b->term) {
            case MJ_TERM_JUMP:
            case MJ_TERM_JUMP_WARM:
            case MJ_TERM_TAKE_ARGS:
            case MJ_TERM_SPEND_ARGS:
                if (b->succ[0] >= 0) b->succ[0] = remap[b->succ[0]];
                break;
            case MJ_TERM_BRANCH:
            case MJ_TERM_ALLOC_INIT:
                if (b->succ[0] >= 0) b->succ[0] = remap[b->succ[0]];
                if (b->succ[1] >= 0) b->succ[1] = remap[b->succ[1]];
                break;
            case MJ_TERM_CASES:
                for (int ci = 0; ci < b->u.cases.ncases; ci++) {
                    if (b->succ[ci] >= 0) b->succ[ci] = remap[b->succ[ci]];
                }
                break;
            default:
                break;
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            if (b->guard_targets[g] >= 0) {
                b->guard_targets[g] = remap[b->guard_targets[g]];
            }
        }
        if (b->fast_t2_bid >= 0) {
            b->fast_t2_bid = remap[b->fast_t2_bid];
        }
        if (b->term == MJ_TERM_EXIT_DISPATCH && b->u.dispatch.fast_call) {
            if (b->u.dispatch.ret1_bid >= 0) {
                b->u.dispatch.ret1_bid = remap[b->u.dispatch.ret1_bid];
            }
            if (b->u.dispatch.ret2_bid >= 0) {
                b->u.dispatch.ret2_bid = remap[b->u.dispatch.ret2_bid];
            }
            if (b->u.dispatch.tail_t2_bid >= 0) {
                b->u.dispatch.tail_t2_bid = remap[b->u.dispatch.tail_t2_bid];
            }
        }
        else if (b->term == MJ_TERM_EXIT_DISPATCH && b->u.dispatch.leaf_call) {
            if (b->u.dispatch.ret1_bid >= 0) {
                b->u.dispatch.ret1_bid = remap[b->u.dispatch.ret1_bid];
            }
            if (b->u.dispatch.leaf_fb_bid >= 0) {
                b->u.dispatch.leaf_fb_bid = remap[b->u.dispatch.leaf_fb_bid];
            }
        }
    }
}

void
_PyMethodJit_ThreadAndDedupCFG(MJMethod *m)
{
    mj_thread_empty_jumps(m);
    mj_dedup_empty_exits(m);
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
    while (qh < qt) {
        uint32_t bi = bfs_q[qh++];
        const MJBlock *b = &m->blocks[bi];
        int32_t succs[MJ_MAX_CASES];
        int ns = 0;
        _PyMethodJit_BlockSuccs(b, succs, &ns);
        for (int i = 0; i < ns; i++) {
            uint32_t s = (uint32_t)succs[i];
            if (!reachable[s]) {
                reachable[s] = 1;
                bfs_q[qt++] = s;
            }
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            uint32_t s = (uint32_t)b->guard_targets[g];
            if (!reachable[s]) {
                reachable[s] = 1;
                bfs_q[qt++] = s;
            }
        }
        int is_fc = (b->term == MJ_TERM_EXIT_DISPATCH && b->u.dispatch.fast_call);
        int is_lc = (b->term == MJ_TERM_EXIT_DISPATCH && b->u.dispatch.leaf_call);
        int32_t extras[5] = {
            b->fast_t2_bid,
            (is_fc || is_lc) ? b->u.dispatch.ret1_bid : -1,
            is_fc ? b->u.dispatch.ret2_bid : -1,
            is_fc ? b->u.dispatch.tail_t2_bid : -1,
            is_lc ? b->u.dispatch.leaf_fb_bid : -1,
        };
        for (int i = 0; i < 5; i++) {
            if (extras[i] >= 0 && !reachable[extras[i]]) {
                reachable[extras[i]] = 1;
                bfs_q[qt++] = (uint32_t)extras[i];
            }
        }
    }
}

/* ---- Constant-TplStore jump folding ------------------------------------ */

/* Fold constant-TplStore jump adapters into pure MJ_TERM_BRANCH targets:
 * e.g. B_yes: TplStore(1, #0); jump(B_test) + B_test: Eq(TplLoad #0, 0) ? F : T
 * redirects B_yes directly to T (and B_no directly to F).  Subsequent backward
 * tpl_slot liveness deletes the now-dead TplStore and threads the empty jump. */
static int
mj_fold_const_tpl_jumps(MJMethod *m)
{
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

/* ---- Frame-slot helpers & dead/redundant store elimination ------------- */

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
mj_op_can_observe_frame_slots(const _PyJitIns *ins)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (_PyJitOp_IsTplSlot(ins->op)) {
        return 0;
    }
    if (_PyJitOp_IsFieldOp(ins->op)) {
        return ins->field == _PyJIT_FIELD_Frame_slots;
    }
    if (_PyJitOp_IsRawMem(ins->op)) {
        return !_PyJitOp_IsStore(ins->op);
    }
    if (info->pure || info->effects == 0) {
        return 0;
    }
    if (info->lowering == _PyJIT_LOWER_MACHINE &&
        info->reentry == _PyJIT_REENTRY_NONE &&
        (info->effects & ~_PyJIT_EFFECT_writes) == 0 &&
        !info->frame_args && !info->binds_args && !info->dead_frame) {
        return 0;
    }
    if (_PyJitOp_IsLinkWriter(ins->op) &&
        info->reentry == _PyJIT_REENTRY_NONE &&
        (info->effects & ~_PyJIT_EFFECT_writes) == 0) {
        return 0;
    }
    return 1;
}

static int
mj_op_can_write_frame_slots(const _PyJitIns *ins);

int
_PyMethodJit_OpCanWriteFrameSlots(const _PyJitIns *ins)
{
    return mj_op_can_write_frame_slots(ins);
}

static int
mj_op_can_write_frame_slots(const _PyJitIns *ins)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (_PyJitOp_IsTplSlot(ins->op)) {
        return 0;
    }
    if (_PyJitOp_IsFieldOp(ins->op)) {
        return _PyJitOp_IsStore(ins->op) && ins->field == _PyJIT_FIELD_Frame_slots;
    }
    if (_PyJitOp_IsRawMem(ins->op)) {
        return _PyJitOp_IsStore(ins->op);
    }
    if (info->pure || info->effects == 0) {
        return 0;
    }
    if (_PyJitOp_IsLinkWriter(ins->op) &&
        info->reentry == _PyJIT_REENTRY_NONE &&
        (info->effects & ~_PyJIT_EFFECT_writes) == 0) {
        return 0;
    }
    if (ins->op == _PyJIT_OP_own_Close && (ins->imm & _PyJIT_CLOSE_NODRAIN) != 0) {
        return 0;
    }
    if (info->reentry >= _PyJIT_REENTRY_DRAINS ||
        (info->effects & (_PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_polls |
                          _PyJIT_EFFECT_switches_frame |
                          _PyJIT_EFFECT_releases)) != 0 ||
        info->binds_args || info->dead_frame) {
        return 1;
    }
    return (info->effects & _PyJIT_EFFECT_writes) != 0 &&
           _PyJitOp_WritesField(ins->op, _PyJIT_FIELD_Frame_slots);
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
    for (int32_t k = (int32_t)nins - 1; k >= 0; k--) {
        if (*skip_ptr != NULL && (*skip_ptr)[k]) {
            continue;
        }
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->snap != _PyJIT_NO_SNAP) {
            overwritten[0] = 0;
            overwritten[1] = 0;
        }
        int slot = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &slot)) {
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
            overwritten[slot >> 6] &= ~(UINT64_C(1) << (slot & 63));
            continue;
        }
        if (mj_op_can_observe_frame_slots(ins)) {
            overwritten[0] = 0;
            overwritten[1] = 0;
        }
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
        if (mj_op_can_write_frame_slots(ins)) {
            known[0] = 0;
            known[1] = 0;
        }
    }
}

/* ---- Borrowed-RC elision & own.Dup/own.Close cancellation -------------- */

typedef enum {
    MJ_FIXUP_INPLACE_DUP = 0,   // Frame.slots[slot] already holds s; dup in place
    MJ_FIXUP_REMAT_SLOT  = 1,   // load Frame.slots[src_slot], dup, store slot
    MJ_FIXUP_REMAT_CONST = 2,   // const(src_const), dup, store slot
} MJFixupKind;

typedef struct {
    uint16_t guard_idx;
    int16_t temp_slot;
    uint8_t kind;
    int16_t src_slot;
    int64_t src_const;
} MJGuardFixup;

typedef struct {
    MJGuardFixup items[MJ_MAX_GUARD_FIXUPS];
    int n;
} MJGuardFixupList;

static int
mj_op_writes_non_frame_mem(const _PyJitIns *ins)
{
    if (_PyJitOp_MayRelease(ins->op)) {
        return 1;
    }
    if (_PyJitOp_IsTplSlot(ins->op)) {
        return 0;
    }
    if (_PyJitOp_IsRawMem(ins->op)) {
        return _PyJitOp_IsStore(ins->op);
    }
    if (_PyJitOp_IsFieldOp(ins->op)) {
        return _PyJitOp_IsStore(ins->op) && ins->field != _PyJIT_FIELD_Frame_slots;
    }
    return (_PyJit_Ops[ins->op].effects & _PyJIT_EFFECT_writes) != 0;
}

static int
mj_slot_unwritten(const _PyJitIR *ir, int slot, uint32_t after_k, uint32_t end_k)
{
    for (uint32_t j = after_k + 1; j < end_k; j++) {
        const _PyJitIns *ins = &ir->ins[j];
        int s = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &s)) {
            if (s == slot) {
                return 0;
            }
            continue;
        }
        if (mj_op_can_write_frame_slots(ins) || _PyJitOp_MayRelease(ins->op)) {
            return 0;
        }
    }
    return 1;
}

/* Verify that no store in [0, st_k) leaves temp_slot holding a non-zero value
 * (so dropping the store to temp_slot and its paired zero-clear is safe). */
static int
mj_slot_zero_before(const _PyJitIR *ir, int temp_slot, uint32_t st_k)
{
    int is_zero = 1;
    for (uint32_t k = 0; k < st_k; k++) {
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, &ir->ins[k], &sl) && sl == temp_slot) {
            _PyJitRef val = _PyJitIR_Operands(ir, &ir->ins[k])[1];
            is_zero = (val < ir->nins &&
                       ir->ins[val].op == _PyJIT_OP_trace_Const &&
                       ir->ins[val].imm == 0);
        }
    }
    return is_zero;
}

static int
mj_ins_can_observe_frame_slots(const _PyJitIR *ir, const _PyJitIns *ins);

int
_PyMethodJit_InsCanObserveFrameSlots(const _PyJitIR *ir, const _PyJitIns *ins)
{
    return mj_ins_can_observe_frame_slots(ir, ins);
}

static int
mj_ins_can_observe_frame_slots(const _PyJitIR *ir, const _PyJitIns *ins)
{
    if (!mj_op_can_observe_frame_slots(ins)) {
        return 0;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (info->reentry == _PyJIT_REENTRY_NONE &&
        (info->effects & ~_PyJIT_EFFECT_reads) == 0 &&
        !info->frame_args && !info->binds_args && !info->dead_frame) {
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (args[i] < ir->nins && ir->ins[args[i]].op == _PyJIT_OP_trace_Frame) {
                return 1;
            }
        }
        return 0;
    }
    return 1;
}

static int
mj_source_holds(const _PyJitIR *ir, _PyJitRef s, uint32_t dup_k, uint32_t end_k,
                int temp_slot, uint8_t *out_kind, int16_t *out_slot,
                int64_t *out_const)
{
    if (s >= ir->nins) {
        return 0;
    }
    const _PyJitIns *si = &ir->ins[s];
    if (si->op == _PyJIT_OP_trace_Const && si->rep == _PyJIT_REP_WORD) {
        for (uint32_t j = dup_k + 1; j < end_k; j++) {
            if (_PyJitOp_MayRelease(ir->ins[j].op)) {
                return 0;
            }
        }
        *out_kind = MJ_FIXUP_REMAT_CONST;
        *out_slot = -1;
        *out_const = si->imm;
        return 1;
    }
    int src_slot = -1;
    if (mj_is_cur_frame_slot_load(ir, si, &src_slot)) {
        if (src_slot == temp_slot ||
            !mj_slot_unwritten(ir, src_slot, (uint32_t)s, end_k)) {
            return 0;
        }
        *out_kind = MJ_FIXUP_REMAT_SLOT;
        *out_slot = (int16_t)src_slot;
        *out_const = 0;
        return 1;
    }
    /* Owned heap field load or mem.Load64: safe when no non-frame memory write
     * or release occurs in (s .. end_k), and any owning base object loaded from
     * a frame slot stays untouched. */
    if ((si->op == _PyJIT_OP_obj_LoadField &&
         si->field < _PyJIT_FIELD_COUNT &&
         si->field != _PyJIT_FIELD_Frame_slots &&
         _PyJit_Fields[si->field].owned) ||
        si->op == _PyJIT_OP_mem_Load64) {
        for (uint32_t j = (uint32_t)s + 1; j < end_k; j++) {
            if (mj_op_writes_non_frame_mem(&ir->ins[j])) {
                return 0;
            }
        }
        if (si->op == _PyJIT_OP_obj_LoadField && si->nargs >= 1) {
            _PyJitRef base = _PyJitIR_Operands(ir, si)[0];
            for (int depth = 0; depth < 4 && base < ir->nins; depth++) {
                const _PyJitIns *bi = &ir->ins[base];
                if (bi->op == _PyJIT_OP_obj_AddressAt && bi->nargs >= 1) {
                    base = _PyJitIR_Operands(ir, bi)[0];
                }
                else if (bi->op == _PyJIT_OP_val_AsObject && bi->nargs == 1) {
                    base = _PyJitIR_Operands(ir, bi)[0];
                }
                else {
                    break;
                }
            }
            int obj_slot = -1;
            if (!mj_is_cur_frame_slot_load(ir, &ir->ins[base], &obj_slot) ||
                obj_slot == temp_slot ||
                !mj_slot_unwritten(ir, obj_slot, (uint32_t)base, end_k)) {
                return 0;
            }
        }
        *out_kind = MJ_FIXUP_INPLACE_DUP;
        *out_slot = -1;
        *out_const = 0;
        return 1;
    }
    return 0;
}

static int
mj_elide_block_uncounted(MJBlock *b, const _PyJitFacts *facts)
{
    _PyJitIR *ir = b->ir;
    int changed = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1) {
            _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
            if (_PyJitFacts_Uncounted(facts, v, k)) {
                mj_replace_ref(b, (_PyJitRef)k, v);
                mj_erase_ins(ir, k);
                changed = 1;
            }
        }
        else if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
            _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
            if (_PyJitFacts_Uncounted(facts, v, k)) {
                mj_erase_ins(ir, k);
                changed = 1;
            }
        }
    }
    return changed;
}

static int
mj_fixup_add(MJGuardFixupList *fl, uint16_t guard_idx, int16_t temp_slot,
             uint8_t kind, int16_t src_slot, int64_t src_const)
{
    for (int i = 0; i < fl->n; i++) {
        if (fl->items[i].guard_idx == guard_idx &&
            fl->items[i].temp_slot == temp_slot) {
            return 1;
        }
    }
    if (fl->n >= MJ_MAX_GUARD_FIXUPS) {
        return 0;
    }
    fl->items[fl->n++] = (MJGuardFixup){
        .guard_idx = guard_idx,
        .temp_slot = temp_slot,
        .kind = kind,
        .src_slot = src_slot,
        .src_const = src_const,
    };
    return 1;
}

static int
mj_collect_guards_in_range(const _PyJitIR *ir, uint32_t lo_excl, uint32_t hi_incl,
                           uint16_t *out_g, int max_g)
{
    int ng = 0;
    for (uint32_t k = lo_excl + 1; k <= hi_incl && k < ir->nins; k++) {
        if (ir->ins[k].snap != _PyJIT_NO_SNAP) {
            if (ng >= max_g) {
                return -1;
            }
            out_g[ng++] = ir->ins[k].snap;
        }
    }
    return ng;
}

static int
mj_apply_guard_fixups(MJMethod *m, uint32_t bi, const MJGuardFixupList *fl)
{
    if (fl->n == 0) {
        return 0;
    }
    uint8_t handled[MJ_MAX_BLOCK_GUARDS] = {0};
    for (int i = 0; i < fl->n; i++) {
        uint16_t g = fl->items[i].guard_idx;
        if (g >= MJ_MAX_BLOCK_GUARDS || handled[g]) {
            continue;
        }
        int32_t orig_tgt = m->blocks[bi].guard_targets[g];
        /* Collect all fixups for guard g */
        MJGuardFixup gfix[16];
        int ngfix = 0;
        for (int j = i; j < fl->n && ngfix < 16; j++) {
            if (fl->items[j].guard_idx == g) {
                gfix[ngfix++] = fl->items[j];
            }
        }
        /* Create one cold fixup block and share it across any other guard in
         * block bi with the exact same orig_tgt and fixup sequence. */
        int32_t fix_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (fix_bid < 0) {
            return -1;
        }
        MJBlockEmit fbe;
        _PyMethodJit_BeInit(&fbe, m, fix_bid, 0, MJ_FRAME_LIVE, NULL);
        for (int fi = 0; fi < ngfix; fi++) {
            const MJGuardFixup *fx = &gfix[fi];
            _PyJitRef v;
            if (fx->kind == MJ_FIXUP_REMAT_SLOT) {
                v = _PyMethodJit_BeLoadHome(&fbe, fx->src_slot);
            }
            else if (fx->kind == MJ_FIXUP_REMAT_CONST) {
                v = _PyMethodJit_BeConst(&fbe, _PyJIT_REP_WORD, fx->src_const);
            }
            else {
                v = _PyMethodJit_BeLoadHome(&fbe, fx->temp_slot);
            }
            _PyJitRef d = _PyMethodJit_BeDup(&fbe, v);
            _PyMethodJit_BeStoreHome(&fbe, fx->temp_slot, d);
        }
        m->blocks[fix_bid].term = MJ_TERM_JUMP;
        m->blocks[fix_bid].succ[0] = orig_tgt;
        if (m->failed) {
            return -1;
        }
        m->blocks[bi].guard_targets[g] = fix_bid;
        handled[g] = 1;

        /* Share fix_bid with other guards in bi having identical (orig_tgt, gfix) */
        for (int oi = i + 1; oi < fl->n; oi++) {
            uint16_t og = fl->items[oi].guard_idx;
            if (og >= MJ_MAX_BLOCK_GUARDS || handled[og] ||
                m->blocks[bi].guard_targets[og] != orig_tgt) {
                continue;
            }
            int cnt = 0;
            int same = 1;
            for (int oj = 0; oj < fl->n; oj++) {
                if (fl->items[oj].guard_idx != og) {
                    continue;
                }
                if (cnt >= ngfix ||
                    fl->items[oj].temp_slot != gfix[cnt].temp_slot ||
                    fl->items[oj].kind != gfix[cnt].kind ||
                    fl->items[oj].src_slot != gfix[cnt].src_slot ||
                    fl->items[oj].src_const != gfix[cnt].src_const) {
                    same = 0;
                    break;
                }
                cnt++;
            }
            if (same && cnt == ngfix) {
                m->blocks[bi].guard_targets[og] = fix_bid;
                handled[og] = 1;
            }
        }
    }
    return 0;
}

static int
mj_cases_term_borrows_ref(const MJBlock *b, _PyJitRef ref)
{
    if (b->term != MJ_TERM_CASES) {
        return 0;
    }
    if (b->u.cases.call_out_slot == ref) {
        return 0;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[b->u.cases.call_op];
    for (int i = 0; i < b->u.cases.call_nargs; i++) {
        if (b->u.cases.call_args[i] == ref && (info->spends & (1u << i))) {
            return 0;
        }
    }
    return 1;
}

static int
mj_dup_uses_borrowing(const MJBlock *b, _PyJitRef ref, uint32_t limit_k,
                      int32_t allow_store_k, int32_t allow_close_k,
                      int allow_cases_term)
{
    const _PyJitIR *ir = b->ir;
    if (mj_ref_used_by_term(b, ref) &&
        !(allow_cases_term && mj_cases_term_borrows_ref(b, ref))) {
        return 0;
    }
    for (uint32_t k = (uint32_t)ref + 1; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (args[i] != ref) {
                continue;
            }
            if ((int32_t)k == allow_store_k || (int32_t)k == allow_close_k) {
                continue;
            }
            if (k >= limit_k) {
                return 0;
            }
            if (_PyJitIR_Spends(ir, k, i) || _PyJitOp_IsStore(ins->op) ||
                _PyJitOp_IsTplSlot(ins->op) || ins->op == _PyJIT_OP_own_Dup ||
                ins->op == _PyJIT_OP_own_Close) {
                return 0;
            }
        }
    }
    return 1;
}

/* Check whether temp slot t is stored from dup_k at st_k, then retired
 * (cleared to 0 at clr_k + closed at close_k) later in the same block. */
static int
mj_try_cancel_intra_dup(MJBlock *b, uint32_t dup_k, int nfixed,
                        const _PyJitFacts *facts, MJGuardFixupList *fl)
{
    _PyJitIR *ir = b->ir;
    _PyJitRef s = _PyJitIR_Operands(ir, &ir->ins[dup_k])[0];
    if (s >= dup_k || ir->ins[s].rep != _PyJIT_REP_WORD) {
        return 0;
    }

    /* Case 1: direct own.Dup(s) ... own.Close(dup_k) with no store/guard */
    int32_t st_k = -1;
    int temp_slot = -1;
    int32_t direct_close_k = -1;
    for (uint32_t k = dup_k + 1; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (args[i] != (_PyJitRef)dup_k) {
                continue;
            }
            int slot = -1;
            if (ins->op == _PyJIT_OP_own_Close && i == 0 && direct_close_k < 0) {
                direct_close_k = (int32_t)k;
            }
            else if (i == 1 && mj_is_cur_frame_slot_store(ir, ins, &slot) &&
                     slot >= nfixed && st_k < 0) {
                st_k = (int32_t)k;
                temp_slot = slot;
            }
        }
    }

    if (st_k < 0 && direct_close_k >= 0) {
        uint8_t rkind = 0;
        int16_t rslot = -1;
        int64_t rconst = 0;
        uint16_t guards[8];
        if (mj_collect_guards_in_range(ir, dup_k, (uint32_t)direct_close_k, guards, 8) == 0 &&
            mj_dup_uses_borrowing(b, (_PyJitRef)dup_k, (uint32_t)direct_close_k,
                                  -1, direct_close_k, 0) &&
            mj_source_holds(ir, s, dup_k, (uint32_t)direct_close_k, -1,
                            &rkind, &rslot, &rconst)) {
            mj_replace_ref(b, (_PyJitRef)dup_k, s);
            mj_erase_ins(ir, dup_k);
            mj_erase_ins(ir, (uint32_t)direct_close_k);
            return 1;
        }
        return 0;
    }

    if (st_k < 0 || temp_slot < nfixed) {
        return 0;
    }
    /* No guard between dup_k and st_k */
    uint16_t pre_g[4];
    if (mj_collect_guards_in_range(ir, dup_k, (uint32_t)st_k, pre_g, 4) != 0) {
        return 0;
    }

    /* Case 2: uncounted-guarded temp dup (e.g. GetAttr -> Dup -> Store #t -> Guard ExactBool/BothInlineInt).
     * Defer own.Dup to cold guard fixups in (st_k .. u_from - 1]; hot path stores s directly! */
    uint32_t u_from = (facts != NULL && !b->is_cold)
        ? _PyJitFacts_UncountedFrom(facts, (_PyJitRef)dup_k) : UINT32_MAX;
    if (u_from > (uint32_t)st_k + 1 && u_from <= ir->nins) {
        uint32_t u_guard = u_from - 1;
        uint8_t rkind = 0;
        int16_t rslot = -1;
        int64_t rconst = 0;
        int ok = mj_source_holds(ir, s, dup_k, u_guard, temp_slot, &rkind, &rslot, &rconst);
        for (uint32_t k = (uint32_t)st_k + 1; ok && k < u_from; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            int sl = -1;
            if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
                if (sl == temp_slot || _PyJitIR_Operands(ir, ins)[1] == (_PyJitRef)dup_k) {
                    ok = 0;
                }
            }
            else if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
                if (sl == temp_slot) {
                    ok = 0;
                }
            }
            else if (mj_ins_can_observe_frame_slots(ir, ins) || _PyJitOp_MayRelease(ins->op)) {
                ok = 0;
            }
            else {
                const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
                for (int ai = 0; ai < ins->nargs; ai++) {
                    if (args[ai] == (_PyJitRef)dup_k &&
                        (_PyJitIR_Spends(ir, k, ai) || _PyJitOp_IsStore(ins->op) ||
                         _PyJitOp_IsTplSlot(ins->op))) {
                        ok = 0;
                    }
                }
            }
        }
        uint16_t guards[MJ_MAX_GUARD_FIXUPS];
        int ng = ok ? mj_collect_guards_in_range(ir, (uint32_t)st_k, u_guard, guards, MJ_MAX_GUARD_FIXUPS) : -1;
        if (ok && ng >= 0 && fl->n + ng <= MJ_MAX_GUARD_FIXUPS) {
            for (int gi = 0; gi < ng; gi++) {
                mj_fixup_add(fl, guards[gi], (int16_t)temp_slot,
                             MJ_FIXUP_INPLACE_DUP, -1, 0);
            }
            mj_replace_ref(b, (_PyJitRef)dup_k, s);
            mj_erase_ins(ir, dup_k);
            return 1;
        }
    }

    /* Case 3: temp-slot intra-block dup -> store #t -> ... -> load #t + clear #t + close */
    int32_t clr_k = -1, ld_k = -1, close_k = -1;
    for (uint32_t k = (uint32_t)st_k + 1; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
            if (sl == temp_slot) {
                if (ld_k >= 0 || clr_k >= 0) {
                    return 0;
                }
                ld_k = (int32_t)k;
            }
            continue;
        }
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            if (sl == temp_slot) {
                _PyJitRef val = _PyJitIR_Operands(ir, ins)[1];
                if (clr_k < 0 && val < ir->nins &&
                    ir->ins[val].op == _PyJIT_OP_trace_Const && ir->ins[val].imm == 0) {
                    clr_k = (int32_t)k;
                }
                else {
                    return 0;
                }
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
            _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
            if ((v == (_PyJitRef)dup_k || (ld_k >= 0 && v == (_PyJitRef)ld_k)) &&
                clr_k >= 0) {
                close_k = (int32_t)k;
                break;
            }
            return 0;
        }
        if (mj_ins_can_observe_frame_slots(ir, ins) || _PyJitOp_MayRelease(ins->op)) {
            return 0;
        }
    }
    if (clr_k < 0 || close_k < 0) {
        return 0;
    }
    uint8_t rkind = 0;
    int16_t rslot = -1;
    int64_t rconst = 0;
    if (!mj_source_holds(ir, s, dup_k, (uint32_t)close_k, temp_slot, &rkind, &rslot, &rconst)) {
        return 0;
    }
    if (!mj_dup_uses_borrowing(b, (_PyJitRef)dup_k, (uint32_t)close_k, st_k, close_k, 0)) {
        return 0;
    }
    if (ld_k >= 0 &&
        !mj_dup_uses_borrowing(b, (_PyJitRef)ld_k, (uint32_t)close_k, -1, close_k, 0)) {
        return 0;
    }
    uint16_t guards[MJ_MAX_GUARD_FIXUPS];
    int ng = mj_collect_guards_in_range(ir, (uint32_t)st_k, (uint32_t)clr_k, guards, MJ_MAX_GUARD_FIXUPS);
    if (ng < 0 || (ng > 0 && b->is_cold) || fl->n + ng > MJ_MAX_GUARD_FIXUPS) {
        return 0;
    }
    int can_drop_store = (ng == 0 || rkind != MJ_FIXUP_INPLACE_DUP) &&
                         mj_slot_zero_before(ir, temp_slot, (uint32_t)st_k);
    for (int gi = 0; gi < ng; gi++) {
        uint8_t fk = can_drop_store ? rkind : MJ_FIXUP_INPLACE_DUP;
        mj_fixup_add(fl, guards[gi], (int16_t)temp_slot, fk, rslot, rconst);
    }
    if (ld_k >= 0) {
        mj_replace_ref(b, (_PyJitRef)ld_k, s);
        mj_erase_ins(ir, (uint32_t)ld_k);
    }
    mj_replace_ref(b, (_PyJitRef)dup_k, s);
    mj_erase_ins(ir, dup_k);
    mj_erase_ins(ir, (uint32_t)close_k);
    if (can_drop_store) {
        mj_erase_ins(ir, (uint32_t)st_k);
        mj_erase_ins(ir, (uint32_t)clr_k);
    }
    return 1;
}

typedef struct {
    int32_t ld_k;
    int32_t clr_k;
    int32_t close_k;
} MJSuccRetire;

/* Find an immediate prefix retire of temp_slot in successor block sb:
 * ld = LoadField(Frame.slots, temp_slot); InitField(Frame.slots, temp_slot, 0);
 * own.Close(ld) with no prior guard, release, or other uncancelled close. */
static int
mj_find_succ_prefix_retire(const MJBlock *sb, int temp_slot, MJSuccRetire *out)
{
    const _PyJitIR *ir = sb->ir;
    int32_t ld_k = -1, clr_k = -1, close_k = -1;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (_PyJitOp_IsBlockPrelude(ins->op)) {
            continue;
        }
        if (ins->snap != _PyJIT_NO_SNAP) {
            return 0;
        }
        int sl = -1;
        if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
            if (sl == temp_slot) {
                if (ld_k >= 0 || clr_k >= 0) {
                    return 0;
                }
                ld_k = (int32_t)k;
            }
            continue;
        }
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            _PyJitRef val = _PyJitIR_Operands(ir, ins)[1];
            int is_zero = (val < ir->nins && ir->ins[val].op == _PyJIT_OP_trace_Const &&
                           ir->ins[val].imm == 0);
            if (!is_zero) {
                return 0;
            }
            if (sl == temp_slot) {
                if (clr_k >= 0) {
                    return 0;
                }
                clr_k = (int32_t)k;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
            _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
            if (ld_k >= 0 && clr_k >= 0 && v == (_PyJitRef)ld_k) {
                close_k = (int32_t)k;
                break;
            }
            /* An earlier uncancelled own.Close could run arbitrary Python! */
            return 0;
        }
        return 0;
    }
    if (ld_k < 0 || clr_k < 0 || close_k < 0) {
        return 0;
    }
    if (!mj_dup_uses_borrowing(sb, (_PyJitRef)ld_k, (uint32_t)close_k, -1, close_k, 0)) {
        return 0;
    }
    /* Ensure ld_k has zero other uses (only close_k) */
    for (uint32_t k = (uint32_t)ld_k + 1; k < ir->nins; k++) {
        if ((int32_t)k == close_k) {
            continue;
        }
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (args[i] == (_PyJitRef)ld_k) {
                return 0;
            }
        }
    }
    *out = (MJSuccRetire){ld_k, clr_k, close_k};
    return 1;
}

static int
mj_const_pinned_by_code(PyCodeObject *code, int64_t imm)
{
    PyValueBorrow v = {(uintptr_t)imm};
    if (!PyValue_IsObject(v) || !_PyValue_PointerOwnsCount(v)) {
        return 1;
    }
    if (code == NULL || code->co_consts == NULL || !PyTuple_CheckExact(code->co_consts)) {
        return 0;
    }
    Py_ssize_t n = PyTuple_GET_SIZE(code->co_consts);
    for (Py_ssize_t i = 0; i < n; i++) {
        if ((int64_t)_PyValue_Word(PyTuple_GET_VALUE(code->co_consts, i)) == imm) {
            return 1;
        }
    }
    return 0;
}

static int
mj_elide_cross_block_retires(MJMethod *m, uint32_t bi, int nfixed,
                             const uint32_t *pred_count, MJGuardFixupList *fl)
{
    MJBlock *p = &m->blocks[bi];
    if (p->is_cold || p->ir->nins == 0) {
        return 0;
    }
    int32_t succs[MJ_MAX_CASES];
    int nsucc = 0;
    int is_cases = 0;
    int cases_may_release = 0;
    if (p->term == MJ_TERM_JUMP && p->succ[0] >= 0) {
        succs[nsucc++] = p->succ[0];
    }
    else if (p->term == MJ_TERM_BRANCH && p->succ[0] >= 0 && p->succ[1] >= 0 &&
             p->succ[0] != p->succ[1]) {
        succs[nsucc++] = p->succ[0];
        succs[nsucc++] = p->succ[1];
    }
    else if (p->term == MJ_TERM_CASES && p->u.cases.ncases >= 1 &&
             p->u.cases.ncases <= MJ_MAX_CASES) {
        is_cases = 1;
        const _PyJitOpInfo *ci = &_PyJit_Ops[p->u.cases.call_op];
        if (ci->frame_args || ci->binds_args || ci->dead_frame) {
            return 0;
        }
        cases_may_release = (_PyJitOp_MayRelease(p->u.cases.call_op) ||
                             _PyJitOp_WritesField(p->u.cases.call_op,
                                                  _PyJIT_FIELD_Frame_slots));
        for (int i = 0; i < p->u.cases.ncases; i++) {
            if (p->succ[i] < 0) {
                return 0;
            }
            for (int j = 0; j < nsucc; j++) {
                if (succs[j] == p->succ[i]) {
                    return 0;
                }
            }
            succs[nsucc++] = p->succ[i];
        }
    }
    else {
        return 0;
    }
    for (int i = 0; i < nsucc; i++) {
        const MJBlock *sb = &m->blocks[succs[i]];
        if ((uint32_t)succs[i] == bi || pred_count[succs[i]] != 1 ||
            sb->has_body_gate || sb->py_word >= 0 || sb->ir->nins == 0) {
            return 0;
        }
    }

    int changed = 0;
    _PyJitIR *pir = p->ir;
    for (int pass = 0; pass < 4; pass++) {
        int pass_changed = 0;
        for (int32_t dup_k = (int32_t)pir->nins - 1; dup_k >= 0; dup_k--) {
            if (pir->ins[dup_k].op != _PyJIT_OP_own_Dup || pir->ins[dup_k].nargs != 1) {
                continue;
            }
            _PyJitRef s = _PyJitIR_Operands(pir, &pir->ins[dup_k])[0];
            if (s >= (uint32_t)dup_k || pir->ins[s].rep != _PyJIT_REP_WORD) {
                continue;
            }
            if (is_cases && cases_may_release) {
                /* Across a releasing/Python-running CASES call, only constants
                 * pinned alive by m->code->co_consts remain valid without an
                 * extra refcount held in the temp slot. */
                if (pir->ins[s].op != _PyJIT_OP_trace_Const ||
                    !mj_const_pinned_by_code(m->code, pir->ins[s].imm)) {
                    continue;
                }
            }
            int32_t st_k = -1;
            int temp_slot = -1;
            for (uint32_t k = (uint32_t)dup_k + 1; k < pir->nins; k++) {
                int sl = -1;
                if (mj_is_cur_frame_slot_store(pir, &pir->ins[k], &sl) &&
                    _PyJitIR_Operands(pir, &pir->ins[k])[1] == (_PyJitRef)dup_k &&
                    sl >= nfixed) {
                    st_k = (int32_t)k;
                    temp_slot = sl;
                    break;
                }
            }
            if (st_k < 0) {
                continue;
            }
            uint16_t pre_g[4];
            if (mj_collect_guards_in_range(pir, (uint32_t)dup_k, (uint32_t)st_k, pre_g, 4) != 0) {
                continue;
            }
            if (!mj_dup_uses_borrowing(p, (_PyJitRef)dup_k, pir->nins, st_k, -1, is_cases)) {
                continue;
            }
            /* Verify temp_slot is untouched after st_k in P and no frame-observing op runs */
            int p_ok = 1;
            for (uint32_t k = (uint32_t)st_k + 1; k < pir->nins; k++) {
                const _PyJitIns *ins = &pir->ins[k];
                int sl = -1;
                if (mj_is_cur_frame_slot_store(pir, ins, &sl)) {
                    if (sl == temp_slot) {
                        p_ok = 0;
                        break;
                    }
                    continue;
                }
                if (mj_is_cur_frame_slot_load(pir, ins, &sl)) {
                    if (sl == temp_slot) {
                        p_ok = 0;
                        break;
                    }
                    continue;
                }
                if (mj_ins_can_observe_frame_slots(pir, ins) || _PyJitOp_MayRelease(ins->op)) {
                    p_ok = 0;
                    break;
                }
            }
            if (!p_ok) {
                continue;
            }
            uint8_t rkind = 0;
            int16_t rslot = -1;
            int64_t rconst = 0;
            if (!mj_source_holds(pir, s, (uint32_t)dup_k, pir->nins, temp_slot,
                                 &rkind, &rslot, &rconst)) {
                continue;
            }
            MJSuccRetire sret[MJ_MAX_CASES];
            int all_retire = 1;
            for (int i = 0; i < nsucc; i++) {
                if (!mj_find_succ_prefix_retire(&m->blocks[succs[i]], temp_slot, &sret[i])) {
                    all_retire = 0;
                    break;
                }
            }
            if (!all_retire) {
                continue;
            }
            uint16_t guards[MJ_MAX_GUARD_FIXUPS];
            int ng = mj_collect_guards_in_range(pir, (uint32_t)st_k, pir->nins - 1,
                                                guards, MJ_MAX_GUARD_FIXUPS);
            if (ng < 0 || fl->n + ng > MJ_MAX_GUARD_FIXUPS) {
                continue;
            }
            int can_drop_store = (ng == 0 || rkind != MJ_FIXUP_INPLACE_DUP) &&
                                 mj_slot_zero_before(pir, temp_slot, (uint32_t)st_k);
            if (is_cases && cases_may_release && !can_drop_store) {
                /* Must not leave an unowned copy in Frame.slots across a
                 * releasing/Python-running call (GC/unwind would double-close). */
                continue;
            }
            for (int gi = 0; gi < ng; gi++) {
                uint8_t fk = can_drop_store ? rkind : MJ_FIXUP_INPLACE_DUP;
                mj_fixup_add(fl, guards[gi], (int16_t)temp_slot, fk, rslot, rconst);
            }
            mj_replace_ref(p, (_PyJitRef)dup_k, s);
            mj_erase_ins(pir, (uint32_t)dup_k);
            if (can_drop_store) {
                mj_erase_ins(pir, (uint32_t)st_k);
            }
            for (int i = 0; i < nsucc; i++) {
                _PyJitIR *sir = m->blocks[succs[i]].ir;
                mj_erase_ins(sir, (uint32_t)sret[i].ld_k);
                mj_erase_ins(sir, (uint32_t)sret[i].close_k);
                if (can_drop_store) {
                    mj_erase_ins(sir, (uint32_t)sret[i].clr_k);
                }
            }
            pass_changed = 1;
            changed = 1;
        }
        if (!pass_changed) {
            break;
        }
    }
    return changed;
}

/* Whole-method borrowed-RC elision pass: deletes proven-uncounted own.Dup /
 * own.Close, cancels intra-block and cross-block borrowed own.Dup/own.Close
 * pairs, and defers own.Dup on uncounted-guarded temps to cold guard fixups. */
static int
mj_elide_rc(MJMethod *m)
{
    uint32_t orig_nb = m->nblocks;
    if (orig_nb == 0 || m->code == NULL) {
        return 0;
    }
    int any_rc_ins = 0;
    for (uint32_t bi = 0; bi < orig_nb && !any_rc_ins; bi++) {
        if (m->blocks[bi].is_cold) {
            continue;
        }
        const _PyJitIR *ir = m->blocks[bi].ir;
        for (uint32_t k = 0; k < ir->nins; k++) {
            uint16_t op = ir->ins[k].op;
            if (op == _PyJIT_OP_own_Dup || op == _PyJIT_OP_own_Close) {
                any_rc_ins = 1;
                break;
            }
        }
    }
    if (!any_rc_ins) {
        return 0;
    }
    uint8_t reach_stk[256];
    uint32_t bfs_stk[256];
    uint32_t pred_stk[256];
    uint8_t *reach = orig_nb <= 256 ? reach_stk : _PyJitZone_Alloc(&m->zone, (size_t)orig_nb);
    uint32_t *bfs_q = orig_nb <= 256 ? bfs_stk : _PyJitZone_Alloc(&m->zone, (size_t)orig_nb * sizeof(uint32_t));
    uint32_t *pred_count = orig_nb <= 256 ? pred_stk : _PyJitZone_Alloc(&m->zone, (size_t)orig_nb * sizeof(uint32_t));
    if (reach == NULL || bfs_q == NULL || pred_count == NULL) {
        return 0;
    }
    _PyMethodJit_ComputeReachability(m, reach, bfs_q);
    memset(pred_count, 0, (size_t)orig_nb * sizeof(uint32_t));
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered && m->winfo[w].entry_block >= 0) {
            pred_count[m->winfo[w].entry_block]++;
        }
    }
    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        if (!reach[bi]) {
            continue;
        }
        const MJBlock *b = &m->blocks[bi];
        int32_t succs[MJ_MAX_CASES];
        int ns = 0;
        _PyMethodJit_BlockSuccs(b, succs, &ns);
        for (int i = 0; i < ns; i++) {
            pred_count[succs[i]]++;
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            if (b->guard_targets[g] >= 0) {
                pred_count[b->guard_targets[g]]++;
            }
        }
    }

    int nfixed = _PyCode_IRFixed(m->code);
    int any_changed = 0;
    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        if (!reach[bi] || m->blocks[bi].is_cold) {
            continue;
        }
        _PyJitIR *ir = m->blocks[bi].ir;
        int has_dup = 0, has_close = 0;
        for (uint32_t k = 0; k < ir->nins; k++) {
            uint16_t op = ir->ins[k].op;
            if (op == _PyJIT_OP_own_Dup) {
                has_dup = 1;
            }
            else if (op == _PyJIT_OP_own_Close) {
                has_close = 1;
            }
        }
        if (!has_dup && !has_close) {
            continue;
        }
        _PyJitFacts facts;
        int have_facts = (m->blocks[bi].nguards > 0 &&
                          _PyJitFacts_Build(&facts, ir) == 0);
        if (have_facts && mj_elide_block_uncounted(&m->blocks[bi], &facts)) {
            any_changed = 1;
        }
        MJGuardFixupList fl = {.n = 0};
        if (has_dup) {
            for (uint32_t k = 0; k < ir->nins; k++) {
                if (ir->ins[k].op != _PyJIT_OP_own_Dup || ir->ins[k].nargs != 1) {
                    continue;
                }
                if (mj_try_cancel_intra_dup(&m->blocks[bi], k, nfixed,
                                            have_facts ? &facts : NULL, &fl)) {
                    any_changed = 1;
                }
            }
            if (mj_elide_cross_block_retires(m, bi, nfixed, pred_count, &fl)) {
                any_changed = 1;
            }
        }
        if (fl.n > 0) {
            if (mj_apply_guard_fixups(m, bi, &fl) < 0) {
                return -1;
            }
            any_changed = 1;
        }
    }
    if (any_changed) {
        _PyMethodJit_Verify(m);
    }
    return any_changed;
}

/* ---- Dominator tree, natural loops, and cross-block facts (Stage 1) ---- */

#define MJ_DOM_MAX_TRACKED  8

typedef struct {
    int16_t slot;
    const void *exact_tp;
    uint32_t type_ver;
    uint64_t shape;
} MJSlotObjFact;

typedef struct {
    uint64_t slot_is_int;
    uint64_t slot_is_float;
    uint64_t slot_is_obj;
    uint64_t slot_is_tagged_index;
    uint64_t slot_is_uncounted;
    uint8_t globals_checked;
    uint8_t builtins_checked;
    uint8_t globals_valid_ok;
    uint8_t builtins_valid_ok;
    uint8_t nobj;
    MJSlotObjFact obj[MJ_DOM_MAX_TRACKED];
} MJDomFacts;

static int
mj_ins_may_mutate_heap(const _PyJitIns *ins)
{
    if (ins->op == _PyJIT_OP_own_Close && (ins->imm & _PyJIT_CLOSE_NODRAIN) != 0) {
        return 0;
    }
    if (mj_op_writes_non_frame_mem(ins)) {
        return 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    return (info->effects & (_PyJIT_EFFECT_runs_python |
                             _PyJIT_EFFECT_polls |
                             _PyJIT_EFFECT_switches_frame)) != 0 ||
           info->reentry >= _PyJIT_REENTRY_DRAINS;
}

static int
mj_call_may_mutate_heap(uint16_t op)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    return _PyJitOp_MayRelease(op) ||
           (info->effects & (_PyJIT_EFFECT_writes |
                             _PyJIT_EFFECT_runs_python |
                             _PyJIT_EFFECT_polls |
                             _PyJIT_EFFECT_switches_frame)) != 0 ||
           info->reentry >= _PyJIT_REENTRY_DRAINS;
}

static void
mj_compact_block_guards(MJBlock *b)
{
    _PyJitIR *ir = b->ir;
    uint16_t remap[MJ_MAX_BLOCK_GUARDS];
    int32_t new_targets[MJ_MAX_BLOCK_GUARDS];
    uint16_t new_n = 0;
    for (uint16_t g = 0; g < b->nguards; g++) {
        remap[g] = _PyJIT_NO_SNAP;
    }
    for (uint32_t k = 0; k < ir->nins; k++) {
        uint16_t s = ir->ins[k].snap;
        if (s != _PyJIT_NO_SNAP) {
            assert(s < b->nguards);
            if (remap[s] == _PyJIT_NO_SNAP) {
                remap[s] = new_n;
                new_targets[new_n] = b->guard_targets[s];
                new_n++;
            }
            ir->ins[k].snap = remap[s];
        }
    }
    if (new_n != b->nguards) {
        memcpy(b->guard_targets, new_targets, (size_t)new_n * sizeof(int32_t));
        b->nguards = new_n;
        ir->nsnaps = new_n;
    }
}

static void
mj_mark_term_uses(const MJBlock *b, uint32_t *uses, uint32_t nins)
{
#define MJ_USE(r) do { if ((r) < nins) uses[(r)]++; } while (0)
    switch (b->term) {
        case MJ_TERM_BRANCH:
            MJ_USE(b->u.branch.cond);
            break;
        case MJ_TERM_CASES:
            for (int i = 0; i < b->u.cases.call_nargs; i++) {
                MJ_USE(b->u.cases.call_args[i]);
            }
            MJ_USE(b->u.cases.call_out_slot);
            break;
        case MJ_TERM_TAKE_ARGS:
            MJ_USE(b->u.take_args.child);
            MJ_USE(b->u.take_args.dst_off);
            MJ_USE(b->u.take_args.first);
            MJ_USE(b->u.take_args.count);
            break;
        case MJ_TERM_ALLOC_INIT:
            MJ_USE(b->u.alloc_init.cls);
            break;
        case MJ_TERM_GEN_SUSPEND:
            MJ_USE(b->u.gen_suspend.value);
            break;
        case MJ_TERM_GEN_RETURN:
            MJ_USE(b->u.gen_return.value);
            break;
        case MJ_TERM_EXIT_DISPATCH:
            MJ_USE(b->u.dispatch.frame);
            MJ_USE(b->u.dispatch.pc);
            break;
        default:
            break;
    }
#undef MJ_USE
}

static void
mj_dce_block(_PyJitZone *zone, MJBlock *b)
{
    _PyJitIR *ir = b->ir;
    uint32_t nins = ir->nins;
    if (nins == 0) {
        return;
    }
    uint32_t *uses = _PyJitZone_Alloc(zone, (size_t)nins * sizeof(uint32_t));
    if (uses == NULL) {
        return;
    }
    memset(uses, 0, (size_t)nins * sizeof(uint32_t));
    mj_mark_term_uses(b, uses, nins);
    for (uint32_t k = 0; k < nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (a[i] < nins) {
                uses[a[i]]++;
            }
        }
    }
    for (int32_t k = (int32_t)nins - 1; k >= 0; k--) {
        if (uses[k] != 0) {
            continue;
        }
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        if (info->lowering != _PyJIT_LOWER_MACHINE ||
            ins->rep == _PyJIT_REP_NONE ||
            ins->snap != _PyJIT_NO_SNAP ||
            _PyJitOp_IsBlockPrelude(ins->op) ||
            ins->op == _PyJIT_OP_trace_Slot ||
            _PyJitOp_IsDceRoot(ins->op) ||
            _PyJitOp_IsRc(ins->op) ||
            (info->effects & ~_PyJIT_EFFECT_reads) != 0) {
            continue;
        }
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (a[i] < nins && uses[a[i]] > 0) {
                uses[a[i]]--;
            }
        }
        mj_erase_ins(ir, (uint32_t)k);
    }
}

static int
mj_dom_mark_must_ext(const MJMethod *m, const uint8_t *reach,
                     const uint8_t *is_cold, uint8_t *is_must_ext,
                     uint8_t *is_cold_rejoin, uint8_t *is_jw_hdr)
{
    uint32_t nb = m->nblocks;
    memset(is_must_ext, 0, (size_t)nb);
    if (is_cold_rejoin != NULL) {
        memset(is_cold_rejoin, 0, (size_t)nb);
    }
    if (is_jw_hdr != NULL) {
        memset(is_jw_hdr, 0, (size_t)nb);
    }
    /* First identify non-gap JUMP_WARM loop headers so external resumes and
     * cold predecessors (e.g. Resume.Poll slow path) can be routed through
     * cold ext_H / PH adapters instead of wiping all loop facts. */
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!reach[bi]) {
            continue;
        }
        const MJBlock *b = &m->blocks[bi];
        if (b->term == MJ_TERM_JUMP_WARM && b->succ[0] >= 0) {
            uint32_t tw = b->u.jump_warm.target;
            uint32_t jw = b->u.jump_warm.word;
            int has_gap = 0;
            for (uint32_t u = tw; u < jw; ) {
                if (m->winfo[u].is_head && !m->winfo[u].lowered) {
                    has_gap = 1;
                    break;
                }
                uint32_t wl = (uint32_t)_PyIR_WordLength(m->words[u]);
                u += wl ? wl : 1;
            }
            if (has_gap) {
                /* _PyJit_WarmBackedge resumes at Jump.Warm itself when a loop
                 * has an unlowered word; keep both Jump.Warm and header open. */
                is_must_ext[bi] = 1;
                is_must_ext[b->succ[0]] = 1;
            }
            else if (is_jw_hdr != NULL && !is_cold[b->succ[0]]) {
                is_jw_hdr[b->succ[0]] = 1;
            }
        }
    }
    int prev_resumes_next = 0;
    int prev_is_resume = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head) {
            continue;
        }
        int ext_resume = _PyMethodJit_WordNeedsExternalEntry(
            m, w, &prev_resumes_next);
        int after_resume = prev_is_resume;
        prev_is_resume = (_PyIR_HandlerFamily[m->winfo[w].handler] == IR_FAMILY_Resume);
        int32_t eb = m->winfo[w].entry_block;
        if (m->winfo[w].lowered && eb >= 0 && (uint32_t)eb < nb && reach[eb]) {
            int jw_h = (is_jw_hdr != NULL && is_jw_hdr[eb]);
            if (w == 0 || m->winfo[w].is_exc_handler || is_cold[eb] ||
                ((ext_resume || after_resume) && !jw_h)) {
                is_must_ext[eb] = 1;
                if (jw_h) {
                    is_jw_hdr[eb] = 0;
                }
            }
        }
    }
    int any_cold_rejoin = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!reach[bi]) {
            continue;
        }
        const MJBlock *b = &m->blocks[bi];
        if (is_cold[bi]) {
            int32_t succs[MJ_MAX_CASES];
            int ns = 0;
            _PyMethodJit_BlockSuccs(b, succs, &ns);
            for (int i = 0; i < ns; i++) {
                if (succs[i] >= 0 && !is_cold[succs[i]] &&
                    (is_jw_hdr == NULL || !is_jw_hdr[succs[i]])) {
                    if (is_cold_rejoin != NULL) {
                        is_cold_rejoin[succs[i]] = 1;
                        any_cold_rejoin = 1;
                    }
                    else {
                        is_must_ext[succs[i]] = 1;
                    }
                }
            }
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            int32_t gt = b->guard_targets[g];
            if (gt >= 0 && !is_cold[gt]) {
                is_must_ext[gt] = 1;
                if (is_jw_hdr != NULL) {
                    is_jw_hdr[gt] = 0;
                }
            }
        }
    }
    return any_cold_rejoin;
}

#define MJ_DOM_STACK_NB 32

static void
mj_dom_compute_rpo(MJMethod *m, MJDomTree *dt, const uint8_t *is_cold,
                   uint8_t *scratch)
{
    uint32_t nb = dt->nb;
    uint32_t root = dt->root;
    size_t n1 = (size_t)(nb + 1);
    uint32_t *stk_node = (uint32_t *)scratch;
    uint32_t *stk_edge = stk_node + n1;
    uint32_t *post = stk_edge + n1;
    uint8_t *vis = (uint8_t *)(post + n1);

    for (int pass = 0; pass < 2; pass++) {
        memset(vis, 0, n1);
        uint32_t sp = 0, npost = 0;
        vis[root] = 1;
        stk_node[sp] = root;
        stk_edge[sp] = 0;
        sp++;
        while (sp > 0) {
            uint32_t u = stk_node[sp - 1];
            uint32_t ei = stk_edge[sp - 1];
            if (u == root) {
                while (ei < nb &&
                       !(dt->reach[ei] && !is_cold[ei] && dt->is_must_ext[ei])) {
                    ei++;
                }
                if (ei < nb) {
                    stk_edge[sp - 1] = ei + 1;
                    if (!vis[ei]) {
                        vis[ei] = 1;
                        stk_node[sp] = ei;
                        stk_edge[sp] = 0;
                        sp++;
                    }
                    continue;
                }
            }
            else {
                const MJBlock *b = &m->blocks[u];
                int32_t succs[MJ_MAX_CASES];
                int ns = 0;
                _PyMethodJit_BlockSuccs(b, succs, &ns);
                if (ei < (uint32_t)ns) {
                    stk_edge[sp - 1] = ei + 1;
                    int32_t v = succs[ei];
                    if (v >= 0 && !is_cold[v] && !vis[v]) {
                        vis[v] = 1;
                        stk_node[sp] = (uint32_t)v;
                        stk_edge[sp] = 0;
                        sp++;
                    }
                    continue;
                }
            }
            post[npost++] = u;
            sp--;
        }
        int added = 0;
        if (pass == 0) {
            for (uint32_t bi = 0; bi < nb; bi++) {
                if (dt->reach[bi] && !is_cold[bi] && !vis[bi]) {
                    dt->is_must_ext[bi] = 1;
                    added = 1;
                }
            }
        }
        if (!added) {
            memset(dt->rpo_idx, 0xFF, n1 * sizeof(int32_t));
            dt->nrpo = npost;
            for (uint32_t i = 0; i < npost; i++) {
                uint32_t node = post[npost - 1 - i];
                dt->rpo_order[i] = node;
                dt->rpo_idx[node] = (int32_t)i;
            }
            return;
        }
    }
}

static int32_t
mj_dom_intersect(const MJDomTree *dt, int32_t b1, int32_t b2)
{
    while (b1 != b2) {
        while (dt->rpo_idx[b1] > dt->rpo_idx[b2]) {
            b1 = dt->idom[b1];
        }
        while (dt->rpo_idx[b2] > dt->rpo_idx[b1]) {
            b2 = dt->idom[b2];
        }
    }
    return b1;
}

static int
mj_dom_build_preds(MJMethod *m, MJDomTree *dt, const uint8_t *is_cold,
                   uint8_t *scratch)
{
    uint32_t nb = dt->nb;
    size_t n1 = (size_t)(nb + 1);
    uint32_t *deg = (uint32_t *)scratch;
    uint32_t *cur = deg + n1;
    memset(deg, 0, n1 * sizeof(uint32_t));
    uint32_t total = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!dt->reach[bi]) {
            continue;
        }
        if (dt->is_must_ext[bi]) {
            deg[bi]++;
            total++;
        }
        const MJBlock *b = &m->blocks[bi];
        int32_t succs[MJ_MAX_CASES];
        int ns = 0;
        _PyMethodJit_BlockSuccs(b, succs, &ns);
        for (int i = 0; i < ns; i++) {
            if (!is_cold[succs[i]]) {
                deg[succs[i]]++;
                total++;
            }
        }
    }
    dt->pred_edges = _PyJitZone_Alloc(&m->zone, (size_t)(total + 1) * sizeof(uint32_t));
    if (dt->pred_edges == NULL) {
        return -1;
    }
    uint32_t acc = 0;
    for (uint32_t bi = 0; bi <= nb; bi++) {
        dt->pred_off[bi] = acc;
        cur[bi] = acc;
        acc += deg[bi];
    }
    dt->pred_off[nb + 1] = acc;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!dt->reach[bi]) {
            continue;
        }
        if (dt->is_must_ext[bi]) {
            uint32_t pos = cur[bi]++;
            dt->pred_edges[pos] = dt->root;
        }
        const MJBlock *b = &m->blocks[bi];
        int32_t succs[MJ_MAX_CASES];
        int ns = 0;
        _PyMethodJit_BlockSuccs(b, succs, &ns);
        for (int i = 0; i < ns; i++) {
            if (!is_cold[succs[i]]) {
                uint32_t pos = cur[succs[i]]++;
                dt->pred_edges[pos] = bi;
            }
        }
    }
    return 0;
}

static void
mj_dom_summarize_blocks(const MJMethod *m, MJDomTree *dt)
{
    uint32_t nb = dt->nb;
    int nfixed = (m->code != NULL) ? _PyCode_IRFixed(m->code) : MJ_DOM_MAX_SLOTS;
    uint64_t local_mask = (nfixed >= MJ_DOM_MAX_SLOTS) ? ~0ULL
                        : (nfixed <= 0 ? 0ULL : ((1ULL << nfixed) - 1ULL));
    memset(dt->blk_writes_slot, 0, (size_t)nb * sizeof(uint64_t));
    memset(dt->blk_may_mutate_heap, 0, (size_t)nb);
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!dt->reach[bi]) {
            continue;
        }
        const MJBlock *b = &m->blocks[bi];
        const _PyJitIR *ir = b->ir;
        uint64_t ws = 0;
        uint8_t mh = 0;
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            int sl = -1;
            if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
                if (sl < MJ_DOM_MAX_SLOTS) {
                    ws |= (1ULL << sl);
                }
                continue;
            }
            if (ins->op == _PyJIT_OP_obj_AddressAt &&
                ins->field == _PyJIT_FIELD_Frame_slots) {
                if (ins->imm >= 0 && ins->imm < MJ_DOM_MAX_SLOTS) {
                    ws |= (1ULL << ins->imm);
                }
                else {
                    ws = ~0ULL;
                }
                continue;
            }
            if (mj_op_can_write_frame_slots(ins)) {
                const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
                ws |= (info->binds_args || info->dead_frame ||
                       _PyJitOp_WritesField(ins->op, _PyJIT_FIELD_Frame_slots))
                    ? ~0ULL : local_mask;
            }
            if (mj_ins_may_mutate_heap(ins)) {
                mh = 1;
            }
        }
        if (b->term == MJ_TERM_CASES) {
            if (b->u.cases.drain_after || mj_call_may_write_slots(b->u.cases.call_op)) {
                const _PyJitOpInfo *ci = &_PyJit_Ops[b->u.cases.call_op];
                ws |= (ci->binds_args || ci->dead_frame ||
                       _PyJitOp_WritesField(b->u.cases.call_op,
                                            _PyJIT_FIELD_Frame_slots))
                    ? ~0ULL : local_mask;
            }
            if (b->u.cases.drain_after || mj_call_may_mutate_heap(b->u.cases.call_op)) {
                mh = 1;
            }
        }
        else if (b->term == MJ_TERM_SPEND_ARGS || b->term == MJ_TERM_ALLOC_INIT) {
            ws = ~0ULL;
            mh = 1;
        }
        dt->blk_writes_slot[bi] = ws;
        dt->blk_may_mutate_heap[bi] = mh;
    }
}

/* Verify that every cold block rejoining the interior (x != h) of loop h is
 * only reachable from hot blocks dominated by h, and summarize those cold
 * blocks' slot-write / heap-mutation effects.  Returns 0 if an external cold
 * path enters the loop interior (irreducible), 1 if safe. */
static int
mj_dom_loop_cold_effects(const MJMethod *m, const MJDomTree *dt, uint32_t h,
                         const uint32_t *wk, uint32_t qt,
                         const uint8_t *is_cold,
                         const uint32_t *ap_off, const uint32_t *ap_edges,
                         uint8_t *cold_mark, uint32_t *cold_q,
                         uint64_t *cold_ws, uint8_t *cold_mh)
{
    *cold_ws = 0;
    *cold_mh = 0;
    if (ap_off == NULL) {
        return 1;
    }
    uint32_t cqh = 0, cqt = 0;
    for (uint32_t qi = 0; qi < qt; qi++) {
        uint32_t bi = wk[qi];
        if (!dt->is_cold_rejoin[bi]) {
            continue;
        }
        for (uint32_t pi = ap_off[bi]; pi < ap_off[bi + 1]; pi++) {
            uint32_t p = ap_edges[pi];
            if (is_cold[p] && !cold_mark[p]) {
                cold_mark[p] = 1;
                cold_q[cqt++] = p;
            }
        }
    }
    if (cqt == 0) {
        return 1;
    }
    int ok = 1;
    uint64_t ws = 0;
    uint8_t mh = 0;
    int has_sum = (dt->blk_writes_slot != NULL);
    while (cqh < cqt) {
        uint32_t cb = cold_q[cqh++];
        if (m->blocks[cb].py_word >= 0 &&
            m->winfo[m->blocks[cb].py_word].entry_block == (int32_t)cb) {
            ok = 0;
            break;
        }
        if (has_sum) {
            ws |= dt->blk_writes_slot[cb];
            mh |= dt->blk_may_mutate_heap[cb];
        }
        for (uint32_t pi = ap_off[cb]; pi < ap_off[cb + 1]; pi++) {
            uint32_t p = ap_edges[pi];
            if (is_cold[p]) {
                if (!cold_mark[p]) {
                    cold_mark[p] = 1;
                    cold_q[cqt++] = p;
                }
            }
            else if (dt->rpo_idx[p] < 0 || !mj_dom_dominates(dt, h, p)) {
                ok = 0;
                break;
            }
        }
        if (!ok) {
            break;
        }
    }
    for (uint32_t ci = 0; ci < cqt; ci++) {
        cold_mark[cold_q[ci]] = 0;
    }
    if (ok) {
        *cold_ws = ws;
        *cold_mh = mh;
    }
    return ok;
}

static void
mj_dom_detect_loops(MJMethod *m, MJDomTree *dt, const uint8_t *is_cold,
                    const uint32_t *ap_off, const uint32_t *ap_edges,
                    uint8_t *scratch)
{
    uint32_t nb = dt->nb;
    uint32_t *wk = (uint32_t *)scratch;
    uint32_t *cold_q = wk + nb;
    uint8_t *in_this = (uint8_t *)(cold_q + nb);
    uint8_t *cold_mark = in_this + nb;
    uint8_t *has_latch = cold_mark + nb;
    memset(in_this, 0, (size_t)nb * 3u);
    memset(dt->loop_hdr, 0xFF, (size_t)nb * sizeof(int32_t));
    memset(dt->loop_id_of_hdr, 0xFF, (size_t)nb * sizeof(int16_t));
    dt->nloops = 0;
    for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
        uint32_t bi = dt->rpo_order[ri];
        const MJBlock *b = &m->blocks[bi];
        int32_t succs[MJ_MAX_CASES];
        int ns = 0;
        _PyMethodJit_BlockSuccs(b, succs, &ns);
        for (int i = 0; i < ns; i++) {
            uint32_t h = (uint32_t)succs[i];
            if (dt->rpo_idx[h] >= 0 && mj_dom_dominates(dt, h, bi)) {
                has_latch[h] = 1;
            }
        }
    }
    for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
        uint32_t h = dt->rpo_order[ri];
        if (!has_latch[h] || dt->nloops >= MJ_DOM_MAX_LOOPS) {
            continue;
        }
        in_this[h] = 1;
        uint32_t qh = 0, qt = 0;
        for (uint32_t pi = dt->pred_off[h]; pi < dt->pred_off[h + 1]; pi++) {
            uint32_t p = dt->pred_edges[pi];
            if (p < nb && !in_this[p] && mj_dom_dominates(dt, h, p)) {
                in_this[p] = 1;
                wk[qt++] = p;
            }
        }
        int has_sum = (dt->blk_writes_slot != NULL);
        uint64_t ws = has_sum ? dt->blk_writes_slot[h] : 0;
        uint8_t mh = has_sum ? dt->blk_may_mutate_heap[h] : 0;
        while (qh < qt) {
            uint32_t x = wk[qh++];
            if (has_sum) {
                ws |= dt->blk_writes_slot[x];
                mh |= dt->blk_may_mutate_heap[x];
            }
            for (uint32_t pi = dt->pred_off[x]; pi < dt->pred_off[x + 1]; pi++) {
                uint32_t p = dt->pred_edges[pi];
                if (p < nb && !in_this[p] && mj_dom_dominates(dt, h, p)) {
                    in_this[p] = 1;
                    wk[qt++] = p;
                }
            }
        }
        uint64_t cold_ws = 0;
        uint8_t cold_mh = 0;
        int ok = mj_dom_loop_cold_effects(m, dt, h, wk, qt, is_cold,
                                          ap_off, ap_edges, cold_mark, cold_q,
                                          &cold_ws, &cold_mh);
        in_this[h] = 0;
        for (uint32_t qi = 0; qi < qt; qi++) {
            in_this[wk[qi]] = 0;
        }
        if (!ok) {
            continue;
        }
        int16_t lid = (int16_t)dt->nloops++;
        dt->loop_id_of_hdr[h] = lid;
        dt->loop_writes_slot[lid] = ws | cold_ws;
        dt->loop_may_mutate_heap[lid] = mh | cold_mh;
        dt->loop_hdr[h] = (int32_t)h;
        for (uint32_t qi = 0; qi < qt; qi++) {
            dt->loop_hdr[wk[qi]] = (int32_t)h;
        }
    }
}

static void
mj_dom_compute_idom(MJDomTree *dt)
{
    uint32_t nb = dt->nb;
    memset(dt->idom, 0xFF, (size_t)(nb + 1) * sizeof(int32_t));
    dt->idom[dt->root] = (int32_t)dt->root;
    for (int iter = 0; iter < 16; iter++) {
        int changed = 0;
        for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
            uint32_t b = dt->rpo_order[ri];
            int32_t new_idom = -1;
            for (uint32_t pi = dt->pred_off[b]; pi < dt->pred_off[b + 1]; pi++) {
                uint32_t p = dt->pred_edges[pi];
                if (dt->idom[p] < 0) {
                    continue;
                }
                new_idom = (new_idom < 0)
                    ? (int32_t)p : mj_dom_intersect(dt, (int32_t)p, new_idom);
            }
            if (new_idom >= 0 && dt->idom[b] != new_idom) {
                dt->idom[b] = new_idom;
                changed = 1;
            }
        }
        if (!changed) {
            break;
        }
    }
}

static int
mj_dom_has_hot_backedge(const MJMethod *m, const MJDomTree *dt)
{
    for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
        uint32_t bi = dt->rpo_order[ri];
        int32_t succs[MJ_MAX_CASES];
        int ns = 0;
        _PyMethodJit_BlockSuccs(&m->blocks[bi], succs, &ns);
        for (int i = 0; i < ns; i++) {
            int32_t s = succs[i];
            if (s >= 0 && dt->rpo_idx[s] >= 0 && dt->rpo_idx[s] <= dt->rpo_idx[bi]) {
                return 1;
            }
        }
    }
    return 0;
}

static int
mj_dom_build_all_preds(MJMethod *m, const MJDomTree *dt, uint8_t *scratch,
                       uint32_t **out_off, uint32_t **out_edges,
                       uint8_t **out_is_ext)
{
    uint32_t nb = dt->nb;
    size_t off_bytes = (size_t)(nb + 1) * sizeof(uint32_t);
    uint8_t *hdr_slab = _PyJitZone_Alloc(&m->zone, off_bytes + (size_t)nb);
    if (hdr_slab == NULL) {
        return -1;
    }
    memset(hdr_slab, 0, off_bytes + (size_t)nb);
    uint32_t *off = (uint32_t *)hdr_slab;
    uint8_t *is_ext = hdr_slab + off_bytes;
    for (uint32_t w = 0; w < m->nwords; w++) {
        int32_t eb = m->winfo[w].entry_block;
        if (eb >= 0 && (uint32_t)eb < nb) {
            is_ext[eb] = 1;
        }
    }
    for (uint32_t u = 0; u < nb; u++) {
        if (!dt->reach[u]) {
            continue;
        }
        const MJBlock *b = &m->blocks[u];
        int32_t succs[MJ_MAX_CASES];
        int ns = 0;
        _PyMethodJit_BlockSuccs(b, succs, &ns);
        for (int i = 0; i < ns; i++) {
            if (succs[i] >= 0 && (uint32_t)succs[i] < nb) {
                off[succs[i] + 1]++;
            }
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            int32_t gt = b->guard_targets[g];
            if (gt >= 0 && (uint32_t)gt < nb) {
                off[gt + 1]++;
            }
        }
    }
    for (uint32_t i = 0; i < nb; i++) {
        off[i + 1] += off[i];
    }
    uint32_t total = off[nb];
    uint32_t *edges = _PyJitZone_Alloc(
        &m->zone, (size_t)(total ? total : 1) * sizeof(uint32_t));
    if (edges == NULL) {
        return -1;
    }
    uint32_t *cur = (uint32_t *)scratch;
    memcpy(cur, off, (size_t)nb * sizeof(uint32_t));
    for (uint32_t u = 0; u < nb; u++) {
        if (!dt->reach[u]) {
            continue;
        }
        const MJBlock *b = &m->blocks[u];
        int32_t succs[MJ_MAX_CASES];
        int ns = 0;
        _PyMethodJit_BlockSuccs(b, succs, &ns);
        for (int i = 0; i < ns; i++) {
            if (succs[i] >= 0 && (uint32_t)succs[i] < nb) {
                edges[cur[succs[i]]++] = u;
            }
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            int32_t gt = b->guard_targets[g];
            if (gt >= 0 && (uint32_t)gt < nb) {
                edges[cur[gt]++] = u;
            }
        }
    }
    *out_off = off;
    *out_edges = edges;
    *out_is_ext = is_ext;
    return 0;
}

static void
mj_dom_analyze_cold_rejoin_one(const MJMethod *m, MJDomTree *dt, uint32_t bi,
                               const uint8_t *is_cold,
                               const uint32_t *ap_off, const uint32_t *ap_edges,
                               const uint8_t *is_ext, uint8_t *cold_vis,
                               uint8_t *hot_vis, uint32_t *cold_q, uint32_t *hot_q)
{
    uint32_t nb = dt->nb;
    int32_t d = dt->idom[bi];
    if (d < 0 || (uint32_t)d == dt->root || (uint32_t)d >= nb || is_cold[d]) {
        return;
    }
    uint32_t cqh = 0, cqt = 0;
    uint32_t hqh = 0, hqt = 0;
    for (uint32_t pi = ap_off[bi]; pi < ap_off[bi + 1]; pi++) {
        uint32_t p = ap_edges[pi];
        if (is_cold[p] && !cold_vis[p]) {
            cold_vis[p] = 1;
            cold_q[cqt++] = p;
        }
    }
    if (cqt == 0) {
        return;
    }
    uint64_t kill_slots = 0;
    uint8_t kill_heap = 0;
    while (cqh < cqt) {
        uint32_t c = cold_q[cqh++];
        if (is_ext[c]) {
            goto cleanup;
        }
        kill_slots |= dt->blk_writes_slot[c];
        kill_heap |= dt->blk_may_mutate_heap[c];
        for (uint32_t pi = ap_off[c]; pi < ap_off[c + 1]; pi++) {
            uint32_t p = ap_edges[pi];
            if (is_cold[p] && !cold_vis[p]) {
                cold_vis[p] = 1;
                cold_q[cqt++] = p;
            }
        }
    }

    int d_guard_enters = 0;
    const MJBlock *db = &m->blocks[d];
    for (uint32_t ci = 0; ci < cqt; ci++) {
        uint32_t c = cold_q[ci];
        for (uint32_t pi = ap_off[c]; pi < ap_off[c + 1]; pi++) {
            uint32_t hb = ap_edges[pi];
            if (is_cold[hb]) {
                continue;
            }
            if (dt->rpo_idx[hb] < 0 || !mj_dom_dominates(dt, (uint32_t)d, hb)) {
                goto cleanup;
            }
            if (hb == (uint32_t)d) {
                for (uint16_t g = 0; g < db->nguards; g++) {
                    if (db->guard_targets[g] == (int32_t)c) {
                        d_guard_enters = 1;
                        break;
                    }
                }
            }
            else if (!hot_vis[hb]) {
                hot_vis[hb] = 1;
                hot_q[hqt++] = hb;
            }
        }
    }
    while (hqh < hqt) {
        uint32_t h = hot_q[hqh++];
        if (dt->is_cold_rejoin[h] || dt->is_must_ext[h]) {
            goto cleanup;
        }
        kill_slots |= dt->blk_writes_slot[h];
        kill_heap |= dt->blk_may_mutate_heap[h];
        for (uint32_t pi = dt->pred_off[h]; pi < dt->pred_off[h + 1]; pi++) {
            uint32_t p = dt->pred_edges[pi];
            if (p == (uint32_t)d) {
                continue;
            }
            if (p == dt->root || p >= nb || dt->rpo_idx[p] < 0 ||
                !mj_dom_dominates(dt, (uint32_t)d, p)) {
                goto cleanup;
            }
            if (!hot_vis[p]) {
                hot_vis[p] = 1;
                hot_q[hqt++] = p;
            }
        }
    }
    if (d_guard_enters) {
        kill_slots |= dt->blk_writes_slot[d];
        kill_heap |= dt->blk_may_mutate_heap[d];
    }
    dt->cold_rejoin_safe[bi] = 1;
    dt->cold_rejoin_from_out[bi] = d_guard_enters ? 0 : 1;
    dt->cold_kill_slots[bi] = kill_slots;
    dt->cold_kill_heap[bi] = kill_heap;
cleanup:
    for (uint32_t ci = 0; ci < cqt; ci++) {
        cold_vis[cold_q[ci]] = 0;
    }
    for (uint32_t hi = 0; hi < hqt; hi++) {
        hot_vis[hot_q[hi]] = 0;
    }
}

static int
mj_dom_compute_cold_rejoins(MJMethod *m, MJDomTree *dt, const uint8_t *is_cold,
                            const uint32_t *ap_off, const uint32_t *ap_edges,
                            const uint8_t *is_ext, uint8_t *scratch)
{
    uint32_t nb = dt->nb;
    size_t kill_bytes = (size_t)nb * sizeof(uint64_t);
    size_t total_bytes = kill_bytes + (size_t)nb * 3u;
    uint8_t *slab = _PyJitZone_Alloc(&m->zone, total_bytes);
    if (slab == NULL) {
        return -1;
    }
    memset(slab, 0, total_bytes);
    dt->cold_kill_slots = (uint64_t *)slab;
    dt->cold_rejoin_safe = slab + kill_bytes;
    dt->cold_rejoin_from_out = dt->cold_rejoin_safe + nb;
    dt->cold_kill_heap = dt->cold_rejoin_from_out + nb;

    uint32_t *cold_q = (uint32_t *)scratch;
    uint32_t *hot_q = cold_q + nb;
    uint8_t *cold_vis = (uint8_t *)(hot_q + nb);
    uint8_t *hot_vis = cold_vis + nb;
    memset(cold_vis, 0, (size_t)nb * 2u);
    for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
        uint32_t bi = dt->rpo_order[ri];
        if (dt->is_cold_rejoin[bi] && !dt->is_must_ext[bi]) {
            mj_dom_analyze_cold_rejoin_one(m, dt, bi, is_cold, ap_off, ap_edges,
                                           is_ext, cold_vis, hot_vis, cold_q, hot_q);
        }
    }
    return 0;
}

#define MJ_DOM_F_IDOM         1
#define MJ_DOM_F_SUMMARY      2
#define MJ_DOM_F_COLD_REJOINS 4
#define MJ_DOM_F_LOOPS        8
#define MJ_DOM_F_FULL         (MJ_DOM_F_SUMMARY | MJ_DOM_F_COLD_REJOINS | MJ_DOM_F_LOOPS)

static int
mj_dom_build(MJMethod *m, MJDomTree *dt, int flags);

int
_PyMethodJit_DomBuild(MJMethod *m, MJDomTree *dt, int need_idom)
{
    int flags = MJ_DOM_F_LOOPS | (need_idom ? MJ_DOM_F_IDOM : 0);
    return mj_dom_build(m, dt, flags);
}

static int
mj_dom_build(MJMethod *m, MJDomTree *dt, int flags)
{
    uint32_t nb = m->nblocks;
    /* Zero only the header/pointer fields; loop_writes_slot[0..nloops-1] and
     * loop_may_mutate_heap[0..nloops-1] are initialized when loops are found. */
    memset(dt, 0, offsetof(MJDomTree, loop_writes_slot));
    dt->nloops = 0;
    dt->nb = nb;
    dt->root = nb;
    if (nb < 3) {
        return 0;
    }
    uint32_t nhot_raw = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!m->blocks[bi].is_cold && ++nhot_raw >= 3) {
            break;
        }
    }
    if (nhot_raw < 3) {
        return 0;
    }

    /* Single coalesced zone slab for all core dominator/CFG arrays, a dense
     * is_cold[nb] byte table (avoids 2.4 KB MJBlock-stride random reads), and
     * the reusable scratch buffer (no stack array -> no stack canary). */
    size_t n1 = (size_t)(nb + 1);
    size_t scratch_bytes = n1 * (3u * sizeof(uint32_t) + 1u);
    size_t core_u32 = 3u * n1 + (size_t)(nb + 2);
    size_t core_bytes = (core_u32 * sizeof(uint32_t) + (size_t)nb * 5u + 7u) & ~(size_t)7u;
    uint8_t *core_slab = _PyJitZone_Alloc(&m->zone, core_bytes + scratch_bytes);
    if (core_slab == NULL) {
        return -1;
    }
    uint8_t *scratch = core_slab + core_bytes;
    uint32_t *u32p = (uint32_t *)core_slab;
    dt->rpo_idx = (int32_t *)u32p;         u32p += n1;
    dt->rpo_order = u32p;                  u32p += n1;
    dt->idom = (int32_t *)u32p;            u32p += n1;
    dt->pred_off = u32p;                   u32p += (size_t)(nb + 2);
    uint8_t *u8p = (uint8_t *)u32p;
    dt->reach = u8p;                       u8p += nb;
    dt->is_must_ext = u8p;                 u8p += nb;
    dt->is_cold_rejoin = u8p;              u8p += nb;
    dt->is_jw_hdr = u8p;                   u8p += nb;
    uint8_t *is_cold = u8p;

    _PyMethodJit_ComputeReachability(m, dt->reach, (uint32_t *)scratch);
    uint32_t nhot = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        uint8_t c = m->blocks[bi].is_cold;
        is_cold[bi] = c;
        if (dt->reach[bi] && !c) {
            nhot++;
        }
    }
    if (nhot < 3) {
        return 0;
    }

    int any_cold_rejoin = mj_dom_mark_must_ext(
        m, dt->reach, is_cold, dt->is_must_ext, dt->is_cold_rejoin,
        dt->is_jw_hdr);
    mj_dom_compute_rpo(m, dt, is_cold, scratch);
    if (dt->nrpo < 4 || mj_dom_build_preds(m, dt, is_cold, scratch) < 0) {
        return 0;
    }

    int want_loops = (flags & MJ_DOM_F_LOOPS) != 0;
    int want_cr = (flags & MJ_DOM_F_COLD_REJOINS) != 0;
    int want_sum = (flags & MJ_DOM_F_SUMMARY) != 0;
    int has_be = want_loops ? mj_dom_has_hot_backedge(m, dt) : 0;
    int has_cold_rejoin = 0;
    if (want_cr && any_cold_rejoin) {
        for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
            uint32_t bi = dt->rpo_order[ri];
            if (dt->is_cold_rejoin[bi] && !dt->is_must_ext[bi]) {
                has_cold_rejoin = 1;
                break;
            }
        }
    }
    if ((flags & MJ_DOM_F_IDOM) || has_be || has_cold_rejoin) {
        mj_dom_compute_idom(dt);
    }
    else {
        dt->idom[dt->root] = -1;
    }
    int need_sum = want_sum && (has_be || has_cold_rejoin);
    if (need_sum || has_be) {
        size_t eff_bytes =
            (need_sum ? (size_t)nb * (sizeof(uint64_t) + 1u) : 0u) +
            (has_be ? (size_t)nb * (sizeof(int32_t) + sizeof(int16_t)) : 0u);
        uint8_t *eff_slab = _PyJitZone_Alloc(&m->zone, eff_bytes);
        if (eff_slab == NULL) {
            return -1;
        }
        uint8_t *ep = eff_slab;
        if (need_sum) {
            dt->blk_writes_slot = (uint64_t *)ep;
            ep += (size_t)nb * sizeof(uint64_t);
        }
        if (has_be) {
            dt->loop_hdr = (int32_t *)ep;
            ep += (size_t)nb * sizeof(int32_t);
            dt->loop_id_of_hdr = (int16_t *)ep;
            ep += (size_t)nb * sizeof(int16_t);
        }
        if (need_sum) {
            dt->blk_may_mutate_heap = ep;
            mj_dom_summarize_blocks(m, dt);
        }
    }
    uint32_t *ap_off = NULL, *ap_edges = NULL;
    uint8_t *is_ext = NULL;
    if (any_cold_rejoin && (has_be || has_cold_rejoin)) {
        if (mj_dom_build_all_preds(m, dt, scratch, &ap_off, &ap_edges, &is_ext) < 0) {
            return -1;
        }
    }
    if (has_be) {
        mj_dom_detect_loops(m, dt, is_cold, ap_off, ap_edges, scratch);
    }
    if (has_cold_rejoin) {
        if (mj_dom_compute_cold_rejoins(m, dt, is_cold, ap_off, ap_edges,
                                        is_ext, scratch) < 0) {
            return -1;
        }
    }
    return 1;
}

static MJSlotObjFact *
mj_dom_find_obj(MJDomFacts *f, int slot, int create)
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

static const MJSlotObjFact *
mj_dom_find_obj_const(const MJDomFacts *f, int slot)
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
    uint8_t out = 0;
    for (uint8_t i = 0; i < f->nobj; i++) {
        if (f->obj[i].slot >= 0 && f->obj[i].slot < MJ_DOM_MAX_SLOTS &&
            (keep & (1ULL << f->obj[i].slot))) {
            f->obj[out++] = f->obj[i];
        }
    }
    f->nobj = out;
}

static void
mj_dom_clear_heap(MJDomFacts *f)
{
    f->globals_valid_ok = 0;
    f->builtins_valid_ok = 0;
    uint8_t out = 0;
    for (uint8_t i = 0; i < f->nobj; i++) {
        f->obj[i].type_ver = 0;
        f->obj[i].shape = 0;
        if (f->obj[i].exact_tp != NULL) {
            f->obj[out++] = f->obj[i];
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
    dst->globals_checked &= src->globals_checked;
    dst->builtins_checked &= src->builtins_checked;
    dst->globals_valid_ok &= src->globals_valid_ok;
    dst->builtins_valid_ok &= src->builtins_valid_ok;
    uint8_t out = 0;
    for (uint8_t i = 0; i < dst->nobj; i++) {
        const MJSlotObjFact *so = mj_dom_find_obj_const(src, dst->obj[i].slot);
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
}

static int
mj_dom_facts_equal(const MJDomFacts *a, const MJDomFacts *b)
{
    if (a->slot_is_int != b->slot_is_int ||
        a->slot_is_float != b->slot_is_float ||
        a->slot_is_obj != b->slot_is_obj ||
        a->slot_is_tagged_index != b->slot_is_tagged_index ||
        a->slot_is_uncounted != b->slot_is_uncounted ||
        a->globals_checked != b->globals_checked ||
        a->builtins_checked != b->builtins_checked ||
        a->globals_valid_ok != b->globals_valid_ok ||
        a->builtins_valid_ok != b->builtins_valid_ok ||
        a->nobj != b->nobj) {
        return 0;
    }
    for (uint8_t i = 0; i < a->nobj; i++) {
        const MJSlotObjFact *bo = mj_dom_find_obj_const(b, a->obj[i].slot);
        if (bo == NULL ||
            bo->exact_tp != a->obj[i].exact_tp ||
            bo->type_ver != a->obj[i].type_ver ||
            bo->shape != a->obj[i].shape) {
            return 0;
        }
    }
    return 1;
}

static _PyTraceFactSet
mj_dom_word_const_facts(int64_t bits, const void **out_tp)
{
    PyValue w = {(uintptr_t)bits};
    *out_tp = NULL;
    if (PyValue_IsNull(w)) {
        return _PyTRACE_FACT_BIT(_PyTRACE_FACT_IMMORTAL);
    }
    if (PyValue_IsInlineInt(w)) {
        *out_tp = &PyLong_Type;
        return _PyTrace_Facts[_PyTRACE_FACT_INLINE_INT].implies;
    }
    if (PyValue_IsInlineFloat(w)) {
        *out_tp = &PyFloat_Type;
        return _PyTrace_Facts[_PyTRACE_FACT_INLINE_FLOAT].implies;
    }
    if (PyValue_IsTaggedIndex(w)) {
        return _PyTrace_Facts[_PyTRACE_FACT_TAGGED_INDEX].implies;
    }
    if (PyValue_IsPointerSpace(w)) {
        PyObject *o = PyValue_AsKnownObjectBorrow(w);
        PyTypeObject *tp = Py_TYPE(o);
        _PyTraceFactSet fs = _PyTrace_Facts[_PyTRACE_FACT_OBJECT].implies;
        if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
            *out_tp = tp;
            fs |= _PyTRACE_FACT_BIT(_PyTRACE_FACT_EXACT);
        }
        if (_Py_IsImmortal(o)) {
            fs |= _PyTRACE_FACT_BIT(_PyTRACE_FACT_IMMORTAL);
        }
        return fs;
    }
    return 0;
}

static _PyTraceFactSet
mj_dom_fact_implies(uint8_t fact, const void *type, const void **out_tp)
{
    _PyTraceFactSet fs = _PyTrace_Facts[fact].implies;
    if (fact != _PyTRACE_FACT_EXACT) {
        type = _PyTrace_Facts[fact].type;
    }
    if (type != NULL) {
        for (int i = 0; i < _PyJIT_EXACT_TYPES; i++) {
            if (_PyTrace_ExactTypes[i].type == type) {
                fs |= _PyTrace_ExactTypes[i].implies;
                break;
            }
        }
        fs |= _PyTRACE_FACT_BIT(_PyTRACE_FACT_EXACT) |
              _PyTRACE_FACT_BIT(_PyTRACE_FACT_PRESENT);
        if (!(((const PyTypeObject *)type)->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
            *out_tp = type;
        }
    }
    return fs;
}

static void
mj_dom_sync_slot_from_ref(MJDomFacts *cur, int slot, _PyTraceFactSet fs,
                          uint8_t uncounted, const void *exact_tp)
{
    if (slot < 0 || slot >= MJ_DOM_MAX_SLOTS) {
        return;
    }
    uint64_t bit = 1ULL << slot;
    if (fs & _PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_INT)) {
        cur->slot_is_int |= bit;
        cur->slot_is_uncounted |= bit;
    }
    if (fs & _PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_FLOAT)) {
        cur->slot_is_float |= bit;
        cur->slot_is_uncounted |= bit;
    }
    if (fs & _PyTRACE_FACT_BIT(_PyTRACE_FACT_OBJECT)) {
        cur->slot_is_obj |= bit;
    }
    if (fs & _PyTRACE_FACT_BIT(_PyTRACE_FACT_TAGGED_INDEX)) {
        cur->slot_is_tagged_index |= bit;
        cur->slot_is_uncounted |= bit;
    }
    if (uncounted || (fs & _PyTRACE_FACTS_UNCOUNTED)) {
        cur->slot_is_uncounted |= bit;
    }
    if (exact_tp != NULL) {
        MJSlotObjFact *so = mj_dom_find_obj(cur, slot, 1);
        if (so != NULL) {
            so->exact_tp = exact_tp;
        }
    }
}

typedef struct {
    const MJMethod *m;
    MJBlock *b;
    const MJDomFacts *in_f;
    MJDomFacts cur;
    _PyTraceFactSet *rf;
    const void **rtp;
    uint8_t *runc;
    uint8_t *rfrom_in;
    int16_t *rslot;
    uint16_t *rgen;
    uint16_t slot_gen[MJ_DOM_MAX_SLOTS];
    uint64_t in_slot_active;
    uint8_t in_gchk;
    uint8_t in_bchk;
    uint8_t in_gval;
    uint8_t in_bval;
    uint64_t always_unc;
} MJDomBlockState;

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

static _PyJitRef
mj_dom_unwrap_as_obj(const _PyJitIR *ir, _PyJitRef r)
{
    if (r < ir->nins && ir->ins[r].op == _PyJIT_OP_val_AsObject &&
        ir->ins[r].nargs == 1) {
        return _PyJitIR_Operands(ir, &ir->ins[r])[0];
    }
    return r;
}

static int
mj_dom_cond_proven_true(const MJDomBlockState *st, _PyJitRef cond, int *out_from_in)
{
    const _PyJitIR *ir = st->b->ir;
    if (cond >= ir->nins) {
        return 0;
    }
    const _PyJitIns *ci = &ir->ins[cond];
    const _PyJitOpInfo *info = &_PyJit_Ops[ci->op];
    const _PyJitRef *ca = _PyJitIR_Operands(ir, ci);
    if (info->tests_decide && info->ntests > 0) {
        int all_ok = 1;
        int any_in = 0;
        for (int ti = 0; ti < info->ntests; ti++) {
            if (info->tests[ti].arg >= ci->nargs) {
                all_ok = 0;
                break;
            }
            _PyJitRef a = ca[info->tests[ti].arg];
            uint8_t f = info->tests[ti].fact;
            if (f == _PyTRACE_FACT_EXACT) {
                const void *wt = info->tests[ti].type;
                if (wt == NULL || st->rtp[a] != wt) {
                    all_ok = 0;
                    break;
                }
            }
            else if (!(st->rf[a] & _PyTRACE_FACT_BIT(f))) {
                all_ok = 0;
                break;
            }
            if (st->rfrom_in[a]) {
                any_in = 1;
            }
        }
        if (all_ok) {
            *out_from_in = any_in;
            return 1;
        }
    }
    if (info->nsufficient > 0) {
        uint8_t cur_set = info->sufficient[0].set;
        int set_ok = 1;
        int set_in = 0;
        for (int si = 0; si < info->nsufficient; si++) {
            if (info->sufficient[si].set != cur_set) {
                if (set_ok) {
                    *out_from_in = set_in;
                    return 1;
                }
                cur_set = info->sufficient[si].set;
                set_ok = 1;
                set_in = 0;
            }
            if (info->sufficient[si].arg >= ci->nargs) {
                set_ok = 0;
            }
            else {
                _PyJitRef a = ca[info->sufficient[si].arg];
                uint32_t need = info->sufficient[si].facts;
                if ((st->rf[a] & need) != need) {
                    set_ok = 0;
                }
                else if (st->rfrom_in[a]) {
                    set_in = 1;
                }
            }
        }
        if (set_ok) {
            *out_from_in = set_in;
            return 1;
        }
    }
    return 0;
}

static int
mj_dom_extract_cmp_const(const _PyJitIR *ir, const _PyJitIns *ci,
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
    const _PyJitRef *ca = _PyJitIR_Operands(ir, ci);
    if (ci->op == _PyJIT_OP_val_IsObject && ci->nargs == 1) {
        _PyJitRef a = ca[0];
        if (st->rf[a] & (_PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_INT) |
                         _PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_FLOAT) |
                         _PyTRACE_FACT_BIT(_PyTRACE_FACT_TAGGED_INDEX))) {
            *out_from_in = st->rfrom_in[a];
            return 1;
        }
        return 0;
    }
    if (ci->op == _PyJIT_OP_arith_Eq && ci->nargs == 2) {
        _PyJitRef lhs = _PyJIT_NO_REF;
        int64_t imm = 0;
        if (mj_dom_extract_cmp_const(ir, ci, &lhs, &imm) && lhs < ir->nins) {
            const _PyJitIns *li = &ir->ins[lhs];
            if (li->op == _PyJIT_OP_obj_LoadField &&
                li->field == _PyJIT_FIELD_Object_type && li->nargs == 1) {
                _PyJitRef obj_r = _PyJitIR_Operands(ir, li)[0];
                _PyJitRef v = mj_dom_unwrap_as_obj(ir, obj_r);
                if (v < ir->nins && st->rtp[v] != NULL &&
                    (int64_t)(uintptr_t)st->rtp[v] != imm) {
                    *out_from_in = st->rfrom_in[v];
                    return 1;
                }
            }
        }
        return 0;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ci->op];
    for (int ti = 0; ti < info->ntests; ti++) {
        if (info->tests[ti].arg >= ci->nargs) {
            continue;
        }
        _PyJitRef a = ca[info->tests[ti].arg];
        uint8_t f = info->tests[ti].fact;
        if (f == _PyTRACE_FACT_EXACT) {
            const void *wt = info->tests[ti].type;
            if (wt != NULL && st->rtp[a] != NULL && st->rtp[a] != wt) {
                *out_from_in = st->rfrom_in[a];
                return 1;
            }
        }
        else if (f == _PyTRACE_FACT_INLINE_INT &&
                 (st->rf[a] & (_PyTRACE_FACT_BIT(_PyTRACE_FACT_OBJECT) |
                               _PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_FLOAT)))) {
            *out_from_in = st->rfrom_in[a];
            return 1;
        }
        else if (f == _PyTRACE_FACT_INLINE_FLOAT &&
                 (st->rf[a] & (_PyTRACE_FACT_BIT(_PyTRACE_FACT_OBJECT) |
                               _PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_INT)))) {
            *out_from_in = st->rfrom_in[a];
            return 1;
        }
        else if (f == _PyTRACE_FACT_OBJECT &&
                 (st->rf[a] & (_PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_INT) |
                               _PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_FLOAT) |
                               _PyTRACE_FACT_BIT(_PyTRACE_FACT_TAGGED_INDEX)))) {
            *out_from_in = st->rfrom_in[a];
            return 1;
        }
    }
    return 0;
}

static int
mj_dom_check_valid_guard(const MJDomBlockState *st, _PyJitRef lhs, int64_t imm,
                         int *out_is_builtin)
{
    const _PyJitIR *ir = st->b->ir;
    if (imm != 0 || ir->ins[lhs].op != _PyJIT_OP_mem_Load8 ||
        ir->ins[lhs].imm != 0 || ir->ins[lhs].nargs != 1) {
        return 0;
    }
    _PyJitRef ptr = _PyJitIR_Operands(ir, &ir->ins[lhs])[0];
    if (ptr >= ir->nins || ir->ins[ptr].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    uintptr_t addr = (uintptr_t)ir->ins[ptr].imm;
    if (st->m->globals_cell != NULL &&
        addr == (uintptr_t)&st->m->globals_cell->valid) {
        *out_is_builtin = 0;
        return 1;
    }
    if (st->m->builtins_cell != NULL &&
        addr == (uintptr_t)&st->m->builtins_cell->valid) {
        *out_is_builtin = 1;
        return 1;
    }
    return 0;
}

static int
mj_dom_check_or_record_eq(MJDomBlockState *st, _PyJitRef lhs, int64_t imm,
                          int record, int *out_from_in)
{
    const _PyJitIR *ir = st->b->ir;
    const _PyJitIns *li = &ir->ins[lhs];
    int is_tv_mem = (li->op == _PyJIT_OP_mem_Load32 && li->nargs == 1 &&
                     li->imm == (int64_t)offsetof(PyTypeObject, tp_version_tag));
    if (!is_tv_mem && (li->op != _PyJIT_OP_obj_LoadField || li->nargs != 1)) {
        return 0;
    }
    _PyJitRef base = _PyJitIR_Operands(ir, li)[0];
    if (base >= ir->nins) {
        return 0;
    }
    if (is_tv_mem || (li->field == _PyJIT_FIELD_Type_version)) {
        if (imm > 0 && imm <= UINT32_MAX) {
            const _PyJitIns *ti = &ir->ins[base];
            if (ti->op == _PyJIT_OP_obj_LoadField &&
                ti->field == _PyJIT_FIELD_Object_type && ti->nargs == 1) {
                _PyJitRef obj_r = _PyJitIR_Operands(ir, ti)[0];
                _PyJitRef v = mj_dom_unwrap_as_obj(ir, obj_r);
                int sl = mj_dom_ref_is_live_slot(st, v);
                if (sl >= 0) {
                    if (!record) {
                        const MJSlotObjFact *so = mj_dom_find_obj_const(&st->cur, sl);
                        if (so != NULL && so->type_ver == (uint32_t)imm) {
                            *out_from_in = (st->in_slot_active & (1ULL << sl)) != 0;
                            return 1;
                        }
                        return 0;
                    }
                    MJSlotObjFact *so = mj_dom_find_obj(&st->cur, sl, 1);
                    if (so != NULL) {
                        so->type_ver = (uint32_t)imm;
                    }
                    st->in_slot_active &= ~(1ULL << sl);
                }
            }
        }
        return 0;
    }
    if (li->field == _PyJIT_FIELD_Function_globals &&
        st->m->compile_globals != NULL &&
        (uintptr_t)imm == (uintptr_t)st->m->compile_globals) {
        const _PyJitIns *bi = &ir->ins[base];
        if (bi->op == _PyJIT_OP_obj_LoadField &&
            bi->field == _PyJIT_FIELD_Frame_funcobj && bi->nargs == 1 &&
            _PyJitIR_Operands(ir, bi)[0] < ir->nins &&
            ir->ins[_PyJitIR_Operands(ir, bi)[0]].op == _PyJIT_OP_trace_Frame) {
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
        }
    }
    if (li->field == _PyJIT_FIELD_Function_builtins &&
        st->m->compile_builtins != NULL &&
        (uintptr_t)imm == (uintptr_t)st->m->compile_builtins) {
        const _PyJitIns *bi = &ir->ins[base];
        if (bi->op == _PyJIT_OP_obj_LoadField &&
            bi->field == _PyJIT_FIELD_Frame_funcobj && bi->nargs == 1) {
            _PyJitRef fr = _PyJitIR_Operands(ir, bi)[0];
            if (fr < ir->nins && ir->ins[fr].op == _PyJIT_OP_trace_Frame) {
                if (!record) {
                    if (st->cur.builtins_checked) {
                        *out_from_in = st->in_bchk;
                        return 1;
                    }
                    return 0;
                }
                st->cur.builtins_checked = 1;
                st->in_bchk = 0;
            }
        }
        return 0;
    }
    if (li->field == _PyJIT_FIELD_Object_type && imm != 0) {
        const PyTypeObject *tp = (const PyTypeObject *)(uintptr_t)imm;
        if (tp->tp_flags & Py_TPFLAGS_HEAPTYPE) {
            return 0;
        }
        _PyJitRef v = mj_dom_unwrap_as_obj(ir, base);
        if (!record) {
            if (st->rtp[v] == tp) {
                *out_from_in = st->rfrom_in[v];
                return 1;
            }
            return 0;
        }
        st->rtp[v] = tp;
        const void *ign = NULL;
        st->rf[v] |= mj_dom_fact_implies(_PyTRACE_FACT_EXACT, tp, &ign);
        int sl = mj_dom_ref_is_live_slot(st, v);
        if (sl >= 0) {
            mj_dom_sync_slot_from_ref(&st->cur, sl, st->rf[v], st->runc[v], tp);
            st->in_slot_active &= ~(1ULL << sl);
        }
        return 0;
    }
    if (li->field == _PyJIT_FIELD_InlineValues_shape && imm != 0) {
        const _PyJitIns *ai = &ir->ins[base];
        if (ai->op == _PyJIT_OP_obj_AddressAt && ai->nargs >= 1) {
            _PyJitRef obj_r = _PyJitIR_Operands(ir, ai)[0];
            _PyJitRef v = mj_dom_unwrap_as_obj(ir, obj_r);
            int sl = mj_dom_ref_is_live_slot(st, v);
            if (sl >= 0) {
                if (!record) {
                    const MJSlotObjFact *so = mj_dom_find_obj_const(&st->cur, sl);
                    if (so != NULL && so->shape == (uint64_t)imm) {
                        *out_from_in = (st->in_slot_active & (1ULL << sl)) != 0;
                        return 1;
                    }
                    return 0;
                }
                MJSlotObjFact *so = mj_dom_find_obj(&st->cur, sl, 1);
                if (so != NULL) {
                    so->shape = (uint64_t)imm;
                }
                st->in_slot_active &= ~(1ULL << sl);
            }
        }
    }
    return 0;
}

static int
mj_dom_arith_guard_check(MJDomBlockState *st, _PyJitRef cond, int record,
                         int *out_from_in)
{
    const _PyJitIR *ir = st->b->ir;
    if (cond >= ir->nins) {
        return 0;
    }
    const _PyJitIns *ci = &ir->ins[cond];
    _PyJitRef lhs = _PyJIT_NO_REF;
    int64_t imm = 0;
    if (ci->op == _PyJIT_OP_arith_Ne) {
        int is_b = 0;
        if (mj_dom_extract_cmp_const(ir, ci, &lhs, &imm) &&
            mj_dom_check_valid_guard(st, lhs, imm, &is_b)) {
            if (!record) {
                if (!is_b && st->cur.globals_valid_ok) {
                    *out_from_in = st->in_gval;
                    return 1;
                }
                if (is_b && st->cur.builtins_valid_ok) {
                    *out_from_in = st->in_bval;
                    return 1;
                }
                return 0;
            }
            if (!is_b) {
                st->cur.globals_valid_ok = 1;
                st->in_gval = 0;
            }
            else {
                st->cur.builtins_valid_ok = 1;
                st->in_bval = 0;
            }
        }
        return 0;
    }
    if (ci->op == _PyJIT_OP_arith_Eq &&
        mj_dom_extract_cmp_const(ir, ci, &lhs, &imm)) {
        return mj_dom_check_or_record_eq(st, lhs, imm, record, out_from_in);
    }
    return 0;
}

static void
mj_dom_record_guard_facts(MJDomBlockState *st, _PyJitRef cond)
{
    const _PyJitIR *ir = st->b->ir;
    if (cond >= ir->nins) {
        return;
    }
    const _PyJitIns *ci = &ir->ins[cond];
    const _PyJitOpInfo *info = &_PyJit_Ops[ci->op];
    const _PyJitRef *ca = _PyJitIR_Operands(ir, ci);
    for (int ti = 0; ti < info->ntests; ti++) {
        if (info->tests[ti].arg >= ci->nargs) {
            continue;
        }
        _PyJitRef a = ca[info->tests[ti].arg];
        if (a >= ir->nins) {
            continue;
        }
        const void *tp = NULL;
        _PyTraceFactSet add = mj_dom_fact_implies(
            info->tests[ti].fact, info->tests[ti].type, &tp);
        st->rf[a] |= add;
        if (tp != NULL && st->rtp[a] == NULL) {
            st->rtp[a] = tp;
        }
        if (add & _PyTRACE_FACTS_UNCOUNTED) {
            st->runc[a] = 1;
        }
        st->rfrom_in[a] = 0;
        int sl = mj_dom_ref_is_live_slot(st, a);
        if (sl >= 0) {
            mj_dom_sync_slot_from_ref(&st->cur, sl, st->rf[a], st->runc[a], st->rtp[a]);
            st->in_slot_active &= ~(1ULL << sl);
        }
    }
    int dummy = 0;
    (void)mj_dom_arith_guard_check(st, cond, 1, &dummy);
}

static void
mj_dom_step_own_close(MJDomBlockState *st, uint32_t k, uint64_t local_mask,
                      int rewrite, int *changed, int *used_in)
{
    _PyJitIR *ir = st->b->ir;
    const _PyJitIns *ins = &ir->ins[k];
    _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
    if (v < k && (st->runc[v] || (st->rf[v] & _PyTRACE_FACTS_UNCOUNTED))) {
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
        int64_t want_imm = (vtp == (const void *)&PyUnicode_Type)
            ? (_PyJIT_CLOSE_NODRAIN | (MJ_CLOSE_TYPE_UNICODE << MJ_CLOSE_TYPE_SHIFT))
            : _PyJIT_CLOSE_NODRAIN;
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
        int64_t want_imm = (ins->imm & _PyJIT_CLOSE_NODRAIN) |
                           (MJ_CLOSE_TYPE_TUPLE << MJ_CLOSE_TYPE_SHIFT);
        if (rewrite && ins->imm != want_imm) {
            ir->ins[k].imm = want_imm;
            *changed = 1;
            if (st->rfrom_in[v]) {
                *used_in = 1;
            }
        }
    }
    if ((ins->imm & _PyJIT_CLOSE_NODRAIN) == 0) {
        mj_dom_clear_slots_mask(&st->cur, local_mask);
        mj_dom_clear_heap(&st->cur);
        st->in_slot_active &= ~local_mask;
        st->always_unc &= ~local_mask;
        st->in_gval = 0;
        st->in_bval = 0;
    }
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
    st->rslot[k] = -1;
    st->rgen[k] = 0;

    const _PyJitIns *ins = &ir->ins[k];
    if (ins->op == _PyJIT_OP_trace_Const && ins->rep == _PyJIT_REP_WORD) {
        const void *tp = NULL;
        st->rf[k] = mj_dom_word_const_facts(ins->imm, &tp);
        st->rtp[k] = tp;
        if (st->rf[k] & _PyTRACE_FACTS_UNCOUNTED) {
            st->runc[k] = 1;
        }
        return;
    }
    int sl = -1;
    if (mj_is_cur_frame_slot_load(ir, ins, &sl) && sl < MJ_DOM_MAX_SLOTS) {
        st->rslot[k] = (int16_t)sl;
        st->rgen[k] = st->slot_gen[sl];
        uint64_t bit = 1ULL << sl;
        if (st->cur.slot_is_int & bit) {
            st->rf[k] |= _PyTrace_Facts[_PyTRACE_FACT_INLINE_INT].implies;
            st->rtp[k] = &PyLong_Type;
            st->runc[k] = 1;
        }
        if (st->cur.slot_is_float & bit) {
            st->rf[k] |= _PyTrace_Facts[_PyTRACE_FACT_INLINE_FLOAT].implies;
            st->rtp[k] = &PyFloat_Type;
            st->runc[k] = 1;
        }
        if (st->cur.slot_is_obj & bit) {
            st->rf[k] |= _PyTrace_Facts[_PyTRACE_FACT_OBJECT].implies;
        }
        if (st->cur.slot_is_tagged_index & bit) {
            st->rf[k] |= _PyTrace_Facts[_PyTRACE_FACT_TAGGED_INDEX].implies;
            st->runc[k] = 1;
        }
        if (st->cur.slot_is_uncounted & bit) {
            st->runc[k] = 1;
        }
        const MJSlotObjFact *so = mj_dom_find_obj_const(&st->cur, sl);
        if (so != NULL && so->exact_tp != NULL) {
            st->rtp[k] = so->exact_tp;
            const void *ign = NULL;
            st->rf[k] |= mj_dom_fact_implies(_PyTRACE_FACT_EXACT, so->exact_tp, &ign);
        }
        st->rfrom_in[k] = (st->in_slot_active & bit) != 0;
        return;
    }
    if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
        if (sl < MJ_DOM_MAX_SLOTS) {
            _PyJitRef val = _PyJitIR_Operands(ir, ins)[1];
            mj_dom_clear_slot(&st->cur, sl);
            st->slot_gen[sl]++;
            st->in_slot_active &= ~(1ULL << sl);
            if (val < k) {
                mj_dom_sync_slot_from_ref(&st->cur, sl, st->rf[val],
                                          st->runc[val], st->rtp[val]);
                if (st->rfrom_in[val]) {
                    st->in_slot_active |= (1ULL << sl);
                }
                if (!st->runc[val] && !(st->rf[val] & _PyTRACE_FACTS_UNCOUNTED)) {
                    st->always_unc &= ~(1ULL << sl);
                }
            }
            else {
                st->always_unc &= ~(1ULL << sl);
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
            if (st->runc[v] || (st->rf[v] & _PyTRACE_FACTS_UNCOUNTED)) {
                if (rewrite) {
                    mj_replace_ref(b, (_PyJitRef)k, v);
                    mj_erase_ins(ir, k);
                    *changed = 1;
                    if (st->rfrom_in[v]) {
                        *used_in = 1;
                    }
                }
            }
        }
        return;
    }
    if (ins->op == _PyJIT_OP_val_FromObject && ins->nargs == 1) {
        _PyJitRef p = _PyJitIR_Operands(ir, ins)[0];
        st->rf[k] |= _PyTrace_Facts[_PyTRACE_FACT_OBJECT].implies;
        if (p < k && st->rtp[p] != NULL) {
            st->rtp[k] = st->rtp[p];
            const void *ign = NULL;
            st->rf[k] |= mj_dom_fact_implies(_PyTRACE_FACT_EXACT, st->rtp[p], &ign);
        }
        return;
    }
    if ((ins->nargs == 2 &&
         ((_PyJitOp_IsFieldOp(ins->op) &&
           _PyJitOp_WritesField(ins->op, _PyJIT_FIELD_Object_type) &&
           ins->field == _PyJIT_FIELD_Object_type) ||
          (ins->op == _PyJIT_OP_mem_Store64 &&
           ins->imm == (int64_t)offsetof(PyObject, ob_type))))) {
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        if (a[0] < k && a[1] < k && ir->ins[a[1]].op == _PyJIT_OP_trace_Const &&
            ir->ins[a[1]].imm != 0) {
            st->rtp[a[0]] = (const void *)(uintptr_t)ir->ins[a[1]].imm;
        }
        return;
    }
    if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
        mj_dom_step_own_close(st, k, local_mask, rewrite, changed, used_in);
        return;
    }
    if (ins->op == _PyJIT_OP_trace_Guard && ins->nargs == 1) {
        _PyJitRef cond = _PyJitIR_Operands(ir, ins)[0];
        int from_in = 0;
        if (mj_dom_cond_proven_true(st, cond, &from_in) ||
            mj_dom_arith_guard_check(st, cond, 0, &from_in)) {
            if (rewrite) {
                mj_erase_ins(ir, k);
                *changed = 1;
                if (from_in) {
                    *used_in = 1;
                }
            }
        }
        else {
            mj_dom_record_guard_facts(st, cond);
        }
        return;
    }
    if (ins->op == _PyJIT_OP_val_UntagIndex && ins->nargs == 1) {
        _PyJitRef a = _PyJitIR_Operands(ir, ins)[0];
        if (a < k) {
            st->rf[a] |= _PyTrace_Facts[_PyTRACE_FACT_TAGGED_INDEX].implies;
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
    if (info->ncases == 1) {
        for (int ei = 0; ei < info->nensures; ei++) {
            if (info->ensures[ei].ncase == 0 &&
                info->ensures[ei].subject == _PyTRACE_FACT_RESULT) {
                const void *tp = NULL;
                st->rf[k] |= mj_dom_fact_implies(
                    info->ensures[ei].fact, info->ensures[ei].type, &tp);
                if (tp != NULL && st->rtp[k] == NULL) {
                    st->rtp[k] = tp;
                }
                if (st->rf[k] & _PyTRACE_FACTS_UNCOUNTED) {
                    st->runc[k] = 1;
                }
            }
        }
    }
    if (ins->op == _PyJIT_OP_obj_AddressAt &&
        ins->field == _PyJIT_FIELD_Frame_slots) {
        if (ins->imm >= 0 && ins->imm < MJ_DOM_MAX_SLOTS) {
            mj_dom_clear_slot(&st->cur, (int)ins->imm);
            st->slot_gen[ins->imm]++;
            st->in_slot_active &= ~(1ULL << ins->imm);
            st->always_unc &= ~(1ULL << ins->imm);
        }
        else {
            mj_dom_clear_slots_mask(&st->cur, ~0ULL);
            st->in_slot_active = 0;
            st->always_unc = 0;
        }
    }
    else if (mj_op_can_write_frame_slots(ins)) {
        uint64_t cmask = (info->binds_args || info->dead_frame ||
                          _PyJitOp_WritesField(ins->op, _PyJIT_FIELD_Frame_slots))
            ? ~0ULL : local_mask;
        mj_dom_clear_slots_mask(&st->cur, cmask);
        st->in_slot_active &= ~cmask;
        st->always_unc &= ~cmask;
    }
    if (mj_ins_may_mutate_heap(ins)) {
        mj_dom_clear_heap(&st->cur);
        st->in_gval = 0;
        st->in_bval = 0;
    }
}

static int
mj_dom_transfer_block(MJMethod *m, MJBlock *b, const MJDomFacts *in_f,
                      MJDomFacts *out_f, int rewrite, int *out_used_in)
{
    _PyJitIR *ir = b->ir;
    uint32_t nins = ir->nins;
    MJDomBlockState st;
    memset(&st, 0, sizeof(st));
    st.m = m;
    st.b = b;
    st.in_f = in_f;
    st.cur = *in_f;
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
    st.always_unc = in_f->slot_is_uncounted;

    _PyTraceFactSet rf_stack[256];
    const void *rtp_stack[256];
    uint8_t runc_stack[256];
    uint8_t rfrom_stack[256];
    int16_t rslot_stack[256];
    uint16_t rgen_stack[256];
    if (nins <= 256) {
        st.rf = rf_stack;
        st.rtp = rtp_stack;
        st.runc = runc_stack;
        st.rfrom_in = rfrom_stack;
        st.rslot = rslot_stack;
        st.rgen = rgen_stack;
    }
    else {
        st.rf = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(_PyTraceFactSet));
        st.rtp = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(const void *));
        st.runc = _PyJitZone_Alloc(&m->zone, (size_t)nins);
        st.rfrom_in = _PyJitZone_Alloc(&m->zone, (size_t)nins);
        st.rslot = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(int16_t));
        st.rgen = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(uint16_t));
        if (st.rf == NULL || st.rtp == NULL || st.runc == NULL ||
            st.rfrom_in == NULL || st.rslot == NULL || st.rgen == NULL) {
            *out_f = (MJDomFacts){0};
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

    if (rewrite && b->term == MJ_TERM_BRANCH && b->u.branch.cond < nins) {
        int from_in = 0;
        if (mj_dom_cond_proven_true(&st, b->u.branch.cond, &from_in)) {
            b->term = MJ_TERM_JUMP;
            b->succ[1] = -1;
            changed = 1;
            if (from_in) {
                used_in = 1;
            }
        }
        else if (mj_dom_cond_proven_false(&st, b->u.branch.cond, &from_in)) {
            b->term = MJ_TERM_JUMP;
            b->succ[0] = b->succ[1];
            b->succ[1] = -1;
            changed = 1;
            if (from_in) {
                used_in = 1;
            }
        }
    }

    if (b->term == MJ_TERM_CASES) {
        if (b->u.cases.drain_after || mj_call_may_write_slots(b->u.cases.call_op)) {
            const _PyJitOpInfo *ci = &_PyJit_Ops[b->u.cases.call_op];
            uint64_t cmask = (ci->binds_args || ci->dead_frame ||
                              _PyJitOp_WritesField(b->u.cases.call_op,
                                                   _PyJIT_FIELD_Frame_slots))
                ? ~0ULL : local_mask;
            mj_dom_clear_slots_mask(&st.cur, cmask);
            st.always_unc &= ~cmask;
        }
        if (b->u.cases.drain_after || mj_call_may_mutate_heap(b->u.cases.call_op)) {
            mj_dom_clear_heap(&st.cur);
        }
    }
    else if (b->term == MJ_TERM_SPEND_ARGS || b->term == MJ_TERM_ALLOC_INIT) {
        mj_dom_clear_slots_mask(&st.cur, ~0ULL);
        mj_dom_clear_heap(&st.cur);
        st.always_unc = 0;
    }

    if (rewrite) {
        b->always_uncounted_slots = st.always_unc & st.cur.slot_is_uncounted;
    }
    *out_f = st.cur;
    if (out_used_in != NULL) {
        *out_used_in = used_in;
    }
    return changed;
}

static int
mj_dom_facts_empty(const MJDomFacts *f)
{
    return f->slot_is_int == 0 && f->slot_is_float == 0 &&
           f->slot_is_obj == 0 && f->slot_is_tagged_index == 0 &&
           f->slot_is_uncounted == 0 &&
           !f->globals_checked && !f->builtins_checked &&
           !f->globals_valid_ok && !f->builtins_valid_ok &&
           f->nobj == 0;
}

/* Keep only facts that an external entry guard adapter (ext_H) can check. */
static void
mj_dom_filter_guardable_facts(MJDomFacts *f)
{
    uint64_t guardable_unc = f->slot_is_int | f->slot_is_float |
                             f->slot_is_tagged_index;
    uint8_t out = 0;
    for (uint8_t i = 0; i < f->nobj; i++) {
        MJSlotObjFact o = f->obj[i];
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
}

/* Emit guards for all facts in *f into *be, bailing to bail_bid on miss. */
static int
mj_dom_emit_fact_guards(MJBlockEmit *be, const MJDomFacts *f, int32_t bail_bid)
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
        const MJSlotObjFact *so = mj_dom_find_obj_const(f, sl);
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
    if (mj_dom_emit_fact_guards(&be, f, interp_bid) < 0) {
        return -1;
    }
    m->blocks[ext_bid].term = MJ_TERM_JUMP;
    m->blocks[ext_bid].succ[0] = (int32_t)h_bid;
    return m->failed ? -1 : ext_bid;
}

typedef enum {
    MJ_LICM_CHAIN_FUNC_GLOBALS = 0,
    MJ_LICM_CHAIN_OBJ_FIELD    = 1,
} MJLicmChainKind;

typedef struct {
    uint8_t kind;
    int16_t slot;
    uint16_t field;
    int64_t imm;
    uint8_t rep;
    uint16_t tpl_slot;
} MJLicmChain;

typedef struct {
    uint32_t bid;
    uint32_t ins_k;
    int chain_idx;
} MJLicmUse;

#define MJ_LICM_MAX_CHAINS 4
#define MJ_LICM_MAX_USES   16

static int
mj_licm_slot_not_written_before(const _PyJitIR *ir, int sl, uint32_t limit_k)
{
    for (uint32_t k = 0; k < limit_k; k++) {
        int ws = -1;
        if (mj_is_cur_frame_slot_store(ir, &ir->ins[k], &ws) && ws == sl) {
            return 0;
        }
        if (mj_op_can_write_frame_slots(&ir->ins[k])) {
            return 0;
        }
    }
    return 1;
}

static int
mj_licm_ref_is_inv_slot(const _PyJitIR *ir, _PyJitRef r, uint64_t loop_writes,
                        int *out_sl)
{
    if (r >= ir->nins) {
        return 0;
    }
    int sl = -1;
    if (!mj_is_cur_frame_slot_load(ir, &ir->ins[r], &sl) ||
        sl < 0 || sl >= MJ_DOM_MAX_SLOTS || (loop_writes & (1ULL << sl))) {
        return 0;
    }
    if (!mj_licm_slot_not_written_before(ir, sl, (uint32_t)r)) {
        return 0;
    }
    *out_sl = sl;
    return 1;
}

static void
mj_licm_record_guard(const MJMethod *m, const _PyJitIR *ir, uint32_t guard_k,
                     uint64_t lws, uint64_t latch_int, uint64_t latch_flt,
                     uint8_t lmh, const MJDomFacts *hf, MJDomFacts *hoist_f)
{
    _PyJitRef cond = _PyJitIR_Operands(ir, &ir->ins[guard_k])[0];
    if (cond >= guard_k) {
        return;
    }
    const _PyJitIns *ci = &ir->ins[cond];
    const _PyJitOpInfo *info = &_PyJit_Ops[ci->op];
    const _PyJitRef *ca = _PyJitIR_Operands(ir, ci);
    if (info->tests_decide && info->ntests > 0) {
        for (int ti = 0; ti < info->ntests; ti++) {
            if (info->tests[ti].arg >= ci->nargs) {
                continue;
            }
            _PyJitRef r = ca[info->tests[ti].arg];
            uint8_t f = info->tests[ti].fact;
            int sl = -1;
            if (f == _PyTRACE_FACT_INLINE_INT) {
                uint64_t eff_lws = lws & ~latch_int;
                if (!mj_licm_ref_is_inv_slot(ir, r, eff_lws, &sl)) {
                    continue;
                }
                uint64_t bit = 1ULL << sl;
                if (!(hf->slot_is_int & bit)) {
                    hoist_f->slot_is_int |= bit;
                    hoist_f->slot_is_uncounted |= bit;
                }
                continue;
            }
            if (f == _PyTRACE_FACT_INLINE_FLOAT) {
                uint64_t eff_lws = lws & ~latch_flt;
                if (!mj_licm_ref_is_inv_slot(ir, r, eff_lws, &sl)) {
                    continue;
                }
                uint64_t bit = 1ULL << sl;
                if (!(hf->slot_is_float & bit)) {
                    hoist_f->slot_is_float |= bit;
                    hoist_f->slot_is_uncounted |= bit;
                }
                continue;
            }
            if (!mj_licm_ref_is_inv_slot(ir, r, lws, &sl)) {
                continue;
            }
            uint64_t bit = 1ULL << sl;
            if (f == _PyTRACE_FACT_OBJECT && !(hf->slot_is_obj & bit)) {
                hoist_f->slot_is_obj |= bit;
            }
            else if (f == _PyTRACE_FACT_EXACT && info->tests[ti].type != NULL) {
                const PyTypeObject *tp = (const PyTypeObject *)info->tests[ti].type;
                const MJSlotObjFact *hso = mj_dom_find_obj_const(hf, sl);
                if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) &&
                    (hso == NULL || hso->exact_tp != tp)) {
                    hoist_f->slot_is_obj |= bit;
                    MJSlotObjFact *so = mj_dom_find_obj(hoist_f, sl, 1);
                    if (so != NULL) {
                        so->exact_tp = tp;
                    }
                }
            }
        }
        return;
    }
    _PyJitRef lhs = _PyJIT_NO_REF;
    int64_t imm = 0;
    if (ci->op == _PyJIT_OP_arith_Ne && !lmh &&
        mj_dom_extract_cmp_const(ir, ci, &lhs, &imm) && imm == 0 &&
        ir->ins[lhs].op == _PyJIT_OP_mem_Load8 &&
        ir->ins[lhs].imm == 0 && ir->ins[lhs].nargs == 1) {
        _PyJitRef ptr = _PyJitIR_Operands(ir, &ir->ins[lhs])[0];
        if (ptr >= lhs || ir->ins[ptr].op != _PyJIT_OP_trace_Const) {
            return;
        }
        uintptr_t addr = (uintptr_t)ir->ins[ptr].imm;
        if (m->globals_cell != NULL &&
            addr == (uintptr_t)&m->globals_cell->valid && !hf->globals_valid_ok) {
            hoist_f->globals_valid_ok = 1;
        }
        else if (m->builtins_cell != NULL &&
                 addr == (uintptr_t)&m->builtins_cell->valid && !hf->builtins_valid_ok) {
            hoist_f->builtins_valid_ok = 1;
        }
        return;
    }
    if (ci->op != _PyJIT_OP_arith_Eq ||
        !mj_dom_extract_cmp_const(ir, ci, &lhs, &imm)) {
        return;
    }
    const _PyJitIns *li = &ir->ins[lhs];
    int is_tv_mem = (li->op == _PyJIT_OP_mem_Load32 && li->nargs == 1 &&
                     li->imm == (int64_t)offsetof(PyTypeObject, tp_version_tag));
    if (!is_tv_mem && (li->op != _PyJIT_OP_obj_LoadField || li->nargs != 1)) {
        return;
    }
    _PyJitRef base = _PyJitIR_Operands(ir, li)[0];
    if (base >= lhs) {
        return;
    }
    if (is_tv_mem) {
        if (!lmh && imm > 0 && imm <= UINT32_MAX &&
            ir->ins[base].op == _PyJIT_OP_obj_LoadField &&
            ir->ins[base].field == _PyJIT_FIELD_Object_type &&
            ir->ins[base].nargs == 1) {
            _PyJitRef obj_r = _PyJitIR_Operands(ir, &ir->ins[base])[0];
            int sl = -1;
            if (mj_licm_ref_is_inv_slot(ir, mj_dom_unwrap_as_obj(ir, obj_r), lws, &sl)) {
                const MJSlotObjFact *hso = mj_dom_find_obj_const(hf, sl);
                if (hso == NULL || hso->type_ver != (uint32_t)imm) {
                    hoist_f->slot_is_obj |= (1ULL << sl);
                    MJSlotObjFact *so = mj_dom_find_obj(hoist_f, sl, 1);
                    if (so != NULL) {
                        so->type_ver = (uint32_t)imm;
                    }
                }
            }
        }
        return;
    }
    if (li->field == _PyJIT_FIELD_Function_globals &&
        m->compile_globals != NULL &&
        (uintptr_t)imm == (uintptr_t)m->compile_globals &&
        ir->ins[base].op == _PyJIT_OP_obj_LoadField &&
        ir->ins[base].field == _PyJIT_FIELD_Frame_funcobj &&
        ir->ins[base].nargs == 1 && !hf->globals_checked) {
        _PyJitRef fr = _PyJitIR_Operands(ir, &ir->ins[base])[0];
        if (fr < base && ir->ins[fr].op == _PyJIT_OP_trace_Frame) {
            hoist_f->globals_checked = 1;
        }
        return;
    }
    if (li->field == _PyJIT_FIELD_Function_builtins &&
        m->compile_builtins != NULL &&
        (uintptr_t)imm == (uintptr_t)m->compile_builtins &&
        ir->ins[base].op == _PyJIT_OP_obj_LoadField &&
        ir->ins[base].field == _PyJIT_FIELD_Frame_funcobj &&
        ir->ins[base].nargs == 1 && !hf->builtins_checked) {
        _PyJitRef fr = _PyJitIR_Operands(ir, &ir->ins[base])[0];
        if (fr < base && ir->ins[fr].op == _PyJIT_OP_trace_Frame) {
            hoist_f->builtins_checked = 1;
        }
        return;
    }
    if (li->field == _PyJIT_FIELD_Object_type && imm != 0) {
        const PyTypeObject *tp = (const PyTypeObject *)(uintptr_t)imm;
        int sl = -1;
        if ((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
            !mj_licm_ref_is_inv_slot(ir, mj_dom_unwrap_as_obj(ir, base), lws, &sl)) {
            return;
        }
        const MJSlotObjFact *hso = mj_dom_find_obj_const(hf, sl);
        if (hso == NULL || hso->exact_tp != tp) {
            hoist_f->slot_is_obj |= (1ULL << sl);
            MJSlotObjFact *so = mj_dom_find_obj(hoist_f, sl, 1);
            if (so != NULL) {
                so->exact_tp = tp;
            }
        }
        return;
    }
    if (li->field == _PyJIT_FIELD_Type_version && !lmh &&
        imm > 0 && imm <= UINT32_MAX &&
        ir->ins[base].op == _PyJIT_OP_obj_LoadField &&
        ir->ins[base].field == _PyJIT_FIELD_Object_type &&
        ir->ins[base].nargs == 1) {
        _PyJitRef obj_r = _PyJitIR_Operands(ir, &ir->ins[base])[0];
        int sl = -1;
        if (!mj_licm_ref_is_inv_slot(ir, mj_dom_unwrap_as_obj(ir, obj_r), lws, &sl)) {
            return;
        }
        const MJSlotObjFact *hso = mj_dom_find_obj_const(hf, sl);
        if (hso == NULL || hso->type_ver != (uint32_t)imm) {
            hoist_f->slot_is_obj |= (1ULL << sl);
            MJSlotObjFact *so = mj_dom_find_obj(hoist_f, sl, 1);
            if (so != NULL) {
                so->type_ver = (uint32_t)imm;
            }
        }
        return;
    }
    if (li->field == _PyJIT_FIELD_InlineValues_shape && !lmh &&
        imm != 0 && ir->ins[base].op == _PyJIT_OP_obj_AddressAt &&
        ir->ins[base].nargs >= 1) {
        _PyJitRef obj_r = _PyJitIR_Operands(ir, &ir->ins[base])[0];
        int sl = -1;
        if (!mj_licm_ref_is_inv_slot(ir, mj_dom_unwrap_as_obj(ir, obj_r), lws, &sl)) {
            return;
        }
        const MJSlotObjFact *hso = mj_dom_find_obj_const(hf, sl);
        const MJSlotObjFact *lso = mj_dom_find_obj_const(hoist_f, sl);
        int have_tp = (hso != NULL && (hso->exact_tp != NULL || hso->type_ver != 0)) ||
                      (lso != NULL && (lso->exact_tp != NULL || lso->type_ver != 0));
        if (have_tp && (hso == NULL || hso->shape != (uint64_t)imm)) {
            MJSlotObjFact *so = mj_dom_find_obj(hoist_f, sl, 1);
            if (so != NULL) {
                so->shape = (uint64_t)imm;
                if (so->exact_tp == NULL && so->type_ver == 0 && hso != NULL) {
                    so->exact_tp = hso->exact_tp;
                    so->type_ver = hso->type_ver;
                }
            }
        }
    }
}

static void
mj_licm_scan_block_chains(const MJMethod *m, uint32_t bi, uint64_t lws,
                          uint8_t lmh, const MJDomFacts *hf,
                          const MJDomFacts *hoist_f, MJLicmChain *chains,
                          int *nchains, MJLicmUse *cuses, int *ncuses)
{
    const _PyJitIR *ir = m->blocks[bi].ir;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->op != _PyJIT_OP_obj_LoadField || ins->nargs != 1) {
            continue;
        }
        _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
        if (base >= k) {
            continue;
        }
        uint8_t ckind = 0;
        int16_t cslot = -1;
        int match = 0;
        if (ins->field == _PyJIT_FIELD_Function_globals &&
            ir->ins[base].op == _PyJIT_OP_obj_LoadField &&
            ir->ins[base].field == _PyJIT_FIELD_Frame_funcobj &&
            ir->ins[base].nargs == 1) {
            _PyJitRef fr = _PyJitIR_Operands(ir, &ir->ins[base])[0];
            if (fr < base && ir->ins[fr].op == _PyJIT_OP_trace_Frame) {
                ckind = MJ_LICM_CHAIN_FUNC_GLOBALS;
                match = 1;
            }
        }
        else if (ins->field == _PyJIT_FIELD_Tuple_size ||
                 (ins->field == _PyJIT_FIELD_Tuple_items && ins->imm >= 0) ||
                 (!lmh && (ins->field == _PyJIT_FIELD_List_items ||
                           ins->field == _PyJIT_FIELD_List_size))) {
            int sl = -1;
            if (mj_licm_ref_is_inv_slot(ir, mj_dom_unwrap_as_obj(ir, base), lws, &sl)) {
                const void *want_tp = (ins->field == _PyJIT_FIELD_Tuple_size ||
                                       ins->field == _PyJIT_FIELD_Tuple_items)
                    ? (const void *)&PyTuple_Type
                    : (const void *)&PyList_Type;
                const MJSlotObjFact *hso = mj_dom_find_obj_const(hf, sl);
                const MJSlotObjFact *lso = mj_dom_find_obj_const(hoist_f, sl);
                if ((hso != NULL && hso->exact_tp == want_tp) ||
                    (lso != NULL && lso->exact_tp == want_tp)) {
                    ckind = MJ_LICM_CHAIN_OBJ_FIELD;
                    cslot = (int16_t)sl;
                    match = 1;
                }
            }
        }
        if (!match) {
            continue;
        }
        int cidx = -1;
        for (int ci = 0; ci < *nchains; ci++) {
            if (chains[ci].kind == ckind && chains[ci].slot == cslot &&
                chains[ci].field == ins->field && chains[ci].imm == ins->imm) {
                cidx = ci;
                break;
            }
        }
        if (cidx < 0) {
            if (*nchains >= MJ_LICM_MAX_CHAINS ||
                m->max_tpl_slots + (uint32_t)(*nchains) >= MJ_EBB_MAX_TPL) {
                continue;
            }
            cidx = (*nchains)++;
            chains[cidx] = (MJLicmChain){
                .kind = ckind,
                .slot = cslot,
                .field = ins->field,
                .imm = ins->imm,
                .rep = ins->rep,
                .tpl_slot = 0,
            };
        }
        if (*ncuses < MJ_LICM_MAX_USES) {
            cuses[(*ncuses)++] = (MJLicmUse){bi, k, cidx};
        }
    }
}

static void
mj_redirect_cold_edges_to(MJMethod *m, uint32_t nb_scan,
                          int32_t old_tgt, int32_t new_tgt)
{
    for (uint32_t cb = 0; cb < nb_scan; cb++) {
        if (!m->blocks[cb].is_cold || (int32_t)cb == new_tgt) {
            continue;
        }
        MJBlock *b = &m->blocks[cb];
        int nsucc = (b->term == MJ_TERM_CASES) ? b->u.cases.ncases : MJ_MAX_CASES;
        for (int si = 0; si < nsucc; si++) {
            if (b->succ[si] == old_tgt) {
                b->succ[si] = new_tgt;
            }
        }
    }
}

static int
mj_licm_hoist_loop(MJMethod *m, const MJDomTree *dt, const MJDomFacts *in_f,
                   const MJDomFacts *out_f, uint32_t h, int16_t lid,
                   int32_t *licm_ph_of_hdr)
{
    uint32_t nb = dt->nb;
    uint32_t latches[32], pres[32];
    int nlatches = 0, npres = 0;
    for (uint32_t pi = dt->pred_off[h]; pi < dt->pred_off[h + 1]; pi++) {
        uint32_t p = dt->pred_edges[pi];
        if (p == dt->root || p >= nb) {
            return 0;
        }
        if (mj_dom_dominates(dt, h, p)) {
            if (nlatches >= 32) {
                return 0;
            }
            latches[nlatches++] = p;
        }
        else {
            if (npres >= 32) {
                return 0;
            }
            pres[npres++] = p;
        }
    }
    if (nlatches == 0 || npres == 0) {
        return 0;
    }

    uint64_t latch_int = ~0ULL;
    uint64_t latch_flt = ~0ULL;
    for (int li = 0; li < nlatches; li++) {
        latch_int &= out_f[latches[li]].slot_is_int;
        latch_flt &= out_f[latches[li]].slot_is_float;
    }

    /* Collect exact natural-loop membership via reverse BFS from latches
     * (dt->loop_hdr only records the innermost loop header, so outer loops
     * must check nested inner loops too).  Hoisted tpl slots are only sound
     * if no interior block can be externally entered or leave the C frame. */
    uint8_t *in_loop = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint32_t *loop_wk = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    uint32_t lqt = 0;
    int loop_can_tpl = 1;
    if (in_loop == NULL || loop_wk == NULL) {
        loop_can_tpl = 0;
    }
    else {
        memset(in_loop, 0, (size_t)nb);
        in_loop[h] = 1;
        loop_wk[lqt++] = h;
        for (int li = 0; li < nlatches; li++) {
            uint32_t lat = latches[li];
            if (lat < nb && !in_loop[lat]) {
                in_loop[lat] = 1;
                loop_wk[lqt++] = lat;
            }
        }
        for (uint32_t lqh = 1; lqh < lqt; lqh++) {
            uint32_t x = loop_wk[lqh];
            for (uint32_t pi = dt->pred_off[x]; pi < dt->pred_off[x + 1]; pi++) {
                uint32_t p = dt->pred_edges[pi];
                if (p < nb && !in_loop[p] && mj_dom_dominates(dt, h, p)) {
                    in_loop[p] = 1;
                    loop_wk[lqt++] = p;
                }
            }
        }
        for (uint32_t i = 0; i < lqt; i++) {
            uint32_t bi = loop_wk[i];
            if (dt->is_must_ext[bi] ||
                (bi != h && (dt->is_jw_hdr[bi] || dt->loop_id_of_hdr[bi] >= 0)) ||
                m->blocks[bi].term == MJ_TERM_EXIT_DISPATCH ||
                m->blocks[bi].term == MJ_TERM_GEN_SUSPEND ||
                m->blocks[bi].term == MJ_TERM_GEN_RETURN) {
                loop_can_tpl = 0;
                break;
            }
        }
    }
    /* Only hoist from blocks guaranteed to execute on every entry to h (h
     * itself and any single-successor fallthrough chain before the first
     * branch/exit), so 0-iteration loops never execute speculative guards. */
    uint32_t uncond_blks[16];
    int nuncond = 0;
    uint32_t cur_u = h;
    while (nuncond < 16) {
        uncond_blks[nuncond++] = cur_u;
        const MJBlock *ub = &m->blocks[cur_u];
        if (ub->term != MJ_TERM_JUMP || ub->nguards > 0 || ub->succ[0] < 0) {
            break;
        }
        uint32_t nxt = (uint32_t)ub->succ[0];
        if (nxt == h || dt->loop_hdr[nxt] != (int32_t)h ||
            dt->is_must_ext[nxt] || dt->is_cold_rejoin[nxt]) {
            break;
        }
        cur_u = nxt;
    }

    uint64_t lws = dt->loop_writes_slot[lid];
    uint8_t lmh = dt->loop_may_mutate_heap[lid];
    const MJDomFacts *hf = &in_f[h];
    MJDomFacts hoist_f = {0};
    for (int ui = 0; ui < nuncond; ui++) {
        const _PyJitIR *ir = m->blocks[uncond_blks[ui]].ir;
        uint64_t li_mask = (uncond_blks[ui] == h) ? latch_int : 0;
        uint64_t lf_mask = (uncond_blks[ui] == h) ? latch_flt : 0;
        for (uint32_t k = 0; k < ir->nins; k++) {
            if (ir->ins[k].op == _PyJIT_OP_trace_Guard && ir->ins[k].nargs == 1) {
                mj_licm_record_guard(m, ir, k, lws, li_mask, lf_mask, lmh, hf,
                                     &hoist_f);
            }
        }
    }
    mj_dom_filter_guardable_facts(&hoist_f);

    MJLicmChain chains[MJ_LICM_MAX_CHAINS];
    MJLicmUse cuses[MJ_LICM_MAX_USES];
    int nchains = 0, ncuses = 0;
    if (loop_can_tpl && m->max_tpl_slots < 60) {
        for (int ui = 0; ui < nuncond; ui++) {
            mj_licm_scan_block_chains(m, uncond_blks[ui], lws, lmh, hf, &hoist_f,
                                      chains, &nchains, cuses, &ncuses);
        }
    }
    if (mj_dom_facts_empty(&hoist_f) && nchains == 0) {
        return 0;
    }

    int32_t interp_bid = _PyMethodJit_GetInterpretBlock(m, (uint32_t)m->blocks[h].py_word);
    int32_t ph_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (interp_bid < 0 || ph_bid < 0) {
        return -1;
    }
    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, ph_bid, (uint32_t)m->blocks[h].py_word,
                        MJ_FRAME_LIVE, NULL);
    if (!mj_dom_facts_empty(&hoist_f) &&
        mj_dom_emit_fact_guards(&pbe, &hoist_f, interp_bid) < 0) {
        return -1;
    }
    for (int ci = 0; ci < nchains; ci++) {
        uint16_t tsl = (uint16_t)m->max_tpl_slots++;
        chains[ci].tpl_slot = tsl;
        _PyJitRef val;
        if (chains[ci].kind == MJ_LICM_CHAIN_FUNC_GLOBALS) {
            _PyJitRef fr = _PyMethodJit_BeFrame(&pbe);
            _PyJitRef fn = _PyMethodJit_BeLoadFieldCached(
                &pbe, fr, _PyJIT_FIELD_Frame_funcobj, _PyJIT_REP_PTR, -1);
            val = _PyMethodJit_BeLoadFieldCached(
                &pbe, fn, _PyJIT_FIELD_Function_globals, chains[ci].rep, -1);
        }
        else {
            _PyJitRef lv = _PyMethodJit_BeLoadHome(&pbe, chains[ci].slot);
            _PyJitRef obj = _PyMethodJit_BeEmitUnary(
                &pbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, lv);
            val = _PyMethodJit_BeLoadFieldCached(
                &pbe, obj, chains[ci].field, chains[ci].rep, chains[ci].imm);
        }
        _PyMethodJit_BeStoreTpl(&pbe, tsl, val);
    }
    if (m->failed) {
        return -1;
    }
    m->blocks[ph_bid].term = MJ_TERM_JUMP;
    m->blocks[ph_bid].succ[0] = (int32_t)h;

    for (int ui = 0; ui < ncuses; ui++) {
        MJBlock *ub = &m->blocks[cuses[ui].bid];
        _PyJitIns *uins = &ub->ir->ins[cuses[ui].ins_k];
        const MJLicmChain *ch = &chains[cuses[ui].chain_idx];
        *uins = (_PyJitIns){
            .op = _PyJIT_OP_trace_TplLoad,
            .rep = ch->rep,
            .nargs = 0,
            .own = _PyJIT_OWN_NONE,
            .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP,
            .imm = (int64_t)ch->tpl_slot,
        };
    }
    for (int pi = 0; pi < npres; pi++) {
        MJBlock *pb = &m->blocks[pres[pi]];
        int nsucc = (pb->term == MJ_TERM_CASES) ? pb->u.cases.ncases : MJ_MAX_CASES;
        for (int si = 0; si < nsucc; si++) {
            if (pb->succ[si] == (int32_t)h) {
                pb->succ[si] = ph_bid;
            }
        }
    }
    /* Redirect any cold predecessors (e.g. Resume.Poll slow path or cold miss
     * blocks targeting h) through PH so hoisted guards and tpl loads always run. */
    mj_redirect_cold_edges_to(m, nb, (int32_t)h, ph_bid);
    m->blocks[h].no_ext_entry = 1;
    if (nchains > 0) {
        /* Every interior block of a loop with hoisted tpl slots must refuse
         * direct external entry so control cannot reach h's TplLoad without
         * first initializing the tpl slots in ph_bid. */
        for (uint32_t i = 0; i < lqt; i++) {
            m->blocks[loop_wk[i]].no_ext_entry = 1;
        }
    }
    if (m->blocks[h].py_word >= 0 &&
        m->winfo[m->blocks[h].py_word].entry_block == (int32_t)h) {
        m->winfo[m->blocks[h].py_word].entry_block = ph_bid;
    }
    if (licm_ph_of_hdr != NULL) {
        licm_ph_of_hdr[h] = ph_bid;
    }
    return 1;
}

/* Dominator-based LICM: for each natural loop with hot non-backedge entry,
 * hoist unconditionally-executed loop-invariant guards and multi-load chains
 * into a hot preheader block PH.  Returns 1 if any loop was transformed. */
static int
mj_dom_licm(MJMethod *m, const MJDomTree *dt, const MJDomFacts *in_f,
            const MJDomFacts *out_f, int32_t *licm_ph_of_hdr)
{
    if (dt->nloops == 0) {
        return 0;
    }
    int hoisted_any = 0;
    for (uint32_t h = 0; h < dt->nb; h++) {
        int16_t lid = dt->loop_id_of_hdr[h];
        if (lid < 0 || m->blocks[h].py_word < 0 ||
            m->blocks[h].is_cold || dt->is_must_ext[h]) {
            continue;
        }
        int r = mj_licm_hoist_loop(m, dt, in_f, out_f, h, lid, licm_ph_of_hdr);
        if (r < 0) {
            return -1;
        }
        if (r > 0) {
            hoisted_any = 1;
        }
    }
    return hoisted_any;
}

static int
mj_dom_mark_no_ext_entries(MJMethod *m, const MJDomTree *dt,
                           const MJDomFacts *in_f, const uint8_t *used_cross,
                           const int32_t *licm_ph_of_hdr, uint32_t licm_ph_len)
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
        int rejoin_ok = !dt->is_cold_rejoin[bi] ||
            (dt->cold_rejoin_safe != NULL && dt->cold_rejoin_safe[bi]);
        if (used_cross[bi] && !dt->is_must_ext[bi] && rejoin_ok &&
            !mj_dom_facts_empty(&in_f[bi])) {
            vis[bi] = 1;
            q[qt++] = bi;
        }
    }
    int added_blocks = 0;
    while (qh < qt) {
        uint32_t u = q[qh++];
        if (m->blocks[u].py_word >= 0) {
            m->blocks[u].no_ext_entry = 1;
            int32_t ph = (licm_ph_of_hdr != NULL && u < licm_ph_len)
                ? licm_ph_of_hdr[u] : -1;
            int32_t cur_eb = m->winfo[m->blocks[u].py_word].entry_block;
            if (dt->is_jw_hdr[u] &&
                (cur_eb == (int32_t)u || (ph >= 0 && cur_eb == ph))) {
                int32_t ext_bid = mj_dom_emit_hdr_ext_adapter(m, u, &in_f[u]);
                if (ext_bid >= 0) {
                    if (ph >= 0) {
                        m->blocks[ext_bid].succ[0] = ph;
                    }
                    m->winfo[m->blocks[u].py_word].entry_block = ext_bid;
                    mj_redirect_cold_edges_to(m, nb, (int32_t)u, ext_bid);
                    if (ph >= 0) {
                        mj_redirect_cold_edges_to(m, nb, ph, ext_bid);
                    }
                    added_blocks = 1;
                }
            }
        }
        for (uint32_t pi = dt->pred_off[u]; pi < dt->pred_off[u + 1]; pi++) {
            uint32_t p = dt->pred_edges[pi];
            int p_ok = (p < nb && !m->blocks[p].is_cold) &&
                (!dt->is_cold_rejoin[p] ||
                 (dt->cold_rejoin_safe != NULL && dt->cold_rejoin_safe[p]));
            if (p_ok && !vis[p] && !dt->is_must_ext[p] &&
                !mj_dom_facts_empty(&in_f[p])) {
                vis[p] = 1;
                q[qt++] = p;
            }
        }
        if (dt->is_cold_rejoin[u] && dt->cold_rejoin_safe != NULL &&
            dt->cold_rejoin_safe[u]) {
            int32_t d = dt->idom[u];
            if (d >= 0 && (uint32_t)d < nb && !vis[d] && !dt->is_must_ext[d] &&
                (!dt->is_cold_rejoin[d] || dt->cold_rejoin_safe[d]) &&
                !mj_dom_facts_empty(&in_f[d])) {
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
                mj_redirect_cold_edges_to(m, nb, (int32_t)h, licm_ph_of_hdr[h]);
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
    int nslots = (int)_PyCode_IR(co)->nslots;
    if (nslots > MJ_DOM_MAX_SLOTS) {
        nslots = MJ_DOM_MAX_SLOTS;
    }
    for (int s = nfixed; s < nslots; s++) {
        cur_in->slot_is_uncounted |= (1ULL << s);
    }
}

static void
mj_dom_meet_preds(const MJMethod *m, const MJDomTree *dt, uint32_t bi,
                  const MJDomFacts *in_f, const MJDomFacts *out_f,
                  const uint8_t *computed, int widen,
                  MJDomFacts *cur_in, int *any_skipped)
{
    *cur_in = (MJDomFacts){0};
    if (dt->is_must_ext[bi]) {
        mj_dom_seed_entry_facts(m, dt, bi, cur_in);
        return;
    }
    int have = 0;
    if (dt->is_cold_rejoin[bi]) {
        if (dt->cold_rejoin_safe == NULL || !dt->cold_rejoin_safe[bi]) {
            return;
        }
        uint32_t d = (uint32_t)dt->idom[bi];
        if (!computed[d]) {
            *any_skipped = 1;
            return;
        }
        MJDomFacts cold_f = dt->cold_rejoin_from_out[bi] ? out_f[d] : in_f[d];
        mj_dom_clear_slots_mask(&cold_f, dt->cold_kill_slots[bi]);
        if (dt->cold_kill_heap[bi]) {
            mj_dom_clear_heap(&cold_f);
        }
        *cur_in = cold_f;
        have = 1;
    }
    for (uint32_t pi = dt->pred_off[bi]; pi < dt->pred_off[bi + 1]; pi++) {
        uint32_t p = dt->pred_edges[pi];
        if (p == dt->root) {
            *cur_in = (MJDomFacts){0};
            return;
        }
        if (m->blocks[p].is_cold) {
            continue;
        }
        if (!computed[p]) {
            *any_skipped = 1;
            continue;
        }
        if (!have) {
            *cur_in = out_f[p];
            have = 1;
        }
        else {
            mj_dom_facts_meet(cur_in, &out_f[p]);
        }
    }
    if (widen && have && dt->loop_id_of_hdr != NULL) {
        int16_t lid = dt->loop_id_of_hdr[bi];
        if (lid >= 0) {
            mj_dom_clear_slots_mask(cur_in, dt->loop_writes_slot[lid]);
            if (dt->loop_may_mutate_heap[lid]) {
                mj_dom_clear_heap(cur_in);
            }
        }
    }
    if (have && dt->is_jw_hdr[bi]) {
        mj_dom_filter_guardable_facts(cur_in);
    }
}

static int
mj_dom_run_cyclic_df(MJMethod *m, const MJDomTree *dt,
                     MJDomFacts *in_f, MJDomFacts *out_f, uint8_t *computed)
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
            mj_dom_meet_preds(m, dt, bi, in_f, out_f, computed, widen, &cur_in, &any_skipped);
            if (!computed[bi] || !mj_dom_facts_equal(&in_f[bi], &cur_in)) {
                in_f[bi] = cur_in;
                df_changed = 1;
            }
            MJDomFacts next_out;
            (void)mj_dom_transfer_block(m, &m->blocks[bi], &in_f[bi], &next_out, 0, NULL);
            if (!computed[bi] || !mj_dom_facts_equal(&out_f[bi], &next_out)) {
                out_f[bi] = next_out;
                computed[bi] = 1;
                df_changed = 1;
            }
        }
        if (!df_changed && !any_skipped) {
            return 1;
        }
    }
    return 0;
}

static int
mj_dom_optimize(MJMethod *m, MJDomTree *dt_out, int *dt_valid_out)
{
    MJDomTree dt;
    if (dt_valid_out != NULL) {
        *dt_valid_out = 0;
    }
    int built = mj_dom_build(m, &dt, MJ_DOM_F_FULL);
    if (built <= 0) {
        return 0;
    }
    uint32_t nb = dt.nb;
    MJDomFacts *in_f = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomFacts));
    MJDomFacts *out_f = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomFacts));
    uint8_t *computed = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint8_t *used_cross = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    if (in_f == NULL || out_f == NULL || computed == NULL || used_cross == NULL) {
        return 0;
    }
    memset(computed, 0, (size_t)nb);
    memset(used_cross, 0, (size_t)nb);

    int any_changed = 0;
    int any_cross = 0;
    int cfg_changed = 0;
    int32_t *licm_ph_of_hdr = NULL;
    uint32_t licm_ph_len = 0;

    if (dt.nloops == 0) {
        /* Acyclic hot CFG: single RPO pass computes facts and rewrites in-place */
        int dummy_skip = 0;
        for (uint32_t ri = 1; ri < dt.nrpo; ri++) {
            uint32_t bi = dt.rpo_order[ri];
            mj_dom_meet_preds(m, &dt, bi, in_f, out_f, computed, 0, &in_f[bi], &dummy_skip);
            int used_in = 0;
            MJTermKind old_term = m->blocks[bi].term;
            if (mj_dom_transfer_block(m, &m->blocks[bi], &in_f[bi],
                                      &out_f[bi], 1, &used_in)) {
                mj_compact_block_guards(&m->blocks[bi]);
                mj_dce_block(&m->zone, &m->blocks[bi]);
                any_changed = 1;
                if (m->blocks[bi].term != old_term) {
                    cfg_changed = 1;
                }
                if (used_in) {
                    used_cross[bi] = 1;
                    any_cross = 1;
                }
            }
            computed[bi] = 1;
        }
    }
    else {
        /* Cyclic hot CFG: fixed-point facts -> dominator LICM -> re-converge & rewrite */
        int converged = mj_dom_run_cyclic_df(m, &dt, in_f, out_f, computed);
        if (converged) {
            licm_ph_len = nb;
            licm_ph_of_hdr = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(int32_t));
            if (licm_ph_of_hdr != NULL) {
                for (uint32_t i = 0; i < nb; i++) {
                    licm_ph_of_hdr[i] = -1;
                }
            }
            int hoisted = mj_dom_licm(m, &dt, in_f, out_f, licm_ph_of_hdr);
            if (hoisted < 0) {
                return -1;
            }
            if (hoisted > 0) {
                any_changed = 1;
                cfg_changed = 1;
                if (mj_dom_build(m, &dt, MJ_DOM_F_FULL) <= 0) {
                    return 1;
                }
                nb = dt.nb;
                in_f = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomFacts));
                out_f = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJDomFacts));
                computed = _PyJitZone_Alloc(&m->zone, (size_t)nb);
                used_cross = _PyJitZone_Alloc(&m->zone, (size_t)nb);
                if (in_f == NULL || out_f == NULL || computed == NULL || used_cross == NULL) {
                    return 1;
                }
                memset(used_cross, 0, (size_t)nb);
                converged = mj_dom_run_cyclic_df(m, &dt, in_f, out_f, computed);
            }
        }
        if (converged) {
            for (uint32_t ri = 1; ri < dt.nrpo; ri++) {
                uint32_t bi = dt.rpo_order[ri];
                MJDomFacts tmp_out;
                int used_in = 0;
                MJTermKind old_term = m->blocks[bi].term;
                if (mj_dom_transfer_block(m, &m->blocks[bi], &in_f[bi],
                                          &tmp_out, 1, &used_in)) {
                    mj_compact_block_guards(&m->blocks[bi]);
                    mj_dce_block(&m->zone, &m->blocks[bi]);
                    any_changed = 1;
                    if (m->blocks[bi].term != old_term) {
                        cfg_changed = 1;
                    }
                    if (used_in) {
                        used_cross[bi] = 1;
                        any_cross = 1;
                    }
                }
                if ((m->blocks[bi].always_uncounted_slots & in_f[bi].slot_is_uncounted) != 0) {
                    used_cross[bi] = 1;
                    any_cross = 1;
                }
            }
        }
    }

    if (any_cross || licm_ph_of_hdr != NULL) {
        if (mj_dom_mark_no_ext_entries(m, &dt, in_f, used_cross,
                                       licm_ph_of_hdr, licm_ph_len)) {
            cfg_changed = 1;
        }
    }
    if (any_changed) {
        _PyMethodJit_Verify(m);
    }
    if (dt_out != NULL && dt_valid_out != NULL && !cfg_changed) {
        *dt_out = dt;
        *dt_valid_out = 1;
    }
    return any_changed;
}

/* ---- Stage 2: Frame-slot liveness, dominator virtual temps & dead-local moves */

#define MJ_REG_MAX_BLOCKS 16
#define MJ_REG_MAX_LOADS  8

typedef struct {
    uint32_t bid;
    int32_t ld_k[MJ_REG_MAX_LOADS];
    int nld;
    int32_t clr_k;
    int32_t close_k;
    int32_t close_ld_k;
} MJRegBlock;

typedef struct {
    uint32_t bid;
    uint16_t guard_idx;
} MJRegGuardExit;

typedef struct {
    MJMethod *m;
    const MJDomTree *dt;
    uint32_t orig_nb;
    uint32_t dom_bid;
    int temp_slot;
    uint8_t rkind;
    int16_t rslot;
    int64_t rconst;
    int const_pinned;
    int can_drop_store;
    int dom_can_host_gate;
    uint32_t gate_bids[4];
    int ngates;
    MJRegBlock blks[MJ_REG_MAX_BLOCKS];
    int nblks;
    MJRegGuardExit exits[MJ_MAX_GUARD_FIXUPS];
    int nexits;
    int32_t pre_guard_tgts[MJ_MAX_BLOCK_GUARDS];
    int npre_guards;
} MJDomRegCtx;

static int
mj_reg_find_block(const MJDomRegCtx *rc, uint32_t bid)
{
    for (int i = 0; i < rc->nblks; i++) {
        if (rc->blks[i].bid == bid) {
            return i;
        }
    }
    return -1;
}

static int
mj_reg_is_pre_guard_tgt(const MJDomRegCtx *rc, int32_t bid)
{
    for (int i = 0; i < rc->npre_guards; i++) {
        if (rc->pre_guard_tgts[i] == bid) {
            return 1;
        }
    }
    return 0;
}

static int
mj_reg_can_enter_block(const MJDomRegCtx *rc, int32_t bid)
{
    if (bid < 0 || (uint32_t)bid >= rc->orig_nb || (uint32_t)bid == rc->dom_bid) {
        return 0;
    }
    if (!mj_dom_dominates(rc->dt, rc->dom_bid, (uint32_t)bid)) {
        return 0;
    }
    if (mj_reg_is_pre_guard_tgt(rc, bid)) {
        return 0;
    }
    const MJBlock *b = &rc->m->blocks[bid];
    if (b->ir->nins == 0) {
        return 0;
    }
    if (b->has_body_gate) {
        if (!rc->dom_can_host_gate || b->py_word < 0) {
            return 0;
        }
        int found = 0;
        for (int gi = 0; gi < rc->ngates; gi++) {
            if (rc->gate_bids[gi] == (uint32_t)bid) {
                found = 1;
                break;
            }
        }
        if (!found && rc->ngates >= 4) {
            return 0;
        }
    }
    if (rc->dt->is_cold_rejoin[bid]) {
        return 0;
    }
    if (b->py_word >= 0) {
        if (!b->no_ext_entry && rc->dt->is_must_ext[bid]) {
            return 0;
        }
        if (rc->dt->loop_id_of_hdr != NULL &&
            rc->dt->loop_id_of_hdr[bid] >= 0) {
            return 0;
        }
    }
    return 1;
}

static int
mj_reg_add_block(MJDomRegCtx *rc, uint32_t bid)
{
    if (mj_reg_find_block(rc, bid) >= 0) {
        return 1;
    }
    if (rc->nblks >= MJ_REG_MAX_BLOCKS) {
        return 0;
    }
    if (rc->m->blocks[bid].has_body_gate) {
        int found = 0;
        for (int gi = 0; gi < rc->ngates; gi++) {
            if (rc->gate_bids[gi] == bid) {
                found = 1;
                break;
            }
        }
        if (!found) {
            if (rc->ngates >= 4) {
                return 0;
            }
            rc->gate_bids[rc->ngates++] = bid;
        }
    }
    rc->blks[rc->nblks++] = (MJRegBlock){
        .bid = bid,
        .nld = 0,
        .clr_k = -1,
        .close_k = -1,
        .close_ld_k = -1,
    };
    return 1;
}

static int
mj_reg_add_exit(MJDomRegCtx *rc, uint32_t bid, uint16_t g)
{
    for (int i = 0; i < rc->nexits; i++) {
        if (rc->exits[i].bid == bid && rc->exits[i].guard_idx == g) {
            return 1;
        }
    }
    if (rc->nexits >= MJ_MAX_GUARD_FIXUPS) {
        return 0;
    }
    rc->exits[rc->nexits++] = (MJRegGuardExit){bid, g};
    return 1;
}

static int
mj_reg_handle_guard(MJDomRegCtx *rc, uint32_t bid, uint16_t g)
{
    const MJBlock *b = &rc->m->blocks[bid];
    int32_t gt = b->guard_targets[g];
    if (mj_reg_can_enter_block(rc, gt)) {
        const MJBlock *gb = &rc->m->blocks[gt];
        if (gb->term == MJ_TERM_JUMP || gb->term == MJ_TERM_BRANCH) {
            return mj_reg_add_block(rc, (uint32_t)gt);
        }
    }
    return mj_reg_add_exit(rc, bid, g);
}

static int
mj_reg_ref_only_used_by(const MJBlock *b, _PyJitRef ref, uint32_t only_k);

int
_PyMethodJit_RefOnlyUsedBy(const MJBlock *b, _PyJitRef r, uint32_t only_k)
{
    return mj_reg_ref_only_used_by(b, r, only_k);
}

static int
mj_reg_ref_only_used_by(const MJBlock *b, _PyJitRef ref, uint32_t only_k)
{
    if (mj_ref_used_by_term(b, ref)) {
        return 0;
    }
    const _PyJitIR *ir = b->ir;
    for (uint32_t k = (uint32_t)ref + 1; k < ir->nins; k++) {
        if (k == only_k) {
            continue;
        }
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (a[i] == ref) {
                return 0;
            }
        }
    }
    return 1;
}

static int
mj_reg_scan_block(MJDomRegCtx *rc, int idx)
{
    MJRegBlock *rb = &rc->blks[idx];
    const MJBlock *b = &rc->m->blocks[rb->bid];
    const _PyJitIR *ir = b->ir;
    int allow_release = (rc->rkind == MJ_FIXUP_REMAT_CONST &&
                         rc->const_pinned && rc->can_drop_store);

    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (rb->clr_k >= 0) {
            if (ins->snap != _PyJIT_NO_SNAP) {
                break;
            }
            if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
                _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
                for (int li = 0; li < rb->nld; li++) {
                    if (v == (_PyJitRef)rb->ld_k[li]) {
                        rb->close_k = (int32_t)k;
                        rb->close_ld_k = rb->ld_k[li];
                        break;
                    }
                }
                break;
            }
            int sl = -1;
            if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
                if (sl == rc->temp_slot) {
                    break;
                }
                continue;
            }
            if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
                if (sl == rc->temp_slot) {
                    break;
                }
                continue;
            }
            if (_PyJitOp_IsBlockPrelude(ins->op) || _PyJit_Ops[ins->op].pure) {
                continue;
            }
            break;
        }

        int sl = -1;
        if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
            if (sl == rc->temp_slot) {
                if (rb->nld >= MJ_REG_MAX_LOADS) {
                    return 0;
                }
                rb->ld_k[rb->nld++] = (int32_t)k;
            }
            continue;
        }
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            if (sl == rc->temp_slot) {
                _PyJitRef val = _PyJitIR_Operands(ir, ins)[1];
                if (val < ir->nins && ir->ins[val].op == _PyJIT_OP_trace_Const &&
                    ir->ins[val].imm == 0) {
                    rb->clr_k = (int32_t)k;
                    continue;
                }
                return 0;
            }
            if (rc->rkind == MJ_FIXUP_REMAT_SLOT && sl == rc->rslot) {
                return 0;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_obj_AddressAt &&
            ins->field == _PyJIT_FIELD_Frame_slots) {
            if (ins->imm < 0 || ins->imm == rc->temp_slot ||
                (rc->rkind == MJ_FIXUP_REMAT_SLOT && ins->imm == rc->rslot)) {
                return 0;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close) {
            if (!allow_release) {
                return 0;
            }
            continue;
        }
        if (mj_ins_can_observe_frame_slots(ir, ins)) {
            const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
            if (!allow_release || info->frame_args || info->binds_args ||
                info->dead_frame) {
                return 0;
            }
        }
        if (_PyJitOp_MayRelease(ins->op) || mj_op_can_write_frame_slots(ins)) {
            if (!allow_release) {
                return 0;
            }
        }
        if (rc->rkind == MJ_FIXUP_INPLACE_DUP && mj_op_writes_non_frame_mem(ins)) {
            return 0;
        }
        if (ins->snap != _PyJIT_NO_SNAP) {
            if (!mj_reg_handle_guard(rc, rb->bid, ins->snap)) {
                return 0;
            }
        }
    }

    if (rb->clr_k >= 0) {
        uint32_t limit = (rb->close_k >= 0) ? (uint32_t)rb->close_k : (uint32_t)rb->clr_k;
        for (int li = 0; li < rb->nld; li++) {
            int32_t ck = (rb->ld_k[li] == rb->close_ld_k) ? rb->close_k : -1;
            if (!mj_dup_uses_borrowing(b, (_PyJitRef)rb->ld_k[li], limit, -1, ck, 0)) {
                return 0;
            }
        }
        if (rb->close_k < 0) {
            /* No explicit own.Close: valid iff facts prove temp_slot is
             * uncounted at clr_k (e.g. BothInlineInt guard passed in b). */
            if (rb->nld == 0 || b->nguards == 0) {
                return 0;
            }
            _PyJitFacts xfacts;
            if (_PyJitFacts_Build(&xfacts, ir) < 0) {
                return 0;
            }
            int proven = 0;
            for (int li = 0; li < rb->nld; li++) {
                if (_PyJitFacts_Uncounted(&xfacts, (_PyJitRef)rb->ld_k[li],
                                          (uint32_t)rb->clr_k)) {
                    proven = 1;
                    break;
                }
            }
            if (!proven) {
                return 0;
            }
        }
        return 1;
    }

    /* Block does not retire temp_slot: must keep propagating inside region */
    for (int li = 0; li < rb->nld; li++) {
        if (!mj_dup_uses_borrowing(b, (_PyJitRef)rb->ld_k[li], ir->nins, -1, -1, 0)) {
            return 0;
        }
    }
    if (b->term == MJ_TERM_JUMP) {
        return mj_reg_can_enter_block(rc, b->succ[0]) &&
               mj_reg_add_block(rc, (uint32_t)b->succ[0]);
    }
    if (b->term == MJ_TERM_BRANCH) {
        return mj_reg_can_enter_block(rc, b->succ[0]) &&
               mj_reg_can_enter_block(rc, b->succ[1]) &&
               mj_reg_add_block(rc, (uint32_t)b->succ[0]) &&
               mj_reg_add_block(rc, (uint32_t)b->succ[1]);
    }
    return 0;
}

static int
mj_reg_verify_pred_closure(const MJDomRegCtx *rc)
{
    const MJDomTree *dt = rc->dt;
    for (int i = 0; i < rc->nblks; i++) {
        uint32_t bid = rc->blks[i].bid;
        for (uint32_t pi = dt->pred_off[bid]; pi < dt->pred_off[bid + 1]; pi++) {
            uint32_t p = dt->pred_edges[pi];
            if (p == rc->dom_bid) {
                continue;
            }
            int pidx = mj_reg_find_block(rc, p);
            if (pidx < 0 || rc->blks[pidx].clr_k >= 0) {
                return 0;
            }
        }
    }
    return 1;
}

static int
mj_reg_commit(MJDomRegCtx *rc, uint32_t dup_k, uint32_t st_k, _PyJitRef src_ref,
              uint8_t *mod_blocks)
{
    MJMethod *m = rc->m;
    /* Apply cold guard fixups per exiting block */
    for (int ei = 0; ei < rc->nexits; ei++) {
        uint32_t ebid = rc->exits[ei].bid;
        int already = 0;
        for (int prev = 0; prev < ei; prev++) {
            if (rc->exits[prev].bid == ebid) {
                already = 1;
                break;
            }
        }
        if (already) {
            continue;
        }
        MJGuardFixupList fl = {.n = 0};
        uint8_t fk = rc->can_drop_store ? rc->rkind : MJ_FIXUP_INPLACE_DUP;
        for (int ej = ei; ej < rc->nexits; ej++) {
            if (rc->exits[ej].bid == ebid) {
                if (!mj_fixup_add(&fl, rc->exits[ej].guard_idx,
                                  (int16_t)rc->temp_slot, fk,
                                  rc->rslot, rc->rconst)) {
                    return -1;
                }
            }
        }
        if (mj_apply_guard_fixups(m, ebid, &fl) < 0) {
            return -1;
        }
    }

    MJBlock *dom = &m->blocks[rc->dom_bid];
    mj_replace_ref(dom, (_PyJitRef)dup_k, src_ref);
    mj_erase_ins(dom->ir, dup_k);
    if (rc->can_drop_store) {
        mj_erase_ins(dom->ir, st_k);
    }
    mod_blocks[rc->dom_bid] = 1;

    for (int gi = 0; gi < rc->ngates; gi++) {
        _PyMethodJit_HoistBodyGate(m, rc->gate_bids[gi], (int32_t)rc->dom_bid);
    }

    for (int i = 0; i < rc->nblks; i++) {
        const MJRegBlock *rb = &rc->blks[i];
        MJBlock *b = &m->blocks[rb->bid];
        _PyJitIR *ir = b->ir;
        if (b->py_word >= 0) {
            b->no_ext_entry = 1;
        }
        if (rb->close_k >= 0) {
            mj_erase_ins(ir, (uint32_t)rb->close_k);
        }
        if (rc->can_drop_store) {
            if (rb->clr_k >= 0) {
                mj_erase_ins(ir, (uint32_t)rb->clr_k);
            }
            for (int li = 0; li < rb->nld; li++) {
                int32_t lk = rb->ld_k[li];
                if (lk == rb->close_ld_k && rb->close_k >= 0 &&
                    mj_reg_ref_only_used_by(b, (_PyJitRef)lk, (uint32_t)rb->close_k)) {
                    mj_erase_ins(ir, (uint32_t)lk);
                }
                else if (rc->rkind == MJ_FIXUP_REMAT_CONST) {
                    ir->ins[lk] = (_PyJitIns){
                        .op = _PyJIT_OP_trace_Const,
                        .rep = _PyJIT_REP_WORD,
                        .nargs = 0,
                        .own = _PyJIT_OWN_NONE,
                        .keeper = _PyJIT_NO_REF,
                        .snap = _PyJIT_NO_SNAP,
                        .imm = rc->rconst,
                    };
                }
                else if (rc->rkind == MJ_FIXUP_REMAT_SLOT) {
                    ir->ins[lk].imm = (int64_t)rc->rslot;
                }
            }
        }
        mod_blocks[rb->bid] = 1;
    }
    return 1;
}

static int
mj_try_elide_dom_region_dup(MJMethod *m, const MJDomTree *dt, uint32_t orig_nb,
                            uint32_t bi, uint32_t dup_k, int nfixed,
                            uint8_t *mod_blocks)
{
    MJBlock *p = &m->blocks[bi];
    _PyJitIR *pir = p->ir;
    _PyJitRef s = _PyJitIR_Operands(pir, &pir->ins[dup_k])[0];
    if (s >= dup_k || pir->ins[s].rep != _PyJIT_REP_WORD) {
        return 0;
    }
    int32_t st_k = -1;
    int temp_slot = -1;
    for (uint32_t k = dup_k + 1; k < pir->nins; k++) {
        int sl = -1;
        if (mj_is_cur_frame_slot_store(pir, &pir->ins[k], &sl) &&
            _PyJitIR_Operands(pir, &pir->ins[k])[1] == (_PyJitRef)dup_k &&
            sl >= nfixed && sl < MJ_DOM_MAX_SLOTS) {
            st_k = (int32_t)k;
            temp_slot = sl;
            break;
        }
    }
    if (st_k < 0) {
        return 0;
    }
    uint16_t pre_g[4];
    if (mj_collect_guards_in_range(pir, dup_k, (uint32_t)st_k, pre_g, 4) != 0) {
        return 0;
    }
    int is_cases = (p->term == MJ_TERM_CASES);
    if (!mj_dup_uses_borrowing(p, (_PyJitRef)dup_k, pir->nins, st_k, -1, is_cases)) {
        return 0;
    }
    for (uint32_t k = (uint32_t)st_k + 1; k < pir->nins; k++) {
        const _PyJitIns *ins = &pir->ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(pir, ins, &sl) ||
            mj_is_cur_frame_slot_load(pir, ins, &sl)) {
            if (sl == temp_slot) {
                return 0;
            }
            continue;
        }
        if (mj_ins_can_observe_frame_slots(pir, ins) || _PyJitOp_MayRelease(ins->op)) {
            return 0;
        }
    }

    uint8_t rkind = 0;
    int16_t rslot = -1;
    int64_t rconst = 0;
    if (!mj_source_holds(pir, s, dup_k, pir->nins, temp_slot,
                         &rkind, &rslot, &rconst)) {
        return 0;
    }
    int const_pinned = (rkind == MJ_FIXUP_REMAT_CONST &&
                        mj_const_pinned_by_code(m->code, rconst));
    int can_drop_store = (rkind != MJ_FIXUP_INPLACE_DUP) &&
                         mj_slot_zero_before(pir, temp_slot, (uint32_t)st_k);

    if (is_cases) {
        const _PyJitOpInfo *ci = &_PyJit_Ops[p->u.cases.call_op];
        if (ci->frame_args || ci->binds_args || ci->dead_frame) {
            return 0;
        }
        int cmr = (_PyJitOp_MayRelease(p->u.cases.call_op) ||
                   _PyJitOp_WritesField(p->u.cases.call_op, _PyJIT_FIELD_Frame_slots));
        if (cmr && !(rkind == MJ_FIXUP_REMAT_CONST && const_pinned && can_drop_store)) {
            return 0;
        }
    }
    else if (p->term != MJ_TERM_JUMP && p->term != MJ_TERM_BRANCH) {
        return 0;
    }

    MJDomRegCtx rc;
    memset(&rc, 0, sizeof(rc));
    rc.m = m;
    rc.dt = dt;
    rc.orig_nb = orig_nb;
    rc.dom_bid = bi;
    rc.temp_slot = temp_slot;
    rc.rkind = rkind;
    rc.rslot = rslot;
    rc.rconst = rconst;
    rc.const_pinned = const_pinned;
    rc.can_drop_store = can_drop_store;
    int allow_rel = (rkind == MJ_FIXUP_REMAT_CONST && const_pinned && can_drop_store);
    int host_ok = (!allow_rel && p->py_word >= 0 && !p->is_cold);
    if (host_ok && is_cases &&
        (_PyJitOp_MayRelease(p->u.cases.call_op) || p->u.cases.drain_after)) {
        host_ok = 0;
    }
    for (uint32_t k = 0; host_ok && k <= (uint32_t)st_k; k++) {
        if (_PyJitOp_MayRelease(pir->ins[k].op)) {
            host_ok = 0;
        }
    }
    rc.dom_can_host_gate = host_ok;

    for (uint32_t k = 0; k <= (uint32_t)st_k; k++) {
        if (pir->ins[k].snap != _PyJIT_NO_SNAP &&
            rc.npre_guards < MJ_MAX_BLOCK_GUARDS) {
            rc.pre_guard_tgts[rc.npre_guards++] = p->guard_targets[pir->ins[k].snap];
        }
    }

    int32_t succs[MJ_MAX_CASES];
    int ns = 0;
    _PyMethodJit_BlockSuccs(p, succs, &ns);
    if (ns == 0) {
        return 0;
    }
    for (int i = 0; i < ns; i++) {
        if (!mj_reg_can_enter_block(&rc, succs[i]) ||
            !mj_reg_add_block(&rc, (uint32_t)succs[i])) {
            return 0;
        }
    }
    for (uint32_t k = (uint32_t)st_k + 1; k < pir->nins; k++) {
        if (pir->ins[k].snap != _PyJIT_NO_SNAP) {
            if (!mj_reg_handle_guard(&rc, bi, pir->ins[k].snap)) {
                return 0;
            }
        }
    }

    for (int idx = 0; idx < rc.nblks; idx++) {
        if (!mj_reg_scan_block(&rc, idx)) {
            return 0;
        }
    }
    if (!mj_reg_verify_pred_closure(&rc)) {
        return 0;
    }
    return mj_reg_commit(&rc, dup_k, (uint32_t)st_k, s, mod_blocks);
}

static int
mj_elide_dom_region_temps(MJMethod *m, int nfixed, MJDomTree *reuse_dt)
{
    uint32_t orig_nb = m->nblocks;
    MJDomTree local_dt;
    MJDomTree *dt = reuse_dt;
    if (dt != NULL) {
        if (dt->idom[dt->root] < 0) {
            mj_dom_compute_idom(dt);
        }
    }
    else {
        if (mj_dom_build(m, &local_dt, MJ_DOM_F_IDOM) <= 0) {
            return 0;
        }
        dt = &local_dt;
    }
    uint8_t *mod_blocks = _PyJitZone_Alloc(&m->zone, (size_t)orig_nb);
    if (mod_blocks == NULL) {
        return 0;
    }
    memset(mod_blocks, 0, (size_t)orig_nb);

    int changed = 0;
    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        if (!dt->reach[bi] || m->blocks[bi].is_cold) {
            continue;
        }
        _PyJitIR *ir = m->blocks[bi].ir;
        for (int32_t k = (int32_t)ir->nins - 1; k >= 0; k--) {
            if (ir->ins[k].op != _PyJIT_OP_own_Dup || ir->ins[k].nargs != 1) {
                continue;
            }
            int res = mj_try_elide_dom_region_dup(m, dt, orig_nb, bi,
                                                  (uint32_t)k, nfixed, mod_blocks);
            if (res < 0) {
                return -1;
            }
            if (res > 0) {
                changed = 1;
            }
        }
    }
    if (changed) {
        /* Re-run block-local fact/uncounted RC cleanup on modified blocks
         * (e.g. virtualizing temp #6 -> local #2 unlocks uncounted own.Close(#2)). */
        MJDomFacts empty_f = {0};
        for (uint32_t bi = 0; bi < orig_nb; bi++) {
            if (!mod_blocks[bi]) {
                continue;
            }
            MJBlock *b = &m->blocks[bi];
            MJDomFacts tmp_out;
            if (mj_dom_transfer_block(m, b, &empty_f, &tmp_out, 1, NULL)) {
                mj_compact_block_guards(b);
            }
            mj_dce_block(&m->zone, b);
        }
    }
    return changed;
}

static int
mj_is_close_only_slot_load(const MJBlock *b, uint32_t ld_k, int32_t *out_close_k)
{
    const _PyJitIR *ir = b->ir;
    if (mj_ref_used_by_term(b, (_PyJitRef)ld_k)) {
        return 0;
    }
    int32_t ck = -1;
    for (uint32_t k = ld_k + 1; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (a[i] != (_PyJitRef)ld_k) {
                continue;
            }
            if (ins->op == _PyJIT_OP_own_Close && i == 0 && ck < 0) {
                ck = (int32_t)k;
            }
            else {
                return 0;
            }
        }
    }
    if (ck < 0) {
        return 0;
    }
    *out_close_k = ck;
    return 1;
}

/* Precompute per-block (gen, kill) bitvectors once, then iterate only over
 * 64-bit masks so whole-method liveness is O(N_ins + iters * N_blocks). */
static void
mj_compute_frame_liveness(MJMethod *m, const uint8_t *reach, int nfixed,
                          uint64_t *live_val_in, uint64_t *live_val_out)
{
    uint32_t nb = m->nblocks;
    uint64_t local_mask = (nfixed >= MJ_DOM_MAX_SLOTS) ? ~0ULL
                        : (nfixed <= 0 ? 0ULL : ((1ULL << nfixed) - 1ULL));
    uint64_t *blk_gen = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint64_t));
    uint64_t *blk_kill = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint64_t));
    if (blk_gen == NULL || blk_kill == NULL) {
        for (uint32_t bi = 0; bi < nb; bi++) {
            live_val_in[bi] = ~0ULL;
            live_val_out[bi] = ~0ULL;
        }
        return;
    }

    for (uint32_t bi = 0; bi < nb; bi++) {
        live_val_in[bi] = 0;
        live_val_out[bi] = 0;
        if (!reach[bi]) {
            blk_gen[bi] = 0;
            blk_kill[bi] = 0;
            continue;
        }
        const MJBlock *b = &m->blocks[bi];
        if (b->has_body_gate) {
            blk_gen[bi] = ~0ULL;
            blk_kill[bi] = 0;
            live_val_in[bi] = ~0ULL;
            continue;
        }
        uint64_t gen = 0, kill = 0;
        const _PyJitIR *ir = b->ir;
        for (int32_t k = (int32_t)ir->nins - 1; k >= 0; k--) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->snap != _PyJIT_NO_SNAP) {
                /* Conservative at guard points: guard targets are cold exits
                 * that materialize/deopt all slots. */
                gen = ~0ULL;
                kill = 0;
            }
            int sl = -1;
            if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
                if (sl < MJ_DOM_MAX_SLOTS) {
                    uint64_t bit = 1ULL << sl;
                    gen &= ~bit;
                    kill |= bit;
                }
                continue;
            }
            if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
                if (sl < MJ_DOM_MAX_SLOTS) {
                    int32_t dummy_ck = -1;
                    if (!mj_is_close_only_slot_load(b, (uint32_t)k, &dummy_ck)) {
                        gen |= (1ULL << sl);
                    }
                }
                continue;
            }
            if (ins->op == _PyJIT_OP_obj_AddressAt &&
                ins->field == _PyJIT_FIELD_Frame_slots) {
                if (ins->imm >= 0 && ins->imm < MJ_DOM_MAX_SLOTS) {
                    gen |= (1ULL << ins->imm);
                }
                else {
                    gen = ~0ULL;
                    kill = 0;
                }
                continue;
            }
            if (ins->op == _PyJIT_OP_own_Close) {
                if ((ins->imm & _PyJIT_CLOSE_NODRAIN) == 0) {
                    gen |= local_mask;
                }
                continue;
            }
            if (mj_ins_can_observe_frame_slots(ir, ins)) {
                const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
                if (info->frame_args || info->binds_args || info->dead_frame) {
                    gen = ~0ULL;
                    kill = 0;
                }
                else {
                    gen |= local_mask;
                }
            }
        }
        blk_gen[bi] = gen;
        blk_kill[bi] = kill;
        live_val_in[bi] = gen;
    }

    for (int iter = 0; iter < 16; iter++) {
        int changed = 0;
        for (int32_t bi = (int32_t)nb - 1; bi >= 0; bi--) {
            if (!reach[bi]) {
                continue;
            }
            const MJBlock *b = &m->blocks[bi];
            uint64_t out = 0;
            if (b->term == MJ_TERM_JUMP || b->term == MJ_TERM_BRANCH) {
                int32_t succs[MJ_MAX_CASES];
                int ns = 0;
                _PyMethodJit_BlockSuccs(b, succs, &ns);
                for (int i = 0; i < ns; i++) {
                    out |= live_val_in[succs[i]];
                }
            }
            else if (b->term == MJ_TERM_CASES) {
                int32_t succs[MJ_MAX_CASES];
                int ns = 0;
                _PyMethodJit_BlockSuccs(b, succs, &ns);
                for (int i = 0; i < ns; i++) {
                    out |= live_val_in[succs[i]];
                }
                const _PyJitOpInfo *ci = &_PyJit_Ops[b->u.cases.call_op];
                if (ci->frame_args || ci->binds_args || ci->dead_frame) {
                    out = ~0ULL;
                }
                else if (b->u.cases.drain_after ||
                         mj_call_may_write_slots(b->u.cases.call_op)) {
                    out |= local_mask;
                }
            }
            else {
                out = ~0ULL;
            }
            live_val_out[bi] = out;
            uint64_t in = blk_gen[bi] | (out & ~blk_kill[bi]);
            if (in != live_val_in[bi]) {
                live_val_in[bi] = in;
                changed = 1;
            }
        }
        if (!changed) {
            break;
        }
    }
}

/* Convert own.Dup(Load(loc)) on a dead local into an ownership move:
 * Case A: intra-block overwrite (dup(Load(loc)) ... old=Load(loc); Store(loc,v); Close(old))
 * Case B: dead-value local across block exit (Store(loc, 0) + ownership transfer). */
static int
mj_elide_dead_local_moves(MJMethod *m, const uint8_t *reach, int nfixed)
{
    uint32_t nb = m->nblocks;
    if (nfixed <= 0) {
        return 0;
    }
    int max_loc = nfixed < MJ_DOM_MAX_SLOTS ? nfixed : MJ_DOM_MAX_SLOTS;
    uint64_t *live_in = NULL;
    uint64_t *live_out = NULL;
    int liveness_ready = 0;

    int changed = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!reach[bi] || m->blocks[bi].is_cold) {
            continue;
        }
        MJBlock *b = &m->blocks[bi];
        _PyJitIR *ir = b->ir;
        uint32_t orig_nins = ir->nins;
        MJGuardFixupList fl = {.n = 0};
        uint64_t moved_locs = 0;
        for (uint32_t dup_k = 0; dup_k < orig_nins; dup_k++) {
            if (ir->ins[dup_k].op != _PyJIT_OP_own_Dup || ir->ins[dup_k].nargs != 1) {
                continue;
            }
            _PyJitRef ld_k = _PyJitIR_Operands(ir, &ir->ins[dup_k])[0];
            int loc = -1;
            if (ld_k >= dup_k || !mj_is_cur_frame_slot_load(ir, &ir->ins[ld_k], &loc) ||
                loc < 0 || loc >= max_loc || (moved_locs & (1ULL << loc))) {
                continue;
            }
            int pre_ok = 1;
            for (uint32_t j = (uint32_t)ld_k + 1; j < dup_k; j++) {
                const _PyJitIns *ins = &ir->ins[j];
                int sl = -1;
                if (ins->snap != _PyJIT_NO_SNAP || _PyJitOp_MayRelease(ins->op) ||
                    (mj_is_cur_frame_slot_store(ir, ins, &sl) && sl == loc) ||
                    (ins->op == _PyJIT_OP_obj_AddressAt &&
                     ins->field == _PyJIT_FIELD_Frame_slots &&
                     (ins->imm < 0 || ins->imm == loc)) ||
                    mj_op_can_write_frame_slots(ins)) {
                    pre_ok = 0;
                    break;
                }
            }
            if (!pre_ok) {
                continue;
            }

            /* Case A: intra-block overwrite+close of loc (guards before ovw_k
             * are handled via cold MJ_FIXUP_INPLACE_DUP on loc). */
            int32_t old_k = -1, ovw_k = -1, close_k = -1;
            int tail_clean = 1;
            uint16_t tail_guards[MJ_MAX_GUARD_FIXUPS];
            int ntail_guards = 0;
            for (uint32_t k = dup_k + 1; k < ir->nins; k++) {
                const _PyJitIns *ins = &ir->ins[k];
                if (ins->snap != _PyJIT_NO_SNAP) {
                    if (ovw_k >= 0 || ntail_guards >= MJ_MAX_GUARD_FIXUPS) {
                        tail_clean = 0;
                        break;
                    }
                    tail_guards[ntail_guards++] = ins->snap;
                }
                int sl = -1;
                if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
                    if (sl == loc) {
                        int32_t ck = -1;
                        if (old_k < 0 && ovw_k < 0 &&
                            mj_is_close_only_slot_load(b, k, &ck)) {
                            old_k = (int32_t)k;
                            close_k = ck;
                        }
                        else {
                            tail_clean = 0;
                            break;
                        }
                    }
                    continue;
                }
                if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
                    if (sl == loc) {
                        if (ovw_k < 0 && old_k >= 0 &&
                            _PyJitIR_Operands(ir, ins)[1] != (_PyJitRef)old_k) {
                            ovw_k = (int32_t)k;
                        }
                        else {
                            tail_clean = 0;
                            break;
                        }
                    }
                    continue;
                }
                if (ins->op == _PyJIT_OP_own_Close && (int32_t)k == close_k &&
                    ovw_k >= 0) {
                    break;
                }
                if (ins->op == _PyJIT_OP_obj_AddressAt &&
                    ins->field == _PyJIT_FIELD_Frame_slots &&
                    (ins->imm < 0 || ins->imm == loc)) {
                    tail_clean = 0;
                    break;
                }
                if (_PyJitOp_MayRelease(ins->op) ||
                    mj_ins_can_observe_frame_slots(ir, ins)) {
                    tail_clean = 0;
                    break;
                }
            }
            if (tail_clean && old_k >= 0 && ovw_k >= 0 && close_k > ovw_k &&
                fl.n + ntail_guards <= MJ_MAX_GUARD_FIXUPS) {
                for (int gi = 0; gi < ntail_guards; gi++) {
                    mj_fixup_add(&fl, tail_guards[gi], (int16_t)loc,
                                 MJ_FIXUP_INPLACE_DUP, -1, 0);
                }
                mj_replace_ref(b, (_PyJitRef)dup_k, ld_k);
                mj_erase_ins(ir, dup_k);
                mj_erase_ins(ir, (uint32_t)old_k);
                mj_erase_ins(ir, (uint32_t)close_k);
                moved_locs |= (1ULL << loc);
                changed = 1;
                continue;
            }

            /* Case B: loc's value is completely dead after block exit (guards
             * in tail are handled via cold MJ_FIXUP_INPLACE_DUP on loc). */
            if (tail_clean && old_k < 0 && ovw_k < 0 &&
                fl.n + ntail_guards <= MJ_MAX_GUARD_FIXUPS &&
                (b->term == MJ_TERM_JUMP || b->term == MJ_TERM_BRANCH)) {
                if (!liveness_ready) {
                    liveness_ready = 1;
                    live_in = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint64_t));
                    live_out = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint64_t));
                    if (live_in != NULL && live_out != NULL) {
                        mj_compute_frame_liveness(m, reach, nfixed, live_in, live_out);
                    }
                }
                if (live_out == NULL || (live_out[bi] & (1ULL << loc))) {
                    continue;
                }
                _PyJitRef frame_ref = _PyJitIR_Operands(ir, &ir->ins[ld_k])[0];
                _PyJitIns zins = {
                    .op = _PyJIT_OP_trace_Const,
                    .rep = _PyJIT_REP_WORD,
                    .nargs = 0,
                    .own = _PyJIT_OWN_NONE,
                    .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP,
                    .imm = 0,
                };
                _PyJitRef dummy = 0;
                _PyJitRef zref = _PyJitIR_Emit(ir, &zins, &dummy);
                if (zref == _PyJIT_NO_REF || ir->error) {
                    return -1;
                }
                _PyJitRef sargs[2] = {frame_ref, zref};
                _PyJitIns sins = {
                    .op = _PyJIT_OP_obj_InitField,
                    .rep = _PyJIT_REP_NONE,
                    .nargs = 2,
                    .own = _PyJIT_OWN_NONE,
                    .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP,
                    .field = _PyJIT_FIELD_Frame_slots,
                    .imm = (int64_t)loc,
                };
                if (_PyJitIR_Emit(ir, &sins, sargs) == _PyJIT_NO_REF || ir->error) {
                    return -1;
                }
                for (int gi = 0; gi < ntail_guards; gi++) {
                    mj_fixup_add(&fl, tail_guards[gi], (int16_t)loc,
                                 MJ_FIXUP_INPLACE_DUP, -1, 0);
                }
                mj_replace_ref(b, (_PyJitRef)dup_k, ld_k);
                mj_erase_ins(ir, dup_k);
                moved_locs |= (1ULL << loc);
                changed = 1;
            }
        }
        if (fl.n > 0) {
            if (mj_apply_guard_fixups(m, bi, &fl) < 0) {
                return -1;
            }
        }
    }
    return changed;
}

/* ---- Whole-method CFG/IR optimization entry point ---------------------- */

static int
mj_has_any_hot_dup(const MJMethod *m, const uint8_t *reach, int nfixed,
                   int *out_has_temp_dup)
{
    int any = 0;
    int has_temp = 0;
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        if (!reach[bi] || m->blocks[bi].is_cold) {
            continue;
        }
        const _PyJitIR *ir = m->blocks[bi].ir;
        for (uint32_t k = 0; k < ir->nins; k++) {
            if (ir->ins[k].op == _PyJIT_OP_own_Dup) {
                any = 1;
                if (!has_temp) {
                    for (uint32_t j = k + 1; j < ir->nins; j++) {
                        int sl = -1;
                        if (mj_is_cur_frame_slot_store(ir, &ir->ins[j], &sl) &&
                            _PyJitIR_Operands(ir, &ir->ins[j])[1] == (_PyJitRef)k &&
                            sl >= nfixed && sl < MJ_DOM_MAX_SLOTS) {
                            has_temp = 1;
                            break;
                        }
                    }
                }
            }
        }
    }
    if (out_has_temp_dup != NULL) {
        *out_has_temp_dup = has_temp;
    }
    return any;
}

static uint8_t *
mj_alloc_reach(MJMethod *m)
{
    uint8_t *reach = _PyJitZone_Alloc(&m->zone, (size_t)m->nblocks);
    uint32_t *bfs_q = _PyJitZone_Alloc(&m->zone, (size_t)m->nblocks * sizeof(uint32_t));
    if (reach == NULL || bfs_q == NULL) {
        return NULL;
    }
    _PyMethodJit_ComputeReachability(m, reach, bfs_q);
    return reach;
}

static int
mj_opt_stage2_temps_and_moves(MJMethod *m, MJDomTree *shared_dt,
                              int *out_reg_changed, int *out_move_changed)
{
    if (m->code == NULL || m->nblocks < 2) {
        return 0;
    }
    uint8_t *reach = (shared_dt != NULL) ? shared_dt->reach : mj_alloc_reach(m);
    if (reach == NULL) {
        return 0;
    }
    int nfixed = _PyCode_IRFixed(m->code);
    int has_temp_dup = 0;
    if (!mj_has_any_hot_dup(m, reach, nfixed, &has_temp_dup)) {
        return 0;
    }
    if (has_temp_dup) {
        int reg_changed = mj_elide_dom_region_temps(m, nfixed, shared_dt);
        if (reg_changed < 0) {
            return -1;
        }
        *out_reg_changed = reg_changed;
        if (reg_changed) {
            reach = mj_alloc_reach(m);
        }
    }
    if (reach != NULL && mj_has_any_hot_dup(m, reach, nfixed, NULL)) {
        int move_changed = mj_elide_dead_local_moves(m, reach, nfixed);
        if (move_changed < 0) {
            return -1;
        }
        *out_move_changed = move_changed;
    }
    return 0;
}

/* Forward intra-block Frame.slots loads past own.Close:
 *   - Temp slots (>= nfixed) survive ALL own.Close ops (Python __del__ / f_locals
 *     cannot read or mutate temp slots).
 *   - Local slots (< nfixed) survive own.Close #NODRAIN (and leaf/uncounted closes
 *     upgraded to NODRAIN or erased by mj_dom_optimize).
 * Eliminates immediate store-then-own.Close-then-reload sequences. */
static int
mj_forward_block_frame_slots(MJBlock *b, uint64_t lmask_lo, uint64_t lmask_hi)
{
    _PyJitIR *ir = b->ir;
    uint32_t nins = ir->nins;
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
            _PyJitRef val = _PyJitIR_Operands(ir, ins)[1];
            if (val < k && ir->ins[val].rep == _PyJIT_REP_WORD) {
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
                if (prev < k && ir->ins[prev].rep == _PyJIT_REP_WORD) {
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
                    _PyTRACE_FACTS_UNCOUNTED) {
                    mj_erase_ins(ir, k);
                    changed = 1;
                    continue;
                }
            }
            if ((ins->imm & _PyJIT_CLOSE_NODRAIN) == 0) {
                known[0] &= ~lmask_lo;
                known[1] &= ~lmask_hi;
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
        if (mj_op_can_write_frame_slots(ins)) {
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
mj_forward_frame_slots(MJMethod *m, const uint8_t *reach)
{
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
        if (mj_forward_block_frame_slots(&m->blocks[bi], lmask_lo, lmask_hi)) {
            any = 1;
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
        _PyJitRef na[4];
        for (int i = 0; i < ins->nargs && i < 4; i++) {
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
    mj_dce_block(&m->zone, step);
    return 1;
}

/* Eliminate redundant val.TagIndex re-tagging in ForIter.List / ForIter.Tuple
 * step blocks: since B_hdr proved 0 <= untag(tword) < size < 2^47,
 * TagIndex(untag(tword) + 1) == tword + 1 with zero bit-tag overflow. */
static int
mj_opt_foriter_indices(MJMethod *m, const MJDomTree *dt)
{
    uint32_t nb = m->nblocks;
    if (nb < 2 || m->max_tpl_slots >= MJ_EBB_MAX_TPL) {
        return 0;
    }
    uint32_t pc_s[256];
    uint32_t *pred_cnt = nb <= 256 ? pc_s
        : _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    if (pred_cnt == NULL) {
        return 0;
    }
    memset(pred_cnt, 0, (size_t)nb * sizeof(uint32_t));
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (dt != NULL && !dt->reach[bi]) {
            continue;
        }
        const MJBlock *b = &m->blocks[bi];
        int32_t succs[MJ_MAX_CASES];
        int ns = 0;
        _PyMethodJit_BlockSuccs(b, succs, &ns);
        for (int i = 0; i < ns; i++) {
            if (succs[i] >= 0 && (uint32_t)succs[i] < nb) {
                pred_cnt[succs[i]]++;
            }
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            int32_t gt = b->guard_targets[g];
            if (gt >= 0 && (uint32_t)gt < nb) {
                pred_cnt[gt]++;
            }
        }
    }

    int any = 0;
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
            step->py_word >= 0 || pred_cnt[s0] != 1) {
            continue;
        }
        const _PyJitIR *hir = hdr->ir;
        _PyJitRef cond = hdr->u.branch.cond;
        if (cond >= hir->nins || hir->ins[cond].op != _PyJIT_OP_arith_LtU ||
            hir->ins[cond].nargs != 2) {
            continue;
        }
        const _PyJitRef *ca = _PyJitIR_Operands(hir, &hir->ins[cond]);
        _PyJitRef untag_r = ca[0], len_r = ca[1];
        if (untag_r >= hir->nins || len_r >= hir->nins ||
            hir->ins[untag_r].op != _PyJIT_OP_val_UntagIndex ||
            hir->ins[untag_r].nargs != 1 ||
            hir->ins[len_r].op != _PyJIT_OP_obj_LoadField ||
            (hir->ins[len_r].field != _PyJIT_FIELD_List_size &&
             hir->ins[len_r].field != _PyJIT_FIELD_Tuple_size)) {
            continue;
        }
        _PyJitRef tword_r = _PyJitIR_Operands(hir, &hir->ins[untag_r])[0];
        int idx_slot = -1;
        if (tword_r >= untag_r ||
            !mj_is_cur_frame_slot_load(hir, &hir->ins[tword_r], &idx_slot)) {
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
            any = 1;
        }
    }
    return any;
}

static void
mj_scan_tuple_ops(const MJMethod *m, int *out_has_pea, int *out_has_alloc,
                  int *out_has_track)
{
    int hp = 0, ha = 0, ht = 0;
    for (uint32_t bi = 0; bi < m->nblocks && !(hp && ha && ht); bi++) {
        const MJBlock *b = &m->blocks[bi];
        if (b->is_cold) {
            continue;
        }
        if (!ha && b->term == MJ_TERM_CASES &&
            b->u.cases.call_op == _PyJIT_OP_obj_AllocTuple) {
            ha = 1;
            hp = 1;
        }
        else if (!hp && b->term == MJ_TERM_ALLOC_INIT) {
            hp = 1;
        }
        else if (!hp && b->term == MJ_TERM_CASES &&
                 b->u.cases.call_op == _PyJIT_OP_obj_BuildList) {
            hp = 1;
        }
        else if (!hp && (b->term == MJ_TERM_BRANCH || b->term == MJ_TERM_JUMP) &&
                 b->nguards >= 2) {
            for (uint16_t g = 0; g < b->nguards; g++) {
                int32_t gt = b->guard_targets[g];
                if (gt >= 0 && m->blocks[gt].is_cold &&
                    m->blocks[gt].term == MJ_TERM_CASES &&
                    m->blocks[gt].u.cases.call_op == _PyJIT_OP_obj_BuildList) {
                    hp = 1;
                    break;
                }
            }
        }
        if (!ht) {
            const _PyJitIR *ir = b->ir;
            for (uint32_t k = 0; k < ir->nins; k++) {
                if (ir->ins[k].op == _PyJIT_OP_obj_TupleTrack) {
                    ht = 1;
                    break;
                }
            }
        }
    }
    *out_has_pea = hp;
    *out_has_alloc = ha;
    *out_has_track = ht;
}

int
_PyMethodJit_OptimizeCFG(MJMethod *m)
{
    _PyMethodJit_ThreadAndDedupCFG(m);
    int folded = mj_fold_const_tpl_jumps(m);
    int rc_elided = mj_elide_rc(m);
    if (rc_elided < 0) {
        return -1;
    }
    MJDomTree shared_dt;
    int dt_valid = 0;
    int dom_opt = mj_dom_optimize(m, &shared_dt, &dt_valid);
    if (dom_opt < 0) {
        return -1;
    }
    int foriter_opt = mj_opt_foriter_indices(m, dt_valid ? &shared_dt : NULL);
    if (foriter_opt < 0) {
        return -1;
    }

    int has_pea_cand = 0, has_alloc_tuple = 0, has_tuple_track = 0;
    mj_scan_tuple_ops(m, &has_pea_cand, &has_alloc_tuple, &has_tuple_track);
    int pea_changed = 0;
    if (has_pea_cand) {
        if (dt_valid && shared_dt.idom[shared_dt.root] < 0) {
            mj_dom_compute_idom(&shared_dt);
        }
        pea_changed = _PyMethodJit_SinkNonEscapingTuples(
            m, dt_valid ? &shared_dt : NULL);
        if (pea_changed < 0) {
            return -1;
        }
        if (pea_changed) {
            dt_valid = 0;
        }
    }

    int tuple_lowered = 0;
    if (has_alloc_tuple || has_tuple_track) {
        tuple_lowered = _PyMethodJit_LowerInlineTupleOps(m);
        if (tuple_lowered < 0) {
            return -1;
        }
        if (tuple_lowered) {
            dt_valid = 0;
        }
    }

    /* Stage 2: Dominator-scoped multi-block virtual temps & dead-local moves */
    int reg_changed = 0;
    int move_changed = 0;
    if (mj_opt_stage2_temps_and_moves(m, dt_valid ? &shared_dt : NULL,
                                      &reg_changed, &move_changed) < 0) {
        return -1;
    }
    int fwd_changed = mj_forward_frame_slots(
        m, (dt_valid && !reg_changed && !move_changed) ? shared_dt.reach : NULL);
    if (folded || rc_elided || dom_opt || foriter_opt || fwd_changed ||
        pea_changed || tuple_lowered || reg_changed || move_changed) {
        _PyMethodJit_ThreadAndDedupCFG(m);
        _PyMethodJit_Verify(m);
    }
    /* CFG is already threaded and deduped; codegen only needs a second
     * tpl-liveness pass if mj_prune_dead_tpl_jump_blocks removes a block. */
    return 0;
}

/* Populate natural loop_depth and innermost loop_id on every hot MJBlock
 * using MJDomTree so codegen can score loop locals and enable write-back. */
void
_PyMethodJit_AnnotateLoops(MJMethod *m)
{
    uint32_t nb = m->nblocks;
    for (uint32_t bi = 0; bi < nb; bi++) {
        m->blocks[bi].loop_depth = 0;
        m->blocks[bi].loop_id = -1;
    }
    MJDomTree dt;
    if (mj_dom_build(m, &dt, MJ_DOM_F_LOOPS) <= 0 || dt.nloops == 0) {
        return;
    }
    uint32_t wk_s[256];
    uint8_t in_s[256];
    uint32_t *wk = nb <= 256 ? wk_s : _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    uint8_t *in_this = nb <= 256 ? in_s : _PyJitZone_Alloc(&m->zone, (size_t)nb);
    if (wk == NULL || in_this == NULL) {
        return;
    }
    memset(in_this, 0, (size_t)nb);
    /* Compute membership for each natural loop header independently so nested
     * loops increment loop_depth accurately and innermost loop_id wins. */
    for (uint32_t ri = 1; ri < dt.nrpo; ri++) {
        uint32_t h = dt.rpo_order[ri];
        int16_t lid = dt.loop_id_of_hdr[h];
        if (lid < 0) {
            continue;
        }
        in_this[h] = 1;
        uint32_t qh = 0, qt = 0;
        for (uint32_t pi = dt.pred_off[h]; pi < dt.pred_off[h + 1]; pi++) {
            uint32_t p = dt.pred_edges[pi];
            if (p < nb && !in_this[p] && mj_dom_dominates(&dt, h, p)) {
                in_this[p] = 1;
                wk[qt++] = p;
            }
        }
        while (qh < qt) {
            uint32_t x = wk[qh++];
            for (uint32_t pi = dt.pred_off[x]; pi < dt.pred_off[x + 1]; pi++) {
                uint32_t p = dt.pred_edges[pi];
                if (p < nb && !in_this[p] && mj_dom_dominates(&dt, h, p)) {
                    in_this[p] = 1;
                    wk[qt++] = p;
                }
            }
        }
        /* Visiting headers in RPO guarantees outer headers come before inner
         * headers, so overwriting loop_id assigns the innermost natural loop. */
        if (!m->blocks[h].is_cold) {
            if (m->blocks[h].loop_depth < 255) {
                m->blocks[h].loop_depth++;
            }
            m->blocks[h].loop_id = lid;
        }
        in_this[h] = 0;
        for (uint32_t qi = 0; qi < qt; qi++) {
            uint32_t bi = wk[qi];
            in_this[bi] = 0;
            if (!m->blocks[bi].is_cold) {
                if (m->blocks[bi].loop_depth < 255) {
                    m->blocks[bi].loop_depth++;
                }
                m->blocks[bi].loop_id = lid;
            }
        }
    }
}

#endif  /* _PY_JIT_SUPPORTED */
