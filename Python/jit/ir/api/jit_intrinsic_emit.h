/* Shared straight-line IR emitters for guard-then-commit intrinsics,
 * parameterized over _PyJitEmitSink so both Method JIT and Trace JIT emit
 * identical guards and layout accesses with zero consumer-policy leakage. */

#ifndef Py_INTERNAL_JIT_INTRINSIC_EMIT_H
#define Py_INTERNAL_JIT_INTRINSIC_EMIT_H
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

typedef struct {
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
} _PyJitEmitSink;

enum {
    _PyJIT_DICT_KEY_CONST_STR = 0,
    _PyJIT_DICT_KEY_DYN_STR   = 1,
    _PyJIT_DICT_KEY_CONST_INT = 2,
    _PyJIT_DICT_KEY_DYN_INT   = 3,
    _PyJIT_DICT_KEY_CONST_PTR = 4,
};

enum {
    _PyJIT_ISINSTANCE_X_OBJ       = 0,  /* guard val.IsObject(x), then heap-object path */
    _PyJIT_ISINSTANCE_X_NONOBJ    = 1,  /* guard inline int/float, then non-object path */
    _PyJIT_ISINSTANCE_X_KNOWN_OBJ = 2,  /* caller already proved val.IsObject(x) */
};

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

/* Compute the entry base pointer and key/value byte displacements for a
 * combined PyDictKeysObject entry index `ix` given `idx_bytes`
 * (size << idx_shift).  Used by both _PyJitIntrinsic_EmitDictGetHit and
 * Method JIT dict probe specializations. */
extern _PyJitRef _PyJitIntrinsic_EmitDictEntryAddr(
    const _PyJitEmitSink *s, _PyJitRef keys, _PyJitRef idx_bytes,
    _PyJitRef ix, int is_general,
    int64_t *out_key_disp, int64_t *out_val_disp);

/* Shared straight-line single-probe dict.get(key[, default]) fast path on a
 * combined dict with 1-byte or 2-byte indices (3 <= dk_log2_size <= 15). */
extern int _PyJitIntrinsic_EmitDictGetHit(
    const _PyJitEmitSink *s, int key_kind,
    _PyJitRef dict_val, _PyJitRef key_val, _PyJitRef default_val,
    PyObject *const_ko, Py_hash_t const_hash, _PyJitRef *out_res);

/* Compute branchless u8/u16 (3 <= log2 <= 15) index-table geometry for a
 * combined PyDictKeysObject: outputs ix_ptr, idx_bytes (size << wide),
 * ix_mask (0xFF or 0xFFFF), optional ix_limit (128 or 32768), and optional
 * ix_shift (0 or 8).  When out_ix_shift != NULL, backs ix_ptr up by 1 byte
 * when wide == 0 && slot == size - 1 so a 16-bit read stays strictly inside
 * dk_indices[0..size-1] and never reads uninitialized dk_entries[0]. */
extern void _PyJitIntrinsic_EmitDictIndexGeom(
    const _PyJitEmitSink *s, _PyJitRef keys, _PyJitRef log2,
    _PyJitRef size, _PyJitRef slot,
    _PyJitRef *out_ix_ptr, _PyJitRef *out_ix_shift,
    _PyJitRef *out_idx_bytes, _PyJitRef *out_ix_mask,
    _PyJitRef *out_ix_limit);

/* Load the unsigned u8/u16 dict index from safe 16-bit address `ix_ptr`:
 *   (load_u16(ix_ptr + offsetof(dk_indices)) >> ix_shift) & ix_mask. */
extern _PyJitRef _PyJitIntrinsic_EmitDictLoadIndex(
    const _PyJitEmitSink *s, _PyJitRef ix_ptr, _PyJitRef ix_shift,
    _PyJitRef ix_mask);

/* Shared empty-slot insert into a combined PyDictObject (3 <= dk_log2_size <= 15).
 * Caller has verified exact PyDict_Type, unwatched, ma_values == NULL, dk_kind
 * matches is_general, key is exact str (cached hash) or inline int51 (hash != -1),
 * GC tracking is satisfied, ix_ptr addresses dk_indices[slot << wide] == DKIX_EMPTY,
 * ix_mask is 0xFF (u8) or 0xFFFF (u16), and idx_bytes == (1 << log2) << wide.
 * Guards dk_usable > 0, then commits entry (initializing dk_entries[n] before
 * the 16-bit masked write to dk_indices[slot]), dk_version = 0, dk_usable--,
 * dk_nentries++, and ma_used++.
 * When take_kv != 0, key_val and val_val are already owned and moved directly. */
extern int _PyJitIntrinsic_EmitDictInsertEmpty(
    const _PyJitEmitSink *s, int is_general, int take_kv,
    _PyJitRef do_, _PyJitRef keys, _PyJitRef ix_ptr, _PyJitRef ix_mask,
    _PyJitRef idx_bytes, _PyJitRef hash, _PyJitRef key_val, _PyJitRef val_val);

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

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_JIT_INTRINSIC_EMIT_H */
