/*
 * Zero-allocation virtual iterator lowering (enumerate, zip2, adjacent-zip,
 * and slice loops) and post-expansion CFG exit-materialization finalization
 * for the Method JIT.
 *
 * Prologue and header expansion eliminate iterator object allocation on hot
 * loops; _PyMethodSpecial_FinalizeVirtualIters() routes every escaping edge
 * through a materialization trampoline backed by runtime/viter.c helpers.
 */

#include "Python.h"
#include "pycore_jit_memory.h"
#include "pycore_code.h"
#include "pycore_feedback.h"
#include "pycore_interp_structs.h"
#include "pycore_ir.h"
#include "jit_ir.h"
#include "pycore_list.h"
#include "pycore_object.h"
#include "pycore_range.h"
#include "pycore_rop_metadata.h"
#include "pycore_tuple.h"
#include "pycore_typeobject.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "lower.h"
#include "retire.h"

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4

static _PyJitRef
viter_neg_part(MJBlockEmit *be, _PyJitRef x)
{
    _PyJitRef mask = be_arith_i64(
        be, _PyJIT_OP_arith_Shr, x,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 63));
    return be_arith_i64(be, _PyJIT_OP_arith_And, x, mask);
}

static _PyJitRef
viter_clamp_pos(MJBlockEmit *be, _PyJitRef len_ref, int64_t bound)
{
    _PyJitRef b = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, bound);
    _PyJitRef diff = be_arith_i64(be, _PyJIT_OP_arith_Sub, b, len_ref);
    return be_arith_i64(be, _PyJIT_OP_arith_Add, len_ref, viter_neg_part(be, diff));
}

static _PyJitRef
viter_clamp_neg(MJBlockEmit *be, _PyJitRef len_ref, int64_t bound)
{
    _PyJitRef sum = be_arith_i64(
        be, _PyJIT_OP_arith_Add, len_ref,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, bound));
    return be_arith_i64(be, _PyJIT_OP_arith_Sub, sum, viter_neg_part(be, sum));
}

/* Clamp a constant slice bound (start or stop) against len_ref in IR. */
static _PyJitRef
viter_emit_clamp_bound(MJBlockEmit *be, _PyJitRef len_ref, int64_t bound)
{
    if (bound == 0) {
        return _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0);
    }
    return bound > 0
        ? viter_clamp_pos(be, len_ref, bound)
        : viter_clamp_neg(be, len_ref, bound);
}

static inline int
viter_uses_capture_pair(const MJVirtualIterLoop *vl)
{
    return vl->kind == MJ_VITER_ZIP2 ||
           (vl->kind == MJ_VITER_ENUM && !vl->has_const_start) ||
           (vl->kind == MJ_VITER_ADJ_ZIP && !vl->has_unpack2);
}

/* Guard that `v` is both present (!= PyValue_NULL) and an object before
 * calling val.AsObject (PyValue_NULL == 0x0 has zero upper tag bits and
 * would otherwise pass val.IsObject alone). */
static int
viter_emit_guard_is_object(MJBlockEmit *be, _PyJitRef v, int32_t fail_bid)
{
    if (_PyMethodJit_BeEmitGuard(
            be, mj_emit_node(be, _PyJitB_val_Present(v), _PyJIT_REP_BOOL),
            fail_bid) < 0)
    {
        return -1;
    }
    return _PyMethodJit_BeEmitGuard(
        be, mj_emit_node(be, _PyJitB_val_IsObject(v), _PyJIT_REP_BOOL),
        fail_bid);
}

/* Guard that it_slot holds an exact 2-tuple before reading Tuple_items. */
static int
viter_emit_guard_capture_pair(MJBlockEmit *be, int it_slot, int32_t fail_bid)
{
    _PyJitRef sv = _PyMethodJit_BeLoadHome(be, it_slot);
    if (viter_emit_guard_is_object(be, sv, fail_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(be, _PyJitB_val_AsObject(sv), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     fail_bid) < 0) {
        return -1;
    }
    _PyJitRef sz = _PyMethodJit_BeLoadFieldCached(
        be, obj, JIT_FIELD(Tuple_size), _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, sz,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_SIZE, 2),
                     fail_bid) < 0) {
        return -1;
    }
    return 0;
}

static int
viter_emit_guard_viter_tag(MJBlockEmit *be, int cur_slot, int32_t fail_bid,
                           _PyJitRef *out_raw)
{
    _PyJitRef cur = _PyMethodJit_BeLoadHome(be, cur_slot);
    _PyJitRef is_vac = mj_emit_node(be, _PyJitB_val_CursorIsVacant(cur), _PyJIT_REP_BOOL);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, is_vac,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0),
                     fail_bid) < 0) {
        return -1;
    }
    _PyJitRef raw = mj_emit_node(be, _PyJitB_val_UntagIndex(cur), _PyJIT_REP_I64);
    _PyJitRef bit = mj_emit_node(
                        be,
                        _PyJitB_arith_Shr(raw, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 46)),
                        _PyJIT_REP_I64);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, bit,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1),
                     fail_bid) < 0) {
        return -1;
    }
    if (out_raw != NULL) {
        *out_raw = raw;
    }
    return 0;
}

/* Emit type-guard accepting exact list / tuple / compact ASCII str / inline
 * range (depending on allow_str / allow_range). Branches to ok_bid or fail_bid. */
static int
viter_emit_seq_type_guard(MJMethod *m, uint32_t w, int32_t start_bid,
                          int seq_slot, int allow_str, int allow_range,
                          int32_t ok_bid, int32_t fail_bid)
{
    int32_t tup_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t str_bid = allow_str ? _PyMethodCfg_AddBlock(m, -1, 0).v : -1;
    int32_t rng_bid = allow_range ? _PyMethodCfg_AddBlock(m, -1, 0).v : -1;
    if (tup_bid < 0 || (allow_str && str_bid < 0) || (allow_range && rng_bid < 0)) {
        return -1;
    }
    int32_t after_tup = allow_str ? str_bid : (allow_range ? rng_bid : fail_bid);
    int32_t after_str = allow_range ? rng_bid : fail_bid;

    /* List check */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, start_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sv = _PyMethodJit_BeLoadHome(&be, seq_slot);
    if (viter_emit_guard_is_object(&be, sv, fail_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(&be, _PyJitB_val_AsObject(sv), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef is_list = mj_emit_node(
                            &be,
                            _PyJitB_arith_Eq(tp, _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyList_Type)),
                            _PyJIT_REP_BOOL);
    _PyMethodCfg_SetBranch(be.m, jit_block_id(be.bid), is_list,
                           jit_block_id(ok_bid), jit_block_id(tup_bid));

    /* Tuple check */
    _PyMethodJit_BeInit(&be, m, tup_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef to = mj_emit_node(&be, _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, seq_slot)),
                       _PyJIT_REP_PTR);
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &be, to, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef is_tup = mj_emit_node(
                           &be,
                           _PyJitB_arith_Eq(ttp, _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTuple_Type)),
                           _PyJIT_REP_BOOL);
    _PyMethodCfg_SetBranch(be.m, jit_block_id(be.bid), is_tup,
                           jit_block_id(ok_bid), jit_block_id(after_tup));

    if (allow_str) {
        _PyMethodJit_BeInit(&be, m, str_bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef so = mj_emit_node(
                           &be,
                           _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, seq_slot)),
                           _PyJIT_REP_PTR);
        _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
            &be, so, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, stp,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyUnicode_Type),
                         after_str) < 0) {
            return -1;
        }
        if (be_guard_compact_ascii(&be, so, after_str) < 0) {
            return -1;
        }
        _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(ok_bid));
    }

    if (allow_range) {
        _PyMethodJit_BeInit(&be, m, rng_bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef ro = mj_emit_node(
                           &be,
                           _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, seq_slot)),
                           _PyJIT_REP_PTR);
        _PyJitRef rtp = _PyMethodJit_BeLoadFieldCached(
            &be, ro, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, rtp,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyRange_Type),
                         fail_bid) < 0) {
            return -1;
        }
        _PyJitRef rstart = _PyMethodJit_BeLoadAtOff(
            &be, ro, (int64_t)offsetof(_PyRangeObject, start), _PyJIT_REP_WORD);
        _PyJitRef rstep = _PyMethodJit_BeLoadAtOff(
            &be, ro, (int64_t)offsetof(_PyRangeObject, step), _PyJIT_REP_WORD);
        _PyJitRef rlen = _PyMethodJit_BeLoadAtOff(
            &be, ro, (int64_t)offsetof(_PyRangeObject, length), _PyJIT_REP_WORD);
        if (_PyMethodJit_BeEmitGuard(
                &be, mj_emit_node(&be, _PyJitB_val_BothInlineInt(rstart, rstep), _PyJIT_REP_BOOL),
                fail_bid) < 0 ||
            _PyMethodJit_BeEmitGuard(
                &be, mj_emit_node(&be, _PyJitB_val_BothInlineInt(rlen, rlen), _PyJIT_REP_BOOL),
                fail_bid) < 0)
        {
            return -1;
        }
        /* Decline virtualization for ranges whose length cannot fit in
         * the 45-bit virtual cursor index without overflowing on advance. */
        _PyJitRef rlen_i = mj_emit_node(&be, _PyJitB_val_IntIndex(rlen), _PyJIT_REP_I64);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, rlen_i,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, MJ_VITER_IDX_MASK),
                         fail_bid) < 0) {
            return -1;
        }
        _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(ok_bid));
    }
    return m->failed ? -1 : 0;
}

static _PyJitRef
viter_load_seq_val(MJBlockEmit *be, int seq_slot, int pair_idx)
{
    _PyJitRef sv = _PyMethodJit_BeLoadHome(be, seq_slot);
    if (pair_idx < 0) {
        return sv;
    }
    _PyJitRef pv = mj_emit_node(be, _PyJitB_val_AsObject(sv), _PyJIT_REP_PTR);
    return _PyMethodJit_BeLoadFieldIndexed(
        be, pv, _PyMethodJit_BeConst(be, _PyJIT_REP_SIZE, pair_idx),
        JIT_FIELD(Tuple_items), _PyJIT_REP_WORD);
}

/* Emit a sequence element step for list/tuple/ASCII str/inline range.
 * Expects idx in idx_tpl (I64) and seq either directly in seq_slot
 * (pair_idx < 0) or at Tuple_items[pair_idx] of the owned 2-tuple in seq_slot.
 * Stores owned element into out_tpl (WORD) and jumps to cont_bid; jumps to
 * exhaust_bid when idx >= len, or fail_bid on unexpected type/overflow. */
static int
viter_emit_seq_step_ex(MJMethod *m, uint32_t w, int32_t bid,
                       int seq_slot, int pair_idx, int vid,
                       uint16_t idx_tpl, uint16_t out_tpl,
                       int32_t cont_bid, int32_t exhaust_bid, int32_t fail_bid)
{
    int32_t tup_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t str_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t rng_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (tup_bid < 0 || str_bid < 0 || rng_bid < 0) {
        return -1;
    }
    if (vid >= 0) {
        _PyMethodCfg_SetViterHdrId(m, jit_block_id(bid), (int8_t)vid);
        _PyMethodCfg_SetViterHdrId(m, jit_block_id(tup_bid), (int8_t)vid);
        _PyMethodCfg_SetViterHdrId(m, jit_block_id(str_bid), (int8_t)vid);
        _PyMethodCfg_SetViterHdrId(m, jit_block_id(rng_bid), (int8_t)vid);
    }

    /* List */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sv = viter_load_seq_val(&be, seq_slot, pair_idx);
    if (viter_emit_guard_is_object(&be, sv, fail_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(&be, _PyJitB_val_AsObject(sv), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyList_Type),
                     tup_bid) < 0) {
        return -1;
    }
    _PyJitRef idx = mj_load_tpl(&be, JIT_TPL_SLOT(idx_tpl), _PyJIT_REP_SIZE);
    _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(
        &be, obj, JIT_FIELD(List_size), _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, idx, lsz, exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef le = _PyMethodJit_BeLoadFieldIndexed(
        &be, obj, idx, JIT_FIELD(List_items), _PyJIT_REP_WORD);
    mj_store_tpl(&be, JIT_TPL_SLOT(out_tpl), _PyMethodJit_BeDup(&be, le));
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(cont_bid));

    /* Tuple */
    _PyMethodJit_BeInit(&be, m, tup_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef tobj = mj_emit_node(
                         &be,
                         _PyJitB_val_AsObject(viter_load_seq_val(&be, seq_slot, pair_idx)),
                         _PyJIT_REP_PTR);
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &be, tobj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ttp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     str_bid) < 0) {
        return -1;
    }
    _PyJitRef tidx = mj_load_tpl(&be, JIT_TPL_SLOT(idx_tpl), _PyJIT_REP_SIZE);
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
        &be, tobj, JIT_FIELD(Tuple_size), _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, tidx, tsz, exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef te = _PyMethodJit_BeLoadFieldIndexed(
        &be, tobj, tidx, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD);
    mj_store_tpl(&be, JIT_TPL_SLOT(out_tpl), _PyMethodJit_BeDup(&be, te));
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(cont_bid));

    /* Compact ASCII str */
    _PyMethodJit_BeInit(&be, m, str_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sobj = mj_emit_node(
                         &be,
                         _PyJitB_val_AsObject(viter_load_seq_val(&be, seq_slot, pair_idx)),
                         _PyJIT_REP_PTR);
    _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
        &be, sobj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, stp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyUnicode_Type),
                     rng_bid) < 0) {
        return -1;
    }
    if (be_guard_compact_ascii(&be, sobj, fail_bid) < 0) {
        return -1;
    }
    _PyJitRef sidx = mj_load_tpl(&be, JIT_TPL_SLOT(idx_tpl), _PyJIT_REP_SIZE);
    _PyJitRef slen = _PyMethodJit_BeLoadFieldCached(
        &be, sobj, JIT_FIELD(Unicode_length), _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, sidx, slen, exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef ch = mj_emit_node(&be, _PyJitB_obj_AsciiCharAt(sobj, sidx), _PyJIT_REP_WORD);
    mj_store_tpl(&be, JIT_TPL_SLOT(out_tpl), ch);
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(cont_bid));

    /* Inline range */
    _PyMethodJit_BeInit(&be, m, rng_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef robj = mj_emit_node(
                         &be,
                         _PyJitB_val_AsObject(viter_load_seq_val(&be, seq_slot, pair_idx)),
                         _PyJIT_REP_PTR);
    _PyJitRef rtp = _PyMethodJit_BeLoadFieldCached(
        &be, robj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, rtp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyRange_Type),
                     fail_bid) < 0) {
        return -1;
    }
    _PyJitRef rlen_w = _PyMethodJit_BeLoadAtOff(
        &be, robj, (int64_t)offsetof(_PyRangeObject, length), _PyJIT_REP_WORD);
    if (_PyMethodJit_BeEmitGuard(
            &be, mj_emit_node(&be, _PyJitB_val_BothInlineInt(rlen_w, rlen_w), _PyJIT_REP_BOOL),
            fail_bid) < 0) {
        return -1;
    }
    _PyJitRef rlen = mj_emit_node(&be, _PyJitB_val_IntIndex(rlen_w), _PyJIT_REP_I64);
    _PyJitRef ridx = mj_load_tpl(&be, JIT_TPL_SLOT(idx_tpl), _PyJIT_REP_I64);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, ridx, rlen, exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef rstart_w = _PyMethodJit_BeLoadAtOff(
        &be, robj, (int64_t)offsetof(_PyRangeObject, start), _PyJIT_REP_WORD);
    _PyJitRef rstep_w = _PyMethodJit_BeLoadAtOff(
        &be, robj, (int64_t)offsetof(_PyRangeObject, step), _PyJIT_REP_WORD);
    if (_PyMethodJit_BeEmitGuard(
            &be, mj_emit_node(&be, _PyJitB_val_BothInlineInt(rstart_w, rstep_w), _PyJIT_REP_BOOL),
            fail_bid) < 0) {
        return -1;
    }
    _PyJitRef rstart = mj_emit_node(&be, _PyJitB_val_IntIndex(rstart_w), _PyJIT_REP_I64);
    _PyJitRef rstep = mj_emit_node(&be, _PyJitB_val_IntIndex(rstep_w), _PyJIT_REP_I64);
    _PyJitRef off = be_arith_i64(&be, _PyJIT_OP_arith_Mul, ridx, rstep);
    _PyJitRef rval = be_arith_i64(&be, _PyJIT_OP_arith_Add, rstart, off);
    if (be_guard_inline_i64(&be, rval, fail_bid) < 0) {
        return -1;
    }
    _PyJitRef rword = mj_emit_node(&be, _PyJitB_val_FromInlineInt(rval), _PyJIT_REP_WORD);
    mj_store_tpl(&be, JIT_TPL_SLOT(out_tpl), rword);
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(cont_bid));
    return m->failed ? -1 : 0;
}

static int
viter_emit_adj_zip_prologue(MJMethod *m, uint32_t w, const MJVirtualIterLoop *vl,
                            int32_t check_bid, int32_t header_bid,
                            int32_t done_bid, int32_t bail_bid)
{
    MJBlockEmit be;
    /* Handle exact list and exact tuple:
     *   len <= 1 -> done_bid (0 allocs)
     *   list/tuple len >= 2 -> _PyMethodRuntime_ViterPrepareAdjZip verifies
     *     that every element is uncounted (returning None to bail to exact
     *     two-slice zip when any counted element could observe single-snapshot
     *     teardown order), then returns a zero-copy tuple ref or a 1-alloc
     *     immutable tuple snapshot. */
    int32_t tup_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t snap_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t snap_ok_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t err_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (tup_bid < 0 || snap_bid < 0 || snap_ok_bid < 0 || err_bid < 0)
    {
        return -1;
    }
    uint16_t next_slot = 0;
    JitTplSlot snap_tpl_slot = JIT_TPL_SLOT_NONE;
    if (!special_try_alloc_tpl(m, &next_slot, 1, &snap_tpl_slot)) {
        m->failed = 1;
        return -1;
    }
    uint16_t snap_tpl = snap_tpl_slot.idx;

    _PyMethodJit_BeInit(&be, m, check_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sv = _PyMethodJit_BeLoadHome(&be, vl->seq1_slot);
    if (viter_emit_guard_is_object(&be, sv, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(&be, _PyJitB_val_AsObject(sv), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyList_Type),
                     tup_bid) < 0) {
        return -1;
    }
    _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(
        &be, obj, JIT_FIELD(List_size), _PyJIT_REP_SIZE, -1);
    _PyJitRef has_pairs = mj_emit_node(
                              &be,
                              _PyJitB_arith_Lt(_PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 1), lsz),
                              _PyJIT_REP_BOOL);
    _PyMethodCfg_SetBranch(be.m, jit_block_id(be.bid), has_pairs,
                           jit_block_id(snap_bid), jit_block_id(done_bid));

    _PyMethodJit_BeInit(&be, m, tup_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef to = mj_emit_node(
                       &be,
                       _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, vl->seq1_slot)),
                       _PyJIT_REP_PTR);
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &be, to, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ttp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     bail_bid) < 0) {
        return -1;
    }
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
        &be, to, JIT_FIELD(Tuple_size), _PyJIT_REP_SIZE, -1);
    _PyJitRef thas = mj_emit_node(
                         &be,
                         _PyJitB_arith_Lt(_PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 1), tsz),
                         _PyJIT_REP_BOOL);
    _PyMethodCfg_SetBranch(be.m, jit_block_id(be.bid), thas,
                           jit_block_id(snap_bid), jit_block_id(done_bid));

    _PyMethodJit_BeInit(&be, m, snap_bid, w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&be);
    _PyJitRef need_pair_w = mj_emit_node(
        &be,
        _PyJitB_val_FromInlineInt(_PyMethodJit_BeConst(
            &be, _PyJIT_REP_I64,
            (vl->kind == MJ_VITER_ADJ_ZIP && !vl->has_unpack2) ? 1 : 0)),
        _PyJIT_REP_WORD);
    _PyJitRef s_args[3] = {
        _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&_PyMethodRuntime_ViterPrepareAdjZip),
        _PyMethodJit_BeLoadHome(&be, vl->seq1_slot),
        need_pair_w,
    };
    int32_t s_succs[2] = { snap_ok_bid, err_bid };
    int16_t s_pslots[2] = { (int16_t)snap_tpl, -1 };
    _PyMethodCfg_SetCases(m, jit_block_id(be.bid), _PyJIT_OP_call_CValue1,
                          s_args, 3, _PyJIT_NO_REF, 2, 0,
                          s_succs, s_pslots, NULL);

    _PyMethodJit_BeInit(&be, m, snap_ok_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef snap_v = mj_load_tpl(&be, JIT_TPL_SLOT(snap_tpl), _PyJIT_REP_WORD);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Ne, snap_v,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD,
                                          (int64_t)_PyValue_Word(PyValue_None)),
                     bail_bid) < 0) {
        return -1;
    }
    _PyJitRef scur = mj_emit_node(
                         &be,
                         _PyJitB_val_TagIndex(_PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT)),
                         _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreHome(&be, vl->it_slot, snap_v);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot, scur);
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(header_bid));

    _PyMethodCfg_SetExitRaise(m, jit_block_id(err_bid), vl->prologue_w, 0, 0);
    return m->failed ? -1 : 0;
}

static int
viter_emit_slice_prologue(MJMethod *m, uint32_t w, const MJVirtualIterLoop *vl,
                          int32_t check_bid, int32_t header_bid,
                          int32_t done_bid, int32_t bail_bid)
{
    MJBlockEmit be;
    int32_t tup_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t str_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t snap_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t snap_ok_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t err_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t bounds_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t init_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (tup_bid < 0 || str_bid < 0 || snap_bid < 0 || snap_ok_bid < 0 ||
        err_bid < 0 || bounds_bid < 0 || init_bid < 0) {
        return -1;
    }
    uint16_t next_slot = 0;
    JitTplSlot len_tpl_slot = JIT_TPL_SLOT_NONE;
    if (!special_try_alloc_tpl(m, &next_slot, 3, &len_tpl_slot)) {
        m->failed = 1;
        return -1;
    }
    uint16_t len_tpl = len_tpl_slot.idx;
    uint16_t start_tpl = (uint16_t)(len_tpl + 1u);
    uint16_t snap_tpl = (uint16_t)(len_tpl + 2u);

    _PyMethodJit_BeInit(&be, m, check_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sv = _PyMethodJit_BeLoadHome(&be, vl->seq1_slot);
    if (viter_emit_guard_is_object(&be, sv, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef lo = mj_emit_node(&be, _PyJitB_val_AsObject(sv), _PyJIT_REP_PTR);
    _PyJitRef ltp = _PyMethodJit_BeLoadFieldCached(
        &be, lo, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ltp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyList_Type),
                     tup_bid) < 0) {
        return -1;
    }
    _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(
        &be, lo, JIT_FIELD(List_size), _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Ne, lsz,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 0),
                     done_bid) < 0) {
        return -1;
    }
    /* Always snapshot a non-empty mutable list into a fresh list slice (or
     * None when empty): even when refcnt == 1 and the body has no direct
     * reference to seq1_slot, __del__, GC callbacks, or signal handlers can
     * mutate the original list through f_locals or gc.get_objects, and using
     * a list preserves exact gc.get_referrers() / list_iterator parity with
     * upstream.  Immutable tuples and compact ASCII strings still take
     * zero-copy paths. */
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(snap_bid));

    /* Snapshot list slice into a fresh list (returns None with 0 allocs if empty). */
    _PyMethodJit_BeInit(&be, m, snap_bid, w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&be);
    _PyJitRef s_start_w = mj_emit_node(
                              &be,
                              _PyJitB_val_FromInlineInt(_PyMethodJit_BeConst(&be, _PyJIT_REP_I64, vl->const_start)),
                              _PyJIT_REP_WORD);
    _PyJitRef s_stop_w = mj_emit_node(
                             &be,
                             _PyJitB_val_FromInlineInt(_PyMethodJit_BeConst(&be, _PyJIT_REP_I64, vl->const_stop)),
                             _PyJIT_REP_WORD);
    _PyJitRef s_open_w = mj_emit_node(
                             &be,
                             _PyJitB_val_FromInlineInt(_PyMethodJit_BeConst(&be, _PyJIT_REP_I64, vl->slice_open_stop)),
                             _PyJIT_REP_WORD);
    _PyJitRef s_args[5] = {
        _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&_PyMethodRuntime_ViterSnapshotListSlice),
        _PyMethodJit_BeLoadHome(&be, vl->seq1_slot),
        s_start_w,
        s_stop_w,
        s_open_w,
    };
    int32_t s_succs[2] = { snap_ok_bid, err_bid };
    int16_t s_pslots[2] = { (int16_t)snap_tpl, -1 };
    _PyMethodCfg_SetCases(m, jit_block_id(be.bid), _PyJIT_OP_call_CValue3,
                          s_args, 5, _PyJIT_NO_REF, 2, 0,
                          s_succs, s_pslots, NULL);

    _PyMethodJit_BeInit(&be, m, snap_ok_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef snap_v = mj_load_tpl(&be, JIT_TPL_SLOT(snap_tpl), _PyJIT_REP_WORD);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Ne, snap_v,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD,
                                          (int64_t)_PyValue_Word(PyValue_None)),
                     done_bid) < 0) {
        return -1;
    }
    _PyJitRef snap_cur = mj_emit_node(
                             &be,
                             _PyJitB_val_TagIndex(_PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT | MJ_VITER_LEN2_BIT)),
                             _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreHome(&be, vl->it_slot, snap_v);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot, snap_cur);
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(header_bid));

    _PyMethodCfg_SetExitRaise(m, jit_block_id(err_bid), vl->prologue_w, 0, 0);

    _PyMethodJit_BeInit(&be, m, tup_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef to = mj_emit_node(
                       &be,
                       _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, vl->seq1_slot)),
                       _PyJIT_REP_PTR);
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &be, to, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ttp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     str_bid) < 0) {
        return -1;
    }
    /* Alias the original tuple without slicing only when the slice is empty
     * (done_bid) or spans the full tuple [0:len] (matching PyTuple_GetSlice's
     * identity return).  Strict subslices bail to the interpreter slice so
     * excluded elements are not retained past `a = None` in the loop body. */
    _PyJitRef tslen = _PyMethodJit_BeLoadFieldCached(
        &be, to, JIT_FIELD(Tuple_size), _PyJIT_REP_SIZE, -1);
    _PyJitRef tst = viter_emit_clamp_bound(&be, tslen, vl->const_start);
    _PyJitRef ten = vl->slice_open_stop
        ? tslen : viter_emit_clamp_bound(&be, tslen, vl->const_stop);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Lt, tst, ten, done_bid) < 0) {
        return -1;
    }
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, tst,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0),
                     bail_bid) < 0) {
        return -1;
    }
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ten, tslen, bail_bid) < 0) {
        return -1;
    }
    /* Mark LEN2_BIT so materialization advances an iterator over the original
     * full tuple rather than building a truncated suffix slice that would
     * prematurely release consumed prefix elements mid-loop. */
    _PyJitRef tup_v = _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadHome(&be, vl->seq1_slot));
    _PyJitRef tup_cur = mj_emit_node(
                            &be,
                            _PyJitB_val_TagIndex(_PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT | MJ_VITER_LEN2_BIT)),
                            _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreHome(&be, vl->it_slot, tup_v);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot, tup_cur);
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(header_bid));

    _PyMethodJit_BeInit(&be, m, str_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef so = mj_emit_node(
                       &be,
                       _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, vl->seq1_slot)),
                       _PyJIT_REP_PTR);
    _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
        &be, so, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, stp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyUnicode_Type),
                     bail_bid) < 0) {
        return -1;
    }
    if (be_guard_compact_ascii(&be, so, bail_bid) < 0) {
        return -1;
    }
    mj_store_tpl(&be, JIT_TPL_SLOT(len_tpl),
        _PyMethodJit_BeLoadFieldCached(&be, so, JIT_FIELD(Unicode_length), _PyJIT_REP_SIZE, -1));
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(bounds_bid));

    _PyMethodJit_BeInit(&be, m, bounds_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef slen = mj_load_tpl(&be, JIT_TPL_SLOT(len_tpl), _PyJIT_REP_I64);
    _PyJitRef st = viter_emit_clamp_bound(&be, slen, vl->const_start);
    _PyJitRef en = vl->slice_open_stop
        ? slen : viter_emit_clamp_bound(&be, slen, vl->const_stop);
    mj_store_tpl(&be, JIT_TPL_SLOT(start_tpl), st);
    _PyJitRef non_empty = mj_emit_node(&be, _PyJitB_arith_Lt(st, en), _PyJIT_REP_BOOL);
    _PyMethodCfg_SetBranch(be.m, jit_block_id(be.bid), non_empty,
                           jit_block_id(init_bid), jit_block_id(done_bid));

    _PyMethodJit_BeInit(&be, m, init_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sv_dup = _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadHome(&be, vl->seq1_slot));
    _PyJitRef st_i = mj_load_tpl(&be, JIT_TPL_SLOT(start_tpl), _PyJIT_REP_I64);
    _PyJitRef tagged = mj_emit_node(
                           &be,
                           _PyJitB_arith_Or(st_i, _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT)),
                           _PyJIT_REP_SIZE);
    _PyJitRef cur = mj_emit_node(&be, _PyJitB_val_TagIndex(tagged), _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreHome(&be, vl->it_slot, sv_dup);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot, cur);
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(header_bid));
    return m->failed ? -1 : 0;
}

int
_PyMethodSpecial_ExpandVirtualIterPrologue(MJMethod *m, uint32_t w)
{
    int vid = m->winfo[w].viter_id;
    assert(vid >= 0 && vid < m->regions.nviter_loops);
    MJVirtualIterLoop *vl = &m->regions.viters[vid];
    int32_t entry_bid = m->winfo[w].entry_block;
    int32_t bail_bid = _PyMethodCfg_GetInterpretBlock(m, vl->prologue_w).v;
    int32_t header_bid = _PyMethodJit_TargetWordBlock(m, vl->for_w);
    int32_t done_bid = _PyMethodJit_TargetWordBlock(m, vl->done_w);
    if (bail_bid < 0 || header_bid < 0 || done_bid < 0) {
        return -1;
    }
    vl->header_bid = header_bid;
    vl->done_bid = done_bid;

    int32_t check_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (check_bid < 0) {
        return -1;
    }
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    if (vl->kind != MJ_VITER_SLICE) {
        int need_b = vl->is_builtin_fn ||
            (vl->kind == MJ_VITER_ENUM_ADJ_ZIP && vl->is_builtin_fn2);
        if (_PyMethodJit_EmitBakedGlobalGuards(&be, need_b, _PyJIT_NO_REF, bail_bid) < 0) {
            return -1;
        }
    }
    JitTplSlot enum_start_slot = JIT_TPL_SLOT(0);
    if (vl->kind == MJ_VITER_ENUM && !vl->has_const_start) {
        uint16_t next_slot = 0;
        if (!special_try_alloc_tpl(m, &next_slot, 1, &enum_start_slot)) {
            m->failed = 1;
            return -1;
        }
        _PyJitRef st = _PyMethodJit_BeLoadHome(&be, vl->start_slot);
        if (_PyMethodJit_BeEmitGuard(
                &be, mj_emit_node(&be, _PyJitB_val_BothInlineInt(st, st), _PyJIT_REP_BOOL),
                bail_bid) < 0) {
            return -1;
        }
        /* Capture validated inline int start before any allocation or guard. */
        mj_store_tpl(&be, enum_start_slot, st);
    }
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(check_bid));

    if (vl->kind == MJ_VITER_ENUM) {
        if (vl->has_const_start) {
            int32_t init_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
            if (init_bid < 0 ||
                viter_emit_seq_type_guard(m, w, check_bid, vl->seq1_slot, 1, 1,
                                          init_bid, bail_bid) < 0) {
                return -1;
            }
            _PyMethodJit_BeInit(&be, m, init_bid, w, MJ_FRAME_LIVE, NULL);
            _PyJitRef sv = _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadHome(&be, vl->seq1_slot));
            _PyJitRef cur = mj_emit_node(
                                &be,
                                _PyJitB_val_TagIndex(_PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT)),
                                _PyJIT_REP_WORD);
            _PyMethodJit_BeStoreHome(&be, vl->it_slot, sv);
            _PyMethodJit_BeStoreHome(&be, vl->cur_slot, cur);
            _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(header_bid));
            return m->failed ? -1 : 0;
        }
        /* Capture both seq1 and dynamic start into an owned immutable
         * 2-tuple in vl->it_slot so mutating start_slot via frame.f_locals or
         * rebinding never alters virtual enumerate or materialization. */
        int32_t alloc_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        int32_t init_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        int32_t err_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        if (alloc_bid < 0 || init_bid < 0 || err_bid < 0 ||
            viter_emit_seq_type_guard(m, w, check_bid, vl->seq1_slot, 1, 1,
                                      alloc_bid, bail_bid) < 0) {
            return -1;
        }
        uint16_t next_slot = (uint16_t)(enum_start_slot.idx + 1u);
        JitTplSlot pair_tpl = JIT_TPL_SLOT_NONE;
        if (!special_try_alloc_tpl(m, &next_slot, 1, &pair_tpl)) {
            m->failed = 1;
            return -1;
        }
        _PyMethodJit_BeInit(&be, m, alloc_bid, w, MJ_FRAME_LIVE, NULL);
        _PyMethodJit_BePublishIp(&be);
        _PyJitRef a_arg = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 2);
        int32_t a_succs[2] = { init_bid, err_bid };
        int16_t a_pslots[2] = { (int16_t)pair_tpl.idx, -1 };
        _PyMethodCfg_SetCases(m, jit_block_id(be.bid), _PyJIT_OP_obj_AllocTuple,
                              &a_arg, 1, _PyJIT_NO_REF, 2, 0,
                              a_succs, a_pslots, NULL);

        _PyMethodCfg_SetExitRaise(m, jit_block_id(err_bid), vl->prologue_w, 0, 0);

        _PyMethodJit_BeInit(&be, m, init_bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef pair = mj_load_tpl(&be, pair_tpl, _PyJIT_REP_WORD);
        _PyJitRef pv = mj_emit_node(&be, _PyJitB_val_AsObject(pair), _PyJIT_REP_PTR);
        _PyJitRef s1 = _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadHome(&be, vl->seq1_slot));
        _PyJitRef st_cap = mj_load_tpl(&be, enum_start_slot, _PyJIT_REP_WORD);
        _PyMethodJit_BeInitField(&be, pv, JIT_FIELD(Tuple_items), 0, s1);
        _PyMethodJit_BeInitField(&be, pv, JIT_FIELD(Tuple_items), 1, st_cap);
        mj_emit_node(&be, _PyJitB_obj_TupleTrack(pv), _PyJIT_REP_NONE);
        _PyJitRef cur = mj_emit_node(
                            &be,
                            _PyJitB_val_TagIndex(_PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT)),
                            _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreHome(&be, vl->it_slot, pair);
        _PyMethodJit_BeStoreHome(&be, vl->cur_slot, cur);
        _PyMethodCfg_SetJump(m, jit_block_id(init_bid), jit_block_id(header_bid));
        return m->failed ? -1 : 0;
    }

    if (vl->kind == MJ_VITER_ZIP2) {
        int32_t check2_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        int32_t alloc_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        int32_t init_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        int32_t err_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        if (check2_bid < 0 || alloc_bid < 0 || init_bid < 0 || err_bid < 0 ||
            viter_emit_seq_type_guard(m, w, check_bid, vl->seq1_slot, 1, 1,
                                      check2_bid, bail_bid) < 0 ||
            viter_emit_seq_type_guard(m, w, check2_bid, vl->seq2_slot, 1, 1,
                                      alloc_bid, bail_bid) < 0) {
            return -1;
        }
        uint16_t next_slot = 0;
        JitTplSlot pair_tpl = JIT_TPL_SLOT_NONE;
        if (!special_try_alloc_tpl(m, &next_slot, 1, &pair_tpl)) {
            m->failed = 1;
            return -1;
        }
        /* Capture both seq1 and seq2 into an owned 2-tuple in vl->it_slot
         * so mutating seq2_slot via frame.f_locals or rebinding never alters
         * virtual iteration or materialization. */
        _PyMethodJit_BeInit(&be, m, alloc_bid, w, MJ_FRAME_LIVE, NULL);
        _PyMethodJit_BePublishIp(&be);
        _PyJitRef a_arg = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 2);
        int32_t a_succs[2] = { init_bid, err_bid };
        int16_t a_pslots[2] = { (int16_t)pair_tpl.idx, -1 };
        _PyMethodCfg_SetCases(m, jit_block_id(be.bid), _PyJIT_OP_obj_AllocTuple,
                              &a_arg, 1, _PyJIT_NO_REF, 2, 0,
                              a_succs, a_pslots, NULL);

        _PyMethodCfg_SetExitRaise(m, jit_block_id(err_bid), vl->prologue_w, 0, 0);

        _PyMethodJit_BeInit(&be, m, init_bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef pair = mj_load_tpl(&be, pair_tpl, _PyJIT_REP_WORD);
        _PyJitRef pv = mj_emit_node(&be, _PyJitB_val_AsObject(pair), _PyJIT_REP_PTR);
        _PyJitRef s1 = _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadHome(&be, vl->seq1_slot));
        _PyJitRef s2 = _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadHome(&be, vl->seq2_slot));
        _PyMethodJit_BeInitField(&be, pv, JIT_FIELD(Tuple_items), 0, s1);
        _PyMethodJit_BeInitField(&be, pv, JIT_FIELD(Tuple_items), 1, s2);
        mj_emit_node(&be, _PyJitB_obj_TupleTrack(pv), _PyJIT_REP_NONE);
        _PyJitRef cur = mj_emit_node(
                            &be,
                            _PyJitB_val_TagIndex(_PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT)),
                            _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreHome(&be, vl->it_slot, pair);
        _PyMethodJit_BeStoreHome(&be, vl->cur_slot, cur);
        _PyMethodCfg_SetJump(m, jit_block_id(init_bid), jit_block_id(header_bid));
        return m->failed ? -1 : 0;
    }

    if (vl->kind == MJ_VITER_ADJ_ZIP || vl->kind == MJ_VITER_ENUM_ADJ_ZIP) {
        return viter_emit_adj_zip_prologue(
            m, w, vl, check_bid, header_bid, done_bid, bail_bid);
    }
    return viter_emit_slice_prologue(
        m, w, vl, check_bid, header_bid, done_bid, bail_bid);
}

/* Emit a cold materialization trampoline for vl that replaces (it_slot, cur_slot)
 * with a real Python iterator before jumping to target_exit_bid. */
static int32_t
viter_emit_materialize_tramp(MJMethod *m, int vid, const MJVirtualIterLoop *vl,
                             uint32_t exit_w, int32_t target_exit_bid)
{
    int32_t entry_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t call_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t ok_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t err_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (entry_bid < 0 || call_bid < 0 || ok_bid < 0 || err_bid < 0) {
        return -1;
    }
    _PyMethodCfg_SetViterMatId(m, jit_block_id(entry_bid), (int8_t)vid);
    _PyMethodCfg_SetViterMatId(m, jit_block_id(call_bid), (int8_t)vid);
    uint16_t next_slot = 0;
    JitTplSlot mat_tpl_slot = JIT_TPL_SLOT_NONE;
    if (!special_try_alloc_tpl(m, &next_slot, 1, &mat_tpl_slot)) {
        m->failed = 1;
        return -1;
    }
    uint16_t mat_tpl = mat_tpl_slot.idx;

    /* Guard: only materialize if cur_slot still carries MJ_VITER_TAG_BIT
     * (and for pair-captured viters, it_slot is an exact 2-tuple). */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, exit_w, MJ_FRAME_LIVE, NULL);
    if (viter_emit_guard_viter_tag(&be, vl->cur_slot, target_exit_bid, NULL) < 0) {
        return -1;
    }
    if (viter_uses_capture_pair(vl) &&
        viter_emit_guard_capture_pair(&be, vl->it_slot, target_exit_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(call_bid));

    /* Call the appropriate materializer via _PyJIT_OP_call_CValue2 / 3. */
    _PyMethodJit_BeInit(&be, m, call_bid, exit_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef cur2 = _PyMethodJit_BeLoadHome(&be, vl->cur_slot);
    _PyJitRef raw2 = mj_emit_node(&be, _PyJitB_val_UntagIndex(cur2), _PyJIT_REP_I64);
    _PyJitRef idx = mj_emit_node(
                        &be,
                        _PyJitB_arith_And(raw2, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, MJ_VITER_IDX_MASK)),
                        _PyJIT_REP_I64);
    if (vl->kind == MJ_VITER_SLICE) {
        /* When LEN2_BIT is set, it_slot already holds the exact sliced list or
         * tuple; strip the virtual cursor tag bits to hand off an indexed
         * cursor directly (matching IterOpen & upstream CPython with zero
         * iterator allocation). */
        int32_t unsliced_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        int32_t sliced_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        if (unsliced_bid < 0 || sliced_bid < 0) {
            return -1;
        }
        _PyMethodCfg_SetViterMatId(m, jit_block_id(unsliced_bid), (int8_t)vid);
        _PyMethodCfg_SetViterMatId(m, jit_block_id(sliced_bid), (int8_t)vid);
        _PyJitRef l2 = mj_emit_node(
            &be,
            _PyJitB_arith_And(raw2, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, MJ_VITER_LEN2_BIT)),
            _PyJIT_REP_I64);
        _PyJitRef is_sl = mj_emit_node(
            &be,
            _PyJitB_arith_Ne(l2, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0)),
            _PyJIT_REP_BOOL);
        _PyMethodCfg_SetBranch(m, jit_block_id(be.bid), is_sl,
                               jit_block_id(sliced_bid),
                               jit_block_id(unsliced_bid));

        _PyMethodJit_BeInit(&be, m, sliced_bid, exit_w, MJ_FRAME_LIVE, NULL);
        _PyJitRef scur = _PyMethodJit_BeLoadHome(&be, vl->cur_slot);
        _PyJitRef sraw = mj_emit_node(&be, _PyJitB_val_UntagIndex(scur), _PyJIT_REP_I64);
        _PyJitRef sidx = mj_emit_node(
            &be,
            _PyJitB_arith_And(sraw, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, MJ_VITER_IDX_MASK)),
            _PyJIT_REP_I64);
        _PyJitRef plain_cur = mj_emit_node(&be, _PyJitB_val_TagIndex(sidx), _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreHome(&be, vl->cur_slot, plain_cur);
        _PyMethodCfg_SetJump(m, jit_block_id(be.bid), jit_block_id(target_exit_bid));

        _PyMethodJit_BeInit(&be, m, unsliced_bid, exit_w, MJ_FRAME_LIVE, NULL);
        cur2 = _PyMethodJit_BeLoadHome(&be, vl->cur_slot);
        raw2 = mj_emit_node(&be, _PyJitB_val_UntagIndex(cur2), _PyJIT_REP_I64);
        idx = mj_emit_node(
            &be,
            _PyJitB_arith_And(raw2, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, MJ_VITER_IDX_MASK)),
            _PyJIT_REP_I64);
    }
    _PyMethodJit_BePublishIp(&be);
    _PyJitRef idx_w = mj_emit_node(&be, _PyJitB_val_FromInlineInt(idx), _PyJIT_REP_WORD);
    _PyJitRef seq_w = _PyMethodJit_BeLoadHome(&be, vl->it_slot);

    uint16_t mat_op;
    uint8_t mat_nargs;
    _PyJitRef mat_args[5];
    if (vl->kind == MJ_VITER_ENUM) {
        _PyJitRef enum_seq_w = vl->has_const_start
            ? seq_w : viter_load_seq_val(&be, vl->it_slot, 0);
        _PyJitRef start_w = vl->has_const_start
            ? mj_emit_node(
                  &be,
                  _PyJitB_val_FromInlineInt(_PyMethodJit_BeConst(&be, _PyJIT_REP_I64, vl->const_start)),
                  _PyJIT_REP_WORD)
            : viter_load_seq_val(&be, vl->it_slot, 1);
        _PyJitRef cur_item_w = (vl->has_unpack2 && vl->dst1_slot >= 0)
            ? _PyMethodJit_BeLoadHome(&be, vl->dst1_slot)
            : _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);
        mat_op = _PyJIT_OP_call_CValue3;
        mat_nargs = 5;
        mat_args[0] = _PyMethodJit_BeConst(
            &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&_PyMethodRuntime_ViterMaterializeEnum);
        mat_args[1] = enum_seq_w;
        mat_args[2] = idx_w;
        mat_args[3] = start_w;
        mat_args[4] = cur_item_w;
    }
    else if (vl->kind == MJ_VITER_ZIP2) {
        _PyJitRef v0_w, v1_w;
        if (vl->has_unpack2 && vl->dst0_slot >= 0 && vl->dst1_slot >= 0) {
            v0_w = _PyMethodJit_BeLoadHome(&be, vl->dst0_slot);
            v1_w = _PyMethodJit_BeLoadHome(&be, vl->dst1_slot);
        }
        else if (vl->item_slot >= 0) {
            v0_w = _PyMethodJit_BeLoadHome(&be, vl->item_slot);
            v1_w = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);
        }
        else {
            v0_w = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);
            v1_w = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);
        }
        mat_op = _PyJIT_OP_call_CValue3;
        mat_nargs = 5;
        mat_args[0] = _PyMethodJit_BeConst(
            &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&_PyMethodRuntime_ViterMaterializeZip2);
        mat_args[1] = seq_w;
        mat_args[2] = idx_w;
        mat_args[3] = v0_w;
        mat_args[4] = v1_w;
    }
    else if (vl->kind == MJ_VITER_ADJ_ZIP || vl->kind == MJ_VITER_ENUM_ADJ_ZIP) {
        int adj_mode = (vl->kind == MJ_VITER_ENUM_ADJ_ZIP)
            ? 1 : (!vl->has_unpack2 ? 2 : 0);
        _PyJitRef mode_w = mj_emit_node(
                              &be,
                              _PyJitB_val_FromInlineInt(_PyMethodJit_BeConst(&be, _PyJIT_REP_I64, adj_mode)),
                              _PyJIT_REP_WORD);
        mat_op = _PyJIT_OP_call_CValue2;
        mat_nargs = 4;
        mat_args[0] = _PyMethodJit_BeConst(
            &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&_PyMethodRuntime_ViterMaterializeAdjZip);
        mat_args[1] = seq_w;
        mat_args[2] = idx_w;
        mat_args[3] = mode_w;
    }
    else {
        _PyJitRef raw_w = mj_emit_node(&be, _PyJitB_val_FromInlineInt(raw2), _PyJIT_REP_WORD);
        _PyJitRef stop_w = mj_emit_node(
                               &be,
                               _PyJitB_val_FromInlineInt(_PyMethodJit_BeConst(&be, _PyJIT_REP_I64, vl->const_stop)),
                               _PyJIT_REP_WORD);
        _PyJitRef open_w = mj_emit_node(
                               &be,
                               _PyJitB_val_FromInlineInt(_PyMethodJit_BeConst(&be, _PyJIT_REP_I64, vl->slice_open_stop)),
                               _PyJIT_REP_WORD);
        mat_op = _PyJIT_OP_call_CValue3;
        mat_nargs = 5;
        mat_args[0] = _PyMethodJit_BeConst(
            &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&_PyMethodRuntime_ViterMaterializeSlice);
        mat_args[1] = seq_w;
        mat_args[2] = raw_w;
        mat_args[3] = stop_w;
        mat_args[4] = open_w;
    }
    int32_t mat_succs[2] = { ok_bid, err_bid };
    int16_t mat_pslots[2] = { (int16_t)mat_tpl, -1 };
    _PyMethodCfg_SetCases(m, jit_block_id(be.bid), mat_op,
                          mat_args, mat_nargs, _PyJIT_NO_REF, 2, 1,
                          mat_succs, mat_pslots, NULL);

    /* Install materialized real iterator, clear cur_slot, close old it_slot. */
    _PyMethodJit_BeInit(&be, m, ok_bid, exit_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef mat_it = mj_load_tpl(&be, JIT_TPL_SLOT(mat_tpl), _PyJIT_REP_WORD);
    _PyJitRef old_it = _PyMethodJit_BeLoadHome(&be, vl->it_slot);
    _PyMethodJit_BeStoreHome(&be, vl->it_slot, mat_it);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot,
                             _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0));
    _PyMethodJit_BeClose(&be, old_it);
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(target_exit_bid));

    /* Only attach ROP_POINT_ForIter_Failed when raising at vl->for_w;
     * body exit words use generic raise ingress (0) to avoid mismatched
     * checkpoint metadata. */
    _PyMethodCfg_SetExitRaise(m, jit_block_id(err_bid), exit_w,
                              (exit_w == vl->for_w) ? ROP_POINT_ForIter_Failed : 0,
                              0);
    return entry_bid;
}

typedef struct {
    uint32_t w;
    int32_t step_bid;
    int32_t body_bid;
    int32_t exhaust_bid;
    int32_t mat_for_bid;
    int32_t err_bid;
    uint16_t idx_tpl;
    uint16_t raw_tpl;
    uint16_t e0_tpl;
    uint16_t e1_tpl;
    uint16_t tup_tpl;
} MJViterHdrCtx;

static int
viter_emit_enum_header(MJMethod *m, int vid, const MJVirtualIterLoop *vl,
                       const MJViterHdrCtx *hc)
{
    MJBlockEmit be;
    int32_t pub_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t ovf_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (pub_bid < 0 || ovf_bid < 0 ||
        viter_emit_seq_step_ex(m, hc->w, hc->step_bid, vl->it_slot,
                               vl->has_const_start ? -1 : 0, vid,
                               hc->idx_tpl, hc->e1_tpl,
                               pub_bid, hc->exhaust_bid, hc->mat_for_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetViterHdrId(m, jit_block_id(pub_bid), (int8_t)vid);
    _PyMethodCfg_SetViterHdrId(m, jit_block_id(ovf_bid), (int8_t)vid);
    _PyMethodJit_BeInit(&be, m, ovf_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BeClose(&be, mj_load_tpl(&be, JIT_TPL_SLOT(hc->e1_tpl), _PyJIT_REP_WORD));
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(hc->mat_for_bid));

    _PyMethodJit_BeInit(&be, m, pub_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef si = mj_load_tpl(&be, JIT_TPL_SLOT(hc->idx_tpl), _PyJIT_REP_I64);
    _PyJitRef st_i;
    if (vl->has_const_start) {
        st_i = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, vl->const_start);
    }
    else {
        /* Load captured immutable start from it_slot 2-tuple (never start_slot). */
        _PyJitRef st_w = viter_load_seq_val(&be, vl->it_slot, 1);
        if (_PyMethodJit_BeEmitGuard(
                &be, mj_emit_node(&be, _PyJitB_val_BothInlineInt(st_w, st_w), _PyJIT_REP_BOOL),
                ovf_bid) < 0) {
            return -1;
        }
        st_i = mj_emit_node(&be, _PyJitB_val_IntIndex(st_w), _PyJIT_REP_I64);
    }
    _PyJitRef cnt = be_arith_i64(&be, _PyJIT_OP_arith_Add, st_i, si);
    if (be_guard_inline_i64(&be, cnt, ovf_bid) < 0) {
        return -1;
    }
    _PyJitRef cnt_w = mj_emit_node(&be, _PyJitB_val_FromInlineInt(cnt), _PyJIT_REP_WORD);
    _PyJitRef next_i = be_arith_i64(
        &be, _PyJIT_OP_arith_Add, si,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1));
    _PyJitRef next_raw = mj_emit_node(
                             &be,
                             _PyJitB_arith_Or(next_i, _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT)),
                             _PyJIT_REP_SIZE);
    _PyJitRef next_cur = mj_emit_node(&be, _PyJitB_val_TagIndex(next_raw), _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot, next_cur);
    _PyJitRef elem = mj_load_tpl(&be, JIT_TPL_SLOT(hc->e1_tpl), _PyJIT_REP_WORD);
    _PyJitRef old0 = _PyMethodJit_BeLoadHome(&be, vl->dst0_slot);
    _PyMethodJit_BeStoreHome(&be, vl->dst0_slot, cnt_w);
    _PyMethodJit_BeClose(&be, old0);
    _PyJitRef old1 = _PyMethodJit_BeLoadHome(&be, vl->dst1_slot);
    _PyMethodJit_BeStoreHome(&be, vl->dst1_slot, elem);
    _PyMethodJit_BeClose(&be, old1);
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(hc->body_bid));
    return m->failed ? -1 : 0;
}

static int
viter_emit_zip2_header(MJMethod *m, int vid, const MJVirtualIterLoop *vl,
                       const MJViterHdrCtx *hc)
{
    MJBlockEmit be;
    int32_t step2_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t exhaust1_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t exhaust2_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t fail2_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t pub_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (step2_bid < 0 || exhaust1_bid < 0 || exhaust2_bid < 0 ||
        fail2_bid < 0 || pub_bid < 0)
    {
        return -1;
    }
    if (viter_emit_seq_step_ex(m, hc->w, hc->step_bid, vl->it_slot, 0, vid,
                               hc->idx_tpl, hc->e0_tpl,
                               step2_bid, exhaust1_bid, hc->mat_for_bid) < 0 ||
        viter_emit_seq_step_ex(m, hc->w, step2_bid, vl->it_slot, 1, vid,
                               hc->idx_tpl, hc->e1_tpl,
                               pub_bid, exhaust2_bid, fail2_bid) < 0) {
        return -1;
    }
    /* Match CPython's zip_next exhaustion teardown order via retire.h. */
    _PyMethodJit_BeInit(&be, m, exhaust1_bid, hc->w, MJ_FRAME_LIVE, NULL);
    if (mj_retire_zip2_first(&be, vl->it_slot, vl->cur_slot) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(vl->done_bid));

    _PyMethodJit_BeInit(&be, m, exhaust2_bid, hc->w, MJ_FRAME_LIVE, NULL);
    if (mj_retire_zip2_second(&be, vl->it_slot, vl->cur_slot,
                              (uint16_t)hc->e0_tpl) < 0)
    {
        return -1;
    }
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(vl->done_bid));

    _PyMethodJit_BeInit(&be, m, fail2_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BeClose(&be, mj_load_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl), _PyJIT_REP_WORD));
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(hc->mat_for_bid));

    if (vl->has_unpack2) {
        _PyMethodJit_BeInit(&be, m, pub_bid, hc->w, MJ_FRAME_LIVE, NULL);
        _PyJitRef si = mj_load_tpl(&be, JIT_TPL_SLOT(hc->idx_tpl), _PyJIT_REP_I64);
        _PyJitRef next_i = be_arith_i64(
            &be, _PyJIT_OP_arith_Add, si,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1));
        _PyJitRef next_raw = mj_emit_node(
                                 &be,
                                 _PyJitB_arith_Or(next_i, _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT)),
                                 _PyJIT_REP_SIZE);
        _PyMethodJit_BeStoreHome(&be, vl->cur_slot,
            mj_emit_node(&be, _PyJitB_val_TagIndex(next_raw), _PyJIT_REP_WORD));
        _PyJitRef v0 = mj_load_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl), _PyJIT_REP_WORD);
        _PyJitRef v1 = mj_load_tpl(&be, JIT_TPL_SLOT(hc->e1_tpl), _PyJIT_REP_WORD);
        _PyJitRef old0 = _PyMethodJit_BeLoadHome(&be, vl->dst0_slot);
        _PyMethodJit_BeStoreHome(&be, vl->dst0_slot, v0);
        _PyMethodJit_BeClose(&be, old0);
        _PyJitRef old1 = _PyMethodJit_BeLoadHome(&be, vl->dst1_slot);
        _PyMethodJit_BeStoreHome(&be, vl->dst1_slot, v1);
        _PyMethodJit_BeClose(&be, old1);
        _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(hc->body_bid));
        return m->failed ? -1 : 0;
    }

    int32_t fill_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t alloc_err_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (fill_bid < 0 || alloc_err_bid < 0) {
        return -1;
    }
    _PyMethodJit_BeInit(&be, m, pub_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&be);
    _PyJitRef a_arg = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 2);
    int32_t a_succs[2] = { fill_bid, alloc_err_bid };
    int16_t a_pslots[2] = { (int16_t)hc->tup_tpl, -1 };
    _PyMethodCfg_SetCases(m, jit_block_id(be.bid), _PyJIT_OP_obj_AllocTuple,
                          &a_arg, 1, _PyJIT_NO_REF, 2, 0,
                          a_succs, a_pslots, NULL);

    _PyMethodJit_BeInit(&be, m, alloc_err_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BeCloseEx(&be, mj_load_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl), _PyJIT_REP_WORD), 1);
    _PyMethodJit_BeCloseEx(&be, mj_load_tpl(&be, JIT_TPL_SLOT(hc->e1_tpl), _PyJIT_REP_WORD), 1);
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(hc->err_bid));

    _PyMethodJit_BeInit(&be, m, fill_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef t = mj_load_tpl(&be, JIT_TPL_SLOT(hc->tup_tpl), _PyJIT_REP_WORD);
    _PyJitRef tv = mj_emit_node(&be, _PyJitB_val_AsObject(t), _PyJIT_REP_PTR);
    _PyMethodJit_BeInitField(&be, tv, JIT_FIELD(Tuple_items), 0,
        mj_load_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl), _PyJIT_REP_WORD));
    _PyMethodJit_BeInitField(&be, tv, JIT_FIELD(Tuple_items), 1,
        mj_load_tpl(&be, JIT_TPL_SLOT(hc->e1_tpl), _PyJIT_REP_WORD));
    mj_emit_node(&be, _PyJitB_obj_TupleTrack(tv), _PyJIT_REP_NONE);
    _PyJitRef si = mj_load_tpl(&be, JIT_TPL_SLOT(hc->idx_tpl), _PyJIT_REP_I64);
    _PyJitRef next_i = be_arith_i64(
        &be, _PyJIT_OP_arith_Add, si,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1));
    _PyJitRef next_raw = mj_emit_node(
                             &be,
                             _PyJitB_arith_Or(next_i, _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT)),
                             _PyJIT_REP_SIZE);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot,
        mj_emit_node(&be, _PyJitB_val_TagIndex(next_raw), _PyJIT_REP_WORD));
    _PyJitRef old_item = _PyMethodJit_BeLoadHome(&be, vl->item_slot);
    _PyMethodJit_BeStoreHome(&be, vl->item_slot, t);
    _PyMethodJit_BeClose(&be, old_item);
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(hc->body_bid));
    return m->failed ? -1 : 0;
}

/* Finish a post-SlotStep / post-RefillPair (drain_after=1) exit block: jump to
 * target_bid with an explicit fast-drain observer fence attributing origin
 * src_w -> dst_w so no exit path can omit the Rule V68 fence (including bail
 * paths whose target an outer virtual iterator wraps in a materialization
 * trampoline). */
static void
viter_finish_slot_step_jump(MJMethod *m, MJBlockEmit *be, int32_t target_bid,
                            uint32_t src_w, uint32_t dst_w)
{
    JitBlockId bid = jit_block_id(be->bid);
    _PyMethodCfg_SetJump(m, bid, jit_block_id(target_bid));
    _PyMethodCfg_SetFastDrainAfter(m, bid, 1);
    _PyMethodCfg_SetTermLoc(m, bid, mj_make_drain_loc(m, src_w, dst_w));
}

static int
viter_emit_adj_zip_header(MJMethod *m, const MJVirtualIterLoop *vl, const MJViterHdrCtx *hc)
{
    MJBlockEmit be;
    int has_res_pair = (vl->kind == MJ_VITER_ADJ_ZIP && !vl->has_unpack2);
    int pair_idx = has_res_pair ? 0 : -1;
    int32_t tup_step_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t adv_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t pub_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (tup_step_bid < 0 || adv_bid < 0 || pub_bid < 0) {
        return -1;
    }

    _PyMethodJit_BeInit(&be, m, hc->step_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sv = viter_load_seq_val(&be, vl->it_slot, pair_idx);
    if (viter_emit_guard_is_object(&be, sv, hc->mat_for_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(&be, _PyJitB_val_AsObject(sv), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     tup_step_bid) < 0) {
        return -1;
    }
    _PyJitRef ti = mj_load_tpl(&be, JIT_TPL_SLOT(hc->idx_tpl), _PyJIT_REP_SIZE);
    _PyJitRef ti1 = be_arith_i64(&be, _PyJIT_OP_arith_Add, ti,
                                 _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1));
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
        &be, obj, JIT_FIELD(Tuple_size), _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, ti1, tsz, hc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef te0 = _PyMethodJit_BeDup(&be,
        _PyMethodJit_BeLoadFieldIndexed(&be, obj, ti, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD));
    _PyJitRef te1 = _PyMethodJit_BeDup(&be,
        _PyMethodJit_BeLoadFieldIndexed(&be, obj, ti1, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD));
    mj_store_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl), te0);
    mj_store_tpl(&be, JIT_TPL_SLOT(hc->e1_tpl), te1);
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(adv_bid));

    _PyMethodJit_BeInit(&be, m, tup_step_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef lo = mj_emit_node(
                       &be,
                       _PyJitB_val_AsObject(viter_load_seq_val(&be, vl->it_slot, pair_idx)),
                       _PyJIT_REP_PTR);
    _PyJitRef ltp = _PyMethodJit_BeLoadFieldCached(
        &be, lo, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ltp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyList_Type),
                     hc->mat_for_bid) < 0) {
        return -1;
    }
    _PyJitRef li = mj_load_tpl(&be, JIT_TPL_SLOT(hc->idx_tpl), _PyJIT_REP_SIZE);
    _PyJitRef li1 = be_arith_i64(&be, _PyJIT_OP_arith_Add, li,
                                 _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1));
    _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(
        &be, lo, JIT_FIELD(List_size), _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, li1, lsz, hc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef le0 = _PyMethodJit_BeDup(&be,
        _PyMethodJit_BeLoadFieldIndexed(&be, lo, li, JIT_FIELD(List_items), _PyJIT_REP_WORD));
    _PyJitRef le1 = _PyMethodJit_BeDup(&be,
        _PyMethodJit_BeLoadFieldIndexed(&be, lo, li1, JIT_FIELD(List_items), _PyJIT_REP_WORD));
    mj_store_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl), le0);
    mj_store_tpl(&be, JIT_TPL_SLOT(hc->e1_tpl), le1);
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(adv_bid));

    _PyMethodJit_BeInit(&be, m, adv_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef ni = be_arith_i64(&be, _PyJIT_OP_arith_Add,
        mj_load_tpl(&be, JIT_TPL_SLOT(hc->idx_tpl), _PyJIT_REP_I64),
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1));
    _PyJitRef nraw = mj_emit_node(
                         &be,
                         _PyJitB_arith_Or(ni, _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT)),
                         _PyJIT_REP_SIZE);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot,
        mj_emit_node(&be, _PyJitB_val_TagIndex(nraw), _PyJIT_REP_WORD));
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(pub_bid));

    if (vl->kind == MJ_VITER_ADJ_ZIP && vl->has_unpack2) {
        _PyMethodJit_BeInit(&be, m, pub_bid, hc->w, MJ_FRAME_LIVE, NULL);
        _PyJitRef v0 = mj_load_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl), _PyJIT_REP_WORD);
        _PyJitRef v1 = mj_load_tpl(&be, JIT_TPL_SLOT(hc->e1_tpl), _PyJIT_REP_WORD);
        _PyJitRef old0 = _PyMethodJit_BeLoadHome(&be, vl->dst0_slot);
        _PyMethodJit_BeStoreHome(&be, vl->dst0_slot, v0);
        _PyMethodJit_BeClose(&be, old0);
        _PyJitRef old1 = _PyMethodJit_BeLoadHome(&be, vl->dst1_slot);
        _PyMethodJit_BeStoreHome(&be, vl->dst1_slot, v1);
        _PyMethodJit_BeClose(&be, old1);
        _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(hc->body_bid));
        return m->failed ? -1 : 0;
    }

    int32_t alloc_bid = pub_bid;
    if (has_res_pair) {
        /* Mirror CPython zip_next_value(): when the cached result 2-tuple in
         * cap[1] is uniquely referenced (refcnt == 1), recycle it in place
         * and yield a new ref (refcnt -> 2); otherwise allocate a fresh
         * 2-tuple and leave cap[1] untouched. */
        int32_t recycle_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        int32_t recycle_obj_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        alloc_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        if (recycle_bid < 0 || recycle_obj_bid < 0 || alloc_bid < 0) {
            return -1;
        }

        _PyMethodJit_BeInit(&be, m, pub_bid, hc->w, MJ_FRAME_LIVE, NULL);
        _PyJitRef res_w = viter_load_seq_val(&be, vl->it_slot, 1);
        if (viter_emit_guard_is_object(&be, res_w, alloc_bid) < 0) {
            return -1;
        }
        _PyJitRef res_o = mj_emit_node(&be, _PyJitB_val_AsObject(res_w), _PyJIT_REP_PTR);
        _PyJitRef rc_full = _PyMethodJit_BeLoadFieldCached(
            &be, res_o, JIT_FIELD(Object_refcnt_full), _PyJIT_REP_I64, -1);
        _PyJitRef rc = be_arith_i64(
            &be, _PyJIT_OP_arith_And, rc_full,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0xFFFFFFFFLL));
        _PyJitRef is_unique = be_cmp_bool(
            &be, _PyJIT_OP_arith_Eq, rc,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1));
        _PyMethodCfg_SetBranch(be.m, jit_block_id(be.bid), is_unique,
                               jit_block_id(recycle_bid),
                               jit_block_id(alloc_bid));

        /* Fast zero-call inline recycle when both new items are inline ints
         * and both displaced items are uncounted (e.g. None on iter 0 or
         * inline ints on subsequent even iterations). */
        _PyMethodJit_BeInit(&be, m, recycle_bid, hc->w, MJ_FRAME_LIVE, NULL);
        _PyJitRef re0 = mj_load_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl), _PyJIT_REP_WORD);
        _PyJitRef re1 = mj_load_tpl(&be, JIT_TPL_SLOT(hc->e1_tpl), _PyJIT_REP_WORD);
        if (_PyMethodJit_BeEmitGuard(
                &be, mj_emit_node(&be, _PyJitB_val_BothInlineInt(re0, re1), _PyJIT_REP_BOOL),
                recycle_obj_bid) < 0) {
            return -1;
        }
        _PyJitRef rres_w = viter_load_seq_val(&be, vl->it_slot, 1);
        if (viter_emit_guard_is_object(&be, rres_w, recycle_obj_bid) < 0) {
            return -1;
        }
        _PyJitRef rres_o = mj_emit_node(&be, _PyJitB_val_AsObject(rres_w), _PyJIT_REP_PTR);
        _PyJitRef rold0 = _PyMethodJit_BeLoadAtOff(
            &be, rres_o, (int64_t)offsetof(PyTupleObject, ob_item[0]), _PyJIT_REP_WORD);
        if (_PyMethodJit_BeEmitGuard(
                &be, mj_emit_node(&be, _PyJitB_val_Present(rold0), _PyJIT_REP_BOOL),
                recycle_obj_bid) < 0 ||
            _PyMethodJit_BeEmitGuard(
                &be, mj_emit_node(&be, _PyJitB_val_IsUncounted(rold0), _PyJIT_REP_BOOL),
                recycle_obj_bid) < 0) {
            return -1;
        }
        _PyJitRef rold1 = _PyMethodJit_BeLoadAtOff(
            &be, rres_o, (int64_t)offsetof(PyTupleObject, ob_item[1]), _PyJIT_REP_WORD);
        if (_PyMethodJit_BeEmitGuard(
                &be, mj_emit_node(&be, _PyJitB_val_Present(rold1), _PyJIT_REP_BOOL),
                recycle_obj_bid) < 0 ||
            _PyMethodJit_BeEmitGuard(
                &be, mj_emit_node(&be, _PyJitB_val_IsUncounted(rold1), _PyJIT_REP_BOOL),
                recycle_obj_bid) < 0) {
            return -1;
        }
        _PyJitRef rres_dup = _PyMethodJit_BeDup(&be, rres_w);
        _PyMethodJit_BeStoreAtOff(
            &be, rres_o, (int64_t)offsetof(PyTupleObject, ob_item[0]), re0);
        _PyMethodJit_BeStoreAtOff(
            &be, rres_o, (int64_t)offsetof(PyTupleObject, ob_item[1]), re1);
        _PyMethodJit_BeStoreAtOff(
            &be, rres_o, (int64_t)offsetof(PyTupleObject, ob_hash),
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, -1));
        _PyJitRef rold_item = _PyMethodJit_BeLoadHome(&be, vl->item_slot);
        _PyMethodJit_BeStoreHome(&be, vl->item_slot, rres_dup);
        _PyMethodJit_BeClose(&be, rold_item);
        _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(hc->body_bid));

        /* General recycle path for counted/object elements (str, bytes, float,
         * boxed int, etc.): _PyRop_RefillPair handles hash reset, GC tracking,
         * NO_COUNTED_REFS, and releasing displaced owners. */
        _PyMethodJit_BeInit(&be, m, recycle_obj_bid, hc->w, MJ_FRAME_LIVE, NULL);
        _PyJitRef ores_w = viter_load_seq_val(&be, vl->it_slot, 1);
        _PyJitRef ores_dup = _PyMethodJit_BeDup(&be, ores_w);
        _PyJitRef oe0 = mj_load_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl), _PyJIT_REP_WORD);
        _PyJitRef oe1 = mj_load_tpl(&be, JIT_TPL_SLOT(hc->e1_tpl), _PyJIT_REP_WORD);
        _PyMethodJit_BePublishIp(&be);
        mj_emit_node(&be, _PyJitB_obj_RefillPair(ores_w, oe0, oe1), _PyJIT_REP_NONE);
        _PyJitRef oold_item = _PyMethodJit_BeLoadHome(&be, vl->item_slot);
        _PyMethodJit_BeStoreHome(&be, vl->item_slot, ores_dup);
        _PyMethodJit_BeClose(&be, oold_item);
        viter_finish_slot_step_jump(m, &be, hc->body_bid, hc->w, vl->body_start_w);
    }

    int32_t fill_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t alloc_err_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (fill_bid < 0 || alloc_err_bid < 0) {
        return -1;
    }
    _PyMethodJit_BeInit(&be, m, alloc_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&be);
    _PyJitRef a_arg = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 2);
    int32_t a_succs[2] = { fill_bid, alloc_err_bid };
    int16_t a_pslots[2] = { (int16_t)hc->tup_tpl, -1 };
    _PyMethodCfg_SetCases(m, jit_block_id(be.bid), _PyJIT_OP_obj_AllocTuple,
                          &a_arg, 1, _PyJIT_NO_REF, 2, 0,
                          a_succs, a_pslots, NULL);

    _PyMethodJit_BeInit(&be, m, alloc_err_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BeCloseEx(&be, mj_load_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl), _PyJIT_REP_WORD), 1);
    _PyMethodJit_BeCloseEx(&be, mj_load_tpl(&be, JIT_TPL_SLOT(hc->e1_tpl), _PyJIT_REP_WORD), 1);
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(hc->err_bid));

    _PyMethodJit_BeInit(&be, m, fill_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef t = mj_load_tpl(&be, JIT_TPL_SLOT(hc->tup_tpl), _PyJIT_REP_WORD);
    _PyJitRef tv = mj_emit_node(&be, _PyJitB_val_AsObject(t), _PyJIT_REP_PTR);
    _PyMethodJit_BeInitField(&be, tv, JIT_FIELD(Tuple_items), 0,
        mj_load_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl), _PyJIT_REP_WORD));
    _PyMethodJit_BeInitField(&be, tv, JIT_FIELD(Tuple_items), 1,
        mj_load_tpl(&be, JIT_TPL_SLOT(hc->e1_tpl), _PyJIT_REP_WORD));
    mj_emit_node(&be, _PyJitB_obj_TupleTrack(tv), _PyJIT_REP_NONE);
    if (vl->kind == MJ_VITER_ENUM_ADJ_ZIP) {
        _PyJitRef i_w = mj_emit_node(
                            &be,
                            _PyJitB_val_FromInlineInt(mj_load_tpl(&be, JIT_TPL_SLOT(hc->idx_tpl), _PyJIT_REP_I64)),
                            _PyJIT_REP_WORD);
        _PyJitRef old0 = _PyMethodJit_BeLoadHome(&be, vl->dst0_slot);
        _PyMethodJit_BeStoreHome(&be, vl->dst0_slot, i_w);
        _PyMethodJit_BeClose(&be, old0);
        _PyJitRef old1 = _PyMethodJit_BeLoadHome(&be, vl->dst1_slot);
        _PyMethodJit_BeStoreHome(&be, vl->dst1_slot, t);
        _PyMethodJit_BeClose(&be, old1);
    }
    else {
        _PyJitRef old_item = _PyMethodJit_BeLoadHome(&be, vl->item_slot);
        _PyMethodJit_BeStoreHome(&be, vl->item_slot, t);
        _PyMethodJit_BeClose(&be, old_item);
    }
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(hc->body_bid));
    return m->failed ? -1 : 0;
}

static int
viter_emit_slice_header(MJMethod *m, const MJVirtualIterLoop *vl, const MJViterHdrCtx *hc)
{
    MJBlockEmit be;
    int32_t tup_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t str_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t pub_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (tup_bid < 0 || str_bid < 0 || pub_bid < 0) {
        return -1;
    }

    _PyMethodJit_BeInit(&be, m, hc->step_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef lo = mj_emit_node(
                       &be,
                       _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, vl->it_slot)),
                       _PyJIT_REP_PTR);
    _PyJitRef ltp = _PyMethodJit_BeLoadFieldCached(
        &be, lo, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ltp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyList_Type),
                     tup_bid) < 0) {
        return -1;
    }
    _PyJitRef li = mj_load_tpl(&be, JIT_TPL_SLOT(hc->idx_tpl), _PyJIT_REP_I64);
    _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(
        &be, lo, JIT_FIELD(List_size), _PyJIT_REP_SIZE, -1);
    /* A list in it_slot is always a pre-sliced snapshot (LEN2_BIT set), so
     * its stop bound is lsz directly. */
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, li, lsz, hc->exhaust_bid) < 0) {
        return -1;
    }
    mj_store_tpl(
        &be,
        JIT_TPL_SLOT(hc->e0_tpl),
        _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadFieldIndexed(&be, lo, li, JIT_FIELD(List_items), _PyJIT_REP_WORD)));
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(pub_bid));

    _PyMethodJit_BeInit(&be, m, tup_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef to = mj_emit_node(
                       &be,
                       _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, vl->it_slot)),
                       _PyJIT_REP_PTR);
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &be, to, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ttp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     str_bid) < 0) {
        return -1;
    }
    _PyJitRef ti = mj_load_tpl(&be, JIT_TPL_SLOT(hc->idx_tpl), _PyJIT_REP_I64);
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
        &be, to, JIT_FIELD(Tuple_size), _PyJIT_REP_SIZE, -1);
    _PyJitRef tstop;
    if (vl->slice_open_stop) {
        tstop = tsz;
    }
    else {
        /* If LEN2_BIT is set, it_slot is an already-sliced tuple snapshot so
         * stop is tsz directly; otherwise clamp vl->const_stop against tsz. */
        _PyJitRef clamped = viter_emit_clamp_bound(&be, tsz, vl->const_stop);
        _PyJitRef sbit = mj_emit_node(
                             &be,
                             _PyJitB_arith_And(mj_load_tpl(&be, JIT_TPL_SLOT(hc->raw_tpl), _PyJIT_REP_I64), _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, MJ_VITER_LEN2_BIT)),
                             _PyJIT_REP_I64);
        _PyJitRef smask = be_arith_i64(
            &be, _PyJIT_OP_arith_Sub,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0),
            be_arith_i64(&be, _PyJIT_OP_arith_Shr, sbit,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 45)));
        _PyJitRef sdiff = be_arith_i64(&be, _PyJIT_OP_arith_Sub, tsz, clamped);
        tstop = be_arith_i64(&be, _PyJIT_OP_arith_Add, clamped,
                             be_arith_i64(&be, _PyJIT_OP_arith_And, sdiff, smask));
    }
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, ti, tstop, hc->exhaust_bid) < 0) {
        return -1;
    }
    mj_store_tpl(
        &be,
        JIT_TPL_SLOT(hc->e0_tpl),
        _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadFieldIndexed(&be, to, ti, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD)));
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(pub_bid));

    _PyMethodJit_BeInit(&be, m, str_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef so = mj_emit_node(
                       &be,
                       _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, vl->it_slot)),
                       _PyJIT_REP_PTR);
    _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
        &be, so, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, stp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyUnicode_Type),
                     hc->mat_for_bid) < 0) {
        return -1;
    }
    if (be_guard_compact_ascii(&be, so, hc->mat_for_bid) < 0) {
        return -1;
    }
    _PyJitRef si = mj_load_tpl(&be, JIT_TPL_SLOT(hc->idx_tpl), _PyJIT_REP_I64);
    _PyJitRef slen = _PyMethodJit_BeLoadFieldCached(
        &be, so, JIT_FIELD(Unicode_length), _PyJIT_REP_SIZE, -1);
    _PyJitRef sstop = vl->slice_open_stop
        ? slen : viter_emit_clamp_bound(&be, slen, vl->const_stop);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, si, sstop, hc->exhaust_bid) < 0) {
        return -1;
    }
    mj_store_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl),
        mj_emit_node(&be, _PyJitB_obj_AsciiCharAt(so, si), _PyJIT_REP_WORD));
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(pub_bid));

    _PyMethodJit_BeInit(&be, m, pub_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef praw = be_arith_i64(
        &be, _PyJIT_OP_arith_Add,
        mj_load_tpl(&be, JIT_TPL_SLOT(hc->raw_tpl), _PyJIT_REP_I64),
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot,
        mj_emit_node(&be, _PyJitB_val_TagIndex(praw), _PyJIT_REP_WORD));
    _PyJitRef old_item = _PyMethodJit_BeLoadHome(&be, vl->item_slot);
    _PyMethodJit_BeStoreHome(&be, vl->item_slot,
        mj_load_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl), _PyJIT_REP_WORD));
    _PyMethodJit_BeClose(&be, old_item);
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(hc->body_bid));
    return m->failed ? -1 : 0;
}

/* Emit cold in-unit _PyRop_SlotStep fallback for when a virtual iterator
 * loop's (it_slot, cur_slot) holds a real materialized iterator (cur_slot is
 * vacant, e.g. after a mid-loop Jump.Warm / eval_breaker materialization).
 * Keeps the remaining iterations inside the compiled unit without ping-ponging
 * to the interpreter on every step. */
static int32_t
viter_emit_slot_fallback(MJMethod *m, const MJVirtualIterLoop *vl,
                         const MJViterHdrCtx *hc, int32_t interp_for)
{
    int32_t slot_step_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t slot_item_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t slot_end_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (slot_step_bid < 0 || slot_item_bid < 0 || slot_end_bid < 0) {
        return -1;
    }

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, slot_step_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef it_v = _PyMethodJit_BeLoadHome(&be, vl->it_slot);
    if (viter_emit_guard_is_object(&be, it_v, interp_for) < 0) {
        return -1;
    }
    _PyMethodJit_BePublishIp(&be);
    _PyJitRef s_args[3] = {
        _PyMethodJit_BeThread(&be),
        _PyMethodJit_BeFrame(&be),
        it_v,
    };
    int32_t s_succs[3] = { slot_item_bid, slot_end_bid, hc->err_bid };
    int16_t s_pslots[3] = { (int16_t)hc->tup_tpl, (int16_t)hc->tup_tpl, -1 };
    _PyMethodCfg_SetCases(m, jit_block_id(be.bid), _PyJIT_OP_obj_SlotStep,
                          s_args, 3, _PyJIT_NO_REF, 3, 1,
                          s_succs, s_pslots, NULL);

    _PyMethodJit_BeInit(&be, m, slot_end_bid, hc->w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyMethodJit_BeClose(&be, mj_load_tpl(&be, JIT_TPL_SLOT(hc->tup_tpl), _PyJIT_REP_WORD));
    _PyJitRef ezw = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);
    _PyJitRef eer = _PyMethodJit_BeLoadHome(&be, vl->it_slot);
    _PyMethodJit_BeStoreHome(&be, vl->it_slot, ezw);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot, ezw);
    _PyMethodJit_BeClose(&be, eer);
    viter_finish_slot_step_jump(m, &be, vl->done_bid, hc->w, vl->done_w);

    if (!vl->has_unpack2) {
        _PyMethodJit_BeInit(&be, m, slot_item_bid, hc->w, MJ_FRAME_IP_PUBLISHED, NULL);
        _PyJitRef item = mj_load_tpl(&be, JIT_TPL_SLOT(hc->tup_tpl), _PyJIT_REP_WORD);
        _PyJitRef old_item = _PyMethodJit_BeLoadHome(&be, vl->item_slot);
        _PyMethodJit_BeStoreHome(&be, vl->item_slot, item);
        _PyMethodJit_BeClose(&be, old_item);
        viter_finish_slot_step_jump(m, &be, hc->body_bid, hc->w, vl->body_start_w);
        return m->failed ? -1 : slot_step_bid;
    }

    int32_t interp_unpack = _PyMethodCfg_GetInterpretBlock(m, vl->unpack_w).v;
    int32_t unpack_bail_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (interp_unpack < 0 || unpack_bail_bid < 0) {
        return -1;
    }
    _PyMethodJit_BeInit(&be, m, unpack_bail_bid, hc->w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef bitem = mj_load_tpl(&be, JIT_TPL_SLOT(hc->tup_tpl), _PyJIT_REP_WORD);
    _PyJitRef bold = _PyMethodJit_BeLoadHome(&be, vl->item_slot);
    _PyMethodJit_BeStoreHome(&be, vl->item_slot, bitem);
    _PyMethodJit_BeClose(&be, bold);
    viter_finish_slot_step_jump(m, &be, interp_unpack, hc->w, vl->unpack_w);

    _PyMethodJit_BeInit(&be, m, slot_item_bid, hc->w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef item = mj_load_tpl(&be, JIT_TPL_SLOT(hc->tup_tpl), _PyJIT_REP_WORD);
    if (viter_emit_guard_is_object(&be, item, unpack_bail_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(&be, _PyJitB_val_AsObject(item), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     unpack_bail_bid) < 0)
    {
        return -1;
    }
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
        &be, obj, JIT_FIELD(Tuple_size), _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, tsz,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 2),
                     unpack_bail_bid) < 0)
    {
        return -1;
    }
    _PyJitRef e0 = _PyMethodJit_BeDup(
        &be, _PyMethodJit_BeLoadFieldIndexed(
            &be, obj, _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 0),
            JIT_FIELD(Tuple_items), _PyJIT_REP_WORD));
    _PyJitRef e1 = _PyMethodJit_BeDup(
        &be, _PyMethodJit_BeLoadFieldIndexed(
            &be, obj, _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 1),
            JIT_FIELD(Tuple_items), _PyJIT_REP_WORD));
    _PyMethodJit_BeClose(&be, item);
    _PyJitRef old0 = _PyMethodJit_BeLoadHome(&be, vl->dst0_slot);
    _PyMethodJit_BeStoreHome(&be, vl->dst0_slot, e0);
    _PyMethodJit_BeClose(&be, old0);
    _PyJitRef old1 = _PyMethodJit_BeLoadHome(&be, vl->dst1_slot);
    _PyMethodJit_BeStoreHome(&be, vl->dst1_slot, e1);
    _PyMethodJit_BeClose(&be, old1);
    viter_finish_slot_step_jump(m, &be, hc->body_bid, hc->w, vl->body_start_w);
    return m->failed ? -1 : slot_step_bid;
}

static int
viter_is_exit_to_interp(MJTermKind term)
{
    return term == MJ_TERM_EXIT_INTERPRET || term == MJ_TERM_EXIT_MISS;
}

int
_PyMethodSpecial_ExpandVirtualIterHeader(MJMethod *m, uint32_t w)
{
    int vid = m->winfo[w].viter_id;
    assert(vid >= 0 && vid < m->regions.nviter_loops);
    MJVirtualIterLoop *vl = &m->regions.viters[vid];
    int32_t entry_bid = m->winfo[w].entry_block;
    int32_t body_bid = _PyMethodJit_TargetWordBlock(m, vl->body_start_w);
    int32_t done_bid = _PyMethodJit_TargetWordBlock(m, vl->done_w);
    int32_t interp_for = _PyMethodCfg_GetInterpretBlock(m, vl->for_w).v;
    if (body_bid < 0 || done_bid < 0 || interp_for < 0) {
        return -1;
    }
    /* body_entry_bid must be a lowered block, never a direct unlowered
     * interpreter exit that would bypass virtual-iterator finalization. */
    if (viter_is_exit_to_interp(_PyMethodCfg_TermKind(m, jit_block_id(body_bid)))) {
        m->failed = 1;
        return -1;
    }
    vl->header_bid = entry_bid;
    vl->body_entry_bid = body_bid;
    vl->done_bid = done_bid;
    vl->expanded = 1;
    _PyMethodCfg_SetViterHdrId(m, jit_block_id(entry_bid), (int8_t)vid);

    int32_t mat_for_bid = viter_emit_materialize_tramp(m, vid, vl, vl->for_w, interp_for);
    int32_t exhaust_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t step_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t err_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (mat_for_bid < 0 || exhaust_bid < 0 || step_bid < 0 || err_bid < 0) {
        return -1;
    }
    vl->step_bid = step_bid;

    uint16_t next_slot = 0;
    JitTplSlot idx_tpl_slot = JIT_TPL_SLOT_NONE;
    if (!special_try_alloc_tpl(m, &next_slot, 5, &idx_tpl_slot)) {
        m->failed = 1;
        return -1;
    }
    uint16_t idx_tpl = idx_tpl_slot.idx;
    MJViterHdrCtx hc = {
        .w = w,
        .step_bid = step_bid,
        .body_bid = body_bid,
        .exhaust_bid = exhaust_bid,
        .mat_for_bid = mat_for_bid,
        .err_bid = err_bid,
        .idx_tpl = idx_tpl,
        .raw_tpl = (uint16_t)(idx_tpl + 1u),
        .e0_tpl = (uint16_t)(idx_tpl + 2u),
        .e1_tpl = (uint16_t)(idx_tpl + 3u),
        .tup_tpl = (uint16_t)(idx_tpl + 4u),
    };

    int32_t slot_fb_bid = viter_emit_slot_fallback(m, vl, &hc, interp_for);
    if (slot_fb_bid < 0) {
        return -1;
    }

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, exhaust_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef zw = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);
    _PyJitRef er = _PyMethodJit_BeLoadHome(&be, vl->it_slot);
    _PyMethodJit_BeStoreHome(&be, vl->it_slot, zw);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot, zw);
    _PyMethodJit_BeClose(&be, er);
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(done_bid));

    _PyMethodCfg_SetExitRaise(m, jit_block_id(err_bid), vl->for_w,
                              ROP_POINT_ForIter_Failed, 0);

    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef cur = _PyMethodJit_BeLoadHome(&be, vl->cur_slot);
    _PyJitRef is_vac = mj_emit_node(&be, _PyJitB_val_CursorIsVacant(cur), _PyJIT_REP_BOOL);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, is_vac,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_BOOL, 0),
                     slot_fb_bid) < 0) {
        return -1;
    }
    _PyJitRef raw = mj_emit_node(&be, _PyJitB_val_UntagIndex(cur), _PyJIT_REP_I64);
    _PyJitRef bit = mj_emit_node(
                        &be,
                        _PyJitB_arith_Shr(raw, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 46)),
                        _PyJIT_REP_I64);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, bit,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1),
                     interp_for) < 0) {
        return -1;
    }
    if (viter_uses_capture_pair(vl) &&
        viter_emit_guard_capture_pair(&be, vl->it_slot, interp_for) < 0) {
        return -1;
    }
    _PyJitRef idx = mj_emit_node(
                        &be,
                        _PyJitB_arith_And(raw, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, MJ_VITER_IDX_MASK)),
                        _PyJIT_REP_I64);
    /* Guard 45-bit virtual cursor index against overflow before advancing
     * (idx == (1<<45)-1 would wrap next_i into bit 45 and decode as 0). */
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, idx,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, MJ_VITER_IDX_MASK),
                     mat_for_bid) < 0) {
        return -1;
    }
    _PyJitRef idx_stored = idx;
    mj_store_tpl(&be, JIT_TPL_SLOT(hc.raw_tpl), raw);
    mj_store_tpl(&be, JIT_TPL_SLOT(hc.idx_tpl), idx_stored);
    _PyMethodCfg_SetJump(be.m, jit_block_id(be.bid), jit_block_id(step_bid));

    if (vl->kind == MJ_VITER_ENUM) {
        return viter_emit_enum_header(m, vid, vl, &hc);
    }
    if (vl->kind == MJ_VITER_ZIP2) {
        return viter_emit_zip2_header(m, vid, vl, &hc);
    }
    if (vl->kind == MJ_VITER_ADJ_ZIP || vl->kind == MJ_VITER_ENUM_ADJ_ZIP) {
        return viter_emit_adj_zip_header(m, vl, &hc);
    }
    return viter_emit_slice_header(m, vl, &hc);
}

static int
viter_block_retires_iter(const MJMethod *m, int32_t bid, int it_slot)
{
    int32_t pw = _PyMethodCfg_PyWord(m, jit_block_id(bid));
    return pw >= 0 && (uint32_t)pw < m->nwords &&
           m->winfo[pw].handler == ROP_HANDLER_IterClose_Retire &&
           (int)IR_A(m->words[pw]) == it_slot;
}

typedef struct {
    const MJMethod *m;
    const MJVirtualIterLoop *vl;
    int vid;
    uint32_t orig_nblocks;
    uint8_t *in_body;
    int32_t *queue;
    uint32_t *qt;
    uint8_t *needs_mat;
    int32_t *exit_list;
    uint32_t *n_exits;
} MJViterBfsCtx;

static void
viter_bfs_edge_cb(const MJBlockEdge *edge, void *vctx)
{
    MJViterBfsCtx *ctx = (MJViterBfsCtx *)vctx;
    int32_t tgt = edge->target;
    if (tgt < 0 || (uint32_t)tgt >= ctx->orig_nblocks) {
        return;
    }
    if (tgt == ctx->vl->header_bid || tgt == ctx->vl->done_bid) {
        return;
    }
    JitBlockId tgt_id = jit_block_id(tgt);
    if (_PyMethodCfg_ViterMatId(ctx->m, tgt_id) == ctx->vid) {
        return;
    }
    if (viter_is_exit_to_interp(_PyMethodCfg_TermKind(ctx->m, tgt_id))) {
        if (!ctx->needs_mat[tgt]) {
            ctx->needs_mat[tgt] = 1;
            ctx->exit_list[(*ctx->n_exits)++] = tgt;
        }
        return;
    }
    if (!ctx->in_body[tgt]) {
        ctx->in_body[tgt] = 1;
        ctx->queue[(*ctx->qt)++] = tgt;
    }
}

typedef struct {
    const MJVirtualIterLoop *vl;
    uint32_t orig_nblocks;
    const int32_t *mat_map;
} MJViterRemapCtx;

static int32_t
viter_remap_edge_cb(int32_t target, void *vctx)
{
    const MJViterRemapCtx *ctx = (const MJViterRemapCtx *)vctx;
    if (target >= 0 && (uint32_t)target < ctx->orig_nblocks &&
        target != ctx->vl->done_bid && ctx->mat_map[target] >= 0)
    {
        return ctx->mat_map[target];
    }
    return target;
}

int
_PyMethodSpecial_FinalizeVirtualIters(MJMethod *m)
{
    for (int vid = 0; vid < m->regions.nviter_loops; vid++) {
        const MJVirtualIterLoop *vl = &m->regions.viters[vid];
        if (!vl->expanded || vl->body_entry_bid < 0) {
            continue;
        }
        uint32_t orig_nblocks = _PyMethodCfg_NumBlocks(m);
        uint8_t *in_body = _PyJitZone_Alloc(&m->zone, orig_nblocks);
        uint8_t *needs_mat = _PyJitZone_Alloc(&m->zone, orig_nblocks);
        int32_t *queue = _PyJitZone_Alloc(&m->zone, (size_t)orig_nblocks * sizeof(int32_t));
        int32_t *exit_list = _PyJitZone_Alloc(&m->zone, (size_t)orig_nblocks * sizeof(int32_t));
        int32_t *mat_map = _PyJitZone_Alloc(&m->zone, (size_t)orig_nblocks * sizeof(int32_t));
        int32_t *gate_list = _PyJitZone_Alloc(&m->zone, (size_t)orig_nblocks * sizeof(int32_t));
        if (in_body == NULL || needs_mat == NULL || queue == NULL ||
            exit_list == NULL || mat_map == NULL || gate_list == NULL)
        {
            m->failed = 1;
            return -1;
        }
        memset(in_body, 0, orig_nblocks);
        memset(needs_mat, 0, orig_nblocks);
        for (uint32_t i = 0; i < orig_nblocks; i++) {
            mat_map[i] = -1;
        }

        /* Phase 1: Discover all blocks in the live virtual region (including
         * the post-tag-check header-step subgraph and auxiliary/guard edges on
         * EXIT_DISPATCH/EXIT_RAISE/EXIT_REDIRECT blocks) and all
         * reachable interpreter exits using shared _PyMethodCfg_ForEachEdge. */
        uint32_t qh = 0, qt = 0, n_exits = 0, n_gates = 0;
        MJViterBfsCtx bctx = {
            .m = m,
            .vl = vl,
            .vid = vid,
            .orig_nblocks = orig_nblocks,
            .in_body = in_body,
            .queue = queue,
            .qt = &qt,
            .needs_mat = needs_mat,
            .exit_list = exit_list,
            .n_exits = &n_exits,
        };
        if ((uint32_t)vl->body_entry_bid < orig_nblocks &&
            vl->body_entry_bid != vl->header_bid &&
            vl->body_entry_bid != vl->done_bid &&
            _PyMethodCfg_ViterMatId(m, jit_block_id(vl->body_entry_bid)) != vid)
        {
            in_body[vl->body_entry_bid] = 1;
            queue[qt++] = vl->body_entry_bid;
        }
        if (vl->header_bid >= 0 && (uint32_t)vl->header_bid < orig_nblocks) {
            JitBlockId h_id = jit_block_id(vl->header_bid);
            int32_t step_bid = vl->step_bid;
            if (step_bid >= 0 && (uint32_t)step_bid < orig_nblocks &&
                step_bid != vl->header_bid && step_bid != vl->done_bid &&
                _PyMethodCfg_ViterMatId(m, jit_block_id(step_bid)) != vid &&
                !in_body[step_bid])
            {
                in_body[step_bid] = 1;
                queue[qt++] = step_bid;
            }
            /* header_bid itself may carry a body gate (e.g. from fused
             * Unpack). If an outer viter already attached viter_divert_bid,
             * seed it into BFS so this viter chains onto the diversion path;
             * otherwise record header_bid in gate_list for new diversion wrap. */
            if (_PyMethodCfg_HasBodyGate(m, h_id) &&
                _PyMethodCfg_PyWord(m, h_id) >= 0)
            {
                if (_PyMethodCfg_HasViterDivert(m, h_id)) {
                    int32_t db = _PyMethodCfg_ViterDivertBid(m, h_id).v;
                    if (db >= 0 && (uint32_t)db < orig_nblocks &&
                        _PyMethodCfg_ViterMatId(m, jit_block_id(db)) != vid &&
                        !in_body[db])
                    {
                        in_body[db] = 1;
                        queue[qt++] = db;
                    }
                }
                else {
                    gate_list[n_gates++] = vl->header_bid;
                }
            }
        }
        while (qh < qt) {
            int32_t bid = queue[qh++];
            JitBlockId b_id = jit_block_id(bid);
            if (viter_is_exit_to_interp(_PyMethodCfg_TermKind(m, b_id))) {
                continue;
            }
            if (viter_block_retires_iter(m, bid, vl->it_slot)) {
                continue;
            }
            if (_PyMethodCfg_HasBodyGate(m, b_id) &&
                _PyMethodCfg_PyWord(m, b_id) >= 0 &&
                !_PyMethodCfg_HasViterDivert(m, b_id))
            {
                gate_list[n_gates++] = bid;
            }
            _PyMethodCfg_ForEachEdge(m, b_id, viter_bfs_edge_cb, &bctx);
        }

        /* Phase 2: Pre-allocate every required materialization trampoline
         * before mutating any block edges so block growth never invalidates
         * live pointers. */
        for (uint32_t ei = 0; ei < n_exits; ei++) {
            int32_t exit_bid = exit_list[ei];
            uint32_t ew = _PyMethodCfg_TermExit(m, jit_block_id(exit_bid))->word;
            int32_t mb = viter_emit_materialize_tramp(m, vid, vl, ew, exit_bid);
            if (mb < 0) {
                return -1;
            }
            mat_map[exit_bid] = mb;
        }

        /* Phase 3: Atomically redirect every outgoing edge (succ, guard, aux)
         * via the shared _PyMethodCfg_RemapEdges() mutator. */
        if (n_exits > 0) {
            MJViterRemapCtx rctx = {
                .vl = vl,
                .orig_nblocks = orig_nblocks,
                .mat_map = mat_map,
            };
            for (uint32_t qi = 0; qi < qt; qi++) {
                int32_t bid = queue[qi];
                if (viter_block_retires_iter(m, bid, vl->it_slot)) {
                    continue;
                }
                (void)_PyMethodCfg_RemapEdges(
                    m, jit_block_id(bid), viter_remap_edge_cb, &rctx);
            }
        }

        /* Phase 4: Attach materialization trampolines to every body
         * gate in this live virtual region that does not yet have one. */
        for (uint32_t gi = 0; gi < n_gates; gi++) {
            int32_t gbid = gate_list[gi];
            uint32_t gw = (uint32_t)_PyMethodCfg_PyWord(m, jit_block_id(gbid));
            int32_t dexit = _PyMethodCfg_AddBlock(m, -1, 1).v;
            if (dexit < 0) {
                return -1;
            }
            _PyMethodCfg_SetExitInterpret(m, jit_block_id(dexit), gw);
            int32_t mb = viter_emit_materialize_tramp(m, vid, vl, gw, dexit);
            if (mb < 0) {
                return -1;
            }
            _PyMethodCfg_SetViterDivert(m, jit_block_id(gbid), jit_block_id(mb));
        }
    }
    return m->failed ? -1 : 0;
}

#else

int
_PyMethodSpecial_ExpandVirtualIterPrologue(MJMethod *m, uint32_t w)
{
    (void)m; (void)w;
    return -1;
}

int
_PyMethodSpecial_ExpandVirtualIterHeader(MJMethod *m, uint32_t w)
{
    (void)m; (void)w;
    return -1;
}

int
_PyMethodSpecial_FinalizeVirtualIters(MJMethod *m)
{
    (void)m;
    return 0;
}

#endif  /* !Py_GIL_DISABLED && SIZEOF_VOID_P > 4 */

#endif  /* _PY_JIT_SUPPORTED */
