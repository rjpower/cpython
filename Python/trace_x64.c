/* The trace backend's x86-64 target (Include/internal/pycore_trace_target.h;
 * pyjit/design/jit.md 6.10; externs-and-call-backend.md 2): the register
 * file, the C and tail-call conventions as tables, location moves, jumps
 * and call tests, the prologue, the exit stubs and handler, and patching.
 * The byte encoder is in Python/trace_x64_emit.h; instruction selection for
 * the MACHINE ops is in Python/trace_x64_lower.c.
 *
 * Registers.  Values that are doubles live in xmm0-13, every other value in
 * rax, rcx, rdx, rsi, rdi, r8, r9, rbx and r12-r15.  r10, r11, xmm14 and
 * xmm15 are the emitter's scratch; rsp and rbp are reserved (rbp keeps the
 * driver's frame record, jit.md 5.3). */

#include "Python.h"
#include "pycore_bitutils.h"        // _Py_popcount32()
#include "pycore_interpframe.h"
#include "pycore_jit_memory.h"
#include "pycore_jit_unwind.h"      // DWRF_REG_*
#include "pycore_tstate.h"          // _PyThreadStateImpl
#include "pycore_trace.h"
#include "pycore_honesty.h"
#include "pycore_trace_target.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "ceval_tail.h"             // _Py_IR_TAIL_FORM
#include "trace_x64_emit.h"

#define X64_ENDBR64_SIZE 4

#ifndef NDEBUG
static inline void
x64_assert_endbr64(const uint8_t *start)
{
    static const uint8_t endbr64[X64_ENDBR64_SIZE] = {0xF3, 0x0F, 0x1E, 0xFA};
    assert(memcmp(start, endbr64, sizeof(endbr64)) == 0);
}
#else
static inline void
x64_assert_endbr64(const uint8_t *start)
{
    (void)start;
}
#endif

static const uint8_t X64_NOP5[5] = {0x0F, 0x1F, 0x44, 0x00, 0x00};

/* ---- Registers and conventions ----------------------------------------- */

static const uint8_t GPR_DWARF[_PyTRACE_TARGET_NGPR] = {
    DWRF_REG_AX, DWRF_REG_CX, DWRF_REG_DX, DWRF_REG_BX,
    DWRF_REG_SP, DWRF_REG_BP, DWRF_REG_SI, DWRF_REG_DI,
    DWRF_REG_8, DWRF_REG_9, DWRF_REG_10, DWRF_REG_11,
    DWRF_REG_12, DWRF_REG_13, DWRF_REG_14, DWRF_REG_15,
};
/* xmm0-15 are DWARF columns 17-32 */
static const uint8_t FPR_DWARF[_PyTRACE_TARGET_NFPR] = {
    17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32,
};

const _PyTraceRegFile _PyTraceTarget_Regs[_PyTRACE_NCLASSES] = {
    [_PyTRACE_GPR] = {
        .nregs = _PyTRACE_TARGET_NGPR,
        .allocatable = 0xFFFFu & ~(BIT(RSP) | BIT(RBP) | BIT(R10) | BIT(R11)),
        .scratch = BIT(R10) | BIT(R11),
        .cycle = R11,
        .dwarf = GPR_DWARF,
    },
    [_PyTRACE_FPR] = {
        .nregs = _PyTRACE_TARGET_NFPR,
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
const _PyTraceAbi _PyTraceTarget_CAbi = {
    .nargs = {Py_ARRAY_LENGTH(SYSV_GPR_ARGS), Py_ARRAY_LENGTH(SYSV_FPR_ARGS)},
    .args = {SYSV_GPR_ARGS, SYSV_FPR_ARGS},
    .results = {SYSV_GPR_RESULTS, SYSV_FPR_RESULTS},
    .preserved = {SYSV_PRESERVED, 0},
    .stack_align = 16,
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

const _PyTraceAbi _PyTraceTarget_TailAbi = {
    .nargs = {Py_ARRAY_LENGTH(TAIL_GPR_ARGS), 0},
    .args = {TAIL_GPR_ARGS, NULL},
    .results = {SYSV_GPR_RESULTS, SYSV_FPR_RESULTS},
    .preserved = {TAIL_PRESERVED, 0},
    .stack_align = 16,
};

#define TAIL_ARG(i) (_PyTraceTarget_TailAbi.args[_PyTRACE_GPR][i])

/* const void *_PyTrace_Exit(PyThreadState *, _PyInterpreterFrame *,
 *                           _PyCompiledTrace *, uint32_t exit,
 *                           _PyTraceExitState *) */
static const _PyTraceCSig EXIT_SIG = {
    5, 1, {_PyTRACE_CS_PTR},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_INT(4, 0), _PyTRACE_CS_PTR}};

/* ---- Locations ----------------------------------------------------------- */

void
_PyTraceTarget_Constants(_PyTraceCodegen *c)
{
    int aligned = 0;
    for (uint32_t i = 0; i < c->nconsts; i++) {
        if (c->const_label[i] < 0) {
            continue;
        }
        if (!aligned) {
            while (c->len % 8 != 0) {
                int3(c);
            }
            aligned = 1;
        }
        _PyTraceCodegen_Bind(c, c->const_label[i]);
        imm64(c, c->consts[i]);
    }
}

/* A location in memory: a spill slot, or an outgoing slot of a call */
static int
in_memory(_PyTraceLoc l)
{
    return l.where == _PyTRACE_LOC_SPILL || l.where == _PyTRACE_LOC_ARG;
}

static int32_t
memory_disp(_PyTraceCodegen *c, _PyTraceLoc l)
{
    return l.where == _PyTRACE_LOC_ARG ? 8 * (int32_t)l.spill
                                       : _PyTraceCodegen_SpillDisp(c, l.spill);
}

void
_PyTraceTarget_Move(_PyTraceCodegen *c, _PyTraceLoc dst, _PyTraceLoc src, int cls)
{
    if (_PyTraceLoc_Equal(dst, src)) {
        return;
    }
    if (src.where == _PyTRACE_LOC_CONST) {
        if (dst.where == _PyTRACE_LOC_FPR) {
            sd_const(c, 0x10, dst.reg, src.spill);
        }
        else {
            _PyTraceTarget_LoadImm(c, dst, (int64_t)c->consts[src.spill]);
        }
        return;
    }
    if (cls == _PyTRACE_FPR && src.where == _PyTRACE_LOC_GPR) {
        /* A double's bits in a call's result part: a slot takes them as a
         * word */
        if (dst.where == _PyTRACE_LOC_FPR) {
            movq_to_xmm(c, dst.reg, src.reg);
            return;
        }
        cls = _PyTRACE_GPR;
    }
    if (cls == _PyTRACE_FPR) {
        int s = src.where == _PyTRACE_LOC_FPR ? src.reg
                : dst.where == _PyTRACE_LOC_FPR ? dst.reg : XMM_SCRATCH_A;
        if (in_memory(src)) {
            MOVSD_LOAD(c, s, RSP, memory_disp(c, src));
        }
        if (dst.where == _PyTRACE_LOC_FPR) {
            movsd_rr(c, dst.reg, s);
        }
        else {
            MOVSD_STORE(c, s, RSP, memory_disp(c, dst));
        }
        return;
    }
    int s = src.where == _PyTRACE_LOC_GPR ? src.reg
            : dst.where == _PyTRACE_LOC_GPR ? dst.reg : R10;
    if (in_memory(src)) {
        load(c, s, RSP, NO_INDEX, 1, memory_disp(c, src), 8, 0);
    }
    if (dst.where == _PyTRACE_LOC_GPR) {
        mov_rr(c, dst.reg, s);
    }
    else {
        store(c, s, RSP, NO_INDEX, 1, memory_disp(c, dst), 8);
    }
}

void
_PyTraceTarget_LoadImm(_PyTraceCodegen *c, _PyTraceLoc dst, int64_t imm)
{
    if (dst.where == _PyTRACE_LOC_GPR) {
        mov_imm(c, dst.reg, imm);
        return;
    }
    mov_imm(c, R10, imm);
    store(c, R10, RSP, NO_INDEX, 1, memory_disp(c, dst), 8);
}

void
_PyTraceTarget_StackWord(_PyTraceCodegen *c, _PyTraceLoc dst, int32_t disp, int address)
{
    int r = dst.where == _PyTRACE_LOC_GPR ? dst.reg : R10;
    if (address) {
        lea(c, r, RSP, NO_INDEX, 1, disp);
    }
    else {
        load(c, r, RSP, NO_INDEX, 1, disp, 8, 0);
    }
    if (r == R10) {
        store(c, R10, RSP, NO_INDEX, 1, memory_disp(c, dst), 8);
    }
}

void
_PyTraceTarget_CopyWords(_PyTraceCodegen *c, uint32_t slot, _PyTraceLoc ptr, int word,
                         int nwords)
{
    int p = R11;
    if (ptr.where == _PyTRACE_LOC_GPR) {
        p = ptr.reg;
    }
    else {
        load(c, R11, RSP, NO_INDEX, 1, memory_disp(c, ptr), 8, 0);
    }
    for (int w = 0; w < nwords; w++) {
        load(c, R10, p, NO_INDEX, 1, 8 * (word + w), 8, 0);
        store(c, R10, RSP, NO_INDEX, 1, 8 * ((int32_t)slot + w), 8);
    }
}

/* The stress modes' test before exit e: under exits a countdown, under
 * deopt the exit's byte.  Not before a raise exit, whose exception exists
 * only when the guard really fails, nor before the call of a continuation
 * that reads what the call returned. */
void
_PyTraceTarget_StressCheck(_PyTraceCodegen *c, int e)
{
    uint16_t snap = c->exits[e].snap;
    if (!_PyTrace_IsStress(c->stress) ||
        c->ir->snaps[snap].kind == _PyTRACE_SNAP_RAISE || _PyTraceCodegen_ReturnedCont(c->ir, snap)) {
        return;
    }
    if (c->stress == _PyTRACE_EXITS) {
        mov_imm(c, R11, (int64_t)(uintptr_t)&c->trace->stress_state->countdown);
        inc_dec_mem(c, 1, R11, 0, 4);       // dec dword [r11]
        jcc(c, CC_E, c->exits[e].label);
    }
    else {
        mov_imm(c, R11, (int64_t)(uintptr_t)&c->trace->stress_state->taken[e]);
        cmp_mem8_imm(c, R11, 0, 0);         // cmp byte [r11], 0
        jcc(c, CC_E, c->exits[e].label);
    }
}

/* ---- Jumps and calls -------------------------------------------------- */

void
_PyTraceTarget_Jump(_PyTraceCodegen *c, int label)
{
    jmp(c, label);
}

void
_PyTraceTarget_BranchCond(_PyTraceCodegen *c, _PyTraceRef cond, int label, int on_true)
{
    c->fuse_want = _PyTRACE_NO_REF;
    if (c->fused_value == cond) {
        c->fused_value = _PyTRACE_NO_REF;
        jcc(c, on_true ? c->fused_cc : negate(c->fused_cc), label);
        return;
    }
    int r = use_gpr(c, cond, R10);
    rr(c, 0x85, r, r);
    jcc(c, on_true ? CC_NE : CC_E, label);
}

void
_PyTraceTarget_Call(_PyTraceCodegen *c, const void *fn)
{
    call_abs(c, fn);
}

/* inc dword [rip + iterations] */
void
_PyTraceTarget_CountPass(_PyTraceCodegen *c)
{
    if (c->trace->iterations != NULL) {
        inc_rip_mem32(c, c->trace->iterations);
    }
}

#ifdef Py_HONESTY_SCOPES
/* The scope (forbid, name) current for a call, the scope it replaces saved
 * at [rsp + save]: no register but r11, which no argument is in */
void
_PyTraceTarget_ScopeEnter(_PyTraceCodegen *c, uint8_t forbid, const char *name, int32_t save)
{
    int32_t at = (int32_t)_PyHonesty_ThreadOffset();
    int32_t forbid_at = at + (int32_t)offsetof(_PyHonestyScope, forbid);
    int32_t name_at = at + (int32_t)offsetof(_PyHonestyScope, extern_name);
    mov_fs_load(c, R11, forbid_at);
    store(c, R11, RSP, NO_INDEX, 1, save, 8);
    mov_fs_load(c, R11, name_at);
    store(c, R11, RSP, NO_INDEX, 1, save + 8, 8);
    mov_imm(c, R11, (int64_t)forbid);
    mov_fs_store(c, R11, forbid_at);
    mov_imm(c, R11, (int64_t)(uintptr_t)name);
    mov_fs_store(c, R11, name_at);
}

/* The scope saved at [rsp + save] current again: no register but r11,
 * which no result is in */
void
_PyTraceTarget_ScopeLeave(_PyTraceCodegen *c, int32_t save)
{
    int32_t at = (int32_t)_PyHonesty_ThreadOffset();
    load(c, R11, RSP, NO_INDEX, 1, save, 8, 0);
    mov_fs_store(c, R11, at + (int32_t)offsetof(_PyHonestyScope, forbid));
    load(c, R11, RSP, NO_INDEX, 1, save + 8, 8, 0);
    mov_fs_store(c, R11, at + (int32_t)offsetof(_PyHonestyScope, extern_name));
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
_PyTraceTarget_Test(_PyTraceCodegen *c, const _PyTraceCTest *t, _PyTraceLoc at, int ncase,
                    int holds, int label)
{
    /* A word of the result area is loaded at its width */
    _PyTraceCPart part = {gpr_loc(R11), _PyTRACE_GPR, t->width, t->is_signed, 0, 0, 1};
    if (at.where == _PyTRACE_LOC_GPR) {
        part.at = at;
    }
    else {
        assert(in_memory(at));
        load(c, R11, RSP, NO_INDEX, 1, memory_disp(c, at), t->width, t->is_signed);
        part.width = 8;
    }
    if (t->test == _PyTRACE_CT_INDEX) {
        cmp_r_imm(c, part.at.reg, part.width, ncase);
    }
    else {
        test_part(c, &part);
    }
    int cc = test_cc(t->test);
    jcc(c, holds ? cc : negate(cc), label);
}

void
_PyTraceTarget_MovePart(_PyTraceCodegen *c, _PyTraceLoc dst, _PyTraceLoc src, int cls,
                        int width, int is_signed)
{
    if (width >= 8 || cls == _PyTRACE_FPR) {
        _PyTraceTarget_Move(c, dst, src, cls);
        return;
    }
    /* A narrow integer, extended once: movzx, movsx or movsxd, or mov r32
     * for an unsigned int */
    int r = dst.where == _PyTRACE_LOC_GPR ? dst.reg : R10;
    if (in_memory(src)) {
        load(c, r, RSP, NO_INDEX, 1, memory_disp(c, src), width, is_signed);
    }
    else if (width == 4 && !is_signed) {
        mov_rr32(c, r, src.reg);
    }
    else if (width == 4) {
        movsxd_rr(c, r, src.reg);
    }
    else {
        mov_ext_rr(c, r, src.reg, width, is_signed);
    }
    if (r == R10) {
        store(c, R10, RSP, NO_INDEX, 1, memory_disp(c, dst), 8);
    }
}

/* ---- Prologue, exits and the unwind frame ------------------------------ */

/* The registers the prologue saves: those the entry's convention
 * preserves that the scan allocates */
static uint32_t
saved_registers(_PyTraceCodegen *c)
{
    return _PyTraceCodegen_EntryAbi(c)->preserved[_PyTRACE_GPR] &
           _PyTraceTarget_Regs[_PyTRACE_GPR].allocatable;
}

/* Stack guard-page size and unroll threshold for large-frame probing */
#define STACK_PROBE_PAGE 4096u
#define STACK_PROBE_UNROLL_MAX (4u * STACK_PROBE_PAGE)

/* Touch [rsp] to trigger stack growth / guard-page fault without clobbering
 * any GPR (or qword [rsp], 0). */
static void
probe_stack(_PyTraceCodegen *c)
{
    or_mem64_imm8(c, RSP, 0, 0);
}

static inline void
assert_scratch_regs_disjoint(const _PyTraceCodegen *c)
{
#ifndef NDEBUG
    const _PyTraceAbi *entry_abi = _PyTraceCodegen_EntryAbi(c);
    assert(!(entry_abi->preserved[_PyTRACE_GPR] & (BIT(R10) | BIT(R11))));
    for (int a = 0; a < entry_abi->nargs[_PyTRACE_GPR]; a++) {
        assert(entry_abi->args[_PyTRACE_GPR][a] != R10 &&
               entry_abi->args[_PyTRACE_GPR][a] != R11);
    }
#else
    (void)c;
#endif
}

/* Reserve c->frame_size bytes below rsp with exact DWARF CFI updates and
 * page-by-page guard-page probing when above + c->frame_size exceeds 4 KiB. */
void
_PyTraceX64_EmitStackAlloc(_PyTraceCodegen *c, uint32_t above, int force_imm32)
{
    if (c->frame_size == 0 && !force_imm32) {
        return;
    }
    if (above + c->frame_size <= STACK_PROBE_PAGE) {
        if (force_imm32) {
            alu_imm32(c, 5, RSP, (int32_t)c->frame_size);
        }
        else {
            alu_imm(c, 5, RSP, (int32_t)c->frame_size);
        }
        cfi(c, _PyTRACE_CFI_OFFSET_CFA, 0, above + c->frame_size);
    }
    else if (c->frame_size <= STACK_PROBE_UNROLL_MAX) {
        /* Unrolled 4 KiB stack-probe steps: zero GPRs clobbered, exact CFA
         * after every subtraction. */
        uint32_t cfa = above;
        uint32_t rem = c->frame_size;
        while (rem > STACK_PROBE_PAGE) {
            alu_imm(c, 5, RSP, (int32_t)STACK_PROBE_PAGE);
            cfa += STACK_PROBE_PAGE;
            rem -= STACK_PROBE_PAGE;
            cfi(c, _PyTRACE_CFI_OFFSET_CFA, 0, cfa);
            probe_stack(c);
        }
        alu_imm(c, 5, RSP, (int32_t)rem);
        cfa += rem;
        cfi(c, _PyTRACE_CFI_OFFSET_CFA, 0, cfa);
        probe_stack(c);
    }
    else {
        /* Looped 4 KiB stack probe for frames > 16 KiB.  R10 and R11 are
         * backend scratch registers, never callee-saved and never incoming
         * argument registers in either CAbi or any TailAbi form. */
        assert_scratch_regs_disjoint(c);
        uint32_t rem = c->frame_size % STACK_PROBE_PAGE;
        uint32_t full = c->frame_size - rem;
        mov_rr(c, R10, RSP);
        cfi(c, _PyTRACE_CFI_DEF_CFA, R10, above);
        lea(c, R11, RSP, NO_INDEX, 1, -(int32_t)full);
        int loop = _PyTraceCodegen_NewLabel(c);
        _PyTraceCodegen_Bind(c, loop);
        alu_imm(c, 5, RSP, (int32_t)STACK_PROBE_PAGE);
        probe_stack(c);
        rr(c, 0x39, R11, RSP);              // cmp rsp, r11
        jcc(c, CC_NE, loop);
        if (rem != 0) {
            alu_imm(c, 5, RSP, (int32_t)rem);
            probe_stack(c);
        }
        cfi(c, _PyTRACE_CFI_DEF_CFA, RSP, above + c->frame_size);
    }
}

void
_PyTraceTarget_Prologue(_PyTraceCodegen *c)
{
    endbr64(c);
    uint32_t saved = saved_registers(c);
    assert(c->npushes == _Py_popcount32(saved));
    int i = 0;
    for (int r = 0; r < _PyTRACE_TARGET_NGPR; r++) {
        if (saved & BIT(r)) {
            push(c, r);
            i++;
            cfi(c, _PyTRACE_CFI_OFFSET_CFA, 0, (uint32_t)(_PyTRACE_TARGET_ENTRY_BYTES + 8 * i));
            cfi(c, _PyTRACE_CFI_SAVED, (uint8_t)r, (uint32_t)(i + 1));
        }
    }
    uint32_t above = _PyTRACE_TARGET_ENTRY_BYTES + 8 * (uint32_t)c->npushes;
    _PyTraceX64_EmitStackAlloc(c, above, 1);
    /* The entry's first two arguments: tstate and frame, or in and out */
    const uint8_t *args = _PyTraceCodegen_EntryAbi(c)->args[_PyTRACE_GPR];
    store(c, args[0], RSP, NO_INDEX, 1, _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8);
    store(c, args[1], RSP, NO_INDEX, 1, _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_FRAME), 8);
}

/* Restore rsp and the saved registers; the caller then returns or jumps.
 * The unwind rows around it are remembered and restored, because code
 * that runs on the full frame follows. */
void
_PyTraceX64_Epilogue(_PyTraceCodegen *c)
{
    cfi(c, _PyTRACE_CFI_REMEMBER, 0, 0);
    alu_imm32(c, 0, RSP, (int32_t)c->frame_size);
    cfi(c, _PyTRACE_CFI_OFFSET_CFA, 0, (uint32_t)(_PyTRACE_TARGET_ENTRY_BYTES + 8 * c->npushes));
    uint32_t saved = saved_registers(c);
    int i = c->npushes;
    for (int r = _PyTRACE_TARGET_NGPR - 1; r >= 0; r--) {
        if (saved & BIT(r)) {
            pop(c, r);
            i--;
            cfi(c, _PyTRACE_CFI_OFFSET_CFA, 0, (uint32_t)(_PyTRACE_TARGET_ENTRY_BYTES + 8 * i));
        }
    }
}

void
_PyTraceTarget_ExitStub(_PyTraceCodegen *c, int exit, int handler)
{
    if (!c->kernel) {
        /* 5-byte patchable head: NOP while unlinked, jmp rel32 to a direct
         * fast-link trampoline when linked (_PyTraceTarget_LinkExit) */
        nop5(c);
    }
    /* mov dword [rsp + FRAME_EXIT], exit */
    store_imm32(c, exit, RSP, NO_INDEX, 1,
                _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_EXIT), 4);
    jmp(c, handler);
}

/* Save every register in the exit state, call _PyTrace_Exit() and
 * tail-call what it returns in the tail-call convention; a kernel returns
 * the exit's number + 1 */
void
_PyTraceTarget_ExitHandler(_PyTraceCodegen *c)
{
    if (c->kernel) {
        load(c, RAX, RSP, NO_INDEX, 1, _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_EXIT), 4, 0);
        alu_imm(c, 0, RAX, 1);
        _PyTraceX64_Epilogue(c);
        ret(c);
        cfi(c, _PyTRACE_CFI_RESTORE, 0, 0);
        return;
    }
    int32_t state = (int32_t)c->state_off;
    int32_t gpr = state + (int32_t)offsetof(_PyTraceExitState, gpr);
    int32_t fpr = state + (int32_t)offsetof(_PyTraceExitState, fpr);
    for (int r = 0; r < _PyTRACE_TARGET_NGPR; r++) {
        if (r != RSP) {
            store(c, r, RSP, NO_INDEX, 1, gpr + 8 * r, 8);
        }
    }
    for (int x = 0; x < _PyTRACE_TARGET_NFPR; x++) {
        MOVSD_STORE(c, x, RSP, fpr + 8 * x);
    }
    lea(c, R11, RSP, NO_INDEX, 1, _PyTraceCodegen_SpillDisp(c, 0));
    store(c, R11, RSP, NO_INDEX, 1, state + (int32_t)offsetof(_PyTraceExitState, spills), 8);
    _PyTraceCallArg args[5] = {
        {_PyTRACE_SRC_STACK, {0}, _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE)},
        {_PyTRACE_SRC_STACK, {0}, _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_FRAME)},
        {_PyTRACE_SRC_IMM, {0}, (int64_t)(uintptr_t)c->trace},
        {_PyTRACE_SRC_STACK, {0}, _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_EXIT)},
        {_PyTRACE_SRC_STACK_ADDR, {0}, state},
    };
    _PyTraceCallLayout layout;
    if (_PyTraceCodegen_Call(c, (const void *)_PyTrace_Exit, &EXIT_SIG, args, NULL,
                             &layout) < 0) {
        return;
    }
    int target = layout.result[0].at.reg;
    for (int i = 0; i < _PyTraceTarget_TailAbi.nargs[_PyTRACE_GPR]; i++) {
        assert(TAIL_ARG(i) != target);
    }
    load(c, TAIL_ARG(1), RSP, NO_INDEX, 1,
         state + (int32_t)offsetof(_PyTraceExitState, out_frame), 8, 0);
    load(c, TAIL_ARG(2), RSP, NO_INDEX, 1,
         state + (int32_t)offsetof(_PyTraceExitState, out_next), 8, 0);
    load(c, TAIL_ARG(3), RSP, NO_INDEX, 1,
         state + (int32_t)offsetof(_PyTraceExitState, out_word), 8, 0);
    load(c, TAIL_ARG(0), RSP, NO_INDEX, 1, _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8, 0);
    _PyTraceX64_Epilogue(c);
    /* jmp to the code _PyTrace_Exit() returned */
    jmp_reg(c, target);
    cfi(c, _PyTRACE_CFI_RESTORE, 0, 0);
}

int
_PyTraceTarget_Patch(uint8_t *code, const _PyTraceFixup *f, uintptr_t target)
{
    int64_t rel = (int64_t)(target - (uintptr_t)(code + f->at + 4));
    if (rel != (int32_t)rel) {
        return -1;
    }
    int32_t r32 = (int32_t)rel;
    memcpy(code + f->at, &r32, sizeof(r32));
    return 0;
}

/* ---- Direct side-trace linking ----------------------------------------- */

static int
fast_link_gpr_ok(_PyTraceLoc loc)
{
    return loc.where == _PyTRACE_LOC_GPR &&
           loc.reg < _PyTRACE_TARGET_NGPR &&
           loc.reg != R10 && loc.reg != R11 && loc.reg != RSP;
}

static inline int
fast_link_dup_supported(void)
{
#ifdef Py_REF_DEBUG
    return 0;
#else
    return 1;
#endif
}

static inline void
fast_link_emit_dup(_PyTraceCodegen *c)
{
#ifdef Py_REF_DEBUG
    (void)c;
    Py_UNREACHABLE();
#else
    int done = _PyTraceCodegen_NewLabel(c);
    rr(c, 0x85, R10, R10);
    jcc(c, CC_E, done);
    mov_imm(c, R11, (int64_t)Py_OWNED_MASK);
    rr(c, 0x85, R11, R10);
    jcc(c, CC_NE, done);
    inc_dec_mem(c, 0, R10, (int32_t)offsetof(PyObject, ob_refcnt),
                (int)sizeof(((PyObject *)0)->ob_refcnt));
    _PyTraceCodegen_Bind(c, done);
#endif
}

static int
fast_link_eligible(const _PyCompiledTrace *trace, const _PyTraceExitInfo *info)
{
    if (trace->kernel || trace->stress_state != NULL || info->stub == NULL ||
        info->fast_link.start != NULL) {
        return 0;
    }
    if (info->kind != _PyTRACE_SNAP_BEFORE && info->kind != _PyTRACE_SNAP_AT) {
        return 0;
    }
    if (info->nreleases != 0 || info->nframes < 1) {
        return 0;
    }
    for (uint32_t i = 1; i < info->nframes; i++) {
        if (info->frames[i].exec != NULL) {
            return 0;
        }
        _PyTraceLoc fl = info->frames[i].frame;
        if (!fast_link_gpr_ok(fl) && fl.where != _PyTRACE_LOC_SPILL) {
            return 0;
        }
    }
    for (uint32_t h = 0; h < info->nhomes; h++) {
        const _PyTraceExitHome *home = &info->homes[h];
        if (home->slot == _PyTRACE_SLOT_FUNC || home->frame >= info->nframes) {
            return 0;
        }
        switch (home->restore) {
            case _PyTRACE_RESTORE_STORE:
            case _PyTRACE_RESTORE_INT:
            case _PyTRACE_RESTORE_INDEX:
            case _PyTRACE_RESTORE_BOOL:
                if (!fast_link_gpr_ok(home->loc) &&
                    home->loc.where != _PyTRACE_LOC_SPILL &&
                    home->loc.where != _PyTRACE_LOC_CONST) {
                    return 0;
                }
                break;
            case _PyTRACE_RESTORE_DOUBLE:
                if (home->loc.where != _PyTRACE_LOC_FPR &&
                    home->loc.where != _PyTRACE_LOC_SPILL &&
                    home->loc.where != _PyTRACE_LOC_CONST) {
                    return 0;
                }
                if (home->loc.where == _PyTRACE_LOC_FPR &&
                    (home->loc.reg == XMM_SCRATCH_A || home->loc.reg == XMM_SCRATCH_B)) {
                    return 0;
                }
                break;
            case _PyTRACE_RESTORE_DUP:
                if (!fast_link_dup_supported() ||
                    (!fast_link_gpr_ok(home->loc) &&
                     home->loc.where != _PyTRACE_LOC_SPILL &&
                     home->loc.where != _PyTRACE_LOC_CONST)) {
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
fast_load_r10(_PyTraceCodegen *c, const _PyCompiledTrace *trace, _PyTraceLoc loc)
{
    switch (loc.where) {
        case _PyTRACE_LOC_GPR:
            mov_rr(c, R10, loc.reg);
            break;
        case _PyTRACE_LOC_SPILL:
            load(c, R10, RSP, NO_INDEX, 1, _PyTraceCodegen_SpillDisp(c, loc.spill), 8, 0);
            break;
        case _PyTRACE_LOC_CONST:
            mov_imm(c, R10, (int64_t)trace->consts[loc.spill]);
            break;
        default:
            Py_UNREACHABLE();
    }
}

static void
fast_ensure_frame(_PyTraceCodegen *c, const _PyTraceExitInfo *info, uint8_t frame_idx,
                  int *loaded_frame)
{
    if (*loaded_frame == (int)frame_idx) {
        return;
    }
    if (frame_idx == 0) {
        load(c, R11, RSP, NO_INDEX, 1, _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_FRAME), 8, 0);
    }
    else {
        _PyTraceLoc fl = info->frames[frame_idx].frame;
        if (fl.where == _PyTRACE_LOC_GPR) {
            mov_rr(c, R11, fl.reg);
        }
        else {
            load(c, R11, RSP, NO_INDEX, 1, _PyTraceCodegen_SpillDisp(c, fl.spill), 8, 0);
        }
    }
    *loaded_frame = (int)frame_idx;
}

void
_PyTraceTarget_LinkExit(_PyTraceManager *mgr, _PyCompiledTrace *trace, uint32_t exit,
                        const void *target)
{
    assert(exit < trace->nexits);
    _PyTraceExitInfo *info = &trace->exits[exit];
    if (!fast_link_eligible(trace, info)) {
        return;
    }
    static_assert(sizeof(((_PyThreadStateImpl *)0)->finalizers.count) == 8,
                  "finalizers.count must be 8 bytes");
    _PyTraceZone zone;
    _PyTraceZone_Init(&zone);
    char msg[128] = "";
    _PyTraceCodegen c = {
        .zone = &zone,
        .kernel = 0,
        .msg = msg,
        .msg_size = sizeof(msg),
        .out_bytes = trace->out_bytes,
        .frame_size = trace->frame_size,
    };
    c.npushes = _Py_popcount32(saved_registers(&c));

    uint8_t *slow_stub = info->stub + sizeof(X64_NOP5);

    /* 1. If finalizers are pending, bail out to slow_stub before modifying
     *    any frame slot so _PyTrace_Exit() writes homes and drains them */
    load(&c, R11, RSP, NO_INDEX, 1, _PyTraceCodegen_FrameDisp(&c, _PyTRACE_FRAME_TSTATE), 8, 0);
    cmp_mem64_imm8(&c, R11, (int32_t)offsetof(_PyThreadStateImpl, finalizers.count), 0);
    jcc_abs(&c, CC_NE, slow_stub);

    /* 2. Check non-const DOUBLE homes for NaN before modifying any slot */
    for (uint32_t h = 0; h < info->nhomes; h++) {
        const _PyTraceExitHome *home = &info->homes[h];
        if (home->restore != _PyTRACE_RESTORE_DOUBLE || home->loc.where == _PyTRACE_LOC_CONST) {
            continue;
        }
        int x = home->loc.where == _PyTRACE_LOC_FPR ? home->loc.reg : XMM_SCRATCH_A;
        if (home->loc.where == _PyTRACE_LOC_SPILL) {
            MOVSD_LOAD(&c, XMM_SCRATCH_A, RSP, _PyTraceCodegen_SpillDisp(&c, home->loc.spill));
        }
        sse_rr(&c, 0x66, 0, 0x2E, x, x);    // ucomisd x, x
        jcc_abs(&c, CC_P, slow_stub);
    }

    /* 3. Store each dirty home inline into frames[home->frame]->slots[slot] */
    int loaded_frame = -1;
    for (uint32_t h = 0; h < info->nhomes && !c.failed; h++) {
        const _PyTraceExitHome *home = &info->homes[h];
        int val_reg = R10;
        if (home->loc.where == _PyTRACE_LOC_CONST && home->restore != _PyTRACE_RESTORE_DUP) {
            uint64_t bits = trace->consts[home->loc.spill];
            PyValue w;
            switch (home->restore) {
                case _PyTRACE_RESTORE_STORE:
                    w = (PyValue){bits};
                    break;
                case _PyTRACE_RESTORE_INT:
                    w = _PyValue_FromIntScaled((int64_t)bits);
                    break;
                case _PyTRACE_RESTORE_INDEX:
                    w = PyValue_TagIndex((intptr_t)bits);
                    break;
                case _PyTRACE_RESTORE_BOOL:
                    w = PyValue_FromBool(bits != 0);
                    break;
                case _PyTRACE_RESTORE_DOUBLE: {
                    double d;
                    memcpy(&d, &bits, sizeof(d));
                    w = PyValue_FromDouble(d);
                    break;
                }
                default:
                    Py_UNREACHABLE();
            }
            mov_imm(&c, R10, (int64_t)w.bits);
        }
        else {
            switch (home->restore) {
                case _PyTRACE_RESTORE_STORE:
                    if (home->loc.where == _PyTRACE_LOC_GPR) {
                        val_reg = home->loc.reg;
                    }
                    else {
                        fast_load_r10(&c, trace, home->loc);
                    }
                    break;
                case _PyTRACE_RESTORE_INT:
                    fast_load_r10(&c, trace, home->loc);
                    shift_imm(&c, 5, R10, Py_INT_SHIFT);
                    alu_imm64(&c, 1, R10, Py_INT_BASE);
                    loaded_frame = -1;
                    break;
                case _PyTRACE_RESTORE_INDEX:
                    fast_load_r10(&c, trace, home->loc);
                    shift_imm(&c, 4, R10, 16);
                    shift_imm(&c, 5, R10, 16);
                    alu_imm64(&c, 1, R10, Py_INDEX_BASE);
                    loaded_frame = -1;
                    break;
                case _PyTRACE_RESTORE_BOOL:
                    fast_load_r10(&c, trace, home->loc);
                    rr(&c, 0x85, R10, R10);
                    mov_imm(&c, R10, (int64_t)PyValue_False.bits);
                    mov_imm(&c, R11, (int64_t)PyValue_True.bits);
                    cmov(&c, CC_NE, R10, R11);
                    loaded_frame = -1;
                    break;
                case _PyTRACE_RESTORE_DOUBLE:
                    if (home->loc.where == _PyTRACE_LOC_FPR) {
                        movq_from_xmm(&c, R10, home->loc.reg);
                    }
                    else {
                        load(&c, R10, RSP, NO_INDEX, 1,
                             _PyTraceCodegen_SpillDisp(&c, home->loc.spill), 8, 0);
                    }
                    alu_imm64(&c, 0, R10, Py_DOUBLE_OFFSET);
                    loaded_frame = -1;
                    break;
                case _PyTRACE_RESTORE_DUP:
                    fast_load_r10(&c, trace, home->loc);
                    fast_link_emit_dup(&c);
                    loaded_frame = -1;
                    break;
                default:
                    Py_UNREACHABLE();
            }
        }
        fast_ensure_frame(&c, info, home->frame, &loaded_frame);
        store(&c, val_reg, R11, NO_INDEX, 1,
              (int32_t)(offsetof(_PyInterpreterFrame, slots) + sizeof(PyValue) * home->slot), 8);
    }

    /* 4. For multi-frame real exits, ensure tstate->current_frame points to
     *    the innermost frame */
    if (info->nframes > 1) {
        load(&c, R11, RSP, NO_INDEX, 1, _PyTraceCodegen_FrameDisp(&c, _PyTRACE_FRAME_TSTATE), 8, 0);
        _PyTraceLoc top = info->frames[info->nframes - 1].frame;
        int tf = top.where == _PyTRACE_LOC_GPR ? top.reg : R10;
        if (top.where == _PyTRACE_LOC_SPILL) {
            load(&c, R10, RSP, NO_INDEX, 1, _PyTraceCodegen_SpillDisp(&c, top.spill), 8, 0);
        }
        store(&c, tf, R11, NO_INDEX, 1, (int32_t)offsetof(PyThreadState, current_frame), 8);
    }

    /* 5. Maintain info->count and mgr->exits_linked */
    mov_imm(&c, R10, (int64_t)(uintptr_t)&info->count);
    inc_dec_mem(&c, 0, R10, 0, 8);
    mov_imm(&c, R10, (int64_t)(uintptr_t)&mgr->exits_linked);
    inc_dec_mem(&c, 0, R10, 0, 8);

    /* 6. Pass (tstate, frames[0]) in Py_IR_TAIL_CC, tear down frame, jmp target */
    load(&c, TAIL_ARG(0), RSP, NO_INDEX, 1, _PyTraceCodegen_FrameDisp(&c, _PyTRACE_FRAME_TSTATE), 8, 0);
    load(&c, TAIL_ARG(1), RSP, NO_INDEX, 1, _PyTraceCodegen_FrameDisp(&c, _PyTRACE_FRAME_FRAME), 8, 0);
    _PyTraceX64_Epilogue(&c);
    jmp_abs(&c, target);

    if (c.failed || c.len == 0) {
        _PyTraceZone_Fini(&zone);
        return;
    }
    _PyJitCode block = {0};
    if (_PyJitMemory_Alloc(c.len, &block) < 0) {
        _PyTraceZone_Fini(&zone);
        return;
    }
    uint8_t *base = block.start;
    memcpy(base, c.code, c.len);
    int ok = 1;
    for (int i = 0; i < c.nfixups; i++) {
        _PyTraceFixup *f = &c.fixups[i];
        if (f->label >= 0 && (f->label >= c.nlabels || c.labels[f->label] == UINT32_MAX)) {
            assert(0 && "unbound label in fast-link trampoline");
            ok = 0;
            break;
        }
        uintptr_t dest = f->label >= 0 ? (uintptr_t)(base + c.labels[f->label]) : f->target;
        if (_PyTraceTarget_Patch(base, f, dest) < 0) {
            ok = 0;
            break;
        }
    }
    int64_t stub_rel = (int64_t)((uintptr_t)base - (uintptr_t)(info->stub + 5));
    if (!ok || stub_rel != (int32_t)stub_rel || _PyJitMemory_Seal(&block) < 0) {
        _PyJitMemory_Free(&block);
        _PyTraceZone_Fini(&zone);
        return;
    }
    uint8_t patch[5] = {0xE9};
    int32_t rel32 = (int32_t)stub_rel;
    memcpy(patch + 1, &rel32, sizeof(rel32));
    if (_PyJitMemory_Patch(info->stub, patch, sizeof(patch)) < 0) {
        _PyJitMemory_Free(&block);
        _PyTraceZone_Fini(&zone);
        return;
    }
    info->fast_link = block;
    _PyTraceZone_Fini(&zone);
}

void
_PyTraceTarget_UnlinkExit(_PyCompiledTrace *trace, uint32_t exit)
{
    assert(exit < trace->nexits);
    _PyTraceExitInfo *info = &trace->exits[exit];
    if (info->fast_link.start != NULL && info->stub != NULL) {
        (void)_PyJitMemory_Patch(info->stub, X64_NOP5, sizeof(X64_NOP5));
    }
}

/* ---- Target traits and runtime code patching hooks --------------------- */

int
_PyJitTarget_PinnedThreadReg(void)
{
    return R12;
}

int
_PyJitTarget_PinnedFrameReg(void)
{
    return R13;
}

void
_PyJitTarget_FillTrap(uint8_t *buf, size_t n)
{
    memset(buf, 0xCC, n);
}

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
