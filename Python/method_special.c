/* Hand-lowered MJSpecialHandler arms for the method JIT
 * (Python/method_special.c): Jump.Warm, Start.Frame, Resume.Poll,
 * Call.PolyExact, Unpack.{Tuple,List,Generic}, Binary.Generic, Add.Generic,
 * and GetAttr.PointerSlot. */

#include "Python.h"
#include "pycore_backoff.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_feedback.h"
#include "pycore_frame.h"
#include "pycore_genobject.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_jit_ir.h"
#include "pycore_object.h"
#include "pycore_rop_metadata.h"
#include "pycore_trace.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "method_expand_internal.h"

/* ---- Special fast lowerings: Jump.Warm and Start.Frame ----------------- */

static int
expand_jump_warm(MJMethod *m, uint32_t w)
{
    int32_t bid = m->winfo[w].entry_block;
    int tgt = _PyMethodJit_StaticTarget(m->words, w);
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
    int tgt = _PyMethodJit_StaticTarget(m->words, w);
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
        _PyJitRef a_dist[2] = {frame, zero};
        _PyJitIns ins_dist = {
            .op = _PyJIT_OP_obj_InitField, .rep = _PyJIT_REP_NONE, .nargs = 2,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
            .field = _PyJIT_FIELD_Frame_disturbed, .imm = -1,
        };
        (void)_PyMethodJit_BeEmit(&be, &ins_dist, a_dist);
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
