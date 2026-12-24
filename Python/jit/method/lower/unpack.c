/*
 * Sequence and generic unpack lowering for the Method JIT: inline fixed-length
 * tuple/list unpack, compact budget-capped runtime unpack calls, tuple2
 * freelist recycling, and ForIter + Unpack(2) fusion.
 *
 * Always duplicates elements and closes the source before overwriting live
 * destination homes so destructors observe exact pre-assignment locals.
 * Live-value compact unpack runtime helpers live in runtime/unpack.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"
#include "pycore_backoff.h"
#include "pycore_code.h"
#include "pycore_feedback.h"
#include "pycore_gc.h"
#include "pycore_interp_structs.h"
#include "pycore_ir.h"
#include "jit_ir.h"
#include "pycore_list.h"
#include "pycore_object.h"
#include "pycore_rop_metadata.h"
#include "pycore_tuple.h"
#include "pycore_typeobject.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "lower.h"

/* Shared Unpack publish/retire epilogue: take temp source, duplicate all n
 * items from items[0..n-1] up front, close optional staging tuple first and
 * temp source second before overwriting destinations (so a dying source
 * iterable's __del__ sees exact element refcounts and pre-assignment locals,
 * and runs before old-target __del__s), then publish each destination home
 * and close its displaced owner sequentially. */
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

    _PyJitRef new_refs[_PY_ROP_PARK];
    for (int k = 0; k < n; k++) {
        _PyJitRef item = _PyMethodJit_BeLoadAtOff(
            be, items, (int64_t)((size_t)k * sizeof(PyValue)), _PyJIT_REP_WORD);
        new_refs[k] = _PyMethodJit_BeDup(be, item);
    }

    if (held_ref != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(be, held_ref);
    }
    if (taken_src != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(be, taken_src);
    }
    for (int k = 0; k < n; k++) {
        int slot = _PyIR_SpanElement(head, ROP_HANDLER_Unpack_Generic, k);
        _PyJitRef old = _PyMethodJit_BeLoadHome(be, slot);
        _PyMethodJit_BeStoreHome(be, slot, new_refs[k]);
        _PyMethodJit_BeClose(be, old);
    }

    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = next_bid;
}

static int
mj_unpack_all_dsts_local(const MJMethod *m, uint32_t w, int n)
{
    if ((m->code->co_flags & CO_OPTIMIZED) == 0) {
        return 0;
    }
    int nfixed = (int)m->exec->nfixed;
    const _PyIRWord *head = &m->words[w];
    for (int k = 0; k < n; k++) {
        int slot = _PyIR_SpanElement(head, ROP_HANDLER_Unpack_Generic, k);
        if (slot >= nfixed) {
            return 0;
        }
    }
    return 1;
}


static int
mj_unpack_dsts_may_be_pinned(const MJMethod *m, uint32_t w, int n)
{
    const _PyIRWord *head = &m->words[w];
    uint64_t rmask = m->local_read_mask;
    for (int k = 0; k < n; k++) {
        int slot = _PyIR_SpanElement(head, ROP_HANDLER_Unpack_Generic, k);
        if (slot < 64 && (rmask & (1ULL << slot)) != 0) {
            return 1;
        }
    }
    return 0;
}

#define MJ_UNPACK_COMPACT_MAX_RUN 64

static int
be_emit_unpack_compact(MJBlockEmit *be, uint32_t w, int src_slot,
                       int src_local, int n, int32_t next_bid)
{
    MJMethod *m = be->m;
    int32_t failed_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (failed_bid < 0) {
        return -1;
    }

    int disturb = mj_unpack_dsts_may_be_pinned(m, w, n);
    int run_count = 1;
    uint32_t run_end_w = w + (uint32_t)_PyIR_WordLength(m->words[w]);
    if (m->compact_unpack && src_local && !be_block(be)->is_cold) {
        int32_t host_bid = be->bid;
        while (run_count < MJ_UNPACK_COMPACT_MAX_RUN && run_end_w < m->nwords) {
            uint32_t u = run_end_w;
            if (!m->winfo[u].is_head || !m->winfo[u].lowered ||
                m->winfo[u].ebb_head != u ||
                m->winfo[u].is_leader || m->winfo[u].is_exc_handler ||
                m->winfo[u].buf_set2d_consumed || m->winfo[u].buf_in_lease_win ||
                m->winfo[u].viter_role != MJ_VITER_ROLE_NONE ||
                m->winfo[u].entry_block < 0)
            {
                break;
            }
            uint16_t uh = m->winfo[u].handler;
            if (uh != ROP_HANDLER_Unpack_Tuple &&
                uh != ROP_HANDLER_Unpack_List &&
                uh != ROP_HANDLER_Unpack_Generic)
            {
                break;
            }
            _PyIRWord uhead = m->words[u];
            if ((uhead & IR_F_LOCAL_B) == 0) {
                break;
            }
            int un = (int)IR_A(uhead);
            if (!mj_unpack_all_dsts_local(m, u, un)) {
                break;
            }
            int32_t u_bid = m->winfo[u].entry_block;
            _PyMethodJit_HoistBodyGate(m, (uint32_t)u_bid, host_bid);
            m->blocks[u_bid].no_ext_entry = 1;
            m->blocks[u_bid].is_cold = 1;
            m->blocks[u_bid].py_word = -1;
            m->blocks[u_bid].term = MJ_TERM_EXIT_INTERPRET;
            m->blocks[u_bid].u.exit.word = u;
            m->winfo[u].ebb_head = w;
            m->winfo[u].entry_block = -1;
            if (!disturb && mj_unpack_dsts_may_be_pinned(m, u, un)) {
                disturb = 1;
            }
            run_count++;
            run_end_w = u + (uint32_t)_PyIR_WordLength(uhead);
        }
    }

    int32_t ok_bid = next_bid;
    int32_t run_chk_bid = -1;
    int32_t run_redir_bid = -1;
    if (run_count > 1) {
        ok_bid = _PyMethodJit_TargetWordBlock(m, run_end_w);
        run_chk_bid = _PyMethodJit_NewBlock(m, -1, 0);
        run_redir_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (ok_bid < 0 || run_chk_bid < 0 || run_redir_bid < 0) {
            return -1;
        }
        if (m->max_tpl_slots < 1) {
            m->max_tpl_slots = 1;
        }
    }

    _PyJitRef v = _PyMethodJit_BeLoadHome(be, src_slot);
    _PyMethodJit_BePublishIp(be);

    MJBlock *cb = be_block(be);
    cb->term = MJ_TERM_CASES;
    cb->u.cases.ncases = 2;
    cb->u.cases.drain_after = 1;
    cb->u.cases.call_out_slot = _PyJIT_NO_REF;
    if (run_count > 1) {
        const void *helper = disturb
            ? (const void *)&_PyMethodRuntime_UnpackCompactRunDisturb
            : (const void *)&_PyMethodRuntime_UnpackCompactRunNodisturb;
        cb->u.cases.call_op = _PyJIT_OP_call_CValue1;
        cb->u.cases.call_nargs = 3;
        cb->u.cases.call_args[0] = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)helper);
        cb->u.cases.call_args[1] = v;
        cb->u.cases.call_args[2] = _PyMethodJit_BeConst(
            be, _PyJIT_REP_WORD,
            (int64_t)_PyValue_IntBits((int64_t)run_count));
        cb->succ[0] = run_chk_bid;
        cb->u.cases.payload_slot[0] = 0;
    }
    else {
        const void *helper = disturb
            ? (const void *)&_PyMethodRuntime_UnpackCompactDisturb
            : (const void *)&_PyMethodRuntime_UnpackCompactNodisturb;
        cb->u.cases.call_op = _PyJIT_OP_call_CValue0;
        cb->u.cases.call_nargs = 2;
        cb->u.cases.call_args[0] = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)helper);
        cb->u.cases.call_args[1] = v;
        cb->succ[0] = ok_bid;
        cb->u.cases.payload_slot[0] = -1;
    }
    cb->succ[1] = failed_bid;
    cb->u.cases.payload_slot[1] = -1;
    cb->u.cases.second_slot[0] = -1;
    cb->u.cases.second_slot[1] = -1;

    if (run_count > 1) {
        /* UnpackCompactRun returns PyValue_None on full completion and
         * PyValue_True when monitoring / f_trace / JIT retirement became
         * active mid-run (with frame->instr_ptr at the completed word and
         * frame->return_pc at the next word to interpret). */
        MJBlockEmit cbe;
        _PyMethodJit_BeInit(&cbe, m, run_chk_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
        _PyJitRef res = mj_load_tpl(&cbe, JIT_TPL_SLOT(0), _PyJIT_REP_WORD);
        _PyJitRef is_done = _PyMethodJit_BeEmitUnary(
            &cbe, _PyJIT_OP_val_OwnerIsNone, _PyJIT_REP_BOOL, res);
        if (_PyMethodJit_BeEmitGuard(&cbe, is_done, run_redir_bid) < 0) {
            return -1;
        }
        be_block(&cbe)->term = MJ_TERM_JUMP;
        be_block(&cbe)->succ[0] = ok_bid;

        m->blocks[run_redir_bid].term = MJ_TERM_EXIT_REDIRECT;
    }

    MJBlock *fb_blk = &m->blocks[failed_bid];
    fb_blk->term = MJ_TERM_EXIT_RAISE;
    fb_blk->u.exit_raise.word = w;
    fb_blk->u.exit_raise.entry = ROP_POINT_Unpack_Failed;
    fb_blk->u.exit_raise.use_frame_ip = (run_count > 1) ? 1 : 0;
    return m->failed ? -1 : 0;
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
    _PyMethodJit_BeClose(be, old0);
    _PyJitRef old1 = _PyMethodJit_BeLoadHome(be, dst1);
    _PyMethodJit_BeStoreHome(be, dst1, elem1);
    _PyMethodJit_BeClose(be, old1);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = next_bid;

    /* Cold fallback when refcnt > 1, freelist full, or ref_tracer active. */
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_pub_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sv = _PyMethodJit_BeLoadHome(&sbe, src_slot);
    _PyJitRef sobj = mj_emit_node(&sbe, _PyJitB_val_AsObject(sv), _PyJIT_REP_PTR);
    _PyJitRef sitems = mj_emit_node(
                           &sbe,
                           _PyJitB_obj_AddressAt(sobj, _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64, (int64_t)offsetof(PyTupleObject, ob_item))),
                           _PyJIT_REP_PTR);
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
    _PyJitRef recv_obj = mj_emit_node(&fbe, _PyJitB_val_AsObject(recv), _PyJIT_REP_PTR);
    _PyJitRef cur = _PyMethodJit_BeLoadHome(&fbe, cur_slot);
    _PyJitRef idx = mj_emit_node(&fbe, _PyJitB_val_UntagIndex(cur), _PyJIT_REP_SIZE);
    _PyJitRef elem = _PyMethodJit_BeLoadFieldIndexed(
        &fbe, recv_obj, idx,
        (h0 == ROP_HANDLER_ForIter_List) ? _PyJIT_FIELD_List_items
                                         : _PyJIT_FIELD_Tuple_items,
        _PyJIT_REP_WORD);
    _PyJitRef is_obj = mj_emit_node(&fbe, _PyJitB_val_IsObject(elem), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&fbe, is_obj, step_bid) < 0) {
        return -1;
    }
    _PyJitRef tup = mj_emit_node(&fbe, _PyJitB_val_AsObject(elem), _PyJIT_REP_PTR);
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
    _PyJitRef next_cur = mj_emit_node(&fbe, _PyJitB_val_TagIndex(next_i), _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreHome(&fbe, cur_slot, next_cur);
    _PyJitRef old_src = _PyMethodJit_BeLoadHome(&fbe, src_slot);
    _PyMethodJit_BeStoreHome(&fbe, src_slot,
                             _PyMethodJit_BeConst(&fbe, _PyJIT_REP_WORD, 0));
    _PyMethodJit_BeSetWord(&fbe, w);
    _PyMethodJit_BeClose(&fbe, old_src);
    _PyJitRef old0 = _PyMethodJit_BeLoadHome(&fbe, dst0);
    _PyMethodJit_BeStoreHome(&fbe, dst0, d0);
    _PyMethodJit_BeClose(&fbe, old0);
    _PyJitRef old1 = _PyMethodJit_BeLoadHome(&fbe, dst1);
    _PyMethodJit_BeStoreHome(&fbe, dst1, d1);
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
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + wlen);
    if (next_bid < 0) {
        return -1;
    }

    if ((m->compact_unpack || n > MJ_UNPACK_SINGLE_INLINE_MAX) &&
        mj_unpack_all_dsts_local(m, w, n))
    {
        MJBlockEmit be;
        _PyMethodJit_BeInit(&be, m, bid, w, MJ_FRAME_LIVE, NULL);
        return be_emit_unpack_compact(&be, w, src_slot, src_local, n, next_bid);
    }

    int32_t miss_bid = _PyMethodJit_GetMissBlock(m, w);
    if (miss_bid < 0) {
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
    _PyJitRef is_obj = mj_emit_node(&be, _PyJitB_val_IsObject(v), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&be, is_obj, miss_bid) < 0) {
        return -1;
    }

    /* Guard 2: ob_type == &PyList_Type / &PyTuple_Type */
    _PyJitRef obj = mj_emit_node(&be, _PyJitB_val_AsObject(v), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef want_tp = _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
        (int64_t)(uintptr_t)(is_list ? &PyList_Type : &PyTuple_Type));
    _PyJitRef tp_ok = mj_emit_node(&be, _PyJitB_arith_Eq(tp, want_tp), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&be, tp_ok, miss_bid) < 0) {
        return -1;
    }

    /* Guard 3: ob_size == n */
    _PyJitRef sz = _PyMethodJit_BeLoadFieldCached(
        &be, obj, is_list ? _PyJIT_FIELD_List_size : _PyJIT_FIELD_Tuple_size,
        _PyJIT_REP_SIZE, -1);
    _PyJitRef want_sz = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, (int64_t)n);
    _PyJitRef sz_ok = mj_emit_node(&be, _PyJitB_arith_Eq(sz, want_sz), _PyJIT_REP_BOOL);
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
        items = mj_emit_node(
                    &be,
                    _PyJitB_obj_AddressAt(obj, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, (int64_t)offsetof(PyTupleObject, ob_item))),
                    _PyJIT_REP_PTR);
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
    if (next_bid < 0) {
        return -1;
    }

    if ((m->compact_unpack || n > MJ_UNPACK_SINGLE_INLINE_MAX) &&
        mj_unpack_all_dsts_local(m, w, n))
    {
        MJBlockEmit be;
        _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
        return be_emit_unpack_compact(&be, w, src_slot, src_local, n, next_bid);
    }

    int32_t items_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t staged_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t failed_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (items_bid < 0 || staged_bid < 0 || failed_bid < 0) {
        return -1;
    }
    if (m->max_tpl_slots < 1) {
        m->max_tpl_slots = 1;
    }

    _PyFbHeader *fb = _PyIR_InstrFeedback(m->code, m->exec, &m->words[w]);
    int32_t iter_bid = entry_bid;

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    if (_PyMethodLower_EmitFbTick(&be, fb, due_bid) < 0) {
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
        _PyJitRef is_obj = mj_emit_node(&be, _PyJitB_val_IsObject(v), _PyJIT_REP_BOOL);
        if (_PyMethodJit_BeEmitGuard(&be, is_obj, iter_bid) < 0) {
            return -1;
        }
        _PyJitRef obj = mj_emit_node(&be, _PyJitB_val_AsObject(v), _PyJIT_REP_PTR);
        _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
            &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        _PyJitRef is_tuple = mj_emit_node(
                                 &be,
                                 _PyJitB_arith_Eq(tp, _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTuple_Type)),
                                 _PyJIT_REP_BOOL);
        if (_PyMethodJit_BeEmitGuard(&be, is_tuple, list_bid) < 0) {
            return -1;
        }
        _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
            &be, obj, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
        _PyJitRef tsz_ok = mj_emit_node(
                               &be,
                               _PyJitB_arith_Eq(tsz, _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, (int64_t)n)),
                               _PyJIT_REP_BOOL);
        if (_PyMethodJit_BeEmitGuard(&be, tsz_ok, iter_bid) < 0) {
            return -1;
        }
        _PyJitRef titems = mj_emit_node(
                               &be,
                               _PyJitB_obj_AddressAt(obj, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, (int64_t)offsetof(PyTupleObject, ob_item))),
                               _PyJIT_REP_PTR);
        be_emit_unpack_publish(&be, w, src_slot, src_local, n, titems,
                               _PyJIT_NO_REF, next_bid);

        /* Fast path 2: exact list of length n */
        _PyMethodJit_BeInit(&be, m, list_bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef lv = _PyMethodJit_BeLoadHome(&be, src_slot);
        _PyJitRef lobj = mj_emit_node(&be, _PyJitB_val_AsObject(lv), _PyJIT_REP_PTR);
        _PyJitRef ltp = _PyMethodJit_BeLoadFieldCached(
            &be, lobj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        _PyJitRef is_list = mj_emit_node(
                                &be,
                                _PyJitB_arith_Eq(ltp, _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyList_Type)),
                                _PyJIT_REP_BOOL);
        if (_PyMethodJit_BeEmitGuard(&be, is_list, iter_bid) < 0) {
            return -1;
        }
        _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(
            &be, lobj, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
        _PyJitRef lsz_ok = mj_emit_node(
                               &be,
                               _PyJitB_arith_Eq(lsz, _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, (int64_t)n)),
                               _PyJIT_REP_BOOL);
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
    _PyJitRef raw_items = mj_load_tpl(&be, JIT_TPL_SLOT(0), _PyJIT_REP_PTR);
    be_emit_unpack_publish(&be, w, src_slot, src_local, n, raw_items,
                           _PyJIT_NO_REF, next_bid);

    /* Case 2 (staged tuple in held owner) */
    _PyMethodJit_BeInit(&be, m, staged_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef held = mj_load_tpl(&be, JIT_TPL_SLOT(0), _PyJIT_REP_WORD);
    _PyJitRef staged_obj = mj_emit_node(&be, _PyJitB_val_AsObject(held), _PyJIT_REP_PTR);
    _PyJitRef staged_items = mj_emit_node(
                                 &be,
                                 _PyJitB_obj_AddressAt(staged_obj, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, (int64_t)offsetof(PyTupleObject, ob_item))),
                                 _PyJIT_REP_PTR);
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

#endif  /* _PY_JIT_SUPPORTED */
