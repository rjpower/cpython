/* Hand-lowered MJSpecialHandler arms for the method JIT
 * (Python/method_special.c): Jump.Warm, Start.Frame, Resume.Poll,
 * Call.PolyExact, Unpack.{Tuple,List,Generic}, Binary.Generic, Add.Generic,
 * and GetAttr.PointerSlot. */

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
#include "pycore_jit_ir.h"
#include "pycore_long_value.h"
#include "pycore_object.h"
#include "pycore_pyhash.h"
#include "pycore_rop_bind.h"
#include "pycore_rop_metadata.h"
#include "pycore_runtime.h"
#include "pycore_setobject.h"
#include "pycore_trace.h"
#include "pycore_typecache.h"
#include "pycore_typeobject.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "method_expand_internal.h"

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
        _PyJitRef a_ip[1] = {frame};
        _PyJitIns ins_ip = {
            .op = _PyJIT_OP_obj_LoadField, .rep = _PyJIT_REP_PTR, .nargs = 1,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
            .field = _PyJIT_FIELD_Frame_instr_ptr, .imm = -1,
        };
        _PyJitRef ip = _PyMethodJit_BeEmit(&be, &ins_ip, a_ip);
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

/* Call.PolyExact: call.PolyProbe -> Exact (PushPolyExact) | Bound (PushPolyBoundExact) | Miss */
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

    int32_t exact_bid = _PyMethodJit_NewBlock(m, -1, force_cold);
    int32_t bound_bid = _PyMethodJit_NewBlock(m, -1, force_cold);
    int32_t miss_bid = _PyMethodJit_GetMissBlock(m, w);
    if (exact_bid < 0 || bound_bid < 0 || miss_bid < 0) {
        return -1;
    }
    if (m->max_tpl_slots < 1) {
        m->max_tpl_slots = 1;
    }

    /* Entry: call.PolyProbe(tstate, frame, fn_v, &words[w], fb) */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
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
        b->u.dispatch.entry_zero = 0;
    }
    return m->failed ? -1 : 0;
}

/* Inline _PyFb_TickQuiet(fb): guard counter >= UNREACHABLE_BACKOFF (else
 * jump to due_bid without mutating counter), then advance counter in place. */
static int
be_emit_fb_tick(MJBlockEmit *be, _PyFbHeader *fb, int32_t due_bid)
{
    if (fb == NULL || fb == _PyIR_FbEntry(be->m->words, IR_FB_SHARED)) {
        return 0;
    }
    static_assert(sizeof(fb->counter.value_and_backoff) == 2,
                  "fb.Tick inline assumes 16-bit backoff counter");
    _PyJitRef fb_ptr = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                            (int64_t)(uintptr_t)fb);
    _PyJitRef cur = _PyMethodJit_BeLoadU16At(
        be, fb_ptr, (int64_t)offsetof(_PyFbHeader, counter.value_and_backoff));
    _PyJitRef quiet = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Le, _PyJIT_REP_BOOL,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, UNREACHABLE_BACKOFF), cur);
    if (_PyMethodJit_BeEmitGuard(be, quiet, due_bid) < 0) {
        return -1;
    }
    _PyJitRef next = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Sub, _PyJIT_REP_I64,
        cur, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1 << BACKOFF_BITS));
    _PyJitRef sa[2] = {fb_ptr, next};
    (void)_PyMethodJit_BeEmitOp(
        be, _PyJIT_OP_mem_Store16, _PyJIT_REP_NONE, 0,
        (int64_t)offsetof(_PyFbHeader, counter.value_and_backoff), sa, 2);
    return be->m->failed ? -1 : 0;
}

static _PyJitRef
be_emit_checked_op(MJBlockEmit *be, uint16_t op, uint8_t rep,
                   const _PyJitRef *args, int nargs, int32_t fail_bid)
{
    int g = _PyMethodJit_AddGuard(be->m, be_block(be), fail_bid);
    if (g < 0) {
        be->m->failed = 1;
        return _PyJIT_NO_REF;
    }
    _PyJitIns ins = {
        .op = op,
        .rep = rep,
        .nargs = (uint8_t)nargs,
        .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF,
        .snap = (uint16_t)g,
        .imm = 0,
    };
    return _PyMethodJit_BeEmit(be, &ins, args);
}

/* Shared Unpack publish/retire epilogue: take temp source, publish n items
 * from items[0..n-1] into the Unpack span destinations saving old owners,
 * close old owners + temp source + optional held staging tuple, jump next. */
static void
be_emit_unpack_publish(MJBlockEmit *be, uint32_t w, int src_slot, int src_local,
                       int n, _PyJitRef items, _PyJitRef held_ref,
                       int32_t next_bid)
{
    const _PyIRWord *head = &be->m->words[w];
    _PyJitRef taken_src = _PyJIT_NO_REF;
    if (!src_local) {
        taken_src = _PyMethodJit_BeLoadHome(be, src_slot);
        _PyMethodJit_BeStoreHome(be, src_slot,
                                 _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
    }

    _PyJitRef old_refs[_PY_ROP_PARK];
    for (int k = 0; k < n; k++) {
        int slot = _PyIR_SpanElement(head, ROP_HANDLER_Unpack_Generic, k);
        old_refs[k] = _PyMethodJit_BeLoadHome(be, slot);
        _PyJitRef item = _PyMethodJit_BeLoadAtOff(
            be, items, (int64_t)((size_t)k * sizeof(PyValue)), _PyJIT_REP_WORD);
        _PyJitRef dup = _PyMethodJit_BeDup(be, item);
        _PyMethodJit_BeStoreHome(be, slot, dup);
    }

    for (int k = 0; k < n; k++) {
        _PyMethodJit_BeClose(be, old_refs[k]);
    }
    if (taken_src != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(be, taken_src);
    }
    if (held_ref != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(be, held_ref);
    }

    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = next_bid;
}

/* Unpack.Tuple / Unpack.List (GIL, n <= _PY_ROP_PARK): single hot block */
static int
expand_unpack_seq(MJMethod *m, uint32_t w, int is_list)
{
    _PyIRWord head = m->words[w];
    uint32_t wlen = (uint32_t)_PyIR_WordLength(head);
    int n = (int)IR_A(head);
    int src_slot = (int)IR_B(head);
    int src_local = (head & IR_F_LOCAL_B) != 0;
    assert(n >= 0 && n <= _PY_ROP_PARK);

    int32_t bid = m->winfo[w].entry_block;
    int32_t miss_bid = _PyMethodJit_GetMissBlock(m, w);
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + wlen);
    if (miss_bid < 0 || next_bid < 0) {
        return -1;
    }

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef v = _PyMethodJit_BeLoadHome(&be, src_slot);

    /* Guard 1: val.IsObject(v) */
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, v);
    if (_PyMethodJit_BeEmitGuard(&be, is_obj, miss_bid) < 0) {
        return -1;
    }

    /* Guard 2: ob_type == &PyList_Type / &PyTuple_Type */
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, v);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef want_tp = _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
        (int64_t)(uintptr_t)(is_list ? &PyList_Type : &PyTuple_Type));
    _PyJitRef tp_ok = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, tp, want_tp);
    if (_PyMethodJit_BeEmitGuard(&be, tp_ok, miss_bid) < 0) {
        return -1;
    }

    /* Guard 3: ob_size == n */
    _PyJitRef sz = _PyMethodJit_BeLoadFieldCached(
        &be, obj, is_list ? _PyJIT_FIELD_List_size : _PyJIT_FIELD_Tuple_size,
        _PyJIT_REP_SIZE, -1);
    _PyJitRef want_sz = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, (int64_t)n);
    _PyJitRef sz_ok = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, sz, want_sz);
    if (_PyMethodJit_BeEmitGuard(&be, sz_ok, miss_bid) < 0) {
        return -1;
    }

    /* Items pointer: list->ob_item or &tuple->ob_item[0] */
    _PyJitRef items;
    if (is_list) {
        items = _PyMethodJit_BeLoadFieldCached(
            &be, obj, _PyJIT_FIELD_List_items, _PyJIT_REP_PTR, -1);
    }
    else {
        items = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, obj,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64,
                                 (int64_t)offsetof(PyTupleObject, ob_item)));
    }

    be_emit_unpack_publish(&be, w, src_slot, src_local, n, items,
                           _PyJIT_NO_REF, next_bid);
    return m->failed ? -1 : 0;
}

/* Unpack.Generic (standalone or cold miss_copy, n <= _PY_ROP_PARK):
 * inline fb.Tick, exact tuple/list fast paths (when hot), and
 * obj.UnpackIterable C helper fallback for arbitrary iterables / errors. */
static int
expand_unpack_generic(MJMethod *m, uint32_t w, int32_t entry_bid,
                      uint8_t force_cold, int32_t due_bid)
{
    _PyIRWord head = m->words[w];
    uint32_t wlen = (uint32_t)_PyIR_WordLength(head);
    int n = (int)IR_A(head);
    int src_slot = (int)IR_B(head);
    int src_local = (head & IR_F_LOCAL_B) != 0;
    assert(n >= 0 && n <= _PY_ROP_PARK);

    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + wlen);
    int32_t items_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t staged_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t failed_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (next_bid < 0 || items_bid < 0 || staged_bid < 0 || failed_bid < 0) {
        return -1;
    }
    if (m->max_tpl_slots < 1) {
        m->max_tpl_slots = 1;
    }

    _PyFbHeader *fb = _PyIR_InstrFeedback(m->code, m->exec, &m->words[w]);
    int32_t iter_bid = entry_bid;

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    if (be_emit_fb_tick(&be, fb, due_bid) < 0) {
        return -1;
    }

    if (!force_cold) {
        int32_t list_bid = _PyMethodJit_NewBlock(m, -1, 0);
        iter_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (list_bid < 0 || iter_bid < 0) {
            return -1;
        }
        /* Fast path 1 (inline in entry): exact tuple of length n */
        _PyJitRef v = _PyMethodJit_BeLoadHome(&be, src_slot);
        _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, v);
        if (_PyMethodJit_BeEmitGuard(&be, is_obj, iter_bid) < 0) {
            return -1;
        }
        _PyJitRef obj = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, v);
        _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
            &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        _PyJitRef is_tuple = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, tp,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTuple_Type));
        if (_PyMethodJit_BeEmitGuard(&be, is_tuple, list_bid) < 0) {
            return -1;
        }
        _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
            &be, obj, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
        _PyJitRef tsz_ok = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, tsz,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, (int64_t)n));
        if (_PyMethodJit_BeEmitGuard(&be, tsz_ok, iter_bid) < 0) {
            return -1;
        }
        _PyJitRef titems = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, obj,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64,
                                 (int64_t)offsetof(PyTupleObject, ob_item)));
        be_emit_unpack_publish(&be, w, src_slot, src_local, n, titems,
                               _PyJIT_NO_REF, next_bid);

        /* Fast path 2: exact list of length n */
        _PyMethodJit_BeInit(&be, m, list_bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef lv = _PyMethodJit_BeLoadHome(&be, src_slot);
        _PyJitRef lobj = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, lv);
        _PyJitRef ltp = _PyMethodJit_BeLoadFieldCached(
            &be, lobj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        _PyJitRef is_list = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, ltp,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyList_Type));
        if (_PyMethodJit_BeEmitGuard(&be, is_list, iter_bid) < 0) {
            return -1;
        }
        _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(
            &be, lobj, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
        _PyJitRef lsz_ok = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, lsz,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, (int64_t)n));
        if (_PyMethodJit_BeEmitGuard(&be, lsz_ok, iter_bid) < 0) {
            return -1;
        }
        _PyJitRef litems = _PyMethodJit_BeLoadFieldCached(
            &be, lobj, _PyJIT_FIELD_List_items, _PyJIT_REP_PTR, -1);
        be_emit_unpack_publish(&be, w, src_slot, src_local, n, litems,
                               _PyJIT_NO_REF, next_bid);

        _PyMethodJit_BeInit(&be, m, iter_bid, w, MJ_FRAME_LIVE, NULL);
    }

    /* Iterable fallback: call obj.UnpackIterable(source, n, &area) */
    _PyJitRef iv = _PyMethodJit_BeLoadHome(&be, src_slot);
    _PyJitRef cnt = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, (int64_t)n);
    _PyMethodJit_BePublishIp(&be);

    MJBlock *ib = be_block(&be);
    ib->term = MJ_TERM_CASES;
    ib->u.cases.call_op = _PyJIT_OP_obj_UnpackIterable;
    ib->u.cases.call_nargs = 2;
    ib->u.cases.ncases = 3;
    ib->u.cases.drain_after = 1;
    ib->u.cases.call_out_slot = _PyJIT_NO_REF;
    ib->u.cases.call_args[0] = iv;
    ib->u.cases.call_args[1] = cnt;
    ib->succ[0] = items_bid;
    ib->succ[1] = failed_bid;
    ib->succ[2] = staged_bid;
    ib->u.cases.payload_slot[0] = 0;
    ib->u.cases.payload_slot[1] = -1;
    ib->u.cases.payload_slot[2] = 0;
    ib->u.cases.second_slot[0] = -1;
    ib->u.cases.second_slot[1] = -1;
    ib->u.cases.second_slot[2] = -1;

    /* Case 0 (unheld items pointer) */
    _PyMethodJit_BeInit(&be, m, items_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef raw_items = _PyMethodJit_BeLoadTpl(&be, 0, _PyJIT_REP_PTR);
    be_emit_unpack_publish(&be, w, src_slot, src_local, n, raw_items,
                           _PyJIT_NO_REF, next_bid);

    /* Case 2 (staged tuple in held owner) */
    _PyMethodJit_BeInit(&be, m, staged_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef held = _PyMethodJit_BeLoadTpl(&be, 0, _PyJIT_REP_WORD);
    _PyJitRef staged_obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, held);
    _PyJitRef staged_items = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, staged_obj,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64,
                             (int64_t)offsetof(PyTupleObject, ob_item)));
    be_emit_unpack_publish(&be, w, src_slot, src_local, n, staged_items,
                           held, next_bid);

    /* Case 1 (error: py.Unpack.Failed keeps source in its home) */
    MJBlock *fb_blk = &m->blocks[failed_bid];
    fb_blk->term = MJ_TERM_EXIT_RAISE;
    fb_blk->u.exit_raise.word = w;
    fb_blk->u.exit_raise.entry = ROP_POINT_Unpack_Failed;
    fb_blk->u.exit_raise.use_frame_ip = 0;

    return m->failed ? -1 : 0;
}

static void
be_emit_binary_inline_publish(MJBlockEmit *be, int dst_slot,
                              int x_slot, int x_local,
                              int y_slot, int y_local,
                              _PyJitRef res, int32_t next_bid)
{
    int dst_cleared = (!x_local && dst_slot == x_slot) ||
                      (!y_local && dst_slot == y_slot);
    _PyJitRef zword = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
    if (!x_local && x_slot != dst_slot) {
        _PyMethodJit_BeStoreHome(be, x_slot, zword);
    }
    if (!y_local && y_slot != dst_slot) {
        _PyMethodJit_BeStoreHome(be, y_slot, zword);
    }
    if (dst_cleared) {
        _PyMethodJit_BeStoreHome(be, dst_slot, res);
    }
    else {
        _PyJitRef old_dst = _PyMethodJit_BeLoadHome(be, dst_slot);
        _PyMethodJit_BeStoreHome(be, dst_slot, res);
        _PyMethodJit_BeClose(be, old_dst);
    }
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = next_bid;
}

/* Binary.Generic / Add.Generic (standalone hot or compact cold miss_copy):
 * inline fb.Tick, compile-time-op-specialized int51 + float fast paths when
 * hot, and arith.BinaryOpValue (_PyEval_value_binary_op) fallback for general
 * objects / overflows / exceptions. */
static int
expand_binary_generic(MJMethod *m, uint32_t w, int is_add, int32_t entry_bid,
                      uint8_t force_cold, int32_t due_bid)
{
    _PyIRWord head = m->words[w];
    uint32_t wlen = (uint32_t)_PyIR_WordLength(head);
    int dst_slot = (int)IR_A(head);
    int x_slot = (int)IR_B(head);
    int y_slot = (int)IR_C(head);
    int x_local = (head & IR_F_LOCAL_B) != 0;
    int y_local = (head & IR_F_LOCAL_C) != 0;
    uint32_t nb_op = is_add ? ROP_NUMERIC_NB_ADD : (uint32_t)IR_D(head);
    _PyFbHeader *fb = _PyIR_InstrFeedback(m->code, m->exec, &m->words[w]);

    const _PyJitNumericBinop *binop = force_cold ? NULL : _PyJit_NumericBinopInfo((int)nb_op);
    uint16_t int_op = binop != NULL ? binop->int_op : 0;
    int int_guard = binop != NULL ? binop->int_guard : 0;
    int int_checked = binop != NULL ? binop->int_checked : 0;
    uint16_t float_op = binop != NULL ? binop->float_op : 0;
    int float_checked = binop != NULL ? binop->float_checked : 0;
    uint8_t lookup_cold = (force_cold || int_op != 0 || float_op != 0) ? 1 : 0;

    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + wlen);
    int32_t result_bid = _PyMethodJit_NewBlock(m, -1, lookup_cold);
    int32_t failed_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (next_bid < 0 || result_bid < 0 || failed_bid < 0) {
        return -1;
    }
    if (m->max_tpl_slots < 1) {
        m->max_tpl_slots = 1;
    }

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    if (be_emit_fb_tick(&be, fb, due_bid) < 0) {
        return -1;
    }

    int32_t lookup_bid = entry_bid;
    if (int_op != 0 || float_op != 0) {
        lookup_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (lookup_bid < 0) {
            return -1;
        }
        int both_paths = (int_op != 0 && float_op != 0);
        int32_t float_bid = both_paths ? _PyMethodJit_NewBlock(m, -1, 1) : lookup_bid;
        int32_t inline_pub_bid = both_paths ? _PyMethodJit_NewBlock(m, -1, 0) : -1;
        if (float_bid < 0 || (both_paths && inline_pub_bid < 0)) {
            return -1;
        }

        if (int_op != 0) {
            _PyJitRef lx = _PyMethodJit_BeLoadHome(&be, x_slot);
            _PyJitRef ly = _PyMethodJit_BeLoadHome(&be, y_slot);
            _PyJitRef both_int = _PyMethodJit_BeEmitBinop(
                &be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, lx, ly);
            if (_PyMethodJit_BeEmitGuard(&be, both_int, float_bid) < 0) {
                return -1;
            }
            _PyJitRef a = _PyMethodJit_BeEmitUnary(
                &be, _PyJIT_OP_val_IntScaled, _PyJIT_REP_SCALED, lx);
            _PyJitRef b = _PyMethodJit_BeEmitUnary(
                &be, _PyJIT_OP_val_IntScaled, _PyJIT_REP_SCALED, ly);
            if (int_guard == 1) {
                _PyJitRef nz = _PyMethodJit_BeEmitBinop(
                    &be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
                    b, _PyMethodJit_BeConst(&be, _PyJIT_REP_SCALED, 0));
                if (_PyMethodJit_BeEmitGuard(&be, nz, lookup_bid) < 0) {
                    return -1;
                }
            }
            else if (int_guard == 2) {
                _PyJitRef ge = _PyMethodJit_BeEmitBinop(
                    &be, _PyJIT_OP_arith_Le, _PyJIT_REP_BOOL,
                    _PyMethodJit_BeConst(&be, _PyJIT_REP_SCALED, 0), b);
                if (_PyMethodJit_BeEmitGuard(&be, ge, lookup_bid) < 0) {
                    return -1;
                }
            }
            _PyJitRef s;
            if (int_checked) {
                _PyJitRef ab[2] = {a, b};
                s = be_emit_checked_op(&be, int_op, _PyJIT_REP_SCALED, ab, 2, lookup_bid);
            }
            else {
                s = _PyMethodJit_BeEmitBinop(&be, int_op, _PyJIT_REP_SCALED, a, b);
            }
            _PyJitRef res = _PyMethodJit_BeEmitUnary(
                &be, _PyJIT_OP_val_FromIntScaled, _PyJIT_REP_WORD, s);
            if (both_paths) {
                _PyMethodJit_BeStoreTpl(&be, 0, res);
                be_block(&be)->term = MJ_TERM_JUMP;
                be_block(&be)->succ[0] = inline_pub_bid;
            }
            else {
                be_emit_binary_inline_publish(&be, dst_slot, x_slot, x_local,
                                              y_slot, y_local, res, next_bid);
            }
        }

        if (float_op != 0) {
            if (int_op != 0) {
                _PyMethodJit_BeInit(&be, m, float_bid, w, MJ_FRAME_LIVE, NULL);
            }
            _PyJitRef fx = _PyMethodJit_BeLoadHome(&be, x_slot);
            _PyJitRef fy = _PyMethodJit_BeLoadHome(&be, y_slot);
            _PyJitRef is_flt = _PyMethodJit_BeEmitBinop(
                &be, _PyJIT_OP_val_FloatOperands, _PyJIT_REP_BOOL, fx, fy);
            if (_PyMethodJit_BeEmitGuard(&be, is_flt, lookup_bid) < 0) {
                return -1;
            }
            _PyJitRef ad = _PyMethodJit_BeEmitUnary(
                &be, _PyJIT_OP_val_AsDouble, _PyJIT_REP_F64, fx);
            _PyJitRef bd = _PyMethodJit_BeEmitUnary(
                &be, _PyJIT_OP_val_AsDouble, _PyJIT_REP_F64, fy);
            _PyJitRef d;
            if (float_checked) {
                _PyJitRef ab[2] = {ad, bd};
                d = be_emit_checked_op(&be, float_op, _PyJIT_REP_F64, ab, 2, lookup_bid);
            }
            else {
                d = _PyMethodJit_BeEmitBinop(&be, float_op, _PyJIT_REP_F64, ad, bd);
            }
            _PyJitRef da[1] = {d};
            _PyJitRef res = be_emit_checked_op(&be, _PyJIT_OP_val_FloatWord,
                                               _PyJIT_REP_WORD, da, 1, lookup_bid);
            if (both_paths) {
                _PyMethodJit_BeStoreTpl(&be, 0, res);
                be_block(&be)->term = MJ_TERM_JUMP;
                be_block(&be)->succ[0] = inline_pub_bid;
            }
            else {
                be_emit_binary_inline_publish(&be, dst_slot, x_slot, x_local,
                                              y_slot, y_local, res, next_bid);
            }
        }

        if (both_paths) {
            _PyMethodJit_BeInit(&be, m, inline_pub_bid, w, MJ_FRAME_LIVE, NULL);
            _PyJitRef res = _PyMethodJit_BeLoadTpl(&be, 0, _PyJIT_REP_WORD);
            be_emit_binary_inline_publish(&be, dst_slot, x_slot, x_local,
                                          y_slot, y_local, res, next_bid);
        }

        _PyMethodJit_BeInit(&be, m, lookup_bid, w, MJ_FRAME_LIVE, NULL);
    }

    /* General lookup: call arith.BinaryOpValue(nb_op, x, y) */
    _PyJitRef op_ref = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, (int64_t)nb_op);
    _PyJitRef lhs = _PyMethodJit_BeLoadHome(&be, x_slot);
    _PyJitRef rhs = _PyMethodJit_BeLoadHome(&be, y_slot);
    _PyMethodJit_BePublishIp(&be);

    MJBlock *lb = be_block(&be);
    lb->term = MJ_TERM_CASES;
    lb->u.cases.call_op = _PyJIT_OP_arith_BinaryOpValue;
    lb->u.cases.call_nargs = 3;
    lb->u.cases.ncases = 2;
    lb->u.cases.drain_after = 1;
    lb->u.cases.call_out_slot = _PyJIT_NO_REF;
    lb->u.cases.call_args[0] = op_ref;
    lb->u.cases.call_args[1] = lhs;
    lb->u.cases.call_args[2] = rhs;
    lb->succ[0] = result_bid;
    lb->succ[1] = failed_bid;
    lb->u.cases.payload_slot[0] = 0;
    lb->u.cases.payload_slot[1] = -1;
    lb->u.cases.second_slot[0] = -1;
    lb->u.cases.second_slot[1] = -1;

    /* Result: take temp operands, publish dst, close taken temps + old dst */
    _PyMethodJit_BeInit(&be, m, result_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef res = _PyMethodJit_BeLoadTpl(&be, 0, _PyJIT_REP_WORD);
    _PyJitRef zword = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);
    _PyJitRef taken_x = _PyJIT_NO_REF;
    _PyJitRef taken_y = _PyJIT_NO_REF;
    if (!x_local) {
        taken_x = _PyMethodJit_BeLoadHome(&be, x_slot);
        _PyMethodJit_BeStoreHome(&be, x_slot, zword);
    }
    if (!y_local) {
        taken_y = _PyMethodJit_BeLoadHome(&be, y_slot);
        _PyMethodJit_BeStoreHome(&be, y_slot, zword);
    }
    _PyJitRef old_dst = _PyMethodJit_BeLoadHome(&be, dst_slot);
    _PyMethodJit_BeStoreHome(&be, dst_slot, res);
    if (taken_x != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(&be, taken_x);
    }
    if (taken_y != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(&be, taken_y);
    }
    _PyMethodJit_BeClose(&be, old_dst);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = next_bid;

    /* Failed: retire temporary operands [y, x] before raising */
    _PyMethodJit_BeInit(&be, m, failed_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef fzword = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);
    _PyJitRef fy_close = _PyJIT_NO_REF;
    _PyJitRef fx_close = _PyJIT_NO_REF;
    if (!y_local) {
        fy_close = _PyMethodJit_BeLoadHome(&be, y_slot);
        _PyMethodJit_BeStoreHome(&be, y_slot, fzword);
    }
    if (!x_local) {
        fx_close = _PyMethodJit_BeLoadHome(&be, x_slot);
        _PyMethodJit_BeStoreHome(&be, x_slot, fzword);
    }
    if (fy_close != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(&be, fy_close);
    }
    if (fx_close != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(&be, fx_close);
    }
    MJBlock *fb_blk = be_block(&be);
    fb_blk->term = MJ_TERM_EXIT_RAISE;
    fb_blk->u.exit_raise.word = w;
    fb_blk->u.exit_raise.entry = is_add ? ROP_POINT_Add_OpFailed : ROP_POINT_Binary_OpFailed;
    fb_blk->u.exit_raise.use_frame_ip = 0;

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
            return expand_binary_generic(m, w, 0, entry_bid, 1, raw_miss_bid);
        case MJ_SPECIAL_ADD_GENERIC:
            return expand_binary_generic(m, w, 1, entry_bid, 1, raw_miss_bid);
        case MJ_SPECIAL_UNPACK_GENERIC:
            return expand_unpack_generic(m, w, entry_bid, 1, raw_miss_bid);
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

/* ---- Inline fast paths for isinstance, frozenset bitmap, and L1 getattr */

/* ---- Unified site operand helpers for outer and inlined frames --------- */

static inline _PyJitRef
site_load_slot(const MJInlineSite *site, MJBlockEmit *be, int slot)
{
    return site->ic != NULL
        ? _PyMethodInline_LoadVSlotFresh(site->ic, be, slot)
        : _PyMethodJit_BeLoadHome(be, slot);
}

static inline uint8_t
site_needs_drain(const MJInlineSite *site, uint16_t call_op)
{
    return site->ic != NULL ? 0 : (uint8_t)_PyMethodPlan_NeedsDrainAfter(call_op);
}

static int
site_find_src_slot(const MJInlineSite *site, int src_idx)
{
    _PyIRWord word = site->words[site->word_idx];
    const _PyIRFormat *fmt = _PyIR_FormatOf(site->handler);
    uint16_t fields[4] = {
        (uint16_t)IR_A(word), (uint16_t)IR_B(word),
        (uint16_t)IR_C(word), (uint16_t)IR_D(word),
    };
    uint8_t want = (uint8_t)(_PyIR_ROLE_SRC + src_idx);
    for (int f = 0; f < 4; f++) {
        if (fmt->roles[f] == want) {
            return (int)fields[f];
        }
    }
    return -1;
}

static inline int16_t
special_alloc_tpl(MJMethod *m, uint16_t *next_slot)
{
    int16_t s = (int16_t)(*next_slot)++;
    if (*next_slot > m->max_tpl_slots) {
        m->max_tpl_slots = *next_slot;
    }
    return s;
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

static inline _PyJitRef
be_ptr_at_indexed_off(MJBlockEmit *be, _PyJitRef base, _PyJitRef idx,
                      int shift, int64_t disp)
{
    _PyJitRef scaled = idx;
    if (shift != 0) {
        scaled = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Shl, _PyJIT_REP_I64,
            idx, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, shift));
    }
    _PyJitRef off = scaled;
    if (disp != 0) {
        off = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Add, _PyJIT_REP_I64,
            scaled, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, disp));
    }
    return _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_obj_AddressAt,
                                    _PyJIT_REP_PTR, base, off);
}

static inline _PyJitRef
be_test_bit_in_mask(MJBlockEmit *be, _PyJitRef bit_idx, _PyJitRef mask_ref)
{
    _PyJitRef shifted = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Shr, _PyJIT_REP_I64, mask_ref, bit_idx);
    _PyJitRef lsb = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
        shifted, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    return _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        lsb, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
}

static _PyJitRef
be_emit_l1_probe(MJBlockEmit *be, _PyJitRef tp, PyObject *name,
                 int32_t fallback_bid)
{
    static_assert(sizeof(struct _type_cache_l1_entry) * _Py_TYPECACHE_L1_WAYS == 64,
                  "L1 inline probe assumes 64-byte 2-way L1 sets");
    _PyJitRef ver = _PyMethodJit_BeLoadU32At(
        be, tp, (int64_t)offsetof(PyTypeObject, tp_version_tag));
    _PyJitRef ver_nz = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        ver, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(be, ver_nz, fallback_bid) < 0) {
        return _PyJIT_NO_REF;
    }
    _PyJitRef interp = _PyMethodJit_BeLoadAtOff(
        be, _PyMethodJit_BeThread(be),
        (int64_t)offsetof(PyThreadState, interp), _PyJIT_REP_PTR);
    _PyJitRef l1 = _PyMethodJit_BeLoadAtOff(
        be, interp, (int64_t)offsetof(PyInterpreterState, types.type_cache_l1),
        _PyJIT_REP_PTR);
    _PyJitRef l1_nz = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        l1, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
    if (_PyMethodJit_BeEmitGuard(be, l1_nz, fallback_bid) < 0) {
        return _PyJIT_NO_REF;
    }
    _PyJitRef v_shl = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Shl, _PyJIT_REP_I64,
        ver, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 20));
    _PyJitRef v_xor = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Xor, _PyJIT_REP_I64, v_shl, ver);
    _PyJitRef hx = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Xor, _PyJIT_REP_I64, v_xor,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)((uintptr_t)name >> 4)));
    _PyJitRef prod = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Mul, _PyJIT_REP_I64, hx,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_Py_TYPECACHE_L1_HASH_MUL));
    _PyJitRef raw_idx = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Shr, _PyJIT_REP_I64, prod,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 64 - _Py_TYPECACHE_L1_SET_LOG2));
    _PyJitRef set_idx = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, raw_idx,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                             (int64_t)((1ULL << _Py_TYPECACHE_L1_SET_LOG2) - 1)));
    _PyJitRef entry = be_ptr_at_indexed_off(be, l1, set_idx, 6, 0);
    _PyJitRef e_ver = _PyMethodJit_BeLoadU32At(
        be, entry, (int64_t)offsetof(struct _type_cache_l1_entry, version_tag));
    _PyJitRef ver_eq = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, e_ver, ver);
    if (_PyMethodJit_BeEmitGuard(be, ver_eq, fallback_bid) < 0) {
        return _PyJIT_NO_REF;
    }
    _PyJitRef e_name = _PyMethodJit_BeLoadAtOff(
        be, entry, (int64_t)offsetof(struct _type_cache_l1_entry, name), _PyJIT_REP_PTR);
    _PyJitRef name_eq = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, e_name,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)name));
    if (_PyMethodJit_BeEmitGuard(be, name_eq, fallback_bid) < 0) {
        return _PyJIT_NO_REF;
    }
    return entry;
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
    _PyJitRef entry = be_emit_l1_probe(&mbe, meta, ic_name, fallback_bid);
    if (entry == _PyJIT_NO_REF) {
        return -1;
    }
    _PyJitRef e_val = _PyMethodJit_BeLoadAtOff(
        &mbe, entry, (int64_t)offsetof(struct _type_cache_l1_entry, value_bits),
        _PyJIT_REP_WORD);
    _PyJitRef ic_ok = _PyMethodJit_BeEmitBinop(
        &mbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        e_val, _PyMethodJit_BeConst(&mbe, _PyJIT_REP_WORD, ic_word));
    if (_PyMethodJit_BeEmitGuard(&mbe, ic_ok, fallback_bid) < 0) {
        return -1;
    }
    be_block(&mbe)->term = MJ_TERM_JUMP;
    be_block(&mbe)->succ[0] = sub_bid;
    return meta_bid;
}

static int
resolve_const_or_hint_word(const MJInlineSite *site, const MJBlockEmit *be,
                           _PyJitRef ref, int slot,
                           int64_t *out_word, int *out_from_hint,
                           int *out_hint_builtin)
{
    const _PyJitIR *ir = be_block((MJBlockEmit *)be)->ir;
    if (ref < ir->nins && ir->ins[ref].op == _PyJIT_OP_trace_Const &&
        ir->ins[ref].rep == _PyJIT_REP_WORD) {
        *out_word = ir->ins[ref].imm;
        *out_from_hint = 0;
        *out_hint_builtin = 0;
        return 1;
    }
    if (site->ic != NULL) {
        if (_PyMethodInline_ConstWord(site->ic, slot, out_word)) {
            *out_from_hint = 0;
            *out_hint_builtin = 0;
            return 1;
        }
        return 0;
    }
    if (be->ebb != NULL && slot >= 0 && slot < MJ_EBB_MAX_SLOTS &&
        (be->ebb->baked_hint_mask & (UINT64_C(1) << slot))) {
        *out_word = be->ebb->baked_hint_val[slot];
        *out_from_hint = 1;
        *out_hint_builtin = be->ebb->baked_hint_builtin[slot];
        return 1;
    }
    return 0;
}

static int
emit_baked_hint_guard(MJBlockEmit *be, _PyJitRef val_ref, int64_t hint_word,
                      int is_builtin, int need_cell_guard, int32_t fallback_bid)
{
    MJMethod *m = be->m;
    if (need_cell_guard) {
        MJDictCell *cell = is_builtin ? m->builtins_cell : m->globals_cell;
        if (cell == NULL) {
            return -1;
        }
        _PyJitRef vptr = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&cell->valid);
        _PyJitRef vbyte = _PyMethodJit_BeLoadU8At(be, vptr, 0);
        _PyJitRef vok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
            vbyte, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
        if (_PyMethodJit_BeEmitGuard(be, vok, fallback_bid) < 0) {
            return -1;
        }
    }
    _PyJitRef eq = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        val_ref, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, hint_word));
    return _PyMethodJit_BeEmitGuard(be, eq, fallback_bid);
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
    if (!resolve_const_or_hint_word(site, be, cls_ref, a1_slot, &word,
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
        if (from_hint &&
            emit_baked_hint_guard(be, cls, hint_word, hint_builtin,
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

    /* Runtime cls (or mutable heap class / custom metaclass): check exact
     * ob_type == cls FIRST (sound for every class & metaclass!), then verify
     * plain PyType_Type or L1-cached plain metaclass before primary-supers. */
    int32_t sub_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (sub_bid < 0) {
        return -1;
    }
    _PyJitRef is_obj_x = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_IsObject,
                                                  _PyJIT_REP_BOOL, x);
    if (_PyMethodJit_BeEmitGuard(be, is_obj_x, fallback_bid) < 0) {
        return -1;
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
    _PyJitRef xo = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, x);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(be, xo,
                                                  _PyJIT_FIELD_Object_type,
                                                  _PyJIT_REP_PTR, -1);
    int16_t tp_slot = special_alloc_tpl(m, next_slot);
    int16_t co_slot = special_alloc_tpl(m, next_slot);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)tp_slot, tp);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)co_slot, co);
    _PyJitRef exact = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Eq,
                                               _PyJIT_REP_BOOL, tp, co);
    int32_t non_exact_bid = sub_bid;
    if (!cls_known_type) {
        non_exact_bid = _PyMethodJit_NewBlock(m, -1, 0);
        if (non_exact_bid < 0) {
            return -1;
        }
        MJBlockEmit cbe;
        _PyMethodJit_BeInit(&cbe, m, non_exact_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef nco = _PyMethodJit_BeLoadTpl(&cbe, (uint16_t)co_slot, _PyJIT_REP_PTR);
        _PyJitRef ctp = _PyMethodJit_BeLoadFieldCached(&cbe, nco,
                                                       _PyJIT_FIELD_Object_type,
                                                       _PyJIT_REP_PTR, -1);
        _PyJitRef is_type = _PyMethodJit_BeEmitBinop(
            &cbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            ctp, _PyMethodJit_BeConst(&cbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyType_Type));
        int32_t meta_tgt = emit_isinstance_plain_meta_block(
            m, site->py_word, be->frame_phase, next_slot, &cbe, ctp, sub_bid, fallback_bid);
        if (meta_tgt < 0) {
            return -1;
        }
        be_block(&cbe)->term = MJ_TERM_BRANCH;
        be_block(&cbe)->u.branch.cond = is_type;
        be_block(&cbe)->succ[0] = sub_bid;
        be_block(&cbe)->succ[1] = meta_tgt;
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
emit_runtime_set_contains_probe0(const MJInlineSite *site, uint16_t *next_slot,
                                 MJBlockEmit *be, _PyJitRef container,
                                 _PyJitRef item, int container_slot,
                                 int item_slot, int32_t yes_bid,
                                 int32_t no_bid, int32_t err_bid)
{
    MJMethod *m = site->m;
    static_assert(sizeof(setentry) == 16,
                  "Set probe0 assumes 16-byte setentry");
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t miss0_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (fallback_bid < 0 || miss0_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_SetContains;
    fb_blk->u.cases.call_nargs = 2;
    fb_blk->u.cases.ncases = 3;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_SetContains);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, container_slot);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, item_slot);
    fb_blk->succ[0] = yes_bid;
    fb_blk->succ[1] = no_bid;
    fb_blk->succ[2] = err_bid;
    for (int ci = 0; ci < 3; ci++) {
        fb_blk->u.cases.payload_slot[ci] = -1;
        fb_blk->u.cases.second_slot[ci] = -1;
    }

    /* Probe 0 of PySetObject->table for exact PyUnicodeObject with cached hash:
     * entry->key == item -> Found; entry->key == PyValue_NULL -> Absent;
     * collision/dummy/unhashed/non-str -> cold _PySet_Contains fallback. */
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_IsObject,
                                                _PyJIT_REP_BOOL, item);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ko = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, item);
    _PyJitRef ktp = _PyMethodJit_BeLoadFieldCached(be, ko,
                                                   _PyJIT_FIELD_Object_type,
                                                   _PyJIT_REP_PTR, -1);
    _PyJitRef is_str = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        ktp, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyUnicode_Type));
    if (_PyMethodJit_BeEmitGuard(be, is_str, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef hash = _PyMethodJit_BeLoadAtOff(
        be, ko, (int64_t)offsetof(PyASCIIObject, hash), _PyJIT_REP_I64);
    _PyJitRef has_hash = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        hash, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, -1));
    if (_PyMethodJit_BeEmitGuard(be, has_hash, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef so = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, container);
    _PyJitRef mask = _PyMethodJit_BeLoadAtOff(
        be, so, (int64_t)offsetof(PySetObject, mask), _PyJIT_REP_I64);
    _PyJitRef table = _PyMethodJit_BeLoadAtOff(
        be, so, (int64_t)offsetof(PySetObject, table), _PyJIT_REP_PTR);
    _PyJitRef idx = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, hash, mask);
    _PyJitRef eptr = be_ptr_at_indexed_off(be, table, idx, 4, 0);
    _PyJitRef ekey = _PyMethodJit_BeLoadAtOff(
        be, eptr, (int64_t)offsetof(setentry, key), _PyJIT_REP_WORD);
    int16_t ekey_slot = special_alloc_tpl(m, next_slot);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ekey_slot, ekey);
    _PyJitRef hit = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, ekey, item);
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = hit;
    be_block(be)->succ[0] = yes_bid;
    be_block(be)->succ[1] = miss0_bid;

    MJBlockEmit mbe;
    _PyMethodJit_BeInit(&mbe, m, miss0_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef mk = _PyMethodJit_BeLoadTpl(&mbe, (uint16_t)ekey_slot, _PyJIT_REP_WORD);
    _PyJitRef is_empty = _PyMethodJit_BeEmitBinop(
        &mbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        mk, _PyMethodJit_BeConst(&mbe, _PyJIT_REP_WORD, 0));
    be_block(&mbe)->term = MJ_TERM_BRANCH;
    be_block(&mbe)->u.branch.cond = is_empty;
    be_block(&mbe)->succ[0] = no_bid;
    be_block(&mbe)->succ[1] = fallback_bid;
    return m->failed ? -1 : 1;
}

static int
try_inline_frozenset_contains(const MJInlineSite *site, uint16_t *next_slot,
                              MJBlockEmit *be, uint16_t call_op,
                              const _PyJitRef *args,
                              int32_t yes_bid, int32_t no_bid,
                              int32_t err_bid)
{
    MJMethod *m = site->m;
    _PyJitRef container = args[0];
    _PyJitRef item = args[1];
    int item_slot = site_find_src_slot(site, 0);
    int container_slot = site_find_src_slot(site, 1);
    if (item_slot < 0 || container_slot < 0) {
        return 0;
    }
#ifdef _Py_COMPACT_ASCII_OBJECT
    int64_t cword = 0;
    int from_hint = 0, hint_builtin = 0;
    if (resolve_const_or_hint_word(site, be, container, container_slot,
                                   &cword, &from_hint, &hint_builtin)) {
        PyValueBorrow cv = { (uintptr_t)cword };
        PyObject *fs = PyValue_IsObject(cv) ? PyValue_AsKnownObjectBorrow(cv) : NULL;
        uint64_t mask0 = 0, mask1 = 0;
        int all_ascii1 = (fs != NULL && PyFrozenSet_CheckExact(fs) &&
                          PySet_GET_SIZE(fs) > 0);
        if (all_ascii1) {
            Py_ssize_t pos = 0;
            PyValueBorrow elem;
            while (_PySet_NextBorrowed(fs, &pos, &elem)) {
                if (!PyValue_IsObject(elem)) {
                    all_ascii1 = 0;
                    break;
                }
                PyObject *eo = PyValue_AsKnownObjectBorrow(elem);
                if (!PyUnicode_CheckExact(eo) || !PyUnicode_IS_COMPACT_ASCII(eo) ||
                    PyUnicode_GET_LENGTH(eo) != 1) {
                    all_ascii1 = 0;
                    break;
                }
                unsigned char ch = ((const unsigned char *)((const PyASCIIObject *)eo + 1))[0];
                if (ch >= 128) {
                    all_ascii1 = 0;
                    break;
                }
                if (ch < 64) {
                    mask0 |= (UINT64_C(1) << ch);
                }
                else {
                    mask1 |= (UINT64_C(1) << (ch - 64));
                }
            }
        }
        if (all_ascii1 && (mask0 != 0 || mask1 != 0)) {
            int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
            if (fallback_bid < 0) {
                return -1;
            }
            MJBlockEmit fbe;
            _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
            MJBlock *fb_blk = be_block(&fbe);
            fb_blk->term = MJ_TERM_CASES;
            fb_blk->u.cases.call_op = call_op;
            fb_blk->u.cases.call_nargs = 2;
            fb_blk->u.cases.ncases = 3;
            fb_blk->u.cases.drain_after = site_needs_drain(site, call_op);
            fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
            fb_blk->u.cases.call_args[0] = (from_hint || site->ic != NULL)
                ? site_load_slot(site, &fbe, container_slot)
                : _PyMethodJit_BeConst(&fbe, _PyJIT_REP_WORD, cword);
            fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, item_slot);
            fb_blk->succ[0] = yes_bid;
            fb_blk->succ[1] = no_bid;
            fb_blk->succ[2] = err_bid;
            for (int ci = 0; ci < 3; ci++) {
                fb_blk->u.cases.payload_slot[ci] = -1;
                fb_blk->u.cases.second_slot[ci] = -1;
            }

            if (from_hint &&
                emit_baked_hint_guard(be, container, cword, hint_builtin, 1, fallback_bid) < 0) {
                return -1;
            }

            _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_IsObject,
                                                        _PyJIT_REP_BOOL, item);
            if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
                return -1;
            }
            _PyJitRef obj = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                                     _PyJIT_REP_PTR, item);
            _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(be, obj,
                                                          _PyJIT_FIELD_Object_type,
                                                          _PyJIT_REP_PTR, -1);
            _PyJitRef is_str = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                tp, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyUnicode_Type));
            if (_PyMethodJit_BeEmitGuard(be, is_str, fallback_bid) < 0) {
                return -1;
            }
            _PyJitRef len = _PyMethodJit_BeLoadAtOff(
                be, obj, (int64_t)offsetof(PyASCIIObject, length), _PyJIT_REP_I64);
            _PyJitRef len1 = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                len, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
            if (_PyMethodJit_BeEmitGuard(be, len1, no_bid) < 0) {
                return -1;
            }
            _PyJitRef flags = _PyMethodJit_BeLoadU16At(
                be, obj, (int64_t)offsetof(PyASCIIObject, ob_base.ob_flags));
            _PyJitRef masked = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
                flags, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, _PyUnicode_STATE_COMPACT_ASCII_MASK));
            _PyJitRef is_ca = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                masked, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, _PyUnicode_STATE_COMPACT_ASCII_MASK));
            if (_PyMethodJit_BeEmitGuard(be, is_ca, fallback_bid) < 0) {
                return -1;
            }
            _PyJitRef ch = _PyMethodJit_BeLoadU8At(be, obj, (int64_t)sizeof(PyASCIIObject));
            _PyJitRef hit;
            if (mask1 == 0) {
                _PyJitRef lo = _PyMethodJit_BeEmitBinop(
                    be, _PyJIT_OP_arith_LtU, _PyJIT_REP_BOOL,
                    ch, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 64));
                if (_PyMethodJit_BeEmitGuard(be, lo, no_bid) < 0) {
                    return -1;
                }
                hit = be_test_bit_in_mask(
                    be, ch, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)mask0));
            }
            else if (mask0 == 0) {
                _PyJitRef ch_hi = _PyMethodJit_BeEmitBinop(
                    be, _PyJIT_OP_arith_Sub, _PyJIT_REP_I64,
                    ch, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 64));
                _PyJitRef hi = _PyMethodJit_BeEmitBinop(
                    be, _PyJIT_OP_arith_LtU, _PyJIT_REP_BOOL,
                    ch_hi, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 64));
                if (_PyMethodJit_BeEmitGuard(be, hi, no_bid) < 0) {
                    return -1;
                }
                hit = be_test_bit_in_mask(
                    be, ch_hi, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)mask1));
            }
            else {
                /* Branchless 128-bit bitmap lookup for compact ASCII byte 0..127 */
                _PyJitRef is_hi = _PyMethodJit_BeEmitBinop(
                    be, _PyJIT_OP_arith_Shr, _PyJIT_REP_I64,
                    ch, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 6));
                _PyJitRef sel = _PyMethodJit_BeEmitBinop(
                    be, _PyJIT_OP_arith_Sub, _PyJIT_REP_I64,
                    _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), is_hi);
                _PyJitRef diff = _PyMethodJit_BeEmitBinop(
                    be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
                    _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)(mask0 ^ mask1)), sel);
                _PyJitRef mask = _PyMethodJit_BeEmitBinop(
                    be, _PyJIT_OP_arith_Xor, _PyJIT_REP_I64,
                    _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)mask0), diff);
                _PyJitRef shift = _PyMethodJit_BeEmitBinop(
                    be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
                    ch, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 63));
                hit = be_test_bit_in_mask(be, shift, mask);
            }
            be_block(be)->term = MJ_TERM_BRANCH;
            be_block(be)->u.branch.cond = hit;
            be_block(be)->succ[0] = yes_bid;
            be_block(be)->succ[1] = no_bid;
            return m->failed ? -1 : 1;
        }
    }
#endif
    if (call_op == _PyJIT_OP_obj_SetContains) {
        return emit_runtime_set_contains_probe0(
            site, next_slot, be, container, item, container_slot, item_slot,
            yes_bid, no_bid, err_bid);
    }
    return 0;
}

/* Inline Probe-0 lookup and update-existing for exact PyDict_Type (combined
 * DICT_KEYS_UNICODE for exact str keys and DICT_KEYS_GENERAL for inline int51
 * and pointer-hashed object keys, supporting 1-byte and 2-byte dk_indices). */
typedef enum {
    MJ_DICT_OP_GET = 0,
    MJ_DICT_OP_CONTAINS = 1,
    MJ_DICT_OP_STORE = 2,
} MJDictOpKind;

typedef enum {
    MJ_DKEY_UNSUPPORTED = 0,
    MJ_DKEY_DYNAMIC = 1,
    MJ_DKEY_CONST_STR = 2,
    MJ_DKEY_CONST_INT = 3,
    MJ_DKEY_CONST_PTR = 4,
} MJDictKeyKind;

typedef struct {
    const MJInlineSite *site;
    MJDictOpKind op_kind;
    int dict_slot;
    int key_slot;
    int val_slot;
    int32_t hit_bid;
    int16_t hit_pslot;
    int32_t empty_bid;
    int32_t fallback_bid;
    MJFramePhase phase;
} MJDictProbeSpec;

static MJDictKeyKind
dict_probe0_classify_key(const MJBlockEmit *be, _PyJitRef key_ref,
                         PyObject **out_ko, Py_hash_t *out_hash)
{
    *out_ko = NULL;
    *out_hash = -1;
    const _PyJitIR *ir = be_block((MJBlockEmit *)be)->ir;
    if (key_ref >= ir->nins || ir->ins[key_ref].op != _PyJIT_OP_trace_Const ||
        ir->ins[key_ref].rep != _PyJIT_REP_WORD) {
        return MJ_DKEY_DYNAMIC;
    }
    PyValueBorrow kv = { (uintptr_t)ir->ins[key_ref].imm };
    if (PyValue_IsInlineInt(kv)) {
        *out_hash = _PyLong_WordHash(PyValue_InlineInt64(kv));
        return MJ_DKEY_CONST_INT;
    }
    if (!PyValue_IsObject(kv)) {
        return MJ_DKEY_UNSUPPORTED;
    }
    PyObject *ko = PyValue_AsKnownObjectBorrow(kv);
    if (PyUnicode_CheckExact(ko)) {
        *out_ko = ko;
        *out_hash = PyUnstable_Unicode_GET_CACHED_HASH(ko);
        return MJ_DKEY_CONST_STR;
    }
    if (Py_TYPE(ko)->tp_hash == PyObject_GenericHash) {
        *out_ko = ko;
        *out_hash = _Py_HashPointerInline(ko);
        return MJ_DKEY_CONST_PTR;
    }
    return MJ_DKEY_UNSUPPORTED;
}

static int
be_emit_dict_probe0_core(MJBlockEmit *be, const MJDictProbeSpec *spec,
                         _PyJitRef dict_ref, _PyJitRef hash,
                         _PyJitRef key_cmp, _PyJitRef val_ref,
                         int is_general, int wide_idx,
                         int32_t log2_fail_bid, int32_t key_mismatch_bid)
{
    static_assert(sizeof(PyDictUnicodeEntry) == 16,
                  "Dict probe0 assumes 16-byte PyDictUnicodeEntry");
    static_assert(sizeof(PyDictKeyEntry) == 24,
                  "Dict probe0 assumes 24-byte PyDictKeyEntry");
    static_assert(DKIX_EMPTY == -1,
                  "Dict probe0 assumes DKIX_EMPTY == -1");
    int32_t fb = spec->fallback_bid;
    _PyJitRef do_ = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, dict_ref);
    _PyJitRef dtp = _PyMethodJit_BeLoadFieldCached(
        be, do_, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, dtp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyDict_Type),
                     fb) < 0) {
        return -1;
    }
    if (spec->op_kind == MJ_DICT_OP_STORE) {
        _PyJitRef wtag = _PyMethodJit_BeLoadAtOff(
            be, do_, (int64_t)offsetof(PyDictObject, _ma_watcher_tag),
            _PyJIT_REP_I64);
        _PyJitRef watched = be_arith_i64(
            be, _PyJIT_OP_arith_And, wtag,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)DICT_WATCHER_MASK));
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, watched,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), fb) < 0) {
            return -1;
        }
    }
    _PyJitRef ma_values = _PyMethodJit_BeLoadAtOff(
        be, do_, (int64_t)offsetof(PyDictObject, ma_values), _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ma_values,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0), fb) < 0) {
        return -1;
    }
    _PyJitRef keys = _PyMethodJit_BeLoadAtOff(
        be, do_, (int64_t)offsetof(PyDictObject, ma_keys), _PyJIT_REP_PTR);
    _PyJitRef dk_kind = _PyMethodJit_BeLoadU8At(
        be, keys, (int64_t)offsetof(PyDictKeysObject, dk_kind));
    int want_kind = is_general ? DICT_KEYS_GENERAL : DICT_KEYS_UNICODE;
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, dk_kind,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)want_kind),
                     fb) < 0) {
        return -1;
    }
    _PyJitRef log2 = _PyMethodJit_BeLoadU8At(
        be, keys, (int64_t)offsetof(PyDictKeysObject, dk_log2_size));
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, log2,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, wide_idx ? 16 : 8),
                     log2_fail_bid) < 0) {
        return -1;
    }
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef slot = be_pow2_mask_slot(be, log2, hash, &size);
    _PyJitRef ix;
    _PyJitRef idx_bytes;
    if (!wide_idx) {
        _PyJitRef ix_ptr = be_ptr_at_indexed_off(
            be, keys, slot, 0, (int64_t)offsetof(PyDictKeysObject, dk_indices));
        ix = _PyMethodJit_BeLoadU8At(be, ix_ptr, 0);
        idx_bytes = size;
    }
    else {
        _PyJitRef ix_ptr = be_ptr_at_indexed_off(
            be, keys, slot, 1, (int64_t)offsetof(PyDictKeysObject, dk_indices));
        ix = _PyMethodJit_BeLoadU16At(be, ix_ptr, 0);
        idx_bytes = be_arith_i64(
            be, _PyJIT_OP_arith_Shl, size,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    }
    if (spec->empty_bid >= 0) {
        int64_t empty_val = wide_idx ? 0xFFFF : 0xFF;
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, ix,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, empty_val),
                         spec->empty_bid) < 0) {
            return -1;
        }
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, ix,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, wide_idx ? 32768 : 128),
                     fb) < 0) {
        return -1;
    }
    _PyJitRef entry_bytes = is_general
        ? be_arith_i64(be, _PyJIT_OP_arith_Mul, ix,
                       _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)sizeof(PyDictKeyEntry)))
        : be_arith_i64(be, _PyJIT_OP_arith_Shl, ix,
                       _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 4));
    _PyJitRef ep_off = be_arith_i64(be, _PyJIT_OP_arith_Add, idx_bytes, entry_bytes);
    _PyJitRef ep_base = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, keys, ep_off);
    int64_t key_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices) +
        (int64_t)(is_general ? offsetof(PyDictKeyEntry, me_key)
                             : offsetof(PyDictUnicodeEntry, me_key));
    int64_t val_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices) +
        (int64_t)(is_general ? offsetof(PyDictKeyEntry, me_value)
                             : offsetof(PyDictUnicodeEntry, me_value));
    _PyJitRef me_key = _PyMethodJit_BeLoadAtOff(
        be, ep_base, key_disp, is_general ? _PyJIT_REP_WORD : _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, me_key, key_cmp,
                     key_mismatch_bid >= 0 ? key_mismatch_bid : fb) < 0) {
        return -1;
    }
    _PyJitRef me_val = _PyMethodJit_BeLoadAtOff(be, ep_base, val_disp, _PyJIT_REP_WORD);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, me_val,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0), fb) < 0) {
        return -1;
    }
    if (spec->op_kind == MJ_DICT_OP_GET) {
        _PyMethodJit_BeStoreTpl(be, (uint16_t)spec->hit_pslot, me_val);
    }
    else if (spec->op_kind == MJ_DICT_OP_STORE) {
        _PyJitRef nv = _PyMethodJit_BeDup(be, val_ref);
        _PyMethodJit_BeStoreAtOff(be, ep_base, val_disp, nv);
        _PyMethodJit_BeCloseEx(be, me_val, spec->site->ic != NULL);
    }
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = spec->hit_bid;
    return be->m->failed ? -1 : 0;
}

static int
be_emit_dict_str_hash(MJBlockEmit *be, _PyJitRef ko, Py_hash_t const_hash,
                      int32_t fallback_bid, _PyJitRef *out_hash)
{
    if (const_hash != -1) {
        *out_hash = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)const_hash);
        return 0;
    }
    _PyJitRef hash = _PyMethodJit_BeLoadAtOff(
        be, ko, (int64_t)offsetof(PyASCIIObject, hash), _PyJIT_REP_I64);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, hash,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, -1),
                     fallback_bid) < 0) {
        return -1;
    }
    *out_hash = hash;
    return 0;
}

/* Probe-1 fallback for inline int51 keys on combined DICT_KEYS_GENERAL tables
 * (e.g., id(x)-keyed memo dicts where 16B-aligned addresses all collide at
 * slot 0 on probe-0). Sole predecessor is be_emit_dict_probe0_core after
 * verifying PyDict_Type, ma_values == NULL, DICT_KEYS_GENERAL, dk_log2_size,
 * inline int51 key != -1, and 0 <= ix0 < limit with me_key0 != key. */
static int32_t
emit_dict_int_probe1_block(const MJDictProbeSpec *spec, Py_hash_t const_hash,
                           int wide_idx)
{
    if (spec->op_kind == MJ_DICT_OP_STORE) {
        return spec->fallback_bid;
    }
    MJMethod *m = spec->site->m;
    int32_t fb = spec->fallback_bid;
    int32_t bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (bid < 0) {
        return -1;
    }
    MJBlockEmit p1;
    _PyMethodJit_BeInit(&p1, m, bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef d = site_load_slot(spec->site, &p1, spec->dict_slot);
    _PyJitRef k = site_load_slot(spec->site, &p1, spec->key_slot);
    _PyJitRef do_ = _PyMethodJit_BeEmitUnary(&p1, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, d);
    _PyJitRef keys = _PyMethodJit_BeLoadAtOff(
        &p1, do_, (int64_t)offsetof(PyDictObject, ma_keys), _PyJIT_REP_PTR);
    _PyJitRef log2 = _PyMethodJit_BeLoadU8At(
        &p1, keys, (int64_t)offsetof(PyDictKeysObject, dk_log2_size));
    _PyJitRef hash = (const_hash != -1)
        ? _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, (int64_t)const_hash)
        : _PyMethodJit_BeEmitUnary(&p1, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, k);
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef slot0 = be_pow2_mask_slot(&p1, log2, hash, &size);
    _PyJitRef ix0;
    _PyJitRef idx_bytes;
    if (!wide_idx) {
        _PyJitRef ix0_ptr = be_ptr_at_indexed_off(
            &p1, keys, slot0, 0, (int64_t)offsetof(PyDictKeysObject, dk_indices));
        ix0 = _PyMethodJit_BeLoadU8At(&p1, ix0_ptr, 0);
        idx_bytes = size;
    }
    else {
        _PyJitRef ix0_ptr = be_ptr_at_indexed_off(
            &p1, keys, slot0, 1, (int64_t)offsetof(PyDictKeysObject, dk_indices));
        ix0 = _PyMethodJit_BeLoadU16At(&p1, ix0_ptr, 0);
        idx_bytes = be_arith_i64(
            &p1, _PyJIT_OP_arith_Shl, size,
            _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, 1));
    }
    /* Soundness guard: if ep0->me_hash == hash (e.g. 1.0/True/custom __eq__),
     * defer to C lookup instead of advancing past slot 0. */
    _PyJitRef eb0 = be_arith_i64(
        &p1, _PyJIT_OP_arith_Mul, ix0,
        _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, (int64_t)sizeof(PyDictKeyEntry)));
    _PyJitRef ep0_off = be_arith_i64(&p1, _PyJIT_OP_arith_Add, idx_bytes, eb0);
    _PyJitRef ep0 = _PyMethodJit_BeEmitBinop(
        &p1, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, keys, ep0_off);
    int64_t hash_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices) +
                        (int64_t)offsetof(PyDictKeyEntry, me_hash);
    _PyJitRef me_hash0 = _PyMethodJit_BeLoadAtOff(&p1, ep0, hash_disp, _PyJIT_REP_I64);
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, me_hash0, hash, fb) < 0) {
        return -1;
    }

    /* Probe-1: perturb = (size_t)hash >> 5; slot1 = (slot0 * 5 + perturb + 1) & mask.
     * arith.Shr (SAR) matches unsigned shift in bits [0..58]; mask <= 0xFFFF. */
    _PyJitRef perturb = be_arith_i64(
        &p1, _PyJIT_OP_arith_Shr, hash,
        _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, 5));
    _PyJitRef s4 = be_arith_i64(
        &p1, _PyJIT_OP_arith_Shl, slot0,
        _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, 2));
    _PyJitRef s5 = be_arith_i64(&p1, _PyJIT_OP_arith_Add, s4, slot0);
    _PyJitRef s5p = be_arith_i64(&p1, _PyJIT_OP_arith_Add, s5, perturb);
    _PyJitRef one = _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, 1);
    _PyJitRef j1 = be_arith_i64(&p1, _PyJIT_OP_arith_Add, s5p, one);
    _PyJitRef mask = be_arith_i64(&p1, _PyJIT_OP_arith_Sub, size, one);
    _PyJitRef slot1 = be_arith_i64(&p1, _PyJIT_OP_arith_And, j1, mask);
    _PyJitRef ix1;
    if (!wide_idx) {
        _PyJitRef ix1_ptr = be_ptr_at_indexed_off(
            &p1, keys, slot1, 0, (int64_t)offsetof(PyDictKeysObject, dk_indices));
        ix1 = _PyMethodJit_BeLoadU8At(&p1, ix1_ptr, 0);
    }
    else {
        _PyJitRef ix1_ptr = be_ptr_at_indexed_off(
            &p1, keys, slot1, 1, (int64_t)offsetof(PyDictKeysObject, dk_indices));
        ix1 = _PyMethodJit_BeLoadU16At(&p1, ix1_ptr, 0);
    }
    if (spec->empty_bid >= 0) {
        int64_t empty_val = wide_idx ? 0xFFFF : 0xFF;
        if (be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, ix1,
                         _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, empty_val),
                         spec->empty_bid) < 0) {
            return -1;
        }
    }
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_LtU, ix1,
                     _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, wide_idx ? 32768 : 128),
                     fb) < 0) {
        return -1;
    }
    _PyJitRef eb1 = be_arith_i64(
        &p1, _PyJIT_OP_arith_Mul, ix1,
        _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, (int64_t)sizeof(PyDictKeyEntry)));
    _PyJitRef ep1_off = be_arith_i64(&p1, _PyJIT_OP_arith_Add, idx_bytes, eb1);
    _PyJitRef ep1 = _PyMethodJit_BeEmitBinop(
        &p1, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, keys, ep1_off);
    int64_t key_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices) +
                       (int64_t)offsetof(PyDictKeyEntry, me_key);
    int64_t val_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices) +
                       (int64_t)offsetof(PyDictKeyEntry, me_value);
    _PyJitRef me_key1 = _PyMethodJit_BeLoadAtOff(&p1, ep1, key_disp, _PyJIT_REP_WORD);
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Eq, me_key1, k, fb) < 0) {
        return -1;
    }
    _PyJitRef me_val1 = _PyMethodJit_BeLoadAtOff(&p1, ep1, val_disp, _PyJIT_REP_WORD);
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, me_val1,
                     _PyMethodJit_BeConst(&p1, _PyJIT_REP_WORD, 0), fb) < 0) {
        return -1;
    }
    if (spec->op_kind == MJ_DICT_OP_GET) {
        _PyMethodJit_BeStoreTpl(&p1, (uint16_t)spec->hit_pslot, me_val1);
    }
    be_block(&p1)->term = MJ_TERM_JUMP;
    be_block(&p1)->succ[0] = spec->hit_bid;
    return m->failed ? -1 : bid;
}

static int32_t
emit_dict_int_wide_block(const MJDictProbeSpec *spec, Py_hash_t const_hash)
{
    MJMethod *m = spec->site->m;
    int32_t probe1_bid = emit_dict_int_probe1_block(spec, const_hash, 1);
    int32_t bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (probe1_bid < 0 || bid < 0) {
        return -1;
    }
    MJBlockEmit wbe;
    _PyMethodJit_BeInit(&wbe, m, bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef d = site_load_slot(spec->site, &wbe, spec->dict_slot);
    _PyJitRef k = site_load_slot(spec->site, &wbe, spec->key_slot);
    _PyJitRef v = spec->val_slot >= 0
        ? site_load_slot(spec->site, &wbe, spec->val_slot) : _PyJIT_NO_REF;
    _PyJitRef hash = (const_hash != -1)
        ? _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, (int64_t)const_hash)
        : _PyMethodJit_BeEmitUnary(&wbe, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, k);
    if (be_emit_dict_probe0_core(&wbe, spec, d, hash, k, v,
                                 1, 1, spec->fallback_bid, probe1_bid) < 0) {
        return -1;
    }
    return bid;
}

static int
emit_dict_probe0_dispatch(MJBlockEmit *be, const MJDictProbeSpec *spec,
                          _PyJitRef dict_ref, _PyJitRef key_ref,
                          _PyJitRef val_ref, MJDictKeyKind kkind,
                          PyObject *const_ko, Py_hash_t const_hash)
{
    MJMethod *m = spec->site->m;
    if (kkind == MJ_DKEY_CONST_STR) {
        _PyJitRef ko = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                            (int64_t)(uintptr_t)const_ko);
        _PyJitRef hash = _PyJIT_NO_REF;
        if (be_emit_dict_str_hash(be, ko, const_hash, spec->fallback_bid, &hash) < 0) {
            return -1;
        }
        return be_emit_dict_probe0_core(be, spec, dict_ref, hash, ko, val_ref,
                                        0, 0, spec->fallback_bid, -1);
    }
    if (kkind == MJ_DKEY_CONST_INT || kkind == MJ_DKEY_CONST_PTR) {
        int32_t wide_bid = (kkind == MJ_DKEY_CONST_INT)
            ? emit_dict_int_wide_block(spec, const_hash)
            : spec->fallback_bid;
        int32_t p1_bid = (kkind == MJ_DKEY_CONST_INT)
            ? emit_dict_int_probe1_block(spec, const_hash, 0)
            : spec->fallback_bid;
        if (wide_bid < 0 || p1_bid < 0) {
            return -1;
        }
        _PyJitRef hash = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)const_hash);
        return be_emit_dict_probe0_core(be, spec, dict_ref, hash, key_ref, val_ref,
                                        1, 0, wide_bid, p1_bid);
    }

    /* Dynamic key: hot exact-str (UNICODE, 1B idx), out-of-line inline-int51
     * (GENERAL, 1B + 2B idx + probe-1 on collision), and out-of-line
     * pointer-hashed object (GENERAL, 1B idx on GET/CONTAINS). Keeping
     * int_bid/ptr_bid in cold preserves tight hot L1i density for str-keyed
     * dicts while staying 100% inline (0 C calls). */
    int32_t int_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t int_probe1 = emit_dict_int_probe1_block(spec, -1, 0);
    int32_t int_wide = emit_dict_int_wide_block(spec, -1);
    int32_t ptr_bid = (spec->op_kind != MJ_DICT_OP_STORE)
        ? _PyMethodJit_NewBlock(m, -1, 1) : spec->fallback_bid;
    if (int_bid < 0 || int_probe1 < 0 || int_wide < 0 || ptr_bid < 0) {
        return -1;
    }

    /* Hot block: exact str -> DICT_KEYS_UNICODE */
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, key_ref);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, int_bid) < 0) {
        return -1;
    }
    _PyJitRef ko = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, key_ref);
    _PyJitRef ktp = _PyMethodJit_BeLoadFieldCached(
        be, ko, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ktp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyUnicode_Type),
                     ptr_bid) < 0) {
        return -1;
    }
    _PyJitRef shash = _PyJIT_NO_REF;
    if (be_emit_dict_str_hash(be, ko, -1, spec->fallback_bid, &shash) < 0 ||
        be_emit_dict_probe0_core(be, spec, dict_ref, shash, ko, val_ref,
                                 0, 0, spec->fallback_bid, -1) < 0) {
        return -1;
    }

    /* Warm int51 block: inline int != -1 -> DICT_KEYS_GENERAL (1B + 2B idx) */
    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, int_bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef id = site_load_slot(spec->site, &ibe, spec->dict_slot);
    _PyJitRef ik = site_load_slot(spec->site, &ibe, spec->key_slot);
    _PyJitRef iv_val = spec->val_slot >= 0
        ? site_load_slot(spec->site, &ibe, spec->val_slot) : _PyJIT_NO_REF;
    _PyJitRef is_int = _PyMethodJit_BeEmitBinop(
        &ibe, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, ik, ik);
    if (_PyMethodJit_BeEmitGuard(&ibe, is_int, spec->fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ihash = _PyMethodJit_BeEmitUnary(
        &ibe, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, ik);
    if (be_guard_cmp(&ibe, _PyJIT_OP_arith_Ne, ihash,
                     _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, -1),
                     spec->fallback_bid) < 0 ||
        be_emit_dict_probe0_core(&ibe, spec, id, ihash, ik, iv_val,
                                 1, 0, int_wide, int_probe1) < 0) {
        return -1;
    }

    if (spec->op_kind == MJ_DICT_OP_STORE) {
        return m->failed ? -1 : 0;
    }

    /* Cold pointer-hashed object block (types, descriptors, default objects) */
    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, ptr_bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef pd = site_load_slot(spec->site, &pbe, spec->dict_slot);
    _PyJitRef pk = site_load_slot(spec->site, &pbe, spec->key_slot);
    _PyJitRef pko = _PyMethodJit_BeEmitUnary(&pbe, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, pk);
    _PyJitRef pktp = _PyMethodJit_BeLoadFieldCached(
        &pbe, pko, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef phfn = _PyMethodJit_BeLoadAtOff(
        &pbe, pktp, (int64_t)offsetof(PyTypeObject, tp_hash), _PyJIT_REP_PTR);
    if (be_guard_cmp(&pbe, _PyJIT_OP_arith_Eq, phfn,
                     _PyMethodJit_BeConst(&pbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)PyObject_GenericHash),
                     spec->fallback_bid) < 0) {
        return -1;
    }
    /* For 8-byte aligned pointers, _Py_HashPointerInline(p) & ((1<<log2)-1)
     * equals ((intptr_t)p >> 4) & ((1<<log2)-1) for all log2 < 16. */
    _PyJitRef phash = _PyMethodJit_BeEmitBinop(
        &pbe, _PyJIT_OP_arith_Shr, _PyJIT_REP_PTR, pko,
        _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64, 4));
    return be_emit_dict_probe0_core(&pbe, spec, pd, phash, pk, _PyJIT_NO_REF,
                                    1, 0, spec->fallback_bid, -1);
}

static int
try_inline_dict_first_probe(const MJInlineSite *site, MJBlockEmit *be,
                            const _PyJitRef *args,
                            int32_t hit_bid, int16_t hit_pslot,
                            int32_t absent_bid)
{
    MJMethod *m = site->m;
    if (hit_pslot < 0 || be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int dict_slot = site_find_src_slot(site, 0);
    int key_slot = site_find_src_slot(site, 1);
    if (dict_slot < 0 || key_slot < 0) {
        return 0;
    }
    PyObject *const_ko = NULL;
    Py_hash_t const_hash = -1;
    MJDictKeyKind kkind = dict_probe0_classify_key(be, args[1],
                                                   &const_ko, &const_hash);
    if (kkind == MJ_DKEY_UNSUPPORTED) {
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
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_DictFirstProbe;
    fb_blk->u.cases.call_nargs = 2;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_DictFirstProbe);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, dict_slot);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, key_slot);
    fb_blk->succ[0] = hit_bid;
    fb_blk->succ[1] = absent_bid;
    fb_blk->u.cases.payload_slot[0] = hit_pslot;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

    MJDictProbeSpec spec = {
        .site = site,
        .op_kind = MJ_DICT_OP_GET,
        .dict_slot = dict_slot,
        .key_slot = key_slot,
        .val_slot = -1,
        .hit_bid = hit_bid,
        .hit_pslot = hit_pslot,
        .empty_bid = absent_bid,
        .fallback_bid = fallback_bid,
        .phase = be->frame_phase,
    };
    if (emit_dict_probe0_dispatch(be, &spec, args[0], args[1], _PyJIT_NO_REF,
                                  kkind, const_ko, const_hash) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

static int
try_inline_dict_contains(const MJInlineSite *site, MJBlockEmit *be,
                         const _PyJitRef *args,
                         int32_t yes_bid, int32_t no_bid,
                         int32_t err_bid)
{
    MJMethod *m = site->m;
    if (be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int item_slot = site_find_src_slot(site, 0);
    int dict_slot = site_find_src_slot(site, 1);
    if (item_slot < 0 || dict_slot < 0) {
        return 0;
    }
    PyObject *const_ko = NULL;
    Py_hash_t const_hash = -1;
    MJDictKeyKind kkind = dict_probe0_classify_key(be, args[1],
                                                   &const_ko, &const_hash);
    if (kkind == MJ_DKEY_UNSUPPORTED) {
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
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_DictContains;
    fb_blk->u.cases.call_nargs = 2;
    fb_blk->u.cases.ncases = 3;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_DictContains);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, dict_slot);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, item_slot);
    fb_blk->succ[0] = yes_bid;
    fb_blk->succ[1] = no_bid;
    fb_blk->succ[2] = err_bid;
    for (int ci = 0; ci < 3; ci++) {
        fb_blk->u.cases.payload_slot[ci] = -1;
        fb_blk->u.cases.second_slot[ci] = -1;
    }

    MJDictProbeSpec spec = {
        .site = site,
        .op_kind = MJ_DICT_OP_CONTAINS,
        .dict_slot = dict_slot,
        .key_slot = item_slot,
        .val_slot = -1,
        .hit_bid = yes_bid,
        .hit_pslot = -1,
        .empty_bid = no_bid,
        .fallback_bid = fallback_bid,
        .phase = be->frame_phase,
    };
    if (emit_dict_probe0_dispatch(be, &spec, args[0], args[1], _PyJIT_NO_REF,
                                  kkind, const_ko, const_hash) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

static int
try_inline_dict_store(const MJInlineSite *site, MJBlockEmit *be,
                      const _PyJitRef *args,
                      int32_t ok_bid, int32_t err_bid)
{
    MJMethod *m = site->m;
    if (be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int dict_slot = site_find_src_slot(site, 0);
    int key_slot = site_find_src_slot(site, 1);
    int val_slot = site_find_src_slot(site, 2);
    if (dict_slot < 0 || key_slot < 0 || val_slot < 0) {
        return 0;
    }
    PyObject *const_ko = NULL;
    Py_hash_t const_hash = -1;
    MJDictKeyKind kkind = dict_probe0_classify_key(be, args[1],
                                                   &const_ko, &const_hash);
    if (kkind == MJ_DKEY_UNSUPPORTED) {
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
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_DictStore;
    fb_blk->u.cases.call_nargs = 3;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_DictStore);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, dict_slot);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, key_slot);
    fb_blk->u.cases.call_args[2] = site_load_slot(site, &fbe, val_slot);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    for (int ci = 0; ci < 2; ci++) {
        fb_blk->u.cases.payload_slot[ci] = -1;
        fb_blk->u.cases.second_slot[ci] = -1;
    }

    MJDictProbeSpec spec = {
        .site = site,
        .op_kind = MJ_DICT_OP_STORE,
        .dict_slot = dict_slot,
        .key_slot = key_slot,
        .val_slot = val_slot,
        .hit_bid = ok_bid,
        .hit_pslot = -1,
        .empty_bid = -1,
        .fallback_bid = fallback_bid,
        .phase = be->frame_phase,
    };
    if (emit_dict_probe0_dispatch(be, &spec, args[0], args[1], args[2],
                                  kkind, const_ko, const_hash) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

/* Shared inline store of a PyValue into an exact PyListObject when
 * ob_size < allocated; jumps to grow_bid when reallocation is needed.
 * When dup_item is non-zero, dups item AFTER the capacity guard so the
 * fallback path borrows untouched homes. */
static int
be_emit_list_append_store(MJBlockEmit *be, _PyJitRef lo, _PyJitRef item,
                          int dup_item, int32_t grow_bid)
{
    _PyJitRef n = _PyMethodJit_BeLoadAtOff(
        be, lo, (int64_t)offsetof(PyVarObject, ob_size), _PyJIT_REP_I64);
    _PyJitRef alloc = _PyMethodJit_BeLoadAtOff(
        be, lo, (int64_t)offsetof(PyListObject, allocated), _PyJIT_REP_I64);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Lt, n, alloc, grow_bid) < 0) {
        return -1;
    }
    _PyJitRef items = _PyMethodJit_BeLoadFieldCached(
        be, lo, _PyJIT_FIELD_List_items, _PyJIT_REP_PTR, -1);
    _PyJitRef stored = dup_item ? _PyMethodJit_BeDup(be, item) : item;
    _PyJitRef dst = be_ptr_at_indexed_off(be, items, n, 3, 0);
    _PyMethodJit_BeStoreAtOff(be, dst, 0, stored);
    _PyJitRef next_n = be_arith_i64(
        be, _PyJIT_OP_arith_Add, n, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreAtOff(
        be, lo, (int64_t)offsetof(PyVarObject, ob_size), next_n);
    return be->m->failed ? -1 : 0;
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
    if (be_emit_list_append_store(be, lo, item_v, 1, fallback_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(
        be, (uint16_t)ok_pslot,
        _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_None)));
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

static int
try_inline_list_append(const MJInlineSite *site, uint16_t *next_slot,
                       MJBlockEmit *be, const _PyJitRef *args,
                       int32_t ok_bid, int32_t err_bid)
{
    MJMethod *m = site->m;
    if (be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int container_slot = site_find_src_slot(site, 0);
    if (container_slot < 0) {
        return 0;
    }
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    int16_t val_slot = special_alloc_tpl(m, next_slot);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)val_slot, args[1]);

    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_ListAppend;
    fb_blk->u.cases.call_nargs = 2;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_ListAppend);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, container_slot);
    fb_blk->u.cases.call_args[1] = _PyMethodJit_BeLoadTpl(
        &fbe, (uint16_t)val_slot, _PyJIT_REP_WORD);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    for (int ci = 0; ci < 2; ci++) {
        fb_blk->u.cases.payload_slot[ci] = -1;
        fb_blk->u.cases.second_slot[ci] = -1;
    }

    _PyJitRef lo = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
    if (be_emit_list_append_store(be, lo, args[1], 0, fallback_bid) < 0) {
        return -1;
    }
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

/* Inline guard-predicates immediately consumed by _PyTRACE_TPL_CHECK:
 * val.InlineIntKey, obj.StrInBounds, obj.CompactAsciiStr,
 * obj.DictSubscriptSlot, obj.ExactAnyDict, obj.ExactAnySet,
 * call.CalleeBound, and call.CalleeBoundMethod. */
int
_PyMethodJit_TryInlineCheckPredicateAt(MJMethod *m, MJBlockEmit *be,
                                       uint16_t op, const _PyJitRef *args,
                                       int nargs, int32_t miss_bid)
{
    if (miss_bid < 0 || be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    if (nargs == 1 && op == _PyJIT_OP_val_InlineIntKey) {
        _PyJitRef ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, args[0], args[0]);
        if (_PyMethodJit_BeEmitGuard(be, ok, miss_bid) < 0) {
            return -1;
        }
        return m->failed ? -1 : 1;
    }
    if (nargs == 2 && op == _PyJIT_OP_obj_StrInBounds) {
        _PyJitRef so = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
        _PyJitRef idx = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, args[1]);
        _PyJitRef len = _PyMethodJit_BeLoadAtOff(
            be, so, (int64_t)offsetof(PyASCIIObject, length), _PyJIT_REP_I64);
        if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, idx, len, miss_bid) < 0) {
            return -1;
        }
        return m->failed ? -1 : 1;
    }
    int supported =
        (nargs == 1 && (op == _PyJIT_OP_obj_DictSubscriptSlot ||
                        op == _PyJIT_OP_obj_DictAssignSlot ||
                        op == _PyJIT_OP_obj_ExactAnyDict ||
                        op == _PyJIT_OP_obj_ExactAnySet ||
                        (op == _PyJIT_OP_obj_CompactAsciiStr &&
                         mj_has_compact_ascii_layout()))) ||
        (nargs == 2 && (op == _PyJIT_OP_call_CalleeBound ||
                        op == _PyJIT_OP_call_CalleeBoundMethod));
    if (!supported) {
        return 0;
    }
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[0]);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, miss_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (op == _PyJIT_OP_obj_CompactAsciiStr) {
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyUnicode_Type),
                         miss_bid) < 0) {
            return -1;
        }
        if (be_guard_compact_ascii(be, obj, miss_bid) < 0) {
            return -1;
        }
        return m->failed ? -1 : 1;
    }
    if (op == _PyJIT_OP_obj_DictSubscriptSlot ||
        op == _PyJIT_OP_obj_DictAssignSlot) {
        int is_sub = (op == _PyJIT_OP_obj_DictSubscriptSlot);
        int64_t slot_off = is_sub
            ? (int64_t)offsetof(PyMappingMethods, mp_subscript)
            : (int64_t)offsetof(PyMappingMethods, mp_ass_subscript);
        void *want_fn = is_sub
            ? (void *)_PyDict_Subscript
            : (void *)_PyDict_StoreSubscript;
        _PyJitRef am = _PyMethodJit_BeLoadAtOff(
            be, tp, (int64_t)offsetof(PyTypeObject, tp_as_mapping),
            _PyJIT_REP_PTR);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, am,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                         miss_bid) < 0) {
            return -1;
        }
        _PyJitRef slot_fn = _PyMethodJit_BeLoadAtOff(
            be, am, slot_off, _PyJIT_REP_PTR);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, slot_fn,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)want_fn),
                         miss_bid) < 0) {
            return -1;
        }
    }
    else if (op == _PyJIT_OP_call_CalleeBound ||
             op == _PyJIT_OP_call_CalleeBoundMethod) {
        int is_md = (op == _PyJIT_OP_call_CalleeBoundMethod);
        PyTypeObject *want_tp = is_md ? &PyMethodDescr_Type : &PyCFunction_Type;
        int64_t ml_off = is_md
            ? (int64_t)offsetof(PyMethodDescrObject, d_method)
            : (int64_t)offsetof(PyCFunctionObject, m_ml);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)want_tp),
                         miss_bid) < 0) {
            return -1;
        }
        _PyJitRef ml = _PyMethodJit_BeLoadAtOff(be, obj, ml_off, _PyJIT_REP_PTR);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ml, args[1], miss_bid) < 0) {
            return -1;
        }
    }
    else {
        PyTypeObject *t0 = (op == _PyJIT_OP_obj_ExactAnyDict)
            ? &PyDict_Type : &PySet_Type;
        PyTypeObject *t1 = (op == _PyJIT_OP_obj_ExactAnyDict)
            ? &PyFrozenDict_Type : &PyFrozenSet_Type;
        _PyJitRef eq0 = be_cmp_bool(
            be, _PyJIT_OP_arith_Eq, tp,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)t0));
        _PyJitRef eq1 = be_cmp_bool(
            be, _PyJIT_OP_arith_Eq, tp,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)t1));
        _PyJitRef ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, eq0, eq1);
        if (_PyMethodJit_BeEmitGuard(be, ok, miss_bid) < 0) {
            return -1;
        }
    }
    return m->failed ? -1 : 1;
}

int
_PyMethodJit_TryInlineCheckPredicate(MJMethod *m, uint32_t w, MJBlockEmit *be,
                                     uint16_t op, const _PyJitRef *args,
                                     int nargs)
{
    int32_t miss_bid = _PyMethodJit_GetMissBlock(m, w);
    if (miss_bid < 0) {
        return -1;
    }
    return _PyMethodJit_TryInlineCheckPredicateAt(m, be, op, args, nargs, miss_bid);
}

static _PyJitRef
be_emit_ascii_char_word(MJBlockEmit *be, _PyJitRef so, _PyJitRef idx_v)
{
    static_assert(sizeof(PyASCIIObject) == 32,
                  "AsciiChar inline assumes 32-byte PyASCIIObject");
    _PyJitRef idx = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, idx_v);
    _PyJitRef ch_ptr = be_ptr_at_indexed_off(
        be, so, idx, 0, (int64_t)sizeof(PyASCIIObject));
    _PyJitRef ch = _PyMethodJit_BeLoadU8At(be, ch_ptr, 0);
    int64_t stride = (int64_t)sizeof(_Py_SINGLETON(strings).ascii[0]);
    _PyJitRef off = be_arith_i64(
        be, _PyJIT_OP_arith_Mul, ch,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, stride));
    uintptr_t base_tagged = _PyValue_Word(
        _PyValue_FromImmortalNonNumberBorrow(
            (PyObject *)&_Py_SINGLETON(strings).ascii[0]));
    return _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Add, _PyJIT_REP_WORD,
        _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, (int64_t)base_tagged), off);
}

static int
emit_inline_unicode_ascii_char(const MJInlineSite *site, MJBlockEmit *be,
                               const _PyJitRef *args, int16_t res_slot,
                               int32_t cont_bid)
{
    MJMethod *m = site->m;
    int str_slot = site_find_src_slot(site, 0);
    int key_slot = site_find_src_slot(site, 1);
    if (str_slot < 0 || key_slot < 0) {
        return 0;
    }
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef fargs[2] = {
        site_load_slot(site, &fbe, str_slot),
        site_load_slot(site, &fbe, key_slot),
    };
    _PyJitRef fres = _PyMethodJit_BeEmitOp(
        &fbe, _PyJIT_OP_obj_UnicodeAsciiChar, _PyJIT_REP_WORD, 0, 0, fargs, 2);
    _PyMethodJit_BeStoreTpl(&fbe, (uint16_t)res_slot, fres);
    be_block(&fbe)->term = MJ_TERM_JUMP;
    be_block(&fbe)->succ[0] = cont_bid;

    _PyJitRef so = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
    if (be_guard_compact_ascii(be, so, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef res = be_emit_ascii_char_word(be, so, args[1]);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)res_slot, res);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = cont_bid;
    return m->failed ? -1 : 1;
}

static int
extract_const_compact_ascii(const MJBlockEmit *be, _PyJitRef ref,
                            PyObject **out_obj, Py_ssize_t *out_len,
                            uint8_t *out_ch0, Py_hash_t *out_hash)
{
    const _PyJitIR *ir = be_block((MJBlockEmit *)be)->ir;
    if (ref >= ir->nins || ir->ins[ref].op != _PyJIT_OP_trace_Const ||
        ir->ins[ref].rep != _PyJIT_REP_WORD) {
        return 0;
    }
    PyValueBorrow v = { (uintptr_t)ir->ins[ref].imm };
    if (!PyValue_IsObject(v)) {
        return 0;
    }
    PyObject *o = PyValue_AsKnownObjectBorrow(v);
    if (!PyUnicode_CheckExact(o) || !PyUnicode_IS_COMPACT_ASCII(o)) {
        return 0;
    }
    Py_ssize_t len = PyUnicode_GET_LENGTH(o);
    *out_obj = o;
    *out_len = len;
    *out_ch0 = len > 0 ? ((const uint8_t *)((const PyASCIIObject *)o + 1))[0] : 0;
    *out_hash = PyUnstable_Unicode_GET_CACHED_HASH(o);
    return 1;
}

static int
emit_bool_const_block(MJMethod *m, uint32_t w, MJFramePhase phase,
                      int32_t bid, int16_t res_slot, int val, int32_t cont_bid)
{
    MJBlockEmit b;
    _PyMethodJit_BeInit(&b, m, bid, w, phase, NULL);
    _PyMethodJit_BeStoreTpl(
        &b, (uint16_t)res_slot,
        _PyMethodJit_BeConst(&b, _PyJIT_REP_BOOL, val));
    be_block(&b)->term = MJ_TERM_JUMP;
    be_block(&b)->succ[0] = cont_bid;
    return m->failed ? -1 : 0;
}

static int
emit_inline_equal_strings(const MJInlineSite *site, MJBlockEmit *be,
                          const _PyJitRef *args, int is_eq,
                          int16_t res_slot, int32_t cont_bid)
{
    MJMethod *m = site->m;
    int x_slot = site_find_src_slot(site, 0);
    int y_slot = site_find_src_slot(site, 1);
    if (x_slot < 0 || y_slot < 0) {
        return 0;
    }
    int32_t eq_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t ne_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (eq_bid < 0 || ne_bid < 0 || fallback_bid < 0) {
        return -1;
    }
    if (emit_bool_const_block(m, site->py_word, be->frame_phase, eq_bid, res_slot,
                              is_eq ? 1 : 0, cont_bid) < 0 ||
        emit_bool_const_block(m, site->py_word, be->frame_phase, ne_bid, res_slot,
                              is_eq ? 0 : 1, cont_bid) < 0) {
        return -1;
    }

    /* Cold fallback: call _PyRop_EqualStrings for multi-char matching strings */
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef fargs[3] = {
        _PyMethodJit_BeConst(&fbe, _PyJIT_REP_I64,
                             is_eq ? ROP_RELATION_EQ : ROP_RELATION_NE),
        site_load_slot(site, &fbe, x_slot),
        site_load_slot(site, &fbe, y_slot),
    };
    _PyJitRef fres = _PyMethodJit_BeEmitOp(
        &fbe, _PyJIT_OP_obj_EqualStrings, _PyJIT_REP_BOOL, 0, 0, fargs, 3);
    _PyMethodJit_BeStoreTpl(&fbe, (uint16_t)res_slot, fres);
    be_block(&fbe)->term = MJ_TERM_JUMP;
    be_block(&fbe)->succ[0] = cont_bid;

    /* Fast specialized path when one side is a compile-time compact ASCII str */
    PyObject *co = NULL;
    Py_ssize_t clen = 0;
    uint8_t cch0 = 0;
    Py_hash_t chash = -1;
    _PyJitRef dyn_v = _PyJIT_NO_REF;
    if (extract_const_compact_ascii(be, args[2], &co, &clen, &cch0, &chash)) {
        dyn_v = args[1];
    }
    else if (extract_const_compact_ascii(be, args[1], &co, &clen, &cch0, &chash)) {
        dyn_v = args[2];
    }
    if (dyn_v != _PyJIT_NO_REF) {
        _PyJitRef s1 = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, dyn_v);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, s1,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)co),
                         eq_bid) < 0) {
            return -1;
        }
        _PyJitRef len1 = _PyMethodJit_BeLoadAtOff(
            be, s1, (int64_t)offsetof(PyASCIIObject, length), _PyJIT_REP_I64);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, len1,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)clen),
                         ne_bid) < 0) {
            return -1;
        }
        if (clen == 0) {
            be_block(be)->term = MJ_TERM_JUMP;
            be_block(be)->succ[0] = eq_bid;
            return m->failed ? -1 : 1;
        }
        if (be_guard_compact_ascii(be, s1, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef b1 = _PyMethodJit_BeLoadU8At(be, s1, (int64_t)sizeof(PyASCIIObject));
        _PyJitRef b_eq = be_cmp_bool(
            be, _PyJIT_OP_arith_Eq, b1,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)cch0));
        if (clen == 1) {
            be_block(be)->term = MJ_TERM_BRANCH;
            be_block(be)->u.branch.cond = b_eq;
            be_block(be)->succ[0] = eq_bid;
            be_block(be)->succ[1] = ne_bid;
            return m->failed ? -1 : 1;
        }
        if (_PyMethodJit_BeEmitGuard(be, b_eq, ne_bid) < 0) {
            return -1;
        }
        if (chash != -1) {
            _PyJitRef h1 = _PyMethodJit_BeLoadAtOff(
                be, s1, (int64_t)offsetof(PyASCIIObject, hash), _PyJIT_REP_I64);
            if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, h1,
                             _PyMethodJit_BeConst(be, _PyJIT_REP_I64, -1),
                             fallback_bid) < 0) {
                return -1;
            }
            if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, h1,
                             _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)chash),
                             ne_bid) < 0) {
                return -1;
            }
        }
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = fallback_bid;
        return m->failed ? -1 : 1;
    }

    /* Dynamic exact str vs exact str: identity -> length -> empty -> 1st byte
     * -> len==1 -> cached-hash mismatch -> cold _PyRop_EqualStrings. */
    _PyJitRef s1 = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[1]);
    _PyJitRef s2 = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[2]);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, s1, s2, eq_bid) < 0) {
        return -1;
    }
    _PyJitRef len1 = _PyMethodJit_BeLoadAtOff(
        be, s1, (int64_t)offsetof(PyASCIIObject, length), _PyJIT_REP_I64);
    _PyJitRef len2 = _PyMethodJit_BeLoadAtOff(
        be, s2, (int64_t)offsetof(PyASCIIObject, length), _PyJIT_REP_I64);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, len1, len2, ne_bid) < 0) {
        return -1;
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, len1,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), eq_bid) < 0) {
        return -1;
    }
    if (be_guard_both_compact_ascii(be, s1, s2, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef b1 = _PyMethodJit_BeLoadU8At(be, s1, (int64_t)sizeof(PyASCIIObject));
    _PyJitRef b2 = _PyMethodJit_BeLoadU8At(be, s2, (int64_t)sizeof(PyASCIIObject));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, b1, b2, ne_bid) < 0) {
        return -1;
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, len1,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1), eq_bid) < 0) {
        return -1;
    }
    _PyJitRef h1 = _PyMethodJit_BeLoadAtOff(
        be, s1, (int64_t)offsetof(PyASCIIObject, hash), _PyJIT_REP_I64);
    _PyJitRef neg1 = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, h1, neg1, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef h2 = _PyMethodJit_BeLoadAtOff(
        be, s2, (int64_t)offsetof(PyASCIIObject, hash), _PyJIT_REP_I64);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, h2, neg1, fallback_bid) < 0) {
        return -1;
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, h1, h2, ne_bid) < 0) {
        return -1;
    }
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = fallback_bid;
    return m->failed ? -1 : 1;
}

static int
type_name_has_no_meta_data_descr(PyObject *name)
{
    PyObject *meta_attr = _PyType_LookupRef(&PyType_Type, name);
    if (meta_attr == NULL) {
        return 1;
    }
    PyTypeObject *mtp = Py_TYPE(meta_attr);
    int ok = (mtp->tp_descr_get == NULL || mtp->tp_descr_set == NULL);
    Py_DECREF(meta_attr);
    return ok;
}

static int32_t
emit_type_getattr_l1_block(const MJInlineSite *site, MJFramePhase phase,
                           int obj_slot, PyObject *name, int32_t ok_bid,
                           int16_t ok_pslot, int32_t fallback_bid)
{
    MJMethod *m = site->m;
    static_assert(_Py_TYPECACHE_DESCR_NONE == 4 &&
                  _Py_TYPECACHE_DESCR_FUNC == 8 &&
                  _Py_TYPECACHE_DESCR_METHOD == 12 &&
                  _Py_TYPECACHE_DESCR_DATA == 16 &&
                  _Py_TYPECACHE_DESCR_MASK == 0x1Cu,
                  "Type L1 descr_kind range check assumes contiguous DESCR_* bits");
    int32_t type_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t wrap_bid = _PyMethodJit_NewBlock(m, -1, 1);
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
    if (be_guard_cmp(&tbe, _PyJIT_OP_arith_Eq, ttp,
                     _PyMethodJit_BeConst(&tbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyType_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef entry = be_emit_l1_probe(&tbe, to, name, fallback_bid);
    if (entry == _PyJIT_NO_REF) {
        return -1;
    }
    _PyJitRef val = _PyMethodJit_BeLoadAtOff(
        &tbe, entry, (int64_t)offsetof(struct _type_cache_l1_entry, value_bits),
        _PyJIT_REP_WORD);
    if (be_guard_cmp(&tbe, _PyJIT_OP_arith_Ne, val,
                     _PyMethodJit_BeConst(&tbe, _PyJIT_REP_WORD, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    /* Stage borrowed val in ok_pslot for wrap_bid (fallback_bid overwrites it). */
    _PyMethodJit_BeStoreTpl(&tbe, (uint16_t)ok_pslot, val);
    _PyJitRef kind = _PyMethodJit_BeLoadU8At(
        &tbe, entry, (int64_t)offsetof(struct _type_cache_l1_entry, inst_kind));
    _PyJitRef dk = be_arith_i64(
        &tbe, _PyJIT_OP_arith_And, kind,
        _PyMethodJit_BeConst(&tbe, _PyJIT_REP_I64, (int64_t)_Py_TYPECACHE_DESCR_MASK));
    _PyJitRef dk_off = be_arith_i64(
        &tbe, _PyJIT_OP_arith_Sub, dk,
        _PyMethodJit_BeConst(&tbe, _PyJIT_REP_I64, (int64_t)_Py_TYPECACHE_DESCR_NONE));
    if (be_guard_cmp(&tbe, _PyJIT_OP_arith_LtU, dk_off,
                     _PyMethodJit_BeConst(&tbe, _PyJIT_REP_I64,
                                          (int64_t)(_Py_TYPECACHE_DESCR_DATA -
                                                    _Py_TYPECACHE_DESCR_NONE)),
                     wrap_bid) < 0) {
        return -1;
    }
    _PyJitRef res = _PyMethodJit_BeDup(&tbe, val);
    _PyMethodJit_BeStoreTpl(&tbe, (uint16_t)ok_pslot, res);
    be_block(&tbe)->term = MJ_TERM_JUMP;
    be_block(&tbe)->succ[0] = ok_bid;

    /* Secondary check for PyWrapperDescr_Type (e.g., dict.__repr__, list.__repr__). */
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
    if (be_guard_cmp(&wbe, _PyJIT_OP_arith_Eq, wtp,
                     _PyMethodJit_BeConst(&wbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyWrapperDescr_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef wres = _PyMethodJit_BeDup(&wbe, wval);
    _PyMethodJit_BeStoreTpl(&wbe, (uint16_t)ok_pslot, wres);
    be_block(&wbe)->term = MJ_TERM_JUMP;
    be_block(&wbe)->succ[0] = ok_bid;
    return type_bid;
}

static int
try_inline_getattr_l1(const MJInlineSite *site, MJBlockEmit *be,
                      const _PyJitRef *args, const _PyFbHeader *fh,
                      int32_t ok_bid, int16_t ok_pslot,
                      int32_t err_bid, int16_t err_pslot,
                      int16_t err_sslot)
{
    MJMethod *m = site->m;
    static_assert(sizeof(struct _type_cache_l1_entry) * _Py_TYPECACHE_L1_WAYS == 64,
                  "L1 inline probe assumes 64-byte 2-way L1 sets");
    /* Only emit the inline L1 megamorphic probe on sites that actually went
     * megamorphic (FB_MEGA), avoiding hot-code bloat on cold/unwarmed sites. */
    if (ok_pslot < 0 || fh == NULL || fh->kind != FB_ATTR || fh->state != FB_MEGA ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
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

    int32_t non_generic_bid = fallback_bid;
    if (type_name_has_no_meta_data_descr(name)) {
        non_generic_bid = emit_type_getattr_l1_block(
            site, be->frame_phase, obj_slot, name, ok_bid, ok_pslot,
            fallback_bid);
        if (non_generic_bid < 0) {
            return -1;
        }
    }

    /* Fast Way-0 L1 megamorphic probe for INST_INLINE_SLOT | DESCR_NONE */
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
    _PyJitRef getattro = _PyMethodJit_BeLoadAtOff(
        be, tp, (int64_t)offsetof(PyTypeObject, tp_value.getattro), _PyJIT_REP_PTR);
    _PyJitRef is_generic = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, getattro,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)_PyObject_GenericGetAttrValue));
    if (_PyMethodJit_BeEmitGuard(be, is_generic, non_generic_bid) < 0) {
        return -1;
    }
    _PyJitRef entry = be_emit_l1_probe(be, tp, name, fallback_bid);
    if (entry == _PyJIT_NO_REF) {
        return -1;
    }
    _PyJitRef kind = _PyMethodJit_BeLoadU8At(
        be, entry, (int64_t)offsetof(struct _type_cache_l1_entry, inst_kind));
    _PyJitRef is_inline = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, kind,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                             (int64_t)(_Py_TYPECACHE_INST_INLINE_SLOT |
                                       _Py_TYPECACHE_DESCR_NONE)));
    if (_PyMethodJit_BeEmitGuard(be, is_inline, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef bsize = _PyMethodJit_BeLoadU16At(
        be, entry, (int64_t)offsetof(struct _type_cache_l1_entry, inst_basicsize));
    _PyJitRef values = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, obj, bsize);
    _PyJitRef valid = _PyMethodJit_BeLoadU8At(
        be, values, (int64_t)offsetof(PyDictValues, valid));
    _PyJitRef valid_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        valid, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(be, valid_ok, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cap = _PyMethodJit_BeLoadU8At(
        be, values, (int64_t)offsetof(PyDictValues, capacity));
    _PyJitRef ix = _PyMethodJit_BeLoadU8At(
        be, entry, (int64_t)offsetof(struct _type_cache_l1_entry, inst_ix));
    _PyJitRef ix_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_LtU, _PyJIT_REP_BOOL, ix, cap);
    if (_PyMethodJit_BeEmitGuard(be, ix_ok, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef saddr = be_ptr_at_indexed_off(
        be, values, ix, 3, (int64_t)offsetof(PyDictValues, values));
    _PyJitRef val = _PyMethodJit_BeLoadAtOff(be, saddr, 0, _PyJIT_REP_WORD);
    _PyJitRef val_nz = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        val, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
    if (_PyMethodJit_BeEmitGuard(be, val_nz, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef res = _PyMethodJit_BeDup(be, val);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, res);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

/* Inline Way-0 L1 megamorphic probe for GetMethod.Generic (obj.ValueGetmethod):
 * handles DESCR_FUNC / DESCR_METHOD with INST_NO_DICT or valid INST_NOT_IN_KEYS. */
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
    if (ok_pslot < 0 || ok_sslot < 0 || fh == NULL ||
        fh->kind != FB_ATTR || fh->state != FB_MEGA ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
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
    int32_t valid_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t hit_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (fallback_bid < 0 || valid_bid < 0 || hit_bid < 0) {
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
    _PyJitRef getattro = _PyMethodJit_BeLoadAtOff(
        be, tp, (int64_t)offsetof(PyTypeObject, tp_value.getattro), _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, getattro,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)_PyObject_GenericGetAttrValue),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef entry = be_emit_l1_probe(be, tp, name, fallback_bid);
    if (entry == _PyJIT_NO_REF) {
        return -1;
    }
    _PyJitRef kind = _PyMethodJit_BeLoadU8At(
        be, entry, (int64_t)offsetof(struct _type_cache_l1_entry, inst_kind));
    /* (kind & 0x18) == 0x08 iff descr_kind is DESCR_FUNC or DESCR_METHOD. */
    _PyJitRef dk_hi = be_arith_i64(
        be, _PyJIT_OP_arith_And, kind,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0x18));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, dk_hi,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0x08),
                     fallback_bid) < 0) {
        return -1;
    }
    /* (kind & 0x02) != 0 iff inst_kind is INST_NOT_IN_KEYS (2) or INST_NO_DICT (3). */
    _PyJitRef ik_ok = be_arith_i64(
        be, _PyJIT_OP_arith_And, kind,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0x02));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, ik_ok,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    int16_t entry_slot = special_alloc_tpl(m, next_slot);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)entry_slot, entry);
    _PyJitRef is_nodict_bit = be_arith_i64(
        be, _PyJIT_OP_arith_And, kind,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0x01));
    _PyJitRef is_nodict = be_cmp_bool(
        be, _PyJIT_OP_arith_Ne, is_nodict_bit,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = is_nodict;
    be_block(be)->succ[0] = hit_bid;
    be_block(be)->succ[1] = valid_bid;

    /* INST_NOT_IN_KEYS: verify inline values->valid != 0 before returning method. */
    MJBlockEmit vbe;
    _PyMethodJit_BeInit(&vbe, m, valid_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef v_entry = _PyMethodJit_BeLoadTpl(&vbe, (uint16_t)entry_slot, _PyJIT_REP_PTR);
    _PyJitRef v_obj = _PyMethodJit_BeEmitUnary(
        &vbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &vbe, obj_slot));
    _PyJitRef bsize = _PyMethodJit_BeLoadU16At(
        &vbe, v_entry, (int64_t)offsetof(struct _type_cache_l1_entry, inst_basicsize));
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
        &hbe, h_entry, (int64_t)offsetof(struct _type_cache_l1_entry, value_bits),
        _PyJIT_REP_WORD);
    _PyJitRef m_dup = _PyMethodJit_BeDup(&hbe, descr_val);
    _PyJitRef s_dup = _PyMethodJit_BeDup(&hbe, site_load_slot(site, &hbe, obj_slot));
    _PyMethodJit_BeStoreTpl(&hbe, (uint16_t)ok_pslot, m_dup);
    _PyMethodJit_BeStoreTpl(&hbe, (uint16_t)ok_sslot, s_dup);
    be_block(&hbe)->term = MJ_TERM_JUMP;
    be_block(&hbe)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

/* ---- Unified dispatchers shared by method_expand.c and method_inline_vframe.c */

int
_PyMethodJit_TryInlineDirectOp(MJBlockEmit *be, uint16_t op,
                               const _PyJitRef *args, int nargs,
                               _PyJitRef *out_res)
{
    if (!mj_has_compact_ascii_layout()) {
        return 0;
    }
    if (op == _PyJIT_OP_obj_AsciiChar && nargs == 2) {
        _PyJitRef so = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
        *out_res = be_emit_ascii_char_word(be, so, args[1]);
        return be->m->failed ? -1 : 1;
    }
    return 0;
}

/* ---- tstate->freelists inline allocation pops -------------------------- */

#define MJ_LIST_EMBEDDED_CAPACITY 4

static _PyJitRef
be_emit_freelist_pop(MJBlockEmit *be, size_t fl_offset, int32_t slow_bid)
{
    static_assert(offsetof(PyObject, ob_refcnt_full) == 0,
                  "freelist pop expects ob_refcnt_full at offset 0");
    _PyJitRef fls = _PyMethodJit_BeLoadAtOff(
        be, _PyMethodJit_BeThread(be),
        (int64_t)offsetof(PyThreadState, freelists), _PyJIT_REP_PTR);
    int64_t head_off = (int64_t)(fl_offset + offsetof(struct _Py_freelist, freelist));
    int64_t size_off = (int64_t)(fl_offset + offsetof(struct _Py_freelist, size));
    _PyJitRef head = _PyMethodJit_BeLoadAtOff(be, fls, head_off, _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, head,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0), slow_bid) < 0) {
        return _PyJIT_NO_REF;
    }
    _PyJitRef tracer_addr = _PyMethodJit_BeConst(
        be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&_PyRuntime.ref_tracer.tracer_func);
    _PyJitRef tracer = _PyMethodJit_BeLoadAtOff(be, tracer_addr, 0, _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tracer,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0), slow_bid) < 0) {
        return _PyJIT_NO_REF;
    }
    _PyJitRef next = _PyMethodJit_BeLoadAtOff(be, head, 0, _PyJIT_REP_PTR);
    _PyMethodJit_BeStoreAtOff(be, fls, head_off, next);
    _PyJitRef sz = _PyMethodJit_BeLoadAtOff(be, fls, size_off, _PyJIT_REP_I64);
    _PyJitRef sz1 = be_arith_i64(be, _PyJIT_OP_arith_Sub, sz,
                                 _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreAtOff(be, fls, size_off, sz1);
    be_emit_inc_reftotal(be);
    return head;
}

static int
try_inline_alloc_tuple(const MJInlineSite *site, MJBlockEmit *be,
                       const _PyJitRef *args, int32_t ok_bid,
                       int16_t ok_pslot, int32_t err_bid)
{
    (void)err_bid;
    if (!mj_can_inline_freelist_alloc() || ok_pslot < 0) {
        return 0;
    }
    const _PyJitIR *ir = be_block(be)->ir;
    if (args[0] >= ir->nins || ir->ins[args[0]].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    /* Inline only the empty-tuple singleton during expansion; 2- and 3-tuple
     * allocations stay canonical through PEA (mj_sink_non_escaping_tuples)
     * and surviving escaping allocations are lowered post-PEA by
     * _PyMethodJit_LowerInlineTupleOps(). */
    if (ir->ins[args[0]].imm != 0) {
        return 0;
    }
    MJMethod *m = site->m;
    int64_t empty_word = (int64_t)_PyValue_Word(
        PyValue_FromObjectBorrow((PyObject *)&_Py_SINGLETON(tuple_empty)));
    _PyMethodJit_BeStoreTpl(
        be, (uint16_t)ok_pslot,
        _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, empty_word));
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

static int
try_inline_build_list(const MJInlineSite *site, uint16_t *next_slot,
                      MJBlockEmit *be, const _PyJitRef *args,
                      int32_t ok_bid, int16_t ok_pslot, int32_t err_bid)
{
    static_assert(sizeof(PyListObject) % sizeof(PyValue) == 0,
                  "inline embedded list expects PyValue-aligned PyListObject");
    if (!mj_can_inline_freelist_alloc() || ok_pslot < 0 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 8) {
        return 0;
    }
    const _PyJitIR *ir = be_block(be)->ir;
    if (args[1] >= ir->nins || ir->ins[args[1]].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    int64_t n = ir->ins[args[1]].imm;
    if (n < 0 || n > MJ_LIST_EMBEDDED_CAPACITY) {
        return 0;
    }
    MJMethod *m = site->m;
    int16_t items_slot = -1;
    if (n > 0) {
        items_slot = special_alloc_tpl(m, next_slot);
        _PyMethodJit_BeStoreTpl(be, (uint16_t)items_slot, args[0]);
    }
    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (slow_bid < 0) {
        return -1;
    }
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *sb = &m->blocks[slow_bid];
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = _PyJIT_OP_obj_BuildList;
    sb->u.cases.call_nargs = 2;
    sb->u.cases.ncases = 2;
    sb->u.cases.drain_after = 0;
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    sb->u.cases.call_args[0] = n > 0
        ? _PyMethodJit_BeLoadTpl(&sbe, (uint16_t)items_slot, _PyJIT_REP_PTR)
        : _PyMethodJit_BeConst(&sbe, _PyJIT_REP_PTR, 0);
    sb->u.cases.call_args[1] = _PyMethodJit_BeConst(&sbe, _PyJIT_REP_SIZE, n);
    sb->succ[0] = ok_bid;
    sb->succ[1] = err_bid;
    sb->u.cases.payload_slot[0] = ok_pslot;
    sb->u.cases.payload_slot[1] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;

    _PyJitRef emb = be_emit_freelist_pop(
        be, offsetof(struct _Py_freelists, embedded_lists), slow_bid);
    if (emb == _PyJIT_NO_REF) {
        return -1;
    }
    int64_t rc_full = (int64_t)1 |
                      ((int64_t)(_Py_OBJ_HAVE_GC | _Py_OBJ_LIST_EMBEDDED) << 48);
    _PyMethodJit_BeStoreAtOff(
        be, emb, (int64_t)offsetof(PyObject, ob_refcnt_full),
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, rc_full));
    _PyMethodJit_BeStoreAtOff(
        be, emb, (int64_t)offsetof(PyVarObject, ob_size),
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, n));
    _PyJitRef inline_items = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, emb,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)sizeof(PyListObject)));
    _PyMethodJit_BeStoreAtOff(
        be, emb, (int64_t)offsetof(PyListObject, ob_item), inline_items);
    _PyMethodJit_BeStoreAtOff(
        be, emb, (int64_t)offsetof(PyListObject, allocated),
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, MJ_LIST_EMBEDDED_CAPACITY));
    for (int64_t k = 0; k < n; k++) {
        int64_t src_off = k * (int64_t)sizeof(PyValue);
        int64_t dst_off = (int64_t)sizeof(PyListObject) + src_off;
        _PyJitRef v = _PyMethodJit_BeLoadAtOff(be, args[0], src_off, _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreAtOff(be, emb, dst_off, v);
    }
    be_emit_gc_track_fresh(be, emb);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, emb);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

/* ---- Post-PEA inline lowering for escaping 2/3-tuple alloc & track ----- */

static void
mark_term_live_refs(const MJBlock *b, uint32_t limit, uint8_t *live)
{
    #define MARK_R(r) do { if ((r) < limit) { live[(r)] = 1; } } while (0)
    switch (b->term) {
        case MJ_TERM_BRANCH:
            MARK_R(b->u.branch.cond);
            break;
        case MJ_TERM_CASES:
            for (int i = 0; i < b->u.cases.call_nargs; i++) {
                MARK_R(b->u.cases.call_args[i]);
            }
            if (b->u.cases.call_out_slot != _PyJIT_NO_REF) {
                MARK_R(b->u.cases.call_out_slot);
            }
            break;
        case MJ_TERM_TAKE_ARGS:
            MARK_R(b->u.take_args.child);
            MARK_R(b->u.take_args.dst_off);
            MARK_R(b->u.take_args.first);
            MARK_R(b->u.take_args.count);
            break;
        case MJ_TERM_ALLOC_INIT:
            MARK_R(b->u.alloc_init.cls);
            break;
        case MJ_TERM_GEN_SUSPEND:
            MARK_R(b->u.gen_suspend.value);
            break;
        case MJ_TERM_GEN_RETURN:
            MARK_R(b->u.gen_return.value);
            break;
        case MJ_TERM_EXIT_DISPATCH:
            MARK_R(b->u.dispatch.frame);
            if (b->u.dispatch.pc != _PyJIT_NO_REF) {
                MARK_R(b->u.dispatch.pc);
            }
            break;
        default:
            break;
    }
    #undef MARK_R
}

static void
remap_term_live_refs(MJBlock *b, const _PyJitRef *map, uint32_t old_nins)
{
    #define REMAP_R(r) do { if ((r) < old_nins) { (r) = map[(r)]; } } while (0)
    switch (b->term) {
        case MJ_TERM_BRANCH:
            REMAP_R(b->u.branch.cond);
            break;
        case MJ_TERM_CASES:
            for (int i = 0; i < b->u.cases.call_nargs; i++) {
                REMAP_R(b->u.cases.call_args[i]);
            }
            if (b->u.cases.call_out_slot != _PyJIT_NO_REF) {
                REMAP_R(b->u.cases.call_out_slot);
            }
            break;
        case MJ_TERM_TAKE_ARGS:
            REMAP_R(b->u.take_args.child);
            REMAP_R(b->u.take_args.dst_off);
            REMAP_R(b->u.take_args.first);
            REMAP_R(b->u.take_args.count);
            break;
        case MJ_TERM_ALLOC_INIT:
            REMAP_R(b->u.alloc_init.cls);
            break;
        case MJ_TERM_GEN_SUSPEND:
            REMAP_R(b->u.gen_suspend.value);
            break;
        case MJ_TERM_GEN_RETURN:
            REMAP_R(b->u.gen_return.value);
            break;
        case MJ_TERM_EXIT_DISPATCH:
            REMAP_R(b->u.dispatch.frame);
            if (b->u.dispatch.pc != _PyJIT_NO_REF) {
                REMAP_R(b->u.dispatch.pc);
            }
            break;
        default:
            break;
    }
    #undef REMAP_R
}

static int
lower_post_pea_alloc_tuple(MJMethod *m, uint32_t bi)
{
    MJBlock *b = &m->blocks[bi];
    if (b->is_cold || b->term != MJ_TERM_CASES ||
        b->u.cases.call_op != _PyJIT_OP_obj_AllocTuple ||
        b->u.cases.ncases != 2 || b->u.cases.call_nargs != 1 ||
        b->u.cases.drain_after || b->u.cases.payload_slot[0] < 0 ||
        b->nguards >= MJ_MAX_BLOCK_GUARDS - 8 ||
        b->ir->nins >= _PyJIT_MAX_INS - 32) {
        return 0;
    }
    _PyJitRef nref = b->u.cases.call_args[0];
    if (nref >= b->ir->nins || b->ir->ins[nref].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    int64_t n = b->ir->ins[nref].imm;
    if (n != 2 && n != 3) {
        return 0;
    }
    int32_t ok_bid = b->succ[0];
    int32_t err_bid = b->succ[1];
    int16_t ok_pslot = b->u.cases.payload_slot[0];
    int32_t py_word = b->py_word;

    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (slow_bid < 0) {
        return -1;
    }
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_bid, py_word >= 0 ? (uint32_t)py_word : 0,
                        MJ_FRAME_LIVE, NULL);
    MJBlock *sb = &m->blocks[slow_bid];
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = _PyJIT_OP_obj_AllocTuple;
    sb->u.cases.call_nargs = 1;
    sb->u.cases.ncases = 2;
    sb->u.cases.drain_after = 0;
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    sb->u.cases.call_args[0] = _PyMethodJit_BeConst(&sbe, _PyJIT_REP_SIZE, n);
    sb->succ[0] = ok_bid;
    sb->succ[1] = err_bid;
    sb->u.cases.payload_slot[0] = ok_pslot;
    sb->u.cases.payload_slot[1] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, (int32_t)bi, py_word >= 0 ? (uint32_t)py_word : 0,
                        MJ_FRAME_LIVE, NULL);
    const _PyJitIR *bir = m->blocks[bi].ir;
    for (uint32_t k = 0; k < bir->nins; k++) {
        if (bir->ins[k].op == _PyJIT_OP_trace_Thread) {
            be.thread = (_PyJitRef)k;
            break;
        }
    }
    size_t fl_off = offsetof(struct _Py_freelists, tuples) +
                    (size_t)(n - 1) * sizeof(struct _Py_freelist);
    _PyJitRef tup = be_emit_freelist_pop(&be, fl_off, slow_bid);
    if (tup == _PyJIT_NO_REF) {
        return -1;
    }
    int64_t rc_full = (int64_t)1 | ((int64_t)_Py_OBJ_HAVE_GC << 48);
    _PyMethodJit_BeStoreAtOff(
        &be, tup, (int64_t)offsetof(PyObject, ob_refcnt_full),
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, rc_full));
    _PyMethodJit_BeStoreAtOff(
        &be, tup, (int64_t)offsetof(PyTupleObject, ob_hash),
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, -1));
    _PyMethodJit_BeStoreTpl(&be, (uint16_t)ok_pslot, tup);
    MJBlock *nb = &m->blocks[bi];
    nb->term = MJ_TERM_JUMP;
    nb->succ[0] = ok_bid;
    nb->succ[1] = -1;
    return m->failed ? -1 : 1;
}

static int
lower_post_pea_tuple_track(MJMethod *m, uint32_t bi)
{
    MJBlock *b = &m->blocks[bi];
    if (b->is_cold || b->nguards >= MJ_MAX_BLOCK_GUARDS - 8) {
        return 0;
    }
    _PyJitIR *ir = b->ir;
    uint32_t old_nins = ir->nins;
    int32_t k_track = -1;
    for (uint32_t k = 0; k < old_nins; k++) {
        if (ir->ins[k].op == _PyJIT_OP_obj_TupleTrack && ir->ins[k].nargs == 1 &&
            ir->ins[k].snap == _PyJIT_NO_SNAP) {
            k_track = (int32_t)k;
            break;
        }
    }
    if (k_track < 0) {
        return 0;
    }
    _PyJitRef tv = _PyJitIR_Operands(ir, &ir->ins[k_track])[0];
    if (tv >= (uint32_t)k_track) {
        return 0;
    }
    /* Match 2- and 3-tuples whose items were initialized in this block. */
    _PyJitRef item_ref[3] = {_PyJIT_NO_REF, _PyJIT_NO_REF, _PyJIT_NO_REF};
    uint32_t seen_mask = 0;
    for (uint32_t k = 0; k < (uint32_t)k_track; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->op == _PyJIT_OP_obj_InitField &&
            ins->field == _PyJIT_FIELD_Tuple_items && ins->nargs == 2) {
            const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
            if (a[0] == tv) {
                if (ins->imm < 0 || ins->imm >= 3 ||
                    a[1] >= (uint32_t)k_track ||
                    ir->ins[a[1]].rep != _PyJIT_REP_WORD) {
                    return 0;
                }
                seen_mask |= (1u << (uint32_t)ins->imm);
                item_ref[ins->imm] = a[1];
            }
        }
    }
    int n = (seen_mask == 0x3u) ? 2 : (seen_mask == 0x7u) ? 3 : 0;
    if (n == 0) {
        return 0;
    }
    if ((uint32_t)k_track + 32 >= _PyJIT_MAX_INS) {
        return 0;
    }

    uint8_t live_stack[256];
    _PyJitRef map_stack[256];
    int16_t spill_stack[256];
    uint8_t *live = old_nins <= 256 ? live_stack
        : _PyJitZone_Alloc(&m->zone, old_nins);
    _PyJitRef *map = old_nins <= 256 ? map_stack
        : _PyJitZone_Alloc(&m->zone, old_nins * sizeof(_PyJitRef));
    int16_t *spill_slot = old_nins <= 256 ? spill_stack
        : _PyJitZone_Alloc(&m->zone, old_nins * sizeof(int16_t));
    if (live == NULL || map == NULL || spill_slot == NULL) {
        return -1;
    }
    memset(live, 0, old_nins);
    for (uint32_t k = (uint32_t)k_track + 1; k < old_nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (a[i] < (uint32_t)k_track) {
                live[a[i]] = 1;
            }
        }
        if (ins->keeper != _PyJIT_NO_REF && ins->keeper < (uint32_t)k_track) {
            live[ins->keeper] = 1;
        }
    }
    mark_term_live_refs(b, (uint32_t)k_track, live);

    uint32_t nspills = 0;
    for (uint32_t r = 0; r < (uint32_t)k_track; r++) {
        spill_slot[r] = -1;
        if (!live[r] || _PyJitOp_IsBlockPrelude(ir->ins[r].op)) {
            continue;
        }
        uint8_t rep = ir->ins[r].rep;
        if (rep == _PyJIT_REP_F64 || rep == _PyJIT_REP_NONE ||
            rep == _PyJIT_REP_ANY) {
            return 0;
        }
        nspills++;
    }
    if (m->max_tpl_slots + nspills + 1 > 64 ||
        (uint32_t)k_track + nspills + 24 >= _PyJIT_MAX_INS) {
        return 0;
    }

    int32_t py_word = b->py_word;
    int32_t cont_bid = _PyMethodJit_NewBlock(m, py_word, 0);
    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (cont_bid < 0 || slow_bid < 0) {
        return -1;
    }
    /* Re-fetch after _PyMethodJit_NewBlock (may realloc m->blocks). */
    b = &m->blocks[bi];
    ir = b->ir;
    MJBlock *cont = &m->blocks[cont_bid];
    cont->no_ext_entry = 1;

    uint16_t tv_slot = (uint16_t)(m->max_tpl_slots++);
    for (uint32_t r = 0; r < (uint32_t)k_track; r++) {
        if (!live[r] || _PyJitOp_IsBlockPrelude(ir->ins[r].op)) {
            continue;
        }
        spill_slot[r] = (int16_t)(m->max_tpl_slots++);
    }

    /* Populate cont_bid with rematerialized/reloaded live refs + suffix IR. */
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, cont_bid, py_word >= 0 ? (uint32_t)py_word : 0,
                        MJ_FRAME_LIVE, NULL);
    for (uint32_t k = 0; k < old_nins; k++) {
        map[k] = _PyJIT_NO_REF;
    }
    for (uint32_t r = 0; r < (uint32_t)k_track; r++) {
        if (!live[r]) {
            continue;
        }
        const _PyJitIns *ri = &ir->ins[r];
        if (_PyJitOp_IsBlockPrelude(ri->op)) {
            map[r] = _PyJitIR_Emit(cont->ir, ri, NULL);
            if (map[r] == _PyJIT_NO_REF) {
                m->failed = 1;
                return -1;
            }
        }
        else {
            map[r] = _PyMethodJit_BeLoadTpl(&cbe, (uint16_t)spill_slot[r], ri->rep);
        }
    }
    for (uint32_t k = (uint32_t)k_track + 1; k < old_nins; k++) {
        _PyJitIns ci = ir->ins[k];
        const _PyJitRef *sa = _PyJitIR_Operands(ir, &ir->ins[k]);
        _PyJitRef na[_PyJIT_MAX_ARGS];
        for (int i = 0; i < ci.nargs; i++) {
            na[i] = sa[i] < old_nins ? map[sa[i]] : sa[i];
        }
        if (ci.keeper != _PyJIT_NO_REF && ci.keeper < old_nins) {
            ci.keeper = map[ci.keeper];
        }
        if (ci.snap != _PyJIT_NO_SNAP) {
            int ng = _PyMethodJit_AddGuard(m, cont, b->guard_targets[ci.snap]);
            if (ng < 0) {
                return -1;
            }
            ci.snap = (uint16_t)ng;
        }
        _PyJitRef nr = _PyJitIR_Emit(cont->ir, &ci, ci.nargs ? na : NULL);
        if (nr == _PyJIT_NO_REF) {
            m->failed = 1;
            return -1;
        }
        map[k] = nr;
    }
    cont->term = b->term;
    cont->u = b->u;
    for (int i = 0; i < MJ_MAX_CASES; i++) {
        cont->succ[i] = b->succ[i];
    }
    remap_term_live_refs(cont, map, old_nins);

    /* Build cold slow_bid: call obj.TupleTrack and jump to cont_bid. */
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_bid, py_word >= 0 ? (uint32_t)py_word : 0,
                        MJ_FRAME_LIVE, NULL);
    _PyJitRef stv = _PyMethodJit_BeLoadTpl(&sbe, tv_slot, _PyJIT_REP_PTR);
    _PyJitRef sargs[1] = {stv};
    (void)_PyMethodJit_BeEmitOp(&sbe, _PyJIT_OP_obj_TupleTrack,
                                _PyJIT_REP_NONE, 0, 0, sargs, 1);
    m->blocks[slow_bid].term = MJ_TERM_JUMP;
    m->blocks[slow_bid].succ[0] = cont_bid;

    /* Compact prefix guards on b, truncate b->ir at k_track (leaving
     * ir->noperands untouched so prefix operand slices stay valid). */
    int32_t old_guards[MJ_MAX_BLOCK_GUARDS];
    uint16_t old_nguards = b->nguards;
    if (old_nguards > 0) {
        memcpy(old_guards, b->guard_targets, (size_t)old_nguards * sizeof(int32_t));
    }
    uint16_t new_nguards = 0;
    for (uint32_t k = 0; k < (uint32_t)k_track; k++) {
        if (ir->ins[k].snap != _PyJIT_NO_SNAP) {
            int32_t tgt = old_guards[ir->ins[k].snap];
            b->guard_targets[new_nguards] = tgt;
            ir->ins[k].snap = new_nguards++;
        }
    }
    b->nguards = new_nguards;
    ir->nsnaps = new_nguards;
    ir->nins = (uint32_t)k_track;
    if (b->nclose_ips > 0) {
        uint16_t ncont_close = 0;
        for (uint16_t ci = 0; ci < b->nclose_ips; ci++) {
            uint16_t idx = b->close_ips[ci].ins_idx;
            if (idx > (uint16_t)k_track && idx < old_nins &&
                map[idx] != _PyJIT_NO_REF) {
                ncont_close++;
            }
        }
        if (ncont_close > 0) {
            MJCloseIp *cc = _PyJitZone_Alloc(&m->zone,
                                             (size_t)ncont_close * sizeof(MJCloseIp));
            if (cc == NULL) {
                m->failed = 1;
                return -1;
            }
            cont->close_ips = cc;
            cont->close_ips_cap = ncont_close;
            cont->nclose_ips = 0;
        }
        uint16_t kept = 0;
        for (uint16_t ci = 0; ci < b->nclose_ips; ci++) {
            uint16_t idx = b->close_ips[ci].ins_idx;
            if (idx < (uint16_t)k_track) {
                b->close_ips[kept++] = b->close_ips[ci];
            }
            else if (idx > (uint16_t)k_track && idx < old_nins &&
                     map[idx] != _PyJIT_NO_REF) {
                cont->close_ips[cont->nclose_ips++] = (MJCloseIp){
                    .ins_idx = (uint16_t)map[idx],
                    .py_word = b->close_ips[ci].py_word,
                };
            }
        }
        b->nclose_ips = kept;
    }

    /* Emit live spills, tv_slot spill, inline all-non-object checks, and
     * _Py_OBJ_NO_COUNTED_REFS store on the fast path of b. */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, (int32_t)bi, py_word >= 0 ? (uint32_t)py_word : 0,
                        MJ_FRAME_LIVE, NULL);
    for (uint32_t r = 0; r < (uint32_t)k_track; r++) {
        if (spill_slot[r] >= 0) {
            _PyMethodJit_BeStoreTpl(&be, (uint16_t)spill_slot[r], (_PyJitRef)r);
        }
    }
    _PyMethodJit_BeStoreTpl(&be, tv_slot, tv);
    _PyJitRef bfalse = _PyMethodJit_BeConst(&be, _PyJIT_REP_BOOL, 0);
    for (int k = 0; k < n; k++) {
        _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, item_ref[k]);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, is_obj, bfalse, slow_bid) < 0) {
            return -1;
        }
    }
    _PyJitRef flags_val = _PyMethodJit_BeConst(
        &be, _PyJIT_REP_I64, (int64_t)(_Py_OBJ_HAVE_GC | _Py_OBJ_NO_COUNTED_REFS));
    _PyJitRef sa[2] = {tv, flags_val};
    (void)_PyMethodJit_BeEmitOp(
        &be, _PyJIT_OP_mem_Store16, _PyJIT_REP_NONE, 0,
        (int64_t)offsetof(PyObject, ob_flags), sa, 2);
    MJBlock *nb = &m->blocks[bi];
    nb->term = MJ_TERM_JUMP;
    nb->succ[0] = cont_bid;
    nb->succ[1] = -1;
    return m->failed ? -1 : 1;
}

int
_PyMethodJit_LowerInlineTupleOps(MJMethod *m)
{
    if (!mj_can_inline_freelist_alloc() || m->nblocks == 0) {
        return 0;
    }
    int changed = 0;
    uint32_t limit = m->nblocks * 4 + 64;
    for (uint32_t bi = 0; bi < m->nblocks && bi < limit; bi++) {
        int r1 = lower_post_pea_alloc_tuple(m, bi);
        if (r1 < 0) {
            return -1;
        }
        if (r1 > 0) {
            changed = 1;
        }
        int r2 = lower_post_pea_tuple_track(m, bi);
        if (r2 < 0) {
            return -1;
        }
        if (r2 > 0) {
            changed = 1;
        }
    }
    return changed;
}

int
_PyMethodJit_CanInlineSplitStrOp(const MJInlineSite *site,
                                 const MJBlockEmit *be, uint16_t op,
                                 const _PyJitRef *args, int nargs,
                                 uint8_t *out_res_rep)
{
    if (be_block((MJBlockEmit *)be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    if (!mj_has_compact_ascii_layout()) {
        return 0;
    }
    if (op == _PyJIT_OP_obj_UnicodeAsciiChar && nargs == 2) {
        if (site_find_src_slot(site, 0) < 0 || site_find_src_slot(site, 1) < 0) {
            return 0;
        }
        *out_res_rep = _PyJIT_REP_WORD;
        return 1;
    }
    if (op == _PyJIT_OP_obj_EqualStrings && nargs == 3) {
        const _PyJitIR *ir = be_block((MJBlockEmit *)be)->ir;
        if (args[0] >= ir->nins || ir->ins[args[0]].op != _PyJIT_OP_trace_Const) {
            return 0;
        }
        int64_t rel = ir->ins[args[0]].imm;
        if (rel != ROP_RELATION_EQ && rel != ROP_RELATION_NE) {
            return 0;
        }
        if (site_find_src_slot(site, 0) < 0 || site_find_src_slot(site, 1) < 0) {
            return 0;
        }
        *out_res_rep = _PyJIT_REP_BOOL;
        return 1;
    }
    return 0;
}

int
_PyMethodJit_EmitInlineSplitStrOp(const MJInlineSite *site, uint16_t *next_slot,
                                  MJBlockEmit *be, uint16_t op,
                                  const _PyJitRef *args, int nargs,
                                  int16_t res_slot, int32_t cont_bid)
{
    (void)next_slot;
    if (op == _PyJIT_OP_obj_UnicodeAsciiChar && nargs == 2) {
        return emit_inline_unicode_ascii_char(site, be, args, res_slot, cont_bid);
    }
    if (op == _PyJIT_OP_obj_EqualStrings && nargs == 3) {
        const _PyJitIR *ir = be_block(be)->ir;
        int is_eq = (ir->ins[args[0]].imm == ROP_RELATION_EQ);
        return emit_inline_equal_strings(site, be, args, is_eq, res_slot, cont_bid);
    }
    return 0;
}

int
_PyMethodJit_TryInlineCasesOp(const MJInlineSite *site, uint16_t *next_slot,
                              MJBlockEmit *be, uint16_t call_op,
                              const _PyJitRef *args, int nargs, int ncases,
                              const _PyFbHeader *fh, const int32_t *succ,
                              const int16_t *pslot, const int16_t *sslot)
{
    if (call_op == _PyJIT_OP_obj_AllocTuple && ncases == 2 && nargs == 1) {
        return try_inline_alloc_tuple(site, be, args, succ[0], pslot[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_obj_BuildList && ncases == 2 && nargs == 2) {
        return try_inline_build_list(site, next_slot, be, args,
                                     succ[0], pslot[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_call_Bound2 && ncases == 2 && nargs == 3) {
        return try_inline_isinstance(site, next_slot, be, args, fh,
                                     succ[0], pslot[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_call_BoundMethod2 && ncases == 2 && nargs == 3) {
        return try_inline_list_append_method(site, be, args, fh,
                                             succ[0], pslot[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_obj_ListAppend && ncases == 2 && nargs == 2) {
        return try_inline_list_append(site, next_slot, be, args,
                                      succ[0], succ[1]);
    }
    if ((call_op == _PyJIT_OP_obj_SetContains ||
         call_op == _PyJIT_OP_obj_ValueContains) &&
        ncases == 3 && nargs == 2) {
        return try_inline_frozenset_contains(site, next_slot, be, call_op, args,
                                             succ[0], succ[1], succ[2]);
    }
    if (call_op == _PyJIT_OP_obj_DictFirstProbe && ncases == 2 && nargs == 2) {
        return try_inline_dict_first_probe(site, be, args,
                                           succ[0], pslot[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_obj_DictContains && ncases == 3 && nargs == 2) {
        return try_inline_dict_contains(site, be, args,
                                        succ[0], succ[1], succ[2]);
    }
    if (call_op == _PyJIT_OP_obj_DictStore && ncases == 2 && nargs == 3) {
        return try_inline_dict_store(site, be, args, succ[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_obj_ValueGetattr && ncases == 2 && nargs == 2) {
        return try_inline_getattr_l1(site, be, args, fh, succ[0], pslot[0],
                                     succ[1], pslot[1], sslot[1]);
    }
    if (call_op == _PyJIT_OP_obj_ValueGetmethod && ncases == 2 && nargs == 3) {
        return try_inline_getmethod_l1(site, next_slot, be, args, fh,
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
            return expand_unpack_seq(m, w, 0);
        case MJ_SPECIAL_UNPACK_LIST:
            return expand_unpack_seq(m, w, 1);
        case MJ_SPECIAL_UNPACK_GENERIC: {
            int32_t due_bid = _PyMethodJit_GetInterpretBlock(m, w);
            if (due_bid < 0) {
                return -1;
            }
            return expand_unpack_generic(m, w, m->winfo[w].entry_block, 0, due_bid);
        }
        case MJ_SPECIAL_BINARY_GENERIC: {
            int32_t due_bid = _PyMethodJit_GetInterpretBlock(m, w);
            if (due_bid < 0) {
                return -1;
            }
            return expand_binary_generic(m, w, 0, m->winfo[w].entry_block, 0, due_bid);
        }
        case MJ_SPECIAL_ADD_GENERIC: {
            int32_t due_bid = _PyMethodJit_GetInterpretBlock(m, w);
            if (due_bid < 0) {
                return -1;
            }
            return expand_binary_generic(m, w, 1, m->winfo[w].entry_block, 0, due_bid);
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

#endif  /* _PY_JIT_SUPPORTED */
