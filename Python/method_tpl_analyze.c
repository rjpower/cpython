/* Template-level SCCP, reachability, hot/cold classification, liveness,
 * and tail-duplication analyzer for the method JIT
 * (Python/method_tpl_analyze.c). */

#include "Python.h"
#include "pycore_code.h"
#include "pycore_frame.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_jit_ir.h"
#include "pycore_jit_pass.h"
#include "pycore_trace.h"

#ifdef _PY_JIT_SUPPORTED

#include "method_expand_internal.h"

/* Return how many outgoing template edges op uses (excluding edges we redirect
 * to INTERPRET rather than lowering the template target). */
int
_PyMethodJit_TplOpActiveEdges(const _PyTraceTplOp *op)
{
    if (op->code == _PyTRACE_TPL_BRANCH) {
        return 2;
    }
    if (op->code == _PyTRACE_TPL_GOTO) {
        return 1;
    }
    if (op->code == _PyTRACE_TPL_CASES) {
        const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
        if (info->lowering == _PyJIT_LOWER_MACHINE) {
            return (info->ncases == 2 && info->cases[1] == _PyJIT_REP_NONE) ? 2 : 1;
        }
        return op->flags;
    }
    return 0;
}

/* Helper: whether edge ei of op in block bi is an inlineable hot-continuation
 * edge (either GOTO, constant BRANCH, machine-CASES case 0, frame.Unobserved
 * case 0, BRANCH(cond ? dst : pure_miss), or BRANCH(cond ? cold : hot)). */
int
_PyMethodJit_WcIsInlineEdge(const WordCtx *wc, int bi, const _PyTraceTplOp *op, int ei)
{
    const _PyTraceTpl *t = wc->tpl;
    if (op->code == _PyTRACE_TPL_GOTO) {
        return ei == 0;
    }
    if (op->code == _PyTRACE_TPL_CASES) {
        if (ei != 0) {
            return 0;
        }
        if (_PyJit_Ops[op->op].lowering == _PyJIT_LOWER_MACHINE) {
            return 1;
        }
        if ((op->op == _PyJIT_OP_frame_Unobserved ||
             op->op == _PyJIT_OP_fb_PolyMethod ||
             op->op == _PyJIT_OP_fb_PolyInstance ||
             mj_is_poly_shape_op(op->op)) && op->flags == 2) {
            const _PyTraceTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
            const _PyTraceTplEdge *e1 = TPL_EDGE(t, op->aux + 1);
            return e0->nargs == 0 && e1->nargs == 0;
        }
        return 0;
    }
    if (op->code == _PyTRACE_TPL_BRANCH) {
        if (wc->tb_branch_const[bi] >= 0) {
            return ei == wc->tb_branch_const[bi];
        }
        const _PyTraceTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
        const _PyTraceTplEdge *e1 = TPL_EDGE(t, op->aux + 1);
        int e0_miss = (e0->block == _PyTRACE_TPL_NO_BLOCK || wc->tb_pure_miss[e0->block]);
        int e1_miss = (e1->block == _PyTRACE_TPL_NO_BLOCK || wc->tb_pure_miss[e1->block]);
        if (ei == 0 && !e0_miss && e1_miss) {
            return 1;
        }
        if (ei == 1 && !e1_miss && e0_miss) {
            return 1;
        }
        if (ei == 1 && !e1_miss && !e0_miss &&
            (e0->freq == 2 || wc->tb_cold[e0->block]) &&
            !wc->tb_cold[e1->block] && e0->nargs == 0) {
            return 1;
        }
        return 0;
    }
    return 0;
}

static int
pure_miss_resolve_const(const _PyTraceTpl *t, const _PyTraceTplBlock *b,
                        const int64_t *consts, const _PyTraceTplArg *a,
                        int64_t *out)
{
    if (a->kind == _PyTRACE_TPLARG_CONST) {
        *out = consts[a->index];
        return 1;
    }
    if (a->kind == _PyTRACE_TPLARG_NULL) {
        *out = 0;
        return 1;
    }
    if (a->kind == _PyTRACE_TPLARG_VALUE) {
        for (int i = b->nops - 2; i >= 0; i--) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            if (op->code == _PyTRACE_TPL_CONST && op->dst == a->index && op->nargs >= 1) {
                const _PyTraceTplArg *ca = TPL_ARG(t, op, 0);
                if (ca->kind == _PyTRACE_TPLARG_CONST) {
                    *out = consts[ca->index];
                    return 1;
                }
                if (ca->kind == _PyTRACE_TPLARG_NULL) {
                    *out = 0;
                    return 1;
                }
                return 0;
            }
        }
    }
    return 0;
}

/* Compute which template blocks unconditionally reach a miss (and optionally
 * an EXIT_RAISE when treat_raise_as_miss is set, used by method_inline.c so
 * pre-commit raises bail to the un-inlined callee fallback). */
void
_PyMethodJit_ComputePureMiss(const _PyTraceTpl *t, const int64_t *consts,
                             uint8_t *tb_pure_miss, int treat_raise_as_miss)
{
    for (int bi = 0; bi < t->nblocks; bi++) {
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        if (b->nops == 1) {
            const _PyTraceTplOp *op0 = TPL_OP(t, b->ops);
            tb_pure_miss[bi] =
                (op0->code == _PyTRACE_TPL_MISS ||
                 (treat_raise_as_miss &&
                  op0->code == _PyTRACE_TPL_EXIT &&
                  op0->aux == _PyTRACE_TPL_EXIT_RAISE));
        }
        else {
            tb_pure_miss[bi] = 0;
        }
    }
    if (t->nblocks <= 1) {
        return;
    }
    for (int pass = 0; pass < 4; pass++) {
        int changed = 0;
        for (int bi = 1; bi < t->nblocks; bi++) {
            if (tb_pure_miss[bi]) {
                continue;
            }
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            if (b->nops == 0) {
                continue;
            }
            const _PyTraceTplOp *op0 = TPL_OP(t, b->ops + b->nops - 1);
            if (op0->code != _PyTRACE_TPL_GOTO) {
                continue;
            }
            int pure_prefix = 1;
            for (int i = 0; i < b->nops - 1; i++) {
                uint8_t code = TPL_OP(t, b->ops + i)->code;
                if (code != _PyTRACE_TPL_CONST && code != _PyTRACE_TPL_POINT) {
                    pure_prefix = 0;
                    break;
                }
            }
            if (!pure_prefix) {
                continue;
            }
            const _PyTraceTplEdge *ge = TPL_EDGE(t, op0->aux);
            if (ge->block == _PyTRACE_TPL_NO_BLOCK || tb_pure_miss[ge->block]) {
                tb_pure_miss[bi] = 1;
                changed = 1;
                continue;
            }
            if (ge->block == bi) {
                continue;
            }
            /* Follow single-op GOTO param-forwarding chains (e.g. ExactList ->
             * ExactListIter -> cf.Check) to see if cv forces a miss/pure_miss. */
            const _PyTraceTplBlock *cur_b = b;
            const _PyTraceTplEdge *cur_ge = ge;
            int has_cv = 0;
            int64_t cv = 0;
            int cur_p = -1;
            for (int hop = 0; hop < 4; hop++) {
                const _PyTraceTplBlock *dst = TPL_BLOCK(t, cur_ge->block);
                if (dst->nops == 0 || dst->nparams != cur_ge->nargs) {
                    break;
                }
                int di = 0;
                while (di < dst->nops && TPL_OP(t, dst->ops + di)->code == _PyTRACE_TPL_POINT) {
                    di++;
                }
                if (di >= dst->nops) {
                    break;
                }
                const _PyTraceTplOp *dop = TPL_OP(t, dst->ops + di);
                if (dop->code == _PyTRACE_TPL_GOTO && di == dst->nops - 1) {
                    const _PyTraceTplEdge *nge = TPL_EDGE(t, dop->aux);
                    if (nge->block == _PyTRACE_TPL_NO_BLOCK || tb_pure_miss[nge->block]) {
                        tb_pure_miss[bi] = 1;
                        changed = 1;
                        break;
                    }
                    if (nge->block == bi || nge->block == cur_ge->block) {
                        break;
                    }
                    /* Forward either the already-tracked param or a const edge arg */
                    int next_p = -1;
                    int64_t next_cv = 0;
                    if (!has_cv) {
                        for (int p = 0; p < dst->nparams; p++) {
                            const _PyTraceTplArg *ea = TPL_EDGE_ARG(t, cur_ge, p);
                            int64_t v = 0;
                            if (!pure_miss_resolve_const(t, cur_b, consts, ea, &v)) {
                                continue;
                            }
                            uint16_t pv = TPL_PARAM(t, dst, p);
                            for (int j = 0; j < nge->nargs; j++) {
                                const _PyTraceTplArg *na = TPL_EDGE_ARG(t, nge, j);
                                if (na->kind == _PyTRACE_TPLARG_VALUE && na->index == pv) {
                                    next_p = j;
                                    next_cv = v;
                                    break;
                                }
                            }
                            if (next_p >= 0) {
                                break;
                            }
                        }
                    }
                    else if (cur_p >= 0 && cur_p < dst->nparams) {
                        uint16_t pv = TPL_PARAM(t, dst, cur_p);
                        for (int j = 0; j < nge->nargs; j++) {
                            const _PyTraceTplArg *na = TPL_EDGE_ARG(t, nge, j);
                            if (na->kind == _PyTRACE_TPLARG_VALUE && na->index == pv) {
                                next_p = j;
                                next_cv = cv;
                                break;
                            }
                        }
                    }
                    if (next_p < 0) {
                        break;
                    }
                    has_cv = 1;
                    cv = next_cv;
                    cur_p = next_p;
                    cur_b = dst;
                    cur_ge = nge;
                    continue;
                }
                if ((dop->code == _PyTRACE_TPL_CHECK || dop->code == _PyTRACE_TPL_BRANCH) &&
                    dop->nargs >= 1) {
                    const _PyTraceTplArg *da = TPL_ARG(t, dop, 0);
                    if (da->kind != _PyTRACE_TPLARG_VALUE) {
                        break;
                    }
                    int match_p = -1;
                    for (int p = 0; p < dst->nparams; p++) {
                        if (TPL_PARAM(t, dst, p) == da->index) {
                            match_p = p;
                            break;
                        }
                    }
                    if (match_p < 0) {
                        break;
                    }
                    int64_t test_v = 0;
                    if (has_cv) {
                        if (match_p != cur_p) {
                            break;
                        }
                        test_v = cv;
                    }
                    else {
                        const _PyTraceTplArg *ea = TPL_EDGE_ARG(t, cur_ge, match_p);
                        if (!pure_miss_resolve_const(t, cur_b, consts, ea, &test_v)) {
                            break;
                        }
                    }
                    if (dop->code == _PyTRACE_TPL_CHECK && test_v == 0) {
                        tb_pure_miss[bi] = 1;
                        changed = 1;
                    }
                    else if (dop->code == _PyTRACE_TPL_BRANCH) {
                        const _PyTraceTplEdge *te =
                            TPL_EDGE(t, dop->aux + (test_v != 0 ? 0 : 1));
                        if (te->block == _PyTRACE_TPL_NO_BLOCK ||
                            tb_pure_miss[te->block]) {
                            tb_pure_miss[bi] = 1;
                            changed = 1;
                        }
                    }
                }
                break;
            }
        }
        if (!changed || t->nblocks == 1) {
            break;
        }
    }
}

/* Template-level SCCP helpers for wc_analyze_template(). */
static int
wc_tpl_arg_const(const WordCtx *wc, const _PyTraceTplArg *a, int64_t *out)
{
    switch (a->kind) {
        case _PyTRACE_TPLARG_CONST:
            *out = wc->consts[a->index];
            return 1;
        case _PyTRACE_TPLARG_IMM:
            *out = (int64_t)wc->opd[a->index];
            return 1;
        case _PyTRACE_TPLARG_NULL:
            *out = 0;
            return 1;
        case _PyTRACE_TPLARG_SITE:
            *out = (int64_t)(uintptr_t)&wc->m->words[wc->w];
            return 1;
        case _PyTRACE_TPLARG_NEXT:
            *out = (int64_t)(uintptr_t)&wc->m->words[wc->w + wc->wlen];
            return 1;
        case _PyTRACE_TPLARG_VALUE:
            if (wc->val_cstate[a->index] == 1) {
                *out = wc->val_cval[a->index];
                return 1;
            }
            return 0;
        default:
            return 0;
    }
}

static int
wc_tpl_meet_const(WordCtx *wc, uint16_t v, uint8_t new_state, int64_t new_val)
{
    uint8_t cur = wc->val_cstate[v];
    if (cur == 2 || new_state == 0) {
        return 0;
    }
    if (cur == 0) {
        wc->val_cstate[v] = new_state;
        wc->val_cval[v] = new_val;
        return 1;
    }
    if (new_state == 2 || wc->val_cval[v] != new_val) {
        wc->val_cstate[v] = 2;
        return 1;
    }
    return 0;
}

static int
wc_tpl_eval_op_const(const WordCtx *wc, const _PyTraceTplOp *op, int64_t *out)
{
    const _PyTraceTpl *t = wc->tpl;
    switch (op->code) {
        case _PyTRACE_TPL_CONST:
            return op->nargs >= 1 && wc_tpl_arg_const(wc, TPL_ARG(t, op, 0), out);
        case _PyTRACE_TPL_COUNT:
        case _PyTRACE_TPL_SLOT:
            *out = (int64_t)wc->opd[op->aux];
            return 1;
        case _PyTRACE_TPL_DISCARD:
            *out = (int64_t)_PyFrame_DiscardSlotForCodeObject(wc->m->code);
            return 1;
        case _PyTRACE_TPL_OP: {
            if (op->op == _PyJIT_OP_frame_HasSelf && op->nargs == 1) {
                int64_t site = 0;
                if (wc_tpl_arg_const(wc, TPL_ARG(t, op, 0), &site) &&
                    (uintptr_t)site == (uintptr_t)&wc->m->words[wc->w]) {
                    *out = _PyIR_CallHasSelf(wc->m->words[wc->w]);
                    return 1;
                }
                return 0;
            }
            const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
            if (!info->pure || info->ncases != 1 || info->nrequires != 0 ||
                op->nargs == 0 || op->nargs > _PyJIT_MAX_ARGS) {
                return 0;
            }
            uint64_t cv[_PyJIT_MAX_ARGS] = {0};
            for (int j = 0; j < op->nargs; j++) {
                int64_t arg_v = 0;
                if (!wc_tpl_arg_const(wc, TPL_ARG(t, op, j), &arg_v)) {
                    return 0;
                }
                cv[j] = (uint64_t)arg_v;
            }
            if (op->nargs == 2 &&
                _PyTraceFold_Builtin(op->op, (int64_t)cv[0], (int64_t)cv[1], out)) {
                return 1;
            }
            if (op->op == _PyJIT_OP_arith_SameBool && op->nargs == 2) {
                *out = (cv[0] != 0) == (cv[1] != 0);
                return 1;
            }
            if (info->eval != NULL) {
                _PyTraceRet ret;
                if (_PyTraceFold_CallRow(op->op, cv, &ret) == 0 && ret.index == 0) {
                    *out = (int64_t)ret.payload;
                    return 1;
                }
            }
            return 0;
        }
        default:
            return 0;
    }
}

/* Pre-pass over template t: compute SCCP constants, reachability, hot/cold
 * blocks, single-pred inlineable chains, small tail-duplicable merge blocks,
 * liveness, and cross-block value slots. */
int
_PyMethodJit_WcAnalyzeTemplate(WordCtx *wc)
{
    const _PyTraceTpl *t = wc->tpl;
    uint8_t tb_inline_cand[MJ_MAX_TPL_BLOCKS];
    int16_t tb_inline_pred[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_hot[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_all_inline_preds[MJ_MAX_TPL_BLOCKS];

    for (int v = 0; v < t->nvalues; v++) {
        wc->val_slot[v] = -1;
        wc->val_rep[v] = _PyTRACE_TPLV_REP(TPL_VALUE(t, v));
        wc->val_recipe[v] = -1;
        wc->val_cstate[v] = 0;
        wc->val_cval[v] = 0;
    }
    /* Struct-pointer values (e.g. AttrRecipe* from fb.PolyInstance or read by
     * fb.Load) are passed as PTR slots even when template value metadata marks
     * them WORD. */
    for (int bi = 0; bi < t->nblocks; bi++) {
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            if (op->code == _PyTRACE_TPL_FB_LOAD && op->nargs >= 1) {
                const _PyTraceTplArg *a = TPL_ARG(t, op, 0);
                if (a->kind == _PyTRACE_TPLARG_VALUE) {
                    wc->val_rep[a->index] = _PyJIT_REP_PTR;
                }
            }
            else if (op->code == _PyTRACE_TPL_CASES) {
                const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
                for (int ci = 0; ci < op->flags && ci < info->ncases; ci++) {
                    if (info->cases[ci] != _PyJIT_REP_PTR) {
                        continue;
                    }
                    const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ci);
                    if (e->block != _PyTRACE_TPL_NO_BLOCK) {
                        const _PyTraceTplBlock *tb = TPL_BLOCK(t, e->block);
                        if (tb->nparams > e->nargs) {
                            wc->val_rep[TPL_PARAM(t, tb, 0)] = _PyJIT_REP_PTR;
                        }
                    }
                }
            }
        }
    }
    for (int bi = 0; bi < t->nblocks; bi++) {
        wc->tb_block[bi] = -1;
        wc->tb_reach[bi] = 0;
        wc->tb_cold[bi] = 1;
        wc->tb_pure_miss[bi] = 0;
        wc->tb_retired[bi] = 0;
        wc->tb_ip_published[bi] = 0;
        wc->tb_inline[bi] = 0;
        wc->tb_taildup[bi] = 0;
        wc->tb_no_standalone[bi] = 0;
        wc->tb_preds[bi] = 0;
        wc->tb_inline_next[bi] = -1;
        wc->tb_root[bi] = -1;
        wc->tb_branch_const[bi] = -1;
        tb_inline_cand[bi] = 0;
        tb_inline_pred[bi] = -1;
        tb_hot[bi] = 0;
        tb_all_inline_preds[bi] = 1;
    }

    /* 0. Propagate pure-miss blocks */
    _PyMethodJit_ComputePureMiss(t, wc->consts, wc->tb_pure_miss, 0);

    /* 1. Optimistic template-level SCCP + reachability from block 0 */
    int16_t queue[MJ_MAX_TPL_BLOCKS];
    int qh = 0, qt = 0;
    wc->tb_reach[0] = 1;
    for (int pass = 0; pass < 16; pass++) {
        int changed = 0;
        for (int bi = 0; bi < t->nblocks; bi++) {
            if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi]) {
                continue;
            }
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                if (op->dst != _PyTRACE_TPL_NO_VALUE) {
                    int64_t cv = 0;
                    if (wc_tpl_eval_op_const(wc, op, &cv)) {
                        changed |= wc_tpl_meet_const(wc, op->dst, 1, cv);
                    }
                    else {
                        changed |= wc_tpl_meet_const(wc, op->dst, 2, 0);
                    }
                }
                if (op->code == _PyTRACE_TPL_BRANCH && op->nargs >= 1) {
                    int64_t cond_v = 0;
                    int8_t new_bc = wc_tpl_arg_const(wc, TPL_ARG(t, op, 0), &cond_v)
                        ? (int8_t)(cond_v != 0 ? 0 : 1)
                        : (int8_t)-1;
                    if (wc->tb_branch_const[bi] != new_bc) {
                        wc->tb_branch_const[bi] = new_bc;
                        changed = 1;
                    }
                }
                int nedges = _PyMethodJit_TplOpActiveEdges(op);
                for (int ei = 0; ei < nedges; ei++) {
                    if (!wc_edge_active(wc, bi, op, ei)) {
                        continue;
                    }
                    const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                    if (e->block == _PyTRACE_TPL_NO_BLOCK || wc->tb_pure_miss[e->block]) {
                        continue;
                    }
                    int dst = e->block;
                    if (!wc->tb_reach[dst]) {
                        wc->tb_reach[dst] = 1;
                        changed = 1;
                    }
                    const _PyTraceTplBlock *db = TPL_BLOCK(t, dst);
                    int npayload = db->nparams - e->nargs;
                    for (int p = 0; p < npayload; p++) {
                        changed |= wc_tpl_meet_const(wc, TPL_PARAM(t, db, p), 2, 0);
                    }
                    for (int j = 0; j < e->nargs; j++) {
                        uint16_t pv = TPL_PARAM(t, db, npayload + j);
                        int64_t ev = 0;
                        if (wc_tpl_arg_const(wc, TPL_EDGE_ARG(t, e, j), &ev)) {
                            changed |= wc_tpl_meet_const(wc, pv, 1, ev);
                        }
                        else {
                            changed |= wc_tpl_meet_const(wc, pv, 2, 0);
                        }
                    }
                }
            }
        }
        if (!changed || t->nblocks == 1) {
            break;
        }
    }

    /* Count active incoming edges per reachable block */
    wc->tb_preds[0] = 1;
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi]) {
            continue;
        }
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            int nedges = _PyMethodJit_TplOpActiveEdges(op);
            for (int ei = 0; ei < nedges; ei++) {
                if (!wc_edge_active(wc, bi, op, ei)) {
                    continue;
                }
                const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                if (e->block == _PyTRACE_TPL_NO_BLOCK || wc->tb_pure_miss[e->block]) {
                    continue;
                }
                wc->tb_preds[e->block]++;
            }
        }
    }

    /* 2. Hot-only BFS from block 0 (skipping freq==2 cold edges and rare
     * custom-dunder / fallback-kind blocks), unless forced cold */
    uint8_t tb_force_cold[MJ_MAX_TPL_BLOCKS];
    memset(tb_force_cold, 0, (size_t)t->nblocks);
    for (int bi = 1; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi]) {
            continue;
        }
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            if ((op->code == _PyTRACE_TPL_OP &&
                 (op->op == _PyJIT_OP_frame_PushAttrFrame ||
                  op->op == _PyJIT_OP_frame_PushGetitem)) ||
                (op->code == _PyTRACE_TPL_CASES &&
                 ((t == template_of(ROP_HANDLER_CallEx_Py) &&
                   op->op == _PyJIT_OP_call_NativeEx) ||
                  (t == template_of(ROP_HANDLER_CallEx_NonPy) &&
                   op->op == _PyJIT_OP_call_PushPythonEx)))) {
                tb_force_cold[bi] = 1;
                break;
            }
        }
    }
    if (!wc->force_cold) {
        qh = qt = 0;
        tb_hot[0] = 1;
        wc->tb_cold[0] = 0;
        queue[qt++] = 0;
        while (qh < qt) {
            int bi = queue[qh++];
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                int nedges = _PyMethodJit_TplOpActiveEdges(op);
                for (int ei = 0; ei < nedges; ei++) {
                    if (!wc_edge_active(wc, bi, op, ei)) {
                        continue;
                    }
                    const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                    if (e->freq == 2 || e->block == _PyTRACE_TPL_NO_BLOCK ||
                        wc->tb_pure_miss[e->block] || tb_force_cold[e->block]) {
                        continue;
                    }
                    int dst = e->block;
                    if (!tb_hot[dst]) {
                        tb_hot[dst] = 1;
                        wc->tb_cold[dst] = 0;
                        queue[qt++] = (int16_t)dst;
                    }
                }
            }
        }
    }

    /* 2b. For Return.* arms, mark every block reachable after own.Retire* as
     * frame-retired so subsequent _PyMethodJit_BeClose() calls never write a freed frame's
     * instr_ptr. */
    if (wc->is_return_arm) {
        qh = qt = 0;
        for (int bi = 0; bi < t->nblocks; bi++) {
            if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi]) {
                continue;
            }
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            int retires = 0;
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                if (op->code == _PyTRACE_TPL_OP &&
                    (op->op == _PyJIT_OP_own_RetireFrame ||
                     op->op == _PyJIT_OP_own_RetireFixed)) {
                    retires = 1;
                    break;
                }
            }
            if (!retires) {
                continue;
            }
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                int nedges = _PyMethodJit_TplOpActiveEdges(op);
                for (int ei = 0; ei < nedges; ei++) {
                    if (!wc_edge_active(wc, bi, op, ei)) {
                        continue;
                    }
                    const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                    if (e->block != _PyTRACE_TPL_NO_BLOCK && !wc->tb_pure_miss[e->block] &&
                        !wc->tb_retired[e->block]) {
                        wc->tb_retired[e->block] = 1;
                        queue[qt++] = (int16_t)e->block;
                    }
                }
            }
        }
        while (qh < qt) {
            int bi = queue[qh++];
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                int nedges = _PyMethodJit_TplOpActiveEdges(op);
                for (int ei = 0; ei < nedges; ei++) {
                    if (!wc_edge_active(wc, bi, op, ei)) {
                        continue;
                    }
                    const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                    if (e->block != _PyTRACE_TPL_NO_BLOCK && !wc->tb_pure_miss[e->block] &&
                        !wc->tb_retired[e->block]) {
                        wc->tb_retired[e->block] = 1;
                        queue[qt++] = (int16_t)e->block;
                    }
                }
            }
        }
    }

    /* 2b2. Must-dataflow for intra-word Frame.instr_ptr publication: if every
     * active predecessor of template block bi already published &words[w] (via
     * an unconditional C call with needs_ip_before_call), bi starts in
     * MJ_FRAME_IP_PUBLISHED and skips redundant 14-byte instr_ptr stores. */
    uint8_t tb_publishes_ip[MJ_MAX_TPL_BLOCKS];
    memset(tb_publishes_ip, 0, (size_t)t->nblocks);
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi] || wc->tb_retired[bi]) {
            continue;
        }
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            if ((op->code == _PyTRACE_TPL_OP || op->code == _PyTRACE_TPL_CASES) &&
                _PyJit_Ops[op->op].lowering == _PyJIT_LOWER_CALL &&
                _PyMethodJit_NeedsIpBeforeCall(op->op) &&
                op->op != _PyJIT_OP_frame_PushHead &&
                op->op != _PyJIT_OP_own_RetireFixed &&
                op->op != _PyJIT_OP_frame_Unobserved &&
                op->op != _PyJIT_OP_fb_PolyMethod &&
                op->op != _PyJIT_OP_fb_PolyInstance &&
                !mj_is_poly_shape_op(op->op)) {
                tb_publishes_ip[bi] = 1;
                break;
            }
        }
    }
    wc->tb_ip_published[0] = 0;
    for (int bi = 1; bi < t->nblocks; bi++) {
        wc->tb_ip_published[bi] =
            (wc->tb_reach[bi] && !wc->tb_pure_miss[bi] && !wc->tb_retired[bi]) ? 1 : 0;
    }
    for (int pass = 0; pass < 16; pass++) {
        int changed = 0;
        for (int bi = 0; bi < t->nblocks; bi++) {
            if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi]) {
                continue;
            }
            if (wc->tb_ip_published[bi] || tb_publishes_ip[bi]) {
                continue;
            }
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                int nedges = _PyMethodJit_TplOpActiveEdges(op);
                for (int ei = 0; ei < nedges; ei++) {
                    if (!wc_edge_active(wc, bi, op, ei)) {
                        continue;
                    }
                    const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                    if (e->block != _PyTRACE_TPL_NO_BLOCK && !wc->tb_pure_miss[e->block] &&
                        wc->tb_ip_published[e->block]) {
                        wc->tb_ip_published[e->block] = 0;
                        changed = 1;
                    }
                }
            }
        }
        if (!changed || t->nblocks == 1) {
            break;
        }
    }

    /* 2c. Classify incoming edges for inline & tail-duplication eligibility */
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi]) {
            continue;
        }
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            int nedges = _PyMethodJit_TplOpActiveEdges(op);
            for (int ei = 0; ei < nedges; ei++) {
                if (!wc_edge_active(wc, bi, op, ei)) {
                    continue;
                }
                const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                if (e->block == _PyTRACE_TPL_NO_BLOCK || wc->tb_pure_miss[e->block]) {
                    continue;
                }
                int dst = e->block;
                if (_PyMethodJit_WcIsInlineEdge(wc, bi, op, ei)) {
                    tb_inline_cand[dst] = 1;
                    tb_inline_pred[dst] = (int16_t)bi;
                }
                else {
                    tb_all_inline_preds[dst] = 0;
                }
            }
        }
    }

    /* 3. Mark single-predecessor inlineable blocks (matching hot/cold class) */
    for (int bi = 1; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi]) {
            continue;
        }
        if (wc->tb_preds[bi] == 1 && tb_inline_cand[bi] && tb_inline_pred[bi] >= 0 &&
            wc->tb_cold[bi] == wc->tb_cold[tb_inline_pred[bi]] &&
            wc->tb_inline_next[tb_inline_pred[bi]] < 0) {
            wc->tb_inline[bi] = 1;
            wc->tb_inline_next[tb_inline_pred[bi]] = (int16_t)bi;
        }
    }

    /* 3b. Mark small acyclic merge blocks (e.g. ^Publish, ^Finish) as
     * tail-duplicable into every inlineable predecessor edge. */
    uint16_t tb_tail_ops[MJ_MAX_TPL_BLOCKS];
    for (int bi = 0; bi < t->nblocks; bi++) {
        tb_tail_ops[bi] = 0;
    }
    if (t->nblocks > 2) {
    for (int pass = 0; pass < 4; pass++) {
        int changed = 0;
        for (int bi = 1; bi < t->nblocks; bi++) {
            if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi] ||
                wc->tb_inline[bi] || wc->tb_taildup[bi]) {
                continue;
            }
            if (!tb_inline_cand[bi]) {
                continue;
            }
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            if (b->nops > 24) {
                continue;
            }
            int ok = 1;
            int total_ops = b->nops;
            for (int i = 0; i < b->nops && ok; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                switch (op->code) {
                    case _PyTRACE_TPL_ARGS_SPEND:
                    case _PyTRACE_TPL_RECIPE:
                    case _PyTRACE_TPL_PUBLISH_ITEMS:
                    case _PyTRACE_TPL_TAKE_HOMES:
                    case _PyTRACE_TPL_TAKE_SPAN:
                    case _PyTRACE_TPL_CLOSE_ITEMS:
                    case _PyTRACE_TPL_CASES:
                        ok = 0;
                        break;
                    case _PyTRACE_TPL_TAKE_RANGE:
                        if (op->flags == _PyTRACE_TPL_NO_OPERAND) {
                            ok = 0;
                        }
                        break;
                    case _PyTRACE_TPL_OP:
                        if ((_PyJit_Ops[op->op].lowering == _PyJIT_LOWER_CALL &&
                             _PyMethodPlan_NeedsDrainAfter(op->op)) ||
                            op_splits_push_head(op->op) ||
                            op->op == _PyJIT_OP_fb_RecordCallTarget) {
                            ok = 0;
                        }
                        break;
                    case _PyTRACE_TPL_GOTO: {
                        const _PyTraceTplEdge *ge = TPL_EDGE(t, op->aux);
                        if (ge->block != _PyTRACE_TPL_NO_BLOCK && !wc->tb_pure_miss[ge->block]) {
                            if (wc->tb_taildup[ge->block]) {
                                total_ops += tb_tail_ops[ge->block];
                                if (total_ops > 24) {
                                    ok = 0;
                                }
                            }
                            else if (wc->tb_inline[ge->block] &&
                                     wc->tb_inline_next[bi] == (int16_t)ge->block) {
                                /* Single-pred inlined continuation (e.g. ^Done -> EXIT):
                                 * verify it is small and terminates safely. */
                                int cur = ge->block;
                                int depth = 0;
                                while (cur >= 0 && ok && depth++ < 8) {
                                    const _PyTraceTplBlock *cb = TPL_BLOCK(t, cur);
                                    total_ops += cb->nops;
                                    if (total_ops > 24) {
                                        ok = 0;
                                        break;
                                    }
                                    int next_cur = -1;
                                    for (int k = 0; k < cb->nops && ok; k++) {
                                        const _PyTraceTplOp *cop = TPL_OP(t, cb->ops + k);
                                        if (cop->code == _PyTRACE_TPL_GOTO) {
                                            const _PyTraceTplEdge *ce = TPL_EDGE(t, cop->aux);
                                            if (ce->block != _PyTRACE_TPL_NO_BLOCK &&
                                                !wc->tb_pure_miss[ce->block]) {
                                                if (wc->tb_inline[ce->block] &&
                                                    wc->tb_inline_next[cur] == (int16_t)ce->block) {
                                                    next_cur = ce->block;
                                                }
                                                else if (wc->tb_taildup[ce->block]) {
                                                    total_ops += tb_tail_ops[ce->block];
                                                    if (total_ops > 24) {
                                                        ok = 0;
                                                    }
                                                }
                                                else {
                                                    ok = 0;
                                                }
                                            }
                                        }
                                        else if (_PyMethodJit_TplOpActiveEdges(cop) > 0 ||
                                                 cop->code == _PyTRACE_TPL_ARGS_SPEND ||
                                                 cop->code == _PyTRACE_TPL_RECIPE ||
                                                 cop->code == _PyTRACE_TPL_PUBLISH_ITEMS ||
                                                 cop->code == _PyTRACE_TPL_TAKE_HOMES ||
                                                 cop->code == _PyTRACE_TPL_TAKE_SPAN ||
                                                 cop->code == _PyTRACE_TPL_CLOSE_ITEMS ||
                                                 (cop->code == _PyTRACE_TPL_TAKE_RANGE &&
                                                  cop->flags == _PyTRACE_TPL_NO_OPERAND) ||
                                                 (cop->code == _PyTRACE_TPL_OP &&
                                                  ((_PyJit_Ops[cop->op].lowering == _PyJIT_LOWER_CALL &&
                                                    _PyMethodPlan_NeedsDrainAfter(cop->op)) ||
                                                   op_splits_push_head(cop->op)))) {
                                            ok = 0;
                                        }
                                    }
                                    cur = next_cur;
                                }
                                if (depth >= 8) {
                                    ok = 0;
                                }
                            }
                            else {
                                ok = 0;
                            }
                        }
                        break;
                    }
                    case _PyTRACE_TPL_BRANCH: {
                        /* Allow BRANCH inside taildup only if edges are pure_miss,
                         * standalone non-taildup, or already-inlined single-pred child. */
                        for (int ei = 0; ei < 2 && ok; ei++) {
                            const _PyTraceTplEdge *be_e = TPL_EDGE(t, op->aux + ei);
                            if (be_e->block == _PyTRACE_TPL_NO_BLOCK ||
                                wc->tb_pure_miss[be_e->block]) {
                                continue;
                            }
                            if (be_e->block == bi) {
                                ok = 0;
                                break;
                            }
                            if (wc->tb_inline[be_e->block] &&
                                wc->tb_inline_next[bi] == (int16_t)be_e->block) {
                                const _PyTraceTplBlock *cb = TPL_BLOCK(t, be_e->block);
                                total_ops += cb->nops;
                                if (total_ops > 24 || wc->tb_inline_next[be_e->block] >= 0) {
                                    ok = 0;
                                }
                                /* Child must terminate without further template edges */
                                for (int k = 0; k < cb->nops && ok; k++) {
                                    if (_PyMethodJit_TplOpActiveEdges(TPL_OP(t, cb->ops + k)) > 0) {
                                        ok = 0;
                                    }
                                }
                            }
                            else if (wc->tb_taildup[be_e->block]) {
                                ok = 0;
                            }
                        }
                        break;
                    }
                    default:
                        break;
                }
            }
            if (ok) {
                wc->tb_taildup[bi] = 1;
                tb_tail_ops[bi] = (uint16_t)total_ops;
                if (tb_all_inline_preds[bi]) {
                    wc->tb_no_standalone[bi] = 1;
                }
                changed = 1;
            }
        }
        if (!changed || t->nblocks == 1) {
            break;
        }
    }
    }

    /* 4. Map each reachable block to its inline-chain root */
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi] ||
            wc->tb_inline[bi] || wc->tb_no_standalone[bi]) {
            continue;
        }
        int cur = bi;
        while (cur >= 0) {
            wc->tb_root[cur] = (int16_t)bi;
            cur = wc->tb_inline_next[cur];
        }
    }

    /* 4b. Backward template-value liveness over reachable non-pure-miss blocks
     * so dead params (e.g. ^Raise(%err)) and dead edge args never allocate
     * tpl_slots or emit dead TplStore/TplLoad instructions. */
    uint8_t val_used[_PyTRACE_TPL_MAX_VALUES];
    memset(val_used, 0, (size_t)t->nvalues);
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi]) {
            continue;
        }
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            for (int j = 0; j < op->nargs; j++) {
                const _PyTraceTplArg *a = TPL_ARG(t, op, j);
                if (a->kind == _PyTRACE_TPLARG_VALUE) {
                    val_used[a->index] = 1;
                }
            }
        }
    }
    for (int pass = 0; pass < 8; pass++) {
        int changed = 0;
        for (int bi = 0; bi < t->nblocks; bi++) {
            if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi]) {
                continue;
            }
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                int nedges = _PyMethodJit_TplOpActiveEdges(op);
                for (int ei = 0; ei < nedges; ei++) {
                    if (!wc_edge_active(wc, bi, op, ei)) {
                        continue;
                    }
                    const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                    if (e->block == _PyTRACE_TPL_NO_BLOCK || wc->tb_pure_miss[e->block]) {
                        continue;
                    }
                    const _PyTraceTplBlock *db = TPL_BLOCK(t, e->block);
                    int npayload = db->nparams - e->nargs;
                    for (int j = 0; j < e->nargs; j++) {
                        uint16_t pv = TPL_PARAM(t, db, npayload + j);
                        if (!val_used[pv]) {
                            continue;
                        }
                        const _PyTraceTplArg *ea = TPL_EDGE_ARG(t, e, j);
                        if (ea->kind == _PyTRACE_TPLARG_VALUE && !val_used[ea->index]) {
                            val_used[ea->index] = 1;
                            changed = 1;
                        }
                    }
                }
            }
        }
        if (!changed || t->nblocks == 1) {
            break;
        }
    }

    /* 5. Allocate tpl_slots for live, non-constant params of standalone blocks. */
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi] ||
            wc->tb_inline[bi] || wc->tb_no_standalone[bi]) {
            continue;
        }
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int p = 0; p < b->nparams; p++) {
            uint16_t pv = TPL_PARAM(t, b, p);
            if (val_used[pv] && wc->val_cstate[pv] != 1 && wc->val_slot[pv] < 0) {
                wc->val_slot[pv] = alloc_tpl_slot(wc);
            }
        }
    }

    /* 6. Walk each standalone root's inline + taildup chain to detect
     * cross-root or cross-split uses. */
    for (int root = 0; root < t->nblocks; root++) {
        if (!wc->tb_reach[root] || wc->tb_pure_miss[root] ||
            wc->tb_inline[root] || wc->tb_no_standalone[root]) {
            continue;
        }
        uint8_t split_seen = 0;
        int16_t def_seg[_PyTRACE_TPL_MAX_VALUES];
        uint8_t in_root[_PyTRACE_TPL_MAX_VALUES];
        for (int v = 0; v < t->nvalues; v++) {
            def_seg[v] = -1;
            in_root[v] = 0;
        }
        int seg = 0;
        int bi = root;
        int steps = 0;
        while (bi >= 0 && steps++ < MJ_MAX_TPL_BLOCKS) {
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            for (int p = 0; p < b->nparams; p++) {
                uint16_t pv = TPL_PARAM(t, b, p);
                in_root[pv] = 1;
                def_seg[pv] = (int16_t)seg;
            }
            int next_bi = wc->tb_inline_next[bi];
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                for (int j = 0; j < op->nargs; j++) {
                    const _PyTraceTplArg *a = TPL_ARG(t, op, j);
                    if (a->kind == _PyTRACE_TPLARG_VALUE) {
                        uint16_t v = a->index;
                        if (wc->val_cstate[v] != 1 &&
                            (!in_root[v] || (split_seen && def_seg[v] != seg))) {
                            if (wc->val_slot[v] < 0) {
                                wc->val_slot[v] = alloc_tpl_slot(wc);
                            }
                        }
                    }
                }
                int nedges = _PyMethodJit_TplOpActiveEdges(op);
                for (int ei = 0; ei < nedges; ei++) {
                    if (!wc_edge_active(wc, bi, op, ei)) {
                        continue;
                    }
                    const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                    if (e->block == _PyTRACE_TPL_NO_BLOCK || wc->tb_pure_miss[e->block]) {
                        continue;
                    }
                    int inlined = 0;
                    if (wc->tb_inline[e->block] &&
                        wc->tb_inline_next[bi] == (int16_t)e->block) {
                        inlined = 1;
                    }
                    else if (wc->tb_taildup[e->block] &&
                             _PyMethodJit_WcIsInlineEdge(wc, bi, op, ei)) {
                        inlined = 1;
                        if (next_bi < 0) {
                            next_bi = e->block;
                        }
                    }
                    int eval_in_be = inlined || op->code == _PyTRACE_TPL_GOTO ||
                        (op->code == _PyTRACE_TPL_BRANCH && wc->tb_branch_const[bi] == ei);
                    const _PyTraceTplBlock *db = TPL_BLOCK(t, e->block);
                    int npayload = db->nparams - e->nargs;
                    for (int j = 0; j < e->nargs; j++) {
                        uint16_t pv = TPL_PARAM(t, db, npayload + j);
                        if (!val_used[pv]) {
                            continue;
                        }
                        const _PyTraceTplArg *ea = TPL_EDGE_ARG(t, e, j);
                        if (ea->kind == _PyTRACE_TPLARG_VALUE) {
                            uint16_t v = ea->index;
                            if (wc->val_cstate[v] != 1 &&
                                (!eval_in_be || !in_root[v] ||
                                 (split_seen && def_seg[v] != seg))) {
                                if (wc->val_slot[v] < 0) {
                                    wc->val_slot[v] = alloc_tpl_slot(wc);
                                }
                            }
                        }
                    }
                }
                if (op->dst != _PyTRACE_TPL_NO_VALUE) {
                    in_root[op->dst] = 1;
                    def_seg[op->dst] = (int16_t)seg;
                }
                int splits = 0;
                if (op->code == _PyTRACE_TPL_ARGS_SPEND) {
                    splits = 1;
                }
                else if (op->code == _PyTRACE_TPL_TAKE_RANGE &&
                         op->flags == _PyTRACE_TPL_NO_OPERAND) {
                    splits = 1;
                }
                else if (op->code == _PyTRACE_TPL_OP &&
                         ((_PyJit_Ops[op->op].lowering == _PyJIT_LOWER_CALL &&
                           _PyMethodPlan_NeedsDrainAfter(op->op)) ||
                          op_splits_push_head(op->op))) {
                    splits = 1;
                }
                if (splits) {
                    split_seen = 1;
                    seg++;
                }
            }
            bi = next_bi;
        }
    }

    /* 7. Pre-allocate MJBlocks for reachable non-inlined standalone blocks */
    int has_record_call = 0, has_fb_tick = 0;
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi]) {
            continue;
        }
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            if (op->code == _PyTRACE_TPL_OP &&
                op->op == _PyJIT_OP_fb_RecordCallTarget) {
                has_record_call = 1;
            }
            else if (op->code == _PyTRACE_TPL_CASES &&
                     op->op == _PyJIT_OP_fb_Tick) {
                has_fb_tick = 1;
            }
        }
    }
    wc->defer_record_call = (uint8_t)(has_record_call && has_fb_tick);
    wc->pending_record_call = 0;
    wc->record_fn_slot = -1;
    wc->record_fb_slot = -1;

    wc->tb_block[0] = wc->entry_bid;
    for (int bi = 1; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi] ||
            wc->tb_inline[bi] || wc->tb_no_standalone[bi]) {
            continue;
        }
        int32_t bid = _PyMethodJit_NewBlock(wc->m, -1, wc->tb_cold[bi]);
        if (bid < 0) {
            return -1;
        }
        wc->tb_block[bi] = bid;
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
