/*
 * Shared AArch64 MacroAssembler declarations, pinned-GPR constants, direct
 * dealloc helpers, and runtime branch-patching interfaces consumed by
 * method.c, trace.c, and trace_lower.c.
 *
 * A64_PIN_TSTATE (x20) and A64_PIN_FRAME (x21) match preserve_none
 * TAIL_ARG(0..1) while remaining AAPCS64 callee-saved across C helper calls.
 * Raw ARMv8-A encoding lives in asm.h; tier lowering lives in method.c and
 * trace*.c.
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

/* Packed save/restore of all allocatable caller-saved GPRs and FPRs at
 * [sp + base_off]. Byte size is _PyJitCodegen_CallerSavedBytes(). */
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

/* Emit leaf-safe compact-ASCII 48B/64B freelist push for exact PyUnicode_Type
 * in obj_reg using tstate_reg->freelists.  Clobbers X0, X1, NZCV; jumps to
 * miss_label on miss, falls through on push success. */
extern void _PyJitA64_EmitUnicodeFreelistClose(_PyJitAsm *a, int obj_reg,
                                               int tstate_reg,
                                               JitLabel miss_label);

/* Emit leaf-safe tuple freelist push for exact PyTuple_Type in A64_SCRATCH0
 * using tstate_reg->freelists (handles NO_COUNTED_REFS, 1-tuple, and 2-tuple).
 * Preserves all allocatable GPRs (clobbers only A64_SCRATCH1 and NZCV;
 * A64_SCRATCH0 preserved on miss, unchanged on hit). */
extern void _PyJitA64_EmitTupleFreelistClose(_PyJitAsm *a, int tstate_reg,
                                             JitLabel miss_label);

/* Emit full leaf stubs with ABI: A64_SCRATCH0 = PyObject *op (ob_refcnt == 0),
 * A64_PIN_TSTATE = PyThreadState *tstate; returns A64_SCRATCH0 == 0 on push
 * success or A64_SCRATCH0 == op (!= 0) on miss; clobbers only scratch + NZCV. */
extern void _PyJitA64_EmitTupleFreelistCloseStub(_PyJitAsm *a);
extern void _PyJitA64_EmitUnicodeFreelistCloseStub(_PyJitAsm *a);

/* Runtime 4-byte B / BL / NOP patching helpers for sealed executable code. */
extern int _PyJitA64_EncodeBranch26(uint32_t *out_insn, uint32_t opcode,
                                    const uint8_t *at, const void *dest);
extern int _PyJitA64_PatchBranch(void *at, const void *dest);
extern int _PyJitA64_PatchNop(void *at);
extern int _PyJitA64_EnsureDivertVeneer(const void *dest);
extern void _PyJitA64_FiniDivertVeneer(void);

#endif  /* _PY_JIT_SUPPORTED */

#endif /* !Py_JIT_AARCH64_MASM_H */
