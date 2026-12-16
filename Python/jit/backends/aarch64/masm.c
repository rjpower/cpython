/* Layer C: Shared AArch64 MacroAssembler & runtime patching hooks
 * (Python/jit/backends/aarch64/masm.h, Python/jit/core/api/jit_asm.h,
 * Python/jit/target/api/jit_target.h).
 *
 * Tier-agnostic AArch64 code generation primitives (prologue, epilogue,
 * stack probing with lockstep DWARF CFI, caller-saved register spill/restore,
 * direct tp_dealloc dispatch) and all runtime code-patching hooks shared
 * across Method JIT and Trace JIT. */

#include "Python.h"
#include "pycore_bitutils.h"        // _Py_popcount32()
#include "pycore_ceval.h"           // _PY_FINALIZERS_PENDING_BIT
#include "pycore_jit_memory.h"
#include "jit_target.h"
#include "pycore_pythonrun.h"       // _PyOS_STACK_MARGIN_BYTES
#include "pycore_runtime.h"         // _PyRuntime
#include "pycore_tstate.h"          // _PyThreadStateImpl
#include "pycore_value.h"           // PyValue, Py_OWNED_MASK

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

#include "masm.h"

#define STACK_PROBE_UNROLL_MAX (4u * A64_STACK_PROBE_PAGE)

static inline void
assert_scratch_regs_disjoint(const _PyTraceAbi *entry_abi)
{
#ifndef NDEBUG
    assert(!(entry_abi->preserved[_PyTRACE_GPR] &
             (BIT(A64_SCRATCH0) | BIT(A64_SCRATCH1))));
    for (int i = 0; i < entry_abi->nargs[_PyTRACE_GPR]; i++) {
        assert(entry_abi->args[_PyTRACE_GPR][i] != A64_SCRATCH0 &&
               entry_abi->args[_PyTRACE_GPR][i] != A64_SCRATCH1);
    }
#else
    (void)entry_abi;
#endif
}

/* ---- Target traits & low-level assembler hooks ------------------------- */

int
_PyJitTarget_PinnedThreadReg(void)
{
    return A64_PIN_TSTATE;
}

int
_PyJitTarget_PinnedFrameReg(void)
{
    return A64_PIN_FRAME;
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
    /* Always preserve FP (x29) and LR (x30) so any BL/BLR inside JIT code
     * preserves the caller's return link and frame chain. */
    return BIT(A64_FP) | BIT(A64_LR) |
           (entry_abi->preserved[_PyTRACE_GPR] &
            _PyTraceTarget_Regs[_PyTRACE_GPR].allocatable);
}

int
_PyJitA64_EncodeBranch26(uint32_t *out_insn, uint32_t opcode,
                         const uint8_t *at, const void *dest)
{
    int64_t delta = (int64_t)((uintptr_t)dest - (uintptr_t)at);
    if ((delta & 3) != 0) {
        return -1;
    }
    int64_t imm26 = delta >> 2;
    if (imm26 < -(1LL << 25) || imm26 >= (1LL << 25)) {
        return -1;
    }
    *out_insn = (opcode & 0xFC000000u) | ((uint32_t)imm26 & 0x03FFFFFFu);
    return 0;
}

int
_PyJitTarget_PatchFixup(uint8_t *code, const _PyJitFixup *f, uintptr_t target)
{
    uint8_t *at = code + f->at;
    uintptr_t pc = (uintptr_t)at;
    switch (f->kind) {
        case _PyJIT_FIXUP_A64_BRANCH26: {
            uint32_t insn = 0;
            memcpy(&insn, at, sizeof(insn));
            if (_PyJitA64_EncodeBranch26(&insn, insn, at, (const void *)target) < 0) {
                return -1;
            }
            memcpy(at, &insn, sizeof(insn));
            return 0;
        }
        case _PyJIT_FIXUP_A64_COND19: {
            int64_t delta = (int64_t)(target - pc);
            if ((delta & 3) != 0) {
                return -1;
            }
            int64_t imm19 = delta >> 2;
            if (imm19 < -(1LL << 18) || imm19 >= (1LL << 18)) {
                return -1;
            }
            uint32_t insn = 0;
            memcpy(&insn, at, sizeof(insn));
            insn = (insn & 0xFF00001Fu) | (((uint32_t)imm19 & 0x7FFFFu) << 5);
            memcpy(at, &insn, sizeof(insn));
            return 0;
        }
        case _PyJIT_FIXUP_A64_TBZ14: {
            int64_t delta = (int64_t)(target - pc);
            if ((delta & 3) != 0) {
                return -1;
            }
            int64_t imm14 = delta >> 2;
            if (imm14 < -(1LL << 13) || imm14 >= (1LL << 13)) {
                return -1;
            }
            uint32_t insn = 0;
            memcpy(&insn, at, sizeof(insn));
            insn = (insn & 0xFFF8001Fu) | (((uint32_t)imm14 & 0x3FFFu) << 5);
            memcpy(at, &insn, sizeof(insn));
            return 0;
        }
        case _PyJIT_FIXUP_A64_ADR21: {
            int64_t delta = (int64_t)(target - pc);
            if (delta < -(1LL << 20) || delta >= (1LL << 20)) {
                return -1;
            }
            uint32_t insn = 0;
            memcpy(&insn, at, sizeof(insn));
            uint32_t lo = (uint32_t)delta & 3u;
            uint32_t hi = ((uint32_t)delta >> 2) & 0x7FFFFu;
            insn = (insn & 0x9F00001Fu) | (lo << 29) | (hi << 5);
            memcpy(at, &insn, sizeof(insn));
            return 0;
        }
        case _PyJIT_FIXUP_A64_ADRP_ADD: {
            int64_t page_delta = (int64_t)(target & ~(uintptr_t)4095u) -
                                 (int64_t)(pc & ~(uintptr_t)4095u);
            int64_t imm21 = page_delta >> 12;
            if (imm21 < -(1LL << 20) || imm21 >= (1LL << 20)) {
                return -1;
            }
            uint32_t adrp = 0, add = 0;
            memcpy(&adrp, at, sizeof(adrp));
            memcpy(&add, at + 4, sizeof(add));
            uint32_t lo = (uint32_t)imm21 & 3u;
            uint32_t hi = ((uint32_t)imm21 >> 2) & 0x7FFFFu;
            adrp = (adrp & 0x9F00001Fu) | (lo << 29) | (hi << 5);
            uint32_t lo12 = (uint32_t)(target & 4095u);
            add = (add & 0xFFC003FFu) | (lo12 << 10);
            memcpy(at, &adrp, sizeof(adrp));
            memcpy(at + 4, &add, sizeof(add));
            return 0;
        }
        case _PyJIT_FIXUP_ABS64: {
            uint64_t v = (uint64_t)target;
            memcpy(at, &v, sizeof(v));
            return 0;
        }
        default:
            return -1;
    }
}

/* ---- Unified prologue, epilogue & stack probing with lockstep CFI ------ */

static inline void
probe_stack(_PyJitAsm *a)
{
    /* Store zero word to [sp] (allocated frame space) to touch guard page. */
    a64_store(a, A64_ZR, A64_SP, 0, 8);
}

void
_PyJitA64_EmitStackAlloc(_PyJitAsm *a, uint32_t total_bytes, uint32_t cfa_base,
                         const _PyTraceAbi *entry_abi)
{
    if (total_bytes == 0) {
        return;
    }
    assert((total_bytes & 15u) == 0);
    if (cfa_base + total_bytes <= A64_STACK_PROBE_PAGE) {
        a64_sub_imm(a, A64_SP, A64_SP, (int64_t)total_bytes);
        a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_base + total_bytes);
    }
    else if (total_bytes <= STACK_PROBE_UNROLL_MAX) {
        uint32_t cfa = cfa_base;
        uint32_t rem = total_bytes;
        while (rem > A64_STACK_PROBE_PAGE) {
            a64_sub_imm(a, A64_SP, A64_SP, (int64_t)A64_STACK_PROBE_PAGE);
            cfa += A64_STACK_PROBE_PAGE;
            rem -= A64_STACK_PROBE_PAGE;
            a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, cfa);
            probe_stack(a);
        }
        a64_sub_imm(a, A64_SP, A64_SP, (int64_t)rem);
        cfa += rem;
        a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, cfa);
        probe_stack(a);
    }
    else {
        assert_scratch_regs_disjoint(entry_abi);
        uint32_t rem = total_bytes % A64_STACK_PROBE_PAGE;
        uint32_t full = total_bytes - rem;
        a64_mov_rr(a, A64_SCRATCH0, A64_SP);
        a64_cfi(a, _PyJIT_CFI_DEF_CFA, A64_SCRATCH0, cfa_base);
        a64_mov_imm(a, A64_SCRATCH1, (int64_t)full);
        int loop = _PyJitAsm_Label(a);
        _PyJitAsm_Bind(a, loop);
        a64_sub_imm(a, A64_SP, A64_SP, (int64_t)A64_STACK_PROBE_PAGE);
        probe_stack(a);
        a64_subs_imm12(a, A64_SCRATCH1, A64_SCRATCH1, 1, 1);
        a64_b_cond_short(a, A64_CC_NE, loop);
        if (rem != 0) {
            a64_sub_imm(a, A64_SP, A64_SP, (int64_t)rem);
            probe_stack(a);
        }
        a64_cfi(a, _PyJIT_CFI_DEF_CFA, A64_SP, cfa_base + total_bytes);
    }
}

void
_PyJitA64_EmitPrologueMask(_PyJitAsm *a, uint32_t saved_mask,
                           uint32_t frame_size, int npushes,
                           int remember_entry_cfi,
                           const _PyTraceAbi *entry_abi)
{
    assert(npushes == _Py_popcount32(saved_mask));
    if (remember_entry_cfi) {
        a64_cfi(a, _PyJIT_CFI_REMEMBER, 0, 0);
    }
    uint32_t total = frame_size + 8u * (uint32_t)npushes;
    if (total == 0) {
        return;
    }
    assert((total & 15u) == 0);
    _PyJitA64_EmitStackAlloc(a, total, 0, entry_abi);

    int regs[32];
    int n = 0;
    for (int r = 0; r < _PyTRACE_TARGET_NGPR; r++) {
        if (saved_mask & BIT(r)) {
            regs[n++] = r;
        }
    }
    assert(n == npushes);
    int idx = 0;
    while (idx < n) {
        int32_t disp = (int32_t)(frame_size + 8u * (uint32_t)idx);
        if (idx + 1 < n && disp >= -512 && disp <= 504 && (disp & 7) == 0) {
            a64_stp64(a, regs[idx], regs[idx + 1], A64_SP, disp);
            a64_cfi(a, _PyJIT_CFI_SAVED, (uint8_t)regs[idx],
                    (uint32_t)(npushes - idx));
            a64_cfi(a, _PyJIT_CFI_SAVED, (uint8_t)regs[idx + 1],
                    (uint32_t)(npushes - idx - 1));
            idx += 2;
        }
        else {
            a64_store(a, regs[idx], A64_SP, disp, 8);
            a64_cfi(a, _PyJIT_CFI_SAVED, (uint8_t)regs[idx],
                    (uint32_t)(npushes - idx));
            idx++;
        }
    }
}

void
_PyJitA64_EmitBodyFrameCfi(_PyJitAsm *a, uint32_t saved_mask,
                           uint32_t frame_size, int npushes,
                           int remember_entry_cfi)
{
    assert(npushes == _Py_popcount32(saved_mask));
    if (remember_entry_cfi) {
        a64_cfi(a, _PyJIT_CFI_REMEMBER, 0, 0);
    }
    uint32_t total = frame_size + 8u * (uint32_t)npushes;
    if (total > 0) {
        a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, total);
    }
    int idx = 0;
    for (int r = 0; r < _PyTRACE_TARGET_NGPR; r++) {
        if (saved_mask & BIT(r)) {
            a64_cfi(a, _PyJIT_CFI_SAVED, (uint8_t)r,
                    (uint32_t)(npushes - idx));
            idx++;
        }
    }
    assert(idx == npushes);
}

void
_PyJitA64_EmitSpAddCfi(_PyJitAsm *a, uint32_t total_bytes, uint32_t cfa_before)
{
    assert((total_bytes & 15u) == 0);
    assert(total_bytes <= cfa_before);
    uint32_t cfa = cfa_before;
    uint32_t hi = total_bytes & ~0xFFFu;
    uint32_t lo = total_bytes & 0xFFFu;
    if (hi != 0) {
        assert((hi >> 12) < 4096u);
        a64_add_imm12(a, A64_SP, A64_SP, hi >> 12, 1);
        cfa -= hi;
        a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, cfa);
    }
    if (lo != 0) {
        a64_add_imm12(a, A64_SP, A64_SP, lo, 0);
        cfa -= lo;
        a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, cfa);
    }
}

void
_PyJitA64_EmitEpilogueMask(_PyJitAsm *a, uint32_t saved_mask,
                           uint32_t frame_size, int npushes)
{
    assert(npushes == _Py_popcount32(saved_mask));
    uint32_t total = frame_size + 8u * (uint32_t)npushes;
    if (total == 0) {
        return;
    }
    assert((total & 15u) == 0);
    a64_cfi(a, _PyJIT_CFI_REMEMBER, 0, 0);

    int regs[32];
    int n = 0;
    for (int r = 0; r < _PyTRACE_TARGET_NGPR; r++) {
        if (saved_mask & BIT(r)) {
            regs[n++] = r;
        }
    }
    assert(n == npushes);
    int idx = 0;
    while (idx < n) {
        int32_t disp = (int32_t)(frame_size + 8u * (uint32_t)idx);
        if (idx + 1 < n && disp >= -512 && disp <= 504 && (disp & 7) == 0) {
            a64_ldp64(a, regs[idx], regs[idx + 1], A64_SP, disp);
            idx += 2;
        }
        else {
            a64_load(a, regs[idx], A64_SP, disp, 8, 0);
            idx++;
        }
    }
    _PyJitA64_EmitSpAddCfi(a, total, total);
}

void
_PyJitA64_EmitPrologue(_PyJitAsm *a, const _PyTraceAbi *entry_abi,
                       uint32_t frame_size, int npushes,
                       int remember_entry_cfi)
{
    _PyJitA64_EmitPrologueMask(a, _PyJitA64_SavedRegs(entry_abi), frame_size,
                               npushes, remember_entry_cfi, entry_abi);
}

void
_PyJitA64_EmitEpilogue(_PyJitAsm *a, const _PyTraceAbi *entry_abi,
                       uint32_t frame_size, int npushes)
{
    _PyJitA64_EmitEpilogueMask(a, _PyJitA64_SavedRegs(entry_abi), frame_size,
                               npushes);
}

void
_PyJitA64_EmitEpilogueCfiRestore(_PyJitAsm *a, uint32_t frame_size, int npushes)
{
    if (frame_size == 0 && npushes == 0) {
        return;
    }
    a64_cfi(a, _PyJIT_CFI_RESTORE, 0, 0);
}

/* ---- Unified caller-saved register spill / restore --------------------- */

uint32_t
_PyJitA64_CallerSavedBytes(void)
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
_PyJitA64_SaveCallerSavedAt(_PyJitAsm *a, int32_t base_off, int restore)
{
    const _PyTraceRegFile *regs = _PyTraceTarget_Regs;
    const uint32_t *preserved = _PyTraceTarget_CAbi.preserved;
    uint32_t gmask = regs[_PyTRACE_GPR].allocatable & ~preserved[_PyTRACE_GPR];
    uint32_t fmask = regs[_PyTRACE_FPR].allocatable & ~preserved[_PyTRACE_FPR];
    int32_t off = base_off;
    int gregs[32];
    int ng = 0;
    for (int r = 0; r < regs[_PyTRACE_GPR].nregs; r++) {
        if (gmask & BIT(r)) {
            gregs[ng++] = r;
        }
    }
    int i = 0;
    while (i < ng) {
        if (i + 1 < ng && off >= -512 && off <= 504 && (off & 7) == 0) {
            if (restore) {
                a64_ldp64(a, gregs[i], gregs[i + 1], A64_SP, off);
            }
            else {
                a64_stp64(a, gregs[i], gregs[i + 1], A64_SP, off);
            }
            off += 16;
            i += 2;
        }
        else {
            if (restore) {
                a64_load(a, gregs[i], A64_SP, off, 8, 0);
            }
            else {
                a64_store(a, gregs[i], A64_SP, off, 8);
            }
            off += 8;
            i++;
        }
    }
    for (int d = 0; d < regs[_PyTRACE_FPR].nregs; d++) {
        if (!(fmask & BIT(d))) {
            continue;
        }
        if (restore) {
            a64_ldr_d(a, d, A64_SP, off);
        }
        else {
            a64_str_d(a, d, A64_SP, off);
        }
        off += 8;
    }
}

/* ---- Shared direct tp_dealloc dispatch --------------------------------- */

void
_PyJitA64_EmitDirectDealloc(_PyJitAsm *a, int obj_reg, int tstate_reg,
                            const void *c_fallback, int fallback_takes_tstate,
                            _PyJitA64DeallocDrainMode drain_mode,
                            int pending_reg)
{
    assert(obj_reg != tstate_reg && obj_reg != A64_X0 && obj_reg != A64_X1 &&
           obj_reg != A64_X2);
    assert(tstate_reg != A64_X0 && tstate_reg != A64_X1 &&
           tstate_reg != A64_X2);
#if !defined(Py_DEBUG) && !defined(Py_TRACE_REFS) && \
    !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4 && _Py_STACK_GROWS_DOWN
    static_assert(sizeof(((PyObject *)0)->ob_flags) == 2,
                  "direct tp_dealloc dispatch assumes 16-bit ob_flags");
    static_assert(_PY_FINALIZERS_PENDING_BIT == (1U << 9),
                  "direct tp_dealloc drain check assumes bit 9");
    static_assert(sizeof(((_PyThreadStateImpl *)0)->finalizers.count) == 8,
                  "direct tp_dealloc pending check assumes 64-bit finalizers.count");
    int c_fallback_lbl = _PyJitAsm_Label(a);
    int do_direct = _PyJitAsm_Label(a);
    int done_call = _PyJitAsm_Label(a);

    a64_mov_imm(a, A64_X2, (int64_t)(uintptr_t)&_PyRuntime.ref_tracer.tracer_func);
    a64_load(a, A64_X2, A64_X2, 0, 8, 0);
    a64_cmp_imm(a, A64_X2, 0);
    a64_b_cond(a, A64_CC_NE, c_fallback_lbl);

    a64_load(a, A64_X2, obj_reg, (int32_t)offsetof(PyObject, ob_flags), 2, 0);
    a64_and_imm(a, A64_X2, A64_X2,
                (uint64_t)(_Py_OBJ_HAVE_GC | _Py_OBJ_NO_COUNTED_REFS));
    a64_cmp_imm(a, A64_X2, (int64_t)_Py_OBJ_HAVE_GC);
    a64_b_cond(a, A64_CC_NE, do_direct);

    a64_load(a, A64_X2, tstate_reg, (int32_t)offsetof(PyThreadState, delete_later), 8, 0);
    a64_cmp_imm(a, A64_X2, 0);
    a64_b_cond(a, A64_CC_NE, c_fallback_lbl);

    a64_mov_rr(a, A64_X1, A64_SP);
    a64_load(a, A64_X2, tstate_reg,
             (int32_t)offsetof(_PyThreadStateImpl, c_stack_soft_limit), 8, 0);
    a64_sub_rr(a, A64_X1, A64_X1, A64_X2);
    a64_mov_imm(a, A64_X2, (int64_t)8 * (int64_t)_PyOS_STACK_MARGIN_BYTES);
    a64_cmp_rr(a, A64_X1, A64_X2);
    a64_b_cond(a, A64_CC_LT, c_fallback_lbl);

    _PyJitAsm_Bind(a, do_direct);
    a64_load(a, A64_X2, obj_reg, (int32_t)offsetof(PyObject, ob_type), 8, 0);
    a64_load(a, A64_X2, A64_X2, (int32_t)offsetof(PyTypeObject, tp_dealloc), 8, 0);
    a64_mov_rr(a, A64_X0, obj_reg);
    a64_blr(a, A64_X2);
    if (drain_mode == _PyJIT_A64_DEALLOC_DRAIN) {
        a64_load(a, A64_X2, tstate_reg,
                 (int32_t)offsetof(PyThreadState, eval_breaker), 8, 0);
        a64_tst_imm(a, A64_X2, (uint64_t)_PY_FINALIZERS_PENDING_BIT);
        a64_b_cond(a, A64_CC_EQ, done_call);
        a64_mov_rr(a, A64_X0, tstate_reg);
        a64_call_abs(a, (const void *)_PyJit_DrainFinalizers);
    }
    else if (drain_mode == _PyJIT_A64_DEALLOC_REPORT_PENDING) {
        a64_load(a, pending_reg, tstate_reg,
                 (int32_t)offsetof(_PyThreadStateImpl, finalizers.count), 8, 0);
    }
    a64_b(a, done_call);

    _PyJitAsm_Bind(a, c_fallback_lbl);
    if (fallback_takes_tstate) {
        a64_mov_rr(a, A64_X0, tstate_reg);
        a64_mov_rr(a, A64_X1, obj_reg);
    }
    else {
        a64_mov_rr(a, A64_X0, obj_reg);
    }
    a64_call_abs(a, c_fallback);
    if (drain_mode == _PyJIT_A64_DEALLOC_REPORT_PENDING) {
        a64_mov_rr32(a, pending_reg, A64_X0);
    }

    _PyJitAsm_Bind(a, done_call);
#else
    if (fallback_takes_tstate) {
        a64_mov_rr(a, A64_X0, tstate_reg);
        a64_mov_rr(a, A64_X1, obj_reg);
    }
    else {
        a64_mov_rr(a, A64_X0, obj_reg);
    }
    a64_call_abs(a, c_fallback);
    if (drain_mode == _PyJIT_A64_DEALLOC_REPORT_PENDING) {
        a64_mov_rr32(a, pending_reg, A64_X0);
    }
#endif
}

/* ---- Runtime code patching hooks (_PyJitTarget_*) ---------------------- */

int
_PyJitA64_PatchBranch(void *at, const void *dest)
{
    uint32_t insn = 0;
    if (_PyJitA64_EncodeBranch26(&insn, A64_OP_B, (const uint8_t *)at, dest) < 0) {
        return -1;
    }
    if (memcmp(at, &insn, sizeof(insn)) == 0) {
        return 0;
    }
    return _PyJitMemory_Patch(at, &insn, sizeof(insn));
}

int
_PyJitA64_PatchNop(void *at)
{
    uint32_t nop = A64_OP_NOP;
    if (memcmp(at, &nop, sizeof(nop)) == 0) {
        return 0;
    }
    return _PyJitMemory_Patch(at, &nop, sizeof(nop));
}

/* Small in-reservation veneer cache so 4-byte B patching (entry diversion,
 * OSR test arming) works even when a C target is >128 MiB from the JIT
 * reservation (e.g. Linux 128 MiB reservation or Apple Silicon MAP_JIT). */
#define A64_MAX_VENEERS 8

typedef struct {
    const void *dest;
    _PyJitCode code;
} A64BranchVeneer;

static A64BranchVeneer a64_veneers[A64_MAX_VENEERS];
static int a64_nveneers = 0;

static void *
a64_get_veneer(const void *dest, int allow_alloc)
{
    for (int i = 0; i < a64_nveneers; i++) {
        if (a64_veneers[i].dest == dest && a64_veneers[i].code.start != NULL) {
            return a64_veneers[i].code.start;
        }
    }
    if (!allow_alloc || a64_nveneers >= A64_MAX_VENEERS) {
        return NULL;
    }
    _PyJitZone zone;
    _PyJitZone_Init(&zone);
    _PyJitAsm a = {.zone = &zone};
    a64_mov_imm(&a, A64_SCRATCH0, (int64_t)(uintptr_t)dest);
    a64_br(&a, A64_SCRATCH0);
    _PyJitCode code = {0};
    _PyJitPlaceOpts opts = {.pool = _PyJIT_MEM_COLD, .with_unwind = 0};
    if (_PyJitAsm_Place(&a, &opts, &code, NULL) == 0) {
        a64_veneers[a64_nveneers].dest = dest;
        a64_veneers[a64_nveneers].code = code;
        a64_nveneers++;
        _PyJitZone_Fini(&zone);
        return code.start;
    }
    _PyJitZone_Fini(&zone);
    return NULL;
}

int
_PyJitA64_EnsureDivertVeneer(const void *dest)
{
    if (a64_in_branch26_range(dest)) {
        return 0;
    }
    return a64_get_veneer(dest, 1) != NULL ? 0 : -1;
}

void
_PyJitA64_FiniDivertVeneer(void)
{
    for (int i = 0; i < a64_nveneers; i++) {
        if (a64_veneers[i].code.start != NULL) {
            _PyJitMemory_Free(&a64_veneers[i].code);
        }
    }
    a64_nveneers = 0;
}

static int
encode_branch_or_veneer(uint32_t *out_insn, const uint8_t *at,
                        const void *dest, int allow_alloc)
{
    if (_PyJitA64_EncodeBranch26(out_insn, A64_OP_B, at, dest) == 0) {
        return 0;
    }
    void *veneer = a64_get_veneer(dest, allow_alloc);
    if (veneer != NULL) {
        return _PyJitA64_EncodeBranch26(out_insn, A64_OP_B, at, veneer);
    }
    return -1;
}

int
_PyJitTarget_DivertEntry(void *entry_code, const void *dest_code)
{
    uint32_t insn = 0;
    if (encode_branch_or_veneer(&insn, (const uint8_t *)entry_code,
                                dest_code, 0) < 0) {
        return -1;
    }
    if (memcmp(entry_code, &insn, sizeof(insn)) == 0) {
        return 0;
    }
    return _PyJitMemory_Patch(entry_code, &insn, sizeof(insn));
}

int
_PyJitTarget_DivertEntryUnsealed(void *entry_code, const void *dest_code)
{
    uint32_t insn = 0;
    if (encode_branch_or_veneer(&insn, (const uint8_t *)entry_code,
                                dest_code, 0) < 0) {
        return -1;
    }
    memcpy(entry_code, &insn, sizeof(insn));
    return 0;
}

int
_PyJitTarget_DivertGate(void *gate_code, const void *dest_code)
{
    return _PyJitA64_PatchBranch(gate_code, dest_code);
}

int
_PyJitTarget_DivertGateUnsealed(void *gate_code, const void *dest_code)
{
    return _PyJitTarget_DivertEntryUnsealed(gate_code, dest_code);
}

int
_PyJitTarget_IsEntryDiverted(const void *entry_code, const void *dest_code)
{
    uint32_t want = 0;
    if (encode_branch_or_veneer(&want, (const uint8_t *)entry_code,
                                dest_code, 0) < 0) {
        return 0;
    }
    uint32_t got = 0;
    memcpy(&got, entry_code, sizeof(got));
    return got == want;
}

int
_PyJitTarget_SaveOsrSite(void *jump_slot, void *gate_slot, _PyJitPatchSaved *saved)
{
    static_assert(sizeof(saved->bytes) >= 8,
                  "_PyJitPatchSaved too small for AArch64 OSR site");
    memcpy(saved->bytes, jump_slot, 4);
    memcpy(saved->bytes + 4, gate_slot, 4);
    saved->len = 8;
    return 0;
}

int
_PyJitTarget_LinkOsrSite(void *jump_slot, void *gate_slot, void *trampoline,
                         const void *target)
{
    uint32_t j_insn = 0, g_insn = 0;
    if (encode_branch_or_veneer(&j_insn, (const uint8_t *)jump_slot,
                                target, 1) < 0) {
        return -1;
    }
    if (_PyJitA64_EncodeBranch26(&g_insn, A64_OP_B,
                                 (const uint8_t *)gate_slot, trampoline) < 0) {
        return -1;
    }
    if (_PyJitMemory_Patch(jump_slot, &j_insn, sizeof(j_insn)) < 0) {
        return -1;
    }
    if (_PyJitMemory_Patch(gate_slot, &g_insn, sizeof(g_insn)) < 0) {
        return -1;
    }
    return 0;
}

int
_PyJitTarget_TryUnlinkOsrSite(void *jump_slot, void *gate_slot,
                              const _PyJitPatchSaved *saved)
{
    assert(saved->len == 8);
    int r1 = _PyJitMemory_Patch(gate_slot, saved->bytes + 4, 4);
    int r2 = _PyJitMemory_Patch(jump_slot, saved->bytes, 4);
    return (r1 < 0 || r2 < 0) ? -1 : 0;
}

void
_PyJitTarget_UnlinkOsrSite(void *jump_slot, void *gate_slot,
                           const _PyJitPatchSaved *saved)
{
    assert(saved->len == 8);
    if (_PyJitMemory_Patch(gate_slot, saved->bytes + 4, 4) < 0) {
        Py_FatalError("trace manager: OSR gate cannot be restored");
    }
    if (_PyJitMemory_Patch(jump_slot, saved->bytes, 4) < 0) {
        Py_FatalError("trace manager: a backedge jump cannot be patched");
    }
}

int
_PyJitTarget_BypassOsrGate(void *gate_slot, const void *bypass)
{
    uint32_t g_insn = 0;
    if (_PyJitA64_EncodeBranch26(&g_insn, A64_OP_B,
                                 (const uint8_t *)gate_slot, bypass) < 0) {
        return -1;
    }
    return _PyJitMemory_Patch(gate_slot, &g_insn, sizeof(g_insn));
}

void
_PyJitTarget_RestoreOsrGate(void *gate_slot, const _PyJitPatchSaved *saved)
{
    assert(saved->len == 8);
    if (_PyJitMemory_Patch(gate_slot, saved->bytes + 4, 4) < 0) {
        Py_FatalError("trace manager: OSR gate cannot be restored");
    }
}

int
_PyJitTarget_ArmTestEntry(void *entry_code, const void *target,
                          _PyJitPatchSaved *saved)
{
    static_assert(sizeof(saved->bytes) >= 4,
                  "_PyJitPatchSaved too small for AArch64 test entry");
    uint32_t patch = 0;
    if (encode_branch_or_veneer(&patch, (const uint8_t *)entry_code,
                                target, 1) < 0) {
        return -1;
    }
    memcpy(saved->bytes, entry_code, 4);
    saved->len = 4;
    if (_PyJitMemory_Patch(entry_code, &patch, sizeof(patch)) < 0) {
        return -1;
    }
    return 0;
}

int
_PyJitTarget_TryRestorePatch(void *entry_code, const _PyJitPatchSaved *saved)
{
    assert(saved->len == 4);
    return _PyJitMemory_Patch(entry_code, saved->bytes, saved->len);
}

void
_PyJitTarget_RestorePatch(void *entry_code, const _PyJitPatchSaved *saved)
{
    if (_PyJitTarget_TryRestorePatch(entry_code, saved) < 0) {
        Py_FatalError("trace test entry: the patched jump cannot be restored");
    }
}

/* bool _PyTraceTest_BoolDirty(int64_t x): x != 0 in bit 0 and upper bits of
 * x0 set to a non-zero pattern, which AAPCS64 allows a bool return register
 * to hold; C cannot write it, so it is assembly. */
#if defined(__APPLE__)
__asm__(
    "    .text\n"
    "    .globl __PyTraceTest_BoolDirty\n"
    "    .p2align 2\n"
    "__PyTraceTest_BoolDirty:\n"
    "    cmp x0, #0\n"
    "    cset x1, ne\n"
    "    movz x0, #0xa500\n"
    "    movk x0, #0xa5a5, lsl #16\n"
    "    movk x0, #0xa5a5, lsl #32\n"
    "    movk x0, #0xa5a5, lsl #48\n"
    "    orr x0, x0, x1\n"
    "    ret\n");
#else
__asm__(
    "    .text\n"
    "    .globl _PyTraceTest_BoolDirty\n"
    "    .type _PyTraceTest_BoolDirty, %function\n"
    "    .p2align 2\n"
    "_PyTraceTest_BoolDirty:\n"
    "    cmp x0, #0\n"
    "    cset x1, ne\n"
    "    movz x0, #0xa500\n"
    "    movk x0, #0xa5a5, lsl #16\n"
    "    movk x0, #0xa5a5, lsl #32\n"
    "    movk x0, #0xa5a5, lsl #48\n"
    "    orr x0, x0, x1\n"
    "    ret\n"
    "    .size _PyTraceTest_BoolDirty, .-_PyTraceTest_BoolDirty\n");
#endif

#endif  /* _PY_JIT_SUPPORTED */
