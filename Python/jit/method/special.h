/* Private definitions shared between Python/method_special_containers.c and
 * Python/method_special_calls.c. */

#ifndef Py_METHOD_SPECIAL_INTERNAL_H
#define Py_METHOD_SPECIAL_INTERNAL_H

#include "expand.h"
#include "jit_intrinsic_emit.h"

#ifdef _PY_JIT_SUPPORTED

typedef struct {
    MJBlockEmit *be;
    int32_t fallback_bid;
} MJIntrinsicSinkCtx;

static inline _PyJitRef
mj_sink_emit_op(void *ctx, uint16_t op, uint8_t rep, uint16_t field,
                int64_t imm, const _PyJitRef *args, int nargs)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    return _PyMethodJit_BeEmitOp(sc->be, op, rep, field, imm, args, nargs);
}

static inline _PyJitRef
mj_sink_emit_const(void *ctx, uint8_t rep, int64_t val)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    return _PyMethodJit_BeConst(sc->be, rep, val);
}

static inline int
mj_sink_emit_guard(void *ctx, _PyJitRef cond)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    return _PyMethodJit_BeEmitGuard(sc->be, cond, sc->fallback_bid);
}

static inline _PyJitRef
mj_sink_emit_dup(void *ctx, _PyJitRef val)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    return _PyMethodJit_BeDup(sc->be, val);
}

static inline _PyJitRef
mj_sink_emit_load_owned(void *ctx, _PyJitRef base_ptr, int64_t byte_off)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    return _PyMethodJit_BeLoadAtOff(sc->be, base_ptr, byte_off, _PyJIT_REP_WORD);
}

static inline void
mj_sink_emit_store_owned(void *ctx, _PyJitRef base_ptr, int64_t byte_off,
                         _PyJitRef owned_val)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    _PyMethodJit_BeStoreAtOff(sc->be, base_ptr, byte_off, owned_val);
}

static inline _PyJitEmitSink
mj_make_intrinsic_sink(MJIntrinsicSinkCtx *sctx)
{
    return (_PyJitEmitSink){
        .ctx = sctx,
        .emit_op = mj_sink_emit_op,
        .emit_const = mj_sink_emit_const,
        .emit_guard = mj_sink_emit_guard,
        .emit_dup = mj_sink_emit_dup,
        .emit_load_owned = mj_sink_emit_load_owned,
        .emit_store_owned = mj_sink_emit_store_owned,
    };
}

/* ---- Unified site operand helpers for outer and inlined frames --------- */

static inline _PyJitRef
site_load_slot(const MJInlineSite *site, MJBlockEmit *be, int slot)
{
    return site->ic != NULL
        ? _PyMethodInline_LoadVSlotFresh(site->ic, be, slot)
        : _PyMethodJit_BeLoadHome(be, slot);
}

static inline uint8_t
site_needs_drain(const MJInlineSite *site, uint16_t call_op)
{
    return site->ic != NULL ? 0 : (uint8_t)_PyMethodPlan_NeedsDrainAfter(call_op);
}

static inline int
site_find_src_slot(const MJInlineSite *site, int src_idx)
{
    _PyIRWord word = site->words[site->word_idx];
    const _PyIRFormat *fmt = _PyIR_FormatOf(site->handler);
    uint16_t fields[4] = {
        (uint16_t)IR_A(word), (uint16_t)IR_B(word),
        (uint16_t)IR_C(word), (uint16_t)IR_D(word),
    };
    uint8_t want = (uint8_t)(_PyIR_ROLE_SRC + src_idx);
    for (int f = 0; f < 4; f++) {
        if (fmt->roles[f] == want) {
            return (int)fields[f];
        }
    }
    return -1;
}

static inline int16_t
special_alloc_tpl(MJMethod *m, uint16_t *next_slot)
{
    int16_t s = (int16_t)(*next_slot)++;
    if (*next_slot > m->max_tpl_slots) {
        m->max_tpl_slots = *next_slot;
    }
    return s;
}

static inline _PyJitRef
be_ptr_at_indexed_off(MJBlockEmit *be, _PyJitRef base, _PyJitRef idx,
                      int shift, int64_t disp)
{
    _PyJitRef scaled = idx;
    if (shift != 0) {
        scaled = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Shl, _PyJIT_REP_I64,
            idx, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, shift));
    }
    _PyJitRef off = scaled;
    if (disp != 0) {
        off = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Add, _PyJIT_REP_I64,
            scaled, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, disp));
    }
    return _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_obj_AddressAt,
                                    _PyJIT_REP_PTR, base, off);
}

/* Sign-extended u16 (log2 8..15) or u32 (log2 16..31) dict entry index at
 * keys + idx_disp + (slot << idx_shift), returning idx_shift (1 or 2) via
 * *out_shift.  The 32-bit load is always in-bounds because dk_entries
 * (>= 170 * 16B) immediately follows dk_indices. */
static inline _PyJitRef
be_load_dict_wide_index(MJBlockEmit *be, _PyJitRef keys, _PyJitRef log2,
                        _PyJitRef slot, int64_t idx_disp, _PyJitRef *out_shift)
{
    _PyJitRef is_u32 = be_arith_i64(
        be, _PyJIT_OP_arith_Shr, log2,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 4));
    _PyJitRef idx_shift = be_arith_i64(
        be, _PyJIT_OP_arith_Add, is_u32,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    *out_shift = idx_shift;
    _PyJitRef slot_bytes = be_arith_i64(be, _PyJIT_OP_arith_Shl, slot, idx_shift);
    _PyJitRef ix_ptr = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, keys, slot_bytes);
    _PyJitRef raw = _PyMethodJit_BeLoadU32At(be, ix_ptr, idx_disp);
    _PyJitRef bit16 = be_arith_i64(
        be, _PyJIT_OP_arith_And, log2,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 16));
    _PyJitRef shift_bits = be_arith_i64(
        be, _PyJIT_OP_arith_Sub,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 48), bit16);
    _PyJitRef hi = be_arith_i64(be, _PyJIT_OP_arith_Shl, raw, shift_bits);
    return be_arith_i64(be, _PyJIT_OP_arith_Shr, hi, shift_bits);
}

static inline _PyJitRef
be_test_bit_in_mask(MJBlockEmit *be, _PyJitRef bit_idx, _PyJitRef mask_ref)
{
    _PyJitRef shifted = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Shr, _PyJIT_REP_I64, mask_ref, bit_idx);
    _PyJitRef lsb = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
        shifted, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    return _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        lsb, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
}

static inline _PyJitRef
be_test_bit_in_mask128(MJBlockEmit *be, _PyJitRef ch,
                       uint64_t mask0, uint64_t mask1)
{
    _PyJitRef is_hi = be_arith_i64(
        be, _PyJIT_OP_arith_Shr, ch, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 6));
    _PyJitRef sel = be_arith_i64(
        be, _PyJIT_OP_arith_Sub, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), is_hi);
    _PyJitRef diff = be_arith_i64(
        be, _PyJIT_OP_arith_And,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)(mask0 ^ mask1)), sel);
    _PyJitRef mask = be_arith_i64(
        be, _PyJIT_OP_arith_Xor,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)mask0), diff);
    _PyJitRef shift = be_arith_i64(
        be, _PyJIT_OP_arith_And, ch, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 63));
    return be_test_bit_in_mask(be, shift, mask);
}

/* ---- Dict Probe-0 shared descriptor ------------------------------------ */

typedef enum {
    MJ_DICT_OP_GET = 0,
    MJ_DICT_OP_CONTAINS = 1,
    MJ_DICT_OP_STORE = 2,
} MJDictOpKind;

typedef enum {
    MJ_DKEY_UNSUPPORTED = 0,
    MJ_DKEY_DYNAMIC = 1,
    MJ_DKEY_CONST_STR = 2,
    MJ_DKEY_CONST_INT = 3,
    MJ_DKEY_CONST_PTR = 4,
} MJDictKeyKind;

typedef struct {
    const MJInlineSite *site;
    MJDictOpKind op_kind;
    int dict_slot;
    int key_slot;
    int val_slot;
    int32_t hit_bid;
    int16_t hit_pslot;
    int32_t empty_bid;
    int32_t fallback_bid;
    MJFramePhase phase;
} MJDictProbeSpec;

/* ---- Cross-TU declarations: method_special_containers.c ---------------- */

extern int _PyMethodSpecial_ResolveConstOrHintWord(const MJInlineSite *site,
                                                   const MJBlockEmit *be,
                                                   _PyJitRef ref, int slot,
                                                   int64_t *out_word,
                                                   int *out_from_hint,
                                                   int *out_hint_builtin);
extern int _PyMethodSpecial_EmitBakedHintGuard(MJBlockEmit *be,
                                               _PyJitRef val_ref,
                                               int64_t hint_word,
                                               int is_builtin,
                                               int need_cell_guard,
                                               int32_t fallback_bid);
extern int _PyMethodSpecial_EmitListAppendStore(MJBlockEmit *be, _PyJitRef lo,
                                                _PyJitRef item, int dup_item,
                                                int32_t grow_bid);
extern MJDictKeyKind _PyMethodSpecial_DictClassifyKey(const MJBlockEmit *be,
                                                      _PyJitRef key_ref,
                                                      PyObject **out_ko,
                                                      Py_hash_t *out_hash);
extern int _PyMethodSpecial_EmitDictProbe0(MJBlockEmit *be,
                                           const MJDictProbeSpec *spec,
                                           _PyJitRef dict_ref,
                                           _PyJitRef key_ref,
                                           _PyJitRef val_ref,
                                           MJDictKeyKind kkind,
                                           PyObject *const_ko,
                                           Py_hash_t const_hash);
extern int _PyMethodSpecial_ExtractConstCompactAscii(const MJBlockEmit *be,
                                                     _PyJitRef ref,
                                                     PyObject **out_obj,
                                                     Py_ssize_t *out_len,
                                                     uint8_t *out_ch0,
                                                     Py_hash_t *out_hash);
extern int _PyMethodSpecial_ExpandUnpackSeq(MJMethod *m, uint32_t w,
                                            int is_list);
extern int _PyMethodSpecial_ExpandUnpackGeneric(MJMethod *m, uint32_t w,
                                                int32_t entry_bid,
                                                uint8_t force_cold,
                                                int32_t due_bid);
extern int _PyMethodSpecial_ExpandBinaryGeneric(MJMethod *m, uint32_t w,
                                                int is_add, int32_t entry_bid,
                                                uint8_t force_cold,
                                                int32_t due_bid);
extern int _PyMethodSpecial_TryInlineContainerCases(const MJInlineSite *site,
                                                    uint16_t *next_slot,
                                                    MJBlockEmit *be,
                                                    uint16_t call_op,
                                                    const _PyJitRef *args,
                                                    int nargs, int ncases,
                                                    const int32_t *succ,
                                                    const int16_t *pslot);

#endif  /* _PY_JIT_SUPPORTED */
#endif  /* !Py_METHOD_SPECIAL_INTERNAL_H */
