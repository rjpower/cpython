/*
 * Inline C11 pull iterators for Method-JIT CFG traversal: terminator
 * successors (MJSuccIter), target-only block edges (MJEdgeIter), and
 * reverse-postorder blocks (MJRpoIter).
 *
 * Optimization passes under Python/jit/method/passes/ include this header to
 * walk CFG structure with ordinary C while loops (preserving break, continue,
 * and early return) without hardcoding MJ_MAX_CASES, hand-switching b->term,
 * or repeating the 1-based rpo_order[1..nrpo-1] sentinel convention.
 *
 * MJSuccIter copies active succ[0..nsucc-1] at init time (at most MJ_MAX_CASES
 * entries) from _PyMethodTermSpec[b->term], so mutating successors or growing
 * m->blocks[] during iteration never reads stale slots or dangling pointers.
 *
 * MJEdgeIter is strictly target-only: it visits succ[], guard_targets[], and
 * active MJ_BLOCK_AUX_EDGES without scanning b->ir->ins[] for guard departure
 * indices. Callers that need exact mid-block guard departure positions must
 * use _PyMethodOpt_BlockForEachEdge() in passes/dom.c instead. Do not grow
 * m->blocks[] while an MJEdgeIter is live if it may visit MJ_EDGE_GUARD.
 */

#ifndef Py_JIT_METHOD_CFG_ITER_H
#define Py_JIT_METHOD_CFG_ITER_H

#include "internal.h"

#ifdef _PY_JIT_SUPPORTED

/* ---- Canonical terminator successor pull iterator ---- */

static inline int
mj_cfg_iter_nsucc(const MJBlock *b)
{
    const MJTermSpec *spec = mj_term_spec(b->term);
    if (spec->succ_kind == MJ_TERM_SUCC_CASES) {
        int n = (int)b->u.cases.ncases;
        return n <= MJ_MAX_CASES ? n : MJ_MAX_CASES;
    }
    return (int)spec->nsucc_min;
}

typedef struct {
    int32_t succ[MJ_MAX_CASES];
    int     pos;
    int     nsucc;
    int     idx; /* successor slot index of the last yielded target, or -1 */
} MJSuccIter;

static inline MJSuccIter
mj_succ_iter_init(const MJBlock *b)
{
    MJSuccIter it;
    it.pos = 0;
    it.idx = -1;
    if (b == NULL) {
        it.nsucc = 0;
        return it;
    }
    int n = mj_cfg_iter_nsucc(b);
    it.nsucc = n;
    for (int i = 0; i < n; i++) {
        it.succ[i] = b->succ[i];
    }
    return it;
}

static inline int
mj_succ_next(MJSuccIter *it, int32_t *out_dst)
{
    while (it->pos < it->nsucc) {
        int si = it->pos++;
        int32_t dst = it->succ[si];
        if (dst >= 0) {
            it->idx = si;
            *out_dst = dst;
            return 1;
        }
    }
    return 0;
}

/* ---- Target-only CFG edge pull iterator (succ + guard + aux) ---- */

typedef struct {
    const MJBlock *block;
    int32_t        aux[MJ_AUX_COUNT];
    uint16_t       pos;
    uint16_t       nsucc;
    uint16_t       nguards;
    uint8_t        phase; /* 0=succ, 1=guard, 2=aux, 3=done */
    uint8_t        kinds; /* bitmask of MJ_EDGE_* */
    uint8_t        kind;  /* MJ_EDGE_* of the last yielded edge */
    uint16_t       idx;   /* succ index, guard index, or MJAuxEdgeKind */
} MJEdgeIter;

static inline MJEdgeIter
mj_edge_iter_init_kinds(const MJBlock *b, uint8_t kinds)
{
    MJEdgeIter it;
    it.block = b;
    it.pos = 0u;
    it.kinds = kinds;
    it.kind = 0u;
    it.idx = 0u;
    if (b == NULL || kinds == 0u) {
        it.nsucc = 0u;
        it.nguards = 0u;
        it.phase = 3u;
        return it;
    }
    it.nsucc = (kinds & MJ_EDGE_SUCC) ? (uint16_t)mj_cfg_iter_nsucc(b) : 0u;
    it.nguards = ((kinds & MJ_EDGE_GUARD) && b->guard_targets != NULL)
        ? b->nguards : 0u;
    if (kinds & MJ_EDGE_AUX) {
#define MJ_CFG_ITER_COLLECT_AUX(id, field, cond)                              \
        do {                                                                  \
            it.aux[(id)] = (cond) ? (field) : -1;                             \
        } while (0);
        MJ_BLOCK_AUX_EDGES(b, MJ_CFG_ITER_COLLECT_AUX)
#undef MJ_CFG_ITER_COLLECT_AUX
    }
    if (it.nsucc > 0u) {
        it.phase = 0u;
    }
    else if (it.nguards > 0u) {
        it.phase = 1u;
    }
    else if (kinds & MJ_EDGE_AUX) {
        it.phase = 2u;
    }
    else {
        it.phase = 3u;
    }
    return it;
}

static inline MJEdgeIter
mj_edge_iter_init(const MJBlock *b)
{
    return mj_edge_iter_init_kinds(b, (uint8_t)MJ_EDGE_ALL);
}

static inline int
mj_edge_next(MJEdgeIter *it, int32_t *out_dst, int *out_is_guard)
{
    if (it->phase == 0u) {
        while (it->pos < it->nsucc) {
            uint16_t si = it->pos++;
            int32_t dst = it->block->succ[si];
            if (dst >= 0) {
                it->kind = (uint8_t)MJ_EDGE_SUCC;
                it->idx = si;
                *out_dst = dst;
                if (out_is_guard != NULL) {
                    *out_is_guard = 0;
                }
                return 1;
            }
        }
        it->phase = (it->nguards > 0u) ? 1u
            : ((it->kinds & MJ_EDGE_AUX) ? 2u : 3u);
        it->pos = 0u;
    }
    if (it->phase == 1u) {
        while (it->pos < it->nguards) {
            uint16_t g = it->pos++;
            int32_t dst = it->block->guard_targets[g];
            if (dst >= 0) {
                it->kind = (uint8_t)MJ_EDGE_GUARD;
                it->idx = g;
                *out_dst = dst;
                if (out_is_guard != NULL) {
                    *out_is_guard = 1;
                }
                return 1;
            }
        }
        it->phase = (it->kinds & MJ_EDGE_AUX) ? 2u : 3u;
        it->pos = 0u;
    }
    if (it->phase == 2u) {
        while (it->pos < (uint16_t)MJ_AUX_COUNT) {
            uint16_t ai = it->pos++;
            int32_t dst = it->aux[ai];
            if (dst >= 0) {
                it->kind = (uint8_t)MJ_EDGE_AUX;
                it->idx = ai;
                *out_dst = dst;
                if (out_is_guard != NULL) {
                    *out_is_guard = 0;
                }
                return 1;
            }
        }
        it->phase = 3u;
    }
    return 0;
}

static inline int
mj_block_targets(const MJBlock *b, int32_t target, uint8_t kinds)
{
    if (target < 0) {
        return 0;
    }
    MJEdgeIter it = mj_edge_iter_init_kinds(b, kinds);
    int32_t dst;
    while (mj_edge_next(&it, &dst, NULL)) {
        if (dst == target) {
            return 1;
        }
    }
    return 0;
}

/* ---- Reverse-postorder (RPO) pull iterator over MJDomTree ---- */

typedef struct {
    const uint32_t *order;
    uint32_t        pos;
    uint32_t        nrpo;
} MJRpoIter;

static inline MJRpoIter
mj_rpo_iter_init(const MJDomTree *dt)
{
    MJRpoIter it;
    if (dt == NULL || dt->rpo_order == NULL || dt->nrpo <= 1u) {
        it.order = NULL;
        it.pos = 1u;
        it.nrpo = 1u;
        return it;
    }
    /* Slot 0 is the synthetic entry root (dt->root == dt->nb); real hot
     * reachable blocks occupy rpo_order[1 .. nrpo - 1]. */
    it.order = dt->rpo_order;
    it.pos = 1u;
    it.nrpo = dt->nrpo;
    return it;
}

static inline int
mj_rpo_next(MJRpoIter *it, uint32_t *out_bid)
{
    if (it->pos < it->nrpo) {
        *out_bid = it->order[it->pos++];
        return 1;
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
#endif /* !Py_JIT_METHOD_CFG_ITER_H */
