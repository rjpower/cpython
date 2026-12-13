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

#include "pycore_collections.h"
#include "pycore_value.h"
#include "jit_ir.h"

typedef struct {
    void *ctx;
    _PyJitRef (*emit_op)(void *ctx, uint16_t op, uint8_t rep,
                         uint16_t field, int64_t imm,
                         const _PyJitRef *args, int nargs);
    _PyJitRef (*emit_const)(void *ctx, uint8_t rep, int64_t val);
    int       (*emit_guard)(void *ctx, _PyJitRef cond);
    _PyJitRef (*emit_dup)(void *ctx, _PyJitRef val);
    void      (*emit_store_owned)(void *ctx, _PyJitRef base_ptr,
                                  int64_t byte_off, _PyJitRef owned_val);
} _PyJitEmitSink;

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
_pyjit_sink_add(const _PyJitEmitSink *s, _PyJitRef a, _PyJitRef b)
{
    return _pyjit_sink_binop(s, _PyJIT_OP_arith_Add, _PyJIT_REP_I64, a, b);
}

static inline _PyJitRef
_pyjit_sink_shl(const _PyJitEmitSink *s, _PyJitRef a, int64_t shift)
{
    return _pyjit_sink_binop(s, _PyJIT_OP_arith_Shl, _PyJIT_REP_I64, a,
                             s->emit_const(s->ctx, _PyJIT_REP_I64, shift));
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
_pyjit_sink_load_u32(const _PyJitEmitSink *s, _PyJitRef base, int64_t off)
{
    _PyJitRef args[1] = {base};
    return s->emit_op(s->ctx, _PyJIT_OP_mem_Load32, _PyJIT_REP_I64, 0, off, args, 1);
}

static inline _PyJitRef
_pyjit_sink_load64(const _PyJitEmitSink *s, _PyJitRef base, int64_t off,
                   uint8_t rep)
{
    _PyJitRef args[1] = {base};
    return s->emit_op(s->ctx, _PyJIT_OP_mem_Load64, rep, 0, off, args, 1);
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
static inline int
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
    _PyJitRef tp_ver = _pyjit_sink_load_u32(
        s, tp, (int64_t)offsetof(PyTypeObject, tp_version_tag));
    _PyJitRef g_ver = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, tp_ver,
        s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)info->deque_type_version));
    if (s->emit_guard(s->ctx, g_ver) < 0) {
        return -1;
    }
    _PyJitRef ridx = _pyjit_sink_load_u32(s, dq, (int64_t)info->off_rightindex);
    _PyJitRef g_room = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_LtU, _PyJIT_REP_BOOL, ridx,
        s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)(info->blocklen - 1)));
    if (s->emit_guard(s->ctx, g_room) < 0) {
        return -1;
    }
    _PyJitRef maxlen = _pyjit_sink_load64(s, dq, (int64_t)info->off_maxlen,
                                          _PyJIT_REP_I64);
    _PyJitRef g_unb = _pyjit_sink_binop(
        s, _PyJIT_OP_arith_Lt, _PyJIT_REP_BOOL, maxlen,
        s->emit_const(s->ctx, _PyJIT_REP_I64, 0));
    if (s->emit_guard(s->ctx, g_unb) < 0) {
        return -1;
    }

    /* Commit: unbounded deque with space in rightblock (no guards past here) */
    _PyJitRef owned = s->emit_dup(s->ctx, item_val);
    _PyJitRef c_one = s->emit_const(s->ctx, _PyJIT_REP_I64, 1);
    _PyJitRef ridx1 = _pyjit_sink_add(s, ridx, c_one);
    _pyjit_sink_store32(s, dq, (int64_t)info->off_rightindex, ridx1);
    _PyJitRef rb = _pyjit_sink_load64(s, dq, (int64_t)info->off_rightblock,
                                      _PyJIT_REP_PTR);
    _PyJitRef off = _pyjit_sink_add(
        s, _pyjit_sink_shl(s, ridx1, 3),
        s->emit_const(s->ctx, _PyJIT_REP_I64, (int64_t)info->off_block_data));
    _PyJitRef dst = _pyjit_sink_addr_at(s, rb, off);
    s->emit_store_owned(s->ctx, dst, 0, owned);

    _PyJitRef sz = _pyjit_sink_load64(
        s, dq, (int64_t)offsetof(PyVarObject, ob_size), _PyJIT_REP_I64);
    _pyjit_sink_store64(s, dq, (int64_t)offsetof(PyVarObject, ob_size),
                        _pyjit_sink_add(s, sz, c_one));

    _PyJitRef st = _pyjit_sink_load64(s, dq, (int64_t)info->off_state,
                                      _PyJIT_REP_I64);
    _pyjit_sink_store64(s, dq, (int64_t)info->off_state,
                        _pyjit_sink_add(s, st, c_one));

    *out_res = s->emit_const(s->ctx, _PyJIT_REP_WORD,
                             (int64_t)_PyValue_Word(PyValue_None));
    return 0;
}

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_JIT_INTRINSIC_EMIT_H */
