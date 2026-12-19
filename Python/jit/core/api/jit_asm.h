/*
 * Tier-agnostic code-emission buffer, label/fixup/CFI tables, and W^X
 * placement interface for the Method and Trace JIT backends.
 *
 * Backends emit bytes into _PyJitAsm via inline writers, record _PyJitLabel
 * targets, _PyJitFixup relocations, and _PyJitCfiRow unwind entries in the
 * compilation's _PyJitZone, and publish RX code via _PyJitAsm_Place() or
 * _PyJitAsm_PlaceSplit().
 *
 * Any OOM or invalid label latches a->failed so callers can check once at
 * placement instead of guarding every byte emission. Instruction encodings
 * and relocation patching live in Python/jit/target/ and backends/.
 */

#ifndef Py_JIT_CORE_API_ASM_H
#define Py_JIT_CORE_API_ASM_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED, _PyJitCode, _PyJitMemPool
#include "pycore_jit_unwind.h"      // _PyJitUnwindEntry
#include "jit_zone.h"               // _PyJitZone

#include <stddef.h>
#include <stdint.h>

#ifdef _PY_JIT_SUPPORTED

#define _PyJIT_ASM_NCLASSES 2

/* A bound label offset within either the hot or cold code section. */
typedef struct {
    uint32_t off;           // section-relative offset, or UINT32_MAX if unbound
    uint8_t is_cold;        // 0 = hot section, 1 = cold section
} _PyJitLabel;

/* Fixup relocation kinds resolved by _PyJitTarget_PatchFixup(). */
enum {
    _PyJIT_FIXUP_REL32 = 0,         // x86-64 32-bit PC-relative displacement
    _PyJIT_FIXUP_A64_BRANCH26 = 1,  // AArch64 B / BL imm26 (+-128 MiB)
    _PyJIT_FIXUP_A64_COND19 = 2,    // AArch64 B.cond / CBZ / CBNZ / LDR lit imm19 (+-1 MiB)
    _PyJIT_FIXUP_A64_TBZ14 = 3,     // AArch64 TBZ / TBNZ imm14 (+-32 KiB)
    _PyJIT_FIXUP_A64_ADR21 = 4,     // AArch64 ADR imm21 (+-1 MiB)
    _PyJIT_FIXUP_A64_ADRP_ADD = 5,  // AArch64 ADRP + ADD pair (+-4 GiB)
    _PyJIT_FIXUP_ABS64 = 6,         // 64-bit absolute address in literal pool
};

/* A field of emitted code holding a displacement to a label or an absolute
 * target, resolved at placement (_PyJitTarget_PatchFixup). */
typedef struct {
    uint32_t at;            // section-relative offset of the field/instruction
    int32_t label;          // >= 0: a label index; < 0: absolute target
    uintptr_t target;
    uint8_t is_cold;        // 0 = hot section, 1 = cold section
    uint8_t kind;           // _PyJIT_FIXUP_*
} _PyJitFixup;
static_assert(sizeof(_PyJitFixup) == 24,
              "_PyJitFixup.kind should fit in existing tail padding");

/* A row of the DWARF unwind program at a section-relative code offset. */
typedef struct {
    uint32_t at;
    uint8_t op;             // _PyJIT_CFI_*
    uint8_t cls;            // SAVED / DEF_CFA: register class and number
    uint8_t reg;            // mapped to DWARF column via _PyJitTarget_DwarfReg
    uint8_t is_cold;        // 0 = hot FDE, 1 = cold FDE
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

/* Pure assembler state: emitted bytes (hot prefix followed by optional cold
 * suffix after _PyJitAsm_BeginCold), labels, fixups, CFI rows, error state,
 * constant-base cache, and debug register-write tracking. */
typedef struct _PyJitAsm {
    _PyJitZone *zone;
    uint8_t *code;
    uint32_t len, cap;
    uint32_t hot_len;
    uint8_t in_cold;
    _PyJitLabel *labels;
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

/* Optional callback invoked during placement after relocations are applied
 * and before W^X sealing transitions hot/cold pages from RW to RX.  Return 0
 * on success or -1 to abort placement and free allocated code memory. */
typedef int (*_PyJitPreSealFn)(const _PyJitCode *hot, const _PyJitCode *cold,
                               void *ctx);

/* Options for _PyJitAsm_Place() / _PyJitAsm_PlaceSplit().  NULL means hot
 * pool with no unwind metadata and no pre-seal callback. */
typedef struct {
    _PyJitMemPool pool;         // single-stream target pool (default _PyJIT_MEM_HOT)
    int with_unwind;
    _PyJitPreSealFn pre_seal;   // optional callback while hot/cold are RW
    void *pre_seal_ctx;
} _PyJitPlaceOpts;

extern void _PyJitAsm_Error(_PyJitAsm *a, const char *format, ...);
extern int _PyJitAsm_Grow(_PyJitAsm *a, void **items, int *cap, int len,
                          size_t size);
extern void _PyJitAsm_GrowCode(_PyJitAsm *a);
extern void _PyJitAsm_BeginCold(_PyJitAsm *a);
extern int _PyJitAsm_Label(_PyJitAsm *a);
extern void _PyJitAsm_Fixup(_PyJitAsm *a, int label, uintptr_t target);
extern void _PyJitAsm_FixupKind(_PyJitAsm *a, int label, uintptr_t target,
                                uint8_t kind);
extern void _PyJitAsm_Cfi(_PyJitAsm *a, uint8_t op, uint8_t cls, uint8_t reg,
                          uint32_t value);

/* Single-stream placement: copy emitted bytes into W^X JIT memory in
 * opts->pool (default _PyJIT_MEM_HOT), resolve fixups, optionally build a
 * heap .eh_frame into *out_unwind, and seal RX. */
extern int _PyJitAsm_Place(_PyJitAsm *a, const _PyJitPlaceOpts *opts,
                           _PyJitCode *out_code,
                           _PyJitUnwindEntry *out_unwind);

/* Dual-stream hot/cold placement: copy hot bytes [0, hot_len) into
 * _PyJIT_MEM_HOT and cold bytes [hot_len, len) into _PyJIT_MEM_COLD, resolve
 * all intra- and cross-section fixups, optionally build heap .eh_frame entries
 * covering both ranges into *out_unwind, and seal both RX. */
extern int _PyJitAsm_PlaceSplit(_PyJitAsm *a, const _PyJitPlaceOpts *opts,
                                _PyJitCode *out_hot, _PyJitCode *out_cold,
                                _PyJitUnwindEntry *out_unwind);

static inline uint32_t
_PyJitAsm_SectionLen(const _PyJitAsm *a)
{
    return a->in_cold ? (a->len - a->hot_len) : a->len;
}

static inline uint8_t *
_PyJitAsm_ResolveOffset(uint32_t off, uint32_t hot_len,
                        uint8_t *hot_base, uint8_t *cold_base)
{
    return off < hot_len ? (hot_base + off) : (cold_base + (off - hot_len));
}

/* Invalid label sentinel returned by _PyJitAsm_Label() on OOM. */
#define _PyJIT_NO_LABEL (-1)

static inline uint8_t *
_PyJitAsm_LabelAddr(const _PyJitAsm *a, int label,
                    uint8_t *hot_base, uint8_t *cold_base)
{
    if (a->failed || label < 0 || label >= a->nlabels) {
        assert(a->failed && "invalid label passed to _PyJitAsm_LabelAddr");
        return NULL;
    }
    const _PyJitLabel *lbl = &a->labels[label];
    return (lbl->is_cold ? cold_base : hot_base) + lbl->off;
}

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
    if (a->failed || label < 0 || label >= a->nlabels) {
        /* V52: out-of-range label when !a->failed is an assembler bug. */
        assert(a->failed && "invalid label passed to _PyJitAsm_Bind");
        if (!a->failed) {
            _PyJitAsm_Error(a, "invalid label %d in bind", label);
        }
        return;
    }
    a->labels[label] = (_PyJitLabel){_PyJitAsm_SectionLen(a), a->in_cold};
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

/* Target-supplied low-level hooks used by Python/jit/core/asm.c and
 * Python/jit/core/unwind.c (implemented per architecture in
 * Python/jit/backends/<arch>/masm.c). */
extern int _PyJitTarget_PatchFixup(uint8_t *code, const _PyJitFixup *f,
                                   uintptr_t target);
extern uint8_t _PyJitTarget_DwarfReg(uint8_t cls, uint8_t reg);

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_CORE_API_ASM_H */
