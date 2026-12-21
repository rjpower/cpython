/*
 * Top-level MJSpecialHandler dispatch and specialized lowerings for Jump.Warm,
 * Start.Frame, generator suspend/return, Call.Init, and direct/polymorphic
 * call arms during Method JIT expansion.
 *
 * Entry guards validate callee identity, arity, C-stack depth, and slot
 * reservation before mutating caller frame homes or pushing a child frame.
 * Generic template walking lives in expand.c and small-callee virtual-frame
 * inlining lives in inline_{plan,vframe,call}.c.
 */

#include "Python.h"
#include "pycore_backoff.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_collections.h"
#include "pycore_dict.h"
#include "pycore_feedback.h"
#include "pycore_finalizer_queue.h"
#include "pycore_frame.h"
#include "pycore_freelist_state.h"
#include "pycore_gc.h"
#include "pycore_genobject.h"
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

#include "special.h"

/* ---- Special fast lowerings for Jump.Warm and Start.Frame ---- */

static int
expand_jump_warm(MJMethod *m, uint32_t w)
{
    int32_t bid = m->winfo[w].entry_block;
    int tgt = _PyIR_StaticTarget(m->words, w);
    assert(tgt >= 0 && (uint32_t)tgt < m->nwords);
    int32_t tgt_block = _PyMethodJit_TargetWordBlock(m, (uint32_t)tgt);
    if (tgt_block < 0) {
        return -1;
    }
    if (m->winfo[w].site_idx == UINT32_MAX) {
        int32_t slow_blk = _PyMethodJit_GetInterpretBlock(m, w);
        if (slow_blk < 0) {
            return -1;
        }
        MJBlockEmit be;
        _PyMethodJit_BeInit(&be, m, bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef tstate = _PyMethodJit_BeThread(&be);
        _PyJitRef breaker = _PyMethodJit_BeLoadFieldCached(
            &be, tstate, _PyJIT_FIELD_Thread_eval_breaker, _PyJIT_REP_I64, -1);
        _PyJitRef ev_mask = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, _PY_EVAL_EVENTS_MASK);
        _PyJitRef events = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, breaker, ev_mask);
        _PyJitRef no_events = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, events,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0));
        MJBlock *b = &m->blocks[bid];
        b->term = MJ_TERM_BRANCH;
        b->u.branch.cond = no_events;
        b->succ[0] = tgt_block;
        b->succ[1] = slow_blk;
        return m->failed ? -1 : 0;
    }
    MJBlock *b = &m->blocks[bid];
    b->term = MJ_TERM_JUMP_WARM;
    b->u.jump_warm.word = w;
    b->u.jump_warm.target = (uint32_t)tgt;
    b->succ[0] = tgt_block;
    b->u.jump_warm.site_idx = m->winfo[w].site_idx;
    return 0;
}

static int
expand_start_frame(MJMethod *m, uint32_t w)
{
    int32_t bid = m->winfo[w].entry_block;
    int tgt = _PyIR_StaticTarget(m->words, w);
    int32_t entry_blk = _PyMethodJit_TargetWordBlock(m, (uint32_t)tgt);
    int32_t resume_blk = _PyMethodJit_TargetWordBlock(m, w + 1);
    int32_t slow_blk = _PyMethodJit_GetInterpretBlock(m, w);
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
    _PyJitRef a_soft[1] = {tstate};
    _PyJitIns ins_soft = {
        .op = _PyJIT_OP_obj_LoadField, .rep = _PyJIT_REP_I64, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_Thread_depth_soft, .imm = -1,
    };
    _PyJitRef soft = _PyMethodJit_BeEmit(&be, &ins_soft, a_soft);
    _PyJitRef a_depth[1] = {frame};
    _PyJitIns ins_depth = {
        .op = _PyJIT_OP_obj_LoadField, .rep = _PyJIT_REP_I64, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_Frame_depth, .imm = -1,
    };
    _PyJitRef depth = _PyMethodJit_BeEmit(&be, &ins_depth, a_depth);
    _PyJitRef a_le[2] = {depth, soft};
    _PyJitIns ins_le = {
        .op = _PyJIT_OP_arith_Le, .rep = _PyJIT_REP_BOOL, .nargs = 2,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
    };
    _PyJitRef fast = _PyMethodJit_BeEmit(&be, &ins_le, a_le);

    int g = _PyMethodJit_AddGuard(m, be_block(&be), slow_blk);
    if (g < 0) {
        return -1;
    }
    _PyJitRef ga[1] = {fast};
    _PyJitIns gi = {
        .op = _PyJIT_OP_trace_Guard, .rep = _PyJIT_REP_NONE, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = (uint16_t)g,
    };
    (void)_PyMethodJit_BeEmit(&be, &gi, ga);

    /* Inline _PyRop_frame_InitImage when nconst <= 20 and there are no freevars */
    if (m->exec->nconst <= 20 && m->code->co_nfreevars == 0 &&
        (m->exec->nconst == 0 || m->exec->const_image != NULL)) {
        _PyJitRef ip = _PyMethodJit_BeConst(
            &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->words[w]);
        _PyJitRef a_rp[2] = {frame, ip};
        _PyJitIns ins_rp = {
            .op = _PyJIT_OP_obj_InitField, .rep = _PyJIT_REP_NONE, .nargs = 2,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
            .field = _PyJIT_FIELD_Frame_return_pc, .imm = -1,
        };
        (void)_PyMethodJit_BeEmit(&be, &ins_rp, a_rp);
        _PyJitRef zero = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0);
        _PyJitRef a_rs[2] = {frame, zero};
        _PyJitIns ins_rs = {
            .op = _PyJIT_OP_obj_InitField, .rep = _PyJIT_REP_NONE, .nargs = 2,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
            .field = _PyJIT_FIELD_Frame_return_slot, .imm = -1,
        };
        (void)_PyMethodJit_BeEmit(&be, &ins_rs, a_rs);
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

    _PyJitRef next_head = _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                     (int64_t)(uintptr_t)&m->words[w + 1]);
    /* Matches _PyRop_StartEntry: IR_HANDLER(words[w + 1]) == ROP_HANDLER_Resume_Poll */
    _PyJitRef nw = _PyMethodJit_BeLoadAtOff(&be, next_head, 0, _PyJIT_REP_I64);
    _PyJitRef mask = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, IR_HANDLER_MASK);
    _PyJitRef a_and[2] = {nw, mask};
    _PyJitIns ins_and = {
        .op = _PyJIT_OP_arith_And, .rep = _PyJIT_REP_I64, .nargs = 2,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
    };
    _PyJitRef h = _PyMethodJit_BeEmit(&be, &ins_and, a_and);
    _PyJitRef want = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, ROP_HANDLER_Resume_Poll);
    _PyJitRef a_eq[2] = {h, want};
    _PyJitIns ins_eq = {
        .op = _PyJIT_OP_arith_Eq, .rep = _PyJIT_REP_BOOL, .nargs = 2,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
    };
    _PyJitRef skips = _PyMethodJit_BeEmit(&be, &ins_eq, a_eq);
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->u.branch.cond = skips;
    be_block(&be)->succ[0] = entry_blk;
    be_block(&be)->succ[1] = resume_blk;
    return m->failed ? -1 : 0;
}

/* Resume.Poll / Resume.Warm: check tstate->eval_breaker == code->_co_instrumentation_version.
 * Since _co_instrumentation_version always has (_PY_EVAL_EVENTS_MASK) bits clear,
 * equality proves BOTH instrumentation is current AND no eval-breaker events are
 * pending (matching _PyRop_InstrumentationCurrent + _PyFrame_CodeInstrumentationVersion).
 * On mismatch (stale instrumentation or pending event), exit cleanly to interpret. */
static int
expand_resume_poll(MJMethod *m, uint32_t w)
{
    static_assert(sizeof(m->code->_co_instrumentation_version) == sizeof(int64_t),
                  "_co_instrumentation_version must be 64-bit");
    int32_t bid = m->winfo[w].entry_block;
    int32_t next_blk = _PyMethodJit_TargetWordBlock(m, w + 1);
    int32_t slow_blk = _PyMethodJit_GetInterpretBlock(m, w);
    if (next_blk < 0 || slow_blk < 0) {
        return -1;
    }
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef tstate = _PyMethodJit_BeThread(&be);
    _PyJitRef a_brk[1] = {tstate};
    _PyJitIns ins_brk = {
        .op = _PyJIT_OP_obj_LoadField, .rep = _PyJIT_REP_I64, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_Thread_eval_breaker, .imm = -1,
    };
    _PyJitRef breaker = _PyMethodJit_BeEmit(&be, &ins_brk, a_brk);
    _PyJitRef ver_ptr = _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                   (int64_t)(uintptr_t)&m->code->_co_instrumentation_version);
    _PyJitRef version = _PyMethodJit_BeLoadAtOff(&be, ver_ptr, 0, _PyJIT_REP_I64);
    _PyJitRef a_eq[2] = {breaker, version};
    _PyJitIns ins_eq = {
        .op = _PyJIT_OP_arith_Eq, .rep = _PyJIT_REP_BOOL, .nargs = 2,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
    };
    _PyJitRef current = _PyMethodJit_BeEmit(&be, &ins_eq, a_eq);
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->u.branch.cond = current;
    be_block(&be)->succ[0] = next_blk;
    be_block(&be)->succ[1] = slow_blk;
    return m->failed ? -1 : 0;
}

#if !defined(Py_STATS) && !defined(Py_GIL_DISABLED)
typedef struct {
    uint32_t ver;
    const _PyCodeExec *exec;
    int nslots;
} MJPolyExactWay;

static int
collect_poly_exact_ways(const MJMethod *m, uint32_t w, const _PyFbHeader *fb,
                        MJPolyExactWay ways[FB_POLY_SIZE],
                        int *out_self_present, int *out_first,
                        int *out_operands, int *out_max_nslots)
{
    if (fb == NULL || fb->kind != FB_CALL || fb->poly == 0) {
        return 0;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    const _PyFbPoly *poly = _PyFb_PolyOf(_PyIR_FbBlock(m->words), fb);
    int nways = 0;
    int want_self_present = -1;
    int want_first = -1;
    int want_operands = -1;
    int max_nslots = 0;

    for (int i = 0; i < FB_POLY_SIZE; i++) {
        uint16_t h = FT_ATOMIC_LOAD_UINT16_RELAXED(poly->handler[i]);
        if (h == 0) {
            break;
        }
        if (h != ROP_HANDLER_Call_Exact) {
            continue;
        }
        uint32_t ver = poly->type_version[i];
        const _PyFbCallee *ce = &poly->payload[i].callee;
        if (ver == 0 || !_PyFunction_IsVersionValid(ver) ||
            ce->exec == NULL ||
            ce->nslots < ce->operands || ce->nslots > 64 ||
            ce->operands > 8) {
            continue;
        }
        /* Validate ce->exec liveness before dereferencing exec->code / words:
         * a dynamically created function/code object recorded in poly may have
         * been garbage-collected before this caller is compiled. */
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
                 ((PyCodeObject *)vslot->code)->co_version == ver) {
            exec = ((PyCodeObject *)vslot->code)->_co_exec;
        }
        else if (_PyMethodJit_IsLiveExec(interp, ce->exec)) {
            exec = ce->exec;
        }
        if (exec == NULL || exec != ce->exec ||
            exec->code == NULL || !PyCode_Check(exec->code) ||
            exec->code->_co_exec != exec || exec->words == NULL ||
            (exec->jit_lower_flags & (_PyEXEC_F_FAST_LOWERED | _PyEXEC_F_FAST_PINNED)) ==
                _PyEXEC_F_FAST_LOWERED) {
            continue;
        }
        int dup = 0;
        for (int j = 0; j < nways; j++) {
            if (ways[j].ver == ver) {
                dup = 1;
                break;
            }
        }
        if (dup) {
            continue;
        }
        if (nways == 0) {
            want_self_present = (int)ce->self_present;
            want_first = (int)ce->first;
            want_operands = (int)ce->operands;
        }
        else if ((int)ce->self_present != want_self_present ||
                 (int)ce->first != want_first ||
                 (int)ce->operands != want_operands) {
            continue;
        }
        ways[nways++] = (MJPolyExactWay){
            .ver = ver,
            .exec = ce->exec,
            .nslots = (int)ce->nslots,
        };
        if ((int)ce->nslots > max_nslots) {
            max_nslots = (int)ce->nslots;
        }
    }
    if (nways == 0 || ((m->words[w] & IR_F_NO_SELF) != 0 && want_self_present)) {
        return 0;
    }
    *out_self_present = want_self_present;
    *out_first = want_first;
    *out_operands = want_operands;
    *out_max_nslots = max_nslots;
    return nways;
}

typedef struct {
    MJBlockEmit *be;
    int fn_slot;
} MJCallPolyReloadCtx;

static _PyJitRef
mj_call_poly_reload_ver(void *cb_ctx)
{
    MJCallPolyReloadCtx *rc = (MJCallPolyReloadCtx *)cb_ctx;
    _PyJitRef fn_v = _PyMethodJit_BeLoadHome(rc->be, rc->fn_slot);
    _PyJitRef fobj = _PyMethodJit_BeEmitUnary(
        rc->be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, fn_v);
    return _PyMethodJit_BeLoadFieldCached(
        rc->be, fobj, _PyJIT_FIELD_Function_version, _PyJIT_REP_I64, -1);
}

/* Emit inline 1-4 way func_version PIC + shared inline frame push for
 * Call.PolyExact exact Python functions.  Returns the cold fallback probe_bid
 * (> 0) if emitted, 0 if no exact ways are eligible, or -1 on error. */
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
    MJPolyExactWay ways[FB_POLY_SIZE];
    int want_self_present = 0, want_first = 0, want_operands = 0, max_nslots = 0;
    int nways = collect_poly_exact_ways(
        m, w, fb, ways, &want_self_present, &want_first, &want_operands,
        &max_nslots);
    if (nways == 0) {
        return 0;
    }
    _PyIRWord head = m->words[w];
    uint32_t wlen = (uint32_t)_PyIR_WordLength(head);
    int dst_slot = (int)IR_A(head);
    int fn_slot = (int)IR_B(head);
    int fn_local = (head & IR_F_LOCAL_B) != 0;

    if (m->max_tpl_slots < 1) {
        m->max_tpl_slots = 1;
    }
    int32_t probe_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t push_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t way_hit[FB_POLY_SIZE];
    if (probe_bid < 0 || push_bid < 0) {
        return -1;
    }
    for (int i = 0; i < nways; i++) {
        way_hit[i] = _PyMethodJit_NewBlock(m, -1, 0);
        if (way_hit[i] < 0) {
            return -1;
        }
    }

    /* Entry: guard exact PyFunction_Type, self presence, and stack headroom. */
    MJBlockEmit ebe;
    _PyMethodJit_BeInit(&ebe, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef tstate = _PyMethodJit_BeThread(&ebe);
    _PyJitRef fn_v = _PyMethodJit_BeLoadHome(&ebe, fn_slot);
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        &ebe, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, fn_v);
    if (_PyMethodJit_BeEmitGuard(&ebe, is_obj, probe_bid) < 0) {
        return -1;
    }
    _PyJitRef fobj = _PyMethodJit_BeEmitUnary(
        &ebe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, fn_v);
    _PyJitRef ftp = _PyMethodJit_BeLoadFieldCached(
        &ebe, fobj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&ebe, _PyJIT_OP_arith_Eq, ftp,
                     _PyMethodJit_BeConst(&ebe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyFunction_Type),
                     probe_bid) < 0) {
        return -1;
    }
    if ((head & IR_F_NO_SELF) == 0) {
        int self_slot = _PyIR_CallOperand(&m->words[w], 0);
        _PyJitRef sv = _PyMethodJit_BeLoadHome(&ebe, self_slot);
        uint16_t cmp_op = want_self_present ? _PyJIT_OP_arith_Ne : _PyJIT_OP_arith_Eq;
        if (be_guard_cmp(&ebe, cmp_op, sv,
                         _PyMethodJit_BeConst(&ebe, _PyJIT_REP_WORD, 0),
                         probe_bid) < 0) {
            return -1;
        }
    }

    int64_t need_bytes = (int64_t)(offsetof(_PyInterpreterFrame, slots) +
                                   (size_t)max_nslots * sizeof(PyValue));
    if (_PyMethodJit_BeEmitFrameSpaceGuard(&ebe, tstate, need_bytes,
                                           probe_bid) < 0) {
        return -1;
    }

    _PyJitRef ver = _PyMethodJit_BeLoadFieldCached(
        &ebe, fobj, _PyJIT_FIELD_Function_version, _PyJIT_REP_I64, -1);
    int64_t keys[FB_POLY_SIZE];
    for (int i = 0; i < nways; i++) {
        keys[i] = (int64_t)ways[i].ver;
    }
    /* Reserve tpl[0] for child frame handoff into push_bid. */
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
    };
    if (_PyJitIntrinsic_EmitPicLadder(&sink, ver, keys, way_hit, nways, nways,
                                      probe_bid, mj_call_poly_reload_ver,
                                      &rctx) < 0) {
        return -1;
    }

    for (int i = 0; i < nways; i++) {
        MJBlockEmit wbe;
        _PyMethodJit_BeInit(&wbe, m, way_hit[i], w, MJ_FRAME_LIVE, NULL);
        _PyJitRef wtstate = _PyMethodJit_BeThread(&wbe);
        _PyJitRef child = be_emit_frame_allocate(
            &wbe, wtstate, ways[i].nslots, want_operands, ways[i].exec);
        _PyJitRef code_ref = _PyMethodJit_BeConst(
            &wbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)ways[i].exec->code);
        _PyJitRef words_ref = _PyMethodJit_BeConst(
            &wbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)ways[i].exec->words);
        _PyMethodJit_BeInitField(&wbe, child, _PyJIT_FIELD_Frame_executable,
                                 -1, code_ref);
        _PyMethodJit_BeInitField(&wbe, child, _PyJIT_FIELD_Frame_instr_ptr,
                                 -1, words_ref);
        _PyMethodJit_BeStoreAtOff(
            &wbe, child, (int64_t)offsetof(_PyInterpreterFrame, ir_words),
            words_ref);
        _PyMethodJit_BeStoreTpl(&wbe, 0, child);
        be_block(&wbe)->term = MJ_TERM_JUMP;
        be_block(&wbe)->succ[0] = push_bid;
    }

    /* Shared inline push + dispatch epilogue for all exact PIC ways. */
    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, push_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef ptstate = _PyMethodJit_BeThread(&pbe);
    _PyJitRef pframe = _PyMethodJit_BeFrame(&pbe);
    _PyJitRef child = _PyMethodJit_BeLoadTpl(&pbe, 0, _PyJIT_REP_PTR);
    _PyJitRef zword = _PyMethodJit_BeConst(&pbe, _PyJIT_REP_WORD, 0);

    _PyJitRef func = _PyMethodJit_BeLoadHome(&pbe, fn_slot);
    if (fn_local) {
        func = _PyMethodJit_BeDup(&pbe, func);
    }
    else {
        _PyMethodJit_BeStoreHome(&pbe, fn_slot, zword);
    }
    _PyMethodJit_BeInitChildFrameHeader(
        &pbe, child, pframe, _PyJIT_NO_REF, _PyJIT_NO_REF, func, 0);

    const _PyIRWord *whead = &m->words[w];
    for (int i = 0; i < want_operands; i++) {
        int idx = want_first + i;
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
            &pbe, child, _PyJIT_FIELD_Frame_slots, (int64_t)i, arg_v);
    }

    _PyMethodJit_BeLinkCalleeFrame(
        &pbe, ptstate, pframe, child, dst_slot, &m->words[w + wlen]);
    _PyMethodJit_BePublishIp(&pbe);
    MJBlock *pb = be_block(&pbe);
    _PyMethodJit_InitExitDispatch(pb, child, _PyJIT_NO_REF, 1);
    return m->failed ? -1 : probe_bid;
}
#endif

/* Call.PolyExact: inline 1-4 way func_version PIC + inline frame push for
 * exact Python functions, falling back to call.PolyProbe -> PushPolyExact /
 * PushPolyBoundExact / Miss on cold misses or bound methods. */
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

    int32_t exact_bid = _PyMethodJit_NewBlock(m, -1, probe_cold);
    int32_t bound_bid = _PyMethodJit_NewBlock(m, -1, probe_cold);
    int32_t miss_bid = _PyMethodJit_GetMissBlock(m, w);
    if (exact_bid < 0 || bound_bid < 0 || miss_bid < 0) {
        return -1;
    }
    if (m->max_tpl_slots < 1) {
        m->max_tpl_slots = 1;
    }

    /* Entry: call.PolyProbe(tstate, frame, fn_v, &words[w], fb) */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, probe_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef tstate = _PyMethodJit_BeThread(&be);
    _PyJitRef frame = _PyMethodJit_BeFrame(&be);
    _PyJitRef fn_v = _PyMethodJit_BeLoadHome(&be, fn_slot);
    _PyJitRef site = _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->words[w]);
    _PyJitRef fb_ref = _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)fb);
    MJBlock *eb = be_block(&be);
    eb->term = MJ_TERM_CASES;
    eb->u.cases.call_op = _PyJIT_OP_call_PolyProbe;
    eb->u.cases.call_nargs = 5;
    eb->u.cases.ncases = 3;
    eb->u.cases.drain_after = 0;
    eb->u.cases.call_out_slot = _PyJIT_NO_REF;
    eb->u.cases.call_args[0] = tstate;
    eb->u.cases.call_args[1] = frame;
    eb->u.cases.call_args[2] = fn_v;
    eb->u.cases.call_args[3] = site;
    eb->u.cases.call_args[4] = fb_ref;
    eb->succ[0] = exact_bid;
    eb->succ[1] = bound_bid;
    eb->succ[2] = miss_bid;
    eb->u.cases.payload_slot[0] = 0;
    eb->u.cases.payload_slot[1] = 0;
    eb->u.cases.payload_slot[2] = -1;
    eb->u.cases.second_slot[0] = -1;
    eb->u.cases.second_slot[1] = -1;
    eb->u.cases.second_slot[2] = -1;

    /* Exact & Bound paths: take fn, call PushPolyExact / PushPolyBoundExact, enter child */
    int32_t bids[2] = {exact_bid, bound_bid};
    uint16_t push_ops[2] = {
        _PyJIT_OP_call_PushPolyExact,
        _PyJIT_OP_call_PushPolyBoundExact,
    };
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
        _PyJitRef ce = _PyMethodJit_BeLoadTpl(&be, 0, _PyJIT_REP_PTR);
        site = _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->words[w]);
        _PyJitRef pa[5] = {tstate, frame, func, site, ce};
        _PyJitIns pins = {
            .op = push_ops[k], .rep = _PyJIT_REP_PTR, .nargs = 5,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        };
        _PyJitRef child = _PyMethodJit_BeEmit(&be, &pins, pa);

        _PyMethodJit_BeLinkCalleeFrame(
            &be, tstate, frame, child, dst_slot, &m->words[w + wlen]);

        _PyMethodJit_BePublishIp(&be);
        MJBlock *b = be_block(&be);
        _PyMethodJit_InitExitDispatch(b, child, _PyJIT_NO_REF, 1);
    }
    return m->failed ? -1 : 0;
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

/* ---- Native generator enter, send, yield, and return lowerings ---- */

static int
expand_for_iter_gen(MJMethod *m, uint32_t w)
{
    _PyIRWord word = m->words[w];
    int dst_slot = (int)IR_A(word);
    int recv_slot = (int)IR_B(word);
    int cur_slot = recv_slot + 1;

    int32_t entry_bid = m->winfo[w].entry_block;
    int32_t miss_bid = _PyMethodJit_GetMissBlock(m, w);
    int32_t cont_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t err_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (miss_bid < 0 || cont_bid < 0 || err_bid < 0) {
        return -1;
    }
    if (m->max_tpl_slots < 1) {
        m->max_tpl_slots = 1;
    }

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    /* Guard 1: pair.cursor is vacant (PyValue_NULL) */
    _PyJitRef cursor = _PyMethodJit_BeLoadHome(&be, cur_slot);
    _PyJitRef vacant = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_CursorIsVacant, _PyJIT_REP_BOOL, cursor);
    if (_PyMethodJit_BeEmitGuard(&be, vacant, miss_bid) < 0) {
        return -1;
    }
    /* Guard 2: pair.receiver is exact PyGen_Type with gi_frame_state < _PyGen_CLAIM_BOUND */
    _PyJitRef recv = _PyMethodJit_BeLoadHome(&be, recv_slot);
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, recv);
    if (_PyMethodJit_BeEmitGuard(&be, is_obj, miss_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, recv);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef is_gen = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        tp, _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyGen_Type));
    if (_PyMethodJit_BeEmitGuard(&be, is_gen, miss_bid) < 0) {
        return -1;
    }
    _PyJitRef state = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Gen_frame_state, _PyJIT_REP_I64, -1);
    _PyJitRef claimable = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Lt, _PyJIT_REP_BOOL,
        state, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, (int64_t)_PyGen_CLAIM_BOUND));
    if (_PyMethodJit_BeEmitGuard(&be, claimable, miss_bid) < 0) {
        return -1;
    }

    _PyMethodJit_BePublishIp(&be);
    MJBlock *eb = be_block(&be);
    eb->term = MJ_TERM_CASES;
    eb->u.cases.call_op = _PyJIT_OP_frame_EnterForGenerator;
    eb->u.cases.call_nargs = 3;
    eb->u.cases.call_args[0] = _PyMethodJit_BeThread(&be);
    eb->u.cases.call_args[1] = _PyMethodJit_BeFrame(&be);
    eb->u.cases.call_args[2] = recv;
    eb->u.cases.ncases = 2;
    eb->u.cases.drain_after = 0;
    eb->u.cases.call_out_slot = _PyJIT_NO_REF;
    eb->succ[0] = cont_bid;
    eb->u.cases.payload_slot[0] = 0;
    eb->u.cases.second_slot[0] = -1;
    eb->succ[1] = err_bid;
    eb->u.cases.payload_slot[1] = -1;
    eb->u.cases.second_slot[1] = -1;

    MJBlock *erb = &m->blocks[err_bid];
    erb->term = MJ_TERM_EXIT_RAISE;
    erb->u.exit_raise.word = w;
    erb->u.exit_raise.entry = ROP_POINT_ForIter_Failed;
    erb->u.exit_raise.use_frame_ip = 0;

    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, cont_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef child = _PyMethodJit_BeLoadTpl(&cbe, 0, _PyJIT_REP_PTR);
    _PyJitRef frame = _PyMethodJit_BeFrame(&cbe);
    _PyJitRef tstate = _PyMethodJit_BeThread(&cbe);
    _PyMethodJit_BeLinkCalleeFrame(
        &cbe, tstate, frame, child, dst_slot, &m->words[w + 1]);
    MJBlock *cb = be_block(&cbe);
    _PyMethodJit_InitExitDispatch(cb, child, _PyJIT_NO_REF, 0);
    return m->failed ? -1 : 0;
}

static int
expand_send_gen(MJMethod *m, uint32_t w)
{
    _PyIRWord word = m->words[w];
    int recv_slot = (int)IR_B(word);
    int val_slot = recv_slot + 2;

    int32_t entry_bid = m->winfo[w].entry_block;
    int32_t miss_bid = _PyMethodJit_GetMissBlock(m, w);
    int32_t cont_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t err_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (miss_bid < 0 || cont_bid < 0 || err_bid < 0) {
        return -1;
    }
    if (m->max_tpl_slots < 1) {
        m->max_tpl_slots = 1;
    }

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef recv = _PyMethodJit_BeLoadHome(&be, recv_slot);
    _PyJitRef sent = _PyMethodJit_BeLoadHome(&be, val_slot);
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, recv);
    if (_PyMethodJit_BeEmitGuard(&be, is_obj, miss_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, recv);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef is_gen = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        tp, _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyGen_Type));
    _PyJitRef is_coro = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        tp, _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyCoro_Type));
    _PyJitRef is_gc = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, is_gen, is_coro);
    if (_PyMethodJit_BeEmitGuard(&be, is_gc, miss_bid) < 0) {
        return -1;
    }
    _PyJitRef state = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Gen_frame_state, _PyJIT_REP_I64, -1);
    _PyJitRef claimable = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Lt, _PyJIT_REP_BOOL,
        state, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, (int64_t)_PyGen_CLAIM_BOUND));
    if (_PyMethodJit_BeEmitGuard(&be, claimable, miss_bid) < 0) {
        return -1;
    }
    /* Guard: !(state == FRAME_CREATED && sent != None).
     * PyFrameState values are in [0..FRAME_CLEARED] with FRAME_CREATED == 0,
     * so state > 0 is exact for state != FRAME_CREATED. */
    static_assert(FRAME_CREATED == 0, "Send.Gen start guard expects FRAME_CREATED == 0");
    _PyJitRef not_created = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Lt, _PyJIT_REP_BOOL,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0), state);
    _PyJitRef is_none = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        sent, _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_None)));
    _PyJitRef ok_start = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, not_created, is_none);
    if (_PyMethodJit_BeEmitGuard(&be, ok_start, miss_bid) < 0) {
        return -1;
    }

    /* Take send.value (always a temp home) and publish IP before entering */
    _PyMethodJit_BeStoreHome(&be, val_slot, _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0));
    _PyMethodJit_BePublishIp(&be);

    MJBlock *eb = be_block(&be);
    eb->term = MJ_TERM_CASES;
    eb->u.cases.call_op = _PyJIT_OP_frame_EnterGenerator;
    eb->u.cases.call_nargs = 4;
    eb->u.cases.call_args[0] = _PyMethodJit_BeThread(&be);
    eb->u.cases.call_args[1] = _PyMethodJit_BeFrame(&be);
    eb->u.cases.call_args[2] = recv;
    eb->u.cases.call_args[3] = sent;
    eb->u.cases.ncases = 2;
    eb->u.cases.drain_after = 0;
    eb->u.cases.call_out_slot = _PyJIT_NO_REF;
    eb->succ[0] = cont_bid;
    eb->u.cases.payload_slot[0] = 0;
    eb->u.cases.second_slot[0] = -1;
    eb->succ[1] = err_bid;
    eb->u.cases.payload_slot[1] = -1;
    eb->u.cases.second_slot[1] = -1;

    MJBlock *erb = &m->blocks[err_bid];
    erb->term = MJ_TERM_EXIT_RAISE;
    erb->u.exit_raise.word = w;
    erb->u.exit_raise.entry = ROP_POINT_Send_Closed;
    erb->u.exit_raise.use_frame_ip = 0;

    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, cont_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef child = _PyMethodJit_BeLoadTpl(&cbe, 0, _PyJIT_REP_PTR);
    _PyJitRef frame = _PyMethodJit_BeFrame(&cbe);
    _PyJitRef tstate = _PyMethodJit_BeThread(&cbe);
    _PyMethodJit_BeLinkCalleeFrame(
        &cbe, tstate, frame, child, val_slot, &m->words[w + 1]);
    MJBlock *cb = be_block(&cbe);
    _PyMethodJit_InitExitDispatch(cb, child, _PyJIT_NO_REF, 0);
    return m->failed ? -1 : 0;
}

#if !defined(Py_GIL_DISABLED) && !defined(Py_TRACE_REFS) && !defined(WITH_DTRACE)
static _PyJitRef
gen_from_frame(MJBlockEmit *be, _PyJitRef frame)
{
    return _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Sub, _PyJIT_REP_PTR,
        frame, _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                    (int64_t)offsetof(PyGenObject, gi_iframe)));
}

static void
gen_emit_dec_reftotal(MJBlockEmit *be, _PyJitRef tstate)
{
#ifdef Py_REF_DEBUG
    _PyJitRef interp = _PyMethodJit_BeLoadFieldCached(
        be, tstate, _PyJIT_FIELD_Thread_interp, _PyJIT_REP_PTR, -1);
    int64_t off = (int64_t)offsetof(PyInterpreterState, object_state.reftotal);
    _PyJitRef tot = _PyMethodJit_BeLoadAtOff(be, interp, off, _PyJIT_REP_I64);
    _PyJitRef next = be_arith_i64(be, _PyJIT_OP_arith_Sub, tot,
                                  _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreAtOff(be, interp, off, next);
#else
    (void)be;
    (void)tstate;
#endif
}

/* Check (int32_t)ob_refcnt > 1 (also rejects immortal >= 0x80000000 via
 * unsigned range check (uint64_t)(rc - 2) < 0x7FFFFFFE), bail to fail_bid if
 * false, otherwise decrement ob_refcnt (and reftotal under Py_REF_DEBUG). */
static int
gen_emit_dec_refcnt_if_gt1_imm(MJBlockEmit *be, _PyJitRef obj_ptr,
                               int32_t immortal_bid, int32_t fail_bid)
{
    static_assert(sizeof(((PyObject *)0)->ob_refcnt) == 4,
                  "gen IR lowering assumes 4-byte ob_refcnt");
    static_assert(_Py_IMMORTAL_MINIMUM_REFCNT == (1ULL << 31),
                  "gen immortal refcnt check assumes bit 31");
    int64_t rc_off = (int64_t)offsetof(PyObject, ob_refcnt);
    _PyJitRef rc = _PyMethodJit_BeLoadU32At(be, obj_ptr, rc_off);
    if (immortal_bid >= 0) {
        _PyJitRef imm_bit = be_arith_i64(
            be, _PyJIT_OP_arith_And, rc,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                 (int64_t)_Py_IMMORTAL_MINIMUM_REFCNT));
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, imm_bit,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                         immortal_bid) < 0)
        {
            return -1;
        }
    }
    _PyJitRef rc_m2 = be_arith_i64(
        be, _PyJIT_OP_arith_Sub, rc, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 2));
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, rc_m2,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)0x7FFFFFFEu),
                     fail_bid) < 0) {
        return -1;
    }
    _PyJitRef rc_m1 = be_arith_i64(
        be, _PyJIT_OP_arith_Sub, rc, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreU32At(be, obj_ptr, rc_off, rc_m1);
    gen_emit_dec_reftotal(be, _PyMethodJit_BeThread(be));
    return 0;
}

static int
gen_emit_dec_refcnt_if_gt1(MJBlockEmit *be, _PyJitRef obj_ptr, int32_t fail_bid)
{
    return gen_emit_dec_refcnt_if_gt1_imm(be, obj_ptr, -1, fail_bid);
}

/* Return BOOL: PyValue_RefcountOnObject(v) == (v != 0 && (v & Py_OWNED_MASK) == 0). */
static _PyJitRef
gen_emit_is_counted_word(MJBlockEmit *be, _PyJitRef v)
{
    _PyJitRef nz = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, v);
    _PyJitRef mask_w = _PyMethodJit_BeConst(
        be, _PyJIT_REP_WORD, (int64_t)(uint64_t)Py_OWNED_MASK);
    _PyJitRef tagged = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_WORD, v, mask_w);
    _PyJitRef untagged = be_cmp_bool(
        be, _PyJIT_OP_arith_Eq, tagged,
        _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
    return be_cmp_bool(be, _PyJIT_OP_arith_And, nz, untagged);
}

static _PyJitRef
gen_extract_ir_field(MJBlockEmit *be, _PyJitRef sw, int shift)
{
    return be_arith_i64(
        be, _PyJIT_OP_arith_And,
        be_arith_i64(be, _PyJIT_OP_arith_Shr, sw,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)shift)),
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)IR_FIELD_MAX));
}

static void
gen_emit_restore_exc_and_unlink_ref(MJBlockEmit *be, _PyJitRef tstate,
                                    _PyJitRef frame, _PyJitRef gen,
                                    _PyJitRef new_current_frame,
                                    _PyJitRef new_state)
{
    int64_t exc_prev_off = (int64_t)offsetof(PyGenObject, gi_exc_state.previous_item);
    _PyJitRef prev_exc = _PyMethodJit_BeLoadAtOff(be, gen, exc_prev_off, _PyJIT_REP_PTR);
    _PyMethodJit_BeStoreAtOff(
        be, tstate, (int64_t)offsetof(PyThreadState, exc_info), prev_exc);
    _PyMethodJit_BeStoreAtOff(
        be, gen, exc_prev_off, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
    _PyMethodJit_BeInitField(
        be, tstate, _PyJIT_FIELD_Thread_current_frame, -1, new_current_frame);
    _PyMethodJit_BeInitField(
        be, frame, _PyJIT_FIELD_Frame_previous, -1,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
    _PyMethodJit_BeInitField(
        be, gen, _PyJIT_FIELD_Gen_frame_state, -1, new_state);
}

static void
gen_emit_restore_exc_and_unlink(MJBlockEmit *be, _PyJitRef tstate,
                                _PyJitRef frame, _PyJitRef gen,
                                _PyJitRef new_current_frame,
                                int64_t new_state)
{
    gen_emit_restore_exc_and_unlink_ref(
        be, tstate, frame, gen, new_current_frame,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, new_state));
}

static void
gen_emit_suspend_header_dyn(MJBlockEmit *be, _PyJitRef tstate, _PyJitRef frame,
                            _PyJitRef next_pc, _PyJitRef resume_slot,
                            _PyJitRef state, _PyJitRef new_current_frame)
{
    _PyJitRef gen = gen_from_frame(be, frame);
    _PyMethodJit_BeInitField(be, frame, _PyJIT_FIELD_Frame_instr_ptr, -1, next_pc);
    _PyMethodJit_BeInitField(be, frame, _PyJIT_FIELD_Frame_return_slot, -1, resume_slot);
    gen_emit_restore_exc_and_unlink_ref(
        be, tstate, frame, gen, new_current_frame, state);
}

static void
gen_emit_suspend_header(MJBlockEmit *be, _PyJitRef tstate, _PyJitRef frame,
                        const _PyIRWord *next_pc, uint16_t resume_slot,
                        uint16_t state, _PyJitRef new_current_frame)
{
    _PyJitRef gen = gen_from_frame(be, frame);
    _PyMethodJit_BeInitField(
        be, frame, _PyJIT_FIELD_Frame_instr_ptr, -1,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)next_pc));
    _PyMethodJit_BeInitField(
        be, frame, _PyJIT_FIELD_Frame_return_slot, -1,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)resume_slot));
    gen_emit_restore_exc_and_unlink(
        be, tstate, frame, gen, new_current_frame, (int64_t)(int8_t)state);
}

static void
gen_terminate_direct_creturn(MJBlock *b, uint32_t w, _PyJitRef val)
{
    b->term = MJ_TERM_GEN_SUSPEND;
    b->u.gen_suspend.word = w;
    b->u.gen_suspend.value = val;
    b->u.gen_suspend.resume_slot = 0;
    b->u.gen_suspend.state = MJ_GEN_DIRECT_CRETURN;
}

static void
gen_emit_yield_py_commit(MJBlockEmit *be, _PyJitRef tstate, _PyJitRef frame,
                         _PyJitRef consumer, _PyJitRef rslot, _PyJitRef val,
                         const _PyIRWord *next_pc, uint16_t resume_slot,
                         uint16_t state)
{
    _PyMethodJit_BeInitFieldIndexed(
        be, consumer, rslot, _PyJIT_FIELD_Frame_slots, val);
    gen_emit_suspend_header(be, tstate, frame, next_pc,
                            resume_slot, state, consumer);
    _PyJitRef ret_pc = _PyMethodJit_BeLoadFieldCached(
        be, consumer, _PyJIT_FIELD_Frame_return_pc, _PyJIT_REP_PTR, -1);
    MJBlock *b = be_block(be);
    _PyMethodJit_InitExitDispatch(b, consumer, ret_pc, 0);
}

static int
gen_emit_yield_py_shared(MJMethod *m, uint32_t w, uint16_t resume_slot,
                         uint16_t state, int32_t py_cold_bid, int32_t dec_bid,
                         int32_t commit_bid, int32_t cold_bid)
{
    /* Cold Python-consumer path (non-pinned or non-YieldFrom generator
     * consumer): check old consumer slot and either decref in dec_bid or
     * commit directly in commit_bid. */
    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, py_cold_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef p_fr = _PyMethodJit_BeFrame(&pbe);
    _PyJitRef p_cons = _PyMethodJit_BeLoadFieldCached(
        &pbe, p_fr, _PyJIT_FIELD_Frame_previous, _PyJIT_REP_PTR, -1);
    _PyJitRef p_rslot = _PyMethodJit_BeLoadFieldCached(
        &pbe, p_cons, _PyJIT_FIELD_Frame_return_slot, _PyJIT_REP_I64, -1);
    _PyJitRef old_v = _PyMethodJit_BeLoadFieldIndexed(
        &pbe, p_cons, p_rslot, _PyJIT_FIELD_Frame_slots, _PyJIT_REP_WORD);
    _PyJitRef is_cnt = gen_emit_is_counted_word(&pbe, old_v);
    if (be_guard_cmp(&pbe, _PyJIT_OP_arith_Eq, is_cnt,
                     _PyMethodJit_BeConst(&pbe, _PyJIT_REP_BOOL, 0),
                     dec_bid) < 0) {
        return -1;
    }
    be_block(&pbe)->term = MJ_TERM_JUMP;
    be_block(&pbe)->succ[0] = commit_bid;

    /* Hot small decref-old-slot path shared by entry_bid and py_cold_bid. */
    MJBlockEmit dbe;
    _PyMethodJit_BeInit(&dbe, m, dec_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef d_fr = _PyMethodJit_BeFrame(&dbe);
    _PyJitRef d_cons = _PyMethodJit_BeLoadFieldCached(
        &dbe, d_fr, _PyJIT_FIELD_Frame_previous, _PyJIT_REP_PTR, -1);
    _PyJitRef d_rslot = _PyMethodJit_BeLoadFieldCached(
        &dbe, d_cons, _PyJIT_FIELD_Frame_return_slot, _PyJIT_REP_I64, -1);
    _PyJitRef old_d = _PyMethodJit_BeLoadFieldIndexed(
        &dbe, d_cons, d_rslot, _PyJIT_FIELD_Frame_slots, _PyJIT_REP_WORD);
    _PyJitRef old_obj = _PyMethodJit_BeEmitUnary(
        &dbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, old_d);
    if (gen_emit_dec_refcnt_if_gt1(&dbe, old_obj, cold_bid) < 0) {
        return -1;
    }
    be_block(&dbe)->term = MJ_TERM_JUMP;
    be_block(&dbe)->succ[0] = commit_bid;

    /* Shared hot commit + dispatch block for entry_bid, dec_bid, and py_cold_bid. */
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, commit_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef c_ts = _PyMethodJit_BeThread(&cbe);
    _PyJitRef c_fr = _PyMethodJit_BeFrame(&cbe);
    _PyJitRef c_cons = _PyMethodJit_BeLoadFieldCached(
        &cbe, c_fr, _PyJIT_FIELD_Frame_previous, _PyJIT_REP_PTR, -1);
    _PyJitRef c_rslot = _PyMethodJit_BeLoadFieldCached(
        &cbe, c_cons, _PyJIT_FIELD_Frame_return_slot, _PyJIT_REP_I64, -1);
    _PyJitRef c_val = _PyMethodJit_BeLoadTpl(&cbe, 0, _PyJIT_REP_WORD);
    gen_emit_yield_py_commit(&cbe, c_ts, c_fr, c_cons, c_rslot, c_val,
                             &m->words[w + 1], resume_slot, state);
    return 0;
}

static int
gen_emit_yield_nonthread(MJMethod *m, uint32_t w, uint16_t resume_slot,
                         uint16_t state, int is_coro, int32_t not_thread_bid,
                         int32_t py_cold_bid, int32_t cold_bid)
{
    static_assert(sizeof(((_PyThreadStateImpl *)0)->generator_return_kind) == 4,
                  "gen_yield assumes 4-byte generator_return_kind");
    static_assert(_PyCode_OBSERVED_MARK == ((uintptr_t)1 << 63),
                  "gen_yield assumes OBSERVED_MARK is bit 63");

    /* Keep direct C-consumer yield (FRAME_OWNED_BY_INTERPRETER) hot for
     * coroutines (driven by _asyncio.Task._step() via C coro.send()), while
     * keeping it in .cold for sync generators. */
    int32_t interp_bid = _PyMethodJit_NewBlock(m, -1, is_coro ? 0 : 1);
    int32_t nonpinned_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (interp_bid < 0 || nonpinned_bid < 0) {
        return -1;
    }

    /* Hot single-block pinned-chain C drain (depth-1 yield from under
     * _PyGen_DrainToList); INTERPRETER and non-pinned paths branch to .cold. */
    MJBlockEmit nbe;
    _PyMethodJit_BeInit(&nbe, m, not_thread_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef ts = _PyMethodJit_BeThread(&nbe);
    _PyJitRef fr = _PyMethodJit_BeFrame(&nbe);
    _PyJitRef cons = _PyMethodJit_BeLoadFieldCached(
        &nbe, fr, _PyJIT_FIELD_Frame_previous, _PyJIT_REP_PTR, -1);
    _PyJitRef own = _PyMethodJit_BeLoadFieldCached(
        &nbe, cons, _PyJIT_FIELD_Frame_owner, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&nbe, _PyJIT_OP_arith_Ne, own,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64,
                                          (int64_t)FRAME_OWNED_BY_INTERPRETER),
                     interp_bid) < 0 ||
        be_guard_cmp(&nbe, _PyJIT_OP_arith_Eq, own,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64,
                                          (int64_t)FRAME_OWNED_BY_GENERATOR),
                     cold_bid) < 0) {
        return -1;
    }
    _PyJitRef cgen = gen_from_frame(&nbe, cons);
    _PyJitRef pinned = _PyMethodJit_BeLoadU8At(
        &nbe, cgen, (int64_t)_PyGen_DRAIN_PINNED_OFFSET);
    if (be_guard_cmp(&nbe, _PyJIT_OP_arith_Ne, pinned,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64, 0),
                     nonpinned_bid) < 0) {
        return -1;
    }
    _PyJitRef entry = _PyMethodJit_BeLoadFieldCached(
        &nbe, cons, _PyJIT_FIELD_Frame_previous, _PyJIT_REP_PTR, -1);
    _PyJitRef eown = _PyMethodJit_BeLoadFieldCached(
        &nbe, entry, _PyJIT_FIELD_Frame_owner, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&nbe, _PyJIT_OP_arith_Eq, eown,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64,
                                          (int64_t)FRAME_OWNED_BY_INTERPRETER),
                     cold_bid) < 0) {
        return -1;
    }
    _PyJitRef rpc = _PyMethodJit_BeLoadFieldCached(
        &nbe, cons, _PyJIT_FIELD_Frame_return_pc, _PyJIT_REP_PTR, -1);
    _PyJitRef rw = _PyMethodJit_BeLoadAtOff(&nbe, rpc, 0, _PyJIT_REP_I64);
    _PyJitRef h = be_arith_i64(
        &nbe, _PyJIT_OP_arith_And, rw,
        _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64, (int64_t)IR_HANDLER_MASK));
    if (be_guard_cmp(&nbe, _PyJIT_OP_arith_Eq, h,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64,
                                          (int64_t)ROP_HANDLER_YieldFrom_Delegated),
                     py_cold_bid) < 0) {
        return -1;
    }
    _PyJitRef code = _PyMethodJit_BeLoadFieldCached(
        &nbe, cons, _PyJIT_FIELD_Frame_executable, _PyJIT_REP_PTR, -1);
    _PyJitRef iv = _PyMethodJit_BeLoadAtOff(
        &nbe, code, (int64_t)offsetof(PyCodeObject, _co_instrumentation_version),
        _PyJIT_REP_I64);
    if (be_guard_cmp(&nbe, _PyJIT_OP_arith_Le,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64, 0),
                     iv, cold_bid) < 0) {
        return -1;
    }
#ifdef Py_DEBUG
    _PyJitRef fl = _PyMethodJit_BeLoadFieldCached(
        &nbe, cons, _PyJIT_FIELD_Frame_flags, _PyJIT_REP_I64, -1);
    _PyJitRef ll = be_arith_i64(
        &nbe, _PyJIT_OP_arith_And, fl,
        _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64, (int64_t)_PyFRAME_F_LLTRACE));
    if (be_guard_cmp(&nbe, _PyJIT_OP_arith_Eq, ll,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64, 0),
                     cold_bid) < 0) {
        return -1;
    }
#endif
    gen_emit_suspend_header(&nbe, ts, fr, &m->words[w + 1],
                            resume_slot, state, cons);
    /* Publish pinned suspended leaf in unused entry.frame.slots[0]. */
    _PyMethodJit_BeStoreAtOff(
        &nbe, entry, (int64_t)offsetof(_PyInterpreterFrame, slots), fr);
    _PyMethodJit_BeStoreU32At(
        &nbe, ts, (int64_t)offsetof(_PyThreadStateImpl, generator_return_kind),
        _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64, (int64_t)GENERATOR_YIELD));
    _PyJitRef val = _PyMethodJit_BeLoadTpl(&nbe, 0, _PyJIT_REP_WORD);
    gen_terminate_direct_creturn(be_block(&nbe), w, val);

    /* Cold direct C consumer (FRAME_OWNED_BY_INTERPRETER). */
    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, interp_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef i_ts = _PyMethodJit_BeThread(&ibe);
    _PyJitRef i_fr = _PyMethodJit_BeFrame(&ibe);
    _PyJitRef i_val = _PyMethodJit_BeLoadTpl(&ibe, 0, _PyJIT_REP_WORD);
    _PyJitRef i_cons = _PyMethodJit_BeLoadFieldCached(
        &ibe, i_fr, _PyJIT_FIELD_Frame_previous, _PyJIT_REP_PTR, -1);
    _PyJitRef i_prev = _PyMethodJit_BeLoadFieldCached(
        &ibe, i_cons, _PyJIT_FIELD_Frame_previous, _PyJIT_REP_PTR, -1);
    gen_emit_suspend_header(&ibe, i_ts, i_fr, &m->words[w + 1],
                            resume_slot, state, i_prev);
    _PyMethodJit_BeStoreU32At(
        &ibe, i_ts, (int64_t)offsetof(_PyThreadStateImpl, generator_return_kind),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)GENERATOR_YIELD));
    gen_terminate_direct_creturn(be_block(&ibe), w, i_val);

    /* Cold non-pinned generator consumer: YieldFrom.Delegated bails to cold,
     * otherwise (e.g. `for x in sub():`) uses Python consumer path. */
    MJBlockEmit npbe;
    _PyMethodJit_BeInit(&npbe, m, nonpinned_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef np_cons = _PyMethodJit_BeLoadFieldCached(
        &npbe, _PyMethodJit_BeFrame(&npbe), _PyJIT_FIELD_Frame_previous,
        _PyJIT_REP_PTR, -1);
    _PyJitRef np_rpc = _PyMethodJit_BeLoadFieldCached(
        &npbe, np_cons, _PyJIT_FIELD_Frame_return_pc, _PyJIT_REP_PTR, -1);
    _PyJitRef np_rw = _PyMethodJit_BeLoadAtOff(&npbe, np_rpc, 0, _PyJIT_REP_I64);
    _PyJitRef np_h = be_arith_i64(
        &npbe, _PyJIT_OP_arith_And, np_rw,
        _PyMethodJit_BeConst(&npbe, _PyJIT_REP_I64, (int64_t)IR_HANDLER_MASK));
    if (be_guard_cmp(&npbe, _PyJIT_OP_arith_Ne, np_h,
                     _PyMethodJit_BeConst(&npbe, _PyJIT_REP_I64,
                                          (int64_t)ROP_HANDLER_YieldFrom_Delegated),
                     cold_bid) < 0) {
        return -1;
    }
    be_block(&npbe)->term = MJ_TERM_JUMP;
    be_block(&npbe)->succ[0] = py_cold_bid;
    return 0;
}

typedef struct {
    uint32_t w0;
    uint16_t first_rslot;
    uint16_t first_state;
    uint16_t rslot_tpl;
    uint16_t state_tpl;
    int all_same_rslot;
    int all_same_state;
    int is_coro;
    int32_t dispatch_bid;
    int32_t dec_bid;
    int32_t commit_bid;
    int32_t not_thread_bid;
    int32_t interp_bid;
    int32_t py_cold_bid;
    int32_t nonpinned_bid;
    int32_t cold_dispatch_bid;
} MJSharedYieldCtx;

static _PyJitRef
gen_shared_yield_is_nonnone_counted(MJBlockEmit *be, _PyJitRef v)
{
    _PyJitRef counted = gen_emit_is_counted_word(be, v);
    _PyJitRef not_none = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_NotNone, _PyJIT_REP_BOOL, v);
    return be_cmp_bool(be, _PyJIT_OP_arith_And, counted, not_none);
}

static _PyJitRef
gen_shared_yield_load_rslot(MJBlockEmit *be, const MJSharedYieldCtx *ctx)
{
    if (ctx->all_same_rslot) {
        return _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)ctx->first_rslot);
    }
    return _PyMethodJit_BeLoadTpl(be, ctx->rslot_tpl, _PyJIT_REP_I64);
}

static _PyJitRef
gen_shared_yield_load_state(MJBlockEmit *be, const MJSharedYieldCtx *ctx)
{
    if (ctx->all_same_state) {
        return _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                    (int64_t)(int8_t)ctx->first_state);
    }
    return _PyMethodJit_BeLoadTpl(be, ctx->state_tpl, _PyJIT_REP_I64);
}

static int
gen_emit_shared_yield_sites(MJMethod *m, const MJSharedYieldCtx *ctx,
                            const uint32_t *ywords, uint32_t count,
                            int32_t *leaf_cold)
{
    for (uint32_t i = 0; i < count; i++) {
        uint32_t w = ywords[i];
        _PyIRWord word = m->words[w];
        int val_slot = (int)IR_A(word);
        int val_local = (word & IR_F_LOCAL_A) != 0;
        uint16_t resume_slot = (uint16_t)IR_B(word);
        uint16_t state = (m->winfo[w].handler == ROP_HANDLER_YieldFrom_Delegated)
            ? (uint16_t)FRAME_SUSPENDED_YIELD_FROM
            : (uint16_t)FRAME_SUSPENDED;

        MJBlockEmit ebe;
        _PyMethodJit_BeInit(&ebe, m, m->winfo[w].entry_block, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef v = _PyMethodJit_BeLoadHome(&ebe, val_slot);
        if (val_local) {
            v = _PyMethodJit_BeDup(&ebe, v);
        }
        else {
            _PyMethodJit_BeStoreHome(&ebe, val_slot,
                                     _PyMethodJit_BeConst(&ebe, _PyJIT_REP_WORD, 0));
        }
        _PyMethodJit_BePublishIp(&ebe);
        _PyMethodJit_BeStoreTpl(&ebe, 0, v);
        _PyMethodJit_BeStoreTpl(
            &ebe, 1, _PyMethodJit_BeConst(&ebe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&m->words[w + 1]));
        if (!ctx->all_same_rslot) {
            _PyMethodJit_BeStoreTpl(
                &ebe, ctx->rslot_tpl,
                _PyMethodJit_BeConst(&ebe, _PyJIT_REP_I64, (int64_t)resume_slot));
        }
        if (!ctx->all_same_state) {
            _PyMethodJit_BeStoreTpl(
                &ebe, ctx->state_tpl,
                _PyMethodJit_BeConst(&ebe, _PyJIT_REP_I64, (int64_t)(int8_t)state));
        }
        be_block(&ebe)->term = MJ_TERM_JUMP;
        be_block(&ebe)->succ[0] = ctx->dispatch_bid;

        leaf_cold[i] = _PyMethodJit_NewBlock(m, -1, 1);
        if (leaf_cold[i] < 0) {
            return -1;
        }
        MJBlockEmit lbe;
        _PyMethodJit_BeInit(&lbe, m, leaf_cold[i], w, MJ_FRAME_IP_PUBLISHED, NULL);
        _PyJitRef cv = _PyMethodJit_BeLoadTpl(&lbe, 0, _PyJIT_REP_WORD);
        MJBlock *lb = be_block(&lbe);
        lb->term = MJ_TERM_GEN_SUSPEND;
        lb->u.gen_suspend.word = w;
        lb->u.gen_suspend.value = cv;
        lb->u.gen_suspend.resume_slot = resume_slot;
        lb->u.gen_suspend.state = state;
    }
    return 0;
}

static int
gen_emit_shared_yield_py_blocks(MJMethod *m, const MJSharedYieldCtx *ctx)
{
    uint32_t w0 = ctx->w0;

    /* Shared hot dispatch: profile check, FRAME_OWNED_BY_THREAD, old-slot check. */
    MJBlockEmit dbe;
    _PyMethodJit_BeInit(&dbe, m, ctx->dispatch_bid, w0, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef d_ts = _PyMethodJit_BeThread(&dbe);
    _PyJitRef d_fr = _PyMethodJit_BeFrame(&dbe);
    _PyJitRef last_prof = _PyMethodJit_BeLoadAtOff(
        &dbe, d_ts, (int64_t)offsetof(PyThreadState, last_profiled_frame),
        _PyJIT_REP_PTR);
    if (be_guard_cmp(&dbe, _PyJIT_OP_arith_Ne, last_prof, d_fr,
                     ctx->cold_dispatch_bid) < 0)
    {
        return -1;
    }
    _PyJitRef d_cons = _PyMethodJit_BeLoadFieldCached(
        &dbe, d_fr, _PyJIT_FIELD_Frame_previous, _PyJIT_REP_PTR, -1);
    _PyJitRef d_own = _PyMethodJit_BeLoadFieldCached(
        &dbe, d_cons, _PyJIT_FIELD_Frame_owner, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&dbe, _PyJIT_OP_arith_Eq, d_own,
                     _PyMethodJit_BeConst(&dbe, _PyJIT_REP_I64,
                                          (int64_t)FRAME_OWNED_BY_THREAD),
                     ctx->not_thread_bid) < 0)
    {
        return -1;
    }
    _PyJitRef d_rslot = _PyMethodJit_BeLoadFieldCached(
        &dbe, d_cons, _PyJIT_FIELD_Frame_return_slot, _PyJIT_REP_I64, -1);
    _PyJitRef d_old = _PyMethodJit_BeLoadFieldIndexed(
        &dbe, d_cons, d_rslot, _PyJIT_FIELD_Frame_slots, _PyJIT_REP_WORD);
    _PyJitRef d_cnt = gen_shared_yield_is_nonnone_counted(&dbe, d_old);
    if (be_guard_cmp(&dbe, _PyJIT_OP_arith_Eq, d_cnt,
                     _PyMethodJit_BeConst(&dbe, _PyJIT_REP_BOOL, 0),
                     ctx->dec_bid) < 0)
    {
        return -1;
    }
    be_block(&dbe)->term = MJ_TERM_JUMP;
    be_block(&dbe)->succ[0] = ctx->commit_bid;

    /* Cold Python-consumer path. */
    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, ctx->py_cold_bid, w0, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef p_fr = _PyMethodJit_BeFrame(&pbe);
    _PyJitRef p_cons = _PyMethodJit_BeLoadFieldCached(
        &pbe, p_fr, _PyJIT_FIELD_Frame_previous, _PyJIT_REP_PTR, -1);
    _PyJitRef p_rslot = _PyMethodJit_BeLoadFieldCached(
        &pbe, p_cons, _PyJIT_FIELD_Frame_return_slot, _PyJIT_REP_I64, -1);
    _PyJitRef p_old = _PyMethodJit_BeLoadFieldIndexed(
        &pbe, p_cons, p_rslot, _PyJIT_FIELD_Frame_slots, _PyJIT_REP_WORD);
    _PyJitRef p_cnt = gen_shared_yield_is_nonnone_counted(&pbe, p_old);
    if (be_guard_cmp(&pbe, _PyJIT_OP_arith_Eq, p_cnt,
                     _PyMethodJit_BeConst(&pbe, _PyJIT_REP_BOOL, 0),
                     ctx->dec_bid) < 0)
    {
        return -1;
    }
    be_block(&pbe)->term = MJ_TERM_JUMP;
    be_block(&pbe)->succ[0] = ctx->commit_bid;

    /* Hot decref-old-slot path shared by dispatch_bid and py_cold_bid. */
    MJBlockEmit dec_be;
    _PyMethodJit_BeInit(&dec_be, m, ctx->dec_bid, w0, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef dec_fr = _PyMethodJit_BeFrame(&dec_be);
    _PyJitRef dec_cons = _PyMethodJit_BeLoadFieldCached(
        &dec_be, dec_fr, _PyJIT_FIELD_Frame_previous, _PyJIT_REP_PTR, -1);
    _PyJitRef dec_rslot = _PyMethodJit_BeLoadFieldCached(
        &dec_be, dec_cons, _PyJIT_FIELD_Frame_return_slot, _PyJIT_REP_I64, -1);
    _PyJitRef dec_old = _PyMethodJit_BeLoadFieldIndexed(
        &dec_be, dec_cons, dec_rslot, _PyJIT_FIELD_Frame_slots, _PyJIT_REP_WORD);
    _PyJitRef dec_obj = _PyMethodJit_BeEmitUnary(
        &dec_be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, dec_old);
    if (gen_emit_dec_refcnt_if_gt1_imm(&dec_be, dec_obj, ctx->commit_bid,
                                       ctx->cold_dispatch_bid) < 0)
    {
        return -1;
    }
    be_block(&dec_be)->term = MJ_TERM_JUMP;
    be_block(&dec_be)->succ[0] = ctx->commit_bid;

    /* Shared hot commit + dispatch block. */
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, ctx->commit_bid, w0, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef c_ts = _PyMethodJit_BeThread(&cbe);
    _PyJitRef c_fr = _PyMethodJit_BeFrame(&cbe);
    _PyJitRef c_cons = _PyMethodJit_BeLoadFieldCached(
        &cbe, c_fr, _PyJIT_FIELD_Frame_previous, _PyJIT_REP_PTR, -1);
    _PyJitRef c_rslot = _PyMethodJit_BeLoadFieldCached(
        &cbe, c_cons, _PyJIT_FIELD_Frame_return_slot, _PyJIT_REP_I64, -1);
    _PyJitRef c_val = _PyMethodJit_BeLoadTpl(&cbe, 0, _PyJIT_REP_WORD);
    _PyJitRef c_npc = _PyMethodJit_BeLoadTpl(&cbe, 1, _PyJIT_REP_PTR);
    _PyJitRef c_rs = gen_shared_yield_load_rslot(&cbe, ctx);
    _PyJitRef c_st = gen_shared_yield_load_state(&cbe, ctx);
    _PyMethodJit_BeInitFieldIndexed(
        &cbe, c_cons, c_rslot, _PyJIT_FIELD_Frame_slots, c_val);
    gen_emit_suspend_header_dyn(&cbe, c_ts, c_fr, c_npc, c_rs, c_st, c_cons);
    _PyJitRef c_rpc = _PyMethodJit_BeLoadFieldCached(
        &cbe, c_cons, _PyJIT_FIELD_Frame_return_pc, _PyJIT_REP_PTR, -1);
    _PyMethodJit_InitExitDispatch(be_block(&cbe), c_cons, c_rpc, 0);
    return 0;
}

static int
gen_emit_shared_yield_nonthread_blocks(MJMethod *m, const MJSharedYieldCtx *ctx)
{
    uint32_t w0 = ctx->w0;

    /* Shared non-thread path (pinned C drain; INTERPRETER and non-pinned branch out). */
    MJBlockEmit nbe;
    _PyMethodJit_BeInit(&nbe, m, ctx->not_thread_bid, w0, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef n_ts = _PyMethodJit_BeThread(&nbe);
    _PyJitRef n_fr = _PyMethodJit_BeFrame(&nbe);
    _PyJitRef n_cons = _PyMethodJit_BeLoadFieldCached(
        &nbe, n_fr, _PyJIT_FIELD_Frame_previous, _PyJIT_REP_PTR, -1);
    _PyJitRef n_own = _PyMethodJit_BeLoadFieldCached(
        &nbe, n_cons, _PyJIT_FIELD_Frame_owner, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&nbe, _PyJIT_OP_arith_Ne, n_own,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64,
                                          (int64_t)FRAME_OWNED_BY_INTERPRETER),
                     ctx->interp_bid) < 0 ||
        be_guard_cmp(&nbe, _PyJIT_OP_arith_Eq, n_own,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64,
                                          (int64_t)FRAME_OWNED_BY_GENERATOR),
                     ctx->cold_dispatch_bid) < 0)
    {
        return -1;
    }
    _PyJitRef n_cgen = gen_from_frame(&nbe, n_cons);
    _PyJitRef n_pinned = _PyMethodJit_BeLoadU8At(
        &nbe, n_cgen, (int64_t)_PyGen_DRAIN_PINNED_OFFSET);
    if (be_guard_cmp(&nbe, _PyJIT_OP_arith_Ne, n_pinned,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64, 0),
                     ctx->nonpinned_bid) < 0)
    {
        return -1;
    }
    _PyJitRef n_entry = _PyMethodJit_BeLoadFieldCached(
        &nbe, n_cons, _PyJIT_FIELD_Frame_previous, _PyJIT_REP_PTR, -1);
    _PyJitRef n_eown = _PyMethodJit_BeLoadFieldCached(
        &nbe, n_entry, _PyJIT_FIELD_Frame_owner, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&nbe, _PyJIT_OP_arith_Eq, n_eown,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64,
                                          (int64_t)FRAME_OWNED_BY_INTERPRETER),
                     ctx->cold_dispatch_bid) < 0)
    {
        return -1;
    }
    _PyJitRef n_rpc = _PyMethodJit_BeLoadFieldCached(
        &nbe, n_cons, _PyJIT_FIELD_Frame_return_pc, _PyJIT_REP_PTR, -1);
    _PyJitRef n_rw = _PyMethodJit_BeLoadAtOff(&nbe, n_rpc, 0, _PyJIT_REP_I64);
    _PyJitRef n_h = be_arith_i64(
        &nbe, _PyJIT_OP_arith_And, n_rw,
        _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64, (int64_t)IR_HANDLER_MASK));
    if (be_guard_cmp(&nbe, _PyJIT_OP_arith_Eq, n_h,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64,
                                          (int64_t)ROP_HANDLER_YieldFrom_Delegated),
                     ctx->py_cold_bid) < 0)
    {
        return -1;
    }
    _PyJitRef n_code = _PyMethodJit_BeLoadFieldCached(
        &nbe, n_cons, _PyJIT_FIELD_Frame_executable, _PyJIT_REP_PTR, -1);
    _PyJitRef n_iv = _PyMethodJit_BeLoadAtOff(
        &nbe, n_code, (int64_t)offsetof(PyCodeObject, _co_instrumentation_version),
        _PyJIT_REP_I64);
    if (be_guard_cmp(&nbe, _PyJIT_OP_arith_Le,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64, 0),
                     n_iv, ctx->cold_dispatch_bid) < 0)
    {
        return -1;
    }
#ifdef Py_DEBUG
    _PyJitRef n_fl = _PyMethodJit_BeLoadFieldCached(
        &nbe, n_cons, _PyJIT_FIELD_Frame_flags, _PyJIT_REP_I64, -1);
    _PyJitRef n_ll = be_arith_i64(
        &nbe, _PyJIT_OP_arith_And, n_fl,
        _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64, (int64_t)_PyFRAME_F_LLTRACE));
    if (be_guard_cmp(&nbe, _PyJIT_OP_arith_Eq, n_ll,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64, 0),
                     ctx->cold_dispatch_bid) < 0)
    {
        return -1;
    }
#endif
    _PyJitRef n_npc = _PyMethodJit_BeLoadTpl(&nbe, 1, _PyJIT_REP_PTR);
    _PyJitRef n_rs = gen_shared_yield_load_rslot(&nbe, ctx);
    _PyJitRef n_st = gen_shared_yield_load_state(&nbe, ctx);
    gen_emit_suspend_header_dyn(&nbe, n_ts, n_fr, n_npc, n_rs, n_st, n_cons);
    _PyMethodJit_BeStoreAtOff(
        &nbe, n_entry, (int64_t)offsetof(_PyInterpreterFrame, slots), n_fr);
    _PyMethodJit_BeStoreU32At(
        &nbe, n_ts, (int64_t)offsetof(_PyThreadStateImpl, generator_return_kind),
        _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64, (int64_t)GENERATOR_YIELD));
    _PyJitRef n_val = _PyMethodJit_BeLoadTpl(&nbe, 0, _PyJIT_REP_WORD);
    gen_terminate_direct_creturn(be_block(&nbe), w0, n_val);

    /* Direct C consumer (FRAME_OWNED_BY_INTERPRETER). */
    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, ctx->interp_bid, w0, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef i_ts = _PyMethodJit_BeThread(&ibe);
    _PyJitRef i_fr = _PyMethodJit_BeFrame(&ibe);
    _PyJitRef i_val = _PyMethodJit_BeLoadTpl(&ibe, 0, _PyJIT_REP_WORD);
    _PyJitRef i_npc = _PyMethodJit_BeLoadTpl(&ibe, 1, _PyJIT_REP_PTR);
    _PyJitRef i_rs = gen_shared_yield_load_rslot(&ibe, ctx);
    _PyJitRef i_st = gen_shared_yield_load_state(&ibe, ctx);
    _PyJitRef i_cons = _PyMethodJit_BeLoadFieldCached(
        &ibe, i_fr, _PyJIT_FIELD_Frame_previous, _PyJIT_REP_PTR, -1);
    _PyJitRef i_prev = _PyMethodJit_BeLoadFieldCached(
        &ibe, i_cons, _PyJIT_FIELD_Frame_previous, _PyJIT_REP_PTR, -1);
    gen_emit_suspend_header_dyn(&ibe, i_ts, i_fr, i_npc, i_rs, i_st, i_prev);
    _PyMethodJit_BeStoreU32At(
        &ibe, i_ts, (int64_t)offsetof(_PyThreadStateImpl, generator_return_kind),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)GENERATOR_YIELD));
    gen_terminate_direct_creturn(be_block(&ibe), w0, i_val);

    /* Cold non-pinned generator consumer. */
    MJBlockEmit npbe;
    _PyMethodJit_BeInit(&npbe, m, ctx->nonpinned_bid, w0, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef np_cons = _PyMethodJit_BeLoadFieldCached(
        &npbe, _PyMethodJit_BeFrame(&npbe), _PyJIT_FIELD_Frame_previous,
        _PyJIT_REP_PTR, -1);
    _PyJitRef np_rpc = _PyMethodJit_BeLoadFieldCached(
        &npbe, np_cons, _PyJIT_FIELD_Frame_return_pc, _PyJIT_REP_PTR, -1);
    _PyJitRef np_rw = _PyMethodJit_BeLoadAtOff(&npbe, np_rpc, 0, _PyJIT_REP_I64);
    _PyJitRef np_h = be_arith_i64(
        &npbe, _PyJIT_OP_arith_And, np_rw,
        _PyMethodJit_BeConst(&npbe, _PyJIT_REP_I64, (int64_t)IR_HANDLER_MASK));
    if (be_guard_cmp(&npbe, _PyJIT_OP_arith_Ne, np_h,
                     _PyMethodJit_BeConst(&npbe, _PyJIT_REP_I64,
                                          (int64_t)ROP_HANDLER_YieldFrom_Delegated),
                     ctx->cold_dispatch_bid) < 0)
    {
        return -1;
    }
    be_block(&npbe)->term = MJ_TERM_JUMP;
    be_block(&npbe)->succ[0] = ctx->py_cold_bid;
    return 0;
}

static int
gen_emit_shared_yield_cold_demux(MJMethod *m, const uint32_t *ywords,
                                 uint32_t count, int32_t cold_dispatch_bid,
                                 const int32_t *leaf_cold)
{
    int32_t cur_cold = cold_dispatch_bid;
    for (uint32_t i = 0; i + 1 < count; i++) {
        int32_t next_cold = (i + 2 < count)
            ? _PyMethodJit_NewBlock(m, -1, 1)
            : leaf_cold[count - 1];
        if (next_cold < 0) {
            return -1;
        }
        MJBlockEmit cdbe;
        _PyMethodJit_BeInit(&cdbe, m, cur_cold, ywords[i], MJ_FRAME_IP_PUBLISHED, NULL);
        _PyJitRef cd_npc = _PyMethodJit_BeLoadTpl(&cdbe, 1, _PyJIT_REP_PTR);
        _PyJitRef want_npc = _PyMethodJit_BeConst(
            &cdbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->words[ywords[i] + 1]);
        _PyJitRef eq = be_cmp_bool(&cdbe, _PyJIT_OP_arith_Eq, cd_npc, want_npc);
        MJBlock *cdb = be_block(&cdbe);
        cdb->term = MJ_TERM_BRANCH;
        cdb->u.branch.cond = eq;
        cdb->succ[0] = leaf_cold[i];
        cdb->succ[1] = next_cold;
        cur_cold = next_cold;
    }
    return 0;
}

/* Factor a group of 2..MJ_SHARED_YIELD_GROUP_MAX hot Yield/YieldFrom words
 * into per-site value/IP/metadata preparation plus one shared suspension
 * sub-CFG (tpl[0]=val, tpl[1]=next_pc, tpl[2]=resume_slot, tpl[3]=state).
 * Cold fallbacks demultiplex on tpl[1] to exact per-site MJ_TERM_GEN_SUSPEND
 * blocks so Frame.instr_ptr, resume_slot, and state stay site-exact. */
int
_PyMethodSpecial_ExpandSharedYieldGroup(MJMethod *m, const uint32_t *ywords,
                                        uint32_t count)
{
    static_assert(sizeof(((_PyThreadStateImpl *)0)->generator_return_kind) == 4,
                  "shared yield assumes 4-byte generator_return_kind");
    static_assert(_PyCode_OBSERVED_MARK == ((uintptr_t)1 << 63),
                  "shared yield assumes OBSERVED_MARK is bit 63");
    assert(count >= 2 && count <= MJ_SHARED_YIELD_GROUP_MAX);
    MJSharedYieldCtx ctx;
    ctx.is_coro = (m->code->co_flags & CO_COROUTINE) != 0;
    ctx.w0 = ywords[0];
    ctx.first_rslot = (uint16_t)IR_B(m->words[ctx.w0]);
    ctx.first_state = (m->winfo[ctx.w0].handler == ROP_HANDLER_YieldFrom_Delegated)
        ? (uint16_t)FRAME_SUSPENDED_YIELD_FROM
        : (uint16_t)FRAME_SUSPENDED;
    ctx.all_same_rslot = 1;
    ctx.all_same_state = 1;
    for (uint32_t i = 1; i < count; i++) {
        uint32_t w = ywords[i];
        if ((uint16_t)IR_B(m->words[w]) != ctx.first_rslot) {
            ctx.all_same_rslot = 0;
        }
        uint16_t st = (m->winfo[w].handler == ROP_HANDLER_YieldFrom_Delegated)
            ? (uint16_t)FRAME_SUSPENDED_YIELD_FROM
            : (uint16_t)FRAME_SUSPENDED;
        if (st != ctx.first_state) {
            ctx.all_same_state = 0;
        }
    }
    uint32_t need_tpl = 2u + (ctx.all_same_rslot ? 0u : 1u)
                           + (ctx.all_same_state ? 0u : 1u);
    ctx.rslot_tpl = 2;
    ctx.state_tpl = ctx.all_same_rslot ? 2 : 3;
    if (m->max_tpl_slots < need_tpl) {
        m->max_tpl_slots = need_tpl;
    }

    ctx.dispatch_bid = _PyMethodJit_NewBlock(m, -1, 0);
    ctx.dec_bid = _PyMethodJit_NewBlock(m, -1, 0);
    ctx.commit_bid = _PyMethodJit_NewBlock(m, -1, 0);
    ctx.not_thread_bid = _PyMethodJit_NewBlock(m, -1, 0);
    ctx.interp_bid = _PyMethodJit_NewBlock(m, -1, ctx.is_coro ? 0 : 1);
    ctx.py_cold_bid = _PyMethodJit_NewBlock(m, -1, 1);
    ctx.nonpinned_bid = _PyMethodJit_NewBlock(m, -1, 1);
    ctx.cold_dispatch_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (ctx.dispatch_bid < 0 || ctx.dec_bid < 0 || ctx.commit_bid < 0 ||
        ctx.not_thread_bid < 0 || ctx.interp_bid < 0 || ctx.py_cold_bid < 0 ||
        ctx.nonpinned_bid < 0 || ctx.cold_dispatch_bid < 0)
    {
        return -1;
    }

    int32_t leaf_cold[MJ_SHARED_YIELD_GROUP_MAX];
    if (gen_emit_shared_yield_sites(m, &ctx, ywords, count, leaf_cold) < 0 ||
        gen_emit_shared_yield_py_blocks(m, &ctx) < 0 ||
        gen_emit_shared_yield_nonthread_blocks(m, &ctx) < 0 ||
        gen_emit_shared_yield_cold_demux(m, ywords, count,
                                         ctx.cold_dispatch_bid, leaf_cold) < 0)
    {
        return -1;
    }
    return m->failed ? -1 : 0;
}
#endif

static int
expand_yield(MJMethod *m, uint32_t w)
{
    _PyIRWord word = m->words[w];
    int val_slot = (int)IR_A(word);
    int val_local = (word & IR_F_LOCAL_A) != 0;
    uint16_t resume_slot = (uint16_t)IR_B(word);
    uint16_t state = (m->winfo[w].handler == ROP_HANDLER_YieldFrom_Delegated)
        ? (uint16_t)FRAME_SUSPENDED_YIELD_FROM
        : (uint16_t)FRAME_SUSPENDED;

    int32_t entry_bid = m->winfo[w].entry_block;
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef v = _PyMethodJit_BeLoadHome(&be, val_slot);
    if (val_local) {
        v = _PyMethodJit_BeDup(&be, v);
    }
    else {
        _PyMethodJit_BeStoreHome(&be, val_slot, _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0));
    }
    _PyMethodJit_BePublishIp(&be);

#if !defined(Py_GIL_DISABLED) && !defined(Py_TRACE_REFS) && !defined(WITH_DTRACE)
    if (!m->blocks[entry_bid].is_cold) {
        if (m->max_tpl_slots < 1) {
            m->max_tpl_slots = 1;
        }
        int is_coro = (m->code->co_flags & CO_COROUTINE) != 0;
        int32_t cold_bid = _PyMethodJit_NewBlock(m, -1, 1);
        int32_t dec_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t commit_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t py_cold_bid = _PyMethodJit_NewBlock(m, -1, 1);
        int32_t not_thread_bid = _PyMethodJit_NewBlock(m, -1, 0);
        if (cold_bid < 0 || dec_bid < 0 || commit_bid < 0 ||
            py_cold_bid < 0 || not_thread_bid < 0) {
            return -1;
        }
        _PyMethodJit_BeStoreTpl(&be, 0, v);

        /* Hot FRAME_OWNED_BY_THREAD fast path (small dec_bid + shared
         * commit_bid hot for heap-object yields, and interp_bid hot for
         * CO_COROUTINE); non-pinned and fallback paths live in .cold. */
        _PyJitRef tstate = _PyMethodJit_BeThread(&be);
        _PyJitRef frame = _PyMethodJit_BeFrame(&be);
        _PyJitRef last_prof = _PyMethodJit_BeLoadAtOff(
            &be, tstate, (int64_t)offsetof(PyThreadState, last_profiled_frame),
            _PyJIT_REP_PTR);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Ne, last_prof, frame, cold_bid) < 0) {
            return -1;
        }
        _PyJitRef consumer = _PyMethodJit_BeLoadFieldCached(
            &be, frame, _PyJIT_FIELD_Frame_previous, _PyJIT_REP_PTR, -1);
        _PyJitRef owner = _PyMethodJit_BeLoadFieldCached(
            &be, consumer, _PyJIT_FIELD_Frame_owner, _PyJIT_REP_I64, -1);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, owner,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_I64,
                                              (int64_t)FRAME_OWNED_BY_THREAD),
                         not_thread_bid) < 0) {
            return -1;
        }
        _PyJitRef rslot = _PyMethodJit_BeLoadFieldCached(
            &be, consumer, _PyJIT_FIELD_Frame_return_slot, _PyJIT_REP_I64, -1);
        _PyJitRef old_v = _PyMethodJit_BeLoadFieldIndexed(
            &be, consumer, rslot, _PyJIT_FIELD_Frame_slots, _PyJIT_REP_WORD);
        _PyJitRef is_cnt = gen_emit_is_counted_word(&be, old_v);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, is_cnt,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_BOOL, 0),
                         dec_bid) < 0) {
            return -1;
        }
        be_block(&be)->term = MJ_TERM_JUMP;
        be_block(&be)->succ[0] = commit_bid;

        if (gen_emit_yield_py_shared(m, w, resume_slot, state,
                                     py_cold_bid, dec_bid, commit_bid,
                                     cold_bid) < 0 ||
            gen_emit_yield_nonthread(m, w, resume_slot, state, is_coro,
                                     not_thread_bid, py_cold_bid, cold_bid) < 0) {
            return -1;
        }

        MJBlockEmit cold_be;
        _PyMethodJit_BeInit(&cold_be, m, cold_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
        _PyJitRef cv = _PyMethodJit_BeLoadTpl(&cold_be, 0, _PyJIT_REP_WORD);
        MJBlock *cb = be_block(&cold_be);
        cb->term = MJ_TERM_GEN_SUSPEND;
        cb->u.gen_suspend.word = w;
        cb->u.gen_suspend.value = cv;
        cb->u.gen_suspend.resume_slot = resume_slot;
        cb->u.gen_suspend.state = state;
        return m->failed ? -1 : 0;
    }
#endif

    MJBlock *b = be_block(&be);
    b->term = MJ_TERM_GEN_SUSPEND;
    b->u.gen_suspend.word = w;
    b->u.gen_suspend.value = v;
    b->u.gen_suspend.resume_slot = resume_slot;
    b->u.gen_suspend.state = state;
    return m->failed ? -1 : 0;
}

#if !defined(Py_GIL_DISABLED) && !defined(Py_TRACE_REFS) && !defined(WITH_DTRACE)
static int
gen_emit_check_consumer_rcv(MJBlockEmit *be, _PyJitRef cons, _PyJitRef sw,
                            _PyJitRef gen, int32_t cold_bid)
{
    _PyJitRef rcv = gen_extract_ir_field(be, sw, 28);
    _PyJitRef s0 = _PyMethodJit_BeLoadFieldIndexed(
        be, cons, rcv, _PyJIT_FIELD_Frame_slots, _PyJIT_REP_WORD);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, s0, gen, cold_bid) < 0) {
        return -1;
    }
    _PyJitRef rcv1 = be_arith_i64(
        be, _PyJIT_OP_arith_Add, rcv,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyJitRef s1 = _PyMethodJit_BeLoadFieldIndexed(
        be, cons, rcv1, _PyJIT_FIELD_Frame_slots, _PyJIT_REP_WORD);
    return be_guard_cmp(be, _PyJIT_OP_arith_Eq, s1,
                        _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0),
                        cold_bid);
}

static int
gen_emit_return_phase1(MJMethod *m, uint32_t w, MJBlockEmit *be,
                       int is_coro, int32_t clear_bid, int32_t cold_bid)
{
    int32_t interp_tag_bid = is_coro ? _PyMethodJit_NewBlock(m, -1, 0) : -1;
    int32_t send_tag_bid = is_coro ? -1 : _PyMethodJit_NewBlock(m, -1, 1);
    if ((is_coro && interp_tag_bid < 0) ||
        (!is_coro && send_tag_bid < 0)) {
        return -1;
    }

    _PyJitRef tstate = _PyMethodJit_BeThread(be);
    _PyJitRef frame = _PyMethodJit_BeFrame(be);
    _PyJitRef gen = gen_from_frame(be, frame);
    _PyJitRef zero_p = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0);
    _PyJitRef zero_i = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0);

    /* Phase 1: check dying preconditions (read-only) and classify consumer.
     * For coroutines, both INTERPRETER (_asyncio.Task._step()) and Python
     * Send.Gen consumers stay hot; for sync generators, INTERPRETER bails to
     * cold_bid and ForIter.Gen stays inline. */
    _PyJitRef fobj = _PyMethodJit_BeLoadFieldCached(
        be, frame, _PyJIT_FIELD_Frame_frame_obj, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, fobj, zero_p, cold_bid) < 0) {
        return -1;
    }
    _PyJitRef flags = _PyMethodJit_BeLoadFieldCached(
        be, frame, _PyJIT_FIELD_Frame_flags, _PyJIT_REP_I64, -1);
    _PyJitRef is_cold_f = be_arith_i64(
        be, _PyJIT_OP_arith_And, flags,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_PyFRAME_F_COLD));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, is_cold_f, zero_i, cold_bid) < 0) {
        return -1;
    }
    _PyJitRef exc_val = _PyMethodJit_BeLoadAtOff(
        be, gen, (int64_t)offsetof(PyGenObject, gi_exc_state.exc_value),
        _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, exc_val, zero_p, cold_bid) < 0) {
        return -1;
    }
    _PyJitRef last_prof = _PyMethodJit_BeLoadAtOff(
        be, tstate, (int64_t)offsetof(PyThreadState, last_profiled_frame),
        _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, last_prof, frame, cold_bid) < 0) {
        return -1;
    }

    _PyJitRef consumer = _PyMethodJit_BeLoadFieldCached(
        be, frame, _PyJIT_FIELD_Frame_previous, _PyJIT_REP_PTR, -1);
    _PyJitRef owner = _PyMethodJit_BeLoadFieldCached(
        be, consumer, _PyJIT_FIELD_Frame_owner, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, owner,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)FRAME_OWNED_BY_INTERPRETER),
                     is_coro ? interp_tag_bid : cold_bid) < 0) {
        return -1;
    }
    _PyJitRef p_code = _PyMethodJit_BeLoadFieldCached(
        be, consumer, _PyJIT_FIELD_Frame_executable, _PyJIT_REP_PTR, -1);
    _PyJitRef p_iv = _PyMethodJit_BeLoadAtOff(
        be, p_code, (int64_t)offsetof(PyCodeObject, _co_instrumentation_version),
        _PyJIT_REP_I64);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Le, zero_i, p_iv, cold_bid) < 0) {
        return -1;
    }
    _PyJitRef site = _PyMethodJit_BeLoadFieldCached(
        be, consumer, _PyJIT_FIELD_Frame_instr_ptr, _PyJIT_REP_PTR, -1);
    _PyJitRef sw = _PyMethodJit_BeLoadAtOff(be, site, 0, _PyJIT_REP_I64);
    _PyMethodJit_BeStoreTpl(be, 2, sw);
    _PyJitRef h = be_arith_i64(
        be, _PyJIT_OP_arith_And, sw,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)IR_HANDLER_MASK));
    if (is_coro) {
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, h,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                              (int64_t)ROP_HANDLER_Send_Gen),
                         cold_bid) < 0) {
            return -1;
        }
        if (gen_emit_check_consumer_rcv(be, consumer, sw, gen, cold_bid) < 0) {
            return -1;
        }
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = clear_bid;

        /* tpl[2] == 0 tags INTERPRETER (Send.Gen sw has non-zero handler). */
        MJBlockEmit itbe;
        _PyMethodJit_BeInit(&itbe, m, interp_tag_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
        _PyMethodJit_BeStoreTpl(&itbe, 2, _PyMethodJit_BeConst(&itbe, _PyJIT_REP_I64, 0));
        be_block(&itbe)->term = MJ_TERM_JUMP;
        be_block(&itbe)->succ[0] = clear_bid;
        return 0;
    }

    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, h,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)ROP_HANDLER_ForIter_Gen),
                     send_tag_bid) < 0) {
        return -1;
    }
    _PyJitRef f_val = _PyMethodJit_BeLoadTpl(be, 0, _PyJIT_REP_WORD);
    _PyJitRef f_unc = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_WORD, f_val,
        _PyMethodJit_BeConst(be, _PyJIT_REP_WORD,
                             (int64_t)(uint64_t)Py_OWNED_MASK));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, f_unc,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0),
                     cold_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(be, 1, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 2));
    if (gen_emit_check_consumer_rcv(be, consumer, sw, gen, cold_bid) < 0) {
        return -1;
    }
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = clear_bid;

    /* Cold Send.Gen consumer for non-coroutine generator. */
    MJBlockEmit stbe;
    _PyMethodJit_BeInit(&stbe, m, send_tag_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef s_fr = _PyMethodJit_BeFrame(&stbe);
    _PyJitRef s_cons = _PyMethodJit_BeLoadFieldCached(
        &stbe, s_fr, _PyJIT_FIELD_Frame_previous, _PyJIT_REP_PTR, -1);
    _PyJitRef s_sw = _PyMethodJit_BeLoadTpl(&stbe, 2, _PyJIT_REP_I64);
    _PyJitRef s_h = be_arith_i64(
        &stbe, _PyJIT_OP_arith_And, s_sw,
        _PyMethodJit_BeConst(&stbe, _PyJIT_REP_I64, (int64_t)IR_HANDLER_MASK));
    if (be_guard_cmp(&stbe, _PyJIT_OP_arith_Eq, s_h,
                     _PyMethodJit_BeConst(&stbe, _PyJIT_REP_I64,
                                          (int64_t)ROP_HANDLER_Send_Gen),
                     cold_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(&stbe, 1, _PyMethodJit_BeConst(&stbe, _PyJIT_REP_I64, 1));
    if (gen_emit_check_consumer_rcv(&stbe, s_cons, s_sw,
                                    gen_from_frame(&stbe, s_fr),
                                    cold_bid) < 0) {
        return -1;
    }
    be_block(&stbe)->term = MJ_TERM_JUMP;
    be_block(&stbe)->succ[0] = clear_bid;
    return 0;
}

static int
gen_discard_slot_unused(const MJMethod *m, uint32_t discard)
{
    uint32_t w = 0;
    while (w < m->nwords) {
        _PyIRWord word = m->words[w];
        uint32_t h = (uint32_t)IR_HANDLER(word);
        if (h < ROP_FIRST_HANDLER) {
            return 0;
        }
        if (_PyIR_HomeAccessAt(&m->words[w], (int)h, (int)discard) != IR_ACCESS_NONE) {
            return 0;
        }
        uint32_t len = (uint32_t)_PyIR_WordLength(word);
        if (len == 0 || len > m->nwords - w) {
            return 0;
        }
        w += len;
    }
    return 1;
}

static int
gen_emit_return_clear_slots(MJMethod *m, uint32_t w, int is_coro,
                            uint32_t n_nonconst, MJBlockEmit *cbe,
                            int32_t cold_bid)
{
    uint32_t nfixed = m->exec->nfixed;
    uint32_t cfirst = m->exec->const_first;
    uint32_t cend = cfirst + m->exec->nconst;
    int discard_unused = (cend < nfixed) ? gen_discard_slot_unused(m, cend) : 0;

    for (uint32_t s = 0; s < nfixed; s++) {
        if (s >= cfirst && s < cend) {
            _PyMethodJit_BeStoreHome(
                cbe, (int)s, _PyMethodJit_BeConst(cbe, _PyJIT_REP_WORD, 0));
            continue;
        }
        if (discard_unused && s == cend) {
            /* Discard slot is zero-initialized at frame push and never
             * targeted by any word in this code object. */
            continue;
        }
        /* Keep slot-0 (typically `self`) decref hot on multi-local coroutine
         * methods (e.g. asyncio.Queue.put/get) while keeping tiny coroutines
         * and sync generators compact in .cold. */
        int dec_cold = (is_coro && n_nonconst >= 3u && s == 0u) ? 0 : 1;
        int32_t dec_bid = _PyMethodJit_NewBlock(m, -1, (uint8_t)dec_cold);
        int32_t zero_bid = _PyMethodJit_NewBlock(m, -1, 0);
        if (dec_bid < 0 || zero_bid < 0) {
            return -1;
        }
        _PyJitRef sv = _PyMethodJit_BeLoadHome(cbe, (int)s);
        _PyJitRef is_cnt = gen_emit_is_counted_word(cbe, sv);
        MJBlock *cb = be_block(cbe);
        cb->term = MJ_TERM_BRANCH;
        cb->u.branch.cond = is_cnt;
        cb->succ[0] = dec_bid;
        cb->succ[1] = zero_bid;

        MJBlockEmit dbe;
        _PyMethodJit_BeInit(&dbe, m, dec_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
        _PyJitRef dv = _PyMethodJit_BeLoadHome(&dbe, (int)s);
        _PyJitRef dobj = _PyMethodJit_BeEmitUnary(
            &dbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, dv);
        if (gen_emit_dec_refcnt_if_gt1(&dbe, dobj, cold_bid) < 0) {
            return -1;
        }
        be_block(&dbe)->term = MJ_TERM_JUMP;
        be_block(&dbe)->succ[0] = zero_bid;

        _PyMethodJit_BeInit(cbe, m, zero_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
        _PyMethodJit_BeStoreHome(
            cbe, (int)s, _PyMethodJit_BeConst(cbe, _PyJIT_REP_WORD, 0));
    }

    /* Clear dying->f_funcobj (bail if NULL or refcnt <= 1). */
    _PyJitRef fr = _PyMethodJit_BeFrame(cbe);
    _PyJitRef fn = _PyMethodJit_BeLoadFieldCached(
        cbe, fr, _PyJIT_FIELD_Frame_funcobj, _PyJIT_REP_PTR, -1);
    _PyJitRef zero_p = _PyMethodJit_BeConst(cbe, _PyJIT_REP_PTR, 0);
    if (be_guard_cmp(cbe, _PyJIT_OP_arith_Ne, fn, zero_p, cold_bid) < 0 ||
        gen_emit_dec_refcnt_if_gt1(cbe, fn, cold_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeInitField(cbe, fr, _PyJIT_FIELD_Frame_funcobj, -1, zero_p);
    return 0;
}

static int
gen_emit_return_finish_py(MJMethod *m, uint32_t w, MJBlockEmit *fbe,
                          _PyJitRef cons, _PyJitRef sw)
{
    static_assert(sizeof(_PyInstr) == 8, "gen_return assumes 8-byte _PyInstr");
    int32_t close_call_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t drain_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t dispatch_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (close_call_bid < 0 || drain_bid < 0 || dispatch_bid < 0) {
        return -1;
    }

    _PyJitRef ts = _PyMethodJit_BeThread(fbe);
    _PyJitRef fr = _PyMethodJit_BeFrame(fbe);
    _PyJitRef gen = gen_from_frame(fbe, fr);
    gen_emit_restore_exc_and_unlink(fbe, ts, fr, gen, cons, (int64_t)FRAME_CLEARED);

    _PyJitRef site = _PyMethodJit_BeLoadFieldCached(
        fbe, cons, _PyJIT_FIELD_Frame_instr_ptr, _PyJIT_REP_PTR, -1);
    /* after = site + 1 + ((int64_t)word >> 52) (each _PyInstr is 8 bytes) */
    _PyJitRef disp_w = be_arith_i64(
        fbe, _PyJIT_OP_arith_Shr, sw,
        _PyMethodJit_BeConst(fbe, _PyJIT_REP_I64, 52));
    _PyJitRef disp_b = be_arith_i64(
        fbe, _PyJIT_OP_arith_Add,
        be_arith_i64(fbe, _PyJIT_OP_arith_Shl, disp_w,
                     _PyMethodJit_BeConst(fbe, _PyJIT_REP_I64, 3)),
        _PyMethodJit_BeConst(fbe, _PyJIT_REP_I64, 8));
    _PyJitRef after = _PyMethodJit_BeEmitBinop(
        fbe, _PyJIT_OP_arith_Add, _PyJIT_REP_PTR, site, disp_b);
    _PyMethodJit_BeInitField(fbe, cons, _PyJIT_FIELD_Frame_return_pc, -1, after);

    /* Close gen: inline fast dec if refcnt > 1; refcnt == 1 runs
     * own.CloseCompletedReceiver in .cold (C call anyway). */
    int64_t rc_off = (int64_t)offsetof(PyObject, ob_refcnt);
    _PyJitRef rc = _PyMethodJit_BeLoadU32At(fbe, gen, rc_off);
    _PyJitRef rc_m2 = be_arith_i64(
        fbe, _PyJIT_OP_arith_Sub, rc,
        _PyMethodJit_BeConst(fbe, _PyJIT_REP_I64, 2));
    if (be_guard_cmp(fbe, _PyJIT_OP_arith_LtU, rc_m2,
                     _PyMethodJit_BeConst(fbe, _PyJIT_REP_I64, (int64_t)0x7FFFFFFEu),
                     close_call_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreU32At(
        fbe, gen, rc_off,
        be_arith_i64(fbe, _PyJIT_OP_arith_Sub, rc,
                     _PyMethodJit_BeConst(fbe, _PyJIT_REP_I64, 1)));
    gen_emit_dec_reftotal(fbe, ts);
    _PyMethodJit_BeInitField(fbe, cons, _PyJIT_FIELD_Frame_instr_ptr, -1, after);
    MJBlock *fb = be_block(fbe);
    _PyMethodJit_InitExitDispatch(fb, cons, after, 0);

    /* Refcnt == 1 path in .cold: open departure window, run
     * own.CloseCompletedReceiver, drain finalizers if pending, dispatch. */
    MJBlockEmit ccbe;
    _PyMethodJit_BeInit(&ccbe, m, close_call_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef cc_ts = _PyMethodJit_BeThread(&ccbe);
    _PyJitRef cc_gen = gen_from_frame(&ccbe, _PyMethodJit_BeFrame(&ccbe));
    (void)_PyMethodJit_BeEmitOp(
        &ccbe, _PyJIT_OP_frame_MarkDeparture, _PyJIT_REP_NONE, 0, 0, NULL, 0);
    _PyJitRef cc_gen_w = _PyMethodJit_BeEmitUnary(
        &ccbe, _PyJIT_OP_val_FromObject, _PyJIT_REP_WORD, cc_gen);
    _PyJitRef close_a[1] = { cc_gen_w };
    (void)_PyMethodJit_BeEmitOp(
        &ccbe, _PyJIT_OP_own_CloseCompletedReceiver, _PyJIT_REP_NONE,
        0, 0, close_a, 1);
    _PyJitRef brk = _PyMethodJit_BeLoadFieldCached(
        &ccbe, cc_ts, _PyJIT_FIELD_Thread_eval_breaker, _PyJIT_REP_I64, -1);
    _PyJitRef pend = be_arith_i64(
        &ccbe, _PyJIT_OP_arith_And, brk,
        _PyMethodJit_BeConst(&ccbe, _PyJIT_REP_I64, (int64_t)_PY_FINALIZERS_PENDING_BIT));
    if (be_guard_cmp(&ccbe, _PyJIT_OP_arith_Eq, pend,
                     _PyMethodJit_BeConst(&ccbe, _PyJIT_REP_I64, 0),
                     drain_bid) < 0) {
        return -1;
    }
    be_block(&ccbe)->term = MJ_TERM_JUMP;
    be_block(&ccbe)->succ[0] = dispatch_bid;

    MJBlockEmit drbe;
    _PyMethodJit_BeInit(&drbe, m, drain_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef da[1] = { _PyMethodJit_BeThread(&drbe) };
    (void)_PyMethodJit_BeEmitOp(
        &drbe, _PyJIT_OP_frame_DrainFinalizers, _PyJIT_REP_NONE, 0, 0, da, 1);
    be_block(&drbe)->term = MJ_TERM_JUMP;
    be_block(&drbe)->succ[0] = dispatch_bid;

    MJBlockEmit dpbe;
    _PyMethodJit_BeInit(&dpbe, m, dispatch_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef dp_cons = _PyMethodJit_BeLoadFieldCached(
        &dpbe, _PyMethodJit_BeThread(&dpbe), _PyJIT_FIELD_Thread_current_frame,
        _PyJIT_REP_PTR, -1);
    _PyJitRef dp_pc = _PyMethodJit_BeLoadFieldCached(
        &dpbe, dp_cons, _PyJIT_FIELD_Frame_return_pc, _PyJIT_REP_PTR, -1);
    _PyMethodJit_BeInitField(&dpbe, dp_cons, _PyJIT_FIELD_Frame_instr_ptr, -1, dp_pc);
    MJBlock *dpb = be_block(&dpbe);
    _PyMethodJit_InitExitDispatch(dpb, dp_cons, dp_pc, 0);
    return 0;
}

static int
gen_emit_return_py_complete(MJMethod *m, uint32_t w, int is_coro,
                            MJBlockEmit *cbe, int32_t interp_commit_bid,
                            int32_t cold_bid)
{
    int32_t send_load_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t send_dec_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t send_commit_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t send_check_bid = is_coro ? -1 : _PyMethodJit_NewBlock(m, -1, 1);
    int32_t finish_py_bid = is_coro ? -1 : _PyMethodJit_NewBlock(m, -1, 0);
    if (send_load_bid < 0 || send_dec_bid < 0 || send_commit_bid < 0 ||
        (!is_coro && (send_check_bid < 0 || finish_py_bid < 0))) {
        return -1;
    }

    if (is_coro) {
        /* Coroutine: tpl[2] == 0 dispatches INTERPRETER consumer to hot
         * interp_commit_bid; non-zero sw is Send.Gen, which commits
         * straight-line when IR_A == IR_B (IR_A != IR_B runs in .cold). */
        _PyJitRef sc_sw = _PyMethodJit_BeLoadTpl(cbe, 2, _PyJIT_REP_I64);
        if (be_guard_cmp(cbe, _PyJIT_OP_arith_Ne, sc_sw,
                         _PyMethodJit_BeConst(cbe, _PyJIT_REP_I64, 0),
                         interp_commit_bid) < 0) {
            return -1;
        }
        _PyJitRef sc_dst = gen_extract_ir_field(cbe, sc_sw, 16);
        _PyJitRef sc_rcv = gen_extract_ir_field(cbe, sc_sw, 28);
        if (be_guard_cmp(cbe, _PyJIT_OP_arith_Eq, sc_dst, sc_rcv,
                         send_load_bid) < 0) {
            return -1;
        }
        _PyJitRef sc_cons = _PyMethodJit_BeLoadFieldCached(
            cbe, _PyMethodJit_BeFrame(cbe), _PyJIT_FIELD_Frame_previous,
            _PyJIT_REP_PTR, -1);
        _PyJitRef sc_val = _PyMethodJit_BeLoadTpl(cbe, 0, _PyJIT_REP_WORD);
        /* sc_dst == sc_rcv: single store both clears receiver and publishes val. */
        _PyMethodJit_BeInitFieldIndexed(
            cbe, sc_cons, sc_dst, _PyJIT_FIELD_Frame_slots, sc_val);
        if (gen_emit_return_finish_py(m, w, cbe, sc_cons, sc_sw) < 0) {
            return -1;
        }
    }
    else {
        /* Non-coro generator: hot ForIter.Gen commit inline in tail of clear
         * block; Send.Gen branches to .cold. */
        _PyJitRef tag = _PyMethodJit_BeLoadTpl(cbe, 1, _PyJIT_REP_I64);
        if (be_guard_cmp(cbe, _PyJIT_OP_arith_Eq, tag,
                         _PyMethodJit_BeConst(cbe, _PyJIT_REP_I64, 2),
                         send_check_bid) < 0) {
            return -1;
        }
        _PyJitRef fi_cons = _PyMethodJit_BeLoadFieldCached(
            cbe, _PyMethodJit_BeFrame(cbe), _PyJIT_FIELD_Frame_previous,
            _PyJIT_REP_PTR, -1);
        _PyJitRef fi_sw = _PyMethodJit_BeLoadTpl(cbe, 2, _PyJIT_REP_I64);
        _PyJitRef fi_rcv = gen_extract_ir_field(cbe, fi_sw, 28);
        _PyMethodJit_BeInitFieldIndexed(
            cbe, fi_cons, fi_rcv, _PyJIT_FIELD_Frame_slots,
            _PyMethodJit_BeConst(cbe, _PyJIT_REP_WORD, 0));
        be_block(cbe)->term = MJ_TERM_JUMP;
        be_block(cbe)->succ[0] = finish_py_bid;

        MJBlockEmit scbe;
        _PyMethodJit_BeInit(&scbe, m, send_check_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
        _PyJitRef sc_sw = _PyMethodJit_BeLoadTpl(&scbe, 2, _PyJIT_REP_I64);
        _PyJitRef sc_dst = gen_extract_ir_field(&scbe, sc_sw, 16);
        _PyJitRef sc_rcv = gen_extract_ir_field(&scbe, sc_sw, 28);
        if (be_guard_cmp(&scbe, _PyJIT_OP_arith_Eq, sc_dst, sc_rcv,
                         send_load_bid) < 0) {
            return -1;
        }
        be_block(&scbe)->term = MJ_TERM_JUMP;
        be_block(&scbe)->succ[0] = send_commit_bid;
    }

    MJBlockEmit slbe;
    _PyMethodJit_BeInit(&slbe, m, send_load_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef sl_cons = _PyMethodJit_BeLoadFieldCached(
        &slbe, _PyMethodJit_BeFrame(&slbe), _PyJIT_FIELD_Frame_previous,
        _PyJIT_REP_PTR, -1);
    _PyJitRef sl_sw = _PyMethodJit_BeLoadTpl(&slbe, 2, _PyJIT_REP_I64);
    _PyJitRef sl_dst = gen_extract_ir_field(&slbe, sl_sw, 16);
    _PyJitRef old_c = _PyMethodJit_BeLoadFieldIndexed(
        &slbe, sl_cons, sl_dst, _PyJIT_FIELD_Frame_slots, _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreTpl(&slbe, 3, old_c);
    _PyJitRef oc_cnt = gen_emit_is_counted_word(&slbe, old_c);
    if (be_guard_cmp(&slbe, _PyJIT_OP_arith_Eq, oc_cnt,
                     _PyMethodJit_BeConst(&slbe, _PyJIT_REP_BOOL, 0),
                     send_dec_bid) < 0) {
        return -1;
    }
    be_block(&slbe)->term = MJ_TERM_JUMP;
    be_block(&slbe)->succ[0] = send_commit_bid;

    MJBlockEmit sdbe;
    _PyMethodJit_BeInit(&sdbe, m, send_dec_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef sd_oc = _PyMethodJit_BeLoadTpl(&sdbe, 3, _PyJIT_REP_WORD);
    _PyJitRef sd_obj = _PyMethodJit_BeEmitUnary(
        &sdbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, sd_oc);
    if (gen_emit_dec_refcnt_if_gt1(&sdbe, sd_obj, cold_bid) < 0) {
        return -1;
    }
    be_block(&sdbe)->term = MJ_TERM_JUMP;
    be_block(&sdbe)->succ[0] = send_commit_bid;

    /* Send.Gen commit: clear receiver FIRST, then store return value. */
    MJBlockEmit smbe;
    _PyMethodJit_BeInit(&smbe, m, send_commit_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef sm_cons = _PyMethodJit_BeLoadFieldCached(
        &smbe, _PyMethodJit_BeFrame(&smbe), _PyJIT_FIELD_Frame_previous,
        _PyJIT_REP_PTR, -1);
    _PyJitRef sm_sw = _PyMethodJit_BeLoadTpl(&smbe, 2, _PyJIT_REP_I64);
    _PyJitRef sm_val = _PyMethodJit_BeLoadTpl(&smbe, 0, _PyJIT_REP_WORD);
    _PyJitRef sm_rcv = gen_extract_ir_field(&smbe, sm_sw, 28);
    _PyJitRef sm_dst = gen_extract_ir_field(&smbe, sm_sw, 16);
    _PyMethodJit_BeInitFieldIndexed(
        &smbe, sm_cons, sm_rcv, _PyJIT_FIELD_Frame_slots,
        _PyMethodJit_BeConst(&smbe, _PyJIT_REP_WORD, 0));
    _PyMethodJit_BeInitFieldIndexed(
        &smbe, sm_cons, sm_dst, _PyJIT_FIELD_Frame_slots, sm_val);
    if (is_coro) {
        return gen_emit_return_finish_py(m, w, &smbe, sm_cons, sm_sw);
    }
    be_block(&smbe)->term = MJ_TERM_JUMP;
    be_block(&smbe)->succ[0] = finish_py_bid;

    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, finish_py_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef f_cons = _PyMethodJit_BeLoadFieldCached(
        &fbe, _PyMethodJit_BeFrame(&fbe), _PyJIT_FIELD_Frame_previous,
        _PyJIT_REP_PTR, -1);
    _PyJitRef f_sw = _PyMethodJit_BeLoadTpl(&fbe, 2, _PyJIT_REP_I64);
    return gen_emit_return_finish_py(m, w, &fbe, f_cons, f_sw);
}
#endif

static int
expand_return_generator(MJMethod *m, uint32_t w)
{
    _PyIRWord word = m->words[w];
    int val_slot = (int)IR_A(word);
    int val_local = (word & IR_F_LOCAL_A) != 0;
    uint8_t is_empty = (m->winfo[w].handler == ROP_HANDLER_Return_GeneratorEmpty) ? 1 : 0;

    int32_t entry_bid = m->winfo[w].entry_block;
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef v = _PyMethodJit_BeLoadHome(&be, val_slot);
    if (val_local) {
        v = _PyMethodJit_BeDup(&be, v);
    }
    else {
        _PyMethodJit_BeStoreHome(&be, val_slot, _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0));
    }
    _PyMethodJit_BePublishIp(&be);

#if !defined(Py_GIL_DISABLED) && !defined(Py_TRACE_REFS) && !defined(WITH_DTRACE)
    uint32_t nfixed = m->exec->nfixed;
    uint32_t cfirst = m->exec->const_first;
    uint32_t cend = cfirst + m->exec->nconst;
    uint32_t n_nonconst = 0;
    for (uint32_t s = 0; s < nfixed; s++) {
        if (s < cfirst || s >= cend) {
            n_nonconst++;
        }
    }
    int is_coro = (m->code->co_flags & CO_COROUTINE) != 0;
    uint32_t max_fixed = is_coro ? 12u : 8u;
    uint32_t max_nonconst = is_coro ? 6u : 2u;
    /* Inline Return.GeneratorEmpty for coroutines up to 6 non-const / 12 fixed
     * slots (covering asyncio.Queue.put/get and C-driven Task._step() returns)
     * while capping sync generators/<genexpr>s at <= 2 non-const / <= 8 fixed
     * slots to avoid multi-KB I-cache bloat on template generator expressions. */
    if (!m->blocks[entry_bid].is_cold && is_empty &&
        nfixed <= max_fixed && n_nonconst <= max_nonconst) {
        if (m->max_tpl_slots < 4) {
            m->max_tpl_slots = 4;
        }
        int32_t cold_bid = _PyMethodJit_NewBlock(m, -1, 1);
        int32_t clear_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t interp_commit_bid = is_coro ? _PyMethodJit_NewBlock(m, -1, 0) : -1;
        if (cold_bid < 0 || clear_bid < 0 || (is_coro && interp_commit_bid < 0)) {
            return -1;
        }
        _PyMethodJit_BeStoreTpl(&be, 0, v);

        if (gen_emit_return_phase1(m, w, &be, is_coro, clear_bid, cold_bid) < 0) {
            return -1;
        }
        MJBlockEmit cbe;
        _PyMethodJit_BeInit(&cbe, m, clear_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
        if (gen_emit_return_clear_slots(m, w, is_coro, n_nonconst, &cbe,
                                        cold_bid) < 0 ||
            gen_emit_return_py_complete(m, w, is_coro, &cbe,
                                        interp_commit_bid, cold_bid) < 0) {
            return -1;
        }

        if (is_coro) {
            /* INTERPRETER consumer commit (e.g. _asyncio.Task._step()):
             * unlink entry->frame and return value directly to C caller. */
            MJBlockEmit icbe;
            _PyMethodJit_BeInit(&icbe, m, interp_commit_bid, w,
                                MJ_FRAME_IP_PUBLISHED, NULL);
            _PyJitRef ic_ts = _PyMethodJit_BeThread(&icbe);
            _PyJitRef ic_fr = _PyMethodJit_BeFrame(&icbe);
            _PyJitRef ic_gen = gen_from_frame(&icbe, ic_fr);
            _PyJitRef ic_cons = _PyMethodJit_BeLoadFieldCached(
                &icbe, ic_fr, _PyJIT_FIELD_Frame_previous, _PyJIT_REP_PTR, -1);
            _PyJitRef ic_prev = _PyMethodJit_BeLoadFieldCached(
                &icbe, ic_cons, _PyJIT_FIELD_Frame_previous, _PyJIT_REP_PTR, -1);
            gen_emit_restore_exc_and_unlink(
                &icbe, ic_ts, ic_fr, ic_gen, ic_prev, (int64_t)FRAME_CLEARED);
            _PyMethodJit_BeStoreU32At(
                &icbe, ic_ts,
                (int64_t)offsetof(_PyThreadStateImpl, generator_return_kind),
                _PyMethodJit_BeConst(&icbe, _PyJIT_REP_I64,
                                     (int64_t)GENERATOR_RETURN));
            _PyJitRef ic_val = _PyMethodJit_BeLoadTpl(&icbe, 0, _PyJIT_REP_WORD);
            gen_terminate_direct_creturn(be_block(&icbe), w, ic_val);
        }

        /* Cold fallback: _PyMethodJit_GenReturn(tstate, frame, val, 1). */
        MJBlockEmit cold_be;
        _PyMethodJit_BeInit(&cold_be, m, cold_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
        _PyJitRef cv = _PyMethodJit_BeLoadTpl(&cold_be, 0, _PyJIT_REP_WORD);
        MJBlock *cb = be_block(&cold_be);
        cb->term = MJ_TERM_GEN_RETURN;
        cb->u.gen_return.word = w;
        cb->u.gen_return.value = cv;
        cb->u.gen_return.is_empty = is_empty;
        return m->failed ? -1 : 0;
    }
#endif

    MJBlock *b = be_block(&be);
    b->term = MJ_TERM_GEN_RETURN;
    b->u.gen_return.word = w;
    b->u.gen_return.value = v;
    b->u.gen_return.is_empty = is_empty;
    return m->failed ? -1 : 0;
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
    const _PyCodeExec *init_exec = cfb->callee.exec;
    if (init_exec == NULL || !_PyFunction_IsVersionValid(cfb->func_version)) {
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
    _PyJitRef alloc = _PyMethodJit_BeLoadTpl(&ibe, (uint16_t)alloc_slot, _PyJIT_REP_PTR);
    _PyJitRef tp_ptr2 = _PyMethodJit_BeEmitUnary(
        &ibe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        _PyMethodJit_BeLoadHome(&ibe, leaf->fn_slot));
    _PyJitRef init_ptr2 = _PyMethodJit_BeLoadFieldCached(
        &ibe, tp_ptr2, _PyJIT_FIELD_HeapType_init, _PyJIT_REP_PTR, -1);
    _PyJitRef z64 = _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, 0);
    _PyJitRef zword = _PyMethodJit_BeConst(&ibe, _PyJIT_REP_WORD, 0);
    _PyMethodJit_BeStoreAtOff(&ibe, alloc, 0, z64);
#ifndef _Py_OUT_OF_LINE_MANAGED_WEAKREF
    _PyMethodJit_BeStoreAtOff(
        &ibe, alloc,
        (int64_t)((Py_ssize_t)_PY_INLINE_INST_PRESIZE + MANAGED_DICT_OFFSET),
        z64);
#endif
    _PyJitRef obj = _PyMethodJit_BeEmitBinop(
        &ibe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, alloc,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)_PY_INLINE_INST_PRESIZE));
    /* ob_refcnt = 2 (one for *home, one for child->slots[0]); reftotal += 2
     * (1 inside freelist/mi_heap pop + 1 here). */
    int64_t rc_gc2 = mj_pack_refcnt_full(2, _Py_OBJ_HAVE_GC);
    _PyMethodJit_BeInitField(
        &ibe, obj, _PyJIT_FIELD_Object_refcnt_full, -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, rc_gc2));
    be_emit_inc_reftotal(&ibe);
    /* Transfer *home's owned reference to tp directly into obj->ob_type. */
    _PyMethodJit_BeInitField(&ibe, obj, _PyJIT_FIELD_Object_type, -1, tp_ptr2);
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

    _PyJitRef self_w = _PyMethodJit_BeEmitUnary(
        &ibe, _PyJIT_OP_val_FromObject, _PyJIT_REP_WORD, obj);
    _PyMethodJit_BeStoreHome(&ibe, leaf->fn_slot, self_w);

    _PyJitRef tstate = _PyMethodJit_BeThread(&ibe);
    _PyJitRef frame = _PyMethodJit_BeFrame(&ibe);
    _PyJitRef child = be_emit_frame_allocate(
        &ibe, tstate, leaf->nslots, 1 + leaf->nargs, leaf->init_exec);
    _PyJitRef init_w = _PyMethodJit_BeEmitUnary(
        &ibe, _PyJIT_OP_val_FromObject, _PyJIT_REP_WORD, init_ptr2);
    _PyJitRef init_dup = _PyMethodJit_BeDup(&ibe, init_w);
    _PyJitRef code_ref = _PyMethodJit_BeConst(
        &ibe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)leaf->init_exec->code);
    _PyJitRef words_ref = _PyMethodJit_BeConst(
        &ibe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)leaf->init_exec->words);
    _PyMethodJit_BeInitChildFrameHeader(
        &ibe, child, frame, code_ref, words_ref, init_dup, 0);

    _PyMethodJit_BeInitField(&ibe, child, _PyJIT_FIELD_Frame_slots, 0, self_w);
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
            &ibe, child, _PyJIT_FIELD_Frame_slots, (int64_t)(1 + i), v);
    }

    _PyMethodJit_BeStoreTpl(&ibe, (uint16_t)ok_pslot, child);
    /* Caller try_inline_push_init reserved 2 tpl slots (alloc_slot + obj_slot here). */
    int16_t obj_slot = special_alloc_tpl(m, next_slot);
    _PyMethodJit_BeStoreTpl(&ibe, (uint16_t)obj_slot, obj);
    if (_PyMethodSpecial_EmitGcTrackFreshTo(&ibe, obj, (uint16_t)obj_slot, ok_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

static int
try_inline_push_init(const MJInlineSite *site, uint16_t *next_slot,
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
    if (ok_pslot < 0 || be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 24 ||
        *next_slot + 2u > MJ_EBB_MAX_TPL) {
        return 0;
    }
    MJPushInitLeaf leaf;
    if (!push_init_classify_leaf(site, be, args[2], fh, &leaf)) {
        return 0;
    }

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    _PyMethodJit_BePublishIp(&fbe);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_call_PushInit;
    fb_blk->u.cases.call_nargs = 4;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_call_PushInit);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = _PyMethodJit_BeThread(&fbe);
    fb_blk->u.cases.call_args[1] = _PyMethodJit_BeFrame(&fbe);
    fb_blk->u.cases.call_args[2] = site_load_slot(site, &fbe, leaf.fn_slot);
    fb_blk->u.cases.call_args[3] = _PyMethodJit_BeConst(
        &fbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&site->words[site->word_idx]);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    fb_blk->u.cases.payload_slot[0] = ok_pslot;
    fb_blk->u.cases.payload_slot[1] = err_pslot;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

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
    _PyJitRef tp_ptr = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[2]);
    _PyJitRef cur_tver = _PyMethodJit_BeLoadFieldCached(
        be, tp_ptr, _PyJIT_FIELD_Type_version, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, cur_tver,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)leaf.tp_ver),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef tflags = _PyMethodJit_BeLoadFieldCached(
        be, tp_ptr, _PyJIT_FIELD_Type_flags, _PyJIT_REP_I64, -1);
    _PyJitRef has_iv = be_arith_i64(
        be, _PyJIT_OP_arith_And, tflags,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)Py_TPFLAGS_INLINE_VALUES));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, has_iv,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef init_ptr = _PyMethodJit_BeLoadFieldCached(
        be, tp_ptr, _PyJIT_FIELD_HeapType_init, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, init_ptr,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0), fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cur_iver = _PyMethodJit_BeLoadFieldCached(
        be, init_ptr, _PyJIT_FIELD_Function_version, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, cur_iver,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)leaf.init_ver),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef keys_ptr = _PyMethodJit_BeLoadAtOff(
        be, tp_ptr, (int64_t)offsetof(PyHeapTypeObject, ht_cached_keys),
        _PyJIT_REP_PTR);
    _PyJitRef usable = _PyMethodJit_BeLoadFieldCached(
        be, keys_ptr, _PyJIT_FIELD_DictKeys_usable, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, usable,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef nent = _PyMethodJit_BeLoadFieldCached(
        be, keys_ptr, _PyJIT_FIELD_DictKeys_nentries, _PyJIT_REP_I64, -1);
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
    int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (init_bid < 0) {
        return -1;
    }
    /* Function entry reserved 2 tpl slots (alloc_slot here + obj_slot in emit_push_init_body). */
    int16_t alloc_slot = special_alloc_tpl(m, next_slot);
    if (_PyMethodSpecial_EmitFreelistOrMiHeapPop(
            m, site->py_word, be->frame_phase, be, fl_off, mi_heap_id,
            bucket_bytes, 1, alloc_slot, init_bid, fallback_bid) < 0) {
        return -1;
    }
    return emit_push_init_body(site, next_slot, be->frame_phase, &leaf,
                               alloc_slot, init_bid, ok_bid, ok_pslot);
}
#else
static int
try_inline_push_init(const MJInlineSite *site, uint16_t *next_slot,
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
    if (fn_slot >= 0 && fn_slot < 64 && m->cfunc_ml_hint[fn_slot] != NULL) {
        hint_ml = m->cfunc_ml_hint[fn_slot];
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
                be, fn_obj, _PyJIT_FIELD_CFunction_ml, _PyJIT_REP_PTR, -1);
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
                be, fn_obj, _PyJIT_FIELD_CFunction_self, _PyJIT_REP_WORD, -1);
            uint16_t call_op = (uint16_t)(_PyJIT_OP_call_CValue0 + nargs);
            MJBlock *b = be_block(be);
            b->term = MJ_TERM_CASES;
            b->u.cases.call_op = call_op;
            b->u.cases.call_nargs = 2 + nargs;
            b->u.cases.ncases = 2;
            b->u.cases.drain_after = site_needs_drain(site, call_op);
            b->u.cases.call_out_slot = _PyJIT_NO_REF;
            b->u.cases.call_args[0] = meth;
            b->u.cases.call_args[1] = self_v;
            for (int i = 0; i < nargs; i++) {
                b->u.cases.call_args[2 + i] = _PyMethodJit_BeLoadHome(be, arg_slots[i]);
            }
            b->succ[0] = ok_bid;
            b->succ[1] = err_bid;
            b->u.cases.payload_slot[0] = ok_pslot;
            b->u.cases.payload_slot[1] = err_pslot;
            b->u.cases.second_slot[0] = -1;
            b->u.cases.second_slot[1] = -1;
            return 0;
        }
    }
    _PyJitRef ml = _PyMethodJit_BeLoadFieldCached(
        be, fn_obj, _PyJIT_FIELD_CFunction_ml, _PyJIT_REP_PTR, -1);
    _PyJitRef raw_flags = _PyMethodJit_BeLoadFieldCached(
        be, ml, _PyJIT_FIELD_MethodDef_flags, _PyJIT_REP_I64, -1);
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
        be, ml, _PyJIT_FIELD_MethodDef_meth, _PyJIT_REP_PTR, -1);
    _PyJitRef self_v = _PyMethodJit_BeLoadFieldCached(
        be, fn_obj, _PyJIT_FIELD_CFunction_self, _PyJIT_REP_WORD, -1);

    uint16_t call_op = (uint16_t)(_PyJIT_OP_call_CValue0 + nargs);
    MJBlock *b = be_block(be);
    b->term = MJ_TERM_CASES;
    b->u.cases.call_op = call_op;
    b->u.cases.call_nargs = 2 + nargs;
    b->u.cases.ncases = 2;
    b->u.cases.drain_after = site_needs_drain(site, call_op);
    b->u.cases.call_out_slot = _PyJIT_NO_REF;
    b->u.cases.call_args[0] = meth;
    b->u.cases.call_args[1] = self_v;
    for (int i = 0; i < nargs; i++) {
        b->u.cases.call_args[2 + i] = _PyMethodJit_BeLoadHome(be, arg_slots[i]);
    }
    b->succ[0] = ok_bid;
    b->succ[1] = err_bid;
    b->u.cases.payload_slot[0] = ok_pslot;
    b->u.cases.payload_slot[1] = err_pslot;
    b->u.cases.second_slot[0] = -1;
    b->u.cases.second_slot[1] = -1;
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
    _PyJitRef self_is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, self_v);
    if (_PyMethodJit_BeEmitGuard(be, self_is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef self_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, self_v);
    _PyJitRef self_tp = _PyMethodJit_BeLoadFieldCached(
        be, self_obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef d_type = _PyMethodJit_BeLoadFieldCached(
        be, fn_obj, _PyJIT_FIELD_MethodDescr_d_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, self_tp, d_type, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ml = _PyMethodJit_BeLoadFieldCached(
        be, fn_obj, _PyJIT_FIELD_MethodDescr_method, _PyJIT_REP_PTR, -1);
    _PyJitRef raw_flags = _PyMethodJit_BeLoadFieldCached(
        be, ml, _PyJIT_FIELD_MethodDef_flags, _PyJIT_REP_I64, -1);
    _PyJitRef call_flags = be_arith_i64(
        be, _PyJIT_OP_arith_And, raw_flags,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_Py_METH_CALL_FLAGS));
    _PyJitRef has_mv = be_arith_i64(
        be, _PyJIT_OP_arith_And, call_flags,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)METH_VALUE));
    _PyJitRef is_mv = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        has_mv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));

    int32_t mv_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (mv_bid < 0) {
        return -1;
    }
    int32_t classic_bid = fallback_bid;
    if (nargs <= 1) {
        classic_bid = _PyMethodJit_NewBlock(m, -1, 0);
        if (classic_bid < 0) {
            return -1;
        }
    }
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = is_mv;
    be_block(be)->succ[0] = mv_bid;
    be_block(be)->succ[1] = classic_bid;

    int fn_slot = (int)IR_B(site->words[site->word_idx]);
    {
        MJBlockEmit mbe;
        _PyMethodJit_BeInit(&mbe, m, mv_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef m_fn = _PyMethodJit_BeEmitUnary(
            &mbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
            _PyMethodJit_BeLoadHome(&mbe, fn_slot));
        _PyJitRef m_ml = _PyMethodJit_BeLoadFieldCached(
            &mbe, m_fn, _PyJIT_FIELD_MethodDescr_method, _PyJIT_REP_PTR, -1);
        _PyJitRef m_raw = _PyMethodJit_BeLoadFieldCached(
            &mbe, m_ml, _PyJIT_FIELD_MethodDef_flags, _PyJIT_REP_I64, -1);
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
            &mbe, m_ml, _PyJIT_FIELD_MethodDef_meth, _PyJIT_REP_PTR, -1);
        uint16_t call_op = (uint16_t)(_PyJIT_OP_call_CValue0 + nargs);
        MJBlock *mb = be_block(&mbe);
        mb->term = MJ_TERM_CASES;
        mb->u.cases.call_op = call_op;
        mb->u.cases.call_nargs = 2 + nargs;
        mb->u.cases.ncases = 2;
        mb->u.cases.drain_after = site_needs_drain(site, call_op);
        mb->u.cases.call_out_slot = _PyJIT_NO_REF;
        mb->u.cases.call_args[0] = meth;
        mb->u.cases.call_args[1] = _PyMethodJit_BeLoadHome(&mbe, self_slot);
        for (int i = 0; i < nargs; i++) {
            mb->u.cases.call_args[2 + i] = _PyMethodJit_BeLoadHome(&mbe, arg_slots[i]);
        }
        mb->succ[0] = ok_bid;
        mb->succ[1] = err_bid;
        mb->u.cases.payload_slot[0] = ok_pslot;
        mb->u.cases.payload_slot[1] = err_pslot;
        mb->u.cases.second_slot[0] = -1;
        mb->u.cases.second_slot[1] = -1;
    }

    if (nargs <= 1) {
        MJBlockEmit cbe;
        _PyMethodJit_BeInit(&cbe, m, classic_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef c_fn = _PyMethodJit_BeEmitUnary(
            &cbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
            _PyMethodJit_BeLoadHome(&cbe, fn_slot));
        _PyJitRef c_ml = _PyMethodJit_BeLoadFieldCached(
            &cbe, c_fn, _PyJIT_FIELD_MethodDescr_method, _PyJIT_REP_PTR, -1);
        _PyJitRef c_raw = _PyMethodJit_BeLoadFieldCached(
            &cbe, c_ml, _PyJIT_FIELD_MethodDef_flags, _PyJIT_REP_I64, -1);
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
            &cbe, c_ml, _PyJIT_FIELD_MethodDef_meth, _PyJIT_REP_PTR, -1);
        uint16_t call_op = (nargs == 0)
            ? _PyJIT_OP_call_MethodDescrNoargs
            : _PyJIT_OP_call_MethodDescrO;
        MJBlock *cb = be_block(&cbe);
        cb->term = MJ_TERM_CASES;
        cb->u.cases.call_op = call_op;
        cb->u.cases.call_nargs = (nargs == 0) ? 3 : 4;
        cb->u.cases.ncases = 2;
        cb->u.cases.drain_after = site_needs_drain(site, call_op);
        cb->u.cases.call_out_slot = _PyJIT_NO_REF;
        cb->u.cases.call_args[0] = _PyMethodJit_BeThread(&cbe);
        cb->u.cases.call_args[1] = meth;
        cb->u.cases.call_args[2] = _PyMethodJit_BeLoadHome(&cbe, self_slot);
        if (nargs == 1) {
            cb->u.cases.call_args[3] = _PyMethodJit_BeLoadHome(&cbe, arg_slots[0]);
        }
        cb->succ[0] = ok_bid;
        cb->succ[1] = err_bid;
        cb->u.cases.payload_slot[0] = ok_pslot;
        cb->u.cases.payload_slot[1] = err_pslot;
        cb->u.cases.second_slot[0] = -1;
        cb->u.cases.second_slot[1] = -1;
    }
    return 0;
}

static int
try_inline_call_native(const MJInlineSite *site, MJBlockEmit *be,
                       const _PyJitRef *args, const _PyFbHeader *fh,
                       int32_t ok_bid, int16_t ok_pslot,
                       int32_t err_bid, int16_t err_pslot)
{
    MJMethod *m = site->m;
    if (site->ic != NULL || ok_pslot < 0 || be_block(be)->is_cold ||
        fh == NULL ||
        (fh->state != FB_MONO && fh->state != FB_POLY && fh->state != FB_MEGA) ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 10) {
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

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    {
        MJBlockEmit fbe;
        _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
        MJBlock *fb = be_block(&fbe);
        fb->term = MJ_TERM_CASES;
        fb->u.cases.call_op = _PyJIT_OP_call_Native;
        fb->u.cases.call_nargs = 4;
        fb->u.cases.ncases = 2;
        fb->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_call_Native);
        fb->u.cases.call_out_slot = _PyJIT_NO_REF;
        fb->u.cases.call_args[0] = _PyMethodJit_BeThread(&fbe);
        fb->u.cases.call_args[1] = _PyMethodJit_BeFrame(&fbe);
        fb->u.cases.call_args[2] = _PyMethodJit_BeLoadHome(&fbe, fn_slot);
        fb->u.cases.call_args[3] = _PyMethodJit_BeConst(
            &fbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)head);
        fb->succ[0] = ok_bid;
        fb->succ[1] = err_bid;
        fb->u.cases.payload_slot[0] = ok_pslot;
        fb->u.cases.payload_slot[1] = err_pslot;
        fb->u.cases.second_slot[0] = -1;
        fb->u.cases.second_slot[1] = -1;
    }

    _PyJitRef rc_ok = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_frame_RecursionClear, _PyJIT_REP_BOOL, args[0]);
    if (_PyMethodJit_BeEmitGuard(be, rc_ok, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef fn_v = args[2];
    _PyJitRef fn_is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, fn_v);
    if (_PyMethodJit_BeEmitGuard(be, fn_is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef fn_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, fn_v);
    _PyJitRef fn_tp = _PyMethodJit_BeLoadFieldCached(
        be, fn_obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);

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
        int32_t cf_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t md_bid = _PyMethodJit_NewBlock(m, -1, 0);
        if (cf_bid < 0 || md_bid < 0) {
            return -1;
        }
        _PyJitRef is_cf = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, fn_tp,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)&PyCFunction_Type));
        be_block(be)->term = MJ_TERM_BRANCH;
        be_block(be)->u.branch.cond = is_cf;
        be_block(be)->succ[0] = cf_bid;
        be_block(be)->succ[1] = md_bid;

        {
            MJBlockEmit cbe;
            _PyMethodJit_BeInit(&cbe, m, cf_bid, site->py_word, be->frame_phase, NULL);
            _PyJitRef c_obj = _PyMethodJit_BeEmitUnary(
                &cbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
                _PyMethodJit_BeLoadHome(&cbe, fn_slot));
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
            _PyJitRef m_obj = _PyMethodJit_BeEmitUnary(
                &mbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
                _PyMethodJit_BeLoadHome(&mbe, fn_slot));
            _PyJitRef m_tp = _PyMethodJit_BeLoadFieldCached(
                &mbe, m_obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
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
    _PyJitRef self_present = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, s0);
    int32_t with_self_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t no_self_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (with_self_bid < 0 || no_self_bid < 0) {
        return -1;
    }
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = self_present;
    be_block(be)->succ[0] = with_self_bid;
    be_block(be)->succ[1] = no_self_bid;

    int nargs = operands - 1;  /* 0, 1, or 2 */
    {
        MJBlockEmit wbe;
        _PyMethodJit_BeInit(&wbe, m, with_self_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef w_obj = _PyMethodJit_BeEmitUnary(
            &wbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
            _PyMethodJit_BeLoadHome(&wbe, fn_slot));
        _PyJitRef w_tp = _PyMethodJit_BeLoadFieldCached(
            &wbe, w_obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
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
        _PyJitRef n_obj = _PyMethodJit_BeEmitUnary(
            &nbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
            _PyMethodJit_BeLoadHome(&nbe, fn_slot));
        _PyJitRef n_tp = _PyMethodJit_BeLoadFieldCached(
            &nbe, n_obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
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
    const _PyJitIR *ebb_ir = (ebb_be != NULL) ? be_block(ebb_be)->ir : NULL;

    if (ebb != NULL && fn_slot >= 0 && fn_slot < MJ_EBB_MAX_SLOTS) {
        if (fn_slot < (int)ebb->nslots_used &&
            ebb->slot_val[fn_slot] != _PyJIT_NO_REF && ebb_ir != NULL &&
            ebb->slot_val[fn_slot] < ebb_ir->nins &&
            ebb_ir->ins[ebb->slot_val[fn_slot]].op == _PyJIT_OP_trace_Const &&
            ebb_ir->ins[ebb->slot_val[fn_slot]].rep == _PyJIT_REP_WORD)
        {
            out->cf_word = ebb_ir->ins[ebb->slot_val[fn_slot]].imm;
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
                 (out->hint_builtin ? m->builtins_cell : m->globals_cell) == NULL))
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
        if ((src_slot < 0 || src_slot >= 64 || m->cfunc_ml_hint[src_slot] == NULL) &&
            ebb != NULL && ebb_ir != NULL && fn_slot >= 0 &&
            fn_slot < (int)ebb->nslots_used &&
            ebb->slot_val[fn_slot] != _PyJIT_NO_REF)
        {
            _PyJitRef r = ebb->slot_val[fn_slot];
            if (r < ebb_ir->nins && ebb_ir->ins[r].op == _PyJIT_OP_own_Dup &&
                ebb_ir->ins[r].nargs == 1)
            {
                r = _PyJitIR_Operands(ebb_ir, &ebb_ir->ins[r])[0];
            }
            if (r < ebb_ir->nins &&
                ebb_ir->ins[r].op == _PyJIT_OP_obj_LoadField &&
                ebb_ir->ins[r].field == _PyJIT_FIELD_Frame_slots &&
                ebb_ir->ins[r].imm >= 0 && ebb_ir->ins[r].imm < 64)
            {
                src_slot = (int)ebb_ir->ins[r].imm;
            }
        }
        if (src_slot >= 0 && src_slot < 64) {
            out->ml = m->cfunc_ml_hint[src_slot];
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
        m->blocks[wc->entry_bid].is_cold ||
        m->blocks[wc->entry_bid].nguards >= MJ_MAX_BLOCK_GUARDS - 12)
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

    int32_t miss_bid = _PyMethodJit_GetMissBlock(m, wc->w);
    if (miss_bid < 0) {
        return -1;
    }
    int32_t fallback_bid = miss_bid;

    MJBlockEmit be;
    MJEbbState local_ebb;
    if (ebb_be != NULL) {
        be = *ebb_be;
        be.py_word = wc->w;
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
        _PyJitRef present = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, s0);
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
        _PyJitRef fn_is_obj = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, fn_v);
        if (_PyMethodJit_BeEmitGuard(&be, fn_is_obj, fallback_bid) < 0) {
            return -1;
        }
        fn_obj = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, fn_v);
        _PyJitRef fn_tp = _PyMethodJit_BeLoadFieldCached(
            &be, fn_obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, fn_tp,
                         _PyMethodJit_BeConst(
                             &be, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyCFunction_Type),
                         fallback_bid) < 0)
        {
            return -1;
        }
        _PyJitRef loaded_ml = _PyMethodJit_BeLoadFieldCached(
            &be, fn_obj, _PyJIT_FIELD_CFunction_ml, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, loaded_ml,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)tgt.ml),
                         fallback_bid) < 0)
        {
            return -1;
        }
    }

    _PyJitRef rc_ok = _PyMethodJit_BeEmitOp(
        &be, _PyJIT_OP_trace_CStackOk, _PyJIT_REP_BOOL, 0, 0, NULL, 0);
    if (_PyMethodJit_BeEmitGuard(&be, rc_ok, miss_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BePublishIp(&be);

    MJBlock *b = be_block(&be);
    b->term = MJ_TERM_CASES;
    b->u.cases.call_op = call_op;
    b->u.cases.ncases = 2;
    b->u.cases.drain_after = (uint8_t)_PyMethodPlan_NeedsDrainAfter(call_op);
    b->u.cases.call_out_slot = _PyJIT_NO_REF;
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
                &be, fn_obj, _PyJIT_FIELD_CFunction_self, _PyJIT_REP_WORD, -1);
        }
        b->u.cases.call_nargs = (uint8_t)(2 + arg_n);
        b->u.cases.call_args[0] = meth_r;
        b->u.cases.call_args[1] = self_r;
        for (int i = 0; i < arg_n; i++) {
            int aslot = _PyIR_CallOperand(head, arg_base + i);
            b->u.cases.call_args[2 + i] = _PyMethodJit_BeLoadHome(&be, aslot);
        }
    }
    else {
        b->u.cases.call_nargs = 4;
        b->u.cases.call_args[0] = _PyMethodJit_BeThread(&be);
        b->u.cases.call_args[1] = _PyMethodJit_BeFrame(&be);
        b->u.cases.call_args[2] = fn_v;
        b->u.cases.call_args[3] = _PyMethodJit_BeConst(
            &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)head);
    }
    b->succ[0] = wc->tb_block[result_bi];
    b->succ[1] = wc->tb_block[failed_bi];
    b->u.cases.payload_slot[0] = ok_pslot;
    b->u.cases.payload_slot[1] = err_pslot;
    b->u.cases.second_slot[0] = -1;
    b->u.cases.second_slot[1] = -1;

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

static int
try_inline_slot_truth_deque(const MJInlineSite *site, uint16_t *next_slot,
                            MJBlockEmit *be, const _PyJitRef *args,
                            const _PyFbHeader *fh, const int32_t *succ)
{
    if (fh == NULL || fh->kind != FB_UNARY ||
        be_block(be)->is_cold ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 8 ||
        *next_slot + 1u > MJ_EBB_MAX_TPL) {
        return 0;
    }
    const _PyFbUnary *ufb = (const _PyFbUnary *)fh;
    _PyCollectionsDequeAppendInfo dq;
    if (ufb->type_version == 0 ||
        !_PyCollections_GetDequeAppendInfo(_PyInterpreterState_GET(), &dq) ||
        ufb->type_version != dq.deque_type_version) {
        return 0;
    }
    MJMethod *m = site->m;
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    /* Enclosing entry check reserved 1 tpl slot (*next_slot + 1u <= MJ_EBB_MAX_TPL). */
    uint16_t v_slot = (uint16_t)special_alloc_tpl(m, next_slot);
    _PyMethodJit_BeStoreTpl(be, v_slot, args[0]);

    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef fv = _PyMethodJit_BeLoadTpl(&fbe, v_slot, _PyJIT_REP_WORD);
    MJBlock *fb = be_block(&fbe);
    fb->term = MJ_TERM_CASES;
    fb->u.cases.call_op = _PyJIT_OP_val_SlotTruth;
    fb->u.cases.call_nargs = 1;
    fb->u.cases.ncases = 3;
    fb->u.cases.drain_after = (site->ic == NULL)
        ? (uint8_t)_PyMethodPlan_NeedsDrainAfter(_PyJIT_OP_val_SlotTruth) : 0;
    fb->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb->u.cases.call_args[0] = fv;
    for (int ci = 0; ci < 3; ci++) {
        fb->succ[ci] = succ[ci];
        fb->u.cases.payload_slot[ci] = -1;
        fb->u.cases.second_slot[ci] = -1;
    }

    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[0]);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef tv = _PyMethodJit_BeLoadFieldCached(
        be, tp, _PyJIT_FIELD_Type_version, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tv,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)dq.deque_type_version),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef sz = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_VarObject_size, _PyJIT_REP_I64, -1);
    _PyJitRef nz = be_cmp_bool(
        be, _PyJIT_OP_arith_Ne, sz,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    MJBlock *b = be_block(be);
    b->term = MJ_TERM_BRANCH;
    b->u.branch.cond = nz;
    b->succ[0] = succ[0];
    b->succ[1] = succ[1];
    return m->failed ? -1 : 1;
}

int
_PyMethodJit_TryInlineCasesOp(const MJInlineSite *site, uint16_t *next_slot,
                              MJBlockEmit *be, uint16_t call_op,
                              const _PyJitRef *args, int nargs, int ncases,
                              const _PyFbHeader *fh, const int32_t *succ,
                              const int16_t *pslot, const int16_t *sslot)
{
    int crc = _PyMethodSpecial_TryInlineContainerCases(
        site, next_slot, be, call_op, args, nargs, ncases, fh, succ, pslot);
    if (crc != 0) {
        return crc;
    }
    if (call_op == _PyJIT_OP_val_SlotTruth && ncases == 3 && nargs == 1) {
        int trc = try_inline_slot_truth_deque(site, next_slot, be, args, fh, succ);
        if (trc != 0) {
            return trc;
        }
    }
    if (call_op == _PyJIT_OP_call_PushInit && ncases == 2 && nargs == 4) {
        return try_inline_push_init(site, next_slot, be, args, fh,
                                    succ[0], pslot[0], succ[1], pslot[1]);
    }
    int irc = _PyMethodSpecial_TryDispatchBuiltinIntrinsic(
        site, next_slot, be, call_op, args, nargs, ncases, fh, succ, pslot);
    if (irc != 0) {
        return irc;
    }
    if (site->m->tier == MJ_TIER_BASELINE) {
        return 0;
    }
    if (call_op == _PyJIT_OP_call_Native && ncases == 2 && nargs == 4) {
        return try_inline_call_native(site, be, args, fh,
                                      succ[0], pslot[0], succ[1], pslot[1]);
    }
    if (call_op == _PyJIT_OP_obj_ValueGetattr && ncases == 2 && nargs == 2) {
        return _PyMethodSpecial_TryInlineGetattrL1(site, next_slot, be, args, fh,
                                     succ[0], pslot[0],
                                     succ[1], pslot[1], sslot[1]);
    }
    if (call_op == _PyJIT_OP_obj_ValueGetmethod && ncases == 2 && nargs == 3) {
        return _PyMethodSpecial_TryInlineGetmethodL1(site, next_slot, be, args, fh,
                                       succ[0], pslot[0], sslot[0],
                                       succ[1], pslot[1], sslot[1]);
    }
    if (call_op == _PyJIT_OP_obj_ValueSetattr && ncases == 2 && nargs == 3) {
        return _PyMethodSpecial_TryInlineSetattrL1(site, next_slot, be, args, fh,
                                     succ[0], pslot[0], sslot[0],
                                     succ[1], pslot[1], sslot[1]);
    }
    if (call_op == _PyJIT_OP_obj_StoreHintedLocked && ncases == 2 && nargs == 4) {
        return _PyMethodSpecial_TryInlineStoreHinted(site, next_slot, be, args, fh,
                                                     succ[0], pslot[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_obj_SuperLookupBuiltinMethod &&
        ncases == 2 && nargs == 5) {
        return _PyMethodSpecial_TryInlineSuperLookup(
            site, next_slot, be, call_op, args, 1,
            succ[0], pslot[0], sslot[0],
            succ[1], pslot[1], sslot[1]);
    }
    if (call_op == _PyJIT_OP_obj_SuperLookupBuiltin &&
        ncases == 2 && nargs == 4) {
        return _PyMethodSpecial_TryInlineSuperLookup(
            site, next_slot, be, call_op, args, 0,
            succ[0], pslot[0], sslot[0],
            succ[1], pslot[1], sslot[1]);
    }
    return 0;
}

static int
expand_call_poly_exact(MJMethod *m, uint32_t w)
{
    int inl = _PyMethodJit_TryInlineCallPoly(m, w);
    if (inl != 0) {
        return inl < 0 ? -1 : 0;
    }
    return _PyMethodJit_ExpandCallPolyExactAt(
        m, w, m->winfo[w].entry_block, 0);
}

static int
expand_unpack_tuple(MJMethod *m, uint32_t w)
{
    return _PyMethodSpecial_ExpandUnpackSeq(m, w, 0);
}

static int
expand_unpack_list(MJMethod *m, uint32_t w)
{
    return _PyMethodSpecial_ExpandUnpackSeq(m, w, 1);
}

static int
expand_binary_generic_fb(MJMethod *m, uint32_t w, int32_t entry_bid,
                         uint8_t force_cold, int32_t due_bid)
{
    return _PyMethodSpecial_ExpandBinaryGeneric(m, w, 0, entry_bid, force_cold, due_bid);
}

static int
expand_add_generic_fb(MJMethod *m, uint32_t w, int32_t entry_bid,
                      uint8_t force_cold, int32_t due_bid)
{
    return _PyMethodSpecial_ExpandBinaryGeneric(m, w, 1, entry_bid, force_cold, due_bid);
}

static int
expand_special_generic_entry(MJMethod *m, uint32_t w, MJSpecialHandler kind)
{
    int32_t due_bid = _PyMethodJit_GetInterpretBlock(m, w);
    if (due_bid < 0) {
        return -1;
    }
    return _PyMethodJit_SpecialDescs[kind].expand_generic(
        m, w, m->winfo[w].entry_block, 0, due_bid);
}

static int
expand_unpack_generic_entry(MJMethod *m, uint32_t w)
{
    return expand_special_generic_entry(m, w, MJ_SPECIAL_UNPACK_GENERIC);
}

static int
expand_binary_generic_entry(MJMethod *m, uint32_t w)
{
    return expand_special_generic_entry(m, w, MJ_SPECIAL_BINARY_GENERIC);
}

static int
expand_add_generic_entry(MJMethod *m, uint32_t w)
{
    return expand_special_generic_entry(m, w, MJ_SPECIAL_ADD_GENERIC);
}

const MJSpecialDesc _PyMethodJit_SpecialDescs[MJ_SPECIAL_COUNT] = {
    [MJ_SPECIAL_NONE] = {
        {0, 0}, MJ_SPCHK_NONE, 0, 0, NULL, NULL,
    },
    [MJ_SPECIAL_JUMP_WARM] = {
        {ROP_HANDLER_Jump_Warm, ROP_HANDLER_Jump_Poll},
        MJ_SPCHK_STATIC_TGT, 0, 0, expand_jump_warm, NULL,
    },
    [MJ_SPECIAL_START_FRAME] = {
        {ROP_HANDLER_Start_Frame, 0},
        MJ_SPCHK_START_FRAME, 0, 0, expand_start_frame, NULL,
    },
    [MJ_SPECIAL_RESUME_POLL] = {
        {ROP_HANDLER_Resume_Poll, ROP_HANDLER_Resume_Warm},
        MJ_SPCHK_NEXT_WORD, 0, 0, expand_resume_poll, NULL,
    },
    [MJ_SPECIAL_CALL_POLY_EXACT] = {
        {ROP_HANDLER_Call_PolyExact, 0},
        MJ_SPCHK_WORD_BOUNDS, 0, 0, expand_call_poly_exact, NULL,
    },
    [MJ_SPECIAL_UNPACK_TUPLE] = {
        {ROP_HANDLER_Unpack_Tuple, 0},
        MJ_SPCHK_UNPACK_COUNT, 0, 0, expand_unpack_tuple, NULL,
    },
    [MJ_SPECIAL_UNPACK_LIST] = {
        {ROP_HANDLER_Unpack_List, 0},
        MJ_SPCHK_UNPACK_COUNT, 0, 0, expand_unpack_list, NULL,
    },
    [MJ_SPECIAL_UNPACK_GENERIC] = {
        {ROP_HANDLER_Unpack_Generic, 0},
        MJ_SPCHK_GENERIC_FALLBACK, 1, 0,
        expand_unpack_generic_entry, _PyMethodSpecial_ExpandUnpackGeneric,
    },
    [MJ_SPECIAL_BINARY_GENERIC] = {
        {ROP_HANDLER_Binary_Generic, 0},
        MJ_SPCHK_GENERIC_FALLBACK, 1, 2,
        expand_binary_generic_entry, expand_binary_generic_fb,
    },
    [MJ_SPECIAL_ADD_GENERIC] = {
        {ROP_HANDLER_Add_Generic, 0},
        MJ_SPCHK_GENERIC_FALLBACK, 1, 1,
        expand_add_generic_entry, expand_add_generic_fb,
    },
    [MJ_SPECIAL_FOR_ITER_GEN] = {
        {ROP_HANDLER_ForIter_Gen, 0},
        MJ_SPCHK_SINGLE_WORD_NEXT, 0, 0, expand_for_iter_gen, NULL,
    },
    [MJ_SPECIAL_SEND_GEN] = {
        {ROP_HANDLER_Send_Gen, 0},
        MJ_SPCHK_SINGLE_WORD_NEXT, 0, 0, expand_send_gen, NULL,
    },
    [MJ_SPECIAL_YIELD] = {
        {ROP_HANDLER_Yield_Ordinary, ROP_HANDLER_YieldFrom_Delegated},
        MJ_SPCHK_SINGLE_WORD_NEXT, 0, 0, expand_yield, NULL,
    },
    [MJ_SPECIAL_RETURN_GENERATOR] = {
        {ROP_HANDLER_Return_Generator, ROP_HANDLER_Return_GeneratorEmpty},
        MJ_SPCHK_WORD_BOUNDS, 0, 0, expand_return_generator, NULL,
    },
};

int
_PyMethodJit_ExpandSpecial(MJMethod *m, uint32_t w, MJSpecialHandler kind)
{
    assert(kind > MJ_SPECIAL_NONE && kind < MJ_SPECIAL_COUNT);
    const MJSpecialDesc *d = &_PyMethodJit_SpecialDescs[kind];
    assert(d->expand != NULL);
    return d->expand(m, w);
}
#endif  /* _PY_JIT_SUPPORTED */
