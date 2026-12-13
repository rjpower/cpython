/* Virtual-frame slot model, lazy materialization, and template word expansion
 * for the method-JIT small-callee inliner (Python/method_inline_vframe.c).
 *
 * Companion files sharing Python/method_inline_internal.h:
 *   - Python/method_inline_plan.c (profitability, admissibility, CFG analysis)
 *   - Python/method_inline_call.c (call-arm guards, commit, entry points) */

#include "Python.h"
#include "pycore_attr_recipe.h"
#include "pycore_code.h"
#include "pycore_frame.h"
#include "pycore_function.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_rop_metadata.h"
#include "jit_ir.h"
#include "jit_method.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "jit_template.h"
#include "inline.h"

/* ---- Virtual-frame slot accessors & materialization blocks ------------- */

_PyJitRef
_PyMethodInline_GetCalleeFunc(MJInlineCtx *ic, MJBlockEmit *be)
{
    if (ic->callee_func != _PyJIT_NO_REF) {
        return ic->callee_func;
    }
    assert(ic->func_tpl_slot >= 0);
    _PyJitRef raw = _PyMethodJit_BeLoadTpl(be, (uint16_t)ic->func_tpl_slot, _PyJIT_REP_WORD);
    ic->callee_func = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                               _PyJIT_REP_PTR, raw);
    return ic->callee_func;
}

_PyJitRef
_PyMethodInline_ReadVSlot(MJInlineCtx *ic, MJBlockEmit *be, int slot)
{
    const _PyCodeExec *exec = ic->plan->exec;
    if (exec->const_image != NULL &&
        slot >= (int)exec->const_first &&
        slot < (int)(exec->const_first + exec->nconst)) {
        PyValueBorrow cv = exec->const_image[slot - exec->const_first];
        if (PyValue_IsNull(cv) || PyValue_IsInline(cv) ||
            (PyValue_IsObject(cv) && !_PyValue_PointerOwnsCount(cv))) {
            return _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(cv));
        }
        _PyJitRef fn = _PyMethodInline_GetCalleeFunc(ic, be);
        _PyJitRef code = _PyMethodJit_BeLoadFieldCached(
            be, fn, _PyJIT_FIELD_Function_code, _PyJIT_REP_PTR, -1);
        _PyJitRef cexec = _PyMethodJit_BeLoadAtOff(
            be, code, (int64_t)offsetof(PyCodeObject, _co_exec), _PyJIT_REP_PTR);
        _PyJitRef cimg = _PyMethodJit_BeLoadAtOff(
            be, cexec, (int64_t)offsetof(_PyCodeExec, const_image), _PyJIT_REP_PTR);
        int64_t off = (int64_t)(slot - (int)exec->const_first) * (int64_t)sizeof(PyValueBorrow);
        return _PyMethodJit_BeLoadAtOff(be, cimg, off, _PyJIT_REP_WORD);
    }
    if (slot < 0 || slot >= (int)ic->plan->nslots) {
        ic->m->failed = 1;
        return _PyJIT_NO_REF;
    }
    if (ic->vslot[slot] != _PyJIT_NO_REF) {
        return ic->vslot[slot];
    }
    if (ic->vslot_tpl[slot] >= 0) {
        _PyJitRef r = _PyMethodJit_BeLoadTpl(be, (uint16_t)ic->vslot_tpl[slot], _PyJIT_REP_WORD);
        ic->vslot[slot] = r;
        return r;
    }
    return _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
}

void
_PyMethodInline_WriteVSlot(MJInlineCtx *ic, MJBlockEmit *be, int slot, _PyJitRef val)
{
    if (slot < 0 || slot >= (int)ic->plan->nslots) {
        return;
    }
    assert(!ic->borrowing_locked || slot >= 32 ||
           !(ic->borrowed_param_mask & (1u << slot)));
    ic->plan->vslot_touched[slot] = 1;
    ic->vslot[slot] = val;
    if (ic->vslot_tpl[slot] >= 0) {
        _PyMethodJit_BeStoreTpl(be, (uint16_t)ic->vslot_tpl[slot], val);
    }
}

/* Create a cold MJ_TERM_MATERIALIZE block for callee word cw. */
int32_t
_PyMethodInline_NewMatBlock(MJInlineCtx *ic, uint32_t cw, uint32_t raise_entry,
                            uint8_t extra_flags)
{
    MJMethod *m = ic->m;
    MJMatDesc *md = _PyJitZone_Alloc(&m->zone, sizeof(*md));
    if (md == NULL) {
        m->failed = 1;
        return -1;
    }
    if (ic->outer_ic != NULL) {
        MJInlineCtx *outer = ic->outer_ic;
        MJMatChain *ch = PyMem_RawCalloc(1, sizeof(*ch));
        if (ch == NULL) {
            m->failed = 1;
            return -1;
        }
        assert(ic->vframe_tpl_base >= outer->vframe_tpl_base + 2u + outer->plan->nslots);
        ch->next = m->mat_chains;
        m->mat_chains = ch;
        ch->outer_exec = outer->plan->exec;
        ch->inner_exec = ic->plan->exec;
        ch->outer_call_w = outer->root_call_w;
        ch->outer_ret_w = outer->root_ret_w;
        ch->outer_return_slot = outer->root_dst_slot;
        ch->outer_flags = outer->mat_base_flags;
        ch->inner_flags = ic->mat_base_flags;
        ch->inner_call_w = ic->outer_call_w;
        ch->inner_ret_w = ic->outer_ret_w;
        ch->inner_return_slot = ic->outer_dst_slot;
        ch->inner_vframe_off = (uint16_t)(ic->vframe_tpl_base - outer->vframe_tpl_base);

        md->callee_exec = (const _PyCodeExec *)(const void *)ch;
        md->call_w = outer->root_call_w;
        md->ret_w = outer->root_ret_w;
        md->resume_cw = cw;
        md->raise_entry = raise_entry;
        md->return_slot = outer->root_dst_slot;
        md->nslots = ic->plan->nslots;
        md->tpl_base = outer->vframe_tpl_base;
        md->tpl_count = (uint16_t)(ch->inner_vframe_off + 2u + ic->plan->nslots);
        md->flags = (uint8_t)(MJ_MAT_F_CHAIN | extra_flags | MJ_MAT_F_DRAIN);
    }
    else {
        md->callee_exec = ic->plan->exec;
        md->call_w = ic->root_call_w;
        md->ret_w = ic->root_ret_w;
        md->resume_cw = cw;
        md->raise_entry = raise_entry;
        md->return_slot = ic->root_dst_slot;
        md->nslots = ic->plan->nslots;
        md->tpl_base = ic->vframe_tpl_base;
        md->tpl_count = (uint16_t)(2u + ic->plan->nslots);
        md->flags = (uint8_t)(ic->mat_base_flags | extra_flags | MJ_MAT_F_DRAIN);
    }

    int32_t bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (bid < 0) {
        return -1;
    }
    const MJInlineCtx *borrow_ic = (ic->outer_ic != NULL) ? ic->outer_ic : ic;
    uint32_t bmask = borrow_ic->borrowed_param_mask;
    if (bmask != 0) {
        MJBlockEmit mbe;
        _PyMethodJit_BeInit(&mbe, m, bid, ic->root_call_w, MJ_FRAME_LIVE, NULL);
        for (uint32_t rest = bmask; rest; rest &= rest - 1) {
            int s = __builtin_ctz(rest);
            int16_t tsl = borrow_ic->vslot_tpl[s];
            assert(tsl >= 0);
            _PyJitRef bv = _PyMethodJit_BeLoadTpl(&mbe, (uint16_t)tsl, _PyJIT_REP_WORD);
            _PyJitRef dv = _PyMethodJit_BeDup(&mbe, bv);
            _PyMethodJit_BeStoreTpl(&mbe, (uint16_t)tsl, dv);
        }
        if (m->failed) {
            return -1;
        }
    }
    m->blocks[bid].term = MJ_TERM_MATERIALIZE;
    m->blocks[bid].u.materialize.desc = md;
    return bid;
}

int32_t
_PyMethodInline_GetMatResume(MJInlineCtx *ic, uint32_t cw, int is_miss)
{
    int32_t *slot = is_miss ? &ic->mat_miss_bid[cw] : &ic->mat_resume_bid[cw];
    if (*slot >= 0) {
        return *slot;
    }
    uint8_t fl = 0;
    if (is_miss) {
        int h = IR_HANDLER(ic->plan->exec->words[cw]);
        if (_PyJit_GenericOf(h) != h) {
            fl = MJ_MAT_F_MISS;
        }
    }
    *slot = _PyMethodInline_NewMatBlock(ic, cw, 0, fl);
    return *slot;
}

/* ---- Single-word template expander inside virtual frame ---------------- */

typedef struct {
    uint16_t field[MAX_RECIPE_FIELDS];
    _PyJitRef ref[MAX_RECIPE_FIELDS];
    int16_t tpl_slot[MAX_RECIPE_FIELDS];
    uint8_t rep[MAX_RECIPE_FIELDS];
    uint8_t flushed;
    int n;
} InlRecipe;

typedef struct {
    MJInlineCtx *ic;
    uint32_t cw;
    uint32_t wlen;
    const _PyTraceTpl *tpl;
    const _PyFbHeader *fb;
    int64_t consts[_PyTRACE_TPL_NCONSTS];
    uint64_t opd[_PyTRACE_TPL_MAX_OPERANDS];
    uint8_t opd_local[_PyTRACE_TPL_MAX_OPERANDS];
    _PyJitRef cur_val[_PyTRACE_TPL_MAX_VALUES];
    int16_t val_tpl[_PyTRACE_TPL_MAX_VALUES];
    uint8_t val_rep[_PyTRACE_TPL_MAX_VALUES];
    int8_t val_recipe[_PyTRACE_TPL_MAX_VALUES];
    uint8_t tb_pure_miss[MJ_INLINE_MAX_TPL_BLOCKS];
    uint8_t did_close;
    InlRecipe recipes[MAX_RECIPES];
    int nrecipes;
    int16_t items_old_slot[MAX_PENDING];
    int nitems_old;
} InlWordCtx;

/* Stateless vslot load for secondary/fallback blocks (never touches ic->vslot[]
 * or ic->callee_func SSA caches belonging to the hot block). */
_PyJitRef
_PyMethodInline_LoadVSlotFresh(const MJInlineCtx *ic, MJBlockEmit *be, int slot)
{
    const _PyCodeExec *exec = ic->plan->exec;
    if (exec->const_image != NULL &&
        slot >= (int)exec->const_first &&
        slot < (int)(exec->const_first + exec->nconst)) {
        PyValueBorrow cv = exec->const_image[slot - exec->const_first];
        if (PyValue_IsNull(cv) || PyValue_IsInline(cv) ||
            (PyValue_IsObject(cv) && !_PyValue_PointerOwnsCount(cv))) {
            return _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(cv));
        }
        assert(ic->func_tpl_slot >= 0);
        _PyJitRef raw = _PyMethodJit_BeLoadTpl(be, (uint16_t)ic->func_tpl_slot, _PyJIT_REP_WORD);
        _PyJitRef fn = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                                _PyJIT_REP_PTR, raw);
        _PyJitRef code = _PyMethodJit_BeLoadFieldCached(
            be, fn, _PyJIT_FIELD_Function_code, _PyJIT_REP_PTR, -1);
        _PyJitRef cexec = _PyMethodJit_BeLoadAtOff(
            be, code, (int64_t)offsetof(PyCodeObject, _co_exec), _PyJIT_REP_PTR);
        _PyJitRef cimg = _PyMethodJit_BeLoadAtOff(
            be, cexec, (int64_t)offsetof(_PyCodeExec, const_image), _PyJIT_REP_PTR);
        int64_t off = (int64_t)(slot - (int)exec->const_first) * (int64_t)sizeof(PyValueBorrow);
        return _PyMethodJit_BeLoadAtOff(be, cimg, off, _PyJIT_REP_WORD);
    }
    if (slot < 0 || slot >= (int)ic->plan->nslots) {
        ic->m->failed = 1;
        return _PyJIT_NO_REF;
    }
    if (ic->vslot_tpl[slot] >= 0) {
        return _PyMethodJit_BeLoadTpl(be, (uint16_t)ic->vslot_tpl[slot], _PyJIT_REP_WORD);
    }
    return _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
}

int
_PyMethodInline_ConstWord(const MJInlineCtx *ic, int slot, int64_t *out_word)
{
    const _PyCodeExec *exec = ic->plan->exec;
    if (exec->const_image != NULL &&
        slot >= (int)exec->const_first &&
        slot < (int)(exec->const_first + exec->nconst)) {
        *out_word = (int64_t)_PyValue_Word(exec->const_image[slot - exec->const_first]);
        return 1;
    }
    return 0;
}

static inline MJInlineSite
iwc_site(const InlWordCtx *iwc)
{
    const MJInlineCtx *ic = iwc->ic;
    return (MJInlineSite){
        .m = ic->m,
        .words = ic->plan->exec->words,
        .word_idx = iwc->cw,
        .py_word = ic->root_call_w,
        .handler = ic->plan->eff_handler[iwc->cw],
        .ic = ic,
    };
}

static inline int
inl_span_slot(const InlWordCtx *iwc, int i, int j)
{
    return tpl_span_slot(iwc->tpl, iwc->opd,
                         &iwc->ic->plan->exec->words[iwc->cw], i, j);
}

static _PyJitRef
iwc_arg_ref(InlWordCtx *iwc, MJBlockEmit *be, const _PyTraceTplArg *a, uint8_t rep)
{
    switch (a->kind) {
        case _PyTRACE_TPLARG_VALUE:
            if (iwc->val_recipe[a->index] >= 0) {
                return (_PyJitRef)(MJ_INLINE_REF_RECIPE + (uint32_t)iwc->val_recipe[a->index]);
            }
            if (iwc->cur_val[a->index] == _PyJIT_NO_REF && iwc->val_tpl[a->index] >= 0) {
                uint8_t vr = iwc->val_rep[a->index];
                iwc->cur_val[a->index] = _PyMethodJit_BeLoadTpl(
                    be, (uint16_t)iwc->val_tpl[a->index],
                    vr == _PyJIT_REP_NONE ? _PyJIT_REP_WORD : vr);
            }
            return iwc->cur_val[a->index];
        case _PyTRACE_TPLARG_CONST:
            return _PyMethodJit_BeConst(be, rep == _PyJIT_REP_NONE ? _PyJIT_REP_I64 : rep,
                                        iwc->consts[a->index]);
        case _PyTRACE_TPLARG_IMM:
            return _PyMethodJit_BeConst(be, rep == _PyJIT_REP_NONE ? _PyJIT_REP_I64 : rep,
                                        (int64_t)iwc->opd[a->index]);
        case _PyTRACE_TPLARG_THREAD:
            return _PyMethodJit_BeThread(be);
        case _PyTRACE_TPLARG_FRAME:
            return (_PyJitRef)MJ_INLINE_REF_VFRAME;
        case _PyTRACE_TPLARG_NULL:
            return _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
        case _PyTRACE_TPLARG_NAME: {
            PyObject *co_names = iwc->ic->plan->code->co_names;
            if (co_names != NULL && PyTuple_Check(co_names) &&
                iwc->opd[a->index] < (uint64_t)PyTuple_GET_SIZE(co_names)) {
                PyValueBorrow nv = PyTuple_GET_VALUE(co_names, (Py_ssize_t)iwc->opd[a->index]);
                if (PyValue_IsObject(nv) && !_PyValue_PointerOwnsCount(nv)) {
                    return _PyMethodJit_BeConst(
                        be, _PyJIT_REP_PTR,
                        (int64_t)(uintptr_t)PyValue_AsKnownObjectBorrow(nv));
                }
            }
            _PyJitRef fn = _PyMethodInline_GetCalleeFunc(iwc->ic, be);
            _PyJitRef code = _PyMethodJit_BeLoadFieldCached(
                be, fn, _PyJIT_FIELD_Function_code, _PyJIT_REP_PTR, -1);
            _PyJitRef names = _PyMethodJit_BeLoadAtOff(
                be, code, (int64_t)offsetof(PyCodeObject, co_names), _PyJIT_REP_PTR);
            _PyJitRef item_w = _PyMethodJit_BeLoadFieldCached(
                be, names, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD,
                (int64_t)iwc->opd[a->index]);
            return _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, item_w);
        }
        default:
            iwc->ic->m->failed = 1;
            return _PyJIT_NO_REF;
    }
}

static void
iwc_bind_edge(InlWordCtx *iwc, MJBlockEmit *be, int edge_idx, _PyJitRef payload_ref)
{
    const _PyTraceTpl *t = iwc->tpl;
    const _PyTraceTplEdge *e = TPL_EDGE(t, edge_idx);
    const _PyTraceTplBlock *tb = TPL_BLOCK(t, e->block);
    int npayload = tb->nparams - e->nargs;
    _PyJitRef vals[_PyTRACE_TPL_MAX_VALUES];
    int8_t rec[_PyTRACE_TPL_MAX_VALUES];
    for (int i = 0; i < e->nargs; i++) {
        uint16_t pv = TPL_PARAM(t, tb, npayload + i);
        const _PyTraceTplArg *ea = TPL_EDGE_ARG(t, e, i);
        if (ea->kind == _PyTRACE_TPLARG_VALUE && iwc->val_recipe[ea->index] >= 0) {
            rec[i] = iwc->val_recipe[ea->index];
            vals[i] = _PyJIT_NO_REF;
        }
        else {
            rec[i] = -1;
            vals[i] = iwc_arg_ref(iwc, be, ea, _PyTRACE_TPLV_REP(TPL_VALUE(t, pv)));
        }
    }
    if (npayload >= 1 && payload_ref != _PyJIT_NO_REF) {
        uint16_t pv0 = TPL_PARAM(t, tb, 0);
        iwc->val_recipe[pv0] = -1;
        iwc->cur_val[pv0] = payload_ref;
    }
    for (int i = 0; i < e->nargs; i++) {
        uint16_t pv = TPL_PARAM(t, tb, npayload + i);
        if (rec[i] >= 0) {
            iwc->val_recipe[pv] = rec[i];
            iwc->cur_val[pv] = _PyJIT_NO_REF;
        }
        else {
            iwc->val_recipe[pv] = -1;
            iwc->cur_val[pv] = vals[i];
        }
    }
}

static void
iwc_spill_live_vals(InlWordCtx *iwc, MJBlockEmit *be)
{
    const _PyTraceTpl *t = iwc->tpl;
    for (int v = 0; v < t->nvalues; v++) {
        if (iwc->cur_val[v] != _PyJIT_NO_REF && iwc->val_recipe[v] < 0) {
            if (iwc->val_tpl[v] < 0) {
                iwc->val_tpl[v] = inl_alloc_tpl(iwc->ic);
            }
            _PyMethodJit_BeStoreTpl(be, (uint16_t)iwc->val_tpl[v], iwc->cur_val[v]);
        }
    }
    for (int ri = 0; ri < iwc->nrecipes; ri++) {
        InlRecipe *rec = &iwc->recipes[ri];
        if (!rec->flushed) {
            for (int fi = 0; fi < rec->n; fi++) {
                rec->tpl_slot[fi] = inl_alloc_tpl(iwc->ic);
                _PyMethodJit_BeStoreTpl(be, (uint16_t)rec->tpl_slot[fi], rec->ref[fi]);
            }
            rec->flushed = 1;
        }
    }
}

/* Spill live template values and recipes across an MJBlock split (MJ_TERM_CASES). */
static void
iwc_spill_for_split(InlWordCtx *iwc, MJBlockEmit *be, int edge_idx,
                    int16_t *out_payload_slot)
{
    const _PyTraceTpl *t = iwc->tpl;
    const _PyTraceTplEdge *e = TPL_EDGE(t, edge_idx);
    const _PyTraceTplBlock *tb = TPL_BLOCK(t, e->block);
    int npayload = tb->nparams - e->nargs;

    iwc_spill_live_vals(iwc, be);
    for (int i = 0; i < e->nargs; i++) {
        uint16_t pv = TPL_PARAM(t, tb, npayload + i);
        const _PyTraceTplArg *ea = TPL_EDGE_ARG(t, e, i);
        if (ea->kind == _PyTRACE_TPLARG_VALUE && iwc->val_recipe[ea->index] >= 0) {
            iwc->val_recipe[pv] = iwc->val_recipe[ea->index];
        }
        else {
            _PyJitRef v = iwc_arg_ref(iwc, be, ea, _PyTRACE_TPLV_REP(TPL_VALUE(t, pv)));
            if (iwc->val_tpl[pv] < 0) {
                iwc->val_tpl[pv] = inl_alloc_tpl(iwc->ic);
            }
            _PyMethodJit_BeStoreTpl(be, (uint16_t)iwc->val_tpl[pv], v);
            iwc->val_recipe[pv] = -1;
        }
    }
    *out_payload_slot = -1;
    if (npayload >= 1) {
        uint16_t pv0 = TPL_PARAM(t, tb, 0);
        if (iwc->val_tpl[pv0] < 0) {
            iwc->val_tpl[pv0] = inl_alloc_tpl(iwc->ic);
        }
        iwc->val_recipe[pv0] = -1;
        *out_payload_slot = iwc->val_tpl[pv0];
    }
}

static void
iwc_reset_block_refs(InlWordCtx *iwc)
{
    for (int v = 0; v < iwc->tpl->nvalues; v++) {
        iwc->cur_val[v] = _PyJIT_NO_REF;
    }
    inl_invalidate_ssa_cache(iwc->ic);
}

static int
iwc_expand_poly(InlWordCtx *iwc, MJBlockEmit *be, const _PyTraceTplOp *op,
                int32_t bail_bid, int *out_next_bi)
{
    _PyFbPolySnap ps;
    _PyFbPolyKind pkind = _PyJitOp_PolyKind(op->op);
    if (pkind == _PyFB_POLY_NONE ||
        !_PyFbPoly_SnapshotFromWords(iwc->ic->plan->exec->words, iwc->fb, pkind,
                                     _PyFB_POLY_SNAP_CHECK_PAYLOAD, &ps) ||
        iwc->nrecipes >= MAX_RECIPES) {
        iwc->ic->m->failed = 1;
        return -1;
    }
    const _PyTraceTplEdge *e0 = TPL_EDGE(iwc->tpl, op->aux + 0);
    _PyJitRef o_ref = iwc_arg_ref(iwc, be, TPL_ARG(iwc->tpl, op, 2), _PyJIT_REP_PTR);
    if (iwc->ic->m->failed) {
        return -1;
    }
    int ridx = iwc->nrecipes++;
    InlRecipe *rec = &iwc->recipes[ridx];
    rec->n = 0;
    rec->flushed = 0;
    if (_PyMethodJit_BeEmitPolySnapProbe(be, o_ref, pkind, &ps, bail_bid,
                                         rec->field, rec->ref, rec->rep,
                                         &rec->n) < 0) {
        return -1;
    }
    const _PyTraceTplBlock *tb = TPL_BLOCK(iwc->tpl, e0->block);
    if (tb->nparams >= 1) {
        uint16_t pv0 = TPL_PARAM(iwc->tpl, tb, 0);
        iwc->val_recipe[pv0] = (int8_t)ridx;
        iwc->cur_val[pv0] = _PyJIT_NO_REF;
    }
    *out_next_bi = e0->block;
    return iwc->ic->m->failed ? -1 : 0;
}

static void
iwc_init(InlWordCtx *iwc, MJInlineCtx *ic, uint32_t cw, int eff_h)
{
    const MJInlinePlan *plan = ic->plan;
    iwc->ic = ic;
    iwc->cw = cw;
    iwc->wlen = plan->wlen[cw];
    iwc->tpl = template_of(eff_h);
    iwc->fb = NULL;
    iwc->did_close = 0;
    iwc->nrecipes = 0;
    iwc->nitems_old = 0;
    tpl_init_consts(iwc->consts);

    const _PyTraceTpl *t = iwc->tpl;
    const _PyIRWord *wp = &plan->exec->words[cw];
    for (int i = 0; i < t->noperands; i++) {
        const _PyTraceTplOperand *o = TPL_OPERAND(t, i);
        if (o->kind == _PyTRACE_TPLOPD_CALL_HOME) {
            iwc->opd[i] = (uint64_t)_PyIR_CallOperand(
                wp, _PyIR_CallHasSelf(wp[0]) + (int)o->offset - 1);
            iwc->opd_local[i] = 0;
            continue;
        }
        uint64_t v = field_bits(wp, o->offset, o->bits);
        iwc->opd_local[i] = 0;
        switch (o->kind) {
            case _PyTRACE_TPLOPD_HOME:
                iwc->opd[i] = v + o->part;
                iwc->opd_local[i] = (uint8_t)(
                    o->local == 1 || (o->local == 0 && ((wp[0] >> o->flag) & 1)));
                break;
            case _PyTRACE_TPLOPD_TARGET: {
                int64_t d = Py_ARITHMETIC_RIGHT_SHIFT(
                    int64_t, (int64_t)(v << (64 - o->bits)), 64 - o->bits);
                iwc->opd[i] = (uint64_t)((int64_t)cw + 1 + d);
                break;
            }
            case _PyTRACE_TPLOPD_FB:
                iwc->opd[i] = v;
                iwc->fb = _PyIR_FbEntry(plan->exec->words, (uint32_t)v);
                break;
            default:
                iwc->opd[i] = v;
                break;
        }
    }
    for (int v = 0; v < t->nvalues; v++) {
        iwc->cur_val[v] = _PyJIT_NO_REF;
        iwc->val_tpl[v] = -1;
        iwc->val_rep[v] = _PyTRACE_TPLV_REP(TPL_VALUE(t, v));
        iwc->val_recipe[v] = -1;
    }
    _PyMethodJit_ComputePureMiss(t, iwc->consts, iwc->tb_pure_miss, !plan->use_owned);
}

static _PyJitRef
iwc_struct_arg(InlWordCtx *iwc, MJBlockEmit *be, const _PyTraceTplArg *a, uint16_t size)
{
    if (a->kind == _PyTRACE_TPLARG_VALUE && iwc->val_recipe[a->index] >= 0) {
        const InlRecipe *rec = &iwc->recipes[iwc->val_recipe[a->index]];
        _PyJitRef slot = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_trace_Slot, _PyJIT_REP_PTR, 0, (int64_t)size, NULL, 0);
        for (int i = 0; i < rec->n; i++) {
            _PyJitRef v = rec->flushed
                ? _PyMethodJit_BeLoadTpl(be, (uint16_t)rec->tpl_slot[i], rec->rep[i])
                : rec->ref[i];
            _PyMethodJit_BeInitField(be, slot, rec->field[i], -1, v);
        }
        return slot;
    }
    return iwc_arg_ref(iwc, be, a, _PyJIT_REP_PTR);
}

static inline int
inl_close_may_finalize(MJBlockEmit *be, _PyJitRef v)
{
    if (be->ebb != NULL &&
        (_PyMethodJit_EbbFlags(be->ebb, v) &
         (MJ_FACT_UNCOUNTED | MJ_FACT_INT | MJ_FACT_FLOAT)) != 0) {
        return 0;
    }
    const _PyJitIR *ir = inl_block(be)->ir;
    if (v < ir->nins && ir->ins[v].op == _PyJIT_OP_trace_Const &&
        ir->ins[v].imm == 0) {
        return 0;
    }
    return 1;
}

static inline int
inl_word_needs_vframe_drain(uint16_t eh)
{
    if (eh < ROP_FIRST_HANDLER || eh - ROP_FIRST_HANDLER >= ROP_NUM_ARMS) {
        return 0;
    }
    int fam = _PyRop_Arms[eh - ROP_FIRST_HANDLER].family;
    return fam == ROP_FAMILY_AttrWrite ||
           fam == ROP_FAMILY_SetItem ||
           fam == ROP_FAMILY_DelItem ||
           fam == ROP_FAMILY_SliceWrite ||
           fam == ROP_FAMILY_LocalDelete ||
           fam == ROP_FAMILY_CellStore ||
           fam == ROP_FAMILY_CellDelete;
}

static int
inl_emit_vframe_drain_guard(MJInlineCtx *ic, MJBlockEmit *be, uint32_t next_cw)
{
    if (next_cw >= ic->plan->exec->nwords) {
        return 0;
    }
    int32_t drain_bid = _PyMethodInline_GetMatResume(ic, next_cw, 0);
    if (drain_bid < 0) {
        return -1;
    }
    _PyJitRef tstate = _PyMethodJit_BeThread(be);
    _PyJitRef brk = _PyMethodJit_BeLoadFieldCached(
        be, tstate, _PyJIT_FIELD_Thread_eval_breaker, _PyJIT_REP_I64, -1);
    _PyJitRef bits = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, brk,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                             (int64_t)_PY_FINALIZERS_PENDING_BIT));
    _PyJitRef eq0 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, bits,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    return _PyMethodJit_BeEmitGuard(be, eq0, drain_bid);
}

static int
iwc_expand_op_ins(InlWordCtx *iwc, MJBlockEmit *be, const _PyTraceTplOp *op,
                  const _PyTraceTplOp *next_op, int32_t bail_miss)
{
    MJInlineCtx *ic = iwc->ic;
    const _PyTraceTpl *t = iwc->tpl;
    int owned = ic->plan->use_owned;

    if (op->op == _PyJIT_OP_own_Dup) {
        _PyJitRef v = iwc_arg_ref(iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_WORD);
        if (owned) {
            v = _PyMethodJit_BeDup(be, v);
        }
        if (op->dst != _PyTRACE_TPL_NO_VALUE) {
            iwc->cur_val[op->dst] = v;
            iwc->val_recipe[op->dst] = -1;
        }
        return ic->m->failed ? -1 : 0;
    }
    if (op->op == _PyJIT_OP_own_Close) {
        if (owned) {
            _PyJitRef v = iwc_arg_ref(iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_WORD);
            if (inl_close_may_finalize(be, v)) {
                iwc->did_close = 1;
            }
            _PyMethodJit_BeCloseEx(be, v, 1);
        }
        return ic->m->failed ? -1 : 0;
    }
    MJInlCallQueryKind cq = owned ? inl_call_query_kind(op->op) : INL_CALL_Q_NONE;
    if (cq != INL_CALL_Q_NONE) {
        const _PyIRWord *wp = &ic->plan->exec->words[iwc->cw];
        _PyJitRef r = _PyJIT_NO_REF;
        switch (cq) {
            case INL_CALL_Q_HAS_SELF:
                r = _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, _PyIR_CallHasSelf(wp[0]));
                break;
            case INL_CALL_Q_OPERANDS:
                r = _PyMethodJit_BeConst(be, _PyJIT_REP_SIZE, (int64_t)IR_C(wp[0]));
                break;
            case INL_CALL_Q_SELF_OPD:
                r = _PyMethodInline_ReadVSlot(ic, be, _PyIR_CallOperand(wp, 0));
                break;
            default: {
                int64_t cidx = 0;
                (void)inl_tpl_arg_static_int(iwc->opd, iwc->consts, TPL_ARG(t, op, 2), &cidx);
                r = _PyMethodInline_ReadVSlot(ic, be, _PyIR_CallOperand(wp, (int)cidx));
                break;
            }
        }
        if (op->dst != _PyTRACE_TPL_NO_VALUE) {
            iwc->cur_val[op->dst] = r;
            iwc->val_recipe[op->dst] = -1;
        }
        return ic->m->failed ? -1 : 0;
    }
    if (op->op == _PyJIT_OP_obj_LoadField && op->nargs >= 1 &&
        TPL_ARG(t, op, 0)->kind == _PyTRACE_TPLARG_FRAME) {
        const _PyJitFieldInfo *fi = &_PyJit_Fields[op->aux];
        _PyJitRef fn = _PyMethodInline_GetCalleeFunc(ic, be);
        _PyJitRef r = _PyJIT_NO_REF;
        if (fi->derive == _PyJIT_DERIVE_FUNCTION) {
            r = fn;
        }
        else if (fi->derive == _PyJIT_DERIVE_VIA) {
            r = _PyMethodJit_BeLoadFieldCached(be, fn, fi->derive_via, fi->rep, -1);
        }
        else if (fi->derive == _PyJIT_DERIVE_CODE) {
            r = _PyMethodJit_BeLoadFieldCached(be, fn, _PyJIT_FIELD_Function_code, fi->rep, -1);
        }
        else {
            ic->m->failed = 1;
            return -1;
        }
        if (op->dst != _PyTRACE_TPL_NO_VALUE) {
            iwc->cur_val[op->dst] = r;
            iwc->val_recipe[op->dst] = -1;
        }
        return ic->m->failed ? -1 : 0;
    }

    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
    _PyJitRef args[_PyJIT_MAX_ARGS + 1];
    int n = 0;
    int64_t imm = 0;
    for (int ai = 0; ai < op->nargs; ai++) {
        const _PyTraceTplArg *a = TPL_ARG(t, op, ai);
        if (_PyJitOp_IsFieldOp(op->op) && ai == 1) {
            if (a->kind == _PyTRACE_TPLARG_NOINDEX) { imm = -1; continue; }
            if (a->kind == _PyTRACE_TPLARG_CONST) { imm = iwc->consts[a->index]; continue; }
            if (a->kind == _PyTRACE_TPLARG_IMM) { imm = (int64_t)iwc->opd[a->index]; continue; }
            args[n++] = iwc_arg_ref(iwc, be, a, _PyJIT_REP_SIZE);
            continue;
        }
        int j = _PyJitOp_IsFieldOp(op->op) && ai > 1 ? ai - 1 : ai;
        uint8_t arep = j < info->nargs ? info->args[j] : _PyJIT_REP_I64;
        if (_PyJitOp_IsFieldOp(op->op) && ai == 2) {
            arep = _PyJit_Fields[op->aux].rep;
            if (_PyJit_Fields[op->aux].owned && arep == _PyJIT_REP_PTR &&
                a->kind == _PyTRACE_TPLARG_VALUE &&
                _PyTRACE_TPLV_REP(TPL_VALUE(t, a->index)) == _PyJIT_REP_WORD) {
                arep = _PyJIT_REP_WORD;
            }
        }
        if (!_PyJitOp_IsFieldOp(op->op) && ((info->structs >> j) & 1)) {
            args[n++] = iwc_struct_arg(iwc, be, a, info->struct_size);
            continue;
        }
        args[n++] = iwc_arg_ref(iwc, be, a, arep);
    }
    if (ic->m->failed) return -1;

    if (op->op == _PyJIT_OP_val_NullBorrow && n == 0 && op->dst != _PyTRACE_TPL_NO_VALUE) {
        iwc->cur_val[op->dst] = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
        iwc->val_recipe[op->dst] = -1;
        return ic->m->failed ? -1 : 0;
    }
    if (op->op == _PyJIT_OP_val_MaybeBorrow && n == 1 && op->dst != _PyTRACE_TPL_NO_VALUE) {
        iwc->cur_val[op->dst] = args[0];
        iwc->val_recipe[op->dst] = -1;
        return ic->m->failed ? -1 : 0;
    }

    /* Inline guard-predicates immediately consumed by _PyTRACE_TPL_CHECK. */
    if (op->dst != _PyTRACE_TPL_NO_VALUE && iwc->val_tpl[op->dst] < 0 &&
        next_op != NULL && next_op->code == _PyTRACE_TPL_CHECK &&
        next_op->nargs == 1 &&
        TPL_ARG(t, next_op, 0)->kind == _PyTRACE_TPLARG_VALUE &&
        TPL_ARG(t, next_op, 0)->index == op->dst) {
        int prc = _PyMethodJit_TryInlineCheckPredicateAt(
            ic->m, be, op->op, args, n, bail_miss);
        if (prc < 0) {
            return -1;
        }
        if (prc > 0) {
            iwc->cur_val[op->dst] = _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 1);
            iwc->val_recipe[op->dst] = -1;
            return ic->m->failed ? -1 : 1;  /* consumed following CHECK */
        }
    }

    /* Inline direct ops (e.g. obj.AsciiChar) and owned-mode split ops
     * (obj.UnicodeAsciiChar, obj.EqualStrings, obj.TupleTrack) with cold fallback. */
    if (op->dst != _PyTRACE_TPL_NO_VALUE) {
        _PyJitRef direct_res = _PyJIT_NO_REF;
        int drc = _PyMethodJit_TryInlineDirectOp(be, op->op, args, n, &direct_res);
        if (drc < 0) {
            return -1;
        }
        if (drc > 0) {
            iwc->cur_val[op->dst] = direct_res;
            iwc->val_recipe[op->dst] = -1;
            return ic->m->failed ? -1 : 0;
        }
    }
    if (owned) {
        MJInlineSite site = iwc_site(iwc);
        uint8_t res_rep = op->dst == _PyTRACE_TPL_NO_VALUE
            ? _PyJIT_REP_NONE : _PyJIT_REP_WORD;
        if (_PyMethodJit_CanInlineSplitStrOp(&site, be, op->op, args, n, &res_rep)) {
            int16_t res_slot = -1;
            if (op->dst != _PyTRACE_TPL_NO_VALUE) {
                res_slot = iwc->val_tpl[op->dst] >= 0
                    ? iwc->val_tpl[op->dst] : inl_alloc_tpl(ic);
            }
            int32_t cont_bid = _PyMethodJit_NewBlock(ic->m, -1, 0);
            if (cont_bid < 0) {
                return -1;
            }
            iwc_spill_live_vals(iwc, be);
            int src = _PyMethodJit_EmitInlineSplitStrOp(
                &site, ic->next_tpl_slot, be, op->op, args, n, res_slot, cont_bid);
            if (src < 0) {
                return -1;
            }
            if (src > 0) {
                MJEbbState *ebb = be->ebb;
                _PyMethodJit_BeInit(be, ic->m, cont_bid, ic->root_call_w,
                                    MJ_FRAME_LIVE, ebb);
                iwc_reset_block_refs(iwc);
                if (op->dst != _PyTRACE_TPL_NO_VALUE) {
                    iwc->cur_val[op->dst] = _PyMethodJit_BeLoadTpl(
                        be, (uint16_t)res_slot, res_rep);
                    iwc->val_recipe[op->dst] = -1;
                }
                return ic->m->failed ? -1 : 0;
            }
        }
    }

    uint8_t rep;
    if (op->dst == _PyTRACE_TPL_NO_VALUE) {
        rep = _PyJIT_REP_NONE;
    }
    else if (_PyJitOp_IsFieldOp(op->op)) {
        rep = op->rep;
    }
    else {
        rep = info->cases[0];
        if (rep == _PyJIT_REP_ANY) {
            rep = n > 0 ? inl_block(be)->ir->ins[args[0]].rep : _PyJIT_REP_I64;
        }
    }
    uint16_t fld = _PyJitOp_IsFieldOp(op->op) ? op->aux : 0;
    int64_t fimm = _PyJitOp_IsFieldOp(op->op) ? imm : 0;
    _PyJitRef r = _PyMethodJit_BeEmitOp(be, op->op, rep, fld, fimm, args, n);
    if (op->dst != _PyTRACE_TPL_NO_VALUE) {
        iwc->cur_val[op->dst] = r;
        iwc->val_recipe[op->dst] = -1;
    }
    return ic->m->failed ? -1 : 0;
}

/* Emit a cold cleanup + MJ_TERM_MATERIALIZE(RAISE) block for a clean raise
 * block inside an owned-mode template word. */
static int32_t
iwc_emit_raise_block(InlWordCtx *iwc, int raise_bi)
{
    MJInlineCtx *ic = iwc->ic;
    const _PyTraceTpl *t = iwc->tpl;
    uint32_t entry = 0;
    if (!_PyMethodInline_TplBlockIsCleanRaise(
            t, iwc->consts, iwc->opd, raise_bi, 0, &entry)) {
        ic->m->failed = 1;
        return -1;
    }
    const _PyTraceTplBlock *rb = TPL_BLOCK(t, raise_bi);
    int has_cleanup = 0;
    for (int i = 0; i < rb->nops; i++) {
        uint8_t c = TPL_OP(t, rb->ops + i)->code;
        if (c == _PyTRACE_TPL_CLOSE || c == _PyTRACE_TPL_HOME_CLEAR ||
            c == _PyTRACE_TPL_RETIRE || c == _PyTRACE_TPL_OP) {
            has_cleanup = 1;
            break;
        }
    }
    if (!has_cleanup) {
        return _PyMethodInline_NewMatBlock(ic, iwc->cw, entry, MJ_MAT_F_RAISE);
    }
    int32_t cbid = _PyMethodJit_NewBlock(ic->m, -1, 1);
    int32_t mbid = _PyMethodInline_NewMatBlock(ic, iwc->cw, entry, MJ_MAT_F_RAISE);
    if (cbid < 0 || mbid < 0) {
        return -1;
    }
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, ic->m, cbid, ic->root_call_w, MJ_FRAME_LIVE, NULL);
    InlWordCtx tmp = *iwc;
    for (int v = 0; v < t->nvalues; v++) tmp.cur_val[v] = _PyJIT_NO_REF;
    _PyJitRef saved_vslot[MJ_INLINE_MAX_SLOTS];
    memcpy(saved_vslot, ic->vslot, sizeof(saved_vslot));
    _PyJitRef saved_fn = ic->callee_func;
    inl_invalidate_ssa_cache(ic);

    int cur = raise_bi;
    while (cur >= 0 && !ic->m->failed) {
        const _PyTraceTplBlock *b = TPL_BLOCK(t, cur);
        int nxt = -1;
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            if (op->code == _PyTRACE_TPL_CLOSE ||
                (op->code == _PyTRACE_TPL_OP && op->op == _PyJIT_OP_own_Close)) {
                _PyJitRef v = iwc_arg_ref(&tmp, &cbe, TPL_ARG(t, op, 0), _PyJIT_REP_WORD);
                if (v != _PyJIT_NO_REF) {
                    _PyMethodJit_BeCloseEx(&cbe, v, 1);
                }
            }
            else if (op->code == _PyTRACE_TPL_HOME_CLEAR && !tmp.opd_local[op->aux]) {
                _PyMethodInline_WriteVSlot(ic, &cbe, (int)tmp.opd[op->aux],
                                           _PyMethodJit_BeConst(&cbe, _PyJIT_REP_WORD, 0));
            }
            else if (op->code == _PyTRACE_TPL_RETIRE) {
                _PyJitRef cls[_PyJIT_MAX_ARGS];
                int nc = 0;
                for (int j = 0; j < op->nargs; j++) {
                    int oi = TPL_ARG(t, op, j)->index;
                    if (!tmp.opd_local[oi]) {
                        int sl = (int)tmp.opd[oi];
                        cls[nc++] = _PyMethodInline_ReadVSlot(ic, &cbe, sl);
                        _PyMethodInline_WriteVSlot(
                            ic, &cbe, sl, _PyMethodJit_BeConst(&cbe, _PyJIT_REP_WORD, 0));
                    }
                }
                for (int j = 0; j < nc; j++) {
                    _PyMethodJit_BeCloseEx(&cbe, cls[j], 1);
                }
            }
            else if (op->code == _PyTRACE_TPL_GOTO) {
                nxt = TPL_EDGE(t, op->aux)->block;
            }
        }
        cur = nxt;
    }
    memcpy(ic->vslot, saved_vslot, sizeof(saved_vslot));
    ic->callee_func = saved_fn;
    ic->m->blocks[cbid].term = MJ_TERM_JUMP;
    ic->m->blocks[cbid].succ[0] = mbid;
    return ic->m->failed ? -1 : cbid;
}

static int
iwc_expand_cases(InlWordCtx *iwc, MJBlockEmit *be, const _PyTraceTplOp *op,
                 int32_t bail_bid, int *out_next_bi)
{
    MJInlineCtx *ic = iwc->ic;
    const _PyTraceTpl *t = iwc->tpl;
    if (_PyJitOp_PolyKind(op->op) != _PyFB_POLY_NONE) {
        return iwc_expand_poly(iwc, be, op, bail_bid, out_next_bi);
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
    _PyJitRef args[_PyJIT_MAX_ARGS + 1];
    int nargs = 0;
    for (int ai = 0; ai < op->nargs; ai++) {
        const _PyTraceTplArg *a = TPL_ARG(t, op, ai);
        if ((info->structs >> ai) & 1) {
            args[nargs++] = iwc_struct_arg(iwc, be, a, info->struct_size);
        }
        else {
            uint8_t arep = ai < info->nargs ? info->args[ai] : _PyJIT_REP_I64;
            args[nargs++] = iwc_arg_ref(iwc, be, a, arep);
        }
    }
    _PyJitRef out_slot = _PyJIT_NO_REF;
    if (info->out_size != 0) {
        out_slot = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_trace_Slot, _PyJIT_REP_PTR, 0, (int64_t)info->out_size, NULL, 0);
        args[nargs++] = out_slot;
    }
    if (ic->m->failed) return -1;

    if (info->lowering == _PyJIT_LOWER_MACHINE) {
        int g = _PyMethodJit_AddGuard(ic->m, inl_block(be), bail_bid);
        if (g < 0) return -1;
        _PyJitIns ins = {
            .op = op->op, .rep = info->cases[0], .nargs = (uint8_t)nargs,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
            .snap = (uint16_t)g, .imm = 0,
        };
        _PyJitRef r = _PyMethodJit_BeEmit(be, &ins, args);
        _PyMethodJit_BeRecordOpResult(be, op->op, info->cases[0],
                                      0, 0, args, nargs, r);
        const _PyTraceTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
        iwc_bind_edge(iwc, be, op->aux + 0, r);
        *out_next_bi = e0->block;
        return ic->m->failed ? -1 : 0;
    }

    /* Owned-mode LOWER_CALL CASES: emit MJ_TERM_CASES and continue case 0 in a
     * fresh hot MJBlock. */
    assert(ic->plan->use_owned && info->lowering == _PyJIT_LOWER_CALL);
    int32_t cont_bid = _PyMethodJit_NewBlock(ic->m, -1, 0);
    if (cont_bid < 0) return -1;
    int16_t pslot0 = -1;
    iwc_spill_for_split(iwc, be, op->aux + 0, &pslot0);

    int32_t case_succ[MJ_MAX_CASES];
    case_succ[0] = cont_bid;
    for (int ci = 1; ci < op->flags; ci++) {
        const _PyTraceTplEdge *ec = TPL_EDGE(t, op->aux + ci);
        uint32_t dummy = 0;
        int32_t tgt;
        if (ec->block != _PyTRACE_TPL_NO_BLOCK &&
            _PyMethodInline_TplBlockIsCleanRaise(
                t, iwc->consts, iwc->opd, ec->block, 0, &dummy)) {
            tgt = iwc_emit_raise_block(iwc, ec->block);
        }
        else {
            int is_miss = (ec->block == _PyTRACE_TPL_NO_BLOCK || iwc->tb_pure_miss[ec->block]);
            tgt = _PyMethodInline_GetMatResume(ic, iwc->cw, is_miss);
        }
        if (tgt < 0) return -1;
        case_succ[ci] = tgt;
    }

    int16_t pslot[MJ_MAX_CASES];
    int16_t sslot[MJ_MAX_CASES];
    for (int ci = 0; ci < MJ_MAX_CASES; ci++) {
        pslot[ci] = (ci == 0) ? pslot0 : -1;
        sslot[ci] = -1;
    }
    MJInlineSite site = iwc_site(iwc);
    int handled = _PyMethodJit_TryInlineCasesOp(
        &site, ic->next_tpl_slot, be, op->op, args, nargs, op->flags,
        iwc->fb, case_succ, pslot, sslot);
    if (handled < 0) {
        return -1;
    }
    if (handled == 0) {
        MJBlock *b = inl_block(be);
        b->term = MJ_TERM_CASES;
        b->u.cases.call_op = op->op;
        b->u.cases.call_nargs = (uint8_t)nargs;
        b->u.cases.ncases = op->flags;
        b->u.cases.drain_after = 0;
        b->u.cases.call_out_slot = out_slot;
        for (int ai = 0; ai < nargs; ai++) b->u.cases.call_args[ai] = args[ai];
        for (int ci = 0; ci < op->flags; ci++) {
            b->succ[ci] = case_succ[ci];
            b->u.cases.payload_slot[ci] = pslot[ci];
            b->u.cases.second_slot[ci] = -1;
        }
    }

    MJEbbState *ebb = be->ebb;
    _PyMethodJit_BeInit(be, ic->m, cont_bid, ic->root_call_w, MJ_FRAME_LIVE, ebb);
    iwc_reset_block_refs(iwc);
    *out_next_bi = TPL_EDGE(t, op->aux + 0)->block;
    return ic->m->failed ? -1 : 0;
}

static void
iwc_expand_owned_home_op(InlWordCtx *iwc, MJBlockEmit *be, const _PyTraceTplOp *op)
{
    MJInlineCtx *ic = iwc->ic;
    const _PyTraceTpl *t = iwc->tpl;
    switch (op->code) {
        case _PyTRACE_TPL_TAKE: {
            int slot = (int)iwc->opd[op->aux];
            _PyJitRef v = _PyMethodInline_ReadVSlot(ic, be, slot);
            if (iwc->opd_local[op->aux]) {
                v = _PyMethodJit_BeDup(be, v);
            }
            else {
                _PyMethodInline_WriteVSlot(ic, be, slot,
                                           _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
            }
            iwc->cur_val[op->dst] = v;
            iwc->val_recipe[op->dst] = -1;
            break;
        }
        case _PyTRACE_TPL_EVICT: {
            int slot = (int)iwc->opd[op->aux];
            _PyJitRef v = _PyMethodInline_ReadVSlot(ic, be, slot);
            _PyMethodInline_WriteVSlot(ic, be, slot,
                                       _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
            iwc->cur_val[op->dst] = v;
            iwc->val_recipe[op->dst] = -1;
            break;
        }
        case _PyTRACE_TPL_HOME_TAKE: {
            if (!iwc->opd_local[op->aux]) {
                int slot = (int)iwc->opd[op->aux];
                _PyJitRef v = _PyMethodInline_ReadVSlot(ic, be, slot);
                _PyMethodInline_WriteVSlot(ic, be, slot,
                                           _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                iwc->cur_val[op->dst] = v;
                iwc->val_recipe[op->dst] = -1;
            }
            else {
                iwc->cur_val[op->dst] = _PyJIT_NO_REF;
                iwc->val_recipe[op->dst] = -1;
            }
            break;
        }
        case _PyTRACE_TPL_HOME_CLEAR:
            if (!iwc->opd_local[op->aux]) {
                _PyMethodInline_WriteVSlot(ic, be, (int)iwc->opd[op->aux],
                                           _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
            }
            break;
        case _PyTRACE_TPL_CLOSE: {
            _PyJitRef v = iwc_arg_ref(iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_WORD);
            if (v != _PyJIT_NO_REF) {
                if (inl_close_may_finalize(be, v)) {
                    iwc->did_close = 1;
                }
                _PyMethodJit_BeCloseEx(be, v, 1);
            }
            break;
        }
        case _PyTRACE_TPL_RETIRE: {
            _PyJitRef to_close[_PyJIT_MAX_ARGS];
            int nc = 0;
            for (int j = 0; j < op->nargs; j++) {
                int oi = TPL_ARG(t, op, j)->index;
                if (!iwc->opd_local[oi]) {
                    int sl = (int)iwc->opd[oi];
                    to_close[nc++] = _PyMethodInline_ReadVSlot(ic, be, sl);
                    _PyMethodInline_WriteVSlot(ic, be, sl,
                                               _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                }
            }
            for (int j = 0; j < nc; j++) {
                _PyMethodJit_BeCloseEx(be, to_close[j], 1);
            }
            break;
        }
        case _PyTRACE_TPL_MOVE_HOMES:
        case _PyTRACE_TPL_COPY_HOMES: {
            int n = (int)iwc->opd[op->aux];
            int is_copy = (op->code == _PyTRACE_TPL_COPY_HOMES);
            for (int k = 0; k < n; k++) {
                int from = inl_span_slot(iwc, op->flags, k);
                int to = inl_span_slot(iwc, op->aux, k);
                _PyJitRef v = _PyMethodInline_ReadVSlot(ic, be, from);
                if (is_copy) {
                    v = _PyMethodJit_BeDup(be, v);
                }
                else {
                    _PyMethodInline_WriteVSlot(ic, be, from,
                                               _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                }
                _PyMethodInline_WriteVSlot(ic, be, to, v);
            }
            break;
        }
        case _PyTRACE_TPL_TAKE_RANGE: {
            _PyJitRef obj = iwc_arg_ref(iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_PTR);
            int64_t d = 0, first = 0, n = 0;
            (void)inl_tpl_arg_static_int(iwc->opd, iwc->consts, TPL_ARG(t, op, 1), &d);
            (void)inl_tpl_arg_static_int(iwc->opd, iwc->consts, TPL_ARG(t, op, 2), &first);
            const _PyTraceTplArg *an = TPL_ARG(t, op, 3);
            if (!inl_tpl_arg_static_int(iwc->opd, iwc->consts, an, &n)) {
                n = (int64_t)iwc->opd[op->flags];
            }
            int nfixed = _PyCode_IRFixed(ic->plan->code);
            for (int64_t k = 0; k < n; k++) {
                int sl = inl_span_slot(iwc, op->flags, (int)(first + k));
                _PyJitRef v = _PyMethodInline_ReadVSlot(ic, be, sl);
                if (sl < nfixed) {
                    v = _PyMethodJit_BeDup(be, v);
                }
                else {
                    _PyMethodInline_WriteVSlot(ic, be, sl,
                                               _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                }
                _PyMethodJit_BeInitField(be, obj, op->aux, d + k, v);
            }
            break;
        }
        case _PyTRACE_TPL_TAKE_SPAN: {
            int n = (int)iwc->opd[op->aux];
            if (n == 0) {
                iwc->cur_val[op->dst] = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0);
            }
            else {
                _PyJitRef sref = _PyMethodJit_BeEmitOp(
                    be, _PyJIT_OP_trace_Slot, _PyJIT_REP_PTR, 0,
                    (int64_t)((size_t)n * sizeof(PyValue)), NULL, 0);
                int nfixed = _PyCode_IRFixed(ic->plan->code);
                for (int k = 0; k < n; k++) {
                    int sl = inl_span_slot(iwc, op->aux, k);
                    _PyJitRef v = _PyMethodInline_ReadVSlot(ic, be, sl);
                    if (sl < nfixed) {
                        v = _PyMethodJit_BeDup(be, v);
                    }
                    else {
                        _PyMethodInline_WriteVSlot(ic, be, sl,
                                                   _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                    }
                    _PyMethodJit_BeStoreAtOff(be, sref,
                                              (int64_t)((size_t)k * sizeof(PyValue)), v);
                }
                iwc->cur_val[op->dst] = sref;
            }
            iwc->val_recipe[op->dst] = -1;
            break;
        }
        case _PyTRACE_TPL_PUBLISH_ITEMS: {
            _PyJitRef items = iwc_arg_ref(iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_PTR);
            int n = (int)iwc->opd[op->aux];
            for (int k = 0; k < n; k++) {
                int sl = inl_span_slot(iwc, op->aux, k);
                _PyJitRef old = _PyMethodInline_ReadVSlot(ic, be, sl);
                if (iwc->nitems_old >= MAX_PENDING) { ic->m->failed = 1; return; }
                int16_t ts = inl_alloc_tpl(ic);
                _PyMethodJit_BeStoreTpl(be, (uint16_t)ts, old);
                iwc->items_old_slot[iwc->nitems_old++] = ts;
                _PyJitRef item = _PyMethodJit_BeLoadAtOff(
                    be, items, (int64_t)((size_t)k * sizeof(PyValue)), _PyJIT_REP_WORD);
                _PyJitRef dup = _PyMethodJit_BeDup(be, item);
                _PyMethodInline_WriteVSlot(ic, be, sl, dup);
            }
            break;
        }
        case _PyTRACE_TPL_TAKE_HOMES: {
            int n = (int)iwc->opd[op->aux];
            for (int k = 0; k < n; k++) {
                int sl = inl_span_slot(iwc, op->aux, k);
                _PyJitRef v = _PyMethodInline_ReadVSlot(ic, be, sl);
                _PyMethodInline_WriteVSlot(ic, be, sl,
                                           _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                if (iwc->nitems_old >= MAX_PENDING) { ic->m->failed = 1; return; }
                int16_t ts = inl_alloc_tpl(ic);
                _PyMethodJit_BeStoreTpl(be, (uint16_t)ts, v);
                iwc->items_old_slot[iwc->nitems_old++] = ts;
            }
            break;
        }
        case _PyTRACE_TPL_CLOSE_ITEMS:
            for (int k = 0; k < iwc->nitems_old; k++) {
                _PyJitRef old = _PyMethodJit_BeLoadTpl(
                    be, (uint16_t)iwc->items_old_slot[k], _PyJIT_REP_WORD);
                _PyMethodJit_BeCloseEx(be, old, 1);
            }
            iwc->nitems_old = 0;
            break;
        case _PyTRACE_TPL_ARGS_SPEND: {
            int64_t kept = (op->aux == _PyTRACE_TPL_NO_VALUE) ? -1 : (int64_t)iwc->opd[op->aux];
            const _PyIRWord *head = &ic->plan->exec->words[iwc->cw];
            int nops = _PyIR_CallSlotOperands(head[0]);
            _PyJitRef to_close[8];
            int nc = 0;
            for (int oi = 0; oi < nops; oi++) {
                int sl = _PyIR_CallOperand(head, oi);
                if (sl == kept || _PyIR_CallOperandIsLocal(head, oi)) continue;
                to_close[nc++] = _PyMethodInline_ReadVSlot(ic, be, sl);
                _PyMethodInline_WriteVSlot(ic, be, sl,
                                           _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
            }
            for (int j = nc - 1; j >= 0; j--) {
                _PyMethodJit_BeCloseEx(be, to_close[j], 1);
            }
            break;
        }
        default:
            break;
    }
}

/* Watched-dict global baking inside inlined callees (shared helper in
 * method_expand.c).  Returns 1 if emitted, 0 to fall through, -1 on error. */
static int
inl_try_baked_global(MJInlineCtx *ic, MJBlockEmit *be, uint32_t cw,
                     int eff_h, int32_t bail_miss)
{
    MJMethod *m = ic->m;
    const MJInlinePlan *plan = ic->plan;
    int is_builtin = 0;
    PyValue val = PyValue_NULL;
    if (!_PyMethodJit_PrepareBakedGlobal(m, plan->code, plan->exec->words, cw,
                                         eff_h, &is_builtin, NULL, &val)) {
        return 0;
    }
    _PyJitRef fn = _PyMethodInline_GetCalleeFunc(ic, be);
    if (_PyMethodJit_EmitBakedGlobalGuards(be, is_builtin, fn, bail_miss) < 0) {
        return -1;
    }
    int dst_slot = (int)IR_A(plan->exec->words[cw]);
    _PyJitRef vref = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(val));
    if (plan->use_owned) {
        if (PyValue_IsObject(val) && _PyValue_PointerOwnsCount(val)) {
            vref = _PyMethodJit_BeDup(be, vref);
        }
        _PyJitRef old_dst = _PyMethodInline_ReadVSlot(ic, be, dst_slot);
        _PyMethodInline_WriteVSlot(ic, be, dst_slot, vref);
        _PyMethodJit_BeCloseEx(be, old_dst, 1);
    }
    else {
        _PyMethodInline_WriteVSlot(ic, be, dst_slot, vref);
    }
    return m->failed ? -1 : 1;
}

/* ---- Decomposed word-expansion helpers --------------------------------- */

static int
iwc_edge_is_cold(const InlWordCtx *iwc, const _PyTraceTplEdge *e)
{
    return e->block == _PyTRACE_TPL_NO_BLOCK || e->freq == 2 ||
           iwc->tb_pure_miss[e->block];
}

static int32_t
iwc_resolve_cold_edge(InlWordCtx *iwc, const _PyTraceTplEdge *e,
                      int32_t bail_miss, int32_t bail_interp)
{
    int32_t fb = (e->block == _PyTRACE_TPL_NO_BLOCK || iwc->tb_pure_miss[e->block])
        ? bail_miss : bail_interp;
    if (iwc->ic->plan->use_owned && e->block != _PyTRACE_TPL_NO_BLOCK) {
        uint32_t dummy = 0;
        if (_PyMethodInline_TplBlockIsCleanRaise(
                iwc->tpl, iwc->consts, iwc->opd, e->block, 0, &dummy)) {
            return iwc_emit_raise_block(iwc, e->block);
        }
    }
    return fb;
}

static int
iwc_expand_fb_load(InlWordCtx *iwc, MJBlockEmit *be, const _PyTraceTplOp *op)
{
    const _PyTraceTpl *t = iwc->tpl;
    const _PyTraceTplArg *a0 = TPL_ARG(t, op, 0);
    if (a0->kind == _PyTRACE_TPLARG_VALUE && iwc->val_recipe[a0->index] >= 0) {
        const InlRecipe *rec = &iwc->recipes[iwc->val_recipe[a0->index]];
        for (int ri = 0; ri < rec->n; ri++) {
            if (rec->field[ri] == op->aux) {
                iwc->cur_val[op->dst] = rec->flushed
                    ? _PyMethodJit_BeLoadTpl(be, (uint16_t)rec->tpl_slot[ri], rec->rep[ri])
                    : rec->ref[ri];
                iwc->val_recipe[op->dst] = -1;
                return 0;
            }
        }
        iwc->ic->m->failed = 1;
        return -1;
    }
    if (a0->kind == _PyTRACE_TPLARG_FB) {
        int64_t val = 0;
        if (!_PyMethodInline_SnapshotFbField(iwc->fb, op->aux, &val)) {
            iwc->ic->m->failed = 1;
            return -1;
        }
        uint8_t rep = ((op->flags & _PyTRACE_TPL_FB_GUARDED) ||
                       op->aux == _PyJIT_FIELD_AttrEntry_class_value)
            ? _PyJIT_REP_WORD : op->rep;
        iwc->cur_val[op->dst] = _PyMethodJit_BeConst(be, rep, val);
        iwc->val_recipe[op->dst] = -1;
        return 0;
    }
    iwc->ic->m->failed = 1;
    return -1;
}

static int
iwc_expand_recipe(InlWordCtx *iwc, MJBlockEmit *be, const _PyTraceTplOp *op)
{
    if (iwc->nrecipes >= MAX_RECIPES || op->nargs / 2 > MAX_RECIPE_FIELDS) {
        iwc->ic->m->failed = 1;
        return -1;
    }
    int ridx = iwc->nrecipes++;
    InlRecipe *rec = &iwc->recipes[ridx];
    rec->n = 0;
    rec->flushed = 0;
    for (int k = 0; k + 1 < op->nargs; k += 2) {
        int field = (int)iwc->consts[TPL_ARG(iwc->tpl, op, k)->index];
        uint8_t rep = _PyJit_Fields[field].rep;
        rec->field[rec->n] = (uint16_t)field;
        rec->ref[rec->n] = iwc_arg_ref(iwc, be, TPL_ARG(iwc->tpl, op, k + 1), rep);
        rec->rep[rec->n] = rep;
        rec->n++;
    }
    iwc->val_recipe[op->dst] = (int8_t)ridx;
    iwc->cur_val[op->dst] = _PyJIT_NO_REF;
    return 0;
}

/* Owned-mode 2-way branch (e.g. TestBranch / BranchTruth) where arms perform
 * TPL_RETIRE / HOME_CLEAR before exiting to w0/w1. */
static int
iwc_emit_owned_branch_arms(InlWordCtx *iwc, MJBlockEmit *be, _PyJitRef cond,
                           int bi0, int bi1, int32_t w0, int32_t w1)
{
    MJInlineCtx *ic = iwc->ic;
    const _PyTraceTpl *t = iwc->tpl;
    int32_t arm_bid[2];
    int arm_bi[2] = {bi0, bi1};
    int32_t arm_w[2] = {w0, w1};
    for (int ai = 0; ai < 2; ai++) {
        arm_bid[ai] = _PyMethodJit_NewBlock(ic->m, -1, 0);
        if (arm_bid[ai] < 0) {
            return -1;
        }
        MJBlockEmit abe;
        _PyMethodJit_BeInit(&abe, ic->m, arm_bid[ai], ic->root_call_w, MJ_FRAME_LIVE, NULL);
        InlWordCtx tmp = *iwc;
        for (int v = 0; v < t->nvalues; v++) {
            tmp.cur_val[v] = _PyJIT_NO_REF;
        }
        _PyJitRef saved_vs[MJ_INLINE_MAX_SLOTS];
        memcpy(saved_vs, ic->vslot, sizeof(saved_vs));
        _PyJitRef saved_fn = ic->callee_func;
        inl_invalidate_ssa_cache(ic);
        int cur = arm_bi[ai];
        int depth = 0;
        while (cur >= 0 && depth++ <= 8 && !ic->m->failed) {
            const _PyTraceTplBlock *ab = TPL_BLOCK(t, cur);
            int nxt = -1;
            uint16_t eq_dst = _PyTRACE_TPL_NO_VALUE;
            int8_t eq_val = -1;
            for (int k = 0; k < ab->nops; k++) {
                const _PyTraceTplOp *aop = TPL_OP(t, ab->ops + k);
                if (aop->code == _PyTRACE_TPL_RETIRE ||
                    aop->code == _PyTRACE_TPL_HOME_CLEAR ||
                    aop->code == _PyTRACE_TPL_HOME_TAKE ||
                    aop->code == _PyTRACE_TPL_CLOSE) {
                    iwc_expand_owned_home_op(&tmp, &abe, aop);
                }
                else if (aop->code == _PyTRACE_TPL_OP &&
                         aop->op == _PyJIT_OP_own_Close) {
                    _PyJitRef v = iwc_arg_ref(&tmp, &abe, TPL_ARG(t, aop, 0), _PyJIT_REP_WORD);
                    if (v != _PyJIT_NO_REF) {
                        _PyMethodJit_BeCloseEx(&abe, v, 1);
                    }
                }
                else if (aop->code == _PyTRACE_TPL_OP &&
                         aop->op == _PyJIT_OP_arith_Eq && aop->nargs == 2 &&
                         aop->dst != _PyTRACE_TPL_NO_VALUE) {
                    int64_t v0, v1;
                    if (inl_tpl_arg_static_int(tmp.opd, tmp.consts, TPL_ARG(t, aop, 0), &v0) &&
                        inl_tpl_arg_static_int(tmp.opd, tmp.consts, TPL_ARG(t, aop, 1), &v1)) {
                        eq_dst = aop->dst;
                        eq_val = (v0 == v1) ? 1 : 0;
                    }
                }
                else if (aop->code == _PyTRACE_TPL_GOTO) {
                    nxt = TPL_EDGE(t, aop->aux)->block;
                }
                else if (aop->code == _PyTRACE_TPL_BRANCH) {
                    const _PyTraceTplArg *a0 = TPL_ARG(t, aop, 0);
                    if (a0->kind == _PyTRACE_TPLARG_VALUE &&
                        a0->index == eq_dst && eq_val >= 0) {
                        nxt = TPL_EDGE(t, aop->aux + (eq_val ? 0 : 1))->block;
                    }
                }
            }
            cur = nxt;
        }
        memcpy(ic->vslot, saved_vs, sizeof(saved_vs));
        ic->callee_func = saved_fn;
        ic->m->blocks[arm_bid[ai]].term = MJ_TERM_JUMP;
        ic->m->blocks[arm_bid[ai]].succ[0] = ic->word_bid[arm_w[ai]];
    }
    inl_block(be)->term = MJ_TERM_BRANCH;
    inl_block(be)->u.branch.cond = cond;
    inl_block(be)->succ[0] = arm_bid[0];
    inl_block(be)->succ[1] = arm_bid[1];
    return ic->m->failed ? -1 : 0;
}

/* Expand _PyTRACE_TPL_BRANCH.  Returns 1 if block terminated, 0 if continuing
 * to *out_next_bi, -1 on error. */
static int
iwc_expand_branch(InlWordCtx *iwc, MJBlockEmit *be, const _PyTraceTplOp *op,
                  int32_t bail_miss, int32_t bail_interp, int *out_next_bi)
{
    MJInlineCtx *ic = iwc->ic;
    const _PyTraceTpl *t = iwc->tpl;
    int owned = ic->plan->use_owned;
    _PyJitRef cond = iwc_arg_ref(iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_BOOL);
    const _PyTraceTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
    const _PyTraceTplEdge *e1 = TPL_EDGE(t, op->aux + 1);

    if (cond < inl_block(be)->ir->nins &&
        inl_block(be)->ir->ins[cond].op == _PyJIT_OP_trace_Const) {
        int taken = inl_block(be)->ir->ins[cond].imm != 0 ? 0 : 1;
        const _PyTraceTplEdge *te = TPL_EDGE(t, op->aux + taken);
        if (iwc_edge_is_cold(iwc, te)) {
            int32_t fb = iwc_resolve_cold_edge(iwc, te, bail_miss, bail_interp);
            if (fb < 0) return -1;
            inl_block(be)->term = MJ_TERM_JUMP;
            inl_block(be)->succ[0] = fb;
            return 1;
        }
        iwc_bind_edge(iwc, be, op->aux + taken, _PyJIT_NO_REF);
        *out_next_bi = te->block;
        return 0;
    }

    int e0_cold = iwc_edge_is_cold(iwc, e0);
    int e1_cold = iwc_edge_is_cold(iwc, e1);
    if (e0_cold && e1_cold) {
        int32_t fb0 = iwc_resolve_cold_edge(iwc, e0, bail_miss, bail_interp);
        int32_t fb1 = iwc_resolve_cold_edge(iwc, e1, bail_miss, bail_interp);
        if (fb0 < 0 || fb1 < 0) return -1;
        inl_block(be)->term = MJ_TERM_BRANCH;
        inl_block(be)->u.branch.cond = cond;
        inl_block(be)->succ[0] = fb0;
        inl_block(be)->succ[1] = fb1;
        return 1;
    }
    if (!e0_cold && e1_cold) {
        int32_t fb = iwc_resolve_cold_edge(iwc, e1, bail_miss, bail_interp);
        if (fb < 0 || _PyMethodJit_BeEmitGuard(be, cond, fb) < 0) return -1;
        iwc_bind_edge(iwc, be, op->aux + 0, _PyJIT_NO_REF);
        *out_next_bi = e0->block;
        return 0;
    }
    if (e0_cold && !e1_cold) {
        int32_t fb = iwc_resolve_cold_edge(iwc, e0, bail_miss, bail_interp);
        if (fb < 0) return -1;
        _PyJitRef nc = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_SameBool, _PyJIT_REP_BOOL,
            cond, _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0));
        if (_PyMethodJit_BeEmitGuard(be, nc, fb) < 0) return -1;
        iwc_bind_edge(iwc, be, op->aux + 1, _PyJIT_NO_REF);
        *out_next_bi = e1->block;
        return 0;
    }

    if (cond < inl_block(be)->ir->nins &&
        inl_block(be)->ir->ins[cond].op == _PyJIT_OP_val_BothInlineInt) {
        if (_PyMethodJit_BeEmitGuard(be, cond, bail_miss) < 0) {
            return -1;
        }
        iwc_bind_edge(iwc, be, op->aux + 0, _PyJIT_NO_REF);
        *out_next_bi = e0->block;
        return 0;
    }

    int32_t w0 = _PyMethodInline_TplTrivialExitWord(
        t, iwc->opd, iwc->consts, iwc->cw, iwc->wlen, e0->block, 0, !owned);
    int32_t w1 = _PyMethodInline_TplTrivialExitWord(
        t, iwc->opd, iwc->consts, iwc->cw, iwc->wlen, e1->block, 0, !owned);
    if (w0 >= 0 && w1 >= 0 && ic->word_bid[w0] >= 0 && ic->word_bid[w1] >= 0) {
        inl_block(be)->term = MJ_TERM_BRANCH;
        inl_block(be)->u.branch.cond = cond;
        inl_block(be)->succ[0] = ic->word_bid[w0];
        inl_block(be)->succ[1] = ic->word_bid[w1];
        return 1;
    }
    if (owned) {
        int32_t tw0 = _PyMethodInline_TplTrivialExitWord(
            t, iwc->opd, iwc->consts, iwc->cw, iwc->wlen, e0->block, 0, 2);
        int32_t tw1 = _PyMethodInline_TplTrivialExitWord(
            t, iwc->opd, iwc->consts, iwc->cw, iwc->wlen, e1->block, 0, 2);
        if (tw0 >= 0 && tw1 >= 0 && ic->word_bid[tw0] >= 0 && ic->word_bid[tw1] >= 0) {
            if (iwc_emit_owned_branch_arms(iwc, be, cond, e0->block, e1->block, tw0, tw1) < 0) {
                return -1;
            }
            return 1;
        }
    }
    ic->m->failed = 1;
    return -1;
}

static int32_t
iwc_expand_exit(InlWordCtx *iwc, MJBlockEmit *be, const _PyTraceTplOp *op,
                int32_t bail_interp)
{
    MJInlineCtx *ic = iwc->ic;
    const MJInlinePlan *plan = ic->plan;
    if (op->aux == 0) {
        uint32_t nw = iwc->cw + iwc->wlen;
        if (plan->use_owned && iwc->did_close &&
            inl_word_needs_vframe_drain(plan->eff_handler[iwc->cw]) &&
            inl_emit_vframe_drain_guard(ic, be, nw) < 0) {
            return -2;
        }
        if (plan->leader[nw]) {
            inl_block(be)->term = MJ_TERM_JUMP;
            inl_block(be)->succ[0] = ic->word_bid[nw];
            return -1;
        }
        return (int32_t)nw;
    }
    if (op->aux == 1) {
        uint32_t tw = (uint32_t)iwc->opd[TPL_ARG(iwc->tpl, op, 0)->index];
        if (plan->use_owned && iwc->did_close &&
            inl_word_needs_vframe_drain(plan->eff_handler[iwc->cw]) &&
            inl_emit_vframe_drain_guard(ic, be, tw) < 0) {
            return -2;
        }
        inl_block(be)->term = MJ_TERM_JUMP;
        inl_block(be)->succ[0] = ic->word_bid[tw];
        return -1;
    }
    if (plan->use_owned && op->aux == _PyTRACE_TPL_EXIT_RAISE) {
        const _PyTraceTplArg *a0 = TPL_ARG(iwc->tpl, op, 0);
        uint32_t entry = (uint32_t)(a0->kind == _PyTRACE_TPLARG_CONST
            ? iwc->consts[a0->index] : (int64_t)iwc->opd[a0->index]);
        int32_t rb = _PyMethodInline_NewMatBlock(ic, iwc->cw, entry, MJ_MAT_F_RAISE);
        if (rb < 0) return -2;
        inl_block(be)->term = MJ_TERM_JUMP;
        inl_block(be)->succ[0] = rb;
        return -1;
    }
    inl_block(be)->term = MJ_TERM_JUMP;
    inl_block(be)->succ[0] = bail_interp;
    return -1;
}

/* Dispatch a single template op in _PyMethodInline_ExpandWord.
 * Returns: 0 to continue in block, 1 if *out_ret is ready to return from
 * _PyMethodInline_ExpandWord, 2 if next_op was also consumed, -1 on error. */
static int
iwc_expand_block_op(InlWordCtx *iwc, MJBlockEmit *be, const _PyTraceTplOp *op,
                    const _PyTraceTplOp *next_op,
                    int32_t bail_miss, int32_t bail_interp,
                    int *out_next_bi, int32_t *out_ret)
{
    MJInlineCtx *ic = iwc->ic;
    const _PyTraceTpl *t = iwc->tpl;
    int owned = ic->plan->use_owned;

    switch (op->code) {
        case _PyTRACE_TPL_USE:
        case _PyTRACE_TPL_HOME_OLD:
            iwc->cur_val[op->dst] = _PyMethodInline_ReadVSlot(ic, be, (int)iwc->opd[op->aux]);
            iwc->val_recipe[op->dst] = -1;
            return 0;
        case _PyTRACE_TPL_HOME_WRITE:
            _PyMethodInline_WriteVSlot(
                ic, be, (int)iwc->opd[op->aux],
                iwc_arg_ref(iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_WORD));
            return 0;
        case _PyTRACE_TPL_TAKE:
        case _PyTRACE_TPL_EVICT:
            if (owned) {
                iwc_expand_owned_home_op(iwc, be, op);
            }
            else {
                iwc->cur_val[op->dst] = _PyMethodInline_ReadVSlot(ic, be, (int)iwc->opd[op->aux]);
                iwc->val_recipe[op->dst] = -1;
            }
            return 0;
        case _PyTRACE_TPL_HOME_TAKE:
        case _PyTRACE_TPL_HOME_CLEAR:
        case _PyTRACE_TPL_RETIRE:
        case _PyTRACE_TPL_CLOSE:
        case _PyTRACE_TPL_MOVE_HOMES:
        case _PyTRACE_TPL_COPY_HOMES:
        case _PyTRACE_TPL_TAKE_RANGE:
        case _PyTRACE_TPL_TAKE_SPAN:
        case _PyTRACE_TPL_PUBLISH_ITEMS:
        case _PyTRACE_TPL_TAKE_HOMES:
        case _PyTRACE_TPL_CLOSE_ITEMS:
        case _PyTRACE_TPL_ARGS_SPEND:
            if (owned) {
                iwc_expand_owned_home_op(iwc, be, op);
            }
            else if (op->code == _PyTRACE_TPL_MOVE_HOMES ||
                     op->code == _PyTRACE_TPL_COPY_HOMES) {
                int n = (int)iwc->opd[op->aux];
                for (int k = 0; k < n; k++) {
                    _PyMethodInline_WriteVSlot(
                        ic, be, inl_span_slot(iwc, op->aux, k),
                        _PyMethodInline_ReadVSlot(ic, be, inl_span_slot(iwc, op->flags, k)));
                }
            }
            else if (op->dst != _PyTRACE_TPL_NO_VALUE) {
                iwc->cur_val[op->dst] = _PyJIT_NO_REF;
                iwc->val_recipe[op->dst] = -1;
            }
            return 0;
        case _PyTRACE_TPL_POINT:
            return 0;
        case _PyTRACE_TPL_CONST:
            iwc->cur_val[op->dst] = iwc_arg_ref(iwc, be, TPL_ARG(t, op, 0), op->rep);
            iwc->val_recipe[op->dst] = -1;
            return 0;
        case _PyTRACE_TPL_COUNT:
            iwc->cur_val[op->dst] = _PyMethodJit_BeConst(be, _PyJIT_REP_SIZE, (int64_t)iwc->opd[op->aux]);
            iwc->val_recipe[op->dst] = -1;
            return 0;
        case _PyTRACE_TPL_SLOT:
            iwc->cur_val[op->dst] = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)iwc->opd[op->aux]);
            iwc->val_recipe[op->dst] = -1;
            return 0;
        case _PyTRACE_TPL_VIEW: {
            _PyJitRef r = iwc_arg_ref(iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_WORD);
            if (r != _PyJIT_NO_REF && op->rep == _PyJIT_REP_PTR &&
                r < inl_block(be)->ir->nins &&
                inl_block(be)->ir->ins[r].rep == _PyJIT_REP_WORD) {
                r = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, r);
            }
            iwc->cur_val[op->dst] = r;
            iwc->val_recipe[op->dst] = -1;
            return 0;
        }
        case _PyTRACE_TPL_FB_LOAD:
            return iwc_expand_fb_load(iwc, be, op);
        case _PyTRACE_TPL_RECIPE:
            return iwc_expand_recipe(iwc, be, op);
        case _PyTRACE_TPL_OP: {
            int orc = iwc_expand_op_ins(iwc, be, op, next_op, bail_miss);
            if (orc < 0) {
                return -1;
            }
            return orc > 0 ? 2 : 0;
        }
        case _PyTRACE_TPL_CHECK: {
            _PyJitRef cond = iwc_arg_ref(iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_BOOL);
            return _PyMethodJit_BeEmitGuard(be, cond, bail_miss);
        }
        case _PyTRACE_TPL_CASES:
            return iwc_expand_cases(iwc, be, op, bail_miss, out_next_bi);
        case _PyTRACE_TPL_GOTO: {
            const _PyTraceTplEdge *ge = TPL_EDGE(t, op->aux);
            if (iwc_edge_is_cold(iwc, ge)) {
                int32_t fb = iwc_resolve_cold_edge(iwc, ge, bail_miss, bail_interp);
                if (fb < 0) return -1;
                inl_block(be)->term = MJ_TERM_JUMP;
                inl_block(be)->succ[0] = fb;
                *out_ret = -1;
                return 1;
            }
            iwc_bind_edge(iwc, be, op->aux, _PyJIT_NO_REF);
            *out_next_bi = ge->block;
            return 0;
        }
        case _PyTRACE_TPL_BRANCH: {
            int br = iwc_expand_branch(iwc, be, op, bail_miss, bail_interp, out_next_bi);
            if (br < 0) return -1;
            if (br > 0) {
                *out_ret = -1;
                return 1;
            }
            return 0;
        }
        case _PyTRACE_TPL_MISS:
            inl_block(be)->term = MJ_TERM_JUMP;
            inl_block(be)->succ[0] = bail_miss;
            *out_ret = -1;
            return 1;
        case _PyTRACE_TPL_EXIT:
            *out_ret = iwc_expand_exit(iwc, be, op, bail_interp);
            return *out_ret == -2 ? -1 : 1;
        default:
            ic->m->failed = 1;
            return -1;
    }
}

/* Expand a Mode-1 non-materializing builtin call word (str.startswith/endswith,
 * len, isinstance, dict.get, list.append, list.pop) using the single-owner
 * intrinsic dispatcher in method_special_calls.c with cold materialization on
 * any guard miss / fallback. */
static int32_t
inl_expand_builtin_word(MJInlineCtx *ic, MJBlockEmit *be, uint32_t cw)
{
    const MJInlinePlan *plan = ic->plan;
    MJMethod *m = ic->m;
    const _PyIRWord *head = &plan->exec->words[cw];
    int eff_h = (int)plan->eff_handler[cw];
    int arm = _PyIR_DeclaredArm(eff_h);
    int dst_slot = (int)IR_A(head[0]);
    int fn_slot = (int)IR_B(head[0]);
    int fn_local = (head[0] & IR_F_LOCAL_B) != 0;
    int has_self = _PyIR_CallHasSelf(head[0]);
    int total = (int)IR_C(head[0]);
    const _PyFbHeader *fh = _PyIR_FbEntry(plan->exec->words, (uint32_t)IR_D(head[0]));
    const _PyFbCall *cfb = (const _PyFbCall *)fh;

    /* Ensure ample guard headroom in the current block before emitting the
     * builtin's guards and intrinsic fast path. */
    if (inl_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 32) {
        int32_t fresh_bid = _PyMethodJit_NewBlock(m, -1, 0);
        if (fresh_bid < 0) {
            return -2;
        }
        inl_block(be)->term = MJ_TERM_JUMP;
        inl_block(be)->succ[0] = fresh_bid;
        MJEbbState *ebb = be->ebb;
        _PyMethodJit_BeInit(be, m, fresh_bid, ic->root_call_w, MJ_FRAME_LIVE, ebb);
        inl_invalidate_ssa_cache(ic);
    }

    int32_t mat_miss = _PyMethodInline_GetMatResume(ic, cw, 1);
    int32_t mat_interp = _PyMethodInline_GetMatResume(ic, cw, 0);
    int32_t ok_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (mat_miss < 0 || mat_interp < 0 || ok_bid < 0) {
        return -2;
    }
    int16_t ok_pslot = inl_alloc_tpl(ic);

    uint16_t call_op = 0;
    _PyJitRef args[4];
    int nargs = 0;
    int32_t err_tgt = mat_miss;

    if (arm == ROP_HANDLER_Call_Bound1 || arm == ROP_HANDLER_Call_Bound2) {
        if (has_self) {
            _PyJitRef self_m = _PyMethodInline_ReadVSlot(
                ic, be, _PyIR_CallOperand(head, 0));
            _PyJitRef sp = _PyMethodJit_BeEmitUnary(
                be, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, self_m);
            _PyJitRef sa = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_SameBool, _PyJIT_REP_BOOL,
                sp, _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0));
            if (_PyMethodJit_BeEmitGuard(be, sa, mat_miss) < 0) {
                return -2;
            }
        }
        _PyJitRef fn_v = _PyMethodInline_ReadVSlot(ic, be, fn_slot);
        _PyJitRef cb_args[2] = {
            fn_v,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)cfb->bound.def),
        };
        _PyJitRef cb_ok = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_call_CalleeBound, _PyJIT_REP_BOOL, 0, 0, cb_args, 2);
        if (_PyMethodJit_BeEmitGuard(be, cb_ok, mat_miss) < 0) {
            return -2;
        }
        args[0] = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                       (int64_t)(uintptr_t)cfb->bound.binding);
        args[1] = _PyMethodInline_ReadVSlot(
            ic, be, _PyIR_CallOperand(head, has_self + 0));
        if (arm == ROP_HANDLER_Call_Bound1) {
            call_op = _PyJIT_OP_call_Bound1;
            nargs = 2;
        }
        else {
            args[2] = _PyMethodInline_ReadVSlot(
                ic, be, _PyIR_CallOperand(head, has_self + 1));
            call_op = _PyJIT_OP_call_Bound2;
            nargs = 3;
        }
    }
    else if (arm == ROP_HANDLER_Call_BoundMethod2) {
        _PyJitRef self_m = _PyMethodInline_ReadVSlot(
            ic, be, _PyIR_CallOperand(head, 0));
        _PyJitRef sp = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, self_m);
        if (_PyMethodJit_BeEmitGuard(be, sp, mat_miss) < 0) {
            return -2;
        }
        _PyJitRef fn_v = _PyMethodInline_ReadVSlot(ic, be, fn_slot);
        _PyJitRef cb_args[2] = {
            fn_v,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)cfb->bound.def),
        };
        _PyJitRef cb_ok = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_call_CalleeBoundMethod, _PyJIT_REP_BOOL,
            0, 0, cb_args, 2);
        if (_PyMethodJit_BeEmitGuard(be, cb_ok, mat_miss) < 0) {
            return -2;
        }
        call_op = _PyJIT_OP_call_BoundMethod2;
        nargs = 3;
        args[0] = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                       (int64_t)(uintptr_t)cfb->bound.binding);
        args[1] = self_m;
        args[2] = _PyMethodInline_ReadVSlot(ic, be, _PyIR_CallOperand(head, 1));
    }
    else if (arm == ROP_HANDLER_Call_BuiltinClass) {
        _PyJitRef fn_v = _PyMethodInline_ReadVSlot(ic, be, fn_slot);
        call_op = _PyJIT_OP_call_ClassValues;
        nargs = 4;
        args[0] = _PyMethodJit_BeThread(be);
        args[1] = _PyMethodJit_BeFrame(be);
        args[2] = fn_v;
        args[3] = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)head);
        err_tgt = mat_interp;
    }
    else {
        int arg_n = total - 1;
        _PyJitRef fn_v = _PyMethodInline_ReadVSlot(ic, be, fn_slot);
        _PyJitRef fn_o;
        if (_PyMethodInline_GuardAsObject(be, fn_v, mat_miss, &fn_o) < 0) {
            return -2;
        }
        _PyJitRef ftp = _PyMethodJit_BeLoadFieldCached(
            be, fn_o, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        _PyJitRef is_md = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, ftp,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)&PyMethodDescr_Type));
        if (_PyMethodJit_BeEmitGuard(be, is_md, mat_miss) < 0) {
            return -2;
        }
        _PyJitRef ml = _PyMethodJit_BeLoadAtOff(
            be, fn_o, (int64_t)offsetof(PyMethodDescrObject, d_method),
            _PyJIT_REP_PTR);
        _PyJitRef meth = _PyMethodJit_BeLoadAtOff(
            be, ml, (int64_t)offsetof(PyMethodDef, ml_meth), _PyJIT_REP_PTR);
        _PyJitRef self_v = _PyMethodInline_ReadVSlot(
            ic, be, _PyIR_CallOperand(head, 0));
        if (has_self) {
            _PyJitRef sp = _PyMethodJit_BeEmitUnary(
                be, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, self_v);
            if (_PyMethodJit_BeEmitGuard(be, sp, mat_interp) < 0) {
                return -2;
            }
        }
        call_op = (uint16_t)(_PyJIT_OP_call_CValue0 + arg_n);
        nargs = 2 + arg_n;
        args[0] = meth;
        args[1] = self_v;
        for (int i = 0; i < arg_n; i++) {
            args[2 + i] = _PyMethodInline_ReadVSlot(
                ic, be, _PyIR_CallOperand(head, 1 + i));
        }
        err_tgt = mat_interp;
    }

    MJInlineSite site = {
        .m = m,
        .words = plan->exec->words,
        .word_idx = cw,
        .py_word = ic->root_call_w,
        .handler = (uint16_t)eff_h,
        .ic = ic,
    };
    int32_t succ[MJ_MAX_CASES] = { ok_bid, err_tgt, -1 };
    int16_t pslot[MJ_MAX_CASES] = { ok_pslot, -1, -1 };
    int16_t sslot[MJ_MAX_CASES] = { -1, -1, -1 };
    int handled = _PyMethodJit_TryInlineCasesOp(
        &site, ic->next_tpl_slot, be, call_op, args, nargs, 2, fh,
        succ, pslot, sslot);
    if (handled < 0) {
        return -2;
    }
    if (handled == 0) {
        inl_block(be)->term = MJ_TERM_JUMP;
        inl_block(be)->succ[0] = mat_interp;
        return -1;
    }

    MJEbbState *ebb = be->ebb;
    _PyMethodJit_BeInit(be, m, ok_bid, ic->root_call_w, MJ_FRAME_LIVE, ebb);
    inl_invalidate_ssa_cache(ic);
    _PyJitRef res = _PyMethodJit_BeLoadTpl(be, (uint16_t)ok_pslot, _PyJIT_REP_WORD);
    _PyJitRef old_dst = _PyMethodInline_ReadVSlot(ic, be, dst_slot);
    _PyMethodInline_WriteVSlot(ic, be, dst_slot, res);

    _PyJitRef closes[MJ_INLINE_MAX_ARGS + 2];
    int closed_slots[MJ_INLINE_MAX_ARGS + 2];
    int ncloses = 0;
    _PyJitRef zero_w = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
    if (!fn_local && fn_slot != dst_slot) {
        closes[ncloses] = _PyMethodInline_ReadVSlot(ic, be, fn_slot);
        closed_slots[ncloses++] = fn_slot;
        _PyMethodInline_WriteVSlot(ic, be, fn_slot, zero_w);
    }
    int nops = _PyIR_CallSlotOperands(head[0]);
    for (int oi = 0; oi < nops; oi++) {
        if (_PyIR_CallOperandIsLocal(head, oi)) {
            continue;
        }
        int sl = _PyIR_CallOperand(head, oi);
        if (sl == dst_slot) {
            continue;
        }
        int dup = 0;
        for (int ci = 0; ci < ncloses; ci++) {
            if (closed_slots[ci] == sl) {
                dup = 1;
                break;
            }
        }
        if (dup) {
            continue;
        }
        closes[ncloses] = _PyMethodInline_ReadVSlot(ic, be, sl);
        closed_slots[ncloses++] = sl;
        _PyMethodInline_WriteVSlot(ic, be, sl, zero_w);
    }
    _PyMethodJit_BeCloseEx(be, old_dst, 1);
    for (int i = ncloses - 1; i >= 0; i--) {
        _PyMethodJit_BeCloseEx(be, closes[i], 1);
    }
    if (m->failed) {
        return -2;
    }
    uint32_t nw = cw + plan->wlen[cw];
    if (plan->leader[nw]) {
        inl_block(be)->term = MJ_TERM_JUMP;
        inl_block(be)->succ[0] = ic->word_bid[nw];
        return -1;
    }
    return (int32_t)nw;
}

static int
inl_emit_set_contains_epilogue(MJInlineCtx *ic, int32_t bid,
                               int slot_x, int local_x,
                               int slot_y, int local_y,
                               int32_t dest_bid)
{
    MJBlockEmit ebe;
    _PyMethodJit_BeInit(&ebe, ic->m, bid, ic->root_call_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef own_x = _PyJIT_NO_REF;
    _PyJitRef own_y = _PyJIT_NO_REF;
    _PyJitRef zero_w = _PyMethodJit_BeConst(&ebe, _PyJIT_REP_WORD, 0);
    if (!local_x) {
        assert(ic->vslot_tpl[slot_x] >= 0);
        own_x = _PyMethodJit_BeLoadTpl(
            &ebe, (uint16_t)ic->vslot_tpl[slot_x], _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreTpl(
            &ebe, (uint16_t)ic->vslot_tpl[slot_x], zero_w);
    }
    if (!local_y) {
        assert(ic->vslot_tpl[slot_y] >= 0);
        own_y = _PyMethodJit_BeLoadTpl(
            &ebe, (uint16_t)ic->vslot_tpl[slot_y], _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreTpl(
            &ebe, (uint16_t)ic->vslot_tpl[slot_y], zero_w);
    }
    if (own_y != _PyJIT_NO_REF) {
        _PyMethodJit_BeCloseEx(&ebe, own_y, 1);
    }
    if (own_x != _PyJIT_NO_REF) {
        _PyMethodJit_BeCloseEx(&ebe, own_x, 1);
    }
    inl_block(&ebe)->term = MJ_TERM_JUMP;
    inl_block(&ebe)->succ[0] = dest_bid;
    return ic->m->failed ? -1 : 0;
}

#if defined(_Py_COMPACT_ASCII_OBJECT) && !defined(WORDS_BIGENDIAN)
/* Emit O(1) 1-char ASCII bitmap check matching Objects/setobject.c
 * set_contains_ascii_lookup (MASK128 in smalltable[0..1], MASK64 in finger).
 * Branches to yes_bid/no_bid directly with 0 collisions and 0 materialization. */
static int
inl_emit_set_ascii_fastpath(MJInlineCtx *ic, MJBlockEmit *be,
                            _PyJitRef so, _PyJitRef x_obj,
                            int32_t yes_bid, int32_t no_bid,
                            int32_t probe0_bid)
{
    static_assert(sizeof(PyASCIIObject) == 32,
                  "Mode-1 set ASCII fast path assumes 32B PyASCIIObject");
    MJMethod *m = ic->m;
    const uint16_t ready_bit = (uint16_t)(2u << _Py_SET_ASCII_STATE_SHIFT);
    const uint16_t mask128 = (uint16_t)(3u << _Py_SET_ASCII_STATE_SHIFT);

    _PyJitRef sflags = _PyMethodJit_BeLoadU16At(
        be, so, (int64_t)offsetof(PyObject, ob_flags));
    _PyJitRef state = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, sflags,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_Py_SET_ASCII_STATE_MASK));
    _PyJitRef rbit = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, state,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)ready_bit));
    _PyJitRef is_ready = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, rbit,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(be, is_ready, probe0_bid) < 0) {
        return -1;
    }

    /* Any non-1-char or non-compact-ASCII str cannot match a MASK64/MASK128 set. */
    _PyJitRef xlen = _PyMethodJit_BeLoadAtOff(
        be, x_obj, (int64_t)offsetof(PyASCIIObject, length), _PyJIT_REP_I64);
    _PyJitRef len1 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, xlen,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    if (_PyMethodJit_BeEmitGuard(be, len1, no_bid) < 0) {
        return -1;
    }
    if (be_guard_compact_ascii(be, x_obj, no_bid) < 0) {
        return -1;
    }

    int32_t m128_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t m64_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (m128_bid < 0 || m64_bid < 0 || *ic->next_tpl_slot + 2u > MJ_EBB_MAX_TPL) {
        m->failed = 1;
        return -1;
    }
    uint16_t so_slot = (*ic->next_tpl_slot)++;
    uint16_t ch_slot = (*ic->next_tpl_slot)++;
    if ((uint32_t)*ic->next_tpl_slot > m->max_tpl_slots) {
        m->max_tpl_slots = (uint32_t)*ic->next_tpl_slot;
    }
    _PyJitRef ch = _PyMethodJit_BeLoadU8At(be, x_obj, (int64_t)sizeof(PyASCIIObject));
    _PyMethodJit_BeStoreTpl(be, so_slot, so);
    _PyMethodJit_BeStoreTpl(be, ch_slot, ch);
    _PyJitRef is_m128 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, state,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)mask128));
    inl_block(be)->term = MJ_TERM_BRANCH;
    inl_block(be)->u.branch.cond = is_m128;
    inl_block(be)->succ[0] = m128_bid;
    inl_block(be)->succ[1] = m64_bid;

    /* MASK128: word = *(uint64_t *)((char *)&so->smalltable[0] + ((ch >> 6) << 3)) */
    MJBlockEmit b128;
    _PyMethodJit_BeInit(&b128, m, m128_bid, ic->root_call_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef s128 = _PyMethodJit_BeLoadTpl(&b128, so_slot, _PyJIT_REP_PTR);
    _PyJitRef c128 = _PyMethodJit_BeLoadTpl(&b128, ch_slot, _PyJIT_REP_I64);
    _PyJitRef widx = _PyMethodJit_BeEmitBinop(
        &b128, _PyJIT_OP_arith_Shr, _PyJIT_REP_I64, c128,
        _PyMethodJit_BeConst(&b128, _PyJIT_REP_I64, 6));
    _PyJitRef woff = _PyMethodJit_BeEmitBinop(
        &b128, _PyJIT_OP_arith_Shl, _PyJIT_REP_I64, widx,
        _PyMethodJit_BeConst(&b128, _PyJIT_REP_I64, 3));
    _PyJitRef stbl = _PyMethodJit_BeEmitBinop(
        &b128, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, s128,
        _PyMethodJit_BeConst(&b128, _PyJIT_REP_I64,
                             (int64_t)offsetof(PySetObject, smalltable)));
    _PyJitRef wptr = _PyMethodJit_BeEmitBinop(
        &b128, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, stbl, woff);
    _PyJitRef w128 = _PyMethodJit_BeLoadAtOff(&b128, wptr, 0, _PyJIT_REP_I64);
    _PyJitRef sh128 = _PyMethodJit_BeEmitBinop(
        &b128, _PyJIT_OP_arith_And, _PyJIT_REP_I64, c128,
        _PyMethodJit_BeConst(&b128, _PyJIT_REP_I64, 63));
    _PyJitRef bit128 = _PyMethodJit_BeEmitBinop(
        &b128, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
        _PyMethodJit_BeEmitBinop(&b128, _PyJIT_OP_arith_Shr, _PyJIT_REP_I64, w128, sh128),
        _PyMethodJit_BeConst(&b128, _PyJIT_REP_I64, 1));
    _PyJitRef hit128 = _PyMethodJit_BeEmitBinop(
        &b128, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, bit128,
        _PyMethodJit_BeConst(&b128, _PyJIT_REP_I64, 0));
    inl_block(&b128)->term = MJ_TERM_BRANCH;
    inl_block(&b128)->u.branch.cond = hit128;
    inl_block(&b128)->succ[0] = yes_bid;
    inl_block(&b128)->succ[1] = no_bid;

    /* MASK64: if ch >= 64 -> no_bid; else (so->finger >> ch) & 1 */
    MJBlockEmit b64;
    _PyMethodJit_BeInit(&b64, m, m64_bid, ic->root_call_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef s64 = _PyMethodJit_BeLoadTpl(&b64, so_slot, _PyJIT_REP_PTR);
    _PyJitRef c64 = _PyMethodJit_BeLoadTpl(&b64, ch_slot, _PyJIT_REP_I64);
    _PyJitRef lt64 = _PyMethodJit_BeEmitBinop(
        &b64, _PyJIT_OP_arith_LtU, _PyJIT_REP_BOOL, c64,
        _PyMethodJit_BeConst(&b64, _PyJIT_REP_I64, 64));
    if (_PyMethodJit_BeEmitGuard(&b64, lt64, no_bid) < 0) {
        return -1;
    }
    _PyJitRef w64 = _PyMethodJit_BeLoadAtOff(
        &b64, s64, (int64_t)offsetof(PySetObject, finger), _PyJIT_REP_I64);
    _PyJitRef bit64 = _PyMethodJit_BeEmitBinop(
        &b64, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
        _PyMethodJit_BeEmitBinop(&b64, _PyJIT_OP_arith_Shr, _PyJIT_REP_I64, w64, c64),
        _PyMethodJit_BeConst(&b64, _PyJIT_REP_I64, 1));
    _PyJitRef hit64 = _PyMethodJit_BeEmitBinop(
        &b64, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, bit64,
        _PyMethodJit_BeConst(&b64, _PyJIT_REP_I64, 0));
    inl_block(&b64)->term = MJ_TERM_BRANCH;
    inl_block(&b64)->u.branch.cond = hit64;
    inl_block(&b64)->succ[0] = yes_bid;
    inl_block(&b64)->succ[1] = no_bid;
    return m->failed ? -1 : 0;
}
#endif

static int32_t
inl_expand_testbranch_set_contains(MJInlineCtx *ic, MJBlockEmit *be,
                                   uint32_t cw, int eff_h)
{
    MJMethod *m = ic->m;
    const MJInlinePlan *plan = ic->plan;
    _PyIRWord w0 = plan->exec->words[cw];
    int slot_x = (int)IR_A(w0);
    int slot_y = (int)IR_B(w0);
    int local_x = (eff_h == ROP_HANDLER_TestBranch_Set_CONTAINS) &&
                  ((w0 & IR_F_LOCAL_A) != 0);
    int local_y = (eff_h == ROP_HANDLER_TestBranch_Set_CONTAINS) &&
                  ((w0 & IR_F_LOCAL_B) != 0);
    int want_hit = (int)(((uint32_t)IR_C(w0) >> 3) & 1u);
    int tgt = _PyIR_StaticTarget(plan->exec->words, cw);
    uint32_t fall_w = cw + plan->wlen[cw];
    int32_t tgt_bid = ic->word_bid[tgt];
    int32_t fall_bid = ic->word_bid[fall_w];
    int32_t bail_miss = _PyMethodInline_GetMatResume(ic, cw, 1);
    int32_t bail_interp = _PyMethodInline_GetMatResume(ic, cw, 0);
    int32_t yes_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t no_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t miss0_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (bail_miss < 0 || bail_interp < 0 ||
        yes_bid < 0 || no_bid < 0 || miss0_bid < 0 ||
        *ic->next_tpl_slot >= MJ_EBB_MAX_TPL) {
        m->failed = 1;
        return -2;
    }
    uint16_t ekey_slot = (*ic->next_tpl_slot)++;
    if ((uint32_t)ekey_slot + 1u > m->max_tpl_slots) {
        m->max_tpl_slots = (uint32_t)ekey_slot + 1u;
    }
    if (inl_emit_set_contains_epilogue(ic, yes_bid, slot_x, local_x,
                                       slot_y, local_y,
                                       want_hit ? tgt_bid : fall_bid) < 0 ||
        inl_emit_set_contains_epilogue(ic, no_bid, slot_x, local_x,
                                       slot_y, local_y,
                                       want_hit ? fall_bid : tgt_bid) < 0) {
        return -2;
    }
    _PyJitRef xv = _PyMethodInline_ReadVSlot(ic, be, slot_x);
    _PyJitRef yv = _PyMethodInline_ReadVSlot(ic, be, slot_y);
    /* Inline exact set/frozenset check (avoids C call to _PyRop_ExactAnySet). */
    _PyJitRef so;
    if (_PyMethodInline_GuardAsObject(be, yv, bail_miss, &so) < 0) {
        return -2;
    }
    _PyJitRef ytp = _PyMethodJit_BeLoadFieldCached(
        be, so, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef is_fset = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, ytp,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyFrozenSet_Type));
    _PyJitRef is_set = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, ytp,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PySet_Type));
    _PyJitRef any_set = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, is_fset, is_set);
    if (_PyMethodJit_BeEmitGuard(be, any_set, bail_miss) < 0) {
        return -2;
    }
    _PyJitRef x_obj;
    if (_PyMethodInline_GuardAsObject(be, xv, bail_interp, &x_obj) < 0) {
        return -2;
    }
    _PyJitRef xtp = _PyMethodJit_BeLoadFieldCached(
        be, x_obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef is_str = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        xtp, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                  (int64_t)(uintptr_t)&PyUnicode_Type));
    if (_PyMethodJit_BeEmitGuard(be, is_str, bail_interp) < 0) {
        return -2;
    }

    MJBlockEmit pbe_storage;
    MJBlockEmit *pbe = be;
    _PyJitRef p_so = so;
    _PyJitRef p_xobj = x_obj;
    _PyJitRef p_xv = xv;
#if defined(_Py_COMPACT_ASCII_OBJECT) && !defined(WORDS_BIGENDIAN)
    if (mj_has_compact_ascii_layout()) {
        int32_t probe0_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (probe0_bid < 0) {
            return -2;
        }
        if (inl_emit_set_ascii_fastpath(ic, be, so, x_obj, yes_bid, no_bid,
                                        probe0_bid) < 0) {
            return -2;
        }
        _PyMethodJit_BeInit(&pbe_storage, m, probe0_bid, ic->root_call_w,
                            MJ_FRAME_LIVE, NULL);
        pbe = &pbe_storage;
        p_xv = _PyMethodInline_LoadVSlotFresh(ic, pbe, slot_x);
        _PyJitRef pyv = _PyMethodInline_LoadVSlotFresh(ic, pbe, slot_y);
        if (m->failed) {
            return -2;
        }
        p_xobj = _PyMethodJit_BeEmitUnary(pbe, _PyJIT_OP_val_AsObject,
                                          _PyJIT_REP_PTR, p_xv);
        p_so = _PyMethodJit_BeEmitUnary(pbe, _PyJIT_OP_val_AsObject,
                                        _PyJIT_REP_PTR, pyv);
    }
#endif
    _PyJitRef hash = _PyMethodJit_BeLoadAtOff(
        pbe, p_xobj, (int64_t)offsetof(PyASCIIObject, hash), _PyJIT_REP_I64);
    _PyJitRef has_hash = _PyMethodJit_BeEmitBinop(
        pbe, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        hash, _PyMethodJit_BeConst(pbe, _PyJIT_REP_I64, -1));
    if (_PyMethodJit_BeEmitGuard(pbe, has_hash, bail_interp) < 0) {
        return -2;
    }
    static_assert(sizeof(setentry) == 16, "Mode-1 set probe assumes 16B setentry");
    _PyJitRef mask = _PyMethodJit_BeLoadAtOff(
        pbe, p_so, (int64_t)offsetof(PySetObject, mask), _PyJIT_REP_I64);
    _PyJitRef table = _PyMethodJit_BeLoadAtOff(
        pbe, p_so, (int64_t)offsetof(PySetObject, table), _PyJIT_REP_PTR);
    _PyJitRef idx = _PyMethodJit_BeEmitBinop(
        pbe, _PyJIT_OP_arith_And, _PyJIT_REP_I64, hash, mask);
    _PyJitRef off = _PyMethodJit_BeEmitBinop(
        pbe, _PyJIT_OP_arith_Shl, _PyJIT_REP_I64,
        idx, _PyMethodJit_BeConst(pbe, _PyJIT_REP_I64, 4));
    _PyJitRef eptr = _PyMethodJit_BeEmitBinop(
        pbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, table, off);
    _PyJitRef ekey = _PyMethodJit_BeLoadAtOff(
        pbe, eptr, (int64_t)offsetof(setentry, key), _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreTpl(pbe, ekey_slot, ekey);
    _PyJitRef hit = _PyMethodJit_BeEmitBinop(
        pbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, ekey, p_xv);
    inl_block(pbe)->term = MJ_TERM_BRANCH;
    inl_block(pbe)->u.branch.cond = hit;
    inl_block(pbe)->succ[0] = yes_bid;
    inl_block(pbe)->succ[1] = miss0_bid;

    MJBlockEmit mbe;
    _PyMethodJit_BeInit(&mbe, m, miss0_bid, ic->root_call_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef mk = _PyMethodJit_BeLoadTpl(&mbe, ekey_slot, _PyJIT_REP_WORD);
    _PyJitRef is_empty = _PyMethodJit_BeEmitBinop(
        &mbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        mk, _PyMethodJit_BeConst(&mbe, _PyJIT_REP_WORD, 0));
    inl_block(&mbe)->term = MJ_TERM_BRANCH;
    inl_block(&mbe)->u.branch.cond = is_empty;
    inl_block(&mbe)->succ[0] = no_bid;
    inl_block(&mbe)->succ[1] = bail_interp;
    return m->failed ? -2 : -1;
}

/* Mode-1 inline expander for Truth.Plain and BranchTruth.Plain_*
 * (None -> False, matching heap-type version -> True, else miss). */
static int32_t
inl_expand_truth_plain(MJInlineCtx *ic, MJBlockEmit *be, uint32_t cw, int eff_h)
{
    MJMethod *m = ic->m;
    const MJInlinePlan *plan = ic->plan;
    _PyIRWord head = plan->exec->words[cw];
    int is_branch = (eff_h != ROP_HANDLER_Truth_Plain);
    int dst_slot = is_branch ? -1 : (int)IR_A(head);
    int val_slot = is_branch ? (int)IR_A(head) : (int)IR_B(head);
    int val_local = is_branch ? ((head & IR_F_LOCAL_A) != 0)
                              : ((head & IR_F_LOCAL_B) != 0);
    int invert = is_branch ? 0 : (int)(IR_C(head) & 1u);
    uint32_t fb_idx = is_branch ? (uint32_t)IR_B(head) : (uint32_t)IR_D(head);
    const _PyFbUnary *ufb = (const _PyFbUnary *)_PyIR_FbEntry(
        plan->exec->words, fb_idx);

    int32_t bail_miss = _PyMethodInline_GetMatResume(ic, cw, 1);
    int32_t none_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t obj_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (bail_miss < 0 || none_bid < 0 || obj_bid < 0) {
        return -2;
    }
    uint32_t next_w = cw + plan->wlen[cw];
    int32_t next_bid = ic->word_bid[next_w];
    int32_t tgt_bid = is_branch
        ? ic->word_bid[_PyIR_StaticTarget(plan->exec->words, cw)]
        : -1;
    int32_t none_succ = is_branch
        ? ((eff_h == ROP_HANDLER_BranchTruth_Plain_BRANCH_IF_FALSE) ? tgt_bid : next_bid)
        : next_bid;
    int32_t obj_succ = is_branch
        ? ((eff_h == ROP_HANDLER_BranchTruth_Plain_BRANCH_IF_FALSE) ? next_bid : tgt_bid)
        : next_bid;

    _PyJitRef v = _PyMethodInline_ReadVSlot(ic, be, val_slot);
    _PyJitRef is_none = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_ExactNone, _PyJIT_REP_BOOL, v);
    inl_block(be)->term = MJ_TERM_BRANCH;
    inl_block(be)->u.branch.cond = is_none;
    inl_block(be)->succ[0] = none_bid;
    inl_block(be)->succ[1] = obj_bid;

    /* Arm 0: value is None */
    MJBlockEmit nbe;
    _PyMethodJit_BeInit(&nbe, m, none_bid, ic->root_call_w, MJ_FRAME_LIVE, NULL);
    inl_invalidate_ssa_cache(ic);
    if (!val_local) {
        _PyJitRef tv = _PyMethodInline_ReadVSlot(ic, &nbe, val_slot);
        _PyMethodInline_WriteVSlot(ic, &nbe, val_slot,
                                   _PyMethodJit_BeConst(&nbe, _PyJIT_REP_WORD, 0));
        _PyMethodJit_BeCloseEx(&nbe, tv, 1);
    }
    if (!is_branch) {
        _PyJitRef res = _PyMethodJit_BeConst(
            &nbe, _PyJIT_REP_WORD,
            (int64_t)_PyValue_Word(invert ? PyValue_True : PyValue_False));
        _PyJitRef old_dst = _PyMethodInline_ReadVSlot(ic, &nbe, dst_slot);
        _PyMethodInline_WriteVSlot(ic, &nbe, dst_slot, res);
        _PyMethodJit_BeCloseEx(&nbe, old_dst, 1);
    }
    inl_block(&nbe)->term = MJ_TERM_JUMP;
    inl_block(&nbe)->succ[0] = none_succ;

    /* Arm 1: value must be heap-type instance matching ufb->type_version */
    MJBlockEmit obe;
    _PyMethodJit_BeInit(&obe, m, obj_bid, ic->root_call_w, MJ_FRAME_LIVE, NULL);
    inl_invalidate_ssa_cache(ic);
    _PyJitRef ov = _PyMethodInline_ReadVSlot(ic, &obe, val_slot);
    _PyJitRef obj;
    if (_PyMethodInline_GuardAsObject(&obe, ov, bail_miss, &obj) < 0) {
        return -2;
    }
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &obe, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef tv = _PyMethodJit_BeLoadFieldCached(
        &obe, tp, _PyJIT_FIELD_Type_version, _PyJIT_REP_I64, -1);
    _PyJitRef tv_ok = _PyMethodJit_BeEmitBinop(
        &obe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        tv, _PyMethodJit_BeConst(&obe, _PyJIT_REP_I64, (int64_t)ufb->type_version));
    if (_PyMethodJit_BeEmitGuard(&obe, tv_ok, bail_miss) < 0) {
        return -2;
    }
    _PyJitRef flags = _PyMethodJit_BeLoadFieldCached(
        &obe, tp, _PyJIT_FIELD_Type_flags, _PyJIT_REP_I64, -1);
    _PyJitRef heap_bits = _PyMethodJit_BeEmitBinop(
        &obe, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
        flags, _PyMethodJit_BeConst(&obe, _PyJIT_REP_I64, (int64_t)Py_TPFLAGS_HEAPTYPE));
    _PyJitRef is_heap = _PyMethodJit_BeEmitBinop(
        &obe, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        heap_bits, _PyMethodJit_BeConst(&obe, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(&obe, is_heap, bail_miss) < 0) {
        return -2;
    }
    _PyJitRef taken_ov = _PyJIT_NO_REF;
    if (!val_local) {
        taken_ov = ov;
        _PyMethodInline_WriteVSlot(ic, &obe, val_slot,
                                   _PyMethodJit_BeConst(&obe, _PyJIT_REP_WORD, 0));
    }
    if (!is_branch) {
        _PyJitRef res = _PyMethodJit_BeConst(
            &obe, _PyJIT_REP_WORD,
            (int64_t)_PyValue_Word(invert ? PyValue_False : PyValue_True));
        _PyJitRef old_dst = _PyMethodInline_ReadVSlot(ic, &obe, dst_slot);
        _PyMethodInline_WriteVSlot(ic, &obe, dst_slot, res);
        if (taken_ov != _PyJIT_NO_REF) {
            _PyMethodJit_BeCloseEx(&obe, taken_ov, 1);
        }
        _PyMethodJit_BeCloseEx(&obe, old_dst, 1);
    }
    else if (taken_ov != _PyJIT_NO_REF) {
        _PyMethodJit_BeCloseEx(&obe, taken_ov, 1);
    }
    inl_block(&obe)->term = MJ_TERM_JUMP;
    inl_block(&obe)->succ[0] = obj_succ;
    return m->failed ? -2 : -1;
}

/* Expand one callee word cw into *be (works for both Mode 0 and Mode 1).
 * Returns >= 0 next callee word if straight-line, -1 if terminated, -2 on error. */
int32_t
_PyMethodInline_ExpandWord(MJInlineCtx *ic, MJBlockEmit *be, uint32_t cw)
{
    const MJInlinePlan *plan = ic->plan;
    int owned = plan->use_owned;
    int eff_h = plan->eff_handler[cw];
    if (plan->is_builtin_call[cw]) {
        return inl_expand_builtin_word(ic, be, cw);
    }
    if (eff_h == ROP_HANDLER_Resume_Warm || eff_h == ROP_HANDLER_Resume_Poll) {
        if (cw != plan->start_w || (plan->has_loop && plan->loop_hdr_w == cw)) {
            int32_t bail = owned
                ? _PyMethodInline_GetMatResume(ic, cw, 0) : ic->fallback_bid;
            if (bail < 0) {
                return -2;
            }
            _PyJitRef tstate = _PyMethodJit_BeThread(be);
            _PyJitRef brk = _PyMethodJit_BeLoadFieldCached(
                be, tstate, _PyJIT_FIELD_Thread_eval_breaker, _PyJIT_REP_I64, -1);
            _PyJitRef fn = _PyMethodInline_GetCalleeFunc(ic, be);
            _PyJitRef ccode = _PyMethodJit_BeLoadFieldCached(
                be, fn, _PyJIT_FIELD_Function_code, _PyJIT_REP_PTR, -1);
            _PyJitRef cver = _PyMethodJit_BeLoadAtOff(
                be, ccode,
                (int64_t)offsetof(PyCodeObject, _co_instrumentation_version),
                _PyJIT_REP_I64);
            _PyJitRef mon_ok = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, brk, cver);
            if (_PyMethodJit_BeEmitGuard(be, mon_ok, bail) < 0) {
                return -2;
            }
        }
        uint32_t nw = cw + plan->wlen[cw];
        if (plan->leader[nw]) {
            inl_block(be)->term = MJ_TERM_JUMP;
            inl_block(be)->succ[0] = ic->word_bid[nw];
            return -1;
        }
        return (int32_t)nw;
    }
    if (eff_h == ROP_HANDLER_Jump_Direct) {
        int tgt = _PyIR_StaticTarget(plan->exec->words, cw);
        inl_block(be)->term = MJ_TERM_JUMP;
        inl_block(be)->succ[0] = ic->word_bid[tgt];
        return -1;
    }
    if (eff_h == ROP_HANDLER_Jump_Warm || eff_h == ROP_HANDLER_Jump_Poll) {
        int tgt = _PyIR_StaticTarget(plan->exec->words, cw);
        int32_t poll_mat = _PyMethodInline_GetMatResume(ic, cw, 0);
        if (poll_mat < 0) {
            return -2;
        }
        _PyJitRef tstate = _PyMethodJit_BeThread(be);
        _PyJitRef a_brk[1] = {tstate};
        _PyJitIns ins_brk = {
            .op = _PyJIT_OP_obj_LoadField, .rep = _PyJIT_REP_I64, .nargs = 1,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
            .field = _PyJIT_FIELD_Thread_eval_breaker, .imm = -1,
        };
        _PyJitRef breaker = _PyMethodJit_BeEmit(be, &ins_brk, a_brk);
        _PyJitRef ev = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
            breaker, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_PY_EVAL_EVENTS_MASK));
        _PyJitRef ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            ev, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
        if (_PyMethodJit_BeEmitGuard(be, ok, poll_mat) < 0) {
            return -2;
        }
        inl_block(be)->term = MJ_TERM_JUMP;
        inl_block(be)->succ[0] = ic->word_bid[tgt];
        return -1;
    }
    if (eff_h == ROP_HANDLER_Truth_Plain ||
        eff_h == ROP_HANDLER_BranchTruth_Plain_BRANCH_IF_FALSE ||
        eff_h == ROP_HANDLER_BranchTruth_Plain_BRANCH_IF_TRUE) {
        return inl_expand_truth_plain(ic, be, cw, eff_h);
    }
    if (eff_h == ROP_HANDLER_TestBranch_Set_CONTAINS ||
        eff_h == ROP_HANDLER_TestBranch_Set_CONTAINS_TT) {
        return inl_expand_testbranch_set_contains(ic, be, cw, eff_h);
    }
    if (eff_h == ROP_HANDLER_GetAttr_PointerSlot) {
        int32_t bail_miss = owned ? _PyMethodInline_GetMatResume(ic, cw, 1) : ic->fallback_bid;
        if (bail_miss < 0) {
            return -2;
        }
        _PyIRWord head = plan->exec->words[cw];
        int dst_slot = (int)IR_A(head);
        int obj_slot = (int)IR_B(head);
        int obj_local = (head & IR_F_LOCAL_B) != 0;
        const _PyFbAttr *afb = (const _PyFbAttr *)_PyIR_FbEntry(
            plan->exec->words, (uint32_t)IR_D(head));
        _PyJitRef v = _PyMethodInline_ReadVSlot(ic, be, obj_slot);
        _PyJitRef o;
        if (_PyMethodInline_GuardAsObject(be, v, bail_miss, &o) < 0) {
            return -2;
        }
        _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
            be, o, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        _PyJitRef ver = _PyMethodJit_BeLoadFieldCached(
            be, tp, _PyJIT_FIELD_Type_version, _PyJIT_REP_I64, -1);
        _PyJitRef ver_ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            ver, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)afb->type_version));
        if (_PyMethodJit_BeEmitGuard(be, ver_ok, bail_miss) < 0) {
            return -2;
        }
        _PyJitRef field = _PyMethodJit_BeLoadAtOff(
            be, o, (int64_t)afb->offset, _PyJIT_REP_PTR);
        _PyJitRef pres = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
            field, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
        if (_PyMethodJit_BeEmitGuard(be, pres, bail_miss) < 0) {
            return -2;
        }
        _PyJitRef item = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_FromObject, _PyJIT_REP_WORD, field);
        if (owned) {
            _PyJitRef result = _PyMethodJit_BeDup(be, item);
            _PyJitRef taken_obj = _PyJIT_NO_REF;
            if (!obj_local) {
                taken_obj = v;
                _PyMethodInline_WriteVSlot(ic, be, obj_slot,
                                           _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
            }
            _PyJitRef old_dst = _PyMethodInline_ReadVSlot(ic, be, dst_slot);
            _PyMethodInline_WriteVSlot(ic, be, dst_slot, result);
            if (taken_obj != _PyJIT_NO_REF) {
                _PyMethodJit_BeCloseEx(be, taken_obj, 1);
            }
            _PyMethodJit_BeCloseEx(be, old_dst, 1);
        }
        else {
            _PyMethodInline_WriteVSlot(ic, be, dst_slot, item);
        }
        if (ic->m->failed) {
            return -2;
        }
        uint32_t nw = cw + plan->wlen[cw];
        if (plan->leader[nw]) {
            inl_block(be)->term = MJ_TERM_JUMP;
            inl_block(be)->succ[0] = ic->word_bid[nw];
            return -1;
        }
        return (int32_t)nw;
    }

    InlWordCtx iwc;
    iwc_init(&iwc, ic, cw, eff_h);
    int32_t bail_miss = owned ? _PyMethodInline_GetMatResume(ic, cw, 1) : ic->fallback_bid;
    int32_t bail_interp = owned ? _PyMethodInline_GetMatResume(ic, cw, 0) : ic->fallback_bid;
    if (bail_miss < 0 || bail_interp < 0) {
        return -2;
    }

    int baked = inl_try_baked_global(ic, be, cw, eff_h, bail_miss);
    if (baked < 0) {
        return -2;
    }
    if (baked > 0) {
        uint32_t nw = cw + plan->wlen[cw];
        if (plan->leader[nw]) {
            inl_block(be)->term = MJ_TERM_JUMP;
            inl_block(be)->succ[0] = ic->word_bid[nw];
            return -1;
        }
        return (int32_t)nw;
    }

    int cur_bi = 0;
    int steps = 0;
    while (cur_bi >= 0 && !ic->m->failed && steps++ < iwc.tpl->nblocks) {
        const _PyTraceTplBlock *tb = TPL_BLOCK(iwc.tpl, cur_bi);
        int next_bi = -1;
        for (int i = 0; i < tb->nops && !ic->m->failed; i++) {
            const _PyTraceTplOp *op = TPL_OP(iwc.tpl, tb->ops + i);
            const _PyTraceTplOp *next_op = (i + 1 < tb->nops)
                ? TPL_OP(iwc.tpl, tb->ops + i + 1) : NULL;
            int32_t ret = -2;
            int status = iwc_expand_block_op(
                &iwc, be, op, next_op,
                bail_miss, bail_interp, &next_bi, &ret);
            if (status < 0) {
                return -2;
            }
            if (status == 2) {
                i++;
                continue;
            }
            if (status > 0) {
                return ret;
            }
        }
        cur_bi = next_bi;
    }
    ic->m->failed = 1;
    return -2;
}

/* ---- Mode 0 two-phase AttrWrite.Shape & object-guard helpers ----------- */

int
_PyMethodInline_GuardUncounted(MJInlineCtx *ic, MJBlockEmit *be, _PyJitRef v)
{
    if (be->ebb != NULL && (_PyMethodJit_EbbFlags(be->ebb, v) & MJ_FACT_UNCOUNTED)) {
        return 0;
    }
    _PyJitRef is_int = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_ExactInt, _PyJIT_REP_BOOL, v);
    _PyJitRef is_bool = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_ExactBool, _PyJIT_REP_BOOL, v);
    _PyJitRef is_none = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_ExactNone, _PyJIT_REP_BOOL, v);
    _PyJitRef u01 = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Or, _PyJIT_REP_I64, is_int, is_bool);
    _PyJitRef u012 = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Or, _PyJIT_REP_I64, u01, is_none);
    _PyJitRef ok = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
                                            u012, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    return _PyMethodJit_BeEmitGuard(be, ok, ic->fallback_bid);
}

int
_PyMethodInline_GuardAsObject(MJBlockEmit *be, _PyJitRef word,
                              int32_t fallback_bid, _PyJitRef *out_obj)
{
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_IsObject,
                                                _PyJIT_REP_BOOL, word);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    *out_obj = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                        _PyJIT_REP_PTR, word);
    return 0;
}

int
_PyMethodInline_EmitAttrShapeGuard(MJInlineCtx *ic, MJBlockEmit *be,
                                   _PyJitRef obj_word, uint32_t tv,
                                   uint32_t shape, uint32_t offset,
                                   _PyJitRef *out_slot_base,
                                   _PyJitRef *out_slot_val)
{
    _PyJitRef obj;
    if (_PyMethodInline_GuardAsObject(be, obj_word, ic->fallback_bid, &obj) < 0) {
        return -1;
    }
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef cur_tv = _PyMethodJit_BeLoadFieldCached(
        be, tp, _PyJIT_FIELD_Type_version, _PyJIT_REP_I64, -1);
    _PyJitRef tv_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        cur_tv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)tv));
    if (_PyMethodJit_BeEmitGuard(be, tv_ok, ic->fallback_bid) < 0) {
        return -1;
    }
    if (_PyMethodJit_BeEmitInlineShapeGuard(
            be, obj, tp, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)shape),
            ic->fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef slot_base = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR,
        obj, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)offset));
    _PyJitRef cur_v = _PyMethodJit_BeLoadAtOff(be, slot_base, 0, _PyJIT_REP_WORD);
    _PyJitRef pres = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_Present,
                                              _PyJIT_REP_BOOL, cur_v);
    if (_PyMethodJit_BeEmitGuard(be, pres, ic->fallback_bid) < 0) {
        return -1;
    }
    *out_slot_base = slot_base;
    *out_slot_val = cur_v;
    return ic->m->failed ? -1 : 0;
}

int
_PyMethodInline_EmitAttrPolyShapeGuard(MJInlineCtx *ic, MJBlockEmit *be,
                                       _PyJitRef obj_word,
                                       const _PyFbPolySnap *ps,
                                       _PyJitRef *out_slot_base)
{
    _PyJitRef obj;
    if (_PyMethodInline_GuardAsObject(be, obj_word, ic->fallback_bid, &obj) < 0) {
        return -1;
    }
    _PyJitRef byte_off;
    if (_PyMethodJit_BeEmitPolySnapShapeProbe(be, obj, ps, ic->fallback_bid,
                                              NULL, NULL, &byte_off) < 0) {
        return -1;
    }
    _PyJitRef slot_base = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, obj, byte_off);
    _PyJitRef cur_v = _PyMethodJit_BeLoadAtOff(be, slot_base, 0, _PyJIT_REP_WORD);
    _PyJitRef pres = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_Present,
                                              _PyJIT_REP_BOOL, cur_v);
    if (_PyMethodJit_BeEmitGuard(be, pres, ic->fallback_bid) < 0) {
        return -1;
    }
    *out_slot_base = slot_base;
    return ic->m->failed ? -1 : 0;
}

#endif  /* _PY_JIT_SUPPORTED */
