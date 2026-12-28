/*
 * Virtual-frame slot model, lazy frame materialization, and callee word
 * expansion for the Method-JIT inliner.
 *
 * Expands analyzed callee words directly over caller-owned virtual slots while
 * enforcing alias-safe result publication and slot retirement; any exit that
 * can observe a real _PyInterpreterFrame must materialize the virtual frame
 * first. Profitability analysis lives in inline_plan.c and call-arm commit
 * lives in inline_call.c.
 */

#include "Python.h"
#include "pycore_attr_recipe.h"
#include "pycore_code.h"
#include "pycore_frame.h"
#include "pycore_function.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_pystate.h"
#include "pycore_rop_metadata.h"
#include "jit_intrinsics.h"
#include "jit_ir.h"
#include "jit_method.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "jit_template.h"
#include "inline.h"
#include "lower/sink.h"

/* ---- Virtual-frame slot accessors and materialization blocks ---- */

_PyJitRef
_PyMethodInline_GetCalleeFunc(MJInlineCtx *ic, MJBlockEmit *be)
{
    if (ic->callee_func != _PyJIT_NO_REF) {
        return ic->callee_func;
    }
    assert(ic->func_tpl_slot >= 0);
    _PyJitRef raw = _PyMethodJit_BeLoadTpl(be, jit_tpl_slot((uint16_t)ic->func_tpl_slot), _PyJIT_REP_WORD);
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
            be, fn, JIT_FIELD(Function_code), _PyJIT_REP_PTR, -1);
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
        _PyJitRef r = _PyMethodJit_BeLoadTpl(be, jit_tpl_slot((uint16_t)ic->vslot_tpl[slot]), _PyJIT_REP_WORD);
        ic->vslot[slot] = r;
        return r;
    }
    return _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
}

static inline int inl_close_may_finalize(MJBlockEmit *be, _PyJitRef v);
static inline int inl_close_needs_refdec(MJBlockEmit *be, _PyJitRef v);

void
_PyMethodInline_WriteVSlot(MJInlineCtx *ic, MJBlockEmit *be, int slot, _PyJitRef val)
{
    if (slot < 0 || slot >= (int)ic->plan->nslots) {
        return;
    }
    assert(!ic->borrowing_locked || slot >= 32 ||
           !(ic->borrowed_param_mask & (1u << slot)));
    assert(!ic->plan->use_owned || ic->plan->vslot_touched[slot]);
    ic->plan->vslot_touched[slot] = 1;
    int needs_rc = inl_close_needs_refdec(be, val);
    int may_fin = inl_close_may_finalize(be, val);
    if (needs_rc) {
        ic->vslot_needs_refdec[slot] = 1;
    }
    if (may_fin) {
        ic->vslot_may_finalize[slot] = 1;
    }
    if (slot < 64) {
        uint64_t bit = 1ULL << slot;
        if (!needs_rc) {
            ic->ebb_uncounted_vslots |= bit;
        }
        else {
            ic->ebb_uncounted_vslots &= ~bit;
        }
        if (!may_fin) {
            ic->ebb_nofin_vslots |= bit;
        }
        else {
            ic->ebb_nofin_vslots &= ~bit;
        }
    }
    ic->vslot[slot] = val;
    if (ic->vslot_tpl[slot] >= 0) {
        _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)ic->vslot_tpl[slot]), val);
    }
}

/* Create a cold MJ_TERM_MATERIALIZE block transitioning from origin_cw to
 * resume_cw inside the inlined callee. */
int32_t
_PyMethodInline_NewMatBlock(MJInlineCtx *ic, uint32_t origin_cw,
                            uint32_t resume_cw, uint32_t raise_entry,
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
        ch->next = m->regions.mat_chains;
        m->regions.mat_chains = ch;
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
        md->origin_cw = origin_cw;
        md->resume_cw = resume_cw;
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
        md->origin_cw = origin_cw;
        md->resume_cw = resume_cw;
        md->raise_entry = raise_entry;
        md->return_slot = ic->root_dst_slot;
        md->nslots = ic->plan->nslots;
        md->tpl_base = ic->vframe_tpl_base;
        md->tpl_count = (uint16_t)(2u + ic->plan->nslots);
        md->flags = (uint8_t)(ic->mat_base_flags | extra_flags | MJ_MAT_F_DRAIN);
    }

    int32_t bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (bid < 0) {
        return -1;
    }
    assert(ic->outer_ic == NULL || ic->borrowed_param_mask == 0);
    const MJInlineCtx *borrow_ic = (ic->outer_ic != NULL) ? ic->outer_ic : ic;
    uint32_t bmask = borrow_ic->borrowed_param_mask;
    if (bmask != 0) {
        MJBlockEmit mbe;
        inl_be_init_cw(ic, &mbe, bid, origin_cw, MJ_FRAME_LIVE, NULL);
        for (uint32_t rest = bmask; rest; rest &= rest - 1) {
            int s = __builtin_ctz(rest);
            int16_t tsl = borrow_ic->vslot_tpl[s];
            assert(tsl == (int16_t)(md->tpl_base + 2u + (uint16_t)s));
            _PyJitRef bv = _PyMethodJit_BeLoadTpl(&mbe, jit_tpl_slot((uint16_t)tsl), _PyJIT_REP_WORD);
            _PyJitRef dv = _PyMethodJit_BeDup(&mbe, bv);
            _PyMethodJit_BeStoreTpl(&mbe, jit_tpl_slot((uint16_t)tsl), dv);
        }
        if (m->failed) {
            return -1;
        }
    }
    _PyMethodCfg_SetMaterialize(m, jit_block_id(bid), md, bmask);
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
    *slot = _PyMethodInline_NewMatBlock(ic, cw, cw, 0, fl);
    return *slot;
}

int32_t
_PyMethodInline_GetMatDrain(MJInlineCtx *ic, uint32_t origin_cw,
                            uint32_t resume_cw)
{
    if (origin_cw == resume_cw) {
        return _PyMethodInline_GetMatResume(ic, resume_cw, 0);
    }
    for (uint16_t i = 0; i < ic->nmat_drains; i++) {
        if (ic->mat_drains[i].origin_cw == origin_cw &&
            ic->mat_drains[i].resume_cw == resume_cw)
        {
            return ic->mat_drains[i].bid;
        }
    }
    int32_t bid = _PyMethodInline_NewMatBlock(ic, origin_cw, resume_cw, 0, 0);
    if (bid < 0) {
        return -1;
    }
    if (ic->nmat_drains == ic->mat_drains_cap) {
        uint16_t ncap = ic->mat_drains_cap ? (uint16_t)(ic->mat_drains_cap * 2u) : 8u;
        MJMatDrainEntry *arr = _PyJitZone_Alloc(
            &ic->m->zone, (size_t)ncap * sizeof(*arr));
        if (arr == NULL) {
            ic->m->failed = 1;
            return -1;
        }
        if (ic->nmat_drains > 0) {
            memcpy(arr, ic->mat_drains,
                   (size_t)ic->nmat_drains * sizeof(*arr));
        }
        ic->mat_drains = arr;
        ic->mat_drains_cap = ncap;
    }
    ic->mat_drains[ic->nmat_drains++] = (MJMatDrainEntry){
        .origin_cw = origin_cw,
        .resume_cw = resume_cw,
        .bid = bid,
    };
    return bid;
}

/* ---- Single-word template expander inside virtual frame ---- */

typedef struct {
    MJInlineCtx *ic;
    uint32_t cw;
    uint32_t wlen;
    int handler;
    const _PyJitTpl *tpl;
    const _PyFbHeader *fb;
    int64_t consts[_PyJIT_TPL_NCONSTS];
    uint64_t opd[_PyJIT_TPL_MAX_OPERANDS];
    uint8_t opd_local[_PyJIT_TPL_MAX_OPERANDS];
    _PyJitRef cur_val[_PyJIT_TPL_MAX_VALUES];
    int16_t val_tpl[_PyJIT_TPL_MAX_VALUES];
    uint8_t val_rep[_PyJIT_TPL_MAX_VALUES];
    int8_t val_recipe[_PyJIT_TPL_MAX_VALUES];
    uint8_t val_is_both_inline_int[_PyJIT_TPL_MAX_VALUES];
    uint8_t tb_pure_miss[MJ_INLINE_MAX_TPL_BLOCKS];
    int did_close;
    int saw_mutation;
    MJRecipe recipes[MAX_RECIPES];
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
        _PyJitRef raw = _PyMethodJit_BeLoadTpl(be, jit_tpl_slot((uint16_t)ic->func_tpl_slot), _PyJIT_REP_WORD);
        _PyJitRef fn = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                                _PyJIT_REP_PTR, raw);
        _PyJitRef code = _PyMethodJit_BeLoadFieldCached(
            be, fn, JIT_FIELD(Function_code), _PyJIT_REP_PTR, -1);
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
        return _PyMethodJit_BeLoadTpl(be, jit_tpl_slot((uint16_t)ic->vslot_tpl[slot]), _PyJIT_REP_WORD);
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
inl_close_may_finalize(MJBlockEmit *be, _PyJitRef v)
{
    if (be->ebb != NULL &&
        (_PyMethodJit_EbbFlags(be->ebb, v) &
         (MJ_FACT_UNCOUNTED | MJ_FACT_INT | MJ_FACT_FLOAT)) != 0) {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    if (v < sp.n && sp.ins[v].op == _PyJIT_OP_core_Const &&
        (sp.ins[v].imm == 0 ||
         mj_const_origin(&sp.ins[v]) == MJ_CONST_IMMORTAL))
    {
        return 0;
    }
    return 1;
}

static inline int
inl_close_needs_refdec(MJBlockEmit *be, _PyJitRef v)
{
    if (v == _PyJIT_NO_REF) {
        return 0;
    }
    if (be->ebb != NULL &&
        (_PyMethodJit_EbbFlags(be->ebb, v) & MJ_FACT_UNCOUNTED) != 0)
    {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    if (v < sp.n && sp.ins[v].op == _PyJIT_OP_core_Const &&
        (sp.ins[v].imm == 0 ||
         mj_const_origin(&sp.ins[v]) == MJ_CONST_IMMORTAL))
    {
        return 0;
    }
    return 1;
}

int
_PyMethodInline_RefNeedsRefdec(MJBlockEmit *be, _PyJitRef v)
{
    return inl_close_needs_refdec(be, v);
}

int
_PyMethodInline_RefMayFinalize(MJBlockEmit *be, _PyJitRef v)
{
    return inl_close_may_finalize(be, v);
}

/* Close an owned value with _PyJIT_CLOSE_NODRAIN inside an inlined virtual
 * frame, recording in *did_close whether the close may queue a pending
 * finalizer that must be drained before continuing to the next callee word. */
static inline void
inl_close_nodrain(MJBlockEmit *be, _PyJitRef v, int *did_close)
{
    if (did_close != NULL && inl_close_may_finalize(be, v)) {
        *did_close = 1;
    }
    _PyMethodJit_BeCloseEx(be, v, 1);
}

static _PyJitRef
vframe_home_load(void *ctx, MJBlockEmit *be, int slot)
{
    return _PyMethodInline_ReadVSlot(((InlWordCtx *)ctx)->ic, be, slot);
}

static void
vframe_home_store(void *ctx, MJBlockEmit *be, int slot, _PyJitRef val)
{
    _PyMethodInline_WriteVSlot(((InlWordCtx *)ctx)->ic, be, slot, val);
}

static void
vframe_home_close_owned(void *ctx, MJBlockEmit *be, _PyJitRef val, int track_drain)
{
    InlWordCtx *iwc = (InlWordCtx *)ctx;
    inl_close_nodrain(be, val, track_drain ? &iwc->did_close : NULL);
}

static void
vframe_home_close_pure(void *ctx, MJBlockEmit *be, _PyJitRef val, int track_drain)
{
    (void)ctx;
    (void)be;
    (void)val;
    (void)track_drain;
}

static int16_t
vframe_home_alloc_tpl(void *ctx)
{
    return inl_alloc_tpl(((InlWordCtx *)ctx)->ic);
}

static _PyJitRef
vframe_home_read_name(void *ctx, MJBlockEmit *be, uint64_t name_idx)
{
    InlWordCtx *iwc = (InlWordCtx *)ctx;
    PyObject *co_names = iwc->ic->plan->code->co_names;
    if (co_names != NULL && PyTuple_Check(co_names) &&
        name_idx < (uint64_t)PyTuple_GET_SIZE(co_names)) {
        PyValueBorrow nv = PyTuple_GET_VALUE(co_names, (Py_ssize_t)name_idx);
        if (PyValue_IsObject(nv) && !_PyValue_PointerOwnsCount(nv)) {
            return _PyMethodJit_BeConst(
                be, _PyJIT_REP_PTR,
                (int64_t)(uintptr_t)PyValue_AsKnownObjectBorrow(nv));
        }
    }
    _PyJitRef fn = _PyMethodInline_GetCalleeFunc(iwc->ic, be);
    _PyJitRef code = _PyMethodJit_BeLoadFieldCached(
        be, fn, JIT_FIELD(Function_code), _PyJIT_REP_PTR, -1);
    _PyJitRef names = _PyMethodJit_BeLoadAtOff(
        be, code, (int64_t)offsetof(PyCodeObject, co_names), _PyJIT_REP_PTR);
    _PyJitRef item_w = _PyMethodJit_BeLoadFieldCached(
        be, names, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD, (int64_t)name_idx);
    return _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, item_w);
}

static _PyJitRef
vframe_home_frame_ref(void *ctx, MJBlockEmit *be)
{
    (void)ctx;
    (void)be;
    return (_PyJitRef)MJ_INLINE_REF_VFRAME;
}

static const _PyFbHeader *
vframe_home_fb_entry(void *ctx)
{
    return ((const InlWordCtx *)ctx)->fb;
}

static _PyJitRef
vframe_home_read_val(void *ctx, MJBlockEmit *be, uint16_t v)
{
    InlWordCtx *iwc = (InlWordCtx *)ctx;
    if (iwc->val_recipe[v] >= 0) {
        return (_PyJitRef)(MJ_INLINE_REF_RECIPE + (uint32_t)iwc->val_recipe[v]);
    }
    if (iwc->cur_val[v] == _PyJIT_NO_REF && iwc->val_tpl[v] >= 0) {
        uint8_t vr = iwc->val_rep[v];
        iwc->cur_val[v] = _PyMethodJit_BeLoadTpl(
            be, jit_tpl_slot((uint16_t)iwc->val_tpl[v]),
            vr == _PyJIT_REP_NONE ? _PyJIT_REP_WORD : vr);
    }
    return iwc->cur_val[v];
}

static void
vframe_home_def_val(void *ctx, MJBlockEmit *be, uint16_t v, _PyJitRef r)
{
    (void)be;
    InlWordCtx *iwc = (InlWordCtx *)ctx;
    iwc->cur_val[v] = r;
    iwc->val_recipe[v] = -1;
}

static const MJHomeOps VFrameHomeOps_Owned = {
    .owned = 1,
    .is_vframe = 1,
    .load_slot = vframe_home_load,
    .store_slot = vframe_home_store,
    .close_val = vframe_home_close_owned,
    .alloc_tpl = vframe_home_alloc_tpl,
    .read_name = vframe_home_read_name,
    .frame_ref = vframe_home_frame_ref,
    .home_addr = NULL,
    .fb_entry = vframe_home_fb_entry,
    .read_val = vframe_home_read_val,
    .def_val = vframe_home_def_val,
};

static const MJHomeOps VFrameHomeOps_Pure = {
    .owned = 0,
    .is_vframe = 1,
    .load_slot = vframe_home_load,
    .store_slot = vframe_home_store,
    .close_val = vframe_home_close_pure,
    .alloc_tpl = vframe_home_alloc_tpl,
    .read_name = vframe_home_read_name,
    .frame_ref = vframe_home_frame_ref,
    .home_addr = NULL,
    .fb_entry = vframe_home_fb_entry,
    .read_val = vframe_home_read_val,
    .def_val = vframe_home_def_val,
};

static inline MJTplWalk
iwc_walk(InlWordCtx *iwc)
{
    const MJInlinePlan *plan = iwc->ic->plan;
    return (MJTplWalk){
        .m = iwc->ic->m,
        .words = plan->exec->words,
        .code = plan->code,
        .w = iwc->cw,
        .wlen = iwc->wlen,
        .tpl = iwc->tpl,
        .consts = iwc->consts,
        .opd = iwc->opd,
        .opd_local = iwc->opd_local,
        .cur_val = iwc->cur_val,
        .val_slot = iwc->val_tpl,
        .val_rep = iwc->val_rep,
        .val_recipe = iwc->val_recipe,
        .items_old_slot = iwc->items_old_slot,
        .nitems_old = &iwc->nitems_old,
        .recipes = iwc->recipes,
        .nrecipes = &iwc->nrecipes,
        .home = plan->use_owned ? &VFrameHomeOps_Owned : &VFrameHomeOps_Pure,
        .home_ctx = iwc,
    };
}

static inline _PyJitRef
iwc_arg_ref(InlWordCtx *iwc, MJBlockEmit *be, const _PyJitTplArg *a, uint8_t rep)
{
    MJTplWalk tw = iwc_walk(iwc);
    return _PyMethodJit_TplArgRef(&tw, be, a, rep);
}

static inline void
iwc_bind_edge(InlWordCtx *iwc, MJBlockEmit *be, int edge_idx, _PyJitRef payload_ref)
{
    MJTplWalk tw = iwc_walk(iwc);
    _PyMethodJit_TplBindEdge(&tw, be, edge_idx, payload_ref);
}

static void
iwc_spill_live_vals(InlWordCtx *iwc, MJBlockEmit *be)
{
    const _PyJitTpl *t = iwc->tpl;
    for (int v = 0; v < t->nvalues; v++) {
        if (iwc->cur_val[v] != _PyJIT_NO_REF && iwc->val_recipe[v] < 0) {
            if (iwc->val_tpl[v] < 0) {
                iwc->val_tpl[v] = inl_alloc_tpl(iwc->ic);
            }
            _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)iwc->val_tpl[v]), iwc->cur_val[v]);
        }
    }
    for (int ri = 0; ri < iwc->nrecipes; ri++) {
        MJRecipe *rec = &iwc->recipes[ri];
        if (!rec->flushed) {
            for (int fi = 0; fi < rec->n; fi++) {
                rec->tpl_slot[fi] = inl_alloc_tpl(iwc->ic);
                _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)rec->tpl_slot[fi]), rec->cur_ref[fi]);
            }
            rec->flushed = 1;
            rec->cur_bid = -1;
        }
    }
}

/* Spill live template values and recipes across an MJBlock split (MJ_TERM_CASES). */
static void
iwc_spill_for_split(InlWordCtx *iwc, MJBlockEmit *be, int edge_idx,
                    int16_t *out_payload_slot)
{
    const _PyJitTpl *t = iwc->tpl;
    const _PyJitTplEdge *e = TPL_EDGE(t, edge_idx);
    const _PyJitTplBlock *tb = TPL_BLOCK(t, e->block);
    int npayload = tb->nparams - e->nargs;

    iwc_spill_live_vals(iwc, be);
    for (int i = 0; i < e->nargs; i++) {
        uint16_t pv = TPL_PARAM(t, tb, npayload + i);
        const _PyJitTplArg *ea = TPL_EDGE_ARG(t, e, i);
        if (ea->kind == _PyJIT_TPLARG_VALUE && iwc->val_recipe[ea->index] >= 0) {
            iwc->val_recipe[pv] = iwc->val_recipe[ea->index];
        }
        else {
            _PyJitRef v = iwc_arg_ref(iwc, be, ea, _PyJIT_TPLV_REP(TPL_VALUE(t, pv)));
            if (iwc->val_tpl[pv] < 0) {
                iwc->val_tpl[pv] = inl_alloc_tpl(iwc->ic);
            }
            _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)iwc->val_tpl[pv]), v);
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
iwc_continue_block(InlWordCtx *iwc, MJBlockEmit *be, int32_t cont_bid)
{
    MJInlineCtx *ic = iwc->ic;
    uint64_t u_mask = ic->ebb_uncounted_vslots;
    uint64_t nf_mask = ic->ebb_nofin_vslots;
    int limit = (int)ic->plan->nslots < 64 ? (int)ic->plan->nslots : 64;
    for (int s = 0; s < limit; s++) {
        if (ic->vslot[s] != _PyJIT_NO_REF) {
            uint64_t bit = 1ULL << s;
            if (!inl_close_needs_refdec(be, ic->vslot[s])) {
                u_mask |= bit;
            }
            if (!inl_close_may_finalize(be, ic->vslot[s])) {
                nf_mask |= bit;
            }
        }
    }
    MJEbbState *ebb = be->ebb;
    inl_be_init(ic, be, cont_bid, MJ_FRAME_LIVE, ebb);
    for (int v = 0; v < iwc->tpl->nvalues; v++) {
        iwc->cur_val[v] = _PyJIT_NO_REF;
    }
    inl_invalidate_ssa_cache(ic);
    ic->ebb_uncounted_vslots = u_mask;
    ic->ebb_nofin_vslots = nf_mask;
}

static int
iwc_expand_poly(InlWordCtx *iwc, MJBlockEmit *be, const _PyJitTplOp *op,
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
    if (pkind == _PyFB_POLY_METHOD) {
        for (int pi = 0; pi < ps.count; pi++) {
            PyValueBorrow cv = {ps.class_value[pi]};
            if (!_PyMethodInline_AttrClassValueLive(ps.type_version[pi], cv)) {
                iwc->ic->m->failed = 1;
                return -1;
            }
        }
    }
    const _PyJitTplEdge *e0 = TPL_EDGE(iwc->tpl, op->aux + 0);
    _PyJitRef o_ref = iwc_arg_ref(iwc, be, TPL_ARG(iwc->tpl, op, 2), _PyJIT_REP_PTR);
    if (iwc->ic->m->failed) {
        return -1;
    }
    int ridx = iwc->nrecipes++;
    MJRecipe *rec = &iwc->recipes[ridx];
    rec->n = 0;
    rec->cur_bid = be->bid;
    rec->flushed = 0;
    if (_PyMethodJit_BeEmitPolySnapProbe(be, o_ref, pkind, &ps, bail_bid,
                                         rec->field, rec->cur_ref, rec->rep,
                                         &rec->n) < 0) {
        return -1;
    }
    const _PyJitTplBlock *tb = TPL_BLOCK(iwc->tpl, e0->block);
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
    iwc->handler = eff_h;
    iwc->tpl = template_of(eff_h);
    iwc->fb = NULL;
    iwc->did_close = 0;
    iwc->saw_mutation = 0;
    iwc->nrecipes = 0;
    iwc->nitems_old = 0;
    tpl_init_consts(iwc->consts);

    MJTplWalk tw = iwc_walk(iwc);
    _PyMethodJit_TplDecodeOperands(&tw, &iwc->fb);
    const _PyJitTpl *t = iwc->tpl;
    for (int v = 0; v < t->nvalues; v++) {
        iwc->cur_val[v] = _PyJIT_NO_REF;
        iwc->val_tpl[v] = -1;
        iwc->val_rep[v] = _PyJIT_TPLV_REP(TPL_VALUE(t, v));
        iwc->val_recipe[v] = -1;
        iwc->val_is_both_inline_int[v] = 0;
    }
    _PyMethodJit_ComputePureMiss(t, iwc->consts, iwc->tb_pure_miss, !plan->use_owned);
}

/* Create a cold MJ_TERM_MATERIALIZE block that drains pending finalizers from
 * an earlier close, then closes & drains `post_tpls[0..npost-1]` in exact
 * order, and (when `has_pub != 0`) publishes `vframe[pub_tpl - tpl_base]` into
 * `child->slots[dst_slot]` and closes & drains the displaced dst value. */
static int32_t
inl_new_post_close_mat_block(MJInlineCtx *ic, uint32_t origin_cw,
                             uint32_t resume_cw,
                             const int16_t *post_tpls, int npost,
                             int has_pub, int dst_slot, int16_t pub_tpl)
{
    MJMethod *m = ic->m;
    MJMatDesc *md = _PyJitZone_Alloc(&m->zone, sizeof(*md));
    MJMatChain *ch = PyMem_RawCalloc(1, sizeof(*ch));
    if (md == NULL || ch == NULL) {
        if (ch != NULL) {
            PyMem_RawFree(ch);
        }
        m->failed = 1;
        return -1;
    }
    ch->next = m->regions.mat_chains;
    m->regions.mat_chains = ch;
    if (ic->outer_ic != NULL) {
        MJInlineCtx *outer = ic->outer_ic;
        assert(ic->vframe_tpl_base >= outer->vframe_tpl_base + 2u + outer->plan->nslots);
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

        md->call_w = outer->root_call_w;
        md->ret_w = outer->root_ret_w;
        md->return_slot = outer->root_dst_slot;
        md->tpl_base = outer->vframe_tpl_base;
        md->tpl_count = (uint16_t)(ch->inner_vframe_off + 2u + ic->plan->nslots);
    }
    else {
        ch->outer_exec = NULL;
        ch->inner_exec = ic->plan->exec;
        ch->inner_flags = ic->mat_base_flags;
        ch->inner_call_w = ic->root_call_w;
        ch->inner_ret_w = ic->root_ret_w;
        ch->inner_return_slot = ic->root_dst_slot;
        ch->inner_vframe_off = 0;

        md->call_w = ic->root_call_w;
        md->ret_w = ic->root_ret_w;
        md->return_slot = ic->root_dst_slot;
        md->tpl_base = ic->vframe_tpl_base;
        md->tpl_count = (uint16_t)(2u + ic->plan->nslots);
    }
    assert(npost >= 0 && npost <= MJ_MAT_MAX_POST_CLOSES);
    ch->npost_closes = (uint8_t)npost;
    for (int pi = 0; pi < npost; pi++) {
        assert(post_tpls[pi] >= (int16_t)md->tpl_base);
        ch->post_close_off[pi] = (uint16_t)((uint16_t)post_tpls[pi] - md->tpl_base);
    }
    ch->has_pub = (uint8_t)(has_pub ? 1 : 0);
    if (has_pub) {
        assert(pub_tpl >= (int16_t)md->tpl_base);
        ch->pub_dst_slot = (uint16_t)dst_slot;
        ch->pub_val_off = (uint16_t)((uint16_t)pub_tpl - md->tpl_base);
    }

    md->callee_exec = (const _PyCodeExec *)(const void *)ch;
    md->origin_cw = origin_cw;
    md->resume_cw = resume_cw;
    md->raise_entry = 0;
    md->nslots = ic->plan->nslots;
    md->flags = (uint8_t)(MJ_MAT_F_CHAIN | MJ_MAT_F_DRAIN);

    int32_t bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (bid < 0) {
        return -1;
    }
    assert(ic->outer_ic == NULL || ic->borrowed_param_mask == 0);
    const MJInlineCtx *borrow_ic = (ic->outer_ic != NULL) ? ic->outer_ic : ic;
    uint32_t bmask = borrow_ic->borrowed_param_mask;
    if (bmask != 0) {
        MJBlockEmit mbe;
        inl_be_init_cw(ic, &mbe, bid, origin_cw, MJ_FRAME_LIVE, NULL);
        for (uint32_t rest = bmask; rest; rest &= rest - 1) {
            int s = __builtin_ctz(rest);
            int16_t tsl = borrow_ic->vslot_tpl[s];
            assert(tsl == (int16_t)(md->tpl_base + 2u + (uint16_t)s));
            _PyJitRef bv = _PyMethodJit_BeLoadTpl(&mbe, jit_tpl_slot((uint16_t)tsl), _PyJIT_REP_WORD);
            _PyJitRef dv = _PyMethodJit_BeDup(&mbe, bv);
            _PyMethodJit_BeStoreTpl(&mbe, jit_tpl_slot((uint16_t)tsl), dv);
        }
        if (m->failed) {
            return -1;
        }
    }
    _PyMethodCfg_SetMaterialize(m, jit_block_id(bid), md, bmask);
    return bid;
}

static int
inl_emit_prepub_drain_guard(MJInlineCtx *ic, MJBlockEmit *be,
                            uint32_t origin_cw, uint32_t resume_cw,
                            int dst_slot, _PyJitRef val)
{
    if (resume_cw >= ic->plan->exec->nwords) {
        return 0;
    }
    if (*ic->next_tpl_slot >= MJ_EBB_MAX_TPL) {
        ic->m->failed = 1;
        return -1;
    }
    int16_t pub_tpl = inl_alloc_tpl(ic);
    int32_t prepub_bid = inl_new_post_close_mat_block(
        ic, origin_cw, resume_cw, NULL, 0, 1, dst_slot, pub_tpl);
    if (prepub_bid < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)pub_tpl), val);
    MJTransition tr;
    if (mj_transition_begin(ic->m, jit_block_id(be->bid), origin_cw, resume_cw,
                            MJ_EDGE_MATERIALIZE, &tr) < 0)
    {
        return -1;
    }
    tr.obligations = MJ_TR_OBL_NODRAIN_CLOSE;
    tr.cold_bid = prepub_bid;
    return mj_transition_finish(be, &tr);
}

/* Close `vals[0..nvals-1]` in exact order inside a Mode-1 virtual frame using
 * `_PyJIT_CLOSE_NODRAIN` plus a predicted-not-taken cold drain-and-materialize
 * guard between every potentially-finalizing close and any remaining closes
 * (or pending `has_pub` publish).  Keeps draining closes off the hot path so
 * PEA preserves virtual allocations while guaranteeing earlier finalizers
 * ALWAYS observe later operands still alive (and pre-publish `dst_slot`). */
int
_PyMethodInline_CloseChainWithDrains(MJInlineCtx *ic, MJBlockEmit *be,
                                     uint32_t origin_cw, uint32_t resume_cw,
                                     const _PyJitRef *vals, int nvals,
                                     int has_pub, int dst_slot,
                                     _PyJitRef pub_val, int *out_did_close)
{
    if (nvals > MJ_MAT_MAX_POST_CLOSES) {
        ic->m->failed = 1;
        return -1;
    }
    int can_guard = (resume_cw < ic->plan->exec->nwords);
    int16_t pub_tpl = -1;
    int32_t shared_mat_bid = -1;
    int16_t rem_tpl[MJ_MAT_MAX_POST_CLOSES];
    for (int i = 0; i < nvals; i++) {
        rem_tpl[i] = -1;
    }
    for (int i = 0; i < nvals; i++) {
        _PyJitRef v = vals[i];
        if (v == _PyJIT_NO_REF) {
            continue;
        }
        if (rem_tpl[i] >= 0) {
            _PyMethodJit_BeStoreTpl(
                be, jit_tpl_slot((uint16_t)rem_tpl[i]),
                _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
        }
        int may_fin = inl_close_may_finalize(be, v);
        uint32_t k0 = _PyJitIR_NIns(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
        _PyMethodJit_BeCloseEx(be, v, 1);
        if (may_fin) {
            JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
            int any_dealloc = 0;
            for (uint32_t k = k0; k < sp.n; k++) {
                if (sp.ins[k].op == _PyJIT_OP_own_Close &&
                    _PyJitClose_MayInvokeDealloc(&sp.ins[k]))
                {
                    any_dealloc = 1;
                    break;
                }
            }
            may_fin = any_dealloc;
        }
        if (!may_fin) {
            continue;
        }
        int nrem = 0;
        for (int j = i + 1; j < nvals; j++) {
            if (inl_close_needs_refdec(be, vals[j])) {
                nrem++;
            }
        }
        if (nrem == 0 && !has_pub) {
            if (out_did_close != NULL) {
                *out_did_close = 1;
            }
            continue;
        }
        if (!can_guard) {
            if (out_did_close != NULL) {
                *out_did_close = 1;
            }
            continue;
        }
        if (shared_mat_bid < 0) {
            if (has_pub && pub_tpl < 0) {
                if (*ic->next_tpl_slot >= MJ_EBB_MAX_TPL) {
                    ic->m->failed = 1;
                    return -1;
                }
                pub_tpl = inl_alloc_tpl(ic);
                _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)pub_tpl), pub_val);
            }
            int16_t post_tpls[MJ_MAT_MAX_POST_CLOSES];
            int npost = 0;
            for (int j = i + 1; j < nvals; j++) {
                if (!inl_close_needs_refdec(be, vals[j])) {
                    continue;
                }
                if (rem_tpl[j] < 0) {
                    if (*ic->next_tpl_slot >= MJ_EBB_MAX_TPL) {
                        ic->m->failed = 1;
                        return -1;
                    }
                    rem_tpl[j] = inl_alloc_tpl(ic);
                    _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)rem_tpl[j]), vals[j]);
                }
                post_tpls[npost++] = rem_tpl[j];
            }
            shared_mat_bid = inl_new_post_close_mat_block(
                ic, origin_cw, resume_cw, post_tpls, npost,
                has_pub, dst_slot, pub_tpl);
            if (shared_mat_bid < 0) {
                return -1;
            }
        }
        MJTransition tr;
        if (mj_transition_begin(ic->m, jit_block_id(be->bid), origin_cw, resume_cw,
                                MJ_EDGE_MATERIALIZE, &tr) < 0)
        {
            return -1;
        }
        tr.obligations = MJ_TR_OBL_NODRAIN_CLOSE;
        tr.cold_bid = shared_mat_bid;
        if (mj_transition_finish(be, &tr) < 0) {
            return -1;
        }
        if (nrem == 0 && has_pub && out_did_close != NULL) {
            *out_did_close = 0;
        }
    }
    if (pub_tpl >= 0) {
        _PyMethodJit_BeStoreTpl(
            be, jit_tpl_slot((uint16_t)pub_tpl),
            _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
    }
    return ic->m->failed ? -1 : 0;
}

int
_PyMethodInline_EmitDrainGuard(MJInlineCtx *ic, MJBlockEmit *be,
                               uint32_t origin_cw, uint32_t resume_cw)
{
    if (resume_cw >= ic->plan->exec->nwords) {
        return 0;
    }
    int32_t drain_bid = _PyMethodInline_GetMatDrain(ic, origin_cw, resume_cw);
    if (drain_bid < 0) {
        return -1;
    }
    MJTransition tr;
    if (mj_transition_begin(ic->m, jit_block_id(be->bid), origin_cw, resume_cw,
                            MJ_EDGE_MATERIALIZE, &tr) < 0)
    {
        return -1;
    }
    tr.obligations = MJ_TR_OBL_NODRAIN_CLOSE | MJ_TR_OBL_CHECK_SWITCH;
    tr.cold_bid = drain_bid;
    return mj_transition_finish(be, &tr);
}

/* Emit a BOOL SSA ref that is true iff `v` needs no refcount decrement
 * (PyValue_NULL, inline int/float/index, or immortal object). Normalizes
 * nullable loads via _PyJitEmit_IsNullOrUncounted() to satisfy val.IsUncounted's
 * requires(val.Present) contract. */
static _PyJitRef
inl_emit_is_uncounted(MJBlockEmit *be, _PyJitRef v)
{
    MJIntrinsicSinkCtx sctx = { .be = be, .fallback_bid = -1 };
    _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
    return _PyJitEmit_IsNullOrUncounted(&sink, v);
}

/* Complete an inlined word transition from executing callee word `close_cw` to
 * `resume_cw` via the stack-local MJTransition protocol.  When Mode-1
 * expansion closed a potentially-finalizing value with NODRAIN, emit the
 * cold vframe-materialize-and-drain guard carrying explicit `origin_cw`
 * (`close_cw`) and `resume_cw` for both fallthrough and taken edges.
 * Returns >= 0 for straight-line continuation, -1 if terminated, -2 on error. */
static int32_t
inl_finish_word_edge(MJInlineCtx *ic, MJBlockEmit *be, uint32_t close_cw,
                     uint32_t resume_cw, int did_close, int force_jump)
{
    const MJInlinePlan *plan = ic->plan;
    int need_jump = (force_jump || plan->leader[resume_cw]);
    if (plan->use_owned && did_close && resume_cw < plan->exec->nwords) {
        int32_t drain_bid = _PyMethodInline_GetMatDrain(ic, close_cw, resume_cw);
        if (drain_bid < 0) {
            return -2;
        }
        MJTransition tr;
        if (mj_transition_begin(ic->m, jit_block_id(be->bid), close_cw, resume_cw,
                                MJ_EDGE_MATERIALIZE, &tr) < 0)
        {
            return -2;
        }
        tr.obligations = MJ_TR_OBL_NODRAIN_CLOSE | MJ_TR_OBL_CHECK_SWITCH;
        tr.cold_bid = drain_bid;
        if (need_jump) {
            tr.cont_bid = ic->word_bid[resume_cw];
        }
        if (mj_transition_finish(be, &tr) < 0) {
            return -2;
        }
        return need_jump ? -1 : (int32_t)resume_cw;
    }
    if (ic->m->failed) {
        return -2;
    }
    if (need_jump) {
        _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid),
                             jit_block_id(ic->word_bid[resume_cw]));
        return -1;
    }
    return (int32_t)resume_cw;
}

static int
iwc_expand_op_ins(InlWordCtx *iwc, MJBlockEmit *be, const _PyJitTplOp *op,
                  const _PyJitTplOp *next_op, int32_t bail_miss)
{
    MJInlineCtx *ic = iwc->ic;
    const _PyJitTpl *t = iwc->tpl;
    int owned = ic->plan->use_owned;

    if (op->op == _PyJIT_OP_own_Dup) {
        _PyJitRef v = iwc_arg_ref(iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_WORD);
        if (owned) {
            v = _PyMethodJit_BeDup(be, v);
        }
        if (op->dst != _PyJIT_TPL_NO_VALUE) {
            iwc->cur_val[op->dst] = v;
            iwc->val_recipe[op->dst] = -1;
        }
        return ic->m->failed ? -1 : 0;
    }
    if (op->op == _PyJIT_OP_own_Close) {
        if (owned) {
            _PyJitRef v = iwc_arg_ref(iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_WORD);
            inl_close_nodrain(be, v, &iwc->did_close);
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
        if (op->dst != _PyJIT_TPL_NO_VALUE) {
            iwc->cur_val[op->dst] = r;
            iwc->val_recipe[op->dst] = -1;
        }
        return ic->m->failed ? -1 : 0;
    }
    if (_PyJitOp_IsFieldOp(op->op) && _PyJitOp_IsLoad(op->op) && op->nargs >= 1 &&
        TPL_ARG(t, op, 0)->kind == _PyJIT_TPLARG_FRAME) {
        const _PyJitFieldInfo *fi = &_PyJit_Fields[op->aux];
        _PyJitRef fn = _PyMethodInline_GetCalleeFunc(ic, be);
        _PyJitRef r = _PyJIT_NO_REF;
        if (fi->derive == _PyJIT_DERIVE_FUNCTION) {
            r = fn;
        }
        else if (fi->derive == _PyJIT_DERIVE_VIA) {
            r = _PyMethodJit_BeLoadFieldCached(be, fn, jit_field_from_raw((uint16_t)(fi->derive_via)), fi->rep, -1);
        }
        else if (fi->derive == _PyJIT_DERIVE_CODE) {
            r = _PyMethodJit_BeLoadFieldCached(be, fn, JIT_FIELD(Function_code), fi->rep, -1);
        }
        else {
            ic->m->failed = 1;
            return -1;
        }
        if (op->dst != _PyJIT_TPL_NO_VALUE) {
            iwc->cur_val[op->dst] = r;
            iwc->val_recipe[op->dst] = -1;
        }
        return ic->m->failed ? -1 : 0;
    }

    MJTplWalk tw = iwc_walk(iwc);
    _PyJitRef args[_PyJIT_MAX_ARGS + 1];
    int64_t imm = 0;
    int n = _PyMethodJit_TplBuildOpArgs(&tw, be, op, args, &imm, NULL);
    if (n < 0) return -1;

    if (op->op == _PyJIT_OP_val_NullBorrow && n == 0 && op->dst != _PyJIT_TPL_NO_VALUE) {
        iwc->cur_val[op->dst] = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
        iwc->val_recipe[op->dst] = -1;
        return ic->m->failed ? -1 : 0;
    }
    if (op->op == _PyJIT_OP_val_MaybeBorrow && n == 1 && op->dst != _PyJIT_TPL_NO_VALUE) {
        iwc->cur_val[op->dst] = args[0];
        iwc->val_recipe[op->dst] = -1;
        return ic->m->failed ? -1 : 0;
    }

    /* Inline owned-mode split ops (obj.UnicodeAsciiChar, obj.EqualStrings,
     * obj.TupleTrack) with cold fallback. */
    if (owned) {
        MJInlineSite site = iwc_site(iwc);
        uint8_t res_rep = op->dst == _PyJIT_TPL_NO_VALUE
            ? _PyJIT_REP_NONE : _PyJIT_REP_WORD;
        if (_PyMethodJit_CanInlineSplitStrOp(&site, be, op->op, args, n, &res_rep)) {
            int16_t res_slot = -1;
            if (op->dst != _PyJIT_TPL_NO_VALUE) {
                res_slot = iwc->val_tpl[op->dst] >= 0
                    ? iwc->val_tpl[op->dst] : inl_alloc_tpl(ic);
            }
            int32_t cont_bid = _PyMethodCfg_AddBlock(ic->m, -1, 0).v;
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
                iwc_continue_block(iwc, be, cont_bid);
                if (op->dst != _PyJIT_TPL_NO_VALUE) {
                    iwc->cur_val[op->dst] = _PyMethodJit_BeLoadTpl(
                        be, jit_tpl_slot((uint16_t)res_slot), res_rep);
                    iwc->val_recipe[op->dst] = -1;
                }
                return ic->m->failed ? -1 : 0;
            }
        }
    }

    if (op->op == _PyJIT_OP_val_BothInlineInt &&
        op->dst < _PyJIT_TPL_MAX_VALUES)
    {
        iwc->val_is_both_inline_int[op->dst] = 1;
    }
    if (owned) {
        const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
        if (_PyJitOp_IsHeapStore(op->op) ||
            (info->lowering == _PyJIT_LOWER_CALL &&
             (info->effects & (_PyJIT_EFFECT_writes | _PyJIT_EFFECT_releases |
                               _PyJIT_EFFECT_allocates)) != 0))
        {
            iwc->saw_mutation = 1;
        }
    }

    return _PyMethodJit_TplEmitOpCore(
        &tw, be, op, next_op, args, n, imm, bail_miss, 1);
}

/* Emit a cold cleanup + MJ_TERM_MATERIALIZE(RAISE) block for a clean raise
 * block inside an owned-mode template word. */
static int32_t
iwc_emit_raise_block(InlWordCtx *iwc, int raise_bi)
{
    MJInlineCtx *ic = iwc->ic;
    const _PyJitTpl *t = iwc->tpl;
    uint32_t entry = 0;
    if (!_PyMethodInline_TplBlockIsCleanRaise(
            t, iwc->consts, iwc->opd, raise_bi, 0, &entry)) {
        ic->m->failed = 1;
        return -1;
    }
    int has_cleanup = 0;
    for (int cur = raise_bi, hops = 0; cur >= 0 && hops <= 4; hops++) {
        const _PyJitTplBlock *rb = TPL_BLOCK(t, cur);
        int nxt = -1;
        for (int i = 0; i < rb->nops; i++) {
            const _PyJitTplOp *op = TPL_OP(t, rb->ops + i);
            uint8_t c = op->code;
            if (c == _PyJIT_TPL_CLOSE || c == _PyJIT_TPL_HOME_CLEAR ||
                c == _PyJIT_TPL_RETIRE || c == _PyJIT_TPL_OP)
            {
                has_cleanup = 1;
                break;
            }
            if (c == _PyJIT_TPL_GOTO) {
                nxt = TPL_EDGE(t, op->aux)->block;
            }
        }
        if (has_cleanup) {
            break;
        }
        cur = nxt;
    }
    if (!has_cleanup) {
        return _PyMethodInline_NewMatBlock(ic, iwc->cw, iwc->cw, entry, MJ_MAT_F_RAISE);
    }
    int32_t cbid = _PyMethodCfg_AddBlock(ic->m, -1, 1).v;
    int32_t mbid = _PyMethodInline_NewMatBlock(ic, iwc->cw, iwc->cw, entry, MJ_MAT_F_RAISE);
    if (cbid < 0 || mbid < 0) {
        return -1;
    }
    MJBlockEmit cbe;
    inl_be_init(ic, &cbe, cbid, MJ_FRAME_LIVE, NULL);
    InlWordCtx tmp = *iwc;
    for (int v = 0; v < t->nvalues; v++) tmp.cur_val[v] = _PyJIT_NO_REF;
    _PyJitRef saved_vslot[MJ_INLINE_MAX_SLOTS];
    memcpy(saved_vslot, ic->vslot, sizeof(saved_vslot));
    _PyJitRef saved_fn = ic->callee_func;
    uint64_t saved_uncounted = ic->ebb_uncounted_vslots;
    uint64_t saved_nofin = ic->ebb_nofin_vslots;
    inl_invalidate_ssa_cache(ic);

    MJTplWalk tw = iwc_walk(&tmp);
    int cur = raise_bi;
    while (cur >= 0 && !ic->m->failed) {
        const _PyJitTplBlock *b = TPL_BLOCK(t, cur);
        int nxt = -1;
        for (int i = 0; i < b->nops; i++) {
            const _PyJitTplOp *op = TPL_OP(t, b->ops + i);
            if (op->code == _PyJIT_TPL_CLOSE ||
                op->code == _PyJIT_TPL_HOME_CLEAR ||
                op->code == _PyJIT_TPL_RETIRE) {
                int handled = 0;
                (void)_PyMethodJit_TplExpandHomeOp(&tw, &cbe, op, &handled);
            }
            else if (op->code == _PyJIT_TPL_OP && op->op == _PyJIT_OP_own_Close) {
                _PyJitRef v = iwc_arg_ref(&tmp, &cbe, TPL_ARG(t, op, 0), _PyJIT_REP_WORD);
                if (v != _PyJIT_NO_REF) {
                    _PyMethodJit_BeCloseEx(&cbe, v, 1);
                }
            }
            else if (op->code == _PyJIT_TPL_GOTO) {
                nxt = TPL_EDGE(t, op->aux)->block;
            }
        }
        cur = nxt;
    }
    memcpy(ic->vslot, saved_vslot, sizeof(saved_vslot));
    ic->callee_func = saved_fn;
    ic->ebb_uncounted_vslots = saved_uncounted;
    ic->ebb_nofin_vslots = saved_nofin;
    _PyMethodCfg_SetJump(ic->m, jit_block_id(cbid), jit_block_id(mbid));
    return ic->m->failed ? -1 : cbid;
}

static int
iwc_expand_cases(InlWordCtx *iwc, MJBlockEmit *be, const _PyJitTplOp *op,
                 int32_t bail_bid, int *out_next_bi)
{
    MJInlineCtx *ic = iwc->ic;
    const _PyJitTpl *t = iwc->tpl;
    if (_PyJitOp_PolyKind(op->op) != _PyFB_POLY_NONE) {
        return iwc_expand_poly(iwc, be, op, bail_bid, out_next_bi);
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
    MJTplWalk tw = iwc_walk(iwc);
    _PyJitRef args[_PyJIT_MAX_ARGS + 1];
    int64_t dummy_imm = 0;
    _PyJitRef out_slot = _PyJIT_NO_REF;
    int nargs = _PyMethodJit_TplBuildOpArgs(&tw, be, op, args, &dummy_imm, &out_slot);
    if (nargs < 0) return -1;

    if (info->lowering == _PyJIT_LOWER_MACHINE) {
        int g = _PyMethodCfg_AddGuard(ic->m, jit_block_id(be->bid),
                                      jit_block_id(bail_bid));
        if (g < 0) return -1;
        _PyJitIns ins = {
            .op = op->op, .rep = info->cases[0], .nargs = (uint8_t)nargs,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
            .snap = (uint16_t)g, .imm = 0,
        };
        _PyJitRef r = _PyMethodJit_BeEmit(be, &ins, args);
        _PyMethodJit_BeRecordOpResult(be, op->op, info->cases[0],
                                      0, 0, args, nargs, r);
        const _PyJitTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
        iwc_bind_edge(iwc, be, op->aux + 0, r);
        *out_next_bi = e0->block;
        return ic->m->failed ? -1 : 0;
    }

    /* Owned-mode LOWER_CALL CASES: emit MJ_TERM_CASES and continue case 0 in a
     * fresh hot MJBlock. */
    assert(ic->plan->use_owned && info->lowering == _PyJIT_LOWER_CALL);
    int32_t cont_bid = _PyMethodCfg_AddBlock(ic->m, -1, 0).v;
    if (cont_bid < 0) return -1;
    int16_t pslot0 = -1;
    iwc_spill_for_split(iwc, be, op->aux + 0, &pslot0);

    int32_t case_succ[MJ_MAX_CASES];
    case_succ[0] = cont_bid;
    for (int ci = 1; ci < op->flags; ci++) {
        const _PyJitTplEdge *ec = TPL_EDGE(t, op->aux + ci);
        uint32_t dummy = 0;
        int32_t tgt;
        if (ec->block != _PyJIT_TPL_NO_BLOCK &&
            _PyMethodInline_TplBlockIsCleanRaise(
                t, iwc->consts, iwc->opd, ec->block, 0, &dummy)) {
            tgt = iwc_emit_raise_block(iwc, ec->block);
        }
        else {
            int is_miss = (ec->block == _PyJIT_TPL_NO_BLOCK || iwc->tb_pure_miss[ec->block]);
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
        _PyMethodCfg_SetCases(be->m, jit_block_id(be->bid), op->op,
                              args, (uint8_t)nargs, out_slot,
                              op->flags, 0, case_succ, pslot, NULL);
    }

    if (info->effects & (_PyJIT_EFFECT_writes | _PyJIT_EFFECT_releases |
                         _PyJIT_EFFECT_allocates))
    {
        iwc->saw_mutation = 1;
    }
    iwc_continue_block(iwc, be, cont_bid);
    *out_next_bi = TPL_EDGE(t, op->aux + 0)->block;
    return ic->m->failed ? -1 : 0;
}

/* Watched-dict global baking inside inlined callees (shared helper in
 * expand.c).  Returns 1 if emitted, 0 to fall through, -1 on error. */
static int
inl_try_baked_global(MJInlineCtx *ic, MJBlockEmit *be, uint32_t cw,
                     int eff_h, int32_t bail_miss, int *out_did_close)
{
    MJMethod *m = ic->m;
    const MJInlinePlan *plan = ic->plan;
    int is_builtin = 0;
    PyValue val = PyValue_NULL;
    *out_did_close = 0;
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
        inl_close_nodrain(be, old_dst, out_did_close);
    }
    else {
        _PyMethodInline_WriteVSlot(ic, be, dst_slot, vref);
    }
    return m->failed ? -1 : 1;
}

/* ---- Decomposed word-expansion helpers ---- */

static int
iwc_edge_is_cold(const InlWordCtx *iwc, const _PyJitTplEdge *e)
{
    return e->block == _PyJIT_TPL_NO_BLOCK || e->freq == 2 ||
           iwc->tb_pure_miss[e->block];
}

static int32_t
iwc_resolve_cold_edge(InlWordCtx *iwc, const _PyJitTplEdge *e,
                      int32_t bail_miss, int32_t bail_interp)
{
    int32_t fb = (e->block == _PyJIT_TPL_NO_BLOCK || iwc->tb_pure_miss[e->block])
        ? bail_miss : bail_interp;
    if (iwc->ic->plan->use_owned && e->block != _PyJIT_TPL_NO_BLOCK) {
        uint32_t dummy = 0;
        if (_PyMethodInline_TplBlockIsCleanRaise(
                iwc->tpl, iwc->consts, iwc->opd, e->block, 0, &dummy)) {
            return iwc_emit_raise_block(iwc, e->block);
        }
    }
    return fb;
}

static int
iwc_expand_fb_load(InlWordCtx *iwc, MJBlockEmit *be, const _PyJitTplOp *op)
{
    int handled = 0;
    MJTplWalk tw = iwc_walk(iwc);
    int rrc = _PyMethodJit_TplReadRecipeField(&tw, be, op, 0, &handled);
    if (handled) {
        return rrc;
    }
    const _PyJitTplArg *a0 = TPL_ARG(iwc->tpl, op, 0);
    if (a0->kind == _PyJIT_TPLARG_FB) {
        int64_t val = 0;
        MJConstOrigin origin = MJ_CONST_IMMEDIATE;
        if (!_PyMethodInline_SnapshotFbFieldOrigin(iwc->fb, op->aux,
                                                   iwc->handler, &val,
                                                   &origin)) {
            iwc->ic->m->failed = 1;
            return -1;
        }
        uint8_t rep = ((op->flags & _PyJIT_TPL_FB_GUARDED) ||
                       op->aux == _PyJIT_FIELD_AttrEntry_class_value)
            ? _PyJIT_REP_WORD : op->rep;
        if (op->aux == _PyJIT_FIELD_AttrEntry_class_value &&
            origin == MJ_CONST_PINNED)
        {
            /* Record non-owning compile-time provenance in m->keepalive and
             * emit an MJ_CONST_PINNED constant paired with the caller's baked
             * type_version/class_version guard.  Never load live from the
             * callee's feedback entry here: the callee may re-specialize its
             * cache to another class or promote to polymorphic without
             * invalidating this caller unit, which would mismatch the baked
             * type_version guard and return another class's attribute.
             * MJ_CONST_PINNED ensures dom_facts/effects never treat the object
             * as immortal/uncounted, and the type_version guard fails before
             * any use if the class attribute is mutated or collected. */
            PyValueBorrow cv = {(uintptr_t)val};
            if (!PyValue_IsNull(cv) && PyValue_IsPointerSpace(cv) &&
                !PyValue_IsMalformed(cv))
            {
                if (_PyMethodJit_KeepalivePin(
                        iwc->ic->m, PyValue_AsKnownObjectBorrow(cv)) < 0)
                {
                    return -1;
                }
            }
            iwc->cur_val[op->dst] = _PyMethodJit_BeConstOrigin(
                be, rep, val, MJ_CONST_PINNED);
        }
        else {
            iwc->cur_val[op->dst] = _PyMethodJit_BeConstOrigin(
                be, rep, val, origin);
        }
        iwc->val_recipe[op->dst] = -1;
        return 0;
    }
    iwc->ic->m->failed = 1;
    return -1;
}

/* Owned-mode 2-way branch (e.g. TestBranch / BranchTruth) where arms perform
 * TPL_RETIRE / HOME_CLEAR before exiting to w0/w1. */
static int
iwc_emit_owned_branch_arms(InlWordCtx *iwc, MJBlockEmit *be, _PyJitRef cond,
                           int bi0, int bi1, int32_t w0, int32_t w1)
{
    MJInlineCtx *ic = iwc->ic;
    const _PyJitTpl *t = iwc->tpl;
    int32_t arm_bid[2];
    int arm_bi[2] = {bi0, bi1};
    int32_t arm_w[2] = {w0, w1};
    for (int ai = 0; ai < 2; ai++) {
        arm_bid[ai] = _PyMethodCfg_AddBlock(ic->m, -1, 0).v;
        if (arm_bid[ai] < 0) {
            return -1;
        }
        MJBlockEmit abe;
        inl_be_init(ic, &abe, arm_bid[ai], MJ_FRAME_LIVE, NULL);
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
        _PyJitRef arm_closes[MJ_MAT_MAX_POST_CLOSES];
        int narm_closes = 0;
        while (cur >= 0 && depth++ <= 8 && !ic->m->failed) {
            const _PyJitTplBlock *ab = TPL_BLOCK(t, cur);
            int nxt = -1;
            uint16_t eq_dst = _PyJIT_TPL_NO_VALUE;
            int8_t eq_val = -1;
            for (int k = 0; k < ab->nops; k++) {
                const _PyJitTplOp *aop = TPL_OP(t, ab->ops + k);
                if (aop->code == _PyJIT_TPL_RETIRE ||
                    aop->code == _PyJIT_TPL_HOME_CLEAR ||
                    aop->code == _PyJIT_TPL_HOME_TAKE) {
                    int handled = 0;
                    MJTplWalk atw = iwc_walk(&tmp);
                    (void)_PyMethodJit_TplExpandHomeOp(&atw, &abe, aop, &handled);
                }
                else if (aop->code == _PyJIT_TPL_CLOSE ||
                         (aop->code == _PyJIT_TPL_OP &&
                          aop->op == _PyJIT_OP_own_Close)) {
                    _PyJitRef v = iwc_arg_ref(&tmp, &abe, TPL_ARG(t, aop, 0), _PyJIT_REP_WORD);
                    if (v != _PyJIT_NO_REF) {
                        if (narm_closes >= MJ_MAT_MAX_POST_CLOSES) {
                            ic->m->failed = 1;
                            break;
                        }
                        arm_closes[narm_closes++] = v;
                    }
                }
                else if (aop->code == _PyJIT_TPL_OP &&
                         aop->op == _PyJIT_OP_arith_Eq && aop->nargs == 2 &&
                         aop->dst != _PyJIT_TPL_NO_VALUE) {
                    int64_t v0, v1;
                    if (inl_tpl_arg_static_int(tmp.opd, tmp.consts, TPL_ARG(t, aop, 0), &v0) &&
                        inl_tpl_arg_static_int(tmp.opd, tmp.consts, TPL_ARG(t, aop, 1), &v1)) {
                        eq_dst = aop->dst;
                        eq_val = (v0 == v1) ? 1 : 0;
                    }
                }
                else if (aop->code == _PyJIT_TPL_GOTO) {
                    nxt = TPL_EDGE(t, aop->aux)->block;
                }
                else if (aop->code == _PyJIT_TPL_BRANCH) {
                    const _PyJitTplArg *a0 = TPL_ARG(t, aop, 0);
                    if (a0->kind == _PyJIT_TPLARG_VALUE &&
                        a0->index == eq_dst && eq_val >= 0) {
                        nxt = TPL_EDGE(t, aop->aux + (eq_val ? 0 : 1))->block;
                    }
                }
            }
            cur = nxt;
        }
        int32_t arm_res = -2;
        if (!ic->m->failed &&
            _PyMethodInline_CloseChainWithDrains(
                ic, &abe, iwc->cw, (uint32_t)arm_w[ai],
                arm_closes, narm_closes, 0, 0, _PyJIT_NO_REF,
                &tmp.did_close) == 0)
        {
            arm_res = inl_finish_word_edge(
                ic, &abe, iwc->cw, (uint32_t)arm_w[ai], tmp.did_close, 1);
        }
        memcpy(ic->vslot, saved_vs, sizeof(saved_vs));
        ic->callee_func = saved_fn;
        if (arm_res < -1) {
            return -1;
        }
    }
    _PyMethodCfg_SetBranch(be->m, jit_block_id(be->bid), cond,
                           jit_block_id(arm_bid[0]), jit_block_id(arm_bid[1]));
    return ic->m->failed ? -1 : 0;
}

/* Expand _PyJIT_TPL_BRANCH.  Returns 1 if block terminated, 0 if continuing
 * to *out_next_bi, -1 on error. */
static int
iwc_expand_branch(InlWordCtx *iwc, MJBlockEmit *be, const _PyJitTplOp *op,
                  int32_t bail_miss, int32_t bail_interp, int *out_next_bi)
{
    MJInlineCtx *ic = iwc->ic;
    const _PyJitTpl *t = iwc->tpl;
    int owned = ic->plan->use_owned;
    _PyJitRef cond = iwc_arg_ref(iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_BOOL);
    const _PyJitTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
    const _PyJitTplEdge *e1 = TPL_EDGE(t, op->aux + 1);
    int e0_cold = iwc_edge_is_cold(iwc, e0);
    int e1_cold = iwc_edge_is_cold(iwc, e1);
    const _PyJitTplArg *ca0 = (op->nargs >= 1) ? TPL_ARG(t, op, 0) : NULL;
    /* Mirror iwcheck_tpl_branch(): when the planner specialized a two-hot-arm
     * val.BothInlineInt branch onto e0 (skipping validation of e1), a
     * caller-constant or EBB-fact fold of val.BothInlineInt to 0 MUST bail to
     * bail_miss instead of walking into the unvalidated e1 arm. */
    int spec_both_inline_int =
        !e0_cold && !e1_cold &&
        !(owned && iwc->saw_mutation) &&
        ca0 != NULL && ca0->kind == _PyJIT_TPLARG_VALUE &&
        ca0->index < t->nvalues &&
        iwc->val_is_both_inline_int[ca0->index];

    JitInsSpan bsp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    if (cond < bsp.n &&
        bsp.ins[cond].op == _PyJIT_OP_core_Const) {
        int taken = bsp.ins[cond].imm != 0 ? 0 : 1;
        if (taken == 1 && spec_both_inline_int) {
            _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid),
                                 jit_block_id(bail_miss));
            return 1;
        }
        const _PyJitTplEdge *te = TPL_EDGE(t, op->aux + taken);
        if (iwc_edge_is_cold(iwc, te)) {
            int32_t fb = iwc_resolve_cold_edge(iwc, te, bail_miss, bail_interp);
            if (fb < 0) return -1;
            _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(fb));
            return 1;
        }
        iwc_bind_edge(iwc, be, op->aux + taken, _PyJIT_NO_REF);
        *out_next_bi = te->block;
        return 0;
    }

    if (e0_cold && e1_cold) {
        int32_t fb0 = iwc_resolve_cold_edge(iwc, e0, bail_miss, bail_interp);
        int32_t fb1 = iwc_resolve_cold_edge(iwc, e1, bail_miss, bail_interp);
        if (fb0 < 0 || fb1 < 0) return -1;
        _PyMethodCfg_SetBranch(be->m, jit_block_id(be->bid), cond,
                               jit_block_id(fb0), jit_block_id(fb1));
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

    bsp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    if (spec_both_inline_int ||
        (!(owned && iwc->saw_mutation) && cond < bsp.n &&
         bsp.ins[cond].op == _PyJIT_OP_val_BothInlineInt)) {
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
        _PyMethodCfg_SetBranch(be->m, jit_block_id(be->bid), cond,
                               jit_block_id(ic->word_bid[w0]),
                               jit_block_id(ic->word_bid[w1]));
        return 1;
    }
    if (owned) {
        int32_t tw0 = _PyMethodInline_TplTrivialExitWord(
            t, iwc->opd, iwc->consts, iwc->cw, iwc->wlen, e0->block, 0, 2);
        int32_t tw1 = _PyMethodInline_TplTrivialExitWord(
            t, iwc->opd, iwc->consts, iwc->cw, iwc->wlen, e1->block, 0, 2);
        if (tw0 >= 0 && tw1 >= 0 && ic->word_bid[tw0] >= 0 && ic->word_bid[tw1] >= 0) {
            if (iwc_emit_owned_branch_arms(iwc, be, cond, e0->block, e1->block,
                                           tw0, tw1) < 0) {
                return -1;
            }
            return 1;
        }
    }
    ic->m->failed = 1;
    return -1;
}

static int32_t
iwc_expand_exit(InlWordCtx *iwc, MJBlockEmit *be, const _PyJitTplOp *op,
                int32_t bail_interp)
{
    MJInlineCtx *ic = iwc->ic;
    const MJInlinePlan *plan = ic->plan;
    if (op->aux == 0) {
        uint32_t nw = iwc->cw + iwc->wlen;
        return inl_finish_word_edge(ic, be, iwc->cw, nw, iwc->did_close, 0);
    }
    if (op->aux == 1) {
        uint32_t tw = (uint32_t)iwc->opd[TPL_ARG(iwc->tpl, op, 0)->index];
        return inl_finish_word_edge(ic, be, iwc->cw, tw, iwc->did_close, 1);
    }
    if (plan->use_owned && op->aux == _PyJIT_TPL_EXIT_RAISE) {
        const _PyJitTplArg *a0 = TPL_ARG(iwc->tpl, op, 0);
        uint32_t entry = (uint32_t)(a0->kind == _PyJIT_TPLARG_CONST
            ? iwc->consts[a0->index] : (int64_t)iwc->opd[a0->index]);
        int32_t rb = _PyMethodInline_NewMatBlock(ic, iwc->cw, iwc->cw, entry, MJ_MAT_F_RAISE);
        if (rb < 0) return -2;
        _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(rb));
        return -1;
    }
    _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(bail_interp));
    return -1;
}

/* Dispatch a single template op in _PyMethodInline_ExpandWord.
 * Returns: 0 to continue in block, 1 if *out_ret is ready to return from
 * _PyMethodInline_ExpandWord, 2 if next_op was also consumed, -1 on error. */
static int
iwc_expand_block_op(InlWordCtx *iwc, MJBlockEmit *be, const _PyJitTplOp *op,
                    const _PyJitTplOp *next_op,
                    int32_t bail_miss, int32_t bail_interp,
                    int *out_next_bi, int32_t *out_ret)
{
    MJInlineCtx *ic = iwc->ic;
    const _PyJitTpl *t = iwc->tpl;

    if (op->code == _PyJIT_TPL_HOME_WRITE &&
        ic->plan->use_owned && iwc->did_close)
    {
        uint32_t nw = iwc->cw + iwc->wlen;
        if (nw < ic->plan->exec->nwords) {
            int dst_slot = (int)iwc->opd[op->aux];
            _PyJitRef val = iwc_arg_ref(iwc, be, TPL_ARG(t, op, 0),
                                        _PyJIT_REP_WORD);
            if (ic->m->failed ||
                inl_emit_prepub_drain_guard(ic, be, iwc->cw, nw,
                                            dst_slot, val) < 0)
            {
                return -1;
            }
            iwc->did_close = 0;
            iwc->saw_mutation = 1;
            _PyMethodInline_WriteVSlot(ic, be, dst_slot, val);
            return ic->m->failed ? -1 : 0;
        }
    }

    int handled = 0;
    MJTplWalk tw = iwc_walk(iwc);
    int hrc = _PyMethodJit_TplExpandHomeOp(&tw, be, op, &handled);
    if (handled) {
        if (ic->plan->use_owned) {
            switch (op->code) {
                case _PyJIT_TPL_TAKE_RANGE:
                case _PyJIT_TPL_PUBLISH_ITEMS:
                case _PyJIT_TPL_TAKE_HOMES:
                case _PyJIT_TPL_CLOSE_ITEMS:
                case _PyJIT_TPL_TAKE_SPAN:
                case _PyJIT_TPL_ARGS_SPEND:
                case _PyJIT_TPL_TAKE:
                case _PyJIT_TPL_EVICT:
                case _PyJIT_TPL_HOME_WRITE:
                case _PyJIT_TPL_HOME_TAKE:
                case _PyJIT_TPL_HOME_CLEAR:
                case _PyJIT_TPL_RETIRE:
                case _PyJIT_TPL_MOVE_HOMES:
                case _PyJIT_TPL_COPY_HOMES:
                    iwc->saw_mutation = 1;
                    break;
                default:
                    break;
            }
        }
        return hrc;
    }
    switch (op->code) {
        case _PyJIT_TPL_FB_LOAD:
            return iwc_expand_fb_load(iwc, be, op);
        case _PyJIT_TPL_RECIPE:
            return _PyMethodJit_TplExpandRecipe(&tw, be, op);
        case _PyJIT_TPL_OP: {
            int orc = iwc_expand_op_ins(iwc, be, op, next_op, bail_miss);
            if (orc < 0) {
                return -1;
            }
            return orc > 0 ? 2 : 0;
        }
        case _PyJIT_TPL_CHECK: {
            _PyJitRef cond = iwc_arg_ref(iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_BOOL);
            JitInsSpan bsp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
            if (cond < bsp.n && bsp.ins[cond].op == _PyJIT_OP_core_Const) {
                if (bsp.ins[cond].imm != 0) {
                    be->m->stats.const_guards_folded++;
                    _PyMethodCfg_OrAnnotFlags(be->m, jit_block_id(be->bid),
                                              MJ_ANNOT_F_CONST_GUARD_FOLD);
                    return 0;  /* statically true guard */
                }
                _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid),
                                     jit_block_id(bail_miss));
                *out_ret = -1;
                return 1;
            }
            return _PyMethodJit_BeEmitGuard(be, cond, bail_miss);
        }
        case _PyJIT_TPL_CASES:
            return iwc_expand_cases(iwc, be, op, bail_miss, out_next_bi);
        case _PyJIT_TPL_GOTO: {
            const _PyJitTplEdge *ge = TPL_EDGE(t, op->aux);
            if (iwc_edge_is_cold(iwc, ge)) {
                int32_t fb = iwc_resolve_cold_edge(iwc, ge, bail_miss, bail_interp);
                if (fb < 0) return -1;
                _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(fb));
                *out_ret = -1;
                return 1;
            }
            iwc_bind_edge(iwc, be, op->aux, _PyJIT_NO_REF);
            *out_next_bi = ge->block;
            return 0;
        }
        case _PyJIT_TPL_BRANCH: {
            int br = iwc_expand_branch(iwc, be, op, bail_miss, bail_interp, out_next_bi);
            if (br < 0) return -1;
            if (br > 0) {
                *out_ret = -1;
                return 1;
            }
            return 0;
        }
        case _PyJIT_TPL_MISS:
            _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid),
                                 jit_block_id(bail_miss));
            *out_ret = -1;
            return 1;
        case _PyJIT_TPL_EXIT:
            *out_ret = iwc_expand_exit(iwc, be, op, bail_interp);
            return *out_ret == -2 ? -1 : 1;
        default:
            ic->m->failed = 1;
            return -1;
    }
}

/* Expand a Mode-1 non-materializing builtin call word (str.startswith/endswith,
 * len, isinstance, dict.get, list.append, list.pop) using the single-owner
 * intrinsic dispatcher in special_calls.c with cold materialization on
 * any guard miss / fallback. */
/* Emit a fast cold fallback for inlined len(x) on PyVarObject C containers
 * (bytes, bytearray, and collections.deque guarded by its per-interpreter
 * tp_version_tag), avoiding materialize_one_frame() on asyncio.Queue.qsize()
 * while falling back to call.Bound1 -> miss_bid for other types (so user
 * classes with Python __len__ still materialize cleanly for sys._getframe()).
 * Returns the fallback block id, or -1 if not len(x) or on OOM. */
static int32_t
inl_try_emit_len_fallback(MJInlineCtx *ic, const _PyFbCall *cfb,
                          int a0_slot, int32_t ok_bid, int16_t ok_pslot,
                          int32_t miss_bid)
{
    MJMethod *m = ic->m;
    PyInterpreterState *interp = _PyInterpreterState_GET();
    _PyJitIntrinsicMatch match;
    if (cfb == NULL || cfb->bound.binding == NULL || ok_pslot < 0 ||
        !_PyJitIntrinsic_Match(interp, _PyJIT_INTRIN_METHOD,
                               _PyJIT_INTRIN_BOUND1, 1, NULL,
                               _PyJIT_NO_REF, cfb, &match) ||
        match.desc->id != _PyJIT_INTRIN_LEN)
    {
        return -1;
    }
    _PyCollectionsDequeAppendInfo dq;
    uint32_t dq_ver = _PyCollections_GetDequeAppendInfo(interp, &dq)
        ? dq.deque_type_version : 0;
    int owned = ic->plan->use_owned;
    int32_t fb_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t bound_bid = owned ? _PyMethodCfg_AddBlock(m, -1, 1).v : miss_bid;
    if (fb_bid < 0 || bound_bid < 0) {
        return -2;
    }

    if (owned) {
        MJBlockEmit bbe;
        inl_be_init(ic, &bbe, bound_bid, MJ_FRAME_LIVE, NULL);
        _PyJitRef ba0 = _PyMethodInline_LoadVSlotFresh(ic, &bbe, a0_slot);
        _PyJitRef cargs[2] = {
            _PyMethodJit_BeConst(
                &bbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)cfb->bound.binding),
            ba0,
        };
        int32_t csuccs[2] = { ok_bid, miss_bid };
        int16_t cpslots[2] = { ok_pslot, -1 };
        _PyMethodCfg_SetCases(m, jit_block_id(bbe.bid), _PyJIT_OP_call_Bound1,
                              cargs, 2, _PyJIT_NO_REF, 2, 0,
                              csuccs, cpslots, NULL);
    }

    MJBlockEmit fbe;
    inl_be_init(ic, &fbe, fb_bid, MJ_FRAME_LIVE, NULL);
    _PyJitRef a0 = _PyMethodInline_LoadVSlotFresh(ic, &fbe, a0_slot);
    _PyJitRef a0_o;
    if (_PyMethodInline_GuardAsObject(&fbe, a0, bound_bid, &a0_o) < 0) {
        return -2;
    }
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &fbe, a0_o, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef hit = _PyMethodJit_BeEmitBinop(
        &fbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, tp,
        _PyMethodJit_BeConst(&fbe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyBytes_Type));
    _PyJitRef is_ba = _PyMethodJit_BeEmitBinop(
        &fbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, tp,
        _PyMethodJit_BeConst(&fbe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyByteArray_Type));
    hit = _PyMethodJit_BeEmitBinop(
        &fbe, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, hit, is_ba);
    if (dq_ver != 0) {
        _PyJitRef ver = _PyMethodJit_BeLoadFieldCached(
            &fbe, tp, JIT_FIELD(Type_version), _PyJIT_REP_I64, -1);
        _PyJitRef is_dq = _PyMethodJit_BeEmitBinop(
            &fbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, ver,
            _PyMethodJit_BeConst(&fbe, _PyJIT_REP_I64, (int64_t)dq_ver));
        hit = _PyMethodJit_BeEmitBinop(
            &fbe, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, hit, is_dq);
    }
    if (_PyMethodJit_BeEmitGuard(&fbe, hit, bound_bid) < 0) {
        return -2;
    }
    _PyJitRef sz = _PyMethodJit_BeLoadFieldCached(
        &fbe, a0_o, JIT_FIELD(VarObject_size), _PyJIT_REP_I64, -1);
    _PyJitRef res = _PyMethodJit_BeEmitUnary(
        &fbe, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD, sz);
    _PyMethodJit_BeStoreTpl(&fbe, jit_tpl_slot((uint16_t)ok_pslot), res);
    _PyMethodCfg_SetJump(m, jit_block_id(fbe.bid), jit_block_id(ok_bid));
    return fb_bid;
}

/* Ordered deduplicated set of nonlocal virtual-frame slots retired before an
 * inlined builtin publishes its result.  Includes dst_slot when a spent
 * temporary aliases dst_slot (setting *out_dst_in_retire = 1 so old_dst is
 * not closed twice), clears every retired virtual slot before any close runs,
 * and closes retired operands in exact retirement order (args reversed, then
 * callable) before guarding/draining finalizers and publishing dst_slot. */
typedef struct {
    int slots[MJ_INLINE_MAX_ARGS + 2];
    _PyJitRef values[MJ_INLINE_MAX_ARGS + 2];
    int count;
} MJInlineRetireList;

static void
inl_retire_take_slot(MJInlineRetireList *list, MJInlineCtx *ic,
                     MJBlockEmit *be, int slot, int dst_slot,
                     _PyJitRef zero_w, int *out_dst_in_retire)
{
    for (int i = 0; i < list->count; i++) {
        if (list->slots[i] == slot) {
            return;
        }
    }
    assert(list->count < MJ_INLINE_MAX_ARGS + 2);
    list->values[list->count] = _PyMethodInline_ReadVSlot(ic, be, slot);
    list->slots[list->count++] = slot;
    _PyMethodInline_WriteVSlot(ic, be, slot, zero_w);
    if (slot == dst_slot) {
        *out_dst_in_retire = 1;
    }
}

static int
inl_guard_self_absent(MJInlineCtx *ic, MJBlockEmit *be, const _PyIRWord *head,
                      int32_t fail_bid)
{
    _PyJitRef self_m = _PyMethodInline_ReadVSlot(
        ic, be, _PyIR_CallOperand(head, 0));
    _PyJitRef sp = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, self_m);
    _PyJitRef sa = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_SameBool, _PyJIT_REP_BOOL,
        sp, _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0));
    return _PyMethodJit_BeEmitGuard(be, sa, fail_bid);
}

static int
inl_guard_bound_callee(MJInlineCtx *ic, MJBlockEmit *be, int fn_slot,
                       const void *def_ptr, uint16_t check_op, int32_t fail_bid)
{
    _PyJitRef fn_v = _PyMethodInline_ReadVSlot(ic, be, fn_slot);
    _PyJitRef cb_args[2] = {
        fn_v,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)def_ptr),
    };
    _PyJitRef cb_ok = _PyMethodJit_BeEmitOp(
        be, check_op, _PyJIT_REP_BOOL, 0, 0, cb_args, 2);
    return _PyMethodJit_BeEmitGuard(be, cb_ok, fail_bid);
}

static int
inl_guard_callee_type(MJInlineCtx *ic, MJBlockEmit *be, int fn_slot,
                      const PyTypeObject *expected_tp, int32_t fail_bid,
                      _PyJitRef *fn_o_out)
{
    _PyJitRef fn_v = _PyMethodInline_ReadVSlot(ic, be, fn_slot);
    _PyJitRef fn_o;
    if (_PyMethodInline_GuardAsObject(be, fn_v, fail_bid, &fn_o) < 0) {
        return -1;
    }
    _PyJitRef ftp = _PyMethodJit_BeLoadFieldCached(
        be, fn_o, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef is_tp = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, ftp,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)expected_tp));
    if (_PyMethodJit_BeEmitGuard(be, is_tp, fail_bid) < 0) {
        return -1;
    }
    *fn_o_out = fn_o;
    return 0;
}

static int
inl_retire_builtin_result(MJInlineCtx *ic, MJBlockEmit *be,
                          uint32_t cw, uint32_t nw,
                          const _PyIRWord *head, int owned,
                          int dst_slot, int fn_slot, int fn_local,
                          _PyJitRef res, int *out_did_close)
{
    *out_did_close = 0;
    if (!owned) {
        _PyMethodInline_WriteVSlot(ic, be, dst_slot, res);
        return 0;
    }
    /* Mode-1 publish-after-close parity: take & clear non-local spent
     * arguments (reverse order) and callable, close them with NODRAIN, and
     * guard with inl_emit_prepub_drain_guard BEFORE publishing res into
     * dst_slot so operand/callable finalizers observe the pre-call dst_slot
     * and cannot clobber the return value via frame.f_locals. */
    MJInlineRetireList retire = { .count = 0 };
    int dst_in_retire = 0;
    _PyJitRef zero_w = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
    int nops = _PyIR_CallSlotOperands(head[0]);
    for (int oi = nops; oi-- > 0; ) {
        if (!_PyIR_CallOperandIsLocal(head, oi)) {
            inl_retire_take_slot(&retire, ic, be,
                                 _PyIR_CallOperand(head, oi),
                                 dst_slot, zero_w, &dst_in_retire);
        }
    }
    if (!fn_local) {
        inl_retire_take_slot(&retire, ic, be, fn_slot,
                             dst_slot, zero_w, &dst_in_retire);
    }
    int pre_did_close = 0;
    if (_PyMethodInline_CloseChainWithDrains(
            ic, be, cw, nw, retire.values, retire.count,
            1, dst_slot, res, &pre_did_close) < 0)
    {
        return -1;
    }
    int post_did_close = 0;
    _PyJitRef old_dst = dst_in_retire
        ? _PyJIT_NO_REF
        : _PyMethodInline_ReadVSlot(ic, be, dst_slot);
    _PyMethodInline_WriteVSlot(ic, be, dst_slot, res);
    if (old_dst != _PyJIT_NO_REF) {
        inl_close_nodrain(be, old_dst, &post_did_close);
    }
    *out_did_close = post_did_close;
    return ic->m->failed ? -1 : 0;
}

static int32_t
inl_expand_builtin_word(MJInlineCtx *ic, MJBlockEmit *be, uint32_t cw)
{
    const MJInlinePlan *plan = ic->plan;
    MJMethod *m = ic->m;
    const _PyIRWord *head = &plan->exec->words[cw];
    int eff_h = (int)plan->eff_handler[cw];
    MJInlBuiltinCallArm barm = inl_classify_builtin_call_arm(eff_h);
    int dst_slot = (int)IR_A(head[0]);
    int fn_slot = (int)IR_B(head[0]);
    int fn_local = (head[0] & IR_F_LOCAL_B) != 0;
    int has_self = _PyIR_CallHasSelf(head[0]);
    int total = (int)IR_C(head[0]);
    const _PyFbHeader *fh = _PyIR_FbEntry(plan->exec->words, (uint32_t)IR_D(head[0]));
    const _PyFbCall *cfb = (const _PyFbCall *)fh;

    /* Ensure ample guard headroom before emitting builtin guards/intrinsics. */
    if (_PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >=
        MJ_MAX_BLOCK_GUARDS - 32)
    {
        int32_t fresh_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        if (fresh_bid < 0) {
            return -2;
        }
        _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid),
                             jit_block_id(fresh_bid));
        MJEbbState *ebb = be->ebb;
        inl_be_init(ic, be, fresh_bid, MJ_FRAME_LIVE, ebb);
        inl_invalidate_ssa_cache(ic);
    }

    int owned = plan->use_owned;
    int32_t mat_miss = owned ? _PyMethodInline_GetMatResume(ic, cw, 1) : ic->fallback_bid;
    int32_t mat_interp = owned ? _PyMethodInline_GetMatResume(ic, cw, 0) : ic->fallback_bid;
    int32_t ok_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (mat_miss < 0 || mat_interp < 0 || ok_bid < 0) {
        return -2;
    }
    int16_t ok_pslot = inl_alloc_tpl(ic);

    uint16_t call_op = 0;
    _PyJitRef args[5];
    int nargs = 0;
    int32_t err_tgt = mat_miss;

    switch (barm) {
        case MJ_INL_BUILTIN_ARM_BOUND1:
        case MJ_INL_BUILTIN_ARM_BOUND2: {
            if (has_self && inl_guard_self_absent(ic, be, head, mat_miss) < 0) {
                return -2;
            }
            if (inl_guard_bound_callee(ic, be, fn_slot, cfb->bound.def,
                                       _PyJIT_OP_call_CalleeBound, mat_miss) < 0) {
                return -2;
            }
            args[0] = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                           (int64_t)(uintptr_t)cfb->bound.binding);
            args[1] = _PyMethodInline_ReadVSlot(
                ic, be, _PyIR_CallOperand(head, has_self + 0));
            if (barm == MJ_INL_BUILTIN_ARM_BOUND1) {
                call_op = _PyJIT_OP_call_Bound1;
                nargs = 2;
                int32_t len_fb = inl_try_emit_len_fallback(
                    ic, cfb, _PyIR_CallOperand(head, has_self + 0),
                    ok_bid, ok_pslot, mat_miss);
                if (len_fb == -2) {
                    return -2;
                }
                if (len_fb >= 0) {
                    err_tgt = len_fb;
                }
            }
            else {
                args[2] = _PyMethodInline_ReadVSlot(
                    ic, be, _PyIR_CallOperand(head, has_self + 1));
                call_op = _PyJIT_OP_call_Bound2;
                nargs = 3;
            }
            break;
        }
        case MJ_INL_BUILTIN_ARM_BOUND_METHOD2: {
            _PyJitRef self_m = _PyMethodInline_ReadVSlot(
                ic, be, _PyIR_CallOperand(head, 0));
            _PyJitRef sp = _PyMethodJit_BeEmitUnary(
                be, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, self_m);
            if (_PyMethodJit_BeEmitGuard(be, sp, mat_miss) < 0) {
                return -2;
            }
            if (inl_guard_bound_callee(ic, be, fn_slot, cfb->bound.def,
                                       _PyJIT_OP_call_CalleeBoundMethod, mat_miss) < 0) {
                return -2;
            }
            call_op = _PyJIT_OP_call_BoundMethod2;
            nargs = 3;
            args[0] = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                           (int64_t)(uintptr_t)cfb->bound.binding);
            args[1] = self_m;
            args[2] = _PyMethodInline_ReadVSlot(ic, be, _PyIR_CallOperand(head, 1));
            break;
        }
        case MJ_INL_BUILTIN_ARM_BUILTIN_CLASS: {
            call_op = _PyJIT_OP_call_ClassValues;
            nargs = 4;
            args[0] = _PyMethodJit_BeThread(be);
            args[1] = _PyMethodJit_BeFrame(be);
            args[2] = _PyMethodInline_ReadVSlot(ic, be, fn_slot);
            args[3] = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)head);
            err_tgt = mat_interp;
            break;
        }
        case MJ_INL_BUILTIN_ARM_DESCR_FAST: {
            int arg_n = total - 1;
            if (arg_n < 0 || arg_n > 2) {
                m->failed = 1;
                return -2;
            }
            _PyJitRef fn_o;
            if (inl_guard_callee_type(ic, be, fn_slot, &PyMethodDescr_Type,
                                      mat_miss, &fn_o) < 0) {
                return -2;
            }
            _PyJitRef ml = _PyMethodJit_BeLoadFieldCached(
                be, fn_o, JIT_FIELD(MethodDescr_method), _PyJIT_REP_PTR, -1);
            _PyJitRef meth = _PyMethodJit_BeLoadFieldCached(
                be, ml, JIT_FIELD(MethodDef_meth), _PyJIT_REP_PTR, -1);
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
            break;
        }
        case MJ_INL_BUILTIN_ARM_BUILTIN_FAST: {
            int arg_n = total - has_self;
            if (arg_n < 0 || arg_n > 3) {
                m->failed = 1;
                return -2;
            }
            if (has_self && inl_guard_self_absent(ic, be, head, mat_miss) < 0) {
                return -2;
            }
            _PyJitRef fn_o;
            if (inl_guard_callee_type(ic, be, fn_slot, &PyCFunction_Type,
                                      mat_miss, &fn_o) < 0) {
                return -2;
            }
            _PyJitRef meth, cfunc_self;
            _PyMethodJit_BeLoadCFunctionTarget(be, fn_o, &meth, &cfunc_self);
            call_op = (uint16_t)(_PyJIT_OP_call_CValue0 + arg_n);
            nargs = 2 + arg_n;
            args[0] = meth;
            args[1] = cfunc_self;
            for (int i = 0; i < arg_n; i++) {
                args[2 + i] = _PyMethodInline_ReadVSlot(
                    ic, be, _PyIR_CallOperand(head, has_self + i));
            }
            err_tgt = mat_interp;
            break;
        }
        case MJ_INL_BUILTIN_ARM_UNSUPPORTED:
        default:
            assert(0 && "inline_plan admitted unsupported builtin call arm");
            m->failed = 1;
            return -2;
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
        _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid),
                             jit_block_id(mat_interp));
        return -1;
    }

    MJEbbState *ebb = be->ebb;
    inl_be_init(ic, be, ok_bid, MJ_FRAME_LIVE, ebb);
    inl_invalidate_ssa_cache(ic);
    _PyJitRef res = _PyMethodJit_BeLoadTpl(be, jit_tpl_slot((uint16_t)ok_pslot), _PyJIT_REP_WORD);
    uint32_t nw = cw + plan->wlen[cw];
    int did_close = 0;
    if (inl_retire_builtin_result(
            ic, be, cw, nw, head, owned, dst_slot, fn_slot, fn_local,
            res, &did_close) < 0)
    {
        return -2;
    }
    return inl_finish_word_edge(ic, be, cw, nw, did_close, 0);
}

static int
inl_emit_set_contains_epilogue(MJInlineCtx *ic, int32_t bid,
                               uint32_t cw,
                               int slot_x, int local_x,
                               int slot_y, int local_y,
                               uint32_t dest_w)
{
    MJBlockEmit ebe;
    inl_be_init(ic, &ebe, bid, MJ_FRAME_LIVE, NULL);
    _PyJitRef own_x = _PyJIT_NO_REF;
    _PyJitRef own_y = _PyJIT_NO_REF;
    _PyJitRef zero_w = _PyMethodJit_BeConst(&ebe, _PyJIT_REP_WORD, 0);
    if (!local_x) {
        assert(ic->vslot_tpl[slot_x] >= 0);
        own_x = _PyMethodJit_BeLoadTpl(
            &ebe, jit_tpl_slot((uint16_t)ic->vslot_tpl[slot_x]), _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreTpl(
            &ebe, jit_tpl_slot((uint16_t)ic->vslot_tpl[slot_x]), zero_w);
    }
    if (!local_y) {
        assert(ic->vslot_tpl[slot_y] >= 0);
        own_y = _PyMethodJit_BeLoadTpl(
            &ebe, jit_tpl_slot((uint16_t)ic->vslot_tpl[slot_y]), _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreTpl(
            &ebe, jit_tpl_slot((uint16_t)ic->vslot_tpl[slot_y]), zero_w);
    }
    int did_close = 0;
    if (own_y != _PyJIT_NO_REF) {
        inl_close_nodrain(&ebe, own_y, &did_close);
    }
    if (own_x != _PyJIT_NO_REF) {
        /* x is proven exact PyUnicode_Type, so closing it cannot finalize. */
        inl_close_nodrain(&ebe, own_x, NULL);
    }
    return inl_finish_word_edge(ic, &ebe, cw, dest_w, did_close, 1) < -1 ? -1 : 0;
}

#if SIZEOF_VOID_P > 4 && defined(_Py_COMPACT_ASCII_OBJECT) && !defined(WORDS_BIGENDIAN)
/* Emit O(1) 1-char ASCII bitmap check matching Objects/setobject.c
 * (MASK128 in smalltable[0..1], MASK64 in finger) via shared Method-JIT emitter. */
static int
inl_emit_set_ascii_fastpath(MJInlineCtx *ic, MJBlockEmit *be,
                            _PyJitRef so, _PyJitRef x_obj,
                            int32_t yes_bid, int32_t no_bid,
                            int32_t probe0_bid)
{
    return _PyMethodSpecial_EmitSetAsciiBitmapFastpath(
        ic->m, ic->root_call_w, MJ_FRAME_LIVE, ic->next_tpl_slot,
        be, so, x_obj, yes_bid, no_bid, probe0_bid);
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
    uint32_t tgt_w = (uint32_t)_PyIR_StaticTarget(plan->exec->words, cw);
    uint32_t fall_w = cw + plan->wlen[cw];
    int32_t bail_miss = _PyMethodInline_GetMatResume(ic, cw, 1);
    int32_t bail_interp = _PyMethodInline_GetMatResume(ic, cw, 0);
    int32_t yes_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t no_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t miss0_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (bail_miss < 0 || bail_interp < 0 ||
        yes_bid < 0 || no_bid < 0 || miss0_bid < 0 ||
        *ic->next_tpl_slot >= MJ_EBB_MAX_TPL) {
        m->failed = 1;
        return -2;
    }
    uint16_t ekey_slot = (*ic->next_tpl_slot)++;
    if ((uint32_t)ekey_slot + 1u > m->plan.max_tpl_slots) {
        m->plan.max_tpl_slots = (uint32_t)ekey_slot + 1u;
    }
    if (inl_emit_set_contains_epilogue(ic, yes_bid, cw,
                                       slot_x, local_x, slot_y, local_y,
                                       want_hit ? tgt_w : fall_w) < 0 ||
        inl_emit_set_contains_epilogue(ic, no_bid, cw,
                                       slot_x, local_x, slot_y, local_y,
                                       want_hit ? fall_w : tgt_w) < 0) {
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
        be, so, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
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
        be, x_obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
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
        int32_t probe0_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        if (probe0_bid < 0) {
            return -2;
        }
        if (inl_emit_set_ascii_fastpath(ic, be, so, x_obj, yes_bid, no_bid,
                                        probe0_bid) < 0) {
            return -2;
        }
        inl_be_init(ic, &pbe_storage, probe0_bid, MJ_FRAME_LIVE, NULL);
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
    _PyJitRef hash = _PyMethodJit_BeLoadFieldCached(
        pbe, p_xobj, JIT_FIELD(Unicode_hash), _PyJIT_REP_I64, -1);
    _PyJitRef has_hash = _PyMethodJit_BeEmitBinop(
        pbe, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        hash, _PyMethodJit_BeConst(pbe, _PyJIT_REP_I64, -1));
    if (_PyMethodJit_BeEmitGuard(pbe, has_hash, bail_interp) < 0) {
        return -2;
    }
    static_assert(sizeof(setentry) == 16, "Mode-1 set probe assumes 16B setentry");
    _PyJitRef mask = _PyMethodJit_BeLoadFieldCached(
        pbe, p_so, JIT_FIELD(Set_mask), _PyJIT_REP_I64, -1);
    _PyJitRef table = _PyMethodJit_BeLoadFieldCached(
        pbe, p_so, JIT_FIELD(Set_table), _PyJIT_REP_PTR, -1);
    _PyJitRef hmix = _PyMethodJit_BeMixHash(pbe, hash);
    _PyJitRef idx = _PyMethodJit_BeEmitBinop(
        pbe, _PyJIT_OP_arith_And, _PyJIT_REP_I64, hmix, mask);
    _PyJitRef off = _PyMethodJit_BeEmitBinop(
        pbe, _PyJIT_OP_arith_Shl, _PyJIT_REP_I64,
        idx, _PyMethodJit_BeConst(pbe, _PyJIT_REP_I64, 4));
    _PyJitRef eptr = _PyMethodJit_BeEmitBinop(
        pbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, table, off);
    _PyJitRef ekey = _PyMethodJit_BeLoadFieldCached(
        pbe, eptr, JIT_FIELD(SetEntry_key), _PyJIT_REP_WORD, -1);
    _PyMethodJit_BeStoreTpl(pbe, jit_tpl_slot((uint16_t)(ekey_slot)), ekey);
    _PyJitRef hit = _PyMethodJit_BeEmitBinop(
        pbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, ekey, p_xv);
    _PyMethodCfg_SetBranch(pbe->m, jit_block_id(pbe->bid), hit,
                           jit_block_id(yes_bid), jit_block_id(miss0_bid));

    MJBlockEmit mbe;
    inl_be_init(ic, &mbe, miss0_bid, MJ_FRAME_LIVE, NULL);
    _PyJitRef mk = _PyMethodJit_BeLoadTpl(&mbe, jit_tpl_slot((uint16_t)(ekey_slot)), _PyJIT_REP_WORD);
    _PyJitRef is_empty = _PyMethodJit_BeEmitBinop(
        &mbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        mk, _PyMethodJit_BeConst(&mbe, _PyJIT_REP_WORD, 0));
    _PyMethodCfg_SetBranch(m, jit_block_id(mbe.bid), is_empty,
                           jit_block_id(no_bid), jit_block_id(bail_interp));
    return m->failed ? -2 : -1;
}

/* Mode-0 / Mode-1 inline expander for Truth.Slot and BranchTruth.Slot_* on
 * collections.deque (guards tp_version_tag == dq_ver, checks VarObject.size). */
static int32_t
inl_expand_truth_slot_deque(MJInlineCtx *ic, MJBlockEmit *be,
                            uint32_t cw, int eff_h)
{
    MJMethod *m = ic->m;
    const MJInlinePlan *plan = ic->plan;
    int owned = plan->use_owned;
    _PyIRWord head = plan->exec->words[cw];
    int is_branch = (eff_h != ROP_HANDLER_Truth_Slot);
    int dst_slot = is_branch ? -1 : (int)IR_A(head);
    int val_slot = is_branch ? (int)IR_A(head) : (int)IR_B(head);
    int val_local = is_branch ? ((head & IR_F_LOCAL_A) != 0)
                              : ((head & IR_F_LOCAL_B) != 0);
    int invert = is_branch ? 0 : (int)(IR_C(head) & 1u);
    uint32_t fb_idx = is_branch ? (uint32_t)IR_B(head) : (uint32_t)IR_D(head);
    const _PyFbUnary *ufb = (const _PyFbUnary *)_PyIR_FbEntry(
        plan->exec->words, fb_idx);

    int32_t bail_miss = owned ? _PyMethodInline_GetMatResume(ic, cw, 1) : ic->fallback_bid;
    if (bail_miss < 0) {
        return -2;
    }
    _PyJitRef v = _PyMethodInline_ReadVSlot(ic, be, val_slot);
    _PyJitRef obj;
    if (_PyMethodInline_GuardAsObject(be, v, bail_miss, &obj) < 0) {
        return -2;
    }
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef tv = _PyMethodJit_BeLoadFieldCached(
        be, tp, JIT_FIELD(Type_version), _PyJIT_REP_I64, -1);
    _PyJitRef tv_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        tv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)ufb->type_version));
    if (_PyMethodJit_BeEmitGuard(be, tv_ok, bail_miss) < 0) {
        return -2;
    }
    _PyJitRef sz = _PyMethodJit_BeLoadFieldCached(
        be, obj, JIT_FIELD(VarObject_size), _PyJIT_REP_I64, -1);
    _PyJitRef zero_i = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0);

    if (is_branch) {
        uint16_t cmp_op = (eff_h == ROP_HANDLER_BranchTruth_Slot_BRANCH_IF_FALSE)
            ? _PyJIT_OP_arith_Eq : _PyJIT_OP_arith_Ne;
        _PyJitRef take = _PyMethodJit_BeEmitBinop(
            be, cmp_op, _PyJIT_REP_BOOL, sz, zero_i);
        uint32_t next_w = cw + plan->wlen[cw];
        uint32_t tgt_w = (uint32_t)_PyIR_StaticTarget(plan->exec->words, cw);
        int32_t tgt_bid = ic->word_bid[tgt_w];
        int32_t next_bid = ic->word_bid[next_w];
        if (owned && !val_local) {
            int32_t t_arm = _PyMethodCfg_AddBlock(m, -1, 0).v;
            int32_t f_arm = _PyMethodCfg_AddBlock(m, -1, 0).v;
            if (t_arm < 0 || f_arm < 0) {
                return -2;
            }
            MJBlockEmit tbe, fbe;
            inl_be_init(ic, &tbe, t_arm, MJ_FRAME_LIVE, NULL);
            inl_invalidate_ssa_cache(ic);
            _PyJitRef tv = _PyMethodInline_ReadVSlot(ic, &tbe, val_slot);
            _PyMethodInline_WriteVSlot(ic, &tbe, val_slot,
                                       _PyMethodJit_BeConst(&tbe, _PyJIT_REP_WORD, 0));
            int t_did_close = 0;
            inl_close_nodrain(&tbe, tv, &t_did_close);
            if (inl_finish_word_edge(ic, &tbe, cw, tgt_w, t_did_close, 1) < -1) {
                return -2;
            }
            inl_be_init(ic, &fbe, f_arm, MJ_FRAME_LIVE, NULL);
            inl_invalidate_ssa_cache(ic);
            _PyJitRef fv = _PyMethodInline_ReadVSlot(ic, &fbe, val_slot);
            _PyMethodInline_WriteVSlot(ic, &fbe, val_slot,
                                       _PyMethodJit_BeConst(&fbe, _PyJIT_REP_WORD, 0));
            int f_did_close = 0;
            inl_close_nodrain(&fbe, fv, &f_did_close);
            if (inl_finish_word_edge(ic, &fbe, cw, next_w, f_did_close, 1) < -1) {
                return -2;
            }
            tgt_bid = t_arm;
            next_bid = f_arm;
        }
        _PyMethodCfg_SetBranch(be->m, jit_block_id(be->bid), take,
                               jit_block_id(tgt_bid), jit_block_id(next_bid));
        return m->failed ? -2 : -1;
    }

    _PyJitRef nz = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, sz, zero_i);
    _PyJitRef targs[2] = {
        nz, _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, invert ? 1 : 0),
    };
    _PyJitRef res = _PyMethodJit_BeEmitOp(
        be, _PyJIT_OP_val_TruthObject, _PyJIT_REP_WORD, 0, 0, targs, 2);
    int did_close = 0;
    uint32_t nw = cw + plan->wlen[cw];
    if (owned) {
        _PyJitRef taken_v = _PyJIT_NO_REF;
        int dst_in_taken = 0;
        if (!val_local) {
            taken_v = v;
            _PyMethodInline_WriteVSlot(ic, be, val_slot,
                                       _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
            if (val_slot == dst_slot) {
                dst_in_taken = 1;
            }
        }
        int pre_did_close = 0;
        if (taken_v != _PyJIT_NO_REF) {
            inl_close_nodrain(be, taken_v, &pre_did_close);
            if (pre_did_close &&
                inl_emit_prepub_drain_guard(ic, be, cw, nw, dst_slot, res) < 0)
            {
                return -2;
            }
        }
        _PyJitRef old_dst = dst_in_taken
            ? _PyJIT_NO_REF
            : _PyMethodInline_ReadVSlot(ic, be, dst_slot);
        _PyMethodInline_WriteVSlot(ic, be, dst_slot, res);
        if (old_dst != _PyJIT_NO_REF) {
            inl_close_nodrain(be, old_dst, &did_close);
        }
    }
    else {
        _PyMethodInline_WriteVSlot(ic, be, dst_slot, res);
    }
    return inl_finish_word_edge(ic, be, cw, nw, did_close, 0);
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
    int32_t none_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t obj_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (bail_miss < 0 || none_bid < 0 || obj_bid < 0) {
        return -2;
    }
    uint32_t next_w = cw + plan->wlen[cw];
    uint32_t tgt_w = is_branch
        ? (uint32_t)_PyIR_StaticTarget(plan->exec->words, cw)
        : next_w;
    uint32_t none_w = is_branch
        ? ((eff_h == ROP_HANDLER_BranchTruth_Plain_BRANCH_IF_FALSE) ? tgt_w : next_w)
        : next_w;
    uint32_t obj_w = is_branch
        ? ((eff_h == ROP_HANDLER_BranchTruth_Plain_BRANCH_IF_FALSE) ? next_w : tgt_w)
        : next_w;

    _PyJitRef v = _PyMethodInline_ReadVSlot(ic, be, val_slot);
    _PyJitRef is_none = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_ExactNone, _PyJIT_REP_BOOL, v);
    _PyMethodCfg_SetBranch(be->m, jit_block_id(be->bid), is_none,
                           jit_block_id(none_bid), jit_block_id(obj_bid));

    /* Arm 0: value is None */
    MJBlockEmit nbe;
    inl_be_init(ic, &nbe, none_bid, MJ_FRAME_LIVE, NULL);
    inl_invalidate_ssa_cache(ic);
    int none_did_close = 0;
    if (!val_local) {
        _PyJitRef tv = _PyMethodInline_ReadVSlot(ic, &nbe, val_slot);
        _PyMethodInline_WriteVSlot(ic, &nbe, val_slot,
                                   _PyMethodJit_BeConst(&nbe, _PyJIT_REP_WORD, 0));
        /* Value is proven None (immortal), so closing it cannot finalize. */
        inl_close_nodrain(&nbe, tv, NULL);
    }
    if (!is_branch) {
        _PyJitRef res = _PyMethodJit_BeConst(
            &nbe, _PyJIT_REP_WORD,
            (int64_t)_PyValue_Word(invert ? PyValue_True : PyValue_False));
        _PyJitRef old_dst = _PyMethodInline_ReadVSlot(ic, &nbe, dst_slot);
        _PyMethodInline_WriteVSlot(ic, &nbe, dst_slot, res);
        inl_close_nodrain(&nbe, old_dst, &none_did_close);
    }
    if (inl_finish_word_edge(ic, &nbe, cw, none_w, none_did_close, 1) < -1) {
        return -2;
    }

    /* Arm 1: value must be heap-type instance matching ufb->type_version */
    MJBlockEmit obe;
    inl_be_init(ic, &obe, obj_bid, MJ_FRAME_LIVE, NULL);
    inl_invalidate_ssa_cache(ic);
    _PyJitRef ov = _PyMethodInline_ReadVSlot(ic, &obe, val_slot);
    _PyJitRef obj;
    if (_PyMethodInline_GuardAsObject(&obe, ov, bail_miss, &obj) < 0) {
        return -2;
    }
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &obe, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef tv = _PyMethodJit_BeLoadFieldCached(
        &obe, tp, JIT_FIELD(Type_version), _PyJIT_REP_I64, -1);
    _PyJitRef tv_ok = _PyMethodJit_BeEmitBinop(
        &obe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        tv, _PyMethodJit_BeConst(&obe, _PyJIT_REP_I64, (int64_t)ufb->type_version));
    if (_PyMethodJit_BeEmitGuard(&obe, tv_ok, bail_miss) < 0) {
        return -2;
    }
    _PyJitRef flags = _PyMethodJit_BeLoadFieldCached(
        &obe, tp, JIT_FIELD(Type_flags), _PyJIT_REP_I64, -1);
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
    int obj_did_close = 0;
    if (!is_branch) {
        _PyJitRef res = _PyMethodJit_BeConst(
            &obe, _PyJIT_REP_WORD,
            (int64_t)_PyValue_Word(invert ? PyValue_False : PyValue_True));
        int dst_in_taken = (!val_local && val_slot == dst_slot);
        int pre_did_close = 0;
        if (taken_ov != _PyJIT_NO_REF) {
            inl_close_nodrain(&obe, taken_ov, &pre_did_close);
            if (pre_did_close &&
                inl_emit_prepub_drain_guard(ic, &obe, cw, obj_w, dst_slot, res) < 0)
            {
                return -2;
            }
        }
        _PyJitRef old_dst = dst_in_taken
            ? _PyJIT_NO_REF
            : _PyMethodInline_ReadVSlot(ic, &obe, dst_slot);
        _PyMethodInline_WriteVSlot(ic, &obe, dst_slot, res);
        if (old_dst != _PyJIT_NO_REF) {
            inl_close_nodrain(&obe, old_dst, &obj_did_close);
        }
    }
    else if (taken_ov != _PyJIT_NO_REF) {
        inl_close_nodrain(&obe, taken_ov, &obj_did_close);
    }
    return inl_finish_word_edge(ic, &obe, cw, obj_w, obj_did_close, 1);
}

static int
iwc_expand_close_run(InlWordCtx *iwc, MJBlockEmit *be,
                     const _PyJitTplBlock *tb, int start_i, int *out_last_i)
{
    MJInlineCtx *ic = iwc->ic;
    const _PyJitTpl *t = iwc->tpl;
    _PyJitRef cvals[MJ_MAT_MAX_POST_CLOSES];
    int nc = 0;
    int j = start_i;
    while (j < tb->nops) {
        const _PyJitTplOp *cop = TPL_OP(t, tb->ops + j);
        if (cop->code != _PyJIT_TPL_CLOSE &&
            !(cop->code == _PyJIT_TPL_OP && cop->op == _PyJIT_OP_own_Close))
        {
            break;
        }
        _PyJitRef cv = iwc_arg_ref(iwc, be, TPL_ARG(t, cop, 0), _PyJIT_REP_WORD);
        if (cv != _PyJIT_NO_REF) {
            if (nc >= MJ_MAT_MAX_POST_CLOSES) {
                ic->m->failed = 1;
                return -1;
            }
            cvals[nc++] = cv;
        }
        j++;
    }
    int has_pub = 0;
    int pub_idx = -1;
    int pub_dst_slot = 0;
    _PyJitRef pub_val = _PyJIT_NO_REF;
    if (j < tb->nops && TPL_OP(t, tb->ops + j)->code == _PyJIT_TPL_HOME_WRITE) {
        const _PyJitTplOp *pop = TPL_OP(t, tb->ops + j);
        pub_dst_slot = (int)iwc->opd[pop->aux];
        pub_val = iwc_arg_ref(iwc, be, TPL_ARG(t, pop, 0), _PyJIT_REP_WORD);
        has_pub = 1;
        pub_idx = j;
    }
    else if (j + 1 < tb->nops &&
             TPL_OP(t, tb->ops + j)->code == _PyJIT_TPL_HOME_OLD &&
             TPL_OP(t, tb->ops + j + 1)->code == _PyJIT_TPL_HOME_WRITE)
    {
        int handled_old = 0;
        MJTplWalk old_tw = iwc_walk(iwc);
        if (_PyMethodJit_TplExpandHomeOp(
                &old_tw, be, TPL_OP(t, tb->ops + j), &handled_old) < 0)
        {
            return -1;
        }
        const _PyJitTplOp *pop = TPL_OP(t, tb->ops + j + 1);
        pub_dst_slot = (int)iwc->opd[pop->aux];
        pub_val = iwc_arg_ref(iwc, be, TPL_ARG(t, pop, 0), _PyJIT_REP_WORD);
        has_pub = 1;
        pub_idx = j + 1;
    }
    uint32_t resume_cw = iwc->cw + iwc->wlen;
    if (!has_pub && j < tb->nops) {
        const _PyJitTplOp *term_op = TPL_OP(t, tb->ops + tb->nops - 1);
        if (term_op->code == _PyJIT_TPL_EXIT && term_op->aux == 1) {
            resume_cw = (uint32_t)iwc->opd[TPL_ARG(t, term_op, 0)->index];
        }
        else if (term_op->code == _PyJIT_TPL_GOTO) {
            const _PyJitTplEdge *ge = TPL_EDGE(t, term_op->aux);
            int32_t gw = _PyMethodInline_TplTrivialExitWord(
                t, iwc->opd, iwc->consts, iwc->cw, iwc->wlen, ge->block, 0, 0);
            if (gw >= 0) {
                resume_cw = (uint32_t)gw;
            }
        }
    }
    if (ic->m->failed ||
        _PyMethodInline_CloseChainWithDrains(
            ic, be, iwc->cw, resume_cw, cvals, nc,
            has_pub, pub_dst_slot, pub_val, &iwc->did_close) < 0)
    {
        return -1;
    }
    if (has_pub) {
        if (iwc->did_close &&
            inl_emit_prepub_drain_guard(
                ic, be, iwc->cw, resume_cw, pub_dst_slot, pub_val) < 0)
        {
            return -1;
        }
        iwc->did_close = 0;
        _PyMethodInline_WriteVSlot(ic, be, pub_dst_slot, pub_val);
        *out_last_i = pub_idx;
    }
    else {
        *out_last_i = j - 1;
    }
    return 0;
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
                be, tstate, JIT_FIELD(Thread_eval_breaker), _PyJIT_REP_I64, -1);
            _PyJitRef fn = _PyMethodInline_GetCalleeFunc(ic, be);
            _PyJitRef ccode = _PyMethodJit_BeLoadFieldCached(
                be, fn, JIT_FIELD(Function_code), _PyJIT_REP_PTR, -1);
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
            _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid),
                                 jit_block_id(ic->word_bid[nw]));
            return -1;
        }
        return (int32_t)nw;
    }
    if (eff_h == ROP_HANDLER_Jump_Direct) {
        int tgt = _PyIR_StaticTarget(plan->exec->words, cw);
        _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid),
                             jit_block_id(ic->word_bid[tgt]));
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
            .op = _PyJIT_OP_thread_Load, .rep = _PyJIT_REP_I64, .nargs = 1,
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
        _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid),
                             jit_block_id(ic->word_bid[tgt]));
        return -1;
    }
    if (eff_h == ROP_HANDLER_Truth_Slot ||
        eff_h == ROP_HANDLER_BranchTruth_Slot_BRANCH_IF_FALSE ||
        eff_h == ROP_HANDLER_BranchTruth_Slot_BRANCH_IF_TRUE) {
        return inl_expand_truth_slot_deque(ic, be, cw, eff_h);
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
            be, o, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        _PyJitRef ver = _PyMethodJit_BeLoadFieldCached(
            be, tp, JIT_FIELD(Type_version), _PyJIT_REP_I64, -1);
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
        int did_close = 0;
        uint32_t nw = cw + plan->wlen[cw];
        if (owned) {
            _PyJitRef result = _PyMethodJit_BeDup(be, item);
            if (!obj_local) {
                _PyMethodInline_WriteVSlot(ic, be, obj_slot,
                                           _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                inl_close_nodrain(be, v, &did_close);
                if (did_close) {
                    if (inl_emit_prepub_drain_guard(
                            ic, be, cw, nw, dst_slot, result) < 0)
                    {
                        return -2;
                    }
                    did_close = 0;
                }
            }
            _PyJitRef old_dst = _PyMethodInline_ReadVSlot(ic, be, dst_slot);
            _PyMethodInline_WriteVSlot(ic, be, dst_slot, result);
            inl_close_nodrain(be, old_dst, &did_close);
        }
        else {
            _PyMethodInline_WriteVSlot(ic, be, dst_slot, item);
        }
        return inl_finish_word_edge(ic, be, cw, nw, did_close, 0);
    }

    InlWordCtx iwc;
    iwc_init(&iwc, ic, cw, eff_h);
    int32_t bail_miss = owned ? _PyMethodInline_GetMatResume(ic, cw, 1) : ic->fallback_bid;
    int32_t bail_interp = owned ? _PyMethodInline_GetMatResume(ic, cw, 0) : ic->fallback_bid;
    if (bail_miss < 0 || bail_interp < 0) {
        return -2;
    }

    int baked_did_close = 0;
    int baked = inl_try_baked_global(ic, be, cw, eff_h, bail_miss, &baked_did_close);
    if (baked < 0) {
        return -2;
    }
    if (baked > 0) {
        uint32_t nw = cw + plan->wlen[cw];
        return inl_finish_word_edge(ic, be, cw, nw, baked_did_close, 0);
    }

    int cur_bi = 0;
    int steps = 0;
    while (cur_bi >= 0 && !ic->m->failed && steps++ < iwc.tpl->nblocks) {
        const _PyJitTplBlock *tb = TPL_BLOCK(iwc.tpl, cur_bi);
        int next_bi = -1;
        for (int i = 0; i < tb->nops && !ic->m->failed; i++) {
            const _PyJitTplOp *op = TPL_OP(iwc.tpl, tb->ops + i);
            if (owned &&
                (op->code == _PyJIT_TPL_CLOSE ||
                 (op->code == _PyJIT_TPL_OP && op->op == _PyJIT_OP_own_Close)))
            {
                if (iwc_expand_close_run(&iwc, be, tb, i, &i) < 0) {
                    return -2;
                }
                continue;
            }
            const _PyJitTplOp *next_op = (i + 1 < tb->nops)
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

/* ---- Mode 0 two-phase AttrWrite.Shape and object-guard helpers ---- */

int
_PyMethodInline_GuardUncounted(MJInlineCtx *ic, MJBlockEmit *be, _PyJitRef v)
{
    if (be->ebb != NULL && (_PyMethodJit_EbbFlags(be->ebb, v) & MJ_FACT_UNCOUNTED)) {
        return 0;
    }
    return _PyMethodJit_BeEmitGuard(be, inl_emit_is_uncounted(be, v),
                                    ic->fallback_bid);
}

static _PyJitRef
inl_emit_node(MJBlockEmit *be, _PyJitNode n, _PyJitRep rep)
{
    return _PyMethodJit_BeEmitOp(be, n.ins.op, rep, n.ins.field, n.ins.imm,
                                 n.args, n.ins.nargs);
}

int
_PyMethodInline_GuardNotDying(MJBlockEmit *be, _PyJitRef v,
                              int min_rc, int32_t fallback_bid)
{
    if (be->ebb != NULL && (_PyMethodJit_EbbFlags(be->ebb, v) & MJ_FACT_UNCOUNTED)) {
        return 0;
    }
    _PyJitRef is_unc = inl_emit_is_uncounted(be, v);
    _PyJitRef obj_p = inl_emit_node(be, _PyJitB_val_AsObject(v), _PyJIT_REP_PTR);
    _PyJitRef none_p = _PyMethodJit_BeConst(
        be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&_Py_NoneStruct);
    _PyJitRef unc_mask = inl_emit_node(
        be, _PyJitB_arith_Sub(_PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0), is_unc),
        _PyJIT_REP_PTR);
    _PyJitRef diff = inl_emit_node(
        be, _PyJitB_arith_Xor(obj_p, none_p), _PyJIT_REP_PTR);
    _PyJitRef masked = inl_emit_node(
        be, _PyJitB_arith_And(diff, unc_mask), _PyJIT_REP_PTR);
    _PyJitRef safe_obj = inl_emit_node(
        be, _PyJitB_arith_Xor(obj_p, masked), _PyJIT_REP_PTR);
    _PyJitRef rc32 = inl_emit_node(
        be, _PyJitB_mem_Load32(safe_obj, (int64_t)offsetof(PyObject, ob_refcnt)),
        _PyJIT_REP_I64);
    _PyJitRef alive = inl_emit_node(
        be, _PyJitB_arith_LtU(_PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)min_rc),
                              rc32),
        _PyJIT_REP_BOOL);
    return _PyMethodJit_BeEmitGuard(be, alive, fallback_bid);
}

int
_PyMethodInline_GuardAsObject(MJBlockEmit *be, _PyJitRef word,
                              int32_t fallback_bid, _PyJitRef *out_obj)
{
    /* PyValue_NULL (0x0) has zero upper tag bits and satisfies val.IsObject,
     * so guard val.Present before val.IsObject to prevent NULL dereferences. */
    _PyJitRef pres = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_Present,
                                              _PyJIT_REP_BOOL, word);
    if (_PyMethodJit_BeEmitGuard(be, pres, fallback_bid) < 0) {
        return -1;
    }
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
        be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef cur_tv = _PyMethodJit_BeLoadFieldCached(
        be, tp, JIT_FIELD(Type_version), _PyJIT_REP_I64, -1);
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
