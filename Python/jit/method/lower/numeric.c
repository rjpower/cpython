/*
 * Binary and unary numeric fast-path lowering, check-predicate guard inlining,
 * compact-ASCII string char/equality split lowerings, and deque truth testing
 * for the Method JIT.
 *
 * Generic binary/add/unary handlers emit inline int51 and float fast paths
 * ahead of feedback-ticked fallback exits; split-string ops share dispatch
 * between outer expansion (expand.c) and inlined frames (inline_vframe.c).
 */

#include "Python.h"
#include "pycore_jit_memory.h"
#include "pycore_backoff.h"
#include "pycore_code.h"
#include "pycore_collections.h"
#include "pycore_dict.h"
#include "pycore_feedback.h"
#include "pycore_global_objects.h"
#include "pycore_interp_structs.h"
#include "pycore_ir.h"
#include "jit_ir.h"
#include "pycore_list.h"
#include "pycore_object.h"
#include "pycore_range.h"
#include "pycore_rop_metadata.h"
#include "pycore_runtime.h"
#include "pycore_setobject.h"
#include "pycore_tuple.h"
#include "pycore_typeobject.h"
#include "pycore_unicodeobject.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "lower.h"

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
    if (_PyMethodLower_EmitFbTick(&be, fb, due_bid) < 0) {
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
    if (!y_local && (x_local || y_slot != x_slot)) {
        taken_y = _PyMethodJit_BeLoadHome(&be, y_slot);
        _PyMethodJit_BeStoreHome(&be, y_slot, zword);
    }
    _PyJitRef old_dst = _PyMethodJit_BeLoadHome(&be, dst_slot);
    _PyMethodJit_BeStoreHome(&be, dst_slot, res);
    if (taken_y != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(&be, taken_y);
    }
    if (taken_x != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(&be, taken_x);
    }
    _PyMethodJit_BeClose(&be, old_dst);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = next_bid;

    /* Failed: retire temporary operands [y, x] before raising */
    _PyMethodJit_BeInit(&be, m, failed_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef fzword = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);
    _PyJitRef to_close[2];
    int nc = 0;
    if (!y_local) {
        to_close[nc++] = _PyMethodJit_BeLoadHome(&be, y_slot);
        _PyMethodJit_BeStoreHome(&be, y_slot, fzword);
    }
    if (!x_local && (y_local || x_slot != y_slot)) {
        to_close[nc++] = _PyMethodJit_BeLoadHome(&be, x_slot);
        _PyMethodJit_BeStoreHome(&be, x_slot, fzword);
    }
    _PyMethodJit_BeEmitNodrainClosesPreservingExc(&be, to_close, nc, 1);
    MJBlock *fb_blk = be_block(&be);
    fb_blk->term = MJ_TERM_EXIT_RAISE;
    fb_blk->u.exit_raise.word = w;
    fb_blk->u.exit_raise.entry = is_add ? ROP_POINT_Add_OpFailed : ROP_POINT_Binary_OpFailed;
    fb_blk->u.exit_raise.use_frame_ip = 0;

    return m->failed ? -1 : 0;
}

static void
be_emit_unary_inline_publish(MJBlockEmit *be, int dst_slot,
                             int x_slot, int x_local,
                             _PyJitRef res, int32_t next_bid)
{
    int dst_cleared = (!x_local && dst_slot == x_slot);
    if (!x_local && x_slot != dst_slot) {
        _PyJitRef zword = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
        _PyMethodJit_BeStoreHome(be, x_slot, zword);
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

/* Fast hot-path specialization for Unary.Generic(NEGATIVE): keeps both
 * inline float and inline int negation hot without cross-block TplLoad
 * (so dom can fold the type test) and marks the general arith.UnaryOp
 * fallback cold so PEA and LICM can optimize across `-x`. */
int
_PyMethodSpecial_ExpandUnaryNegFast(MJMethod *m, uint32_t w,
                                    int32_t entry_bid, MJBlockEmit *ebb_be)
{
    _PyIRWord head = m->words[w];
    uint32_t wlen = (uint32_t)_PyIR_WordLength(head);
    int dst_slot = (int)IR_A(head);
    int x_slot = (int)IR_B(head);
    int x_local = (head & IR_F_LOCAL_B) != 0;

    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + wlen);
    int32_t float_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t int_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t slots_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t result_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t failed_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (next_bid < 0 || float_bid < 0 || int_bid < 0 ||
        slots_bid < 0 || result_bid < 0 || failed_bid < 0) {
        return -1;
    }
    if (m->max_tpl_slots < 1) {
        m->max_tpl_slots = 1;
    }

    MJBlockEmit be;
    if (ebb_be != NULL) {
        be = *ebb_be;
        be.py_word = w;
        be.frame_phase = MJ_FRAME_LIVE;
        if (be.ebb != NULL) {
            _PyMethodJit_EbbClearTpl(be.ebb);
        }
    }
    else {
        _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    }

    _PyJitRef v = _PyMethodJit_BeLoadHome(&be, x_slot);
    _PyJitRef is_flt = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_val_BothInlineFloat, _PyJIT_REP_BOOL, v, v);
    MJBlock *eb = be_block(&be);
    eb->term = MJ_TERM_BRANCH;
    eb->u.branch.cond = is_flt;
    eb->succ[0] = float_bid;
    eb->succ[1] = int_bid;
    if (ebb_be != NULL) {
        *ebb_be = be;
    }

    /* Hot inline float negation */
    _PyMethodJit_BeInit(&be, m, float_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef fv = _PyMethodJit_BeLoadHome(&be, x_slot);
    _PyJitRef d = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsDouble, _PyJIT_REP_F64, fv);
    _PyJitRef nd = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_arith_NegDouble, _PyJIT_REP_F64, d);
    _PyJitRef nd_arg[1] = {nd};
    _PyJitRef fres = be_emit_checked_op(
        &be, _PyJIT_OP_val_FloatWord, _PyJIT_REP_WORD, nd_arg, 1, slots_bid);
    be_emit_unary_inline_publish(&be, dst_slot, x_slot, x_local, fres, next_bid);

    /* Hot inline int negation */
    _PyMethodJit_BeInit(&be, m, int_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef iv = _PyMethodJit_BeLoadHome(&be, x_slot);
    _PyJitRef is_int = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, iv, iv);
    if (_PyMethodJit_BeEmitGuard(&be, is_int, slots_bid) < 0) {
        return -1;
    }
    _PyJitRef s = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_IntScaled, _PyJIT_REP_SCALED, iv);
    _PyJitRef s_arg[1] = {s};
    _PyJitRef ns = be_emit_checked_op(
        &be, _PyJIT_OP_arith_NegChecked, _PyJIT_REP_SCALED, s_arg, 1, slots_bid);
    _PyJitRef ires = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_FromIntScaled, _PyJIT_REP_WORD, ns);
    be_emit_unary_inline_publish(&be, dst_slot, x_slot, x_local, ires, next_bid);

    /* Cold fallback: arith.UnaryOp(NEGATIVE, xo) */
    _PyMethodJit_BeInit(&be, m, slots_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef xv = _PyMethodJit_BeLoadHome(&be, x_slot);
    _PyJitRef xo;
    if (x_local) {
        xo = _PyMethodJit_BeDup(&be, xv);
    }
    else {
        _PyJitRef zword = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);
        _PyMethodJit_BeStoreHome(&be, x_slot, zword);
        xo = xv;
    }
    _PyMethodJit_BePublishIp(&be);
    _PyJitRef op_ref = _PyMethodJit_BeConst(
        &be, _PyJIT_REP_I64, (int64_t)ROP_UNARYOP_NEGATIVE);
    MJBlock *sb = be_block(&be);
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = _PyJIT_OP_arith_UnaryOp;
    sb->u.cases.call_nargs = 2;
    sb->u.cases.ncases = 2;
    sb->u.cases.drain_after = 1;
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    sb->u.cases.call_args[0] = op_ref;
    sb->u.cases.call_args[1] = xo;
    sb->succ[0] = result_bid;
    sb->succ[1] = failed_bid;
    sb->u.cases.payload_slot[0] = 0;
    sb->u.cases.payload_slot[1] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;

    _PyMethodJit_BeInit(&be, m, result_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef res = _PyMethodJit_BeLoadTpl(&be, 0, _PyJIT_REP_WORD);
    _PyJitRef old_dst = _PyMethodJit_BeLoadHome(&be, dst_slot);
    _PyMethodJit_BeStoreHome(&be, dst_slot, res);
    _PyMethodJit_BeClose(&be, old_dst);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = next_bid;

    MJBlock *fb_blk = &m->blocks[failed_bid];
    fb_blk->term = MJ_TERM_EXIT_RAISE;
    fb_blk->u.exit_raise.word = w;
    fb_blk->u.exit_raise.entry = ROP_POINT_Unary_Failed;
    fb_blk->u.exit_raise.use_frame_ip = 0;

    return m->failed ? -1 : 0;
}


/* Inline guard-predicates immediately consumed by _PyJIT_TPL_CHECK:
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


/* ---- Unified dispatchers shared by expand.c and inline_vframe.c ---- */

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


int
_PyMethodLower_TryInlineSlotTruthDeque(const MJInlineSite *site, uint16_t *next_slot,
                            MJBlockEmit *be, const _PyJitRef *args,
                            const _PyFbHeader *fh, const int32_t *succ)
{
    if (fh == NULL || fh->kind != FB_UNARY ||
        be_block(be)->is_cold ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 8 ||
        *next_slot + 1u > MJ_EBB_MAX_TPL) {
        return 0;
    }
    const _PyFbUnary *ufb = (const _PyFbUnary *)fh;
    _PyCollectionsDequeAppendInfo dq;
    if (ufb->type_version == 0 ||
        !_PyCollections_GetDequeAppendInfo(_PyInterpreterState_GET(), &dq) ||
        ufb->type_version != dq.deque_type_version) {
        return 0;
    }
    MJMethod *m = site->m;
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    /* Enclosing entry check reserved 1 tpl slot (*next_slot + 1u <= MJ_EBB_MAX_TPL). */
    uint16_t v_slot = (uint16_t)special_alloc_tpl(m, next_slot);
    _PyMethodJit_BeStoreTpl(be, v_slot, args[0]);

    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef fv = _PyMethodJit_BeLoadTpl(&fbe, v_slot, _PyJIT_REP_WORD);
    MJBlock *fb = be_block(&fbe);
    fb->term = MJ_TERM_CASES;
    fb->u.cases.call_op = _PyJIT_OP_val_SlotTruth;
    fb->u.cases.call_nargs = 1;
    fb->u.cases.ncases = 3;
    fb->u.cases.drain_after = (site->ic == NULL)
        ? (uint8_t)_PyMethodPlan_NeedsDrainAfter(_PyJIT_OP_val_SlotTruth) : 0;
    fb->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb->u.cases.call_args[0] = fv;
    for (int ci = 0; ci < 3; ci++) {
        fb->succ[ci] = succ[ci];
        fb->u.cases.payload_slot[ci] = -1;
        fb->u.cases.second_slot[ci] = -1;
    }

    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[0]);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef tv = _PyMethodJit_BeLoadFieldCached(
        be, tp, _PyJIT_FIELD_Type_version, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tv,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)dq.deque_type_version),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef sz = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_VarObject_size, _PyJIT_REP_I64, -1);
    _PyJitRef nz = be_cmp_bool(
        be, _PyJIT_OP_arith_Ne, sz,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    MJBlock *b = be_block(be);
    b->term = MJ_TERM_BRANCH;
    b->u.branch.cond = nz;
    b->succ[0] = succ[0];
    b->succ[1] = succ[1];
    return m->failed ? -1 : 1;
}

#endif  /* _PY_JIT_SUPPORTED */
