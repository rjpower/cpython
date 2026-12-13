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
    _PyJIT_ISINSTANCE_X_OBJ    = 0,  /* x is expected to be a heap object */
    _PyJIT_ISINSTANCE_X_NONOBJ = 1,  /* x is expected to be an inline int/float */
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

/* Shared compact-ASCII constant byte comparison (1 <= len <= 16). */
extern _PyJitRef _PyJitIntrinsic_EmitAsciiBytesEq(
    const _PyJitEmitSink *s, _PyJitRef base, int64_t disp,
    const uint8_t *data, Py_ssize_t len);

/* Shared inline str.startswith(prefix) / str.endswith(suffix) fast path. */
extern int _PyJitIntrinsic_EmitStrAffix(
    const _PyJitEmitSink *s, int is_suffix,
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
 * with 1 <= cls->tp_primary_depth <= _Py_PRIMARY_SUPERS_DEPTH. */
extern int _PyJitIntrinsic_EmitIsInstance(
    const _PyJitEmitSink *s, int x_kind,
    _PyJitRef x_val, _PyJitRef cls_val,
    const PyTypeObject *expected_cls, int cls_is_const,
    _PyJitRef *out_res);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_JIT_INTRINSIC_EMIT_H */
