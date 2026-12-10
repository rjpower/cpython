/* Layer C: Shared x86-64 MacroAssembler & runtime patching hooks
 * (Python/jit/backends/x86_64/jit_x64_masm.h, Include/internal/pycore_jit_asm.h,
 * Include/internal/pycore_jit_target.h).
 *
 * Tier-agnostic x86-64 code generation primitives (prologue, epilogue,
 * stack probing with lockstep DWARF CFI, caller-saved register spill/restore)
 * and all runtime code-patching hooks shared across Method JIT and Trace JIT. */

#include "Python.h"
#include "pycore_bitutils.h"        // _Py_popcount32()
#include "pycore_jit_memory.h"
#include "pycore_jit_target.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

#include "jit_x64_masm.h"

#define STACK_PROBE_UNROLL_MAX (4u * X64_STACK_PROBE_PAGE)

static const uint8_t X64_NOP5_BYTES[X64_NOP5_SIZE] = {
    0x0F, 0x1F, 0x44, 0x00, 0x00
};

#ifndef NDEBUG
static inline void
x64_assert_endbr64(const uint8_t *start)
{
    static const uint8_t endbr64_bytes[X64_ENDBR64_SIZE] = {
        0xF3, 0x0F, 0x1E, 0xFA
    };
    assert(memcmp(start, endbr64_bytes, sizeof(endbr64_bytes)) == 0);
}
#else
static inline void
x64_assert_endbr64(const uint8_t *start)
{
    (void)start;
}
#endif

static inline void
assert_scratch_regs_disjoint(const _PyTraceAbi *entry_abi)
{
#ifndef NDEBUG
    assert(!(entry_abi->preserved[_PyTRACE_GPR] & (BIT(R10) | BIT(R11))));
    for (int i = 0; i < entry_abi->nargs[_PyTRACE_GPR]; i++) {
        assert(entry_abi->args[_PyTRACE_GPR][i] != R10 &&
               entry_abi->args[_PyTRACE_GPR][i] != R11);
    }
#else
    (void)entry_abi;
#endif
}

/* ---- Target traits & low-level assembler hooks ------------------------- */

int
_PyJitTarget_PinnedThreadReg(void)
{
    return X64_PIN_TSTATE;
}

int
_PyJitTarget_PinnedFrameReg(void)
{
    return X64_PIN_FRAME;
}

uint8_t
_PyJitTarget_DwarfReg(uint8_t cls, uint8_t reg)
{
    assert(cls < _PyTRACE_NCLASSES);
    assert(reg < _PyTraceTarget_Regs[cls].nregs);
    return _PyTraceTarget_Regs[cls].dwarf[reg];
}

uint32_t
_PyJitTarget_SavedRegs(const _PyTraceAbi *entry_abi)
{
    return entry_abi->preserved[_PyTRACE_GPR] &
           _PyTraceTarget_Regs[_PyTRACE_GPR].allocatable;
}

int
_PyJitTarget_PatchFixup(uint8_t *code, const _PyJitFixup *f, uintptr_t target)
{
    int64_t rel = (int64_t)(target - (uintptr_t)(code + f->at + 4));
    if (rel != (int32_t)rel) {
        return -1;
    }
    int32_t r32 = (int32_t)rel;
    memcpy(code + f->at, &r32, sizeof(r32));
    return 0;
}

/* ---- Unified prologue, epilogue & stack probing with lockstep CFI ------ */

/* Touch [rsp] to trigger stack growth / guard-page fault without clobbering
 * any GPR (or qword [rsp], 0). */
static inline void
probe_stack(_PyJitAsm *a)
{
    x64_or_mem64_imm8(a, RSP, 0, 0);
}

void
_PyJitX64_EmitStackAlloc(_PyJitAsm *a, uint32_t frame_size, uint32_t above,
                         int force_imm32, const _PyTraceAbi *entry_abi)
{
    if (frame_size == 0 && !force_imm32) {
        return;
    }
    if (above + frame_size <= X64_STACK_PROBE_PAGE) {
        if (force_imm32) {
            x64_sub_imm32(a, RSP, (int32_t)frame_size);
        }
        else {
            x64_sub_imm(a, RSP, (int32_t)frame_size);
        }
        x64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, above + frame_size);
    }
    else if (frame_size <= STACK_PROBE_UNROLL_MAX) {
        /* Unrolled 4 KiB stack-probe steps: zero GPRs clobbered, exact CFA
         * after every subtraction. */
        uint32_t cfa = above;
        uint32_t rem = frame_size;
        while (rem > X64_STACK_PROBE_PAGE) {
            x64_sub_imm(a, RSP, (int32_t)X64_STACK_PROBE_PAGE);
            cfa += X64_STACK_PROBE_PAGE;
            rem -= X64_STACK_PROBE_PAGE;
            x64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, cfa);
            probe_stack(a);
        }
        x64_sub_imm(a, RSP, (int32_t)rem);
        cfa += rem;
        x64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, cfa);
        probe_stack(a);
    }
    else {
        /* Looped 4 KiB stack probe for frames > 16 KiB.  R10 and R11 are
         * backend scratch registers, never callee-saved and never incoming
         * argument registers in either CAbi or any TailAbi form. */
        assert_scratch_regs_disjoint(entry_abi);
        uint32_t rem = frame_size % X64_STACK_PROBE_PAGE;
        uint32_t full = frame_size - rem;
        x64_mov_rr(a, R10, RSP);
        x64_cfi(a, _PyJIT_CFI_DEF_CFA, R10, above);
        x64_lea(a, R11, RSP, NO_INDEX, 1, -(int32_t)full);
        int loop = _PyJitAsm_Label(a);
        _PyJitAsm_Bind(a, loop);
        x64_sub_imm(a, RSP, (int32_t)X64_STACK_PROBE_PAGE);
        probe_stack(a);
        x64_cmp_rr(a, RSP, R11);
        x64_jcc(a, CC_NE, loop);
        if (rem != 0) {
            x64_sub_imm(a, RSP, (int32_t)rem);
            probe_stack(a);
        }
        x64_cfi(a, _PyJIT_CFI_DEF_CFA, RSP, above + frame_size);
    }
}

void
_PyJitX64_EmitPrologue(_PyJitAsm *a, const _PyTraceAbi *entry_abi,
                       uint32_t frame_size, int npushes,
                       int remember_entry_cfi, int force_imm32)
{
    if (remember_entry_cfi) {
        x64_cfi(a, _PyJIT_CFI_REMEMBER, 0, 0);
    }
    uint32_t saved = _PyJitX64_SavedRegs(entry_abi);
    assert(npushes == _Py_popcount32(saved));
    int i = 0;
    for (int r = 0; r < _PyTRACE_TARGET_NGPR; r++) {
        if (saved & BIT(r)) {
            x64_push(a, r);
            i++;
            x64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0,
                    (uint32_t)(_PyTRACE_TARGET_ENTRY_BYTES + 8 * i));
            x64_cfi(a, _PyJIT_CFI_SAVED, (uint8_t)r, (uint32_t)(i + 1));
        }
    }
    uint32_t above = _PyTRACE_TARGET_ENTRY_BYTES + 8 * (uint32_t)npushes;
    _PyJitX64_EmitStackAlloc(a, frame_size, above, force_imm32, entry_abi);
}

void
_PyJitX64_EmitBodyFrameCfi(_PyJitAsm *a, const _PyTraceAbi *entry_abi,
                           uint32_t frame_size, int npushes,
                           int remember_entry_cfi)
{
    if (remember_entry_cfi) {
        x64_cfi(a, _PyJIT_CFI_REMEMBER, 0, 0);
    }
    uint32_t saved = _PyJitX64_SavedRegs(entry_abi);
    assert(npushes == _Py_popcount32(saved));
    int i = 0;
    for (int r = 0; r < _PyTRACE_TARGET_NGPR; r++) {
        if (saved & BIT(r)) {
            i++;
            x64_cfi(a, _PyJIT_CFI_SAVED, (uint8_t)r, (uint32_t)(i + 1));
        }
    }
    uint32_t above = _PyTRACE_TARGET_ENTRY_BYTES + 8 * (uint32_t)npushes;
    if (npushes > 0 || frame_size > 0) {
        x64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, above + frame_size);
    }
}

void
_PyJitX64_EmitEpilogue(_PyJitAsm *a, const _PyTraceAbi *entry_abi,
                       uint32_t frame_size, int npushes, int force_imm32)
{
    if (frame_size == 0 && npushes == 0 && !force_imm32) {
        return;
    }
    x64_cfi(a, _PyJIT_CFI_REMEMBER, 0, 0);
    if (frame_size > 0 || force_imm32) {
        if (force_imm32) {
            x64_add_imm32(a, RSP, (int32_t)frame_size);
        }
        else {
            x64_add_imm(a, RSP, (int32_t)frame_size);
        }
        x64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0,
                (uint32_t)(_PyTRACE_TARGET_ENTRY_BYTES + 8 * npushes));
    }
    uint32_t saved = _PyJitX64_SavedRegs(entry_abi);
    int i = npushes;
    for (int r = _PyTRACE_TARGET_NGPR - 1; r >= 0; r--) {
        if (saved & BIT(r)) {
            x64_pop(a, r);
            i--;
            x64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0,
                    (uint32_t)(_PyTRACE_TARGET_ENTRY_BYTES + 8 * i));
        }
    }
}

void
_PyJitX64_EmitEpilogueCfiRestore(_PyJitAsm *a, uint32_t frame_size,
                                 int npushes, int force_imm32)
{
    if (frame_size == 0 && npushes == 0 && !force_imm32) {
        return;
    }
    x64_cfi(a, _PyJIT_CFI_RESTORE, 0, 0);
}

/* ---- Unified caller-saved register spill / restore --------------------- */

uint32_t
_PyJitX64_CallerSavedBytes(void)
{
    const _PyTraceRegFile *regs = _PyTraceTarget_Regs;
    const uint32_t *preserved = _PyTraceTarget_CAbi.preserved;
    uint32_t ngpr = (uint32_t)_Py_popcount32(
        regs[_PyTRACE_GPR].allocatable & ~preserved[_PyTRACE_GPR]);
    uint32_t nfpr = (uint32_t)_Py_popcount32(
        regs[_PyTRACE_FPR].allocatable & ~preserved[_PyTRACE_FPR]);
    return 8u * (ngpr + nfpr);
}

void
_PyJitX64_SaveCallerSavedAt(_PyJitAsm *a, int32_t base_off, int restore)
{
    const _PyTraceRegFile *regs = _PyTraceTarget_Regs;
    const uint32_t *preserved = _PyTraceTarget_CAbi.preserved;
    int32_t off = base_off;
    for (int r = 0; r < regs[_PyTRACE_GPR].nregs; r++) {
        if (!(regs[_PyTRACE_GPR].allocatable & ~preserved[_PyTRACE_GPR] & BIT(r))) {
            continue;
        }
        if (restore) {
            x64_load(a, r, RSP, NO_INDEX, 1, off, 8, 0);
        }
        else {
            x64_store(a, r, RSP, NO_INDEX, 1, off, 8);
        }
        off += 8;
    }
    for (int x = 0; x < regs[_PyTRACE_FPR].nregs; x++) {
        if (!(regs[_PyTRACE_FPR].allocatable & ~preserved[_PyTRACE_FPR] & BIT(x))) {
            continue;
        }
        if (restore) {
            x64_movsd_load(a, x, RSP, off);
        }
        else {
            x64_movsd_store(a, x, RSP, off);
        }
        off += 8;
    }
}

/* ---- Runtime code patching hooks (_PyJitTarget_*) ---------------------- */

static int
x64_encode_jmp5(uint8_t jmp_out[5], const uint8_t *at, const void *dest)
{
    int64_t rel = (int64_t)((uintptr_t)dest - (uintptr_t)(at + 5));
    if (rel != (int32_t)rel) {
        return -1;
    }
    int32_t rel32 = (int32_t)rel;
    jmp_out[0] = 0xE9;
    memcpy(jmp_out + 1, &rel32, sizeof(rel32));
    return 0;
}

int
_PyJitX64_PatchJmp5(void *at, const void *dest)
{
    uint8_t patch[5];
    if (x64_encode_jmp5(patch, (const uint8_t *)at, dest) < 0) {
        return -1;
    }
    return _PyJitMemory_Patch(at, patch, sizeof(patch));
}

int
_PyJitX64_PatchNop5(void *at)
{
    return _PyJitMemory_Patch(at, X64_NOP5_BYTES, sizeof(X64_NOP5_BYTES));
}

int
_PyJitTarget_DivertEntry(void *entry_code, const void *dest_code)
{
    uint8_t *start = (uint8_t *)entry_code;
    x64_assert_endbr64(start);
    uint8_t *at = start + X64_ENDBR64_SIZE;
    uint8_t patch[5];
    if (x64_encode_jmp5(patch, at, dest_code) < 0) {
        return -1;
    }
    if (memcmp(at, patch, sizeof(patch)) == 0) {
        return 0;
    }
    return _PyJitMemory_Patch(at, patch, sizeof(patch));
}

int
_PyJitTarget_DivertEntryUnsealed(void *entry_code, const void *dest_code)
{
    uint8_t *start = (uint8_t *)entry_code;
    x64_assert_endbr64(start);
    uint8_t *at = start + X64_ENDBR64_SIZE;
    return x64_encode_jmp5(at, at, dest_code);
}

int
_PyJitTarget_DivertGate(void *gate_code, const void *dest_code)
{
    uint8_t *gate = (uint8_t *)gate_code;
    uint8_t patch[5];
    if (x64_encode_jmp5(patch, gate, dest_code) < 0) {
        return -1;
    }
    if (memcmp(gate, patch, sizeof(patch)) == 0) {
        return 0;
    }
    return _PyJitMemory_Patch(gate, patch, sizeof(patch));
}

int
_PyJitTarget_DivertGateUnsealed(void *gate_code, const void *dest_code)
{
    uint8_t *gate = (uint8_t *)gate_code;
    return x64_encode_jmp5(gate, gate, dest_code);
}

int
_PyJitTarget_IsEntryDiverted(const void *entry_code, const void *dest_code)
{
    const uint8_t *at = (const uint8_t *)entry_code + X64_ENDBR64_SIZE;
    int32_t rel32;
    memcpy(&rel32, at + 1, sizeof(rel32));
    return at[0] == 0xE9 &&
           (uintptr_t)(at + 5) + (intptr_t)rel32 == (uintptr_t)dest_code;
}

int
_PyJitTarget_SaveOsrSite(void *jump_slot, void *gate_slot, _PyJitPatchSaved *saved)
{
    static_assert(sizeof(saved->bytes) >= 9,
                  "_PyJitPatchSaved too small for x86-64 OSR site");
    memcpy(saved->bytes, jump_slot, 4);
    memcpy(saved->bytes + 4, gate_slot, 5);
    saved->len = 9;
    return 0;
}

int
_PyJitTarget_LinkOsrSite(void *jump_slot, void *gate_slot, void *trampoline,
                         const void *target)
{
    uint8_t *jump = (uint8_t *)jump_slot;
    uint8_t *gate = (uint8_t *)gate_slot;
    int64_t rel = (int64_t)((uintptr_t)target - (uintptr_t)(jump + 4));
    if (rel != (int32_t)rel) {
        return -1;
    }
    uint8_t gjmp[5];
    if (x64_encode_jmp5(gjmp, gate, trampoline) < 0) {
        return -1;
    }
    int32_t rel32 = (int32_t)rel;
    if (_PyJitMemory_Patch(jump, &rel32, sizeof(rel32)) < 0) {
        return -1;
    }
    if (_PyJitMemory_Patch(gate, gjmp, sizeof(gjmp)) < 0) {
        return -1;
    }
    return 0;
}

int
_PyJitTarget_TryUnlinkOsrSite(void *jump_slot, void *gate_slot,
                              const _PyJitPatchSaved *saved)
{
    assert(saved->len == 9);
    int r1 = _PyJitMemory_Patch(gate_slot, saved->bytes + 4, 5);
    int r2 = _PyJitMemory_Patch(jump_slot, saved->bytes, 4);
    return (r1 < 0 || r2 < 0) ? -1 : 0;
}

void
_PyJitTarget_UnlinkOsrSite(void *jump_slot, void *gate_slot,
                           const _PyJitPatchSaved *saved)
{
    assert(saved->len == 9);
    if (_PyJitMemory_Patch(gate_slot, saved->bytes + 4, 5) < 0) {
        Py_FatalError("trace manager: OSR gate cannot be restored");
    }
    if (_PyJitMemory_Patch(jump_slot, saved->bytes, 4) < 0) {
        Py_FatalError("trace manager: a backedge jump cannot be patched");
    }
}

int
_PyJitTarget_ArmTestEntry(void *entry_code, const void *target,
                          _PyJitPatchSaved *saved)
{
    static_assert(sizeof(saved->bytes) >= 5,
                  "_PyJitPatchSaved too small for x86-64 test entry");
    uint8_t *at = (uint8_t *)entry_code + X64_ENDBR64_SIZE;
    uint8_t patch[5];
    if (x64_encode_jmp5(patch, at, target) < 0) {
        return -1;
    }
    memcpy(saved->bytes, at, 5);
    saved->len = 5;
    if (_PyJitMemory_Patch(at, patch, sizeof(patch)) < 0) {
        return -1;
    }
    return 0;
}

int
_PyJitTarget_TryRestorePatch(void *entry_code, const _PyJitPatchSaved *saved)
{
    assert(saved->len == 5);
    uint8_t *at = (uint8_t *)entry_code + X64_ENDBR64_SIZE;
    return _PyJitMemory_Patch(at, saved->bytes, saved->len);
}

void
_PyJitTarget_RestorePatch(void *entry_code, const _PyJitPatchSaved *saved)
{
    if (_PyJitTarget_TryRestorePatch(entry_code, saved) < 0) {
        Py_FatalError("trace test entry: the patched jump cannot be restored");
    }
}

/* bool _PyTraceTest_BoolDirty(int64_t x): x != 0 in al and every other bit
 * of rax set to a pattern, which SysV allows a bool's register to hold; C
 * cannot write it, so it is assembly. */
__asm__(
    "    .text\n"
    "    .globl _PyTraceTest_BoolDirty\n"
    "    .type _PyTraceTest_BoolDirty, @function\n"
    "_PyTraceTest_BoolDirty:\n"
    "    movabsq $0xa5a5a5a5a5a5a5ff, %rax\n"
    "    testq %rdi, %rdi\n"
    "    setne %al\n"
    "    ret\n"
    "    .size _PyTraceTest_BoolDirty, .-_PyTraceTest_BoolDirty\n");

#endif  /* _PY_JIT_SUPPORTED */
