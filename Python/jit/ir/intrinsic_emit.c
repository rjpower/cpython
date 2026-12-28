/*
 * Shared straight-line and CFG-capable IR emitters for builtin, attribute,
 * and container intrinsics implementing ir/api/jit_intrinsic_emit.h.
 *
 * Given an intrinsic matched by ir/intrinsics.c, each emitter validates
 * shape, layout, capacity, and watcher preconditions and guards before
 * emitting any observable mutation, using the caller's _PyJitEmitSink
 * callbacks (Method CFG sinks or Trace straight-line sinks).
 *
 * Sink adapters and tier-specific admission/fallback policy live in
 * method/ and trace/.
 */

#include "Python.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "pycore_collections.h"
#include "pycore_dict.h"
#include "pycore_gc.h"
#include "pycore_list.h"
#include "pycore_object.h"
#include "pycore_pyhash.h"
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
_pyjit_sink_shru_v(const _PyJitEmitSink *s, uint8_t rep, _PyJitRef a, _PyJitRef b)
{
    return _pyjit_sink_binop(s, _PyJIT_OP_arith_ShrU, rep, a, b);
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
                       _PyJitFieldId field, uint8_t rep, int64_t imm)
{
    assert(field.v < _PyJIT_FIELD_COUNT);
    uint16_t fid = field.v;
    _PyJitRef args[1] = {obj};
    uint16_t op = _PyJitOp_FieldLoadOp(fid);
    if (op == _PyJIT_OP_frame_LoadSlot && imm < 0) {
        return s->emit_op(s->ctx, _PyJIT_OP_frame_SlotAddr, _PyJIT_REP_PTR,
                          0, 0, args, 1);
    }
    return s->emit_op(s->ctx, op, rep, fid, imm, args, 1);
}

static inline _PyJitRef
_pyjit_sink_load_field_idx(const _PyJitEmitSink *s, _PyJitRef obj,
                           _PyJitFieldId field, uint8_t rep, _PyJitRef idx)
{
    assert(field.v < _PyJIT_FIELD_COUNT);
    uint16_t fid = field.v;
    _PyJitRef args[2] = {obj, idx};
    return s->emit_op(s->ctx, _PyJitOp_FieldLoadOp(fid), rep, fid, 0, args, 2);
}

static inline void
_pyjit_sink_store_field(const _PyJitEmitSink *s, _PyJitRef obj,
                        _PyJitFieldId field, _PyJitRef val)
{
    assert(field.v < _PyJIT_FIELD_COUNT);
    uint16_t fid = field.v;
    _PyJitRef args[2] = {obj, val};
    (void)s->emit_op(s->ctx, _PyJitOp_FieldStoreOp(fid), _PyJIT_REP_NONE,
                     fid, -1, args, 2);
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
_pyjit_sink_guard_to(const _PyJitEmitSink *s, _PyJitRef cond, int32_t fail_bid)
{
    if (s->emit_guard_to != NULL && fail_bid >= 0) {
        return s->emit_guard_to(s->ctx, cond, fail_bid);
    }
    return s->emit_guard(s->ctx, cond);
}

static inline int
_pyjit_sink_cmp_guard(const _PyJitEmitSink *s, uint16_t cmp_op,
                      _PyJitRef a, _PyJitRef b)
{
    _PyJitRef cond = _pyjit_sink_binop(s, cmp_op, _PyJIT_REP_BOOL, a, b);
    return s->emit_guard(s->ctx, cond);
}

static inline int
_pyjit_sink_cmp_guard_to(const _PyJitEmitSink *s, uint16_t cmp_op,
                         _PyJitRef a, _PyJitRef b, int32_t fail_bid)
{
    _PyJitRef cond = _pyjit_sink_binop(s, cmp_op, _PyJIT_REP_BOOL, a, b);
    return _pyjit_sink_guard_to(s, cond, fail_bid);
}

static inline _PyJitRef
_pyjit_sink_mix_hash(const _PyJitEmitSink *s, uint8_t rep, _PyJitRef hash)
{
    static_assert(_PyHASH_MIX_SHIFT1 == 17 && _PyHASH_MIX_SHIFT2 == 8,
                  "_pyjit_sink_mix_hash expects canonical _PyHash_MixIndex shifts");
    _PyJitRef s17 = _pyjit_sink_shru_v(
        s, rep, hash, s->emit_const(s->ctx, _PyJIT_REP_I64, _PyHASH_MIX_SHIFT1));
    _PyJitRef t = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Xor, rep, hash, s17);
    _PyJitRef s8 = _pyjit_sink_shru_v(
        s, rep, t, s->emit_const(s->ctx, _PyJIT_REP_I64, _PyHASH_MIX_SHIFT2));
    return _pyjit_sink_binop(s, _PyJIT_OP_arith_Xor, rep, t, s8);
}

_PyJitRef
_PyJitIntrinsic_EmitMixHash(const _PyJitEmitSink *s, uint8_t rep, _PyJitRef hash)
{
    return _pyjit_sink_mix_hash(s, rep, hash);
}

static inline _PyJitRef
_pyjit_sink_dict_bucket_hash(const _PyJitEmitSink *s, int is_general,
                             uint8_t rep, _PyJitRef hash, Py_hash_t const_hash)
{
    if (!is_general) {
        return hash;
    }
    if (const_hash != -1) {
        return s->emit_const(s->ctx, _PyJIT_REP_I64,
                             (int64_t)_PyHash_MixIndex(const_hash));
    }
    return _pyjit_sink_mix_hash(s, rep, hash);
}

static inline _PyJitRef
_pyjit_sink_pow2_mask_slot(const _PyJitEmitSink *s, _PyJitRef log2,
                           _PyJitRef hash, _PyJitRef *out_size)
{
    _PyJitRef c_one = s->emit_const(s->ctx, _PyJIT_REP_I64, 1);
    _PyJitRef size = _pyjit_sink_shl_v(s, c_one, log2);
    _PyJitRef mask = _pyjit_sink_sub(s, size, c_one);
    if (out_size != NULL) {
        *out_size = size;
    }
    return _pyjit_sink_and(s, _PyJIT_REP_I64, mask, hash);
}

static inline _PyJitRef
_pyjit_sink_dict_probe1_slot(const _PyJitEmitSink *s, _PyJitRef slot0,
                             _PyJitRef hash, _PyJitRef size)
{
    _PyJitRef perturb = _pyjit_sink_shr_v(
        s, _PyJIT_REP_I64, hash, s->emit_const(s->ctx, _PyJIT_REP_I64, 5));
    _PyJitRef s5 = _pyjit_sink_mul(
        s, slot0, s->emit_const(s->ctx, _PyJIT_REP_I64, 5));
    _PyJitRef s5p = _pyjit_sink_add(s, s5, perturb);
    _PyJitRef one = s->emit_const(s->ctx, _PyJIT_REP_I64, 1);
    _PyJitRef j1 = _pyjit_sink_add(s, s5p, one);
    _PyJitRef mask = _pyjit_sink_sub(s, size, one);
    return _pyjit_sink_and(s, _PyJIT_REP_I64, j1, mask);
}

/* ---- Canonical Present/Object/Uncounted Builders ---- */

int
_PyJitEmit_GuardObject(const _PyJitEmitSink *s, _PyJitRef word,
                       _PyJitRef *out_obj)
{
    _PyJitRef pres = _pyjit_sink_unary(s, _PyJIT_OP_val_Present,
                                       _PyJIT_REP_BOOL, word);
    if (s->emit_guard(s->ctx, pres) < 0) {
        return -1;
    }
    _PyJitRef is_obj = _pyjit_sink_unary(s, _PyJIT_OP_val_IsObject,
                                         _PyJIT_REP_BOOL, word);
    if (s->emit_guard(s->ctx, is_obj) < 0) {
        return -1;
    }
    if (out_obj != NULL) {
        *out_obj = _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject,
                                     _PyJIT_REP_PTR, word);
    }
    return 0;
}

_PyJitRef
_PyJitEmit_IsUncounted(const _PyJitEmitSink *s, _PyJitRef present_word)
{
    return _pyjit_sink_unary(s, _PyJIT_OP_val_IsUncounted,
                             _PyJIT_REP_BOOL, present_word);
}

_PyJitRef
_PyJitEmit_IsNullOrUncounted(const _PyJitEmitSink *s, _PyJitRef maybe_word)
{
    _PyJitRef pres = _pyjit_sink_unary(s, _PyJIT_OP_val_Present,
                                       _PyJIT_REP_BOOL, maybe_word);
    _PyJitRef is_null = _pyjit_sink_eq(
        s, pres, s->emit_const(s->ctx, _PyJIT_REP_BOOL, 0));
    /* Normalize PyValue_NULL (0) to 1 (Py_TAG_REFCNT, uncounted) while
     * leaving every non-null word unchanged, satisfying requires(Present). */
    _PyJitRef nonnull = _pyjit_sink_or(
        s, _PyJIT_REP_WORD, maybe_word, is_null);
    return _pyjit_sink_unary(s, _PyJIT_OP_val_IsUncounted,
                             _PyJIT_REP_BOOL, nonnull);
}

static inline int
_pyjit_sink_guard_exact_type(const _PyJitEmitSink *s, _PyJitRef val,
                             const PyTypeObject *type, _PyJitRef *out_obj)
{
    _PyJitRef obj = _PyJIT_NO_REF;
    if (_PyJitEmit_GuardObject(s, val, &obj) < 0) {
        return -1;
    }
    _PyJitRef tp = _pyjit_sink_load_field(s, obj, JIT_FIELD(Object_type),
                                          _PyJIT_REP_PTR, -1);
    if (_pyjit_sink_cmp_guard(
            s, _PyJIT_OP_arith_Eq, tp,
            s->emit_const(s->ctx, _PyJIT_REP_PTR, (int64_t)(uintptr_t)type)) < 0) {
        return -1;
    }
    *out_obj = obj;
    return 0;
}

static inline int
_pyjit_sink_guard_dict_subclass(const _PyJitEmitSink *s, _PyJitRef val,
                                _PyJitRef *out_obj)
{
    _PyJitRef obj = _PyJIT_NO_REF;
    if (_PyJitEmit_GuardObject(s, val, &obj) < 0) {
        return -1;
    }
    _PyJitRef tp = _pyjit_sink_load_field(s, obj, JIT_FIELD(Object_type),
                                          _PyJIT_REP_PTR, -1);
    _PyJitRef flags = _pyjit_sink_load_field(s, tp, JIT_FIELD(Type_flags),
                                             _PyJIT_REP_I64, -1);
    _PyJitRef is_dsub = _pyjit_sink_and(
        s, _PyJIT_REP_I64, flags,
        s->emit_const(s->ctx, _PyJIT_REP_I64,
                      (int64_t)Py_TPFLAGS_DICT_SUBCLASS));
    if (_pyjit_sink_guard_ne(
            s, is_dsub, s->emit_const(s->ctx, _PyJIT_REP_I64, 0)) < 0) {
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
    _PyJitRef dq = _PyJIT_NO_REF;
    if (_PyJitEmit_GuardObject(s, self_val, &dq) < 0) {
        return -1;
    }
    _PyJitRef tp = _pyjit_sink_load_field(s, dq, JIT_FIELD(Object_type),
                                          _PyJIT_REP_PTR, -1);
    _PyJitRef tp_ver = _pyjit_sink_load_field(
        s, tp, JIT_FIELD(Type_version), _PyJIT_REP_I64, -1);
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
            s, _PyJIT_OP_core_ColdCallIfFalse, _PyJIT_REP_BOOL,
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
        s, dq, JIT_FIELD(VarObject_size), _PyJIT_REP_I64, -1);
    _pyjit_sink_store_field(s, dq, JIT_FIELD(VarObject_size),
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
    _PyJitRef n = _pyjit_sink_load_field(s, lo, JIT_FIELD(List_size),
                                         _PyJIT_REP_SIZE, -1);
    _PyJitRef owned = s->emit_dup(s->ctx, item_val);
    (void)_pyjit_sink_ternary(s, _PyJIT_OP_obj_ListPlaceItem, _PyJIT_REP_NONE,
                              lo, n, owned);
    _PyJitRef next_n = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Add, _PyJIT_REP_SIZE, n,
        s->emit_const(s->ctx, _PyJIT_REP_I64, 1));
    _pyjit_sink_store_field(s, lo, JIT_FIELD(List_size), next_n);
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
    _PyJitRef n = _pyjit_sink_load_field(s, lo, JIT_FIELD(List_size),
                                         _PyJIT_REP_SIZE, -1);
    if (_pyjit_sink_cmp_guard(s, _PyJIT_OP_arith_Lt,
                              s->emit_const(s->ctx, _PyJIT_REP_I64, 0), n) < 0) {
        return -1;
    }
    _PyJitRef new_n = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Sub, _PyJIT_REP_SIZE, n,
        s->emit_const(s->ctx, _PyJIT_REP_I64, 1));
    _PyJitRef alloc = _pyjit_sink_load_field(s, lo, JIT_FIELD(List_allocated),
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
    _PyJitRef items = _pyjit_sink_load_field(s, lo, JIT_FIELD(List_items),
                                             _PyJIT_REP_PTR, -1);
    _PyJitRef elem_off = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Shl, _PyJIT_REP_SIZE, new_n,
        s->emit_const(s->ctx, _PyJIT_REP_I64, 3));
    _PyJitRef elem_ptr = _pyjit_sink_addr_at(s, items, elem_off);
    _PyJitRef removed = s->emit_load_owned(s->ctx, elem_ptr, 0);
    _pyjit_sink_store_field(s, lo, JIT_FIELD(List_size), new_n);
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
                               int allow_dict_subclass,
                               _PyJitRef dict_val, _PyJitRef key_val,
                               _PyJitRef default_val,
                               PyObject *const_ko, Py_hash_t const_hash,
                               _PyJitRef *out_res)
{
    static_assert(DKIX_EMPTY == -1,
                  "dict.get fast path assumes DKIX_EMPTY == -1");
    _PyJitRef do_ = _PyJIT_NO_REF;
    int grc = allow_dict_subclass
        ? _pyjit_sink_guard_dict_subclass(s, dict_val, &do_)
        : _pyjit_sink_guard_exact_type(s, dict_val, &PyDict_Type, &do_);
    if (grc < 0) {
        return -1;
    }
    _PyJitRef ma_values = _pyjit_sink_load_field(
        s, do_, JIT_FIELD(Dict_values), _PyJIT_REP_PTR, -1);
    if (_pyjit_sink_guard_eq(s, ma_values,
                             s->emit_const(s->ctx, _PyJIT_REP_PTR, 0)) < 0) {
        return -1;
    }
    _PyJitRef keys = _pyjit_sink_load_field(
        s, do_, JIT_FIELD(Dict_keys), _PyJIT_REP_PTR, -1);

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
                s, key_cmp, JIT_FIELD(Unicode_hash), _PyJIT_REP_SIZE, -1);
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
            s, ko, JIT_FIELD(Unicode_hash), _PyJIT_REP_SIZE, -1);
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
        s, keys, JIT_FIELD(DictKeys_kind), _PyJIT_REP_I64, -1);
    if (_pyjit_sink_guard_eq(
            s, dk_kind,
            s->emit_const(s->ctx, _PyJIT_REP_I64,
                          (int64_t)(is_general ? DICT_KEYS_GENERAL
                                               : DICT_KEYS_UNICODE))) < 0) {
        return -1;
    }
    /* Guard 3 <= dk_log2_size <= 31 (covers 1-byte, 2-byte, and 4-byte index
     * tables, and guarantees dk_entries[0..] has >=5 allocated readable slots
     * right after dk_indices so speculative slot-0 loads on DKIX_EMPTY are
     * always in-bounds). */
    _PyJitRef log2 = _pyjit_sink_load_field(
        s, keys, JIT_FIELD(DictKeys_log2_size), _PyJIT_REP_I64, -1);
    _PyJitRef log2_adj = _pyjit_sink_sub(
        s, log2, s->emit_const(s->ctx, _PyJIT_REP_I64, 3));
    if (_pyjit_sink_guard_ltu(
            s, log2_adj, s->emit_const(s->ctx, _PyJIT_REP_I64, 29)) < 0) {
        return -1;
    }
    _PyJitRef c_one = s->emit_const(s->ctx, _PyJIT_REP_I64, 1);
    _PyJitRef size = _pyjit_sink_shl_v(s, c_one, log2);
    _PyJitRef mask = _pyjit_sink_sub(s, size, c_one);
    _PyJitRef bhash = _pyjit_sink_dict_bucket_hash(
        s, is_general, _PyJIT_REP_I64, hash, const_hash);
    _PyJitRef slot = _pyjit_sink_and(s, _PyJIT_REP_I64, mask, bhash);
    /* Straight-line single-block u8/u16/u32 index load for dict.get (used by
     * both Method JIT and single-block Trace JIT).  Multi-block JIT-M probes
     * use _PyJitIntrinsic_EmitDictLoadIndexWidth() behind a log2 branch. */
    _PyJitRef ge8 = _pyjit_sink_ltu(
        s, s->emit_const(s->ctx, _PyJIT_REP_I64, 7), log2);
    _PyJitRef ge16 = _pyjit_sink_ltu(
        s, s->emit_const(s->ctx, _PyJIT_REP_I64, 15), log2);
    _PyJitRef width_log2 = _pyjit_sink_add(s, ge8, ge16);
    _PyJitRef ix_off = _pyjit_sink_shl_v(s, slot, width_log2);
    _PyJitRef idx_bytes = _pyjit_sink_shl_v(s, size, width_log2);
    _PyJitRef max_off = _pyjit_sink_sub(
        s, idx_bytes, s->emit_const(s->ctx, _PyJIT_REP_I64, 4));
    _PyJitRef over = _pyjit_sink_ltu(s, max_off, ix_off);
    _PyJitRef over_mask = _pyjit_sink_sub(
        s, s->emit_const(s->ctx, _PyJIT_REP_I64, 0), over);
    _PyJitRef back = _pyjit_sink_and(
        s, _PyJIT_REP_I64, _pyjit_sink_sub(s, ix_off, max_off), over_mask);
    _PyJitRef safe_off = _pyjit_sink_sub(s, ix_off, back);
    _PyJitRef ix_shift = _pyjit_sink_shl(s, back, 3);
    _PyJitRef ix_ptr = _pyjit_sink_addr_at(s, keys, safe_off);
    _PyJitRef ix_bits = _pyjit_sink_shl_v(
        s, s->emit_const(s->ctx, _PyJIT_REP_I64, 8), width_log2);
    _PyJitRef ix_mask = _pyjit_sink_sub(
        s, _pyjit_sink_shl_v(s, c_one, ix_bits), c_one);
    _PyJitRef limit = _pyjit_sink_shl_v(
        s, c_one, _pyjit_sink_sub(s, ix_bits, c_one));
    _PyJitRef raw32 = _pyjit_sink_load_u32(
        s, ix_ptr, (int64_t)offsetof(PyDictKeysObject, dk_indices));
    _PyJitRef ix = _pyjit_sink_and(
        s, _PyJIT_REP_I64,
        _pyjit_sink_shr_v(s, _PyJIT_REP_I64, raw32, ix_shift), ix_mask);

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
                                       int width_log2, _PyJitRef *out_idx_bytes,
                                       int64_t *out_empty_val,
                                       int64_t *out_limit)
{
    int64_t idx_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices);
    if (width_log2 == 0) {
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
    if (width_log2 == 1) {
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
    assert(width_log2 == 2);
    _PyJitRef ix_ptr = _pyjit_sink_addr_at(s, keys, _pyjit_sink_shl(s, slot, 2));
    if (out_idx_bytes != NULL) {
        *out_idx_bytes = _pyjit_sink_shl(s, size, 2);
    }
    if (out_empty_val != NULL) {
        *out_empty_val = 0xFFFFFFFFLL;
    }
    if (out_limit != NULL) {
        *out_limit = 0x80000000LL;
    }
    return _pyjit_sink_load_u32(s, ix_ptr, idx_disp);
}

_PyJitRef
_PyJitIntrinsic_EmitDictReserveEmptyWidth(const _PyJitEmitSink *s,
                                          int is_general, int width_log2,
                                          _PyJitRef keys, _PyJitRef size,
                                          _PyJitRef slot)
{
    static_assert(sizeof(PyDictUnicodeEntry) == 16,
                  "dict empty insert assumes 16-byte PyDictUnicodeEntry");
    static_assert(sizeof(PyDictKeyEntry) == 24,
                  "dict empty insert assumes 24-byte PyDictKeyEntry");
    _PyJitRef usable = _pyjit_sink_load_field(
        s, keys, JIT_FIELD(DictKeys_usable), _PyJIT_REP_I64, -1);
    _PyJitRef zero = s->emit_const(s->ctx, _PyJIT_REP_I64, 0);
    if (_pyjit_sink_cmp_guard(s, _PyJIT_OP_arith_Lt, zero, usable) < 0) {
        return _PyJIT_NO_REF;
    }

    /* Commit begins: no guards past here. Write dk_indices[slot] = n via a
     * direct 1-byte (u8), 2-byte (u16), or 4-byte (u32) store and return
     * entry base `ep`. */
    _PyJitRef n = _pyjit_sink_load_field(
        s, keys, JIT_FIELD(DictKeys_nentries), _PyJIT_REP_I64, -1);
    int64_t idx_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices);
    _PyJitRef idx_bytes;
    if (width_log2 == 0) {
        _PyJitRef ix_ptr = _pyjit_sink_addr_at(s, keys, slot);
        _pyjit_sink_store8(s, ix_ptr, idx_disp, n);
        idx_bytes = size;
    }
    else if (width_log2 == 1) {
        _PyJitRef ix_ptr = _pyjit_sink_addr_at(s, keys, _pyjit_sink_shl(s, slot, 1));
        _pyjit_sink_store16(s, ix_ptr, idx_disp, n);
        idx_bytes = _pyjit_sink_shl(s, size, 1);
    }
    else {
        assert(width_log2 == 2);
        _PyJitRef ix_ptr = _pyjit_sink_addr_at(s, keys, _pyjit_sink_shl(s, slot, 2));
        _pyjit_sink_store32(s, ix_ptr, idx_disp, n);
        idx_bytes = _pyjit_sink_shl(s, size, 2);
    }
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

    _pyjit_sink_store_field(s, keys, JIT_FIELD(DictKeys_version), zero);
    if (!is_general) {
        /* PyDictUnicodeEntry.me_key is a raw PyObject* (must strip any
         * immortal PyValue tag bit via val.AsObject). */
        _PyJitRef dk = take_kv ? key_val : s->emit_dup(s->ctx, key_val);
        _PyJitRef ko = _pyjit_sink_unary(
            s, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, dk);
        s->emit_store_owned(s->ctx, ep, key_disp, ko);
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
        s, keys, JIT_FIELD(DictKeys_usable), _PyJIT_REP_I64, -1);
    _PyJitRef n = _pyjit_sink_load_field(
        s, keys, JIT_FIELD(DictKeys_nentries), _PyJIT_REP_I64, -1);
    _PyJitRef used = _pyjit_sink_load_field(
        s, do_, JIT_FIELD(Dict_used), _PyJIT_REP_I64, -1);
    _pyjit_sink_store_field(s, keys, JIT_FIELD(DictKeys_usable),
                            _pyjit_sink_sub(s, usable, one));
    _pyjit_sink_store_field(s, keys, JIT_FIELD(DictKeys_nentries),
                            _pyjit_sink_add(s, n, one));
    _pyjit_sink_store_field(s, do_, JIT_FIELD(Dict_used),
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
        s, so, JIT_FIELD(Set_fill), _PyJIT_REP_I64, -1);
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
        s, so, JIT_FIELD(Set_used), _PyJIT_REP_I64, -1);
    _pyjit_sink_store_field(s, ep, JIT_FIELD(SetEntry_hash), hash);
    if (is_int51) {
        _pyjit_sink_store64(s, ep, (int64_t)offsetof(setentry, key), key_val);
    }
    else {
        _PyJitRef dk = take_key ? key_val : s->emit_dup(s->ctx, key_val);
        s->emit_store_owned(s->ctx, ep, (int64_t)offsetof(setentry, key), dk);
    }
    _pyjit_sink_store_field(s, so, JIT_FIELD(Set_fill), fill1);
    _pyjit_sink_store_field(s, so, JIT_FIELD(Set_used),
                            _pyjit_sink_add(s, used, one));
#if SIZEOF_VOID_P > 4 && !defined(Py_GIL_DISABLED)
    _PyJitRef flags = _pyjit_sink_load_field(
        s, so, JIT_FIELD(Set_flags), _PyJIT_REP_I64, -1);
    _PyJitRef cleared = _pyjit_sink_and(
        s, _PyJIT_REP_I64, flags,
        s->emit_const(s->ctx, _PyJIT_REP_I64,
                      (int64_t)(uint16_t)~_Py_SET_ASCII_STATE_MASK));
    _pyjit_sink_store_field(s, so, JIT_FIELD(Set_flags), cleared);
#endif
    return 0;
}

#ifdef _Py_COMPACT_ASCII_OBJECT
static inline int
_pyjit_sink_guard_compact_ascii(const _PyJitEmitSink *s, _PyJitRef str_obj)
{
    _PyJitRef flags = _pyjit_sink_load_field(
        s, str_obj, JIT_FIELD(Unicode_flags), _PyJIT_REP_I64, -1);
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
        s, so, JIT_FIELD(Unicode_length), _PyJIT_REP_SIZE, -1);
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
            s, po, JIT_FIELD(Unicode_length), _PyJIT_REP_SIZE, -1);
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
        s, so, JIT_FIELD(Set_finger), _PyJIT_REP_I64, -1);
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
        s, so, JIT_FIELD(Set_flags), _PyJIT_REP_I64, -1);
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
            s, ko, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        if (_pyjit_sink_guard_eq(
                s, ktp,
                s->emit_const(s->ctx, _PyJIT_REP_PTR,
                              (int64_t)(uintptr_t)&PyUnicode_Type)) < 0) {
            return -1;
        }
    }
    if (guard_ascii_char) {
        _PyJitRef klen = _pyjit_sink_load_field(
            s, ko, JIT_FIELD(Unicode_length), _PyJIT_REP_SIZE, -1);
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
                                     _PyJitRef hit0, _PyJitRef hit)
{
    /* Soundness conditions:
     * - hit0 == 1: element 0 matched tp's primary supers directly -> True
     *   without reading obj.__class__ or scanning secondary MRO.
     * - hit0 == 0, hit == 1: a later tuple element matched; valid iff tp keeps
     *   object.__class__ (otherwise an earlier non-matching element must read
     *   obj.__class__, which may raise or execute side effects).
     * - hit == 0: False is valid iff tp keeps object.__class__ AND tp's full
     *   MRO fits in tp_primary_supers (tp_mro_in_primary != 0).
     * Combined: hit0 || (oc_ok && (hit || mro_ok)).
     * For single-type checks (hit0 == hit), this reduces to hit || (mro_ok && oc_ok). */
    _PyJitRef mro_pri = _pyjit_sink_load_field(
        s, tp, JIT_FIELD(Type_mro_in_primary), _PyJIT_REP_I64, -1);
    _PyJitRef mro_ok = _pyjit_sink_ne(
        s, mro_pri, s->emit_const(s->ctx, _PyJIT_REP_I64, 0));
    _PyJitRef aflags = _pyjit_sink_load_field(
        s, tp, JIT_FIELD(Type_attr_flags), _PyJIT_REP_I64, -1);
    _PyJitRef has_oc = _pyjit_sink_and(
        s, _PyJIT_REP_I64, aflags,
        s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)_Py_TPATTR_OBJECT_CLASS));
    _PyJitRef oc_ok = _pyjit_sink_ne(
        s, has_oc, s->emit_const(s->ctx, _PyJIT_REP_I64, 0));
    _PyJitRef rest_safe = (hit0 == hit)
        ? _pyjit_sink_and(s, _PyJIT_REP_BOOL, mro_ok, oc_ok)
        : _pyjit_sink_and(s, _PyJIT_REP_BOOL, oc_ok,
                          _pyjit_sink_or(s, _PyJIT_REP_BOOL, hit, mro_ok));
    _PyJitRef decided = _pyjit_sink_or(s, _PyJIT_REP_BOOL, hit0, rest_safe);
    return s->emit_guard(s->ctx, decided);
}

static inline int
_pyjit_sink_isinstance_load_dm1(const _PyJitEmitSink *s, _PyJitRef co,
                                _PyJitRef *out_dm1)
{
    _PyJitRef depth = _pyjit_sink_load_field(
        s, co, JIT_FIELD(Type_primary_depth), _PyJIT_REP_I64, -1);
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

/* Guard that val is an object whose metaclass uses type.__instancecheck__
 * unmodified (_Py_TPATTR_PLAIN_INSTANCECHECK set on Py_TYPE(val)->_tp_attr_flags,
 * which covers both &PyType_Type and custom metaclasses that inherit
 * type.__instancecheck__). */
static inline int
_pyjit_sink_guard_plain_type(const _PyJitEmitSink *s, _PyJitRef val,
                             _PyJitRef *out_obj)
{
    _PyJitRef obj = _PyJIT_NO_REF;
    if (_PyJitEmit_GuardObject(s, val, &obj) < 0) {
        return -1;
    }
    _PyJitRef ctp = _pyjit_sink_load_field(s, obj, JIT_FIELD(Object_type),
                                           _PyJIT_REP_PTR, -1);
    _PyJitRef aflags = _pyjit_sink_load_field(s, ctp, JIT_FIELD(Type_attr_flags),
                                              _PyJIT_REP_I64, -1);
    _PyJitRef has_plain = _pyjit_sink_and(
        s, _PyJIT_REP_I64, aflags,
        s->emit_const(s->ctx, _PyJIT_REP_I64,
                      (int64_t)_Py_TPATTR_PLAIN_INSTANCECHECK));
    if (_pyjit_sink_guard_ne(
            s, has_plain, s->emit_const(s->ctx, _PyJIT_REP_I64, 0)) < 0) {
        return -1;
    }
    *out_obj = obj;
    return 0;
}

/* Shared straight-line isinstance(obj, cls) fast path for a plain-instancecheck
 * PyTypeObject (or constant 1..4-tuple of immortal immutable exact
 * PyTypeObjects) with 1 <= tp_primary_depth <= 8.
 *
 * When ntypes > 0, each expected_types[i] MUST be an immortal immutable exact
 * PyTypeObject with valid tp_primary_depth (1.._Py_PRIMARY_SUPERS_DEPTH);
 * cls_known != 0 means the caller already proved cls_val matches (or for
 * ntypes == 1 and cls_known == 0, cls_val is guarded against expected_types[0]).
 * When ntypes == 0, cls_val is guarded dynamically at runtime (sound for
 * mutable heap types and custom metaclasses across __bases__ / __instancecheck__
 * mutation and GC); cls_known != 0 means the caller already proved cls_val is
 * a PyTypeObject whose metaclass carries _Py_TPATTR_PLAIN_INSTANCECHECK.
 *
 * Emits both True and False results branchlessly via val.TruthObject; exits
 * to the C fallback only on multiple-inheritance mismatch, depth > 8, custom
 * __class__ descriptor/proxy, uncached _tp_attr_flags, ABCs/custom-instancecheck
 * metaclasses, or non-matching x kind. */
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
                _PyJitRef co = _PyJIT_NO_REF;
                if (_PyJitEmit_GuardObject(s, cls_val, &co) < 0) {
                    return -1;
                }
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
        else if (_pyjit_sink_guard_plain_type(s, cls_val, &co) < 0) {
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
    _PyJitRef xo = _PyJIT_NO_REF;
    if (x_kind != _PyJIT_ISINSTANCE_X_KNOWN_OBJ) {
        if (_PyJitEmit_GuardObject(s, x_val, &xo) < 0) {
            return -1;
        }
    }
    else {
        xo = _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, x_val);
    }
    _PyJitRef tp = _pyjit_sink_load_field(
        s, xo, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);

    _PyJitRef hit0 = _PyJIT_NO_REF;
    _PyJitRef hit = _PyJIT_NO_REF;
    if (ntypes > 0) {
        if (!cls_known) {
            assert(ntypes == 1);
            _PyJitRef cls_o = _PyJIT_NO_REF;
            if (_PyJitEmit_GuardObject(s, cls_val, &cls_o) < 0) {
                return -1;
            }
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
                s, tp, JIT_FIELD(Type_primary_supers), _PyJIT_REP_SIZE, dm1);
            _PyJitRef eq = _pyjit_sink_eq(
                s, sup,
                s->emit_const(s->ctx, _PyJIT_REP_PTR,
                              (int64_t)(uintptr_t)expected_types[i]));
            if (i == 0) {
                hit0 = eq;
                hit = eq;
            }
            else {
                hit = _pyjit_sink_or(s, _PyJIT_REP_BOOL, hit, eq);
            }
        }
    }
    else {
        _PyJitRef co = _PyJIT_NO_REF;
        if (cls_known) {
            co = _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject,
                                   _PyJIT_REP_PTR, cls_val);
        }
        else if (_pyjit_sink_guard_plain_type(s, cls_val, &co) < 0) {
            return -1;
        }
        _PyJitRef dm1 = _PyJIT_NO_REF;
        if (_pyjit_sink_isinstance_load_dm1(s, co, &dm1) < 0) {
            return -1;
        }
        _PyJitRef sup = _pyjit_sink_load_field_idx(
            s, tp, JIT_FIELD(Type_primary_supers), _PyJIT_REP_SIZE, dm1);
        hit = _pyjit_sink_eq(s, sup, co);
        hit0 = hit;
    }

    if (_pyjit_sink_isinstance_guard_decided(s, tp, hit0, hit) < 0) {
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
            s, tup, JIT_FIELD(Tuple_size), _PyJIT_REP_SIZE, -1);
        if (_pyjit_sink_guard_eq(s, sz,
                                 s->emit_const(s->ctx, _PyJIT_REP_I64, 2)) < 0) {
            return -1;
        }
        _PyJitRef tv0 = _pyjit_sink_load_field(
            s, tup, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD, 0);
        _PyJitRef tv1 = _pyjit_sink_load_field(
            s, tup, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD, 1);
        _PyJitRef t0 = _PyJIT_NO_REF, t1 = _PyJIT_NO_REF;
        if (_pyjit_sink_guard_plain_type(s, tv0, &t0) < 0 ||
            _pyjit_sink_guard_plain_type(s, tv1, &t1) < 0) {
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
        if (_PyJitEmit_GuardObject(s, x_val, NULL) < 0) {
            return -1;
        }
    }
    _PyJitRef tup = _PyJIT_NO_REF;
    if (_pyjit_sink_guard_exact_type(s, cls_val, &PyTuple_Type, &tup) < 0) {
        return -1;
    }
    _PyJitRef sz = _pyjit_sink_load_field(
        s, tup, JIT_FIELD(Tuple_size), _PyJIT_REP_SIZE, -1);
    if (_pyjit_sink_guard_eq(s, sz,
                             s->emit_const(s->ctx, _PyJIT_REP_I64, 2)) < 0) {
        return -1;
    }
    _PyJitRef tv0 = _pyjit_sink_load_field(
        s, tup, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD, 0);
    _PyJitRef tv1 = _pyjit_sink_load_field(
        s, tup, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD, 1);
    _PyJitRef t0 = _PyJIT_NO_REF, t1 = _PyJIT_NO_REF;
    _PyJitRef d0m1 = _PyJIT_NO_REF, d1m1 = _PyJIT_NO_REF;
    if (_pyjit_sink_guard_plain_type(s, tv0, &t0) < 0 ||
        _pyjit_sink_isinstance_load_dm1(s, t0, &d0m1) < 0 ||
        _pyjit_sink_guard_plain_type(s, tv1, &t1) < 0 ||
        _pyjit_sink_isinstance_load_dm1(s, t1, &d1m1) < 0) {
        return -1;
    }

    _PyJitRef xo = _pyjit_sink_unary(
        s, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, x_val);
    _PyJitRef tp = _pyjit_sink_load_field(
        s, xo, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef sup0 = _pyjit_sink_load_field_idx(
        s, tp, JIT_FIELD(Type_primary_supers), _PyJIT_REP_SIZE, d0m1);
    _PyJitRef sup1 = _pyjit_sink_load_field_idx(
        s, tp, JIT_FIELD(Type_primary_supers), _PyJIT_REP_SIZE, d1m1);
    _PyJitRef hit0 = _pyjit_sink_eq(s, sup0, t0);
    _PyJitRef hit1 = _pyjit_sink_eq(s, sup1, t1);
    _PyJitRef hit = _pyjit_sink_or(s, _PyJIT_REP_BOOL, hit0, hit1);
    if (_pyjit_sink_isinstance_guard_decided(s, tp, hit0, hit) < 0) {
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

/* ---- Shared Dict SetItem (straight-line and CFG) ---- */

static int
_pyjit_sink_dict_setup_key(const _PyJitEmitSink *s, int key_kind,
                           _PyJitRef key_val, PyObject *const_ko,
                           Py_hash_t const_hash,
                           _PyJitRef *out_hash, _PyJitRef *out_key_cmp)
{
    if (key_kind == _PyJIT_DICT_KEY_CONST_STR) {
        _PyJitRef kptr = s->emit_const(s->ctx, _PyJIT_REP_PTR,
                                       (int64_t)(uintptr_t)const_ko);
        if (const_hash != -1) {
            *out_hash = s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)const_hash);
        }
        else {
            _PyJitRef h = _pyjit_sink_load_field(
                s, kptr, JIT_FIELD(Unicode_hash), _PyJIT_REP_SIZE, -1);
            if (_pyjit_sink_guard_ne(
                    s, h, s->emit_const(s->ctx, _PyJIT_REP_I64, -1)) < 0) {
                return -1;
            }
            *out_hash = h;
        }
        *out_key_cmp = kptr;
        return 0;
    }
    if (key_kind == _PyJIT_DICT_KEY_DYN_STR) {
        _PyJitRef ko = _PyJIT_NO_REF;
        if (_pyjit_sink_guard_exact_type(s, key_val, &PyUnicode_Type, &ko) < 0) {
            return -1;
        }
        _PyJitRef h = _pyjit_sink_load_field(
            s, ko, JIT_FIELD(Unicode_hash), _PyJIT_REP_SIZE, -1);
        if (_pyjit_sink_guard_ne(
                s, h, s->emit_const(s->ctx, _PyJIT_REP_I64, -1)) < 0) {
            return -1;
        }
        *out_hash = h;
        *out_key_cmp = ko;
        return 0;
    }
    if (key_kind == _PyJIT_DICT_KEY_CONST_INT ||
        key_kind == _PyJIT_DICT_KEY_CONST_PTR)
    {
        *out_hash = s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)const_hash);
        *out_key_cmp = key_val;
        return 0;
    }
    if (key_kind == _PyJIT_DICT_KEY_DYN_INT) {
        if (_pyjit_sink_guard_inline_int_hash(s, key_val, out_hash) < 0) {
            return -1;
        }
        *out_key_cmp = key_val;
        return 0;
    }
    Py_UNREACHABLE();
}

static int
_pyjit_sink_guard_dict_store_header(const _PyJitEmitSink *s,
                                    _PyJitRef dict_val, _PyJitRef val_val,
                                    int val_gc_state, int allow_dict_subclass,
                                    _PyJitRef *out_do,
                                    _PyJitRef *out_keys)
{
    _PyJitRef do_ = _PyJIT_NO_REF;
    int grc = allow_dict_subclass
        ? _pyjit_sink_guard_dict_subclass(s, dict_val, &do_)
        : _pyjit_sink_guard_exact_type(s, dict_val, &PyDict_Type, &do_);
    if (grc < 0) {
        return -1;
    }
    _PyJitRef wtag = _pyjit_sink_load_field(
        s, do_, JIT_FIELD(Dict_watcher_tag), _PyJIT_REP_I64, -1);
    _PyJitRef watched = _pyjit_sink_and(
        s, _PyJIT_REP_I64, wtag,
        s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)DICT_WATCHER_MASK));
    if (_pyjit_sink_guard_eq(s, watched,
                             s->emit_const(s->ctx, _PyJIT_REP_I64, 0)) < 0) {
        return -1;
    }
    _PyJitRef ma_values = _pyjit_sink_load_field(
        s, do_, JIT_FIELD(Dict_values), _PyJIT_REP_PTR, -1);
    if (_pyjit_sink_guard_eq(s, ma_values,
                             s->emit_const(s->ctx, _PyJIT_REP_PTR, 0)) < 0) {
        return -1;
    }
#ifdef _Py_NO_GC_HEAD
    if (val_gc_state != _PyJIT_DICT_VAL_NON_GC) {
        _PyJitRef gcbits = _pyjit_sink_load_field(
            s, do_, JIT_FIELD(Object_gc_bits), _PyJIT_REP_I64, -1);
        _PyJitRef tracked = _pyjit_sink_ne(
            s,
            _pyjit_sink_and(s, _PyJIT_REP_I64, gcbits,
                            s->emit_const(s->ctx, _PyJIT_REP_I64,
                                          (int64_t)_PyGC_BITS_TRACKED)),
            s->emit_const(s->ctx, _PyJIT_REP_I64, 0));
        _PyJitRef gc_ok;
        if (val_gc_state == _PyJIT_DICT_VAL_KNOWN_OBJ) {
            _PyJitRef vo = _pyjit_sink_unary(
                s, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, val_val);
            _PyJitRef vflags = _pyjit_sink_load_field(
                s, vo, JIT_FIELD(Object_ob_flags), _PyJIT_REP_I64, -1);
            _PyJitRef non_gc = _pyjit_sink_eq(
                s,
                _pyjit_sink_and(s, _PyJIT_REP_I64, vflags,
                                s->emit_const(s->ctx, _PyJIT_REP_I64,
                                              (int64_t)_Py_OBJ_HAVE_GC)),
                s->emit_const(s->ctx, _PyJIT_REP_I64, 0));
            gc_ok = _pyjit_sink_or(s, _PyJIT_REP_BOOL, tracked, non_gc);
        }
        else {
            _PyJitRef pres = _pyjit_sink_unary(
                s, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, val_val);
            if (s->emit_guard(s->ctx, pres) < 0) {
                return -1;
            }
            _PyJitRef is_obj = _pyjit_sink_unary(
                s, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, val_val);
            _PyJitRef non_obj = _pyjit_sink_eq(
                s, is_obj, s->emit_const(s->ctx, _PyJIT_REP_BOOL, 0));
            gc_ok = _pyjit_sink_or(s, _PyJIT_REP_BOOL, non_obj, tracked);
        }
        if (s->emit_guard(s->ctx, gc_ok) < 0) {
            return -1;
        }
    }
#else
    (void)val_val;
    (void)val_gc_state;
#endif
    *out_do = do_;
    *out_keys = _pyjit_sink_load_field(
        s, do_, JIT_FIELD(Dict_keys), _PyJIT_REP_PTR, -1);
    return 0;
}

int
_PyJitIntrinsic_EmitDictSetItemOverwrite(
    const _PyJitEmitSink *s, int key_kind, int take_kv, int val_gc_state,
    int allow_dict_subclass,
    _PyJitRef dict_val, _PyJitRef key_val, _PyJitRef val_val,
    PyObject *const_ko, Py_hash_t const_hash)
{
    assert(s != NULL && s->emit_close != NULL);
    _PyJitRef do_ = _PyJIT_NO_REF, keys = _PyJIT_NO_REF;
    if (_pyjit_sink_guard_dict_store_header(s, dict_val, val_val,
                                            val_gc_state, allow_dict_subclass,
                                            &do_, &keys) < 0) {
        return -1;
    }
    int is_general = (key_kind != _PyJIT_DICT_KEY_CONST_STR &&
                      key_kind != _PyJIT_DICT_KEY_DYN_STR);
    _PyJitRef hash = _PyJIT_NO_REF, key_cmp = _PyJIT_NO_REF;
    if (_pyjit_sink_dict_setup_key(s, key_kind, key_val, const_ko, const_hash,
                                   &hash, &key_cmp) < 0) {
        return -1;
    }
    _PyJitRef dk_kind = _pyjit_sink_load_field(
        s, keys, JIT_FIELD(DictKeys_kind), _PyJIT_REP_I64, -1);
    if (_pyjit_sink_guard_eq(
            s, dk_kind,
            s->emit_const(s->ctx, _PyJIT_REP_I64,
                          (int64_t)(is_general ? DICT_KEYS_GENERAL
                                               : DICT_KEYS_UNICODE))) < 0) {
        return -1;
    }
    _PyJitRef log2 = _pyjit_sink_load_field(
        s, keys, JIT_FIELD(DictKeys_log2_size), _PyJIT_REP_I64, -1);
    _PyJitRef log2_adj = _pyjit_sink_sub(
        s, log2, s->emit_const(s->ctx, _PyJIT_REP_I64, 3));
    if (_pyjit_sink_guard_ltu(
            s, log2_adj, s->emit_const(s->ctx, _PyJIT_REP_I64, 29)) < 0) {
        return -1;
    }
    _PyJitRef c_one = s->emit_const(s->ctx, _PyJIT_REP_I64, 1);
    _PyJitRef size = _pyjit_sink_shl_v(s, c_one, log2);
    _PyJitRef mask = _pyjit_sink_sub(s, size, c_one);
    _PyJitRef bhash = _pyjit_sink_dict_bucket_hash(
        s, is_general, _PyJIT_REP_I64, hash, const_hash);
    _PyJitRef slot = _pyjit_sink_and(s, _PyJIT_REP_I64, mask, bhash);
    _PyJitRef ge8 = _pyjit_sink_ltu(
        s, s->emit_const(s->ctx, _PyJIT_REP_I64, 7), log2);
    _PyJitRef ge16 = _pyjit_sink_ltu(
        s, s->emit_const(s->ctx, _PyJIT_REP_I64, 15), log2);
    _PyJitRef width_log2 = _pyjit_sink_add(s, ge8, ge16);
    _PyJitRef ix_off = _pyjit_sink_shl_v(s, slot, width_log2);
    _PyJitRef idx_bytes = _pyjit_sink_shl_v(s, size, width_log2);
    _PyJitRef max_off = _pyjit_sink_sub(
        s, idx_bytes, s->emit_const(s->ctx, _PyJIT_REP_I64, 4));
    _PyJitRef over = _pyjit_sink_ltu(s, max_off, ix_off);
    _PyJitRef over_mask = _pyjit_sink_sub(
        s, s->emit_const(s->ctx, _PyJIT_REP_I64, 0), over);
    _PyJitRef back = _pyjit_sink_and(
        s, _PyJIT_REP_I64, _pyjit_sink_sub(s, ix_off, max_off), over_mask);
    _PyJitRef safe_off = _pyjit_sink_sub(s, ix_off, back);
    _PyJitRef ix_shift = _pyjit_sink_shl(s, back, 3);
    _PyJitRef ix_ptr = _pyjit_sink_addr_at(s, keys, safe_off);
    _PyJitRef ix_bits = _pyjit_sink_shl_v(
        s, s->emit_const(s->ctx, _PyJIT_REP_I64, 8), width_log2);
    _PyJitRef ix_mask = _pyjit_sink_sub(
        s, _pyjit_sink_shl_v(s, c_one, ix_bits), c_one);
    _PyJitRef limit = _pyjit_sink_shl_v(
        s, c_one, _pyjit_sink_sub(s, ix_bits, c_one));
    _PyJitRef raw32 = _pyjit_sink_load_u32(
        s, ix_ptr, (int64_t)offsetof(PyDictKeysObject, dk_indices));
    _PyJitRef ix = _pyjit_sink_and(
        s, _PyJIT_REP_I64,
        _pyjit_sink_shr_v(s, _PyJIT_REP_I64, raw32, ix_shift), ix_mask);
    if (_pyjit_sink_guard_ltu(s, ix, limit) < 0) {
        return -1;
    }

    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep = _PyJitIntrinsic_EmitDictEntryAddr(
        s, keys, idx_bytes, ix, is_general, &key_disp, &val_disp);
    _PyJitRef me_key = _pyjit_sink_load64(
        s, ep, key_disp, is_general ? _PyJIT_REP_WORD : _PyJIT_REP_PTR);
    if (_pyjit_sink_guard_eq(s, me_key, key_cmp) < 0) {
        return -1;
    }
    _PyJitRef me_val_chk = _pyjit_sink_load64(s, ep, val_disp, _PyJIT_REP_WORD);
    if (_pyjit_sink_guard_ne(
            s, me_val_chk, s->emit_const(s->ctx, _PyJIT_REP_WORD, 0)) < 0) {
        return -1;
    }

    /* Commit: all guards passed. Transfer old value ownership, store new value,
     * and close old value (plus taken key if applicable). */
    _PyJitRef old_val = s->emit_load_owned(s->ctx, ep, val_disp);
    _PyJitRef nv = take_kv ? val_val : s->emit_dup(s->ctx, val_val);
    s->emit_store_owned(s->ctx, ep, val_disp, nv);
    if (s->emit_close(s->ctx, old_val) < 0) {
        return -1;
    }
    if (take_kv && !is_general && s->emit_close(s->ctx, key_val) < 0) {
        return -1;
    }
    return 0;
}

int
_PyJitIntrinsic_EmitDictSetItemEmpty(
    const _PyJitEmitSink *s, int key_kind, int is_u16, int take_kv,
    int val_gc_state, int allow_dict_subclass,
    _PyJitRef dict_val, _PyJitRef key_val, _PyJitRef val_val,
    PyObject *const_ko, Py_hash_t const_hash)
{
    _PyJitRef do_ = _PyJIT_NO_REF, keys = _PyJIT_NO_REF;
    if (_pyjit_sink_guard_dict_store_header(s, dict_val, val_val,
                                            val_gc_state, allow_dict_subclass,
                                            &do_, &keys) < 0) {
        return -1;
    }
    int is_general = (key_kind != _PyJIT_DICT_KEY_CONST_STR &&
                      key_kind != _PyJIT_DICT_KEY_DYN_STR);
    _PyJitRef hash = _PyJIT_NO_REF, key_cmp = _PyJIT_NO_REF;
    if (_pyjit_sink_dict_setup_key(s, key_kind, key_val, const_ko, const_hash,
                                   &hash, &key_cmp) < 0) {
        return -1;
    }
    _PyJitRef dk_kind = _pyjit_sink_load_field(
        s, keys, JIT_FIELD(DictKeys_kind), _PyJIT_REP_I64, -1);
    if (_pyjit_sink_guard_eq(
            s, dk_kind,
            s->emit_const(s->ctx, _PyJIT_REP_I64,
                          (int64_t)(is_general ? DICT_KEYS_GENERAL
                                               : DICT_KEYS_UNICODE))) < 0) {
        return -1;
    }
    _PyJitRef log2 = _pyjit_sink_load_field(
        s, keys, JIT_FIELD(DictKeys_log2_size), _PyJIT_REP_I64, -1);
    _PyJitRef log2_adj = _pyjit_sink_sub(
        s, log2, s->emit_const(s->ctx, _PyJIT_REP_I64, is_u16 ? 8 : 3));
    if (_pyjit_sink_guard_ltu(
            s, log2_adj,
            s->emit_const(s->ctx, _PyJIT_REP_I64, is_u16 ? 8 : 5)) < 0) {
        return -1;
    }
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef bhash = _pyjit_sink_dict_bucket_hash(
        s, is_general, _PyJIT_REP_I64, hash, const_hash);
    _PyJitRef slot = _pyjit_sink_pow2_mask_slot(s, log2, bhash, &size);
    int64_t empty_val = 0;
    _PyJitRef ix = _PyJitIntrinsic_EmitDictLoadIndexWidth(
        s, keys, size, slot, is_u16, NULL, &empty_val, NULL);
    if (_pyjit_sink_guard_eq(
            s, ix, s->emit_const(s->ctx, _PyJIT_REP_I64, empty_val)) < 0) {
        return -1;
    }
    int trace_str_immortal = (!is_general && s->new_block == NULL &&
                              const_ko != NULL && _Py_IsImmortal(const_ko));
    int trace_str_mortal = (!is_general && s->new_block == NULL &&
                            !trace_str_immortal);
    if (trace_str_mortal) {
        _PyJitRef tag = _pyjit_sink_and(
            s, _PyJIT_REP_I64, key_val,
            s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)Py_TAG_REFCNT));
        if (_pyjit_sink_guard_eq(s, tag,
                                 s->emit_const(s->ctx, _PyJIT_REP_I64, 0)) < 0) {
            return -1;
        }
    }

    _PyJitRef ep = _PyJitIntrinsic_EmitDictReserveEmptyWidth(
        s, is_general, is_u16, keys, size, slot);
    if (ep == _PyJIT_NO_REF) {
        return -1;
    }
    if (trace_str_mortal || trace_str_immortal) {
        int64_t key_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices) +
                           (int64_t)offsetof(PyDictUnicodeEntry, me_key);
        int64_t val_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices) +
                           (int64_t)offsetof(PyDictUnicodeEntry, me_value);
        _PyJitRef zero = s->emit_const(s->ctx, _PyJIT_REP_I64, 0);
        _PyJitRef one = s->emit_const(s->ctx, _PyJIT_REP_I64, 1);
        _pyjit_sink_store_field(s, keys, JIT_FIELD(DictKeys_version), zero);
        if (trace_str_immortal) {
            _pyjit_sink_store64(s, ep, key_disp, key_cmp);
        }
        else {
            _PyJitRef dk = take_kv ? key_val : s->emit_dup(s->ctx, key_val);
            s->emit_store_owned(s->ctx, ep, key_disp, dk);
        }
        _PyJitRef dv = take_kv ? val_val : s->emit_dup(s->ctx, val_val);
        s->emit_store_owned(s->ctx, ep, val_disp, dv);
        _PyJitRef usable = _pyjit_sink_load_field(
            s, keys, JIT_FIELD(DictKeys_usable), _PyJIT_REP_I64, -1);
        _PyJitRef n = _pyjit_sink_load_field(
            s, keys, JIT_FIELD(DictKeys_nentries), _PyJIT_REP_I64, -1);
        _PyJitRef used = _pyjit_sink_load_field(
            s, do_, JIT_FIELD(Dict_used), _PyJIT_REP_I64, -1);
        _pyjit_sink_store_field(s, keys, JIT_FIELD(DictKeys_usable),
                                _pyjit_sink_sub(s, usable, one));
        _pyjit_sink_store_field(s, keys, JIT_FIELD(DictKeys_nentries),
                                _pyjit_sink_add(s, n, one));
        _pyjit_sink_store_field(s, do_, JIT_FIELD(Dict_used),
                                _pyjit_sink_add(s, used, one));
        return 0;
    }
    _PyJitIntrinsic_EmitDictCommitEmpty(
        s, is_general, take_kv, do_, keys, ep, hash, key_val, val_val);
    return 0;
}

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
static int
_pyjit_populate_dict_empty_cfg_block(const _PyJitCfgSink *s,
                                     const _PyJitDictSetItemCfg *cfg,
                                     int32_t bid, int is_general, int width_log2)
{
    s->set_block(s->ctx, bid);
    _PyJitRef d = _PyJIT_NO_REF, k = _PyJIT_NO_REF, v = _PyJIT_NO_REF;
    cfg->reload_dkv(cfg->cb_ctx, &d, &k, &v);
    _PyJitRef do_ = _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject,
                                      _PyJIT_REP_PTR, d);
    _PyJitRef keys = _pyjit_sink_load_field(
        s, do_, JIT_FIELD(Dict_keys), _PyJIT_REP_PTR, -1);
    _PyJitRef log2 = _pyjit_sink_load_field(
        s, keys, JIT_FIELD(DictKeys_log2_size), _PyJIT_REP_I64, -1);
    _PyJitRef hash;
    if (cfg->const_hash != -1) {
        hash = s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)cfg->const_hash);
    }
    else if (!is_general) {
        _PyJitRef ko = (cfg->const_ko != NULL)
            ? s->emit_const(s->ctx, _PyJIT_REP_PTR,
                            (int64_t)(uintptr_t)cfg->const_ko)
            : _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, k);
        hash = _pyjit_sink_load_field(
            s, ko, JIT_FIELD(Unicode_hash), _PyJIT_REP_I64, -1);
    }
    else if (cfg->key_mode == 1) {
        hash = _pyjit_sink_unary(s, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, k);
    }
    else {
        _PyJitRef pko = _pyjit_sink_unary(
            s, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, k);
        hash = _pyjit_sink_shr_v(
            s, _PyJIT_REP_PTR, pko, s->emit_const(s->ctx, _PyJIT_REP_I64, 4));
    }
    _PyJitRef size = _PyJIT_NO_REF;
    uint8_t hrep = (cfg->key_mode == 2 && cfg->const_hash == -1)
        ? _PyJIT_REP_PTR : _PyJIT_REP_I64;
    _PyJitRef bhash = _pyjit_sink_dict_bucket_hash(
        s, is_general, hrep, hash, cfg->const_hash);
    _PyJitRef slot = _pyjit_sink_pow2_mask_slot(s, log2, bhash, &size);
    _PyJitRef ep = _PyJitIntrinsic_EmitDictReserveEmptyWidth(
        s, is_general, width_log2, keys, size, slot);
    if (ep == _PyJIT_NO_REF) {
        return -1;
    }
    _PyJitIntrinsic_EmitDictCommitEmpty(
        s, is_general, cfg->take_kv, do_, keys, ep, hash, k, v);
    s->jump(s->ctx, cfg->ok_bid);
    return 0;
}
#endif

static int
_pyjit_populate_dict_str_probe1_cfg_block(const _PyJitCfgSink *s,
                                          const _PyJitDictSetItemCfg *cfg,
                                          int32_t bid, int is_u16,
                                          int32_t ow_bid, uint16_t ep_tpl)
{
    int32_t fb = cfg->fallback_bid;
    int32_t p1_empty = -1;
#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
    if (cfg->allow_empty_insert && cfg->const_ko == NULL) {
        p1_empty = s->new_block(s->ctx, 1);
        if (p1_empty < 0) {
            return -1;
        }
    }
#endif
    s->set_block(s->ctx, bid);
    _PyJitRef d = _PyJIT_NO_REF, k = _PyJIT_NO_REF, v = _PyJIT_NO_REF;
    cfg->reload_dkv(cfg->cb_ctx, &d, &k, &v);
    _PyJitRef do_ = _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject,
                                      _PyJIT_REP_PTR, d);
    _PyJitRef keys = _pyjit_sink_load_field(
        s, do_, JIT_FIELD(Dict_keys), _PyJIT_REP_PTR, -1);
    _PyJitRef log2 = _pyjit_sink_load_field(
        s, keys, JIT_FIELD(DictKeys_log2_size), _PyJIT_REP_I64, -1);
    _PyJitRef ko = (cfg->const_ko != NULL)
        ? s->emit_const(s->ctx, _PyJIT_REP_PTR, (int64_t)(uintptr_t)cfg->const_ko)
        : _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, k);
    _PyJitRef hash = (cfg->const_hash != -1)
        ? s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)cfg->const_hash)
        : _pyjit_sink_load_field(
              s, ko, JIT_FIELD(Unicode_hash), _PyJIT_REP_I64, -1);
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef slot0 = _pyjit_sink_pow2_mask_slot(s, log2, hash, &size);
    _PyJitRef idx_bytes = _PyJIT_NO_REF;
    int64_t empty_val = 0, limit = 0;
    _PyJitRef ix0 = _PyJitIntrinsic_EmitDictLoadIndexWidth(
        s, keys, size, slot0, is_u16, &idx_bytes, &empty_val, &limit);
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep0 = _PyJitIntrinsic_EmitDictEntryAddr(
        s, keys, idx_bytes, ix0, 0, &key_disp, &val_disp);
    _PyJitRef me_key0 = _pyjit_sink_load64(s, ep0, key_disp, _PyJIT_REP_PTR);
    _PyJitRef me_hash0 = _pyjit_sink_load_field(
        s, me_key0, JIT_FIELD(Unicode_hash), _PyJIT_REP_I64, -1);
    /* Soundness guard: if ep0->me_key has the same hash, it might be an equal
     * string with a distinct pointer; defer to C lookup instead of advancing. */
    if (_pyjit_sink_cmp_guard_to(s, _PyJIT_OP_arith_Ne, me_hash0, hash, fb) < 0) {
        return -1;
    }
    _PyJitRef slot1 = _pyjit_sink_dict_probe1_slot(s, slot0, hash, size);
    _PyJitRef ix1 = _PyJitIntrinsic_EmitDictLoadIndexWidth(
        s, keys, size, slot1, is_u16, NULL, NULL, NULL);
    if (p1_empty >= 0) {
        if (_pyjit_sink_cmp_guard_to(
                s, _PyJIT_OP_arith_Ne, ix1,
                s->emit_const(s->ctx, _PyJIT_REP_I64, empty_val),
                p1_empty) < 0) {
            return -1;
        }
    }
    if (_pyjit_sink_cmp_guard_to(
            s, _PyJIT_OP_arith_LtU, ix1,
            s->emit_const(s->ctx, _PyJIT_REP_I64, limit), fb) < 0) {
        return -1;
    }
    _PyJitRef ep1 = _PyJitIntrinsic_EmitDictEntryAddr(
        s, keys, idx_bytes, ix1, 0, NULL, NULL);
    _PyJitRef me_key1 = _pyjit_sink_load64(s, ep1, key_disp, _PyJIT_REP_PTR);
    if (_pyjit_sink_cmp_guard_to(s, _PyJIT_OP_arith_Eq, me_key1, ko, fb) < 0) {
        return -1;
    }
    s->store_tpl(s->ctx, ep_tpl, ep1);
    s->jump(s->ctx, ow_bid);

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
    if (p1_empty >= 0) {
        s->set_block(s->ctx, p1_empty);
        _PyJitRef ed = _PyJIT_NO_REF, ek = _PyJIT_NO_REF, ev = _PyJIT_NO_REF;
        cfg->reload_dkv(cfg->cb_ctx, &ed, &ek, &ev);
        _PyJitRef edo = _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject,
                                          _PyJIT_REP_PTR, ed);
        _PyJitRef ekeys = _pyjit_sink_load_field(
            s, edo, JIT_FIELD(Dict_keys), _PyJIT_REP_PTR, -1);
        _PyJitRef elog2 = _pyjit_sink_load_field(
            s, ekeys, JIT_FIELD(DictKeys_log2_size), _PyJIT_REP_I64, -1);
        _PyJitRef eko = (cfg->const_ko != NULL)
            ? s->emit_const(s->ctx, _PyJIT_REP_PTR,
                            (int64_t)(uintptr_t)cfg->const_ko)
            : _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, ek);
        _PyJitRef ehash = (cfg->const_hash != -1)
            ? s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)cfg->const_hash)
            : _pyjit_sink_load_field(
                  s, eko, JIT_FIELD(Unicode_hash), _PyJIT_REP_I64, -1);
        _PyJitRef esize = _PyJIT_NO_REF;
        _PyJitRef eslot0 = _pyjit_sink_pow2_mask_slot(s, elog2, ehash, &esize);
        _PyJitRef eslot1 = _pyjit_sink_dict_probe1_slot(s, eslot0, ehash, esize);
        _PyJitRef ep = _PyJitIntrinsic_EmitDictReserveEmptyWidth(
            s, 0, is_u16, ekeys, esize, eslot1);
        if (ep == _PyJIT_NO_REF) {
            return -1;
        }
        _PyJitIntrinsic_EmitDictCommitEmpty(
            s, 0, cfg->take_kv, edo, ekeys, ep, ehash, ek, ev);
        s->jump(s->ctx, cfg->ok_bid);
    }
#endif
    return 0;
}

static int
_pyjit_populate_dict_int_probe1_cfg_block(const _PyJitCfgSink *s,
                                          const _PyJitDictSetItemCfg *cfg,
                                          int32_t bid, int width_log2,
                                          int32_t ow_bid, uint16_t ep_tpl)
{
    int32_t fb = cfg->fallback_bid;
    int32_t p1_empty = -1;
#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
    if (cfg->allow_empty_insert) {
        p1_empty = s->new_block(s->ctx, 1);
        if (p1_empty < 0) {
            return -1;
        }
    }
#endif
    s->set_block(s->ctx, bid);
    _PyJitRef d = _PyJIT_NO_REF, k = _PyJIT_NO_REF, v = _PyJIT_NO_REF;
    cfg->reload_dkv(cfg->cb_ctx, &d, &k, &v);
    _PyJitRef do_ = _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject,
                                      _PyJIT_REP_PTR, d);
    _PyJitRef keys = _pyjit_sink_load_field(
        s, do_, JIT_FIELD(Dict_keys), _PyJIT_REP_PTR, -1);
    _PyJitRef log2 = _pyjit_sink_load_field(
        s, keys, JIT_FIELD(DictKeys_log2_size), _PyJIT_REP_I64, -1);
    _PyJitRef hash = (cfg->const_hash != -1)
        ? s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)cfg->const_hash)
        : _pyjit_sink_unary(s, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, k);
    _PyJitRef bhash = _pyjit_sink_dict_bucket_hash(
        s, 1, _PyJIT_REP_I64, hash, cfg->const_hash);
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef slot0 = _pyjit_sink_pow2_mask_slot(s, log2, bhash, &size);
    _PyJitRef idx_bytes = _PyJIT_NO_REF;
    int64_t empty_val = 0, limit = 0;
    _PyJitRef ix0 = _PyJitIntrinsic_EmitDictLoadIndexWidth(
        s, keys, size, slot0, width_log2, &idx_bytes, &empty_val, &limit);
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep0 = _PyJitIntrinsic_EmitDictEntryAddr(
        s, keys, idx_bytes, ix0, 1, &key_disp, &val_disp);
    int64_t hash_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices) +
                        (int64_t)offsetof(PyDictKeyEntry, me_hash);
    _PyJitRef me_hash0 = _pyjit_sink_load64(s, ep0, hash_disp, _PyJIT_REP_I64);
    /* Soundness guard: if ep0->me_hash == hash (e.g. 1.0/True/custom __eq__),
     * defer to C lookup instead of advancing past slot 0. */
    if (_pyjit_sink_cmp_guard_to(s, _PyJIT_OP_arith_Ne, me_hash0, hash, fb) < 0) {
        return -1;
    }
    _PyJitRef slot1 = _pyjit_sink_dict_probe1_slot(s, slot0, hash, size);
    _PyJitRef ix1 = _PyJitIntrinsic_EmitDictLoadIndexWidth(
        s, keys, size, slot1, width_log2, NULL, NULL, NULL);
    if (p1_empty >= 0) {
        if (_pyjit_sink_cmp_guard_to(
                s, _PyJIT_OP_arith_Ne, ix1,
                s->emit_const(s->ctx, _PyJIT_REP_I64, empty_val),
                p1_empty) < 0) {
            return -1;
        }
    }
    if (_pyjit_sink_cmp_guard_to(
            s, _PyJIT_OP_arith_LtU, ix1,
            s->emit_const(s->ctx, _PyJIT_REP_I64, limit), fb) < 0) {
        return -1;
    }
    _PyJitRef ep1 = _PyJitIntrinsic_EmitDictEntryAddr(
        s, keys, idx_bytes, ix1, 1, NULL, NULL);
    _PyJitRef me_key1 = _pyjit_sink_load64(s, ep1, key_disp, _PyJIT_REP_WORD);
    if (_pyjit_sink_cmp_guard_to(s, _PyJIT_OP_arith_Eq, me_key1, k, fb) < 0) {
        return -1;
    }
    s->store_tpl(s->ctx, ep_tpl, ep1);
    s->jump(s->ctx, ow_bid);

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
    if (p1_empty >= 0) {
        s->set_block(s->ctx, p1_empty);
        _PyJitRef ed = _PyJIT_NO_REF, ek = _PyJIT_NO_REF, ev = _PyJIT_NO_REF;
        cfg->reload_dkv(cfg->cb_ctx, &ed, &ek, &ev);
        _PyJitRef edo = _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject,
                                          _PyJIT_REP_PTR, ed);
        _PyJitRef ekeys = _pyjit_sink_load_field(
            s, edo, JIT_FIELD(Dict_keys), _PyJIT_REP_PTR, -1);
        _PyJitRef elog2 = _pyjit_sink_load_field(
            s, ekeys, JIT_FIELD(DictKeys_log2_size), _PyJIT_REP_I64, -1);
        _PyJitRef ehash = (cfg->const_hash != -1)
            ? s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)cfg->const_hash)
            : _pyjit_sink_unary(s, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, ek);
        _PyJitRef ebhash = _pyjit_sink_dict_bucket_hash(
            s, 1, _PyJIT_REP_I64, ehash, cfg->const_hash);
        _PyJitRef esize = _PyJIT_NO_REF;
        _PyJitRef eslot0 = _pyjit_sink_pow2_mask_slot(s, elog2, ebhash, &esize);
        _PyJitRef eslot1 = _pyjit_sink_dict_probe1_slot(s, eslot0, ehash, esize);
        _PyJitRef ep = _PyJitIntrinsic_EmitDictReserveEmptyWidth(
            s, 1, width_log2, ekeys, esize, eslot1);
        if (ep == _PyJIT_NO_REF) {
            return -1;
        }
        _PyJitIntrinsic_EmitDictCommitEmpty(
            s, 1, cfg->take_kv, edo, ekeys, ep, ehash, ek, ev);
        s->jump(s->ctx, cfg->ok_bid);
    }
#endif
    return 0;
}

static int
_pyjit_emit_dict_setitem_tail(const _PyJitCfgSink *s,
                              const _PyJitDictSetItemCfg *cfg,
                              _PyJitRef keys, _PyJitRef size, _PyJitRef slot,
                              _PyJitRef key_cmp, _PyJitRef key_ref,
                              _PyJitRef val_ref, int is_general, int width_log2,
                              int32_t empty_bid, int32_t p1_bid,
                              int32_t ow_bid, uint16_t ep_tpl,
                              int64_t *out_key_disp, int64_t *out_val_disp)
{
    _PyJitRef idx_bytes = _PyJIT_NO_REF;
    int64_t empty_val = 0, limit = 0;
    _PyJitRef ix = _PyJitIntrinsic_EmitDictLoadIndexWidth(
        s, keys, size, slot, width_log2, &idx_bytes, &empty_val, &limit);
    if (empty_bid >= 0) {
        if (_pyjit_sink_cmp_guard_to(
                s, _PyJIT_OP_arith_Ne, ix,
                s->emit_const(s->ctx, _PyJIT_REP_I64, empty_val),
                empty_bid) < 0) {
            return -1;
        }
    }
    if (_pyjit_sink_cmp_guard_to(
            s, _PyJIT_OP_arith_LtU, ix,
            s->emit_const(s->ctx, _PyJIT_REP_I64, limit),
            cfg->fallback_bid) < 0) {
        return -1;
    }
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep_base = _PyJitIntrinsic_EmitDictEntryAddr(
        s, keys, idx_bytes, ix, is_general, &key_disp, &val_disp);
    if (out_key_disp != NULL) {
        *out_key_disp = key_disp;
    }
    if (out_val_disp != NULL) {
        *out_val_disp = val_disp;
    }
    _PyJitRef me_key = _pyjit_sink_load64(
        s, ep_base, key_disp, is_general ? _PyJIT_REP_WORD : _PyJIT_REP_PTR);
    int32_t mismatch_bid = (p1_bid >= 0) ? p1_bid : cfg->fallback_bid;
    if (_pyjit_sink_cmp_guard_to(s, _PyJIT_OP_arith_Eq, me_key, key_cmp,
                                 mismatch_bid) < 0) {
        return -1;
    }
    if (ow_bid >= 0) {
        s->store_tpl(s->ctx, ep_tpl, ep_base);
        s->jump(s->ctx, ow_bid);
        return 0;
    }
    _PyJitRef me_val = _pyjit_sink_load64(s, ep_base, val_disp, _PyJIT_REP_WORD);
    if (_pyjit_sink_cmp_guard_to(
            s, _PyJIT_OP_arith_Ne, me_val,
            s->emit_const(s->ctx, _PyJIT_REP_WORD, 0), cfg->fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef nv = cfg->take_kv ? val_ref : s->emit_dup(s->ctx, val_ref);
    s->emit_store_owned(s->ctx, ep_base, val_disp, nv);
    if (s->emit_close(s->ctx, me_val) < 0) {
        return -1;
    }
    if (cfg->take_kv && !is_general && s->emit_close(s->ctx, key_ref) < 0) {
        return -1;
    }
    s->jump(s->ctx, cfg->ok_bid);
    return 0;
}

static int
_pyjit_emit_dict_setitem_u32_block(const _PyJitCfgSink *s,
                                   const _PyJitDictSetItemCfg *cfg,
                                   int32_t u32_bid, int32_t empty_u32,
                                   int32_t p1_u32, int32_t ow_bid,
                                   uint16_t ep_tpl)
{
    s->set_block(s->ctx, u32_bid);
    _PyJitRef wd = _PyJIT_NO_REF, wk = _PyJIT_NO_REF, wv = _PyJIT_NO_REF;
    cfg->reload_dkv(cfg->cb_ctx, &wd, &wk, &wv);
    _PyJitRef wdo = _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject,
                                      _PyJIT_REP_PTR, wd);
    _PyJitRef wkeys = _pyjit_sink_load_field(
        s, wdo, JIT_FIELD(Dict_keys), _PyJIT_REP_PTR, -1);
    _PyJitRef wlog2 = _pyjit_sink_load_field(
        s, wkeys, JIT_FIELD(DictKeys_log2_size), _PyJIT_REP_I64, -1);
    _PyJitRef log2_u32 = _pyjit_sink_sub(
        s, wlog2, s->emit_const(s->ctx, _PyJIT_REP_I64, 16));
    if (_pyjit_sink_cmp_guard_to(
            s, _PyJIT_OP_arith_LtU, log2_u32,
            s->emit_const(s->ctx, _PyJIT_REP_I64, 16),
            cfg->log2_fail_bid) < 0) {
        return -1;
    }
    _PyJitRef whash = (cfg->const_hash != -1)
        ? s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)cfg->const_hash)
        : _pyjit_sink_unary(s, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, wk);
    _PyJitRef wsize = _PyJIT_NO_REF;
    _PyJitRef wbhash = _pyjit_sink_dict_bucket_hash(
        s, 1, _PyJIT_REP_I64, whash, cfg->const_hash);
    _PyJitRef wslot = _pyjit_sink_pow2_mask_slot(s, wlog2, wbhash, &wsize);
    return _pyjit_emit_dict_setitem_tail(s, cfg, wkeys, wsize, wslot, wk, wk,
                                         wv, 1, 2, empty_u32, p1_u32,
                                         ow_bid, ep_tpl, NULL, NULL);
}

static int
_pyjit_populate_dict_setitem_aux_blocks(const _PyJitCfgSink *s,
                                        const _PyJitDictSetItemCfg *cfg,
                                        int is_general, int32_t ow_bid,
                                        uint16_t ep_tpl, int64_t val_disp,
                                        int32_t p1_u8, int32_t p1_u16,
                                        int32_t p1_u32, int32_t empty_u8,
                                        int32_t empty_u16, int32_t empty_u32)
{
    if (ow_bid >= 0) {
        s->set_block(s->ctx, ow_bid);
        _PyJitRef ep_base = s->load_tpl(s->ctx, ep_tpl, _PyJIT_REP_PTR);
        _PyJitRef od = _PyJIT_NO_REF, ok = _PyJIT_NO_REF, ov = _PyJIT_NO_REF;
        cfg->reload_dkv(cfg->cb_ctx, &od, &ok, &ov);
        _PyJitRef me_val = _pyjit_sink_load64(s, ep_base, val_disp, _PyJIT_REP_WORD);
        if (_pyjit_sink_cmp_guard_to(
                s, _PyJIT_OP_arith_Ne, me_val,
                s->emit_const(s->ctx, _PyJIT_REP_WORD, 0),
                cfg->fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef nv = cfg->take_kv ? ov : s->emit_dup(s->ctx, ov);
        s->emit_store_owned(s->ctx, ep_base, val_disp, nv);
        if (s->emit_close(s->ctx, me_val) < 0) {
            return -1;
        }
        if (cfg->take_kv && !is_general && s->emit_close(s->ctx, ok) < 0) {
            return -1;
        }
        s->jump(s->ctx, cfg->ok_bid);
    }

    if (!is_general) {
        if (p1_u8 >= 0 &&
            _pyjit_populate_dict_str_probe1_cfg_block(s, cfg, p1_u8, 0,
                                                      ow_bid, ep_tpl) < 0) {
            return -1;
        }
        if (p1_u16 >= 0 &&
            _pyjit_populate_dict_str_probe1_cfg_block(s, cfg, p1_u16, 1,
                                                      ow_bid, ep_tpl) < 0) {
            return -1;
        }
    }
    else if (cfg->key_mode == 1) {
        if (p1_u8 >= 0 &&
            _pyjit_populate_dict_int_probe1_cfg_block(s, cfg, p1_u8, 0,
                                                      ow_bid, ep_tpl) < 0) {
            return -1;
        }
        if (p1_u16 >= 0 &&
            _pyjit_populate_dict_int_probe1_cfg_block(s, cfg, p1_u16, 1,
                                                      ow_bid, ep_tpl) < 0) {
            return -1;
        }
        if (p1_u32 >= 0 &&
            _pyjit_populate_dict_int_probe1_cfg_block(s, cfg, p1_u32, 2,
                                                      ow_bid, ep_tpl) < 0) {
            return -1;
        }
    }

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
    if (empty_u8 >= 0 &&
        _pyjit_populate_dict_empty_cfg_block(s, cfg, empty_u8, is_general, 0) < 0) {
        return -1;
    }
    if (empty_u16 >= 0 &&
        _pyjit_populate_dict_empty_cfg_block(s, cfg, empty_u16, is_general, 1) < 0) {
        return -1;
    }
    if (empty_u32 >= 0 &&
        _pyjit_populate_dict_empty_cfg_block(s, cfg, empty_u32, is_general, 2) < 0) {
        return -1;
    }
#else
    (void)empty_u8;
    (void)empty_u16;
    (void)empty_u32;
#endif
    return 0;
}

int
_PyJitIntrinsic_EmitDictSetItemCfg(const _PyJitCfgSink *s,
                                   const _PyJitDictSetItemCfg *cfg,
                                   _PyJitRef dict_ref, _PyJitRef hash,
                                   _PyJitRef key_cmp, _PyJitRef val_ref)
{
    assert(s != NULL && s->new_block != NULL && s->set_block != NULL &&
           s->jump != NULL && s->emit_close != NULL && cfg->reload_dkv != NULL);
    int is_general = (cfg->key_mode != 0);
    int32_t fb = cfg->fallback_bid;
    _PyJitRef do_ = _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject,
                                      _PyJIT_REP_PTR, dict_ref);
    _PyJitRef dtp = _pyjit_sink_load_field(
        s, do_, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (cfg->allow_dict_subclass) {
        _PyJitRef tflags = _pyjit_sink_load_field(
            s, dtp, JIT_FIELD(Type_flags), _PyJIT_REP_I64, -1);
        _PyJitRef is_dsub = _pyjit_sink_and(
            s, _PyJIT_REP_I64, tflags,
            s->emit_const(s->ctx, _PyJIT_REP_I64,
                          (int64_t)Py_TPFLAGS_DICT_SUBCLASS));
        if (_pyjit_sink_cmp_guard_to(
                s, _PyJIT_OP_arith_Ne, is_dsub,
                s->emit_const(s->ctx, _PyJIT_REP_I64, 0), fb) < 0) {
            return -1;
        }
    }
    else {
        if (_pyjit_sink_cmp_guard_to(
                s, _PyJIT_OP_arith_Eq, dtp,
                s->emit_const(s->ctx, _PyJIT_REP_PTR,
                              (int64_t)(uintptr_t)&PyDict_Type), fb) < 0) {
            return -1;
        }
    }
    _PyJitRef wtag = _pyjit_sink_load_field(
        s, do_, JIT_FIELD(Dict_watcher_tag), _PyJIT_REP_I64, -1);
    _PyJitRef watched = _pyjit_sink_and(
        s, _PyJIT_REP_I64, wtag,
        s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)DICT_WATCHER_MASK));
    if (_pyjit_sink_cmp_guard_to(
            s, _PyJIT_OP_arith_Eq, watched,
            s->emit_const(s->ctx, _PyJIT_REP_I64, 0), fb) < 0) {
        return -1;
    }
    _PyJitRef ma_values = _pyjit_sink_load_field(
        s, do_, JIT_FIELD(Dict_values), _PyJIT_REP_PTR, -1);
    if (_pyjit_sink_cmp_guard_to(
            s, _PyJIT_OP_arith_Eq, ma_values,
            s->emit_const(s->ctx, _PyJIT_REP_PTR, 0), fb) < 0) {
        return -1;
    }
    _PyJitRef keys = _pyjit_sink_load_field(
        s, do_, JIT_FIELD(Dict_keys), _PyJIT_REP_PTR, -1);
    _PyJitRef dk_kind = _pyjit_sink_load_field(
        s, keys, JIT_FIELD(DictKeys_kind), _PyJIT_REP_I64, -1);
    int want_kind = is_general ? DICT_KEYS_GENERAL : DICT_KEYS_UNICODE;
    if (_pyjit_sink_cmp_guard_to(
            s, _PyJIT_OP_arith_Eq, dk_kind,
            s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)want_kind), fb) < 0) {
        return -1;
    }

    int32_t u16_bid = s->new_block(s->ctx, cfg->u16_cold);
    if (u16_bid < 0) {
        return -1;
    }
    int32_t u32_bid = -1;
    if (cfg->key_mode == 1) {
        u32_bid = s->new_block(s->ctx, cfg->u16_cold);
        if (u32_bid < 0) {
            return -1;
        }
    }
    int32_t ow_bid = -1;
    uint16_t ep_tpl = 0;
    if (s->alloc_tpl != NULL && s->load_tpl != NULL && s->store_tpl != NULL &&
        s->alloc_tpl(s->ctx, 1, &ep_tpl))
    {
        ow_bid = s->new_block(s->ctx, cfg->cur_cold);
        if (ow_bid < 0) {
            return -1;
        }
    }
    int32_t empty_u8 = -1, empty_u16 = -1, empty_u32 = -1;
#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
    if (cfg->allow_empty_insert) {
        empty_u8 = s->new_block(s->ctx, cfg->cur_cold);
        if (empty_u8 < 0) {
            return -1;
        }
        if (cfg->const_ko == NULL) {
            empty_u16 = s->new_block(s->ctx, cfg->u16_cold);
            if (empty_u16 < 0) {
                return -1;
            }
            if (u32_bid >= 0) {
                empty_u32 = s->new_block(s->ctx, cfg->u16_cold);
                if (empty_u32 < 0) {
                    return -1;
                }
            }
        }
    }
#endif
    int32_t p1_u8 = -1, p1_u16 = -1, p1_u32 = -1;
    if (ow_bid >= 0 && ((!is_general && cfg->const_ko == NULL) || cfg->key_mode == 1)) {
        p1_u8 = s->new_block(s->ctx, 1);
        p1_u16 = s->new_block(s->ctx, 1);
        if (p1_u8 < 0 || p1_u16 < 0) {
            return -1;
        }
        if (u32_bid >= 0) {
            p1_u32 = s->new_block(s->ctx, 1);
            if (p1_u32 < 0) {
                return -1;
            }
        }
    }

    /* Hot u8 path: 3 <= dk_log2_size <= 7 (else u16_bid). */
    _PyJitRef log2 = _pyjit_sink_load_field(
        s, keys, JIT_FIELD(DictKeys_log2_size), _PyJIT_REP_I64, -1);
    _PyJitRef log2_u8 = _pyjit_sink_sub(
        s, log2, s->emit_const(s->ctx, _PyJIT_REP_I64, 3));
    if (_pyjit_sink_cmp_guard_to(
            s, _PyJIT_OP_arith_LtU, log2_u8,
            s->emit_const(s->ctx, _PyJIT_REP_I64, 5), u16_bid) < 0) {
        return -1;
    }
    _PyJitRef size = _PyJIT_NO_REF;
    uint8_t hrep = (cfg->key_mode == 2 && cfg->const_hash == -1)
        ? _PyJIT_REP_PTR : _PyJIT_REP_I64;
    _PyJitRef bhash = _pyjit_sink_dict_bucket_hash(
        s, is_general, hrep, hash, cfg->const_hash);
    _PyJitRef slot = _pyjit_sink_pow2_mask_slot(s, log2, bhash, &size);
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef d_tmp = _PyJIT_NO_REF, k_tmp = _PyJIT_NO_REF, v_tmp = _PyJIT_NO_REF;
    if (ow_bid < 0 && cfg->take_kv && !is_general) {
        cfg->reload_dkv(cfg->cb_ctx, &d_tmp, &k_tmp, &v_tmp);
    }
    if (_pyjit_emit_dict_setitem_tail(s, cfg, keys, size, slot, key_cmp, k_tmp,
                                      val_ref, is_general, 0, empty_u8, p1_u8,
                                      ow_bid, ep_tpl, &key_disp, &val_disp) < 0) {
        return -1;
    }

    /* Sibling u16 path: 8 <= dk_log2_size <= 15 (else u32_bid or log2_fail_bid). */
    s->set_block(s->ctx, u16_bid);
    _PyJitRef ud = _PyJIT_NO_REF, uk = _PyJIT_NO_REF, uv = _PyJIT_NO_REF;
    cfg->reload_dkv(cfg->cb_ctx, &ud, &uk, &uv);
    _PyJitRef udo = _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject,
                                      _PyJIT_REP_PTR, ud);
    _PyJitRef ukeys = _pyjit_sink_load_field(
        s, udo, JIT_FIELD(Dict_keys), _PyJIT_REP_PTR, -1);
    _PyJitRef ulog2 = _pyjit_sink_load_field(
        s, ukeys, JIT_FIELD(DictKeys_log2_size), _PyJIT_REP_I64, -1);
    _PyJitRef log2_u16 = _pyjit_sink_sub(
        s, ulog2, s->emit_const(s->ctx, _PyJIT_REP_I64, 8));
    if (_pyjit_sink_cmp_guard_to(
            s, _PyJIT_OP_arith_LtU, log2_u16,
            s->emit_const(s->ctx, _PyJIT_REP_I64, 8),
            u32_bid >= 0 ? u32_bid : cfg->log2_fail_bid) < 0) {
        return -1;
    }
    _PyJitRef ukey_cmp = _PyJIT_NO_REF, uhash;
    if (cfg->key_mode == 0) {
        ukey_cmp = (cfg->const_ko != NULL)
            ? s->emit_const(s->ctx, _PyJIT_REP_PTR,
                            (int64_t)(uintptr_t)cfg->const_ko)
            : _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, uk);
        uhash = (cfg->const_hash != -1)
            ? s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)cfg->const_hash)
            : _pyjit_sink_load_field(
                  s, ukey_cmp, JIT_FIELD(Unicode_hash), _PyJIT_REP_I64, -1);
    }
    else if (cfg->key_mode == 1) {
        ukey_cmp = uk;
        uhash = (cfg->const_hash != -1)
            ? s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)cfg->const_hash)
            : _pyjit_sink_unary(s, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, uk);
    }
    else {
        ukey_cmp = uk;
        if (cfg->const_hash != -1) {
            uhash = s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)cfg->const_hash);
        }
        else {
            _PyJitRef upko = _pyjit_sink_unary(
                s, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, uk);
            uhash = _pyjit_sink_shr_v(
                s, _PyJIT_REP_PTR, upko, s->emit_const(s->ctx, _PyJIT_REP_I64, 4));
        }
    }
    _PyJitRef usize = _PyJIT_NO_REF;
    _PyJitRef ubhash = _pyjit_sink_dict_bucket_hash(
        s, is_general,
        (cfg->key_mode == 2 && cfg->const_hash == -1) ? _PyJIT_REP_PTR : _PyJIT_REP_I64,
        uhash, cfg->const_hash);
    _PyJitRef uslot = _pyjit_sink_pow2_mask_slot(s, ulog2, ubhash, &usize);
    if (_pyjit_emit_dict_setitem_tail(s, cfg, ukeys, usize, uslot, ukey_cmp, uk,
                                      uv, is_general, 1, empty_u16, p1_u16,
                                      ow_bid, ep_tpl, NULL, NULL) < 0) {
        return -1;
    }

    if (u32_bid >= 0 &&
        _pyjit_emit_dict_setitem_u32_block(s, cfg, u32_bid, empty_u32,
                                           p1_u32, ow_bid, ep_tpl) < 0) {
        return -1;
    }
    return _pyjit_populate_dict_setitem_aux_blocks(
        s, cfg, is_general, ow_bid, ep_tpl, val_disp,
        p1_u8, p1_u16, p1_u32, empty_u8, empty_u16, empty_u32);
}

/* ---- Shared Native Buffer Scalar Get/Set ---- */

int
_PyJitIntrinsic_ClassifyMemViewFormat(PyObject *obj, int req_ndim)
{
    if (obj == NULL || !Py_IS_TYPE(obj, &PyMemoryView_Type)) {
        return _PyJIT_BUF_FMT_ANY;
    }
    const PyMemoryViewObject *mv = (const PyMemoryViewObject *)obj;
    if ((mv->flags & _Py_MEMORYVIEW_RELEASED) != 0 ||
        mv->mbuf == NULL ||
        (mv->mbuf->flags & _Py_MANAGED_BUFFER_RELEASED) != 0)
    {
        return _PyJIT_BUF_FMT_ANY;
    }
    const Py_buffer *view = &mv->view;
    if (req_ndim != 0) {
        if (view->ndim != req_ndim) {
            return _PyJIT_BUF_FMT_ANY;
        }
    }
    else if (view->ndim != 1 && view->ndim != 2) {
        return _PyJIT_BUF_FMT_ANY;
    }
    if (view->suboffsets != NULL ||
        view->shape == NULL ||
        view->strides == NULL ||
        view->format == NULL ||
        view->format[0] == '\0' ||
        view->format[1] != '\0')
    {
        return _PyJIT_BUF_FMT_ANY;
    }
    switch (view->format[0]) {
        case 'd':
            return (view->itemsize == (Py_ssize_t)sizeof(double))
                ? _PyJIT_BUF_FMT_F64 : _PyJIT_BUF_FMT_ANY;
        case 'q':
#if SIZEOF_LONG == 8
        case 'l':
#endif
            return (view->itemsize == (Py_ssize_t)sizeof(int64_t))
                ? _PyJIT_BUF_FMT_I64 : _PyJIT_BUF_FMT_ANY;
        case 'i':
            return (view->itemsize == (Py_ssize_t)sizeof(int))
                ? _PyJIT_BUF_FMT_I32 : _PyJIT_BUF_FMT_ANY;
        case 'B':
            return (view->itemsize == 1)
                ? _PyJIT_BUF_FMT_U8 : _PyJIT_BUF_FMT_ANY;
        default:
            return _PyJIT_BUF_FMT_ANY;
    }
}

typedef struct {
    int scalar_fmt;
    int fmt_code;
    char mv_ch;
    char mv_alt_ch;
    uint8_t width;
} _PyJitBufScalarDesc;

static const _PyJitBufScalarDesc _PYJIT_BUF_SCALAR_FMTS[] = {
    { _PyJIT_BUF_FMT_F64, _Py_BUF_FMT_F64, 'd', 0, 8 },
#if SIZEOF_LONG == 8
    { _PyJIT_BUF_FMT_I64, _Py_BUF_FMT_I64, 'q', 'l', 8 },
#else
    { _PyJIT_BUF_FMT_I64, _Py_BUF_FMT_I64, 'q', 0, 8 },
#endif
    { _PyJIT_BUF_FMT_I32, _Py_BUF_FMT_I32, 'i', 0, 4 },
    { _PyJIT_BUF_FMT_U8,  _Py_BUF_FMT_U8,  'B', 0, 1 },
};

static inline void
_pyjit_sink_store_width(const _PyJitEmitSink *s, _PyJitRef addr,
                        _PyJitRef val, uint8_t width)
{
    if (width == 1) {
        _pyjit_sink_store8(s, addr, 0, val);
    }
    else if (width == 4) {
        _pyjit_sink_store32(s, addr, 0, val);
    }
    else {
        _pyjit_sink_store64(s, addr, 0, val);
    }
}

static int
_pyjit_sink_emit_buf_scalar_body(const _PyJitEmitSink *s,
                                 const _PyJitBufScalarDesc *d,
                                 int is_store, _PyJitRef addr, _PyJitRef val,
                                 int32_t fallback_bid, _PyJitRef *out_res)
{
    if (!is_store) {
        _PyJitRef out_w = _PyJIT_NO_REF;
        switch (d->scalar_fmt) {
            case _PyJIT_BUF_FMT_F64: {
                assert(s->emit_checked_op != NULL);
                _PyJitRef fv = _pyjit_sink_load64(s, addr, 0, _PyJIT_REP_F64);
                out_w = s->emit_checked_op(s->ctx, _PyJIT_OP_val_FloatWord,
                                           _PyJIT_REP_WORD, &fv, 1);
                if (out_w == _PyJIT_NO_REF) {
                    return -1;
                }
                break;
            }
            case _PyJIT_BUF_FMT_I64: {
                _PyJitRef qv = _pyjit_sink_load64(s, addr, 0, _PyJIT_REP_I64);
                _PyJitRef outside = _pyjit_sink_unary(
                    s, _PyJIT_OP_val_IntOutsideInline, _PyJIT_REP_BOOL, qv);
                if (_pyjit_sink_cmp_guard_to(
                        s, _PyJIT_OP_arith_Eq, outside,
                        s->emit_const(s->ctx, _PyJIT_REP_BOOL, 0),
                        fallback_bid) < 0) {
                    return -1;
                }
                out_w = _pyjit_sink_unary(
                    s, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD, qv);
                break;
            }
            case _PyJIT_BUF_FMT_I32: {
                _PyJitRef raw = _pyjit_sink_load_u32(s, addr, 0);
                _PyJitRef sb = s->emit_const(
                    s->ctx, _PyJIT_REP_I64, (int64_t)0x80000000LL);
                _PyJitRef sv = _pyjit_sink_sub(
                    s, _pyjit_sink_binop(s, _PyJIT_OP_arith_Xor,
                                         _PyJIT_REP_I64, raw, sb),
                    sb);
                out_w = _pyjit_sink_unary(
                    s, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD, sv);
                break;
            }
            case _PyJIT_BUF_FMT_U8: {
                _PyJitRef bv = _pyjit_sink_load_u8(s, addr, 0);
                out_w = _pyjit_sink_unary(
                    s, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD, bv);
                break;
            }
            default:
                Py_UNREACHABLE();
        }
        if (out_res != NULL) {
            *out_res = out_w;
        }
        return 0;
    }

    if (d->scalar_fmt == _PyJIT_BUF_FMT_F64) {
        _PyJitRef zero_f = s->emit_const(
            s->ctx, _PyJIT_REP_WORD,
            (int64_t)_PyValue_Word(PyValue_FromDouble(0.0)));
        _PyJitRef is_num = _pyjit_sink_binop(
            s, _PyJIT_OP_val_FloatOperands, _PyJIT_REP_BOOL, val, zero_f);
        if (_pyjit_sink_guard_to(s, is_num, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef fv = _pyjit_sink_unary(
            s, _PyJIT_OP_val_AsDouble, _PyJIT_REP_F64, val);
        _pyjit_sink_store_width(s, addr, fv, d->width);
        return 0;
    }

    _PyJitRef is_int = _pyjit_sink_binop(
        s, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, val, val);
    if (_pyjit_sink_guard_to(s, is_int, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef iv = _pyjit_sink_unary(
        s, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, val);
    if (d->scalar_fmt == _PyJIT_BUF_FMT_I32) {
        _PyJitRef biased = _pyjit_sink_add(
            s, iv, s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)1 << 31));
        if (_pyjit_sink_cmp_guard_to(
                s, _PyJIT_OP_arith_LtU, biased,
                s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)1 << 32),
                fallback_bid) < 0) {
            return -1;
        }
    }
    else if (d->scalar_fmt == _PyJIT_BUF_FMT_U8) {
        if (_pyjit_sink_cmp_guard_to(
                s, _PyJIT_OP_arith_LtU, iv,
                s->emit_const(s->ctx, _PyJIT_REP_I64, 256),
                fallback_bid) < 0) {
            return -1;
        }
    }
    _pyjit_sink_store_width(s, addr, iv, d->width);
    return 0;
}

int
_PyJitIntrinsic_EmitBufScalarAccessByFmt(
    const _PyJitCfgSink *s, int is_store, int is_fmt_code,
    _PyJitRef fmt_val, _PyJitRef itemsize_ref,
    _PyJitRef addr, _PyJitRef val,
    int32_t ok_bid, int16_t ok_pslot, int32_t fallback_bid)
{
    static_assert(sizeof(double) == 8 && sizeof(int) == 4 &&
                  sizeof(long long) == 8,
                  "buffer inline scalar access assumes standard scalar sizes");
    assert(s != NULL && s->new_block != NULL && s->set_block != NULL &&
           s->jump != NULL && s->alloc_tpl != NULL &&
           s->load_tpl != NULL && s->store_tpl != NULL);
    const size_t nfmts = Py_ARRAY_LENGTH(_PYJIT_BUF_SCALAR_FMTS);
    int need_itemsize = (!is_fmt_code && itemsize_ref != _PyJIT_NO_REF);
    uint16_t tpl_need = (uint16_t)(2u + (need_itemsize ? 1u : 0u) +
                                   (is_store ? 1u : 0u));
    uint16_t tpl_cur = 0;
    if (!s->alloc_tpl(s->ctx, tpl_need, &tpl_cur)) {
        s->jump(s->ctx, fallback_bid);
        return 0;
    }
    uint16_t addr_tpl = tpl_cur++;
    uint16_t fmt_tpl = tpl_cur++;
    int16_t itemsize_tpl = need_itemsize ? (int16_t)(tpl_cur++) : -1;
    int16_t val_tpl = is_store ? (int16_t)(tpl_cur++) : -1;
    s->store_tpl(s->ctx, addr_tpl, addr);
    s->store_tpl(s->ctx, fmt_tpl, fmt_val);
    if (itemsize_tpl >= 0) {
        s->store_tpl(s->ctx, (uint16_t)itemsize_tpl, itemsize_ref);
    }
    if (val_tpl >= 0) {
        s->store_tpl(s->ctx, (uint16_t)val_tpl, val);
    }

    int32_t chk_bid[Py_ARRAY_LENGTH(_PYJIT_BUF_SCALAR_FMTS)];
    chk_bid[0] = -1;
    for (size_t i = 1; i < nfmts; i++) {
        chk_bid[i] = s->new_block(s->ctx, 0);
        if (chk_bid[i] < 0) {
            return -1;
        }
    }

    for (size_t i = 0; i < nfmts; i++) {
        const _PyJitBufScalarDesc *d = &_PYJIT_BUF_SCALAR_FMTS[i];
        int32_t miss_bid = (i + 1 < nfmts) ? chk_bid[i + 1] : fallback_bid;
        _PyJitRef cur_fmt = fmt_val, cur_addr = addr;
        _PyJitRef cur_val = val, cur_isz = itemsize_ref;
        if (i > 0) {
            s->set_block(s->ctx, chk_bid[i]);
            cur_fmt = s->load_tpl(s->ctx, fmt_tpl, _PyJIT_REP_I64);
            cur_addr = s->load_tpl(s->ctx, addr_tpl, _PyJIT_REP_PTR);
            if (itemsize_tpl >= 0) {
                cur_isz = s->load_tpl(s->ctx, (uint16_t)itemsize_tpl, _PyJIT_REP_I64);
            }
            if (val_tpl >= 0) {
                cur_val = s->load_tpl(s->ctx, (uint16_t)val_tpl, _PyJIT_REP_WORD);
            }
        }

        int64_t tag = is_fmt_code ? (int64_t)d->fmt_code
                                  : (int64_t)(unsigned char)d->mv_ch;
        if (!is_fmt_code && d->mv_alt_ch != 0) {
            _PyJitRef eq0 = _pyjit_sink_eq(
                s, cur_fmt, s->emit_const(s->ctx, _PyJIT_REP_I64, tag));
            _PyJitRef eq1 = _pyjit_sink_eq(
                s, cur_fmt,
                s->emit_const(s->ctx, _PyJIT_REP_I64,
                              (int64_t)(unsigned char)d->mv_alt_ch));
            _PyJitRef matched = _pyjit_sink_or(s, _PyJIT_REP_BOOL, eq0, eq1);
            if (_pyjit_sink_guard_to(s, matched, miss_bid) < 0) {
                return -1;
            }
        }
        else if (_pyjit_sink_cmp_guard_to(
                     s, _PyJIT_OP_arith_Eq, cur_fmt,
                     s->emit_const(s->ctx, _PyJIT_REP_I64, tag),
                     miss_bid) < 0) {
            return -1;
        }

        if (!is_fmt_code && cur_isz != _PyJIT_NO_REF) {
            if (_pyjit_sink_cmp_guard_to(
                    s, _PyJIT_OP_arith_Eq, cur_isz,
                    s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)d->width),
                    fallback_bid) < 0) {
                return -1;
            }
        }
        _PyJitRef out_w = _PyJIT_NO_REF;
        if (_pyjit_sink_emit_buf_scalar_body(s, d, is_store, cur_addr, cur_val,
                                             fallback_bid, &out_w) < 0) {
            return -1;
        }
        if (!is_store && ok_pslot >= 0) {
            s->store_tpl(s->ctx, (uint16_t)ok_pslot, out_w);
        }
        s->jump(s->ctx, ok_bid);
    }
    return 0;
}

static int
_pyjit_sink_emit_mv_probe_addr(const _PyJitEmitSink *s, _PyJitRef obj_val,
                               _PyJitRef key_val, int is_2d, int need_writable,
                               _PyJitRef pre_k0, _PyJitRef pre_k1,
                               int32_t fallback_bid,
                               _PyJitRef *out_fmt_ch, _PyJitRef *out_itemsize,
                               _PyJitRef *out_addr)
{
    _PyJitRef mv = _PyJIT_NO_REF;
    if (_pyjit_sink_guard_exact_type(s, obj_val, &PyMemoryView_Type, &mv) < 0) {
        return -1;
    }
    _PyJitRef zero_i = s->emit_const(s->ctx, _PyJIT_REP_I64, 0);
    _PyJitRef zptr = s->emit_const(s->ctx, _PyJIT_REP_PTR, 0);
    _PyJitRef flags = _pyjit_sink_load_field(
        s, mv, JIT_FIELD(MemoryView_flags), _PyJIT_REP_I64, -1);
    _PyJitRef rel = _pyjit_sink_and(
        s, _PyJIT_REP_I64, flags,
        s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)_Py_MEMORYVIEW_RELEASED));
    if (_pyjit_sink_cmp_guard_to(
            s, _PyJIT_OP_arith_Eq, rel, zero_i, fallback_bid) < 0) {
        return -1;
    }
    /* Match BASE_INACCESSIBLE() in Objects/memoryobject.c: cyclic GC can
     * release the managed buffer before clearing individual view flags. */
    _PyJitRef mbuf = _pyjit_sink_load_field(
        s, mv, JIT_FIELD(MemoryView_mbuf), _PyJIT_REP_PTR, -1);
    if (_pyjit_sink_cmp_guard_to(s, _PyJIT_OP_arith_Ne, mbuf, zptr,
                                 fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef mbuf_flags = _pyjit_sink_load_field(
        s, mbuf, JIT_FIELD(ManagedBuffer_flags), _PyJIT_REP_I64, -1);
    _PyJitRef mbuf_rel = _pyjit_sink_and(
        s, _PyJIT_REP_I64, mbuf_flags,
        s->emit_const(s->ctx, _PyJIT_REP_I64,
                      (int64_t)_Py_MANAGED_BUFFER_RELEASED));
    if (_pyjit_sink_cmp_guard_to(
            s, _PyJIT_OP_arith_Eq, mbuf_rel, zero_i, fallback_bid) < 0) {
        return -1;
    }
    if (need_writable) {
        _PyJitRef ro = _pyjit_sink_load_field(
            s, mv, JIT_FIELD(MemoryView_readonly), _PyJIT_REP_I64, -1);
        if (_pyjit_sink_cmp_guard_to(
                s, _PyJIT_OP_arith_Eq, ro, zero_i, fallback_bid) < 0) {
            return -1;
        }
    }
    _PyJitRef ndim = _pyjit_sink_load_field(
        s, mv, JIT_FIELD(MemoryView_ndim), _PyJIT_REP_I64, -1);
    if (_pyjit_sink_cmp_guard_to(
            s, _PyJIT_OP_arith_Eq, ndim,
            s->emit_const(s->ctx, _PyJIT_REP_I64, is_2d ? 2 : 1),
            fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef suboff = _pyjit_sink_load_field(
        s, mv, JIT_FIELD(MemoryView_suboffsets), _PyJIT_REP_PTR, -1);
    if (_pyjit_sink_cmp_guard_to(s, _PyJIT_OP_arith_Eq, suboff, zptr,
                                 fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef fmt = _pyjit_sink_load_field(
        s, mv, JIT_FIELD(MemoryView_format), _PyJIT_REP_PTR, -1);
    if (_pyjit_sink_cmp_guard_to(s, _PyJIT_OP_arith_Ne, fmt, zptr,
                                 fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef c0 = _pyjit_sink_load_u8(s, fmt, 0);
    if (_pyjit_sink_cmp_guard_to(
            s, _PyJIT_OP_arith_Ne, c0,
            s->emit_const(s->ctx, _PyJIT_REP_I64, 0), fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef c1 = _pyjit_sink_load_u8(s, fmt, 1);
    if (_pyjit_sink_cmp_guard_to(
            s, _PyJIT_OP_arith_Eq, c1,
            s->emit_const(s->ctx, _PyJIT_REP_I64, 0), fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef itemsize = _pyjit_sink_load_field(
        s, mv, JIT_FIELD(MemoryView_itemsize), _PyJIT_REP_I64, -1);
    _PyJitRef shape = _pyjit_sink_load_field(
        s, mv, JIT_FIELD(MemoryView_shape), _PyJIT_REP_PTR, -1);
    if (_pyjit_sink_cmp_guard_to(s, _PyJIT_OP_arith_Ne, shape, zptr,
                                 fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef strides = _pyjit_sink_load_field(
        s, mv, JIT_FIELD(MemoryView_strides), _PyJIT_REP_PTR, -1);
    if (_pyjit_sink_cmp_guard_to(s, _PyJIT_OP_arith_Ne, strides, zptr,
                                 fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef buf = _pyjit_sink_load_field(
        s, mv, JIT_FIELD(MemoryView_buf), _PyJIT_REP_PTR, -1);

    if (!is_2d) {
        _PyJitRef is_int = _pyjit_sink_binop(
            s, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, key_val, key_val);
        if (_pyjit_sink_guard_to(s, is_int, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef i0 = _pyjit_sink_unary(
            s, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, key_val);
        _PyJitRef sh0 = _pyjit_sink_load64(s, shape, 0, _PyJIT_REP_I64);
        if (_pyjit_sink_cmp_guard_to(s, _PyJIT_OP_arith_LtU, i0, sh0,
                                     fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef s0 = _pyjit_sink_load64(s, strides, 0, _PyJIT_REP_I64);
        *out_addr = _pyjit_sink_addr_at(s, buf, _pyjit_sink_mul(s, i0, s0));
    }
    else {
        _PyJitRef k0 = pre_k0, k1 = pre_k1;
        if (k0 == _PyJIT_NO_REF) {
            _PyJitRef ktup = _PyJIT_NO_REF;
            if (_pyjit_sink_guard_exact_type(s, key_val, &PyTuple_Type, &ktup) < 0) {
                return -1;
            }
            _PyJitRef ksz = _pyjit_sink_load_field(
                s, ktup, JIT_FIELD(Tuple_size), _PyJIT_REP_I64, -1);
            if (_pyjit_sink_cmp_guard_to(
                    s, _PyJIT_OP_arith_Eq, ksz,
                    s->emit_const(s->ctx, _PyJIT_REP_I64, 2), fallback_bid) < 0) {
                return -1;
            }
            k0 = _pyjit_sink_load_field(
                s, ktup, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD, 0);
            k1 = _pyjit_sink_load_field(
                s, ktup, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD, 1);
        }
        _PyJitRef both = _pyjit_sink_binop(
            s, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, k0, k1);
        if (_pyjit_sink_guard_to(s, both, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef i0 = _pyjit_sink_unary(
            s, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, k0);
        _PyJitRef i1 = _pyjit_sink_unary(
            s, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, k1);
        _PyJitRef sh0 = _pyjit_sink_load64(s, shape, 0, _PyJIT_REP_I64);
        if (_pyjit_sink_cmp_guard_to(s, _PyJIT_OP_arith_LtU, i0, sh0,
                                     fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef sh1 = _pyjit_sink_load64(
            s, shape, (int64_t)sizeof(Py_ssize_t), _PyJIT_REP_I64);
        if (_pyjit_sink_cmp_guard_to(s, _PyJIT_OP_arith_LtU, i1, sh1,
                                     fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef s0 = _pyjit_sink_load64(s, strides, 0, _PyJIT_REP_I64);
        _PyJitRef s1 = _pyjit_sink_load64(
            s, strides, (int64_t)sizeof(Py_ssize_t), _PyJIT_REP_I64);
        _PyJitRef off = _pyjit_sink_add(
            s, _pyjit_sink_mul(s, i0, s0), _pyjit_sink_mul(s, i1, s1));
        *out_addr = _pyjit_sink_addr_at(s, buf, off);
    }
    *out_fmt_ch = c0;
    *out_itemsize = itemsize;
    return 0;
}

static const _PyJitBufScalarDesc *
_pyjit_find_buf_scalar_desc(int scalar_fmt)
{
    for (size_t i = 0; i < Py_ARRAY_LENGTH(_PYJIT_BUF_SCALAR_FMTS); i++) {
        if (_PYJIT_BUF_SCALAR_FMTS[i].scalar_fmt == scalar_fmt) {
            return &_PYJIT_BUF_SCALAR_FMTS[i];
        }
    }
    return NULL;
}

static int
_pyjit_sink_guard_mv_fmt(const _PyJitEmitSink *s,
                         const _PyJitBufScalarDesc *d,
                         _PyJitRef fmt_ch, _PyJitRef itemsize,
                         int32_t fallback_bid)
{
    if (d->mv_alt_ch != 0) {
        _PyJitRef eq0 = _pyjit_sink_eq(
            s, fmt_ch,
            s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)(unsigned char)d->mv_ch));
        _PyJitRef eq1 = _pyjit_sink_eq(
            s, fmt_ch,
            s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)(unsigned char)d->mv_alt_ch));
        if (_pyjit_sink_guard_to(
                s, _pyjit_sink_or(s, _PyJIT_REP_BOOL, eq0, eq1),
                fallback_bid) < 0) {
            return -1;
        }
    }
    else if (_pyjit_sink_cmp_guard_to(
                 s, _PyJIT_OP_arith_Eq, fmt_ch,
                 s->emit_const(s->ctx, _PyJIT_REP_I64,
                               (int64_t)(unsigned char)d->mv_ch),
                 fallback_bid) < 0) {
        return -1;
    }
    return _pyjit_sink_cmp_guard_to(
        s, _PyJIT_OP_arith_Eq, itemsize,
        s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)d->width),
        fallback_bid);
}

static int
emit_buffer_scalar_get_impl(
    const _PyJitEmitSink *s, int buf_kind, int scalar_fmt,
    _PyJitRef obj_val, _PyJitRef key_val,
    _PyJitRef pre_k0, _PyJitRef pre_k1,
    int32_t ok_bid, int16_t ok_pslot, int32_t fallback_bid,
    _PyJitRef *out_res)
{
    if (buf_kind == _PyJIT_BUF_KIND_BYTES ||
        buf_kind == _PyJIT_BUF_KIND_BYTEARRAY)
    {
        int is_bytes = (buf_kind == _PyJIT_BUF_KIND_BYTES);
        _PyJitRef obj = _PyJIT_NO_REF;
        if (_pyjit_sink_guard_exact_type(
                s, obj_val, is_bytes ? &PyBytes_Type : &PyByteArray_Type,
                &obj) < 0) {
            return -1;
        }
        _PyJitRef is_int = _pyjit_sink_binop(
            s, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, key_val, key_val);
        if (_pyjit_sink_guard_to(s, is_int, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef idx = _pyjit_sink_unary(
            s, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, key_val);
        _PyJitRef sz = _pyjit_sink_load_field(
            s, obj,
            is_bytes ? JIT_FIELD(Bytes_size) : JIT_FIELD(ByteArray_size),
            _PyJIT_REP_I64, -1);
        if (_pyjit_sink_cmp_guard_to(s, _PyJIT_OP_arith_LtU, idx, sz,
                                     fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef bval;
        if (is_bytes) {
            bval = _pyjit_sink_load_field_idx(
                s, obj, JIT_FIELD(Bytes_sval), _PyJIT_REP_I64, idx);
        }
        else {
            _PyJitRef start = _pyjit_sink_load_field(
                s, obj, JIT_FIELD(ByteArray_start), _PyJIT_REP_PTR, -1);
            bval = _pyjit_sink_load_u8(s, _pyjit_sink_addr_at(s, start, idx), 0);
        }
        _PyJitRef res = _pyjit_sink_unary(
            s, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD, bval);
        if (ok_bid >= 0 && s->jump != NULL) {
            if (ok_pslot >= 0) {
                s->store_tpl(s->ctx, (uint16_t)ok_pslot, res);
            }
            s->jump(s->ctx, ok_bid);
        }
        else if (out_res != NULL) {
            *out_res = res;
        }
        return 0;
    }

    int is_2d = (buf_kind == _PyJIT_BUF_KIND_MEMVIEW_2D);
    _PyJitRef fmt_ch = _PyJIT_NO_REF, itemsize = _PyJIT_NO_REF, addr = _PyJIT_NO_REF;
    if (_pyjit_sink_emit_mv_probe_addr(s, obj_val, key_val, is_2d, 0,
                                       pre_k0, pre_k1,
                                       fallback_bid, &fmt_ch, &itemsize,
                                       &addr) < 0) {
        return -1;
    }
    if (scalar_fmt == _PyJIT_BUF_FMT_ANY) {
        return _PyJitIntrinsic_EmitBufScalarAccessByFmt(
            s, 0, 0, fmt_ch, itemsize, addr, _PyJIT_NO_REF,
            ok_bid, ok_pslot, fallback_bid);
    }
    const _PyJitBufScalarDesc *d = _pyjit_find_buf_scalar_desc(scalar_fmt);
    if (d == NULL ||
        _pyjit_sink_guard_mv_fmt(s, d, fmt_ch, itemsize, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef res = _PyJIT_NO_REF;
    if (_pyjit_sink_emit_buf_scalar_body(s, d, 0, addr, _PyJIT_NO_REF,
                                         fallback_bid, &res) < 0) {
        return -1;
    }
    if (ok_bid >= 0 && s->jump != NULL) {
        if (ok_pslot >= 0) {
            s->store_tpl(s->ctx, (uint16_t)ok_pslot, res);
        }
        s->jump(s->ctx, ok_bid);
    }
    else if (out_res != NULL) {
        *out_res = res;
    }
    return 0;
}

int
_PyJitIntrinsic_EmitBufferScalarGet(
    const _PyJitEmitSink *s, int buf_kind, int scalar_fmt,
    _PyJitRef obj_val, _PyJitRef key_val,
    int32_t ok_bid, int16_t ok_pslot, int32_t fallback_bid,
    _PyJitRef *out_res)
{
    return emit_buffer_scalar_get_impl(
        s, buf_kind, scalar_fmt, obj_val, key_val,
        _PyJIT_NO_REF, _PyJIT_NO_REF, ok_bid, ok_pslot, fallback_bid, out_res);
}

int
_PyJitIntrinsic_EmitBufferScalarGet2D(
    const _PyJitEmitSink *s, int scalar_fmt,
    _PyJitRef obj_val, _PyJitRef pre_k0, _PyJitRef pre_k1,
    int32_t ok_bid, int16_t ok_pslot, int32_t fallback_bid)
{
    return emit_buffer_scalar_get_impl(
        s, _PyJIT_BUF_KIND_MEMVIEW_2D, scalar_fmt, obj_val, _PyJIT_NO_REF,
        pre_k0, pre_k1, ok_bid, ok_pslot, fallback_bid, NULL);
}

int
_PyJitIntrinsic_EmitBufferScalarSet(
    const _PyJitEmitSink *s, int buf_kind, int scalar_fmt,
    _PyJitRef obj_val, _PyJitRef key_val, _PyJitRef val_val,
    _PyJitRef pre_k0, _PyJitRef pre_k1,
    int32_t ok_bid, int32_t fallback_bid)
{
    if (buf_kind == _PyJIT_BUF_KIND_BYTEARRAY) {
        _PyJitRef obj = _PyJIT_NO_REF;
        if (_pyjit_sink_guard_exact_type(s, obj_val, &PyByteArray_Type, &obj) < 0) {
            return -1;
        }
        _PyJitRef both = _pyjit_sink_binop(
            s, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, key_val, val_val);
        if (_pyjit_sink_guard_to(s, both, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef iv = _pyjit_sink_unary(
            s, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, val_val);
        if (_pyjit_sink_cmp_guard_to(
                s, _PyJIT_OP_arith_LtU, iv,
                s->emit_const(s->ctx, _PyJIT_REP_I64, 256), fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef idx = _pyjit_sink_unary(
            s, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, key_val);
        _PyJitRef sz = _pyjit_sink_load_field(
            s, obj, JIT_FIELD(ByteArray_size), _PyJIT_REP_I64, -1);
        if (_pyjit_sink_cmp_guard_to(s, _PyJIT_OP_arith_LtU, idx, sz,
                                     fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef start = _pyjit_sink_load_field(
            s, obj, JIT_FIELD(ByteArray_start), _PyJIT_REP_PTR, -1);
        _pyjit_sink_store8(s, _pyjit_sink_addr_at(s, start, idx), 0, iv);
        if (ok_bid >= 0 && s->jump != NULL) {
            s->jump(s->ctx, ok_bid);
        }
        return 0;
    }

    int is_2d = (buf_kind == _PyJIT_BUF_KIND_MEMVIEW_2D);
    _PyJitRef fmt_ch = _PyJIT_NO_REF, itemsize = _PyJIT_NO_REF, addr = _PyJIT_NO_REF;
    if (_pyjit_sink_emit_mv_probe_addr(s, obj_val, key_val, is_2d, 1,
                                       pre_k0, pre_k1, fallback_bid,
                                       &fmt_ch, &itemsize, &addr) < 0) {
        return -1;
    }
    if (scalar_fmt == _PyJIT_BUF_FMT_ANY) {
        return _PyJitIntrinsic_EmitBufScalarAccessByFmt(
            s, 1, 0, fmt_ch, itemsize, addr, val_val, ok_bid, -1, fallback_bid);
    }
    const _PyJitBufScalarDesc *d = _pyjit_find_buf_scalar_desc(scalar_fmt);
    if (d == NULL ||
        _pyjit_sink_guard_mv_fmt(s, d, fmt_ch, itemsize, fallback_bid) < 0) {
        return -1;
    }
    if (_pyjit_sink_emit_buf_scalar_body(s, d, 1, addr, val_val,
                                         fallback_bid, NULL) < 0) {
        return -1;
    }
    if (ok_bid >= 0 && s->jump != NULL) {
        s->jump(s->ctx, ok_bid);
    }
    return 0;
}

/* ---- Shared Set Inline-Int Contains and Set Add ---- */

int
_PyJitIntrinsic_GuardNonNegInlineInt(const _PyJitEmitSink *s,
                                     _PyJitRef key_val, int32_t fail_bid,
                                     _PyJitRef *out_hash)
{
    _PyJitRef is_int = _pyjit_sink_binop(
        s, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, key_val, key_val);
    if (_pyjit_sink_guard_to(s, is_int, fail_bid) < 0) {
        return -1;
    }
    _PyJitRef hash = _pyjit_sink_unary(
        s, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, key_val);
    if (_pyjit_sink_cmp_guard_to(
            s, _PyJIT_OP_arith_Le, s->emit_const(s->ctx, _PyJIT_REP_I64, 0),
            hash, fail_bid) < 0) {
        return -1;
    }
    *out_hash = hash;
    return 0;
}

int
_PyJitIntrinsic_EmitSetContainsIntCfg(
    const _PyJitCfgSink *s, int set_known,
    _PyJitRef set_val, _PyJitRef key_val,
    int32_t yes_bid, int32_t no_bid, int32_t fallback_bid)
{
    static_assert(sizeof(setentry) == 16,
                  "set int probe assumes 16-byte setentry");
    assert(s != NULL && s->new_block != NULL && s->set_block != NULL &&
           s->branch != NULL && s->jump != NULL && s->alloc_tpl != NULL &&
           s->load_tpl != NULL && s->store_tpl != NULL);
    _PyJitRef so;
    if (set_known) {
        so = _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, set_val);
    }
    else {
        _PyJitRef pres = _pyjit_sink_unary(
            s, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, set_val);
        if (_pyjit_sink_guard_to(s, pres, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef is_obj = _pyjit_sink_unary(
            s, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, set_val);
        if (_pyjit_sink_guard_to(s, is_obj, fallback_bid) < 0) {
            return -1;
        }
        so = _pyjit_sink_unary(s, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, set_val);
        _PyJitRef tp = _pyjit_sink_load_field(
            s, so, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        _PyJitRef is_set = _pyjit_sink_eq(
            s, tp, s->emit_const(s->ctx, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)&PySet_Type));
        _PyJitRef is_fset = _pyjit_sink_eq(
            s, tp, s->emit_const(s->ctx, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)&PyFrozenSet_Type));
        if (_pyjit_sink_guard_to(
                s, _pyjit_sink_or(s, _PyJIT_REP_BOOL, is_set, is_fset),
                fallback_bid) < 0) {
            return -1;
        }
    }

    _PyJitRef hash = _PyJIT_NO_REF;
    if (_PyJitIntrinsic_GuardNonNegInlineInt(s, key_val, fallback_bid, &hash) < 0) {
        return -1;
    }

    uint16_t tpl_base = 0;
    if (!s->alloc_tpl(s->ctx, 6, &tpl_base)) {
        s->jump(s->ctx, fallback_bid);
        return 0;
    }
    int32_t miss0_bid = s->new_block(s->ctx, 0);
    int32_t probe1_bid = s->new_block(s->ctx, 0);
    int32_t miss1_bid = s->new_block(s->ctx, 0);
    if (miss0_bid < 0 || probe1_bid < 0 || miss1_bid < 0) {
        return -1;
    }

    _PyJitRef mask = _pyjit_sink_load_field(
        s, so, JIT_FIELD(Set_mask), _PyJIT_REP_I64, -1);
    _PyJitRef table = _pyjit_sink_load_field(
        s, so, JIT_FIELD(Set_table), _PyJIT_REP_PTR, -1);
    _PyJitRef idx = _pyjit_sink_and(
        s, _PyJIT_REP_I64, _pyjit_sink_mix_hash(s, _PyJIT_REP_I64, hash), mask);
    _PyJitRef ep0 = _PyJitIntrinsic_EmitSetEntryPtr(s, table, idx);
    _PyJitRef ekey0 = _pyjit_sink_load_field(
        s, ep0, JIT_FIELD(SetEntry_key), _PyJIT_REP_WORD, -1);

    uint16_t key_tpl = tpl_base;
    uint16_t hash_tpl = (uint16_t)(tpl_base + 1u);
    uint16_t mask_tpl = (uint16_t)(tpl_base + 2u);
    uint16_t idx_tpl = (uint16_t)(tpl_base + 3u);
    uint16_t ep0_tpl = (uint16_t)(tpl_base + 4u);
    uint16_t ekey_tpl = (uint16_t)(tpl_base + 5u);
    s->store_tpl(s->ctx, key_tpl, key_val);
    s->store_tpl(s->ctx, hash_tpl, hash);
    s->store_tpl(s->ctx, mask_tpl, mask);
    s->store_tpl(s->ctx, idx_tpl, idx);
    s->store_tpl(s->ctx, ep0_tpl, ep0);
    s->store_tpl(s->ctx, ekey_tpl, ekey0);

    _PyJitRef hit0 = _pyjit_sink_eq(s, ekey0, key_val);
    s->branch(s->ctx, hit0, yes_bid, miss0_bid);

    /* Probe 0 miss: empty -> no_bid, else probe 1. */
    s->set_block(s->ctx, miss0_bid);
    _PyJitRef mk0 = s->load_tpl(s->ctx, ekey_tpl, _PyJIT_REP_WORD);
    _PyJitRef is_empty0 = _pyjit_sink_eq(
        s, mk0, s->emit_const(s->ctx, _PyJIT_REP_WORD, 0));
    s->branch(s->ctx, is_empty0, no_bid, probe1_bid);

    /* Probe 1: require _PySET_LINEAR_PROBES >= 1, idx + _PySET_LINEAR_PROBES <= mask,
     * and ehash0 != hash (so True/1.0 bail to C). */
    static_assert(_PySET_LINEAR_PROBES >= 0,
                  "_PySET_LINEAR_PROBES must be non-negative");
    s->set_block(s->ctx, probe1_bid);
#if _PySET_LINEAR_PROBES >= 1
    _PyJitRef p_idx = s->load_tpl(s->ctx, idx_tpl, _PyJIT_REP_I64);
    _PyJitRef p_mask = s->load_tpl(s->ctx, mask_tpl, _PyJIT_REP_I64);
    _PyJitRef idx_lin = _pyjit_sink_add(
        s, p_idx, s->emit_const(s->ctx, _PyJIT_REP_I64, _PySET_LINEAR_PROBES));
    if (_pyjit_sink_cmp_guard_to(s, _PyJIT_OP_arith_Le, idx_lin, p_mask,
                                 fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef p_ep0 = s->load_tpl(s->ctx, ep0_tpl, _PyJIT_REP_PTR);
    _PyJitRef p_hash = s->load_tpl(s->ctx, hash_tpl, _PyJIT_REP_I64);
    _PyJitRef ehash0 = _pyjit_sink_load_field(
        s, p_ep0, JIT_FIELD(SetEntry_hash), _PyJIT_REP_I64, -1);
    if (_pyjit_sink_cmp_guard_to(s, _PyJIT_OP_arith_Ne, ehash0, p_hash,
                                 fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ep1 = _pyjit_sink_addr_at(
        s, p_ep0, s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)sizeof(setentry)));
    _PyJitRef ekey1 = _pyjit_sink_load_field(
        s, ep1, JIT_FIELD(SetEntry_key), _PyJIT_REP_WORD, -1);
    s->store_tpl(s->ctx, ekey_tpl, ekey1);
    _PyJitRef p_key = s->load_tpl(s->ctx, key_tpl, _PyJIT_REP_WORD);
    _PyJitRef hit1 = _pyjit_sink_eq(s, ekey1, p_key);
    s->branch(s->ctx, hit1, yes_bid, miss1_bid);
#else
    s->jump(s->ctx, fallback_bid);
#endif

    /* Probe 1 miss: empty -> no_bid, else fallback_bid. */
    s->set_block(s->ctx, miss1_bid);
    _PyJitRef mk1 = s->load_tpl(s->ctx, ekey_tpl, _PyJIT_REP_WORD);
    _PyJitRef is_empty1 = _pyjit_sink_eq(
        s, mk1, s->emit_const(s->ctx, _PyJIT_REP_WORD, 0));
    s->branch(s->ctx, is_empty1, no_bid, fallback_bid);
    return 0;
}

int
_PyJitIntrinsic_EmitSetAdd(const _PyJitEmitSink *s, int is_int51,
                           _PyJitRef set_val, _PyJitRef key_val,
                           _PyJitRef *out_res)
{
    _PyJitRef so = _PyJIT_NO_REF;
    if (_pyjit_sink_guard_exact_type(s, set_val, &PySet_Type, &so) < 0) {
        return -1;
    }
    _PyJitRef hash = _PyJIT_NO_REF;
    if (is_int51) {
        if (_PyJitIntrinsic_GuardNonNegInlineInt(s, key_val, -1, &hash) < 0) {
            return -1;
        }
    }
    else {
        _PyJitRef ko = _PyJIT_NO_REF;
        if (_pyjit_sink_guard_exact_type(s, key_val, &PyUnicode_Type, &ko) < 0) {
            return -1;
        }
        hash = _pyjit_sink_load_field(
            s, ko, JIT_FIELD(Unicode_hash), _PyJIT_REP_SIZE, -1);
        if (_pyjit_sink_guard_ne(
                s, hash, s->emit_const(s->ctx, _PyJIT_REP_I64, -1)) < 0) {
            return -1;
        }
    }
    _PyJitRef mask = _pyjit_sink_load_field(
        s, so, JIT_FIELD(Set_mask), _PyJIT_REP_I64, -1);
    _PyJitRef table = _pyjit_sink_load_field(
        s, so, JIT_FIELD(Set_table), _PyJIT_REP_PTR, -1);
    _PyJitRef idx = _pyjit_sink_and(
        s, _PyJIT_REP_I64, mask,
        _pyjit_sink_mix_hash(s, is_int51 ? _PyJIT_REP_I64 : _PyJIT_REP_SIZE, hash));
    _PyJitRef ep0 = _PyJitIntrinsic_EmitSetEntryPtr(s, table, idx);
    _PyJitRef ekey0 = _pyjit_sink_load_field(
        s, ep0, JIT_FIELD(SetEntry_key), _PyJIT_REP_WORD, -1);
    if (_pyjit_sink_guard_eq(
            s, ekey0, s->emit_const(s->ctx, _PyJIT_REP_WORD, 0)) < 0) {
        return -1;
    }
    if (_PyJitIntrinsic_EmitSetAddCommitEmpty(
            s, 0, is_int51, so, mask, ep0, hash, key_val) < 0) {
        return -1;
    }
    *out_res = s->emit_const(s->ctx, _PyJIT_REP_WORD,
                             (int64_t)_PyValue_Word(PyValue_None));
    return 0;
}
