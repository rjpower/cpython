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
           (vl->kind == MJ_VITER_ENUM && !vl->has_const_start);
}

/* Guard that it_slot holds an exact 2-tuple before reading Tuple_items. */
static int
viter_emit_guard_capture_pair(MJBlockEmit *be, int it_slot, int32_t fail_bid)
{
    _PyJitRef sv = _PyMethodJit_BeLoadHome(be, it_slot);
    if (_PyMethodJit_BeEmitGuard(
            be, mj_emit_node(be, _PyJitB_val_IsObject(sv), _PyJIT_REP_BOOL),
            fail_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(be, _PyJitB_val_AsObject(sv), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     fail_bid) < 0) {
        return -1;
    }
    _PyJitRef sz = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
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
    int32_t tup_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t str_bid = allow_str ? _PyMethodJit_NewBlock(m, -1, 0) : -1;
    int32_t rng_bid = allow_range ? _PyMethodJit_NewBlock(m, -1, 0) : -1;
    if (tup_bid < 0 || (allow_str && str_bid < 0) || (allow_range && rng_bid < 0)) {
        return -1;
    }
    int32_t after_tup = allow_str ? str_bid : (allow_range ? rng_bid : fail_bid);
    int32_t after_str = allow_range ? rng_bid : fail_bid;

    /* List check */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, start_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sv = _PyMethodJit_BeLoadHome(&be, seq_slot);
    _PyJitRef is_obj = mj_emit_node(&be, _PyJitB_val_IsObject(sv), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&be, is_obj, fail_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(&be, _PyJitB_val_AsObject(sv), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef is_list = mj_emit_node(
                            &be,
                            _PyJitB_arith_Eq(tp, _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyList_Type)),
                            _PyJIT_REP_BOOL);
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->u.branch.cond = is_list;
    be_block(&be)->succ[0] = ok_bid;
    be_block(&be)->succ[1] = tup_bid;

    /* Tuple check */
    _PyMethodJit_BeInit(&be, m, tup_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef to = mj_emit_node(&be, _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, seq_slot)),
                       _PyJIT_REP_PTR);
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &be, to, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef is_tup = mj_emit_node(
                           &be,
                           _PyJitB_arith_Eq(ttp, _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTuple_Type)),
                           _PyJIT_REP_BOOL);
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->u.branch.cond = is_tup;
    be_block(&be)->succ[0] = ok_bid;
    be_block(&be)->succ[1] = after_tup;

    if (allow_str) {
        _PyMethodJit_BeInit(&be, m, str_bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef so = mj_emit_node(
                           &be,
                           _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, seq_slot)),
                           _PyJIT_REP_PTR);
        _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
            &be, so, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, stp,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyUnicode_Type),
                         after_str) < 0) {
            return -1;
        }
        if (be_guard_compact_ascii(&be, so, after_str) < 0) {
            return -1;
        }
        be_block(&be)->term = MJ_TERM_JUMP;
        be_block(&be)->succ[0] = ok_bid;
    }

    if (allow_range) {
        _PyMethodJit_BeInit(&be, m, rng_bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef ro = mj_emit_node(
                           &be,
                           _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, seq_slot)),
                           _PyJIT_REP_PTR);
        _PyJitRef rtp = _PyMethodJit_BeLoadFieldCached(
            &be, ro, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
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
        be_block(&be)->term = MJ_TERM_JUMP;
        be_block(&be)->succ[0] = ok_bid;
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
        _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD);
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
    int32_t tup_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t str_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t rng_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (tup_bid < 0 || str_bid < 0 || rng_bid < 0) {
        return -1;
    }
    if (vid >= 0) {
        m->blocks[bid].viter_hdr_id = (int8_t)vid;
        m->blocks[tup_bid].viter_hdr_id = (int8_t)vid;
        m->blocks[str_bid].viter_hdr_id = (int8_t)vid;
        m->blocks[rng_bid].viter_hdr_id = (int8_t)vid;
    }

    /* List */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sv = viter_load_seq_val(&be, seq_slot, pair_idx);
    if (_PyMethodJit_BeEmitGuard(
            &be, mj_emit_node(&be, _PyJitB_val_IsObject(sv), _PyJIT_REP_BOOL),
            fail_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(&be, _PyJitB_val_AsObject(sv), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyList_Type),
                     tup_bid) < 0) {
        return -1;
    }
    _PyJitRef idx = mj_load_tpl(&be, JIT_TPL_SLOT(idx_tpl), _PyJIT_REP_SIZE);
    _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, idx, lsz, exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef le = _PyMethodJit_BeLoadFieldIndexed(
        &be, obj, idx, _PyJIT_FIELD_List_items, _PyJIT_REP_WORD);
    mj_store_tpl(&be, JIT_TPL_SLOT(out_tpl), _PyMethodJit_BeDup(&be, le));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = cont_bid;

    /* Tuple */
    _PyMethodJit_BeInit(&be, m, tup_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef tobj = mj_emit_node(
                         &be,
                         _PyJitB_val_AsObject(viter_load_seq_val(&be, seq_slot, pair_idx)),
                         _PyJIT_REP_PTR);
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &be, tobj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ttp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     str_bid) < 0) {
        return -1;
    }
    _PyJitRef tidx = mj_load_tpl(&be, JIT_TPL_SLOT(idx_tpl), _PyJIT_REP_SIZE);
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
        &be, tobj, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, tidx, tsz, exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef te = _PyMethodJit_BeLoadFieldIndexed(
        &be, tobj, tidx, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD);
    mj_store_tpl(&be, JIT_TPL_SLOT(out_tpl), _PyMethodJit_BeDup(&be, te));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = cont_bid;

    /* Compact ASCII str */
    _PyMethodJit_BeInit(&be, m, str_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sobj = mj_emit_node(
                         &be,
                         _PyJitB_val_AsObject(viter_load_seq_val(&be, seq_slot, pair_idx)),
                         _PyJIT_REP_PTR);
    _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
        &be, sobj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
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
        &be, sobj, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, sidx, slen, exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef ch = mj_emit_node(&be, _PyJitB_obj_AsciiCharAt(sobj, sidx), _PyJIT_REP_WORD);
    mj_store_tpl(&be, JIT_TPL_SLOT(out_tpl), ch);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = cont_bid;

    /* Inline range */
    _PyMethodJit_BeInit(&be, m, rng_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef robj = mj_emit_node(
                         &be,
                         _PyJitB_val_AsObject(viter_load_seq_val(&be, seq_slot, pair_idx)),
                         _PyJIT_REP_PTR);
    _PyJitRef rtp = _PyMethodJit_BeLoadFieldCached(
        &be, robj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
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
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = cont_bid;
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
     *   tuple -> direct zero-copy
     *   list len == 2 -> LEN2_BIT zero-copy (100% mutation-safe)
     *   list len >= 3 && !seq_ref_in_body && refcnt == 1 -> direct zero-copy
     *   list len >= 3 shared -> 1-alloc tuple snapshot (vs 7 allocs!) */
    int32_t tup_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t list_ge2_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t list_len2_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t list_ge3_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t snap_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t snap_ok_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t direct_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t err_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (tup_bid < 0 || list_ge2_bid < 0 || list_len2_bid < 0 ||
        list_ge3_bid < 0 || snap_bid < 0 || snap_ok_bid < 0 ||
        direct_bid < 0 || err_bid < 0)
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
    if (_PyMethodJit_BeEmitGuard(
            &be, mj_emit_node(&be, _PyJitB_val_IsObject(sv), _PyJIT_REP_BOOL),
            bail_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(&be, _PyJitB_val_AsObject(sv), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyList_Type),
                     tup_bid) < 0) {
        return -1;
    }
    _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
    _PyJitRef has_pairs = mj_emit_node(
                              &be,
                              _PyJitB_arith_Lt(_PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 1), lsz),
                              _PyJIT_REP_BOOL);
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->u.branch.cond = has_pairs;
    be_block(&be)->succ[0] = list_ge2_bid;
    be_block(&be)->succ[1] = done_bid;

    _PyMethodJit_BeInit(&be, m, list_ge2_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef lo = mj_emit_node(
                       &be,
                       _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, vl->seq1_slot)),
                       _PyJIT_REP_PTR);
    _PyJitRef lsz2 = _PyMethodJit_BeLoadFieldCached(
        &be, lo, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
    _PyJitRef is_len2 = mj_emit_node(
                            &be,
                            _PyJitB_arith_Eq(lsz2, _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 2)),
                            _PyJIT_REP_BOOL);
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->u.branch.cond = is_len2;
    be_block(&be)->succ[0] = list_len2_bid;
    be_block(&be)->succ[1] = list_ge3_bid;

    _PyMethodJit_BeInit(&be, m, list_len2_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef l2v = _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadHome(&be, vl->seq1_slot));
    _PyJitRef l2cur = mj_emit_node(
                          &be,
                          _PyJitB_val_TagIndex(_PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT | MJ_VITER_LEN2_BIT)),
                          _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreHome(&be, vl->it_slot, l2v);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot, l2cur);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = header_bid;

    _PyMethodJit_BeInit(&be, m, list_ge3_bid, w, MJ_FRAME_LIVE, NULL);
    if (!vl->seq_ref_in_body) {
        _PyJitRef l3o = mj_emit_node(
                            &be,
                            _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, vl->seq1_slot)),
                            _PyJIT_REP_PTR);
        _PyJitRef rc32 = _PyMethodJit_BeLoadU32At(
            &be, l3o, (int64_t)offsetof(PyObject, ob_refcnt));
        _PyJitRef is_uniq = mj_emit_node(
                                &be,
                                _PyJitB_arith_Eq(rc32, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1)),
                                _PyJIT_REP_BOOL);
        be_block(&be)->term = MJ_TERM_BRANCH;
        be_block(&be)->u.branch.cond = is_uniq;
        be_block(&be)->succ[0] = direct_bid;
        be_block(&be)->succ[1] = snap_bid;
    }
    else {
        be_block(&be)->term = MJ_TERM_JUMP;
        be_block(&be)->succ[0] = snap_bid;
    }

    _PyMethodJit_BeInit(&be, m, tup_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef to = mj_emit_node(
                       &be,
                       _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, vl->seq1_slot)),
                       _PyJIT_REP_PTR);
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &be, to, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ttp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     bail_bid) < 0) {
        return -1;
    }
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
        &be, to, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    _PyJitRef thas = mj_emit_node(
                         &be,
                         _PyJitB_arith_Lt(_PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 1), tsz),
                         _PyJIT_REP_BOOL);
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->u.branch.cond = thas;
    be_block(&be)->succ[0] = direct_bid;
    be_block(&be)->succ[1] = done_bid;

    _PyMethodJit_BeInit(&be, m, direct_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef dv = _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadHome(&be, vl->seq1_slot));
    _PyJitRef dcur = mj_emit_node(
                         &be,
                         _PyJitB_val_TagIndex(_PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT)),
                         _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreHome(&be, vl->it_slot, dv);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot, dcur);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = header_bid;

    _PyMethodJit_BeInit(&be, m, snap_bid, w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&be);
    MJBlock *sb = be_block(&be);
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = _PyJIT_OP_call_CValue0;
    sb->u.cases.call_nargs = 2;
    sb->u.cases.ncases = 2;
    sb->u.cases.drain_after = 1;
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    sb->u.cases.call_args[0] = _PyMethodJit_BeConst(
        &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&_PyMethodRuntime_ViterSnapshotList);
    sb->u.cases.call_args[1] = _PyMethodJit_BeLoadHome(&be, vl->seq1_slot);
    sb->succ[0] = snap_ok_bid;
    sb->succ[1] = err_bid;
    sb->u.cases.payload_slot[0] = (int16_t)snap_tpl;
    sb->u.cases.payload_slot[1] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;

    _PyMethodJit_BeInit(&be, m, snap_ok_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef snap_v = mj_load_tpl(&be, JIT_TPL_SLOT(snap_tpl), _PyJIT_REP_WORD);
    _PyJitRef scur = mj_emit_node(
                         &be,
                         _PyJitB_val_TagIndex(_PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT)),
                         _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreHome(&be, vl->it_slot, snap_v);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot, scur);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = header_bid;

    MJBlock *eb = &m->blocks[err_bid];
    eb->term = MJ_TERM_EXIT_RAISE;
    eb->u.exit_raise.word = vl->prologue_w;
    eb->u.exit_raise.entry = ROP_POINT_ForIter_Failed;
    eb->u.exit_raise.use_frame_ip = 0;
    return m->failed ? -1 : 0;
}

static int
viter_emit_slice_prologue(MJMethod *m, uint32_t w, const MJVirtualIterLoop *vl,
                          int32_t check_bid, int32_t header_bid,
                          int32_t done_bid, int32_t bail_bid)
{
    MJBlockEmit be;
    int32_t tup_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t str_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t snap_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t snap_ok_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t err_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t bounds_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 0);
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
    if (_PyMethodJit_BeEmitGuard(
            &be, mj_emit_node(&be, _PyJitB_val_IsObject(sv), _PyJIT_REP_BOOL),
            bail_bid) < 0) {
        return -1;
    }
    _PyJitRef lo = mj_emit_node(&be, _PyJitB_val_AsObject(sv), _PyJIT_REP_PTR);
    _PyJitRef ltp = _PyMethodJit_BeLoadFieldCached(
        &be, lo, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ltp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyList_Type),
                     tup_bid) < 0) {
        return -1;
    }
    _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(
        &be, lo, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Ne, lsz,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 0),
                     done_bid) < 0) {
        return -1;
    }
    if (vl->seq_ref_in_body) {
        be_block(&be)->term = MJ_TERM_JUMP;
        be_block(&be)->succ[0] = snap_bid;
    }
    else {
        _PyJitRef rc32 = _PyMethodJit_BeLoadU32At(
            &be, lo, (int64_t)offsetof(PyObject, ob_refcnt));
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, rc32,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1),
                         snap_bid) < 0) {
            return -1;
        }
        mj_store_tpl(&be, JIT_TPL_SLOT(len_tpl), lsz);
        be_block(&be)->term = MJ_TERM_JUMP;
        be_block(&be)->succ[0] = bounds_bid;
    }

    /* Snapshot shared list slice into a single tuple (0 allocs if empty). */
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
    MJBlock *sb = be_block(&be);
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = _PyJIT_OP_call_CValue3;
    sb->u.cases.call_nargs = 5;
    sb->u.cases.ncases = 2;
    sb->u.cases.drain_after = 1;
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    sb->u.cases.call_args[0] = _PyMethodJit_BeConst(
        &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&_PyMethodRuntime_ViterSnapshotListSlice);
    sb->u.cases.call_args[1] = _PyMethodJit_BeLoadHome(&be, vl->seq1_slot);
    sb->u.cases.call_args[2] = s_start_w;
    sb->u.cases.call_args[3] = s_stop_w;
    sb->u.cases.call_args[4] = s_open_w;
    sb->succ[0] = snap_ok_bid;
    sb->succ[1] = err_bid;
    sb->u.cases.payload_slot[0] = (int16_t)snap_tpl;
    sb->u.cases.payload_slot[1] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;

    _PyMethodJit_BeInit(&be, m, snap_ok_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef snap_v = mj_load_tpl(&be, JIT_TPL_SLOT(snap_tpl), _PyJIT_REP_WORD);
    _PyJitRef snap_o = mj_emit_node(&be, _PyJitB_val_AsObject(snap_v), _PyJIT_REP_PTR);
    _PyJitRef snap_sz = _PyMethodJit_BeLoadFieldCached(
        &be, snap_o, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Ne, snap_sz,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 0),
                     done_bid) < 0) {
        return -1;
    }
    _PyJitRef snap_cur = mj_emit_node(
                             &be,
                             _PyJitB_val_TagIndex(_PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT | MJ_VITER_LEN2_BIT)),
                             _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreHome(&be, vl->it_slot, snap_v);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot, snap_cur);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = header_bid;

    MJBlock *eb = &m->blocks[err_bid];
    eb->term = MJ_TERM_EXIT_RAISE;
    eb->u.exit_raise.word = vl->prologue_w;
    eb->u.exit_raise.entry = ROP_POINT_ForIter_Failed;
    eb->u.exit_raise.use_frame_ip = 0;

    _PyMethodJit_BeInit(&be, m, tup_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef to = mj_emit_node(
                       &be,
                       _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, vl->seq1_slot)),
                       _PyJIT_REP_PTR);
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &be, to, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ttp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     str_bid) < 0) {
        return -1;
    }
    mj_store_tpl(&be, JIT_TPL_SLOT(len_tpl),
        _PyMethodJit_BeLoadFieldCached(&be, to, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = bounds_bid;

    _PyMethodJit_BeInit(&be, m, str_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef so = mj_emit_node(
                       &be,
                       _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, vl->seq1_slot)),
                       _PyJIT_REP_PTR);
    _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
        &be, so, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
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
        _PyMethodJit_BeLoadFieldCached(&be, so, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_SIZE, -1));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = bounds_bid;

    _PyMethodJit_BeInit(&be, m, bounds_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef slen = mj_load_tpl(&be, JIT_TPL_SLOT(len_tpl), _PyJIT_REP_I64);
    _PyJitRef st = viter_emit_clamp_bound(&be, slen, vl->const_start);
    _PyJitRef en = vl->slice_open_stop
        ? slen : viter_emit_clamp_bound(&be, slen, vl->const_stop);
    mj_store_tpl(&be, JIT_TPL_SLOT(start_tpl), st);
    _PyJitRef non_empty = mj_emit_node(&be, _PyJitB_arith_Lt(st, en), _PyJIT_REP_BOOL);
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->u.branch.cond = non_empty;
    be_block(&be)->succ[0] = init_bid;
    be_block(&be)->succ[1] = done_bid;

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
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = header_bid;
    return m->failed ? -1 : 0;
}

int
_PyMethodSpecial_ExpandVirtualIterPrologue(MJMethod *m, uint32_t w)
{
    int vid = m->winfo[w].viter_id;
    assert(vid >= 0 && vid < m->nviter_loops);
    MJVirtualIterLoop *vl = &m->viters[vid];
    int32_t entry_bid = m->winfo[w].entry_block;
    int32_t bail_bid = _PyMethodJit_GetInterpretBlock(m, vl->prologue_w);
    int32_t header_bid = _PyMethodJit_TargetWordBlock(m, vl->for_w);
    int32_t done_bid = _PyMethodJit_TargetWordBlock(m, vl->done_w);
    if (bail_bid < 0 || header_bid < 0 || done_bid < 0) {
        return -1;
    }
    vl->header_bid = header_bid;
    vl->done_bid = done_bid;

    int32_t check_bid = _PyMethodJit_NewBlock(m, -1, 0);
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
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = check_bid;

    if (vl->kind == MJ_VITER_ENUM) {
        if (vl->has_const_start) {
            int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 0);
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
            be_block(&be)->term = MJ_TERM_JUMP;
            be_block(&be)->succ[0] = header_bid;
            return m->failed ? -1 : 0;
        }
        /* Capture both seq1 and dynamic start into an owned immutable
         * 2-tuple in vl->it_slot so mutating start_slot via frame.f_locals or
         * rebinding never alters virtual enumerate or materialization. */
        int32_t alloc_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t err_bid = _PyMethodJit_NewBlock(m, -1, 1);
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
        MJBlock *ab = be_block(&be);
        ab->term = MJ_TERM_CASES;
        ab->u.cases.call_op = _PyJIT_OP_obj_AllocTuple;
        ab->u.cases.call_nargs = 1;
        ab->u.cases.ncases = 2;
        ab->u.cases.drain_after = 0;
        ab->u.cases.call_out_slot = _PyJIT_NO_REF;
        ab->u.cases.call_args[0] = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 2);
        ab->succ[0] = init_bid;
        ab->succ[1] = err_bid;
        ab->u.cases.payload_slot[0] = (int16_t)pair_tpl.idx;
        ab->u.cases.payload_slot[1] = -1;
        ab->u.cases.second_slot[0] = -1;
        ab->u.cases.second_slot[1] = -1;

        MJBlock *eb = &m->blocks[err_bid];
        eb->term = MJ_TERM_EXIT_RAISE;
        eb->u.exit_raise.word = vl->prologue_w;
        eb->u.exit_raise.entry = 0;
        eb->u.exit_raise.use_frame_ip = 0;

        _PyMethodJit_BeInit(&be, m, init_bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef pair = mj_load_tpl(&be, pair_tpl, _PyJIT_REP_WORD);
        _PyJitRef pv = mj_emit_node(&be, _PyJitB_val_AsObject(pair), _PyJIT_REP_PTR);
        _PyJitRef s1 = _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadHome(&be, vl->seq1_slot));
        _PyJitRef st_cap = mj_load_tpl(&be, enum_start_slot, _PyJIT_REP_WORD);
        _PyMethodJit_BeInitField(&be, pv, _PyJIT_FIELD_Tuple_items, 0, s1);
        _PyMethodJit_BeInitField(&be, pv, _PyJIT_FIELD_Tuple_items, 1, st_cap);
        mj_emit_node(&be, _PyJitB_obj_TupleTrack(pv), _PyJIT_REP_NONE);
        _PyJitRef cur = mj_emit_node(
                            &be,
                            _PyJitB_val_TagIndex(_PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT)),
                            _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreHome(&be, vl->it_slot, pair);
        _PyMethodJit_BeStoreHome(&be, vl->cur_slot, cur);
        _PyMethodOpt_BlockSetTermJump(m, init_bid, header_bid);
        return m->failed ? -1 : 0;
    }

    if (vl->kind == MJ_VITER_ZIP2) {
        int32_t check2_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t alloc_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t err_bid = _PyMethodJit_NewBlock(m, -1, 1);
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
        MJBlock *ab = be_block(&be);
        ab->term = MJ_TERM_CASES;
        ab->u.cases.call_op = _PyJIT_OP_obj_AllocTuple;
        ab->u.cases.call_nargs = 1;
        ab->u.cases.ncases = 2;
        ab->u.cases.drain_after = 0;
        ab->u.cases.call_out_slot = _PyJIT_NO_REF;
        ab->u.cases.call_args[0] = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 2);
        ab->succ[0] = init_bid;
        ab->succ[1] = err_bid;
        ab->u.cases.payload_slot[0] = (int16_t)pair_tpl.idx;
        ab->u.cases.payload_slot[1] = -1;
        ab->u.cases.second_slot[0] = -1;
        ab->u.cases.second_slot[1] = -1;

        MJBlock *eb = &m->blocks[err_bid];
        eb->term = MJ_TERM_EXIT_RAISE;
        eb->u.exit_raise.word = vl->prologue_w;
        eb->u.exit_raise.entry = 0;
        eb->u.exit_raise.use_frame_ip = 0;

        _PyMethodJit_BeInit(&be, m, init_bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef pair = mj_load_tpl(&be, pair_tpl, _PyJIT_REP_WORD);
        _PyJitRef pv = mj_emit_node(&be, _PyJitB_val_AsObject(pair), _PyJIT_REP_PTR);
        _PyJitRef s1 = _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadHome(&be, vl->seq1_slot));
        _PyJitRef s2 = _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadHome(&be, vl->seq2_slot));
        _PyMethodJit_BeInitField(&be, pv, _PyJIT_FIELD_Tuple_items, 0, s1);
        _PyMethodJit_BeInitField(&be, pv, _PyJIT_FIELD_Tuple_items, 1, s2);
        mj_emit_node(&be, _PyJitB_obj_TupleTrack(pv), _PyJIT_REP_NONE);
        _PyJitRef cur = mj_emit_node(
                            &be,
                            _PyJitB_val_TagIndex(_PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT)),
                            _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreHome(&be, vl->it_slot, pair);
        _PyMethodJit_BeStoreHome(&be, vl->cur_slot, cur);
        _PyMethodOpt_BlockSetTermJump(m, init_bid, header_bid);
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
    int32_t entry_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t call_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t ok_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t err_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (entry_bid < 0 || call_bid < 0 || ok_bid < 0 || err_bid < 0) {
        return -1;
    }
    m->blocks[entry_bid].viter_mat_id = (int8_t)vid;
    m->blocks[call_bid].viter_mat_id = (int8_t)vid;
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
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = call_bid;

    /* Call the appropriate materializer via _PyJIT_OP_call_CValue2 / 3. */
    _PyMethodJit_BeInit(&be, m, call_bid, exit_w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&be);
    _PyJitRef cur2 = _PyMethodJit_BeLoadHome(&be, vl->cur_slot);
    _PyJitRef raw2 = mj_emit_node(&be, _PyJitB_val_UntagIndex(cur2), _PyJIT_REP_I64);
    _PyJitRef idx = mj_emit_node(
                        &be,
                        _PyJitB_arith_And(raw2, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, MJ_VITER_IDX_MASK)),
                        _PyJIT_REP_I64);
    _PyJitRef idx_w = mj_emit_node(&be, _PyJitB_val_FromInlineInt(idx), _PyJIT_REP_WORD);
    _PyJitRef seq_w = _PyMethodJit_BeLoadHome(&be, vl->it_slot);

    MJBlock *cb = be_block(&be);
    cb->term = MJ_TERM_CASES;
    cb->u.cases.ncases = 2;
    cb->u.cases.drain_after = 1;
    cb->u.cases.call_out_slot = _PyJIT_NO_REF;
    cb->succ[0] = ok_bid;
    cb->succ[1] = err_bid;
    cb->u.cases.payload_slot[0] = (int16_t)mat_tpl;
    cb->u.cases.payload_slot[1] = -1;
    cb->u.cases.second_slot[0] = -1;
    cb->u.cases.second_slot[1] = -1;

    if (vl->kind == MJ_VITER_ENUM) {
        _PyJitRef enum_seq_w = vl->has_const_start
            ? seq_w : viter_load_seq_val(&be, vl->it_slot, 0);
        _PyJitRef start_w = vl->has_const_start
            ? mj_emit_node(
                  &be,
                  _PyJitB_val_FromInlineInt(_PyMethodJit_BeConst(&be, _PyJIT_REP_I64, vl->const_start)),
                  _PyJIT_REP_WORD)
            : viter_load_seq_val(&be, vl->it_slot, 1);
        cb->u.cases.call_op = _PyJIT_OP_call_CValue2;
        cb->u.cases.call_nargs = 4;
        cb->u.cases.call_args[0] = _PyMethodJit_BeConst(
            &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&_PyMethodRuntime_ViterMaterializeEnum);
        cb->u.cases.call_args[1] = enum_seq_w;
        cb->u.cases.call_args[2] = idx_w;
        cb->u.cases.call_args[3] = start_w;
    }
    else if (vl->kind == MJ_VITER_ZIP2) {
        cb->u.cases.call_op = _PyJIT_OP_call_CValue1;
        cb->u.cases.call_nargs = 3;
        cb->u.cases.call_args[0] = _PyMethodJit_BeConst(
            &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&_PyMethodRuntime_ViterMaterializeZip2);
        cb->u.cases.call_args[1] = seq_w;
        cb->u.cases.call_args[2] = idx_w;
    }
    else if (vl->kind == MJ_VITER_ADJ_ZIP || vl->kind == MJ_VITER_ENUM_ADJ_ZIP) {
        _PyJitRef is_en = mj_emit_node(
                              &be,
                              _PyJitB_val_FromInlineInt(_PyMethodJit_BeConst(&be, _PyJIT_REP_I64, vl->kind == MJ_VITER_ENUM_ADJ_ZIP ? 1 : 0)),
                              _PyJIT_REP_WORD);
        cb->u.cases.call_op = _PyJIT_OP_call_CValue2;
        cb->u.cases.call_nargs = 4;
        cb->u.cases.call_args[0] = _PyMethodJit_BeConst(
            &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&_PyMethodRuntime_ViterMaterializeAdjZip);
        cb->u.cases.call_args[1] = seq_w;
        cb->u.cases.call_args[2] = idx_w;
        cb->u.cases.call_args[3] = is_en;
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
        cb->u.cases.call_op = _PyJIT_OP_call_CValue3;
        cb->u.cases.call_nargs = 5;
        cb->u.cases.call_args[0] = _PyMethodJit_BeConst(
            &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&_PyMethodRuntime_ViterMaterializeSlice);
        cb->u.cases.call_args[1] = seq_w;
        cb->u.cases.call_args[2] = raw_w;
        cb->u.cases.call_args[3] = stop_w;
        cb->u.cases.call_args[4] = open_w;
    }

    /* Install materialized real iterator, clear cur_slot, close old it_slot. */
    _PyMethodJit_BeInit(&be, m, ok_bid, exit_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef mat_it = mj_load_tpl(&be, JIT_TPL_SLOT(mat_tpl), _PyJIT_REP_WORD);
    _PyJitRef old_it = _PyMethodJit_BeLoadHome(&be, vl->it_slot);
    _PyMethodJit_BeStoreHome(&be, vl->it_slot, mat_it);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot,
                             _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0));
    _PyMethodJit_BeClose(&be, old_it);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = target_exit_bid;

    MJBlock *eb = &m->blocks[err_bid];
    eb->term = MJ_TERM_EXIT_RAISE;
    eb->u.exit_raise.word = exit_w;
    /* Only attach ROP_POINT_ForIter_Failed when raising at vl->for_w;
     * body exit words use generic raise ingress (0) to avoid mismatched
     * checkpoint metadata. */
    eb->u.exit_raise.entry = (exit_w == vl->for_w) ? ROP_POINT_ForIter_Failed : 0;
    eb->u.exit_raise.use_frame_ip = 0;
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
    int32_t pub_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t ovf_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (pub_bid < 0 || ovf_bid < 0 ||
        viter_emit_seq_step_ex(m, hc->w, hc->step_bid, vl->it_slot,
                               vl->has_const_start ? -1 : 0, vid,
                               hc->idx_tpl, hc->e1_tpl,
                               pub_bid, hc->exhaust_bid, hc->mat_for_bid) < 0) {
        return -1;
    }
    m->blocks[pub_bid].viter_hdr_id = (int8_t)vid;
    m->blocks[ovf_bid].viter_hdr_id = (int8_t)vid;
    _PyMethodJit_BeInit(&be, m, ovf_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BeClose(&be, mj_load_tpl(&be, JIT_TPL_SLOT(hc->e1_tpl), _PyJIT_REP_WORD));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->mat_for_bid;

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
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->body_bid;
    return m->failed ? -1 : 0;
}

static int
viter_emit_zip2_header(MJMethod *m, int vid, const MJVirtualIterLoop *vl,
                       const MJViterHdrCtx *hc)
{
    MJBlockEmit be;
    int32_t step2_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t exhaust2_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t fail2_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t pub_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (step2_bid < 0 || exhaust2_bid < 0 || fail2_bid < 0 || pub_bid < 0) {
        return -1;
    }
    if (viter_emit_seq_step_ex(m, hc->w, hc->step_bid, vl->it_slot, 0, vid,
                               hc->idx_tpl, hc->e0_tpl,
                               step2_bid, hc->exhaust_bid, hc->mat_for_bid) < 0 ||
        viter_emit_seq_step_ex(m, hc->w, step2_bid, vl->it_slot, 1, vid,
                               hc->idx_tpl, hc->e1_tpl,
                               pub_bid, exhaust2_bid, fail2_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeInit(&be, m, exhaust2_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BeClose(&be, mj_load_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl), _PyJIT_REP_WORD));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->exhaust_bid;

    _PyMethodJit_BeInit(&be, m, fail2_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BeClose(&be, mj_load_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl), _PyJIT_REP_WORD));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->mat_for_bid;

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
        be_block(&be)->term = MJ_TERM_JUMP;
        be_block(&be)->succ[0] = hc->body_bid;
        return m->failed ? -1 : 0;
    }

    int32_t fill_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t alloc_err_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fill_bid < 0 || alloc_err_bid < 0) {
        return -1;
    }
    _PyMethodJit_BeInit(&be, m, pub_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&be);
    MJBlock *ab = be_block(&be);
    ab->term = MJ_TERM_CASES;
    ab->u.cases.call_op = _PyJIT_OP_obj_AllocTuple;
    ab->u.cases.call_nargs = 1;
    ab->u.cases.ncases = 2;
    ab->u.cases.drain_after = 0;
    ab->u.cases.call_out_slot = _PyJIT_NO_REF;
    ab->u.cases.call_args[0] = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 2);
    ab->succ[0] = fill_bid;
    ab->succ[1] = alloc_err_bid;
    ab->u.cases.payload_slot[0] = (int16_t)hc->tup_tpl;
    ab->u.cases.payload_slot[1] = -1;
    ab->u.cases.second_slot[0] = -1;
    ab->u.cases.second_slot[1] = -1;

    _PyMethodJit_BeInit(&be, m, alloc_err_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BeCloseEx(&be, mj_load_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl), _PyJIT_REP_WORD), 1);
    _PyMethodJit_BeCloseEx(&be, mj_load_tpl(&be, JIT_TPL_SLOT(hc->e1_tpl), _PyJIT_REP_WORD), 1);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->err_bid;

    _PyMethodJit_BeInit(&be, m, fill_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef t = mj_load_tpl(&be, JIT_TPL_SLOT(hc->tup_tpl), _PyJIT_REP_WORD);
    _PyJitRef tv = mj_emit_node(&be, _PyJitB_val_AsObject(t), _PyJIT_REP_PTR);
    _PyMethodJit_BeInitField(&be, tv, _PyJIT_FIELD_Tuple_items, 0,
        mj_load_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl), _PyJIT_REP_WORD));
    _PyMethodJit_BeInitField(&be, tv, _PyJIT_FIELD_Tuple_items, 1,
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
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->body_bid;
    return m->failed ? -1 : 0;
}

static int
viter_emit_adj_zip_header(MJMethod *m, const MJVirtualIterLoop *vl, const MJViterHdrCtx *hc)
{
    MJBlockEmit be;
    int32_t tup_step_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t adv_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t adv_len2_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t adv_norm_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t pub_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (tup_step_bid < 0 || adv_bid < 0 || adv_len2_bid < 0 ||
        adv_norm_bid < 0 || pub_bid < 0)
    {
        return -1;
    }

    _PyMethodJit_BeInit(&be, m, hc->step_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sv = _PyMethodJit_BeLoadHome(&be, vl->it_slot);
    _PyJitRef obj = mj_emit_node(&be, _PyJitB_val_AsObject(sv), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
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
        &be, obj, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, ti1, tsz, hc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef te0 = _PyMethodJit_BeDup(&be,
        _PyMethodJit_BeLoadFieldIndexed(&be, obj, ti, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD));
    _PyJitRef te1 = _PyMethodJit_BeDup(&be,
        _PyMethodJit_BeLoadFieldIndexed(&be, obj, ti1, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD));
    mj_store_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl), te0);
    mj_store_tpl(&be, JIT_TPL_SLOT(hc->e1_tpl), te1);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = adv_bid;

    _PyMethodJit_BeInit(&be, m, tup_step_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef lo = mj_emit_node(
                       &be,
                       _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, vl->it_slot)),
                       _PyJIT_REP_PTR);
    _PyJitRef ltp = _PyMethodJit_BeLoadFieldCached(
        &be, lo, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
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
        &be, lo, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, li1, lsz, hc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef le0 = _PyMethodJit_BeDup(&be,
        _PyMethodJit_BeLoadFieldIndexed(&be, lo, li, _PyJIT_FIELD_List_items, _PyJIT_REP_WORD));
    _PyJitRef le1 = _PyMethodJit_BeDup(&be,
        _PyMethodJit_BeLoadFieldIndexed(&be, lo, li1, _PyJIT_FIELD_List_items, _PyJIT_REP_WORD));
    mj_store_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl), le0);
    mj_store_tpl(&be, JIT_TPL_SLOT(hc->e1_tpl), le1);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = adv_bid;

    _PyMethodJit_BeInit(&be, m, adv_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef rcur = mj_load_tpl(&be, JIT_TPL_SLOT(hc->raw_tpl), _PyJIT_REP_I64);
    _PyJitRef is_l2 = mj_emit_node(
                          &be,
                          _PyJitB_arith_And(rcur, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, MJ_VITER_LEN2_BIT)),
                          _PyJIT_REP_I64);
    _PyJitRef is_l2_b = mj_emit_node(
                            &be,
                            _PyJitB_arith_Ne(is_l2, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0)),
                            _PyJIT_REP_BOOL);
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->u.branch.cond = is_l2_b;
    be_block(&be)->succ[0] = adv_len2_bid;
    be_block(&be)->succ[1] = adv_norm_bid;

    _PyMethodJit_BeInit(&be, m, adv_len2_bid, hc->w, MJ_FRAME_LIVE, NULL);
    int64_t empty_tup_w = (int64_t)_PyValue_Word(
        PyValue_FromObjectBorrow((PyObject *)&_Py_SINGLETON(tuple_empty)));
    _PyJitRef old_l2 = _PyMethodJit_BeLoadHome(&be, vl->it_slot);
    _PyMethodJit_BeStoreHome(&be, vl->it_slot,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, empty_tup_w));
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot,
        mj_emit_node(
            &be,
            _PyJitB_val_TagIndex(_PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT)),
            _PyJIT_REP_WORD));
    _PyMethodJit_BeClose(&be, old_l2);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = pub_bid;

    _PyMethodJit_BeInit(&be, m, adv_norm_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef ni = be_arith_i64(&be, _PyJIT_OP_arith_Add,
        mj_load_tpl(&be, JIT_TPL_SLOT(hc->idx_tpl), _PyJIT_REP_I64),
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1));
    _PyJitRef nraw = mj_emit_node(
                         &be,
                         _PyJitB_arith_Or(ni, _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT)),
                         _PyJIT_REP_SIZE);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot,
        mj_emit_node(&be, _PyJitB_val_TagIndex(nraw), _PyJIT_REP_WORD));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = pub_bid;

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
        be_block(&be)->term = MJ_TERM_JUMP;
        be_block(&be)->succ[0] = hc->body_bid;
        return m->failed ? -1 : 0;
    }

    int32_t fill_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t alloc_err_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fill_bid < 0 || alloc_err_bid < 0) {
        return -1;
    }
    _PyMethodJit_BeInit(&be, m, pub_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&be);
    MJBlock *ab = be_block(&be);
    ab->term = MJ_TERM_CASES;
    ab->u.cases.call_op = _PyJIT_OP_obj_AllocTuple;
    ab->u.cases.call_nargs = 1;
    ab->u.cases.ncases = 2;
    ab->u.cases.drain_after = 0;
    ab->u.cases.call_out_slot = _PyJIT_NO_REF;
    ab->u.cases.call_args[0] = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 2);
    ab->succ[0] = fill_bid;
    ab->succ[1] = alloc_err_bid;
    ab->u.cases.payload_slot[0] = (int16_t)hc->tup_tpl;
    ab->u.cases.payload_slot[1] = -1;
    ab->u.cases.second_slot[0] = -1;
    ab->u.cases.second_slot[1] = -1;

    _PyMethodJit_BeInit(&be, m, alloc_err_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BeCloseEx(&be, mj_load_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl), _PyJIT_REP_WORD), 1);
    _PyMethodJit_BeCloseEx(&be, mj_load_tpl(&be, JIT_TPL_SLOT(hc->e1_tpl), _PyJIT_REP_WORD), 1);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->err_bid;

    _PyMethodJit_BeInit(&be, m, fill_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef t = mj_load_tpl(&be, JIT_TPL_SLOT(hc->tup_tpl), _PyJIT_REP_WORD);
    _PyJitRef tv = mj_emit_node(&be, _PyJitB_val_AsObject(t), _PyJIT_REP_PTR);
    _PyMethodJit_BeInitField(&be, tv, _PyJIT_FIELD_Tuple_items, 0,
        mj_load_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl), _PyJIT_REP_WORD));
    _PyMethodJit_BeInitField(&be, tv, _PyJIT_FIELD_Tuple_items, 1,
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
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->body_bid;
    return m->failed ? -1 : 0;
}

static int
viter_emit_slice_header(MJMethod *m, const MJVirtualIterLoop *vl, const MJViterHdrCtx *hc)
{
    MJBlockEmit be;
    int32_t tup_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t str_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t pub_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (tup_bid < 0 || str_bid < 0 || pub_bid < 0) {
        return -1;
    }

    _PyMethodJit_BeInit(&be, m, hc->step_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef lo = mj_emit_node(
                       &be,
                       _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, vl->it_slot)),
                       _PyJIT_REP_PTR);
    _PyJitRef ltp = _PyMethodJit_BeLoadFieldCached(
        &be, lo, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ltp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyList_Type),
                     tup_bid) < 0) {
        return -1;
    }
    _PyJitRef li = mj_load_tpl(&be, JIT_TPL_SLOT(hc->idx_tpl), _PyJIT_REP_I64);
    _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(
        &be, lo, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
    _PyJitRef lstop = vl->slice_open_stop
        ? lsz : viter_emit_clamp_bound(&be, lsz, vl->const_stop);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, li, lstop, hc->exhaust_bid) < 0) {
        return -1;
    }
    mj_store_tpl(
        &be,
        JIT_TPL_SLOT(hc->e0_tpl),
        _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadFieldIndexed(&be, lo, li, _PyJIT_FIELD_List_items, _PyJIT_REP_WORD)));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = pub_bid;

    _PyMethodJit_BeInit(&be, m, tup_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef to = mj_emit_node(
                       &be,
                       _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, vl->it_slot)),
                       _PyJIT_REP_PTR);
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &be, to, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ttp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     str_bid) < 0) {
        return -1;
    }
    _PyJitRef ti = mj_load_tpl(&be, JIT_TPL_SLOT(hc->idx_tpl), _PyJIT_REP_I64);
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
        &be, to, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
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
        _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadFieldIndexed(&be, to, ti, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD)));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = pub_bid;

    _PyMethodJit_BeInit(&be, m, str_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef so = mj_emit_node(
                       &be,
                       _PyJitB_val_AsObject(_PyMethodJit_BeLoadHome(&be, vl->it_slot)),
                       _PyJIT_REP_PTR);
    _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
        &be, so, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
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
        &be, so, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_SIZE, -1);
    _PyJitRef sstop = vl->slice_open_stop
        ? slen : viter_emit_clamp_bound(&be, slen, vl->const_stop);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, si, sstop, hc->exhaust_bid) < 0) {
        return -1;
    }
    mj_store_tpl(&be, JIT_TPL_SLOT(hc->e0_tpl),
        mj_emit_node(&be, _PyJitB_obj_AsciiCharAt(so, si), _PyJIT_REP_WORD));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = pub_bid;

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
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->body_bid;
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
    int32_t slot_step_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t slot_item_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t slot_end_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (slot_step_bid < 0 || slot_item_bid < 0 || slot_end_bid < 0) {
        return -1;
    }

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, slot_step_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef it_v = _PyMethodJit_BeLoadHome(&be, vl->it_slot);
    if (_PyMethodJit_BeEmitGuard(
            &be, mj_emit_node(&be, _PyJitB_val_IsObject(it_v), _PyJIT_REP_BOOL),
            interp_for) < 0)
    {
        return -1;
    }
    _PyMethodJit_BePublishIp(&be);
    MJBlock *sb = be_block(&be);
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = _PyJIT_OP_obj_SlotStep;
    sb->u.cases.call_nargs = 3;
    sb->u.cases.ncases = 3;
    sb->u.cases.drain_after = 1;
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    sb->u.cases.call_args[0] = _PyMethodJit_BeThread(&be);
    sb->u.cases.call_args[1] = _PyMethodJit_BeFrame(&be);
    sb->u.cases.call_args[2] = it_v;
    sb->succ[0] = slot_item_bid;
    sb->succ[1] = slot_end_bid;
    sb->succ[2] = hc->err_bid;
    sb->u.cases.payload_slot[0] = (int16_t)hc->tup_tpl;
    sb->u.cases.payload_slot[1] = (int16_t)hc->tup_tpl;
    sb->u.cases.payload_slot[2] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;
    sb->u.cases.second_slot[2] = -1;

    _PyMethodJit_BeInit(&be, m, slot_end_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BeClose(&be, mj_load_tpl(&be, JIT_TPL_SLOT(hc->tup_tpl), _PyJIT_REP_WORD));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->exhaust_bid;

    if (!vl->has_unpack2) {
        _PyMethodJit_BeInit(&be, m, slot_item_bid, hc->w, MJ_FRAME_LIVE, NULL);
        _PyJitRef item = mj_load_tpl(&be, JIT_TPL_SLOT(hc->tup_tpl), _PyJIT_REP_WORD);
        _PyJitRef old_item = _PyMethodJit_BeLoadHome(&be, vl->item_slot);
        _PyMethodJit_BeStoreHome(&be, vl->item_slot, item);
        _PyMethodJit_BeClose(&be, old_item);
        be_block(&be)->term = MJ_TERM_JUMP;
        be_block(&be)->succ[0] = hc->body_bid;
        return m->failed ? -1 : slot_step_bid;
    }

    int32_t interp_unpack = _PyMethodJit_GetInterpretBlock(m, vl->unpack_w);
    int32_t unpack_bail_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (interp_unpack < 0 || unpack_bail_bid < 0) {
        return -1;
    }
    _PyMethodJit_BeInit(&be, m, unpack_bail_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef bitem = mj_load_tpl(&be, JIT_TPL_SLOT(hc->tup_tpl), _PyJIT_REP_WORD);
    _PyJitRef bold = _PyMethodJit_BeLoadHome(&be, vl->item_slot);
    _PyMethodJit_BeStoreHome(&be, vl->item_slot, bitem);
    _PyMethodJit_BeClose(&be, bold);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = interp_unpack;

    _PyMethodJit_BeInit(&be, m, slot_item_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef item = mj_load_tpl(&be, JIT_TPL_SLOT(hc->tup_tpl), _PyJIT_REP_WORD);
    if (_PyMethodJit_BeEmitGuard(
            &be, mj_emit_node(&be, _PyJitB_val_IsObject(item), _PyJIT_REP_BOOL),
            unpack_bail_bid) < 0)
    {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(&be, _PyJitB_val_AsObject(item), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     unpack_bail_bid) < 0)
    {
        return -1;
    }
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, tsz,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 2),
                     unpack_bail_bid) < 0)
    {
        return -1;
    }
    _PyJitRef e0 = _PyMethodJit_BeDup(
        &be, _PyMethodJit_BeLoadFieldIndexed(
            &be, obj, _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 0),
            _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD));
    _PyJitRef e1 = _PyMethodJit_BeDup(
        &be, _PyMethodJit_BeLoadFieldIndexed(
            &be, obj, _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 1),
            _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD));
    _PyMethodJit_BeClose(&be, item);
    _PyJitRef old0 = _PyMethodJit_BeLoadHome(&be, vl->dst0_slot);
    _PyMethodJit_BeStoreHome(&be, vl->dst0_slot, e0);
    _PyMethodJit_BeClose(&be, old0);
    _PyJitRef old1 = _PyMethodJit_BeLoadHome(&be, vl->dst1_slot);
    _PyMethodJit_BeStoreHome(&be, vl->dst1_slot, e1);
    _PyMethodJit_BeClose(&be, old1);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->body_bid;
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
    assert(vid >= 0 && vid < m->nviter_loops);
    MJVirtualIterLoop *vl = &m->viters[vid];
    int32_t entry_bid = m->winfo[w].entry_block;
    int32_t body_bid = _PyMethodJit_TargetWordBlock(m, vl->body_start_w);
    int32_t done_bid = _PyMethodJit_TargetWordBlock(m, vl->done_w);
    int32_t interp_for = _PyMethodJit_GetInterpretBlock(m, vl->for_w);
    if (body_bid < 0 || done_bid < 0 || interp_for < 0) {
        return -1;
    }
    /* body_entry_bid must be a lowered block, never a direct unlowered
     * interpreter exit that would bypass virtual-iterator finalization. */
    if (viter_is_exit_to_interp(m->blocks[body_bid].term)) {
        m->failed = 1;
        return -1;
    }
    vl->header_bid = entry_bid;
    vl->body_entry_bid = body_bid;
    vl->done_bid = done_bid;
    vl->expanded = 1;
    m->blocks[entry_bid].viter_hdr_id = (int8_t)vid;

    int32_t mat_for_bid = viter_emit_materialize_tramp(m, vid, vl, vl->for_w, interp_for);
    int32_t exhaust_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t step_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t err_bid = _PyMethodJit_NewBlock(m, -1, 1);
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
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = done_bid;

    MJBlock *eb = &m->blocks[err_bid];
    eb->term = MJ_TERM_EXIT_RAISE;
    eb->u.exit_raise.word = vl->for_w;
    eb->u.exit_raise.entry = ROP_POINT_ForIter_Failed;
    eb->u.exit_raise.use_frame_ip = 0;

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
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = step_bid;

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
    const MJBlock *b = &m->blocks[bid];
    return b->py_word >= 0 && (uint32_t)b->py_word < m->nwords &&
           m->winfo[b->py_word].handler == ROP_HANDLER_IterClose_Retire &&
           (int)IR_A(m->words[b->py_word]) == it_slot;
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
    if (ctx->m->blocks[tgt].viter_mat_id == ctx->vid) {
        return;
    }
    if (viter_is_exit_to_interp(ctx->m->blocks[tgt].term)) {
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
    for (int vid = 0; vid < m->nviter_loops; vid++) {
        const MJVirtualIterLoop *vl = &m->viters[vid];
        if (!vl->expanded || vl->body_entry_bid < 0) {
            continue;
        }
        uint32_t orig_nblocks = m->nblocks;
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
         * reachable interpreter exits using shared _PyMethodOpt_BlockForEachEdge. */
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
            m->blocks[vl->body_entry_bid].viter_mat_id != vid)
        {
            in_body[vl->body_entry_bid] = 1;
            queue[qt++] = vl->body_entry_bid;
        }
        if (vl->header_bid >= 0 && (uint32_t)vl->header_bid < orig_nblocks) {
            const MJBlock *hb = &m->blocks[vl->header_bid];
            int32_t step_bid = vl->step_bid;
            if (step_bid >= 0 && (uint32_t)step_bid < orig_nblocks &&
                step_bid != vl->header_bid && step_bid != vl->done_bid &&
                m->blocks[step_bid].viter_mat_id != vid &&
                !in_body[step_bid])
            {
                in_body[step_bid] = 1;
                queue[qt++] = step_bid;
            }
            /* header_bid itself may carry a body gate (e.g. from fused
             * Unpack). If an outer viter already attached viter_divert_bid,
             * seed it into BFS so this viter chains onto the diversion path;
             * otherwise record header_bid in gate_list for new diversion wrap. */
            if (hb->has_body_gate && hb->py_word >= 0) {
                if (hb->has_viter_divert) {
                    int32_t db = hb->viter_divert_bid;
                    if (db >= 0 && (uint32_t)db < orig_nblocks &&
                        m->blocks[db].viter_mat_id != vid && !in_body[db])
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
            const MJBlock *b = &m->blocks[bid];
            if (viter_is_exit_to_interp(b->term)) {
                continue;
            }
            if (viter_block_retires_iter(m, bid, vl->it_slot)) {
                continue;
            }
            if (b->has_body_gate && b->py_word >= 0 && !b->has_viter_divert) {
                gate_list[n_gates++] = bid;
            }
            _PyMethodOpt_BlockForEachEdge(b, viter_bfs_edge_cb, &bctx);
        }

        /* Phase 2: Pre-allocate every required materialization trampoline
         * before mutating any block edges so block growth never invalidates
         * live pointers. */
        for (uint32_t ei = 0; ei < n_exits; ei++) {
            int32_t exit_bid = exit_list[ei];
            uint32_t ew = m->blocks[exit_bid].u.exit.word;
            int32_t mb = viter_emit_materialize_tramp(m, vid, vl, ew, exit_bid);
            if (mb < 0) {
                return -1;
            }
            mat_map[exit_bid] = mb;
        }

        /* Phase 3: Atomically redirect every outgoing edge (succ, guard, aux)
         * via the shared _PyMethodOpt_BlockRemapEdges() mutator. */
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
                (void)_PyMethodOpt_BlockRemapEdges(
                    &m->blocks[bid], viter_remap_edge_cb, &rctx);
            }
        }

        /* Phase 4: Attach materialization trampolines to every body
         * gate in this live virtual region that does not yet have one. */
        for (uint32_t gi = 0; gi < n_gates; gi++) {
            int32_t gbid = gate_list[gi];
            uint32_t gw = (uint32_t)m->blocks[gbid].py_word;
            int32_t dexit = _PyMethodJit_NewBlock(m, -1, 1);
            if (dexit < 0) {
                return -1;
            }
            m->blocks[dexit].term = MJ_TERM_EXIT_INTERPRET;
            m->blocks[dexit].u.exit.word = gw;
            int32_t mb = viter_emit_materialize_tramp(m, vid, vl, gw, dexit);
            if (mb < 0) {
                return -1;
            }
            m->blocks[gbid].viter_divert_bid = mb;
            m->blocks[gbid].has_viter_divert = 1;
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
