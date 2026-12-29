/*
 * Native generator and coroutine lowering for the Method JIT: ForIter.Gen,
 * Send.Gen, ordinary and delegated yield, shared yield-site groups, and
 * generator return with live-slot teardown.
 *
 * Preserves generator frame state transitions (GI_FRAME_RUNNING / SUSPENDED /
 * COMPLETED), exception-stack save/restore, and refcount invariants across
 * both Python-consumer and C-consumer suspend/return paths.
 */

#include "Python.h"
#include "pycore_jit_memory.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_feedback.h"
#include "pycore_finalizer_queue.h"
#include "pycore_frame.h"
#include "pycore_genobject.h"
#include "pycore_interp_structs.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_ir_outcomes.h"
#include "jit_ir.h"
#include "pycore_object.h"
#include "pycore_rop_metadata.h"
#include "pycore_runtime.h"
#include "pycore_tstate.h"
#include "pycore_typeobject.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "lower.h"

/* ---- Native generator enter, send, yield, and return lowerings ---- */

int
_PyMethodLower_ExpandForIterGen(MJMethod *m, uint32_t w)
{
    _PyIRWord word = m->words[w];
    int dst_slot = (int)IR_A(word);
    int recv_slot = (int)IR_B(word);
    int cur_slot = recv_slot + 1;

    int32_t entry_bid = m->winfo[w].entry_block;
    int32_t miss_bid = _PyMethodCfg_GetMissBlock(m, w).v;
    int32_t cont_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t err_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (miss_bid < 0 || cont_bid < 0 || err_bid < 0) {
        return -1;
    }
    if (m->plan.max_tpl_slots < 1) {
        m->plan.max_tpl_slots = 1;
    }

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    /* Guard 1: pair.cursor is vacant (PyValue_NULL) */
    _PyJitRef cursor = _PyMethodJit_BeLoadHome(&be, cur_slot);
    _PyJitRef vacant = mj_emit_node(&be, _PyJitB_val_CursorIsVacant(cursor), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&be, vacant, miss_bid) < 0) {
        return -1;
    }
    /* Guard 2: pair.receiver is exact PyGen_Type with gi_frame_state < _PyGen_CLAIM_BOUND */
    _PyJitRef recv = _PyMethodJit_BeLoadHome(&be, recv_slot);
    _PyJitRef is_obj = mj_emit_node(&be, _PyJitB_val_IsObject(recv), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&be, is_obj, miss_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(&be, _PyJitB_val_AsObject(recv), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef is_gen = mj_emit_node(
                           &be,
                           _PyJitB_arith_Eq(tp, _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyGen_Type)),
                           _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&be, is_gen, miss_bid) < 0) {
        return -1;
    }
    _PyJitRef state = _PyMethodJit_BeLoadFieldCached(
        &be, obj, JIT_FIELD(Gen_frame_state), _PyJIT_REP_I64, -1);
    _PyJitRef claimable = mj_emit_node(
                              &be,
                              _PyJitB_arith_Lt(state, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, (int64_t)_PyGen_CLAIM_BOUND)),
                              _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&be, claimable, miss_bid) < 0) {
        return -1;
    }

    _PyMethodJit_BePublishIp(&be);
    _PyJitRef e_args[3] = {
        _PyMethodJit_BeThread(&be),
        _PyMethodJit_BeFrame(&be),
        recv,
    };
    int32_t e_succs[2] = { cont_bid, err_bid };
    int16_t e_pslots[2] = { 0, -1 };
    _PyMethodCfg_SetCases(m, jit_block_id(be.bid), _PyJIT_OP_frame_EnterForGenerator,
                          e_args, 3, _PyJIT_NO_REF, 2, 0,
                          e_succs, e_pslots, NULL);

    _PyMethodCfg_SetExitRaise(m, jit_block_id(err_bid), w,
                              ROP_POINT_ForIter_Failed, 0);

    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, cont_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef child = mj_load_tpl(&cbe, JIT_TPL_SLOT(0), _PyJIT_REP_PTR);
    _PyJitRef frame = _PyMethodJit_BeFrame(&cbe);
    _PyJitRef tstate = _PyMethodJit_BeThread(&cbe);
    _PyMethodJit_BeLinkCalleeFrame(
        &cbe, tstate, frame, child, dst_slot, &m->words[w + 1]);
    _PyMethodCfg_SetExitDispatch(m, jit_block_id(cbe.bid), child,
                                 _PyJIT_NO_REF, 0);
    return m->failed ? -1 : 0;
}

int
_PyMethodLower_ExpandSendGen(MJMethod *m, uint32_t w)
{
    _PyIRWord word = m->words[w];
    int recv_slot = (int)IR_B(word);
    int val_slot = recv_slot + 2;

    int32_t entry_bid = m->winfo[w].entry_block;
    int32_t miss_bid = _PyMethodCfg_GetMissBlock(m, w).v;
    int32_t cont_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t err_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (miss_bid < 0 || cont_bid < 0 || err_bid < 0) {
        return -1;
    }
    if (m->plan.max_tpl_slots < 1) {
        m->plan.max_tpl_slots = 1;
    }

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef recv = _PyMethodJit_BeLoadHome(&be, recv_slot);
    _PyJitRef sent = _PyMethodJit_BeLoadHome(&be, val_slot);
    _PyJitRef is_obj = mj_emit_node(&be, _PyJitB_val_IsObject(recv), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&be, is_obj, miss_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(&be, _PyJitB_val_AsObject(recv), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef is_gen = mj_emit_node(
                           &be,
                           _PyJitB_arith_Eq(tp, _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyGen_Type)),
                           _PyJIT_REP_BOOL);
    _PyJitRef is_coro = mj_emit_node(
                            &be,
                            _PyJitB_arith_Eq(tp, _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyCoro_Type)),
                            _PyJIT_REP_BOOL);
    _PyJitRef is_gc = mj_emit_node(&be, _PyJitB_arith_Or(is_gen, is_coro), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&be, is_gc, miss_bid) < 0) {
        return -1;
    }
    _PyJitRef state = _PyMethodJit_BeLoadFieldCached(
        &be, obj, JIT_FIELD(Gen_frame_state), _PyJIT_REP_I64, -1);
    _PyJitRef claimable = mj_emit_node(
                              &be,
                              _PyJitB_arith_Lt(state, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, (int64_t)_PyGen_CLAIM_BOUND)),
                              _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&be, claimable, miss_bid) < 0) {
        return -1;
    }
    /* Guard: !(state == FRAME_CREATED && sent != None).
     * PyFrameState values are in [0..FRAME_CLEARED] with FRAME_CREATED == 0,
     * so state > 0 is exact for state != FRAME_CREATED. */
    static_assert(FRAME_CREATED == 0, "Send.Gen start guard expects FRAME_CREATED == 0");
    _PyJitRef not_created = mj_emit_node(
                                &be,
                                _PyJitB_arith_Lt(_PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0), state),
                                _PyJIT_REP_BOOL);
    _PyJitRef is_none = mj_emit_node(
                            &be,
                            _PyJitB_arith_Eq(sent, _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_None))),
                            _PyJIT_REP_BOOL);
    _PyJitRef ok_start = mj_emit_node(&be, _PyJitB_arith_Or(not_created, is_none), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&be, ok_start, miss_bid) < 0) {
        return -1;
    }

    /* Take send.value (always a temp home) and publish IP before entering */
    _PyMethodJit_BeStoreHome(&be, val_slot, _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0));
    _PyMethodJit_BePublishIp(&be);

    _PyJitRef e_args[4] = {
        _PyMethodJit_BeThread(&be),
        _PyMethodJit_BeFrame(&be),
        recv,
        sent,
    };
    int32_t e_succs[2] = { cont_bid, err_bid };
    int16_t e_pslots[2] = { 0, -1 };
    _PyMethodCfg_SetCases(m, jit_block_id(be.bid), _PyJIT_OP_frame_EnterGenerator,
                          e_args, 4, _PyJIT_NO_REF, 2, 0,
                          e_succs, e_pslots, NULL);

    _PyMethodCfg_SetExitRaise(m, jit_block_id(err_bid), w,
                              ROP_POINT_Send_Closed, 0);

    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, cont_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef child = mj_load_tpl(&cbe, JIT_TPL_SLOT(0), _PyJIT_REP_PTR);
    _PyJitRef frame = _PyMethodJit_BeFrame(&cbe);
    _PyJitRef tstate = _PyMethodJit_BeThread(&cbe);
    _PyMethodJit_BeLinkCalleeFrame(
        &cbe, tstate, frame, child, val_slot, &m->words[w + 1]);
    _PyMethodCfg_SetExitDispatch(m, jit_block_id(cbe.bid), child,
                                 _PyJIT_NO_REF, 0);
    return m->failed ? -1 : 0;
}

#if !defined(Py_GIL_DISABLED) && !defined(Py_TRACE_REFS) && !defined(WITH_DTRACE)
static void
gen_store_u8_at(MJBlockEmit *be, _PyJitRef base_ptr, int64_t byte_off,
                int64_t imm_val)
{
    (void)mj_emit_node(
        be,
        _PyJitB_mem_Store8(
            base_ptr, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, imm_val),
            byte_off),
        _PyJIT_REP_NONE);
}

static _PyJitRef
gen_emit_is_counted_word(MJBlockEmit *be, _PyJitRef v);
#endif

int
_PyMethodLower_ExpandSendAsyncGen(MJMethod *m, uint32_t w)
{
    _PyIRWord word = m->words[w];
    int recv_slot = (int)IR_B(word);
    int cur_slot = recv_slot + 1;
    int val_slot = recv_slot + 2;

    int32_t entry_bid = m->winfo[w].entry_block;
    int32_t miss_bid = _PyMethodCfg_GetMissBlock(m, w).v;
    int32_t cont_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t err_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (miss_bid < 0 || cont_bid < 0 || err_bid < 0) {
        return -1;
    }
    if (m->plan.max_tpl_slots < 1) {
        m->plan.max_tpl_slots = 1;
    }

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    /* Guard 1: send.cursor is vacant (PyValue_NULL) */
    _PyJitRef cursor = _PyMethodJit_BeLoadHome(&be, cur_slot);
    _PyJitRef vacant = mj_emit_node(&be, _PyJitB_val_CursorIsVacant(cursor),
                                    _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&be, vacant, miss_bid) < 0) {
        return -1;
    }
    _PyJitRef recv = _PyMethodJit_BeLoadHome(&be, recv_slot);
    _PyJitRef sent = _PyMethodJit_BeLoadHome(&be, val_slot);

#if !defined(Py_GIL_DISABLED) && !defined(Py_TRACE_REFS) && !defined(WITH_DTRACE)
    /* Hot zero-C-call inline path for standard `async for` / `__anext__()`
     * (ags_state == INIT, ags_sendval == NULL, sent == None, fstate in
     * {CREATED, SUSPENDED}, depth < limit, callee already JIT-compiled, and
     * callee return_slot uncounted). Non-INIT (`ITER` after internal `await`),
     * `asend(x)`, uncompiled callees, or deep stacks fall through to
     * call_enter_bid (`frame.EnterAsyncGen`). */
    if (!_PyMethodCfg_IsCold(m, jit_block_id(entry_bid))) {
        static_assert(AWAITABLE_STATE_INIT == 0,
                      "Send.AsyncGen assumes AWAITABLE_STATE_INIT == 0");
        static_assert(AWAITABLE_STATE_ITER == 1,
                      "Send.AsyncGen assumes AWAITABLE_STATE_ITER == 1");
        static_assert(AWAITABLE_STATE_CLOSED == 2,
                      "Send.AsyncGen assumes AWAITABLE_STATE_CLOSED == 2");
        static_assert(FRAME_CREATED == 0 && FRAME_SUSPENDED == 1,
                      "Send.AsyncGen assumes FRAME_CREATED==0, FRAME_SUSPENDED==1");
        int32_t call_enter_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        if (call_enter_bid < 0) {
            return -1;
        }
        _PyJitRef is_obj = mj_emit_node(&be, _PyJitB_val_IsObject(recv),
                                        _PyJIT_REP_BOOL);
        if (_PyMethodJit_BeEmitGuard(&be, is_obj, miss_bid) < 0) {
            return -1;
        }
        _PyJitRef asend = mj_emit_node(&be, _PyJitB_val_AsObject(recv),
                                       _PyJIT_REP_PTR);
        _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
            &be, asend, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        _PyJitRef is_asend = mj_emit_node(
            &be,
            _PyJitB_arith_Eq(
                tp, _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                         (int64_t)(uintptr_t)&_PyAsyncGenASend_Type)),
            _PyJIT_REP_BOOL);
        if (_PyMethodJit_BeEmitGuard(&be, is_asend, miss_bid) < 0) {
            return -1;
        }
        _PyJitRef astate = _PyMethodJit_BeLoadU8At(
            &be, asend, (int64_t)offsetof(PyAsyncGenASend, ags_state));
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Ne, astate,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_I64,
                                              (int64_t)AWAITABLE_STATE_CLOSED),
                         miss_bid) < 0) {
            return -1;
        }
        _PyJitRef gen = _PyMethodJit_BeLoadAtOff(
            &be, asend, (int64_t)offsetof(PyAsyncGenASend, ags_gen),
            _PyJIT_REP_PTR);
        _PyJitRef fstate = _PyMethodJit_BeLoadFieldCached(
            &be, gen, JIT_FIELD(Gen_frame_state), _PyJIT_REP_I64, -1);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Lt, fstate,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_I64,
                                              (int64_t)_PyGen_CLAIM_BOUND),
                         miss_bid) < 0) {
            return -1;
        }
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, astate,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_I64,
                                              (int64_t)AWAITABLE_STATE_INIT),
                         call_enter_bid) < 0) {
            return -1;
        }
        _PyJitRef running = _PyMethodJit_BeLoadU8At(
            &be, gen, (int64_t)offsetof(PyAsyncGenObject, ag_running_async));
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, running,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0),
                         miss_bid) < 0) {
            return -1;
        }
        _PyJitRef sendval = _PyMethodJit_BeLoadAtOff(
            &be, asend, (int64_t)offsetof(PyAsyncGenASend, ags_sendval),
            _PyJIT_REP_PTR);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, sendval,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, 0),
                         call_enter_bid) < 0) {
            return -1;
        }
        _PyJitRef none_w = _PyMethodJit_BeConst(
            &be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_None));
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, sent, none_w,
                         call_enter_bid) < 0) {
            return -1;
        }
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Le, fstate,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_I64,
                                              (int64_t)FRAME_SUSPENDED),
                         call_enter_bid) < 0) {
            return -1;
        }
        _PyJitRef tstate = _PyMethodJit_BeThread(&be);
        _PyJitRef frame = _PyMethodJit_BeFrame(&be);
        _PyJitRef depth = _PyMethodJit_BeLoadFieldCached(
            &be, frame, JIT_FIELD(Frame_depth), _PyJIT_REP_I64, -1);
        _PyJitRef limit = _PyMethodJit_BeLoadFieldCached(
            &be, tstate, JIT_FIELD(Thread_recursion_limit), _PyJIT_REP_I64, -1);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Lt, depth, limit,
                         call_enter_bid) < 0) {
            return -1;
        }
        _PyJitRef child = mj_emit_node(
            &be,
            _PyJitB_arith_Add(
                gen, _PyMethodJit_BeConst(
                         &be, _PyJIT_REP_I64,
                         (int64_t)offsetof(PyAsyncGenObject, ag_iframe))),
            _PyJIT_REP_PTR);
        _PyJitRef c_words = _PyMethodJit_BeLoadFieldCached(
            &be, child, JIT_FIELD(Frame_ir_words), _PyJIT_REP_PTR, -1);
        int64_t entries_off =
            (int64_t)offsetof(_PyCodeExec, jit_entries) -
            (int64_t)sizeof(_PyCodeExec);
        _PyJitRef c_entries = _PyMethodJit_BeLoadAtOff(
            &be, c_words, entries_off, _PyJIT_REP_PTR);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Ne, c_entries,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, 0),
                         call_enter_bid) < 0) {
            return -1;
        }
        _PyJitRef c_rslot = _PyMethodJit_BeLoadFieldCached(
            &be, child, JIT_FIELD(Frame_return_slot), _PyJIT_REP_I64, -1);
        _PyJitRef old_rv = _PyMethodJit_BeLoadFieldIndexed(
            &be, child, c_rslot, JIT_FIELD(Frame_slots), _PyJIT_REP_WORD);
        _PyJitRef is_cnt = gen_emit_is_counted_word(&be, old_rv);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, is_cnt,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_BOOL, 0),
                         call_enter_bid) < 0) {
            return -1;
        }

        /* Commit: zero C calls, zero side exits past this point. */
        gen_store_u8_at(&be, asend,
                        (int64_t)offsetof(PyAsyncGenASend, ags_state),
                        (int64_t)AWAITABLE_STATE_ITER);
        gen_store_u8_at(&be, gen,
                        (int64_t)offsetof(PyAsyncGenObject, ag_running_async),
                        1);
        _PyMethodJit_BeInitField(
            &be, gen, JIT_FIELD(Gen_frame_state), -1,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64,
                                 (int64_t)FRAME_EXECUTING));
        _PyMethodJit_BeStoreAtOff(
            &be, gen, (int64_t)_PyGen_ASYNC_STEP_OFFSET, asend);
        _PyMethodJit_BeStoreHome(
            &be, val_slot, _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0));
        _PyMethodJit_BePublishIp(&be);
        _PyMethodJit_BeInitFieldIndexed(
            &be, child, c_rslot, JIT_FIELD(Frame_slots), none_w);
        int64_t exc_prev_off =
            (int64_t)offsetof(PyAsyncGenObject, ag_exc_state.previous_item);
        int64_t tstate_exc_off = (int64_t)offsetof(PyThreadState, exc_info);
        _PyJitRef prev_exc = _PyMethodJit_BeLoadAtOff(
            &be, tstate, tstate_exc_off, _PyJIT_REP_PTR);
        _PyMethodJit_BeStoreAtOff(&be, gen, exc_prev_off, prev_exc);
        _PyJitRef gen_exc = mj_emit_node(
            &be,
            _PyJitB_arith_Add(
                gen, _PyMethodJit_BeConst(
                         &be, _PyJIT_REP_I64,
                         (int64_t)offsetof(PyAsyncGenObject, ag_exc_state))),
            _PyJIT_REP_PTR);
        _PyMethodJit_BeStoreAtOff(&be, tstate, tstate_exc_off, gen_exc);
        _PyMethodJit_BeInitField(
            &be, child, JIT_FIELD(Frame_previous), -1, frame);
        _PyJitRef depth_p1 = be_arith_i64(
            &be, _PyJIT_OP_arith_Add, depth,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1));
        _PyMethodJit_BeInitField(
            &be, child, JIT_FIELD(Frame_depth), -1, depth_p1);
        _PyMethodJit_BeLinkCalleeFrame(
            &be, tstate, frame, child, val_slot, &m->words[w + 1]);
        _PyMethodCfg_SetExitDispatch(m, jit_block_id(be.bid), child,
                                     _PyJIT_NO_REF, 0);

        /* General fallback block in .cold: validate via ClaimableAsyncGen and
         * enter through frame.EnterAsyncGen. */
        _PyMethodJit_BeInit(&be, m, call_enter_bid, w, MJ_FRAME_LIVE, NULL);
        recv = _PyMethodJit_BeLoadHome(&be, recv_slot);
        sent = _PyMethodJit_BeLoadHome(&be, val_slot);
    }
#endif

    _PyJitRef claimable = mj_emit_node(
        &be, _PyJitB_obj_ClaimableAsyncGen(recv, sent), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&be, claimable, miss_bid) < 0) {
        return -1;
    }

    _PyMethodJit_BeStoreHome(&be, val_slot,
                             _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0));
    _PyMethodJit_BePublishIp(&be);

    _PyJitRef e_args[4] = {
        _PyMethodJit_BeThread(&be),
        _PyMethodJit_BeFrame(&be),
        recv,
        sent,
    };
    int32_t e_succs[2] = { cont_bid, err_bid };
    int16_t e_pslots[2] = { 0, -1 };
    _PyMethodCfg_SetCases(m, jit_block_id(be.bid), _PyJIT_OP_frame_EnterAsyncGen,
                          e_args, 4, _PyJIT_NO_REF, 2, 0,
                          e_succs, e_pslots, NULL);

    _PyMethodCfg_SetExitRaise(m, jit_block_id(err_bid), w,
                              ROP_POINT_Send_Closed, 0);

    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, cont_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef child = mj_load_tpl(&cbe, JIT_TPL_SLOT(0), _PyJIT_REP_PTR);
    _PyJitRef frame = _PyMethodJit_BeFrame(&cbe);
    _PyJitRef tstate = _PyMethodJit_BeThread(&cbe);
    _PyMethodJit_BeLinkCalleeFrame(
        &cbe, tstate, frame, child, val_slot, &m->words[w + 1]);
    _PyMethodCfg_SetExitDispatch(m, jit_block_id(cbe.bid), child,
                                 _PyJIT_NO_REF, 0);
    return m->failed ? -1 : 0;
}

/* Native Send.Generic lowering (primary handler and miss fallback for
 * Send.Gen / Send.AsyncGen): handles arbitrary awaitables (e.g. _asyncio.Future,
 * custom __await__ iterators) and exact generator/coroutine receivers without
 * bouncing to _PyEval_JitInterpret.  Ticks feedback when due so monomorphic
 * generator/async-gen sites still specialize, skips ClaimGenerator when the
 * receiver is not an exact PyGen_Type/PyCoro_Type, and preserves alias-safe
 * retirement + observer-diversion fences across Yielded and Done paths. */
int
_PyMethodLower_ExpandSendGeneric(MJMethod *m, uint32_t w,
                                 int32_t entry_bid, uint8_t force_cold,
                                 int32_t due_bid)
{
    _PyIRWord word = m->words[w];
    int dst_slot = (int)IR_A(word);
    int recv_slot = (int)IR_B(word);
    int cur_slot = recv_slot + 1;
    int val_slot = recv_slot + 2;
    int done_w = _PyMethodJit_StaticTarget(m->words, w);
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + 1);
    int32_t done_bid = _PyMethodJit_TargetWordBlock(m, (uint32_t)done_w);
    if (next_bid < 0 || done_bid < 0 || due_bid < 0) {
        return -1;
    }

    uint8_t is_cold = (force_cold || _PyMethodCfg_IsCold(m, jit_block_id(entry_bid)))
        ? 1 : 0;
    int32_t try_claim_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t claim_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t step_bid = _PyMethodCfg_AddBlock(m, -1, is_cold).v;
    int32_t yield_pub_bid = _PyMethodCfg_AddBlock(m, -1, is_cold).v;
    int32_t done_pub_bid = _PyMethodCfg_AddBlock(m, -1, is_cold).v;
    int32_t err_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (try_claim_bid < 0 || claim_bid < 0 || step_bid < 0 ||
        yield_pub_bid < 0 || done_pub_bid < 0 || err_bid < 0)
    {
        return -1;
    }

    uint16_t next_slot = 0;
    JitTplSlot tpl_base = JIT_TPL_SLOT_NONE;
    if (!special_try_alloc_tpl(m, &next_slot, 2, &tpl_base)) {
        m->failed = 1;
        return -1;
    }
    int16_t val_tpl = (int16_t)tpl_base.idx;
    int16_t cur_tpl = (int16_t)(tpl_base.idx + 1u);

    /* Entry: tick feedback if due, then fast-check exact PyGen/PyCoro before
     * taking the generic frame.SendStep path. */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    _PyFbHeader *fb = _PyIR_InstrFeedback(m->code, m->exec, &m->words[w]);
    if (_PyMethodLower_EmitFbTick(&be, fb, due_bid) < 0) {
        return -1;
    }
    _PyJitRef recv = _PyMethodJit_BeLoadHome(&be, recv_slot);
    _PyJitRef is_obj = mj_emit_node(&be, _PyJitB_val_IsObject(recv), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&be, is_obj, step_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(&be, _PyJitB_val_AsObject(recv), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef is_gen = mj_emit_node(
        &be,
        _PyJitB_arith_Eq(tp, _PyMethodJit_BeConst(
            &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyGen_Type)),
        _PyJIT_REP_BOOL);
    _PyJitRef is_coro = mj_emit_node(
        &be,
        _PyJitB_arith_Eq(tp, _PyMethodJit_BeConst(
            &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyCoro_Type)),
        _PyJIT_REP_BOOL);
    _PyJitRef is_gc = mj_emit_node(&be, _PyJitB_arith_Or(is_gen, is_coro),
                                   _PyJIT_REP_BOOL);
    _PyMethodCfg_SetBranch(m, jit_block_id(be.bid), is_gc,
                           jit_block_id(try_claim_bid), jit_block_id(step_bid));

    /* Exact generator/coroutine receiver: attempt in-place claim. */
    MJBlockEmit tcbe;
    _PyMethodJit_BeInit(&tcbe, m, try_claim_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef tc_recv = _PyMethodJit_BeLoadHome(&tcbe, recv_slot);
    _PyJitRef tc_sent = _PyMethodJit_BeLoadHome(&tcbe, val_slot);
    _PyJitRef won = mj_emit_node(
        &tcbe,
        _PyJitB_frame_ClaimGenerator(_PyMethodJit_BeThread(&tcbe), tc_recv, tc_sent),
        _PyJIT_REP_BOOL);
    _PyMethodCfg_SetBranch(m, jit_block_id(tcbe.bid), won,
                           jit_block_id(claim_bid), jit_block_id(step_bid));

    /* Claim succeeded: take send.value, publish IP, link claimed frame, dispatch.
     * No guards may appear here: receiver is already claimed FRAME_EXECUTING. */
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, claim_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef c_recv = _PyMethodJit_BeLoadHome(&cbe, recv_slot);
    _PyJitRef c_sent = _PyMethodJit_BeLoadHome(&cbe, val_slot);
    _PyMethodJit_BeStoreHome(&cbe, val_slot,
                             _PyMethodJit_BeConst(&cbe, _PyJIT_REP_WORD, 0));
    _PyMethodJit_BePublishIp(&cbe);
    _PyJitRef c_ts = _PyMethodJit_BeThread(&cbe);
    _PyJitRef c_fr = _PyMethodJit_BeFrame(&cbe);
    _PyJitRef child = mj_emit_node(
        &cbe,
        _PyJitB_frame_EnterClaimed(c_ts, c_fr, c_recv, c_sent),
        _PyJIT_REP_PTR);
    _PyMethodJit_BeLinkCalleeFrame(
        &cbe, c_ts, c_fr, child, val_slot, &m->words[w + 1]);
    _PyMethodCfg_SetExitDispatch(m, jit_block_id(cbe.bid), child,
                                 _PyJIT_NO_REF, 0);

    /* Generic awaitable / non-claimable receiver: call frame.SendStep. */
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, step_bid, w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&sbe);
    _PyJitRef out_slot = mj_emit_node(
        &sbe, _PyJitB_core_Slot((int64_t)sizeof(uint64_t)), _PyJIT_REP_PTR);
    _PyJitRef s_args[6] = {
        _PyMethodJit_BeThread(&sbe),
        _PyMethodJit_BeFrame(&sbe),
        _PyMethodJit_BeLoadHome(&sbe, recv_slot),
        _PyMethodJit_BeLoadHome(&sbe, cur_slot),
        _PyMethodJit_BeLoadHome(&sbe, val_slot),
        out_slot,
    };
    int32_t s_succs[3] = { yield_pub_bid, done_pub_bid, err_bid };
    int16_t s_pslots[3] = { val_tpl, val_tpl, -1 };
    int16_t s_sslots[3] = { cur_tpl, -1, -1 };
    _PyMethodCfg_SetCases(m, jit_block_id(sbe.bid), _PyJIT_OP_frame_SendStep,
                          s_args, 6, out_slot, 3, 1,
                          s_succs, s_pslots, s_sslots);

    /* Yielded: publish (send.cursor = nc, send.value = y), close old values,
     * drain finalizers + observer fence before next_bid (YieldFrom). */
    MJBlockEmit ybe;
    _PyMethodJit_BeInit(&ybe, m, yield_pub_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef yv = mj_load_tpl(&ybe, JIT_TPL_SLOT(val_tpl), _PyJIT_REP_WORD);
    _PyJitRef nc = mj_load_tpl(&ybe, JIT_TPL_SLOT(cur_tpl), _PyJIT_REP_WORD);
    _PyJitRef old_cur = _PyMethodJit_BeLoadHome(&ybe, cur_slot);
    _PyJitRef old_val = _PyMethodJit_BeLoadHome(&ybe, val_slot);
    _PyMethodJit_BeStoreHome(&ybe, cur_slot, nc);
    _PyMethodJit_BeStoreHome(&ybe, val_slot, yv);
    _PyMethodJit_BeClose(&ybe, old_cur);
    _PyMethodJit_BeClose(&ybe, old_val);
    _PyMethodCfg_SetJump(m, jit_block_id(ybe.bid), jit_block_id(next_bid));
    _PyMethodCfg_SetFastDrainAfter(m, jit_block_id(ybe.bid), 1);
    _PyMethodCfg_SetTermLoc(m, jit_block_id(ybe.bid), mj_make_drain_loc(m, w, w + 1));

    /* Done: take send.{receiver,cursor,value} BEFORE reading old completed so
     * dst_slot aliasing any send window slot never double-closes. */
    MJBlockEmit dbe;
    _PyMethodJit_BeInit(&dbe, m, done_pub_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef rv = mj_load_tpl(&dbe, JIT_TPL_SLOT(val_tpl), _PyJIT_REP_WORD);
    _PyJitRef zero = _PyMethodJit_BeConst(&dbe, _PyJIT_REP_WORD, 0);
    _PyJitRef own_recv = _PyMethodJit_BeLoadHome(&dbe, recv_slot);
    _PyMethodJit_BeStoreHome(&dbe, recv_slot, zero);
    _PyJitRef own_cur = _PyMethodJit_BeLoadHome(&dbe, cur_slot);
    _PyMethodJit_BeStoreHome(&dbe, cur_slot, zero);
    _PyJitRef own_val = _PyMethodJit_BeLoadHome(&dbe, val_slot);
    _PyMethodJit_BeStoreHome(&dbe, val_slot, zero);
    _PyJitRef old_dst = _PyMethodJit_BeLoadHome(&dbe, dst_slot);
    _PyMethodJit_BeStoreHome(&dbe, dst_slot, rv);
    _PyMethodJit_BeClose(&dbe, own_recv);
    _PyMethodJit_BeClose(&dbe, own_cur);
    _PyMethodJit_BeClose(&dbe, own_val);
    _PyMethodJit_BeClose(&dbe, old_dst);
    _PyMethodCfg_SetJump(m, jit_block_id(dbe.bid), jit_block_id(done_bid));
    _PyMethodCfg_SetFastDrainAfter(m, jit_block_id(dbe.bid), 1);
    _PyMethodCfg_SetTermLoc(m, jit_block_id(dbe.bid),
                            mj_make_drain_loc(m, w, (uint32_t)done_w));

    /* Error path */
    _PyMethodCfg_SetExitRaise(m, jit_block_id(err_bid), w,
                              ROP_POINT_Send_Failed, 0);

    return m->failed ? -1 : 0;
}

#if !defined(Py_GIL_DISABLED) && !defined(Py_TRACE_REFS) && !defined(WITH_DTRACE)
static _PyJitRef
gen_from_frame(MJBlockEmit *be, _PyJitRef frame)
{
    return mj_emit_node(
               be,
               _PyJitB_arith_Sub(frame, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)offsetof(PyGenObject, gi_iframe))),
               _PyJIT_REP_PTR);
}

static void
gen_emit_dec_reftotal(MJBlockEmit *be, _PyJitRef tstate)
{
#ifdef Py_REF_DEBUG
    _PyJitRef interp = _PyMethodJit_BeLoadFieldCached(
        be, tstate, JIT_FIELD(Thread_interp), _PyJIT_REP_PTR, -1);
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

/* Return BOOL: PyValue_RefcountOnObject(v) == !IsNullOrUncounted(v). */
static _PyJitRef
gen_emit_is_counted_word(MJBlockEmit *be, _PyJitRef v)
{
    MJIntrinsicSinkCtx sctx = { .be = be, .fallback_bid = -1 };
    _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
    _PyJitRef is_unc = _PyJitEmit_IsNullOrUncounted(&sink, v);
    return be_cmp_bool(
        be, _PyJIT_OP_arith_Eq, is_unc,
        _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0));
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
        be, tstate, JIT_FIELD(Thread_current_frame), -1, new_current_frame);
    _PyMethodJit_BeInitField(
        be, frame, JIT_FIELD(Frame_previous), -1,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
    if ((be->m->code->co_flags & CO_ASYNC_GENERATOR) != 0) {
        _PyMethodJit_BeStoreAtOff(
            be, gen, (int64_t)_PyGen_ASYNC_STEP_OFFSET,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
    }
    _PyMethodJit_BeInitField(
        be, gen, JIT_FIELD(Gen_frame_state), -1, new_state);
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
    _PyMethodJit_BeInitField(be, frame, JIT_FIELD(Frame_instr_ptr), -1, next_pc);
    _PyMethodJit_BeInitField(be, frame, JIT_FIELD(Frame_return_slot), -1, resume_slot);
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
        be, frame, JIT_FIELD(Frame_instr_ptr), -1,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)next_pc));
    _PyMethodJit_BeInitField(
        be, frame, JIT_FIELD(Frame_return_slot), -1,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)resume_slot));
    gen_emit_restore_exc_and_unlink(
        be, tstate, frame, gen, new_current_frame, (int64_t)(int8_t)state);
}

static void
gen_terminate_direct_creturn(MJBlockEmit *be, uint32_t w, _PyJitRef val)
{
    MJTermGenSuspend spec = {
        .word = w,
        .value = val,
        .resume_slot = 0,
        .state = MJ_GEN_DIRECT_CRETURN,
    };
    _PyMethodCfg_SetGenSuspend(be->m, jit_block_id(be->bid), &spec);
}

static void
gen_emit_yield_py_commit(MJBlockEmit *be, _PyJitRef tstate, _PyJitRef frame,
                         _PyJitRef consumer, _PyJitRef rslot, _PyJitRef val,
                         const _PyIRWord *next_pc, uint16_t resume_slot,
                         uint16_t state)
{
    _PyMethodJit_BeInitFieldIndexed(
        be, consumer, rslot, JIT_FIELD(Frame_slots), val);
    gen_emit_suspend_header(be, tstate, frame, next_pc,
                            resume_slot, state, consumer);
    _PyJitRef ret_pc = _PyMethodJit_BeLoadFieldCached(
        be, consumer, JIT_FIELD(Frame_return_pc), _PyJIT_REP_PTR, -1);
    _PyMethodCfg_SetExitDispatch(be->m, jit_block_id(be->bid), consumer,
                                 ret_pc, 0);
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
        &pbe, p_fr, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    _PyJitRef p_rslot = _PyMethodJit_BeLoadFieldCached(
        &pbe, p_cons, JIT_FIELD(Frame_return_slot), _PyJIT_REP_I64, -1);
    _PyJitRef old_v = _PyMethodJit_BeLoadFieldIndexed(
        &pbe, p_cons, p_rslot, JIT_FIELD(Frame_slots), _PyJIT_REP_WORD);
    _PyJitRef is_cnt = gen_emit_is_counted_word(&pbe, old_v);
    if (be_guard_cmp(&pbe, _PyJIT_OP_arith_Eq, is_cnt,
                     _PyMethodJit_BeConst(&pbe, _PyJIT_REP_BOOL, 0),
                     dec_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(pbe.m, jit_block_id(pbe.bid), jit_block_id(commit_bid));

    /* Hot small decref-old-slot path shared by entry_bid and py_cold_bid. */
    MJBlockEmit dbe;
    _PyMethodJit_BeInit(&dbe, m, dec_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef d_fr = _PyMethodJit_BeFrame(&dbe);
    _PyJitRef d_cons = _PyMethodJit_BeLoadFieldCached(
        &dbe, d_fr, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    _PyJitRef d_rslot = _PyMethodJit_BeLoadFieldCached(
        &dbe, d_cons, JIT_FIELD(Frame_return_slot), _PyJIT_REP_I64, -1);
    _PyJitRef old_d = _PyMethodJit_BeLoadFieldIndexed(
        &dbe, d_cons, d_rslot, JIT_FIELD(Frame_slots), _PyJIT_REP_WORD);
    _PyJitRef old_obj = mj_emit_node(&dbe, _PyJitB_val_AsObject(old_d), _PyJIT_REP_PTR);
    if (gen_emit_dec_refcnt_if_gt1(&dbe, old_obj, cold_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(dbe.m, jit_block_id(dbe.bid), jit_block_id(commit_bid));

    /* Shared hot commit + dispatch block for entry_bid, dec_bid, and py_cold_bid. */
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, commit_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef c_ts = _PyMethodJit_BeThread(&cbe);
    _PyJitRef c_fr = _PyMethodJit_BeFrame(&cbe);
    _PyJitRef c_cons = _PyMethodJit_BeLoadFieldCached(
        &cbe, c_fr, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    _PyJitRef c_rslot = _PyMethodJit_BeLoadFieldCached(
        &cbe, c_cons, JIT_FIELD(Frame_return_slot), _PyJIT_REP_I64, -1);
    _PyJitRef c_val = mj_load_tpl(&cbe, JIT_TPL_SLOT(0), _PyJIT_REP_WORD);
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
    int32_t interp_bid = _PyMethodCfg_AddBlock(m, -1, is_coro ? 0 : 1).v;
    int32_t nonpinned_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (interp_bid < 0 || nonpinned_bid < 0) {
        return -1;
    }

    /* Hot single-block pinned-chain C drain (depth-1 yield from under
     * _PyGen_DrainToList); INTERPRETER and non-pinned paths branch to .cold. */
    assert((m->code->co_flags & CO_ASYNC_GENERATOR) == 0);
    MJBlockEmit nbe;
    _PyMethodJit_BeInit(&nbe, m, not_thread_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef ts = _PyMethodJit_BeThread(&nbe);
    _PyJitRef fr = _PyMethodJit_BeFrame(&nbe);
    _PyJitRef cons = _PyMethodJit_BeLoadFieldCached(
        &nbe, fr, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    _PyJitRef own = _PyMethodJit_BeLoadFieldCached(
        &nbe, cons, JIT_FIELD(Frame_owner), _PyJIT_REP_I64, -1);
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
        &nbe, cons, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    _PyJitRef eown = _PyMethodJit_BeLoadFieldCached(
        &nbe, entry, JIT_FIELD(Frame_owner), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&nbe, _PyJIT_OP_arith_Eq, eown,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64,
                                          (int64_t)FRAME_OWNED_BY_INTERPRETER),
                     cold_bid) < 0) {
        return -1;
    }
    _PyJitRef rpc = _PyMethodJit_BeLoadFieldCached(
        &nbe, cons, JIT_FIELD(Frame_return_pc), _PyJIT_REP_PTR, -1);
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
        &nbe, cons, JIT_FIELD(Frame_executable), _PyJIT_REP_PTR, -1);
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
        &nbe, cons, JIT_FIELD(Frame_flags), _PyJIT_REP_I64, -1);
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
    _PyJitRef val = mj_load_tpl(&nbe, JIT_TPL_SLOT(0), _PyJIT_REP_WORD);
    gen_terminate_direct_creturn(&nbe, w, val);

    /* Cold direct C consumer (FRAME_OWNED_BY_INTERPRETER). */
    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, interp_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef i_ts = _PyMethodJit_BeThread(&ibe);
    _PyJitRef i_fr = _PyMethodJit_BeFrame(&ibe);
    _PyJitRef i_val = mj_load_tpl(&ibe, JIT_TPL_SLOT(0), _PyJIT_REP_WORD);
    _PyJitRef i_cons = _PyMethodJit_BeLoadFieldCached(
        &ibe, i_fr, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    _PyJitRef i_prev = _PyMethodJit_BeLoadFieldCached(
        &ibe, i_cons, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    gen_emit_suspend_header(&ibe, i_ts, i_fr, &m->words[w + 1],
                            resume_slot, state, i_prev);
    _PyMethodJit_BeStoreU32At(
        &ibe, i_ts, (int64_t)offsetof(_PyThreadStateImpl, generator_return_kind),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)GENERATOR_YIELD));
    gen_terminate_direct_creturn(&ibe, w, i_val);

    /* Cold non-pinned generator consumer: YieldFrom.Delegated bails to cold,
     * otherwise (e.g. `for x in sub():`) uses Python consumer path. */
    MJBlockEmit npbe;
    _PyMethodJit_BeInit(&npbe, m, nonpinned_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef np_cons = _PyMethodJit_BeLoadFieldCached(
        &npbe, _PyMethodJit_BeFrame(&npbe), JIT_FIELD(Frame_previous),
        _PyJIT_REP_PTR, -1);
    _PyJitRef np_rpc = _PyMethodJit_BeLoadFieldCached(
        &npbe, np_cons, JIT_FIELD(Frame_return_pc), _PyJIT_REP_PTR, -1);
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
    _PyMethodCfg_SetJump(npbe.m, jit_block_id(npbe.bid), jit_block_id(py_cold_bid));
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
    _PyJitRef not_none = mj_emit_node(be, _PyJitB_val_NotNone(v), _PyJIT_REP_BOOL);
    return be_cmp_bool(be, _PyJIT_OP_arith_And, counted, not_none);
}

static _PyJitRef
gen_shared_yield_load_rslot(MJBlockEmit *be, const MJSharedYieldCtx *ctx)
{
    if (ctx->all_same_rslot) {
        return _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)ctx->first_rslot);
    }
    return mj_load_tpl(be, JIT_TPL_SLOT(ctx->rslot_tpl), _PyJIT_REP_I64);
}

static _PyJitRef
gen_shared_yield_load_state(MJBlockEmit *be, const MJSharedYieldCtx *ctx)
{
    if (ctx->all_same_state) {
        return _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                    (int64_t)(int8_t)ctx->first_state);
    }
    return mj_load_tpl(be, JIT_TPL_SLOT(ctx->state_tpl), _PyJIT_REP_I64);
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
        mj_store_tpl(&ebe, JIT_TPL_SLOT(0), v);
        mj_store_tpl(&ebe, JIT_TPL_SLOT(1),
            _PyMethodJit_BeConst(&ebe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->words[w + 1]));
        if (!ctx->all_same_rslot) {
            mj_store_tpl(&ebe, JIT_TPL_SLOT(ctx->rslot_tpl),
                _PyMethodJit_BeConst(&ebe, _PyJIT_REP_I64, (int64_t)resume_slot));
        }
        if (!ctx->all_same_state) {
            mj_store_tpl(&ebe, JIT_TPL_SLOT(ctx->state_tpl),
                _PyMethodJit_BeConst(&ebe, _PyJIT_REP_I64, (int64_t)(int8_t)state));
        }
        _PyMethodCfg_SetJump(ebe.m, jit_block_id(ebe.bid), jit_block_id(ctx->dispatch_bid));

        leaf_cold[i] = _PyMethodCfg_AddBlock(m, -1, 1).v;
        if (leaf_cold[i] < 0) {
            return -1;
        }
        MJBlockEmit lbe;
        _PyMethodJit_BeInit(&lbe, m, leaf_cold[i], w, MJ_FRAME_IP_PUBLISHED, NULL);
        _PyJitRef cv = mj_load_tpl(&lbe, JIT_TPL_SLOT(0), _PyJIT_REP_WORD);
        MJTermGenSuspend spec = {
            .word = w,
            .value = cv,
            .resume_slot = resume_slot,
            .state = state,
        };
        _PyMethodCfg_SetGenSuspend(m, jit_block_id(lbe.bid), &spec);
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
        &dbe, d_fr, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    _PyJitRef d_own = _PyMethodJit_BeLoadFieldCached(
        &dbe, d_cons, JIT_FIELD(Frame_owner), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&dbe, _PyJIT_OP_arith_Eq, d_own,
                     _PyMethodJit_BeConst(&dbe, _PyJIT_REP_I64,
                                          (int64_t)FRAME_OWNED_BY_THREAD),
                     ctx->not_thread_bid) < 0)
    {
        return -1;
    }
    _PyJitRef d_rslot = _PyMethodJit_BeLoadFieldCached(
        &dbe, d_cons, JIT_FIELD(Frame_return_slot), _PyJIT_REP_I64, -1);
    _PyJitRef d_old = _PyMethodJit_BeLoadFieldIndexed(
        &dbe, d_cons, d_rslot, JIT_FIELD(Frame_slots), _PyJIT_REP_WORD);
    _PyJitRef d_cnt = gen_shared_yield_is_nonnone_counted(&dbe, d_old);
    if (be_guard_cmp(&dbe, _PyJIT_OP_arith_Eq, d_cnt,
                     _PyMethodJit_BeConst(&dbe, _PyJIT_REP_BOOL, 0),
                     ctx->dec_bid) < 0)
    {
        return -1;
    }
    _PyMethodCfg_SetJump(dbe.m, jit_block_id(dbe.bid), jit_block_id(ctx->commit_bid));

    /* Cold Python-consumer path. */
    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, ctx->py_cold_bid, w0, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef p_fr = _PyMethodJit_BeFrame(&pbe);
    _PyJitRef p_cons = _PyMethodJit_BeLoadFieldCached(
        &pbe, p_fr, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    _PyJitRef p_rslot = _PyMethodJit_BeLoadFieldCached(
        &pbe, p_cons, JIT_FIELD(Frame_return_slot), _PyJIT_REP_I64, -1);
    _PyJitRef p_old = _PyMethodJit_BeLoadFieldIndexed(
        &pbe, p_cons, p_rslot, JIT_FIELD(Frame_slots), _PyJIT_REP_WORD);
    _PyJitRef p_cnt = gen_shared_yield_is_nonnone_counted(&pbe, p_old);
    if (be_guard_cmp(&pbe, _PyJIT_OP_arith_Eq, p_cnt,
                     _PyMethodJit_BeConst(&pbe, _PyJIT_REP_BOOL, 0),
                     ctx->dec_bid) < 0)
    {
        return -1;
    }
    _PyMethodCfg_SetJump(pbe.m, jit_block_id(pbe.bid), jit_block_id(ctx->commit_bid));

    /* Hot decref-old-slot path shared by dispatch_bid and py_cold_bid. */
    MJBlockEmit dec_be;
    _PyMethodJit_BeInit(&dec_be, m, ctx->dec_bid, w0, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef dec_fr = _PyMethodJit_BeFrame(&dec_be);
    _PyJitRef dec_cons = _PyMethodJit_BeLoadFieldCached(
        &dec_be, dec_fr, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    _PyJitRef dec_rslot = _PyMethodJit_BeLoadFieldCached(
        &dec_be, dec_cons, JIT_FIELD(Frame_return_slot), _PyJIT_REP_I64, -1);
    _PyJitRef dec_old = _PyMethodJit_BeLoadFieldIndexed(
        &dec_be, dec_cons, dec_rslot, JIT_FIELD(Frame_slots), _PyJIT_REP_WORD);
    _PyJitRef dec_obj = mj_emit_node(&dec_be, _PyJitB_val_AsObject(dec_old), _PyJIT_REP_PTR);
    if (gen_emit_dec_refcnt_if_gt1_imm(&dec_be, dec_obj, ctx->commit_bid,
                                       ctx->cold_dispatch_bid) < 0)
    {
        return -1;
    }
    _PyMethodCfg_SetJump(dec_be.m, jit_block_id(dec_be.bid), jit_block_id(ctx->commit_bid));

    /* Shared hot commit + dispatch block. */
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, ctx->commit_bid, w0, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef c_ts = _PyMethodJit_BeThread(&cbe);
    _PyJitRef c_fr = _PyMethodJit_BeFrame(&cbe);
    _PyJitRef c_cons = _PyMethodJit_BeLoadFieldCached(
        &cbe, c_fr, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    _PyJitRef c_rslot = _PyMethodJit_BeLoadFieldCached(
        &cbe, c_cons, JIT_FIELD(Frame_return_slot), _PyJIT_REP_I64, -1);
    _PyJitRef c_val = mj_load_tpl(&cbe, JIT_TPL_SLOT(0), _PyJIT_REP_WORD);
    _PyJitRef c_npc = mj_load_tpl(&cbe, JIT_TPL_SLOT(1), _PyJIT_REP_PTR);
    _PyJitRef c_rs = gen_shared_yield_load_rslot(&cbe, ctx);
    _PyJitRef c_st = gen_shared_yield_load_state(&cbe, ctx);
    _PyMethodJit_BeInitFieldIndexed(
        &cbe, c_cons, c_rslot, JIT_FIELD(Frame_slots), c_val);
    gen_emit_suspend_header_dyn(&cbe, c_ts, c_fr, c_npc, c_rs, c_st, c_cons);
    _PyJitRef c_rpc = _PyMethodJit_BeLoadFieldCached(
        &cbe, c_cons, JIT_FIELD(Frame_return_pc), _PyJIT_REP_PTR, -1);
    _PyMethodCfg_SetExitDispatch(m, jit_block_id(cbe.bid), c_cons, c_rpc, 0);
    return 0;
}

static int
gen_emit_shared_yield_nonthread_blocks(MJMethod *m, const MJSharedYieldCtx *ctx)
{
    uint32_t w0 = ctx->w0;

    /* Shared non-thread path (pinned C drain; INTERPRETER and non-pinned branch out). */
    assert((m->code->co_flags & CO_ASYNC_GENERATOR) == 0);
    MJBlockEmit nbe;
    _PyMethodJit_BeInit(&nbe, m, ctx->not_thread_bid, w0, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef n_ts = _PyMethodJit_BeThread(&nbe);
    _PyJitRef n_fr = _PyMethodJit_BeFrame(&nbe);
    _PyJitRef n_cons = _PyMethodJit_BeLoadFieldCached(
        &nbe, n_fr, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    _PyJitRef n_own = _PyMethodJit_BeLoadFieldCached(
        &nbe, n_cons, JIT_FIELD(Frame_owner), _PyJIT_REP_I64, -1);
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
        &nbe, n_cons, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    _PyJitRef n_eown = _PyMethodJit_BeLoadFieldCached(
        &nbe, n_entry, JIT_FIELD(Frame_owner), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&nbe, _PyJIT_OP_arith_Eq, n_eown,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64,
                                          (int64_t)FRAME_OWNED_BY_INTERPRETER),
                     ctx->cold_dispatch_bid) < 0)
    {
        return -1;
    }
    _PyJitRef n_rpc = _PyMethodJit_BeLoadFieldCached(
        &nbe, n_cons, JIT_FIELD(Frame_return_pc), _PyJIT_REP_PTR, -1);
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
        &nbe, n_cons, JIT_FIELD(Frame_executable), _PyJIT_REP_PTR, -1);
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
        &nbe, n_cons, JIT_FIELD(Frame_flags), _PyJIT_REP_I64, -1);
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
    _PyJitRef n_npc = mj_load_tpl(&nbe, JIT_TPL_SLOT(1), _PyJIT_REP_PTR);
    _PyJitRef n_rs = gen_shared_yield_load_rslot(&nbe, ctx);
    _PyJitRef n_st = gen_shared_yield_load_state(&nbe, ctx);
    gen_emit_suspend_header_dyn(&nbe, n_ts, n_fr, n_npc, n_rs, n_st, n_cons);
    _PyMethodJit_BeStoreAtOff(
        &nbe, n_entry, (int64_t)offsetof(_PyInterpreterFrame, slots), n_fr);
    _PyMethodJit_BeStoreU32At(
        &nbe, n_ts, (int64_t)offsetof(_PyThreadStateImpl, generator_return_kind),
        _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64, (int64_t)GENERATOR_YIELD));
    _PyJitRef n_val = mj_load_tpl(&nbe, JIT_TPL_SLOT(0), _PyJIT_REP_WORD);
    gen_terminate_direct_creturn(&nbe, w0, n_val);

    /* Direct C consumer (FRAME_OWNED_BY_INTERPRETER). */
    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, ctx->interp_bid, w0, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef i_ts = _PyMethodJit_BeThread(&ibe);
    _PyJitRef i_fr = _PyMethodJit_BeFrame(&ibe);
    _PyJitRef i_val = mj_load_tpl(&ibe, JIT_TPL_SLOT(0), _PyJIT_REP_WORD);
    _PyJitRef i_npc = mj_load_tpl(&ibe, JIT_TPL_SLOT(1), _PyJIT_REP_PTR);
    _PyJitRef i_rs = gen_shared_yield_load_rslot(&ibe, ctx);
    _PyJitRef i_st = gen_shared_yield_load_state(&ibe, ctx);
    _PyJitRef i_cons = _PyMethodJit_BeLoadFieldCached(
        &ibe, i_fr, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    _PyJitRef i_prev = _PyMethodJit_BeLoadFieldCached(
        &ibe, i_cons, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    gen_emit_suspend_header_dyn(&ibe, i_ts, i_fr, i_npc, i_rs, i_st, i_prev);
    _PyMethodJit_BeStoreU32At(
        &ibe, i_ts, (int64_t)offsetof(_PyThreadStateImpl, generator_return_kind),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)GENERATOR_YIELD));
    gen_terminate_direct_creturn(&ibe, w0, i_val);

    /* Cold non-pinned generator consumer. */
    MJBlockEmit npbe;
    _PyMethodJit_BeInit(&npbe, m, ctx->nonpinned_bid, w0, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef np_cons = _PyMethodJit_BeLoadFieldCached(
        &npbe, _PyMethodJit_BeFrame(&npbe), JIT_FIELD(Frame_previous),
        _PyJIT_REP_PTR, -1);
    _PyJitRef np_rpc = _PyMethodJit_BeLoadFieldCached(
        &npbe, np_cons, JIT_FIELD(Frame_return_pc), _PyJIT_REP_PTR, -1);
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
    _PyMethodCfg_SetJump(npbe.m, jit_block_id(npbe.bid), jit_block_id(ctx->py_cold_bid));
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
            ? _PyMethodCfg_AddBlock(m, -1, 1).v
            : leaf_cold[count - 1];
        if (next_cold < 0) {
            return -1;
        }
        MJBlockEmit cdbe;
        _PyMethodJit_BeInit(&cdbe, m, cur_cold, ywords[i], MJ_FRAME_IP_PUBLISHED, NULL);
        _PyJitRef cd_npc = mj_load_tpl(&cdbe, JIT_TPL_SLOT(1), _PyJIT_REP_PTR);
        _PyJitRef want_npc = _PyMethodJit_BeConst(
            &cdbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->words[ywords[i] + 1]);
        _PyJitRef eq = be_cmp_bool(&cdbe, _PyJIT_OP_arith_Eq, cd_npc, want_npc);
        _PyMethodCfg_SetBranch(m, jit_block_id(cdbe.bid), eq,
                               jit_block_id(leaf_cold[i]),
                               jit_block_id(next_cold));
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
    assert((m->code->co_flags & CO_ASYNC_GENERATOR) == 0);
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
    if (m->plan.max_tpl_slots < need_tpl) {
        m->plan.max_tpl_slots = need_tpl;
    }

    ctx.dispatch_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    ctx.dec_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    ctx.commit_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    ctx.not_thread_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    ctx.interp_bid = _PyMethodCfg_AddBlock(m, -1, ctx.is_coro ? 0 : 1).v;
    ctx.py_cold_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    ctx.nonpinned_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    ctx.cold_dispatch_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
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
/* Inline fast path for direct `yield x` (`Yield.Ordinary`, FRAME_SUSPENDED)
 * inside a CO_ASYNC_GENERATOR entered via in-evaluator Send.AsyncGen.
 * Completes the consumer's Send window, clears ag_async_step/ag_running_async,
 * closes the completed PyAsyncGenASend via own.CloseCompletedReceiver (plus
 * V67 finalizer check), and dispatches straight to the consumer's `done_w`.
 * When ag_async_step == NULL (C consumer), returns directly to C. */
/* Emit the commit, receiver-close, finalizer-drain, dispatch, and C-consumer
 * blocks for async-generator Yield.Value (split out of gen_emit_async_yield_fast). */
static int
gen_emit_async_yield_commit(MJMethod *m, uint32_t w, uint16_t resume_slot,
                            int32_t commit_bid, int32_t close_asend_bid,
                            int32_t drain_bid, int32_t dispatch_bid,
                            int32_t interp_bid, int32_t cold_bid)
{
    /* Commit: clear send.receiver, publish yielded value, suspend gen, close
     * asend state & ag_running_async, then close asend and dispatch done_w. */
    MJBlockEmit cmbe;
    _PyMethodJit_BeInit(&cmbe, m, commit_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef cm_ts = _PyMethodJit_BeThread(&cmbe);
    _PyJitRef cm_fr = _PyMethodJit_BeFrame(&cmbe);
    _PyJitRef cm_gen = gen_from_frame(&cmbe, cm_fr);
    _PyJitRef cm_cons = _PyMethodJit_BeLoadFieldCached(
        &cmbe, cm_fr, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    _PyJitRef cm_val = mj_load_tpl(&cmbe, JIT_TPL_SLOT(0), _PyJIT_REP_WORD);
    _PyJitRef cm_asend = mj_load_tpl(&cmbe, JIT_TPL_SLOT(1), _PyJIT_REP_PTR);
    _PyJitRef cm_sw = mj_load_tpl(&cmbe, JIT_TPL_SLOT(2), _PyJIT_REP_I64);
    _PyJitRef cm_rcv = gen_extract_ir_field(&cmbe, cm_sw, 28);
    _PyJitRef cm_dst = gen_extract_ir_field(&cmbe, cm_sw, 16);
    _PyMethodJit_BeInitFieldIndexed(
        &cmbe, cm_cons, cm_rcv, JIT_FIELD(Frame_slots),
        _PyMethodJit_BeConst(&cmbe, _PyJIT_REP_WORD, 0));
    _PyMethodJit_BeInitFieldIndexed(
        &cmbe, cm_cons, cm_dst, JIT_FIELD(Frame_slots), cm_val);
    gen_emit_suspend_header(&cmbe, cm_ts, cm_fr, &m->words[w + 1],
                            resume_slot, (uint16_t)FRAME_SUSPENDED, cm_cons);
    gen_store_u8_at(&cmbe, cm_asend,
                    (int64_t)offsetof(PyAsyncGenASend, ags_state),
                    (int64_t)AWAITABLE_STATE_CLOSED);
    gen_store_u8_at(&cmbe, cm_gen,
                    (int64_t)offsetof(PyAsyncGenObject, ag_running_async), 0);
    _PyJitRef cm_site = _PyMethodJit_BeLoadFieldCached(
        &cmbe, cm_cons, JIT_FIELD(Frame_instr_ptr), _PyJIT_REP_PTR, -1);
    _PyJitRef disp_w = be_arith_i64(
        &cmbe, _PyJIT_OP_arith_Shr, cm_sw,
        _PyMethodJit_BeConst(&cmbe, _PyJIT_REP_I64, 52));
    _PyJitRef disp_b = be_arith_i64(
        &cmbe, _PyJIT_OP_arith_Add,
        be_arith_i64(&cmbe, _PyJIT_OP_arith_Shl, disp_w,
                     _PyMethodJit_BeConst(&cmbe, _PyJIT_REP_I64, 3)),
        _PyMethodJit_BeConst(&cmbe, _PyJIT_REP_I64, 8));
    _PyJitRef after = mj_emit_node(
        &cmbe, _PyJitB_arith_Add(cm_site, disp_b), _PyJIT_REP_PTR);
    _PyMethodJit_BeInitField(&cmbe, cm_cons, JIT_FIELD(Frame_return_pc), -1,
                             after);

    /* Close asend: refcnt > 1 decrements inline; refcnt == 1 (common async-for
     * case) recycles through own.CloseCompletedReceiver in close_asend_bid. */
    int64_t rc_off = (int64_t)offsetof(PyObject, ob_refcnt);
    _PyJitRef a_rc = _PyMethodJit_BeLoadU32At(&cmbe, cm_asend, rc_off);
    _PyJitRef a_rc_m2 = be_arith_i64(
        &cmbe, _PyJIT_OP_arith_Sub, a_rc,
        _PyMethodJit_BeConst(&cmbe, _PyJIT_REP_I64, 2));
    if (be_guard_cmp(&cmbe, _PyJIT_OP_arith_LtU, a_rc_m2,
                     _PyMethodJit_BeConst(&cmbe, _PyJIT_REP_I64,
                                          (int64_t)0x7FFFFFFEu),
                     close_asend_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreU32At(
        &cmbe, cm_asend, rc_off,
        be_arith_i64(&cmbe, _PyJIT_OP_arith_Sub, a_rc,
                     _PyMethodJit_BeConst(&cmbe, _PyJIT_REP_I64, 1)));
    gen_emit_dec_reftotal(&cmbe, cm_ts);
    _PyMethodJit_BeInitField(&cmbe, cm_cons, JIT_FIELD(Frame_instr_ptr), -1,
                             after);
    _PyMethodCfg_SetExitDispatch(m, jit_block_id(cmbe.bid), cm_cons, after, 0);

    /* Hot refcnt == 1 close path: own.CloseCompletedReceiver hits the
     * no-reentry freelist fast path in _PyGen_TryCloseClearedNoReentry. */
    MJBlockEmit cabe;
    _PyMethodJit_BeInit(&cabe, m, close_asend_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef ca_ts = _PyMethodJit_BeThread(&cabe);
    _PyJitRef ca_asend = mj_load_tpl(&cabe, JIT_TPL_SLOT(1), _PyJIT_REP_PTR);
    (void)mj_emit_node(&cabe, _PyJitB_frame_MarkDeparture(), _PyJIT_REP_NONE);
    _PyJitRef ca_asend_w = mj_emit_node(
        &cabe, _PyJitB_val_FromObject(ca_asend), _PyJIT_REP_WORD);
    (void)mj_emit_node(
        &cabe, _PyJitB_own_CloseCompletedReceiver(ca_asend_w), _PyJIT_REP_NONE);
    _PyJitRef brk = _PyMethodJit_BeLoadFieldCached(
        &cabe, ca_ts, JIT_FIELD(Thread_eval_breaker), _PyJIT_REP_I64, -1);
    _PyJitRef pend = be_arith_i64(
        &cabe, _PyJIT_OP_arith_And, brk,
        _PyMethodJit_BeConst(&cabe, _PyJIT_REP_I64,
                             (int64_t)_PY_FINALIZERS_PENDING_BIT));
    if (be_guard_cmp(&cabe, _PyJIT_OP_arith_Eq, pend,
                     _PyMethodJit_BeConst(&cabe, _PyJIT_REP_I64, 0),
                     drain_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(cabe.m, jit_block_id(cabe.bid),
                         jit_block_id(dispatch_bid));

    MJBlockEmit drbe;
    _PyMethodJit_BeInit(&drbe, m, drain_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    (void)mj_emit_node(
        &drbe, _PyJitB_frame_DrainFinalizers(_PyMethodJit_BeThread(&drbe)),
        _PyJIT_REP_NONE);
    _PyMethodCfg_SetJump(drbe.m, jit_block_id(drbe.bid),
                         jit_block_id(dispatch_bid));

    MJBlockEmit dpbe;
    _PyMethodJit_BeInit(&dpbe, m, dispatch_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef dp_cons = _PyMethodJit_BeLoadFieldCached(
        &dpbe, _PyMethodJit_BeThread(&dpbe), JIT_FIELD(Thread_current_frame),
        _PyJIT_REP_PTR, -1);
    _PyJitRef dp_pc = _PyMethodJit_BeLoadFieldCached(
        &dpbe, dp_cons, JIT_FIELD(Frame_return_pc), _PyJIT_REP_PTR, -1);
    _PyMethodJit_BeInitField(&dpbe, dp_cons, JIT_FIELD(Frame_instr_ptr), -1,
                             dp_pc);
    _PyMethodCfg_SetExitDispatch(m, jit_block_id(dpbe.bid), dp_cons, dp_pc, 0);

    /* Cold C-consumer path when ag_async_step == NULL (e.g. athrow/aclose or
     * direct asend.send() from C). */
    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, interp_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef i_ts = _PyMethodJit_BeThread(&ibe);
    _PyJitRef i_fr = _PyMethodJit_BeFrame(&ibe);
    _PyJitRef i_cons = _PyMethodJit_BeLoadFieldCached(
        &ibe, i_fr, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    _PyJitRef i_own = _PyMethodJit_BeLoadFieldCached(
        &ibe, i_cons, JIT_FIELD(Frame_owner), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&ibe, _PyJIT_OP_arith_Eq, i_own,
                     _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64,
                                          (int64_t)FRAME_OWNED_BY_INTERPRETER),
                     cold_bid) < 0) {
        return -1;
    }
    _PyJitRef i_prev = _PyMethodJit_BeLoadFieldCached(
        &ibe, i_cons, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    gen_emit_suspend_header(&ibe, i_ts, i_fr, &m->words[w + 1],
                            resume_slot, (uint16_t)FRAME_SUSPENDED, i_prev);
    _PyMethodJit_BeStoreU32At(
        &ibe, i_ts, (int64_t)offsetof(_PyThreadStateImpl, generator_return_kind),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)GENERATOR_YIELD));
    _PyJitRef i_val = mj_load_tpl(&ibe, JIT_TPL_SLOT(0), _PyJIT_REP_WORD);
    gen_terminate_direct_creturn(&ibe, w, i_val);
    return 0;
}

static int
gen_emit_async_yield_fast(MJMethod *m, uint32_t w, MJBlockEmit *be,
                          _PyJitRef v, uint16_t resume_slot, int32_t cold_bid)
{
    static_assert(sizeof(_PyInstr) == 8, "async_yield assumes 8-byte _PyInstr");
    static_assert(sizeof(((_PyThreadStateImpl *)0)->generator_return_kind) == 4,
                  "async_yield assumes 4-byte generator_return_kind");
    static_assert(_PyCode_OBSERVED_MARK == ((uintptr_t)1 << 63),
                  "async_yield assumes OBSERVED_MARK is bit 63");
    if (m->plan.max_tpl_slots < 4) {
        m->plan.max_tpl_slots = 4;
    }

    int32_t interp_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t check_dst_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t dec_dst_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t commit_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t close_asend_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t drain_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t dispatch_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (interp_bid < 0 || check_dst_bid < 0 || dec_dst_bid < 0 ||
        commit_bid < 0 || close_asend_bid < 0 || drain_bid < 0 ||
        dispatch_bid < 0)
    {
        return -1;
    }

    mj_store_tpl(be, JIT_TPL_SLOT(0), v);

    _PyJitRef tstate = _PyMethodJit_BeThread(be);
    _PyJitRef frame = _PyMethodJit_BeFrame(be);
    _PyJitRef zero_p = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0);
    _PyJitRef zero_i = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0);
    _PyJitRef last_prof = _PyMethodJit_BeLoadAtOff(
        be, tstate, (int64_t)offsetof(PyThreadState, last_profiled_frame),
        _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, last_prof, frame, cold_bid) < 0) {
        return -1;
    }
    _PyJitRef gen = gen_from_frame(be, frame);
    /* Bail to _PyMethodJit_SuspendGenerator when an unelided
     * INTRINSIC_ASYNC_GEN_WRAP wrapped the yielded value so it gets unwrapped. */
    _PyJitRef ywrap = _PyMethodJit_BeLoadU8At(
        be, gen, (int64_t)offsetof(PyAsyncGenObject, ag_yield_wrapped));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ywrap, zero_i, cold_bid) < 0) {
        return -1;
    }
    _PyJitRef asend = _PyMethodJit_BeLoadAtOff(
        be, gen, (int64_t)_PyGen_ASYNC_STEP_OFFSET, _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, asend, zero_p, interp_bid) < 0) {
        return -1;
    }
    mj_store_tpl(be, JIT_TPL_SLOT(1), asend);

    _PyJitRef cons = _PyMethodJit_BeLoadFieldCached(
        be, frame, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    _PyJitRef p_code = _PyMethodJit_BeLoadFieldCached(
        be, cons, JIT_FIELD(Frame_executable), _PyJIT_REP_PTR, -1);
    _PyJitRef p_iv = _PyMethodJit_BeLoadAtOff(
        be, p_code, (int64_t)offsetof(PyCodeObject, _co_instrumentation_version),
        _PyJIT_REP_I64);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Le, zero_i, p_iv, cold_bid) < 0) {
        return -1;
    }
    /* Guard asend->ags_sendval == NULL and Py_REFCNT(gen) > 1 so closing
     * asend cannot invoke Python finalizers or deallocate gen. */
    _PyJitRef sendval = _PyMethodJit_BeLoadAtOff(
        be, asend, (int64_t)offsetof(PyAsyncGenASend, ags_sendval),
        _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, sendval, zero_p, cold_bid) < 0) {
        return -1;
    }
    _PyJitRef gen_rc = _PyMethodJit_BeLoadU32At(
        be, gen, (int64_t)offsetof(PyObject, ob_refcnt));
    _PyJitRef gen_rc_m2 = be_arith_i64(
        be, _PyJIT_OP_arith_Sub, gen_rc,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 2));
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, gen_rc_m2,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)0x7FFFFFFEu),
                     cold_bid) < 0) {
        return -1;
    }

    _PyJitRef site = _PyMethodJit_BeLoadFieldCached(
        be, cons, JIT_FIELD(Frame_instr_ptr), _PyJIT_REP_PTR, -1);
    _PyJitRef sw = _PyMethodJit_BeLoadAtOff(be, site, 0, _PyJIT_REP_I64);
    mj_store_tpl(be, JIT_TPL_SLOT(2), sw);
    _PyJitRef rcv_slot = gen_extract_ir_field(be, sw, 28);
    _PyJitRef dst_slot = gen_extract_ir_field(be, sw, 16);
    _PyJitRef asend_w = mj_emit_node(be, _PyJitB_val_FromObject(asend),
                                     _PyJIT_REP_WORD);
    _PyJitRef s0 = _PyMethodJit_BeLoadFieldIndexed(
        be, cons, rcv_slot, JIT_FIELD(Frame_slots), _PyJIT_REP_WORD);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, s0, asend_w, cold_bid) < 0) {
        return -1;
    }
    _PyJitRef cur_slot = be_arith_i64(
        be, _PyJIT_OP_arith_Add, rcv_slot,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyJitRef s1 = _PyMethodJit_BeLoadFieldIndexed(
        be, cons, cur_slot, JIT_FIELD(Frame_slots), _PyJIT_REP_WORD);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, s1,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0),
                     cold_bid) < 0) {
        return -1;
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, dst_slot, rcv_slot,
                     check_dst_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(commit_bid));

    /* Check old consumer dst_slot when dst_slot != rcv_slot. */
    MJBlockEmit cdbe;
    _PyMethodJit_BeInit(&cdbe, m, check_dst_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef cd_cons = _PyMethodJit_BeLoadFieldCached(
        &cdbe, _PyMethodJit_BeFrame(&cdbe), JIT_FIELD(Frame_previous),
        _PyJIT_REP_PTR, -1);
    _PyJitRef cd_sw = mj_load_tpl(&cdbe, JIT_TPL_SLOT(2), _PyJIT_REP_I64);
    _PyJitRef cd_dst = gen_extract_ir_field(&cdbe, cd_sw, 16);
    _PyJitRef old_dst = _PyMethodJit_BeLoadFieldIndexed(
        &cdbe, cd_cons, cd_dst, JIT_FIELD(Frame_slots), _PyJIT_REP_WORD);
    mj_store_tpl(&cdbe, JIT_TPL_SLOT(3), old_dst);
    _PyJitRef old_cnt = gen_emit_is_counted_word(&cdbe, old_dst);
    if (be_guard_cmp(&cdbe, _PyJIT_OP_arith_Eq, old_cnt,
                     _PyMethodJit_BeConst(&cdbe, _PyJIT_REP_BOOL, 0),
                     dec_dst_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(cdbe.m, jit_block_id(cdbe.bid), jit_block_id(commit_bid));

    /* Inline decrement old_dst when refcnt > 1 (or immortal); refcnt == 1 bails
     * to cold_bid before any state mutation. */
    MJBlockEmit ddbe;
    _PyMethodJit_BeInit(&ddbe, m, dec_dst_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef dd_old = mj_load_tpl(&ddbe, JIT_TPL_SLOT(3), _PyJIT_REP_WORD);
    _PyJitRef dd_obj = mj_emit_node(&ddbe, _PyJitB_val_AsObject(dd_old),
                                    _PyJIT_REP_PTR);
    if (gen_emit_dec_refcnt_if_gt1_imm(&ddbe, dd_obj, commit_bid,
                                       cold_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(ddbe.m, jit_block_id(ddbe.bid), jit_block_id(commit_bid));

    return gen_emit_async_yield_commit(m, w, resume_slot, commit_bid,
                                       close_asend_bid, drain_bid,
                                       dispatch_bid, interp_bid, cold_bid);
}
#endif

int
_PyMethodLower_ExpandYield(MJMethod *m, uint32_t w)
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
    if (!_PyMethodCfg_IsCold(m, jit_block_id(entry_bid))) {
        if ((m->code->co_flags & CO_ASYNC_GENERATOR) != 0) {
            if (state == FRAME_SUSPENDED) {
                int32_t cold_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
                if (cold_bid < 0) {
                    return -1;
                }
                if (gen_emit_async_yield_fast(m, w, &be, v, resume_slot,
                                              cold_bid) < 0) {
                    return -1;
                }
                MJBlockEmit cold_be;
                _PyMethodJit_BeInit(&cold_be, m, cold_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
                _PyJitRef cv = mj_load_tpl(&cold_be, JIT_TPL_SLOT(0), _PyJIT_REP_WORD);
                MJTermGenSuspend spec = {
                    .word = w,
                    .value = cv,
                    .resume_slot = resume_slot,
                    .state = state,
                };
                _PyMethodCfg_SetGenSuspend(m, jit_block_id(cold_be.bid), &spec);
                return m->failed ? -1 : 0;
            }
            /* Delegated await (FRAME_SUSPENDED_YIELD_FROM) inside an async
             * generator must not use the sync-generator/coroutine fast path
             * (which takes the gi_drain_pinned shortcut and skips async
             * wrapped-value unwrapping); route directly to
             * _PyMethodJit_SuspendGenerator. */
            MJTermGenSuspend spec = {
                .word = w,
                .value = v,
                .resume_slot = resume_slot,
                .state = state,
            };
            _PyMethodCfg_SetGenSuspend(m, jit_block_id(be.bid), &spec);
            return m->failed ? -1 : 0;
        }
        if (m->plan.max_tpl_slots < 1) {
            m->plan.max_tpl_slots = 1;
        }
        int is_coro = (m->code->co_flags & CO_COROUTINE) != 0;
        int32_t cold_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        int32_t dec_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        int32_t commit_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        int32_t py_cold_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        int32_t not_thread_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        if (cold_bid < 0 || dec_bid < 0 || commit_bid < 0 ||
            py_cold_bid < 0 || not_thread_bid < 0) {
            return -1;
        }
        mj_store_tpl(&be, JIT_TPL_SLOT(0), v);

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
            &be, frame, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
        _PyJitRef owner = _PyMethodJit_BeLoadFieldCached(
            &be, consumer, JIT_FIELD(Frame_owner), _PyJIT_REP_I64, -1);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, owner,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_I64,
                                              (int64_t)FRAME_OWNED_BY_THREAD),
                         not_thread_bid) < 0) {
            return -1;
        }
        _PyJitRef rslot = _PyMethodJit_BeLoadFieldCached(
            &be, consumer, JIT_FIELD(Frame_return_slot), _PyJIT_REP_I64, -1);
        _PyJitRef old_v = _PyMethodJit_BeLoadFieldIndexed(
            &be, consumer, rslot, JIT_FIELD(Frame_slots), _PyJIT_REP_WORD);
        _PyJitRef is_cnt = gen_emit_is_counted_word(&be, old_v);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, is_cnt,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_BOOL, 0),
                         dec_bid) < 0) {
            return -1;
        }
        _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(commit_bid));

        if (gen_emit_yield_py_shared(m, w, resume_slot, state,
                                     py_cold_bid, dec_bid, commit_bid,
                                     cold_bid) < 0 ||
            gen_emit_yield_nonthread(m, w, resume_slot, state, is_coro,
                                     not_thread_bid, py_cold_bid, cold_bid) < 0) {
            return -1;
        }

        MJBlockEmit cold_be;
        _PyMethodJit_BeInit(&cold_be, m, cold_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
        _PyJitRef cv = mj_load_tpl(&cold_be, JIT_TPL_SLOT(0), _PyJIT_REP_WORD);
        MJTermGenSuspend spec = {
            .word = w,
            .value = cv,
            .resume_slot = resume_slot,
            .state = state,
        };
        _PyMethodCfg_SetGenSuspend(m, jit_block_id(cold_be.bid), &spec);
        return m->failed ? -1 : 0;
    }
#endif

    MJTermGenSuspend spec = {
        .word = w,
        .value = v,
        .resume_slot = resume_slot,
        .state = state,
    };
    _PyMethodCfg_SetGenSuspend(m, jit_block_id(be.bid), &spec);
    return m->failed ? -1 : 0;
}

#if !defined(Py_GIL_DISABLED) && !defined(Py_TRACE_REFS) && !defined(WITH_DTRACE)
static int
gen_emit_check_consumer_rcv(MJBlockEmit *be, _PyJitRef cons, _PyJitRef sw,
                            _PyJitRef gen, int32_t cold_bid)
{
    _PyJitRef rcv = gen_extract_ir_field(be, sw, 28);
    _PyJitRef s0 = _PyMethodJit_BeLoadFieldIndexed(
        be, cons, rcv, JIT_FIELD(Frame_slots), _PyJIT_REP_WORD);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, s0, gen, cold_bid) < 0) {
        return -1;
    }
    _PyJitRef rcv1 = be_arith_i64(
        be, _PyJIT_OP_arith_Add, rcv,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyJitRef s1 = _PyMethodJit_BeLoadFieldIndexed(
        be, cons, rcv1, JIT_FIELD(Frame_slots), _PyJIT_REP_WORD);
    return be_guard_cmp(be, _PyJIT_OP_arith_Eq, s1,
                        _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0),
                        cold_bid);
}

static int
gen_emit_return_phase1(MJMethod *m, uint32_t w, MJBlockEmit *be,
                       int is_coro, int32_t clear_bid, int32_t cold_bid)
{
    int32_t interp_tag_bid = is_coro ? _PyMethodCfg_AddBlock(m, -1, 0).v : -1;
    int32_t send_tag_bid = is_coro ? -1 : _PyMethodCfg_AddBlock(m, -1, 1).v;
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
        be, frame, JIT_FIELD(Frame_frame_obj), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, fobj, zero_p, cold_bid) < 0) {
        return -1;
    }
    _PyJitRef flags = _PyMethodJit_BeLoadFieldCached(
        be, frame, JIT_FIELD(Frame_flags), _PyJIT_REP_I64, -1);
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
        be, frame, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    _PyJitRef owner = _PyMethodJit_BeLoadFieldCached(
        be, consumer, JIT_FIELD(Frame_owner), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, owner,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)FRAME_OWNED_BY_INTERPRETER),
                     is_coro ? interp_tag_bid : cold_bid) < 0) {
        return -1;
    }
    _PyJitRef p_code = _PyMethodJit_BeLoadFieldCached(
        be, consumer, JIT_FIELD(Frame_executable), _PyJIT_REP_PTR, -1);
    _PyJitRef p_iv = _PyMethodJit_BeLoadAtOff(
        be, p_code, (int64_t)offsetof(PyCodeObject, _co_instrumentation_version),
        _PyJIT_REP_I64);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Le, zero_i, p_iv, cold_bid) < 0) {
        return -1;
    }
    _PyJitRef site = _PyMethodJit_BeLoadFieldCached(
        be, consumer, JIT_FIELD(Frame_instr_ptr), _PyJIT_REP_PTR, -1);
    _PyJitRef sw = _PyMethodJit_BeLoadAtOff(be, site, 0, _PyJIT_REP_I64);
    mj_store_tpl(be, JIT_TPL_SLOT(2), sw);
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
        _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(clear_bid));

        /* tpl[2] == 0 tags INTERPRETER (Send.Gen sw has non-zero handler). */
        MJBlockEmit itbe;
        _PyMethodJit_BeInit(&itbe, m, interp_tag_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
        mj_store_tpl(&itbe, JIT_TPL_SLOT(2), _PyMethodJit_BeConst(&itbe, _PyJIT_REP_I64, 0));
        _PyMethodCfg_SetJump(itbe.m, jit_block_id(itbe.bid), jit_block_id(clear_bid));
        return 0;
    }

    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, h,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)ROP_HANDLER_ForIter_Gen),
                     send_tag_bid) < 0) {
        return -1;
    }
    _PyJitRef f_val = mj_load_tpl(be, JIT_TPL_SLOT(0), _PyJIT_REP_WORD);
    MJIntrinsicSinkCtx sctx = { .be = be, .fallback_bid = cold_bid };
    _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
    _PyJitRef f_unc = _PyJitEmit_IsUncounted(&sink, f_val);
    if (_PyMethodJit_BeEmitGuard(be, f_unc, cold_bid) < 0) {
        return -1;
    }
    mj_store_tpl(be, JIT_TPL_SLOT(1), _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 2));
    if (gen_emit_check_consumer_rcv(be, consumer, sw, gen, cold_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(clear_bid));

    /* Cold Send.Gen consumer for non-coroutine generator. */
    MJBlockEmit stbe;
    _PyMethodJit_BeInit(&stbe, m, send_tag_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef s_fr = _PyMethodJit_BeFrame(&stbe);
    _PyJitRef s_cons = _PyMethodJit_BeLoadFieldCached(
        &stbe, s_fr, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
    _PyJitRef s_sw = mj_load_tpl(&stbe, JIT_TPL_SLOT(2), _PyJIT_REP_I64);
    _PyJitRef s_h = be_arith_i64(
        &stbe, _PyJIT_OP_arith_And, s_sw,
        _PyMethodJit_BeConst(&stbe, _PyJIT_REP_I64, (int64_t)IR_HANDLER_MASK));
    if (be_guard_cmp(&stbe, _PyJIT_OP_arith_Eq, s_h,
                     _PyMethodJit_BeConst(&stbe, _PyJIT_REP_I64,
                                          (int64_t)ROP_HANDLER_Send_Gen),
                     cold_bid) < 0) {
        return -1;
    }
    mj_store_tpl(&stbe, JIT_TPL_SLOT(1), _PyMethodJit_BeConst(&stbe, _PyJIT_REP_I64, 1));
    if (gen_emit_check_consumer_rcv(&stbe, s_cons, s_sw,
                                    gen_from_frame(&stbe, s_fr),
                                    cold_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(stbe.m, jit_block_id(stbe.bid), jit_block_id(clear_bid));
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
        int32_t dec_bid = _PyMethodCfg_AddBlock(m, -1, (uint8_t)dec_cold).v;
        int32_t zero_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        if (dec_bid < 0 || zero_bid < 0) {
            return -1;
        }
        _PyJitRef sv = _PyMethodJit_BeLoadHome(cbe, (int)s);
        _PyJitRef is_cnt = gen_emit_is_counted_word(cbe, sv);
        _PyMethodCfg_SetBranch(cbe->m, jit_block_id(cbe->bid), is_cnt,
                               jit_block_id(dec_bid), jit_block_id(zero_bid));

        MJBlockEmit dbe;
        _PyMethodJit_BeInit(&dbe, m, dec_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
        _PyJitRef dv = _PyMethodJit_BeLoadHome(&dbe, (int)s);
        _PyJitRef dobj = mj_emit_node(&dbe, _PyJitB_val_AsObject(dv), _PyJIT_REP_PTR);
        if (gen_emit_dec_refcnt_if_gt1(&dbe, dobj, cold_bid) < 0) {
            return -1;
        }
        _PyMethodCfg_SetJump(dbe.m, jit_block_id(dbe.bid), jit_block_id(zero_bid));

        _PyMethodJit_BeInit(cbe, m, zero_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
        _PyMethodJit_BeStoreHome(
            cbe, (int)s, _PyMethodJit_BeConst(cbe, _PyJIT_REP_WORD, 0));
    }

    /* Clear dying->f_funcobj (bail if NULL or refcnt <= 1). */
    _PyJitRef fr = _PyMethodJit_BeFrame(cbe);
    _PyJitRef fn = _PyMethodJit_BeLoadFieldCached(
        cbe, fr, JIT_FIELD(Frame_funcobj), _PyJIT_REP_PTR, -1);
    _PyJitRef zero_p = _PyMethodJit_BeConst(cbe, _PyJIT_REP_PTR, 0);
    if (be_guard_cmp(cbe, _PyJIT_OP_arith_Ne, fn, zero_p, cold_bid) < 0 ||
        gen_emit_dec_refcnt_if_gt1(cbe, fn, cold_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeInitField(cbe, fr, JIT_FIELD(Frame_funcobj), -1, zero_p);
    return 0;
}

static int
gen_emit_return_finish_py(MJMethod *m, uint32_t w, MJBlockEmit *fbe,
                          _PyJitRef cons, _PyJitRef sw)
{
    static_assert(sizeof(_PyInstr) == 8, "gen_return assumes 8-byte _PyInstr");
    int32_t close_call_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t drain_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t dispatch_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (close_call_bid < 0 || drain_bid < 0 || dispatch_bid < 0) {
        return -1;
    }

    _PyJitRef ts = _PyMethodJit_BeThread(fbe);
    _PyJitRef fr = _PyMethodJit_BeFrame(fbe);
    _PyJitRef gen = gen_from_frame(fbe, fr);
    gen_emit_restore_exc_and_unlink(fbe, ts, fr, gen, cons, (int64_t)FRAME_CLEARED);

    _PyJitRef site = _PyMethodJit_BeLoadFieldCached(
        fbe, cons, JIT_FIELD(Frame_instr_ptr), _PyJIT_REP_PTR, -1);
    /* after = site + 1 + ((int64_t)word >> 52) (each _PyInstr is 8 bytes) */
    _PyJitRef disp_w = be_arith_i64(
        fbe, _PyJIT_OP_arith_Shr, sw,
        _PyMethodJit_BeConst(fbe, _PyJIT_REP_I64, 52));
    _PyJitRef disp_b = be_arith_i64(
        fbe, _PyJIT_OP_arith_Add,
        be_arith_i64(fbe, _PyJIT_OP_arith_Shl, disp_w,
                     _PyMethodJit_BeConst(fbe, _PyJIT_REP_I64, 3)),
        _PyMethodJit_BeConst(fbe, _PyJIT_REP_I64, 8));
    _PyJitRef after = mj_emit_node(fbe, _PyJitB_arith_Add(site, disp_b), _PyJIT_REP_PTR);
    _PyMethodJit_BeInitField(fbe, cons, JIT_FIELD(Frame_return_pc), -1, after);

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
    _PyMethodJit_BeInitField(fbe, cons, JIT_FIELD(Frame_instr_ptr), -1, after);
    _PyMethodCfg_SetExitDispatch(fbe->m, jit_block_id(fbe->bid), cons,
                                 after, 0);

    /* Refcnt == 1 path in .cold: open departure window, run
     * own.CloseCompletedReceiver, drain finalizers if pending, dispatch. */
    MJBlockEmit ccbe;
    _PyMethodJit_BeInit(&ccbe, m, close_call_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef cc_ts = _PyMethodJit_BeThread(&ccbe);
    _PyJitRef cc_gen = gen_from_frame(&ccbe, _PyMethodJit_BeFrame(&ccbe));
    (void)mj_emit_node(
        &ccbe, _PyJitB_frame_MarkDeparture(), _PyJIT_REP_NONE);
    _PyJitRef cc_gen_w = mj_emit_node(
        &ccbe, _PyJitB_val_FromObject(cc_gen), _PyJIT_REP_WORD);
    (void)mj_emit_node(
        &ccbe, _PyJitB_own_CloseCompletedReceiver(cc_gen_w), _PyJIT_REP_NONE);
    _PyJitRef brk = _PyMethodJit_BeLoadFieldCached(
        &ccbe, cc_ts, JIT_FIELD(Thread_eval_breaker), _PyJIT_REP_I64, -1);
    _PyJitRef pend = be_arith_i64(
        &ccbe, _PyJIT_OP_arith_And, brk,
        _PyMethodJit_BeConst(&ccbe, _PyJIT_REP_I64, (int64_t)_PY_FINALIZERS_PENDING_BIT));
    if (be_guard_cmp(&ccbe, _PyJIT_OP_arith_Eq, pend,
                     _PyMethodJit_BeConst(&ccbe, _PyJIT_REP_I64, 0),
                     drain_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(ccbe.m, jit_block_id(ccbe.bid), jit_block_id(dispatch_bid));

    MJBlockEmit drbe;
    _PyMethodJit_BeInit(&drbe, m, drain_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    (void)mj_emit_node(
        &drbe, _PyJitB_frame_DrainFinalizers(_PyMethodJit_BeThread(&drbe)),
        _PyJIT_REP_NONE);
    _PyMethodCfg_SetJump(drbe.m, jit_block_id(drbe.bid), jit_block_id(dispatch_bid));

    MJBlockEmit dpbe;
    _PyMethodJit_BeInit(&dpbe, m, dispatch_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef dp_cons = _PyMethodJit_BeLoadFieldCached(
        &dpbe, _PyMethodJit_BeThread(&dpbe), JIT_FIELD(Thread_current_frame),
        _PyJIT_REP_PTR, -1);
    _PyJitRef dp_pc = _PyMethodJit_BeLoadFieldCached(
        &dpbe, dp_cons, JIT_FIELD(Frame_return_pc), _PyJIT_REP_PTR, -1);
    _PyMethodJit_BeInitField(&dpbe, dp_cons, JIT_FIELD(Frame_instr_ptr), -1, dp_pc);
    _PyMethodCfg_SetExitDispatch(m, jit_block_id(dpbe.bid), dp_cons, dp_pc, 0);
    return 0;
}

static int
gen_emit_return_py_complete(MJMethod *m, uint32_t w, int is_coro,
                            MJBlockEmit *cbe, int32_t interp_commit_bid,
                            int32_t cold_bid)
{
    int32_t send_load_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t send_dec_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t send_commit_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t send_check_bid = is_coro ? -1 : _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t finish_py_bid = is_coro ? -1 : _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (send_load_bid < 0 || send_dec_bid < 0 || send_commit_bid < 0 ||
        (!is_coro && (send_check_bid < 0 || finish_py_bid < 0))) {
        return -1;
    }

    if (is_coro) {
        /* Coroutine: tpl[2] == 0 dispatches INTERPRETER consumer to hot
         * interp_commit_bid; non-zero sw is Send.Gen, which commits
         * straight-line when IR_A == IR_B (IR_A != IR_B runs in .cold). */
        _PyJitRef sc_sw = mj_load_tpl(cbe, JIT_TPL_SLOT(2), _PyJIT_REP_I64);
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
            cbe, _PyMethodJit_BeFrame(cbe), JIT_FIELD(Frame_previous),
            _PyJIT_REP_PTR, -1);
        _PyJitRef sc_val = mj_load_tpl(cbe, JIT_TPL_SLOT(0), _PyJIT_REP_WORD);
        /* sc_dst == sc_rcv: single store both clears receiver and publishes val. */
        _PyMethodJit_BeInitFieldIndexed(
            cbe, sc_cons, sc_dst, JIT_FIELD(Frame_slots), sc_val);
        if (gen_emit_return_finish_py(m, w, cbe, sc_cons, sc_sw) < 0) {
            return -1;
        }
    }
    else {
        /* Non-coro generator: hot ForIter.Gen commit inline in tail of clear
         * block; Send.Gen branches to .cold. */
        _PyJitRef tag = mj_load_tpl(cbe, JIT_TPL_SLOT(1), _PyJIT_REP_I64);
        if (be_guard_cmp(cbe, _PyJIT_OP_arith_Eq, tag,
                         _PyMethodJit_BeConst(cbe, _PyJIT_REP_I64, 2),
                         send_check_bid) < 0) {
            return -1;
        }
        _PyJitRef fi_cons = _PyMethodJit_BeLoadFieldCached(
            cbe, _PyMethodJit_BeFrame(cbe), JIT_FIELD(Frame_previous),
            _PyJIT_REP_PTR, -1);
        _PyJitRef fi_sw = mj_load_tpl(cbe, JIT_TPL_SLOT(2), _PyJIT_REP_I64);
        _PyJitRef fi_rcv = gen_extract_ir_field(cbe, fi_sw, 28);
        _PyMethodJit_BeInitFieldIndexed(
            cbe, fi_cons, fi_rcv, JIT_FIELD(Frame_slots),
            _PyMethodJit_BeConst(cbe, _PyJIT_REP_WORD, 0));
        _PyMethodCfg_SetJump(cbe->m, jit_block_id(cbe->bid), jit_block_id(finish_py_bid));

        MJBlockEmit scbe;
        _PyMethodJit_BeInit(&scbe, m, send_check_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
        _PyJitRef sc_sw = mj_load_tpl(&scbe, JIT_TPL_SLOT(2), _PyJIT_REP_I64);
        _PyJitRef sc_dst = gen_extract_ir_field(&scbe, sc_sw, 16);
        _PyJitRef sc_rcv = gen_extract_ir_field(&scbe, sc_sw, 28);
        if (be_guard_cmp(&scbe, _PyJIT_OP_arith_Eq, sc_dst, sc_rcv,
                         send_load_bid) < 0) {
            return -1;
        }
        _PyMethodCfg_SetJump(scbe.m, jit_block_id(scbe.bid), jit_block_id(send_commit_bid));
    }

    MJBlockEmit slbe;
    _PyMethodJit_BeInit(&slbe, m, send_load_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef sl_cons = _PyMethodJit_BeLoadFieldCached(
        &slbe, _PyMethodJit_BeFrame(&slbe), JIT_FIELD(Frame_previous),
        _PyJIT_REP_PTR, -1);
    _PyJitRef sl_sw = mj_load_tpl(&slbe, JIT_TPL_SLOT(2), _PyJIT_REP_I64);
    _PyJitRef sl_dst = gen_extract_ir_field(&slbe, sl_sw, 16);
    _PyJitRef old_c = _PyMethodJit_BeLoadFieldIndexed(
        &slbe, sl_cons, sl_dst, JIT_FIELD(Frame_slots), _PyJIT_REP_WORD);
    mj_store_tpl(&slbe, JIT_TPL_SLOT(3), old_c);
    _PyJitRef oc_cnt = gen_emit_is_counted_word(&slbe, old_c);
    if (be_guard_cmp(&slbe, _PyJIT_OP_arith_Eq, oc_cnt,
                     _PyMethodJit_BeConst(&slbe, _PyJIT_REP_BOOL, 0),
                     send_dec_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(slbe.m, jit_block_id(slbe.bid), jit_block_id(send_commit_bid));

    MJBlockEmit sdbe;
    _PyMethodJit_BeInit(&sdbe, m, send_dec_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef sd_oc = mj_load_tpl(&sdbe, JIT_TPL_SLOT(3), _PyJIT_REP_WORD);
    _PyJitRef sd_obj = mj_emit_node(&sdbe, _PyJitB_val_AsObject(sd_oc), _PyJIT_REP_PTR);
    if (gen_emit_dec_refcnt_if_gt1(&sdbe, sd_obj, cold_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(sdbe.m, jit_block_id(sdbe.bid), jit_block_id(send_commit_bid));

    /* Send.Gen commit: clear receiver FIRST, then store return value. */
    MJBlockEmit smbe;
    _PyMethodJit_BeInit(&smbe, m, send_commit_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef sm_cons = _PyMethodJit_BeLoadFieldCached(
        &smbe, _PyMethodJit_BeFrame(&smbe), JIT_FIELD(Frame_previous),
        _PyJIT_REP_PTR, -1);
    _PyJitRef sm_sw = mj_load_tpl(&smbe, JIT_TPL_SLOT(2), _PyJIT_REP_I64);
    _PyJitRef sm_val = mj_load_tpl(&smbe, JIT_TPL_SLOT(0), _PyJIT_REP_WORD);
    _PyJitRef sm_rcv = gen_extract_ir_field(&smbe, sm_sw, 28);
    _PyJitRef sm_dst = gen_extract_ir_field(&smbe, sm_sw, 16);
    _PyMethodJit_BeInitFieldIndexed(
        &smbe, sm_cons, sm_rcv, JIT_FIELD(Frame_slots),
        _PyMethodJit_BeConst(&smbe, _PyJIT_REP_WORD, 0));
    _PyMethodJit_BeInitFieldIndexed(
        &smbe, sm_cons, sm_dst, JIT_FIELD(Frame_slots), sm_val);
    if (is_coro) {
        return gen_emit_return_finish_py(m, w, &smbe, sm_cons, sm_sw);
    }
    _PyMethodCfg_SetJump(smbe.m, jit_block_id(smbe.bid), jit_block_id(finish_py_bid));

    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, finish_py_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef f_cons = _PyMethodJit_BeLoadFieldCached(
        &fbe, _PyMethodJit_BeFrame(&fbe), JIT_FIELD(Frame_previous),
        _PyJIT_REP_PTR, -1);
    _PyJitRef f_sw = mj_load_tpl(&fbe, JIT_TPL_SLOT(2), _PyJIT_REP_I64);
    return gen_emit_return_finish_py(m, w, &fbe, f_cons, f_sw);
}
#endif

int
_PyMethodLower_ExpandReturnGenerator(MJMethod *m, uint32_t w)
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
    if (!_PyMethodCfg_IsCold(m, jit_block_id(entry_bid)) && is_empty &&
        (m->code->co_flags & CO_ASYNC_GENERATOR) == 0 &&
        nfixed <= max_fixed && n_nonconst <= max_nonconst) {
        if (m->plan.max_tpl_slots < 4) {
            m->plan.max_tpl_slots = 4;
        }
        int32_t cold_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        int32_t clear_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        int32_t interp_commit_bid = is_coro ? _PyMethodCfg_AddBlock(m, -1, 0).v : -1;
        if (cold_bid < 0 || clear_bid < 0 || (is_coro && interp_commit_bid < 0)) {
            return -1;
        }
        mj_store_tpl(&be, JIT_TPL_SLOT(0), v);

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
                &icbe, ic_fr, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
            _PyJitRef ic_prev = _PyMethodJit_BeLoadFieldCached(
                &icbe, ic_cons, JIT_FIELD(Frame_previous), _PyJIT_REP_PTR, -1);
            gen_emit_restore_exc_and_unlink(
                &icbe, ic_ts, ic_fr, ic_gen, ic_prev, (int64_t)FRAME_CLEARED);
            _PyMethodJit_BeStoreU32At(
                &icbe, ic_ts,
                (int64_t)offsetof(_PyThreadStateImpl, generator_return_kind),
                _PyMethodJit_BeConst(&icbe, _PyJIT_REP_I64,
                                     (int64_t)GENERATOR_RETURN));
            _PyJitRef ic_val = mj_load_tpl(&icbe, JIT_TPL_SLOT(0), _PyJIT_REP_WORD);
            gen_terminate_direct_creturn(&icbe, w, ic_val);
        }

        /* Cold fallback: _PyMethodJit_GenReturn(tstate, frame, val, 1). */
        MJBlockEmit cold_be;
        _PyMethodJit_BeInit(&cold_be, m, cold_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
        _PyJitRef cv = mj_load_tpl(&cold_be, JIT_TPL_SLOT(0), _PyJIT_REP_WORD);
        MJTermGenReturn spec = {
            .word = w,
            .value = cv,
            .is_empty = is_empty,
        };
        _PyMethodCfg_SetGenReturn(m, jit_block_id(cold_be.bid), &spec);
        return m->failed ? -1 : 0;
    }
#endif

    MJTermGenReturn spec = {
        .word = w,
        .value = v,
        .is_empty = is_empty,
    };
    _PyMethodCfg_SetGenReturn(m, jit_block_id(be.bid), &spec);
    return m->failed ? -1 : 0;
}

#endif  /* _PY_JIT_SUPPORTED */
