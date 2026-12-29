/*
 * Generic .rop template expansion driver lowering planned _PyCodeExec words
 * from generated_jit_templates.h into flat-CFG _PyJitIR blocks (MJMethod).
 *
 * Frame-slot writes update Frame.slots[s] immediately at every block boundary,
 * branch, C call, guard, and exit so guard misses and exceptions see canonical
 * frame memory without cross-block shadow state; intra-word cross-block SSA
 * values travel through dedicated tpl spill slots. Hand-lowered fast paths
 * live in special_*.c and small-callee virtual-frame expansion in inline_*.c.
 */

#include "Python.h"
#include "pycore_attr_recipe.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_dict.h"
#include "pycore_finalizer_queue.h"
#include "pycore_frame.h"
#include "pycore_genobject.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_ir_exception.h"
#include "pycore_lazyimportobject.h"
#include "pycore_methodobject.h"
#include "pycore_object.h"
#include "pycore_rop_metadata.h"
#include "pycore_tstate.h"
#include "pycore_tuple.h"
#include "pycore_typeobject.h"
#include "jit_intrinsic_emit.h"
#include "jit_ir.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "expand.h"
#include "special.h"

static const _PyFbHeader *
word_fb_entry(const WordCtx *wc)
{
    for (int i = 0; i < wc->tpl->noperands; i++) {
        if (TPL_OPERAND(wc->tpl, i)->kind == _PyJIT_TPLOPD_FB) {
            return _PyIR_FbEntry(wc->m->words, (uint32_t)wc->opd[i]);
        }
    }
    return NULL;
}

static _PyCodeExec *
mj_resolve_property_exec(const _PyIRWord *words, uint32_t w)
{
    uint32_t fb_idx = IR_D(words[w]);
    if (fb_idx == IR_FB_SHARED) {
        return NULL;
    }
    const _PyFbHeader *fh = _PyIR_FbEntry(words, fb_idx);
    if (fh == NULL || fh->kind != FB_ATTR) {
        return NULL;
    }
    const _PyFbAttr *afb = (const _PyFbAttr *)fh;
    uint32_t fver = afb->func_version;
    if (afb->type_version == 0 || !_PyFunction_IsVersionValid(fver)) {
        return NULL;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    const struct _func_version_cache_item *vslot =
        &interp->func_state.func_version_cache[fver % FUNC_VERSION_CACHE_SIZE];
    PyFunctionObject *live_func = vslot->func;
    _PyCodeExec *exec = NULL;
    if (live_func != NULL && live_func->func_version == fver) {
        PyObject *co = live_func->func_code;
        exec = (co != NULL && PyCode_Check(co)) ? ((PyCodeObject *)co)->_co_exec : NULL;
    }
    else if (vslot->code != NULL && PyCode_Check(vslot->code) &&
             ((PyCodeObject *)vslot->code)->co_version == fver) {
        exec = ((PyCodeObject *)vslot->code)->_co_exec;
    }
    return mj_callee_exec_is_stable(exec) ? exec : NULL;
}

static void
mj_erase_eager_return_slot(MJMethod *m, JitBlockId bid, _PyJitRef frame)
{
    JitInsSpan bsp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, bid));
    int32_t rs_k = -1;
    for (int32_t k = (int32_t)bsp.n - 1; k >= 0; k--) {
        const _PyJitIns *ki = &bsp.ins[k];
        if (ki->snap != _PyJIT_NO_SNAP ||
            _PyJit_Ops[ki->op].lowering == _PyJIT_LOWER_CALL) {
            break;
        }
        if ((ki->op == _PyJIT_OP_frame_InitHdr ||
             ki->op == _PyJIT_OP_frame_WriteHdr) &&
            ki->nargs == 2 &&
            _PyJitSpan_Operands(bsp, ki)[0] == frame &&
            ki->field == _PyJIT_FIELD_Frame_return_slot) {
            rs_k = k;
            break;
        }
    }
    if (rs_k >= 0) {
        JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
        if (rw == NULL) {
            m->failed = 1;
            return;
        }
        _PyJitRw_Erase(rw, (uint32_t)rs_k);
        if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
            m->failed = 1;
        }
    }
}

static void
mj_configure_fast_call_tuple2(MJMethod *m, uint32_t w, uint32_t ret_w,
                              uint16_t dst_slot, const _PyCodeExec *callee_exec,
                              MJTermDispatch *dp)
{
    if (m->plan.can_fast_tuple2 &&
        m->winfo[w].tuple2_call_ret_w == ret_w) {
        dp->post_kind = MJ_FC_POST_TAIL_T2;
        return;
    }
    if (callee_exec != NULL &&
        _PyMethodPlan_CodeMayFastTuple2(callee_exec) &&
        ret_w < m->nwords && m->winfo[ret_w].is_head &&
        m->winfo[ret_w].lowered) {
        uint16_t uh = m->winfo[ret_w].handler;
        if (uh == ROP_HANDLER_Unpack_Tuple ||
            uh == ROP_HANDLER_Unpack_Generic) {
            _PyIRWord uw = m->words[ret_w];
            uint32_t ulen = (uint32_t)_PyIR_WordLength(uw);
            uint32_t after_w = ret_w + ulen;
            if (IR_A(uw) == 2 && IR_B(uw) == dst_slot &&
                (uw & IR_F_LOCAL_B) == 0 &&
                after_w < m->nwords && m->winfo[after_w].is_head &&
                m->winfo[after_w].lowered &&
                m->winfo[after_w].entry_block >= 0) {
                int s0 = _PyIR_SpanElement(&m->words[ret_w], uh, 0);
                int s1 = _PyIR_SpanElement(&m->words[ret_w], uh, 1);
                if (s0 != s1 && s0 != (int)dst_slot && s1 != (int)dst_slot) {
                    dp->post_kind = MJ_FC_POST_UNPACK2;
                    dp->after_unpack_w = after_w;
                    dp->unpack_slot0 = (uint16_t)s0;
                    dp->unpack_slot1 = (uint16_t)s1;
                }
            }
        }
    }
}

int32_t
_PyMethodJit_TargetWordBlock(MJMethod *m, uint32_t target_w)
{
    if (target_w >= m->nwords) {
        return _PyMethodCfg_GetInterpretBlock(m, target_w).v;
    }
    if (m->winfo[target_w].lowered && m->winfo[target_w].entry_block >= 0) {
        return m->winfo[target_w].entry_block;
    }
    return _PyMethodCfg_GetInterpretBlock(m, target_w).v;
}

/* ---- Unified template-walker core parameterized by MJHomeOps ---- */

/* Canonical memory invariant: every Python frame slot lives in frame->slots[s]
 * at every block boundary, branch, C call, guard, and exit. Writes (HOME_WRITE,
 * HOME_CLEAR, TAKE, EVICT) update frame->slots[s] immediately, so guard misses
 * and exceptions require zero snapshot reconstruction. Template-internal
 * cross-block SSA values travel in dedicated stack spill slots via
 * trace.TplLoad / trace.TplStore. */

static _PyJitRef
wc_read_val(WordCtx *wc, MJBlockEmit *be, uint16_t v)
{
    if (wc->cur_val[v] != _PyJIT_NO_REF) {
        return wc->cur_val[v];
    }
    if (wc->val_recipe[v] >= 0) {
        return (_PyJitRef)(MJ_REF_RECIPE + (uint32_t)wc->val_recipe[v]);
    }
    if (wc->val_cstate[v] == 1) {
        _PyJitRef r = _PyMethodJit_BeConst(be, wc->val_rep[v], wc->val_cval[v]);
        wc->cur_val[v] = r;
        return r;
    }
    if (wc->val_slot[v] >= 0) {
        _PyJitRef r = _PyMethodJit_BeLoadTpl(be, jit_tpl_slot((uint16_t)wc->val_slot[v]), wc->val_rep[v]);
        wc->cur_val[v] = r;
        return r;
    }
    /* Value was a local home that HOME_TAKE did not take -> NULL / unused */
    return _PyJIT_NO_REF;
}

static void
wc_def_val(WordCtx *wc, MJBlockEmit *be, uint16_t v, _PyJitRef r)
{
    wc->cur_val[v] = r;
    wc->val_recipe[v] = -1;
    if (wc->val_slot[v] >= 0 && r < MJ_REF_RECIPE) {
        _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)wc->val_slot[v]), r);
    }
}

static _PyJitRef
frame_home_load(void *ctx, MJBlockEmit *be, int slot)
{
    (void)ctx;
    return _PyMethodJit_BeLoadHome(be, slot);
}

static void
frame_home_store(void *ctx, MJBlockEmit *be, int slot, _PyJitRef val)
{
    (void)ctx;
    _PyMethodJit_BeStoreHome(be, slot, val);
}

static void
frame_home_close(void *ctx, MJBlockEmit *be, _PyJitRef val, int track_drain)
{
    (void)ctx;
    _PyMethodJit_BeCloseEx(be, val, !track_drain);
}

static int16_t
frame_home_alloc_tpl(void *ctx)
{
    return alloc_tpl_slot((WordCtx *)ctx);
}

static _PyJitRef
frame_home_read_name(void *ctx, MJBlockEmit *be, uint64_t name_idx)
{
    WordCtx *wc = (WordCtx *)ctx;
    if (wc->m->code->co_names == NULL ||
        !PyTuple_Check(wc->m->code->co_names) ||
        name_idx >= (uint64_t)PyTuple_GET_SIZE(wc->m->code->co_names)) {
        wc->m->failed = 1;
        return _PyJIT_NO_REF;
    }
    return _PyMethodJit_BeConst(
        be, _PyJIT_REP_PTR,
        (int64_t)(uintptr_t)_PyTrace_NameAt(wc->m->code, name_idx));
}

static _PyJitRef
frame_home_frame_ref(void *ctx, MJBlockEmit *be)
{
    (void)ctx;
    return _PyMethodJit_BeFrame(be);
}

static _PyJitRef
frame_home_addr(void *ctx, MJBlockEmit *be, int slot)
{
    (void)ctx;
    if (be->ebb != NULL) {
        be->ebb->nslots_used = 0;
    }
    _PyJitRef frame = _PyMethodJit_BeFrame(be);
    _PyJitRef a0[1] = {frame};
    _PyJitIns ins0 = {
        .op = _PyJIT_OP_frame_SlotAddr, .rep = _PyJIT_REP_PTR, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
    };
    _PyJitRef base = _PyMethodJit_BeEmit(be, &ins0, a0);
    _PyJitRef off = _PyMethodJit_BeConst(
        be, _PyJIT_REP_I64, (int64_t)((size_t)slot * sizeof(PyValue)));
    _PyJitRef a1[2] = {base, off};
    _PyJitIns ins1 = {
        .op = _PyJIT_OP_obj_AddressAt, .rep = _PyJIT_REP_PTR, .nargs = 2,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
    };
    return _PyMethodJit_BeEmit(be, &ins1, a1);
}

static const _PyFbHeader *
frame_home_fb_entry(void *ctx)
{
    return word_fb_entry((const WordCtx *)ctx);
}

static _PyJitRef
frame_home_read_val(void *ctx, MJBlockEmit *be, uint16_t v)
{
    return wc_read_val((WordCtx *)ctx, be, v);
}

static void
frame_home_def_val(void *ctx, MJBlockEmit *be, uint16_t v, _PyJitRef r)
{
    wc_def_val((WordCtx *)ctx, be, v, r);
}

static const MJHomeOps FrameHomeOps = {
    .owned = 1,
    .is_vframe = 0,
    .load_slot = frame_home_load,
    .store_slot = frame_home_store,
    .close_val = frame_home_close,
    .alloc_tpl = frame_home_alloc_tpl,
    .read_name = frame_home_read_name,
    .frame_ref = frame_home_frame_ref,
    .home_addr = frame_home_addr,
    .fb_entry = frame_home_fb_entry,
    .read_val = frame_home_read_val,
    .def_val = frame_home_def_val,
};

static inline MJTplWalk
wc_walk(WordCtx *wc)
{
    return (MJTplWalk){
        .m = wc->m,
        .words = wc->m->words,
        .code = wc->m->code,
        .w = wc->w,
        .wlen = wc->wlen,
        .tpl = wc->tpl,
        .consts = wc->consts,
        .opd = wc->opd,
        .opd_local = wc->opd_local,
        .cur_val = wc->cur_val,
        .val_slot = wc->val_slot,
        .val_rep = wc->val_rep,
        .val_recipe = wc->val_recipe,
        .items_old_slot = wc->items_old_slot,
        .nitems_old = &wc->nitems_old,
        .recipes = wc->recipes,
        .nrecipes = &wc->nrecipes,
        .home = &FrameHomeOps,
        .home_ctx = wc,
    };
}

void
_PyMethodJit_TplDecodeOperands(MJTplWalk *tw, const _PyFbHeader **out_fb)
{
    const _PyJitTpl *t = tw->tpl;
    const _PyIRWord *w = &tw->words[tw->w];
    if (out_fb != NULL) {
        *out_fb = NULL;
    }
    for (int i = 0; i < t->noperands; i++) {
        const _PyJitTplOperand *o = TPL_OPERAND(t, i);
        tw->opd_local[i] = 0;
        if (o->kind == _PyJIT_TPLOPD_CALL_HOME) {
            tw->opd[i] = (uint64_t)_PyIR_CallOperand(
                w, _PyIR_CallHasSelf(w[0]) + (int)o->offset - 1);
            continue;
        }
        uint64_t v = field_bits(w, o->offset, o->bits);
        switch (o->kind) {
            case _PyJIT_TPLOPD_HOME:
                tw->opd[i] = v + o->part;
                tw->opd_local[i] = (uint8_t)(
                    o->local == 1 || (o->local == 0 && ((w[0] >> o->flag) & 1)));
                break;
            case _PyJIT_TPLOPD_TARGET: {
                int64_t d = Py_ARITHMETIC_RIGHT_SHIFT(
                    int64_t, (int64_t)(v << (64 - o->bits)), 64 - o->bits);
                tw->opd[i] = (uint64_t)((int64_t)tw->w + 1 + d);
                break;
            }
            case _PyJIT_TPLOPD_FB:
                tw->opd[i] = v;
                if (out_fb != NULL) {
                    *out_fb = _PyIR_FbEntry(tw->words, (uint32_t)v);
                }
                break;
            default:
                tw->opd[i] = v;
                break;
        }
    }
}

void
_PyMethodJit_WcDecodeOperands(WordCtx *wc)
{
    MJTplWalk tw = wc_walk(wc);
    _PyMethodJit_TplDecodeOperands(&tw, NULL);
}

_PyJitRef
_PyMethodJit_TplArgRef(MJTplWalk *tw, MJBlockEmit *be,
                       const _PyJitTplArg *a, uint8_t rep)
{
    const MJHomeOps *h = tw->home;
    switch (a->kind) {
        case _PyJIT_TPLARG_VALUE:
            return h->read_val(tw->home_ctx, be, a->index);
        case _PyJIT_TPLARG_CONST:
            return _PyMethodJit_BeConst(
                be, rep == _PyJIT_REP_NONE ? _PyJIT_REP_I64 : rep,
                tw->consts[a->index]);
        case _PyJIT_TPLARG_IMM:
            return _PyMethodJit_BeConst(
                be, rep == _PyJIT_REP_NONE ? _PyJIT_REP_I64 : rep,
                (int64_t)tw->opd[a->index]);
        case _PyJIT_TPLARG_THREAD:
            return _PyMethodJit_BeThread(be);
        case _PyJIT_TPLARG_FRAME:
            return h->frame_ref(tw->home_ctx, be);
        case _PyJIT_TPLARG_NULL:
            return _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
        case _PyJIT_TPLARG_NAME:
            return h->read_name(tw->home_ctx, be, tw->opd[a->index]);
        case _PyJIT_TPLARG_TARGET:
            if (h->is_vframe) break;
            return _PyMethodJit_BeConst(
                be, _PyJIT_REP_PTR,
                (int64_t)(uintptr_t)&tw->words[tw->opd[a->index]]);
        case _PyJIT_TPLARG_FB:
            if (h->is_vframe) break;
            return _PyMethodJit_BeConst(
                be, _PyJIT_REP_PTR,
                (int64_t)(uintptr_t)h->fb_entry(tw->home_ctx));
        case _PyJIT_TPLARG_SITE:
            if (h->is_vframe) break;
            return _PyMethodJit_BeConst(
                be, _PyJIT_REP_PTR,
                (int64_t)(uintptr_t)&tw->words[tw->w]);
        case _PyJIT_TPLARG_NEXT:
            if (h->is_vframe) break;
            return _PyMethodJit_BeConst(
                be, _PyJIT_REP_PTR,
                (int64_t)(uintptr_t)&tw->words[tw->w + tw->wlen]);
        case _PyJIT_TPLARG_HOME:
            if (h->home_addr == NULL) break;
            return h->home_addr(tw->home_ctx, be, (int)tw->opd[a->index]);
    }
    tw->m->failed = 1;
    return _PyJIT_NO_REF;
}

static inline _PyJitRef
wc_arg_ref(WordCtx *wc, MJBlockEmit *be, const _PyJitTplArg *a, uint8_t rep)
{
    MJTplWalk tw = wc_walk(wc);
    return _PyMethodJit_TplArgRef(&tw, be, a, rep);
}

static _PyJitRef
be_new_slot(MJBlockEmit *be, uint16_t size)
{
    _PyJitIns ins = {
        .op = _PyJIT_OP_core_Slot,
        .rep = _PyJIT_REP_PTR,
        .nargs = 0,
        .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP,
        .imm = size,
    };
    return _PyMethodJit_BeEmit(be, &ins, NULL);
}

/* Lazily spill any recipes created in be->bid to tpl_slots before leaving
 * the block via an intra-template edge, guard, terminator, or split. */
static void
wc_flush_recipes(WordCtx *wc, MJBlockEmit *be)
{
    for (int r = 0; r < wc->nrecipes; r++) {
        MJRecipe *rec = &wc->recipes[r];
        if (rec->flushed || rec->cur_bid != be->bid) {
            continue;
        }
        for (int i = 0; i < rec->n; i++) {
            int16_t slot = alloc_tpl_slot(wc);
            _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)slot), rec->cur_ref[i]);
            rec->tpl_slot[i] = slot;
        }
        rec->flushed = 1;
    }
}

/* Pit-of-success block terminator and split helpers: every helper flushes
 * live compile-time recipes automatically before closing or splitting a block. */
static void
wc_term_jump(WordCtx *wc, MJBlockEmit *be, int32_t target_bid)
{
    wc_flush_recipes(wc, be);
    assert(_PyMethodCfg_TermKind(be->m, jit_block_id(be->bid)) == MJ_TERM_NONE);
    _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(target_bid));
}

/* Jump out of the current Python word (EXIT 0/1): word-local recipes are dead
 * across word boundaries and must not be flushed to tpl_slots. */
static void
wc_term_word_exit(MJBlockEmit *be, int32_t target_bid)
{
    assert(_PyMethodCfg_TermKind(be->m, jit_block_id(be->bid)) == MJ_TERM_NONE);
    _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(target_bid));
}

static void
wc_term_branch(WordCtx *wc, MJBlockEmit *be, _PyJitRef cond,
               int32_t t_bid, int32_t f_bid)
{
    wc_flush_recipes(wc, be);
    assert(_PyMethodCfg_TermKind(be->m, jit_block_id(be->bid)) == MJ_TERM_NONE);
    _PyMethodCfg_SetBranch(be->m, jit_block_id(be->bid), cond,
                           jit_block_id(t_bid), jit_block_id(f_bid));
}

static void
wc_term_cases(WordCtx *wc, MJBlockEmit *be, uint16_t call_op,
              const _PyJitRef *args, int nargs, int ncases, int drain_after,
              _PyJitRef out_slot, const int32_t *succ,
              const int16_t *pslot, const int16_t *sslot)
{
    wc_flush_recipes(wc, be);
    assert(_PyMethodCfg_TermKind(be->m, jit_block_id(be->bid)) == MJ_TERM_NONE);
    if (call_op == _PyJIT_OP_frame_EndPoll) {
        wc->has_end_poll = 1;
    }
    if (drain_after) {
        wc->has_drain_cases = 1;
    }
    _PyMethodCfg_SetCases(be->m, jit_block_id(be->bid), call_op, args,
                          (uint8_t)nargs, out_slot, (uint8_t)ncases,
                          (uint8_t)drain_after, succ, pslot, sslot);
}

static int32_t
wc_split_block(WordCtx *wc, MJBlockEmit *be)
{
    wc_flush_recipes(wc, be);
    return _PyMethodCfg_AddBlock(
        wc->m, -1, (uint8_t)_PyMethodCfg_IsCold(be->m, jit_block_id(be->bid))).v;
}

static void
wc_continue_in_block(WordCtx *wc, MJBlockEmit *be, int32_t cont_bid)
{
    MJEbbState *ebb = be->ebb;
    MJFramePhase phase = be->frame_phase;
    assert(ebb == NULL || ebb->baked_cold_bid < 0);
    _PyMethodJit_BeInit(be, wc->m, cont_bid, wc->w, phase, ebb);
    if (ebb != NULL) {
        ebb->had_effect = 1;
    }
    for (int v = 0; v < wc->tpl->nvalues; v++) {
        wc->cur_val[v] = _PyJIT_NO_REF;
    }
}

static inline int
be_emit_push_head_stats(WordCtx *wc, MJBlockEmit *be)
{
#ifdef Py_STATS
    /* Increment tstate->pystats->call_stats.frames_pushed when pystats != NULL. */
    _PyJitRef tstate = _PyMethodJit_BeThread(be);
    _PyJitRef ps = _PyMethodJit_BeLoadAtOff(
        be, tstate, (int64_t)offsetof(PyThreadState, pystats), _PyJIT_REP_PTR);
    _PyJitRef zero = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0);
    _PyJitRef has_stats = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, ps, zero);
    int32_t inc_bid = _PyMethodCfg_AddBlock(
        wc->m, -1, (uint8_t)_PyMethodCfg_IsCold(be->m, jit_block_id(be->bid))).v;
    int32_t cont_bid = wc_split_block(wc, be);
    if (inc_bid < 0 || cont_bid < 0) {
        return -1;
    }
    wc_term_branch(wc, be, has_stats, inc_bid, cont_bid);
    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, wc->m, inc_bid, wc->w, be->frame_phase, NULL);
    _PyJitRef its = _PyMethodJit_BeThread(&ibe);
    _PyJitRef ips = _PyMethodJit_BeLoadAtOff(
        &ibe, its, (int64_t)offsetof(PyThreadState, pystats), _PyJIT_REP_PTR);
    int64_t off = (int64_t)offsetof(PyStats, call_stats.frames_pushed);
    _PyJitRef cur = _PyMethodJit_BeLoadAtOff(&ibe, ips, off, _PyJIT_REP_I64);
    _PyJitRef next = _PyMethodJit_BeEmitBinop(
        &ibe, _PyJIT_OP_arith_Add, _PyJIT_REP_I64,
        cur, _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreAtOff(&ibe, ips, off, next);
    wc_term_jump(wc, &ibe, cont_bid);
    wc_continue_in_block(wc, be, cont_bid);
    return wc->m->failed ? -1 : 0;
#else
    (void)wc;
    (void)be;
    return 0;
#endif
}

_PyJitRef
_PyMethodJit_TplStructArg(MJTplWalk *tw, MJBlockEmit *be,
                          const _PyJitTplArg *a, uint16_t size)
{
    if (a->kind == _PyJIT_TPLARG_VALUE && tw->val_recipe[a->index] >= 0) {
        const MJRecipe *recs = (const MJRecipe *)tw->recipes;
        const MJRecipe *rec = &recs[tw->val_recipe[a->index]];
        _PyJitRef slot = be_new_slot(be, size);
        for (int i = 0; i < rec->n; i++) {
            const _PyJitFieldInfo *f = &_PyJit_Fields[rec->field[i]];
            _PyJitRef v;
            if (!rec->flushed && rec->cur_bid == be->bid) {
                v = rec->cur_ref[i];
            }
            else if (rec->flushed && rec->tpl_slot[i] >= 0) {
                v = _PyMethodJit_BeLoadTpl(
                    be, jit_tpl_slot((uint16_t)rec->tpl_slot[i]), rec->rep[i]);
            }
            else {
                /* Unreachable dead block after dynamic core.Const branch fold:
                 * recipe was never flushed from rec->cur_bid. */
                v = _PyMethodJit_BeConst(be, rec->rep[i], 0);
            }
            if (f->rep == _PyJIT_REP_WORD && f->shape == _PyJIT_SHAPE_SCALAR &&
                rec->rep[i] == _PyJIT_REP_PTR) {
                /* Guarded field holds address of fb word -> load dynamically */
                v = _PyMethodJit_BeLoadAtOff(be, v, 0, _PyJIT_REP_WORD);
            }
            _PyMethodJit_BeInitField(be, slot, jit_field_from_raw((uint16_t)(rec->field[i])), -1, v);
        }
        return slot;
    }
    return _PyMethodJit_TplArgRef(tw, be, a, _PyJIT_REP_PTR);
}

int
_PyMethodJit_TplBuildOpArgs(MJTplWalk *tw, MJBlockEmit *be,
                            const _PyJitTplOp *op,
                            _PyJitRef *args, int64_t *imm, _PyJitRef *out_slot)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
    int n = 0;
    *imm = 0;
    if (out_slot != NULL) {
        *out_slot = _PyJIT_NO_REF;
    }
    for (int i = 0; i < op->nargs; i++) {
        const _PyJitTplArg *a = TPL_ARG(tw->tpl, op, i);
        if (_PyJitOp_IsFieldOp(op->op) && i == 1) {
            if (a->kind == _PyJIT_TPLARG_NOINDEX) {
                *imm = -1;
                continue;
            }
            if (a->kind == _PyJIT_TPLARG_CONST) {
                *imm = tw->consts[a->index];
                continue;
            }
            if (a->kind == _PyJIT_TPLARG_IMM) {
                *imm = (int64_t)tw->opd[a->index];
                continue;
            }
            args[n++] = _PyMethodJit_TplArgRef(tw, be, a, _PyJIT_REP_SIZE);
            continue;
        }
        int j = _PyJitOp_IsFieldOp(op->op) && i > 1 ? i - 1 : i;
        uint8_t rep = j < info->nargs ? info->args[j] : _PyJIT_REP_I64;
        if (_PyJitOp_IsFieldOp(op->op) && i == 2) {
            rep = _PyJit_Fields[op->aux].rep;
            if (_PyJit_Fields[op->aux].owned && rep == _PyJIT_REP_PTR &&
                a->kind == _PyJIT_TPLARG_VALUE &&
                _PyJIT_TPLV_REP(TPL_VALUE(tw->tpl, a->index)) == _PyJIT_REP_WORD) {
                rep = _PyJIT_REP_WORD;
            }
        }
        if (!_PyJitOp_IsFieldOp(op->op) && ((info->structs >> j) & 1)) {
            args[n++] = _PyMethodJit_TplStructArg(tw, be, a, info->struct_size);
            continue;
        }
        args[n++] = _PyMethodJit_TplArgRef(tw, be, a, rep);
    }
    if (out_slot != NULL && !_PyJitOp_IsFieldOp(op->op) && info->out_size) {
        *out_slot = be_new_slot(be, info->out_size);
        args[n++] = *out_slot;
    }
    return tw->m->failed ? -1 : n;
}

static inline int
wc_op_args(WordCtx *wc, MJBlockEmit *be, const _PyJitTplOp *op,
           _PyJitRef *args, int64_t *imm, _PyJitRef *out_slot)
{
    MJTplWalk tw = wc_walk(wc);
    return _PyMethodJit_TplBuildOpArgs(&tw, be, op, args, imm, out_slot);
}

int
_PyMethodJit_NeedsIpBeforeCall(int op)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (info->pure) {
        return 0;
    }
    /* Calls that can reenter Python, poll, switch frames, retire a frame with
     * a live PyFrameObject, or inspect the caller's frame window require
     * frame->instr_ptr published beforehand. */
    if (op == _PyJIT_OP_own_RetireFrame) {
        return 1;
    }
    if (_PyJitOp_MayTouchFrame(info)) {
        return 1;
    }
    if ((info->effects & (_PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_polls |
                          _PyJIT_EFFECT_switches_frame)) != 0) {
        return 1;
    }
    return 0;
}

/* Pure C-allocator calls also need frame->instr_ptr published so tracemalloc
 * records the allocating line, but cases ops that inline a fast path publish
 * instr_ptr only on their cold fallback or if inlining declines them. */
static inline int
mj_op_needs_ip_for_alloc(int op)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    return !info->pure && (info->effects & _PyJIT_EFFECT_allocates) != 0;
}

/* Bind edge arguments (and optional payload ref) directly into tw->cur_val[]
 * for an inlined target template block without leaving the current MJBlock. */
void
_PyMethodJit_TplBindEdge(MJTplWalk *tw, MJBlockEmit *be,
                         int edge_idx, _PyJitRef payload_ref)
{
    const _PyJitTpl *t = tw->tpl;
    const _PyJitTplEdge *e = TPL_EDGE(t, edge_idx);
    const _PyJitTplBlock *tb = TPL_BLOCK(t, e->block);
    int npayload = tb->nparams - e->nargs;

    _PyJitRef vals[_PyJIT_TPL_MAX_VALUES];
    int8_t rec[_PyJIT_TPL_MAX_VALUES];
    for (int i = 0; i < e->nargs; i++) {
        uint16_t pv = TPL_PARAM(t, tb, npayload + i);
        const _PyJitTplArg *ea = TPL_EDGE_ARG(t, e, i);
        if (ea->kind == _PyJIT_TPLARG_VALUE && tw->val_recipe[ea->index] >= 0) {
            rec[i] = tw->val_recipe[ea->index];
            vals[i] = _PyJIT_NO_REF;
        }
        else {
            rec[i] = -1;
            vals[i] = _PyMethodJit_TplArgRef(tw, be, ea, tw->val_rep[pv]);
        }
    }
    if (npayload >= 1 && payload_ref != _PyJIT_NO_REF) {
        uint16_t pv0 = TPL_PARAM(t, tb, 0);
        tw->home->def_val(tw->home_ctx, be, pv0, payload_ref);
    }
    for (int i = 0; i < e->nargs; i++) {
        uint16_t pv = TPL_PARAM(t, tb, npayload + i);
        if (rec[i] >= 0) {
            tw->val_recipe[pv] = rec[i];
            tw->cur_val[pv] = _PyJIT_NO_REF;
        }
        else {
            tw->home->def_val(tw->home_ctx, be, pv, vals[i]);
        }
    }
}

static inline void
wc_bind_inline_edge(WordCtx *wc, MJBlockEmit *be, int edge_idx, _PyJitRef payload_ref)
{
    MJTplWalk tw = wc_walk(wc);
    _PyMethodJit_TplBindEdge(&tw, be, edge_idx, payload_ref);
}

/* Resolve a template edge to a target MJBlock id, automatically flushing any
 * recipes live in cur_be before leaving to a standalone template block and
 * creating a small edge-move adapter block when e->nargs > 0.
 * If inline_moves is non-zero and e->nargs > 0, emits the edge moves directly
 * into cur_be (used for GOTO). */
static int32_t
wc_resolve_edge(WordCtx *wc, MJBlockEmit *cur_be, int inline_moves, int edge_idx,
                int16_t *out_payload_slot, int16_t *out_second_slot)
{
    const _PyJitTpl *t = wc->tpl;
    const _PyJitTplEdge *e = TPL_EDGE(t, edge_idx);
    if (out_payload_slot != NULL) {
        *out_payload_slot = -1;
    }
    if (out_second_slot != NULL) {
        *out_second_slot = -1;
    }
    if (e->block == _PyJIT_TPL_NO_BLOCK || wc->tb_pure_miss[e->block]) {
        /* Cold generic miss fallback: fb.Tick -> due must exit to raw _PyEval_JitMiss
         * (not back to itself and not to _PyEval_JitInterpret which would re-run the
         * specialized arm). */
        if (wc->raw_miss_bid >= 0) {
            return wc->raw_miss_bid;
        }
        /* Generic arms (ncands > 0) use a NO_BLOCK edge for fb.Tick -> due
         * (specialization warmup), NOT a specialization guard miss. */
        if (wc->tpl->ncands > 0) {
            return _PyMethodCfg_GetInterpretBlock(wc->m, wc->w).v;
        }
        return _PyMethodCfg_GetMissBlock(wc->m, wc->w).v;
    }
    if (cur_be != NULL) {
        wc_flush_recipes(wc, cur_be);
    }
    const _PyJitTplBlock *tb = TPL_BLOCK(t, e->block);
    int npayload = tb->nparams - e->nargs;
    if (out_payload_slot != NULL && npayload >= 1) {
        *out_payload_slot = wc->val_slot[TPL_PARAM(t, tb, 0)];
    }
    if (out_second_slot != NULL && npayload >= 2) {
        *out_second_slot = wc->val_slot[TPL_PARAM(t, tb, 1)];
    }
    int32_t target_bid = wc->tb_block[e->block];
    if (e->nargs == 0) {
        return target_bid;
    }
    /* Check if any edge arg actually needs a tpl_slot store (skip creating an
     * empty adapter block when all args are recipes, constants, or dead). */
    int need_stores = 0;
    for (int i = 0; i < e->nargs; i++) {
        uint16_t pv = TPL_PARAM(t, tb, npayload + i);
        const _PyJitTplArg *ea = TPL_EDGE_ARG(t, e, i);
        if (ea->kind == _PyJIT_TPLARG_VALUE && wc->val_recipe[ea->index] >= 0) {
            wc->val_recipe[pv] = wc->val_recipe[ea->index];
        }
        else if (wc->val_slot[pv] >= 0) {
            need_stores = 1;
        }
    }
    if (!need_stores) {
        return target_bid;
    }
    MJBlockEmit adapter;
    MJBlockEmit *dst_be = inline_moves ? cur_be : NULL;
    int32_t adapter_bid = -1;
    if (dst_be == NULL) {
        adapter_bid = _PyMethodCfg_AddBlock(
            wc->m, -1,
            wc->force_cold || e->freq == 2 || wc->tb_cold[e->block]).v;
        if (adapter_bid < 0) {
            return -1;
        }
        _PyMethodJit_BeInit(&adapter, wc->m, adapter_bid, wc->w,
                            wc->tb_retired[e->block] ? MJ_FRAME_RETIRED
                            : (wc->tb_ip_published[e->block] ? MJ_FRAME_IP_PUBLISHED : MJ_FRAME_LIVE),
                            NULL);
        /* In an adapter block, template values must be read from tpl_slots */
        dst_be = &adapter;
    }
    /* Evaluate all edge args before storing to avoid clobbering cycles */
    _PyJitRef vals[_PyJIT_TPL_MAX_VALUES];
    int16_t dst_slots[_PyJIT_TPL_MAX_VALUES];
    for (int i = 0; i < e->nargs; i++) {
        uint16_t pv = TPL_PARAM(t, tb, npayload + i);
        const _PyJitTplArg *ea = TPL_EDGE_ARG(t, e, i);
        if (ea->kind == _PyJIT_TPLARG_VALUE && wc->val_recipe[ea->index] >= 0) {
            vals[i] = _PyJIT_NO_REF;
            dst_slots[i] = -1;
            continue;
        }
        if (wc->val_slot[pv] < 0) {
            vals[i] = _PyJIT_NO_REF;
            dst_slots[i] = -1;
            continue;
        }
        if (dst_be == &adapter && ea->kind == _PyJIT_TPLARG_VALUE) {
            if (wc->val_cstate[ea->index] == 1) {
                vals[i] = _PyMethodJit_BeConst(dst_be, wc->val_rep[ea->index],
                                               wc->val_cval[ea->index]);
            }
            else {
                vals[i] = _PyMethodJit_BeLoadTpl(dst_be, jit_tpl_slot((uint16_t)wc->val_slot[ea->index]),
                                      wc->val_rep[ea->index]);
            }
        }
        else {
            vals[i] = wc_arg_ref(wc, dst_be, ea, wc->val_rep[pv]);
        }
        dst_slots[i] = wc->val_slot[pv];
    }
    for (int i = 0; i < e->nargs; i++) {
        if (dst_slots[i] >= 0) {
            _PyMethodJit_BeStoreTpl(dst_be, jit_tpl_slot((uint16_t)dst_slots[i]), vals[i]);
        }
    }
    if (adapter_bid >= 0) {
        _PyMethodCfg_SetJump(wc->m, jit_block_id(adapter_bid),
                             jit_block_id(target_bid));
        return adapter_bid;
    }
    return target_bid;
}

/* Return the Call feedback entry when Call.Exact / Call.BoundExact has a valid
 * monomorphic function version and executing copy that can be baked safely
 * behind its func_version guard. */
static const _PyFbCall *
wc_baked_exact_call(const WordCtx *wc)
{
    if (wc->force_cold) {
        return NULL;
    }
    int h = wc->m->winfo[wc->w].handler;
    if (h != ROP_HANDLER_Call_Exact && h != ROP_HANDLER_Call_BoundExact) {
        return NULL;
    }
    const _PyFbHeader *fh = word_fb_entry(wc);
    if (fh == NULL || fh->kind != FB_CALL) {
        return NULL;
    }
    const _PyFbCall *cfb = (const _PyFbCall *)fh;
    if (!_PyFunction_IsVersionValid(cfb->func_version) ||
        cfb->callee.exec == NULL) {
        return NULL;
    }
    const _PyCodeExec *resolved = _PyMethodPlan_ResolveCallExec(wc->m->words, wc->w);
    if (resolved == NULL || resolved != cfb->callee.exec) {
        return NULL;
    }
    return cfb;
}

/* Elide own.Dup(fn) on synchronous Call.Exact / Call.BoundExact pushes when
 * fn lives in a caller local slot (IR_F_LOCAL_B), marking child->flags with
 * _PyFRAME_F_BORROWED_FUNC so neither push nor retire touches f_funcobj's
 * refcount.  Soundness is preserved by promoting active borrowed frames on
 * any frame escape, cold transition, or caller locals-proxy write. */
static inline int
wc_try_borrow_push_func(WordCtx *wc, MJBlockEmit *be, _PyJitRef child)
{
#if !defined(Py_GIL_DISABLED) && !defined(WORDS_BIGENDIAN)
    int h = wc->m->winfo[wc->w].handler;
    if (wc->force_cold || wc->raw_miss_bid >= 0 ||
        _PyMethodCfg_IsCold(be->m, jit_block_id(be->bid)) ||
        (h != ROP_HANDLER_Call_Exact && h != ROP_HANDLER_Call_BoundExact) ||
        (wc->m->words[wc->w] & IR_F_LOCAL_B) == 0) {
        return 0;
    }
    JitBlockId bid = jit_block_id(be->bid);
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, bid));
    int32_t init_k = -1;
    _PyJitRef dup_ref = _PyJIT_NO_REF;
    for (uint32_t k = sp.n; k > 0; k--) {
        const _PyJitIns *ins = &sp.ins[k - 1];
        if (ins->op == _PyJIT_OP_frame_InitHdr &&
            ins->field == _PyJIT_FIELD_Frame_funcobj && ins->nargs == 2) {
            const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
            if (a[0] == child) {
                init_k = (int32_t)(k - 1);
                dup_ref = a[1];
            }
            break;
        }
    }
    if (init_k < 0 || dup_ref >= (uint32_t)init_k ||
        sp.ins[dup_ref].op != _PyJIT_OP_own_Dup || sp.ins[dup_ref].nargs != 1) {
        return 0;
    }
    for (uint32_t k = (uint32_t)dup_ref + 1; k < sp.n; k++) {
        if ((int32_t)k == init_k) {
            continue;
        }
        const _PyJitIns *ki = &sp.ins[k];
        const _PyJitRef *ka = _PyJitSpan_Operands(sp, ki);
        for (int ai = 0; ai < ki->nargs; ai++) {
            if (ka[ai] == dup_ref) {
                return 0;
            }
        }
    }
    _PyJitRef dup_src = _PyJitSpan_Operands(sp, &sp.ins[dup_ref])[0];
    JitRewriter *rw = _PyMethodCfg_BeginRewrite(be->m, bid, JIT_RW_EDIT);
    if (rw == NULL) {
        be->m->failed = 1;
        return 0;
    }
    _PyJitRw_Replace(rw, dup_ref, dup_src);
    _PyJitRw_Erase(rw, dup_ref);
    if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
        be->m->failed = 1;
        return 0;
    }
    return 1;
#else
    (void)wc;
    (void)be;
    (void)child;
    return 0;
#endif
}

/* Inline frame.PushHead(child, ce) (_PyRop_PushHead -> _PyFrame_InitPushHead):
 * fixed-offset stores into child, avoiding a C call on every exact call.
 * When func_version is baked, code and words are compile-time constants;
 * otherwise words is computed as exec + sizeof(_PyCodeExec) without a load.
 * Also collapses adjacent depth(4B) + return_slot(2B=0) + owner(1B=0) +
 * flags(1B=0) into one 64-bit store at offsetof(depth). */
static int
wc_expand_push_head(WordCtx *wc, MJBlockEmit *be, _PyJitRef child, _PyJitRef ce)
{
    static_assert(offsetof(_PyInterpreterFrame, flags) ==
                  offsetof(_PyInterpreterFrame, owner) + 1,
                  "PushHead inline requires flags immediately after owner");
    int borrow_fn = wc_try_borrow_push_func(wc, be, child);
    _PyJitRef code;
    _PyJitRef words;
    const _PyFbCall *baked = wc_baked_exact_call(wc);
    if (baked != NULL) {
        const _PyCodeExec *ex = baked->callee.exec;
        code = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)ex->code);
        words = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)ex->words);
    }
    else {
        _PyJitRef exec = _PyMethodJit_BeLoadAtOff(
            be, ce, (int64_t)offsetof(_PyFbCallee, exec), _PyJIT_REP_PTR);
        code = _PyMethodJit_BeLoadAtOff(
            be, exec, (int64_t)offsetof(_PyCodeExec, code), _PyJIT_REP_PTR);
        words = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, exec,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)sizeof(_PyCodeExec)));
    }
    _PyMethodJit_BeInitField(be, child, JIT_FIELD(Frame_executable), -1, code);
    _PyMethodJit_BeInitField(be, child, JIT_FIELD(Frame_instr_ptr), -1, words);
    _PyMethodJit_BeStoreAtOff(be, child, (int64_t)offsetof(_PyInterpreterFrame, ir_words), words);
    int collapsed_owner = 0;
#if !defined(Py_GIL_DISABLED) && !defined(WORDS_BIGENDIAN)
    static_assert(offsetof(_PyInterpreterFrame, depth) == 56,
                  "PushHead store collapse requires depth at offset 56");
    static_assert(sizeof(((_PyInterpreterFrame *)0)->depth) == 4,
                  "PushHead store collapse requires 4-byte depth");
    static_assert(offsetof(_PyInterpreterFrame, return_slot) == 60,
                  "PushHead store collapse requires return_slot at offset 60");
    static_assert(offsetof(_PyInterpreterFrame, owner) == 62,
                  "PushHead store collapse requires owner at offset 62");
    static_assert(offsetof(_PyInterpreterFrame, flags) == 63,
                  "PushHead store collapse requires flags at offset 63");
    static_assert(FRAME_OWNED_BY_THREAD == 0,
                  "PushHead store collapse requires FRAME_OWNED_BY_THREAD == 0");
    /* Upgrade the preceding Frame.depth 32-bit InitField on child to a 64-bit
     * store of the non-negative I64 (parent->depth + 1), zeroing return_slot,
     * owner (= FRAME_OWNED_BY_THREAD), and flags in the same store. */
    JitBlockId bid = jit_block_id(be->bid);
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, bid));
    for (uint32_t k = sp.n; k > 0; k--) {
        const _PyJitIns *ins = &sp.ins[k - 1];
        if (ins->op == _PyJIT_OP_frame_InitHdr &&
            ins->field == _PyJIT_FIELD_Frame_depth && ins->nargs == 2) {
            const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
            if (a[0] == child && a[1] < sp.n &&
                sp.ins[a[1]].rep == _PyJIT_REP_I64) {
                _PyJitIns proto = *ins;
                proto.op = _PyJIT_OP_mem_Store64;
                proto.field = _PyJIT_FIELD_COUNT;
                proto.imm = (int64_t)offsetof(_PyInterpreterFrame, depth);
                _PyJitRef repl_args[2] = {a[0], a[1]};
                JitRewriter *rw = _PyMethodCfg_BeginRewrite(be->m, bid, JIT_RW_EDIT);
                if (rw != NULL) {
                    _PyJitRw_ReplaceIns(rw, k - 1, &proto, repl_args);
                    if (!(_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR)) {
                        collapsed_owner = 1;
                    }
                    else {
                        be->m->failed = 1;
                    }
                }
                else {
                    be->m->failed = 1;
                }
            }
            break;
        }
    }
    if (collapsed_owner && borrow_fn) {
        _PyMethodJit_BeInitField(
            be, child, JIT_FIELD(Frame_flags), -1,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_PyFRAME_F_BORROWED_FUNC));
    }
#endif
    if (!collapsed_owner) {
        /* owner = FRAME_OWNED_BY_THREAD (1B), flags (1B) in one 2-byte store. */
        uint16_t packed = (uint16_t)(uint8_t)FRAME_OWNED_BY_THREAD;
        if (borrow_fn) {
            packed |= (uint16_t)((uint16_t)_PyFRAME_F_BORROWED_FUNC << 8);
        }
        _PyJitRef p_args[2] = {child, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)packed)};
        (void)_PyMethodJit_BeEmitOp(be, _PyJIT_OP_mem_Store16, _PyJIT_REP_NONE, 0,
                                    (int64_t)offsetof(_PyInterpreterFrame, owner), p_args, 2);
    }
    if (be_emit_push_head_stats(wc, be) < 0) {
        return -1;
    }
    wc->had_effect = 1;
    return wc->m->failed ? -1 : 0;
}

/* When returning a local slot directly (d_arg1 == own.Dup(LoadHome(s))),
 * move the local's owned ref directly into *d_arg1_io instead of INCREF+DECREF:
 * marks skip_slot[s] = 1 and returns s (or -1 if not movable). */
static int
wc_try_move_return_local(MJBlockEmit *be, int64_t c_nlocals,
                         uint8_t *skip_slot, _PyJitRef *d_arg1_io)
{
    _PyJitRef d_arg1 = *d_arg1_io;
    JitBlockId bid = jit_block_id(be->bid);
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, bid));
    if (d_arg1 >= sp.n || sp.ins[d_arg1].op != _PyJIT_OP_own_Dup ||
        sp.ins[d_arg1].nargs != 1) {
        return -1;
    }
    _PyJitRef src = _PyJitSpan_Operands(sp, &sp.ins[d_arg1])[0];
    if (src >= d_arg1 || sp.ins[src].op != _PyJIT_OP_frame_LoadSlot ||
        sp.ins[src].nargs != 1 ||
        _PyJitSpan_Operands(sp, &sp.ins[src])[0] != be->frame ||
        sp.ins[src].imm < 0 || sp.ins[src].imm >= c_nlocals ||
        skip_slot[sp.ins[src].imm]) {
        return -1;
    }
    int rslot = (int)sp.ins[src].imm;
    for (uint32_t k = (uint32_t)src + 1; k < sp.n; k++) {
        const _PyJitIns *ki = &sp.ins[k];
        const _PyJitRef *ka = _PyJitSpan_Operands(sp, ki);
        if (k > (uint32_t)d_arg1) {
            if (ki->snap != _PyJIT_NO_SNAP) {
                return -1;
            }
            for (int ai = 0; ai < ki->nargs; ai++) {
                if (ka[ai] == d_arg1) {
                    return -1;
                }
            }
        }
        if (ki->op == _PyJIT_OP_frame_WriteSlot &&
            (ki->imm < 0 || ki->imm == rslot)) {
            return -1;
        }
        if (ki->op == _PyJIT_OP_own_Close ||
            _PyJitOp_IsRawMem(ki->op) ||
            (_PyJit_Ops[ki->op].effects &
             (_PyJIT_EFFECT_runs_python | _PyJIT_EFFECT_releases |
              _PyJIT_EFFECT_polls | _PyJIT_EFFECT_switches_frame)) != 0) {
            return -1;
        }
    }
    JitRewriter *rw = _PyMethodCfg_BeginRewrite(be->m, bid, JIT_RW_EDIT);
    if (rw == NULL) {
        be->m->failed = 1;
        return -1;
    }
    _PyJitRw_Erase(rw, d_arg1);
    if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
        be->m->failed = 1;
        return -1;
    }
    skip_slot[rslot] = 1;
    *d_arg1_io = src;
    return rslot;
}

/* Finish an inline frame retirement after locals are closed: skip f_funcobj
 * load/decref when _PyFRAME_F_BORROWED_FUNC is set (guarding straight to
 * pop_bid), while keeping the owned-funcobj path inline in the current block
 * with zero extra jumps, then pop datastack_top and jump to exit_bid. */
static int
mj_emit_retire_funcobj_and_pop(MJMethod *m, MJBlockEmit *be, uint32_t py_word,
                               _PyJitRef dying_ref, int32_t exit_bid)
{
    static_assert(_Py_IMMORTAL_MINIMUM_REFCNT == (1ULL << 31),
                  "immortal refcnt check assumes bit 31 in ob_refcnt");
    int32_t pop_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (pop_bid < 0) {
        return -1;
    }
    _PyJitRef fbyte = _PyMethodJit_BeLoadFieldCached(
        be, dying_ref, JIT_FIELD(Frame_flags), _PyJIT_REP_I64, -1);
    _PyJitRef bbit = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, fbyte,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_PyFRAME_F_BORROWED_FUNC));
    _PyJitRef not_borrowed = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, bbit,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(be, not_borrowed, pop_bid) < 0) {
        return -1;
    }
    _PyJitRef funcobj = _PyMethodJit_BeLoadAtOff(
        be, dying_ref, (int64_t)offsetof(_PyInterpreterFrame, f_funcobj),
        _PyJIT_REP_WORD);
    _PyJitRef funcobj_ptr = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, funcobj);
    _PyJitRef rc32 = _PyMethodJit_BeLoadU32At(
        be, funcobj_ptr, (int64_t)offsetof(PyObject, ob_refcnt));
    _PyJitRef imm_bit = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, rc32,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                             (int64_t)_Py_IMMORTAL_MINIMUM_REFCNT));
    _PyJitRef is_mortal = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, imm_bit,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(be, is_mortal, pop_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeCloseEx(be, funcobj, 1);
    assert(_PyMethodCfg_TermKind(be->m, jit_block_id(be->bid)) == MJ_TERM_NONE);
    _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(pop_bid));

    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, pop_bid, py_word, MJ_FRAME_RETIRED, NULL);
    _PyMethodJit_BeInitField(&pbe, _PyMethodJit_BeThread(&pbe),
                             JIT_FIELD(Thread_datastack_top), -1,
                             _PyMethodJit_BeFrame(&pbe));
    _PyMethodCfg_SetJump(m, jit_block_id(pbe.bid), jit_block_id(exit_bid));
    return m->failed ? -1 : 0;
}

static int
mj_emit_retire_drain_guard(MJMethod *m, MJBlockEmit *be, uint32_t py_w,
                           _PyJitRef tstate_ref, int discard,
                           int moved0, int moved1, int rem_hwm,
                           int64_t rem_nconst_adj, int32_t deliver_bid)
{
    int32_t cold_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (cold_bid < 0) {
        return -1;
    }
    (void)tstate_ref;
    if (_PyMethodJit_BeEmitDrainFence(be, cold_bid, 0) < 0) {
        return -1;
    }
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, cold_bid, py_w, MJ_FRAME_RETIRED, NULL);
    _PyJitRef c_ts = _PyMethodJit_BeThread(&cbe);
    (void)_PyMethodJit_BeEmitOp(&cbe, _PyJIT_OP_frame_DrainFinalizers,
                                _PyJIT_REP_NONE, 0, 0, &c_ts, 1);
    _PyJitRef cz = _PyMethodJit_BeConst(&cbe, _PyJIT_REP_WORD, 0);
    _PyMethodJit_BeStoreHome(&cbe, discard, cz);
    if (moved0 >= 0 && moved0 < rem_hwm) {
        _PyMethodJit_BeStoreHome(&cbe, moved0, cz);
    }
    if (moved1 >= 0 && moved1 < rem_hwm) {
        _PyMethodJit_BeStoreHome(&cbe, moved1, cz);
    }
    _PyJitRef c_args[4] = {
        c_ts,
        _PyMethodJit_BeFrame(&cbe),
        _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, (int64_t)rem_hwm),
        _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, rem_nconst_adj),
    };
    _PyJitIns c_ins = {
        .op = _PyJIT_OP_own_RetireFixed, .rep = _PyJIT_REP_NONE,
        .nargs = 4, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
    };
    (void)_PyMethodJit_BeEmit(&cbe, &c_ins, c_args);
    _PyMethodCfg_SetJump(m, jit_block_id(cbe.bid), jit_block_id(deliver_bid));
    return m->failed ? -1 : 0;
}

static int
mj_block_emitted_close_may_dealloc(const MJMethod *m, JitBlockId bid, uint32_t k0)
{
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, bid));
    for (uint32_t k = k0; k < sp.n; k++) {
        if (sp.ins[k].op == _PyJIT_OP_own_Close &&
            _PyJitClose_MayInvokeDealloc(&sp.ins[k]))
        {
            return 1;
        }
    }
    return 0;
}

static int
wc_emit_inline_retire_closes(WordCtx *wc, MJBlockEmit *be,
                             _PyJitRef tstate_ref, int c_nlocals, int c_nconst,
                             int discard, int skip_discard, uint8_t disc_may_write,
                             int moved_ret_slot, int hwm, uint64_t may_write,
                             const uint8_t *skip_slot, int32_t deliver_bid)
{
    if (!skip_discard) {
        _PyJitRef dv = _PyMethodJit_BeLoadHome(be, discard);
        be_debug_clear_retiring_slot(be, discard);
        if (be->ebb == NULL ||
            !(_PyMethodJit_EbbFlags(be->ebb, dv) & MJ_FACT_UNCOUNTED))
        {
            JitBlockId bid = jit_block_id(be->bid);
            uint32_t k0 = _PyJitIR_NIns(_PyMethodCfg_BlockIR(be->m, bid));
            _PyMethodJit_BeCloseEx(be, dv, 1);
            if (mj_block_emitted_close_may_dealloc(be->m, bid, k0) &&
                mj_emit_retire_drain_guard(
                    wc->m, be, wc->w, tstate_ref, discard, moved_ret_slot, -1,
                    hwm, (int64_t)(c_nlocals + c_nconst - hwm), deliver_bid) < 0)
            {
                return -1;
            }
        }
    }
    else if (disc_may_write) {
        be_debug_clear_retiring_slot(be, discard);
    }
    be_debug_clear_retired_consts(be, c_nlocals, c_nconst,
                                  discard, skip_discard);
    for (int s = c_nlocals; s-- > 0; ) {
        if (skip_slot[s]) {
            if ((may_write & (1ULL << s)) != 0 && s != moved_ret_slot) {
                be_debug_clear_retiring_slot(be, s);
            }
            continue;
        }
        _PyJitRef lv = _PyMethodJit_BeLoadHome(be, s);
        be_debug_clear_retiring_slot(be, s);
        if (be->ebb == NULL ||
            !(_PyMethodJit_EbbFlags(be->ebb, lv) & MJ_FACT_UNCOUNTED))
        {
            JitBlockId bid = jit_block_id(be->bid);
            uint32_t k0 = _PyJitIR_NIns(_PyMethodCfg_BlockIR(be->m, bid));
            _PyMethodJit_BeCloseEx(be, lv, 1);
            if (mj_block_emitted_close_may_dealloc(be->m, bid, k0) &&
                mj_emit_retire_drain_guard(
                    wc->m, be, wc->w, tstate_ref, discard, moved_ret_slot, -1,
                    s, (int64_t)(c_nlocals + c_nconst - s), deliver_bid) < 0)
            {
                return -1;
            }
        }
    }
    return 0;
}

/* Inline own.RetireFixed when live locals <= 16 (const_first <= 64,
 * nconst <= 64), pruning provably-NULL slots via forward may-be-written
 * analysis plus intra-EBB uncounted facts:
 * guard non-chunk-head and mortal f_funcobj (else cold _PyRop_RetireFixed),
 * close discard + live counted locals + f_funcobj without draining finalizers
 * (Return.Empty's ^Deliver drains after frame.Deliver), then pop datastack_top.
 * Returns 1 if inlined (caller skips immediately-following GOTO ^Deliver),
 * 0 if not eligible, -1 on error. */
static int
wc_expand_retire_fixed(WordCtx *wc, MJBlockEmit *be, _PyJitRef *args,
                       const _PyJitTplOp *next_op)
{
    if (args[1] != be->frame || wc->m->exec == NULL ||
        wc->m->exec->const_first > 64 ||
        wc->m->exec->const_first + wc->m->exec->nconst + 1 != _PyCode_IRFixed(wc->m->code)) {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    if (sp.ins[args[2]].op != _PyJIT_OP_core_Const ||
        sp.ins[args[3]].op != _PyJIT_OP_core_Const) {
        return 0;
    }
    int64_t c_nlocals = sp.ins[args[2]].imm;
    int64_t c_nconst = sp.ins[args[3]].imm;
    if (c_nlocals != (int64_t)wc->m->exec->const_first ||
        c_nconst != (int64_t)wc->m->exec->nconst) {
        return 0;
    }

    /* Compute sound forward may-be-written mask and live high-water mark
     * BEFORE deciding whether to inline so even fallback _PyRop_RetireFixed
     * calls only scan slots [0, hwm). */
    uint64_t may_write = (c_nlocals == 64) ? ~0ULL :
                         (c_nlocals > 0 ? ((1ULL << c_nlocals) - 1) : 0ULL);
    uint8_t disc_may_write = 1;
    if (c_nlocals > 0 && _PyMethodPlan_EnsureLocalMayWrite(wc->m)) {
        may_write = wc->m->plan.local_may_write[wc->w];
        disc_may_write = wc->m->plan.discard_may_write[wc->w];
    }
    int hwm = 0;
    for (int s = 0; s < (int)c_nlocals; s++) {
        if (may_write & (1ULL << s)) {
            hwm = s + 1;
        }
    }

    int can_inline =
        !_PyMethodCfg_IsCold(be->m, jit_block_id(be->bid)) &&
        !(wc->m->tier == MJ_TIER_BASELINE && wc->m->exec->const_first > 6) &&
        wc->m->exec->nconst <= 128 &&
        next_op != NULL && next_op->code == _PyJIT_TPL_GOTO;
    const _PyJitTplEdge *ge = NULL;
    const _PyJitTplBlock *db = NULL;
    int deliver_bi = -1;
    int16_t p0 = -1, p1 = -1;
    if (can_inline) {
        /* Return.Empty: RetireFixed is immediately followed by
         * GOTO ^Deliver(%caller, %r) where ^Deliver is standalone. */
        ge = TPL_EDGE(wc->tpl, next_op->aux);
        deliver_bi = ge->block;
        if (deliver_bi < 0 || deliver_bi >= wc->tpl->nblocks ||
            wc->tb_block[deliver_bi] < 0 || ge->nargs != 2) {
            can_inline = 0;
        }
        else {
            db = TPL_BLOCK(wc->tpl, deliver_bi);
            if (db->nparams != 2) {
                can_inline = 0;
            }
            else {
                p0 = wc->val_slot[TPL_PARAM(wc->tpl, db, 0)];
                p1 = wc->val_slot[TPL_PARAM(wc->tpl, db, 1)];
                if (p0 < 0 || p1 < 0) {
                    can_inline = 0;
                }
            }
        }
    }

    uint8_t skip_slot[64] = {0};
    int nlive = 0;
    if (can_inline) {
        for (int s = 0; s < (int)c_nlocals; s++) {
            if ((may_write & (1ULL << s)) == 0 ||
                (be->ebb != NULL && s < (int)be->ebb->nslots_used &&
                 be->ebb->slot_val[s] != _PyJIT_NO_REF &&
                 (_PyMethodJit_EbbFlags(be->ebb, be->ebb->slot_val[s]) & MJ_FACT_UNCOUNTED))) {
                skip_slot[s] = 1;
            }
            else {
                nlive++;
            }
        }
        /* For loop-containing methods, Return.Empty outside loops runs once per
         * call; use the compact _PyRop_RetireFixed helper (with pruned hwm) when
         * > 1 local is live instead of inlining a burst of own.Close diamonds. */
        int max_inline_live =
            (wc->m->plan.nsites > 0 && !wc->m->winfo[wc->w].in_loop) ? 1 : 16;
        if (nlive > max_inline_live ||
            _PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) +
                (uint32_t)nlive + 6 >= MJ_MAX_BLOCK_GUARDS)
        {
            can_inline = 0;
        }
    }
    if (!can_inline) {
        if (hwm < (int)c_nlocals) {
            args[2] = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)hwm);
            args[3] = _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                           (int64_t)(c_nlocals + c_nconst - hwm));
        }
        return 0;
    }
    int discard = (int)(c_nlocals + c_nconst);
    int skip_discard = (!disc_may_write ||
                        (be->ebb != NULL && discard < (int)be->ebb->nslots_used &&
                         be->ebb->slot_val[discard] != _PyJIT_NO_REF &&
                         (_PyMethodJit_EbbFlags(be->ebb, be->ebb->slot_val[discard]) &
                          MJ_FACT_UNCOUNTED))) ? 1 : 0;

    int32_t deliver_bid = wc->tb_block[deliver_bi];
    _PyJitRef tstate_ref = args[0];
    _PyJitRef dying_ref = args[1];

    /* Pre-store ^Deliver's args (caller, retval) into its param tpl_slots
     * before the cold-retire guards so both cold and hot paths share them.
     * When returning a local slot directly (d_arg1 == own.Dup(LoadHome(s))),
     * move the local's owned ref directly into p1 instead of INCREF+DECREF:
     * skip closing slot s on the hot path and clear slot s before calling
     * _PyRop_RetireFixed on cold_bid. */
    _PyJitRef d_arg0 = wc_arg_ref(wc, be, TPL_EDGE_ARG(wc->tpl, ge, 0),
                                  wc->val_rep[TPL_PARAM(wc->tpl, db, 0)]);
    _PyJitRef d_arg1 = wc_arg_ref(wc, be, TPL_EDGE_ARG(wc->tpl, ge, 1),
                                  wc->val_rep[TPL_PARAM(wc->tpl, db, 1)]);
    int moved_ret_slot = wc_try_move_return_local(be, c_nlocals, skip_slot, &d_arg1);
    _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)p0), d_arg0);
    _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)p1), d_arg1);

    /* When this method has multiple ordinary Return.Empty sites sharing the
     * same ^Deliver block, keep each site's RetireFixed local closes in its
     * path-dominated block so passes/rc.c can elide path-specific uncounted
     * locals, while sharing one funcobj-close+pop -> ^Deliver tail across
     * all inline RetireFixed sites. */
    int use_shared_ret =
        wc->m->plan.enable_shared_ret_tails && !wc->force_cold &&
        wc->m->plan.shared_ret_deliver_bid_plus1 != 0 &&
        deliver_bid == wc->m->plan.shared_ret_deliver_bid_plus1 - 1;
    if (use_shared_ret && wc->m->plan.shared_ret_funcobj_bid_plus1 == 0) {
        int32_t fbid = _PyMethodCfg_AddBlock(wc->m, -1, 0).v;
        if (fbid < 0) {
            return -1;
        }
        MJBlockEmit fbe;
        _PyMethodJit_BeInit(&fbe, wc->m, fbid, wc->w, MJ_FRAME_RETIRED, NULL);
        if (mj_emit_retire_funcobj_and_pop(
                wc->m, &fbe, wc->w, _PyMethodJit_BeFrame(&fbe), deliver_bid) < 0)
        {
            return -1;
        }
        wc->m->plan.shared_ret_funcobj_bid_plus1 = fbid + 1;
    }

    int32_t cold_bid = _PyMethodCfg_AddBlock(wc->m, -1, 1).v;
    if (cold_bid < 0) {
        return -1;
    }

    /* Cold fallback: call _PyRop_RetireFixed -> ^Deliver */
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, wc->m, cold_bid, wc->w, be->frame_phase, NULL);
    if (moved_ret_slot >= 0) {
        _PyMethodJit_BeStoreHome(&cbe, moved_ret_slot,
                                 _PyMethodJit_BeConst(&cbe, _PyJIT_REP_WORD, 0));
    }
    _PyJitRef c_args[4] = {
        _PyMethodJit_BeThread(&cbe),
        _PyMethodJit_BeFrame(&cbe),
        _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, (int64_t)hwm),
        _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, (int64_t)(c_nlocals + c_nconst - hwm)),
    };
    _PyJitIns c_ins = {
        .op = _PyJIT_OP_own_RetireFixed, .rep = _PyJIT_REP_NONE,
        .nargs = 4, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
    };
    (void)_PyMethodJit_BeEmit(&cbe, &c_ins, c_args);
    _PyMethodCfg_SetJump(wc->m, jit_block_id(cbe.bid), jit_block_id(deliver_bid));

    /* Guard 1: dying != &tstate->datastack_chunk->data[0] */
    _PyJitRef chunk = _PyMethodJit_BeLoadAtOff(
        be, tstate_ref, (int64_t)offsetof(PyThreadState, datastack_chunk),
        _PyJIT_REP_PTR);
    _PyJitRef data0 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR,
        chunk, _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                    (int64_t)offsetof(_PyStackChunk, data)));
    _PyJitRef not_head = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, dying_ref, data0);
    if (_PyMethodJit_BeEmitGuard(be, not_head, cold_bid) < 0) {
        return -1;
    }

    mj_frame_mark_retired(be);

    /* Unconditionally clear moved_ret_slot before any close/drain guard so
     * neither release (-DNDEBUG) builds nor PEA close-only stubs can ever
     * observe and double-free the moved return value in frame->slots[]. */
    if (moved_ret_slot >= 0) {
        _PyMethodJit_BeStoreHome(
            be, moved_ret_slot,
            _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
    }

    if (wc_emit_inline_retire_closes(
            wc, be, tstate_ref, (int)c_nlocals, (int)c_nconst, discard,
            skip_discard, disc_may_write, moved_ret_slot, hwm, may_write,
            skip_slot, deliver_bid) < 0)
    {
        return -1;
    }
    wc_flush_recipes(wc, be);
    if (use_shared_ret && wc->m->plan.shared_ret_funcobj_bid_plus1 != 0) {
        assert(_PyMethodCfg_TermKind(be->m, jit_block_id(be->bid)) == MJ_TERM_NONE);
        _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid),
                             jit_block_id(wc->m->plan.shared_ret_funcobj_bid_plus1 - 1));
    }
    else if (mj_emit_retire_funcobj_and_pop(wc->m, be, wc->w, dying_ref, deliver_bid) < 0) {
        return -1;
    }
    wc->had_effect = 1;
    return wc->m->failed ? -1 : 1;
}

static int
wc_try_inline_str_op(WordCtx *wc, MJBlockEmit *be, const _PyJitTplOp *op,
                     const _PyJitRef *args, int n)
{
    if (wc->force_cold) {
        return 0;
    }
    MJInlineSite site = mj_site_outer(wc->m, wc->w);
    uint8_t res_rep = op->dst == _PyJIT_TPL_NO_VALUE
        ? _PyJIT_REP_NONE : _PyJIT_REP_WORD;
    if (!_PyMethodJit_CanInlineSplitStrOp(&site, be, op->op, args, n, &res_rep)) {
        return 0;
    }
    int16_t res_slot = -1;
    if (op->dst != _PyJIT_TPL_NO_VALUE) {
        res_slot = wc->val_slot[op->dst] >= 0
            ? wc->val_slot[op->dst] : alloc_tpl_slot(wc);
    }
    int32_t cont_bid = wc_split_block(wc, be);
    if (cont_bid < 0) {
        return -1;
    }
    int rc = _PyMethodJit_EmitInlineSplitStrOp(
        &site, &wc->next_slot, be, op->op, args, n, res_slot, cont_bid);
    if (rc <= 0) {
        return rc;
    }
    wc_continue_in_block(wc, be, cont_bid);
    if (op->dst != _PyJIT_TPL_NO_VALUE) {
        wc_def_val(wc, be, op->dst,
                   _PyMethodJit_BeLoadTpl(be, jit_tpl_slot((uint16_t)res_slot), res_rep));
    }
    return wc->m->failed ? -1 : 1;
}

static int
wc_try_expand_exact_call_op(WordCtx *wc, MJBlockEmit *be,
                            const _PyJitTplOp *op, const _PyJitRef *args,
                            int n)
{
    if (_PyMethodCfg_IsCold(be->m, jit_block_id(be->bid)) ||
        op->dst == _PyJIT_TPL_NO_VALUE) {
        return 0;
    }
    if (op->op == _PyJIT_OP_cache_Load) {
        const _PyFbCall *baked = wc_baked_exact_call(wc);
        int64_t cval = 0;
        if (baked != NULL &&
            mj_baked_callee_scalar(&baked->callee, op->aux, &cval)) {
            wc_def_val(wc, be, op->dst, _PyMethodJit_BeConst(be, op->rep, cval));
            return wc->m->failed ? -1 : 1;
        }
        return 0;
    }
    if (op->op == _PyJIT_OP_frame_Allocate && n == 2) {
        JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
        if (args[1] < sp.n && sp.ins[args[1]].op == _PyJIT_OP_core_Const) {
            int64_t nslots = sp.ins[args[1]].imm;
            if (nslots >= 0) {
                int skip = 0;
                const _PyFbCall *baked = wc_baked_exact_call(wc);
                if (baked != NULL) {
                    int h = wc->m->winfo[wc->w].handler;
                    int filled = (int)baked->callee.operands +
                                 (h == ROP_HANDLER_Call_BoundExact ? 1 : 0);
                    if (filled >= 0 && filled <= (int)nslots) {
                        skip = filled;
                    }
                    int64_t hint = mj_pack_frame_alloc_hint(
                        (int)nslots, skip, baked->callee.exec);
                    if (hint != 0) {
                        _PyJitRef child = be_emit_frame_allocate_hint(
                            be, args[0], (int)nslots, hint);
                        wc_def_val(wc, be, op->dst, child);
                        wc->had_effect = 1;
                        return wc->m->failed ? -1 : 1;
                    }
                }
            }
        }
    }
    return 0;
}

static int
wc_try_inline_from_object_dup(WordCtx *wc, MJBlockEmit *be,
                              const _PyJitTplBlock *tb, int op_idx,
                              const _PyJitTplOp *op,
                              const _PyJitTplOp *next_op, _PyJitRef ptr_arg)
{
    if (op->op != _PyJIT_OP_val_FromObject ||
        op->dst == _PyJIT_TPL_NO_VALUE ||
        wc->force_cold || wc->m->tier == MJ_TIER_BASELINE ||
        wc->val_slot[op->dst] >= 0 ||
        next_op == NULL || next_op->code != _PyJIT_TPL_OP ||
        next_op->op != _PyJIT_OP_own_Dup || next_op->nargs != 1 ||
        next_op->dst == _PyJIT_TPL_NO_VALUE)
    {
        return 0;
    }
    const _PyJitTpl *t = wc->tpl;
    const _PyJitTplArg *na = TPL_ARG(t, next_op, 0);
    if (na->kind != _PyJIT_TPLARG_VALUE || na->index != op->dst) {
        return 0;
    }
    for (int ri = op_idx + 2; ri < tb->nops; ri++) {
        const _PyJitTplOp *rop = TPL_OP(t, tb->ops + ri);
        for (int aj = 0; aj < rop->nargs; aj++) {
            const _PyJitTplArg *ra = TPL_ARG(t, rop, aj);
            if (ra->kind == _PyJIT_TPLARG_VALUE &&
                ra->index != next_op->dst &&
                wc->val_slot[ra->index] < 0)
            {
                return 0;
            }
        }
        int nedges = 0;
        if (rop->code == _PyJIT_TPL_GOTO) {
            nedges = 1;
        }
        else if (rop->code == _PyJIT_TPL_BRANCH) {
            nedges = 2;
        }
        else if (rop->code == _PyJIT_TPL_CASES) {
            nedges = rop->flags;
        }
        for (int ei = 0; ei < nedges; ei++) {
            const _PyJitTplEdge *e = TPL_EDGE(t, rop->aux + ei);
            for (int ej = 0; ej < e->nargs; ej++) {
                const _PyJitTplArg *ea = TPL_EDGE_ARG(t, e, ej);
                if (ea->kind == _PyJIT_TPLARG_VALUE &&
                    ea->index != next_op->dst &&
                    wc->val_slot[ea->index] < 0)
                {
                    return 0;
                }
            }
        }
    }
    MJMethod *m = wc->m;
    MJFramePhase phase = be->frame_phase;
    MJEbbState *ebb = be->ebb;
    int32_t cont_bid = wc_split_block(wc, be);
    if (cont_bid < 0) {
        return -1;
    }
    int16_t res_slot = alloc_tpl_slot(wc);
    if (_PyMethodSpecial_EmitPointerObjToOwnedValue(
            m, wc->w, phase, &wc->next_slot, be, ptr_arg,
            cont_bid, res_slot) < 0)
    {
        return -1;
    }
    _PyMethodJit_BeInit(be, m, cont_bid, wc->w, phase, ebb);
    for (int v = 0; v < t->nvalues; v++) {
        wc->cur_val[v] = _PyJIT_NO_REF;
    }
    _PyJitRef res = _PyMethodJit_BeLoadTpl(
        be, jit_tpl_slot((uint16_t)res_slot), _PyJIT_REP_WORD);
    wc_def_val(wc, be, next_op->dst, res);
    return m->failed ? -1 : 1;
}

int
_PyMethodJit_TplEmitOpCore(MJTplWalk *tw, MJBlockEmit *be,
                           const _PyJitTplOp *op,
                           const _PyJitTplOp *next_op,
                           const _PyJitRef *args, int n, int64_t imm,
                           int32_t check_bail_bid, int allow_check_inline)
{
    if (allow_check_inline &&
        op->dst != _PyJIT_TPL_NO_VALUE && tw->val_slot[op->dst] < 0 &&
        next_op != NULL && next_op->code == _PyJIT_TPL_CHECK &&
        next_op->nargs == 1 &&
        TPL_ARG(tw->tpl, next_op, 0)->kind == _PyJIT_TPLARG_VALUE &&
        TPL_ARG(tw->tpl, next_op, 0)->index == op->dst) {
        int prc = (check_bail_bid >= 0)
            ? _PyMethodJit_TryInlineCheckPredicateAt(
                  tw->m, be, op->op, args, n, check_bail_bid)
            : _PyMethodJit_TryInlineCheckPredicate(
                  tw->m, tw->w, be, op->op, args, n);
        if (prc < 0) {
            return -1;
        }
        if (prc > 0) {
            tw->home->def_val(tw->home_ctx, be, op->dst,
                              _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 1));
            return tw->m->failed ? -1 : 1;  /* consumed following CHECK */
        }
    }

    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
    uint8_t rep;
    if (op->dst == _PyJIT_TPL_NO_VALUE) {
        rep = _PyJIT_REP_NONE;
    }
    else if (_PyJitOp_IsFieldOp(op->op)) {
        rep = op->rep;
    }
    else {
        rep = info->cases[0];
        if (rep == _PyJIT_REP_ANY) {
            rep = n > 0
                ? _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid))).ins[args[0]].rep
                : _PyJIT_REP_I64;
        }
    }
    _PyJitRef r = _PyMethodJit_BeEmitOp(
        be, op->op, rep,
        _PyJitOp_IsFieldOp(op->op) ? op->aux : 0,
        _PyJitOp_IsFieldOp(op->op) ? imm : 0,
        args, n);
    if (op->dst != _PyJIT_TPL_NO_VALUE) {
        tw->home->def_val(tw->home_ctx, be, op->dst, r);
    }
    return tw->m->failed ? -1 : 0;
}

/* Return 1 if template block `tb` unconditionally reaches _PyJIT_TPL_EXIT_RAISE
 * (directly or through unconditional GOTO edges). */
static int
tpl_block_is_exit_raise(const _PyJitTpl *t, const _PyJitTplBlock *tb)
{
    for (int hops = 0; tb != NULL && tb->nops > 0 && hops < t->nblocks; hops++) {
        const _PyJitTplOp *last = TPL_OP(t, tb->ops + tb->nops - 1);
        if (last->code == _PyJIT_TPL_EXIT) {
            return last->aux == _PyJIT_TPL_EXIT_RAISE;
        }
        if (last->code == _PyJIT_TPL_GOTO) {
            const _PyJitTplEdge *ge = TPL_EDGE(t, last->aux);
            if (ge->block == _PyJIT_TPL_NO_BLOCK) {
                return 0;
            }
            tb = TPL_BLOCK(t, ge->block);
            continue;
        }
        return 0;
    }
    return 0;
}

/* Emit strictly nodrain closes for retired temporary sources, optionally
 * saving/clearing/restoring tstate->current_exception around the closes
 * (own.RetireFailedCall / EXIT_RAISE paths) so tp_dealloc / weakref callbacks
 * never observe or clobber the active exception. */
void
_PyMethodJit_BeEmitNodrainClosesPreservingExc(MJBlockEmit *be,
                                              const _PyJitRef *to_close,
                                              int nc, int preserve_exc)
{
    if (nc <= 0) {
        return;
    }
    _PyJitRef tstate = _PyJIT_NO_REF;
    _PyJitRef saved_exc = _PyJIT_NO_REF;
    int64_t exc_off = (int64_t)offsetof(PyThreadState, current_exception);
    if (preserve_exc) {
        tstate = _PyMethodJit_BeThread(be);
        saved_exc = _PyMethodJit_BeLoadAtOff(be, tstate, exc_off, _PyJIT_REP_PTR);
        _PyMethodJit_BeStoreAtOff(be, tstate, exc_off,
                                  _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
    }
    for (int k = 0; k < nc; k++) {
        _PyMethodJit_BeCloseEx(be, to_close[k], 1);
    }
    if (preserve_exc) {
        _PyMethodJit_BeStoreAtOff(be, tstate, exc_off, saved_exc);
    }
}

/* Unwrap a compile-time constant PyObject* (either direct core.Const or
 * own.Dup(core.Const)) whose provenance is immortal or keepalive-pinned. */
static int
wc_unwrap_const_obj_word(const MJMethod *m, JitInsSpan sp, _PyJitRef ref,
                         PyObject **out_obj)
{
    if (ref >= sp.n) {
        return 0;
    }
    if (sp.ins[ref].op == _PyJIT_OP_own_Dup && sp.ins[ref].nargs == 1) {
        ref = _PyJitSpan_Operands(sp, &sp.ins[ref])[0];
    }
    if (ref >= sp.n || sp.ins[ref].op != _PyJIT_OP_core_Const ||
        sp.ins[ref].rep != _PyJIT_REP_WORD)
    {
        return 0;
    }
    MJConstOrigin origin = mj_const_origin(&sp.ins[ref]);
    if (origin != MJ_CONST_IMMORTAL && origin != MJ_CONST_PINNED) {
        return 0;
    }
    PyValueBorrow cv = {(uintptr_t)sp.ins[ref].imm};
    if (PyValue_IsNull(cv) || !PyValue_IsObject(cv)) {
        return 0;
    }
    PyObject *obj = PyValue_AsKnownObjectBorrow(cv);
    if (!_Py_IsImmortal(obj) && !_PyMethodJit_KeepaliveContains(m, obj)) {
        return 0;
    }
    *out_obj = obj;
    return 1;
}

static const PyMethodDef *
wc_resolve_const_method_def(const WordCtx *wc, const MJBlockEmit *be,
                            JitInsSpan sp, uintptr_t ptr)
{
    if (ptr == (uintptr_t)wc->baked_bound_def) {
        return (const PyMethodDef *)ptr;
    }
    if (be->ebb == NULL ||
        _PyIR_HandlerFamily[wc->m->winfo[wc->w].handler] != IR_FAMILY_Call)
    {
        return NULL;
    }
    int fn_slot = (int)IR_B(wc->m->words[wc->w]);
    if (fn_slot < 0 || fn_slot >= (int)be->ebb->nslots_used ||
        be->ebb->slot_val[fn_slot] == _PyJIT_NO_REF)
    {
        return NULL;
    }
    PyObject *fo = NULL;
    if (!wc_unwrap_const_obj_word(wc->m, sp, be->ebb->slot_val[fn_slot], &fo)) {
        return NULL;
    }
    if (Py_IS_TYPE(fo, &PyMethodDescr_Type) &&
        (uintptr_t)((const PyMethodDescrObject *)fo)->d_method == ptr)
    {
        return (const PyMethodDef *)ptr;
    }
    if (Py_IS_TYPE(fo, &PyCFunction_Type) &&
        (uintptr_t)((const PyCFunctionObject *)fo)->m_ml == ptr)
    {
        return (const PyMethodDef *)ptr;
    }
    return NULL;
}

/* Fold immutable metadata loads on compile-time constant method descriptors
 * and functions (from baked GetMethod / co_consts / watched globals) so
 * downstream Call.Descriptor* / Call.Exact drop redundant type, flag, and
 * indirect method-pointer checks during expansion.  Returns 1 if folded,
 * 0 to continue normal expansion, -1 on fatal error. */
static int
wc_try_fold_const_descr_op(WordCtx *wc, MJBlockEmit *be,
                           const _PyJitTplOp *op, const _PyJitRef *args, int n)
{
    if (wc->m->tier != MJ_TIER_OPT ||
        _PyMethodCfg_IsCold(be->m, jit_block_id(be->bid)) ||
        op->dst == _PyJIT_TPL_NO_VALUE || n != 1)
    {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(
        _PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    if (op->op == _PyJIT_OP_val_AsObject ||
        op->op == _PyJIT_OP_val_IsObject ||
        op->op == _PyJIT_OP_val_Present)
    {
        PyObject *obj = NULL;
        if (!wc_unwrap_const_obj_word(wc->m, sp, args[0], &obj)) {
            return 0;
        }
        _PyJitRef folded = (op->op == _PyJIT_OP_val_AsObject)
            ? _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)obj)
            : _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 1);
        wc_def_val(wc, be, op->dst, folded);
        return wc->m->failed ? -1 : 1;
    }
    if (op->op != _PyJIT_OP_obj_LoadField || args[0] >= sp.n ||
        sp.ins[args[0]].op != _PyJIT_OP_core_Const ||
        sp.ins[args[0]].rep != _PyJIT_REP_PTR ||
        sp.ins[args[0]].imm == 0)
    {
        return 0;
    }
    uintptr_t ptr = (uintptr_t)sp.ins[args[0]].imm;
    if (op->aux == _PyJIT_FIELD_Object_type ||
        op->aux == _PyJIT_FIELD_MethodDescr_method ||
        op->aux == _PyJIT_FIELD_MethodDescr_d_type)
    {
        PyObject *obj = (PyObject *)ptr;
        if (!_Py_IsImmortal(obj) && !_PyMethodJit_KeepaliveContains(wc->m, obj)) {
            return 0;
        }
        if (op->aux == _PyJIT_FIELD_Object_type) {
            PyTypeObject *tp = Py_TYPE(obj);
            if (!_PyJitType_HasImmutableClass(tp)) {
                return 0;
            }
            wc_def_val(wc, be, op->dst,
                       _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                            (int64_t)(uintptr_t)tp));
            return wc->m->failed ? -1 : 1;
        }
        if (!Py_IS_TYPE(obj, &PyMethodDescr_Type)) {
            return 0;
        }
        const PyMethodDescrObject *md = (const PyMethodDescrObject *)obj;
        uintptr_t fptr = (op->aux == _PyJIT_FIELD_MethodDescr_method)
            ? (uintptr_t)md->d_method : (uintptr_t)md->d_common.d_type;
        if (fptr == 0) {
            return 0;
        }
        wc_def_val(wc, be, op->dst,
                   _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)fptr));
        return wc->m->failed ? -1 : 1;
    }
    if (op->aux == _PyJIT_FIELD_MethodDef_flags ||
        op->aux == _PyJIT_FIELD_MethodDef_meth)
    {
        const PyMethodDef *ml = wc_resolve_const_method_def(wc, be, sp, ptr);
        if (ml == NULL) {
            return 0;
        }
        if (op->aux == _PyJIT_FIELD_MethodDef_flags) {
            wc_def_val(wc, be, op->dst,
                       _PyMethodJit_BeConst(be, op->rep, (int64_t)ml->ml_flags));
            return wc->m->failed ? -1 : 1;
        }
        if (ml->ml_meth == NULL) {
            return 0;
        }
        wc_def_val(wc, be, op->dst,
                   _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                        (int64_t)(uintptr_t)ml->ml_meth));
        return wc->m->failed ? -1 : 1;
    }
    return 0;
}

static int
wc_expand_op(WordCtx *wc, MJBlockEmit *be, const _PyJitTplBlock *tb,
             int op_idx, const _PyJitTplOp *op, const _PyJitTplOp *next_op)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
    /* Mark departure before frame retirement so _PyJit_Reclaim keeps unit live */
    if (op->op == _PyJIT_OP_own_RetireFrame || op->op == _PyJIT_OP_own_RetireFixed) {
        _PyJitIns md = {
            .op = _PyJIT_OP_frame_MarkDeparture, .rep = _PyJIT_REP_NONE,
            .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP,
        };
        (void)_PyMethodJit_BeEmit(be, &md, NULL);
    }
    if (op->op == _PyJIT_OP_own_Close) {
        _PyJitRef v = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 0), _PyJIT_REP_WORD);
        if (v != _PyJIT_NO_REF) {
            if (tpl_block_is_exit_raise(wc->tpl, tb)) {
                _PyMethodJit_BeEmitNodrainClosesPreservingExc(be, &v, 1, 1);
            }
            else {
                _PyMethodJit_BeClose(be, v);
            }
        }
        return wc->m->failed ? -1 : 0;
    }
    if (op->op == _PyJIT_OP_own_Dup) {
        _PyJitRef v = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 0), _PyJIT_REP_WORD);
        _PyJitRef r = _PyMethodJit_BeDup(be, v);
        if (op->dst != _PyJIT_TPL_NO_VALUE) {
            wc_def_val(wc, be, op->dst, r);
        }
        return wc->m->failed ? -1 : 0;
    }

    _PyJitRef args[_PyJIT_MAX_ARGS + 1];
    int64_t imm;
    _PyJitRef out_slot;
    int n = wc_op_args(wc, be, op, args, &imm, &out_slot);
    if (n < 0) {
        return -1;
    }

    /* Elide val.NullBorrow / val.MaybeBorrow identity conversions */
    if (op->op == _PyJIT_OP_val_NullBorrow && n == 0 &&
        op->dst != _PyJIT_TPL_NO_VALUE) {
        wc_def_val(wc, be, op->dst, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
        return wc->m->failed ? -1 : 0;
    }
    if (op->op == _PyJIT_OP_val_MaybeBorrow && n == 1 &&
        op->dst != _PyJIT_TPL_NO_VALUE) {
        wc_def_val(wc, be, op->dst, args[0]);
        return wc->m->failed ? -1 : 0;
    }

    if (n == 1) {
        int fo_rc = wc_try_inline_from_object_dup(
            wc, be, tb, op_idx, op, next_op, args[0]);
        if (fo_rc != 0) {
            return fo_rc;
        }
    }

    int descr_rc = wc_try_fold_const_descr_op(wc, be, op, args, n);
    if (descr_rc != 0) {
        return descr_rc < 0 ? -1 : 0;
    }

    int ex_rc = wc_try_expand_exact_call_op(wc, be, op, args, n);
    if (ex_rc != 0) {
        return ex_rc < 0 ? -1 : 0;
    }

#ifndef Py_GIL_DISABLED
    if (op->op == _PyJIT_OP_obj_DictReadableUnlocked && n == 1 &&
        op->dst != _PyJIT_TPL_NO_VALUE)
    {
        wc_def_val(wc, be, op->dst, _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 1));
        return wc->m->failed ? -1 : 0;
    }
    if (op->op == _PyJIT_OP_obj_HintedValuePresent && n == 3 &&
        op->dst != _PyJIT_TPL_NO_VALUE)
    {
        _PyJitRef present = _PyMethodSpecial_EmitHintedValuePresent(
            be, args[0], args[1], args[2]);
        wc_def_val(wc, be, op->dst, present);
        return wc->m->failed ? -1 : 0;
    }
#endif

    if (_PyMethodJit_OpInlinesCall(op->op)) {
        if (op->op == _PyJIT_OP_fb_RecordCallTarget) {
            if (mj_should_elide_opt_feedback(wc->m)) {
                return wc->m->failed ? -1 : 0;
            }
            if (wc->defer_record_call && n == 2) {
                int16_t s_fn = alloc_tpl_slot(wc);
                int16_t s_fb = alloc_tpl_slot(wc);
                _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)s_fn), args[0]);
                _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)s_fb), args[1]);
                wc->pending_record_call = 1;
                wc->record_fn_slot = s_fn;
                wc->record_fb_slot = s_fb;
                return wc->m->failed ? -1 : 0;
            }
        }
        if (op->op == _PyJIT_OP_frame_HasSelf && n == 1 &&
            op->dst != _PyJIT_TPL_NO_VALUE) {
            JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
            if (sp.ins[args[0]].op == _PyJIT_OP_core_Const &&
                (uintptr_t)sp.ins[args[0]].imm == (uintptr_t)&wc->m->words[wc->w]) {
                wc_def_val(wc, be, op->dst,
                           _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL,
                                    _PyIR_CallHasSelf(wc->m->words[wc->w])));
                return wc->m->failed ? -1 : 0;
            }
        }
        if (op->op == _PyJIT_OP_frame_CallOperands && n == 1 &&
            op->dst != _PyJIT_TPL_NO_VALUE) {
            JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
            if (sp.ins[args[0]].op == _PyJIT_OP_core_Const &&
                (uintptr_t)sp.ins[args[0]].imm == (uintptr_t)&wc->m->words[wc->w]) {
                wc_def_val(wc, be, op->dst,
                           _PyMethodJit_BeConst(be, _PyJIT_REP_SIZE,
                                    (int64_t)IR_C(wc->m->words[wc->w])));
                return wc->m->failed ? -1 : 0;
            }
        }
        if (op->op == _PyJIT_OP_frame_SelfOperand && n == 2 &&
            op->dst != _PyJIT_TPL_NO_VALUE && args[0] == be->frame) {
            JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
            if (sp.ins[args[1]].op == _PyJIT_OP_core_Const &&
                (uintptr_t)sp.ins[args[1]].imm == (uintptr_t)&wc->m->words[wc->w] &&
                _PyIR_CallHasSelf(wc->m->words[wc->w])) {
                int sslot = _PyIR_CallOperand(&wc->m->words[wc->w], 0);
                wc_def_val(wc, be, op->dst, _PyMethodJit_BeLoadHome(be, sslot));
                return wc->m->failed ? -1 : 0;
            }
        }
        if (op->op == _PyJIT_OP_frame_CallArg && n == 3 &&
            op->dst != _PyJIT_TPL_NO_VALUE && args[0] == be->frame) {
            JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
            if (sp.ins[args[1]].op == _PyJIT_OP_core_Const &&
                (uintptr_t)sp.ins[args[1]].imm == (uintptr_t)&wc->m->words[wc->w] &&
                sp.ins[args[2]].op == _PyJIT_OP_core_Const) {
                int64_t idx = sp.ins[args[2]].imm;
                if (idx >= 0 && idx < (int64_t)IR_C(wc->m->words[wc->w])) {
                    int sslot = _PyIR_CallOperand(&wc->m->words[wc->w], (int)idx);
                    wc_def_val(wc, be, op->dst, _PyMethodJit_BeLoadHome(be, sslot));
                    return wc->m->failed ? -1 : 0;
                }
            }
        }
        if (op->op == _PyJIT_OP_frame_PushHead && n == 2 &&
            !_PyMethodCfg_IsCold(be->m, jit_block_id(be->bid))) {
            return wc_expand_push_head(wc, be, args[0], args[1]);
        }
        if (op->op == _PyJIT_OP_own_RetireFixed && n == 4) {
            int rc = wc_expand_retire_fixed(wc, be, args, next_op);
            if (rc != 0) {
                return rc;
            }
        }
    }

    /* Inline guard-predicates immediately consumed by _PyJIT_TPL_CHECK. */
    MJTplWalk tw = wc_walk(wc);
    if (!wc->force_cold &&
        op->dst != _PyJIT_TPL_NO_VALUE && wc->val_slot[op->dst] < 0 &&
        next_op != NULL && next_op->code == _PyJIT_TPL_CHECK &&
        next_op->nargs == 1 &&
        TPL_ARG(wc->tpl, next_op, 0)->kind == _PyJIT_TPLARG_VALUE &&
        TPL_ARG(wc->tpl, next_op, 0)->index == op->dst) {
        int prc = _PyMethodJit_TryInlineCheckPredicate(
            wc->m, wc->w, be, op->op, args, n);
        if (prc < 0) {
            return -1;
        }
        if (prc > 0) {
            wc_def_val(wc, be, op->dst, _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 1));
            return wc->m->failed ? -1 : 1;  /* consumed following CHECK */
        }
    }
    int str_rc = wc_try_inline_str_op(wc, be, op, args, n);
    if (str_rc != 0) {
        return str_rc < 0 ? -1 : 0;
    }

    if (info->lowering == _PyJIT_LOWER_CALL &&
        (_PyMethodJit_NeedsIpBeforeCall(op->op) || mj_op_needs_ip_for_alloc(op->op))) {
        _PyMethodJit_BePublishIp(be);
    }

    /* Route 1-case calls that require finalizer draining through MJ_TERM_CASES */
    if (info->lowering == _PyJIT_LOWER_CALL && _PyMethodPlan_NeedsDrainAfter(op->op)) {
        int32_t cont_bid = wc_split_block(wc, be);
        if (cont_bid < 0) {
            return -1;
        }
        int16_t pslot = -1;
        if (op->dst != _PyJIT_TPL_NO_VALUE) {
            if (wc->val_slot[op->dst] < 0) {
                wc->val_slot[op->dst] = alloc_tpl_slot(wc);
            }
            pslot = wc->val_slot[op->dst];
        }
        int32_t succ[1] = {cont_bid};
        int16_t pslots[1] = {pslot};
        wc_term_cases(wc, be, op->op, args, n, 1, 1, out_slot, succ, pslots, NULL);
        wc_continue_in_block(wc, be, cont_bid);
        return 0;
    }

    JitLocScope drain_sc;
    int pushed_drain = 0;
    if (op->op == _PyJIT_OP_frame_DrainFinalizers &&
        !_PyMethodCfg_IsCold(be->m, jit_block_id(be->bid)) &&
        be->frame_phase == MJ_FRAME_IP_PUBLISHED)
    {
        int wh = IR_HANDLER(wc->m->words[wc->w]);
        if ((_PyIR_FormatOf(wh)->flags & (_PyIR_JUMPS | _PyIR_FORWARD)) == 0 &&
            _PyIR_HandlerFamily[wh] != IR_FAMILY_Return)
        {
            uint32_t rw = wc->w + wc->wlen;
            if (rw < wc->m->nwords) {
                drain_sc = _PyJitLoc_Enter(&be->loc, JIT_LOC_DRAIN, rw);
                pushed_drain = 1;
            }
        }
    }
    int rc = _PyMethodJit_TplEmitOpCore(&tw, be, op, next_op, args, n, imm, -1, 0);
    if (pushed_drain) {
        _PyJitLoc_Leave(&be->loc, drain_sc);
    }
    if (rc < 0) {
        return -1;
    }
    if (op->op == _PyJIT_OP_own_RetireFrame || op->op == _PyJIT_OP_own_RetireFixed) {
        mj_frame_mark_retired(be);
    }
    if (!info->pure) {
        wc->had_effect = 1;
    }
    return wc->m->failed ? -1 : rc;
}

int
_PyMethodJit_TplReadRecipeField(MJTplWalk *tw, MJBlockEmit *be,
                                const _PyJitTplOp *op, int guarded,
                                int *handled)
{
    *handled = 0;
    const _PyJitTplArg *a = TPL_ARG(tw->tpl, op, 0);
    if (a->kind != _PyJIT_TPLARG_VALUE || tw->val_recipe[a->index] < 0) {
        return 0;
    }
    *handled = 1;
    const MJRecipe *recs = (const MJRecipe *)tw->recipes;
    const MJRecipe *rec = &recs[tw->val_recipe[a->index]];
    for (int i = 0; i < rec->n; i++) {
        if (rec->field[i] != op->aux) {
            continue;
        }
        _PyJitRef r;
        if (!rec->flushed && rec->cur_bid == be->bid) {
            r = rec->cur_ref[i];
        }
        else if (rec->flushed && rec->tpl_slot[i] >= 0) {
            r = _PyMethodJit_BeLoadTpl(
                be, jit_tpl_slot((uint16_t)rec->tpl_slot[i]), rec->rep[i]);
        }
        else {
            /* Unreachable dead block after dynamic core.Const branch fold:
             * recipe was never flushed from rec->cur_bid. */
            r = _PyMethodJit_BeConst(be, rec->rep[i], 0);
        }
        if (guarded && rec->rep[i] == _PyJIT_REP_PTR) {
            r = _PyMethodJit_BeLoadAtOff(be, r, 0, _PyJIT_REP_WORD);
        }
        tw->home->def_val(tw->home_ctx, be, op->dst, r);
        return tw->m->failed ? -1 : 0;
    }
    tw->m->failed = 1;
    return -1;
}

static PyObject *
wc_word_attr_name(const WordCtx *wc)
{
    if (wc->m->code == NULL || wc->m->code->co_names == NULL ||
        !PyTuple_Check(wc->m->code->co_names))
    {
        return NULL;
    }
    int h = wc->m->winfo[wc->w].handler;
    const _PyIRFormat *fmt = _PyIR_FormatOf(h);
    _PyIRWord word = wc->m->words[wc->w];
    uint32_t name_idx;
    if (fmt->imm == _PyIR_LOC_D) {
        name_idx = IR_D(word);
    }
    else if (fmt->imm == _PyIR_LOC_C) {
        name_idx = IR_C(word);
    }
    else {
        return NULL;
    }
    if (name_idx >= (uint32_t)PyTuple_GET_SIZE(wc->m->code->co_names)) {
        return NULL;
    }
    PyObject *name = _PyTrace_NameAt(wc->m->code, name_idx);
    return (name != NULL && PyUnicode_CheckExact(name)) ? name : NULL;
}

/* Verify that a monomorphic class-value GetMethod / GetAttr feedback entry is
 * still live and consistent with the guarded type version before baking its
 * fields as compile-time constants.  The hot path still guards the exact type
 * version (plus inline-values validity / lazy-dict absence / metaclass version
 * as required by the arm), so type mutation, instance shadowing, or type GC
 * fails the guard before any use of the baked constant. */
/* Return 1 if a later word in the same straight-line EBB is an inline
 * Call.Bound1 / Call.Bound2 / Call.BoundMethod2 consuming this GetMethod's
 * callable slot.  In that intra-block case, dom_transfer.c / verify.c V63
 * (mj_verify_slot_attr_borrowed) require AttrEntry.class_value provenance to
 * prove own.Close(fn) is SAFE_DEALLOC so shape/object facts survive across
 * inline bound calls like list.append(obj.x).  Never bake type_version without
 * class_value (they must stay atomic), so skip baking the whole entry when a
 * mortal class_value feeds an intra-EBB inline bound call. */
static int
wc_ebb_has_inline_bound_call(const WordCtx *wc)
{
    const MJMethod *m = wc->m;
    int h = m->winfo[wc->w].handler;
    if (_PyIR_HandlerFamily[h] != IR_FAMILY_GetMethod) {
        return 0;
    }
    int callable_slot = (int)IR_A(m->words[wc->w]);
    uint32_t nw = m->winfo[wc->w].ebb_next;
    while (nw != UINT32_MAX && nw < m->nwords) {
        int nh = m->winfo[nw].handler;
        int narm = _PyIR_DeclaredArm(nh);
        if ((narm == ROP_HANDLER_Call_Bound1 ||
             narm == ROP_HANDLER_Call_Bound2 ||
             narm == ROP_HANDLER_Call_BoundMethod2) &&
            (int)IR_B(m->words[nw]) == callable_slot)
        {
            return 1;
        }
        nw = m->winfo[nw].ebb_next;
    }
    return 0;
}

static int
wc_attr_class_value_fb_valid(const WordCtx *wc, int arm, const _PyFbAttr *afb)
{
    int is_class_arm = (arm == ROP_HANDLER_GetAttr_Class ||
                        arm == ROP_HANDLER_GetMethod_ClassMethod);
    uint32_t guard_tv = is_class_arm ? afb->class_version : afb->type_version;
    if (guard_tv == 0) {
        return 0;
    }
    PyValueBorrow cv = _PyValueGuarded_Load(afb->class_value);
    if (PyValue_IsNull(cv) || PyValue_IsMalformed(cv)) {
        return 0;
    }
    if (PyValue_IsPointerSpace(cv) &&
        !_Py_IsImmortal(PyValue_AsKnownObjectBorrow(cv)) &&
        wc_ebb_has_inline_bound_call(wc))
    {
        return 0;
    }
    PyTypeObject *tp = _PyType_LookupByVersion(guard_tv);
    if (tp == NULL || tp->tp_version_tag != guard_tv) {
        return 0;
    }
    PyObject *name = wc_word_attr_name(wc);
    if (name == NULL) {
        return 0;
    }
    switch (arm) {
        case ROP_HANDLER_GetMethod_NoDict:
        case ROP_HANDLER_GetAttr_NonDescriptorNoDict:
            if ((tp->tp_flags & (Py_TPFLAGS_INLINE_VALUES |
                                 Py_TPFLAGS_MANAGED_DICT)) != 0 ||
                tp->tp_dictoffset != 0)
            {
                return 0;
            }
            break;
        case ROP_HANDLER_GetMethod_MethodValues:
        case ROP_HANDLER_GetAttr_NonDescriptorValues:
            if ((tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) == 0) {
                return 0;
            }
#ifndef Py_GIL_DISABLED
            if (((PyHeapTypeObject *)tp)->ht_cached_keys == NULL ||
                _PyDictKeys_StringLookup(
                    ((PyHeapTypeObject *)tp)->ht_cached_keys, name) >= 0)
            {
                return 0;
            }
#endif
            break;
        case ROP_HANDLER_GetMethod_LazyDict:
            if ((tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) != 0) {
                return 0;
            }
            if ((tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) != 0) {
                if (afb->dictoffset != 0) {
                    return 0;
                }
            }
            else if (tp->tp_dictoffset <= 0 ||
                     tp->tp_dictoffset > INT32_MAX ||
                     afb->dictoffset !=
                         (uint32_t)(tp->tp_dictoffset - MANAGED_DICT_OFFSET))
            {
                return 0;
            }
            break;
        case ROP_HANDLER_GetMethod_ClassMethod:
            if (Py_TYPE(tp) != &PyType_Type || !PyValue_IsObject(cv) ||
                !Py_IS_TYPE(PyValue_AsKnownObjectBorrow(cv), &PyClassMethod_Type) ||
                (afb->type_version != 0 &&
                 Py_TYPE(tp)->tp_version_tag != afb->type_version))
            {
                return 0;
            }
            break;
        case ROP_HANDLER_GetAttr_Class:
            if ((Py_TYPE(tp)->tp_flags & Py_TPFLAGS_IMMUTABLETYPE) == 0) {
                if (afb->type_version == 0 ||
                    Py_TYPE(tp)->tp_version_tag != afb->type_version)
                {
                    return 0;
                }
            }
            else if (afb->type_version != 0 &&
                     Py_TYPE(tp)->tp_version_tag != afb->type_version)
            {
                return 0;
            }
            break;
        default:
            return 0;
    }
    PyValue live = PyValue_NULL;
    unsigned int live_tv = 0;
    int found = _PyType_TryLookupValueNoAlloc(tp, name, &live, &live_tv);
    int ok = (found == 1 && live_tv == guard_tv &&
              _PyValue_Word(live) == _PyValue_Word(cv));
    PyValue_XCLOSE(live);
    return ok;
}

/* Snapshot a validated monomorphic FB_ATTR field into a compile-time constant
 * (pinning non-immortal AttrEntry.class_value objects in m->keepalive).
 * Returns 1 if folded, 0 to fall back to dynamic fb load, -1 on error. */
static int
wc_try_expand_baked_attr_fb(WordCtx *wc, MJBlockEmit *be, const _PyJitTplOp *op)
{
    int h = wc->m->winfo[wc->w].handler;
    int arm = _PyIR_DeclaredArm(h);
    int is_shape_get = (h == ROP_HANDLER_GetAttr_Shape ||
                        h == ROP_HANDLER_GetAttr_Shape_TL);
    int is_shape_set = (h == ROP_HANDLER_AttrWrite_Shape ||
                        h == ROP_HANDLER_AttrWrite_Shape_LL ||
                        h == ROP_HANDLER_AttrWrite_Shape_TT);
    int is_shape_add = (h == ROP_HANDLER_AttrWrite_ShapeAdd ||
                        h == ROP_HANDLER_AttrWrite_ShapeAdd_LL);
    int is_mod_attr = (arm == ROP_HANDLER_GetAttr_Module ||
                       arm == ROP_HANDLER_GetMethod_Module);
    int is_class_val_attr = (arm == ROP_HANDLER_GetMethod_NoDict ||
                             arm == ROP_HANDLER_GetMethod_MethodValues ||
                             arm == ROP_HANDLER_GetMethod_LazyDict ||
                             arm == ROP_HANDLER_GetMethod_ClassMethod ||
                             arm == ROP_HANDLER_GetAttr_Class ||
                             arm == ROP_HANDLER_GetAttr_NonDescriptorValues ||
                             arm == ROP_HANDLER_GetAttr_NonDescriptorNoDict);
    /* Note: do NOT fold FB_GLOBAL fields here.  Stable watched globals already
     * take try_expand_baked_global(); reaching wc_expand_fb_load for
     * GlobalRead.Module/Builtin means the global was unwatched or its
     * fb->globals_version was already stale relative to dk_version, so reading
     * the live FB_GLOBAL slot lets the interpreter refresh it in place. */
    if ((op->aux == _PyJIT_FIELD_AttrEntry_class_value && !is_class_val_attr) ||
        !(is_shape_get || is_shape_set || is_shape_add || is_mod_attr ||
          is_class_val_attr))
    {
        return 0;
    }
    const _PyFbHeader *fb = word_fb_entry(wc);
    if (fb == NULL || fb->kind != FB_ATTR) {
        return 0;
    }
    const _PyFbAttr *afb = (const _PyFbAttr *)fb;
    int valid = 0;
    if (is_mod_attr) {
        /* Soundness: hot path still guards IsObject, PyModule_Type,
         * DictKeys.version == keys_version (non-zero monotonic tag invalidated
         * on any key layout change/delete/insert/resize), offset < dk_nentries,
         * and val.Present. */
        valid = (afb->dict_version != 0);
    }
    else if (is_class_val_attr) {
        valid = wc_attr_class_value_fb_valid(wc, arm, afb);
    }
    else {
        valid = (afb->type_version != 0 && afb->shape != 0 &&
                 (!is_shape_get || afb->read_kind == _Py_FB_READ_SHAPE) &&
                 (!is_shape_add || afb->shape_to != 0));
    }
    if (!valid) {
        return 0;
    }
    int64_t cval = 0;
    MJConstOrigin origin = MJ_CONST_IMMEDIATE;
    if (!_PyMethodInline_SnapshotFbFieldOrigin(fb, op->aux, h, &cval, &origin)) {
        return 0;
    }
    if (op->aux == _PyJIT_FIELD_AttrEntry_class_value) {
        if (origin == MJ_CONST_PINNED) {
            PyValueBorrow cv = {(uintptr_t)cval};
            if (!PyValue_IsNull(cv) && PyValue_IsPointerSpace(cv) &&
                !PyValue_IsMalformed(cv) &&
                _PyMethodJit_KeepalivePin(
                    wc->m, PyValue_AsKnownObjectBorrow(cv)) < 0)
            {
                return -1;
            }
        }
        wc->val_rep[op->dst] = _PyJIT_REP_WORD;
        wc_def_val(wc, be, op->dst,
                   _PyMethodJit_BeConstOrigin(be, _PyJIT_REP_WORD, cval, origin));
    }
    else {
        wc_def_val(wc, be, op->dst, _PyMethodJit_BeConst(be, op->rep, cval));
    }
    return wc->m->failed ? -1 : 1;
}

static int
wc_expand_fb_load(WordCtx *wc, MJBlockEmit *be, const _PyJitTplOp *op)
{
    const _PyJitTplArg *a = TPL_ARG(wc->tpl, op, 0);
    int guarded = (op->flags & _PyJIT_TPL_FB_GUARDED) != 0;
    const _PyJitFieldInfo *f = &_PyJit_Fields[op->aux];

    int handled = 0;
    MJTplWalk tw = wc_walk(wc);
    int rrc = _PyMethodJit_TplReadRecipeField(&tw, be, op, guarded, &handled);
    if (handled) {
        return rrc;
    }

    if (!guarded && wc->baked_bound_def != NULL) {
        if (op->aux == _PyJIT_FIELD_CallEntry_bound_def) {
            wc_def_val(wc, be, op->dst,
                       _PyMethodJit_BeConst(be, op->rep,
                                            (int64_t)(uintptr_t)wc->baked_bound_def));
            return wc->m->failed ? -1 : 0;
        }
        if (op->aux == _PyJIT_FIELD_CallEntry_binding) {
            wc_def_val(wc, be, op->dst,
                       _PyMethodJit_BeConst(be, op->rep,
                                            (int64_t)(uintptr_t)wc->baked_binding));
            return wc->m->failed ? -1 : 0;
        }
    }
    if (!guarded && op->aux == _PyJIT_FIELD_CallEntry_func_version) {
        const _PyFbCall *baked = wc_baked_exact_call(wc);
        if (baked != NULL) {
            wc_def_val(wc, be, op->dst,
                       _PyMethodJit_BeConst(be, op->rep, (int64_t)baked->func_version));
            return wc->m->failed ? -1 : 0;
        }
    }
    if (!guarded && a->kind == _PyJIT_TPLARG_FB &&
        wc->m->tier == MJ_TIER_OPT &&
        !_PyMethodCfg_IsCold(be->m, jit_block_id(be->bid)))
    {
        int brc = wc_try_expand_baked_attr_fb(wc, be, op);
        if (brc != 0) {
            return brc < 0 ? -1 : 0;
        }
    }
    _PyJitRef base = wc_arg_ref(wc, be, a, _PyJIT_REP_PTR);
    if (wc->m->failed) {
        return -1;
    }
    if (!guarded && f->shape == _PyJIT_SHAPE_INLINE) {
        /* Inline field: address of base + f->offset */
        _PyJitRef r = _PyMethodJit_BeLoadFieldCached(be, base, jit_field_from_raw((uint16_t)(op->aux)), _PyJIT_REP_PTR, -1);
        wc_def_val(wc, be, op->dst, r);
        return wc->m->failed ? -1 : 0;
    }
    uint8_t rep = guarded ? _PyJIT_REP_WORD : op->rep;
    int64_t fimm = f->shape == _PyJIT_SHAPE_SCALAR ? -1 : 0;
    _PyJitRef r = _PyMethodJit_BeLoadFieldCached(be, base, jit_field_from_raw((uint16_t)(op->aux)), rep, fimm);
    wc_def_val(wc, be, op->dst, r);
    return wc->m->failed ? -1 : 0;
}

int
_PyMethodJit_TplExpandRecipe(MJTplWalk *tw, MJBlockEmit *be,
                             const _PyJitTplOp *op)
{
    if (*tw->nrecipes >= MAX_RECIPES || op->nargs / 2 > MAX_RECIPE_FIELDS) {
        tw->m->failed = 1;
        return -1;
    }
    int ridx = (*tw->nrecipes)++;
    MJRecipe *recs = (MJRecipe *)tw->recipes;
    MJRecipe *rec = &recs[ridx];
    rec->n = 0;
    rec->cur_bid = be->bid;
    rec->flushed = 0;
    for (int i = 0; i + 1 < op->nargs; i += 2) {
        int field = (int)tw->consts[TPL_ARG(tw->tpl, op, i)->index];
        const _PyJitTplArg *va = TPL_ARG(tw->tpl, op, i + 1);
        uint8_t rep = _PyJit_Fields[field].rep;
        if (va->kind == _PyJIT_TPLARG_VALUE &&
            _PyJIT_TPLV_REP(TPL_VALUE(tw->tpl, va->index)) == _PyJIT_REP_PTR) {
            rep = _PyJIT_REP_PTR;
        }
        _PyJitRef v = _PyMethodJit_TplArgRef(tw, be, va, rep);
        if (field == _PyJIT_FIELD_AttrRecipe_class_value &&
            rep == _PyJIT_REP_PTR && v != _PyJIT_NO_REF)
        {
            JitInsSpan sp = _PyJitIR_Span(
                _PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
            if (v < sp.n && sp.ins[v].rep == _PyJIT_REP_WORD) {
                rep = _PyJIT_REP_WORD;
            }
        }
        rec->field[rec->n] = (uint16_t)field;
        rec->tpl_slot[rec->n] = -1;
        rec->cur_ref[rec->n] = v;
        rec->rep[rec->n] = rep;
        rec->n++;
    }
    tw->val_recipe[op->dst] = (int8_t)ridx;
    tw->cur_val[op->dst] = _PyJIT_NO_REF;
    return tw->m->failed ? -1 : 0;
}

static inline int
tpl_arg_static_int(const MJTplWalk *tw, const _PyJitTplArg *a, int64_t *out)
{
    if (a->kind == _PyJIT_TPLARG_IMM) {
        *out = (int64_t)tw->opd[a->index];
        return 1;
    }
    if (a->kind == _PyJIT_TPLARG_CONST) {
        *out = tw->consts[a->index];
        return 1;
    }
    return 0;
}

static int
tpl_expand_span_home_op(MJTplWalk *tw, MJBlockEmit *be,
                        const _PyJitTplOp *op, int *handled)
{
    const MJHomeOps *h = tw->home;
    void *ctx = tw->home_ctx;
    const _PyJitTpl *t = tw->tpl;
    const _PyIRWord *wp = &tw->words[tw->w];
    *handled = 1;
    switch (op->code) {
        case _PyJIT_TPL_MOVE_HOMES:
        case _PyJIT_TPL_COPY_HOMES: {
            int copy = (op->code == _PyJIT_TPL_COPY_HOMES);
            int n = (int)tw->opd[op->aux];
            for (int k = 0; k < n; k++) {
                int from = tpl_span_slot(t, tw->opd, wp, op->flags, k);
                int to = tpl_span_slot(t, tw->opd, wp, op->aux, k);
                _PyJitRef v = h->load_slot(ctx, be, from);
                if (h->owned) {
                    if (copy) {
                        v = _PyMethodJit_BeDup(be, v);
                    }
                    else {
                        h->store_slot(ctx, be, from,
                                      _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                    }
                }
                h->store_slot(ctx, be, to, v);
            }
            return tw->m->failed ? -1 : 0;
        }
        case _PyJIT_TPL_TAKE_RANGE: {
            if (op->flags == _PyJIT_TPL_NO_OPERAND) {
                *handled = 0;  /* Call-args range handled by outer expander */
                return 0;
            }
            if (!h->owned) {
                return 0;
            }
            _PyJitRef obj = _PyMethodJit_TplArgRef(
                tw, be, TPL_ARG(t, op, 0), _PyJIT_REP_PTR);
            int64_t d = 0, first = 0, n = 0;
            (void)tpl_arg_static_int(tw, TPL_ARG(t, op, 1), &d);
            (void)tpl_arg_static_int(tw, TPL_ARG(t, op, 2), &first);
            if (!tpl_arg_static_int(tw, TPL_ARG(t, op, 3), &n)) {
                n = (int64_t)tw->opd[op->flags];
            }
            int nfixed = _PyCode_IRFixed(tw->code);
            for (int64_t k = 0; k < n; k++) {
                int sl = tpl_span_slot(t, tw->opd, wp, op->flags, (int)(first + k));
                _PyJitRef v = h->load_slot(ctx, be, sl);
                if (sl < nfixed) {
                    v = _PyMethodJit_BeDup(be, v);
                }
                else {
                    h->store_slot(ctx, be, sl,
                                  _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                }
                _PyMethodJit_BeInitField(be, obj, jit_field_from_raw((uint16_t)(op->aux)), d + k, v);
            }
            return tw->m->failed ? -1 : 0;
        }
        case _PyJIT_TPL_TAKE_SPAN: {
            if (!h->owned) {
                if (op->dst != _PyJIT_TPL_NO_VALUE) {
                    tw->cur_val[op->dst] = _PyJIT_NO_REF;
                    tw->val_recipe[op->dst] = -1;
                }
                return 0;
            }
            int n = (int)tw->opd[op->aux];
            if (n == 0) {
                h->def_val(ctx, be, op->dst, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
                return tw->m->failed ? -1 : 0;
            }
            _PyJitRef sref = _PyMethodJit_BeEmitOp(
                be, _PyJIT_OP_core_Slot, _PyJIT_REP_PTR, 0,
                (int64_t)((size_t)n * sizeof(PyValue)), NULL, 0);
            int nfixed = _PyCode_IRFixed(tw->code);
            for (int k = 0; k < n; k++) {
                int sl = tpl_span_slot(t, tw->opd, wp, op->aux, k);
                _PyJitRef v = h->load_slot(ctx, be, sl);
                if (sl < nfixed) {
                    v = _PyMethodJit_BeDup(be, v);
                }
                else {
                    h->store_slot(ctx, be, sl,
                                  _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                }
                _PyMethodJit_BeStoreOwnedAtOff(
                    be, sref, (int64_t)((size_t)k * sizeof(PyValue)), v);
            }
            h->def_val(ctx, be, op->dst, sref);
            return tw->m->failed ? -1 : 0;
        }
        case _PyJIT_TPL_RETIRE_SPAN: {
            if (!h->owned) {
                return 0;
            }
            int n = (int)tw->opd[op->aux];
            if (n > MAX_PENDING) {
                tw->m->failed = 1;
                return -1;
            }
            int nfixed = _PyCode_IRFixed(tw->code);
            _PyJitRef to_close[MAX_PENDING];
            int nc = 0;
            for (int k = 0; k < n; k++) {
                int sl = tpl_span_slot(t, tw->opd, wp, op->aux, k);
                if (sl >= nfixed) {
                    to_close[nc++] = h->load_slot(ctx, be, sl);
                    h->store_slot(ctx, be, sl,
                                  _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                }
            }
            if (op->flags != 0) {
                _PyMethodJit_BeEmitNodrainClosesPreservingExc(
                    be, to_close, nc, 1);
            }
            else {
                for (int k = 0; k < nc; k++) {
                    _PyMethodJit_BeClose(be, to_close[k]);
                }
            }
            return tw->m->failed ? -1 : 0;
        }
        case _PyJIT_TPL_PUBLISH_ITEMS: {
            if (!h->owned) {
                return 0;
            }
            _PyJitRef items = _PyMethodJit_TplArgRef(
                tw, be, TPL_ARG(t, op, 0), _PyJIT_REP_PTR);
            int n = (int)tw->opd[op->aux];
            if (n > MAX_PENDING) {
                tw->m->failed = 1;
                return -1;
            }
            /* Duplicate all n items up front, close any taken temporary source
             * before overwriting destinations, then publish and close each
             * destination sequentially so a finalizer on target k observes
             * targets k+1..n-1 unchanged and cannot invalidate remaining items. */
            int16_t dup_slot[MAX_PENDING];
            for (int k = 0; k < n; k++) {
                _PyJitRef item = _PyMethodJit_BeLoadAtOff(
                    be, items, (int64_t)((size_t)k * sizeof(PyValue)), _PyJIT_REP_WORD);
                _PyJitRef dup = _PyMethodJit_BeDup(be, item);
                int16_t ts = h->alloc_tpl(ctx);
                _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)ts), dup);
                dup_slot[k] = ts;
            }
            if (op->nargs > 1) {
                _PyJitRef own_src = _PyMethodJit_TplArgRef(
                    tw, be, TPL_ARG(t, op, 1), _PyJIT_REP_WORD);
                if (own_src != _PyJIT_NO_REF) {
                    h->close_val(ctx, be, own_src, 1);
                }
            }
            for (int k = 0; k < n; k++) {
                int sl = tpl_span_slot(t, tw->opd, wp, op->aux, k);
                _PyJitRef old = h->load_slot(ctx, be, sl);
                _PyJitRef nv = _PyMethodJit_BeLoadTpl(
                    be, jit_tpl_slot((uint16_t)dup_slot[k]), _PyJIT_REP_WORD);
                h->store_slot(ctx, be, sl, nv);
                h->close_val(ctx, be, old, 1);
            }
            return tw->m->failed ? -1 : 0;
        }
        case _PyJIT_TPL_TAKE_HOMES: {
            if (!h->owned) {
                return 0;
            }
            int n = (int)tw->opd[op->aux];
            for (int k = 0; k < n; k++) {
                int sl = tpl_span_slot(t, tw->opd, wp, op->aux, k);
                _PyJitRef v = h->load_slot(ctx, be, sl);
                h->store_slot(ctx, be, sl, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                if (*tw->nitems_old >= MAX_PENDING) {
                    tw->m->failed = 1;
                    return -1;
                }
                int16_t ts = h->alloc_tpl(ctx);
                _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)ts), v);
                tw->items_old_slot[(*tw->nitems_old)++] = ts;
            }
            return tw->m->failed ? -1 : 0;
        }
        case _PyJIT_TPL_CLOSE_ITEMS:
            if (h->owned) {
                for (int k = 0; k < *tw->nitems_old; k++) {
                    _PyJitRef old = _PyMethodJit_BeLoadTpl(
                        be, jit_tpl_slot((uint16_t)tw->items_old_slot[k]), _PyJIT_REP_WORD);
                    h->close_val(ctx, be, old, 1);
                }
                *tw->nitems_old = 0;
            }
            return tw->m->failed ? -1 : 0;
        case _PyJIT_TPL_ARGS_SPEND: {
            if (!h->owned) {
                return 0;
            }
            int operands = _PyIR_CallSlotOperands(wp[0]);
            uint32_t real_wlen = (uint32_t)_PyIR_WordLength(wp[0]);
            if (h->is_vframe && (operands < 0 || operands > 8)) {
                tw->m->failed = 1;
                return -1;
            }
            if (!h->is_vframe &&
                (_PyMethodCfg_IsCold(be->m, jit_block_id(be->bid)) ||
                 operands < 0 || operands > 8 ||
                 tw->w + real_wlen > tw->m->nwords ||
                 (operands > 0 &&
                  1u + (uint32_t)((operands - 1) / IR_OPERANDS_PER_WORD) >= real_wlen))) {
                *handled = 0;  /* Cold / >8 args: fall back to MJ_TERM_SPEND_ARGS */
                return 0;
            }
            int64_t kept = (op->aux == _PyJIT_TPL_NO_VALUE)
                ? -1 : (int64_t)tw->opd[op->aux];
            _PyJitRef to_close[8];
            int nc = 0;
            for (int oi = 0; oi < operands; oi++) {
                int sl = _PyIR_CallOperand(wp, oi);
                if (sl == kept || _PyIR_CallOperandIsLocal(wp, oi)) {
                    continue;
                }
                to_close[nc++] = h->load_slot(ctx, be, sl);
                h->store_slot(ctx, be, sl, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
            }
            for (int j = nc - 1; j >= 0; j--) {
                h->close_val(ctx, be, to_close[j], 1);
            }
            return tw->m->failed ? -1 : 0;
        }
        default:
            *handled = 0;
            return 0;
    }
}

int
_PyMethodJit_TplExpandHomeOp(MJTplWalk *tw, MJBlockEmit *be,
                             const _PyJitTplOp *op, int *handled)
{
    const MJHomeOps *h = tw->home;
    void *ctx = tw->home_ctx;
    const _PyJitTpl *t = tw->tpl;
    *handled = 1;
    switch (op->code) {
        case _PyJIT_TPL_POINT:
            return 0;
        case _PyJIT_TPL_CONST:
            h->def_val(ctx, be, op->dst,
                       _PyMethodJit_TplArgRef(tw, be, TPL_ARG(t, op, 0), op->rep));
            return tw->m->failed ? -1 : 0;
        case _PyJIT_TPL_COUNT:
            h->def_val(ctx, be, op->dst,
                       _PyMethodJit_BeConst(be, _PyJIT_REP_SIZE, (int64_t)tw->opd[op->aux]));
            return tw->m->failed ? -1 : 0;
        case _PyJIT_TPL_SLOT:
            h->def_val(ctx, be, op->dst,
                       _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)tw->opd[op->aux]));
            return tw->m->failed ? -1 : 0;
        case _PyJIT_TPL_VIEW: {
            _PyJitRef r = _PyMethodJit_TplArgRef(tw, be, TPL_ARG(t, op, 0), _PyJIT_REP_WORD);
            JitInsSpan bsp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
            if (r != _PyJIT_NO_REF && op->rep == _PyJIT_REP_PTR &&
                r < bsp.n && bsp.ins[r].rep == _PyJIT_REP_WORD) {
                PyObject *obj = NULL;
                if (wc_unwrap_const_obj_word(be->m, bsp, r, &obj)) {
                    r = _PyMethodJit_BeConst(
                        be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)obj);
                }
                else {
                    r = _PyMethodJit_BeEmitUnary(
                        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, r);
                }
            }
            h->def_val(ctx, be, op->dst, r);
            return tw->m->failed ? -1 : 0;
        }
        case _PyJIT_TPL_USE:
        case _PyJIT_TPL_HOME_OLD:
            h->def_val(ctx, be, op->dst, h->load_slot(ctx, be, (int)tw->opd[op->aux]));
            return tw->m->failed ? -1 : 0;
        case _PyJIT_TPL_HOME_WRITE:
            h->store_slot(ctx, be, (int)tw->opd[op->aux],
                          _PyMethodJit_TplArgRef(tw, be, TPL_ARG(t, op, 0), _PyJIT_REP_WORD));
            return tw->m->failed ? -1 : 0;
        case _PyJIT_TPL_TAKE: {
            int slot = (int)tw->opd[op->aux];
            _PyJitRef v = h->load_slot(ctx, be, slot);
            if (h->owned) {
                if (tw->opd_local[op->aux]) {
                    v = _PyMethodJit_BeDup(be, v);
                }
                else {
                    h->store_slot(ctx, be, slot,
                                  _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                }
            }
            h->def_val(ctx, be, op->dst, v);
            return tw->m->failed ? -1 : 0;
        }
        case _PyJIT_TPL_EVICT: {
            int slot = (int)tw->opd[op->aux];
            _PyJitRef v = h->load_slot(ctx, be, slot);
            if (h->owned) {
                h->store_slot(ctx, be, slot, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
            }
            h->def_val(ctx, be, op->dst, v);
            return tw->m->failed ? -1 : 0;
        }
        case _PyJIT_TPL_HOME_TAKE: {
            if (h->owned && !tw->opd_local[op->aux]) {
                int slot = (int)tw->opd[op->aux];
                _PyJitRef v = h->load_slot(ctx, be, slot);
                h->store_slot(ctx, be, slot, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                h->def_val(ctx, be, op->dst, v);
            }
            else {
                tw->cur_val[op->dst] = _PyJIT_NO_REF;
                tw->val_recipe[op->dst] = -1;
                if (!h->is_vframe && tw->val_slot[op->dst] >= 0) {
                    _PyMethodJit_BeStoreTpl(
                        be, jit_tpl_slot((uint16_t)tw->val_slot[op->dst]),
                        _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                }
            }
            return tw->m->failed ? -1 : 0;
        }
        case _PyJIT_TPL_HOME_CLEAR:
            if (h->owned && !tw->opd_local[op->aux]) {
                h->store_slot(ctx, be, (int)tw->opd[op->aux],
                              _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
            }
            return tw->m->failed ? -1 : 0;
        case _PyJIT_TPL_CLOSE:
            if (h->owned) {
                _PyJitRef v = _PyMethodJit_TplArgRef(
                    tw, be, TPL_ARG(t, op, 0), _PyJIT_REP_WORD);
                if (v != _PyJIT_NO_REF) {
                    h->close_val(ctx, be, v, 1);
                }
            }
            return tw->m->failed ? -1 : 0;
        case _PyJIT_TPL_RETIRE:
            if (h->owned) {
                _PyJitRef to_close[_PyJIT_MAX_ARGS];
                int nc = 0;
                for (int j = 0; j < op->nargs; j++) {
                    int oi = TPL_ARG(t, op, j)->index;
                    if (!tw->opd_local[oi]) {
                        int slot = (int)tw->opd[oi];
                        to_close[nc++] = h->load_slot(ctx, be, slot);
                        h->store_slot(ctx, be, slot,
                                      _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                    }
                }
                _PyMethodJit_BeEmitNodrainClosesPreservingExc(
                    be, to_close, nc, 1);
            }
            return tw->m->failed ? -1 : 0;
        default:
            return tpl_expand_span_home_op(tw, be, op, handled);
    }
}

static int
wc_expand_recipe(WordCtx *wc, MJBlockEmit *be, const _PyJitTplOp *op)
{
    MJTplWalk tw = wc_walk(wc);
    return _PyMethodJit_TplExpandRecipe(&tw, be, op);
}

static int
wc_expand_take_range(WordCtx *wc, MJBlockEmit *be, const _PyJitTplOp *op)
{
    _PyJitRef obj = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 0), _PyJIT_REP_PTR);
    if (op->flags == _PyJIT_TPL_NO_OPERAND) {
        /* Call arguments into child Frame.slots[dst_off..] */
        _PyJitRef dst_off = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 1), _PyJIT_REP_I64);
        _PyJitRef first = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 2), _PyJIT_REP_I64);
        _PyJitRef count = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 3), _PyJIT_REP_I64);
        JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
        _PyIRWord head_word = wc->m->words[wc->w];
        uint32_t real_wlen = (uint32_t)_PyIR_WordLength(head_word);
        int can_unroll = 0;
        int need_guard = 0;
        int64_t c_dst = 0, c_first = 0, c_count = 0;
        const _PyFbCall *cfb = NULL;
        if (!_PyMethodCfg_IsCold(be->m, jit_block_id(be->bid)) &&
            dst_off < sp.n && sp.ins[dst_off].op == _PyJIT_OP_core_Const) {
            c_dst = sp.ins[dst_off].imm;
            if (first < sp.n && count < sp.n &&
                sp.ins[first].op == _PyJIT_OP_core_Const &&
                sp.ins[count].op == _PyJIT_OP_core_Const) {
                c_first = sp.ins[first].imm;
                c_count = sp.ins[count].imm;
                can_unroll = 1;
            }
            else if (first < sp.n && count < sp.n &&
                     sp.ins[first].op == _PyJIT_OP_cache_Load &&
                     sp.ins[first].field == _PyJIT_FIELD_Callee_first &&
                     sp.ins[count].op == _PyJIT_OP_cache_Load &&
                     sp.ins[count].field == _PyJIT_FIELD_Callee_operands) {
                const _PyFbHeader *fh = word_fb_entry(wc);
                if (fh != NULL && fh->kind == FB_CALL) {
                    cfb = (const _PyFbCall *)fh;
                    int has_self = _PyIR_CallHasSelf(head_word);
                    int64_t total = (int64_t)IR_C(head_word);
                    int h = wc->m->winfo[wc->w].handler;
                    if (!has_self) {
                        c_first = 0;
                        c_count = total;
                        can_unroll = 1;
                        need_guard = 0;
                    }
                    else if (h == ROP_HANDLER_Call_BoundExact ||
                             h == ROP_HANDLER_Call_Init) {
                        c_first = 1;
                        c_count = total - 1;
                        can_unroll = (c_count >= 0);
                        need_guard = 0;
                    }
                    else {
                        c_first = (int64_t)cfb->callee.first;
                        c_count = (int64_t)cfb->callee.operands;
                        if ((c_first == 0 || c_first == 1) &&
                            c_first + c_count == total) {
                            can_unroll = 1;
                            need_guard = 1;
                        }
                    }
                }
            }
        }
        if (can_unroll && c_dst >= 0 && c_first >= 0 &&
            c_count >= 0 && c_count <= 8 &&
            wc->w + real_wlen <= wc->m->nwords &&
            (c_count == 0 ||
             1u + (uint32_t)((c_first + c_count - 1) / IR_OPERANDS_PER_WORD) < real_wlen)) {
            int32_t cont_bid = -1;
            if (need_guard) {
                const _PyJitTplArg *a0 = TPL_ARG(wc->tpl, op, 0);
                int16_t child_slot = -1;
                if (a0->kind == _PyJIT_TPLARG_VALUE && wc->val_slot[a0->index] >= 0) {
                    child_slot = wc->val_slot[a0->index];
                }
                else {
                    child_slot = alloc_tpl_slot(wc);
                    _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)child_slot), obj);
                }
                cont_bid = wc_split_block(wc, be);
                int32_t cold_bid = _PyMethodCfg_AddBlock(wc->m, -1, 1).v;
                if (cont_bid < 0 || cold_bid < 0) {
                    return -1;
                }
                _PyJitRef f_eq = _PyMethodJit_BeEmitBinop(
                    be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                    first, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, c_first));
                if (_PyMethodJit_BeEmitGuard(be, f_eq, cold_bid) < 0) {
                    return -1;
                }
                _PyJitRef c_eq = _PyMethodJit_BeEmitBinop(
                    be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                    count, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, c_count));
                if (_PyMethodJit_BeEmitGuard(be, c_eq, cold_bid) < 0) {
                    return -1;
                }
                MJBlockEmit cbe;
                _PyMethodJit_BeInit(&cbe, wc->m, cold_bid, wc->w, be->frame_phase, NULL);
                _PyJitRef c_child = _PyMethodJit_BeLoadTpl(&cbe, jit_tpl_slot((uint16_t)child_slot),
                                                  _PyJIT_REP_PTR);
                _PyJitRef fb_ref = _PyMethodJit_BeConst(&cbe, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)cfb);
                _PyJitRef ce_ref = _PyMethodJit_BeLoadFieldCached(
                    &cbe, fb_ref, JIT_FIELD(CallEntry_callee), _PyJIT_REP_PTR, -1);
                _PyJitRef c_first_ref = _PyMethodJit_BeLoadFieldCached(
                    &cbe, ce_ref, JIT_FIELD(Callee_first), _PyJIT_REP_I64, -1);
                _PyJitRef c_count_ref = _PyMethodJit_BeLoadFieldCached(
                    &cbe, ce_ref, JIT_FIELD(Callee_operands), _PyJIT_REP_I64, -1);
                _PyJitRef c_dst_ref = _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, c_dst);
                MJTermTakeArgs spec = {
                    .word = wc->w,
                    .child = c_child,
                    .dst_off = c_dst_ref,
                    .first = c_first_ref,
                    .count = c_count_ref,
                };
                _PyMethodCfg_SetTakeArgs(wc->m, jit_block_id(cbe.bid),
                                         jit_block_id(cont_bid), &spec);
            }
            const _PyIRWord *head = &wc->m->words[wc->w];
            for (int64_t i = 0; i < c_count; i++) {
                int idx = (int)(c_first + i);
                _PyIRWord ops = head[1 + idx / IR_OPERANDS_PER_WORD];
                int k = idx % IR_OPERANDS_PER_WORD;
                int local = (ops & (IR_F_LOCAL_A << k)) != 0;
                int slot = (int)((ops >> (16 + 12 * k)) & IR_FIELD_MAX);
                _PyJitRef v = _PyMethodJit_BeLoadHome(be, slot);
                if (local) {
                    v = _PyMethodJit_BeDup(be, v);
                }
                else {
                    _PyMethodJit_BeStoreHome(be, slot, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                }
                _PyMethodJit_BeInitField(be, obj, JIT_FIELD(Frame_slots), c_dst + i, v);
            }
            if (need_guard) {
                wc_term_jump(wc, be, cont_bid);
                wc_continue_in_block(wc, be, cont_bid);
            }
            return wc->m->failed ? -1 : 0;
        }
        int32_t cont_bid = wc_split_block(wc, be);
        if (cont_bid < 0) {
            return -1;
        }
        MJTermTakeArgs spec = {
            .word = wc->w,
            .child = obj,
            .dst_off = dst_off,
            .first = first,
            .count = count,
        };
        _PyMethodCfg_SetTakeArgs(wc->m, jit_block_id(be->bid),
                                 jit_block_id(cont_bid), &spec);
        wc_continue_in_block(wc, be, cont_bid);
        return 0;
    }
    /* Span TakeRange handled by _PyMethodJit_TplExpandHomeOp. */
    wc->m->failed = 1;
    return -1;
}

static void
wc_fill_poly_recipe(WordCtx *wc, MJBlockEmit *be, int use_recipe, int ridx,
                    _PyJitRef out_slot, const _PyJitRef *fvals, int nfields)
{
    if (use_recipe) {
        MJRecipe *rec = &wc->recipes[ridx];
        _PyMethodJit_PackAttrRecipeFields(rec->field, rec->cur_ref, rec->rep,
                                          &rec->n, fvals, nfields);
        for (int fi = 0; fi < nfields; fi++) {
            rec->tpl_slot[fi] = -1;
        }
    }
    else {
        for (int fi = 0; fi < nfields; fi++) {
            _PyMethodJit_BeInitField(be, out_slot,
                                     jit_field_from_raw((uint16_t)(_PyMethodJit_AttrRecipeFields[fi])),
                                     -1, fvals[fi]);
        }
    }
}

int
_PyMethodJit_BeEmitInlineShapeGuard(MJBlockEmit *be, _PyJitRef o_ref,
                                    _PyJitRef tp, _PyJitRef want_shape,
                                    int32_t bail_bid)
{
    _PyJitRef bsize = _PyMethodJit_BeLoadFieldCached(
        be, tp, JIT_FIELD(Type_basicsize), _PyJIT_REP_SIZE, -1);
    _PyJitRef iv = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, o_ref, bsize);
    _PyJitRef obj_shape = _PyMethodJit_BeLoadFieldCached(
        be, iv, JIT_FIELD(InlineValues_shape), _PyJIT_REP_I64, -1);
    _PyJitRef sh_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, obj_shape, want_shape);
    return _PyMethodJit_BeEmitGuard(be, sh_ok, bail_bid);
}

static int
emit_poly_snap_type_match(MJBlockEmit *be, _PyJitRef o_ref,
                          const _PyFbPolySnap *ps, int32_t bail_bid,
                          _PyJitRef *out_tp, _PyJitRef *out_ver,
                          _PyJitRef *out_zero, _PyJitRef m[FB_POLY_SIZE])
{
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, o_ref, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef ver = _PyMethodJit_BeLoadFieldCached(
        be, tp, JIT_FIELD(Type_version), _PyJIT_REP_I64, -1);
    _PyJitRef zero = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0);

    _PyJitRef any = _PyJIT_NO_REF;
    for (int i = 0; i < ps->count; i++) {
        m[i] = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            ver, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)ps->type_version[i]));
        any = (i == 0)
            ? m[i]
            : _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Or, _PyJIT_REP_I64, any, m[i]);
    }
    _PyJitRef hit = (ps->count == 1)
        ? m[0]
        : _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, any, zero);
    if (_PyMethodJit_BeEmitGuard(be, hit, bail_bid) < 0) {
        return -1;
    }
    *out_tp = tp;
    *out_ver = ver;
    *out_zero = zero;
    return 0;
}

static _PyJitRef
emit_poly_snap_select(MJBlockEmit *be, _PyJitRef zero, const _PyJitRef *m,
                      int count, uint8_t rep, const int64_t *vals)
{
    int all_same = 1;
    for (int i = 1; i < count; i++) {
        if (vals[i] != vals[0]) {
            all_same = 0;
            break;
        }
    }
    if (all_same) {
        return _PyMethodJit_BeConst(be, rep, vals[0]);
    }
    _PyJitRef acc = _PyJIT_NO_REF;
    for (int i = 0; i < count; i++) {
        _PyJitRef mask = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Sub, _PyJIT_REP_I64, zero, m[i]);
        _PyJitRef part = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_And, rep,
            _PyMethodJit_BeConst(be, rep, vals[i]), mask);
        acc = (i == 0)
            ? part
            : _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Or, rep, acc, part);
    }
    return acc;
}

int
_PyMethodJit_BeEmitPolySnapShapeProbe(MJBlockEmit *be, _PyJitRef o_ref,
                                      const _PyFbPolySnap *ps,
                                      int32_t bail_bid,
                                      _PyJitRef *out_ver,
                                      _PyJitRef *out_want_shape,
                                      _PyJitRef *out_slot_off)
{
    _PyJitRef tp, ver, zero, m[FB_POLY_SIZE];
    if (emit_poly_snap_type_match(be, o_ref, ps, bail_bid,
                                  &tp, &ver, &zero, m) < 0) {
        return -1;
    }
    int64_t shapes[FB_POLY_SIZE], offs[FB_POLY_SIZE];
    for (int i = 0; i < ps->count; i++) {
        shapes[i] = (int64_t)ps->aux[i];
        offs[i] = (int64_t)ps->offset[i];
    }
    _PyJitRef want_shape = emit_poly_snap_select(be, zero, m, ps->count, _PyJIT_REP_I64, shapes);
    _PyJitRef slot_off = emit_poly_snap_select(be, zero, m, ps->count, _PyJIT_REP_I64, offs);
    if (_PyMethodJit_BeEmitInlineShapeGuard(be, o_ref, tp, want_shape, bail_bid) < 0) {
        return -1;
    }
    if (out_ver != NULL) *out_ver = ver;
    if (out_want_shape != NULL) *out_want_shape = want_shape;
    if (out_slot_off != NULL) *out_slot_off = slot_off;
    return 0;
}

int
_PyMethodJit_BeEmitPolySnapProbe(MJBlockEmit *be, _PyJitRef o_ref,
                                 _PyFbPolyKind pkind,
                                 const _PyFbPolySnap *ps, int32_t bail_bid,
                                 uint16_t *dst_fields, _PyJitRef *dst_refs,
                                 uint8_t *dst_reps, int *dst_n)
{
    if (pkind == _PyFB_POLY_SHAPE) {
        _PyJitRef ver, want_shape, slot_off;
        if (_PyMethodJit_BeEmitPolySnapShapeProbe(be, o_ref, ps, bail_bid,
                                                  &ver, &want_shape, &slot_off) < 0) {
            return -1;
        }
        _PyJitRef fvals[5] = {
            ver, want_shape, slot_off,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, _Py_FB_READ_SHAPE),
            _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 1),
        };
        _PyMethodJit_PackAttrRecipeFields(dst_fields, dst_refs, dst_reps, dst_n, fvals, 5);
        return be->m->failed ? -1 : 0;
    }
    _PyJitRef tp, ver, zero, m[FB_POLY_SIZE];
    if (emit_poly_snap_type_match(be, o_ref, ps, bail_bid,
                                  &tp, &ver, &zero, m) < 0) {
        return -1;
    }
    if (pkind == _PyFB_POLY_INSTANCE) {
        int64_t offs[FB_POLY_SIZE];
        for (int i = 0; i < ps->count; i++) {
            offs[i] = (int64_t)ps->offset[i];
        }
        _PyJitRef slot_off = emit_poly_snap_select(be, zero, m, ps->count, _PyJIT_REP_I64, offs);
        _PyJitRef fvals[5] = {
            ver, zero, slot_off, zero,
            _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 1),
        };
        _PyMethodJit_PackAttrRecipeFields(dst_fields, dst_refs, dst_reps, dst_n, fvals, 5);
        return be->m->failed ? -1 : 0;
    }
    _PyJitRef vlayout;
    if (ps->all_values_layout >= 0) {
        vlayout = _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, ps->all_values_layout);
    }
    else {
        vlayout = zero;
        for (int i = 0; i < ps->count; i++) {
            if (!ps->values_layout[i]) {
                continue;
            }
            vlayout = (vlayout == zero)
                ? m[i]
                : _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Or, _PyJIT_REP_I64, vlayout, m[i]);
        }
        vlayout = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, vlayout, zero);
    }
    int64_t cvals[FB_POLY_SIZE];
    for (int i = 0; i < ps->count; i++) {
        cvals[i] = (int64_t)ps->class_value[i];
    }
    _PyJitRef cval = emit_poly_snap_select(be, zero, m, ps->count, _PyJIT_REP_WORD, cvals);
    _PyJitRef fvals[6] = {ver, zero, zero, zero, vlayout, cval};
    _PyMethodJit_PackAttrRecipeFields(dst_fields, dst_refs, dst_reps, dst_n, fvals, 6);
    return be->m->failed ? -1 : 0;
}

/* Rule 4: isolate #ifdef Py_SHAPES behind a static inline stub. */
static inline int
be_expand_poly_shape(WordCtx *wc, MJBlockEmit *be, _PyJitRef o_ref,
                     _PyJitRef tp, _PyJitRef ver, _PyJitRef poly_ptr,
                     _PyJitRef idx, _PyJitRef payload_base,
                     int32_t miss_bid, int use_recipe, int ridx,
                     _PyJitRef out_slot)
{
#ifdef Py_SHAPES
    _PyJitRef rk = _PyMethodJit_BeLoadU32At(
        be, payload_base,
        (int64_t)(offsetof(_PyFbPoly, payload) + offsetof(_PyFbPayload, read_kind)));
    _PyJitRef rk_want = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, _Py_FB_READ_SHAPE);
    _PyJitRef rk_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, rk, rk_want);
    if (_PyMethodJit_BeEmitGuard(be, rk_ok, miss_bid) < 0) {
        return -1;
    }
    _PyJitRef want_shape = _PyMethodJit_BeLoadFieldIndexed(
        be, poly_ptr, idx, JIT_FIELD(FbPoly_aux), _PyJIT_REP_I64);
    if (_PyMethodJit_BeEmitInlineShapeGuard(be, o_ref, tp, want_shape, miss_bid) < 0) {
        return -1;
    }
    _PyJitRef slot_off = _PyMethodJit_BeLoadFieldIndexed(
        be, poly_ptr, idx, JIT_FIELD(FbPoly_index), _PyJIT_REP_I64);
    _PyJitRef fvals[5] = {
        ver, want_shape, slot_off, rk_want,
        _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 1),
    };
    wc_fill_poly_recipe(wc, be, use_recipe, ridx, out_slot, fvals, 5);
    return 0;
#else
    (void)wc; (void)be; (void)o_ref; (void)tp; (void)ver;
    (void)poly_ptr; (void)idx; (void)payload_base;
    (void)miss_bid; (void)use_recipe; (void)ridx; (void)out_slot;
    Py_UNREACHABLE();
#endif
}

static int
be_expand_poly_instance(WordCtx *wc, MJBlockEmit *be,
                        _PyJitRef ver, _PyJitRef poly_ptr, _PyJitRef idx,
                        _PyJitRef zero, _PyJitRef one,
                        int32_t miss_bid, int use_recipe, int ridx,
                        _PyJitRef out_slot)
{
    (void)one;
    _PyJitRef h = _PyMethodJit_BeLoadFieldIndexed(
        be, poly_ptr, idx, JIT_FIELD(FbPoly_handler), _PyJIT_REP_I64);
    _PyJitRef is_shape = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        h, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, ROP_HANDLER_GetAttr_Shape));
    _PyJitRef is_inst = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        h, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, ROP_HANDLER_GetAttr_Instance));
    _PyJitRef h_ok_raw = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Or, _PyJIT_REP_I64, is_shape, is_inst);
    _PyJitRef h_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, h_ok_raw, zero);
    if (_PyMethodJit_BeEmitGuard(be, h_ok, miss_bid) < 0) {
        return -1;
    }
    _PyJitRef slot_off = _PyMethodJit_BeLoadFieldIndexed(
        be, poly_ptr, idx, JIT_FIELD(FbPoly_index), _PyJIT_REP_I64);
    _PyJitRef fvals[5] = {
        ver, zero, slot_off, zero,
        _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 1),
    };
    wc_fill_poly_recipe(wc, be, use_recipe, ridx, out_slot, fvals, 5);
    return 0;
}

/* Inline branchless 4-entry probe for fb.PolyShape, fb.PolyInstance, and
 * fb.PolyMethod.  Handled BEFORE wc_op_args so an inlined hit uses a
 * compile-time MJRecipe and avoids allocating & zero-initializing a
 * 32-byte stack AttrRecipe slot. */
static int
wc_expand_poly_cases(WordCtx *wc, MJBlockEmit *be, const _PyJitTplOp *op,
                     _PyFbPolyKind pkind, int cur_bi, int *out_inline_next)
{
    static_assert(FB_POLY_SIZE == 4, "inlined poly probe requires FB_POLY_SIZE == 4");
    static_assert(sizeof(_PyValueGuarded) == 8, "inlined poly probe requires 8-byte _PyValueGuarded");
    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
    const _PyJitTplEdge *e0 = TPL_EDGE(wc->tpl, op->aux + 0);
    int32_t miss_bid = wc_resolve_edge(wc, be, 0, op->aux + 1, NULL, NULL);
    if (miss_bid < 0) {
        return -1;
    }
    int inline_ok = (e0->block != _PyJIT_TPL_NO_BLOCK &&
                     !wc->tb_pure_miss[e0->block] &&
                     ((wc->tb_inline[e0->block] &&
                       wc->tb_inline_next[cur_bi] == (int16_t)e0->block) ||
                      wc->tb_taildup[e0->block]));
    int use_recipe = inline_ok && wc->nrecipes < MAX_RECIPES;
    int16_t p0 = -1;
    int32_t ok_bid = -1;
    if (!inline_ok) {
        ok_bid = wc_resolve_edge(wc, be, 0, op->aux + 0, &p0, NULL);
        if (ok_bid < 0) {
            return -1;
        }
    }
    _PyJitRef fb_ref = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 1), _PyJIT_REP_PTR);
    _PyJitRef o_ref = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 2), _PyJIT_REP_PTR);
    _PyJitRef out_slot = use_recipe ? _PyJIT_NO_REF : be_new_slot(be, info->out_size);
    if (wc->m->failed) {
        return -1;
    }
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, o_ref, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef ver = _PyMethodJit_BeLoadFieldCached(
        be, tp, JIT_FIELD(Type_version), _PyJIT_REP_I64, -1);
    _PyJitRef zero = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0);
    _PyJitRef ver_nz = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, ver, zero);
    if (_PyMethodJit_BeEmitGuard(be, ver_nz, miss_bid) < 0) {
        return -1;
    }
    _PyJitRef poly_off = _PyMethodJit_BeLoadFieldCached(
        be, fb_ref, JIT_FIELD(FbHeader_poly), _PyJIT_REP_I64, -1);
    _PyJitRef poly_nz = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, poly_off, zero);
    if (_PyMethodJit_BeEmitGuard(be, poly_nz, miss_bid) < 0) {
        return -1;
    }
    _PyFbBlock *fb_block = _PyIR_FbBlock(wc->m->words);
    _PyJitRef poly_arr_slot = _PyMethodJit_BeConst(
        be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&fb_block->poly);
    _PyJitRef poly_arr = _PyMethodJit_BeLoadAtOff(be, poly_arr_slot, 0, _PyJIT_REP_PTR);
    _PyJitRef poly_delta = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Sub, _PyJIT_REP_I64,
        poly_off, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)sizeof(_PyFbPoly)));
    _PyJitRef poly_ptr = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, poly_arr, poly_delta);

    /* Probe all 4 type_version entries branchlessly with first-match priority */
    _PyJitRef m[4];
    for (int i = 0; i < 4; i++) {
        _PyJitRef tv = _PyMethodJit_BeLoadFieldCached(
            be, poly_ptr, JIT_FIELD(FbPoly_type_version), _PyJIT_REP_I64, i);
        m[i] = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, tv, ver);
    }
    _PyJitRef m01 = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Or, _PyJIT_REP_I64, m[0], m[1]);
    _PyJitRef m23 = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Or, _PyJIT_REP_I64, m[2], m[3]);
    _PyJitRef any = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Or, _PyJIT_REP_I64, m01, m23);
    _PyJitRef any_hit = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, any, zero);
    if (_PyMethodJit_BeEmitGuard(be, any_hit, miss_bid) < 0) {
        return -1;
    }
    _PyJitRef one = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1);
    _PyJitRef p1 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
        m[1], _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Sub, _PyJIT_REP_I64, one, m[0]));
    _PyJitRef p2 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
        m[2], _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Sub, _PyJIT_REP_I64, one, m01));
    _PyJitRef m012 = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Or, _PyJIT_REP_I64, m01, m[2]);
    _PyJitRef p3 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
        m[3], _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Sub, _PyJIT_REP_I64, one, m012));
    _PyJitRef bit0 = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Or, _PyJIT_REP_I64, p1, p3);
    _PyJitRef bit1_raw = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Or, _PyJIT_REP_I64, p2, p3);
    _PyJitRef bit1 = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Shl, _PyJIT_REP_I64, bit1_raw, one);
    _PyJitRef idx = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Or, _PyJIT_REP_I64, bit0, bit1);

    int ridx = -1;
    if (use_recipe) {
        ridx = wc->nrecipes++;
        MJRecipe *rec = &wc->recipes[ridx];
        rec->n = 0;
        rec->cur_bid = be->bid;
        rec->flushed = 0;
    }
    if (pkind == _PyFB_POLY_INSTANCE) {
        if (be_expand_poly_instance(wc, be, ver, poly_ptr, idx,
                                    zero, one, miss_bid, use_recipe,
                                    ridx, out_slot) < 0) {
            return -1;
        }
    }
    else {
        _PyJitRef off16 = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Shl, _PyJIT_REP_I64,
            idx, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 4));
        _PyJitRef payload_base = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, poly_ptr, off16);
        if (pkind == _PyFB_POLY_SHAPE) {
            if (be_expand_poly_shape(wc, be, o_ref, tp, ver, poly_ptr, idx,
                                     payload_base, miss_bid, use_recipe, ridx,
                                     out_slot) < 0) {
                return -1;
            }
        }
        else {
            /* fb.PolyMethod */
            _PyJitRef h = _PyMethodJit_BeLoadFieldIndexed(
                be, poly_ptr, idx, JIT_FIELD(FbPoly_handler), _PyJIT_REP_I64);
            _PyJitRef vlayout = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                h, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, ROP_HANDLER_GetMethod_MethodValues));
            _PyJitRef cval = _PyMethodJit_BeLoadAtOff(
                be, payload_base,
                (int64_t)(offsetof(_PyFbPoly, payload) + offsetof(_PyFbPayload, class_value)),
                _PyJIT_REP_WORD);
            _PyJitRef fvals[6] = {ver, zero, zero, zero, vlayout, cval};
            wc_fill_poly_recipe(wc, be, use_recipe, ridx, out_slot, fvals, 6);
        }
    }
    if (inline_ok) {
        if (use_recipe) {
            const _PyJitTplBlock *tb = TPL_BLOCK(wc->tpl, e0->block);
            if (tb->nparams >= 1) {
                uint16_t pv0 = TPL_PARAM(wc->tpl, tb, 0);
                wc->val_recipe[pv0] = (int8_t)ridx;
                wc->cur_val[pv0] = _PyJIT_NO_REF;
            }
        }
        else {
            wc_bind_inline_edge(wc, be, op->aux + 0, out_slot);
        }
        *out_inline_next = e0->block;
        return wc->m->failed ? -1 : 0;
    }
    if (p0 >= 0) {
        _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)p0), out_slot);
    }
    wc_term_jump(wc, be, ok_bid);
    return wc->m->failed ? -1 : 0;
}

/* Inline fast path for frame.Unobserved(tstate, dying):
 * !_PyFrame_IsCold(dying) && tstate->last_profiled_frame != dying. */
static int
wc_expand_frame_unobserved(WordCtx *wc, MJBlockEmit *be, const _PyJitTplOp *op,
                           const _PyJitRef *args, int cur_bi,
                           int *out_inline_next)
{
    const _PyJitTplEdge *e0 = TPL_EDGE(wc->tpl, op->aux + 0);
    int32_t cold_bid = wc_resolve_edge(wc, be, 0, op->aux + 1, NULL, NULL);
    if (cold_bid < 0) {
        return -1;
    }
    int inline_ok = (e0->block != _PyJIT_TPL_NO_BLOCK &&
                     !wc->tb_pure_miss[e0->block] &&
                     ((wc->tb_inline[e0->block] &&
                       wc->tb_inline_next[cur_bi] == (int16_t)e0->block) ||
                      wc->tb_taildup[e0->block]));
    int32_t ok_bid = -1;
    if (!inline_ok) {
        ok_bid = wc_resolve_edge(wc, be, 0, op->aux + 0, NULL, NULL);
        if (ok_bid < 0) {
            return -1;
        }
    }
    _PyJitRef tstate_ref = args[0];
    _PyJitRef dying_ref = args[1];
    /* Guard 1: (dying->flags & _PyFRAME_F_COLD) == 0 */
    static_assert(sizeof(((_PyInterpreterFrame *)0)->flags) == 1,
                  "frame.Unobserved assumes 1-byte _PyInterpreterFrame.flags");
    _PyJitRef byte_val = _PyMethodJit_BeLoadFieldCached(
        be, dying_ref, JIT_FIELD(Frame_flags), _PyJIT_REP_I64, -1);
    _PyJitRef masked = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
        byte_val, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_PyFRAME_F_COLD));
    _PyJitRef not_cold = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        masked, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(be, not_cold, cold_bid) < 0) {
        return -1;
    }
    /* Guard 2: tstate->last_profiled_frame != dying */
    _PyJitRef lpf = _PyMethodJit_BeLoadAtOff(
        be, tstate_ref, (int64_t)offsetof(PyThreadState, last_profiled_frame),
        _PyJIT_REP_PTR);
    _PyJitRef not_prof = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, lpf, dying_ref);
    if (_PyMethodJit_BeEmitGuard(be, not_prof, cold_bid) < 0) {
        return -1;
    }
    if (inline_ok) {
        wc_bind_inline_edge(wc, be, op->aux + 0, _PyJIT_NO_REF);
        *out_inline_next = e0->block;
        return wc->m->failed ? -1 : 0;
    }
    wc_term_jump(wc, be, ok_bid);
    return wc->m->failed ? -1 : 0;
}

static int
wc_expand_cases(WordCtx *wc, MJBlockEmit *be, const _PyJitTplOp *op,
                int cur_bi, int *out_inline_next)
{
    *out_inline_next = -1;
    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];

    _PyFbPolyKind pkind = _PyJitOp_PolyKind(op->op);
    if (_PyJitOp_IsInlineCases(op->op) &&
        pkind != _PyFB_POLY_NONE && op->flags == 2 && op->nargs == 3 &&
        word_fb_entry(wc) != NULL) {
        const _PyJitTplEdge *e0 = TPL_EDGE(wc->tpl, op->aux + 0);
        const _PyJitTplEdge *e1 = TPL_EDGE(wc->tpl, op->aux + 1);
        if (e0->nargs == 0 && e1->nargs == 0) {
            return wc_expand_poly_cases(wc, be, op, pkind, cur_bi, out_inline_next);
        }
    }

    _PyJitRef args[_PyJIT_MAX_ARGS + 1];
    int64_t imm;
    _PyJitRef out_slot;
    int n = wc_op_args(wc, be, op, args, &imm, &out_slot);
    if (n < 0) {
        return -1;
    }

    if (info->lowering == _PyJIT_LOWER_MACHINE) {
        /* Checked ALU / FloatWord machine op: case 0 continues, non-0 jumps
         * via guard exit to case 1 (or INTERPRET for 3-case FloorDiv/Lshift). */
        const _PyJitTplEdge *e0 = TPL_EDGE(wc->tpl, op->aux + 0);
        int inline_ok = (e0->block != _PyJIT_TPL_NO_BLOCK &&
                         !wc->tb_pure_miss[e0->block] &&
                         ((wc->tb_inline[e0->block] &&
                           wc->tb_inline_next[cur_bi] == (int16_t)e0->block) ||
                          wc->tb_taildup[e0->block]));
        int16_t p0 = -1, s0 = -1;
        int32_t ok_bid = -1;
        if (!inline_ok) {
            ok_bid = wc_resolve_edge(wc, be, 0, op->aux + 0, &p0, &s0);
            if (ok_bid < 0) {
                return -1;
            }
        }
        int32_t fail_bid;
        if (info->ncases == 2 && info->cases[1] == _PyJIT_REP_NONE) {
            fail_bid = wc_resolve_edge(wc, be, 0, op->aux + 1, NULL, NULL);
        }
        else {
            fail_bid = wc->raw_miss_bid >= 0
                ? wc->raw_miss_bid
                : _PyMethodCfg_GetInterpretBlock(wc->m, wc->w).v;
        }
        if (fail_bid < 0) {
            return -1;
        }
        int g = _PyMethodCfg_AddGuard(wc->m, jit_block_id(be->bid),
                                      jit_block_id(fail_bid));
        if (g < 0) {
            return -1;
        }
        _PyJitIns ins = {
            .op = op->op,
            .rep = info->cases[0],
            .nargs = (uint8_t)n,
            .own = _PyJIT_OWN_NONE,
            .keeper = _PyJIT_NO_REF,
            .snap = (uint16_t)g,
            .imm = 0,
        };
        _PyJitRef r = _PyMethodJit_BeEmit(be, &ins, args);
        _PyMethodJit_BeRecordOpResult(be, op->op, info->cases[0], 0, 0, args, n, r);
        if (inline_ok) {
            wc_bind_inline_edge(wc, be, op->aux + 0, r);
            *out_inline_next = e0->block;
            return wc->m->failed ? -1 : 0;
        }
        if (p0 >= 0) {
            _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)p0), r);
        }
        wc_term_jump(wc, be, ok_bid);
        return wc->m->failed ? -1 : 0;
    }

    if (_PyJitOp_IsInlineCases(op->op) &&
        op->op == _PyJIT_OP_frame_Unobserved && op->flags == 2 && n == 2) {
        const _PyJitTplEdge *e0 = TPL_EDGE(wc->tpl, op->aux + 0);
        const _PyJitTplEdge *e1 = TPL_EDGE(wc->tpl, op->aux + 1);
        if (e0->nargs == 0 && e1->nargs == 0) {
            return wc_expand_frame_unobserved(wc, be, op, args, cur_bi, out_inline_next);
        }
    }

    /* Multi-way LOWER_CALL terminator (1..3 cases) */
    if (_PyMethodJit_NeedsIpBeforeCall(op->op)) {
        _PyMethodJit_BePublishIp(be);
    }
    int32_t succ[MJ_MAX_CASES];
    int16_t pslot[MJ_MAX_CASES];
    int16_t sslot[MJ_MAX_CASES];
    for (int i = 0; i < MJ_MAX_CASES; i++) {
        succ[i] = -1;
        pslot[i] = -1;
        sslot[i] = -1;
    }
    int ncases = op->flags;
    for (int ci = 0; ci < ncases; ci++) {
        succ[ci] = wc_resolve_edge(wc, be, 0, op->aux + ci, &pslot[ci], &sslot[ci]);
        if (succ[ci] < 0) {
            return -1;
        }
    }
    int cold_try_getattr = (wc->raw_miss_bid >= 0 &&
                            op->op == _PyJIT_OP_obj_ValueGetattr &&
                            _PyMethodJit_FindTryHandler(
                                wc->m, wc->w, PyExc_AttributeError) != NULL);
    int cold_try_setattr = (wc->raw_miss_bid >= 0 &&
                            op->op == _PyJIT_OP_obj_ValueSetattr &&
                            mj_should_expand_rich_fallback(wc->m, wc->w, 0));
    if (!wc->force_cold || cold_try_setattr || cold_try_getattr) {
        MJInlineSite site = mj_site_outer(wc->m, wc->w);
        if (cold_try_setattr) {
            site.handler = ROP_HANDLER_AttrWrite_Generic;
        }
        else if (cold_try_getattr) {
            site.handler = ROP_HANDLER_GetAttr_Generic;
        }
        int handled = _PyMethodJit_TryInlineCasesOp(
            &site, &wc->next_slot, be, op->op, args, n, ncases,
            word_fb_entry(wc), succ, pslot, sslot);
        if (handled != 0) {
            return handled < 0 ? -1 : 0;
        }
    }
    if (mj_op_needs_ip_for_alloc(op->op)) {
        _PyMethodJit_BePublishIp(be);
    }
    if (op->op == _PyJIT_OP_fb_Tick && wc->pending_record_call) {
        wc->pending_record_call = 0;
        if (!mj_should_elide_opt_feedback(wc->m)) {
            int32_t rec_bid = _PyMethodCfg_AddBlock(
                wc->m, -1,
                (uint8_t)_PyMethodCfg_IsCold(be->m, jit_block_id(be->bid))).v;
            if (rec_bid < 0) {
                return -1;
            }
            MJBlockEmit rec_be;
            _PyMethodJit_BeInit(&rec_be, wc->m, rec_bid, wc->w, be->frame_phase, NULL);
            _PyJitRef r_fn = _PyMethodJit_BeLoadTpl(&rec_be, jit_tpl_slot((uint16_t)wc->record_fn_slot), _PyJIT_REP_WORD);
            _PyJitRef r_fb = _PyMethodJit_BeLoadTpl(&rec_be, jit_tpl_slot((uint16_t)wc->record_fb_slot), _PyJIT_REP_PTR);
            _PyJitRef r_args[2] = {r_fn, r_fb};
            _PyJitIns r_ins = {
                .op = _PyJIT_OP_fb_RecordCallTarget,
                .rep = _PyJIT_REP_NONE,
                .nargs = 2,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
            };
            (void)_PyMethodJit_BeEmit(&rec_be, &r_ins, r_args);
            _PyMethodCfg_SetJump(wc->m, jit_block_id(rec_be.bid),
                                 jit_block_id(succ[0]));
            succ[0] = rec_bid;
        }
    }
#if !defined(Py_GIL_DISABLED)
    if (op->op == _PyJIT_OP_fb_Tick && n == 1 && ncases == 2 &&
        word_fb_entry(wc) != NULL) {
        const _PyFbHeader *fh = word_fb_entry(wc);
        uint16_t cur_cnt = FT_ATOMIC_LOAD_UINT16_RELAXED(
            fh->counter.value_and_backoff);
        if (fh == _PyIR_FbEntry(wc->m->words, IR_FB_SHARED) ||
            backoff_counter_is_unreachable(fh->counter) ||
            fh->state == FB_MEGA ||
            mj_should_elide_opt_feedback(wc->m) ||
            (wc->m->tier == MJ_TIER_OPT &&
             (cur_cnt & BACKOFF_MASK) >= MAX_BACKOFF)) {
            wc_term_jump(wc, be, succ[0]);
            return wc->m->failed ? -1 : 0;
        }
        static_assert(sizeof(fh->counter.value_and_backoff) == 2,
                      "fb.Tick inline assumes 16-bit backoff counter");
        wc_flush_recipes(wc, be);
        int32_t low_bid = _PyMethodCfg_AddBlock(wc->m, -1, 1).v;
        if (low_bid < 0) {
            return -1;
        }
        _PyJitRef fb_ptr = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)fh);
        _PyJitRef cur = _PyMethodJit_BeLoadFieldCached(
            be, fb_ptr, JIT_FIELD(FbHeader_counter), _PyJIT_REP_I64, -1);
        /* Fast path: cur >= (1 << BACKOFF_BITS) (value >= 1) decrements safely
         * without wrapping UNREACHABLE_BACKOFF (7) to 0xFFFF. Cold low_bid
         * splits UNREACHABLE_BACKOFF (quiet, no store) from 0..6 (due). */
        _PyJitRef dec_ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Le, _PyJIT_REP_BOOL,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1 << BACKOFF_BITS), cur);
        if (_PyMethodJit_BeEmitGuard(be, dec_ok, low_bid) < 0) {
            return -1;
        }
        _PyJitRef next = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Sub, _PyJIT_REP_I64,
            cur, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1 << BACKOFF_BITS));
        _PyJitRef sa[2] = {fb_ptr, next};
        (void)_PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_cache_Store, _PyJIT_REP_NONE,
            _PyJIT_FIELD_FbHeader_counter, -1, sa, 2);
        wc_term_jump(wc, be, succ[0]);

        MJBlockEmit lbe;
        _PyMethodJit_BeInit(&lbe, wc->m, low_bid, wc->w, be->frame_phase, NULL);
        _PyJitRef l_fb = _PyMethodJit_BeConst(
            &lbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)fh);
        _PyJitRef l_cur = _PyMethodJit_BeLoadFieldCached(
            &lbe, l_fb, JIT_FIELD(FbHeader_counter), _PyJIT_REP_I64, -1);
        _PyJitRef is_unreach = _PyMethodJit_BeEmitBinop(
            &lbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            l_cur, _PyMethodJit_BeConst(&lbe, _PyJIT_REP_I64, UNREACHABLE_BACKOFF));
        if (_PyMethodJit_BeEmitGuard(&lbe, is_unreach, succ[1]) < 0) {
            return -1;
        }
        _PyMethodCfg_SetJump(wc->m, jit_block_id(lbe.bid),
                             jit_block_id(succ[0]));
        return wc->m->failed ? -1 : 0;
    }
#endif
    wc_term_cases(wc, be, op->op, args, n, ncases,
                  _PyMethodPlan_NeedsDrainAfter(op->op),
                  out_slot, succ, pslot, sslot);
    return wc->m->failed ? -1 : 0;
}

/* Resolve a compile-time snapshot for GlobalRead.Module(_T) or
 * GlobalRead.Builtin(_T) from the triggering frame's watched dicts and
 * register the key hash on m->plan.globals_cell / m->plan.builtins_cell.
 * Shared by expand.c and inline_vframe.c. */
int
_PyMethodJit_PrepareBakedGlobal(MJMethod *m, PyCodeObject *code,
                                const _PyIRWord *words, uint32_t w,
                                int handler, int *out_is_builtin,
                                int *out_is_temp, PyValue *out_val)
{
    int is_builtin, is_temp;
    switch (handler) {
        case ROP_HANDLER_GlobalRead_Module_T:
            is_builtin = 0; is_temp = 1; break;
        case ROP_HANDLER_GlobalRead_Module:
            is_builtin = 0; is_temp = 0; break;
        case ROP_HANDLER_GlobalRead_Builtin_T:
            is_builtin = 1; is_temp = 1; break;
        case ROP_HANDLER_GlobalRead_Builtin:
            is_builtin = 1; is_temp = 0; break;
        default:
            return 0;
    }
    if (m->plan.compile_globals == NULL || !PyDict_CheckExact(m->plan.compile_globals)) {
        return 0;
    }
    if (is_builtin &&
        (m->plan.compile_builtins == NULL || !PyDict_CheckExact(m->plan.compile_builtins))) {
        return 0;
    }
    _PyIRWord word = words[w];
    uint32_t name_idx = IR_B(word);
    if (code->co_names == NULL || !PyTuple_Check(code->co_names) ||
        name_idx >= (uint32_t)PyTuple_GET_SIZE(code->co_names)) {
        return 0;
    }
    PyObject *name = _PyTrace_NameAt(code, name_idx);
    if (name == NULL || !PyUnicode_CheckExact(name)) {
        return 0;
    }
    Py_hash_t hash = PyUnstable_Unicode_GET_CACHED_HASH(name);
    if (hash == -1) {
        return 0;
    }
    _PyFbHeader *fh = _PyIR_FbEntry(words, IR_C(word));
    if (fh == NULL || fh->kind != FB_GLOBAL) {
        return 0;
    }
    const _PyFbGlobal *fb = (const _PyFbGlobal *)fh;
    if (fb->globals_version == 0) {
        return 0;
    }
    PyDictObject *gd = (PyDictObject *)m->plan.compile_globals;
    PyDictKeysObject *gk = gd->ma_keys;
    if (gd->ma_values != NULL || gk->dk_kind != DICT_KEYS_UNICODE ||
        gk->dk_version != fb->globals_version) {
        return 0;
    }
    PyDictKeysObject *target_keys = gk;
    if (is_builtin) {
        if (fb->builtins_version == 0) {
            return 0;
        }
        PyDictObject *bd = (PyDictObject *)m->plan.compile_builtins;
        PyDictKeysObject *bk = bd->ma_keys;
        if (bd->ma_values != NULL || bk->dk_kind != DICT_KEYS_UNICODE ||
            bk->dk_version != fb->builtins_version) {
            return 0;
        }
        int in_globals = _PyDict_Contains_KnownHash(m->plan.compile_globals, name, hash);
        if (in_globals != 0) {
            if (in_globals < 0) {
                PyErr_Clear();
            }
            return 0;
        }
        target_keys = bk;
    }
    if (fb->index >= (uint32_t)target_keys->dk_nentries) {
        return 0;
    }
    const PyDictUnicodeEntry *ep = &DK_UNICODE_ENTRIES(target_keys)[fb->index];
    if (ep->me_key != name) {
        return 0;
    }
    PyValue val = ep->me_value;
    if (PyValue_IsNull(val)) {
        return 0;
    }
    if (PyValue_IsObject(val) &&
        PyLazyImport_CheckExact(PyValue_AsKnownObjectBorrow(val))) {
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
            m->plan.builtins_cell = _PyMethodJit_AcquireDictCell(interp, m->plan.compile_builtins);
            if (m->plan.builtins_cell == NULL) {
                return 0;
            }
        }
        if (_PyMethodJit_DictCellAddKey(m->plan.builtins_cell, hash) < 0) {
            return 0;
        }
    }
    *out_is_builtin = is_builtin;
    if (out_is_temp != NULL) {
        *out_is_temp = is_temp;
    }
    *out_val = val;
    return 1;
}

static int
emit_dict_valid_guard(MJBlockEmit *be, const uint8_t *valid_ptr, int32_t miss_bid)
{
    _PyJitRef vptr = _PyMethodJit_BeConst(
        be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)valid_ptr);
    _PyJitRef vbyte = _PyMethodJit_BeLoadU8At(be, vptr, 0);
    _PyJitRef ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        vbyte, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    return _PyMethodJit_BeEmitGuard(be, ok, miss_bid);
}

/* Emit identity + watched-cell validity guards for baked globals/builtins.
 * Identity guards (Frame.funcobj -> Function.globals/builtins) branch to
 * id_miss_bid while watched-dict validity guards branch to valid_miss_bid;
 * separating them lets a non-rejoining identity exit preserve immutable
 * globals_checked / builtins_checked facts across cold validity rejoins. */
static int
emit_baked_global_guards_ex(MJBlockEmit *be, int is_builtin,
                            _PyJitRef func_ref, int32_t id_miss_bid,
                            int32_t valid_miss_bid)
{
    MJMethod *m = be->m;
    if (func_ref != _PyJIT_NO_REF) {
        _PyJitRef gdict = _PyMethodJit_BeLoadFieldCached(
            be, func_ref, JIT_FIELD(Function_globals), _PyJIT_REP_PTR, -1);
        _PyJitRef g_ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            gdict, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                        (int64_t)(uintptr_t)m->plan.compile_globals));
        if (_PyMethodJit_BeEmitGuard(be, g_ok, id_miss_bid) < 0 ||
            emit_dict_valid_guard(be, &m->plan.globals_cell->valid, valid_miss_bid) < 0) {
            return -1;
        }
        if (is_builtin) {
            _PyJitRef bdict = _PyMethodJit_BeLoadFieldCached(
                be, func_ref, JIT_FIELD(Function_builtins), _PyJIT_REP_PTR, -1);
            _PyJitRef b_ok = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                bdict, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                            (int64_t)(uintptr_t)m->plan.compile_builtins));
            if (_PyMethodJit_BeEmitGuard(be, b_ok, id_miss_bid) < 0 ||
                emit_dict_valid_guard(be, &m->plan.builtins_cell->valid, valid_miss_bid) < 0) {
                return -1;
            }
        }
        return 0;
    }

    MJEbbState *ebb = be->ebb;
    _PyJitRef frame = _PyMethodJit_BeFrame(be);
    if (ebb == NULL || !ebb->globals_checked) {
        _PyJitRef fn = _PyMethodJit_BeLoadFieldCached(
            be, frame, JIT_FIELD(Frame_funcobj), _PyJIT_REP_PTR, -1);
        _PyJitRef fg = _PyMethodJit_BeLoadFieldCached(
            be, fn, JIT_FIELD(Function_globals), _PyJIT_REP_PTR, -1);
        _PyJitRef eq = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            fg, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                     (int64_t)(uintptr_t)m->plan.compile_globals));
        if (_PyMethodJit_BeEmitGuard(be, eq, id_miss_bid) < 0) {
            return -1;
        }
        if (ebb != NULL) {
            ebb->globals_checked = 1;
        }
    }
    if (ebb == NULL || !ebb->globals_valid_ok) {
        if (emit_dict_valid_guard(be, &m->plan.globals_cell->valid, valid_miss_bid) < 0) {
            return -1;
        }
        if (ebb != NULL) {
            ebb->globals_valid_ok = 1;
        }
    }
    if (is_builtin) {
        if (ebb == NULL || !ebb->builtins_checked) {
            _PyJitRef fn = _PyMethodJit_BeLoadFieldCached(
                be, frame, JIT_FIELD(Frame_funcobj), _PyJIT_REP_PTR, -1);
            _PyJitRef fb_dict = _PyMethodJit_BeLoadFieldCached(
                be, fn, JIT_FIELD(Function_builtins), _PyJIT_REP_PTR, -1);
            _PyJitRef beq = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                fb_dict, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)m->plan.compile_builtins));
            if (_PyMethodJit_BeEmitGuard(be, beq, id_miss_bid) < 0) {
                return -1;
            }
            if (ebb != NULL) {
                ebb->builtins_checked = 1;
            }
        }
        if (ebb == NULL || !ebb->builtins_valid_ok) {
            if (emit_dict_valid_guard(be, &m->plan.builtins_cell->valid, valid_miss_bid) < 0) {
                return -1;
            }
            if (ebb != NULL) {
                ebb->builtins_valid_ok = 1;
            }
        }
    }
    return 0;
}

int
_PyMethodJit_EmitBakedGlobalGuards(MJBlockEmit *be, int is_builtin,
                                   _PyJitRef func_ref, int32_t miss_bid)
{
    return emit_baked_global_guards_ex(be, is_builtin, func_ref,
                                       miss_bid, miss_bid);
}

static int expand_template_word_ex(MJMethod *m, uint32_t w, int handler,
                                   int32_t entry_bid, uint8_t force_cold,
                                   int32_t raw_miss_bid, MJBlockEmit *ebb_be,
                                   uint32_t ebb_next_w, int *out_ebb_continued,
                                   int32_t next_override_bid);

static inline int
is_baked_global_handler(int handler)
{
    return handler == ROP_HANDLER_GlobalRead_Module_T ||
           handler == ROP_HANDLER_GlobalRead_Module ||
           handler == ROP_HANDLER_GlobalRead_Builtin_T ||
           handler == ROP_HANDLER_GlobalRead_Builtin;
}

static void
be_init_keep_baked_hints(MJBlockEmit *be, MJMethod *m, int32_t bid,
                         uint32_t w, MJEbbState *ebb)
{
    uint64_t mask = ebb != NULL ? ebb->baked_hint_mask : 0;
    uint64_t cfunc_mask = ebb != NULL ? ebb->cfunc_ml_mask : 0;
    int64_t vals[MJ_EBB_MAX_SLOTS];
    uint8_t builtins[MJ_EBB_MAX_SLOTS];
    const PyMethodDef *cfunc_vals[MJ_EBB_MAX_SLOTS];
    if (mask != 0) {
        memcpy(vals, ebb->baked_hint_val, sizeof(vals));
        memcpy(builtins, ebb->baked_hint_builtin, sizeof(builtins));
    }
    if (cfunc_mask != 0) {
        memcpy(cfunc_vals, ebb->cfunc_ml_val, sizeof(cfunc_vals));
    }
    _PyMethodJit_BeInit(be, m, bid, w, MJ_FRAME_LIVE, ebb);
    if (mask != 0) {
        ebb->baked_hint_mask = mask;
        memcpy(ebb->baked_hint_val, vals, sizeof(vals));
        memcpy(ebb->baked_hint_builtin, builtins, sizeof(builtins));
    }
    if (cfunc_mask != 0) {
        ebb->cfunc_ml_mask = cfunc_mask;
        memcpy(ebb->cfunc_ml_val, cfunc_vals, sizeof(cfunc_vals));
    }
}

static int
flush_baked_cold(MJMethod *m, MJBlockEmit *ebb_be, uint32_t w)
{
    if (ebb_be == NULL || ebb_be->ebb == NULL || ebb_be->ebb->baked_cold_bid < 0) {
        return 0;
    }
    int32_t cold_bid = ebb_be->ebb->baked_cold_bid;
    ebb_be->ebb->baked_cold_bid = -1;
    int32_t join_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (join_bid < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(m, jit_block_id(cold_bid), jit_block_id(join_bid));
    wc_term_word_exit(ebb_be, join_bid);
    be_init_keep_baked_hints(ebb_be, m, join_bid, w, ebb_be->ebb);
    return 0;
}

/* Emit a PyDict_Watch-guarded baked global/builtin read directly into the
 * current EBB, coalescing f_globals/f_builtins identity and 1-byte validity
 * checks across the EBB.  On guard failure (e.g. a mutable global changed its
 * value or f_globals differs), branches to a cold copy of the normal
 * GlobalRead.Module/Builtin template and rejoins the hot stream without
 * unpublishing the unit.  Returns 1 if handled, 0 to use generic template,
 * -1 on error. */
static int
try_expand_baked_global(MJMethod *m, uint32_t w, int handler,
                        MJBlockEmit *ebb_be, uint32_t ebb_next_w,
                        int *out_ebb_continued)
{
    int is_builtin = 0, is_temp = 0;
    PyValue baked = PyValue_NULL;
    if (!_PyMethodJit_PrepareBakedGlobal(m, m->code, m->words, w, handler,
                                         &is_builtin, &is_temp, &baked)) {
        return 0;
    }

    MJBlockEmit be = *ebb_be;
    _PyMethodJit_BeSetWord(&be, w);
    be.frame_phase = MJ_FRAME_LIVE;
    MJEbbState *ebb = be.ebb;
    if (ebb != NULL) {
        _PyMethodJit_EbbClearTpl(ebb);
    }

    uint32_t next_w = w + (uint32_t)_PyIR_WordLength(m->words[w]);
    int can_continue = (ebb_next_w != UINT32_MAX && next_w == ebb_next_w);
    int need_guard = (ebb == NULL || !ebb->globals_checked || !ebb->globals_valid_ok ||
                      (is_builtin && (!ebb->builtins_checked || !ebb->builtins_valid_ok)));
    int32_t prev_cold = (ebb != NULL) ? ebb->baked_cold_bid : -1;
    if (ebb != NULL) {
        ebb->baked_cold_bid = -1;
    }
    int want_rich_cold = mj_should_expand_rich_fallback(m, w, 0);
    int32_t join_bid = -1;
    int32_t fallback_bid = -1;
    int32_t next_cold_bid = -1;
    if (need_guard || prev_cold >= 0) {
        if (want_rich_cold || prev_cold >= 0) {
            int next_is_baked =
                want_rich_cold && can_continue && ebb != NULL &&
                is_baked_global_handler(m->winfo[next_w].handler) &&
                mj_should_expand_rich_fallback(m, next_w, 0) &&
                _PyJitIR_NIns(_PyMethodCfg_BlockIR(m, jit_block_id(be.bid))) < 520 &&
                _PyMethodCfg_NumGuards(m, jit_block_id(be.bid)) < MJ_MAX_BLOCK_GUARDS - 24;
            if (next_is_baked) {
                next_cold_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
                if (next_cold_bid < 0) {
                    return -1;
                }
            }
            else if (can_continue) {
                join_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
                if (join_bid < 0) {
                    return -1;
                }
            }
            fallback_bid = (prev_cold >= 0) ? prev_cold : _PyMethodCfg_AddBlock(m, -1, 1).v;
            if (fallback_bid < 0) {
                return -1;
            }
            int32_t cold_next = (next_cold_bid >= 0) ? next_cold_bid : join_bid;
            if (expand_template_word_ex(m, w, handler, fallback_bid, 1, -1,
                                        NULL, UINT32_MAX, NULL, cold_next) < 0) {
                return -1;
            }
        }
        else {
            fallback_bid = _PyMethodCfg_GetInterpretBlock(m, w).v;
            if (fallback_bid < 0) {
                return -1;
            }
        }
    }

    int32_t id_miss_bid = fallback_bid;
    if (ebb == NULL || !ebb->globals_checked ||
        (is_builtin && !ebb->builtins_checked)) {
        id_miss_bid = _PyMethodCfg_GetInterpretBlock(m, w).v;
        if (id_miss_bid < 0) {
            return -1;
        }
    }
    if (emit_baked_global_guards_ex(&be, is_builtin, _PyJIT_NO_REF,
                                    id_miss_bid, fallback_bid) < 0) {
        return -1;
    }

    int dst_slot = (int)IR_A(m->words[w]);
    _PyJitRef val = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(baked));
    _PyJitRef res = _PyMethodJit_BeDup(&be, val);
    if (is_temp) {
        _PyMethodJit_BeStoreHome(&be, dst_slot, res);
    }
    else {
        _PyJitRef old = _PyMethodJit_BeLoadHome(&be, dst_slot);
        _PyMethodJit_BeStoreHome(&be, dst_slot, res);
        _PyMethodJit_BeClose(&be, old);
    }

    if (ebb != NULL && dst_slot >= 0 && dst_slot < MJ_EBB_MAX_SLOTS) {
        ebb->baked_hint_mask |= (UINT64_C(1) << dst_slot);
        ebb->baked_hint_val[dst_slot] = (int64_t)_PyValue_Word(baked);
        ebb->baked_hint_builtin[dst_slot] = (uint8_t)is_builtin;
    }
    if (!is_temp && dst_slot >= 0 && dst_slot < 64 &&
        dst_slot < (int)m->exec->const_first &&
        m->plan.cfunc_ml_hint[dst_slot] == NULL &&
        PyValue_IsObject(baked))
    {
        PyObject *bo = PyValue_AsKnownObjectBorrow(baked);
        if (Py_IS_TYPE(bo, &PyCFunction_Type)) {
            PyCFunctionObject *cf = (PyCFunctionObject *)bo;
            if (cf->m_ml != NULL && cf->m_ml->ml_meth != NULL &&
                (_PyCFunction_GET_RAW_FLAGS(bo) & METH_VALUE) != 0)
            {
                m->plan.cfunc_ml_hint[dst_slot] = cf->m_ml;
            }
        }
    }

    if (next_cold_bid >= 0) {
        ebb->baked_cold_bid = next_cold_bid;
        if (out_ebb_continued != NULL) {
            *out_ebb_continued = 1;
        }
    }
    else if (join_bid >= 0) {
        wc_term_word_exit(&be, join_bid);
        be_init_keep_baked_hints(&be, m, join_bid, next_w, ebb);
        if (out_ebb_continued != NULL) {
            *out_ebb_continued = 1;
        }
    }
    else if (can_continue && be.bid == ebb_be->bid) {
        if (out_ebb_continued != NULL) {
            *out_ebb_continued = 1;
        }
    }
    else {
        int32_t next_bid = _PyMethodJit_TargetWordBlock(m, next_w);
        if (next_bid < 0) {
            return -1;
        }
        wc_term_word_exit(&be, next_bid);
    }
    *ebb_be = be;
    return m->failed ? -1 : 1;
}

/* Cold / >8-operand fallback for _PyJIT_TPL_ARGS_SPEND (inline unrolling
 * is shared in _PyMethodJit_TplExpandHomeOp). */
static int
wc_expand_args_spend_cold(WordCtx *wc, MJBlockEmit *be, const _PyJitTplOp *op)
{
    int64_t kept_slot = op->aux == _PyJIT_TPL_NO_VALUE
        ? -1 : (int64_t)wc->opd[op->aux];
    _PyMethodJit_BePublishIp(be);
    int32_t cont_bid = wc_split_block(wc, be);
    if (cont_bid < 0) {
        return -1;
    }
    _PyMethodCfg_SetSpendArgs(wc->m, jit_block_id(be->bid),
                              jit_block_id(cont_bid), wc->w, kept_slot);
    wc_continue_in_block(wc, be, cont_bid);
    return 0;
}

const MJTryHandlerInfo *
_PyMethodJit_FindTryHandler(const MJMethod *m, uint32_t py_word,
                            PyObject *exc_type)
{
    if (m == NULL || m->regions.try_handlers == NULL || m->regions.ntry_handlers == 0) {
        return NULL;
    }
    for (uint16_t i = 0; i < m->regions.ntry_handlers; i++) {
        const MJTryHandlerInfo *th = &m->regions.try_handlers[i];
        if (py_word >= th->try_start && py_word < th->try_end &&
            th->exc_type == (PyTypeObject *)exc_type)
        {
            if (th->target_w < m->nwords &&
                m->winfo[th->target_w].lowered &&
                m->winfo[th->target_w].entry_block >= 0) {
                return th;
            }
            return NULL;
        }
    }
    return NULL;
}

static PyValue
mj_try_elide_clear_counted(PyValue range_word)
{
    PyThreadState *tstate = _PyThreadState_GET();
    _PyInterpreterFrame *frame = tstate->current_frame;
    int64_t packed = PyValue_InlineInt64(range_word);
    int first_clear = (int)(packed & 0xFFFF);
    int nslots = (int)(packed >> 16);
    /* Only retire [first_clear, nslots) on the try-elide path if every
     * counted object stays at refcount >= 1 (zero deallocations, zero
     * finalizers/weakrefs/observers).  Otherwise roll back any decrements
     * and return PyValue_NULL so the JIT bails to fallback_bid with
     * frame->slots untouched, letting the real failing instruction construct
     * the exact exception before stack unwinding runs __del__. */
#ifdef Py_GIL_DISABLED
    for (int s = nslots - 1; s >= first_clear; s--) {
        PyValueBorrow v = PyValue_Borrow(frame->slots[s]);
        if (PyValue_RefcountOnObject(v)) {
            return PyValue_NULL;
        }
    }
#else
    for (int s = nslots - 1; s >= first_clear; s--) {
        PyValueBorrow v = PyValue_Borrow(frame->slots[s]);
        if (!PyValue_RefcountOnObject(v)) {
            continue;
        }
        PyObject *obj = PyValue_AsKnownObjectBorrow(v);
        if (_Py_IsImmortal(obj)) {
            continue;
        }
        if (Py_REFCNT(obj) <= 1) {
            for (int j = nslots - 1; j > s; j--) {
                PyValueBorrow prev = PyValue_Borrow(frame->slots[j]);
                if (!PyValue_RefcountOnObject(prev)) {
                    continue;
                }
                PyObject *pobj = PyValue_AsKnownObjectBorrow(prev);
                if (!_Py_IsImmortal(pobj)) {
                    Py_INCREF(pobj);
                }
            }
            return PyValue_NULL;
        }
        Py_DECREF(obj);
    }
#endif
    for (int s = nslots - 1; s >= first_clear; s--) {
        _PyFrame_WriteHome(frame, &frame->slots[s], PyValue_NULL);
    }
    return PyValue_FromInlineInt(1);
}

int32_t
_PyMethodJit_EmitTryElideBlock(MJMethod *m, uint32_t py_word, MJFramePhase phase,
                               const MJTryHandlerInfo *th, int32_t fallback_bid)
{
    static_assert(PY_MONITORING_EVENT_EXCEPTION_HANDLED ==
                  PY_MONITORING_EVENT_RAISE + 1,
                  "RAISE and EXCEPTION_HANDLED monitor tools must be adjacent");
    int32_t elide_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (elide_bid < 0) {
        return -1;
    }
    MJBlockEmit ebe;
    _PyMethodJit_BeInit(&ebe, m, elide_bid, py_word, phase, NULL);

    /* Guard watched globals/builtins so exc_type still binds to the exact
     * builtin exception class (KeyError / AttributeError / IndexError). */
    if (_PyMethodJit_EmitBakedGlobalGuards(&ebe, th->is_builtin,
                                           _PyJIT_NO_REF, fallback_bid) < 0) {
        return -1;
    }

    /* Bail to normal raising path if any local monitoring, tracing, or global
     * RAISE / EXCEPTION_HANDLED monitoring tool is active. */
    _PyJitRef code_ptr = _PyMethodJit_BeConst(
        &ebe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)m->code);
    _PyJitRef co_mon = _PyMethodJit_BeLoadAtOff(
        &ebe, code_ptr, (int64_t)offsetof(PyCodeObject, _co_monitoring),
        _PyJIT_REP_PTR);
    _PyJitRef no_comon = _PyMethodJit_BeEmitBinop(
        &ebe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        co_mon, _PyMethodJit_BeConst(&ebe, _PyJIT_REP_PTR, 0));
    if (_PyMethodJit_BeEmitGuard(&ebe, no_comon, fallback_bid) < 0) {
        return -1;
    }

    _PyJitRef tstate = _PyMethodJit_BeThread(&ebe);
    _PyJitRef tracing = _PyMethodJit_BeLoadU32At(
        &ebe, tstate, (int64_t)offsetof(PyThreadState, tracing));
    _PyJitRef no_trace = _PyMethodJit_BeEmitBinop(
        &ebe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        tracing, _PyMethodJit_BeConst(&ebe, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(&ebe, no_trace, fallback_bid) < 0) {
        return -1;
    }

    _PyJitRef interp = _PyMethodJit_BeLoadFieldCached(
        &ebe, tstate, JIT_FIELD(Thread_interp), _PyJIT_REP_PTR, -1);
    _PyJitRef exc_mon = _PyMethodJit_BeLoadU16At(
        &ebe, interp,
        (int64_t)offsetof(PyInterpreterState,
                          monitors.tools[PY_MONITORING_EVENT_RAISE]));
    _PyJitRef no_mon = _PyMethodJit_BeEmitBinop(
        &ebe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        exc_mon, _PyMethodJit_BeConst(&ebe, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(&ebe, no_mon, fallback_bid) < 0) {
        return -1;
    }

    /* Clear scratch slots [first_clear, nslots) ONLY when retiring them cannot
     * trigger any deallocation (no __del__, weakref callbacks, or observer
     * mutations).  If any scratch slot would reach refcount 0, bail cleanly to
     * fallback_bid BEFORE mutating frame->slots so the failing op constructs
     * the exact exception (args/name/obj) and fires RAISE before __del__ runs. */
    _PyJitRef zero_w = _PyMethodJit_BeConst(&ebe, _PyJIT_REP_WORD, 0);
    int nslots = _PyFrame_NumSlotsForCodeObject(m->code);
    if ((int)th->first_clear < nslots) {
        int nscratch = nslots - (int)th->first_clear;
        int32_t finish_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        int32_t slow_clear_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        if (finish_bid < 0 || slow_clear_bid < 0) {
            return -1;
        }
        if (nscratch <= 8) {
            _PyJitRef false_b = _PyMethodJit_BeConst(&ebe, _PyJIT_REP_BOOL, 0);
            for (int s = nslots - 1; s >= (int)th->first_clear; s--) {
                _PyJitRef oldv = _PyMethodJit_BeLoadHome(&ebe, s);
                _PyJitRef pres = _PyMethodJit_BeEmitUnary(
                    &ebe, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, oldv);
                _PyJitRef is_null = _PyMethodJit_BeEmitBinop(
                    &ebe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, pres, false_b);
                _PyJitRef nonnull = _PyMethodJit_BeEmitBinop(
                    &ebe, _PyJIT_OP_arith_Or, _PyJIT_REP_WORD, oldv, is_null);
                _PyJitRef uncounted = _PyMethodJit_BeEmitUnary(
                    &ebe, _PyJIT_OP_val_IsUncounted, _PyJIT_REP_BOOL, nonnull);
                if (_PyMethodJit_BeEmitGuard(&ebe, uncounted, slow_clear_bid) < 0) {
                    return -1;
                }
            }
            for (int s = nslots - 1; s >= (int)th->first_clear; s--) {
                _PyMethodJit_BeStoreHome(&ebe, s, zero_w);
            }
            _PyMethodCfg_SetJump(m, jit_block_id(ebe.bid),
                                 jit_block_id(finish_bid));
        }
        else {
            _PyMethodCfg_SetJump(m, jit_block_id(ebe.bid),
                                 jit_block_id(slow_clear_bid));
        }

        MJBlockEmit sbe;
        _PyMethodJit_BeInit(&sbe, m, slow_clear_bid, py_word, phase, NULL);
        int64_t packed = ((int64_t)nslots << 16) | (int64_t)th->first_clear;
        _PyJitRef call_args[2] = {
            _PyMethodJit_BeConst(&sbe, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)mj_try_elide_clear_counted),
            _PyMethodJit_BeConst(
                &sbe, _PyJIT_REP_WORD,
                (int64_t)_PyValue_Word(PyValue_FromInlineInt(packed))),
        };
        int32_t succs[2] = { finish_bid, fallback_bid };
        int16_t pslots[2] = { -1, -1 };
        _PyMethodCfg_SetCases(m, jit_block_id(slow_clear_bid),
                              _PyJIT_OP_call_CValue0,
                              call_args, 2, _PyJIT_NO_REF, 2, 0,
                              succs, pslots, NULL);

        MJBlockEmit fbe;
        _PyMethodJit_BeInit(&fbe, m, finish_bid, py_word, phase, NULL);
        if (th->copy_dst >= 0) {
            _PyJitRef srcv = _PyMethodJit_BeLoadHome(&fbe, th->copy_src);
            _PyJitRef dupv = _PyMethodJit_BeDup(&fbe, srcv);
            _PyMethodJit_BeStoreHome(&fbe, th->copy_dst, dupv);
        }
        _PyMethodCfg_SetJump(m, jit_block_id(finish_bid),
                             jit_block_id(m->winfo[th->target_w].entry_block));
        return m->failed ? -1 : elide_bid;
    }
    if (th->copy_dst >= 0) {
        _PyJitRef srcv = _PyMethodJit_BeLoadHome(&ebe, th->copy_src);
        _PyJitRef dupv = _PyMethodJit_BeDup(&ebe, srcv);
        _PyMethodJit_BeStoreHome(&ebe, th->copy_dst, dupv);
    }
    _PyMethodCfg_SetJump(m, jit_block_id(ebe.bid),
                         jit_block_id(m->winfo[th->target_w].entry_block));
    return m->failed ? -1 : elide_bid;
}

static int32_t
wc_try_index_elide_target(WordCtx *wc, MJBlockEmit *be, _PyJitRef cond)
{
    if (wc->force_cold || wc->raw_miss_bid >= 0) {
        return -1;
    }
    int h = _PyIR_DeclaredArm(wc->m->winfo[wc->w].handler);
    if (h != ROP_HANDLER_GetItem_ListIndex &&
        h != ROP_HANDLER_GetItem_TupleIndex) {
        return -1;
    }
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    if (cond >= sp.n || sp.ins[cond].op != _PyJIT_OP_arith_Lt ||
        sp.ins[cond].nargs != 2) {
        return -1;
    }
    const _PyJitRef *a = _PyJitSpan_Operands(sp, &sp.ins[cond]);
    _PyJitRef lhs = a[0], rhs = a[1];
    if (lhs >= sp.n || rhs >= sp.n) {
        return -1;
    }
    if (h == ROP_HANDLER_GetItem_ListIndex) {
        int is_neg_check = (sp.ins[rhs].op == _PyJIT_OP_core_Const &&
                            sp.ins[rhs].imm == 0);
        int is_len_check = (sp.ins[rhs].op == _PyJIT_OP_obj_LoadField &&
                            sp.ins[rhs].field == _PyJIT_FIELD_List_size);
        if (sp.ins[lhs].op != _PyJIT_OP_arith_FoldFromEnd ||
            !(is_neg_check || is_len_check)) {
            return -1;
        }
    }
    else {
        /* For TupleIndex, only !(index < Tuple.size) is guaranteed IndexError;
         * negative indices are valid and must go through normal miss. */
        if (sp.ins[lhs].op != _PyJIT_OP_val_IntIndex ||
            sp.ins[rhs].op != _PyJIT_OP_obj_LoadField ||
            sp.ins[rhs].field != _PyJIT_FIELD_Tuple_size) {
            return -1;
        }
    }
    const MJTryHandlerInfo *th = _PyMethodJit_FindTryHandler(
        wc->m, wc->w, PyExc_IndexError);
    if (th == NULL) {
        return -1;
    }
    int32_t miss_bid = _PyMethodCfg_GetMissBlock(wc->m, wc->w).v;
    if (miss_bid < 0) {
        return -1;
    }
    return _PyMethodJit_EmitTryElideBlock(
        wc->m, wc->w, be->frame_phase, th, miss_bid);
}

static int
wc_expand_branch(WordCtx *wc, MJBlockEmit *be, const _PyJitTplOp *op,
                 int cur_bi, int inline_steps, int *next_inline_bi)
{
    const _PyJitTpl *t = wc->tpl;
    int const_taken = wc->tb_branch_const[cur_bi];
    _PyJitRef cond = _PyJIT_NO_REF;
    if (const_taken < 0) {
        cond = wc_arg_ref(wc, be, TPL_ARG(t, op, 0), _PyJIT_REP_BOOL);
        JitInsSpan bsp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
        if (bsp.ins[cond].op == _PyJIT_OP_core_Const) {
            const_taken = bsp.ins[cond].imm != 0 ? 0 : 1;
        }
    }
    if (const_taken >= 0) {
        const _PyJitTplEdge *te = TPL_EDGE(t, op->aux + const_taken);
        if (te->block != _PyJIT_TPL_NO_BLOCK &&
            !wc->tb_pure_miss[te->block] &&
            inline_steps < t->nblocks &&
            (wc->tb_inline[te->block] || wc->tb_taildup[te->block] ||
             wc->tb_preds[te->block] == 1)) {
            wc_bind_inline_edge(wc, be, op->aux + const_taken, _PyJIT_NO_REF);
            *next_inline_bi = te->block;
            return 0;
        }
        int32_t bid = wc_resolve_edge(wc, be, 1, op->aux + const_taken, NULL, NULL);
        if (bid < 0) {
            return -1;
        }
        wc_term_jump(wc, be, bid);
        return 0;
    }
    const _PyJitTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
    const _PyJitTplEdge *e1 = TPL_EDGE(t, op->aux + 1);
    int e0_miss = (e0->block == _PyJIT_TPL_NO_BLOCK || wc->tb_pure_miss[e0->block]);
    int e1_miss = (e1->block == _PyJIT_TPL_NO_BLOCK || wc->tb_pure_miss[e1->block]);
    if (_PyMethodJit_WcIsInlineEdge(wc, cur_bi, op, 0) &&
        !e0_miss &&
        ((wc->tb_inline[e0->block] && wc->tb_inline_next[cur_bi] == (int16_t)e0->block) ||
         wc->tb_taildup[e0->block])) {
        int32_t miss_bid = e1_miss ? wc_try_index_elide_target(wc, be, cond) : -1;
        if (miss_bid < 0) {
            miss_bid = wc_resolve_edge(wc, be, 0, op->aux + 1, NULL, NULL);
        }
        if (miss_bid < 0 || _PyMethodJit_BeEmitGuard(be, cond, miss_bid) < 0) {
            return -1;
        }
        wc_bind_inline_edge(wc, be, op->aux + 0, _PyJIT_NO_REF);
        *next_inline_bi = e0->block;
        return 0;
    }
    if (_PyMethodJit_WcIsInlineEdge(wc, cur_bi, op, 1) &&
        !e1_miss &&
        ((wc->tb_inline[e1->block] && wc->tb_inline_next[cur_bi] == (int16_t)e1->block) ||
         wc->tb_taildup[e1->block])) {
        int32_t cold_bid = e0_miss ? wc_try_index_elide_target(wc, be, cond) : -1;
        if (cold_bid < 0) {
            cold_bid = wc_resolve_edge(wc, be, 0, op->aux + 0, NULL, NULL);
        }
        if (cold_bid < 0) {
            return -1;
        }
        _PyJitRef not_cond = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_SameBool, _PyJIT_REP_BOOL,
            cond, _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0));
        if (_PyMethodJit_BeEmitGuard(be, not_cond, cold_bid) < 0) {
            return -1;
        }
        wc_bind_inline_edge(wc, be, op->aux + 1, _PyJIT_NO_REF);
        *next_inline_bi = e1->block;
        return 0;
    }
    int32_t t_bid = e0_miss ? wc_try_index_elide_target(wc, be, cond) : -1;
    if (t_bid < 0) {
        t_bid = wc_resolve_edge(wc, be, 0, op->aux + 0, NULL, NULL);
    }
    int32_t f_bid = e1_miss ? wc_try_index_elide_target(wc, be, cond) : -1;
    if (f_bid < 0) {
        f_bid = wc_resolve_edge(wc, be, 0, op->aux + 1, NULL, NULL);
    }
    if (t_bid < 0 || f_bid < 0) {
        return -1;
    }
    wc_term_branch(wc, be, cond, t_bid, f_bid);
    return 0;
}

static int
wc_expand_exit(WordCtx *wc, MJBlockEmit *be, const _PyJitTplOp *op,
               int bi, const MJBlockEmit *ebb_be, uint32_t ebb_next_w,
               int *ebb_continued, int32_t next_override_bid)
{
    MJMethod *m = wc->m;
    const _PyJitTpl *t = wc->tpl;
    uint32_t w = wc->w;
    switch (op->aux) {
        case 0: {
            uint32_t next_w = w + wc->wlen;
            JitBlockId cur_bid = jit_block_id(be->bid);
            if (next_override_bid < 0 && next_w < m->nwords &&
                !_PyMethodCfg_IsCold(m, cur_bid) && !wc->has_drain_cases)
            {
                const _PyJitIR *cur_ir = _PyMethodCfg_BlockIR(m, cur_bid);
                JitInsSpan cur_sp = _PyJitIR_Span(cur_ir);
                if (cur_sp.n > 0) {
                    uint32_t last_k = cur_sp.n - 1;
                    if (cur_sp.ins[last_k].op == _PyJIT_OP_own_Close &&
                        _PyJitClose_MayInvokeDealloc(&cur_sp.ins[last_k]) &&
                        mj_close_ip_word(m, cur_ir, last_k, NULL, NULL) == (int32_t)w)
                    {
                        mj_tag_close_tail_resume(m, cur_bid, last_k, w, next_w);
                    }
                }
            }
            if (bi == 0 && ebb_be != NULL && ebb_next_w != UINT32_MAX &&
                next_w == ebb_next_w && !_PyMethodCfg_IsCold(m, cur_bid) &&
                !wc->has_drain_cases) {
                /* Straight-line EBB continuation: leave be->bid open for the
                 * next planned word (even if wc_continue_in_block advanced
                 * be->bid to a fresh hot continuation block). */
                *ebb_continued = 1;
                return 0;
            }
            int32_t next_bid;
            JitInsSpan cur_sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, cur_bid));
            if (next_override_bid >= 0) {
                next_bid = next_override_bid;
            }
            else if (_PyMethodCfg_IsCold(m, cur_bid) && cur_sp.n > 0 &&
                     cur_sp.ins[cur_sp.n - 1].op ==
                         _PyJIT_OP_frame_DrainFinalizers)
            {
                /* Cold observer-switch drain tail (e.g. Call.Bound* ^DrainSwitch):
                 * tag its DrainFinalizers loc with resume word next_w and exit
                 * directly to the interpreter at next_w instead of merging a
                 * runs_python edge back into the hot successor block. */
                if (be->frame_phase == MJ_FRAME_IP_PUBLISHED &&
                    next_w < m->nwords && next_w != w)
                {
                    _PyJitIR *mut_ir = _PyMethodCfg_BlockIRMut(m, cur_bid);
                    if (_PyJitIR_HasLocs(mut_ir)) {
                        JitLocId dl = mj_make_drain_loc(m, w, next_w);
                        if (dl != JIT_LOC_NONE) {
                            _PyJitIR_SetInsLoc(mut_ir, _PyJitIR_NIns(mut_ir) - 1, dl);
                        }
                    }
                }
                next_bid = _PyMethodCfg_GetInterpretBlock(m, next_w).v;
            }
            else {
                next_bid = _PyMethodJit_TargetWordBlock(m, next_w);
            }
            if (next_bid < 0) {
                return -1;
            }
            wc_term_word_exit(be, next_bid);
            if (next_override_bid < 0 && next_w < m->nwords &&
                wc->nexit_bids < MJ_MAX_TPL_BLOCKS) {
                wc->exit_bids[wc->nexit_bids] = be->bid;
                wc->exit_words[wc->nexit_bids] = next_w;
                wc->nexit_bids++;
            }
            return 0;
        }
        case 1: {
            uint32_t tw = (uint32_t)wc->opd[TPL_ARG(t, op, 0)->index];
            JitBlockId cur_bid = jit_block_id(be->bid);
            if (next_override_bid < 0 && tw < m->nwords &&
                !_PyMethodCfg_IsCold(m, cur_bid) && !wc->has_drain_cases)
            {
                const _PyJitIR *cur_ir = _PyMethodCfg_BlockIR(m, cur_bid);
                JitInsSpan cur_sp = _PyJitIR_Span(cur_ir);
                if (cur_sp.n > 0) {
                    uint32_t last_k = cur_sp.n - 1;
                    if (cur_sp.ins[last_k].op == _PyJIT_OP_own_Close &&
                        _PyJitClose_MayInvokeDealloc(&cur_sp.ins[last_k]) &&
                        mj_close_ip_word(m, cur_ir, last_k, NULL, NULL) == (int32_t)w)
                    {
                        mj_tag_close_tail_resume(m, cur_bid, last_k, w, tw);
                    }
                }
            }
            int32_t tgt_bid = _PyMethodJit_TargetWordBlock(m, tw);
            if (tgt_bid < 0) {
                return -1;
            }
            wc_term_word_exit(be, tgt_bid);
            if (next_override_bid < 0 && tw < m->nwords &&
                wc->nexit_bids < MJ_MAX_TPL_BLOCKS) {
                wc->exit_bids[wc->nexit_bids] = be->bid;
                wc->exit_words[wc->nexit_bids] = tw;
                wc->nexit_bids++;
            }
            return 0;
        }
        case _PyJIT_TPL_EXIT_RAISE: {
            const _PyJitTplArg *a0 = TPL_ARG(t, op, 0);
            const _PyJitTplArg *a1 = TPL_ARG(t, op, 1);
            uint32_t entry = (uint32_t)(a0->kind == _PyJIT_TPLARG_CONST
                ? wc->consts[a0->index] : (int64_t)wc->opd[a0->index]);
            uint8_t use_ip = (uint8_t)((a1->kind == _PyJIT_TPLARG_CONST
                ? wc->consts[a1->index] : (int64_t)wc->opd[a1->index]) != 0);
            _PyMethodCfg_SetExitRaise(m, jit_block_id(be->bid), w, entry, use_ip);
            return 0;
        }
        case _PyJIT_TPL_EXIT_REDIRECT:
            _PyMethodCfg_SetExitRedirect(m, jit_block_id(be->bid));
            return 0;
        case _PyJIT_TPL_EXIT_ENTER: {
            /* Publish caller's instr_ptr before switching to child frame */
            _PyMethodJit_BePublishIp(be);
            _PyJitRef child = wc_arg_ref(wc, be, TPL_ARG(t, op, 0), _PyJIT_REP_PTR);
            int h = m->winfo[w].handler;
            /* Only non-miss-copy expansions whose push helper always leaves
             * child->instr_ptr == child->ir_words (word 0, before Start.Frame)
             * may use entry_zero or fast_call.  Generic/plan/ex push helpers
             * (PushPython, PushPlan, PushPythonEx) and miss copies can fall
             * back to _PyFrame_InitEntryOwningCode, which runs InitImage and
             * advances child->instr_ptr past Start.Frame; treating those as
             * entry_zero would misread _PyCodeExec fields or re-run InitImage
             * and leak closure cells and constants. */
            int guaranteed_entry_zero = (
                wc->raw_miss_bid < 0 &&
                (h == ROP_HANDLER_Call_Exact ||
                 h == ROP_HANDLER_Call_BoundExact ||
                 h == ROP_HANDLER_Call_PolyExact ||
                 h == ROP_HANDLER_Call_Init ||
                 h == ROP_HANDLER_GetAttr_Property));
            uint8_t is_entry_zero = guaranteed_entry_zero ? 1 : 0;
            JitBlockId bid = jit_block_id(be->bid);
            _PyMethodCfg_SetExitDispatch(m, bid, child, _PyJIT_NO_REF, is_entry_zero);
            uint32_t ret_w = w + wc->wlen;
            int ret_lowered = (ret_w < m->nwords && m->winfo[ret_w].is_head &&
                               m->winfo[ret_w].lowered &&
                               m->winfo[ret_w].entry_block >= 0);
            if (m->tier == MJ_TIER_OPT && !_PyMethodCfg_IsCold(m, bid) &&
                guaranteed_entry_zero && ret_lowered &&
                (h != ROP_HANDLER_Call_Init ||
                 (m->words[w] & IR_F_LOCAL_B) == 0))
            {
                const _PyCodeExec *callee_exec =
                    (h == ROP_HANDLER_GetAttr_Property)
                        ? mj_resolve_property_exec(m->words, w)
                        : _PyMethodPlan_ResolveCallExec(m->words, w);
                if (callee_exec != NULL && !_PyMethodPlan_CodeCanFastEntry(callee_exec)) {
                    return 0;
                }
                /* Erase eager Frame.return_slot store on the caller frame;
                 * fast_call writes it lazily only on cold bail or tail-call
                 * fallback.  Keep Frame.return_pc live so _PyEval_RedirectFrames
                 * captures the true resume word (or IR_COMPLETE_HEAD) if
                 * monitoring/tracing arms while the fast_entry callee is active. */
                mj_erase_eager_return_slot(m, bid, be->frame);
                if (m->failed) {
                    return -1;
                }
                uint16_t dst_slot = (uint16_t)IR_A(m->words[w]);
                MJTermDispatch dp = *_PyMethodCfg_TermDispatch(m, bid);
                dp.fast_call = 1;
                dp.call_w = w;
                dp.ret_w = ret_w;
                dp.dst_slot = dst_slot;
                dp.aux_slot = UINT16_MAX;
                dp.bail_return_slot = dst_slot;
                /* Only attach direct_callee when the site baked an explicit
                 * exact-callee guard (wc_baked_exact_call); unguarded mutable
                 * feedback sites (GetAttr.Property, Call.Init, Call.PolyExact,
                 * or non-baked Call.Exact) must dispatch dynamically through
                 * the pushed child frame's exec->jit_fast_entry. */
                const _PyFbCall *baked = wc_baked_exact_call(wc);
                if (baked != NULL && baked->callee.exec != NULL &&
                    baked->callee.exec->code != NULL &&
                    _PyMethodPlan_CodeCanFastEntry(baked->callee.exec)) {
                    dp.direct_callee = baked->callee.exec->code->_co_exec;
                }
                if (h == ROP_HANDLER_Call_Init) {
                    dp.post_kind = MJ_FC_POST_INIT;
                    dp.aux_slot = (uint16_t)IR_B(m->words[w]);
                    dp.bail_return_slot = (uint16_t)_PyFrame_DiscardSlotForCodeObject(m->code);
                }
                else if (h == ROP_HANDLER_GetAttr_Property) {
                    dp.post_kind = MJ_FC_POST_PROPERTY;
                    dp.aux_slot = (m->words[w] & IR_F_LOCAL_B)
                        ? UINT16_MAX : (uint16_t)IR_B(m->words[w]);
                    dp.bail_return_slot = (uint16_t)_PyFrame_DiscardSlotForCodeObject(m->code);
                }
                else {
                    dp.post_kind = MJ_FC_POST_NORMAL;
                    mj_configure_fast_call_tuple2(
                        m, w, ret_w, dst_slot, callee_exec, &dp);
                }
                _PyMethodCfg_UpdateDispatch(m, bid, &dp);
            }
            return 0;
        }
        case _PyJIT_TPL_EXIT_RETURN: {
            _PyJitRef to_frame = wc_arg_ref(wc, be, TPL_ARG(t, op, 0), _PyJIT_REP_PTR);
            _PyJitRef to_pc = wc_arg_ref(wc, be, TPL_ARG(t, op, 1), _PyJIT_REP_PTR);
            _PyMethodCfg_SetExitDispatch(m, jit_block_id(be->bid), to_frame, to_pc, 0);
            return 0;
        }
        default:
            m->failed = 1;
            return -1;
    }
}

/* Return 1 if template block `bi` only checks observer/switch state or drains
 * finalizers and exits normally via _PyJIT_TPL_EXIT(0) (next word). */
static int
tpl_block_exits_next_only(const _PyJitTpl *t, int bi, int depth)
{
    if (bi < 0 || bi >= t->nblocks || depth > 4) {
        return 0;
    }
    const _PyJitTplBlock *tb = TPL_BLOCK(t, bi);
    if (tb->nops == 0) {
        return 0;
    }
    for (int k = 0; k < tb->nops; k++) {
        const _PyJitTplOp *op = TPL_OP(t, tb->ops + k);
        switch (op->code) {
            case _PyJIT_TPL_OP:
                if (op->op == _PyJIT_OP_thread_Load ||
                    op->op == _PyJIT_OP_arith_And ||
                    op->op == _PyJIT_OP_arith_Ne ||
                    op->op == _PyJIT_OP_arith_Eq ||
                    op->op == _PyJIT_OP_frame_DrainFinalizers)
                {
                    break;
                }
                return 0;
            case _PyJIT_TPL_CONST:
                break;
            case _PyJIT_TPL_EXIT:
                return op->aux == 0;
            case _PyJIT_TPL_GOTO: {
                const _PyJitTplEdge *ge = TPL_EDGE(t, op->aux);
                return tpl_block_exits_next_only(t, ge->block, depth + 1);
            }
            case _PyJIT_TPL_BRANCH: {
                const _PyJitTplEdge *e0 = TPL_EDGE(t, op->aux);
                const _PyJitTplEdge *e1 = TPL_EDGE(t, op->aux + 1);
                return tpl_block_exits_next_only(t, e0->block, depth + 1) &&
                       tpl_block_exits_next_only(t, e1->block, depth + 1);
            }
            default:
                return 0;
        }
    }
    return 0;
}

/* Hot-path pre-publish _PyJIT_TPL_CLOSE splitting: when a pre-publish close
 * (e.g. Call.Bound* spent callable `fn`) is followed by a simple scalar
 * publish tail (optional HOME_OLD, single HOME_WRITE from a spilled/const
 * value, POINT, optional old-dst CLOSE, and exit-next/SwitchPending), emit
 * the close with _PyJIT_CLOSE_NODRAIN and guard _PY_FINALIZERS_PENDING_BIT
 * into a cold block that drains finalizers while dst still holds its pre-op
 * value, then completes the publish and exits to the interpreter.  Keeping
 * draining closes off the hot path preserves PEA virtual allocations across
 * bound calls (e.g. len(t), len(lst)) while keeping exact finalizer order. */
static int
wc_try_emit_prepub_close_nodrain(WordCtx *wc, MJBlockEmit *be,
                                 const _PyJitTplBlock *tb, int op_idx,
                                 const _PyJitTplOp *op,
                                 int32_t next_override_bid)
{
    MJMethod *m = wc->m;
    const _PyJitTpl *t = wc->tpl;
    uint32_t next_w = wc->w + wc->wlen;
    JitBlockId cur_bid = jit_block_id(be->bid);
    if (_PyMethodCfg_IsCold(m, cur_bid) || next_override_bid >= 0 ||
        next_w >= m->nwords ||
        _PyMethodCfg_NumGuards(m, cur_bid) >= MJ_MAX_BLOCK_GUARDS - 16 ||
        tpl_block_is_exit_raise(t, tb))
    {
        return 0;
    }
    int has_old = 0, has_write = 0, has_point = 0, has_old_close = 0;
    uint16_t old_v = _PyJIT_TPL_NO_VALUE;
    int old_slot = -1, write_slot = -1;
    _PyJitTplArg write_arg = {0};
    for (int k = op_idx + 1; k < tb->nops; k++) {
        const _PyJitTplOp *ok = TPL_OP(t, tb->ops + k);
        if (ok->code == _PyJIT_TPL_HOME_OLD && !has_old && !has_write && !has_point) {
            has_old = 1;
            old_v = ok->dst;
            old_slot = (int)wc->opd[ok->aux];
        }
        else if (ok->code == _PyJIT_TPL_HOME_WRITE && !has_write && !has_point) {
            has_write = 1;
            write_slot = (int)wc->opd[ok->aux];
            write_arg = *TPL_ARG(t, ok, 0);
        }
        else if (ok->code == _PyJIT_TPL_POINT && has_write && !has_point) {
            has_point = 1;
        }
        else if (ok->code == _PyJIT_TPL_CLOSE && has_point && has_old &&
                 !has_old_close)
        {
            const _PyJitTplArg *ca = TPL_ARG(t, ok, 0);
            if (ca->kind != _PyJIT_TPLARG_VALUE || ca->index != old_v) {
                return 0;
            }
            has_old_close = 1;
        }
        else if (k == tb->nops - 1 && has_point &&
                 ok->code == _PyJIT_TPL_EXIT && ok->aux == 0)
        {
            /* Normal next-word exit */
        }
        else if (k == tb->nops - 1 && has_point &&
                 ok->code == _PyJIT_TPL_GOTO &&
                 tpl_block_exits_next_only(t, TPL_EDGE(t, ok->aux)->block, 0))
        {
            /* Normal SwitchPending -> exit-next tail */
        }
        else {
            return 0;
        }
    }
    if (!has_write || !has_point || has_old != has_old_close ||
        (has_old && old_slot != write_slot))
    {
        return 0;
    }
    if (write_arg.kind == _PyJIT_TPLARG_VALUE) {
        uint16_t vi = write_arg.index;
        if (wc->val_slot[vi] < 0 && wc->val_cstate[vi] != 1) {
            return 0;
        }
    }
    else if (write_arg.kind != _PyJIT_TPLARG_NULL) {
        return 0;
    }

    _PyJitRef v = wc_arg_ref(wc, be, TPL_ARG(t, op, 0), _PyJIT_REP_WORD);
    if (v == _PyJIT_NO_REF) {
        return 1;
    }
    uint32_t k0 = _PyJitIR_NIns(_PyMethodCfg_BlockIR(m, cur_bid));
    _PyMethodJit_BeCloseEx(be, v, 1);
    JitInsSpan cur_sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, cur_bid));
    int may_dealloc = 0;
    for (uint32_t k = k0; k < cur_sp.n; k++) {
        if (cur_sp.ins[k].op == _PyJIT_OP_own_Close &&
            _PyJitClose_MayInvokeDealloc(&cur_sp.ins[k]))
        {
            may_dealloc = 1;
            break;
        }
    }
    if (!may_dealloc) {
        return m->failed ? -1 : 1;
    }

    int32_t pre_drain_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t interp_next = _PyMethodCfg_GetInterpretBlock(m, next_w).v;
    if (pre_drain_bid < 0 || interp_next < 0) {
        return -1;
    }
    if (_PyMethodJit_BeEmitDrainFence(be, pre_drain_bid, 0) < 0) {
        return -1;
    }

    MJBlockEmit pdbe;
    _PyMethodJit_BeInit(&pdbe, m, pre_drain_bid, wc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&pdbe);
    _PyJitRef da[1] = {_PyMethodJit_BeThread(&pdbe)};
    (void)_PyMethodJit_BeEmitOp(&pdbe, _PyJIT_OP_frame_DrainFinalizers,
                                _PyJIT_REP_NONE, 0, 0, da, 1);
    _PyJitRef cold_old = has_old
        ? _PyMethodJit_BeLoadHome(&pdbe, write_slot) : _PyJIT_NO_REF;
    _PyJitRef cold_val;
    if (write_arg.kind == _PyJIT_TPLARG_NULL) {
        cold_val = _PyMethodJit_BeConst(&pdbe, _PyJIT_REP_WORD, 0);
    }
    else if (wc->val_cstate[write_arg.index] == 1) {
        cold_val = _PyMethodJit_BeConst(
            &pdbe, wc->val_rep[write_arg.index], wc->val_cval[write_arg.index]);
    }
    else {
        cold_val = _PyMethodJit_BeLoadTpl(
            &pdbe, jit_tpl_slot((uint16_t)wc->val_slot[write_arg.index]),
            wc->val_rep[write_arg.index]);
    }
    _PyMethodJit_BeStoreHome(&pdbe, write_slot, cold_val);
    if (has_old && has_old_close) {
        _PyMethodJit_BeCloseEx(&pdbe, cold_old, 1);
        JitLocScope dsc = {0};
        int pushed_drain = (wc->w != next_w && next_w < m->nwords);
        if (pushed_drain) {
            dsc = _PyJitLoc_Enter(&pdbe.loc, JIT_LOC_DRAIN, next_w);
        }
        (void)_PyMethodJit_BeEmitOp(&pdbe, _PyJIT_OP_frame_DrainFinalizers,
                                    _PyJIT_REP_NONE, 0, 0, da, 1);
        if (pushed_drain) {
            _PyJitLoc_Leave(&pdbe.loc, dsc);
        }
    }
    _PyMethodCfg_SetJump(m, jit_block_id(pre_drain_bid), jit_block_id(interp_next));
    return m->failed ? -1 : 1;
}

static int
wc_expand_block_op(WordCtx *wc, MJBlockEmit *be, const _PyJitTplBlock *tb,
                   int *op_idx, int bi, int cur_bi, int inline_steps,
                   int *next_inline_bi, const MJBlockEmit *ebb_be,
                   uint32_t ebb_next_w, int *ebb_continued,
                   int32_t next_override_bid)
{
    MJMethod *m = wc->m;
    const _PyJitTpl *t = wc->tpl;
    int i = *op_idx;
    const _PyJitTplOp *op = TPL_OP(t, tb->ops + i);
    if (op->code == _PyJIT_TPL_CLOSE) {
        if (tpl_block_is_exit_raise(t, tb)) {
            _PyJitRef v = wc_arg_ref(wc, be, TPL_ARG(t, op, 0), _PyJIT_REP_WORD);
            if (v != _PyJIT_NO_REF) {
                _PyMethodJit_BeEmitNodrainClosesPreservingExc(be, &v, 1, 1);
            }
            return m->failed ? -1 : 0;
        }
        int prc = wc_try_emit_prepub_close_nodrain(
            wc, be, tb, i, op, next_override_bid);
        if (prc != 0) {
            return prc < 0 ? -1 : 0;
        }
    }
    int handled = 0;
    MJTplWalk tw = wc_walk(wc);
    int hrc = _PyMethodJit_TplExpandHomeOp(&tw, be, op, &handled);
    if (handled) {
        return hrc;
    }
    switch (op->code) {
        case _PyJIT_TPL_OP: {
            const _PyJitTplOp *next_op = (i + 1 < tb->nops)
                ? TPL_OP(t, tb->ops + i + 1) : NULL;
            int op_rc = wc_expand_op(wc, be, tb, i, op, next_op);
            if (op_rc < 0) {
                return -1;
            }
            if (op_rc > 0) {
                (*op_idx)++;  /* consumed immediately-following GOTO */
            }
            return 0;
        }
        case _PyJIT_TPL_FB_LOAD:
            return wc_expand_fb_load(wc, be, op);
        case _PyJIT_TPL_RECIPE:
            return wc_expand_recipe(wc, be, op);
        case _PyJIT_TPL_DISCARD:
            wc_def_val(wc, be, op->dst,
                       _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                            (int64_t)_PyFrame_DiscardSlotForCodeObject(m->code)));
            return 0;
        case _PyJIT_TPL_TAKE_RANGE:
            return wc_expand_take_range(wc, be, op);
        case _PyJIT_TPL_ARGS_SPEND:
            return wc_expand_args_spend_cold(wc, be, op);
        case _PyJIT_TPL_CHECK: {
            _PyJitRef cond = wc_arg_ref(wc, be, TPL_ARG(t, op, 0), _PyJIT_REP_BOOL);
            JitInsSpan bsp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, jit_block_id(be->bid)));
            if (cond < bsp.n && bsp.ins[cond].op == _PyJIT_OP_core_Const) {
                if (bsp.ins[cond].imm != 0) {
                    m->stats.const_guards_folded++;
                    _PyMethodCfg_OrAnnotFlags(m, jit_block_id(be->bid),
                                              MJ_ANNOT_F_CONST_GUARD_FOLD);
                    return 0;  /* statically true guard */
                }
                int32_t miss_bid = wc->raw_miss_bid >= 0
                    ? wc->raw_miss_bid
                    : _PyMethodCfg_GetMissBlock(m, wc->w).v;
                if (miss_bid < 0) {
                    return -1;
                }
                wc_term_jump(wc, be, miss_bid);
                *op_idx = tb->nops;  /* stop expanding unreachable post-check body */
                return 0;
            }
            int32_t miss_bid = wc_try_index_elide_target(wc, be, cond);
            if (miss_bid < 0) {
                miss_bid = wc->raw_miss_bid >= 0
                    ? wc->raw_miss_bid
                    : _PyMethodCfg_GetMissBlock(m, wc->w).v;
            }
            if (miss_bid < 0) {
                return -1;
            }
            return _PyMethodJit_BeEmitGuard(be, cond, miss_bid) < 0 ? -1 : 0;
        }
        case _PyJIT_TPL_BRANCH:
            return wc_expand_branch(wc, be, op, cur_bi, inline_steps, next_inline_bi);
        case _PyJIT_TPL_CASES:
            return wc_expand_cases(wc, be, op, cur_bi, next_inline_bi);
        case _PyJIT_TPL_GOTO: {
            const _PyJitTplEdge *ge = TPL_EDGE(t, op->aux);
            if (ge->block != _PyJIT_TPL_NO_BLOCK &&
                !wc->tb_pure_miss[ge->block] &&
                inline_steps < t->nblocks &&
                ((wc->tb_inline[ge->block] &&
                  wc->tb_inline_next[cur_bi] == (int16_t)ge->block) ||
                 wc->tb_taildup[ge->block])) {
                wc_bind_inline_edge(wc, be, op->aux, _PyJIT_NO_REF);
                *next_inline_bi = ge->block;
                return 0;
            }
            int32_t tgt_bid = wc_resolve_edge(wc, be, 1, op->aux, NULL, NULL);
            if (tgt_bid < 0) {
                return -1;
            }
            wc_term_jump(wc, be, tgt_bid);
            return 0;
        }
        case _PyJIT_TPL_MISS:
            if (wc->raw_miss_bid < 0 && wc->tpl->ncands > 0) {
                _PyMethodCfg_SetExitInterpret(m, jit_block_id(be->bid), wc->w);
            }
            else {
                _PyMethodCfg_SetExitMiss(m, jit_block_id(be->bid), wc->w);
            }
            return 0;
        case _PyJIT_TPL_EXIT:
            return wc_expand_exit(wc, be, op, bi, ebb_be, ebb_next_w,
                                  ebb_continued, next_override_bid);
        default:
            m->failed = 1;
            return -1;
    }
}

static const PyMethodDef *
extract_module_attr_cfunc_ml(const WordCtx *wc, int handler,
                             const MJBlockEmit *ebb_be, int *out_dst_slot)
{
    int arm = _PyIR_DeclaredArm(handler);
    if (arm != ROP_HANDLER_GetAttr_Module &&
        arm != ROP_HANDLER_GetMethod_Module)
    {
        return NULL;
    }
    const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
    _PyIRWord word = wc->m->words[wc->w];
    uint32_t fields[4] = { IR_A(word), IR_B(word), IR_C(word), IR_D(word) };
    int dst_sl = -1;
    int obj_sl = -1;
    for (int i = 0; i < 4; i++) {
        uint8_t role = fmt->roles[i];
        if (role == _PyIR_ROLE_DST && dst_sl < 0) {
            dst_sl = (int)fields[i];
        }
        else if (role == _PyIR_ROLE_SRC && obj_sl < 0) {
            obj_sl = (int)fields[i];
        }
    }
    if (dst_sl < 0 || dst_sl >= MJ_EBB_MAX_SLOTS ||
        obj_sl < 0 || obj_sl >= MJ_EBB_MAX_SLOTS ||
        !(ebb_be->ebb->baked_hint_mask & (UINT64_C(1) << obj_sl)))
    {
        return NULL;
    }
    PyValueBorrow mv = { (uintptr_t)ebb_be->ebb->baked_hint_val[obj_sl] };
    const _PyFbHeader *fh = word_fb_entry(wc);
    if (!PyValue_IsObject(mv) || fh == NULL || fh->kind != FB_ATTR) {
        return NULL;
    }
    PyObject *mo = PyValue_AsKnownObjectBorrow(mv);
    const _PyFbAttr *afb = (const _PyFbAttr *)fh;
    if (!PyModule_CheckExact(mo) || afb->dict_version == 0) {
        return NULL;
    }
    PyObject *mdict = PyModule_GetDict(mo);
    if (mdict == NULL || !PyDict_CheckExact(mdict)) {
        return NULL;
    }
    PyDictObject *md = (PyDictObject *)mdict;
    PyDictKeysObject *dk = md->ma_keys;
    if (md->ma_values != NULL || dk->dk_kind != DICT_KEYS_UNICODE ||
        dk->dk_version != afb->dict_version ||
        afb->index >= (uint32_t)dk->dk_nentries)
    {
        return NULL;
    }
    PyValueBorrow av = PyValue_Borrow(
        DK_UNICODE_ENTRIES(dk)[afb->index].me_value);
    if (!PyValue_IsObject(av)) {
        return NULL;
    }
    PyObject *ao = PyValue_AsKnownObjectBorrow(av);
    if (!Py_IS_TYPE(ao, &PyCFunction_Type)) {
        return NULL;
    }
    PyCFunctionObject *cf = (PyCFunctionObject *)ao;
    if (cf->m_ml == NULL || cf->m_ml->ml_meth == NULL ||
        (_PyCFunction_GET_RAW_FLAGS(ao) & METH_VALUE) == 0)
    {
        return NULL;
    }
    *out_dst_slot = dst_sl;
    return cf->m_ml;
}

static void
mark_pre_deliver_tpl_blocks(const _PyJitTpl *t, int deliver_bi,
                            uint8_t pre_deliver[MJ_MAX_TPL_BLOCKS])
{
    int q[MJ_MAX_TPL_BLOCKS];
    int qh = 0, qt = 0;
    if (deliver_bi != 0) {
        pre_deliver[0] = 1;
        q[qt++] = 0;
    }
    while (qh < qt) {
        int cur = q[qh++];
        const _PyJitTplBlock *ctb = TPL_BLOCK(t, cur);
        for (int oi = 0; oi < ctb->nops; oi++) {
            const _PyJitTplOp *op = TPL_OP(t, ctb->ops + oi);
            int ne = 0;
            if (op->code == _PyJIT_TPL_GOTO) {
                ne = 1;
            }
            else if (op->code == _PyJIT_TPL_BRANCH) {
                ne = 2;
            }
            else if (op->code == _PyJIT_TPL_CASES) {
                ne = op->flags;
            }
            for (int ei = 0; ei < ne; ei++) {
                int tgt = TPL_EDGE(t, op->aux + ei)->block;
                if (tgt >= 0 && tgt < t->nblocks &&
                    tgt != deliver_bi && !pre_deliver[tgt])
                {
                    pre_deliver[tgt] = 1;
                    q[qt++] = tgt;
                }
            }
        }
    }
}

/* Share ^Deliver / ^Drain across ordinary hot Return.Empty sites in
 * multi-return methods: ^Deliver executes after the frame is retired
 * and carries only (caller, retval) in tpl_slots (p0, p1). */
static int
try_reuse_shared_ret_deliver(WordCtx *wc, int handler, uint8_t force_cold,
                             int32_t raw_miss_bid, int32_t entry_bid)
{
    MJMethod *m = wc->m;
    const _PyJitTpl *t = wc->tpl;
    if (handler != ROP_HANDLER_Return_Empty || !m->plan.enable_shared_ret_tails ||
        force_cold || raw_miss_bid >= 0 ||
        _PyMethodCfg_IsCold(m, jit_block_id(entry_bid)) ||
        t->nblocks > MJ_MAX_TPL_BLOCKS)
    {
        return 0;
    }
    int deliver_bi = -1;
    int16_t dp0 = -1, dp1 = -1;
    for (int bi = 0; bi < t->nblocks; bi++) {
        const _PyJitTplBlock *tb = TPL_BLOCK(t, bi);
        if (tb->nparams == 2 && wc->tb_block[bi] >= 0 &&
            !_PyMethodCfg_IsCold(m, jit_block_id(wc->tb_block[bi])) &&
            wc->tb_reach[bi] && !wc->tb_pure_miss[bi] &&
            !wc->tb_inline[bi] && !wc->tb_no_standalone[bi] &&
            wc->tb_retired[bi])
        {
            dp0 = wc->val_slot[TPL_PARAM(t, tb, 0)];
            dp1 = wc->val_slot[TPL_PARAM(t, tb, 1)];
            if (dp0 >= 0 && dp1 >= 0) {
                deliver_bi = bi;
                break;
            }
        }
    }
    if (deliver_bi < 0) {
        return 0;
    }
    if (m->plan.shared_ret_deliver_bid_plus1 == 0) {
        m->plan.shared_ret_deliver_bid_plus1 = wc->tb_block[deliver_bi] + 1;
        m->plan.shared_ret_deliver_p0 = dp0;
        m->plan.shared_ret_deliver_p1 = dp1;
        return 0;
    }
    if (dp0 != m->plan.shared_ret_deliver_p0 || dp1 != m->plan.shared_ret_deliver_p1) {
        return 0;
    }
    /* Redirect ^Deliver to the shared block and skip re-emitting
     * ^Deliver and any template blocks only reachable via it. */
    wc->tb_block[deliver_bi] = m->plan.shared_ret_deliver_bid_plus1 - 1;
    uint8_t pre_deliver[MJ_MAX_TPL_BLOCKS] = {0};
    mark_pre_deliver_tpl_blocks(t, deliver_bi, pre_deliver);
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!pre_deliver[bi]) {
            wc->tb_no_standalone[bi] = 1;
        }
    }
    return 1;
}

static int
wc_term_is_frame_exit_or_fence(const MJMethod *m, JitBlockId bid)
{
    MJTermKind term = _PyMethodCfg_TermKind(m, bid);
    switch (term) {
        case MJ_TERM_EXIT_INTERPRET:
        case MJ_TERM_EXIT_MISS:
        case MJ_TERM_EXIT_RAISE:
        case MJ_TERM_EXIT_REDIRECT:
        case MJ_TERM_MATERIALIZE:
        case MJ_TERM_GEN_SUSPEND:
        case MJ_TERM_GEN_RETURN:
        case MJ_TERM_EXIT_DISPATCH:
            return 1;
        case MJ_TERM_CASES:
            return _PyMethodCfg_TermCases(m, bid)->call_op == _PyJIT_OP_frame_EndPoll;
        case MJ_TERM_JUMP:
            return _PyMethodCfg_FastDrainAfter(m, bid) != 0 ||
                   _PyMethodCfg_FastRet(m, bid).kind != 0;
        default:
            return 0;
    }
}

static int
wc_block_is_internal(const WordCtx *wc, JitBlockId tgt,
                     uint32_t first_new_bid, uint32_t end_bid,
                     int32_t next_override_bid)
{
    const MJMethod *m = wc->m;
    if (tgt.v < (int32_t)first_new_bid || (uint32_t)tgt.v >= end_bid ||
        tgt.v == next_override_bid || _PyMethodCfg_PyWord(m, tgt) >= 0)
    {
        return 0;
    }
    /* _PyMethodCfg_GetInterpretBlock(m, next_w) lazily allocates interpret
     * blocks for unlowered successor words (e.g. Raise.Throw) inside
     * [first_new_bid, end_bid) with py_word == -1 and u.exit.word == next_w.
     * Treat any exit block tagged for a different Python word as external. */
    MJTermKind term = _PyMethodCfg_TermKind(m, tgt);
    if (term == MJ_TERM_EXIT_INTERPRET &&
        _PyMethodCfg_TermExit(m, tgt)->word != wc->w)
    {
        return 0;
    }
    if (term == MJ_TERM_EXIT_RAISE &&
        _PyMethodCfg_TermExitRaise(m, tgt)->word != wc->w)
    {
        return 0;
    }
    return 1;
}

/* Return 1 only when `tgt` is a same-word frame-exit/fence block (or an empty
 * same-word exit stub like raw_miss_bid) that safely absorbs a pending observer
 * fence without crossing into another Python word. */
static int
wc_target_is_same_word_exit_or_fence(const WordCtx *wc, JitBlockId tgt,
                                     int is_internal, int32_t next_override_bid)
{
    const MJMethod *m = wc->m;
    if (!wc_term_is_frame_exit_or_fence(m, tgt)) {
        return 0;
    }
    if (is_internal) {
        return 1;
    }
    if (_PyMethodCfg_PyWord(m, tgt) >= 0 || tgt.v == next_override_bid) {
        return 0;
    }
    if (_PyJitIR_Span(_PyMethodCfg_BlockIR(m, tgt)).n != 0) {
        return 0;
    }
    MJTermKind term = _PyMethodCfg_TermKind(m, tgt);
    if (term == MJ_TERM_EXIT_MISS) {
        return 1;
    }
    if (term == MJ_TERM_EXIT_INTERPRET) {
        return _PyMethodCfg_TermExit(m, tgt)->word == wc->w;
    }
    if (term == MJ_TERM_EXIT_RAISE) {
        return _PyMethodCfg_TermExitRaise(m, tgt)->word == wc->w;
    }
    return 0;
}

static uint32_t
wc_find_exit_word(const WordCtx *wc, int32_t bid)
{
    for (int ei = 0; ei < wc->nexit_bids; ei++) {
        if (wc->exit_bids[ei] == bid) {
            return wc->exit_words[ei];
        }
    }
    return UINT32_MAX;
}

static uint32_t
wc_resume_word_for_target(const WordCtx *wc, JitBlockId tgt)
{
    int32_t tpw = _PyMethodCfg_PyWord(wc->m, tgt);
    if (tpw >= 0 && (uint32_t)tpw < wc->m->nwords) {
        return (uint32_t)tpw;
    }
    MJTermKind term = _PyMethodCfg_TermKind(wc->m, tgt);
    if (term == MJ_TERM_EXIT_INTERPRET || term == MJ_TERM_EXIT_MISS) {
        uint32_t ew = _PyMethodCfg_TermExit(wc->m, tgt)->word;
        if (ew < wc->m->nwords) {
            return ew;
        }
    }
    uint32_t next_w = wc->w + wc->wlen;
    return (next_w < wc->m->nwords) ? next_w : wc->w;
}

static int32_t
wc_make_cold_fence_tramp(MJMethod *m, JitBlockId tgt_bid,
                         uint32_t origin_w, uint32_t resume_w)
{
    JitBlockId tramp = _PyMethodCfg_AddBlock(m, -1, 1);
    if (!jit_block_is_valid(tramp)) {
        return -1;
    }
    _PyMethodCfg_SetJump(m, tramp, tgt_bid);
    _PyMethodCfg_SetFastDrainAfter(m, tramp, 1);
    _PyMethodCfg_SetTermLoc(m, tramp, mj_make_drain_loc(m, origin_w, resume_w));
    return m->failed ? -1 : tramp.v;
}

/* Clone a guard-free MJ_TERM_JUMP publish block into a cold copy carrying
 * fast_drain_after=1 so cold TryInline* fallbacks divert on newly armed
 * monitoring/f_trace without adding an observer check to the hot fast path. */
static int32_t
wc_clone_simple_jump_with_fence(MJMethod *m, JitBlockId src_bid,
                                uint32_t origin_w, uint32_t resume_w)
{
    JitBlockId dst_bid = _PyMethodCfg_AddBlock(m, -1, 1);
    if (!jit_block_is_valid(dst_bid)) {
        return -1;
    }
    const _PyJitIR *src_ir = _PyMethodCfg_BlockIR(m, src_bid);
    _PyJitIR *dst_ir = _PyMethodCfg_BlockIRMut(m, dst_bid);
    JitInsSpan sp = _PyJitIR_Span(src_ir);
    _PyJitRef dummy[1] = {0};
    for (uint32_t k = 0; k < sp.n; k++) {
        _PyJitIns ins = sp.ins[k];
        const _PyJitRef *ops = ins.nargs > 0
            ? _PyJitSpan_Operands(sp, &sp.ins[k])
            : dummy;
        (void)_PyJitIR_EmitLike(dst_ir, src_ir, k, &ins, ops);
    }
    if (_PyJitIR_Error(dst_ir)) {
        m->failed = 1;
        return -1;
    }
    JitBlockId tgt = _PyMethodCfg_Succ(m, src_bid, 0);
    _PyMethodCfg_SetJump(m, dst_bid, tgt);
    _PyMethodCfg_SetFastDrainAfter(m, dst_bid, 1);
    _PyMethodCfg_SetTermLoc(m, dst_bid, mj_make_drain_loc(m, origin_w, resume_w));
    return m->failed ? -1 : dst_bid.v;
}

static int
wc_block_has_switch_fence_before_term(const MJMethod *m, JitBlockId bid)
{
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, bid));
    for (uint32_t k = 0; k < sp.n; k++) {
        if (sp.ins[k].op == _PyJIT_OP_own_DrainFence &&
            (sp.ins[k].imm & _PyJIT_DRAIN_FENCE_SWITCH) != 0)
        {
            return 1;
        }
    }
    return 0;
}

/* Guarantee every normal path leaving a Python-reentrant MJ_TERM_CASES
 * (drain_after == 1) block in word `wc->w` passes through an observer-diversion
 * check before crossing into another Python word.  Handles template-lowered
 * calls, TryInline* cold fallbacks (cloning shared hot publish blocks so fast
 * paths remain zero-overhead), and direct-to-next_bid void fallbacks. */
static int
wc_ensure_drain_cases_observer_fences(WordCtx *wc, uint32_t first_new_bid,
                                      int32_t initial_ebb_bid,
                                      int32_t next_override_bid)
{
    MJMethod *m = wc->m;
    if (wc->is_return_arm) {
        return 0;
    }
    uint32_t end_bid = _PyMethodCfg_NumBlocks(m);
    uint32_t nnew = (end_bid > first_new_bid) ? (end_bid - first_new_bid) : 0;

    /* Collect all drain_after MJ_TERM_CASES producers emitted for this word. */
    int32_t prod_stack[32];
    uint32_t nprod = 0;
    int32_t pre_bids[2] = { wc->entry_bid, initial_ebb_bid };
    for (int pi = 0; pi < 2; pi++) {
        int32_t pb = pre_bids[pi];
        if (pb < 0 || (uint32_t)pb >= first_new_bid) {
            continue;
        }
        if (pi == 1 && pb == pre_bids[0]) {
            continue;
        }
        JitBlockId pbid = jit_block_id(pb);
        if (_PyMethodCfg_TermKind(m, pbid) == MJ_TERM_CASES) {
            const MJTermCases *cs = _PyMethodCfg_TermCases(m, pbid);
            if (cs->drain_after != 0 && cs->call_op != _PyJIT_OP_frame_EndPoll) {
                prod_stack[nprod++] = pb;
            }
        }
    }
    for (uint32_t bi = first_new_bid; bi < end_bid; bi++) {
        JitBlockId pbid = jit_block_id((int32_t)bi);
        if (_PyMethodCfg_TermKind(m, pbid) == MJ_TERM_CASES) {
            const MJTermCases *cs = _PyMethodCfg_TermCases(m, pbid);
            if (cs->drain_after != 0 && cs->call_op != _PyJIT_OP_frame_EndPoll) {
                if (nprod < Py_ARRAY_LENGTH(prod_stack)) {
                    prod_stack[nprod++] = (int32_t)bi;
                }
            }
        }
    }
    if (nprod == 0) {
        return 0;
    }

    uint8_t seen_stack[256];
    int32_t wq_stack[256];
    uint8_t *seen = (nnew <= 256)
        ? seen_stack
        : (uint8_t *)_PyJitZone_Alloc(&m->zone, (size_t)nnew);
    int32_t *wq = (nnew <= 256)
        ? wq_stack
        : (int32_t *)_PyJitZone_Alloc(&m->zone, (size_t)nnew * sizeof(int32_t));
    if (nnew > 0 && (seen == NULL || wq == NULL)) {
        m->failed = 1;
        return -1;
    }
    if (nnew > 0 && seen == seen_stack) {
        memset(seen, 0, (size_t)nnew);
    }

    uint32_t wqh = 0, wqt = 0;
    for (uint32_t pi = 0; pi < nprod; pi++) {
        JitBlockId pbid = jit_block_id(prod_stack[pi]);
        int p_cold = _PyMethodCfg_IsCold(m, pbid);
        int ncases = _PyMethodCfg_TermCases(m, pbid)->ncases;
        for (int ci = 0; ci < ncases; ci++) {
            JitBlockId tgt = _PyMethodCfg_Succ(m, pbid, ci);
            if (!jit_block_is_valid(tgt)) {
                continue;
            }
            int is_internal = wc_block_is_internal(
                wc, tgt, first_new_bid, end_bid, next_override_bid);
            if (wc_target_is_same_word_exit_or_fence(
                    wc, tgt, is_internal, next_override_bid))
            {
                continue;
            }
            if (!is_internal) {
                /* Direct jump from drain_after CASES to another word block
                 * (e.g. void SetItem/DictStore/SetAdd/DictPut fallback):
                 * interpose a cold zero-IR fence trampoline. */
                uint32_t rw = wc_resume_word_for_target(wc, tgt);
                int32_t tramp = wc_make_cold_fence_tramp(m, tgt, wc->w, rw);
                if (tramp < 0) {
                    return -1;
                }
                _PyMethodCfg_SetSucc(m, pbid, ci, jit_block_id(tramp));
                continue;
            }
            /* When a cold TryInline* fallback targets a hot guard-free
             * MJ_TERM_JUMP exit block of this word, clone it into a cold
             * fenced copy so the hot fast path stays zero-overhead. */
            if (p_cold && !_PyMethodCfg_IsCold(m, tgt) &&
                _PyMethodCfg_TermKind(m, tgt) == MJ_TERM_JUMP &&
                _PyMethodCfg_NumGuards(m, tgt) == 0 &&
                !_PyMethodCfg_HasBodyGate(m, tgt) &&
                _PyMethodCfg_FastRet(m, tgt).kind == 0 &&
                !_PyMethodCfg_HasAuxEdges(m, tgt))
            {
                JitBlockId s0 = _PyMethodCfg_Succ(m, tgt, 0);
                int s0_internal = wc_block_is_internal(
                    wc, s0, first_new_bid, end_bid, next_override_bid);
                if (!s0_internal &&
                    !wc_target_is_same_word_exit_or_fence(
                        wc, s0, 0, next_override_bid))
                {
                    uint32_t ew = wc_find_exit_word(wc, tgt.v);
                    if (ew >= m->nwords) {
                        ew = wc_resume_word_for_target(wc, s0);
                    }
                    int32_t clone = wc_clone_simple_jump_with_fence(
                        m, tgt, wc->w, ew);
                    if (clone < 0) {
                        return -1;
                    }
                    _PyMethodCfg_SetSucc(m, pbid, ci, jit_block_id(clone));
                    continue;
                }
            }
            uint32_t idx = (uint32_t)tgt.v - first_new_bid;
            if (!seen[idx]) {
                seen[idx] = 1;
                wq[wqt++] = tgt.v;
            }
        }
    }

    while (wqh < wqt) {
        JitBlockId ubid = jit_block_id(wq[wqh++]);
        if (wc_term_is_frame_exit_or_fence(m, ubid)) {
            continue;
        }
        /* Check guard targets first: any guard exiting directly to another
         * word needs a cold fence trampoline; internal targets join BFS. */
        uint16_t ng = _PyMethodCfg_NumGuards(m, ubid);
        for (uint16_t g = 0; g < ng; g++) {
            JitBlockId gt = _PyMethodCfg_GuardTarget(m, ubid, g);
            if (!jit_block_is_valid(gt)) {
                continue;
            }
            int gt_internal = wc_block_is_internal(
                wc, gt, first_new_bid, end_bid, next_override_bid);
            if (wc_target_is_same_word_exit_or_fence(
                    wc, gt, gt_internal, next_override_bid))
            {
                continue;
            }
            if (!gt_internal) {
                uint32_t rw = wc_resume_word_for_target(wc, gt);
                int32_t tramp = wc_make_cold_fence_tramp(m, gt, wc->w, rw);
                if (tramp < 0) {
                    return -1;
                }
                _PyMethodCfg_SetGuardTarget(m, ubid, g, jit_block_id(tramp));
            }
            else {
                uint32_t idx = (uint32_t)gt.v - first_new_bid;
                if (!seen[idx]) {
                    seen[idx] = 1;
                    wq[wqt++] = gt.v;
                }
            }
        }
        if (wc_block_has_switch_fence_before_term(m, ubid)) {
            continue;
        }
        MJTermKind term = _PyMethodCfg_TermKind(m, ubid);
        if (term == MJ_TERM_JUMP) {
            JitBlockId s0 = _PyMethodCfg_Succ(m, ubid, 0);
            if (!jit_block_is_valid(s0)) {
                continue;
            }
            int s0_internal = wc_block_is_internal(
                wc, s0, first_new_bid, end_bid, next_override_bid);
            if (wc_target_is_same_word_exit_or_fence(
                    wc, s0, s0_internal, next_override_bid))
            {
                continue;
            }
            if (!s0_internal) {
                uint32_t ew = wc_find_exit_word(wc, ubid.v);
                if (ew >= m->nwords) {
                    ew = wc_resume_word_for_target(wc, s0);
                }
                _PyMethodCfg_SetFastDrainAfter(m, ubid, 1);
                _PyMethodCfg_SetTermLoc(
                    m, ubid, mj_make_drain_loc(m, wc->w, ew));
                if (m->failed) {
                    return -1;
                }
            }
            else {
                uint32_t idx = (uint32_t)s0.v - first_new_bid;
                if (!seen[idx]) {
                    seen[idx] = 1;
                    wq[wqt++] = s0.v;
                }
            }
            continue;
        }
        int nsucc = _PyMethodCfg_TermNSucc(m, ubid);
        for (int si = 0; si < nsucc; si++) {
            JitBlockId s = _PyMethodCfg_Succ(m, ubid, si);
            if (!jit_block_is_valid(s)) {
                continue;
            }
            int s_internal = wc_block_is_internal(
                wc, s, first_new_bid, end_bid, next_override_bid);
            if (wc_target_is_same_word_exit_or_fence(
                    wc, s, s_internal, next_override_bid))
            {
                continue;
            }
            if (!s_internal) {
                uint32_t rw = wc_resume_word_for_target(wc, s);
                int32_t tramp = wc_make_cold_fence_tramp(m, s, wc->w, rw);
                if (tramp < 0) {
                    return -1;
                }
                _PyMethodCfg_SetSucc(m, ubid, si, jit_block_id(tramp));
            }
            else {
                uint32_t idx = (uint32_t)s.v - first_new_bid;
                if (!seen[idx]) {
                    seen[idx] = 1;
                    wq[wqt++] = s.v;
                }
            }
        }
    }
    return m->failed ? -1 : 0;
}

static int
expand_template_word_ex(MJMethod *m, uint32_t w, int handler, int32_t entry_bid,
                        uint8_t force_cold, int32_t raw_miss_bid,
                        MJBlockEmit *ebb_be, uint32_t ebb_next_w,
                        int *out_ebb_continued, int32_t next_override_bid)
{
    if (out_ebb_continued != NULL) {
        *out_ebb_continued = 0;
    }
    if (!force_cold && raw_miss_bid < 0 && ebb_be != NULL) {
        int baked = try_expand_baked_global(m, w, handler, ebb_be, ebb_next_w,
                                            out_ebb_continued);
        if (baked != 0) {
            return baked < 0 ? -1 : 0;
        }
        if (flush_baked_cold(m, ebb_be, w) < 0) {
            return -1;
        }
        entry_bid = ebb_be->bid;
    }
    if (handler == ROP_HANDLER_Unary_Generic &&
        IR_C(m->words[w]) == ROP_UNARYOP_NEGATIVE &&
        !force_cold && m->tier != MJ_TIER_BASELINE &&
        raw_miss_bid < 0 && next_override_bid < 0 &&
        ebb_next_w == UINT32_MAX) {
        if (_PyMethodSpecial_ExpandUnaryNegFast(m, w, entry_bid, ebb_be) < 0) {
            return -1;
        }
        if (out_ebb_continued != NULL) {
            *out_ebb_continued = 0;
        }
        return 0;
    }
    WordCtx wc;
    uint32_t first_new_bid = _PyMethodCfg_NumBlocks(m);
    int32_t initial_ebb_bid = (ebb_be != NULL) ? ebb_be->bid : -1;
    wc.m = m;
    wc.w = w;
    const _PyJitTpl *base_tpl = template_of(handler);
    wc.tpl = _PyMethodJit_TemplateForWord(m, w, handler);
    wc.baked_bound_def = NULL;
    wc.baked_binding = NULL;
    if (wc.tpl != base_tpl) {
        uint32_t fb_idx = IR_D(m->words[w]);
        if (fb_idx != IR_FB_SHARED) {
            const _PyFbHeader *fh = _PyIR_FbEntry(m->words, fb_idx);
            if (fh != NULL && fh->kind == FB_CALL) {
                const _PyFbCall *cfb = (const _PyFbCall *)fh;
                wc.baked_bound_def = cfb->bound.def;
                wc.baked_binding = cfb->bound.binding;
            }
        }
        if (wc.baked_bound_def == NULL) {
            wc.tpl = base_tpl;
        }
    }
    wc.wlen = (raw_miss_bid < 0 && wc.tpl->size)
        ? wc.tpl->size : (uint32_t)_PyIR_WordLength(m->words[w]);
    wc.is_return_arm = (_PyIR_HandlerFamily[handler] == IR_FAMILY_Return);
    wc.had_effect = 0;
    wc.has_drain_cases = 0;
    wc.has_end_poll = 0;
    wc.force_cold = force_cold;
    wc.entry_bid = entry_bid;
    wc.raw_miss_bid = raw_miss_bid;
    wc.nexit_bids = 0;
    wc.nrecipes = 0;
    wc.nitems_old = 0;
    wc.next_slot = 0;
    wc.defer_record_call = 0;
    wc.pending_record_call = 0;
    wc.record_fn_slot = -1;
    wc.record_fb_slot = -1;
    tpl_init_consts(wc.consts);
    _PyMethodJit_WcDecodeOperands(&wc);

    if (_PyMethodJit_WcAnalyzeTemplate(&wc) < 0) {
        return -1;
    }

    const PyMethodDef *mod_attr_ml_hint = NULL;
    int mod_attr_dst_slot = -1;
    if (!force_cold && raw_miss_bid < 0 && next_override_bid < 0 &&
        m->tier != MJ_TIER_BASELINE && ebb_be != NULL && ebb_be->ebb != NULL)
    {
        mod_attr_ml_hint = extract_module_attr_cfunc_ml(
            &wc, handler, ebb_be, &mod_attr_dst_slot);
    }

    int cfunc_rc = _PyMethodSpecial_TryExpandConstCFunction(
        &wc, handler, ebb_be, ebb_next_w, next_override_bid);
    if (cfunc_rc < 0) {
        return -1;
    }
    if (cfunc_rc > 0) {
        int32_t cbid = (ebb_be != NULL) ? ebb_be->bid : entry_bid;
        if (cbid >= 0 &&
            _PyMethodCfg_TermKind(m, jit_block_id(cbid)) == MJ_TERM_CASES &&
            _PyMethodCfg_TermCases(m, jit_block_id(cbid))->drain_after) {
            wc.has_drain_cases = 1;
        }
    }

    const _PyJitTpl *t = wc.tpl;

    int reused_shared_deliver = try_reuse_shared_ret_deliver(
        &wc, handler, force_cold, raw_miss_bid, entry_bid);

    MJEbbState local_ebb;
    int ebb_continued = 0;
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!wc.tb_reach[bi] || wc.tb_pure_miss[bi] ||
            wc.tb_inline[bi] || wc.tb_no_standalone[bi]) {
            continue;
        }
        MJBlockEmit be;
        if (bi == 0 && ebb_be != NULL) {
            be = *ebb_be;
            _PyMethodJit_BeSetWord(&be, w);
            be.frame_phase = wc.tb_retired[0] ? MJ_FRAME_RETIRED : MJ_FRAME_LIVE;
            if (be.ebb != NULL) {
                _PyMethodJit_EbbClearTpl(be.ebb);
            }
        }
        else {
            _PyMethodJit_BeInit(&be, m, wc.tb_block[bi], w,
                                wc.tb_retired[bi] ? MJ_FRAME_RETIRED
                                : (wc.tb_ip_published[bi] ? MJ_FRAME_IP_PUBLISHED : MJ_FRAME_LIVE),
                                &local_ebb);
        }
        for (int v = 0; v < t->nvalues; v++) {
            wc.cur_val[v] = _PyJIT_NO_REF;
        }

        int cur_bi = bi;
        int inline_steps = 0;
        while (cur_bi >= 0 && !m->failed) {
            const _PyJitTplBlock *tb = TPL_BLOCK(t, cur_bi);
            int next_inline_bi = -1;
            for (int i = 0; i < tb->nops && !m->failed; i++) {
                if (wc_expand_block_op(&wc, &be, tb, &i, bi, cur_bi,
                                       inline_steps, &next_inline_bi,
                                       ebb_be, ebb_next_w, &ebb_continued,
                                       next_override_bid) < 0) {
                    return -1;
                }
            }
            cur_bi = next_inline_bi;
            inline_steps++;
        }
        int open_ebb = (bi == 0 && ebb_continued);
        if (m->failed ||
            (!open_ebb && _PyMethodCfg_TermKind(m, jit_block_id(be.bid)) == MJ_TERM_NONE)) {
            m->failed = 1;
            return -1;
        }
        if (bi == 0 && ebb_be != NULL) {
            *ebb_be = be;
        }
    }
    if (wc_ensure_drain_cases_observer_fences(
            &wc, first_new_bid, initial_ebb_bid, next_override_bid) < 0)
    {
        return -1;
    }
    if (handler == ROP_HANDLER_Return_Empty && !force_cold &&
        raw_miss_bid < 0 && m->plan.can_fast_entry) {
        int marked = reused_shared_deliver;
        for (int bi = 0; bi < t->nblocks && !marked; bi++) {
            const _PyJitTplBlock *tb = TPL_BLOCK(t, bi);
            if (tb->nparams == 2 && wc.tb_block[bi] >= 0 &&
                wc.tb_reach[bi] && !wc.tb_pure_miss[bi] &&
                !wc.tb_inline[bi] && !wc.tb_no_standalone[bi]) {
                uint16_t pv1 = TPL_PARAM(t, tb, 1);
                int16_t rslot = wc.val_slot[pv1];
                if (rslot >= 0) {
                    _PyMethodCfg_SetFastRet(
                        m, jit_block_id(wc.tb_block[bi]), 1, rslot, -1);
                    marked = 1;
                    break;
                }
            }
        }
        if (!marked) {
            m->plan.can_fast_entry = 0;
            m->plan.can_fast_tuple2 = 0;
        }
    }
    if (mod_attr_ml_hint != NULL && mod_attr_dst_slot >= 0) {
        if (ebb_continued && ebb_be != NULL && ebb_be->ebb != NULL &&
            mod_attr_dst_slot < MJ_EBB_MAX_SLOTS)
        {
            ebb_be->ebb->cfunc_ml_mask |= (UINT64_C(1) << mod_attr_dst_slot);
            ebb_be->ebb->cfunc_ml_val[mod_attr_dst_slot] = mod_attr_ml_hint;
        }
        if (mod_attr_dst_slot < 64 &&
            mod_attr_dst_slot < (int)m->exec->const_first &&
            m->plan.cfunc_ml_hint[mod_attr_dst_slot] == NULL)
        {
            m->plan.cfunc_ml_hint[mod_attr_dst_slot] = mod_attr_ml_hint;
        }
    }
    if (out_ebb_continued != NULL) {
        *out_ebb_continued = ebb_continued;
    }
    assert(!wc.pending_record_call);
    return 0;
}

int
_PyMethodJit_ExpandTemplateWord(MJMethod *m, uint32_t w, int handler, int32_t entry_bid,
                                uint8_t force_cold, int32_t raw_miss_bid,
                                MJBlockEmit *ebb_be, uint32_t ebb_next_w,
                                int *out_ebb_continued)
{
    return expand_template_word_ex(m, w, handler, entry_bid, force_cold,
                                   raw_miss_bid, ebb_be, ebb_next_w,
                                   out_ebb_continued, -1);
}

static int
expand_miss_generic(MJMethod *m, uint32_t w, int generic)
{
    int32_t fallback_entry = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t raw_miss = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (fallback_entry < 0 || raw_miss < 0) {
        return -1;
    }
    /* Word w already has its inlined generic fallback in this unit; a cold
     * exit from inside that generic fallback (e.g. fb.Tick due -> Sample)
     * should interpret the word once and rejoin, not mark the unit stale
     * via _PyJit_MissReached() for a miss copy it already possesses. */
    _PyMethodCfg_SetExitInterpret(m, jit_block_id(raw_miss), w);
    if (generic == ROP_HANDLER_ForIter_Generic) {
        if (_PyMethodSpecial_ExpandForIterGeneric(m, w, fallback_entry, raw_miss) < 0) {
            return -1;
        }
    }
    else if (_PyMethodPlan_SpecialHandler((uint16_t)generic) != MJ_SPECIAL_NONE) {
        if (_PyMethodJit_ExpandGenericFallback(m, w, generic, fallback_entry,
                                               raw_miss) < 0) {
            return -1;
        }
    }
    else if (_PyMethodJit_ExpandTemplateWord(m, w, generic, fallback_entry, 1,
                                             raw_miss, NULL, UINT32_MAX, NULL) < 0) {
        return -1;
    }
    m->winfo[w].miss_block = fallback_entry;
    m->unit->miss_copies++;
    return 0;
}

static int32_t
mj_new_tier1_promote_block(MJMethod *m, uint32_t exit_w, int rewrite_resume_warm)
{
    int32_t bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (bid < 0) {
        return -1;
    }
    int32_t exit_bid = _PyMethodCfg_GetInterpretBlock(m, exit_w).v;
    if (exit_bid < 0) {
        return -1;
    }
    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, bid, exit_w, MJ_FRAME_LIVE, NULL);
    /* Guard exec->jit_unit == m->unit so a stale Tier-1 unit never overwrites
     * countdown or rewrites words[exit_w] back to Resume.Warm after Tier-2 has
     * already been published. */
    _PyJitRef uptr = _PyMethodJit_BeConst(
        &pbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->exec->jit_unit);
    _PyJitRef cur_unit = _PyMethodJit_BeLoadAtOff(&pbe, uptr, 0, _PyJIT_REP_PTR);
    _PyJitRef want_unit = _PyMethodJit_BeConst(
        &pbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)m->unit);
    _PyJitRef same_unit = _PyMethodJit_BeEmitBinop(
        &pbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, cur_unit, want_unit);
    if (_PyMethodJit_BeEmitGuard(&pbe, same_unit, exit_bid) < 0) {
        return -1;
    }
    /* Clamp countdown to 0 so repeated hits never wrap past signed 32-bit. */
    _PyJitRef cd_ptr = _PyMethodJit_BeConst(
        &pbe, _PyJIT_REP_PTR,
        (int64_t)(uintptr_t)&m->exec->jit_tier2_countdown);
    _PyJitRef zero = _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64, 0);
    _PyMethodJit_BeStoreU32At(&pbe, cd_ptr, 0, zero);
    if (rewrite_resume_warm) {
        /* Restore Resume.Poll -> Resume.Warm so _PyEval_JitInterpret enters
         * ir_tail_Resume_Warm -> _PyJit_WarmBackedge -> _PyJit_PromoteTier2. */
        _PyJitRef wptr = _PyMethodJit_BeConst(
            &pbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->words[exit_w]);
        _PyJitRef old_w = _PyMethodJit_BeLoadAtOff(&pbe, wptr, 0, _PyJIT_REP_I64);
        _PyJitRef keep_mask = _PyMethodJit_BeConst(
            &pbe, _PyJIT_REP_I64, ~(int64_t)IR_HANDLER_MASK);
        _PyJitRef cleared = _PyMethodJit_BeEmitBinop(
            &pbe, _PyJIT_OP_arith_And, _PyJIT_REP_I64, old_w, keep_mask);
        _PyJitRef warm_h = _PyMethodJit_BeConst(
            &pbe, _PyJIT_REP_I64, (int64_t)ROP_HANDLER_Resume_Warm);
        _PyJitRef new_w = _PyMethodJit_BeEmitBinop(
            &pbe, _PyJIT_OP_arith_Or, _PyJIT_REP_I64, cleared, warm_h);
        _PyMethodJit_BeStoreAtOff(&pbe, wptr, 0, new_w);
    }
    _PyMethodCfg_SetExitInterpret(m, jit_block_id(pbe.bid), exit_w);
    return m->failed ? -1 : bid;
}

static _PyJitRef
mj_emit_tier1_countdown_keep(MJMethod *m, MJBlockEmit *be, int64_t step)
{
    _PyJitRef cd_ptr = _PyMethodJit_BeConst(
        be, _PyJIT_REP_PTR,
        (int64_t)(uintptr_t)&m->exec->jit_tier2_countdown);
    _PyJitRef cur = _PyMethodJit_BeLoadU32At(be, cd_ptr, 0);
    _PyJitRef dec = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, step);
    _PyJitRef next = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Sub, _PyJIT_REP_I64, cur, dec);
    _PyMethodJit_BeStoreU32At(be, cd_ptr, 0, next);
    _PyJitRef zero = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0);
    return _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Lt, _PyJIT_REP_BOOL, zero, next);
}

static int
expand_tier1_start_frame(MJMethod *m, uint32_t w)
{
    int32_t bid = m->winfo[w].entry_block;
    int tgt = _PyIR_StaticTarget(m->words, w);
    int32_t entry_blk = _PyMethodJit_TargetWordBlock(m, (uint32_t)tgt);
    int32_t resume_blk = _PyMethodJit_TargetWordBlock(m, w + 1);
    int32_t slow_blk = _PyMethodCfg_GetInterpretBlock(m, w).v;
    if (entry_blk < 0 || resume_blk < 0 || slow_blk < 0) {
        return -1;
    }
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef tstate = _PyMethodJit_BeThread(&be);
    _PyJitRef frame = _PyMethodJit_BeFrame(&be);
    _PyJitRef soft = _PyMethodJit_BeLoadFieldCached(
        &be, tstate, JIT_FIELD(Thread_depth_soft), _PyJIT_REP_I64, -1);
    _PyJitRef depth = _PyMethodJit_BeLoadFieldCached(
        &be, frame, JIT_FIELD(Frame_depth), _PyJIT_REP_I64, -1);
    _PyJitRef fast = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Le, _PyJIT_REP_BOOL, depth, soft);
    if (_PyMethodJit_BeEmitGuard(&be, fast, slow_blk) < 0) {
        return -1;
    }

    if (m->exec->nconst <= 12 && m->code->co_nfreevars == 0 &&
        (m->exec->nconst == 0 || m->exec->const_image != NULL)) {
        _PyJitRef ip = _PyMethodJit_BeConst(
            &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->words[w]);
        _PyMethodJit_BeInitField(&be, frame, JIT_FIELD(Frame_return_pc), -1, ip);
        _PyJitRef zero = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0);
        _PyMethodJit_BeInitField(&be, frame, JIT_FIELD(Frame_return_slot), -1, zero);
        for (uint16_t ci = 0; ci < m->exec->nconst; ci++) {
            PyValueBorrow cv = m->exec->const_image[ci];
            _PyJitRef v = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(cv));
            _PyMethodJit_BeStoreHome(&be, (int)(m->exec->const_first + ci), v);
        }
    }
    else {
        _PyJitRef a_init[1] = {frame};
        _PyJitIns ins_init = {
            .op = _PyJIT_OP_frame_InitImage, .rep = _PyJIT_REP_NONE, .nargs = 1,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        };
        (void)_PyMethodJit_BeEmit(&be, &ins_init, a_init);
    }

    if (m->unit->warm_heads && w + 1 < m->nwords &&
        m->winfo[w + 1].handler == ROP_HANDLER_Resume_Poll) {
        int32_t promote_bid = mj_new_tier1_promote_block(m, w + 1, 1);
        if (promote_bid < 0) {
            return -1;
        }
        _PyJitRef keep = mj_emit_tier1_countdown_keep(m, &be, 1);
        if (_PyMethodJit_BeEmitGuard(&be, keep, promote_bid) < 0) {
            return -1;
        }
    }

    _PyJitRef next_head = _PyMethodJit_BeConst(
        &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->words[w + 1]);
    _PyJitRef nw = _PyMethodJit_BeLoadAtOff(&be, next_head, 0, _PyJIT_REP_I64);
    _PyJitRef mask = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, IR_HANDLER_MASK);
    _PyJitRef h = _PyMethodJit_BeEmitBinop(&be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, nw, mask);
    _PyJitRef want = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, ROP_HANDLER_Resume_Poll);
    _PyJitRef skips = _PyMethodJit_BeEmitBinop(&be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, h, want);
    _PyMethodCfg_SetBranch(m, jit_block_id(be.bid), skips,
                           jit_block_id(entry_blk), jit_block_id(resume_blk));
    return m->failed ? -1 : 0;
}

static int
expand_tier1_resume_poll(MJMethod *m, uint32_t w)
{
    int32_t bid = m->winfo[w].entry_block;
    int32_t next_blk = _PyMethodJit_TargetWordBlock(m, w + 1);
    int32_t slow_blk = _PyMethodCfg_GetInterpretBlock(m, w).v;
    if (next_blk < 0 || slow_blk < 0) {
        return -1;
    }
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef tstate = _PyMethodJit_BeThread(&be);
    _PyJitRef breaker = _PyMethodJit_BeLoadFieldCached(
        &be, tstate, JIT_FIELD(Thread_eval_breaker), _PyJIT_REP_I64, -1);
    _PyJitRef ver_ptr = _PyMethodJit_BeConst(
        &be, _PyJIT_REP_PTR,
        (int64_t)(uintptr_t)&m->code->_co_instrumentation_version);
    _PyJitRef version = _PyMethodJit_BeLoadAtOff(&be, ver_ptr, 0, _PyJIT_REP_I64);
    _PyJitRef current = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, breaker, version);

    if (m->unit->warm_heads && m->winfo[w].handler == ROP_HANDLER_Resume_Poll) {
        if (_PyMethodJit_BeEmitGuard(&be, current, slow_blk) < 0) {
            return -1;
        }
        int32_t promote_bid = mj_new_tier1_promote_block(m, w, 1);
        if (promote_bid < 0) {
            return -1;
        }
        _PyJitRef keep = mj_emit_tier1_countdown_keep(m, &be, 1);
        _PyMethodCfg_SetBranch(m, jit_block_id(be.bid), keep,
                               jit_block_id(next_blk), jit_block_id(promote_bid));
    }
    else {
        _PyMethodCfg_SetBranch(m, jit_block_id(be.bid), current,
                               jit_block_id(next_blk), jit_block_id(slow_blk));
    }
    return m->failed ? -1 : 0;
}

static int
expand_tier1_jump_warm(MJMethod *m, uint32_t w)
{
    int32_t bid = m->winfo[w].entry_block;
    int tgt = _PyIR_StaticTarget(m->words, w);
    assert(tgt >= 0 && (uint32_t)tgt < m->nwords);
    int32_t tgt_blk = _PyMethodJit_TargetWordBlock(m, (uint32_t)tgt);
    int32_t slow_blk = _PyMethodCfg_GetInterpretBlock(m, w).v;
    if (tgt_blk < 0 || slow_blk < 0) {
        return -1;
    }
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef tstate = _PyMethodJit_BeThread(&be);
    _PyJitRef breaker = _PyMethodJit_BeLoadFieldCached(
        &be, tstate, JIT_FIELD(Thread_eval_breaker), _PyJIT_REP_I64, -1);
    _PyJitRef ev_mask = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, _PY_EVAL_EVENTS_MASK);
    _PyJitRef events = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, breaker, ev_mask);
    _PyJitRef zero = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0);
    _PyJitRef no_events = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, events, zero);

    if (m->winfo[w].handler == ROP_HANDLER_Jump_Warm) {
        if (_PyMethodJit_BeEmitGuard(&be, no_events, slow_blk) < 0) {
            return -1;
        }
        int32_t promote_bid = mj_new_tier1_promote_block(m, w, 0);
        if (promote_bid < 0) {
            return -1;
        }
        /* Weight loop backedges 8x over entries so hot loops promote promptly
         * to Tier-2 (+ OSR tracing) while medium-hot call-only functions stay
         * in fast-compile Tier-1. */
        _PyJitRef keep = mj_emit_tier1_countdown_keep(m, &be, 8);
        _PyMethodCfg_SetBranch(m, jit_block_id(be.bid), keep,
                               jit_block_id(tgt_blk), jit_block_id(promote_bid));
    }
    else {
        _PyMethodCfg_SetBranch(m, jit_block_id(be.bid), no_events,
                               jit_block_id(tgt_blk), jit_block_id(slow_blk));
    }
    return m->failed ? -1 : 0;
}

static int
emit_tier1_entry_guard(MJMethod *m, MJBlockEmit *be)
{
    int32_t promote_bid = mj_new_tier1_promote_block(m, 1, 1);
    if (promote_bid < 0) {
        return -1;
    }
    _PyJitRef keep = mj_emit_tier1_countdown_keep(m, be, 1);
    return _PyMethodJit_BeEmitGuard(be, keep, promote_bid) < 0 ? -1 : 0;
}

static int
expand_tier1_special_word(MJMethod *m, uint32_t w, MJSpecialHandler special,
                          uint32_t t1_entry_word)
{
    if (special == MJ_SPECIAL_START_FRAME && t1_entry_word == UINT32_MAX) {
        return expand_tier1_start_frame(m, w);
    }
    if (special == MJ_SPECIAL_RESUME_POLL &&
        (w != 1 || t1_entry_word == UINT32_MAX)) {
        return expand_tier1_resume_poll(m, w);
    }
    if (special == MJ_SPECIAL_JUMP_WARM) {
        return expand_tier1_jump_warm(m, w);
    }
    if (w == t1_entry_word) {
        int32_t orig_bid = m->winfo[w].entry_block;
        int32_t body_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        int32_t promote_bid = mj_new_tier1_promote_block(m, 1, 1);
        if (body_bid < 0 || promote_bid < 0) {
            return -1;
        }
        MJBlockEmit pre;
        _PyMethodJit_BeInit(&pre, m, orig_bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef keep = mj_emit_tier1_countdown_keep(m, &pre, 1);
        _PyMethodCfg_SetBranch(m, jit_block_id(pre.bid), keep,
                               jit_block_id(body_bid), jit_block_id(promote_bid));
        m->winfo[w].entry_block = body_bid;
        int rc = (special == MJ_SPECIAL_CALL_POLY_EXACT)
            ? _PyMethodJit_ExpandCallPolyExactAt(m, w, body_bid, 0)
            : _PyMethodJit_ExpandSpecial(m, w, special);
        m->winfo[w].entry_block = orig_bid;
        return rc;
    }
    if (special == MJ_SPECIAL_CALL_POLY_EXACT) {
        return _PyMethodJit_ExpandCallPolyExactAt(
            m, w, m->winfo[w].entry_block, 0);
    }
    return _PyMethodJit_ExpandSpecial(m, w, special);
}

static int
expand_tier2_start_frame(MJMethod *m, uint32_t w)
{
#if !defined(Py_GIL_DISABLED) && !defined(__EMSCRIPTEN__)
    if (w == 0 && m->nwords > 2 &&
        m->winfo[1].is_head && m->winfo[1].handler == ROP_HANDLER_Resume_Poll &&
        _PyIR_StaticTarget(m->words, 0) == 2) {
        int32_t bid = m->winfo[w].entry_block;
        int32_t entry_blk = _PyMethodJit_TargetWordBlock(m, 2);
        int32_t slow_blk = _PyMethodCfg_GetInterpretBlock(m, w).v;
        if (entry_blk < 0 || slow_blk < 0) {
            return -1;
        }
        /* Whenever this Tier-2 unit is published (via entries[0] or fast_entry),
         * words[1] is guaranteed to be ROP_HANDLER_Resume_Poll (rewritten before
         * compile and on publish; unpublish/divert clears entries & fast_entry).
         * Skip the dynamic words[1] load + mask + compare + branch entirely. */
        MJBlockEmit be;
        _PyMethodJit_BeInit(&be, m, bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef tstate = _PyMethodJit_BeThread(&be);
        _PyJitRef frame = _PyMethodJit_BeFrame(&be);
        _PyJitRef soft = _PyMethodJit_BeLoadFieldCached(
            &be, tstate, JIT_FIELD(Thread_depth_soft), _PyJIT_REP_I64, -1);
        _PyJitRef depth = _PyMethodJit_BeLoadFieldCached(
            &be, frame, JIT_FIELD(Frame_depth), _PyJIT_REP_I64, -1);
        _PyJitRef fast = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_arith_Le, _PyJIT_REP_BOOL, depth, soft);
        if (_PyMethodJit_BeEmitGuard(&be, fast, slow_blk) < 0) {
            return -1;
        }
        if (m->exec->nconst <= 12 && m->code->co_nfreevars == 0 &&
            (m->exec->nconst == 0 || m->exec->const_image != NULL)) {
            _PyJitRef ip = _PyMethodJit_BeConst(
                &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->words[w]);
            _PyMethodJit_BeInitField(&be, frame, JIT_FIELD(Frame_return_pc), -1, ip);
            _PyJitRef zero = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0);
            _PyMethodJit_BeInitField(&be, frame, JIT_FIELD(Frame_return_slot), -1, zero);
            for (uint16_t ci = 0; ci < m->exec->nconst; ci++) {
                PyValueBorrow cv = m->exec->const_image[ci];
                _PyJitRef v = _PyMethodJit_BeConst(
                    &be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(cv));
                _PyMethodJit_BeStoreHome(&be, (int)(m->exec->const_first + ci), v);
            }
        }
        else {
            _PyJitRef a_init[1] = {frame};
            _PyJitIns ins_init = {
                .op = _PyJIT_OP_frame_InitImage, .rep = _PyJIT_REP_NONE, .nargs = 1,
                .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
            };
            (void)_PyMethodJit_BeEmit(&be, &ins_init, a_init);
        }
        _PyMethodCfg_SetJump(m, jit_block_id(be.bid), jit_block_id(entry_blk));
        return m->failed ? -1 : 0;
    }
#endif
    return _PyMethodJit_ExpandSpecial(m, w, MJ_SPECIAL_START_FRAME);
}

typedef struct {
    MJBlockEmit *be;
    int32_t bail_bid;
} MJGuardSinkCtx;

static _PyJitRef
mj_expand_sink_emit_op(void *ctx, uint16_t op, uint8_t rep, uint16_t field,
                       int64_t imm, const _PyJitRef *args, int nargs)
{
    MJGuardSinkCtx *sc = (MJGuardSinkCtx *)ctx;
    return _PyMethodJit_BeEmitOp(sc->be, op, rep, field, imm, args, nargs);
}

static _PyJitRef
mj_expand_sink_emit_const(void *ctx, uint8_t rep, int64_t val)
{
    MJGuardSinkCtx *sc = (MJGuardSinkCtx *)ctx;
    return _PyMethodJit_BeConst(sc->be, rep, val);
}

static int
mj_expand_sink_emit_guard(void *ctx, _PyJitRef cond)
{
    MJGuardSinkCtx *sc = (MJGuardSinkCtx *)ctx;
    return _PyMethodJit_BeEmitGuard(sc->be, cond, sc->bail_bid);
}

/* Guard that a potentially-NULL frame slot holds a present heap object. */
static int
mj_be_guard_present_object(MJBlockEmit *be, _PyJitRef v, int32_t bail_bid)
{
    MJGuardSinkCtx sc = { .be = be, .bail_bid = bail_bid };
    _PyJitEmitSink sink = {
        .ctx = &sc,
        .emit_op = mj_expand_sink_emit_op,
        .emit_const = mj_expand_sink_emit_const,
        .emit_guard = mj_expand_sink_emit_guard,
    };
    return _PyJitEmit_GuardObject(&sink, v, NULL);
}

/* Speculative frameless leaf_entry call lowering for Call.Exact / Call.BoundExact
 * when the resolved callee already has jit_leaf_entry (or is a self-recursive
 * leaf candidate).  Guards callable/func_version/self into a cold fallback
 * carrying the normal template expansion, then emits a compact MJ_TERM_EXIT_DISPATCH
 * with leaf_call = 1.  Returns 1 if lowered, 0 to fall through, -1 on error. */
static int
try_expand_leaf_call(MJMethod *m, uint32_t w, int handler, MJBlockEmit *ebb_be)
{
#if !defined(Py_GIL_DISABLED) && !defined(__EMSCRIPTEN__)
    if (m->tier != MJ_TIER_OPT ||
        (handler != ROP_HANDLER_Call_Exact &&
         handler != ROP_HANDLER_Call_BoundExact)) {
        return 0;
    }
    _PyIRWord head = m->words[w];
    uint32_t wlen = (uint32_t)_PyIR_WordLength(head);
    uint32_t ret_w = w + wlen;
    if (ret_w >= m->nwords || !m->winfo[ret_w].is_head ||
        !m->winfo[ret_w].lowered || m->winfo[ret_w].entry_block < 0) {
        return 0;
    }
    uint32_t fb_idx = IR_D(head);
    if (fb_idx == IR_FB_SHARED) {
        return 0;
    }
    const _PyFbHeader *fh = _PyIR_FbEntry(m->words, fb_idx);
    if (fh == NULL || fh->kind != FB_CALL) {
        return 0;
    }
    const _PyFbCall *cfb = (const _PyFbCall *)fh;
    uint32_t fver = cfb->func_version;
    if (!_PyFunction_IsVersionValid(fver)) {
        return 0;
    }
    const _PyCodeExec *callee_exec = _PyMethodPlan_ResolveCallExec(m->words, w);
    if (callee_exec == NULL || callee_exec->code == NULL) {
        return 0;
    }
    int is_self = (callee_exec == m->exec);
    if (is_self ? !m->plan.can_leaf_entry : (callee_exec->jit_leaf_entry == NULL)) {
        return 0;
    }
    PyCodeObject *cco = callee_exec->code;
    unsigned int cflags = (unsigned int)cco->co_flags;
    if (!(cflags & CO_OPTIMIZED) ||
        (cflags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR |
                   CO_ITERABLE_COROUTINE | CO_VARARGS | CO_VARKEYWORDS)) ||
        cco->co_kwonlyargcount != 0 || cco->co_nfreevars != 0 ||
        cco->co_ncellvars != 0 ||
        cco->co_argcount < 0 || cco->co_argcount > MJ_LEAF_MAX_ARGS) {
        return 0;
    }
    int want_argc = cco->co_argcount;
    int is_bound = (handler == ROP_HANDLER_Call_BoundExact);
    int has_self = (head & IR_F_NO_SELF) == 0;
    int nops = _PyIR_CallSlotOperands(head);
    int self_present = 0;
    uint16_t arg_slots[MJ_LEAF_MAX_ARGS] = {0, 0, 0, 0};
    if (is_bound) {
        if (want_argc < 1) {
            return 0;
        }
        int first_pos = has_self ? 1 : 0;
        if (nops - first_pos != want_argc - 1) {
            return 0;
        }
        for (int i = 0; i < want_argc - 1; i++) {
            arg_slots[1 + i] = (uint16_t)_PyIR_CallOperand(&m->words[w], first_pos + i);
        }
    }
    else {
        if (!has_self) {
            if (nops != want_argc) {
                return 0;
            }
            for (int i = 0; i < want_argc; i++) {
                arg_slots[i] = (uint16_t)_PyIR_CallOperand(&m->words[w], i);
            }
        }
        else if (nops == want_argc) {
            self_present = 1;
            for (int i = 0; i < want_argc; i++) {
                arg_slots[i] = (uint16_t)_PyIR_CallOperand(&m->words[w], i);
            }
        }
        else if (nops == want_argc + 1) {
            self_present = 0;
            for (int i = 0; i < want_argc; i++) {
                arg_slots[i] = (uint16_t)_PyIR_CallOperand(&m->words[w], 1 + i);
            }
        }
        else {
            return 0;
        }
    }

    int32_t fallback_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (fallback_bid < 0) {
        return -1;
    }
    if (_PyMethodJit_ExpandTemplateWord(m, w, handler, fallback_bid, 1, -1,
                                        NULL, UINT32_MAX, NULL) < 0) {
        return -1;
    }

    /* Emit entry guards on ebb_be (exiting to cold fallback_bid on miss). */
    _PyJitRef fn_word = _PyMethodJit_BeLoadHome(ebb_be, (int)IR_B(head));
    if (mj_be_guard_present_object(ebb_be, fn_word, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(ebb_be, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, fn_word);
    _PyJitRef fn_obj = _PyJIT_NO_REF;
    _PyJitRef receiver = _PyJIT_NO_REF;
    if (is_bound) {
        if (has_self) {
            int self_slot = _PyIR_CallOperand(&m->words[w], 0);
            _PyJitRef sw = _PyMethodJit_BeLoadHome(ebb_be, self_slot);
            _PyJitRef sp = _PyMethodJit_BeEmitUnary(ebb_be, _PyJIT_OP_val_Present,
                                                    _PyJIT_REP_BOOL, sw);
            _PyJitRef not_sp = _PyMethodJit_BeEmitBinop(
                ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                sp, _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_BOOL, 0));
            if (_PyMethodJit_BeEmitGuard(ebb_be, not_sp, fallback_bid) < 0) {
                return -1;
            }
        }
        _PyJitRef mtp = _PyMethodJit_BeLoadFieldCached(
            ebb_be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        _PyJitRef mtp_ok = _PyMethodJit_BeEmitBinop(
            ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            mtp, _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_PTR,
                                      (int64_t)(uintptr_t)&PyMethod_Type));
        if (_PyMethodJit_BeEmitGuard(ebb_be, mtp_ok, fallback_bid) < 0) {
            return -1;
        }
        if ((head & IR_F_LOCAL_B) == 0) {
            /* CPython releases a temporary bound method before entering the
             * callee body; bail to the regular call path if weakrefs exist so
             * callbacks fire before the callee executes. */
            _PyJitRef wrefs = _PyMethodJit_BeLoadFieldCached(
                ebb_be, obj, JIT_FIELD(Method_weakrefs), _PyJIT_REP_PTR, -1);
            _PyJitRef no_wrefs = _PyMethodJit_BeEmitBinop(
                ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                wrefs, _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_PTR, 0));
            if (_PyMethodJit_BeEmitGuard(ebb_be, no_wrefs, fallback_bid) < 0) {
                return -1;
            }
        }
        fn_obj = _PyMethodJit_BeLoadFieldCached(
            ebb_be, obj, JIT_FIELD(Method_func), _PyJIT_REP_PTR, -1);
        _PyJitRef ftp = _PyMethodJit_BeLoadFieldCached(
            ebb_be, fn_obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        _PyJitRef ftp_ok = _PyMethodJit_BeEmitBinop(
            ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            ftp, _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_PTR,
                                      (int64_t)(uintptr_t)&PyFunction_Type));
        if (_PyMethodJit_BeEmitGuard(ebb_be, ftp_ok, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef ver = _PyMethodJit_BeLoadFieldCached(
            ebb_be, fn_obj, JIT_FIELD(Function_version), _PyJIT_REP_I64, -1);
        _PyJitRef ver_ok = _PyMethodJit_BeEmitBinop(
            ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            ver, _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_I64, (int64_t)fver));
        if (_PyMethodJit_BeEmitGuard(ebb_be, ver_ok, fallback_bid) < 0) {
            return -1;
        }
        receiver = _PyMethodJit_BeLoadFieldCached(
            ebb_be, obj, JIT_FIELD(Method_self), _PyJIT_REP_WORD, -1);
    }
    else {
        fn_obj = obj;
        _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
            ebb_be, fn_obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        _PyJitRef tp_ok = _PyMethodJit_BeEmitBinop(
            ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            tp, _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_PTR,
                                     (int64_t)(uintptr_t)&PyFunction_Type));
        if (_PyMethodJit_BeEmitGuard(ebb_be, tp_ok, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef ver = _PyMethodJit_BeLoadFieldCached(
            ebb_be, fn_obj, JIT_FIELD(Function_version), _PyJIT_REP_I64, -1);
        _PyJitRef ver_ok = _PyMethodJit_BeEmitBinop(
            ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            ver, _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_I64, (int64_t)fver));
        if (_PyMethodJit_BeEmitGuard(ebb_be, ver_ok, fallback_bid) < 0) {
            return -1;
        }
        if (has_self) {
            int self_slot = _PyIR_CallOperand(&m->words[w], 0);
            _PyJitRef sw = _PyMethodJit_BeLoadHome(ebb_be, self_slot);
            _PyJitRef sp = _PyMethodJit_BeEmitUnary(ebb_be, _PyJIT_OP_val_Present,
                                                    _PyJIT_REP_BOOL, sw);
            _PyJitRef ok = self_present
                ? sp
                : _PyMethodJit_BeEmitBinop(
                    ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                    sp, _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_BOOL, 0));
            if (_PyMethodJit_BeEmitGuard(ebb_be, ok, fallback_bid) < 0) {
                return -1;
            }
        }
    }

    JitBlockId bid = jit_block_id(ebb_be->bid);
    _PyMethodCfg_SetExitDispatch(
        m, bid, fn_obj, is_bound ? receiver : _PyJIT_NO_REF, 0);
    MJTermDispatch dp = *_PyMethodCfg_TermDispatch(m, bid);
    dp.leaf_call = 1;
    dp.leaf_argc = (uint8_t)want_argc;
    dp.leaf_is_bound = (uint8_t)is_bound;
    dp.leaf_is_self = (uint8_t)is_self;
    dp.call_w = w;
    dp.ret_w = ret_w;
    dp.dst_slot = (uint16_t)IR_A(head);
    dp.leaf_callee_exec = callee_exec;
    dp.leaf_fb_bid = fallback_bid;
    for (int i = 0; i < MJ_LEAF_MAX_ARGS; i++) {
        dp.leaf_arg_slots[i] = arg_slots[i];
    }
    _PyMethodCfg_UpdateDispatch(m, bid, &dp);
    return m->failed ? -1 : 1;
#else
    (void)m; (void)w; (void)handler; (void)ebb_be;
    return 0;
#endif
}

/* Inline frame push + fast_call/fast_entry_tuple2 dispatch for hot
 * Call.PyGeneral, CallKw.Plan, Call.BoundGeneral, and CallKw.BoundMethod sites
 * whose _PyBindPlan fills all callee parameters straight-line (positional +
 * keyword + positional/kwonly defaults, including closures, no *args,
 * **kwargs, generator, or cellvars).
 * Guards into a cold fallback carrying the normal template expansion.
 * Returns 1 if lowered, 0 to fall through, -1 on error. */
#if !defined(Py_GIL_DISABLED) && !defined(__EMSCRIPTEN__) && !defined(WORDS_BIGENDIAN)
typedef struct {
    uint32_t ret_w;
    uint32_t fver;
    uint32_t baked_kwver;
    const _PyBindPlan *plan;
    _PyBindPlan plan_storage;
    const _PyCodeExec *callee_exec;
    int nparams;
    int nslots;
    int has_self;
    int skip_self;
    int is_bound;
    int first;
    int fn_slot;
    int fn_is_local;
    Py_ssize_t baked_ndefaults;
    int first_default;
    uint16_t def_mask;
    int nkw_defs;
    int64_t kw_val_off[16];
    int kw_dst_slot[16];
} MJPlannedCallInfo;

static int
build_bound_bind_plan(MJMethod *m, uint32_t w, int handler,
                      PyCodeObject *cco, _PyBindPlan *out_plan)
{
    _PyIRWord head = m->words[w];
    int has_self = _PyIR_CallHasSelf(head);
    int nparams = cco->co_argcount + cco->co_kwonlyargcount;
    if (handler == ROP_HANDLER_Call_BoundGeneral) {
        int nargs = (int)IR_C(head) - has_self;
        if (nargs < 0) {
            return 0;
        }
        return _PyBindPlan_Init(out_plan, cco, 1 + nargs, has_self, 1, NULL, 0);
    }
    /* CallKw.BoundMethod: last operand is co_consts index of kwnames tuple */
    int total_c = (int)IR_C(head);
    if (total_c < 1 + has_self) {
        return 0;
    }
    uint32_t kw_const_idx = _PyIR_CallKwConstIndex(m->code, &m->words[w]);
    if (m->code->co_consts == NULL ||
        !PyTuple_CheckExact(m->code->co_consts) ||
        kw_const_idx >= (uint32_t)PyTuple_GET_SIZE(m->code->co_consts)) {
        return 0;
    }
    PyValueBorrow kwv = PyTuple_GET_VALUE(m->code->co_consts, kw_const_idx);
    if (!PyValue_IsObject(kwv)) {
        return 0;
    }
    PyObject *kwnames = PyValue_AsKnownObjectBorrow(kwv);
    if (!PyTuple_CheckExact(kwnames)) {
        return 0;
    }
    Py_ssize_t nkw = PyTuple_GET_SIZE(kwnames);
    int nargs = total_c - 1 - has_self;
    int npos = nargs - (int)nkw;
    if (npos < 0 || nkw <= 0 || nkw > _Py_CALL_BIND_KEYWORD_CAPACITY) {
        return 0;
    }
    PyObject *names = cco->co_localsplusnames;
    if (names == NULL || !PyTuple_Check(names) ||
        PyTuple_GET_SIZE(names) < nparams) {
        return 0;
    }
    uint16_t dests[_Py_CALL_BIND_KEYWORD_CAPACITY];
    for (Py_ssize_t k = 0; k < nkw; k++) {
        PyValueBorrow knv = PyTuple_GET_VALUE(kwnames, k);
        if (!PyValue_IsObject(knv)) {
            return 0;
        }
        PyObject *kn = PyValue_AsKnownObjectBorrow(knv);
        if (!PyUnicode_CheckExact(kn)) {
            return 0;
        }
        int found = -1;
        for (int s = cco->co_posonlyargcount; s < nparams; s++) {
            PyObject *pn = _PyTuple_GET_OBJECT(names, s);
            if (pn == kn || (pn != NULL && PyUnicode_CheckExact(pn) &&
                             PyUnicode_Compare(pn, kn) == 0)) {
                found = s;
                break;
            }
        }
        if (found < 0) {
            return 0;
        }
        dests[k] = (uint16_t)found;
    }
    return _PyBindPlan_Init(out_plan, cco, 1 + npos, has_self, 1, dests, (int)nkw);
}

static int
plan_inline_planned_call(MJMethod *m, uint32_t w, int handler,
                         MJPlannedCallInfo *out)
{
    int is_bound = (handler == ROP_HANDLER_Call_BoundGeneral ||
                    handler == ROP_HANDLER_CallKw_BoundMethod);
    if (m->tier != MJ_TIER_OPT ||
        (!is_bound &&
         handler != ROP_HANDLER_Call_PyGeneral &&
         handler != ROP_HANDLER_CallKw_Plan) ||
        m->winfo[w].ebb_next != UINT32_MAX) {
        return 0;
    }
    _PyIRWord head = m->words[w];
    uint32_t wlen = (uint32_t)_PyIR_WordLength(head);
    uint32_t ret_w = w + wlen;
    if (ret_w >= m->nwords || !m->winfo[ret_w].is_head ||
        !m->winfo[ret_w].lowered || m->winfo[ret_w].entry_block < 0) {
        return 0;
    }
    uint32_t fb_idx = IR_D(head);
    if (fb_idx == IR_FB_SHARED) {
        return 0;
    }
    const _PyFbHeader *fh = _PyIR_FbEntry(m->words, fb_idx);
    if (fh == NULL || fh->kind != FB_CALL) {
        return 0;
    }
    const _PyFbCall *cfb = (const _PyFbCall *)fh;
    uint32_t fver = cfb->func_version;
    if (!_PyFunction_IsVersionValid(fver)) {
        return 0;
    }

    PyInterpreterState *interp = _PyInterpreterState_GET();
    const struct _func_version_cache_item *vslot =
        &interp->func_state.func_version_cache[fver % FUNC_VERSION_CACHE_SIZE];
    PyFunctionObject *live_func =
        (vslot->func != NULL && vslot->func->func_version == fver) ? vslot->func : NULL;
    const _PyCodeExec *callee_exec = _PyMethodPlan_ResolveCallExec(m->words, w);
    if (!mj_callee_exec_is_stable(callee_exec) ||
        !_PyMethodPlan_CodeCanFastEntry(callee_exec)) {
        return 0;
    }
    PyCodeObject *cco = callee_exec->code;
    unsigned int cflags = (unsigned int)cco->co_flags;
    if (!(cflags & CO_OPTIMIZED) ||
        (cflags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR |
                   CO_ITERABLE_COROUTINE | CO_VARARGS | CO_VARKEYWORDS)) ||
        cco->co_ncellvars != 0) {
        return 0;
    }
    const _PyBindPlan *plan;
    if (is_bound) {
        if (!build_bound_bind_plan(m, w, handler, cco, &out->plan_storage)) {
            return 0;
        }
        plan = &out->plan_storage;
    }
    else {
        plan = &cfb->plan;
    }
    uint16_t forbid =
        _Py_CALL_BIND_VARARGS | _Py_CALL_BIND_NEW_KWARGS |
        _Py_CALL_BIND_VIRTUAL_KWARGS | _Py_CALL_BIND_GENERATOR;
    if (!is_bound) {
        forbid |= _Py_CALL_BIND_LEAD;
    }
    if ((plan->flags & (_Py_CALL_BIND_VALID | forbid)) != _Py_CALL_BIND_VALID) {
        return 0;
    }
    if (is_bound && ((plan->flags & _Py_CALL_BIND_LEAD) == 0 || plan->filled < 1)) {
        return 0;
    }
    if (plan->positional != plan->filled ||
        plan->keywords > _Py_CALL_BIND_KEYWORD_CAPACITY) {
        return 0;
    }
    int nparams = cco->co_argcount + cco->co_kwonlyargcount;
    int nslots = (int)_PyCode_IR(cco)->nslots;
    if (nparams <= 0 || nparams > 12 || nslots < nparams || nslots > 64 ||
        plan->filled > cco->co_argcount) {
        return 0;
    }

    int has_self = _PyIR_CallHasSelf(head);
    int skip_self = (plan->flags & _Py_CALL_BIND_SKIP) != 0;
    if (skip_self && !has_self) {
        return 0;
    }
    if (is_bound && has_self && !skip_self) {
        return 0;
    }
    int first = skip_self ? 1 : 0;
    int caller_pos = (int)plan->positional - (is_bound ? 1 : 0);
    int nslot_ops = _PyIR_CallSlotOperands(head);
    if (nslot_ops != first + caller_pos + (int)plan->keywords) {
        return 0;
    }

    /* Check parameter coverage and verify no temporary operand is duplicated. */
    uint16_t filled_mask = 0;
    int fn_slot = (int)IR_B(head);
    int fn_is_local = (head & IR_F_LOCAL_B) != 0;
    int temp_slots[16];
    int ntemp_slots = 0;
    if (!fn_is_local) {
        temp_slots[ntemp_slots++] = fn_slot;
    }
    if (is_bound) {
        filled_mask |= 1u;
    }
    for (int i = 0; i < caller_pos; i++) {
        filled_mask |= (uint16_t)(1u << (i + (is_bound ? 1 : 0)));
        int op_idx = first + i;
        if (!_PyIR_CallOperandIsLocal(&m->words[w], op_idx)) {
            int sl = _PyIR_CallOperand(&m->words[w], op_idx);
            for (int t = 0; t < ntemp_slots; t++) {
                if (temp_slots[t] == sl) {
                    return 0;
                }
            }
            temp_slots[ntemp_slots++] = sl;
        }
    }
    for (int k = 0; k < (int)plan->keywords; k++) {
        uint16_t ds = plan->keyword_dest[k];
        if (ds >= (uint16_t)nparams || (filled_mask & (1u << ds))) {
            return 0;
        }
        filled_mask |= (uint16_t)(1u << ds);
        int op_idx = first + caller_pos + k;
        if (!_PyIR_CallOperandIsLocal(&m->words[w], op_idx)) {
            int sl = _PyIR_CallOperand(&m->words[w], op_idx);
            for (int t = 0; t < ntemp_slots; t++) {
                if (temp_slots[t] == sl) {
                    return 0;
                }
            }
            temp_slots[ntemp_slots++] = sl;
        }
    }

    Py_ssize_t baked_ndefaults = 0;
    int first_default = 0;
    uint16_t def_mask = plan->default_mask;
    if (def_mask != 0) {
        if (plan->need == 0 || plan->need > cco->co_argcount ||
            live_func == NULL || live_func->func_defaults == NULL ||
            !PyTuple_CheckExact(live_func->func_defaults)) {
            return 0;
        }
        baked_ndefaults = PyTuple_GET_SIZE(live_func->func_defaults);
        if (baked_ndefaults < (Py_ssize_t)plan->need ||
            baked_ndefaults > (Py_ssize_t)cco->co_argcount) {
            return 0;
        }
        first_default = cco->co_argcount - (int)baked_ndefaults;
        for (unsigned int bm = def_mask; bm; bm &= bm - 1) {
            int s = __builtin_ctz(bm);
            if (s < first_default || s >= cco->co_argcount ||
                (filled_mask & (1u << s))) {
                return 0;
            }
            filled_mask |= (uint16_t)(1u << s);
        }
    }

    uint16_t kwonly_mask = (plan->flags & _Py_CALL_BIND_GENERAL) ? plan->kwonly_mask : 0;
    uint32_t baked_kwver = 0;
    int nkw_defs = 0;
    if (kwonly_mask != 0) {
        if (live_func == NULL || live_func->func_kwdefaults == NULL ||
            !PyDict_CheckExact(live_func->func_kwdefaults)) {
            return 0;
        }
        PyDictObject *kwdict = (PyDictObject *)live_func->func_kwdefaults;
        if (kwdict->ma_values != NULL ||
            kwdict->ma_keys->dk_kind != DICT_KEYS_UNICODE) {
            return 0;
        }
        baked_kwver = _PyDict_GetKeysVersionForCurrentState(interp, kwdict);
        if (baked_kwver == 0) {
            return 0;
        }
        PyDictKeysObject *kkeys = kwdict->ma_keys;
        PyDictUnicodeEntry *kentries = DK_UNICODE_ENTRIES(kkeys);
        PyObject *names = cco->co_localsplusnames;
        if (names == NULL || !PyTuple_Check(names) ||
            PyTuple_GET_SIZE(names) < nparams) {
            return 0;
        }
        for (unsigned int bm = kwonly_mask; bm; bm &= bm - 1) {
            int j = __builtin_ctz(bm);
            int s = cco->co_argcount + j;
            if (s >= nparams || (filled_mask & (1u << s)) || nkw_defs >= 16) {
                return 0;
            }
            PyObject *kname = _PyTuple_GET_OBJECT(names, s);
            if (kname == NULL || !PyUnicode_CheckExact(kname)) {
                return 0;
            }
            int found = -1;
            for (Py_ssize_t ix = 0; ix < kkeys->dk_nentries; ix++) {
                if (kentries[ix].me_key == kname &&
                    !PyValue_IsNull(kentries[ix].me_value)) {
                    found = (int)ix;
                    break;
                }
            }
            if (found < 0) {
                return 0;
            }
            out->kw_dst_slot[nkw_defs] = s;
            out->kw_val_off[nkw_defs] =
                (int64_t)((const char *)&kentries[found].me_value -
                          (const char *)kkeys);
            nkw_defs++;
            filled_mask |= (uint16_t)(1u << s);
        }
    }
    if (filled_mask != (uint16_t)((1u << nparams) - 1u)) {
        return 0;
    }
    out->ret_w = ret_w;
    out->fver = fver;
    out->baked_kwver = baked_kwver;
    out->plan = plan;
    out->callee_exec = callee_exec;
    out->nparams = nparams;
    out->nslots = nslots;
    out->has_self = has_self;
    out->skip_self = skip_self;
    out->is_bound = is_bound;
    out->first = first;
    out->fn_slot = fn_slot;
    out->fn_is_local = fn_is_local;
    out->baked_ndefaults = baked_ndefaults;
    out->first_default = first_default;
    out->def_mask = def_mask;
    out->nkw_defs = nkw_defs;
    return 1;
}

static int
emit_inline_planned_call_guards(MJMethod *m, uint32_t w, MJBlockEmit *ebb_be,
                                const MJPlannedCallInfo *pc,
                                int32_t fallback_bid, _PyJitRef *out_fn_word,
                                _PyJitRef *out_meth_obj,
                                _PyJitRef *out_defs_ptr, _PyJitRef *out_kw_vals)
{
    _PyJitRef tstate = _PyMethodJit_BeThread(ebb_be);
    _PyJitRef zptr = _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_PTR, 0);
    _PyJitRef fn_word = _PyMethodJit_BeLoadHome(ebb_be, pc->fn_slot);
    if (mj_be_guard_present_object(ebb_be, fn_word, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef raw_obj = _PyMethodJit_BeEmitUnary(
        ebb_be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, fn_word);
    _PyJitRef raw_tp = _PyMethodJit_BeLoadFieldCached(
        ebb_be, raw_obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef fn_obj = raw_obj;
    *out_meth_obj = _PyJIT_NO_REF;
    if (pc->is_bound) {
        _PyJitRef is_meth = _PyMethodJit_BeEmitBinop(
            ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, raw_tp,
            _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)&PyMethod_Type));
        if (_PyMethodJit_BeEmitGuard(ebb_be, is_meth, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef wrefs = _PyMethodJit_BeLoadFieldCached(
            ebb_be, raw_obj, JIT_FIELD(Method_weakrefs), _PyJIT_REP_PTR, -1);
        _PyJitRef no_wr = _PyMethodJit_BeEmitBinop(
            ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, wrefs, zptr);
        if (_PyMethodJit_BeEmitGuard(ebb_be, no_wr, fallback_bid) < 0) {
            return -1;
        }
        fn_obj = _PyMethodJit_BeLoadFieldCached(
            ebb_be, raw_obj, JIT_FIELD(Method_func), _PyJIT_REP_PTR, -1);
        _PyJitRef ftp = _PyMethodJit_BeLoadFieldCached(
            ebb_be, fn_obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        _PyJitRef ftp_ok = _PyMethodJit_BeEmitBinop(
            ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, ftp,
            _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)&PyFunction_Type));
        if (_PyMethodJit_BeEmitGuard(ebb_be, ftp_ok, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef vvc = _PyMethodJit_BeLoadAtOff(
            ebb_be, fn_obj, (int64_t)offsetof(PyFunctionObject, func_value_vectorcall),
            _PyJIT_REP_PTR);
        _PyJitRef vvc_ok = _PyMethodJit_BeEmitBinop(
            ebb_be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, vvc, zptr);
        if (_PyMethodJit_BeEmitGuard(ebb_be, vvc_ok, fallback_bid) < 0) {
            return -1;
        }
        *out_meth_obj = raw_obj;
    }
    else {
        _PyJitRef tp_ok = _PyMethodJit_BeEmitBinop(
            ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, raw_tp,
            _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)&PyFunction_Type));
        if (_PyMethodJit_BeEmitGuard(ebb_be, tp_ok, fallback_bid) < 0) {
            return -1;
        }
    }
    _PyJitRef ver = _PyMethodJit_BeLoadFieldCached(
        ebb_be, fn_obj, JIT_FIELD(Function_version), _PyJIT_REP_I64, -1);
    _PyJitRef ver_ok = _PyMethodJit_BeEmitBinop(
        ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, ver,
        _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_I64, (int64_t)pc->fver));
    if (_PyMethodJit_BeEmitGuard(ebb_be, ver_ok, fallback_bid) < 0) {
        return -1;
    }
    if (pc->has_self) {
        int self_slot = _PyIR_CallOperand(&m->words[w], 0);
        _PyJitRef sw = _PyMethodJit_BeLoadHome(ebb_be, self_slot);
        _PyJitRef sp = _PyMethodJit_BeEmitUnary(
            ebb_be, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, sw);
        _PyJitRef self_ok = pc->skip_self
            ? _PyMethodJit_BeEmitBinop(
                ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, sp,
                _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_BOOL, 0))
            : sp;
        if (_PyMethodJit_BeEmitGuard(ebb_be, self_ok, fallback_bid) < 0) {
            return -1;
        }
    }

    /* Soundness: MAKE_FUNCTION copies code->co_version into func_version, so
     * distinct PyFunctionObjects created from the same PyCodeObject (e.g.
     * closures or lambdas with per-instance default arguments) share the same
     * Function.version.  Therefore func_defaults / func_kwdefaults must be
     * loaded dynamically from fn_obj and guarded for non-NULL / Tuple.size /
     * DictKeys.version / val.Present rather than baked under Function.version. */
    _PyJitRef defs_ptr = _PyJIT_NO_REF;
    if (pc->def_mask != 0) {
        defs_ptr = _PyMethodJit_BeLoadAtOff(
            ebb_be, fn_obj, (int64_t)offsetof(PyFunctionObject, func_defaults),
            _PyJIT_REP_PTR);
        _PyJitRef defs_nn = _PyMethodJit_BeEmitBinop(
            ebb_be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, defs_ptr, zptr);
        if (_PyMethodJit_BeEmitGuard(ebb_be, defs_nn, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef defs_sz = _PyMethodJit_BeLoadFieldCached(
            ebb_be, defs_ptr, JIT_FIELD(Tuple_size), _PyJIT_REP_I64, -1);
        _PyJitRef defs_sz_ok = _PyMethodJit_BeEmitBinop(
            ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, defs_sz,
            _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_I64, (int64_t)pc->baked_ndefaults));
        if (_PyMethodJit_BeEmitGuard(ebb_be, defs_sz_ok, fallback_bid) < 0) {
            return -1;
        }
    }

    if (pc->nkw_defs > 0) {
        _PyJitRef kwd_ptr = _PyMethodJit_BeLoadAtOff(
            ebb_be, fn_obj, (int64_t)offsetof(PyFunctionObject, func_kwdefaults),
            _PyJIT_REP_PTR);
        _PyJitRef kwd_nn = _PyMethodJit_BeEmitBinop(
            ebb_be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, kwd_ptr, zptr);
        if (_PyMethodJit_BeEmitGuard(ebb_be, kwd_nn, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef kwd_vals = _PyMethodJit_BeLoadFieldCached(
            ebb_be, kwd_ptr, JIT_FIELD(Dict_values), _PyJIT_REP_PTR, -1);
        _PyJitRef kwd_comb = _PyMethodJit_BeEmitBinop(
            ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, kwd_vals, zptr);
        if (_PyMethodJit_BeEmitGuard(ebb_be, kwd_comb, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef kkeys_ptr = _PyMethodJit_BeLoadFieldCached(
            ebb_be, kwd_ptr, JIT_FIELD(Dict_keys), _PyJIT_REP_PTR, -1);
        _PyJitRef kver = _PyMethodJit_BeLoadFieldCached(
            ebb_be, kkeys_ptr, JIT_FIELD(DictKeys_version), _PyJIT_REP_I64, -1);
        _PyJitRef kver_ok = _PyMethodJit_BeEmitBinop(
            ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, kver,
            _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_I64, (int64_t)pc->baked_kwver));
        if (_PyMethodJit_BeEmitGuard(ebb_be, kver_ok, fallback_bid) < 0) {
            return -1;
        }
        for (int ki = 0; ki < pc->nkw_defs; ki++) {
            out_kw_vals[ki] = _PyMethodJit_BeLoadAtOff(
                ebb_be, kkeys_ptr, pc->kw_val_off[ki], _PyJIT_REP_WORD);
            _PyJitRef present = _PyMethodJit_BeEmitUnary(
                ebb_be, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, out_kw_vals[ki]);
            if (_PyMethodJit_BeEmitGuard(ebb_be, present, fallback_bid) < 0) {
                return -1;
            }
        }
    }

    int64_t frame_bytes = (int64_t)offsetof(_PyInterpreterFrame, slots) +
                          (int64_t)pc->nslots * (int64_t)sizeof(PyValue);
    if (_PyMethodJit_BeEmitFrameSpaceGuard(ebb_be, tstate, frame_bytes,
                                           fallback_bid) < 0) {
        return -1;
    }

    *out_fn_word = fn_word;
    *out_defs_ptr = defs_ptr;
    return 0;
}
#endif

static int
try_expand_planned_call(MJMethod *m, uint32_t w, int handler, MJBlockEmit *ebb_be)
{
#if !defined(Py_GIL_DISABLED) && !defined(__EMSCRIPTEN__) && !defined(WORDS_BIGENDIAN)
    if (_PyMethodCfg_IsCold(m, jit_block_id(ebb_be->bid))) {
        return 0;
    }
    MJPlannedCallInfo pc;
    if (!plan_inline_planned_call(m, w, handler, &pc)) {
        return 0;
    }

    /* Emit cold fallback with the standard Call.PyGeneral / CallKw.Plan template. */
    int32_t fallback_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (fallback_bid < 0) {
        return -1;
    }
    if (_PyMethodJit_ExpandTemplateWord(m, w, handler, fallback_bid, 1, -1,
                                        NULL, UINT32_MAX, NULL) < 0) {
        return -1;
    }

    /* Hot guards (all before mutating any caller/datastack state). */
    _PyJitRef fn_word = _PyJIT_NO_REF;
    _PyJitRef meth_obj = _PyJIT_NO_REF;
    _PyJitRef defs_ptr = _PyJIT_NO_REF;
    _PyJitRef kw_vals[16];
    if (emit_inline_planned_call_guards(m, w, ebb_be, &pc, fallback_bid,
                                        &fn_word, &meth_obj,
                                        &defs_ptr, kw_vals) < 0) {
        return -1;
    }

    /* Commit: allocate child frame (no guards past this point). */
    _PyJitRef tstate = _PyMethodJit_BeThread(ebb_be);
    _PyJitRef frame = _PyMethodJit_BeFrame(ebb_be);
    _PyJitRef zword = _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_WORD, 0);
    _PyJitRef child = be_emit_frame_allocate(
        ebb_be, tstate, pc.nslots, pc.nparams, pc.callee_exec);
    _PyJitRef code_ref = _PyMethodJit_BeConst(
        ebb_be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)pc.callee_exec->code);
    _PyJitRef words_ref = _PyMethodJit_BeConst(
        ebb_be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)pc.callee_exec->words);
    if (pc.is_bound) {
        _PyJitRef im_func = _PyMethodJit_BeLoadFieldCached(
            ebb_be, meth_obj, JIT_FIELD(Method_func), _PyJIT_REP_PTR, -1);
        _PyJitRef fn_b = _PyMethodJit_BeEmitUnary(
            ebb_be, _PyJIT_OP_val_FromObject, _PyJIT_REP_WORD, im_func);
        _PyJitRef fn_owned = _PyMethodJit_BeDup(ebb_be, fn_b);
        _PyJitRef im_self = _PyMethodJit_BeLoadFieldCached(
            ebb_be, meth_obj, JIT_FIELD(Method_self), _PyJIT_REP_WORD, -1);
        _PyJitRef self_owned = _PyMethodJit_BeDup(ebb_be, im_self);
        _PyMethodJit_BeInitChildFrameHeader(
            ebb_be, child, frame, code_ref, words_ref, fn_owned, 0);
        _PyMethodJit_BeInitField(ebb_be, child, JIT_FIELD(Frame_slots), 0, self_owned);
        if (!pc.fn_is_local) {
            _PyMethodJit_BeStoreHome(ebb_be, pc.fn_slot, zword);
            _PyMethodJit_BeClose(ebb_be, fn_word);
        }
    }
    else {
        int borrow_fn = pc.fn_is_local;
        _PyJitRef fn_owned = fn_word;
        if (!borrow_fn) {
            _PyMethodJit_BeStoreHome(ebb_be, pc.fn_slot, zword);
        }
        _PyMethodJit_BeInitChildFrameHeader(
            ebb_be, child, frame, code_ref, words_ref, fn_owned, borrow_fn);
    }

    /* Fill child parameter slots: positional, keyword, defaults, kwdefaults. */
    int caller_pos = (int)pc.plan->filled - (pc.is_bound ? 1 : 0);
    int dst_shift = pc.is_bound ? 1 : 0;
    for (int i = 0; i < caller_pos; i++) {
        int op_idx = pc.first + i;
        int sl = _PyIR_CallOperand(&m->words[w], op_idx);
        _PyJitRef v = _PyMethodJit_BeLoadHome(ebb_be, sl);
        if (_PyIR_CallOperandIsLocal(&m->words[w], op_idx)) {
            v = _PyMethodJit_BeDup(ebb_be, v);
        }
        else {
            _PyMethodJit_BeStoreHome(ebb_be, sl, zword);
        }
        _PyMethodJit_BeInitField(
            ebb_be, child, JIT_FIELD(Frame_slots), (int64_t)(i + dst_shift), v);
    }
    for (int k = 0; k < (int)pc.plan->keywords; k++) {
        int op_idx = pc.first + caller_pos + k;
        int sl = _PyIR_CallOperand(&m->words[w], op_idx);
        _PyJitRef v = _PyMethodJit_BeLoadHome(ebb_be, sl);
        if (_PyIR_CallOperandIsLocal(&m->words[w], op_idx)) {
            v = _PyMethodJit_BeDup(ebb_be, v);
        }
        else {
            _PyMethodJit_BeStoreHome(ebb_be, sl, zword);
        }
        _PyMethodJit_BeInitField(
            ebb_be, child, JIT_FIELD(Frame_slots), (int64_t)pc.plan->keyword_dest[k], v);
    }
    if (pc.def_mask != 0) {
        for (unsigned int bm = pc.def_mask; bm; bm &= bm - 1) {
            int s = __builtin_ctz(bm);
            int idx = s - pc.first_default;
            _PyJitRef dv = _PyMethodJit_BeLoadFieldCached(
                ebb_be, defs_ptr, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD, (int64_t)idx);
            dv = _PyMethodJit_BeDup(ebb_be, dv);
            _PyMethodJit_BeInitField(
                ebb_be, child, JIT_FIELD(Frame_slots), (int64_t)s, dv);
        }
    }
    for (int ki = 0; ki < pc.nkw_defs; ki++) {
        _PyJitRef kv = _PyMethodJit_BeDup(ebb_be, kw_vals[ki]);
        _PyMethodJit_BeInitField(
            ebb_be, child, JIT_FIELD(Frame_slots), (int64_t)pc.kw_dst_slot[ki], kv);
    }

    /* Commit caller return_pc, instr_ptr, and tstate->current_frame. */
    _PyMethodJit_BeLinkCalleeFrame(
        ebb_be, tstate, frame, child, -1, &m->words[pc.ret_w]);
    _PyMethodJit_BePublishIp(ebb_be);

    uint16_t dst_slot = (uint16_t)IR_A(m->words[w]);
    JitBlockId bid = jit_block_id(ebb_be->bid);
    _PyMethodCfg_SetExitDispatch(m, bid, child, words_ref, 1);
    MJTermDispatch dp = *_PyMethodCfg_TermDispatch(m, bid);
    dp.fast_call = 1;
    dp.post_kind = MJ_FC_POST_NORMAL;
    dp.call_w = w;
    dp.ret_w = pc.ret_w;
    dp.dst_slot = dst_slot;
    dp.aux_slot = UINT16_MAX;
    dp.bail_return_slot = dst_slot;
    if (pc.callee_exec != NULL && pc.callee_exec->code != NULL) {
        dp.direct_callee = pc.callee_exec->code->_co_exec;
    }
    mj_configure_fast_call_tuple2(m, w, pc.ret_w, dst_slot, pc.callee_exec, &dp);
    _PyMethodCfg_UpdateDispatch(m, bid, &dp);
    return m->failed ? -1 : 1;
#else
    (void)m; (void)w; (void)handler; (void)ebb_be;
    return 0;
#endif
}

/* Inline exact-tuple CallEx.Py fast_call: when kwargs is absent (NULL) and
 * args is an exact tuple whose length matches the callee's co_argcount,
 * allocate and populate the child frame directly and enter jit_fast_entry. */
static int
try_expand_callex_py(MJMethod *m, uint32_t w, MJBlockEmit *ebb_be)
{
#if !defined(Py_GIL_DISABLED) && !defined(__EMSCRIPTEN__) && !defined(WORDS_BIGENDIAN)
    if (m->tier != MJ_TIER_OPT ||
        _PyMethodCfg_IsCold(m, jit_block_id(ebb_be->bid)) ||
        m->winfo[w].ebb_next != UINT32_MAX) {
        return 0;
    }
    _PyIRWord head = m->words[w];
    uint32_t wlen = (uint32_t)_PyIR_WordLength(head);
    uint32_t ret_w = w + wlen;
    if (ret_w >= m->nwords || !m->winfo[ret_w].is_head ||
        !m->winfo[ret_w].lowered || m->winfo[ret_w].entry_block < 0) {
        return 0;
    }
    uint32_t fb_idx = IR_D(head);
    if (fb_idx == IR_FB_SHARED) {
        return 0;
    }
    const _PyFbHeader *fh = _PyIR_FbEntry(m->words, fb_idx);
    if (fh == NULL || fh->kind != FB_CALL) {
        return 0;
    }
    const _PyFbCall *cfb = (const _PyFbCall *)fh;
    uint32_t fver = cfb->func_version;
    if (!_PyFunction_IsVersionValid(fver)) {
        return 0;
    }
    const _PyCodeExec *callee_exec = _PyMethodPlan_ResolveCallExec(m->words, w);
    if (!mj_callee_exec_is_stable(callee_exec) ||
        !_PyMethodPlan_CodeCanFastEntry(callee_exec)) {
        return 0;
    }
    PyCodeObject *cco = callee_exec->code;
    unsigned int cflags = (unsigned int)cco->co_flags;
    if (!(cflags & CO_OPTIMIZED) ||
        (cflags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR |
                   CO_ITERABLE_COROUTINE | CO_VARARGS | CO_VARKEYWORDS)) ||
        cco->co_kwonlyargcount != 0 || cco->co_ncellvars != 0) {
        return 0;
    }
    int nparams = cco->co_argcount;
    int nslots = (int)_PyCode_IR(cco)->nslots;
    if (nparams < 0 || nparams > 8 || nslots < nparams || nslots > 64) {
        return 0;
    }
    int nops = _PyIR_CallSlotOperands(head);
    if (nops < 1 || nops > 2) {
        return 0;
    }
    int fn_slot = (int)IR_B(head);
    int fn_is_local = (head & IR_F_LOCAL_B) != 0;
    int args_slot = _PyIR_CallOperand(&m->words[w], 0);
    int args_is_local = _PyIR_CallOperandIsLocal(&m->words[w], 0);
    if (!fn_is_local && !args_is_local && fn_slot == args_slot) {
        return 0;
    }
    int has_kw = (nops == 2);
    int kw_slot = has_kw ? _PyIR_CallOperand(&m->words[w], 1) : -1;

    int32_t fallback_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (fallback_bid < 0) {
        return -1;
    }
    if (_PyMethodJit_ExpandTemplateWord(m, w, ROP_HANDLER_CallEx_Py, fallback_bid,
                                        1, -1, NULL, UINT32_MAX, NULL) < 0) {
        return -1;
    }

    _PyJitRef tstate = _PyMethodJit_BeThread(ebb_be);
    _PyJitRef zptr = _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_PTR, 0);
    _PyJitRef zword = _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_WORD, 0);
    _PyJitRef fn_word = _PyMethodJit_BeLoadHome(ebb_be, fn_slot);
    if (mj_be_guard_present_object(ebb_be, fn_word, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef fn_obj = _PyMethodJit_BeEmitUnary(
        ebb_be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, fn_word);
    _PyJitRef fn_tp = _PyMethodJit_BeLoadFieldCached(
        ebb_be, fn_obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef tp_ok = _PyMethodJit_BeEmitBinop(
        ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, fn_tp,
        _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyFunction_Type));
    if (_PyMethodJit_BeEmitGuard(ebb_be, tp_ok, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef vvc = _PyMethodJit_BeLoadAtOff(
        ebb_be, fn_obj, (int64_t)offsetof(PyFunctionObject, func_value_vectorcall),
        _PyJIT_REP_PTR);
    _PyJitRef vvc_ok = _PyMethodJit_BeEmitBinop(
        ebb_be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, vvc, zptr);
    if (_PyMethodJit_BeEmitGuard(ebb_be, vvc_ok, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ver = _PyMethodJit_BeLoadFieldCached(
        ebb_be, fn_obj, JIT_FIELD(Function_version), _PyJIT_REP_I64, -1);
    _PyJitRef ver_ok = _PyMethodJit_BeEmitBinop(
        ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, ver,
        _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_I64, (int64_t)fver));
    if (_PyMethodJit_BeEmitGuard(ebb_be, ver_ok, fallback_bid) < 0) {
        return -1;
    }
    if (has_kw) {
        _PyJitRef kw_v = _PyMethodJit_BeLoadHome(ebb_be, kw_slot);
        _PyJitRef no_kw = _PyMethodJit_BeEmitBinop(
            ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, kw_v, zword);
        if (_PyMethodJit_BeEmitGuard(ebb_be, no_kw, fallback_bid) < 0) {
            return -1;
        }
    }
    _PyJitRef args_word = _PyMethodJit_BeLoadHome(ebb_be, args_slot);
    if (mj_be_guard_present_object(ebb_be, args_word, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef args_obj = _PyMethodJit_BeEmitUnary(
        ebb_be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args_word);
    _PyJitRef args_tp = _PyMethodJit_BeLoadFieldCached(
        ebb_be, args_obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef is_tup = _PyMethodJit_BeEmitBinop(
        ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, args_tp,
        _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyTuple_Type));
    if (_PyMethodJit_BeEmitGuard(ebb_be, is_tup, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
        ebb_be, args_obj, JIT_FIELD(Tuple_size), _PyJIT_REP_I64, -1);
    _PyJitRef sz_ok = _PyMethodJit_BeEmitBinop(
        ebb_be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, tsz,
        _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_I64, (int64_t)nparams));
    if (_PyMethodJit_BeEmitGuard(ebb_be, sz_ok, fallback_bid) < 0) {
        return -1;
    }
    int64_t frame_bytes = (int64_t)offsetof(_PyInterpreterFrame, slots) +
                          (int64_t)nslots * (int64_t)sizeof(PyValue);
    if (_PyMethodJit_BeEmitFrameSpaceGuard(ebb_be, tstate, frame_bytes,
                                           fallback_bid) < 0) {
        return -1;
    }

    /* Commit: allocate child frame and unpack tuple elements. */
    _PyJitRef frame = _PyMethodJit_BeFrame(ebb_be);
    _PyJitRef child = be_emit_frame_allocate(
        ebb_be, tstate, nslots, nparams, callee_exec);
    int borrow_fn = fn_is_local;
    if (!borrow_fn) {
        _PyMethodJit_BeStoreHome(ebb_be, fn_slot, zword);
    }
    _PyJitRef code_ref = _PyMethodJit_BeConst(
        ebb_be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)callee_exec->code);
    _PyJitRef words_ref = _PyMethodJit_BeConst(
        ebb_be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)callee_exec->words);
    _PyMethodJit_BeInitChildFrameHeader(
        ebb_be, child, frame, code_ref, words_ref, fn_word, borrow_fn);
    for (int i = 0; i < nparams; i++) {
        _PyJitRef elem = _PyMethodJit_BeLoadFieldCached(
            ebb_be, args_obj, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD, (int64_t)i);
        elem = _PyMethodJit_BeDup(ebb_be, elem);
        _PyMethodJit_BeInitField(
            ebb_be, child, JIT_FIELD(Frame_slots), (int64_t)i, elem);
    }
    if (!args_is_local) {
        /* Exact PyTuple_Type has no weakrefs/finalizers and every element was
         * just dup'd into child->slots[0..nparams-1], so close cannot invoke
         * Python or deallocate any element. */
        _PyMethodJit_BeStoreHome(ebb_be, args_slot, zword);
        _PyMethodJit_BeClose(ebb_be, args_word);
    }
    _PyMethodJit_BeLinkCalleeFrame(
        ebb_be, tstate, frame, child, -1, &m->words[ret_w]);
    _PyMethodJit_BePublishIp(ebb_be);

    uint16_t dst_slot = (uint16_t)IR_A(m->words[w]);
    JitBlockId bid = jit_block_id(ebb_be->bid);
    _PyMethodCfg_SetExitDispatch(m, bid, child, words_ref, 1);
    MJTermDispatch dp = *_PyMethodCfg_TermDispatch(m, bid);
    dp.fast_call = 1;
    dp.post_kind = MJ_FC_POST_NORMAL;
    dp.call_w = w;
    dp.ret_w = ret_w;
    dp.dst_slot = dst_slot;
    dp.aux_slot = UINT16_MAX;
    dp.bail_return_slot = dst_slot;
    if (callee_exec != NULL && callee_exec->code != NULL) {
        dp.direct_callee = callee_exec->code->_co_exec;
    }
    mj_configure_fast_call_tuple2(m, w, ret_w, dst_slot, callee_exec, &dp);
    _PyMethodCfg_UpdateDispatch(m, bid, &dp);
    return m->failed ? -1 : 1;
#else
    (void)m; (void)w; (void)ebb_be;
    return 0;
#endif
}

static uint64_t
compute_local_read_mask(const MJMethod *m)
{
    uint64_t mask = 0;
    const _PyIRWord *words = m->words;
    uint32_t nfixed = m->exec->nfixed;
    if (nfixed > 64u) {
        nfixed = 64u;
    }
    for (uint32_t w = 0; w < m->nwords; ) {
        _PyIRWord word = words[w];
        uint32_t wlen = (uint32_t)_PyIR_WordLength(word);
        if (wlen == 0) {
            return ~0ULL;
        }
        int h = IR_HANDLER(word);
        if (h == ROP_HANDLER_Unpack_Generic ||
            h == ROP_HANDLER_Unpack_Tuple ||
            h == ROP_HANDLER_Unpack_List)
        {
            uint32_t src = IR_B(word);
            if (src < nfixed) {
                mask |= (1ULL << src);
            }
            w += wlen;
            continue;
        }
        if (_PyIR_HandlerHasOperands(h)) {
            uint32_t callee = IR_B(word);
            if (callee < nfixed) {
                mask |= (1ULL << callee);
            }
            int nops = _PyIR_CallSlotOperands(word);
            for (int k = 0; k < nops; k++) {
                uint32_t s = (uint32_t)_PyIR_CallOperand(&words[w], k);
                if (s < nfixed) {
                    mask |= (1ULL << s);
                }
            }
            w += wlen;
            continue;
        }
        const _PyIRFormat *fmt = _PyIR_FormatOf(h);
        for (int f = 0; f < 4; f++) {
            int role = fmt->roles[f];
            uint32_t val = (uint32_t)((word >> (16 + 12 * f)) & IR_FIELD_MAX);
            if (role == _PyIR_ROLE_LOCAL_IN ||
                role == _PyIR_ROLE_LOCAL_CLEAR ||
                role == _PyIR_ROLE_LOCAL_MOVE ||
                role == _PyIR_ROLE_CELL ||
                role >= _PyIR_ROLE_SRC)
            {
                if (val < nfixed) {
                    mask |= (1ULL << val);
                }
            }
            else if (role == _PyIR_ROLE_GROUP) {
                for (uint32_t g = 0; g < 4u && val + g < nfixed; g++) {
                    mask |= (1ULL << (val + g));
                }
            }
        }
        if (fmt->operands == _PyIR_OPERANDS_SPANS) {
            int nspans = _PyIR_SpanCountFields(fmt);
            for (int sp = 0; sp < nspans; sp++) {
                int first = 0, is_src = 0;
                int cnt = _PyIR_SpanBoundsForHandle(&words[w], h,
                                                    _PyIR_SpanHandle(sp),
                                                    &first, &is_src);
                if (is_src) {
                    for (int k = 0; k < cnt; k++) {
                        uint32_t s = (uint32_t)_PyIR_SpanElement(
                            &words[w], h, first + k);
                        if (s < nfixed) {
                            mask |= (1ULL << s);
                        }
                    }
                }
            }
        }
        w += wlen;
    }
    return mask;
}

static int
expand_unpack_is_compact_polymorphic(const MJMethod *m, uint32_t w, uint16_t h)
{
    if (h != ROP_HANDLER_Unpack_Tuple && h != ROP_HANDLER_Unpack_List) {
        return 0;
    }
    int n = (int)IR_A(m->words[w]);
    if (!m->plan.compact_unpack && n <= MJ_UNPACK_SINGLE_INLINE_MAX) {
        return 0;
    }
    if ((m->code->co_flags & CO_OPTIMIZED) == 0) {
        return 0;
    }
    int nfixed = (int)m->exec->nfixed;
    const _PyIRWord *head = &m->words[w];
    for (int k = 0; k < n; k++) {
        int slot = _PyIR_SpanElement(head, ROP_HANDLER_Unpack_Generic, k);
        if (slot >= nfixed) {
            return 0;
        }
    }
    return 1;
}

#if !defined(Py_GIL_DISABLED) && !defined(Py_TRACE_REFS) && !defined(WITH_DTRACE)
static int
expand_all_shared_yield_groups(MJMethod *m, uint32_t n_hot_yields,
                               uint8_t **out_done)
{
    uint32_t *ywords = _PyJitZone_Alloc(
        &m->zone, (size_t)n_hot_yields * sizeof(uint32_t));
    uint8_t *shared_yield_done = _PyJitZone_Alloc(&m->zone, (size_t)m->nwords);
    if (ywords == NULL || shared_yield_done == NULL) {
        return -1;
    }
    uint32_t ny = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head || !m->winfo[w].lowered ||
            m->winfo[w].ebb_head != w || m->winfo[w].miss_generic != 0)
        {
            continue;
        }
        uint16_t uh = m->winfo[w].handler;
        if ((uh == ROP_HANDLER_Yield_Ordinary ||
             uh == ROP_HANDLER_YieldFrom_Delegated) &&
            m->winfo[w].entry_block >= 0 &&
            !_PyMethodCfg_IsCold(m, jit_block_id(m->winfo[w].entry_block)))
        {
            ywords[ny++] = w;
        }
    }
    uint32_t pos = 0;
    while (pos + 2 <= ny) {
        uint32_t rem = ny - pos;
        uint32_t gcnt = (rem > MJ_SHARED_YIELD_GROUP_MAX)
            ? MJ_SHARED_YIELD_GROUP_MAX : rem;
        /* Avoid leaving a single orphan yield when chunking >16 yields. */
        if (rem - gcnt == 1) {
            gcnt--;
        }
        if (_PyMethodSpecial_ExpandSharedYieldGroup(m, &ywords[pos], gcnt) < 0) {
            return -1;
        }
        for (uint32_t i = 0; i < gcnt; i++) {
            shared_yield_done[ywords[pos + i]] = 1;
        }
        pos += gcnt;
    }
    *out_done = shared_yield_done;
    return 0;
}
#endif

static void
prescan_method_expansion(const MJMethod *m, int is_baseline,
                         uint32_t *out_unpack_elems,
                         uint32_t *out_hot_ret_empty,
                         uint32_t *out_hot_yields)
{
    uint32_t unpack_elems_total = 0;
    uint32_t n_hot_ret_empty = 0;
    uint32_t n_hot_yields = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head || !m->winfo[w].lowered) {
            continue;
        }
        uint16_t uh = m->winfo[w].handler;
        if (uh == ROP_HANDLER_Unpack_Tuple ||
            uh == ROP_HANDLER_Unpack_List ||
            uh == ROP_HANDLER_Unpack_Generic)
        {
            unpack_elems_total += (uint32_t)IR_A(m->words[w]);
        }
        else if (!is_baseline && uh == ROP_HANDLER_Return_Empty)
        {
            uint32_t eh = m->winfo[w].ebb_head;
            int32_t eb = (eh < m->nwords) ? m->winfo[eh].entry_block : -1;
            if (eb >= 0 && !_PyMethodCfg_IsCold(m, jit_block_id(eb))) {
                n_hot_ret_empty++;
            }
        }
#if !defined(Py_GIL_DISABLED) && !defined(Py_TRACE_REFS) && !defined(WITH_DTRACE)
        else if (!is_baseline &&
                 (m->code->co_flags & CO_ASYNC_GENERATOR) == 0 &&
                 (uh == ROP_HANDLER_Yield_Ordinary ||
                  uh == ROP_HANDLER_YieldFrom_Delegated) &&
                 m->winfo[w].ebb_head == w &&
                 m->winfo[w].miss_generic == 0 &&
                 m->winfo[w].entry_block >= 0 &&
                 !_PyMethodCfg_IsCold(m, jit_block_id(m->winfo[w].entry_block)))
        {
            n_hot_yields++;
        }
#endif
    }
    *out_unpack_elems = unpack_elems_total;
    *out_hot_ret_empty = n_hot_ret_empty;
    *out_hot_yields = n_hot_yields;
}

static void
mj_expand_compact_dead_consts(MJMethod *m)
{
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        (void)_PyMethodCfg_CompactBlockIR(m, jit_block_id((int32_t)bi));
    }
}

static int
mj_emit_entry_global_identity_guards(MJMethod *m)
{
    if (m->tier != MJ_TIER_OPT || m->code == NULL ||
        (m->code->co_flags & CO_OPTIMIZED) == 0 ||
        m->plan.compile_globals == NULL ||
        m->nwords <= 2 ||
        !m->winfo[0].is_head || !m->winfo[0].lowered ||
        m->winfo[0].handler != ROP_HANDLER_Start_Frame ||
        _PyIR_StaticTarget(m->words, 0) != 2 ||
        !m->winfo[2].is_head || !m->winfo[2].lowered ||
        !mj_viter_role_is_none(m->winfo[2].viter_role))
    {
        return 0;
    }
    int32_t w0_bid = m->winfo[0].entry_block;
    int32_t w2_bid = m->winfo[2].entry_block;
    JitBlockId w0_id = jit_block_id(w0_bid);
    JitBlockId w2_id = jit_block_id(w2_bid);
    if (w0_bid < 0 || w2_bid < 0 || w0_bid == w2_bid ||
        _PyMethodCfg_IsCold(m, w0_id) || _PyMethodCfg_IsCold(m, w2_id) ||
        _PyMethodCfg_PyWord(m, w2_id) != 2 || _PyMethodCfg_NoExtEntry(m, w2_id))
    {
        return 0;
    }
    MJTermKind w0_term = _PyMethodCfg_TermKind(m, w0_id);
    if ((w0_term != MJ_TERM_JUMP && w0_term != MJ_TERM_BRANCH) ||
        _PyMethodCfg_Succ(m, w0_id, 0).v != w2_bid)
    {
        return 0;
    }

    /* Classify hot blocks as unconditional entry-path (straight-line from
     * w2_bid before any branch) or loop-covered (part of a backward Jump.Warm
     * loop span) so a single cold/rare branch global load (e.g. a 10% hit path
     * calling math.sqrt) does not pay an unconditional entry guard on 100% of
     * calls. */
    uint8_t *blk_flags = _PyJitZone_Alloc(&m->zone, (size_t)_PyMethodCfg_NumBlocks(m));
    uint32_t *work = _PyJitZone_Alloc(&m->zone, (size_t)_PyMethodCfg_NumBlocks(m) * sizeof(uint32_t));
    if (blk_flags == NULL || work == NULL) {
        m->failed = 1;
        return -1;
    }
    memset(blk_flags, 0, (size_t)_PyMethodCfg_NumBlocks(m));
    /* Bit 1: unconditional hot entry path from w2_bid (follows single-hot-
     * successor blocks such as MJ_TERM_JUMP or hot-fast-path vs cold-fallback
     * MJ_TERM_CASES/MJ_TERM_BRANCH, stopping at multi-hot-way Python branches). */
    int32_t cur = w2_bid;
    while (cur >= 0 && (uint32_t)cur < _PyMethodCfg_NumBlocks(m) &&
           !_PyMethodCfg_IsCold(m, jit_block_id(cur)) && (blk_flags[cur] & 1u) == 0)
    {
        blk_flags[cur] |= 1u;
        JitBlockId cbid = jit_block_id(cur);
        int ns = mj_term_nsucc(m, cbid);
        int32_t hot_succ = -1;
        int nhot = 0;
        for (int si = 0; si < ns; si++) {
            int32_t sb = _PyMethodCfg_Succ(m, cbid, si).v;
            if (sb >= 0 && (uint32_t)sb < _PyMethodCfg_NumBlocks(m) &&
                !_PyMethodCfg_IsCold(m, jit_block_id(sb))) {
                if (nhot == 0 || sb != hot_succ) {
                    hot_succ = sb;
                    nhot++;
                }
            }
        }
        if (nhot == 1) {
            cur = hot_succ;
        }
        else {
            break;
        }
    }
    /* Bit 2: inside a loop (seed from in_loop word entry blocks and propagate
     * to internal py_word < 0 continuation blocks of those words). */
    uint32_t qh = 0, qt = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered &&
            m->winfo[w].in_loop && m->winfo[w].entry_block >= 0)
        {
            uint32_t ebid = (uint32_t)m->winfo[w].entry_block;
            if (ebid < _PyMethodCfg_NumBlocks(m) &&
                !_PyMethodCfg_IsCold(m, jit_block_id((int32_t)ebid)) &&
                (blk_flags[ebid] & 2u) == 0)
            {
                blk_flags[ebid] |= 2u;
                work[qt++] = ebid;
            }
        }
    }
    while (qh < qt) {
        JitBlockId ubid = jit_block_id((int32_t)work[qh++]);
        int ns = mj_term_nsucc(m, ubid);
        for (int si = 0; si < ns; si++) {
            int32_t sb = _PyMethodCfg_Succ(m, ubid, si).v;
            if (sb >= 0 && (uint32_t)sb < _PyMethodCfg_NumBlocks(m) &&
                !_PyMethodCfg_IsCold(m, jit_block_id(sb)) &&
                _PyMethodCfg_PyWord(m, jit_block_id(sb)) < 0 &&
                (blk_flags[sb] & 2u) == 0)
            {
                blk_flags[sb] |= 2u;
                work[qt++] = (uint32_t)sb;
            }
        }
    }

    uint32_t g_blocks = 0, b_blocks = 0;
    int g_hot_worthy = 0, b_hot_worthy = 0;
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        if (_PyMethodCfg_IsCold(m, bid) || ir == NULL) {
            continue;
        }
        int blk_g = 0, blk_b = 0;
        JitInsSpan sp = _PyJitIR_Span(ir);
        for (uint32_t k = 0; k < sp.n; k++) {
            const _PyJitIns *ins = &sp.ins[k];
            if (ins->op != _PyJIT_OP_obj_LoadField || ins->nargs != 1) {
                continue;
            }
            if (ins->field != _PyJIT_FIELD_Function_globals &&
                ins->field != _PyJIT_FIELD_Function_builtins)
            {
                continue;
            }
            _PyJitRef base = _PyJitSpan_Operands(sp, ins)[0];
            if (base >= k ||
                sp.ins[base].op != _PyJIT_OP_frame_LoadHdr ||
                sp.ins[base].field != _PyJIT_FIELD_Frame_funcobj ||
                sp.ins[base].nargs != 1)
            {
                continue;
            }
            _PyJitRef fr = _PyJitSpan_Operands(sp, &sp.ins[base])[0];
            if (fr >= base || sp.ins[fr].op != _PyJIT_OP_core_Frame) {
                continue;
            }
            if (ins->field == _PyJIT_FIELD_Function_globals) {
                blk_g = 1;
            }
            else if (m->plan.compile_builtins != NULL) {
                blk_b = 1;
            }
        }
        if (blk_g) {
            g_blocks++;
            if (blk_flags[bi] != 0) {
                g_hot_worthy = 1;
            }
        }
        if (blk_b) {
            b_blocks++;
            if (blk_flags[bi] != 0) {
                b_hot_worthy = 1;
            }
        }
    }
    int need_g = g_hot_worthy || g_blocks >= 2;
    int need_b = b_hot_worthy || b_blocks >= 2;
    if (!need_g && !need_b) {
        return 0;
    }

    int32_t bail_bid = _PyMethodCfg_GetInterpretBlock(m, 2).v;
    int32_t guard_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (bail_bid < 0 || guard_bid < 0) {
        return -1;
    }
    /* guard_bid fronts word 2's entry point (traversed by Start.Frame,
     * Resume.Poll, fast_entry, and leaf_entry), while w2_bid retains its
     * py_word / has_body_gate and internal backedges stay on w2_bid. */
    m->winfo[2].entry_block = guard_bid;

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, guard_bid, 2, MJ_FRAME_LIVE, NULL);
    _PyJitRef fr = _PyMethodJit_BeFrame(&be);
    _PyJitRef fn = _PyMethodJit_BeLoadFieldCached(
        &be, fr, JIT_FIELD(Frame_funcobj), _PyJIT_REP_PTR, -1);
    if (need_g) {
        _PyJitRef fg = _PyMethodJit_BeLoadFieldCached(
            &be, fn, JIT_FIELD(Function_globals), _PyJIT_REP_PTR, -1);
        _PyJitRef ok = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, fg,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)m->plan.compile_globals));
        if (_PyMethodJit_BeEmitGuard(&be, ok, bail_bid) < 0) {
            return -1;
        }
    }
    if (need_b) {
        _PyJitRef fb = _PyMethodJit_BeLoadFieldCached(
            &be, fn, JIT_FIELD(Function_builtins), _PyJIT_REP_PTR, -1);
        _PyJitRef ok = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, fb,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)m->plan.compile_builtins));
        if (_PyMethodJit_BeEmitGuard(&be, ok, bail_bid) < 0) {
            return -1;
        }
    }
    _PyMethodCfg_SetJump(m, jit_block_id(be.bid), w2_id);

    /* Redirect Start.Frame (w0) and Resume.Poll (w1) edges to guard_bid. */
    JitBlockId guard_id = jit_block_id(guard_bid);
    int w0_ns = mj_term_nsucc(m, w0_id);
    for (int i = 0; i < w0_ns && i < 2; i++) {
        if (_PyMethodCfg_Succ(m, w0_id, i).v == w2_bid) {
            _PyMethodCfg_SetSucc(m, w0_id, i, guard_id);
        }
    }
    if (m->winfo[1].is_head && m->winfo[1].lowered &&
        m->winfo[1].handler == ROP_HANDLER_Resume_Poll &&
        m->winfo[1].entry_block >= 0)
    {
        JitBlockId w1_id = jit_block_id(m->winfo[1].entry_block);
        int w1_ns = mj_term_nsucc(m, w1_id);
        for (int i = 0; i < w1_ns && i < 2; i++) {
            if (_PyMethodCfg_Succ(m, w1_id, i).v == w2_bid) {
                _PyMethodCfg_SetSucc(m, w1_id, i, guard_id);
            }
        }
    }
    return m->failed ? -1 : 0;
}

int
_PyMethodJit_ExpandMethod(MJMethod *m)
{
    MJEbbState *ebb = _PyJitZone_Alloc(&m->zone, sizeof(*ebb));
    if (ebb == NULL) {
        m->failed = 1;
        return -1;
    }
    int is_baseline = (m->tier == MJ_TIER_BASELINE);
    uint32_t unpack_elems_total = 0;
    uint32_t n_hot_ret_empty = 0;
    uint32_t n_hot_yields = 0;
    prescan_method_expansion(m, is_baseline, &unpack_elems_total,
                             &n_hot_ret_empty, &n_hot_yields);
    (void)n_hot_yields;
    /* Gate shared Return.Empty / Yield tails so small hot methods keep
     * per-site BTB prediction and avoid tpl spill/reload overhead while
     * large / high-multiplicity functions still get full I-cache compaction. */
    m->plan.enable_shared_ret_tails = (!is_baseline &&
        (n_hot_ret_empty >= 3 || (n_hot_ret_empty >= 2 && m->nwords >= 48)))
        ? 1 : 0;
    m->plan.compact_unpack = (unpack_elems_total > MJ_UNPACK_INLINE_BUDGET) ? 1 : 0;
    m->plan.local_read_mask = (m->plan.compact_unpack || unpack_elems_total > (uint32_t)MJ_UNPACK_SINGLE_INLINE_MAX)
        ? compute_local_read_mask(m) : ~0ULL;

#if !defined(Py_GIL_DISABLED) && !defined(Py_TRACE_REFS) && !defined(WITH_DTRACE)
    uint8_t *shared_yield_done = NULL;
    if (!is_baseline &&
        (n_hot_yields >= 4 || (n_hot_yields >= 3 && m->nwords >= 48)))
    {
        if (expand_all_shared_yield_groups(m, n_hot_yields,
                                           &shared_yield_done) < 0)
        {
            return -1;
        }
    }
#endif
    /* Place the Tier-1 entry promotion countdown at the post-Start.Frame
     * entry word (word 2) so Python calls, C-to-Python calls, and generators
     * (whose _PyEval_StartFrame enters directly at word 2) all count uniformly
     * without double-counting. */
    uint32_t t1_entry_word = UINT32_MAX;
    if (is_baseline && m->unit->warm_heads && m->nwords > 2 &&
        m->winfo[0].is_head && m->winfo[0].lowered &&
        m->winfo[0].handler == ROP_HANDLER_Start_Frame &&
        m->winfo[1].is_head && m->winfo[1].handler == ROP_HANDLER_Resume_Poll &&
        _PyIR_StaticTarget(m->words, 0) == 2 &&
        m->winfo[2].is_head && m->winfo[2].lowered &&
        m->winfo[2].ebb_head == 2 && m->winfo[2].entry_block >= 0) {
        t1_entry_word = 2;
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head || !m->winfo[w].lowered ||
            m->winfo[w].ebb_head != w ||
            m->winfo[w].buf_set2d_consumed ||
            m->winfo[w].buf_in_lease_win ||
            mj_viter_role_eq(m->winfo[w].viter_role, MJ_VITER_ROLE_PROLOGUE_CONSUMED) ||
            mj_viter_role_eq(m->winfo[w].viter_role, MJ_VITER_ROLE_UNPACK_CONSUMED)) {
            continue;
        }
#if !defined(Py_GIL_DISABLED) && !defined(Py_TRACE_REFS) && !defined(WITH_DTRACE)
        if (shared_yield_done != NULL && shared_yield_done[w]) {
            continue;
        }
#endif
        uint16_t h = m->winfo[w].handler;
        if (m->winfo[w].miss_generic != 0 &&
            !expand_unpack_is_compact_polymorphic(m, w, h))
        {
            if (expand_miss_generic(m, w, m->winfo[w].miss_generic) < 0) {
                return -1;
            }
        }
        int rc = 0;
        MJSpecialHandler special = _PyMethodPlan_SpecialHandler(h);
        if (special != MJ_SPECIAL_NONE) {
            if (is_baseline) {
                rc = expand_tier1_special_word(m, w, special, t1_entry_word);
            }
            else if (special == MJ_SPECIAL_START_FRAME) {
                rc = expand_tier2_start_frame(m, w);
            }
            else {
                rc = _PyMethodJit_ExpandSpecial(m, w, special);
            }
        }
#ifndef Py_GIL_DISABLED
        else if (!is_baseline && m->winfo[w].buf_lease_end_w != UINT32_MAX) {
            rc = _PyMethodSpecial_ExpandBufferLeaseWindow(m, w);
        }
#endif
        else if (!is_baseline && m->winfo[w].buf_set2d_w != UINT32_MAX) {
            rc = _PyMethodSpecial_ExpandFusedBufferSet2D(m, w);
        }
#ifndef Py_GIL_DISABLED
        else if (!is_baseline && m->winfo[w].buf_get2d_w != UINT32_MAX) {
            rc = _PyMethodSpecial_ExpandFusedBufferGet2D(m, w);
        }
#endif
        else if (!is_baseline &&
                 mj_viter_role_eq(m->winfo[w].viter_role, MJ_VITER_ROLE_PROLOGUE_HEAD)) {
            rc = _PyMethodSpecial_ExpandVirtualIterPrologue(m, w);
        }
        else if (!is_baseline &&
                 mj_viter_role_eq(m->winfo[w].viter_role, MJ_VITER_ROLE_HEADER)) {
            rc = _PyMethodSpecial_ExpandVirtualIterHeader(m, w);
        }
        else if (h == ROP_HANDLER_ForIter_Generic) {
            int32_t entry_bid = m->winfo[w].entry_block;
            if (w == t1_entry_word) {
                int32_t body_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
                int32_t promote_bid = mj_new_tier1_promote_block(m, 1, 1);
                if (body_bid < 0 || promote_bid < 0) {
                    return -1;
                }
                MJBlockEmit pre;
                _PyMethodJit_BeInit(&pre, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
                _PyJitRef keep = mj_emit_tier1_countdown_keep(m, &pre, 1);
                _PyMethodCfg_SetBranch(m, jit_block_id(pre.bid), keep,
                                       jit_block_id(body_bid),
                                       jit_block_id(promote_bid));
                entry_bid = body_bid;
            }
            rc = _PyMethodSpecial_ExpandForIterGeneric(m, w, entry_bid, -1);
        }
        else {
            int32_t ebb_bid = m->winfo[w].entry_block;
            MJBlockEmit ebb_be;
            _PyMethodJit_BeInit(&ebb_be, m, ebb_bid, w, MJ_FRAME_LIVE, ebb);
            if (w == t1_entry_word && emit_tier1_entry_guard(m, &ebb_be) < 0) {
                return -1;
            }
            int inlined = 0;
            if (!is_baseline && h == ROP_HANDLER_ForIter_Range &&
                m->winfo[w].ebb_next == UINT32_MAX) {
                inlined = _PyMethodSpecial_ExpandForIterRange(m, w, ebb_bid);
                if (inlined < 0) {
                    return -1;
                }
            }
            if (inlined == 0 && !is_baseline && _PyMethodInline_IsCandidateHandler(h)) {
                inlined = _PyMethodJit_TryInlineCall(m, w, h, &ebb_be);
                if (inlined < 0) {
                    return -1;
                }
            }
            if (inlined == 0 && !is_baseline &&
                (h == ROP_HANDLER_Call_Exact ||
                 h == ROP_HANDLER_Call_BoundExact)) {
                inlined = try_expand_leaf_call(m, w, h, &ebb_be);
                if (inlined < 0) {
                    return -1;
                }
            }
            if (inlined == 0 && !is_baseline &&
                (h == ROP_HANDLER_Call_PyGeneral ||
                 h == ROP_HANDLER_CallKw_Plan ||
                 h == ROP_HANDLER_Call_BoundGeneral ||
                 h == ROP_HANDLER_CallKw_BoundMethod)) {
                inlined = try_expand_planned_call(m, w, h, &ebb_be);
                if (inlined < 0) {
                    return -1;
                }
            }
            if (inlined == 0 && !is_baseline &&
                h == ROP_HANDLER_CallEx_Py) {
                inlined = try_expand_callex_py(m, w, &ebb_be);
                if (inlined < 0) {
                    return -1;
                }
            }
            if (inlined == 0 && !is_baseline &&
                h == ROP_HANDLER_Call_Generic) {
                inlined = _PyMethodLower_TryExpandCallGenericFastPy(m, w, &ebb_be);
                if (inlined < 0) {
                    return -1;
                }
            }
            if (inlined > 0) {
                assert(m->winfo[w].ebb_next == UINT32_MAX);
                rc = 0;
            }
            else {
                /* Expand the planned EBB chain w -> ebb_next -> ... cleanly
                 * without ever clobbering block terminators or entry blocks. */
                uint32_t cur_w = w;
                for (;;) {
                    uint32_t next_w = m->winfo[cur_w].ebb_next;
                    int ebb_continued = 0;
                    rc = _PyMethodJit_ExpandTemplateWord(
                        m, cur_w, m->winfo[cur_w].handler, ebb_bid, 0, -1,
                        &ebb_be, next_w, &ebb_continued);
                    if (rc < 0 || m->failed) {
                        return -1;
                    }
                    if (!ebb_continued || next_w == UINT32_MAX) {
                        assert(ebb->baked_cold_bid < 0);
                        break;
                    }
                    if (m->winfo[next_w].miss_generic != 0) {
                        if (expand_miss_generic(m, next_w, m->winfo[next_w].miss_generic) < 0) {
                            return -1;
                        }
                    }
                    /* Respect block IR/guard caps by cleanly linking to a fresh
                     * hot continuation block (still covered by w's body_gate). */
                    ebb_bid = ebb_be.bid;
                    JitBlockId ebb_id = jit_block_id(ebb_bid);
                    if (_PyJitIR_NIns(_PyMethodCfg_BlockIR(m, ebb_id)) >= 560 ||
                        _PyMethodCfg_NumGuards(m, ebb_id) >= MJ_MAX_BLOCK_GUARDS - 16) {
                        assert(ebb->baked_cold_bid < 0);
                        int32_t next_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
                        if (next_bid < 0) {
                            return -1;
                        }
                        _PyMethodCfg_SetJump(m, ebb_id, jit_block_id(next_bid));
                        ebb_bid = next_bid;
                        _PyMethodJit_BeInit(&ebb_be, m, ebb_bid, next_w,
                                            MJ_FRAME_LIVE, ebb);
                    }
                    cur_w = next_w;
                }
            }
        }
        if (rc < 0 || m->failed) {
            return -1;
        }
    }
    if (!is_baseline && m->regions.nviter_loops > 0) {
        if (_PyMethodSpecial_FinalizeVirtualIters(m) < 0 || m->failed) {
            return -1;
        }
    }
    if (!is_baseline) {
        if (mj_emit_entry_global_identity_guards(m) < 0 || m->failed) {
            return -1;
        }
    }
    /* Compact dead core.Const / dead pure ops emitted during template
     * expansion and EBB folding before any optimization pass runs. */
    mj_expand_compact_dead_consts(m);
    return 0;
}

static _PyJitRef
t2_take_elem(MJBlockEmit *be, int is_const, int64_t cw, int src,
             int nfixed, int allow_move, int nlocals, uint8_t *skip_slot,
             int other_src, int *out_moved)
{
    if (is_const) {
        return _PyMethodJit_BeDup(be, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, cw));
    }
    if (allow_move && src < nlocals && src < 64 && !skip_slot[src] &&
        src != other_src) {
        *out_moved = src;
        skip_slot[src] = 1;
        return _PyMethodJit_BeLoadHome(be, src);
    }
    _PyJitRef v = _PyMethodJit_BeLoadHome(be, src);
    if (src < nfixed) {
        return _PyMethodJit_BeDup(be, v);
    }
    _PyMethodJit_BeStoreHome(be, src, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
    return v;
}

static void
t2_emit_depart(MJBlockEmit *be, _PyJitRef *out_dying)
{
    _PyJitIns md = {
        .op = _PyJIT_OP_frame_MarkDeparture, .rep = _PyJIT_REP_NONE,
        .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP,
    };
    (void)_PyMethodJit_BeEmit(be, &md, NULL);
    _PyJitRef frame = _PyMethodJit_BeFrame(be);
    _PyJitRef caller = _PyMethodJit_BeLoadFieldCached(
        be, frame, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    _PyMethodJit_BeInitField(be, _PyMethodJit_BeThread(be),
                             JIT_FIELD(Thread_current_frame), -1, caller);
    *out_dying = frame;
}

static int
t2_emit_inline_retire(MJMethod *m, MJBlockEmit *be, uint32_t ret_w,
                      _PyJitRef tstate_ref, _PyJitRef dying,
                      int nlocals, int nconst, int skip_discard,
                      const uint8_t *skip_slot, int moved0, int moved1,
                      int32_t exit_bid)
{
    int32_t cold_retire = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (cold_retire < 0) {
        return -1;
    }
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, cold_retire, ret_w, MJ_FRAME_LIVE, NULL);
    if (moved0 >= 0) {
        _PyMethodJit_BeStoreHome(&cbe, moved0, _PyMethodJit_BeConst(&cbe, _PyJIT_REP_WORD, 0));
    }
    if (moved1 >= 0) {
        _PyMethodJit_BeStoreHome(&cbe, moved1, _PyMethodJit_BeConst(&cbe, _PyJIT_REP_WORD, 0));
    }
    _PyJitRef ca[4] = {
        _PyMethodJit_BeThread(&cbe), _PyMethodJit_BeFrame(&cbe),
        _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, (int64_t)nlocals),
        _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, (int64_t)nconst),
    };
    (void)_PyMethodJit_BeEmitOp(&cbe, _PyJIT_OP_own_RetireFixed,
                                _PyJIT_REP_NONE, 0, 0, ca, 4);
    _PyMethodCfg_SetJump(m, jit_block_id(cbe.bid), jit_block_id(exit_bid));

    _PyJitRef chunk = _PyMethodJit_BeLoadAtOff(
        be, tstate_ref, (int64_t)offsetof(PyThreadState, datastack_chunk),
        _PyJIT_REP_PTR);
    _PyJitRef data0 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR,
        chunk, _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                    (int64_t)offsetof(_PyStackChunk, data)));
    _PyJitRef not_head = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, dying, data0);
    if (_PyMethodJit_BeEmitGuard(be, not_head, cold_retire) < 0) {
        return -1;
    }

    int discard = nlocals + nconst;
    mj_frame_mark_retired(be);
    _PyJitRef zero_w = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
    if (moved0 >= 0) {
        _PyMethodJit_BeStoreHome(be, moved0, zero_w);
    }
    if (moved1 >= 0) {
        _PyMethodJit_BeStoreHome(be, moved1, zero_w);
    }
    if (!skip_discard) {
        _PyJitRef dv = _PyMethodJit_BeLoadHome(be, discard);
        be_debug_clear_retiring_slot(be, discard);
        JitBlockId cur_bid = jit_block_id(be->bid);
        uint32_t k0 = _PyJitIR_NIns(_PyMethodCfg_BlockIR(m, cur_bid));
        _PyMethodJit_BeCloseEx(be, dv, 1);
        if (mj_block_emitted_close_may_dealloc(m, cur_bid, k0) &&
            mj_emit_retire_drain_guard(
                m, be, ret_w, tstate_ref, discard, moved0, moved1,
                nlocals, (int64_t)nconst, exit_bid) < 0)
        {
            return -1;
        }
    }
    be_debug_clear_retired_consts(be, nlocals, nconst, discard, skip_discard);
    for (int s = nlocals; s-- > 0; ) {
        if (skip_slot[s]) {
            continue;
        }
        _PyJitRef lv = _PyMethodJit_BeLoadHome(be, s);
        be_debug_clear_retiring_slot(be, s);
        JitBlockId cur_bid = jit_block_id(be->bid);
        uint32_t k0 = _PyJitIR_NIns(_PyMethodCfg_BlockIR(m, cur_bid));
        _PyMethodJit_BeCloseEx(be, lv, 1);
        if (mj_block_emitted_close_may_dealloc(m, cur_bid, k0) &&
            mj_emit_retire_drain_guard(
                m, be, ret_w, tstate_ref, discard, moved0, moved1,
                s, (int64_t)(nlocals + nconst - s), exit_bid) < 0)
        {
            return -1;
        }
    }
    return mj_emit_retire_funcobj_and_pop(m, be, ret_w, dying, exit_bid);
}

static int
t2_emit_unpack_value(MJMethod *m, MJBlockEmit *be, uint32_t ret_w,
                     int16_t s0, int16_t s1)
{
    int32_t bail_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (bail_bid < 0) {
        return -1;
    }
    _PyMethodCfg_SetExitInterpret(m, jit_block_id(bail_bid), ret_w);

    int ret_slot = (int)IR_A(m->words[ret_w]);
    _PyJitRef v = _PyMethodJit_BeLoadHome(be, ret_slot);
    if (mj_be_guard_present_object(be, v, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, v);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef is_tup = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, tp,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTuple_Type));
    if (_PyMethodJit_BeEmitGuard(be, is_tup, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef sz = _PyMethodJit_BeLoadFieldCached(
        be, obj, JIT_FIELD(Tuple_size), _PyJIT_REP_I64, -1);
    _PyJitRef is_2 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, sz,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 2));
    if (_PyMethodJit_BeEmitGuard(be, is_2, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef e0 = _PyMethodJit_BeLoadFieldCached(
        be, obj, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD, 0);
    _PyJitRef e1 = _PyMethodJit_BeLoadFieldCached(
        be, obj, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD, 1);
    _PyJitRef v0 = _PyMethodJit_BeDup(be, e0);
    _PyJitRef v1 = _PyMethodJit_BeDup(be, e1);
    _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)s0), v0);
    _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)s1), v1);
    if ((m->words[ret_w] & IR_F_LOCAL_A) == 0) {
        _PyMethodJit_BeStoreHome(be, ret_slot,
                                 _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
        _PyMethodJit_BeCloseEx(be, v, 1);
    }
    return m->failed ? -1 : 0;
}

int32_t
_PyMethodJit_EmitTuple2FastReturn(MJMethod *m, uint32_t build_w,
                                  uint32_t ret_w, MJTuple2RetMode mode,
                                  int16_t s0, int16_t s1)
{
    int is_const_ret = (mode == MJ_T2_CONST);
    int pre_loaded = (mode == MJ_T2_UNPACK || mode == MJ_T2_TAIL);
    int src0 = -1, src1 = -1, dst_slot = -1;
    int64_t cw0 = 0, cw1 = 0;
    if (mode == MJ_T2_CONST) {
        uint32_t ret_slot = IR_A(m->words[ret_w]);
        PyValueBorrow cv = m->exec->const_image[ret_slot - m->exec->const_first];
        PyObject *tup = PyValue_AsObject(cv);
        cw0 = (int64_t)_PyValue_Word(PyTuple_GET_VALUE(tup, 0));
        cw1 = (int64_t)_PyValue_Word(PyTuple_GET_VALUE(tup, 1));
    }
    else if (mode == MJ_T2_BUILD) {
        int first = 0, is_src = 0;
        int cnt = _PyIR_SpanBoundsForHandle(&m->words[build_w],
                                            ROP_HANDLER_Build_Tuple,
                                            _PyIR_SpanHandle(0),
                                            &first, &is_src);
        assert(cnt == 2 && is_src);
        (void)cnt;
        src0 = _PyIR_SpanElement(&m->words[build_w], ROP_HANDLER_Build_Tuple, first + 0);
        src1 = _PyIR_SpanElement(&m->words[build_w], ROP_HANDLER_Build_Tuple, first + 1);
        dst_slot = (int)IR_A(m->words[build_w]);
    }

    int32_t t2_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t obs_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t exit_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (t2_bid < 0 || obs_bid < 0 || exit_bid < 0) {
        return -1;
    }

    JitBlockId exit_id = jit_block_id(exit_bid);
    _PyMethodCfg_SetExitInterpret(m, exit_id, ret_w);
    _PyMethodCfg_SetFastRet(m, exit_id, 2, s0, s1);

    int nfixed = _PyCode_IRFixed(m->code);
    int nlocals = (int)m->exec->const_first;
    int nconst = (int)m->exec->nconst;

    /* Cold observed path: full RetireFrame -> exit_bid */
    MJBlockEmit obe;
    _PyMethodJit_BeInit(&obe, m, obs_bid, ret_w, MJ_FRAME_LIVE, NULL);
    if (!pre_loaded) {
        int dummy_m = -1;
        _PyJitRef ov0 = t2_take_elem(&obe, is_const_ret, cw0, src0, nfixed,
                                     0, nlocals, NULL, src1, &dummy_m);
        _PyJitRef ov1 = t2_take_elem(&obe, is_const_ret, cw1, src1, nfixed,
                                     0, nlocals, NULL, src0, &dummy_m);
        _PyMethodJit_BeStoreTpl(&obe, jit_tpl_slot((uint16_t)s0), ov0);
        _PyMethodJit_BeStoreTpl(&obe, jit_tpl_slot((uint16_t)s1), ov1);
    }
    _PyJitRef odying;
    t2_emit_depart(&obe, &odying);
    _PyMethodJit_BePublishIp(&obe);
    _PyJitRef ra[2] = { _PyMethodJit_BeThread(&obe), odying };
    (void)_PyMethodJit_BeEmitOp(&obe, _PyJIT_OP_own_RetireFrame,
                                _PyJIT_REP_NONE, 0, 0, ra, 2);
    mj_frame_mark_retired(&obe);
    _PyMethodCfg_SetJump(m, jit_block_id(obe.bid), exit_id);

    /* Hot unobserved path */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, t2_bid, build_w, MJ_FRAME_LIVE, NULL);
    if (mode == MJ_T2_BUILD && dst_slot != src0 && dst_slot != src1) {
        _PyJitRef old_dst = _PyMethodJit_BeLoadHome(&be, dst_slot);
        _PyMethodJit_BeStoreHome(&be, dst_slot,
                                 _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0));
        _PyMethodJit_BeClose(&be, old_dst);
    }
    _PyMethodJit_BeSetWord(&be, ret_w);
    if (mode == MJ_T2_UNPACK) {
        if (t2_emit_unpack_value(m, &be, ret_w, s0, s1) < 0) {
            return -1;
        }
    }

    _PyJitRef tstate_ref = _PyMethodJit_BeThread(&be);
    _PyJitRef frame_ref = _PyMethodJit_BeFrame(&be);
    _PyJitRef fbyte = _PyMethodJit_BeLoadFieldCached(
        &be, frame_ref, JIT_FIELD(Frame_flags), _PyJIT_REP_I64, -1);
    _PyJitRef fmask = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
        fbyte, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, (int64_t)_PyFRAME_F_COLD));
    _PyJitRef not_cold = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        fmask, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(&be, not_cold, obs_bid) < 0) {
        return -1;
    }
    _PyJitRef lpf = _PyMethodJit_BeLoadAtOff(
        &be, tstate_ref, (int64_t)offsetof(PyThreadState, last_profiled_frame),
        _PyJIT_REP_PTR);
    _PyJitRef not_prof = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, lpf, frame_ref);
    if (_PyMethodJit_BeEmitGuard(&be, not_prof, obs_bid) < 0) {
        return -1;
    }

    uint8_t skip_slot[64] = {0};
    int nlive = nlocals;
    int skip_discard = 0;
    int inline_retire = 0;
    if (nlocals <= 64) {
        uint64_t may_write = (nlocals == 64) ? ~0ULL
            : (nlocals > 0 ? ((1ULL << nlocals) - 1) : 0ULL);
        uint8_t disc_mw = 1;
        if (nlocals > 0 && _PyMethodPlan_EnsureLocalMayWrite(m)) {
            may_write = m->plan.local_may_write[ret_w];
            disc_mw = m->plan.discard_may_write[ret_w];
        }
        nlive = 0;
        for (int s = 0; s < nlocals; s++) {
            if ((may_write & (1ULL << s)) == 0) {
                skip_slot[s] = 1;
            }
            else {
                nlive++;
            }
        }
        skip_discard = !disc_mw;
        inline_retire = (nlive <= 16 &&
                         _PyMethodCfg_NumGuards(m, jit_block_id(be.bid)) +
                             (uint32_t)nlive + 6 < MJ_MAX_BLOCK_GUARDS);
    }

    int moved0 = -1, moved1 = -1;
    if (!pre_loaded) {
        _PyJitRef v0 = t2_take_elem(&be, is_const_ret, cw0, src0, nfixed,
                                    inline_retire, nlocals, skip_slot, src1, &moved0);
        _PyJitRef v1 = t2_take_elem(&be, is_const_ret, cw1, src1, nfixed,
                                    inline_retire, nlocals, skip_slot, src0, &moved1);
        _PyMethodJit_BeStoreTpl(&be, jit_tpl_slot((uint16_t)s0), v0);
        _PyMethodJit_BeStoreTpl(&be, jit_tpl_slot((uint16_t)s1), v1);
    }

    _PyJitRef dying;
    t2_emit_depart(&be, &dying);

    if (!inline_retire) {
        _PyJitRef rfa[4] = {
            tstate_ref, dying,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, (int64_t)nlocals),
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, (int64_t)nconst),
        };
        (void)_PyMethodJit_BeEmitOp(&be, _PyJIT_OP_own_RetireFixed,
                                    _PyJIT_REP_NONE, 0, 0, rfa, 4);
        mj_frame_mark_retired(&be);
        _PyMethodCfg_SetJump(m, jit_block_id(be.bid), exit_id);
        return m->failed ? -1 : t2_bid;
    }
    if (t2_emit_inline_retire(m, &be, ret_w, tstate_ref, dying, nlocals,
                              nconst, skip_discard, skip_slot, moved0, moved1,
                              exit_bid) < 0) {
        return -1;
    }
    return t2_bid;
}

#endif  /* _PY_JIT_SUPPORTED */
