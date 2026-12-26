/*
 * Shared x86-64 MacroAssembler implementation (masm.h) and target patching
 * hooks used across Method JIT and Trace JIT: prologues, epilogues, stack
 * probing, caller-saved spills, direct tp_dealloc / freelist closes, and
 * 5-byte jmp/nop site patching.
 *
 * Stack allocations emit lockstep DWARF CFI rows and 4 KiB guard-page probes,
 * and runtime entry patches preserve the leading CET ENDBR64 landing pad.
 * Tier-specific ABI tables, instruction selection, and entry gates live in
 * trace*.c and method.c.
 */

#include "Python.h"
#include "pycore_bitutils.h"        // _Py_popcount32()
#include "pycore_ceval.h"           // _PY_FINALIZERS_PENDING_BIT
#include "pycore_freelist_state.h"  // struct _Py_freelists
#include "pycore_jit_memory.h"
#define PYJIT_ALLOW_IR_IMPL 1
#include "ir_impl.h"
#include "jit_target.h"
#include "pycore_pythonrun.h"       // _PyOS_STACK_MARGIN_BYTES
#include "pycore_runtime.h"         // _PyRuntime
#include "pycore_tstate.h"          // _PyThreadStateImpl
#include "pycore_unicodeobject.h"   // _Py_UNICODE_FL_*
#include "pycore_value.h"           // PyValue, Py_OWNED_MASK

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

#include "masm.h"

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
assert_scratch_regs_disjoint(const _PyJitAbi *entry_abi)
{
#ifndef NDEBUG
    assert(!(entry_abi->preserved[_PyJIT_GPR] & (BIT(R10) | BIT(R11))));
    for (int i = 0; i < entry_abi->nargs[_PyJIT_GPR]; i++) {
        assert(entry_abi->args[_PyJIT_GPR][i] != R10 &&
               entry_abi->args[_PyJIT_GPR][i] != R11);
    }
#else
    (void)entry_abi;
#endif
}

/* ---- Target traits & low-level assembler hooks ---- */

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

uint32_t
_PyJitTarget_SavedRegs(const _PyJitAbi *entry_abi)
{
    return entry_abi->preserved[_PyJIT_GPR] &
           _PyJitTarget_Regs[_PyJIT_GPR].allocatable;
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

/* ---- Unified prologue, epilogue & stack probing with lockstep CFI ---- */

/* Touch [rsp] to trigger stack growth / guard-page fault without clobbering
 * any GPR (or qword [rsp], 0). */
static inline void
probe_stack(_PyJitAsm *a)
{
    x64_or_mem64_imm8(a, RSP, 0, 0);
}

void
_PyJitX64_EmitStackAlloc(_PyJitAsm *a, uint32_t frame_size, uint32_t above,
                         int force_imm32, const _PyJitAbi *entry_abi)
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
        JitLabel loop = _PyJitAsm_NewLabel(a);
        _PyJitAsm_BindLabel(a, loop);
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
_PyJitX64_EmitPrologue(_PyJitAsm *a, const _PyJitAbi *entry_abi,
                       uint32_t frame_size, int npushes,
                       int remember_entry_cfi, int force_imm32)
{
    if (remember_entry_cfi) {
        x64_cfi(a, _PyJIT_CFI_REMEMBER, 0, 0);
    }
    uint32_t saved = _PyJitX64_SavedRegs(entry_abi);
    assert(npushes == _Py_popcount32(saved));
    int i = 0;
    for (int r = 0; r < _PyJIT_TARGET_NGPR; r++) {
        if (saved & BIT(r)) {
            x64_push(a, r);
            i++;
            x64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0,
                    (uint32_t)(_PyJIT_TARGET_ENTRY_BYTES + 8 * i));
            x64_cfi(a, _PyJIT_CFI_SAVED, (uint8_t)r, (uint32_t)(i + 1));
        }
    }
    uint32_t above = _PyJIT_TARGET_ENTRY_BYTES + 8 * (uint32_t)npushes;
    _PyJitX64_EmitStackAlloc(a, frame_size, above, force_imm32, entry_abi);
}

void
_PyJitX64_EmitBodyFrameCfi(_PyJitAsm *a, const _PyJitAbi *entry_abi,
                           uint32_t frame_size, int npushes,
                           int remember_entry_cfi)
{
    if (remember_entry_cfi) {
        x64_cfi(a, _PyJIT_CFI_REMEMBER, 0, 0);
    }
    uint32_t saved = _PyJitX64_SavedRegs(entry_abi);
    assert(npushes == _Py_popcount32(saved));
    int i = 0;
    for (int r = 0; r < _PyJIT_TARGET_NGPR; r++) {
        if (saved & BIT(r)) {
            i++;
            x64_cfi(a, _PyJIT_CFI_SAVED, (uint8_t)r, (uint32_t)(i + 1));
        }
    }
    uint32_t above = _PyJIT_TARGET_ENTRY_BYTES + 8 * (uint32_t)npushes;
    if (npushes > 0 || frame_size > 0) {
        x64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, above + frame_size);
    }
}

void
_PyJitX64_EmitEpilogue(_PyJitAsm *a, const _PyJitAbi *entry_abi,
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
                (uint32_t)(_PyJIT_TARGET_ENTRY_BYTES + 8 * npushes));
    }
    uint32_t saved = _PyJitX64_SavedRegs(entry_abi);
    int i = npushes;
    for (int r = _PyJIT_TARGET_NGPR - 1; r >= 0; r--) {
        if (saved & BIT(r)) {
            x64_pop(a, r);
            i--;
            x64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0,
                    (uint32_t)(_PyJIT_TARGET_ENTRY_BYTES + 8 * i));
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

/* ---- Unified caller-saved register spill / restore ---- */

void
_PyJitX64_SaveCallerSavedAt(_PyJitAsm *a, int32_t base_off, int restore)
{
    const _PyJitRegFile *regs = _PyJitTarget_Regs;
    const uint32_t *preserved = _PyJitTarget_CAbi.preserved;
    int32_t off = base_off;
    for (int r = 0; r < regs[_PyJIT_GPR].nregs; r++) {
        if (!(regs[_PyJIT_GPR].allocatable & ~preserved[_PyJIT_GPR] & BIT(r))) {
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
    for (int x = 0; x < regs[_PyJIT_FPR].nregs; x++) {
        if (!(regs[_PyJIT_FPR].allocatable & ~preserved[_PyJIT_FPR] & BIT(x))) {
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

/* ---- Shared direct tp_dealloc & typed freelist close emitters ---- */

void
_PyJitX64_EmitDirectDealloc(_PyJitAsm *a, int obj_reg, int tstate_reg,
                            const void *c_fallback, int fallback_takes_tstate,
                            _PyJitX64DeallocDrainMode drain_mode,
                            int pending_reg)
{
    assert(obj_reg != tstate_reg && obj_reg != RAX && obj_reg != RDX &&
           obj_reg != RDI && obj_reg != RSI);
    assert(tstate_reg != RAX && tstate_reg != RDX &&
           tstate_reg != RDI && tstate_reg != RSI);
#if !defined(Py_DEBUG) && !defined(Py_TRACE_REFS) && \
    !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4 && _Py_STACK_GROWS_DOWN
    static_assert(sizeof(((PyObject *)0)->ob_flags) == 2,
                  "direct tp_dealloc dispatch assumes 16-bit ob_flags");
    static_assert(_PY_FINALIZERS_PENDING_BIT == (1U << 9),
                  "direct tp_dealloc drain check assumes bit 9");
    static_assert(sizeof(((_PyThreadStateImpl *)0)->finalizers.count) == 8,
                  "direct tp_dealloc pending check assumes 64-bit finalizers.count");
    JitLabel c_fallback_lbl = _PyJitAsm_NewLabel(a);
    JitLabel do_direct = _PyJitAsm_NewLabel(a);
    JitLabel done_call = _PyJitAsm_NewLabel(a);

    x64_mov_imm(a, RAX, (int64_t)(uintptr_t)&_PyRuntime.ref_tracer.tracer_func);
    x64_cmp_mem64_imm8(a, RAX, 0, 0);
    x64_jcc(a, CC_NE, c_fallback_lbl);

    x64_load(a, RAX, obj_reg, NO_INDEX, 1, (int32_t)offsetof(PyObject, ob_flags), 2, 0);
    x64_and_imm(a, RAX, (int32_t)(_Py_OBJ_HAVE_GC | _Py_OBJ_NO_COUNTED_REFS));
    x64_cmp_imm(a, RAX, (int32_t)_Py_OBJ_HAVE_GC);
    x64_jcc(a, CC_NE, do_direct);

    x64_cmp_mem64_imm8(a, tstate_reg,
                       (int32_t)offsetof(PyThreadState, delete_later), 0);
    x64_jcc(a, CC_NE, c_fallback_lbl);
    x64_mov_rr(a, RAX, RSP);
    x64_load(a, RDX, tstate_reg, NO_INDEX, 1,
             (int32_t)offsetof(_PyThreadStateImpl, c_stack_soft_limit), 8, 0);
    x64_sub_rr(a, RAX, RDX);
    x64_mov_imm(a, RDX, (int64_t)8 * (int64_t)_PyOS_STACK_MARGIN_BYTES);
    x64_cmp_rr(a, RAX, RDX);
    x64_jcc(a, CC_L, c_fallback_lbl);

    _PyJitAsm_BindLabel(a, do_direct);
    x64_load(a, RAX, obj_reg, NO_INDEX, 1, (int32_t)offsetof(PyObject, ob_type), 8, 0);
    x64_load(a, RAX, RAX, NO_INDEX, 1, (int32_t)offsetof(PyTypeObject, tp_dealloc), 8, 0);
    x64_mov_rr(a, RDI, obj_reg);
    x64_call_r64(a, RAX);
    if (drain_mode == _PyJIT_X64_DEALLOC_DRAIN) {
        x64_test_mem8_imm(a, tstate_reg,
                          (int32_t)offsetof(PyThreadState, eval_breaker) + 1,
                          (uint8_t)(_PY_FINALIZERS_PENDING_BIT >> 8));
        x64_jcc(a, CC_E, done_call);
        x64_mov_rr(a, RDI, tstate_reg);
        x64_call_abs(a, (const void *)_PyJit_DrainFinalizers);
    }
    else if (drain_mode == _PyJIT_X64_DEALLOC_REPORT_PENDING) {
        static_assert((_PY_FINALIZERS_PENDING_BIT | _PY_EVAL_LOOP_SWITCH_BIT) <= 0x7FFFFFFFu,
                      "eval_breaker pending/switch mask must fit in imm32");
        x64_load(a, pending_reg, tstate_reg, NO_INDEX, 1,
                 (int32_t)offsetof(PyThreadState, eval_breaker), 4, 0);
        x64_and_imm(a, pending_reg,
                    (int32_t)(_PY_FINALIZERS_PENDING_BIT | _PY_EVAL_LOOP_SWITCH_BIT));
    }
    x64_jmp(a, done_call);

    _PyJitAsm_BindLabel(a, c_fallback_lbl);
    if (fallback_takes_tstate) {
        x64_mov_rr(a, RDI, tstate_reg);
        x64_mov_rr(a, RSI, obj_reg);
    }
    else {
        x64_mov_rr(a, RDI, obj_reg);
    }
    x64_call_abs(a, c_fallback);
    if (drain_mode == _PyJIT_X64_DEALLOC_REPORT_PENDING) {
        x64_mov_rr32(a, pending_reg, RAX);
    }

    _PyJitAsm_BindLabel(a, done_call);
#else
    if (fallback_takes_tstate) {
        x64_mov_rr(a, RDI, tstate_reg);
        x64_mov_rr(a, RSI, obj_reg);
    }
    else {
        x64_mov_rr(a, RDI, obj_reg);
    }
    x64_call_abs(a, c_fallback);
    if (drain_mode == _PyJIT_X64_DEALLOC_REPORT_PENDING) {
        x64_mov_rr32(a, pending_reg, RAX);
    }
#endif
}

void
_PyJitX64_EmitUnicodeFreelistClose(_PyJitAsm *a, int obj_reg, int tstate_reg,
                                   JitLabel miss_label)
{
    assert(obj_reg != tstate_reg && obj_reg != RAX && obj_reg != RDX &&
           tstate_reg != RAX && tstate_reg != RDX);
#if !defined(Py_GIL_DISABLED) && !defined(Py_REF_DEBUG) && \
    !defined(Py_TRACE_REFS) && !defined(Py_DEBUG) && !defined(Py_STATS) && \
    SIZEOF_VOID_P > 4 && defined(_Py_NO_GC_HEAD) && \
    defined(_Py_COMPACT_ASCII_OBJECT)
    static_assert(offsetof(PyObject, ob_refcnt) == 0,
                  "unicode freelist close assumes ob_refcnt at offset 0");
    static_assert(sizeof(((PyObject *)0)->ob_flags) == 2,
                  "unicode freelist close assumes 16-bit ob_flags");
    static_assert(sizeof(((struct _Py_freelist *)0)->size) == 8,
                  "unicode freelist close assumes 8-byte _Py_freelist.size");
    static_assert((_Py_UNICODE_FL_MASK &
                   (_Py_STATIC_FLAG_BITS | _Py_OBJ_NO_COUNTED_REFS |
                    _Py_OBJ_HAVE_GC | _PyUnicode_STATE_INTERNED_MASK |
                    _PyUnicode_STATE_KIND_MASK |
                    _PyUnicode_STATE_COMPACT_ASCII_MASK)) == 0,
                  "unicode freelist tag bits overlap other ob_flags bits");
    static_assert((_Py_UNICODE_FL_48 & _Py_UNICODE_FL_MASK) == _Py_UNICODE_FL_48 &&
                  (_Py_UNICODE_FL_64 & _Py_UNICODE_FL_MASK) == _Py_UNICODE_FL_64 &&
                  (_Py_UNICODE_FL_48 & _Py_UNICODE_FL_64) == 0,
                  "unicode freelist 48B/64B tags must lie inside mask");
    JitLabel u_try64 = _PyJitAsm_NewLabel(a);
    JitLabel u_push = _PyJitAsm_NewLabel(a);

    x64_mov_imm(a, RAX, (int64_t)(uintptr_t)&_PyRuntime.ref_tracer.tracer_func);
    x64_cmp_mem64_imm8(a, RAX, 0, 0);
    x64_jcc(a, CC_NE, miss_label);

    x64_load(a, RDX, obj_reg, NO_INDEX, 1, (int32_t)offsetof(PyObject, ob_flags), 2, 0);
    x64_test_imm32(a, RDX, (int32_t)_Py_UNICODE_FL_MASK);
    x64_jcc(a, CC_E, miss_label);
    x64_test_imm32(a, RDX, (int32_t)_PyUnicode_STATE_INTERNED_MASK);
    x64_jcc(a, CC_NE, miss_label);

    x64_load(a, RAX, tstate_reg, NO_INDEX, 1,
             (int32_t)offsetof(PyThreadState, freelists), 8, 0);
    x64_test_imm32(a, RDX, (int32_t)_Py_UNICODE_FL_48);
    x64_jcc(a, CC_E, u_try64);
    x64_add_imm(a, RAX, (int32_t)offsetof(struct _Py_freelists, ascii_48));
    x64_jmp(a, u_push);

    _PyJitAsm_BindLabel(a, u_try64);
    x64_add_imm(a, RAX, (int32_t)offsetof(struct _Py_freelists, ascii_64));

    _PyJitAsm_BindLabel(a, u_push);
    x64_load(a, RDX, RAX, NO_INDEX, 1, (int32_t)offsetof(struct _Py_freelist, size), 8, 0);
    x64_cmp_imm(a, RDX, (int32_t)Py_ascii_short_MAXFREELIST);
    x64_jcc(a, CC_AE, miss_label);
    x64_add_imm(a, RDX, 1);
    x64_store(a, RDX, RAX, NO_INDEX, 1, (int32_t)offsetof(struct _Py_freelist, size), 8);
    x64_load(a, RDX, RAX, NO_INDEX, 1, (int32_t)offsetof(struct _Py_freelist, freelist), 8, 0);
    x64_store(a, RDX, obj_reg, NO_INDEX, 1, 0, 8);
    x64_store(a, obj_reg, RAX, NO_INDEX, 1, (int32_t)offsetof(struct _Py_freelist, freelist), 8);
#else
    x64_jmp(a, miss_label);
#endif
}

void
_PyJitX64_EmitTupleFreelistClose(_PyJitAsm *a, int tstate_reg,
                                 JitLabel miss_label)
{
    assert(tstate_reg != R10 && tstate_reg != R11 && tstate_reg != RAX &&
           tstate_reg != RCX && tstate_reg != RDX);
#if !defined(Py_GIL_DISABLED) && !defined(Py_REF_DEBUG) && \
    !defined(Py_TRACE_REFS) && !defined(Py_DEBUG) && !defined(Py_STATS) && \
    SIZEOF_VOID_P > 4 && defined(_Py_NO_GC_HEAD)
    static_assert(offsetof(PyObject, ob_refcnt) == 0,
                  "tuple freelist close assumes ob_refcnt at offset 0");
    static_assert(sizeof(((PyObject *)0)->ob_refcnt) == 4,
                  "tuple freelist close assumes 32-bit ob_refcnt");
    static_assert(sizeof(((PyVarObject *)0)->ob_size) == 8,
                  "tuple freelist close assumes 64-bit ob_size");
    static_assert(sizeof(struct _Py_freelist) == 16,
                  "tuple freelist close assumes 16-byte _Py_freelist");
    static_assert(sizeof(((struct _Py_freelist *)0)->size) == 8,
                  "tuple freelist close assumes 8-byte _Py_freelist.size");
    static_assert(sizeof(PyValue) == 8,
                  "tuple freelist close assumes 8-byte PyValue");
    JitLabel t_try_counted = _PyJitAsm_NewLabel(a);
    JitLabel t_try2 = _PyJitAsm_NewLabel(a);
    JitLabel t_miss_rdx = _PyJitAsm_NewLabel(a);
    JitLabel t_miss_2 = _PyJitAsm_NewLabel(a);
    JitLabel t_miss_3 = _PyJitAsm_NewLabel(a);
    JitLabel t1_push = _PyJitAsm_NewLabel(a);
    JitLabel t2_e0_done = _PyJitAsm_NewLabel(a);
    JitLabel t2_e1_done = _PyJitAsm_NewLabel(a);
    JitLabel t2_dec0_done = _PyJitAsm_NewLabel(a);
    JitLabel t2_dec1_done = _PyJitAsm_NewLabel(a);
    JitLabel t_hit = _PyJitAsm_NewLabel(a);

    x64_mov_imm(a, R11, (int64_t)(uintptr_t)&_PyRuntime.ref_tracer.tracer_func);
    x64_cmp_mem64_imm8(a, R11, 0, 0);
    x64_jcc(a, CC_NE, miss_label);

    /* Fast path A: _Py_OBJ_NO_COUNTED_REFS (no counted elements, not GC-tracked, size > 0) */
    x64_load(a, R11, R10, NO_INDEX, 1, (int32_t)offsetof(PyObject, ob_flags), 2, 0);
    x64_test_imm32(a, R11, (int32_t)_Py_OBJ_NO_COUNTED_REFS);
    x64_jcc(a, CC_E, t_try_counted);

    x64_load(a, R11, R10, NO_INDEX, 1, (int32_t)offsetof(PyVarObject, ob_size), 8, 0);
    x64_sub_imm(a, R11, 1);
    x64_cmp_imm(a, R11, (int32_t)PyTuple_MAXSAVESIZE);
    x64_jcc(a, CC_AE, miss_label);
    x64_shl_imm(a, R11, 4);
    x64_push(a, RDX);
    x64_load(a, RDX, tstate_reg, NO_INDEX, 1, (int32_t)offsetof(PyThreadState, freelists), 8, 0);
    x64_add_rr(a, R11, RDX);
    x64_add_imm(a, R11, (int32_t)offsetof(struct _Py_freelists, tuples));
    x64_load(a, RDX, R11, NO_INDEX, 1, (int32_t)offsetof(struct _Py_freelist, size), 8, 0);
    x64_cmp_imm(a, RDX, (int32_t)Py_tuple_MAXFREELIST);
    x64_jcc(a, CC_AE, t_miss_rdx);
    x64_add_imm(a, RDX, 1);
    x64_store(a, RDX, R11, NO_INDEX, 1, (int32_t)offsetof(struct _Py_freelist, size), 8);
    x64_load(a, RDX, R11, NO_INDEX, 1, (int32_t)offsetof(struct _Py_freelist, freelist), 8, 0);
    x64_store(a, RDX, R10, NO_INDEX, 1, 0, 8);
    x64_store(a, R10, R11, NO_INDEX, 1, (int32_t)offsetof(struct _Py_freelist, freelist), 8);
    x64_pop(a, RDX);
    x64_jmp(a, t_hit);

    /* Dispatch counted 1- and 2-tuples whose elements won't drop to 0.
     * Only recycle uncounted tuples inline; tracked/counted tuples need
     * generations[0].count-- in tuple_dealloc before entering the freelist. */
    _PyJitAsm_BindLabel(a, t_try_counted);
    x64_load(a, R11, R10, NO_INDEX, 1, (int32_t)offsetof(PyObject, ob_gc_bits), 1, 0);
    x64_test_imm32(a, R11, (int32_t)_PyGC_BITS_UNCOUNTED);
    x64_jcc(a, CC_E, miss_label);
    x64_load(a, R11, R10, NO_INDEX, 1, (int32_t)offsetof(PyVarObject, ob_size), 8, 0);
    x64_cmp_imm(a, R11, 2);
    x64_jcc(a, CC_E, t_try2);
    x64_cmp_imm(a, R11, 1);
    x64_jcc(a, CC_NE, miss_label);

    /* Fast path C: 1-tuple whose element is uncounted or has refcnt >= 2. */
    x64_load(a, R11, tstate_reg, NO_INDEX, 1, (int32_t)offsetof(PyThreadState, freelists), 8, 0);
    x64_add_imm(a, R11, (int32_t)offsetof(struct _Py_freelists, tuples[0]));
    x64_push(a, RDX);
    x64_load(a, RDX, R11, NO_INDEX, 1, (int32_t)offsetof(struct _Py_freelist, size), 8, 0);
    x64_cmp_imm(a, RDX, (int32_t)Py_tuple_MAXFREELIST);
    x64_jcc(a, CC_AE, t_miss_rdx);
    x64_push(a, RAX);
    x64_load(a, RAX, R10, NO_INDEX, 1, (int32_t)offsetof(PyTupleObject, ob_item), 8, 0);
    x64_test_rr(a, RAX, RAX);
    x64_jcc(a, CC_E, t1_push);
    x64_mov_imm(a, RDX, (int64_t)Py_OWNED_MASK);
    x64_test_rr(a, RAX, RDX);
    x64_jcc(a, CC_NE, t1_push);
    x64_load(a, RDX, RAX, NO_INDEX, 1, (int32_t)offsetof(PyObject, ob_refcnt), 4, 1);
    x64_cmp_imm(a, RDX, 2);
    x64_jcc(a, CC_L, t_miss_2);
    x64_dec_mem(a, RAX, (int32_t)offsetof(PyObject, ob_refcnt), 4);
    _PyJitAsm_BindLabel(a, t1_push);
    x64_load(a, RAX, R11, NO_INDEX, 1, (int32_t)offsetof(struct _Py_freelist, freelist), 8, 0);
    x64_store(a, RAX, R10, NO_INDEX, 1, 0, 8);
    x64_store(a, R10, R11, NO_INDEX, 1, (int32_t)offsetof(struct _Py_freelist, freelist), 8);
    x64_inc_mem(a, R11, (int32_t)offsetof(struct _Py_freelist, size), 8);
    x64_pop(a, RAX);
    x64_pop(a, RDX);
    x64_jmp(a, t_hit);

    /* Fast path B: 2-tuple whose elements are uncounted or refcnt >= 2
     * (or >= 3 if elem0 == elem1). */
    _PyJitAsm_BindLabel(a, t_try2);
    x64_load(a, R11, tstate_reg, NO_INDEX, 1, (int32_t)offsetof(PyThreadState, freelists), 8, 0);
    x64_add_imm(a, R11, (int32_t)offsetof(struct _Py_freelists, tuples[1]));
    x64_push(a, RDX);
    x64_load(a, RDX, R11, NO_INDEX, 1, (int32_t)offsetof(struct _Py_freelist, size), 8, 0);
    x64_cmp_imm(a, RDX, (int32_t)Py_tuple_MAXFREELIST);
    x64_jcc(a, CC_AE, t_miss_rdx);
    x64_push(a, RAX);
    x64_push(a, RCX);
    x64_mov_imm(a, RCX, (int64_t)Py_OWNED_MASK);
    x64_load(a, RAX, R10, NO_INDEX, 1, (int32_t)offsetof(PyTupleObject, ob_item), 8, 0);
    x64_load(a, RDX, R10, NO_INDEX, 1,
             (int32_t)(offsetof(PyTupleObject, ob_item) + sizeof(PyValue)), 8, 0);

    x64_test_rr(a, RAX, RAX);
    x64_jcc(a, CC_E, t2_e0_done);
    x64_test_rr(a, RAX, RCX);
    x64_jcc(a, CC_NE, t2_e0_done);
    x64_cmp_rr(a, RAX, RDX);
    uint32_t ne01 = x64_jcc_short_fwd(a, CC_NE);
    x64_load(a, RDX, RAX, NO_INDEX, 1, (int32_t)offsetof(PyObject, ob_refcnt), 4, 1);
    x64_cmp_imm(a, RDX, 3);
    x64_jcc(a, CC_L, t_miss_3);
    x64_sub_imm(a, RDX, 2);
    x64_store(a, RDX, RAX, NO_INDEX, 1, (int32_t)offsetof(PyObject, ob_refcnt), 4);
    x64_jmp(a, t2_dec1_done);

    x64_patch_short_fwd(a, ne01);
    x64_load(a, R11, RAX, NO_INDEX, 1, (int32_t)offsetof(PyObject, ob_refcnt), 4, 1);
    x64_cmp_imm(a, R11, 2);
    x64_jcc(a, CC_L, t_miss_3);
    _PyJitAsm_BindLabel(a, t2_e0_done);

    x64_test_rr(a, RDX, RDX);
    x64_jcc(a, CC_E, t2_e1_done);
    x64_test_rr(a, RDX, RCX);
    x64_jcc(a, CC_NE, t2_e1_done);
    x64_load(a, R11, RDX, NO_INDEX, 1, (int32_t)offsetof(PyObject, ob_refcnt), 4, 1);
    x64_cmp_imm(a, R11, 2);
    x64_jcc(a, CC_L, t_miss_3);
    _PyJitAsm_BindLabel(a, t2_e1_done);

    x64_test_rr(a, RAX, RAX);
    x64_jcc(a, CC_E, t2_dec0_done);
    x64_test_rr(a, RAX, RCX);
    x64_jcc(a, CC_NE, t2_dec0_done);
    x64_dec_mem(a, RAX, (int32_t)offsetof(PyObject, ob_refcnt), 4);
    _PyJitAsm_BindLabel(a, t2_dec0_done);

    x64_test_rr(a, RDX, RDX);
    x64_jcc(a, CC_E, t2_dec1_done);
    x64_test_rr(a, RDX, RCX);
    x64_jcc(a, CC_NE, t2_dec1_done);
    x64_dec_mem(a, RDX, (int32_t)offsetof(PyObject, ob_refcnt), 4);
    _PyJitAsm_BindLabel(a, t2_dec1_done);

    x64_load(a, R11, tstate_reg, NO_INDEX, 1, (int32_t)offsetof(PyThreadState, freelists), 8, 0);
    x64_add_imm(a, R11, (int32_t)offsetof(struct _Py_freelists, tuples[1]));
    x64_load(a, RAX, R11, NO_INDEX, 1, (int32_t)offsetof(struct _Py_freelist, freelist), 8, 0);
    x64_store(a, RAX, R10, NO_INDEX, 1, 0, 8);
    x64_store(a, R10, R11, NO_INDEX, 1, (int32_t)offsetof(struct _Py_freelist, freelist), 8);
    x64_inc_mem(a, R11, (int32_t)offsetof(struct _Py_freelist, size), 8);
    x64_pop(a, RCX);
    x64_pop(a, RAX);
    x64_pop(a, RDX);
    x64_jmp(a, t_hit);

    _PyJitAsm_BindLabel(a, t_miss_3);
    x64_pop(a, RCX);
    _PyJitAsm_BindLabel(a, t_miss_2);
    x64_pop(a, RAX);
    _PyJitAsm_BindLabel(a, t_miss_rdx);
    x64_pop(a, RDX);
    x64_jmp(a, miss_label);

    _PyJitAsm_BindLabel(a, t_hit);
#else
    x64_jmp(a, miss_label);
#endif
}

void
_PyJitX64_EmitTupleFreelistCloseStub(_PyJitAsm *a)
{
    JitLabel miss = _PyJitAsm_NewLabel(a);
    _PyJitX64_EmitTupleFreelistClose(a, X64_PIN_TSTATE, miss);
    x64_xor_rr32(a, R10, R10);
    x64_ret(a);
    _PyJitAsm_BindLabel(a, miss);
    x64_ret(a);
}

void
_PyJitX64_EmitUnicodeFreelistCloseStub(_PyJitAsm *a)
{
    JitLabel miss = _PyJitAsm_NewLabel(a);
    x64_push(a, RAX);
    x64_push(a, RDX);
    _PyJitX64_EmitUnicodeFreelistClose(a, R10, X64_PIN_TSTATE, miss);
    x64_pop(a, RDX);
    x64_pop(a, RAX);
    x64_xor_rr32(a, R10, R10);
    x64_ret(a);
    _PyJitAsm_BindLabel(a, miss);
    x64_pop(a, RDX);
    x64_pop(a, RAX);
    x64_ret(a);
}

/* ---- Runtime code patching hooks (_PyJitTarget_*) ---- */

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
    if (entry_code == NULL) {
        return 0;
    }
    if (entry_code == dest_code) {
        return 1;
    }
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
_PyJitTarget_BypassOsrGate(void *gate_slot, const void *bypass)
{
    if (gate_slot == NULL || bypass == NULL || bypass == gate_slot) {
        assert(0 && "invalid OSR gate bypass target");
        return -1;
    }
    uint8_t gjmp[5];
    if (x64_encode_jmp5(gjmp, (const uint8_t *)gate_slot, bypass) < 0) {
        return -1;
    }
    return _PyJitMemory_Patch(gate_slot, gjmp, sizeof(gjmp));
}

void
_PyJitTarget_RestoreOsrGate(void *gate_slot, const _PyJitPatchSaved *saved)
{
    assert(saved->len == 9);
    if (_PyJitMemory_Patch(gate_slot, saved->bytes + 4, 5) < 0) {
        Py_FatalError("trace manager: OSR gate cannot be restored");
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
