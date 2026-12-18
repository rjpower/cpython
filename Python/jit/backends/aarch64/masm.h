/*
 * Owns shared AArch64 MacroAssembler declarations, pinned-GPR constants, and dealloc helpers.
 * Layer 3 — tier-agnostic AArch64 codegen and patching interface consumed by method.c, trace.c, and trace_lower.c.
 * Invariant — A64_PIN_TSTATE (x20) and A64_PIN_FRAME (x21) match preserve_none TAIL_ARG(0..1) and AAPCS64 callee-saved GPRs.
 * Excludes raw ARMv8-A instruction encoding, which lives in asm.h, and tier-specific lowering, which lives in method.c/trace*.c.
 */

#ifndef Py_JIT_AARCH64_MASM_H
#define Py_JIT_AARCH64_MASM_H

#ifdef _PY_JIT_SUPPORTED

#include "jit_target.h"
#include "asm.h"

/* Single source of truth for pinned method-JIT (tstate, frame) GPRs.
 * x20/x21 match clang preserve_none TAIL_ARG(0..1) while remaining AAPCS64
 * callee-saved across all C helper calls. */
#define A64_PIN_TSTATE       A64_X20
#define A64_PIN_FRAME        A64_X21

/* Fixed 4-byte instruction size for gates, patches, and direct calls. */
#define A64_INSN_SIZE        4u
#define A64_STACK_PROBE_PAGE 4096u

static inline uint32_t
_PyJitA64_SavedRegs(const _PyJitAbi *entry_abi)
{
    return _PyJitTarget_SavedRegs(entry_abi);
}

/* Reserve total_bytes below SP with lockstep DWARF CFI updates and 4 KiB
 * guard-page probing when total_bytes > 4 KiB.  total_bytes must be a
 * multiple of 16. */
extern void _PyJitA64_EmitStackAlloc(_PyJitAsm *a, uint32_t total_bytes,
                                     uint32_t cfa_base,
                                     const _PyJitAbi *entry_abi);
/* Release total_bytes above SP with one DWARF CFI row per SP-modifying
 * instruction (lockstep even when total_bytes > 4096 needs two ADD imm12). */
extern void _PyJitA64_EmitSpAddCfi(_PyJitAsm *a, uint32_t total_bytes,
                                   uint32_t cfa_before);

/* Save / restore a register bitmask into [sp + frame_size .. sp + frame_size + 8*npushes).
 * Emits lockstep DWARF CFI for saved registers on prologue (when emit_cfi != 0). */
extern void _PyJitA64_EmitPrologueMask(_PyJitAsm *a, uint32_t saved_mask,
                                       uint32_t frame_size, int npushes,
                                       int remember_entry_cfi,
                                       const _PyJitAbi *entry_abi);
extern void _PyJitA64_EmitEpilogueMask(_PyJitAsm *a, uint32_t saved_mask,
                                       uint32_t frame_size, int npushes);

/* Unified prologue/epilogue for entry_abi. */
extern void _PyJitA64_EmitPrologue(_PyJitAsm *a, const _PyJitAbi *entry_abi,
                                   uint32_t frame_size, int npushes,
                                   int remember_entry_cfi);
extern void _PyJitA64_EmitBodyFrameCfi(_PyJitAsm *a, uint32_t saved_mask,
                                       uint32_t frame_size, int npushes,
                                       int remember_entry_cfi);
extern void _PyJitA64_EmitEpilogue(_PyJitAsm *a, const _PyJitAbi *entry_abi,
                                   uint32_t frame_size, int npushes);
extern void _PyJitA64_EmitEpilogueCfiRestore(_PyJitAsm *a, uint32_t frame_size,
                                             int npushes);

/* Byte size and packed save/restore of all allocatable caller-saved GPRs and
 * FPRs at [sp + base_off]. */
extern uint32_t _PyJitA64_CallerSavedBytes(void);
extern void _PyJitA64_SaveCallerSavedAt(_PyJitAsm *a, int32_t base_off,
                                        int restore);

/* Direct tstate-indexed tp_dealloc dispatch & typed freelist close helpers
 * shared across Method JIT and Trace JIT. */
typedef enum {
    _PyJIT_A64_DEALLOC_NODRAIN = 0,
    _PyJIT_A64_DEALLOC_DRAIN = 1,
    _PyJIT_A64_DEALLOC_REPORT_PENDING = 2,
} _PyJitA64DeallocDrainMode;

extern void _PyJitA64_EmitDirectDealloc(_PyJitAsm *a, int obj_reg,
                                        int tstate_reg, const void *c_fallback,
                                        int fallback_takes_tstate,
                                        _PyJitA64DeallocDrainMode drain_mode,
                                        int pending_reg);

/* Runtime 4-byte B / BL / NOP patching helpers for sealed executable code. */
extern int _PyJitA64_EncodeBranch26(uint32_t *out_insn, uint32_t opcode,
                                    const uint8_t *at, const void *dest);
extern int _PyJitA64_PatchBranch(void *at, const void *dest);
extern int _PyJitA64_PatchNop(void *at);
extern int _PyJitA64_EnsureDivertVeneer(const void *dest);
extern void _PyJitA64_FiniDivertVeneer(void);

#endif  /* _PY_JIT_SUPPORTED */

#endif /* !Py_JIT_AARCH64_MASM_H */
