/* Shared straight-line IR emitters for guard-then-commit intrinsics,
 * parameterized over _PyJitEmitSink so both Method JIT and Trace JIT emit
 * identical guards and layout accesses with zero consumer-policy leakage. */

#include "Python.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "pycore_collections.h"
#include "pycore_dict.h"
#include "pycore_list.h"
#include "pycore_setobject.h"
#include "pycore_typeobject.h"
#include "pycore_unicodeobject.h"
#include "pycore_value.h"
#include "jit_intrinsic_emit.h"

static inline _PyJitRef
_pyjit_sink_unary(const _PyJitEmitSink *s, uint16_t op, uint8_t rep,
                  _PyJitRef a)
{
    _PyJitRef args[1] = {a};
    return s->emit_op(s->ctx, op, rep, 0, 0, args, 1);
}

static inline _PyJitRef
_pyjit_sink_binop(const _PyJitEmitSink *s, uint16_t op, uint8_t rep,
                  _PyJitRef a, _PyJitRef b)
{
    _PyJitRef args[2] = {a, b};
    return s->emit_op(s->ctx, op, rep, 0, 0, args, 2);
}

static inline _PyJitRef
_pyjit_sink_ternary(const _PyJitEmitSink *s, uint16_t op, uint8_t rep,
                    _PyJitRef a, _PyJitRef b, _PyJitRef c)
{
    _PyJitRef args[3] = {a, b, c};
    return s->emit_op(s->ctx, op, rep, 0, 0, args, 3);
}

static inline _PyJitRef
_pyjit_sink_add(const _PyJitEmitSink *s, _PyJitRef a, _PyJitRef b)
{
    return _pyjit_sink_binop(s, _PyJIT_OP_arith_Add, _PyJIT_REP_I64, a, b);
}

static inline _PyJitRef
_pyjit_sink_sub(const _PyJitEmitSink *s, _PyJitRef a, _PyJitRef b)
{
    return _pyjit_sink_binop(s, _PyJIT_OP_arith_Sub, _PyJIT_REP_I64, a, b);
}

static inline _PyJitRef
_pyjit_sink_mul(const _PyJitEmitSink *s, _PyJitRef a, _PyJitRef b)
{
    return _pyjit_sink_binop(s, _PyJIT_OP_arith_Mul, _PyJIT_REP_I64, a, b);
}

static inline _PyJitRef
_pyjit_sink_and(const _PyJitEmitSink *s, uint8_t rep, _PyJitRef a, _PyJitRef b)
{
    return _pyjit_sink_binop(s, _PyJIT_OP_arith_And, rep, a, b);
}

static inline _PyJitRef
_pyjit_sink_shl_v(const _PyJitEmitSink *s, _PyJitRef a, _PyJitRef b)
{
    return _pyjit_sink_binop(s, _PyJIT_OP_arith_Shl, _PyJIT_REP_I64, a, b);
}

static inline _PyJitRef
_pyjit_sink_shl(const _PyJitEmitSink *s, _PyJitRef a, int64_t shift)
{
    return _pyjit_sink_shl_v(s, a, s->emit_const(s->ctx, _PyJIT_REP_I64, shift));
}

static inline _PyJitRef
_pyjit_sink_shr_v(const _PyJitEmitSink *s, uint8_t rep, _PyJitRef a, _PyJitRef b)
{
    return _pyjit_sink_binop(s, _PyJIT_OP_arith_Shr, rep, a, b);
}

static inline _PyJitRef
_pyjit_sink_eq(const _PyJitEmitSink *s, _PyJitRef a, _PyJitRef b)
{
    return _pyjit_sink_binop(s, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, a, b);
}

static inline _PyJitRef
_pyjit_sink_ne(const _PyJitEmitSink *s, _PyJitRef a, _PyJitRef b)
{
    return _pyjit_sink_binop(s, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, a, b);
}

static inline _PyJitRef
_pyjit_sink_le(const _PyJitEmitSink *s, _PyJitRef a, _PyJitRef b)
{
    return _pyjit_sink_binop(s, _PyJIT_OP_arith_Le, _PyJIT_REP_BOOL, a, b);
}

static inline _PyJitRef
_pyjit_sink_ltu(const _PyJitEmitSink *s, _PyJitRef a, _PyJitRef b)
{
    return _pyjit_sink_binop(s, _PyJIT_OP_arith_LtU, _PyJIT_REP_BOOL, a, b);
}

static inline int
_pyjit_sink_guard_eq(const _PyJitEmitSink *s, _PyJitRef a, _PyJitRef b)
{
    return s->emit_guard(s->ctx, _pyjit_sink_eq(s, a, b));
}

static inline int
_pyjit_sink_guard_ne(const _PyJitEmitSink *s, _PyJitRef a, _PyJitRef b)
{
    return s->emit_guard(s->ctx, _pyjit_sink_ne(s, a, b));
}

static inline int
_pyjit_sink_guard_le(const _PyJitEmitSink *s, _PyJitRef a, _PyJitRef b)
{
    return s->emit_guard(s->ctx, _pyjit_sink_le(s, a, b));
}

static inline int
_pyjit_sink_guard_ltu(const _PyJitEmitSink *s, _PyJitRef a, _PyJitRef b)
{
    return s->emit_guard(s->ctx, _pyjit_sink_ltu(s, a, b));
}

static inline _PyJitRef
_pyjit_sink_addr_at(const _PyJitEmitSink *s, _PyJitRef base, _PyJitRef off)
{
    return _pyjit_sink_binop(s, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR,
                             base, off);
}

static inline _PyJitRef
_pyjit_sink_load_field(const _PyJitEmitSink *s, _PyJitRef obj,
                       uint16_t field, uint8_t rep, int64_t imm)
{
    _PyJitRef args[1] = {obj};
    return s->emit_op(s->ctx, _PyJIT_OP_obj_LoadField, rep, field, imm, args, 1);
}

static inline _PyJitRef
_pyjit_sink_load_field_idx(const _PyJitEmitSink *s, _PyJitRef obj,
                           uint16_t field, uint8_t rep, _PyJitRef idx)
{
    _PyJitRef args[2] = {obj, idx};
    return s->emit_op(s->ctx, _PyJIT_OP_obj_LoadField, rep, field, 0, args, 2);
}

static inline void
_pyjit_sink_store_field(const _PyJitEmitSink *s, _PyJitRef obj,
                        uint16_t field, _PyJitRef val)
{
    _PyJitRef args[2] = {obj, val};
    (void)s->emit_op(s->ctx, _PyJIT_OP_obj_StoreField, _PyJIT_REP_NONE,
                     field, -1, args, 2);
}

static inline _PyJitRef
_pyjit_sink_or(const _PyJitEmitSink *s, uint8_t rep, _PyJitRef a, _PyJitRef b)
{
    return _pyjit_sink_binop(s, _PyJIT_OP_arith_Or, rep, a, b);
}

static inline _PyJitRef
_pyjit_sink_load_u8(const _PyJitEmitSink *s, _PyJitRef base, int64_t off)
{
    _PyJitRef args[1] = {base};
    return s->emit_op(s->ctx, _PyJIT_OP_mem_Load8, _PyJIT_REP_I64, 0, off, args, 1);
}

static inline _PyJitRef
_pyjit_sink_load_u16(const _PyJitEmitSink *s, _PyJitRef base, int64_t off)
{
    _PyJitRef args[1] = {base};
    return s->emit_op(s->ctx, _PyJIT_OP_mem_Load16, _PyJIT_REP_I64, 0, off, args, 1);
}

static inline _PyJitRef
_pyjit_sink_load_u32(const _PyJitEmitSink *s, _PyJitRef base, int64_t off)
{
    _PyJitRef args[1] = {base};
    return s->emit_op(s->ctx, _PyJIT_OP_mem_Load32, _PyJIT_REP_I64, 0, off, args, 1);
}

static inline int
_pyjit_sink_cmp_guard(const _PyJitEmitSink *s, uint16_t cmp_op,
                      _PyJitRef a, _PyJitRef b)
{
    _PyJitRef cond = _pyjit_sink_binop(s, cmp_op, _PyJIT_REP_BOOL, a, b);
    return s->emit_guard(s->ctx, cond);
}

static inline int
_pyjit_sink_guard_exact_type(const _PyJitEmitSink *s, _PyJitRef val,
                             const PyTypeObject *type, _PyJitRef *out_obj)
{
    _PyJitRef is_obj = _pyjit_sink_unary(s, _PyJIT_OP_val_IsObject,
                                         _PyJIT_REP_BOOL, val);
    if (s->emit_guard(s->ctx, is_obj) < 0) {
        return -1;
    }
    _PyJitRef obj = _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject,
                                      _PyJIT_REP_PTR, val);
    _PyJitRef tp = _pyjit_sink_load_field(s, obj, _PyJIT_FIELD_Object_type,
                                          _PyJIT_REP_PTR, -1);
    if (_pyjit_sink_cmp_guard(
            s, _PyJIT_OP_arith_Eq, tp,
            s->emit_const(s->ctx, _PyJIT_REP_PTR, (int64_t)(uintptr_t)type)) < 0) {
        return -1;
    }
    *out_obj = obj;
    return 0;
}

static inline _PyJitRef
_pyjit_sink_load64(const _PyJitEmitSink *s, _PyJitRef base, int64_t off,
                   uint8_t rep)
{
    _PyJitRef args[1] = {base};
    return s->emit_op(s->ctx, _PyJIT_OP_mem_Load64, rep, 0, off, args, 1);
}

static inline void
_pyjit_sink_store8(const _PyJitEmitSink *s, _PyJitRef base, int64_t off,
                   _PyJitRef val)
{
    _PyJitRef args[2] = {base, val};
    (void)s->emit_op(s->ctx, _PyJIT_OP_mem_Store8, _PyJIT_REP_NONE, 0, off, args, 2);
}

static inline void
_pyjit_sink_store16(const _PyJitEmitSink *s, _PyJitRef base, int64_t off,
                    _PyJitRef val)
{
    _PyJitRef args[2] = {base, val};
    (void)s->emit_op(s->ctx, _PyJIT_OP_mem_Store16, _PyJIT_REP_NONE, 0, off, args, 2);
}

static inline void
_pyjit_sink_store32(const _PyJitEmitSink *s, _PyJitRef base, int64_t off,
                    _PyJitRef val)
{
    _PyJitRef args[2] = {base, val};
    (void)s->emit_op(s->ctx, _PyJIT_OP_mem_Store32, _PyJIT_REP_NONE, 0, off, args, 2);
}

static inline void
_pyjit_sink_store64(const _PyJitEmitSink *s, _PyJitRef base, int64_t off,
                    _PyJitRef val)
{
    _PyJitRef args[2] = {base, val};
    (void)s->emit_op(s->ctx, _PyJIT_OP_mem_Store64, _PyJIT_REP_NONE, 0, off, args, 2);
}

/* Shared inline collections.deque.append fast path (unbounded deque with room
 * in rightblock).  Emits all guards before any mutation, commits the append,
 * and writes the None result word to *out_res.  Returns 0 on success, -1 on
 * guard/emitter failure. */
int
_PyJitIntrinsic_EmitDequeAppend(const _PyJitEmitSink *s,
                                const _PyCollectionsDequeAppendInfo *info,
                                _PyJitRef self_val, _PyJitRef item_val,
                                _PyJitRef *out_res)
{
    _PyJitRef is_obj = _pyjit_sink_unary(s, _PyJIT_OP_val_IsObject,
                                         _PyJIT_REP_BOOL, self_val);
    if (s->emit_guard(s->ctx, is_obj) < 0) {
        return -1;
    }
    _PyJitRef dq = _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject,
                                     _PyJIT_REP_PTR, self_val);
    _PyJitRef tp = _pyjit_sink_load_field(s, dq, _PyJIT_FIELD_Object_type,
                                          _PyJIT_REP_PTR, -1);
    _PyJitRef tp_ver = _pyjit_sink_load_field(
        s, tp, _PyJIT_FIELD_Type_version, _PyJIT_REP_I64, -1);
    _PyJitRef g_ver = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, tp_ver,
        s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)info->deque_type_version));
    if (s->emit_guard(s->ctx, g_ver) < 0) {
        return -1;
    }
    /* Guard maxlen < 0 BEFORE any cold rightblock allocation. */
    _PyJitRef maxlen = _pyjit_sink_load64(s, dq, (int64_t)info->off_maxlen,
                                          _PyJIT_REP_I64);
    _PyJitRef g_unb = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Lt, _PyJIT_REP_BOOL, maxlen,
        s->emit_const(s->ctx, _PyJIT_REP_I64, 0));
    if (s->emit_guard(s->ctx, g_unb) < 0) {
        return -1;
    }
    _PyJitRef ridx0 = _pyjit_sink_load_u32(s, dq, (int64_t)info->off_rightindex);
    _PyJitRef has_room = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_LtU, _PyJIT_REP_BOOL, ridx0,
        s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)(info->blocklen - 1)));
    if (info->reserve_right != NULL) {
        _PyJitRef fn_ref = s->emit_const(s->ctx, _PyJIT_REP_PTR,
                                         (int64_t)(uintptr_t)info->reserve_right);
        _PyJitRef ok = _pyjit_sink_ternary(
            s, _PyJIT_OP_trace_ColdCallIfFalse, _PyJIT_REP_BOOL,
            has_room, dq, fn_ref);
        if (s->emit_guard(s->ctx, ok) < 0) {
            return -1;
        }
    }
    else if (s->emit_guard(s->ctx, has_room) < 0) {
        return -1;
    }

    /* Commit: unbounded deque with space in rightblock (no guards past here).
     * Reload rightindex after ColdCallIfFalse: if reserve_right allocated a
     * fresh rightblock it set rightindex = -1 (0xffffffff), so masking
     * (ridx + 1) to 32 bits wraps cleanly to 0 for both store32 and indexing. */
    _PyJitRef owned = s->emit_dup(s->ctx, item_val);
    _PyJitRef c_one = s->emit_const(s->ctx, _PyJIT_REP_I64, 1);
    _PyJitRef ridx = (info->reserve_right != NULL)
        ? _pyjit_sink_load_u32(s, dq, (int64_t)info->off_rightindex)
        : ridx0;
    _PyJitRef ridx1 = _pyjit_sink_add(s, ridx, c_one);
    if (info->reserve_right != NULL) {
        ridx1 = _pyjit_sink_binop(
            s, _PyJIT_OP_arith_And, _PyJIT_REP_I64, ridx1,
            s->emit_const(s->ctx, _PyJIT_REP_I64, 0xffffffffLL));
    }
    _pyjit_sink_store32(s, dq, (int64_t)info->off_rightindex, ridx1);
    _PyJitRef rb = _pyjit_sink_load64(s, dq, (int64_t)info->off_rightblock,
                                      _PyJIT_REP_PTR);
    _PyJitRef off = _pyjit_sink_add(
        s, _pyjit_sink_shl(s, ridx1, 3),
        s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)info->off_block_data));
    _PyJitRef dst = _pyjit_sink_addr_at(s, rb, off);
    s->emit_store_owned(s->ctx, dst, 0, owned);

    _PyJitRef sz = _pyjit_sink_load_field(
        s, dq, _PyJIT_FIELD_VarObject_size, _PyJIT_REP_I64, -1);
    _pyjit_sink_store_field(s, dq, _PyJIT_FIELD_VarObject_size,
                            _pyjit_sink_add(s, sz, c_one));

    _PyJitRef st = _pyjit_sink_load64(s, dq, (int64_t)info->off_state,
                                      _PyJIT_REP_I64);
    _pyjit_sink_store64(s, dq, (int64_t)info->off_state,
                        _pyjit_sink_add(s, st, c_one));

    *out_res = s->emit_const(s->ctx, _PyJIT_REP_WORD,
                             (int64_t)_PyValue_Word(PyValue_None));
    return 0;
}

/* Shared inline list.append(item) fast path (exact list with rejoining cold
 * capacity growth via obj.ListEnsureRoom).  Emits all guards before duping or
 * storing item_val and writes PyValue_None to *out_res.  Returns 0 on success,
 * -1 on failure. */
int
_PyJitIntrinsic_EmitListAppend(const _PyJitEmitSink *s, _PyJitRef self_val,
                               _PyJitRef item_val, _PyJitRef *out_res)
{
    static_assert(sizeof(PyValue) == 8,
                  "inline list.append assumes 8-byte PyValue elements");
    _PyJitRef lo = _PyJIT_NO_REF;
    if (_pyjit_sink_guard_exact_type(s, self_val, &PyList_Type, &lo) < 0) {
        return -1;
    }
    _PyJitRef ok = _pyjit_sink_unary(s, _PyJIT_OP_obj_ListEnsureRoom,
                                     _PyJIT_REP_BOOL, lo);
    if (s->emit_guard(s->ctx, ok) < 0) {
        return -1;
    }

    /* Commit: dup item, place into ob_item[n], increment ob_size. */
    _PyJitRef n = _pyjit_sink_load_field(s, lo, _PyJIT_FIELD_List_size,
                                         _PyJIT_REP_SIZE, -1);
    _PyJitRef owned = s->emit_dup(s->ctx, item_val);
    (void)_pyjit_sink_ternary(s, _PyJIT_OP_obj_ListPlaceItem, _PyJIT_REP_NONE,
                              lo, n, owned);
    _PyJitRef next_n = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Add, _PyJIT_REP_SIZE, n,
        s->emit_const(s->ctx, _PyJIT_REP_I64, 1));
    _pyjit_sink_store_field(s, lo, _PyJIT_FIELD_List_size, next_n);
    *out_res = s->emit_const(s->ctx, _PyJIT_REP_WORD,
                             (int64_t)_PyValue_Word(PyValue_None));
    return 0;
}

/* Shared inline list.pop() (0-arg) fast path.  Guards exact list, non-empty,
 * and no-shrink (new_n >= allocated/2 || allocated <= 32, matching
 * Objects/listobject.c:list_resize), then transfers ownership of ob_item[n-1]
 * directly to *out_res without RC traffic. */
int
_PyJitIntrinsic_EmitListPop0(const _PyJitEmitSink *s, _PyJitRef self_val,
                             _PyJitRef *out_res)
{
    static_assert(sizeof(PyValue) == 8,
                  "inline list.pop assumes 8-byte PyValue elements");
    _PyJitRef lo = _PyJIT_NO_REF;
    if (_pyjit_sink_guard_exact_type(s, self_val, &PyList_Type, &lo) < 0) {
        return -1;
    }
    _PyJitRef n = _pyjit_sink_load_field(s, lo, _PyJIT_FIELD_List_size,
                                         _PyJIT_REP_SIZE, -1);
    if (_pyjit_sink_cmp_guard(s, _PyJIT_OP_arith_Lt,
                              s->emit_const(s->ctx, _PyJIT_REP_I64, 0), n) < 0) {
        return -1;
    }
    _PyJitRef new_n = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Sub, _PyJIT_REP_SIZE, n,
        s->emit_const(s->ctx, _PyJIT_REP_I64, 1));
    _PyJitRef alloc = _pyjit_sink_load_field(s, lo, _PyJIT_FIELD_List_allocated,
                                             _PyJIT_REP_SIZE, -1);
    _PyJitRef half = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Shr, _PyJIT_REP_SIZE, alloc,
        s->emit_const(s->ctx, _PyJIT_REP_I64, 1));
    _PyJitRef no_shrink_half = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Le, _PyJIT_REP_BOOL, half, new_n);
    _PyJitRef no_shrink_small = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Le, _PyJIT_REP_BOOL, alloc,
        s->emit_const(s->ctx, _PyJIT_REP_I64, 32));
    _PyJitRef keep = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, no_shrink_half, no_shrink_small);
    if (s->emit_guard(s->ctx, keep) < 0) {
        return -1;
    }

    /* Commit: transfer ownership of ob_item[new_n] and update List.size */
    _PyJitRef items = _pyjit_sink_load_field(s, lo, _PyJIT_FIELD_List_items,
                                             _PyJIT_REP_PTR, -1);
    _PyJitRef elem_off = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Shl, _PyJIT_REP_SIZE, new_n,
        s->emit_const(s->ctx, _PyJIT_REP_I64, 3));
    _PyJitRef elem_ptr = _pyjit_sink_addr_at(s, items, elem_off);
    _PyJitRef removed = s->emit_load_owned(s->ctx, elem_ptr, 0);
    _pyjit_sink_store_field(s, lo, _PyJIT_FIELD_List_size, new_n);
    *out_res = removed;
    return 0;
}

static inline int
_pyjit_sink_guard_inline_int_hash(const _PyJitEmitSink *s, _PyJitRef key_val,
                                  _PyJitRef *out_hash)
{
    _PyJitRef is_int = _pyjit_sink_binop(
        s, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, key_val, key_val);
    if (s->emit_guard(s->ctx, is_int) < 0) {
        return -1;
    }
    _PyJitRef hash = _pyjit_sink_unary(s, _PyJIT_OP_val_IntIndex,
                                       _PyJIT_REP_I64, key_val);
    if (_pyjit_sink_guard_ne(s, hash,
                             s->emit_const(s->ctx, _PyJIT_REP_I64, -1)) < 0) {
        return -1;
    }
    *out_hash = hash;
    return 0;
}

_PyJitRef
_PyJitIntrinsic_EmitDictEntryAddr(const _PyJitEmitSink *s, _PyJitRef keys,
                                  _PyJitRef idx_bytes, _PyJitRef ix,
                                  int is_general,
                                  int64_t *out_key_disp, int64_t *out_val_disp)
{
    static_assert(sizeof(PyDictUnicodeEntry) == 16,
                  "dict entry addressing assumes 16-byte PyDictUnicodeEntry");
    static_assert(sizeof(PyDictKeyEntry) == 24,
                  "dict entry addressing assumes 24-byte PyDictKeyEntry");
    _PyJitRef entry_bytes = is_general
        ? _pyjit_sink_mul(s, ix,
                          s->emit_const(s->ctx, _PyJIT_REP_I64,
                                        (int64_t)sizeof(PyDictKeyEntry)))
        : _pyjit_sink_shl(s, ix, 4);
    _PyJitRef ep_off = _pyjit_sink_add(s, idx_bytes, entry_bytes);
    if (out_key_disp != NULL) {
        *out_key_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices) +
            (int64_t)(is_general ? offsetof(PyDictKeyEntry, me_key)
                                 : offsetof(PyDictUnicodeEntry, me_key));
    }
    if (out_val_disp != NULL) {
        *out_val_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices) +
            (int64_t)(is_general ? offsetof(PyDictKeyEntry, me_value)
                                 : offsetof(PyDictUnicodeEntry, me_value));
    }
    return _pyjit_sink_addr_at(s, keys, ep_off);
}

/* Shared straight-line single-probe dict.get(key[, default]) fast path on a
 * combined dict with 1-byte or 2-byte indices (3 <= dk_log2_size <= 15).
 * Handles exact str (DICT_KEYS_UNICODE), inline int51, and pointer-hashed
 * objects (DICT_KEYS_GENERAL) for BOTH probe-0 hits AND probe-0 DKIX_EMPTY
 * misses (branchlessly returning default_val without guard exits).  All guards
 * precede the dup so collisions, DKIX_DUMMY, split tables, or subclasses exit
 * cleanly before side effects. */
int
_PyJitIntrinsic_EmitDictGetHit(const _PyJitEmitSink *s, int key_kind,
                               _PyJitRef dict_val, _PyJitRef key_val,
                               _PyJitRef default_val,
                               PyObject *const_ko, Py_hash_t const_hash,
                               _PyJitRef *out_res)
{
    static_assert(DKIX_EMPTY == -1,
                  "dict.get fast path assumes DKIX_EMPTY == -1");
    _PyJitRef do_ = _PyJIT_NO_REF;
    if (_pyjit_sink_guard_exact_type(s, dict_val, &PyDict_Type, &do_) < 0) {
        return -1;
    }
    _PyJitRef ma_values = _pyjit_sink_load_field(
        s, do_, _PyJIT_FIELD_Dict_values, _PyJIT_REP_PTR, -1);
    if (_pyjit_sink_guard_eq(s, ma_values,
                             s->emit_const(s->ctx, _PyJIT_REP_PTR, 0)) < 0) {
        return -1;
    }
    _PyJitRef keys = _pyjit_sink_load_field(
        s, do_, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);

    int is_general = (key_kind != _PyJIT_DICT_KEY_CONST_STR &&
                      key_kind != _PyJIT_DICT_KEY_DYN_STR);
    _PyJitRef hash = _PyJIT_NO_REF;
    _PyJitRef key_cmp = _PyJIT_NO_REF;
    if (key_kind == _PyJIT_DICT_KEY_CONST_STR) {
        key_cmp = s->emit_const(s->ctx, _PyJIT_REP_PTR,
                                (int64_t)(uintptr_t)const_ko);
        if (const_hash != -1) {
            hash = s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)const_hash);
        }
        else {
            hash = _pyjit_sink_load_field(
                s, key_cmp, _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_SIZE, -1);
            if (_pyjit_sink_guard_ne(
                    s, hash, s->emit_const(s->ctx, _PyJIT_REP_I64, -1)) < 0) {
                return -1;
            }
        }
    }
    else if (key_kind == _PyJIT_DICT_KEY_DYN_STR) {
        _PyJitRef ko = _PyJIT_NO_REF;
        if (_pyjit_sink_guard_exact_type(s, key_val, &PyUnicode_Type, &ko) < 0) {
            return -1;
        }
        hash = _pyjit_sink_load_field(
            s, ko, _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_SIZE, -1);
        if (_pyjit_sink_guard_ne(
                s, hash, s->emit_const(s->ctx, _PyJIT_REP_I64, -1)) < 0) {
            return -1;
        }
        key_cmp = ko;
    }
    else if (key_kind == _PyJIT_DICT_KEY_CONST_INT ||
             key_kind == _PyJIT_DICT_KEY_CONST_PTR) {
        hash = s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)const_hash);
        key_cmp = key_val;
    }
    else if (key_kind == _PyJIT_DICT_KEY_DYN_INT) {
        if (_pyjit_sink_guard_inline_int_hash(s, key_val, &hash) < 0) {
            return -1;
        }
        key_cmp = key_val;
    }
    else {
        Py_UNREACHABLE();
    }

    _PyJitRef dk_kind = _pyjit_sink_load_field(
        s, keys, _PyJIT_FIELD_DictKeys_kind, _PyJIT_REP_I64, -1);
    if (_pyjit_sink_guard_eq(
            s, dk_kind,
            s->emit_const(s->ctx, _PyJIT_REP_I64,
                          (int64_t)(is_general ? DICT_KEYS_GENERAL
                                               : DICT_KEYS_UNICODE))) < 0) {
        return -1;
    }
    /* Guard 3 <= dk_log2_size <= 15 (covers both 1-byte and 2-byte index
     * tables, and guarantees dk_entries[0..] has >=5 allocated readable slots
     * right after dk_indices so speculative slot-0 loads on DKIX_EMPTY are
     * always in-bounds). */
    _PyJitRef log2 = _pyjit_sink_load_field(
        s, keys, _PyJIT_FIELD_DictKeys_log2_size, _PyJIT_REP_I64, -1);
    _PyJitRef log2_adj = _pyjit_sink_sub(
        s, log2, s->emit_const(s->ctx, _PyJIT_REP_I64, 3));
    if (_pyjit_sink_guard_ltu(
            s, log2_adj, s->emit_const(s->ctx, _PyJIT_REP_I64, 13)) < 0) {
        return -1;
    }
    _PyJitRef c_one = s->emit_const(s->ctx, _PyJIT_REP_I64, 1);
    _PyJitRef size = _pyjit_sink_shl_v(s, c_one, log2);
    _PyJitRef mask = _pyjit_sink_sub(s, size, c_one);
    _PyJitRef slot = _pyjit_sink_and(s, _PyJIT_REP_I64, mask, hash);
    /* Straight-line single-block u8/u16 index load for dict.get (used by both
     * Method JIT and single-block Trace JIT).  Multi-block JIT-M probes use
     * _PyJitIntrinsic_EmitDictLoadIndexWidth() behind a 1-branch log2 < 8 check. */
    _PyJitRef wide = _pyjit_sink_shr_v(s, _PyJIT_REP_I64, log2,
                                       s->emit_const(s->ctx, _PyJIT_REP_I64, 3));
    _PyJitRef ix_off = _pyjit_sink_shl_v(s, slot, wide);
    _PyJitRef is_last = _pyjit_sink_eq(s, slot, mask);
    _PyJitRef back = _pyjit_sink_ltu(s, wide, is_last);
    _PyJitRef safe_off = _pyjit_sink_sub(s, ix_off, back);
    _PyJitRef ix_shift = _pyjit_sink_shl(s, back, 3);
    _PyJitRef idx_bytes = _pyjit_sink_shl_v(s, size, wide);
    _PyJitRef ix_ptr = _pyjit_sink_addr_at(s, keys, safe_off);
    _PyJitRef shift_mask = _pyjit_sink_shl(s, wide, 3);
    _PyJitRef ix_mask = _pyjit_sink_sub(
        s,
        _pyjit_sink_shl_v(s, s->emit_const(s->ctx, _PyJIT_REP_I64, 0x100),
                          shift_mask),
        c_one);
    _PyJitRef limit = _pyjit_sink_shl_v(
        s, s->emit_const(s->ctx, _PyJIT_REP_I64, 128), shift_mask);
    _PyJitRef raw16 = _pyjit_sink_load_u16(
        s, ix_ptr, (int64_t)offsetof(PyDictKeysObject, dk_indices));
    _PyJitRef ix = _pyjit_sink_and(
        s, _PyJIT_REP_I64,
        _pyjit_sink_shr_v(s, _PyJIT_REP_I64, raw16, ix_shift), ix_mask);

    /* Handle BOTH probe-0 hit (ix < limit) AND probe-0 DKIX_EMPTY miss
     * (ix == ix_mask: 0xff for u8, 0xffff for u16) without guard exits;
     * exit only on DKIX_DUMMY (-2). */
    _PyJitRef is_empty = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, ix, ix_mask);
    _PyJitRef is_hit_ix = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_LtU, _PyJIT_REP_BOOL, ix, limit);
    _PyJitRef ix_ok = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, is_empty, is_hit_ix);
    if (s->emit_guard(s->ctx, ix_ok) < 0) {
        return -1;
    }
    /* When is_empty==1, clamp safe_ix to 0 (always allocated in-bounds). */
    _PyJitRef not_empty_mask = _pyjit_sink_sub(s, is_empty, c_one);
    _PyJitRef safe_ix = _pyjit_sink_and(s, _PyJIT_REP_I64, ix, not_empty_mask);
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep = _PyJitIntrinsic_EmitDictEntryAddr(
        s, keys, idx_bytes, safe_ix, is_general, &key_disp, &val_disp);
    _PyJitRef me_key = _pyjit_sink_load64(
        s, ep, key_disp, is_general ? _PyJIT_REP_WORD : _PyJIT_REP_PTR);
    _PyJitRef me_val = _pyjit_sink_load64(s, ep, val_disp, _PyJIT_REP_WORD);
    _PyJitRef key_ok = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, me_key, key_cmp);
    _PyJitRef val_ok = _pyjit_sink_ne(
        s, me_val, s->emit_const(s->ctx, _PyJIT_REP_WORD, 0));
    _PyJitRef hit_ok = _pyjit_sink_and(s, _PyJIT_REP_BOOL, key_ok, val_ok);
    _PyJitRef lookup_ok = _pyjit_sink_or(s, _PyJIT_REP_BOOL, is_empty, hit_ok);
    if (s->emit_guard(s->ctx, lookup_ok) < 0) {
        return -1;
    }
    /* Branchless select: empty_mask = 0 - is_empty (-1 on empty, 0 on hit);
     * selected = me_val ^ ((me_val ^ default_val) & empty_mask).
     * Keep all operands in _PyJIT_REP_WORD so commutative canonicalization
     * preserves _PyJitIR_DeclaredRep() == _PyJIT_REP_WORD.
     * Ownership invariant: Trace JIT's trace_sink_emit_op tags arith_Xor as
     * _PyJIT_OWN_BORROWED with me_val's keeper (ep); this is sound ONLY
     * because s->emit_dup() runs immediately below with no intervening
     * side effects or snapshots, and trace/passes/rc.c:borrow_holds() stops
     * propagation at arith_Xor. */
    _PyJitRef empty_mask = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Sub, _PyJIT_REP_WORD,
        s->emit_const(s->ctx, _PyJIT_REP_WORD, 0), is_empty);
    _PyJitRef diff = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Xor, _PyJIT_REP_WORD, me_val, default_val);
    _PyJitRef masked_diff = _pyjit_sink_and(
        s, _PyJIT_REP_WORD, diff, empty_mask);
    _PyJitRef selected = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Xor, _PyJIT_REP_WORD, me_val, masked_diff);
    *out_res = s->emit_dup(s->ctx, selected);
    return 0;
}

_PyJitRef
_PyJitIntrinsic_EmitDictLoadIndexWidth(const _PyJitEmitSink *s, _PyJitRef keys,
                                       _PyJitRef size, _PyJitRef slot,
                                       int is_u16, _PyJitRef *out_idx_bytes,
                                       int64_t *out_empty_val,
                                       int64_t *out_limit)
{
    int64_t idx_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices);
    if (!is_u16) {
        _PyJitRef ix_ptr = _pyjit_sink_addr_at(s, keys, slot);
        if (out_idx_bytes != NULL) {
            *out_idx_bytes = size;
        }
        if (out_empty_val != NULL) {
            *out_empty_val = 0xFF;
        }
        if (out_limit != NULL) {
            *out_limit = 128;
        }
        return _pyjit_sink_load_u8(s, ix_ptr, idx_disp);
    }
    _PyJitRef ix_ptr = _pyjit_sink_addr_at(s, keys, _pyjit_sink_shl(s, slot, 1));
    if (out_idx_bytes != NULL) {
        *out_idx_bytes = _pyjit_sink_shl(s, size, 1);
    }
    if (out_empty_val != NULL) {
        *out_empty_val = 0xFFFF;
    }
    if (out_limit != NULL) {
        *out_limit = 32768;
    }
    return _pyjit_sink_load_u16(s, ix_ptr, idx_disp);
}

_PyJitRef
_PyJitIntrinsic_EmitDictReserveEmptyWidth(const _PyJitEmitSink *s,
                                          int is_general, int is_u16,
                                          _PyJitRef keys, _PyJitRef size,
                                          _PyJitRef slot)
{
    static_assert(sizeof(PyDictUnicodeEntry) == 16,
                  "dict empty insert assumes 16-byte PyDictUnicodeEntry");
    static_assert(sizeof(PyDictKeyEntry) == 24,
                  "dict empty insert assumes 24-byte PyDictKeyEntry");
    _PyJitRef usable = _pyjit_sink_load_field(
        s, keys, _PyJIT_FIELD_DictKeys_usable, _PyJIT_REP_I64, -1);
    _PyJitRef zero = s->emit_const(s->ctx, _PyJIT_REP_I64, 0);
    if (_pyjit_sink_cmp_guard(s, _PyJIT_OP_arith_Lt, zero, usable) < 0) {
        return _PyJIT_NO_REF;
    }

    /* Commit begins: no guards past here. Write dk_indices[slot] = n via a
     * direct 1-byte (u8) or 2-byte (u16) store and return entry base `ep`. */
    _PyJitRef n = _pyjit_sink_load_field(
        s, keys, _PyJIT_FIELD_DictKeys_nentries, _PyJIT_REP_I64, -1);
    int64_t idx_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices);
    if (!is_u16) {
        _PyJitRef ix_ptr = _pyjit_sink_addr_at(s, keys, slot);
        _pyjit_sink_store8(s, ix_ptr, idx_disp, n);
    }
    else {
        _PyJitRef ix_ptr = _pyjit_sink_addr_at(s, keys, _pyjit_sink_shl(s, slot, 1));
        _pyjit_sink_store16(s, ix_ptr, idx_disp, n);
    }
    _PyJitRef idx_bytes = is_u16 ? _pyjit_sink_shl(s, size, 1) : size;
    return _PyJitIntrinsic_EmitDictEntryAddr(
        s, keys, idx_bytes, n, is_general, NULL, NULL);
}

void
_PyJitIntrinsic_EmitDictCommitEmpty(const _PyJitEmitSink *s,
                                    int is_general, int take_kv,
                                    _PyJitRef do_, _PyJitRef keys,
                                    _PyJitRef ep, _PyJitRef hash,
                                    _PyJitRef key_val, _PyJitRef val_val)
{
    int64_t key_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices) +
        (int64_t)(is_general ? offsetof(PyDictKeyEntry, me_key)
                             : offsetof(PyDictUnicodeEntry, me_key));
    int64_t val_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices) +
        (int64_t)(is_general ? offsetof(PyDictKeyEntry, me_value)
                             : offsetof(PyDictUnicodeEntry, me_value));
    _PyJitRef zero = s->emit_const(s->ctx, _PyJIT_REP_I64, 0);
    _PyJitRef one = s->emit_const(s->ctx, _PyJIT_REP_I64, 1);

    _pyjit_sink_store_field(s, keys, _PyJIT_FIELD_DictKeys_version, zero);
    if (!is_general) {
        /* PyDictUnicodeEntry.me_key is a raw PyObject* (must strip any
         * immortal PyValue tag bit via val.AsObject). */
        _PyJitRef dk = take_kv ? key_val : s->emit_dup(s->ctx, key_val);
        _PyJitRef ko = _pyjit_sink_unary(
            s, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, dk);
        _pyjit_sink_store64(s, ep, key_disp, ko);
    }
    else {
        int64_t hash_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices) +
                            (int64_t)offsetof(PyDictKeyEntry, me_hash);
        _pyjit_sink_store64(s, ep, hash_disp, hash);
        _pyjit_sink_store64(s, ep, key_disp, key_val);
    }
    _PyJitRef dv = take_kv ? val_val : s->emit_dup(s->ctx, val_val);
    s->emit_store_owned(s->ctx, ep, val_disp, dv);

    _PyJitRef usable = _pyjit_sink_load_field(
        s, keys, _PyJIT_FIELD_DictKeys_usable, _PyJIT_REP_I64, -1);
    _PyJitRef n = _pyjit_sink_load_field(
        s, keys, _PyJIT_FIELD_DictKeys_nentries, _PyJIT_REP_I64, -1);
    _PyJitRef used = _pyjit_sink_load_field(
        s, do_, _PyJIT_FIELD_Dict_used, _PyJIT_REP_I64, -1);
    _pyjit_sink_store_field(s, keys, _PyJIT_FIELD_DictKeys_usable,
                            _pyjit_sink_sub(s, usable, one));
    _pyjit_sink_store_field(s, keys, _PyJIT_FIELD_DictKeys_nentries,
                            _pyjit_sink_add(s, n, one));
    _pyjit_sink_store_field(s, do_, _PyJIT_FIELD_Dict_used,
                            _pyjit_sink_add(s, used, one));
}

_PyJitRef
_PyJitIntrinsic_EmitSetEntryPtr(const _PyJitEmitSink *s, _PyJitRef table,
                                _PyJitRef slot)
{
    static_assert(sizeof(setentry) == 16,
                  "set entry addressing assumes 16-byte setentry");
    _PyJitRef off = _pyjit_sink_shl(s, slot, 4);
    return _pyjit_sink_addr_at(s, table, off);
}

int
_PyJitIntrinsic_EmitSetAddCommitEmpty(const _PyJitEmitSink *s, int take_key,
                                      int is_int51, _PyJitRef so,
                                      _PyJitRef mask, _PyJitRef ep,
                                      _PyJitRef hash, _PyJitRef key_val)
{
    static_assert(sizeof(setentry) == 16 && offsetof(setentry, key) == 0,
                  "set empty insert assumes 16-byte setentry with key at 0");
    _PyJitRef fill = _pyjit_sink_load_field(
        s, so, _PyJIT_FIELD_Set_fill, _PyJIT_REP_I64, -1);
    _PyJitRef one = s->emit_const(s->ctx, _PyJIT_REP_I64, 1);
    _PyJitRef fill1 = _pyjit_sink_add(s, fill, one);
    _PyJitRef lhs = _pyjit_sink_mul(
        s, fill1, s->emit_const(s->ctx, _PyJIT_REP_I64, 5));
    _PyJitRef rhs = _pyjit_sink_mul(
        s, mask, s->emit_const(s->ctx, _PyJIT_REP_I64, 3));
    if (_pyjit_sink_guard_ltu(s, lhs, rhs) < 0) {
        return -1;
    }

    /* Commit: no guards past here. Exact str and inline int51 keys cannot be
     * GC-tracked, so lazy set GC tracking stays untouched. */
    _PyJitRef used = _pyjit_sink_load_field(
        s, so, _PyJIT_FIELD_Set_used, _PyJIT_REP_I64, -1);
    _PyJitRef dk = (take_key || is_int51) ? key_val : s->emit_dup(s->ctx, key_val);
    _pyjit_sink_store_field(s, ep, _PyJIT_FIELD_SetEntry_hash, hash);
    s->emit_store_owned(s->ctx, ep, (int64_t)offsetof(setentry, key), dk);
    _pyjit_sink_store_field(s, so, _PyJIT_FIELD_Set_fill, fill1);
    _pyjit_sink_store_field(s, so, _PyJIT_FIELD_Set_used,
                            _pyjit_sink_add(s, used, one));
#if SIZEOF_VOID_P > 4 && !defined(Py_GIL_DISABLED)
    _PyJitRef flags = _pyjit_sink_load_field(
        s, so, _PyJIT_FIELD_Set_flags, _PyJIT_REP_I64, -1);
    _PyJitRef cleared = _pyjit_sink_and(
        s, _PyJIT_REP_I64, flags,
        s->emit_const(s->ctx, _PyJIT_REP_I64,
                      (int64_t)(uint16_t)~_Py_SET_ASCII_STATE_MASK));
    _pyjit_sink_store_field(s, so, _PyJIT_FIELD_Set_flags, cleared);
#endif
    return 0;
}

#ifdef _Py_COMPACT_ASCII_OBJECT
static inline int
_pyjit_sink_guard_compact_ascii(const _PyJitEmitSink *s, _PyJitRef str_obj)
{
    _PyJitRef flags = _pyjit_sink_load_field(
        s, str_obj, _PyJIT_FIELD_Unicode_flags, _PyJIT_REP_I64, -1);
    _PyJitRef want = s->emit_const(
        s->ctx, _PyJIT_REP_I64, (int64_t)_PyUnicode_STATE_COMPACT_ASCII_MASK);
    _PyJitRef masked = _pyjit_sink_and(s, _PyJIT_REP_I64, flags, want);
    return _pyjit_sink_guard_eq(s, masked, want);
}

_PyJitRef
_PyJitIntrinsic_EmitAsciiBytesEq(const _PyJitEmitSink *s, _PyJitRef base,
                                 int64_t disp, const uint8_t *data,
                                 Py_ssize_t len)
{
    if (len == 1) {
        return _pyjit_sink_eq(s, _pyjit_sink_load_u8(s, base, disp),
                              s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)data[0]));
    }
    if (len == 2) {
        uint16_t w;
        memcpy(&w, data, 2);
        return _pyjit_sink_eq(s, _pyjit_sink_load_u16(s, base, disp),
                              s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)w));
    }
    if (len == 3) {
        uint16_t w;
        memcpy(&w, data, 2);
        _PyJitRef c0 = _pyjit_sink_eq(
            s, _pyjit_sink_load_u16(s, base, disp),
            s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)w));
        _PyJitRef c1 = _pyjit_sink_eq(
            s, _pyjit_sink_load_u8(s, base, disp + 2),
            s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)data[2]));
        return _pyjit_sink_and(s, _PyJIT_REP_BOOL, c0, c1);
    }
    if (len == 4) {
        uint32_t w;
        memcpy(&w, data, 4);
        return _pyjit_sink_eq(s, _pyjit_sink_load_u32(s, base, disp),
                              s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)w));
    }
    if (len < 8) {
        uint32_t w0, w1;
        memcpy(&w0, data, 4);
        memcpy(&w1, data + len - 4, 4);
        _PyJitRef c0 = _pyjit_sink_eq(
            s, _pyjit_sink_load_u32(s, base, disp),
            s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)w0));
        _PyJitRef c1 = _pyjit_sink_eq(
            s, _pyjit_sink_load_u32(s, base, disp + (int64_t)(len - 4)),
            s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)w1));
        return _pyjit_sink_and(s, _PyJIT_REP_BOOL, c0, c1);
    }
    if (len == 8) {
        int64_t w;
        memcpy(&w, data, 8);
        return _pyjit_sink_eq(s, _pyjit_sink_load64(s, base, disp, _PyJIT_REP_I64),
                              s->emit_const(s->ctx, _PyJIT_REP_I64, w));
    }
    int64_t w0, w1;
    memcpy(&w0, data, 8);
    memcpy(&w1, data + len - 8, 8);
    _PyJitRef c0 = _pyjit_sink_eq(
        s, _pyjit_sink_load64(s, base, disp, _PyJIT_REP_I64),
        s->emit_const(s->ctx, _PyJIT_REP_I64, w0));
    _PyJitRef c1 = _pyjit_sink_eq(
        s, _pyjit_sink_load64(s, base, disp + (int64_t)(len - 8), _PyJIT_REP_I64),
        s->emit_const(s->ctx, _PyJIT_REP_I64, w1));
    return _pyjit_sink_and(s, _PyJIT_REP_BOOL, c0, c1);
}

/* Shared inline str.startswith(prefix) / str.endswith(suffix) fast path
 * for 1-arg exact compact-ASCII strings (constant patterns 0..16 bytes, or
 * dynamic 1-byte compact-ASCII patterns). */
int
_PyJitIntrinsic_EmitStrAffix(const _PyJitEmitSink *s,
                             const _PyJitEmitSink *short_s, int is_suffix,
                             _PyJitRef self_val, _PyJitRef pat_val,
                             const uint8_t *const_pat, Py_ssize_t const_pat_len,
                             _PyJitRef *out_res)
{
    static_assert(sizeof(PyASCIIObject) == 32,
                  "inline str affix assumes 32-byte PyASCIIObject");
    _PyJitRef so = _PyJIT_NO_REF;
    if (_pyjit_sink_guard_exact_type(s, self_val, &PyUnicode_Type, &so) < 0) {
        return -1;
    }
    if (const_pat != NULL && const_pat_len == 0) {
        *out_res = s->emit_const(s->ctx, _PyJIT_REP_WORD,
                                 (int64_t)_PyValue_Word(PyValue_True));
        return 0;
    }
    if (_pyjit_sink_guard_compact_ascii(s, so) < 0) {
        return -1;
    }
    _PyJitRef slen = _pyjit_sink_load_field(
        s, so, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_SIZE, -1);
    _PyJitRef match;
    if (const_pat != NULL) {
        if (const_pat_len == 1) {
            /* Branchless 1-byte compare: safe even for "" (NUL at +32,
             * initialized PyASCIIObject header at +31). */
            _PyJitRef base = is_suffix ? _pyjit_sink_addr_at(s, so, slen) : so;
            int64_t disp = is_suffix ? (int64_t)sizeof(PyASCIIObject) - 1
                                     : (int64_t)sizeof(PyASCIIObject);
            _PyJitRef ch = _pyjit_sink_load_u8(s, base, disp);
            _PyJitRef nonempty = _pyjit_sink_ne(
                s, slen, s->emit_const(s->ctx, _PyJIT_REP_I64, 0));
            _PyJitRef eq = _pyjit_sink_eq(
                s, ch, s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)const_pat[0]));
            match = _pyjit_sink_and(s, _PyJIT_REP_BOOL, nonempty, eq);
        }
        else {
            const _PyJitEmitSink *len_s = (short_s != NULL) ? short_s : s;
            if (_pyjit_sink_guard_le(
                    len_s,
                    s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)const_pat_len),
                    slen) < 0) {
                return -1;
            }
            _PyJitRef base = is_suffix ? _pyjit_sink_addr_at(s, so, slen) : so;
            int64_t disp = is_suffix
                ? (int64_t)sizeof(PyASCIIObject) - (int64_t)const_pat_len
                : (int64_t)sizeof(PyASCIIObject);
            match = _PyJitIntrinsic_EmitAsciiBytesEq(s, base, disp,
                                                     const_pat, const_pat_len);
        }
    }
    else {
        _PyJitRef po = _PyJIT_NO_REF;
        if (_pyjit_sink_guard_exact_type(s, pat_val, &PyUnicode_Type, &po) < 0 ||
            _pyjit_sink_guard_compact_ascii(s, po) < 0) {
            return -1;
        }
        _PyJitRef plen = _pyjit_sink_load_field(
            s, po, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_SIZE, -1);
        if (_pyjit_sink_guard_eq(s, plen,
                                 s->emit_const(s->ctx, _PyJIT_REP_I64, 1)) < 0) {
            return -1;
        }
        _PyJitRef base = is_suffix ? _pyjit_sink_addr_at(s, so, slen) : so;
        int64_t disp = is_suffix ? (int64_t)sizeof(PyASCIIObject) - 1
                                 : (int64_t)sizeof(PyASCIIObject);
        _PyJitRef sc = _pyjit_sink_load_u8(s, base, disp);
        _PyJitRef pc = _pyjit_sink_load_u8(s, po, (int64_t)sizeof(PyASCIIObject));
        _PyJitRef nonempty = _pyjit_sink_ne(
            s, slen, s->emit_const(s->ctx, _PyJIT_REP_I64, 0));
        _PyJitRef eq = _pyjit_sink_eq(s, sc, pc);
        match = _pyjit_sink_and(s, _PyJIT_REP_BOOL, nonempty, eq);
    }
    *out_res = _pyjit_sink_binop(
        s, _PyJIT_OP_val_TruthObject, _PyJIT_REP_WORD, match,
        s->emit_const(s->ctx, _PyJIT_REP_BOOL, 0));
    return 0;
}

#if SIZEOF_VOID_P > 4 && !defined(Py_GIL_DISABLED)
/* Shared 1-char ASCII set bitmap bit probes (Objects/setobject.c):
 *   MASK128: 128-bit bitmap in so->smalltable[0..1] (2 uint64_t words)
 *   MASK64:  64-bit bitmap in so->finger (caller guards ch < 64)
 *   const128: branchless 128-bit probe against constant (m0, m1) */
static inline _PyJitRef
_pyjit_sink_test_bit_in_mask(const _PyJitEmitSink *s, _PyJitRef bit_idx,
                             _PyJitRef mask_word)
{
    _PyJitRef shifted = _pyjit_sink_shr_v(s, _PyJIT_REP_I64, mask_word, bit_idx);
    _PyJitRef lsb = _pyjit_sink_and(
        s, _PyJIT_REP_I64, shifted, s->emit_const(s->ctx, _PyJIT_REP_I64, 1));
    return _pyjit_sink_ne(s, lsb, s->emit_const(s->ctx, _PyJIT_REP_I64, 0));
}

_PyJitRef
_PyJitIntrinsic_EmitSetAsciiMask128Bit(const _PyJitEmitSink *s, _PyJitRef so,
                                       _PyJitRef ch)
{
    _PyJitRef widx = _pyjit_sink_shr_v(
        s, _PyJIT_REP_I64, ch, s->emit_const(s->ctx, _PyJIT_REP_I64, 6));
    _PyJitRef woff = _pyjit_sink_shl(s, widx, 3);
    _PyJitRef wptr = _pyjit_sink_addr_at(s, so, woff);
    _PyJitRef word = _pyjit_sink_load64(
        s, wptr, (int64_t)offsetof(PySetObject, smalltable), _PyJIT_REP_I64);
    _PyJitRef bit = _pyjit_sink_and(
        s, _PyJIT_REP_I64, ch, s->emit_const(s->ctx, _PyJIT_REP_I64, 63));
    return _pyjit_sink_test_bit_in_mask(s, bit, word);
}

_PyJitRef
_PyJitIntrinsic_EmitSetAsciiMask64Bit(const _PyJitEmitSink *s, _PyJitRef so,
                                      _PyJitRef ch)
{
    _PyJitRef finger = _pyjit_sink_load_field(
        s, so, _PyJIT_FIELD_Set_finger, _PyJIT_REP_I64, -1);
    return _pyjit_sink_test_bit_in_mask(s, ch, finger);
}

_PyJitRef
_PyJitIntrinsic_EmitSetAsciiConst128Bit(const _PyJitEmitSink *s, uint64_t m0,
                                        uint64_t m1, _PyJitRef ch)
{
    _PyJitRef hi = _pyjit_sink_shr_v(
        s, _PyJIT_REP_I64, ch, s->emit_const(s->ctx, _PyJIT_REP_I64, 6));
    _PyJitRef w0 = s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)m0);
    _PyJitRef bword;
    if (m1 == 0) {
        _PyJitRef sel = _pyjit_sink_sub(
            s, hi, s->emit_const(s->ctx, _PyJIT_REP_I64, 1));
        bword = _pyjit_sink_and(s, _PyJIT_REP_I64, w0, sel);
    }
    else {
        _PyJitRef sel = _pyjit_sink_sub(
            s, s->emit_const(s->ctx, _PyJIT_REP_I64, 0), hi);
        _PyJitRef diff = s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)(m0 ^ m1));
        _PyJitRef masked_diff = _pyjit_sink_and(s, _PyJIT_REP_I64, diff, sel);
        bword = _pyjit_sink_binop(s, _PyJIT_OP_arith_Xor, _PyJIT_REP_I64,
                                  w0, masked_diff);
    }
    _PyJitRef bit = _pyjit_sink_and(
        s, _PyJIT_REP_I64, ch, s->emit_const(s->ctx, _PyJIT_REP_I64, 63));
    return _pyjit_sink_test_bit_in_mask(s, bit, bword);
}

int
_PyJitIntrinsic_GuardSetAsciiMask128(const _PyJitEmitSink *s, _PyJitRef so)
{
    _PyJitRef sflags = _pyjit_sink_load_field(
        s, so, _PyJIT_FIELD_Set_flags, _PyJIT_REP_I64, -1);
    _PyJitRef state = _pyjit_sink_and(
        s, _PyJIT_REP_I64, sflags,
        s->emit_const(s->ctx, _PyJIT_REP_I64,
                      (int64_t)_Py_SET_ASCII_STATE_MASK));
    return _pyjit_sink_guard_eq(
        s, state,
        s->emit_const(s->ctx, _PyJIT_REP_I64,
                      (int64_t)_Py_SET_ASCII_STATE_MASK128));
}

int
_PyJitIntrinsic_EmitSetAsciiCharProbe128(
    const _PyJitEmitSink *s, _PyJitRef so, _PyJitRef ko,
    int have_const_mask, uint64_t const_m0, uint64_t const_m1,
    int guard_exact_str, int guard_ascii_char, _PyJitRef *out_hit)
{
    if (guard_exact_str) {
        _PyJitRef ktp = _pyjit_sink_load_field(
            s, ko, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        if (_pyjit_sink_guard_eq(
                s, ktp,
                s->emit_const(s->ctx, _PyJIT_REP_PTR,
                              (int64_t)(uintptr_t)&PyUnicode_Type)) < 0) {
            return -1;
        }
    }
    if (guard_ascii_char) {
        _PyJitRef klen = _pyjit_sink_load_field(
            s, ko, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_SIZE, -1);
        if (_pyjit_sink_guard_eq(s, klen,
                                 s->emit_const(s->ctx, _PyJIT_REP_I64, 1)) < 0 ||
            _pyjit_sink_guard_compact_ascii(s, ko) < 0) {
            return -1;
        }
    }
    _PyJitRef ch = _pyjit_sink_load_u8(s, ko, (int64_t)sizeof(PyASCIIObject));
    *out_hit = have_const_mask
        ? _PyJitIntrinsic_EmitSetAsciiConst128Bit(s, const_m0, const_m1, ch)
        : _PyJitIntrinsic_EmitSetAsciiMask128Bit(s, so, ch);
    return 0;
}
#endif  /* SIZEOF_VOID_P > 4 && !defined(Py_GIL_DISABLED) */
#endif  /* _Py_COMPACT_ASCII_OBJECT */

static inline _PyJitRef
_pyjit_sink_isinstance_nonobj_type_hit(const _PyJitEmitSink *s,
                                       _PyJitRef is_int, _PyJitRef is_flt,
                                       _PyJitRef co)
{
    _PyJitRef eq_obj = _pyjit_sink_eq(
        s, co, s->emit_const(s->ctx, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyBaseObject_Type));
    _PyJitRef eq_int = _pyjit_sink_and(
        s, _PyJIT_REP_BOOL, is_int,
        _pyjit_sink_eq(s, co,
                       s->emit_const(s->ctx, _PyJIT_REP_PTR,
                                     (int64_t)(uintptr_t)&PyLong_Type)));
    _PyJitRef eq_flt = _pyjit_sink_and(
        s, _PyJIT_REP_BOOL, is_flt,
        _pyjit_sink_eq(s, co,
                       s->emit_const(s->ctx, _PyJIT_REP_PTR,
                                     (int64_t)(uintptr_t)&PyFloat_Type)));
    return _pyjit_sink_or(
        s, _PyJIT_REP_BOOL, eq_obj,
        _pyjit_sink_or(s, _PyJIT_REP_BOOL, eq_int, eq_flt));
}

static inline int
_pyjit_sink_isinstance_guard_decided(const _PyJitEmitSink *s, _PyJitRef tp,
                                     _PyJitRef hit)
{
    /* On mismatch (hit == 0), False is sound iff tp's complete MRO lies in
     * tp_primary_supers (tp_mro_in_primary != 0) AND tp keeps object.__class__
     * (_tp_attr_flags & _Py_TPATTR_OBJECT_CLASS).  Otherwise exit to C. */
    _PyJitRef mro_pri = _pyjit_sink_load_field(
        s, tp, _PyJIT_FIELD_Type_mro_in_primary, _PyJIT_REP_I64, -1);
    _PyJitRef mro_ok = _pyjit_sink_ne(
        s, mro_pri, s->emit_const(s->ctx, _PyJIT_REP_I64, 0));
    _PyJitRef aflags = _pyjit_sink_load_field(
        s, tp, _PyJIT_FIELD_Type_attr_flags, _PyJIT_REP_I64, -1);
    _PyJitRef has_oc = _pyjit_sink_and(
        s, _PyJIT_REP_I64, aflags,
        s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)_Py_TPATTR_OBJECT_CLASS));
    _PyJitRef oc_ok = _pyjit_sink_ne(
        s, has_oc, s->emit_const(s->ctx, _PyJIT_REP_I64, 0));
    _PyJitRef false_safe = _pyjit_sink_and(s, _PyJIT_REP_BOOL, mro_ok, oc_ok);
    _PyJitRef decided = _pyjit_sink_or(s, _PyJIT_REP_BOOL, hit, false_safe);
    return s->emit_guard(s->ctx, decided);
}

static inline int
_pyjit_sink_isinstance_load_dm1(const _PyJitEmitSink *s, _PyJitRef co,
                                _PyJitRef *out_dm1)
{
    _PyJitRef depth = _pyjit_sink_load_field(
        s, co, _PyJIT_FIELD_Type_primary_depth, _PyJIT_REP_I64, -1);
    _PyJitRef dm1 = _pyjit_sink_sub(
        s, depth, s->emit_const(s->ctx, _PyJIT_REP_I64, 1));
    if (_pyjit_sink_guard_ltu(
            s, dm1,
            s->emit_const(s->ctx, _PyJIT_REP_I64,
                          (int64_t)_Py_PRIMARY_SUPERS_DEPTH)) < 0) {
        return -1;
    }
    *out_dm1 = dm1;
    return 0;
}

/* Shared straight-line isinstance(obj, cls) fast path for an exact
 * PyTypeObject (or constant 1..4-tuple of immortal immutable exact
 * PyTypeObjects) with 1 <= tp_primary_depth <= 8.
 *
 * When ntypes > 0, each expected_types[i] MUST be an immortal immutable exact
 * PyTypeObject with valid tp_primary_depth (1.._Py_PRIMARY_SUPERS_DEPTH);
 * cls_known != 0 means the caller already proved cls_val matches (or for
 * ntypes == 1 and cls_known == 0, cls_val is guarded against expected_types[0]).
 * When ntypes == 0, cls_val is guarded dynamically at runtime (sound for
 * mutable heap types across __bases__ mutation and GC); cls_known != 0 means
 * the caller already proved cls_val is an exact &PyType_Type object.
 *
 * Emits both True and False results branchlessly via val.TruthObject; exits
 * to the C fallback only on multiple-inheritance mismatch, depth > 8, custom
 * __class__ descriptor/proxy, uncached _tp_attr_flags, ABCs/custom metaclasses,
 * or non-matching x kind. */
int
_PyJitIntrinsic_EmitIsInstance(const _PyJitEmitSink *s, int x_kind,
                               _PyJitRef x_val, _PyJitRef cls_val,
                               const PyTypeObject *const *expected_types,
                               int ntypes, int cls_known,
                               _PyJitRef *out_res)
{
    assert(ntypes >= 0 && ntypes <= 4);
    if (x_kind == _PyJIT_ISINSTANCE_X_NONOBJ) {
        _PyJitRef is_int = _pyjit_sink_binop(
            s, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, x_val, x_val);
        _PyJitRef is_flt = _pyjit_sink_binop(
            s, _PyJIT_OP_val_BothInlineFloat, _PyJIT_REP_BOOL, x_val, x_val);
        _PyJitRef is_num = _pyjit_sink_or(s, _PyJIT_REP_BOOL, is_int, is_flt);
        if (s->emit_guard(s->ctx, is_num) < 0) {
            return -1;
        }
        if (ntypes > 0) {
            if (!cls_known) {
                assert(ntypes == 1);
                _PyJitRef is_cobj = _pyjit_sink_unary(
                    s, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, cls_val);
                if (s->emit_guard(s->ctx, is_cobj) < 0) {
                    return -1;
                }
                _PyJitRef co = _pyjit_sink_unary(
                    s, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, cls_val);
                if (_pyjit_sink_guard_eq(
                        s, co,
                        s->emit_const(s->ctx, _PyJIT_REP_PTR,
                                      (int64_t)(uintptr_t)expected_types[0])) < 0) {
                    return -1;
                }
            }
            int has_int = 0, has_float = 0;
            for (int i = 0; i < ntypes; i++) {
                if (expected_types[i] == &PyLong_Type ||
                    expected_types[i] == &PyBaseObject_Type) {
                    has_int = 1;
                }
                if (expected_types[i] == &PyFloat_Type ||
                    expected_types[i] == &PyBaseObject_Type) {
                    has_float = 1;
                }
            }
            if (has_int && has_float) {
                *out_res = s->emit_const(s->ctx, _PyJIT_REP_WORD,
                                         (int64_t)_PyValue_Word(PyValue_True));
                return 0;
            }
            if (!has_int && !has_float) {
                *out_res = s->emit_const(s->ctx, _PyJIT_REP_WORD,
                                         (int64_t)_PyValue_Word(PyValue_False));
                return 0;
            }
            _PyJitRef hit = has_int ? is_int : is_flt;
            *out_res = _pyjit_sink_binop(
                s, _PyJIT_OP_val_TruthObject, _PyJIT_REP_WORD,
                hit, s->emit_const(s->ctx, _PyJIT_REP_BOOL, 0));
            return 0;
        }
        _PyJitRef co = _PyJIT_NO_REF;
        if (cls_known) {
            co = _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject,
                                   _PyJIT_REP_PTR, cls_val);
        }
        else if (_pyjit_sink_guard_exact_type(s, cls_val, &PyType_Type, &co) < 0) {
            return -1;
        }
        _PyJitRef hit = _pyjit_sink_isinstance_nonobj_type_hit(
            s, is_int, is_flt, co);
        *out_res = _pyjit_sink_binop(
            s, _PyJIT_OP_val_TruthObject, _PyJIT_REP_WORD,
            hit, s->emit_const(s->ctx, _PyJIT_REP_BOOL, 0));
        return 0;
    }

    /* Heap-object x fast path */
    if (x_kind != _PyJIT_ISINSTANCE_X_KNOWN_OBJ) {
        _PyJitRef is_xobj = _pyjit_sink_unary(
            s, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, x_val);
        if (s->emit_guard(s->ctx, is_xobj) < 0) {
            return -1;
        }
    }
    _PyJitRef xo = _pyjit_sink_unary(
        s, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, x_val);
    _PyJitRef tp = _pyjit_sink_load_field(
        s, xo, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);

    _PyJitRef hit = _PyJIT_NO_REF;
    if (ntypes > 0) {
        if (!cls_known) {
            assert(ntypes == 1);
            _PyJitRef is_cobj = _pyjit_sink_unary(
                s, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, cls_val);
            if (s->emit_guard(s->ctx, is_cobj) < 0) {
                return -1;
            }
            _PyJitRef cls_o = _pyjit_sink_unary(
                s, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, cls_val);
            if (_pyjit_sink_guard_eq(
                    s, cls_o,
                    s->emit_const(s->ctx, _PyJIT_REP_PTR,
                                  (int64_t)(uintptr_t)expected_types[0])) < 0) {
                return -1;
            }
        }
        for (int i = 0; i < ntypes; i++) {
            int64_t dm1 = (int64_t)(expected_types[i]->tp_primary_depth - 1u);
            _PyJitRef sup = _pyjit_sink_load_field(
                s, tp, _PyJIT_FIELD_Type_primary_supers, _PyJIT_REP_SIZE, dm1);
            _PyJitRef eq = _pyjit_sink_eq(
                s, sup,
                s->emit_const(s->ctx, _PyJIT_REP_PTR,
                              (int64_t)(uintptr_t)expected_types[i]));
            hit = (hit == _PyJIT_NO_REF)
                ? eq
                : _pyjit_sink_or(s, _PyJIT_REP_BOOL, hit, eq);
        }
    }
    else {
        _PyJitRef co = _PyJIT_NO_REF;
        if (cls_known) {
            co = _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject,
                                   _PyJIT_REP_PTR, cls_val);
        }
        else if (_pyjit_sink_guard_exact_type(s, cls_val, &PyType_Type, &co) < 0) {
            return -1;
        }
        _PyJitRef dm1 = _PyJIT_NO_REF;
        if (_pyjit_sink_isinstance_load_dm1(s, co, &dm1) < 0) {
            return -1;
        }
        _PyJitRef sup = _pyjit_sink_load_field_idx(
            s, tp, _PyJIT_FIELD_Type_primary_supers, _PyJIT_REP_SIZE, dm1);
        hit = _pyjit_sink_eq(s, sup, co);
    }

    if (_pyjit_sink_isinstance_guard_decided(s, tp, hit) < 0) {
        return -1;
    }
    *out_res = _pyjit_sink_binop(
        s, _PyJIT_OP_val_TruthObject, _PyJIT_REP_WORD,
        hit, s->emit_const(s->ctx, _PyJIT_REP_BOOL, 0));
    return 0;
}

/* Shared straight-line isinstance(obj, (t0, t1)) fast path for a runtime
 * 2-tuple of exact PyTypeObjects with 1 <= tp_primary_depth <= 8.  Guards both
 * elements before deciding so non-types, ABCs, or custom metaclasses cleanly
 * exit to the C fallback (preserving left-to-right short-circuiting and
 * TypeError semantics). */
int
_PyJitIntrinsic_EmitIsInstanceTuple2(const _PyJitEmitSink *s, int x_kind,
                                     _PyJitRef x_val, _PyJitRef cls_val,
                                     _PyJitRef *out_res)
{
    if (x_kind == _PyJIT_ISINSTANCE_X_NONOBJ) {
        _PyJitRef is_int = _pyjit_sink_binop(
            s, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, x_val, x_val);
        _PyJitRef is_flt = _pyjit_sink_binop(
            s, _PyJIT_OP_val_BothInlineFloat, _PyJIT_REP_BOOL, x_val, x_val);
        _PyJitRef is_num = _pyjit_sink_or(s, _PyJIT_REP_BOOL, is_int, is_flt);
        if (s->emit_guard(s->ctx, is_num) < 0) {
            return -1;
        }
        _PyJitRef tup = _PyJIT_NO_REF;
        if (_pyjit_sink_guard_exact_type(s, cls_val, &PyTuple_Type, &tup) < 0) {
            return -1;
        }
        _PyJitRef sz = _pyjit_sink_load_field(
            s, tup, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
        if (_pyjit_sink_guard_eq(s, sz,
                                 s->emit_const(s->ctx, _PyJIT_REP_I64, 2)) < 0) {
            return -1;
        }
        _PyJitRef tv0 = _pyjit_sink_load_field(
            s, tup, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, 0);
        _PyJitRef tv1 = _pyjit_sink_load_field(
            s, tup, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, 1);
        _PyJitRef t0 = _PyJIT_NO_REF, t1 = _PyJIT_NO_REF;
        if (_pyjit_sink_guard_exact_type(s, tv0, &PyType_Type, &t0) < 0 ||
            _pyjit_sink_guard_exact_type(s, tv1, &PyType_Type, &t1) < 0) {
            return -1;
        }
        _PyJitRef m0 = _pyjit_sink_isinstance_nonobj_type_hit(s, is_int, is_flt, t0);
        _PyJitRef m1 = _pyjit_sink_isinstance_nonobj_type_hit(s, is_int, is_flt, t1);
        _PyJitRef hit = _pyjit_sink_or(s, _PyJIT_REP_BOOL, m0, m1);
        *out_res = _pyjit_sink_binop(
            s, _PyJIT_OP_val_TruthObject, _PyJIT_REP_WORD,
            hit, s->emit_const(s->ctx, _PyJIT_REP_BOOL, 0));
        return 0;
    }

    if (x_kind != _PyJIT_ISINSTANCE_X_KNOWN_OBJ) {
        _PyJitRef is_xobj = _pyjit_sink_unary(
            s, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, x_val);
        if (s->emit_guard(s->ctx, is_xobj) < 0) {
            return -1;
        }
    }
    _PyJitRef tup = _PyJIT_NO_REF;
    if (_pyjit_sink_guard_exact_type(s, cls_val, &PyTuple_Type, &tup) < 0) {
        return -1;
    }
    _PyJitRef sz = _pyjit_sink_load_field(
        s, tup, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    if (_pyjit_sink_guard_eq(s, sz,
                             s->emit_const(s->ctx, _PyJIT_REP_I64, 2)) < 0) {
        return -1;
    }
    _PyJitRef tv0 = _pyjit_sink_load_field(
        s, tup, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, 0);
    _PyJitRef tv1 = _pyjit_sink_load_field(
        s, tup, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, 1);
    _PyJitRef t0 = _PyJIT_NO_REF, t1 = _PyJIT_NO_REF;
    _PyJitRef d0m1 = _PyJIT_NO_REF, d1m1 = _PyJIT_NO_REF;
    if (_pyjit_sink_guard_exact_type(s, tv0, &PyType_Type, &t0) < 0 ||
        _pyjit_sink_isinstance_load_dm1(s, t0, &d0m1) < 0 ||
        _pyjit_sink_guard_exact_type(s, tv1, &PyType_Type, &t1) < 0 ||
        _pyjit_sink_isinstance_load_dm1(s, t1, &d1m1) < 0) {
        return -1;
    }

    _PyJitRef xo = _pyjit_sink_unary(
        s, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, x_val);
    _PyJitRef tp = _pyjit_sink_load_field(
        s, xo, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef sup0 = _pyjit_sink_load_field_idx(
        s, tp, _PyJIT_FIELD_Type_primary_supers, _PyJIT_REP_SIZE, d0m1);
    _PyJitRef sup1 = _pyjit_sink_load_field_idx(
        s, tp, _PyJIT_FIELD_Type_primary_supers, _PyJIT_REP_SIZE, d1m1);
    _PyJitRef hit = _pyjit_sink_or(
        s, _PyJIT_REP_BOOL,
        _pyjit_sink_eq(s, sup0, t0),
        _pyjit_sink_eq(s, sup1, t1));
    if (_pyjit_sink_isinstance_guard_decided(s, tp, hit) < 0) {
        return -1;
    }
    *out_res = _pyjit_sink_binop(
        s, _PyJIT_OP_val_TruthObject, _PyJIT_REP_WORD,
        hit, s->emit_const(s->ctx, _PyJIT_REP_BOOL, 0));
    return 0;
}

int
_PyJitIntrinsic_EmitPicLadder(
    const _PyJitCfgSink *s, _PyJitRef key0,
    const int64_t *keys, const int32_t *hit_bids, int nways,
    int hot_ways, int32_t miss_bid,
    _PyJitRef (*reload_key)(void *cb_ctx), void *cb_ctx)
{
    assert(s != NULL && s->new_block != NULL && s->set_block != NULL &&
           s->branch != NULL && s->jump != NULL);
    if (nways <= 0) {
        s->jump(s->ctx, miss_bid);
        return 0;
    }
    if (nways == 1) {
        _PyJitRef match = _pyjit_sink_eq(
            s, key0, s->emit_const(s->ctx, _PyJIT_REP_I64, keys[0]));
        s->branch(s->ctx, match, hit_bids[0], miss_bid);
        return 0;
    }
    assert(reload_key != NULL);

    int have_key_slot = 0;
    uint16_t key_slot = 0;
    _PyJitRef cur_key = key0;
    for (int i = 0; i < nways; i++) {
        int32_t next_bid = (i + 1 < nways)
            ? s->new_block(s->ctx, (i + 1) >= hot_ways)
            : miss_bid;
        if (next_bid < 0) {
            return -1;
        }
        _PyJitRef match = _pyjit_sink_eq(
            s, cur_key, s->emit_const(s->ctx, _PyJIT_REP_I64, keys[i]));
        s->branch(s->ctx, match, hit_bids[i], next_bid);
        if (i + 1 < nways) {
            s->set_block(s->ctx, next_bid);
            if (i == 0) {
                cur_key = reload_key(cb_ctx);
                if (nways > 2 &&
                    s->alloc_tpl != NULL && s->store_tpl != NULL &&
                    s->load_tpl != NULL &&
                    s->alloc_tpl(s->ctx, 1, &key_slot))
                {
                    have_key_slot = 1;
                    s->store_tpl(s->ctx, key_slot, cur_key);
                }
            }
            else if (have_key_slot) {
                cur_key = s->load_tpl(s->ctx, key_slot, _PyJIT_REP_I64);
            }
            else {
                cur_key = reload_key(cb_ctx);
            }
        }
    }
    return 0;
}
