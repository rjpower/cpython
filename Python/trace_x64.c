/* The trace backend's x86-64 target (Include/internal/pycore_trace_target.h;
 * pyjit/design/jit.md 6.10; externs-and-call-backend.md 2): the register
 * file, the C and tail-call conventions as tables, the encoder, instruction
 * selection for the MACHINE ops, the prologue, the exit stubs and handler,
 * and patching.
 *
 * Registers.  Values that are doubles live in xmm0-13, every other value in
 * rax, rcx, rdx, rsi, rdi, r8, r9, rbx and r12-r15.  r10, r11, xmm14 and
 * xmm15 are the emitter's scratch; rsp and rbp are reserved (rbp keeps the
 * driver's frame record, jit.md 5.3). */

#include "Python.h"
#include "pycore_bitutils.h"        // _Py_popcount32()
#include "pycore_ceval.h"           // _PY_EVAL_EVENTS_MASK
#include "pycore_code.h"
#include "pycore_interpframe.h"
#include "pycore_jit_memory.h"
#include "pycore_jit_unwind.h"      // DWRF_REG_*
#include "pycore_pythonrun.h"       // _PyOS_STACK_MARGIN_BYTES
#include "pycore_tstate.h"          // _PyThreadStateImpl
#include "pycore_trace.h"
#include "pycore_trace_facts.h"
#include "pycore_honesty.h"
#include "pycore_trace_target.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "ceval_tail.h"             // _Py_IR_TAIL_FORM

/* ---- Registers, conventions and condition codes ------------------------ */

enum {
    RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15
};
#define XMM_SCRATCH_A 14
#define XMM_SCRATCH_B 15

#define BIT(r) (1u << (r))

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

/* The signatures of the runtime helpers the target calls
 * (pycore_trace.h) */
/* int _PyTrace_Dealloc(PyObject *op) */
static const _PyTraceCSig DEALLOC_SIG = {1, 1, {_PyTRACE_CS_INT(4, 1)}, {_PyTRACE_CS_PTR}};
#ifdef Py_REF_DEBUG
/* uint64_t _PyTrace_RefDup(uint64_t word) */
static const _PyTraceCSig REF_DUP_SIG = {1, 1, {_PyTRACE_CS_INT(8, 0)}, {_PyTRACE_CS_INT(8, 0)}};
/* int _PyTrace_RefClose(uint64_t word) */
static const _PyTraceCSig REF_CLOSE_SIG = {1, 1, {_PyTRACE_CS_INT(4, 1)}, {_PyTRACE_CS_INT(8, 0)}};
#endif
/* const void *_PyTrace_Exit(PyThreadState *, _PyInterpreterFrame *,
 *                           _PyCompiledTrace *, uint32_t exit,
 *                           _PyTraceExitState *) */
static const _PyTraceCSig EXIT_SIG = {
    5, 1, {_PyTRACE_CS_PTR},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_INT(4, 0), _PyTRACE_CS_PTR}};

static _PyTraceCallArg
value_arg(_PyTraceLoc loc)
{
    return (_PyTraceCallArg){_PyTRACE_SRC_VALUE, loc, 0};
}

static _PyTraceLoc
gpr_loc(int reg)
{
    return _PyTraceLoc_Reg(_PyTRACE_GPR, reg);
}

enum {
    CC_O, CC_NO, CC_B, CC_AE, CC_E, CC_NE, CC_BE, CC_A,
    CC_S, CC_NS, CC_P, CC_NP, CC_L, CC_GE, CC_LE, CC_G
};

/* ---- Encoding ----------------------------------------------------------- */

/* The encoder records each register an instruction writes, for the check
 * of a lowering against its constraint row (trace_backend.c) */
static inline void
wrote(_PyTraceCodegen *c, int cls, int r)
{
#ifndef NDEBUG
    c->written[cls] |= 1u << r;
#else
    (void)c, (void)cls, (void)r;
#endif
}
#define WROTE(c, r) wrote((c), _PyTRACE_GPR, (r))
#define WROTE_X(c, x) wrote((c), _PyTRACE_FPR, (x))

static void
bytes(_PyTraceCodegen *c, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        _PyTraceCodegen_Byte(c, p[i]);
    }
}

static void
imm32(_PyTraceCodegen *c, int32_t v)
{
    uint32_t u = (uint32_t)v;
    for (int i = 0; i < 4; i++) {
        _PyTraceCodegen_Byte(c, (uint8_t)(u >> (8 * i)));
    }
}

static void
imm64(_PyTraceCodegen *c, uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        _PyTraceCodegen_Byte(c, (uint8_t)(v >> (8 * i)));
    }
}

static void
rel32_to(_PyTraceCodegen *c, int label, uintptr_t target)
{
    _PyTraceCodegen_Fixup(c, label, target);
    imm32(c, 0);
}

static void
cfi(_PyTraceCodegen *c, uint8_t op, uint8_t reg, uint32_t value)
{
    _PyTraceCodegen_Cfi(c, op, _PyTRACE_GPR, reg, value);
}

/* REX for an instruction whose ModRM reg field is r and r/m base b, index
 * x.  byte_regs: an 8-bit operand register 4-7 needs a REX to mean spl..dil */
static void
rex(_PyTraceCodegen *c, int w, int r, int x, int b, int byte_regs)
{
    uint8_t v = 0x40 | (w ? 8 : 0) | ((r & 8) ? 4 : 0) | ((x & 8) ? 2 : 0) | ((b & 8) ? 1 : 0);
    if (v != 0x40 || byte_regs) {
        _PyTraceCodegen_Byte(c, v);
    }
}

#define NO_INDEX (-1)

/* The C stack a residual call needs before it starts: the margin that
   _Py_ReachedRecursionLimitWithMargin() counts in, four times over */
#define RESIDUAL_STACK (4 * (int32_t)_PyOS_STACK_MARGIN_BYTES)

/* A memory operand [base + index * scale + disp] with ModRM reg field reg */
static void
mem(_PyTraceCodegen *c, int reg, int base, int index, int scale, int32_t disp)
{
    int mod = disp == 0 && (base & 7) != RBP ? 0 : disp == (int8_t)disp ? 1 : 2;
    if (index == NO_INDEX && (base & 7) != RSP) {
        _PyTraceCodegen_Byte(c, (uint8_t)((mod << 6) | ((reg & 7) << 3) | (base & 7)));
    }
    else {
        int ss = scale == 8 ? 3 : scale == 4 ? 2 : scale == 2 ? 1 : 0;
        int idx = index == NO_INDEX ? RSP : index;
        _PyTraceCodegen_Byte(c, (uint8_t)((mod << 6) | ((reg & 7) << 3) | 4));
        _PyTraceCodegen_Byte(c, (uint8_t)((ss << 6) | ((idx & 7) << 3) | (base & 7)));
    }
    if (mod == 1) {
        _PyTraceCodegen_Byte(c, (uint8_t)disp);
    }
    else if (mod == 2) {
        imm32(c, disp);
    }
}

static void
modrm_rr(_PyTraceCodegen *c, int reg, int rm)
{
    _PyTraceCodegen_Byte(c, (uint8_t)(0xC0 | ((reg & 7) << 3) | (rm & 7)));
}

/* op r/m64, r64 (or op r64, r/m64 for the load-form opcodes) */
static void
rr(_PyTraceCodegen *c, uint8_t opcode, int reg, int rm)
{
    /* cmp and test write no register; xchg both; the rest r/m */
    if (opcode == 0x87) {
        WROTE(c, reg);
    }
    if (opcode != 0x39 && opcode != 0x85) {
        WROTE(c, rm);
    }
    rex(c, 1, reg, 0, rm, 0);
    _PyTraceCodegen_Byte(c, opcode);
    modrm_rr(c, reg, rm);
}

static void
mov_rr(_PyTraceCodegen *c, int dst, int src)
{
    if (dst != src) {
        rr(c, 0x89, src, dst);
    }
}

/* A load or store of width bytes between reg and [base + index*scale + disp] */
static void
load(_PyTraceCodegen *c, int dst, int base, int index, int scale, int32_t disp, int width,
     int is_signed)
{
    WROTE(c, dst);
    int x = index == NO_INDEX ? 0 : index;
    switch (width) {
        case 8:
            rex(c, 1, dst, x, base, 0);
            _PyTraceCodegen_Byte(c, 0x8B);
            break;
        case 4:
            if (is_signed) {
                rex(c, 1, dst, x, base, 0);
                _PyTraceCodegen_Byte(c, 0x63);
            }
            else {
                rex(c, 0, dst, x, base, 0);
                _PyTraceCodegen_Byte(c, 0x8B);
            }
            break;
        case 2:
        case 1:
            rex(c, is_signed, dst, x, base, 0);
            _PyTraceCodegen_Byte(c, 0x0F);
            _PyTraceCodegen_Byte(c, (uint8_t)((is_signed ? 0xBE : 0xB6) | (width == 2)));
            break;
        default:
            Py_UNREACHABLE();
    }
    mem(c, dst, base, index, scale, disp);
}

static void
store(_PyTraceCodegen *c, int src, int base, int index, int scale, int32_t disp, int width)
{
    int x = index == NO_INDEX ? 0 : index;
    if (width == 2) {
        _PyTraceCodegen_Byte(c, 0x66);
    }
    rex(c, width == 8, src, x, base, width == 1 && src >= 4);
    _PyTraceCodegen_Byte(c, width == 1 ? 0x88 : 0x89);
    mem(c, src, base, index, scale, disp);
}

static void
lea(_PyTraceCodegen *c, int dst, int base, int index, int scale, int32_t disp)
{
    WROTE(c, dst);
    rex(c, 1, dst, index == NO_INDEX ? 0 : index, base, 0);
    _PyTraceCodegen_Byte(c, 0x8D);
    mem(c, dst, base, index, scale, disp);
}

static void
mov_imm(_PyTraceCodegen *c, int dst, int64_t v)
{
    WROTE(c, dst);
    if (v >= 0 && v <= UINT32_MAX) {
        rex(c, 0, 0, 0, dst, 0);
        _PyTraceCodegen_Byte(c, (uint8_t)(0xB8 | (dst & 7)));
        imm32(c, (int32_t)(uint32_t)v);
    }
    else if (v == (int32_t)v) {
        rex(c, 1, 0, 0, dst, 0);
        _PyTraceCodegen_Byte(c, 0xC7);
        modrm_rr(c, 0, dst);
        imm32(c, (int32_t)v);
    }
    else {
        rex(c, 1, 0, 0, dst, 0);
        _PyTraceCodegen_Byte(c, (uint8_t)(0xB8 | (dst & 7)));
        imm64(c, (uint64_t)v);
    }
}

/* ALU r/m64, imm: digit 0 add, 1 or, 4 and, 5 sub, 6 xor, 7 cmp */
static void
alu_imm(_PyTraceCodegen *c, int digit, int dst, int32_t v)
{
    if (digit != 7) {
        WROTE(c, dst);
    }
    rex(c, 1, 0, 0, dst, 0);
    if (v == (int8_t)v) {
        _PyTraceCodegen_Byte(c, 0x83);
        modrm_rr(c, digit, dst);
        _PyTraceCodegen_Byte(c, (uint8_t)v);
    }
    else {
        _PyTraceCodegen_Byte(c, 0x81);
        modrm_rr(c, digit, dst);
        imm32(c, v);
    }
}

/* shl (4), shr (5) or sar (7) by n */
static void
shift_imm(_PyTraceCodegen *c, int digit, int dst, int n)
{
    WROTE(c, dst);
    rex(c, 1, 0, 0, dst, 0);
    _PyTraceCodegen_Byte(c, 0xC1);
    modrm_rr(c, digit, dst);
    _PyTraceCodegen_Byte(c, (uint8_t)n);
}

/* shl (4), shr (5) or sar (7) of dst by cl */
static void
shift_cl(_PyTraceCodegen *c, int digit, int dst)
{
    WROTE(c, dst);
    rex(c, 1, 0, 0, dst, 0);
    _PyTraceCodegen_Byte(c, 0xD3);
    modrm_rr(c, digit, dst);
}

/* imul dst, src */
static void
imul_rr(_PyTraceCodegen *c, int dst, int src)
{
    WROTE(c, dst);
    rex(c, 1, dst, 0, src, 0);
    _PyTraceCodegen_Byte(c, 0x0F);
    _PyTraceCodegen_Byte(c, 0xAF);
    modrm_rr(c, dst, src);
}

static void
setcc(_PyTraceCodegen *c, int cc, int dst)
{
    WROTE(c, dst);
    rex(c, 0, 0, 0, dst, dst >= 4);
    _PyTraceCodegen_Byte(c, 0x0F);
    _PyTraceCodegen_Byte(c, (uint8_t)(0x90 | cc));
    modrm_rr(c, 0, dst);
    /* movzx dst32, dst8 */
    rex(c, 0, dst, 0, dst, dst >= 4);
    _PyTraceCodegen_Byte(c, 0x0F);
    _PyTraceCodegen_Byte(c, 0xB6);
    modrm_rr(c, dst, dst);
}

static void
jcc(_PyTraceCodegen *c, int cc, int label)
{
    _PyTraceCodegen_Byte(c, 0x0F);
    _PyTraceCodegen_Byte(c, (uint8_t)(0x80 | cc));
    rel32_to(c, label, 0);
}

static void
jmp(_PyTraceCodegen *c, int label)
{
    _PyTraceCodegen_Byte(c, 0xE9);
    rel32_to(c, label, 0);
}

/* test r, r at the width of a call's result part, whose bits above it are
 * undefined */
static void
test_part(_PyTraceCodegen *c, const _PyTraceCPart *p)
{
    assert(p->at.where == _PyTRACE_LOC_GPR);
    int r = p->at.reg;
    if (p->width == 2) {
        _PyTraceCodegen_Byte(c, 0x66);
    }
    rex(c, p->width == 8, r, 0, r, p->width == 1 && r >= 4);
    _PyTraceCodegen_Byte(c, p->width == 1 ? 0x84 : 0x85);
    modrm_rr(c, r, r);
}

static void
call_abs(_PyTraceCodegen *c, const void *target)
{
    _PyTraceCodegen_Byte(c, 0xE8);
    rel32_to(c, -1, (uintptr_t)target);
}

static void
push(_PyTraceCodegen *c, int r)
{
    rex(c, 0, 0, 0, r, 0);
    _PyTraceCodegen_Byte(c, (uint8_t)(0x50 | (r & 7)));
}

static void
pop(_PyTraceCodegen *c, int r)
{
    WROTE(c, r);
    rex(c, 0, 0, 0, r, 0);
    _PyTraceCodegen_Byte(c, (uint8_t)(0x58 | (r & 7)));
}

/* An SSE instruction: prefix, 0F, opcode, xmm reg and r/m (a register, or
 * memory when base >= 0) */
static void
sse_rr(_PyTraceCodegen *c, uint8_t prefix, int w, uint8_t opcode, int reg, int rm)
{
    /* ucomisd writes the flags; movq r64, xmm (66 0F 7E) its GPR r/m; the
     * rest the xmm in reg */
    if (opcode == 0x7E) {
        WROTE(c, rm);
    }
    else if (opcode != 0x2E) {
        WROTE_X(c, reg);
    }
    _PyTraceCodegen_Byte(c, prefix);
    rex(c, w, reg, 0, rm, 0);
    _PyTraceCodegen_Byte(c, 0x0F);
    _PyTraceCodegen_Byte(c, opcode);
    modrm_rr(c, reg, rm);
}

static void
sse_mem(_PyTraceCodegen *c, uint8_t prefix, uint8_t opcode, int reg, int base, int32_t disp)
{
    if (opcode != 0x11) {
        WROTE_X(c, reg);
    }
    _PyTraceCodegen_Byte(c, prefix);
    rex(c, 0, reg, 0, base, 0);
    _PyTraceCodegen_Byte(c, 0x0F);
    _PyTraceCodegen_Byte(c, opcode);
    mem(c, reg, base, NO_INDEX, 1, disp);
}

#define MOVSD_LOAD(c, x, base, disp) sse_mem((c), 0xF2, 0x10, (x), (base), (disp))
#define MOVSD_STORE(c, x, base, disp) sse_mem((c), 0xF2, 0x11, (x), (base), (disp))

static void
movsd_rr(_PyTraceCodegen *c, int dst, int src)
{
    if (dst != src) {
        sse_rr(c, 0xF2, 0, 0x10, dst, src);
    }
}

/* movq xmm, r64 */
static void
movq_to_xmm(_PyTraceCodegen *c, int x, int r)
{
    sse_rr(c, 0x66, 1, 0x6E, x, r);
}

/* movq r64, xmm */
static void
movq_from_xmm(_PyTraceCodegen *c, int r, int x)
{
    sse_rr(c, 0x66, 1, 0x7E, x, r);
}

/* ---- Locations ----------------------------------------------------------- */

static int
is_const(_PyTraceCodegen *c, _PyTraceRef v)
{
    return c->ir->ins[v].op == _PyTRACE_OP_trace_Const;
}

/* An F2 0F SSE op (movsd 10, addsd 58, ...) of x and [rip + the constant's
 * entry in the trace's pool] */
static void
sd_const(_PyTraceCodegen *c, uint8_t opcode, int x, uint16_t index)
{
    if (c->const_label[index] < 0) {
        c->const_label[index] = _PyTraceCodegen_NewLabel(c);
    }
    WROTE_X(c, x);
    _PyTraceCodegen_Byte(c, 0xF2);
    rex(c, 0, x, 0, 0, 0);
    _PyTraceCodegen_Byte(c, 0x0F);
    _PyTraceCodegen_Byte(c, opcode);
    _PyTraceCodegen_Byte(c, (uint8_t)(((x & 7) << 3) | 5));    // [rip + disp32]
    rel32_to(c, c->const_label[index], 0);
}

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
                _PyTraceCodegen_Byte(c, 0xCC);
            }
            aligned = 1;
        }
        _PyTraceCodegen_Bind(c, c->const_label[i]);
        imm64(c, c->consts[i]);
    }
}

/* The register that holds GPR value v now: its own or its hold's, or
 * scratch after a load (a constant: its immediate) */
static int
use_gpr(_PyTraceCodegen *c, _PyTraceRef v, int scratch)
{
    _PyTraceLoc l = c->cur[v];
    if (l.where == _PyTRACE_LOC_GPR) {
        return l.reg;
    }
    if (l.where == _PyTRACE_LOC_CONST) {
        mov_imm(c, scratch, (int64_t)c->consts[l.spill]);
        return scratch;
    }
    assert(l.where == _PyTRACE_LOC_SPILL);
    load(c, scratch, RSP, NO_INDEX, 1, _PyTraceCodegen_SpillDisp(c, l.spill), 8, 0);
    return scratch;
}

static int
use_xmm(_PyTraceCodegen *c, _PyTraceRef v, int scratch)
{
    _PyTraceLoc l = c->cur[v];
    if (l.where == _PyTRACE_LOC_FPR) {
        return l.reg;
    }
    if (l.where == _PyTRACE_LOC_CONST) {
        sd_const(c, 0x10, scratch, l.spill);
        return scratch;
    }
    assert(l.where == _PyTRACE_LOC_SPILL);
    MOVSD_LOAD(c, scratch, RSP, _PyTraceCodegen_SpillDisp(c, l.spill));
    return scratch;
}

/* The register a result of instruction k is computed in: its own or its
 * definition's hold's, or r10 (xmm14) when it has neither, which
 * def_done() then stores */
static int
def_reg(_PyTraceCodegen *c, _PyTraceRef k)
{
    _PyTraceLoc l = c->cur[k];
    if (l.where == _PyTRACE_LOC_GPR || l.where == _PyTRACE_LOC_FPR) {
        return l.reg;
    }
    return c->ir->ins[k].rep == _PyTRACE_REP_F64 ? XMM_SCRATCH_A : R10;
}

/* A result in reg goes to its slot if it has one: a spilled value, or a
 * split value computed in its hold */
static void
def_done(_PyTraceCodegen *c, _PyTraceRef k, int reg)
{
    _PyTraceLoc l = c->loc[k];
    if (l.where != _PyTRACE_LOC_SPILL) {
        return;
    }
    if (c->ir->ins[k].rep == _PyTRACE_REP_F64) {
        MOVSD_STORE(c, reg, RSP, _PyTraceCodegen_SpillDisp(c, l.spill));
    }
    else {
        store(c, reg, RSP, NO_INDEX, 1, _PyTraceCodegen_SpillDisp(c, l.spill), 8);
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
        /* dec dword [r11] */
        rex(c, 0, 0, 0, R11, 0);
        _PyTraceCodegen_Byte(c, 0xFF);
        mem(c, 1, R11, NO_INDEX, 1, 0);
        jcc(c, CC_E, c->exits[e].label);
    }
    else {
        mov_imm(c, R11, (int64_t)(uintptr_t)&c->trace->stress_state->taken[e]);
        /* cmp byte [r11], 0 */
        rex(c, 0, 0, 0, R11, 0);
        _PyTraceCodegen_Byte(c, 0x80);
        mem(c, 7, R11, NO_INDEX, 1, 0);
        _PyTraceCodegen_Byte(c, 0);
        jcc(c, CC_E, c->exits[e].label);
    }
}

/* ---- Lowerings ------------------------------------------------------- */

static int
negate(int cc)
{
    return cc ^ 1;
}

/* The end of a test that leaves cc set: the flags for the guard that
 * follows, if it is the test's only use, else a Bool */
static void
test_done(_PyTraceCodegen *c, _PyTraceRef k, int cc)
{
    const _PyTraceIR *ir = c->ir;
    if (!_PyTrace_IsStress(c->stress) && c->uses[k] == 1 && (uint32_t)k + 1 < ir->nins &&
        ir->ins[k + 1].op == _PyTRACE_OP_trace_Guard &&
        _PyTraceV_trace_Guard_of(ir, k + 1).cond == k)
    {
        c->fused_value = k;
        c->fused_cc = cc;
        return;
    }
    int dst = def_reg(c, k);
    setcc(c, cc, dst);
    def_done(c, k, dst);
}

static int
const_imm32(_PyTraceCodegen *c, _PyTraceRef v, int32_t *out)
{
    if (!is_const(c, v)) {
        return 0;
    }
    int64_t imm = _PyTraceV_trace_Const_of(c->ir, v).value;
    if (imm != (int32_t)imm) {
        return 0;
    }
    *out = (int32_t)imm;
    return 1;
}

/* dst = GPR value a: its register's, its slot's or its constant */
static void
load_into(_PyTraceCodegen *c, int dst, _PyTraceRef a)
{
    if (c->cur[a].where == _PyTRACE_LOC_GPR) {
        mov_rr(c, dst, c->cur[a].reg);
    }
    else {
        use_gpr(c, a, dst);
    }
}

/* dst OP= b for a two-operand ALU op (opcode: the r/m64, r64 form, 01 add,
 * 09 or, 21 and, 29 sub, 31 xor, 39 cmp, or AF for imul; digit: the
 * immediate form's, or -1): b as an immediate, from its register, or from
 * its slot in place */
static void
alu_operand(_PyTraceCodegen *c, uint8_t opcode, int digit, int dst, _PyTraceRef b)
{
    int32_t imm;
    if (digit >= 0 && const_imm32(c, b, &imm)) {
        alu_imm(c, digit, dst, imm);
        return;
    }
    _PyTraceLoc l = c->cur[b];
    if (l.where == _PyTRACE_LOC_SPILL) {
        /* The r64, r/m64 form: imul 0F AF, the others opcode + 2 */
        if (opcode != 0x39) {
            WROTE(c, dst);
        }
        rex(c, 1, dst, 0, RSP, 0);
        if (opcode == 0xAF) {
            _PyTraceCodegen_Byte(c, 0x0F);
        }
        _PyTraceCodegen_Byte(c, opcode == 0xAF ? 0xAF : (uint8_t)(opcode + 2));
        mem(c, dst, RSP, NO_INDEX, 1, _PyTraceCodegen_SpillDisp(c, l.spill));
        return;
    }
    int rb = use_gpr(c, b, R11);
    if (opcode == 0xAF) {
        imul_rr(c, dst, rb);
    }
    else {
        rr(c, opcode, rb, dst);
    }
}

/* dst = a OP b for the ALU ops.  dst is not b's register: a result takes
 * only operand 0's (reuse). */
static void
alu(_PyTraceCodegen *c, _PyTraceRef k, _PyTraceRef a, _PyTraceRef b, uint8_t opcode, int digit)
{
    int dst = def_reg(c, k);
    load_into(c, dst, a);
    alu_operand(c, opcode, digit, dst, b);
    def_done(c, k, dst);
}

static void
shift(_PyTraceCodegen *c, _PyTraceRef k, _PyTraceRef a, _PyTraceRef b, int digit)
{
    int32_t imm;
    int dst = def_reg(c, k);
    if (const_imm32(c, b, &imm)) {
        mov_rr(c, dst, use_gpr(c, a, R10));
        shift_imm(c, digit, dst, imm & 63);
        def_done(c, k, dst);
        return;
    }
    /* The count goes through cl, which the op clobbers (its row): no value
     * that lives across the op is in rcx, and the result is written last */
    mov_rr(c, R10, use_gpr(c, a, R10));
    mov_rr(c, RCX, use_gpr(c, b, R11));
    shift_cl(c, digit, R10);
    mov_rr(c, dst, R10);
    def_done(c, k, dst);
}

static void
compare(_PyTraceCodegen *c, _PyTraceRef k, _PyTraceRef a, _PyTraceRef b, int cc)
{
    alu_operand(c, 0x39, 7, use_gpr(c, a, R10), b);
    test_done(c, k, cc);
}

/* The address of a field op's operand: [base + index * scale + disp] */
typedef struct {
    int base, index, scale;
    int32_t disp;
    int width, is_signed;
} address;

/* The address of the memory access a; a pointed array's pointer is loaded
 * into r10.  Uses r10 for the object and r11 for the index when they are
 * spilled. */
static address
field_address(_PyTraceCodegen *c, const _PyTraceAccess *access, int *member)
{
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[access->field];
    int indexed = access->index != _PyTRACE_NO_REF;
    int base = use_gpr(c, access->obj, R10);
    address a = {base, NO_INDEX, 1, f->offset, f->size, f->is_signed};
    *member = 0;
    if (f->shape == _PyTRACE_SHAPE_SCALAR) {
        return a;
    }
    if (!indexed && access->at < 0) {
        /* The member itself: an inline field's address, a pointer */
        *member = 1;
        a.width = 8;
        return a;
    }
    if (f->shape == _PyTRACE_SHAPE_POINTED) {
        load(c, R10, base, NO_INDEX, 1, f->offset, 8, 0);
        a.base = R10;
        a.disp = 0;
    }
    if (indexed) {
        a.index = use_gpr(c, access->index, R11);
        a.scale = f->size;
    }
    else {
        a.disp += (int32_t)(access->at * f->size);
    }
    return a;
}

static void
lower_load_field(_PyTraceCodegen *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    _PyTraceAccess access = _PyTraceIR_Access(c->ir, k);
    int member;
    address a = field_address(c, &access, &member);
    if (ins->rep == _PyTRACE_REP_F64) {
        int x = def_reg(c, k);
        lea(c, R11, a.base, a.index, a.scale, a.disp);
        MOVSD_LOAD(c, x, R11, 0);
        def_done(c, k, x);
        return;
    }
    int dst = def_reg(c, k);
    if (member && _PyTrace_Fields[access.field].shape == _PyTRACE_SHAPE_INLINE) {
        lea(c, dst, a.base, a.index, a.scale, a.disp);
    }
    else {
        load(c, dst, a.base, a.index, a.scale, a.disp, a.width, a.is_signed);
    }
    def_done(c, k, dst);
}

static void
lower_store_field(_PyTraceCodegen *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    _PyTraceAccess access = _PyTraceIR_Access(c->ir, k);
    _PyTraceRef value = _PyTraceIR_StoredValue(c->ir, k);
    int member;
    address a = field_address(c, &access, &member);
    if (member && _PyTrace_Fields[access.field].shape == _PyTRACE_SHAPE_INLINE) {
        _PyTRACE_FAIL(c, "%%%u: a store to an inline field's address", k);
    }
    /* The address in r10, so that the value can use r11 */
    lea(c, R10, a.base, a.index, a.scale, a.disp);
    if (c->ir->ins[value].rep == _PyTRACE_REP_F64) {
        MOVSD_STORE(c, use_xmm(c, value, XMM_SCRATCH_A), R10, 0);
        return;
    }
    if (_PyTraceCodegen_HasResult(ins)) {
        /* The old owner, before the store: into the result's register, or
         * through r11 to its slot before r11 takes the value */
        int old = def_reg(c, k);
        if (old == R10) {
            old = R11;
        }
        load(c, old, R10, NO_INDEX, 1, 0, 8, 0);
        def_done(c, k, old);
    }
    int rv = use_gpr(c, value, R11);
    if (_PyTrace_Fields[access.field].owned &&
        _PyTrace_Fields[access.field].rep == _PyTRACE_REP_PTR &&
        c->ir->ins[value].rep == _PyTRACE_REP_WORD) {
        /* An owner word into an Own<Ptr<...>> field: its object without
         * the immortal tag (_PyValue_ObjectOwnerSteal) */
        if (rv != R11) {
            mov_rr(c, R11, rv);
            rv = R11;
        }
        alu_imm(c, 4, R11, ~(int32_t)Py_TAG_REFCNT);
    }
    store(c, rv, R10, NO_INDEX, 1, 0, a.width);
}

#define REFCNT_OFFSET ((int32_t)offsetof(PyObject, ob_refcnt))
#define REFCNT_WIDTH ((int)sizeof(((PyObject *)0)->ob_refcnt))

/* Whether word v owns no count where it is lowered: what its facts prove
 * there, not its ownership claim (which the verifier checks against them) */
static int
uncounted(_PyTraceCodegen *c, _PyTraceRef v)
{
    return _PyTraceFacts_Uncounted(&c->facts, v, c->at);
}

/* inc or dec of the count of the object in r (digit 0 or 1) */
static void
count_op(_PyTraceCodegen *c, int digit, int r)
{
    rex(c, REFCNT_WIDTH == 8, 0, 0, r, 0);
    _PyTraceCodegen_Byte(c, 0xFF);
    mem(c, digit, r, NO_INDEX, 1, REFCNT_OFFSET);
}

/* What the lowering of a count of word v tests, by v's facts where it is
 * lowered (jit.md 4.7): nothing to count (uncounted), a bare count (an
 * object word with its tag bits clear), the immortal tag bit (an object),
 * or NULL and every tag bit (unknown) */
typedef enum {
    COUNT_NONE,
    COUNT_BARE,
    COUNT_TAG,
    COUNT_ANY,
} count_test;

static count_test
count_test_of(_PyTraceCodegen *c, _PyTraceRef v)
{
    if (uncounted(c, v)) {
        return COUNT_NONE;
    }
    if (_PyTraceFacts_Has(&c->facts, v, _PyTRACE_FACT_BIT(_PyTRACE_FACT_COUNTED), c->at)) {
        return COUNT_BARE;
    }
    if (_PyTraceFacts_Has(&c->facts, v, _PyTRACE_FACT_BIT(_PyTRACE_FACT_OBJECT), c->at)) {
        return COUNT_TAG;
    }
    return COUNT_ANY;
}

/* Jump to label unless word r owns a count, testing what t leaves open */
static void
skip_uncounted(_PyTraceCodegen *c, count_test t, int r, int label)
{
    switch (t) {
        case COUNT_NONE:
        case COUNT_BARE:
            return;
        case COUNT_TAG:
            /* An object word owns a count unless it has the immortal tag */
            rex(c, 0, 0, 0, r, 1);
            _PyTraceCodegen_Byte(c, 0xF6);                    // test r8, Py_TAG_REFCNT
            modrm_rr(c, 0, r);
            _PyTraceCodegen_Byte(c, Py_TAG_REFCNT);
            jcc(c, CC_NE, label);
            return;
        case COUNT_ANY:
            rr(c, 0x85, r, r);                // test r, r
            jcc(c, CC_E, label);
            mov_imm(c, R11, (int64_t)Py_OWNED_MASK);
            rr(c, 0x85, R11, r);              // test r, r11
            jcc(c, CC_NE, label);
            return;
    }
}

/* Save the allocatable registers that a C call clobbers around a cold
 * call, in the exit state */
static void
save_caller_saved(_PyTraceCodegen *c, int restore)
{
    int32_t gpr = (int32_t)(c->state_off + offsetof(_PyTraceExitState, gpr));
    int32_t fpr = (int32_t)(c->state_off + offsetof(_PyTraceExitState, fpr));
    const _PyTraceRegFile *regs = _PyTraceTarget_Regs;
    const uint32_t *preserved = _PyTraceTarget_CAbi.preserved;
    for (int r = 0; r < regs[_PyTRACE_GPR].nregs; r++) {
        if (!(regs[_PyTRACE_GPR].allocatable & ~preserved[_PyTRACE_GPR] & BIT(r))) {
            continue;
        }
        if (restore) {
            load(c, r, RSP, NO_INDEX, 1, gpr + 8 * r, 8, 0);
        }
        else {
            store(c, r, RSP, NO_INDEX, 1, gpr + 8 * r, 8);
        }
    }
    for (int x = 0; x < regs[_PyTRACE_FPR].nregs; x++) {
        if (!(regs[_PyTRACE_FPR].allocatable & ~preserved[_PyTRACE_FPR] & BIT(x))) {
            continue;
        }
        if (restore) {
            MOVSD_LOAD(c, x, RSP, fpr + 8 * x);
        }
        else {
            MOVSD_STORE(c, x, RSP, fpr + 8 * x);
        }
    }
}

static void
lower_dup(_PyTraceCodegen *c, _PyTraceRef k, _PyTraceRef v)
{
    int dst = def_reg(c, k);
    mov_rr(c, dst, use_gpr(c, v, R10));
    if (!uncounted(c, v)) {
#ifdef Py_REF_DEBUG
        /* v's interval may end here, in a register the call clobbers: the
         * call gives the word back */
        _PyTraceCallArg arg = value_arg(gpr_loc(dst));
        _PyTraceCallLayout layout;
        if (_PyTraceCodegen_Call(c, (const void *)_PyTrace_RefDup, &REF_DUP_SIG, &arg, NULL,
                                 &layout) < 0) {
            return;
        }
        (void)count_op;
        (void)skip_uncounted;
        _PyTraceTarget_Move(c, gpr_loc(dst), layout.result[0].at, _PyTRACE_GPR);
#else
        int done = _PyTraceCodegen_NewLabel(c);
        skip_uncounted(c, count_test_of(c, v), dst, done);
        count_op(c, 0, dst);
        _PyTraceCodegen_Bind(c, done);
#endif
    }
    def_done(c, k, dst);
}

static void
lower_close(_PyTraceCodegen *c, const _PyTraceIns *ins, _PyTraceRef v)
{
    if (uncounted(c, v)) {
        return;
    }
    int e = _PyTraceCodegen_NewExit(c, ins->snap);
    if (c->failed) {
        return;
    }
#ifdef Py_REF_DEBUG
    _PyTraceCallArg arg = value_arg(c->loc[v]);
    _PyTraceCallLayout layout;
    if (_PyTraceCodegen_Call(c, (const void *)_PyTrace_RefClose, &REF_CLOSE_SIG, &arg, NULL,
                             &layout) < 0) {
        return;
    }
    test_part(c, &layout.result[0]);
    jcc(c, CC_NE, c->exits[e].label);
#else
    int r = use_gpr(c, v, R10);
    int done = _PyTraceCodegen_NewLabel(c);
    int cold = _PyTraceCodegen_NewLabel(c);
    skip_uncounted(c, count_test_of(c, v), r, done);
    count_op(c, 1, r);
    jcc(c, CC_E, cold);
    _PyTraceCodegen_Bind(c, done);
    if (_PyTraceCodegen_Grow(c, (void **)&c->colds, &c->colds_cap, c->ncolds,
                             sizeof(_PyTraceColdClose)) == 0) {
        c->colds[c->ncolds++] = (_PyTraceColdClose){cold, done, (uint8_t)r, e};
    }
#endif
}

/* The zero path of a close, out of line */
void
_PyTraceTarget_ColdClose(_PyTraceCodegen *c, const _PyTraceColdClose *cc)
{
    _PyTraceCodegen_Bind(c, cc->label);
    save_caller_saved(c, 0);
    /* The object is in its register, or in r10 when it is spilled */
    _PyTraceCallArg arg = value_arg(gpr_loc(cc->reg));
    _PyTraceCallLayout layout;
    if (_PyTraceCodegen_Call(c, (const void *)_PyTrace_Dealloc, &DEALLOC_SIG, &arg, NULL,
                             &layout) < 0) {
        return;
    }
    /* Whether the finalizer queue has entries, kept in r11 while the
     * registers come back */
    _PyTraceCPart pending = layout.result[0];
    _PyTraceTarget_Move(c, gpr_loc(R11), pending.at, _PyTRACE_GPR);
    pending.at = gpr_loc(R11);
    save_caller_saved(c, 1);
    test_part(c, &pending);
    jcc(c, CC_NE, c->exits[cc->exit].label);
    jmp(c, cc->back);
}

/* ---- Jumps and calls -------------------------------------------------- */

void
_PyTraceTarget_Jump(_PyTraceCodegen *c, int label)
{
    jmp(c, label);
}

void
_PyTraceTarget_Call(_PyTraceCodegen *c, const void *fn)
{
    call_abs(c, fn);
}

#ifdef Py_HONESTY_SCOPES
/* mov r11, fs:[disp] (load) or mov fs:[disp], r11: the thread's honesty
 * scope, at its offset from the thread pointer */
static void
fs_r11(_PyTraceCodegen *c, int is_load, int32_t disp)
{
    _PyTraceCodegen_Byte(c, 0x64);
    rex(c, 1, R11, 0, 0, 0);
    _PyTraceCodegen_Byte(c, is_load ? 0x8B : 0x89);
    /* ModRM [SIB], SIB: no base, no index, disp32 */
    _PyTraceCodegen_Byte(c, (uint8_t)(((R11 & 7) << 3) | 4));
    _PyTraceCodegen_Byte(c, 0x25);
    imm32(c, disp);
}

/* The scope (forbid, name) current for a call, the scope it replaces saved
 * at [rsp + save]: no register but r11, which no argument is in */
void
_PyTraceTarget_ScopeEnter(_PyTraceCodegen *c, uint8_t forbid, const char *name, int32_t save)
{
    int32_t at = (int32_t)_PyHonesty_ThreadOffset();
    int32_t forbid_at = at + (int32_t)offsetof(_PyHonestyScope, forbid);
    int32_t name_at = at + (int32_t)offsetof(_PyHonestyScope, extern_name);
    fs_r11(c, 1, forbid_at);
    store(c, R11, RSP, NO_INDEX, 1, save, 8);
    fs_r11(c, 1, name_at);
    store(c, R11, RSP, NO_INDEX, 1, save + 8, 8);
    /* mov r11d, forbid; mov fs:[forbid_at], r11 (the word's other bytes
     * are the struct's padding) */
    _PyTraceCodegen_Byte(c, 0x41);
    _PyTraceCodegen_Byte(c, (uint8_t)(0xB8 | (R11 & 7)));
    imm32(c, forbid);
    fs_r11(c, 0, forbid_at);
    /* mov r11, name */
    rex(c, 1, 0, 0, R11, 0);
    _PyTraceCodegen_Byte(c, (uint8_t)(0xB8 | (R11 & 7)));
    imm64(c, (uint64_t)(uintptr_t)name);
    fs_r11(c, 0, name_at);
}

/* The scope saved at [rsp + save] current again: no register but r11,
 * which no result is in */
void
_PyTraceTarget_ScopeLeave(_PyTraceCodegen *c, int32_t save)
{
    int32_t at = (int32_t)_PyHonesty_ThreadOffset();
    load(c, R11, RSP, NO_INDEX, 1, save, 8, 0);
    fs_r11(c, 0, at + (int32_t)offsetof(_PyHonestyScope, forbid));
    load(c, R11, RSP, NO_INDEX, 1, save + 8, 8, 0);
    fs_r11(c, 0, at + (int32_t)offsetof(_PyHonestyScope, extern_name));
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
        /* cmp r, ncase at the part's width */
        int r = part.at.reg;
        assert(part.width == 4 || part.width == 8);
        rex(c, part.width == 8, 0, 0, r, 0);
        if (ncase == (int8_t)ncase) {
            _PyTraceCodegen_Byte(c, 0x83);
            modrm_rr(c, 7, r);
            _PyTraceCodegen_Byte(c, (uint8_t)ncase);
        }
        else {
            _PyTraceCodegen_Byte(c, 0x81);
            modrm_rr(c, 7, r);
            imm32(c, ncase);
        }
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
        rex(c, 0, src.reg, 0, r, 0);
        _PyTraceCodegen_Byte(c, 0x89);
        modrm_rr(c, src.reg, r);
    }
    else if (width == 4) {
        rex(c, 1, r, 0, src.reg, 0);
        _PyTraceCodegen_Byte(c, 0x63);
        modrm_rr(c, r, src.reg);
    }
    else {
        rex(c, is_signed, r, 0, src.reg, width == 1 && src.reg >= 4);
        _PyTraceCodegen_Byte(c, 0x0F);
        _PyTraceCodegen_Byte(c, (uint8_t)((is_signed ? 0xBE : 0xB6) | (width == 2)));
        modrm_rr(c, r, src.reg);
    }
    if (r == R10) {
        store(c, R10, RSP, NO_INDEX, 1, memory_disp(c, dst), 8);
    }
}

/* r11 = the pointer of frame i of snapshot s: the root's is the trace's
 * frame, saved at [rsp + FRAME_FRAME]; a callee's is its push's result */
static void
load_snap_frame(_PyTraceCodegen *c, const _PyTraceSnap *s, uint32_t i)
{
    if (i == 0) {
        load(c, R11, RSP, NO_INDEX, 1, _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_FRAME), 8, 0);
        return;
    }
    int r = use_gpr(c, c->ir->frames[s->frames + i].frame, R11);
    if (r != R11) {
        mov_rr(c, R11, r);
    }
}

/* trace.Flush: each dirty home of the snapshot stored over its slot in its
 * frame, as an exit stores it, then the innermost frame's instr_ptr set to
 * the snapshot's word (the callers' are their call words, which the enter
 * stored).  A window or frame flush stores only the homes
 * _PyTraceIR_FlushStores() names and leaves instr_ptr. */
static void
lower_flush(_PyTraceCodegen *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    const _PyTraceIR *ir = c->ir;
    const _PyTraceSnap *s = &ir->snaps[ins->snap];
    int window = _PyTraceV_trace_Flush_of(ir, k).window;
    /* The homes by frame: at most _PyTrace_MAX_DEPTH + 1 passes */
    for (uint32_t i = 0; i < s->nframes; i++) {
        int based = 0;
        for (uint32_t h = 0; h < s->nhomes; h++) {
            const _PyTraceHome *home = &ir->homes[s->homes + h];
            if (home->frame != i || !_PyTraceIR_FlushStores(ir, window, s, home)) {
                continue;
            }
            /* A borrowed word that the facts prove uncounted (an inline
             * int a guard of an earlier pass established) is stored as it
             * is: its count is nobody's */
            if (home->restore != _PyTRACE_RESTORE_STORE &&
                !(home->restore == _PyTRACE_RESTORE_DUP && uncounted(c, home->value))) {
                _PyTRACE_FAIL(c, "%%%u: a flush of slot %u, which holds no owned word", k,
                     (unsigned)home->slot);
            }
            if (!based) {
                /* r11 = frame->base */
                load_snap_frame(c, s, i);
                load(c, R11, R11, NO_INDEX, 1, (int32_t)offsetof(_PyInterpreterFrame, base),
                     8, 0);
                based = 1;
            }
            int r = use_gpr(c, home->value, R10);
            store(c, r, R11, NO_INDEX, 1, (int32_t)(sizeof(PyValue) * home->slot), 8);
        }
    }
    /* A window flush is a frame reader's (_PyTRACE_REENTRY_FRAME), which
     * reads its operands through the word's address, and a frame flush's
     * frame retires: instr_ptr is left */
    if (window != _PyTRACE_FLUSH_ALL) {
        return;
    }
    load_snap_frame(c, s, s->nframes - 1);
    load(c, R10, R11, NO_INDEX, 1, (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    lea(c, R10, R10, NO_INDEX, 1, (int32_t)(sizeof(_PyInstr) * s->word));
    store(c, R10, R11, NO_INDEX, 1, (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
}

/* trace.Slot: the next region of the frame's struct slots, zeroed, and
 * its address.  Each slot has its own region: a slot lives until the
 * trace's frame does */
static void
lower_slot(_PyTraceCodegen *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    int64_t size = _PyTraceV_trace_Slot_in(c->ir, ins).size;
    int32_t at = (int32_t)(c->slots_off + c->slot_next);
    c->slot_next += (uint32_t)_Py_SIZE_ROUND_UP(size, 16);
    assert(c->slot_next <= c->slots_size);
    for (int64_t i = 0; i < size; i += 8) {
        /* mov qword [rsp + at + i], 0 */
        rex(c, 1, 0, 0, RSP, 0);
        _PyTraceCodegen_Byte(c, 0xC7);
        mem(c, 0, RSP, NO_INDEX, 1, at + (int32_t)i);
        imm32(c, 0);
    }
    int dst = def_reg(c, k);
    lea(c, dst, RSP, NO_INDEX, 1, at);
    def_done(c, k, dst);
}

/* dst = constant word of a 64-bit immediate op: dst OP= imm */
static void
alu_imm64(_PyTraceCodegen *c, int digit, int dst, uint64_t v)
{
    if ((int64_t)v == (int32_t)(int64_t)v) {
        alu_imm(c, digit, dst, (int32_t)(int64_t)v);
        return;
    }
    static const uint8_t opcode[8] = {0x01, 0x09, 0, 0, 0x21, 0x29, 0x31, 0x39};
    mov_imm(c, R11, (int64_t)v);
    rr(c, opcode[digit], R11, dst);
}

/* A Bool from two branches: dst = 1 unless a jump went to no */
static void
bool_join(_PyTraceCodegen *c, _PyTraceRef k, int no)
{
    int done = _PyTraceCodegen_NewLabel(c);
    _PyTraceLoc l = c->cur[k];
    if (l.where == _PyTRACE_LOC_GPR) {
        mov_imm(c, l.reg, 1);
        jmp(c, done);
        _PyTraceCodegen_Bind(c, no);
        mov_imm(c, l.reg, 0);
        _PyTraceCodegen_Bind(c, done);
        def_done(c, k, l.reg);
        return;
    }
    int32_t disp = _PyTraceCodegen_SpillDisp(c, c->loc[k].spill);
    rex(c, 1, 0, 0, RSP, 0);
    _PyTraceCodegen_Byte(c, 0xC7);
    mem(c, 0, RSP, NO_INDEX, 1, disp);
    imm32(c, 1);
    jmp(c, done);
    _PyTraceCodegen_Bind(c, no);
    rex(c, 1, 0, 0, RSP, 0);
    _PyTraceCodegen_Byte(c, 0xC7);
    mem(c, 0, RSP, NO_INDEX, 1, disp);
    imm32(c, 0);
    _PyTraceCodegen_Bind(c, done);
}

/* Jump to no unless word v is an inline float: v - OFFSET < INT_BASE - OFFSET */
static void
inline_float_test(_PyTraceCodegen *c, _PyTraceRef v, int no)
{
    mov_rr(c, R10, use_gpr(c, v, R10));
    alu_imm64(c, 5, R10, Py_DOUBLE_OFFSET);
    alu_imm64(c, 7, R10, Py_INT_BASE - Py_DOUBLE_OFFSET);
    jcc(c, CC_AE, no);
}

static void
lower_val(_PyTraceCodegen *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    const _PyTraceIR *ir = c->ir;
    int dst;
    switch (ins->op) {
        case _PyTRACE_OP_val_BothInlineInt: {
            /* (a & b) >= Py_INT_BASE: the top 13 bits all set */
            _PyTraceV_val_BothInlineInt v = _PyTraceV_val_BothInlineInt_of(ir, k);
            mov_rr(c, R10, use_gpr(c, v.a, R10));
            rr(c, 0x21, use_gpr(c, v.b, R11), R10);
            shift_imm(c, 5, R10, 64 - Py_INT_SHIFT);
            alu_imm(c, 7, R10, (1 << Py_INT_SHIFT) - 1);
            test_done(c, k, CC_E);
            return;
        }
        case _PyTRACE_OP_val_BothInlineFloat: {
            _PyTraceV_val_BothInlineFloat v = _PyTraceV_val_BothInlineFloat_of(ir, k);
            if (v.a == v.b) {
                /* One word's kind (a float guard): v - OFFSET < INT_BASE -
                 * OFFSET, unsigned, as flags for the guard */
                mov_rr(c, R10, use_gpr(c, v.a, R10));
                alu_imm64(c, 5, R10, Py_DOUBLE_OFFSET);
                alu_imm64(c, 7, R10, Py_INT_BASE - Py_DOUBLE_OFFSET);
                test_done(c, k, CC_B);
                return;
            }
            int no = _PyTraceCodegen_NewLabel(c);
            inline_float_test(c, v.a, no);
            inline_float_test(c, v.b, no);
            bool_join(c, k, no);
            return;
        }
        case _PyTRACE_OP_val_IsObject: {
            /* bits < 2**48 */
            _PyTraceV_val_IsObject v = _PyTraceV_val_IsObject_of(ir, k);
            mov_rr(c, R10, use_gpr(c, v.v, R10));
            shift_imm(c, 5, R10, 48);
            test_done(c, k, CC_E);
            return;
        }
        case _PyTRACE_OP_val_IsTaggedIndex: {
            /* bits - Py_INDEX_BASE < 2**48 */
            _PyTraceV_val_IsTaggedIndex v = _PyTraceV_val_IsTaggedIndex_of(ir, k);
            mov_rr(c, R10, use_gpr(c, v.c, R10));
            alu_imm64(c, 5, R10, Py_INDEX_BASE);
            shift_imm(c, 5, R10, 48);
            test_done(c, k, CC_E);
            return;
        }
        case _PyTRACE_OP_val_IntOutsideInline: {
            /* The int64 differs from its low 51 bits sign-extended */
            _PyTraceV_val_IntOutsideInline v = _PyTraceV_val_IntOutsideInline_of(ir, k);
            mov_rr(c, R10, use_gpr(c, v.v, R10));
            mov_rr(c, R11, R10);
            shift_imm(c, 4, R11, Py_INT_SHIFT);
            shift_imm(c, 7, R11, Py_INT_SHIFT);
            rr(c, 0x39, R11, R10);
            test_done(c, k, CC_NE);
            return;
        }
        case _PyTRACE_OP_val_Present: {
            int r = use_gpr(c, _PyTraceV_val_Present_of(ir, k).m, R10);
            rr(c, 0x85, r, r);
            test_done(c, k, CC_NE);
            return;
        }
        case _PyTRACE_OP_val_OwnerPresent: {
            int r = use_gpr(c, _PyTraceV_val_OwnerPresent_of(ir, k).m, R10);
            rr(c, 0x85, r, r);
            test_done(c, k, CC_NE);
            return;
        }
        case _PyTRACE_OP_val_Same: {
            _PyTraceV_val_Same v = _PyTraceV_val_Same_of(ir, k);
            compare(c, k, v.a, v.b, CC_E);
            return;
        }
        case _PyTRACE_OP_arith_SameBool: {
            _PyTraceV_arith_SameBool v = _PyTraceV_arith_SameBool_of(ir, k);
            compare(c, k, v.a, v.b, CC_E);
            return;
        }
        case _PyTRACE_OP_val_AsObject:
            /* The pointer without the immortal tag */
            dst = def_reg(c, k);
            mov_rr(c, dst, use_gpr(c, _PyTraceV_val_AsObject_of(ir, k).v, R10));
            alu_imm(c, 4, dst, ~(int32_t)Py_TAG_REFCNT);
            break;
        case _PyTRACE_OP_val_IntScaled:
            dst = def_reg(c, k);
            mov_rr(c, dst, use_gpr(c, _PyTraceV_val_IntScaled_of(ir, k).v, R10));
            shift_imm(c, 4, dst, Py_INT_SHIFT);
            break;
        case _PyTRACE_OP_val_FromIntScaled:
            dst = def_reg(c, k);
            mov_rr(c, dst, use_gpr(c, _PyTraceV_val_FromIntScaled_of(ir, k).s, R10));
            shift_imm(c, 5, dst, Py_INT_SHIFT);
            alu_imm64(c, 1, dst, Py_INT_BASE);
            break;
        case _PyTRACE_OP_val_FromInlineInt:
            /* The low 51 bits under the inline int tag */
            dst = def_reg(c, k);
            mov_rr(c, dst, use_gpr(c, _PyTraceV_val_FromInlineInt_of(ir, k).v, R10));
            shift_imm(c, 4, dst, Py_INT_SHIFT);
            shift_imm(c, 5, dst, Py_INT_SHIFT);
            alu_imm64(c, 1, dst, Py_INT_BASE);
            break;
        case _PyTRACE_OP_val_IntIndex:
            dst = def_reg(c, k);
            mov_rr(c, dst, use_gpr(c, _PyTraceV_val_IntIndex_of(ir, k).k, R10));
            shift_imm(c, 4, dst, Py_INT_SHIFT);
            shift_imm(c, 7, dst, Py_INT_SHIFT);
            break;
        case _PyTRACE_OP_val_UntagIndex:
            dst = def_reg(c, k);
            mov_rr(c, dst, use_gpr(c, _PyTraceV_val_UntagIndex_of(ir, k).c, R10));
            shift_imm(c, 4, dst, 16);
            shift_imm(c, 7, dst, 16);
            break;
        case _PyTRACE_OP_val_TagIndex:
            dst = def_reg(c, k);
            mov_rr(c, dst, use_gpr(c, _PyTraceV_val_TagIndex_of(ir, k).i, R10));
            shift_imm(c, 4, dst, 16);
            shift_imm(c, 5, dst, 16);
            alu_imm64(c, 1, dst, Py_INDEX_BASE);
            break;
        case _PyTRACE_OP_val_None:
            dst = def_reg(c, k);
            mov_imm(c, dst, (int64_t)PyValue_None.bits);
            break;
        case _PyTRACE_OP_val_AsDouble: {
            /* An inline float's bits less the offset, or an inline int's
             * value converted: by v's facts where it is lowered, the one
             * case they prove alone (jit.md 4.6) */
            _PyTraceRef v = _PyTraceV_val_AsDouble_of(ir, k).v;
            int x = def_reg(c, k);
            if (_PyTraceFacts_Has(&c->facts, v, _PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_FLOAT),
                                  c->at)) {
                mov_imm(c, R11, -(int64_t)Py_DOUBLE_OFFSET);
                rr(c, 0x01, use_gpr(c, v, R10), R11);
                movq_to_xmm(c, x, R11);
                def_done(c, k, x);
                return;
            }
            if (_PyTraceFacts_Has(&c->facts, v, _PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_INT),
                                  c->at)) {
                mov_rr(c, R10, use_gpr(c, v, R10));
                shift_imm(c, 4, R10, Py_INT_SHIFT);
                shift_imm(c, 7, R10, Py_INT_SHIFT);
                sse_rr(c, 0xF2, 1, 0x2A, x, R10);   // cvtsi2sd x, r10
                def_done(c, k, x);
                return;
            }
            int is_int = _PyTraceCodegen_NewLabel(c), done = _PyTraceCodegen_NewLabel(c);
            mov_rr(c, R10, use_gpr(c, v, R10));
            mov_imm(c, R11, (int64_t)Py_INT_BASE);
            rr(c, 0x39, R11, R10);
            jcc(c, CC_AE, is_int);
            alu_imm64(c, 5, R10, Py_DOUBLE_OFFSET);
            movq_to_xmm(c, x, R10);
            jmp(c, done);
            _PyTraceCodegen_Bind(c, is_int);
            shift_imm(c, 4, R10, Py_INT_SHIFT);
            shift_imm(c, 7, R10, Py_INT_SHIFT);
            sse_rr(c, 0xF2, 1, 0x2A, x, R10);   // cvtsi2sd x, r10
            _PyTraceCodegen_Bind(c, done);
            def_done(c, k, x);
            return;
        }
        case _PyTRACE_OP_val_FloatWord: {
            /* hit: the double's bits plus the offset; NaN exits */
            _PyTraceV_val_FloatWord v = _PyTraceV_val_FloatWord_of(ir, k);
            if (v.ncase != 0) {
                _PyTRACE_FAIL(c, "%%%u: val.FloatWord follows its cold case", k);
            }
            int e = _PyTraceCodegen_NewExit(c, ins->snap);
            if (c->failed) {
                return;
            }
            _PyTraceTarget_StressCheck(c, e);
            int x = use_xmm(c, v.z, XMM_SCRATCH_A);
            sse_rr(c, 0x66, 0, 0x2E, x, x);    // ucomisd x, x
            jcc(c, CC_P, c->exits[e].label);
            if (c->uses[k] == 0) {
                /* Only the NaN check: a home holds the double, and an
                 * exit or a flush boxes it (val.DoubleWord) */
                return;
            }
            dst = def_reg(c, k);
            movq_from_xmm(c, dst, x);
            alu_imm64(c, 0, dst, Py_DOUBLE_OFFSET);
            break;
        }
        case _PyTRACE_OP_val_DoubleWord: {
            /* The double's bits plus the offset: it is not NaN */
            int x = use_xmm(c, _PyTraceV_val_DoubleWord_of(ir, k).z, XMM_SCRATCH_A);
            dst = def_reg(c, k);
            movq_from_xmm(c, dst, x);
            alu_imm64(c, 0, dst, Py_DOUBLE_OFFSET);
            break;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s has no machine lowering", k, _PyTrace_Ops[ins->op].name);
    }
    def_done(c, k, dst);
}

/* x = a OP b on doubles (opcode: addsd 58, mulsd 59, subsd 5C, divsd 5E) */
static void
lower_doubles(_PyTraceCodegen *c, _PyTraceRef k, _PyTraceRef va, _PyTraceRef vb, uint8_t opcode)
{
    /* x = a, then x OP= b, each read from its register, its slot or the
     * constants in place.  x is not b's register: a result takes only
     * operand 0's (reuse). */
    int x = def_reg(c, k);
    _PyTraceLoc b = c->cur[vb];
    if (b.where == _PyTRACE_LOC_FPR && b.reg == x && va != vb) {
        _PyTRACE_FAIL(c, "%%%u: a double's result is in its second operand's register", k);
    }
    if (c->cur[va].where == _PyTRACE_LOC_FPR) {
        movsd_rr(c, x, c->cur[va].reg);
    }
    else {
        use_xmm(c, va, x);
    }
    switch (b.where) {
        case _PyTRACE_LOC_FPR:
            sse_rr(c, 0xF2, 0, opcode, x, b.reg);
            break;
        case _PyTRACE_LOC_CONST:
            sd_const(c, opcode, x, b.spill);
            break;
        default:
            sse_mem(c, 0xF2, opcode, x, RSP, _PyTraceCodegen_SpillDisp(c, b.spill));
            break;
    }
    def_done(c, k, x);
}

/* The exit that a primitive's unfollowed cases take (a fused guard, jit.md
 * 6.4): its label, or -1 after a failure */
static int
case_exit(_PyTraceCodegen *c, _PyTraceRef k, int64_t ncase)
{
    if (ncase != 0) {
        _PyTraceCodegen_Error(c, "%%%u: %s follows a cold case", k,
                      _PyTrace_Ops[c->ir->ins[k].op].name);
        return -1;
    }
    int e = _PyTraceCodegen_NewExit(c, c->ir->ins[k].snap);
    if (c->failed) {
        return -1;
    }
    _PyTraceTarget_StressCheck(c, e);
    return c->exits[e].label;
}

/* dst = a OP b, leaving through the exit on signed overflow (the fits case
 * of arith.AddChecked and arith.SubChecked) */
static void
checked_alu(_PyTraceCodegen *c, _PyTraceRef k, _PyTraceRef a, _PyTraceRef b, int64_t ncase,
            uint8_t opcode, int digit)
{
    int exit = case_exit(c, k, ncase);
    if (exit < 0) {
        return;
    }
    int dst = def_reg(c, k);
    load_into(c, dst, a);
    alu_operand(c, opcode, digit, dst, b);
    jcc(c, CC_O, exit);
    def_done(c, k, dst);
}

/* cmovcc dst, src */
static void
cmov(_PyTraceCodegen *c, int cc, int dst, int src)
{
    WROTE(c, dst);
    rex(c, 1, dst, 0, src, 0);
    _PyTraceCodegen_Byte(c, 0x0F);
    _PyTraceCodegen_Byte(c, (uint8_t)(0x40 | cc));
    modrm_rr(c, dst, src);
}

/* cmp word r, the 64-bit constant w (through r11) */
static void
cmp_word(_PyTraceCodegen *c, int r, uint64_t w)
{
    mov_imm(c, R11, (int64_t)w);
    rr(c, 0x39, R11, r);
}

/* r10 = a and r11 = b, each loaded into its own scratch (shift()) */
static void
scratch_pair(_PyTraceCodegen *c, _PyTraceRef a, _PyTraceRef b)
{
    mov_rr(c, R10, use_gpr(c, a, R10));
    mov_rr(c, R11, use_gpr(c, b, R11));
}

/* The int51s of r10 and r11, unscaled and divided as C does: r10 the
 * truncated quotient, rdx the remainder, r11 the divisor.  idiv writes rax
 * and rdx, which the op clobbers (its row): no value that lives across the
 * op is in them.  int51 division does not trap. */
static void
divide_scratch(_PyTraceCodegen *c)
{
    shift_imm(c, 7, R10, Py_INT_SHIFT);
    shift_imm(c, 7, R11, Py_INT_SHIFT);
    mov_rr(c, RAX, R10);
    WROTE(c, RDX);
    _PyTraceCodegen_Byte(c, 0x48);                  // cqo
    _PyTraceCodegen_Byte(c, 0x99);
    rex(c, 1, 0, 0, R11, 0);        // idiv r11
    _PyTraceCodegen_Byte(c, 0xF7);
    modrm_rr(c, 7, R11);
    mov_rr(c, R10, RAX);
}

/* The rows of lib/arith.rop whose C needs idiv or a variable-count shift,
 * arith.FoldFromEnd and val.CursorIsVacant: the instructions of their C
 * definitions, which test_trace_backend compares them with.  Every
 * unfollowed case leaves through the one exit, taken with nothing pushed. */
static void
lower_scaled(_PyTraceCodegen *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    const _PyTraceIR *ir = c->ir;
    switch (ins->op) {
        case _PyTRACE_OP_arith_FoldFromEnd: {
            _PyTraceV_arith_FoldFromEnd v = _PyTraceV_arith_FoldFromEnd_of(ir, k);
            scratch_pair(c, v.i, v.n);
            rr(c, 0x01, R10, R11);          // add r11, r10
            rr(c, 0x85, R10, R10);          // test r10, r10
            cmov(c, CC_S, R10, R11);
            int dst = def_reg(c, k);
            mov_rr(c, dst, R10);
            def_done(c, k, dst);
            return;
        }
        case _PyTRACE_OP_val_CursorIsVacant: {
            _PyTraceV_val_CursorIsVacant v = _PyTraceV_val_CursorIsVacant_of(ir, k);
            int r = use_gpr(c, v.c, R10);
            rr(c, 0x85, r, r);              // PyValue_NULL_BITS is 0
            test_done(c, k, CC_E);
            return;
        }
        case _PyTRACE_OP_arith_FloorDivChecked: {
            /* The quotient less one when the remainder is nonzero and its
             * sign (the dividend's) differs from the divisor's; a zero
             * divisor and the one quotient outside int51 exit */
            _PyTraceV_arith_FloorDivChecked v = _PyTraceV_arith_FloorDivChecked_of(ir, k);
            int exit = case_exit(c, k, v.ncase);
            if (exit < 0) {
                return;
            }
            scratch_pair(c, v.a, v.b);
            rr(c, 0x85, R11, R11);
            jcc(c, CC_E, exit);
            divide_scratch(c);
            int exact = _PyTraceCodegen_NewLabel(c);
            rr(c, 0x85, RDX, RDX);
            jcc(c, CC_E, exact);
            rr(c, 0x31, R11, RDX);          // xor rdx, r11
            jcc(c, CC_NS, exact);
            alu_imm(c, 5, R10, 1);
            _PyTraceCodegen_Bind(c, exact);
            mov_rr(c, R11, R10);
            shift_imm(c, 4, R11, Py_INT_SHIFT);
            shift_imm(c, 7, R11, Py_INT_SHIFT);
            rr(c, 0x39, R10, R11);          // cmp r11, r10
            jcc(c, CC_NE, exit);
            break;
        }
        case _PyTRACE_OP_arith_ModScaled: {
            /* The remainder plus the divisor when it is nonzero and the
             * signs differ; a zero divisor exits */
            _PyTraceV_arith_ModScaled v = _PyTraceV_arith_ModScaled_of(ir, k);
            int exit = case_exit(c, k, v.ncase);
            if (exit < 0) {
                return;
            }
            scratch_pair(c, v.a, v.b);
            rr(c, 0x85, R11, R11);
            jcc(c, CC_E, exit);
            divide_scratch(c);
            int done = _PyTraceCodegen_NewLabel(c);
            rr(c, 0x85, RDX, RDX);
            jcc(c, CC_E, done);
            mov_rr(c, R10, RDX);
            rr(c, 0x31, R11, R10);          // xor r10, r11
            jcc(c, CC_NS, done);
            rr(c, 0x01, R11, RDX);          // add rdx, r11
            _PyTraceCodegen_Bind(c, done);
            mov_rr(c, R10, RDX);
            break;
        }
        case _PyTRACE_OP_arith_LshiftChecked: {
            /* A negative count, a count of 64 or more of a nonzero operand,
             * and a shift that loses bits exit.  The scaled operand shifts
             * as the unscaled one would. */
            _PyTraceV_arith_LshiftChecked v = _PyTraceV_arith_LshiftChecked_of(ir, k);
            int exit = case_exit(c, k, v.ncase);
            if (exit < 0) {
                return;
            }
            scratch_pair(c, v.a, v.b);
            rr(c, 0x85, R11, R11);
            jcc(c, CC_S, exit);
            shift_imm(c, 7, R11, Py_INT_SHIFT);
            int zero = _PyTraceCodegen_NewLabel(c);
            rr(c, 0x85, R10, R10);
            jcc(c, CC_E, zero);
            alu_imm(c, 7, R11, 63);
            jcc(c, CC_G, exit);
            /* r10 = (a << count) >> count - a, which is 0 when the shift
             * fits; r11 = a << count.  The count is in cl, which the op
             * clobbers (its row). */
            mov_rr(c, RCX, R11);
            mov_rr(c, R11, R10);
            shift_cl(c, 4, R10);
            shift_cl(c, 7, R10);
            rr(c, 0x29, R11, R10);          // sub r10, r11
            shift_cl(c, 4, R11);
            rr(c, 0x85, R10, R10);
            jcc(c, CC_NE, exit);
            mov_rr(c, R10, R11);
            _PyTraceCodegen_Bind(c, zero);
            int dst = def_reg(c, k);
            mov_rr(c, dst, R10);
            def_done(c, k, dst);
            return;
        }
        case _PyTRACE_OP_arith_RshiftScaled: {
            /* The arithmetic shift by min(count, 63), floored to a scaled
             * int; a negative count exits */
            _PyTraceV_arith_RshiftScaled v = _PyTraceV_arith_RshiftScaled_of(ir, k);
            int exit = case_exit(c, k, v.ncase);
            if (exit < 0) {
                return;
            }
            scratch_pair(c, v.a, v.b);
            rr(c, 0x85, R11, R11);
            jcc(c, CC_S, exit);
            shift_imm(c, 7, R11, Py_INT_SHIFT);
            int counted = _PyTraceCodegen_NewLabel(c);
            alu_imm(c, 7, R11, 63);
            jcc(c, CC_LE, counted);
            mov_imm(c, R11, 63);
            _PyTraceCodegen_Bind(c, counted);
            mov_rr(c, RCX, R11);
            shift_cl(c, 7, R10);
            alu_imm(c, 4, R10, -((int32_t)1 << Py_INT_SHIFT));
            int dst = def_reg(c, k);
            mov_rr(c, dst, R10);
            def_done(c, k, dst);
            return;
        }
        default:
            Py_UNREACHABLE();
    }
    /* FloorDivChecked and ModScaled: r10 is the unscaled result */
    int dst = def_reg(c, k);
    mov_rr(c, dst, R10);
    shift_imm(c, 4, dst, Py_INT_SHIFT);
    def_done(c, k, dst);
}

/* The numeric primitives of lib/arith.rop and the truth tests of truth.rop
 * on words and Bools */
static void
lower_numeric(_PyTraceCodegen *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    const _PyTraceIR *ir = c->ir;
    switch (ins->op) {
        case _PyTRACE_OP_arith_MulChecked: {
            /* The scaled a times the unscaled b, in r11 */
            _PyTraceV_arith_MulChecked v = _PyTraceV_arith_MulChecked_of(ir, k);
            int exit = case_exit(c, k, v.ncase);
            if (exit < 0) {
                return;
            }
            mov_rr(c, R11, use_gpr(c, v.b, R11));
            shift_imm(c, 7, R11, Py_INT_SHIFT);
            int ra = use_gpr(c, v.a, R10);
            imul_rr(c, R11, ra);
            jcc(c, CC_O, exit);
            int dst = def_reg(c, k);
            mov_rr(c, dst, R11);
            def_done(c, k, dst);
            return;
        }
        case _PyTRACE_OP_arith_NegChecked: {
            _PyTraceV_arith_NegChecked v = _PyTraceV_arith_NegChecked_of(ir, k);
            int exit = case_exit(c, k, v.ncase);
            if (exit < 0) {
                return;
            }
            int dst = def_reg(c, k);
            mov_rr(c, dst, use_gpr(c, v.a, R10));
            WROTE(c, dst);
            rex(c, 1, 0, 0, dst, 0);        // neg dst
            _PyTraceCodegen_Byte(c, 0xF7);
            modrm_rr(c, 3, dst);
            jcc(c, CC_O, exit);
            def_done(c, k, dst);
            return;
        }
        case _PyTRACE_OP_arith_IntToDouble: {
            _PyTraceV_arith_IntToDouble v = _PyTraceV_arith_IntToDouble_of(ir, k);
            mov_rr(c, R10, use_gpr(c, v.a, R10));
            shift_imm(c, 7, R10, Py_INT_SHIFT);
            int x = def_reg(c, k);
            sse_rr(c, 0xF2, 1, 0x2A, x, R10);   // cvtsi2sd x, r10
            def_done(c, k, x);
            return;
        }
        case _PyTRACE_OP_arith_DivDoubles: {
            /* A divisor of +-0.0 (its bits but the sign zero) exits */
            _PyTraceV_arith_DivDoubles v = _PyTraceV_arith_DivDoubles_of(ir, k);
            int exit = case_exit(c, k, v.ncase);
            if (exit < 0) {
                return;
            }
            movq_from_xmm(c, R10, use_xmm(c, v.b, XMM_SCRATCH_B));
            shift_imm(c, 4, R10, 1);
            jcc(c, CC_E, exit);
            lower_doubles(c, k, v.a, v.b, 0x5E);
            return;
        }
        case _PyTRACE_OP_arith_SqrtDouble: {
            /* A number below zero exits; a NaN is not below it and keeps its sign
             * and payload through sqrtsd */
            _PyTraceV_arith_SqrtDouble v = _PyTraceV_arith_SqrtDouble_of(ir, k);
            int exit = case_exit(c, k, v.ncase);
            if (exit < 0) {
                return;
            }
            int a = use_xmm(c, v.a, XMM_SCRATCH_A);
            sse_rr(c, 0x66, 0, 0x57, XMM_SCRATCH_B, XMM_SCRATCH_B);   // xorpd zero, zero
            sse_rr(c, 0x66, 0, 0x2E, XMM_SCRATCH_B, a);               // ucomisd zero, a
            jcc(c, CC_A, exit);
            int x = def_reg(c, k);
            sse_rr(c, 0xF2, 0, 0x51, x, a);                           // sqrtsd x, a
            def_done(c, k, x);
            return;
        }
        case _PyTRACE_OP_arith_AbsDouble: {
            /* The sign bit cleared: shifted out and back */
            _PyTraceV_arith_AbsDouble v = _PyTraceV_arith_AbsDouble_of(ir, k);
            movq_from_xmm(c, R10, use_xmm(c, v.a, XMM_SCRATCH_A));
            shift_imm(c, 4, R10, 1);
            shift_imm(c, 5, R10, 1);
            int x = def_reg(c, k);
            movq_to_xmm(c, x, R10);
            def_done(c, k, x);
            return;
        }
        case _PyTRACE_OP_arith_NegDouble: {
            /* The sign bit flipped: -0.0 for 0.0 */
            _PyTraceV_arith_NegDouble v = _PyTraceV_arith_NegDouble_of(ir, k);
            movq_from_xmm(c, R10, use_xmm(c, v.a, XMM_SCRATCH_A));
            mov_imm(c, R11, INT64_MIN);
            rr(c, 0x31, R11, R10);
            int x = def_reg(c, k);
            movq_to_xmm(c, x, R10);
            def_done(c, k, x);
            return;
        }
        case _PyTRACE_OP_arith_EqDoubles: {
            /* Equal and ordered: ZF set, PF clear */
            _PyTraceV_arith_EqDoubles v = _PyTraceV_arith_EqDoubles_of(ir, k);
            int a = use_xmm(c, v.a, XMM_SCRATCH_A);
            int b = use_xmm(c, v.b, XMM_SCRATCH_B);
            int no = _PyTraceCodegen_NewLabel(c);
            sse_rr(c, 0x66, 0, 0x2E, a, b);    // ucomisd a, b
            jcc(c, CC_P, no);
            jcc(c, CC_NE, no);
            bool_join(c, k, no);
            return;
        }
        case _PyTRACE_OP_arith_LtDoubles: {
            /* a < b as b above a: false when unordered (CF set) */
            _PyTraceV_arith_LtDoubles v = _PyTraceV_arith_LtDoubles_of(ir, k);
            int a = use_xmm(c, v.a, XMM_SCRATCH_A);
            int b = use_xmm(c, v.b, XMM_SCRATCH_B);
            sse_rr(c, 0x66, 0, 0x2E, b, a);    // ucomisd b, a
            test_done(c, k, CC_A);
            return;
        }
        case _PyTRACE_OP_arith_LeDoubles: {
            _PyTraceV_arith_LeDoubles v = _PyTraceV_arith_LeDoubles_of(ir, k);
            int a = use_xmm(c, v.a, XMM_SCRATCH_A);
            int b = use_xmm(c, v.b, XMM_SCRATCH_B);
            sse_rr(c, 0x66, 0, 0x2E, b, a);
            test_done(c, k, CC_AE);
            return;
        }
        case _PyTRACE_OP_arith_DoubleNonzero: {
            /* Any bit but the sign: NaN is true */
            _PyTraceV_arith_DoubleNonzero v = _PyTraceV_arith_DoubleNonzero_of(ir, k);
            movq_from_xmm(c, R10, use_xmm(c, v.a, XMM_SCRATCH_A));
            shift_imm(c, 4, R10, 1);
            test_done(c, k, CC_NE);
            return;
        }
        case _PyTRACE_OP_val_FloatOperands: {
            /* Two inline numbers (bits >= Py_DOUBLE_OFFSET) that are not two
             * inline ints ((a & b) >= Py_INT_BASE) */
            _PyTraceV_val_FloatOperands v = _PyTraceV_val_FloatOperands_of(ir, k);
            int no = _PyTraceCodegen_NewLabel(c);
            int ra = use_gpr(c, v.a, R10);
            cmp_word(c, ra, Py_DOUBLE_OFFSET);
            jcc(c, CC_B, no);
            int rb = use_gpr(c, v.b, R10);
            cmp_word(c, rb, Py_DOUBLE_OFFSET);
            jcc(c, CC_B, no);
            mov_rr(c, R10, use_gpr(c, v.a, R10));
            rr(c, 0x21, use_gpr(c, v.b, R11), R10);
            cmp_word(c, R10, Py_INT_BASE);
            jcc(c, CC_AE, no);
            bool_join(c, k, no);
            return;
        }
        case _PyTRACE_OP_val_ExactBool: {
            _PyTraceV_val_ExactBool v = _PyTraceV_val_ExactBool_of(ir, k);
            int yes = _PyTraceCodegen_NewLabel(c), no = _PyTraceCodegen_NewLabel(c);
            int r = use_gpr(c, v.v, R10);
            cmp_word(c, r, PyValue_True.bits);
            jcc(c, CC_E, yes);
            cmp_word(c, r, PyValue_False.bits);
            jcc(c, CC_NE, no);
            _PyTraceCodegen_Bind(c, yes);
            bool_join(c, k, no);
            return;
        }
        case _PyTRACE_OP_val_BoolIsTrue: {
            _PyTraceV_val_BoolIsTrue v = _PyTraceV_val_BoolIsTrue_of(ir, k);
            cmp_word(c, use_gpr(c, v.v, R10), PyValue_True.bits);
            test_done(c, k, CC_E);
            return;
        }
        case _PyTRACE_OP_val_ExactNone: {
            _PyTraceV_val_ExactNone v = _PyTraceV_val_ExactNone_of(ir, k);
            cmp_word(c, use_gpr(c, v.v, R10), PyValue_None.bits);
            test_done(c, k, CC_E);
            return;
        }
        case _PyTRACE_OP_val_NotNone: {
            _PyTraceV_val_NotNone v = _PyTraceV_val_NotNone_of(ir, k);
            cmp_word(c, use_gpr(c, v.v, R10), PyValue_None.bits);
            test_done(c, k, CC_NE);
            return;
        }
        case _PyTRACE_OP_val_TruthObject: {
            /* True when t differs from invert, else False: the flags first,
             * then the two words, which do not change them */
            _PyTraceV_val_TruthObject v = _PyTraceV_val_TruthObject_of(ir, k);
            int rt = use_gpr(c, v.t, R10);
            int cc = CC_NE;
            int32_t invert;
            if (const_imm32(c, v.invert, &invert)) {
                rr(c, 0x85, rt, rt);
                cc = invert ? CC_E : CC_NE;
            }
            else {
                mov_rr(c, R10, rt);
                rr(c, 0x31, use_gpr(c, v.invert, R11), R10);
            }
            int dst = def_reg(c, k);
            mov_imm(c, dst, (int64_t)PyValue_False.bits);
            mov_imm(c, R11, (int64_t)PyValue_True.bits);
            cmov(c, cc, dst, R11);
            def_done(c, k, dst);
            return;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s has no machine lowering", k, _PyTrace_Ops[ins->op].name);
    }
}

/* ---- Constraints (externs-and-call-backend.md 4.1) --------------------- */

/* Each MACHINE op's row, which its lowering above keeps to:
 * - REG: each operand is read from a register (a split value's use is in a
 *   hold); ANY: the lowering copies each operand into a scratch register
 *   first, so a slot is read as cheaply (no hold);
 * - REUSE: the result is written after the operands are read and the op
 *   has no exit, so the result may take operand 0's register;
 * - the fixed registers it writes beyond its result and the scratch
 *   registers: idiv's rax and rdx, a variable shift's rcx. */
#define ROW(...) {.declared = 1, __VA_ARGS__}
#define REG .in = _PyTRACE_IN_REG
#define ANY .in = _PyTRACE_IN_ANY
#define REUSE .reuse = 1
#define GPRS(m) .clobbers = {[_PyTRACE_GPR] = (m)}
#ifdef Py_REF_DEBUG
/* own.Dup and own.Close call _PyTrace_RefDup and _PyTrace_RefClose */
#  define REF_CALL .flags = _PyTRACE_CON_CALL
#else
#  define REF_CALL .flags = 0
#endif

const _PyTraceConstraint _PyTraceTarget_Constraints[_PyTRACE_OP_COUNT] = {
    /* The trace's own ops */
    [_PyTRACE_OP_trace_Const] = ROW(0),
    [_PyTRACE_OP_trace_Thread] = ROW(0),
    [_PyTRACE_OP_trace_Frame] = ROW(0),
    [_PyTRACE_OP_trace_Slot] = ROW(0),
    [_PyTRACE_OP_trace_Arg] = ROW(0),
    [_PyTRACE_OP_trace_Result] = ROW(ANY),
    [_PyTRACE_OP_trace_Return] = ROW(.flags = _PyTRACE_CON_LEAVES),
    [_PyTRACE_OP_trace_Loop] = ROW(.flags = _PyTRACE_CON_PHIS),
    [_PyTRACE_OP_trace_Phi] = ROW(0),
    [_PyTRACE_OP_trace_Guard] = ROW(REG),
    [_PyTRACE_OP_trace_PollGuard] = ROW(0),
    [_PyTRACE_OP_trace_Exit] = ROW(0),
    [_PyTRACE_OP_trace_Link] = ROW(0),
    [_PyTRACE_OP_trace_Flush] = ROW(0),
    [_PyTRACE_OP_trace_CStackOk] = ROW(0),
    /* Memory and counts */
    [_PyTRACE_OP_obj_LoadField] = ROW(REG, REUSE),
    [_PyTRACE_OP_obj_StoreField] = ROW(REG),
    [_PyTRACE_OP_list_PlaceItem] = ROW(REG),
    [_PyTRACE_OP_obj_InitField] = ROW(REG),
    [_PyTRACE_OP_obj_AddressAt] = ROW(REG, REUSE),
    [_PyTRACE_OP_own_Dup] = ROW(REG, REF_CALL),
    [_PyTRACE_OP_own_Close] = ROW(REG, REF_CALL),
    /* Integer arithmetic */
    [_PyTRACE_OP_arith_Add] = ROW(REG, REUSE),
    [_PyTRACE_OP_arith_Sub] = ROW(REG, REUSE),
    [_PyTRACE_OP_arith_Mul] = ROW(REG, REUSE),
    [_PyTRACE_OP_arith_And] = ROW(REG, REUSE),
    [_PyTRACE_OP_arith_Or] = ROW(REG, REUSE),
    [_PyTRACE_OP_arith_Xor] = ROW(REG, REUSE),
    [_PyTRACE_OP_arith_Shl] = ROW(ANY, REUSE, GPRS(BIT(RCX))),
    [_PyTRACE_OP_arith_Shr] = ROW(ANY, REUSE, GPRS(BIT(RCX))),
    [_PyTRACE_OP_arith_Eq] = ROW(REG),
    [_PyTRACE_OP_arith_Ne] = ROW(REG),
    [_PyTRACE_OP_arith_Lt] = ROW(REG),
    [_PyTRACE_OP_arith_Le] = ROW(REG),
    [_PyTRACE_OP_arith_LtU] = ROW(REG),
    [_PyTRACE_OP_arith_SameBool] = ROW(REG),
    [_PyTRACE_OP_arith_AddChecked] = ROW(REG),
    [_PyTRACE_OP_arith_SubChecked] = ROW(REG),
    [_PyTRACE_OP_arith_MulChecked] = ROW(REG),
    [_PyTRACE_OP_arith_NegChecked] = ROW(REG),
    [_PyTRACE_OP_arith_FoldFromEnd] = ROW(ANY, REUSE),
    [_PyTRACE_OP_arith_FloorDivChecked] = ROW(ANY, GPRS(BIT(RAX) | BIT(RDX))),
    [_PyTRACE_OP_arith_ModScaled] = ROW(ANY, GPRS(BIT(RAX) | BIT(RDX))),
    [_PyTRACE_OP_arith_LshiftChecked] = ROW(ANY, GPRS(BIT(RCX))),
    [_PyTRACE_OP_arith_RshiftScaled] = ROW(ANY, GPRS(BIT(RCX))),
    /* Doubles */
    [_PyTRACE_OP_arith_IntToDouble] = ROW(ANY),
    [_PyTRACE_OP_arith_AddDoubles] = ROW(ANY, REUSE),
    [_PyTRACE_OP_arith_SubDoubles] = ROW(ANY, REUSE),
    [_PyTRACE_OP_arith_MulDoubles] = ROW(ANY, REUSE),
    [_PyTRACE_OP_arith_DivDoubles] = ROW(REG),
    [_PyTRACE_OP_arith_SqrtDouble] = ROW(ANY),
    [_PyTRACE_OP_arith_NegDouble] = ROW(REG, REUSE),
    [_PyTRACE_OP_arith_AbsDouble] = ROW(REG, REUSE),
    [_PyTRACE_OP_arith_EqDoubles] = ROW(REG),
    [_PyTRACE_OP_arith_LtDoubles] = ROW(REG),
    [_PyTRACE_OP_arith_LeDoubles] = ROW(REG),
    [_PyTRACE_OP_arith_DoubleNonzero] = ROW(REG),
    /* Words */
    [_PyTRACE_OP_val_BothInlineInt] = ROW(REG),
    [_PyTRACE_OP_val_BothInlineFloat] = ROW(ANY),
    [_PyTRACE_OP_val_FloatOperands] = ROW(REG),
    [_PyTRACE_OP_val_IsTaggedIndex] = ROW(ANY),
    [_PyTRACE_OP_val_IsObject] = ROW(ANY),
    [_PyTRACE_OP_val_Present] = ROW(REG),
    [_PyTRACE_OP_val_OwnerPresent] = ROW(REG),
    [_PyTRACE_OP_val_Same] = ROW(REG),
    [_PyTRACE_OP_val_CursorIsVacant] = ROW(REG),
    [_PyTRACE_OP_val_IntScaled] = ROW(REG, REUSE),
    [_PyTRACE_OP_val_FromIntScaled] = ROW(REG, REUSE),
    [_PyTRACE_OP_val_IntIndex] = ROW(REG, REUSE),
    [_PyTRACE_OP_val_FromInlineInt] = ROW(REG, REUSE),
    [_PyTRACE_OP_val_IntOutsideInline] = ROW(ANY),
    [_PyTRACE_OP_val_UntagIndex] = ROW(REG, REUSE),
    [_PyTRACE_OP_val_TagIndex] = ROW(REG, REUSE),
    [_PyTRACE_OP_val_AsObject] = ROW(REG, REUSE),
    [_PyTRACE_OP_val_AsDouble] = ROW(REG),
    [_PyTRACE_OP_val_FloatWord] = ROW(REG),
    [_PyTRACE_OP_val_DoubleWord] = ROW(REG),
    [_PyTRACE_OP_val_TruthObject] = ROW(REG),
    [_PyTRACE_OP_val_None] = ROW(0),
    [_PyTRACE_OP_val_ExactBool] = ROW(REG),
    [_PyTRACE_OP_val_BoolIsTrue] = ROW(REG),
    [_PyTRACE_OP_val_ExactNone] = ROW(REG),
    [_PyTRACE_OP_val_NotNone] = ROW(REG),
};

#undef ROW
#undef REG
#undef ANY
#undef REUSE
#undef GPRS
#undef REF_CALL

static void epilogue(_PyTraceCodegen *c);

/* inc dword [rip + iterations] */
void
_PyTraceTarget_CountPass(_PyTraceCodegen *c)
{
    if (c->trace->iterations != NULL) {
        _PyTraceCodegen_Byte(c, 0xFF);
        _PyTraceCodegen_Byte(c, 0x05);
        rel32_to(c, -1, (uintptr_t)c->trace->iterations);
    }
}

void
_PyTraceTarget_Lower(_PyTraceCodegen *c, _PyTraceRef k)
{
    const _PyTraceIR *ir = c->ir;
    const _PyTraceIns *ins = &ir->ins[k];
    switch (ins->op) {
        case _PyTRACE_OP_trace_Const:
            /* No code: a use loads or encodes it (_PyTRACE_LOC_CONST) */
            return;
        case _PyTRACE_OP_trace_Slot:
            lower_slot(c, k, ins);
            return;
        case _PyTRACE_OP_trace_Thread:
        case _PyTRACE_OP_trace_Frame: {
            int dst = def_reg(c, k);
            load(c, dst, RSP, NO_INDEX, 1,
                 _PyTraceCodegen_FrameDisp(c, ins->op == _PyTRACE_OP_trace_Thread
                                              ? _PyTRACE_FRAME_TSTATE : _PyTRACE_FRAME_FRAME),
                 8, 0);
            def_done(c, k, dst);
            return;
        }
        case _PyTRACE_OP_trace_Arg:
            load(c, R11, RSP, NO_INDEX, 1, _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8, 0);
            if (ins->rep == _PyTRACE_REP_F64) {
                int x = def_reg(c, k);
                MOVSD_LOAD(c, x, R11, (int32_t)(8 * _PyTraceV_trace_Arg_of(ir, k).index));
                def_done(c, k, x);
            }
            else {
                int dst = def_reg(c, k);
                load(c, dst, R11, NO_INDEX, 1,
                     (int32_t)(8 * _PyTraceV_trace_Arg_of(ir, k).index), 8, 0);
                def_done(c, k, dst);
            }
            return;
        case _PyTRACE_OP_trace_Result: {
            _PyTraceV_trace_Result v = _PyTraceV_trace_Result_of(ir, k);
            load(c, R11, RSP, NO_INDEX, 1, _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_FRAME), 8, 0);
            if (ir->ins[v.value].rep == _PyTRACE_REP_F64) {
                MOVSD_STORE(c, use_xmm(c, v.value, XMM_SCRATCH_A), R11, (int32_t)(8 * v.index));
            }
            else {
                store(c, use_gpr(c, v.value, R10), R11, NO_INDEX, 1,
                      (int32_t)(8 * v.index), 8);
            }
            return;
        }
        case _PyTRACE_OP_trace_Return:
            _PyTraceCodegen_Byte(c, 0x31);
            modrm_rr(c, RAX, RAX);              // xor eax, eax
            epilogue(c);
            _PyTraceCodegen_Byte(c, 0xC3);
            return;
        case _PyTRACE_OP_trace_Loop:
            _PyTraceCodegen_MovesToPhis(c, 0);
            _PyTraceCodegen_Bind(c, c->loop_label);
            _PyTraceTarget_CountPass(c);
            return;
        case _PyTRACE_OP_trace_Phi:
            return;
        case _PyTRACE_OP_frame_MarkDeparture:
            /* IR_MARK_DEPARTURE() marks a baseline stencil's departure; a
             * trace leaves only by its exits, so it is nothing here */
            return;
        case _PyTRACE_OP_trace_Guard: {
            int e = _PyTraceCodegen_NewExit(c, ins->snap);
            if (c->failed) {
                return;
            }
            _PyTraceRef cond = _PyTraceV_trace_Guard_of(ir, k).cond;
            if (c->fused_value == cond) {
                c->fused_value = _PyTRACE_NO_REF;
                jcc(c, negate(c->fused_cc), c->exits[e].label);
                return;
            }
            _PyTraceTarget_StressCheck(c, e);
            int r = use_gpr(c, cond, R10);
            rr(c, 0x85, r, r);
            jcc(c, CC_E, c->exits[e].label);
            return;
        }
        case _PyTRACE_OP_trace_PollGuard: {
            int e = _PyTraceCodegen_NewExit(c, ins->snap);
            if (c->failed) {
                return;
            }
            _PyTraceTarget_StressCheck(c, e);
            load(c, R11, RSP, NO_INDEX, 1, _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8, 0);
            /* test qword [r11 + eval_breaker], events mask */
            rex(c, 1, 0, 0, R11, 0);
            _PyTraceCodegen_Byte(c, 0xF7);
            mem(c, 0, R11, NO_INDEX, 1, (int32_t)offsetof(PyThreadState, eval_breaker));
            imm32(c, (int32_t)_PY_EVAL_EVENTS_MASK);
            jcc(c, CC_NE, c->exits[e].label);
            return;
        }
        case _PyTRACE_OP_trace_Exit:
        case _PyTRACE_OP_trace_Link: {
            /* A link leaves as an exit does; the manager sets the exit's
             * link to its tree's root (jit.md 6.11) */
            int e = _PyTraceCodegen_NewExit(c, ins->snap);
            if (!c->failed) {
                c->exits[e].end = ins->op == _PyTRACE_OP_trace_Link;
                jmp(c, c->exits[e].label);
            }
            return;
        }
        case _PyTRACE_OP_trace_Flush:
            lower_flush(c, k, ins);
            return;
        case _PyTRACE_OP_trace_CStackOk: {
            /* rsp - RESIDUAL_STACK > the thread's soft limit: a residual
               call's activation has room (_Py_ReachedRecursionLimit) */
            load(c, R11, RSP, NO_INDEX, 1, _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8, 0);
            lea(c, R10, RSP, NO_INDEX, 1, -RESIDUAL_STACK);
            rex(c, 1, R10, 0, R11, 0);
            _PyTraceCodegen_Byte(c, 0x3B);      // cmp r10, [r11 + c_stack_soft_limit]
            mem(c, R10, R11, NO_INDEX, 1,
                (int32_t)offsetof(_PyThreadStateImpl, c_stack_soft_limit));
            test_done(c, k, CC_A);
            return;
        }
        case _PyTRACE_OP_obj_LoadField:
            lower_load_field(c, k, ins);
            return;
        case _PyTRACE_OP_obj_StoreField:
        case _PyTRACE_OP_obj_InitField:
            lower_store_field(c, k, ins);
            return;
        case _PyTRACE_OP_list_PlaceItem: {
            /* The item into the element at i of the list's array, past the
             * size: it holds no count to release */
            _PyTraceV_list_PlaceItem v = _PyTraceV_list_PlaceItem_of(ir, k);
            if (ir->ins[v.item].rep != _PyTRACE_REP_WORD) {
                _PyTRACE_FAIL(c, "%%%u: list.PlaceItem of an unboxed item", k);
            }
            int32_t imm;
            int list = use_gpr(c, v.l, R10);
            load(c, R10, list, NO_INDEX, 1, (int32_t)offsetof(PyListObject, ob_item), 8, 0);
            if (const_imm32(c, v.i, &imm)) {
                store(c, use_gpr(c, v.item, R11), R10, NO_INDEX, 1, imm * 8, 8);
            }
            else if (c->cur[v.i].where == _PyTRACE_LOC_GPR) {
                store(c, use_gpr(c, v.item, R11), R10, c->cur[v.i].reg, 8, 0, 8);
            }
            else {
                _PyTRACE_FAIL(c, "%%%u: list.PlaceItem at an index outside a register", k);
            }
            return;
        }
        case _PyTRACE_OP_obj_AddressAt: {
            _PyTraceV_obj_AddressAt v = _PyTraceV_obj_AddressAt_of(ir, k);
            int32_t imm;
            int base = use_gpr(c, v.obj, R10);
            int dst = def_reg(c, k);
            if (const_imm32(c, v.offset, &imm)) {
                lea(c, dst, base, NO_INDEX, 1, imm);
            }
            else {
                lea(c, dst, base, use_gpr(c, v.offset, R11), 1, 0);
            }
            def_done(c, k, dst);
            return;
        }
        case _PyTRACE_OP_own_Dup:
            lower_dup(c, k, _PyTraceV_own_Dup_of(ir, k).value);
            return;
        case _PyTRACE_OP_own_Close:
            lower_close(c, ins, _PyTraceV_own_Close_of(ir, k).value);
            return;
        case _PyTRACE_OP_arith_Add: {
            _PyTraceV_arith_Add v = _PyTraceV_arith_Add_of(ir, k);
            alu(c, k, v.a, v.b, 0x01, 0);
            return;
        }
        case _PyTRACE_OP_arith_Sub: {
            _PyTraceV_arith_Sub v = _PyTraceV_arith_Sub_of(ir, k);
            alu(c, k, v.a, v.b, 0x29, 5);
            return;
        }
        case _PyTRACE_OP_arith_And: {
            _PyTraceV_arith_And v = _PyTraceV_arith_And_of(ir, k);
            alu(c, k, v.a, v.b, 0x21, 4);
            return;
        }
        case _PyTRACE_OP_arith_Or: {
            _PyTraceV_arith_Or v = _PyTraceV_arith_Or_of(ir, k);
            alu(c, k, v.a, v.b, 0x09, 1);
            return;
        }
        case _PyTRACE_OP_arith_Mul: {
            _PyTraceV_arith_Mul v = _PyTraceV_arith_Mul_of(ir, k);
            alu(c, k, v.a, v.b, 0xAF, -1);
            return;
        }
        case _PyTRACE_OP_arith_Shl: {
            _PyTraceV_arith_Shl v = _PyTraceV_arith_Shl_of(ir, k);
            shift(c, k, v.a, v.b, 4);
            return;
        }
        case _PyTRACE_OP_arith_Xor: {
            _PyTraceV_arith_Xor v = _PyTraceV_arith_Xor_of(ir, k);
            alu(c, k, v.a, v.b, 0x31, 6);
            return;
        }
        case _PyTRACE_OP_arith_Shr: {
            /* Arithmetic: the checker admits Shr only on a signed type */
            _PyTraceV_arith_Shr v = _PyTraceV_arith_Shr_of(ir, k);
            shift(c, k, v.a, v.b, 7);
            return;
        }
        case _PyTRACE_OP_arith_Eq: {
            _PyTraceV_arith_Eq v = _PyTraceV_arith_Eq_of(ir, k);
            compare(c, k, v.a, v.b, CC_E);
            return;
        }
        case _PyTRACE_OP_arith_Ne: {
            _PyTraceV_arith_Ne v = _PyTraceV_arith_Ne_of(ir, k);
            compare(c, k, v.a, v.b, CC_NE);
            return;
        }
        case _PyTRACE_OP_arith_Lt: {
            _PyTraceV_arith_Lt v = _PyTraceV_arith_Lt_of(ir, k);
            compare(c, k, v.a, v.b, CC_L);
            return;
        }
        case _PyTRACE_OP_arith_Le: {
            _PyTraceV_arith_Le v = _PyTraceV_arith_Le_of(ir, k);
            compare(c, k, v.a, v.b, CC_LE);
            return;
        }
        case _PyTRACE_OP_arith_LtU: {
            _PyTraceV_arith_LtU v = _PyTraceV_arith_LtU_of(ir, k);
            compare(c, k, v.a, v.b, CC_B);
            return;
        }
        case _PyTRACE_OP_arith_AddChecked: {
            _PyTraceV_arith_AddChecked v = _PyTraceV_arith_AddChecked_of(ir, k);
            checked_alu(c, k, v.a, v.b, v.ncase, 0x01, 0);
            return;
        }
        case _PyTRACE_OP_arith_SubChecked: {
            _PyTraceV_arith_SubChecked v = _PyTraceV_arith_SubChecked_of(ir, k);
            checked_alu(c, k, v.a, v.b, v.ncase, 0x29, 5);
            return;
        }
        case _PyTRACE_OP_arith_AddDoubles: {
            _PyTraceV_arith_AddDoubles v = _PyTraceV_arith_AddDoubles_of(ir, k);
            lower_doubles(c, k, v.a, v.b, 0x58);
            return;
        }
        case _PyTRACE_OP_arith_SubDoubles: {
            _PyTraceV_arith_SubDoubles v = _PyTraceV_arith_SubDoubles_of(ir, k);
            lower_doubles(c, k, v.a, v.b, 0x5C);
            return;
        }
        case _PyTRACE_OP_arith_MulDoubles: {
            _PyTraceV_arith_MulDoubles v = _PyTraceV_arith_MulDoubles_of(ir, k);
            lower_doubles(c, k, v.a, v.b, 0x59);
            return;
        }
        case _PyTRACE_OP_arith_MulChecked:
        case _PyTRACE_OP_arith_NegChecked:
        case _PyTRACE_OP_arith_IntToDouble:
        case _PyTRACE_OP_arith_DivDoubles:
        case _PyTRACE_OP_arith_SqrtDouble:
        case _PyTRACE_OP_arith_AbsDouble:
        case _PyTRACE_OP_arith_NegDouble:
        case _PyTRACE_OP_arith_EqDoubles:
        case _PyTRACE_OP_arith_LtDoubles:
        case _PyTRACE_OP_arith_LeDoubles:
        case _PyTRACE_OP_arith_DoubleNonzero:
        case _PyTRACE_OP_val_FloatOperands:
        case _PyTRACE_OP_val_ExactBool:
        case _PyTRACE_OP_val_BoolIsTrue:
        case _PyTRACE_OP_val_ExactNone:
        case _PyTRACE_OP_val_NotNone:
        case _PyTRACE_OP_val_TruthObject:
            lower_numeric(c, k, ins);
            return;
        case _PyTRACE_OP_arith_FoldFromEnd:
        case _PyTRACE_OP_val_CursorIsVacant:
        case _PyTRACE_OP_arith_FloorDivChecked:
        case _PyTRACE_OP_arith_ModScaled:
        case _PyTRACE_OP_arith_LshiftChecked:
        case _PyTRACE_OP_arith_RshiftScaled:
            lower_scaled(c, k, ins);
            return;
        default:
            lower_val(c, k, ins);
            return;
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

void
_PyTraceTarget_Prologue(_PyTraceCodegen *c)
{
    static const uint8_t ENDBR64[4] = {0xF3, 0x0F, 0x1E, 0xFA};
    bytes(c, ENDBR64, sizeof(ENDBR64));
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
    /* sub rsp, frame_size */
    rex(c, 1, 0, 0, RSP, 0);
    _PyTraceCodegen_Byte(c, 0x81);
    modrm_rr(c, 5, RSP);
    imm32(c, (int32_t)c->frame_size);
    cfi(c, _PyTRACE_CFI_OFFSET_CFA, 0,
        (uint32_t)(_PyTRACE_TARGET_ENTRY_BYTES + 8 * c->npushes + c->frame_size));
    /* The entry's first two arguments: tstate and frame, or in and out */
    const uint8_t *args = _PyTraceCodegen_EntryAbi(c)->args[_PyTRACE_GPR];
    store(c, args[0], RSP, NO_INDEX, 1, _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8);
    store(c, args[1], RSP, NO_INDEX, 1, _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_FRAME), 8);
}

/* Restore rsp and the saved registers; the caller then returns or jumps.
 * The unwind rows around it are remembered and restored, because code
 * that runs on the full frame follows. */
static void
epilogue(_PyTraceCodegen *c)
{
    cfi(c, _PyTRACE_CFI_REMEMBER, 0, 0);
    rex(c, 1, 0, 0, RSP, 0);
    _PyTraceCodegen_Byte(c, 0x81);
    modrm_rr(c, 0, RSP);
    imm32(c, (int32_t)c->frame_size);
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
    /* mov dword [rsp + FRAME_EXIT], exit */
    _PyTraceCodegen_Byte(c, 0xC7);
    mem(c, 0, RSP, NO_INDEX, 1, _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_EXIT));
    imm32(c, exit);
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
        epilogue(c);
        _PyTraceCodegen_Byte(c, 0xC3);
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
    epilogue(c);
    /* jmp to the code _PyTrace_Exit() returned */
    rex(c, 0, 0, 0, target, 0);
    _PyTraceCodegen_Byte(c, 0xFF);
    modrm_rr(c, 4, target);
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

#endif  /* _PY_JIT_SUPPORTED */
