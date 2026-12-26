/*
 * Method-JIT lowering for Jump.Warm, Start.Frame, Resume.Poll, polymorphic
 * Python calls, __init__ frame pushes, and native CFunction/method-descriptor
 * fast-call arms.
 *
 * Entry guards validate callee identity, arity, C-stack depth, and slot
 * reservation before mutating caller frame homes or pushing a child frame.
 * Generator suspend/return lives in lower/generators.c and dispatch tables
 * live in lower/dispatch.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"
#include "pycore_backoff.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_dict.h"
#include "pycore_feedback.h"
#include "pycore_frame.h"
#include "pycore_freelist_state.h"
#include "pycore_function.h"
#include "pycore_gc.h"
#include "pycore_interp_structs.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_ir_outcomes.h"
#include "jit_intrinsics.h"
#include "jit_ir.h"
#include "pycore_methodobject.h"
#include "pycore_object.h"
#include "pycore_object_alloc.h"
#include "pycore_rop_metadata.h"
#include "pycore_runtime.h"
#include "pycore_tstate.h"
#include "pycore_typeobject.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "lower.h"

/* ---- Special fast lowerings for Jump.Warm and Start.Frame ---- */

int
_PyMethodLower_ExpandJumpWarm(MJMethod *m, uint32_t w)
{
    int32_t bid = m->winfo[w].entry_block;
    int tgt = _PyIR_StaticTarget(m->words, w);
    assert(tgt >= 0 && (uint32_t)tgt < m->nwords);
    int32_t tgt_block = _PyMethodJit_TargetWordBlock(m, (uint32_t)tgt);
    if (tgt_block < 0) {
        return -1;
    }
    if (m->winfo[w].site_idx == UINT32_MAX) {
        int32_t slow_blk = _PyMethodCfg_GetInterpretBlock(m, w).v;
        if (slow_blk < 0) {
            return -1;
        }
        MJBlockEmit be;
        _PyMethodJit_BeInit(&be, m, bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef tstate = _PyMethodJit_BeThread(&be);
        _PyJitRef breaker = _PyMethodJit_BeLoadFieldCached(
            &be, tstate, JIT_FIELD(Thread_eval_breaker), _PyJIT_REP_I64, -1);
        _PyJitRef ev_mask = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, _PY_EVAL_EVENTS_MASK);
        _PyJitRef events = mj_emit_node(&be, _PyJitB_arith_And(breaker, ev_mask), _PyJIT_REP_I64);
        _PyJitRef no_events = mj_emit_node(
                                  &be,
                                  _PyJitB_arith_Eq(events, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0)),
                                  _PyJIT_REP_BOOL);
        _PyMethodCfg_SetBranch(m, jit_block_id(bid), no_events,
                               jit_block_id(tgt_block), jit_block_id(slow_blk));
        return m->failed ? -1 : 0;
    }
    _PyMethodCfg_SetJumpWarm(m, jit_block_id(bid), jit_block_id(tgt_block),
                             w, (uint32_t)tgt, m->winfo[w].site_idx);
    return 0;
}

int
_PyMethodLower_ExpandStartFrame(MJMethod *m, uint32_t w)
{
    int32_t bid = m->winfo[w].entry_block;
    int tgt = _PyIR_StaticTarget(m->words, w);
    int32_t entry_blk = _PyMethodJit_TargetWordBlock(m, (uint32_t)tgt);
    int32_t resume_blk = _PyMethodJit_TargetWordBlock(m, w + 1);
    int32_t slow_blk = _PyMethodCfg_GetInterpretBlock(m, w).v;
    if (entry_blk < 0 || resume_blk < 0 || slow_blk < 0) {
        return -1;
    }
    /* Single hot block: guard frame->depth <= tstate->depth_soft -> slow_blk,
     * then InitImage (inlined when nconst == 0), then StartEntry (inlined on
     * non-free-threaded non-emscripten builds). */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef tstate = _PyMethodJit_BeThread(&be);
    _PyJitRef frame = _PyMethodJit_BeFrame(&be);
    _PyJitRef soft = mj_emit_node(
        &be,
        _PyJitB_thread_Load(tstate, _PyJIT_NO_REF,
                            _PyJIT_FIELD_Thread_depth_soft, -1),
        _PyJIT_REP_I64);
    _PyJitRef depth = mj_emit_node(
        &be,
        _PyJitB_frame_LoadHdr(frame, _PyJIT_NO_REF,
                              _PyJIT_FIELD_Frame_depth, -1),
        _PyJIT_REP_I64);
    _PyJitRef fast = mj_emit_node(
        &be, _PyJitB_arith_Le(depth, soft), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&be, fast, slow_blk) < 0) {
        return -1;
    }

    /* Inline _PyRop_frame_InitImage when nconst <= 20 and there are no freevars */
    if (m->exec->nconst <= 20 && m->code->co_nfreevars == 0 &&
        (m->exec->nconst == 0 || m->exec->const_image != NULL)) {
        _PyJitRef ip = _PyMethodJit_BeConst(
            &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->words[w]);
        (void)mj_emit_node(
            &be,
            _PyJitB_frame_WriteHdr(frame, _PyJIT_NO_REF, ip,
                                   _PyJIT_FIELD_Frame_return_pc, -1),
            _PyJIT_REP_NONE);
        _PyJitRef zero = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0);
        (void)mj_emit_node(
            &be,
            _PyJitB_frame_WriteHdr(frame, _PyJIT_NO_REF, zero,
                                   _PyJIT_FIELD_Frame_return_slot, -1),
            _PyJIT_REP_NONE);
        for (uint16_t ci = 0; ci < m->exec->nconst; ci++) {
            PyValueBorrow cv = m->exec->const_image[ci];
            _PyJitRef v = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(cv));
            _PyMethodJit_BeStoreHome(&be, (int)(m->exec->const_first + ci), v);
        }
    }
    else {
        (void)mj_emit_node(&be, _PyJitB_frame_InitImage(frame), _PyJIT_REP_NONE);
    }

    _PyJitRef next_head = _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                     (int64_t)(uintptr_t)&m->words[w + 1]);
    /* Matches _PyRop_StartEntry: IR_HANDLER(words[w + 1]) == ROP_HANDLER_Resume_Poll */
    _PyJitRef nw = _PyMethodJit_BeLoadAtOff(&be, next_head, 0, _PyJIT_REP_I64);
    _PyJitRef mask = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, IR_HANDLER_MASK);
    _PyJitRef h = mj_emit_node(&be, _PyJitB_arith_And(nw, mask), _PyJIT_REP_I64);
    _PyJitRef want = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, ROP_HANDLER_Resume_Poll);
    _PyJitRef skips = mj_emit_node(&be, _PyJitB_arith_Eq(h, want), _PyJIT_REP_BOOL);
    _PyMethodCfg_SetBranch(be.m, jit_block_id(be.bid), skips,
                           jit_block_id(entry_blk), jit_block_id(resume_blk));
    return m->failed ? -1 : 0;
}

/* Resume.Poll / Resume.Warm: check tstate->eval_breaker == code->_co_instrumentation_version.
 * Since _co_instrumentation_version always has (_PY_EVAL_EVENTS_MASK) bits clear,
 * equality proves BOTH instrumentation is current AND no eval-breaker events are
 * pending (matching _PyRop_InstrumentationCurrent + _PyFrame_CodeInstrumentationVersion).
 * On mismatch (stale instrumentation or pending event), exit cleanly to interpret. */
int
_PyMethodLower_ExpandResumePoll(MJMethod *m, uint32_t w)
{
    static_assert(sizeof(m->code->_co_instrumentation_version) == sizeof(int64_t),
                  "_co_instrumentation_version must be 64-bit");
    int32_t bid = m->winfo[w].entry_block;
    int32_t next_blk = _PyMethodJit_TargetWordBlock(m, w + 1);
    int32_t slow_blk = _PyMethodCfg_GetInterpretBlock(m, w).v;
    if (next_blk < 0 || slow_blk < 0) {
        return -1;
    }
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef tstate = _PyMethodJit_BeThread(&be);
    _PyJitRef breaker = mj_emit_node(
        &be,
        _PyJitB_thread_Load(tstate, _PyJIT_NO_REF,
                            _PyJIT_FIELD_Thread_eval_breaker, -1),
        _PyJIT_REP_I64);
    _PyJitRef ver_ptr = _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                   (int64_t)(uintptr_t)&m->code->_co_instrumentation_version);
    _PyJitRef version = _PyMethodJit_BeLoadAtOff(&be, ver_ptr, 0, _PyJIT_REP_I64);
    _PyJitRef current = mj_emit_node(
        &be, _PyJitB_arith_Eq(breaker, version), _PyJIT_REP_BOOL);
    _PyMethodCfg_SetBranch(be.m, jit_block_id(be.bid), current,
                           jit_block_id(next_blk), jit_block_id(slow_blk));
    return m->failed ? -1 : 0;
}

#if !defined(Py_STATS) && !defined(Py_GIL_DISABLED)
typedef struct {
    uint32_t ver;
    const _PyCodeExec *exec;
    int nslots;
} MJPolyExactWay;

typedef struct {
    MJPolyExactWay ways[FB_POLY_SIZE];
    int nways;
    int self_present;
    int first;
    int operands;
    int max_nslots;
} MJPolyWayGroup;

static void
poly_set_fast_call_dispatch(MJMethod *m, uint32_t w, uint32_t wlen,
                            JitBlockId bid, int dst_slot,
                            const _PyCodeExec *direct_callee)
{
    uint32_t ret_w = w + wlen;
    if (m->tier != MJ_TIER_OPT || _PyMethodCfg_IsCold(m, bid) ||
        ret_w >= m->nwords || !m->winfo[ret_w].is_head ||
        !m->winfo[ret_w].lowered || m->winfo[ret_w].entry_block < 0)
    {
        return;
    }
    MJTermDispatch dp = *_PyMethodCfg_TermDispatch(m, bid);
    dp.fast_call = 1;
    dp.post_kind = MJ_FC_POST_NORMAL;
    dp.call_w = w;
    dp.ret_w = ret_w;
    dp.dst_slot = (uint16_t)dst_slot;
    dp.aux_slot = UINT16_MAX;
    dp.bail_return_slot = (uint16_t)dst_slot;
    if (direct_callee != NULL && direct_callee->code != NULL &&
        _PyMethodPlan_CodeCanFastEntry(direct_callee)) {
        dp.direct_callee = direct_callee->code->_co_exec;
    }
    _PyMethodCfg_UpdateDispatch(m, bid, &dp);
}

static const _PyCodeExec *
resolve_live_callee_exec(PyInterpreterState *interp, uint32_t ver,
                         const _PyCodeExec *want_exec)
{
    if (ver == 0 || !_PyFunction_IsVersionValid(ver) || want_exec == NULL) {
        return NULL;
    }
    const struct _func_version_cache_item *vslot =
        &interp->func_state.func_version_cache[ver % FUNC_VERSION_CACHE_SIZE];
    PyFunctionObject *live_func = vslot->func;
    const _PyCodeExec *exec = NULL;
    if (live_func != NULL && live_func->func_version == ver) {
        PyObject *co = live_func->func_code;
        if (co != NULL && PyCode_Check(co)) {
            exec = ((PyCodeObject *)co)->_co_exec;
        }
    }
    else if (vslot->code != NULL && PyCode_Check(vslot->code) &&
             ((PyCodeObject *)vslot->code)->co_version == ver)
    {
        exec = ((PyCodeObject *)vslot->code)->_co_exec;
    }
    else if (_PyMethodJit_IsLiveExec(interp, want_exec)) {
        exec = want_exec;
    }
    if (exec == NULL || exec != want_exec ||
        !mj_callee_exec_is_stable(exec) ||
        !PyCode_Check(exec->code))
    {
        return NULL;
    }
    return exec;
}

static const _PyCodeExec *
validate_poly_callee_exec(PyInterpreterState *interp, uint32_t ver,
                          const _PyFbCallee *ce)
{
    if (ce->nslots < ce->operands || ce->nslots > 64 ||
        ce->operands > 8)
    {
        return NULL;
    }
    return resolve_live_callee_exec(interp, ver, ce->exec);
}

static void
collect_poly_exact_ways(const MJMethod *m, uint32_t w, const _PyFbHeader *fb,
                        MJPolyWayGroup *exact_out, MJPolyWayGroup *bound_out)
{
    memset(exact_out, 0, sizeof(*exact_out));
    memset(bound_out, 0, sizeof(*bound_out));
    if (fb == NULL || fb->kind != FB_CALL || fb->poly == 0) {
        return;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    const _PyFbPoly *poly = _PyFb_PolyOf(_PyIR_FbBlock(m->words), fb);

    for (int i = 0; i < FB_POLY_SIZE; i++) {
        uint16_t h = FT_ATOMIC_LOAD_UINT16_RELAXED(poly->handler[i]);
        if (h == 0) {
            break;
        }
        MJPolyWayGroup *grp = NULL;
        if (h == ROP_HANDLER_Call_Exact) {
            grp = exact_out;
        }
        else if (h == ROP_HANDLER_Call_BoundExact) {
            grp = bound_out;
        }
        else {
            continue;
        }
        uint32_t ver = poly->type_version[i];
        const _PyFbCallee *ce = &poly->payload[i].callee;
        if (h == ROP_HANDLER_Call_BoundExact &&
            (ce->self_present != 0 || ce->nslots < ce->operands + 1)) {
            continue;
        }
        if (validate_poly_callee_exec(interp, ver, ce) == NULL) {
            continue;
        }
        int dup = 0;
        for (int j = 0; j < grp->nways; j++) {
            if (grp->ways[j].ver == ver) {
                dup = 1;
                break;
            }
        }
        if (dup) {
            continue;
        }
        if (grp->nways == 0) {
            grp->self_present = (int)ce->self_present;
            grp->first = (int)ce->first;
            grp->operands = (int)ce->operands;
        }
        else if ((int)ce->self_present != grp->self_present ||
                 (int)ce->first != grp->first ||
                 (int)ce->operands != grp->operands)
        {
            continue;
        }
        grp->ways[grp->nways++] = (MJPolyExactWay){
            .ver = ver,
            .exec = ce->exec,
            .nslots = (int)ce->nslots,
        };
        if ((int)ce->nslots > grp->max_nslots) {
            grp->max_nslots = (int)ce->nslots;
        }
    }
    if ((m->words[w] & IR_F_NO_SELF) != 0 && exact_out->self_present) {
        exact_out->nways = 0;
    }
}

typedef struct {
    MJBlockEmit *be;
    int fn_slot;
    int is_bound;
} MJCallPolyReloadCtx;

static _PyJitRef
mj_call_poly_reload_ver(void *cb_ctx)
{
    MJCallPolyReloadCtx *rc = (MJCallPolyReloadCtx *)cb_ctx;
    _PyJitRef fn_v = _PyMethodJit_BeLoadHome(rc->be, rc->fn_slot);
    _PyJitRef obj = mj_emit_node(rc->be, _PyJitB_val_AsObject(fn_v), _PyJIT_REP_PTR);
    if (rc->is_bound) {
        obj = _PyMethodJit_BeLoadFieldCached(
            rc->be, obj, JIT_FIELD(Method_func), _PyJIT_REP_PTR, -1);
    }
    return _PyMethodJit_BeLoadFieldCached(
        rc->be, obj, JIT_FIELD(Function_version), _PyJIT_REP_I64, -1);
}

static int
emit_poly_way_group(MJMethod *m, uint32_t w, int32_t group_entry_bid,
                    int32_t probe_bid, const MJPolyWayGroup *grp, int is_bound)
{
    _PyIRWord head = m->words[w];
    uint32_t wlen = (uint32_t)_PyIR_WordLength(head);
    int dst_slot = (int)IR_A(head);
    int fn_slot = (int)IR_B(head);
    int fn_local = (head & IR_F_LOCAL_B) != 0;

    int32_t push_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t way_hit[FB_POLY_SIZE];
    if (push_bid < 0) {
        return -1;
    }
    for (int i = 0; i < grp->nways; i++) {
        way_hit[i] = _PyMethodCfg_AddBlock(m, -1, 0).v;
        if (way_hit[i] < 0) {
            return -1;
        }
    }

    MJBlockEmit ebe;
    _PyMethodJit_BeInit(&ebe, m, group_entry_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef tstate = _PyMethodJit_BeThread(&ebe);
    _PyJitRef fn_v = _PyMethodJit_BeLoadHome(&ebe, fn_slot);
    _PyJitRef obj = mj_emit_node(&ebe, _PyJitB_val_AsObject(fn_v), _PyJIT_REP_PTR);
    _PyJitRef fobj = obj;
    if (is_bound) {
        _PyJitRef wrefs = _PyMethodJit_BeLoadFieldCached(
            &ebe, obj, JIT_FIELD(Method_weakrefs), _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(&ebe, _PyJIT_OP_arith_Eq, wrefs,
                         _PyMethodJit_BeConst(&ebe, _PyJIT_REP_PTR, 0),
                         probe_bid) < 0) {
            return -1;
        }
        fobj = _PyMethodJit_BeLoadFieldCached(
            &ebe, obj, JIT_FIELD(Method_func), _PyJIT_REP_PTR, -1);
        _PyJitRef ftp = _PyMethodJit_BeLoadFieldCached(
            &ebe, fobj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(&ebe, _PyJIT_OP_arith_Eq, ftp,
                         _PyMethodJit_BeConst(&ebe, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyFunction_Type),
                         probe_bid) < 0) {
            return -1;
        }
    }
    if ((head & IR_F_NO_SELF) == 0) {
        int self_slot = _PyIR_CallOperand(&m->words[w], 0);
        _PyJitRef sv = _PyMethodJit_BeLoadHome(&ebe, self_slot);
        uint16_t cmp_op = (!is_bound && grp->self_present)
            ? _PyJIT_OP_arith_Ne : _PyJIT_OP_arith_Eq;
        if (be_guard_cmp(&ebe, cmp_op, sv,
                         _PyMethodJit_BeConst(&ebe, _PyJIT_REP_WORD, 0),
                         probe_bid) < 0) {
            return -1;
        }
    }

    int64_t need_bytes = (int64_t)(offsetof(_PyInterpreterFrame, slots) +
                                   (size_t)grp->max_nslots * sizeof(PyValue));
    if (_PyMethodJit_BeEmitFrameSpaceGuard(&ebe, tstate, need_bytes,
                                           probe_bid) < 0) {
        return -1;
    }

    _PyJitRef ver = _PyMethodJit_BeLoadFieldCached(
        &ebe, fobj, JIT_FIELD(Function_version), _PyJIT_REP_I64, -1);
    int64_t keys[FB_POLY_SIZE];
    for (int i = 0; i < grp->nways; i++) {
        keys[i] = (int64_t)grp->ways[i].ver;
    }
    uint16_t next_slot = 1;
    MJIntrinsicSinkCtx sctx = {
        .be = &ebe,
        .fallback_bid = probe_bid,
        .next_slot = &next_slot,
    };
    _PyJitCfgSink sink = mj_make_cfg_sink(&sctx);
    MJCallPolyReloadCtx rctx = {
        .be = &ebe,
        .fn_slot = fn_slot,
        .is_bound = is_bound,
    };
    if (_PyJitIntrinsic_EmitPicLadder(&sink, ver, keys, way_hit, grp->nways,
                                      grp->nways, probe_bid,
                                      mj_call_poly_reload_ver, &rctx) < 0) {
        return -1;
    }

    int skip_slots = grp->operands + (is_bound ? 1 : 0);
    for (int i = 0; i < grp->nways; i++) {
        MJBlockEmit wbe;
        _PyMethodJit_BeInit(&wbe, m, way_hit[i], w, MJ_FRAME_LIVE, NULL);
        _PyJitRef wtstate = _PyMethodJit_BeThread(&wbe);
        _PyJitRef child = be_emit_frame_allocate(
            &wbe, wtstate, grp->ways[i].nslots, skip_slots, grp->ways[i].exec);
        _PyJitRef code_ref = _PyMethodJit_BeConst(
            &wbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)grp->ways[i].exec->code);
        _PyJitRef words_ref = _PyMethodJit_BeConst(
            &wbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)grp->ways[i].exec->words);
        _PyMethodJit_BeInitField(&wbe, child, JIT_FIELD(Frame_executable),
                                 -1, code_ref);
        _PyMethodJit_BeInitField(&wbe, child, JIT_FIELD(Frame_instr_ptr),
                                 -1, words_ref);
        _PyMethodJit_BeStoreAtOff(
            &wbe, child, (int64_t)offsetof(_PyInterpreterFrame, ir_words),
            words_ref);
        mj_store_tpl(&wbe, JIT_TPL_SLOT(0), child);
        _PyMethodCfg_SetJump(wbe.m, jit_block_id(wbe.bid), jit_block_id(push_bid));
    }

    /* Shared inline push + fast_call dispatch epilogue for this group. */
    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, push_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef ptstate = _PyMethodJit_BeThread(&pbe);
    _PyJitRef pframe = _PyMethodJit_BeFrame(&pbe);
    _PyJitRef child = mj_load_tpl(&pbe, JIT_TPL_SLOT(0), _PyJIT_REP_PTR);
    _PyJitRef zword = _PyMethodJit_BeConst(&pbe, _PyJIT_REP_WORD, 0);

    _PyJitRef raw_fn = _PyMethodJit_BeLoadHome(&pbe, fn_slot);
    if (is_bound) {
        _PyJitRef mobj = mj_emit_node(&pbe, _PyJitB_val_AsObject(raw_fn), _PyJIT_REP_PTR);
        _PyJitRef im_func = _PyMethodJit_BeLoadFieldCached(
            &pbe, mobj, JIT_FIELD(Method_func), _PyJIT_REP_PTR, -1);
        _PyJitRef func_b = mj_emit_node(&pbe, _PyJitB_val_FromObject(im_func), _PyJIT_REP_WORD);
        _PyJitRef func_o = _PyMethodJit_BeDup(&pbe, func_b);
        _PyJitRef im_self = _PyMethodJit_BeLoadFieldCached(
            &pbe, mobj, JIT_FIELD(Method_self), _PyJIT_REP_WORD, -1);
        _PyJitRef self_o = _PyMethodJit_BeDup(&pbe, im_self);
        _PyMethodJit_BeInitChildFrameHeader(
            &pbe, child, pframe, _PyJIT_NO_REF, _PyJIT_NO_REF, func_o, 0);
        _PyMethodJit_BeInitField(&pbe, child, JIT_FIELD(Frame_slots), 0, self_o);
        if (!fn_local) {
            _PyMethodJit_BeStoreHome(&pbe, fn_slot, zword);
            _PyMethodJit_BeClose(&pbe, raw_fn);
        }
    }
    else {
        _PyJitRef func = raw_fn;
        if (fn_local) {
            func = _PyMethodJit_BeDup(&pbe, func);
        }
        else {
            _PyMethodJit_BeStoreHome(&pbe, fn_slot, zword);
        }
        _PyMethodJit_BeInitChildFrameHeader(
            &pbe, child, pframe, _PyJIT_NO_REF, _PyJIT_NO_REF, func, 0);
    }

    const _PyIRWord *whead = &m->words[w];
    int dst_shift = is_bound ? 1 : 0;
    for (int i = 0; i < grp->operands; i++) {
        int idx = grp->first + i;
        _PyIRWord ops = whead[1 + idx / IR_OPERANDS_PER_WORD];
        int k = idx % IR_OPERANDS_PER_WORD;
        int local = (ops & (IR_F_LOCAL_A << k)) != 0;
        int slot = (int)((ops >> (16 + 12 * k)) & IR_FIELD_MAX);
        _PyJitRef arg_v = _PyMethodJit_BeLoadHome(&pbe, slot);
        if (local) {
            arg_v = _PyMethodJit_BeDup(&pbe, arg_v);
        }
        else {
            _PyMethodJit_BeStoreHome(&pbe, slot, zword);
        }
        _PyMethodJit_BeInitField(
            &pbe, child, JIT_FIELD(Frame_slots), (int64_t)(i + dst_shift), arg_v);
    }

    int use_fast = (m->tier == MJ_TIER_OPT &&
                    (w + wlen) < m->nwords && m->winfo[w + wlen].is_head &&
                    m->winfo[w + wlen].lowered &&
                    m->winfo[w + wlen].entry_block >= 0);
    _PyMethodJit_BeLinkCalleeFrame(
        &pbe, ptstate, pframe, child, use_fast ? -1 : dst_slot,
        &m->words[w + wlen]);
    _PyMethodJit_BePublishIp(&pbe);
    JitBlockId pbid = jit_block_id(pbe.bid);
    _PyMethodCfg_SetExitDispatch(m, pbid, child, _PyJIT_NO_REF, 1);
    poly_set_fast_call_dispatch(
        m, w, wlen, pbid, dst_slot,
        (grp->nways == 1) ? grp->ways[0].exec : NULL);
    return m->failed ? -1 : 0;
}

/* Emit inline 1-4 way func_version PIC + shared inline frame push for
 * Call.PolyExact exact Python functions and bound exact Python methods.
 * Returns the cold fallback probe_bid (> 0) if emitted, 0 if no ways are
 * eligible, or -1 on error. */
static int32_t
emit_call_poly_exact_inline(MJMethod *m, uint32_t w, int32_t entry_bid,
                            const _PyFbHeader *fb)
{
    static_assert(offsetof(_PyInterpreterFrame, depth) == 56 &&
                  offsetof(_PyInterpreterFrame, return_slot) == 60 &&
                  offsetof(_PyInterpreterFrame, owner) == 62 &&
                  offsetof(_PyInterpreterFrame, flags) == 63 &&
                  FRAME_OWNED_BY_THREAD == 0,
                  "inline Call.PolyExact assumes packed 64-byte frame header");
    MJPolyWayGroup exact_grp, bound_grp;
    collect_poly_exact_ways(m, w, fb, &exact_grp, &bound_grp);
    if (exact_grp.nways == 0 && bound_grp.nways == 0) {
        return 0;
    }
    _PyIRWord head = m->words[w];
    int fn_slot = (int)IR_B(head);

    if (m->plan.max_tpl_slots < 1) {
        m->plan.max_tpl_slots = 1;
    }
    int32_t probe_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (probe_bid < 0) {
        return -1;
    }

    MJBlockEmit ebe;
    _PyMethodJit_BeInit(&ebe, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef fn_v = _PyMethodJit_BeLoadHome(&ebe, fn_slot);
    _PyJitRef is_obj = mj_emit_node(&ebe, _PyJitB_val_IsObject(fn_v), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&ebe, is_obj, probe_bid) < 0) {
        return -1;
    }
    _PyJitRef raw_obj = mj_emit_node(&ebe, _PyJitB_val_AsObject(fn_v), _PyJIT_REP_PTR);
    _PyJitRef ftp = _PyMethodJit_BeLoadFieldCached(
        &ebe, raw_obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);

    if (exact_grp.nways > 0 && bound_grp.nways > 0) {
        int32_t ex_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        int32_t chk_bd_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        if (ex_bid < 0 || chk_bd_bid < 0) {
            return -1;
        }
        _PyJitRef is_fn = mj_emit_node(
            &ebe,
            _PyJitB_arith_Eq(ftp, _PyMethodJit_BeConst(
                &ebe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyFunction_Type)),
            _PyJIT_REP_BOOL);
        _PyMethodCfg_SetBranch(m, jit_block_id(entry_bid), is_fn,
                               jit_block_id(ex_bid), jit_block_id(chk_bd_bid));
        if (emit_poly_way_group(m, w, ex_bid, probe_bid, &exact_grp, 0) < 0) {
            return -1;
        }
        int32_t bd_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        if (bd_bid < 0) {
            return -1;
        }
        MJBlockEmit cbe;
        _PyMethodJit_BeInit(&cbe, m, chk_bd_bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef cobj = mj_emit_node(
            &cbe, _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&cbe, fn_slot)),
            _PyJIT_REP_PTR);
        _PyJitRef ctp = _PyMethodJit_BeLoadFieldCached(
            &cbe, cobj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        _PyJitRef is_meth = mj_emit_node(
            &cbe,
            _PyJitB_arith_Eq(ctp, _PyMethodJit_BeConst(
                &cbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyMethod_Type)),
            _PyJIT_REP_BOOL);
        _PyMethodCfg_SetBranch(m, jit_block_id(chk_bd_bid), is_meth,
                               jit_block_id(bd_bid), jit_block_id(probe_bid));
        if (emit_poly_way_group(m, w, bd_bid, probe_bid, &bound_grp, 1) < 0) {
            return -1;
        }
        return m->failed ? -1 : probe_bid;
    }

    int is_bound = (exact_grp.nways == 0);
    const MJPolyWayGroup *grp = is_bound ? &bound_grp : &exact_grp;
    PyTypeObject *want_tp = is_bound ? &PyMethod_Type : &PyFunction_Type;
    int32_t grp_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (grp_bid < 0) {
        return -1;
    }
    _PyJitRef is_tp = mj_emit_node(
        &ebe,
        _PyJitB_arith_Eq(ftp, _PyMethodJit_BeConst(
            &ebe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)want_tp)),
        _PyJIT_REP_BOOL);
    _PyMethodCfg_SetBranch(m, jit_block_id(entry_bid), is_tp,
                           jit_block_id(grp_bid), jit_block_id(probe_bid));
    if (emit_poly_way_group(m, w, grp_bid, probe_bid, grp, is_bound) < 0) {
        return -1;
    }
    return m->failed ? -1 : probe_bid;
}
#endif

/* Call.PolyExact: inline 1-4 way func_version PIC + inline frame push for
 * exact Python functions and bound exact methods, falling back to
 * call.PolyProbe -> PushPolyExact / PushPolyBoundExact / Miss on cold misses. */
int
_PyMethodJit_ExpandCallPolyExactAt(MJMethod *m, uint32_t w, int32_t entry_bid,
                                   uint8_t force_cold)
{
    _PyIRWord head = m->words[w];
    uint32_t wlen = (uint32_t)_PyIR_WordLength(head);
    int dst_slot = (int)IR_A(head);
    int fn_slot = (int)IR_B(head);
    int fn_local = (head & IR_F_LOCAL_B) != 0;
    const _PyFbHeader *fb = _PyIR_FbEntry(m->words, (uint32_t)IR_D(head));

    int32_t probe_bid = entry_bid;
    uint8_t probe_cold = force_cold;

#if !defined(Py_STATS) && !defined(Py_GIL_DISABLED)
    if (!force_cold) {
        int32_t inline_fb = emit_call_poly_exact_inline(m, w, entry_bid, fb);
        if (inline_fb < 0) {
            return -1;
        }
        if (inline_fb > 0) {
            probe_bid = inline_fb;
            probe_cold = 1;
        }
    }
#endif

    int32_t exact_bid = _PyMethodCfg_AddBlock(m, -1, probe_cold).v;
    int32_t bound_bid = _PyMethodCfg_AddBlock(m, -1, probe_cold).v;
    int32_t miss_bid = _PyMethodCfg_GetMissBlock(m, w).v;
    if (exact_bid < 0 || bound_bid < 0 || miss_bid < 0) {
        return -1;
    }
    if (m->plan.max_tpl_slots < 1) {
        m->plan.max_tpl_slots = 1;
    }

    /* Entry: call.PolyProbe(tstate, frame, fn_v, &words[w], fb) */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, probe_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef tstate = _PyMethodJit_BeThread(&be);
    _PyJitRef frame = _PyMethodJit_BeFrame(&be);
    _PyJitRef fn_v = _PyMethodJit_BeLoadHome(&be, fn_slot);
    _PyJitRef site = _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->words[w]);
    _PyJitRef fb_ref = _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)fb);
    _PyJitRef probe_args[5] = { tstate, frame, fn_v, site, fb_ref };
    int32_t probe_succs[3] = { exact_bid, bound_bid, miss_bid };
    int16_t probe_pslots[3] = { 0, 0, -1 };
    _PyMethodCfg_SetCases(m, jit_block_id(be.bid), _PyJIT_OP_call_PolyProbe,
                          probe_args, 5, _PyJIT_NO_REF, 3, 0,
                          probe_succs, probe_pslots, NULL);

    /* Exact & Bound paths: take fn, call PushPolyExact / PushPolyBoundExact, enter child */
    int32_t bids[2] = {exact_bid, bound_bid};
    for (int k = 0; k < 2; k++) {
        _PyMethodJit_BeInit(&be, m, bids[k], w, MJ_FRAME_LIVE, NULL);
        tstate = _PyMethodJit_BeThread(&be);
        frame = _PyMethodJit_BeFrame(&be);
        _PyJitRef func = _PyMethodJit_BeLoadHome(&be, fn_slot);
        if (fn_local) {
            func = _PyMethodJit_BeDup(&be, func);
        }
        else {
            _PyMethodJit_BeStoreHome(&be, fn_slot, _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0));
        }
        _PyJitRef ce = mj_load_tpl(&be, JIT_TPL_SLOT(0), _PyJIT_REP_PTR);
        site = _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->words[w]);
        _PyJitNode pnode = (k == 0)
            ? _PyJitB_call_PushPolyExact(tstate, frame, func, site, ce)
            : _PyJitB_call_PushPolyBoundExact(tstate, frame, func, site, ce);
        _PyJitRef child = mj_emit_node(&be, pnode, _PyJIT_REP_PTR);

        JitBlockId kbid = jit_block_id(be.bid);
        int use_fast = (m->tier == MJ_TIER_OPT && !_PyMethodCfg_IsCold(m, kbid) &&
                        (w + wlen) < m->nwords && m->winfo[w + wlen].is_head &&
                        m->winfo[w + wlen].lowered &&
                        m->winfo[w + wlen].entry_block >= 0);
        _PyMethodJit_BeLinkCalleeFrame(
            &be, tstate, frame, child, use_fast ? -1 : dst_slot,
            &m->words[w + wlen]);

        _PyMethodJit_BePublishIp(&be);
        _PyMethodCfg_SetExitDispatch(m, kbid, child, _PyJIT_NO_REF, 1);
        if (use_fast) {
            poly_set_fast_call_dispatch(m, w, wlen, kbid, dst_slot, NULL);
        }
    }
    return m->failed ? -1 : 0;
}

#if !defined(Py_STATS) && !defined(Py_GIL_DISABLED) && !defined(__EMSCRIPTEN__) && !defined(WORDS_BIGENDIAN)
static int
emit_generic_py_arm(MJMethod *m, uint32_t w, uint32_t wlen,
                    int32_t bid_i, int32_t fb_bid,
                    int is_bound, int first, int nargs)
{
    static_assert(offsetof(_PyInterpreterFrame, slots) ==
                  FRAME_SPECIALS_SIZE * sizeof(PyValue),
                  "dynamic Call.Generic frame bytes assumes co_framesize * 8");
    _PyIRWord head = m->words[w];
    int dst_slot = (int)IR_A(head);
    int fn_slot = (int)IR_B(head);
    int fn_local = (head & IR_F_LOCAL_B) != 0;

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, bid_i, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef tstate = _PyMethodJit_BeThread(&be);
    _PyJitRef frame = _PyMethodJit_BeFrame(&be);
    _PyJitRef zptr = _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, 0);
    _PyJitRef zword = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);

    _PyJitRef fn_v = _PyMethodJit_BeLoadHome(&be, fn_slot);
    _PyJitRef raw_obj = mj_emit_node(&be, _PyJitB_val_AsObject(fn_v), _PyJIT_REP_PTR);
    _PyJitRef fobj = raw_obj;
    if (is_bound) {
        _PyJitRef wrefs = _PyMethodJit_BeLoadFieldCached(
            &be, raw_obj, JIT_FIELD(Method_weakrefs), _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, wrefs, zptr, fb_bid) < 0) {
            return -1;
        }
        fobj = _PyMethodJit_BeLoadFieldCached(
            &be, raw_obj, JIT_FIELD(Method_func), _PyJIT_REP_PTR, -1);
        _PyJitRef ftp = _PyMethodJit_BeLoadFieldCached(
            &be, fobj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ftp,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyFunction_Type),
                         fb_bid) < 0) {
            return -1;
        }
    }

    _PyJitRef vvc = _PyMethodJit_BeLoadAtOff(
        &be, fobj, (int64_t)offsetof(PyFunctionObject, func_value_vectorcall),
        _PyJIT_REP_PTR);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Ne, vvc, zptr, fb_bid) < 0) {
        return -1;
    }

    uint32_t meta_mask = _Py_FUNC_META_EXACT_FAST | _Py_FUNC_META_OPTIMIZED |
                         _Py_FUNC_META_ARGCOUNT_MASK;
    uint32_t want_meta = _Py_FUNC_META_EXACT_FAST | _Py_FUNC_META_OPTIMIZED |
                         (uint32_t)(nargs + is_bound);
    _PyJitRef meta = _PyMethodJit_BeLoadU32At(
        &be, fobj, (int64_t)offsetof(PyFunctionObject, func_call_meta));
    _PyJitRef masked = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, meta,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, (int64_t)meta_mask));
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, masked,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, (int64_t)want_meta),
                     fb_bid) < 0) {
        return -1;
    }

    _PyJitRef code = _PyMethodJit_BeLoadFieldCached(
        &be, fobj, JIT_FIELD(Function_code), _PyJIT_REP_PTR, -1);
    _PyJitRef exec = _PyMethodJit_BeLoadAtOff(
        &be, code, (int64_t)offsetof(PyCodeObject, _co_exec), _PyJIT_REP_PTR);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Ne, exec, zptr, fb_bid) < 0) {
        return -1;
    }
    _PyJitRef lflags = _PyMethodJit_BeLoadU8At(
        &be, exec, (int64_t)offsetof(_PyCodeExec, jit_lower_flags));
    _PyJitRef upg = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, lflags,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, (int64_t)_PyEXEC_F_OPT_UPGRADE));
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, upg,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0),
                     fb_bid) < 0) {
        return -1;
    }
    _PyJitRef fentry = _PyMethodJit_BeLoadAtOff(
        &be, exec, (int64_t)offsetof(_PyCodeExec, jit_fast_entry), _PyJIT_REP_PTR);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Ne, fentry, zptr, fb_bid) < 0) {
        return -1;
    }

    /* Dynamic frame-space check before committing any mutations. */
    _PyJitRef framesize = _PyMethodJit_BeLoadFieldCached(
        &be, code, JIT_FIELD(Code_framesize), _PyJIT_REP_I64, -1);
    _PyJitRef need_bytes = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Shl, _PyJIT_REP_I64, framesize,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 3));
    _PyJitRef top = _PyMethodJit_BeLoadFieldCached(
        &be, tstate, JIT_FIELD(Thread_datastack_top), _PyJIT_REP_PTR, -1);
    _PyJitRef lim = _PyMethodJit_BeLoadFieldCached(
        &be, tstate, JIT_FIELD(Thread_datastack_limit), _PyJIT_REP_PTR, -1);
    _PyJitRef avail = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Sub, _PyJIT_REP_PTR, lim, top);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, need_bytes, avail, fb_bid) < 0) {
        return -1;
    }

    /* Commit: allocate child frame dynamically and copy 0..4 operands. */
    _PyJitRef nslots = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Sub, _PyJIT_REP_I64, framesize,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, (int64_t)FRAME_SPECIALS_SIZE));
    _PyJitRef child = mj_emit_node(
        &be, _PyJitB_frame_Allocate(tstate, nslots, 0), _PyJIT_REP_PTR);
    _PyJitRef words_ref = mj_emit_node(
        &be, _PyJitB_obj_AddressAt(
            exec, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64,
                                       (int64_t)sizeof(_PyCodeExec))),
        _PyJIT_REP_PTR);

    if (is_bound) {
        _PyJitRef fn_b = mj_emit_node(&be, _PyJitB_val_FromObject(fobj), _PyJIT_REP_WORD);
        _PyJitRef fn_o = _PyMethodJit_BeDup(&be, fn_b);
        _PyJitRef im_self = _PyMethodJit_BeLoadFieldCached(
            &be, raw_obj, JIT_FIELD(Method_self), _PyJIT_REP_WORD, -1);
        _PyJitRef self_o = _PyMethodJit_BeDup(&be, im_self);
        _PyMethodJit_BeInitChildFrameHeader(
            &be, child, frame, code, words_ref, fn_o, 0);
        _PyMethodJit_BeInitField(&be, child, JIT_FIELD(Frame_slots), 0, self_o);
        if (!fn_local) {
            _PyMethodJit_BeStoreHome(&be, fn_slot, zword);
            _PyMethodJit_BeClose(&be, fn_v);
        }
    }
    else {
        if (!fn_local) {
            _PyMethodJit_BeStoreHome(&be, fn_slot, zword);
        }
        _PyMethodJit_BeInitChildFrameHeader(
            &be, child, frame, code, words_ref, fn_v, fn_local);
    }

    const _PyIRWord *whead = &m->words[w];
    for (int i = 0; i < nargs; i++) {
        int idx = first + i;
        int sl = _PyIR_CallOperand(whead, idx);
        _PyJitRef arg_v = _PyMethodJit_BeLoadHome(&be, sl);
        if (_PyIR_CallOperandIsLocal(whead, idx)) {
            arg_v = _PyMethodJit_BeDup(&be, arg_v);
        }
        else {
            _PyMethodJit_BeStoreHome(&be, sl, zword);
        }
        _PyMethodJit_BeInitField(
            &be, child, JIT_FIELD(Frame_slots), (int64_t)(i + is_bound), arg_v);
    }

    _PyMethodJit_BeLinkCalleeFrame(
        &be, tstate, frame, child, -1, &m->words[w + wlen]);
    _PyMethodJit_BePublishIp(&be);
    JitBlockId bid = jit_block_id(be.bid);
    _PyMethodCfg_SetExitDispatch(m, bid, child, words_ref, 1);
    poly_set_fast_call_dispatch(m, w, wlen, bid, dst_slot, NULL);
    return m->failed ? -1 : 0;
}
#endif

/* Megamorphic Python fast-call path at Call.Generic:
 * Handles unbounded PyFunction_Type / PyMethod_Type polymorphism via a compact
 * func_call_meta + exec->jit_fast_entry guarded dynamic frame push and
 * indirect CALL [exec->jit_fast_entry], falling back to the standard
 * Call.Generic template on misses, defaults, generators, or C callables. */
int
_PyMethodLower_TryExpandCallGenericFastPy(MJMethod *m, uint32_t w,
                                          MJBlockEmit *ebb_be)
{
#if !defined(Py_STATS) && !defined(Py_GIL_DISABLED) && !defined(__EMSCRIPTEN__) && !defined(WORDS_BIGENDIAN)
    JitBlockId entry_id = jit_block_id(ebb_be->bid);
    if (m->tier != MJ_TIER_OPT || _PyMethodCfg_IsCold(m, entry_id) ||
        m->winfo[w].ebb_next != UINT32_MAX)
    {
        return 0;
    }
    _PyIRWord head = m->words[w];
    if (IR_HANDLER(head) != ROP_HANDLER_Call_Generic ||
        IR_IS_KW_WORD(head) || IR_IS_EX_WORD(head))
    {
        return 0;
    }
    uint32_t wlen = (uint32_t)_PyIR_WordLength(head);
    uint32_t ret_w = w + wlen;
    if (ret_w >= m->nwords || !m->winfo[ret_w].is_head ||
        !m->winfo[ret_w].lowered || m->winfo[ret_w].entry_block < 0)
    {
        return 0;
    }
    uint32_t fb_idx = IR_D(head);
    if (fb_idx == IR_FB_SHARED) {
        return 0;
    }
    const _PyFbHeader *fh = _PyIR_FbEntry(m->words, fb_idx);
    if (fh == NULL || fh->kind != FB_CALL || fh->state != FB_MEGA) {
        return 0;
    }
    int no_self = (head & IR_F_NO_SELF) != 0;
    int operands = (int)IR_C(head);
    if (no_self ? (operands > 4) : (operands < 1 || operands > 4)) {
        return 0;
    }
    int fn_slot = (int)IR_B(head);
    int fn_local = (head & IR_F_LOCAL_B) != 0;
    int temp_slots[6];
    int ntemp = 0;
    if (!fn_local) {
        temp_slots[ntemp++] = fn_slot;
    }
    for (int i = 0; i < operands; i++) {
        if (!_PyIR_CallOperandIsLocal(&m->words[w], i)) {
            int sl = _PyIR_CallOperand(&m->words[w], i);
            for (int t = 0; t < ntemp; t++) {
                if (temp_slots[t] == sl) {
                    return 0;
                }
            }
            temp_slots[ntemp++] = sl;
        }
    }

    int32_t fb_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (fb_bid < 0) {
        return -1;
    }
    if (_PyMethodJit_ExpandTemplateWord(m, w, ROP_HANDLER_Call_Generic, fb_bid,
                                        1, -1, NULL, UINT32_MAX, NULL) < 0) {
        return -1;
    }

    _PyJitRef tstate = _PyMethodJit_BeThread(ebb_be);
    _PyJitRef zptr = _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_PTR, 0);
    _PyJitRef interp = _PyMethodJit_BeLoadFieldCached(
        ebb_be, tstate, JIT_FIELD(Thread_interp), _PyJIT_REP_PTR, -1);
    _PyJitRef evf = _PyMethodJit_BeLoadAtOff(
        ebb_be, interp, (int64_t)offsetof(PyInterpreterState, eval_frame),
        _PyJIT_REP_PTR);
    if (be_guard_cmp(ebb_be, _PyJIT_OP_arith_Eq, evf, zptr, fb_bid) < 0) {
        return -1;
    }
    _PyJitRef rc_ok = mj_emit_node(
        ebb_be, _PyJitB_frame_RecursionClear(tstate), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(ebb_be, rc_ok, fb_bid) < 0) {
        return -1;
    }
    _PyJitRef fn_v = _PyMethodJit_BeLoadHome(ebb_be, fn_slot);
    _PyJitRef is_obj = mj_emit_node(
        ebb_be, _PyJitB_val_IsObject(fn_v), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(ebb_be, is_obj, fb_bid) < 0) {
        return -1;
    }
    _PyJitRef raw_obj = mj_emit_node(
        ebb_be, _PyJitB_val_AsObject(fn_v), _PyJIT_REP_PTR);
    _PyJitRef raw_tp = _PyMethodJit_BeLoadFieldCached(
        ebb_be, raw_obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);

    int bound_nargs = no_self ? operands : (operands - 1);
    int can_bound = (bound_nargs <= 3);
    int32_t func_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t nonfunc_bid = can_bound ? _PyMethodCfg_AddBlock(m, -1, 0).v : fb_bid;
    if (func_bid < 0 || nonfunc_bid < 0) {
        return -1;
    }
    _PyJitRef is_func = mj_emit_node(
        ebb_be,
        _PyJitB_arith_Eq(raw_tp, _PyMethodJit_BeConst(
            ebb_be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyFunction_Type)),
        _PyJIT_REP_BOOL);
    _PyMethodCfg_SetBranch(m, entry_id, is_func,
                           jit_block_id(func_bid), jit_block_id(nonfunc_bid));

    if (no_self) {
        if (emit_generic_py_arm(m, w, wlen, func_bid, fb_bid, 0, 0, operands) < 0) {
            return -1;
        }
    }
    else {
        int self_slot = _PyIR_CallOperand(&m->words[w], 0);
        int32_t f_with_self = _PyMethodCfg_AddBlock(m, -1, 0).v;
        int32_t f_no_self = _PyMethodCfg_AddBlock(m, -1, 0).v;
        if (f_with_self < 0 || f_no_self < 0) {
            return -1;
        }
        MJBlockEmit fbe;
        _PyMethodJit_BeInit(&fbe, m, func_bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef sv = _PyMethodJit_BeLoadHome(&fbe, self_slot);
        _PyJitRef sp = mj_emit_node(&fbe, _PyJitB_val_Present(sv), _PyJIT_REP_BOOL);
        _PyMethodCfg_SetBranch(m, jit_block_id(func_bid), sp,
                               jit_block_id(f_with_self), jit_block_id(f_no_self));
        if (emit_generic_py_arm(m, w, wlen, f_with_self, fb_bid, 0, 0, operands) < 0 ||
            emit_generic_py_arm(m, w, wlen, f_no_self, fb_bid, 0, 1, operands - 1) < 0)
        {
            return -1;
        }
    }

    if (can_bound) {
        int32_t meth_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        if (meth_bid < 0) {
            return -1;
        }
        MJBlockEmit mchk;
        _PyMethodJit_BeInit(&mchk, m, nonfunc_bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef mraw = mj_emit_node(
            &mchk, _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&mchk, fn_slot)),
            _PyJIT_REP_PTR);
        _PyJitRef mtp = _PyMethodJit_BeLoadFieldCached(
            &mchk, mraw, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        _PyJitRef is_meth = mj_emit_node(
            &mchk,
            _PyJitB_arith_Eq(mtp, _PyMethodJit_BeConst(
                &mchk, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyMethod_Type)),
            _PyJIT_REP_BOOL);
        if (!no_self) {
            int self_slot = _PyIR_CallOperand(&m->words[w], 0);
            _PyJitRef sv = _PyMethodJit_BeLoadHome(&mchk, self_slot);
            if (be_guard_cmp(&mchk, _PyJIT_OP_arith_Eq, sv,
                             _PyMethodJit_BeConst(&mchk, _PyJIT_REP_WORD, 0),
                             fb_bid) < 0) {
                return -1;
            }
        }
        _PyMethodCfg_SetBranch(m, jit_block_id(nonfunc_bid), is_meth,
                               jit_block_id(meth_bid), jit_block_id(fb_bid));
        if (emit_generic_py_arm(m, w, wlen, meth_bid, fb_bid,
                                1, no_self ? 0 : 1, bound_nargs) < 0)
        {
            return -1;
        }
    }
    return m->failed ? -1 : 1;
#else
    (void)m; (void)w; (void)ebb_be;
    return 0;
#endif
}

int
_PyMethodJit_ExpandGenericFallback(MJMethod *m, uint32_t w, int generic,
                                   int32_t entry_bid, int32_t raw_miss_bid)
{
    MJSpecialHandler sp = _PyMethodPlan_SpecialHandler((uint16_t)generic);
    const MJSpecialDesc *d = &_PyMethodJit_SpecialDescs[sp];
    assert(d->expand_generic != NULL);
    return d->expand_generic(m, w, entry_bid, 1, raw_miss_bid);
}


#if defined(_Py_NO_GC_HEAD) && defined(Py_SHAPES)
typedef struct {
    PyTypeObject *tp;
    int64_t cls_word;
    int from_hint;
    int hint_builtin;
    uint32_t tp_ver;
    uint32_t init_ver;
    const _PyCodeExec *init_exec;
    int nslots;
    int cap;
    int bucket;
    int fn_slot;
    int first;
    int nargs;
} MJPushInitLeaf;

static int
push_init_classify_leaf(const MJInlineSite *site, const MJBlockEmit *be,
                        _PyJitRef cls_ref, const _PyFbHeader *fh,
                        MJPushInitLeaf *out)
{
    if (!mj_can_inline_freelist_alloc() || site->ic != NULL ||
        fh == NULL || fh->kind != FB_CALL) {
        return 0;
    }
    const _PyFbCall *cfb = (const _PyFbCall *)fh;
    const _PyIRWord *wp = &site->words[site->word_idx];
    if ((wp[0] & IR_F_LOCAL_B) != 0) {
        return 0;
    }
    int fn_slot = (int)IR_B(wp[0]);
    int first = (wp[0] & IR_F_NO_SELF) ? 0 : 1;
    int nargs = (int)IR_C(wp[0]) - first;
    if (nargs < 0 || nargs > 8) {
        return 0;
    }
    const _PyCodeExec *init_exec = resolve_live_callee_exec(
        _PyInterpreterState_GET(), cfb->func_version, cfb->callee.exec);
    if (init_exec == NULL) {
        return 0;
    }
    int nslots = (int)cfb->callee.nslots;
    if (nslots < 1 + nargs || nslots > 64) {
        return 0;
    }
    int64_t cls_word = 0;
    int from_hint = 0, hint_builtin = 0;
    if (!_PyMethodSpecial_ResolveConstOrHintWord(
            site, be, cls_ref, fn_slot, &cls_word, &from_hint, &hint_builtin)) {
        return 0;
    }
    PyValueBorrow cv = { (uintptr_t)cls_word };
    if (!PyValue_IsObject(cv)) {
        return 0;
    }
    PyObject *obj = PyValue_AsKnownObjectBorrow(cv);
    if (!PyType_Check(obj)) {
        return 0;
    }
    PyTypeObject *tp = (PyTypeObject *)obj;
    const unsigned long req_flags = (
        Py_TPFLAGS_HEAPTYPE |
        Py_TPFLAGS_HAVE_GC |
        Py_TPFLAGS_INLINE_VALUES |
        Py_TPFLAGS_MANAGED_DICT |
        Py_TPFLAGS_MANAGED_WEAKREF
    );
    if ((tp->tp_flags & req_flags) != req_flags ||
        tp->tp_basicsize != (Py_ssize_t)sizeof(PyObject) ||
        tp->tp_itemsize != 0 ||
        _PyType_PreHeaderSize(tp) != _PY_INLINE_INST_PRESIZE ||
        tp->tp_finalize != NULL ||
        tp->tp_del != NULL ||
        tp->tp_alloc != PyType_GenericAlloc ||
        tp->tp_free != PyObject_GC_Del ||
        Py_SIZE(tp) != 0 ||
        tp->tp_version_tag == 0 ||
        tp->tp_version_tag != cfb->type_version) {
        return 0;
    }
    PyDictKeysObject *keys = ((PyHeapTypeObject *)tp)->ht_cached_keys;
    if (keys == NULL || keys->dk_usable != 0) {
        return 0;
    }
    Py_ssize_t cap = keys->dk_nentries;
    if (cap < 0 || cap > 8) {
        return 0;
    }
    size_t total = _PY_INLINE_INST_PRESIZE + sizeof(PyObject) +
                   offsetof(PyDictValues, values) +
                   (size_t)cap * sizeof(PyValue);
    if (total > _PY_INLINE_INST_MAX_BYTES) {
        return 0;
    }
    int bucket = (total <= _PY_INLINE_INST_BUCKET0_BYTES) ? 0
        : (total <= _PY_INLINE_INST_BUCKET0_BYTES + _PY_INLINE_INST_BUCKET_STEP) ? 1 : 2;
    *out = (MJPushInitLeaf){
        .tp = tp,
        .cls_word = cls_word,
        .from_hint = from_hint,
        .hint_builtin = hint_builtin,
        .tp_ver = tp->tp_version_tag,
        .init_ver = cfb->func_version,
        .init_exec = init_exec,
        .nslots = nslots,
        .cap = (int)cap,
        .bucket = bucket,
        .fn_slot = fn_slot,
        .first = first,
        .nargs = nargs,
    };
    return 1;
}

static int
emit_push_init_body(const MJInlineSite *site, uint16_t *next_slot,
                    MJFramePhase phase, const MJPushInitLeaf *leaf,
                    int16_t alloc_slot, int32_t init_bid,
                    int32_t ok_bid, int16_t ok_pslot)
{
    MJMethod *m = site->m;
    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, init_bid, site->py_word, phase, NULL);
    _PyJitRef alloc = mj_load_tpl(&ibe, JIT_TPL_SLOT(alloc_slot), _PyJIT_REP_PTR);
    _PyJitRef tp_ptr2 = mj_emit_node(
                            &ibe,
                            _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&ibe, leaf->fn_slot)),
                            _PyJIT_REP_PTR);
    _PyJitRef init_ptr2 = _PyMethodJit_BeLoadFieldCached(
        &ibe, tp_ptr2, JIT_FIELD(HeapType_init), _PyJIT_REP_PTR, -1);
    _PyJitRef z64 = _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, 0);
    _PyJitRef zword = _PyMethodJit_BeConst(&ibe, _PyJIT_REP_WORD, 0);
    _PyMethodJit_BeStoreAtOff(&ibe, alloc, 0, z64);
#ifndef _Py_OUT_OF_LINE_MANAGED_WEAKREF
    _PyMethodJit_BeStoreAtOff(
        &ibe, alloc,
        (int64_t)((Py_ssize_t)_PY_INLINE_INST_PRESIZE + MANAGED_DICT_OFFSET),
        z64);
#endif
    _PyJitRef obj = mj_emit_node(
                        &ibe,
                        _PyJitB_obj_AddressAt(alloc, _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)_PY_INLINE_INST_PRESIZE)),
                        _PyJIT_REP_PTR);
    /* ob_refcnt = 2 (one for *home, one for child->slots[0]); reftotal += 2
     * (1 inside freelist/mi_heap pop + 1 here). */
    int64_t rc_gc2 = mj_pack_refcnt_full(2, _Py_OBJ_HAVE_GC);
    _PyMethodJit_BeInitField(
        &ibe, obj, JIT_FIELD(Object_refcnt_full), -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, rc_gc2));
    be_emit_inc_reftotal(&ibe);
    /* Transfer *home's owned reference to tp directly into obj->ob_type. */
    _PyMethodJit_BeInitField(&ibe, obj, JIT_FIELD(Object_type), -1, tp_ptr2);
    uint64_t dv_hdr =
        ((uint64_t)(uint8_t)leaf->cap) |
        ((uint64_t)1 << 16) |
        ((uint64_t)1 << 24) |
        ((uint64_t)_Py_SHAPE_ROOT << 32) |
        ((uint64_t)_Py_SHAPE_ROOT << 40) |
        ((uint64_t)(uint8_t)(leaf->bucket + 1) << 56);
    _PyMethodJit_BeStoreAtOff(
        &ibe, obj, (int64_t)sizeof(PyObject),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)dv_hdr));
    for (int i = 0; i < leaf->cap; i++) {
        _PyMethodJit_BeStoreAtOff(
            &ibe, obj,
            (int64_t)sizeof(PyObject) + (int64_t)offsetof(PyDictValues, values) +
                (int64_t)i * (int64_t)sizeof(PyValue),
            zword);
    }

    _PyJitRef self_w = mj_emit_node(&ibe, _PyJitB_val_FromObject(obj), _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreHome(&ibe, leaf->fn_slot, self_w);

    _PyJitRef tstate = _PyMethodJit_BeThread(&ibe);
    _PyJitRef frame = _PyMethodJit_BeFrame(&ibe);
    _PyJitRef child = be_emit_frame_allocate(
        &ibe, tstate, leaf->nslots, 1 + leaf->nargs, leaf->init_exec);
    _PyJitRef init_w = mj_emit_node(&ibe, _PyJitB_val_FromObject(init_ptr2), _PyJIT_REP_WORD);
    _PyJitRef init_dup = _PyMethodJit_BeDup(&ibe, init_w);
    _PyJitRef code_ref = _PyMethodJit_BeConst(
        &ibe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)leaf->init_exec->code);
    _PyJitRef words_ref = _PyMethodJit_BeConst(
        &ibe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)leaf->init_exec->words);
    _PyMethodJit_BeInitChildFrameHeader(
        &ibe, child, frame, code_ref, words_ref, init_dup, 0);

    _PyMethodJit_BeInitField(&ibe, child, JIT_FIELD(Frame_slots), 0, self_w);
    const _PyIRWord *head = &site->words[site->word_idx];
    for (int i = 0; i < leaf->nargs; i++) {
        int idx = leaf->first + i;
        _PyIRWord ops = head[1 + idx / IR_OPERANDS_PER_WORD];
        int k = idx % IR_OPERANDS_PER_WORD;
        int local = (ops & (IR_F_LOCAL_A << k)) != 0;
        int slot = (int)((ops >> (16 + 12 * k)) & IR_FIELD_MAX);
        _PyJitRef v = _PyMethodJit_BeLoadHome(&ibe, slot);
        if (local) {
            v = _PyMethodJit_BeDup(&ibe, v);
        }
        else {
            _PyMethodJit_BeStoreHome(&ibe, slot, zword);
        }
        _PyMethodJit_BeInitField(
            &ibe, child, JIT_FIELD(Frame_slots), (int64_t)(1 + i), v);
    }

    mj_store_tpl(&ibe, JIT_TPL_SLOT(ok_pslot), child);
    JitTplSlot obj_slot = JIT_TPL_SLOT_NONE;
    if (!special_try_alloc_tpl(m, next_slot, 1, &obj_slot)) {
        return -1;
    }
    mj_store_tpl(&ibe, obj_slot, obj);
    if (_PyMethodSpecial_EmitGcTrackFreshTo(&ibe, obj, obj_slot.idx, ok_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

int
_PyMethodLower_TryInlinePushInit(const MJInlineSite *site, uint16_t *next_slot,
                     MJBlockEmit *be, const _PyJitRef *args,
                     const _PyFbHeader *fh, int32_t ok_bid, int16_t ok_pslot,
                     int32_t err_bid, int16_t err_pslot)
{
    static_assert(sizeof(PyObject) == 16,
                  "inline Call.Init assumes 16-byte PyObject");
#ifdef _Py_OUT_OF_LINE_MANAGED_WEAKREF
    static_assert(_PY_INLINE_INST_PRESIZE == 8 && MANAGED_DICT_OFFSET == -8,
                  "inline Call.Init assumes 8-byte managed preheader");
#else
    static_assert(_PY_INLINE_INST_PRESIZE == 16 &&
                  MANAGED_WEAKREF_OFFSET == -16 && MANAGED_DICT_OFFSET == -8,
                  "inline Call.Init assumes 16-byte managed preheader");
#endif
    static_assert(_PY_INLINE_INST_NUM_BUCKETS == 3,
                  "inline Call.Init assumes 3 inline_instances buckets");
    static_assert(offsetof(PyDictValues, capacity) == 0 &&
                  offsetof(PyDictValues, size) == 1 &&
                  offsetof(PyDictValues, embedded) == 2 &&
                  offsetof(PyDictValues, valid) == 3 &&
                  offsetof(PyDictValues, shape) == 4 &&
                  offsetof(PyDictValues, order_shape) == 5 &&
                  offsetof(PyDictValues, order_has_holes) == 6 &&
                  offsetof(PyDictValues, alloc_bucket) == 7 &&
                  offsetof(PyDictValues, values) == 8,
                  "inline Call.Init assumes packed 8-byte PyDictValues header");
    static_assert(offsetof(_PyInterpreterFrame, depth) == 56 &&
                  offsetof(_PyInterpreterFrame, return_slot) == 60 &&
                  offsetof(_PyInterpreterFrame, owner) == 62 &&
                  offsetof(_PyInterpreterFrame, flags) == 63 &&
                  FRAME_OWNED_BY_THREAD == 0,
                  "inline Call.Init assumes packed 64-byte frame header");

    MJMethod *m = site->m;
    if (ok_pslot < 0 || _PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >= MJ_MAX_BLOCK_GUARDS - 24 ||
        *next_slot + 2u > MJ_EBB_MAX_TPL) {
        return 0;
    }
    MJPushInitLeaf leaf;
    if (!push_init_classify_leaf(site, be, args[2], fh, &leaf)) {
        return 0;
    }

    int32_t fallback_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    _PyMethodJit_BePublishIp(&fbe);
    _PyJitRef fb_args[4] = {
        _PyMethodJit_BeThread(&fbe),
        _PyMethodJit_BeFrame(&fbe),
        site_load_slot(site, &fbe, leaf.fn_slot),
        _PyMethodJit_BeConst(&fbe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&site->words[site->word_idx]),
    };
    int32_t fb_succs[2] = { ok_bid, err_bid };
    int16_t fb_pslots[2] = { ok_pslot, err_pslot };
    _PyMethodCfg_SetCases(m, jit_block_id(fbe.bid), _PyJIT_OP_call_PushInit,
                          fb_args, 4, _PyJIT_NO_REF, 2,
                          site_needs_drain(site, _PyJIT_OP_call_PushInit),
                          fb_succs, fb_pslots, NULL);

    /* Guards (all before mutating freelist, *home, datastack, or arg homes). */
    if (leaf.from_hint) {
        if (_PyMethodSpecial_EmitBakedHintGuard(
                be, args[2], leaf.cls_word, leaf.hint_builtin, 1, fallback_bid) < 0) {
            return -1;
        }
    }
    else if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, args[2],
                          _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, leaf.cls_word),
                          fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef tp_ptr = mj_emit_node(be, _PyJitB_val_AsObject(args[2]), _PyJIT_REP_PTR);
    _PyJitRef cur_tver = _PyMethodJit_BeLoadFieldCached(
        be, tp_ptr, JIT_FIELD(Type_version), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, cur_tver,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)leaf.tp_ver),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef tflags = _PyMethodJit_BeLoadFieldCached(
        be, tp_ptr, JIT_FIELD(Type_flags), _PyJIT_REP_I64, -1);
    _PyJitRef has_iv = be_arith_i64(
        be, _PyJIT_OP_arith_And, tflags,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)Py_TPFLAGS_INLINE_VALUES));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, has_iv,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef init_ptr = _PyMethodJit_BeLoadFieldCached(
        be, tp_ptr, JIT_FIELD(HeapType_init), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, init_ptr,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0), fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cur_iver = _PyMethodJit_BeLoadFieldCached(
        be, init_ptr, JIT_FIELD(Function_version), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, cur_iver,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)leaf.init_ver),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef keys_ptr = _PyMethodJit_BeLoadAtOff(
        be, tp_ptr, (int64_t)offsetof(PyHeapTypeObject, ht_cached_keys),
        _PyJIT_REP_PTR);
    _PyJitRef usable = _PyMethodJit_BeLoadFieldCached(
        be, keys_ptr, JIT_FIELD(DictKeys_usable), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, usable,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef nent = _PyMethodJit_BeLoadFieldCached(
        be, keys_ptr, JIT_FIELD(DictKeys_nentries), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, nent,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)leaf.cap),
                     fallback_bid) < 0) {
        return -1;
    }

    size_t fl_off = offsetof(struct _Py_freelists, inline_instances[leaf.bucket]);
    size_t bucket_bytes = _PY_INLINE_INST_BUCKET0_BYTES +
                          (size_t)leaf.bucket * _PY_INLINE_INST_BUCKET_STEP;
#ifdef _Py_OUT_OF_LINE_MANAGED_WEAKREF
    int mi_heap_id = (int)_Py_MIMALLOC_HEAP_GC_PRE8;
#else
    int mi_heap_id = (int)_Py_MIMALLOC_HEAP_GC_PRE;
#endif
    int32_t init_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (init_bid < 0) {
        return -1;
    }
    JitTplSlot alloc_slot = JIT_TPL_SLOT_NONE;
    if (!special_try_alloc_tpl(m, next_slot, 1, &alloc_slot)) {
        return 0;
    }
    if (_PyMethodSpecial_EmitFreelistOrMiHeapPop(
            m, site->py_word, be->frame_phase, be, fl_off, mi_heap_id,
            bucket_bytes, 1, (int16_t)alloc_slot.idx, init_bid, fallback_bid) < 0) {
        return -1;
    }
    return emit_push_init_body(site, next_slot, be->frame_phase, &leaf,
                               (int16_t)alloc_slot.idx, init_bid, ok_bid, ok_pslot);
}
#else
int
_PyMethodLower_TryInlinePushInit(const MJInlineSite *site, uint16_t *next_slot,
                     MJBlockEmit *be, const _PyJitRef *args,
                     const _PyFbHeader *fh, int32_t ok_bid, int16_t ok_pslot,
                     int32_t err_bid, int16_t err_pslot)
{
    (void)site; (void)next_slot; (void)be; (void)args; (void)fh;
    (void)ok_bid; (void)ok_pslot; (void)err_bid; (void)err_pslot;
    return 0;
}
#endif

/* Inline 0-2 arg PyCFunction (METH_VALUE) and PyMethodDescr
 * (METH_VALUE / METH_NOARGS / METH_O) native calls at Call.Generic /
 * Call.Native sites, bypassing _PyRop_CallNative's operand decoding and
 * vectorcall dispatch while preserving exact fallback semantics. */
static int
emit_native_cfunc_dispatch(const MJInlineSite *site, MJBlockEmit *be,
                           _PyJitRef fn_obj, int fn_slot,
                           const int *arg_slots, int nargs,
                           int32_t fallback_bid,
                           int32_t ok_bid, int16_t ok_pslot,
                           int32_t err_bid, int16_t err_pslot)
{
    assert(nargs >= 0 && nargs <= 2);
    MJMethod *m = site->m;
    const PyMethodDef *hint_ml = NULL;
    if (fn_slot >= 0 && fn_slot < 64 && m->plan.cfunc_ml_hint[fn_slot] != NULL) {
        hint_ml = m->plan.cfunc_ml_hint[fn_slot];
    }
    if (hint_ml != NULL && hint_ml->ml_meth != NULL) {
        int raw = hint_ml->ml_flags;
        int cf = raw & _Py_METH_CALL_FLAGS;
        int allowed = METH_VALUE | METH_KEYWORDS |
                      (nargs == 0 ? METH_NOARGS : (nargs == 1 ? METH_O : 0));
        if ((raw & METH_STATIC) == 0 && (cf & METH_VALUE) != 0 &&
            (cf & ~allowed) == 0)
        {
            _PyJitRef ml = _PyMethodJit_BeLoadFieldCached(
                be, fn_obj, JIT_FIELD(CFunction_ml), _PyJIT_REP_PTR, -1);
            if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ml,
                             _PyMethodJit_BeConst(
                                 be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)hint_ml),
                             fallback_bid) < 0)
            {
                return -1;
            }
            _PyJitRef meth = _PyMethodJit_BeConst(
                be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)hint_ml->ml_meth);
            _PyJitRef self_v = _PyMethodJit_BeLoadFieldCached(
                be, fn_obj, JIT_FIELD(CFunction_self), _PyJIT_REP_WORD, -1);
            uint16_t call_op = (uint16_t)(_PyJIT_OP_call_CValue0 + nargs);
            _PyJitRef c_args[_PyJIT_MAX_ARGS + 1];
            c_args[0] = meth;
            c_args[1] = self_v;
            for (int i = 0; i < nargs; i++) {
                c_args[2 + i] = _PyMethodJit_BeLoadHome(be, arg_slots[i]);
            }
            int32_t c_succs[2] = { ok_bid, err_bid };
            int16_t c_pslots[2] = { ok_pslot, err_pslot };
            _PyMethodCfg_SetCases(be->m, jit_block_id(be->bid), call_op,
                                  c_args, (uint8_t)(2 + nargs), _PyJIT_NO_REF, 2,
                                  site_needs_drain(site, call_op),
                                  c_succs, c_pslots, NULL);
            return 0;
        }
    }
    _PyJitRef ml = _PyMethodJit_BeLoadFieldCached(
        be, fn_obj, JIT_FIELD(CFunction_ml), _PyJIT_REP_PTR, -1);
    _PyJitRef raw_flags = _PyMethodJit_BeLoadFieldCached(
        be, ml, JIT_FIELD(MethodDef_flags), _PyJIT_REP_I64, -1);
    _PyJitRef is_static = be_arith_i64(
        be, _PyJIT_OP_arith_And, raw_flags,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)METH_STATIC));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, is_static,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef call_flags = be_arith_i64(
        be, _PyJIT_OP_arith_And, raw_flags,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_Py_METH_CALL_FLAGS));
    _PyJitRef has_mv = be_arith_i64(
        be, _PyJIT_OP_arith_And, call_flags,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)METH_VALUE));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, has_mv,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    int allowed = METH_VALUE | METH_KEYWORDS |
                  (nargs == 0 ? METH_NOARGS : (nargs == 1 ? METH_O : 0));
    _PyJitRef bad_bits = be_arith_i64(
        be, _PyJIT_OP_arith_And, call_flags,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                             (int64_t)(_Py_METH_CALL_FLAGS & ~allowed)));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, bad_bits,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef meth = _PyMethodJit_BeLoadFieldCached(
        be, ml, JIT_FIELD(MethodDef_meth), _PyJIT_REP_PTR, -1);
    _PyJitRef self_v = _PyMethodJit_BeLoadFieldCached(
        be, fn_obj, JIT_FIELD(CFunction_self), _PyJIT_REP_WORD, -1);

    uint16_t call_op = (uint16_t)(_PyJIT_OP_call_CValue0 + nargs);
    _PyJitRef c_args[_PyJIT_MAX_ARGS + 1];
    c_args[0] = meth;
    c_args[1] = self_v;
    for (int i = 0; i < nargs; i++) {
        c_args[2 + i] = _PyMethodJit_BeLoadHome(be, arg_slots[i]);
    }
    int32_t c_succs[2] = { ok_bid, err_bid };
    int16_t c_pslots[2] = { ok_pslot, err_pslot };
    _PyMethodCfg_SetCases(be->m, jit_block_id(be->bid), call_op,
                          c_args, (uint8_t)(2 + nargs), _PyJIT_NO_REF, 2,
                          site_needs_drain(site, call_op),
                          c_succs, c_pslots, NULL);
    return 0;
}

static int
emit_native_mdescr_dispatch(const MJInlineSite *site, MJBlockEmit *be,
                            _PyJitRef fn_obj, int self_slot,
                            const int *arg_slots, int nargs,
                            int32_t fallback_bid,
                            int32_t ok_bid, int16_t ok_pslot,
                            int32_t err_bid, int16_t err_pslot)
{
    assert(nargs >= 0 && nargs <= 2);
    MJMethod *m = site->m;
    _PyJitRef self_v = _PyMethodJit_BeLoadHome(be, self_slot);
    _PyJitRef self_is_obj = mj_emit_node(be, _PyJitB_val_IsObject(self_v), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, self_is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef self_obj = mj_emit_node(be, _PyJitB_val_AsObject(self_v), _PyJIT_REP_PTR);
    _PyJitRef self_tp = _PyMethodJit_BeLoadFieldCached(
        be, self_obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef d_type = _PyMethodJit_BeLoadFieldCached(
        be, fn_obj, JIT_FIELD(MethodDescr_d_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, self_tp, d_type, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ml = _PyMethodJit_BeLoadFieldCached(
        be, fn_obj, JIT_FIELD(MethodDescr_method), _PyJIT_REP_PTR, -1);
    _PyJitRef raw_flags = _PyMethodJit_BeLoadFieldCached(
        be, ml, JIT_FIELD(MethodDef_flags), _PyJIT_REP_I64, -1);
    _PyJitRef call_flags = be_arith_i64(
        be, _PyJIT_OP_arith_And, raw_flags,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_Py_METH_CALL_FLAGS));
    _PyJitRef has_mv = be_arith_i64(
        be, _PyJIT_OP_arith_And, call_flags,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)METH_VALUE));
    _PyJitRef is_mv = mj_emit_node(
                          be,
                          _PyJitB_arith_Ne(has_mv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0)),
                          _PyJIT_REP_BOOL);

    int32_t mv_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (mv_bid < 0) {
        return -1;
    }
    int32_t classic_bid = fallback_bid;
    if (nargs <= 1) {
        classic_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        if (classic_bid < 0) {
            return -1;
        }
    }
    _PyMethodCfg_SetBranch(be->m, jit_block_id(be->bid), is_mv,
                           jit_block_id(mv_bid), jit_block_id(classic_bid));

    int fn_slot = (int)IR_B(site->words[site->word_idx]);
    {
        MJBlockEmit mbe;
        _PyMethodJit_BeInit(&mbe, m, mv_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef m_fn = mj_emit_node(
                             &mbe,
                             _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&mbe, fn_slot)),
                             _PyJIT_REP_PTR);
        _PyJitRef m_ml = _PyMethodJit_BeLoadFieldCached(
            &mbe, m_fn, JIT_FIELD(MethodDescr_method), _PyJIT_REP_PTR, -1);
        _PyJitRef m_raw = _PyMethodJit_BeLoadFieldCached(
            &mbe, m_ml, JIT_FIELD(MethodDef_flags), _PyJIT_REP_I64, -1);
        int allowed = METH_VALUE | METH_KEYWORDS |
                      (nargs == 0 ? METH_NOARGS : (nargs == 1 ? METH_O : 0));
        _PyJitRef bad = be_arith_i64(
            &mbe, _PyJIT_OP_arith_And, m_raw,
            _PyMethodJit_BeConst(&mbe, _PyJIT_REP_I64,
                                 (int64_t)(_Py_METH_CALL_FLAGS & ~allowed)));
        if (be_guard_cmp(&mbe, _PyJIT_OP_arith_Eq, bad,
                         _PyMethodJit_BeConst(&mbe, _PyJIT_REP_I64, 0),
                         fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef meth = _PyMethodJit_BeLoadFieldCached(
            &mbe, m_ml, JIT_FIELD(MethodDef_meth), _PyJIT_REP_PTR, -1);
        uint16_t call_op = (uint16_t)(_PyJIT_OP_call_CValue0 + nargs);
        _PyJitRef m_args[_PyJIT_MAX_ARGS + 1];
        m_args[0] = meth;
        m_args[1] = _PyMethodJit_BeLoadHome(&mbe, self_slot);
        for (int i = 0; i < nargs; i++) {
            m_args[2 + i] = _PyMethodJit_BeLoadHome(&mbe, arg_slots[i]);
        }
        int32_t m_succs[2] = { ok_bid, err_bid };
        int16_t m_pslots[2] = { ok_pslot, err_pslot };
        _PyMethodCfg_SetCases(m, jit_block_id(mbe.bid), call_op,
                              m_args, (uint8_t)(2 + nargs), _PyJIT_NO_REF, 2,
                              site_needs_drain(site, call_op),
                              m_succs, m_pslots, NULL);
    }

    if (nargs <= 1) {
        MJBlockEmit cbe;
        _PyMethodJit_BeInit(&cbe, m, classic_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef c_fn = mj_emit_node(
                             &cbe,
                             _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&cbe, fn_slot)),
                             _PyJIT_REP_PTR);
        _PyJitRef c_ml = _PyMethodJit_BeLoadFieldCached(
            &cbe, c_fn, JIT_FIELD(MethodDescr_method), _PyJIT_REP_PTR, -1);
        _PyJitRef c_raw = _PyMethodJit_BeLoadFieldCached(
            &cbe, c_ml, JIT_FIELD(MethodDef_flags), _PyJIT_REP_I64, -1);
        _PyJitRef c_cf = be_arith_i64(
            &cbe, _PyJIT_OP_arith_And, c_raw,
            _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, (int64_t)_Py_METH_CALL_FLAGS));
        int want_flag = (nargs == 0) ? METH_NOARGS : METH_O;
        if (be_guard_cmp(&cbe, _PyJIT_OP_arith_Eq, c_cf,
                         _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, (int64_t)want_flag),
                         fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef meth = _PyMethodJit_BeLoadFieldCached(
            &cbe, c_ml, JIT_FIELD(MethodDef_meth), _PyJIT_REP_PTR, -1);
        uint16_t call_op = (nargs == 0)
            ? _PyJIT_OP_call_MethodDescrNoargs
            : _PyJIT_OP_call_MethodDescrO;
        _PyJitRef c_args[4];
        c_args[0] = _PyMethodJit_BeThread(&cbe);
        c_args[1] = meth;
        c_args[2] = _PyMethodJit_BeLoadHome(&cbe, self_slot);
        if (nargs == 1) {
            c_args[3] = _PyMethodJit_BeLoadHome(&cbe, arg_slots[0]);
        }
        int32_t c_succs[2] = { ok_bid, err_bid };
        int16_t c_pslots[2] = { ok_pslot, err_pslot };
        _PyMethodCfg_SetCases(m, jit_block_id(cbe.bid), call_op,
                              c_args, (uint8_t)((nargs == 0) ? 3 : 4),
                              _PyJIT_NO_REF, 2,
                              site_needs_drain(site, call_op),
                              c_succs, c_pslots, NULL);
    }
    return 0;
}

int
_PyMethodLower_TryInlineCallNative(const MJInlineSite *site, MJBlockEmit *be,
                       const _PyJitRef *args, const _PyFbHeader *fh,
                       int32_t ok_bid, int16_t ok_pslot,
                       int32_t err_bid, int16_t err_pslot)
{
    MJMethod *m = site->m;
    if (site->ic != NULL || ok_pslot < 0 || _PyMethodCfg_IsCold(be->m, jit_block_id(be->bid)) ||
        fh == NULL ||
        (fh->state != FB_MONO && fh->state != FB_POLY && fh->state != FB_MEGA) ||
        _PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >= MJ_MAX_BLOCK_GUARDS - 10) {
        return 0;
    }
    const _PyIRWord *head = &site->words[site->word_idx];
    _PyIRWord word = head[0];
    if (IR_HANDLER(word) != ROP_HANDLER_Call_Generic ||
        IR_IS_KW_WORD(word) || IR_IS_EX_WORD(word)) {
        return 0;
    }
    int no_self = (word & IR_F_NO_SELF) != 0;
    int operands = (int)IR_C(word);
    if (no_self) {
        if (operands > 2) {
            return 0;
        }
    }
    else {
        if (operands < 1 || operands > 3) {
            return 0;
        }
    }

    int fn_slot = (int)IR_B(word);
    int op_slots[3] = {0, 0, 0};
    for (int i = 0; i < operands; i++) {
        op_slots[i] = (int)_PyIR_CallOperand(head, i);
    }

    int32_t fallback_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (fallback_bid < 0) {
        return -1;
    }
    {
        MJBlockEmit fbe;
        _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef fb_args[4] = {
            _PyMethodJit_BeThread(&fbe),
            _PyMethodJit_BeFrame(&fbe),
            _PyMethodJit_BeLoadHome(&fbe, fn_slot),
            _PyMethodJit_BeConst(&fbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)head),
        };
        int32_t fb_succs[2] = { ok_bid, err_bid };
        int16_t fb_pslots[2] = { ok_pslot, err_pslot };
        _PyMethodCfg_SetCases(m, jit_block_id(fbe.bid), _PyJIT_OP_call_Native,
                              fb_args, 4, _PyJIT_NO_REF, 2,
                              site_needs_drain(site, _PyJIT_OP_call_Native),
                              fb_succs, fb_pslots, NULL);
    }

    _PyJitRef rc_ok = mj_emit_node(be, _PyJitB_frame_RecursionClear(args[0]), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, rc_ok, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef fn_v = args[2];
    _PyJitRef fn_is_obj = mj_emit_node(be, _PyJitB_val_IsObject(fn_v), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, fn_is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef fn_obj = mj_emit_node(be, _PyJitB_val_AsObject(fn_v), _PyJIT_REP_PTR);
    _PyJitRef fn_tp = _PyMethodJit_BeLoadFieldCached(
        be, fn_obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);

    if (no_self) {
        if (operands == 0) {
            if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, fn_tp,
                             _PyMethodJit_BeConst(
                                 be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)&PyCFunction_Type),
                             fallback_bid) < 0) {
                return -1;
            }
            if (emit_native_cfunc_dispatch(site, be, fn_obj, fn_slot, NULL, 0,
                                           fallback_bid, ok_bid, ok_pslot,
                                           err_bid, err_pslot) < 0) {
                return -1;
            }
            return m->failed ? -1 : 1;
        }
        /* 1 or 2 positional args without self slot: check PyCFunction first,
         * then PyMethodDescr (unbound Class.method(self, ...)). */
        int32_t cf_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        int32_t md_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        if (cf_bid < 0 || md_bid < 0) {
            return -1;
        }
        _PyJitRef is_cf = mj_emit_node(
                              be,
                              _PyJitB_arith_Eq(fn_tp, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyCFunction_Type)),
                              _PyJIT_REP_BOOL);
        _PyMethodCfg_SetBranch(be->m, jit_block_id(be->bid), is_cf,
                               jit_block_id(cf_bid), jit_block_id(md_bid));

        {
            MJBlockEmit cbe;
            _PyMethodJit_BeInit(&cbe, m, cf_bid, site->py_word, be->frame_phase, NULL);
            _PyJitRef c_obj = mj_emit_node(
                                  &cbe,
                                  _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&cbe, fn_slot)),
                                  _PyJIT_REP_PTR);
            if (emit_native_cfunc_dispatch(site, &cbe, c_obj, fn_slot,
                                           op_slots, operands,
                                           fallback_bid, ok_bid, ok_pslot,
                                           err_bid, err_pslot) < 0) {
                return -1;
            }
        }
        {
            MJBlockEmit mbe;
            _PyMethodJit_BeInit(&mbe, m, md_bid, site->py_word, be->frame_phase, NULL);
            _PyJitRef m_obj = mj_emit_node(
                                  &mbe,
                                  _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&mbe, fn_slot)),
                                  _PyJIT_REP_PTR);
            _PyJitRef m_tp = _PyMethodJit_BeLoadFieldCached(
                &mbe, m_obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
            if (be_guard_cmp(&mbe, _PyJIT_OP_arith_Eq, m_tp,
                             _PyMethodJit_BeConst(
                                 &mbe, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)&PyMethodDescr_Type),
                             fallback_bid) < 0) {
                return -1;
            }
            if (emit_native_mdescr_dispatch(site, &mbe, m_obj, op_slots[0],
                                            op_slots + 1, operands - 1,
                                            fallback_bid, ok_bid, ok_pslot,
                                            err_bid, err_pslot) < 0) {
                return -1;
            }
        }
        return m->failed ? -1 : 1;
    }

    /* Call has optional self slot at op_slots[0]; operands in [1..3]. */
    _PyJitRef s0 = _PyMethodJit_BeLoadHome(be, op_slots[0]);
    _PyJitRef self_present = mj_emit_node(be, _PyJitB_val_Present(s0), _PyJIT_REP_BOOL);
    int32_t with_self_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t no_self_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (with_self_bid < 0 || no_self_bid < 0) {
        return -1;
    }
    _PyMethodCfg_SetBranch(be->m, jit_block_id(be->bid), self_present,
                           jit_block_id(with_self_bid), jit_block_id(no_self_bid));

    int nargs = operands - 1;  /* 0, 1, or 2 */
    {
        MJBlockEmit wbe;
        _PyMethodJit_BeInit(&wbe, m, with_self_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef w_obj = mj_emit_node(
                              &wbe,
                              _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&wbe, fn_slot)),
                              _PyJIT_REP_PTR);
        _PyJitRef w_tp = _PyMethodJit_BeLoadFieldCached(
            &wbe, w_obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(&wbe, _PyJIT_OP_arith_Eq, w_tp,
                         _PyMethodJit_BeConst(
                             &wbe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyMethodDescr_Type),
                         fallback_bid) < 0) {
            return -1;
        }
        if (emit_native_mdescr_dispatch(site, &wbe, w_obj, op_slots[0],
                                        op_slots + 1, nargs,
                                        fallback_bid, ok_bid, ok_pslot,
                                        err_bid, err_pslot) < 0) {
            return -1;
        }
    }
    {
        MJBlockEmit nbe;
        _PyMethodJit_BeInit(&nbe, m, no_self_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef n_obj = mj_emit_node(
                              &nbe,
                              _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&nbe, fn_slot)),
                              _PyJIT_REP_PTR);
        _PyJitRef n_tp = _PyMethodJit_BeLoadFieldCached(
            &nbe, n_obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(&nbe, _PyJIT_OP_arith_Eq, n_tp,
                         _PyMethodJit_BeConst(
                             &nbe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyCFunction_Type),
                         fallback_bid) < 0) {
            return -1;
        }
        if (emit_native_cfunc_dispatch(site, &nbe, n_obj, fn_slot,
                                       op_slots + 1, nargs,
                                       fallback_bid, ok_bid, ok_pslot,
                                       err_bid, err_pslot) < 0) {
            return -1;
        }
    }
    return m->failed ? -1 : 1;
}

/* ---- Constant and monomorphic PyCFunction fast-call lowering ---- */

/* Verify that template blocks reachable from {result_bi, failed_bi} do not
 * depend on any template value defined outside that tail subgraph, so entry
 * lowering can replace the template's runtime flags-decode prelude while
 * reusing its canonical Publish/Retire/Poll and RetireFailedArgs tails. */
static int
cfunc_find_and_verify_tails(const WordCtx *wc, int *out_result_bi,
                            int *out_failed_bi,
                            uint8_t reach_tail[MJ_MAX_TPL_BLOCKS])
{
    const _PyJitTpl *t = wc->tpl;
    int result_bi = -1;
    int failed_bi = -1;
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi]) {
            continue;
        }
        const _PyJitTplBlock *tb = TPL_BLOCK(t, bi);
        for (int i = 0; i < tb->nops; i++) {
            const _PyJitTplOp *op = TPL_OP(t, tb->ops + i);
            if (op->code == _PyJIT_TPL_CASES && op->flags == 2 &&
                (op->op == _PyJIT_OP_call_BuiltinValues ||
                 op->op == _PyJIT_OP_call_BuiltinO))
            {
                const _PyJitTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
                const _PyJitTplEdge *e1 = TPL_EDGE(t, op->aux + 1);
                if (e0->block != _PyJIT_TPL_NO_BLOCK &&
                    e1->block != _PyJIT_TPL_NO_BLOCK)
                {
                    result_bi = e0->block;
                    failed_bi = e1->block;
                    break;
                }
            }
        }
        if (result_bi >= 0) {
            break;
        }
    }
    if (result_bi <= 0 || failed_bi <= 0 ||
        result_bi >= t->nblocks || failed_bi >= t->nblocks ||
        !wc->tb_reach[result_bi] || !wc->tb_reach[failed_bi] ||
        wc->tb_pure_miss[result_bi] || wc->tb_pure_miss[failed_bi] ||
        wc->tb_inline[result_bi] || wc->tb_inline[failed_bi] ||
        wc->tb_no_standalone[result_bi] || wc->tb_no_standalone[failed_bi] ||
        wc->tb_block[result_bi] < 0 || wc->tb_block[failed_bi] < 0)
    {
        return 0;
    }

    memset(reach_tail, 0, MJ_MAX_TPL_BLOCKS);
    int queue[MJ_MAX_TPL_BLOCKS];
    int qh = 0, qt = 0;
    reach_tail[result_bi] = 1;
    queue[qt++] = result_bi;
    if (!reach_tail[failed_bi]) {
        reach_tail[failed_bi] = 1;
        queue[qt++] = failed_bi;
    }
    while (qh < qt) {
        int cur = queue[qh++];
        const _PyJitTplBlock *tb = TPL_BLOCK(t, cur);
        for (int i = 0; i < tb->nops; i++) {
            const _PyJitTplOp *op = TPL_OP(t, tb->ops + i);
            int nedges = 0;
            if (op->code == _PyJIT_TPL_GOTO) {
                nedges = 1;
            }
            else if (op->code == _PyJIT_TPL_BRANCH) {
                nedges = 2;
            }
            else if (op->code == _PyJIT_TPL_CASES) {
                nedges = (int)op->flags;
            }
            for (int ei = 0; ei < nedges; ei++) {
                const _PyJitTplEdge *e = TPL_EDGE(t, op->aux + ei);
                if (e->block != _PyJIT_TPL_NO_BLOCK &&
                    e->block < t->nblocks && wc->tb_reach[e->block] &&
                    !wc->tb_pure_miss[e->block] && !reach_tail[e->block])
                {
                    reach_tail[e->block] = 1;
                    queue[qt++] = e->block;
                }
            }
        }
    }
    if (reach_tail[0]) {
        return 0;
    }

    uint8_t def_in_tail[_PyJIT_TPL_MAX_VALUES];
    memset(def_in_tail, 0, (size_t)t->nvalues);
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!reach_tail[bi]) {
            continue;
        }
        const _PyJitTplBlock *tb = TPL_BLOCK(t, bi);
        for (int pi = 0; pi < tb->nparams; pi++) {
            uint16_t pv = TPL_PARAM(t, tb, pi);
            if (pv < t->nvalues) {
                def_in_tail[pv] = 1;
            }
        }
        for (int i = 0; i < tb->nops; i++) {
            const _PyJitTplOp *op = TPL_OP(t, tb->ops + i);
            if (op->dst != _PyJIT_TPL_NO_VALUE && op->dst < t->nvalues) {
                def_in_tail[op->dst] = 1;
            }
        }
    }
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!reach_tail[bi]) {
            continue;
        }
        const _PyJitTplBlock *tb = TPL_BLOCK(t, bi);
        for (int i = 0; i < tb->nops; i++) {
            const _PyJitTplOp *op = TPL_OP(t, tb->ops + i);
            for (int ai = 0; ai < op->nargs; ai++) {
                const _PyJitTplArg *a = TPL_ARG(t, op, ai);
                if (a->kind == _PyJIT_TPLARG_VALUE && a->index < t->nvalues &&
                    !def_in_tail[a->index] && wc->val_cstate[a->index] != 1)
                {
                    return 0;
                }
            }
            int nedges = 0;
            if (op->code == _PyJIT_TPL_GOTO) {
                nedges = 1;
            }
            else if (op->code == _PyJIT_TPL_BRANCH) {
                nedges = 2;
            }
            else if (op->code == _PyJIT_TPL_CASES) {
                nedges = (int)op->flags;
            }
            for (int ei = 0; ei < nedges; ei++) {
                const _PyJitTplEdge *e = TPL_EDGE(t, op->aux + ei);
                for (int ai = 0; ai < e->nargs; ai++) {
                    const _PyJitTplArg *a = TPL_EDGE_ARG(t, e, ai);
                    if (a->kind == _PyJIT_TPLARG_VALUE && a->index < t->nvalues &&
                        !def_in_tail[a->index] && wc->val_cstate[a->index] != 1)
                    {
                        return 0;
                    }
                }
            }
        }
    }

    *out_result_bi = result_bi;
    *out_failed_bi = failed_bi;
    return 1;
}

static int
cfunc_is_container_intrinsic(const MJMethod *m, uint32_t w, int handler,
                             int arg_n, const PyMethodDef *ml)
{
    if (_PyMethodSpecial_CanInlineBuiltinWord(m, m->exec, w, handler) != 0) {
        return 1;
    }
    if (arg_n == 1 && ml->ml_meth != NULL) {
        const _PyIRWord *wp = &m->words[w];
        const _PyFbCall *cfb = NULL;
        if (IR_D(wp[0]) != IR_FB_SHARED) {
            const _PyFbHeader *fh = _PyIR_FbEntry(m->words, (uint32_t)IR_D(wp[0]));
            if (fh != NULL && fh->kind == FB_CALL) {
                cfb = (const _PyFbCall *)fh;
            }
        }
        _PyJitIntrinsicMatch im;
        if (_PyJitIntrinsic_Match(_PyInterpreterState_GET(), _PyJIT_INTRIN_METHOD,
                                  _PyJIT_INTRIN_BOUND_CFUNC, 1, NULL,
                                  _PyJIT_NO_REF, cfb, &im) &&
            im.meth == ml->ml_meth)
        {
            return 1;
        }
    }
    return 0;
}

typedef struct {
    const PyCFunctionObject *cf_obj;
    const PyMethodDef *ml;
    int64_t cf_word;
    int is_const_cf;
    int from_baked_hint;
    int hint_builtin;
} MJConstCfuncTarget;

static int
cfunc_resolve_callee_target(const MJMethod *m, MJBlockEmit *ebb_be,
                            int fn_slot, MJConstCfuncTarget *out)
{
    memset(out, 0, sizeof(*out));
    MJEbbState *ebb = (ebb_be != NULL) ? ebb_be->ebb : NULL;
    const _PyJitIR *ebb_ir = (ebb_be != NULL) ? _PyMethodCfg_BlockIR(ebb_be->m, jit_block_id(ebb_be->bid)) : NULL;
    JitInsSpan ebb_sp = (ebb_ir != NULL) ? _PyJitIR_Span(ebb_ir) : (JitInsSpan){0};

    if (ebb != NULL && fn_slot >= 0 && fn_slot < MJ_EBB_MAX_SLOTS) {
        if (fn_slot < (int)ebb->nslots_used &&
            ebb->slot_val[fn_slot] != _PyJIT_NO_REF && ebb_ir != NULL &&
            ebb->slot_val[fn_slot] < ebb_sp.n &&
            ebb_sp.ins[ebb->slot_val[fn_slot]].op == _PyJIT_OP_core_Const &&
            ebb_sp.ins[ebb->slot_val[fn_slot]].rep == _PyJIT_REP_WORD)
        {
            out->cf_word = ebb_sp.ins[ebb->slot_val[fn_slot]].imm;
            out->is_const_cf = 1;
        }
        else if (ebb->baked_hint_mask & (UINT64_C(1) << fn_slot)) {
            out->cf_word = ebb->baked_hint_val[fn_slot];
            out->is_const_cf = 1;
            out->from_baked_hint = 1;
            out->hint_builtin = (int)ebb->baked_hint_builtin[fn_slot];
        }
    }
    if (out->is_const_cf) {
        PyValueBorrow cv = { (uintptr_t)out->cf_word };
        if (!PyValue_IsObject(cv)) {
            out->is_const_cf = 0;
        }
        else {
            PyObject *co = PyValue_AsKnownObjectBorrow(cv);
            if (!Py_IS_TYPE(co, &PyCFunction_Type) ||
                (out->from_baked_hint &&
                 (out->hint_builtin ? m->plan.builtins_cell : m->plan.globals_cell) == NULL))
            {
                out->is_const_cf = 0;
            }
            else {
                const PyCFunctionObject *cf = (const PyCFunctionObject *)co;
                if (cf->m_ml != NULL && cf->m_ml->ml_meth != NULL) {
                    out->cf_obj = cf;
                    out->ml = cf->m_ml;
                }
                else {
                    out->is_const_cf = 0;
                }
            }
        }
    }
    if (out->ml == NULL && ebb != NULL && fn_slot >= 0 &&
        fn_slot < MJ_EBB_MAX_SLOTS &&
        (ebb->cfunc_ml_mask & (UINT64_C(1) << fn_slot)))
    {
        out->ml = ebb->cfunc_ml_val[fn_slot];
    }
    if (out->ml == NULL) {
        int src_slot = fn_slot;
        if ((src_slot < 0 || src_slot >= 64 || m->plan.cfunc_ml_hint[src_slot] == NULL) &&
            ebb != NULL && ebb_ir != NULL && fn_slot >= 0 &&
            fn_slot < (int)ebb->nslots_used &&
            ebb->slot_val[fn_slot] != _PyJIT_NO_REF)
        {
            _PyJitRef r = ebb->slot_val[fn_slot];
            if (r < ebb_sp.n && ebb_sp.ins[r].op == _PyJIT_OP_own_Dup &&
                ebb_sp.ins[r].nargs == 1)
            {
                r = _PyJitSpan_Operands(ebb_sp, &ebb_sp.ins[r])[0];
            }
            if (r < ebb_sp.n &&
                ebb_sp.ins[r].op == _PyJIT_OP_frame_LoadSlot &&
                ebb_sp.ins[r].imm >= 0 && ebb_sp.ins[r].imm < 64)
            {
                src_slot = (int)ebb_sp.ins[r].imm;
            }
        }
        if (src_slot >= 0 && src_slot < 64) {
            out->ml = m->plan.cfunc_ml_hint[src_slot];
        }
    }
    return (out->ml != NULL && out->ml->ml_meth != NULL) ? 1 : 0;
}

static int
cfunc_select_fast_call_op(const MJConstCfuncTarget *tgt, int arm, int arg_n,
                          uint16_t *out_call_op, int *out_is_mv,
                          int *out_is_static)
{
    int raw_flags = tgt->ml->ml_flags;
    int call_flags = raw_flags & _Py_METH_CALL_FLAGS;
    int is_mv = (call_flags & METH_VALUE) != 0;
    *out_is_mv = is_mv;
    *out_is_static = (raw_flags & METH_STATIC) != 0;

    if (is_mv) {
        if (arm == ROP_HANDLER_Call_BuiltinFast) {
            int ok = (call_flags == METH_VALUE) ||
                     (arg_n == 0 && call_flags == (METH_VALUE | METH_NOARGS)) ||
                     (arg_n == 1 && call_flags == (METH_VALUE | METH_O));
            if (!ok) {
                return 0;
            }
        }
        else if (arm == ROP_HANDLER_Call_BuiltinFastKeywords) {
            if (call_flags != (METH_VALUE | METH_KEYWORDS)) {
                return 0;
            }
        }
        else if (arg_n != 1 || call_flags != (METH_VALUE | METH_O)) {
            return 0;
        }
        *out_call_op = (uint16_t)(_PyJIT_OP_call_CValue0 + arg_n);
        return 1;
    }

    /* Non-METH_VALUE PyMethodDef pointers are only specialized when the
     * watched dict cell or co_consts proves the PyCFunctionObject alive. */
    if (!tgt->is_const_cf) {
        return 0;
    }
    if (arm == ROP_HANDLER_Call_BuiltinO) {
        if (arg_n != 1 || call_flags != METH_O) {
            return 0;
        }
        *out_call_op = _PyJIT_OP_call_BuiltinO;
        return 1;
    }
    if (arm == ROP_HANDLER_Call_BuiltinFast) {
        if (call_flags != METH_FASTCALL) {
            return 0;
        }
        *out_call_op = _PyJIT_OP_call_BuiltinValues;
        return 1;
    }
    if (call_flags != (METH_FASTCALL | METH_KEYWORDS)) {
        return 0;
    }
    *out_call_op = _PyJIT_OP_call_BuiltinValues;
    return 1;
}

/* Specialize Call.BuiltinFast / Call.BuiltinFastKeywords / Call.BuiltinO when
 * the callee is a compile-time constant PyCFunction (watched global/builtin or
 * co_consts) or a monomorphic METH_VALUE PyMethodDef hint (sampled local or
 * baked-module attribute).  Eliminates runtime MethodDef.flags loading,
 * bitmask decoding, METH_VALUE/METH_STATIC branching, and indirect meth loads,
 * while preserving RecursionClear, Frame.instr_ptr publish, sys.monitoring
 * body-gate diversion, cold template fallback, and canonical Publish/Raise
 * tails.  Returns 1 if specialized, 0 if declined, -1 on fatal error. */
int
_PyMethodSpecial_TryExpandConstCFunction(WordCtx *wc, int handler,
                                         MJBlockEmit *ebb_be,
                                         uint32_t ebb_next_w,
                                         int32_t next_override_bid)
{
    (void)ebb_next_w;
    MJMethod *m = wc->m;
    if (m->tier == MJ_TIER_BASELINE || wc->force_cold ||
        wc->raw_miss_bid >= 0 || next_override_bid >= 0 ||
        _PyMethodCfg_IsCold(m, jit_block_id(wc->entry_bid)) ||
        _PyMethodCfg_NumGuards(m, jit_block_id(wc->entry_bid)) >= MJ_MAX_BLOCK_GUARDS - 12)
    {
        return 0;
    }
    int arm = _PyIR_DeclaredArm(handler);
    if (arm != ROP_HANDLER_Call_BuiltinFast &&
        arm != ROP_HANDLER_Call_BuiltinFastKeywords &&
        arm != ROP_HANDLER_Call_BuiltinO)
    {
        return 0;
    }

    const _PyIRWord *head = &m->words[wc->w];
    _PyIRWord word = head[0];
    if (IR_IS_KW_WORD(word) || IR_IS_EX_WORD(word)) {
        return 0;
    }
    int fn_slot = (int)IR_B(word);
    int total = (int)IR_C(word);
    int has_self = _PyIR_CallHasSelf(word);
    if (has_self && total < 1) {
        return 0;
    }
    int arg_base = has_self ? 1 : 0;
    int arg_n = total - arg_base;
    if (arg_n < 0 || arg_n > 4) {
        return 0;
    }

    MJConstCfuncTarget tgt;
    if (!cfunc_resolve_callee_target(m, ebb_be, fn_slot, &tgt) ||
        cfunc_is_container_intrinsic(m, wc->w, handler, arg_n, tgt.ml))
    {
        return 0;
    }
    uint16_t call_op = 0;
    int is_mv = 0, is_static = 0;
    if (!cfunc_select_fast_call_op(&tgt, arm, arg_n, &call_op, &is_mv, &is_static)) {
        return 0;
    }

    int result_bi = -1, failed_bi = -1;
    uint8_t reach_tail[MJ_MAX_TPL_BLOCKS];
    if (!cfunc_find_and_verify_tails(wc, &result_bi, &failed_bi, reach_tail)) {
        return 0;
    }
    const _PyJitTpl *t = wc->tpl;
    const _PyJitTplBlock *res_tb = TPL_BLOCK(t, result_bi);
    const _PyJitTplBlock *fail_tb = TPL_BLOCK(t, failed_bi);
    if (res_tb->nparams != 1) {
        return 0;
    }
    int16_t ok_pslot = wc->val_slot[TPL_PARAM(t, res_tb, 0)];
    int16_t err_pslot = (fail_tb->nparams >= 1)
        ? wc->val_slot[TPL_PARAM(t, fail_tb, 0)] : -1;
    if (ok_pslot < 0) {
        return 0;
    }

    int32_t miss_bid = _PyMethodCfg_GetMissBlock(m, wc->w).v;
    if (miss_bid < 0) {
        return -1;
    }
    int32_t fallback_bid = miss_bid;

    MJBlockEmit be;
    MJEbbState local_ebb;
    if (ebb_be != NULL) {
        be = *ebb_be;
        _PyMethodJit_BeSetWord(&be, wc->w);
        be.frame_phase = MJ_FRAME_LIVE;
        if (be.ebb != NULL) {
            _PyMethodJit_EbbClearTpl(be.ebb);
        }
    }
    else {
        _PyMethodJit_BeInit(&be, m, wc->entry_bid, wc->w, MJ_FRAME_LIVE,
                            &local_ebb);
    }

    if (has_self) {
        _PyJitRef s0 = _PyMethodJit_BeLoadHome(&be, _PyIR_CallOperand(head, 0));
        _PyJitRef present = mj_emit_node(&be, _PyJitB_val_Present(s0), _PyJIT_REP_BOOL);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, present,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0),
                         fallback_bid) < 0)
        {
            return -1;
        }
    }

    _PyJitRef fn_v = _PyMethodJit_BeLoadHome(&be, fn_slot);
    _PyJitRef fn_obj = _PyJIT_NO_REF;
    if (tgt.is_const_cf) {
        if (tgt.from_baked_hint) {
            if (_PyMethodSpecial_EmitBakedHintGuard(&be, fn_v, tgt.cf_word,
                                                    tgt.hint_builtin, 1,
                                                    fallback_bid) < 0)
            {
                return -1;
            }
        }
        else if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, fn_v,
                              _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, tgt.cf_word),
                              fallback_bid) < 0)
        {
            return -1;
        }
    }
    else {
        _PyJitRef fn_is_obj = mj_emit_node(&be, _PyJitB_val_IsObject(fn_v), _PyJIT_REP_BOOL);
        if (_PyMethodJit_BeEmitGuard(&be, fn_is_obj, fallback_bid) < 0) {
            return -1;
        }
        fn_obj = mj_emit_node(&be, _PyJitB_val_AsObject(fn_v), _PyJIT_REP_PTR);
        _PyJitRef fn_tp = _PyMethodJit_BeLoadFieldCached(
            &be, fn_obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, fn_tp,
                         _PyMethodJit_BeConst(
                             &be, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyCFunction_Type),
                         fallback_bid) < 0)
        {
            return -1;
        }
        _PyJitRef loaded_ml = _PyMethodJit_BeLoadFieldCached(
            &be, fn_obj, JIT_FIELD(CFunction_ml), _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, loaded_ml,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)tgt.ml),
                         fallback_bid) < 0)
        {
            return -1;
        }
    }

    _PyJitRef rc_ok = mj_emit_node(
        &be, _PyJitB_core_CStackOk(), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&be, rc_ok, miss_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BePublishIp(&be);

    _PyJitRef c_args[_PyJIT_MAX_ARGS + 1];
    uint8_t c_nargs;
    if (is_mv) {
        _PyJitRef meth_r = _PyMethodJit_BeConst(
            &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)tgt.ml->ml_meth);
        _PyJitRef self_r;
        if (is_static) {
            self_r = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);
        }
        else if (tgt.is_const_cf) {
            self_r = _PyMethodJit_BeConst(
                &be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(tgt.cf_obj->m_self));
        }
        else {
            self_r = _PyMethodJit_BeLoadFieldCached(
                &be, fn_obj, JIT_FIELD(CFunction_self), _PyJIT_REP_WORD, -1);
        }
        c_nargs = (uint8_t)(2 + arg_n);
        c_args[0] = meth_r;
        c_args[1] = self_r;
        for (int i = 0; i < arg_n; i++) {
            int aslot = _PyIR_CallOperand(head, arg_base + i);
            c_args[2 + i] = _PyMethodJit_BeLoadHome(&be, aslot);
        }
    }
    else {
        c_nargs = 4;
        c_args[0] = _PyMethodJit_BeThread(&be);
        c_args[1] = _PyMethodJit_BeFrame(&be);
        c_args[2] = fn_v;
        c_args[3] = _PyMethodJit_BeConst(
            &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)head);
    }
    int32_t c_succs[2] = { wc->tb_block[result_bi], wc->tb_block[failed_bi] };
    int16_t c_pslots[2] = { ok_pslot, err_pslot };
    _PyMethodCfg_SetCases(m, jit_block_id(be.bid), call_op,
                          c_args, c_nargs, _PyJIT_NO_REF, 2,
                          (uint8_t)_PyMethodPlan_NeedsDrainAfter(call_op),
                          c_succs, c_pslots, NULL);

    if (ebb_be != NULL) {
        *ebb_be = be;
    }
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!reach_tail[bi]) {
            wc->tb_reach[bi] = 0;
        }
    }
    return m->failed ? -1 : 1;
}

#endif  /* _PY_JIT_SUPPORTED */
