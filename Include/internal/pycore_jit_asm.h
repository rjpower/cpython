#ifndef Py_INTERNAL_JIT_ASM_H
#define Py_INTERNAL_JIT_ASM_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED, _PyJitCode
#include "pycore_trace_zone.h"      // _PyTraceZone

#include <stddef.h>
#include <stdint.h>

/* Layer A: tier-agnostic code-emission buffer, label/fixup/CFI tables, and
 * unified W^X code placement (Python/jit_asm.c).  Zero dependency on IR,
 * register allocation, or exit tables. */

#ifdef _PY_JIT_SUPPORTED

#define _PyJIT_ASM_NCLASSES 2

/* A field of emitted code holding a displacement to a label or an absolute
 * target, resolved at placement (_PyJitTarget_PatchFixup). */
typedef struct {
    uint32_t at;
    int32_t label;          // >= 0: a label index; < 0: absolute target
    uintptr_t target;
} _PyJitFixup;

/* A row of the DWARF unwind program at a code offset. */
typedef struct {
    uint32_t at;
    uint8_t op;             // _PyJIT_CFI_*
    uint8_t cls;            // SAVED / DEF_CFA: register class and number
    uint8_t reg;            // mapped to DWARF column via _PyJitTarget_DwarfReg
    uint32_t value;
} _PyJitCfiRow;

enum {
    _PyJIT_CFI_OFFSET_CFA,  // CFA is stack pointer + value
    _PyJIT_CFI_SAVED,       // reg is saved at CFA - 8 * value
    _PyJIT_CFI_REMEMBER,
    _PyJIT_CFI_RESTORE,
    _PyJIT_CFI_DEF_CFA,     // CFA is reg + value
};

/* Target-owned per-block constant-base address cache.  Cleared automatically
 * on scratch writes, label binds, calls, and context switches. */
typedef struct {
    uint64_t const_base;
    const void *const_ctx;
    uint8_t has_const_base;
} _PyJitTargetCache;

/* Pure assembler state: emitted bytes, labels, fixups, CFI rows, error state,
 * constant-base cache, and debug register-write tracking. */
typedef struct _PyJitAsm {
    _PyTraceZone *zone;
    uint8_t *code;
    uint32_t len, cap;
    uint32_t *labels;
    int nlabels, labels_cap;
    _PyJitFixup *fixups;
    int nfixups, fixups_cap;
    _PyJitCfiRow *cfi;
    int ncfi, cfi_cap;
    int failed;
    char *msg;
    size_t msg_size;
    _PyJitTargetCache target_cache;
#ifndef NDEBUG
    uint32_t written[_PyJIT_ASM_NCLASSES];
#endif
} _PyJitAsm;

/* Options for _PyJitAsm_Place().  NULL means raw code only (no extra tail
 * bytes, no .eh_frame, no pre-seal callback). */
typedef struct {
    size_t extra_bytes;
    int with_unwind;
    int (*before_seal)(uint8_t *base, size_t extra_off, void *ctx);
    void *ctx;
} _PyJitPlaceOpts;

extern void _PyJitAsm_Error(_PyJitAsm *a, const char *format, ...);
extern int _PyJitAsm_Grow(_PyJitAsm *a, void **items, int *cap, int len,
                          size_t size);
extern void _PyJitAsm_GrowCode(_PyJitAsm *a);
extern int _PyJitAsm_Label(_PyJitAsm *a);
extern void _PyJitAsm_Fixup(_PyJitAsm *a, int label, uintptr_t target);
extern void _PyJitAsm_Cfi(_PyJitAsm *a, uint8_t op, uint8_t cls, uint8_t reg,
                          uint32_t value);

/* Copy emitted bytes into W^X JIT memory, pad with traps, resolve fixups
 * (rejecting unbound labels in all builds), run optional before_seal hook,
 * append .eh_frame if requested, and seal RX.  Returns 0 on success, -1 on
 * failure (freeing out_code and recording an error on a). */
extern int _PyJitAsm_Place(_PyJitAsm *a, const _PyJitPlaceOpts *opts,
                           _PyJitCode *out_code, size_t *out_frame_offset);

static inline void
_PyJitAsm_Byte(_PyJitAsm *a, uint8_t b)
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
        _PyJitAsm_Byte(a, p[i]);
    }
}

static inline void
_PyJitAsm_Emit32(_PyJitAsm *a, uint32_t v)
{
    for (int i = 0; i < 4; i++) {
        _PyJitAsm_Byte(a, (uint8_t)(v >> (8 * i)));
    }
}

static inline void
_PyJitAsm_Emit64(_PyJitAsm *a, uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        _PyJitAsm_Byte(a, (uint8_t)(v >> (8 * i)));
    }
}

static inline void
_PyJitAsm_Bind(_PyJitAsm *a, int label)
{
    a->labels[label] = a->len;
    a->target_cache.has_const_base = 0;
}

static inline void
_PyJitAsm_InvalidateCache(_PyJitAsm *a)
{
    a->target_cache.has_const_base = 0;
}

static inline void
_PyJitAsm_ClearWritten(_PyJitAsm *a)
{
#ifndef NDEBUG
    a->written[0] = 0;
    a->written[1] = 0;
#else
    (void)a;
#endif
}

static inline void
_PyJitAsm_RecordWrite(_PyJitAsm *a, int cls, int reg)
{
#ifndef NDEBUG
    a->written[cls] |= 1u << reg;
#else
    (void)a;
    (void)cls;
    (void)reg;
#endif
}

/* Target-supplied low-level hooks used by jit_asm.c and jit_unwind.c
 * (implemented by the arch MacroAssembler, e.g. Python/jit_x64_masm.c). */
extern void _PyJitTarget_FillTrap(uint8_t *buf, size_t n);
extern int _PyJitTarget_PatchFixup(uint8_t *code, const _PyJitFixup *f,
                                   uintptr_t target);
extern uint8_t _PyJitTarget_DwarfReg(uint8_t cls, uint8_t reg);

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_JIT_ASM_H */
