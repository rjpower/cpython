/*
 * Private raw code-buffer writers and checked label-table lookup helpers for
 * _PyJitAsm, shared exclusively by core/asm.c and backends/{x86_64,aarch64}/asm.h.
 *
 * Isolating raw byte emission here keeps instruction encoding confined to the
 * architecture-specific asm.h headers so higher compiler layers cannot write
 * unvalidated machine bytes directly into _PyJitAsm.code.
 */

#ifndef Py_JIT_CORE_ASM_IMPL_H
#define Py_JIT_CORE_ASM_IMPL_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef PYJIT_ALLOW_ASM_IMPL
#  error "core/asm_impl.h is private to core/asm.c and backends/*/asm.h"
#endif

#include "jit_asm.h"

#ifdef _PY_JIT_SUPPORTED

extern void _PyJitAsm_GrowCode(_PyJitAsm *a);

static inline void
_PyJitAsm_EmitByte(_PyJitAsm *a, uint8_t b)
{
    if (a->len == a->cap) {
        _PyJitAsm_GrowCode(a);
        if (a->len == a->cap) {
            return;
        }
    }
    a->code[a->len++] = b;
}

static inline void
_PyJitAsm_Bytes(_PyJitAsm *a, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        _PyJitAsm_EmitByte(a, p[i]);
    }
}

static inline void
_PyJitAsm_Emit32(_PyJitAsm *a, uint32_t v)
{
    for (int i = 0; i < 4; i++) {
        _PyJitAsm_EmitByte(a, (uint8_t)(v >> (8 * i)));
    }
}

static inline void
_PyJitAsm_Emit64(_PyJitAsm *a, uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        _PyJitAsm_EmitByte(a, (uint8_t)(v >> (8 * i)));
    }
}

/* Look up an already-bound label safely under OOM/bounds guards.  Returns true
 * and populates *out iff !a->failed, label is in bounds, and it is bound. */
static inline bool
_PyJitAsm_TryBoundLabel(const _PyJitAsm *a, JitLabel label, _PyJitLabel *out)
{
    if (a->failed || !jit_label_is_valid(label) || label.id >= a->nlabels) {
        return false;
    }
    const _PyJitLabel *lbl = &a->labels[label.id];
    if (lbl->off == UINT32_MAX) {
        return false;
    }
    *out = *lbl;
    return true;
}

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_CORE_ASM_IMPL_H */
