/*
 * AArch64 implementation of the trace-side _PyJitTarget_* and _PyTraceTarget_*
 * contracts (jit_target.h, jit_trace_target.h) over asm.h and masm.h: register
 * file and AAPCS64/tail ABI tables, trace moves, C calls, prologues, exit
 * stubs, peeled loop reentry, and side-trace fast-links.
 *
 * x16/x17 and d30/d31 remain scratch, x18/x29/x30/sp remain unallocatable, and
 * d8-d15 stay excluded so traces incur zero FPR prologue saves. MACHINE-op
 * lowering and shared AArch64 MacroAssembler primitives live in trace_lower.c
 * and masm.c.
 */

#include "Python.h"
#include "pycore_bitutils.h"        // _Py_popcount32()
#include "pycore_ceval_jit.h"       // _Py_IR_TAIL_FORM
#include "pycore_honesty.h"
#include "pycore_interpframe.h"
#include "pycore_jit_memory.h"
#include "pycore_jit_trace.h"
#include "pycore_tstate.h"          // _PyThreadStateImpl
#include "pycore_value.h"
#include "jit_facts.h"
#include "jit_target.h"
#include "jit_trace_target.h"

#ifdef _PY_JIT_SUPPORTED

#include "masm.h"

/* ---- Registers and conventions ---- */

/* Registers:
 *   GPRs: x0-x15 caller-saved allocatable, x19-x28 callee-saved allocatable
 *         (x20=tstate, x21=frame matching preserve_none); x16/x17 scratch
 *         (cycle=x17); x18 reserved (Darwin platform reg); x29=FP, x30=LR,
 *         sp/xzr=31 unallocatable.
 *   FPRs: d0-d7, d16-d29 caller-saved allocatable (22 FPRs); d8-d15 excluded
 *         so preserved[FPR] == 0 (zero FPR prologue saves); d30/d31 scratch
 *         (cycle=d31). */

static const uint8_t GPR_DWARF[_PyJIT_TARGET_NGPR] = {
     0,  1,  2,  3,  4,  5,  6,  7,
     8,  9, 10, 11, 12, 13, 14, 15,
    16, 17, 18, 19, 20, 21, 22, 23,
    24, 25, 26, 27, 28, 29, 30, 31,
};

/* ARMv8-A DWARF columns 64..95 for v0..v31 / d0..d31. */
static const uint8_t FPR_DWARF[_PyJIT_TARGET_NFPR] = {
    64, 65, 66, 67, 68, 69, 70, 71,
    72, 73, 74, 75, 76, 77, 78, 79,
    80, 81, 82, 83, 84, 85, 86, 87,
    88, 89, 90, 91, 92, 93, 94, 95,
};

/* Exclude x16/x17 (scratch), x18 (Darwin platform), x29 (FP), x30 (LR),
 * and 31 (SP/XZR). */
#define A64_GPR_ALLOCATABLE \
    (0xFFFFFFFFu & ~(BIT(A64_SCRATCH0) | BIT(A64_SCRATCH1) | BIT(A64_X18) | \
                     BIT(A64_FP) | BIT(A64_LR) | BIT(A64_SP)))

/* Exclude d8..d15 (AAPCS64 callee-saved FPRs) and d30..d31 (scratch). */
#define A64_FPR_ALLOCATABLE \
    (0xFFFFFFFFu & ~(0x0000FF00u | BIT(A64_FPR_SCRATCH0) | BIT(A64_FPR_SCRATCH1)))

const _PyJitRegFile _PyJitTarget_Regs[_PyJIT_NCLASSES] = {
    [_PyJIT_GPR] = {
        .nregs = _PyJIT_TARGET_NGPR,
        .allocatable = A64_GPR_ALLOCATABLE,
        .scratch = BIT(A64_SCRATCH0) | BIT(A64_SCRATCH1),
        .cycle = A64_SCRATCH1,
        .dwarf = GPR_DWARF,
    },
    [_PyJIT_FPR] = {
        .nregs = _PyJIT_TARGET_NFPR,
        .allocatable = A64_FPR_ALLOCATABLE,
        .scratch = BIT(A64_FPR_SCRATCH0) | BIT(A64_FPR_SCRATCH1),
        .cycle = A64_FPR_SCRATCH1,
        .dwarf = FPR_DWARF,
    },
};

static const uint8_t AAPCS64_GPR_ARGS[] = {
    A64_X0, A64_X1, A64_X2, A64_X3, A64_X4, A64_X5, A64_X6, A64_X7,
};
static const uint8_t AAPCS64_FPR_ARGS[] = {0, 1, 2, 3, 4, 5, 6, 7};
static const uint8_t AAPCS64_GPR_RESULTS[] = {A64_X0, A64_X1};
static const uint8_t AAPCS64_FPR_RESULTS[] = {0, 1};

#define AAPCS64_PRESERVED_GPR \
    (BIT(A64_X19) | BIT(A64_X20) | BIT(A64_X21) | BIT(A64_X22) | \
     BIT(A64_X23) | BIT(A64_X24) | BIT(A64_X25) | BIT(A64_X26) | \
     BIT(A64_X27) | BIT(A64_X28) | BIT(A64_FP)  | BIT(A64_LR)  | \
     BIT(A64_SP))

/* AAPCS64 (Linux AArch64 & Apple Silicon arm64-apple-darwin). */
const _PyJitAbi _PyJitTarget_CAbi = {
    .nargs = {Py_ARRAY_LENGTH(AAPCS64_GPR_ARGS), Py_ARRAY_LENGTH(AAPCS64_FPR_ARGS)},
    .args = {AAPCS64_GPR_ARGS, AAPCS64_FPR_ARGS},
    .results = {AAPCS64_GPR_RESULTS, AAPCS64_FPR_RESULTS},
    .preserved = {AAPCS64_PRESERVED_GPR, 0},
    .stack_align = 16,
    .sret_reg = A64_X8,
    .indirect_call_reg = A64_X9,
    .sret_consumes_arg = 0,
    .agg_hfa_only = 1,
    .agg_large_by_ref = 1,
};

#if _Py_IR_TAIL_FORM == _Py_IR_TAIL_PRESERVE_NONE
static const uint8_t TAIL_GPR_ARGS[] = {A64_X20, A64_X21, A64_X22, A64_X23};
#  define TAIL_PRESERVED 0
#elif _Py_IR_TAIL_FORM == _Py_IR_TAIL_NO_CALLEE_SAVED
static const uint8_t TAIL_GPR_ARGS[] = {A64_X0, A64_X1, A64_X2, A64_X3};
#  define TAIL_PRESERVED 0
#else
static const uint8_t TAIL_GPR_ARGS[] = {A64_X0, A64_X1, A64_X2, A64_X3};
#  define TAIL_PRESERVED AAPCS64_PRESERVED_GPR
#endif

const _PyJitAbi _PyJitTarget_TailAbi = {
    .nargs = {Py_ARRAY_LENGTH(TAIL_GPR_ARGS), 0},
    .args = {TAIL_GPR_ARGS, NULL},
    .results = {AAPCS64_GPR_RESULTS, AAPCS64_FPR_RESULTS},
    .preserved = {TAIL_PRESERVED, 0},
    .stack_align = 16,
    .sret_reg = A64_X8,
    .indirect_call_reg = A64_X9,
};

#define TAIL_ARG(i) (_PyJitTarget_TailAbi.args[_PyJIT_GPR][i])

/* const void *_PyTrace_Exit(PyThreadState *, _PyInterpreterFrame *,
 *                           _PyCompiledTrace *, uint32_t exit,
 *                           _PyTraceExitState *) */
static const _PyTraceCSig EXIT_SIG = {
    5, 1, {_PyTRACE_CS_PTR},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_PTR,
     _PyTRACE_CS_INT(4, 0), _PyTRACE_CS_PTR},
};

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
                a64_brk(&c->a);
            }
            aligned = 1;
        }
        _PyJitAsm_Bind(&c->a, c->const_label[i]);
        _PyJitAsm_Emit64(&c->a, c->consts[i]);
    }
    if (c->owned_mask_label >= 0) {
        if (!aligned) {
            while (_PyJitAsm_SectionLen(&c->a) % 8 != 0) {
                a64_brk(&c->a);
            }
        }
        _PyJitAsm_Bind(&c->a, c->owned_mask_label);
        _PyJitAsm_Emit64(&c->a, (uint64_t)Py_OWNED_MASK);
    }
}

int
_PyJitTarget_TagImm(_PyJitTagImmKind kind, uint64_t *out)
{
    /* AArch64 encodes tag masks and double offsets as single-insn immediates;
     * only full 64-bit singleton words benefit from loop GPR promotion. */
    switch (kind) {
        case _PyJIT_IMM_NONE:
            *out = PyValue_None.bits;
            return 1;
        case _PyJIT_IMM_TRUE:
            *out = PyValue_True.bits;
            return 1;
        default:
            return 0;
    }
}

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
            a64_load_f64_const(c, dst.reg, src.spill);
        }
        else {
            uint64_t uval = c->consts[src.spill];
            int creg = _PyJitCodegen_LoopConstReg(c, uval);
            if (creg >= 0) {
                if (dst.where == _PyJIT_LOC_GPR) {
                    a64_mov_rr(&c->a, dst.reg, creg);
                }
                else {
                    a64_store(&c->a, creg, A64_SP, memory_disp(c, dst), 8);
                }
            }
            else {
                _PyJitTarget_LoadImm(c, dst, (int64_t)uval);
            }
        }
        return;
    }
    if (cls == _PyJIT_FPR && src.where == _PyJIT_LOC_GPR) {
        /* Double bits arriving in a GPR (e.g. AAPCS64 mixed 16B struct return). */
        if (dst.where == _PyJIT_LOC_FPR) {
            a64_fmov_x_to_d(&c->a, dst.reg, src.reg);
            return;
        }
        cls = _PyJIT_GPR;
    }
    if (cls == _PyJIT_GPR && src.where == _PyJIT_LOC_FPR) {
        if (dst.where == _PyJIT_LOC_GPR) {
            a64_fmov_d_to_x(&c->a, dst.reg, src.reg);
            return;
        }
        cls = _PyJIT_FPR;
    }
    if (cls == _PyJIT_FPR) {
        int s = src.where == _PyJIT_LOC_FPR ? src.reg
                : dst.where == _PyJIT_LOC_FPR ? dst.reg : A64_FPR_SCRATCH0;
        if (in_memory(src)) {
            a64_ldr_d(&c->a, s, A64_SP, memory_disp(c, src));
        }
        if (dst.where == _PyJIT_LOC_FPR) {
            a64_fmov_dd(&c->a, dst.reg, s);
        }
        else {
            a64_str_d(&c->a, s, A64_SP, memory_disp(c, dst));
        }
        return;
    }
    int s = src.where == _PyJIT_LOC_GPR ? src.reg
            : dst.where == _PyJIT_LOC_GPR ? dst.reg : A64_SCRATCH0;
    if (in_memory(src)) {
        a64_load(&c->a, s, A64_SP, memory_disp(c, src), 8, 0);
    }
    if (dst.where == _PyJIT_LOC_GPR) {
        a64_mov_rr(&c->a, dst.reg, s);
    }
    else {
        a64_store(&c->a, s, A64_SP, memory_disp(c, dst), 8);
    }
}

void
_PyJitTarget_LoadImm(_PyJitCodegen *c, _PyJitLoc dst, int64_t imm)
{
    if (dst.where == _PyJIT_LOC_GPR) {
        a64_mov_imm(&c->a, dst.reg, imm);
        return;
    }
    if (imm == 0) {
        a64_store(&c->a, A64_ZR, A64_SP, memory_disp(c, dst), 8);
        return;
    }
    a64_mov_imm(&c->a, A64_SCRATCH0, imm);
    a64_store(&c->a, A64_SCRATCH0, A64_SP, memory_disp(c, dst), 8);
}

void
_PyJitTarget_StackWord(_PyJitCodegen *c, _PyJitLoc dst, int32_t disp, int address)
{
    int r = dst.where == _PyJIT_LOC_GPR ? dst.reg : A64_SCRATCH0;
    if (address) {
        a64_add_imm(&c->a, r, A64_SP, disp);
    }
    else {
        a64_load(&c->a, r, A64_SP, disp, 8, 0);
    }
    if (r == A64_SCRATCH0) {
        a64_store(&c->a, A64_SCRATCH0, A64_SP, memory_disp(c, dst), 8);
    }
}

void
_PyJitTarget_CopyWords(_PyJitCodegen *c, uint32_t slot, _PyJitLoc ptr, int word,
                         int nwords)
{
    int p = A64_SCRATCH1;
    if (ptr.where == _PyJIT_LOC_GPR) {
        p = ptr.reg;
    }
    else {
        a64_load(&c->a, A64_SCRATCH1, A64_SP, memory_disp(c, ptr), 8, 0);
    }
    for (int w = 0; w < nwords; w++) {
        a64_load(&c->a, A64_SCRATCH0, p, 8 * (word + w), 8, 0);
        a64_store(&c->a, A64_SCRATCH0, A64_SP, 8 * ((int32_t)slot + w), 8);
    }
}

void
_PyJitTarget_StressCheck(_PyJitCodegen *c, int e)
{
    uint16_t snap = c->exits[e].snap;
    if (!_PyTrace_IsStress(c->stress) ||
        c->ir->snaps[snap].kind == _PyJIT_SNAP_RAISE ||
        _PyJitCodegen_ReturnedCont(c->ir, snap))
    {
        return;
    }
    if (c->stress == _PyTRACE_EXITS) {
        a64_mov_imm(&c->a, A64_SCRATCH1,
                    (int64_t)(uintptr_t)&c->trace->stress_state->countdown);
        a64_load(&c->a, A64_SCRATCH0, A64_SCRATCH1, 0, 4, 0);
        a64_sub_imm32(&c->a, A64_SCRATCH0, A64_SCRATCH0, 1);
        a64_store(&c->a, A64_SCRATCH0, A64_SCRATCH1, 0, 4);
        a64_cmp_imm32(&c->a, A64_SCRATCH0, 0);
        a64_b_cond(&c->a, A64_CC_EQ, c->exits[e].label);
    }
    else {
        a64_mov_imm(&c->a, A64_SCRATCH1,
                    (int64_t)(uintptr_t)&c->trace->stress_state->taken[e]);
        a64_load(&c->a, A64_SCRATCH0, A64_SCRATCH1, 0, 1, 0);
        a64_cmp_imm32(&c->a, A64_SCRATCH0, 0);
        a64_b_cond(&c->a, A64_CC_EQ, c->exits[e].label);
    }
}

/* ---- Jumps and calls ---- */

void
_PyJitTarget_Jump(_PyJitCodegen *c, int label)
{
    a64_b(&c->a, label);
}

void
_PyJitTarget_BranchCond(_PyJitCodegen *c, _PyJitRef cond, int label, int on_true)
{
    c->fuse_want = _PyJIT_NO_REF;
    if (c->fused_value == cond) {
        c->fused_value = _PyJIT_NO_REF;
        a64_b_cond(&c->a, on_true ? c->fused_cc : a64_negate_cc(c->fused_cc), label);
        return;
    }
    int r = use_gpr(c, cond, A64_SCRATCH0);
    a64_cmp_imm(&c->a, r, 0);
    a64_b_cond(&c->a, on_true ? A64_CC_NE : A64_CC_EQ, label);
}

void
_PyJitTarget_Call(_PyJitCodegen *c, const void *fn)
{
    a64_call_abs(&c->a, fn);
}

void
_PyJitTarget_CountPass(_PyJitCodegen *c)
{
    if (c->trace->iterations != NULL) {
        /* 64-bit address materialization reaches both reservation pages (Linux)
         * and separate RW mmap data slabs outside MAP_JIT (Apple Silicon). */
        a64_mov_imm(&c->a, A64_SCRATCH1, (int64_t)(uintptr_t)c->trace->iterations);
        a64_load(&c->a, A64_SCRATCH0, A64_SCRATCH1, 0, 4, 0);
        a64_add_imm32(&c->a, A64_SCRATCH0, A64_SCRATCH0, 1);
        a64_store(&c->a, A64_SCRATCH0, A64_SCRATCH1, 0, 4);
    }
}

#ifdef Py_HONESTY_SCOPES
void
_PyJitTarget_ScopeEnter(_PyJitCodegen *c, uint8_t forbid, const char *name, int32_t save)
{
    intptr_t tls_off = _PyHonesty_ThreadOffset();
    if (tls_off < 0) {
        return;
    }
    int32_t at = (int32_t)tls_off;
    int32_t forbid_at = at + (int32_t)offsetof(_PyHonestyScope, forbid);
    int32_t name_at = at + (int32_t)offsetof(_PyHonestyScope, extern_name);
    a64_mrs_tpidr_el0(&c->a, A64_SCRATCH1);
    a64_load(&c->a, A64_SCRATCH0, A64_SCRATCH1, forbid_at, 8, 0);
    a64_store(&c->a, A64_SCRATCH0, A64_SP, save, 8);
    a64_load(&c->a, A64_SCRATCH0, A64_SCRATCH1, name_at, 8, 0);
    a64_store(&c->a, A64_SCRATCH0, A64_SP, save + 8, 8);
    a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)forbid);
    a64_store(&c->a, A64_SCRATCH0, A64_SCRATCH1, forbid_at, 8);
    a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)(uintptr_t)name);
    a64_store(&c->a, A64_SCRATCH0, A64_SCRATCH1, name_at, 8);
}

void
_PyJitTarget_ScopeLeave(_PyJitCodegen *c, int32_t save)
{
    intptr_t tls_off = _PyHonesty_ThreadOffset();
    if (tls_off < 0) {
        return;
    }
    int32_t at = (int32_t)tls_off;
    a64_mrs_tpidr_el0(&c->a, A64_SCRATCH1);
    a64_load(&c->a, A64_SCRATCH0, A64_SP, save, 8, 0);
    a64_store(&c->a, A64_SCRATCH0, A64_SCRATCH1,
              at + (int32_t)offsetof(_PyHonestyScope, forbid), 8);
    a64_load(&c->a, A64_SCRATCH0, A64_SP, save + 8, 8, 0);
    a64_store(&c->a, A64_SCRATCH0, A64_SCRATCH1,
              at + (int32_t)offsetof(_PyHonestyScope, extern_name), 8);
}
#endif

static int
test_cc(uint8_t test)
{
    switch (test) {
        case _PyTRACE_CT_TRUE:
        case _PyTRACE_CT_NONNULL:
        case _PyTRACE_CT_NONZERO:
            return A64_CC_NE;
        case _PyTRACE_CT_FALSE:
        case _PyTRACE_CT_NULL:
        case _PyTRACE_CT_ZERO:
        case _PyTRACE_CT_INDEX:
            return A64_CC_EQ;
        case _PyTRACE_CT_NEGATIVE:
            return A64_CC_LT;
        case _PyTRACE_CT_POSITIVE:
            return A64_CC_GT;
        case _PyTRACE_CT_NONNEGATIVE:
            return A64_CC_GE;
    }
    Py_UNREACHABLE();
}

/* Sign- or zero-extend narrow register value into dst (64-bit). */
static void
extend_reg_to_64(_PyJitAsm *a, int dst, int src, int width, int is_signed)
{
    switch (width) {
        case 1:
            if (is_signed) {
                a64_sxtb(a, dst, src);
            }
            else {
                a64_uxtb(a, dst, src);
            }
            break;
        case 2:
            if (is_signed) {
                a64_sxth(a, dst, src);
            }
            else {
                a64_uxth(a, dst, src);
            }
            break;
        case 4:
            if (is_signed) {
                a64_sxtw(a, dst, src);
            }
            else {
                a64_mov_rr32(a, dst, src);
            }
            break;
        default:
            a64_mov_rr(a, dst, src);
            break;
    }
}

void
_PyJitTarget_Test(_PyJitCodegen *c, const _PyTraceCTest *t, _PyJitLoc at, int ncase,
                    int holds, int label)
{
    int r = A64_SCRATCH1;
    if (at.where == _PyJIT_LOC_GPR) {
        if (t->width < 8) {
            extend_reg_to_64(&c->a, A64_SCRATCH1, at.reg, t->width, t->is_signed);
            r = A64_SCRATCH1;
        }
        else {
            r = at.reg;
        }
    }
    else {
        assert(in_memory(at));
        a64_load(&c->a, A64_SCRATCH1, A64_SP, memory_disp(c, at),
                 t->width, t->is_signed);
        r = A64_SCRATCH1;
    }
    /* Always use CMP (SUBS) so N, Z, C, and V are all defined (unlike TST). */
    if (t->test == _PyTRACE_CT_INDEX) {
        a64_cmp_imm(&c->a, r, (int64_t)ncase);
    }
    else {
        a64_cmp_imm(&c->a, r, 0);
    }
    int cc = test_cc(t->test);
    a64_b_cond(&c->a, holds ? cc : a64_negate_cc(cc), label);
}

void
_PyJitTarget_MovePart(_PyJitCodegen *c, _PyJitLoc dst, _PyJitLoc src, int cls,
                        int width, int is_signed)
{
    if (width >= 8 || cls == _PyJIT_FPR) {
        _PyJitTarget_Move(c, dst, src, cls);
        return;
    }
    int r = dst.where == _PyJIT_LOC_GPR ? dst.reg : A64_SCRATCH0;
    if (in_memory(src)) {
        a64_load(&c->a, r, A64_SP, memory_disp(c, src), width, is_signed);
    }
    else {
        extend_reg_to_64(&c->a, r, src.reg, width, is_signed);
    }
    if (r == A64_SCRATCH0) {
        a64_store(&c->a, A64_SCRATCH0, A64_SP, memory_disp(c, dst), 8);
    }
}

/* ---- Trace prologue, exit stubs and exit handler ---- */

void
_PyJitTarget_Prologue(_PyJitCodegen *c)
{
    const _PyJitAbi *entry_abi = _PyJitCodegen_EntryAbi(c);
    _PyJitA64_EmitPrologue(&c->a, entry_abi, c->frame_size, c->npushes,
                           c->kernel ? 0 : 1);
    const uint8_t *args = entry_abi->args[_PyJIT_GPR];
    a64_store(&c->a, args[0], A64_SP,
              _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8);
    a64_store(&c->a, args[1], A64_SP,
              _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_FRAME), 8);
    int pt = _PyJitCodegen_PinnedThread(c);
    int pf = _PyJitCodegen_PinnedFrame(c);
    if (pt >= 0) {
        assert(pf >= 0 && pt != pf && pt != args[1]);
        a64_mov_rr(&c->a, pt, args[0]);
        a64_mov_rr(&c->a, pf, args[1]);
    }
}

void
_PyTraceTarget_ReentryPrologue(_PyJitCodegen *c)
{
    assert(!c->kernel);
    const _PyJitAbi *entry_abi = _PyJitCodegen_EntryAbi(c);
    a64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
    _PyJitA64_EmitPrologue(&c->a, entry_abi, c->frame_size, c->npushes, 0);
    const uint8_t *args = entry_abi->args[_PyJIT_GPR];
    a64_store(&c->a, args[0], A64_SP,
              _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8);
    a64_store(&c->a, args[1], A64_SP,
              _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_FRAME), 8);
    int pt = _PyJitCodegen_PinnedThread(c);
    int pf = _PyJitCodegen_PinnedFrame(c);
    if (pt >= 0) {
        assert(pf >= 0 && pt != pf && pt != args[1]);
        a64_mov_rr(&c->a, pt, args[0]);
        a64_mov_rr(&c->a, pf, args[1]);
    }
}

void
_PyTraceTarget_LoadReentryPhi(_PyJitCodegen *c, uint16_t slot, _PyJitLoc dst,
                              uint8_t rep, uint8_t own, uint64_t facts,
                              int fail_label)
{
    /* Load canonical PyValue word from frame->slots[slot] into x17. */
    int pf = _PyJitCodegen_PinnedFrame(c);
    int fbase = pf >= 0 ? pf : A64_SCRATCH1;
    if (pf < 0) {
        a64_load(&c->a, A64_SCRATCH1, A64_SP,
                 _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_FRAME), 8, 0);
    }
    a64_load(&c->a, A64_SCRATCH1, fbase,
             (int32_t)(offsetof(_PyInterpreterFrame, slots) + 8 * (size_t)slot),
             8, 0);

    if (rep == _PyJIT_REP_SCALED) {
        a64_mvn_rr(&c->a, A64_SCRATCH0, A64_SCRATCH1);
        a64_lsr_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, 64 - Py_INT_SHIFT);
        a64_cmp_imm(&c->a, A64_SCRATCH0, 0);
        a64_b_cond(&c->a, A64_CC_NE, fail_label);
        a64_lsl_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, Py_INT_SHIFT);
        _PyJitTarget_Move(c, dst, _PyJitLoc_Reg(_PyJIT_GPR, A64_SCRATCH1),
                            _PyJIT_GPR);
        return;
    }
    if (rep == _PyJIT_REP_F64) {
        a64_lsr_imm(&c->a, A64_SCRATCH0, A64_SCRATCH1, 49);
        a64_sub_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, 1);
        a64_cmp_imm(&c->a, A64_SCRATCH0, (int64_t)((Py_INT_BASE >> 49) - 1));
        a64_b_cond(&c->a, A64_CC_CS, fail_label);
        a64_sub_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, (int64_t)Py_DOUBLE_OFFSET);
        int x = dst.where == _PyJIT_LOC_FPR ? dst.reg : A64_FPR_SCRATCH0;
        a64_fmov_x_to_d(&c->a, x, A64_SCRATCH1);
        if (dst.where != _PyJIT_LOC_FPR) {
            _PyJitTarget_Move(c, dst, _PyJitLoc_Reg(_PyJIT_FPR, x), _PyJIT_FPR);
        }
        return;
    }
    if (rep == _PyJIT_REP_SIZE) {
        a64_lsr_imm(&c->a, A64_SCRATCH0, A64_SCRATCH1, 48);
        a64_cmp_imm(&c->a, A64_SCRATCH0, 1);
        a64_b_cond(&c->a, A64_CC_NE, fail_label);
        a64_sbfx(&c->a, A64_SCRATCH1, A64_SCRATCH1, 0, 48);
        _PyJitTarget_Move(c, dst, _PyJitLoc_Reg(_PyJIT_GPR, A64_SCRATCH1),
                            _PyJIT_GPR);
        return;
    }

    assert(rep == _PyJIT_REP_WORD);
    if (facts & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT)) {
        a64_mvn_rr(&c->a, A64_SCRATCH0, A64_SCRATCH1);
        a64_lsr_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, 64 - Py_INT_SHIFT);
        a64_cmp_imm(&c->a, A64_SCRATCH0, 0);
        a64_b_cond(&c->a, A64_CC_NE, fail_label);
    }
    else if (facts & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT)) {
        a64_lsr_imm(&c->a, A64_SCRATCH0, A64_SCRATCH1, 49);
        a64_sub_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, 1);
        a64_cmp_imm(&c->a, A64_SCRATCH0, (int64_t)((Py_INT_BASE >> 49) - 1));
        a64_b_cond(&c->a, A64_CC_CS, fail_label);
    }
    else if (facts & _PyJIT_FACT_BIT(_PyJIT_FACT_TAGGED_INDEX)) {
        a64_lsr_imm(&c->a, A64_SCRATCH0, A64_SCRATCH1, 48);
        a64_cmp_imm(&c->a, A64_SCRATCH0, 1);
        a64_b_cond(&c->a, A64_CC_NE, fail_label);
    }
    else if (facts & _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT)) {
        a64_cmp_imm(&c->a, A64_SCRATCH1, 0);
        a64_b_cond(&c->a, A64_CC_EQ, fail_label);
        a64_lsr_imm(&c->a, A64_SCRATCH0, A64_SCRATCH1, 48);
        a64_cmp_imm(&c->a, A64_SCRATCH0, 0);
        a64_b_cond(&c->a, A64_CC_NE, fail_label);
        if (own == _PyJIT_OWN_UNCOUNTED ||
            (facts & _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL)))
        {
            a64_tst_imm(&c->a, A64_SCRATCH1, Py_TAG_REFCNT);
            a64_b_cond(&c->a, A64_CC_EQ, fail_label);
        }
        else if (facts & _PyJIT_FACT_BIT(_PyJIT_FACT_COUNTED)) {
            a64_tst_imm(&c->a, A64_SCRATCH1, Py_TAG_REFCNT);
            a64_b_cond(&c->a, A64_CC_NE, fail_label);
        }
    }
    else if (facts & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_NUMBER)) {
        a64_lsr_imm(&c->a, A64_SCRATCH0, A64_SCRATCH1, 49);
        a64_cmp_imm(&c->a, A64_SCRATCH0, 0);
        a64_b_cond(&c->a, A64_CC_EQ, fail_label);
    }
    else {
        if (facts & _PyJIT_FACT_BIT(_PyJIT_FACT_PRESENT)) {
            a64_cmp_imm(&c->a, A64_SCRATCH1, 0);
            a64_b_cond(&c->a, A64_CC_EQ, fail_label);
        }
        if (own == _PyJIT_OWN_UNCOUNTED ||
            (facts & _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL)))
        {
            uint32_t ok_null = a64_cbz_fwd(&c->a, A64_SCRATCH1);
            a64_tst_imm(&c->a, A64_SCRATCH1, (uint64_t)Py_OWNED_MASK);
            a64_b_cond(&c->a, A64_CC_EQ, fail_label);
            a64_patch_fwd(&c->a, ok_null);
        }
        else if (facts & _PyJIT_FACT_BIT(_PyJIT_FACT_COUNTED)) {
            a64_cmp_imm(&c->a, A64_SCRATCH1, 0);
            a64_b_cond(&c->a, A64_CC_EQ, fail_label);
            a64_tst_imm(&c->a, A64_SCRATCH1, (uint64_t)Py_OWNED_MASK);
            a64_b_cond(&c->a, A64_CC_NE, fail_label);
        }
    }
    _PyJitTarget_Move(c, dst, _PyJitLoc_Reg(_PyJIT_GPR, A64_SCRATCH1),
                        _PyJIT_GPR);
}

void
_PyJitTarget_BeginCold(_PyJitCodegen *c)
{
    const _PyJitAbi *entry_abi = _PyJitCodegen_EntryAbi(c);
    _PyJitA64_EmitBodyFrameCfi(&c->a, _PyJitA64_SavedRegs(entry_abi),
                               c->frame_size, c->npushes, 0);
}

void
_PyJitTarget_ExitStub(_PyJitCodegen *c, int exit, int handler)
{
    if (!c->kernel) {
        /* 4-byte patchable head: NOP while unlinked, B imm26 to a direct
         * fast-link trampoline when linked (_PyTraceTarget_LinkExit). */
        a64_nop(&c->a);
    }
    a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)exit);
    a64_store(&c->a, A64_SCRATCH0, A64_SP,
              _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_EXIT), 4);
    a64_b(&c->a, handler);
}

void
_PyJitTarget_ExitHandler(_PyJitCodegen *c)
{
    const _PyJitAbi *entry_abi = _PyJitCodegen_EntryAbi(c);
    if (c->kernel) {
        a64_load(&c->a, A64_X0, A64_SP,
                 _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_EXIT), 4, 0);
        a64_add_imm(&c->a, A64_X0, A64_X0, 1);
        _PyJitA64_EmitEpilogue(&c->a, entry_abi, c->frame_size, c->npushes);
        a64_ret(&c->a);
        _PyJitA64_EmitEpilogueCfiRestore(&c->a, c->frame_size, c->npushes);
        return;
    }
    int32_t state = (int32_t)c->state_off;
    int32_t gpr = state + (int32_t)offsetof(_PyTraceExitState, gpr);
    int32_t fpr = state + (int32_t)offsetof(_PyTraceExitState, fpr);
    for (int r = 0; r < _PyJIT_TARGET_NGPR; r++) {
        if (r != A64_SP) {
            a64_store(&c->a, r, A64_SP, gpr + 8 * r, 8);
        }
    }
    for (int x = 0; x < _PyJIT_TARGET_NFPR; x++) {
        a64_str_d(&c->a, x, A64_SP, fpr + 8 * x);
    }
    a64_add_imm(&c->a, A64_SCRATCH1, A64_SP, _PyJitCodegen_SpillDisp(c, 0));
    a64_store(&c->a, A64_SCRATCH1, A64_SP,
              state + (int32_t)offsetof(_PyTraceExitState, spills), 8);

    _PyTraceCallArg args[5] = {
        {_PyTRACE_SRC_STACK, {0}, _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE)},
        {_PyTRACE_SRC_STACK, {0}, _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_FRAME)},
        {_PyTRACE_SRC_IMM, {0}, (int64_t)(uintptr_t)c->trace},
        {_PyTRACE_SRC_STACK, {0}, _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_EXIT)},
        {_PyTRACE_SRC_STACK_ADDR, {0}, state},
    };
    _PyTraceCallLayout layout;
    if (_PyJitCodegen_Call(c, (const void *)_PyTrace_Exit, &EXIT_SIG, args, NULL,
                           &layout) < 0)
    {
        return;
    }
    /* Hold returned continuation address in A64_SCRATCH0 (never a TAIL_ARG
     * and never restored by EmitEpilogue). */
    a64_mov_rr(&c->a, A64_SCRATCH0, layout.result[0].at.reg);
    a64_load(&c->a, TAIL_ARG(1), A64_SP,
             state + (int32_t)offsetof(_PyTraceExitState, out_frame), 8, 0);
    a64_load(&c->a, TAIL_ARG(2), A64_SP,
             state + (int32_t)offsetof(_PyTraceExitState, out_next), 8, 0);
    a64_load(&c->a, TAIL_ARG(3), A64_SP,
             state + (int32_t)offsetof(_PyTraceExitState, out_word), 8, 0);
    a64_load(&c->a, TAIL_ARG(0), A64_SP,
             _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8, 0);
    _PyJitA64_EmitEpilogue(&c->a, entry_abi, c->frame_size, c->npushes);
    a64_br(&c->a, A64_SCRATCH0);
    _PyJitA64_EmitEpilogueCfiRestore(&c->a, c->frame_size, c->npushes);
}

/* ---- Direct side-trace linking ---- */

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
           loc.reg != A64_SCRATCH0 && loc.reg != A64_SCRATCH1 &&
           loc.reg != A64_SP;
}

static inline void
fast_link_emit_dup(_PyJitAsm *a, uint32_t out_bytes)
{
    int done = _PyJitAsm_Label(a);
    uint32_t sk_null = a64_cbz_fwd(a, A64_SCRATCH0);
    a64_tst_imm(a, A64_SCRATCH0, (uint64_t)Py_OWNED_MASK);
    a64_b_cond(a, A64_CC_NE, done);
    a64_load(a, A64_SCRATCH1, A64_SCRATCH0,
             (int32_t)offsetof(PyObject, ob_refcnt),
             (int)sizeof(((PyObject *)0)->ob_refcnt), 0);
    a64_add_imm32(a, A64_SCRATCH1, A64_SCRATCH1, 1);
    a64_store(a, A64_SCRATCH1, A64_SCRATCH0,
              (int32_t)offsetof(PyObject, ob_refcnt),
              (int)sizeof(((PyObject *)0)->ob_refcnt));
#ifdef Py_REF_DEBUG
    static_assert(sizeof(((PyObject *)0)->ob_refcnt) == 4,
                  "fast-link Py_REF_DEBUG assumes 32-bit ob_refcnt");
    static_assert(sizeof(((PyInterpreterState *)0)->object_state.reftotal) == 8,
                  "fast-link Py_REF_DEBUG assumes 64-bit reftotal");
    /* Skip reftotal increment if incremented ob_refcnt is immortal (bit 31 set). */
    a64_cmp_imm32(a, A64_SCRATCH1, 0);
    a64_b_cond(a, A64_CC_LT, done);
    a64_load(a, A64_SCRATCH1, A64_SP,
             fast_frame_disp(out_bytes, _PyTRACE_FRAME_TSTATE), 8, 0);
    a64_load(a, A64_SCRATCH1, A64_SCRATCH1,
             (int32_t)offsetof(PyThreadState, interp), 8, 0);
    /* Recompute using A64_SCRATCH1 (keep A64_SCRATCH0 holding the object). */
    a64_add_imm(a, A64_SCRATCH1, A64_SCRATCH1,
                (int64_t)offsetof(PyInterpreterState, object_state.reftotal));
    /* Use a tiny stack-preserved temp? No — we only need one extra scratch,
     * and A64_SCRATCH0's value is still needed after dup! Store A64_SCRATCH0
     * to [sp - 16] briefly? No, never write below SP! Instead load reftotal
     * before returning, or re-load A64_SCRATCH0? Even simpler: fast_link_emit_dup
     * is called from fast_emit_store_homes where A64_SCRATCH0 is only written
     * to frame->slots[slot] right after, so push/pop is unnecessary if we save
     * nothing — wait: we have no third scratch register, so use
     * stp/ldp x16, xzr, [sp, #-16]! around reftotal inc (16B aligned!). */
    a64_stp64_pre(a, A64_SCRATCH0, A64_ZR, A64_SP, -16);
    a64_load(a, A64_SCRATCH0, A64_SCRATCH1, 0, 8, 0);
    a64_add_imm(a, A64_SCRATCH0, A64_SCRATCH0, 1);
    a64_store(a, A64_SCRATCH0, A64_SCRATCH1, 0, 8);
    a64_ldp64_post(a, A64_SCRATCH0, A64_ZR, A64_SP, 16);
#else
    (void)out_bytes;
#endif
    a64_patch_fwd(a, sk_null);
    _PyJitAsm_Bind(a, done);
}

static int
fast_link_eligible(const _PyCompiledTrace *trace, const _PyTraceExitInfo *info)
{
    if (trace->kernel || trace->stress_state != NULL || info->stub == NULL ||
        info->fast_link.start != NULL)
    {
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
            case _PyJIT_RESTORE_DUP:
                if (!fast_link_gpr_ok(home->loc) &&
                    home->loc.where != _PyJIT_LOC_SPILL &&
                    home->loc.where != _PyJIT_LOC_CONST)
                {
                    return 0;
                }
                break;
            case _PyJIT_RESTORE_DOUBLE:
                if (home->loc.where != _PyJIT_LOC_FPR &&
                    home->loc.where != _PyJIT_LOC_SPILL &&
                    home->loc.where != _PyJIT_LOC_CONST)
                {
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
                    (home->loc.reg == A64_FPR_SCRATCH0 ||
                     home->loc.reg == A64_FPR_SCRATCH1))
                {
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
fast_load_scratch0(_PyJitAsm *a, const _PyCompiledTrace *trace,
                   uint32_t out_bytes, _PyJitLoc loc)
{
    switch (loc.where) {
        case _PyJIT_LOC_GPR:
            a64_mov_rr(a, A64_SCRATCH0, loc.reg);
            break;
        case _PyJIT_LOC_SPILL:
            a64_load(a, A64_SCRATCH0, A64_SP,
                     fast_spill_disp(out_bytes, loc.spill), 8, 0);
            break;
        case _PyJIT_LOC_CONST:
            a64_mov_imm(a, A64_SCRATCH0, (int64_t)trace->consts[loc.spill]);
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
        a64_load(a, A64_SCRATCH1, A64_SP,
                 fast_frame_disp(out_bytes, _PyTRACE_FRAME_FRAME), 8, 0);
    }
    else {
        _PyJitLoc fl = info->frames[frame_idx].frame;
        if (fl.where == _PyJIT_LOC_GPR) {
            a64_mov_rr(a, A64_SCRATCH1, fl.reg);
        }
        else {
            a64_load(a, A64_SCRATCH1, A64_SP,
                     fast_spill_disp(out_bytes, fl.spill), 8, 0);
        }
    }
    *loaded_frame = (int)frame_idx;
}

static inline void
fast_emit_lltrace_guard(_PyJitAsm *a, uint32_t out_bytes, uint8_t *slow_stub)
{
#ifdef Py_DEBUG
    a64_load(a, A64_SCRATCH1, A64_SP,
             fast_frame_disp(out_bytes, _PyTRACE_FRAME_FRAME), 8, 0);
    a64_load(a, A64_SCRATCH0, A64_SCRATCH1,
             (int32_t)offsetof(_PyInterpreterFrame, flags), 1, 0);
    a64_tst_imm(a, A64_SCRATCH0, (uint64_t)_PyFRAME_F_LLTRACE_FULL);
    a64_b_cond_abs(a, A64_CC_NE, slow_stub);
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
        if (home->restore != _PyJIT_RESTORE_DOUBLE ||
            home->loc.where == _PyJIT_LOC_CONST)
        {
            continue;
        }
        int x = home->loc.where == _PyJIT_LOC_FPR
            ? home->loc.reg : A64_FPR_SCRATCH0;
        if (home->loc.where == _PyJIT_LOC_SPILL) {
            a64_ldr_d(a, A64_FPR_SCRATCH0, A64_SP,
                      fast_spill_disp(out_bytes, home->loc.spill));
        }
        a64_fcmp(a, x, x);
        a64_b_cond_abs(a, A64_CC_VS, slow_stub);
    }
}

static void
fast_emit_store_homes(_PyJitAsm *a, const _PyCompiledTrace *trace,
                      const _PyTraceExitInfo *info, uint32_t out_bytes)
{
    int loaded_frame = -1;
    for (uint32_t h = 0; h < info->nhomes && !a->failed; h++) {
        const _PyTraceExitHome *home = &info->homes[h];
        int val_reg = A64_SCRATCH0;
        if (home->loc.where == _PyJIT_LOC_CONST &&
            home->restore != _PyJIT_RESTORE_DUP)
        {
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
            a64_mov_imm(a, A64_SCRATCH0, (int64_t)w.bits);
        }
        else {
            switch (home->restore) {
                case _PyJIT_RESTORE_STORE:
                    if (home->loc.where == _PyJIT_LOC_GPR) {
                        val_reg = home->loc.reg;
                    }
                    else {
                        fast_load_scratch0(a, trace, out_bytes, home->loc);
                    }
                    break;
                case _PyJIT_RESTORE_INT:
                    fast_load_scratch0(a, trace, out_bytes, home->loc);
                    a64_lsr_imm(a, A64_SCRATCH0, A64_SCRATCH0, Py_INT_SHIFT);
                    a64_orr_imm(a, A64_SCRATCH0, A64_SCRATCH0,
                                (uint64_t)Py_INT_BASE);
                    break;
                case _PyJIT_RESTORE_INDEX:
                    fast_load_scratch0(a, trace, out_bytes, home->loc);
                    a64_ubfx(a, A64_SCRATCH0, A64_SCRATCH0, 0, 48);
                    a64_orr_imm(a, A64_SCRATCH0, A64_SCRATCH0,
                                (uint64_t)Py_INDEX_BASE);
                    break;
                case _PyJIT_RESTORE_BOOL:
                    fast_load_scratch0(a, trace, out_bytes, home->loc);
                    a64_cmp_imm(a, A64_SCRATCH0, 0);
                    a64_mov_imm(a, A64_SCRATCH0, (int64_t)PyValue_False.bits);
                    a64_mov_imm(a, A64_SCRATCH1, (int64_t)PyValue_True.bits);
                    a64_csel(a, A64_SCRATCH0, A64_SCRATCH1, A64_SCRATCH0,
                             A64_CC_NE);
                    loaded_frame = -1;
                    break;
                case _PyJIT_RESTORE_DOUBLE:
                    if (home->loc.where == _PyJIT_LOC_FPR) {
                        a64_fmov_d_to_x(a, A64_SCRATCH0, home->loc.reg);
                    }
                    else {
                        a64_load(a, A64_SCRATCH0, A64_SP,
                                 fast_spill_disp(out_bytes, home->loc.spill),
                                 8, 0);
                    }
                    a64_mov_imm(a, A64_SCRATCH1, (int64_t)Py_DOUBLE_OFFSET);
                    a64_add_rr(a, A64_SCRATCH0, A64_SCRATCH0, A64_SCRATCH1);
                    loaded_frame = -1;
                    break;
                case _PyJIT_RESTORE_DUP:
                    fast_load_scratch0(a, trace, out_bytes, home->loc);
                    fast_link_emit_dup(a, out_bytes);
                    loaded_frame = -1;
                    break;
                default:
                    Py_UNREACHABLE();
            }
        }
        fast_ensure_frame(a, info, out_bytes, home->frame, &loaded_frame);
        a64_store(a, val_reg, A64_SCRATCH1,
                  (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                            sizeof(PyValue) * home->slot),
                  8);
    }
}

static inline void
fast_inc_mem64(_PyJitAsm *a, const void *addr)
{
    a64_mov_imm(a, A64_SCRATCH1, (int64_t)(uintptr_t)addr);
    a64_load(a, A64_SCRATCH0, A64_SCRATCH1, 0, 8, 0);
    a64_add_imm(a, A64_SCRATCH0, A64_SCRATCH0, 1);
    a64_store(a, A64_SCRATCH0, A64_SCRATCH1, 0, 8);
}

static inline void
fast_inc_mem32(_PyJitAsm *a, const void *addr)
{
    a64_mov_imm(a, A64_SCRATCH1, (int64_t)(uintptr_t)addr);
    a64_load(a, A64_SCRATCH0, A64_SCRATCH1, 0, 4, 0);
    a64_add_imm32(a, A64_SCRATCH0, A64_SCRATCH0, 1);
    a64_store(a, A64_SCRATCH0, A64_SCRATCH1, 0, 4);
}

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
    int npushes = _Py_popcount32(_PyJitA64_SavedRegs(&_PyJitTarget_TailAbi));
    uint8_t *slow_stub = info->stub + A64_INSN_SIZE;
    _PyInstr *next_instr = exec != NULL ? exec->words + info->word : NULL;
    int mgr_mode = 0;
    uint64_t *exits_to_copy = NULL;
    uint64_t *exits_linked = NULL;
    _PyTrace_GetLinkCounters(mgr, &mgr_mode, &exits_to_copy, &exits_linked);
    _PyCompiledTrace *root = (_PyCompiledTrace *)trace->base.tree;
    int check_thrash = (exec != NULL && mgr_mode == _PyTRACE_ON && root != NULL);

    if (exec != NULL) {
        static_assert(sizeof(exec->jit_compiles) == 1,
                      "fast-link compile generation guard assumes 1-byte jit_compiles");
        a64_mov_imm(&a, A64_SCRATCH0, (int64_t)(uintptr_t)exec);
        a64_load(&a, A64_SCRATCH1, A64_SCRATCH0,
                 (int32_t)offsetof(_PyCodeExec, jit_compiles), 1, 0);
        a64_cmp_imm(&a, A64_SCRATCH1, (int64_t)exec->jit_compiles);
        a64_b_cond_abs(&a, A64_CC_NE, slow_stub);
        a64_load(&a, A64_SCRATCH0, A64_SCRATCH0,
                 (int32_t)offsetof(_PyCodeExec, jit_entries), 8, 0);
        a64_mov_imm(&a, A64_SCRATCH1, (int64_t)(uintptr_t)exec->jit_entries);
        a64_cmp_rr(&a, A64_SCRATCH0, A64_SCRATCH1);
        a64_b_cond_abs(&a, A64_CC_NE, slow_stub);
        fast_emit_lltrace_guard(&a, out_bytes, slow_stub);
    }

    /* Bail to slow_stub if finalizers are pending before modifying any slot. */
    a64_load(&a, A64_SCRATCH1, A64_SP,
             fast_frame_disp(out_bytes, _PyTRACE_FRAME_TSTATE), 8, 0);
    a64_load(&a, A64_SCRATCH0, A64_SCRATCH1,
             (int32_t)offsetof(_PyThreadStateImpl, finalizers.count), 8, 0);
    a64_cmp_imm(&a, A64_SCRATCH0, 0);
    a64_b_cond_abs(&a, A64_CC_NE, slow_stub);

    if (check_thrash) {
        a64_mov_imm(&a, A64_SCRATCH0, (int64_t)(uintptr_t)&root->window_exits);
        a64_load(&a, A64_SCRATCH1, A64_SCRATCH0, 0, 4, 0);
        a64_cmp_imm32(&a, A64_SCRATCH1, _PyTRACE_THRASH_WINDOW - 1);
        a64_b_cond_abs(&a, A64_CC_CS, slow_stub);
    }

    fast_emit_nan_checks(&a, info, out_bytes, slow_stub);
    fast_emit_store_homes(&a, trace, info, out_bytes);

    if (exec != NULL) {
        a64_load(&a, A64_SCRATCH1, A64_SP,
                 fast_frame_disp(out_bytes, _PyTRACE_FRAME_FRAME), 8, 0);
        a64_mov_imm(&a, A64_SCRATCH0, (int64_t)(uintptr_t)next_instr);
        a64_store(&a, A64_SCRATCH0, A64_SCRATCH1,
                  (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
    }
    else if (info->nframes > 1) {
        a64_load(&a, A64_SCRATCH1, A64_SP,
                 fast_frame_disp(out_bytes, _PyTRACE_FRAME_TSTATE), 8, 0);
        _PyJitLoc top = info->frames[info->nframes - 1].frame;
        int tf = top.where == _PyJIT_LOC_GPR ? top.reg : A64_SCRATCH0;
        if (top.where == _PyJIT_LOC_SPILL) {
            a64_load(&a, A64_SCRATCH0, A64_SP,
                     fast_spill_disp(out_bytes, top.spill), 8, 0);
        }
        a64_store(&a, tf, A64_SCRATCH1,
                  (int32_t)offsetof(PyThreadState, current_frame), 8);
    }

    fast_inc_mem64(&a, &info->count);
    fast_inc_mem64(&a, exec != NULL ? exits_to_copy : exits_linked);
    if (check_thrash) {
        fast_inc_mem32(&a, &root->window_exits);
    }

    a64_load(&a, TAIL_ARG(0), A64_SP,
             fast_frame_disp(out_bytes, _PyTRACE_FRAME_TSTATE), 8, 0);
    a64_load(&a, TAIL_ARG(1), A64_SP,
             fast_frame_disp(out_bytes, _PyTRACE_FRAME_FRAME), 8, 0);
    if (exec != NULL) {
        a64_mov_imm(&a, TAIL_ARG(2), (int64_t)(uintptr_t)next_instr);
        a64_load(&a, TAIL_ARG(3), TAIL_ARG(2), 0, 8, 0);
    }
    _PyJitA64_EmitEpilogue(&a, &_PyJitTarget_TailAbi, trace->frame_size, npushes);
    a64_b_abs(&a, target);

    _PyJitCode block = {0};
    _PyJitPlaceOpts opts = {.pool = _PyJIT_MEM_COLD, .with_unwind = 0};
    if (_PyJitAsm_Place(&a, &opts, &block, NULL) < 0) {
        _PyJitZone_Fini(&zone);
        return;
    }
    if (_PyJitA64_PatchBranch(info->stub, block.start) < 0) {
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
        exec->jit_entries[info->word] != target)
    {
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
        (void)_PyJitA64_PatchNop(info->stub);
    }
}

int
_PyJitTarget_HasSse41(void)
{
    /* FRINTM/FRINTP/FCVTMS/FCVTPS are baseline ARMv8-A instructions. */
    return 1;
}

#endif  /* _PY_JIT_SUPPORTED */
