/*
 * Shared inline IR builders, sink adapters, and cross-TU prototypes for the
 * Method JIT specializers (special_alloc.c, special_attr.c, special_calls.c,
 * special_containers.c, special_intrinsics.c).
 *
 * Callers must check or reserve template-slot and guard budgets before emitting
 * speculative fast paths so bailout edges and slow fallbacks never overflow
 * MJ_EBB_MAX_TPL or MJ_MAX_BLOCK_GUARDS.
 */

#ifndef Py_JIT_METHOD_SPECIAL_H
#define Py_JIT_METHOD_SPECIAL_H

#include "expand.h"
#include "jit_intrinsic_emit.h"

#ifdef _PY_JIT_SUPPORTED

/* Bounds-checked tpl_slot range allocator: allocates `count` contiguous
 * template slots iff `*next_slot + count <= MJ_EBB_MAX_TPL`, updating
 * `m->max_tpl_slots` and writing the base index to `*out_base`.
 * Returns 1 on success, 0 on overflow (leaving `*next_slot` unchanged). */
static inline int
special_try_alloc_tpl(MJMethod *m, uint16_t *next_slot, uint16_t count,
                      uint16_t *out_base)
{
    if ((uint32_t)(*next_slot) + (uint32_t)count > (uint32_t)MJ_EBB_MAX_TPL) {
        return 0;
    }
    uint16_t base = *next_slot;
    *next_slot = (uint16_t)(base + count);
    if (*next_slot > m->max_tpl_slots) {
        m->max_tpl_slots = *next_slot;
    }
    if (out_base != NULL) {
        *out_base = base;
    }
    return 1;
}

typedef struct {
    MJBlockEmit *be;
    int32_t fallback_bid;
    uint16_t *next_slot;
    uint8_t close_inlined;
} MJIntrinsicSinkCtx;

static inline _PyJitRef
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
    _PyMethodJit_BeStoreOwnedAtOff(sc->be, base_ptr, byte_off, owned_val);
}

static inline int
mj_sink_emit_close(void *ctx, _PyJitRef owned_val)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    _PyMethodJit_BeCloseEx(sc->be, owned_val, sc->close_inlined != 0);
    return sc->be->m->failed ? -1 : 0;
}

static inline _PyJitRef
mj_sink_emit_checked_op(void *ctx, uint16_t op, uint8_t rep,
                        const _PyJitRef *args, int nargs)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    return be_emit_checked_op(sc->be, op, rep, args, nargs, sc->fallback_bid);
}

static inline int
mj_sink_emit_guard_to(void *ctx, _PyJitRef cond, int32_t fail_bid)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    return _PyMethodJit_BeEmitGuard(sc->be, cond, fail_bid);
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
        .emit_close = mj_sink_emit_close,
        .emit_checked_op = mj_sink_emit_checked_op,
        .emit_guard_to = mj_sink_emit_guard_to,
    };
}

static inline int32_t
mj_sink_new_block(void *ctx, int is_cold)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    return _PyMethodJit_NewBlock(sc->be->m, -1, (uint8_t)(is_cold != 0));
}

static inline void
mj_sink_set_block(void *ctx, int32_t bid)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    _PyMethodJit_BeInit(sc->be, sc->be->m, bid, sc->be->py_word,
                        sc->be->frame_phase, NULL);
}

static inline void
mj_sink_branch(void *ctx, _PyJitRef cond, int32_t true_bid, int32_t false_bid)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    MJBlock *b = be_block(sc->be);
    b->term = MJ_TERM_BRANCH;
    b->u.branch.cond = cond;
    b->succ[0] = true_bid;
    b->succ[1] = false_bid;
}

static inline void
mj_sink_jump(void *ctx, int32_t target_bid)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    MJBlock *b = be_block(sc->be);
    b->term = MJ_TERM_JUMP;
    b->succ[0] = target_bid;
}

static inline int
mj_sink_alloc_tpl(void *ctx, uint16_t count, uint16_t *out_base)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    if (sc->next_slot == NULL) {
        return 0;
    }
    return special_try_alloc_tpl(sc->be->m, sc->next_slot, count, out_base);
}

static inline _PyJitRef
mj_sink_load_tpl(void *ctx, uint16_t slot, uint8_t rep)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    return _PyMethodJit_BeLoadTpl(sc->be, slot, rep);
}

static inline void
mj_sink_store_tpl(void *ctx, uint16_t slot, _PyJitRef val)
{
    MJIntrinsicSinkCtx *sc = (MJIntrinsicSinkCtx *)ctx;
    _PyMethodJit_BeStoreTpl(sc->be, slot, val);
}

static inline _PyJitCfgSink
mj_make_cfg_sink(MJIntrinsicSinkCtx *sctx)
{
    _PyJitCfgSink s = mj_make_intrinsic_sink(sctx);
    s.new_block = mj_sink_new_block;
    s.set_block = mj_sink_set_block;
    s.branch = mj_sink_branch;
    s.jump = mj_sink_jump;
    s.alloc_tpl = mj_sink_alloc_tpl;
    s.load_tpl = mj_sink_load_tpl;
    s.store_tpl = mj_sink_store_tpl;
    return s;
}

/* ---- Unified site operand helpers for outer and inlined frames ---- */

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

static inline void
be_store_field(MJBlockEmit *be, _PyJitRef obj, uint16_t field,
               int64_t imm, _PyJitRef val)
{
    _PyJitRef sa[2] = {obj, val};
    (void)_PyMethodJit_BeEmitOp(
        be, _PyJIT_OP_obj_StoreField, _PyJIT_REP_NONE, field, imm, sa, 2);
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
#ifdef WORDS_BIGENDIAN
#  error "be_load_dict_wide_index assumes little-endian 32-bit loads for 16-bit indices"
#endif
    static_assert(sizeof(int16_t) == 2 && sizeof(int32_t) == 4,
                  "be_load_dict_wide_index assumes 16-bit/32-bit dict indices");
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

static inline int
be_guard_inline_i64(MJBlockEmit *be, _PyJitRef iv, int32_t fail_bid)
{
    _PyJitRef outside = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IntOutsideInline, _PyJIT_REP_BOOL, iv);
    return be_guard_cmp(be, _PyJIT_OP_arith_Eq, outside,
                        _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0),
                        fail_bid);
}

static inline int
be_guard_box_inline_i64(MJBlockEmit *be, _PyJitRef iv, int32_t fail_bid,
                        _PyJitRef *out_word)
{
    if (be_guard_inline_i64(be, iv, fail_bid) < 0) {
        return -1;
    }
    *out_word = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD, iv);
    return 0;
}

static inline _PyJitRef
be_sign_extend_u32_to_i64(MJBlockEmit *be, _PyJitRef u32)
{
    _PyJitRef sign_bit = _PyMethodJit_BeConst(
        be, _PyJIT_REP_I64, (int64_t)0x80000000LL);
    _PyJitRef xored = be_arith_i64(be, _PyJIT_OP_arith_Xor, u32, sign_bit);
    return be_arith_i64(be, _PyJIT_OP_arith_Sub, xored, sign_bit);
}

/* ---- Profile-directed container specialization planning ---- */

typedef enum {
    MJ_CKEY_NONE = 0,         /* Decline inline fast path (e.g. KEY_OTHER only) */
    MJ_CKEY_STR = 1,          /* Monomorphic exact str key */
    MJ_CKEY_INT51 = 2,        /* Monomorphic inline int51 (!= -1) key */
    MJ_CKEY_PTR = 3,          /* Monomorphic PyObject_GenericHash pointer key */
    MJ_CKEY_POLY_STR_INT = 4, /* Unobserved or polymorphic str + int51 */
} MJContainerKeyPlan;

typedef enum {
    MJ_CDICT_W_U8 = 0,        /* Primary hot probe width: u8 (log2 3..7) */
    MJ_CDICT_W_U16 = 1,       /* Primary hot probe width: u16 (log2 8..15) */
    MJ_CDICT_W_U32 = 2,       /* Primary hot probe width: u32 (log2 16..31) */
} MJContainerDictWidth;

typedef enum {
    MJ_CDICT_DK_ANY = 0,      /* Primary UNICODE + cold GENERAL fallback */
    MJ_CDICT_DK_UNICODE = 1,  /* Monomorphic DICT_KEYS_UNICODE only */
    MJ_CDICT_DK_GENERAL = 2,  /* Monomorphic DICT_KEYS_GENERAL only */
    MJ_CDICT_DK_SPLIT = 3,    /* Split dict only -> decline combined fast path */
} MJContainerDictLayout;

typedef enum {
    MJ_COP_DICT_GET = 0,
    MJ_COP_DICT_CONTAINS = 1,
    MJ_COP_DICT_STORE = 2,
    MJ_COP_SET_ADD = 3,
    MJ_COP_SET_CONTAINS = 4,
    MJ_COP_DICT_ITER = 5,
} MJContainerOpKind;

typedef struct {
    uint32_t raw_bits;        /* Accumulated _Py_FB_CSHAPE_* bits (0 if unobserved) */
    uint8_t key_mask;         /* _Py_FB_CSHAPE_KEY_* subset */
    uint8_t idx_mask;         /* (_Py_FB_CSHAPE_IDX_* >> 4): 1=u8, 2=u16, 4=u32 */
    uint8_t dk_mask;          /* (_Py_FB_CSHAPE_DK_* >> 7): 1=uni, 2=gen, 4=split */
    uint8_t in_loop;          /* 1 when site sits inside a loop */
    uint8_t is_cold;          /* 1 when current block is already cold */
    uint8_t op_kind;          /* MJContainerOpKind */
} MJContainerShape;

typedef struct {
    MJContainerKeyPlan key_plan;
    MJContainerDictWidth hot_width;   /* Primary inline dict index width */
    MJContainerDictLayout dk_layout;  /* Dominant dict-keys layout */
    uint8_t emit_u16_sibling;         /* 1 to emit secondary u16 block */
    uint8_t u16_cold;                 /* 1 if secondary u16 block is cold */
    uint8_t emit_u32_sibling;         /* 1 to emit out-of-line u32 block */
    uint8_t u32_cold;                 /* 1 if out-of-line u32 block is cold */
    uint8_t emit_probe1;              /* 1 to emit probe-1 collision block */
    uint8_t probe1_cold;              /* 1 if probe-1 block is cold */
    uint8_t emit_ptr_cold;            /* 1 to emit cold generic-hash ptr branch */
    uint8_t secondary_cold;           /* 1 if secondary key branch is cold */
} MJContainerPlan;

/* ---- Dict Probe-0 shared descriptor ---- */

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
    MJ_DKEY_KNOWN_INT = 5,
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
    uint8_t use_tpl_slots;
    uint8_t take_kv;
    uint8_t allow_empty_insert;
    uint8_t allow_dict_subclass;
    const _PyFbHeader *fb;
    uint16_t *next_slot;
} MJDictProbeSpec;

/* Explicit disposition of the displaced value on a guarded dict overwrite
 * (shared contract across AttrWrite.Hint, materialized __dict__ writes,
 * and fixed-key dict helpers). */
typedef enum {
    MJ_DICT_OLD_RETURN_OWNED = 0,
    MJ_DICT_OLD_CLOSE = 1,
    MJ_DICT_OLD_CLOSE_NODRAIN = 2,
} MJDictOldValueAction;

extern int _PyMethodSpecial_GuardDictExactUnwatched(MJBlockEmit *be,
                                                    _PyJitRef dict_ptr,
                                                    int32_t fail_bid);
extern int _PyMethodSpecial_GuardObjFlagBits(MJBlockEmit *be,
                                             _PyJitRef obj_ptr,
                                             uint16_t field, int64_t mask,
                                             uint16_t cmp_op,
                                             int32_t fail_bid);
extern _PyJitRef _PyMethodSpecial_EmitObjHasGcFlag(MJBlockEmit *be,
                                                   _PyJitRef obj_ptr);
extern int _PyMethodSpecial_GuardDictStoreTracked(MJBlockEmit *be,
                                                  _PyJitRef dict_ptr,
                                                  _PyJitRef val_ref,
                                                  int val_is_known_obj,
                                                  int32_t ok_bid,
                                                  int32_t untracked_bid);
extern void _PyMethodSpecial_DisposeDictOldValue(MJBlockEmit *be,
                                                 _PyJitRef old_val,
                                                 MJDictOldValueAction action,
                                                 int16_t out_pslot);
extern void _PyMethodSpecial_EmitDictOverwriteAt(MJBlockEmit *be,
                                                 _PyJitRef slot_addr,
                                                 int64_t disp,
                                                 _PyJitRef new_val_borrowed,
                                                 MJDictOldValueAction old_action,
                                                 int16_t old_pslot);

/* ---- Cross-TU declarations (special_containers.c) ---- */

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
                                                    const _PyFbHeader *fh,
                                                    const int32_t *succ,
                                                    const int16_t *pslot);

/* ---- Cross-TU declarations (special_alloc.c) ---- */

extern int _PyMethodSpecial_TryInlineAllocTuple(const MJInlineSite *site,
                                                MJBlockEmit *be,
                                                const _PyJitRef *args,
                                                int32_t ok_bid,
                                                int16_t ok_pslot,
                                                int32_t err_bid);
extern int _PyMethodSpecial_TryInlineBuildList(const MJInlineSite *site,
                                               uint16_t *next_slot,
                                               MJBlockEmit *be,
                                               const _PyJitRef *args,
                                               int32_t ok_bid,
                                               int16_t ok_pslot,
                                               int32_t err_bid);
extern int _PyMethodSpecial_TryInlineBuildMapEmpty(const MJInlineSite *site,
                                                   MJBlockEmit *be,
                                                   const _PyJitRef *args,
                                                   int32_t ok_bid,
                                                   int16_t ok_pslot,
                                                   int32_t err_bid);
extern int _PyMethodSpecial_TryInlineAllocSetEmpty(const MJInlineSite *site,
                                                   MJBlockEmit *be,
                                                   uint16_t call_op,
                                                   const _PyJitRef *args,
                                                   int32_t ok_bid,
                                                   int16_t ok_pslot,
                                                   int32_t err_bid);
extern int _PyMethodSpecial_TryInlineConcatText(const MJInlineSite *site,
                                                uint16_t *next_slot,
                                                MJBlockEmit *be,
                                                const _PyJitRef *args,
                                                int32_t ok_bid,
                                                int16_t ok_pslot,
                                                int32_t err_bid);

/* ---- L1 type-cache probe and attribute/method PIC (special_attr.c) ---- */

typedef struct {
    int obj_slot;             /* Frame/tpl slot for reloading tp on way 1..WAYS-1 */
    int tp_reload_kind;       /* 0 = AsObject(slot)->ob_type, 1 = AsObject(slot), 2 = tpl PTR */
    int name_slot;            /* Frame/tpl slot for dynamic exact-str name when `name == NULL` */
    _PyJitRef dyn_name_ptr;   /* Pre-extracted AsObject(name) in `be` when `name == NULL` */
    int64_t slot_guard_off;   /* If > 0: guard *(tp + slot_guard_off) == slot_guard_fn */
    uintptr_t slot_guard_fn;  /* Expected tp_value.{getattro,setattro} pointer */
    int use_generic_getattro_flag; /* If 1: guard (tp->_tp_attr_flags & _Py_TPATTR_GENERIC_GETATTRO) != 0 */
    int32_t non_generic_bid;  /* Miss target for slot_guard_off / generic_getattro check */
    int32_t fallback_bid;     /* Miss target for L1 lookup / version==0 / l1==NULL */
    int want_meta;            /* Populate out->meta_slot with u8 set->meta[w] */
    int want_val;             /* Populate out->val_slot with WORD set->value_bits[w] */
    int want_val_ptr;         /* Populate out->val_ptr_slot with PTR &set->value_bits[w] */
} MJL1ProbeSpec;

typedef struct {
    int32_t hit_bid;
    int16_t meta_slot;
    int16_t val_slot;
    int16_t val_ptr_slot;
} MJL1ProbeResult;

static inline _PyJitRef
be_emit_obj_inline_values_ptr(MJBlockEmit *be, _PyJitRef obj, int known_bsize16)
{
    if (known_bsize16) {
        return _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, obj,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)sizeof(PyObject)));
    }
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef bsize = _PyMethodJit_BeLoadAtOff(
        be, tp, (int64_t)offsetof(PyTypeObject, tp_basicsize), _PyJIT_REP_I64);
    return _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, obj, bsize);
}

extern int _PyMethodSpecial_EmitTypeCacheL1Probe(MJMethod *m, uint32_t py_word,
                                                 MJFramePhase phase,
                                                 const MJInlineSite *site,
                                                 uint16_t *next_slot,
                                                 MJBlockEmit *be, _PyJitRef tp,
                                                 PyObject *name,
                                                 const MJL1ProbeSpec *spec,
                                                 MJL1ProbeResult *out);
extern int _PyMethodSpecial_MetatypeNameHasNoDataDescr(PyTypeObject *mtp,
                                                       PyObject *name);
extern int32_t _PyMethodSpecial_EmitTypeGetattrL1Block(const MJInlineSite *site,
                                                       MJFramePhase phase,
                                                       uint16_t *next_slot,
                                                       int obj_slot,
                                                       PyObject *name,
                                                       uint32_t custom_metaver,
                                                       int32_t ok_bid,
                                                       int16_t ok_pslot,
                                                       int32_t fallback_bid,
                                                       int use_pic);
extern int _PyMethodSpecial_EmitGetattrL1HitBlocks(const MJInlineSite *site,
                                                   MJFramePhase phase,
                                                   uint16_t *next_slot,
                                                   const MJL1ProbeResult *probe,
                                                   int obj_slot,
                                                   PyObject *name,
                                                   int32_t ok_bid,
                                                   int16_t ok_pslot,
                                                   int32_t absent_bid,
                                                   int32_t fallback_bid);
extern int _PyMethodSpecial_EmitPointerObjToOwnedValue(
    MJMethod *m, uint32_t py_word, MJFramePhase phase,
    uint16_t *next_slot, MJBlockEmit *be, _PyJitRef ptr,
    int32_t ok_bid, int16_t ok_pslot);
extern int _PyMethodSpecial_TryInlineGetattrL1(const MJInlineSite *site,
                                               uint16_t *next_slot,
                                               MJBlockEmit *be,
                                               const _PyJitRef *args,
                                               const _PyFbHeader *fh,
                                               int32_t ok_bid, int16_t ok_pslot,
                                               int32_t err_bid, int16_t err_pslot,
                                               int16_t err_sslot);
extern int _PyMethodSpecial_TryInlineGetmethodL1(const MJInlineSite *site,
                                                 uint16_t *next_slot,
                                                 MJBlockEmit *be,
                                                 const _PyJitRef *args,
                                                 const _PyFbHeader *fh,
                                                 int32_t ok_bid, int16_t ok_pslot,
                                                 int16_t ok_sslot, int32_t err_bid,
                                                 int16_t err_pslot,
                                                 int16_t err_sslot);
extern int _PyMethodSpecial_TryInlineSetattrL1(const MJInlineSite *site,
                                               uint16_t *next_slot,
                                               MJBlockEmit *be,
                                               const _PyJitRef *args,
                                               const _PyFbHeader *fh,
                                               int32_t ok_bid, int16_t ok_pslot,
                                               int16_t ok_sslot, int32_t err_bid,
                                               int16_t err_pslot,
                                               int16_t err_sslot);
extern _PyJitRef _PyMethodSpecial_EmitHintedValuePresent(MJBlockEmit *be,
                                                         _PyJitRef dict_ref,
                                                         _PyJitRef entry_ref,
                                                         _PyJitRef ix_ref);
extern int _PyMethodSpecial_TryInlineStoreHinted(const MJInlineSite *site,
                                                 uint16_t *next_slot,
                                                 MJBlockEmit *be,
                                                 const _PyJitRef *args,
                                                 const _PyFbHeader *fh,
                                                 int32_t hit_bid,
                                                 int16_t hit_pslot,
                                                 int32_t slow_bid);
extern int _PyMethodSpecial_TryInlineSuperLookup(const MJInlineSite *site,
                                                 uint16_t *next_slot,
                                                 MJBlockEmit *be,
                                                 uint16_t call_op,
                                                 const _PyJitRef *args,
                                                 int is_method,
                                                 int32_t ok_bid, int16_t ok_pslot,
                                                 int16_t ok_sslot, int32_t err_bid,
                                                 int16_t err_pslot,
                                                 int16_t err_sslot);

/* ---- Freelist and mimalloc inline allocators (special_alloc.c) ---- */

typedef struct {
    _PyJitRef fls;
    _PyJitRef fl_sz;
    int64_t head_off;
    int64_t size_off;
} MJTuple2Freelist;

extern int _PyMethodSpecial_GuardTuple2FreelistRecycle(
    MJBlockEmit *be, _PyJitRef obj, int32_t slow_bid, MJTuple2Freelist *out);
extern void _PyMethodSpecial_CommitTuple2FreelistRecycle(
    MJBlockEmit *be, _PyJitRef obj, const MJTuple2Freelist *fl);
extern int _PyMethodSpecial_EmitAllocSlotsInit(
    MJMethod *m, uint32_t py_word, MJBlockEmit *be,
    PyTypeObject *tp, _PyJitRef cls_ptr, uint32_t alloc_word,
    int publish_ip_on_slow, int16_t cls_slot, int16_t self_slot,
    int32_t post_alloc_bid, int32_t err_bid);

/* ---- Generic container and loop specializers (special_containers.c) ---- */

extern int _PyMethodSpecial_ExpandForIterGeneric(MJMethod *m, uint32_t w,
                                                 int32_t entry_bid,
                                                 int32_t raw_miss_bid);
extern int _PyMethodSpecial_ExpandForIterRange(MJMethod *m, uint32_t w,
                                               int32_t entry_bid);
extern int _PyMethodSpecial_ExpandVirtualIterPrologue(MJMethod *m, uint32_t w);
extern int _PyMethodSpecial_ExpandVirtualIterHeader(MJMethod *m, uint32_t w);

/* ---- Builtin and method intrinsics (special_intrinsics.c) ---- */

extern int _PyMethodSpecial_TryDispatchBuiltinIntrinsic(
    const MJInlineSite *site, uint16_t *next_slot, MJBlockEmit *be,
    uint16_t call_op, const _PyJitRef *args, int nargs, int ncases,
    const _PyFbHeader *fh, const int32_t *succ, const int16_t *pslot);

/* ---- Constant and monomorphic PyCFunction fast-call lowering (special_calls.c) ---- */

extern int _PyMethodSpecial_TryExpandConstCFunction(WordCtx *wc, int handler,
                                                    MJBlockEmit *ebb_be,
                                                    uint32_t ebb_next_w,
                                                    int32_t next_override_bid);

#if !defined(Py_GIL_DISABLED) && !defined(Py_TRACE_REFS) && !defined(WITH_DTRACE)
#define MJ_SHARED_YIELD_GROUP_MAX 16u
extern int _PyMethodSpecial_ExpandSharedYieldGroup(MJMethod *m,
                                                   const uint32_t *ywords,
                                                   uint32_t count);
#endif

#endif  /* _PY_JIT_SUPPORTED */
#endif /* !Py_JIT_METHOD_SPECIAL_H */
