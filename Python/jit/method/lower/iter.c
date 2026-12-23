/*
 * Iteration lowering for the Method JIT: ForIter.Generic (list/tuple/str/range
 * fast paths), ForIter.Range inline stepping, unboxed ForIter.DictItems +
 * Unpack(2) fusion, and ForIter.Slot dict keys/values iteration.
 *
 * Range stepping redirects cold inline-int overflow to a pre-mutation restart
 * block so the interpreter observes unmodified range state.  Dict iterators
 * consult _PyMethodLower_PlanContainerOp() for UNICODE vs. GENERAL layout.
 */

#include "Python.h"
#include "pycore_jit_memory.h"
#include "pycore_backoff.h"
#include "pycore_code.h"
#include "pycore_dict.h"
#include "pycore_feedback.h"
#include "pycore_gc.h"
#include "pycore_interp_structs.h"
#include "pycore_ir.h"
#include "jit_ir.h"
#include "pycore_list.h"
#include "pycore_object.h"
#include "pycore_range.h"
#include "pycore_rop_metadata.h"
#include "pycore_tuple.h"
#include "pycore_typeobject.h"
#include "pycore_unicodeobject.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "lower.h"

/* ---- ForIter.Generic inline fast-path lowering ---- */

#if !defined(Py_GIL_DISABLED)
typedef struct {
    MJMethod *m;
    uint32_t w;
    int is_cold;
    int recv_slot;
    int cur_slot;
    int16_t item_tpl;
    int16_t cur_tpl;
    int16_t obj_tpl;
    int16_t tp_tpl;
    int32_t pub_step_bid;
    int32_t pub_adv_bid;
    int32_t exhaust_bid;
    int32_t generic_bid;
    int32_t due_bid;
} MJForIterCtx;

static int
foriter_emit_indexed_fast(const MJForIterCtx *fc, int32_t bid)
{
    int32_t tup_bid = _PyMethodJit_NewBlock(fc->m, -1, fc->is_cold);
    if (tup_bid < 0) {
        return -1;
    }
    /* List virtual indexed pair: (PyListObject, TagIndex(i)) */
    MJBlockEmit lbe;
    _PyMethodJit_BeInit(&lbe, fc->m, bid, fc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef ltp = mj_load_tpl(&lbe, JIT_TPL_SLOT(fc->tp_tpl), _PyJIT_REP_PTR);
    if (be_guard_cmp(&lbe, _PyJIT_OP_arith_Eq, ltp,
                     _PyMethodJit_BeConst(&lbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyList_Type),
                     tup_bid) < 0) {
        return -1;
    }
    _PyJitRef lobj = mj_load_tpl(&lbe, JIT_TPL_SLOT(fc->obj_tpl), _PyJIT_REP_PTR);
    _PyJitRef lcur = _PyMethodJit_BeLoadHome(&lbe, fc->cur_slot);
    _PyJitRef li = mj_emit_node(&lbe, _PyJitB_val_UntagIndex(lcur), _PyJIT_REP_SIZE);
    _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(&lbe, lobj, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&lbe, _PyJIT_OP_arith_LtU, li, lsz, fc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef le = _PyMethodJit_BeLoadFieldIndexed(&lbe, lobj, li, _PyJIT_FIELD_List_items, _PyJIT_REP_WORD);
    _PyJitRef lv = _PyMethodJit_BeDup(&lbe, le);
    _PyJitRef lj = be_arith_i64(&lbe, _PyJIT_OP_arith_Add, li, _PyMethodJit_BeConst(&lbe, _PyJIT_REP_I64, 1));
    _PyJitRef lnc = mj_emit_node(&lbe, _PyJitB_val_TagIndex(lj), _PyJIT_REP_WORD);
    mj_store_tpl(&lbe, JIT_TPL_SLOT(fc->item_tpl), lv);
    mj_store_tpl(&lbe, JIT_TPL_SLOT(fc->cur_tpl), lnc);
    be_block(&lbe)->term = MJ_TERM_JUMP;
    be_block(&lbe)->succ[0] = fc->pub_step_bid;

    /* Tuple virtual indexed pair: (PyTupleObject, TagIndex(i)) */
    MJBlockEmit tbe;
    _PyMethodJit_BeInit(&tbe, fc->m, tup_bid, fc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef ttp = mj_load_tpl(&tbe, JIT_TPL_SLOT(fc->tp_tpl), _PyJIT_REP_PTR);
    if (be_guard_cmp(&tbe, _PyJIT_OP_arith_Eq, ttp,
                     _PyMethodJit_BeConst(&tbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTuple_Type),
                     fc->generic_bid) < 0) {
        return -1;
    }
    _PyJitRef tobj = mj_load_tpl(&tbe, JIT_TPL_SLOT(fc->obj_tpl), _PyJIT_REP_PTR);
    _PyJitRef tcur = _PyMethodJit_BeLoadHome(&tbe, fc->cur_slot);
    _PyJitRef ti = mj_emit_node(&tbe, _PyJitB_val_UntagIndex(tcur), _PyJIT_REP_SIZE);
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(&tbe, tobj, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&tbe, _PyJIT_OP_arith_LtU, ti, tsz, fc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef te = _PyMethodJit_BeLoadFieldIndexed(&tbe, tobj, ti, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD);
    _PyJitRef tv = _PyMethodJit_BeDup(&tbe, te);
    _PyJitRef tj = be_arith_i64(&tbe, _PyJIT_OP_arith_Add, ti, _PyMethodJit_BeConst(&tbe, _PyJIT_REP_I64, 1));
    _PyJitRef tnc = mj_emit_node(&tbe, _PyJitB_val_TagIndex(tj), _PyJIT_REP_WORD);
    mj_store_tpl(&tbe, JIT_TPL_SLOT(fc->item_tpl), tv);
    mj_store_tpl(&tbe, JIT_TPL_SLOT(fc->cur_tpl), tnc);
    be_block(&tbe)->term = MJ_TERM_JUMP;
    be_block(&tbe)->succ[0] = fc->pub_step_bid;
    return fc->m->failed ? -1 : 0;
}

static int
foriter_emit_plain_fast(const MJForIterCtx *fc, int32_t bid)
{
    static_assert(sizeof(((_PyRangeIterObject *)0)->start) == 8 &&
                  sizeof(((_PyRangeIterObject *)0)->step) == 8 &&
                  sizeof(((_PyRangeIterObject *)0)->len) == 8,
                  "ForIter.Generic range_iterator fast path requires 64-bit long");
    int32_t rng_bid = _PyMethodJit_NewBlock(fc->m, -1, fc->is_cold);
    int32_t ti_bid = _PyMethodJit_NewBlock(fc->m, -1, fc->is_cold);
    if (rng_bid < 0 || ti_bid < 0) {
        return -1;
    }

    /* Check generator (enter via interpreter), then list_iterator inline. */
    MJBlockEmit libe;
    _PyMethodJit_BeInit(&libe, fc->m, bid, fc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef litp = mj_load_tpl(&libe, JIT_TPL_SLOT(fc->tp_tpl), _PyJIT_REP_PTR);
    if (be_guard_cmp(&libe, _PyJIT_OP_arith_Ne, litp,
                     _PyMethodJit_BeConst(&libe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyGen_Type),
                     fc->due_bid) < 0) {
        return -1;
    }
    if (be_guard_cmp(&libe, _PyJIT_OP_arith_Eq, litp,
                     _PyMethodJit_BeConst(&libe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyListIter_Type),
                     rng_bid) < 0) {
        return -1;
    }
    _PyJitRef liobj = mj_load_tpl(&libe, JIT_TPL_SLOT(fc->obj_tpl), _PyJIT_REP_PTR);
    _PyJitRef liseq = _PyMethodJit_BeLoadFieldCached(&libe, liobj, _PyJIT_FIELD_ListIter_seq, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&libe, _PyJIT_OP_arith_Ne, liseq,
                     _PyMethodJit_BeConst(&libe, _PyJIT_REP_PTR, 0), fc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef liidx = _PyMethodJit_BeLoadFieldCached(&libe, liobj, _PyJIT_FIELD_ListIter_index, _PyJIT_REP_SIZE, -1);
    _PyJitRef lisz = _PyMethodJit_BeLoadFieldCached(&libe, liseq, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&libe, _PyJIT_OP_arith_LtU, liidx, lisz, fc->generic_bid) < 0) {
        return -1;
    }
    _PyJitRef lie = _PyMethodJit_BeLoadFieldIndexed(&libe, liseq, liidx, _PyJIT_FIELD_List_items, _PyJIT_REP_WORD);
    _PyJitRef liv = _PyMethodJit_BeDup(&libe, lie);
    _PyJitRef linext = be_arith_i64(&libe, _PyJIT_OP_arith_Add, liidx, _PyMethodJit_BeConst(&libe, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeInitField(&libe, liobj, _PyJIT_FIELD_ListIter_index, -1, linext);
    mj_store_tpl(&libe, JIT_TPL_SLOT(fc->item_tpl), liv);
    be_block(&libe)->term = MJ_TERM_JUMP;
    be_block(&libe)->succ[0] = fc->pub_adv_bid;

    /* range_iterator */
    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, fc->m, rng_bid, fc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef rtp = mj_load_tpl(&rbe, JIT_TPL_SLOT(fc->tp_tpl), _PyJIT_REP_PTR);
    if (be_guard_cmp(&rbe, _PyJIT_OP_arith_Eq, rtp,
                     _PyMethodJit_BeConst(&rbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyRangeIter_Type),
                     ti_bid) < 0) {
        return -1;
    }
    _PyJitRef robj = mj_load_tpl(&rbe, JIT_TPL_SLOT(fc->obj_tpl), _PyJIT_REP_PTR);
    _PyJitRef rlen = _PyMethodJit_BeLoadFieldCached(&rbe, robj, _PyJIT_FIELD_RangeIter_len, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&rbe, _PyJIT_OP_arith_Lt, _PyMethodJit_BeConst(&rbe, _PyJIT_REP_I64, 0),
                     rlen, fc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef rstart = _PyMethodJit_BeLoadFieldCached(&rbe, robj, _PyJIT_FIELD_RangeIter_start, _PyJIT_REP_I64, -1);
    if (be_guard_inline_i64(&rbe, rstart, fc->generic_bid) < 0) {
        return -1;
    }
    _PyJitRef rstep = _PyMethodJit_BeLoadFieldCached(&rbe, robj, _PyJIT_FIELD_RangeIter_step, _PyJIT_REP_I64, -1);
    _PyJitRef rnext = be_arith_i64(&rbe, _PyJIT_OP_arith_Add, rstart, rstep);
    _PyJitRef rleft = be_arith_i64(&rbe, _PyJIT_OP_arith_Sub, rlen, _PyMethodJit_BeConst(&rbe, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeInitField(&rbe, robj, _PyJIT_FIELD_RangeIter_start, -1, rnext);
    _PyMethodJit_BeInitField(&rbe, robj, _PyJIT_FIELD_RangeIter_len, -1, rleft);
    _PyJitRef rval = mj_emit_node(&rbe, _PyJitB_val_FromInlineInt(rstart), _PyJIT_REP_WORD);
    mj_store_tpl(&rbe, JIT_TPL_SLOT(fc->item_tpl), rval);
    be_block(&rbe)->term = MJ_TERM_JUMP;
    be_block(&rbe)->succ[0] = fc->pub_adv_bid;

    /* tuple_iterator */
    MJBlockEmit tibe;
    _PyMethodJit_BeInit(&tibe, fc->m, ti_bid, fc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef titp = mj_load_tpl(&tibe, JIT_TPL_SLOT(fc->tp_tpl), _PyJIT_REP_PTR);
    if (be_guard_cmp(&tibe, _PyJIT_OP_arith_Eq, titp,
                     _PyMethodJit_BeConst(&tibe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTupleIter_Type),
                     fc->generic_bid) < 0) {
        return -1;
    }
    _PyJitRef tiobj = mj_load_tpl(&tibe, JIT_TPL_SLOT(fc->obj_tpl), _PyJIT_REP_PTR);
    _PyJitRef tiseq = _PyMethodJit_BeLoadFieldCached(&tibe, tiobj, _PyJIT_FIELD_TupleIter_seq, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&tibe, _PyJIT_OP_arith_Ne, tiseq,
                     _PyMethodJit_BeConst(&tibe, _PyJIT_REP_PTR, 0), fc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef tiidx = _PyMethodJit_BeLoadFieldCached(&tibe, tiobj, _PyJIT_FIELD_TupleIter_index, _PyJIT_REP_SIZE, -1);
    _PyJitRef tisz = _PyMethodJit_BeLoadFieldCached(&tibe, tiseq, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&tibe, _PyJIT_OP_arith_LtU, tiidx, tisz, fc->generic_bid) < 0) {
        return -1;
    }
    _PyJitRef tie = _PyMethodJit_BeLoadFieldIndexed(&tibe, tiseq, tiidx, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD);
    _PyJitRef tiv = _PyMethodJit_BeDup(&tibe, tie);
    _PyJitRef tinext = be_arith_i64(&tibe, _PyJIT_OP_arith_Add, tiidx, _PyMethodJit_BeConst(&tibe, _PyJIT_REP_I64, 1));
    be_store_field(&tibe, tiobj, _PyJIT_FIELD_TupleIter_index, -1, tinext);
    mj_store_tpl(&tibe, JIT_TPL_SLOT(fc->item_tpl), tiv);
    be_block(&tibe)->term = MJ_TERM_JUMP;
    be_block(&tibe)->succ[0] = fc->pub_adv_bid;
    return fc->m->failed ? -1 : 0;
}
#endif

int
_PyMethodSpecial_ExpandForIterGeneric(MJMethod *m, uint32_t w,
                                      int32_t entry_bid, int32_t raw_miss_bid)
{
    _PyIRWord word = m->words[w];
    int dst_slot = (int)IR_A(word);
    int recv_slot = (int)IR_B(word);
    int cur_slot = recv_slot + 1;
    int done_w = _PyMethodJit_StaticTarget(m->words, w);
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + 1);
    int32_t done_bid = _PyMethodJit_TargetWordBlock(m, (uint32_t)done_w);
    int32_t due_bid = (raw_miss_bid >= 0)
        ? raw_miss_bid : _PyMethodJit_GetInterpretBlock(m, w);
    if (next_bid < 0 || done_bid < 0 || due_bid < 0) {
        return -1;
    }
    int is_cold = m->blocks[entry_bid].is_cold;
    int32_t pub_step_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t generic_pub_step_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t pub_adv_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t exhaust_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t exhaust_ev_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t exhaust_retire_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t exhaust_moved_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t exhaust_err_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t generic_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t err_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (pub_step_bid < 0 || generic_pub_step_bid < 0 || pub_adv_bid < 0 ||
        exhaust_bid < 0 || exhaust_ev_bid < 0 || exhaust_retire_bid < 0 ||
        exhaust_moved_bid < 0 || exhaust_err_bid < 0 || generic_bid < 0 ||
        err_bid < 0)
    {
        return -1;
    }

    uint16_t next_slot = 0;
    JitTplSlot tpl_base = JIT_TPL_SLOT_NONE;
    if (!special_try_alloc_tpl(m, &next_slot, 4, &tpl_base)) {
        m->failed = 1;
        return -1;
    }
    int16_t item_tpl = (int16_t)tpl_base.idx;
    int16_t cur_tpl = (int16_t)(tpl_base.idx + 1u);
    int16_t obj_tpl = (int16_t)(tpl_base.idx + 2u);
    int16_t tp_tpl = (int16_t)(tpl_base.idx + 3u);

    /* Publish (item, next_cursor) from fast indexed path -> next_bid */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, pub_step_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef iv = mj_load_tpl(&be, JIT_TPL_SLOT(item_tpl), _PyJIT_REP_WORD);
    _PyJitRef nc = mj_load_tpl(&be, JIT_TPL_SLOT(cur_tpl), _PyJIT_REP_WORD);
    _PyJitRef old = _PyMethodJit_BeLoadHome(&be, dst_slot);
    _PyMethodJit_BeStoreHome(&be, dst_slot, iv);
    _PyMethodJit_BeStoreHome(&be, cur_slot, nc);
    _PyMethodJit_BeClose(&be, old);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = next_bid;

    /* Publish (item, next_cursor) from obj.GenericStep -> next_bid with
     * post-call observer fence so monitoring armed inside tp_iternext
     * switches even when old_dst is vacant/uncounted.  Close old cur_slot
     * as well because GenericStep may hold a materialized dict/set iterator
     * in pair.cursor (matching ForIter.Generic's retire [old item, old pair.cursor]). */
    _PyMethodJit_BeInit(&be, m, generic_pub_step_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef giv = mj_load_tpl(&be, JIT_TPL_SLOT(item_tpl), _PyJIT_REP_WORD);
    _PyJitRef gnc = mj_load_tpl(&be, JIT_TPL_SLOT(cur_tpl), _PyJIT_REP_WORD);
    _PyJitRef gold = _PyMethodJit_BeLoadHome(&be, dst_slot);
    _PyJitRef gold_cur = _PyMethodJit_BeLoadHome(&be, cur_slot);
    _PyMethodJit_BeStoreHome(&be, dst_slot, giv);
    _PyMethodJit_BeStoreHome(&be, cur_slot, gnc);
    _PyMethodJit_BeClose(&be, gold);
    _PyMethodJit_BeClose(&be, gold_cur);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = next_bid;
    be_block(&be)->fast_drain_after = 1;
    be_block(&be)->term_loc = mj_make_drain_loc(m, w, w + 1);

    /* Publish (item only, cursor stays vacant) -> next_bid */
    _PyMethodJit_BeInit(&be, m, pub_adv_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef aiv = mj_load_tpl(&be, JIT_TPL_SLOT(item_tpl), _PyJIT_REP_WORD);
    _PyJitRef aold = _PyMethodJit_BeLoadHome(&be, dst_slot);
    _PyMethodJit_BeStoreHome(&be, dst_slot, aiv);
    _PyMethodJit_BeClose(&be, aold);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = next_bid;

    /* Exhausted (inline fast path, completion value is immortal None) */
    _PyMethodJit_BeInit(&be, m, exhaust_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef zword = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);
    _PyJitRef er = _PyMethodJit_BeLoadHome(&be, recv_slot);
    _PyMethodJit_BeStoreHome(&be, recv_slot, zword);
    _PyMethodJit_BeStoreHome(&be, cur_slot, zword);
    _PyMethodJit_BeClose(&be, er);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = done_bid;

    /* Exhausted (obj.GenericStep end(%ev)): run the shared pre-retirement
     * frame.ForIterLateExit helper (matching iteration.rop ForIter.Generic)
     * BEFORE clearing/closing recv_slot & cur_slot so monitoring armed inside
     * tp_iternext observes STOP_ITERATION and BRANCH_RIGHT before iterator
     * __del__.  ForIterLateExit consumes and closes ev on every path. */
    _PyMethodJit_BeInit(&be, m, exhaust_ev_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef ev = mj_load_tpl(&be, JIT_TPL_SLOT(item_tpl), _PyJIT_REP_WORD);
    _PyJitRef late_recv = _PyMethodJit_BeLoadHome(&be, recv_slot);
    MJBlock *leb = be_block(&be);
    leb->term = MJ_TERM_CASES;
    leb->u.cases.call_op = _PyJIT_OP_frame_ForIterLateExit;
    leb->u.cases.call_nargs = 5;
    leb->u.cases.ncases = 3;
    leb->u.cases.drain_after = 1;
    leb->u.cases.call_out_slot = _PyJIT_NO_REF;
    leb->u.cases.call_args[0] = _PyMethodJit_BeThread(&be);
    leb->u.cases.call_args[1] = _PyMethodJit_BeFrame(&be);
    leb->u.cases.call_args[2] = _PyMethodJit_BeConst(
        &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->words[w]);
    leb->u.cases.call_args[3] = late_recv;
    leb->u.cases.call_args[4] = ev;
    leb->succ[0] = exhaust_retire_bid;
    leb->succ[1] = exhaust_moved_bid;
    leb->succ[2] = exhaust_err_bid;
    leb->u.cases.payload_slot[0] = -1;
    leb->u.cases.second_slot[0] = -1;
    leb->u.cases.payload_slot[1] = -1;
    leb->u.cases.second_slot[1] = -1;
    leb->u.cases.payload_slot[2] = -1;
    leb->u.cases.second_slot[2] = -1;

    /* Retire the iterator pair after ForIterLateExit returns ok, then fence
     * before entering done_bid so any newly armed observer takes over. */
    _PyMethodJit_BeInit(&be, m, exhaust_retire_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef ezword = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);
    _PyJitRef evr = _PyMethodJit_BeLoadHome(&be, recv_slot);
    _PyJitRef evc = _PyMethodJit_BeLoadHome(&be, cur_slot);
    _PyMethodJit_BeStoreHome(&be, recv_slot, ezword);
    _PyMethodJit_BeStoreHome(&be, cur_slot, ezword);
    _PyMethodJit_BeClose(&be, evr);
    _PyMethodJit_BeClose(&be, evc);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = done_bid;
    be_block(&be)->fast_drain_after = 1;
    be_block(&be)->term_loc = mj_make_drain_loc(m, w, (uint32_t)done_w);

    /* ForIterLateExit redirected frame.f_lineno (pair stays intact in frame). */
    m->blocks[exhaust_moved_bid].term = MJ_TERM_EXIT_REDIRECT;

    /* ForIterLateExit callback raised: attribute using frame->instr_ptr. */
    MJBlock *eeb = &m->blocks[exhaust_err_bid];
    eeb->term = MJ_TERM_EXIT_RAISE;
    eeb->u.exit_raise.word = w;
    eeb->u.exit_raise.entry = ROP_POINT_ForIter_ExitEvent;
    eeb->u.exit_raise.use_frame_ip = 1;

    /* Error path */
    MJBlock *eb = &m->blocks[err_bid];
    eb->term = MJ_TERM_EXIT_RAISE;
    eb->u.exit_raise.word = w;
    eb->u.exit_raise.entry = ROP_POINT_ForIter_Failed;
    eb->u.exit_raise.use_frame_ip = 0;

    /* C fallback: obj.GenericStep(tstate, frame, recv, cur, out_slot) */
    _PyMethodJit_BeInit(&be, m, generic_bid, w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&be);
    _PyJitRef out_slot = mj_emit_node(
        &be, _PyJitB_core_Slot((int64_t)sizeof(uint64_t)), _PyJIT_REP_PTR);
    MJBlock *gb = be_block(&be);
    gb->term = MJ_TERM_CASES;
    gb->u.cases.call_op = _PyJIT_OP_obj_GenericStep;
    gb->u.cases.call_nargs = 5;
    gb->u.cases.ncases = 3;
    gb->u.cases.drain_after = 1;
    gb->u.cases.call_out_slot = out_slot;
    gb->u.cases.call_args[0] = _PyMethodJit_BeThread(&be);
    gb->u.cases.call_args[1] = _PyMethodJit_BeFrame(&be);
    gb->u.cases.call_args[2] = _PyMethodJit_BeLoadHome(&be, recv_slot);
    gb->u.cases.call_args[3] = _PyMethodJit_BeLoadHome(&be, cur_slot);
    gb->u.cases.call_args[4] = out_slot;
    gb->succ[0] = generic_pub_step_bid;
    gb->succ[1] = exhaust_ev_bid;
    gb->succ[2] = err_bid;
    gb->u.cases.payload_slot[0] = item_tpl;
    gb->u.cases.second_slot[0] = cur_tpl;
    gb->u.cases.payload_slot[1] = item_tpl;
    gb->u.cases.second_slot[1] = -1;
    gb->u.cases.payload_slot[2] = -1;
    gb->u.cases.second_slot[2] = -1;

    /* Entry: tick feedback, load obj & tp once, dispatch indexed vs plain. */
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
#if !defined(Py_GIL_DISABLED)
    _PyFbHeader *fb = _PyIR_InstrFeedback(m->code, m->exec, &m->words[w]);
    if (_PyMethodLower_EmitFbTick(&be, fb, due_bid) < 0) {
        return -1;
    }
    int32_t indexed_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t plain_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    if (indexed_bid < 0 || plain_bid < 0) {
        return -1;
    }
    _PyJitRef recv = _PyMethodJit_BeLoadHome(&be, recv_slot);
    if (_PyMethodJit_BeEmitGuard(
            &be, mj_emit_node(&be, _PyJitB_val_Present(recv), _PyJIT_REP_BOOL),
            generic_bid) < 0)
    {
        return -1;
    }
    _PyJitRef is_obj = mj_emit_node(&be, _PyJitB_val_IsObject(recv), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&be, is_obj, generic_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(&be, _PyJitB_val_AsObject(recv), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(&be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    mj_store_tpl(&be, JIT_TPL_SLOT(obj_tpl), obj);
    mj_store_tpl(&be, JIT_TPL_SLOT(tp_tpl), tp);
    _PyJitRef cur = _PyMethodJit_BeLoadHome(&be, cur_slot);
    _PyJitRef is_vacant = mj_emit_node(&be, _PyJitB_val_CursorIsVacant(cur), _PyJIT_REP_BOOL);
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->u.branch.cond = is_vacant;
    be_block(&be)->succ[0] = plain_bid;
    be_block(&be)->succ[1] = indexed_bid;

    MJForIterCtx fc = {
        .m = m, .w = w, .is_cold = is_cold,
        .recv_slot = recv_slot, .cur_slot = cur_slot,
        .item_tpl = item_tpl, .cur_tpl = cur_tpl,
        .obj_tpl = obj_tpl, .tp_tpl = tp_tpl,
        .pub_step_bid = pub_step_bid, .pub_adv_bid = pub_adv_bid,
        .exhaust_bid = exhaust_bid, .generic_bid = generic_bid,
        .due_bid = due_bid,
    };
    if (foriter_emit_indexed_fast(&fc, indexed_bid) < 0 ||
        foriter_emit_plain_fast(&fc, plain_bid) < 0) {
        return -1;
    }
#else
    be_block(&be)->term = MJ_TERM_EXIT_INTERPRET;
    be_block(&be)->u.exit.word = w;
#endif
    return m->failed ? -1 : 0;
}

/* Specialized ForIter.Range lowering:
 * Emits the exact inline int51 fast path with `IntOutsideInline` exiting
 * directly to `exit_interpret(w)` (restartable before mutating RangeIter or
 * dst_slot) instead of an inline cold BoxI64 rejoin into the hot loop body.
 * Keeping the boxed >51-bit path out of the loop CFG allows dom_opt +
 * ElideRcPost to prove dst_slot is always_uncounted / always_int across the
 * loop, eliminating the per-iteration dynamic own.Close(old_dst) and redundant
 * BothInlineInt(i) guards in loop bodies.
 * Returns 1 if handled, 0 to fall back to generic template, -1 on error. */
int
_PyMethodSpecial_ExpandForIterRange(MJMethod *m, uint32_t w, int32_t entry_bid)
{
#if SIZEOF_VOID_P > 4
    static_assert(sizeof(((_PyRangeIterObject *)0)->start) == 8 &&
                  sizeof(((_PyRangeIterObject *)0)->step) == 8 &&
                  sizeof(((_PyRangeIterObject *)0)->len) == 8,
                  "ForIter.Range lowering requires 64-bit long");
    _PyIRWord word = m->words[w];
    int dst_slot = (int)IR_A(word);
    int recv_slot = (int)IR_B(word);
    int cur_slot = recv_slot + 1;
    if (dst_slot == recv_slot || dst_slot == cur_slot) {
        return 0;
    }
    int done_w = _PyMethodJit_StaticTarget(m->words, w);
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + 1);
    int32_t done_bid = _PyMethodJit_TargetWordBlock(m, (uint32_t)done_w);
    int32_t miss_bid = _PyMethodJit_GetMissBlock(m, w);
    int32_t interp_bid = _PyMethodJit_GetInterpretBlock(m, w);
    if (next_bid < 0 || done_bid < 0 || miss_bid < 0 || interp_bid < 0) {
        return -1;
    }
    int is_cold = m->blocks[entry_bid].is_cold;
    int32_t step_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t exhaust_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    if (step_bid < 0 || exhaust_bid < 0) {
        return -1;
    }
    uint16_t next_slot = 0;
    JitTplSlot tpl_base = JIT_TPL_SLOT_NONE;
    if (!special_try_alloc_tpl(m, &next_slot, 2, &tpl_base)) {
        m->failed = 1;
        return -1;
    }
    JitTplSlot obj_tpl = tpl_base;
    JitTplSlot len_tpl = jit_tpl_slot_add(tpl_base, 1u);

    /* Entry: check exact range_iterator and len > 0. */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef recv = _PyMethodJit_BeLoadHome(&be, recv_slot);
    if (_PyMethodJit_BeEmitGuard(
            &be,
            mj_emit_node(&be, _PyJitB_val_Present(recv), _PyJIT_REP_BOOL),
            miss_bid) < 0)
    {
        return -1;
    }
    if (_PyMethodJit_BeEmitGuard(
            &be,
            mj_emit_node(&be, _PyJitB_val_IsObject(recv), _PyJIT_REP_BOOL),
            miss_bid) < 0)
    {
        return -1;
    }
    _PyJitRef robj = mj_emit_node(&be, _PyJitB_val_AsObject(recv), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, robj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyRangeIter_Type),
                     miss_bid) < 0)
    {
        return -1;
    }
    mj_store_tpl(&be, obj_tpl, robj);
    _PyJitRef rlen = _PyMethodJit_BeLoadFieldCached(
        &be, robj, _PyJIT_FIELD_RangeIter_len, _PyJIT_REP_I64, -1);
    mj_store_tpl(&be, len_tpl, rlen);
    _PyJitRef more = mj_emit_node(
                         &be,
                         _PyJitB_arith_Lt(_PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0), rlen),
                         _PyJIT_REP_BOOL);
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->u.branch.cond = more;
    be_block(&be)->succ[0] = step_bid;
    be_block(&be)->succ[1] = exhaust_bid;

    /* Step: guard int51 (restartable -> interp_bid before mutating RangeIter),
     * advance start/len, and publish inline int to dst_slot. */
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, step_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sobj = mj_load_tpl(&sbe, obj_tpl, _PyJIT_REP_PTR);
    _PyJitRef rstart = _PyMethodJit_BeLoadFieldCached(
        &sbe, sobj, _PyJIT_FIELD_RangeIter_start, _PyJIT_REP_I64, -1);
    if (be_guard_inline_i64(&sbe, rstart, interp_bid) < 0) {
        return -1;
    }
    _PyJitRef rstep = _PyMethodJit_BeLoadFieldCached(
        &sbe, sobj, _PyJIT_FIELD_RangeIter_step, _PyJIT_REP_I64, -1);
    _PyJitRef rnext = be_arith_i64(&sbe, _PyJIT_OP_arith_Add, rstart, rstep);
    _PyMethodJit_BeInitField(&sbe, sobj, _PyJIT_FIELD_RangeIter_start, -1, rnext);
    _PyJitRef slen = mj_load_tpl(&sbe, len_tpl, _PyJIT_REP_I64);
    _PyJitRef rleft = be_arith_i64(&sbe, _PyJIT_OP_arith_Sub, slen,
                                   _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeInitField(&sbe, sobj, _PyJIT_FIELD_RangeIter_len, -1, rleft);
    _PyJitRef rval = mj_emit_node(&sbe, _PyJitB_val_FromInlineInt(rstart), _PyJIT_REP_WORD);
    _PyJitRef old_dst = _PyMethodJit_BeLoadHome(&sbe, dst_slot);
    _PyMethodJit_BeStoreHome(&sbe, dst_slot, rval);
    _PyMethodJit_BeClose(&sbe, old_dst);
    be_block(&sbe)->term = MJ_TERM_JUMP;
    be_block(&sbe)->succ[0] = next_bid;

    /* Exhausted: retire spent iterator pair -> done_bid. */
    MJBlockEmit ebe;
    _PyMethodJit_BeInit(&ebe, m, exhaust_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef zword = _PyMethodJit_BeConst(&ebe, _PyJIT_REP_WORD, 0);
    _PyJitRef er = _PyMethodJit_BeLoadHome(&ebe, recv_slot);
    _PyMethodJit_BeStoreHome(&ebe, recv_slot, zword);
    _PyJitRef ec = _PyMethodJit_BeLoadHome(&ebe, cur_slot);
    _PyMethodJit_BeStoreHome(&ebe, cur_slot, zword);
    _PyMethodJit_BeClose(&ebe, er);
    _PyMethodJit_BeClose(&ebe, ec);
    be_block(&ebe)->term = MJ_TERM_JUMP;
    be_block(&ebe)->succ[0] = done_bid;
    return m->failed ? -1 : 1;
#else
    (void)m;
    (void)w;
    (void)entry_bid;
    return 0;
#endif
}

/* ---- Unboxed ForIter.DictItems + Unpack(2) and ForIter.Slot DictKeys/Values ---- */

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
typedef struct {
    uint32_t w;
    uint32_t w1;
    int dst_slot;
    int iter_slot;
    int dst0;
    int dst1;
    int32_t after_bid;
    int32_t slow_bid;
    int32_t exhaust_null_bid;
    int32_t exhaust_d_bid;
    int32_t end_bid;
    int16_t end_pslot;
    MJFramePhase phase;
} MJDictItemsUnpackSpec;

static int
match_dict_items_unpack2(MJMethod *m, uint32_t w,
                         MJDictItemsUnpackSpec *sp)
{
    if (PyDictIterItem_Type.tp_basicsize != (Py_ssize_t)sizeof(_PyDictIterObject) ||
        w >= m->nwords || !m->winfo[w].is_head ||
        m->winfo[w].handler != ROP_HANDLER_ForIter_DictItemIter ||
        m->winfo[w].entry_block < 0 ||
        !m->blocks[m->winfo[w].entry_block].has_body_gate)
    {
        return 0;
    }
    uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
    uint32_t w1 = w + wlen;
    if (w1 >= m->nwords || !m->winfo[w1].is_head || !m->winfo[w1].lowered ||
        m->winfo[w1].ebb_head != w1 || m->winfo[w1].is_exc_handler ||
        m->winfo[w1].entry_block < 0)
    {
        return 0;
    }
    for (uint32_t u = 0; u < m->nwords; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(m->words[u]);
        if (_PyMethodJit_StaticTarget(m->words, u) == (int)w1) {
            return 0;
        }
        u += ulen ? ulen : 1;
    }
    uint16_t h1 = m->winfo[w1].handler;
    if (h1 != ROP_HANDLER_Unpack_Tuple && h1 != ROP_HANDLER_Unpack_Generic) {
        return 0;
    }
    _PyIRWord uw = m->words[w1];
    int dst_slot = (int)IR_A(m->words[w]);
    int iter_slot = (int)IR_B(m->words[w]);
    if (IR_A(uw) != 2 || (int)IR_B(uw) != dst_slot || (uw & IR_F_LOCAL_B) != 0) {
        return 0;
    }
    uint32_t w1len = (uint32_t)_PyIR_WordLength(uw);
    if (w1 + w1len >= m->nwords) {
        return 0;
    }
    int32_t after_bid = _PyMethodJit_TargetWordBlock(m, w1 + w1len);
    if (after_bid < 0) {
        return 0;
    }
    sp->w = w;
    sp->w1 = w1;
    sp->dst_slot = dst_slot;
    sp->iter_slot = iter_slot;
    sp->dst0 = _PyIR_SpanElement(&m->words[w1], h1, 0);
    sp->dst1 = _PyIR_SpanElement(&m->words[w1], h1, 1);
    sp->after_bid = after_bid;
    return 1;
}

static _PyJitRef
be_tag_nonnum_obj_value(MJBlockEmit *be, _PyJitRef obj_word)
{
    static_assert(_Py_IMMORTAL_FLAGS == 1,
                  "dict_items immortal tag expects _Py_IMMORTAL_FLAGS == 1");
    static_assert(_Py_IMMORTAL_MINIMUM_REFCNT == (1ULL << 31),
                  "dict_items immortal tag expects bit 31 in ob_refcnt");
    static_assert(sizeof(((PyObject *)0)->ob_refcnt) == 4,
                  "dict_items immortal tag expects 32-bit ob_refcnt");
    _PyJitRef obj_ptr = mj_emit_node(be, _PyJitB_val_AsObject(obj_word), _PyJIT_REP_PTR);
    _PyJitRef rc32 = _PyMethodJit_BeLoadU32At(
        be, obj_ptr, (int64_t)offsetof(PyObject, ob_refcnt));
    _PyJitRef imm = be_arith_i64(
        be, _PyJIT_OP_arith_Shr, rc32,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 31));
    return mj_emit_node(be, _PyJitB_arith_Or(obj_word, imm), _PyJIT_REP_WORD);
}

static _PyJitRef
be_dict_entries_base(MJBlockEmit *be, _PyJitRef dk)
{
    _PyJitRef log2_ib = _PyMethodJit_BeLoadFieldCached(
        be, dk, _PyJIT_FIELD_DictKeys_index_bytes, _PyJIT_REP_I64, -1);
    _PyJitRef idx_bytes = be_arith_i64(
        be, _PyJIT_OP_arith_Shl,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1), log2_ib);
    _PyJitRef ent_off = be_arith_i64(
        be, _PyJIT_OP_arith_Add, idx_bytes,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                             (int64_t)offsetof(PyDictKeysObject, dk_indices)));
    return mj_emit_node(be, _PyJitB_obj_AddressAt(dk, ent_off), _PyJIT_REP_PTR);
}

/* Emit a BOOL SSA ref that is true iff non-null dict entry value `v` is
 * uncounted (inline int/float or immortal object, i.e., no refcount on heap). */
static _PyJitRef
be_dict_entry_is_uncounted(MJBlockEmit *be, _PyJitRef v)
{
    return mj_emit_node(be, _PyJitB_val_IsUncounted(v), _PyJIT_REP_BOOL);
}

/* Guard that `it_obj->di_result == NULL` and both `key_val` and `val_val` are
 * uncounted (inline or immortal).  If `di_result != NULL` (e.g., an earlier
 * `next(it)` cached a pair whose old elements must be released on this step)
 * or either element is refcounted (whose lifetime must be extended by
 * `di_result` across the loop body), branch to `sp->slow_bid`
 * (`_PyRop_DictItemsStep`) before advancing `di_pos` or `di_len`. */
static int
be_guard_dict_items_no_di_result_effect(MJBlockEmit *be,
                                        const MJDictItemsUnpackSpec *sp,
                                        _PyJitRef it_obj,
                                        _PyJitRef key_val,
                                        _PyJitRef val_val)
{
    _PyJitRef di_res = _PyMethodJit_BeLoadAtOff(
        be, it_obj, (int64_t)offsetof(_PyDictIterObject, di_result),
        _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, di_res,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                     sp->slow_bid) < 0)
    {
        return -1;
    }
    if (_PyMethodJit_BeEmitGuard(
            be, be_dict_entry_is_uncounted(be, key_val), sp->slow_bid) < 0)
    {
        return -1;
    }
    if (_PyMethodJit_BeEmitGuard(
            be, be_dict_entry_is_uncounted(be, val_val), sp->slow_bid) < 0)
    {
        return -1;
    }
    return 0;
}

static int
emit_dict_items_commit_kv(MJBlockEmit *be, const MJDictItemsUnpackSpec *sp,
                          _PyJitRef it_obj, _PyJitRef i_ref, _PyJitRef len_ref,
                          _PyJitRef key_val, _PyJitRef val_val)
{
    if (be_guard_dict_items_no_di_result_effect(
            be, sp, it_obj, key_val, val_val) < 0)
    {
        return -1;
    }
    _PyJitRef next_i = be_arith_i64(
        be, _PyJIT_OP_arith_Add, i_ref,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyJitRef next_len = be_arith_i64(
        be, _PyJIT_OP_arith_Sub, len_ref,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    be_store_field(be, it_obj, _PyJIT_FIELD_DictIter_pos, -1, next_i);
    be_store_field(be, it_obj, _PyJIT_FIELD_DictIter_len, -1, next_len);

    _PyJitRef k_dup = _PyMethodJit_BeDup(be, key_val);
    _PyJitRef v_dup = _PyMethodJit_BeDup(be, val_val);

    _PyJitRef old_item = _PyMethodJit_BeLoadHome(be, sp->dst_slot);
    _PyMethodJit_BeStoreHome(be, sp->dst_slot,
                             _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
    _PyMethodJit_BeSetWord(be, sp->w1);
    _PyMethodJit_BeClose(be, old_item);
    _PyJitRef old0 = _PyMethodJit_BeLoadHome(be, sp->dst0);
    _PyMethodJit_BeStoreHome(be, sp->dst0, k_dup);
    _PyMethodJit_BeClose(be, old0);
    _PyJitRef old1 = _PyMethodJit_BeLoadHome(be, sp->dst1);
    _PyMethodJit_BeStoreHome(be, sp->dst1, v_dup);
    _PyMethodJit_BeClose(be, old1);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = sp->after_bid;
    return 0;
}

static int
emit_dict_iter_exhaust_blocks(MJMethod *m, uint32_t w, int iter_slot,
                              MJFramePhase phase, int32_t exhaust_null_bid,
                              int32_t exhaust_d_bid, int32_t slow_bid,
                              int32_t end_bid, int16_t end_pslot)
{
    /* Exhausted with di_dict == NULL */
    MJBlockEmit nbe;
    _PyMethodJit_BeInit(&nbe, m, exhaust_null_bid, w, phase, NULL);
    mj_store_tpl(&nbe, JIT_TPL_SLOT(end_pslot),
        _PyMethodJit_BeConst(&nbe, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_None)));
    be_block(&nbe)->term = MJ_TERM_JUMP;
    be_block(&nbe)->succ[0] = end_bid;

    /* Exhausted with di_pos >= dk_nentries (guard di_pos >= 0, clear di_dict, close d) */
    MJBlockEmit ebe;
    _PyMethodJit_BeInit(&ebe, m, exhaust_d_bid, w, phase, NULL);
    _PyJitRef it = mj_emit_node(
                       &ebe,
                       _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&ebe, iter_slot)),
                       _PyJIT_REP_PTR);
    _PyJitRef pos = _PyMethodJit_BeLoadFieldCached(
        &ebe, it, _PyJIT_FIELD_DictIter_pos, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&ebe, _PyJIT_OP_arith_Le,
                     _PyMethodJit_BeConst(&ebe, _PyJIT_REP_I64, 0), pos,
                     slow_bid) < 0) {
        return -1;
    }
    _PyJitRef d_ptr = _PyMethodJit_BeLoadFieldCached(
        &ebe, it, _PyJIT_FIELD_DictIter_dict, _PyJIT_REP_PTR, -1);
    be_store_field(&ebe, it, _PyJIT_FIELD_DictIter_dict, -1,
                   _PyMethodJit_BeConst(&ebe, _PyJIT_REP_PTR, 0));
    _PyJitRef d_val = mj_emit_node(&ebe, _PyJitB_val_FromObject(d_ptr), _PyJIT_REP_WORD);
    _PyMethodJit_BeClose(&ebe, d_val);
    mj_store_tpl(&ebe, JIT_TPL_SLOT(end_pslot),
        _PyMethodJit_BeConst(&ebe, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_None)));
    be_block(&ebe)->term = MJ_TERM_JUMP;
    be_block(&ebe)->succ[0] = end_bid;
    return m->failed ? -1 : 0;
}

static int
emit_dict_items_cold_blocks(MJMethod *m, const MJDictItemsUnpackSpec *sp,
                            int32_t item_bid, int16_t item_pslot,
                            int32_t err_bid)
{
    /* Slow fallback: call _PyRop_DictItemsStep -> ^Item / ^Exhausted / ^Failed */
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, sp->slow_bid, sp->w, sp->phase, NULL);
    MJBlock *sb = &m->blocks[sp->slow_bid];
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = _PyJIT_OP_obj_DictItemsStep;
    sb->u.cases.call_nargs = 1;
    sb->u.cases.ncases = 3;
    sb->u.cases.drain_after = (uint8_t)_PyMethodPlan_NeedsDrainAfter(_PyJIT_OP_obj_DictItemsStep);
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    sb->u.cases.call_args[0] = _PyMethodJit_BeLoadHome(&sbe, sp->iter_slot);
    sb->succ[0] = item_bid;
    sb->succ[1] = sp->end_bid;
    sb->succ[2] = err_bid;
    sb->u.cases.payload_slot[0] = item_pslot;
    sb->u.cases.payload_slot[1] = sp->end_pslot;
    sb->u.cases.payload_slot[2] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;
    sb->u.cases.second_slot[2] = -1;

    return emit_dict_iter_exhaust_blocks(
        m, sp->w, sp->iter_slot, sp->phase,
        sp->exhaust_null_bid, sp->exhaust_d_bid, sp->slow_bid,
        sp->end_bid, sp->end_pslot);
}

static int
emit_dict_items_general_block(MJMethod *m, const MJDictItemsUnpackSpec *sp,
                              int32_t gen_bid)
{
    static_assert(sizeof(PyDictKeyEntry) == 24,
                  "dict_items general fast path assumes 24-byte PyDictKeyEntry");
    MJBlockEmit gbe;
    _PyMethodJit_BeInit(&gbe, m, gen_bid, sp->w, sp->phase, NULL);
    _PyJitRef it_obj = mj_emit_node(
                           &gbe,
                           _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&gbe, sp->iter_slot)),
                           _PyJIT_REP_PTR);
    _PyJitRef d = _PyMethodJit_BeLoadFieldCached(
        &gbe, it_obj, _PyJIT_FIELD_DictIter_dict, _PyJIT_REP_PTR, -1);
    _PyJitRef dk = _PyMethodJit_BeLoadFieldCached(
        &gbe, d, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef i = _PyMethodJit_BeLoadFieldCached(
        &gbe, it_obj, _PyJIT_FIELD_DictIter_pos, _PyJIT_REP_I64, -1);
    _PyJitRef entries = be_dict_entries_base(&gbe, dk);
    _PyJitRef eoff = be_arith_i64(
        &gbe, _PyJIT_OP_arith_Mul, i,
        _PyMethodJit_BeConst(&gbe, _PyJIT_REP_I64, (int64_t)sizeof(PyDictKeyEntry)));
    _PyJitRef ep = mj_emit_node(&gbe, _PyJitB_obj_AddressAt(entries, eoff), _PyJIT_REP_PTR);
    _PyJitRef val = _PyMethodJit_BeLoadFieldCached(
        &gbe, ep, _PyJIT_FIELD_DictKeyEntry_value, _PyJIT_REP_WORD, -1);
    if (be_guard_cmp(&gbe, _PyJIT_OP_arith_Ne, val,
                     _PyMethodJit_BeConst(&gbe, _PyJIT_REP_WORD, 0),
                     sp->slow_bid) < 0) {
        return -1;
    }
    _PyJitRef len = _PyMethodJit_BeLoadFieldCached(
        &gbe, it_obj, _PyJIT_FIELD_DictIter_len, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&gbe, _PyJIT_OP_arith_Ne, len,
                     _PyMethodJit_BeConst(&gbe, _PyJIT_REP_I64, 0),
                     sp->slow_bid) < 0) {
        return -1;
    }
    _PyJitRef key_val = _PyMethodJit_BeLoadFieldCached(
        &gbe, ep, _PyJIT_FIELD_DictKeyEntry_key, _PyJIT_REP_WORD, -1);
    if (emit_dict_items_commit_kv(&gbe, sp, it_obj, i, len, key_val, val) < 0) {
        return -1;
    }
    return m->failed ? -1 : 0;
}

typedef struct {
    _PyJitRef pos;
    _PyJitRef entry;
    _PyJitRef val;
    _PyJitRef len;
} MJDictUnicodeProbe;

/* Guard and probe the next combined-Unicode entry of a _PyDictIterObject:
 * verifies non-exhausted dict, unchanged ma_used, combined table (ma_values ==
 * NULL), pos < dk_nentries, Unicode keys table (general tables branch to
 * gen_bid), non-empty slot value, and non-zero remaining length. */
static int
be_probe_dict_iter_unicode(MJBlockEmit *be, _PyJitRef it_obj,
                           int32_t exhaust_null_bid, int32_t exhaust_d_bid,
                           int32_t gen_bid, int32_t slow_bid,
                           MJDictUnicodeProbe *out)
{
    _PyJitRef d = _PyMethodJit_BeLoadFieldCached(
        be, it_obj, _PyJIT_FIELD_DictIter_dict, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, d,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                     exhaust_null_bid) < 0) {
        return -1;
    }
    _PyJitRef di_used = _PyMethodJit_BeLoadFieldCached(
        be, it_obj, _PyJIT_FIELD_DictIter_used, _PyJIT_REP_I64, -1);
    _PyJitRef ma_used = _PyMethodJit_BeLoadFieldCached(
        be, d, _PyJIT_FIELD_Dict_used, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, di_used, ma_used, slow_bid) < 0) {
        return -1;
    }
    _PyJitRef ma_values = _PyMethodJit_BeLoadFieldCached(
        be, d, _PyJIT_FIELD_Dict_values, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ma_values,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0), slow_bid) < 0) {
        return -1;
    }
    _PyJitRef dk = _PyMethodJit_BeLoadFieldCached(
        be, d, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef n = _PyMethodJit_BeLoadFieldCached(
        be, dk, _PyJIT_FIELD_DictKeys_nentries, _PyJIT_REP_I64, -1);
    _PyJitRef i = _PyMethodJit_BeLoadFieldCached(
        be, it_obj, _PyJIT_FIELD_DictIter_pos, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, i, n, exhaust_d_bid) < 0) {
        return -1;
    }
    _PyJitRef dk_kind = _PyMethodJit_BeLoadFieldCached(
        be, dk, _PyJIT_FIELD_DictKeys_kind, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, dk_kind,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)DICT_KEYS_GENERAL),
                     gen_bid) < 0) {
        return -1;
    }
    _PyJitRef entries = be_dict_entries_base(be, dk);
    _PyJitRef ep = be_ptr_at_indexed_off(be, entries, i, 4, 0);
    _PyJitRef val = _PyMethodJit_BeLoadFieldCached(
        be, ep, _PyJIT_FIELD_UnicodeEntry_value, _PyJIT_REP_WORD, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, val,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0), slow_bid) < 0) {
        return -1;
    }
    _PyJitRef len = _PyMethodJit_BeLoadFieldCached(
        be, it_obj, _PyJIT_FIELD_DictIter_len, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, len,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), slow_bid) < 0) {
        return -1;
    }
    out->pos = i;
    out->entry = ep;
    out->val = val;
    out->len = len;
    return 0;
}

/* Guard and probe the next combined-General entry of a _PyDictIterObject:
 * verifies non-exhausted dict, unchanged ma_used, combined table (ma_values ==
 * NULL), pos < dk_nentries, General keys table (Unicode tables branch to
 * non_gen_bid), non-empty slot value, and non-zero remaining length. */
static int
be_probe_dict_iter_general(MJBlockEmit *be, _PyJitRef it_obj,
                           int32_t exhaust_null_bid, int32_t exhaust_d_bid,
                           int32_t non_gen_bid, int32_t slow_bid,
                           MJDictUnicodeProbe *out)
{
    _PyJitRef d = _PyMethodJit_BeLoadFieldCached(
        be, it_obj, _PyJIT_FIELD_DictIter_dict, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, d,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                     exhaust_null_bid) < 0) {
        return -1;
    }
    _PyJitRef di_used = _PyMethodJit_BeLoadFieldCached(
        be, it_obj, _PyJIT_FIELD_DictIter_used, _PyJIT_REP_I64, -1);
    _PyJitRef ma_used = _PyMethodJit_BeLoadFieldCached(
        be, d, _PyJIT_FIELD_Dict_used, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, di_used, ma_used, slow_bid) < 0) {
        return -1;
    }
    _PyJitRef ma_values = _PyMethodJit_BeLoadFieldCached(
        be, d, _PyJIT_FIELD_Dict_values, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ma_values,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0), slow_bid) < 0) {
        return -1;
    }
    _PyJitRef dk = _PyMethodJit_BeLoadFieldCached(
        be, d, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef n = _PyMethodJit_BeLoadFieldCached(
        be, dk, _PyJIT_FIELD_DictKeys_nentries, _PyJIT_REP_I64, -1);
    _PyJitRef i = _PyMethodJit_BeLoadFieldCached(
        be, it_obj, _PyJIT_FIELD_DictIter_pos, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, i, n, exhaust_d_bid) < 0) {
        return -1;
    }
    _PyJitRef dk_kind = _PyMethodJit_BeLoadFieldCached(
        be, dk, _PyJIT_FIELD_DictKeys_kind, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, dk_kind,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)DICT_KEYS_GENERAL),
                     non_gen_bid) < 0) {
        return -1;
    }
    _PyJitRef entries = be_dict_entries_base(be, dk);
    _PyJitRef eoff = be_arith_i64(
        be, _PyJIT_OP_arith_Mul, i,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)sizeof(PyDictKeyEntry)));
    _PyJitRef ep = mj_emit_node(be, _PyJitB_obj_AddressAt(entries, eoff), _PyJIT_REP_PTR);
    _PyJitRef val = _PyMethodJit_BeLoadFieldCached(
        be, ep, _PyJIT_FIELD_DictKeyEntry_value, _PyJIT_REP_WORD, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, val,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0), slow_bid) < 0) {
        return -1;
    }
    _PyJitRef len = _PyMethodJit_BeLoadFieldCached(
        be, it_obj, _PyJIT_FIELD_DictIter_len, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, len,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), slow_bid) < 0) {
        return -1;
    }
    out->pos = i;
    out->entry = ep;
    out->val = val;
    out->len = len;
    return 0;
}

int
_PyMethodLower_TryInlineDictItemsStep(const MJInlineSite *site, MJBlockEmit *be,
                           const _PyJitRef *args, const _PyFbHeader *fh,
                           int32_t item_bid, int16_t item_pslot,
                           int32_t end_bid, int16_t end_pslot,
                           int32_t err_bid)
{
    static_assert(sizeof(PyDictUnicodeEntry) == 16,
                  "dict_items unicode fast path assumes 16-byte PyDictUnicodeEntry");
    MJMethod *m = site->m;
    if (site->ic != NULL || m->tier == MJ_TIER_BASELINE ||
        be_block(be)->is_cold || item_pslot < 0 || end_pslot < 0 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 14)
    {
        return 0;
    }
    MJDictItemsUnpackSpec sp = {0};
    if (!match_dict_items_unpack2(m, site->py_word, &sp)) {
        return 0;
    }
    if (be->bid != m->winfo[sp.w].entry_block) {
        return 0;
    }
    MJContainerShape sh = _PyMethodLower_ReadContainerShape(
        site, fh, be_block(be)->is_cold, MJ_COP_DICT_ITER);
    MJContainerPlan plan = _PyMethodLower_PlanContainerOp(&sh, MJ_DKEY_DYNAMIC);
    if (plan.dk_layout == MJ_CDICT_DK_SPLIT) {
        return 0;
    }
    int emit_gen_sib = (plan.dk_layout == MJ_CDICT_DK_ANY);
    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t exhaust_null_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t exhaust_d_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t gen_bid = slow_bid;
    if (emit_gen_sib) {
        gen_bid = _PyMethodJit_NewBlock(m, -1, 1);
    }
    if (slow_bid < 0 || exhaust_null_bid < 0 || exhaust_d_bid < 0 || gen_bid < 0) {
        return -1;
    }
    sp.slow_bid = slow_bid;
    sp.exhaust_null_bid = exhaust_null_bid;
    sp.exhaust_d_bid = exhaust_d_bid;
    sp.end_bid = end_bid;
    sp.end_pslot = end_pslot;
    sp.phase = be->frame_phase;

    /* Hoist w1's body gate onto w so any respecialization/monitoring of
     * Unpack diverts before ForIter.DictItems runs. */
    int32_t w1_bid = m->winfo[sp.w1].entry_block;
    _PyMethodJit_HoistBodyGate(m, (uint32_t)w1_bid, m->winfo[sp.w].entry_block);
    m->blocks[w1_bid].no_ext_entry = 1;

    if (emit_dict_items_cold_blocks(m, &sp, item_bid, item_pslot, err_bid) < 0) {
        return -1;
    }
    if (emit_gen_sib && emit_dict_items_general_block(m, &sp, gen_bid) < 0) {
        return -1;
    }

    _PyJitRef it_obj = mj_emit_node(be, _PyJitB_val_AsObject(args[0]), _PyJIT_REP_PTR);
    MJDictUnicodeProbe probe;
    if (plan.dk_layout == MJ_CDICT_DK_GENERAL) {
        if (be_probe_dict_iter_general(be, it_obj, exhaust_null_bid,
                                       exhaust_d_bid, slow_bid, slow_bid,
                                       &probe) < 0)
        {
            return -1;
        }
        _PyJitRef key_val = _PyMethodJit_BeLoadFieldCached(
            be, probe.entry, _PyJIT_FIELD_DictKeyEntry_key, _PyJIT_REP_WORD, -1);
        if (emit_dict_items_commit_kv(be, &sp, it_obj, probe.pos, probe.len,
                                      key_val, probe.val) < 0)
        {
            return -1;
        }
        return m->failed ? -1 : 1;
    }

    /* Hot combined-Unicode fast path directly in `be` (0 tpl spills!) */
    if (be_probe_dict_iter_unicode(be, it_obj, exhaust_null_bid, exhaust_d_bid,
                                   gen_bid, slow_bid, &probe) < 0)
    {
        return -1;
    }
    _PyJitRef key_word = _PyMethodJit_BeLoadAtOff(
        be, probe.entry, _PyJit_Fields[_PyJIT_FIELD_UnicodeEntry_key].offset,
        _PyJIT_REP_WORD);
    _PyJitRef key_val = be_tag_nonnum_obj_value(be, key_word);
    if (emit_dict_items_commit_kv(be, &sp, it_obj, probe.pos, probe.len,
                                  key_val, probe.val) < 0)
    {
        return -1;
    }
    return m->failed ? -1 : 1;
}

/* Inline combined-Unicode or General dict iteration for ForIter.Slot when
 * the iterator is PyDictIterKey_Type (for k in d / d.keys()) or
 * PyDictIterValue_Type (for v in d.values()). */
int
_PyMethodLower_TryInlineDictSlotStep(const MJInlineSite *site, uint16_t *next_slot,
                          MJBlockEmit *be, const _PyJitRef *args,
                          const _PyFbHeader *fh,
                          int32_t item_bid, int16_t item_pslot,
                          int32_t end_bid, int16_t end_pslot,
                          int32_t err_bid)
{
    static_assert(sizeof(PyDictUnicodeEntry) == 16,
                  "dict_slot unicode fast path assumes 16-byte PyDictUnicodeEntry");
    static_assert(sizeof(PyDictKeyEntry) == 24,
                  "dict_slot general fast path assumes 24-byte PyDictKeyEntry");
    MJMethod *m = site->m;
    if (site->ic != NULL || m->tier == MJ_TIER_BASELINE ||
        be_block(be)->is_cold || site->handler != ROP_HANDLER_ForIter_Slot ||
        item_pslot < 0 || end_pslot < 0 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 12 ||
        PyDictIterKey_Type.tp_basicsize != (Py_ssize_t)sizeof(_PyDictIterObject) ||
        PyDictIterValue_Type.tp_basicsize != (Py_ssize_t)sizeof(_PyDictIterObject))
    {
        return 0;
    }
    MJContainerShape sh = _PyMethodLower_ReadContainerShape(
        site, fh, be_block(be)->is_cold, MJ_COP_DICT_ITER);
    MJContainerPlan plan = _PyMethodLower_PlanContainerOp(&sh, MJ_DKEY_DYNAMIC);
    if (plan.dk_layout == MJ_CDICT_DK_SPLIT) {
        return 0;
    }
    uint32_t w = site->py_word;
    int iter_slot = (int)IR_B(m->words[site->word_idx]);
    MJFramePhase phase = be->frame_phase;

    JitTplSlot val_tpl_slot = JIT_TPL_SLOT_NONE;
    if (!special_try_alloc_tpl(m, next_slot, 1, &val_tpl_slot)) {
        return 0;
    }
    int16_t val_tpl = (int16_t)val_tpl_slot.idx;
    int emit_gen_sib = (plan.dk_layout == MJ_CDICT_DK_ANY);
    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t exhaust_null_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t exhaust_d_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t gen_bid = slow_bid;
    if (emit_gen_sib) {
        gen_bid = _PyMethodJit_NewBlock(m, -1, 1);
    }
    int32_t val_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (slow_bid < 0 || exhaust_null_bid < 0 || exhaust_d_bid < 0 ||
        gen_bid < 0 || val_bid < 0)
    {
        return -1;
    }

    /* Cold fallback: call _PyRop_SlotStep(thread, frame, iter) */
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_bid, w, phase, NULL);
    MJBlock *sb = &m->blocks[slow_bid];
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = _PyJIT_OP_obj_SlotStep;
    sb->u.cases.call_nargs = 3;
    sb->u.cases.ncases = 3;
    sb->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_SlotStep);
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    sb->u.cases.call_args[0] = _PyMethodJit_BeThread(&sbe);
    sb->u.cases.call_args[1] = _PyMethodJit_BeFrame(&sbe);
    sb->u.cases.call_args[2] = _PyMethodJit_BeLoadHome(&sbe, iter_slot);
    sb->succ[0] = item_bid;
    sb->succ[1] = end_bid;
    sb->succ[2] = err_bid;
    sb->u.cases.payload_slot[0] = item_pslot;
    sb->u.cases.payload_slot[1] = end_pslot;
    sb->u.cases.payload_slot[2] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;
    sb->u.cases.second_slot[2] = -1;

    if (emit_dict_iter_exhaust_blocks(m, w, iter_slot, phase,
                                      exhaust_null_bid, exhaust_d_bid, slow_bid,
                                      end_bid, end_pslot) < 0)
    {
        return -1;
    }

    /* Publish dict value (shared by Unicode & General tables) */
    MJBlockEmit vbe;
    _PyMethodJit_BeInit(&vbe, m, val_bid, w, phase, NULL);
    _PyJitRef v_val = mj_load_tpl(&vbe, JIT_TPL_SLOT(val_tpl), _PyJIT_REP_WORD);
    _PyJitRef v_dup = _PyMethodJit_BeDup(&vbe, v_val);
    mj_store_tpl(&vbe, JIT_TPL_SLOT(item_pslot), v_dup);
    be_block(&vbe)->term = MJ_TERM_JUMP;
    be_block(&vbe)->succ[0] = item_bid;

    if (emit_gen_sib) {
        /* General-keys cold sibling (polymorphic/unobserved tables only) */
        MJBlockEmit gbe;
        _PyMethodJit_BeInit(&gbe, m, gen_bid, w, phase, NULL);
        _PyJitRef git = mj_emit_node(
                            &gbe,
                            _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&gbe, iter_slot)),
                            _PyJIT_REP_PTR);
        _PyJitRef gd = _PyMethodJit_BeLoadFieldCached(
            &gbe, git, _PyJIT_FIELD_DictIter_dict, _PyJIT_REP_PTR, -1);
        _PyJitRef gdk = _PyMethodJit_BeLoadFieldCached(
            &gbe, gd, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
        _PyJitRef gi = _PyMethodJit_BeLoadFieldCached(
            &gbe, git, _PyJIT_FIELD_DictIter_pos, _PyJIT_REP_I64, -1);
        _PyJitRef gentries = be_dict_entries_base(&gbe, gdk);
        _PyJitRef geoff = be_arith_i64(
            &gbe, _PyJIT_OP_arith_Mul, gi,
            _PyMethodJit_BeConst(&gbe, _PyJIT_REP_I64, (int64_t)sizeof(PyDictKeyEntry)));
        _PyJitRef gep = mj_emit_node(&gbe, _PyJitB_obj_AddressAt(gentries, geoff), _PyJIT_REP_PTR);
        _PyJitRef gval = _PyMethodJit_BeLoadFieldCached(
            &gbe, gep, _PyJIT_FIELD_DictKeyEntry_value, _PyJIT_REP_WORD, -1);
        if (be_guard_cmp(&gbe, _PyJIT_OP_arith_Ne, gval,
                         _PyMethodJit_BeConst(&gbe, _PyJIT_REP_WORD, 0),
                         slow_bid) < 0) {
            return -1;
        }
        _PyJitRef glen = _PyMethodJit_BeLoadFieldCached(
            &gbe, git, _PyJIT_FIELD_DictIter_len, _PyJIT_REP_I64, -1);
        if (be_guard_cmp(&gbe, _PyJIT_OP_arith_Ne, glen,
                         _PyMethodJit_BeConst(&gbe, _PyJIT_REP_I64, 0),
                         slow_bid) < 0) {
            return -1;
        }
        be_store_field(&gbe, git, _PyJIT_FIELD_DictIter_pos, -1,
                       be_arith_i64(&gbe, _PyJIT_OP_arith_Add, gi,
                                    _PyMethodJit_BeConst(&gbe, _PyJIT_REP_I64, 1)));
        be_store_field(&gbe, git, _PyJIT_FIELD_DictIter_len, -1,
                       be_arith_i64(&gbe, _PyJIT_OP_arith_Sub, glen,
                                    _PyMethodJit_BeConst(&gbe, _PyJIT_REP_I64, 1)));
        mj_store_tpl(&gbe, JIT_TPL_SLOT(val_tpl), gval);
        _PyJitRef gtp = _PyMethodJit_BeLoadFieldCached(
            &gbe, git, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(&gbe, _PyJIT_OP_arith_Eq, gtp,
                         _PyMethodJit_BeConst(&gbe, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyDictIterKey_Type),
                         val_bid) < 0) {
            return -1;
        }
        _PyJitRef gk_val = _PyMethodJit_BeLoadFieldCached(
            &gbe, gep, _PyJIT_FIELD_DictKeyEntry_key, _PyJIT_REP_WORD, -1);
        _PyJitRef gk_dup = _PyMethodJit_BeDup(&gbe, gk_val);
        mj_store_tpl(&gbe, JIT_TPL_SLOT(item_pslot), gk_dup);
        be_block(&gbe)->term = MJ_TERM_JUMP;
        be_block(&gbe)->succ[0] = item_bid;
    }

    /* Hot fast path directly in `be` (selected layout only) */
    _PyJitRef it_obj = mj_emit_node(be, _PyJitB_val_AsObject(args[2]), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, it_obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef is_key = be_cmp_bool(
        be, _PyJIT_OP_arith_Eq, tp,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyDictIterKey_Type));
    _PyJitRef is_val = be_cmp_bool(
        be, _PyJIT_OP_arith_Eq, tp,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyDictIterValue_Type));
    _PyJitRef is_kv = mj_emit_node(be, _PyJitB_arith_Or(is_key, is_val), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, is_kv, slow_bid) < 0) {
        return -1;
    }
    MJDictUnicodeProbe probe;
    if (plan.dk_layout == MJ_CDICT_DK_GENERAL) {
        if (be_probe_dict_iter_general(be, it_obj, exhaust_null_bid,
                                       exhaust_d_bid, slow_bid, slow_bid,
                                       &probe) < 0)
        {
            return -1;
        }
        be_store_field(be, it_obj, _PyJIT_FIELD_DictIter_pos, -1,
                       be_arith_i64(be, _PyJIT_OP_arith_Add, probe.pos,
                                    _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1)));
        be_store_field(be, it_obj, _PyJIT_FIELD_DictIter_len, -1,
                       be_arith_i64(be, _PyJIT_OP_arith_Sub, probe.len,
                                    _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1)));
        mj_store_tpl(be, JIT_TPL_SLOT(val_tpl), probe.val);
        if (_PyMethodJit_BeEmitGuard(be, is_key, val_bid) < 0) {
            return -1;
        }
        _PyJitRef gk_val = _PyMethodJit_BeLoadFieldCached(
            be, probe.entry, _PyJIT_FIELD_DictKeyEntry_key, _PyJIT_REP_WORD, -1);
        _PyJitRef gk_dup = _PyMethodJit_BeDup(be, gk_val);
        mj_store_tpl(be, JIT_TPL_SLOT(item_pslot), gk_dup);
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = item_bid;
        return m->failed ? -1 : 1;
    }

    if (be_probe_dict_iter_unicode(be, it_obj, exhaust_null_bid, exhaust_d_bid,
                                   gen_bid, slow_bid, &probe) < 0)
    {
        return -1;
    }
    be_store_field(be, it_obj, _PyJIT_FIELD_DictIter_pos, -1,
                   be_arith_i64(be, _PyJIT_OP_arith_Add, probe.pos,
                                _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1)));
    be_store_field(be, it_obj, _PyJIT_FIELD_DictIter_len, -1,
                   be_arith_i64(be, _PyJIT_OP_arith_Sub, probe.len,
                                _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1)));
    mj_store_tpl(be, JIT_TPL_SLOT(val_tpl), probe.val);
    if (_PyMethodJit_BeEmitGuard(be, is_key, val_bid) < 0) {
        return -1;
    }
    _PyJitRef uk_word = _PyMethodJit_BeLoadAtOff(
        be, probe.entry, _PyJit_Fields[_PyJIT_FIELD_UnicodeEntry_key].offset,
        _PyJIT_REP_WORD);
    _PyJitRef uk_val = be_tag_nonnum_obj_value(be, uk_word);
    _PyJitRef uk_dup = _PyMethodJit_BeDup(be, uk_val);
    mj_store_tpl(be, JIT_TPL_SLOT(item_pslot), uk_dup);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = item_bid;
    return m->failed ? -1 : 1;
}

/* collections.deque.append (unbound DescriptorFast & bound BuiltinFast) is
 * handled through lower/intrinsics.c via the shared intrinsic registry. */
#endif

#endif  /* _PY_JIT_SUPPORTED */
