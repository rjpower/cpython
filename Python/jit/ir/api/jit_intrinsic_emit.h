/*
 * Shared _PyJitEmitSink callback interface and builtin/container intrinsic
 * emitter declarations shared by Method JIT and Trace JIT.
 *
 * Emitters (implemented in ir/intrinsic_emit.c) accept matched targets from
 * ir/intrinsics.c and emit uniform guard-then-commit fast paths via the
 * caller's sink callbacks (straight-line trace sinks or CFG-capable
 * _PyJitCfgSink method sinks).
 *
 * Each emitter validates shape, layout, and guard preconditions before any
 * observable mutation, leaving sink implementations and admission policy in
 * method/ and trace/.
 */

#ifndef Py_JIT_IR_API_INTRINSIC_EMIT_H
#define Py_JIT_IR_API_INTRINSIC_EMIT_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include <stddef.h>
#include <stdint.h>

#include "jit_ir.h"

struct _PyCollectionsDequeAppendInfo;

typedef struct _PyJitEmitSink {
    void *ctx;
    _PyJitRef (*emit_op)(void *ctx, uint16_t op, uint8_t rep,
                         uint16_t field, int64_t imm,
                         const _PyJitRef *args, int nargs);
    _PyJitRef (*emit_const)(void *ctx, uint8_t rep, int64_t val);
    int       (*emit_guard)(void *ctx, _PyJitRef cond);
    _PyJitRef (*emit_dup)(void *ctx, _PyJitRef val);
    _PyJitRef (*emit_load_owned)(void *ctx, _PyJitRef base_ptr,
                                 int64_t byte_off);
    void      (*emit_store_owned)(void *ctx, _PyJitRef base_ptr,
                                  int64_t byte_off, _PyJitRef owned_val);
    /* Optional ownership / checked-op / CFG guard helpers. */
    int       (*emit_close)(void *ctx, _PyJitRef owned_val);
    _PyJitRef (*emit_checked_op)(void *ctx, uint16_t op, uint8_t rep,
                                 const _PyJitRef *args, int nargs);
    int       (*emit_guard_to)(void *ctx, _PyJitRef cond, int32_t fail_bid);
    /* Optional CFG primitives (NULL for straight-line trace sinks). */
    int32_t   (*new_block)(void *ctx, int is_cold);
    void      (*set_block)(void *ctx, int32_t bid);
    void      (*branch)(void *ctx, _PyJitRef cond,
                        int32_t true_bid, int32_t false_bid);
    void      (*jump)(void *ctx, int32_t target_bid);
    int       (*alloc_tpl)(void *ctx, uint16_t count, uint16_t *out_base);
    _PyJitRef (*load_tpl)(void *ctx, uint16_t slot, uint8_t rep);
    void      (*store_tpl)(void *ctx, uint16_t slot, _PyJitRef val);
} _PyJitEmitSink;

/* CFG-capable sink view (requires new_block/set_block/branch/jump non-NULL). */
typedef _PyJitEmitSink _PyJitCfgSink;

enum {
    _PyJIT_DICT_KEY_CONST_STR = 0,
    _PyJIT_DICT_KEY_DYN_STR   = 1,
    _PyJIT_DICT_KEY_CONST_INT = 2,
    _PyJIT_DICT_KEY_DYN_INT   = 3,
    _PyJIT_DICT_KEY_CONST_PTR = 4,
};

/* True iff `tp` is a permanently immutable non-heap, non-module type whose
 * type slots (tp_hash, tp_descr_get, tp_descr_set, etc.) cannot be mutated and
 * whose instances cannot have __class__ reassigned via object_set_class. */
static inline int
_PyJit_TypeHasImmutableBehavior(PyTypeObject *tp)
{
    return (tp->tp_flags & Py_TPFLAGS_IMMUTABLETYPE) != 0 &&
           (tp->tp_flags & Py_TPFLAGS_HEAPTYPE) == 0 &&
           !PyType_IsSubtype(tp, &PyModule_Type);
}

/* True iff compile-time constant `ko` permanently uses PyObject_GenericHash
 * without runtime guards. */
static inline int
_PyJit_ConstHasImmutableIdentityHash(PyObject *ko)
{
    PyTypeObject *tp = Py_TYPE(ko);
    return tp->tp_hash == PyObject_GenericHash &&
           _PyJit_TypeHasImmutableBehavior(tp);
}

enum {
    _PyJIT_ISINSTANCE_X_OBJ       = 0,  /* guard val.IsObject(x), then heap-object path */
    _PyJIT_ISINSTANCE_X_NONOBJ    = 1,  /* guard inline int/float, then non-object path */
    _PyJIT_ISINSTANCE_X_KNOWN_OBJ = 2,  /* caller already proved val.IsObject(x) */
};

/* Canonical present-object guard: emits val.Present(word) guard followed by
 * val.IsObject(word) guard (so PyValue_NULL can never slip past val.IsObject).
 * If `object != NULL`, writes val.AsObject(word) (PTR) to `*object`.
 * Returns 0 on success, -1 on guard/emitter failure. */
extern int _PyJitEmit_GuardObject(
    const _PyJitEmitSink *s, _PyJitRef word, _PyJitRef *object);

/* Canonical uncounted-value predicate over a statically present WORD (non-NULL):
 * emits val.IsUncounted(present_word) -> BOOL (1 iff inline or immortal). */
extern _PyJitRef _PyJitEmit_IsUncounted(
    const _PyJitEmitSink *s, _PyJitRef present_word);

/* Canonical null-or-uncounted predicate over a potentially-NULL WORD:
 * returns BOOL 1 iff maybe_word == PyValue_NULL or uncounted (0 iff counted
 * mortal heap object), via branchless non-null normalization into val.IsUncounted
 * so val.IsUncounted always receives a non-NULL word (satisfies P1). */
extern _PyJitRef _PyJitEmit_IsNullOrUncounted(
    const _PyJitEmitSink *s, _PyJitRef maybe_word);

/* Shared inline collections.deque.append fast path (unbounded deque with room
 * in rightblock). */
extern int _PyJitIntrinsic_EmitDequeAppend(
    const _PyJitEmitSink *s,
    const struct _PyCollectionsDequeAppendInfo *info,
    _PyJitRef self_val, _PyJitRef item_val, _PyJitRef *out_res);

/* Shared inline list.append(item) fast path (exact list with spare capacity). */
extern int _PyJitIntrinsic_EmitListAppend(
    const _PyJitEmitSink *s, _PyJitRef self_val,
    _PyJitRef item_val, _PyJitRef *out_res);

/* Shared inline list.pop() (0-arg) fast path (exact non-empty list, no shrink). */
extern int _PyJitIntrinsic_EmitListPop0(
    const _PyJitEmitSink *s, _PyJitRef self_val, _PyJitRef *out_res);

/* Canonical unsigned hash-mix emitter mirroring _PyHash_MixIndex() via
 * _PyJIT_OP_arith_ShrU and _PyHASH_MIX_SHIFT{1,2}. */
extern _PyJitRef _PyJitIntrinsic_EmitMixHash(
    const _PyJitEmitSink *s, uint8_t rep, _PyJitRef hash);

/* Compute the entry base pointer and key/value byte displacements for a
 * combined PyDictKeysObject entry index `ix` given `idx_bytes`
 * (size << idx_shift).  Used by both _PyJitIntrinsic_EmitDictGetHit and
 * Method JIT dict probe specializations. */
extern _PyJitRef _PyJitIntrinsic_EmitDictEntryAddr(
    const _PyJitEmitSink *s, _PyJitRef keys, _PyJitRef idx_bytes,
    _PyJitRef ix, int is_general,
    int64_t *out_key_disp, int64_t *out_val_disp);

/* Shared straight-line single-probe dict.get(key[, default]) fast path on a
 * combined dict with 1-byte, 2-byte, or 4-byte indices (3 <= dk_log2_size <= 31). */
extern int _PyJitIntrinsic_EmitDictGetHit(
    const _PyJitEmitSink *s, int key_kind, int allow_dict_subclass,
    _PyJitRef dict_val, _PyJitRef key_val, _PyJitRef default_val,
    PyObject *const_ko, Py_hash_t const_hash, _PyJitRef *out_res);

/* Width-specialized (u8 / u16 / u32) combined-dict index load:
 *   width_log2 == 0 (3 <= log2 <= 7):   1-byte load at keys + slot + dk_indices
 *   width_log2 == 1 (8 <= log2 <= 15):  2-byte load at keys + (slot << 1) + dk_indices
 *   width_log2 == 2 (16 <= log2 <= 31): 4-byte load at keys + (slot << 2) + dk_indices
 * Zero variable `cl` shifts, zero OOB reads (naturally F9-clean).
 * Outputs idx_bytes (size << width_log2), empty_val (0xFF / 0xFFFF / 0xFFFFFFFF),
 * and limit (128 / 32768 / 0x80000000). */
extern _PyJitRef _PyJitIntrinsic_EmitDictLoadIndexWidth(
    const _PyJitEmitSink *s, _PyJitRef keys, _PyJitRef size, _PyJitRef slot,
    int width_log2, _PyJitRef *out_idx_bytes,
    int64_t *out_empty_val, int64_t *out_limit);

/* Reserve an empty slot in a combined PyDictObject with 1-byte (width_log2 == 0),
 * 2-byte (width_log2 == 1), or 4-byte (width_log2 == 2) indices: guards
 * dk_usable > 0, stores dk_nentries into dk_indices[slot] via a direct
 * 1/2/4-byte store (zero RMW), and returns the entry base pointer for
 * _PyJitIntrinsic_EmitDictCommitEmpty(). */
extern _PyJitRef _PyJitIntrinsic_EmitDictReserveEmptyWidth(
    const _PyJitEmitSink *s, int is_general, int width_log2,
    _PyJitRef keys, _PyJitRef size, _PyJitRef slot);

/* Commit a reserved empty-slot dict insert into entry base `ep` (no guards,
 * no calls): clears dk_version, stores me_hash/me_key/me_value, and updates
 * dk_usable--, dk_nentries++, ma_used++. */
extern void _PyJitIntrinsic_EmitDictCommitEmpty(
    const _PyJitEmitSink *s, int is_general, int take_kv,
    _PyJitRef do_, _PyJitRef keys, _PyJitRef ep,
    _PyJitRef hash, _PyJitRef key_val, _PyJitRef val_val);

/* Compute &table[slot] for a 16-byte setentry hash table. */
extern _PyJitRef _PyJitIntrinsic_EmitSetEntryPtr(
    const _PyJitEmitSink *s, _PyJitRef table, _PyJitRef slot);

/* Shared empty-slot commit into an exact PySetObject for an exact str or
 * inline int51 key (neither is GC-tracked).  Caller has verified exact
 * PySet_Type, slot `ep` holds PyValue_NULL, and `hash != -1`.  Guards
 * (fill + 1) * 5 < mask * 3 before mutating fill, used, entry, and
 * clearing _Py_SET_ASCII_STATE_MASK in ob_flags. */
extern int _PyJitIntrinsic_EmitSetAddCommitEmpty(
    const _PyJitEmitSink *s, int take_key, int is_int51,
    _PyJitRef so, _PyJitRef mask, _PyJitRef ep,
    _PyJitRef hash, _PyJitRef key_val);

/* Shared compact-ASCII constant byte comparison (1 <= len <= 16). */
extern _PyJitRef _PyJitIntrinsic_EmitAsciiBytesEq(
    const _PyJitEmitSink *s, _PyJitRef base, int64_t disp,
    const uint8_t *data, Py_ssize_t len);

/* Shared inline str.startswith(prefix) / str.endswith(suffix) fast path.
 * When short_s != NULL, slen < const_pat_len guards through short_s (e.g.
 * jumping directly to an inline False block in JIT-M); otherwise through s. */
extern int _PyJitIntrinsic_EmitStrAffix(
    const _PyJitEmitSink *s, const _PyJitEmitSink *short_s, int is_suffix,
    _PyJitRef self_val, _PyJitRef pat_val,
    const uint8_t *const_pat, Py_ssize_t const_pat_len, _PyJitRef *out_res);

/* Shared 1-char ASCII set bitmap bit probes (Objects/setobject.c). */
extern _PyJitRef _PyJitIntrinsic_EmitSetAsciiMask128Bit(
    const _PyJitEmitSink *s, _PyJitRef so, _PyJitRef ch);
extern _PyJitRef _PyJitIntrinsic_EmitSetAsciiMask64Bit(
    const _PyJitEmitSink *s, _PyJitRef so, _PyJitRef ch);
extern _PyJitRef _PyJitIntrinsic_EmitSetAsciiConst128Bit(
    const _PyJitEmitSink *s, uint64_t m0, uint64_t m1, _PyJitRef ch);

/* Guard that `so` is in _Py_SET_ASCII_STATE_MASK128 state. */
extern int _PyJitIntrinsic_GuardSetAsciiMask128(
    const _PyJitEmitSink *s, _PyJitRef so);

/* Guard optional exact-str / 1-char compact-ASCII on `ko` and probe the
 * 128-bit ASCII bitmap (constant (const_m0, const_m1) or dynamic `so`). */
extern int _PyJitIntrinsic_EmitSetAsciiCharProbe128(
    const _PyJitEmitSink *s, _PyJitRef so, _PyJitRef ko,
    int have_const_mask, uint64_t const_m0, uint64_t const_m1,
    int guard_exact_str, int guard_ascii_char, _PyJitRef *out_hit);

/* Shared straight-line isinstance(obj, cls) fast path for exact PyTypeObject
 * (or constant 1..4-tuple of immutable exact PyTypeObjects) with
 * 1 <= tp_primary_depth <= _Py_PRIMARY_SUPERS_DEPTH.
 * When ntypes > 0, cls_known != 0 means the caller already proved cls_val
 * equals the expected type/tuple.  When ntypes == 0, cls_known != 0 means the
 * caller already proved cls_val is an exact &PyType_Type object. */
extern int _PyJitIntrinsic_EmitIsInstance(
    const _PyJitEmitSink *s, int x_kind,
    _PyJitRef x_val, _PyJitRef cls_val,
    const PyTypeObject *const *expected_types, int ntypes,
    int cls_known, _PyJitRef *out_res);

/* Shared straight-line isinstance(obj, (t0, t1)) fast path for a runtime
 * 2-tuple of exact PyTypeObjects with 1 <= tp_primary_depth <= 8. */
extern int _PyJitIntrinsic_EmitIsInstanceTuple2(
    const _PyJitEmitSink *s, int x_kind,
    _PyJitRef x_val, _PyJitRef cls_val, _PyJitRef *out_res);

/* Shared N-way polymorphic PIC key-match ladder over a CFG-capable sink.
 * Compares `key0` against `keys[0..nways-1]` in observation order, branching
 * to `hit_bids[i]` on match or `miss_bid` after the final way. Keeps ways
 * 0..(hot_ways-1) hot and later miss blocks cold, and defers key spilling
 * until way 0 misses so way-0 hits pay zero stack spill. `reload_key(cb_ctx)`
 * reloads the key after crossing the block boundary on way-0 miss.
 * Returns 0 on success, -1 on block-allocation failure. */
extern int _PyJitIntrinsic_EmitPicLadder(
    const _PyJitCfgSink *s, _PyJitRef key0,
    const int64_t *keys, const int32_t *hit_bids, int nways,
    int hot_ways, int32_t miss_bid,
    _PyJitRef (*reload_key)(void *cb_ctx), void *cb_ctx);

enum {
    _PyJIT_DICT_VAL_NON_GC    = 0,  /* val proven non-GC (inline int/float/const non-GC) */
    _PyJIT_DICT_VAL_KNOWN_OBJ = 1,  /* val proven heap object: guard tracked || !HAVE_GC */
    _PyJIT_DICT_VAL_UNKNOWN   = 2,  /* unknown tag: guard !IsObject || tracked */
};

enum {
    _PyJIT_BUF_KIND_BYTES      = 0,  /* bytes[i] -> int */
    _PyJIT_BUF_KIND_BYTEARRAY  = 1,  /* bytearray[i] <-> int 0..255 */
    _PyJIT_BUF_KIND_MEMVIEW_1D = 2,  /* memoryview[i] <-> scalar */
    _PyJIT_BUF_KIND_MEMVIEW_2D = 3,  /* memoryview[i, j] <-> scalar */
};

enum {
    _PyJIT_BUF_FMT_ANY = 0,  /* CFG dispatch over d, q/l, i, B (Method JIT) */
    _PyJIT_BUF_FMT_F64 = 1,  /* 'd' (8B) */
    _PyJIT_BUF_FMT_I64 = 2,  /* 'q'/'l' (8B) */
    _PyJIT_BUF_FMT_I32 = 3,  /* 'i' (4B) */
    _PyJIT_BUF_FMT_U8  = 4,  /* 'B' (1B) */
};

/* Classify a live, unreleased exact PyMemoryViewObject into one of the
 * _PyJIT_BUF_FMT_* scalar formats.  When req_ndim != 0, requires exact
 * view.ndim == req_ndim; when req_ndim == 0, accepts 1D or 2D views.
 * Always validates unreleased state, non-NULL format, nonzero format[0],
 * NUL format[1], and matching itemsize in order. */
extern int _PyJitIntrinsic_ClassifyMemViewFormat(PyObject *obj, int req_ndim);

typedef struct {
    int key_mode;             /* 0=str, 1=int, 2=ptr */
    int take_kv;
    int allow_empty_insert;
    int allow_dict_subclass;  /* 1=accept Py_TPFLAGS_DICT_SUBCLASS (caller verified slot) */
    int u16_cold;             /* 1=cold u16 block, 0=hot u16 block */
    int cur_cold;
    int32_t ok_bid;
    int32_t fallback_bid;
    int32_t log2_fail_bid;
    PyObject *const_ko;
    Py_hash_t const_hash;
    void (*reload_dkv)(void *cb_ctx, _PyJitRef *out_d,
                       _PyJitRef *out_k, _PyJitRef *out_v);
    void *cb_ctx;
} _PyJitDictSetItemCfg;

/* Shared straight-line dict[key] = val probe-0 overwrite (combined dict,
 * 3 <= dk_log2_size <= 15, exact str / inline int / const ptr keys). */
extern int _PyJitIntrinsic_EmitDictSetItemOverwrite(
    const _PyJitEmitSink *s, int key_kind, int take_kv, int val_gc_state,
    int allow_dict_subclass,
    _PyJitRef dict_val, _PyJitRef key_val, _PyJitRef val_val,
    PyObject *const_ko, Py_hash_t const_hash);

/* Shared straight-line dict[key] = val probe-0 empty-slot insert (combined
 * dict, u8 or u16, exact str / inline int keys). */
extern int _PyJitIntrinsic_EmitDictSetItemEmpty(
    const _PyJitEmitSink *s, int key_kind, int is_u16, int take_kv,
    int val_gc_state, int allow_dict_subclass,
    _PyJitRef dict_val, _PyJitRef key_val, _PyJitRef val_val,
    PyObject *const_ko, Py_hash_t const_hash);

/* Shared CFG-capable dict[key] = val probe-0 overwrite + empty-slot insert
 * over _PyJitCfgSink (threads caller's next_slot cleanly via s->alloc_tpl). */
extern int _PyJitIntrinsic_EmitDictSetItemCfg(
    const _PyJitCfgSink *s, const _PyJitDictSetItemCfg *cfg,
    _PyJitRef dict_ref, _PyJitRef hash, _PyJitRef key_cmp, _PyJitRef val_ref);

/* Shared CFG-capable table-driven native buffer scalar access dispatched by
 * 1-char memoryview format (is_fmt_code == 0) or _Py_BUF_FMT_* (is_fmt_code == 1). */
extern int _PyJitIntrinsic_EmitBufScalarAccessByFmt(
    const _PyJitCfgSink *s, int is_store, int is_fmt_code,
    _PyJitRef fmt_val, _PyJitRef itemsize_ref,
    _PyJitRef addr, _PyJitRef val,
    int32_t ok_bid, int16_t ok_pslot, int32_t fallback_bid);

/* Shared native buffer scalar Get (bytes, bytearray, memoryview 1D/2D).
 * On CFG sinks (ok_bid >= 0), stores result into ok_pslot and jumps to ok_bid;
 * on straight-line sinks (ok_bid < 0), writes the result ref to *out_res. */
extern int _PyJitIntrinsic_EmitBufferScalarGet(
    const _PyJitEmitSink *s, int buf_kind, int scalar_fmt,
    _PyJitRef obj_val, _PyJitRef key_val,
    int32_t ok_bid, int16_t ok_pslot, int32_t fallback_bid,
    _PyJitRef *out_res);

/* Same as _PyJitIntrinsic_EmitBufferScalarGet for 2D memoryview when the two
 * index operands (pre_k0, pre_k1) are already available without a 2-tuple. */
extern int _PyJitIntrinsic_EmitBufferScalarGet2D(
    const _PyJitEmitSink *s, int scalar_fmt,
    _PyJitRef obj_val, _PyJitRef pre_k0, _PyJitRef pre_k1,
    int32_t ok_bid, int16_t ok_pslot, int32_t fallback_bid);

/* Shared native buffer scalar Set (bytearray, memoryview 1D/2D).
 * When buf_kind == _PyJIT_BUF_KIND_MEMVIEW_2D and pre_k0 != _PyJIT_NO_REF,
 * uses (pre_k0, pre_k1) directly instead of unpacking a 2-tuple key_val. */
extern int _PyJitIntrinsic_EmitBufferScalarSet(
    const _PyJitEmitSink *s, int buf_kind, int scalar_fmt,
    _PyJitRef obj_val, _PyJitRef key_val, _PyJitRef val_val,
    _PyJitRef pre_k0, _PyJitRef pre_k1,
    int32_t ok_bid, int32_t fallback_bid);

/* Shared guard for a non-negative inline int51 key (hash(v) == v, excludes -1).
 * On CFG sinks with fail_bid >= 0, guards to fail_bid; otherwise via s->emit_guard.
 * Writes the unboxed i64 value/hash to *out_hash. */
extern int _PyJitIntrinsic_GuardNonNegInlineInt(
    const _PyJitEmitSink *s, _PyJitRef key_val, int32_t fail_bid,
    _PyJitRef *out_hash);

/* Shared CFG-capable set/frozenset inline-int probe 0..1 over _PyJitCfgSink.
 * Guards exact set/frozenset (unless set_known != 0), inline int != -1,
 * probes slots 0..1 using layouts.rop Set.* & SetEntry.* fields, and branches
 * to yes_bid, no_bid, or fallback_bid (on hash collision, dummy, or probe >= 2). */
extern int _PyJitIntrinsic_EmitSetContainsIntCfg(
    const _PyJitCfgSink *s, int set_known,
    _PyJitRef set_val, _PyJitRef key_val,
    int32_t yes_bid, int32_t no_bid, int32_t fallback_bid);

/* Shared straight-line set.add(key) probe-0 empty-slot insert fast path for
 * exact PySetObject with inline int != -1 or exact str (cached hash != -1). */
extern int _PyJitIntrinsic_EmitSetAdd(
    const _PyJitEmitSink *s, int is_int51,
    _PyJitRef set_val, _PyJitRef key_val, _PyJitRef *out_res);

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_IR_API_INTRINSIC_EMIT_H */
