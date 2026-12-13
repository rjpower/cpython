/* Hand-lowered call, builtin, method, attr, and frame/generator
 * specializations for the method JIT (Python/jit/method/special_calls.c). */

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
#include "pycore_global_objects.h"
#include "pycore_interp_structs.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "jit_intrinsics.h"
#include "jit_ir.h"
#include "pycore_long_value.h"
#include "pycore_methodobject.h"
#include "pycore_object.h"
#include "pycore_object_alloc.h"
#include "pycore_pyhash.h"
#include "pycore_rop_bind.h"
#include "pycore_rop_metadata.h"
#include "pycore_runtime.h"
#include "pycore_setobject.h"
#include "pycore_typecache.h"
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
    _PyJitRef dtop = _PyMethodJit_BeLoadAtOff(
        &ebe, tstate, (int64_t)offsetof(PyThreadState, datastack_top),
        _PyJIT_REP_I64);
    _PyJitRef dlim = _PyMethodJit_BeLoadAtOff(
        &ebe, tstate, (int64_t)offsetof(PyThreadState, datastack_limit),
        _PyJIT_REP_I64);
    _PyJitRef avail = _PyMethodJit_BeEmitBinop(
        &ebe, _PyJIT_OP_arith_Sub, _PyJIT_REP_I64, dlim, dtop);
    if (be_guard_cmp(&ebe, _PyJIT_OP_arith_LtU,
                     _PyMethodJit_BeConst(&ebe, _PyJIT_REP_I64, need_bytes),
                     avail, probe_bid) < 0) {
        return -1;
    }

    _PyJitRef ver = _PyMethodJit_BeLoadU32At(
        &ebe, fobj, (int64_t)offsetof(PyFunctionObject, func_version));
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
        _PyJitRef child;
        if (ways[i].nslots <= 16) {
            child = be_emit_inline_frame_allocate(
                &wbe, wtstate, ways[i].nslots, want_operands);
        }
        else {
            _PyJitRef alloc_args[2] = {
                wtstate,
                _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, (int64_t)ways[i].nslots),
            };
            child = _PyMethodJit_BeEmitOp(
                &wbe, _PyJIT_OP_frame_Allocate, _PyJIT_REP_PTR, 0, 0,
                alloc_args, 2);
        }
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
    _PyMethodJit_BeInitField(&pbe, child, _PyJIT_FIELD_Frame_previous, -1, pframe);
    _PyMethodJit_BeInitField(&pbe, child, _PyJIT_FIELD_Frame_funcobj, -1, func);
    _PyMethodJit_BeInitField(&pbe, child, _PyJIT_FIELD_Frame_frame_obj, -1,
                             _PyMethodJit_BeConst(&pbe, _PyJIT_REP_PTR, 0));
    _PyJitRef depth = _PyMethodJit_BeLoadFieldCached(
        &pbe, pframe, _PyJIT_FIELD_Frame_depth, _PyJIT_REP_I64, -1);
    _PyJitRef deeper = be_arith_i64(
        &pbe, _PyJIT_OP_arith_Add, depth,
        _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreAtOff(
        &pbe, child, (int64_t)offsetof(_PyInterpreterFrame, depth), deeper);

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
        int64_t dst_off = (int64_t)offsetof(_PyInterpreterFrame, slots) +
                          (int64_t)i * (int64_t)sizeof(PyValue);
        _PyMethodJit_BeStoreAtOff(&pbe, child, dst_off, arg_v);
    }

    _PyMethodJit_BeInitField(
        &pbe, pframe, _PyJIT_FIELD_Frame_return_slot, -1,
        _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64, (int64_t)dst_slot));
    _PyMethodJit_BeInitField(
        &pbe, pframe, _PyJIT_FIELD_Frame_return_pc, -1,
        _PyMethodJit_BeConst(&pbe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&m->words[w + wlen]));
    _PyMethodJit_BeInitField(
        &pbe, ptstate, _PyJIT_FIELD_Thread_current_frame, -1, child);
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

        _PyJitRef rs_val = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, (int64_t)dst_slot);
        _PyJitRef a_rs[2] = {frame, rs_val};
        _PyJitIns i_rs = {
            .op = _PyJIT_OP_obj_InitField, .rep = _PyJIT_REP_NONE, .nargs = 2,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
            .field = _PyJIT_FIELD_Frame_return_slot, .imm = -1,
        };
        (void)_PyMethodJit_BeEmit(&be, &i_rs, a_rs);

        _PyJitRef next_pc = _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                       (int64_t)(uintptr_t)&m->words[w + wlen]);
        _PyJitRef a_rp[2] = {frame, next_pc};
        _PyJitIns i_rp = {
            .op = _PyJIT_OP_obj_InitField, .rep = _PyJIT_REP_NONE, .nargs = 2,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
            .field = _PyJIT_FIELD_Frame_return_pc, .imm = -1,
        };
        (void)_PyMethodJit_BeEmit(&be, &i_rp, a_rp);

        _PyJitRef a_cf[2] = {tstate, child};
        _PyJitIns i_cf = {
            .op = _PyJIT_OP_obj_InitField, .rep = _PyJIT_REP_NONE, .nargs = 2,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
            .field = _PyJIT_FIELD_Thread_current_frame, .imm = -1,
        };
        (void)_PyMethodJit_BeEmit(&be, &i_cf, a_cf);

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

    _PyJitRef want_tv = _PyMethodJit_BeLoadU32At(
        &be, fb_ptr, (int64_t)offsetof(_PyFbAttr, type_version));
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

    _PyJitRef off = _PyMethodJit_BeLoadU32At(
        &be, fb_ptr, (int64_t)offsetof(_PyFbAttr, offset));
    _PyJitRef slot_ptr = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, o, off);
    _PyJitRef field = _PyMethodJit_BeLoadAtOff(&be, slot_ptr, 0, _PyJIT_REP_PTR);
    _PyJitRef present = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        field, _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, 0));
    if (_PyMethodJit_BeEmitGuard(&be, present, miss_bid) < 0) {
        return -1;
    }

    _PyJitRef item = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_FromObject, _PyJIT_REP_WORD, field);
    _PyJitRef result = _PyMethodJit_BeDup(&be, item);

    _PyJitRef taken_obj = _PyJIT_NO_REF;
    if (!obj_local) {
        taken_obj = v;
        _PyMethodJit_BeStoreHome(&be, obj_slot,
                                 _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0));
    }
    _PyJitRef old_dst = _PyMethodJit_BeLoadHome(&be, dst_slot);
    _PyMethodJit_BeStoreHome(&be, dst_slot, result);
    if (taken_obj != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(&be, taken_obj);
    }
    _PyMethodJit_BeClose(&be, old_dst);

    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = next_bid;
    return m->failed ? -1 : 0;
}

int
_PyMethodJit_ExpandGenericFallback(MJMethod *m, uint32_t w, int generic,
                                   int32_t entry_bid, int32_t raw_miss_bid)
{
    switch (_PyMethodPlan_SpecialHandler((uint16_t)generic)) {
        case MJ_SPECIAL_BINARY_GENERIC:
            return _PyMethodSpecial_ExpandBinaryGeneric(m, w, 0, entry_bid, 1, raw_miss_bid);
        case MJ_SPECIAL_ADD_GENERIC:
            return _PyMethodSpecial_ExpandBinaryGeneric(m, w, 1, entry_bid, 1, raw_miss_bid);
        case MJ_SPECIAL_UNPACK_GENERIC:
            return _PyMethodSpecial_ExpandUnpackGeneric(m, w, entry_bid, 1, raw_miss_bid);
        default:
            Py_UNREACHABLE();
    }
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
    _PyJitRef state = _PyMethodJit_BeLoadU8At(
        &be, obj, (int64_t)offsetof(PyGenObject, gi_frame_state));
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
    _PyMethodJit_BeInitField(&cbe, frame, _PyJIT_FIELD_Frame_return_slot, -1,
                             _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, (int64_t)dst_slot));
    _PyMethodJit_BeInitField(&cbe, frame, _PyJIT_FIELD_Frame_return_pc, -1,
                             _PyMethodJit_BeConst(&cbe, _PyJIT_REP_PTR,
                                                  (int64_t)(uintptr_t)&m->words[w + 1]));
    _PyMethodJit_BeInitField(&cbe, tstate, _PyJIT_FIELD_Thread_current_frame, -1, child);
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
    _PyJitRef state = _PyMethodJit_BeLoadU8At(
        &be, obj, (int64_t)offsetof(PyGenObject, gi_frame_state));
    _PyJitRef claimable = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Lt, _PyJIT_REP_BOOL,
        state, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, (int64_t)_PyGen_CLAIM_BOUND));
    if (_PyMethodJit_BeEmitGuard(&be, claimable, miss_bid) < 0) {
        return -1;
    }
    /* Guard: !(state == FRAME_CREATED && sent != None).
     * state is loaded unsigned (U8) and FRAME_CREATED == 0, so state > 0
     * is exact for state != FRAME_CREATED. */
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
    _PyMethodJit_BeInitField(&cbe, frame, _PyJIT_FIELD_Frame_return_slot, -1,
                             _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, (int64_t)val_slot));
    _PyMethodJit_BeInitField(&cbe, frame, _PyJIT_FIELD_Frame_return_pc, -1,
                             _PyMethodJit_BeConst(&cbe, _PyJIT_REP_PTR,
                                                  (int64_t)(uintptr_t)&m->words[w + 1]));
    _PyMethodJit_BeInitField(&cbe, tstate, _PyJIT_FIELD_Thread_current_frame, -1, child);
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


static int
emit_isinstance_check_false_block(const MJInlineSite *site, MJFramePhase phase,
                                  int32_t check_bid, int a0_slot,
                                  int32_t ok_bid, int16_t ok_pslot,
                                  int32_t fallback_bid)
{
    MJMethod *m = site->m;
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, check_bid, site->py_word, phase, NULL);
    _PyJitRef fx = site_load_slot(site, &cbe, a0_slot);
    _PyJitRef fxo = _PyMethodJit_BeEmitUnary(&cbe, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, fx);
    _PyJitRef ftp = _PyMethodJit_BeLoadFieldCached(&cbe, fxo,
                                                   _PyJIT_FIELD_Object_type,
                                                   _PyJIT_REP_PTR, -1);
    _PyJitRef mro_pri = _PyMethodJit_BeLoadU8At(
        &cbe, ftp, (int64_t)offsetof(PyTypeObject, tp_mro_in_primary));
    _PyJitRef mro_ok = _PyMethodJit_BeEmitBinop(
        &cbe, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        mro_pri, _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(&cbe, mro_ok, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef aflags = _PyMethodJit_BeLoadU8At(
        &cbe, ftp, (int64_t)offsetof(PyTypeObject, _tp_attr_flags));
    _PyJitRef has_oc = _PyMethodJit_BeEmitBinop(
        &cbe, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
        aflags, _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, _Py_TPATTR_OBJECT_CLASS));
    _PyJitRef oc_ok = _PyMethodJit_BeEmitBinop(
        &cbe, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        has_oc, _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(&cbe, oc_ok, fallback_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(&cbe, (uint16_t)ok_pslot,
                            _PyMethodJit_BeConst(&cbe, _PyJIT_REP_WORD,
                                                 (int64_t)_PyValue_Word(PyValue_False)));
    be_block(&cbe)->term = MJ_TERM_JUMP;
    be_block(&cbe)->succ[0] = ok_bid;
    return m->failed ? -1 : 0;
}


static _PyJitRef
be_emit_l1_set_addr(MJBlockEmit *be, _PyJitRef l1, _PyJitRef ver, PyObject *name)
{
    _PyJitRef v_shl = be_arith_i64(
        be, _PyJIT_OP_arith_Shl, ver,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, _Py_TYPECACHE_L1_HASH_VER_SHIFT));
    _PyJitRef v_xor = be_arith_i64(be, _PyJIT_OP_arith_Xor, v_shl, ver);
    _PyJitRef hx = be_arith_i64(
        be, _PyJIT_OP_arith_Xor, v_xor,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                             (int64_t)_PyTypeCache_L1NameHash(name)));
    _PyJitRef prod = be_arith_i64(
        be, _PyJIT_OP_arith_Mul, hx,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_Py_TYPECACHE_L1_HASH_MUL));
    _PyJitRef raw_idx = be_arith_i64(
        be, _PyJIT_OP_arith_Shr, prod,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, _Py_TYPECACHE_L1_HASH_RSHIFT));
    _PyJitRef set_idx = be_arith_i64(
        be, _PyJIT_OP_arith_And, raw_idx,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_Py_TYPECACHE_L1_SET_MASK));
    return be_ptr_at_indexed_off(be, l1, set_idx, _Py_TYPECACHE_L1_SET_SHIFT, 0);
}

static _PyJitRef
be_emit_l1_reload_ver(MJBlockEmit *be, const MJInlineSite *site,
                      int obj_slot, int tp_reload_kind)
{
    _PyJitRef tp;
    if (tp_reload_kind == 2) {
        tp = _PyMethodJit_BeLoadTpl(be, (uint16_t)obj_slot, _PyJIT_REP_PTR);
    }
    else {
        _PyJitRef v = site_load_slot(site, be, obj_slot);
        _PyJitRef o = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, v);
        tp = (tp_reload_kind == 1)
            ? o
            : _PyMethodJit_BeLoadFieldCached(be, o, _PyJIT_FIELD_Object_type,
                                             _PyJIT_REP_PTR, -1);
    }
    return _PyMethodJit_BeLoadU32At(
        be, tp, (int64_t)offsetof(PyTypeObject, tp_version_tag));
}

/* Emit an N-way L1 set probe in `be`, finishing `be` with a jump to
 * `*out_hit_bid` where `*out_entry_slot` holds the matching
 * `struct _type_cache_l1_entry *`.
 * Ways in the first 64B cache line (`0 .. _Py_TYPECACHE_L1_HOT_WAYS - 1`)
 * stay at `be`'s coldness; any overflow ways probe in `.cold` before C
 * `fallback_bid`. All geometry comes symbolically from `pycore_typecache.h`.
 *
 * tp_reload_kind:
 *   0 = reload tp as AsObject(site_load_slot(site, obj_slot))->ob_type
 *   1 = reload tp as AsObject(site_load_slot(site, obj_slot)) (obj is a type)
 *   2 = reload tp from tpl_slot `obj_slot` (PTR)
 */
static int
be_emit_l1_probe(MJMethod *m, uint32_t py_word, MJFramePhase phase,
                      const MJInlineSite *site, uint16_t *next_slot,
                      MJBlockEmit *be, _PyJitRef tp, PyObject *name,
                      int obj_slot, int tp_reload_kind,
                      int32_t fallback_bid,
                      int32_t *out_hit_bid, int16_t *out_entry_slot)
{
    static_assert(_Py_TYPECACHE_L1_WAYS >= 1,
                  "L1 inline probe requires at least 1 way");
    uint8_t base_cold = be_block(be)->is_cold;
    int32_t way_bid[_Py_TYPECACHE_L1_WAYS];
    way_bid[0] = -1;
    for (uint32_t w = 1; w < _Py_TYPECACHE_L1_WAYS; w++) {
        uint8_t w_cold = (w < _Py_TYPECACHE_L1_HOT_WAYS) ? base_cold : 1;
        way_bid[w] = _PyMethodJit_NewBlock(m, -1, w_cold);
        if (way_bid[w] < 0) {
            return -1;
        }
    }
    int32_t hit_bid = _PyMethodJit_NewBlock(m, -1, base_cold);
    if (hit_bid < 0) {
        return -1;
    }
    int16_t entry_slot = special_alloc_tpl(m, next_slot);
    int16_t ver_slot = (_Py_TYPECACHE_L1_HOT_WAYS + 1 < _Py_TYPECACHE_L1_WAYS)
        ? special_alloc_tpl(m, next_slot) : -1;

    _PyJitRef ver = _PyMethodJit_BeLoadU32At(
        be, tp, (int64_t)offsetof(PyTypeObject, tp_version_tag));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, ver,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef interp = _PyMethodJit_BeLoadAtOff(
        be, _PyMethodJit_BeThread(be),
        (int64_t)offsetof(PyThreadState, interp), _PyJIT_REP_PTR);
    _PyJitRef l1 = _PyMethodJit_BeLoadAtOff(
        be, interp, (int64_t)offsetof(PyInterpreterState, types.type_cache_l1),
        _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, l1,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef entry0 = be_emit_l1_set_addr(be, l1, ver, name);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)entry_slot, entry0);

    /* Way 0 probe: on miss jump to Way 1 (or fallback_bid if direct-mapped). */
    int32_t way0_miss = (_Py_TYPECACHE_L1_WAYS > 1) ? way_bid[1] : fallback_bid;
    _PyJitRef e0_ver = _PyMethodJit_BeLoadU32At(
        be, entry0, (int64_t)_Py_TYPECACHE_L1_OFF_VERSION);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, e0_ver, ver, way0_miss) < 0) {
        return -1;
    }
    _PyJitRef e0_name = _PyMethodJit_BeLoadAtOff(
        be, entry0, (int64_t)_Py_TYPECACHE_L1_OFF_NAME,
        _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, e0_name,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)name),
                     way0_miss) < 0) {
        return -1;
    }
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = hit_bid;

    /* Remaining ways 1 .. WAYS-1. */
    for (uint32_t w = 1; w < _Py_TYPECACHE_L1_WAYS; w++) {
        int32_t miss_tgt = (w + 1 < _Py_TYPECACHE_L1_WAYS) ? way_bid[w + 1] : fallback_bid;
        MJBlockEmit wbe;
        _PyMethodJit_BeInit(&wbe, m, way_bid[w], py_word, phase, NULL);
        _PyJitRef w_e0 = _PyMethodJit_BeLoadTpl(&wbe, (uint16_t)entry_slot, _PyJIT_REP_PTR);
        _PyJitRef entry_w = _PyMethodJit_BeEmitBinop(
            &wbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, w_e0,
            _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64,
                                 (int64_t)_Py_TYPECACHE_L1_WAY_OFFSET(w)));
        _PyJitRef w_ver;
        if (ver_slot >= 0 && w > _Py_TYPECACHE_L1_HOT_WAYS) {
            w_ver = _PyMethodJit_BeLoadTpl(&wbe, (uint16_t)ver_slot, _PyJIT_REP_I64);
        }
        else {
            w_ver = be_emit_l1_reload_ver(&wbe, site, obj_slot, tp_reload_kind);
            if (ver_slot >= 0 && w == _Py_TYPECACHE_L1_HOT_WAYS) {
                _PyMethodJit_BeStoreTpl(&wbe, (uint16_t)ver_slot, w_ver);
            }
        }
        _PyJitRef ew_ver = _PyMethodJit_BeLoadU32At(
            &wbe, entry_w, (int64_t)_Py_TYPECACHE_L1_OFF_VERSION);
        if (be_guard_cmp(&wbe, _PyJIT_OP_arith_Eq, ew_ver, w_ver, miss_tgt) < 0) {
            return -1;
        }
        _PyJitRef ew_name = _PyMethodJit_BeLoadAtOff(
            &wbe, entry_w, (int64_t)_Py_TYPECACHE_L1_OFF_NAME,
            _PyJIT_REP_PTR);
        if (be_guard_cmp(&wbe, _PyJIT_OP_arith_Eq, ew_name,
                         _PyMethodJit_BeConst(&wbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)name),
                         miss_tgt) < 0) {
            return -1;
        }
        _PyMethodJit_BeStoreTpl(&wbe, (uint16_t)entry_slot, entry_w);
        be_block(&wbe)->term = MJ_TERM_JUMP;
        be_block(&wbe)->succ[0] = hit_bid;
    }

    *out_hit_bid = hit_bid;
    *out_entry_slot = entry_slot;
    return m->failed ? -1 : 0;
}

static int32_t
emit_isinstance_plain_meta_block(MJMethod *m, uint32_t w, MJFramePhase phase,
                                 uint16_t *next_slot, MJBlockEmit *cbe,
                                 _PyJitRef ctp, int32_t sub_bid,
                                 int32_t fallback_bid)
{
    PyObject *ic_name = &_Py_ID(__instancecheck__);
    PyObject *type_ic = _PyType_LookupRef(&PyType_Type, ic_name);
    if (type_ic == NULL) {
        PyErr_Clear();
        return fallback_bid;
    }
    int64_t ic_word = (int64_t)_PyValue_Word(PyValue_FromObjectBorrow(type_ic));
    Py_DECREF(type_ic);
    if (!_Py_TYPECACHE_CACHEABLE_NAME(ic_name)) {
        return fallback_bid;
    }
    int32_t meta_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (meta_bid < 0) {
        return -1;
    }
    int16_t ctp_slot = special_alloc_tpl(m, next_slot);
    _PyMethodJit_BeStoreTpl(cbe, (uint16_t)ctp_slot, ctp);
    MJBlockEmit mbe;
    _PyMethodJit_BeInit(&mbe, m, meta_bid, w, phase, NULL);
    _PyJitRef meta = _PyMethodJit_BeLoadTpl(&mbe, (uint16_t)ctp_slot, _PyJIT_REP_PTR);
    _PyJitRef mflags = _PyMethodJit_BeLoadAtOff(
        &mbe, meta, (int64_t)offsetof(PyTypeObject, tp_flags), _PyJIT_REP_I64);
    _PyJitRef is_tsub = _PyMethodJit_BeEmitBinop(
        &mbe, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
        mflags, _PyMethodJit_BeConst(&mbe, _PyJIT_REP_I64,
                                     (int64_t)Py_TPFLAGS_TYPE_SUBCLASS));
    _PyJitRef tsub_ok = _PyMethodJit_BeEmitBinop(
        &mbe, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        is_tsub, _PyMethodJit_BeConst(&mbe, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(&mbe, tsub_ok, fallback_bid) < 0) {
        return -1;
    }
    int32_t l1_hit_bid = -1;
    int16_t entry_slot = -1;
    if (be_emit_l1_probe(m, w, phase, NULL, next_slot, &mbe, meta, ic_name,
                              (int)ctp_slot, 2, fallback_bid,
                              &l1_hit_bid, &entry_slot) < 0) {
        return -1;
    }
    MJBlockEmit hbe;
    _PyMethodJit_BeInit(&hbe, m, l1_hit_bid, w, phase, NULL);
    _PyJitRef entry = _PyMethodJit_BeLoadTpl(&hbe, (uint16_t)entry_slot, _PyJIT_REP_PTR);
    _PyJitRef e_val = _PyMethodJit_BeLoadAtOff(
        &hbe, entry, (int64_t)_Py_TYPECACHE_L1_OFF_VALUE,
        _PyJIT_REP_WORD);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_Eq, e_val,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD, ic_word),
                     fallback_bid) < 0) {
        return -1;
    }
    be_block(&hbe)->term = MJ_TERM_JUMP;
    be_block(&hbe)->succ[0] = sub_bid;
    return meta_bid;
}


static int
isinstance_extract_const_types(const MJInlineSite *site, const MJBlockEmit *be,
                               _PyJitRef cls_ref, int a1_slot,
                               PyTypeObject *types[4],
                               int *out_ntypes, int *out_known_type,
                               int64_t *out_hint_word, int *out_from_hint,
                               int *out_hint_builtin, int *out_need_cell)
{
    *out_ntypes = 0;
    *out_known_type = 0;
    *out_hint_word = 0;
    *out_from_hint = 0;
    *out_hint_builtin = 0;
    *out_need_cell = 0;
    int64_t word = 0;
    int from_hint = 0, hint_builtin = 0;
    if (!_PyMethodSpecial_ResolveConstOrHintWord(site, be, cls_ref, a1_slot, &word,
                                    &from_hint, &hint_builtin)) {
        return 0;
    }
    PyValueBorrow cv = { (uintptr_t)word };
    if (!PyValue_IsObject(cv)) {
        return 0;
    }
    PyObject *co = PyValue_AsKnownObjectBorrow(cv);
    if (Py_IS_TYPE(co, &PyType_Type)) {
        PyTypeObject *t = (PyTypeObject *)co;
        if (!from_hint) {
            *out_known_type = 1;
        }
        if ((t->tp_flags & Py_TPFLAGS_IMMUTABLETYPE) &&
            (site->ic == NULL || !_PyValue_PointerOwnsCount(cv)) &&
            t->tp_primary_depth >= 1 &&
            t->tp_primary_depth <= _Py_PRIMARY_SUPERS_DEPTH) {
            types[0] = t;
            *out_ntypes = 1;
            *out_hint_word = word;
            *out_from_hint = from_hint;
            *out_hint_builtin = hint_builtin;
            *out_need_cell = from_hint && !(t->tp_flags & _Py_TPFLAGS_STATIC_BUILTIN);
            return 1;
        }
        return 0;
    }
    if (PyTuple_CheckExact(co)) {
        Py_ssize_t n = PyTuple_GET_SIZE(co);
        if (n < 1 || n > 4) {
            return 0;
        }
        for (Py_ssize_t i = 0; i < n; i++) {
            PyValueBorrow iv = PyTuple_GET_VALUE(co, i);
            if (!PyValue_IsObject(iv)) {
                return 0;
            }
            PyObject *io = PyValue_AsKnownObjectBorrow(iv);
            if (!Py_IS_TYPE(io, &PyType_Type)) {
                return 0;
            }
            PyTypeObject *t = (PyTypeObject *)io;
            if (!(t->tp_flags & Py_TPFLAGS_IMMUTABLETYPE) ||
                (site->ic != NULL && _PyValue_PointerOwnsCount(iv)) ||
                t->tp_primary_depth < 1 ||
                t->tp_primary_depth > _Py_PRIMARY_SUPERS_DEPTH) {
                return 0;
            }
            types[i] = t;
        }
        *out_ntypes = (int)n;
        *out_hint_word = word;
        *out_from_hint = from_hint;
        *out_hint_builtin = hint_builtin;
        *out_need_cell = from_hint;
        return 1;
    }
    return 0;
}

static int
emit_isinstance_nonobj_runtime(const MJInlineSite *site, MJFramePhase phase,
                               uint16_t *next_slot, int32_t nonobj_rt_bid,
                               int a0_slot, int16_t co_slot,
                               int cls_known_type, int32_t true_bid,
                               int32_t false_rt_bid, int32_t fallback_bid)
{
    MJMethod *m = site->m;
    int32_t nonobj_t2_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t nonobj_cls_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t nonobj_int_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t nonobj_flt_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (nonobj_t2_bid < 0 || nonobj_cls_bid < 0 ||
        nonobj_int_bid < 0 || nonobj_flt_bid < 0) {
        return -1;
    }
    int16_t xtp_slot = special_alloc_tpl(m, next_slot);
    MJBlockEmit nbe;
    _PyMethodJit_BeInit(&nbe, m, nonobj_rt_bid, site->py_word, phase, NULL);
    _PyJitRef nx = site_load_slot(site, &nbe, a0_slot);
    _PyJitRef is_int = _PyMethodJit_BeEmitBinop(
        &nbe, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, nx, nx);
    be_block(&nbe)->term = MJ_TERM_BRANCH;
    be_block(&nbe)->u.branch.cond = is_int;
    be_block(&nbe)->succ[0] = nonobj_int_bid;
    be_block(&nbe)->succ[1] = nonobj_flt_bid;

    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, nonobj_int_bid, site->py_word, phase, NULL);
    _PyMethodJit_BeStoreTpl(&ibe, (uint16_t)xtp_slot,
                            _PyMethodJit_BeConst(&ibe, _PyJIT_REP_PTR,
                                                 (int64_t)(uintptr_t)&PyLong_Type));
    be_block(&ibe)->term = MJ_TERM_JUMP;
    be_block(&ibe)->succ[0] = nonobj_cls_bid;

    MJBlockEmit flbe;
    _PyMethodJit_BeInit(&flbe, m, nonobj_flt_bid, site->py_word, phase, NULL);
    _PyMethodJit_BeStoreTpl(&flbe, (uint16_t)xtp_slot,
                            _PyMethodJit_BeConst(&flbe, _PyJIT_REP_PTR,
                                                 (int64_t)(uintptr_t)&PyFloat_Type));
    be_block(&flbe)->term = MJ_TERM_JUMP;
    be_block(&flbe)->succ[0] = nonobj_cls_bid;

    MJBlockEmit ncbe;
    _PyMethodJit_BeInit(&ncbe, m, nonobj_cls_bid, site->py_word, phase, NULL);
    _PyJitRef nco = _PyMethodJit_BeLoadTpl(&ncbe, (uint16_t)co_slot, _PyJIT_REP_PTR);
    _PyJitRef nxtp = _PyMethodJit_BeLoadTpl(&ncbe, (uint16_t)xtp_slot, _PyJIT_REP_PTR);
    if (!cls_known_type) {
        _PyJitRef nctp = _PyMethodJit_BeLoadFieldCached(&ncbe, nco,
                                                        _PyJIT_FIELD_Object_type,
                                                        _PyJIT_REP_PTR, -1);
        _PyJitRef cis_type = _PyMethodJit_BeEmitBinop(
            &ncbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            nctp, _PyMethodJit_BeConst(&ncbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyType_Type));
        if (_PyMethodJit_BeEmitGuard(&ncbe, cis_type, nonobj_t2_bid) < 0) {
            return -1;
        }
    }
    _PyJitRef eq_xtp = _PyMethodJit_BeEmitBinop(
        &ncbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, nco, nxtp);
    _PyJitRef eq_obj = _PyMethodJit_BeEmitBinop(
        &ncbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        nco, _PyMethodJit_BeConst(&ncbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyBaseObject_Type));
    _PyJitRef nhit = _PyMethodJit_BeEmitBinop(
        &ncbe, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, eq_xtp, eq_obj);
    be_block(&ncbe)->term = MJ_TERM_BRANCH;
    be_block(&ncbe)->u.branch.cond = nhit;
    be_block(&ncbe)->succ[0] = true_bid;
    be_block(&ncbe)->succ[1] = false_rt_bid;

    /* Non-object x against runtime 2-tuple (t0, t1) of plain PyType_Type */
    MJBlockEmit nt2be;
    _PyMethodJit_BeInit(&nt2be, m, nonobj_t2_bid, site->py_word, phase, NULL);
    _PyJitRef tco = _PyMethodJit_BeLoadTpl(&nt2be, (uint16_t)co_slot, _PyJIT_REP_PTR);
    _PyJitRef tctp = _PyMethodJit_BeLoadFieldCached(&nt2be, tco,
                                                    _PyJIT_FIELD_Object_type,
                                                    _PyJIT_REP_PTR, -1);
    _PyJitRef is_tup = _PyMethodJit_BeEmitBinop(
        &nt2be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        tctp, _PyMethodJit_BeConst(&nt2be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTuple_Type));
    if (_PyMethodJit_BeEmitGuard(&nt2be, is_tup, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef tsz = _PyMethodJit_BeLoadAtOff(
        &nt2be, tco, (int64_t)offsetof(PyVarObject, ob_size), _PyJIT_REP_I64);
    _PyJitRef is_sz2 = _PyMethodJit_BeEmitBinop(
        &nt2be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        tsz, _PyMethodJit_BeConst(&nt2be, _PyJIT_REP_I64, 2));
    if (_PyMethodJit_BeEmitGuard(&nt2be, is_sz2, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef tv0 = _PyMethodJit_BeLoadAtOff(
        &nt2be, tco, (int64_t)offsetof(PyTupleObject, ob_item), _PyJIT_REP_WORD);
    _PyJitRef tv0_obj = _PyMethodJit_BeEmitUnary(&nt2be, _PyJIT_OP_val_IsObject,
                                                 _PyJIT_REP_BOOL, tv0);
    if (_PyMethodJit_BeEmitGuard(&nt2be, tv0_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef t0 = _PyMethodJit_BeEmitUnary(&nt2be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, tv0);
    _PyJitRef t0tp = _PyMethodJit_BeLoadFieldCached(&nt2be, t0,
                                                    _PyJIT_FIELD_Object_type,
                                                    _PyJIT_REP_PTR, -1);
    _PyJitRef t0_is_tp = _PyMethodJit_BeEmitBinop(
        &nt2be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        t0tp, _PyMethodJit_BeConst(&nt2be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyType_Type));
    if (_PyMethodJit_BeEmitGuard(&nt2be, t0_is_tp, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef tx = _PyMethodJit_BeLoadTpl(&nt2be, (uint16_t)xtp_slot, _PyJIT_REP_PTR);
    _PyJitRef obj_tp = _PyMethodJit_BeConst(&nt2be, _PyJIT_REP_PTR,
                                            (int64_t)(uintptr_t)&PyBaseObject_Type);
    _PyJitRef m0a = _PyMethodJit_BeEmitBinop(&nt2be, _PyJIT_OP_arith_Eq,
                                             _PyJIT_REP_BOOL, t0, tx);
    _PyJitRef m0b = _PyMethodJit_BeEmitBinop(&nt2be, _PyJIT_OP_arith_Eq,
                                             _PyJIT_REP_BOOL, t0, obj_tp);
    _PyJitRef m0 = _PyMethodJit_BeEmitBinop(&nt2be, _PyJIT_OP_arith_Or,
                                            _PyJIT_REP_BOOL, m0a, m0b);
    _PyJitRef m0_no = _PyMethodJit_BeEmitBinop(
        &nt2be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        m0, _PyMethodJit_BeConst(&nt2be, _PyJIT_REP_BOOL, 0));
    if (_PyMethodJit_BeEmitGuard(&nt2be, m0_no, true_bid) < 0) {
        return -1;
    }
    _PyJitRef tv1 = _PyMethodJit_BeLoadAtOff(
        &nt2be, tco, (int64_t)(offsetof(PyTupleObject, ob_item) + sizeof(PyValue)),
        _PyJIT_REP_WORD);
    _PyJitRef tv1_obj = _PyMethodJit_BeEmitUnary(&nt2be, _PyJIT_OP_val_IsObject,
                                                 _PyJIT_REP_BOOL, tv1);
    if (_PyMethodJit_BeEmitGuard(&nt2be, tv1_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef t1 = _PyMethodJit_BeEmitUnary(&nt2be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, tv1);
    _PyJitRef t1tp = _PyMethodJit_BeLoadFieldCached(&nt2be, t1,
                                                    _PyJIT_FIELD_Object_type,
                                                    _PyJIT_REP_PTR, -1);
    _PyJitRef t1_is_tp = _PyMethodJit_BeEmitBinop(
        &nt2be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        t1tp, _PyMethodJit_BeConst(&nt2be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyType_Type));
    if (_PyMethodJit_BeEmitGuard(&nt2be, t1_is_tp, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef m1a = _PyMethodJit_BeEmitBinop(&nt2be, _PyJIT_OP_arith_Eq,
                                             _PyJIT_REP_BOOL, t1, tx);
    _PyJitRef m1b = _PyMethodJit_BeEmitBinop(&nt2be, _PyJIT_OP_arith_Eq,
                                             _PyJIT_REP_BOOL, t1, obj_tp);
    _PyJitRef m1 = _PyMethodJit_BeEmitBinop(&nt2be, _PyJIT_OP_arith_Or,
                                            _PyJIT_REP_BOOL, m1a, m1b);
    be_block(&nt2be)->term = MJ_TERM_BRANCH;
    be_block(&nt2be)->u.branch.cond = m1;
    be_block(&nt2be)->succ[0] = true_bid;
    be_block(&nt2be)->succ[1] = false_rt_bid;
    return m->failed ? -1 : 0;
}

static int
emit_isinstance_tuple2_object(const MJInlineSite *site, MJFramePhase phase,
                              uint16_t *next_slot, int32_t tup2_bid,
                              int16_t co_slot, int16_t tp_slot,
                              int32_t true_bid, int32_t check_false_bid,
                              int32_t fallback_bid)
{
    MJMethod *m = site->m;
    int32_t tup2_sub_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (tup2_sub_bid < 0) {
        return -1;
    }
    int16_t t0_slot = special_alloc_tpl(m, next_slot);
    int16_t t1_slot = special_alloc_tpl(m, next_slot);
    MJBlockEmit t2be;
    _PyMethodJit_BeInit(&t2be, m, tup2_bid, site->py_word, phase, NULL);
    _PyJitRef tco = _PyMethodJit_BeLoadTpl(&t2be, (uint16_t)co_slot, _PyJIT_REP_PTR);
    _PyJitRef tsz = _PyMethodJit_BeLoadAtOff(
        &t2be, tco, (int64_t)offsetof(PyVarObject, ob_size), _PyJIT_REP_I64);
    _PyJitRef is_sz2 = _PyMethodJit_BeEmitBinop(
        &t2be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        tsz, _PyMethodJit_BeConst(&t2be, _PyJIT_REP_I64, 2));
    if (_PyMethodJit_BeEmitGuard(&t2be, is_sz2, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef tv0 = _PyMethodJit_BeLoadAtOff(
        &t2be, tco, (int64_t)offsetof(PyTupleObject, ob_item), _PyJIT_REP_WORD);
    _PyJitRef tv0_obj = _PyMethodJit_BeEmitUnary(&t2be, _PyJIT_OP_val_IsObject,
                                                 _PyJIT_REP_BOOL, tv0);
    if (_PyMethodJit_BeEmitGuard(&t2be, tv0_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef t0 = _PyMethodJit_BeEmitUnary(&t2be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, tv0);
    _PyJitRef t0tp = _PyMethodJit_BeLoadFieldCached(&t2be, t0,
                                                    _PyJIT_FIELD_Object_type,
                                                    _PyJIT_REP_PTR, -1);
    _PyJitRef t0_is_tp = _PyMethodJit_BeEmitBinop(
        &t2be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        t0tp, _PyMethodJit_BeConst(&t2be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyType_Type));
    if (_PyMethodJit_BeEmitGuard(&t2be, t0_is_tp, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef xtp = _PyMethodJit_BeLoadTpl(&t2be, (uint16_t)tp_slot, _PyJIT_REP_PTR);
    _PyJitRef ne0 = _PyMethodJit_BeEmitBinop(&t2be, _PyJIT_OP_arith_Ne,
                                             _PyJIT_REP_BOOL, xtp, t0);
    if (_PyMethodJit_BeEmitGuard(&t2be, ne0, true_bid) < 0) {
        return -1;
    }
    _PyJitRef tv1 = _PyMethodJit_BeLoadAtOff(
        &t2be, tco, (int64_t)(offsetof(PyTupleObject, ob_item) + sizeof(PyValue)),
        _PyJIT_REP_WORD);
    _PyJitRef tv1_obj = _PyMethodJit_BeEmitUnary(&t2be, _PyJIT_OP_val_IsObject,
                                                 _PyJIT_REP_BOOL, tv1);
    if (_PyMethodJit_BeEmitGuard(&t2be, tv1_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef t1 = _PyMethodJit_BeEmitUnary(&t2be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, tv1);
    _PyJitRef t1tp = _PyMethodJit_BeLoadFieldCached(&t2be, t1,
                                                    _PyJIT_FIELD_Object_type,
                                                    _PyJIT_REP_PTR, -1);
    _PyJitRef t1_is_tp = _PyMethodJit_BeEmitBinop(
        &t2be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        t1tp, _PyMethodJit_BeConst(&t2be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyType_Type));
    if (_PyMethodJit_BeEmitGuard(&t2be, t1_is_tp, fallback_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(&t2be, (uint16_t)t0_slot, t0);
    _PyMethodJit_BeStoreTpl(&t2be, (uint16_t)t1_slot, t1);
    _PyJitRef eq1 = _PyMethodJit_BeEmitBinop(&t2be, _PyJIT_OP_arith_Eq,
                                             _PyJIT_REP_BOOL, xtp, t1);
    be_block(&t2be)->term = MJ_TERM_BRANCH;
    be_block(&t2be)->u.branch.cond = eq1;
    be_block(&t2be)->succ[0] = true_bid;
    be_block(&t2be)->succ[1] = tup2_sub_bid;

    /* Primary-supers check for both t0 and t1. */
    MJBlockEmit tsbe;
    _PyMethodJit_BeInit(&tsbe, m, tup2_sub_bid, site->py_word, phase, NULL);
    _PyJitRef stp = _PyMethodJit_BeLoadTpl(&tsbe, (uint16_t)tp_slot, _PyJIT_REP_PTR);
    _PyJitRef st0 = _PyMethodJit_BeLoadTpl(&tsbe, (uint16_t)t0_slot, _PyJIT_REP_PTR);
    _PyJitRef st1 = _PyMethodJit_BeLoadTpl(&tsbe, (uint16_t)t1_slot, _PyJIT_REP_PTR);
    _PyJitRef d0 = _PyMethodJit_BeLoadU8At(&tsbe, st0,
                                           (int64_t)offsetof(PyTypeObject, tp_primary_depth));
    _PyJitRef d0m1 = _PyMethodJit_BeEmitBinop(&tsbe, _PyJIT_OP_arith_Sub,
                                              _PyJIT_REP_I64, d0,
                                              _PyMethodJit_BeConst(&tsbe, _PyJIT_REP_I64, 1));
    _PyJitRef d0_ok = _PyMethodJit_BeEmitBinop(&tsbe, _PyJIT_OP_arith_LtU,
                                               _PyJIT_REP_BOOL, d0m1,
                                               _PyMethodJit_BeConst(&tsbe, _PyJIT_REP_I64,
                                                                    _Py_PRIMARY_SUPERS_DEPTH));
    if (_PyMethodJit_BeEmitGuard(&tsbe, d0_ok, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef saddr0 = be_ptr_at_indexed_off(
        &tsbe, stp, d0m1, 3, (int64_t)offsetof(PyTypeObject, tp_primary_supers));
    _PyJitRef sup0 = _PyMethodJit_BeLoadAtOff(&tsbe, saddr0, 0, _PyJIT_REP_PTR);
    _PyJitRef ne_sup0 = _PyMethodJit_BeEmitBinop(&tsbe, _PyJIT_OP_arith_Ne,
                                                 _PyJIT_REP_BOOL, sup0, st0);
    if (_PyMethodJit_BeEmitGuard(&tsbe, ne_sup0, true_bid) < 0) {
        return -1;
    }
    _PyJitRef d1 = _PyMethodJit_BeLoadU8At(&tsbe, st1,
                                           (int64_t)offsetof(PyTypeObject, tp_primary_depth));
    _PyJitRef d1m1 = _PyMethodJit_BeEmitBinop(&tsbe, _PyJIT_OP_arith_Sub,
                                              _PyJIT_REP_I64, d1,
                                              _PyMethodJit_BeConst(&tsbe, _PyJIT_REP_I64, 1));
    _PyJitRef d1_ok = _PyMethodJit_BeEmitBinop(&tsbe, _PyJIT_OP_arith_LtU,
                                               _PyJIT_REP_BOOL, d1m1,
                                               _PyMethodJit_BeConst(&tsbe, _PyJIT_REP_I64,
                                                                    _Py_PRIMARY_SUPERS_DEPTH));
    if (_PyMethodJit_BeEmitGuard(&tsbe, d1_ok, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef saddr1 = be_ptr_at_indexed_off(
        &tsbe, stp, d1m1, 3, (int64_t)offsetof(PyTypeObject, tp_primary_supers));
    _PyJitRef sup1 = _PyMethodJit_BeLoadAtOff(&tsbe, saddr1, 0, _PyJIT_REP_PTR);
    _PyJitRef eq_sup1 = _PyMethodJit_BeEmitBinop(&tsbe, _PyJIT_OP_arith_Eq,
                                                 _PyJIT_REP_BOOL, sup1, st1);
    be_block(&tsbe)->term = MJ_TERM_BRANCH;
    be_block(&tsbe)->u.branch.cond = eq_sup1;
    be_block(&tsbe)->succ[0] = true_bid;
    be_block(&tsbe)->succ[1] = check_false_bid;
    return m->failed ? -1 : 0;
}


static int
emit_isinstance_const_types(const MJInlineSite *site, MJBlockEmit *be,
                            _PyJitRef x, _PyJitRef cls, int a0_slot,
                            PyTypeObject *const types[4], int ntypes,
                            int64_t hint_word, int from_hint,
                            int hint_builtin, int need_cell,
                            int32_t ok_bid, int16_t ok_pslot,
                            int32_t true_bid, int32_t check_false_bid,
                            int32_t fallback_bid)
{
    MJMethod *m = site->m;
    if (from_hint &&
        _PyMethodSpecial_EmitBakedHintGuard(be, cls, hint_word, hint_builtin,
                                            need_cell, fallback_bid) < 0) {
        return -1;
    }
    int has_int = 0, has_float = 0;
    for (int i = 0; i < ntypes; i++) {
        if (types[i] == &PyLong_Type || types[i] == &PyBaseObject_Type) {
            has_int = 1;
        }
        if (types[i] == &PyFloat_Type || types[i] == &PyBaseObject_Type) {
            has_float = 1;
        }
    }
    int32_t nonobj_bid = _PyMethodJit_NewBlock(m, -1, (has_int || has_float) ? 0 : 1);
    if (nonobj_bid < 0) {
        return -1;
    }
    MJBlockEmit nbe;
    _PyMethodJit_BeInit(&nbe, m, nonobj_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef nres;
    if (has_int && has_float) {
        nres = _PyMethodJit_BeConst(&nbe, _PyJIT_REP_WORD,
                                    (int64_t)_PyValue_Word(PyValue_True));
    }
    else if (!has_int && !has_float) {
        nres = _PyMethodJit_BeConst(&nbe, _PyJIT_REP_WORD,
                                    (int64_t)_PyValue_Word(PyValue_False));
    }
    else {
        _PyJitRef nx = site_load_slot(site, &nbe, a0_slot);
        _PyJitRef match = _PyMethodJit_BeEmitBinop(
            &nbe, has_int ? _PyJIT_OP_val_BothInlineInt : _PyJIT_OP_val_BothInlineFloat,
            _PyJIT_REP_BOOL, nx, nx);
        nres = _PyMethodJit_BeEmitBinop(
            &nbe, _PyJIT_OP_val_TruthObject, _PyJIT_REP_WORD,
            match, _PyMethodJit_BeConst(&nbe, _PyJIT_REP_BOOL, 0));
    }
    _PyMethodJit_BeStoreTpl(&nbe, (uint16_t)ok_pslot, nres);
    be_block(&nbe)->term = MJ_TERM_JUMP;
    be_block(&nbe)->succ[0] = ok_bid;

    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, x);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, nonobj_bid) < 0) {
        return -1;
    }
    _PyJitRef xo = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, x);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(be, xo,
                                                  _PyJIT_FIELD_Object_type,
                                                  _PyJIT_REP_PTR, -1);
    _PyJitRef hit = _PyJIT_NO_REF;
    for (int i = 0; i < ntypes; i++) {
        int64_t off = (int64_t)offsetof(PyTypeObject, tp_primary_supers) +
                      (int64_t)(types[i]->tp_primary_depth - 1u) * (int64_t)sizeof(void *);
        _PyJitRef sup = _PyMethodJit_BeLoadAtOff(be, tp, off, _PyJIT_REP_PTR);
        _PyJitRef eq = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            sup, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)types[i]));
        hit = (hit == _PyJIT_NO_REF)
            ? eq
            : _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Or,
                                       _PyJIT_REP_BOOL, hit, eq);
    }
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = hit;
    be_block(be)->succ[0] = true_bid;
    be_block(be)->succ[1] = check_false_bid;
    return m->failed ? -1 : 1;
}


static int
try_inline_isinstance(const MJInlineSite *site, uint16_t *next_slot,
                      MJBlockEmit *be, const _PyJitRef *args,
                      const _PyFbHeader *fh, int32_t ok_bid, int16_t ok_pslot,
                      int32_t miss_bid)
{
    MJMethod *m = site->m;
    if (ok_pslot < 0 || fh == NULL || fh->kind != FB_CALL) {
        return 0;
    }
    const _PyFbCall *cfb = (const _PyFbCall *)fh;
    const _PyRopBinding *b = cfb->bound.binding;
    const _PyRopBinding *isinstance_binding = _PyRop_BindingNamed("isinstance");
    if (b == NULL || b != isinstance_binding || b->arity != 2) {
        return 0;
    }
    const _PyIRFormat *fmt = _PyIR_FormatOf(site->handler);
    if (fmt->operands != _PyIR_OPERANDS_CALL) {
        return 0;
    }
    const _PyIRWord *wp = &site->words[site->word_idx];
    int has_self = _PyIR_CallHasSelf(wp[0]);
    if ((int)IR_C(wp[0]) != has_self + 2) {
        return 0;
    }
    int a0_slot = _PyIR_CallOperand(wp, has_self + 0);
    int a1_slot = _PyIR_CallOperand(wp, has_self + 1);

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t true_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t check_false_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (fallback_bid < 0 || true_bid < 0 || check_false_bid < 0) {
        return -1;
    }

    /* Cold fallback: run call.Bound2(binding, x, cls) -> ok_bid / miss_bid */
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_call_Bound2;
    fb_blk->u.cases.call_nargs = 3;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_call_Bound2);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = _PyMethodJit_BeConst(&fbe, _PyJIT_REP_PTR,
                                                        (int64_t)(uintptr_t)b);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, a0_slot);
    fb_blk->u.cases.call_args[2] = site_load_slot(site, &fbe, a1_slot);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = miss_bid;
    fb_blk->u.cases.payload_slot[0] = ok_pslot;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

    /* Shared TRUE epilogue: store PyValue_True -> ok_bid */
    MJBlockEmit tbe;
    _PyMethodJit_BeInit(&tbe, m, true_bid, site->py_word, be->frame_phase, NULL);
    _PyMethodJit_BeStoreTpl(&tbe, (uint16_t)ok_pslot,
                            _PyMethodJit_BeConst(&tbe, _PyJIT_REP_WORD,
                                                 (int64_t)_PyValue_Word(PyValue_True)));
    be_block(&tbe)->term = MJ_TERM_JUMP;
    be_block(&tbe)->succ[0] = ok_bid;

    /* Shared FALSE check: verify tp_mro_in_primary && _Py_TPATTR_OBJECT_CLASS */
    if (emit_isinstance_check_false_block(site, be->frame_phase, check_false_bid,
                                          a0_slot, ok_bid, ok_pslot,
                                          fallback_bid) < 0) {
        return -1;
    }

    _PyJitRef x = args[1];
    _PyJitRef cls = args[2];
    PyTypeObject *types[4] = {NULL, NULL, NULL, NULL};
    int ntypes = 0;
    int cls_known_type = 0;
    int64_t hint_word = 0;
    int from_hint = 0, hint_builtin = 0, need_cell = 0;
    if (isinstance_extract_const_types(site, be, cls, a1_slot, types,
                                       &ntypes, &cls_known_type,
                                       &hint_word, &from_hint,
                                       &hint_builtin, &need_cell)) {
        return emit_isinstance_const_types(
            site, be, x, cls, a0_slot, types, ntypes,
            hint_word, from_hint, hint_builtin, need_cell,
            ok_bid, ok_pslot, true_bid, check_false_bid, fallback_bid);
    }

    /* Runtime cls (or mutable heap class / custom metaclass / runtime 2-tuple):
     * Handle both object x and inline int/float x, plus runtime 2-tuple of
     * plain PyType_Type classes (e.g. isinstance(v, (dict, list))). */
    int32_t sub_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t nonobj_rt_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t false_rt_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (sub_bid < 0 || nonobj_rt_bid < 0 || false_rt_bid < 0) {
        return -1;
    }

    /* Direct FALSE epilogue (for inline int/float, whose MRO is always plain). */
    {
        MJBlockEmit frbe;
        _PyMethodJit_BeInit(&frbe, m, false_rt_bid, site->py_word, be->frame_phase, NULL);
        _PyMethodJit_BeStoreTpl(&frbe, (uint16_t)ok_pslot,
                                _PyMethodJit_BeConst(&frbe, _PyJIT_REP_WORD,
                                                     (int64_t)_PyValue_Word(PyValue_False)));
        be_block(&frbe)->term = MJ_TERM_JUMP;
        be_block(&frbe)->succ[0] = ok_bid;
    }

    if (!cls_known_type) {
        _PyJitRef is_obj_c = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_IsObject,
                                                      _PyJIT_REP_BOOL, cls);
        if (_PyMethodJit_BeEmitGuard(be, is_obj_c, fallback_bid) < 0) {
            return -1;
        }
    }
    _PyJitRef co = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, cls);
    int16_t tp_slot = special_alloc_tpl(m, next_slot);
    int16_t co_slot = special_alloc_tpl(m, next_slot);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)co_slot, co);

    _PyJitRef is_obj_x = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_IsObject,
                                                  _PyJIT_REP_BOOL, x);
    if (_PyMethodJit_BeEmitGuard(be, is_obj_x, nonobj_rt_bid) < 0) {
        return -1;
    }

    if (emit_isinstance_nonobj_runtime(site, be->frame_phase, next_slot,
                                       nonobj_rt_bid, a0_slot, co_slot,
                                       cls_known_type, true_bid, false_rt_bid,
                                       fallback_bid) < 0) {
        return -1;
    }

    _PyJitRef xo = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, x);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(be, xo,
                                                  _PyJIT_FIELD_Object_type,
                                                  _PyJIT_REP_PTR, -1);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)tp_slot, tp);
    _PyJitRef exact = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Eq,
                                               _PyJIT_REP_BOOL, tp, co);
    int32_t non_exact_bid = sub_bid;
    if (!cls_known_type) {
        non_exact_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t tup_chk_bid = _PyMethodJit_NewBlock(m, -1, 1);
        int32_t tup2_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (non_exact_bid < 0 || tup_chk_bid < 0 || tup2_bid < 0) {
            return -1;
        }
        int16_t ctp_slot = special_alloc_tpl(m, next_slot);
        MJBlockEmit cbe;
        _PyMethodJit_BeInit(&cbe, m, non_exact_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef nco = _PyMethodJit_BeLoadTpl(&cbe, (uint16_t)co_slot, _PyJIT_REP_PTR);
        _PyJitRef ctp = _PyMethodJit_BeLoadFieldCached(&cbe, nco,
                                                       _PyJIT_FIELD_Object_type,
                                                       _PyJIT_REP_PTR, -1);
        _PyMethodJit_BeStoreTpl(&cbe, (uint16_t)ctp_slot, ctp);
        _PyJitRef is_type = _PyMethodJit_BeEmitBinop(
            &cbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            ctp, _PyMethodJit_BeConst(&cbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyType_Type));
        be_block(&cbe)->term = MJ_TERM_BRANCH;
        be_block(&cbe)->u.branch.cond = is_type;
        be_block(&cbe)->succ[0] = sub_bid;
        be_block(&cbe)->succ[1] = tup_chk_bid;

        /* Check if cls is a runtime tuple before falling back to metaclass L1. */
        MJBlockEmit tcbe;
        _PyMethodJit_BeInit(&tcbe, m, tup_chk_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef tctp = _PyMethodJit_BeLoadTpl(&tcbe, (uint16_t)ctp_slot, _PyJIT_REP_PTR);
        _PyJitRef is_tup = _PyMethodJit_BeEmitBinop(
            &tcbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            tctp, _PyMethodJit_BeConst(&tcbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTuple_Type));
        int32_t meta_tgt = emit_isinstance_plain_meta_block(
            m, site->py_word, be->frame_phase, next_slot, &tcbe, tctp, sub_bid, fallback_bid);
        if (meta_tgt < 0) {
            return -1;
        }
        be_block(&tcbe)->term = MJ_TERM_BRANCH;
        be_block(&tcbe)->u.branch.cond = is_tup;
        be_block(&tcbe)->succ[0] = tup2_bid;
        be_block(&tcbe)->succ[1] = meta_tgt;

        if (emit_isinstance_tuple2_object(site, be->frame_phase, next_slot,
                                          tup2_bid, co_slot, tp_slot,
                                          true_bid, check_false_bid,
                                          fallback_bid) < 0) {
            return -1;
        }
    }
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = exact;
    be_block(be)->succ[0] = true_bid;
    be_block(be)->succ[1] = non_exact_bid;

    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, sub_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef stp = _PyMethodJit_BeLoadTpl(&sbe, (uint16_t)tp_slot, _PyJIT_REP_PTR);
    _PyJitRef sco = _PyMethodJit_BeLoadTpl(&sbe, (uint16_t)co_slot, _PyJIT_REP_PTR);
    _PyJitRef d = _PyMethodJit_BeLoadU8At(&sbe, sco,
                                          (int64_t)offsetof(PyTypeObject, tp_primary_depth));
    _PyJitRef dm1 = _PyMethodJit_BeEmitBinop(&sbe, _PyJIT_OP_arith_Sub,
                                             _PyJIT_REP_I64, d,
                                             _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64, 1));
    _PyJitRef d_ok = _PyMethodJit_BeEmitBinop(&sbe, _PyJIT_OP_arith_LtU,
                                              _PyJIT_REP_BOOL, dm1,
                                              _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64,
                                                                   _Py_PRIMARY_SUPERS_DEPTH));
    if (_PyMethodJit_BeEmitGuard(&sbe, d_ok, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef saddr = be_ptr_at_indexed_off(
        &sbe, stp, dm1, 3, (int64_t)offsetof(PyTypeObject, tp_primary_supers));
    _PyJitRef sup = _PyMethodJit_BeLoadAtOff(&sbe, saddr, 0, _PyJIT_REP_PTR);
    _PyJitRef sub_hit = _PyMethodJit_BeEmitBinop(&sbe, _PyJIT_OP_arith_Eq,
                                                 _PyJIT_REP_BOOL, sup, sco);
    be_block(&sbe)->term = MJ_TERM_BRANCH;
    be_block(&sbe)->u.branch.cond = sub_hit;
    be_block(&sbe)->succ[0] = true_bid;
    be_block(&sbe)->succ[1] = check_false_bid;
    return m->failed ? -1 : 1;
}


static int
try_inline_list_append_method(const MJInlineSite *site, MJBlockEmit *be,
                              const _PyJitRef *args, const _PyFbHeader *fh,
                              int32_t ok_bid, int16_t ok_pslot,
                              int32_t miss_bid)
{
    MJMethod *m = site->m;
    if (ok_pslot < 0 || fh == NULL || fh->kind != FB_CALL ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    const _PyFbCall *cfb = (const _PyFbCall *)fh;
    const _PyRopBinding *b = cfb->bound.binding;
    const _PyRopBinding *append_binding = _PyRop_BindingNamed("append");
    if (b == NULL || b != append_binding || b->arity != 2) {
        return 0;
    }
    const _PyIRFormat *fmt = _PyIR_FormatOf(site->handler);
    const _PyIRWord *wp = &site->words[site->word_idx];
    if (fmt->operands != _PyIR_OPERANDS_CALL ||
        !_PyIR_CallHasSelf(wp[0]) || IR_C(wp[0]) != 2) {
        return 0;
    }
    int self_slot = _PyIR_CallOperand(wp, 0);
    int arg_slot = _PyIR_CallOperand(wp, 1);

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_call_BoundMethod2;
    fb_blk->u.cases.call_nargs = 3;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_call_BoundMethod2);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = _PyMethodJit_BeConst(
        &fbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)b);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, self_slot);
    fb_blk->u.cases.call_args[2] = site_load_slot(site, &fbe, arg_slot);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = miss_bid;
    fb_blk->u.cases.payload_slot[0] = ok_pslot;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

    _PyJitRef self_v = args[1];
    _PyJitRef item_v = args[2];
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, self_v);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, miss_bid) < 0) {
        return -1;
    }
    _PyJitRef lo = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, self_v);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, lo, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyList_Type),
                     miss_bid) < 0) {
        return -1;
    }
    if (_PyMethodSpecial_EmitListAppendStore(be, lo, item_v, 1, fallback_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(
        be, (uint16_t)ok_pslot,
        _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_None)));
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

/* ---- Table-driven C-builtin & method intrinsics ------------------------ */

typedef struct {
    const MJInlineSite *site;
    uint16_t *next_slot;
    MJBlockEmit *be;
    uint16_t call_op;
    const _PyJitRef *args;
    const _PyFbHeader *fh;
    const int32_t *succ;
    const int16_t *pslot;
    PyCFunction expected_meth;
    int arg_n;
    int self_slot;
    int fn_slot;
} MJIntrinsicCtx;

typedef int (*MJIntrinsicEmitFn)(const MJIntrinsicCtx *ctx);

static int
emit_intrinsic_isinstance(const MJIntrinsicCtx *ctx)
{
    return try_inline_isinstance(ctx->site, ctx->next_slot, ctx->be,
                                 ctx->args, ctx->fh,
                                 ctx->succ[0], ctx->pslot[0], ctx->succ[1]);
}

static int
emit_intrinsic_list_append(const MJIntrinsicCtx *ctx)
{
    return try_inline_list_append_method(ctx->site, ctx->be,
                                         ctx->args, ctx->fh,
                                         ctx->succ[0], ctx->pslot[0],
                                         ctx->succ[1]);
}

static int
emit_intrinsic_len(const MJIntrinsicCtx *ctx)
{
    static_assert(offsetof(PyVarObject, ob_size) == 16 &&
                  offsetof(PyASCIIObject, length) == 16 &&
                  offsetof(PyDictObject, ma_used) == 16 &&
                  offsetof(PySetObject, used) == 24,
                  "inline len assumes size at +16 (list/tuple/str/dict) and +24 (set)");
    const MJInlineSite *site = ctx->site;
    MJMethod *m = site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    int32_t miss_bid = ctx->succ[1];
    if (ok_pslot < 0 || ctx->fh == NULL || ctx->fh->kind != FB_CALL ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    const _PyRopBinding *b = ((const _PyFbCall *)ctx->fh)->bound.binding;
    const _PyIRFormat *fmt = _PyIR_FormatOf(site->handler);
    if (b == NULL || fmt->operands != _PyIR_OPERANDS_CALL) {
        return 0;
    }
    const _PyIRWord *wp = &site->words[site->word_idx];
    int has_self = _PyIR_CallHasSelf(wp[0]);
    if ((int)IR_C(wp[0]) != has_self + 1) {
        return 0;
    }
    int a0_slot = _PyIR_CallOperand(wp, has_self);

    int32_t set_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (set_bid < 0 || fallback_bid < 0) {
        return -1;
    }

    /* Cold fallback: call.Bound1(b, x) -> ok_bid / miss_bid */
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_call_Bound1;
    fb_blk->u.cases.call_nargs = 2;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_call_Bound1);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = _PyMethodJit_BeConst(
        &fbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)b);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, a0_slot);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = miss_bid;
    fb_blk->u.cases.payload_slot[0] = ok_pslot;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

    /* Cold set/frozenset path: size at offset 24 */
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, set_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef sx = site_load_slot(site, &sbe, a0_slot);
    _PyJitRef so = _PyMethodJit_BeEmitUnary(&sbe, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, sx);
    _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
        &sbe, so, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef is_set = be_cmp_bool(
        &sbe, _PyJIT_OP_arith_Eq, stp,
        _PyMethodJit_BeConst(&sbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PySet_Type));
    _PyJitRef is_fset = be_cmp_bool(
        &sbe, _PyJIT_OP_arith_Eq, stp,
        _PyMethodJit_BeConst(&sbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyFrozenSet_Type));
    _PyJitRef hit24 = _PyMethodJit_BeEmitBinop(
        &sbe, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, is_set, is_fset);
    if (_PyMethodJit_BeEmitGuard(&sbe, hit24, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef sn = _PyMethodJit_BeLoadAtOff(
        &sbe, so, (int64_t)offsetof(PySetObject, used), _PyJIT_REP_I64);
    _PyJitRef sres = _PyMethodJit_BeEmitUnary(
        &sbe, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD, sn);
    _PyMethodJit_BeStoreTpl(&sbe, (uint16_t)ok_pslot, sres);
    be_block(&sbe)->term = MJ_TERM_JUMP;
    be_block(&sbe)->succ[0] = ok_bid;

    /* Hot path: exact list | str | dict | tuple -> size at offset 16 */
    _PyJitRef x = ctx->args[1];
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, x);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, x);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef m_list = be_cmp_bool(
        be, _PyJIT_OP_arith_Eq, tp,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyList_Type));
    _PyJitRef m_str = be_cmp_bool(
        be, _PyJIT_OP_arith_Eq, tp,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyUnicode_Type));
    _PyJitRef m_dict = be_cmp_bool(
        be, _PyJIT_OP_arith_Eq, tp,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyDict_Type));
    _PyJitRef m_tup = be_cmp_bool(
        be, _PyJIT_OP_arith_Eq, tp,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTuple_Type));
    _PyJitRef h0 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, m_list, m_str);
    _PyJitRef h1 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, m_dict, m_tup);
    _PyJitRef hit16 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, h0, h1);
    if (_PyMethodJit_BeEmitGuard(be, hit16, set_bid) < 0) {
        return -1;
    }
    _PyJitRef n = _PyMethodJit_BeLoadAtOff(
        be, obj, (int64_t)offsetof(PyVarObject, ob_size), _PyJIT_REP_I64);
    _PyJitRef res = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD, n);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, res);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

static int32_t
emit_cvalue_fallback(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    if (site->ic != NULL) {
        return ctx->succ[1];
    }
    MJMethod *m = site->m;
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word,
                        ctx->be->frame_phase, NULL);
    if (site->ic == NULL) {
        _PyMethodJit_BePublishIp(&fbe);
    }
    _PyJitRef fn_v = site_load_slot(site, &fbe, ctx->fn_slot);
    _PyJitRef md = _PyMethodJit_BeEmitUnary(
        &fbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, fn_v);
    _PyJitRef ml = _PyMethodJit_BeLoadAtOff(
        &fbe, md, (int64_t)offsetof(PyMethodDescrObject, d_method),
        _PyJIT_REP_PTR);
    _PyJitRef meth = _PyMethodJit_BeLoadAtOff(
        &fbe, ml, (int64_t)offsetof(PyMethodDef, ml_meth),
        _PyJIT_REP_PTR);
    const _PyIRWord *wp = &site->words[site->word_idx];
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = ctx->call_op;
    fb_blk->u.cases.call_nargs = (uint8_t)(2 + ctx->arg_n);
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, ctx->call_op);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = meth;
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, ctx->self_slot);
    for (int i = 0; i < ctx->arg_n; i++) {
        int aslot = _PyIR_CallOperand(wp, 1 + i);
        fb_blk->u.cases.call_args[2 + i] = site_load_slot(site, &fbe, aslot);
    }
    for (int ci = 0; ci < 2; ci++) {
        fb_blk->succ[ci] = ctx->succ[ci];
        fb_blk->u.cases.payload_slot[ci] = ctx->pslot[ci];
        fb_blk->u.cases.second_slot[ci] = -1;
    }
    return fallback_bid;
}

static int
emit_intrinsic_list_pop0(const MJIntrinsicCtx *ctx)
{
    static_assert(sizeof(PyValue) == 8,
                  "inline list.pop assumes 8-byte PyValue elements");
    MJMethod *m = ctx->site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (ok_pslot < 0 || ctx->arg_n != 0 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int32_t fallback_bid = emit_cvalue_fallback(ctx);
    if (fallback_bid < 0) {
        return -1;
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ctx->args[0],
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)ctx->expected_meth),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef self_v = ctx->args[1];
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, self_v);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef lo = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, self_v);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, lo, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyList_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef n = _PyMethodJit_BeLoadAtOff(
        be, lo, (int64_t)offsetof(PyVarObject, ob_size), _PyJIT_REP_I64);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Lt,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), n,
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef new_n = be_arith_i64(
        be, _PyJIT_OP_arith_Sub, n, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyJitRef alloc = _PyMethodJit_BeLoadAtOff(
        be, lo, (int64_t)offsetof(PyListObject, allocated), _PyJIT_REP_I64);
    _PyJitRef half = be_arith_i64(
        be, _PyJIT_OP_arith_Shr, alloc, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    /* Match Objects/listobject.c:list_resize no-shrink condition (<= 32 or >= alloc/2). */
    _PyJitRef no_shrink_half = be_cmp_bool(be, _PyJIT_OP_arith_Le, half, new_n);
    _PyJitRef no_shrink_small = be_cmp_bool(
        be, _PyJIT_OP_arith_Le, alloc, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 32));
    _PyJitRef keep = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, no_shrink_half, no_shrink_small);
    if (_PyMethodJit_BeEmitGuard(be, keep, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef items = _PyMethodJit_BeLoadFieldCached(
        be, lo, _PyJIT_FIELD_List_items, _PyJIT_REP_PTR, -1);
    _PyJitRef elem_ptr = be_ptr_at_indexed_off(be, items, new_n, 3, 0);
    _PyJitRef removed = _PyMethodJit_BeLoadAtOff(be, elem_ptr, 0, _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreAtOff(
        be, lo, (int64_t)offsetof(PyVarObject, ob_size), new_n);
    /* Ownership transfers directly from list->ob_item[new_n] to ok_pslot (0 RC). */
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, removed);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

static int
resolve_call_arg_const_word(const MJInlineSite *site, const MJBlockEmit *be,
                            _PyJitRef ref, int slot, int64_t *out_word)
{
    const _PyJitIR *ir = be_block((MJBlockEmit *)be)->ir;
    if (ref < ir->nins && ir->ins[ref].op == _PyJIT_OP_trace_Const &&
        ir->ins[ref].rep == _PyJIT_REP_WORD) {
        *out_word = ir->ins[ref].imm;
        return 1;
    }
    if (site->ic != NULL) {
        return _PyMethodInline_ConstWord(site->ic, slot, out_word);
    }
    MJMethod *m = site->m;
    if (m->exec != NULL && m->exec->const_image != NULL &&
        slot >= (int)m->exec->const_first &&
        slot < (int)(m->exec->const_first + m->exec->nconst)) {
        PyValueBorrow cv = m->exec->const_image[slot - m->exec->const_first];
        *out_word = (int64_t)_PyValue_Word(cv);
        return 1;
    }
    if (m->code == NULL || m->code->co_consts == NULL ||
        !PyTuple_CheckExact(m->code->co_consts)) {
        return 0;
    }
    uint32_t cur = site->word_idx;
    for (int steps = 0; steps < 4 && cur > 0 && !m->winfo[cur].is_leader; steps++) {
        uint32_t pw = cur - 1;
        while (pw > 0 && !m->winfo[pw].is_head) {
            pw--;
        }
        if (!m->winfo[pw].is_head) {
            break;
        }
        int arm = _PyIR_DeclaredArm(m->winfo[pw].handler);
        int dst = (int)IR_A(m->words[pw]);
        if (arm == ROP_HANDLER_Const_Pool && dst == slot) {
            Py_ssize_t cidx = (Py_ssize_t)IR_B(m->words[pw]);
            if (cidx >= 0 && cidx < PyTuple_GET_SIZE(m->code->co_consts)) {
                *out_word = (int64_t)_PyValue_Word(
                    PyTuple_GET_VALUE(m->code->co_consts, cidx));
                return 1;
            }
            return 0;
        }
        if ((arm == ROP_HANDLER_Const_Pool || arm == ROP_HANDLER_Const_Small ||
             arm == ROP_HANDLER_LocalRead_Bound) && dst != slot) {
            cur = pw;
            continue;
        }
        break;
    }
    return 0;
}

static int
emit_intrinsic_dict_get(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    MJMethod *m = site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (ok_pslot < 0 || (ctx->arg_n != 1 && ctx->arg_n != 2) ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 20) {
        return 0;
    }
    const _PyIRWord *wp = &site->words[site->word_idx];
    int key_slot = _PyIR_CallOperand(wp, 1);
    int def_slot = (ctx->arg_n == 2) ? _PyIR_CallOperand(wp, 2) : -1;
    _PyJitRef key_ref = ctx->args[2];
    int64_t const_kword = 0;
    if (resolve_call_arg_const_word(site, be, key_ref, key_slot, &const_kword)) {
        key_ref = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, const_kword);
    }
    PyObject *const_ko = NULL;
    Py_hash_t const_hash = -1;
    MJDictKeyKind kkind = _PyMethodSpecial_DictClassifyKey(
        be, key_ref, &const_ko, &const_hash);
    if (kkind == MJ_DKEY_UNSUPPORTED) {
        return 0;
    }

    int32_t fallback_bid = emit_cvalue_fallback(ctx);
    int32_t hit_dup_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t empty_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (fallback_bid < 0 || hit_dup_bid < 0 || empty_bid < 0) {
        return -1;
    }
    int16_t hit_tmp = special_alloc_tpl(m, ctx->next_slot);

    /* Hit block: dup borrowed dict value into ok_pslot. */
    MJBlockEmit hbe;
    _PyMethodJit_BeInit(&hbe, m, hit_dup_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef hval = _PyMethodJit_BeLoadTpl(&hbe, (uint16_t)hit_tmp, _PyJIT_REP_WORD);
    _PyJitRef hdup = _PyMethodJit_BeDup(&hbe, hval);
    _PyMethodJit_BeStoreTpl(&hbe, (uint16_t)ok_pslot, hdup);
    be_block(&hbe)->term = MJ_TERM_JUMP;
    be_block(&hbe)->succ[0] = ok_bid;

    /* Empty block: return None (1-arg) or dup(default) (2-arg). */
    MJBlockEmit ebe;
    _PyMethodJit_BeInit(&ebe, m, empty_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef dval;
    if (def_slot >= 0) {
        dval = _PyMethodJit_BeDup(&ebe, site_load_slot(site, &ebe, def_slot));
    }
    else {
        dval = _PyMethodJit_BeConst(
            &ebe, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_None));
    }
    _PyMethodJit_BeStoreTpl(&ebe, (uint16_t)ok_pslot, dval);
    be_block(&ebe)->term = MJ_TERM_JUMP;
    be_block(&ebe)->succ[0] = ok_bid;

    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ctx->args[0],
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)ctx->expected_meth),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef dict_ref = ctx->args[1];
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, dict_ref);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    MJDictProbeSpec spec = {
        .site = site,
        .op_kind = MJ_DICT_OP_GET,
        .dict_slot = ctx->self_slot,
        .key_slot = key_slot,
        .val_slot = -1,
        .hit_bid = hit_dup_bid,
        .hit_pslot = hit_tmp,
        .empty_bid = empty_bid,
        .fallback_bid = fallback_bid,
        .phase = be->frame_phase,
    };
    if (_PyMethodSpecial_EmitDictProbe0(be, &spec, dict_ref, key_ref,
                                        _PyJIT_NO_REF, kkind, const_ko,
                                        const_hash) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

static _PyJitRef
be_emit_ascii_prefix_eq(MJBlockEmit *be, _PyJitRef base, int64_t disp,
                        const uint8_t *data, Py_ssize_t len)
{
    if (len == 1) {
        _PyJitRef v = _PyMethodJit_BeLoadU8At(be, base, disp);
        return be_cmp_bool(be, _PyJIT_OP_arith_Eq, v,
                           _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)data[0]));
    }
    if (len == 2) {
        uint16_t w;
        memcpy(&w, data, 2);
        _PyJitRef v = _PyMethodJit_BeLoadU16At(be, base, disp);
        return be_cmp_bool(be, _PyJIT_OP_arith_Eq, v,
                           _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)w));
    }
    if (len == 3) {
        uint16_t w;
        memcpy(&w, data, 2);
        _PyJitRef v0 = _PyMethodJit_BeLoadU16At(be, base, disp);
        _PyJitRef c0 = be_cmp_bool(be, _PyJIT_OP_arith_Eq, v0,
                                   _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)w));
        _PyJitRef v1 = _PyMethodJit_BeLoadU8At(be, base, disp + 2);
        _PyJitRef c1 = be_cmp_bool(be, _PyJIT_OP_arith_Eq, v1,
                                   _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)data[2]));
        return _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_And, _PyJIT_REP_BOOL, c0, c1);
    }
    if (len == 4) {
        uint32_t w;
        memcpy(&w, data, 4);
        _PyJitRef v = _PyMethodJit_BeLoadU32At(be, base, disp);
        return be_cmp_bool(be, _PyJIT_OP_arith_Eq, v,
                           _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)w));
    }
    if (len < 8) {
        uint32_t w0, w1;
        memcpy(&w0, data, 4);
        memcpy(&w1, data + len - 4, 4);
        _PyJitRef v0 = _PyMethodJit_BeLoadU32At(be, base, disp);
        _PyJitRef c0 = be_cmp_bool(be, _PyJIT_OP_arith_Eq, v0,
                                   _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)w0));
        _PyJitRef v1 = _PyMethodJit_BeLoadU32At(be, base, disp + (int64_t)(len - 4));
        _PyJitRef c1 = be_cmp_bool(be, _PyJIT_OP_arith_Eq, v1,
                                   _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)w1));
        return _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_And, _PyJIT_REP_BOOL, c0, c1);
    }
    int64_t w;
    memcpy(&w, data, 8);
    _PyJitRef v = _PyMethodJit_BeLoadAtOff(be, base, disp, _PyJIT_REP_I64);
    return be_cmp_bool(be, _PyJIT_OP_arith_Eq, v,
                       _PyMethodJit_BeConst(be, _PyJIT_REP_I64, w));
}

static int
emit_intrinsic_str_affix(const MJIntrinsicCtx *ctx, int is_suffix)
{
    static_assert(sizeof(PyASCIIObject) == 32,
                  "inline str affix assumes 32-byte PyASCIIObject");
    const MJInlineSite *site = ctx->site;
    MJMethod *m = site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (ok_pslot < 0 || ctx->arg_n != 1 || !mj_has_compact_ascii_layout() ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    const _PyIRWord *wp = &site->words[site->word_idx];
    int pat_slot = _PyIR_CallOperand(wp, 1);
    _PyJitRef pat_ref = ctx->args[2];
    int64_t const_pword = 0;
    if (resolve_call_arg_const_word(site, be, pat_ref, pat_slot, &const_pword)) {
        pat_ref = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, const_pword);
    }
    PyObject *pat_obj = NULL;
    Py_ssize_t pat_len = -1;
    uint8_t pat_ch0 = 0;
    Py_hash_t pat_hash = -1;
    int const_ascii = _PyMethodSpecial_ExtractConstCompactAscii(
        be, pat_ref, &pat_obj, &pat_len, &pat_ch0, &pat_hash);
    if (const_ascii && pat_len > 8) {
        return 0;
    }

    int32_t fallback_bid = emit_cvalue_fallback(ctx);
    if (fallback_bid < 0) {
        return -1;
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ctx->args[0],
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)ctx->expected_meth),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef self_v = ctx->args[1];
    _PyJitRef s_is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, self_v);
    if (_PyMethodJit_BeEmitGuard(be, s_is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef so = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, self_v);
    _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
        be, so, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, stp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyUnicode_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    if (const_ascii && pat_len == 0) {
        _PyMethodJit_BeStoreTpl(
            be, (uint16_t)ok_pslot,
            _PyMethodJit_BeConst(be, _PyJIT_REP_WORD,
                                 (int64_t)_PyValue_Word(PyValue_True)));
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = ok_bid;
        return m->failed ? -1 : 1;
    }
    if (be_guard_compact_ascii(be, so, fallback_bid) < 0) {
        return -1;
    }

    int32_t false_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (false_bid < 0) {
        return -1;
    }
    MJBlockEmit fls;
    _PyMethodJit_BeInit(&fls, m, false_bid, site->py_word, be->frame_phase, NULL);
    _PyMethodJit_BeStoreTpl(
        &fls, (uint16_t)ok_pslot,
        _PyMethodJit_BeConst(&fls, _PyJIT_REP_WORD,
                             (int64_t)_PyValue_Word(PyValue_False)));
    be_block(&fls)->term = MJ_TERM_JUMP;
    be_block(&fls)->succ[0] = ok_bid;

    _PyJitRef slen = _PyMethodJit_BeLoadAtOff(
        be, so, (int64_t)offsetof(PyASCIIObject, length), _PyJIT_REP_I64);
    _PyJitRef match;
    if (const_ascii) {
        if (be_guard_cmp(be, _PyJIT_OP_arith_Le,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)pat_len),
                         slen, false_bid) < 0) {
            return -1;
        }
        const uint8_t *pdata = (const uint8_t *)((const PyASCIIObject *)pat_obj + 1);
        _PyJitRef base = is_suffix
            ? be_ptr_at_indexed_off(be, so, slen, 0,
                                    (int64_t)sizeof(PyASCIIObject) - (int64_t)pat_len)
            : so;
        int64_t disp = is_suffix ? 0 : (int64_t)sizeof(PyASCIIObject);
        match = be_emit_ascii_prefix_eq(be, base, disp, pdata, pat_len);
    }
    else {
        _PyJitRef p_is_obj = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, pat_ref);
        if (_PyMethodJit_BeEmitGuard(be, p_is_obj, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef po = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, pat_ref);
        _PyJitRef ptp = _PyMethodJit_BeLoadFieldCached(
            be, po, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ptp,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyUnicode_Type),
                         fallback_bid) < 0 ||
            be_guard_compact_ascii(be, po, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef plen = _PyMethodJit_BeLoadAtOff(
            be, po, (int64_t)offsetof(PyASCIIObject, length), _PyJIT_REP_I64);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, plen,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1),
                         fallback_bid) < 0) {
            return -1;
        }
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, slen,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                         false_bid) < 0) {
            return -1;
        }
        _PyJitRef sc = is_suffix
            ? _PyMethodJit_BeLoadU8At(
                  be, be_ptr_at_indexed_off(be, so, slen, 0,
                                            (int64_t)sizeof(PyASCIIObject) - 1), 0)
            : _PyMethodJit_BeLoadU8At(be, so, (int64_t)sizeof(PyASCIIObject));
        _PyJitRef pc = _PyMethodJit_BeLoadU8At(
            be, po, (int64_t)sizeof(PyASCIIObject));
        match = be_cmp_bool(be, _PyJIT_OP_arith_Eq, sc, pc);
    }
    _PyJitRef res = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_val_TruthObject, _PyJIT_REP_WORD,
        match, _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0));
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, res);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

static int
emit_intrinsic_str_startswith(const MJIntrinsicCtx *ctx)
{
    return emit_intrinsic_str_affix(ctx, 0);
}

static int
emit_intrinsic_str_endswith(const MJIntrinsicCtx *ctx)
{
    return emit_intrinsic_str_affix(ctx, 1);
}

static int metatype_name_has_no_data_descr(PyTypeObject *mtp, PyObject *name);
static int32_t emit_type_getattr_l1_block(const MJInlineSite *site, MJFramePhase phase,
                                          uint16_t *next_slot, int obj_slot, PyObject *name,
                                          uint32_t alt_meta_ver,
                                          int32_t ok_bid, int16_t ok_pslot,
                                          int32_t fallback_bid, int is_cold);
static int emit_getattr_l1_hit_blocks(const MJInlineSite *site, MJFramePhase phase,
                                      uint16_t *next_slot, int32_t l1_hit_bid,
                                      int16_t entry_slot, int obj_slot,
                                      int32_t ok_bid, int16_t ok_pslot,
                                      int32_t absent_bid, int32_t fallback_bid);

static int32_t
emit_builtin_cvalue_fallback(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    if (site->ic != NULL) {
        return ctx->succ[1];
    }
    MJMethod *m = site->m;
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word,
                        ctx->be->frame_phase, NULL);
    _PyMethodJit_BePublishIp(&fbe);
    _PyJitRef fn_v = site_load_slot(site, &fbe, ctx->fn_slot);
    _PyJitRef cf = _PyMethodJit_BeEmitUnary(
        &fbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, fn_v);
    _PyJitRef ml = _PyMethodJit_BeLoadAtOff(
        &fbe, cf, (int64_t)offsetof(PyCFunctionObject, m_ml), _PyJIT_REP_PTR);
    _PyJitRef meth = _PyMethodJit_BeLoadAtOff(
        &fbe, ml, (int64_t)offsetof(PyMethodDef, ml_meth), _PyJIT_REP_PTR);
    _PyJitRef self_v = _PyMethodJit_BeLoadAtOff(
        &fbe, cf, (int64_t)offsetof(PyCFunctionObject, m_self), _PyJIT_REP_WORD);
    const _PyIRWord *wp = &site->words[site->word_idx];
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = ctx->call_op;
    fb_blk->u.cases.call_nargs = (uint8_t)(2 + ctx->arg_n);
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, ctx->call_op);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = meth;
    fb_blk->u.cases.call_args[1] = self_v;
    for (int i = 0; i < ctx->arg_n; i++) {
        int aslot = _PyIR_CallOperand(wp, i);
        fb_blk->u.cases.call_args[2 + i] = site_load_slot(site, &fbe, aslot);
    }
    for (int ci = 0; ci < 2; ci++) {
        fb_blk->succ[ci] = ctx->succ[ci];
        fb_blk->u.cases.payload_slot[ci] = ctx->pslot[ci];
        fb_blk->u.cases.second_slot[ci] = -1;
    }
    return fallback_bid;
}

static int
emit_intrinsic_issubclass(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    MJMethod *m = site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (ok_pslot < 0 || ctx->arg_n != 2 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int32_t fallback_bid = emit_builtin_cvalue_fallback(ctx);
    if (fallback_bid < 0) {
        return -1;
    }
    int32_t true_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t sub_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t false_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (true_bid < 0 || sub_bid < 0 || false_bid < 0) {
        return -1;
    }

    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ctx->args[0],
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)ctx->expected_meth),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cls_v = ctx->args[2];
    _PyJitRef cot_v = ctx->args[3];
    _PyJitRef cls_is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, cls_v);
    if (_PyMethodJit_BeEmitGuard(be, cls_is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cot_is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, cot_v);
    if (_PyMethodJit_BeEmitGuard(be, cot_is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cls_o = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, cls_v);
    _PyJitRef cot_o = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, cot_v);
    _PyJitRef cot_tp = _PyMethodJit_BeLoadFieldCached(
        be, cot_o, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, cot_tp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyType_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef same = be_cmp_bool(be, _PyJIT_OP_arith_Eq, cls_o, cot_o);
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = same;
    be_block(be)->succ[0] = true_bid;
    be_block(be)->succ[1] = sub_bid;

    /* TRUE epilogue */
    MJBlockEmit tbe;
    _PyMethodJit_BeInit(&tbe, m, true_bid, site->py_word, be->frame_phase, NULL);
    _PyMethodJit_BeStoreTpl(
        &tbe, (uint16_t)ok_pslot,
        _PyMethodJit_BeConst(&tbe, _PyJIT_REP_WORD,
                             (int64_t)_PyValue_Word(PyValue_True)));
    be_block(&tbe)->term = MJ_TERM_JUMP;
    be_block(&tbe)->succ[0] = ok_bid;

    /* Subtype check via tp_primary_supers (matching _PyType_IsSubtypeFast) */
    const _PyIRWord *wp = &site->words[site->word_idx];
    int cls_slot = _PyIR_CallOperand(wp, 0);
    int cot_slot = _PyIR_CallOperand(wp, 1);
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, sub_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef s_cls = _PyMethodJit_BeEmitUnary(
        &sbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &sbe, cls_slot));
    _PyJitRef s_cot = _PyMethodJit_BeEmitUnary(
        &sbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &sbe, cot_slot));
    _PyJitRef s_clstp = _PyMethodJit_BeLoadFieldCached(
        &sbe, s_cls, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&sbe, _PyJIT_OP_arith_Eq, s_clstp,
                     _PyMethodJit_BeConst(&sbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyType_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef d = _PyMethodJit_BeLoadU8At(
        &sbe, s_cot, (int64_t)offsetof(PyTypeObject, tp_primary_depth));
    _PyJitRef dm1 = _PyMethodJit_BeEmitBinop(
        &sbe, _PyJIT_OP_arith_Sub, _PyJIT_REP_I64,
        d, _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64, 1));
    if (be_guard_cmp(&sbe, _PyJIT_OP_arith_LtU, dm1,
                     _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64,
                                          _Py_PRIMARY_SUPERS_DEPTH),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef saddr = be_ptr_at_indexed_off(
        &sbe, s_cls, dm1, 3, (int64_t)offsetof(PyTypeObject, tp_primary_supers));
    _PyJitRef sup = _PyMethodJit_BeLoadAtOff(&sbe, saddr, 0, _PyJIT_REP_PTR);
    _PyJitRef hit = be_cmp_bool(&sbe, _PyJIT_OP_arith_Eq, sup, s_cot);
    be_block(&sbe)->term = MJ_TERM_BRANCH;
    be_block(&sbe)->u.branch.cond = hit;
    be_block(&sbe)->succ[0] = true_bid;
    be_block(&sbe)->succ[1] = false_bid;

    /* FALSE epilogue: confirm tp_mro_in_primary != 0 (no MI fallback needed) */
    MJBlockEmit flbe;
    _PyMethodJit_BeInit(&flbe, m, false_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef f_cls = _PyMethodJit_BeEmitUnary(
        &flbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &flbe, cls_slot));
    _PyJitRef in_prim = _PyMethodJit_BeLoadU8At(
        &flbe, f_cls, (int64_t)offsetof(PyTypeObject, tp_mro_in_primary));
    if (be_guard_cmp(&flbe, _PyJIT_OP_arith_Ne, in_prim,
                     _PyMethodJit_BeConst(&flbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(
        &flbe, (uint16_t)ok_pslot,
        _PyMethodJit_BeConst(&flbe, _PyJIT_REP_WORD,
                             (int64_t)_PyValue_Word(PyValue_False)));
    be_block(&flbe)->term = MJ_TERM_JUMP;
    be_block(&flbe)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

static int
resolve_call_arg_cacheable_name(const MJInlineSite *site, const MJBlockEmit *be,
                                _PyJitRef name_ref, int name_slot,
                                int64_t *out_word, PyObject **out_name)
{
    int64_t name_word = 0;
    if (!resolve_call_arg_const_word(site, be, name_ref, name_slot, &name_word)) {
        return 0;
    }
    PyValueBorrow nv = { (uintptr_t)name_word };
    if (!PyValue_IsObject(nv)) {
        return 0;
    }
    PyObject *name = PyValue_AsKnownObjectBorrow(nv);
    if (!PyUnicode_CheckExact(name) || !_Py_TYPECACHE_CACHEABLE_NAME(name)) {
        return 0;
    }
    *out_word = name_word;
    *out_name = name;
    return 1;
}

static int
emit_intrinsic_getattr(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    MJMethod *m = site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (ok_pslot < 0 || ctx->arg_n < 2 || ctx->arg_n > 3 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    const _PyIRWord *wp = &site->words[site->word_idx];
    int obj_slot = _PyIR_CallOperand(wp, 0);
    int name_slot = _PyIR_CallOperand(wp, 1);
    int def_slot = (ctx->arg_n == 3) ? _PyIR_CallOperand(wp, 2) : -1;
    _PyJitRef name_ref = ctx->args[3];
    const _PyJitIR *ir = be_block(be)->ir;
    int name_is_const = (name_ref < ir->nins &&
                         ir->ins[name_ref].op == _PyJIT_OP_trace_Const);
    int64_t name_word = 0;
    PyObject *name = NULL;
    if (!resolve_call_arg_cacheable_name(site, be, name_ref, name_slot,
                                         &name_word, &name)) {
        return 0;
    }

    int32_t fallback_bid = emit_builtin_cvalue_fallback(ctx);
    if (fallback_bid < 0) {
        return -1;
    }
    int32_t absent_bid = fallback_bid;
    if (def_slot >= 0) {
        absent_bid = _PyMethodJit_NewBlock(m, -1, 0);
        if (absent_bid < 0) {
            return -1;
        }
        MJBlockEmit dbe;
        _PyMethodJit_BeInit(&dbe, m, absent_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef dval = _PyMethodJit_BeDup(&dbe, site_load_slot(site, &dbe, def_slot));
        _PyMethodJit_BeStoreTpl(&dbe, (uint16_t)ok_pslot, dval);
        be_block(&dbe)->term = MJ_TERM_JUMP;
        be_block(&dbe)->succ[0] = ok_bid;
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ctx->args[0],
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)ctx->expected_meth),
                     fallback_bid) < 0) {
        return -1;
    }
    if (!name_is_const &&
        be_guard_cmp(be, _PyJIT_OP_arith_Eq, name_ref,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, name_word),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj_v = ctx->args[2];
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, obj_v);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, obj_v);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);

    int32_t non_generic_bid = fallback_bid;
    if (metatype_name_has_no_data_descr(&PyType_Type, name)) {
        non_generic_bid = emit_type_getattr_l1_block(
            site, be->frame_phase, ctx->next_slot, obj_slot, name, 0, ok_bid, ok_pslot,
            fallback_bid, 0);
        if (non_generic_bid < 0) {
            return -1;
        }
    }
    _PyJitRef getattro = _PyMethodJit_BeLoadAtOff(
        be, tp, (int64_t)offsetof(PyTypeObject, tp_value.getattro), _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, getattro,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)_PyObject_GenericGetAttrValue),
                     non_generic_bid) < 0) {
        return -1;
    }
    int32_t l1_hit_bid = -1;
    int16_t entry_slot = -1;
    if (be_emit_l1_probe(m, site->py_word, be->frame_phase, site, ctx->next_slot,
                              be, tp, name, obj_slot, 0, fallback_bid,
                              &l1_hit_bid, &entry_slot) < 0) {
        return -1;
    }
    if (emit_getattr_l1_hit_blocks(site, be->frame_phase, ctx->next_slot, l1_hit_bid,
                                   entry_slot, obj_slot, ok_bid, ok_pslot,
                                   absent_bid, fallback_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

/* Inline hasattr(obj, "const_name") via the L1 type cache for generic
 * getattro types. Handles DESCR_NONE (inline slot, no-dict, not-in-keys,
 * both present and cached-absent) and DESCR_FUNC (always True without
 * allocating a bound method); descriptors that may raise fall back to C. */
static int
emit_intrinsic_hasattr(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    MJMethod *m = site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (ok_pslot < 0 || ctx->arg_n != 2 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    const _PyIRWord *wp = &site->words[site->word_idx];
    int obj_slot = _PyIR_CallOperand(wp, 0);
    int name_slot = _PyIR_CallOperand(wp, 1);
    _PyJitRef name_ref = ctx->args[3];
    const _PyJitIR *ir = be_block(be)->ir;
    int name_is_const = (name_ref < ir->nins &&
                         ir->ins[name_ref].op == _PyJIT_OP_trace_Const);
    int64_t name_word = 0;
    PyObject *name = NULL;
    if (!resolve_call_arg_cacheable_name(site, be, name_ref, name_slot,
                                         &name_word, &name)) {
        return 0;
    }

    int32_t fallback_bid = emit_builtin_cvalue_fallback(ctx);
    int32_t true_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t false_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t check_cval_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t other_kind_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t not_in_keys_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0 || true_bid < 0 || false_bid < 0 ||
        check_cval_bid < 0 || other_kind_bid < 0 || not_in_keys_bid < 0) {
        return -1;
    }

    MJBlockEmit tbe;
    _PyMethodJit_BeInit(&tbe, m, true_bid, site->py_word, be->frame_phase, NULL);
    _PyMethodJit_BeStoreTpl(
        &tbe, (uint16_t)ok_pslot,
        _PyMethodJit_BeConst(&tbe, _PyJIT_REP_WORD,
                             (int64_t)_PyValue_Word(PyValue_True)));
    be_block(&tbe)->term = MJ_TERM_JUMP;
    be_block(&tbe)->succ[0] = ok_bid;

    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, false_bid, site->py_word, be->frame_phase, NULL);
    _PyMethodJit_BeStoreTpl(
        &fbe, (uint16_t)ok_pslot,
        _PyMethodJit_BeConst(&fbe, _PyJIT_REP_WORD,
                             (int64_t)_PyValue_Word(PyValue_False)));
    be_block(&fbe)->term = MJ_TERM_JUMP;
    be_block(&fbe)->succ[0] = ok_bid;

    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ctx->args[0],
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)ctx->expected_meth),
                     fallback_bid) < 0) {
        return -1;
    }
    if (!name_is_const &&
        be_guard_cmp(be, _PyJIT_OP_arith_Eq, name_ref,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, name_word),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj_v = ctx->args[2];
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, obj_v);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, obj_v);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef getattro = _PyMethodJit_BeLoadAtOff(
        be, tp, (int64_t)offsetof(PyTypeObject, tp_value.getattro), _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, getattro,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)_PyObject_GenericGetAttrValue),
                     fallback_bid) < 0) {
        return -1;
    }
    int32_t l1_hit_bid = -1;
    int16_t entry_slot = -1;
    if (be_emit_l1_probe(m, site->py_word, be->frame_phase, site, ctx->next_slot,
                              be, tp, name, obj_slot, 0, fallback_bid,
                              &l1_hit_bid, &entry_slot) < 0) {
        return -1;
    }

    MJBlockEmit hbe;
    _PyMethodJit_BeInit(&hbe, m, l1_hit_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef entry = _PyMethodJit_BeLoadTpl(&hbe, (uint16_t)entry_slot, _PyJIT_REP_PTR);
    _PyJitRef kind = _PyMethodJit_BeLoadU8At(&hbe, entry, (int64_t)_Py_TYPECACHE_L1_OFF_INST_KIND);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_Eq, kind,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64,
                                          (int64_t)(_Py_TYPECACHE_INST_INLINE_SLOT |
                                                    _Py_TYPECACHE_DESCR_NONE)),
                     other_kind_bid) < 0) {
        return -1;
    }
    _PyJitRef h_obj = _PyMethodJit_BeEmitUnary(
        &hbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &hbe, obj_slot));
    _PyJitRef bsize = _PyMethodJit_BeLoadU16At(&hbe, entry, (int64_t)_Py_TYPECACHE_L1_OFF_BASICSIZE);
    _PyJitRef values = _PyMethodJit_BeEmitBinop(
        &hbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, h_obj, bsize);
    _PyJitRef valid = _PyMethodJit_BeLoadU8At(
        &hbe, values, (int64_t)offsetof(PyDictValues, valid));
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_Ne, valid,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cap = _PyMethodJit_BeLoadU8At(
        &hbe, values, (int64_t)offsetof(PyDictValues, capacity));
    _PyJitRef ix = _PyMethodJit_BeLoadU8At(&hbe, entry, (int64_t)_Py_TYPECACHE_L1_OFF_INST_IX);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_LtU, ix, cap, check_cval_bid) < 0) {
        return -1;
    }
    _PyJitRef saddr = be_ptr_at_indexed_off(
        &hbe, values, ix, 3, (int64_t)offsetof(PyDictValues, values));
    _PyJitRef val = _PyMethodJit_BeLoadAtOff(&hbe, saddr, 0, _PyJIT_REP_WORD);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_Ne, val,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD, 0),
                     check_cval_bid) < 0) {
        return -1;
    }
    be_block(&hbe)->term = MJ_TERM_JUMP;
    be_block(&hbe)->succ[0] = true_bid;

    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, check_cval_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef c_entry = _PyMethodJit_BeLoadTpl(&cbe, (uint16_t)entry_slot, _PyJIT_REP_PTR);
    _PyJitRef cval = _PyMethodJit_BeLoadAtOff(
        &cbe, c_entry, (int64_t)_Py_TYPECACHE_L1_OFF_VALUE, _PyJIT_REP_WORD);
    _PyJitRef present = be_cmp_bool(
        &cbe, _PyJIT_OP_arith_Ne, cval,
        _PyMethodJit_BeConst(&cbe, _PyJIT_REP_WORD, 0));
    be_block(&cbe)->term = MJ_TERM_BRANCH;
    be_block(&cbe)->u.branch.cond = present;
    be_block(&cbe)->succ[0] = true_bid;
    be_block(&cbe)->succ[1] = false_bid;

    MJBlockEmit nbe;
    _PyMethodJit_BeInit(&nbe, m, not_in_keys_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef n_entry = _PyMethodJit_BeLoadTpl(&nbe, (uint16_t)entry_slot, _PyJIT_REP_PTR);
    _PyJitRef n_obj = _PyMethodJit_BeEmitUnary(
        &nbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &nbe, obj_slot));
    _PyJitRef n_bsize = _PyMethodJit_BeLoadU16At(&nbe, n_entry, (int64_t)_Py_TYPECACHE_L1_OFF_BASICSIZE);
    _PyJitRef n_vals = _PyMethodJit_BeEmitBinop(
        &nbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, n_obj, n_bsize);
    _PyJitRef n_valid = _PyMethodJit_BeLoadU8At(
        &nbe, n_vals, (int64_t)offsetof(PyDictValues, valid));
    if (be_guard_cmp(&nbe, _PyJIT_OP_arith_Ne, n_valid,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    be_block(&nbe)->term = MJ_TERM_JUMP;
    be_block(&nbe)->succ[0] = check_cval_bid;

    MJBlockEmit okbe;
    _PyMethodJit_BeInit(&okbe, m, other_kind_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef ok_entry = _PyMethodJit_BeLoadTpl(&okbe, (uint16_t)entry_slot, _PyJIT_REP_PTR);
    _PyJitRef ok_kind = _PyMethodJit_BeLoadU8At(&okbe, ok_entry, (int64_t)_Py_TYPECACHE_L1_OFF_INST_KIND);
    if (be_guard_cmp(&okbe, _PyJIT_OP_arith_Ne, ok_kind,
                     _PyMethodJit_BeConst(&okbe, _PyJIT_REP_I64,
                                          (int64_t)(_Py_TYPECACHE_INST_NO_DICT |
                                                    _Py_TYPECACHE_DESCR_NONE)),
                     check_cval_bid) < 0) {
        return -1;
    }
    if (be_guard_cmp(&okbe, _PyJIT_OP_arith_Ne, ok_kind,
                     _PyMethodJit_BeConst(&okbe, _PyJIT_REP_I64,
                                          (int64_t)(_Py_TYPECACHE_INST_NOT_IN_KEYS |
                                                    _Py_TYPECACHE_DESCR_NONE)),
                     not_in_keys_bid) < 0) {
        return -1;
    }
    _PyJitRef ok_dk = be_arith_i64(
        &okbe, _PyJIT_OP_arith_And, ok_kind,
        _PyMethodJit_BeConst(&okbe, _PyJIT_REP_I64, (int64_t)_Py_TYPECACHE_DESCR_MASK));
    if (be_guard_cmp(&okbe, _PyJIT_OP_arith_Eq, ok_dk,
                     _PyMethodJit_BeConst(&okbe, _PyJIT_REP_I64,
                                          (int64_t)_Py_TYPECACHE_DESCR_FUNC),
                     fallback_bid) < 0) {
        return -1;
    }
    be_block(&okbe)->term = MJ_TERM_JUMP;
    be_block(&okbe)->succ[0] = true_bid;
    return m->failed ? -1 : 1;
}

static int32_t
emit_class_values_fallback(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    if (site->ic != NULL) {
        return ctx->succ[1];
    }
    MJMethod *m = site->m;
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word,
                        ctx->be->frame_phase, NULL);
    _PyMethodJit_BePublishIp(&fbe);
    const _PyIRWord *wp = &site->words[site->word_idx];
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_call_ClassValues;
    fb_blk->u.cases.call_nargs = 4;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_call_ClassValues);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = _PyMethodJit_BeThread(&fbe);
    fb_blk->u.cases.call_args[1] = _PyMethodJit_BeFrame(&fbe);
    fb_blk->u.cases.call_args[2] = site_load_slot(site, &fbe, ctx->fn_slot);
    fb_blk->u.cases.call_args[3] = _PyMethodJit_BeConst(
        &fbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)wp);
    for (int ci = 0; ci < 2; ci++) {
        fb_blk->succ[ci] = ctx->succ[ci];
        fb_blk->u.cases.payload_slot[ci] = ctx->pslot[ci];
        fb_blk->u.cases.second_slot[ci] = -1;
    }
    return fallback_bid;
}

/* Shared inline float/int51 -> int51 conversion for math.floor, math.ceil,
 * and int(x).  Hot path handles inline float via round_op (machine op
 * lowered to roundsd+cvttsd2si+int51 check); cold path handles inline int51
 * unchanged; everything else jumps to fail_bid. */
static int
emit_inline_float_or_int_to_int51(const MJInlineSite *site, MJBlockEmit *be,
                                  _PyJitRef x, int a0_slot, uint16_t round_op,
                                  int32_t ok_bid, int16_t ok_pslot,
                                  int32_t fail_bid)
{
    MJMethod *m = site->m;
    const _PyJitIR *ir = be_block(be)->ir;

    /* Fast path when x is already known to be an inline int51. */
    int known_int = (be->ebb != NULL &&
                     (_PyMethodJit_EbbFlags(be->ebb, x) & MJ_FACT_INT) != 0);
    if (!known_int && x < ir->nins && ir->ins[x].op == _PyJIT_OP_trace_Const) {
        PyValueBorrow cv = {(uint64_t)ir->ins[x].imm};
        if (PyValue_IsInlineInt(cv)) {
            known_int = 1;
        }
    }
    if (known_int) {
        _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, x);
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = ok_bid;
        return m->failed ? -1 : 1;
    }

    int known_float = (be->ebb != NULL &&
                       (_PyMethodJit_EbbFlags(be->ebb, x) & MJ_FACT_FLOAT) != 0);
    int32_t not_float_bid = fail_bid;
    if (!known_float) {
        int32_t int_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (int_bid < 0) {
            return -1;
        }
        MJBlockEmit ibe;
        _PyMethodJit_BeInit(&ibe, m, int_bid, site->py_word,
                            be->frame_phase, NULL);
        _PyJitRef ix = site_load_slot(site, &ibe, a0_slot);
        _PyJitRef is_int = _PyMethodJit_BeEmitBinop(
            &ibe, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, ix, ix);
        if (_PyMethodJit_BeEmitGuard(&ibe, is_int, fail_bid) < 0) {
            return -1;
        }
        _PyMethodJit_BeStoreTpl(&ibe, (uint16_t)ok_pslot, ix);
        be_block(&ibe)->term = MJ_TERM_JUMP;
        be_block(&ibe)->succ[0] = ok_bid;
        not_float_bid = int_bid;
    }

    _PyJitRef is_float = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_val_BothInlineFloat, _PyJIT_REP_BOOL, x, x);
    if (_PyMethodJit_BeEmitGuard(be, is_float, not_float_bid) < 0) {
        return -1;
    }
    _PyJitRef d = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsDouble,
                                           _PyJIT_REP_F64, x);
    _PyJitRef scaled = _PyMethodJit_BeTryFoldOp(
        be, round_op, _PyJIT_REP_SCALED, 0, 0, &d, 1);
    if (scaled == _PyJIT_NO_REF) {
        int g = _PyMethodJit_AddGuard(m, be_block(be), fail_bid);
        if (g < 0) {
            return -1;
        }
        _PyJitIns rins = {
            .op = round_op,
            .rep = _PyJIT_REP_SCALED,
            .nargs = 1,
            .own = _PyJIT_OWN_NONE,
            .keeper = _PyJIT_NO_REF,
            .snap = (uint16_t)g,
            .imm = 0,
        };
        scaled = _PyMethodJit_BeEmit(be, &rins, &d);
        _PyMethodJit_BeRecordOpResult(be, round_op, _PyJIT_REP_SCALED,
                                      0, 0, &d, 1, scaled);
    }
    _PyJitRef res = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_FromIntScaled, _PyJIT_REP_WORD, scaled);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, res);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

static int
emit_intrinsic_math_round(const MJIntrinsicCtx *ctx, uint16_t round_op)
{
    const MJInlineSite *site = ctx->site;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    int32_t miss_bid = ctx->succ[1];
    if (ok_pslot < 0 || be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 8) {
        return 0;
    }
    const _PyIRFormat *fmt = _PyIR_FormatOf(site->handler);
    if (fmt->operands != _PyIR_OPERANDS_CALL) {
        return 0;
    }
    const _PyIRWord *wp = &site->words[site->word_idx];
    int has_self = _PyIR_CallHasSelf(wp[0]);
    if ((int)IR_C(wp[0]) != has_self + 1) {
        return 0;
    }
    int a0_slot = _PyIR_CallOperand(wp, has_self);
    return emit_inline_float_or_int_to_int51(
        site, be, ctx->args[1], a0_slot, round_op, ok_bid, ok_pslot, miss_bid);
}

static int
emit_intrinsic_math_floor(const MJIntrinsicCtx *ctx)
{
    return emit_intrinsic_math_round(ctx, _PyJIT_OP_math_FloorDouble);
}

static int
emit_intrinsic_math_ceil(const MJIntrinsicCtx *ctx)
{
    return emit_intrinsic_math_round(ctx, _PyJIT_OP_math_CeilDouble);
}

static int
emit_intrinsic_int_call(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (ok_pslot < 0 || be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 10) {
        return 0;
    }
    const _PyIRWord *wp = &site->words[site->word_idx];
    int has_self = _PyIR_CallHasSelf(wp[0]);
    int total = (int)IR_C(wp[0]);
    if (total != has_self + 1) {
        return 0;
    }
    int32_t fallback_bid = emit_class_values_fallback(ctx);
    if (fallback_bid < 0) {
        return -1;
    }
    if (has_self) {
        _PyJitRef self_v = site_load_slot(site, be, _PyIR_CallOperand(wp, 0));
        _PyJitRef sp = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, self_v);
        _PyJitRef sa = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_SameBool, _PyJIT_REP_BOOL,
            sp, _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0));
        if (_PyMethodJit_BeEmitGuard(be, sa, fallback_bid) < 0) {
            return -1;
        }
    }
    _PyJitRef fn = ctx->args[2];
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, fn);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef fn_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, fn);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, fn_obj,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyLong_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    int a0_slot = _PyIR_CallOperand(wp, has_self);
    _PyJitRef x = site_load_slot(site, be, a0_slot);
    return emit_inline_float_or_int_to_int51(
        site, be, x, a0_slot, _PyJIT_OP_arith_TruncDoubleToInt51,
        ok_bid, ok_pslot, fallback_bid);
}

static MJIntrinsicEmitFn
mj_builtin_emitter(_PyJitIntrinsicId id)
{
    switch (id) {
        case _PyJIT_INTRIN_LEN:            return emit_intrinsic_len;
        case _PyJIT_INTRIN_ISINSTANCE:     return emit_intrinsic_isinstance;
        case _PyJIT_INTRIN_MATH_FLOOR:     return emit_intrinsic_math_floor;
        case _PyJIT_INTRIN_MATH_CEIL:      return emit_intrinsic_math_ceil;
        case _PyJIT_INTRIN_INT_CALL:       return emit_intrinsic_int_call;
        case _PyJIT_INTRIN_LIST_APPEND:    return emit_intrinsic_list_append;
        case _PyJIT_INTRIN_LIST_POP0:      return emit_intrinsic_list_pop0;
        case _PyJIT_INTRIN_DICT_GET:       return emit_intrinsic_dict_get;
        case _PyJIT_INTRIN_STR_STARTSWITH: return emit_intrinsic_str_startswith;
        case _PyJIT_INTRIN_STR_ENDSWITH:   return emit_intrinsic_str_endswith;
        case _PyJIT_INTRIN_ISSUBCLASS:     return emit_intrinsic_issubclass;
        case _PyJIT_INTRIN_GETATTR:        return emit_intrinsic_getattr;
        case _PyJIT_INTRIN_HASATTR:        return emit_intrinsic_hasattr;
        default:                           return NULL;
    }
}

static int
try_dispatch_builtin_intrinsic(const MJInlineSite *site, uint16_t *next_slot,
                               MJBlockEmit *be, uint16_t call_op,
                               const _PyJitRef *args, int nargs, int ncases,
                               const _PyFbHeader *fh, const int32_t *succ,
                               const int16_t *pslot)
{
    uint8_t kind;
    int match_arg_n = 0;
    int cval_arg_n = -1;
    _PyJitRef match_ref = args[0];
    if (call_op == _PyJIT_OP_call_Bound1 && ncases == 2 && nargs == 2) {
        kind = _PyJIT_INTRIN_BOUND1;
        match_arg_n = 1;
    }
    else if (call_op == _PyJIT_OP_call_Bound2 && ncases == 2 && nargs == 3) {
        kind = _PyJIT_INTRIN_BOUND2;
        match_arg_n = 2;
    }
    else if (call_op == _PyJIT_OP_call_BoundMethod2 && ncases == 2 && nargs == 3) {
        kind = _PyJIT_INTRIN_BOUND_METHOD2;
        match_arg_n = 1;
    }
    else if (call_op == _PyJIT_OP_call_ClassValues && ncases == 2 && nargs == 4 &&
             _PyIR_DeclaredArm(site->handler) == ROP_HANDLER_Call_BuiltinClass) {
        kind = _PyJIT_INTRIN_TYPE_CALL;
        match_arg_n = 1;
        match_ref = args[2];
    }
    else if (ncases == 2 &&
             call_op >= _PyJIT_OP_call_CValue0 &&
             call_op <= _PyJIT_OP_call_CValue3 &&
             nargs == (int)(call_op - _PyJIT_OP_call_CValue0) + 2) {
        int arm = _PyIR_DeclaredArm(site->handler);
        if (arm == ROP_HANDLER_Call_DescriptorFast ||
            arm == ROP_HANDLER_Call_DescriptorFastKeywords) {
            kind = _PyJIT_INTRIN_DESCR_FAST;
        }
        else if (arm == ROP_HANDLER_Call_BuiltinFast ||
                 arm == ROP_HANDLER_Call_BuiltinFastKeywords) {
            kind = _PyJIT_INTRIN_BUILTIN_FAST;
        }
        else {
            return 0;
        }
        cval_arg_n = nargs - 2;
        match_arg_n = cval_arg_n;
    }
    else {
        return 0;
    }

    const _PyFbCall *cfb = (fh != NULL && fh->kind == FB_CALL)
        ? (const _PyFbCall *)fh : NULL;
    MJIntrinsicCtx ctx = {
        .site = site,
        .next_slot = next_slot,
        .be = be,
        .call_op = call_op,
        .args = args,
        .fh = fh,
        .succ = succ,
        .pslot = pslot,
        .expected_meth = NULL,
        .arg_n = cval_arg_n,
        .self_slot = -1,
        .fn_slot = -1,
    };

    if (kind == _PyJIT_INTRIN_DESCR_FAST || kind == _PyJIT_INTRIN_BUILTIN_FAST ||
        kind == _PyJIT_INTRIN_TYPE_CALL) {
        const _PyIRFormat *fmt = _PyIR_FormatOf(site->handler);
        if (fmt->operands != _PyIR_OPERANDS_CALL) {
            return 0;
        }
        const _PyIRWord *wp = &site->words[site->word_idx];
        if (kind == _PyJIT_INTRIN_DESCR_FAST) {
            if (cval_arg_n > 2 || (int)IR_C(wp[0]) != cval_arg_n + 1) {
                return 0;
            }
            ctx.self_slot = _PyIR_CallOperand(wp, 0);
        }
        else if (kind == _PyJIT_INTRIN_BUILTIN_FAST) {
            if (_PyIR_CallHasSelf(wp[0]) || (int)IR_C(wp[0]) != cval_arg_n) {
                return 0;
            }
        }
        else {
            int has_self = _PyIR_CallHasSelf(wp[0]);
            if ((int)IR_C(wp[0]) != has_self + 1) {
                return 0;
            }
        }
        if (cfb == NULL && fmt->roles[3] == _PyIR_ROLE_FB &&
            IR_D(wp[0]) != IR_FB_SHARED) {
            const _PyFbHeader *dfh = _PyIR_FbEntry(site->words, (uint32_t)IR_D(wp[0]));
            if (dfh != NULL && dfh->kind == FB_CALL) {
                cfb = (const _PyFbCall *)dfh;
            }
        }
        ctx.fn_slot = (int)IR_B(wp[0]);
    }

    _PyJitIntrinsicMatch match;
    if (!_PyJitIntrinsic_Match(_PyInterpreterState_GET(), _PyJIT_INTRIN_METHOD,
                               kind, match_arg_n, be_block(be)->ir, match_ref,
                               cfb, &match)) {
        return 0;
    }
    MJIntrinsicEmitFn emit_fn = mj_builtin_emitter(match.desc->id);
    if (emit_fn == NULL) {
        return 0;
    }
    ctx.expected_meth = match.meth;
    return emit_fn(&ctx);
}


static int
metatype_name_has_no_data_descr(PyTypeObject *mtp, PyObject *name)
{
    PyObject *meta_attr = _PyType_LookupRef(mtp, name);
    if (meta_attr == NULL) {
        if (PyErr_Occurred()) {
            PyErr_Clear();
            return 0;
        }
        return 1;
    }
    PyTypeObject *atp = Py_TYPE(meta_attr);
    int ok = (atp->tp_descr_get == NULL || atp->tp_descr_set == NULL);
    Py_DECREF(meta_attr);
    return ok;
}

/* Return 1 if `tp` at live version `tv` uses default object.__getattribute__
 * semantics for present attributes (either direct _PyObject_GenericGetAttrValue
 * or _Py_slot_tp_getattr_hook / _Py_slot_tp_getattro with default
 * object.__getattribute__, where __getattr__ only fires on absence). */
static int
tp_uses_generic_getattro(PyTypeObject *tp, uint32_t tv)
{
    if (_PyType_VALUE_SLOT(tp, getattro) == _PyObject_GenericGetAttrValue) {
        return 1;
    }
    if (tp->tp_getattro == _Py_slot_tp_getattr_hook ||
        tp->tp_getattro == _Py_slot_tp_getattro)
    {
        _PyTypeCacheResult ga =
            _PyTypeCache_LookupResult(tp, &_Py_ID(__getattribute__));
        if (ga.version == tv &&
            (PyValue_IsNull(ga.value) ||
             (PyValue_IsObject(ga.value) &&
              PyValue_AsKnownObjectBorrow(ga.value) ==
                  _PyInterpreterState_GET()->callable_cache.object__getattribute__)))
        {
            return 1;
        }
    }
    return 0;
}

typedef enum {
    MJ_PIC_NONE = 0,
    MJ_PIC_INLINE_SLOT,
    MJ_PIC_NO_DICT_VAL,
    MJ_PIC_NOT_IN_KEYS_VAL,
    MJ_PIC_MEMBER_VAL,
    MJ_PIC_MEMBER_OBJ,
    MJ_PIC_METHOD_NODICT,
    MJ_PIC_METHOD_VALUES,
    MJ_PIC_METHOD_INLINE_SLOT,
} MJAttrPicKind;

typedef struct {
    MJAttrPicKind kind;
    uint32_t tp_ver;
    uint16_t basicsize;
    uint8_t ix;
    uint8_t allow_none;
    int64_t member_offset;
    int64_t class_val;
} MJAttrPicRow;

typedef struct {
    int op_mode;           /* 0 = GetAttr, 1 = GetMethod, 2 = StoreAttr */
    int is_type_receiver;  /* 1 = obj is a PyTypeObject (Class-Attr PIC) */
    int obj_slot;
    int val_slot;
    int val_is_const;
    int64_t val_const_word;
} MJAttrPicOpts;

/* Snapshot up to FB_POLY_SIZE live polymorphic receiver types from fh->poly
 * (FB_POLY sites only; FB_MEGA sites go directly to the inline L1 probe)
 * and classify their current L1/L2 attribute lookup for a tight PIC ladder.
 * Sets *out_total_poly (if non-NULL) to the number of populated poly slots so
 * callers can tell whether all observed types are covered by the PIC.
 * op_mode: 0 = GetAttr, 1 = GetMethod, 2 = StoreAttr. */
static int
mj_collect_attr_pic(const MJInlineSite *site, const _PyFbHeader *fh,
                    PyObject *name, int op_mode,
                    MJAttrPicRow out[FB_POLY_SIZE], int *out_total_poly)
{
    if (out_total_poly != NULL) {
        *out_total_poly = 0;
    }
    if (fh == NULL || fh->state != FB_POLY ||
        fh->poly < sizeof(_PyFbPoly) || site->words == NULL) {
        return 0;
    }
    _PyFbBlock *fb_block = _PyIR_FbBlock((_PyIRWord *)site->words);
    if (fb_block == NULL || fb_block->poly == NULL) {
        return 0;
    }
    const _PyFbPoly *poly = _PyFb_PolyOf(fb_block, fh);
    int nrows = 0;
    int total_poly = 0;
    for (int i = 0; i < FB_POLY_SIZE; i++) {
        uint16_t h = FT_ATOMIC_LOAD_UINT16_RELAXED(poly->handler[i]);
        if (h == 0) {
            break;
        }
        total_poly++;
        if (op_mode == 0 && h == ROP_HANDLER_GetAttr_Class) {
            continue;
        }
        uint32_t tv = poly->type_version[i];
        if (tv == 0) {
            continue;
        }
        int dup = 0;
        for (int j = 0; j < nrows; j++) {
            if (out[j].tp_ver == tv) {
                dup = 1;
                break;
            }
        }
        if (dup) {
            continue;
        }
        PyTypeObject *tp = _PyType_LookupByVersion(tv);
        if (tp == NULL || tp->tp_version_tag != tv) {
            continue;
        }
        if (op_mode == 2) {
            if (_PyType_VALUE_SLOT(tp, setattro) != _PyObject_GenericSetAttrValue) {
                continue;
            }
        }
        else {
            if (!tp_uses_generic_getattro(tp, tv)) {
                continue;
            }
        }
        _PyTypeCacheResult r = _PyTypeCache_LookupResult(tp, name);
        if (r.version != tv) {
            continue;
        }
        uint8_t ik = _Py_TYPECACHE_INST_KIND(r.inst_kind);
        uint8_t dk = _Py_TYPECACHE_DESCR_KIND(r.inst_kind);
        MJAttrPicRow row = { .kind = MJ_PIC_NONE, .tp_ver = tv };

        if (op_mode == 0) {
            if (dk == _Py_TYPECACHE_DESCR_NONE) {
                if (ik == _Py_TYPECACHE_INST_INLINE_SLOT && r.inst_basicsize > 0) {
                    row.kind = MJ_PIC_INLINE_SLOT;
                    row.basicsize = r.inst_basicsize;
                    row.ix = r.inst_ix;
                    row.class_val = (int64_t)_PyValue_Word(r.value);
                }
                else if (ik == _Py_TYPECACHE_INST_NO_DICT && !PyValue_IsNull(r.value)) {
                    row.kind = MJ_PIC_NO_DICT_VAL;
                    row.class_val = (int64_t)_PyValue_Word(r.value);
                }
                else if (ik == _Py_TYPECACHE_INST_NOT_IN_KEYS &&
                         r.inst_basicsize > 0 && !PyValue_IsNull(r.value)) {
                    row.kind = MJ_PIC_NOT_IN_KEYS_VAL;
                    row.basicsize = r.inst_basicsize;
                    row.class_val = (int64_t)_PyValue_Word(r.value);
                }
            }
            else if (dk == _Py_TYPECACHE_DESCR_DATA &&
                     !PyValue_IsNull(r.value) && PyValue_IsObject(r.value)) {
                PyObject *descr = PyValue_AsKnownObjectBorrow(r.value);
                if (Py_IS_TYPE(descr, &PyMemberDescr_Type)) {
                    PyMemberDef *member = ((PyMemberDescrObject *)descr)->d_member;
                    if ((member->flags & (Py_AUDIT_READ | Py_RELATIVE_OFFSET |
                                          _Py_AFTER_ITEMS)) == 0 &&
                        _PyType_IsSubtypeFast(tp, PyDescr_TYPE(descr))) {
                        if (member->type == _Py_T_VALUE_EX ||
                            member->type == _Py_T_VALUE) {
                            row.kind = MJ_PIC_MEMBER_VAL;
                            row.member_offset = (int64_t)member->offset;
                            row.allow_none = (member->type == _Py_T_VALUE) ? 1 : 0;
                        }
                        else if (member->type == Py_T_OBJECT_EX ||
                                 member->type == _Py_T_OBJECT) {
                            row.kind = MJ_PIC_MEMBER_OBJ;
                            row.member_offset = (int64_t)member->offset;
                            row.allow_none = (member->type == _Py_T_OBJECT) ? 1 : 0;
                        }
                    }
                }
            }
        }
        else if (op_mode == 1) {
            if ((dk == _Py_TYPECACHE_DESCR_FUNC || dk == _Py_TYPECACHE_DESCR_METHOD) &&
                !PyValue_IsNull(r.value)) {
                if (ik == _Py_TYPECACHE_INST_NO_DICT) {
                    row.kind = MJ_PIC_METHOD_NODICT;
                    row.class_val = (int64_t)_PyValue_Word(r.value);
                }
                else if (ik == _Py_TYPECACHE_INST_NOT_IN_KEYS &&
                         r.inst_basicsize > 0) {
                    row.kind = MJ_PIC_METHOD_VALUES;
                    row.basicsize = r.inst_basicsize;
                    row.class_val = (int64_t)_PyValue_Word(r.value);
                }
                else if (ik == _Py_TYPECACHE_INST_INLINE_SLOT &&
                         r.inst_basicsize > 0) {
                    row.kind = MJ_PIC_METHOD_INLINE_SLOT;
                    row.basicsize = r.inst_basicsize;
                    row.ix = r.inst_ix;
                    row.class_val = (int64_t)_PyValue_Word(r.value);
                }
            }
        }
        else {
            if (r.inst_kind == (_Py_TYPECACHE_INST_INLINE_SLOT |
                                _Py_TYPECACHE_DESCR_NONE) &&
                (tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) &&
                r.inst_basicsize > 0) {
                row.kind = MJ_PIC_INLINE_SLOT;
                row.basicsize = r.inst_basicsize;
                row.ix = r.inst_ix;
            }
            else if (dk == _Py_TYPECACHE_DESCR_DATA &&
                     !PyValue_IsNull(r.value) && PyValue_IsObject(r.value)) {
                PyObject *descr = PyValue_AsKnownObjectBorrow(r.value);
                if (Py_IS_TYPE(descr, &PyMemberDescr_Type)) {
                    PyMemberDef *member = ((PyMemberDescrObject *)descr)->d_member;
                    if ((member->flags & (Py_READONLY | Py_RELATIVE_OFFSET |
                                          _Py_AFTER_ITEMS)) == 0 &&
                        _PyType_IsSubtypeFast(tp, PyDescr_TYPE(descr)) &&
                        (member->type == _Py_T_VALUE_EX ||
                         member->type == _Py_T_VALUE)) {
                        row.kind = MJ_PIC_MEMBER_VAL;
                        row.member_offset = (int64_t)member->offset;
                    }
                }
            }
        }

        if (row.kind != MJ_PIC_NONE) {
            out[nrows++] = row;
        }
    }
    if (out_total_poly != NULL) {
        *out_total_poly = total_poly;
    }
    return nrows;
}

/* Snapshot up to FB_POLY_SIZE polymorphic class receivers (GetAttr.Class) from
 * fh->poly (supporting both PyType_Type and a common custom metaclass such as
 * sympy's ManagedProperties / sqlalchemy's DeclarativeMeta / abc.ABCMeta whose
 * getattro is type_getattro and has no data descriptor shadowing `name`).
 * Sets *out_meta_ver to 0 for exact PyType_Type or the custom metaclass's
 * live tp_version_tag. */
static int
mj_collect_type_attr_pic(const MJInlineSite *site, const _PyFbHeader *fh,
                         PyObject *name, MJAttrPicRow out[FB_POLY_SIZE],
                         int *out_total_poly, uint32_t *out_meta_ver)
{
    if (out_total_poly != NULL) {
        *out_total_poly = 0;
    }
    if (out_meta_ver != NULL) {
        *out_meta_ver = 0;
    }
    if (fh == NULL || fh->state != FB_POLY ||
        fh->poly < sizeof(_PyFbPoly) || site->words == NULL) {
        return 0;
    }
    _PyFbBlock *fb_block = _PyIR_FbBlock((_PyIRWord *)site->words);
    if (fb_block == NULL || fb_block->poly == NULL) {
        return 0;
    }
    const _PyFbPoly *poly = _PyFb_PolyOf(fb_block, fh);
    int nrows = 0;
    int total_poly = 0;
    int have_meta = 0;
    uint32_t common_meta_ver = 0;
    for (int i = 0; i < FB_POLY_SIZE; i++) {
        uint16_t h = FT_ATOMIC_LOAD_UINT16_RELAXED(poly->handler[i]);
        if (h == 0) {
            break;
        }
        total_poly++;
        if (h != ROP_HANDLER_GetAttr_Class) {
            continue;
        }
        /* For GetAttr.Class, fb->class_version aliases dict_version -> poly->aux[i]. */
        uint32_t tv = poly->aux[i];
        if (tv == 0) {
            continue;
        }
        int dup = 0;
        for (int j = 0; j < nrows; j++) {
            if (out[j].tp_ver == tv) {
                dup = 1;
                break;
            }
        }
        if (dup) {
            continue;
        }
        PyTypeObject *cls = _PyType_LookupByVersion(tv);
        if (cls == NULL || cls->tp_version_tag != tv) {
            continue;
        }
        PyTypeObject *mtp = Py_TYPE(cls);
        if ((mtp->tp_flags & Py_TPFLAGS_TYPE_SUBCLASS) == 0 ||
            _PyType_VALUE_SLOT(mtp, getattro) !=
                _PyType_VALUE_SLOT(&PyType_Type, getattro)) {
            continue;
        }
        uint32_t mver = 0;
        if (mtp != &PyType_Type) {
            mver = mtp->tp_version_tag;
            if (mver == 0) {
                continue;
            }
        }
        if (have_meta) {
            if (mver != common_meta_ver) {
                continue;
            }
        }
        else {
            if (!metatype_name_has_no_data_descr(mtp, name)) {
                continue;
            }
            have_meta = 1;
            common_meta_ver = mver;
        }
        _PyTypeCacheResult r = _PyTypeCache_LookupResult(cls, name);
        if (r.version != tv || PyValue_IsNull(r.value)) {
            continue;
        }
        uint8_t dk = _Py_TYPECACHE_DESCR_KIND(r.inst_kind);
        int direct = (dk == _Py_TYPECACHE_DESCR_NONE ||
                      dk == _Py_TYPECACHE_DESCR_FUNC ||
                      dk == _Py_TYPECACHE_DESCR_METHOD);
        if (!direct && PyValue_IsObject(r.value)) {
            PyTypeObject *atp = Py_TYPE(PyValue_AsKnownObjectBorrow(r.value));
            direct = (atp == &PyWrapperDescr_Type ||
                      atp == &PyMethodDescr_Type ||
                      atp == &PyFunction_Type ||
                      atp == &PyMemberDescr_Type ||
                      atp == &PyGetSetDescr_Type);
        }
        if (!direct) {
            continue;
        }
        out[nrows++] = (MJAttrPicRow){
            .kind = MJ_PIC_NO_DICT_VAL,
            .tp_ver = tv,
            .class_val = (int64_t)_PyValue_Word(r.value),
        };
    }
    if (out_total_poly != NULL) {
        *out_total_poly = total_poly;
    }
    if (out_meta_ver != NULL && nrows > 0) {
        *out_meta_ver = common_meta_ver;
    }
    return nrows;
}

static uint32_t
mj_find_poly_custom_metaver(const MJInlineSite *site, const _PyFbHeader *fh,
                            PyObject *name)
{
    if (fh == NULL || (fh->state != FB_POLY && fh->state != FB_MEGA) ||
        fh->poly < sizeof(_PyFbPoly) || site->words == NULL) {
        return 0;
    }
    _PyFbBlock *fb_block = _PyIR_FbBlock((_PyIRWord *)site->words);
    if (fb_block == NULL || fb_block->poly == NULL) {
        return 0;
    }
    const _PyFbPoly *poly = _PyFb_PolyOf(fb_block, fh);
    for (int i = 0; i < FB_POLY_SIZE; i++) {
        uint16_t h = FT_ATOMIC_LOAD_UINT16_RELAXED(poly->handler[i]);
        if (h == 0) {
            break;
        }
        if (h != ROP_HANDLER_GetAttr_Class) {
            continue;
        }
        uint32_t cls_ver = poly->aux[i];
        if (cls_ver == 0) {
            continue;
        }
        PyTypeObject *cls = _PyType_LookupByVersion(cls_ver);
        if (cls == NULL || cls->tp_version_tag != cls_ver) {
            continue;
        }
        PyTypeObject *mtp = Py_TYPE(cls);
        if (mtp == &PyType_Type ||
            (mtp->tp_flags & Py_TPFLAGS_TYPE_SUBCLASS) == 0 ||
            _PyType_VALUE_SLOT(mtp, getattro) !=
                _PyType_VALUE_SLOT(&PyType_Type, getattro)) {
            continue;
        }
        uint32_t mver = mtp->tp_version_tag;
        if (mver != 0 && metatype_name_has_no_data_descr(mtp, name)) {
            return mver;
        }
    }
    return 0;
}

static int32_t
emit_type_getattr_l1_block(const MJInlineSite *site, MJFramePhase phase,
                           uint16_t *next_slot, int obj_slot, PyObject *name,
                           uint32_t alt_meta_ver,
                           int32_t ok_bid, int16_t ok_pslot,
                           int32_t fallback_bid, int is_cold)
{
    MJMethod *m = site->m;
    static_assert(_Py_TYPECACHE_DESCR_NONE == 4 &&
                  _Py_TYPECACHE_DESCR_FUNC == 8 &&
                  _Py_TYPECACHE_DESCR_METHOD == 12 &&
                  _Py_TYPECACHE_DESCR_DATA == 16 &&
                  _Py_TYPECACHE_DESCR_MASK == 0x1Cu,
                  "Type L1 descr_kind range check assumes contiguous DESCR_* bits");
    int allow_pytype = metatype_name_has_no_data_descr(&PyType_Type, name);
    if (!allow_pytype && alt_meta_ver == 0) {
        return fallback_bid;
    }
    int32_t type_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t wrap_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    if (type_bid < 0 || wrap_bid < 0) {
        return -1;
    }
    MJBlockEmit tbe;
    _PyMethodJit_BeInit(&tbe, m, type_bid, site->py_word, phase, NULL);
    _PyJitRef tv = site_load_slot(site, &tbe, obj_slot);
    _PyJitRef to = _PyMethodJit_BeEmitUnary(
        &tbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, tv);
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &tbe, to, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);

    MJBlockEmit probe_be;
    MJBlockEmit *pbe = &tbe;
    _PyJitRef p_to = to;
    if (allow_pytype && alt_meta_ver == 0) {
        if (be_guard_cmp(&tbe, _PyJIT_OP_arith_Eq, ttp,
                         _PyMethodJit_BeConst(&tbe, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyType_Type),
                         fallback_bid) < 0) {
            return -1;
        }
    }
    else if (!allow_pytype) {
        _PyJitRef ttp_ver = _PyMethodJit_BeLoadU32At(
            &tbe, ttp, (int64_t)offsetof(PyTypeObject, tp_version_tag));
        if (be_guard_cmp(&tbe, _PyJIT_OP_arith_Eq, ttp_ver,
                         _PyMethodJit_BeConst(&tbe, _PyJIT_REP_I64,
                                              (int64_t)alt_meta_ver),
                         fallback_bid) < 0) {
            return -1;
        }
    }
    else {
        int32_t alt_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
        int32_t l1_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
        if (alt_bid < 0 || l1_bid < 0) {
            return -1;
        }
        _PyJitRef is_pytype = be_cmp_bool(
            &tbe, _PyJIT_OP_arith_Eq, ttp,
            _PyMethodJit_BeConst(&tbe, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)&PyType_Type));
        be_block(&tbe)->term = MJ_TERM_BRANCH;
        be_block(&tbe)->u.branch.cond = is_pytype;
        be_block(&tbe)->succ[0] = l1_bid;
        be_block(&tbe)->succ[1] = alt_bid;

        MJBlockEmit abe;
        _PyMethodJit_BeInit(&abe, m, alt_bid, site->py_word, phase, NULL);
        _PyJitRef a_to = _PyMethodJit_BeEmitUnary(
            &abe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
            site_load_slot(site, &abe, obj_slot));
        _PyJitRef a_ttp = _PyMethodJit_BeLoadFieldCached(
            &abe, a_to, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        _PyJitRef a_ver = _PyMethodJit_BeLoadU32At(
            &abe, a_ttp, (int64_t)offsetof(PyTypeObject, tp_version_tag));
        if (be_guard_cmp(&abe, _PyJIT_OP_arith_Eq, a_ver,
                         _PyMethodJit_BeConst(&abe, _PyJIT_REP_I64,
                                              (int64_t)alt_meta_ver),
                         fallback_bid) < 0) {
            return -1;
        }
        be_block(&abe)->term = MJ_TERM_JUMP;
        be_block(&abe)->succ[0] = l1_bid;

        _PyMethodJit_BeInit(&probe_be, m, l1_bid, site->py_word, phase, NULL);
        p_to = _PyMethodJit_BeEmitUnary(
            &probe_be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
            site_load_slot(site, &probe_be, obj_slot));
        pbe = &probe_be;
    }

    int32_t l1_hit_bid = -1;
    int16_t entry_slot = -1;
    if (be_emit_l1_probe(m, site->py_word, phase, site, next_slot,
                              pbe, p_to, name, obj_slot, 1, fallback_bid,
                              &l1_hit_bid, &entry_slot) < 0) {
        return -1;
    }

    MJBlockEmit hbe;
    _PyMethodJit_BeInit(&hbe, m, l1_hit_bid, site->py_word, phase, NULL);
    _PyJitRef entry = _PyMethodJit_BeLoadTpl(&hbe, (uint16_t)entry_slot, _PyJIT_REP_PTR);
    _PyJitRef val = _PyMethodJit_BeLoadAtOff(
        &hbe, entry, (int64_t)_Py_TYPECACHE_L1_OFF_VALUE,
        _PyJIT_REP_WORD);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_Ne, val,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    /* Stage borrowed val in ok_pslot for wrap_bid (fallback_bid overwrites it). */
    _PyMethodJit_BeStoreTpl(&hbe, (uint16_t)ok_pslot, val);
    _PyJitRef kind = _PyMethodJit_BeLoadU8At(
        &hbe, entry, (int64_t)_Py_TYPECACHE_L1_OFF_INST_KIND);
    _PyJitRef dk = be_arith_i64(
        &hbe, _PyJIT_OP_arith_And, kind,
        _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64, (int64_t)_Py_TYPECACHE_DESCR_MASK));
    _PyJitRef dk_off = be_arith_i64(
        &hbe, _PyJIT_OP_arith_Sub, dk,
        _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64, (int64_t)_Py_TYPECACHE_DESCR_NONE));
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_LtU, dk_off,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64,
                                          (int64_t)(_Py_TYPECACHE_DESCR_DATA -
                                                    _Py_TYPECACHE_DESCR_NONE)),
                     wrap_bid) < 0) {
        return -1;
    }
    _PyJitRef res = _PyMethodJit_BeDup(&hbe, val);
    _PyMethodJit_BeStoreTpl(&hbe, (uint16_t)ok_pslot, res);
    be_block(&hbe)->term = MJ_TERM_JUMP;
    be_block(&hbe)->succ[0] = ok_bid;

    /* Secondary check for built-in descriptor types that return self on a class
     * (PyWrapperDescr_Type, PyMemberDescr_Type, PyGetSetDescr_Type). */
    MJBlockEmit wbe;
    _PyMethodJit_BeInit(&wbe, m, wrap_bid, site->py_word, phase, NULL);
    _PyJitRef wval = _PyMethodJit_BeLoadTpl(&wbe, (uint16_t)ok_pslot, _PyJIT_REP_WORD);
    _PyJitRef w_is_obj = _PyMethodJit_BeEmitUnary(
        &wbe, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, wval);
    if (_PyMethodJit_BeEmitGuard(&wbe, w_is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef wo = _PyMethodJit_BeEmitUnary(
        &wbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, wval);
    _PyJitRef wtp = _PyMethodJit_BeLoadFieldCached(
        &wbe, wo, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef is_wrap = be_cmp_bool(
        &wbe, _PyJIT_OP_arith_Eq, wtp,
        _PyMethodJit_BeConst(&wbe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyWrapperDescr_Type));
    _PyJitRef is_mem = be_cmp_bool(
        &wbe, _PyJIT_OP_arith_Eq, wtp,
        _PyMethodJit_BeConst(&wbe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyMemberDescr_Type));
    _PyJitRef is_gs = be_cmp_bool(
        &wbe, _PyJIT_OP_arith_Eq, wtp,
        _PyMethodJit_BeConst(&wbe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyGetSetDescr_Type));
    _PyJitRef is_wm = _PyMethodJit_BeEmitBinop(
        &wbe, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, is_wrap, is_mem);
    _PyJitRef is_self_descr = _PyMethodJit_BeEmitBinop(
        &wbe, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, is_wm, is_gs);
    if (_PyMethodJit_BeEmitGuard(&wbe, is_self_descr, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef wres = _PyMethodJit_BeDup(&wbe, wval);
    _PyMethodJit_BeStoreTpl(&wbe, (uint16_t)ok_pslot, wres);
    be_block(&wbe)->term = MJ_TERM_JUMP;
    be_block(&wbe)->succ[0] = ok_bid;
    return type_bid;
}

/* Emit the body of a single matched GetAttr PIC row in `rbe`. */
static int
emit_getattr_pic_row(const MJInlineSite *site, MJFramePhase phase,
                     MJBlockEmit *rbe, const MJAttrPicRow *row, int obj_slot,
                     int32_t ok_bid, int16_t ok_pslot, int32_t fallback_bid)
{
    MJMethod *m = site->m;
    if (row->kind == MJ_PIC_NO_DICT_VAL) {
        _PyJitRef cv = _PyMethodJit_BeConst(rbe, _PyJIT_REP_WORD, row->class_val);
        _PyJitRef res = _PyMethodJit_BeDup(rbe, cv);
        _PyMethodJit_BeStoreTpl(rbe, (uint16_t)ok_pslot, res);
        be_block(rbe)->term = MJ_TERM_JUMP;
        be_block(rbe)->succ[0] = ok_bid;
        return m->failed ? -1 : 0;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        rbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, rbe, obj_slot));

    switch (row->kind) {
        case MJ_PIC_INLINE_SLOT: {
            int32_t null_bid = fallback_bid;
            if (row->class_val != 0) {
                null_bid = _PyMethodJit_NewBlock(m, -1, 1);
                if (null_bid < 0) {
                    return -1;
                }
                MJBlockEmit nbe;
                _PyMethodJit_BeInit(&nbe, m, null_bid, site->py_word, phase, NULL);
                _PyJitRef cv = _PyMethodJit_BeConst(&nbe, _PyJIT_REP_WORD, row->class_val);
                _PyJitRef res = _PyMethodJit_BeDup(&nbe, cv);
                _PyMethodJit_BeStoreTpl(&nbe, (uint16_t)ok_pslot, res);
                be_block(&nbe)->term = MJ_TERM_JUMP;
                be_block(&nbe)->succ[0] = ok_bid;
            }
            _PyJitRef values = _PyMethodJit_BeEmitBinop(
                rbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, obj,
                _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, (int64_t)row->basicsize));
            _PyJitRef valid = _PyMethodJit_BeLoadU8At(
                rbe, values, (int64_t)offsetof(PyDictValues, valid));
            if (be_guard_cmp(rbe, _PyJIT_OP_arith_Ne, valid,
                             _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, 0),
                             fallback_bid) < 0) {
                return -1;
            }
            _PyJitRef cap = _PyMethodJit_BeLoadU8At(
                rbe, values, (int64_t)offsetof(PyDictValues, capacity));
            if (be_guard_cmp(rbe, _PyJIT_OP_arith_LtU,
                             _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, (int64_t)row->ix),
                             cap, null_bid) < 0) {
                return -1;
            }
            int64_t slot_off = (int64_t)offsetof(PyDictValues, values) +
                               (int64_t)row->ix * (int64_t)sizeof(PyValue);
            _PyJitRef val = _PyMethodJit_BeLoadAtOff(
                rbe, values, slot_off, _PyJIT_REP_WORD);
            if (be_guard_cmp(rbe, _PyJIT_OP_arith_Ne, val,
                             _PyMethodJit_BeConst(rbe, _PyJIT_REP_WORD, 0),
                             null_bid) < 0) {
                return -1;
            }
            _PyJitRef res = _PyMethodJit_BeDup(rbe, val);
            _PyMethodJit_BeStoreTpl(rbe, (uint16_t)ok_pslot, res);
            be_block(rbe)->term = MJ_TERM_JUMP;
            be_block(rbe)->succ[0] = ok_bid;
            return m->failed ? -1 : 0;
        }
        case MJ_PIC_NOT_IN_KEYS_VAL: {
            _PyJitRef values = _PyMethodJit_BeEmitBinop(
                rbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, obj,
                _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, (int64_t)row->basicsize));
            _PyJitRef valid = _PyMethodJit_BeLoadU8At(
                rbe, values, (int64_t)offsetof(PyDictValues, valid));
            if (be_guard_cmp(rbe, _PyJIT_OP_arith_Ne, valid,
                             _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, 0),
                             fallback_bid) < 0) {
                return -1;
            }
            _PyJitRef cv = _PyMethodJit_BeConst(rbe, _PyJIT_REP_WORD, row->class_val);
            _PyJitRef res = _PyMethodJit_BeDup(rbe, cv);
            _PyMethodJit_BeStoreTpl(rbe, (uint16_t)ok_pslot, res);
            be_block(rbe)->term = MJ_TERM_JUMP;
            be_block(rbe)->succ[0] = ok_bid;
            return m->failed ? -1 : 0;
        }
        case MJ_PIC_MEMBER_VAL: {
            int32_t absent_bid = fallback_bid;
            if (row->allow_none) {
                absent_bid = _PyMethodJit_NewBlock(m, -1, 1);
                if (absent_bid < 0) {
                    return -1;
                }
                MJBlockEmit abe;
                _PyMethodJit_BeInit(&abe, m, absent_bid, site->py_word, phase, NULL);
                _PyMethodJit_BeStoreTpl(
                    &abe, (uint16_t)ok_pslot,
                    _PyMethodJit_BeConst(&abe, _PyJIT_REP_WORD,
                                         (int64_t)_PyValue_Word(PyValue_None)));
                be_block(&abe)->term = MJ_TERM_JUMP;
                be_block(&abe)->succ[0] = ok_bid;
            }
            _PyJitRef val = _PyMethodJit_BeLoadAtOff(
                rbe, obj, row->member_offset, _PyJIT_REP_WORD);
            if (be_guard_cmp(rbe, _PyJIT_OP_arith_Ne, val,
                             _PyMethodJit_BeConst(rbe, _PyJIT_REP_WORD, 0),
                             absent_bid) < 0) {
                return -1;
            }
            _PyJitRef res = _PyMethodJit_BeDup(rbe, val);
            _PyMethodJit_BeStoreTpl(rbe, (uint16_t)ok_pslot, res);
            be_block(rbe)->term = MJ_TERM_JUMP;
            be_block(rbe)->succ[0] = ok_bid;
            return m->failed ? -1 : 0;
        }
        case MJ_PIC_MEMBER_OBJ: {
            int32_t absent_bid = fallback_bid;
            if (row->allow_none) {
                absent_bid = _PyMethodJit_NewBlock(m, -1, 1);
                if (absent_bid < 0) {
                    return -1;
                }
                MJBlockEmit abe;
                _PyMethodJit_BeInit(&abe, m, absent_bid, site->py_word, phase, NULL);
                _PyMethodJit_BeStoreTpl(
                    &abe, (uint16_t)ok_pslot,
                    _PyMethodJit_BeConst(&abe, _PyJIT_REP_WORD,
                                         (int64_t)_PyValue_Word(PyValue_None)));
                be_block(&abe)->term = MJ_TERM_JUMP;
                be_block(&abe)->succ[0] = ok_bid;
            }
            _PyJitRef ptr = _PyMethodJit_BeLoadAtOff(
                rbe, obj, row->member_offset, _PyJIT_REP_PTR);
            if (be_guard_cmp(rbe, _PyJIT_OP_arith_Ne, ptr,
                             _PyMethodJit_BeConst(rbe, _PyJIT_REP_PTR, 0),
                             absent_bid) < 0) {
                return -1;
            }
            /* Non-number guard so val.FromObject preserves canonical PyValue. */
            _PyJitRef ptp = _PyMethodJit_BeLoadFieldCached(
                rbe, ptr, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
            if (be_guard_cmp(rbe, _PyJIT_OP_arith_Ne, ptp,
                             _PyMethodJit_BeConst(rbe, _PyJIT_REP_PTR,
                                                  (int64_t)(uintptr_t)&PyLong_Type),
                             fallback_bid) < 0) {
                return -1;
            }
            if (be_guard_cmp(rbe, _PyJIT_OP_arith_Ne, ptp,
                             _PyMethodJit_BeConst(rbe, _PyJIT_REP_PTR,
                                                  (int64_t)(uintptr_t)&PyFloat_Type),
                             fallback_bid) < 0) {
                return -1;
            }
            _PyJitRef val = _PyMethodJit_BeEmitUnary(
                rbe, _PyJIT_OP_val_FromObject, _PyJIT_REP_WORD, ptr);
            _PyJitRef res = _PyMethodJit_BeDup(rbe, val);
            _PyMethodJit_BeStoreTpl(rbe, (uint16_t)ok_pslot, res);
            be_block(rbe)->term = MJ_TERM_JUMP;
            be_block(rbe)->succ[0] = ok_bid;
            return m->failed ? -1 : 0;
        }
        default:
            Py_UNREACHABLE();
    }
}

/* Emit the body of a single matched GetMethod PIC row in `rbe`. */
static int
emit_getmethod_pic_row(const MJInlineSite *site, MJBlockEmit *rbe,
                       const MJAttrPicRow *row, int obj_slot,
                       int32_t ok_bid, int16_t ok_pslot, int16_t ok_sslot,
                       int32_t fallback_bid)
{
    _PyJitRef rv = site_load_slot(site, rbe, obj_slot);
    if (row->kind == MJ_PIC_METHOD_INLINE_SLOT) {
        _PyJitRef ro = _PyMethodJit_BeEmitUnary(
            rbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, rv);
        _PyJitRef vals = _PyMethodJit_BeEmitBinop(
            rbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, ro,
            _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, (int64_t)row->basicsize));
        _PyJitRef valid = _PyMethodJit_BeLoadU8At(
            rbe, vals, (int64_t)offsetof(PyDictValues, valid));
        if (be_guard_cmp(rbe, _PyJIT_OP_arith_Ne, valid,
                         _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, 0),
                         fallback_bid) < 0) {
            return -1;
        }
        int32_t ret_bid = _PyMethodJit_NewBlock(site->m, -1, be_block(rbe)->is_cold);
        if (ret_bid < 0) {
            return -1;
        }
        _PyJitRef cap = _PyMethodJit_BeLoadU8At(
            rbe, vals, (int64_t)offsetof(PyDictValues, capacity));
        if (be_guard_cmp(rbe, _PyJIT_OP_arith_LtU,
                         _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, (int64_t)row->ix),
                         cap, ret_bid) < 0) {
            return -1;
        }
        int64_t slot_off = (int64_t)offsetof(PyDictValues, values) +
                           (int64_t)row->ix * (int64_t)sizeof(PyValue);
        _PyJitRef slot_val = _PyMethodJit_BeLoadAtOff(
            rbe, vals, slot_off, _PyJIT_REP_WORD);
        if (be_guard_cmp(rbe, _PyJIT_OP_arith_Eq, slot_val,
                         _PyMethodJit_BeConst(rbe, _PyJIT_REP_WORD, 0),
                         fallback_bid) < 0) {
            return -1;
        }
        be_block(rbe)->term = MJ_TERM_JUMP;
        be_block(rbe)->succ[0] = ret_bid;

        MJBlockEmit dbe;
        _PyMethodJit_BeInit(&dbe, site->m, ret_bid, site->py_word,
                            rbe->frame_phase, NULL);
        _PyJitRef drv = site_load_slot(site, &dbe, obj_slot);
        _PyJitRef m_dup = _PyMethodJit_BeDup(
            &dbe, _PyMethodJit_BeConst(&dbe, _PyJIT_REP_WORD, row->class_val));
        _PyJitRef s_dup = _PyMethodJit_BeDup(&dbe, drv);
        _PyMethodJit_BeStoreTpl(&dbe, (uint16_t)ok_pslot, m_dup);
        _PyMethodJit_BeStoreTpl(&dbe, (uint16_t)ok_sslot, s_dup);
        be_block(&dbe)->term = MJ_TERM_JUMP;
        be_block(&dbe)->succ[0] = ok_bid;
        return site->m->failed ? -1 : 0;
    }
    if (row->kind == MJ_PIC_METHOD_VALUES) {
        _PyJitRef ro = _PyMethodJit_BeEmitUnary(
            rbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, rv);
        _PyJitRef vals = _PyMethodJit_BeEmitBinop(
            rbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, ro,
            _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, (int64_t)row->basicsize));
        _PyJitRef valid = _PyMethodJit_BeLoadU8At(
            rbe, vals, (int64_t)offsetof(PyDictValues, valid));
        if (be_guard_cmp(rbe, _PyJIT_OP_arith_Ne, valid,
                         _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, 0),
                         fallback_bid) < 0) {
            return -1;
        }
    }
    _PyJitRef m_dup = _PyMethodJit_BeDup(
        rbe, _PyMethodJit_BeConst(rbe, _PyJIT_REP_WORD, row->class_val));
    _PyJitRef s_dup = _PyMethodJit_BeDup(rbe, rv);
    _PyMethodJit_BeStoreTpl(rbe, (uint16_t)ok_pslot, m_dup);
    _PyMethodJit_BeStoreTpl(rbe, (uint16_t)ok_sslot, s_dup);
    be_block(rbe)->term = MJ_TERM_JUMP;
    be_block(rbe)->succ[0] = ok_bid;
    return site->m->failed ? -1 : 0;
}

/* Emit the body of a single matched StoreAttr PIC row in `rbe`. */
static int
emit_setattr_pic_row(const MJInlineSite *site, MJBlockEmit *rbe,
                     const MJAttrPicRow *row, const MJAttrPicOpts *opts,
                     int32_t ok_bid, int32_t fallback_bid)
{
    _PyJitRef ro = _PyMethodJit_BeEmitUnary(
        rbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, rbe, opts->obj_slot));
    if (row->kind == MJ_PIC_MEMBER_VAL) {
        _PyJitRef old = _PyMethodJit_BeLoadAtOff(
            rbe, ro, row->member_offset, _PyJIT_REP_WORD);
        _PyJitRef new_v = _PyMethodJit_BeDup(
            rbe,
            opts->val_is_const
                ? _PyMethodJit_BeConst(rbe, _PyJIT_REP_WORD, opts->val_const_word)
                : site_load_slot(site, rbe, opts->val_slot));
        _PyMethodJit_BeStoreAtOff(rbe, ro, row->member_offset, new_v);
        _PyMethodJit_BeCloseEx(rbe, old, site->ic != NULL);
        be_block(rbe)->term = MJ_TERM_JUMP;
        be_block(rbe)->succ[0] = ok_bid;
        return site->m->failed ? -1 : 0;
    }
    /* Guard _PyObject_GetManagedDict(obj) == NULL (dict watchers / split). */
    _PyJitRef mdict = _PyMethodJit_BeLoadAtOff(
        rbe, ro, (int64_t)MANAGED_DICT_OFFSET, _PyJIT_REP_PTR);
    if (be_guard_cmp(rbe, _PyJIT_OP_arith_Eq, mdict,
                     _PyMethodJit_BeConst(rbe, _PyJIT_REP_PTR, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef vals = _PyMethodJit_BeEmitBinop(
        rbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, ro,
        _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, (int64_t)row->basicsize));
    _PyJitRef valid = _PyMethodJit_BeLoadU8At(
        rbe, vals, (int64_t)offsetof(PyDictValues, valid));
    if (be_guard_cmp(rbe, _PyJIT_OP_arith_Ne, valid,
                     _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cap = _PyMethodJit_BeLoadU8At(
        rbe, vals, (int64_t)offsetof(PyDictValues, capacity));
    if (be_guard_cmp(rbe, _PyJIT_OP_arith_LtU,
                     _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, (int64_t)row->ix),
                     cap, fallback_bid) < 0) {
        return -1;
    }
    int64_t slot_off = (int64_t)offsetof(PyDictValues, values) +
                       (int64_t)row->ix * (int64_t)sizeof(PyValue);
    _PyJitRef old = _PyMethodJit_BeLoadAtOff(
        rbe, vals, slot_off, _PyJIT_REP_WORD);
    if (be_guard_cmp(rbe, _PyJIT_OP_arith_Ne, old,
                     _PyMethodJit_BeConst(rbe, _PyJIT_REP_WORD, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef new_v = _PyMethodJit_BeDup(
        rbe,
        opts->val_is_const
            ? _PyMethodJit_BeConst(rbe, _PyJIT_REP_WORD, opts->val_const_word)
            : site_load_slot(site, rbe, opts->val_slot));
    _PyMethodJit_BeStoreAtOff(rbe, vals, slot_off, new_v);
    _PyMethodJit_BeCloseEx(rbe, old, site->ic != NULL);
    be_block(rbe)->term = MJ_TERM_JUMP;
    be_block(rbe)->succ[0] = ok_bid;
    return site->m->failed ? -1 : 0;
}

static int
mj_pic_rows_same_payload(const MJAttrPicRow *a, const MJAttrPicRow *b)
{
    return a->kind == b->kind &&
           a->basicsize == b->basicsize &&
           a->ix == b->ix &&
           a->allow_none == b->allow_none &&
           a->member_offset == b->member_offset &&
           a->class_val == b->class_val;
}

static int
emit_attr_pic_row_dispatch(const MJInlineSite *site, MJFramePhase phase,
                           MJBlockEmit *rbe, const MJAttrPicRow *row,
                           const MJAttrPicOpts *opts,
                           int32_t ok_bid, int16_t ok_pslot, int16_t ok_sslot,
                           int32_t fallback_bid)
{
    if (opts->op_mode == 0) {
        return emit_getattr_pic_row(site, phase, rbe, row, opts->obj_slot,
                                    ok_bid, ok_pslot, fallback_bid);
    }
    if (opts->op_mode == 1) {
        return emit_getmethod_pic_row(site, rbe, row, opts->obj_slot,
                                      ok_bid, ok_pslot, ok_sslot, fallback_bid);
    }
    return emit_setattr_pic_row(site, rbe, row, opts, ok_bid, fallback_bid);
}

/* Shared compact 1-4 way tp_version_tag PIC ladder for FB_POLY sites across
 * GetAttr (op_mode=0, instance or TypeAttr), GetMethod (op_mode=1), and
 * StoreAttr (op_mode=2). Deduplicates identical row payloads across subclasses
 * so matching ways share one body, keeps ways 0-1 hot (ways 2-3 cold), and
 * avoids spilling tp_version_tag on the way-0 hit path. */
static int
emit_attr_pic_ladder(const MJInlineSite *site, MJBlockEmit *be,
                     uint16_t *next_slot, _PyJitRef ver_owner,
                     const MJAttrPicRow *pic_rows, int npic,
                     const MJAttrPicOpts *opts,
                     int32_t ok_bid, int16_t ok_pslot, int16_t ok_sslot,
                     int32_t miss_bid, int32_t fallback_bid)
{
    MJMethod *m = site->m;
    int group_of[FB_POLY_SIZE];
    int32_t group_bid[FB_POLY_SIZE];
    int ngroups = 0;
    for (int i = 0; i < npic; i++) {
        int found = -1;
        for (int g = 0; g < ngroups; g++) {
            if (mj_pic_rows_same_payload(&pic_rows[group_bid[g]], &pic_rows[i])) {
                found = g;
                break;
            }
        }
        if (found >= 0) {
            group_of[i] = found;
        }
        else {
            group_of[i] = ngroups;
            group_bid[ngroups] = i;
            ngroups++;
        }
    }

    _PyJitRef ver0 = _PyMethodJit_BeLoadU32At(
        be, ver_owner, (int64_t)offsetof(PyTypeObject, tp_version_tag));
    if (npic == 1) {
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ver0,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                              (int64_t)pic_rows[0].tp_ver),
                         miss_bid) < 0) {
            return -1;
        }
        if (emit_attr_pic_row_dispatch(site, be->frame_phase, be, &pic_rows[0],
                                       opts, ok_bid, ok_pslot, ok_sslot,
                                       fallback_bid) < 0) {
            return -1;
        }
        return m->failed ? -1 : 1;
    }

    /* Emit one shared body per unique row payload (groups 0-1 hot, 2-3 cold). */
    for (int g = 0; g < ngroups; g++) {
        int row_idx = group_bid[g];
        int32_t bid = _PyMethodJit_NewBlock(m, -1, g >= 2);
        if (bid < 0) {
            return -1;
        }
        group_bid[g] = bid;
        MJBlockEmit rbe;
        _PyMethodJit_BeInit(&rbe, m, bid, site->py_word, be->frame_phase, NULL);
        if (emit_attr_pic_row_dispatch(site, be->frame_phase, &rbe,
                                       &pic_rows[row_idx], opts, ok_bid,
                                       ok_pslot, ok_sslot, fallback_bid) < 0) {
            return -1;
        }
    }

    /* Emit version checks in observation order. Way 0->1 miss block stays hot;
     * ways 2+ go cold. Defer ver_slot spilling into way 0's miss block (and
     * only when npic > 2) so way-0 hits never pay a stack spill. */
    int16_t ver_slot = (npic > 2) ? special_alloc_tpl(m, next_slot) : -1;
    MJBlockEmit cur_be = *be;
    _PyJitRef cur_ver = ver0;
    for (int i = 0; i < npic; i++) {
        int32_t hit_bid = group_bid[group_of[i]];
        int32_t next_bid = (i + 1 < npic)
            ? _PyMethodJit_NewBlock(m, -1, i >= 1)
            : miss_bid;
        if (next_bid < 0) {
            return -1;
        }
        _PyJitRef match = be_cmp_bool(
            &cur_be, _PyJIT_OP_arith_Eq, cur_ver,
            _PyMethodJit_BeConst(&cur_be, _PyJIT_REP_I64, (int64_t)pic_rows[i].tp_ver));
        be_block(&cur_be)->term = MJ_TERM_BRANCH;
        be_block(&cur_be)->u.branch.cond = match;
        be_block(&cur_be)->succ[0] = hit_bid;
        be_block(&cur_be)->succ[1] = next_bid;

        if (i + 1 < npic) {
            _PyMethodJit_BeInit(&cur_be, m, next_bid, site->py_word,
                                be->frame_phase, NULL);
            if (i == 0) {
                _PyJitRef mo = _PyMethodJit_BeEmitUnary(
                    &cur_be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
                    site_load_slot(site, &cur_be, opts->obj_slot));
                _PyJitRef mtp = opts->is_type_receiver
                    ? mo
                    : _PyMethodJit_BeLoadFieldCached(
                          &cur_be, mo, _PyJIT_FIELD_Object_type,
                          _PyJIT_REP_PTR, -1);
                cur_ver = _PyMethodJit_BeLoadU32At(
                    &cur_be, mtp, (int64_t)offsetof(PyTypeObject, tp_version_tag));
                if (ver_slot >= 0) {
                    _PyMethodJit_BeStoreTpl(&cur_be, (uint16_t)ver_slot, cur_ver);
                }
            }
            else {
                cur_ver = _PyMethodJit_BeLoadTpl(
                    &cur_be, (uint16_t)ver_slot, _PyJIT_REP_I64);
            }
        }
    }
    return m->failed ? -1 : 1;
}

/* Emit L1 DESCR_DATA PyMemberDescr_Type fast path in `mbe` (after checking
 * DESCR_DATA) for non-NULL _Py_T_VALUE_EX / _Py_T_VALUE (__slots__) and
 * Py_T_OBJECT_EX fields. Absent fields fall back to C. */
static int
emit_l1_member_descr_body(const MJInlineSite *site, MJFramePhase phase,
                          uint16_t *next_slot, MJBlockEmit *mbe,
                          _PyJitRef entry, int obj_slot,
                          int32_t ok_bid, int16_t ok_pslot,
                          int32_t fallback_bid)
{
    MJMethod *m = site->m;
    int32_t m_val_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t m_obj_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (m_val_bid < 0 || m_obj_bid < 0) {
        return -1;
    }
    int16_t member_slot = special_alloc_tpl(m, next_slot);

    _PyJitRef dval = _PyMethodJit_BeLoadAtOff(
        mbe, entry, (int64_t)_Py_TYPECACHE_L1_OFF_VALUE,
        _PyJIT_REP_WORD);
    if (be_guard_cmp(mbe, _PyJIT_OP_arith_Ne, dval,
                     _PyMethodJit_BeConst(mbe, _PyJIT_REP_WORD, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef d_is_obj = _PyMethodJit_BeEmitUnary(
        mbe, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, dval);
    if (_PyMethodJit_BeEmitGuard(mbe, d_is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef descr = _PyMethodJit_BeEmitUnary(
        mbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, dval);
    _PyJitRef dtp = _PyMethodJit_BeLoadFieldCached(
        mbe, descr, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(mbe, _PyJIT_OP_arith_Eq, dtp,
                     _PyMethodJit_BeConst(mbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyMemberDescr_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    /* Subtype guard matching _PyType_IsSubtypeFast(tp, PyDescr_TYPE(descr)). */
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        mbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, mbe, obj_slot));
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        mbe, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef d_type = _PyMethodJit_BeLoadAtOff(
        mbe, descr, (int64_t)offsetof(PyDescrObject, d_type), _PyJIT_REP_PTR);
    _PyJitRef b_depth = _PyMethodJit_BeLoadU8At(
        mbe, d_type, (int64_t)offsetof(PyTypeObject, tp_primary_depth));
    _PyJitRef d_idx = be_arith_i64(
        mbe, _PyJIT_OP_arith_Sub, b_depth,
        _PyMethodJit_BeConst(mbe, _PyJIT_REP_I64, 1));
    if (be_guard_cmp(mbe, _PyJIT_OP_arith_LtU, d_idx,
                     _PyMethodJit_BeConst(mbe, _PyJIT_REP_I64,
                                          (int64_t)_Py_PRIMARY_SUPERS_DEPTH),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef sup_addr = be_ptr_at_indexed_off(
        mbe, tp, d_idx, 3, (int64_t)offsetof(PyTypeObject, tp_primary_supers));
    _PyJitRef sup = _PyMethodJit_BeLoadAtOff(mbe, sup_addr, 0, _PyJIT_REP_PTR);
    if (be_guard_cmp(mbe, _PyJIT_OP_arith_Eq, sup, d_type, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef member = _PyMethodJit_BeLoadAtOff(
        mbe, descr, (int64_t)offsetof(PyMemberDescrObject, d_member),
        _PyJIT_REP_PTR);
    _PyJitRef mflags = _PyMethodJit_BeLoadU32At(
        mbe, member, (int64_t)offsetof(PyMemberDef, flags));
    _PyJitRef bad_flags = be_arith_i64(
        mbe, _PyJIT_OP_arith_And, mflags,
        _PyMethodJit_BeConst(mbe, _PyJIT_REP_I64,
                             (int64_t)(Py_AUDIT_READ | Py_RELATIVE_OFFSET |
                                       _Py_AFTER_ITEMS)));
    if (be_guard_cmp(mbe, _PyJIT_OP_arith_Eq, bad_flags,
                     _PyMethodJit_BeConst(mbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(mbe, (uint16_t)member_slot, member);
    _PyJitRef mtype = _PyMethodJit_BeLoadU32At(
        mbe, member, (int64_t)offsetof(PyMemberDef, type));
    /* _Py_T_VALUE (21) or _Py_T_VALUE_EX (22): (mtype - 21) <_u 2 */
    _PyJitRef is_val_diff = be_arith_i64(
        mbe, _PyJIT_OP_arith_Sub, mtype,
        _PyMethodJit_BeConst(mbe, _PyJIT_REP_I64, (int64_t)_Py_T_VALUE));
    _PyJitRef is_val = be_cmp_bool(
        mbe, _PyJIT_OP_arith_LtU, is_val_diff,
        _PyMethodJit_BeConst(mbe, _PyJIT_REP_I64, 2));
    be_block(mbe)->term = MJ_TERM_BRANCH;
    be_block(mbe)->u.branch.cond = is_val;
    be_block(mbe)->succ[0] = m_val_bid;
    be_block(mbe)->succ[1] = m_obj_bid;

    /* _Py_T_VALUE / _Py_T_VALUE_EX (including Python __slots__) */
    MJBlockEmit vbe;
    _PyMethodJit_BeInit(&vbe, m, m_val_bid, site->py_word, phase, NULL);
    _PyJitRef vm = _PyMethodJit_BeLoadTpl(&vbe, (uint16_t)member_slot, _PyJIT_REP_PTR);
    _PyJitRef vo = _PyMethodJit_BeEmitUnary(
        &vbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &vbe, obj_slot));
    _PyJitRef voff = _PyMethodJit_BeLoadAtOff(
        &vbe, vm, (int64_t)offsetof(PyMemberDef, offset), _PyJIT_REP_I64);
    _PyJitRef vaddr = _PyMethodJit_BeEmitBinop(
        &vbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, vo, voff);
    _PyJitRef vval = _PyMethodJit_BeLoadAtOff(&vbe, vaddr, 0, _PyJIT_REP_WORD);
    if (be_guard_cmp(&vbe, _PyJIT_OP_arith_Ne, vval,
                     _PyMethodJit_BeConst(&vbe, _PyJIT_REP_WORD, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef vres = _PyMethodJit_BeDup(&vbe, vval);
    _PyMethodJit_BeStoreTpl(&vbe, (uint16_t)ok_pslot, vres);
    be_block(&vbe)->term = MJ_TERM_JUMP;
    be_block(&vbe)->succ[0] = ok_bid;

    /* Py_T_OBJECT_EX (16) or _Py_T_OBJECT (6) non-NULL non-number fast path */
    MJBlockEmit obe;
    _PyMethodJit_BeInit(&obe, m, m_obj_bid, site->py_word, phase, NULL);
    _PyJitRef om = _PyMethodJit_BeLoadTpl(&obe, (uint16_t)member_slot, _PyJIT_REP_PTR);
    _PyJitRef otype = _PyMethodJit_BeLoadU32At(
        &obe, om, (int64_t)offsetof(PyMemberDef, type));
    _PyJitRef is_oex = be_cmp_bool(
        &obe, _PyJIT_OP_arith_Eq, otype,
        _PyMethodJit_BeConst(&obe, _PyJIT_REP_I64, (int64_t)Py_T_OBJECT_EX));
    _PyJitRef is_o = be_cmp_bool(
        &obe, _PyJIT_OP_arith_Eq, otype,
        _PyMethodJit_BeConst(&obe, _PyJIT_REP_I64, (int64_t)_Py_T_OBJECT));
    _PyJitRef is_obj_mem = _PyMethodJit_BeEmitBinop(
        &obe, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, is_oex, is_o);
    if (_PyMethodJit_BeEmitGuard(&obe, is_obj_mem, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef oo = _PyMethodJit_BeEmitUnary(
        &obe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &obe, obj_slot));
    _PyJitRef ooff = _PyMethodJit_BeLoadAtOff(
        &obe, om, (int64_t)offsetof(PyMemberDef, offset), _PyJIT_REP_I64);
    _PyJitRef oaddr = _PyMethodJit_BeEmitBinop(
        &obe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, oo, ooff);
    _PyJitRef optr = _PyMethodJit_BeLoadAtOff(&obe, oaddr, 0, _PyJIT_REP_PTR);
    if (be_guard_cmp(&obe, _PyJIT_OP_arith_Ne, optr,
                     _PyMethodJit_BeConst(&obe, _PyJIT_REP_PTR, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ptp = _PyMethodJit_BeLoadFieldCached(
        &obe, optr, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&obe, _PyJIT_OP_arith_Ne, ptp,
                     _PyMethodJit_BeConst(&obe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyLong_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    if (be_guard_cmp(&obe, _PyJIT_OP_arith_Ne, ptp,
                     _PyMethodJit_BeConst(&obe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyFloat_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef oval = _PyMethodJit_BeEmitUnary(
        &obe, _PyJIT_OP_val_FromObject, _PyJIT_REP_WORD, optr);
    _PyJitRef ores = _PyMethodJit_BeDup(&obe, oval);
    _PyMethodJit_BeStoreTpl(&obe, (uint16_t)ok_pslot, ores);
    be_block(&obe)->term = MJ_TERM_JUMP;
    be_block(&obe)->succ[0] = ok_bid;
    return m->failed ? -1 : 0;
}

/* Emit L1 hit dispatch blocks for try_inline_getattr_l1:
 *   - Hot straight-line: INST_INLINE_SLOT | DESCR_NONE (with NULL-slot /
 *     ix >= cap fallback to class_val_bid)
 *   - Secondary (other_kind_bid): INST_NO_DICT | DESCR_NONE -> class_val_bid,
 *     INST_NOT_IN_KEYS | DESCR_NONE -> not_in_keys_bid, and DESCR_DATA
 *     PyMemberDescr_Type inline in other_kind_bid. */
static int
emit_getattr_l1_hit_blocks(const MJInlineSite *site, MJFramePhase phase,
                           uint16_t *next_slot, int32_t l1_hit_bid,
                           int16_t entry_slot, int obj_slot,
                           int32_t ok_bid, int16_t ok_pslot,
                           int32_t absent_bid, int32_t fallback_bid)
{
    MJMethod *m = site->m;
    int32_t class_val_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t other_kind_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t not_in_keys_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (class_val_bid < 0 || other_kind_bid < 0 || not_in_keys_bid < 0) {
        return -1;
    }

    MJBlockEmit hbe;
    _PyMethodJit_BeInit(&hbe, m, l1_hit_bid, site->py_word, phase, NULL);
    _PyJitRef entry = _PyMethodJit_BeLoadTpl(&hbe, (uint16_t)entry_slot, _PyJIT_REP_PTR);
    _PyJitRef kind = _PyMethodJit_BeLoadU8At(
        &hbe, entry, (int64_t)_Py_TYPECACHE_L1_OFF_INST_KIND);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_Eq, kind,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64,
                                          (int64_t)(_Py_TYPECACHE_INST_INLINE_SLOT |
                                                    _Py_TYPECACHE_DESCR_NONE)),
                     other_kind_bid) < 0) {
        return -1;
    }
    _PyJitRef h_obj = _PyMethodJit_BeEmitUnary(
        &hbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &hbe, obj_slot));
    _PyJitRef bsize = _PyMethodJit_BeLoadU16At(
        &hbe, entry, (int64_t)_Py_TYPECACHE_L1_OFF_BASICSIZE);
    _PyJitRef values = _PyMethodJit_BeEmitBinop(
        &hbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, h_obj, bsize);
    _PyJitRef valid = _PyMethodJit_BeLoadU8At(
        &hbe, values, (int64_t)offsetof(PyDictValues, valid));
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_Ne, valid,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cap = _PyMethodJit_BeLoadU8At(
        &hbe, values, (int64_t)offsetof(PyDictValues, capacity));
    _PyJitRef ix = _PyMethodJit_BeLoadU8At(
        &hbe, entry, (int64_t)_Py_TYPECACHE_L1_OFF_INST_IX);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_LtU, ix, cap, class_val_bid) < 0) {
        return -1;
    }
    _PyJitRef saddr = be_ptr_at_indexed_off(
        &hbe, values, ix, 3, (int64_t)offsetof(PyDictValues, values));
    _PyJitRef val = _PyMethodJit_BeLoadAtOff(&hbe, saddr, 0, _PyJIT_REP_WORD);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_Ne, val,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD, 0),
                     class_val_bid) < 0) {
        return -1;
    }
    _PyJitRef res = _PyMethodJit_BeDup(&hbe, val);
    _PyMethodJit_BeStoreTpl(&hbe, (uint16_t)ok_pslot, res);
    be_block(&hbe)->term = MJ_TERM_JUMP;
    be_block(&hbe)->succ[0] = ok_bid;

    /* Shared class-value return block (NULL slot fallback, INST_NO_DICT,
     * and validated INST_NOT_IN_KEYS with DESCR_NONE). */
    MJBlockEmit cvbe;
    _PyMethodJit_BeInit(&cvbe, m, class_val_bid, site->py_word, phase, NULL);
    _PyJitRef cv_entry = _PyMethodJit_BeLoadTpl(&cvbe, (uint16_t)entry_slot, _PyJIT_REP_PTR);
    _PyJitRef cval = _PyMethodJit_BeLoadAtOff(
        &cvbe, cv_entry, (int64_t)_Py_TYPECACHE_L1_OFF_VALUE,
        _PyJIT_REP_WORD);
    if (be_guard_cmp(&cvbe, _PyJIT_OP_arith_Ne, cval,
                     _PyMethodJit_BeConst(&cvbe, _PyJIT_REP_WORD, 0),
                     absent_bid) < 0) {
        return -1;
    }
    _PyJitRef cv_res = _PyMethodJit_BeDup(&cvbe, cval);
    _PyMethodJit_BeStoreTpl(&cvbe, (uint16_t)ok_pslot, cv_res);
    be_block(&cvbe)->term = MJ_TERM_JUMP;
    be_block(&cvbe)->succ[0] = ok_bid;

    MJBlockEmit nbe;
    _PyMethodJit_BeInit(&nbe, m, not_in_keys_bid, site->py_word, phase, NULL);
    _PyJitRef n_entry = _PyMethodJit_BeLoadTpl(&nbe, (uint16_t)entry_slot, _PyJIT_REP_PTR);
    _PyJitRef n_obj = _PyMethodJit_BeEmitUnary(
        &nbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &nbe, obj_slot));
    _PyJitRef n_bsize = _PyMethodJit_BeLoadU16At(
        &nbe, n_entry, (int64_t)_Py_TYPECACHE_L1_OFF_BASICSIZE);
    _PyJitRef n_vals = _PyMethodJit_BeEmitBinop(
        &nbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, n_obj, n_bsize);
    _PyJitRef n_valid = _PyMethodJit_BeLoadU8At(
        &nbe, n_vals, (int64_t)offsetof(PyDictValues, valid));
    if (be_guard_cmp(&nbe, _PyJIT_OP_arith_Ne, n_valid,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    be_block(&nbe)->term = MJ_TERM_JUMP;
    be_block(&nbe)->succ[0] = class_val_bid;

    /* Single secondary dispatch block: INST_NO_DICT -> class_val_bid,
     * INST_NOT_IN_KEYS -> not_in_keys_bid, else DESCR_DATA member fast path. */
    MJBlockEmit okbe;
    _PyMethodJit_BeInit(&okbe, m, other_kind_bid, site->py_word, phase, NULL);
    _PyJitRef ok_entry = _PyMethodJit_BeLoadTpl(&okbe, (uint16_t)entry_slot, _PyJIT_REP_PTR);
    _PyJitRef ok_kind = _PyMethodJit_BeLoadU8At(
        &okbe, ok_entry, (int64_t)_Py_TYPECACHE_L1_OFF_INST_KIND);
    if (be_guard_cmp(&okbe, _PyJIT_OP_arith_Ne, ok_kind,
                     _PyMethodJit_BeConst(&okbe, _PyJIT_REP_I64,
                                          (int64_t)(_Py_TYPECACHE_INST_NO_DICT |
                                                    _Py_TYPECACHE_DESCR_NONE)),
                     class_val_bid) < 0) {
        return -1;
    }
    if (be_guard_cmp(&okbe, _PyJIT_OP_arith_Ne, ok_kind,
                     _PyMethodJit_BeConst(&okbe, _PyJIT_REP_I64,
                                          (int64_t)(_Py_TYPECACHE_INST_NOT_IN_KEYS |
                                                    _Py_TYPECACHE_DESCR_NONE)),
                     not_in_keys_bid) < 0) {
        return -1;
    }
    _PyJitRef ok_dk = be_arith_i64(
        &okbe, _PyJIT_OP_arith_And, ok_kind,
        _PyMethodJit_BeConst(&okbe, _PyJIT_REP_I64, (int64_t)_Py_TYPECACHE_DESCR_MASK));
    if (be_guard_cmp(&okbe, _PyJIT_OP_arith_Eq, ok_dk,
                     _PyMethodJit_BeConst(&okbe, _PyJIT_REP_I64,
                                          (int64_t)_Py_TYPECACHE_DESCR_DATA),
                     fallback_bid) < 0) {
        return -1;
    }
    return emit_l1_member_descr_body(site, phase, next_slot, &okbe, ok_entry,
                                     obj_slot, ok_bid, ok_pslot, fallback_bid);
}

static int
try_inline_getattr_l1(const MJInlineSite *site, uint16_t *next_slot,
                      MJBlockEmit *be, const _PyJitRef *args,
                      const _PyFbHeader *fh,
                      int32_t ok_bid, int16_t ok_pslot,
                      int32_t err_bid, int16_t err_pslot,
                      int16_t err_sslot)
{
    MJMethod *m = site->m;
    if (ok_pslot < 0 || fh == NULL || fh->kind != FB_ATTR ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int is_poly = (fh->state == FB_POLY &&
                   _PyIR_DeclaredArm(site->handler) == ROP_HANDLER_GetAttr_Generic);
    if (fh->state != FB_MEGA && !is_poly) {
        return 0;
    }
    const _PyJitIR *ir = be_block(be)->ir;
    _PyJitRef v = args[0];
    _PyJitRef name_ref = args[1];
    if (name_ref >= ir->nins || ir->ins[name_ref].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    PyObject *name = (PyObject *)(uintptr_t)ir->ins[name_ref].imm;
    if (name == NULL || !_Py_TYPECACHE_CACHEABLE_NAME(name)) {
        return 0;
    }
    int obj_slot = site_find_src_slot(site, 0);
    if (obj_slot < 0) {
        return 0;
    }

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_ValueGetattr;
    fb_blk->u.cases.call_nargs = 2;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_ValueGetattr);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, obj_slot);
    fb_blk->u.cases.call_args[1] = _PyMethodJit_BeConst(&fbe, _PyJIT_REP_PTR,
                                                        (int64_t)(uintptr_t)name);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    fb_blk->u.cases.payload_slot[0] = ok_pslot;
    fb_blk->u.cases.payload_slot[1] = err_pslot;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = err_sslot;

    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_IsObject,
                                                _PyJIT_REP_BOOL, v);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, v);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(be, obj,
                                                  _PyJIT_FIELD_Object_type,
                                                  _PyJIT_REP_PTR, -1);

    /* Fast 1-4 way tp_version_tag PIC ladder for FB_POLY sites (both instance
     * receivers and TypeAttr / Class-Attr receivers, including custom
     * metaclasses and __getattr__-hooked types with default
     * object.__getattribute__). Partial FB_POLY PIC misses chain into the
     * inline L1 probe instead of falling straight back to C; FB_MEGA sites
     * go straight to the inline L1 probe. */
    MJAttrPicRow pic_rows[FB_POLY_SIZE];
    int total_poly = 0;
    int npic = is_poly
        ? mj_collect_attr_pic(site, fh, name, 0, pic_rows, &total_poly) : 0;
    if (npic >= 2 && npic == total_poly) {
        MJAttrPicOpts opts = { .op_mode = 0, .obj_slot = obj_slot, .val_slot = -1 };
        return emit_attr_pic_ladder(site, be, next_slot, tp, pic_rows, npic, &opts,
                                    ok_bid, ok_pslot, -1, fallback_bid, fallback_bid);
    }

    int ntpic = 0;
    int t_total_poly = 0;
    uint32_t t_meta_ver = 0;
    if (is_poly && npic == 0) {
        ntpic = mj_collect_type_attr_pic(site, fh, name, pic_rows,
                                         &t_total_poly, &t_meta_ver);
        if (ntpic >= 2 && ntpic == t_total_poly) {
            if (t_meta_ver == 0) {
                if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                                 _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                                      (int64_t)(uintptr_t)&PyType_Type),
                                 fallback_bid) < 0) {
                    return -1;
                }
            }
            else {
                _PyJitRef tp_ver = _PyMethodJit_BeLoadU32At(
                    be, tp, (int64_t)offsetof(PyTypeObject, tp_version_tag));
                if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp_ver,
                                 _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                                      (int64_t)t_meta_ver),
                                 fallback_bid) < 0) {
                    return -1;
                }
            }
            MJAttrPicOpts opts = {
                .op_mode = 0, .is_type_receiver = 1,
                .obj_slot = obj_slot, .val_slot = -1,
            };
            return emit_attr_pic_ladder(site, be, next_slot, obj, pic_rows, ntpic,
                                        &opts, ok_bid, ok_pslot, -1,
                                        fallback_bid, fallback_bid);
        }
    }

    uint32_t alt_meta_ver = (t_meta_ver != 0)
        ? t_meta_ver
        : mj_find_poly_custom_metaver(site, fh, name);
    int32_t non_generic_bid = fallback_bid;
    if (metatype_name_has_no_data_descr(&PyType_Type, name) || alt_meta_ver != 0) {
        non_generic_bid = emit_type_getattr_l1_block(
            site, be->frame_phase, next_slot, obj_slot, name, alt_meta_ver,
            ok_bid, ok_pslot, fallback_bid, ntpic > 0 ? 0 : 1);
        if (non_generic_bid < 0) {
            return -1;
        }
    }

    MJBlockEmit l1be;
    MJBlockEmit *l1_cur = be;
    _PyJitRef l1_tp = tp;
    if (npic >= 1) {
        int32_t l1_probe_bid = _PyMethodJit_NewBlock(m, -1, 0);
        if (l1_probe_bid < 0) {
            return -1;
        }
        MJAttrPicOpts opts = { .op_mode = 0, .obj_slot = obj_slot, .val_slot = -1 };
        if (emit_attr_pic_ladder(site, be, next_slot, tp, pic_rows, npic, &opts,
                                 ok_bid, ok_pslot, -1, l1_probe_bid, fallback_bid) < 0) {
            return -1;
        }
        _PyMethodJit_BeInit(&l1be, m, l1_probe_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef l1_obj = _PyMethodJit_BeEmitUnary(
            &l1be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
            site_load_slot(site, &l1be, obj_slot));
        l1_tp = _PyMethodJit_BeLoadFieldCached(
            &l1be, l1_obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        l1_cur = &l1be;
    }
    else if (ntpic >= 1) {
        int32_t l1_probe_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (l1_probe_bid < 0) {
            return -1;
        }
        if (t_meta_ver == 0) {
            if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                             _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                                  (int64_t)(uintptr_t)&PyType_Type),
                             l1_probe_bid) < 0) {
                return -1;
            }
        }
        else {
            _PyJitRef tp_ver = _PyMethodJit_BeLoadU32At(
                be, tp, (int64_t)offsetof(PyTypeObject, tp_version_tag));
            if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp_ver,
                             _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                                  (int64_t)t_meta_ver),
                             l1_probe_bid) < 0) {
                return -1;
            }
        }
        MJAttrPicOpts opts = {
            .op_mode = 0, .is_type_receiver = 1,
            .obj_slot = obj_slot, .val_slot = -1,
        };
        if (emit_attr_pic_ladder(site, be, next_slot, obj, pic_rows, ntpic, &opts,
                                 ok_bid, ok_pslot, -1,
                                 non_generic_bid, fallback_bid) < 0) {
            return -1;
        }
        _PyMethodJit_BeInit(&l1be, m, l1_probe_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef l1_obj = _PyMethodJit_BeEmitUnary(
            &l1be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
            site_load_slot(site, &l1be, obj_slot));
        l1_tp = _PyMethodJit_BeLoadFieldCached(
            &l1be, l1_obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        l1_cur = &l1be;
    }

    _PyJitRef getattro = _PyMethodJit_BeLoadAtOff(
        l1_cur, l1_tp, (int64_t)offsetof(PyTypeObject, tp_value.getattro), _PyJIT_REP_PTR);
    if (be_guard_cmp(l1_cur, _PyJIT_OP_arith_Eq, getattro,
                     _PyMethodJit_BeConst(l1_cur, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)_PyObject_GenericGetAttrValue),
                     non_generic_bid) < 0) {
        return -1;
    }
    int32_t l1_hit_bid = -1;
    int16_t entry_slot = -1;
    if (be_emit_l1_probe(m, site->py_word, be->frame_phase, site, next_slot,
                              l1_cur, l1_tp, name, obj_slot, 0, fallback_bid,
                              &l1_hit_bid, &entry_slot) < 0) {
        return -1;
    }

    if (emit_getattr_l1_hit_blocks(site, be->frame_phase, next_slot, l1_hit_bid,
                                   entry_slot, obj_slot, ok_bid, ok_pslot,
                                   fallback_bid, fallback_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

/* Inline 2-4 way FB_POLY PIC + 2-way L1 probe for GetMethod.Generic
 * (obj.ValueGetmethod): handles DESCR_FUNC / DESCR_METHOD with INST_NO_DICT
 * or valid INST_NOT_IN_KEYS. */
static int
try_inline_getmethod_l1(const MJInlineSite *site, uint16_t *next_slot,
                        MJBlockEmit *be, const _PyJitRef *args,
                        const _PyFbHeader *fh,
                        int32_t ok_bid, int16_t ok_pslot,
                        int16_t ok_sslot, int32_t err_bid,
                        int16_t err_pslot, int16_t err_sslot)
{
    MJMethod *m = site->m;
    static_assert(_Py_TYPECACHE_DESCR_FUNC == 0x08u &&
                  _Py_TYPECACHE_DESCR_METHOD == 0x0Cu &&
                  _Py_TYPECACHE_DESCR_MASK == 0x1Cu,
                  "GetMethod L1 assumes DESCR_FUNC=0x08, DESCR_METHOD=0x0C");
    static_assert(_Py_TYPECACHE_INST_NOT_IN_KEYS == 2u &&
                  _Py_TYPECACHE_INST_NO_DICT == 3u &&
                  _Py_TYPECACHE_INST_MASK == 3u,
                  "GetMethod L1 assumes INST_NOT_IN_KEYS=2, INST_NO_DICT=3");
    if (ok_pslot < 0 || ok_sslot < 0 || fh == NULL || fh->kind != FB_ATTR ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int is_poly = (fh->state == FB_POLY &&
                   _PyIR_DeclaredArm(site->handler) == ROP_HANDLER_GetMethod_Generic);
    if (fh->state != FB_MEGA && !is_poly) {
        return 0;
    }
    const _PyJitIR *ir = be_block(be)->ir;
    _PyJitRef v = args[0];
    _PyJitRef name_ref = args[1];
    if (name_ref >= ir->nins || ir->ins[name_ref].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    PyObject *name = (PyObject *)(uintptr_t)ir->ins[name_ref].imm;
    if (name == NULL || !_Py_TYPECACHE_CACHEABLE_NAME(name)) {
        return 0;
    }
    int obj_slot = site_find_src_slot(site, 0);
    if (obj_slot < 0) {
        return 0;
    }

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    _PyJitIns fb_slot_ins = {
        .op = _PyJIT_OP_trace_Slot,
        .rep = _PyJIT_REP_PTR,
        .nargs = 0,
        .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP,
        .imm = _PyJit_Ops[_PyJIT_OP_obj_ValueGetmethod].out_size,
    };
    _PyJitRef fb_out = _PyMethodJit_BeEmit(&fbe, &fb_slot_ins, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_ValueGetmethod;
    fb_blk->u.cases.call_nargs = 3;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_ValueGetmethod);
    fb_blk->u.cases.call_out_slot = fb_out;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, obj_slot);
    fb_blk->u.cases.call_args[1] = _PyMethodJit_BeConst(
        &fbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)name);
    fb_blk->u.cases.call_args[2] = fb_out;
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    fb_blk->u.cases.payload_slot[0] = ok_pslot;
    fb_blk->u.cases.payload_slot[1] = err_pslot;
    fb_blk->u.cases.second_slot[0] = ok_sslot;
    fb_blk->u.cases.second_slot[1] = err_sslot;

    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, v);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, v);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);

    MJAttrPicRow pic_rows[FB_POLY_SIZE];
    int total_poly = 0;
    int npic = is_poly
        ? mj_collect_attr_pic(site, fh, name, 1, pic_rows, &total_poly) : 0;
    if (npic >= 2 && npic == total_poly) {
        MJAttrPicOpts opts = { .op_mode = 1, .obj_slot = obj_slot, .val_slot = -1 };
        return emit_attr_pic_ladder(site, be, next_slot, tp, pic_rows, npic, &opts,
                                    ok_bid, ok_pslot, ok_sslot,
                                    fallback_bid, fallback_bid);
    }

    MJBlockEmit l1be;
    MJBlockEmit *l1_cur = be;
    _PyJitRef l1_tp = tp;
    if (npic >= 1) {
        int32_t l1_probe_bid = _PyMethodJit_NewBlock(m, -1, 0);
        if (l1_probe_bid < 0) {
            return -1;
        }
        MJAttrPicOpts opts = { .op_mode = 1, .obj_slot = obj_slot, .val_slot = -1 };
        if (emit_attr_pic_ladder(site, be, next_slot, tp, pic_rows, npic, &opts,
                                 ok_bid, ok_pslot, ok_sslot,
                                 l1_probe_bid, fallback_bid) < 0) {
            return -1;
        }
        _PyMethodJit_BeInit(&l1be, m, l1_probe_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef l1_obj = _PyMethodJit_BeEmitUnary(
            &l1be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
            site_load_slot(site, &l1be, obj_slot));
        l1_tp = _PyMethodJit_BeLoadFieldCached(
            &l1be, l1_obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        l1_cur = &l1be;
    }

    int32_t valid_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t hit_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (valid_bid < 0 || hit_bid < 0) {
        return -1;
    }
    _PyJitRef getattro = _PyMethodJit_BeLoadAtOff(
        l1_cur, l1_tp, (int64_t)offsetof(PyTypeObject, tp_value.getattro), _PyJIT_REP_PTR);
    if (be_guard_cmp(l1_cur, _PyJIT_OP_arith_Eq, getattro,
                     _PyMethodJit_BeConst(l1_cur, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)_PyObject_GenericGetAttrValue),
                     fallback_bid) < 0) {
        return -1;
    }
    int32_t l1_hit_bid = -1;
    int16_t entry_slot = -1;
    if (be_emit_l1_probe(m, site->py_word, be->frame_phase, site, next_slot,
                              l1_cur, l1_tp, name, obj_slot, 0, fallback_bid,
                              &l1_hit_bid, &entry_slot) < 0) {
        return -1;
    }

    MJBlockEmit lbe;
    _PyMethodJit_BeInit(&lbe, m, l1_hit_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef entry = _PyMethodJit_BeLoadTpl(&lbe, (uint16_t)entry_slot, _PyJIT_REP_PTR);
    _PyJitRef kind = _PyMethodJit_BeLoadU8At(
        &lbe, entry, (int64_t)_Py_TYPECACHE_L1_OFF_INST_KIND);
    /* (kind & 0x18) == 0x08 iff descr_kind is DESCR_FUNC or DESCR_METHOD. */
    _PyJitRef dk_hi = be_arith_i64(
        &lbe, _PyJIT_OP_arith_And, kind,
        _PyMethodJit_BeConst(&lbe, _PyJIT_REP_I64, 0x18));
    if (be_guard_cmp(&lbe, _PyJIT_OP_arith_Eq, dk_hi,
                     _PyMethodJit_BeConst(&lbe, _PyJIT_REP_I64, 0x08),
                     fallback_bid) < 0) {
        return -1;
    }
    /* (kind & 0x02) != 0 iff inst_kind is INST_NOT_IN_KEYS (2) or INST_NO_DICT (3). */
    _PyJitRef ik_ok = be_arith_i64(
        &lbe, _PyJIT_OP_arith_And, kind,
        _PyMethodJit_BeConst(&lbe, _PyJIT_REP_I64, 0x02));
    if (be_guard_cmp(&lbe, _PyJIT_OP_arith_Ne, ik_ok,
                     _PyMethodJit_BeConst(&lbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef is_nodict_bit = be_arith_i64(
        &lbe, _PyJIT_OP_arith_And, kind,
        _PyMethodJit_BeConst(&lbe, _PyJIT_REP_I64, 0x01));
    _PyJitRef is_nodict = be_cmp_bool(
        &lbe, _PyJIT_OP_arith_Ne, is_nodict_bit,
        _PyMethodJit_BeConst(&lbe, _PyJIT_REP_I64, 0));
    be_block(&lbe)->term = MJ_TERM_BRANCH;
    be_block(&lbe)->u.branch.cond = is_nodict;
    be_block(&lbe)->succ[0] = hit_bid;
    be_block(&lbe)->succ[1] = valid_bid;

    /* INST_NOT_IN_KEYS: verify inline values->valid != 0 before returning method. */
    MJBlockEmit vbe;
    _PyMethodJit_BeInit(&vbe, m, valid_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef v_entry = _PyMethodJit_BeLoadTpl(&vbe, (uint16_t)entry_slot, _PyJIT_REP_PTR);
    _PyJitRef v_obj = _PyMethodJit_BeEmitUnary(
        &vbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &vbe, obj_slot));
    _PyJitRef bsize = _PyMethodJit_BeLoadU16At(
        &vbe, v_entry, (int64_t)_Py_TYPECACHE_L1_OFF_BASICSIZE);
    _PyJitRef values = _PyMethodJit_BeEmitBinop(
        &vbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, v_obj, bsize);
    _PyJitRef valid = _PyMethodJit_BeLoadU8At(
        &vbe, values, (int64_t)offsetof(PyDictValues, valid));
    if (be_guard_cmp(&vbe, _PyJIT_OP_arith_Ne, valid,
                     _PyMethodJit_BeConst(&vbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    be_block(&vbe)->term = MJ_TERM_JUMP;
    be_block(&vbe)->succ[0] = hit_bid;

    /* Shared hit epilogue: duplicate cached descriptor and receiver. */
    MJBlockEmit hbe;
    _PyMethodJit_BeInit(&hbe, m, hit_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef h_entry = _PyMethodJit_BeLoadTpl(&hbe, (uint16_t)entry_slot, _PyJIT_REP_PTR);
    _PyJitRef descr_val = _PyMethodJit_BeLoadAtOff(
        &hbe, h_entry, (int64_t)_Py_TYPECACHE_L1_OFF_VALUE,
        _PyJIT_REP_WORD);
    _PyJitRef m_dup = _PyMethodJit_BeDup(&hbe, descr_val);
    _PyJitRef s_dup = _PyMethodJit_BeDup(&hbe, site_load_slot(site, &hbe, obj_slot));
    _PyMethodJit_BeStoreTpl(&hbe, (uint16_t)ok_pslot, m_dup);
    _PyMethodJit_BeStoreTpl(&hbe, (uint16_t)ok_sslot, s_dup);
    be_block(&hbe)->term = MJ_TERM_JUMP;
    be_block(&hbe)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

/* Inline 2-4 way FB_POLY PIC + 2-way L1 probe for AttrWrite.Generic
 * (obj.ValueSetattr): overwrites an existing inline-values slot when no
 * managed dict exists (no shape/size/watcher change). */
static int
try_inline_setattr_l1(const MJInlineSite *site, uint16_t *next_slot,
                      MJBlockEmit *be, const _PyJitRef *args,
                      const _PyFbHeader *fh,
                      int32_t ok_bid, int16_t ok_pslot, int16_t ok_sslot,
                      int32_t err_bid, int16_t err_pslot, int16_t err_sslot)
{
    MJMethod *m = site->m;
    if (fh == NULL || fh->kind != FB_ATTR ||
        (fh->state != FB_MEGA && fh->state != FB_POLY) ||
        _PyIR_DeclaredArm(site->handler) != ROP_HANDLER_AttrWrite_Generic ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    const _PyJitIR *ir = be_block(be)->ir;
    _PyJitRef v = args[0];
    _PyJitRef name_ref = args[1];
    _PyJitRef val_ref = args[2];
    if (name_ref >= ir->nins || ir->ins[name_ref].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    PyObject *name = (PyObject *)(uintptr_t)ir->ins[name_ref].imm;
    if (name == NULL || !_Py_TYPECACHE_CACHEABLE_NAME(name)) {
        return 0;
    }
    int obj_slot = site_find_src_slot(site, 0);
    int val_slot = site_find_src_slot(site, 1);
    if (obj_slot < 0 || val_slot < 0) {
        return 0;
    }
    int val_is_const = (val_ref < ir->nins &&
                        ir->ins[val_ref].op == _PyJIT_OP_trace_Const);
    int64_t val_const_word = val_is_const ? ir->ins[val_ref].imm : 0;

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_ValueSetattr;
    fb_blk->u.cases.call_nargs = 3;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_ValueSetattr);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, obj_slot);
    fb_blk->u.cases.call_args[1] = _PyMethodJit_BeConst(
        &fbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)name);
    fb_blk->u.cases.call_args[2] = val_is_const
        ? _PyMethodJit_BeConst(&fbe, _PyJIT_REP_WORD, val_const_word)
        : site_load_slot(site, &fbe, val_slot);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    fb_blk->u.cases.payload_slot[0] = ok_pslot;
    fb_blk->u.cases.payload_slot[1] = err_pslot;
    fb_blk->u.cases.second_slot[0] = ok_sslot;
    fb_blk->u.cases.second_slot[1] = err_sslot;

    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, v);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, v);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);

    MJAttrPicRow pic_rows[FB_POLY_SIZE];
    int total_poly = 0;
    int is_poly = (fh->state == FB_POLY);
    int npic = is_poly
        ? mj_collect_attr_pic(site, fh, name, 2, pic_rows, &total_poly) : 0;
    if (npic >= 2 && npic == total_poly) {
        MJAttrPicOpts opts = {
            .op_mode = 2,
            .obj_slot = obj_slot,
            .val_slot = val_slot,
            .val_is_const = val_is_const,
            .val_const_word = val_const_word,
        };
        return emit_attr_pic_ladder(site, be, next_slot, tp, pic_rows, npic, &opts,
                                    ok_bid, -1, -1, fallback_bid, fallback_bid);
    }

    MJBlockEmit l1be;
    MJBlockEmit *l1_cur = be;
    _PyJitRef l1_tp = tp;
    if (npic >= 1) {
        int32_t l1_probe_bid = _PyMethodJit_NewBlock(m, -1, 0);
        if (l1_probe_bid < 0) {
            return -1;
        }
        MJAttrPicOpts opts = {
            .op_mode = 2,
            .obj_slot = obj_slot,
            .val_slot = val_slot,
            .val_is_const = val_is_const,
            .val_const_word = val_const_word,
        };
        if (emit_attr_pic_ladder(site, be, next_slot, tp, pic_rows, npic, &opts,
                                 ok_bid, -1, -1, l1_probe_bid, fallback_bid) < 0) {
            return -1;
        }
        _PyMethodJit_BeInit(&l1be, m, l1_probe_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef l1_obj = _PyMethodJit_BeEmitUnary(
            &l1be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
            site_load_slot(site, &l1be, obj_slot));
        l1_tp = _PyMethodJit_BeLoadFieldCached(
            &l1be, l1_obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        l1_cur = &l1be;
    }

    _PyJitRef setattro = _PyMethodJit_BeLoadAtOff(
        l1_cur, l1_tp, (int64_t)offsetof(PyTypeObject, tp_value.setattro), _PyJIT_REP_PTR);
    if (be_guard_cmp(l1_cur, _PyJIT_OP_arith_Eq, setattro,
                     _PyMethodJit_BeConst(l1_cur, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)_PyObject_GenericSetAttrValue),
                     fallback_bid) < 0) {
        return -1;
    }
    int32_t l1_hit_bid = -1;
    int16_t entry_slot = -1;
    if (be_emit_l1_probe(m, site->py_word, be->frame_phase, site, next_slot,
                              l1_cur, l1_tp, name, obj_slot, 0, fallback_bid,
                              &l1_hit_bid, &entry_slot) < 0) {
        return -1;
    }

    MJBlockEmit hbe;
    _PyMethodJit_BeInit(&hbe, m, l1_hit_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef entry = _PyMethodJit_BeLoadTpl(&hbe, (uint16_t)entry_slot, _PyJIT_REP_PTR);
    _PyJitRef kind = _PyMethodJit_BeLoadU8At(
        &hbe, entry, (int64_t)_Py_TYPECACHE_L1_OFF_INST_KIND);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_Eq, kind,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64,
                                          (int64_t)(_Py_TYPECACHE_INST_INLINE_SLOT |
                                                    _Py_TYPECACHE_DESCR_NONE)),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef h_obj = _PyMethodJit_BeEmitUnary(
        &hbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &hbe, obj_slot));
    _PyJitRef mdict = _PyMethodJit_BeLoadAtOff(
        &hbe, h_obj, (int64_t)MANAGED_DICT_OFFSET, _PyJIT_REP_PTR);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_Eq, mdict,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_PTR, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef bsize = _PyMethodJit_BeLoadU16At(
        &hbe, entry, (int64_t)_Py_TYPECACHE_L1_OFF_BASICSIZE);
    _PyJitRef values = _PyMethodJit_BeEmitBinop(
        &hbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, h_obj, bsize);
    _PyJitRef valid = _PyMethodJit_BeLoadU8At(
        &hbe, values, (int64_t)offsetof(PyDictValues, valid));
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_Ne, valid,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cap = _PyMethodJit_BeLoadU8At(
        &hbe, values, (int64_t)offsetof(PyDictValues, capacity));
    _PyJitRef ix = _PyMethodJit_BeLoadU8At(
        &hbe, entry, (int64_t)_Py_TYPECACHE_L1_OFF_INST_IX);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_LtU, ix, cap, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef saddr = be_ptr_at_indexed_off(
        &hbe, values, ix, 3, (int64_t)offsetof(PyDictValues, values));
    _PyJitRef old = _PyMethodJit_BeLoadAtOff(&hbe, saddr, 0, _PyJIT_REP_WORD);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_Ne, old,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef new_v = _PyMethodJit_BeDup(
        &hbe,
        val_is_const
            ? _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD, val_const_word)
            : site_load_slot(site, &hbe, val_slot));
    _PyMethodJit_BeStoreAtOff(&hbe, saddr, 0, new_v);
    _PyMethodJit_BeCloseEx(&hbe, old, site->ic != NULL);
    be_block(&hbe)->term = MJ_TERM_JUMP;
    be_block(&hbe)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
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
    _PyJitRef init_ptr2 = _PyMethodJit_BeLoadAtOff(
        &ibe, tp_ptr2, (int64_t)offsetof(PyHeapTypeObject, _spec_cache.init),
        _PyJIT_REP_PTR);
    _PyJitRef z64 = _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, 0);
    _PyJitRef zword = _PyMethodJit_BeConst(&ibe, _PyJIT_REP_WORD, 0);
    _PyMethodJit_BeStoreAtOff(&ibe, alloc, 0, z64);
#ifndef _Py_OUT_OF_LINE_MANAGED_WEAKREF
    _PyMethodJit_BeStoreAtOff(&ibe, alloc, 8, z64);
#endif
    _PyJitRef obj = _PyMethodJit_BeEmitBinop(
        &ibe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, alloc,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)_PY_INLINE_INST_PRESIZE));
    /* ob_refcnt = 2 (one for *home, one for child->slots[0]); reftotal += 2
     * (1 inside freelist/mi_heap pop + 1 here). */
    int64_t rc_gc2 = (int64_t)2 | ((int64_t)_Py_OBJ_HAVE_GC << 48);
    _PyMethodJit_BeStoreAtOff(
        &ibe, obj, (int64_t)offsetof(PyObject, ob_refcnt_full),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, rc_gc2));
    be_emit_inc_reftotal(&ibe);
    /* Transfer *home's owned reference to tp directly into obj->ob_type. */
    _PyMethodJit_BeStoreAtOff(
        &ibe, obj, (int64_t)offsetof(PyObject, ob_type), tp_ptr2);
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
            &ibe, obj, (int64_t)sizeof(PyObject) + 8 + (int64_t)i * 8, zword);
    }

    _PyJitRef self_w = _PyMethodJit_BeEmitUnary(
        &ibe, _PyJIT_OP_val_FromObject, _PyJIT_REP_WORD, obj);
    _PyMethodJit_BeStoreHome(&ibe, leaf->fn_slot, self_w);

    _PyJitRef tstate = _PyMethodJit_BeThread(&ibe);
    _PyJitRef frame = _PyMethodJit_BeFrame(&ibe);
    _PyJitRef child;
    if (leaf->nslots <= 12) {
        child = be_emit_inline_frame_allocate(
            &ibe, tstate, leaf->nslots, 1 + leaf->nargs);
    }
    else {
        _PyJitRef alloc_args[2] = {
            tstate, _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)leaf->nslots),
        };
        child = _PyMethodJit_BeEmitOp(
            &ibe, _PyJIT_OP_frame_Allocate, _PyJIT_REP_PTR, 0, 0, alloc_args, 2);
    }
    _PyJitRef init_w = _PyMethodJit_BeEmitUnary(
        &ibe, _PyJIT_OP_val_FromObject, _PyJIT_REP_WORD, init_ptr2);
    _PyJitRef init_dup = _PyMethodJit_BeDup(&ibe, init_w);
    _PyJitRef code_ref = _PyMethodJit_BeConst(
        &ibe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)leaf->init_exec->code);
    _PyJitRef words_ref = _PyMethodJit_BeConst(
        &ibe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)leaf->init_exec->words);
    _PyMethodJit_BeInitField(&ibe, child, _PyJIT_FIELD_Frame_executable, -1, code_ref);
    _PyMethodJit_BeInitField(&ibe, child, _PyJIT_FIELD_Frame_previous, -1, frame);
    _PyMethodJit_BeInitField(&ibe, child, _PyJIT_FIELD_Frame_funcobj, -1, init_dup);
    _PyMethodJit_BeInitField(&ibe, child, _PyJIT_FIELD_Frame_frame_obj, -1,
                             _PyMethodJit_BeConst(&ibe, _PyJIT_REP_PTR, 0));
    _PyMethodJit_BeInitField(&ibe, child, _PyJIT_FIELD_Frame_instr_ptr, -1, words_ref);
    _PyMethodJit_BeStoreAtOff(
        &ibe, child, (int64_t)offsetof(_PyInterpreterFrame, ir_words), words_ref);
    _PyJitRef depth = _PyMethodJit_BeLoadFieldCached(
        &ibe, frame, _PyJIT_FIELD_Frame_depth, _PyJIT_REP_I64, -1);
    _PyJitRef deeper = be_arith_i64(
        &ibe, _PyJIT_OP_arith_Add, depth, _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreAtOff(
        &ibe, child, (int64_t)offsetof(_PyInterpreterFrame, depth), deeper);

    _PyMethodJit_BeStoreAtOff(
        &ibe, child, (int64_t)offsetof(_PyInterpreterFrame, slots), self_w);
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
        int64_t dst_off = (int64_t)offsetof(_PyInterpreterFrame, slots) +
                          (int64_t)(1 + i) * (int64_t)sizeof(PyValue);
        _PyMethodJit_BeStoreAtOff(&ibe, child, dst_off, v);
    }

    _PyMethodJit_BeStoreTpl(&ibe, (uint16_t)ok_pslot, child);
    int16_t obj_slot = special_alloc_tpl(m, next_slot);
    _PyMethodJit_BeStoreTpl(&ibe, (uint16_t)obj_slot, obj);
    if (be_emit_gc_track_fresh_to(&ibe, obj, (uint16_t)obj_slot, ok_bid) < 0) {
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
    _PyJitRef cur_tver = _PyMethodJit_BeLoadU32At(
        be, tp_ptr, (int64_t)offsetof(PyTypeObject, tp_version_tag));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, cur_tver,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)leaf.tp_ver),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef tflags = _PyMethodJit_BeLoadAtOff(
        be, tp_ptr, (int64_t)offsetof(PyTypeObject, tp_flags), _PyJIT_REP_I64);
    _PyJitRef has_iv = be_arith_i64(
        be, _PyJIT_OP_arith_And, tflags,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)Py_TPFLAGS_INLINE_VALUES));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, has_iv,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef init_ptr = _PyMethodJit_BeLoadAtOff(
        be, tp_ptr, (int64_t)offsetof(PyHeapTypeObject, _spec_cache.init),
        _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, init_ptr,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0), fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cur_iver = _PyMethodJit_BeLoadU32At(
        be, init_ptr, (int64_t)offsetof(PyFunctionObject, func_version));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, cur_iver,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)leaf.init_ver),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef keys_ptr = _PyMethodJit_BeLoadAtOff(
        be, tp_ptr, (int64_t)offsetof(PyHeapTypeObject, ht_cached_keys),
        _PyJIT_REP_PTR);
    _PyJitRef usable = _PyMethodJit_BeLoadAtOff(
        be, keys_ptr, (int64_t)offsetof(PyDictKeysObject, dk_usable), _PyJIT_REP_I64);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, usable,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef nent = _PyMethodJit_BeLoadAtOff(
        be, keys_ptr, (int64_t)offsetof(PyDictKeysObject, dk_nentries), _PyJIT_REP_I64);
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

int
_PyMethodJit_TryInlineCasesOp(const MJInlineSite *site, uint16_t *next_slot,
                              MJBlockEmit *be, uint16_t call_op,
                              const _PyJitRef *args, int nargs, int ncases,
                              const _PyFbHeader *fh, const int32_t *succ,
                              const int16_t *pslot, const int16_t *sslot)
{
    int crc = _PyMethodSpecial_TryInlineContainerCases(
        site, next_slot, be, call_op, args, nargs, ncases, succ, pslot);
    if (crc != 0) {
        return crc;
    }
    if (call_op == _PyJIT_OP_call_PushInit && ncases == 2 && nargs == 4) {
        return try_inline_push_init(site, next_slot, be, args, fh,
                                    succ[0], pslot[0], succ[1], pslot[1]);
    }
    int irc = try_dispatch_builtin_intrinsic(
        site, next_slot, be, call_op, args, nargs, ncases, fh, succ, pslot);
    if (irc != 0) {
        return irc;
    }
    if (site->m->tier == MJ_TIER_BASELINE) {
        return 0;
    }
    if (call_op == _PyJIT_OP_obj_ValueGetattr && ncases == 2 && nargs == 2) {
        return try_inline_getattr_l1(site, next_slot, be, args, fh,
                                     succ[0], pslot[0],
                                     succ[1], pslot[1], sslot[1]);
    }
    if (call_op == _PyJIT_OP_obj_ValueGetmethod && ncases == 2 && nargs == 3) {
        return try_inline_getmethod_l1(site, next_slot, be, args, fh,
                                       succ[0], pslot[0], sslot[0],
                                       succ[1], pslot[1], sslot[1]);
    }
    if (call_op == _PyJIT_OP_obj_ValueSetattr && ncases == 2 && nargs == 3) {
        return try_inline_setattr_l1(site, next_slot, be, args, fh,
                                     succ[0], pslot[0], sslot[0],
                                     succ[1], pslot[1], sslot[1]);
    }
    return 0;
}

int
_PyMethodJit_ExpandSpecial(MJMethod *m, uint32_t w, MJSpecialHandler kind)
{
    switch (kind) {
        case MJ_SPECIAL_JUMP_WARM:
            return expand_jump_warm(m, w);
        case MJ_SPECIAL_START_FRAME:
            return expand_start_frame(m, w);
        case MJ_SPECIAL_RESUME_POLL:
            return expand_resume_poll(m, w);
        case MJ_SPECIAL_CALL_POLY_EXACT: {
            int inl = _PyMethodJit_TryInlineCallPoly(m, w);
            if (inl != 0) {
                return inl < 0 ? -1 : 0;
            }
            return _PyMethodJit_ExpandCallPolyExactAt(
                m, w, m->winfo[w].entry_block, 0);
        }
        case MJ_SPECIAL_UNPACK_TUPLE:
            return _PyMethodSpecial_ExpandUnpackSeq(m, w, 0);
        case MJ_SPECIAL_UNPACK_LIST:
            return _PyMethodSpecial_ExpandUnpackSeq(m, w, 1);
        case MJ_SPECIAL_UNPACK_GENERIC: {
            int32_t due_bid = _PyMethodJit_GetInterpretBlock(m, w);
            if (due_bid < 0) {
                return -1;
            }
            return _PyMethodSpecial_ExpandUnpackGeneric(m, w, m->winfo[w].entry_block, 0, due_bid);
        }
        case MJ_SPECIAL_BINARY_GENERIC: {
            int32_t due_bid = _PyMethodJit_GetInterpretBlock(m, w);
            if (due_bid < 0) {
                return -1;
            }
            return _PyMethodSpecial_ExpandBinaryGeneric(m, w, 0, m->winfo[w].entry_block, 0, due_bid);
        }
        case MJ_SPECIAL_ADD_GENERIC: {
            int32_t due_bid = _PyMethodJit_GetInterpretBlock(m, w);
            if (due_bid < 0) {
                return -1;
            }
            return _PyMethodSpecial_ExpandBinaryGeneric(m, w, 1, m->winfo[w].entry_block, 0, due_bid);
        }
        case MJ_SPECIAL_GETATTR_POINTER_SLOT:
            return expand_getattr_pointer_slot(m, w);
        case MJ_SPECIAL_FOR_ITER_GEN:
            return expand_for_iter_gen(m, w);
        case MJ_SPECIAL_SEND_GEN:
            return expand_send_gen(m, w);
        case MJ_SPECIAL_YIELD:
            return expand_yield(m, w);
        case MJ_SPECIAL_RETURN_GENERATOR:
            return expand_return_generator(m, w);
        case MJ_SPECIAL_NONE:
            Py_UNREACHABLE();
    }
    Py_UNREACHABLE();
}

/* Return 0 if callee word w cannot be expanded as a non-materializing builtin
 * intrinsic, 1 for read-only builtins (len/isinstance/dict.get/str.startswith/
 * str.endswith), or 2 for receiver-mutating builtins (list.append/list.pop). */
int
_PyMethodSpecial_CanInlineBuiltinWord(const MJMethod *m,
                                      const _PyCodeExec *exec,
                                      uint32_t w, int handler)
{
    (void)m;
    const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
    if (fmt->operands != _PyIR_OPERANDS_CALL ||
        fmt->roles[3] != _PyIR_ROLE_FB) {
        return 0;
    }
    const _PyIRWord *wp = &exec->words[w];
    uint32_t fb_idx = IR_D(wp[0]);
    if (fb_idx == IR_FB_SHARED) {
        return 0;
    }
    const _PyFbHeader *fh = _PyIR_FbEntry(exec->words, fb_idx);
    if (fh == NULL || fh->kind != FB_CALL) {
        return 0;
    }
    const _PyFbCall *cfb = (const _PyFbCall *)fh;
    int arm = _PyIR_DeclaredArm(handler);
    int has_self = _PyIR_CallHasSelf(wp[0]);
    int total = (int)IR_C(wp[0]);

    uint8_t kind;
    int arg_n;
    if (arm == ROP_HANDLER_Call_Bound1) {
        if (total != has_self + 1 || cfb->bound.def == NULL) return 0;
        kind = _PyJIT_INTRIN_BOUND1;
        arg_n = 1;
    }
    else if (arm == ROP_HANDLER_Call_Bound2) {
        if (total != has_self + 2 || cfb->bound.def == NULL) return 0;
        kind = _PyJIT_INTRIN_BOUND2;
        arg_n = 2;
    }
    else if (arm == ROP_HANDLER_Call_BoundMethod2) {
        if (!has_self || total != 2 || cfb->bound.def == NULL) return 0;
        kind = _PyJIT_INTRIN_BOUND_METHOD2;
        arg_n = 1;
    }
    else if (arm == ROP_HANDLER_Call_DescriptorFast ||
             arm == ROP_HANDLER_Call_DescriptorFastKeywords) {
        arg_n = total - 1;
        if (arg_n < 0 || arg_n > 2) return 0;
        kind = _PyJIT_INTRIN_DESCR_FAST;
    }
    else if (arm == ROP_HANDLER_Call_BuiltinFast ||
             arm == ROP_HANDLER_Call_BuiltinFastKeywords) {
        if (has_self || total < 2 || total > 3) return 0;
        kind = _PyJIT_INTRIN_BUILTIN_FAST;
        arg_n = total;
    }
    else if (arm == ROP_HANDLER_Call_BuiltinClass) {
        if (total != has_self + 1) return 0;
        kind = _PyJIT_INTRIN_TYPE_CALL;
        arg_n = 1;
    }
    else {
        return 0;
    }

    _PyJitIntrinsicMatch match;
    if (!_PyJitIntrinsic_Match(_PyInterpreterState_GET(), _PyJIT_INTRIN_METHOD,
                               kind, arg_n, NULL, _PyJIT_NO_REF, cfb, &match)) {
        return 0;
    }
    if (mj_builtin_emitter(match.desc->id) == NULL) {
        return 0;
    }
    if (match.desc->owner_type == &PyUnicode_Type &&
        !mj_has_compact_ascii_layout()) {
        return 0;
    }
    return (match.desc->effects == _PyJIT_INTRIN_MUTATES_RECV) ? 2 : 1;
}

#endif  /* _PY_JIT_SUPPORTED */
