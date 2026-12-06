/* Hand-lowered MJSpecialHandler arms for the method JIT
 * (Python/method_special.c): Jump.Warm, Start.Frame, Resume.Poll,
 * Call.PolyExact, Unpack.Tuple, and Unpack.List. */

#include "Python.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_jit_ir.h"
#include "pycore_object.h"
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
    b->warm_word = w;
    b->warm_target = (uint32_t)tgt;
    b->succ[0] = tgt_block;
    b->site_idx = m->winfo[w].site_idx;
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

    /* Inline _PyRop_frame_InitImage when nconst <= 6 and there are no freevars */
    if (m->exec->nconst <= 6 && m->code->co_nfreevars == 0 &&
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
    be_block(&be)->cond = skips;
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
    be_block(&be)->cond = current;
    be_block(&be)->succ[0] = next_blk;
    be_block(&be)->succ[1] = slow_blk;
    return m->failed ? -1 : 0;
}

/* Call.PolyExact: call.PolyProbe -> Exact (PushPolyExact) | Bound (PushPolyBoundExact) | Miss */
static int
expand_call_poly_exact(MJMethod *m, uint32_t w)
{
    _PyIRWord head = m->words[w];
    uint32_t wlen = (uint32_t)_PyIR_WordLength(head);
    int dst_slot = (int)IR_A(head);
    int fn_slot = (int)IR_B(head);
    int fn_local = (head & IR_F_LOCAL_B) != 0;
    const _PyFbHeader *fb = _PyIR_FbEntry(m->words, (uint32_t)IR_D(head));

    int32_t entry_bid = m->winfo[w].entry_block;
    int32_t exact_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t bound_bid = _PyMethodJit_NewBlock(m, -1, 0);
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
    eb->call_op = _PyJIT_OP_call_PolyProbe;
    eb->call_nargs = 5;
    eb->ncases = 3;
    eb->drain_after = 0;
    eb->call_out_slot = _PyJIT_NO_REF;
    eb->call_args[0] = tstate;
    eb->call_args[1] = frame;
    eb->call_args[2] = fn_v;
    eb->call_args[3] = site;
    eb->call_args[4] = fb_ref;
    eb->succ[0] = exact_bid;
    eb->succ[1] = bound_bid;
    eb->succ[2] = miss_bid;
    eb->payload_slot[0] = 0;
    eb->payload_slot[1] = 0;
    eb->payload_slot[2] = -1;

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
        b->disp_frame = child;
        b->disp_pc = _PyJIT_NO_REF;
    }
    return m->failed ? -1 : 0;
}

/* Unpack.Tuple / Unpack.List (GIL, n <= _PY_ROP_PARK): single hot block */
static int
expand_unpack_seq(MJMethod *m, uint32_t w, int is_list)
{
    WordCtx wc;
    wc.m = m;
    wc.w = w;
    wc.tpl = template_of(m->winfo[w].handler);
    wc.wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
    _PyMethodJit_WcDecodeOperands(&wc);

    int src_slot = (int)wc.opd[0];
    int src_local = wc.opd_local[0];
    int n = (int)wc.opd[1];
    assert(n >= 0 && n <= _PY_ROP_PARK);

    int32_t bid = m->winfo[w].entry_block;
    int32_t miss_bid = _PyMethodJit_GetMissBlock(m, w);
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + wc.wlen);
    if (miss_bid < 0 || next_bid < 0) {
        return -1;
    }

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef v = _PyMethodJit_BeLoadHome(&be, src_slot);

    /* Guard 1: val.IsObject(v) */
    _PyJitRef a_iso[1] = {v};
    _PyJitIns i_iso = {
        .op = _PyJIT_OP_val_IsObject, .rep = _PyJIT_REP_BOOL, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
    };
    _PyJitRef is_obj = _PyMethodJit_BeEmit(&be, &i_iso, a_iso);
    int g0 = _PyMethodJit_AddGuard(m, be_block(&be), miss_bid);
    if (g0 < 0) {
        return -1;
    }
    _PyJitRef ga0[1] = {is_obj};
    _PyJitIns gi0 = {
        .op = _PyJIT_OP_trace_Guard, .rep = _PyJIT_REP_NONE, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = (uint16_t)g0,
    };
    (void)_PyMethodJit_BeEmit(&be, &gi0, ga0);

    /* Guard 2: ob_type == &PyList_Type / &PyTuple_Type */
    _PyJitRef a_aso[1] = {v};
    _PyJitIns i_aso = {
        .op = _PyJIT_OP_val_AsObject, .rep = _PyJIT_REP_PTR, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
    };
    _PyJitRef obj = _PyMethodJit_BeEmit(&be, &i_aso, a_aso);
    _PyJitRef a_tp[1] = {obj};
    _PyJitIns i_tp = {
        .op = _PyJIT_OP_obj_LoadField, .rep = _PyJIT_REP_PTR, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_Object_type, .imm = -1,
    };
    _PyJitRef tp = _PyMethodJit_BeEmit(&be, &i_tp, a_tp);
    _PyJitRef want_tp = _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
        (int64_t)(uintptr_t)(is_list ? &PyList_Type : &PyTuple_Type));
    _PyJitRef a_tpeq[2] = {tp, want_tp};
    _PyJitIns i_tpeq = {
        .op = _PyJIT_OP_arith_Eq, .rep = _PyJIT_REP_BOOL, .nargs = 2,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
    };
    _PyJitRef tp_ok = _PyMethodJit_BeEmit(&be, &i_tpeq, a_tpeq);
    int g1 = _PyMethodJit_AddGuard(m, be_block(&be), miss_bid);
    if (g1 < 0) {
        return -1;
    }
    _PyJitRef ga1[1] = {tp_ok};
    _PyJitIns gi1 = {
        .op = _PyJIT_OP_trace_Guard, .rep = _PyJIT_REP_NONE, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = (uint16_t)g1,
    };
    (void)_PyMethodJit_BeEmit(&be, &gi1, ga1);

    /* Guard 3: ob_size == n */
    _PyJitRef a_sz[1] = {obj};
    _PyJitIns i_sz = {
        .op = _PyJIT_OP_obj_LoadField, .rep = _PyJIT_REP_SIZE, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = is_list ? _PyJIT_FIELD_List_size : _PyJIT_FIELD_Tuple_size,
        .imm = -1,
    };
    _PyJitRef sz = _PyMethodJit_BeEmit(&be, &i_sz, a_sz);
    _PyJitRef want_sz = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, (int64_t)n);
    _PyJitRef a_szeq[2] = {sz, want_sz};
    _PyJitIns i_szeq = {
        .op = _PyJIT_OP_arith_Eq, .rep = _PyJIT_REP_BOOL, .nargs = 2,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
    };
    _PyJitRef sz_ok = _PyMethodJit_BeEmit(&be, &i_szeq, a_szeq);
    int g2 = _PyMethodJit_AddGuard(m, be_block(&be), miss_bid);
    if (g2 < 0) {
        return -1;
    }
    _PyJitRef ga2[1] = {sz_ok};
    _PyJitIns gi2 = {
        .op = _PyJIT_OP_trace_Guard, .rep = _PyJIT_REP_NONE, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = (uint16_t)g2,
    };
    (void)_PyMethodJit_BeEmit(&be, &gi2, ga2);

    /* Items pointer: list->ob_item or &tuple->ob_item[0] */
    _PyJitRef items;
    if (is_list) {
        _PyJitRef a_it[1] = {obj};
        _PyJitIns i_it = {
            .op = _PyJIT_OP_obj_LoadField, .rep = _PyJIT_REP_PTR, .nargs = 1,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
            .field = _PyJIT_FIELD_List_items, .imm = -1,
        };
        items = _PyMethodJit_BeEmit(&be, &i_it, a_it);
    }
    else {
        _PyJitRef off = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64,
                                   (int64_t)offsetof(PyTupleObject, ob_item));
        _PyJitRef a_it[2] = {obj, off};
        _PyJitIns i_it = {
            .op = _PyJIT_OP_obj_AddressAt, .rep = _PyJIT_REP_PTR, .nargs = 2,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        };
        items = _PyMethodJit_BeEmit(&be, &i_it, a_it);
    }

    /* Take temporary source BEFORE writing destinations (matches HOME_TAKE order) */
    _PyJitRef taken_src = _PyJIT_NO_REF;
    if (!src_local) {
        taken_src = v;
        _PyMethodJit_BeStoreHome(&be, src_slot, _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0));
    }

    /* Publish items into destination slots, saving old owners */
    _PyJitRef old_refs[_PY_ROP_PARK];
    for (int k = 0; k < n; k++) {
        int slot = wc_span_slot(&wc, 1, k);
        old_refs[k] = _PyMethodJit_BeLoadHome(&be, slot);
        _PyJitRef item = _PyMethodJit_BeLoadAtOff(
            &be, items, (int64_t)((size_t)k * sizeof(PyValue)), _PyJIT_REP_WORD);
        _PyJitRef dup = _PyMethodJit_BeDup(&be, item);
        _PyMethodJit_BeStoreHome(&be, slot, dup);
    }

    /* Close old destination owners, then temporary source */
    for (int k = 0; k < n; k++) {
        _PyMethodJit_BeClose(&be, old_refs[k]);
    }
    if (taken_src != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(&be, taken_src);
    }

    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = next_bid;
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
        case MJ_SPECIAL_CALL_POLY_EXACT:
            return expand_call_poly_exact(m, w);
        case MJ_SPECIAL_UNPACK_TUPLE:
            return expand_unpack_seq(m, w, 0);
        case MJ_SPECIAL_UNPACK_LIST:
            return expand_unpack_seq(m, w, 1);
        case MJ_SPECIAL_NONE:
            Py_UNREACHABLE();
    }
    Py_UNREACHABLE();
}

#endif  /* _PY_JIT_SUPPORTED */
