/*
 * Low-level typed AArch64 (ARMv8-A) fixed-width 32-bit instruction encoder
 * built over _PyJitAsm, consumed by masm.{h,c}, trace.c, trace_lower.c, and
 * method.c.
 *
 * Register writes record through _PyJitAsm_RecordWrite(), writing A64_SCRATCH0
 * invalidates the const-base cache, and cross-section conditional branches
 * pair B.cond + B to cover +-128 MiB. ABI tables, prologues, and runtime
 * patching live in masm.c, trace.c, and method.c.
 */

#ifndef Py_JIT_AARCH64_ASM_H
#define Py_JIT_AARCH64_ASM_H

#ifdef _PY_JIT_SUPPORTED

#include "jit_asm.h"
#define PYJIT_ALLOW_ASM_IMPL
#include "asm_impl.h"
#undef PYJIT_ALLOW_ASM_IMPL
#include "jit_target.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>

/* ---- Hardware registers ---- */

enum {
    A64_X0  = 0,  A64_X1  = 1,  A64_X2  = 2,  A64_X3  = 3,
    A64_X4  = 4,  A64_X5  = 5,  A64_X6  = 6,  A64_X7  = 7,
    A64_X8  = 8,  A64_X9  = 9,  A64_X10 = 10, A64_X11 = 11,
    A64_X12 = 12, A64_X13 = 13, A64_X14 = 14, A64_X15 = 15,
    A64_X16 = 16, A64_X17 = 17, A64_X18 = 18, A64_X19 = 19,
    A64_X20 = 20, A64_X21 = 21, A64_X22 = 22, A64_X23 = 23,
    A64_X24 = 24, A64_X25 = 25, A64_X26 = 26, A64_X27 = 27,
    A64_X28 = 28, A64_FP  = 29, A64_LR  = 30, A64_SP  = 31,
    A64_ZR  = 31,
};

/* Emitter scratch GPRs (IP0/IP1, unallocatable) and FPRs (d30/d31). */
#define A64_SCRATCH0     A64_X16
#define A64_SCRATCH1     A64_X17
#define A64_FPR_SCRATCH0 30
#define A64_FPR_SCRATCH1 31

#define BIT(r) (1u << (unsigned)(r))

/* ---- Condition codes ---- */

typedef enum {
    A64_CC_EQ = 0x0,  // equal (Z == 1)
    A64_CC_NE = 0x1,  // not equal (Z == 0)
    A64_CC_CS = 0x2,  // unsigned >= (C == 1, HS)
    A64_CC_CC = 0x3,  // unsigned <  (C == 0, LO)
    A64_CC_MI = 0x4,  // negative / FP ordered <  (N == 1)
    A64_CC_PL = 0x5,  // non-negative (N == 0)
    A64_CC_VS = 0x6,  // signed overflow / FP unordered (V == 1)
    A64_CC_VC = 0x7,  // no overflow / FP ordered (V == 0)
    A64_CC_HI = 0x8,  // unsigned >  (C == 1 && Z == 0)
    A64_CC_LS = 0x9,  // unsigned <= / FP ordered <= (C == 0 || Z == 1)
    A64_CC_GE = 0xA,  // signed >= / FP ordered >= (N == V)
    A64_CC_LT = 0xB,  // signed <  (N != V)
    A64_CC_GT = 0xC,  // signed >  / FP ordered >  (Z == 0 && N == V)
    A64_CC_LE = 0xD,  // signed <= (Z == 1 || N != V)
} A64Cond;

static inline int
a64_negate_cc(int cc)
{
    return cc ^ 1;
}

/* ---- Named ARMv8-A opcode templates & bitfield helpers ---- */

enum {
    A64_OP_NOP          = 0xD503201Fu,
    A64_OP_BRK0         = 0xD4200000u,
    A64_OP_RET          = 0xD65F0000u,
    A64_OP_BR           = 0xD61F0000u,
    A64_OP_BLR          = 0xD63F0000u,
    A64_OP_B            = 0x14000000u,
    A64_OP_BL           = 0x94000000u,
    A64_OP_B_COND       = 0x54000000u,
    A64_OP_CBZ64        = 0xB4000000u,
    A64_OP_CBNZ64       = 0xB5000000u,
    A64_OP_CBZ32        = 0x34000000u,
    A64_OP_CBNZ32       = 0x35000000u,
    A64_OP_TBZ          = 0x36000000u,
    A64_OP_TBNZ         = 0x37000000u,
    A64_OP_ADR          = 0x10000000u,
    A64_OP_ADRP         = 0x90000000u,

    /* Data-processing immediate */
    A64_OP_ADD_IMM64    = 0x91000000u,
    A64_OP_ADDS_IMM64   = 0xB1000000u,
    A64_OP_SUB_IMM64    = 0xD1000000u,
    A64_OP_SUBS_IMM64   = 0xF1000000u,
    A64_OP_ADD_IMM32    = 0x11000000u,
    A64_OP_SUB_IMM32    = 0x51000000u,
    A64_OP_SUBS_IMM32   = 0x71000000u,
    A64_OP_MOVN64       = 0x92800000u,
    A64_OP_MOVZ64       = 0xD2800000u,
    A64_OP_MOVK64       = 0xF2800000u,
    A64_OP_AND_IMM64    = 0x92000000u,
    A64_OP_ORR_IMM64    = 0xB2000000u,
    A64_OP_EOR_IMM64    = 0xD2000000u,
    A64_OP_ANDS_IMM64   = 0xF2000000u,
    A64_OP_SBFM64       = 0x93400000u,
    A64_OP_UBFM64       = 0xD3400000u,
    A64_OP_UBFM32       = 0x53000000u,

    /* Data-processing register */
    A64_OP_ADD_REG64    = 0x8B000000u,
    A64_OP_ADD_EXT64_UXTX = 0x8B206000u,
    A64_OP_ADDS_REG64   = 0xAB000000u,
    A64_OP_SUB_REG64    = 0xCB000000u,
    A64_OP_SUBS_REG64   = 0xEB000000u,
    A64_OP_SUBS_REG32   = 0x6B000000u,
    A64_OP_AND_REG64    = 0x8A000000u,
    A64_OP_BIC_REG64    = 0x8A200000u,
    A64_OP_ORR_REG64    = 0xAA000000u,
    A64_OP_ORR_REG32    = 0x2A000000u,
    A64_OP_ORN_REG64    = 0xAA200000u,
    A64_OP_EOR_REG64    = 0xCA000000u,
    A64_OP_ANDS_REG64   = 0xEA000000u,
    A64_OP_ANDS_REG32   = 0x6A000000u,
    A64_OP_UDIV64       = 0x9AC00800u,
    A64_OP_SDIV64       = 0x9AC00C00u,
    A64_OP_LSLV64       = 0x9AC02000u,
    A64_OP_LSRV64       = 0x9AC02400u,
    A64_OP_ASRV64       = 0x9AC02800u,
    A64_OP_MADD64       = 0x9B000000u,
    A64_OP_MSUB64       = 0x9B008000u,
    A64_OP_SMULH        = 0x9B407C00u,
    A64_OP_CSEL64       = 0x9A800000u,
    A64_OP_CSINC64      = 0x9A800400u,

    /* Loads / stores (unsigned scaled offset) */
    A64_OP_STRB_UOFF    = 0x39000000u,
    A64_OP_LDRB_UOFF    = 0x39400000u,
    A64_OP_LDRSB64_UOFF = 0x39800000u,
    A64_OP_STRH_UOFF    = 0x79000000u,
    A64_OP_LDRH_UOFF    = 0x79400000u,
    A64_OP_LDRSH64_UOFF = 0x79800000u,
    A64_OP_STR32_UOFF   = 0xB9000000u,
    A64_OP_LDR32_UOFF   = 0xB9400000u,
    A64_OP_LDRSW_UOFF   = 0xB9800000u,
    A64_OP_STR64_UOFF   = 0xF9000000u,
    A64_OP_LDR64_UOFF   = 0xF9400000u,
    A64_OP_PRFM_UOFF    = 0xF9800000u,

    /* Loads / stores (unscaled signed 9-bit offset) */
    A64_OP_STURB        = 0x38000000u,
    A64_OP_LDURB        = 0x38400000u,
    A64_OP_LDURSB64     = 0x38800000u,
    A64_OP_STURH        = 0x78000000u,
    A64_OP_LDURH        = 0x78400000u,
    A64_OP_LDURSH64     = 0x78800000u,
    A64_OP_STUR32       = 0xB8000000u,
    A64_OP_LDUR32       = 0xB8400000u,
    A64_OP_LDURSW       = 0xB8800000u,
    A64_OP_STUR64       = 0xF8000000u,
    A64_OP_LDUR64       = 0xF8400000u,

    /* Loads / stores (register offset, LSL option=011) */
    A64_OP_STRB_REG     = 0x38206800u,
    A64_OP_LDRB_REG     = 0x38606800u,
    A64_OP_LDRH_REG     = 0x78606800u,
    A64_OP_LDR32_REG    = 0xB8606800u,
    A64_OP_STR64_REG    = 0xF8206800u,
    A64_OP_LDR64_REG    = 0xF8606800u,

    /* Pair load / store (64-bit) */
    A64_OP_STP64_OFF    = 0xA9000000u,
    A64_OP_LDP64_OFF    = 0xA9400000u,
    A64_OP_STP64_PRE    = 0xA9800000u,
    A64_OP_LDP64_POST   = 0xA8C00000u,

    /* Scalar FP load / store (64-bit D register) */
    A64_OP_STRD_UOFF    = 0xFD000000u,
    A64_OP_LDRD_UOFF    = 0xFD400000u,
    A64_OP_STURD        = 0xFC000000u,
    A64_OP_LDURD        = 0xFC400000u,
    A64_OP_LDRD_LIT     = 0x5C000000u,
    A64_OP_LDRX_LIT     = 0x58000000u,

    /* Scalar double-precision FP arithmetic & conversions */
    A64_OP_FADD64       = 0x1E602800u,
    A64_OP_FSUB64       = 0x1E603800u,
    A64_OP_FMUL64       = 0x1E600800u,
    A64_OP_FDIV64       = 0x1E601800u,
    A64_OP_FSQRT64      = 0x1E61C000u,
    A64_OP_FABS64       = 0x1E60C000u,
    A64_OP_FNEG64       = 0x1E614000u,
    A64_OP_FMOV64       = 0x1E604000u,
    A64_OP_FRINTM64     = 0x1E654000u,
    A64_OP_FRINTP64     = 0x1E64C000u,
    A64_OP_FCMP64       = 0x1E602000u,
    A64_OP_FCMP64_ZERO  = 0x1E602008u,
    A64_OP_FMOV_X_TO_D  = 0x9E670000u,
    A64_OP_FMOV_D_TO_X  = 0x9E660000u,
    A64_OP_SCVTF_X_TO_D = 0x9E620000u,
    A64_OP_FCVTZS_D_TO_X = 0x9E780000u,
    A64_OP_FCVTMS_D_TO_X = 0x9E700000u,
    A64_OP_FCVTPS_D_TO_X = 0x9E680000u,

    /* System */
    A64_OP_MRS_TPIDR_EL0 = 0xD53BD040u,
    A64_OP_DMB_ISH       = 0xD5033BBFu,
    A64_OP_ISB           = 0xD5033FDFu,
};

typedef enum {
    A64_SHIFT_LSL = 0,
    A64_SHIFT_LSR = 1,
    A64_SHIFT_ASR = 2,
} A64ShiftType;

typedef enum {
    A64_ALU_ADD = 0,
    A64_ALU_SUB = 1,
    A64_ALU_AND = 2,
    A64_ALU_OR  = 3,
    A64_ALU_XOR = 4,
    A64_ALU_MUL = 5,
} A64AluOp;

typedef enum {
    A64_FP_ADD = 0,
    A64_FP_SUB = 1,
    A64_FP_MUL = 2,
    A64_FP_DIV = 3,
} A64FpOp;

static inline uint32_t a64_rd(int r)  { return (uint32_t)(r & 31); }
static inline uint32_t a64_rn(int r)  { return (uint32_t)(r & 31) << 5; }
static inline uint32_t a64_ra(int r)  { return (uint32_t)(r & 31) << 10; }
static inline uint32_t a64_rm(int r)  { return (uint32_t)(r & 31) << 16; }

static inline void
a64_mark_gpr(_PyJitAsm *a, int r)
{
    if (r >= 0 && r < 31) {
        _PyJitAsm_RecordWrite(a, _PyJIT_GPR, r);
        if (r == A64_SCRATCH0) {
            _PyJitAsm_InvalidateCache(a);
        }
    }
}

static inline void
a64_mark_fpr(_PyJitAsm *a, int d)
{
    if (d >= 0 && d < 32) {
        _PyJitAsm_RecordWrite(a, _PyJIT_FPR, d);
    }
}

static inline void
a64_emit32(_PyJitAsm *a, uint32_t insn)
{
    _PyJitAsm_Emit32(a, insn);
}

static inline void
a64_cfi(_PyJitAsm *a, uint8_t op, uint8_t reg, uint32_t value)
{
    _PyJitAsm_Cfi(a, op, _PyJIT_GPR, reg, value);
}

/* ---- Logical bitmask immediate encoder ---- */

/* Encode a 64-bit ARMv8 logical immediate as (N << 12) | (immr << 6) | imms.
 * Returns 1 on success, 0 if val cannot be represented (all-0, all-1, or >1
 * contiguous bit run within its repeating element size). */
static inline int
a64_encode_logical_imm64(uint64_t val, uint32_t *out_n_immr_imms)
{
    if (val == 0 || val == UINT64_MAX) {
        return 0;
    }
    /* Find smallest power-of-2 element size (2..64) over which val repeats. */
    unsigned size = 64;
    while (size > 2) {
        unsigned half = size / 2;
        uint64_t mask = (1ULL << half) - 1;
        if ((val & mask) == ((val >> half) & mask)) {
            size = half;
            val &= mask;
        }
        else {
            break;
        }
    }
    uint64_t elem_mask = (size == 64) ? UINT64_MAX : ((1ULL << size) - 1);
    val &= elem_mask;
    /* Rotate val right until bit 0 is 1 and top bit (size-1) is 0. */
    unsigned rot = 0;
    uint64_t top_bit = 1ULL << (size - 1);
    while ((val & 1ULL) == 0 || (val & top_bit) != 0) {
        val = ((val >> 1) | ((val & 1ULL) << (size - 1))) & elem_mask;
        rot++;
        if (rot >= size) {
            return 0;
        }
    }
    /* Now val must be (1 << ones) - 1 with no gaps. */
    if ((val & (val + 1ULL)) != 0) {
        return 0;
    }
    unsigned ones = (unsigned)__builtin_popcountll(val);
    unsigned immr = (size - rot) & (size - 1);
    unsigned n = (size == 64) ? 1u : 0u;
    unsigned imms = ((~(size * 2u - 1u)) & 0x3Fu) | (ones - 1u);
    *out_n_immr_imms = (n << 12) | (immr << 6) | imms;
    return 1;
}

/* ---- Move immediates & register moves ---- */

static inline void
a64_movz(_PyJitAsm *a, int rd, uint16_t imm16, int hw)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_MOVZ64 | ((uint32_t)(hw & 3) << 21) |
                  ((uint32_t)imm16 << 5) | a64_rd(rd));
}

static inline void
a64_movn(_PyJitAsm *a, int rd, uint16_t imm16, int hw)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_MOVN64 | ((uint32_t)(hw & 3) << 21) |
                  ((uint32_t)imm16 << 5) | a64_rd(rd));
}

static inline void
a64_movk(_PyJitAsm *a, int rd, uint16_t imm16, int hw)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_MOVK64 | ((uint32_t)(hw & 3) << 21) |
                  ((uint32_t)imm16 << 5) | a64_rd(rd));
}

/* Materialize any 64-bit integer immediate into rd (1-4 instructions). */
static inline void
a64_mov_imm(_PyJitAsm *a, int rd, int64_t imm)
{
    uint64_t u = (uint64_t)imm;
    if (u == 0) {
        a64_movz(a, rd, 0, 0);
        return;
    }
    if (u == UINT64_MAX) {
        a64_movn(a, rd, 0, 0);
        return;
    }
    /* Single-instruction logical immediate check (ORR rd, XZR, #imm). */
    uint32_t enc = 0;
    if (a64_encode_logical_imm64(u, &enc)) {
        int zeros = 0, ones = 0;
        for (int i = 0; i < 4; i++) {
            uint16_t h = (uint16_t)(u >> (16 * i));
            if (h == 0) zeros++;
            if (h == 0xFFFFu) ones++;
        }
        if (zeros < 3 && ones < 3) {
            a64_mark_gpr(a, rd);
            a64_emit32(a, A64_OP_ORR_IMM64 | (enc << 10) | a64_rn(A64_ZR) | a64_rd(rd));
            return;
        }
    }
    int zeros = 0, ones = 0;
    for (int i = 0; i < 4; i++) {
        uint16_t h = (uint16_t)(u >> (16 * i));
        if (h == 0) zeros++;
        if (h == 0xFFFFu) ones++;
    }
    int first = 1;
    if (ones > zeros) {
        for (int i = 0; i < 4; i++) {
            uint16_t h = (uint16_t)(u >> (16 * i));
            if (h != 0xFFFFu) {
                if (first) {
                    a64_movn(a, rd, (uint16_t)~h, i);
                    first = 0;
                }
                else {
                    a64_movk(a, rd, h, i);
                }
            }
        }
    }
    else {
        for (int i = 0; i < 4; i++) {
            uint16_t h = (uint16_t)(u >> (16 * i));
            if (h != 0) {
                if (first) {
                    a64_movz(a, rd, h, i);
                    first = 0;
                }
                else {
                    a64_movk(a, rd, h, i);
                }
            }
        }
    }
}

/* 64-bit register move (handles SP safely via ADD #0). */
static inline void
a64_mov_rr(_PyJitAsm *a, int rd, int rm)
{
    if (rd == rm) {
        return;
    }
    a64_mark_gpr(a, rd);
    if (rd == A64_SP || rm == A64_SP) {
        a64_emit32(a, A64_OP_ADD_IMM64 | a64_rn(rm) | a64_rd(rd));
    }
    else {
        a64_emit32(a, A64_OP_ORR_REG64 | a64_rm(rm) | a64_rn(A64_ZR) | a64_rd(rd));
    }
}

/* 32-bit zero-extending register move (MOV Wd, Wm). */
static inline void
a64_mov_rr32(_PyJitAsm *a, int rd, int rm)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_ORR_REG32 | a64_rm(rm) | a64_rn(A64_ZR) | a64_rd(rd));
}

/* ---- Arithmetic & bitwise instructions ---- */

static inline void
a64_add_imm12(_PyJitAsm *a, int rd, int rn, uint32_t imm12, int shift12)
{
    assert(imm12 < 4096u);
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_ADD_IMM64 | ((uint32_t)(shift12 & 1) << 22) |
                  (imm12 << 10) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_sub_imm12(_PyJitAsm *a, int rd, int rn, uint32_t imm12, int shift12)
{
    assert(imm12 < 4096u);
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_SUB_IMM64 | ((uint32_t)(shift12 & 1) << 22) |
                  (imm12 << 10) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_subs_imm12(_PyJitAsm *a, int rd, int rn, uint32_t imm12, int shift12)
{
    assert(imm12 < 4096u);
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_SUBS_IMM64 | ((uint32_t)(shift12 & 1) << 22) |
                  (imm12 << 10) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_add_imm32(_PyJitAsm *a, int rd, int rn, uint32_t imm12)
{
    assert(imm12 < 4096u);
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_ADD_IMM32 | (imm12 << 10) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_sub_imm32(_PyJitAsm *a, int rd, int rn, uint32_t imm12)
{
    assert(imm12 < 4096u);
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_SUB_IMM32 | (imm12 << 10) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_add_rr_sh(_PyJitAsm *a, int rd, int rn, int rm, A64ShiftType sh, int amt)
{
    assert(amt >= 0 && amt < 64);
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_ADD_REG64 | ((uint32_t)sh << 22) | a64_rm(rm) |
                  ((uint32_t)amt << 10) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_add_rr(_PyJitAsm *a, int rd, int rn, int rm)
{
    a64_add_rr_sh(a, rd, rn, rm, A64_SHIFT_LSL, 0);
}

static inline void
a64_adds_rr(_PyJitAsm *a, int rd, int rn, int rm)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_ADDS_REG64 | a64_rm(rm) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_sub_rr_sh(_PyJitAsm *a, int rd, int rn, int rm, A64ShiftType sh, int amt)
{
    assert(amt >= 0 && amt < 64);
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_SUB_REG64 | ((uint32_t)sh << 22) | a64_rm(rm) |
                  ((uint32_t)amt << 10) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_sub_rr(_PyJitAsm *a, int rd, int rn, int rm)
{
    a64_sub_rr_sh(a, rd, rn, rm, A64_SHIFT_LSL, 0);
}

static inline void
a64_subs_rr_sh(_PyJitAsm *a, int rd, int rn, int rm, A64ShiftType sh, int amt)
{
    assert(amt >= 0 && amt < 64);
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_SUBS_REG64 | ((uint32_t)sh << 22) | a64_rm(rm) |
                  ((uint32_t)amt << 10) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_subs_rr(_PyJitAsm *a, int rd, int rn, int rm)
{
    a64_subs_rr_sh(a, rd, rn, rm, A64_SHIFT_LSL, 0);
}

/* Add signed 64-bit offset to rn (including SP) into rd without clobbering rn. */
static inline void
a64_add_imm(_PyJitAsm *a, int rd, int rn, int64_t imm)
{
    if (imm == 0) {
        a64_mov_rr(a, rd, rn);
        return;
    }
    if (imm != INT64_MIN) {
        if (imm > 0 && imm < 4096) {
            a64_add_imm12(a, rd, rn, (uint32_t)imm, 0);
            return;
        }
        if (imm < 0 && imm > -4096) {
            a64_sub_imm12(a, rd, rn, (uint32_t)(-imm), 0);
            return;
        }
        if (imm > 0 && (imm & 0xFFFu) == 0 && (imm >> 12) < 4096) {
            a64_add_imm12(a, rd, rn, (uint32_t)(imm >> 12), 1);
            return;
        }
        if (imm < 0 && ((-imm) & 0xFFFu) == 0 && ((-imm) >> 12) < 4096) {
            a64_sub_imm12(a, rd, rn, (uint32_t)((-imm) >> 12), 1);
            return;
        }
        if (imm > 0 && imm < (1LL << 24)) {
            a64_add_imm12(a, rd, rn, (uint32_t)(imm >> 12), 1);
            a64_add_imm12(a, rd, rd, (uint32_t)(imm & 0xFFFu), 0);
            return;
        }
        if (imm < 0 && (-imm) < (1LL << 24)) {
            uint64_t mag = (uint64_t)(-imm);
            a64_sub_imm12(a, rd, rn, (uint32_t)(mag >> 12), 1);
            a64_sub_imm12(a, rd, rd, (uint32_t)(mag & 0xFFFu), 0);
            return;
        }
    }
    /* General 64-bit immediate: prefer rd itself when disjoint from rn/SP/ZR
     * so callers holding a live value in A64_SCRATCH0/A64_SCRATCH1 are safe. */
    int tmp = (rd != rn && rd != A64_SP && rd != A64_ZR) ? rd
              : (rn == A64_SCRATCH1) ? A64_SCRATCH0 : A64_SCRATCH1;
    assert(rd != A64_SP);
    a64_mov_imm(a, tmp, imm);
    if (rn == A64_SP) {
        a64_mark_gpr(a, rd);
        a64_emit32(a, A64_OP_ADD_EXT64_UXTX | a64_rm(tmp) |
                      a64_rn(rn) | a64_rd(rd));
    }
    else {
        a64_add_rr(a, rd, rn, tmp);
    }
}

static inline void
a64_sub_imm(_PyJitAsm *a, int rd, int rn, int64_t imm)
{
    if (imm == INT64_MIN) {
        int tmp = (rn == A64_SCRATCH1) ? A64_SCRATCH0 : A64_SCRATCH1;
        a64_mov_imm(a, tmp, imm);
        a64_sub_rr(a, rd, rn, tmp);
        return;
    }
    a64_add_imm(a, rd, rn, -imm);
}

static inline void
a64_neg(_PyJitAsm *a, int rd, int rm)
{
    a64_sub_rr(a, rd, A64_ZR, rm);
}

static inline void
a64_negs(_PyJitAsm *a, int rd, int rm)
{
    a64_subs_rr(a, rd, A64_ZR, rm);
}

static inline void
a64_and_rr(_PyJitAsm *a, int rd, int rn, int rm)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_AND_REG64 | a64_rm(rm) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_bic_rr(_PyJitAsm *a, int rd, int rn, int rm)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_BIC_REG64 | a64_rm(rm) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_orr_rr(_PyJitAsm *a, int rd, int rn, int rm)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_ORR_REG64 | a64_rm(rm) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_eor_rr(_PyJitAsm *a, int rd, int rn, int rm)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_EOR_REG64 | a64_rm(rm) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_mvn_rr(_PyJitAsm *a, int rd, int rm)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_ORN_REG64 | a64_rm(rm) | a64_rn(A64_ZR) | a64_rd(rd));
}

static inline void
a64_and_imm(_PyJitAsm *a, int rd, int rn, uint64_t imm)
{
    uint32_t enc = 0;
    if (a64_encode_logical_imm64(imm, &enc)) {
        a64_mark_gpr(a, rd);
        a64_emit32(a, A64_OP_AND_IMM64 | (enc << 10) | a64_rn(rn) | a64_rd(rd));
        return;
    }
    int tmp = (rn == A64_SCRATCH1) ? A64_SCRATCH0 : A64_SCRATCH1;
    a64_mov_imm(a, tmp, (int64_t)imm);
    a64_and_rr(a, rd, rn, tmp);
}

static inline void
a64_orr_imm(_PyJitAsm *a, int rd, int rn, uint64_t imm)
{
    uint32_t enc = 0;
    if (a64_encode_logical_imm64(imm, &enc)) {
        a64_mark_gpr(a, rd);
        a64_emit32(a, A64_OP_ORR_IMM64 | (enc << 10) | a64_rn(rn) | a64_rd(rd));
        return;
    }
    int tmp = (rn == A64_SCRATCH1) ? A64_SCRATCH0 : A64_SCRATCH1;
    a64_mov_imm(a, tmp, (int64_t)imm);
    a64_orr_rr(a, rd, rn, tmp);
}

static inline void
a64_eor_imm(_PyJitAsm *a, int rd, int rn, uint64_t imm)
{
    uint32_t enc = 0;
    if (a64_encode_logical_imm64(imm, &enc)) {
        a64_mark_gpr(a, rd);
        a64_emit32(a, A64_OP_EOR_IMM64 | (enc << 10) | a64_rn(rn) | a64_rd(rd));
        return;
    }
    int tmp = (rn == A64_SCRATCH1) ? A64_SCRATCH0 : A64_SCRATCH1;
    a64_mov_imm(a, tmp, (int64_t)imm);
    a64_eor_rr(a, rd, rn, tmp);
}

/* ---- Compare, test & conditional select ---- */

static inline void
a64_cmp_rr(_PyJitAsm *a, int rn, int rm)
{
    a64_emit32(a, A64_OP_SUBS_REG64 | a64_rm(rm) | a64_rn(rn) | a64_rd(A64_ZR));
}

static inline void
a64_cmp_rr_sh(_PyJitAsm *a, int rn, int rm, A64ShiftType sh, int amt)
{
    assert(amt >= 0 && amt < 64);
    a64_emit32(a, A64_OP_SUBS_REG64 | ((uint32_t)sh << 22) | a64_rm(rm) |
                  ((uint32_t)amt << 10) | a64_rn(rn) | a64_rd(A64_ZR));
}

static inline void
a64_cmp_rr32(_PyJitAsm *a, int rn, int rm)
{
    a64_emit32(a, A64_OP_SUBS_REG32 | a64_rm(rm) | a64_rn(rn) | a64_rd(A64_ZR));
}

static inline void
a64_cmp_imm(_PyJitAsm *a, int rn, int64_t imm)
{
    if (imm >= 0 && imm < 4096) {
        a64_emit32(a, A64_OP_SUBS_IMM64 | ((uint32_t)imm << 10) |
                      a64_rn(rn) | a64_rd(A64_ZR));
        return;
    }
    if (imm < 0 && imm > -4096) {
        a64_emit32(a, A64_OP_ADDS_IMM64 | ((uint32_t)(-imm) << 10) |
                      a64_rn(rn) | a64_rd(A64_ZR));
        return;
    }
    if (imm > 0 && (imm & 0xFFFu) == 0 && (imm >> 12) < 4096) {
        a64_emit32(a, A64_OP_SUBS_IMM64 | (1u << 22) | ((uint32_t)(imm >> 12) << 10) |
                      a64_rn(rn) | a64_rd(A64_ZR));
        return;
    }
    int tmp = (rn == A64_SCRATCH1) ? A64_SCRATCH0 : A64_SCRATCH1;
    a64_mov_imm(a, tmp, imm);
    a64_cmp_rr(a, rn, tmp);
}

static inline void
a64_cmp_imm32(_PyJitAsm *a, int rn, int32_t imm)
{
    if (imm >= 0 && imm < 4096) {
        a64_emit32(a, A64_OP_SUBS_IMM32 | ((uint32_t)imm << 10) |
                      a64_rn(rn) | a64_rd(A64_ZR));
        return;
    }
    int tmp = (rn == A64_SCRATCH1) ? A64_SCRATCH0 : A64_SCRATCH1;
    a64_mov_imm(a, tmp, (int64_t)(uint32_t)imm);
    a64_cmp_rr32(a, rn, tmp);
}

static inline void
a64_tst_rr(_PyJitAsm *a, int rn, int rm)
{
    a64_emit32(a, A64_OP_ANDS_REG64 | a64_rm(rm) | a64_rn(rn) | a64_rd(A64_ZR));
}

static inline void
a64_tst_rr32(_PyJitAsm *a, int rn, int rm)
{
    a64_emit32(a, A64_OP_ANDS_REG32 | a64_rm(rm) | a64_rn(rn) | a64_rd(A64_ZR));
}

static inline void
a64_tst_imm(_PyJitAsm *a, int rn, uint64_t imm)
{
    uint32_t enc = 0;
    if (a64_encode_logical_imm64(imm, &enc)) {
        a64_emit32(a, A64_OP_ANDS_IMM64 | (enc << 10) | a64_rn(rn) | a64_rd(A64_ZR));
        return;
    }
    int tmp = (rn == A64_SCRATCH1) ? A64_SCRATCH0 : A64_SCRATCH1;
    a64_mov_imm(a, tmp, (int64_t)imm);
    a64_tst_rr(a, rn, tmp);
}

static inline void
a64_csel(_PyJitAsm *a, int rd, int rn, int rm, int cc)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_CSEL64 | a64_rm(rm) | ((uint32_t)(cc & 15) << 12) |
                  a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_cset(_PyJitAsm *a, int rd, int cc)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_CSINC64 | a64_rm(A64_ZR) |
                  ((uint32_t)((cc ^ 1) & 15) << 12) |
                  a64_rn(A64_ZR) | a64_rd(rd));
}

/* ---- Shifts, bitfields, multiply & divide ---- */

static inline void
a64_lsl_imm(_PyJitAsm *a, int rd, int rn, int sh)
{
    assert(sh >= 0 && sh < 64);
    if (sh == 0) {
        a64_mov_rr(a, rd, rn);
        return;
    }
    a64_mark_gpr(a, rd);
    uint32_t immr = (uint32_t)((64 - sh) & 63);
    uint32_t imms = (uint32_t)(63 - sh);
    a64_emit32(a, A64_OP_UBFM64 | (immr << 16) | (imms << 10) |
                  a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_lsr_imm(_PyJitAsm *a, int rd, int rn, int sh)
{
    assert(sh >= 0 && sh < 64);
    if (sh == 0) {
        a64_mov_rr(a, rd, rn);
        return;
    }
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_UBFM64 | ((uint32_t)sh << 16) | (63u << 10) |
                  a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_asr_imm(_PyJitAsm *a, int rd, int rn, int sh)
{
    assert(sh >= 0 && sh < 64);
    if (sh == 0) {
        a64_mov_rr(a, rd, rn);
        return;
    }
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_SBFM64 | ((uint32_t)sh << 16) | (63u << 10) |
                  a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_ubfx(_PyJitAsm *a, int rd, int rn, int lsb, int width)
{
    assert(lsb >= 0 && width >= 1 && lsb + width <= 64);
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_UBFM64 | ((uint32_t)lsb << 16) |
                  ((uint32_t)(lsb + width - 1) << 10) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_sbfx(_PyJitAsm *a, int rd, int rn, int lsb, int width)
{
    assert(lsb >= 0 && width >= 1 && lsb + width <= 64);
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_SBFM64 | ((uint32_t)lsb << 16) |
                  ((uint32_t)(lsb + width - 1) << 10) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_uxtb(_PyJitAsm *a, int rd, int rn)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_UBFM32 | (7u << 10) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_uxth(_PyJitAsm *a, int rd, int rn)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_UBFM32 | (15u << 10) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_sxtb(_PyJitAsm *a, int rd, int rn)
{
    a64_sbfx(a, rd, rn, 0, 8);
}

static inline void
a64_sxth(_PyJitAsm *a, int rd, int rn)
{
    a64_sbfx(a, rd, rn, 0, 16);
}

static inline void
a64_sxtw(_PyJitAsm *a, int rd, int rn)
{
    a64_sbfx(a, rd, rn, 0, 32);
}

static inline void
a64_lsl_rr(_PyJitAsm *a, int rd, int rn, int rm)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_LSLV64 | a64_rm(rm) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_lsr_rr(_PyJitAsm *a, int rd, int rn, int rm)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_LSRV64 | a64_rm(rm) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_asr_rr(_PyJitAsm *a, int rd, int rn, int rm)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_ASRV64 | a64_rm(rm) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_mul_rr(_PyJitAsm *a, int rd, int rn, int rm)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_MADD64 | a64_rm(rm) | a64_ra(A64_ZR) |
                  a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_msub(_PyJitAsm *a, int rd, int rn, int rm, int ra)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_MSUB64 | a64_rm(rm) | a64_ra(ra) |
                  a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_smulh(_PyJitAsm *a, int rd, int rn, int rm)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_SMULH | a64_rm(rm) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_sdiv_rr(_PyJitAsm *a, int rd, int rn, int rm)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_SDIV64 | a64_rm(rm) | a64_rn(rn) | a64_rd(rd));
}

static inline void
a64_alu_rr(_PyJitAsm *a, A64AluOp op, int rd, int rn, int rm)
{
    switch (op) {
        case A64_ALU_ADD: a64_add_rr(a, rd, rn, rm); break;
        case A64_ALU_SUB: a64_sub_rr(a, rd, rn, rm); break;
        case A64_ALU_AND: a64_and_rr(a, rd, rn, rm); break;
        case A64_ALU_OR:  a64_orr_rr(a, rd, rn, rm); break;
        case A64_ALU_XOR: a64_eor_rr(a, rd, rn, rm); break;
        case A64_ALU_MUL: a64_mul_rr(a, rd, rn, rm); break;
    }
}

/* ---- Loads and stores ---- */

static inline int
a64_offset_fits_mem(int64_t disp, int width)
{
    uint32_t shift = (width == 1) ? 0u : (width == 2) ? 1u : (width == 4) ? 2u : 3u;
    uint32_t align_mask = (1u << shift) - 1u;
    if (disp >= 0 && ((uint64_t)disp & align_mask) == 0 &&
        ((uint64_t)disp >> shift) < 4096u)
    {
        return 1;
    }
    return disp >= -256 && disp <= 255;
}

static inline void
a64_load_raw(_PyJitAsm *a, int rt, int base, int32_t disp, int width, int is_signed)
{
    a64_mark_gpr(a, rt);
    uint32_t uoff_op, unscaled_op;
    uint32_t shift;
    switch (width) {
        case 1:
            uoff_op = is_signed ? A64_OP_LDRSB64_UOFF : A64_OP_LDRB_UOFF;
            unscaled_op = is_signed ? A64_OP_LDURSB64 : A64_OP_LDURB;
            shift = 0;
            break;
        case 2:
            uoff_op = is_signed ? A64_OP_LDRSH64_UOFF : A64_OP_LDRH_UOFF;
            unscaled_op = is_signed ? A64_OP_LDURSH64 : A64_OP_LDURH;
            shift = 1;
            break;
        case 4:
            uoff_op = is_signed ? A64_OP_LDRSW_UOFF : A64_OP_LDR32_UOFF;
            unscaled_op = is_signed ? A64_OP_LDURSW : A64_OP_LDUR32;
            shift = 2;
            break;
        default:
            assert(width == 8);
            uoff_op = A64_OP_LDR64_UOFF;
            unscaled_op = A64_OP_LDUR64;
            shift = 3;
            break;
    }
    uint32_t align_mask = (1u << shift) - 1u;
    if (disp >= 0 && ((uint32_t)disp & align_mask) == 0 &&
        ((uint32_t)disp >> shift) < 4096u)
    {
        a64_emit32(a, uoff_op | (((uint32_t)disp >> shift) << 10) |
                      a64_rn(base) | a64_rd(rt));
        return;
    }
    if (disp >= -256 && disp <= 255) {
        a64_emit32(a, unscaled_op | (((uint32_t)disp & 0x1FFu) << 12) |
                      a64_rn(base) | a64_rd(rt));
        return;
    }
    /* Prefer the destination register rt as the address temporary whenever
     * rt != base (and not SP/ZR) so large spill loads into A64_SCRATCH0 never
     * clobber a live value in A64_SCRATCH1. */
    int addr = (rt != base && rt != A64_SP && rt != A64_ZR) ? rt
               : (base != A64_SCRATCH1 && rt != A64_SCRATCH1) ? A64_SCRATCH1
               : A64_SCRATCH0;
    a64_add_imm(a, addr, base, (int64_t)disp);
    a64_emit32(a, uoff_op | a64_rn(addr) | a64_rd(rt));
}

static inline void
a64_load(_PyJitAsm *a, int rt, int base, int32_t disp, int width, int is_signed)
{
    a64_load_raw(a, rt, base, disp, width, is_signed);
}

static inline void
a64_store(_PyJitAsm *a, int rt, int base, int32_t disp, int width)
{
    uint32_t uoff_op, unscaled_op;
    uint32_t shift;
    switch (width) {
        case 1:
            uoff_op = A64_OP_STRB_UOFF; unscaled_op = A64_OP_STURB; shift = 0;
            break;
        case 2:
            uoff_op = A64_OP_STRH_UOFF; unscaled_op = A64_OP_STURH; shift = 1;
            break;
        case 4:
            uoff_op = A64_OP_STR32_UOFF; unscaled_op = A64_OP_STUR32; shift = 2;
            break;
        default:
            assert(width == 8);
            uoff_op = A64_OP_STR64_UOFF; unscaled_op = A64_OP_STUR64; shift = 3;
            break;
    }
    uint32_t align_mask = (1u << shift) - 1u;
    if (disp >= 0 && ((uint32_t)disp & align_mask) == 0 &&
        ((uint32_t)disp >> shift) < 4096u)
    {
        a64_emit32(a, uoff_op | (((uint32_t)disp >> shift) << 10) |
                      a64_rn(base) | a64_rd(rt));
        return;
    }
    if (disp >= -256 && disp <= 255) {
        a64_emit32(a, unscaled_op | (((uint32_t)disp & 0x1FFu) << 12) |
                      a64_rn(base) | a64_rd(rt));
        return;
    }
    int addr = (base != A64_SCRATCH1 && rt != A64_SCRATCH1)
        ? A64_SCRATCH1 : A64_SCRATCH0;
    assert(addr != base && addr != rt);
    /* a64_add_imm uses addr itself when |disp| >= 16 MiB because addr != base,
     * so A64_SCRATCH1 is never clobbered when rt or base occupies it. */
    a64_add_imm(a, addr, base, (int64_t)disp);
    a64_emit32(a, uoff_op | a64_rn(addr) | a64_rd(rt));
}

/* Indexed loads/stores: [base, idx{, lsl #3}] */
static inline void
a64_ldr64_reg(_PyJitAsm *a, int rt, int base, int idx, int scale8)
{
    a64_mark_gpr(a, rt);
    a64_emit32(a, A64_OP_LDR64_REG | a64_rm(idx) |
                  ((uint32_t)(scale8 ? 1 : 0) << 12) | a64_rn(base) | a64_rd(rt));
}

static inline void
a64_str64_reg(_PyJitAsm *a, int rt, int base, int idx, int scale8)
{
    a64_emit32(a, A64_OP_STR64_REG | a64_rm(idx) |
                  ((uint32_t)(scale8 ? 1 : 0) << 12) | a64_rn(base) | a64_rd(rt));
}

static inline void
a64_ldrb_reg(_PyJitAsm *a, int rt, int base, int idx)
{
    a64_mark_gpr(a, rt);
    a64_emit32(a, A64_OP_LDRB_REG | a64_rm(idx) | a64_rn(base) | a64_rd(rt));
}

static inline void
a64_ldrh_reg(_PyJitAsm *a, int rt, int base, int idx, int scale2)
{
    a64_mark_gpr(a, rt);
    a64_emit32(a, A64_OP_LDRH_REG | a64_rm(idx) |
                  ((uint32_t)(scale2 ? 1 : 0) << 12) | a64_rn(base) | a64_rd(rt));
}

static inline void
a64_ldr32_reg(_PyJitAsm *a, int rt, int base, int idx, int scale4)
{
    a64_mark_gpr(a, rt);
    a64_emit32(a, A64_OP_LDR32_REG | a64_rm(idx) |
                  ((uint32_t)(scale4 ? 1 : 0) << 12) | a64_rn(base) | a64_rd(rt));
}

/* Pair load/store (signed 7-bit scaled-by-8 offset: [-512, 504]). */
static inline void
a64_stp64(_PyJitAsm *a, int rt1, int rt2, int base, int32_t disp)
{
    assert((disp & 7) == 0 && disp >= -512 && disp <= 504);
    uint32_t imm7 = ((uint32_t)(disp >> 3)) & 0x7Fu;
    a64_emit32(a, A64_OP_STP64_OFF | (imm7 << 15) | ((uint32_t)(rt2 & 31) << 10) |
                  a64_rn(base) | a64_rd(rt1));
}

static inline void
a64_ldp64(_PyJitAsm *a, int rt1, int rt2, int base, int32_t disp)
{
    assert((disp & 7) == 0 && disp >= -512 && disp <= 504);
    a64_mark_gpr(a, rt1);
    a64_mark_gpr(a, rt2);
    uint32_t imm7 = ((uint32_t)(disp >> 3)) & 0x7Fu;
    a64_emit32(a, A64_OP_LDP64_OFF | (imm7 << 15) | ((uint32_t)(rt2 & 31) << 10) |
                  a64_rn(base) | a64_rd(rt1));
}

static inline void
a64_stp64_pre(_PyJitAsm *a, int rt1, int rt2, int base, int32_t disp)
{
    assert((disp & 7) == 0 && disp >= -512 && disp <= 504);
    uint32_t imm7 = ((uint32_t)(disp >> 3)) & 0x7Fu;
    a64_emit32(a, A64_OP_STP64_PRE | (imm7 << 15) | ((uint32_t)(rt2 & 31) << 10) |
                  a64_rn(base) | a64_rd(rt1));
}

static inline void
a64_ldp64_post(_PyJitAsm *a, int rt1, int rt2, int base, int32_t disp)
{
    assert((disp & 7) == 0 && disp >= -512 && disp <= 504);
    a64_mark_gpr(a, rt1);
    a64_mark_gpr(a, rt2);
    uint32_t imm7 = ((uint32_t)(disp >> 3)) & 0x7Fu;
    a64_emit32(a, A64_OP_LDP64_POST | (imm7 << 15) | ((uint32_t)(rt2 & 31) << 10) |
                  a64_rn(base) | a64_rd(rt1));
}

/* Prefetch (PLDL1KEEP). */
static inline void
a64_prfm(_PyJitAsm *a, int base, int32_t disp)
{
    if (disp >= 0 && (disp & 7) == 0 && ((uint32_t)disp >> 3) < 4096u) {
        a64_emit32(a, A64_OP_PRFM_UOFF | (((uint32_t)disp >> 3) << 10) |
                      a64_rn(base));
    }
}

/* ---- Scalar FP (64-bit double) ---- */

static inline void
a64_ldr_d(_PyJitAsm *a, int dt, int base, int32_t disp)
{
    a64_mark_fpr(a, dt);
    if (disp >= 0 && (disp & 7) == 0 && ((uint32_t)disp >> 3) < 4096u) {
        a64_emit32(a, A64_OP_LDRD_UOFF | (((uint32_t)disp >> 3) << 10) |
                      a64_rn(base) | a64_rd(dt));
        return;
    }
    if (disp >= -256 && disp <= 255) {
        a64_emit32(a, A64_OP_LDURD | (((uint32_t)disp & 0x1FFu) << 12) |
                      a64_rn(base) | a64_rd(dt));
        return;
    }
    int addr = (base == A64_SCRATCH1) ? A64_SCRATCH0 : A64_SCRATCH1;
    a64_add_imm(a, addr, base, (int64_t)disp);
    a64_emit32(a, A64_OP_LDRD_UOFF | a64_rn(addr) | a64_rd(dt));
}

static inline void
a64_str_d(_PyJitAsm *a, int dt, int base, int32_t disp)
{
    if (disp >= 0 && (disp & 7) == 0 && ((uint32_t)disp >> 3) < 4096u) {
        a64_emit32(a, A64_OP_STRD_UOFF | (((uint32_t)disp >> 3) << 10) |
                      a64_rn(base) | a64_rd(dt));
        return;
    }
    if (disp >= -256 && disp <= 255) {
        a64_emit32(a, A64_OP_STURD | (((uint32_t)disp & 0x1FFu) << 12) |
                      a64_rn(base) | a64_rd(dt));
        return;
    }
    int addr = (base == A64_SCRATCH1) ? A64_SCRATCH0 : A64_SCRATCH1;
    a64_add_imm(a, addr, base, (int64_t)disp);
    a64_emit32(a, A64_OP_STRD_UOFF | a64_rn(addr) | a64_rd(dt));
}

static inline void
a64_fmov_dd(_PyJitAsm *a, int dd, int dn)
{
    if (dd == dn) {
        return;
    }
    a64_mark_fpr(a, dd);
    a64_emit32(a, A64_OP_FMOV64 | a64_rn(dn) | a64_rd(dd));
}

static inline void
a64_fmov_x_to_d(_PyJitAsm *a, int dd, int rn)
{
    a64_mark_fpr(a, dd);
    a64_emit32(a, A64_OP_FMOV_X_TO_D | a64_rn(rn) | a64_rd(dd));
}

static inline void
a64_fmov_d_to_x(_PyJitAsm *a, int rd, int dn)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_FMOV_D_TO_X | a64_rn(dn) | a64_rd(rd));
}

static inline void
a64_fp_rr(_PyJitAsm *a, A64FpOp op, int dd, int dn, int dm)
{
    a64_mark_fpr(a, dd);
    uint32_t opc = A64_OP_FADD64;
    switch (op) {
        case A64_FP_ADD: opc = A64_OP_FADD64; break;
        case A64_FP_SUB: opc = A64_OP_FSUB64; break;
        case A64_FP_MUL: opc = A64_OP_FMUL64; break;
        case A64_FP_DIV: opc = A64_OP_FDIV64; break;
    }
    a64_emit32(a, opc | a64_rm(dm) | a64_rn(dn) | a64_rd(dd));
}

static inline void
a64_fsqrt(_PyJitAsm *a, int dd, int dn)
{
    a64_mark_fpr(a, dd);
    a64_emit32(a, A64_OP_FSQRT64 | a64_rn(dn) | a64_rd(dd));
}

static inline void
a64_fabs(_PyJitAsm *a, int dd, int dn)
{
    a64_mark_fpr(a, dd);
    a64_emit32(a, A64_OP_FABS64 | a64_rn(dn) | a64_rd(dd));
}

static inline void
a64_fneg(_PyJitAsm *a, int dd, int dn)
{
    a64_mark_fpr(a, dd);
    a64_emit32(a, A64_OP_FNEG64 | a64_rn(dn) | a64_rd(dd));
}

static inline void
a64_frintm(_PyJitAsm *a, int dd, int dn)
{
    a64_mark_fpr(a, dd);
    a64_emit32(a, A64_OP_FRINTM64 | a64_rn(dn) | a64_rd(dd));
}

static inline void
a64_frintp(_PyJitAsm *a, int dd, int dn)
{
    a64_mark_fpr(a, dd);
    a64_emit32(a, A64_OP_FRINTP64 | a64_rn(dn) | a64_rd(dd));
}

static inline void
a64_fcmp(_PyJitAsm *a, int dn, int dm)
{
    a64_emit32(a, A64_OP_FCMP64 | a64_rm(dm) | a64_rn(dn));
}

static inline void
a64_fcmp_zero(_PyJitAsm *a, int dn)
{
    a64_emit32(a, A64_OP_FCMP64_ZERO | a64_rn(dn));
}

static inline void
a64_scvtf(_PyJitAsm *a, int dd, int rn)
{
    a64_mark_fpr(a, dd);
    a64_emit32(a, A64_OP_SCVTF_X_TO_D | a64_rn(rn) | a64_rd(dd));
}

static inline void
a64_fcvtzs(_PyJitAsm *a, int rd, int dn)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_FCVTZS_D_TO_X | a64_rn(dn) | a64_rd(rd));
}

static inline void
a64_fcvtms(_PyJitAsm *a, int rd, int dn)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_FCVTMS_D_TO_X | a64_rn(dn) | a64_rd(rd));
}

static inline void
a64_fcvtps(_PyJitAsm *a, int rd, int dn)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_FCVTPS_D_TO_X | a64_rn(dn) | a64_rd(rd));
}

/* Load a 64-bit FP constant from the codegen constant table into dd. */
static inline void
a64_load_f64_const(_PyJitCodegen *c, int dd, uint16_t const_idx)
{
    a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)c->consts[const_idx]);
    a64_fmov_x_to_d(&c->a, dd, A64_SCRATCH0);
}

/* ---- Control flow, branches, calls & PC-relative ---- */

static inline void
a64_nop(_PyJitAsm *a)
{
    a64_emit32(a, A64_OP_NOP);
}

static inline void
a64_brk(_PyJitAsm *a)
{
    a64_emit32(a, A64_OP_BRK0);
}

static inline void
a64_ret(_PyJitAsm *a)
{
    a64_emit32(a, A64_OP_RET | a64_rn(A64_LR));
}

static inline void
a64_br(_PyJitAsm *a, int rn)
{
    a64_emit32(a, A64_OP_BR | a64_rn(rn));
}

static inline void
a64_blr(_PyJitAsm *a, int rn)
{
    a64_emit32(a, A64_OP_BLR | a64_rn(rn));
    _PyJitAsm_InvalidateCache(a);
}

static inline void
a64_mrs_tpidr_el0(_PyJitAsm *a, int rd)
{
    a64_mark_gpr(a, rd);
    a64_emit32(a, A64_OP_MRS_TPIDR_EL0 | a64_rd(rd));
}

/* Unconditional branch to label (+-128 MiB). */
static inline void
a64_b(_PyJitAsm *a, JitLabel label)
{
    _PyJitAsm_FixupKind(a, label, 0, _PyJIT_FIXUP_A64_BRANCH26);
    a64_emit32(a, A64_OP_B);
}

/* Direct call to label (+-128 MiB). */
static inline void
a64_bl(_PyJitAsm *a, JitLabel label)
{
    _PyJitAsm_FixupKind(a, label, 0, _PyJIT_FIXUP_A64_BRANCH26);
    a64_emit32(a, A64_OP_BL);
    _PyJitAsm_InvalidateCache(a);
}

/* True iff every PC in the JIT reservation can reach target with a single
 * 4-byte B/BL instruction (+-128 MiB).  Any address inside a <=128 MiB
 * reservation is guaranteed reachable (max distance 128 MiB - 4). */
static inline int
a64_in_branch26_range(const void *target)
{
    if (target == NULL) {
        return 0;
    }
    _PyJitMemoryStats stats;
    _PyJitMemory_GetStats(&stats);
    if (stats.reservation == 0 || stats.reservation_size == 0) {
        return 0;
    }
    uintptr_t lo = stats.reservation;
    uintptr_t hi = lo + stats.reservation_size;
    uintptr_t t = (uintptr_t)target;
    if (t >= lo && t < hi && stats.reservation_size <= ((size_t)1 << 27)) {
        return 1;
    }
    uintptr_t d_lo = t >= lo ? t - lo : lo - t;
    uintptr_t d_hi = t >= hi ? t - hi : hi - t;
    const uintptr_t max26 = ((uintptr_t)1 << 27) - ((uintptr_t)1 << 20);
    return d_lo <= max26 && d_hi <= max26;
}

/* Unconditional branch to absolute target: direct B if within +-128 MiB, else
 * movz/movk A64_SCRATCH0 + BR. */
static inline void
a64_b_abs(_PyJitAsm *a, const void *target)
{
    if (a64_in_branch26_range(target)) {
        _PyJitAsm_FixupKind(a, JIT_LABEL_NONE, (uintptr_t)target,
                            _PyJIT_FIXUP_A64_BRANCH26);
        a64_emit32(a, A64_OP_B);
    }
    else {
        a64_mov_imm(a, A64_SCRATCH0, (int64_t)(uintptr_t)target);
        a64_br(a, A64_SCRATCH0);
    }
}

/* Emit a patchable 4-byte B instruction site (for OSR trampolines) returning
 * its offset in a->code. */
static inline uint32_t
a64_b_abs_site(_PyJitAsm *a, const void *target)
{
    uint32_t off = a->len;
    if (a64_in_branch26_range(target)) {
        _PyJitAsm_FixupKind(a, JIT_LABEL_NONE, (uintptr_t)target,
                            _PyJIT_FIXUP_A64_BRANCH26);
        a64_emit32(a, A64_OP_B);
    }
    else {
        /* Placeholder NOP/B-self replaced by LinkOsrSite; fallback falls into
         * indirect tail branch if unlinked trampoline were ever reached. */
        a64_nop(a);
        a64_mov_imm(a, A64_SCRATCH0, (int64_t)(uintptr_t)target);
        a64_br(a, A64_SCRATCH0);
    }
    return off;
}

/* Call absolute C target: direct BL if within +-128 MiB, else movz/movk + BLR. */
static inline void
a64_call_abs(_PyJitAsm *a, const void *target)
{
    if (a64_in_branch26_range(target)) {
        _PyJitAsm_FixupKind(a, JIT_LABEL_NONE, (uintptr_t)target,
                            _PyJIT_FIXUP_A64_BRANCH26);
        a64_emit32(a, A64_OP_BL);
    }
    else {
        a64_mov_imm(a, A64_SCRATCH0, (int64_t)(uintptr_t)target);
        a64_blr(a, A64_SCRATCH0);
    }
    _PyJitAsm_InvalidateCache(a);
}

/* Short same-section forward branches (patched by a64_patch_fwd()). */
static inline uint32_t
a64_b_fwd(_PyJitAsm *a)
{
    uint32_t off = a->len;
    a64_emit32(a, A64_OP_B);
    return off;
}

static inline uint32_t
a64_b_cond_fwd(_PyJitAsm *a, int cc)
{
    uint32_t off = a->len;
    a64_emit32(a, A64_OP_B_COND | (uint32_t)(cc & 15));
    return off;
}

static inline uint32_t
a64_cbz_fwd(_PyJitAsm *a, int rt)
{
    uint32_t off = a->len;
    a64_emit32(a, A64_OP_CBZ64 | a64_rd(rt));
    return off;
}

static inline uint32_t
a64_cbnz_fwd(_PyJitAsm *a, int rt)
{
    uint32_t off = a->len;
    a64_emit32(a, A64_OP_CBNZ64 | a64_rd(rt));
    return off;
}

static inline uint32_t
a64_cbz32_fwd(_PyJitAsm *a, int rt)
{
    uint32_t off = a->len;
    a64_emit32(a, A64_OP_CBZ32 | a64_rd(rt));
    return off;
}

static inline uint32_t
a64_cbnz32_fwd(_PyJitAsm *a, int rt)
{
    uint32_t off = a->len;
    a64_emit32(a, A64_OP_CBNZ32 | a64_rd(rt));
    return off;
}

static inline uint32_t
a64_tbz_fwd(_PyJitAsm *a, int rt, int bit)
{
    assert(bit >= 0 && bit < 64);
    uint32_t off = a->len;
    uint32_t b5 = ((uint32_t)bit >> 5) & 1u;
    uint32_t b40 = (uint32_t)bit & 31u;
    a64_emit32(a, (b5 << 31) | A64_OP_TBZ | (b40 << 19) | a64_rd(rt));
    return off;
}

static inline uint32_t
a64_tbnz_fwd(_PyJitAsm *a, int rt, int bit)
{
    assert(bit >= 0 && bit < 64);
    uint32_t off = a->len;
    uint32_t b5 = ((uint32_t)bit >> 5) & 1u;
    uint32_t b40 = (uint32_t)bit & 31u;
    a64_emit32(a, (b5 << 31) | A64_OP_TBNZ | (b40 << 19) | a64_rd(rt));
    return off;
}

static inline void
a64_patch_fwd(_PyJitAsm *a, uint32_t off)
{
    if (a->failed) {
        return;
    }
    if (off > a->len || (a->len - off) < sizeof(uint32_t)) {
        assert(0 && "a64_patch_fwd offset out of bounds");
        _PyJitAsm_Error(a, "a64_patch_fwd offset out of bounds");
        return;
    }
    int64_t delta = (int64_t)a->len - (int64_t)off;
    if ((delta & 3) != 0) {
        assert(0 && "a64_patch_fwd unaligned branch delta");
        _PyJitAsm_Error(a, "a64_patch_fwd unaligned branch delta");
        return;
    }
    int64_t imm = delta >> 2;
    uint32_t insn = 0;
    memcpy(&insn, a->code + off, sizeof(insn));
    if ((insn & 0xFC000000u) == A64_OP_B) {
        if (imm < -(1LL << 25) || imm >= (1LL << 25)) {
            assert(0 && "a64_patch_fwd B displacement out of range");
            _PyJitAsm_Error(a, "a64_patch_fwd B displacement out of range");
            return;
        }
        insn = (insn & 0xFC000000u) | ((uint32_t)imm & 0x03FFFFFFu);
    }
    else if ((insn & 0x7E000000u) == A64_OP_TBZ) {
        /* TBZ / TBNZ (imm14 in bits 18..5). */
        if (imm < -(1LL << 13) || imm >= (1LL << 13)) {
            assert(0 && "a64_patch_fwd tbz14 displacement out of range");
            _PyJitAsm_Error(a, "a64_patch_fwd tbz14 displacement out of range");
            return;
        }
        insn = (insn & 0xFFF8001Fu) | (((uint32_t)imm & 0x3FFFu) << 5);
    }
    else {
        /* B.cond / CBZ / CBNZ (imm19 in bits 23..5). */
        if (imm < -(1LL << 18) || imm >= (1LL << 18)) {
            assert(0 && "a64_patch_fwd cond19 displacement out of range");
            _PyJitAsm_Error(a, "a64_patch_fwd cond19 displacement out of range");
            return;
        }
        insn = (insn & 0xFF00001Fu) | (((uint32_t)imm & 0x7FFFFu) << 5);
    }
    memcpy(a->code + off, &insn, sizeof(insn));
    _PyJitAsm_InvalidateCache(a);
}

/* Conditional branch on rt == 0 / rt != 0 to an arbitrary label (+-128 MiB
 * safe for cross-section hot->cold exits; single CBZ/CBNZ when branching to
 * an already-bound same-section backward label within +-1 MiB). */
static inline void
a64_cbz_label(_PyJitAsm *a, int rt, JitLabel label)
{
    _PyJitLabel lbl;
    if (_PyJitAsm_TryBoundLabel(a, label, &lbl) && lbl.is_cold == a->in_cold) {
        int64_t rel = (int64_t)lbl.off - (int64_t)_PyJitAsm_SectionLen(a);
        if ((rel & 3) == 0 && rel >= -(1LL << 20) && rel < (1LL << 20)) {
            _PyJitAsm_FixupKind(a, label, 0, _PyJIT_FIXUP_A64_COND19);
            a64_emit32(a, A64_OP_CBZ64 | a64_rd(rt));
            return;
        }
    }
    a64_emit32(a, A64_OP_CBNZ64 | (2u << 5) | a64_rd(rt));
    a64_b(a, label);
}

static inline void
a64_cbnz_label(_PyJitAsm *a, int rt, JitLabel label)
{
    _PyJitLabel lbl;
    if (_PyJitAsm_TryBoundLabel(a, label, &lbl) && lbl.is_cold == a->in_cold) {
        int64_t rel = (int64_t)lbl.off - (int64_t)_PyJitAsm_SectionLen(a);
        if ((rel & 3) == 0 && rel >= -(1LL << 20) && rel < (1LL << 20)) {
            _PyJitAsm_FixupKind(a, label, 0, _PyJIT_FIXUP_A64_COND19);
            a64_emit32(a, A64_OP_CBNZ64 | a64_rd(rt));
            return;
        }
    }
    a64_emit32(a, A64_OP_CBZ64 | (2u << 5) | a64_rd(rt));
    a64_b(a, label);
}

static inline void
a64_cbz32_label(_PyJitAsm *a, int rt, JitLabel label)
{
    a64_emit32(a, A64_OP_CBNZ32 | (2u << 5) | a64_rd(rt));
    a64_b(a, label);
}

static inline void
a64_cbnz32_label(_PyJitAsm *a, int rt, JitLabel label)
{
    a64_emit32(a, A64_OP_CBZ32 | (2u << 5) | a64_rd(rt));
    a64_b(a, label);
}

/* Single-bit test branch to arbitrary label (+-128 MiB safe via TBZ/TBNZ +2; B). */
static inline void
a64_tbz_label(_PyJitAsm *a, int rt, int bit, JitLabel label)
{
    assert(bit >= 0 && bit < 64);
    uint32_t b5 = ((uint32_t)bit >> 5) & 1u;
    uint32_t b40 = (uint32_t)bit & 31u;
    a64_emit32(a, (b5 << 31) | A64_OP_TBNZ | (b40 << 19) | (2u << 5) | a64_rd(rt));
    a64_b(a, label);
}

static inline void
a64_tbnz_label(_PyJitAsm *a, int rt, int bit, JitLabel label)
{
    assert(bit >= 0 && bit < 64);
    uint32_t b5 = ((uint32_t)bit >> 5) & 1u;
    uint32_t b40 = (uint32_t)bit & 31u;
    a64_emit32(a, (b5 << 31) | A64_OP_TBZ | (b40 << 19) | (2u << 5) | a64_rd(rt));
    a64_b(a, label);
}

/* Conditional branch to arbitrary label (hot or cold, +-128 MiB safe).
 * Emits: B.(!cc) +8; B label. */
static inline void
a64_b_cond(_PyJitAsm *a, int cc, JitLabel label)
{
    a64_emit32(a, A64_OP_B_COND | (2u << 5) | (uint32_t)((cc ^ 1) & 15));
    a64_b(a, label);
}

/* Conditional branch to arbitrary absolute target (reaches any 64-bit addr). */
static inline void
a64_b_cond_abs(_PyJitAsm *a, int cc, const void *target)
{
    uint32_t skip = a64_b_cond_fwd(a, a64_negate_cc(cc));
    a64_b_abs(a, target);
    a64_patch_fwd(a, skip);
}

/* Same-section conditional branch to an already-bound backward label (imm19
 * fast path when in range, else B.(!cc)+8; B label). */
static inline void
a64_b_cond_short(_PyJitAsm *a, int cc, JitLabel label)
{
    if (a->failed || !jit_label_is_valid(label) || label.id >= a->nlabels) {
        assert(a->failed && "invalid label passed to a64_b_cond_short");
        if (!a->failed) {
            _PyJitAsm_Error(a, "invalid label %d in a64_b_cond_short",
                            (int)label.id);
        }
        return;
    }
    _PyJitLabel lbl;
    if (_PyJitAsm_TryBoundLabel(a, label, &lbl) && lbl.is_cold == a->in_cold) {
        int64_t rel = (int64_t)lbl.off - (int64_t)_PyJitAsm_SectionLen(a);
        if ((rel & 3) == 0 && rel >= -(1LL << 20) && rel < (1LL << 20)) {
            _PyJitAsm_FixupKind(a, label, 0, _PyJIT_FIXUP_A64_COND19);
            a64_emit32(a, A64_OP_B_COND | (uint32_t)(cc & 15));
            return;
        }
    }
    a64_b_cond(a, cc, label);
}

/* Load PC-relative address of label into rd using ADRP + ADD (+-4 GiB). */
static inline void
a64_adrp_add_label(_PyJitAsm *a, int rd, JitLabel label)
{
    a64_mark_gpr(a, rd);
    _PyJitAsm_FixupKind(a, label, 0, _PyJIT_FIXUP_A64_ADRP_ADD);
    a64_emit32(a, A64_OP_ADRP | a64_rd(rd));
    a64_emit32(a, A64_OP_ADD_IMM64 | a64_rn(rd) | a64_rd(rd));
}

/* Zero contiguous 8-byte slots [start, end) at [base_reg + slots_off + s*8]
 * using 16B paired STP XZR, XZR stores (zero temp regs needed), with a 32B
 * loop for large ranges when base_reg does not alias scratch registers. */
static inline void
a64_emit_zero_slot_range(_PyJitAsm *a, int base_reg, int32_t slots_off,
                         int start, int end)
{
    int rem = end - start;
    if (rem <= 0) {
        return;
    }
    if (rem == 1) {
        a64_store(a, A64_ZR, base_reg, slots_off + start * 8, 8);
        return;
    }
    int base_is_scratch = (base_reg == A64_SCRATCH0 || base_reg == A64_SCRATCH1);
    if (rem <= 16 || base_is_scratch) {
        int cur = start;
        while (cur < end) {
            int chunk = end - cur;
            if (chunk > 64) {
                chunk = 64;
            }
            int32_t off0 = slots_off + cur * 8;
            int32_t off_last = slots_off + (cur + chunk - 2) * 8;
            int ptr = base_reg;
            int32_t base_adj = off0;
            if (chunk >= 2 &&
                ((off0 & 7) != 0 || off0 < -512 || off_last > 504))
            {
                ptr = (base_reg == A64_SCRATCH0) ? A64_SCRATCH1 : A64_SCRATCH0;
                a64_add_imm(a, ptr, base_reg, (int64_t)off0);
                base_adj = 0;
            }
            int s = 0;
            for (; s + 2 <= chunk; s += 2) {
                a64_stp64(a, A64_ZR, A64_ZR, ptr, base_adj + s * 8);
            }
            if (s < chunk) {
                a64_store(a, A64_ZR, ptr, base_adj + s * 8, 8);
            }
            cur += chunk;
        }
        return;
    }
    int cur = start;
    int end_slot = end;
    if (((end_slot - cur) & 1) != 0) {
        a64_store(a, A64_ZR, base_reg, slots_off + (end_slot - 1) * 8, 8);
        end_slot--;
    }
    if (((end_slot - cur) & 2) != 0) {
        int32_t off0 = slots_off + cur * 8;
        if ((off0 & 7) == 0 && off0 >= -512 && off0 <= 504) {
            a64_stp64(a, A64_ZR, A64_ZR, base_reg, off0);
        }
        else {
            a64_add_imm(a, A64_SCRATCH0, base_reg, (int64_t)off0);
            a64_stp64(a, A64_ZR, A64_ZR, A64_SCRATCH0, 0);
        }
        cur += 2;
    }
    a64_add_imm(a, A64_SCRATCH0, base_reg, (int64_t)(slots_off + cur * 8));
    a64_add_imm(a, A64_SCRATCH1, base_reg, (int64_t)(slots_off + end_slot * 8));
    JitLabel loop_lbl = _PyJitAsm_NewLabel(a);
    _PyJitAsm_BindLabel(a, loop_lbl);
    a64_stp64(a, A64_ZR, A64_ZR, A64_SCRATCH0, 0);
    a64_stp64(a, A64_ZR, A64_ZR, A64_SCRATCH0, 16);
    a64_add_imm12(a, A64_SCRATCH0, A64_SCRATCH0, 32, 0);
    a64_cmp_rr(a, A64_SCRATCH0, A64_SCRATCH1);
    a64_b_cond_short(a, A64_CC_CC, loop_lbl);
}

/* ---- Location-aware _PyJitCodegen * helpers ---- */

#define NO_INDEX (-1)

#ifdef Py_JIT_TARGET_API_TARGET_H

static inline _PyTraceCallArg
value_arg(_PyJitLoc loc)
{
    return (_PyTraceCallArg){_PyTRACE_SRC_VALUE, loc, 0};
}

static inline _PyJitLoc
gpr_loc(int reg)
{
    return _PyJitLoc_Reg(_PyJIT_GPR, reg);
}

static inline int
is_const(const _PyJitCodegen *c, _PyJitRef v)
{
    return c->ir->ins[v].op == _PyJIT_OP_core_Const;
}

static inline int
a64_is_const_zero(const _PyJitCodegen *c, _PyJitRef v)
{
    return c->ir->ins[v].op == _PyJIT_OP_core_Const &&
           _PyJitV_core_Const_of(c->ir, v).value == 0;
}

static inline int
use_gpr(_PyJitCodegen *c, _PyJitRef v, int scratch)
{
    _PyJitLoc l = c->cur[v];
    if (l.where == _PyJIT_LOC_GPR) {
        return l.reg;
    }
    if (l.where == _PyJIT_LOC_CONST) {
        uint64_t uval = c->consts[l.spill];
        int creg = _PyJitCodegen_LoopConstReg(c, uval);
        if (creg >= 0) {
            return creg;
        }
        a64_mov_imm(&c->a, scratch, (int64_t)uval);
        return scratch;
    }
    assert(l.where == _PyJIT_LOC_SPILL);
    int32_t disp = _PyJitCodegen_SpillDisp(c, l.spill);
    int cached = -1;
    int hit = _PyJitCodegen_LookupScratchSpill(
        c, disp, scratch, BIT(A64_SCRATCH0) | BIT(A64_SCRATCH1), &cached);
    if (hit == 1) {
        return cached;
    }
    if (hit == 2) {
        a64_mov_rr(&c->a, scratch, cached);
        _PyJitCodegen_RecordScratchSpill(c, disp, scratch);
        return scratch;
    }
    a64_load(&c->a, scratch, A64_SP, disp, 8, 0);
    _PyJitCodegen_RecordScratchSpill(c, disp, scratch);
    return scratch;
}

static inline int
use_xmm(_PyJitCodegen *c, _PyJitRef v, int scratch)
{
    _PyJitLoc l = c->cur[v];
    if (l.where == _PyJIT_LOC_FPR) {
        return l.reg;
    }
    if (l.where == _PyJIT_LOC_CONST) {
        a64_load_f64_const(c, scratch, l.spill);
        return scratch;
    }
    assert(l.where == _PyJIT_LOC_SPILL);
    a64_ldr_d(&c->a, scratch, A64_SP, _PyJitCodegen_SpillDisp(c, l.spill));
    return scratch;
}

static inline int
def_reg(_PyJitCodegen *c, _PyJitRef k)
{
    _PyJitLoc l = c->cur[k];
    if (l.where == _PyJIT_LOC_GPR || l.where == _PyJIT_LOC_FPR) {
        return l.reg;
    }
    return c->ir->ins[k].rep == _PyJIT_REP_F64 ? A64_FPR_SCRATCH0 : A64_SCRATCH0;
}

static inline void
def_done(_PyJitCodegen *c, _PyJitRef k, int reg)
{
    _PyJitLoc l = c->loc[k];
    if (l.where != _PyJIT_LOC_SPILL) {
        return;
    }
    int32_t disp = _PyJitCodegen_SpillDisp(c, l.spill);
    if (c->ir->ins[k].rep == _PyJIT_REP_F64) {
        a64_str_d(&c->a, reg, A64_SP, disp);
    }
    else {
        a64_store(&c->a, reg, A64_SP, disp, 8);
        _PyJitCodegen_RecordScratchSpill(c, disp, reg);
    }
}

#endif  /* Py_JIT_TARGET_API_TARGET_H */

#if defined(__GNUC__) || defined(__clang__)
#  pragma GCC poison _PyJitAsm_Byte _PyJitAsm_EmitByte
#endif

#endif  /* _PY_JIT_SUPPORTED */

#endif /* !Py_JIT_AARCH64_ASM_H */
