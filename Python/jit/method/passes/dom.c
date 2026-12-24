/*
 * Shared CFG, heap-effect, and dominator-tree infrastructure for Method JIT
 * optimization passes. Provides unified edge inspection and rewiring helpers,
 * stratified heap-mutation queries, guard compaction, local DCE, and
 * MJDomTree / natural-loop / cold-rejoin / read-only parameter analysis.
 *
 * pass.c caches MJDomTree across passes in MJPassCtx, while opt.c, licm.c,
 * pea.c, and rc.c consume these CFG, effect, and dominance queries.
 *
 * All pass-level CFG edits must route through the edge helpers here so
 * succ[], guard_targets[], and auxiliary edges stay synchronized.
 * Cooper-Harvey-Kennedy immediate-dominator computation fails closed on
 * budget exhaustion so callers never act on an unconverged dominator tree.
 * Cross-block IR transforms and LICM live in opt.c and licm.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_code.h"            // _PyCode_IRFixed()
#include "pycore_interpframe.h"
#include "pycore_ir_outcomes.h"
#include "jit_method.h"
#include "pycore_object.h"          // _Py_IsImmortal()
#include "jit_ir.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "opt.h"

/* Unified CFG edge inspection & atomic rewiring helpers. */
int
_PyMethodOpt_BlockTermNSucc(const MJBlock *b)
{
    return mj_term_nsucc(b);
}

void
_PyMethodJit_BlockSuccs(const MJBlock *b, int32_t out[MJ_MAX_CASES], int *nout)
{
    int nsucc = _PyMethodOpt_BlockTermNSucc(b);
    int n = 0;
    for (int i = 0; i < nsucc; i++) {
        if (b->succ[i] >= 0) {
            out[n++] = b->succ[i];
        }
    }
    *nout = n;
}

int
_PyMethodOpt_BlockAuxEdges(const MJBlock *b, int32_t out[MJ_AUX_COUNT])
{
    int n = 0;
#define MJ_COLLECT_AUX(id, field, cond)                                       \
    do {                                                                      \
        int32_t _t = (cond) ? (field) : -1;                                   \
        out[(id)] = _t;                                                       \
        if (_t >= 0) {                                                        \
            n++;                                                              \
        }                                                                     \
    } while (0);
    MJ_BLOCK_AUX_EDGES(b, MJ_COLLECT_AUX)
#undef MJ_COLLECT_AUX
    return n;
}

int
_PyMethodOpt_BlockHasAuxEdges(const MJBlock *b)
{
    int32_t aux[MJ_AUX_COUNT];
    return _PyMethodOpt_BlockAuxEdges(b, aux) > 0;
}

int
_PyMethodOpt_BlockVerifyAuxEdges(const MJBlock *b, const char **out_err)
{
    if (MJ_IS_DISPATCH(b) && b->u.dispatch.fast_call &&
        b->u.dispatch.leaf_call)
    {
        if (out_err != NULL) {
            *out_err = "EXIT_DISPATCH has both fast_call and leaf_call set";
        }
        return -1;
    }
    if (MJ_IS_DISPATCH(b)) {
#define MJ_VERIFY_AUX(id, field, cond)                                        \
        do {                                                                  \
            if ((id) != MJ_AUX_DIVERT && !(cond) && (field) != -1) {          \
                if (out_err != NULL) {                                        \
                    *out_err = "inactive EXIT_DISPATCH aux edge != -1 (" #id ")"; \
                }                                                             \
                return -1;                                                    \
            }                                                                 \
        } while (0);
        MJ_BLOCK_AUX_EDGES(b, MJ_VERIFY_AUX)
#undef MJ_VERIFY_AUX
    }
    int nsucc = _PyMethodOpt_BlockTermNSucc(b);
    for (int i = nsucc; i < MJ_MAX_CASES; i++) {
        if (b->succ[i] != -1) {
            if (out_err != NULL) {
                *out_err = "unused succ[nsucc..] != -1";
            }
            return -1;
        }
    }
    return 0;
}

void
_PyMethodOpt_BlockSetDispatchRet1(MJMethod *m, uint32_t bid, int32_t target)
{
    assert(bid < m->nblocks);
    MJBlock *b = &m->blocks[bid];
    assert(MJ_IS_DISPATCH(b) &&
           (b->u.dispatch.fast_call || b->u.dispatch.leaf_call));
    if (b->u.dispatch.ret1_bid != target) {
        b->u.dispatch.ret1_bid = target;
        mj_cfg_bump_epoch(m);
    }
}

void
_PyMethodJit_InitExitDispatch(MJBlock *b, _PyJitRef frame, _PyJitRef pc,
                              uint8_t entry_zero)
{
    _PyMethodCfg_ResetBlockTerm(b, MJ_TERM_EXIT_DISPATCH);
    memset(&b->u.dispatch, 0, sizeof(b->u.dispatch));
    b->u.dispatch.frame = frame;
    b->u.dispatch.pc = pc;
    b->u.dispatch.entry_zero = entry_zero;
    b->u.dispatch.ret1_bid = -1;
    b->u.dispatch.ret2_bid = -1;
    b->u.dispatch.tail_t2_bid = -1;
    b->u.dispatch.leaf_fb_bid = -1;
    b->u.dispatch.ret_tpl0 = -1;
    b->u.dispatch.ret_tpl1 = -1;
}

void
_PyMethodOpt_BlockForEachEdge(const MJBlock *b,
                              void (*fn)(const MJBlockEdge *edge, void *ctx),
                              void *ctx)
{
    int nsucc = _PyMethodOpt_BlockTermNSucc(b);
    for (int si = 0; si < nsucc; si++) {
        if (b->succ[si] >= 0) {
            MJBlockEdge e = {
                .target = b->succ[si],
                .depart_ins = -1,
                .kind = MJ_EDGE_SUCC,
                .is_guard = 0,
                .idx = (uint16_t)si,
            };
            fn(&e, ctx);
        }
    }
    if (b->nguards > 0) {
        int depart_at[MJ_MAX_BLOCK_GUARDS];
        uint16_t ng = b->nguards < MJ_MAX_BLOCK_GUARDS
            ? b->nguards : MJ_MAX_BLOCK_GUARDS;
        for (uint16_t g = 0; g < ng; g++) {
            depart_at[g] = -1;
        }
        if (b->ir != NULL) {
            const _PyJitIR *ir = b->ir;
            for (uint32_t k = 0; k < ir->nins; k++) {
                uint16_t s = ir->ins[k].snap;
                if (s != _PyJIT_NO_SNAP && s < ng && depart_at[s] < 0) {
                    depart_at[s] = (int)k;
                }
            }
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            if (b->guard_targets[g] >= 0) {
                MJBlockEdge e = {
                    .target = b->guard_targets[g],
                    .depart_ins = (g < ng) ? depart_at[g] : -1,
                    .kind = MJ_EDGE_GUARD,
                    .is_guard = 1,
                    .idx = g,
                };
                fn(&e, ctx);
            }
        }
    }
#define MJ_VISIT_AUX(id, field, cond)                                         \
    do {                                                                      \
        if ((cond) && (field) >= 0) {                                         \
            MJBlockEdge e = {                                                 \
                .target = (field),                                            \
                .depart_ins = -1,                                             \
                .kind = MJ_EDGE_AUX,                                          \
                .is_guard = 0,                                                \
                .idx = (uint16_t)(id),                                        \
            };                                                                \
            fn(&e, ctx);                                                      \
        }                                                                     \
    } while (0);
    MJ_BLOCK_AUX_EDGES(b, MJ_VISIT_AUX)
#undef MJ_VISIT_AUX
}

int
_PyMethodOpt_TypeIsImmutableClass(const void *tp_ptr)
{
    if (tp_ptr == NULL) {
        return 0;
    }
    const PyTypeObject *tp = (const PyTypeObject *)tp_ptr;
    return (tp->tp_flags & Py_TPFLAGS_IMMUTABLETYPE) != 0 &&
           !PyType_IsSubtype((PyTypeObject *)tp, &PyModule_Type);
}

static inline uint8_t
mj_field_heap_effects(uint16_t field, int is_init)
{
    if (field >= _PyJIT_FIELD_COUNT) {
        return MJ_HEAP_ALL;
    }
    if (is_init && field == _PyJIT_FIELD_Object_type) {
        return MJ_HEAP_NONE;
    }
    return _PyJit_Fields[field].heap_class;
}

static inline uint8_t
mj_op_writes_heap_effects(uint16_t op)
{
    return _PyJit_Ops[op].writes_heap;
}

uint8_t
_PyMethodOpt_InsHeapEffects(const _PyJitIns *ins)
{
    if (ins->op == _PyJIT_OP_own_Close) {
        return _PyJitClose_MayInvokeDealloc(ins) ? MJ_HEAP_ALL : MJ_HEAP_NONE;
    }
    if (_PyJitOp_IsTplSlot(ins->op)) {
        return MJ_HEAP_NONE;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if ((info->effects & (_PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_polls |
                          _PyJIT_EFFECT_switches_frame |
                          _PyJIT_EFFECT_releases)) != 0 ||
        info->reentry >= _PyJIT_REENTRY_DRAINS) {
        return MJ_HEAP_ALL;
    }
    if (_PyJitOp_IsFieldOp(ins->op)) {
        if (!_PyJitOp_IsStore(ins->op)) {
            return MJ_HEAP_NONE;
        }
        return mj_field_heap_effects(
            ins->field, _PyJitOp_IsInit(ins->op));
    }
    if ((info->effects & _PyJIT_EFFECT_writes) == 0) {
        return MJ_HEAP_NONE;
    }
    return mj_op_writes_heap_effects(ins->op);
}

uint8_t
_PyMethodOpt_CallHeapEffects(uint16_t op)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if ((info->effects & (_PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_polls |
                          _PyJIT_EFFECT_switches_frame |
                          _PyJIT_EFFECT_releases)) != 0 ||
        info->reentry >= _PyJIT_REENTRY_DRAINS) {
        return MJ_HEAP_ALL;
    }
    if ((info->effects & _PyJIT_EFFECT_writes) == 0) {
        return MJ_HEAP_NONE;
    }
    return mj_op_writes_heap_effects(op);
}

int
_PyMethodOpt_InsMayMutateHeap(const _PyJitIns *ins)
{
    return _PyMethodOpt_InsHeapEffects(ins) != MJ_HEAP_NONE;
}

int
_PyMethodOpt_CallMayMutateHeap(uint16_t op)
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
mj_mark_term_uses(MJBlock *b, uint32_t *uses, uint32_t nins)
{
    _PyJitRef *trefs[MJ_MAX_TERM_REFS];
    int nt = mj_block_term_refs(b, trefs);
    for (int i = 0; i < nt; i++) {
        _PyJitRef r = *trefs[i];
        if (r < nins) {
            uses[r]++;
        }
    }
}

void
_PyMethodOpt_DceBlock(_PyJitZone *zone, MJBlock *b)
{
    b->ir_dirty = 1;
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
        JitUseIter uit;
        JitUse u;
        _PyJitUseIter_Init(&uit, ir, k);
        while (_PyJitUseIter_Next(&uit, &u)) {
            if (u.value < nins) {
                uses[u.value]++;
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
            ins->op == _PyJIT_OP_core_Slot ||
            _PyJitOp_IsDceRoot(ins->op) ||
            _PyJitOp_IsRc(ins->op) ||
            (info->effects & ~_PyJIT_EFFECT_reads) != 0) {
            continue;
        }
        JitUseIter uit;
        JitUse u;
        _PyJitUseIter_Init(&uit, ir, (uint32_t)k);
        while (_PyJitUseIter_Next(&uit, &u)) {
            if (u.value < nins && uses[u.value] > 0) {
                uses[u.value]--;
            }
        }
        mj_erase_ins(ir, (uint32_t)k);
    }
}

static void
mj_dom_add_hot_succ(int32_t s, const uint8_t *reach, uint32_t reach_nb,
                    const uint8_t *is_cold,
                    int32_t out[MJ_DOM_MAX_HOT_SUCCS], int *n,
                    int *out_overflow)
{
    if (s < 0 || (uint32_t)s >= reach_nb || !reach[s] || is_cold[s]) {
        return;
    }
    for (int j = 0; j < *n; j++) {
        if (out[j] == s) {
            return;
        }
    }
    if (*n < MJ_DOM_MAX_HOT_SUCCS) {
        out[(*n)++] = s;
    }
    else if (out_overflow != NULL) {
        *out_overflow = 1;
    }
}

/* Collect deduplicated hot successors of b (terminator successors plus hot
 * guard targets when b itself is hot).  When structural_loops is set (used
 * only by _PyMethodJit_AnnotateLoops), also bridge non-inlined call-return
 * continuations on MJ_TERM_EXIT_DISPATCH so call-containing natural loops
 * receive accurate structural loop_depth and loop_id.  If b has more distinct
 * hot successors than fit in MJ_DOM_MAX_HOT_SUCCS, *out_overflow is set to 1. */
static int
mj_dom_block_hot_succs(const MJMethod *m, const MJBlock *b,
                       const uint8_t *reach, uint32_t reach_nb,
                       const uint8_t *is_cold,
                       int32_t out[MJ_DOM_MAX_HOT_SUCCS], int *out_overflow,
                       int structural_loops)
{
    int32_t raw[MJ_MAX_CASES];
    int nr = 0;
    _PyMethodJit_BlockSuccs(b, raw, &nr);
    int n = 0;
    for (int i = 0; i < nr; i++) {
        mj_dom_add_hot_succ(raw[i], reach, reach_nb, is_cold,
                            out, &n, out_overflow);
    }
    if (!is_cold[b->id]) {
        for (uint16_t g = 0; g < b->nguards; g++) {
            mj_dom_add_hot_succ(b->guard_targets[g], reach, reach_nb, is_cold,
                                out, &n, out_overflow);
        }
        if (structural_loops && b->term == MJ_TERM_EXIT_DISPATCH) {
            if (b->u.dispatch.fast_call || b->u.dispatch.leaf_call) {
                mj_dom_add_hot_succ(b->u.dispatch.ret1_bid, reach, reach_nb,
                                    is_cold, out, &n, out_overflow);
                if (b->u.dispatch.fast_call) {
                    mj_dom_add_hot_succ(b->u.dispatch.ret2_bid, reach, reach_nb,
                                        is_cold, out, &n, out_overflow);
                    mj_dom_add_hot_succ(b->u.dispatch.tail_t2_bid, reach,
                                        reach_nb, is_cold, out, &n,
                                        out_overflow);
                }
            }
            if (b->py_word >= 0 && (uint32_t)b->py_word < m->nwords) {
                uint16_t h = m->winfo[b->py_word].handler;
                if (((_PyIR_FormatOf(h)->effects & _PyIR_PUSHES_FRAME) != 0) ||
                    _PyIR_HandlerFamily[h] == IR_FAMILY_Send)
                {
                    uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[b->py_word]);
                    uint32_t next_w = (uint32_t)b->py_word + wlen;
                    if (wlen > 0 && next_w < m->nwords &&
                        m->winfo[next_w].is_head && m->winfo[next_w].lowered)
                    {
                        int32_t eb = m->winfo[next_w].entry_block;
                        if (eb >= 0 && (uint32_t)eb < reach_nb) {
                            mj_dom_add_hot_succ(eb, reach, reach_nb, is_cold,
                                                out, &n, out_overflow);
                        }
                    }
                }
            }
        }
    }
    return n;
}

static int
mj_dom_mark_must_ext(const MJMethod *m, const uint8_t *reach, uint32_t reach_nb,
                     const uint8_t *is_cold, uint8_t *is_must_ext,
                     uint8_t *is_cold_rejoin, uint8_t *is_jw_hdr,
                     int structural_loops)
{
    uint32_t nb = reach_nb;
    /* is_must_ext and is_jw_hdr are already populated for JUMP_WARM loops
     * during the fused is_cold pass in mj_dom_build_impl. */
    if (is_cold_rejoin != NULL) {
        memset(is_cold_rejoin, 0, (size_t)nb);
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
            if (structural_loops) {
                /* Decouple structural natural-loop detection from call-resume
                 * external entries (ext_resume / after_resume / viter headers)
                 * so call-containing loops retain header domination. */
                if (w == 0 || m->winfo[w].is_exc_handler || is_cold[eb]) {
                    is_must_ext[eb] = 1;
                    if (jw_h) {
                        is_jw_hdr[eb] = 0;
                    }
                }
            }
            else if (w == 0 || m->winfo[w].is_exc_handler || is_cold[eb] ||
                     m->winfo[w].viter_role == MJ_VITER_ROLE_HEADER ||
                     ((ext_resume || after_resume) && !jw_h))
            {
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
                    else if (!structural_loops) {
                        is_must_ext[succs[i]] = 1;
                    }
                }
            }
        }
        int32_t hsuccs[MJ_DOM_MAX_HOT_SUCCS];
        int hoverflow = 0;
        int nhs = !is_cold[bi]
            ? mj_dom_block_hot_succs(m, b, reach, nb, is_cold, hsuccs,
                                     &hoverflow, structural_loops)
            : 0;
        for (uint16_t g = 0; g < b->nguards; g++) {
            int32_t gt = b->guard_targets[g];
            if (gt >= 0 && !is_cold[gt]) {
                int in_hot_cfg = 0;
                if (!is_cold[bi] && is_cold_rejoin != NULL &&
                    (is_jw_hdr == NULL || !is_jw_hdr[gt]))
                {
                    for (int hi = 0; hi < nhs; hi++) {
                        if (hsuccs[hi] == gt) {
                            in_hot_cfg = 1;
                            break;
                        }
                    }
                }
                if (in_hot_cfg) {
                    is_cold_rejoin[gt] = 1;
                    any_cold_rejoin = 1;
                }
                else if (!structural_loops) {
                    is_must_ext[gt] = 1;
                    if (is_jw_hdr != NULL) {
                        is_jw_hdr[gt] = 0;
                    }
                }
            }
        }
    }
    return any_cold_rejoin;
}

#define MJ_DOM_STACK_NB 32

/* Materialize compact hot-successor CSR arrays once per DomBuild so RPO DFS,
 * predecessor construction, and natural-loop latch detection read cached edges
 * directly instead of reconstructing deduplicated successor lists per visit. */
static int
mj_dom_build_hot_succs(MJMethod *m, const MJDomTree *dt,
                       const uint8_t *is_cold, int structural_loops,
                       uint32_t **out_off, int32_t **out_edges)
{
    uint32_t nb = dt->nb;
    uint32_t *off = _PyJitZone_ReserveArray(&m->zone, (size_t)nb + 1u, sizeof(uint32_t));
    if (off == NULL) {
        return -1;
    }
    uint32_t cap = nb * 2u + 16u;
    int32_t *edges = _PyJitZone_ReserveArrayRaw(&m->zone, cap, sizeof(int32_t));
    if (edges == NULL) {
        return -1;
    }
    uint32_t total = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        off[bi] = total;
        if (!dt->reach[bi]) {
            continue;
        }
        int32_t tmp[MJ_DOM_MAX_HOT_SUCCS];
        int ns = mj_dom_block_hot_succs(m, &m->blocks[bi], dt->reach, nb,
                                        is_cold, tmp, NULL, structural_loops);
        if (ns > 0) {
            if (total + (uint32_t)ns > cap) {
                uint32_t want = cap;
                while (want < total + (uint32_t)ns) {
                    if (want > UINT32_MAX / 2u) {
                        want = total + (uint32_t)ns;
                        break;
                    }
                    want *= 2u;
                }
                size_t want_n = (size_t)want;
                if (want_n > SIZE_MAX / sizeof(int32_t)) {
                    return -1;
                }
                int32_t *more = _PyJitZone_GrowRaw(
                    &m->zone, edges,
                    (size_t)total * sizeof(int32_t),
                    want_n * sizeof(int32_t));
                if (more == NULL) {
                    return -1;
                }
                edges = more;
                cap = want;
            }
            memcpy(edges + total, tmp, (size_t)ns * sizeof(int32_t));
            total += (uint32_t)ns;
        }
    }
    off[nb] = total;
    *out_off = off;
    *out_edges = edges;
    return 0;
}

static void
mj_dom_compute_rpo(MJDomTree *dt, const uint8_t *is_cold,
                   const uint32_t *hsucc_off, const int32_t *hsucc_edges,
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
                uint32_t s0 = hsucc_off[u];
                uint32_t ns = hsucc_off[u + 1] - s0;
                if (ei < ns) {
                    stk_edge[sp - 1] = ei + 1;
                    int32_t v = hsucc_edges[s0 + ei];
                    if (!vis[v]) {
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
                   const uint32_t *hsucc_off, const int32_t *hsucc_edges,
                   uint8_t *scratch, int *out_has_be)
{
    uint32_t nb = dt->nb;
    size_t n1 = (size_t)(nb + 1);
    uint32_t *deg = (uint32_t *)scratch;
    uint32_t *cur = deg + n1;
    memset(deg, 0, n1 * sizeof(uint32_t));
    uint32_t total = 0;
    int has_be = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!dt->reach[bi]) {
            continue;
        }
        if (dt->is_must_ext[bi]) {
            deg[bi]++;
            total++;
        }
        uint32_t s0 = hsucc_off[bi];
        uint32_t s1 = hsucc_off[bi + 1];
        int32_t bi_rpo = !is_cold[bi] ? dt->rpo_idx[bi] : -1;
        for (uint32_t si = s0; si < s1; si++) {
            int32_t s = hsucc_edges[si];
            deg[s]++;
            total++;
            if (bi_rpo >= 0 && dt->rpo_idx[s] >= 0 &&
                dt->rpo_idx[s] <= bi_rpo) {
                has_be = 1;
            }
        }
    }
    *out_has_be = has_be;
    dt->pred_edges = _PyJitZone_ReserveArray(&m->zone, (size_t)total + 1u, sizeof(uint32_t));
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
        uint32_t s0 = hsucc_off[bi];
        uint32_t s1 = hsucc_off[bi + 1];
        for (uint32_t si = s0; si < s1; si++) {
            uint32_t pos = cur[hsucc_edges[si]]++;
            dt->pred_edges[pos] = bi;
        }
    }
    return 0;
}

/* Lazy per-block slot-write / heap-mutation summarization: only blocks
 * actually visited by loop detection or cold-rejoin analysis are scanned,
 * with early exit once both ws == ~0ULL and mh == 1 are saturated. */
static void
mj_dom_summarize_block_slow(const MJMethod *m, MJDomTree *dt, uint32_t bi,
                            MJSlotSet local_set, uint8_t *sum_done)
{
    const MJBlock *b = &m->blocks[bi];
    const _PyJitIR *ir = b->ir;
    MJSlotSet ws = mj_slotset_empty();
    uint8_t mh = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            /* MJSlotSet tracks slots 0..127 and saturates conservatively for >=128. */
            mj_slotset_add(&ws, sl);
            continue;
        }
        if (ins->op == _PyJIT_OP_frame_SlotAddr) {
            ws = mj_slotset_all();
            continue;
        }
        if (ins->op == _PyJIT_OP_obj_AddressAt &&
            ins->field == _PyJIT_FIELD_Frame_slots) {
            mj_slotset_add_i64(&ws, ins->imm);
            continue;
        }
        if (!mj_slotset_is_all(&ws) && mj_ins_may_write_frame_slots(ir, ins)) {
            const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
            if (info->binds_args || info->dead_frame ||
                _PyJitOp_WritesField(ins->op, _PyJIT_FIELD_Frame_slots) ||
                _PyJitOp_IsRawMem(ins->op))
            {
                ws = mj_slotset_all();
            }
            else {
                mj_slotset_union(&ws, &local_set);
            }
        }
        if (mh != MJ_HEAP_ALL) {
            mh |= _PyMethodOpt_InsHeapEffects(ins);
        }
        if (mj_slotset_is_all(&ws) && mh == MJ_HEAP_ALL) {
            break;
        }
    }
    MJTermEffects te;
    mj_term_effects(b, &te);
    if (!te.leaves_frame) {
        if (!mj_slotset_is_all(&ws)) {
            if (te.writes_all_slots) {
                ws = mj_slotset_all();
            }
            else if (te.writes_local_slots) {
                mj_slotset_union(&ws, &local_set);
            }
        }
        if (mh != MJ_HEAP_ALL) {
            mh |= te.heap_effects;
        }
    }
    dt->blk_writes_slot[bi] = ws;
    dt->blk_may_mutate_heap[bi] = mh;
    sum_done[bi] = 1;
}

static inline void
mj_dom_ensure_block_summary(const MJMethod *m, MJDomTree *dt, uint32_t bi,
                            MJSlotSet local_set, uint8_t *sum_done)
{
    if (!sum_done[bi]) {
        mj_dom_summarize_block_slow(m, dt, bi, local_set, sum_done);
    }
}

/* Verify that every cold block rejoining the interior (x != h) of loop h is
 * only reachable from hot blocks dominated by h, and summarize those cold
 * blocks' slot-write / heap-mutation effects.  Returns 0 if an external cold
 * path enters the loop interior (irreducible), 1 if safe. */
static int
mj_dom_loop_cold_effects(const MJMethod *m, MJDomTree *dt, uint32_t h,
                         const uint32_t *wk, uint32_t qt,
                         const uint8_t *is_cold,
                         const uint32_t *ap_off, const uint32_t *ap_edges,
                         uint8_t *cold_mark, uint32_t *cold_q,
                         MJSlotSet local_set, uint8_t *sum_done,
                         MJSlotSet *cold_ws, uint8_t *cold_mh)
{
    *cold_ws = mj_slotset_empty();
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
    MJSlotSet ws = mj_slotset_empty();
    uint8_t mh = 0;
    int has_sum = (dt->blk_writes_slot != NULL);
    while (cqh < cqt) {
        uint32_t cb = cold_q[cqh++];
        if (m->blocks[cb].py_word >= 0 &&
            m->winfo[m->blocks[cb].py_word].entry_block == (int32_t)cb) {
            ok = 0;
            break;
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
    if (ok && has_sum) {
        for (uint32_t ci = 0; ci < cqt; ci++) {
            uint32_t cb = cold_q[ci];
            mj_dom_ensure_block_summary(m, dt, cb, local_set, sum_done);
            mj_slotset_union(&ws, &dt->blk_writes_slot[cb]);
            mh |= dt->blk_may_mutate_heap[cb];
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
                    const uint32_t *hsucc_off, const int32_t *hsucc_edges,
                    const uint32_t *ap_off, const uint32_t *ap_edges,
                    MJSlotSet local_set, uint8_t *sum_done,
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
        int32_t bi_rpo = dt->rpo_idx[bi];
        uint32_t s0 = hsucc_off[bi];
        uint32_t s1 = hsucc_off[bi + 1];
        for (uint32_t si = s0; si < s1; si++) {
            uint32_t h = (uint32_t)hsucc_edges[si];
            if (dt->rpo_idx[h] >= 0 && dt->rpo_idx[h] <= bi_rpo &&
                mj_dom_dominates(dt, h, bi))
            {
                has_latch[h] = 1;
            }
        }
    }
    for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
        uint32_t h = dt->rpo_order[ri];
        if (!has_latch[h] || dt->nloops >= MJ_DOM_MAX_LOOPS) {
            continue;
        }
        if (!mj_work(m, 1u)) {
            break;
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
        while (qh < qt) {
            uint32_t x = wk[qh++];
            for (uint32_t pi = dt->pred_off[x]; pi < dt->pred_off[x + 1]; pi++) {
                uint32_t p = dt->pred_edges[pi];
                if (p < nb && !in_this[p] && mj_dom_dominates(dt, h, p)) {
                    in_this[p] = 1;
                    wk[qt++] = p;
                }
            }
        }
        if (!mj_work(m, (uint64_t)qt + 1u)) {
            in_this[h] = 0;
            for (uint32_t qi = 0; qi < qt; qi++) {
                in_this[wk[qi]] = 0;
            }
            break;
        }
        MJSlotSet cold_ws = mj_slotset_empty();
        uint8_t cold_mh = 0;
        int ok = mj_dom_loop_cold_effects(m, dt, h, wk, qt, is_cold,
                                          ap_off, ap_edges, cold_mark, cold_q,
                                          local_set, sum_done,
                                          &cold_ws, &cold_mh);
        in_this[h] = 0;
        for (uint32_t qi = 0; qi < qt; qi++) {
            in_this[wk[qi]] = 0;
        }
        if (!ok) {
            continue;
        }
        int has_sum = (dt->blk_writes_slot != NULL);
        MJSlotSet ws = mj_slotset_empty();
        uint8_t mh = 0;
        if (has_sum) {
            mj_dom_ensure_block_summary(m, dt, h, local_set, sum_done);
            ws = dt->blk_writes_slot[h];
            mh = dt->blk_may_mutate_heap[h];
            for (uint32_t qi = 0; qi < qt; qi++) {
                uint32_t x = wk[qi];
                mj_dom_ensure_block_summary(m, dt, x, local_set, sum_done);
                mj_slotset_union(&ws, &dt->blk_writes_slot[x]);
                mh |= dt->blk_may_mutate_heap[x];
            }
        }
        int16_t lid = (int16_t)dt->nloops++;
        dt->loop_id_of_hdr[h] = lid;
        mj_slotset_union(&ws, &cold_ws);
        dt->loop_writes_slot[lid] = ws;
        dt->loop_may_mutate_heap[lid] = mh | cold_mh;
        dt->loop_hdr[h] = (int32_t)h;
        for (uint32_t qi = 0; qi < qt; qi++) {
            dt->loop_hdr[wk[qi]] = (int32_t)h;
        }
    }
}

/* Build Euler-tour preorder/postorder intervals (dom_pre/dom_post) over the
 * converged dominator tree in O(nb) via iterative DFS so mj_dom_dominates()
 * runs in O(1). Preorder timestamps start at 1 so 0 marks unvisited nodes. */
static void
mj_dom_compute_euler(MJDomTree *dt)
{
    uint32_t nb = dt->nb;
    uint32_t n1 = nb + 1u;
    if (dt->dom_pre == NULL || dt->dom_post == NULL ||
        dt->euler_scratch == NULL)
    {
        return;
    }
    uint32_t *first_child = dt->euler_scratch;
    uint32_t *next_sib = first_child + n1;
    uint32_t *stack = next_sib + n1;
    const uint32_t NONE = UINT32_MAX;

    for (uint32_t i = 0; i < n1; i++) {
        first_child[i] = NONE;
        next_sib[i] = NONE;
        dt->dom_pre[i] = 0;
        dt->dom_post[i] = 0;
    }
    for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
        uint32_t b = dt->rpo_order[ri];
        int32_t p = dt->idom[b];
        if (p >= 0 && (uint32_t)p < n1 && (uint32_t)p != b) {
            next_sib[b] = first_child[p];
            first_child[p] = b;
        }
    }

    uint32_t timer = 0;
    uint32_t sp = 0;
    uint32_t root = dt->root;
    dt->dom_pre[root] = ++timer;
    stack[sp++] = root;
    while (sp > 0) {
        uint32_t u = stack[sp - 1];
        uint32_t c = first_child[u];
        if (c != NONE) {
            first_child[u] = next_sib[c];
            assert(dt->dom_pre[c] == 0);
            dt->dom_pre[c] = ++timer;
            stack[sp++] = c;
        }
        else {
            dt->dom_post[u] = timer;
            sp--;
        }
    }
#if !defined(NDEBUG) || defined(Py_DEBUG)
    for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
        uint32_t b = dt->rpo_order[ri];
        int32_t p = dt->idom[b];
        if (p >= 0 && (uint32_t)p < n1) {
            assert(dt->dom_pre[b] > 0 && dt->dom_post[b] >= dt->dom_pre[b]);
            assert(dt->dom_pre[p] < dt->dom_pre[b]);
            assert(dt->dom_post[b] <= dt->dom_post[p]);
        }
    }
#endif
}

int
_PyMethodOpt_DomComputeIdom(MJDomTree *dt, int has_be)
{
    uint32_t nb = dt->nb;
    memset(dt->idom, 0xFF, (size_t)(nb + 1) * sizeof(int32_t));
    dt->idom[dt->root] = (int32_t)dt->root;
    int max_iters = has_be
        ? ((dt->nrpo + 2u > 64u) ? (int)(dt->nrpo + 2u) : 64)
        : 1;
    int converged = 0;
    for (int iter = 0; iter < max_iters; iter++) {
        int changed = 0;
        for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
            uint32_t b = dt->rpo_order[ri];
            uint32_t p0 = dt->pred_off[b];
            uint32_t p1 = dt->pred_off[b + 1];
            int32_t new_idom = -1;
            if (p1 - p0 == 1) {
                uint32_t p = dt->pred_edges[p0];
                if (dt->idom[p] >= 0) {
                    new_idom = (int32_t)p;
                }
            }
            else {
                for (uint32_t pi = p0; pi < p1; pi++) {
                    uint32_t p = dt->pred_edges[pi];
                    if (dt->idom[p] < 0) {
                        continue;
                    }
                    new_idom = (new_idom < 0)
                        ? (int32_t)p : mj_dom_intersect(dt, (int32_t)p, new_idom);
                }
            }
            if (new_idom >= 0 && dt->idom[b] != new_idom) {
                dt->idom[b] = new_idom;
                changed = 1;
            }
        }
        if (!changed) {
            converged = 1;
            break;
        }
    }
    if (!has_be) {
        converged = 1;
    }
    if (converged) {
        mj_dom_compute_euler(dt);
    }
    else if (dt->dom_pre != NULL && dt->dom_post != NULL) {
        memset(dt->dom_pre, 0, (size_t)(nb + 1) * sizeof(uint32_t));
        memset(dt->dom_post, 0, (size_t)(nb + 1) * sizeof(uint32_t));
    }
    return converged;
}

/* Build reverse-edge lists ONLY for blocks that cold-rejoin / loop-cold
 * analysis ever queries: cold blocks (is_cold[t]) and hot cold-rejoin targets
 * (dt->is_cold_rejoin[t]).  All other hot blocks never have ap_off queried. */
static int
mj_dom_build_all_preds(MJMethod *m, const MJDomTree *dt,
                       const uint8_t *is_cold, uint8_t *scratch,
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
        if (eb >= 0 && (uint32_t)eb < nb && is_cold[eb]) {
            is_ext[eb] = 1;
        }
    }
    const uint8_t *is_cr = dt->is_cold_rejoin;
    uint32_t *cur = (uint32_t *)scratch;
    uint8_t *has_ap = (uint8_t *)(cur + nb);
    for (uint32_t u = 0; u < nb; u++) {
        if (!dt->reach[u]) {
            has_ap[u] = 0;
            continue;
        }
        const MJBlock *b = &m->blocks[u];
        uint8_t flag = 0;
        int32_t succs[MJ_MAX_CASES];
        int ns = 0;
        _PyMethodJit_BlockSuccs(b, succs, &ns);
        for (int i = 0; i < ns; i++) {
            int32_t s = succs[i];
            if (s >= 0 && (uint32_t)s < nb && (is_cold[s] || is_cr[s])) {
                off[s + 1]++;
                flag = 1;
            }
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            int32_t gt = b->guard_targets[g];
            if (gt >= 0 && (uint32_t)gt < nb && (is_cold[gt] || is_cr[gt])) {
                off[gt + 1]++;
                flag = 1;
            }
        }
        has_ap[u] = flag;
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
    memcpy(cur, off, (size_t)nb * sizeof(uint32_t));
    for (uint32_t u = 0; u < nb; u++) {
        if (!has_ap[u]) {
            continue;
        }
        const MJBlock *b = &m->blocks[u];
        int32_t succs[MJ_MAX_CASES];
        int ns = 0;
        _PyMethodJit_BlockSuccs(b, succs, &ns);
        for (int i = 0; i < ns; i++) {
            int32_t s = succs[i];
            if (s >= 0 && (uint32_t)s < nb && (is_cold[s] || is_cr[s])) {
                edges[cur[s]++] = u;
            }
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            int32_t gt = b->guard_targets[g];
            if (gt >= 0 && (uint32_t)gt < nb && (is_cold[gt] || is_cr[gt])) {
                edges[cur[gt]++] = u;
            }
        }
    }
    *out_off = off;
    *out_edges = edges;
    *out_is_ext = is_ext;
    return 0;
}

static inline uint32_t
mj_dom_first_guard_k_for_target(const MJBlock *b, int32_t target)
{
    int any = 0;
    for (uint16_t g = 0; g < b->nguards; g++) {
        if (b->guard_targets[g] == target) {
            any = 1;
            break;
        }
    }
    if (!any) {
        return b->ir->nins;
    }
    const _PyJitIR *ir = b->ir;
    for (uint32_t k = 0; k < ir->nins; k++) {
        uint16_t snap = ir->ins[k].snap;
        if (snap != _PyJIT_NO_SNAP && snap < b->nguards &&
            b->guard_targets[snap] == target)
        {
            return k;
        }
    }
    return 0;
}

static int32_t
mj_dom_find_lca(const MJDomTree *dt, int32_t a, int32_t b)
{
    uint32_t nb = dt->nb;
    while (a != b) {
        if (a < 0 || b < 0 || (uint32_t)a >= nb || (uint32_t)b >= nb) {
            return -1;
        }
        if (dt->rpo_idx[a] < 0 || dt->rpo_idx[b] < 0) {
            return -1;
        }
        if (dt->rpo_idx[a] > dt->rpo_idx[b]) {
            int32_t na = dt->idom[a];
            if (na == a || (uint32_t)na == dt->root) {
                return -1;
            }
            a = na;
        }
        else {
            int32_t nb_d = dt->idom[b];
            if (nb_d == b || (uint32_t)nb_d == dt->root) {
                return -1;
            }
            b = nb_d;
        }
    }
    return a;
}

/* Per-candidate visit cap for cold-rejoin backward walks so overlapping
 * nested-exception regions stay bounded; exceeding the cap conservatively
 * leaves cold_rejoin_safe[bi] == 0. */
static const uint32_t mj_cold_rejoin_visit_cap = 512u;

static void
mj_dom_analyze_cold_rejoin_one(MJMethod *m, MJDomTree *dt, uint32_t bi,
                               const uint8_t *is_cold,
                               const uint32_t *ap_off, const uint32_t *ap_edges,
                               const uint8_t *is_ext, uint8_t *cold_vis,
                               uint8_t *hot_vis, uint32_t *cold_q, uint32_t *hot_q,
                               MJSlotSet local_set, uint8_t *sum_done)
{
    uint32_t nb = dt->nb;
    int32_t d = dt->idom[bi];
    if (d < 0 || (uint32_t)d == dt->root || (uint32_t)d >= nb || is_cold[d]) {
        return;
    }
    uint32_t cqh = 0, cqt = 0;
    uint32_t hqh = 0, hqt = 0;
    uint32_t hgp[32];
    int nhgp = 0;
    for (uint32_t pi = ap_off[bi]; pi < ap_off[bi + 1]; pi++) {
        uint32_t p = ap_edges[pi];
        if (is_cold[p]) {
            if (!cold_vis[p]) {
                if (cqt >= mj_cold_rejoin_visit_cap) {
                    goto cleanup;
                }
                cold_vis[p] = 1;
                cold_q[cqt++] = p;
            }
        }
        else if (mj_dom_first_guard_k_for_target(&m->blocks[p], (int32_t)bi) <
                 m->blocks[p].ir->nins)
        {
            int dup = 0;
            for (int hi = 0; hi < nhgp; hi++) {
                if (hgp[hi] == p) {
                    dup = 1;
                    break;
                }
            }
            if (!dup) {
                if (nhgp >= 32) {
                    goto cleanup;
                }
                hgp[nhgp++] = p;
            }
        }
    }
    if (cqt == 0 && nhgp == 0) {
        return;
    }
    for (int hi = 0; hi < nhgp; hi++) {
        uint32_t p = hgp[hi];
        if (dt->rpo_idx[p] < 0) {
            goto cleanup;
        }
        if (!mj_dom_dominates(dt, (uint32_t)d, p)) {
            d = mj_dom_find_lca(dt, d, (int32_t)p);
            if (d < 0 || (uint32_t)d == dt->root || is_cold[d]) {
                goto cleanup;
            }
        }
    }
    /* First walk cold preds of bi to find the lowest common dominator d of bi
     * and all hot entries into the cold region (handles diamond C-call blocks
     * like B9 -> {B12->B14->B18, [cold] B15} -> B19 where idom[19]=18 < B9). */
    for (uint32_t ci = 0; ci < cqt; ci++) {
        uint32_t c = cold_q[ci];
        if (is_ext[c]) {
            goto cleanup;
        }
        for (uint32_t pi = ap_off[c]; pi < ap_off[c + 1]; pi++) {
            uint32_t p = ap_edges[pi];
            if (is_cold[p]) {
                if (!cold_vis[p]) {
                    if (cqt >= mj_cold_rejoin_visit_cap) {
                        goto cleanup;
                    }
                    cold_vis[p] = 1;
                    cold_q[cqt++] = p;
                }
            }
            else {
                if (dt->rpo_idx[p] < 0) {
                    goto cleanup;
                }
                if (!mj_dom_dominates(dt, (uint32_t)d, p)) {
                    d = mj_dom_find_lca(dt, d, (int32_t)p);
                    if (d < 0 || (uint32_t)d == dt->root || is_cold[d]) {
                        goto cleanup;
                    }
                }
            }
        }
    }
    MJSlotSet kill_slots = mj_slotset_empty();
    uint8_t kill_heap = 0;
    const MJBlock *db = &m->blocks[d];
    uint32_t min_d_guard_k = db->ir->nins;
    for (int hi = 0; hi < nhgp; hi++) {
        uint32_t p = hgp[hi];
        if (!mj_dom_dominates(dt, (uint32_t)d, p)) {
            goto cleanup;
        }
        if (p == (uint32_t)d) {
            uint32_t gk = mj_dom_first_guard_k_for_target(db, (int32_t)bi);
            if (gk < min_d_guard_k) {
                min_d_guard_k = gk;
            }
        }
        else if (!hot_vis[p]) {
            hot_vis[p] = 1;
            hot_q[hqt++] = p;
        }
    }
    while (cqh < cqt || hqh < hqt) {
        if (cqt + hqt > mj_cold_rejoin_visit_cap) {
            goto cleanup;
        }
        if (cqh < cqt) {
            uint32_t c = cold_q[cqh++];
            if (is_ext[c]) {
                goto cleanup;
            }
            mj_dom_ensure_block_summary(m, dt, c, local_set, sum_done);
            mj_slotset_union(&kill_slots, &dt->blk_writes_slot[c]);
            kill_heap |= dt->blk_may_mutate_heap[c];
            for (uint32_t pi = ap_off[c]; pi < ap_off[c + 1]; pi++) {
                uint32_t p = ap_edges[pi];
                if (is_cold[p]) {
                    if (!cold_vis[p]) {
                        if (cqt + hqt >= mj_cold_rejoin_visit_cap) {
                            goto cleanup;
                        }
                        cold_vis[p] = 1;
                        cold_q[cqt++] = p;
                    }
                    continue;
                }
                if (dt->rpo_idx[p] < 0 || !mj_dom_dominates(dt, (uint32_t)d, p)) {
                    goto cleanup;
                }
                if (p == (uint32_t)d) {
                    uint32_t gk = mj_dom_first_guard_k_for_target(db, (int32_t)c);
                    if (gk < min_d_guard_k) {
                        min_d_guard_k = gk;
                    }
                }
                else if (!hot_vis[p]) {
                    if (cqt + hqt >= mj_cold_rejoin_visit_cap) {
                        goto cleanup;
                    }
                    hot_vis[p] = 1;
                    hot_q[hqt++] = p;
                }
            }
            continue;
        }
        uint32_t h = hot_q[hqh++];
        if (dt->is_must_ext[h]) {
            goto cleanup;
        }
        mj_dom_ensure_block_summary(m, dt, h, local_set, sum_done);
        mj_slotset_union(&kill_slots, &dt->blk_writes_slot[h]);
        kill_heap |= dt->blk_may_mutate_heap[h];
        if (dt->is_cold_rejoin[h]) {
            for (uint32_t pi = ap_off[h]; pi < ap_off[h + 1]; pi++) {
                uint32_t p = ap_edges[pi];
                if (is_cold[p] && !cold_vis[p]) {
                    if (cqt + hqt >= mj_cold_rejoin_visit_cap) {
                        goto cleanup;
                    }
                    cold_vis[p] = 1;
                    cold_q[cqt++] = p;
                }
            }
        }
        for (uint32_t pi = dt->pred_off[h]; pi < dt->pred_off[h + 1]; pi++) {
            uint32_t p = dt->pred_edges[pi];
            if (p == (uint32_t)d) {
                uint32_t gk = mj_dom_first_guard_k_for_target(db, (int32_t)h);
                if (gk < min_d_guard_k) {
                    min_d_guard_k = gk;
                }
                continue;
            }
            if (p == dt->root || p >= nb || dt->rpo_idx[p] < 0 ||
                !mj_dom_dominates(dt, (uint32_t)d, p)) {
                goto cleanup;
            }
            if (!hot_vis[p]) {
                if (cqt + hqt >= mj_cold_rejoin_visit_cap) {
                    goto cleanup;
                }
                hot_vis[p] = 1;
                hot_q[hqt++] = p;
            }
        }
    }
    int d_guard_enters = (min_d_guard_k < db->ir->nins);
    if (d_guard_enters) {
        mj_dom_ensure_block_summary(m, dt, (uint32_t)d, local_set, sum_done);
        mj_slotset_union(&kill_slots, &dt->blk_writes_slot[d]);
        kill_heap |= dt->blk_may_mutate_heap[d];
    }
    dt->cold_rejoin_safe[bi] = 1;
    dt->cold_rejoin_dom[bi] = d;
    dt->cold_rejoin_from_out[bi] = d_guard_enters ? 0 : 1;
    if (d_guard_enters && min_d_guard_k > 0 && min_d_guard_k <= UINT16_MAX) {
        dt->cold_rejoin_dom_k[bi] = (uint16_t)min_d_guard_k;
        dt->has_cold_dom_k = 1;
    }
    dt->cold_kill_slots[bi] = kill_slots;
    dt->cold_kill_heap[bi] = kill_heap;
#ifndef NDEBUG
    /* Structural cross-check: every block x in cold_vis U hot_vis U {bi}
     * targeted by a guard in d = cold_rejoin_dom[bi] must satisfy
     * cold_rejoin_from_out[bi] == 0 && cold_rejoin_dom_k[bi] <= first_guard_k(d, x). */
    {
        uint32_t nins_d = db->ir->nins;
        uint32_t gk_bi = mj_dom_first_guard_k_for_target(db, (int32_t)bi);
        if (gk_bi < nins_d) {
            assert(dt->cold_rejoin_from_out[bi] == 0);
            assert((uint32_t)dt->cold_rejoin_dom_k[bi] <= gk_bi);
        }
        for (uint32_t ci = 0; ci < cqt; ci++) {
            uint32_t gk = mj_dom_first_guard_k_for_target(db, (int32_t)cold_q[ci]);
            if (gk < nins_d) {
                assert(dt->cold_rejoin_from_out[bi] == 0);
                assert((uint32_t)dt->cold_rejoin_dom_k[bi] <= gk);
            }
        }
        for (uint32_t hi = 0; hi < hqt; hi++) {
            uint32_t gk = mj_dom_first_guard_k_for_target(db, (int32_t)hot_q[hi]);
            if (gk < nins_d) {
                assert(dt->cold_rejoin_from_out[bi] == 0);
                assert((uint32_t)dt->cold_rejoin_dom_k[bi] <= gk);
            }
        }
    }
#endif
cleanup:
    (void)mj_work(m, (uint64_t)cqt + (uint64_t)hqt + 1u);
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
                            const uint8_t *is_ext, MJSlotSet local_set,
                            uint8_t *sum_done, uint8_t *scratch)
{
    uint32_t nb = dt->nb;
    size_t kill_bytes = (size_t)nb * sizeof(MJSlotSet);
    size_t dom_bytes = (size_t)nb * sizeof(int32_t);
    size_t domk_bytes = (size_t)nb * sizeof(uint16_t);
    size_t total_bytes = kill_bytes + dom_bytes + domk_bytes + (size_t)nb * 3u;
    uint8_t *slab = _PyJitZone_Alloc(&m->zone, total_bytes);
    if (slab == NULL) {
        return -1;
    }
    memset(slab, 0, total_bytes);
    dt->cold_kill_slots = (MJSlotSet *)slab;
    dt->cold_rejoin_dom = (int32_t *)(slab + kill_bytes);
    dt->cold_rejoin_dom_k = (uint16_t *)(slab + kill_bytes + dom_bytes);
    dt->cold_rejoin_safe = slab + kill_bytes + dom_bytes + domk_bytes;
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
            if (m->budget.exhausted) {
                return MJ_PASS_BUDGET;
            }
            mj_dom_analyze_cold_rejoin_one(m, dt, bi, is_cold, ap_off, ap_edges,
                                           is_ext, cold_vis, hot_vis, cold_q, hot_q,
                                           local_set, sum_done);
        }
    }
    return m->budget.exhausted ? MJ_PASS_BUDGET : 0;
}

static int
mj_dom_build_impl(MJMethod *m, MJDomTree *dt, int flags, int structural_loops)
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
    int loops_only = (flags == MJ_DOM_F_LOOPS);
    int has_hot_back_id = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        const MJBlock *b = &m->blocks[bi];
        if (b->is_cold) {
            continue;
        }
        nhot_raw++;
        if (loops_only && !has_hot_back_id) {
            int32_t raw[MJ_MAX_CASES];
            int nr = 0;
            _PyMethodJit_BlockSuccs(b, raw, &nr);
            for (int i = 0; i < nr; i++) {
                int32_t s = raw[i];
                if (s >= 0 && !m->blocks[s].is_cold && (uint32_t)s <= bi) {
                    has_hot_back_id = 1;
                    break;
                }
            }
            if (!has_hot_back_id) {
                for (uint16_t g = 0; g < b->nguards; g++) {
                    int32_t gt = b->guard_targets[g];
                    if (gt >= 0 && !m->blocks[gt].is_cold && (uint32_t)gt <= bi) {
                        has_hot_back_id = 1;
                        break;
                    }
                }
            }
        }
        else if (!loops_only && nhot_raw >= 3) {
            break;
        }
    }
    if (nhot_raw < 3 ||
        (loops_only && !has_hot_back_id &&
         !(structural_loops && (m->nsites > 0 || m->nviter_loops > 0))))
    {
        return 0;
    }
    if (!mj_budget_take_dom_build(m)) {
        return MJ_PASS_BUDGET;
    }

    /* Single coalesced zone slab for all core dominator/CFG arrays, Euler-tour
     * timestamps (dom_pre/dom_post), a dense is_cold[nb] byte table (avoids
     * MJBlock-stride random reads), and the reusable scratch buffer. */
    size_t n1 = (size_t)(nb + 1);
    size_t scratch_bytes = n1 * (3u * sizeof(uint32_t) + 1u);
    size_t core_u32 = 5u * n1 + (size_t)(nb + 2);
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
    dt->dom_pre = u32p;                    u32p += n1;
    dt->dom_post = u32p;                   u32p += n1;
    dt->pred_off = u32p;                   u32p += (size_t)(nb + 2);
    dt->euler_scratch = (uint32_t *)scratch;
    memset(dt->dom_pre, 0, n1 * 2u * sizeof(uint32_t));
    uint8_t *u8p = (uint8_t *)u32p;
    dt->reach = u8p;                       u8p += nb;
    dt->is_must_ext = u8p;                 u8p += nb;
    dt->is_cold_rejoin = u8p;              u8p += nb;
    dt->is_jw_hdr = u8p;                   u8p += nb;
    uint8_t *is_cold = u8p;

    mj_compute_reachable(m, MJ_REACH_ALL, dt->reach, (uint32_t *)scratch);
    memset(dt->is_must_ext, 0, (size_t)nb);
    memset(dt->is_jw_hdr, 0, (size_t)nb);
    uint32_t nhot = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        const MJBlock *b = &m->blocks[bi];
        uint8_t c = b->is_cold;
        is_cold[bi] = c;
        if (!dt->reach[bi]) {
            continue;
        }
        if (!c) {
            nhot++;
        }
        if (b->term == MJ_TERM_JUMP_WARM && b->succ[0] >= 0) {
            uint32_t tw = b->u.jump_warm.target;
            uint32_t jw = b->u.jump_warm.word;
            int32_t teb = (tw < m->nwords && m->winfo[tw].lowered)
                ? m->winfo[tw].entry_block : -1;
            int has_gap = 0;
            for (uint32_t u = tw; u < jw; ) {
                if (m->winfo[u].is_head && !m->winfo[u].lowered) {
                    has_gap = 1;
                    break;
                }
                uint32_t wl = (uint32_t)_PyIR_WordLength(m->words[u]);
                u += wl ? wl : 1;
            }
            if (has_gap && !structural_loops) {
                /* _PyJit_WarmBackedge resumes at Jump.Warm itself when a loop
                 * has an unlowered word; keep both Jump.Warm and header (plus
                 * any LICM preheader installed as winfo[tw].entry_block) open. */
                dt->is_must_ext[bi] = 1;
                dt->is_must_ext[b->succ[0]] = 1;
                if (teb >= 0 && (uint32_t)teb < nb && dt->reach[teb] &&
                    !m->blocks[teb].no_ext_entry)
                {
                    dt->is_must_ext[teb] = 1;
                }
            }
            else {
                if (!m->blocks[b->succ[0]].is_cold) {
                    dt->is_jw_hdr[b->succ[0]] = 1;
                }
                /* If LICM already installed a preheader as winfo[tw].entry_block
                 * (with py_word == -1), treat it as a Jump.Warm external entry
                 * so post-LICM dom_opt filters its facts to guardable ones and
                 * entry_adapters wraps it before folding any preheader guards. */
                if (teb >= 0 && (uint32_t)teb < nb && dt->reach[teb] &&
                    !m->blocks[teb].is_cold && !m->blocks[teb].no_ext_entry)
                {
                    dt->is_jw_hdr[teb] = 1;
                }
            }
        }
    }
    if (nhot < 3) {
        return 0;
    }

    int any_cold_rejoin = mj_dom_mark_must_ext(
        m, dt->reach, dt->nb, is_cold, dt->is_must_ext, dt->is_cold_rejoin,
        dt->is_jw_hdr, structural_loops);
    uint32_t *hsucc_off = NULL;
    int32_t *hsucc_edges = NULL;
    if (mj_dom_build_hot_succs(m, dt, is_cold, structural_loops,
                               &hsucc_off, &hsucc_edges) < 0)
    {
        return -1;
    }
    mj_dom_compute_rpo(dt, is_cold, hsucc_off, hsucc_edges, scratch);
    int cfg_has_be = 0;
    if (dt->nrpo < 4 ||
        mj_dom_build_preds(m, dt, is_cold, hsucc_off, hsucc_edges,
                           scratch, &cfg_has_be) < 0) {
        return 0;
    }

    int want_loops = (flags & MJ_DOM_F_LOOPS) != 0;
    int want_cr = (flags & MJ_DOM_F_COLD_REJOINS) != 0;
    int want_sum = (flags & MJ_DOM_F_SUMMARY) != 0;
    int has_be = want_loops ? cfg_has_be : 0;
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
        if (!_PyMethodOpt_DomComputeIdom(dt, cfg_has_be)) {
            /* Fail closed when dominator fixed point does not converge. */
            dt->idom[dt->root] = -1;
            return 0;
        }
    }
    else {
        dt->idom[dt->root] = cfg_has_be ? -2 : -1;
        return 1;
    }
    int need_sum = want_sum && (has_be || has_cold_rejoin);
    uint8_t *sum_done = NULL;
    MJSlotSet local_set = mj_slotset_empty();
    if (need_sum || has_be) {
        size_t eff_bytes =
            (need_sum ? (size_t)nb * (sizeof(MJSlotSet) + 2u) : 0u) +
            (has_be ? (size_t)nb * (sizeof(int32_t) + sizeof(int16_t)) : 0u);
        uint8_t *eff_slab = _PyJitZone_Alloc(&m->zone, eff_bytes);
        if (eff_slab == NULL) {
            return -1;
        }
        uint8_t *ep = eff_slab;
        if (need_sum) {
            dt->blk_writes_slot = (MJSlotSet *)ep;
            memset(dt->blk_writes_slot, 0, (size_t)nb * sizeof(MJSlotSet));
            ep += (size_t)nb * sizeof(MJSlotSet);
        }
        if (has_be) {
            dt->loop_hdr = (int32_t *)ep;
            ep += (size_t)nb * sizeof(int32_t);
            dt->loop_id_of_hdr = (int16_t *)ep;
            ep += (size_t)nb * sizeof(int16_t);
        }
        if (need_sum) {
            dt->blk_may_mutate_heap = ep;
            memset(dt->blk_may_mutate_heap, 0, (size_t)nb);
            ep += (size_t)nb;
            sum_done = ep;
            memset(sum_done, 0, (size_t)nb);
            int nfixed = (m->code != NULL) ? _PyCode_IRFixed(m->code) : MJ_DEAD_STORE_SLOTS;
            local_set = mj_slotset_from_nfixed(nfixed);
        }
    }
    uint32_t *ap_off = NULL, *ap_edges = NULL;
    uint8_t *is_ext = NULL;
    if (!structural_loops && any_cold_rejoin && (has_be || has_cold_rejoin)) {
        if (mj_dom_build_all_preds(m, dt, is_cold, scratch,
                                   &ap_off, &ap_edges, &is_ext) < 0) {
            return -1;
        }
    }
    if (has_be) {
        mj_dom_detect_loops(m, dt, is_cold, hsucc_off, hsucc_edges,
                            ap_off, ap_edges, local_set, sum_done, scratch);
        if (m->budget.exhausted) {
            return MJ_PASS_BUDGET;
        }
    }
    if (has_cold_rejoin) {
        int cr_rc = mj_dom_compute_cold_rejoins(m, dt, is_cold, ap_off, ap_edges,
                                                is_ext, local_set, sum_done, scratch);
        if (cr_rc < 0) {
            return cr_rc;
        }
    }
    return 1;
}

int
_PyMethodOpt_DomBuild(MJMethod *m, MJDomTree *dt, int flags)
{
    return mj_dom_build_impl(m, dt, flags, 0);
}

#if !defined(NDEBUG) || defined(Py_DEBUG)
static inline uint64_t
mj_dom_fp_mix(uint64_t h, uint64_t v)
{
    h ^= v;
    h *= 0x100000001b3ULL;
    return h;
}

/* Rule 49 (V49): CFG fingerprint covering block count, entry blocks, block
 * flags, terminators, succ[], guard_targets[], and MJ_BLOCK_AUX_EDGES. */
uint64_t
_PyMethodOpt_CfgFingerprint(const MJMethod *m)
{
    uint64_t h = 0xcbf29ce484222325ULL;
    h = mj_dom_fp_mix(h, m->nblocks);
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered) {
            h = mj_dom_fp_mix(h, (uint64_t)(uint32_t)m->winfo[w].entry_block);
        }
    }
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        const MJBlock *b = &m->blocks[bi];
        h = mj_dom_fp_mix(h, ((uint64_t)b->term << 24) |
                             ((uint64_t)b->is_cold << 16) |
                             ((uint64_t)b->no_ext_entry << 8) |
                             (uint64_t)b->nguards);
        int nsucc = _PyMethodOpt_BlockTermNSucc(b);
        for (int si = 0; si < nsucc; si++) {
            h = mj_dom_fp_mix(h, (uint64_t)(uint32_t)b->succ[si]);
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            h = mj_dom_fp_mix(h, (uint64_t)(uint32_t)b->guard_targets[g]);
        }
        int32_t aux[MJ_AUX_COUNT];
        (void)_PyMethodOpt_BlockAuxEdges(b, aux);
        for (int ai = 0; ai < MJ_AUX_COUNT; ai++) {
            h = mj_dom_fp_mix(h, (uint64_t)(uint32_t)aux[ai]);
        }
    }
    return h;
}
#endif

/* Refresh instruction-sensitive block/loop/cold-rejoin summaries on top of an
 * already-valid structural MJDomTree (same cfg_epoch, idom and loop headers
 * intact) without rebuilding reachability, RPO, preds, idom, or Euler tours. */
static int
mj_dom_refresh_summaries(MJMethod *m, MJDomTree *dt, int flags)
{
    uint32_t nb = dt->nb;
    int want_cr = (flags & MJ_DOM_F_COLD_REJOINS) != 0;
    int want_sum = (flags & MJ_DOM_F_SUMMARY) != 0;
    int has_be = (dt->nloops > 0);
    int any_cold_rejoin = 0;
    int has_cold_rejoin = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (dt->is_cold_rejoin[bi]) {
            any_cold_rejoin = 1;
            break;
        }
    }
    if (want_cr && any_cold_rejoin) {
        for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
            uint32_t bi = dt->rpo_order[ri];
            if (dt->is_cold_rejoin[bi] && !dt->is_must_ext[bi]) {
                has_cold_rejoin = 1;
                break;
            }
        }
    }
    dt->blk_writes_slot = NULL;
    dt->blk_may_mutate_heap = NULL;
    dt->cold_rejoin_safe = NULL;
    dt->cold_rejoin_from_out = NULL;
    dt->cold_rejoin_dom_k = NULL;
    dt->cold_rejoin_dom = NULL;
    dt->cold_kill_slots = NULL;
    dt->cold_kill_heap = NULL;
    dt->has_cold_dom_k = 0;

    int need_sum = want_sum && (has_be || has_cold_rejoin);
    if (!need_sum && !has_cold_rejoin) {
        return 1;
    }

    size_t n1 = (size_t)(nb + 1);
    size_t scratch_bytes = n1 * (3u * sizeof(uint32_t) + 1u);
    size_t sum_bytes = need_sum ? (size_t)nb * (sizeof(MJSlotSet) + 2u) : 0u;
    uint8_t *slab = _PyJitZone_Alloc(
        &m->zone, ((sum_bytes + (size_t)nb + 7u) & ~(size_t)7u) + scratch_bytes);
    if (slab == NULL) {
        return -1;
    }
    uint8_t *ep = slab;
    uint8_t *sum_done = NULL;
    MJSlotSet local_set = mj_slotset_empty();
    if (need_sum) {
        dt->blk_writes_slot = (MJSlotSet *)ep;
        memset(dt->blk_writes_slot, 0, (size_t)nb * sizeof(MJSlotSet));
        ep += (size_t)nb * sizeof(MJSlotSet);
        dt->blk_may_mutate_heap = ep;
        memset(dt->blk_may_mutate_heap, 0, (size_t)nb);
        ep += (size_t)nb;
        sum_done = ep;
        ep += (size_t)nb;
        memset(sum_done, 0, (size_t)nb);
        int nfixed = (m->code != NULL) ? _PyCode_IRFixed(m->code) : MJ_DEAD_STORE_SLOTS;
        local_set = mj_slotset_from_nfixed(nfixed);
    }
    uint8_t *is_cold = ep;
    for (uint32_t bi = 0; bi < nb; bi++) {
        is_cold[bi] = m->blocks[bi].is_cold;
    }
    uint8_t *scratch = slab + ((sum_bytes + (size_t)nb + 7u) & ~(size_t)7u);

    uint32_t *ap_off = NULL, *ap_edges = NULL;
    uint8_t *is_ext = NULL;
    if (any_cold_rejoin && (has_be || has_cold_rejoin)) {
        if (mj_dom_build_all_preds(m, dt, is_cold, scratch,
                                   &ap_off, &ap_edges, &is_ext) < 0) {
            return -1;
        }
    }
    if (has_be && need_sum) {
        uint32_t *wk = (uint32_t *)scratch;
        uint32_t *cold_q = wk + nb;
        uint8_t *in_this = (uint8_t *)(cold_q + nb);
        uint8_t *cold_mark = in_this + nb;
        memset(in_this, 0, (size_t)nb * 2u);
        for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
            uint32_t h = dt->rpo_order[ri];
            int16_t lid = dt->loop_id_of_hdr[h];
            if (lid < 0) {
                continue;
            }
            if (!mj_work(m, 1u)) {
                return MJ_PASS_BUDGET;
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
            mj_dom_ensure_block_summary(m, dt, h, local_set, sum_done);
            MJSlotSet ws = dt->blk_writes_slot[h];
            uint8_t mh = dt->blk_may_mutate_heap[h];
            while (qh < qt) {
                uint32_t x = wk[qh++];
                mj_dom_ensure_block_summary(m, dt, x, local_set, sum_done);
                mj_slotset_union(&ws, &dt->blk_writes_slot[x]);
                mh |= dt->blk_may_mutate_heap[x];
                for (uint32_t pi = dt->pred_off[x]; pi < dt->pred_off[x + 1]; pi++) {
                    uint32_t p = dt->pred_edges[pi];
                    if (p < nb && !in_this[p] && mj_dom_dominates(dt, h, p)) {
                        in_this[p] = 1;
                        wk[qt++] = p;
                    }
                }
            }
            if (!mj_work(m, (uint64_t)qt + 1u)) {
                return MJ_PASS_BUDGET;
            }
            MJSlotSet cold_ws = mj_slotset_empty();
            uint8_t cold_mh = 0;
            int ok = mj_dom_loop_cold_effects(m, dt, h, wk, qt, is_cold,
                                              ap_off, ap_edges, cold_mark, cold_q,
                                              local_set, sum_done,
                                              &cold_ws, &cold_mh);
            in_this[h] = 0;
            for (uint32_t qi = 0; qi < qt; qi++) {
                in_this[wk[qi]] = 0;
            }
            if (!ok) {
                return 0;
            }
            mj_slotset_union(&ws, &cold_ws);
            dt->loop_writes_slot[lid] = ws;
            dt->loop_may_mutate_heap[lid] = mh | cold_mh;
        }
    }
    if (has_cold_rejoin) {
        int cr_rc = mj_dom_compute_cold_rejoins(m, dt, is_cold, ap_off, ap_edges,
                                                is_ext, local_set, sum_done, scratch);
        if (cr_rc < 0) {
            return cr_rc;
        }
    }
    return 1;
}

int
_PyMethodOpt_DomGetCached(MJMethod *m, int flags, const MJDomTree **out_dt)
{
    *out_dt = NULL;
    MJAnalysisCache *ac = &m->an_cache;
    int need_non_idom = flags & ~MJ_DOM_F_IDOM;
    if (ac->dom_valid && ac->dom_epoch == m->cfg_epoch &&
        (ac->dom_flags & need_non_idom) == need_non_idom)
    {
        if ((flags & MJ_DOM_F_IDOM) && !ac->dom_has_idom) {
            if (_PyMethodOpt_DomComputeIdom(&ac->dt,
                                            ac->dt.idom[ac->dt.root] == -2))
            {
                ac->dom_has_idom = 1;
                ac->dom_flags |= MJ_DOM_F_IDOM;
            }
            else {
                ac->dt.idom[ac->dt.root] = -1;
                ac->dom_valid = 0;
                ac->dom_has_idom = 0;
                return 0;
            }
        }
#if !defined(NDEBUG) || defined(Py_DEBUG)
        assert(ac->dom_cfg_fp == _PyMethodOpt_CfgFingerprint(m));
#endif
        *out_dt = &ac->dt;
        return 1;
    }

    int build_flags = flags;
    if (ac->dom_valid && ac->dom_epoch == m->cfg_epoch) {
        build_flags |= ac->dom_flags;
        /* Fast summary-only refresh when structural CFG, IDOM, and loop
         * headers are already cached and only instruction-sensitive summaries
         * were invalidated by an IR-only pass. */
        int missing = build_flags & ~ac->dom_flags;
        if (ac->dom_has_idom &&
            (missing & ~(MJ_DOM_F_SUMMARY | MJ_DOM_F_COLD_REJOINS)) == 0 &&
            ((build_flags & MJ_DOM_F_LOOPS) == 0 ||
             (ac->dom_flags & MJ_DOM_F_LOOPS) != 0))
        {
            int refreshed = mj_dom_refresh_summaries(m, &ac->dt, build_flags);
            if (refreshed > 0) {
                ac->dom_flags = build_flags;
#if !defined(NDEBUG) || defined(Py_DEBUG)
                assert(ac->dom_cfg_fp == _PyMethodOpt_CfgFingerprint(m));
#endif
                *out_dt = &ac->dt;
                return 1;
            }
            if (refreshed < 0) {
                ac->dom_valid = 0;
                ac->dom_has_idom = 0;
                return refreshed;
            }
        }
    }
    ac->dom_valid = 0;
    ac->dom_has_idom = 0;
    int built = _PyMethodOpt_DomBuild(m, &ac->dt, build_flags);
    if (built <= 0) {
        return built;
    }
    ac->dom_valid = 1;
    ac->dom_epoch = m->cfg_epoch;
    ac->dom_flags = build_flags;
    ac->dom_has_idom = (ac->dt.idom[ac->dt.root] >= 0) ? 1 : 0;
#if !defined(NDEBUG) || defined(Py_DEBUG)
    ac->dom_cfg_fp = _PyMethodOpt_CfgFingerprint(m);
#endif
    *out_dt = &ac->dt;
    return 1;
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
    if (mj_dom_build_impl(m, &dt, MJ_DOM_F_LOOPS, 1) <= 0 || dt.nloops == 0) {
        return;
    }
    /* Single-loop fast path: dt.loop_hdr already records exact membership
     * with no nesting, avoiding a redundant second BFS over the loop body. */
    if (dt.nloops == 1) {
        for (uint32_t ri = 1; ri < dt.nrpo; ri++) {
            uint32_t bi = dt.rpo_order[ri];
            if (dt.loop_hdr[bi] >= 0 && !m->blocks[bi].is_cold) {
                m->blocks[bi].loop_depth = 1;
                m->blocks[bi].loop_id = 0;
            }
        }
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

/* Compute bitmask of plain CO_FAST_LOCAL parameter slots [0..nparams) that are
 * never written, evicted, or address-taken by this method's IR words or blocks. */
uint64_t
_PyMethodOpt_ComputeRoSlots(const MJMethod *m)
{
    PyCodeObject *co = m->code;
    if (co == NULL || !(co->co_flags & CO_OPTIMIZED)) {
        return 0;
    }
    int nlocals = co->co_nlocalsplus;
    if (nlocals > MJ_DOM_MAX_SLOTS) {
        nlocals = MJ_DOM_MAX_SLOTS;
    }
    int nparams = co->co_argcount + co->co_kwonlyargcount +
                  ((co->co_flags & CO_VARARGS) ? 1 : 0) +
                  ((co->co_flags & CO_VARKEYWORDS) ? 1 : 0);
    if (nparams > nlocals) {
        nparams = nlocals;
    }
    if (nparams <= 0) {
        return 0;
    }
    uint64_t ro = 0;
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
    for (uint32_t bi = 0; bi < m->nblocks && ro != 0; bi++) {
        const MJBlock *b = &m->blocks[bi];
        const _PyJitIR *ir = b->ir;
        int is_cold_retire = (b->is_cold &&
                              ((b->term == MJ_TERM_CASES &&
                                b->u.cases.call_op == _PyJIT_OP_own_RetireFixed) ||
                               b->term == MJ_TERM_EXIT_RAISE));
        int seen_depart = 0;
        for (uint32_t k = 0; k < ir->nins && ro != 0; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->op == _PyJIT_OP_frame_MarkDeparture) {
                seen_depart = 1;
                continue;
            }
            if (!seen_depart && !is_cold_retire &&
                ins->op == _PyJIT_OP_frame_SlotAddr)
            {
                int precise = 1;
                uint64_t kill = 0;
                for (uint32_t u = k + 1; u < ir->nins && precise; u++) {
                    const _PyJitIns *ui = &ir->ins[u];
                    const _PyJitRef *ua = _PyJitIR_Operands(ir, ui);
                    int uses_k = 0;
                    for (uint8_t ai = 0; ai < ui->nargs; ai++) {
                        if (ua[ai] == (_PyJitRef)k) {
                            uses_k = 1;
                            break;
                        }
                    }
                    if (!uses_k) {
                        continue;
                    }
                    if (ui->op == _PyJIT_OP_obj_AddressAt && ui->nargs == 2 &&
                        ua[0] == (_PyJitRef)k && ua[1] < u &&
                        ir->ins[ua[1]].op == _PyJIT_OP_core_Const &&
                        ir->ins[ua[1]].imm >= 0 &&
                        (ir->ins[ua[1]].imm % (int64_t)sizeof(PyValue)) == 0)
                    {
                        int64_t sl = ir->ins[ua[1]].imm / (int64_t)sizeof(PyValue);
                        if (sl < nparams) {
                            kill |= (1ULL << sl);
                        }
                    }
                    else {
                        precise = 0;
                    }
                }
                if (precise) {
                    ro &= ~kill;
                }
                else {
                    ro = 0;
                }
                continue;
            }
            if (ins->op == _PyJIT_OP_obj_AddressAt &&
                ins->field == _PyJIT_FIELD_Frame_slots) {
                if (ins->imm >= 0 && ins->imm < nparams) {
                    ro &= ~(1ULL << ins->imm);
                }
                else {
                    ro = 0;
                }
                continue;
            }
            if (!seen_depart && !is_cold_retire &&
                _PyJitOp_IsRawMem(ins->op) && _PyJitOp_IsStore(ins->op) &&
                ins->nargs >= 1)
            {
                _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
                if (base < ir->nins && ir->ins[base].op == _PyJIT_OP_core_Frame) {
                    ro = 0;
                    continue;
                }
            }
            if (!seen_depart && !is_cold_retire &&
                ins->op == _PyJIT_OP_frame_WriteSlot) {
                int wslot = -1;
                if (mj_is_cur_frame_slot_store(ir, ins, &wslot)) {
                    if (wslot < nparams) {
                        ro &= ~(1ULL << wslot);
                    }
                }
                else if (ins->nargs >= 1 &&
                         _PyJitIR_Operands(ir, ins)[0] < ir->nins &&
                         ir->ins[_PyJitIR_Operands(ir, ins)[0]].op == _PyJIT_OP_core_Frame) {
                    ro = 0;
                }
            }
        }
    }
    return ro;
}

static int
mj_dom_parse_field_const_guard(const _PyJitIR *ir, uint16_t cmp_op,
                               _PyJitRef lhs, int64_t imm, MJGuardFact *out)
{
    if (lhs >= ir->nins) {
        return 0;
    }
    uint64_t mask = 0;
    if ((cmp_op == _PyJIT_OP_arith_Eq || cmp_op == _PyJIT_OP_arith_Ne) &&
        ir->ins[lhs].op == _PyJIT_OP_arith_And)
    {
        _PyJitRef inner = _PyJIT_NO_REF;
        int64_t mval = 0;
        if (!_PyMethodOpt_DomExtractCmpConst(ir, &ir->ins[lhs], &inner, &mval) ||
            mval == 0 || inner >= lhs)
        {
            return 0;
        }
        mask = (uint64_t)mval;
        lhs = inner;
    }
    const _PyJitIns *li = &ir->ins[lhs];
    if (!_PyJitOp_IsFieldOp(li->op) || !_PyJitOp_IsLoad(li->op) ||
        li->nargs != 1 || li->imm >= 0 ||
        li->field >= _PyJIT_FIELD_COUNT)
    {
        return 0;
    }
    _PyJitRef base = _PyJitIR_Operands(ir, li)[0];
    if (base >= lhs) {
        return 0;
    }
    uint16_t base_field = _PyJIT_FIELD_COUNT;
    _PyJitRef obj_r = base;
    if (_PyJitOp_IsFieldOp(ir->ins[base].op) && _PyJitOp_IsLoad(ir->ins[base].op) &&
        ir->ins[base].nargs == 1 && ir->ins[base].imm < 0 &&
        ir->ins[base].field < _PyJIT_FIELD_COUNT)
    {
        _PyJitRef b2 = _PyJitIR_Operands(ir, &ir->ins[base])[0];
        if (b2 < base) {
            base_field = ir->ins[base].field;
            obj_r = b2;
        }
    }
    out->kind = MJ_GFACT_FIELD_CONST;
    out->val_ref = _PyMethodOpt_DomUnwrapAsObj(ir, obj_r);
    out->uval = (uint64_t)imm;
    out->mask = mask;
    out->field = li->field;
    out->base_field = base_field;
    out->cmp_op = cmp_op;
    out->field_rep = li->rep;
    return 1;
}

int
_PyMethodOpt_ParseGuardFact(const MJMethod *m, const _PyJitIR *ir,
                            _PyJitRef cond, MJGuardFact *out)
{
    out->kind = MJ_GFACT_NONE;
    out->val_ref = _PyJIT_NO_REF;
    out->uval = 0;
    out->mask = 0;
    out->field = _PyJIT_FIELD_COUNT;
    out->base_field = _PyJIT_FIELD_COUNT;
    out->cmp_op = 0;
    out->field_rep = _PyJIT_REP_NONE;
    if (cond >= ir->nins) {
        return 0;
    }
    const _PyJitIns *ci = &ir->ins[cond];
    _PyJitRef lhs = _PyJIT_NO_REF;
    int64_t imm = 0;
    if (ci->op == _PyJIT_OP_arith_Ne) {
        if (!_PyMethodOpt_DomExtractCmpConst(ir, ci, &lhs, &imm) ||
            lhs >= ir->nins)
        {
            return 0;
        }
        if (imm == 0 &&
            ir->ins[lhs].op == _PyJIT_OP_mem_Load8 &&
            ir->ins[lhs].imm == 0 && ir->ins[lhs].nargs == 1)
        {
            _PyJitRef ptr = _PyJitIR_Operands(ir, &ir->ins[lhs])[0];
            if (ptr < lhs && ir->ins[ptr].op == _PyJIT_OP_core_Const) {
                uintptr_t addr = (uintptr_t)ir->ins[ptr].imm;
                if (m->globals_cell != NULL &&
                    addr == (uintptr_t)&m->globals_cell->valid)
                {
                    out->kind = MJ_GFACT_GLOBALS_VALID;
                    return 1;
                }
                if (m->builtins_cell != NULL &&
                    addr == (uintptr_t)&m->builtins_cell->valid)
                {
                    out->kind = MJ_GFACT_BUILTINS_VALID;
                    return 1;
                }
            }
            return 0;
        }
        return mj_dom_parse_field_const_guard(ir, _PyJIT_OP_arith_Ne,
                                              lhs, imm, out);
    }
    if (ci->op == _PyJIT_OP_arith_LtU) {
        if (ci->nargs != 2) {
            return 0;
        }
        const _PyJitRef *ca = _PyJitIR_Operands(ir, ci);
        if (ca[0] >= ir->nins || ca[1] >= ir->nins ||
            ir->ins[ca[1]].op != _PyJIT_OP_core_Const)
        {
            return 0;
        }
        return mj_dom_parse_field_const_guard(ir, _PyJIT_OP_arith_LtU,
                                              ca[0], ir->ins[ca[1]].imm, out);
    }
    if (ci->op != _PyJIT_OP_arith_Eq ||
        !_PyMethodOpt_DomExtractCmpConst(ir, ci, &lhs, &imm) ||
        lhs >= ir->nins)
    {
        return 0;
    }
    const _PyJitIns *li = &ir->ins[lhs];
    if (li->op == _PyJIT_OP_obj_LoadField && li->nargs == 1) {
        _PyJitRef base = _PyJitIR_Operands(ir, li)[0];
        if (base < lhs) {
            switch (li->field) {
                case _PyJIT_FIELD_Object_type:
                    if (imm != 0) {
                        out->kind = MJ_GFACT_EXACT_TYPE;
                        out->val_ref = _PyMethodOpt_DomUnwrapAsObj(ir, base);
                        out->uval = (uint64_t)imm;
                        return 1;
                    }
                    return 0;
                case _PyJIT_FIELD_Type_version:
                    if (imm > 0 && imm <= UINT32_MAX &&
                        ir->ins[base].op == _PyJIT_OP_obj_LoadField &&
                        ir->ins[base].field == _PyJIT_FIELD_Object_type &&
                        ir->ins[base].nargs == 1)
                    {
                        _PyJitRef obj_r = _PyJitIR_Operands(ir, &ir->ins[base])[0];
                        out->kind = MJ_GFACT_TYPE_VERSION;
                        out->val_ref = _PyMethodOpt_DomUnwrapAsObj(ir, obj_r);
                        out->uval = (uint64_t)(uint32_t)imm;
                        return 1;
                    }
                    return 0;
                case _PyJIT_FIELD_InlineValues_shape:
                    if (imm != 0 &&
                        ir->ins[base].op == _PyJIT_OP_obj_AddressAt &&
                        ir->ins[base].nargs >= 1)
                    {
                        _PyJitRef obj_r = _PyJitIR_Operands(ir, &ir->ins[base])[0];
                        out->kind = MJ_GFACT_SHAPE;
                        out->val_ref = _PyMethodOpt_DomUnwrapAsObj(ir, obj_r);
                        out->uval = (uint64_t)imm;
                        return 1;
                    }
                    return 0;
                case _PyJIT_FIELD_Function_globals:
                    if (m->compile_globals != NULL &&
                        (uintptr_t)imm == (uintptr_t)m->compile_globals &&
                        ir->ins[base].op == _PyJIT_OP_frame_LoadHdr &&
                        ir->ins[base].field == _PyJIT_FIELD_Frame_funcobj &&
                        ir->ins[base].nargs == 1)
                    {
                        _PyJitRef fr = _PyJitIR_Operands(ir, &ir->ins[base])[0];
                        if (fr < base && ir->ins[fr].op == _PyJIT_OP_core_Frame) {
                            out->kind = MJ_GFACT_GLOBALS_DICT;
                            return 1;
                        }
                    }
                    return 0;
                case _PyJIT_FIELD_Function_builtins:
                    if (m->compile_builtins != NULL &&
                        (uintptr_t)imm == (uintptr_t)m->compile_builtins &&
                        ir->ins[base].op == _PyJIT_OP_frame_LoadHdr &&
                        ir->ins[base].field == _PyJIT_FIELD_Frame_funcobj &&
                        ir->ins[base].nargs == 1)
                    {
                        _PyJitRef fr = _PyJitIR_Operands(ir, &ir->ins[base])[0];
                        if (fr < base && ir->ins[fr].op == _PyJIT_OP_core_Frame) {
                            out->kind = MJ_GFACT_BUILTINS_DICT;
                            return 1;
                        }
                    }
                    return 0;
                default:
                    break;
            }
        }
    }
    return mj_dom_parse_field_const_guard(ir, _PyJIT_OP_arith_Eq,
                                          lhs, imm, out);
}

#endif  /* _PY_JIT_SUPPORTED */
