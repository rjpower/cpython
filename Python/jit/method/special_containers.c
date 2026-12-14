/* Hand-lowered container, unpack, binary, str, and iteration specializations
 * for the method JIT (Python/jit/method/special_containers.c). */

#include "Python.h"
#include "pycore_backoff.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_collections.h"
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
#include "jit_intrinsic_emit.h"
#include "jit_intrinsics.h"
#include "jit_ir.h"
#include "pycore_list.h"
#include "pycore_long_value.h"
#include "pycore_object.h"
#include "pycore_object_alloc.h"
#include "pycore_pyhash.h"
#include "pycore_range.h"
#include "pycore_rop_metadata.h"
#include "pycore_runtime.h"
#include "pycore_setobject.h"
#include "pycore_tuple.h"
#include "pycore_typeobject.h"
#include "pycore_unicodeobject.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "special.h"

/* Inline _PyFb_TickQuiet(fb): fast-path decrement when counter >= (1 << BACKOFF_BITS)
 * (value >= 1), else check cold whether counter == UNREACHABLE_BACKOFF (7, quiet
 * without storing) or < UNREACHABLE_BACKOFF (0..6, jump to due_bid). Prevents
 * wrapping UNREACHABLE_BACKOFF to 0xFFFF. */
static int
be_emit_fb_tick(MJBlockEmit *be, _PyFbHeader *fb, int32_t due_bid)
{
    if (fb == NULL || fb == _PyIR_FbEntry(be->m->words, IR_FB_SHARED) ||
        backoff_counter_is_unreachable(fb->counter)) {
        return 0;
    }
    static_assert(sizeof(fb->counter.value_and_backoff) == 2,
                  "fb.Tick inline assumes 16-bit backoff counter");
    MJMethod *m = be->m;
    uint32_t w = be->py_word;
    MJFramePhase phase = be->frame_phase;
    uint8_t is_cold = be_block(be)->is_cold;
    int32_t low_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t cont_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    if (low_bid < 0 || cont_bid < 0) {
        return -1;
    }
    _PyJitRef fb_ptr = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                            (int64_t)(uintptr_t)fb);
    _PyJitRef cur = _PyMethodJit_BeLoadFieldCached(
        be, fb_ptr, _PyJIT_FIELD_FbHeader_counter, _PyJIT_REP_I64, -1);
    _PyJitRef dec_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Le, _PyJIT_REP_BOOL,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1 << BACKOFF_BITS), cur);
    if (_PyMethodJit_BeEmitGuard(be, dec_ok, low_bid) < 0) {
        return -1;
    }
    _PyJitRef next = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Sub, _PyJIT_REP_I64,
        cur, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1 << BACKOFF_BITS));
    be_store_field(be, fb_ptr, _PyJIT_FIELD_FbHeader_counter, -1, next);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = cont_bid;

    MJBlockEmit lbe;
    _PyMethodJit_BeInit(&lbe, m, low_bid, w, phase, NULL);
    _PyJitRef l_fb = _PyMethodJit_BeConst(&lbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)fb);
    _PyJitRef l_cur = _PyMethodJit_BeLoadFieldCached(
        &lbe, l_fb, _PyJIT_FIELD_FbHeader_counter, _PyJIT_REP_I64, -1);
    _PyJitRef is_unreach = _PyMethodJit_BeEmitBinop(
        &lbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        l_cur, _PyMethodJit_BeConst(&lbe, _PyJIT_REP_I64, UNREACHABLE_BACKOFF));
    if (_PyMethodJit_BeEmitGuard(&lbe, is_unreach, due_bid) < 0) {
        return -1;
    }
    be_block(&lbe)->term = MJ_TERM_JUMP;
    be_block(&lbe)->succ[0] = cont_bid;

    _PyMethodJit_BeInit(be, m, cont_bid, w, phase, NULL);
    return m->failed ? -1 : 0;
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

#if defined(_Py_NO_GC_HEAD) && !defined(Py_TRACE_REFS) && !defined(Py_STATS)
/* Return 1 when Unpack.Tuple(2) at `bid` cannot receive a PEA-sinkable local
 * or inlined tuple allocation (e.g. direct resume from an out-of-line call or
 * dict.items() step), so inline refcnt-1 tuples[1] freelist recycle is safe
 * without interfering with PEA. */
static int
unpack_allow_inline_tuple2_recycle(const MJMethod *m, int32_t bid)
{
    int has_jump_pred = 0;
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        const MJBlock *b = &m->blocks[bi];
        if (b->succ[0] == bid || b->succ[1] == bid || b->succ[2] == bid) {
            if (b->py_word >= 0 && (uint32_t)b->py_word < m->nwords) {
                uint32_t h = IR_HANDLER(m->words[b->py_word]);
                if (h == ROP_HANDLER_ForIter_List ||
                    h == ROP_HANDLER_ForIter_Tuple ||
                    h == ROP_HANDLER_ForIter_Indexed) {
                    /* Elements yielded from a list/tuple/indexed sequence are
                     * owned by the container (refcnt >= 2), so inline refcnt-1
                     * recycle can never hit. */
                    return 0;
                }
            }
            if (b->term == MJ_TERM_CASES) {
                if (b->u.cases.call_op == _PyJIT_OP_obj_AllocTuple) {
                    return 0;
                }
            }
            else {
                has_jump_pred = 1;
            }
        }
    }
    if (!has_jump_pred) {
        return 1;
    }
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        const MJBlock *b = &m->blocks[bi];
        if (b->term == MJ_TERM_CASES &&
            b->u.cases.call_op == _PyJIT_OP_obj_AllocTuple) {
            return 0;
        }
        if (b->ir != NULL) {
            for (uint32_t k = 0; k < b->ir->nins; k++) {
                uint16_t op = b->ir->ins[k].op;
                if (op == _PyJIT_OP_obj_AllocTuple) {
                    return 0;
                }
            }
        }
    }
    return 1;
}

/* Inline refcnt-1 exact 2-tuple consumption for Unpack.Tuple(2): steal both
 * elements without INCREF/DECREF and push the tuple straight to
 * r12->freelists->tuples[1], skipping _Py_Dealloc / tuple_dealloc. */
static int
be_emit_unpack_tuple2_recycle(MJBlockEmit *be, uint32_t w, int src_slot,
                              _PyJitRef obj, int32_t next_bid)
{
    MJMethod *m = be->m;
    int32_t slow_pub_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (slow_pub_bid < 0) {
        return -1;
    }

    MJTuple2Freelist fl;
    if (_PyMethodSpecial_GuardTuple2FreelistRecycle(be, obj, slow_pub_bid, &fl) < 0) {
        return -1;
    }

    /* Commit: steal ob_item[0..1], clear src_slot, push tuple to tuples[1]. */
    _PyJitRef elem0 = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, 0);
    _PyJitRef elem1 = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, 1);
    _PyMethodJit_BeStoreHome(be, src_slot,
                             _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
    _PyMethodSpecial_CommitTuple2FreelistRecycle(be, obj, &fl);

    const _PyIRWord *whead = &m->words[w];
    int dst0 = _PyIR_SpanElement(whead, ROP_HANDLER_Unpack_Generic, 0);
    int dst1 = _PyIR_SpanElement(whead, ROP_HANDLER_Unpack_Generic, 1);
    _PyJitRef old0 = _PyMethodJit_BeLoadHome(be, dst0);
    _PyMethodJit_BeStoreHome(be, dst0, elem0);
    _PyJitRef old1 = _PyMethodJit_BeLoadHome(be, dst1);
    _PyMethodJit_BeStoreHome(be, dst1, elem1);
    _PyMethodJit_BeClose(be, old0);
    _PyMethodJit_BeClose(be, old1);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = next_bid;

    /* Cold fallback when refcnt > 1, freelist full, or ref_tracer active. */
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_pub_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sv = _PyMethodJit_BeLoadHome(&sbe, src_slot);
    _PyJitRef sobj = _PyMethodJit_BeEmitUnary(
        &sbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, sv);
    _PyJitRef sitems = _PyMethodJit_BeEmitBinop(
        &sbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, sobj,
        _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64,
                             (int64_t)offsetof(PyTupleObject, ob_item)));
    be_emit_unpack_publish(&sbe, w, src_slot, 0, 2, sitems,
                           _PyJIT_NO_REF, next_bid);
    return m->failed ? -1 : 0;
}
#endif

#if !defined(Py_GIL_DISABLED)
/* Fuse `ForIter.List` / `ForIter.Tuple` immediately followed by `Unpack.Tuple(2)`:
 * fetch ob_item[i] borrowed from the container, guard exact 2-tuple, and unpack
 * ob_item[0..1] directly into dst0/dst1 without DUP/Close or temp-slot churn on
 * the 2-tuple.  Non-2-tuple elements fall back to the original ForIter step
 * block (which still sees untouched tpl[0..2]) -> cold Unpack.Tuple -> miss. */
static int
try_fuse_foriter_seq_unpack2(MJMethod *m, uint32_t w, int src_slot,
                             int32_t bid, int32_t next_bid)
{
    if (w == 0 || m->tier == MJ_TIER_BASELINE || m->blocks[bid].is_cold ||
        m->winfo[w].ebb_head != w || m->winfo[w].is_exc_handler)
    {
        return 0;
    }
    uint32_t w0 = w - 1;
    if (!m->winfo[w0].is_head || !m->winfo[w0].lowered ||
        _PyIR_WordLength(m->words[w0]) != 1)
    {
        return 0;
    }
    uint16_t h0 = m->winfo[w0].handler;
    if (h0 != ROP_HANDLER_ForIter_List && h0 != ROP_HANDLER_ForIter_Tuple) {
        return 0;
    }
    if ((int)IR_A(m->words[w0]) != src_slot) {
        return 0;
    }
    int32_t w0_bid = m->winfo[w0].entry_block;
    if (w0_bid < 0 || m->blocks[w0_bid].is_cold ||
        !m->blocks[w0_bid].has_body_gate ||
        m->blocks[w0_bid].term != MJ_TERM_BRANCH)
    {
        return 0;
    }
    int32_t step_bid = m->blocks[w0_bid].succ[0];
    if (step_bid < 0 || (uint32_t)step_bid >= m->nblocks ||
        m->blocks[step_bid].term != MJ_TERM_JUMP ||
        m->blocks[step_bid].succ[0] != bid)
    {
        return 0;
    }
    for (uint32_t u = 0; u < m->nwords; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(m->words[u]);
        if (_PyMethodJit_StaticTarget(m->words, u) == (int)w) {
            return 0;
        }
        u += ulen ? ulen : 1;
    }
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        const MJBlock *b = &m->blocks[bi];
        for (int s = 0; s < 3; s++) {
            if (b->succ[s] == bid && (int32_t)bi != step_bid) {
                return 0;
            }
            if (b->succ[s] == step_bid && (int32_t)bi != w0_bid) {
                return 0;
            }
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            if (b->guard_targets[g] == bid || b->guard_targets[g] == step_bid) {
                return 0;
            }
        }
    }
    int recv_slot = (int)IR_B(m->words[w0]);
    int cur_slot = recv_slot + 1;
    uint16_t hw = m->winfo[w].handler;
    int dst0 = _PyIR_SpanElement(&m->words[w], hw, 0);
    int dst1 = _PyIR_SpanElement(&m->words[w], hw, 1);
    if (dst0 == recv_slot || dst0 == cur_slot || dst0 == src_slot ||
        dst1 == recv_slot || dst1 == cur_slot || dst1 == src_slot)
    {
        return 0;
    }

    int32_t fused_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (fused_bid < 0) {
        return -1;
    }
    _PyMethodJit_HoistBodyGate(m, (uint32_t)bid, w0_bid);
    m->blocks[bid].no_ext_entry = 1;
    m->blocks[bid].is_cold = 1;
    m->blocks[step_bid].is_cold = 1;
    m->blocks[w0_bid].succ[0] = fused_bid;

    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fused_bid, w0, MJ_FRAME_LIVE, NULL);
    _PyJitRef recv = _PyMethodJit_BeLoadHome(&fbe, recv_slot);
    _PyJitRef recv_obj = _PyMethodJit_BeEmitUnary(
        &fbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, recv);
    _PyJitRef cur = _PyMethodJit_BeLoadHome(&fbe, cur_slot);
    _PyJitRef idx = _PyMethodJit_BeEmitUnary(
        &fbe, _PyJIT_OP_val_UntagIndex, _PyJIT_REP_SIZE, cur);
    _PyJitRef elem = _PyMethodJit_BeLoadFieldIndexed(
        &fbe, recv_obj, idx,
        (h0 == ROP_HANDLER_ForIter_List) ? _PyJIT_FIELD_List_items
                                         : _PyJIT_FIELD_Tuple_items,
        _PyJIT_REP_WORD);
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        &fbe, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, elem);
    if (_PyMethodJit_BeEmitGuard(&fbe, is_obj, step_bid) < 0) {
        return -1;
    }
    _PyJitRef tup = _PyMethodJit_BeEmitUnary(
        &fbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, elem);
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &fbe, tup, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&fbe, _PyJIT_OP_arith_Eq, ttp,
                     _PyMethodJit_BeConst(&fbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     step_bid) < 0) {
        return -1;
    }
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
        &fbe, tup, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&fbe, _PyJIT_OP_arith_Eq, tsz,
                     _PyMethodJit_BeConst(&fbe, _PyJIT_REP_SIZE, 2),
                     step_bid) < 0) {
        return -1;
    }

    /* Commit: advance cursor, dup ob_item[0..1], publish dst0/dst1, clear src_slot */
    _PyJitRef e0 = _PyMethodJit_BeLoadFieldCached(
        &fbe, tup, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, 0);
    _PyJitRef e1 = _PyMethodJit_BeLoadFieldCached(
        &fbe, tup, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, 1);
    _PyJitRef d0 = _PyMethodJit_BeDup(&fbe, e0);
    _PyJitRef d1 = _PyMethodJit_BeDup(&fbe, e1);
    _PyJitRef next_i = be_arith_i64(
        &fbe, _PyJIT_OP_arith_Add, idx,
        _PyMethodJit_BeConst(&fbe, _PyJIT_REP_I64, 1));
    _PyJitRef next_cur = _PyMethodJit_BeEmitUnary(
        &fbe, _PyJIT_OP_val_TagIndex, _PyJIT_REP_WORD, next_i);
    _PyMethodJit_BeStoreHome(&fbe, cur_slot, next_cur);
    _PyJitRef old_src = _PyMethodJit_BeLoadHome(&fbe, src_slot);
    _PyMethodJit_BeStoreHome(&fbe, src_slot,
                             _PyMethodJit_BeConst(&fbe, _PyJIT_REP_WORD, 0));
    _PyJitRef old0 = _PyMethodJit_BeLoadHome(&fbe, dst0);
    _PyMethodJit_BeStoreHome(&fbe, dst0, d0);
    _PyJitRef old1 = _PyMethodJit_BeLoadHome(&fbe, dst1);
    _PyMethodJit_BeStoreHome(&fbe, dst1, d1);
    fbe.py_word = w;
    _PyMethodJit_BeClose(&fbe, old_src);
    _PyMethodJit_BeClose(&fbe, old0);
    _PyMethodJit_BeClose(&fbe, old1);
    be_block(&fbe)->term = MJ_TERM_JUMP;
    be_block(&fbe)->succ[0] = next_bid;
    return m->failed ? -1 : 1;
}
#endif

/* Unpack.Tuple / Unpack.List (GIL, n <= _PY_ROP_PARK): single hot block */
int
_PyMethodSpecial_ExpandUnpackSeq(MJMethod *m, uint32_t w, int is_list)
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

#if !defined(Py_GIL_DISABLED)
    if (!is_list && n == 2 && !src_local) {
        int fr = try_fuse_foriter_seq_unpack2(m, w, src_slot, bid, next_bid);
        if (fr < 0) {
            return -1;
        }
    }
#endif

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
#if defined(_Py_NO_GC_HEAD) && !defined(Py_TRACE_REFS) && !defined(Py_STATS)
        if (n == 2 && !src_local && m->tier != MJ_TIER_BASELINE &&
            !m->blocks[bid].is_cold &&
            unpack_allow_inline_tuple2_recycle(m, bid))
        {
            return be_emit_unpack_tuple2_recycle(&be, w, src_slot, obj, next_bid);
        }
#endif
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
int
_PyMethodSpecial_ExpandUnpackGeneric(MJMethod *m, uint32_t w, int32_t entry_bid,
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
int
_PyMethodSpecial_ExpandBinaryGeneric(MJMethod *m, uint32_t w, int is_add, int32_t entry_bid,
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


int
_PyMethodSpecial_ResolveConstOrHintWord(const MJInlineSite *site, const MJBlockEmit *be,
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

int
_PyMethodSpecial_EmitBakedHintGuard(MJBlockEmit *be, _PyJitRef val_ref, int64_t hint_word,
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


#if SIZEOF_VOID_P > 4 && defined(_Py_COMPACT_ASCII_OBJECT) && !defined(WORDS_BIGENDIAN)
/* Shared Method-JIT 1-char ASCII bitmap check matching Objects/setobject.c
 * (MASK128 in so->smalltable[0..1], MASK64 in so->finger).  On entry, `so`
 * is a known PySetObject* and `ko` is an exact PyUnicodeObject*.  Terminates
 * `be` by jumping to yes_bid/no_bid if the bitmap is ready, or guarding to
 * probe0_bid if the set is not bitmap-ready. */
int
_PyMethodSpecial_EmitSetAsciiBitmapFastpath(MJMethod *m, uint32_t py_word,
                                            MJFramePhase phase,
                                            uint16_t *next_slot,
                                            MJBlockEmit *be,
                                            _PyJitRef so, _PyJitRef ko,
                                            int32_t yes_bid, int32_t no_bid,
                                            int32_t probe0_bid)
{
    static_assert(sizeof(PyASCIIObject) == 32,
                  "Set ASCII fast path assumes 32B PyASCIIObject");
    _PyJitRef sflags = _PyMethodJit_BeLoadU16At(
        be, so, (int64_t)offsetof(PyObject, ob_flags));
    _PyJitRef state = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, sflags,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_Py_SET_ASCII_STATE_MASK));
    _PyJitRef rbit = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, state,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                             (int64_t)_Py_SET_ASCII_STATE_READY_BIT));
    _PyJitRef is_ready = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, rbit,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(be, is_ready, probe0_bid) < 0) {
        return -1;
    }

    /* Any non-1-char or non-compact-ASCII str cannot match a MASK64/MASK128 set. */
    _PyJitRef klen = _PyMethodJit_BeLoadFieldCached(
        be, ko, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
    _PyJitRef len1 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        klen, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    if (_PyMethodJit_BeEmitGuard(be, len1, no_bid) < 0) {
        return -1;
    }
    if (be_guard_compact_ascii(be, ko, no_bid) < 0) {
        return -1;
    }

    int32_t m128_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t m64_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (m128_bid < 0 || m64_bid < 0 || *next_slot + 2u > MJ_EBB_MAX_TPL) {
        m->failed = 1;
        return -1;
    }
    int16_t so_slot = special_alloc_tpl(m, next_slot);
    int16_t ch_slot = special_alloc_tpl(m, next_slot);
    _PyJitRef ch = _PyMethodJit_BeLoadU8At(be, ko, (int64_t)sizeof(PyASCIIObject));
    _PyMethodJit_BeStoreTpl(be, (uint16_t)so_slot, so);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ch_slot, ch);
    _PyJitRef is_m128 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, state,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                             (int64_t)_Py_SET_ASCII_STATE_MASK128));
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = is_m128;
    be_block(be)->succ[0] = m128_bid;
    be_block(be)->succ[1] = m64_bid;

    /* MASK128: 128-bit bitmap in so->smalltable[0..1] (2 uint64_t words) */
    MJBlockEmit b128;
    _PyMethodJit_BeInit(&b128, m, m128_bid, py_word, phase, NULL);
    _PyJitRef s128 = _PyMethodJit_BeLoadTpl(&b128, (uint16_t)so_slot, _PyJIT_REP_PTR);
    _PyJitRef c128 = _PyMethodJit_BeLoadTpl(&b128, (uint16_t)ch_slot, _PyJIT_REP_I64);
    MJIntrinsicSinkCtx sctx128 = { .be = &b128, .fallback_bid = no_bid };
    _PyJitEmitSink sink128 = mj_make_intrinsic_sink(&sctx128);
    _PyJitRef hit128 = _PyJitIntrinsic_EmitSetAsciiMask128Bit(&sink128, s128, c128);
    be_block(&b128)->term = MJ_TERM_BRANCH;
    be_block(&b128)->u.branch.cond = hit128;
    be_block(&b128)->succ[0] = yes_bid;
    be_block(&b128)->succ[1] = no_bid;

    /* MASK64 (cold): if ch >= 64 -> no_bid; else (so->finger >> ch) & 1 */
    MJBlockEmit b64;
    _PyMethodJit_BeInit(&b64, m, m64_bid, py_word, phase, NULL);
    _PyJitRef s64 = _PyMethodJit_BeLoadTpl(&b64, (uint16_t)so_slot, _PyJIT_REP_PTR);
    _PyJitRef c64 = _PyMethodJit_BeLoadTpl(&b64, (uint16_t)ch_slot, _PyJIT_REP_I64);
    _PyJitRef lt64 = _PyMethodJit_BeEmitBinop(
        &b64, _PyJIT_OP_arith_LtU, _PyJIT_REP_BOOL,
        c64, _PyMethodJit_BeConst(&b64, _PyJIT_REP_I64, 64));
    if (_PyMethodJit_BeEmitGuard(&b64, lt64, no_bid) < 0) {
        return -1;
    }
    MJIntrinsicSinkCtx sctx64 = { .be = &b64, .fallback_bid = no_bid };
    _PyJitEmitSink sink64 = mj_make_intrinsic_sink(&sctx64);
    _PyJitRef hit64 = _PyJitIntrinsic_EmitSetAsciiMask64Bit(&sink64, s64, c64);
    be_block(&b64)->term = MJ_TERM_BRANCH;
    be_block(&b64)->u.branch.cond = hit64;
    be_block(&b64)->succ[0] = yes_bid;
    be_block(&b64)->succ[1] = no_bid;
    return m->failed ? -1 : 0;
}
#endif

/* Probe 0..1 of PySetObject->table for exact str or inline int51 keys.
 * Uses linear probe-1 (ep + 16) when (i + LINEAR_PROBES <= mask) and
 * ep0->hash != hash (matching Objects/setobject.c:set_do_lookup). */
static int
emit_set_contains_linear_probe01(const MJInlineSite *site, uint16_t *next_slot,
                                 MJBlockEmit *be, _PyJitRef so,
                                 _PyJitRef item, _PyJitRef hash,
                                 int32_t yes_bid, int32_t no_bid,
                                 int32_t fallback_bid)
{
    static_assert(sizeof(setentry) == 16,
                  "Set probe01 assumes 16-byte setentry");
    MJMethod *m = site->m;
    MJFramePhase phase = be->frame_phase;
    int32_t miss0_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t probe1_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t miss1_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (miss0_bid < 0 || probe1_bid < 0 || miss1_bid < 0) {
        return -1;
    }

    _PyJitRef mask = _PyMethodJit_BeLoadFieldCached(
        be, so, _PyJIT_FIELD_Set_mask, _PyJIT_REP_I64, -1);
    _PyJitRef table = _PyMethodJit_BeLoadFieldCached(
        be, so, _PyJIT_FIELD_Set_table, _PyJIT_REP_PTR, -1);
    _PyJitRef idx = be_arith_i64(be, _PyJIT_OP_arith_And, hash, mask);
    MJIntrinsicSinkCtx sctx = { .be = be, .fallback_bid = fallback_bid };
    _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
    _PyJitRef eptr = _PyJitIntrinsic_EmitSetEntryPtr(&sink, table, idx);
    _PyJitRef ekey = _PyMethodJit_BeLoadAtOff(
        be, eptr, (int64_t)offsetof(setentry, key), _PyJIT_REP_WORD);

    int16_t ekey_slot = special_alloc_tpl(m, next_slot);
    int16_t eptr_slot = special_alloc_tpl(m, next_slot);
    int16_t idx_slot = special_alloc_tpl(m, next_slot);
    int16_t mask_slot = special_alloc_tpl(m, next_slot);
    int16_t hash_slot = special_alloc_tpl(m, next_slot);
    int16_t item_tpl = special_alloc_tpl(m, next_slot);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ekey_slot, ekey);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)eptr_slot, eptr);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)idx_slot, idx);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)mask_slot, mask);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)hash_slot, hash);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)item_tpl, item);

    _PyJitRef hit = be_cmp_bool(be, _PyJIT_OP_arith_Eq, ekey, item);
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = hit;
    be_block(be)->succ[0] = yes_bid;
    be_block(be)->succ[1] = miss0_bid;

    /* Slot 0 miss: NULL -> no_bid; else check linear probe-1 eligibility. */
    MJBlockEmit m0;
    _PyMethodJit_BeInit(&m0, m, miss0_bid, site->py_word, phase, NULL);
    _PyJitRef mk0 = _PyMethodJit_BeLoadTpl(&m0, (uint16_t)ekey_slot, _PyJIT_REP_WORD);
    _PyJitRef is_empty0 = be_cmp_bool(
        &m0, _PyJIT_OP_arith_Eq, mk0,
        _PyMethodJit_BeConst(&m0, _PyJIT_REP_WORD, 0));
    be_block(&m0)->term = MJ_TERM_BRANCH;
    be_block(&m0)->u.branch.cond = is_empty0;
    be_block(&m0)->succ[0] = no_bid;
    be_block(&m0)->succ[1] = probe1_bid;

    /* Linear probe-1 (LINEAR_PROBES == 9): valid iff idx + 9 <= mask and
     * ep0->hash != hash (note: dummy has hash == -1, while our hash != -1,
     * so ep0->hash != hash holds for both dummies and non-matching keys). */
    MJBlockEmit p1;
    _PyMethodJit_BeInit(&p1, m, probe1_bid, site->py_word, phase, NULL);
    _PyJitRef p1_idx = _PyMethodJit_BeLoadTpl(&p1, (uint16_t)idx_slot, _PyJIT_REP_I64);
    _PyJitRef p1_mask = _PyMethodJit_BeLoadTpl(&p1, (uint16_t)mask_slot, _PyJIT_REP_I64);
    _PyJitRef idx_p9 = be_arith_i64(
        &p1, _PyJIT_OP_arith_Add, p1_idx,
        _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, 9));
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Le, idx_p9, p1_mask, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef p1_ep0 = _PyMethodJit_BeLoadTpl(&p1, (uint16_t)eptr_slot, _PyJIT_REP_PTR);
    _PyJitRef p1_hash = _PyMethodJit_BeLoadTpl(&p1, (uint16_t)hash_slot, _PyJIT_REP_I64);
    _PyJitRef ehash0 = _PyMethodJit_BeLoadAtOff(
        &p1, p1_ep0, (int64_t)offsetof(setentry, hash), _PyJIT_REP_I64);
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, ehash0, p1_hash, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ep1 = _PyMethodJit_BeEmitBinop(
        &p1, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR,
        p1_ep0, _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, (int64_t)sizeof(setentry)));
    _PyJitRef ekey1 = _PyMethodJit_BeLoadAtOff(
        &p1, ep1, (int64_t)offsetof(setentry, key), _PyJIT_REP_WORD);
    int16_t ekey1_slot = special_alloc_tpl(m, next_slot);
    _PyMethodJit_BeStoreTpl(&p1, (uint16_t)ekey1_slot, ekey1);
    _PyJitRef p1_item = _PyMethodJit_BeLoadTpl(&p1, (uint16_t)item_tpl, _PyJIT_REP_WORD);
    _PyJitRef hit1 = be_cmp_bool(&p1, _PyJIT_OP_arith_Eq, ekey1, p1_item);
    be_block(&p1)->term = MJ_TERM_BRANCH;
    be_block(&p1)->u.branch.cond = hit1;
    be_block(&p1)->succ[0] = yes_bid;
    be_block(&p1)->succ[1] = miss1_bid;

    MJBlockEmit m1;
    _PyMethodJit_BeInit(&m1, m, miss1_bid, site->py_word, phase, NULL);
    _PyJitRef mk1 = _PyMethodJit_BeLoadTpl(&m1, (uint16_t)ekey1_slot, _PyJIT_REP_WORD);
    _PyJitRef is_empty1 = be_cmp_bool(
        &m1, _PyJIT_OP_arith_Eq, mk1,
        _PyMethodJit_BeConst(&m1, _PyJIT_REP_WORD, 0));
    be_block(&m1)->term = MJ_TERM_BRANCH;
    be_block(&m1)->u.branch.cond = is_empty1;
    be_block(&m1)->succ[0] = no_bid;
    be_block(&m1)->succ[1] = fallback_bid;
    return m->failed ? -1 : 0;
}

static int
emit_runtime_set_contains_probe0(const MJInlineSite *site, uint16_t *next_slot,
                                 MJBlockEmit *be, _PyJitRef container,
                                 _PyJitRef item, int container_slot,
                                 int item_slot, int32_t yes_bid,
                                 int32_t no_bid, int32_t err_bid)
{
    MJMethod *m = site->m;
    MJFramePhase phase = be->frame_phase;
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t int_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (fallback_bid < 0 || int_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, phase, NULL);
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

    /* Hot path: dispatch exact str (ASCII bitmap + probe 0..1) vs inline int51
     * (probe 0..1). */
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_IsObject,
                                                _PyJIT_REP_BOOL, item);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, int_bid) < 0) {
        return -1;
    }
    _PyJitRef ko = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, item);
    _PyJitRef ktp = _PyMethodJit_BeLoadFieldCached(be, ko,
                                                   _PyJIT_FIELD_Object_type,
                                                   _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ktp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyUnicode_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef so = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, container);

    MJBlockEmit pbe_storage;
    MJBlockEmit *pbe = be;
    _PyJitRef p_ko = ko;
    _PyJitRef p_so = so;
    _PyJitRef p_item = item;

#if SIZEOF_VOID_P > 4 && defined(_Py_COMPACT_ASCII_OBJECT) && !defined(WORDS_BIGENDIAN)
    {
        int32_t probe0_bid = _PyMethodJit_NewBlock(m, -1, 0);
        if (probe0_bid < 0) {
            return -1;
        }
        int16_t so_slot = special_alloc_tpl(m, next_slot);
        int16_t ko_slot = special_alloc_tpl(m, next_slot);
        _PyMethodJit_BeStoreTpl(be, (uint16_t)so_slot, so);
        _PyMethodJit_BeStoreTpl(be, (uint16_t)ko_slot, ko);
        if (_PyMethodSpecial_EmitSetAsciiBitmapFastpath(
                m, site->py_word, phase, next_slot, be,
                so, ko, yes_bid, no_bid, probe0_bid) < 0) {
            return -1;
        }

        _PyMethodJit_BeInit(&pbe_storage, m, probe0_bid, site->py_word, phase, NULL);
        pbe = &pbe_storage;
        p_ko = _PyMethodJit_BeLoadTpl(pbe, (uint16_t)ko_slot, _PyJIT_REP_PTR);
        p_so = _PyMethodJit_BeLoadTpl(pbe, (uint16_t)so_slot, _PyJIT_REP_PTR);
        p_item = site_load_slot(site, pbe, item_slot);
    }
#endif

    _PyJitRef shash = _PyMethodJit_BeLoadFieldCached(
        pbe, p_ko, _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(pbe, _PyJIT_OP_arith_Ne, shash,
                     _PyMethodJit_BeConst(pbe, _PyJIT_REP_I64, -1),
                     fallback_bid) < 0) {
        return -1;
    }
    if (emit_set_contains_linear_probe01(
            site, next_slot, pbe, p_so, p_item, shash,
            yes_bid, no_bid, fallback_bid) < 0) {
        return -1;
    }

    /* Inline int51 block: hash = IntIndex(item) != -1, probe 0..1. */
    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, int_bid, site->py_word, phase, NULL);
    _PyJitRef i_container = site_load_slot(site, &ibe, container_slot);
    _PyJitRef i_item = site_load_slot(site, &ibe, item_slot);
    _PyJitRef is_int = _PyMethodJit_BeEmitBinop(
        &ibe, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, i_item, i_item);
    if (_PyMethodJit_BeEmitGuard(&ibe, is_int, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ihash = _PyMethodJit_BeEmitUnary(
        &ibe, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, i_item);
    if (be_guard_cmp(&ibe, _PyJIT_OP_arith_Ne, ihash,
                     _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, -1),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef i_so = _PyMethodJit_BeEmitUnary(
        &ibe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, i_container);
    if (emit_set_contains_linear_probe01(
            site, next_slot, &ibe, i_so, i_item, ihash,
            yes_bid, no_bid, fallback_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
/* Shared inline set.add(k) / SET_ADD probe 0..1 for exact str & inline int51
 * keys on an exact PySetObject. */
static int
emit_set_add_linear_probe01(const MJInlineSite *site, uint16_t *next_slot,
                            MJBlockEmit *be, _PyJitRef so, _PyJitRef key_val,
                            _PyJitRef hash, int take_key, int is_int51,
                            int32_t ok_bid, int16_t ok_pslot,
                            int32_t fallback_bid)
{
    static_assert(sizeof(setentry) == 16,
                  "Set add probe01 assumes 16-byte setentry");
    MJMethod *m = site->m;
    MJFramePhase phase = be->frame_phase;
    int32_t hit_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t miss0_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t ins0_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t probe1_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t miss1_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t ins1_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (hit_bid < 0 || miss0_bid < 0 || ins0_bid < 0 ||
        probe1_bid < 0 || miss1_bid < 0 || ins1_bid < 0) {
        return -1;
    }

    _PyJitRef mask = _PyMethodJit_BeLoadFieldCached(
        be, so, _PyJIT_FIELD_Set_mask, _PyJIT_REP_I64, -1);
    _PyJitRef table = _PyMethodJit_BeLoadFieldCached(
        be, so, _PyJIT_FIELD_Set_table, _PyJIT_REP_PTR, -1);
    _PyJitRef idx = be_arith_i64(be, _PyJIT_OP_arith_And, hash, mask);
    MJIntrinsicSinkCtx sctx = { .be = be, .fallback_bid = fallback_bid };
    _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
    _PyJitRef ep0 = _PyJitIntrinsic_EmitSetEntryPtr(&sink, table, idx);
    _PyJitRef ekey0 = _PyMethodJit_BeLoadAtOff(
        be, ep0, (int64_t)offsetof(setentry, key), _PyJIT_REP_WORD);

    int16_t so_tpl = special_alloc_tpl(m, next_slot);
    int16_t key_tpl = special_alloc_tpl(m, next_slot);
    int16_t hash_tpl = special_alloc_tpl(m, next_slot);
    int16_t mask_tpl = special_alloc_tpl(m, next_slot);
    int16_t idx_tpl = special_alloc_tpl(m, next_slot);
    int16_t ep0_tpl = special_alloc_tpl(m, next_slot);
    int16_t ekey0_tpl = special_alloc_tpl(m, next_slot);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)so_tpl, so);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)key_tpl, key_val);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)hash_tpl, hash);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)mask_tpl, mask);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)idx_tpl, idx);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ep0_tpl, ep0);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ekey0_tpl, ekey0);

    _PyJitRef hit0 = be_cmp_bool(be, _PyJIT_OP_arith_Eq, ekey0, key_val);
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = hit0;
    be_block(be)->succ[0] = hit_bid;
    be_block(be)->succ[1] = miss0_bid;

    /* Already present: release owned key if take_key, return None if call. */
    MJBlockEmit hbe;
    _PyMethodJit_BeInit(&hbe, m, hit_bid, site->py_word, phase, NULL);
    if (take_key && !is_int51) {
        _PyJitRef hk = _PyMethodJit_BeLoadTpl(&hbe, (uint16_t)key_tpl, _PyJIT_REP_WORD);
        _PyMethodJit_BeCloseEx(&hbe, hk, site->ic != NULL);
    }
    if (ok_pslot >= 0) {
        _PyMethodJit_BeStoreTpl(
            &hbe, (uint16_t)ok_pslot,
            _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD,
                                 (int64_t)_PyValue_Word(PyValue_None)));
    }
    be_block(&hbe)->term = MJ_TERM_JUMP;
    be_block(&hbe)->succ[0] = ok_bid;

    /* Slot 0 miss: NULL -> ins0_bid; else try probe 1. */
    MJBlockEmit m0;
    _PyMethodJit_BeInit(&m0, m, miss0_bid, site->py_word, phase, NULL);
    _PyJitRef mk0 = _PyMethodJit_BeLoadTpl(&m0, (uint16_t)ekey0_tpl, _PyJIT_REP_WORD);
    _PyJitRef is_empty0 = be_cmp_bool(
        &m0, _PyJIT_OP_arith_Eq, mk0,
        _PyMethodJit_BeConst(&m0, _PyJIT_REP_WORD, 0));
    be_block(&m0)->term = MJ_TERM_BRANCH;
    be_block(&m0)->u.branch.cond = is_empty0;
    be_block(&m0)->succ[0] = ins0_bid;
    be_block(&m0)->succ[1] = probe1_bid;

    /* Insert into empty slot 0. */
    MJBlockEmit i0;
    _PyMethodJit_BeInit(&i0, m, ins0_bid, site->py_word, phase, NULL);
    MJIntrinsicSinkCtx i0ctx = { .be = &i0, .fallback_bid = fallback_bid };
    _PyJitEmitSink i0sink = mj_make_intrinsic_sink(&i0ctx);
    if (_PyJitIntrinsic_EmitSetAddCommitEmpty(
            &i0sink, take_key, is_int51,
            _PyMethodJit_BeLoadTpl(&i0, (uint16_t)so_tpl, _PyJIT_REP_PTR),
            _PyMethodJit_BeLoadTpl(&i0, (uint16_t)mask_tpl, _PyJIT_REP_I64),
            _PyMethodJit_BeLoadTpl(&i0, (uint16_t)ep0_tpl, _PyJIT_REP_PTR),
            _PyMethodJit_BeLoadTpl(&i0, (uint16_t)hash_tpl, _PyJIT_REP_I64),
            _PyMethodJit_BeLoadTpl(&i0, (uint16_t)key_tpl, _PyJIT_REP_WORD)) < 0) {
        return -1;
    }
    if (ok_pslot >= 0) {
        _PyMethodJit_BeStoreTpl(
            &i0, (uint16_t)ok_pslot,
            _PyMethodJit_BeConst(&i0, _PyJIT_REP_WORD,
                                 (int64_t)_PyValue_Word(PyValue_None)));
    }
    be_block(&i0)->term = MJ_TERM_JUMP;
    be_block(&i0)->succ[0] = ok_bid;

    /* Linear probe-1: require idx + 9 <= mask, ep0->hash != -1 (not dummy,
     * so freeslot == NULL), and ep0->hash != hash (cannot match key). */
    MJBlockEmit p1;
    _PyMethodJit_BeInit(&p1, m, probe1_bid, site->py_word, phase, NULL);
    _PyJitRef p1_idx = _PyMethodJit_BeLoadTpl(&p1, (uint16_t)idx_tpl, _PyJIT_REP_I64);
    _PyJitRef p1_mask = _PyMethodJit_BeLoadTpl(&p1, (uint16_t)mask_tpl, _PyJIT_REP_I64);
    _PyJitRef idx_p9 = be_arith_i64(
        &p1, _PyJIT_OP_arith_Add, p1_idx,
        _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, 9));
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Le, idx_p9, p1_mask, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef p1_ep0 = _PyMethodJit_BeLoadTpl(&p1, (uint16_t)ep0_tpl, _PyJIT_REP_PTR);
    _PyJitRef p1_hash = _PyMethodJit_BeLoadTpl(&p1, (uint16_t)hash_tpl, _PyJIT_REP_I64);
    _PyJitRef ehash0 = _PyMethodJit_BeLoadAtOff(
        &p1, p1_ep0, (int64_t)offsetof(setentry, hash), _PyJIT_REP_I64);
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, ehash0,
                     _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, -1),
                     fallback_bid) < 0 ||
        be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, ehash0, p1_hash, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ep1 = _PyMethodJit_BeEmitBinop(
        &p1, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR,
        p1_ep0, _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, (int64_t)sizeof(setentry)));
    _PyJitRef ekey1 = _PyMethodJit_BeLoadAtOff(
        &p1, ep1, (int64_t)offsetof(setentry, key), _PyJIT_REP_WORD);
    int16_t ep1_tpl = special_alloc_tpl(m, next_slot);
    int16_t ekey1_tpl = special_alloc_tpl(m, next_slot);
    _PyMethodJit_BeStoreTpl(&p1, (uint16_t)ep1_tpl, ep1);
    _PyMethodJit_BeStoreTpl(&p1, (uint16_t)ekey1_tpl, ekey1);
    _PyJitRef p1_key = _PyMethodJit_BeLoadTpl(&p1, (uint16_t)key_tpl, _PyJIT_REP_WORD);
    _PyJitRef hit1 = be_cmp_bool(&p1, _PyJIT_OP_arith_Eq, ekey1, p1_key);
    be_block(&p1)->term = MJ_TERM_BRANCH;
    be_block(&p1)->u.branch.cond = hit1;
    be_block(&p1)->succ[0] = hit_bid;
    be_block(&p1)->succ[1] = miss1_bid;

    MJBlockEmit m1;
    _PyMethodJit_BeInit(&m1, m, miss1_bid, site->py_word, phase, NULL);
    _PyJitRef mk1 = _PyMethodJit_BeLoadTpl(&m1, (uint16_t)ekey1_tpl, _PyJIT_REP_WORD);
    _PyJitRef is_empty1 = be_cmp_bool(
        &m1, _PyJIT_OP_arith_Eq, mk1,
        _PyMethodJit_BeConst(&m1, _PyJIT_REP_WORD, 0));
    be_block(&m1)->term = MJ_TERM_BRANCH;
    be_block(&m1)->u.branch.cond = is_empty1;
    be_block(&m1)->succ[0] = ins1_bid;
    be_block(&m1)->succ[1] = fallback_bid;

    MJBlockEmit i1;
    _PyMethodJit_BeInit(&i1, m, ins1_bid, site->py_word, phase, NULL);
    MJIntrinsicSinkCtx i1ctx = { .be = &i1, .fallback_bid = fallback_bid };
    _PyJitEmitSink i1sink = mj_make_intrinsic_sink(&i1ctx);
    if (_PyJitIntrinsic_EmitSetAddCommitEmpty(
            &i1sink, take_key, is_int51,
            _PyMethodJit_BeLoadTpl(&i1, (uint16_t)so_tpl, _PyJIT_REP_PTR),
            _PyMethodJit_BeLoadTpl(&i1, (uint16_t)mask_tpl, _PyJIT_REP_I64),
            _PyMethodJit_BeLoadTpl(&i1, (uint16_t)ep1_tpl, _PyJIT_REP_PTR),
            _PyMethodJit_BeLoadTpl(&i1, (uint16_t)hash_tpl, _PyJIT_REP_I64),
            _PyMethodJit_BeLoadTpl(&i1, (uint16_t)key_tpl, _PyJIT_REP_WORD)) < 0) {
        return -1;
    }
    if (ok_pslot >= 0) {
        _PyMethodJit_BeStoreTpl(
            &i1, (uint16_t)ok_pslot,
            _PyMethodJit_BeConst(&i1, _PyJIT_REP_WORD,
                                 (int64_t)_PyValue_Word(PyValue_None)));
    }
    be_block(&i1)->term = MJ_TERM_JUMP;
    be_block(&i1)->succ[0] = ok_bid;
    return m->failed ? -1 : 0;
}

static int
emit_inline_set_add_dispatch(const MJInlineSite *site, uint16_t *next_slot,
                             MJBlockEmit *be, int16_t set_tpl, int16_t key_tpl,
                             int take_key, int32_t ok_bid, int16_t ok_pslot,
                             int32_t fallback_bid)
{
    MJMethod *m = site->m;
    MJFramePhase phase = be->frame_phase;
    _PyJitRef set_v = _PyMethodJit_BeLoadTpl(be, (uint16_t)set_tpl, _PyJIT_REP_WORD);
    _PyJitRef set_is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, set_v);
    if (_PyMethodJit_BeEmitGuard(be, set_is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef so = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, set_v);
    _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
        be, so, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, stp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PySet_Type),
                     fallback_bid) < 0) {
        return -1;
    }

    int32_t int_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (int_bid < 0) {
        return -1;
    }
    _PyJitRef key_v = _PyMethodJit_BeLoadTpl(be, (uint16_t)key_tpl, _PyJIT_REP_WORD);
    _PyJitRef k_is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, key_v);
    if (_PyMethodJit_BeEmitGuard(be, k_is_obj, int_bid) < 0) {
        return -1;
    }
    _PyJitRef ko = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, key_v);
    _PyJitRef ktp = _PyMethodJit_BeLoadFieldCached(
        be, ko, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ktp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyUnicode_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef shash = _PyMethodJit_BeLoadFieldCached(
        be, ko, _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, shash,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, -1),
                     fallback_bid) < 0) {
        return -1;
    }
    if (emit_set_add_linear_probe01(
            site, next_slot, be, so, key_v, shash, take_key, 0,
            ok_bid, ok_pslot, fallback_bid) < 0) {
        return -1;
    }

    /* Inline int51 branch. */
    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, int_bid, site->py_word, phase, NULL);
    _PyJitRef i_key = _PyMethodJit_BeLoadTpl(&ibe, (uint16_t)key_tpl, _PyJIT_REP_WORD);
    _PyJitRef is_int = _PyMethodJit_BeEmitBinop(
        &ibe, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, i_key, i_key);
    if (_PyMethodJit_BeEmitGuard(&ibe, is_int, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ihash = _PyMethodJit_BeEmitUnary(
        &ibe, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, i_key);
    if (be_guard_cmp(&ibe, _PyJIT_OP_arith_Ne, ihash,
                     _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, -1),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef i_set = _PyMethodJit_BeLoadTpl(&ibe, (uint16_t)set_tpl, _PyJIT_REP_WORD);
    _PyJitRef i_so = _PyMethodJit_BeEmitUnary(
        &ibe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, i_set);
    return emit_set_add_linear_probe01(
        site, next_slot, &ibe, i_so, i_key, ihash, take_key, 1,
        ok_bid, ok_pslot, fallback_bid);
}

static const PyMethodDef *
find_set_add_method_def(void)
{
    static const PyMethodDef *cached_ml = NULL;
    if (cached_ml != NULL) {
        return cached_ml;
    }
    if (PySet_Type.tp_methods != NULL) {
        for (const PyMethodDef *ml = PySet_Type.tp_methods; ml->ml_name != NULL; ml++) {
            if (strcmp(ml->ml_name, "add") == 0) {
                cached_ml = ml;
                return ml;
            }
        }
    }
    return NULL;
}

static int
try_inline_set_add(const MJInlineSite *site, uint16_t *next_slot,
                   MJBlockEmit *be, const _PyJitRef *args,
                   int32_t ok_bid, int32_t err_bid)
{
    MJMethod *m = site->m;
    if (m->tier == MJ_TIER_BASELINE || be_block(be)->is_cold ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 14) {
        return 0;
    }
    int16_t set_tpl = special_alloc_tpl(m, next_slot);
    int16_t key_tpl = special_alloc_tpl(m, next_slot);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)set_tpl, args[0]);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)key_tpl, args[1]);

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_SetAdd;
    fb_blk->u.cases.call_nargs = 2;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_SetAdd);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = _PyMethodJit_BeLoadTpl(&fbe, (uint16_t)set_tpl, _PyJIT_REP_WORD);
    fb_blk->u.cases.call_args[1] = _PyMethodJit_BeLoadTpl(&fbe, (uint16_t)key_tpl, _PyJIT_REP_WORD);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    fb_blk->u.cases.payload_slot[0] = -1;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

    if (emit_inline_set_add_dispatch(
            site, next_slot, be, set_tpl, key_tpl, 1,
            ok_bid, -1, fallback_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

static int
try_inline_set_add_call(const MJInlineSite *site, uint16_t *next_slot,
                        MJBlockEmit *be, const _PyJitRef *args,
                        const _PyFbHeader *fh,
                        int32_t ok_bid, int16_t ok_pslot, int32_t err_bid)
{
    MJMethod *m = site->m;
    if (m->tier == MJ_TIER_BASELINE || be_block(be)->is_cold || ok_pslot < 0 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 14) {
        return 0;
    }
    int arm = _PyIR_DeclaredArm(site->handler);
    int is_descr = (arm == ROP_HANDLER_Call_DescriptorFast ||
                    arm == ROP_HANDLER_Call_DescriptorFastKeywords);
    int is_builtin = (arm == ROP_HANDLER_Call_BuiltinFast ||
                      arm == ROP_HANDLER_Call_BuiltinFastKeywords);
    if (!is_descr && !is_builtin) {
        return 0;
    }
    const PyMethodDef *ml = find_set_add_method_def();
    if (ml == NULL || ml->ml_meth == NULL) {
        return 0;
    }
    PyCFunction meth = ml->ml_meth;

    const _PyIRWord *wp = &site->words[site->word_idx];
    const _PyFbCall *cfb = (fh != NULL && fh->kind == FB_CALL)
        ? (const _PyFbCall *)fh : NULL;
    if (cfb == NULL && IR_D(wp[0]) != IR_FB_SHARED) {
        const _PyFbHeader *dfh = _PyIR_FbEntry(site->words, (uint32_t)IR_D(wp[0]));
        if (dfh != NULL && dfh->kind == FB_CALL) {
            cfb = (const _PyFbCall *)dfh;
        }
    }

    int matched = 0;
    const _PyJitIR *ir = be_block(be)->ir;
    if (args[0] < ir->nins && ir->ins[args[0]].op == _PyJIT_OP_trace_Const &&
        (uintptr_t)ir->ins[args[0]].imm == (uintptr_t)meth)
    {
        matched = 1;
    }
    else if (cfb != NULL && cfb->bound.def == ml) {
        matched = 1;
    }
    else if (cfb != NULL && cfb->seen.key == _PyFbCallKey_OBJECT) {
        PyValueBorrow sv = { (uintptr_t)cfb->seen.last };
        if (PyValue_IsObject(sv)) {
            PyObject *sobj = PyValue_AsKnownObjectBorrow(sv);
            if ((Py_IS_TYPE(sobj, &PyMethodDescr_Type) &&
                 ((PyMethodDescrObject *)sobj)->d_method == ml) ||
                (Py_IS_TYPE(sobj, &PyCFunction_Type) &&
                 ((PyCFunctionObject *)sobj)->m_ml == ml))
            {
                matched = 1;
            }
        }
    }
    if (!matched) {
        return 0;
    }

    int16_t meth_tpl = special_alloc_tpl(m, next_slot);
    int16_t set_tpl = special_alloc_tpl(m, next_slot);
    int16_t key_tpl = special_alloc_tpl(m, next_slot);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)meth_tpl, args[0]);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)set_tpl, args[1]);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)key_tpl, args[2]);

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_call_CValue1;
    fb_blk->u.cases.call_nargs = 3;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_call_CValue1);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = _PyMethodJit_BeLoadTpl(&fbe, (uint16_t)meth_tpl, _PyJIT_REP_PTR);
    fb_blk->u.cases.call_args[1] = _PyMethodJit_BeLoadTpl(&fbe, (uint16_t)set_tpl, _PyJIT_REP_WORD);
    fb_blk->u.cases.call_args[2] = _PyMethodJit_BeLoadTpl(&fbe, (uint16_t)key_tpl, _PyJIT_REP_WORD);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    fb_blk->u.cases.payload_slot[0] = ok_pslot;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, args[0],
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)meth),
                     fallback_bid) < 0) {
        return -1;
    }
    if (is_builtin) {
        _PyJitRef has_self = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, args[1]);
        if (_PyMethodJit_BeEmitGuard(be, has_self, fallback_bid) < 0) {
            return -1;
        }
    }
    if (emit_inline_set_add_dispatch(
            site, next_slot, be, set_tpl, key_tpl, 0,
            ok_bid, ok_pslot, fallback_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}
#endif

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
    if (_PyMethodSpecial_ResolveConstOrHintWord(site, be, container, container_slot,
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
                _PyMethodSpecial_EmitBakedHintGuard(be, container, cword, hint_builtin, 1, fallback_bid) < 0) {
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
            _PyJitRef len = _PyMethodJit_BeLoadFieldCached(
                be, obj, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
            _PyJitRef len1 = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                len, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
            if (_PyMethodJit_BeEmitGuard(be, len1, no_bid) < 0) {
                return -1;
            }
            if (be_guard_compact_ascii(be, obj, fallback_bid) < 0) {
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
                hit = be_test_bit_in_mask128(be, ch, mask0, mask1);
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

MJDictKeyKind
_PyMethodSpecial_DictClassifyKey(const MJBlockEmit *be, _PyJitRef key_ref,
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

static inline _PyJitRef
dict_spec_load(MJBlockEmit *be, const MJDictProbeSpec *spec, int slot)
{
    return spec->use_tpl_slots
        ? _PyMethodJit_BeLoadTpl(be, (uint16_t)slot, _PyJIT_REP_WORD)
        : site_load_slot(spec->site, be, slot);
}

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
/* Branchless u8/u16 (3 <= log2 <= 15) empty-slot dict insert block.
 * Uses shared _PyJitIntrinsic_EmitDictInsertEmpty(). */
static int32_t
emit_dict_empty_insert_block(const MJDictProbeSpec *spec, int is_general,
                             uint8_t is_cold, PyObject *const_ko,
                             Py_hash_t const_hash)
{
    MJMethod *m = spec->site->m;
    int32_t bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    if (bid < 0) {
        return -1;
    }
    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef d = dict_spec_load(&ibe, spec, spec->dict_slot);
    _PyJitRef k = dict_spec_load(&ibe, spec, spec->key_slot);
    _PyJitRef v = dict_spec_load(&ibe, spec, spec->val_slot);
    _PyJitRef do_ = _PyMethodJit_BeEmitUnary(&ibe, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, d);
    _PyJitRef keys = _PyMethodJit_BeLoadFieldCached(
        &ibe, do_, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef log2 = _PyMethodJit_BeLoadFieldCached(
        &ibe, keys, _PyJIT_FIELD_DictKeys_log2_size, _PyJIT_REP_I64, -1);
    _PyJitRef hash;
    if (const_hash != -1) {
        hash = _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)const_hash);
    }
    else if (!is_general) {
        _PyJitRef ko = (const_ko != NULL)
            ? _PyMethodJit_BeConst(&ibe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)const_ko)
            : _PyMethodJit_BeEmitUnary(&ibe, _PyJIT_OP_val_AsObject,
                                       _PyJIT_REP_PTR, k);
        hash = _PyMethodJit_BeLoadFieldCached(
            &ibe, ko, _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_I64, -1);
    }
    else {
        hash = _PyMethodJit_BeEmitUnary(&ibe, _PyJIT_OP_val_IntIndex,
                                        _PyJIT_REP_I64, k);
    }
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef slot = be_pow2_mask_slot(&ibe, log2, hash, &size);
    MJIntrinsicSinkCtx sctx = { .be = &ibe, .fallback_bid = spec->fallback_bid };
    _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
    _PyJitRef ix_ptr = _PyJIT_NO_REF, idx_bytes = _PyJIT_NO_REF, ix_mask = _PyJIT_NO_REF;
    _PyJitIntrinsic_EmitDictIndexGeom(
        &sink, keys, log2, size, slot, &ix_ptr, &idx_bytes, &ix_mask, NULL);
    if (_PyJitIntrinsic_EmitDictInsertEmpty(
            &sink, is_general, spec->take_kv,
            do_, keys, ix_ptr, ix_mask, idx_bytes, hash, k, v) < 0) {
        return -1;
    }
    be_block(&ibe)->term = MJ_TERM_JUMP;
    be_block(&ibe)->succ[0] = spec->hit_bid;
    return m->failed ? -1 : bid;
}

/* Unified branchless u8/u16 (3 <= log2 <= 15) dict store core handling BOTH
 * existing-key overwrite and empty-slot insert in one hot path (zero 32-MiB
 * .cold bounce for 8 <= log2 < 16 and half the code size of split u8/u16). */
static int
be_emit_dict_store_u8_u16_core(MJBlockEmit *be, const MJDictProbeSpec *spec,
                               _PyJitRef dict_ref, _PyJitRef hash,
                               _PyJitRef key_cmp, _PyJitRef val_ref,
                               int is_general, PyObject *const_ko,
                               Py_hash_t const_hash)
{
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
    _PyJitRef wtag = _PyMethodJit_BeLoadFieldCached(
        be, do_, _PyJIT_FIELD_Dict_watcher_tag, _PyJIT_REP_I64, -1);
    _PyJitRef watched = be_arith_i64(
        be, _PyJIT_OP_arith_And, wtag,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)DICT_WATCHER_MASK));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, watched,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), fb) < 0) {
        return -1;
    }
    _PyJitRef ma_values = _PyMethodJit_BeLoadFieldCached(
        be, do_, _PyJIT_FIELD_Dict_values, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ma_values,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0), fb) < 0) {
        return -1;
    }
    _PyJitRef keys = _PyMethodJit_BeLoadFieldCached(
        be, do_, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef dk_kind = _PyMethodJit_BeLoadFieldCached(
        be, keys, _PyJIT_FIELD_DictKeys_kind, _PyJIT_REP_I64, -1);
    int want_kind = is_general ? DICT_KEYS_GENERAL : DICT_KEYS_UNICODE;
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, dk_kind,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)want_kind),
                     fb) < 0) {
        return -1;
    }
    /* Guard 3 <= dk_log2_size <= 15 (rejects Py_EMPTY_KEYS log2 == 0 and
     * >= 65536-slot u32 tables, covers both u8 and u16 index tables). */
    _PyJitRef log2 = _PyMethodJit_BeLoadFieldCached(
        be, keys, _PyJIT_FIELD_DictKeys_log2_size, _PyJIT_REP_I64, -1);
    _PyJitRef log2_adj = be_arith_i64(
        be, _PyJIT_OP_arith_Sub, log2,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 3));
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, log2_adj,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 13), fb) < 0) {
        return -1;
    }
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef slot = be_pow2_mask_slot(be, log2, hash, &size);
    MJIntrinsicSinkCtx dsctx = { .be = be, .fallback_bid = fb };
    _PyJitEmitSink dsink = mj_make_intrinsic_sink(&dsctx);
    _PyJitRef ix_ptr = _PyJIT_NO_REF, idx_bytes = _PyJIT_NO_REF;
    _PyJitRef ix_mask = _PyJIT_NO_REF, ix_limit = _PyJIT_NO_REF;
    _PyJitIntrinsic_EmitDictIndexGeom(
        &dsink, keys, log2, size, slot, &ix_ptr, &idx_bytes, &ix_mask, &ix_limit);
    _PyJitRef raw16 = _PyMethodJit_BeLoadU16At(
        be, ix_ptr, (int64_t)offsetof(PyDictKeysObject, dk_indices));
    _PyJitRef ix = be_arith_i64(be, _PyJIT_OP_arith_And, raw16, ix_mask);

    int32_t ins_bid = emit_dict_empty_insert_block(
        spec, is_general, be_block(be)->is_cold, const_ko, const_hash);
    if (ins_bid < 0) {
        return -1;
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, ix, ix_mask, ins_bid) < 0 ||
        be_guard_cmp(be, _PyJIT_OP_arith_LtU, ix, ix_limit, fb) < 0) {
        return -1;
    }
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep_base = _PyJitIntrinsic_EmitDictEntryAddr(
        &dsink, keys, idx_bytes, ix, is_general, &key_disp, &val_disp);
    _PyJitRef me_key = _PyMethodJit_BeLoadAtOff(
        be, ep_base, key_disp, is_general ? _PyJIT_REP_WORD : _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, me_key, key_cmp, fb) < 0) {
        return -1;
    }
    _PyJitRef me_val = _PyMethodJit_BeLoadAtOff(be, ep_base, val_disp, _PyJIT_REP_WORD);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, me_val,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0), fb) < 0) {
        return -1;
    }
    _PyJitRef nv = spec->take_kv ? val_ref : _PyMethodJit_BeDup(be, val_ref);
    _PyMethodJit_BeStoreAtOff(be, ep_base, val_disp, nv);
    _PyMethodJit_BeCloseEx(be, me_val, spec->site->ic != NULL);
    if (spec->take_kv && !is_general) {
        _PyJitRef owned_k = dict_spec_load(be, spec, spec->key_slot);
        _PyMethodJit_BeCloseEx(be, owned_k, spec->site->ic != NULL);
    }
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = spec->hit_bid;
    return be->m->failed ? -1 : 0;
}
#endif

static int
be_emit_dict_probe0_core(MJBlockEmit *be, const MJDictProbeSpec *spec,
                         _PyJitRef dict_ref, _PyJitRef hash,
                         _PyJitRef key_cmp, _PyJitRef val_ref,
                         int is_general, int idx_shift, int skip_header_guards,
                         int32_t log2_fail_bid, int32_t key_mismatch_bid)
{
    static_assert(sizeof(PyDictUnicodeEntry) == 16,
                  "Dict probe0 assumes 16-byte PyDictUnicodeEntry");
    static_assert(sizeof(PyDictKeyEntry) == 24,
                  "Dict probe0 assumes 24-byte PyDictKeyEntry");
    static_assert(DKIX_EMPTY == -1,
                  "Dict probe0 assumes DKIX_EMPTY == -1");
    assert(idx_shift >= 0 && idx_shift <= 2);
    int32_t fb = spec->fallback_bid;
    _PyJitRef do_ = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, dict_ref);
    if (!skip_header_guards) {
        _PyJitRef dtp = _PyMethodJit_BeLoadFieldCached(
            be, do_, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, dtp,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyDict_Type),
                         fb) < 0) {
            return -1;
        }
        if (spec->op_kind == MJ_DICT_OP_STORE) {
            _PyJitRef wtag = _PyMethodJit_BeLoadFieldCached(
                be, do_, _PyJIT_FIELD_Dict_watcher_tag, _PyJIT_REP_I64, -1);
            _PyJitRef watched = be_arith_i64(
                be, _PyJIT_OP_arith_And, wtag,
                _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)DICT_WATCHER_MASK));
            if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, watched,
                             _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), fb) < 0) {
                return -1;
            }
        }
        _PyJitRef ma_values = _PyMethodJit_BeLoadFieldCached(
            be, do_, _PyJIT_FIELD_Dict_values, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ma_values,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0), fb) < 0) {
            return -1;
        }
    }
    _PyJitRef keys = _PyMethodJit_BeLoadFieldCached(
        be, do_, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    if (!skip_header_guards) {
        _PyJitRef dk_kind = _PyMethodJit_BeLoadFieldCached(
            be, keys, _PyJIT_FIELD_DictKeys_kind, _PyJIT_REP_I64, -1);
        int want_kind = is_general ? DICT_KEYS_GENERAL : DICT_KEYS_UNICODE;
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, dk_kind,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)want_kind),
                         fb) < 0) {
            return -1;
        }
    }
    _PyJitRef log2 = _PyMethodJit_BeLoadFieldCached(
        be, keys, _PyJIT_FIELD_DictKeys_log2_size, _PyJIT_REP_I64, -1);
    int64_t log2_limit = (idx_shift == 0) ? 8 : (idx_shift == 1) ? 16 : 32;
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, log2,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, log2_limit),
                     log2_fail_bid) < 0) {
        return -1;
    }
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef slot = be_pow2_mask_slot(be, log2, hash, &size);
    int64_t idx_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices);
    _PyJitRef ix_ptr = be_ptr_at_indexed_off(be, keys, slot, idx_shift, 0);
    _PyJitRef ix;
    _PyJitRef idx_bytes;
    int64_t empty_val;
    int64_t ix_limit;
    if (idx_shift == 0) {
        ix = _PyMethodJit_BeLoadU8At(be, ix_ptr, idx_disp);
        idx_bytes = size;
        empty_val = 0xFF;
        ix_limit = 128;
    }
    else if (idx_shift == 1) {
        ix = _PyMethodJit_BeLoadU16At(be, ix_ptr, idx_disp);
        idx_bytes = be_arith_i64(
            be, _PyJIT_OP_arith_Shl, size,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
        empty_val = 0xFFFF;
        ix_limit = 32768;
    }
    else {
        ix = _PyMethodJit_BeLoadU32At(be, ix_ptr, idx_disp);
        idx_bytes = be_arith_i64(
            be, _PyJIT_OP_arith_Shl, size,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 2));
        empty_val = 0xFFFFFFFFLL;
        ix_limit = 0x80000000LL;
    }
    if (spec->empty_bid >= 0) {
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, ix,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, empty_val),
                         spec->empty_bid) < 0) {
            return -1;
        }
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, ix,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, ix_limit),
                     fb) < 0) {
        return -1;
    }
    MJIntrinsicSinkCtx dsctx = { .be = be, .fallback_bid = fb };
    _PyJitEmitSink dsink = mj_make_intrinsic_sink(&dsctx);
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep_base = _PyJitIntrinsic_EmitDictEntryAddr(
        &dsink, keys, idx_bytes, ix, is_general, &key_disp, &val_disp);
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
        _PyJitRef nv = spec->take_kv ? val_ref : _PyMethodJit_BeDup(be, val_ref);
        _PyMethodJit_BeStoreAtOff(be, ep_base, val_disp, nv);
        _PyMethodJit_BeCloseEx(be, me_val, spec->site->ic != NULL);
        if (spec->take_kv && !is_general) {
            _PyJitRef owned_k = dict_spec_load(be, spec, spec->key_slot);
            _PyMethodJit_BeCloseEx(be, owned_k, spec->site->ic != NULL);
        }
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
    _PyJitRef hash = _PyMethodJit_BeLoadFieldCached(
        be, ko, _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_I64, -1);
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
    _PyJitRef keys = _PyMethodJit_BeLoadFieldCached(
        &p1, do_, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef log2 = _PyMethodJit_BeLoadFieldCached(
        &p1, keys, _PyJIT_FIELD_DictKeys_log2_size, _PyJIT_REP_I64, -1);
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
    MJIntrinsicSinkCtx p1sctx = { .be = &p1, .fallback_bid = fb };
    _PyJitEmitSink p1sink = mj_make_intrinsic_sink(&p1sctx);
    _PyJitRef ep0 = _PyJitIntrinsic_EmitDictEntryAddr(
        &p1sink, keys, idx_bytes, ix0, 1, NULL, NULL);
    int64_t hash_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices) +
                        (int64_t)offsetof(PyDictKeyEntry, me_hash);
    _PyJitRef me_hash0 = _PyMethodJit_BeLoadAtOff(&p1, ep0, hash_disp, _PyJIT_REP_I64);
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, me_hash0, hash, fb) < 0) {
        return -1;
    }

    /* Probe-1: slot1 = (slot0 * 5 + (hash >> 5) + 1) & (size - 1). */
    _PyJitRef slot1 = be_dict_probe1_slot(&p1, slot0, hash, size);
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
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep1 = _PyJitIntrinsic_EmitDictEntryAddr(
        &p1sink, keys, idx_bytes, ix1, 1, &key_disp, &val_disp);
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

/* Single branchless wide-index (u16 for log2 8..15, u32 for log2 16..31)
 * string-key dict probe block.  Sole predecessor is the hot u8 str block after
 * verifying PyDict_Type, watcher mask (for STORE), ma_values == NULL,
 * DICT_KEYS_UNICODE, exact str key, hash != -1, and failing log2 < 8. */
static int32_t
emit_dict_str_wide_blocks(const MJDictProbeSpec *spec,
                          PyObject *const_ko, Py_hash_t const_hash)
{
    static_assert(sizeof(PyDictUnicodeEntry) == 16,
                  "Wide str dict probe assumes 16-byte PyDictUnicodeEntry");
    static_assert(DKIX_EMPTY == -1,
                  "Wide str dict probe assumes DKIX_EMPTY == -1");
    MJMethod *m = spec->site->m;
    int32_t fb = spec->fallback_bid;
    int32_t bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (bid < 0) {
        return -1;
    }
    MJBlockEmit wbe;
    _PyMethodJit_BeInit(&wbe, m, bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef d = site_load_slot(spec->site, &wbe, spec->dict_slot);
    _PyJitRef ko;
    if (const_ko != NULL) {
        ko = _PyMethodJit_BeConst(&wbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)const_ko);
    }
    else {
        _PyJitRef k = site_load_slot(spec->site, &wbe, spec->key_slot);
        ko = _PyMethodJit_BeEmitUnary(&wbe, _PyJIT_OP_val_AsObject,
                                      _PyJIT_REP_PTR, k);
    }
    _PyJitRef do_ = _PyMethodJit_BeEmitUnary(&wbe, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, d);
    _PyJitRef keys = _PyMethodJit_BeLoadFieldCached(
        &wbe, do_, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef log2 = _PyMethodJit_BeLoadFieldCached(
        &wbe, keys, _PyJIT_FIELD_DictKeys_log2_size, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&wbe, _PyJIT_OP_arith_LtU, log2,
                     _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, 32), fb) < 0) {
        return -1;
    }
    _PyJitRef hash = (const_hash != -1)
        ? _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, (int64_t)const_hash)
        : _PyMethodJit_BeLoadFieldCached(&wbe, ko, _PyJIT_FIELD_Unicode_hash,
                                         _PyJIT_REP_I64, -1);
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef slot = be_pow2_mask_slot(&wbe, log2, hash, &size);
    _PyJitRef idx_shift = _PyJIT_NO_REF;
    _PyJitRef ix = be_load_dict_wide_index(
        &wbe, keys, log2, slot, (int64_t)offsetof(PyDictKeysObject, dk_indices),
        &idx_shift);
    if (spec->empty_bid >= 0) {
        if (be_guard_cmp(&wbe, _PyJIT_OP_arith_Ne, ix,
                         _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, DKIX_EMPTY),
                         spec->empty_bid) < 0) {
            return -1;
        }
    }
    if (be_guard_cmp(&wbe, _PyJIT_OP_arith_LtU, ix, size, fb) < 0) {
        return -1;
    }
    _PyJitRef idx_bytes = be_arith_i64(&wbe, _PyJIT_OP_arith_Shl, size, idx_shift);
    MJIntrinsicSinkCtx wsctx = { .be = &wbe, .fallback_bid = fb };
    _PyJitEmitSink wsink = mj_make_intrinsic_sink(&wsctx);
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep_base = _PyJitIntrinsic_EmitDictEntryAddr(
        &wsink, keys, idx_bytes, ix, 0, &key_disp, &val_disp);
    _PyJitRef me_key = _PyMethodJit_BeLoadAtOff(&wbe, ep_base, key_disp, _PyJIT_REP_PTR);
    if (be_guard_cmp(&wbe, _PyJIT_OP_arith_Eq, me_key, ko, fb) < 0) {
        return -1;
    }
    _PyJitRef me_val = _PyMethodJit_BeLoadAtOff(&wbe, ep_base, val_disp, _PyJIT_REP_WORD);
    if (be_guard_cmp(&wbe, _PyJIT_OP_arith_Ne, me_val,
                     _PyMethodJit_BeConst(&wbe, _PyJIT_REP_WORD, 0), fb) < 0) {
        return -1;
    }
    if (spec->op_kind == MJ_DICT_OP_GET) {
        _PyMethodJit_BeStoreTpl(&wbe, (uint16_t)spec->hit_pslot, me_val);
    }
    else if (spec->op_kind == MJ_DICT_OP_STORE) {
        _PyJitRef v = site_load_slot(spec->site, &wbe, spec->val_slot);
        _PyJitRef nv = _PyMethodJit_BeDup(&wbe, v);
        _PyMethodJit_BeStoreAtOff(&wbe, ep_base, val_disp, nv);
        _PyMethodJit_BeCloseEx(&wbe, me_val, spec->site->ic != NULL);
    }
    be_block(&wbe)->term = MJ_TERM_JUMP;
    be_block(&wbe)->succ[0] = spec->hit_bid;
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
    _PyJitRef d = dict_spec_load(&wbe, spec, spec->dict_slot);
    _PyJitRef k = dict_spec_load(&wbe, spec, spec->key_slot);
    _PyJitRef v = spec->val_slot >= 0
        ? dict_spec_load(&wbe, spec, spec->val_slot) : _PyJIT_NO_REF;
    _PyJitRef hash = (const_hash != -1)
        ? _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, (int64_t)const_hash)
        : _PyMethodJit_BeEmitUnary(&wbe, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, k);
    if (be_emit_dict_probe0_core(&wbe, spec, d, hash, k, v,
                                 1, 1, 1, spec->fallback_bid, probe1_bid) < 0) {
        return -1;
    }
    return bid;
}

int
_PyMethodSpecial_EmitDictProbe0(MJBlockEmit *be, const MJDictProbeSpec *spec,
                          _PyJitRef dict_ref, _PyJitRef key_ref,
                          _PyJitRef val_ref, MJDictKeyKind kkind,
                          PyObject *const_ko, Py_hash_t const_hash)
{
    MJMethod *m = spec->site->m;
#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
    if (spec->op_kind == MJ_DICT_OP_STORE && spec->allow_empty_insert) {
        if (kkind == MJ_DKEY_CONST_STR) {
            _PyJitRef ko = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                                (int64_t)(uintptr_t)const_ko);
            _PyJitRef hash = _PyJIT_NO_REF;
            if (be_emit_dict_str_hash(be, ko, const_hash, spec->fallback_bid, &hash) < 0) {
                return -1;
            }
            return be_emit_dict_store_u8_u16_core(
                be, spec, dict_ref, hash, ko, val_ref, 0, const_ko, const_hash);
        }
        if (kkind == MJ_DKEY_CONST_INT) {
            _PyJitRef hash = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)const_hash);
            return be_emit_dict_store_u8_u16_core(
                be, spec, dict_ref, hash, key_ref, val_ref, 1, NULL, const_hash);
        }
        if (kkind == MJ_DKEY_DYNAMIC) {
            int32_t int_bid = _PyMethodJit_NewBlock(m, -1, 1);
            if (int_bid < 0) {
                return -1;
            }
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
                             spec->fallback_bid) < 0) {
                return -1;
            }
            _PyJitRef shash = _PyJIT_NO_REF;
            if (be_emit_dict_str_hash(be, ko, -1, spec->fallback_bid, &shash) < 0 ||
                be_emit_dict_store_u8_u16_core(
                    be, spec, dict_ref, shash, ko, val_ref, 0, NULL, -1) < 0) {
                return -1;
            }

            MJBlockEmit ibe;
            _PyMethodJit_BeInit(&ibe, m, int_bid, spec->site->py_word, spec->phase, NULL);
            _PyJitRef id = dict_spec_load(&ibe, spec, spec->dict_slot);
            _PyJitRef ik = dict_spec_load(&ibe, spec, spec->key_slot);
            _PyJitRef iv = dict_spec_load(&ibe, spec, spec->val_slot);
            _PyJitRef is_int = _PyMethodJit_BeEmitBinop(
                &ibe, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, ik, ik);
            if (_PyMethodJit_BeEmitGuard(&ibe, is_int, spec->fallback_bid) < 0) {
                return -1;
            }
            _PyJitRef ihash = _PyMethodJit_BeEmitUnary(
                &ibe, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, ik);
            if (be_guard_cmp(&ibe, _PyJIT_OP_arith_Ne, ihash,
                             _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, -1),
                             spec->fallback_bid) < 0) {
                return -1;
            }
            return be_emit_dict_store_u8_u16_core(
                &ibe, spec, id, ihash, ik, iv, 1, NULL, -1);
        }
    }
#endif
    if (kkind == MJ_DKEY_CONST_STR) {
        int32_t str_wide = emit_dict_str_wide_blocks(spec, const_ko, const_hash);
        if (str_wide < 0) {
            return -1;
        }
        _PyJitRef ko = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                            (int64_t)(uintptr_t)const_ko);
        _PyJitRef hash = _PyJIT_NO_REF;
        if (be_emit_dict_str_hash(be, ko, const_hash, spec->fallback_bid, &hash) < 0) {
            return -1;
        }
        return be_emit_dict_probe0_core(be, spec, dict_ref, hash, ko, val_ref,
                                        0, 0, 0, str_wide, -1);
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
                                        1, 0, 0, wide_bid, p1_bid);
    }

    /* Dynamic key: hot exact-str (UNICODE, 1B + out-of-line 2B/4B idx),
     * out-of-line inline-int51 (GENERAL, 1B + 2B idx + probe-1 on collision),
     * and out-of-line pointer-hashed object (GENERAL, 1B idx on GET/CONTAINS). */
    int32_t str_wide = emit_dict_str_wide_blocks(spec, NULL, -1);
    int32_t int_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t int_probe1 = emit_dict_int_probe1_block(spec, -1, 0);
    int32_t int_wide = emit_dict_int_wide_block(spec, -1);
    int32_t ptr_bid = (spec->op_kind != MJ_DICT_OP_STORE)
        ? _PyMethodJit_NewBlock(m, -1, 1) : spec->fallback_bid;
    if (str_wide < 0 || int_bid < 0 || int_probe1 < 0 ||
        int_wide < 0 || ptr_bid < 0) {
        return -1;
    }

    /* Hot block: exact str -> DICT_KEYS_UNICODE (u8 -> u16 [-> u32]) */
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
                                 0, 0, 0, str_wide, -1) < 0) {
        return -1;
    }

    /* Warm int51 block: inline int != -1 -> DICT_KEYS_GENERAL (1B + 2B idx) */
    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, int_bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef id = dict_spec_load(&ibe, spec, spec->dict_slot);
    _PyJitRef ik = dict_spec_load(&ibe, spec, spec->key_slot);
    _PyJitRef iv_val = spec->val_slot >= 0
        ? dict_spec_load(&ibe, spec, spec->val_slot) : _PyJIT_NO_REF;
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
                                 1, 0, 0, int_wide, int_probe1) < 0) {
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
    _PyJitRef phfn = _PyMethodJit_BeLoadFieldCached(
        &pbe, pktp, _PyJIT_FIELD_Type_hash, _PyJIT_REP_PTR, -1);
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
                                    1, 0, 0, spec->fallback_bid, -1);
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
    MJDictKeyKind kkind = _PyMethodSpecial_DictClassifyKey(be, args[1],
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

    int32_t empty_bid = absent_bid;
    if (site->ic == NULL && !be_block(be)->is_cold) {
        const MJTryHandlerInfo *th = _PyMethodJit_FindTryHandler(
            m, site->py_word, PyExc_KeyError);
        if (th != NULL) {
            empty_bid = _PyMethodJit_EmitTryElideBlock(
                m, site->py_word, be->frame_phase, th, absent_bid);
            if (empty_bid < 0) {
                return -1;
            }
        }
    }

    MJDictProbeSpec spec = {
        .site = site,
        .op_kind = MJ_DICT_OP_GET,
        .dict_slot = dict_slot,
        .key_slot = key_slot,
        .val_slot = -1,
        .hit_bid = hit_bid,
        .hit_pslot = hit_pslot,
        .empty_bid = empty_bid,
        .fallback_bid = fallback_bid,
        .phase = be->frame_phase,
    };
    if (_PyMethodSpecial_EmitDictProbe0(be, &spec, args[0], args[1], _PyJIT_NO_REF,
                                  kkind, const_ko, const_hash) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

/* Inline exact-dict lookup for GetItem.Generic (obj.Subscript) inside a pure
 * `try: d[k] except KeyError:` region so miss-heavy dict sites that deoptimized
 * from GetItem.Dict still elide KeyError allocation and unwinding. */
static int
try_inline_dict_subscript_try(const MJInlineSite *site, MJBlockEmit *be,
                              const _PyJitRef *args, const _PyFbHeader *fh,
                              int32_t ok_bid, int16_t ok_pslot,
                              int32_t err_bid)
{
    MJMethod *m = site->m;
    if (site->ic != NULL || be_block(be)->is_cold || ok_pslot < 0 ||
        fh == NULL || fh->kind != FB_BINARY ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 20)
    {
        return 0;
    }
    const MJTryHandlerInfo *th = _PyMethodJit_FindTryHandler(
        m, site->py_word, PyExc_KeyError);
    if (th == NULL) {
        return 0;
    }
    const _PyFbBinary *fb = (const _PyFbBinary *)fh;
    if (fb->lhs_version == 0 ||
        _PyType_LookupByVersion(fb->lhs_version) != &PyDict_Type) {
        return 0;
    }
    int dict_slot = site_find_src_slot(site, 0);
    int key_slot = site_find_src_slot(site, 1);
    if (dict_slot < 0 || key_slot < 0) {
        return 0;
    }
    PyObject *const_ko = NULL;
    Py_hash_t const_hash = -1;
    MJDictKeyKind kkind = _PyMethodSpecial_DictClassifyKey(
        be, args[1], &const_ko, &const_hash);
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
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_Subscript;
    fb_blk->u.cases.call_nargs = 2;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_Subscript);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, dict_slot);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, key_slot);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    fb_blk->u.cases.payload_slot[0] = ok_pslot;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

    int32_t elide_bid = _PyMethodJit_EmitTryElideBlock(
        m, site->py_word, be->frame_phase, th, fallback_bid);
    if (elide_bid < 0) {
        return -1;
    }

    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[0]);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef dobj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, dobj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyDict_Type),
                     fallback_bid) < 0) {
        return -1;
    }

    MJDictProbeSpec spec = {
        .site = site,
        .op_kind = MJ_DICT_OP_GET,
        .dict_slot = dict_slot,
        .key_slot = key_slot,
        .val_slot = -1,
        .hit_bid = ok_bid,
        .hit_pslot = ok_pslot,
        .empty_bid = elide_bid,
        .fallback_bid = fallback_bid,
        .phase = be->frame_phase,
    };
    if (_PyMethodSpecial_EmitDictProbe0(be, &spec, args[0], args[1], _PyJIT_NO_REF,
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
    MJDictKeyKind kkind = _PyMethodSpecial_DictClassifyKey(be, args[1],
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
    if (_PyMethodSpecial_EmitDictProbe0(be, &spec, args[0], args[1], _PyJIT_NO_REF,
                                  kkind, const_ko, const_hash) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

#ifdef _Py_NO_GC_HEAD
static int
dict_store_val_is_const_non_gc(const MJBlockEmit *be, _PyJitRef val_ref)
{
    const _PyJitIR *ir = be_block((MJBlockEmit *)be)->ir;
    if (val_ref >= ir->nins || ir->ins[val_ref].op != _PyJIT_OP_trace_Const ||
        ir->ins[val_ref].rep != _PyJIT_REP_WORD) {
        return 0;
    }
    PyValueBorrow v = { (uintptr_t)ir->ins[val_ref].imm };
    if (!PyValue_IsObject(v)) {
        return 1;
    }
    PyObject *vo = PyValue_AsKnownObjectBorrow(v);
    return (vo->ob_flags & _Py_OBJ_HAVE_GC) == 0;
}

static int
be_guard_obj_flag_bits(MJBlockEmit *be, _PyJitRef obj_val, int64_t off,
                       int is_u16, int64_t mask, uint16_t cmp_op,
                       int32_t fail_bid)
{
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, obj_val);
    _PyJitRef bits = is_u16
        ? _PyMethodJit_BeLoadU16At(be, obj, off)
        : _PyMethodJit_BeLoadU8At(be, obj, off);
    _PyJitRef masked = be_arith_i64(
        be, _PyJIT_OP_arith_And, bits,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, mask));
    return be_guard_cmp(be, cmp_op, masked,
                        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                        fail_bid);
}
#endif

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
    MJDictKeyKind kkind = _PyMethodSpecial_DictClassifyKey(be, args[1],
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
        .use_tpl_slots = 0,
        .take_kv = 0,
        .allow_empty_insert = (kkind != MJ_DKEY_CONST_PTR),
    };
#ifdef _Py_NO_GC_HEAD
    if (!dict_store_val_is_const_non_gc(be, args[2])) {
        /* Soundness guard for primitive-only dict GC untracking:
         * if val is a heap object and dict is untracked, check whether val
         * carries _Py_OBJ_HAVE_GC in a cold block and bail to C _PyRop_DictStore
         * (which re-tracks dict) before mutating me_value. Primitive values
         * (int51/float/bool/None) skip all memory loads and stay inline. */
        int32_t probe_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t untracked_chk_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (probe_bid < 0 || untracked_chk_bid < 0) {
            return -1;
        }
        _PyJitRef val_is_obj = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[2]);
        if (_PyMethodJit_BeEmitGuard(be, val_is_obj, probe_bid) < 0) {
            return -1;
        }
        if (be_guard_obj_flag_bits(be, args[0],
                                   (int64_t)offsetof(PyObject, ob_gc_bits), 0,
                                   (int64_t)_PyGC_BITS_TRACKED,
                                   _PyJIT_OP_arith_Ne, untracked_chk_bid) < 0) {
            return -1;
        }
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = probe_bid;

        MJBlockEmit ube;
        _PyMethodJit_BeInit(&ube, m, untracked_chk_bid, site->py_word,
                            be->frame_phase, NULL);
        _PyJitRef uv = site_load_slot(site, &ube, val_slot);
        if (be_guard_obj_flag_bits(&ube, uv,
                                   (int64_t)offsetof(PyObject, ob_flags), 1,
                                   (int64_t)_Py_OBJ_HAVE_GC,
                                   _PyJIT_OP_arith_Eq, fallback_bid) < 0) {
            return -1;
        }
        be_block(&ube)->term = MJ_TERM_JUMP;
        be_block(&ube)->succ[0] = probe_bid;

        MJBlockEmit pbe;
        _PyMethodJit_BeInit(&pbe, m, probe_bid, site->py_word,
                            be->frame_phase, NULL);
        _PyJitRef pd = site_load_slot(site, &pbe, dict_slot);
        _PyJitRef pk = site_load_slot(site, &pbe, key_slot);
        _PyJitRef pv = site_load_slot(site, &pbe, val_slot);
        if (_PyMethodSpecial_EmitDictProbe0(&pbe, &spec, pd, pk, pv,
                                            kkind, const_ko, const_hash) < 0) {
            return -1;
        }
        return m->failed ? -1 : 1;
    }
#endif
    if (_PyMethodSpecial_EmitDictProbe0(be, &spec, args[0], args[1], args[2],
                                  kkind, const_ko, const_hash) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
/* Inline obj.DictPut (AddEntry.Put for dict comprehensions `{k: v for ...}`):
 * key and value are already owned (taken by own.Take), so empty-slot insert
 * moves them straight into dk_entries with zero dup/close overhead. */
static int
try_inline_dict_put(const MJInlineSite *site, uint16_t *next_slot,
                    MJBlockEmit *be, const _PyJitRef *args,
                    int32_t ok_bid, int32_t err_bid)
{
    MJMethod *m = site->m;
    if (m->tier == MJ_TIER_BASELINE || be_block(be)->is_cold ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    PyObject *const_ko = NULL;
    Py_hash_t const_hash = -1;
    MJDictKeyKind kkind = _PyMethodSpecial_DictClassifyKey(be, args[1],
                                                   &const_ko, &const_hash);
    if (kkind == MJ_DKEY_UNSUPPORTED || kkind == MJ_DKEY_CONST_PTR) {
        return 0;
    }
    int16_t dict_tpl = special_alloc_tpl(m, next_slot);
    int16_t key_tpl = special_alloc_tpl(m, next_slot);
    int16_t val_tpl = special_alloc_tpl(m, next_slot);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)dict_tpl, args[0]);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)key_tpl, args[1]);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)val_tpl, args[2]);

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_DictPut;
    fb_blk->u.cases.call_nargs = 3;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_DictPut);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = _PyMethodJit_BeLoadTpl(&fbe, (uint16_t)dict_tpl, _PyJIT_REP_WORD);
    fb_blk->u.cases.call_args[1] = _PyMethodJit_BeLoadTpl(&fbe, (uint16_t)key_tpl, _PyJIT_REP_WORD);
    fb_blk->u.cases.call_args[2] = _PyMethodJit_BeLoadTpl(&fbe, (uint16_t)val_tpl, _PyJIT_REP_WORD);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    for (int ci = 0; ci < 2; ci++) {
        fb_blk->u.cases.payload_slot[ci] = -1;
        fb_blk->u.cases.second_slot[ci] = -1;
    }

    MJDictProbeSpec spec = {
        .site = site,
        .op_kind = MJ_DICT_OP_STORE,
        .dict_slot = dict_tpl,
        .key_slot = key_tpl,
        .val_slot = val_tpl,
        .hit_bid = ok_bid,
        .hit_pslot = -1,
        .empty_bid = -1,
        .fallback_bid = fallback_bid,
        .phase = be->frame_phase,
        .use_tpl_slots = 1,
        .take_kv = 1,
        .allow_empty_insert = 1,
    };
#ifdef _Py_NO_GC_HEAD
    if (!dict_store_val_is_const_non_gc(be, args[2])) {
        int32_t probe_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t untracked_chk_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (probe_bid < 0 || untracked_chk_bid < 0) {
            return -1;
        }
        _PyJitRef val_is_obj = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[2]);
        if (_PyMethodJit_BeEmitGuard(be, val_is_obj, probe_bid) < 0) {
            return -1;
        }
        if (be_guard_obj_flag_bits(be, args[0],
                                   (int64_t)offsetof(PyObject, ob_gc_bits), 0,
                                   (int64_t)_PyGC_BITS_TRACKED,
                                   _PyJIT_OP_arith_Ne, untracked_chk_bid) < 0) {
            return -1;
        }
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = probe_bid;

        MJBlockEmit ube;
        _PyMethodJit_BeInit(&ube, m, untracked_chk_bid, site->py_word,
                            be->frame_phase, NULL);
        _PyJitRef uv = _PyMethodJit_BeLoadTpl(&ube, (uint16_t)val_tpl, _PyJIT_REP_WORD);
        if (be_guard_obj_flag_bits(&ube, uv,
                                   (int64_t)offsetof(PyObject, ob_flags), 1,
                                   (int64_t)_Py_OBJ_HAVE_GC,
                                   _PyJIT_OP_arith_Eq, fallback_bid) < 0) {
            return -1;
        }
        be_block(&ube)->term = MJ_TERM_JUMP;
        be_block(&ube)->succ[0] = probe_bid;

        MJBlockEmit pbe;
        _PyMethodJit_BeInit(&pbe, m, probe_bid, site->py_word,
                            be->frame_phase, NULL);
        _PyJitRef pd = _PyMethodJit_BeLoadTpl(&pbe, (uint16_t)dict_tpl, _PyJIT_REP_WORD);
        _PyJitRef pk = _PyMethodJit_BeLoadTpl(&pbe, (uint16_t)key_tpl, _PyJIT_REP_WORD);
        _PyJitRef pv = _PyMethodJit_BeLoadTpl(&pbe, (uint16_t)val_tpl, _PyJIT_REP_WORD);
        if (_PyMethodSpecial_EmitDictProbe0(&pbe, &spec, pd, pk, pv,
                                            kkind, const_ko, const_hash) < 0) {
            return -1;
        }
        return m->failed ? -1 : 1;
    }
#endif
    if (_PyMethodSpecial_EmitDictProbe0(be, &spec, args[0], args[1], args[2],
                                        kkind, const_ko, const_hash) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}
#endif

/* Inline guard-predicates immediately consumed by _PyTRACE_TPL_CHECK:
 * obj.DictSubscriptSlot, obj.DictAssignSlot, obj.ExactAnyDict,
 * obj.ExactAnySet, obj.ExactSequence, obj.ExactRangeIter,
 * call.CalleeBound, and call.CalleeBoundMethod. */
int
_PyMethodJit_TryInlineCheckPredicateAt(MJMethod *m, MJBlockEmit *be,
                                       uint16_t op, const _PyJitRef *args,
                                       int nargs, int32_t miss_bid)
{
    if (miss_bid < 0 || be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int supported =
        (nargs == 1 && (op == _PyJIT_OP_obj_DictSubscriptSlot ||
                        op == _PyJIT_OP_obj_DictAssignSlot ||
                        op == _PyJIT_OP_obj_ExactAnyDict ||
                        op == _PyJIT_OP_obj_ExactAnySet ||
                        op == _PyJIT_OP_obj_ExactSequence
#ifndef Py_GIL_DISABLED
                        || op == _PyJIT_OP_obj_ExactRangeIter
#endif
                        )) ||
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
    if (op == _PyJIT_OP_obj_DictSubscriptSlot ||
        op == _PyJIT_OP_obj_DictAssignSlot) {
        int is_sub = (op == _PyJIT_OP_obj_DictSubscriptSlot);
        int64_t slot_off = is_sub
            ? (int64_t)offsetof(PyMappingMethods, mp_subscript)
            : (int64_t)offsetof(PyMappingMethods, mp_ass_subscript);
        void *want_fn = is_sub
            ? (void *)_PyDict_Subscript
            : (void *)_PyDict_StoreSubscript;
        _PyJitRef am = _PyMethodJit_BeLoadFieldCached(
            be, tp, _PyJIT_FIELD_Type_as_mapping, _PyJIT_REP_PTR, -1);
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
        uint16_t ml_field = is_md
            ? _PyJIT_FIELD_MethodDescr_method
            : _PyJIT_FIELD_CFunction_ml;
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)want_tp),
                         miss_bid) < 0) {
            return -1;
        }
        _PyJitRef ml = _PyMethodJit_BeLoadFieldCached(
            be, obj, ml_field, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ml, args[1], miss_bid) < 0) {
            return -1;
        }
    }
    else if (op == _PyJIT_OP_obj_ExactRangeIter) {
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyRangeIter_Type),
                         miss_bid) < 0) {
            return -1;
        }
    }
    else if (op == _PyJIT_OP_obj_ExactSequence) {
        _PyJitRef eq0 = be_cmp_bool(
            be, _PyJIT_OP_arith_Eq, tp,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)&PyUnicode_Type));
        _PyJitRef eq1 = be_cmp_bool(
            be, _PyJIT_OP_arith_Eq, tp,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)&PyTuple_Type));
        _PyJitRef eq2 = be_cmp_bool(
            be, _PyJIT_OP_arith_Eq, tp,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)&PyList_Type));
        _PyJitRef ok01 = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, eq0, eq1);
        _PyJitRef ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, ok01, eq2);
        if (_PyMethodJit_BeEmitGuard(be, ok, miss_bid) < 0) {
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
be_emit_ascii_singleton_from_code(MJBlockEmit *be, _PyJitRef ch)
{
    static_assert(Py_ARRAY_LENGTH(_Py_SINGLETON(strings).ascii) == 128,
                  "AsciiChar inline assumes 128 ASCII singletons");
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
    static_assert(sizeof(PyCompactUnicodeObject) == 48,
                  "UCS4 AsciiChar inline assumes 48-byte PyCompactUnicodeObject");
    static_assert(sizeof(Py_UCS4) == 4,
                  "UCS4 AsciiChar inline assumes 4-byte Py_UCS4");
    MJMethod *m = site->m;
    int str_slot = site_find_src_slot(site, 0);
    int key_slot = site_find_src_slot(site, 1);
    if (str_slot < 0 || key_slot < 0) {
        return 0;
    }
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t ucs4_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (fallback_bid < 0 || ucs4_bid < 0) {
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

    /* Compact UCS4 fast path: guard kind == 4 && compact == 1 && !ascii,
     * load Py_UCS4 at sizeof(PyCompactUnicodeObject) + idx*4, and return
     * the immortal ASCII singleton when ch < 128. */
    MJBlockEmit ube;
    _PyMethodJit_BeInit(&ube, m, ucs4_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef us = site_load_slot(site, &ube, str_slot);
    _PyJitRef uk = site_load_slot(site, &ube, key_slot);
    _PyJitRef uso = _PyMethodJit_BeEmitUnary(
        &ube, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, us);
    if (be_guard_compact_ucs4(&ube, uso, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ulen = _PyMethodJit_BeLoadFieldCached(
        &ube, uso, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_SIZE, -1);
    _PyJitRef uidx_raw = _PyMethodJit_BeEmitUnary(
        &ube, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, uk);
    _PyJitRef uidx = _PyMethodJit_BeEmitBinop(
        &ube, _PyJIT_OP_arith_FoldFromEnd, _PyJIT_REP_SIZE, uidx_raw, ulen);
    _PyJitRef uch_ptr = be_ptr_at_indexed_off(
        &ube, uso, uidx, 2, (int64_t)sizeof(PyCompactUnicodeObject));
    _PyJitRef uch = _PyMethodJit_BeLoadU32At(&ube, uch_ptr, 0);
    if (be_guard_cmp(&ube, _PyJIT_OP_arith_Lt, uch,
                     _PyMethodJit_BeConst(&ube, _PyJIT_REP_I64, 128),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ures = be_emit_ascii_singleton_from_code(&ube, uch);
    _PyMethodJit_BeStoreTpl(&ube, (uint16_t)res_slot, ures);
    be_block(&ube)->term = MJ_TERM_JUMP;
    be_block(&ube)->succ[0] = cont_bid;

    _PyJitRef so = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
    if (be_guard_compact_ascii(be, so, ucs4_bid) < 0) {
        return -1;
    }
    _PyJitRef slen = _PyMethodJit_BeLoadFieldCached(
        be, so, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_SIZE, -1);
    _PyJitRef sidx_raw = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, args[1]);
    _PyJitRef sidx = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_FoldFromEnd, _PyJIT_REP_SIZE, sidx_raw, slen);
    _PyJitRef res = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AsciiCharAt, _PyJIT_REP_WORD, so, sidx);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)res_slot, res);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = cont_bid;
    return m->failed ? -1 : 1;
}

int
_PyMethodSpecial_ExtractConstCompactAscii(const MJBlockEmit *be, _PyJitRef ref,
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
    if (_PyMethodSpecial_ExtractConstCompactAscii(be, args[2], &co, &clen, &cch0, &chash)) {
        dyn_v = args[1];
    }
    else if (_PyMethodSpecial_ExtractConstCompactAscii(be, args[1], &co, &clen, &cch0, &chash)) {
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
        _PyJitRef len1 = _PyMethodJit_BeLoadFieldCached(
            be, s1, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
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
            _PyJitRef h1 = _PyMethodJit_BeLoadFieldCached(
                be, s1, _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_I64, -1);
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
    _PyJitRef len1 = _PyMethodJit_BeLoadFieldCached(
        be, s1, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
    _PyJitRef len2 = _PyMethodJit_BeLoadFieldCached(
        be, s2, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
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
    _PyJitRef h1 = _PyMethodJit_BeLoadFieldCached(
        be, s1, _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_I64, -1);
    _PyJitRef neg1 = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, h1, neg1, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef h2 = _PyMethodJit_BeLoadFieldCached(
        be, s2, _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_I64, -1);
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


/* ---- Unified dispatchers shared by method_expand.c and method_inline_vframe.c */

/* Inline obj.AttrFrameClaimable(tstate, owner, const_name):
 * Fast-path non-object owners, types with _Py_TPATTR_NO_FRAME_TARGET (~95%),
 * and types with _Py_TPATTR_PROP_BLOOM whose bloom misses name's cached hash
 * (~4.5%), returning 0 without a C call.  Only possible property/__getattribute__
 * hits or uninitialized _tp_attr_flags fall back to _PyAttr_FrameClaimable. */
static int
emit_inline_attr_frame_claimable(const MJInlineSite *site, MJBlockEmit *be,
                                 const _PyJitRef *args, int16_t res_slot,
                                 int32_t cont_bid)
{
    MJMethod *m = site->m;
    int obj_slot = site_find_src_slot(site, 0);
    if (obj_slot < 0) {
        return 0;
    }
    const _PyJitIR *ir = be_block(be)->ir;
    if (args[2] >= ir->nins || ir->ins[args[2]].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    PyObject *name = (PyObject *)(uintptr_t)ir->ins[args[2]].imm;
    if (name == NULL) {
        return 0;
    }

    int32_t false_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (false_bid < 0 || fallback_bid < 0) {
        return -1;
    }
    if (emit_bool_const_block(m, site->py_word, be->frame_phase, false_bid,
                              res_slot, 0, cont_bid) < 0) {
        return -1;
    }

    /* Cold fallback: call _PyAttr_FrameClaimable(tstate, owner, name). */
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef fargs[3] = {
        _PyMethodJit_BeThread(&fbe),
        site_load_slot(site, &fbe, obj_slot),
        _PyMethodJit_BeConst(&fbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)name),
    };
    _PyJitRef fres = _PyMethodJit_BeEmitOp(
        &fbe, _PyJIT_OP_obj_AttrFrameClaimable, _PyJIT_REP_BOOL, 0, 0, fargs, 3);
    _PyMethodJit_BeStoreTpl(&fbe, (uint16_t)res_slot, fres);
    be_block(&fbe)->term = MJ_TERM_JUMP;
    be_block(&fbe)->succ[0] = cont_bid;

    int32_t miss_no_ft_bid = fallback_bid;
    Py_hash_t name_hash = PyUnicode_CheckExact(name)
        ? PyUnstable_Unicode_GET_CACHED_HASH(name) : -1;
    if (name_hash != -1) {
        int32_t bloom_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (bloom_bid < 0) {
            return -1;
        }
        miss_no_ft_bid = bloom_bid;
        MJBlockEmit bbe;
        _PyMethodJit_BeInit(&bbe, m, bloom_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef bv = site_load_slot(site, &bbe, obj_slot);
        _PyJitRef bo = _PyMethodJit_BeEmitUnary(
            &bbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, bv);
        _PyJitRef btp = _PyMethodJit_BeLoadFieldCached(
            &bbe, bo, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        _PyJitRef baflags = _PyMethodJit_BeLoadFieldCached(
            &bbe, btp, _PyJIT_FIELD_Type_attr_flags, _PyJIT_REP_I64, -1);
        _PyJitRef has_bloom = be_arith_i64(
            &bbe, _PyJIT_OP_arith_And, baflags,
            _PyMethodJit_BeConst(&bbe, _PyJIT_REP_I64, (int64_t)_Py_TPATTR_PROP_BLOOM));
        if (be_guard_cmp(&bbe, _PyJIT_OP_arith_Ne, has_bloom,
                         _PyMethodJit_BeConst(&bbe, _PyJIT_REP_I64, 0),
                         fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef bloom = _PyMethodJit_BeLoadFieldCached(
            &bbe, btp, _PyJIT_FIELD_Type_prop_bloom, _PyJIT_REP_I64, -1);
        _PyJitRef bit_hit = be_arith_i64(
            &bbe, _PyJIT_OP_arith_And, bloom,
            _PyMethodJit_BeConst(&bbe, _PyJIT_REP_I64,
                                 (int64_t)_PyType_PropBloomBit(name_hash)));
        if (be_guard_cmp(&bbe, _PyJIT_OP_arith_Eq, bit_hit,
                         _PyMethodJit_BeConst(&bbe, _PyJIT_REP_I64, 0),
                         fallback_bid) < 0) {
            return -1;
        }
        be_block(&bbe)->term = MJ_TERM_JUMP;
        be_block(&bbe)->succ[0] = false_bid;
    }

    /* Hot check: !IsObject(owner) or (_tp_attr_flags & NO_FRAME_TARGET) != 0 -> 0 */
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[1]);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, false_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[1]);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef aflags = _PyMethodJit_BeLoadFieldCached(
        be, tp, _PyJIT_FIELD_Type_attr_flags, _PyJIT_REP_I64, -1);
    _PyJitRef no_ft = be_arith_i64(
        be, _PyJIT_OP_arith_And, aflags,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_Py_TPATTR_NO_FRAME_TARGET));
    _PyJitRef is_no_ft = be_cmp_bool(
        be, _PyJIT_OP_arith_Ne, no_ft,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = is_no_ft;
    be_block(be)->succ[0] = false_bid;
    be_block(be)->succ[1] = miss_no_ft_bid;
    return m->failed ? -1 : 1;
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
    if (op == _PyJIT_OP_obj_AttrFrameClaimable && nargs == 3) {
        const _PyJitIR *ir = be_block((MJBlockEmit *)be)->ir;
        if (args[2] < ir->nins && ir->ins[args[2]].op == _PyJIT_OP_trace_Const &&
            ir->ins[args[2]].imm != 0 && site_find_src_slot(site, 0) >= 0)
        {
            *out_res_rep = _PyJIT_REP_BOOL;
            return 1;
        }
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
    if (op == _PyJIT_OP_obj_AttrFrameClaimable && nargs == 3) {
        return emit_inline_attr_frame_claimable(site, be, args, res_slot, cont_bid);
    }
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


/* ---- ForIter.Generic inline fast-path lowering ------------------------- */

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
    _PyJitRef ltp = _PyMethodJit_BeLoadTpl(&lbe, (uint16_t)fc->tp_tpl, _PyJIT_REP_PTR);
    if (be_guard_cmp(&lbe, _PyJIT_OP_arith_Eq, ltp,
                     _PyMethodJit_BeConst(&lbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyList_Type),
                     tup_bid) < 0) {
        return -1;
    }
    _PyJitRef lobj = _PyMethodJit_BeLoadTpl(&lbe, (uint16_t)fc->obj_tpl, _PyJIT_REP_PTR);
    _PyJitRef lcur = _PyMethodJit_BeLoadHome(&lbe, fc->cur_slot);
    _PyJitRef li = _PyMethodJit_BeEmitUnary(&lbe, _PyJIT_OP_val_UntagIndex, _PyJIT_REP_SIZE, lcur);
    _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(&lbe, lobj, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&lbe, _PyJIT_OP_arith_LtU, li, lsz, fc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef le = _PyMethodJit_BeLoadFieldIndexed(&lbe, lobj, li, _PyJIT_FIELD_List_items, _PyJIT_REP_WORD);
    _PyJitRef lv = _PyMethodJit_BeDup(&lbe, le);
    _PyJitRef lj = be_arith_i64(&lbe, _PyJIT_OP_arith_Add, li, _PyMethodJit_BeConst(&lbe, _PyJIT_REP_I64, 1));
    _PyJitRef lnc = _PyMethodJit_BeEmitUnary(&lbe, _PyJIT_OP_val_TagIndex, _PyJIT_REP_WORD, lj);
    _PyMethodJit_BeStoreTpl(&lbe, (uint16_t)fc->item_tpl, lv);
    _PyMethodJit_BeStoreTpl(&lbe, (uint16_t)fc->cur_tpl, lnc);
    be_block(&lbe)->term = MJ_TERM_JUMP;
    be_block(&lbe)->succ[0] = fc->pub_step_bid;

    /* Tuple virtual indexed pair: (PyTupleObject, TagIndex(i)) */
    MJBlockEmit tbe;
    _PyMethodJit_BeInit(&tbe, fc->m, tup_bid, fc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef ttp = _PyMethodJit_BeLoadTpl(&tbe, (uint16_t)fc->tp_tpl, _PyJIT_REP_PTR);
    if (be_guard_cmp(&tbe, _PyJIT_OP_arith_Eq, ttp,
                     _PyMethodJit_BeConst(&tbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTuple_Type),
                     fc->generic_bid) < 0) {
        return -1;
    }
    _PyJitRef tobj = _PyMethodJit_BeLoadTpl(&tbe, (uint16_t)fc->obj_tpl, _PyJIT_REP_PTR);
    _PyJitRef tcur = _PyMethodJit_BeLoadHome(&tbe, fc->cur_slot);
    _PyJitRef ti = _PyMethodJit_BeEmitUnary(&tbe, _PyJIT_OP_val_UntagIndex, _PyJIT_REP_SIZE, tcur);
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(&tbe, tobj, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&tbe, _PyJIT_OP_arith_LtU, ti, tsz, fc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef te = _PyMethodJit_BeLoadFieldIndexed(&tbe, tobj, ti, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD);
    _PyJitRef tv = _PyMethodJit_BeDup(&tbe, te);
    _PyJitRef tj = be_arith_i64(&tbe, _PyJIT_OP_arith_Add, ti, _PyMethodJit_BeConst(&tbe, _PyJIT_REP_I64, 1));
    _PyJitRef tnc = _PyMethodJit_BeEmitUnary(&tbe, _PyJIT_OP_val_TagIndex, _PyJIT_REP_WORD, tj);
    _PyMethodJit_BeStoreTpl(&tbe, (uint16_t)fc->item_tpl, tv);
    _PyMethodJit_BeStoreTpl(&tbe, (uint16_t)fc->cur_tpl, tnc);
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
    _PyJitRef litp = _PyMethodJit_BeLoadTpl(&libe, (uint16_t)fc->tp_tpl, _PyJIT_REP_PTR);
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
    _PyJitRef liobj = _PyMethodJit_BeLoadTpl(&libe, (uint16_t)fc->obj_tpl, _PyJIT_REP_PTR);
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
    _PyMethodJit_BeStoreTpl(&libe, (uint16_t)fc->item_tpl, liv);
    be_block(&libe)->term = MJ_TERM_JUMP;
    be_block(&libe)->succ[0] = fc->pub_adv_bid;

    /* range_iterator */
    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, fc->m, rng_bid, fc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef rtp = _PyMethodJit_BeLoadTpl(&rbe, (uint16_t)fc->tp_tpl, _PyJIT_REP_PTR);
    if (be_guard_cmp(&rbe, _PyJIT_OP_arith_Eq, rtp,
                     _PyMethodJit_BeConst(&rbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyRangeIter_Type),
                     ti_bid) < 0) {
        return -1;
    }
    _PyJitRef robj = _PyMethodJit_BeLoadTpl(&rbe, (uint16_t)fc->obj_tpl, _PyJIT_REP_PTR);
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
    _PyJitRef rval = _PyMethodJit_BeEmitUnary(&rbe, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD, rstart);
    _PyMethodJit_BeStoreTpl(&rbe, (uint16_t)fc->item_tpl, rval);
    be_block(&rbe)->term = MJ_TERM_JUMP;
    be_block(&rbe)->succ[0] = fc->pub_adv_bid;

    /* tuple_iterator */
    MJBlockEmit tibe;
    _PyMethodJit_BeInit(&tibe, fc->m, ti_bid, fc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef titp = _PyMethodJit_BeLoadTpl(&tibe, (uint16_t)fc->tp_tpl, _PyJIT_REP_PTR);
    if (be_guard_cmp(&tibe, _PyJIT_OP_arith_Eq, titp,
                     _PyMethodJit_BeConst(&tibe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTupleIter_Type),
                     fc->generic_bid) < 0) {
        return -1;
    }
    _PyJitRef tiobj = _PyMethodJit_BeLoadTpl(&tibe, (uint16_t)fc->obj_tpl, _PyJIT_REP_PTR);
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
    _PyMethodJit_BeStoreTpl(&tibe, (uint16_t)fc->item_tpl, tiv);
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
    int32_t pub_adv_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t exhaust_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t exhaust_ev_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t generic_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t err_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (pub_step_bid < 0 || pub_adv_bid < 0 || exhaust_bid < 0 ||
        exhaust_ev_bid < 0 || generic_bid < 0 || err_bid < 0) {
        return -1;
    }

    uint16_t next_slot = 0;
    int16_t item_tpl = special_alloc_tpl(m, &next_slot);
    int16_t cur_tpl = special_alloc_tpl(m, &next_slot);
    int16_t obj_tpl = special_alloc_tpl(m, &next_slot);
    int16_t tp_tpl = special_alloc_tpl(m, &next_slot);

    /* Publish (item, next_cursor) -> next_bid */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, pub_step_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef iv = _PyMethodJit_BeLoadTpl(&be, (uint16_t)item_tpl, _PyJIT_REP_WORD);
    _PyJitRef nc = _PyMethodJit_BeLoadTpl(&be, (uint16_t)cur_tpl, _PyJIT_REP_WORD);
    _PyJitRef old = _PyMethodJit_BeLoadHome(&be, dst_slot);
    _PyMethodJit_BeStoreHome(&be, dst_slot, iv);
    _PyMethodJit_BeStoreHome(&be, cur_slot, nc);
    _PyMethodJit_BeClose(&be, old);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = next_bid;

    /* Publish (item only, cursor stays vacant) -> next_bid */
    _PyMethodJit_BeInit(&be, m, pub_adv_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef aiv = _PyMethodJit_BeLoadTpl(&be, (uint16_t)item_tpl, _PyJIT_REP_WORD);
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

    /* Exhausted (obj.GenericStep end(%ev)) */
    _PyMethodJit_BeInit(&be, m, exhaust_ev_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef ezword = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);
    _PyJitRef ev = _PyMethodJit_BeLoadTpl(&be, (uint16_t)item_tpl, _PyJIT_REP_WORD);
    _PyJitRef evr = _PyMethodJit_BeLoadHome(&be, recv_slot);
    _PyMethodJit_BeStoreHome(&be, recv_slot, ezword);
    _PyMethodJit_BeStoreHome(&be, cur_slot, ezword);
    _PyMethodJit_BeClose(&be, evr);
    _PyMethodJit_BeClose(&be, ev);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = done_bid;

    /* Error path */
    MJBlock *eb = &m->blocks[err_bid];
    eb->term = MJ_TERM_EXIT_RAISE;
    eb->u.exit_raise.word = w;
    eb->u.exit_raise.entry = ROP_POINT_ForIter_Failed;
    eb->u.exit_raise.use_frame_ip = 0;

    /* C fallback: obj.GenericStep(tstate, frame, recv, cur, out_slot) */
    _PyMethodJit_BeInit(&be, m, generic_bid, w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&be);
    _PyJitRef out_slot = _PyMethodJit_BeEmitOp(
        &be, _PyJIT_OP_trace_Slot, _PyJIT_REP_PTR, 0,
        (int64_t)sizeof(uint64_t), NULL, 0);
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
    gb->succ[0] = pub_step_bid;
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
    if (be_emit_fb_tick(&be, fb, due_bid) < 0) {
        return -1;
    }
    int32_t indexed_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t plain_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    if (indexed_bid < 0 || plain_bid < 0) {
        return -1;
    }
    _PyJitRef recv = _PyMethodJit_BeLoadHome(&be, recv_slot);
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, recv);
    if (_PyMethodJit_BeEmitGuard(&be, is_obj, generic_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, recv);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(&be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyMethodJit_BeStoreTpl(&be, (uint16_t)obj_tpl, obj);
    _PyMethodJit_BeStoreTpl(&be, (uint16_t)tp_tpl, tp);
    _PyJitRef cur = _PyMethodJit_BeLoadHome(&be, cur_slot);
    _PyJitRef is_vacant = _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_val_CursorIsVacant, _PyJIT_REP_BOOL, cur);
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

/* ---- Unboxed ForIter.DictItems + Unpack(2) & ForIter.Slot DictKeys/Values -- */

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
        m->winfo[w].handler != ROP_HANDLER_ForIter_DictItems ||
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
    _PyJitRef obj_ptr = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, obj_word);
    _PyJitRef rc32 = _PyMethodJit_BeLoadU32At(
        be, obj_ptr, (int64_t)offsetof(PyObject, ob_refcnt));
    _PyJitRef imm = be_arith_i64(
        be, _PyJIT_OP_arith_Shr, rc32,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 31));
    return _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Or, _PyJIT_REP_WORD, obj_word, imm);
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
    return _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, dk, ent_off);
}

static void
emit_dict_items_commit_kv(MJBlockEmit *be, const MJDictItemsUnpackSpec *sp,
                          _PyJitRef it_obj, _PyJitRef i_ref, _PyJitRef len_ref,
                          _PyJitRef key_val, _PyJitRef val_val)
{
    _PyJitRef next_i = be_arith_i64(
        be, _PyJIT_OP_arith_Add, i_ref,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyJitRef next_len = be_arith_i64(
        be, _PyJIT_OP_arith_Sub, len_ref,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreAtOff(
        be, it_obj, (int64_t)offsetof(_PyDictIterObject, di_pos), next_i);
    _PyMethodJit_BeStoreAtOff(
        be, it_obj, (int64_t)offsetof(_PyDictIterObject, len), next_len);

    _PyJitRef k_dup = _PyMethodJit_BeDup(be, key_val);
    _PyJitRef v_dup = _PyMethodJit_BeDup(be, val_val);

    _PyJitRef old_item = _PyMethodJit_BeLoadHome(be, sp->dst_slot);
    _PyMethodJit_BeStoreHome(be, sp->dst_slot,
                             _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
    _PyJitRef old0 = _PyMethodJit_BeLoadHome(be, sp->dst0);
    _PyMethodJit_BeStoreHome(be, sp->dst0, k_dup);
    _PyJitRef old1 = _PyMethodJit_BeLoadHome(be, sp->dst1);
    _PyMethodJit_BeStoreHome(be, sp->dst1, v_dup);

    be->py_word = sp->w1;
    _PyMethodJit_BeClose(be, old_item);
    _PyMethodJit_BeClose(be, old0);
    _PyMethodJit_BeClose(be, old1);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = sp->after_bid;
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
    _PyMethodJit_BeStoreTpl(&nbe, (uint16_t)end_pslot,
                            _PyMethodJit_BeConst(&nbe, _PyJIT_REP_WORD,
                                                 (int64_t)_PyValue_Word(PyValue_None)));
    be_block(&nbe)->term = MJ_TERM_JUMP;
    be_block(&nbe)->succ[0] = end_bid;

    /* Exhausted with di_pos >= dk_nentries (guard di_pos >= 0, clear di_dict, close d) */
    MJBlockEmit ebe;
    _PyMethodJit_BeInit(&ebe, m, exhaust_d_bid, w, phase, NULL);
    _PyJitRef it = _PyMethodJit_BeEmitUnary(
        &ebe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        _PyMethodJit_BeLoadHome(&ebe, iter_slot));
    _PyJitRef pos = _PyMethodJit_BeLoadFieldCached(
        &ebe, it, _PyJIT_FIELD_DictIter_pos, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&ebe, _PyJIT_OP_arith_Le,
                     _PyMethodJit_BeConst(&ebe, _PyJIT_REP_I64, 0), pos,
                     slow_bid) < 0) {
        return -1;
    }
    _PyJitRef d_ptr = _PyMethodJit_BeLoadFieldCached(
        &ebe, it, _PyJIT_FIELD_DictIter_dict, _PyJIT_REP_PTR, -1);
    _PyMethodJit_BeStoreAtOff(
        &ebe, it, (int64_t)offsetof(_PyDictIterObject, di_dict),
        _PyMethodJit_BeConst(&ebe, _PyJIT_REP_PTR, 0));
    _PyJitRef d_val = _PyMethodJit_BeEmitUnary(
        &ebe, _PyJIT_OP_val_FromObject, _PyJIT_REP_WORD, d_ptr);
    _PyMethodJit_BeClose(&ebe, d_val);
    _PyMethodJit_BeStoreTpl(&ebe, (uint16_t)end_pslot,
                            _PyMethodJit_BeConst(&ebe, _PyJIT_REP_WORD,
                                                 (int64_t)_PyValue_Word(PyValue_None)));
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
    _PyJitRef it_obj = _PyMethodJit_BeEmitUnary(
        &gbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        _PyMethodJit_BeLoadHome(&gbe, sp->iter_slot));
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
    _PyJitRef ep = _PyMethodJit_BeEmitBinop(
        &gbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, entries, eoff);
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
    emit_dict_items_commit_kv(&gbe, sp, it_obj, i, len, key_val, val);
    return m->failed ? -1 : 0;
}

static int
try_inline_dict_items_step(const MJInlineSite *site, MJBlockEmit *be,
                           const _PyJitRef *args,
                           int32_t item_bid, int16_t item_pslot,
                           int32_t end_bid, int16_t end_pslot,
                           int32_t err_bid)
{
    static_assert(sizeof(PyDictUnicodeEntry) == 16,
                  "dict_items unicode fast path assumes 16-byte PyDictUnicodeEntry");
    MJMethod *m = site->m;
    if (site->ic != NULL || m->tier == MJ_TIER_BASELINE ||
        be_block(be)->is_cold || item_pslot < 0 || end_pslot < 0 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 10)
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
    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t exhaust_null_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t exhaust_d_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t gen_bid = _PyMethodJit_NewBlock(m, -1, 0);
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

    if (emit_dict_items_cold_blocks(m, &sp, item_bid, item_pslot, err_bid) < 0 ||
        emit_dict_items_general_block(m, &sp, gen_bid) < 0)
    {
        return -1;
    }

    /* Hot combined-Unicode fast path directly in `be` (0 tpl spills!) */
    _PyJitRef it_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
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
    _PyJitRef key_word = _PyMethodJit_BeLoadAtOff(
        be, ep, (int64_t)offsetof(PyDictUnicodeEntry, me_key), _PyJIT_REP_WORD);
    _PyJitRef key_val = be_tag_nonnum_obj_value(be, key_word);
    emit_dict_items_commit_kv(be, &sp, it_obj, i, len, key_val, val);
    return m->failed ? -1 : 1;
}

/* Inline combined-Unicode and General dict iteration for ForIter.Slot when
 * the iterator is PyDictIterKey_Type (for k in d / d.keys()) or
 * PyDictIterValue_Type (for v in d.values()). */
static int
try_inline_dict_slot_step(const MJInlineSite *site, uint16_t *next_slot,
                          MJBlockEmit *be, const _PyJitRef *args,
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
    uint32_t w = site->py_word;
    int iter_slot = (int)IR_B(m->words[site->word_idx]);
    MJFramePhase phase = be->frame_phase;

    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t exhaust_null_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t exhaust_d_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t gen_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t val_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (slow_bid < 0 || exhaust_null_bid < 0 || exhaust_d_bid < 0 ||
        gen_bid < 0 || val_bid < 0)
    {
        return -1;
    }
    int16_t val_tpl = special_alloc_tpl(m, next_slot);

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
    _PyJitRef v_val = _PyMethodJit_BeLoadTpl(&vbe, (uint16_t)val_tpl, _PyJIT_REP_WORD);
    _PyJitRef v_dup = _PyMethodJit_BeDup(&vbe, v_val);
    _PyMethodJit_BeStoreTpl(&vbe, (uint16_t)item_pslot, v_dup);
    be_block(&vbe)->term = MJ_TERM_JUMP;
    be_block(&vbe)->succ[0] = item_bid;

    /* General-keys hot block (int/object keys, e.g. networkx_k_core) */
    MJBlockEmit gbe;
    _PyMethodJit_BeInit(&gbe, m, gen_bid, w, phase, NULL);
    _PyJitRef git = _PyMethodJit_BeEmitUnary(
        &gbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        _PyMethodJit_BeLoadHome(&gbe, iter_slot));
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
    _PyJitRef gep = _PyMethodJit_BeEmitBinop(
        &gbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, gentries, geoff);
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
    _PyMethodJit_BeStoreAtOff(
        &gbe, git, (int64_t)offsetof(_PyDictIterObject, di_pos),
        be_arith_i64(&gbe, _PyJIT_OP_arith_Add, gi,
                     _PyMethodJit_BeConst(&gbe, _PyJIT_REP_I64, 1)));
    _PyMethodJit_BeStoreAtOff(
        &gbe, git, (int64_t)offsetof(_PyDictIterObject, len),
        be_arith_i64(&gbe, _PyJIT_OP_arith_Sub, glen,
                     _PyMethodJit_BeConst(&gbe, _PyJIT_REP_I64, 1)));
    _PyMethodJit_BeStoreTpl(&gbe, (uint16_t)val_tpl, gval);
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
    _PyMethodJit_BeStoreTpl(&gbe, (uint16_t)item_pslot, gk_dup);
    be_block(&gbe)->term = MJ_TERM_JUMP;
    be_block(&gbe)->succ[0] = item_bid;

    /* Hot combined-Unicode fast path directly in `be` */
    _PyJitRef it_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[2]);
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
    _PyJitRef is_kv = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, is_key, is_val);
    if (_PyMethodJit_BeEmitGuard(be, is_kv, slow_bid) < 0) {
        return -1;
    }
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
    _PyMethodJit_BeStoreAtOff(
        be, it_obj, (int64_t)offsetof(_PyDictIterObject, di_pos),
        be_arith_i64(be, _PyJIT_OP_arith_Add, i,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1)));
    _PyMethodJit_BeStoreAtOff(
        be, it_obj, (int64_t)offsetof(_PyDictIterObject, len),
        be_arith_i64(be, _PyJIT_OP_arith_Sub, len,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1)));
    _PyMethodJit_BeStoreTpl(be, (uint16_t)val_tpl, val);
    if (_PyMethodJit_BeEmitGuard(be, is_key, val_bid) < 0) {
        return -1;
    }
    _PyJitRef uk_word = _PyMethodJit_BeLoadAtOff(
        be, ep, (int64_t)offsetof(PyDictUnicodeEntry, me_key), _PyJIT_REP_WORD);
    _PyJitRef uk_val = be_tag_nonnum_obj_value(be, uk_word);
    _PyJitRef uk_dup = _PyMethodJit_BeDup(be, uk_val);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)item_pslot, uk_dup);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = item_bid;
    return m->failed ? -1 : 1;
}

/* collections.deque.append (unbound DescriptorFast & bound BuiltinFast) is
 * handled through special_intrinsics.c via the shared intrinsic registry. */
#endif

/* ---- Generic C Buffer Protocol (1D/2D scalar indexing & lease windows) -- */

static inline int
be_guard_inline_int(MJBlockEmit *be, _PyJitRef v, int32_t fail_bid)
{
    _PyJitRef ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, v, v);
    return _PyMethodJit_BeEmitGuard(be, ok, fail_bid);
}

static inline int
be_guard_both_inline_int(MJBlockEmit *be, _PyJitRef a, _PyJitRef b,
                         int32_t fail_bid)
{
    _PyJitRef ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, a, b);
    return _PyMethodJit_BeEmitGuard(be, ok, fail_bid);
}

static inline void
be_emit_store_mem_width(MJBlockEmit *be, _PyJitRef addr, int64_t off,
                        _PyJitRef val, int width)
{
    uint16_t op = (width == 1) ? _PyJIT_OP_mem_Store8
                : (width == 4) ? _PyJIT_OP_mem_Store32
                : _PyJIT_OP_mem_Store64;
    _PyJitRef sa[2] = { addr, val };
    (void)_PyMethodJit_BeEmitOp(be, op, _PyJIT_REP_NONE, 0, off, sa, 2);
}

static inline _PyJitRef
be_emit_buf_addr_1d(MJBlockEmit *be, _PyJitRef buf, _PyJitRef idx,
                    _PyJitRef stride)
{
    _PyJitRef off = be_arith_i64(be, _PyJIT_OP_arith_Mul, idx, stride);
    return _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_obj_AddressAt,
                                    _PyJIT_REP_PTR, buf, off);
}

static inline _PyJitRef
be_emit_buf_addr_2d(MJBlockEmit *be, _PyJitRef buf,
                    _PyJitRef idx0, _PyJitRef stride0,
                    _PyJitRef idx1, _PyJitRef stride1)
{
    _PyJitRef o0 = be_arith_i64(be, _PyJIT_OP_arith_Mul, idx0, stride0);
    _PyJitRef o1 = be_arith_i64(be, _PyJIT_OP_arith_Mul, idx1, stride1);
    _PyJitRef off = be_arith_i64(be, _PyJIT_OP_arith_Add, o0, o1);
    return _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_obj_AddressAt,
                                    _PyJIT_REP_PTR, buf, off);
}

#ifndef Py_GIL_DISABLED
typedef enum {
    BUF_SCALAR_F64 = 0,
    BUF_SCALAR_I64,
    BUF_SCALAR_I32,
    BUF_SCALAR_U8,
} BufScalarKind;

typedef struct {
    BufScalarKind kind;
    int fmt_code;
    char mv_ch;
    char mv_alt_ch;
    uint8_t width;
} BufScalarFmtDesc;

static const BufScalarFmtDesc BUF_SCALAR_FMTS[] = {
    { BUF_SCALAR_F64, _Py_BUF_FMT_F64, 'd', 0, 8 },
#if SIZEOF_LONG == 8
    { BUF_SCALAR_I64, _Py_BUF_FMT_I64, 'q', 'l', 8 },
#else
    { BUF_SCALAR_I64, _Py_BUF_FMT_I64, 'q', 0, 8 },
#endif
    { BUF_SCALAR_I32, _Py_BUF_FMT_I32, 'i', 0, 4 },
    { BUF_SCALAR_U8,  _Py_BUF_FMT_U8,  'B', 0, 1 },
};

/* Table-driven inline scalar load (`is_store == 0`) or store (`is_store == 1`)
 * dispatched by either 1-char memoryview format (`is_fmt_code == 0`, also
 * guarding `itemsize == desc->width`) or `_Py_BUF_FMT_*` (`is_fmt_code == 1`). */
static int
emit_buf_scalar_access_by_fmt(MJMethod *m, uint32_t py_word, MJFramePhase phase,
                              uint16_t *next_slot, MJBlockEmit *be,
                              int is_store, int is_fmt_code,
                              _PyJitRef fmt_val, _PyJitRef itemsize_ref,
                              _PyJitRef addr, _PyJitRef val,
                              int32_t ok_bid, int16_t ok_pslot,
                              int32_t fallback_bid)
{
    static_assert(sizeof(double) == 8 && sizeof(int) == 4 &&
                  sizeof(long long) == 8,
                  "buffer inline scalar access assumes standard scalar sizes");
    const size_t nfmts = Py_ARRAY_LENGTH(BUF_SCALAR_FMTS);
    int16_t addr_tpl = special_alloc_tpl(m, next_slot);
    int16_t fmt_tpl = special_alloc_tpl(m, next_slot);
    int16_t itemsize_tpl = (!is_fmt_code && itemsize_ref != _PyJIT_NO_REF)
        ? special_alloc_tpl(m, next_slot) : -1;
    int16_t val_tpl = is_store ? special_alloc_tpl(m, next_slot) : -1;
    _PyMethodJit_BeStoreTpl(be, (uint16_t)addr_tpl, addr);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)fmt_tpl, fmt_val);
    if (itemsize_tpl >= 0) {
        _PyMethodJit_BeStoreTpl(be, (uint16_t)itemsize_tpl, itemsize_ref);
    }
    if (val_tpl >= 0) {
        _PyMethodJit_BeStoreTpl(be, (uint16_t)val_tpl, val);
    }

    int32_t chk_bid[Py_ARRAY_LENGTH(BUF_SCALAR_FMTS)];
    chk_bid[0] = -1;
    for (size_t i = 1; i < nfmts; i++) {
        chk_bid[i] = _PyMethodJit_NewBlock(m, -1, 0);
        if (chk_bid[i] < 0) {
            return -1;
        }
    }

    for (size_t i = 0; i < nfmts; i++) {
        const BufScalarFmtDesc *d = &BUF_SCALAR_FMTS[i];
        int32_t miss_bid = (i + 1 < nfmts) ? chk_bid[i + 1] : fallback_bid;
        MJBlockEmit arm_be_storage;
        MJBlockEmit *abe;
        _PyJitRef cur_fmt, cur_addr, cur_val = val, cur_isz = itemsize_ref;
        if (i == 0) {
            abe = be;
            cur_fmt = fmt_val;
            cur_addr = addr;
        }
        else {
            _PyMethodJit_BeInit(&arm_be_storage, m, chk_bid[i], py_word, phase, NULL);
            abe = &arm_be_storage;
            cur_fmt = _PyMethodJit_BeLoadTpl(abe, (uint16_t)fmt_tpl, _PyJIT_REP_I64);
            cur_addr = _PyMethodJit_BeLoadTpl(abe, (uint16_t)addr_tpl, _PyJIT_REP_PTR);
            if (itemsize_tpl >= 0) {
                cur_isz = _PyMethodJit_BeLoadTpl(abe, (uint16_t)itemsize_tpl, _PyJIT_REP_I64);
            }
            if (val_tpl >= 0) {
                cur_val = _PyMethodJit_BeLoadTpl(abe, (uint16_t)val_tpl, _PyJIT_REP_WORD);
            }
        }

        int64_t tag = is_fmt_code ? (int64_t)d->fmt_code : (int64_t)(unsigned char)d->mv_ch;
        if (!is_fmt_code && d->mv_alt_ch != 0) {
            _PyJitRef eq0 = be_cmp_bool(
                abe, _PyJIT_OP_arith_Eq, cur_fmt,
                _PyMethodJit_BeConst(abe, _PyJIT_REP_I64, tag));
            _PyJitRef eq1 = be_cmp_bool(
                abe, _PyJIT_OP_arith_Eq, cur_fmt,
                _PyMethodJit_BeConst(abe, _PyJIT_REP_I64,
                                     (int64_t)(unsigned char)d->mv_alt_ch));
            _PyJitRef matched = _PyMethodJit_BeEmitBinop(
                abe, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, eq0, eq1);
            if (_PyMethodJit_BeEmitGuard(abe, matched, miss_bid) < 0) {
                return -1;
            }
        }
        else if (be_guard_cmp(abe, _PyJIT_OP_arith_Eq, cur_fmt,
                              _PyMethodJit_BeConst(abe, _PyJIT_REP_I64, tag),
                              miss_bid) < 0) {
            return -1;
        }

        if (!is_fmt_code && cur_isz != _PyJIT_NO_REF) {
            if (be_guard_cmp(abe, _PyJIT_OP_arith_Eq, cur_isz,
                             _PyMethodJit_BeConst(abe, _PyJIT_REP_I64, (int64_t)d->width),
                             fallback_bid) < 0) {
                return -1;
            }
        }

        if (!is_store) {
            _PyJitRef out_w = _PyJIT_NO_REF;
            switch (d->kind) {
                case BUF_SCALAR_F64: {
                    _PyJitRef fv = _PyMethodJit_BeLoadAtOff(abe, cur_addr, 0, _PyJIT_REP_F64);
                    out_w = be_emit_checked_op(abe, _PyJIT_OP_val_FloatWord,
                                               _PyJIT_REP_WORD, &fv, 1, fallback_bid);
                    break;
                }
                case BUF_SCALAR_I64: {
                    _PyJitRef qv = _PyMethodJit_BeLoadAtOff(abe, cur_addr, 0, _PyJIT_REP_I64);
                    if (be_guard_box_inline_i64(abe, qv, fallback_bid, &out_w) < 0) {
                        return -1;
                    }
                    break;
                }
                case BUF_SCALAR_I32: {
                    _PyJitRef raw = _PyMethodJit_BeLoadU32At(abe, cur_addr, 0);
                    _PyJitRef sv = be_sign_extend_u32_to_i64(abe, raw);
                    out_w = _PyMethodJit_BeEmitUnary(
                        abe, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD, sv);
                    break;
                }
                case BUF_SCALAR_U8: {
                    _PyJitRef bv = _PyMethodJit_BeLoadU8At(abe, cur_addr, 0);
                    out_w = _PyMethodJit_BeEmitUnary(
                        abe, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD, bv);
                    break;
                }
            }
            _PyMethodJit_BeStoreTpl(abe, (uint16_t)ok_pslot, out_w);
        }
        else {
            switch (d->kind) {
                case BUF_SCALAR_F64: {
                    _PyJitRef zero_f = _PyMethodJit_BeConst(
                        abe, _PyJIT_REP_WORD,
                        (int64_t)_PyValue_Word(PyValue_FromDouble(0.0)));
                    _PyJitRef is_num = _PyMethodJit_BeEmitBinop(
                        abe, _PyJIT_OP_val_FloatOperands, _PyJIT_REP_BOOL,
                        cur_val, zero_f);
                    if (_PyMethodJit_BeEmitGuard(abe, is_num, fallback_bid) < 0) {
                        return -1;
                    }
                    _PyJitRef fv = _PyMethodJit_BeEmitUnary(
                        abe, _PyJIT_OP_val_AsDouble, _PyJIT_REP_F64, cur_val);
                    be_emit_store_mem_width(abe, cur_addr, 0, fv, 8);
                    break;
                }
                case BUF_SCALAR_I64:
                case BUF_SCALAR_I32:
                case BUF_SCALAR_U8: {
                    if (be_guard_inline_int(abe, cur_val, fallback_bid) < 0) {
                        return -1;
                    }
                    _PyJitRef iv = _PyMethodJit_BeEmitUnary(
                        abe, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, cur_val);
                    if (d->kind == BUF_SCALAR_I32) {
                        _PyJitRef biased = be_arith_i64(
                            abe, _PyJIT_OP_arith_Add, iv,
                            _PyMethodJit_BeConst(abe, _PyJIT_REP_I64, (int64_t)1 << 31));
                        if (be_guard_cmp(abe, _PyJIT_OP_arith_LtU, biased,
                                         _PyMethodJit_BeConst(abe, _PyJIT_REP_I64, (int64_t)1 << 32),
                                         fallback_bid) < 0) {
                            return -1;
                        }
                    }
                    else if (d->kind == BUF_SCALAR_U8) {
                        if (be_guard_cmp(abe, _PyJIT_OP_arith_LtU, iv,
                                         _PyMethodJit_BeConst(abe, _PyJIT_REP_I64, 256),
                                         fallback_bid) < 0) {
                            return -1;
                        }
                    }
                    be_emit_store_mem_width(abe, cur_addr, 0, iv, d->width);
                    break;
                }
            }
        }
        be_block(abe)->term = MJ_TERM_JUMP;
        be_block(abe)->succ[0] = ok_bid;
    }
    return m->failed ? -1 : 0;
}

/* Emit memoryview header guards + 1D/2D address calculation into `be`.
 * When `is_2d && pre_k0 != _PyJIT_NO_REF`, uses pre-extracted `(pre_k0, pre_k1)`
 * directly (fused Build.Tuple(2) + SetItem) instead of unpacking `key_v`.
 * Returns 0 on success (populating *out_fmt_ch, *out_itemsize, *out_addr), -1 on OOM. */
static int
emit_memoryview_probe_addr(MJBlockEmit *be, _PyJitRef obj_v, _PyJitRef key_v,
                           int is_2d, int need_writable,
                           _PyJitRef pre_k0, _PyJitRef pre_k1,
                           int32_t fallback_bid,
                           _PyJitRef *out_fmt_ch, _PyJitRef *out_itemsize,
                           _PyJitRef *out_addr)
{
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, obj_v);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef mv = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, obj_v);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, mv, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyMemoryView_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef flags = _PyMethodJit_BeLoadFieldCached(
        be, mv, _PyJIT_FIELD_MemoryView_flags, _PyJIT_REP_I64, -1);
    _PyJitRef rel = be_arith_i64(
        be, _PyJIT_OP_arith_And, flags,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_Py_MEMORYVIEW_RELEASED));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, rel,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    if (need_writable) {
        _PyJitRef ro = _PyMethodJit_BeLoadFieldCached(
            be, mv, _PyJIT_FIELD_MemoryView_readonly, _PyJIT_REP_I64, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ro,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                         fallback_bid) < 0) {
            return -1;
        }
    }
    _PyJitRef ndim = _PyMethodJit_BeLoadFieldCached(
        be, mv, _PyJIT_FIELD_MemoryView_ndim, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ndim,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, is_2d ? 2 : 1),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef zptr = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0);
    _PyJitRef suboff = _PyMethodJit_BeLoadFieldCached(
        be, mv, _PyJIT_FIELD_MemoryView_suboffsets, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, suboff, zptr, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef fmt = _PyMethodJit_BeLoadFieldCached(
        be, mv, _PyJIT_FIELD_MemoryView_format, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, fmt, zptr, fallback_bid) < 0) {
        return -1;
    }
    /* Guard c0 != '\0' BEFORE reading fmt[1] so empty format "" cannot OOB read. */
    _PyJitRef c0 = _PyMethodJit_BeLoadU8At(be, fmt, 0);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, c0,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef c1 = _PyMethodJit_BeLoadU8At(be, fmt, 1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, c1,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef itemsize = _PyMethodJit_BeLoadFieldCached(
        be, mv, _PyJIT_FIELD_MemoryView_itemsize, _PyJIT_REP_I64, -1);
    _PyJitRef shape = _PyMethodJit_BeLoadFieldCached(
        be, mv, _PyJIT_FIELD_MemoryView_shape, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, shape, zptr, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef strides = _PyMethodJit_BeLoadFieldCached(
        be, mv, _PyJIT_FIELD_MemoryView_strides, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, strides, zptr, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef buf = _PyMethodJit_BeLoadFieldCached(
        be, mv, _PyJIT_FIELD_MemoryView_buf, _PyJIT_REP_PTR, -1);

    if (!is_2d) {
        if (be_guard_inline_int(be, key_v, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef i0 = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, key_v);
        _PyJitRef sh0 = _PyMethodJit_BeLoadAtOff(be, shape, 0, _PyJIT_REP_I64);
        if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, i0, sh0, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef s0 = _PyMethodJit_BeLoadAtOff(be, strides, 0, _PyJIT_REP_I64);
        *out_addr = be_emit_buf_addr_1d(be, buf, i0, s0);
    }
    else {
        _PyJitRef k0 = pre_k0;
        _PyJitRef k1 = pre_k1;
        if (k0 == _PyJIT_NO_REF) {
            _PyJitRef k_is_obj = _PyMethodJit_BeEmitUnary(
                be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, key_v);
            if (_PyMethodJit_BeEmitGuard(be, k_is_obj, fallback_bid) < 0) {
                return -1;
            }
            _PyJitRef ktup = _PyMethodJit_BeEmitUnary(
                be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, key_v);
            _PyJitRef ktp = _PyMethodJit_BeLoadFieldCached(
                be, ktup, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
            if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ktp,
                             _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                                  (int64_t)(uintptr_t)&PyTuple_Type),
                             fallback_bid) < 0) {
                return -1;
            }
            _PyJitRef ksz = _PyMethodJit_BeLoadFieldCached(
                be, ktup, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_I64, -1);
            if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ksz,
                             _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 2),
                             fallback_bid) < 0) {
                return -1;
            }
            k0 = _PyMethodJit_BeLoadFieldCached(
                be, ktup, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, 0);
            k1 = _PyMethodJit_BeLoadFieldCached(
                be, ktup, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, 1);
        }
        if (be_guard_both_inline_int(be, k0, k1, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef i0 = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, k0);
        _PyJitRef i1 = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, k1);
        _PyJitRef sh0 = _PyMethodJit_BeLoadAtOff(be, shape, 0, _PyJIT_REP_I64);
        if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, i0, sh0, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef sh1 = _PyMethodJit_BeLoadAtOff(
            be, shape, (int64_t)sizeof(Py_ssize_t), _PyJIT_REP_I64);
        if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, i1, sh1, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef s0 = _PyMethodJit_BeLoadAtOff(be, strides, 0, _PyJIT_REP_I64);
        _PyJitRef s1 = _PyMethodJit_BeLoadAtOff(
            be, strides, (int64_t)sizeof(Py_ssize_t), _PyJIT_REP_I64);
        *out_addr = be_emit_buf_addr_2d(be, buf, i0, s0, i1, s1);
    }
    *out_fmt_ch = c0;
    *out_itemsize = itemsize;
    return 0;
}
#endif  /* !Py_GIL_DISABLED */

/* Inline 1D/2D scalar GetItem for exact Python scalar-returning buffer types:
 * bytearray, bytes, memoryview (1D & 2D), and explicitly opted-in 1D exporters
 * (e.g. array.array via _PyType_EnableDirectBufferLoad). */
static int
try_inline_buffer_getitem(const MJInlineSite *site, uint16_t *next_slot,
                          MJBlockEmit *be, const _PyJitRef *args,
                          const _PyFbHeader *fh,
                          int32_t ok_bid, int16_t ok_pslot, int32_t err_bid)
{
    MJMethod *m = site->m;
    if (m->tier == MJ_TIER_BASELINE || fh == NULL || fh->kind != FB_BINARY ||
        ok_pslot < 0 || be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 24)
    {
        return 0;
    }
    const _PyFbBinary *fb = (const _PyFbBinary *)fh;
    if (fb->lhs_version == 0 || fb->rhs_version == 0) {
        return 0;
    }
    PyTypeObject *lhs_tp = _PyType_LookupByVersion(fb->lhs_version);
    PyTypeObject *rhs_tp = _PyType_LookupByVersion(fb->rhs_version);
    if (lhs_tp == NULL || lhs_tp->tp_version_tag != fb->lhs_version ||
        rhs_tp == NULL || rhs_tp->tp_version_tag != fb->rhs_version)
    {
        return 0;
    }
    int is_bytes = (lhs_tp == &PyBytes_Type && rhs_tp == &PyLong_Type);
#ifndef Py_GIL_DISABLED
    int is_ba = (lhs_tp == &PyByteArray_Type && rhs_tp == &PyLong_Type);
    int is_mv1 = (lhs_tp == &PyMemoryView_Type && rhs_tp == &PyLong_Type);
    int is_mv2 = (lhs_tp == &PyMemoryView_Type && rhs_tp == &PyTuple_Type);
#else
    int is_ba = 0, is_mv1 = 0, is_mv2 = 0;
#endif
    int is_ext_load = (!is_bytes && !is_ba && !is_mv1 && !is_mv2 &&
                       rhs_tp == &PyLong_Type &&
                       _PyType_IsNativeBufferLoadEligible(lhs_tp));
    if (!is_bytes && !is_ba && !is_mv1 && !is_mv2 && !is_ext_load) {
        return 0;
    }
    int obj_slot = site_find_src_slot(site, 0);
    int key_slot = site_find_src_slot(site, 1);
    if (obj_slot < 0 || key_slot < 0) {
        return 0;
    }

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJFramePhase phase = be->frame_phase;
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_Subscript;
    fb_blk->u.cases.call_nargs = 2;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_Subscript);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, obj_slot);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, key_slot);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    fb_blk->u.cases.payload_slot[0] = ok_pslot;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

    if (is_bytes || is_ba) {
        _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[0]);
        if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef obj = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
        _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
            be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)lhs_tp),
                         fallback_bid) < 0) {
            return -1;
        }
        if (be_guard_inline_int(be, args[1], fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef idx = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, args[1]);
        _PyJitRef sz = _PyMethodJit_BeLoadFieldCached(
            be, obj,
            is_bytes ? _PyJIT_FIELD_Bytes_size : _PyJIT_FIELD_ByteArray_size,
            _PyJIT_REP_I64, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, idx, sz, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef bval;
        if (is_bytes) {
            bval = _PyMethodJit_BeLoadFieldIndexed(
                be, obj, idx, _PyJIT_FIELD_Bytes_sval, _PyJIT_REP_I64);
        }
        else {
            _PyJitRef start = _PyMethodJit_BeLoadFieldCached(
                be, obj, _PyJIT_FIELD_ByteArray_start, _PyJIT_REP_PTR, -1);
            _PyJitRef p = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, start, idx);
            bval = _PyMethodJit_BeLoadU8At(be, p, 0);
        }
        _PyJitRef res = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD, bval);
        _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, res);
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = ok_bid;
        return m->failed ? -1 : 1;
    }

#ifndef Py_GIL_DISABLED
    if (is_mv1 || is_mv2) {
        _PyJitRef fmt_ch = _PyJIT_NO_REF;
        _PyJitRef itemsize = _PyJIT_NO_REF;
        _PyJitRef addr = _PyJIT_NO_REF;
        if (emit_memoryview_probe_addr(be, args[0], args[1], is_mv2, 0,
                                       _PyJIT_NO_REF, _PyJIT_NO_REF,
                                       fallback_bid, &fmt_ch, &itemsize,
                                       &addr) < 0) {
            return -1;
        }
        if (emit_buf_scalar_access_by_fmt(m, site->py_word, phase, next_slot, be,
                                          0, 0, fmt_ch, itemsize, addr,
                                          _PyJIT_NO_REF, ok_bid, ok_pslot,
                                          fallback_bid) < 0) {
            return -1;
        }
        return m->failed ? -1 : 1;
    }
#endif

    /* Opted-in 1D C buffer exporter (e.g. array.array) via .rop extern obj.BufferGet1D. */
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[0]);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)lhs_tp),
                     fallback_bid) < 0) {
        return -1;
    }
    if (be_guard_inline_int(be, args[1], fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cargs[2] = {args[0], args[1]};
    _PyJitRef rv = _PyMethodJit_BeEmitOp(
        be, _PyJIT_OP_obj_BufferGet1D, _PyJIT_REP_WORD, 0, 0, cargs, 2);
    _PyJitRef ni = _PyMethodJit_BeConst(
        be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_NotImplemented));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, rv, ni, fallback_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, rv);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

/* Inline 1D/2D scalar SetItem for bytearray, memoryview, and explicitly
 * opted-in native C Buffer Protocol exporters (array.array, numpy.ndarray, etc.). */
static int
try_inline_buffer_setitem(const MJInlineSite *site, uint16_t *next_slot,
                          MJBlockEmit *be, const _PyJitRef *args,
                          const _PyFbHeader *fh,
                          int32_t ok_bid, int32_t err_bid)
{
    MJMethod *m = site->m;
    if (m->tier == MJ_TIER_BASELINE || fh == NULL || fh->kind != FB_BINARY ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 24)
    {
        return 0;
    }
    const _PyFbBinary *fb = (const _PyFbBinary *)fh;
    if (fb->lhs_version == 0 || fb->rhs_version == 0) {
        return 0;
    }
    PyTypeObject *lhs_tp = _PyType_LookupByVersion(fb->lhs_version);
    PyTypeObject *rhs_tp = _PyType_LookupByVersion(fb->rhs_version);
    if (lhs_tp == NULL || lhs_tp->tp_version_tag != fb->lhs_version ||
        rhs_tp == NULL || rhs_tp->tp_version_tag != fb->rhs_version)
    {
        return 0;
    }
    if (rhs_tp != &PyLong_Type && rhs_tp != &PyTuple_Type) {
        return 0;
    }
#ifndef Py_GIL_DISABLED
    int is_ba = (lhs_tp == &PyByteArray_Type && rhs_tp == &PyLong_Type);
    int is_mv1 = (lhs_tp == &PyMemoryView_Type && rhs_tp == &PyLong_Type);
    int is_mv2 = (lhs_tp == &PyMemoryView_Type && rhs_tp == &PyTuple_Type);
#else
    int is_ba = 0, is_mv1 = 0, is_mv2 = 0;
#endif
    int is_ext = (!is_ba && !is_mv1 && !is_mv2 &&
                  lhs_tp != &PyByteArray_Type &&
                  lhs_tp != &PyMemoryView_Type &&
                  _PyType_IsNativeBufferStoreEligible(lhs_tp));
    if (!is_ba && !is_mv1 && !is_mv2 && !is_ext) {
        return 0;
    }
    int obj_slot = site_find_src_slot(site, 0);
    int key_slot = site_find_src_slot(site, 1);
    int val_slot = site_find_src_slot(site, 2);
    if (obj_slot < 0 || key_slot < 0 || val_slot < 0) {
        return 0;
    }

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJFramePhase phase = be->frame_phase;
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_ValueSetItem;
    fb_blk->u.cases.call_nargs = 3;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_ValueSetItem);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, obj_slot);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, key_slot);
    fb_blk->u.cases.call_args[2] = site_load_slot(site, &fbe, val_slot);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    fb_blk->u.cases.payload_slot[0] = -1;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

#ifndef Py_GIL_DISABLED
    if (is_ba) {
        _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[0]);
        if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef obj = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
        _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
            be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyByteArray_Type),
                         fallback_bid) < 0) {
            return -1;
        }
        if (be_guard_both_inline_int(be, args[1], args[2], fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef iv = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, args[2]);
        if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, iv,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 256),
                         fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef idx = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, args[1]);
        _PyJitRef sz = _PyMethodJit_BeLoadFieldCached(
            be, obj, _PyJIT_FIELD_ByteArray_size, _PyJIT_REP_I64, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, idx, sz, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef start = _PyMethodJit_BeLoadFieldCached(
            be, obj, _PyJIT_FIELD_ByteArray_start, _PyJIT_REP_PTR, -1);
        _PyJitRef p = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, start, idx);
        be_emit_store_mem_width(be, p, 0, iv, 1);
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = ok_bid;
        return m->failed ? -1 : 1;
    }

    if (is_mv1 || is_mv2) {
        _PyJitRef fmt_ch = _PyJIT_NO_REF;
        _PyJitRef itemsize = _PyJIT_NO_REF;
        _PyJitRef addr = _PyJIT_NO_REF;
        if (emit_memoryview_probe_addr(be, args[0], args[1], is_mv2, 1,
                                       _PyJIT_NO_REF, _PyJIT_NO_REF,
                                       fallback_bid, &fmt_ch, &itemsize,
                                       &addr) < 0) {
            return -1;
        }
        if (emit_buf_scalar_access_by_fmt(m, site->py_word, phase, next_slot, be,
                                          1, 0, fmt_ch, itemsize, addr, args[2],
                                          ok_bid, -1, fallback_bid) < 0) {
            return -1;
        }
        return m->failed ? -1 : 1;
    }
#endif

    /* Opted-in external C Buffer Protocol exporter via .rop externs obj.BufferSet{1D,2D}. */
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[0]);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)lhs_tp),
                     fallback_bid) < 0) {
        return -1;
    }

    MJBlock *b = be_block(be);
    if (rhs_tp == &PyLong_Type) {
        if (be_guard_inline_int(be, args[1], fallback_bid) < 0) {
            return -1;
        }
        b->term = MJ_TERM_CASES;
        b->u.cases.call_op = _PyJIT_OP_obj_BufferSet1D;
        b->u.cases.call_nargs = 3;
        b->u.cases.ncases = 2;
        b->u.cases.drain_after = 0;
        b->u.cases.call_out_slot = _PyJIT_NO_REF;
        b->u.cases.call_args[0] = args[0];
        b->u.cases.call_args[1] = args[1];
        b->u.cases.call_args[2] = args[2];
    }
    else {
        _PyJitRef k_is_obj = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[1]);
        if (_PyMethodJit_BeEmitGuard(be, k_is_obj, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef ktup = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[1]);
        _PyJitRef ktp = _PyMethodJit_BeLoadFieldCached(
            be, ktup, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ktp,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyTuple_Type),
                         fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef ksz = _PyMethodJit_BeLoadFieldCached(
            be, ktup, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_I64, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ksz,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 2),
                         fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef k0 = _PyMethodJit_BeLoadFieldCached(
            be, ktup, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, 0);
        _PyJitRef k1 = _PyMethodJit_BeLoadFieldCached(
            be, ktup, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, 1);
        if (be_guard_both_inline_int(be, k0, k1, fallback_bid) < 0) {
            return -1;
        }
        b->term = MJ_TERM_CASES;
        b->u.cases.call_op = _PyJIT_OP_obj_BufferSet2D;
        b->u.cases.call_nargs = 4;
        b->u.cases.ncases = 2;
        b->u.cases.drain_after = 0;
        b->u.cases.call_out_slot = _PyJIT_NO_REF;
        b->u.cases.call_args[0] = args[0];
        b->u.cases.call_args[1] = k0;
        b->u.cases.call_args[2] = k1;
        b->u.cases.call_args[3] = args[2];
    }
    b->succ[0] = ok_bid;
    b->succ[1] = fallback_bid;
    b->u.cases.payload_slot[0] = -1;
    b->u.cases.payload_slot[1] = -1;
    b->u.cases.second_slot[0] = -1;
    b->u.cases.second_slot[1] = -1;
    return m->failed ? -1 : 1;
}

/* Helper: retire spent non-local operands of a fused Build.Tuple(2) + SetItem.
 * When `close_values == 0`, callers have already guarded every retired slot to
 * hold NULL (0) or a non-object inline scalar, so no own.Close is emitted. */
static void
be_emit_retire_fused_set2d(MJBlockEmit *be, int nfixed,
                           int dst_slot, int src0, int src1,
                           int obj_slot, int obj_is_local,
                           int val_slot, int val_is_local,
                           int close_values)
{
    _PyJitRef zword = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
    if (close_values) {
        _PyJitRef old_dst = _PyMethodJit_BeLoadHome(be, dst_slot);
        _PyMethodJit_BeStoreHome(be, dst_slot, zword);
        _PyMethodJit_BeClose(be, old_dst);
        if (src0 >= nfixed && src0 != dst_slot) {
            _PyJitRef v0 = _PyMethodJit_BeLoadHome(be, src0);
            _PyMethodJit_BeStoreHome(be, src0, zword);
            _PyMethodJit_BeClose(be, v0);
        }
        if (src1 >= nfixed && src1 != dst_slot) {
            _PyJitRef v1 = _PyMethodJit_BeLoadHome(be, src1);
            _PyMethodJit_BeStoreHome(be, src1, zword);
            _PyMethodJit_BeClose(be, v1);
        }
        if (!obj_is_local) {
            _PyJitRef ov = _PyMethodJit_BeLoadHome(be, obj_slot);
            _PyMethodJit_BeStoreHome(be, obj_slot, zword);
            _PyMethodJit_BeClose(be, ov);
        }
        if (!val_is_local) {
            _PyJitRef vv = _PyMethodJit_BeLoadHome(be, val_slot);
            _PyMethodJit_BeStoreHome(be, val_slot, zword);
            _PyMethodJit_BeClose(be, vv);
        }
    }
    else {
        _PyMethodJit_BeStoreHome(be, dst_slot, zword);
        if (src0 >= nfixed && src0 != dst_slot) {
            _PyMethodJit_BeStoreHome(be, src0, zword);
        }
        if (src1 >= nfixed && src1 != dst_slot) {
            _PyMethodJit_BeStoreHome(be, src1, zword);
        }
        if (!obj_is_local) {
            _PyMethodJit_BeStoreHome(be, obj_slot, zword);
        }
        if (!val_is_local) {
            _PyMethodJit_BeStoreHome(be, val_slot, zword);
        }
    }
}

static PyTypeObject *
resolve_fused_set2d_lhs_type(const MJMethod *m, uint32_t sw)
{
    uint32_t fb_idx = IR_D(m->words[sw]);
    const _PyFbBinary *fb = (const _PyFbBinary *)_PyIR_FbEntry(m->words, fb_idx);
    PyTypeObject *ltp = _PyType_LookupByVersion(fb->lhs_version);
    if (ltp == NULL || ltp->tp_version_tag != fb->lhs_version) {
        return NULL;
    }
    return ltp;
}

int
_PyMethodSpecial_ExpandFusedBufferSet2D(MJMethod *m, uint32_t build_w)
{
    uint32_t sw = m->winfo[build_w].buf_set2d_w;
    assert(sw != UINT32_MAX);
    int32_t entry_bid = m->winfo[build_w].entry_block;
    int32_t bail_bid = _PyMethodJit_GetInterpretBlock(m, build_w);
    if (bail_bid < 0) {
        return -1;
    }
    PyTypeObject *lhs_tp = resolve_fused_set2d_lhs_type(m, sw);
    if (lhs_tp == NULL) {
        MJBlockEmit bbe;
        _PyMethodJit_BeInit(&bbe, m, entry_bid, build_w, MJ_FRAME_LIVE, NULL);
        be_block(&bbe)->term = MJ_TERM_JUMP;
        be_block(&bbe)->succ[0] = bail_bid;
        return 0;
    }

    int first = 0, is_src = 0;
    (void)_PyIR_SpanBounds(&m->words[build_w], ROP_HANDLER_Build_Tuple,
                           0, &first, &is_src);
    int src0 = _PyIR_SpanElement(&m->words[build_w], ROP_HANDLER_Build_Tuple,
                                 first + 0);
    int src1 = _PyIR_SpanElement(&m->words[build_w], ROP_HANDLER_Build_Tuple,
                                 first + 1);
    int dst_slot = (int)IR_A(m->words[build_w]);
    _PyIRWord sword = m->words[sw];
    int obj_slot = (int)IR_A(sword);
    int val_slot = (int)IR_C(sword);
    int obj_is_local = (sword & IR_F_LOCAL_A) != 0;
    int val_is_local = (sword & IR_F_LOCAL_C) != 0;
    int nfixed = _PyCode_IRFixed(m->code);

    uint32_t next_w = sw + (uint32_t)_PyIR_WordLength(sword);
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, next_w);
    if (next_bid < 0) {
        return -1;
    }

    int32_t retire_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (retire_bid < 0) {
        return -1;
    }

#ifndef Py_GIL_DISABLED
    if (lhs_tp == &PyMemoryView_Type) {
        MJBlockEmit be;
        _PyMethodJit_BeInit(&be, m, entry_bid, build_w, MJ_FRAME_LIVE, NULL);
        _PyJitRef obj_v = _PyMethodJit_BeLoadHome(&be, obj_slot);
        _PyJitRef k0 = _PyMethodJit_BeLoadHome(&be, src0);
        _PyJitRef k1 = _PyMethodJit_BeLoadHome(&be, src1);
        _PyJitRef fmt_ch = _PyJIT_NO_REF;
        _PyJitRef itemsize = _PyJIT_NO_REF;
        _PyJitRef addr = _PyJIT_NO_REF;
        if (emit_memoryview_probe_addr(&be, obj_v, _PyJIT_NO_REF, 1, 1,
                                       k0, k1, bail_bid, &fmt_ch, &itemsize,
                                       &addr) < 0) {
            return -1;
        }
        _PyJitRef val_v = _PyMethodJit_BeLoadHome(&be, val_slot);
        uint16_t mv_slot = 0;
        if (emit_buf_scalar_access_by_fmt(m, sw, MJ_FRAME_LIVE, &mv_slot,
                                          &be, 1, 0, fmt_ch, itemsize, addr,
                                          val_v, retire_bid, -1, bail_bid) < 0) {
            return -1;
        }
        MJBlockEmit rbe;
        _PyMethodJit_BeInit(&rbe, m, retire_bid, sw, MJ_FRAME_LIVE, NULL);
        be_emit_retire_fused_set2d(&rbe, nfixed, dst_slot, src0, src1,
                                   obj_slot, obj_is_local, val_slot, val_is_local, 1);
        be_block(&rbe)->term = MJ_TERM_JUMP;
        be_block(&rbe)->succ[0] = next_bid;
        return m->failed ? -1 : 0;
    }
#endif

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, build_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef obj_v = _PyMethodJit_BeLoadHome(&be, obj_slot);
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, obj_v);
    if (_PyMethodJit_BeEmitGuard(&be, is_obj, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, obj_v);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)lhs_tp),
                     bail_bid) < 0) {
        return -1;
    }
    _PyJitRef k0 = _PyMethodJit_BeLoadHome(&be, src0);
    _PyJitRef k1 = _PyMethodJit_BeLoadHome(&be, src1);
    if (be_guard_both_inline_int(&be, k0, k1, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef val_v = _PyMethodJit_BeLoadHome(&be, val_slot);
    MJBlock *b = be_block(&be);
    b->term = MJ_TERM_CASES;
    b->u.cases.call_op = _PyJIT_OP_obj_BufferSet2D;
    b->u.cases.call_nargs = 4;
    b->u.cases.ncases = 2;
    b->u.cases.drain_after = 0;
    b->u.cases.call_out_slot = _PyJIT_NO_REF;
    b->u.cases.call_args[0] = obj_v;
    b->u.cases.call_args[1] = k0;
    b->u.cases.call_args[2] = k1;
    b->u.cases.call_args[3] = val_v;
    b->succ[0] = retire_bid;
    b->succ[1] = bail_bid;
    b->u.cases.payload_slot[0] = -1;
    b->u.cases.payload_slot[1] = -1;
    b->u.cases.second_slot[0] = -1;
    b->u.cases.second_slot[1] = -1;

    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, m, retire_bid, sw, MJ_FRAME_LIVE, NULL);
    be_emit_retire_fused_set2d(&rbe, nfixed, dst_slot, src0, src1,
                               obj_slot, obj_is_local, val_slot, val_is_local, 1);
    be_block(&rbe)->term = MJ_TERM_JUMP;
    be_block(&rbe)->succ[0] = next_bid;
    return m->failed ? -1 : 0;
}

#ifndef Py_GIL_DISABLED
static inline int
is_lease_exit_term(MJTermKind term)
{
    return term == MJ_TERM_EXIT_INTERPRET ||
           term == MJ_TERM_EXIT_MISS ||
           term == MJ_TERM_EXIT_RAISE ||
           term == MJ_TERM_EXIT_REDIRECT;
}

static inline int
lease_term_nsucc(const MJBlock *b)
{
    switch (b->term) {
        case MJ_TERM_JUMP:
        case MJ_TERM_TAKE_ARGS:
        case MJ_TERM_SPEND_ARGS:
            return 1;
        case MJ_TERM_BRANCH:
        case MJ_TERM_ALLOC_INIT:
            return 2;
        case MJ_TERM_CASES:
            return (int)b->u.cases.ncases;
        default:
            return 0;
    }
}

/* Guard that home[slot] is NULL (0) or a non-object inline scalar (int/float),
 * so overwriting or closing it while _PyRop_ActiveBufferLease is held cannot
 * drop a heap refcount or run __del__/weakref callbacks. */
static int
be_guard_slot_no_object_close(MJBlockEmit *be, int slot, int32_t bail_bid)
{
    _PyJitRef v = _PyMethodJit_BeLoadHome(be, slot);
    _PyJitRef is_zero = be_cmp_bool(
        be, _PyJIT_OP_arith_Eq, v,
        _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, v);
    _PyJitRef not_obj = be_cmp_bool(
        be, _PyJIT_OP_arith_Eq, is_obj,
        _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0));
    _PyJitRef safe = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, is_zero, not_obj);
    return _PyMethodJit_BeEmitGuard(be, safe, bail_bid);
}

static int32_t
emit_lease_release_block(MJMethod *m, int32_t target_bid, uint8_t is_cold)
{
    int32_t rbid = _PyMethodJit_NewBlock(m, -1, is_cold);
    if (rbid < 0) {
        return -1;
    }
    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, m, rbid, -1, MJ_FRAME_LIVE, NULL);
    (void)_PyMethodJit_BeEmitOp(
        &rbe, _PyJIT_OP_obj_BufferLeaseRelease, _PyJIT_REP_NONE, 0, 0, NULL, 0);
    be_block(&rbe)->term = MJ_TERM_JUMP;
    be_block(&rbe)->succ[0] = target_bid;
    return rbid;
}

typedef struct {
    int32_t orig[64];
    int32_t tramp[64];
    int count;
} MJLeaseTrampCache;

static int32_t
get_lease_release_tramp(MJMethod *m, MJLeaseTrampCache *cache, int32_t orig_tgt)
{
    for (int i = 0; i < cache->count; i++) {
        if (cache->orig[i] == orig_tgt) {
            return cache->tramp[i];
        }
    }
    int32_t tbid = emit_lease_release_block(m, orig_tgt, 1);
    if (tbid < 0) {
        return -1;
    }
    if (cache->count < 64) {
        cache->orig[cache->count] = orig_tgt;
        cache->tramp[cache->count] = tbid;
        cache->count++;
    }
    return tbid;
}

static int
emit_leased_store2d(MJMethod *m, uint32_t u, uint32_t sw, int32_t ubid,
                    int obj_slot, int nfixed, int32_t next_bid)
{
    _PyIRWord sword = m->words[sw];
    int32_t bail_bid = _PyMethodJit_GetInterpretBlock(m, u);
    int32_t retire_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (bail_bid < 0 || retire_bid < 0) {
        return -1;
    }
    int first = 0, is_src = 0;
    (void)_PyIR_SpanBounds(&m->words[u], ROP_HANDLER_Build_Tuple,
                           0, &first, &is_src);
    int src0 = _PyIR_SpanElement(&m->words[u], ROP_HANDLER_Build_Tuple,
                                 first + 0);
    int src1 = _PyIR_SpanElement(&m->words[u], ROP_HANDLER_Build_Tuple,
                                 first + 1);
    int dst_slot = (int)IR_A(m->words[u]);
    int val_slot = (int)IR_C(sword);
    int val_is_local = (sword & IR_F_LOCAL_C) != 0;

    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, ubid, u, MJ_FRAME_LIVE, NULL);
    /* Guard retired slots hold NULL or inline scalar BEFORE writing to the
     * buffer so retiring them requires zero own.Close inside the lease. */
    if (be_guard_slot_no_object_close(&sbe, dst_slot, bail_bid) < 0) {
        return -1;
    }
    if (!val_is_local &&
        be_guard_slot_no_object_close(&sbe, val_slot, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef k0 = _PyMethodJit_BeLoadHome(&sbe, src0);
    _PyJitRef k1 = _PyMethodJit_BeLoadHome(&sbe, src1);
    if (be_guard_both_inline_int(&sbe, k0, k1, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef i0 = _PyMethodJit_BeEmitUnary(
        &sbe, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, k0);
    _PyJitRef i1 = _PyMethodJit_BeEmitUnary(
        &sbe, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, k1);
    _PyJitRef lptr = _PyMethodJit_BeConst(
        &sbe, _PyJIT_REP_PTR,
        (int64_t)(uintptr_t)&_PyRop_ActiveBufferLease);
    _PyJitRef sh0 = _PyMethodJit_BeLoadFieldCached(
        &sbe, lptr, _PyJIT_FIELD_BufferLeaseView_shape0, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&sbe, _PyJIT_OP_arith_LtU, i0, sh0, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef sh1 = _PyMethodJit_BeLoadFieldCached(
        &sbe, lptr, _PyJIT_FIELD_BufferLeaseView_shape1, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&sbe, _PyJIT_OP_arith_LtU, i1, sh1, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef buf = _PyMethodJit_BeLoadFieldCached(
        &sbe, lptr, _PyJIT_FIELD_BufferLeaseView_buf, _PyJIT_REP_PTR, -1);
    _PyJitRef st0 = _PyMethodJit_BeLoadFieldCached(
        &sbe, lptr, _PyJIT_FIELD_BufferLeaseView_stride0, _PyJIT_REP_I64, -1);
    _PyJitRef st1 = _PyMethodJit_BeLoadFieldCached(
        &sbe, lptr, _PyJIT_FIELD_BufferLeaseView_stride1, _PyJIT_REP_I64, -1);
    _PyJitRef addr = be_emit_buf_addr_2d(&sbe, buf, i0, st0, i1, st1);
    _PyJitRef fmt = _PyMethodJit_BeLoadFieldCached(
        &sbe, lptr, _PyJIT_FIELD_BufferLeaseView_fmt_code, _PyJIT_REP_I64, -1);
    _PyJitRef val_v = _PyMethodJit_BeLoadHome(&sbe, val_slot);
    uint16_t store_slot = 0;
    if (emit_buf_scalar_access_by_fmt(m, sw, MJ_FRAME_LIVE, &store_slot,
                                      &sbe, 1, 1, fmt, _PyJIT_NO_REF, addr,
                                      val_v, retire_bid, -1, bail_bid) < 0) {
        return -1;
    }

    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, m, retire_bid, sw, MJ_FRAME_LIVE, NULL);
    be_emit_retire_fused_set2d(&rbe, nfixed, dst_slot, src0, src1,
                               obj_slot, 1, val_slot, val_is_local, 0);
    be_block(&rbe)->term = MJ_TERM_JUMP;
    be_block(&rbe)->succ[0] = next_bid;
    return m->failed ? -1 : 0;
}

static int
patch_lease_window_exits(MJMethod *m, uint32_t win_b0, uint32_t win_b1,
                         int32_t release_bid)
{
    uint32_t nwin = win_b1 - win_b0;
    uint8_t *is_stub = _PyJitZone_Alloc(&m->zone, nwin ? nwin : 1);
    if (is_stub == NULL) {
        m->failed = 1;
        return -1;
    }
    for (uint32_t bi = win_b0; bi < win_b1; bi++) {
        const MJBlock *b = &m->blocks[bi];
        is_stub[bi - win_b0] = (b->ir->nins == 0 && b->nguards == 0 &&
                                is_lease_exit_term(b->term)) ? 1 : 0;
    }

    MJLeaseTrampCache cache = { .count = 0 };
    for (uint32_t bi = win_b0; bi < win_b1; bi++) {
        if (is_stub[bi - win_b0]) {
            continue;
        }
        for (uint16_t g = 0; g < m->blocks[bi].nguards; g++) {
            int32_t tgt = m->blocks[bi].guard_targets[g];
            int exits = (tgt != release_bid) &&
                        (tgt < (int32_t)win_b0 || tgt >= (int32_t)win_b1 ||
                         is_stub[(uint32_t)tgt - win_b0]);
            if (exits) {
                int32_t tbid = get_lease_release_tramp(m, &cache, tgt);
                if (tbid < 0) {
                    return -1;
                }
                m->blocks[bi].guard_targets[g] = tbid;
            }
        }
        if (is_lease_exit_term(m->blocks[bi].term)) {
            int32_t ebid = _PyMethodJit_NewBlock(m, -1, 1);
            if (ebid < 0) {
                return -1;
            }
            m->blocks[ebid].term = m->blocks[bi].term;
            m->blocks[ebid].u = m->blocks[bi].u;
            int32_t tbid = get_lease_release_tramp(m, &cache, ebid);
            if (tbid < 0) {
                return -1;
            }
            m->blocks[bi].term = MJ_TERM_JUMP;
            m->blocks[bi].succ[0] = tbid;
            continue;
        }
        int nsucc = lease_term_nsucc(&m->blocks[bi]);
        for (int s = 0; s < nsucc; s++) {
            int32_t tgt = m->blocks[bi].succ[s];
            int exits = (tgt != release_bid) &&
                        (tgt < (int32_t)win_b0 || tgt >= (int32_t)win_b1 ||
                         is_stub[(uint32_t)tgt - win_b0]);
            if (exits) {
                int32_t tbid = get_lease_release_tramp(m, &cache, tgt);
                if (tbid < 0) {
                    return -1;
                }
                m->blocks[bi].succ[s] = tbid;
            }
        }
    }
    return m->failed ? -1 : 0;
}

int
_PyMethodSpecial_ExpandBufferLeaseWindow(MJMethod *m, uint32_t start_w)
{
    uint32_t end_w = m->winfo[start_w].buf_lease_end_w;
    uint32_t sw0 = m->winfo[start_w].buf_set2d_w;
    assert(end_w != UINT32_MAX && sw0 != UINT32_MAX);
    int32_t entry_bid = m->winfo[start_w].entry_block;
    int32_t acq_fail_bid = _PyMethodJit_GetInterpretBlock(m, start_w);
    if (acq_fail_bid < 0) {
        return -1;
    }
    PyTypeObject *lhs_tp = resolve_fused_set2d_lhs_type(m, sw0);
    if (lhs_tp == NULL) {
        MJBlockEmit bbe;
        _PyMethodJit_BeInit(&bbe, m, entry_bid, start_w, MJ_FRAME_LIVE, NULL);
        be_block(&bbe)->term = MJ_TERM_JUMP;
        be_block(&bbe)->succ[0] = acq_fail_bid;
        return 0;
    }

    int obj_slot = (int)IR_A(m->words[sw0]);
    uint32_t after_w = end_w + (uint32_t)_PyIR_WordLength(m->words[end_w]);
    int32_t after_bid = _PyMethodJit_TargetWordBlock(m, after_w);
    int32_t release_bid = emit_lease_release_block(m, after_bid, 0);
    if (after_bid < 0 || release_bid < 0) {
        return -1;
    }

    /* Lease-active region starts at win_b0. Pre-allocate interior entry blocks
     * so intervening template words resolve TargetWordBlock cleanly. */
    uint32_t win_b0 = m->nblocks;
    int32_t first_store_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (first_store_bid < 0) {
        return -1;
    }
    for (uint32_t u = sw0 + (uint32_t)_PyIR_WordLength(m->words[sw0]); u <= end_w; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(m->words[u]);
        if (ulen == 0) {
            ulen = 1;
        }
        if (!m->winfo[u].buf_set2d_consumed) {
            int32_t ubid = _PyMethodJit_NewBlock(m, -1, 0);
            if (ubid < 0) {
                return -1;
            }
            m->winfo[u].entry_block = ubid;
        }
        u += ulen;
    }

    /* Acquire Py_buffer lease BEFORE win_b0 (failures jump straight to
     * acq_fail_bid without calling release). */
    {
        MJBlockEmit abe;
        _PyMethodJit_BeInit(&abe, m, entry_bid, start_w, MJ_FRAME_LIVE, NULL);
        _PyJitRef obj_v = _PyMethodJit_BeLoadHome(&abe, obj_slot);
        _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
            &abe, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, obj_v);
        if (_PyMethodJit_BeEmitGuard(&abe, is_obj, acq_fail_bid) < 0) {
            return -1;
        }
        _PyJitRef obj = _PyMethodJit_BeEmitUnary(
            &abe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, obj_v);
        _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
            &abe, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(&abe, _PyJIT_OP_arith_Eq, tp,
                         _PyMethodJit_BeConst(&abe, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)lhs_tp),
                         acq_fail_bid) < 0) {
            return -1;
        }
        MJBlock *ab = be_block(&abe);
        ab->term = MJ_TERM_CASES;
        ab->u.cases.call_op = _PyJIT_OP_obj_BufferLeaseAcquire2D;
        ab->u.cases.call_nargs = 1;
        ab->u.cases.ncases = 2;
        ab->u.cases.drain_after = 0;
        ab->u.cases.call_out_slot = _PyJIT_NO_REF;
        ab->u.cases.call_args[0] = obj_v;
        ab->succ[0] = first_store_bid;
        ab->succ[1] = acq_fail_bid;
        ab->u.cases.payload_slot[0] = -1;
        ab->u.cases.payload_slot[1] = -1;
        ab->u.cases.second_slot[0] = -1;
        ab->u.cases.second_slot[1] = -1;
    }

    int nfixed = _PyCode_IRFixed(m->code);
    for (uint32_t u = start_w; u <= end_w; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(m->words[u]);
        if (ulen == 0) {
            ulen = 1;
        }
        if (m->winfo[u].buf_set2d_consumed) {
            u += ulen;
            continue;
        }
        int32_t ubid = (u == start_w) ? first_store_bid : m->winfo[u].entry_block;
        if (m->winfo[u].buf_set2d_w != UINT32_MAX) {
            uint32_t sw = m->winfo[u].buf_set2d_w;
            uint32_t after_sw = sw + (uint32_t)_PyIR_WordLength(m->words[sw]);
            int32_t next_bid = (sw == end_w) ? release_bid
                                             : m->winfo[after_sw].entry_block;
            if (emit_leased_store2d(m, u, sw, ubid, obj_slot, nfixed,
                                    next_bid) < 0) {
                return -1;
            }
            u = after_sw;
            continue;
        }
        /* Pre-guard every slot that intervening word `u` may overwrite or close
         * so no heap object (which could trigger __del__/weakref callbacks while
         * the buffer lease is active) is ever closed inside the window. */
        uint16_t uh = m->winfo[u].handler;
        int32_t bail_u = _PyMethodJit_GetInterpretBlock(m, u);
        int32_t body_bid = _PyMethodJit_NewBlock(m, -1, 0);
        if (bail_u < 0 || body_bid < 0) {
            return -1;
        }
        {
            MJBlockEmit gbe;
            _PyMethodJit_BeInit(&gbe, m, ubid, u, MJ_FRAME_LIVE, NULL);
            _PyIRWord uword = m->words[u];
            const _PyIRFormat *ufmt = _PyIR_FormatOf(uh);
            int udecl = _PyIR_DeclaredArm(uh);
            uint16_t ufields[4] = {
                (uint16_t)IR_A(uword), (uint16_t)IR_B(uword),
                (uint16_t)IR_C(uword), (uint16_t)IR_D(uword),
            };
            for (int f = 0; f < 4; f++) {
                uint8_t r = ufmt->roles[f];
                int may_close = (r == _PyIR_ROLE_DST || r == _PyIR_ROLE_LOCAL_OUT);
                if (!may_close && r >= _PyIR_ROLE_SRC && r < _PyIR_ROLE_SRC + 4 &&
                    udecl != ROP_HANDLER_Move_Transfer &&
                    (uword & (IR_F_LOCAL_A << f)) == 0)
                {
                    may_close = 1;
                }
                if (may_close &&
                    be_guard_slot_no_object_close(&gbe, (int)ufields[f], bail_u) < 0)
                {
                    return -1;
                }
            }
            be_block(&gbe)->term = MJ_TERM_JUMP;
            be_block(&gbe)->succ[0] = body_bid;
        }
        if (_PyMethodJit_ExpandTemplateWord(m, u, uh, body_bid,
                                            0, -1, NULL, UINT32_MAX, NULL) < 0)
        {
            return -1;
        }
        u += ulen;
    }

    uint32_t win_b1 = m->nblocks;
    /* Every own.Close inside the lease window operates only on slots guarded
     * above to hold NULL or an inline scalar, so it can never drain/reenter. */
    for (uint32_t bi = win_b0; bi < win_b1; bi++) {
        _PyJitIR *ir = m->blocks[bi].ir;
        for (uint32_t k = 0; k < ir->nins; k++) {
            if (ir->ins[k].op == _PyJIT_OP_own_Close) {
                ir->ins[k].imm |= _PyJIT_CLOSE_NODRAIN;
            }
        }
    }
    for (uint32_t u = sw0 + (uint32_t)_PyIR_WordLength(m->words[sw0]); u <= end_w; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(m->words[u]);
        if (ulen == 0) {
            ulen = 1;
        }
        if (m->winfo[u].buf_in_lease_win) {
            m->winfo[u].entry_block = -1;
        }
        u += ulen;
    }

    return patch_lease_window_exits(m, win_b0, win_b1, release_bid);
}
#endif  /* !Py_GIL_DISABLED */

int
_PyMethodSpecial_TryInlineContainerCases(const MJInlineSite *site,
                                         uint16_t *next_slot,
                                         MJBlockEmit *be, uint16_t call_op,
                                         const _PyJitRef *args, int nargs,
                                         int ncases, const _PyFbHeader *fh,
                                         const int32_t *succ,
                                         const int16_t *pslot)
{
    if (call_op == _PyJIT_OP_obj_AllocTuple && ncases == 2 && nargs == 1) {
        return _PyMethodSpecial_TryInlineAllocTuple(site, be, args, succ[0], pslot[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_obj_BuildList && ncases == 2 && nargs == 2) {
        return _PyMethodSpecial_TryInlineBuildList(site, next_slot, be, args,
                                     succ[0], pslot[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_obj_BuildMap && ncases == 2 && nargs == 2) {
        return _PyMethodSpecial_TryInlineBuildMapEmpty(site, be, args,
                                          succ[0], pslot[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_arith_ConcatText && ncases == 2 && nargs == 2) {
        return _PyMethodSpecial_TryInlineConcatText(site, next_slot, be, args,
                                      succ[0], pslot[0], succ[1]);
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
#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
    if (call_op == _PyJIT_OP_obj_DictPut && ncases == 2 && nargs == 3) {
        return try_inline_dict_put(site, next_slot, be, args, succ[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_obj_SetAdd && ncases == 2 && nargs == 2) {
        return try_inline_set_add(site, next_slot, be, args, succ[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_call_CValue1 && ncases == 2 && nargs == 3) {
        int sret = try_inline_set_add_call(site, next_slot, be, args, fh,
                                           succ[0], pslot[0], succ[1]);
        if (sret != 0) {
            return sret;
        }
    }
#endif
    if ((call_op == _PyJIT_OP_obj_BuildSet && ncases == 2 && nargs == 2) ||
        (call_op == _PyJIT_OP_call_ClassValues && ncases == 2 && nargs == 4)) {
        int sret = _PyMethodSpecial_TryInlineAllocSetEmpty(
            site, be, call_op, args, succ[0], pslot[0], succ[1]);
        if (sret != 0) {
            return sret;
        }
    }
    if (call_op == _PyJIT_OP_obj_Subscript && ncases == 2 && nargs == 2) {
        int dret = try_inline_dict_subscript_try(site, be, args, fh,
                                                 succ[0], pslot[0], succ[1]);
        if (dret != 0) {
            return dret;
        }
        return try_inline_buffer_getitem(site, next_slot, be, args, fh,
                                         succ[0], pslot[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_obj_ValueSetItem && ncases == 2 && nargs == 3) {
        return try_inline_buffer_setitem(site, next_slot, be, args, fh,
                                         succ[0], succ[1]);
    }
#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
    if (call_op == _PyJIT_OP_obj_DictItemsStep && ncases == 3 && nargs == 1) {
        return try_inline_dict_items_step(site, be, args,
                                          succ[0], pslot[0],
                                          succ[1], pslot[1], succ[2]);
    }
    if (call_op == _PyJIT_OP_obj_SlotStep && ncases == 3 && nargs == 3) {
        return try_inline_dict_slot_step(site, next_slot, be, args,
                                         succ[0], pslot[0],
                                         succ[1], pslot[1], succ[2]);
    }
#endif
    return 0;
}
#endif  /* _PY_JIT_SUPPORTED */
