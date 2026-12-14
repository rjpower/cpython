/* Hand-lowered frame/generator/poly-call/Call.Init specializations and
 * top-level special dispatchers for the method JIT (Python/jit/method/special_calls.c). */

#include "Python.h"
#include "pycore_backoff.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_dict.h"
#include "pycore_feedback.h"
#include "pycore_frame.h"
#include "pycore_freelist_state.h"
#include "pycore_gc.h"
#include "pycore_genobject.h"
#include "pycore_interp_structs.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "jit_ir.h"
#include "pycore_methodobject.h"
#include "pycore_object.h"
#include "pycore_object_alloc.h"
#include "pycore_rop_metadata.h"
#include "pycore_runtime.h"
#include "pycore_typeobject.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "special.h"

/* ---- Special fast lowerings: Jump.Warm and Start.Frame ----------------- */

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

    /* Inline _PyRop_frame_InitImage when nconst <= 12 and there are no freevars */
    if (m->exec->nconst <= 12 && m->code->co_nfreevars == 0 &&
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
            exec->code->_co_exec != exec || exec->words == NULL) {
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
    int32_t way_chk[FB_POLY_SIZE];
    int32_t way_hit[FB_POLY_SIZE];
    if (probe_bid < 0 || push_bid < 0) {
        return -1;
    }
    for (int i = 0; i < nways; i++) {
        way_hit[i] = _PyMethodJit_NewBlock(m, -1, 0);
        way_chk[i] = (i == 0) ? entry_bid : _PyMethodJit_NewBlock(m, -1, 0);
        if (way_hit[i] < 0 || way_chk[i] < 0) {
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
    if (nways > 1) {
        _PyMethodJit_BeStoreTpl(&ebe, 0, ver);
    }
    _PyJitRef eq0 = be_cmp_bool(
        &ebe, _PyJIT_OP_arith_Eq, ver,
        _PyMethodJit_BeConst(&ebe, _PyJIT_REP_I64, (int64_t)ways[0].ver));
    be_block(&ebe)->term = MJ_TERM_BRANCH;
    be_block(&ebe)->u.branch.cond = eq0;
    be_block(&ebe)->succ[0] = way_hit[0];
    be_block(&ebe)->succ[1] = (nways > 1) ? way_chk[1] : probe_bid;

    for (int i = 1; i < nways; i++) {
        MJBlockEmit cbe;
        _PyMethodJit_BeInit(&cbe, m, way_chk[i], w, MJ_FRAME_LIVE, NULL);
        _PyJitRef cv = _PyMethodJit_BeLoadTpl(&cbe, 0, _PyJIT_REP_I64);
        _PyJitRef eqi = be_cmp_bool(
            &cbe, _PyJIT_OP_arith_Eq, cv,
            _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, (int64_t)ways[i].ver));
        be_block(&cbe)->term = MJ_TERM_BRANCH;
        be_block(&cbe)->u.branch.cond = eqi;
        be_block(&cbe)->succ[0] = way_hit[i];
        be_block(&cbe)->succ[1] = (i + 1 < nways) ? way_chk[i + 1] : probe_bid;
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
    pb->term = MJ_TERM_EXIT_DISPATCH;
    pb->u.dispatch.frame = child;
    pb->u.dispatch.pc = _PyJIT_NO_REF;
    pb->u.dispatch.entry_zero = 1;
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
        b->term = MJ_TERM_EXIT_DISPATCH;
        b->u.dispatch.frame = child;
        b->u.dispatch.pc = _PyJIT_NO_REF;
        b->u.dispatch.entry_zero = 1;
    }
    return m->failed ? -1 : 0;
}


/* GetAttr.PointerSlot: single hot block loading *(PyObject **)((char *)o + off)
 * guarded on fb->type_version and non-NULL pointer, converting via val.FromObject. */
static int
expand_getattr_pointer_slot(MJMethod *m, uint32_t w)
{
    _PyIRWord head = m->words[w];
    uint32_t wlen = (uint32_t)_PyIR_WordLength(head);
    int dst_slot = (int)IR_A(head);
    int obj_slot = (int)IR_B(head);
    int obj_local = (head & IR_F_LOCAL_B) != 0;
    const _PyFbAttr *fb = (const _PyFbAttr *)_PyIR_FbEntry(m->words, (uint32_t)IR_D(head));

    int32_t bid = m->winfo[w].entry_block;
    int32_t miss_bid = _PyMethodJit_GetMissBlock(m, w);
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + wlen);
    if (miss_bid < 0 || next_bid < 0) {
        return -1;
    }

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef fb_ptr = _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)fb);
    _PyJitRef zero = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0);

    _PyJitRef want_tv = _PyMethodJit_BeLoadFieldCached(
        &be, fb_ptr, _PyJIT_FIELD_AttrEntry_type_version, _PyJIT_REP_I64, -1);
    _PyJitRef tv_nz = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, want_tv, zero);
    if (_PyMethodJit_BeEmitGuard(&be, tv_nz, miss_bid) < 0) {
        return -1;
    }

    _PyJitRef v = _PyMethodJit_BeLoadHome(&be, obj_slot);
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, v);
    if (_PyMethodJit_BeEmitGuard(&be, is_obj, miss_bid) < 0) {
        return -1;
    }
    _PyJitRef o = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, v);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, o, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef ver = _PyMethodJit_BeLoadFieldCached(
        &be, tp, _PyJIT_FIELD_Type_version, _PyJIT_REP_I64, -1);
    _PyJitRef ver_ok = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, ver, want_tv);
    if (_PyMethodJit_BeEmitGuard(&be, ver_ok, miss_bid) < 0) {
        return -1;
    }

    _PyJitRef off = _PyMethodJit_BeLoadFieldCached(
        &be, fb_ptr, _PyJIT_FIELD_AttrEntry_offset, _PyJIT_REP_I64, -1);
    _PyJitRef slot_ptr = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, o, off);
    _PyJitRef field = _PyMethodJit_BeLoadAtOff(&be, slot_ptr, 0, _PyJIT_REP_PTR);
    _PyJitRef present = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        field, _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, 0));
    if (_PyMethodJit_BeEmitGuard(&be, present, miss_bid) < 0) {
        return -1;
    }

    int32_t pub_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (pub_bid < 0) {
        return -1;
    }
    uint16_t next_slot = 0;
    int16_t res_slot = special_alloc_tpl(m, &next_slot);
    if (_PyMethodSpecial_EmitPointerObjToOwnedValue(
            m, w, MJ_FRAME_LIVE, &next_slot, &be, field,
            pub_bid, res_slot) < 0) {
        return -1;
    }

    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, pub_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef result = _PyMethodJit_BeLoadTpl(&pbe, (uint16_t)res_slot, _PyJIT_REP_WORD);
    _PyJitRef taken_obj = _PyJIT_NO_REF;
    if (!obj_local) {
        taken_obj = _PyMethodJit_BeLoadHome(&pbe, obj_slot);
        _PyMethodJit_BeStoreHome(&pbe, obj_slot,
                                 _PyMethodJit_BeConst(&pbe, _PyJIT_REP_WORD, 0));
    }
    _PyJitRef old_dst = _PyMethodJit_BeLoadHome(&pbe, dst_slot);
    _PyMethodJit_BeStoreHome(&pbe, dst_slot, result);
    if (taken_obj != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(&pbe, taken_obj);
    }
    _PyMethodJit_BeClose(&pbe, old_dst);

    be_block(&pbe)->term = MJ_TERM_JUMP;
    be_block(&pbe)->succ[0] = next_bid;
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

/* ---- Native generator enter, send, yield, and return lowerings --------- */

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
    cb->term = MJ_TERM_EXIT_DISPATCH;
    cb->u.dispatch.frame = child;
    cb->u.dispatch.pc = _PyJIT_NO_REF;
    cb->u.dispatch.entry_zero = 0;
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
    cb->term = MJ_TERM_EXIT_DISPATCH;
    cb->u.dispatch.frame = child;
    cb->u.dispatch.pc = _PyJIT_NO_REF;
    cb->u.dispatch.entry_zero = 0;
    return m->failed ? -1 : 0;
}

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

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, m->winfo[w].entry_block, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef v = _PyMethodJit_BeLoadHome(&be, val_slot);
    if (val_local) {
        v = _PyMethodJit_BeDup(&be, v);
    }
    else {
        _PyMethodJit_BeStoreHome(&be, val_slot, _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0));
    }
    _PyMethodJit_BePublishIp(&be);

    MJBlock *b = be_block(&be);
    b->term = MJ_TERM_GEN_SUSPEND;
    b->u.gen_suspend.word = w;
    b->u.gen_suspend.value = v;
    b->u.gen_suspend.resume_slot = resume_slot;
    b->u.gen_suspend.state = state;
    return m->failed ? -1 : 0;
}

static int
expand_return_generator(MJMethod *m, uint32_t w)
{
    _PyIRWord word = m->words[w];
    int val_slot = (int)IR_A(word);
    int val_local = (word & IR_F_LOCAL_A) != 0;
    uint8_t is_empty = (m->winfo[w].handler == ROP_HANDLER_Return_GeneratorEmpty) ? 1 : 0;

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, m->winfo[w].entry_block, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef v = _PyMethodJit_BeLoadHome(&be, val_slot);
    if (val_local) {
        v = _PyMethodJit_BeDup(&be, v);
    }
    else {
        _PyMethodJit_BeStoreHome(&be, val_slot, _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0));
    }
    _PyMethodJit_BePublishIp(&be);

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
    _PyMethodJit_BeStoreAtOff(
        &ibe, obj, (int64_t)offsetof(PyObject, ob_refcnt_full),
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
    if (ok_pslot < 0 || be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 24) {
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
    static_assert(sizeof(((PyDictKeysObject *)0)->dk_usable) == 4,
                  "Leaf alloc fast path assumes 32-bit dk_usable");
    _PyJitRef usable = _PyMethodJit_BeLoadU32At(
        be, keys_ptr, (int64_t)offsetof(PyDictKeysObject, dk_usable));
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
                           _PyJitRef fn_obj, const int *arg_slots, int nargs,
                           int32_t fallback_bid,
                           int32_t ok_bid, int16_t ok_pslot,
                           int32_t err_bid, int16_t err_pslot)
{
    assert(nargs >= 0 && nargs <= 2);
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
            if (emit_native_cfunc_dispatch(site, be, fn_obj, NULL, 0,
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
            if (emit_native_cfunc_dispatch(site, &cbe, c_obj, op_slots, operands,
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
        if (emit_native_cfunc_dispatch(site, &nbe, n_obj, op_slots + 1, nargs,
                                       fallback_bid, ok_bid, ok_pslot,
                                       err_bid, err_pslot) < 0) {
            return -1;
        }
    }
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
    [MJ_SPECIAL_GETATTR_POINTER_SLOT] = {
        {ROP_HANDLER_GetAttr_PointerSlot, 0},
        MJ_SPCHK_WORD_BOUNDS, 0, 0, expand_getattr_pointer_slot, NULL,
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
