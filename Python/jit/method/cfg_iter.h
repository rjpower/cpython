/*
 * Inline C11 pull iterators for Method-JIT CFG traversal: terminator
 * successors (MJSuccIter), target-only block edges (MJEdgeIter), and
 * reverse-postorder blocks (MJRpoIter).
 *
 * Optimization passes under Python/jit/method/passes/ include this header to
 * walk CFG structure with ordinary C while loops (preserving break, continue,
 * and early return) without seeing MJBlock internals, hardcoding MJ_MAX_CASES,
 * hand-switching terminators, or repeating the 1-based rpo_order[1..nrpo-1]
 * sentinel convention.
 *
 * MJSuccIter copies active succ[0..nsucc-1] at init time via passes/cfg.c,
 * so mutating successors or growing MJCfgStore.blocks[] during iteration never
 * reads stale slots or dangling pointers.
 *
 * MJEdgeIter is strictly target-only: it visits succ[], guard_targets[], and
 * active auxiliary edges without scanning block IR for guard departure
 * indices. Callers that need exact mid-block guard departure positions must
 * use _PyMethodCfg_ForEachEdge() instead. Do not grow MJCfgStore.blocks[]
 * while an MJEdgeIter is live if it may visit MJ_EDGE_GUARD.
 */

#ifndef Py_JIT_METHOD_CFG_ITER_H
#define Py_JIT_METHOD_CFG_ITER_H

#include "internal.h"

#ifdef _PY_JIT_SUPPORTED

/* ---- Canonical terminator successor pull iterator ---- */

static inline MJSuccIter
mj_succ_iter_init(const MJMethod *m, JitBlockId bid)
{
    return _PyMethodCfg_SuccIter(m, bid);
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

static inline MJEdgeIter
mj_edge_iter_init_kinds(const MJMethod *m, JitBlockId bid, uint8_t kinds)
{
    return _PyMethodCfg_EdgeIter(m, bid, kinds);
}

static inline MJEdgeIter
mj_edge_iter_init(const MJMethod *m, JitBlockId bid)
{
    return _PyMethodCfg_EdgeIter(m, bid, (uint8_t)MJ_EDGE_ALL);
}

static inline int
mj_edge_next(MJEdgeIter *it, int32_t *out_dst, int *out_is_guard)
{
    if (it->phase == 0u) {
        while (it->pos < it->nsucc) {
            uint16_t si = it->pos++;
            int32_t dst = it->succ[si];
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
            int32_t dst = it->guard_targets[g];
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
mj_block_targets(const MJMethod *m, JitBlockId bid, int32_t target,
                 uint8_t kinds)
{
    if (target < 0) {
        return 0;
    }
    MJEdgeIter it = _PyMethodCfg_EdgeIter(m, bid, kinds);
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
    mj_dom_assert_fresh(dt);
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
