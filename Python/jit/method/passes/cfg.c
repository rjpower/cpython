/*
 * Canonical CFG reachability, external-entry queries, empty-jump threading,
 * empty-exit deduplication, and constant TplStore jump folding for the Method
 * JIT.
 *
 * _PyMethodCfg_ComputeReachable and _PyMethodCfg_CollectExtEntries define the
 * single source of truth for executable reachability and external word entries
 * shared by dom.c, rc.c, known_zero.c, sink_copies.c, and verify.c. Threading
 * preserves virtual-iterator boundaries and no_ext_entry restrictions so later
 * passes never observe illegal region shortcuts.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED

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



/* ---- Canonical reachability and external-entry queries ---- */

int
_PyMethodCfg_WordIsExtEntry(const MJMethod *m, uint32_t w)
{
    if (w >= m->nwords) {
        return 0;
    }
    const MJWordInfo *wi = &m->winfo[w];
    if (!wi->is_head || !wi->lowered || wi->ebb_head != w) {
        return 0;
    }
    int32_t eb = wi->entry_block;
    if (eb < 0 || (uint32_t)eb >= m->nblocks) {
        return 0;
    }
    return w == 0 || !m->blocks[eb].no_ext_entry;
}

int
_PyMethodCfg_BlockIsExtEntry(const MJMethod *m, uint32_t bid)
{
    if (bid >= m->nblocks) {
        return 0;
    }
    const MJBlock *b = &m->blocks[bid];
    if (b->py_word >= 0 && (uint32_t)b->py_word < m->nwords) {
        uint32_t w = (uint32_t)b->py_word;
        if (m->winfo[w].entry_block == (int32_t)bid &&
            _PyMethodCfg_WordIsExtEntry(m, w))
        {
            return 1;
        }
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].entry_block == (int32_t)bid &&
            _PyMethodCfg_WordIsExtEntry(m, w))
        {
            return 1;
        }
    }
    return 0;
}

void
_PyMethodCfg_CollectExtEntries(const MJMethod *m, uint8_t *out_ext, uint32_t nb)
{
    memset(out_ext, 0, (size_t)nb);
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!_PyMethodCfg_WordIsExtEntry(m, w)) {
            continue;
        }
        uint32_t eb = (uint32_t)m->winfo[w].entry_block;
        if (eb < nb) {
            out_ext[eb] = 1;
        }
    }
}

typedef struct {
    const MJMethod *m;
    MJReachView     view;
    uint8_t        *reachable;
    uint32_t       *bfs_q;
    uint32_t       *qt;
} MJReachCtx;

static void
mj_reach_edge_cb(const MJBlockEdge *edge, void *vctx)
{
    MJReachCtx *rc = (MJReachCtx *)vctx;
    if (edge->target < 0) {
        return;
    }
    uint32_t s = (uint32_t)edge->target;
    if (s >= rc->m->nblocks) {
        return;
    }
    if (rc->view == MJ_REACH_HOT) {
        if (edge->kind == MJ_EDGE_AUX &&
            (edge->idx == MJ_AUX_LEAF_FB || edge->idx == MJ_AUX_DIVERT))
        {
            return;
        }
        if (rc->m->blocks[s].is_cold) {
            return;
        }
    }
    if (!rc->reachable[s]) {
        rc->reachable[s] = 1;
        rc->bfs_q[(*rc->qt)++] = s;
    }
}

void
_PyMethodCfg_ComputeReachable(const MJMethod *m, MJReachView view,
                              uint8_t *out_reach, uint32_t *bfs_q)
{
    uint32_t nb = m->nblocks;
    memset(out_reach, 0, (size_t)nb);
    uint32_t qh = 0, qt = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!_PyMethodCfg_WordIsExtEntry(m, w)) {
            continue;
        }
        uint32_t eb = (uint32_t)m->winfo[w].entry_block;
        if (view == MJ_REACH_HOT && m->blocks[eb].is_cold) {
            continue;
        }
        if (!out_reach[eb]) {
            out_reach[eb] = 1;
            bfs_q[qt++] = eb;
        }
    }
    MJReachCtx rctx = {
        .m = m,
        .view = view,
        .reachable = out_reach,
        .bfs_q = bfs_q,
        .qt = &qt,
    };
    while (qh < qt) {
        uint32_t bi = bfs_q[qh++];
        _PyMethodOpt_BlockForEachEdge(&m->blocks[bi], mj_reach_edge_cb, &rctx);
    }
}

void
_PyMethodJit_ComputeReachability(const MJMethod *m, uint8_t *reachable,
                                 uint32_t *bfs_q)
{
    _PyMethodCfg_ComputeReachable(m, MJ_REACH_ALL, reachable, bfs_q);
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

#endif  /* _PY_JIT_SUPPORTED */
