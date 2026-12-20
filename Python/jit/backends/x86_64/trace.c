/*
 * x86-64 implementation of the trace-side _PyJitTarget_* and _PyTraceTarget_*
 * contracts (jit_target.h, jit_trace_target.h) over asm.h and masm.h: register
 * file and SysV/tail ABI tables, trace moves, C calls, prologues, exit stubs,
 * peeled loop reentry, and side-trace fast-links.
 *
 * R10/R11 and XMM14/XMM15 remain unallocatable emitter scratch, and RSP/RBP
 * stay reserved across all traces. MACHINE-op lowering and shared x86-64
 * MacroAssembler primitives live in trace_lower.c and masm.c.
 */

#include "Python.h"
#include "pycore_bitutils.h"        // _Py_popcount32()
#include "pycore_ceval_jit.h"       // _Py_IR_TAIL_FORM
#include "pycore_honesty.h"
#include "pycore_interpframe.h"
#include "pycore_jit_memory.h"
#include "pycore_jit_trace.h"
#include "pycore_jit_unwind.h"      // DWRF_REG_*
#include "pycore_lock.h"            // _PyOnceFlag
#include "pycore_tstate.h"          // _PyThreadStateImpl
#include "pycore_value.h"
#include "jit_facts.h"
#include "jit_target.h"
#include "jit_trace_target.h"

#ifdef _PY_JIT_SUPPORTED

#include "masm.h"

/* ---- Registers and conventions ---- */

/* Values that are doubles live in xmm0-13, every other value in rax, rcx, rdx,
 * rsi, rdi, r8, r9, rbx and r12-r15.  r10, r11, xmm14 and xmm15 are the
 * emitter's scratch; rsp and rbp are reserved (rbp keeps the driver's frame
 * record). */

static const uint8_t GPR_DWARF[_PyJIT_TARGET_NGPR] = {
    DWRF_REG_AX, DWRF_REG_CX, DWRF_REG_DX, DWRF_REG_BX,
    DWRF_REG_SP, DWRF_REG_BP, DWRF_REG_SI, DWRF_REG_DI,
    DWRF_REG_8, DWRF_REG_9, DWRF_REG_10, DWRF_REG_11,
    DWRF_REG_12, DWRF_REG_13, DWRF_REG_14, DWRF_REG_15,
};
/* xmm0-15 are DWARF columns 17-32 */
static const uint8_t FPR_DWARF[_PyJIT_TARGET_NFPR] = {
    17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32,
};

const _PyJitRegFile _PyJitTarget_Regs[_PyJIT_NCLASSES] = {
    [_PyJIT_GPR] = {
        .nregs = _PyJIT_TARGET_NGPR,
        .allocatable = 0xFFFFu & ~(BIT(RSP) | BIT(RBP) | BIT(R10) | BIT(R11)),
        .scratch = BIT(R10) | BIT(R11),
        .cycle = R11,
        .dwarf = GPR_DWARF,
    },
    [_PyJIT_FPR] = {
        .nregs = _PyJIT_TARGET_NFPR,
        .allocatable = 0xFFFFu & ~(BIT(XMM_SCRATCH_A) | BIT(XMM_SCRATCH_B)),
        .scratch = BIT(XMM_SCRATCH_A) | BIT(XMM_SCRATCH_B),
        .cycle = XMM_SCRATCH_B,
        .dwarf = FPR_DWARF,
    },
};

static const uint8_t SYSV_GPR_ARGS[] = {RDI, RSI, RDX, RCX, R8, R9};
static const uint8_t SYSV_FPR_ARGS[] = {0, 1, 2, 3, 4, 5, 6, 7};
static const uint8_t SYSV_GPR_RESULTS[] = {RAX, RDX};
static const uint8_t SYSV_FPR_RESULTS[] = {0, 1};
#define SYSV_PRESERVED (BIT(RBX) | BIT(RSP) | BIT(RBP) | BIT(R12) | BIT(R13) | \
                        BIT(R14) | BIT(R15))

/* SysV x86-64 */
const _PyJitAbi _PyJitTarget_CAbi = {
    .nargs = {Py_ARRAY_LENGTH(SYSV_GPR_ARGS), Py_ARRAY_LENGTH(SYSV_FPR_ARGS)},
    .args = {SYSV_GPR_ARGS, SYSV_FPR_ARGS},
    .results = {SYSV_GPR_RESULTS, SYSV_FPR_RESULTS},
    .preserved = {SYSV_PRESERVED, 0},
    .stack_align = 16,
    .sret_reg = RDI,
    .indirect_call_reg = RAX,
    .sret_consumes_arg = 1,
    .agg_hfa_only = 0,
    .agg_large_by_ref = 0,
};

/* Py_IR_TAIL_CC in this build's form (Python/ceval_tail.h): its four
 * arguments, and the registers it preserves, none but in the SysV form */
#if _Py_IR_TAIL_FORM == _Py_IR_TAIL_PRESERVE_NONE
static const uint8_t TAIL_GPR_ARGS[] = {R12, R13, R14, R15};
#  define TAIL_PRESERVED 0
#elif _Py_IR_TAIL_FORM == _Py_IR_TAIL_NO_CALLEE_SAVED
static const uint8_t TAIL_GPR_ARGS[] = {RDI, RSI, RDX, RCX};
#  define TAIL_PRESERVED 0
#else
static const uint8_t TAIL_GPR_ARGS[] = {RDI, RSI, RDX, RCX};
#  define TAIL_PRESERVED SYSV_PRESERVED
#endif

const _PyJitAbi _PyJitTarget_TailAbi = {
    .nargs = {Py_ARRAY_LENGTH(TAIL_GPR_ARGS), 0},
    .args = {TAIL_GPR_ARGS, NULL},
    .results = {SYSV_GPR_RESULTS, SYSV_FPR_RESULTS},
    .preserved = {TAIL_PRESERVED, 0},
    .stack_align = 16,
};

#define TAIL_ARG(i) (_PyJitTarget_TailAbi.args[_PyJIT_GPR][i])

/* const void *_PyTrace_Exit(PyThreadState *, _PyInterpreterFrame *,
 *                           _PyCompiledTrace *, uint32_t exit,
 *                           _PyTraceExitState *) */
static const _PyTraceCSig EXIT_SIG = {
    5, 1, {_PyTRACE_CS_PTR},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_INT(4, 0), _PyTRACE_CS_PTR}};

/* ---- Locations ---- */

void
_PyJitTarget_Constants(_PyJitCodegen *c)
{
    int aligned = 0;
    for (uint32_t i = 0; i < c->nconsts; i++) {
        if (c->const_label[i] < 0) {
            continue;
        }
        if (!aligned) {
            while (_PyJitAsm_SectionLen(&c->a) % 8 != 0) {
                x64_int3(&c->a);
            }
            aligned = 1;
        }
        _PyJitAsm_Bind(&c->a, c->const_label[i]);
        _PyJitAsm_Emit64(&c->a, c->consts[i]);
    }
    if (c->owned_mask_label >= 0) {
        if (!aligned) {
            while (_PyJitAsm_SectionLen(&c->a) % 8 != 0) {
                x64_int3(&c->a);
            }
        }
        _PyJitAsm_Bind(&c->a, c->owned_mask_label);
        _PyJitAsm_Emit64(&c->a, (uint64_t)Py_OWNED_MASK);
    }
}

int
_PyJitTarget_TagImm(_PyJitTagImmKind kind, uint64_t *out)
{
    switch (kind) {
        case _PyJIT_IMM_INT_BASE:
            *out = (uint64_t)Py_INT_BASE;
            return 1;
        case _PyJIT_IMM_INDEX_BASE:
            *out = (uint64_t)Py_INDEX_BASE;
            return 1;
        case _PyJIT_IMM_DOUBLE_OFFSET:
            *out = (uint64_t)Py_DOUBLE_OFFSET;
            return 1;
        case _PyJIT_IMM_OWNED_MASK:
            *out = (uint64_t)Py_OWNED_MASK;
            return 1;
        case _PyJIT_IMM_NONE:
            *out = PyValue_None.bits;
            return 1;
        case _PyJIT_IMM_TRUE:
            *out = PyValue_True.bits;
            return 1;
    }
    return 0;
}

/* A location in memory: a spill slot, or an outgoing slot of a call */
static int
in_memory(_PyJitLoc l)
{
    return l.where == _PyJIT_LOC_SPILL || l.where == _PyJIT_LOC_ARG;
}

static int32_t
memory_disp(_PyJitCodegen *c, _PyJitLoc l)
{
    return l.where == _PyJIT_LOC_ARG ? 8 * (int32_t)l.spill
                                       : _PyJitCodegen_SpillDisp(c, l.spill);
}

void
_PyJitTarget_Move(_PyJitCodegen *c, _PyJitLoc dst, _PyJitLoc src, int cls)
{
    if (_PyJitLoc_Equal(dst, src)) {
        return;
    }
    if (src.where == _PyJIT_LOC_CONST) {
        if (dst.where == _PyJIT_LOC_FPR) {
            x64_movsd_const(c, dst.reg, src.spill);
        }
        else {
            uint64_t uval = c->consts[src.spill];
            int creg = _PyJitCodegen_LoopConstReg(c, uval);
            if (creg >= 0) {
                if (dst.where == _PyJIT_LOC_GPR) {
                    x64_mov_rr(&c->a, dst.reg, creg);
                }
                else {
                    _PyJitCodegen_ClearScratchCache(c);
                    x64_store(&c->a, creg, RSP, NO_INDEX, 1, memory_disp(c, dst), 8);
                }
            }
            else {
                _PyJitTarget_LoadImm(c, dst, (int64_t)uval);
            }
        }
        return;
    }
    if (cls == _PyJIT_FPR && src.where == _PyJIT_LOC_GPR) {
        /* A double's bits in a call's result part: a slot takes them as a
         * word */
        if (dst.where == _PyJIT_LOC_FPR) {
            x64_movq_to_xmm(&c->a, dst.reg, src.reg);
            return;
        }
        cls = _PyJIT_GPR;
    }
    if (cls == _PyJIT_FPR) {
        int s = src.where == _PyJIT_LOC_FPR ? src.reg
                : dst.where == _PyJIT_LOC_FPR ? dst.reg : XMM_SCRATCH_A;
        if (in_memory(src)) {
            x64_movsd_load(&c->a, s, RSP, memory_disp(c, src));
        }
        if (dst.where == _PyJIT_LOC_FPR) {
            x64_movsd_rr(&c->a, dst.reg, s);
        }
        else {
            x64_movsd_store(&c->a, s, RSP, memory_disp(c, dst));
        }
        return;
    }
    int s = src.where == _PyJIT_LOC_GPR ? src.reg
            : dst.where == _PyJIT_LOC_GPR ? dst.reg : R10;
    if (in_memory(src)) {
        x64_load(&c->a, s, RSP, NO_INDEX, 1, memory_disp(c, src), 8, 0);
    }
    if (dst.where == _PyJIT_LOC_GPR) {
        x64_mov_rr(&c->a, dst.reg, s);
    }
    else {
        _PyJitCodegen_ClearScratchCache(c);
        x64_store(&c->a, s, RSP, NO_INDEX, 1, memory_disp(c, dst), 8);
    }
}

void
_PyJitTarget_LoadImm(_PyJitCodegen *c, _PyJitLoc dst, int64_t imm)
{
    if (dst.where == _PyJIT_LOC_GPR) {
        if (c->fused_value == _PyJIT_NO_REF) {
            x64_mov_imm_clobber_flags(&c->a, dst.reg, imm);
        }
        else {
            x64_mov_imm(&c->a, dst.reg, imm);
        }
        return;
    }
    _PyJitCodegen_ClearScratchCache(c);
    if (imm == (int32_t)imm) {
        x64_store_imm32(&c->a, (int32_t)imm, RSP, NO_INDEX, 1,
                        memory_disp(c, dst), 8);
        return;
    }
    x64_mov_imm(&c->a, R10, imm);
    x64_store(&c->a, R10, RSP, NO_INDEX, 1, memory_disp(c, dst), 8);
}

void
_PyJitTarget_StackWord(_PyJitCodegen *c, _PyJitLoc dst, int32_t disp, int address)
{
    int r = dst.where == _PyJIT_LOC_GPR ? dst.reg : R10;
    if (address) {
        x64_lea(&c->a, r, RSP, NO_INDEX, 1, disp);
    }
    else {
        x64_load(&c->a, r, RSP, NO_INDEX, 1, disp, 8, 0);
    }
    if (r == R10) {
        x64_store(&c->a, R10, RSP, NO_INDEX, 1, memory_disp(c, dst), 8);
    }
}

void
_PyJitTarget_CopyWords(_PyJitCodegen *c, uint32_t slot, _PyJitLoc ptr, int word,
                         int nwords)
{
    int p = R11;
    if (ptr.where == _PyJIT_LOC_GPR) {
        p = ptr.reg;
    }
    else {
        x64_load(&c->a, R11, RSP, NO_INDEX, 1, memory_disp(c, ptr), 8, 0);
    }
    for (int w = 0; w < nwords; w++) {
        x64_load(&c->a, R10, p, NO_INDEX, 1, 8 * (word + w), 8, 0);
        x64_store(&c->a, R10, RSP, NO_INDEX, 1, 8 * ((int32_t)slot + w), 8);
    }
}

/* The stress modes' test before exit e: under exits a countdown, under
 * deopt the exit's byte.  Not before a raise exit, whose exception exists
 * only when the guard really fails, nor before the call of a continuation
 * that reads what the call returned. */
void
_PyJitTarget_StressCheck(_PyJitCodegen *c, int e)
{
    uint16_t snap = c->exits[e].snap;
    if (!_PyTrace_IsStress(c->stress) ||
        c->ir->snaps[snap].kind == _PyJIT_SNAP_RAISE || _PyJitCodegen_ReturnedCont(c->ir, snap)) {
        return;
    }
    if (c->stress == _PyTRACE_EXITS) {
        x64_mov_imm(&c->a, R11, (int64_t)(uintptr_t)&c->trace->stress_state->countdown);
        x64_dec_mem32(&c->a, R11, 0);
        x64_jcc(&c->a, CC_E, c->exits[e].label);
    }
    else {
        x64_mov_imm(&c->a, R11, (int64_t)(uintptr_t)&c->trace->stress_state->taken[e]);
        x64_cmp_mem8_imm(&c->a, R11, 0, 0);
        x64_jcc(&c->a, CC_E, c->exits[e].label);
    }
}

/* ---- Jumps and calls ---- */

void
_PyJitTarget_Jump(_PyJitCodegen *c, int label)
{
    x64_jmp(&c->a, label);
}

void
_PyJitTarget_BranchCond(_PyJitCodegen *c, _PyJitRef cond, int label, int on_true)
{
    c->fuse_want = _PyJIT_NO_REF;
    if (c->fused_value == cond) {
        c->fused_value = _PyJIT_NO_REF;
        x64_jcc(&c->a, on_true ? c->fused_cc : x64_negate_cc(c->fused_cc), label);
        return;
    }
    int r = use_gpr(c, cond, R10);
    x64_test_rr(&c->a, r, r);
    x64_jcc(&c->a, on_true ? CC_NE : CC_E, label);
}

void
_PyJitTarget_Call(_PyJitCodegen *c, const void *fn)
{
    x64_call_abs(&c->a, fn);
}

/* inc dword [rip + iterations] */
void
_PyJitTarget_CountPass(_PyJitCodegen *c)
{
    if (c->trace->iterations != NULL) {
        x64_inc_rip_mem32(&c->a, c->trace->iterations);
    }
}

#ifdef Py_HONESTY_SCOPES
/* The scope (forbid, name) current for a call, the scope it replaces saved
 * at [rsp + save]: no register but r11, which no argument is in */
void
_PyJitTarget_ScopeEnter(_PyJitCodegen *c, uint8_t forbid, const char *name, int32_t save)
{
    intptr_t tls_off = _PyHonesty_ThreadOffset();
    if (tls_off == _PyHonesty_NO_TLS_OFFSET || tls_off == 0) {
        return;
    }
    int32_t at = (int32_t)tls_off;
    int32_t forbid_at = at + (int32_t)offsetof(_PyHonestyScope, forbid);
    int32_t name_at = at + (int32_t)offsetof(_PyHonestyScope, extern_name);
    x64_mov_fs_load(&c->a, R11, forbid_at);
    x64_store(&c->a, R11, RSP, NO_INDEX, 1, save, 8);
    x64_mov_fs_load(&c->a, R11, name_at);
    x64_store(&c->a, R11, RSP, NO_INDEX, 1, save + 8, 8);
    x64_mov_imm(&c->a, R11, (int64_t)forbid);
    x64_mov_fs_store(&c->a, R11, forbid_at);
    x64_mov_imm(&c->a, R11, (int64_t)(uintptr_t)name);
    x64_mov_fs_store(&c->a, R11, name_at);
}

/* The scope saved at [rsp + save] current again: no register but r11,
 * which no result is in */
void
_PyJitTarget_ScopeLeave(_PyJitCodegen *c, int32_t save)
{
    intptr_t tls_off = _PyHonesty_ThreadOffset();
    if (tls_off == _PyHonesty_NO_TLS_OFFSET || tls_off == 0) {
        return;
    }
    int32_t at = (int32_t)tls_off;
    x64_load(&c->a, R11, RSP, NO_INDEX, 1, save, 8, 0);
    x64_mov_fs_store(&c->a, R11, at + (int32_t)offsetof(_PyHonestyScope, forbid));
    x64_load(&c->a, R11, RSP, NO_INDEX, 1, save + 8, 8, 0);
    x64_mov_fs_store(&c->a, R11, at + (int32_t)offsetof(_PyHonestyScope, extern_name));
}
#endif

/* The condition under which test t holds after the flags of `test r, r`
 * (or for INDEX, of `cmp r, ncase`) */
static int
test_cc(uint8_t test)
{
    switch (test) {
        case _PyTRACE_CT_TRUE:
        case _PyTRACE_CT_NONNULL:
        case _PyTRACE_CT_NONZERO:
            return CC_NE;
        case _PyTRACE_CT_FALSE:
        case _PyTRACE_CT_NULL:
        case _PyTRACE_CT_ZERO:
        case _PyTRACE_CT_INDEX:
            return CC_E;
        case _PyTRACE_CT_NEGATIVE:
            return CC_S;
        case _PyTRACE_CT_POSITIVE:
            return CC_G;
        case _PyTRACE_CT_NONNEGATIVE:
            return CC_NS;
    }
    Py_UNREACHABLE();
}

void
_PyJitTarget_Test(_PyJitCodegen *c, const _PyTraceCTest *t, _PyJitLoc at, int ncase,
                    int holds, int label)
{
    /* A word of the result area is loaded at its width */
    _PyTraceCPart part = {gpr_loc(R11), _PyJIT_GPR, t->width, t->is_signed, 0, 0, 1};
    if (at.where == _PyJIT_LOC_GPR) {
        part.at = at;
    }
    else {
        assert(in_memory(at));
        x64_load(&c->a, R11, RSP, NO_INDEX, 1, memory_disp(c, at), t->width, t->is_signed);
        part.width = 8;
    }
    if (t->test == _PyTRACE_CT_INDEX) {
        x64_cmp_r_imm(&c->a, part.at.reg, part.width, ncase);
    }
    else {
        test_part(c, &part);
    }
    int cc = test_cc(t->test);
    x64_jcc(&c->a, holds ? cc : x64_negate_cc(cc), label);
}

void
_PyJitTarget_MovePart(_PyJitCodegen *c, _PyJitLoc dst, _PyJitLoc src, int cls,
                        int width, int is_signed)
{
    if (width >= 8 || cls == _PyJIT_FPR) {
        _PyJitTarget_Move(c, dst, src, cls);
        return;
    }
    /* A narrow integer, extended once: movzx, movsx or movsxd, or mov r32
     * for an unsigned int */
    int r = dst.where == _PyJIT_LOC_GPR ? dst.reg : R10;
    if (in_memory(src)) {
        x64_load(&c->a, r, RSP, NO_INDEX, 1, memory_disp(c, src), width, is_signed);
    }
    else if (width == 4 && !is_signed) {
        x64_mov_rr32(&c->a, r, src.reg);
    }
    else if (width == 4) {
        x64_movsxd_rr(&c->a, r, src.reg);
    }
    else {
        x64_mov_ext_rr(&c->a, r, src.reg, width, is_signed);
    }
    if (r == R10) {
        x64_store(&c->a, R10, RSP, NO_INDEX, 1, memory_disp(c, dst), 8);
    }
}

/* ---- Trace prologue, exit stubs and exit handler ---- */

void
_PyJitTarget_Prologue(_PyJitCodegen *c)
{
    const _PyJitAbi *entry_abi = _PyJitCodegen_EntryAbi(c);
    x64_endbr64(&c->a);
    _PyJitX64_EmitPrologue(&c->a, entry_abi, c->frame_size, c->npushes,
                           c->kernel ? 0 : 1, 1);
    /* The entry's first two arguments: tstate and frame, or in and out */
    const uint8_t *args = entry_abi->args[_PyJIT_GPR];
    x64_store(&c->a, args[0], RSP, NO_INDEX, 1, _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8);
    x64_store(&c->a, args[1], RSP, NO_INDEX, 1, _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_FRAME), 8);
    int pt = _PyJitCodegen_PinnedThread(c);
    int pf = _PyJitCodegen_PinnedFrame(c);
    if (pt >= 0) {
        assert(pf >= 0 && pt != pf && pt != args[1]);
        x64_mov_rr(&c->a, pt, args[0]);
        x64_mov_rr(&c->a, pf, args[1]);
    }
    _PyJitCodegen_ClearScratchCache(c);
}

void
_PyTraceTarget_ReentryPrologue(_PyJitCodegen *c)
{
    assert(!c->kernel);
    const _PyJitAbi *entry_abi = _PyJitCodegen_EntryAbi(c);
    x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
    x64_endbr64(&c->a);
    _PyJitX64_EmitPrologue(&c->a, entry_abi, c->frame_size, c->npushes, 0, 1);
    const uint8_t *args = entry_abi->args[_PyJIT_GPR];
    x64_store(&c->a, args[0], RSP, NO_INDEX, 1, _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8);
    x64_store(&c->a, args[1], RSP, NO_INDEX, 1, _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_FRAME), 8);
    int pt = _PyJitCodegen_PinnedThread(c);
    int pf = _PyJitCodegen_PinnedFrame(c);
    if (pt >= 0) {
        assert(pf >= 0 && pt != pf && pt != args[1]);
        x64_mov_rr(&c->a, pt, args[0]);
        x64_mov_rr(&c->a, pf, args[1]);
    }
    _PyJitCodegen_ClearScratchCache(c);
}

void
_PyTraceTarget_LoadReentryPhi(_PyJitCodegen *c, uint16_t slot, _PyJitLoc dst,
                              uint8_t rep, uint8_t own, uint64_t facts,
                              int fail_label)
{
    /* Load canonical PyValue word from frame->slots[slot] into R11. */
    int pf = _PyJitCodegen_PinnedFrame(c);
    int fbase = pf >= 0 ? pf : R11;
    if (pf < 0) {
        x64_load(&c->a, R11, RSP, NO_INDEX, 1,
                 _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_FRAME), 8, 0);
    }
    x64_load(&c->a, R11, fbase, NO_INDEX, 1,
             (int32_t)(offsetof(_PyInterpreterFrame, slots) + 8 * (size_t)slot), 8, 0);

    if (rep == _PyJIT_REP_SCALED) {
        x64_mov_rr(&c->a, R10, R11);
        x64_not_r(&c->a, R10);
        x64_shr_imm(&c->a, R10, 64 - Py_INT_SHIFT);
        x64_jcc(&c->a, CC_NE, fail_label);
        x64_shl_imm(&c->a, R11, Py_INT_SHIFT);
        _PyJitTarget_Move(c, dst, _PyJitLoc_Reg(_PyJIT_GPR, R11), _PyJIT_GPR);
        return;
    }
    if (rep == _PyJIT_REP_F64) {
        x64_mov_rr(&c->a, R10, R11);
        x64_shr_imm(&c->a, R10, 49);
        x64_sub_imm(&c->a, R10, 1);
        x64_cmp_imm(&c->a, R10, (int32_t)((Py_INT_BASE >> 49) - 1));
        x64_jcc(&c->a, CC_AE, fail_label);
        x64_mov_imm(&c->a, R10, -(int64_t)Py_DOUBLE_OFFSET);
        x64_add_rr(&c->a, R11, R10);
        int x = dst.where == _PyJIT_LOC_FPR ? dst.reg : XMM_SCRATCH_A;
        x64_movq_to_xmm(&c->a, x, R11);
        if (dst.where != _PyJIT_LOC_FPR) {
            _PyJitTarget_Move(c, dst, _PyJitLoc_Reg(_PyJIT_FPR, x), _PyJIT_FPR);
        }
        return;
    }
    if (rep == _PyJIT_REP_SIZE) {
        x64_mov_rr(&c->a, R10, R11);
        x64_shr_imm(&c->a, R10, 48);
        x64_cmp_imm(&c->a, R10, 1);
        x64_jcc(&c->a, CC_NE, fail_label);
        x64_shl_imm(&c->a, R11, 16);
        x64_sar_imm(&c->a, R11, 16);
        _PyJitTarget_Move(c, dst, _PyJitLoc_Reg(_PyJIT_GPR, R11), _PyJIT_GPR);
        return;
    }

    /* _PyJIT_REP_WORD: check any tag-class / uncounted facts carried by the phi. */
    assert(rep == _PyJIT_REP_WORD);
    if (facts & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT)) {
        x64_mov_rr(&c->a, R10, R11);
        x64_not_r(&c->a, R10);
        x64_shr_imm(&c->a, R10, 64 - Py_INT_SHIFT);
        x64_jcc(&c->a, CC_NE, fail_label);
    }
    else if (facts & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT)) {
        x64_mov_rr(&c->a, R10, R11);
        x64_shr_imm(&c->a, R10, 49);
        x64_sub_imm(&c->a, R10, 1);
        x64_cmp_imm(&c->a, R10, (int32_t)((Py_INT_BASE >> 49) - 1));
        x64_jcc(&c->a, CC_AE, fail_label);
    }
    else if (facts & _PyJIT_FACT_BIT(_PyJIT_FACT_TAGGED_INDEX)) {
        x64_mov_rr(&c->a, R10, R11);
        x64_shr_imm(&c->a, R10, 48);
        x64_cmp_imm(&c->a, R10, 1);
        x64_jcc(&c->a, CC_NE, fail_label);
    }
    else if (facts & _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT)) {
        x64_test_rr(&c->a, R11, R11);
        x64_jcc(&c->a, CC_E, fail_label);
        x64_mov_rr(&c->a, R10, R11);
        x64_shr_imm(&c->a, R10, 48);
        x64_jcc(&c->a, CC_NE, fail_label);
        if (own == _PyJIT_OWN_UNCOUNTED ||
            (facts & _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL))) {
            x64_test_imm32(&c->a, R11, 1);
            x64_jcc(&c->a, CC_E, fail_label);
        }
        else if (facts & _PyJIT_FACT_BIT(_PyJIT_FACT_COUNTED)) {
            x64_test_imm32(&c->a, R11, 1);
            x64_jcc(&c->a, CC_NE, fail_label);
        }
    }
    else if (facts & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_NUMBER)) {
        x64_mov_rr(&c->a, R10, R11);
        x64_shr_imm(&c->a, R10, 49);
        x64_jcc(&c->a, CC_E, fail_label);
    }
    else {
        if (facts & _PyJIT_FACT_BIT(_PyJIT_FACT_PRESENT)) {
            x64_test_rr(&c->a, R11, R11);
            x64_jcc(&c->a, CC_E, fail_label);
        }
        if (own == _PyJIT_OWN_UNCOUNTED ||
            (facts & _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL))) {
            x64_test_rr(&c->a, R11, R11);
            uint32_t ok_null = x64_jcc_short_fwd(&c->a, CC_E);
            x64_mov_imm(&c->a, R10, (int64_t)Py_OWNED_MASK);
            x64_test_rr(&c->a, R11, R10);
            x64_jcc(&c->a, CC_E, fail_label);
            x64_patch_short_fwd(&c->a, ok_null);
        }
        else if (facts & _PyJIT_FACT_BIT(_PyJIT_FACT_COUNTED)) {
            x64_test_rr(&c->a, R11, R11);
            x64_jcc(&c->a, CC_E, fail_label);
            x64_mov_imm(&c->a, R10, (int64_t)Py_OWNED_MASK);
            x64_test_rr(&c->a, R11, R10);
            x64_jcc(&c->a, CC_NE, fail_label);
        }
    }
    _PyJitTarget_Move(c, dst, _PyJitLoc_Reg(_PyJIT_GPR, R11), _PyJIT_GPR);
}

void
_PyJitTarget_BeginCold(_PyJitCodegen *c)
{
    const _PyJitAbi *entry_abi = _PyJitCodegen_EntryAbi(c);
    _PyJitX64_EmitBodyFrameCfi(&c->a, entry_abi, c->frame_size, c->npushes, 0);
}

void
_PyJitTarget_ExitStub(_PyJitCodegen *c, int exit, int handler)
{
    if (!c->kernel) {
        /* 5-byte patchable head: NOP while unlinked, jmp rel32 to a direct
         * fast-link trampoline when linked (_PyTraceTarget_LinkExit) */
        x64_nop5(&c->a);
    }
    /* mov dword [rsp + FRAME_EXIT], exit */
    x64_store_imm32(&c->a, exit, RSP, NO_INDEX, 1,
                    _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_EXIT), 4);
    x64_jmp(&c->a, handler);
}

/* Save every register in the exit state, call _PyTrace_Exit() and
 * tail-call what it returns in the tail-call convention; a kernel returns
 * the exit's number + 1 */
void
_PyJitTarget_ExitHandler(_PyJitCodegen *c)
{
    const _PyJitAbi *entry_abi = _PyJitCodegen_EntryAbi(c);
    if (c->kernel) {
        x64_load(&c->a, RAX, RSP, NO_INDEX, 1, _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_EXIT), 4, 0);
        x64_add_imm(&c->a, RAX, 1);
        _PyJitX64_EmitEpilogue(&c->a, entry_abi, c->frame_size, c->npushes, 1);
        x64_ret(&c->a);
        _PyJitX64_EmitEpilogueCfiRestore(&c->a, c->frame_size, c->npushes, 1);
        return;
    }
    int32_t state = (int32_t)c->state_off;
    int32_t gpr = state + (int32_t)offsetof(_PyTraceExitState, gpr);
    int32_t fpr = state + (int32_t)offsetof(_PyTraceExitState, fpr);
    for (int r = 0; r < _PyJIT_TARGET_NGPR; r++) {
        if (r != RSP) {
            x64_store(&c->a, r, RSP, NO_INDEX, 1, gpr + 8 * r, 8);
        }
    }
    for (int x = 0; x < _PyJIT_TARGET_NFPR; x++) {
        x64_movsd_store(&c->a, x, RSP, fpr + 8 * x);
    }
    x64_lea(&c->a, R11, RSP, NO_INDEX, 1, _PyJitCodegen_SpillDisp(c, 0));
    x64_store(&c->a, R11, RSP, NO_INDEX, 1, state + (int32_t)offsetof(_PyTraceExitState, spills), 8);
    _PyTraceCallArg args[5] = {
        {_PyTRACE_SRC_STACK, {0}, _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE)},
        {_PyTRACE_SRC_STACK, {0}, _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_FRAME)},
        {_PyTRACE_SRC_IMM, {0}, (int64_t)(uintptr_t)c->trace},
        {_PyTRACE_SRC_STACK, {0}, _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_EXIT)},
        {_PyTRACE_SRC_STACK_ADDR, {0}, state},
    };
    _PyTraceCallLayout layout;
    if (_PyJitCodegen_Call(c, (const void *)_PyTrace_Exit, &EXIT_SIG, args, NULL,
                             &layout) < 0) {
        return;
    }
    int target = layout.result[0].at.reg;
    for (int i = 0; i < _PyJitTarget_TailAbi.nargs[_PyJIT_GPR]; i++) {
        assert(TAIL_ARG(i) != target);
    }
    x64_load(&c->a, TAIL_ARG(1), RSP, NO_INDEX, 1,
             state + (int32_t)offsetof(_PyTraceExitState, out_frame), 8, 0);
    x64_load(&c->a, TAIL_ARG(2), RSP, NO_INDEX, 1,
             state + (int32_t)offsetof(_PyTraceExitState, out_next), 8, 0);
    x64_load(&c->a, TAIL_ARG(3), RSP, NO_INDEX, 1,
             state + (int32_t)offsetof(_PyTraceExitState, out_word), 8, 0);
    x64_load(&c->a, TAIL_ARG(0), RSP, NO_INDEX, 1, _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8, 0);
    _PyJitX64_EmitEpilogue(&c->a, entry_abi, c->frame_size, c->npushes, 1);
    /* jmp to the code _PyTrace_Exit() returned */
    x64_jmp_reg(&c->a, target);
    _PyJitX64_EmitEpilogueCfiRestore(&c->a, c->frame_size, c->npushes, 1);
}

/* ---- Direct side-trace linking (pure _PyJitAsm + _PyJitAsm_Place) ---- */

static inline int32_t
fast_frame_disp(uint32_t out_bytes, int32_t at)
{
    return (int32_t)out_bytes + at;
}

static inline int32_t
fast_spill_disp(uint32_t out_bytes, uint32_t slot)
{
    return fast_frame_disp(out_bytes, _PyTRACE_FRAME_SPILLS + 8 * (int32_t)slot);
}

static int
fast_link_gpr_ok(_PyJitLoc loc)
{
    return loc.where == _PyJIT_LOC_GPR &&
           loc.reg < _PyJIT_TARGET_NGPR &&
           loc.reg != R10 && loc.reg != R11 && loc.reg != RSP;
}

static inline void
fast_link_emit_ref_debug_inc(_PyJitAsm *a, uint32_t out_bytes, int done)
{
#ifdef Py_REF_DEBUG
    static_assert(sizeof(((PyObject *)0)->ob_refcnt) == 4,
                  "fast-link Py_REF_DEBUG assumes 32-bit ob_refcnt");
    static_assert(sizeof(((PyInterpreterState *)0)->object_state.reftotal) == 8,
                  "fast-link Py_REF_DEBUG assumes 64-bit reftotal");
    /* Skip reftotal increment if incremented ob_refcnt is immortal (SF=1). */
    x64_jcc(a, CC_S, done);
    x64_load(a, R11, RSP, NO_INDEX, 1,
             fast_frame_disp(out_bytes, _PyTRACE_FRAME_TSTATE), 8, 0);
    x64_load(a, R11, R11, NO_INDEX, 1,
             (int32_t)offsetof(PyThreadState, interp), 8, 0);
    x64_inc_mem64(a, R11,
                  (int32_t)offsetof(PyInterpreterState, object_state.reftotal));
#else
    (void)a;
    (void)out_bytes;
    (void)done;
#endif
}

static inline void
fast_link_emit_dup(_PyJitAsm *a, uint32_t out_bytes)
{
    int done = _PyJitAsm_Label(a);
    x64_test_rr(a, R10, R10);
    x64_jcc(a, CC_E, done);
    x64_mov_imm(a, R11, (int64_t)Py_OWNED_MASK);
    x64_test_rr(a, R10, R11);
    x64_jcc(a, CC_NE, done);
    x64_inc_mem(a, R10, (int32_t)offsetof(PyObject, ob_refcnt),
                (int)sizeof(((PyObject *)0)->ob_refcnt));
    fast_link_emit_ref_debug_inc(a, out_bytes, done);
    _PyJitAsm_Bind(a, done);
}

static int
fast_link_eligible(const _PyCompiledTrace *trace, const _PyTraceExitInfo *info)
{
    if (trace->kernel || trace->stress_state != NULL || info->stub == NULL ||
        info->fast_link.start != NULL) {
        return 0;
    }
    if (info->kind != _PyJIT_SNAP_BEFORE && info->kind != _PyJIT_SNAP_AT) {
        return 0;
    }
    if (info->nreleases != 0 || info->nframes < 1) {
        return 0;
    }
    for (uint32_t i = 1; i < info->nframes; i++) {
        if (info->frames[i].exec != NULL) {
            return 0;
        }
        _PyJitLoc fl = info->frames[i].frame;
        if (!fast_link_gpr_ok(fl) && fl.where != _PyJIT_LOC_SPILL) {
            return 0;
        }
    }
    for (uint32_t h = 0; h < info->nhomes; h++) {
        const _PyTraceExitHome *home = &info->homes[h];
        if (home->slot == _PyTRACE_SLOT_FUNC || home->frame >= info->nframes) {
            return 0;
        }
        switch (home->restore) {
            case _PyJIT_RESTORE_STORE:
            case _PyJIT_RESTORE_INT:
            case _PyJIT_RESTORE_INDEX:
            case _PyJIT_RESTORE_BOOL:
                if (!fast_link_gpr_ok(home->loc) &&
                    home->loc.where != _PyJIT_LOC_SPILL &&
                    home->loc.where != _PyJIT_LOC_CONST) {
                    return 0;
                }
                break;
            case _PyJIT_RESTORE_DOUBLE:
                if (home->loc.where != _PyJIT_LOC_FPR &&
                    home->loc.where != _PyJIT_LOC_SPILL &&
                    home->loc.where != _PyJIT_LOC_CONST) {
                    return 0;
                }
                if (home->loc.where == _PyJIT_LOC_CONST) {
                    /* Computed NaNs allocate distinct owned floats; reject
                     * constant NaN homes so no heap pointer is embedded raw. */
                    double d;
                    uint64_t bits = trace->consts[home->loc.spill];
                    memcpy(&d, &bits, sizeof(d));
                    if (isnan(d)) {
                        return 0;
                    }
                }
                if (home->loc.where == _PyJIT_LOC_FPR &&
                    (home->loc.reg == XMM_SCRATCH_A || home->loc.reg == XMM_SCRATCH_B)) {
                    return 0;
                }
                break;
            case _PyJIT_RESTORE_DUP:
                if (!fast_link_gpr_ok(home->loc) &&
                    home->loc.where != _PyJIT_LOC_SPILL &&
                    home->loc.where != _PyJIT_LOC_CONST) {
                    return 0;
                }
                break;
            default:
                return 0;
        }
    }
    return 1;
}

static void
fast_load_r10(_PyJitAsm *a, const _PyCompiledTrace *trace, uint32_t out_bytes,
              _PyJitLoc loc)
{
    switch (loc.where) {
        case _PyJIT_LOC_GPR:
            x64_mov_rr(a, R10, loc.reg);
            break;
        case _PyJIT_LOC_SPILL:
            x64_load(a, R10, RSP, NO_INDEX, 1, fast_spill_disp(out_bytes, loc.spill), 8, 0);
            break;
        case _PyJIT_LOC_CONST:
            x64_mov_imm(a, R10, (int64_t)trace->consts[loc.spill]);
            break;
        default:
            Py_UNREACHABLE();
    }
}

static void
fast_ensure_frame(_PyJitAsm *a, const _PyTraceExitInfo *info, uint32_t out_bytes,
                  uint8_t frame_idx, int *loaded_frame)
{
    if (*loaded_frame == (int)frame_idx) {
        return;
    }
    if (frame_idx == 0) {
        x64_load(a, R11, RSP, NO_INDEX, 1, fast_frame_disp(out_bytes, _PyTRACE_FRAME_FRAME), 8, 0);
    }
    else {
        _PyJitLoc fl = info->frames[frame_idx].frame;
        if (fl.where == _PyJIT_LOC_GPR) {
            x64_mov_rr(a, R11, fl.reg);
        }
        else {
            x64_load(a, R11, RSP, NO_INDEX, 1, fast_spill_disp(out_bytes, fl.spill), 8, 0);
        }
    }
    *loaded_frame = (int)frame_idx;
}

static inline void
fast_emit_lltrace_guard(_PyJitAsm *a, uint32_t out_bytes, uint8_t *slow_stub)
{
#ifdef Py_DEBUG
    x64_load(a, R11, RSP, NO_INDEX, 1, fast_frame_disp(out_bytes, _PyTRACE_FRAME_FRAME), 8, 0);
    x64_test_mem8_imm(a, R11, (int32_t)offsetof(_PyInterpreterFrame, flags),
                      _PyFRAME_F_LLTRACE_FULL);
    x64_jcc_abs(a, CC_NE, slow_stub);
#else
    (void)a;
    (void)out_bytes;
    (void)slow_stub;
#endif
}

static void
fast_emit_nan_checks(_PyJitAsm *a, const _PyTraceExitInfo *info,
                     uint32_t out_bytes, uint8_t *slow_stub)
{
    for (uint32_t h = 0; h < info->nhomes; h++) {
        const _PyTraceExitHome *home = &info->homes[h];
        if (home->restore != _PyJIT_RESTORE_DOUBLE || home->loc.where == _PyJIT_LOC_CONST) {
            continue;
        }
        int x = home->loc.where == _PyJIT_LOC_FPR ? home->loc.reg : XMM_SCRATCH_A;
        if (home->loc.where == _PyJIT_LOC_SPILL) {
            x64_movsd_load(a, XMM_SCRATCH_A, RSP, fast_spill_disp(out_bytes, home->loc.spill));
        }
        x64_ucomisd_rr(a, x, x);
        x64_jcc_abs(a, CC_P, slow_stub);
    }
}

static void
fast_emit_store_homes(_PyJitAsm *a, const _PyCompiledTrace *trace,
                      const _PyTraceExitInfo *info, uint32_t out_bytes)
{
    int loaded_frame = -1;
    for (uint32_t h = 0; h < info->nhomes && !a->failed; h++) {
        const _PyTraceExitHome *home = &info->homes[h];
        int val_reg = R10;
        if (home->loc.where == _PyJIT_LOC_CONST && home->restore != _PyJIT_RESTORE_DUP) {
            uint64_t bits = trace->consts[home->loc.spill];
            PyValue w;
            switch (home->restore) {
                case _PyJIT_RESTORE_STORE:
                    w = (PyValue){bits};
                    break;
                case _PyJIT_RESTORE_INT:
                    w = _PyValue_FromIntScaled((int64_t)bits);
                    break;
                case _PyJIT_RESTORE_INDEX:
                    w = PyValue_TagIndex((intptr_t)bits);
                    break;
                case _PyJIT_RESTORE_BOOL:
                    w = PyValue_FromBool(bits != 0);
                    break;
                case _PyJIT_RESTORE_DOUBLE: {
                    double d;
                    memcpy(&d, &bits, sizeof(d));
                    assert(!isnan(d));
                    w = PyValue_FromDouble(d);
                    assert(PyValue_IsInlineFloat(w));
                    break;
                }
                default:
                    Py_UNREACHABLE();
            }
            if ((int64_t)w.bits == (int32_t)(int64_t)w.bits) {
                fast_ensure_frame(a, info, out_bytes, home->frame, &loaded_frame);
                x64_store_imm32(a, (int32_t)(int64_t)w.bits, R11, NO_INDEX, 1,
                                (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                                          sizeof(PyValue) * home->slot),
                                8);
                continue;
            }
            x64_mov_imm(a, R10, (int64_t)w.bits);
        }
        else {
            switch (home->restore) {
                case _PyJIT_RESTORE_STORE:
                    if (home->loc.where == _PyJIT_LOC_GPR) {
                        val_reg = home->loc.reg;
                    }
                    else {
                        fast_load_r10(a, trace, out_bytes, home->loc);
                    }
                    break;
                case _PyJIT_RESTORE_INT:
                    fast_load_r10(a, trace, out_bytes, home->loc);
                    x64_shr_imm(a, R10, Py_INT_SHIFT);
                    x64_or_imm64(a, R10, Py_INT_BASE);
                    loaded_frame = -1;
                    break;
                case _PyJIT_RESTORE_INDEX:
                    fast_load_r10(a, trace, out_bytes, home->loc);
                    x64_shl_imm(a, R10, 16);
                    x64_shr_imm(a, R10, 16);
                    x64_or_imm64(a, R10, Py_INDEX_BASE);
                    loaded_frame = -1;
                    break;
                case _PyJIT_RESTORE_BOOL:
                    fast_load_r10(a, trace, out_bytes, home->loc);
                    x64_test_rr(a, R10, R10);
                    x64_mov_imm(a, R10, (int64_t)PyValue_False.bits);
                    x64_mov_imm(a, R11, (int64_t)PyValue_True.bits);
                    x64_cmov(a, CC_NE, R10, R11);
                    loaded_frame = -1;
                    break;
                case _PyJIT_RESTORE_DOUBLE:
                    if (home->loc.where == _PyJIT_LOC_FPR) {
                        x64_movq_from_xmm(a, R10, home->loc.reg);
                    }
                    else {
                        x64_load(a, R10, RSP, NO_INDEX, 1,
                                 fast_spill_disp(out_bytes, home->loc.spill), 8, 0);
                    }
                    x64_add_imm64(a, R10, Py_DOUBLE_OFFSET);
                    loaded_frame = -1;
                    break;
                case _PyJIT_RESTORE_DUP:
                    fast_load_r10(a, trace, out_bytes, home->loc);
                    fast_link_emit_dup(a, out_bytes);
                    loaded_frame = -1;
                    break;
                default:
                    Py_UNREACHABLE();
            }
        }
        fast_ensure_frame(a, info, out_bytes, home->frame, &loaded_frame);
        x64_store(a, val_reg, R11, NO_INDEX, 1,
                  (int32_t)(offsetof(_PyInterpreterFrame, slots) + sizeof(PyValue) * home->slot), 8);
    }
}

/* Emit and install a fast-link trampoline for trace exit -> target.
 * When exec != NULL, links to a method-JIT word entry (checking compile
 * generation, entry table, lltrace, thrash window, updating frame->instr_ptr,
 * and passing 4 tail-call args); when exec == NULL, links to a side trace. */
static void
link_exit_emit(struct _PyTraceManager *mgr, _PyCompiledTrace *trace, uint32_t exit,
               _PyCodeExec *exec, const void *target)
{
    assert(exit < trace->nexits);
    _PyTraceExitInfo *info = &trace->exits[exit];
    if (!fast_link_eligible(trace, info)) {
        return;
    }
    static_assert(sizeof(((_PyThreadStateImpl *)0)->finalizers.count) == 8,
                  "finalizers.count must be 8 bytes");
    static_assert(sizeof(((_PyCompiledTrace *)0)->window_exits) == 4,
                  "window_exits must be 4 bytes");
    _PyJitZone zone;
    _PyJitZone_Init(&zone);
    char msg[128] = "";
    _PyJitAsm a = {
        .zone = &zone,
        .msg = msg,
        .msg_size = sizeof(msg),
    };
    uint32_t out_bytes = trace->out_bytes;
    int npushes = _Py_popcount32(_PyJitX64_SavedRegs(&_PyJitTarget_TailAbi));
    uint8_t *slow_stub = info->stub + X64_NOP5_SIZE;
    _PyInstr *next_instr = exec != NULL ? exec->words + info->word : NULL;
    int mgr_mode = 0;
    uint64_t *exits_to_copy = NULL;
    uint64_t *exits_linked = NULL;
    _PyTrace_GetLinkCounters(mgr, &mgr_mode, &exits_to_copy, &exits_linked);
    _PyCompiledTrace *root = (_PyCompiledTrace *)trace->base.tree;
    int check_thrash = (exec != NULL && mgr_mode == _PyTRACE_ON && root != NULL);

    if (exec != NULL) {
        /* Verify the method-JIT compile generation and entry table are still
         * current before touching any frame state. */
        static_assert(sizeof(exec->jit_compiles) == 1,
                      "fast-link compile generation guard assumes 1-byte jit_compiles");
        x64_mov_imm(&a, R10, (int64_t)(uintptr_t)exec);
        x64_cmp_mem8_imm(&a, R10, (int32_t)offsetof(_PyCodeExec, jit_compiles),
                         (int8_t)exec->jit_compiles);
        x64_jcc_abs(&a, CC_NE, slow_stub);
        x64_load(&a, R10, R10, NO_INDEX, 1,
                 (int32_t)offsetof(_PyCodeExec, jit_entries), 8, 0);
        x64_mov_imm(&a, R11, (int64_t)(uintptr_t)exec->jit_entries);
        x64_cmp_rr(&a, R10, R11);
        x64_jcc_abs(&a, CC_NE, slow_stub);

        /* Debug lltrace guard (no-op in non-Py_DEBUG builds). */
        fast_emit_lltrace_guard(&a, out_bytes, slow_stub);
    }

    /* Bail to slow_stub if finalizers are pending before modifying any slot. */
    x64_load(&a, R11, RSP, NO_INDEX, 1, fast_frame_disp(out_bytes, _PyTRACE_FRAME_TSTATE), 8, 0);
    x64_cmp_mem64_imm8(&a, R11, (int32_t)offsetof(_PyThreadStateImpl, finalizers.count), 0);
    x64_jcc_abs(&a, CC_NE, slow_stub);

    /* Preserve exact _PyTrace_TreeExit thrash accounting on method exits. */
    if (check_thrash) {
        x64_mov_imm(&a, R10, (int64_t)(uintptr_t)&root->window_exits);
        x64_load(&a, R11, R10, NO_INDEX, 1, 0, 4, 0);
        x64_cmp_r_imm(&a, R11, 4, _PyTRACE_THRASH_WINDOW - 1);
        x64_jcc_abs(&a, CC_AE, slow_stub);
    }

    /* Check non-const DOUBLE homes for NaN before modifying any slot, then
     * store each dirty home inline into frames[home->frame]->slots[slot]. */
    fast_emit_nan_checks(&a, info, out_bytes, slow_stub);
    fast_emit_store_homes(&a, trace, info, out_bytes);

    if (exec != NULL) {
        /* Update frame->instr_ptr = next_instr. */
        x64_load(&a, R11, RSP, NO_INDEX, 1, fast_frame_disp(out_bytes, _PyTRACE_FRAME_FRAME), 8, 0);
        x64_mov_imm(&a, R10, (int64_t)(uintptr_t)next_instr);
        x64_store(&a, R10, R11, NO_INDEX, 1, (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
    }
    else if (info->nframes > 1) {
        /* For multi-frame real exits, point tstate->current_frame to the innermost frame. */
        x64_load(&a, R11, RSP, NO_INDEX, 1, fast_frame_disp(out_bytes, _PyTRACE_FRAME_TSTATE), 8, 0);
        _PyJitLoc top = info->frames[info->nframes - 1].frame;
        int tf = top.where == _PyJIT_LOC_GPR ? top.reg : R10;
        if (top.where == _PyJIT_LOC_SPILL) {
            x64_load(&a, R10, RSP, NO_INDEX, 1, fast_spill_disp(out_bytes, top.spill), 8, 0);
        }
        x64_store(&a, tf, R11, NO_INDEX, 1, (int32_t)offsetof(PyThreadState, current_frame), 8);
    }

    /* Maintain exit and thrash counters. */
    x64_mov_imm(&a, R10, (int64_t)(uintptr_t)&info->count);
    x64_inc_mem64(&a, R10, 0);
    x64_mov_imm(&a, R10, (int64_t)(uintptr_t)(exec != NULL ? exits_to_copy : exits_linked));
    x64_inc_mem64(&a, R10, 0);
    if (check_thrash) {
        x64_mov_imm(&a, R10, (int64_t)(uintptr_t)&root->window_exits);
        x64_inc_mem32(&a, R10, 0);
    }

    /* Load Py_IR_TAIL_CC arguments, tear down trace frame, and tail-jump. */
    x64_load(&a, TAIL_ARG(0), RSP, NO_INDEX, 1, fast_frame_disp(out_bytes, _PyTRACE_FRAME_TSTATE), 8, 0);
    x64_load(&a, TAIL_ARG(1), RSP, NO_INDEX, 1, fast_frame_disp(out_bytes, _PyTRACE_FRAME_FRAME), 8, 0);
    if (exec != NULL) {
        x64_mov_imm(&a, TAIL_ARG(2), (int64_t)(uintptr_t)next_instr);
        x64_load(&a, TAIL_ARG(3), TAIL_ARG(2), NO_INDEX, 1, 0, 8, 0);
    }
    _PyJitX64_EmitEpilogue(&a, &_PyJitTarget_TailAbi, trace->frame_size, npushes, 1);
    x64_jmp_abs(&a, target);

    _PyJitCode block = {0};
    _PyJitPlaceOpts opts = {.pool = _PyJIT_MEM_COLD, .with_unwind = 0};
    if (_PyJitAsm_Place(&a, &opts, &block, NULL) < 0) {
        _PyJitZone_Fini(&zone);
        return;
    }
    if (_PyJitX64_PatchJmp5(info->stub, block.start) < 0) {
        _PyJitMemory_Free(&block);
        _PyJitZone_Fini(&zone);
        return;
    }
    info->fast_link = block;
    _PyJitZone_Fini(&zone);
}

void
_PyTraceTarget_LinkExit(struct _PyTraceManager *mgr, _PyCompiledTrace *trace,
                        uint32_t exit, const void *target)
{
    link_exit_emit(mgr, trace, exit, NULL, target);
}

void
_PyTraceTarget_LinkMethodExit(struct _PyTraceManager *mgr,
                              _PyCompiledTrace *trace,
                              uint32_t exit, _PyCodeExec *exec,
                              const void *target)
{
    assert(exit < trace->nexits);
    _PyTraceExitInfo *info = &trace->exits[exit];
    if (info->nframes != 1 || info->link != NULL ||
        exec == NULL || exec->jit_entries == NULL ||
        exec->jit_entries[info->word] != target) {
        return;
    }
    link_exit_emit(mgr, trace, exit, exec, target);
}

void
_PyTraceTarget_UnlinkExit(_PyCompiledTrace *trace, uint32_t exit)
{
    assert(exit < trace->nexits);
    _PyTraceExitInfo *info = &trace->exits[exit];
    if (info->fast_link.start != NULL && info->stub != NULL) {
        (void)_PyJitX64_PatchNop5(info->stub);
    }
}

static _PyOnceFlag g_sse41_once = {0};
static int g_has_sse41 = 0;

static int
init_sse41_support(void *Py_UNUSED(arg))
{
#if defined(__GNUC__) || defined(__clang__)
    __builtin_cpu_init();
    g_has_sse41 = __builtin_cpu_supports("sse4.1") ? 1 : 0;
#endif
    return 0;
}

int
_PyJitTarget_HasSse41(void)
{
    (void)_PyOnceFlag_CallOnce(&g_sse41_once, init_sse41_support, NULL);
    return g_has_sse41;
}

#endif  /* _PY_JIT_SUPPORTED */
