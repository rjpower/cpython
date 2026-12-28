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

    _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(next_bid));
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
    uint64_t rmask = m->plan.local_read_mask;
    for (int k = 0; k < n; k++) {
        int slot = _PyIR_SpanElement(head, ROP_HANDLER_Unpack_Generic, k);
        if (slot < 0 || slot >= 64 || (rmask & (1ULL << slot)) != 0) {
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
    int32_t failed_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (failed_bid < 0) {
        return -1;
    }

    int disturb = mj_unpack_dsts_may_be_pinned(m, w, n);
    int run_count = 1;
    uint32_t run_end_w = w + (uint32_t)_PyIR_WordLength(m->words[w]);
    if (m->plan.compact_unpack && src_local && !_PyMethodCfg_IsCold(be->m, jit_block_id(be->bid))) {
        int32_t host_bid = be->bid;
        while (run_count < MJ_UNPACK_COMPACT_MAX_RUN && run_end_w < m->nwords) {
            uint32_t u = run_end_w;
            if (!m->winfo[u].is_head || !m->winfo[u].lowered ||
                m->winfo[u].ebb_head != u ||
                m->winfo[u].is_leader || m->winfo[u].is_exc_handler ||
                m->winfo[u].buf_set2d_consumed || m->winfo[u].buf_in_lease_win ||
                !mj_viter_role_is_none(m->winfo[u].viter_role) ||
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
            JitBlockId u_id = jit_block_id(u_bid);
            (void)_PyMethodCfg_MarkNoExtEntry(m, u_id);
            _PyMethodCfg_SetCold(m, u_id, 1);
            _PyMethodCfg_SetPyWord(m, u_id, -1);
            _PyMethodCfg_SetExitInterpret(m, u_id, u);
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
    int32_t done_bid = -1;
    int32_t run_chk_bid = -1;
    int32_t run_redir_bid = -1;
    if (run_count > 1) {
        ok_bid = _PyMethodJit_TargetWordBlock(m, run_end_w);
        run_chk_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        run_redir_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        if (ok_bid < 0 || run_chk_bid < 0 || run_redir_bid < 0) {
            return -1;
        }
        if (m->plan.max_tpl_slots < 1) {
            m->plan.max_tpl_slots = 1;
        }
    }
    else {
        done_bid = _PyMethodCfg_AddBlock(
            m, -1, (uint8_t)_PyMethodCfg_IsCold(m, jit_block_id(be->bid))).v;
        if (done_bid < 0) {
            return -1;
        }
    }

    _PyJitRef v = _PyMethodJit_BeLoadHome(be, src_slot);
    _PyMethodJit_BePublishIp(be);

    uint16_t call_op;
    uint8_t call_nargs;
    _PyJitRef call_args[3];
    int32_t succs[2] = { ok_bid, failed_bid };
    int16_t pslots[2] = { -1, -1 };
    if (run_count > 1) {
        const void *helper = disturb
            ? (const void *)&_PyMethodRuntime_UnpackCompactRunDisturb
            : (const void *)&_PyMethodRuntime_UnpackCompactRunNodisturb;
        call_op = _PyJIT_OP_call_CValue1;
        call_nargs = 3;
        call_args[0] = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)helper);
        call_args[1] = v;
        call_args[2] = _PyMethodJit_BeConst(
            be, _PyJIT_REP_WORD,
            (int64_t)_PyValue_IntBits((int64_t)run_count));
        succs[0] = run_chk_bid;
        pslots[0] = 0;
    }
    else {
        const void *helper = disturb
            ? (const void *)&_PyMethodRuntime_UnpackCompactDisturb
            : (const void *)&_PyMethodRuntime_UnpackCompactNodisturb;
        call_op = _PyJIT_OP_call_CValue0;
        call_nargs = 2;
        call_args[0] = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)helper);
        call_args[1] = v;
        succs[0] = done_bid;
    }
    _PyMethodCfg_SetCases(m, jit_block_id(be->bid), call_op,
                          call_args, call_nargs, _PyJIT_NO_REF, 2, 1,
                          succs, pslots, NULL);

    if (run_count > 1) {
        /* UnpackCompactRun returns PyValue_None on full completion and
         * PyValue_True when monitoring / f_trace / JIT retirement became
         * active mid-run (with frame->instr_ptr at the completed word and
         * frame->return_pc at the next word to interpret). */
        MJBlockEmit cbe;
        _PyMethodJit_BeInit(&cbe, m, run_chk_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
        _PyJitRef res = mj_load_tpl(&cbe, JIT_TPL_SLOT(0), _PyJIT_REP_WORD);
        _PyJitRef is_done = mj_emit_node(
            &cbe, _PyJitB_val_OwnerIsNone(res), _PyJIT_REP_BOOL);
        if (_PyMethodJit_BeEmitGuard(&cbe, is_done, run_redir_bid) < 0) {
            return -1;
        }
        _PyMethodCfg_SetJump(cbe.m, jit_block_id(cbe.bid), jit_block_id(ok_bid));

        _PyMethodCfg_SetExitRedirect(m, jit_block_id(run_redir_bid));
    }
    else {
        /* Single-word compact unpack can run Python (__iter__/__next__ or a
         * displaced __del__); check pending finalizers and observer switch
         * before entering the next word. */
        _PyMethodCfg_SetJump(m, jit_block_id(done_bid), jit_block_id(next_bid));
        _PyMethodCfg_SetFastDrainAfter(m, jit_block_id(done_bid), 1);
        _PyMethodCfg_SetTermLoc(
            m, jit_block_id(done_bid), mj_make_drain_loc(m, w, run_end_w));
    }

    _PyMethodCfg_SetExitRaise(m, jit_block_id(failed_bid), w,
                              ROP_POINT_Unpack_Failed,
                              (run_count > 1) ? 1 : 0);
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
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        JitBlockId b_id = jit_block_id((int32_t)bi);
        int is_pred = 0;
        int nsucc = _PyMethodCfg_TermNSucc(m, b_id);
        for (int s = 0; s < nsucc; s++) {
            if (_PyMethodCfg_Succ(m, b_id, s).v == bid) {
                is_pred = 1;
                break;
            }
        }
        if (is_pred) {
            int32_t pw = _PyMethodCfg_PyWord(m, b_id);
            if (pw >= 0 && (uint32_t)pw < m->nwords) {
                uint32_t h = IR_HANDLER(m->words[pw]);
                if (h == ROP_HANDLER_ForIter_List ||
                    h == ROP_HANDLER_ForIter_Tuple ||
                    h == ROP_HANDLER_ForIter_Indexed) {
                    /* Elements yielded from a list/tuple/indexed sequence are
                     * owned by the container (refcnt >= 2), so inline refcnt-1
                     * recycle can never hit. */
                    return 0;
                }
            }
            if (_PyMethodCfg_TermKind(m, b_id) == MJ_TERM_CASES) {
                if (_PyMethodCfg_TermCases(m, b_id)->call_op == _PyJIT_OP_obj_AllocTuple) {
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
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        JitBlockId b_id = jit_block_id((int32_t)bi);
        if (_PyMethodCfg_TermKind(m, b_id) == MJ_TERM_CASES &&
            _PyMethodCfg_TermCases(m, b_id)->call_op == _PyJIT_OP_obj_AllocTuple) {
            return 0;
        }
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, b_id);
        if (ir != NULL) {
            JitInsSpan sp = _PyJitIR_Span(ir);
            for (uint32_t k = 0; k < sp.n; k++) {
                uint16_t op = sp.ins[k].op;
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
    int32_t slow_pub_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (slow_pub_bid < 0) {
        return -1;
    }

    MJTuple2Freelist fl;
    if (_PyMethodSpecial_GuardTuple2FreelistRecycle(be, obj, slow_pub_bid, &fl) < 0) {
        return -1;
    }

    /* Commit: steal ob_item[0..1], clear src_slot, push tuple to tuples[1]. */
    _PyJitRef elem0 = _PyMethodJit_BeLoadFieldCached(
        be, obj, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD, 0);
    _PyJitRef elem1 = _PyMethodJit_BeLoadFieldCached(
        be, obj, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD, 1);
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
    _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(next_bid));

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
    if (w == 0 || m->tier == MJ_TIER_BASELINE ||
        _PyMethodCfg_IsCold(m, jit_block_id(bid)) ||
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
    if (w0_bid < 0 || _PyMethodCfg_IsCold(m, jit_block_id(w0_bid)) ||
        !_PyMethodCfg_HasBodyGate(m, jit_block_id(w0_bid)) ||
        _PyMethodCfg_TermKind(m, jit_block_id(w0_bid)) != MJ_TERM_BRANCH)
    {
        return 0;
    }
    int32_t step_bid = _PyMethodCfg_Succ(m, jit_block_id(w0_bid), 0).v;
    if (step_bid < 0 || (uint32_t)step_bid >= _PyMethodCfg_NumBlocks(m) ||
        _PyMethodCfg_TermKind(m, jit_block_id(step_bid)) != MJ_TERM_JUMP ||
        _PyMethodCfg_Succ(m, jit_block_id(step_bid), 0).v != bid)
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
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        JitBlockId b_id = jit_block_id((int32_t)bi);
        int nsucc = _PyMethodCfg_TermNSucc(m, b_id);
        for (int s = 0; s < nsucc; s++) {
            int32_t stgt = _PyMethodCfg_Succ(m, b_id, s).v;
            if (stgt == bid && (int32_t)bi != step_bid) {
                return 0;
            }
            if (stgt == step_bid && (int32_t)bi != w0_bid) {
                return 0;
            }
        }
        uint16_t ng = _PyMethodCfg_NumGuards(m, b_id);
        for (uint16_t g = 0; g < ng; g++) {
            int32_t gtgt = _PyMethodCfg_GuardTarget(m, b_id, g).v;
            if (gtgt == bid || gtgt == step_bid) {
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

    int32_t fused_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (fused_bid < 0) {
        return -1;
    }
    _PyMethodJit_HoistBodyGate(m, (uint32_t)bid, w0_bid);
    (void)_PyMethodCfg_MarkNoExtEntry(m, jit_block_id(bid));
    _PyMethodCfg_SetCold(m, jit_block_id(bid), 1);
    _PyMethodCfg_SetCold(m, jit_block_id(step_bid), 1);
    _PyMethodCfg_SetSucc(m, jit_block_id(w0_bid), 0, jit_block_id(fused_bid));

    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fused_bid, w0, MJ_FRAME_LIVE, NULL);
    _PyJitRef recv = _PyMethodJit_BeLoadHome(&fbe, recv_slot);
    _PyJitRef recv_obj = mj_emit_node(&fbe, _PyJitB_val_AsObject(recv), _PyJIT_REP_PTR);
    _PyJitRef cur = _PyMethodJit_BeLoadHome(&fbe, cur_slot);
    _PyJitRef idx = mj_emit_node(&fbe, _PyJitB_val_UntagIndex(cur), _PyJIT_REP_SIZE);
    _PyJitRef elem = _PyMethodJit_BeLoadFieldIndexed(
        &fbe, recv_obj, idx,
        (h0 == ROP_HANDLER_ForIter_List) ? JIT_FIELD(List_items) : JIT_FIELD(Tuple_items),
        _PyJIT_REP_WORD);
    _PyJitRef is_obj = mj_emit_node(&fbe, _PyJitB_val_IsObject(elem), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&fbe, is_obj, step_bid) < 0) {
        return -1;
    }
    _PyJitRef tup = mj_emit_node(&fbe, _PyJitB_val_AsObject(elem), _PyJIT_REP_PTR);
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &fbe, tup, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&fbe, _PyJIT_OP_arith_Eq, ttp,
                     _PyMethodJit_BeConst(&fbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     step_bid) < 0) {
        return -1;
    }
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
        &fbe, tup, JIT_FIELD(Tuple_size), _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&fbe, _PyJIT_OP_arith_Eq, tsz,
                     _PyMethodJit_BeConst(&fbe, _PyJIT_REP_SIZE, 2),
                     step_bid) < 0) {
        return -1;
    }

    /* Commit: advance cursor, dup ob_item[0..1], publish dst0/dst1, clear src_slot */
    _PyJitRef e0 = _PyMethodJit_BeLoadFieldCached(
        &fbe, tup, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD, 0);
    _PyJitRef e1 = _PyMethodJit_BeLoadFieldCached(
        &fbe, tup, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD, 1);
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
    _PyMethodCfg_SetJump(fbe.m, jit_block_id(fbe.bid), jit_block_id(next_bid));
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

    if ((m->plan.compact_unpack || n > MJ_UNPACK_SINGLE_INLINE_MAX) &&
        mj_unpack_all_dsts_local(m, w, n))
    {
        MJBlockEmit be;
        _PyMethodJit_BeInit(&be, m, bid, w, MJ_FRAME_LIVE, NULL);
        return be_emit_unpack_compact(&be, w, src_slot, src_local, n, next_bid);
    }

    int32_t miss_bid = _PyMethodCfg_GetMissBlock(m, w).v;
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
        &be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef want_tp = _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
        (int64_t)(uintptr_t)(is_list ? &PyList_Type : &PyTuple_Type));
    _PyJitRef tp_ok = mj_emit_node(&be, _PyJitB_arith_Eq(tp, want_tp), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&be, tp_ok, miss_bid) < 0) {
        return -1;
    }

    /* Guard 3: ob_size == n */
    _PyJitRef sz = _PyMethodJit_BeLoadFieldCached(
        &be, obj, is_list ? JIT_FIELD(List_size) : JIT_FIELD(Tuple_size),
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
            &be, obj, JIT_FIELD(List_items), _PyJIT_REP_PTR, -1);
    }
    else {
#if defined(_Py_NO_GC_HEAD) && !defined(Py_TRACE_REFS) && !defined(Py_STATS)
        if (n == 2 && !src_local && m->tier != MJ_TIER_BASELINE &&
            !_PyMethodCfg_IsCold(m, jit_block_id(bid)) &&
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

    if ((m->plan.compact_unpack || n > MJ_UNPACK_SINGLE_INLINE_MAX) &&
        mj_unpack_all_dsts_local(m, w, n))
    {
        MJBlockEmit be;
        _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
        return be_emit_unpack_compact(&be, w, src_slot, src_local, n, next_bid);
    }

    int32_t items_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t staged_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t failed_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (items_bid < 0 || staged_bid < 0 || failed_bid < 0) {
        return -1;
    }
    if (m->plan.max_tpl_slots < 1) {
        m->plan.max_tpl_slots = 1;
    }

    _PyFbHeader *fb = _PyIR_InstrFeedback(m->code, m->exec, &m->words[w]);
    int32_t iter_bid = entry_bid;

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    if (_PyMethodLower_EmitFbTick(&be, fb, due_bid) < 0) {
        return -1;
    }

    if (!force_cold) {
        int32_t list_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        iter_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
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
            &be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        _PyJitRef is_tuple = mj_emit_node(
                                 &be,
                                 _PyJitB_arith_Eq(tp, _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTuple_Type)),
                                 _PyJIT_REP_BOOL);
        if (_PyMethodJit_BeEmitGuard(&be, is_tuple, list_bid) < 0) {
            return -1;
        }
        _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
            &be, obj, JIT_FIELD(Tuple_size), _PyJIT_REP_SIZE, -1);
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
            &be, lobj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        _PyJitRef is_list = mj_emit_node(
                                &be,
                                _PyJitB_arith_Eq(ltp, _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyList_Type)),
                                _PyJIT_REP_BOOL);
        if (_PyMethodJit_BeEmitGuard(&be, is_list, iter_bid) < 0) {
            return -1;
        }
        _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(
            &be, lobj, JIT_FIELD(List_size), _PyJIT_REP_SIZE, -1);
        _PyJitRef lsz_ok = mj_emit_node(
                               &be,
                               _PyJitB_arith_Eq(lsz, _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, (int64_t)n)),
                               _PyJIT_REP_BOOL);
        if (_PyMethodJit_BeEmitGuard(&be, lsz_ok, iter_bid) < 0) {
            return -1;
        }
        _PyJitRef litems = _PyMethodJit_BeLoadFieldCached(
            &be, lobj, JIT_FIELD(List_items), _PyJIT_REP_PTR, -1);
        be_emit_unpack_publish(&be, w, src_slot, src_local, n, litems,
                               _PyJIT_NO_REF, next_bid);

        _PyMethodJit_BeInit(&be, m, iter_bid, w, MJ_FRAME_LIVE, NULL);
    }

    /* Iterable fallback: call obj.UnpackIterable(source, n, &area) */
    _PyJitRef iv = _PyMethodJit_BeLoadHome(&be, src_slot);
    _PyJitRef cnt = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, (int64_t)n);
    _PyMethodJit_BePublishIp(&be);

    _PyJitRef it_args[2] = { iv, cnt };
    int32_t it_succs[3] = { items_bid, failed_bid, staged_bid };
    int16_t it_pslots[3] = { 0, -1, 0 };
    _PyMethodCfg_SetCases(m, jit_block_id(be.bid), _PyJIT_OP_obj_UnpackIterable,
                          it_args, 2, _PyJIT_NO_REF, 3, 1,
                          it_succs, it_pslots, NULL);

    /* Case 0 (unheld items pointer) */
    _PyMethodJit_BeInit(&be, m, items_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef raw_items = mj_load_tpl(&be, JIT_TPL_SLOT(0), _PyJIT_REP_PTR);
    be_emit_unpack_publish(&be, w, src_slot, src_local, n, raw_items,
                           _PyJIT_NO_REF, next_bid);
    _PyMethodCfg_SetFastDrainAfter(m, jit_block_id(be.bid), 1);
    _PyMethodCfg_SetTermLoc(m, jit_block_id(be.bid),
                            mj_make_drain_loc(m, w, w + wlen));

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
    _PyMethodCfg_SetFastDrainAfter(m, jit_block_id(be.bid), 1);
    _PyMethodCfg_SetTermLoc(m, jit_block_id(be.bid),
                            mj_make_drain_loc(m, w, w + wlen));

    /* Case 1 (error: py.Unpack.Failed keeps source in its home) */
    _PyMethodCfg_SetExitRaise(m, jit_block_id(failed_bid), w,
                              ROP_POINT_Unpack_Failed, 0);

    return m->failed ? -1 : 0;
}

#endif  /* _PY_JIT_SUPPORTED */
