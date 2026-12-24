/*
 * Shared x86-64 MacroAssembler declarations, pinned-GPR constants, direct
 * dealloc/freelist helpers, and runtime code-patching interfaces consumed by
 * method.c, trace.c, and trace_lower.c.
 *
 * X64_PIN_TSTATE (R12) and X64_PIN_FRAME (R13) match preserve_none
 * TAIL_ARG(0..1) while remaining SysV callee-saved across C helper calls.
 * Raw x86-64 encoding lives in asm.h; tier lowering lives in method.c and
 * trace*.c.
 */

#ifndef Py_JIT_X64_MASM_H
#define Py_JIT_X64_MASM_H

#ifdef _PY_JIT_SUPPORTED

#include "jit_target.h"
#include "asm.h"

/* Single source of truth for pinned method-JIT (tstate, frame) GPRs.
 * R12/R13 match clang preserve_none TAIL_ARG(0..1) while remaining SysV
 * C-ABI callee-saved across all C helper calls. */
#define X64_PIN_TSTATE       R12
#define X64_PIN_FRAME        R13

#define X64_ENDBR64_SIZE     4u
#define X64_NOP5_SIZE        5u
#define X64_STACK_PROBE_PAGE 4096u

static inline uint32_t
_PyJitX64_SavedRegs(const _PyJitAbi *entry_abi)
{
    return _PyJitTarget_SavedRegs(entry_abi);
}

/* Reserve frame_size bytes below rsp with lockstep DWARF CFI updates and
 * 4 KiB guard-page probing when above + frame_size > 4 KiB. */
extern void _PyJitX64_EmitStackAlloc(_PyJitAsm *a, uint32_t frame_size,
                                     uint32_t above, int force_imm32,
                                     const _PyJitAbi *entry_abi);

/* Unified prologue: optional CFI_REMEMBER of CIE initial rule, callee-saved
 * GPR pushes with lockstep CFI, and stack frame allocation + probing. */
extern void _PyJitX64_EmitPrologue(_PyJitAsm *a, const _PyJitAbi *entry_abi,
                                   uint32_t frame_size, int npushes,
                                   int remember_entry_cfi, int force_imm32);

/* Establish body-frame DWARF CFI at offset 0 of a split cold FDE (no machine
 * bytes emitted): optional CFI_REMEMBER of CIE initial rule, saved GPR
 * offsets, and CFA = rsp + above + frame_size. */
extern void _PyJitX64_EmitBodyFrameCfi(_PyJitAsm *a,
                                       const _PyJitAbi *entry_abi,
                                       uint32_t frame_size, int npushes,
                                       int remember_entry_cfi);

/* Unified epilogue: CFI_REMEMBER, frame pop, and callee-saved GPR pops with
 * lockstep CFI.  Pair with _PyJitX64_EmitEpilogueCfiRestore() after the
 * terminating ret/jmp when more code on the full frame follows. */
extern void _PyJitX64_EmitEpilogue(_PyJitAsm *a, const _PyJitAbi *entry_abi,
                                   uint32_t frame_size, int npushes,
                                   int force_imm32);
extern void _PyJitX64_EmitEpilogueCfiRestore(_PyJitAsm *a, uint32_t frame_size,
                                             int npushes, int force_imm32);

/* Packed save/restore of all allocatable caller-saved GPRs and FPRs at
 * [rsp + base_off]. Byte size is _PyJitCodegen_CallerSavedBytes(). */
extern void _PyJitX64_SaveCallerSavedAt(_PyJitAsm *a, int32_t base_off,
                                        int restore);

/* Direct tstate-indexed tp_dealloc dispatch & typed freelist close helpers
 * shared across Method JIT and Trace JIT. */
typedef enum {
    _PyJIT_X64_DEALLOC_NODRAIN = 0,
    _PyJIT_X64_DEALLOC_DRAIN = 1,
    _PyJIT_X64_DEALLOC_REPORT_PENDING = 2,
} _PyJitX64DeallocDrainMode;

/* Emit direct tstate_reg-indexed tp_dealloc dispatch for obj_reg (ob_refcnt==0)
 * with exact ref_tracer, GC trashcan margin/delete_later, and finalizer-queue
 * semantics.  Caller guarantees 16B-aligned RSP, caller-saved regs saved, and
 * callee-saved tstate_reg holding PyThreadState*.  In REPORT_PENDING mode,
 * writes 0/non-zero pending finalizer count into pending_reg. */
extern void _PyJitX64_EmitDirectDealloc(_PyJitAsm *a, int obj_reg,
                                        int tstate_reg, const void *c_fallback,
                                        int fallback_takes_tstate,
                                        _PyJitX64DeallocDrainMode drain_mode,
                                        int pending_reg);

/* Emit leaf-safe compact-ASCII 48B/64B freelist push for exact PyUnicode_Type
 * in obj_reg using tstate_reg->freelists.  Clobbers RAX, RDX, flags; jumps to
 * miss_label on miss (ref_tracer, non-short, interned, or full freelist),
 * falls through on push success. */
extern void _PyJitX64_EmitUnicodeFreelistClose(_PyJitAsm *a, int obj_reg,
                                               int tstate_reg,
                                               JitLabel miss_label);

/* Emit leaf-safe tuple freelist push for exact PyTuple_Type in R10 using
 * tstate_reg->freelists (handles NO_COUNTED_REFS, 1-tuple, and 2-tuple).
 * Preserves all allocatable GPRs (clobbers only R11 and flags; R10 preserved
 * on miss, unchanged on hit).  Jumps to miss_label on miss, falls through on
 * push success. */
extern void _PyJitX64_EmitTupleFreelistClose(_PyJitAsm *a, int tstate_reg,
                                             JitLabel miss_label);

/* Emit full leaf stubs with ABI: R10 = PyObject *op (ob_refcnt == 0),
 * R12 = PyThreadState *tstate; returns R10 == 0 on freelist push success or
 * R10 == op (!= 0) on miss; clobbers only R10, R11, flags. */
extern void _PyJitX64_EmitTupleFreelistCloseStub(_PyJitAsm *a);
extern void _PyJitX64_EmitUnicodeFreelistCloseStub(_PyJitAsm *a);

/* Runtime 5-byte jmp/nop patching helpers for sealed executable code. */
extern int _PyJitX64_PatchJmp5(void *at, const void *dest);
extern int _PyJitX64_PatchNop5(void *at);

#endif  /* _PY_JIT_SUPPORTED */

#endif /* !Py_JIT_X64_MASM_H */
