/*
 * Pre-expansion compilation planner and cost estimator for the Method JIT.
 * Walks _PyCodeExec words to build immutable MJWordInfo descriptors recording
 * word heads, CFG block leaders, lowerability, special-handler arms, OSR
 * sites, and virtual-iterator loops before expand.c emits _PyJitIR blocks.
 *
 * _PyMethodPlan_EstimateCompile exposes a lightweight pre-expansion size and
 * loop-activity summary to jit_policy.c without allocating IR blocks. Callee
 * inlining profitability lives separately in inline_plan.c.
 */

#include "Python.h"
#include "pycore_backoff.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_dict.h"
#include "pycore_feedback.h"
#include "pycore_function.h"
#include "pycore_ir.h"
#include "pycore_ir_exception.h"
#include "pycore_ir_outcomes.h"
#include "pycore_jit.h"
#include "pycore_lazyimportobject.h"
#include "pycore_lock.h"
#include "jit_method.h"
#include "pycore_pystate.h"
#include "pycore_rop_bind.h"
#include "pycore_rop_metadata.h"
#include "pycore_sliceobject.h"
#include "pycore_tuple.h"
#include "pycore_value.h"
#include "jit_ir.h"
#include "jit_policy.h"

#ifdef _PY_JIT_SUPPORTED

#include "jit_template.h"
#include "internal.h"

/* Single authoritative classification via _PyMethodJit_SpecialDescs[]. */
MJSpecialHandler
_PyMethodPlan_SpecialHandler(uint16_t handler)
{
    if (handler == 0) {
        return MJ_SPECIAL_NONE;
    }
    for (int k = 1; k < MJ_SPECIAL_COUNT; k++) {
        const MJSpecialDesc *d = &_PyMethodJit_SpecialDescs[k];
        if (d->handlers[0] == handler || d->handlers[1] == handler) {
            return (MJSpecialHandler)k;
        }
    }
    return MJ_SPECIAL_NONE;
}

int
_PyMethodPlan_NeedsDrainAfter(int op)
{
    return (_PyJit_OpEffectAspects[op] & _PyJIT_EFF_NEEDS_DRAIN_AFTER) != 0;
}

/* ---- Per-template immutable plan cache ---- */

typedef struct {
    uint16_t max_opd_end_bit;
    uint8_t static_ok;
    uint8_t can_fallthrough_ebb;
    uint8_t has_name_arg;
    uint8_t target_opd_mask;
    uint8_t raw_target_opd_mask;
    uint8_t name_opd_mask;
    uint8_t span16_opd_mask;
    uint8_t inline_cases_ops;
    uint8_t has_cold_exit;
    MJExpansionCost cost;
} TplPlanEntry;

static TplPlanEntry tpl_plan_cache[_PyJIT_TPL_NTEMPLATES];
static int tpl_plan_ready[_PyJIT_TPL_NTEMPLATES];
static PyMutex tpl_plan_mutex = {0};

static int tpl_can_fallthrough_ebb_raw(const _PyJitTpl *t);

static void
tpl_plan_note_arg(const _PyJitTpl *t, const _PyJitTplArg *a, TplPlanEntry *pe)
{
    if (a->kind == _PyJIT_TPLARG_NAME) {
        pe->has_name_arg = 1;
        if (a->index < t->noperands &&
            TPL_OPERAND(t, a->index)->kind != _PyJIT_TPLOPD_CALL_HOME) {
            pe->name_opd_mask |= (uint8_t)(1u << a->index);
        }
    }
    else if (a->kind == _PyJIT_TPLARG_TARGET) {
        if (a->index < t->noperands) {
            uint8_t k = TPL_OPERAND(t, a->index)->kind;
            if (k != _PyJIT_TPLOPD_TARGET && k != _PyJIT_TPLOPD_CALL_HOME) {
                pe->raw_target_opd_mask |= (uint8_t)(1u << a->index);
            }
        }
    }
}

/* Classify whether non-entry template block bi materializes as a distinct
 * MJBlock during expansion, vs. folding into an inline trace.Guard / shared
 * miss-or-raise stub / fallthrough edge. */
static int
tpl_block_materializes(const _PyJitTpl *t, int bi, uint8_t *out_has_cold_exit)
{
    if (bi == 0) {
        return 1;
    }
    const _PyJitTplBlock *b = TPL_BLOCK(t, bi);
    if (b->nops == 0) {
        return 0;
    }
    const _PyJitTplOp *last = TPL_OP(t, b->ops + b->nops - 1);
    if (last->code == _PyJIT_TPL_EXIT) {
        if (last->aux == _PyJIT_TPL_EXIT_RAISE ||
            last->aux == _PyJIT_TPL_EXIT_REDIRECT)
        {
            *out_has_cold_exit = 1;
            return 0;
        }
        if (last->aux == _PyJIT_TPL_EXIT_ENTER ||
            last->aux == _PyJIT_TPL_EXIT_RETURN)
        {
            return 1;
        }
        /* aux == 0 (next word) or aux == 1 (jump target): exit stubs fold
         * directly into successor/miss targets without a new block. */
        return b->nops > 4 ? 1 : 0;
    }
    if (last->code == _PyJIT_TPL_GOTO && b->nops <= 2) {
        return 0;
    }
    if (last->code == _PyJIT_TPL_BRANCH && b->nops <= 1) {
        return 0;
    }
    return 1;
}

static void
tpl_plan_cache_build(TplPlanEntry *pe, const _PyJitTpl *t)
{
    memset(pe, 0, sizeof(*pe));
    pe->can_fallthrough_ebb = (uint8_t)tpl_can_fallthrough_ebb_raw(t);
    if (t->backedge || t->nblocks == 0 || t->nblocks > MJ_MAX_TPL_BLOCKS ||
        t->nvalues > _PyJIT_TPL_MAX_VALUES ||
        t->noperands > _PyJIT_TPL_MAX_OPERANDS) {
        return;
    }
    uint32_t est_blocks = 0u;
    uint32_t est_insns = 0u;
    uint32_t inline_cases = 0u;
    uint8_t has_cold_exit = 0u;
    uint16_t max_end = 0;
    for (int i = 0; i < t->noperands; i++) {
        const _PyJitTplOperand *o = TPL_OPERAND(t, i);
        if (o->kind == _PyJIT_TPLOPD_CALL_HOME) {
            continue;
        }
        uint16_t end_bit = (uint16_t)(o->offset + o->bits);
        if (end_bit > max_end) {
            max_end = end_bit;
        }
        if (o->kind == _PyJIT_TPLOPD_TARGET) {
            pe->target_opd_mask |= (uint8_t)(1u << i);
        }
    }
    pe->max_opd_end_bit = max_end;

    for (int bi = 0; bi < t->nblocks; bi++) {
        const _PyJitTplBlock *b = TPL_BLOCK(t, bi);
        if (tpl_block_materializes(t, bi, &has_cold_exit)) {
            est_blocks++;
        }
        est_insns += (uint32_t)b->nops;
        for (int i = 0; i < b->nops; i++) {
            const _PyJitTplOp *op = TPL_OP(t, b->ops + i);
            for (int j = 0; j < op->nargs; j++) {
                tpl_plan_note_arg(t, TPL_ARG(t, op, j), pe);
            }
            switch (op->code) {
                case _PyJIT_TPL_UNSUPPORTED:
                    return;
                case _PyJIT_TPL_OP: {
                    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
                    if (info->lowering == _PyJIT_LOWER_NONE || info->held != 0) {
                        return;
                    }
                    if (!_PyJitOp_IsFieldOp(op->op) && info->ncases > 1) {
                        return;
                    }
                    break;
                }
                case _PyJIT_TPL_CASES: {
                    if (_PyJitOp_PolyKind(op->op) != _PyFB_POLY_NONE) {
                        est_blocks += 4u;
                        est_insns += 36u;
                    }
                    else if (op->op == _PyJIT_OP_fb_Tick) {
                        est_insns += 6u;
                    }
                    else if (_PyJitOp_IsInlineCases(op->op)) {
                        inline_cases++;
                    }
                    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
                    if (info->lowering == _PyJIT_LOWER_NONE || info->held != 0) {
                        return;
                    }
                    if (info->lowering == _PyJIT_LOWER_CALL) {
                        if (info->ncases == 0 || info->ncases > MJ_MAX_CASES ||
                            op->flags > info->ncases || info->outcomes == NULL) {
                            return;
                        }
                    }
                    else if (info->lowering == _PyJIT_LOWER_MACHINE) {
                        if (info->ncases < 2 || info->ncases > MJ_MAX_CASES) {
                            return;
                        }
                    }
                    else {
                        return;
                    }
                    for (int ei = 0; ei < op->flags; ei++) {
                        const _PyJitTplEdge *e = TPL_EDGE(t, op->aux + ei);
                        for (int j = 0; j < e->nargs; j++) {
                            tpl_plan_note_arg(t, TPL_EDGE_ARG(t, e, j), pe);
                        }
                    }
                    break;
                }
                case _PyJIT_TPL_BRANCH:
                case _PyJIT_TPL_GOTO: {
                    int nedges = op->code == _PyJIT_TPL_BRANCH ? 2 : 1;
                    for (int ei = 0; ei < nedges; ei++) {
                        const _PyJitTplEdge *e = TPL_EDGE(t, op->aux + ei);
                        for (int j = 0; j < e->nargs; j++) {
                            tpl_plan_note_arg(t, TPL_EDGE_ARG(t, e, j), pe);
                        }
                    }
                    break;
                }
                case _PyJIT_TPL_EXIT:
                    if (op->aux != 0 && op->aux != 1 &&
                        op->aux != _PyJIT_TPL_EXIT_RAISE &&
                        op->aux != _PyJIT_TPL_EXIT_REDIRECT &&
                        op->aux != _PyJIT_TPL_EXIT_ENTER &&
                        op->aux != _PyJIT_TPL_EXIT_RETURN) {
                        return;
                    }
                    if (op->aux == 1) {
                        uint16_t idx = TPL_ARG(t, op, 0)->index;
                        if (idx < t->noperands) {
                            uint8_t k = TPL_OPERAND(t, idx)->kind;
                            if (k != _PyJIT_TPLOPD_TARGET &&
                                k != _PyJIT_TPLOPD_CALL_HOME) {
                                pe->raw_target_opd_mask |= (uint8_t)(1u << idx);
                            }
                        }
                    }
                    break;
                case _PyJIT_TPL_TAKE_RANGE:
                    if (op->flags != _PyJIT_TPL_NO_OPERAND) {
                        const _PyJitTplArg *af = TPL_ARG(t, op, 2);
                        const _PyJitTplArg *an = TPL_ARG(t, op, 3);
                        if (af->kind != _PyJIT_TPLARG_CONST &&
                            af->kind != _PyJIT_TPLARG_IMM) {
                            return;
                        }
                        if (an->kind == _PyJIT_TPLARG_VALUE) {
                            if (op->aux != _PyJIT_FIELD_Tuple_items ||
                                op->flags >= t->noperands) {
                                return;
                            }
                            if (TPL_OPERAND(t, op->flags)->kind != _PyJIT_TPLOPD_CALL_HOME) {
                                pe->span16_opd_mask |= (uint8_t)(1u << op->flags);
                            }
                        }
                        else if (an->kind != _PyJIT_TPLARG_CONST &&
                                 an->kind != _PyJIT_TPLARG_IMM) {
                            return;
                        }
                    }
                    break;
                case _PyJIT_TPL_TAKE_SPAN:
                    if (op->aux >= t->noperands) {
                        return;
                    }
                    if (TPL_OPERAND(t, op->aux)->kind != _PyJIT_TPLOPD_CALL_HOME) {
                        pe->span16_opd_mask |= (uint8_t)(1u << op->aux);
                    }
                    break;
                default:
                    break;
            }
        }
    }
    if (est_blocks == 0) {
        est_blocks = 1u;
    }
    pe->has_cold_exit = has_cold_exit;
    pe->inline_cases_ops = inline_cases > UINT8_MAX ? UINT8_MAX : (uint8_t)inline_cases;
    pe->cost.blocks = est_blocks > UINT16_MAX ? UINT16_MAX : (uint16_t)est_blocks;
    pe->cost.insns = est_insns > UINT16_MAX ? UINT16_MAX : (uint16_t)est_insns;
    uint32_t hb = est_blocks * 42u;
    uint32_t cb = est_blocks * 48u;
    pe->cost.hot_bytes = hb > UINT16_MAX ? UINT16_MAX : (uint16_t)hb;
    pe->cost.cold_bytes = cb > UINT16_MAX ? UINT16_MAX : (uint16_t)cb;
    pe->static_ok = 1;
}

static const TplPlanEntry *
tpl_plan_cache_get(const _PyJitTpl *t)
{
    if (t == NULL) {
        return NULL;
    }
    ptrdiff_t tid = t - _PyJit_Templates;
    if (tid < 0 || tid >= _PyJIT_TPL_NTEMPLATES) {
        return NULL;
    }
    if (_Py_atomic_load_int_acquire(&tpl_plan_ready[tid])) {
        return &tpl_plan_cache[tid];
    }
    PyMutex_Lock(&tpl_plan_mutex);
    if (!_Py_atomic_load_int_relaxed(&tpl_plan_ready[tid])) {
        tpl_plan_cache_build(&tpl_plan_cache[tid], t);
        _Py_atomic_store_int_release(&tpl_plan_ready[tid], 1);
    }
    PyMutex_Unlock(&tpl_plan_mutex);
    return &tpl_plan_cache[tid];
}

/* Return 1 if Call.Bound1(len)'s argument slot is written by an earlier
 * Build.Tuple or Build.List in the same method (a PEA scalar-replacement
 * candidate).  passes/pea.c (owned by sibling 19C) currently rejects virtual
 * tuples/lists whose AsObject ptr is spilled to a TplSlot across a multi-block
 * .rop branch chain (pea.c:1983 dead_spill_tpls on MJ_TERM_BRANCH and
 * pea.c:2914 unowned TPL aliases at own.RetireFixed), so keep those sites on
 * the single-block intrinsic until pea.c handles TPL_OBJ aliases across
 * branches. */
static int
len_arg_is_local_pea_container(const MJMethod *m, uint32_t w)
{
    const _PyIRWord *wp = &m->words[w];
    int has_self = _PyIR_CallHasSelf(wp[0]);
    if ((int)IR_C(wp[0]) != has_self + 1) {
        return 0;
    }
    int a0_slot = _PyIR_CallOperand(wp, has_self);
    for (uint32_t u = 0; u < w; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(m->words[u]);
        if (ulen == 0) {
            break;
        }
        int uh = (int)IR_HANDLER(m->words[u]);
        if ((uh == ROP_HANDLER_Build_Tuple || uh == ROP_HANDLER_Build_List) &&
            (int)IR_A(m->words[u]) == a0_slot) {
            return 1;
        }
        u += ulen;
    }
    return 0;
}

/* Resolve the _PyJitTpl for word w: returns a bound .rop template from
 * _PyJit_BoundTemplates[] (Call.Bound1.*, Call.Bound2[_TT].*,
 * Call.BoundMethod2.*) when the site's feedback pins a matching binding,
 * else the handler's base arm template. */
const _PyJitTpl *
_PyMethodJit_TemplateForWord(const MJMethod *m, uint32_t w, int handler)
{
    const _PyJitTpl *t = template_of(handler);
    if (t == NULL || m == NULL || m->words == NULL ||
        (handler != ROP_HANDLER_Call_Bound1 &&
         handler != ROP_HANDLER_Call_Bound2 &&
         handler != ROP_HANDLER_Call_Bound2_TT &&
         handler != ROP_HANDLER_Call_BoundMethod2) ||
        (int)IR_HANDLER(m->words[w]) != handler) {
        return t;
    }
    uint32_t fb_idx = IR_D(m->words[w]);
    if (fb_idx == IR_FB_SHARED) {
        return t;
    }
    const _PyFbHeader *fh = _PyIR_FbEntry(m->words, fb_idx);
    if (fh == NULL || fh->kind != FB_CALL) {
        return t;
    }
    const _PyFbCall *fb = (const _PyFbCall *)fh;
    if (fb->bound.binding == NULL || fb->bound.def == NULL) {
        return t;
    }
    /* Keep isinstance on its base arm template so special_intrinsics.c lowers
     * it with zero C calls (constant/dynamic types branchlessly; matches
     * trace/reduce.c until Wave 3 migrates isinstance to .rop).  Also keep
     * len(local_tuple/list) PEA candidates on the single-block intrinsic until
     * pea.c supports TPL_OBJ aliases across Call.Bound1.len's .rop branches. */
    const char *bname = fb->bound.binding->name;
    if (bname != NULL &&
        (strcmp(bname, "isinstance") == 0 ||
         (strcmp(bname, "len") == 0 && len_arg_is_local_pea_container(m, w)))) {
        return t;
    }
    for (int i = 0; i < _PyJIT_TPL_NBOUND; i++) {
        if (_PyJit_BoundTemplates[i].handler == handler &&
            _PyJit_BoundTemplates[i].binding == fb->bound.binding->id) {
            const _PyJitTpl *v = &_PyJit_Templates[_PyJit_BoundTemplates[i].slot];
            if (v->traceable && v->nblocks <= MJ_MAX_TPL_BLOCKS &&
                v->nvalues <= _PyJIT_TPL_MAX_VALUES) {
                return v;
            }
            break;
        }
    }
    return t;
}

int
_PyMethodPlan_CanLowerTemplate(const MJMethod *m, uint32_t w, int handler)
{
    const _PyJitTpl *t = _PyMethodJit_TemplateForWord(m, w, handler);
    const TplPlanEntry *pe = tpl_plan_cache_get(t);
    if (pe == NULL || !pe->static_ok) {
        return 0;
    }
    uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
    if (wlen == 0 || w + wlen > m->nwords) {
        return 0;
    }
    if (t->size != 0 && t->size > wlen) {
        return 0;
    }
    if ((uint32_t)pe->max_opd_end_bit > wlen * 64u) {
        return 0;
    }
    if (pe->has_name_arg &&
        (m->code->co_names == NULL || !PyTuple_Check(m->code->co_names))) {
        return 0;
    }
    uint8_t check_mask = (uint8_t)(pe->target_opd_mask | pe->raw_target_opd_mask |
                                   pe->name_opd_mask | pe->span16_opd_mask);
    if (check_mask == 0) {
        if (pe->has_name_arg && PyTuple_GET_SIZE(m->code->co_names) == 0) {
            return 0;
        }
        return 1;
    }
    const _PyIRWord *wp = &m->words[w];
    uint64_t nnames = pe->has_name_arg
        ? (uint64_t)PyTuple_GET_SIZE(m->code->co_names) : 0;
    for (uint8_t mask = check_mask; mask != 0; mask &= (uint8_t)(mask - 1)) {
        int i = __builtin_ctz((unsigned)mask);
        uint8_t bit = (uint8_t)(1u << i);
        const _PyJitTplOperand *o = TPL_OPERAND(t, i);
        uint64_t v = field_bits(wp, o->offset, o->bits);
        uint64_t val = v;
        if (pe->target_opd_mask & bit) {
            int64_t d = Py_ARITHMETIC_RIGHT_SHIFT(int64_t, (int64_t)(v << (64 - o->bits)),
                                                  64 - o->bits);
            int64_t tgt = (int64_t)w + 1 + d;
            if (tgt < 0 || (uint64_t)tgt >= m->nwords) {
                return 0;
            }
            val = (uint64_t)tgt;
        }
        if ((pe->raw_target_opd_mask & bit) && val >= m->nwords) {
            return 0;
        }
        if ((pe->name_opd_mask & bit) && val >= nnames) {
            return 0;
        }
        if ((pe->span16_opd_mask & bit) && val > 16) {
            return 0;
        }
    }
    if (pe->has_name_arg && pe->name_opd_mask == 0 && nnames == 0) {
        return 0;
    }
    return 1;
}

/* Classify word w's dedicated (non-shared) feedback entry:
 *  0 = no dedicated feedback entry (NULL or IR_FB_SHARED)
 *  1 = untouched (FB_COLD, !jit_missed, counter == warmup)
 *  2 = touched (state != FB_COLD || jit_missed || counter != warmup) */
static int
word_fb_status(const MJMethod *m, uint32_t w, uint16_t warmup)
{
    if (m->exec == NULL) {
        return 0;
    }
    _PyFbHeader *h = _PyIR_InstrFeedback(m->code, m->exec, &m->words[w]);
    if (h == NULL || h == _PyIR_FbEntry(m->words, IR_FB_SHARED)) {
        return 0;
    }
    if (h->state == FB_COLD && !h->jit_missed &&
        FT_ATOMIC_LOAD_UINT16_RELAXED(h->counter.value_and_backoff) == warmup) {
        return 1;
    }
    return 2;
}

/* On warmed-up functions (not cold PYTHON_JIT=always compiles or unprofiled
 * manual _PyJit_Compile calls when JIT is off), skip lowering specializable
 * generic words whose dedicated feedback counter is still completely untouched
 * (0 executions during warmup).  Those words live on untaken branches; if ever
 * reached later, they run once in the interpreter (ticking their feedback) and
 * immediately rejoin compiled code via rejoin_bits. */
static int
word_is_untouched_cold_generic(const MJMethod *m, uint32_t w, int handler)
{
    const _PyJitTpl *t = template_of(handler);
    if (!m->plan.has_profile || t == NULL || t->ncands == 0) {
        return 0;
    }
    return word_fb_status(m, w, adaptive_counter_warmup().value_and_backoff) == 1;
}

/* Whether generic handler can be lowered for word w (either via its template
 * or via a hand-lowered special generic fallback in _PyMethodJit_SpecialDescs). */
static int
can_lower_generic_handler(const MJMethod *m, uint32_t w, int generic)
{
    uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
    if (wlen == 0 || w + wlen > m->nwords) {
        return 0;
    }
    MJSpecialHandler sp = _PyMethodPlan_SpecialHandler((uint16_t)generic);
    const MJSpecialDesc *d = &_PyMethodJit_SpecialDescs[sp];
    if (d->is_generic_fb) {
        if (d->generic_min_wlen > 0) {
            return wlen >= d->generic_min_wlen;
        }
        uint32_t count = IR_A(m->words[w]);
        return count <= _PY_ROP_PARK;
    }
    if (generic == ROP_HANDLER_ForIter_Generic) {
        int tgt = _PyMethodJit_StaticTarget(m->words, w);
        return wlen == 1 && w + 1 < m->nwords &&
               tgt >= 0 && (uint32_t)tgt < m->nwords;
    }
    return _PyMethodPlan_CanLowerTemplate(m, w, generic);
}

int
_PyMethodPlan_CanLowerWord(const MJMethod *m, uint32_t w)
{
    uint16_t handler = (uint16_t)IR_HANDLER(m->words[w]);
    MJSpecialHandler sp = _PyMethodPlan_SpecialHandler(handler);
    switch ((MJSpecialCheckKind)_PyMethodJit_SpecialDescs[sp].check_kind) {
        case MJ_SPCHK_STATIC_TGT: {
            int tgt = _PyMethodJit_StaticTarget(m->words, w);
            return tgt >= 0 && (uint32_t)tgt < m->nwords;
        }
        case MJ_SPCHK_START_FRAME: {
            int tgt = _PyMethodJit_StaticTarget(m->words, w);
            return tgt >= 0 && (uint32_t)tgt < m->nwords && w + 1 < m->nwords;
        }
        case MJ_SPCHK_NEXT_WORD:
            return w + 1 < m->nwords;
        case MJ_SPCHK_WORD_BOUNDS: {
            uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
            return wlen > 0 && w + wlen <= m->nwords;
        }
        case MJ_SPCHK_SINGLE_WORD_NEXT: {
            uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
            return wlen == 1 && w + 1 < m->nwords;
        }
        case MJ_SPCHK_UNPACK_COUNT: {
            uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
            uint32_t count = IR_A(m->words[w]);
            return wlen > 0 && w + wlen <= m->nwords && count <= _PY_ROP_PARK;
        }
        case MJ_SPCHK_GENERIC_FALLBACK:
            if (!can_lower_generic_handler(m, w, handler)) {
                return 0;
            }
            return !word_is_untouched_cold_generic(m, w, handler);
        case MJ_SPCHK_NONE:
            if (handler == ROP_HANDLER_ForIter_Generic) {
                if (!can_lower_generic_handler(m, w, handler)) {
                    return 0;
                }
                if (m->plan.has_profile &&
                    word_fb_status(m, w, adaptive_counter_warmup().value_and_backoff) == 1) {
                    return 0;
                }
                return 1;
            }
            if (!_PyMethodPlan_CanLowerTemplate(m, w, handler)) {
                return 0;
            }
            return !word_is_untouched_cold_generic(m, w, handler);
    }
    Py_UNREACHABLE();
}

/* Returns the family's generic handler if word w is a specialized arm whose
 * feedback shows misses since specialization (and whose generic arm is
 * lowerable), else 0. */
static uint16_t
plan_word_miss_generic(const MJMethod *m, uint32_t w)
{
    int handler = m->winfo[w].handler;
    int generic = _PyJit_GenericOf(handler);
    if (generic == handler) {
        return 0;
    }
    _PyFbHeader *h = _PyIR_InstrFeedback(m->code, m->exec, &m->words[w]);
    if (h == NULL || h == _PyIR_FbEntry(m->words, IR_FB_SHARED)) {
        return 0;
    }
    if (!_PySpec_FbHasMissed(h)) {
        return 0;
    }
    return can_lower_generic_handler(m, w, generic) ? (uint16_t)generic : 0;
}

typedef int (*plan_global_match_fn)(PyObject *vo, void *arg);

/* Look up co_names[name_idx] in compile_globals (falling back to
 * compile_builtins), test its object value with match(vo, match_arg), and
 * register dict-cell watch keys on a match.  Owns and closes the temporary
 * lookup value before watch registration.  Returns 1 on match + watch, 0
 * otherwise. */
static int
plan_resolve_watched_global(MJMethod *m, uint32_t name_idx,
                            plan_global_match_fn match, void *match_arg,
                            uint8_t *out_is_builtin)
{
    if (m->code->co_names == NULL || !PyTuple_Check(m->code->co_names) ||
        name_idx >= (uint32_t)PyTuple_GET_SIZE(m->code->co_names)) {
        return 0;
    }
    PyObject *name = _PyTrace_NameAt(m->code, name_idx);
    if (name == NULL || !PyUnicode_CheckExact(name)) {
        return 0;
    }
    Py_hash_t hash = PyUnstable_Unicode_GET_CACHED_HASH(name);
    if (hash == -1) {
        return 0;
    }
    if (m->plan.compile_globals == NULL || !PyDict_CheckExact(m->plan.compile_globals)) {
        return 0;
    }
    PyDictObject *gd = (PyDictObject *)m->plan.compile_globals;
    PyDictKeysObject *gk = FT_ATOMIC_LOAD_PTR_ACQUIRE(gd->ma_keys);
    if (gk == NULL || !DK_IS_UNICODE(gk)) {
        return 0;
    }
    PyValue val = PyValue_NULL;
    PyValueBorrow key_v = PyValue_FromObjectBorrow(name);
    int rc = _PyDict_GetValue_KnownHash(gd, key_v, hash, &val);
    if (rc < 0) {
        PyErr_Clear();
        return 0;
    }
    uint8_t is_builtin = 0;
    if (rc == 0) {
        if (m->plan.compile_builtins == NULL || !PyDict_CheckExact(m->plan.compile_builtins)) {
            return 0;
        }
        PyDictObject *bd = (PyDictObject *)m->plan.compile_builtins;
        PyDictKeysObject *bk = FT_ATOMIC_LOAD_PTR_ACQUIRE(bd->ma_keys);
        if (bk == NULL || !DK_IS_UNICODE(bk)) {
            return 0;
        }
        rc = _PyDict_GetValue_KnownHash(bd, key_v, hash, &val);
        if (rc <= 0) {
            if (rc < 0) {
                PyErr_Clear();
            }
            return 0;
        }
        is_builtin = 1;
    }
    PyObject *vo = PyValue_IsObject(val) ? PyValue_AsKnownObjectBorrow(val) : NULL;
    int matched = (vo != NULL && match(vo, match_arg));
    PyValue_CLOSE(val);
    if (!matched) {
        return 0;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (m->plan.globals_cell == NULL) {
        m->plan.globals_cell = _PyMethodJit_AcquireDictCell(interp, m->plan.compile_globals);
        if (m->plan.globals_cell == NULL) {
            return 0;
        }
    }
    if (_PyMethodJit_DictCellAddKey(m->plan.globals_cell, hash) < 0) {
        return 0;
    }
    if (is_builtin) {
        if (m->plan.builtins_cell == NULL) {
            m->plan.builtins_cell = _PyMethodJit_AcquireDictCell(
                interp, m->plan.compile_builtins);
            if (m->plan.builtins_cell == NULL) {
                return 0;
            }
        }
        if (_PyMethodJit_DictCellAddKey(m->plan.builtins_cell, hash) < 0) {
            return 0;
        }
    }
    *out_is_builtin = is_builtin;
    return 1;
}

static int
plan_match_try_exc_type(PyObject *vo, void *arg)
{
    if (PyLazyImport_CheckExact(vo) ||
        (vo != PyExc_KeyError &&
         vo != PyExc_AttributeError &&
         vo != PyExc_IndexError))
    {
        return 0;
    }
    *(PyTypeObject **)arg = (PyTypeObject *)vo;
    return 1;
}

static int
plan_resolve_try_exc_global(MJMethod *m, uint32_t name_idx,
                            PyTypeObject **out_exc_tp, uint8_t *out_is_builtin)
{
    PyTypeObject *exc_tp = NULL;
    if (!plan_resolve_watched_global(m, name_idx, plan_match_try_exc_type,
                                     &exc_tp, out_is_builtin)) {
        return 0;
    }
    *out_exc_tp = exc_tp;
    return 1;
}

/* Recognize pure single-class try/except handlers (KeyError / AttributeError /
 * IndexError) scanned by _PyRegCfg_ScanPureCatch() (Python/regcfg/regcfg.c),
 * resolving each exception class against compile-time globals/builtins. */
static void
plan_try_handlers(MJMethod *m, uint8_t *word_cold)
{
    if (m->tier == MJ_TIER_BASELINE || m->code == NULL ||
        m->code->_co_ir == NULL || m->exec == NULL ||
        m->plan.compile_globals == NULL || !PyDict_CheckExact(m->plan.compile_globals))
    {
        return;
    }
    const _PyIRWord *words = m->words;
    uint32_t nwords = m->nwords;
    int min_clear = (int)(m->exec->const_first + m->exec->nconst) + 1;
    int nslots = _PyFrame_NumSlotsForCodeObject(m->code);

    _PyIRSemanticMap semantic = _PyIRSemantic_Stored(m->code);
    enum { TRY_HANDLER_CAP = 32 };
    _PyRegCfgPureCatch catches[TRY_HANDLER_CAP];
    int ncatches = _PyRegCfg_ScanPureCatch(
        semantic.exceptions, semantic.exceptions_size,
        words, nwords, min_clear, nslots, catches, TRY_HANDLER_CAP);
    if (ncatches <= 0) {
        return;
    }

    MJTryHandlerInfo found[TRY_HANDLER_CAP];
    uint16_t nfound = 0;
    for (int i = 0; i < ncatches; i++) {
        const _PyRegCfgPureCatch *pc = &catches[i];
        if (!m->winfo[pc->target_w].is_head) {
            continue;
        }
        PyTypeObject *exc_tp = NULL;
        uint8_t is_builtin = 0;
        if (!plan_resolve_try_exc_global(m, pc->exc_name_idx,
                                         &exc_tp, &is_builtin)) {
            continue;
        }
        m->winfo[pc->target_w].is_leader = 1;
        if (word_cold != NULL) {
            for (uint32_t u = pc->target_w; u < nwords; ) {
                if (u != pc->target_w && m->winfo[u].is_leader) {
                    break;
                }
                word_cold[u] = 0;
                u += (uint32_t)_PyIR_WordLength(words[u]);
            }
        }
        found[nfound++] = (MJTryHandlerInfo){
            .try_start = pc->try_start,
            .try_end = pc->try_end,
            .target_w = pc->target_w,
            .first_clear = pc->first_clear,
            .copy_dst = pc->copy_dst,
            .copy_src = pc->copy_src,
            .is_builtin = is_builtin,
            .exc_type = exc_tp,
        };
    }

    if (nfound > 0) {
        MJTryHandlerInfo *arr = _PyJitZone_Alloc(
            &m->zone, (size_t)nfound * sizeof(MJTryHandlerInfo));
        if (arr != NULL) {
            memcpy(arr, found, (size_t)nfound * sizeof(MJTryHandlerInfo));
            m->regions.try_handlers = arr;
            m->regions.ntry_handlers = nfound;
        }
    }
}

/* Decode the IR exception table via _PyIR_ExceptionNext() to mark every
 * exception handler target word as a CFG leader. */
static void
mark_exception_handlers(MJMethod *m)
{
    if (m->code->_co_ir == NULL) {
        return;
    }
    _PyIRSemanticMap semantic = _PyIRSemantic_Stored(m->code);
    const unsigned char *scan = semantic.exceptions;
    const unsigned char *end = scan + semantic.exceptions_size;
    while (scan < end) {
        _PyIRExceptionEntry entry;
        if (_PyIR_ExceptionNext(&scan, end, &entry) < 0) {
            break;
        }
        if (entry.target >= 0 && (uint32_t)entry.target < m->nwords) {
            m->winfo[entry.target].is_leader = 1;
            m->winfo[entry.target].is_exc_handler = 1;
        }
    }
}

/* Whether word w's arm can be rewritten in place by specialization, PEP 523
 * despecialization, or Start/Resume updates (so it needs a body gate for
 * internal diversion). */
static int
word_can_change_arm(int handler)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
    if (fmt->fb != _PyIR_LOC_NONE || fmt->fb_size != 0) {
        return 1;
    }
    int fam = _PyIR_HandlerFamily[handler];
    if (fam == IR_FAMILY_Start || fam == IR_FAMILY_Resume ||
        (fmt->effects & _PyIR_PUSHES_FRAME) != 0) {
        return 1;
    }
    if (handler >= ROP_FIRST_HANDLER &&
        handler < ROP_FIRST_HANDLER + ROP_NUM_ARMS &&
        _PyRop_Arms[handler - ROP_FIRST_HANDLER].in_place) {
        return 1;
    }
    return 0;
}

/* Whether template t's hot path from block 0 executes in a single MJBlock and
 * falls straight through to EXIT(0) (next word), so a consecutive non-leader
 * word can be merged directly into the same EBB block without splitting. */
static int
tpl_can_fallthrough_ebb_raw(const _PyJitTpl *t)
{
    if (t == NULL || t->ncands > 0 || t->nblocks == 0 ||
        t->nblocks > MJ_MAX_TPL_BLOCKS) {
        return 0;
    }
    int64_t consts[_PyJIT_TPL_NCONSTS];
    tpl_init_consts(consts);
    uint8_t pure_miss[MJ_MAX_TPL_BLOCKS];
    _PyMethodJit_ComputePureMiss(t, consts, pure_miss, 0);

    /* Walk the unique hot fallthrough chain starting at block 0. */
    uint8_t visited[MJ_MAX_TPL_BLOCKS] = {0};
    int cur = 0;
    while (cur >= 0 && cur < t->nblocks) {
        if (visited[cur]) {
            return 0;
        }
        visited[cur] = 1;
        const _PyJitTplBlock *b = TPL_BLOCK(t, cur);
        int next = -1;
        for (int i = 0; i < b->nops; i++) {
            const _PyJitTplOp *op = TPL_OP(t, b->ops + i);
            switch (op->code) {
                case _PyJIT_TPL_OP:
                    if (_PyJit_Ops[op->op].lowering == _PyJIT_LOWER_CALL &&
                        _PyMethodPlan_NeedsDrainAfter(op->op)) {
                        return 0;
                    }
                    break;
                case _PyJIT_TPL_ARGS_SPEND:
                case _PyJIT_TPL_TAKE_SPAN:
                case _PyJIT_TPL_TAKE_RANGE:
                    if (op->code != _PyJIT_TPL_TAKE_RANGE ||
                        op->flags == _PyJIT_TPL_NO_OPERAND) {
                        return 0;
                    }
                    break;
                case _PyJIT_TPL_CASES: {
                    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
                    int inlined_case0 = 0;
                    if (info->lowering == _PyJIT_LOWER_MACHINE) {
                        inlined_case0 = 1;
                    }
                    else if (_PyJitOp_IsInlineCases(op->op) && op->flags == 2) {
                        const _PyJitTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
                        const _PyJitTplEdge *e1 = TPL_EDGE(t, op->aux + 1);
                        inlined_case0 = (e0->nargs == 0 && e1->nargs == 0);
                    }
                    if (!inlined_case0) {
                        return 0;
                    }
                    const _PyJitTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
                    if (e0->block == _PyJIT_TPL_NO_BLOCK || pure_miss[e0->block]) {
                        return 0;
                    }
                    next = e0->block;
                    break;
                }
                case _PyJIT_TPL_BRANCH: {
                    const _PyJitTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
                    const _PyJitTplEdge *e1 = TPL_EDGE(t, op->aux + 1);
                    int e0_miss = (e0->block == _PyJIT_TPL_NO_BLOCK || pure_miss[e0->block]);
                    int e1_miss = (e1->block == _PyJIT_TPL_NO_BLOCK || pure_miss[e1->block]);
                    if (!e0_miss && e1_miss) {
                        next = e0->block;
                    }
                    else if (!e1_miss && e0_miss) {
                        next = e1->block;
                    }
                    else if (!e1_miss && !e0_miss && e0->freq == 2 && e0->nargs == 0) {
                        next = e1->block;
                    }
                    else {
                        return 0;
                    }
                    break;
                }
                case _PyJIT_TPL_GOTO: {
                    const _PyJitTplEdge *ge = TPL_EDGE(t, op->aux);
                    if (ge->block == _PyJIT_TPL_NO_BLOCK || pure_miss[ge->block]) {
                        return 0;
                    }
                    next = ge->block;
                    break;
                }
                case _PyJIT_TPL_EXIT:
                    return op->aux == 0;
                case _PyJIT_TPL_MISS:
                    return 0;
                default:
                    break;
            }
        }
        cur = next;
    }
    return 0;
}

static inline int
tpl_can_fallthrough_ebb(const _PyJitTpl *t)
{
    const TplPlanEntry *pe = tpl_plan_cache_get(t);
    return pe != NULL ? pe->can_fallthrough_ebb : 0;
}

static uint32_t
word_plan_length(const MJMethod *m, uint32_t w)
{
    const _PyJitTpl *tpl = template_of(m->winfo[w].handler);
    return (tpl != NULL && tpl->size)
        ? tpl->size : (uint32_t)_PyIR_WordLength(m->words[w]);
}

/* Whether word next_w can legally join the EBB after cur_w. */
static int
can_join_ebb(const MJMethod *m, uint32_t cur_w, uint32_t next_w)
{
    if (next_w >= m->nwords || !m->winfo[next_w].is_head ||
        !m->winfo[next_w].lowered || m->winfo[next_w].is_leader ||
        m->winfo[next_w].ebb_head != next_w) {
        return 0;
    }
    if (m->winfo[cur_w].miss_generic != 0) {
        return 0;
    }
    if (m->winfo[next_w].buf_set2d_w != UINT32_MAX ||
        m->winfo[next_w].buf_get2d_w != UINT32_MAX ||
        m->winfo[next_w].buf_set2d_consumed ||
        m->winfo[next_w].buf_in_lease_win ||
        !mj_viter_role_is_none(m->winfo[next_w].viter_role) ||
        m->winfo[cur_w].buf_set2d_w != UINT32_MAX ||
        m->winfo[cur_w].buf_get2d_w != UINT32_MAX ||
        m->winfo[cur_w].buf_set2d_consumed ||
        m->winfo[cur_w].buf_in_lease_win ||
        !mj_viter_role_is_none(m->winfo[cur_w].viter_role)) {
        return 0;
    }
    if (m->plan.can_fast_tuple2 &&
        (m->winfo[next_w].tuple2_ret_w != UINT32_MAX ||
         m->winfo[next_w].is_tuple2_const_ret ||
         m->winfo[next_w].is_tuple2_unpack_ret)) {
        return 0;
    }
    uint16_t nh = m->winfo[next_w].handler;
    if (m->plan.can_leaf_entry && nh == ROP_HANDLER_Return_Empty) {
        return 0;
    }
    if (_PyMethodPlan_SpecialHandler(nh) != MJ_SPECIAL_NONE ||
        nh == ROP_HANDLER_ForIter_Generic) {
        return 0;
    }
    const _PyJitTpl *ntpl = template_of(nh);
    if (ntpl == NULL || ntpl->ncands > 0) {
        return 0;
    }
    if ((_PyIR_FormatOf(nh)->effects & _PyIR_PUSHES_FRAME) != 0 &&
        nh != ROP_HANDLER_Return_Empty) {
        return 0;
    }
    return 1;
}

/* Compute straight-line EBB grouping and up-front body-gate ownership before
 * allocating any MJBlocks. */
static void
plan_ebb_groups(MJMethod *m)
{
    uint32_t nwords = m->nwords;
    int max_ebb = (m->tier == MJ_TIER_BASELINE)
        ? MJ_MAX_EBB_WORDS_BASELINE : MJ_MAX_EBB_WORDS;
    for (uint32_t w = 0; w < nwords; w++) {
        if (!m->winfo[w].is_head || !m->winfo[w].lowered ||
            m->winfo[w].ebb_head != w) {
            continue;
        }
        uint16_t h = m->winfo[w].handler;
        if (m->winfo[w].buf_set2d_w != UINT32_MAX ||
            m->winfo[w].buf_get2d_w != UINT32_MAX ||
            m->winfo[w].buf_set2d_consumed ||
            m->winfo[w].buf_in_lease_win ||
            !mj_viter_role_is_none(m->winfo[w].viter_role)) {
            continue;
        }
        if (m->plan.can_fast_tuple2 &&
            (m->winfo[w].tuple2_ret_w != UINT32_MAX ||
             m->winfo[w].is_tuple2_const_ret ||
             m->winfo[w].is_tuple2_unpack_ret)) {
            continue;
        }
        if (_PyMethodPlan_SpecialHandler(h) != MJ_SPECIAL_NONE) {
            continue;
        }
        if (m->tier != MJ_TIER_BASELINE && _PyMethodInline_IsCandidateHandler(h)) {
            continue;
        }
        if (!tpl_can_fallthrough_ebb(_PyMethodJit_TemplateForWord(m, w, h))) {
            continue;
        }
        uint32_t cur_w = w;
        int ebb_words = 1;
        while (ebb_words < max_ebb) {
            uint32_t next_w = cur_w + word_plan_length(m, cur_w);
            if (!can_join_ebb(m, cur_w, next_w)) {
                break;
            }
            m->winfo[cur_w].ebb_next = next_w;
            m->winfo[next_w].ebb_head = w;
            if (m->winfo[next_w].needs_gate) {
                m->winfo[w].has_body_gate = 1;
                m->winfo[next_w].gate_word = w;
            }
            cur_w = next_w;
            ebb_words++;
            if (!tpl_can_fallthrough_ebb(
                    _PyMethodJit_TemplateForWord(m, cur_w, m->winfo[cur_w].handler))) {
                break;
            }
        }
    }
}

static int
word_has_touched_fb(const MJMethod *m, uint32_t w, uint16_t warmup)
{
    return word_fb_status(m, w, warmup) == 2;
}

static int
handler_falls_through(uint16_t h)
{
    if (h >= ROP_FIRST_HANDLER && h < ROP_FIRST_HANDLER + ROP_NUM_ARMS) {
        return (_PyRop_ArmEffects[h - ROP_FIRST_HANDLER] &
                _PyROP_ARM_EFF_CAN_FALLTHROUGH) != 0;
    }
    int fam = _PyIR_HandlerFamily[h];
    return fam != IR_FAMILY_Jump &&
           fam != IR_FAMILY_Return &&
           fam != IR_FAMILY_Raise &&
           fam != IR_FAMILY_Reraise;
}

/* On profiled functions, mark provably unvisited / cold basic blocks (and
 * subgraphs dominated solely by them or untouched exception handlers) so they
 * emit tiny cold EXIT_INTERPRET stubs instead of full template expansions. */
static void
plan_mark_cold_blocks(MJMethod *m, uint8_t *word_cold)
{
    assert(m->plan.has_profile);
    uint32_t nwords = m->nwords;
    const _PyIRWord *words = m->words;
    uint32_t bb_start_buf[128], bb_end_buf[128], bb_last_w_buf[128];
    int32_t word_bb_buf[128];
    uint32_t *bb_start, *bb_end, *bb_last_w;
    int32_t *word_bb;
    if (nwords <= 128) {
        bb_start = bb_start_buf;
        bb_end = bb_end_buf;
        bb_last_w = bb_last_w_buf;
        word_bb = word_bb_buf;
    }
    else {
        bb_start = _PyJitZone_Alloc(&m->zone, (size_t)nwords * sizeof(uint32_t));
        bb_end = _PyJitZone_Alloc(&m->zone, (size_t)nwords * sizeof(uint32_t));
        bb_last_w = _PyJitZone_Alloc(&m->zone, (size_t)nwords * sizeof(uint32_t));
        word_bb = _PyJitZone_Alloc(&m->zone, (size_t)nwords * sizeof(int32_t));
        if (bb_start == NULL || bb_end == NULL || bb_last_w == NULL || word_bb == NULL) {
            return;
        }
    }
    memset(word_bb, 0xFF, (size_t)nwords * sizeof(int32_t));
    uint32_t nbb = 0;
    for (uint32_t w = 0; w < nwords; ) {
        if (!m->winfo[w].is_head) {
            w++;
            continue;
        }
        uint32_t cur_bb = nbb++;
        bb_start[cur_bb] = w;
        uint32_t last_w = w;
        do {
            uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
            word_bb[w] = (int32_t)cur_bb;
            last_w = w;
            w += len;
        } while (w < nwords && (!m->winfo[w].is_head || !m->winfo[w].is_leader));
        bb_end[cur_bb] = w;
        bb_last_w[cur_bb] = last_w;
    }
    if (nbb <= 1) {
        return;
    }

    uint8_t bb_flags_buf[64 * 5];
    uint32_t bfs_q_buf[64];
    uint8_t *bb_cold, *bb_hot_fb, *bb_start_res, *bb_has_pred, *bb_reach;
    uint32_t *bfs_q;
    if (nbb <= 64) {
        memset(bb_flags_buf, 0, (size_t)nbb * 5);
        bb_cold = bb_flags_buf;
        bb_hot_fb = bb_cold + nbb;
        bb_start_res = bb_hot_fb + nbb;
        bb_has_pred = bb_start_res + nbb;
        bb_reach = bb_has_pred + nbb;
        bfs_q = bfs_q_buf;
    }
    else {
        uint8_t *flags = _PyJitZone_Alloc(&m->zone, (size_t)nbb * 5);
        bfs_q = _PyJitZone_Alloc(&m->zone, (size_t)nbb * sizeof(uint32_t));
        if (flags == NULL || bfs_q == NULL) {
            return;
        }
        bb_cold = flags;
        bb_hot_fb = bb_cold + nbb;
        bb_start_res = bb_hot_fb + nbb;
        bb_has_pred = bb_start_res + nbb;
        bb_reach = bb_has_pred + nbb;
    }

    uint16_t warmup = adaptive_counter_warmup().value_and_backoff;
    for (uint32_t b = 0; b < nbb; b++) {
        uint8_t untouched_fb = 0;
        for (uint32_t w = bb_start[b]; w < bb_end[b]; ) {
            uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
            int h = m->winfo[w].handler;
            int fam = _PyIR_HandlerFamily[h];
            if (fam == IR_FAMILY_Start || fam == IR_FAMILY_Resume) {
                bb_start_res[b] = 1;
            }
            int fb_st = word_fb_status(m, w, warmup);
            if (fb_st == 2) {
                bb_hot_fb[b] = 1;
            }
            else if (fb_st == 1) {
                const _PyJitTpl *t = template_of(h);
                if (t != NULL && t->ncands > 0) {
                    untouched_fb = 1;
                }
            }
            w += len;
        }
        uint32_t last_w = bb_last_w[b];
        uint16_t last_h = m->winfo[last_w].handler;
        int last_fam = _PyIR_HandlerFamily[last_h];
        int tgt = _PyMethodJit_StaticTarget(words, last_w);
        if (tgt >= 0 && (uint32_t)tgt < nwords && word_bb[tgt] >= 0) {
            bb_has_pred[word_bb[tgt]] = 1;
        }
        if (handler_falls_through(last_h) && bb_end[b] < nwords &&
            word_bb[bb_end[b]] >= 0) {
            bb_has_pred[word_bb[bb_end[b]]] = 1;
        }
        if (!bb_start_res[b] && !bb_hot_fb[b] &&
            (untouched_fb || last_fam == IR_FAMILY_Raise ||
             last_fam == IR_FAMILY_Reraise)) {
            bb_cold[b] = 1;
        }
    }
    /* Exception-handler-only blocks with no normal CFG predecessor and no
     * touched feedback during warmup are also cold. */
    for (uint32_t b = 0; b < nbb; b++) {
        if (!bb_start_res[b] && !bb_hot_fb[b] &&
            m->winfo[bb_start[b]].is_exc_handler && !bb_has_pred[b]) {
            bb_cold[b] = 1;
        }
    }

    /* Forward BFS over non-cold blocks from entry, resumes, hot-feedback
     * blocks, and non-cold exception handlers. */
    uint32_t qh = 0, qt = 0;
    for (uint32_t b = 0; b < nbb; b++) {
        if (bb_cold[b]) {
            continue;
        }
        if (b == 0 || bb_start_res[b] || bb_hot_fb[b] ||
            m->winfo[bb_start[b]].is_exc_handler) {
            bb_reach[b] = 1;
            bfs_q[qt++] = b;
        }
    }
    while (qh < qt) {
        uint32_t b = bfs_q[qh++];
        uint32_t last_w = bb_last_w[b];
        uint16_t last_h = m->winfo[last_w].handler;
        int tgt = _PyMethodJit_StaticTarget(words, last_w);
        if (tgt >= 0 && (uint32_t)tgt < nwords) {
            int32_t sb = word_bb[tgt];
            if (sb >= 0 && !bb_cold[sb] && !bb_reach[sb]) {
                bb_reach[sb] = 1;
                bfs_q[qt++] = (uint32_t)sb;
            }
        }
        if (handler_falls_through(last_h) && bb_end[b] < nwords) {
            int32_t fb_bb = word_bb[bb_end[b]];
            if (fb_bb >= 0 && !bb_cold[fb_bb] && !bb_reach[fb_bb]) {
                bb_reach[fb_bb] = 1;
                bfs_q[qt++] = (uint32_t)fb_bb;
            }
        }
    }

    for (uint32_t b = 0; b < nbb; b++) {
        if (bb_reach[b]) {
            continue;
        }
        for (uint32_t w = bb_start[b]; w < bb_end[b]; ) {
            word_cold[w] = 1;
            w += (uint32_t)_PyIR_WordLength(words[w]);
        }
    }
}

static inline int
is_tuple2_tail_call_handler(int h)
{
    return h == ROP_HANDLER_Call_Exact ||
           h == ROP_HANDLER_Call_BoundExact ||
           h == ROP_HANDLER_Call_PyGeneral ||
           h == ROP_HANDLER_Call_BoundGeneral ||
           h == ROP_HANDLER_CallKw_Plan ||
           h == ROP_HANDLER_CallKw_BoundMethod;
}

/* Plan fast native call/ret ABI (fast_entry) and 2-register tuple-return
 * unpacking (fast_entry_tuple2) eligibility before EBB grouping. */
static void
plan_fast_entry(MJMethod *m)
{
    m->plan.can_fast_entry = 0;
    m->plan.can_fast_tuple2 = 0;
    if (m->tier != MJ_TIER_OPT || m->exec == NULL || m->code == NULL ||
        m->nwords < 2 || m->nwords > MJ_FAST_ENTRY_MAX_WORDS) {
        return;
    }
    unsigned int flags = (unsigned int)m->code->co_flags;
    if (!(flags & CO_OPTIMIZED) ||
        (flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR |
                  CO_ITERABLE_COROUTINE))) {
        return;
    }
    if (!m->winfo[0].is_head || !m->winfo[0].lowered ||
        m->winfo[0].handler != ROP_HANDLER_Start_Frame) {
        return;
    }

    uint32_t nwords = m->nwords;
    const _PyIRWord *words = m->words;
    uint32_t nlowered_ret = 0;
    for (uint32_t w = 0; w < nwords; ) {
        uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
        if (len == 0) {
            len = 1;
        }
        if (m->winfo[w].is_head) {
            int h = m->winfo[w].handler;
            int fam = _PyIR_HandlerFamily[h];
            if (fam == IR_FAMILY_Yield || fam == IR_FAMILY_YieldFrom) {
                return;
            }
            if (fam == IR_FAMILY_Return && m->winfo[w].lowered) {
                if (h != ROP_HANDLER_Return_Empty) {
                    return;
                }
                nlowered_ret++;
            }
        }
        w += len;
    }
    if (nlowered_ret == 0) {
        return;
    }
    m->plan.can_fast_entry = 1;

    /* Check whether this function produces or forwards 2-tuples:
     *   Case 1: Build.Tuple(2) immediately followed by Return.Empty
     *   Case 2: Return.Empty of a constant exact 2-tuple
     *   Case 3: Call.Exact/BoundExact (to a tuple2 callee) followed by Return.Empty
     *   Case 4: any other Return.Empty (dynamic exact-2-tuple unpack on fast_mode==2)
     * Enable fast_entry_tuple2 when at least one Case 1 or Case 3 exists. */
    int nfixed = _PyCode_IRFixed(m->code);
    uint32_t ncase1 = 0;
    uint32_t ncase3 = 0;
    uint32_t prev_head = UINT32_MAX;
    for (uint32_t w = 0; w < nwords; ) {
        uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
        if (len == 0) {
            len = 1;
        }
        if (m->winfo[w].is_head) {
            int h = m->winfo[w].handler;
            if (h == ROP_HANDLER_Return_Empty && m->winfo[w].lowered) {
                uint32_t ret_slot = IR_A(words[w]);
                int matched = 0;
                /* Case 1: immediately preceded by lowered Build.Tuple(2) */
                if (prev_head != UINT32_MAX &&
                    m->winfo[prev_head].lowered &&
                    m->winfo[prev_head].handler == ROP_HANDLER_Build_Tuple &&
                    !m->winfo[w].is_leader && !m->winfo[w].is_exc_handler &&
                    _PyIR_FormatOf(ROP_HANDLER_Build_Tuple)->roles[0] == _PyIR_ROLE_DST) {
                    uint32_t plen = (uint32_t)_PyIR_WordLength(words[prev_head]);
                    int first = 0, is_src = 0;
                    int cnt = _PyIR_SpanBoundsForHandle(
                                               &words[prev_head],
                                               ROP_HANDLER_Build_Tuple,
                                               _PyIR_SpanHandle(0),
                                               &first, &is_src);
                    uint32_t dst_slot = IR_A(words[prev_head]);
                    if (prev_head + plen == w && cnt == 2 && is_src &&
                        dst_slot == ret_slot && (int)dst_slot >= nfixed &&
                        (words[w] & IR_F_LOCAL_A) == 0) {
                        int src0 = _PyIR_SpanElement(&words[prev_head],
                                                     ROP_HANDLER_Build_Tuple,
                                                     first + 0);
                        int src1 = _PyIR_SpanElement(&words[prev_head],
                                                     ROP_HANDLER_Build_Tuple,
                                                     first + 1);
                        if (src0 != src1 || src0 < nfixed) {
                            m->winfo[prev_head].tuple2_ret_w = w;
                            ncase1++;
                            matched = 1;
                        }
                    }
                }
                /* Case 2: constant slot holding an exact 2-tuple */
                if (!matched && m->exec->const_image != NULL &&
                    ret_slot >= m->exec->const_first &&
                    ret_slot < (uint32_t)(m->exec->const_first + m->exec->nconst)) {
                    PyValueBorrow cv = m->exec->const_image[ret_slot - m->exec->const_first];
                    if (PyValue_IsObject(cv)) {
                        PyObject *obj = PyValue_AsObject(cv);
                        if (PyTuple_CheckExact(obj) && PyTuple_GET_SIZE(obj) == 2) {
                            m->winfo[w].is_tuple2_const_ret = 1;
                            matched = 1;
                        }
                    }
                }
                /* Case 3: tail-delegating Python call to a tuple2 callee */
                if (!matched && prev_head != UINT32_MAX &&
                    m->winfo[prev_head].lowered &&
                    is_tuple2_tail_call_handler(m->winfo[prev_head].handler) &&
                    !m->winfo[w].is_leader && !m->winfo[w].is_exc_handler) {
                    uint32_t plen = (uint32_t)_PyIR_WordLength(words[prev_head]);
                    if (prev_head + plen == w &&
                        IR_A(words[prev_head]) == ret_slot &&
                        (int)ret_slot >= nfixed &&
                        (words[w] & IR_F_LOCAL_A) == 0) {
                        const _PyCodeExec *ce =
                            _PyMethodPlan_ResolveCallExec(words, prev_head);
                        if (ce != NULL && ce != m->exec &&
                            _PyMethodPlan_CodeMayFastTuple2(ce)) {
                            m->winfo[prev_head].tuple2_call_ret_w = w;
                            ncase3++;
                        }
                    }
                    /* Also attach UNPACK fallback on Return.Empty for non-tuple2 callee */
                    m->winfo[w].is_tuple2_unpack_ret = 1;
                    matched = 1;
                }
                /* Case 4: any other Return.Empty (unpacks exact 2-tuple dynamically) */
                if (!matched) {
                    m->winfo[w].is_tuple2_unpack_ret = 1;
                }
            }
            prev_head = w;
        }
        w += len;
    }
    if (ncase1 >= 1 || ncase3 >= 1) {
        m->plan.can_fast_tuple2 = 1;
        /* Share any Return.Empty body gate onto its paired Build.Tuple(2) head
         * so diverting Return.Empty (e.g. sys.monitoring PY_RETURN) intercepts
         * fast_entry_tuple2 before it skips Build.Tuple(2). */
        for (uint32_t w = 0; w < nwords; w++) {
            uint32_t rw = m->winfo[w].tuple2_ret_w;
            if (rw != UINT32_MAX && m->winfo[rw].needs_gate) {
                m->winfo[w].needs_gate = 1;
                m->winfo[w].has_body_gate = 1;
                m->winfo[w].gate_word = w;
                m->winfo[rw].has_body_gate = 0;
                m->winfo[rw].gate_word = w;
            }
        }
    }
    else {
        for (uint32_t w = 0; w < nwords; w++) {
            m->winfo[w].tuple2_ret_w = UINT32_MAX;
            m->winfo[w].tuple2_call_ret_w = UINT32_MAX;
            m->winfo[w].is_tuple2_const_ret = 0;
            m->winfo[w].is_tuple2_unpack_ret = 0;
        }
    }
}

/* Plan speculative frameless register-arg leaf_entry eligibility before EBB
 * grouping so Return.Empty stays a standalone block for clean leaf lowering. */
static void
plan_leaf_entry(MJMethod *m)
{
    m->plan.can_leaf_entry = 0;
    m->plan.has_leaf_entry = 0;
    m->plan.leaf_is_recursive = 0;
    m->plan.leaf_calls_other = 0;
    m->plan.leaf_uses_funcobj = 0;
    m->plan.leaf_argc = 0;
    m->plan.leaf_nslots = 0;
#if !defined(Py_GIL_DISABLED) && !defined(__EMSCRIPTEN__)
    if (!m->plan.can_fast_entry || m->tier != MJ_TIER_OPT ||
        m->exec == NULL || m->code == NULL) {
        return;
    }
    PyCodeObject *co = m->code;
    if ((co->co_flags & (CO_VARARGS | CO_VARKEYWORDS)) != 0 ||
        co->co_argcount < 0 || co->co_argcount > MJ_LEAF_MAX_ARGS ||
        co->co_kwonlyargcount != 0 || co->co_nfreevars != 0 ||
        co->co_ncellvars != 0) {
        return;
    }
    if (m->nwords <= 2 || m->nwords > MJ_LEAF_MAX_WORDS ||
        m->exec->const_first > MJ_LEAF_MAX_LOCALS) {
        return;
    }
    uint32_t nslots = _PyCode_IR(co)->nslots;
    if (nslots == 0 || nslots > MJ_LEAF_MAX_SLOTS) {
        return;
    }
    if (!m->winfo[0].is_head || !m->winfo[0].lowered ||
        m->winfo[0].handler != ROP_HANDLER_Start_Frame ||
        !m->winfo[1].is_head ||
        m->winfo[1].handler != ROP_HANDLER_Resume_Poll ||
        _PyIR_StaticTarget(m->words, 0) != 2 ||
        !m->winfo[2].is_head || !m->winfo[2].lowered) {
        return;
    }
    m->plan.can_leaf_entry = 1;
    m->plan.leaf_argc = (uint8_t)co->co_argcount;
    m->plan.leaf_nslots = (uint8_t)nslots;
#else
    (void)m;
#endif
}

/* Helper: return the observed receiver PyTypeObject* if SetItem.Generic at
 * `set_w` has live feedback for an eligible C Buffer Protocol type with a
 * 2-tuple key (including PyMemoryView_Type for direct fused inline lowering
 * and external exporters like numpy.ndarray for fused / leased lowering). */
static PyTypeObject *
plan_external_buf_set2d_type(const MJMethod *m, uint32_t set_w)
{
    uint32_t fb_idx = IR_D(m->words[set_w]);
    if (fb_idx == IR_FB_SHARED) {
        return NULL;
    }
    const _PyFbHeader *fh = _PyIR_FbEntry(m->words, fb_idx);
    if (fh == NULL || fh->kind != FB_BINARY) {
        return NULL;
    }
    const _PyFbBinary *fb = (const _PyFbBinary *)fh;
    if (fb->lhs_version == 0 || fb->rhs_version == 0) {
        return NULL;
    }
    PyTypeObject *rtp = _PyType_LookupByVersion(fb->rhs_version);
    if (rtp != &PyTuple_Type) {
        return NULL;
    }
    PyTypeObject *ltp = _PyType_LookupByVersion(fb->lhs_version);
    if (ltp == NULL || ltp->tp_version_tag != fb->lhs_version ||
        ltp == &PyByteArray_Type ||
        !_PyType_IsNativeBufferStoreEligible(ltp))
    {
        return NULL;
    }
    return ltp;
}

#ifndef Py_GIL_DISABLED
static int
plan_mv_buf_get2d_eligible(const MJMethod *m, uint32_t get_w)
{
    uint32_t fb_idx = IR_D(m->words[get_w]);
    if (fb_idx == IR_FB_SHARED) {
        return 0;
    }
    const _PyFbHeader *fh = _PyIR_FbEntry(m->words, fb_idx);
    if (fh == NULL || fh->kind != FB_BINARY) {
        return 0;
    }
    const _PyFbBinary *fb = (const _PyFbBinary *)fh;
    if (fb->lhs_version == 0 || fb->rhs_version == 0) {
        return 0;
    }
    PyTypeObject *ltp = _PyType_LookupByVersion(fb->lhs_version);
    PyTypeObject *rtp = _PyType_LookupByVersion(fb->rhs_version);
    return (ltp == &PyMemoryView_Type && ltp->tp_version_tag == fb->lhs_version &&
            rtp == &PyTuple_Type && rtp->tp_version_tag == fb->rhs_version);
}
#endif

static int
word_writes_slot(const _PyIRWord *words, uint32_t w, uint16_t handler, int target_slot)
{
    return (_PyIR_HomeAccessAt(&words[w], (int)handler, target_slot) &
            IR_ACCESS_WRITE) != 0;
}

static int
is_pure_buf_lease_intervening_word(const MJMethod *m, uint32_t w, int obj_slot)
{
    if (!m->winfo[w].is_head || !m->winfo[w].lowered ||
        m->winfo[w].is_leader || m->winfo[w].is_exc_handler ||
        m->winfo[w].miss_generic != 0)
    {
        return 0;
    }
    uint16_t h = m->winfo[w].handler;
    if (_PyMethodPlan_SpecialHandler(h) != MJ_SPECIAL_NONE) {
        return 0;
    }
    if (word_writes_slot(m->words, w, h, obj_slot)) {
        return 0;
    }
    if (h < ROP_FIRST_HANDLER || h >= ROP_FIRST_HANDLER + ROP_NUM_ARMS) {
        return 0;
    }
    if (_PyIR_WordLength(m->words[w]) != 1) {
        return 0;
    }
    uint16_t eff = _PyRop_ArmEffects[h - ROP_FIRST_HANDLER];
    if (eff & _PyROP_ARM_EFF_LOCAL_STORE) {
        return 1;
    }
    return (eff & (_PyROP_ARM_EFF_STRAIGHT_LINE |
                   _PyROP_ARM_EFF_WRITES_HEAP |
                   _PyROP_ARM_EFF_RUNS_PYTHON |
                   _PyROP_ARM_EFF_ALLOCATES |
                   _PyROP_ARM_EFF_RAISES |
                   _PyROP_ARM_EFF_SWITCHES_FRAME |
                   _PyROP_ARM_EFF_POLLS)) == _PyROP_ARM_EFF_STRAIGHT_LINE;
}

/* Plan fused Build.Tuple(2) + SetItem.Generic pairs and pure multi-store
 * Py_buffer lease windows for external C Buffer Protocol objects. */
static void
plan_buffer_set2d(MJMethod *m)
{
    if (m->tier != MJ_TIER_OPT || m->code == NULL) {
        return;
    }
    uint32_t nwords = m->nwords;
    const _PyIRWord *words = m->words;
    int nfixed = _PyCode_IRFixed(m->code);

    /* Pass 1: identify fused Build.Tuple(2) + SetItem.Generic pairs. */
    for (uint32_t w = 0; w < nwords; ) {
        uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
        if (len == 0) {
            len = 1;
        }
        if (m->winfo[w].is_head && m->winfo[w].lowered &&
            m->winfo[w].handler == ROP_HANDLER_Build_Tuple &&
            m->winfo[w].tuple2_ret_w == UINT32_MAX &&
            w + len < nwords)
        {
            uint32_t sw = w + len;
            if (m->winfo[sw].is_head && m->winfo[sw].lowered &&
                !m->winfo[sw].is_leader && !m->winfo[sw].is_exc_handler &&
                m->winfo[sw].handler == ROP_HANDLER_SetItem_Generic &&
                plan_external_buf_set2d_type(m, sw) != NULL)
            {
                int first = 0, is_src = 0;
                int cnt = _PyIR_SpanBoundsForHandle(&words[w], ROP_HANDLER_Build_Tuple,
                                                    _PyIR_SpanHandle(0), &first, &is_src);
                int dst_slot = (int)IR_A(words[w]);
                _PyIRWord sword = words[sw];
                int obj_slot = (int)IR_A(sword);
                int key_slot = (int)IR_B(sword);
                int val_slot = (int)IR_C(sword);
                if (cnt == 2 && is_src &&
                    dst_slot == key_slot && dst_slot >= nfixed &&
                    (sword & IR_F_LOCAL_B) == 0 &&
                    dst_slot != obj_slot && dst_slot != val_slot)
                {
                    int src0 = _PyIR_SpanElement(&words[w], ROP_HANDLER_Build_Tuple,
                                                 first + 0);
                    int src1 = _PyIR_SpanElement(&words[w], ROP_HANDLER_Build_Tuple,
                                                 first + 1);
                    int no_alias =
                        (src0 != src1 || src0 < nfixed) &&
                        (src0 != obj_slot || src0 < nfixed) &&
                        (src1 != obj_slot || src1 < nfixed) &&
                        (src0 != val_slot || src0 < nfixed) &&
                        (src1 != val_slot || src1 < nfixed) &&
                        (obj_slot != val_slot || (sword & IR_F_LOCAL_A) != 0);
                    if (no_alias) {
                        m->winfo[w].buf_set2d_w = sw;
                        m->winfo[sw].buf_set2d_consumed = 1;
                        m->winfo[sw].ebb_head = w;
                        if (m->winfo[sw].needs_gate) {
                            m->winfo[w].has_body_gate = 1;
                            m->winfo[sw].gate_word = w;
                        }
                    }
                }
            }
#ifndef Py_GIL_DISABLED
            else if (m->winfo[sw].is_head && m->winfo[sw].lowered &&
                     !m->winfo[sw].is_leader && !m->winfo[sw].is_exc_handler &&
                     m->winfo[sw].handler == ROP_HANDLER_GetItem_Generic &&
                     plan_mv_buf_get2d_eligible(m, sw))
            {
                int first = 0, is_src = 0;
                int cnt = _PyIR_SpanBoundsForHandle(&words[w], ROP_HANDLER_Build_Tuple,
                                                    _PyIR_SpanHandle(0), &first, &is_src);
                int dst_slot = (int)IR_A(words[w]);
                _PyIRWord gword = words[sw];
                int obj_slot = (int)IR_B(gword);
                int key_slot = (int)IR_C(gword);
                if (cnt == 2 && is_src &&
                    dst_slot == key_slot && dst_slot >= nfixed &&
                    (gword & IR_F_LOCAL_C) == 0 &&
                    dst_slot != obj_slot)
                {
                    int src0 = _PyIR_SpanElement(&words[w], ROP_HANDLER_Build_Tuple,
                                                 first + 0);
                    int src1 = _PyIR_SpanElement(&words[w], ROP_HANDLER_Build_Tuple,
                                                 first + 1);
                    int no_alias =
                        (src0 != src1 || src0 < nfixed) &&
                        (src0 != obj_slot || src0 < nfixed) &&
                        (src1 != obj_slot || src1 < nfixed);
                    if (no_alias) {
                        m->winfo[w].buf_get2d_w = sw;
                        m->winfo[sw].buf_set2d_consumed = 1;
                        m->winfo[sw].ebb_head = w;
                        if (m->winfo[sw].needs_gate) {
                            m->winfo[w].has_body_gate = 1;
                            m->winfo[sw].gate_word = w;
                        }
                    }
                }
            }
#endif
        }
        w += len;
    }

#ifndef Py_GIL_DISABLED
    /* Pass 2: group >= 2 fused 2D stores to the same local obj_slot & type
     * separated only by pure non-Python words into a single Py_buffer lease
     * window (acquires Py_buffer once, lowers all stores inline, releases once
     * on fallthrough and on every cold exit edge). */
    for (uint32_t w = 0; w < nwords; ) {
        uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
        if (len == 0) {
            len = 1;
        }
        if (m->winfo[w].buf_set2d_w == UINT32_MAX ||
            m->winfo[w].buf_in_lease_win)
        {
            w += len;
            continue;
        }
        uint32_t sw0 = m->winfo[w].buf_set2d_w;
        _PyIRWord sword0 = words[sw0];
        if ((sword0 & IR_F_LOCAL_A) == 0) {
            w += len;
            continue;
        }
        int obj_slot = (int)IR_A(sword0);
        PyTypeObject *ltp = plan_external_buf_set2d_type(m, sw0);
        if (ltp == NULL || ltp == &PyMemoryView_Type) {
            w += len;
            continue;
        }
        uint32_t last_sw = sw0;
        int nstores = 1;
        uint32_t cur = sw0 + (uint32_t)_PyIR_WordLength(words[sw0]);
        int ninter = 0;
        while (cur < nwords && ninter < 96 && nstores < 32) {
            uint32_t clen = (uint32_t)_PyIR_WordLength(words[cur]);
            if (clen == 0) {
                clen = 1;
            }
            if (m->winfo[cur].buf_set2d_w != UINT32_MAX &&
                !m->winfo[cur].is_leader && !m->winfo[cur].is_exc_handler)
            {
                uint32_t csw = m->winfo[cur].buf_set2d_w;
                _PyIRWord csword = words[csw];
                if ((csword & IR_F_LOCAL_A) != 0 &&
                    (int)IR_A(csword) == obj_slot &&
                    plan_external_buf_set2d_type(m, csw) == ltp)
                {
                    nstores++;
                    last_sw = csw;
                    cur = csw + (uint32_t)_PyIR_WordLength(words[csw]);
                    continue;
                }
                break;
            }
            if (!is_pure_buf_lease_intervening_word(m, cur, obj_slot)) {
                break;
            }
            ninter++;
            cur += clen;
        }
        if (nstores >= 2) {
            m->winfo[w].buf_lease_end_w = last_sw;
            uint32_t u = sw0 + (uint32_t)_PyIR_WordLength(words[sw0]);
            while (u <= last_sw) {
                uint32_t ulen = (uint32_t)_PyIR_WordLength(words[u]);
                if (ulen == 0) {
                    ulen = 1;
                }
                m->winfo[u].buf_in_lease_win = 1;
                m->winfo[u].ebb_head = w;
                if (m->winfo[u].needs_gate) {
                    m->winfo[w].has_body_gate = 1;
                    m->winfo[u].gate_word = w;
                }
                u += ulen;
            }
            w = last_sw + (uint32_t)_PyIR_WordLength(words[last_sw]);
            continue;
        }
        w += len;
    }
#endif
}

/* ---- Zero-alloc virtual iterator loop planning (enumerate/zip/slice) ---- */

static int
viter_match_expected_type(PyObject *vo, void *arg)
{
    return vo == (PyObject *)arg;
}

static int
viter_resolve_builtin(MJMethod *m, uint32_t glob_w, PyTypeObject *expected_tp,
                      uint8_t *out_is_builtin)
{
    return plan_resolve_watched_global(m, IR_B(m->words[glob_w]),
                                       viter_match_expected_type,
                                       expected_tp, out_is_builtin);
}

static int
viter_slot_const(const MJMethod *m, int slot, PyValueBorrow *out)
{
    if (m->exec == NULL || m->exec->const_image == NULL ||
        slot < (int)m->exec->const_first ||
        slot >= (int)(m->exec->const_first + m->exec->nconst))
    {
        return 0;
    }
    *out = m->exec->const_image[slot - m->exec->const_first];
    return 1;
}

static int
viter_const_none_or_int(PyValueBorrow v, int *is_none, int64_t *ival)
{
    if (PyValue_IsObject(v) && PyValue_AsKnownObjectBorrow(v) == Py_None) {
        *is_none = 1;
        *ival = 0;
        return 1;
    }
    if (PyValue_IsInlineInt(v)) {
        *is_none = 0;
        *ival = PyValue_InlineInt64(v);
        return 1;
    }
    return 0;
}

static int
viter_match_slice_op(const MJMethod *m, const uint32_t *prev_head,
                     uint32_t slice_w, int expected_dst,
                     uint32_t *out_first_w, int *out_seq_slot,
                     int *out_start_none, int64_t *out_start,
                     int *out_stop_none, int64_t *out_stop)
{
    uint16_t h = m->winfo[slice_w].handler;
    const _PyIRWord *words = m->words;
    if (h == ROP_HANDLER_SliceRead_Generic) {
        _PyIRWord w = words[slice_w];
        if ((int)IR_A(w) != expected_dst) {
            return 0;
        }
        PyValueBorrow sv, ev;
        if (!viter_slot_const(m, (int)IR_C(w), &sv) ||
            !viter_slot_const(m, (int)IR_D(w), &ev))
        {
            return 0;
        }
        if (!viter_const_none_or_int(sv, out_start_none, out_start) ||
            !viter_const_none_or_int(ev, out_stop_none, out_stop))
        {
            return 0;
        }
        *out_first_w = slice_w;
        *out_seq_slot = (int)IR_B(w);
        return 1;
    }
    if (_PyIR_HandlerFamily[h] == IR_FAMILY_GetItem) {
        _PyIRWord w = words[slice_w];
        if ((int)IR_A(w) != expected_dst) {
            return 0;
        }
        int key_slot = (int)IR_C(w);
        PyValueBorrow kv = PyValue_Borrow(PyValue_NULL);
        uint32_t first_w = slice_w;
        if (!viter_slot_const(m, key_slot, &kv)) {
            uint32_t pw = prev_head[slice_w];
            if (pw == UINT32_MAX || !m->winfo[pw].is_head || !m->winfo[pw].lowered) {
                return 0;
            }
            uint16_t ph = m->winfo[pw].handler;
            int nfixed = _PyCode_IRFixed(m->code);
            if ((ph != ROP_HANDLER_Const_Pool && ph != ROP_HANDLER_Const_Pool_T) ||
                (int)IR_A(words[pw]) != key_slot ||
                key_slot < nfixed || (words[slice_w] & IR_F_LOCAL_C) != 0)
            {
                return 0;
            }
            uint32_t cidx = IR_B(words[pw]);
            if (m->code->co_consts == NULL || !PyTuple_Check(m->code->co_consts) ||
                cidx >= (uint32_t)PyTuple_GET_SIZE(m->code->co_consts))
            {
                return 0;
            }
            kv = PyTuple_GET_VALUE(m->code->co_consts, cidx);
            first_w = pw;
        }
        if (!PyValue_IsObject(kv) ||
            !PySlice_Check(PyValue_AsKnownObjectBorrow(kv)))
        {
            return 0;
        }
        PySliceObject *so = (PySliceObject *)PyValue_AsKnownObjectBorrow(kv);
        if (!PyValue_IsObject(so->step) ||
            PyValue_AsKnownObjectBorrow(so->step) != Py_None)
        {
            return 0;
        }
        if (!viter_const_none_or_int(PyValue_Borrow(so->start), out_start_none, out_start) ||
            !viter_const_none_or_int(PyValue_Borrow(so->stop), out_stop_none, out_stop))
        {
            return 0;
        }
        *out_first_w = first_w;
        *out_seq_slot = (int)IR_B(w);
        return 1;
    }
    return 0;
}

static int
viter_word_touches_slot(const _PyIRWord *words, uint32_t w, uint16_t handler,
                        int target_slot, int check_reads)
{
    if (target_slot < 0) {
        return 0;
    }
    unsigned int acc = _PyIR_HomeAccessAt(&words[w], (int)handler, target_slot);
    return check_reads ? (acc != IR_ACCESS_NONE) : ((acc & IR_ACCESS_WRITE) != 0);
}

static int
viter_is_call_noself(uint16_t h, _PyIRWord w, int expected_dst, int min_args, int max_args)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(h);
    if (_PyIR_HandlerFamily[h] != IR_FAMILY_Call || fmt->operands != _PyIR_OPERANDS_CALL) {
        return 0;
    }
    if (_PyIR_CallHasSelf(w) || (int)IR_A(w) != expected_dst) {
        return 0;
    }
    int nargs = (int)IR_C(w);
    return nargs >= min_args && nargs <= max_args;
}

static int
viter_match_prologue(MJMethod *m, const uint32_t *prev_head,
                     uint32_t open_w, int open_src,
                     int it_slot, int cur_slot, MJVirtualIterLoop *cand)
{
    const _PyIRWord *words = m->words;
    int nfixed = _PyCode_IRFixed(m->code);
    /* open_src must be a loop-private temporary consumed by IterOpen; never
     * drop a constructor word that writes a named local or non-consumed slot. */
    if (open_src < nfixed || (words[open_w] & IR_F_LOCAL_B) != 0) {
        return 0;
    }
    uint32_t p1 = prev_head[open_w];
    if (p1 == UINT32_MAX || !m->winfo[p1].is_head || !m->winfo[p1].lowered ||
        !mj_viter_role_is_none(m->winfo[p1].viter_role))
    {
        return 0;
    }

    /* Pattern D: enumerate(zip(seq[:-1], seq[1:])) with Unpack(2) */
    if (cand->kind == MJ_VITER_NONE && cand->has_unpack2 &&
        viter_is_call_noself(m->winfo[p1].handler, words[p1], open_src, 1, 1))
    {
        int enum_fn_slot = (int)IR_B(words[p1]);
        int zip_res_slot = _PyIR_CallOperand(&words[p1], 0);
        uint32_t w_zcall = prev_head[p1];
        if (enum_fn_slot >= nfixed && (words[p1] & IR_F_LOCAL_B) == 0 &&
            zip_res_slot >= nfixed && !_PyIR_CallOperandIsLocal(&words[p1], 0) &&
            w_zcall != UINT32_MAX && m->winfo[w_zcall].is_head &&
            m->winfo[w_zcall].lowered &&
            viter_is_call_noself(m->winfo[w_zcall].handler, words[w_zcall],
                                 zip_res_slot, 2, 2))
        {
            int zip_fn_slot = (int)IR_B(words[w_zcall]);
            int s1_slot = _PyIR_CallOperand(&words[w_zcall], 0);
            int s2_slot = _PyIR_CallOperand(&words[w_zcall], 1);
            uint32_t w_s2 = prev_head[w_zcall];
            uint32_t w_s2_first = UINT32_MAX, w_s1_first = UINT32_MAX;
            int seq_b = -1, seq_a = -1;
            int sn2 = 0, en2 = 0, sn1 = 0, en1 = 0;
            int64_t sv2 = 0, ev2 = 0, sv1 = 0, ev1 = 0;
            if (zip_fn_slot >= nfixed && (words[w_zcall] & IR_F_LOCAL_B) == 0 &&
                s1_slot >= nfixed && !_PyIR_CallOperandIsLocal(&words[w_zcall], 0) &&
                s2_slot >= nfixed && !_PyIR_CallOperandIsLocal(&words[w_zcall], 1) &&
                w_s2 != UINT32_MAX && m->winfo[w_s2].is_head &&
                viter_match_slice_op(m, prev_head, w_s2, s2_slot,
                                     &w_s2_first, &seq_b, &sn2, &sv2, &en2, &ev2) &&
                !sn2 && sv2 == 1 && en2)
            {
                uint32_t w_s1 = prev_head[w_s2_first];
                if (w_s1 != UINT32_MAX && m->winfo[w_s1].is_head &&
                    viter_match_slice_op(m, prev_head, w_s1, s1_slot,
                                         &w_s1_first, &seq_a, &sn1, &sv1, &en1, &ev1) &&
                    seq_a == seq_b && sn1 && !en1 && ev1 == -1)
                {
                    uint32_t w_zg = prev_head[w_s1_first];
                    uint32_t w_eg = (w_zg != UINT32_MAX) ? prev_head[w_zg] : UINT32_MAX;
                    uint8_t is_b1 = 0, is_b2 = 0;
                    if (w_zg != UINT32_MAX && w_eg != UINT32_MAX &&
                        m->winfo[w_zg].is_head && m->winfo[w_eg].is_head &&
                        _PyIR_HandlerFamily[m->winfo[w_zg].handler] == IR_FAMILY_GlobalRead &&
                        _PyIR_HandlerFamily[m->winfo[w_eg].handler] == IR_FAMILY_GlobalRead &&
                        (int)IR_A(words[w_zg]) == zip_fn_slot &&
                        (int)IR_A(words[w_eg]) == enum_fn_slot &&
                        viter_resolve_builtin(m, w_eg, &PyEnum_Type, &is_b1) &&
                        viter_resolve_builtin(m, w_zg, &PyZip_Type, &is_b2))
                    {
                        cand->kind = MJ_VITER_ENUM_ADJ_ZIP;
                        cand->prologue_w = w_eg;
                        cand->seq1_slot = (int16_t)seq_a;
                        cand->is_builtin_fn = is_b1;
                        cand->is_builtin_fn2 = is_b2;
                        cand->has_const_start = 1;
                        cand->const_start = 0;
                        return 1;
                    }
                }
            }
        }
    }

    /* Pattern C: zip(seq[:-1], seq[1:]) with Unpack(2) (non-unpack zip
     * retains the yielded pair across zip_next(), so lz->result recycling
     * depends on iteration parity and whether the body retains the pair). */
    if (cand->kind == MJ_VITER_NONE && cand->has_unpack2 &&
        viter_is_call_noself(m->winfo[p1].handler, words[p1], open_src, 2, 2))
    {
        int zip_fn_slot = (int)IR_B(words[p1]);
        int s1_slot = _PyIR_CallOperand(&words[p1], 0);
        int s2_slot = _PyIR_CallOperand(&words[p1], 1);
        uint32_t w_s2 = prev_head[p1];
        uint32_t w_s2_first = UINT32_MAX, w_s1_first = UINT32_MAX;
        int seq_b = -1, seq_a = -1;
        int sn2 = 0, en2 = 0, sn1 = 0, en1 = 0;
        int64_t sv2 = 0, ev2 = 0, sv1 = 0, ev1 = 0;
        if (zip_fn_slot >= nfixed && (words[p1] & IR_F_LOCAL_B) == 0 &&
            s1_slot >= nfixed && !_PyIR_CallOperandIsLocal(&words[p1], 0) &&
            s2_slot >= nfixed && !_PyIR_CallOperandIsLocal(&words[p1], 1) &&
            w_s2 != UINT32_MAX && m->winfo[w_s2].is_head &&
            viter_match_slice_op(m, prev_head, w_s2, s2_slot,
                                 &w_s2_first, &seq_b, &sn2, &sv2, &en2, &ev2) &&
            !sn2 && sv2 == 1 && en2)
        {
            uint32_t w_s1 = prev_head[w_s2_first];
            if (w_s1 != UINT32_MAX && m->winfo[w_s1].is_head &&
                viter_match_slice_op(m, prev_head, w_s1, s1_slot,
                                     &w_s1_first, &seq_a, &sn1, &sv1, &en1, &ev1) &&
                seq_a == seq_b && sn1 && !en1 && ev1 == -1)
            {
                uint32_t w_zg = prev_head[w_s1_first];
                uint8_t is_b = 0;
                if (w_zg != UINT32_MAX && m->winfo[w_zg].is_head &&
                    _PyIR_HandlerFamily[m->winfo[w_zg].handler] == IR_FAMILY_GlobalRead &&
                    (int)IR_A(words[w_zg]) == zip_fn_slot &&
                    viter_resolve_builtin(m, w_zg, &PyZip_Type, &is_b))
                {
                    cand->kind = MJ_VITER_ADJ_ZIP;
                    cand->prologue_w = w_zg;
                    cand->seq1_slot = (int16_t)seq_a;
                    cand->is_builtin_fn = is_b;
                    return 1;
                }
            }
        }
    }

    /* Pattern A: enumerate(seq[, start]) with Unpack(2) */
    if (cand->kind == MJ_VITER_NONE && cand->has_unpack2 &&
        viter_is_call_noself(m->winfo[p1].handler, words[p1], open_src, 1, 2))
    {
        int fn_slot = (int)IR_B(words[p1]);
        int nargs = (int)IR_C(words[p1]);
        int seq_slot = _PyIR_CallOperand(&words[p1], 0);
        uint32_t w_before = prev_head[p1];
        int has_cstart = 1;
        int64_t cstart = 0;
        int start_slot = -1;
        if (nargs == 2) {
            int sslot = _PyIR_CallOperand(&words[p1], 1);
            PyValueBorrow sv;
            if (viter_slot_const(m, sslot, &sv) && PyValue_IsInlineInt(sv)) {
                cstart = PyValue_InlineInt64(sv);
                has_cstart = 1;
            }
            else if (sslot >= nfixed && !_PyIR_CallOperandIsLocal(&words[p1], 1) &&
                     w_before != UINT32_MAX && m->winfo[w_before].is_head &&
                     m->winfo[w_before].handler == ROP_HANDLER_Const_Small &&
                     (int)IR_A(words[w_before]) == sslot)
            {
                cstart = (int64_t)IR_B(words[w_before]);
                has_cstart = 1;
                w_before = prev_head[w_before];
            }
            else {
                has_cstart = 0;
                start_slot = sslot;
            }
        }
        uint8_t is_b = 0;
        if (fn_slot >= nfixed && (words[p1] & IR_F_LOCAL_B) == 0 &&
            w_before != UINT32_MAX && m->winfo[w_before].is_head &&
            _PyIR_HandlerFamily[m->winfo[w_before].handler] == IR_FAMILY_GlobalRead &&
            (int)IR_A(words[w_before]) == fn_slot &&
            viter_resolve_builtin(m, w_before, &PyEnum_Type, &is_b))
        {
            cand->kind = MJ_VITER_ENUM;
            cand->prologue_w = w_before;
            cand->seq1_slot = (int16_t)seq_slot;
            cand->is_builtin_fn = is_b;
            cand->has_const_start = (uint8_t)has_cstart;
            cand->const_start = cstart;
            cand->start_slot = (int16_t)start_slot;
            cand->owns_start_capture = (uint8_t)(!has_cstart);
            return 1;
        }
    }

    /* Pattern B: zip(seq1, seq2) with Unpack(2) (non-unpack zip
     * already reuses lz->result in CPython without allocating per step). */
    if (cand->kind == MJ_VITER_NONE && cand->has_unpack2 &&
        viter_is_call_noself(m->winfo[p1].handler, words[p1], open_src, 2, 2))
    {
        int fn_slot = (int)IR_B(words[p1]);
        int seq1_slot = _PyIR_CallOperand(&words[p1], 0);
        int seq2_slot = _PyIR_CallOperand(&words[p1], 1);
        uint32_t w_g = prev_head[p1];
        uint8_t is_b = 0;
        if (fn_slot >= nfixed && (words[p1] & IR_F_LOCAL_B) == 0 &&
            w_g != UINT32_MAX && m->winfo[w_g].is_head &&
            _PyIR_HandlerFamily[m->winfo[w_g].handler] == IR_FAMILY_GlobalRead &&
            (int)IR_A(words[w_g]) == fn_slot &&
            seq2_slot != it_slot && seq2_slot != cur_slot &&
            viter_resolve_builtin(m, w_g, &PyZip_Type, &is_b))
        {
            cand->kind = MJ_VITER_ZIP2;
            cand->prologue_w = w_g;
            cand->seq1_slot = (int16_t)seq1_slot;
            cand->seq2_slot = (int16_t)seq2_slot;
            cand->is_builtin_fn = is_b;
            cand->owns_seq2_capture = 1;
            return 1;
        }
    }

    /* Pattern E: for x in seq[start:stop]: (only without unpack2 fusion) */
    if (cand->kind == MJ_VITER_NONE) {
        uint32_t w_first = UINT32_MAX;
        int seq_slot = -1;
        int sn = 0, en = 0;
        int64_t sv = 0, ev = 0;
        if (viter_match_slice_op(m, prev_head, p1, open_src,
                                 &w_first, &seq_slot, &sn, &sv, &en, &ev))
        {
            cand->kind = MJ_VITER_SLICE;
            cand->prologue_w = w_first;
            cand->has_unpack2 = 0;
            cand->unpack_w = UINT32_MAX;
            cand->body_start_w = cand->for_w + (uint32_t)_PyIR_WordLength(words[cand->for_w]);
            cand->dst0_slot = -1;
            cand->dst1_slot = -1;
            cand->seq1_slot = (int16_t)seq_slot;
            cand->has_const_start = 1;
            cand->const_start = sn ? 0 : sv;
            cand->slice_open_stop = (uint8_t)en;
            cand->has_const_stop = (uint8_t)(!en);
            cand->const_stop = en ? 0 : ev;
            return 1;
        }
    }
    return 0;
}

static int
viter_validate_loop(MJMethod *m, MJVirtualIterLoop *cand)
{
    const _PyIRWord *words = m->words;
    uint32_t nwords = m->nwords;
    uint32_t for_w = cand->for_w;
    uint32_t done_w = cand->done_w;
    int it_slot = cand->it_slot;
    int cur_slot = cand->cur_slot;

    int nfixed = _PyCode_IRFixed(m->code);
    for (uint32_t u = cand->prologue_w; u < cand->body_start_w; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(words[u]);
        if (ulen == 0) ulen = 1;
        if (!m->winfo[u].is_head || !m->winfo[u].lowered ||
            !mj_viter_role_is_none(m->winfo[u].viter_role) ||
            m->winfo[u].buf_set2d_w != UINT32_MAX ||
            m->winfo[u].buf_get2d_w != UINT32_MAX ||
            m->winfo[u].buf_set2d_consumed ||
            m->winfo[u].buf_in_lease_win ||
            m->winfo[u].is_exc_handler)
        {
            return 0;
        }
        /* Every dropped prologue word before open_w must write only a
         * loop-private temporary slot (never a named user local < nfixed). */
        if (u < cand->open_w &&
            ((int)IR_A(words[u]) < nfixed || (words[u] & IR_F_LOCAL_A) != 0))
        {
            return 0;
        }
        u += ulen;
    }
    /* Require body_start_w itself to be a lowered word head so
     * body_entry_bid can never resolve to an unlowered interpreter exit. */
    if (cand->body_start_w >= nwords ||
        !m->winfo[cand->body_start_w].is_head ||
        !m->winfo[cand->body_start_w].lowered)
    {
        return 0;
    }

    int nbackedges = 0;
    for (uint32_t u = 0; u < nwords; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(words[u]);
        if (ulen == 0) ulen = 1;
        int tgt = _PyMethodJit_StaticTarget(words, u);
        if (tgt >= 0) {
            uint32_t tu = (uint32_t)tgt;
            if (tu > cand->prologue_w && tu < for_w) {
                return 0;
            }
            if (cand->has_unpack2 && tu == cand->unpack_w) {
                return 0;
            }
            if (tu == for_w) {
                if (u >= cand->body_start_w && u < done_w) {
                    nbackedges++;
                }
                else {
                    return 0;
                }
            }
            else if (tu >= cand->body_start_w && tu < done_w &&
                     (u < for_w || u >= done_w))
            {
                return 0;
            }
        }
        u += ulen;
    }
    if (nbackedges == 0) {
        return 0;
    }

    /* Every virtual-iterator prologue borrows or dups its source slots without
     * retiring them.  Reject any temporary source slot (>= nfixed) whose owner
     * would otherwise have been consumed by the dropped slice or call word. */
    if (cand->seq1_slot < 0 || cand->seq1_slot >= nfixed) {
        return 0;
    }
    if (cand->kind == MJ_VITER_ZIP2 &&
        (cand->seq2_slot < 0 || cand->seq2_slot >= nfixed))
    {
        return 0;
    }
    if (cand->kind == MJ_VITER_ENUM && !cand->has_const_start &&
        (cand->start_slot < 0 || cand->start_slot >= nfixed))
    {
        return 0;
    }
    /* For enumerate(zip(seq[:-1], seq[1:])), lz->result alternates by
     * iteration parity only when the pair target (dst1_slot) is never
     * overwritten or retained past the current iteration.  If dst1_slot is
     * a temporary immediately consumed by an Unpack at body_start_w (as in
     * `for i, (x, y) in enumerate(zip(...)):`), the pair never escapes and
     * later reuses of that temp slot hold unrelated expressions. */
    int enum_adj_pair_unpacked = 0;
    if (cand->kind == MJ_VITER_ENUM_ADJ_ZIP && cand->dst1_slot >= nfixed) {
        uint16_t b0h = m->winfo[cand->body_start_w].handler;
        if (_PyIR_HandlerFamily[b0h] == IR_FAMILY_Unpack &&
            (int)IR_B(words[cand->body_start_w]) == cand->dst1_slot &&
            (words[cand->body_start_w] & IR_F_LOCAL_B) == 0)
        {
            int n_out = (int)IR_A(words[cand->body_start_w]);
            enum_adj_pair_unpacked = 1;
            for (int j = 0; j < n_out; j++) {
                if (_PyIR_SpanElement(&words[cand->body_start_w], b0h, j) ==
                    cand->dst1_slot)
                {
                    enum_adj_pair_unpacked = 0;
                    break;
                }
            }
        }
    }
    for (uint32_t u = cand->body_start_w; u < done_w; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(words[u]);
        if (ulen == 0) ulen = 1;
        if (m->winfo[u].is_exc_handler) {
            return 0;
        }
        uint16_t uh = m->winfo[u].handler;
        const _PyIRFormat *ufmt = _PyIR_FormatOf(uh);
        if (uh == ROP_HANDLER_Call_Exact ||
            uh == ROP_HANDLER_Call_BoundExact ||
            uh == ROP_HANDLER_Call_PyGeneral ||
            uh == ROP_HANDLER_Call_BoundGeneral ||
            uh == ROP_HANDLER_Call_PolyExact ||
            uh == ROP_HANDLER_Call_Generic ||
            uh == ROP_HANDLER_AttrWrite_Generic ||
            uh == ROP_HANDLER_GetAttr_Generic ||
            uh == ROP_HANDLER_ForIter_Gen ||
            _PyIR_HandlerFamily[uh] == IR_FAMILY_CallKw ||
            ((ufmt->effects & _PyIR_PUSHES_FRAME) != 0 &&
             uh != ROP_HANDLER_Return_Empty))
        {
            return 0;
        }
        if (!(uh == ROP_HANDLER_IterClose_Retire && (int)IR_A(words[u]) == it_slot)) {
            if (viter_word_touches_slot(words, u, uh, it_slot, 1) ||
                viter_word_touches_slot(words, u, uh, cur_slot, 1))
            {
                return 0;
            }
        }
        if (cand->seq2_slot >= 0 && !cand->owns_seq2_capture &&
            viter_word_touches_slot(words, u, uh, cand->seq2_slot, 0))
        {
            return 0;
        }
        if (cand->start_slot >= 0 && !cand->owns_start_capture &&
            viter_word_touches_slot(words, u, uh, cand->start_slot, 0))
        {
            return 0;
        }
        /* Builtin zip retains the previous yielded pair in
         * lz->result, and builtin enumerate retains the previous yielded item
         * in en->en_result until after the next step fetches the next item.
         * Fused ZIP2/ENUM rely on dst0_slot/dst1_slot keeping those owners
         * alive through the body; if the body writes/clears a retained target,
         * early __del__ would be observable, so decline fusion. */
        if (cand->kind == MJ_VITER_ZIP2 && cand->has_unpack2 &&
            (viter_word_touches_slot(words, u, uh, cand->dst0_slot, 0) ||
             viter_word_touches_slot(words, u, uh, cand->dst1_slot, 0)))
        {
            return 0;
        }
        if (cand->kind == MJ_VITER_ENUM && cand->has_unpack2 &&
            viter_word_touches_slot(words, u, uh, cand->dst1_slot, 0))
        {
            return 0;
        }
        if (cand->kind == MJ_VITER_ENUM_ADJ_ZIP && !enum_adj_pair_unpacked &&
            cand->dst1_slot >= 0)
        {
            unsigned int acc = _PyIR_HomeAccessAt(&words[u], (int)uh, cand->dst1_slot);
            if (acc != IR_ACCESS_NONE) {
                int fam = _PyIR_HandlerFamily[uh];
                int ok_use = 0;
                if (fam == IR_FAMILY_GetItem) {
                    ok_use = ((acc & IR_ACCESS_WRITE) == 0 &&
                              (int)IR_B(words[u]) == cand->dst1_slot &&
                              (int)IR_C(words[u]) != cand->dst1_slot);
                }
                else if (fam == IR_FAMILY_Unpack &&
                         (int)IR_B(words[u]) == cand->dst1_slot)
                {
                    int n_out = (int)IR_A(words[u]);
                    ok_use = 1;
                    for (int j = 0; j < n_out; j++) {
                        if (_PyIR_SpanElement(&words[u], uh, j) == cand->dst1_slot) {
                            ok_use = 0;
                            break;
                        }
                    }
                }
                if (!ok_use) {
                    return 0;
                }
            }
        }
        u += ulen;
    }
    if (cand->has_unpack2) {
        if ((cand->kind == MJ_VITER_ZIP2 ||
             cand->kind == MJ_VITER_ADJ_ZIP ||
             cand->kind == MJ_VITER_ENUM_ADJ_ZIP) &&
            cand->dst0_slot == cand->dst1_slot)
        {
            return 0;
        }
        if (cand->seq2_slot >= 0 && !cand->owns_seq2_capture &&
            (cand->dst0_slot == cand->seq2_slot || cand->dst1_slot == cand->seq2_slot))
        {
            return 0;
        }
        if (cand->start_slot >= 0 && !cand->owns_start_capture &&
            (cand->dst0_slot == cand->start_slot || cand->dst1_slot == cand->start_slot))
        {
            return 0;
        }
    }
    return 1;
}

static int
viter_enum_trace_unviable(const MJMethod *m, PyInterpreterState *interp,
                          uint32_t for_w, uint32_t done_w)
{
    if (_PyJitOsr_LoopIsPermanentlyBlacklisted(m->exec, for_w, done_w)) {
        return 1;
    }
    if (!_PyJitOsr_HeatGateEnabled(interp)) {
        return 0;
    }
    const _PyIRWord *words = m->words;
    /* Match trace policy's exact loop extent (last backedge targeting
     * for_w minus for_w) instead of done_w - for_w. */
    uint32_t last_be = for_w;
    for (uint32_t u = for_w; u < done_w; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(words[u]);
        if (ulen == 0) {
            break;
        }
        if (_PyMethodJit_StaticTarget(words, u) == (int)for_w) {
            last_be = u;
        }
        u += ulen;
    }
    uint32_t scan_end = (last_be > for_w) ? last_be : done_w;
    if (scan_end - for_w > 64u) {
        return 1;
    }
    uint32_t n_branches = 0;
    int has_trace_payoff = 0;
    for (uint32_t u = for_w; u < scan_end; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(words[u]);
        if (ulen == 0) {
            break;
        }
        int h = (int)IR_HANDLER(words[u]);
        if (h >= ROP_FIRST_HANDLER && h < ROP_FIRST_HANDLER + ROP_NUM_HANDLERS) {
            int fam = _PyRop_Arms[h - ROP_FIRST_HANDLER].family;
            if (fam == ROP_FAMILY_Yield || fam == ROP_FAMILY_YieldFrom ||
                fam == ROP_FAMILY_Send || h == ROP_HANDLER_ForIter_Gen ||
                fam == ROP_FAMILY_CallKw || fam == ROP_FAMILY_CallEx)
            {
                return 1;
            }
            if (fam == ROP_FAMILY_BranchTruth ||
                fam == ROP_FAMILY_BranchNone ||
                fam == ROP_FAMILY_TestBranch)
            {
                if (++n_branches > 4u) {
                    return 1;
                }
            }
            if ((h >= ROP_HANDLER_Binary_Int_NB_INPLACE_ADD_LLL &&
                 h <= ROP_HANDLER_Binary_Float_NB_INPLACE_POWER) ||
                (h >= ROP_HANDLER_Add_Int_TLL && h <= ROP_HANDLER_Add_Float) ||
                fam == ROP_FAMILY_GetItem || fam == ROP_FAMILY_SetItem)
            {
                has_trace_payoff = 1;
            }
        }
        u += ulen;
    }
    return !has_trace_payoff;
}

static void
plan_virtual_iters(MJMethod *m)
{
#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
    if (m->tier != MJ_TIER_OPT || m->code == NULL || m->exec == NULL ||
        m->plan.compile_globals == NULL || !PyDict_CheckExact(m->plan.compile_globals))
    {
        return;
    }
    if ((m->code->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) != 0) {
        return;
    }
    /* In trace test/stress modes (always/exits/deopt), leave all loops
     * eligible for OSR tracing rather than suppressing Jump.Warm trace sites.
     * Under default PYTHON_TRACE=on, keep zero-alloc virtual iterators for
     * zip/adj-zip/enum-adj-zip/slice (which JIT-T cannot eliminate) while
     * leaving plain enumerate() eligible for JIT-T's inline .rop
     * Enumerate.index lowering. */
    PyInterpreterState *interp = _PyInterpreterState_GET();
    int trace_mode = (interp != NULL)
        ? interp->ceval.jit_config.trace_mode : _PyTRACE_OFF;
    if (trace_mode >= _PyTRACE_ALWAYS) {
        return;
    }
    uint32_t nwords = m->nwords;
    const _PyIRWord *words = m->words;
    uint32_t *prev_head = _PyJitZone_Alloc(&m->zone, (size_t)nwords * sizeof(uint32_t));
    if (prev_head == NULL) {
        return;
    }
    uint32_t last_h = UINT32_MAX;
    for (uint32_t u = 0; u < nwords; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(words[u]);
        if (ulen == 0) {
            ulen = 1;
        }
        prev_head[u] = last_h;
        last_h = u;
        u += ulen;
    }

    for (uint32_t for_w = 0; for_w < nwords && m->regions.nviter_loops < MJ_MAX_VITER_LOOPS; ) {
        uint32_t flen = (uint32_t)_PyIR_WordLength(words[for_w]);
        if (flen == 0) {
            flen = 1;
        }
        uint16_t fh = m->winfo[for_w].handler;
        if (!m->winfo[for_w].is_head || !m->winfo[for_w].lowered ||
            !mj_viter_role_is_none(m->winfo[for_w].viter_role) ||
            _PyIR_HandlerFamily[fh] != IR_FAMILY_ForIter ||
            fh == ROP_HANDLER_ForIter_Observed ||
            fh == ROP_HANDLER_ForIter_Gen ||
            flen != 1)
        {
            for_w += flen;
            continue;
        }
        int done_i = _PyMethodJit_StaticTarget(words, for_w);
        if (done_i <= (int)for_w || (uint32_t)done_i >= nwords) {
            for_w += flen;
            continue;
        }
        uint32_t done_w = (uint32_t)done_i;
        int item_slot = (int)IR_A(words[for_w]);
        int it_slot = (int)IR_B(words[for_w]);
        int cur_slot = it_slot + 1;
        if (it_slot < 0 || item_slot == it_slot || item_slot == cur_slot) {
            for_w += flen;
            continue;
        }

        uint32_t open_w = prev_head[for_w];
        if (open_w == UINT32_MAX || !m->winfo[open_w].is_head ||
            !m->winfo[open_w].lowered ||
            !mj_viter_role_is_none(m->winfo[open_w].viter_role) ||
            _PyIR_HandlerFamily[m->winfo[open_w].handler] != IR_FAMILY_IterOpen ||
            (int)IR_A(words[open_w]) != it_slot)
        {
            for_w += flen;
            continue;
        }
        int open_src = (int)IR_B(words[open_w]);

        /* Check optional immediate Unpack(2) right after for_w. */
        uint32_t unpack_w = UINT32_MAX;
        uint32_t body_start_w = for_w + flen;
        int dst0_slot = -1, dst1_slot = -1;
        if (body_start_w < done_w && m->winfo[body_start_w].is_head &&
            m->winfo[body_start_w].lowered &&
            mj_viter_role_is_none(m->winfo[body_start_w].viter_role))
        {
            uint16_t uh = m->winfo[body_start_w].handler;
            if ((uh == ROP_HANDLER_Unpack_Generic ||
                 uh == ROP_HANDLER_Unpack_Tuple ||
                 uh == ROP_HANDLER_Unpack_List) &&
                IR_A(words[body_start_w]) == 2 &&
                (int)IR_B(words[body_start_w]) == item_slot &&
                (words[body_start_w] & IR_F_LOCAL_B) == 0)
            {
                int d0 = _PyIR_SpanElement(&words[body_start_w], uh, 0);
                int d1 = _PyIR_SpanElement(&words[body_start_w], uh, 1);
                if (d0 != it_slot && d0 != cur_slot &&
                    d1 != it_slot && d1 != cur_slot)
                {
                    unpack_w = body_start_w;
                    dst0_slot = d0;
                    dst1_slot = d1;
                    body_start_w = unpack_w + (uint32_t)_PyIR_WordLength(words[unpack_w]);
                }
            }
        }
        if (body_start_w >= done_w) {
            for_w += flen;
            continue;
        }

        /* Try matching prologue patterns walking back from open_w. */
        MJVirtualIterLoop cand;
        memset(&cand, 0, sizeof(cand));
        cand.open_w = open_w;
        cand.for_w = for_w;
        cand.unpack_w = unpack_w;
        cand.has_unpack2 = (unpack_w != UINT32_MAX) ? 1 : 0;
        cand.body_start_w = body_start_w;
        cand.done_w = done_w;
        cand.it_slot = (int16_t)it_slot;
        cand.cur_slot = (int16_t)cur_slot;
        cand.item_slot = (int16_t)item_slot;
        cand.dst0_slot = (int16_t)dst0_slot;
        cand.dst1_slot = (int16_t)dst1_slot;
        cand.seq1_slot = -1;
        cand.seq2_slot = -1;
        cand.start_slot = -1;

        if (!viter_match_prologue(m, prev_head, open_w, open_src,
                                  it_slot, cur_slot, &cand))
        {
            for_w += flen;
            continue;
        }
        if (cand.kind == MJ_VITER_ENUM && trace_mode == _PyTRACE_ON &&
            !viter_enum_trace_unviable(m, interp, for_w, done_w))
        {
            for_w += flen;
            continue;
        }

        if (viter_validate_loop(m, &cand)) {
            int vid = m->regions.nviter_loops++;
            m->regions.viters[vid] = cand;
            m->winfo[cand.prologue_w].viter_role = MJ_VITER_ROLE_PROLOGUE_HEAD;
            m->winfo[cand.prologue_w].viter_id = (int16_t)vid;
            m->winfo[cand.prologue_w].miss_generic = 0;
            for (uint32_t u = cand.prologue_w + (uint32_t)_PyIR_WordLength(words[cand.prologue_w]);
                 u < for_w; )
            {
                uint32_t ulen = (uint32_t)_PyIR_WordLength(words[u]);
                if (ulen == 0) ulen = 1;
                m->winfo[u].viter_role = MJ_VITER_ROLE_PROLOGUE_CONSUMED;
                m->winfo[u].viter_id = (int16_t)vid;
                m->winfo[u].ebb_head = cand.prologue_w;
                m->winfo[u].miss_generic = 0;
                if (m->winfo[u].needs_gate) {
                    m->winfo[cand.prologue_w].has_body_gate = 1;
                    m->winfo[u].gate_word = cand.prologue_w;
                }
                u += ulen;
            }
            m->winfo[for_w].viter_role = MJ_VITER_ROLE_HEADER;
            m->winfo[for_w].viter_id = (int16_t)vid;
            m->winfo[for_w].miss_generic = 0;
            if (cand.has_unpack2) {
                m->winfo[cand.unpack_w].viter_role = MJ_VITER_ROLE_UNPACK_CONSUMED;
                m->winfo[cand.unpack_w].viter_id = (int16_t)vid;
                m->winfo[cand.unpack_w].ebb_head = for_w;
                m->winfo[cand.unpack_w].miss_generic = 0;
                if (m->winfo[cand.unpack_w].needs_gate) {
                    m->winfo[for_w].has_body_gate = 1;
                    m->winfo[cand.unpack_w].gate_word = for_w;
                }
            }
            /* Suppress inline cold miss_copies inside a virtualized loop body
             * when the generic fallback may run Python: misses must route
             * through the viter materialization trampoline so Python code
             * never observes an unmaterialized virtual iterator. */
            for (uint32_t u = cand.body_start_w; u < done_w; ) {
                uint32_t ulen = (uint32_t)_PyIR_WordLength(words[u]);
                if (ulen == 0) ulen = 1;
                uint16_t mg = m->winfo[u].miss_generic;
                if (mg != 0 &&
                    (_PyIR_FormatOf(mg)->effects &
                     (_PyIR_PUSHES_FRAME | _PyIR_RUNS_PYTHON)) != 0)
                {
                    m->winfo[u].miss_generic = 0;
                }
                u += ulen;
            }
        }
        for_w += flen;
    }
#endif
}

int
_PyMethodPlan_Build(MJMethod *m)
{
    uint32_t nwords = m->nwords;
    const _PyIRWord *words = m->words;
    m->winfo = _PyJitZone_Alloc(&m->zone, (size_t)nwords * sizeof(MJWordInfo));
    if (m->winfo == NULL) {
        return -1;
    }
    for (uint32_t i = 0; i < nwords; i++) {
        m->winfo[i].ebb_head = i;
        m->winfo[i].ebb_next = UINT32_MAX;
        m->winfo[i].entry_block = -1;
        m->winfo[i].miss_block = -1;
        m->winfo[i].interpret_block = -1;
        m->winfo[i].gate_word = UINT32_MAX;
        m->winfo[i].site_idx = UINT32_MAX;
        m->winfo[i].tuple2_ret_w = UINT32_MAX;
        m->winfo[i].tuple2_call_ret_w = UINT32_MAX;
        m->winfo[i].buf_set2d_w = UINT32_MAX;
        m->winfo[i].buf_get2d_w = UINT32_MAX;
        m->winfo[i].buf_lease_end_w = UINT32_MAX;
        m->winfo[i].is_tuple2_const_ret = 0;
        m->winfo[i].is_tuple2_unpack_ret = 0;
        m->winfo[i].buf_set2d_consumed = 0;
        m->winfo[i].buf_in_lease_win = 0;
        m->winfo[i].buf_2d_opt = 0;
        m->winfo[i].viter_role = MJ_VITER_ROLE_NONE;
        m->winfo[i].viter_id = -1;
    }
    if (nwords > 0) {
        m->winfo[0].is_leader = 1;
    }
    mark_exception_handlers(m);

    /* Determine whether this function was profiled before compilation under an
     * active warmed-up JIT.  Only then can untouched FB_COLD generic words and
     * unvisited cold basic blocks be safely pruned in favor of interpreter
     * execution + rejoin_bits.  Disable pruning once an interpret-repair
     * compile is requested so multi-arm dispatch and multi-phase functions
     * lower all reachable arms in one compile. */
    m->plan.has_profile = 0;
    if (m->exec != NULL) {
        PyInterpreterState *interp = _PyInterpreterState_GET();
        if (interp->ceval.jit_config.jit == _PyJIT_ON &&
            interp->opt_config.specialization_enabled &&
            !_PyJitPolicy_DisableColdPruning(interp, m->exec)) {
            uint16_t warmup = adaptive_counter_warmup().value_and_backoff;
            for (uint32_t w = 0; w < nwords; ) {
                uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
                if (word_has_touched_fb(m, w, warmup)) {
                    m->plan.has_profile = 1;
                    break;
                }
                w += len;
            }
        }
    }

    /* Pass 1: identify word heads, handlers, and CFG basic-block leaders. */
    for (uint32_t w = 0; w < nwords; ) {
        uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
        int h = IR_HANDLER(words[w]);
        m->winfo[w].is_head = 1;
        m->winfo[w].handler = (uint16_t)h;
        int tgt = _PyMethodJit_StaticTarget(words, w);
        if (tgt >= 0 && (uint32_t)tgt < nwords) {
            m->winfo[tgt].is_leader = 1;
            if (w + len < nwords) {
                m->winfo[w + len].is_leader = 1;
            }
        }
        if (((_PyIR_FormatOf(h)->effects & _PyIR_PUSHES_FRAME) != 0 ||
             !handler_falls_through((uint16_t)h)) &&
            w + len < nwords) {
            m->winfo[w + len].is_leader = 1;
        }
        w += len;
    }

    uint8_t word_cold_buf[128];
    uint8_t *word_cold = NULL;
    if (m->plan.has_profile && nwords > 0) {
        if (nwords <= 128) {
            memset(word_cold_buf, 0, nwords);
            word_cold = word_cold_buf;
        }
        else {
            word_cold = _PyJitZone_Alloc(&m->zone, nwords);
        }
        if (word_cold != NULL) {
            plan_mark_cold_blocks(m, word_cold);
        }
    }
    plan_try_handlers(m, word_cold);

    /* Pass 2: decide per-word lowering, gates, miss copies, and OSR sites. */
    uint32_t nlowered = 0;
    for (uint32_t w = 0; w < nwords; ) {
        uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
        int h = m->winfo[w].handler;
        int can = (word_cold != NULL && word_cold[w])
            ? 0 : _PyMethodPlan_CanLowerWord(m, w);
        m->winfo[w].lowered = (uint8_t)can;
        if (can) {
            nlowered++;
            uint8_t gate = (uint8_t)word_can_change_arm(h);
            m->winfo[w].needs_gate = gate;
            m->winfo[w].has_body_gate = gate;
            m->winfo[w].gate_word = w;
            m->winfo[w].miss_generic = plan_word_miss_generic(m, w);
            if (m->tier != MJ_TIER_BASELINE &&
                _PyMethodPlan_SpecialHandler((uint16_t)h) == MJ_SPECIAL_JUMP_WARM) {
                uint32_t jtgt = _PyIR_StaticTarget(m->words, w);
                if (jtgt <= w) {
                    for (uint32_t lw = jtgt; lw <= w; lw++) {
                        m->winfo[lw].in_loop = 1;
                    }
                }
            }
        }
        else if (w + len < nwords) {
            m->winfo[w + len].is_leader = 1;
        }
        w += len;
    }

    if (nlowered == 0) {
        return -1;
    }

    plan_fast_entry(m);
    plan_leaf_entry(m);
    plan_buffer_set2d(m);
    plan_virtual_iters(m);
    /* Assign OSR site indices after virtual-iter planning, skipping Jump.Warm
     * words inside virtual-iter loops (they use inline eval_breaker branches so
     * side exits can materialize virtual iterators before interpreter reentry).
     * Effort selection and pass gating must count total loops as
     * (m->plan.nsites + (uint32_t)m->regions.nviter_loops) so pure virtual-iterator loops
     * are never misclassified as loop-free. */
    if (m->tier != MJ_TIER_BASELINE) {
        for (uint32_t w = 0; w < nwords; w++) {
            if (!m->winfo[w].is_head || !m->winfo[w].lowered) {
                continue;
            }
            if (_PyMethodPlan_SpecialHandler(m->winfo[w].handler) != MJ_SPECIAL_JUMP_WARM) {
                continue;
            }
            int in_viter = 0;
            for (int vid = 0; vid < m->regions.nviter_loops; vid++) {
                const MJVirtualIterLoop *vl = &m->regions.viters[vid];
                if (w >= vl->for_w && w < vl->done_w) {
                    in_viter = 1;
                    break;
                }
            }
            if (!in_viter) {
                m->winfo[w].site_idx = m->plan.nsites++;
            }
        }
    }
    plan_ebb_groups(m);

    /* Allocate entry blocks ONLY for lowered EBB heads (never for interior
     * merged words, fused SetItem words, or interior lease-window words). */
    for (uint32_t w = 0; w < nwords; w++) {
        if (!m->winfo[w].is_head || !m->winfo[w].lowered ||
            m->winfo[w].ebb_head != w ||
            m->winfo[w].buf_set2d_consumed ||
            m->winfo[w].buf_in_lease_win ||
            mj_viter_role_eq(m->winfo[w].viter_role, MJ_VITER_ROLE_PROLOGUE_CONSUMED) ||
            mj_viter_role_eq(m->winfo[w].viter_role, MJ_VITER_ROLE_UNPACK_CONSUMED)) {
            continue;
        }
        JitBlockId bid = _PyMethodCfg_AddBlock(m, (int32_t)w, 0);
        if (!jit_block_is_valid(bid)) {
            return -1;
        }
        _PyMethodCfg_SetBodyGate(m, bid, m->winfo[w].has_body_gate);
        m->winfo[w].entry_block = bid.v;
    }
    return 0;
}

/* Sound forward may-be-written bitmask over local slots [0, const_first) and
 * the discard slot, used by wc_expand_retire_fixed() to skip provably-NULL
 * slots on unobserved thread-frame returns.  Safe because Return.Empty only
 * enters own.RetireFixed when !_PyFrame_IsCold(dying) (no PyFrameObject was
 * ever created, so f_locals/debugger could never have written a local slot). */
int
_PyMethodPlan_EnsureLocalMayWrite(MJMethod *m)
{
    if (m->plan.local_may_write_done != 0) {
        return m->plan.local_may_write_done > 0;
    }
    if (m->tier == MJ_TIER_BASELINE) {
        m->plan.local_may_write_done = -1;
        return 0;
    }
    if (m->exec == NULL || m->exec->const_first == 0 ||
        m->exec->const_first > 64 || m->nwords == 0) {
        m->plan.local_may_write_done = -1;
        return 0;
    }

    uint32_t nwords = m->nwords;
    const _PyIRWord *words = m->words;
    int nlocals = (int)m->exec->const_first;
    int discard = nlocals + (int)m->exec->nconst;
    uint64_t all_mask = (nlocals == 64) ? ~0ULL : ((1ULL << nlocals) - 1);

    uint64_t *in_mask = _PyJitZone_Alloc(&m->zone, (size_t)nwords * sizeof(uint64_t));
    uint8_t *in_disc = _PyJitZone_Alloc(&m->zone, (size_t)nwords);
    uint64_t *gen_mask = _PyJitZone_Alloc(&m->zone, (size_t)nwords * sizeof(uint64_t));
    uint8_t *gen_disc = _PyJitZone_Alloc(&m->zone, (size_t)nwords);
    uint8_t *reach = _PyJitZone_Alloc(&m->zone, (size_t)nwords);
    if (in_mask == NULL || in_disc == NULL || gen_mask == NULL ||
        gen_disc == NULL || reach == NULL) {
        m->plan.local_may_write_done = -1;
        return 0;
    }

    /* Entry mask: parameters plus any non-plain-local slots (cells/freevars). */
    PyCodeObject *co = m->code;
    uint64_t init_mask = 0;
    if (!(co->co_flags & CO_OPTIMIZED)) {
        init_mask = all_mask;
    }
    else {
        int nparams = co->co_argcount + co->co_kwonlyargcount +
                      ((co->co_flags & CO_VARARGS) ? 1 : 0) +
                      ((co->co_flags & CO_VARKEYWORDS) ? 1 : 0);
        for (int s = 0; s < nlocals; s++) {
            if (s < nparams || s >= co->co_nlocalsplus ||
                _PyLocals_GetKind(co->co_localspluskinds, s) != CO_FAST_LOCAL) {
                init_mask |= (1ULL << s);
            }
        }
    }
    in_mask[0] = init_mask;
    reach[0] = 1;
    for (uint32_t w = 0; w < nwords; w++) {
        if (m->winfo[w].is_exc_handler) {
            in_mask[w] = all_mask;
            in_disc[w] = 1;
            reach[w] = 1;
        }
    }

    /* Per-word written-slot summary from authoritative _PyIR_WrittenHomeMask /
     * _PyIR_HomeAccessAt metadata. */
    for (uint32_t u = 0; u < nwords; ) {
        _PyIRWord word = words[u];
        uint32_t wlen = (uint32_t)_PyIR_WordLength(word);
        int handler = m->winfo[u].handler;
        const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
        uint64_t gm = _PyIR_WrittenHomeMask(&words[u], handler, nlocals);
        uint8_t gd = (_PyIR_HomeAccessAt(&words[u], handler, discard) &
                      IR_ACCESS_WRITE) != 0 ? 1 : 0;
        int gen_h = _PyJit_GenericOf(handler);
        if ((fmt->effects & _PyIR_PUSHES_FRAME) != 0 ||
            (_PyIR_FormatOf(gen_h)->effects & _PyIR_PUSHES_FRAME) != 0) {
            gd = 1;
        }
        gen_mask[u] = gm;
        gen_disc[u] = gd;
        u += wlen;
    }

    int changed = 1;
    int iter = 0;
    while (changed && iter < 64) {
        changed = 0;
        iter++;
        for (uint32_t u = 0; u < nwords; ) {
            uint32_t wlen = (uint32_t)_PyIR_WordLength(words[u]);
            if (reach[u]) {
                const _PyIRFormat *fmt = _PyIR_FormatOf(m->winfo[u].handler);
                uint64_t om = in_mask[u] | gen_mask[u];
                uint8_t od = in_disc[u] | gen_disc[u];
                if ((fmt->normal & 1) != 0 && u + wlen < nwords) {
                    uint32_t nxt = u + wlen;
                    if (!reach[nxt] || (in_mask[nxt] | om) != in_mask[nxt] ||
                        (in_disc[nxt] | od) != in_disc[nxt]) {
                        reach[nxt] = 1;
                        in_mask[nxt] |= om;
                        in_disc[nxt] |= od;
                        changed = 1;
                    }
                }
                int tgt = _PyMethodJit_StaticTarget(words, u);
                if (tgt >= 0 && (uint32_t)tgt < nwords) {
                    uint32_t tw = (uint32_t)tgt;
                    if (!reach[tw] || (in_mask[tw] | om) != in_mask[tw] ||
                        (in_disc[tw] | od) != in_disc[tw]) {
                        reach[tw] = 1;
                        in_mask[tw] |= om;
                        in_disc[tw] |= od;
                        changed = 1;
                    }
                }
            }
            u += wlen;
        }
    }
    if (changed) {
        m->plan.local_may_write_done = -1;
        return 0;
    }
    /* Conservatively mark unreachable words as all-written. */
    for (uint32_t w = 0; w < nwords; w++) {
        if (!reach[w]) {
            in_mask[w] = all_mask;
            in_disc[w] = 1;
        }
    }
    m->plan.local_may_write = in_mask;
    m->plan.discard_may_write = in_disc;
    m->plan.local_may_write_done = 1;
    return 1;
}

const _PyCodeExec *
_PyMethodPlan_ResolveCallExec(const _PyIRWord *words, uint32_t call_w)
{
    uint32_t fb_idx = IR_D(words[call_w]);
    if (fb_idx == IR_FB_SHARED) {
        return NULL;
    }
    const _PyFbHeader *fh = _PyIR_FbEntry(words, fb_idx);
    if (fh == NULL || fh->kind != FB_CALL) {
        return NULL;
    }
    const _PyFbCall *cfb = (const _PyFbCall *)fh;
    uint32_t fver = cfb->func_version;
    if (!_PyFunction_IsVersionValid(fver)) {
        return NULL;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    const struct _func_version_cache_item *vslot =
        &interp->func_state.func_version_cache[fver % FUNC_VERSION_CACHE_SIZE];
    PyFunctionObject *live_func = vslot->func;
    const _PyCodeExec *exec = NULL;
    if (live_func != NULL && live_func->func_version == fver) {
        PyObject *co = live_func->func_code;
        exec = (co != NULL && PyCode_Check(co)) ? ((PyCodeObject *)co)->_co_exec : NULL;
    }
    else if (vslot->code != NULL && PyCode_Check(vslot->code) &&
             ((PyCodeObject *)vslot->code)->co_version == fver) {
        exec = ((PyCodeObject *)vslot->code)->_co_exec;
    }
    else {
        int h = IR_HANDLER(words[call_w]);
        if ((h == ROP_HANDLER_Call_Exact || h == ROP_HANDLER_Call_BoundExact) &&
            cfb->callee.exec != NULL &&
            _PyMethodJit_IsLiveExec(interp, cfb->callee.exec)) {
            exec = cfb->callee.exec;
        }
    }
    return mj_callee_exec_is_stable(exec) ? exec : NULL;
}

int
_PyMethodPlan_CodeCanFastEntry(const _PyCodeExec *exec)
{
    if (exec == NULL || exec->code == NULL) {
        return 0;
    }
    if (exec->jit_fast_entry != NULL) {
        return 1;
    }
    if (exec->nwords < 2 || exec->nwords > MJ_FAST_ENTRY_MAX_WORDS) {
        return 0;
    }
    unsigned int flags = (unsigned int)exec->code->co_flags;
    if (!(flags & CO_OPTIMIZED) ||
        (flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR |
                  CO_ITERABLE_COROUTINE))) {
        return 0;
    }
    return 1;
}

static int
code_may_fast_tuple2_rec(const _PyCodeExec *exec, int depth)
{
    if (exec == NULL || exec->code == NULL) {
        return 0;
    }
    if (exec->jit_fast_entry_tuple2 != NULL) {
        return 1;
    }
    if (exec->jit_fast_entry != NULL) {
        return 0;
    }
    if (!_PyMethodPlan_CodeCanFastEntry(exec) || exec->words == NULL) {
        return 0;
    }
    const _PyIRWord *words = exec->words;
    uint32_t nwords = exec->nwords;
    uint32_t prev_w = UINT32_MAX;
    for (uint32_t w = 0; w < nwords; ) {
        uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
        if (len == 0) {
            len = 1;
        }
        int h = IR_HANDLER(words[w]);
        if (h == ROP_HANDLER_Return_Empty && prev_w != UINT32_MAX) {
            int ph = IR_HANDLER(words[prev_w]);
            if (ph == ROP_HANDLER_Build_Tuple) {
                int first = 0, is_src = 0;
                int cnt = _PyIR_SpanBoundsForHandle(&words[prev_w],
                                                    ROP_HANDLER_Build_Tuple,
                                                    _PyIR_SpanHandle(0),
                                                    &first, &is_src);
                if (cnt == 2 && is_src &&
                    IR_A(words[prev_w]) == IR_A(words[w])) {
                    return 1;
                }
            }
            else if (depth < 2 &&
                     is_tuple2_tail_call_handler(ph) &&
                     IR_A(words[prev_w]) == IR_A(words[w]) &&
                     (words[w] & IR_F_LOCAL_A) == 0) {
                const _PyCodeExec *ce =
                    _PyMethodPlan_ResolveCallExec(words, prev_w);
                if (ce != NULL && ce != exec &&
                    code_may_fast_tuple2_rec(ce, depth + 1)) {
                    return 1;
                }
            }
        }
        prev_w = w;
        w += len;
    }
    return 0;
}

int
_PyMethodPlan_CodeMayFastTuple2(const _PyCodeExec *exec)
{
    return code_may_fast_tuple2_rec(exec, 0);
}

/* Classify a loop header as active unless the function has profile data and
 * every feedback site inside the loop body is still untouched FB_COLD
 * (meaning heat came only from entries, not backedge execution). */
static int
estimate_loop_is_active(const _PyCodeExec *exec, const _PyIRWord *words,
                        const _PyFbHeader *shared_fb, uint16_t warmup,
                        uint32_t w)
{
    int hdr = _PyIR_StaticTarget(words, w);
    if (hdr < 0 || (uint32_t)hdr >= w) {
        return 1;
    }
    int saw_fb = 0;
    for (uint32_t u = (uint32_t)hdr; u < w; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(words[u]);
        if (ulen == 0) {
            break;
        }
        const _PyFbHeader *ufb = _PyIR_InstrFeedback(
            exec->code, exec, &words[u]);
        if (ufb != NULL && ufb != shared_fb) {
            saw_fb = 1;
            if (ufb->state != FB_COLD || ufb->jit_missed ||
                ufb->counter.value_and_backoff != warmup)
            {
                return 1;
            }
        }
        u += ulen;
    }
    return !saw_fb;
}

/* Static expansion cost descriptors for hand-lowered special handlers
 * (_PyMethodJit_SpecialDescs[]), matching expand.c and special_*.c. */
static MJExpansionCost
mj_special_expansion_cost(MJSpecialHandler special)
{
    switch (special) {
        case MJ_SPECIAL_JUMP_WARM:
            return (MJExpansionCost){2u, 14u, 96u, 96u};
        case MJ_SPECIAL_START_FRAME:
            return (MJExpansionCost){2u, 12u, 80u, 80u};
        case MJ_SPECIAL_RESUME_POLL:
            return (MJExpansionCost){1u, 8u, 48u, 48u};
        case MJ_SPECIAL_CALL_POLY_EXACT:
            return (MJExpansionCost){10u, 90u, 480u, 560u};
        case MJ_SPECIAL_UNPACK_TUPLE:
        case MJ_SPECIAL_UNPACK_LIST:
        case MJ_SPECIAL_UNPACK_GENERIC:
            return (MJExpansionCost){2u, 18u, 96u, 128u};
        case MJ_SPECIAL_BINARY_GENERIC:
        case MJ_SPECIAL_ADD_GENERIC:
            return (MJExpansionCost){3u, 22u, 128u, 160u};
        case MJ_SPECIAL_FOR_ITER_GEN:
        case MJ_SPECIAL_SEND_GEN:
        case MJ_SPECIAL_SEND_ASYNC_GEN:
            return (MJExpansionCost){4u, 36u, 220u, 240u};
        case MJ_SPECIAL_YIELD:
            return (MJExpansionCost){4u, 64u, 400u, 240u};
        case MJ_SPECIAL_RETURN_GENERATOR:
            return (MJExpansionCost){3u, 28u, 144u, 128u};
        default:
            return (MJExpansionCost){1u, 8u, 48u, 48u};
    }
}

/* Extra CFG blocks per _PyJIT_ASPECT_INLINE_CASES op in a handler template,
 * parameterized by ROP family so container probes, iterators, calls, and
 * attribute/builder expanders price their actual inline CFG expansion without
 * duplicating op-enum dispatch lists. */
static uint16_t
mj_family_inline_cases_blocks(int handler)
{
    if (handler < ROP_FIRST_HANDLER ||
        handler >= ROP_FIRST_HANDLER + ROP_NUM_HANDLERS)
    {
        return 1u;
    }
    switch (_PyRop_Arms[handler - ROP_FIRST_HANDLER].family) {
        case ROP_FAMILY_GetItem:
        case ROP_FAMILY_SetItem:
        case ROP_FAMILY_Contains:
        case ROP_FAMILY_AddElement:
        case ROP_FAMILY_AddEntry:
        case ROP_FAMILY_TestBranch:
            return 5u;
        case ROP_FAMILY_ForIter:
        case ROP_FAMILY_IterOpen:
            return 4u;
        case ROP_FAMILY_Call:
        case ROP_FAMILY_CallKw:
        case ROP_FAMILY_CallEx:
        case ROP_FAMILY_GetMethod:
            return 1u;
        case ROP_FAMILY_GetAttr:
        case ROP_FAMILY_AttrWrite:
        case ROP_FAMILY_Build:
        case ROP_FAMILY_BuildText:
        case ROP_FAMILY_AppendText:
            return 1u;
        default:
            return 1u;
    }
}

/* Query cached template expansion cost for a ROP handler arm, falling back to
 * family-level defaults for non-template arms. */
static MJExpansionCost
mj_handler_expansion_cost(int handler, int *out_can_ebb, int *out_has_cold_exit)
{
    *out_can_ebb = 0;
    *out_has_cold_exit = 0;
    const _PyJitTpl *t = template_of(handler);
    if (t != NULL) {
        const TplPlanEntry *pe = tpl_plan_cache_get(t);
        if (pe != NULL && pe->static_ok && pe->cost.blocks > 0) {
            uint32_t blks = (uint32_t)pe->cost.blocks;
            uint32_t insns = (uint32_t)pe->cost.insns;
            if (pe->inline_cases_ops > 0) {
                uint32_t extra = (uint32_t)pe->inline_cases_ops *
                                 (uint32_t)mj_family_inline_cases_blocks(handler);
                blks += extra;
                insns += extra * 10u;
            }
            *out_can_ebb = (pe->can_fallthrough_ebb && blks == 1u);
            *out_has_cold_exit = pe->has_cold_exit;
            uint32_t hb = blks * 42u;
            uint32_t cb = blks * 48u;
            return (MJExpansionCost){
                blks > UINT16_MAX ? UINT16_MAX : (uint16_t)blks,
                insns > UINT16_MAX ? UINT16_MAX : (uint16_t)insns,
                hb > UINT16_MAX ? UINT16_MAX : (uint16_t)hb,
                cb > UINT16_MAX ? UINT16_MAX : (uint16_t)cb,
            };
        }
        if (t->nblocks > 0) {
            uint16_t nb = (uint16_t)t->nblocks;
            return (MJExpansionCost){
                nb,
                (uint16_t)(nb * 8u),
                (uint16_t)(nb * 42u),
                (uint16_t)(nb * 48u),
            };
        }
    }
    return (MJExpansionCost){2u, 12u, 84u, 96u};
}

/* Lightweight O(nwords) pre-expansion compilation cost estimate over
 * exec->words.  Combines per-template MJExpansionCost descriptors cached in
 * tpl_plan_cache[] with hand-lowered special-handler costs, EBB fusion, and
 * generic-fallback expansion so core/policy.c and jit.c's initial block-array
 * sizing match real post-expansion CFG block counts without allocating IR. */
void
_PyMethodPlan_EstimateCompile(const _PyCodeExec *exec,
                              _PyJitCompileEstimate *out)
{
    memset(out, 0, sizeof(*out));
    if (exec == NULL || exec->words == NULL || exec->nwords == 0) {
        return;
    }
    const _PyIRWord *words = exec->words;
    uint32_t nwords = exec->nwords;
    const _PyFbHeader *shared_fb = _PyIR_FbEntry(words, IR_FB_SHARED);
    uint16_t warmup = adaptive_counter_warmup().value_and_backoff;
    int has_profile = 0;
    for (uint32_t w = 0; w < nwords; ) {
        uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
        if (len == 0) {
            break;
        }
        const _PyFbHeader *fb = _PyIR_InstrFeedback(exec->code, exec, &words[w]);
        if (fb != NULL && fb != shared_fb &&
            (fb->state != FB_COLD || fb->jit_missed ||
             fb->counter.value_and_backoff != warmup))
        {
            has_profile = 1;
            break;
        }
        w += len;
    }

    uint32_t pred_blocks = 0;
    uint32_t pred_insns = 0;
    int in_ebb = 0;
    uint32_t ebb_words = 0;

    for (uint32_t w = 0; w < nwords; ) {
        uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
        if (len == 0) {
            break;
        }
        int h = IR_HANDLER(words[w]);
        const _PyFbHeader *fb = _PyIR_InstrFeedback(exec->code, exec, &words[w]);
        if (fb == shared_fb) {
            fb = NULL;
        }
        /* Match _PyMethodPlan_Build's cold-word pruning when profiled. */
        if (has_profile && fb != NULL &&
            fb->state == FB_COLD && !fb->jit_missed &&
            fb->counter.value_and_backoff == warmup)
        {
            in_ebb = 0;
            ebb_words = 0;
            w += len;
            continue;
        }

        MJSpecialHandler special = _PyMethodPlan_SpecialHandler((uint16_t)h);
        if (special != MJ_SPECIAL_NONE) {
            MJExpansionCost sc = mj_special_expansion_cost(special);
            pred_blocks += sc.blocks;
            pred_insns += sc.insns;
            in_ebb = 0;
            ebb_words = 0;

            if (special == MJ_SPECIAL_JUMP_WARM) {
                if (out->loop_headers < UINT16_MAX) {
                    out->loop_headers++;
                }
                int loop_active = !has_profile ||
                    estimate_loop_is_active(exec, words, shared_fb, warmup, w);
                if (loop_active && out->active_loop_headers < UINT16_MAX) {
                    out->active_loop_headers++;
                }
            }
            else if (special == MJ_SPECIAL_CALL_POLY_EXACT) {
                if (out->call_sites < UINT16_MAX) {
                    out->call_sites++;
                }
            }
        }
        else if (h == ROP_HANDLER_Jump_Poll) {
            pred_blocks += 3u;
            pred_insns += 16u;
            in_ebb = 0;
            ebb_words = 0;
            if (out->loop_headers < UINT16_MAX) {
                out->loop_headers++;
            }
            int loop_active = !has_profile ||
                estimate_loop_is_active(exec, words, shared_fb, warmup, w);
            if (loop_active && out->active_loop_headers < UINT16_MAX) {
                out->active_loop_headers++;
            }
        }
        else {
            int can_ebb = 0;
            int has_cold_exit = 0;
            MJExpansionCost hc = mj_handler_expansion_cost(h, &can_ebb,
                                                           &has_cold_exit);
            uint32_t added_blocks = hc.blocks;
            if (can_ebb && in_ebb && ebb_words < MJ_MAX_EBB_WORDS) {
                /* Straight-line single-block word merges into current EBB. */
                added_blocks = 0u;
                ebb_words++;
            }
            else if (can_ebb) {
                in_ebb = 1;
                ebb_words = 1;
            }
            else {
                in_ebb = 0;
                ebb_words = 0;
            }
            /* Account for a cold miss/raise stub on non-EBB guarded words;
             * straight-line EBB words share/fold their guard exits. */
            if (!can_ebb && (fb != NULL || has_cold_exit)) {
                added_blocks += 1u;
            }
            pred_blocks += added_blocks;
            pred_insns += hc.insns;

            if (h >= ROP_FIRST_HANDLER &&
                h < ROP_FIRST_HANDLER + ROP_NUM_HANDLERS)
            {
                int family = _PyRop_Arms[h - ROP_FIRST_HANDLER].family;
                if (family == ROP_FAMILY_Call ||
                    family == ROP_FAMILY_CallKw ||
                    family == ROP_FAMILY_CallEx)
                {
                    if (out->call_sites < UINT16_MAX) {
                        out->call_sites++;
                    }
                }
            }
        }

        if (fb != NULL) {
            if (fb->jit_missed) {
                if (out->generic_fallbacks < UINT16_MAX) {
                    out->generic_fallbacks++;
                }
                int g = _PyJit_GenericOf(h);
                int g_ebb = 0;
                int g_cold = 0;
                MJExpansionCost gc = (g != h)
                    ? mj_handler_expansion_cost(g, &g_ebb, &g_cold)
                    : (MJExpansionCost){2u, 16u, 0u, 96u};
                pred_blocks += gc.blocks;
                pred_insns += gc.insns;
            }
            if (fb->state == FB_POLY) {
                if (out->unstable_sites < UINT16_MAX) {
                    out->unstable_sites++;
                }
                pred_blocks += 2u;
                pred_insns += 16u;
            }
            else if (fb->state == FB_MEGA) {
                if (out->unstable_sites < UINT16_MAX) {
                    out->unstable_sites++;
                }
                if (out->generic_fallbacks < UINT16_MAX) {
                    out->generic_fallbacks++;
                }
                pred_blocks += 1u;
                pred_insns += 10u;
            }
        }
        w += len;
    }

    /* Apply EBB/exit-dedup calibration factor (~0.75x) matching measured
     * post-expansion block counts across general Python workloads. */
    pred_blocks = (pred_blocks * 3u + 2u) / 4u;
    if (pred_blocks == 0) {
        pred_blocks = 1u;
    }
    out->predicted_blocks = pred_blocks;
    out->predicted_insns = pred_insns;
    out->predicted_hot_bytes = pred_blocks * 42u;
    out->predicted_cold_bytes = pred_blocks * 48u;
}

#endif  /* _PY_JIT_SUPPORTED */
