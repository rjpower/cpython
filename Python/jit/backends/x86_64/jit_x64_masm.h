/* Layer C: Shared x86-64 MacroAssembler & runtime patching interface
 * (Python/jit/backends/x86_64/jit_x64_masm.c).
 *
 * Owns single-sourced x64 architectural constants, callee-saved register
 * queries, unified prologue/epilogue/stack-probe+CFI emission, unified
 * caller-saved register spill/restore, and ALL _PyJitTarget_* runtime code
 * patching hooks. */

#ifndef Py_JIT_X64_MASM_H
#define Py_JIT_X64_MASM_H

#ifdef _PY_JIT_SUPPORTED

#include "pycore_jit_target.h"
#include "jit_x64_asm.h"

/* Single source of truth for pinned method-JIT (tstate, frame) GPRs.
 * R12/R13 match clang preserve_none TAIL_ARG(0..1) while remaining SysV
 * C-ABI callee-saved across all C helper calls. */
#define X64_PIN_TSTATE       R12
#define X64_PIN_FRAME        R13

#define X64_ENDBR64_SIZE     4u
#define X64_NOP5_SIZE        5u
#define X64_STACK_PROBE_PAGE 4096u

static inline uint32_t
_PyJitX64_SavedRegs(const _PyTraceAbi *entry_abi)
{
    return _PyJitTarget_SavedRegs(entry_abi);
}

/* Reserve frame_size bytes below rsp with lockstep DWARF CFI updates and
 * 4 KiB guard-page probing when above + frame_size > 4 KiB. */
extern void _PyJitX64_EmitStackAlloc(_PyJitAsm *a, uint32_t frame_size,
                                     uint32_t above, int force_imm32,
                                     const _PyTraceAbi *entry_abi);

/* Unified prologue: optional CFI_REMEMBER of CIE initial rule, callee-saved
 * GPR pushes with lockstep CFI, and stack frame allocation + probing. */
extern void _PyJitX64_EmitPrologue(_PyJitAsm *a, const _PyTraceAbi *entry_abi,
                                   uint32_t frame_size, int npushes,
                                   int remember_entry_cfi, int force_imm32);

/* Establish body-frame DWARF CFI at offset 0 of a split cold FDE (no machine
 * bytes emitted): optional CFI_REMEMBER of CIE initial rule, saved GPR
 * offsets, and CFA = rsp + above + frame_size. */
extern void _PyJitX64_EmitBodyFrameCfi(_PyJitAsm *a,
                                       const _PyTraceAbi *entry_abi,
                                       uint32_t frame_size, int npushes,
                                       int remember_entry_cfi);

/* Unified epilogue: CFI_REMEMBER, frame pop, and callee-saved GPR pops with
 * lockstep CFI.  Pair with _PyJitX64_EmitEpilogueCfiRestore() after the
 * terminating ret/jmp when more code on the full frame follows. */
extern void _PyJitX64_EmitEpilogue(_PyJitAsm *a, const _PyTraceAbi *entry_abi,
                                   uint32_t frame_size, int npushes,
                                   int force_imm32);
extern void _PyJitX64_EmitEpilogueCfiRestore(_PyJitAsm *a, uint32_t frame_size,
                                             int npushes, int force_imm32);

/* Byte size and packed save/restore of all allocatable caller-saved GPRs and
 * FPRs at [rsp + base_off]. */
extern uint32_t _PyJitX64_CallerSavedBytes(void);
extern void _PyJitX64_SaveCallerSavedAt(_PyJitAsm *a, int32_t base_off,
                                        int restore);

/* Runtime 5-byte jmp/nop patching helpers for sealed executable code. */
extern int _PyJitX64_PatchJmp5(void *at, const void *dest);
extern int _PyJitX64_PatchNop5(void *at);

#endif  /* _PY_JIT_SUPPORTED */

#endif  /* !Py_JIT_X64_MASM_H */
