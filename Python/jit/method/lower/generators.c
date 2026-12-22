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

int
_PyMethodLower_ExpandSendGen(MJMethod *m, uint32_t w)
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

#endif  /* _PY_JIT_SUPPORTED */
