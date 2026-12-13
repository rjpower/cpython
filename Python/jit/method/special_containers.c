/* Hand-lowered container, unpack, binary, str, and freelist specializations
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
#include "pycore_rop_bind.h"
#include "pycore_rop_metadata.h"
#include "pycore_runtime.h"
#include "pycore_setobject.h"
#include "pycore_tuple.h"
#include "pycore_typecache.h"
#include "pycore_typeobject.h"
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
    _PyJitRef cur = _PyMethodJit_BeLoadU16At(
        be, fb_ptr, (int64_t)offsetof(_PyFbHeader, counter.value_and_backoff));
    _PyJitRef dec_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Le, _PyJIT_REP_BOOL,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1 << BACKOFF_BITS), cur);
    if (_PyMethodJit_BeEmitGuard(be, dec_ok, low_bid) < 0) {
        return -1;
    }
    _PyJitRef next = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Sub, _PyJIT_REP_I64,
        cur, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1 << BACKOFF_BITS));
    _PyJitRef sa[2] = {fb_ptr, next};
    (void)_PyMethodJit_BeEmitOp(
        be, _PyJIT_OP_mem_Store16, _PyJIT_REP_NONE, 0,
        (int64_t)offsetof(_PyFbHeader, counter.value_and_backoff), sa, 2);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = cont_bid;

    MJBlockEmit lbe;
    _PyMethodJit_BeInit(&lbe, m, low_bid, w, phase, NULL);
    _PyJitRef l_fb = _PyMethodJit_BeConst(&lbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)fb);
    _PyJitRef l_cur = _PyMethodJit_BeLoadU16At(
        &lbe, l_fb, (int64_t)offsetof(_PyFbHeader, counter.value_and_backoff));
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
static inline void
be_emit_dec_reftotal(MJBlockEmit *be)
{
#ifdef Py_REF_DEBUG
    _PyJitRef interp = _PyMethodJit_BeLoadAtOff(
        be, _PyMethodJit_BeThread(be),
        (int64_t)offsetof(PyThreadState, interp), _PyJIT_REP_PTR);
    int64_t off = (int64_t)offsetof(PyInterpreterState, object_state.reftotal);
    _PyJitRef tot = _PyMethodJit_BeLoadAtOff(be, interp, off, _PyJIT_REP_I64);
    _PyJitRef next = be_arith_i64(be, _PyJIT_OP_arith_Sub, tot,
                                  _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreAtOff(be, interp, off, next);
#else
    (void)be;
#endif
}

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

    static_assert(offsetof(PyObject, ob_refcnt_full) == 0,
                  "tuple2 recycle expects ob_refcnt_full at offset 0");
    static_assert(offsetof(PyObject, ob_refcnt) == 0,
                  "tuple2 recycle expects ob_refcnt at offset 0");
    static_assert(sizeof(((struct _Py_freelist *)0)->size) == 8,
                  "tuple2 recycle expects 8-byte _Py_freelist.size");

    _PyJitRef rc = _PyMethodJit_BeLoadU32At(
        be, obj, (int64_t)offsetof(PyObject, ob_refcnt));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, rc,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1),
                     slow_pub_bid) < 0) {
        return -1;
    }
    _PyJitRef tracer_addr = _PyMethodJit_BeConst(
        be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&_PyRuntime.ref_tracer.tracer_func);
    _PyJitRef tracer = _PyMethodJit_BeLoadAtOff(be, tracer_addr, 0, _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tracer,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                     slow_pub_bid) < 0) {
        return -1;
    }
    _PyJitRef fls = _PyMethodJit_BeLoadAtOff(
        be, _PyMethodJit_BeThread(be),
        (int64_t)offsetof(PyThreadState, freelists), _PyJIT_REP_PTR);
    const size_t fl_offset = offsetof(struct _Py_freelists, tuples[1]);
    int64_t head_off = (int64_t)(fl_offset + offsetof(struct _Py_freelist, freelist));
    int64_t size_off = (int64_t)(fl_offset + offsetof(struct _Py_freelist, size));
    _PyJitRef fl_sz = _PyMethodJit_BeLoadAtOff(be, fls, size_off, _PyJIT_REP_I64);
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, fl_sz,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)Py_tuple_MAXFREELIST),
                     slow_pub_bid) < 0) {
        return -1;
    }

    /* Commit: steal ob_item[0..1], clear src_slot, push tuple to tuples[1]. */
    _PyJitRef elem0 = _PyMethodJit_BeLoadAtOff(
        be, obj, (int64_t)offsetof(PyTupleObject, ob_item), _PyJIT_REP_WORD);
    _PyJitRef elem1 = _PyMethodJit_BeLoadAtOff(
        be, obj, (int64_t)(offsetof(PyTupleObject, ob_item) + sizeof(PyValue)),
        _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreHome(be, src_slot,
                             _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));

    _PyJitRef head = _PyMethodJit_BeLoadAtOff(be, fls, head_off, _PyJIT_REP_PTR);
    /* Writing head at offset 0 links the freelist AND zeroes ob_flags (bytes
     * 6..7 = 0 for canonical pointers, clearing _Py_OBJ_HAVE_GC so GC skips
     * freelist blocks; ob_gc_bits at byte 5 is overwritten by head and cleared
     * when the tuple is popped and re-initialized). */
    _PyMethodJit_BeStoreAtOff(be, obj, 0, head);
    _PyMethodJit_BeStoreAtOff(be, fls, head_off, obj);
    _PyJitRef fl_sz1 = be_arith_i64(be, _PyJIT_OP_arith_Add, fl_sz,
                                    _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreAtOff(be, fls, size_off, fl_sz1);
    /* Stealing elem0/elem1 leaves their refcounts unchanged and drops obj's
     * sole refcount by 1. */
    be_emit_dec_reftotal(be);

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
    _PyJitRef eptr;
    if (h0 == ROP_HANDLER_ForIter_List) {
        _PyJitRef items = _PyMethodJit_BeLoadAtOff(
            &fbe, recv_obj, (int64_t)offsetof(PyListObject, ob_item), _PyJIT_REP_PTR);
        eptr = be_ptr_at_indexed_off(&fbe, items, idx, 3, 0);
    }
    else {
        eptr = be_ptr_at_indexed_off(
            &fbe, recv_obj, idx, 3, (int64_t)offsetof(PyTupleObject, ob_item));
    }
    _PyJitRef elem = _PyMethodJit_BeLoadAtOff(&fbe, eptr, 0, _PyJIT_REP_WORD);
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
    _PyJitRef e0 = _PyMethodJit_BeLoadAtOff(
        &fbe, tup, (int64_t)offsetof(PyTupleObject, ob_item), _PyJIT_REP_WORD);
    _PyJitRef e1 = _PyMethodJit_BeLoadAtOff(
        &fbe, tup, (int64_t)(offsetof(PyTupleObject, ob_item) + sizeof(PyValue)),
        _PyJIT_REP_WORD);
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

    /* Probe 0 of PySetObject->table for exact PyUnicodeObject with cached hash,
     * preceded by the dynamic 1-char ASCII bitmap check (SET_ASCII_MASK128 /
     * SET_ASCII_MASK64 in PySetObject.ob_flags) which has zero collisions. */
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
    _PyJitRef so = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, container);

    MJBlockEmit pbe_storage;
    MJBlockEmit *pbe = be;
    _PyJitRef p_ko = ko;
    _PyJitRef p_so = so;
    _PyJitRef p_item = item;

#if SIZEOF_VOID_P > 4 && defined(_Py_COMPACT_ASCII_OBJECT)
    {
        int32_t ascii_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t mask128_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t mask64_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t probe0_bid = _PyMethodJit_NewBlock(m, -1, 0);
        if (ascii_bid < 0 || mask128_bid < 0 || mask64_bid < 0 || probe0_bid < 0) {
            return -1;
        }
        int16_t so_slot = special_alloc_tpl(m, next_slot);
        int16_t ko_slot = special_alloc_tpl(m, next_slot);
        int16_t sflags_slot = special_alloc_tpl(m, next_slot);
        int16_t ch_slot = special_alloc_tpl(m, next_slot);
        _PyMethodJit_BeStoreTpl(be, (uint16_t)so_slot, so);
        _PyMethodJit_BeStoreTpl(be, (uint16_t)ko_slot, ko);
        _PyJitRef sflags = _PyMethodJit_BeLoadU16At(
            be, so, (int64_t)offsetof(PyObject, ob_flags));
        _PyMethodJit_BeStoreTpl(be, (uint16_t)sflags_slot, sflags);
        _PyJitRef ready_bit = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
            sflags, _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                         (int64_t)(2u << _Py_SET_ASCII_STATE_SHIFT)));
        _PyJitRef is_ready = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
            ready_bit, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
        be_block(be)->term = MJ_TERM_BRANCH;
        be_block(be)->u.branch.cond = is_ready;
        be_block(be)->succ[0] = ascii_bid;
        be_block(be)->succ[1] = probe0_bid;

        /* Dynamic ASCII bitmap path: every element in the set is 1-char
         * compact ASCII, so any exact str with len != 1 or non-ASCII is
         * guaranteed absent (-> no_bid). */
        MJBlockEmit abe;
        _PyMethodJit_BeInit(&abe, m, ascii_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef ako = _PyMethodJit_BeLoadTpl(&abe, (uint16_t)ko_slot, _PyJIT_REP_PTR);
        _PyJitRef len = _PyMethodJit_BeLoadAtOff(
            &abe, ako, (int64_t)offsetof(PyASCIIObject, length), _PyJIT_REP_I64);
        _PyJitRef len1 = _PyMethodJit_BeEmitBinop(
            &abe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            len, _PyMethodJit_BeConst(&abe, _PyJIT_REP_I64, 1));
        if (_PyMethodJit_BeEmitGuard(&abe, len1, no_bid) < 0) {
            return -1;
        }
        _PyJitRef kflags = _PyMethodJit_BeLoadU16At(
            &abe, ako, (int64_t)offsetof(PyASCIIObject, ob_base.ob_flags));
        _PyJitRef kmasked = _PyMethodJit_BeEmitBinop(
            &abe, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
            kflags, _PyMethodJit_BeConst(&abe, _PyJIT_REP_I64, _PyUnicode_STATE_COMPACT_ASCII_MASK));
        _PyJitRef is_ca = _PyMethodJit_BeEmitBinop(
            &abe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            kmasked, _PyMethodJit_BeConst(&abe, _PyJIT_REP_I64, _PyUnicode_STATE_COMPACT_ASCII_MASK));
        if (_PyMethodJit_BeEmitGuard(&abe, is_ca, no_bid) < 0) {
            return -1;
        }
        _PyJitRef ch = _PyMethodJit_BeLoadU8At(&abe, ako, (int64_t)sizeof(PyASCIIObject));
        _PyMethodJit_BeStoreTpl(&abe, (uint16_t)ch_slot, ch);
        _PyJitRef asf = _PyMethodJit_BeLoadTpl(&abe, (uint16_t)sflags_slot, _PyJIT_REP_I64);
        _PyJitRef state = _PyMethodJit_BeEmitBinop(
            &abe, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
            asf, _PyMethodJit_BeConst(&abe, _PyJIT_REP_I64, _Py_SET_ASCII_STATE_MASK));
        _PyJitRef is_m128 = _PyMethodJit_BeEmitBinop(
            &abe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            state, _PyMethodJit_BeConst(&abe, _PyJIT_REP_I64,
                                        (int64_t)(3u << _Py_SET_ASCII_STATE_SHIFT)));
        be_block(&abe)->term = MJ_TERM_BRANCH;
        be_block(&abe)->u.branch.cond = is_m128;
        be_block(&abe)->succ[0] = mask128_bid;
        be_block(&abe)->succ[1] = mask64_bid;

        /* MASK128: 128-bit bitmap in so->smalltable[0] (2 uint64_t words) */
        MJBlockEmit m128be;
        _PyMethodJit_BeInit(&m128be, m, mask128_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef m128_so = _PyMethodJit_BeLoadTpl(&m128be, (uint16_t)so_slot, _PyJIT_REP_PTR);
        _PyJitRef m128_ch = _PyMethodJit_BeLoadTpl(&m128be, (uint16_t)ch_slot, _PyJIT_REP_I64);
        _PyJitRef widx = _PyMethodJit_BeEmitBinop(
            &m128be, _PyJIT_OP_arith_Shr, _PyJIT_REP_I64,
            m128_ch, _PyMethodJit_BeConst(&m128be, _PyJIT_REP_I64, 6));
        _PyJitRef wptr = be_ptr_at_indexed_off(
            &m128be, m128_so, widx, 3, (int64_t)offsetof(PySetObject, smalltable));
        _PyJitRef word = _PyMethodJit_BeLoadAtOff(&m128be, wptr, 0, _PyJIT_REP_I64);
        _PyJitRef bit = _PyMethodJit_BeEmitBinop(
            &m128be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
            m128_ch, _PyMethodJit_BeConst(&m128be, _PyJIT_REP_I64, 63));
        _PyJitRef hit128 = be_test_bit_in_mask(&m128be, bit, word);
        be_block(&m128be)->term = MJ_TERM_BRANCH;
        be_block(&m128be)->u.branch.cond = hit128;
        be_block(&m128be)->succ[0] = yes_bid;
        be_block(&m128be)->succ[1] = no_bid;

        /* MASK64 (cold): 64-bit bitmap in so->finger */
        MJBlockEmit m64be;
        _PyMethodJit_BeInit(&m64be, m, mask64_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef m64_ch = _PyMethodJit_BeLoadTpl(&m64be, (uint16_t)ch_slot, _PyJIT_REP_I64);
        _PyJitRef lo64 = _PyMethodJit_BeEmitBinop(
            &m64be, _PyJIT_OP_arith_LtU, _PyJIT_REP_BOOL,
            m64_ch, _PyMethodJit_BeConst(&m64be, _PyJIT_REP_I64, 64));
        if (_PyMethodJit_BeEmitGuard(&m64be, lo64, no_bid) < 0) {
            return -1;
        }
        _PyJitRef m64_so = _PyMethodJit_BeLoadTpl(&m64be, (uint16_t)so_slot, _PyJIT_REP_PTR);
        _PyJitRef finger = _PyMethodJit_BeLoadAtOff(
            &m64be, m64_so, (int64_t)offsetof(PySetObject, finger), _PyJIT_REP_I64);
        _PyJitRef hit64 = be_test_bit_in_mask(&m64be, m64_ch, finger);
        be_block(&m64be)->term = MJ_TERM_BRANCH;
        be_block(&m64be)->u.branch.cond = hit64;
        be_block(&m64be)->succ[0] = yes_bid;
        be_block(&m64be)->succ[1] = no_bid;

        _PyMethodJit_BeInit(&pbe_storage, m, probe0_bid, site->py_word, be->frame_phase, NULL);
        pbe = &pbe_storage;
        p_ko = _PyMethodJit_BeLoadTpl(pbe, (uint16_t)ko_slot, _PyJIT_REP_PTR);
        p_so = _PyMethodJit_BeLoadTpl(pbe, (uint16_t)so_slot, _PyJIT_REP_PTR);
        p_item = site_load_slot(site, pbe, item_slot);
    }
#endif

    _PyJitRef hash = _PyMethodJit_BeLoadAtOff(
        pbe, p_ko, (int64_t)offsetof(PyASCIIObject, hash), _PyJIT_REP_I64);
    _PyJitRef has_hash = _PyMethodJit_BeEmitBinop(
        pbe, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        hash, _PyMethodJit_BeConst(pbe, _PyJIT_REP_I64, -1));
    if (_PyMethodJit_BeEmitGuard(pbe, has_hash, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef mask = _PyMethodJit_BeLoadAtOff(
        pbe, p_so, (int64_t)offsetof(PySetObject, mask), _PyJIT_REP_I64);
    _PyJitRef table = _PyMethodJit_BeLoadAtOff(
        pbe, p_so, (int64_t)offsetof(PySetObject, table), _PyJIT_REP_PTR);
    _PyJitRef idx = _PyMethodJit_BeEmitBinop(
        pbe, _PyJIT_OP_arith_And, _PyJIT_REP_I64, hash, mask);
    _PyJitRef eptr = be_ptr_at_indexed_off(pbe, table, idx, 4, 0);
    _PyJitRef ekey = _PyMethodJit_BeLoadAtOff(
        pbe, eptr, (int64_t)offsetof(setentry, key), _PyJIT_REP_WORD);
    int16_t ekey_slot = special_alloc_tpl(m, next_slot);
    _PyMethodJit_BeStoreTpl(pbe, (uint16_t)ekey_slot, ekey);
    _PyJitRef hit = _PyMethodJit_BeEmitBinop(
        pbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, ekey, p_item);
    be_block(pbe)->term = MJ_TERM_BRANCH;
    be_block(pbe)->u.branch.cond = hit;
    be_block(pbe)->succ[0] = yes_bid;
    be_block(pbe)->succ[1] = miss0_bid;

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
    }
    _PyJitRef keys = _PyMethodJit_BeLoadAtOff(
        be, do_, (int64_t)offsetof(PyDictObject, ma_keys), _PyJIT_REP_PTR);
    if (!skip_header_guards) {
        _PyJitRef dk_kind = _PyMethodJit_BeLoadU8At(
            be, keys, (int64_t)offsetof(PyDictKeysObject, dk_kind));
        int want_kind = is_general ? DICT_KEYS_GENERAL : DICT_KEYS_UNICODE;
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, dk_kind,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)want_kind),
                         fb) < 0) {
            return -1;
        }
    }
    _PyJitRef log2 = _PyMethodJit_BeLoadU8At(
        be, keys, (int64_t)offsetof(PyDictKeysObject, dk_log2_size));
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
    _PyJitRef keys = _PyMethodJit_BeLoadAtOff(
        &wbe, do_, (int64_t)offsetof(PyDictObject, ma_keys), _PyJIT_REP_PTR);
    _PyJitRef log2 = _PyMethodJit_BeLoadU8At(
        &wbe, keys, (int64_t)offsetof(PyDictKeysObject, dk_log2_size));
    if (be_guard_cmp(&wbe, _PyJIT_OP_arith_LtU, log2,
                     _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, 32), fb) < 0) {
        return -1;
    }
    _PyJitRef hash = (const_hash != -1)
        ? _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, (int64_t)const_hash)
        : _PyMethodJit_BeLoadAtOff(&wbe, ko, (int64_t)offsetof(PyASCIIObject, hash),
                                   _PyJIT_REP_I64);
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
    _PyJitRef entry_bytes = be_arith_i64(
        &wbe, _PyJIT_OP_arith_Shl, ix,
        _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, 4));
    _PyJitRef ep_off = be_arith_i64(&wbe, _PyJIT_OP_arith_Add, idx_bytes, entry_bytes);
    _PyJitRef ep_base = _PyMethodJit_BeEmitBinop(
        &wbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, keys, ep_off);
    int64_t key_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices) +
                       (int64_t)offsetof(PyDictUnicodeEntry, me_key);
    int64_t val_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices) +
                       (int64_t)offsetof(PyDictUnicodeEntry, me_value);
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
    _PyJitRef d = site_load_slot(spec->site, &wbe, spec->dict_slot);
    _PyJitRef k = site_load_slot(spec->site, &wbe, spec->key_slot);
    _PyJitRef v = spec->val_slot >= 0
        ? site_load_slot(spec->site, &wbe, spec->val_slot) : _PyJIT_NO_REF;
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
     * and out-of-line pointer-hashed object (GENERAL, 1B idx on GET/CONTAINS).
     * Keeping wide/int/ptr blocks cold preserves tight hot L1i density for
     * small str-keyed dicts while staying 100% inline (0 C calls). */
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

    /* Hot block: exact str -> DICT_KEYS_UNICODE (u8 -> u16 -> u32) */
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
    };
    if (_PyMethodSpecial_EmitDictProbe0(be, &spec, args[0], args[1], args[2],
                                  kkind, const_ko, const_hash) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

/* Shared inline store of a PyValue into an exact PyListObject when
 * ob_size < allocated; jumps to grow_bid when reallocation is needed.
 * When dup_item is non-zero, dups item AFTER the capacity guard so the
 * fallback path borrows untouched homes. */
int
_PyMethodSpecial_EmitListAppendStore(MJBlockEmit *be, _PyJitRef lo, _PyJitRef item,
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
    if (_PyMethodSpecial_EmitListAppendStore(be, lo, args[1], 0, fallback_bid) < 0) {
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
                        op == _PyJIT_OP_obj_ExactSequence ||
#ifndef Py_GIL_DISABLED
                        op == _PyJIT_OP_obj_ExactRangeIter ||
#endif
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
    return be_emit_ascii_singleton_from_code(be, ch);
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
    _PyJitRef uidx = _PyMethodJit_BeEmitUnary(
        &ube, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, uk);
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
    _PyJitRef res = be_emit_ascii_char_word(be, so, args[1]);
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
     * _PyMethodPass_LowerTuple(). */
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

/* ---- r12-direct freelist + mimalloc pages_free_direct fast pop --------- */

#if defined(WITH_MIMALLOC) && \
    !defined(Py_TRACE_REFS) && defined(_Py_NO_GC_HEAD) && \
    !defined(MI_ENCODE_FREELIST) && !MI_PADDING && !MI_DEBUG && \
    !MI_STAT && !MI_SECURE && !MI_GUARDED && !MI_TRACK_ENABLED && !MI_TSAN
#  define MJ_CAN_INLINE_MI_HEAP 1
#else
#  define MJ_CAN_INLINE_MI_HEAP 0
#endif

static inline void
be_store_u32_at(MJBlockEmit *be, _PyJitRef base, int64_t byte_off, _PyJitRef val)
{
    _PyJitRef args[2] = {base, val};
    (void)_PyMethodJit_BeEmitOp(be, _PyJIT_OP_mem_Store32, _PyJIT_REP_NONE,
                                0, byte_off, args, 2);
}

int
_PyMethodSpecial_EmitFreelistOrMiHeapPop(MJMethod *m, uint32_t py_word,
                                         MJFramePhase phase, MJBlockEmit *be,
                                         size_t fl_offset, int heap_id,
                                         size_t alloc_bytes, int is_gc,
                                         int16_t obj_slot, int32_t init_bid,
                                         int32_t slow_bid)
{
    int32_t empty_bid = slow_bid;
#if MJ_CAN_INLINE_MI_HEAP
    size_t wsize = (alloc_bytes + sizeof(uintptr_t) - 1) / sizeof(uintptr_t);
    if (m->tier != MJ_TIER_BASELINE &&
        alloc_bytes > 0 && alloc_bytes <= MI_SMALL_SIZE_MAX &&
        wsize < MI_PAGES_DIRECT && heap_id >= 0 &&
        heap_id < _Py_MIMALLOC_HEAP_COUNT)
    {
        static_assert(offsetof(_PyThreadStateImpl, base) == 0,
                      "r12 mi_heap pop requires _PyThreadStateImpl.base at 0");
        static_assert(sizeof(((mi_page_t *)0)->used) == 2,
                      "r12 mi_heap pop expects 16-bit mi_page_t.used");
        static_assert(offsetof(mi_block_t, next) == 0 &&
                      sizeof(mi_encoded_t) == 8,
                      "r12 mi_heap pop expects 64-bit mi_block_t.next at 0");
        static_assert(sizeof(((struct gc_generation *)0)->count) == 4 &&
                      sizeof(((struct gc_generation *)0)->threshold) == 4,
                      "r12 mi_heap GC link expects 32-bit gen0 count/threshold");
        empty_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (empty_bid < 0) {
            return -1;
        }
        MJBlockEmit mbe;
        _PyMethodJit_BeInit(&mbe, m, empty_bid, py_word, phase, NULL);
        _PyJitRef tstate = _PyMethodJit_BeThread(&mbe);

        /* Guard default mimalloc object allocator (catches PYTHONMALLOC=debug,
         * tracemalloc, and custom PyMem_SetAllocator hooks) and ref tracer. */
        _PyJitRef alloc_slot = _PyMethodJit_BeConst(
            &mbe, _PyJIT_REP_PTR,
            (int64_t)(uintptr_t)&_PyRuntime.allocators.standard.obj.malloc);
        _PyJitRef cur_alloc = _PyMethodJit_BeLoadAtOff(
            &mbe, alloc_slot, 0, _PyJIT_REP_PTR);
        if (be_guard_cmp(&mbe, _PyJIT_OP_arith_Eq, cur_alloc,
                         _PyMethodJit_BeConst(&mbe, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)_PyObject_MiMalloc),
                         slow_bid) < 0) {
            return -1;
        }
        _PyJitRef tracer_addr = _PyMethodJit_BeConst(
            &mbe, _PyJIT_REP_PTR,
            (int64_t)(uintptr_t)&_PyRuntime.ref_tracer.tracer_func);
        _PyJitRef tracer = _PyMethodJit_BeLoadAtOff(
            &mbe, tracer_addr, 0, _PyJIT_REP_PTR);
        if (be_guard_cmp(&mbe, _PyJIT_OP_arith_Eq, tracer,
                         _PyMethodJit_BeConst(&mbe, _PyJIT_REP_PTR, 0),
                         slow_bid) < 0) {
            return -1;
        }
        _PyJitRef mi_init = _PyMethodJit_BeLoadU32At(
            &mbe, tstate,
            (int64_t)offsetof(_PyThreadStateImpl, mimalloc.initialized));
        if (be_guard_cmp(&mbe, _PyJIT_OP_arith_Ne, mi_init,
                         _PyMethodJit_BeConst(&mbe, _PyJIT_REP_I64, 0),
                         slow_bid) < 0) {
            return -1;
        }

        int64_t page_off =
            (int64_t)offsetof(_PyThreadStateImpl, mimalloc.heaps) +
            (int64_t)heap_id * (int64_t)sizeof(mi_heap_t) +
            (int64_t)offsetof(mi_heap_t, pages_free_direct) +
            (int64_t)wsize * (int64_t)sizeof(mi_page_t *);
        _PyJitRef page = _PyMethodJit_BeLoadAtOff(
            &mbe, tstate, page_off, _PyJIT_REP_PTR);
        if (be_guard_cmp(&mbe, _PyJIT_OP_arith_Ne, page,
                         _PyMethodJit_BeConst(&mbe, _PyJIT_REP_PTR, 0),
                         slow_bid) < 0) {
            return -1;
        }
        _PyJitRef block = _PyMethodJit_BeLoadAtOff(
            &mbe, page, (int64_t)offsetof(mi_page_t, free), _PyJIT_REP_PTR);
        if (be_guard_cmp(&mbe, _PyJIT_OP_arith_Ne, block,
                         _PyMethodJit_BeConst(&mbe, _PyJIT_REP_PTR, 0),
                         slow_bid) < 0) {
            return -1;
        }

        /* Mirror _PyObject_GC_Link before mutating page->free: guard
         * 0 <= count < threshold < 0x80000000 so count + 1 <= threshold. */
        if (is_gc) {
            _PyJitRef interp = _PyMethodJit_BeLoadAtOff(
                &mbe, tstate, (int64_t)offsetof(PyThreadState, interp),
                _PyJIT_REP_PTR);
            int64_t cnt_off = (int64_t)offsetof(
                PyInterpreterState, gc.generations[0].count);
            int64_t thr_off = (int64_t)offsetof(
                PyInterpreterState, gc.generations[0].threshold);
            _PyJitRef thr = _PyMethodJit_BeLoadU32At(&mbe, interp, thr_off);
            if (be_guard_cmp(&mbe, _PyJIT_OP_arith_LtU, thr,
                             _PyMethodJit_BeConst(&mbe, _PyJIT_REP_I64,
                                                  (int64_t)0x80000000u),
                             slow_bid) < 0) {
                return -1;
            }
            _PyJitRef cnt = _PyMethodJit_BeLoadU32At(&mbe, interp, cnt_off);
            if (be_guard_cmp(&mbe, _PyJIT_OP_arith_LtU, cnt, thr,
                             slow_bid) < 0) {
                return -1;
            }
            _PyJitRef cnt1 = be_arith_i64(
                &mbe, _PyJIT_OP_arith_Add, cnt,
                _PyMethodJit_BeConst(&mbe, _PyJIT_REP_I64, 1));
            be_store_u32_at(&mbe, interp, cnt_off, cnt1);
        }

        /* Commit mimalloc fast pop: page->free = block->next; page->used++; */
        _PyJitRef next = _PyMethodJit_BeLoadAtOff(&mbe, block, 0, _PyJIT_REP_PTR);
        _PyMethodJit_BeStoreAtOff(
            &mbe, page, (int64_t)offsetof(mi_page_t, free), next);
        _PyJitRef used = _PyMethodJit_BeLoadU16At(
            &mbe, page, (int64_t)offsetof(mi_page_t, used));
        _PyJitRef used1 = be_arith_i64(
            &mbe, _PyJIT_OP_arith_Add, used,
            _PyMethodJit_BeConst(&mbe, _PyJIT_REP_I64, 1));
        _PyJitRef st_args[2] = {page, used1};
        (void)_PyMethodJit_BeEmitOp(
            &mbe, _PyJIT_OP_mem_Store16, _PyJIT_REP_NONE, 0,
            (int64_t)offsetof(mi_page_t, used), st_args, 2);
        be_emit_inc_reftotal(&mbe);
        _PyMethodJit_BeStoreTpl(&mbe, (uint16_t)obj_slot, block);
        be_block(&mbe)->term = MJ_TERM_JUMP;
        be_block(&mbe)->succ[0] = init_bid;
    }
#else
    (void)py_word; (void)phase; (void)heap_id; (void)alloc_bytes; (void)is_gc;
#endif

    /* Fast path: pop from tstate->freelists + fl_offset; on empty freelist
     * fall into empty_bid (mi_heap pop or slow_bid), on active ref tracer
     * jump directly to slow_bid. */
    _PyJitRef fls = _PyMethodJit_BeLoadAtOff(
        be, _PyMethodJit_BeThread(be),
        (int64_t)offsetof(PyThreadState, freelists), _PyJIT_REP_PTR);
    int64_t head_off = (int64_t)(fl_offset + offsetof(struct _Py_freelist, freelist));
    int64_t size_off = (int64_t)(fl_offset + offsetof(struct _Py_freelist, size));
    _PyJitRef head = _PyMethodJit_BeLoadAtOff(be, fls, head_off, _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, head,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                     empty_bid) < 0) {
        return -1;
    }
    _PyJitRef fl_tracer_addr = _PyMethodJit_BeConst(
        be, _PyJIT_REP_PTR,
        (int64_t)(uintptr_t)&_PyRuntime.ref_tracer.tracer_func);
    _PyJitRef fl_tracer = _PyMethodJit_BeLoadAtOff(
        be, fl_tracer_addr, 0, _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, fl_tracer,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                     slow_bid) < 0) {
        return -1;
    }
    _PyJitRef fl_next = _PyMethodJit_BeLoadAtOff(be, head, 0, _PyJIT_REP_PTR);
    _PyMethodJit_BeStoreAtOff(be, fls, head_off, fl_next);
    _PyJitRef sz = _PyMethodJit_BeLoadAtOff(be, fls, size_off, _PyJIT_REP_I64);
    _PyJitRef sz1 = be_arith_i64(
        be, _PyJIT_OP_arith_Sub, sz,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreAtOff(be, fls, size_off, sz1);
    be_emit_inc_reftotal(be);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)obj_slot, head);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = init_bid;
    return m->failed ? -1 : 0;
}

static int
try_inline_build_list(const MJInlineSite *site, uint16_t *next_slot,
                      MJBlockEmit *be, const _PyJitRef *args,
                      int32_t ok_bid, int16_t ok_pslot, int32_t err_bid)
{
    static_assert(sizeof(PyListObject) % sizeof(PyValue) == 0,
                  "inline embedded list expects PyValue-aligned PyListObject");
    static_assert(offsetof(PyObject, ob_refcnt) == 0,
                  "inline embedded list expects ob_refcnt at offset 0");
    static_assert(offsetof(PyObject, ob_flags) == 6,
                  "inline embedded list expects ob_flags at offset 6");
    static_assert(sizeof(((PyObject *)0)->ob_refcnt_full) == 8,
                  "inline embedded list expects 8-byte ob_refcnt_full");
    if (!mj_can_inline_freelist_alloc() || ok_pslot < 0 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 8) {
        return 0;
    }
    const _PyJitIR *ir = be_block(be)->ir;
    if (args[1] >= ir->nins || ir->ins[args[1]].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    int64_t n = ir->ins[args[1]].imm;
    if (n < 0 || n > _Py_LIST_EMBEDDED_CAPACITY) {
        return 0;
    }
    MJMethod *m = site->m;
    int16_t items_slot = -1;
    if (n > 0) {
        items_slot = special_alloc_tpl(m, next_slot);
        _PyMethodJit_BeStoreTpl(be, (uint16_t)items_slot, args[0]);
    }
    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (slow_bid < 0 || init_bid < 0) {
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

    size_t emb_bytes = sizeof(PyListObject) +
                       _Py_LIST_EMBEDDED_CAPACITY * sizeof(PyValue);
    if (_PyMethodSpecial_EmitFreelistOrMiHeapPop(
            m, site->py_word, be->frame_phase, be,
            offsetof(struct _Py_freelists, embedded_lists),
            (int)_Py_MIMALLOC_HEAP_GC, emb_bytes, 1,
            ok_pslot, init_bid, slow_bid) < 0) {
        return -1;
    }

    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, init_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef emb = _PyMethodJit_BeLoadTpl(&ibe, (uint16_t)ok_pslot, _PyJIT_REP_PTR);
    int64_t rc_full = (int64_t)1 |
                      ((int64_t)(_Py_OBJ_HAVE_GC | _Py_OBJ_LIST_EMBEDDED) << 48);
    _PyMethodJit_BeStoreAtOff(
        &ibe, emb, (int64_t)offsetof(PyObject, ob_refcnt_full),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, rc_full));
    _PyMethodJit_BeStoreAtOff(
        &ibe, emb, (int64_t)offsetof(PyObject, ob_type),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyList_Type));
    _PyMethodJit_BeStoreAtOff(
        &ibe, emb, (int64_t)offsetof(PyVarObject, ob_size),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, n));
    _PyJitRef inline_items = _PyMethodJit_BeEmitBinop(
        &ibe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, emb,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)sizeof(PyListObject)));
    _PyMethodJit_BeStoreAtOff(
        &ibe, emb, (int64_t)offsetof(PyListObject, ob_item), inline_items);
    _PyMethodJit_BeStoreAtOff(
        &ibe, emb, (int64_t)offsetof(PyListObject, allocated),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, _Py_LIST_EMBEDDED_CAPACITY));
    if (n > 0) {
        _PyJitRef src_items = _PyMethodJit_BeLoadTpl(
            &ibe, (uint16_t)items_slot, _PyJIT_REP_PTR);
        for (int64_t k = 0; k < n; k++) {
            int64_t src_off = k * (int64_t)sizeof(PyValue);
            int64_t dst_off = (int64_t)sizeof(PyListObject) + src_off;
            _PyJitRef v = _PyMethodJit_BeLoadAtOff(&ibe, src_items, src_off, _PyJIT_REP_WORD);
            _PyMethodJit_BeStoreAtOff(&ibe, emb, dst_off, v);
        }
    }
    if (be_emit_gc_track_fresh_to(&ibe, emb, (uint16_t)ok_pslot, ok_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

/* Inline empty `{}` allocation (obj.BuildMap with count == 0) via
 * r12->freelists->dicts with mi_heap GC fallback. */
static int
try_inline_build_map_empty(const MJInlineSite *site, MJBlockEmit *be,
                           const _PyJitRef *args, int32_t ok_bid,
                           int16_t ok_pslot, int32_t err_bid)
{
    if (!mj_can_inline_freelist_alloc() || ok_pslot < 0 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 8) {
        return 0;
    }
    const _PyJitIR *ir = be_block(be)->ir;
    if (args[1] >= ir->nins || ir->ins[args[1]].op != _PyJIT_OP_trace_Const ||
        ir->ins[args[1]].imm != 0) {
        return 0;
    }
    PyDictKeysObject *empty_keys = _PyDict_EmptyKeys();
    MJMethod *m = site->m;
    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (slow_bid < 0 || init_bid < 0) {
        return -1;
    }
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *sb = &m->blocks[slow_bid];
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = _PyJIT_OP_obj_BuildMap;
    sb->u.cases.call_nargs = 2;
    sb->u.cases.ncases = 2;
    sb->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_BuildMap);
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    sb->u.cases.call_args[0] = _PyMethodJit_BeConst(&sbe, _PyJIT_REP_PTR, 0);
    sb->u.cases.call_args[1] = _PyMethodJit_BeConst(&sbe, _PyJIT_REP_SIZE, 0);
    sb->succ[0] = ok_bid;
    sb->succ[1] = err_bid;
    sb->u.cases.payload_slot[0] = ok_pslot;
    sb->u.cases.payload_slot[1] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;

    if (_PyMethodSpecial_EmitFreelistOrMiHeapPop(
            m, site->py_word, be->frame_phase, be,
            offsetof(struct _Py_freelists, dicts),
            (int)_Py_MIMALLOC_HEAP_GC, sizeof(PyDictObject), 1,
            ok_pslot, init_bid, slow_bid) < 0) {
        return -1;
    }

    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, init_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef mp = _PyMethodJit_BeLoadTpl(&ibe, (uint16_t)ok_pslot, _PyJIT_REP_PTR);
    int64_t rc_full = (int64_t)1 | ((int64_t)_Py_OBJ_HAVE_GC << 48);
    _PyJitRef zero = _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, 0);
    _PyMethodJit_BeStoreAtOff(
        &ibe, mp, (int64_t)offsetof(PyObject, ob_refcnt_full),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, rc_full));
    _PyMethodJit_BeStoreAtOff(
        &ibe, mp, (int64_t)offsetof(PyObject, ob_type),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyDict_Type));
    _PyMethodJit_BeStoreAtOff(
        &ibe, mp, (int64_t)offsetof(PyDictObject, ma_used), zero);
    _PyMethodJit_BeStoreAtOff(
        &ibe, mp, (int64_t)offsetof(PyDictObject, _ma_watcher_tag), zero);
    _PyMethodJit_BeStoreAtOff(
        &ibe, mp, (int64_t)offsetof(PyDictObject, ma_keys),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)empty_keys));
    _PyMethodJit_BeStoreAtOff(
        &ibe, mp, (int64_t)offsetof(PyDictObject, ma_values),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_PTR, 0));
    if (be_emit_gc_track_fresh_to(&ibe, mp, (uint16_t)ok_pslot, ok_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

/* Store a compile-time constant compact ASCII string (1..30 bytes) directly
 * into `dst` (at `base_off`) using immediate stores — zero extra blocks. */
static void
be_store_const_ascii_bytes(MJBlockEmit *be, _PyJitRef dst, int64_t base_off,
                           const uint8_t *src, Py_ssize_t len)
{
    Py_ssize_t pos = 0;
    while (len - pos >= 8) {
        uint64_t w;
        memcpy(&w, src + pos, 8);
        _PyMethodJit_BeStoreAtOff(be, dst, base_off + pos,
                                  _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)w));
        pos += 8;
    }
    if (len - pos >= 4) {
        uint32_t u;
        memcpy(&u, src + pos, 4);
        be_store_u32_at(be, dst, base_off + pos,
                        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)u));
        pos += 4;
    }
    while (pos < len) {
        _PyJitRef st[2] = {dst, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)src[pos])};
        (void)_PyMethodJit_BeEmitOp(be, _PyJIT_OP_mem_Store8, _PyJIT_REP_NONE,
                                    0, base_off + pos, st, 2);
        pos++;
    }
}

static inline void
be_store_u8_at(MJBlockEmit *be, _PyJitRef base, int64_t byte_off, _PyJitRef val)
{
    _PyJitRef args[2] = {base, val};
    (void)_PyMethodJit_BeEmitOp(be, _PyJIT_OP_mem_Store8, _PyJIT_REP_NONE,
                                0, byte_off, args, 2);
}

/* Emit a loop-free overlapping 8/4/1-byte copier for 1 <= len <= max_len
 * (max_len <= 30), never reading or writing outside [0, len). Terminates
 * `cur_be` and jumps to `cont_bid` on completion. */
static int
emit_copy_short_ascii_fast(MJMethod *m, uint32_t py_word, MJFramePhase phase,
                           MJBlockEmit *cur_be, _PyJitRef s0, _PyJitRef d0,
                           _PyJitRef len0, int16_t src_slot, int16_t dst_slot,
                           int16_t len_slot, Py_ssize_t max_len,
                           int32_t cont_bid)
{
    _PyMethodJit_BeStoreTpl(cur_be, (uint16_t)src_slot, s0);
    _PyMethodJit_BeStoreTpl(cur_be, (uint16_t)dst_slot, d0);
    _PyMethodJit_BeStoreTpl(cur_be, (uint16_t)len_slot, len0);

    int32_t lt8_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t lt4_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t ge8_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t gt16_bid = (max_len > 16) ? _PyMethodJit_NewBlock(m, -1, 1) : -1;
    if (lt8_bid < 0 || lt4_bid < 0 || ge8_bid < 0 ||
        (max_len > 16 && gt16_bid < 0)) {
        return -1;
    }

    _PyJitRef is_lt8 = be_cmp_bool(
        cur_be, _PyJIT_OP_arith_LtU, len0,
        _PyMethodJit_BeConst(cur_be, _PyJIT_REP_I64, 8));
    be_block(cur_be)->term = MJ_TERM_BRANCH;
    be_block(cur_be)->u.branch.cond = is_lt8;
    be_block(cur_be)->succ[0] = lt8_bid;
    be_block(cur_be)->succ[1] = ge8_bid;

    /* 4..7 bytes (overlapping two 32-bit loads/stores); guard < 4 -> lt4_bid */
    MJBlockEmit b4;
    _PyMethodJit_BeInit(&b4, m, lt8_bid, py_word, phase, NULL);
    _PyJitRef s4 = _PyMethodJit_BeLoadTpl(&b4, (uint16_t)src_slot, _PyJIT_REP_PTR);
    _PyJitRef d4 = _PyMethodJit_BeLoadTpl(&b4, (uint16_t)dst_slot, _PyJIT_REP_PTR);
    _PyJitRef l4 = _PyMethodJit_BeLoadTpl(&b4, (uint16_t)len_slot, _PyJIT_REP_I64);
    if (be_guard_cmp(&b4, _PyJIT_OP_arith_LtU,
                     _PyMethodJit_BeConst(&b4, _PyJIT_REP_I64, 3), l4,
                     lt4_bid) < 0) {
        return -1;
    }
    _PyJitRef off4 = be_arith_i64(&b4, _PyJIT_OP_arith_Sub, l4,
                                  _PyMethodJit_BeConst(&b4, _PyJIT_REP_I64, 4));
    _PyJitRef w0 = _PyMethodJit_BeLoadU32At(&b4, s4, 0);
    _PyJitRef w1 = _PyMethodJit_BeLoadU32At(
        &b4, _PyMethodJit_BeEmitBinop(&b4, _PyJIT_OP_obj_AddressAt,
                                      _PyJIT_REP_PTR, s4, off4), 0);
    be_store_u32_at(&b4, d4, 0, w0);
    be_store_u32_at(
        &b4, _PyMethodJit_BeEmitBinop(&b4, _PyJIT_OP_obj_AddressAt,
                                      _PyJIT_REP_PTR, d4, off4), 0, w1);
    be_block(&b4)->term = MJ_TERM_JUMP;
    be_block(&b4)->succ[0] = cont_bid;

    /* 1..3 bytes: copy [0], [len >> 1], [len - 1] */
    MJBlockEmit b1;
    _PyMethodJit_BeInit(&b1, m, lt4_bid, py_word, phase, NULL);
    _PyJitRef s1 = _PyMethodJit_BeLoadTpl(&b1, (uint16_t)src_slot, _PyJIT_REP_PTR);
    _PyJitRef d1 = _PyMethodJit_BeLoadTpl(&b1, (uint16_t)dst_slot, _PyJIT_REP_PTR);
    _PyJitRef l1 = _PyMethodJit_BeLoadTpl(&b1, (uint16_t)len_slot, _PyJIT_REP_I64);
    _PyJitRef mid = be_arith_i64(&b1, _PyJIT_OP_arith_Shr, l1,
                                 _PyMethodJit_BeConst(&b1, _PyJIT_REP_I64, 1));
    _PyJitRef lst = be_arith_i64(&b1, _PyJIT_OP_arith_Sub, l1,
                                 _PyMethodJit_BeConst(&b1, _PyJIT_REP_I64, 1));
    _PyJitRef c0 = _PyMethodJit_BeLoadU8At(&b1, s1, 0);
    _PyJitRef c1 = _PyMethodJit_BeLoadU8At(
        &b1, _PyMethodJit_BeEmitBinop(&b1, _PyJIT_OP_obj_AddressAt,
                                      _PyJIT_REP_PTR, s1, mid), 0);
    _PyJitRef c2 = _PyMethodJit_BeLoadU8At(
        &b1, _PyMethodJit_BeEmitBinop(&b1, _PyJIT_OP_obj_AddressAt,
                                      _PyJIT_REP_PTR, s1, lst), 0);
    be_store_u8_at(&b1, d1, 0, c0);
    be_store_u8_at(
        &b1, _PyMethodJit_BeEmitBinop(&b1, _PyJIT_OP_obj_AddressAt,
                                      _PyJIT_REP_PTR, d1, mid), 0, c1);
    be_store_u8_at(
        &b1, _PyMethodJit_BeEmitBinop(&b1, _PyJIT_OP_obj_AddressAt,
                                      _PyJIT_REP_PTR, d1, lst), 0, c2);
    be_block(&b1)->term = MJ_TERM_JUMP;
    be_block(&b1)->succ[0] = cont_bid;

    /* 8..16 bytes (two overlapping 64-bit loads/stores); >16 fills middle */
    MJBlockEmit b8;
    _PyMethodJit_BeInit(&b8, m, ge8_bid, py_word, phase, NULL);
    _PyJitRef s8 = _PyMethodJit_BeLoadTpl(&b8, (uint16_t)src_slot, _PyJIT_REP_PTR);
    _PyJitRef d8 = _PyMethodJit_BeLoadTpl(&b8, (uint16_t)dst_slot, _PyJIT_REP_PTR);
    _PyJitRef l8 = _PyMethodJit_BeLoadTpl(&b8, (uint16_t)len_slot, _PyJIT_REP_I64);
    _PyJitRef off8 = be_arith_i64(&b8, _PyJIT_OP_arith_Sub, l8,
                                  _PyMethodJit_BeConst(&b8, _PyJIT_REP_I64, 8));
    _PyJitRef q0 = _PyMethodJit_BeLoadAtOff(&b8, s8, 0, _PyJIT_REP_I64);
    _PyJitRef q1 = _PyMethodJit_BeLoadAtOff(
        &b8, _PyMethodJit_BeEmitBinop(&b8, _PyJIT_OP_obj_AddressAt,
                                      _PyJIT_REP_PTR, s8, off8),
        0, _PyJIT_REP_I64);
    _PyMethodJit_BeStoreAtOff(&b8, d8, 0, q0);
    _PyMethodJit_BeStoreAtOff(
        &b8, _PyMethodJit_BeEmitBinop(&b8, _PyJIT_OP_obj_AddressAt,
                                      _PyJIT_REP_PTR, d8, off8), 0, q1);
    if (max_len > 16) {
        if (be_guard_cmp(&b8, _PyJIT_OP_arith_LtU, l8,
                         _PyMethodJit_BeConst(&b8, _PyJIT_REP_I64, 17),
                         gt16_bid) < 0) {
            return -1;
        }
        MJBlockEmit b16;
        _PyMethodJit_BeInit(&b16, m, gt16_bid, py_word, phase, NULL);
        _PyJitRef s16 = _PyMethodJit_BeLoadTpl(&b16, (uint16_t)src_slot, _PyJIT_REP_PTR);
        _PyJitRef d16 = _PyMethodJit_BeLoadTpl(&b16, (uint16_t)dst_slot, _PyJIT_REP_PTR);
        _PyJitRef l16 = _PyMethodJit_BeLoadTpl(&b16, (uint16_t)len_slot, _PyJIT_REP_I64);
        _PyJitRef off16 = be_arith_i64(&b16, _PyJIT_OP_arith_Sub, l16,
                                       _PyMethodJit_BeConst(&b16, _PyJIT_REP_I64, 16));
        _PyJitRef q2 = _PyMethodJit_BeLoadAtOff(&b16, s16, 8, _PyJIT_REP_I64);
        _PyJitRef q3 = _PyMethodJit_BeLoadAtOff(
            &b16, _PyMethodJit_BeEmitBinop(&b16, _PyJIT_OP_obj_AddressAt,
                                           _PyJIT_REP_PTR, s16, off16),
            0, _PyJIT_REP_I64);
        _PyMethodJit_BeStoreAtOff(&b16, d16, 8, q2);
        _PyMethodJit_BeStoreAtOff(
            &b16, _PyMethodJit_BeEmitBinop(&b16, _PyJIT_OP_obj_AddressAt,
                                           _PyJIT_REP_PTR, d16, off16), 0, q3);
        be_block(&b16)->term = MJ_TERM_JUMP;
        be_block(&b16)->succ[0] = cont_bid;
    }
    be_block(&b8)->term = MJ_TERM_JUMP;
    be_block(&b8)->succ[0] = cont_bid;
    return m->failed ? -1 : 0;
}

static int
emit_concat_copy_body(const MJInlineSite *site, uint16_t *next_slot,
                      MJFramePhase phase, int32_t copy_bid,
                      int lhs_slot, int rhs_slot,
                      int lhs_const, PyObject *c1_obj, Py_ssize_t c1_len,
                      int rhs_const, PyObject *c2_obj, Py_ssize_t c2_len,
                      int16_t ok_pslot, int32_t ok_bid)
{
    MJMethod *m = site->m;
    MJBlockEmit cp;
    _PyMethodJit_BeInit(&cp, m, copy_bid, site->py_word, phase, NULL);
    _PyJitRef out = _PyMethodJit_BeLoadTpl(&cp, (uint16_t)ok_pslot, _PyJIT_REP_PTR);
    _PyJitRef cs1 = _PyMethodJit_BeEmitUnary(
        &cp, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &cp, lhs_slot));
    _PyJitRef cs2 = _PyMethodJit_BeEmitUnary(
        &cp, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &cp, rhs_slot));
    _PyJitRef cl1 = lhs_const
        ? _PyMethodJit_BeConst(&cp, _PyJIT_REP_I64, (int64_t)c1_len)
        : _PyMethodJit_BeLoadAtOff(&cp, cs1, (int64_t)offsetof(PyASCIIObject, length),
                                   _PyJIT_REP_I64);
    _PyJitRef cl2 = rhs_const
        ? _PyMethodJit_BeConst(&cp, _PyJIT_REP_I64, (int64_t)c2_len)
        : _PyMethodJit_BeLoadAtOff(&cp, cs2, (int64_t)offsetof(PyASCIIObject, length),
                                   _PyJIT_REP_I64);
    _PyJitRef ctot = be_arith_i64(&cp, _PyJIT_OP_arith_Add, cl1, cl2);
    _PyMethodJit_BeStoreAtOff(
        &cp, out, (int64_t)offsetof(PyObject, ob_type),
        _PyMethodJit_BeConst(&cp, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyUnicode_Type));
    _PyMethodJit_BeStoreAtOff(
        &cp, out, (int64_t)offsetof(PyASCIIObject, length), ctot);
    _PyMethodJit_BeStoreAtOff(
        &cp, out, (int64_t)offsetof(PyASCIIObject, hash),
        _PyMethodJit_BeConst(&cp, _PyJIT_REP_I64, -1));
    _PyJitRef out_data = _PyMethodJit_BeEmitBinop(
        &cp, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, out,
        _PyMethodJit_BeConst(&cp, _PyJIT_REP_I64, (int64_t)sizeof(PyASCIIObject)));
    _PyJitRef nul_addr = _PyMethodJit_BeEmitBinop(
        &cp, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, out_data, ctot);
    be_store_u8_at(&cp, nul_addr, 0, _PyMethodJit_BeConst(&cp, _PyJIT_REP_I64, 0));

    if (lhs_const) {
        be_store_const_ascii_bytes(
            &cp, out_data, 0, (const uint8_t *)PyUnicode_1BYTE_DATA(c1_obj), c1_len);
    }
    if (rhs_const) {
        _PyJitRef dst2 = _PyMethodJit_BeEmitBinop(
            &cp, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, out_data, cl1);
        be_store_const_ascii_bytes(
            &cp, dst2, 0, (const uint8_t *)PyUnicode_1BYTE_DATA(c2_obj), c2_len);
    }
    if (lhs_const && rhs_const) {
        be_block(&cp)->term = MJ_TERM_JUMP;
        be_block(&cp)->succ[0] = ok_bid;
        return m->failed ? -1 : 1;
    }

    int16_t src_slot = special_alloc_tpl(m, next_slot);
    int16_t dst_slot = special_alloc_tpl(m, next_slot);
    int16_t len_slot = special_alloc_tpl(m, next_slot);

    if (!lhs_const && rhs_const) {
        _PyJitRef s1_data = _PyMethodJit_BeEmitBinop(
            &cp, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, cs1,
            _PyMethodJit_BeConst(&cp, _PyJIT_REP_I64, (int64_t)sizeof(PyASCIIObject)));
        if (emit_copy_short_ascii_fast(m, site->py_word, phase, &cp,
                                       s1_data, out_data, cl1,
                                       src_slot, dst_slot, len_slot,
                                       31 - c2_len, ok_bid) < 0) {
            return -1;
        }
        return m->failed ? -1 : 1;
    }
    if (lhs_const && !rhs_const) {
        _PyJitRef dst2 = _PyMethodJit_BeEmitBinop(
            &cp, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, out_data, cl1);
        _PyJitRef s2_data = _PyMethodJit_BeEmitBinop(
            &cp, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, cs2,
            _PyMethodJit_BeConst(&cp, _PyJIT_REP_I64, (int64_t)sizeof(PyASCIIObject)));
        if (emit_copy_short_ascii_fast(m, site->py_word, phase, &cp,
                                       s2_data, dst2, cl2,
                                       src_slot, dst_slot, len_slot,
                                       31 - c1_len, ok_bid) < 0) {
            return -1;
        }
        return m->failed ? -1 : 1;
    }

    int32_t prep2_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (prep2_bid < 0) {
        return -1;
    }
    _PyJitRef s1_data = _PyMethodJit_BeEmitBinop(
        &cp, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, cs1,
        _PyMethodJit_BeConst(&cp, _PyJIT_REP_I64, (int64_t)sizeof(PyASCIIObject)));
    if (emit_copy_short_ascii_fast(m, site->py_word, phase, &cp,
                                   s1_data, out_data, cl1,
                                   src_slot, dst_slot, len_slot,
                                   30, prep2_bid) < 0) {
        return -1;
    }

    MJBlockEmit cp2;
    _PyMethodJit_BeInit(&cp2, m, prep2_bid, site->py_word, phase, NULL);
    _PyJitRef dst_base = _PyMethodJit_BeLoadTpl(&cp2, (uint16_t)dst_slot, _PyJIT_REP_PTR);
    _PyJitRef prev_len = _PyMethodJit_BeLoadTpl(&cp2, (uint16_t)len_slot, _PyJIT_REP_I64);
    _PyJitRef dst2 = _PyMethodJit_BeEmitBinop(
        &cp2, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, dst_base, prev_len);
    _PyJitRef cs2b = _PyMethodJit_BeEmitUnary(
        &cp2, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &cp2, rhs_slot));
    _PyJitRef cl2b = _PyMethodJit_BeLoadAtOff(
        &cp2, cs2b, (int64_t)offsetof(PyASCIIObject, length), _PyJIT_REP_I64);
    _PyJitRef s2_data = _PyMethodJit_BeEmitBinop(
        &cp2, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, cs2b,
        _PyMethodJit_BeConst(&cp2, _PyJIT_REP_I64, (int64_t)sizeof(PyASCIIObject)));
    if (emit_copy_short_ascii_fast(m, site->py_word, phase, &cp2,
                                   s2_data, dst2, cl2b,
                                   src_slot, dst_slot, len_slot,
                                   30, ok_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

/* Inline short compact-ASCII string concatenation (arith.ConcatText) via
 * r12->freelists->ascii_48 (<=15) / ascii_64 (16..31) with minimal CFG blocks
 * (unrolled immediate stores for constant operands, 1-block loop for dynamic). */
static int
try_inline_concat_text(const MJInlineSite *site, uint16_t *next_slot,
                       MJBlockEmit *be, const _PyJitRef *args,
                       int32_t ok_bid, int16_t ok_pslot, int32_t err_bid)
{
    /* Must match _Py_UNICODE_FL_48 / _Py_UNICODE_FL_64 in Objects/unicodeobject.c */
    const uint16_t fl_tag_48 = (uint16_t)(1u << 6);
    const uint16_t fl_tag_64 = (uint16_t)(2u << 6);
    static_assert(sizeof(PyASCIIObject) + 15 + 1 <= 48,
                  "ascii_48 freelist must fit PyASCIIObject + 15 chars + NUL");
    static_assert(sizeof(PyASCIIObject) + 31 + 1 <= 64,
                  "ascii_64 freelist must fit PyASCIIObject + 31 chars + NUL");
    if (!mj_can_inline_freelist_alloc() || !mj_has_compact_ascii_layout() ||
        ok_pslot < 0 || be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 12) {
        return 0;
    }
    int lhs_slot = site_find_src_slot(site, 0);
    int rhs_slot = site_find_src_slot(site, 1);
    if (lhs_slot < 0 || rhs_slot < 0) {
        return 0;
    }

    PyObject *c1_obj = NULL, *c2_obj = NULL;
    Py_ssize_t c1_len = 0, c2_len = 0;
    uint8_t dummy_ch = 0;
    Py_hash_t dummy_h = 0;
    int lhs_const = _PyMethodSpecial_ExtractConstCompactAscii(
        be, args[0], &c1_obj, &c1_len, &dummy_ch, &dummy_h) &&
        c1_len >= 1 && c1_len <= 30;
    int rhs_const = _PyMethodSpecial_ExtractConstCompactAscii(
        be, args[1], &c2_obj, &c2_len, &dummy_ch, &dummy_h) &&
        c2_len >= 1 && c2_len <= 30;

    MJMethod *m = site->m;
    MJFramePhase phase = be->frame_phase;
    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t alloc48_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t alloc64_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t copy_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (slow_bid < 0 || alloc48_bid < 0 || alloc64_bid < 0 || copy_bid < 0) {
        return -1;
    }

    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_bid, site->py_word, phase, NULL);
    MJBlock *sb = &m->blocks[slow_bid];
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = _PyJIT_OP_arith_ConcatText;
    sb->u.cases.call_nargs = 2;
    sb->u.cases.ncases = 2;
    sb->u.cases.drain_after = 0;
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    sb->u.cases.call_args[0] = site_load_slot(site, &sbe, lhs_slot);
    sb->u.cases.call_args[1] = site_load_slot(site, &sbe, rhs_slot);
    sb->succ[0] = ok_bid;
    sb->succ[1] = err_bid;
    sb->u.cases.payload_slot[0] = ok_pslot;
    sb->u.cases.payload_slot[1] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;

    _PyJitRef s1 = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, args[0]);
    _PyJitRef s2 = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, args[1]);
    if (be_guard_both_compact_ascii(be, s1, s2, slow_bid) < 0) {
        return -1;
    }
    _PyJitRef len1 = lhs_const
        ? _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)c1_len)
        : _PyMethodJit_BeLoadAtOff(be, s1, (int64_t)offsetof(PyASCIIObject, length),
                                   _PyJIT_REP_I64);
    if (!lhs_const && be_guard_cmp(be, _PyJIT_OP_arith_Ne, len1,
                                   _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                                   slow_bid) < 0) {
        return -1;
    }
    _PyJitRef len2 = rhs_const
        ? _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)c2_len)
        : _PyMethodJit_BeLoadAtOff(be, s2, (int64_t)offsetof(PyASCIIObject, length),
                                   _PyJIT_REP_I64);
    if (!rhs_const && be_guard_cmp(be, _PyJIT_OP_arith_Ne, len2,
                                   _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                                   slow_bid) < 0) {
        return -1;
    }
    _PyJitRef total = be_arith_i64(be, _PyJIT_OP_arith_Add, len1, len2);
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, total,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 32),
                     slow_bid) < 0) {
        return -1;
    }
    _PyJitRef is_48 = be_cmp_bool(
        be, _PyJIT_OP_arith_LtU, total,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 16));
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = is_48;
    be_block(be)->succ[0] = alloc48_bid;
    be_block(be)->succ[1] = alloc64_bid;

    uint16_t base_state = (uint16_t)_PyUnicode_STATE_PACK(
        0, PyUnicode_1BYTE_KIND, 1, 1);
    int64_t rc48 = (int64_t)1 | ((int64_t)(base_state | fl_tag_48) << 48);
    int64_t rc64 = (int64_t)1 | ((int64_t)(base_state | fl_tag_64) << 48);

    int32_t init48_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t init64_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (init48_bid < 0 || init64_bid < 0) {
        return -1;
    }

    MJBlockEmit a48;
    _PyMethodJit_BeInit(&a48, m, alloc48_bid, site->py_word, phase, NULL);
    if (_PyMethodSpecial_EmitFreelistOrMiHeapPop(
            m, site->py_word, phase, &a48,
            offsetof(struct _Py_freelists, ascii_48),
            (int)_Py_MIMALLOC_HEAP_OBJECT, 48, 0,
            ok_pslot, init48_bid, slow_bid) < 0) {
        return -1;
    }
    MJBlockEmit i48;
    _PyMethodJit_BeInit(&i48, m, init48_bid, site->py_word, phase, NULL);
    _PyJitRef u48 = _PyMethodJit_BeLoadTpl(&i48, (uint16_t)ok_pslot, _PyJIT_REP_PTR);
    _PyMethodJit_BeStoreAtOff(&i48, u48, (int64_t)offsetof(PyObject, ob_refcnt_full),
                              _PyMethodJit_BeConst(&i48, _PyJIT_REP_I64, rc48));
    be_block(&i48)->term = MJ_TERM_JUMP;
    be_block(&i48)->succ[0] = copy_bid;

    MJBlockEmit a64;
    _PyMethodJit_BeInit(&a64, m, alloc64_bid, site->py_word, phase, NULL);
    if (_PyMethodSpecial_EmitFreelistOrMiHeapPop(
            m, site->py_word, phase, &a64,
            offsetof(struct _Py_freelists, ascii_64),
            (int)_Py_MIMALLOC_HEAP_OBJECT, 64, 0,
            ok_pslot, init64_bid, slow_bid) < 0) {
        return -1;
    }
    MJBlockEmit i64;
    _PyMethodJit_BeInit(&i64, m, init64_bid, site->py_word, phase, NULL);
    _PyJitRef u64 = _PyMethodJit_BeLoadTpl(&i64, (uint16_t)ok_pslot, _PyJIT_REP_PTR);
    _PyMethodJit_BeStoreAtOff(&i64, u64, (int64_t)offsetof(PyObject, ob_refcnt_full),
                              _PyMethodJit_BeConst(&i64, _PyJIT_REP_I64, rc64));
    be_block(&i64)->term = MJ_TERM_JUMP;
    be_block(&i64)->succ[0] = copy_bid;

    return emit_concat_copy_body(site, next_slot, phase, copy_bid,
                                 lhs_slot, rhs_slot,
                                 lhs_const, c1_obj, c1_len,
                                 rhs_const, c2_obj, c2_len,
                                 ok_pslot, ok_bid);
}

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
        _PyJitRef baflags = _PyMethodJit_BeLoadU8At(
            &bbe, btp, (int64_t)offsetof(PyTypeObject, _tp_attr_flags));
        _PyJitRef has_bloom = be_arith_i64(
            &bbe, _PyJIT_OP_arith_And, baflags,
            _PyMethodJit_BeConst(&bbe, _PyJIT_REP_I64, (int64_t)_Py_TPATTR_PROP_BLOOM));
        if (be_guard_cmp(&bbe, _PyJIT_OP_arith_Ne, has_bloom,
                         _PyMethodJit_BeConst(&bbe, _PyJIT_REP_I64, 0),
                         fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef bloom = _PyMethodJit_BeLoadU32At(
            &bbe, btp, (int64_t)offsetof(PyTypeObject, _tp_prop_bloom));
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
    _PyJitRef aflags = _PyMethodJit_BeLoadU8At(
        be, tp, (int64_t)offsetof(PyTypeObject, _tp_attr_flags));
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
    _PyJitRef litems = _PyMethodJit_BeLoadAtOff(&lbe, lobj, (int64_t)offsetof(PyListObject, ob_item), _PyJIT_REP_PTR);
    _PyJitRef lptr = be_ptr_at_indexed_off(&lbe, litems, li, 3, 0);
    _PyJitRef le = _PyMethodJit_BeLoadAtOff(&lbe, lptr, 0, _PyJIT_REP_WORD);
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
    _PyJitRef tptr = be_ptr_at_indexed_off(&tbe, tobj, ti, 3, (int64_t)offsetof(PyTupleObject, ob_item));
    _PyJitRef te = _PyMethodJit_BeLoadAtOff(&tbe, tptr, 0, _PyJIT_REP_WORD);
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
    _PyJitRef liseq = _PyMethodJit_BeLoadAtOff(&libe, liobj, (int64_t)offsetof(_PyListIterObject, it_seq), _PyJIT_REP_PTR);
    if (be_guard_cmp(&libe, _PyJIT_OP_arith_Ne, liseq,
                     _PyMethodJit_BeConst(&libe, _PyJIT_REP_PTR, 0), fc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef liidx = _PyMethodJit_BeLoadAtOff(&libe, liobj, (int64_t)offsetof(_PyListIterObject, it_index), _PyJIT_REP_SIZE);
    _PyJitRef lisz = _PyMethodJit_BeLoadFieldCached(&libe, liseq, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&libe, _PyJIT_OP_arith_LtU, liidx, lisz, fc->generic_bid) < 0) {
        return -1;
    }
    _PyJitRef liitems = _PyMethodJit_BeLoadAtOff(&libe, liseq, (int64_t)offsetof(PyListObject, ob_item), _PyJIT_REP_PTR);
    _PyJitRef liptr = be_ptr_at_indexed_off(&libe, liitems, liidx, 3, 0);
    _PyJitRef lie = _PyMethodJit_BeLoadAtOff(&libe, liptr, 0, _PyJIT_REP_WORD);
    _PyJitRef liv = _PyMethodJit_BeDup(&libe, lie);
    _PyJitRef linext = be_arith_i64(&libe, _PyJIT_OP_arith_Add, liidx, _PyMethodJit_BeConst(&libe, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreAtOff(&libe, liobj, (int64_t)offsetof(_PyListIterObject, it_index), linext);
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
    _PyJitRef rlen = _PyMethodJit_BeLoadAtOff(&rbe, robj, (int64_t)offsetof(_PyRangeIterObject, len), _PyJIT_REP_I64);
    if (be_guard_cmp(&rbe, _PyJIT_OP_arith_Lt, _PyMethodJit_BeConst(&rbe, _PyJIT_REP_I64, 0),
                     rlen, fc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef rstart = _PyMethodJit_BeLoadAtOff(&rbe, robj, (int64_t)offsetof(_PyRangeIterObject, start), _PyJIT_REP_I64);
    _PyJitRef outside = _PyMethodJit_BeEmitUnary(&rbe, _PyJIT_OP_val_IntOutsideInline, _PyJIT_REP_BOOL, rstart);
    if (be_guard_cmp(&rbe, _PyJIT_OP_arith_Eq, outside,
                     _PyMethodJit_BeConst(&rbe, _PyJIT_REP_BOOL, 0), fc->generic_bid) < 0) {
        return -1;
    }
    _PyJitRef rstep = _PyMethodJit_BeLoadAtOff(&rbe, robj, (int64_t)offsetof(_PyRangeIterObject, step), _PyJIT_REP_I64);
    _PyJitRef rnext = be_arith_i64(&rbe, _PyJIT_OP_arith_Add, rstart, rstep);
    _PyJitRef rleft = be_arith_i64(&rbe, _PyJIT_OP_arith_Sub, rlen, _PyMethodJit_BeConst(&rbe, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreAtOff(&rbe, robj, (int64_t)offsetof(_PyRangeIterObject, start), rnext);
    _PyMethodJit_BeStoreAtOff(&rbe, robj, (int64_t)offsetof(_PyRangeIterObject, len), rleft);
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
    _PyJitRef tiseq = _PyMethodJit_BeLoadAtOff(&tibe, tiobj, (int64_t)offsetof(_PyTupleIterObject, it_seq), _PyJIT_REP_PTR);
    if (be_guard_cmp(&tibe, _PyJIT_OP_arith_Ne, tiseq,
                     _PyMethodJit_BeConst(&tibe, _PyJIT_REP_PTR, 0), fc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef tiidx = _PyMethodJit_BeLoadAtOff(&tibe, tiobj, (int64_t)offsetof(_PyTupleIterObject, it_index), _PyJIT_REP_SIZE);
    _PyJitRef tisz = _PyMethodJit_BeLoadFieldCached(&tibe, tiseq, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&tibe, _PyJIT_OP_arith_LtU, tiidx, tisz, fc->generic_bid) < 0) {
        return -1;
    }
    _PyJitRef tiptr = be_ptr_at_indexed_off(&tibe, tiseq, tiidx, 3, (int64_t)offsetof(PyTupleObject, ob_item));
    _PyJitRef tie = _PyMethodJit_BeLoadAtOff(&tibe, tiptr, 0, _PyJIT_REP_WORD);
    _PyJitRef tiv = _PyMethodJit_BeDup(&tibe, tie);
    _PyJitRef tinext = be_arith_i64(&tibe, _PyJIT_OP_arith_Add, tiidx, _PyMethodJit_BeConst(&tibe, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreAtOff(&tibe, tiobj, (int64_t)offsetof(_PyTupleIterObject, it_index), tinext);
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
    _PyJitRef log2_ib = _PyMethodJit_BeLoadU8At(
        be, dk, (int64_t)offsetof(PyDictKeysObject, dk_log2_index_bytes));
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
    _PyJitRef pos = _PyMethodJit_BeLoadAtOff(
        &ebe, it, (int64_t)offsetof(_PyDictIterObject, di_pos), _PyJIT_REP_I64);
    if (be_guard_cmp(&ebe, _PyJIT_OP_arith_Le,
                     _PyMethodJit_BeConst(&ebe, _PyJIT_REP_I64, 0), pos,
                     slow_bid) < 0) {
        return -1;
    }
    _PyJitRef d_word = _PyMethodJit_BeLoadAtOff(
        &ebe, it, (int64_t)offsetof(_PyDictIterObject, di_dict), _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreAtOff(
        &ebe, it, (int64_t)offsetof(_PyDictIterObject, di_dict),
        _PyMethodJit_BeConst(&ebe, _PyJIT_REP_PTR, 0));
    _PyJitRef d_val = be_tag_nonnum_obj_value(&ebe, d_word);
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
    _PyJitRef d = _PyMethodJit_BeLoadAtOff(
        &gbe, it_obj, (int64_t)offsetof(_PyDictIterObject, di_dict), _PyJIT_REP_PTR);
    _PyJitRef dk = _PyMethodJit_BeLoadAtOff(
        &gbe, d, (int64_t)offsetof(PyDictObject, ma_keys), _PyJIT_REP_PTR);
    _PyJitRef i = _PyMethodJit_BeLoadAtOff(
        &gbe, it_obj, (int64_t)offsetof(_PyDictIterObject, di_pos), _PyJIT_REP_I64);
    _PyJitRef entries = be_dict_entries_base(&gbe, dk);
    _PyJitRef eoff = be_arith_i64(
        &gbe, _PyJIT_OP_arith_Mul, i,
        _PyMethodJit_BeConst(&gbe, _PyJIT_REP_I64, (int64_t)sizeof(PyDictKeyEntry)));
    _PyJitRef ep = _PyMethodJit_BeEmitBinop(
        &gbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, entries, eoff);
    _PyJitRef val = _PyMethodJit_BeLoadAtOff(
        &gbe, ep, (int64_t)offsetof(PyDictKeyEntry, me_value), _PyJIT_REP_WORD);
    if (be_guard_cmp(&gbe, _PyJIT_OP_arith_Ne, val,
                     _PyMethodJit_BeConst(&gbe, _PyJIT_REP_WORD, 0),
                     sp->slow_bid) < 0) {
        return -1;
    }
    _PyJitRef len = _PyMethodJit_BeLoadAtOff(
        &gbe, it_obj, (int64_t)offsetof(_PyDictIterObject, len), _PyJIT_REP_I64);
    if (be_guard_cmp(&gbe, _PyJIT_OP_arith_Ne, len,
                     _PyMethodJit_BeConst(&gbe, _PyJIT_REP_I64, 0),
                     sp->slow_bid) < 0) {
        return -1;
    }
    _PyJitRef key_val = _PyMethodJit_BeLoadAtOff(
        &gbe, ep, (int64_t)offsetof(PyDictKeyEntry, me_key), _PyJIT_REP_WORD);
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
    _PyJitRef d = _PyMethodJit_BeLoadAtOff(
        be, it_obj, (int64_t)offsetof(_PyDictIterObject, di_dict), _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, d,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                     exhaust_null_bid) < 0) {
        return -1;
    }
    _PyJitRef di_used = _PyMethodJit_BeLoadAtOff(
        be, it_obj, (int64_t)offsetof(_PyDictIterObject, di_used), _PyJIT_REP_I64);
    _PyJitRef ma_used = _PyMethodJit_BeLoadAtOff(
        be, d, (int64_t)offsetof(PyDictObject, ma_used), _PyJIT_REP_I64);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, di_used, ma_used, slow_bid) < 0) {
        return -1;
    }
    _PyJitRef ma_values = _PyMethodJit_BeLoadAtOff(
        be, d, (int64_t)offsetof(PyDictObject, ma_values), _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ma_values,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0), slow_bid) < 0) {
        return -1;
    }
    _PyJitRef dk = _PyMethodJit_BeLoadAtOff(
        be, d, (int64_t)offsetof(PyDictObject, ma_keys), _PyJIT_REP_PTR);
    _PyJitRef n = _PyMethodJit_BeLoadAtOff(
        be, dk, (int64_t)offsetof(PyDictKeysObject, dk_nentries), _PyJIT_REP_I64);
    _PyJitRef i = _PyMethodJit_BeLoadAtOff(
        be, it_obj, (int64_t)offsetof(_PyDictIterObject, di_pos), _PyJIT_REP_I64);
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, i, n, exhaust_d_bid) < 0) {
        return -1;
    }
    _PyJitRef dk_kind = _PyMethodJit_BeLoadU8At(
        be, dk, (int64_t)offsetof(PyDictKeysObject, dk_kind));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, dk_kind,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)DICT_KEYS_GENERAL),
                     gen_bid) < 0) {
        return -1;
    }
    _PyJitRef entries = be_dict_entries_base(be, dk);
    _PyJitRef ep = be_ptr_at_indexed_off(be, entries, i, 4, 0);
    _PyJitRef val = _PyMethodJit_BeLoadAtOff(
        be, ep, (int64_t)offsetof(PyDictUnicodeEntry, me_value), _PyJIT_REP_WORD);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, val,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0), slow_bid) < 0) {
        return -1;
    }
    _PyJitRef len = _PyMethodJit_BeLoadAtOff(
        be, it_obj, (int64_t)offsetof(_PyDictIterObject, len), _PyJIT_REP_I64);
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
    _PyJitRef gd = _PyMethodJit_BeLoadAtOff(
        &gbe, git, (int64_t)offsetof(_PyDictIterObject, di_dict), _PyJIT_REP_PTR);
    _PyJitRef gdk = _PyMethodJit_BeLoadAtOff(
        &gbe, gd, (int64_t)offsetof(PyDictObject, ma_keys), _PyJIT_REP_PTR);
    _PyJitRef gi = _PyMethodJit_BeLoadAtOff(
        &gbe, git, (int64_t)offsetof(_PyDictIterObject, di_pos), _PyJIT_REP_I64);
    _PyJitRef gentries = be_dict_entries_base(&gbe, gdk);
    _PyJitRef geoff = be_arith_i64(
        &gbe, _PyJIT_OP_arith_Mul, gi,
        _PyMethodJit_BeConst(&gbe, _PyJIT_REP_I64, (int64_t)sizeof(PyDictKeyEntry)));
    _PyJitRef gep = _PyMethodJit_BeEmitBinop(
        &gbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, gentries, geoff);
    _PyJitRef gval = _PyMethodJit_BeLoadAtOff(
        &gbe, gep, (int64_t)offsetof(PyDictKeyEntry, me_value), _PyJIT_REP_WORD);
    if (be_guard_cmp(&gbe, _PyJIT_OP_arith_Ne, gval,
                     _PyMethodJit_BeConst(&gbe, _PyJIT_REP_WORD, 0),
                     slow_bid) < 0) {
        return -1;
    }
    _PyJitRef glen = _PyMethodJit_BeLoadAtOff(
        &gbe, git, (int64_t)offsetof(_PyDictIterObject, len), _PyJIT_REP_I64);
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
    _PyJitRef gk_val = _PyMethodJit_BeLoadAtOff(
        &gbe, gep, (int64_t)offsetof(PyDictKeyEntry, me_key), _PyJIT_REP_WORD);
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
    _PyJitRef d = _PyMethodJit_BeLoadAtOff(
        be, it_obj, (int64_t)offsetof(_PyDictIterObject, di_dict), _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, d,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                     exhaust_null_bid) < 0) {
        return -1;
    }
    _PyJitRef di_used = _PyMethodJit_BeLoadAtOff(
        be, it_obj, (int64_t)offsetof(_PyDictIterObject, di_used), _PyJIT_REP_I64);
    _PyJitRef ma_used = _PyMethodJit_BeLoadAtOff(
        be, d, (int64_t)offsetof(PyDictObject, ma_used), _PyJIT_REP_I64);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, di_used, ma_used, slow_bid) < 0) {
        return -1;
    }
    _PyJitRef ma_values = _PyMethodJit_BeLoadAtOff(
        be, d, (int64_t)offsetof(PyDictObject, ma_values), _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ma_values,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0), slow_bid) < 0) {
        return -1;
    }
    _PyJitRef dk = _PyMethodJit_BeLoadAtOff(
        be, d, (int64_t)offsetof(PyDictObject, ma_keys), _PyJIT_REP_PTR);
    _PyJitRef n = _PyMethodJit_BeLoadAtOff(
        be, dk, (int64_t)offsetof(PyDictKeysObject, dk_nentries), _PyJIT_REP_I64);
    _PyJitRef i = _PyMethodJit_BeLoadAtOff(
        be, it_obj, (int64_t)offsetof(_PyDictIterObject, di_pos), _PyJIT_REP_I64);
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, i, n, exhaust_d_bid) < 0) {
        return -1;
    }
    _PyJitRef dk_kind = _PyMethodJit_BeLoadU8At(
        be, dk, (int64_t)offsetof(PyDictKeysObject, dk_kind));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, dk_kind,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)DICT_KEYS_GENERAL),
                     gen_bid) < 0) {
        return -1;
    }
    _PyJitRef entries = be_dict_entries_base(be, dk);
    _PyJitRef ep = be_ptr_at_indexed_off(be, entries, i, 4, 0);
    _PyJitRef val = _PyMethodJit_BeLoadAtOff(
        be, ep, (int64_t)offsetof(PyDictUnicodeEntry, me_value), _PyJIT_REP_WORD);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, val,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0), slow_bid) < 0) {
        return -1;
    }
    _PyJitRef len = _PyMethodJit_BeLoadAtOff(
        be, it_obj, (int64_t)offsetof(_PyDictIterObject, len), _PyJIT_REP_I64);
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

/* ---- Inline collections.deque.append fast path ------------------------- */

typedef struct {
    MJBlockEmit *be;
    int32_t fallback_bid;
} MJIntrinsicSinkCtx;

static _PyJitRef
mj_sink_emit_op(void *ctx, uint16_t op, uint8_t rep, uint16_t field,
                int64_t imm, const _PyJitRef *args, int nargs)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    return _PyMethodJit_BeEmitOp(sc->be, op, rep, field, imm, args, nargs);
}

static _PyJitRef
mj_sink_emit_const(void *ctx, uint8_t rep, int64_t val)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    return _PyMethodJit_BeConst(sc->be, rep, val);
}

static int
mj_sink_emit_guard(void *ctx, _PyJitRef cond)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    return _PyMethodJit_BeEmitGuard(sc->be, cond, sc->fallback_bid);
}

static _PyJitRef
mj_sink_emit_dup(void *ctx, _PyJitRef val)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    return _PyMethodJit_BeDup(sc->be, val);
}

static void
mj_sink_emit_store_owned(void *ctx, _PyJitRef base_ptr, int64_t byte_off,
                         _PyJitRef owned_val)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    _PyMethodJit_BeStoreAtOff(sc->be, base_ptr, byte_off, owned_val);
}

static int
try_inline_deque_append(const MJInlineSite *site, MJBlockEmit *be,
                        const _PyJitRef *args,
                        int32_t ok_bid, int16_t ok_pslot, int32_t err_bid)
{
    MJMethod *m = site->m;
    if (site->ic != NULL || m->tier == MJ_TIER_BASELINE ||
        be_block(be)->is_cold || ok_pslot < 0 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 10)
    {
        return 0;
    }
    int arm = _PyIR_DeclaredArm(site->handler);
    if (arm != ROP_HANDLER_Call_DescriptorFast &&
        arm != ROP_HANDLER_Call_DescriptorFastKeywords)
    {
        return 0;
    }
    const _PyIRFormat *fmt = _PyIR_FormatOf(site->handler);
    if (fmt->operands != _PyIR_OPERANDS_CALL) {
        return 0;
    }
    const _PyIRWord *wp = &site->words[site->word_idx];
    if ((int)IR_C(wp[0]) != 2) {
        return 0;
    }
    int fn_slot = (int)IR_B(wp[0]);
    int self_slot = _PyIR_CallOperand(wp, 0);
    int arg0_slot = _PyIR_CallOperand(wp, 1);

    const _PyFbHeader *fh = _PyIR_InstrFeedback(m->code, m->exec, wp);
    const _PyFbCall *cfb = (fh != NULL && fh->kind == FB_CALL)
        ? (const _PyFbCall *)fh : NULL;
    _PyJitIntrinsicMatch match;
    if (!_PyJitIntrinsic_Match(_PyInterpreterState_GET(), _PyJIT_INTRIN_METHOD,
                               _PyJIT_INTRIN_DESCR_EXT, 1, be_block(be)->ir,
                               args[0], cfb, &match) ||
        match.desc->id != _PyJIT_INTRIN_DEQUE_APPEND) {
        return 0;
    }

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef f_fn = _PyMethodJit_BeLoadHome(&fbe, fn_slot);
    _PyJitRef f_md = _PyMethodJit_BeEmitUnary(
        &fbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, f_fn);
    _PyJitRef f_ml = _PyMethodJit_BeLoadAtOff(
        &fbe, f_md, (int64_t)offsetof(PyMethodDescrObject, d_method),
        _PyJIT_REP_PTR);
    _PyJitRef fb_meth = _PyMethodJit_BeLoadFieldCached(
        &fbe, f_ml, _PyJIT_FIELD_MethodDef_meth, _PyJIT_REP_PTR, -1);
    _PyJitRef fb_self = _PyMethodJit_BeLoadHome(&fbe, self_slot);
    _PyJitRef fb_item = _PyMethodJit_BeLoadHome(&fbe, arg0_slot);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_call_CValue1;
    fb_blk->u.cases.call_nargs = 3;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_call_CValue1);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = fb_meth;
    fb_blk->u.cases.call_args[1] = fb_self;
    fb_blk->u.cases.call_args[2] = fb_item;
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    fb_blk->u.cases.payload_slot[0] = ok_pslot;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

    _PyJitRef want_meth = _PyMethodJit_BeConst(
        be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)match.meth);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, args[0], want_meth,
                     fallback_bid) < 0) {
        return -1;
    }
    MJIntrinsicSinkCtx sctx = {be, fallback_bid};
    _PyJitEmitSink sink = {
        .ctx = &sctx,
        .emit_op = mj_sink_emit_op,
        .emit_const = mj_sink_emit_const,
        .emit_guard = mj_sink_emit_guard,
        .emit_dup = mj_sink_emit_dup,
        .emit_store_owned = mj_sink_emit_store_owned,
    };
    _PyJitRef res = _PyJIT_NO_REF;
    if (_PyJitIntrinsic_EmitDequeAppend(&sink, &match.deque_append,
                                        args[1], args[2], &res) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, res);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}
#endif

int
_PyMethodSpecial_TryInlineContainerCases(const MJInlineSite *site,
                                         uint16_t *next_slot,
                                         MJBlockEmit *be, uint16_t call_op,
                                         const _PyJitRef *args, int nargs,
                                         int ncases, const int32_t *succ,
                                         const int16_t *pslot)
{
    if (call_op == _PyJIT_OP_obj_AllocTuple && ncases == 2 && nargs == 1) {
        return try_inline_alloc_tuple(site, be, args, succ[0], pslot[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_obj_BuildList && ncases == 2 && nargs == 2) {
        return try_inline_build_list(site, next_slot, be, args,
                                     succ[0], pslot[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_obj_BuildMap && ncases == 2 && nargs == 2) {
        return try_inline_build_map_empty(site, be, args,
                                          succ[0], pslot[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_arith_ConcatText && ncases == 2 && nargs == 2) {
        return try_inline_concat_text(site, next_slot, be, args,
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
    if (call_op == _PyJIT_OP_call_CValue1 && ncases == 2 && nargs == 3) {
        return try_inline_deque_append(site, be, args,
                                       succ[0], pslot[0], succ[1]);
    }
#endif
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
