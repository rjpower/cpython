/* Template-level SCCP, reachability, hot/cold classification, liveness,
 * and tail-duplication analyzer for the method JIT
 * (Python/method_tpl_analyze.c). */

#include "Python.h"
#include "pycore_code.h"
#include "pycore_frame.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "jit_ir.h"
#include "jit_simplify.h"
#include "pycore_lock.h"
#include "pycore_rop_metadata.h"

#ifdef _PY_JIT_SUPPORTED

#include "expand.h"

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
        if (_PyJitOp_IsInlineCases(op->op) && op->flags == 2) {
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
static int
pure_miss_edge_arg_of_param(const _PyTraceTpl *t, const _PyTraceTplEdge *e,
                            uint16_t pv)
{
    for (int j = 0; j < e->nargs; j++) {
        const _PyTraceTplArg *na = TPL_EDGE_ARG(t, e, j);
        if (na->kind == _PyTRACE_TPLARG_VALUE && na->index == pv) {
            return j;
        }
    }
    return -1;
}

static int
pure_miss_check_goto_chain(const _PyTraceTpl *t, const int64_t *consts,
                           const uint8_t *tb_pure_miss, int bi,
                           const _PyTraceTplBlock *cur_b,
                           const _PyTraceTplEdge *cur_ge)
{
    /* Follow single-op GOTO param-forwarding chains (e.g. ExactList ->
     * ExactListIter -> cf.Check) to see if cv forces a miss/pure_miss. */
    int has_cv = 0;
    int64_t cv = 0;
    int cur_p = -1;
    for (int hop = 0; hop < 4; hop++) {
        const _PyTraceTplBlock *dst = TPL_BLOCK(t, cur_ge->block);
        if (dst->nops == 0 || dst->nparams != cur_ge->nargs) {
            return 0;
        }
        int di = 0;
        while (di < dst->nops && TPL_OP(t, dst->ops + di)->code == _PyTRACE_TPL_POINT) {
            di++;
        }
        if (di >= dst->nops) {
            return 0;
        }
        const _PyTraceTplOp *dop = TPL_OP(t, dst->ops + di);
        if (dop->code == _PyTRACE_TPL_GOTO && di == dst->nops - 1) {
            const _PyTraceTplEdge *nge = TPL_EDGE(t, dop->aux);
            if (nge->block == _PyTRACE_TPL_NO_BLOCK || tb_pure_miss[nge->block]) {
                return 1;
            }
            if (nge->block == bi || nge->block == cur_ge->block) {
                return 0;
            }
            int next_p = -1;
            int64_t next_cv = 0;
            if (!has_cv) {
                for (int p = 0; p < dst->nparams; p++) {
                    const _PyTraceTplArg *ea = TPL_EDGE_ARG(t, cur_ge, p);
                    int64_t v = 0;
                    if (!pure_miss_resolve_const(t, cur_b, consts, ea, &v)) {
                        continue;
                    }
                    int j = pure_miss_edge_arg_of_param(t, nge, TPL_PARAM(t, dst, p));
                    if (j >= 0) {
                        next_p = j;
                        next_cv = v;
                        break;
                    }
                }
            }
            else if (cur_p >= 0 && cur_p < dst->nparams) {
                next_p = pure_miss_edge_arg_of_param(t, nge, TPL_PARAM(t, dst, cur_p));
                next_cv = cv;
            }
            if (next_p < 0) {
                return 0;
            }
            has_cv = 1;
            cv = next_cv;
            cur_p = next_p;
            cur_b = dst;
            cur_ge = nge;
            continue;
        }
        if ((dop->code != _PyTRACE_TPL_CHECK && dop->code != _PyTRACE_TPL_BRANCH) ||
            dop->nargs < 1) {
            return 0;
        }
        const _PyTraceTplArg *da = TPL_ARG(t, dop, 0);
        if (da->kind != _PyTRACE_TPLARG_VALUE) {
            return 0;
        }
        int match_p = -1;
        for (int p = 0; p < dst->nparams; p++) {
            if (TPL_PARAM(t, dst, p) == da->index) {
                match_p = p;
                break;
            }
        }
        if (match_p < 0) {
            return 0;
        }
        int64_t test_v = 0;
        if (has_cv) {
            if (match_p != cur_p) {
                return 0;
            }
            test_v = cv;
        }
        else if (!pure_miss_resolve_const(t, cur_b, consts,
                                          TPL_EDGE_ARG(t, cur_ge, match_p), &test_v)) {
            return 0;
        }
        if (dop->code == _PyTRACE_TPL_CHECK) {
            return test_v == 0;
        }
        const _PyTraceTplEdge *te = TPL_EDGE(t, dop->aux + (test_v != 0 ? 0 : 1));
        return te->block == _PyTRACE_TPL_NO_BLOCK || tb_pure_miss[te->block];
    }
    return 0;
}

static void
compute_pure_miss_raw(const _PyTraceTpl *t, const int64_t *consts,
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
            if (pure_miss_check_goto_chain(t, consts, tb_pure_miss, bi, b, ge)) {
                tb_pure_miss[bi] = 1;
                changed = 1;
            }
        }
        if (!changed || t->nblocks == 1) {
            break;
        }
    }
}

/* ---- Per-template immutable analysis cache ----------------------------- */

#define TPL_MAX_DYN_CONSTS 32

enum {
    TPL_DYN_OPD = 0,
    TPL_DYN_DISCARD = 1,
    TPL_DYN_SITE = 2,
    TPL_DYN_NEXT = 3,
    TPL_DYN_PURE = 4,
    TPL_DYN_COPY = 5,
};

enum {
    TPL_SPLIT_NONE = 0,
    TPL_SPLIT_HAS_SELF = 1,
    TPL_SPLIT_OPD_BOOL = 2,
};

typedef struct {
    uint16_t val;
    uint16_t aux;
    uint8_t kind;
} TplDynConst;

typedef struct {
    uint8_t ok;
    uint8_t defer_record_call;
    uint16_t nslots;
    uint16_t nstandalone;
    uint8_t ndyn_consts;
    uint8_t tb_reach[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_cold[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_retired[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_ip_published[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_inline[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_taildup[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_no_standalone[MJ_MAX_TPL_BLOCKS];
    uint16_t tb_preds[MJ_MAX_TPL_BLOCKS];
    int16_t tb_inline_next[MJ_MAX_TPL_BLOCKS];
    int16_t tb_root[MJ_MAX_TPL_BLOCKS];
    int8_t tb_branch_const[MJ_MAX_TPL_BLOCKS];
    int16_t standalone_blocks[MJ_MAX_TPL_BLOCKS];
    int16_t val_slot[_PyTRACE_TPL_MAX_VALUES];
    uint8_t val_cstate[_PyTRACE_TPL_MAX_VALUES];
    int64_t val_cval[_PyTRACE_TPL_MAX_VALUES];
    TplDynConst dyn_consts[TPL_MAX_DYN_CONSTS];
} TplFullVariant;

typedef struct {
    uint8_t val_rep[_PyTRACE_TPL_MAX_VALUES];
    uint8_t tb_pure_miss_0[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_pure_miss_1[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_force_cold[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_retires[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_publishes_ip[MJ_MAX_TPL_BLOCKS];
    uint8_t has_publishes_ip;
    uint8_t split_kind;
    uint8_t split_opd;
    uint8_t cached_is_return_arm;
    /* full[0] is default (or split == 0); full[1] is used when split != 0. */
    TplFullVariant full[2];
} TplAnalyzeEntry;

static TplAnalyzeEntry *tpl_analyze_cache[_PyTRACE_TPL_NTEMPLATES];
static PyMutex tpl_analyze_mutex = {0};

static const TplAnalyzeEntry *tpl_analyze_cache_get(const _PyTraceTpl *t);

void
_PyMethodJit_ComputePureMiss(const _PyTraceTpl *t, const int64_t *consts,
                             uint8_t *tb_pure_miss, int treat_raise_as_miss)
{
    const TplAnalyzeEntry *ce = tpl_analyze_cache_get(t);
    if (ce != NULL) {
        memcpy(tb_pure_miss,
               treat_raise_as_miss ? ce->tb_pure_miss_1 : ce->tb_pure_miss_0,
               (size_t)t->nblocks);
        return;
    }
    compute_pure_miss_raw(t, consts, tb_pure_miss, treat_raise_as_miss);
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
            return _PyJitFold_EvalPureOp(op->op, cv, op->nargs, out);
        }
        default:
            return 0;
    }
}

/* Pass 1: initialize value/block arrays, fix struct-pointer PTR reps, and
 * propagate pure-miss blocks. */
static void
wc_analyze_init_and_pure_miss(WordCtx *wc, const TplAnalyzeEntry *ce)
{
    const _PyTraceTpl *t = wc->tpl;
    int nv = t->nvalues;
    int nb = t->nblocks;
    if (nv > 0) {
        memset(wc->val_slot, 0xFF, (size_t)nv * sizeof(int16_t));
        memset(wc->val_recipe, 0xFF, (size_t)nv);
        memset(wc->val_cstate, 0, (size_t)nv);
        memset(wc->val_cval, 0, (size_t)nv * sizeof(int64_t));
    }
    if (ce != NULL) {
        if (nv > 0) {
            memcpy(wc->val_rep, ce->val_rep, (size_t)nv);
        }
    }
    else {
        for (int v = 0; v < nv; v++) {
            wc->val_rep[v] = _PyTRACE_TPLV_REP(TPL_VALUE(t, v));
        }
        for (int bi = 0; bi < nb; bi++) {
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
                        if (e->block == _PyTRACE_TPL_NO_BLOCK) {
                            continue;
                        }
                        const _PyTraceTplBlock *tb = TPL_BLOCK(t, e->block);
                        if (tb->nparams > e->nargs) {
                            wc->val_rep[TPL_PARAM(t, tb, 0)] = _PyJIT_REP_PTR;
                        }
                    }
                }
            }
        }
    }
    if (nb > 0) {
        memset(wc->tb_block, 0xFF, (size_t)nb * sizeof(int32_t));
        memset(wc->tb_reach, 0, (size_t)nb);
        memset(wc->tb_cold, 1, (size_t)nb);
        memset(wc->tb_retired, 0, (size_t)nb);
        memset(wc->tb_ip_published, 0, (size_t)nb);
        memset(wc->tb_inline, 0, (size_t)nb);
        memset(wc->tb_taildup, 0, (size_t)nb);
        memset(wc->tb_no_standalone, 0, (size_t)nb);
        memset(wc->tb_preds, 0, (size_t)nb * sizeof(uint16_t));
        memset(wc->tb_inline_next, 0xFF, (size_t)nb * sizeof(int16_t));
        memset(wc->tb_root, 0xFF, (size_t)nb * sizeof(int16_t));
        memset(wc->tb_branch_const, 0xFF, (size_t)nb);
    }
    if (ce != NULL) {
        memcpy(wc->tb_pure_miss, ce->tb_pure_miss_0, (size_t)nb);
    }
    else {
        compute_pure_miss_raw(t, wc->consts, wc->tb_pure_miss, 0);
    }
}

static int
wc_sccp_visit_edge(WordCtx *wc, const _PyTraceTplEdge *e)
{
    const _PyTraceTpl *t = wc->tpl;
    int dst = e->block;
    int changed = 0;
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
    return changed;
}

/* Pass 2: optimistic template-level SCCP + reachability + active predecessor
 * counts. */
static void
wc_analyze_sccp(WordCtx *wc)
{
    const _PyTraceTpl *t = wc->tpl;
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
                    if (e->block != _PyTRACE_TPL_NO_BLOCK && !wc->tb_pure_miss[e->block]) {
                        changed |= wc_sccp_visit_edge(wc, e);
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
                if (e->block != _PyTRACE_TPL_NO_BLOCK && !wc->tb_pure_miss[e->block]) {
                    wc->tb_preds[e->block]++;
                }
            }
        }
    }
}

/* Pass 3: hot-only BFS from block 0 and Return.* frame-retirement propagation. */
static void
wc_analyze_hot_cold_and_retire(WordCtx *wc, const TplAnalyzeEntry *ce)
{
    const _PyTraceTpl *t = wc->tpl;
    int16_t queue[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_hot[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_force_cold_local[MJ_MAX_TPL_BLOCKS];
    const uint8_t *tb_force_cold;

    if (ce != NULL) {
        tb_force_cold = ce->tb_force_cold;
    }
    else {
        memset(tb_force_cold_local, 0, (size_t)t->nblocks);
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
                    tb_force_cold_local[bi] = 1;
                    break;
                }
            }
        }
        tb_force_cold = tb_force_cold_local;
    }

    if (!wc->force_cold) {
        memset(tb_hot, 0, (size_t)t->nblocks);
        int qh = 0, qt = 0;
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
                        wc->tb_pure_miss[e->block] || tb_force_cold[e->block] ||
                        tb_hot[e->block]) {
                        continue;
                    }
                    tb_hot[e->block] = 1;
                    wc->tb_cold[e->block] = 0;
                    queue[qt++] = (int16_t)e->block;
                }
            }
        }
    }

    /* For Return.* arms, mark every block reachable after own.Retire* as
     * frame-retired so subsequent _PyMethodJit_BeClose() calls never write a
     * freed frame's instr_ptr. */
    if (!wc->is_return_arm) {
        return;
    }
    int qh = 0, qt = 0;
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi]) {
            continue;
        }
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        int retires = 0;
        if (ce != NULL) {
            retires = ce->tb_retires[bi];
        }
        else {
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                if (op->code == _PyTRACE_TPL_OP &&
                    (op->op == _PyJIT_OP_own_RetireFrame ||
                     op->op == _PyJIT_OP_own_RetireFixed)) {
                    retires = 1;
                    break;
                }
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

/* Pass 4: must-dataflow for intra-word Frame.instr_ptr publication. */
static void
wc_analyze_ip_publish(WordCtx *wc, const TplAnalyzeEntry *ce)
{
    const _PyTraceTpl *t = wc->tpl;
    if (t->nblocks <= 1) {
        wc->tb_ip_published[0] = 0;
        return;
    }
    if (ce != NULL && !ce->has_publishes_ip) {
        memset(wc->tb_ip_published, 0, (size_t)t->nblocks);
        return;
    }
    uint8_t tb_publishes_ip_local[MJ_MAX_TPL_BLOCKS];
    const uint8_t *tb_publishes_ip;
    if (ce != NULL) {
        tb_publishes_ip = ce->tb_publishes_ip;
    }
    else {
        memset(tb_publishes_ip_local, 0, (size_t)t->nblocks);
        int any_pub = 0;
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
                    !_PyMethodJit_OpInlinesCall(op->op)) {
                    tb_publishes_ip_local[bi] = 1;
                    any_pub = 1;
                    break;
                }
            }
        }
        if (!any_pub) {
            memset(wc->tb_ip_published, 0, (size_t)t->nblocks);
            return;
        }
        tb_publishes_ip = tb_publishes_ip_local;
    }
    wc->tb_ip_published[0] = 0;
    for (int bi = 1; bi < t->nblocks; bi++) {
        wc->tb_ip_published[bi] =
            (wc->tb_reach[bi] && !wc->tb_pure_miss[bi] && !wc->tb_retired[bi]) ? 1 : 0;
    }
    for (int pass = 0; pass < 16; pass++) {
        int changed = 0;
        for (int bi = 0; bi < t->nblocks; bi++) {
            if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi] ||
                wc->tb_ip_published[bi] ||
                (tb_publishes_ip[bi] && !wc->tb_retired[bi])) {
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
}

static int
wc_taildup_op_forbidden(const _PyTraceTplOp *op, int forbid_record_call)
{
    switch (op->code) {
        case _PyTRACE_TPL_ARGS_SPEND:
        case _PyTRACE_TPL_RECIPE:
        case _PyTRACE_TPL_PUBLISH_ITEMS:
        case _PyTRACE_TPL_TAKE_HOMES:
        case _PyTRACE_TPL_TAKE_SPAN:
        case _PyTRACE_TPL_CLOSE_ITEMS:
        case _PyTRACE_TPL_CASES:
            return 1;
        case _PyTRACE_TPL_TAKE_RANGE:
            return op->flags == _PyTRACE_TPL_NO_OPERAND;
        case _PyTRACE_TPL_OP:
            return (_PyJit_Ops[op->op].lowering == _PyJIT_LOWER_CALL &&
                    _PyMethodPlan_NeedsDrainAfter(op->op)) ||
                   op_splits_push_head(op->op) ||
                   (forbid_record_call && op->op == _PyJIT_OP_fb_RecordCallTarget);
        default:
            return 0;
    }
}

static int
wc_taildup_check_inline_chain(const WordCtx *wc, const uint16_t *tb_tail_ops,
                              int start_bi, int *total_ops)
{
    const _PyTraceTpl *t = wc->tpl;
    int cur = start_bi;
    int depth = 0;
    while (cur >= 0 && depth++ < 8) {
        const _PyTraceTplBlock *cb = TPL_BLOCK(t, cur);
        *total_ops += cb->nops;
        if (*total_ops > 24) {
            return 0;
        }
        int next_cur = -1;
        for (int k = 0; k < cb->nops; k++) {
            const _PyTraceTplOp *cop = TPL_OP(t, cb->ops + k);
            if (cop->code == _PyTRACE_TPL_GOTO) {
                const _PyTraceTplEdge *ce = TPL_EDGE(t, cop->aux);
                if (ce->block == _PyTRACE_TPL_NO_BLOCK || wc->tb_pure_miss[ce->block]) {
                    continue;
                }
                if (wc->tb_inline[ce->block] &&
                    wc->tb_inline_next[cur] == (int16_t)ce->block) {
                    next_cur = ce->block;
                }
                else if (wc->tb_taildup[ce->block]) {
                    *total_ops += tb_tail_ops[ce->block];
                    if (*total_ops > 24) {
                        return 0;
                    }
                }
                else {
                    return 0;
                }
            }
            else if (_PyMethodJit_TplOpActiveEdges(cop) > 0 ||
                     wc_taildup_op_forbidden(cop, 0)) {
                return 0;
            }
        }
        cur = next_cur;
    }
    return depth < 8;
}

static int
wc_taildup_check_block(const WordCtx *wc, const uint16_t *tb_tail_ops,
                       int bi, int *out_ops)
{
    const _PyTraceTpl *t = wc->tpl;
    const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
    if (b->nops > 24) {
        return 0;
    }
    int total_ops = b->nops;
    for (int i = 0; i < b->nops; i++) {
        const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
        if (wc_taildup_op_forbidden(op, 1)) {
            return 0;
        }
        if (op->code == _PyTRACE_TPL_GOTO) {
            const _PyTraceTplEdge *ge = TPL_EDGE(t, op->aux);
            if (ge->block == _PyTRACE_TPL_NO_BLOCK || wc->tb_pure_miss[ge->block]) {
                continue;
            }
            if (wc->tb_taildup[ge->block]) {
                total_ops += tb_tail_ops[ge->block];
                if (total_ops > 24) {
                    return 0;
                }
            }
            else if (wc->tb_inline[ge->block] &&
                     wc->tb_inline_next[bi] == (int16_t)ge->block) {
                if (!wc_taildup_check_inline_chain(wc, tb_tail_ops, ge->block, &total_ops)) {
                    return 0;
                }
            }
            else {
                return 0;
            }
        }
        else if (op->code == _PyTRACE_TPL_BRANCH) {
            /* Allow BRANCH inside taildup only if edges are pure_miss,
             * standalone non-taildup, or already-inlined single-pred child. */
            for (int ei = 0; ei < 2; ei++) {
                const _PyTraceTplEdge *be_e = TPL_EDGE(t, op->aux + ei);
                if (be_e->block == _PyTRACE_TPL_NO_BLOCK || wc->tb_pure_miss[be_e->block]) {
                    continue;
                }
                if (be_e->block == bi || wc->tb_taildup[be_e->block]) {
                    return 0;
                }
                if (wc->tb_inline[be_e->block] &&
                    wc->tb_inline_next[bi] == (int16_t)be_e->block) {
                    const _PyTraceTplBlock *cb = TPL_BLOCK(t, be_e->block);
                    total_ops += cb->nops;
                    if (total_ops > 24 || wc->tb_inline_next[be_e->block] >= 0) {
                        return 0;
                    }
                    for (int k = 0; k < cb->nops; k++) {
                        if (_PyMethodJit_TplOpActiveEdges(TPL_OP(t, cb->ops + k)) > 0) {
                            return 0;
                        }
                    }
                }
            }
        }
    }
    *out_ops = total_ops;
    return 1;
}

/* Pass 5: classify inlineable edges, single-pred inline chains, small
 * tail-duplicable merge blocks, and inline-chain roots. */
static void
wc_analyze_inline_and_taildup(WordCtx *wc)
{
    const _PyTraceTpl *t = wc->tpl;
    uint8_t tb_inline_cand[MJ_MAX_TPL_BLOCKS];
    int16_t tb_inline_pred[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_all_inline_preds[MJ_MAX_TPL_BLOCKS];
    uint16_t tb_tail_ops[MJ_MAX_TPL_BLOCKS];

    for (int bi = 0; bi < t->nblocks; bi++) {
        tb_inline_cand[bi] = 0;
        tb_inline_pred[bi] = -1;
        tb_all_inline_preds[bi] = 1;
        tb_tail_ops[bi] = 0;
    }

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

    /* Mark single-predecessor inlineable blocks (matching hot/cold class) */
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

    /* Mark small acyclic merge blocks (e.g. ^Publish, ^Finish) as
     * tail-duplicable into every inlineable predecessor edge. */
    if (t->nblocks > 2) {
        for (int pass = 0; pass < 4; pass++) {
            int changed = 0;
            for (int bi = 1; bi < t->nblocks; bi++) {
                if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi] ||
                    wc->tb_inline[bi] || wc->tb_taildup[bi] ||
                    !tb_inline_cand[bi]) {
                    continue;
                }
                int total_ops = 0;
                if (wc_taildup_check_block(wc, tb_tail_ops, bi, &total_ops)) {
                    wc->tb_taildup[bi] = 1;
                    tb_tail_ops[bi] = (uint16_t)total_ops;
                    if (tb_all_inline_preds[bi]) {
                        wc->tb_no_standalone[bi] = 1;
                    }
                    changed = 1;
                }
            }
            if (!changed) {
                break;
            }
        }
    }

    /* Map each reachable block to its inline-chain root */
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
}

static void
wc_alloc_root_chain_slots(WordCtx *wc, const uint8_t *val_used, int root)
{
    const _PyTraceTpl *t = wc->tpl;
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
                        (!in_root[v] || (split_seen && def_seg[v] != seg)) &&
                        wc->val_slot[v] < 0) {
                        wc->val_slot[v] = alloc_tpl_slot(wc);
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
                             (split_seen && def_seg[v] != seg)) &&
                            wc->val_slot[v] < 0) {
                            wc->val_slot[v] = alloc_tpl_slot(wc);
                        }
                    }
                }
            }
            if (op->dst != _PyTRACE_TPL_NO_VALUE) {
                in_root[op->dst] = 1;
                def_seg[op->dst] = (int16_t)seg;
            }
            int splits =
                op->code == _PyTRACE_TPL_ARGS_SPEND ||
                (op->code == _PyTRACE_TPL_TAKE_RANGE &&
                 op->flags == _PyTRACE_TPL_NO_OPERAND) ||
                (op->code == _PyTRACE_TPL_OP &&
                 ((_PyJit_Ops[op->op].lowering == _PyJIT_LOWER_CALL &&
                   _PyMethodPlan_NeedsDrainAfter(op->op)) ||
                  op_splits_push_head(op->op)));
            if (splits) {
                split_seen = 1;
                seg++;
            }
        }
        bi = next_bi;
    }
}

/* Pass 6a: backward template-value liveness, cross-block/cross-split tpl_slot
 * allocation, and deferred record-call detection (no MJBlock allocation). */
static void
wc_analyze_liveness_and_slots(WordCtx *wc)
{
    const _PyTraceTpl *t = wc->tpl;
    uint8_t val_used[_PyTRACE_TPL_MAX_VALUES];
    memset(val_used, 0, (size_t)t->nvalues);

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
            for (int j = 0; j < op->nargs; j++) {
                const _PyTraceTplArg *a = TPL_ARG(t, op, j);
                if (a->kind == _PyTRACE_TPLARG_VALUE) {
                    val_used[a->index] = 1;
                }
            }
        }
    }
    for (int pass = 0; pass < 8 && t->nblocks > 1; pass++) {
        int changed = 0;
        for (int bi = t->nblocks - 1; bi >= 0; bi--) {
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
        if (!changed) {
            break;
        }
    }

    /* Allocate tpl_slots for live, non-constant params of standalone blocks. */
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

    /* Walk each standalone root's inline + taildup chain to detect
     * cross-root or cross-split uses. */
    for (int root = 0; root < t->nblocks; root++) {
        if (!wc->tb_reach[root] || wc->tb_pure_miss[root] ||
            wc->tb_inline[root] || wc->tb_no_standalone[root]) {
            continue;
        }
        wc_alloc_root_chain_slots(wc, val_used, root);
    }

    wc->defer_record_call = (uint8_t)(has_record_call && has_fb_tick);
    wc->pending_record_call = 0;
    wc->record_fn_slot = -1;
    wc->record_fb_slot = -1;
}

static int
wc_alloc_standalone_blocks(WordCtx *wc)
{
    const _PyTraceTpl *t = wc->tpl;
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

/* ---- Static per-template cache builder & applier ----------------------- */

typedef struct {
    WordCtx *wc;
    TplFullVariant *fv;
    int has_self_val; /* -1 if not specializing HasSelf, else 0 or 1 */
    int split_opd;    /* -1 if not specializing branch opd, else operand index */
    int split_val;    /* 0 or 1 when split_opd >= 0 */
    int *out_split_opd;
    uint8_t dyn_kind[_PyTRACE_TPL_MAX_VALUES];
    uint16_t dyn_aux[_PyTRACE_TPL_MAX_VALUES];
} TplStaticSccpCtx;

static int
tpl_pure_op_total(uint16_t jit_op, int nargs)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[jit_op];
    if (jit_op == _PyJIT_OP_val_FromInlineInt) {
        return 1;
    }
    if (nargs == 2 && info->eval == NULL &&
        jit_op != _PyJIT_OP_arith_Shl && jit_op != _PyJIT_OP_arith_Shr &&
        jit_op != _PyJIT_OP_arith_ShrU) {
        uint64_t probe[2] = {0, 0};
        int64_t out = 0;
        return _PyJitFold_EvalPureOp(jit_op, probe, 2, &out);
    }
    return 0;
}

/* Classify whether arg a is statically constant (1), word-dependent constant
 * (3, with dyn_kind/dyn_aux), or dynamic/varying (0). */
static int
tpl_static_arg_kind(const TplStaticSccpCtx *sc, const _PyTraceTplArg *a,
                    int64_t *out, uint8_t *dk, uint16_t *da)
{
    const WordCtx *wc = sc->wc;
    switch (a->kind) {
        case _PyTRACE_TPLARG_CONST:
            *out = wc->consts[a->index];
            return 1;
        case _PyTRACE_TPLARG_NULL:
            *out = 0;
            return 1;
        case _PyTRACE_TPLARG_IMM:
            *dk = TPL_DYN_OPD;
            *da = (uint16_t)a->index;
            return 3;
        case _PyTRACE_TPLARG_SITE:
            *dk = TPL_DYN_SITE;
            *da = 0;
            return 3;
        case _PyTRACE_TPLARG_NEXT:
            *dk = TPL_DYN_NEXT;
            *da = 0;
            return 3;
        case _PyTRACE_TPLARG_VALUE: {
            uint8_t st = wc->val_cstate[a->index];
            if (st == 1) {
                *out = wc->val_cval[a->index];
                return 1;
            }
            if (st == 3) {
                uint8_t k = sc->dyn_kind[a->index];
                if (k == TPL_DYN_PURE || k == TPL_DYN_COPY) {
                    *dk = TPL_DYN_COPY;
                    *da = a->index;
                }
                else {
                    *dk = k;
                    *da = sc->dyn_aux[a->index];
                }
                return 3;
            }
            return 0;
        }
        default:
            return 0;
    }
}

static int
tpl_static_meet_dyn(TplStaticSccpCtx *sc, uint16_t v, uint8_t dk, uint16_t da)
{
    uint8_t cur = sc->wc->val_cstate[v];
    if (cur == 0) {
        if (sc->fv->ndyn_consts >= TPL_MAX_DYN_CONSTS) {
            return -1;
        }
        sc->wc->val_cstate[v] = 3;
        sc->dyn_kind[v] = dk;
        sc->dyn_aux[v] = da;
        sc->fv->dyn_consts[sc->fv->ndyn_consts++] = (TplDynConst){v, da, dk};
        return 1;
    }
    if (cur == 3 && sc->dyn_kind[v] == dk && sc->dyn_aux[v] == da) {
        return 0;
    }
    return -1;
}

static int
tpl_static_eval_pure_op(const TplStaticSccpCtx *sc, const _PyTraceTplOp *op,
                        int64_t *cv, uint8_t *dk, uint16_t *da)
{
    const _PyTraceTpl *t = sc->wc->tpl;
    if (op->op == _PyJIT_OP_frame_HasSelf && op->nargs == 1) {
        if (sc->has_self_val < 0) {
            return -1;
        }
        int64_t av = 0;
        uint8_t ajk = 0;
        uint16_t aja = 0;
        int ak = tpl_static_arg_kind(sc, TPL_ARG(t, op, 0), &av, &ajk, &aja);
        if (ak == 3 && ajk == TPL_DYN_SITE) {
            *cv = sc->has_self_val;
            return 1;
        }
        return -1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
    if (!info->pure || info->ncases != 1 || info->nrequires != 0 ||
        op->nargs == 0 || op->nargs > _PyJIT_MAX_ARGS) {
        return 0;
    }
    uint64_t args_v[_PyJIT_MAX_ARGS] = {0};
    int has_dyn = 0;
    for (int j = 0; j < op->nargs; j++) {
        int64_t av = 0;
        uint8_t ajk = 0;
        uint16_t aja = 0;
        int ak = tpl_static_arg_kind(sc, TPL_ARG(t, op, j), &av, &ajk, &aja);
        if (ak == 3) {
            has_dyn = 1;
            continue;
        }
        if (ak != 1) {
            return 0;
        }
        args_v[j] = (uint64_t)av;
    }
    if (has_dyn) {
        if (!tpl_pure_op_total(op->op, op->nargs)) {
            return -1;
        }
        *dk = TPL_DYN_PURE;
        *da = (uint16_t)(op - TPL_OP(t, 0));
        return 3;
    }
    return _PyJitFold_EvalPureOp(op->op, args_v, op->nargs, cv) ? 1 : 0;
}

/* Returns -1 if template cannot be statically cached, 0 if unchanged, 1 if changed. */
static int
tpl_static_step_def(TplStaticSccpCtx *sc, const _PyTraceTplOp *op)
{
    WordCtx *wc = sc->wc;
    const _PyTraceTpl *t = wc->tpl;
    int64_t cv = 0;
    uint8_t dk = 0;
    uint16_t da = 0;
    int kind = 0;
    switch (op->code) {
        case _PyTRACE_TPL_CONST:
            if (op->nargs >= 1) {
                kind = tpl_static_arg_kind(sc, TPL_ARG(t, op, 0), &cv, &dk, &da);
            }
            break;
        case _PyTRACE_TPL_COUNT:
        case _PyTRACE_TPL_SLOT:
            dk = TPL_DYN_OPD;
            da = (uint16_t)op->aux;
            kind = 3;
            break;
        case _PyTRACE_TPL_DISCARD:
            dk = TPL_DYN_DISCARD;
            da = 0;
            kind = 3;
            break;
        case _PyTRACE_TPL_OP:
            kind = tpl_static_eval_pure_op(sc, op, &cv, &dk, &da);
            if (kind < 0) {
                return -1;
            }
            break;
        default:
            break;
    }
    if (kind == 3) {
        return tpl_static_meet_dyn(sc, op->dst, dk, da);
    }
    if (wc->val_cstate[op->dst] == 3) {
        return -1;
    }
    return kind == 1
        ? wc_tpl_meet_const(wc, op->dst, 1, cv)
        : wc_tpl_meet_const(wc, op->dst, 2, 0);
}

/* Returns -1 if template cannot be statically cached, 0 if unchanged, 1 if changed. */
static int
tpl_static_visit_edge(TplStaticSccpCtx *sc, const _PyTraceTplEdge *e)
{
    WordCtx *wc = sc->wc;
    const _PyTraceTpl *t = wc->tpl;
    int dst = e->block;
    int changed = 0;
    if (!wc->tb_reach[dst]) {
        wc->tb_reach[dst] = 1;
        changed = 1;
    }
    const _PyTraceTplBlock *db = TPL_BLOCK(t, dst);
    int npayload = db->nparams - e->nargs;
    for (int p = 0; p < npayload; p++) {
        uint16_t pv = TPL_PARAM(t, db, p);
        if (wc->val_cstate[pv] == 3) {
            return -1;
        }
        changed |= wc_tpl_meet_const(wc, pv, 2, 0);
    }
    for (int j = 0; j < e->nargs; j++) {
        uint16_t pv = TPL_PARAM(t, db, npayload + j);
        int64_t ev = 0;
        uint8_t dk = 0;
        uint16_t da = 0;
        int ek = tpl_static_arg_kind(sc, TPL_EDGE_ARG(t, e, j), &ev, &dk, &da);
        if (ek == 3) {
            int rc = tpl_static_meet_dyn(sc, pv, dk, da);
            if (rc < 0) {
                return -1;
            }
            changed |= rc;
        }
        else {
            if (wc->val_cstate[pv] == 3) {
                return -1;
            }
            changed |= (ek == 1)
                ? wc_tpl_meet_const(wc, pv, 1, ev)
                : wc_tpl_meet_const(wc, pv, 2, 0);
        }
    }
    return changed;
}

static int
tpl_static_sccp_block(TplStaticSccpCtx *sc, int bi)
{
    WordCtx *wc = sc->wc;
    const _PyTraceTpl *t = wc->tpl;
    const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
    int changed = 0;
    for (int i = 0; i < b->nops; i++) {
        const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
        if (op->dst != _PyTRACE_TPL_NO_VALUE) {
            int rc = tpl_static_step_def(sc, op);
            if (rc < 0) {
                return -1;
            }
            changed |= rc;
        }
        if (op->code == _PyTRACE_TPL_BRANCH && op->nargs >= 1) {
            int64_t cond_v = 0;
            uint8_t dk = 0;
            uint16_t da = 0;
            int ck = tpl_static_arg_kind(sc, TPL_ARG(t, op, 0), &cond_v, &dk, &da);
            if (ck == 3) {
                if (dk == TPL_DYN_OPD && da < 16) {
                    if (sc->split_opd == (int)da) {
                        cond_v = sc->split_val;
                        ck = 1;
                    }
                    else {
                        if (sc->split_opd < 0 && sc->out_split_opd != NULL) {
                            *sc->out_split_opd = (int)da;
                        }
                        return -1;
                    }
                }
                else {
                    return -1;
                }
            }
            int8_t new_bc = (ck == 1)
                ? (int8_t)(cond_v != 0 ? 0 : 1) : (int8_t)-1;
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
            int rc = tpl_static_visit_edge(sc, e);
            if (rc < 0) {
                return -1;
            }
            changed |= rc;
        }
    }
    return changed;
}

static int
tpl_static_sccp(WordCtx *wc, TplFullVariant *fv, int has_self_val,
                int split_opd, int split_val, int *out_split_opd)
{
    const _PyTraceTpl *t = wc->tpl;
    TplStaticSccpCtx sc;
    sc.wc = wc;
    sc.fv = fv;
    sc.has_self_val = has_self_val;
    sc.split_opd = split_opd;
    sc.split_val = split_val;
    sc.out_split_opd = out_split_opd;
    fv->ndyn_consts = 0;
    wc->tb_reach[0] = 1;

    for (int pass = 0; pass < 16; pass++) {
        int changed = 0;
        for (int bi = 0; bi < t->nblocks; bi++) {
            if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi]) {
                continue;
            }
            int rc = tpl_static_sccp_block(&sc, bi);
            if (rc < 0) {
                return 0;
            }
            changed |= rc;
        }
        if (!changed || t->nblocks == 1) {
            break;
        }
    }

    /* Convert word-const marker (3) to regular const state (1) for Passes 3-6. */
    for (int v = 0; v < t->nvalues; v++) {
        if (wc->val_cstate[v] == 3) {
            wc->val_cstate[v] = 1;
        }
    }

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
                if (e->block != _PyTRACE_TPL_NO_BLOCK && !wc->tb_pure_miss[e->block]) {
                    wc->tb_preds[e->block]++;
                }
            }
        }
    }
    return 1;
}

static void
tpl_build_full_variant(TplAnalyzeEntry *ce, TplFullVariant *fv,
                       const _PyTraceTpl *t, int tid,
                       const int64_t *static_consts, int has_self_val,
                       int split_opd, int split_val, int *out_split_opd)
{
    int nb = t->nblocks;
    int nv = t->nvalues;
    fv->ok = 0;

    MJMethod dummy_m;
    memset(&dummy_m, 0, sizeof(dummy_m));
    WordCtx tmp;
    tmp.m = &dummy_m;
    tmp.tpl = t;
    memcpy(tmp.consts, static_consts, sizeof(tmp.consts));
    tmp.is_return_arm = (tid < ROP_NUM_ARMS &&
                         _PyIR_HandlerFamily[ROP_FIRST_HANDLER + tid] == IR_FAMILY_Return);
    tmp.force_cold = 0;
    tmp.entry_bid = 0;
    tmp.next_slot = 0;

    wc_analyze_init_and_pure_miss(&tmp, ce);
    if (!tpl_static_sccp(&tmp, fv, has_self_val, split_opd, split_val,
                         out_split_opd)) {
        return;
    }
    wc_analyze_hot_cold_and_retire(&tmp, ce);
    wc_analyze_ip_publish(&tmp, ce);
    wc_analyze_inline_and_taildup(&tmp);
    wc_analyze_liveness_and_slots(&tmp);

    ce->cached_is_return_arm = tmp.is_return_arm;
    fv->defer_record_call = tmp.defer_record_call;
    fv->nslots = tmp.next_slot;
    memcpy(fv->tb_reach, tmp.tb_reach, (size_t)nb);
    memcpy(fv->tb_cold, tmp.tb_cold, (size_t)nb);
    memcpy(fv->tb_retired, tmp.tb_retired, (size_t)nb);
    memcpy(fv->tb_ip_published, tmp.tb_ip_published, (size_t)nb);
    memcpy(fv->tb_inline, tmp.tb_inline, (size_t)nb);
    memcpy(fv->tb_taildup, tmp.tb_taildup, (size_t)nb);
    memcpy(fv->tb_no_standalone, tmp.tb_no_standalone, (size_t)nb);
    memcpy(fv->tb_preds, tmp.tb_preds, (size_t)nb * sizeof(uint16_t));
    memcpy(fv->tb_inline_next, tmp.tb_inline_next, (size_t)nb * sizeof(int16_t));
    memcpy(fv->tb_root, tmp.tb_root, (size_t)nb * sizeof(int16_t));
    memcpy(fv->tb_branch_const, tmp.tb_branch_const, (size_t)nb);
    if (nv > 0) {
        memcpy(fv->val_slot, tmp.val_slot, (size_t)nv * sizeof(int16_t));
        memcpy(fv->val_cstate, tmp.val_cstate, (size_t)nv);
        memcpy(fv->val_cval, tmp.val_cval, (size_t)nv * sizeof(int64_t));
    }
    uint16_t nsa = 0;
    for (int bi = 1; bi < nb; bi++) {
        if (tmp.tb_reach[bi] && !tmp.tb_pure_miss[bi] &&
            !tmp.tb_inline[bi] && !tmp.tb_no_standalone[bi]) {
            fv->standalone_blocks[nsa++] = (int16_t)bi;
        }
    }
    fv->nstandalone = nsa;
    fv->ok = 1;
}

static void
tpl_analyze_cache_build(TplAnalyzeEntry *ce, const _PyTraceTpl *t, int tid)
{
    int nb = t->nblocks;
    int nv = t->nvalues;
    int64_t static_consts[_PyTRACE_TPL_NCONSTS];
    tpl_init_consts(static_consts);

    for (int v = 0; v < nv; v++) {
        ce->val_rep[v] = _PyTRACE_TPLV_REP(TPL_VALUE(t, v));
    }
    memset(ce->tb_force_cold, 0, (size_t)nb);
    memset(ce->tb_retires, 0, (size_t)nb);
    memset(ce->tb_publishes_ip, 0, (size_t)nb);
    ce->has_publishes_ip = 0;
    ce->split_kind = TPL_SPLIT_NONE;
    ce->split_opd = 0;
    ce->full[0].ok = 0;
    ce->full[1].ok = 0;

    for (int bi = 0; bi < nb; bi++) {
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            if (op->code == _PyTRACE_TPL_OP && op->op == _PyJIT_OP_frame_HasSelf) {
                ce->split_kind = TPL_SPLIT_HAS_SELF;
            }
            if (op->code == _PyTRACE_TPL_FB_LOAD && op->nargs >= 1) {
                const _PyTraceTplArg *a = TPL_ARG(t, op, 0);
                if (a->kind == _PyTRACE_TPLARG_VALUE) {
                    ce->val_rep[a->index] = _PyJIT_REP_PTR;
                }
            }
            else if (op->code == _PyTRACE_TPL_CASES) {
                const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
                for (int ci = 0; ci < op->flags && ci < info->ncases; ci++) {
                    if (info->cases[ci] != _PyJIT_REP_PTR) {
                        continue;
                    }
                    const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ci);
                    if (e->block == _PyTRACE_TPL_NO_BLOCK) {
                        continue;
                    }
                    const _PyTraceTplBlock *tb = TPL_BLOCK(t, e->block);
                    if (tb->nparams > e->nargs) {
                        ce->val_rep[TPL_PARAM(t, tb, 0)] = _PyJIT_REP_PTR;
                    }
                }
            }
            if (bi >= 1 &&
                ((op->code == _PyTRACE_TPL_OP &&
                  (op->op == _PyJIT_OP_frame_PushAttrFrame ||
                   op->op == _PyJIT_OP_frame_PushGetitem)) ||
                 (op->code == _PyTRACE_TPL_CASES &&
                  ((t == template_of(ROP_HANDLER_CallEx_Py) &&
                    op->op == _PyJIT_OP_call_NativeEx) ||
                   (t == template_of(ROP_HANDLER_CallEx_NonPy) &&
                    op->op == _PyJIT_OP_call_PushPythonEx))))) {
                ce->tb_force_cold[bi] = 1;
            }
            if (op->code == _PyTRACE_TPL_OP &&
                (op->op == _PyJIT_OP_own_RetireFrame ||
                 op->op == _PyJIT_OP_own_RetireFixed)) {
                ce->tb_retires[bi] = 1;
            }
            if ((op->code == _PyTRACE_TPL_OP || op->code == _PyTRACE_TPL_CASES) &&
                _PyJit_Ops[op->op].lowering == _PyJIT_LOWER_CALL &&
                _PyMethodJit_NeedsIpBeforeCall(op->op) &&
                !_PyMethodJit_OpInlinesCall(op->op)) {
                ce->tb_publishes_ip[bi] = 1;
                ce->has_publishes_ip = 1;
            }
        }
    }
    compute_pure_miss_raw(t, static_consts, ce->tb_pure_miss_0, 0);
    compute_pure_miss_raw(t, static_consts, ce->tb_pure_miss_1, 1);

    if (ce->split_kind == TPL_SPLIT_HAS_SELF) {
        tpl_build_full_variant(ce, &ce->full[0], t, tid, static_consts,
                               0, -1, 0, NULL);
        tpl_build_full_variant(ce, &ce->full[1], t, tid, static_consts,
                               1, -1, 0, NULL);
    }
    else {
        int discovered_opd = -1;
        tpl_build_full_variant(ce, &ce->full[0], t, tid, static_consts,
                               -1, -1, 0, &discovered_opd);
        if (!ce->full[0].ok && discovered_opd >= 0) {
            ce->split_kind = TPL_SPLIT_OPD_BOOL;
            ce->split_opd = (uint8_t)discovered_opd;
            tpl_build_full_variant(ce, &ce->full[0], t, tid, static_consts,
                                   -1, discovered_opd, 0, NULL);
            tpl_build_full_variant(ce, &ce->full[1], t, tid, static_consts,
                                   -1, discovered_opd, 1, NULL);
        }
    }
}

static const TplAnalyzeEntry *
tpl_analyze_cache_get(const _PyTraceTpl *t)
{
    if (t == NULL || t->nblocks > MJ_MAX_TPL_BLOCKS ||
        t->nvalues > _PyTRACE_TPL_MAX_VALUES) {
        return NULL;
    }
    ptrdiff_t tid = t - _PyTrace_Templates;
    if (tid < 0 || tid >= _PyTRACE_TPL_NTEMPLATES) {
        return NULL;
    }
    const TplAnalyzeEntry *ce = (const TplAnalyzeEntry *)
        _Py_atomic_load_ptr_acquire(&tpl_analyze_cache[tid]);
    if (ce != NULL) {
        return ce;
    }
    PyMutex_Lock(&tpl_analyze_mutex);
    ce = (const TplAnalyzeEntry *)
        _Py_atomic_load_ptr_relaxed(&tpl_analyze_cache[tid]);
    if (ce == NULL) {
        TplAnalyzeEntry *entry = PyMem_RawCalloc(1, sizeof(TplAnalyzeEntry));
        if (entry != NULL) {
            tpl_analyze_cache_build(entry, t, (int)tid);
            _Py_atomic_store_ptr_release(&tpl_analyze_cache[tid], entry);
            ce = entry;
        }
    }
    PyMutex_Unlock(&tpl_analyze_mutex);
    return ce;
}

static int
wc_apply_cached_analysis(WordCtx *wc, const TplAnalyzeEntry *ce,
                         const TplFullVariant *fv)
{
    const _PyTraceTpl *t = wc->tpl;
    int nb = t->nblocks;
    int nv = t->nvalues;

    if (nv > 0) {
        memcpy(wc->val_rep, ce->val_rep, (size_t)nv);
        memset(wc->val_recipe, 0xFF, (size_t)nv);
        memcpy(wc->val_cstate, fv->val_cstate, (size_t)nv);
        memcpy(wc->val_cval, fv->val_cval, (size_t)nv * sizeof(int64_t));
        uint16_t base_slot = wc->next_slot;
        if (base_slot == 0 || fv->nslots == 0) {
            memcpy(wc->val_slot, fv->val_slot, (size_t)nv * sizeof(int16_t));
        }
        else {
            for (int v = 0; v < nv; v++) {
                wc->val_slot[v] = fv->val_slot[v] >= 0
                    ? (int16_t)(fv->val_slot[v] + base_slot) : -1;
            }
        }
        wc->next_slot = (uint16_t)(base_slot + fv->nslots);
        if (wc->next_slot > wc->m->max_tpl_slots) {
            wc->m->max_tpl_slots = wc->next_slot;
        }
        for (int i = 0; i < fv->ndyn_consts; i++) {
            const TplDynConst *dc = &fv->dyn_consts[i];
            int64_t val = 0;
            switch (dc->kind) {
                case TPL_DYN_OPD:
                    val = (int64_t)wc->opd[dc->aux];
                    break;
                case TPL_DYN_DISCARD:
                    val = (int64_t)_PyFrame_DiscardSlotForCodeObject(wc->m->code);
                    break;
                case TPL_DYN_SITE:
                    val = (int64_t)(uintptr_t)&wc->m->words[wc->w];
                    break;
                case TPL_DYN_NEXT:
                    val = (int64_t)(uintptr_t)&wc->m->words[wc->w + wc->wlen];
                    break;
                case TPL_DYN_COPY:
                    val = wc->val_cval[dc->aux];
                    break;
                case TPL_DYN_PURE: {
                    const _PyTraceTplOp *op = TPL_OP(t, dc->aux);
                    uint64_t cv[_PyJIT_MAX_ARGS] = {0};
                    for (int j = 0; j < op->nargs; j++) {
                        int64_t av = 0;
                        (void)wc_tpl_arg_const(wc, TPL_ARG(t, op, j), &av);
                        cv[j] = (uint64_t)av;
                    }
                    (void)_PyJitFold_EvalPureOp(op->op, cv, op->nargs, &val);
                    break;
                }
            }
            wc->val_cval[dc->val] = val;
        }
    }

    if (nb > 0) {
        memset(wc->tb_block, 0xFF, (size_t)nb * sizeof(int32_t));
        memcpy(wc->tb_reach, fv->tb_reach, (size_t)nb);
        memcpy(wc->tb_cold, fv->tb_cold, (size_t)nb);
        memcpy(wc->tb_pure_miss, ce->tb_pure_miss_0, (size_t)nb);
        memcpy(wc->tb_retired, fv->tb_retired, (size_t)nb);
        memcpy(wc->tb_ip_published, fv->tb_ip_published, (size_t)nb);
        memcpy(wc->tb_inline, fv->tb_inline, (size_t)nb);
        memcpy(wc->tb_taildup, fv->tb_taildup, (size_t)nb);
        memcpy(wc->tb_no_standalone, fv->tb_no_standalone, (size_t)nb);
        memcpy(wc->tb_preds, fv->tb_preds, (size_t)nb * sizeof(uint16_t));
        memcpy(wc->tb_inline_next, fv->tb_inline_next, (size_t)nb * sizeof(int16_t));
        memcpy(wc->tb_root, fv->tb_root, (size_t)nb * sizeof(int16_t));
        memcpy(wc->tb_branch_const, fv->tb_branch_const, (size_t)nb);
    }

    wc->defer_record_call = fv->defer_record_call;
    wc->pending_record_call = 0;
    wc->record_fn_slot = -1;
    wc->record_fb_slot = -1;

    wc->tb_block[0] = wc->entry_bid;
    for (uint16_t i = 0; i < fv->nstandalone; i++) {
        int bi = fv->standalone_blocks[i];
        int32_t bid = _PyMethodJit_NewBlock(wc->m, -1, wc->tb_cold[bi]);
        if (bid < 0) {
            return -1;
        }
        wc->tb_block[bi] = bid;
    }
    return 0;
}

/* Pre-pass over template t: compute SCCP constants, reachability, hot/cold
 * blocks, single-pred inlineable chains, small tail-duplicable merge blocks,
 * liveness, and cross-block value slots. */
int
_PyMethodJit_WcAnalyzeTemplate(WordCtx *wc)
{
    const TplAnalyzeEntry *ce = tpl_analyze_cache_get(wc->tpl);
    if (ce != NULL && !wc->force_cold &&
        wc->is_return_arm == ce->cached_is_return_arm) {
        int variant = 0;
        if (ce->split_kind == TPL_SPLIT_HAS_SELF) {
            variant = (_PyIR_CallHasSelf(wc->m->words[wc->w]) != 0);
        }
        else if (ce->split_kind == TPL_SPLIT_OPD_BOOL) {
            variant = (wc->opd[ce->split_opd] != 0);
        }
        const TplFullVariant *fv = &ce->full[variant];
        if (fv->ok) {
            return wc_apply_cached_analysis(wc, ce, fv);
        }
    }
    wc_analyze_init_and_pure_miss(wc, ce);
    wc_analyze_sccp(wc);
    wc_analyze_hot_cold_and_retire(wc, ce);
    wc_analyze_ip_publish(wc, ce);
    wc_analyze_inline_and_taildup(wc);
    wc_analyze_liveness_and_slots(wc);
    return wc_alloc_standalone_blocks(wc);
}

/* ---- Whole-method template-slot backward liveness ---------------------- */

static_assert(_PyJIT_OP_trace_TplStore == _PyJIT_OP_trace_TplLoad + 1,
              "TplLoad and TplStore must be adjacent opcodes");

static inline uint64_t
mj_block_tpl_live_out(const MJBlock *b, int32_t bi,
                      const uint64_t *tpl_live_in, uint8_t *back_target)
{
    uint64_t live = 0;
    switch (b->term) {
        case MJ_TERM_JUMP:
        case MJ_TERM_JUMP_WARM:
        case MJ_TERM_TAKE_ARGS:
        case MJ_TERM_SPEND_ARGS: {
            int32_t s = b->succ[0];
            if (s >= 0) {
                if (back_target != NULL && s <= bi) {
                    back_target[s] = 1;
                }
                live = tpl_live_in[s];
            }
            return live;
        }
        case MJ_TERM_BRANCH: {
            int32_t s0 = b->succ[0];
            int32_t s1 = b->succ[1];
            if (s0 >= 0) {
                if (back_target != NULL && s0 <= bi) {
                    back_target[s0] = 1;
                }
                live |= tpl_live_in[s0];
            }
            if (s1 >= 0) {
                if (back_target != NULL && s1 <= bi) {
                    back_target[s1] = 1;
                }
                live |= tpl_live_in[s1];
            }
            return live;
        }
        case MJ_TERM_CASES: {
            for (int ci = 0; ci < b->u.cases.ncases; ci++) {
                int32_t s = b->succ[ci];
                if (s < 0) {
                    continue;
                }
                if (back_target != NULL && s <= bi) {
                    back_target[s] = 1;
                }
                uint64_t edge_live = tpl_live_in[s];
                int16_t ps = b->u.cases.payload_slot[ci];
                if ((uint16_t)ps < 64u) {
                    edge_live &= ~(1ULL << ps);
                }
                int16_t ss = b->u.cases.second_slot[ci];
                if ((uint16_t)ss < 64u) {
                    edge_live &= ~(1ULL << ss);
                }
                live |= edge_live;
            }
            return live;
        }
        case MJ_TERM_ALLOC_INIT: {
            int32_t s0 = b->succ[0];
            if (s0 >= 0) {
                if (back_target != NULL && s0 <= bi) {
                    back_target[s0] = 1;
                }
                uint64_t edge_live = tpl_live_in[s0];
                int16_t rs = b->u.alloc_init.result_slot;
                if ((uint16_t)rs < 64u) {
                    edge_live &= ~(1ULL << rs);
                }
                live |= edge_live;
            }
            int32_t s1 = b->succ[1];
            if (s1 >= 0) {
                if (back_target != NULL && s1 <= bi) {
                    back_target[s1] = 1;
                }
                live |= tpl_live_in[s1];
            }
            return live;
        }
        case MJ_TERM_MATERIALIZE: {
            const MJMatDesc *mat = b->u.materialize.desc;
            for (uint16_t k = 0; k < mat->tpl_count; k++) {
                uint16_t sl = (uint16_t)(mat->tpl_base + k);
                if (sl < 64u) {
                    live |= (1ULL << sl);
                }
            }
            return live;
        }
        default:
            return 0;
    }
}

static inline int
mj_block_is_zero_tpl_exit(const MJBlock *b)
{
    return b->ir->nins == 0 && b->has_fast_ret == 0 &&
           (b->term == MJ_TERM_EXIT_INTERPRET ||
            b->term == MJ_TERM_EXIT_MISS ||
            b->term == MJ_TERM_EXIT_RAISE ||
            b->term == MJ_TERM_EXIT_REDIRECT);
}

static inline uint64_t
mj_block_fast_ret_use(const MJBlock *b)
{
    uint64_t u = 0;
    if (b->has_fast_ret >= 1 && b->fast_ret_slot0 >= 0 && b->fast_ret_slot0 < 64) {
        u |= (1ULL << b->fast_ret_slot0);
    }
    if (b->has_fast_ret == 2 && b->fast_ret_slot1 >= 0 && b->fast_ret_slot1 < 64) {
        u |= (1ULL << b->fast_ret_slot1);
    }
    return u;
}

static inline void
mj_block_scan_use_kill(const _PyJitIR *ir, uint64_t *out_use, uint64_t *out_kill)
{
    uint64_t use = 0, kill = 0;
    const _PyJitIns *ins_arr = ir->ins;
    for (int32_t k = (int32_t)ir->nins - 1; k >= 0; k--) {
        uint16_t op = ins_arr[k].op;
        if (Py_UNLIKELY((uint32_t)(op - _PyJIT_OP_trace_TplLoad) <= 1u)) {
            uint64_t sl = (uint64_t)ins_arr[k].imm;
            if (sl < 64u) {
                uint64_t bit = 1ULL << sl;
                if (op == _PyJIT_OP_trace_TplStore) {
                    use &= ~bit;
                    kill |= bit;
                }
                else {
                    use |= bit;
                }
            }
        }
    }
    *out_use = use;
    *out_kill = kill;
}

static uint64_t
mj_block_scan_tpl_with_guards(const MJBlock *b, uint64_t live,
                              const uint64_t *tpl_live_in)
{
    const _PyJitIR *ir = b->ir;
    const _PyJitIns *ins_arr = ir->ins;
    for (int32_t k = (int32_t)ir->nins - 1; k >= 0; k--) {
        const _PyJitIns *ins = &ins_arr[k];
        if (ins->snap != _PyJIT_NO_SNAP) {
            assert(ins->snap < b->nguards);
            int32_t gt = b->guard_targets[ins->snap];
            if (gt >= 0) {
                live |= tpl_live_in[gt];
            }
        }
        uint16_t op = ins->op;
        if (Py_UNLIKELY((uint32_t)(op - _PyJIT_OP_trace_TplLoad) <= 1u)) {
            uint64_t sl = (uint64_t)ins->imm;
            if (sl < 64u) {
                if (op == _PyJIT_OP_trace_TplStore) {
                    live &= ~(1ULL << sl);
                }
                else {
                    live |= (1ULL << sl);
                }
            }
        }
    }
    return live;
}

/* Exact backward liveness of template slots (0..63) across all reachable blocks,
 * accounting for per-case CASES payload kills and mid-block guard targets.
 * Runs a single reverse pass computing both (use, kill) summaries and exact
 * liveness for acyclic forward-ordered CFGs; only if a backward edge targets
 * a block with non-zero liveness does it run O(1)-per-block bitset fixpoint
 * iterations without rescanning IR instructions. */
void
_PyMethodJit_ComputeTplLiveness(MJMethod *m, const uint8_t *reachable,
                                uint64_t *tpl_live_in, uint64_t *tpl_live_out)
{
    uint32_t nb = m->nblocks;
    memset(tpl_live_in, 0, (size_t)nb * sizeof(uint64_t));
    memset(tpl_live_out, 0, (size_t)nb * sizeof(uint64_t));
    if (m->max_tpl_slots == 0 || nb == 0) {
        return;
    }

    uint64_t use_s[256], kill_s[256];
    uint32_t active_s[256];
    uint8_t guard_s[256], back_s[256];
    uint64_t *blk_use = use_s;
    uint64_t *blk_kill = kill_s;
    uint32_t *active = active_s;
    uint8_t *blk_guard = guard_s;
    uint8_t *back_target = back_s;
    if (nb > 256) {
        blk_use = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint64_t));
        blk_kill = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint64_t));
        active = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
        blk_guard = _PyJitZone_Alloc(&m->zone, (size_t)nb);
        back_target = _PyJitZone_Alloc(&m->zone, (size_t)nb);
        if (blk_use == NULL || blk_kill == NULL || active == NULL ||
            blk_guard == NULL || back_target == NULL) {
            m->failed = 1;
            return;
        }
    }
    memset(back_target, 0, (size_t)nb);

    uint32_t nactive = 0;
    int need_fixpoint = 0;
    for (int32_t bi = (int32_t)nb - 1; bi >= 0; bi--) {
        if (!reachable[bi]) {
            continue;
        }
        const MJBlock *b = &m->blocks[bi];
        uint64_t use = 0, kill = 0;
        mj_block_scan_use_kill(b->ir, &use, &kill);
        uint64_t fr_use = mj_block_fast_ret_use(b);
        use |= fr_use;
        blk_use[bi] = use;
        blk_kill[bi] = kill;

        uint64_t live_out = mj_block_tpl_live_out(b, bi, tpl_live_in, back_target);
        tpl_live_out[bi] = live_out;

        uint8_t has_guard = 0;
        int any_gt_live = 0;
        for (uint16_t g = 0; g < b->nguards; g++) {
            int32_t gt = b->guard_targets[g];
            if (gt >= 0) {
                if (gt <= bi) {
                    back_target[gt] = 1;
                }
                if (!mj_block_is_zero_tpl_exit(&m->blocks[gt])) {
                    has_guard = 1;
                    if (tpl_live_in[gt] != 0) {
                        any_gt_live = 1;
                    }
                }
            }
        }
        blk_guard[bi] = has_guard;

        uint64_t live_in = Py_UNLIKELY(any_gt_live)
            ? (mj_block_scan_tpl_with_guards(b, live_out, tpl_live_in) | fr_use)
            : (use | (live_out & ~kill));
        tpl_live_in[bi] = live_in;
        if (live_in != 0 && back_target[bi]) {
            need_fixpoint = 1;
        }
        int has_succ = (b->term == MJ_TERM_JUMP ||
                        b->term == MJ_TERM_BRANCH ||
                        b->term == MJ_TERM_CASES ||
                        b->term == MJ_TERM_JUMP_WARM ||
                        b->term == MJ_TERM_TAKE_ARGS ||
                        b->term == MJ_TERM_SPEND_ARGS ||
                        b->term == MJ_TERM_ALLOC_INIT);
        if (has_succ || has_guard) {
            active[nactive++] = (uint32_t)bi;
        }
    }
    if (!Py_UNLIKELY(need_fixpoint)) {
        return;
    }

    /* active[] was collected in descending bi order, so iterate forward. */
    for (int iter = 1; iter < 32; iter++) {
        int changed = 0;
        for (uint32_t ai = 0; ai < nactive; ai++) {
            uint32_t bi = active[ai];
            const MJBlock *b = &m->blocks[bi];
            uint64_t live_out = mj_block_tpl_live_out(b, (int32_t)bi, tpl_live_in, NULL);
            tpl_live_out[bi] = live_out;

            uint64_t live_in;
            if (blk_guard[bi]) {
                int any_gt_live = 0;
                for (uint16_t g = 0; g < b->nguards; g++) {
                    int32_t gt = b->guard_targets[g];
                    if (gt >= 0 && tpl_live_in[gt] != 0) {
                        any_gt_live = 1;
                        break;
                    }
                }
                live_in = Py_UNLIKELY(any_gt_live)
                    ? (mj_block_scan_tpl_with_guards(b, live_out, tpl_live_in) |
                       mj_block_fast_ret_use(b))
                    : (blk_use[bi] | (live_out & ~blk_kill[bi]));
            }
            else {
                live_in = blk_use[bi] | (live_out & ~blk_kill[bi]);
            }
            if (live_in != tpl_live_in[bi]) {
                tpl_live_in[bi] = live_in;
                changed = 1;
            }
        }
        if (!changed) {
            break;
        }
    }
}

#endif  /* _PY_JIT_SUPPORTED */
