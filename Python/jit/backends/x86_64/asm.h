/*
 * Low-level typed x86-64 instruction encoder built over _PyJitAsm, consumed by
 * masm.{h,c}, trace.c, trace_lower.c, and method.c.
 *
 * Raw opcode bytes and ModRM/REX digits stay encapsulated here, and every
 * destination register write reports through X64_WROTE / X64_WROTE_X so
 * scratch/const-base tracking stays accurate. ABI tables, prologues, and
 * runtime patching live in masm.c, trace.c, and method.c.
 */

#ifndef Py_JIT_X64_ASM_H
#define Py_JIT_X64_ASM_H

#ifdef _PY_JIT_SUPPORTED

#include "jit_asm.h"

/* ---- Registers, condition codes, and typed opcode enums ---- */

enum {
    RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15
};
#define XMM_SCRATCH_A 14
#define XMM_SCRATCH_B 15

#define BIT(r) (1u << (r))
#define NO_INDEX (-1)

enum {
    CC_O, CC_NO, CC_B, CC_AE, CC_E, CC_NE, CC_BE, CC_A,
    CC_S, CC_NS, CC_P, CC_NP, CC_L, CC_GE, CC_LE, CC_G
};

typedef enum {
    X64_ALU_ADD,
    X64_ALU_OR,
    X64_ALU_AND,
    X64_ALU_SUB,
    X64_ALU_XOR,
    X64_ALU_CMP,
    X64_ALU_IMUL,
} X64AluOp;

typedef enum {
    X64_SHIFT_SHL,
    X64_SHIFT_SHR,
    X64_SHIFT_SAR,
} X64ShiftOp;

typedef enum {
    X64_SD_ADD,
    X64_SD_SUB,
    X64_SD_MUL,
    X64_SD_DIV,
} X64SdOp;

static inline int
x64_negate_cc(int cc)
{
    return cc ^ 1;
}

static inline int
x64_reverse_cc(int cc)
{
    switch (cc) {
        case CC_E:  return CC_E;
        case CC_NE: return CC_NE;
        case CC_L:  return CC_G;
        case CC_LE: return CC_GE;
        case CC_G:  return CC_L;
        case CC_GE: return CC_LE;
        case CC_B:  return CC_A;
        case CC_BE: return CC_AE;
        case CC_A:  return CC_B;
        case CC_AE: return CC_BE;
        default:    Py_UNREACHABLE();
    }
}

/* ---- Private low-level encoding primitives (do not call outside file) ---- */

/* Record register writes for debug row checking and invalidate the R10
 * constant-base cache whenever R10 is written. */
static inline void
x64_wrote(_PyJitAsm *a, int cls, int r)
{
    if (cls == 0 && r == R10) {
        a->target_cache.has_const_base = 0;
    }
    _PyJitAsm_RecordWrite(a, cls, r);
}
#define X64_WROTE(a, r)   x64_wrote((a), 0, (r))
#define X64_WROTE_X(a, x) x64_wrote((a), 1, (x))

static inline void
x64_rel32_to(_PyJitAsm *a, int label, uintptr_t target)
{
    _PyJitAsm_Fixup(a, label, target);
    _PyJitAsm_Emit32(a, 0);
}

static inline void
x64_cfi(_PyJitAsm *a, uint8_t op, uint8_t reg, uint32_t value)
{
    _PyJitAsm_Cfi(a, op, 0, reg, value);
}

/* REX prefix for ModRM reg=r, SIB index=x, r/m base=b.  byte_regs: an 8-bit
 * register 4..7 requires REX to address spl..dil instead of ah..bh. */
static inline void
x64_enc_rex(_PyJitAsm *a, int w, int r, int x, int b, int byte_regs)
{
    uint8_t v = 0x40 | (w ? 8 : 0) | ((r & 8) ? 4 : 0) | ((x & 8) ? 2 : 0) | ((b & 8) ? 1 : 0);
    if (v != 0x40 || byte_regs) {
        _PyJitAsm_Byte(a, v);
    }
}

/* Memory operand [base + index * scale + disp] with ModRM reg field reg. */
static inline void
x64_enc_mem(_PyJitAsm *a, int reg, int base, int index, int scale, int32_t disp)
{
    int mod = disp == 0 && (base & 7) != RBP ? 0 : disp == (int8_t)disp ? 1 : 2;
    if (index == NO_INDEX && (base & 7) != RSP) {
        _PyJitAsm_Byte(a, (uint8_t)((mod << 6) | ((reg & 7) << 3) | (base & 7)));
    }
    else {
        int ss = scale == 8 ? 3 : scale == 4 ? 2 : scale == 2 ? 1 : 0;
        int idx = index == NO_INDEX ? RSP : index;
        _PyJitAsm_Byte(a, (uint8_t)((mod << 6) | ((reg & 7) << 3) | 4));
        _PyJitAsm_Byte(a, (uint8_t)((ss << 6) | ((idx & 7) << 3) | (base & 7)));
    }
    if (mod == 1) {
        _PyJitAsm_Byte(a, (uint8_t)disp);
    }
    else if (mod == 2) {
        _PyJitAsm_Emit32(a, (uint32_t)disp);
    }
}

static inline void
x64_enc_modrm_rr(_PyJitAsm *a, int reg, int rm)
{
    _PyJitAsm_Byte(a, (uint8_t)(0xC0 | ((reg & 7) << 3) | (rm & 7)));
}

/* op r/m64, r64 */
static inline void
x64_enc_rr(_PyJitAsm *a, uint8_t opcode, int reg, int rm)
{
    if (opcode == 0x87) {
        X64_WROTE(a, reg);
    }
    if (opcode != 0x39 && opcode != 0x85) {
        X64_WROTE(a, rm);
    }
    x64_enc_rex(a, 1, reg, 0, rm, 0);
    _PyJitAsm_Byte(a, opcode);
    x64_enc_modrm_rr(a, reg, rm);
}

/* ALU r/m64, imm: digit 0 add, 1 or, 4 and, 5 sub, 6 xor, 7 cmp */
static inline void
x64_enc_alu_imm(_PyJitAsm *a, int digit, int dst, int32_t v)
{
    if (digit != 7) {
        X64_WROTE(a, dst);
    }
    x64_enc_rex(a, 1, 0, 0, dst, 0);
    if (v == (int8_t)v) {
        _PyJitAsm_Byte(a, 0x83);
        x64_enc_modrm_rr(a, digit, dst);
        _PyJitAsm_Byte(a, (uint8_t)v);
    }
    else {
        _PyJitAsm_Byte(a, 0x81);
        x64_enc_modrm_rr(a, digit, dst);
        _PyJitAsm_Emit32(a, (uint32_t)v);
    }
}

static inline void
x64_enc_alu_imm32(_PyJitAsm *a, int digit, int dst, int32_t v)
{
    if (digit != 7) {
        X64_WROTE(a, dst);
    }
    x64_enc_rex(a, 1, 0, 0, dst, 0);
    _PyJitAsm_Byte(a, 0x81);
    x64_enc_modrm_rr(a, digit, dst);
    _PyJitAsm_Emit32(a, (uint32_t)v);
}

static inline void
x64_enc_shift_imm(_PyJitAsm *a, int digit, int dst, int n)
{
    X64_WROTE(a, dst);
    x64_enc_rex(a, 1, 0, 0, dst, 0);
    _PyJitAsm_Byte(a, 0xC1);
    x64_enc_modrm_rr(a, digit, dst);
    _PyJitAsm_Byte(a, (uint8_t)n);
}

static inline void
x64_enc_shift_cl(_PyJitAsm *a, int digit, int dst)
{
    X64_WROTE(a, dst);
    x64_enc_rex(a, 1, 0, 0, dst, 0);
    _PyJitAsm_Byte(a, 0xD3);
    x64_enc_modrm_rr(a, digit, dst);
}

static inline void
x64_enc_inc_dec_mem(_PyJitAsm *a, int digit, int base, int32_t disp, int width)
{
    assert(width == 4 || width == 8);
    x64_enc_rex(a, width == 8, 0, 0, base, 0);
    _PyJitAsm_Byte(a, 0xFF);
    x64_enc_mem(a, digit, base, NO_INDEX, 1, disp);
}

static inline void
x64_enc_sse_rr(_PyJitAsm *a, uint8_t prefix, int w, uint8_t opcode, int reg, int rm)
{
    if (opcode == 0x7E) {
        X64_WROTE(a, rm);
    }
    else if (opcode != 0x2E) {
        X64_WROTE_X(a, reg);
    }
    _PyJitAsm_Byte(a, prefix);
    x64_enc_rex(a, w, reg, 0, rm, 0);
    _PyJitAsm_Byte(a, 0x0F);
    _PyJitAsm_Byte(a, opcode);
    x64_enc_modrm_rr(a, reg, rm);
}

static inline void
x64_enc_sse_mem(_PyJitAsm *a, uint8_t prefix, uint8_t opcode, int reg, int base, int32_t disp)
{
    if (opcode != 0x11) {
        X64_WROTE_X(a, reg);
    }
    _PyJitAsm_Byte(a, prefix);
    x64_enc_rex(a, 0, reg, 0, base, 0);
    _PyJitAsm_Byte(a, 0x0F);
    _PyJitAsm_Byte(a, opcode);
    x64_enc_mem(a, reg, base, NO_INDEX, 1, disp);
}

static inline void
x64_enc_sd_rip_label(_PyJitAsm *a, uint8_t opcode, int x, int label)
{
    X64_WROTE_X(a, x);
    _PyJitAsm_Byte(a, 0xF2);
    x64_enc_rex(a, 0, x, 0, 0, 0);
    _PyJitAsm_Byte(a, 0x0F);
    _PyJitAsm_Byte(a, opcode);
    _PyJitAsm_Byte(a, (uint8_t)(((x & 7) << 3) | 5));    // [rip + disp32]
    x64_rel32_to(a, label, 0);
}

/* ---- Typed x86-64 Data Movement & Memory ---- */

static inline void
x64_mov_rr(_PyJitAsm *a, int dst, int src)
{
    if (dst != src) {
        x64_enc_rr(a, 0x89, src, dst);
    }
}

/* mov dst32, src32 (zero-extends to 64-bit dst) */
static inline void
x64_mov_rr32(_PyJitAsm *a, int dst, int src)
{
    X64_WROTE(a, dst);
    x64_enc_rex(a, 0, src, 0, dst, 0);
    _PyJitAsm_Byte(a, 0x89);
    x64_enc_modrm_rr(a, src, dst);
}

/* xor dst32, src32 (zero-extends to 64-bit dst) */
static inline void
x64_xor_rr32(_PyJitAsm *a, int dst, int src)
{
    X64_WROTE(a, dst);
    x64_enc_rex(a, 0, src, 0, dst, 0);
    _PyJitAsm_Byte(a, 0x31);
    x64_enc_modrm_rr(a, src, dst);
}

/* movsxd dst64, src32 */
static inline void
x64_movsxd_rr(_PyJitAsm *a, int dst, int src)
{
    X64_WROTE(a, dst);
    x64_enc_rex(a, 1, dst, 0, src, 0);
    _PyJitAsm_Byte(a, 0x63);
    x64_enc_modrm_rr(a, dst, src);
}

/* movzx / movsx dst, src8/src16 */
static inline void
x64_mov_ext_rr(_PyJitAsm *a, int dst, int src, int width, int is_signed)
{
    assert(width == 1 || width == 2);
    X64_WROTE(a, dst);
    x64_enc_rex(a, is_signed, dst, 0, src, width == 1 && src >= 4);
    _PyJitAsm_Byte(a, 0x0F);
    _PyJitAsm_Byte(a, (uint8_t)((is_signed ? 0xBE : 0xB6) | (width == 2)));
    x64_enc_modrm_rr(a, dst, src);
}

static inline void
x64_mov_imm(_PyJitAsm *a, int dst, int64_t v)
{
    X64_WROTE(a, dst);
    if (v >= 0 && v <= UINT32_MAX) {
        x64_enc_rex(a, 0, 0, 0, dst, 0);
        _PyJitAsm_Byte(a, (uint8_t)(0xB8 | (dst & 7)));
        _PyJitAsm_Emit32(a, (uint32_t)v);
    }
    else if (v == (int32_t)v) {
        x64_enc_rex(a, 1, 0, 0, dst, 0);
        _PyJitAsm_Byte(a, 0xC7);
        x64_enc_modrm_rr(a, 0, dst);
        _PyJitAsm_Emit32(a, (uint32_t)(int32_t)v);
    }
    else {
        x64_enc_rex(a, 1, 0, 0, dst, 0);
        _PyJitAsm_Byte(a, (uint8_t)(0xB8 | (dst & 7)));
        _PyJitAsm_Emit64(a, (uint64_t)v);
    }
}

/* Load immediate into dst, using zero-idiom `xor r32, r32` when v == 0.
 * Clobbers EFLAGS when v == 0; callers with live flags must use x64_mov_imm. */
static inline void
x64_mov_imm_clobber_flags(_PyJitAsm *a, int dst, int64_t v)
{
    if (v == 0) {
        x64_xor_rr32(a, dst, dst);
        return;
    }
    x64_mov_imm(a, dst, v);
}

/* Load width bytes (1, 2, 4, 8) from [base + index*scale + disp] into dst. */
static inline void
x64_load(_PyJitAsm *a, int dst, int base, int index, int scale, int32_t disp,
         int width, int is_signed)
{
    X64_WROTE(a, dst);
    int x = index == NO_INDEX ? 0 : index;
    switch (width) {
        case 8:
            x64_enc_rex(a, 1, dst, x, base, 0);
            _PyJitAsm_Byte(a, 0x8B);
            break;
        case 4:
            if (is_signed) {
                x64_enc_rex(a, 1, dst, x, base, 0);
                _PyJitAsm_Byte(a, 0x63);
            }
            else {
                x64_enc_rex(a, 0, dst, x, base, 0);
                _PyJitAsm_Byte(a, 0x8B);
            }
            break;
        case 2:
        case 1:
            x64_enc_rex(a, is_signed, dst, x, base, 0);
            _PyJitAsm_Byte(a, 0x0F);
            _PyJitAsm_Byte(a, (uint8_t)((is_signed ? 0xBE : 0xB6) | (width == 2)));
            break;
        default:
            Py_UNREACHABLE();
    }
    x64_enc_mem(a, dst, base, index, scale, disp);
}

/* Prefetch cache line at [base + disp] into all cache levels (prefetcht0).
 * Architectural no-op on unmapped/NULL addresses; does not modify registers
 * or flags. */
static inline void
x64_prefetcht0(_PyJitAsm *a, int base, int32_t disp)
{
    x64_enc_rex(a, 0, 0, 0, base, 0);
    _PyJitAsm_Byte(a, 0x0F);
    _PyJitAsm_Byte(a, 0x18);
    x64_enc_mem(a, 1, base, NO_INDEX, 1, disp);
}

/* Store width bytes (1, 2, 4, 8) from src to [base + index*scale + disp]. */
static inline void
x64_store(_PyJitAsm *a, int src, int base, int index, int scale, int32_t disp,
          int width)
{
    int x = index == NO_INDEX ? 0 : index;
    if (width == 2) {
        _PyJitAsm_Byte(a, 0x66);
    }
    x64_enc_rex(a, width == 8, src, x, base, width == 1 && src >= 4);
    _PyJitAsm_Byte(a, width == 1 ? 0x88 : 0x89);
    x64_enc_mem(a, src, base, index, scale, disp);
}

/* mov [base + index*scale + disp], imm (width 1, 2, 4, or 8 sign-extended) */
static inline void
x64_store_imm32(_PyJitAsm *a, int32_t imm, int base, int index, int scale,
                int32_t disp, int width)
{
    int x = index == NO_INDEX ? 0 : index;
    if (width == 2) {
        _PyJitAsm_Byte(a, 0x66);
    }
    x64_enc_rex(a, width == 8, 0, x, base, 0);
    _PyJitAsm_Byte(a, width == 1 ? 0xC6 : 0xC7);
    x64_enc_mem(a, 0, base, index, scale, disp);
    if (width == 1) {
        _PyJitAsm_Byte(a, (uint8_t)imm);
    }
    else if (width == 2) {
        _PyJitAsm_Byte(a, (uint8_t)imm);
        _PyJitAsm_Byte(a, (uint8_t)((uint32_t)imm >> 8));
    }
    else {
        _PyJitAsm_Emit32(a, (uint32_t)imm);
    }
}

static inline void
x64_lea(_PyJitAsm *a, int dst, int base, int index, int scale, int32_t disp)
{
    X64_WROTE(a, dst);
    x64_enc_rex(a, 1, dst, index == NO_INDEX ? 0 : index, base, 0);
    _PyJitAsm_Byte(a, 0x8D);
    x64_enc_mem(a, dst, base, index, scale, disp);
}

/* lea dst, [rip + label] */
static inline void
x64_lea_rip_label(_PyJitAsm *a, int dst, int label)
{
    X64_WROTE(a, dst);
    x64_enc_rex(a, 1, dst, 0, 0, 0);
    _PyJitAsm_Byte(a, 0x8D);
    _PyJitAsm_Byte(a, (uint8_t)(((dst & 7) << 3) | 5));
    x64_rel32_to(a, label, 0);
}

/* mov dst64, fs:[disp32] */
static inline void
x64_mov_fs_load(_PyJitAsm *a, int dst, int32_t disp)
{
    X64_WROTE(a, dst);
    _PyJitAsm_Byte(a, 0x64);
    x64_enc_rex(a, 1, dst, 0, 0, 0);
    _PyJitAsm_Byte(a, 0x8B);
    _PyJitAsm_Byte(a, (uint8_t)(((dst & 7) << 3) | 4));
    _PyJitAsm_Byte(a, 0x25);
    _PyJitAsm_Emit32(a, (uint32_t)disp);
}

/* mov fs:[disp32], src64 */
static inline void
x64_mov_fs_store(_PyJitAsm *a, int src, int32_t disp)
{
    _PyJitAsm_Byte(a, 0x64);
    x64_enc_rex(a, 1, src, 0, 0, 0);
    _PyJitAsm_Byte(a, 0x89);
    _PyJitAsm_Byte(a, (uint8_t)(((src & 7) << 3) | 4));
    _PyJitAsm_Byte(a, 0x25);
    _PyJitAsm_Emit32(a, (uint32_t)disp);
}

static inline void
x64_push(_PyJitAsm *a, int r)
{
    x64_enc_rex(a, 0, 0, 0, r, 0);
    _PyJitAsm_Byte(a, (uint8_t)(0x50 | (r & 7)));
}

static inline void
x64_pop(_PyJitAsm *a, int r)
{
    X64_WROTE(a, r);
    x64_enc_rex(a, 0, 0, 0, r, 0);
    _PyJitAsm_Byte(a, (uint8_t)(0x58 | (r & 7)));
}

/* ---- Typed x86-64 GPR Arithmetic, Logic, Compare & Test ---- */

static inline void x64_add_rr(_PyJitAsm *a, int dst, int src)  { x64_enc_rr(a, 0x01, src, dst); }
static inline void x64_or_rr(_PyJitAsm *a, int dst, int src)   { x64_enc_rr(a, 0x09, src, dst); }
static inline void x64_and_rr(_PyJitAsm *a, int dst, int src)  { x64_enc_rr(a, 0x21, src, dst); }
static inline void x64_sub_rr(_PyJitAsm *a, int dst, int src)  { x64_enc_rr(a, 0x29, src, dst); }
static inline void x64_xor_rr(_PyJitAsm *a, int dst, int src)  { x64_enc_rr(a, 0x31, src, dst); }
static inline void x64_cmp_rr(_PyJitAsm *a, int lhs, int rhs)  { x64_enc_rr(a, 0x39, rhs, lhs); }
static inline void x64_test_rr(_PyJitAsm *a, int lhs, int rhs) { x64_enc_rr(a, 0x85, rhs, lhs); }

static inline void x64_add_imm(_PyJitAsm *a, int dst, int32_t v)   { x64_enc_alu_imm(a, 0, dst, v); }
static inline void x64_or_imm(_PyJitAsm *a, int dst, int32_t v)    { x64_enc_alu_imm(a, 1, dst, v); }
static inline void x64_and_imm(_PyJitAsm *a, int dst, int32_t v)   { x64_enc_alu_imm(a, 4, dst, v); }
static inline void x64_sub_imm(_PyJitAsm *a, int dst, int32_t v)   { x64_enc_alu_imm(a, 5, dst, v); }
static inline void x64_xor_imm(_PyJitAsm *a, int dst, int32_t v)   { x64_enc_alu_imm(a, 6, dst, v); }
static inline void x64_cmp_imm(_PyJitAsm *a, int dst, int32_t v)   { x64_enc_alu_imm(a, 7, dst, v); }

static inline void x64_add_imm32(_PyJitAsm *a, int dst, int32_t v) { x64_enc_alu_imm32(a, 0, dst, v); }
static inline void x64_sub_imm32(_PyJitAsm *a, int dst, int32_t v) { x64_enc_alu_imm32(a, 5, dst, v); }

static inline void
x64_enc_alu_imm64(_PyJitAsm *a, int digit, int dst, uint64_t v)
{
    if ((int64_t)v == (int32_t)(int64_t)v) {
        x64_enc_alu_imm(a, digit, dst, (int32_t)(int64_t)v);
        return;
    }
    static const uint8_t opcode[8] = {0x01, 0x09, 0, 0, 0x21, 0x29, 0x31, 0x39};
    x64_mov_imm(a, R11, (int64_t)v);
    x64_enc_rr(a, opcode[digit], R11, dst);
}

static inline void x64_add_imm64(_PyJitAsm *a, int dst, uint64_t v) { x64_enc_alu_imm64(a, 0, dst, v); }
static inline void x64_or_imm64(_PyJitAsm *a, int dst, uint64_t v)  { x64_enc_alu_imm64(a, 1, dst, v); }
static inline void x64_sub_imm64(_PyJitAsm *a, int dst, uint64_t v) { x64_enc_alu_imm64(a, 5, dst, v); }

/* and dst32, imm32 (zero-extends to 64-bit dst for non-negative imm32) */
static inline void
x64_and_imm32(_PyJitAsm *a, int dst, int32_t imm)
{
    X64_WROTE(a, dst);
    x64_enc_rex(a, 0, 0, 0, dst, 0);
    if (dst == RAX) {
        _PyJitAsm_Byte(a, 0x25);
    }
    else {
        _PyJitAsm_Byte(a, 0x81);
        x64_enc_modrm_rr(a, 4, dst);
    }
    _PyJitAsm_Emit32(a, (uint32_t)imm);
}

/* imul dst, src */
static inline void
x64_imul_rr(_PyJitAsm *a, int dst, int src)
{
    X64_WROTE(a, dst);
    x64_enc_rex(a, 1, dst, 0, src, 0);
    _PyJitAsm_Byte(a, 0x0F);
    _PyJitAsm_Byte(a, 0xAF);
    x64_enc_modrm_rr(a, dst, src);
}

/* imul dst64, src64, imm32 */
static inline void
x64_imul_rri(_PyJitAsm *a, int dst, int src, int32_t imm)
{
    X64_WROTE(a, dst);
    x64_enc_rex(a, 1, dst, 0, src, 0);
    if (imm == (int8_t)imm) {
        _PyJitAsm_Byte(a, 0x6B);
        x64_enc_modrm_rr(a, dst, src);
        _PyJitAsm_Byte(a, (uint8_t)imm);
    }
    else {
        _PyJitAsm_Byte(a, 0x69);
        x64_enc_modrm_rr(a, dst, src);
        _PyJitAsm_Emit32(a, (uint32_t)imm);
    }
}

/* Parameterized typed ALU operations for instruction selection. */
static inline void
x64_alu_rr(_PyJitAsm *a, X64AluOp op, int dst, int src)
{
    switch (op) {
        case X64_ALU_ADD:  x64_add_rr(a, dst, src);  return;
        case X64_ALU_OR:   x64_or_rr(a, dst, src);   return;
        case X64_ALU_AND:  x64_and_rr(a, dst, src);  return;
        case X64_ALU_SUB:  x64_sub_rr(a, dst, src);  return;
        case X64_ALU_XOR:  x64_xor_rr(a, dst, src);  return;
        case X64_ALU_CMP:  x64_cmp_rr(a, dst, src);  return;
        case X64_ALU_IMUL: x64_imul_rr(a, dst, src); return;
    }
    Py_UNREACHABLE();
}

static inline void
x64_alu_imm_op(_PyJitAsm *a, X64AluOp op, int dst, int32_t imm)
{
    switch (op) {
        case X64_ALU_ADD: x64_add_imm(a, dst, imm); return;
        case X64_ALU_OR:  x64_or_imm(a, dst, imm);  return;
        case X64_ALU_AND:
            if (imm >= 128) {
                x64_and_imm32(a, dst, imm);
            }
            else {
                x64_and_imm(a, dst, imm);
            }
            return;
        case X64_ALU_SUB: x64_sub_imm(a, dst, imm); return;
        case X64_ALU_XOR: x64_xor_imm(a, dst, imm); return;
        case X64_ALU_CMP: x64_cmp_imm(a, dst, imm); return;
        case X64_ALU_IMUL:
            Py_UNREACHABLE();
    }
    Py_UNREACHABLE();
}

/* op dst64, [base + disp] */
static inline void
x64_alu_rm_mem(_PyJitAsm *a, X64AluOp op, int dst, int base, int32_t disp)
{
    uint8_t opcode;
    switch (op) {
        case X64_ALU_ADD:  opcode = 0x03; break;
        case X64_ALU_OR:   opcode = 0x0B; break;
        case X64_ALU_AND:  opcode = 0x23; break;
        case X64_ALU_SUB:  opcode = 0x2B; break;
        case X64_ALU_XOR:  opcode = 0x33; break;
        case X64_ALU_CMP:  opcode = 0x3B; break;
        case X64_ALU_IMUL: opcode = 0xAF; break;
        default:           Py_UNREACHABLE();
    }
    if (op != X64_ALU_CMP) {
        X64_WROTE(a, dst);
    }
    x64_enc_rex(a, 1, dst, 0, base, 0);
    if (op == X64_ALU_IMUL) {
        _PyJitAsm_Byte(a, 0x0F);
    }
    _PyJitAsm_Byte(a, opcode);
    x64_enc_mem(a, dst, base, NO_INDEX, 1, disp);
}

/* cmp reg64, [base + disp] */
static inline void
x64_cmp_r_mem(_PyJitAsm *a, int reg, int base, int32_t disp)
{
    x64_alu_rm_mem(a, X64_ALU_CMP, reg, base, disp);
}

/* cmp word r, 64-bit constant w (direct imm32 when sign-extendable, else r11) */
static inline void
x64_cmp_word(_PyJitAsm *a, int r, uint64_t w)
{
    if ((int64_t)w == (int32_t)(int64_t)w) {
        x64_cmp_imm(a, r, (int32_t)(int64_t)w);
        return;
    }
    x64_mov_imm(a, R11, (int64_t)w);
    x64_cmp_rr(a, r, R11);
}

/* cmp r32/r64, imm */
static inline void
x64_cmp_r_imm(_PyJitAsm *a, int r, int width, int32_t imm)
{
    assert(width == 4 || width == 8);
    x64_enc_rex(a, width == 8, 0, 0, r, 0);
    if (imm == (int8_t)imm) {
        _PyJitAsm_Byte(a, 0x83);
        x64_enc_modrm_rr(a, 7, r);
        _PyJitAsm_Byte(a, (uint8_t)imm);
    }
    else {
        _PyJitAsm_Byte(a, 0x81);
        x64_enc_modrm_rr(a, 7, r);
        _PyJitAsm_Emit32(a, (uint32_t)imm);
    }
}

/* cmp byte [base + disp], imm8 */
static inline void
x64_cmp_mem8_imm(_PyJitAsm *a, int base, int32_t disp, int8_t imm)
{
    x64_enc_rex(a, 0, 0, 0, base, 0);
    _PyJitAsm_Byte(a, 0x80);
    x64_enc_mem(a, 7, base, NO_INDEX, 1, disp);
    _PyJitAsm_Byte(a, (uint8_t)imm);
}

/* cmp qword [base + disp], imm8 */
static inline void
x64_cmp_mem64_imm8(_PyJitAsm *a, int base, int32_t disp, int8_t imm)
{
    x64_enc_rex(a, 1, 0, 0, base, 0);
    _PyJitAsm_Byte(a, 0x83);
    x64_enc_mem(a, 7, base, NO_INDEX, 1, disp);
    _PyJitAsm_Byte(a, (uint8_t)imm);
}

/* cmp [base + index*scale + disp], imm (width 1, 2, 4, or 8 sign-extended) */
static inline void
x64_cmp_mem_imm(_PyJitAsm *a, int base, int index, int scale, int32_t disp,
                int width, int32_t imm)
{
    int x = index == NO_INDEX ? 0 : index;
    if (width == 1) {
        x64_enc_rex(a, 0, 0, x, base, 0);
        _PyJitAsm_Byte(a, 0x80);
        x64_enc_mem(a, 7, base, index, scale, disp);
        _PyJitAsm_Byte(a, (uint8_t)imm);
        return;
    }
    if (width == 2) {
        _PyJitAsm_Byte(a, 0x66);
        x64_enc_rex(a, 0, 0, x, base, 0);
        if (imm == (int8_t)imm) {
            _PyJitAsm_Byte(a, 0x83);
            x64_enc_mem(a, 7, base, index, scale, disp);
            _PyJitAsm_Byte(a, (uint8_t)imm);
        }
        else {
            _PyJitAsm_Byte(a, 0x81);
            x64_enc_mem(a, 7, base, index, scale, disp);
            _PyJitAsm_Byte(a, (uint8_t)imm);
            _PyJitAsm_Byte(a, (uint8_t)((uint32_t)imm >> 8));
        }
        return;
    }
    assert(width == 4 || width == 8);
    x64_enc_rex(a, width == 8, 0, x, base, 0);
    if (imm == (int8_t)imm) {
        _PyJitAsm_Byte(a, 0x83);
        x64_enc_mem(a, 7, base, index, scale, disp);
        _PyJitAsm_Byte(a, (uint8_t)imm);
    }
    else {
        _PyJitAsm_Byte(a, 0x81);
        x64_enc_mem(a, 7, base, index, scale, disp);
        _PyJitAsm_Emit32(a, (uint32_t)imm);
    }
}

/* test r, imm32 (shortest valid encoding for 8/32/64-bit imm) */
static inline void
x64_test_imm32(_PyJitAsm *a, int r, int32_t imm)
{
    if (imm >= 0 && imm <= 0xFF) {
        if (r == RAX) {
            _PyJitAsm_Byte(a, 0xA8);
            _PyJitAsm_Byte(a, (uint8_t)imm);
        }
        else {
            x64_enc_rex(a, 0, 0, 0, r, r >= 4);
            _PyJitAsm_Byte(a, 0xF6);
            x64_enc_modrm_rr(a, 0, r);
            _PyJitAsm_Byte(a, (uint8_t)imm);
        }
        return;
    }
    if (imm >= 0) {
        x64_enc_rex(a, 0, 0, 0, r, 0);
        if (r == RAX) {
            _PyJitAsm_Byte(a, 0xA9);
        }
        else {
            _PyJitAsm_Byte(a, 0xF7);
            x64_enc_modrm_rr(a, 0, r);
        }
        _PyJitAsm_Emit32(a, (uint32_t)imm);
        return;
    }
    x64_enc_rex(a, 1, 0, 0, r, 0);
    _PyJitAsm_Byte(a, 0xF7);
    x64_enc_modrm_rr(a, 0, r);
    _PyJitAsm_Emit32(a, (uint32_t)imm);
}

/* test r8, r8 */
static inline void
x64_test_r8(_PyJitAsm *a, int r)
{
    x64_enc_rex(a, 0, r, 0, r, r >= 4);
    _PyJitAsm_Byte(a, 0x84);
    x64_enc_modrm_rr(a, r, r);
}

/* test r, r at width bytes (1, 2, 4, or 8) */
static inline void
x64_test_r_width(_PyJitAsm *a, int r, int width)
{
    if (width == 2) {
        _PyJitAsm_Byte(a, 0x66);
    }
    x64_enc_rex(a, width == 8, r, 0, r, width == 1 && r >= 4);
    _PyJitAsm_Byte(a, width == 1 ? 0x84 : 0x85);
    x64_enc_modrm_rr(a, r, r);
}

/* test byte [base + disp], imm8 */
static inline void
x64_test_mem8_imm(_PyJitAsm *a, int base, int32_t disp, uint8_t mask)
{
    x64_enc_rex(a, 0, 0, 0, base, 0);
    _PyJitAsm_Byte(a, 0xF6);
    x64_enc_mem(a, 0, base, NO_INDEX, 1, disp);
    _PyJitAsm_Byte(a, mask);
}

/* test qword [base + disp], imm32 */
static inline void
x64_test_mem64_imm32(_PyJitAsm *a, int base, int32_t disp, int32_t imm)
{
    x64_enc_rex(a, 1, 0, 0, base, 0);
    _PyJitAsm_Byte(a, 0xF7);
    x64_enc_mem(a, 0, base, NO_INDEX, 1, disp);
    _PyJitAsm_Emit32(a, (uint32_t)imm);
}

/* test qword [rip + label], reg (7 bytes, 0 scratch regs clobbered) */
static inline void
x64_test_r64_rip_label(_PyJitAsm *a, int reg, int label)
{
    x64_enc_rex(a, 1, reg, 0, 0, 0);
    _PyJitAsm_Byte(a, 0x85);
    _PyJitAsm_Byte(a, (uint8_t)(((reg & 7) << 3) | 5));
    x64_rel32_to(a, label, 0);
}

/* ALU reg, qword [rip + label] (7 bytes, 0 scratch regs clobbered):
 * add=0x03, or=0x0B, sub=0x2B, cmp=0x3B */
static inline void
x64_alu_r64_rip_label(_PyJitAsm *a, uint8_t opcode, int reg, int label)
{
    if (opcode != 0x3B) {
        X64_WROTE(a, reg);
    }
    x64_enc_rex(a, 1, reg, 0, 0, 0);
    _PyJitAsm_Byte(a, opcode);
    _PyJitAsm_Byte(a, (uint8_t)(((reg & 7) << 3) | 5));
    x64_rel32_to(a, label, 0);
}

static inline void x64_add_r64_rip_label(_PyJitAsm *a, int reg, int label) { x64_alu_r64_rip_label(a, 0x03, reg, label); }
static inline void x64_or_r64_rip_label(_PyJitAsm *a, int reg, int label)  { x64_alu_r64_rip_label(a, 0x0B, reg, label); }
static inline void x64_sub_r64_rip_label(_PyJitAsm *a, int reg, int label) { x64_alu_r64_rip_label(a, 0x2B, reg, label); }
static inline void x64_cmp_r64_rip_label(_PyJitAsm *a, int reg, int label) { x64_alu_r64_rip_label(a, 0x3B, reg, label); }

/* or qword [base + disp], imm8 (used for stack guard-page probing) */
static inline void
x64_or_mem64_imm8(_PyJitAsm *a, int base, int32_t disp, int8_t imm)
{
    x64_enc_rex(a, 1, 0, 0, base, 0);
    _PyJitAsm_Byte(a, 0x83);
    x64_enc_mem(a, 1, base, NO_INDEX, 1, disp);
    _PyJitAsm_Byte(a, (uint8_t)imm);
}

/* not r64 */
static inline void
x64_not_r(_PyJitAsm *a, int r)
{
    X64_WROTE(a, r);
    x64_enc_rex(a, 1, 0, 0, r, 0);
    _PyJitAsm_Byte(a, 0xF7);
    x64_enc_modrm_rr(a, 2, r);
}

/* neg r64 */
static inline void
x64_neg_r(_PyJitAsm *a, int r)
{
    X64_WROTE(a, r);
    x64_enc_rex(a, 1, 0, 0, r, 0);
    _PyJitAsm_Byte(a, 0xF7);
    x64_enc_modrm_rr(a, 3, r);
}

/* cqo (sign-extend rax into rdx:rax) */
static inline void
x64_cqo(_PyJitAsm *a)
{
    X64_WROTE(a, RDX);
    _PyJitAsm_Byte(a, 0x48);
    _PyJitAsm_Byte(a, 0x99);
}

/* idiv r64 (divides rdx:rax by r -> quotient rax, remainder rdx) */
static inline void
x64_idiv_r(_PyJitAsm *a, int r)
{
    X64_WROTE(a, RAX);
    X64_WROTE(a, RDX);
    x64_enc_rex(a, 1, 0, 0, r, 0);
    _PyJitAsm_Byte(a, 0xF7);
    x64_enc_modrm_rr(a, 7, r);
}

/* ---- Typed x86-64 Shifts & Memory Inc/Dec ---- */

static inline void x64_shl_imm(_PyJitAsm *a, int dst, int n) { x64_enc_shift_imm(a, 4, dst, n); }
static inline void x64_shr_imm(_PyJitAsm *a, int dst, int n) { x64_enc_shift_imm(a, 5, dst, n); }
static inline void x64_sar_imm(_PyJitAsm *a, int dst, int n) { x64_enc_shift_imm(a, 7, dst, n); }

static inline void x64_shl_cl(_PyJitAsm *a, int dst) { x64_enc_shift_cl(a, 4, dst); }
static inline void x64_shr_cl(_PyJitAsm *a, int dst) { x64_enc_shift_cl(a, 5, dst); }
static inline void x64_sar_cl(_PyJitAsm *a, int dst) { x64_enc_shift_cl(a, 7, dst); }

static inline void
x64_shift_imm_op(_PyJitAsm *a, X64ShiftOp op, int dst, int n)
{
    switch (op) {
        case X64_SHIFT_SHL: x64_shl_imm(a, dst, n); return;
        case X64_SHIFT_SHR: x64_shr_imm(a, dst, n); return;
        case X64_SHIFT_SAR: x64_sar_imm(a, dst, n); return;
    }
    Py_UNREACHABLE();
}

static inline void
x64_shift_cl_op(_PyJitAsm *a, X64ShiftOp op, int dst)
{
    switch (op) {
        case X64_SHIFT_SHL: x64_shl_cl(a, dst); return;
        case X64_SHIFT_SHR: x64_shr_cl(a, dst); return;
        case X64_SHIFT_SAR: x64_sar_cl(a, dst); return;
    }
    Py_UNREACHABLE();
}

static inline void x64_inc_mem(_PyJitAsm *a, int base, int32_t disp, int width) { x64_enc_inc_dec_mem(a, 0, base, disp, width); }
static inline void x64_dec_mem(_PyJitAsm *a, int base, int32_t disp, int width) { x64_enc_inc_dec_mem(a, 1, base, disp, width); }
static inline void x64_inc_mem32(_PyJitAsm *a, int base, int32_t disp) { x64_enc_inc_dec_mem(a, 0, base, disp, 4); }
static inline void x64_dec_mem32(_PyJitAsm *a, int base, int32_t disp) { x64_enc_inc_dec_mem(a, 1, base, disp, 4); }
static inline void x64_inc_mem64(_PyJitAsm *a, int base, int32_t disp) { x64_enc_inc_dec_mem(a, 0, base, disp, 8); }
static inline void x64_dec_mem64(_PyJitAsm *a, int base, int32_t disp) { x64_enc_inc_dec_mem(a, 1, base, disp, 8); }

/* inc dword [rip + target] */
static inline void
x64_inc_rip_mem32(_PyJitAsm *a, const void *target)
{
    _PyJitAsm_Byte(a, 0xFF);
    _PyJitAsm_Byte(a, 0x05);
    x64_rel32_to(a, -1, (uintptr_t)target);
}

/* ---- Typed x86-64 Conditionals, Branches & Control ---- */

static inline void
x64_cmov(_PyJitAsm *a, int cc, int dst, int src)
{
    X64_WROTE(a, dst);
    x64_enc_rex(a, 1, dst, 0, src, 0);
    _PyJitAsm_Byte(a, 0x0F);
    _PyJitAsm_Byte(a, (uint8_t)(0x40 | cc));
    x64_enc_modrm_rr(a, dst, src);
}

static inline void
x64_setcc(_PyJitAsm *a, int cc, int dst)
{
    X64_WROTE(a, dst);
    x64_enc_rex(a, 0, 0, 0, dst, dst >= 4);
    _PyJitAsm_Byte(a, 0x0F);
    _PyJitAsm_Byte(a, (uint8_t)(0x90 | cc));
    x64_enc_modrm_rr(a, 0, dst);
    /* movzx dst32, dst8 */
    x64_enc_rex(a, 0, dst, 0, dst, dst >= 4);
    _PyJitAsm_Byte(a, 0x0F);
    _PyJitAsm_Byte(a, 0xB6);
    x64_enc_modrm_rr(a, dst, dst);
}

/* setcc dst8 (low byte only, does not zero-extend) */
static inline void
x64_setcc_byte(_PyJitAsm *a, int cc, int dst)
{
    X64_WROTE(a, dst);
    x64_enc_rex(a, 0, 0, 0, dst, dst >= 4);
    _PyJitAsm_Byte(a, 0x0F);
    _PyJitAsm_Byte(a, (uint8_t)(0x90 | cc));
    x64_enc_modrm_rr(a, 0, dst);
}

static inline void
x64_jcc(_PyJitAsm *a, int cc, int label)
{
    _PyJitAsm_Byte(a, 0x0F);
    _PyJitAsm_Byte(a, (uint8_t)(0x80 | cc));
    x64_rel32_to(a, label, 0);
}

static inline void
x64_jmp(_PyJitAsm *a, int label)
{
    _PyJitAsm_Byte(a, 0xE9);
    x64_rel32_to(a, label, 0);
}

/* Short forward jumps (rel8) patched in-place before cross-op labels. */
static inline uint32_t
x64_jcc_short_fwd(_PyJitAsm *a, int cc)
{
    _PyJitAsm_Byte(a, (uint8_t)(0x70 | cc));
    uint32_t at = a->len;
    _PyJitAsm_Byte(a, 0);
    return at;
}

static inline uint32_t
x64_jmp_short_fwd(_PyJitAsm *a)
{
    _PyJitAsm_Byte(a, 0xEB);
    uint32_t at = a->len;
    _PyJitAsm_Byte(a, 0);
    return at;
}

static inline void
x64_patch_short_fwd(_PyJitAsm *a, uint32_t at)
{
    if (a->failed) {
        return;
    }
    int64_t rel = (int64_t)a->len - (int64_t)(at + 1);
    assert(rel >= -128 && rel <= 127);
    if (rel < -128 || rel > 127) {
        _PyJitAsm_Error(a, "short forward jump out of rel8 range (%lld)",
                        (long long)rel);
        return;
    }
    a->code[at] = (uint8_t)(int8_t)rel;
}

/* Intra-unit 5-byte relative call to an assembler label. */
static inline void
x64_call_rel32_label(_PyJitAsm *a, int label)
{
    a->target_cache.has_const_base = 0;
    _PyJitAsm_Byte(a, 0xE8);
    x64_rel32_to(a, label, 0);
}

static inline void
x64_call_abs(_PyJitAsm *a, const void *target)
{
    a->target_cache.has_const_base = 0;
    _PyJitAsm_Byte(a, 0xE8);
    x64_rel32_to(a, -1, (uintptr_t)target);
}

/* Indirect call through a 64-bit GPR: call r64 (FF /2). */
static inline void
x64_call_r64(_PyJitAsm *a, int r)
{
    a->target_cache.has_const_base = 0;
    x64_enc_rex(a, 0, 0, 0, r, 0);
    _PyJitAsm_Byte(a, 0xFF);
    x64_enc_modrm_rr(a, 2, r);
}

static inline void
x64_jmp_abs(_PyJitAsm *a, const void *target)
{
    _PyJitAsm_Byte(a, 0xE9);
    x64_rel32_to(a, -1, (uintptr_t)target);
}

/* Emit jmp rel32 to target and return the byte offset of the rel32 field. */
static inline uint32_t
x64_jmp_abs_site(_PyJitAsm *a, const void *target)
{
    _PyJitAsm_Byte(a, 0xE9);
    uint32_t off = a->len;
    x64_rel32_to(a, -1, (uintptr_t)target);
    return off;
}

static inline void
x64_jcc_abs(_PyJitAsm *a, int cc, const void *target)
{
    _PyJitAsm_Byte(a, 0x0F);
    _PyJitAsm_Byte(a, (uint8_t)(0x80 | cc));
    x64_rel32_to(a, -1, (uintptr_t)target);
}

static inline void
x64_jmp_reg(_PyJitAsm *a, int reg)
{
    x64_enc_rex(a, 0, 0, 0, reg, 0);
    _PyJitAsm_Byte(a, 0xFF);
    x64_enc_modrm_rr(a, 4, reg);
}

static inline void
x64_jmp_mem(_PyJitAsm *a, int base, int index, int scale, int32_t disp)
{
    x64_enc_rex(a, 0, 0, index == NO_INDEX ? 0 : index, base, 0);
    _PyJitAsm_Byte(a, 0xFF);
    x64_enc_mem(a, 4, base, index, scale, disp);
}

static inline void
x64_endbr64(_PyJitAsm *a)
{
    static const uint8_t seq[4] = {0xF3, 0x0F, 0x1E, 0xFA};
    _PyJitAsm_Bytes(a, seq, sizeof(seq));
}

static inline void
x64_nop1(_PyJitAsm *a)
{
    _PyJitAsm_Byte(a, 0x90);
}

static inline void
x64_nop5(_PyJitAsm *a)
{
    static const uint8_t seq[5] = {0x0F, 0x1F, 0x44, 0x00, 0x00};
    _PyJitAsm_Bytes(a, seq, sizeof(seq));
}

static inline void
x64_int3(_PyJitAsm *a)
{
    _PyJitAsm_Byte(a, 0xCC);
}

static inline void
x64_ret(_PyJitAsm *a)
{
    _PyJitAsm_Byte(a, 0xC3);
}

/* ---- Typed x86-64 SSE / Double Instructions ---- */

static inline void
x64_movsd_load(_PyJitAsm *a, int dst_xmm, int base, int32_t disp)
{
    x64_enc_sse_mem(a, 0xF2, 0x10, dst_xmm, base, disp);
}

static inline void
x64_movsd_store(_PyJitAsm *a, int src_xmm, int base, int32_t disp)
{
    x64_enc_sse_mem(a, 0xF2, 0x11, src_xmm, base, disp);
}

static inline void
x64_movupd_store(_PyJitAsm *a, int src_xmm, int base, int32_t disp)
{
    x64_enc_sse_mem(a, 0x66, 0x11, src_xmm, base, disp);
}

static inline void
x64_movsd_rr(_PyJitAsm *a, int dst_xmm, int src_xmm)
{
    if (dst_xmm != src_xmm) {
        x64_enc_sse_rr(a, 0xF2, 0, 0x10, dst_xmm, src_xmm);
    }
}

static inline void
x64_movsd_rip_label(_PyJitAsm *a, int dst_xmm, int label)
{
    x64_enc_sd_rip_label(a, 0x10, dst_xmm, label);
}

/* movq xmm, r64 */
static inline void
x64_movq_to_xmm(_PyJitAsm *a, int x, int r)
{
    x64_enc_sse_rr(a, 0x66, 1, 0x6E, x, r);
}

/* movq r64, xmm */
static inline void
x64_movq_from_xmm(_PyJitAsm *a, int r, int x)
{
    x64_enc_sse_rr(a, 0x66, 1, 0x7E, x, r);
}

/* cvtsi2sd xmm, r64 */
static inline void
x64_cvtsi2sd_rr(_PyJitAsm *a, int dst_xmm, int src_gpr)
{
    x64_enc_sse_rr(a, 0xF2, 1, 0x2A, dst_xmm, src_gpr);
}

/* cvttsd2si r64, xmm (F2 REX.W 0F 2C /r) */
static inline void
x64_cvttsd2si_rr(_PyJitAsm *a, int dst_gpr, int src_xmm)
{
    X64_WROTE(a, dst_gpr);
    _PyJitAsm_Byte(a, 0xF2);
    x64_enc_rex(a, 1, dst_gpr, 0, src_xmm, 0);
    _PyJitAsm_Byte(a, 0x0F);
    _PyJitAsm_Byte(a, 0x2C);
    x64_enc_modrm_rr(a, dst_gpr, src_xmm);
}

/* SSE4.1 roundsd rounding modes (bit 3 = suppress precision exception) */
enum {
    X64_ROUNDSD_FLOOR = 0x09,
    X64_ROUNDSD_CEIL  = 0x0A,
    X64_ROUNDSD_TRUNC = 0x0B,
};

/* roundsd dst_xmm, src_xmm, imm8 (SSE4.1: 66 [REX] 0F 3A 0B /r ib) */
static inline void
x64_roundsd_rri(_PyJitAsm *a, int dst_xmm, int src_xmm, uint8_t imm8)
{
    X64_WROTE_X(a, dst_xmm);
    _PyJitAsm_Byte(a, 0x66);
    x64_enc_rex(a, 0, dst_xmm, 0, src_xmm, 0);
    _PyJitAsm_Byte(a, 0x0F);
    _PyJitAsm_Byte(a, 0x3A);
    _PyJitAsm_Byte(a, 0x0B);
    x64_enc_modrm_rr(a, dst_xmm, src_xmm);
    _PyJitAsm_Byte(a, imm8);
}

/* ucomisd lhs_xmm, rhs_xmm */
static inline void
x64_ucomisd_rr(_PyJitAsm *a, int lhs_xmm, int rhs_xmm)
{
    x64_enc_sse_rr(a, 0x66, 0, 0x2E, lhs_xmm, rhs_xmm);
}

/* xorpd dst_xmm, src_xmm */
static inline void
x64_xorpd_rr(_PyJitAsm *a, int dst_xmm, int src_xmm)
{
    x64_enc_sse_rr(a, 0x66, 0, 0x57, dst_xmm, src_xmm);
}

/* sqrtsd dst_xmm, src_xmm */
static inline void
x64_sqrtsd_rr(_PyJitAsm *a, int dst_xmm, int src_xmm)
{
    x64_enc_sse_rr(a, 0xF2, 0, 0x51, dst_xmm, src_xmm);
}

static inline uint8_t
x64_enc_sd_opcode(X64SdOp op)
{
    switch (op) {
        case X64_SD_ADD: return 0x58;
        case X64_SD_MUL: return 0x59;
        case X64_SD_SUB: return 0x5C;
        case X64_SD_DIV: return 0x5E;
    }
    Py_UNREACHABLE();
}

static inline void
x64_sd_rr(_PyJitAsm *a, X64SdOp op, int dst_xmm, int src_xmm)
{
    x64_enc_sse_rr(a, 0xF2, 0, x64_enc_sd_opcode(op), dst_xmm, src_xmm);
}

static inline void
x64_sd_mem(_PyJitAsm *a, X64SdOp op, int dst_xmm, int base, int32_t disp)
{
    x64_enc_sse_mem(a, 0xF2, x64_enc_sd_opcode(op), dst_xmm, base, disp);
}

static inline void
x64_sd_rip_label(_PyJitAsm *a, X64SdOp op, int dst_xmm, int label)
{
    x64_enc_sd_rip_label(a, x64_enc_sd_opcode(op), dst_xmm, label);
}

/* Zero contiguous 8-byte slots [start, end) at [base_reg + slots_off + s*8]
 * using a direct imm32 store for a singleton, unrolled 16B movupd stores
 * (with an overlapping final movupd for odd lengths) for up to 16 slots or
 * when base_reg aliases R10/R11, and a 32B/iter loop for larger ranges. */
static inline void
x64_emit_zero_slot_range(_PyJitAsm *a, int base_reg, int32_t slots_off,
                         int start, int end, int r10_is_end,
                         int *xorpd_emitted)
{
    int rem = end - start;
    if (rem <= 0) {
        return;
    }
    if (rem == 1) {
        x64_store_imm32(a, 0, base_reg, NO_INDEX, 1,
                        slots_off + start * 8, 8);
        return;
    }
    if (!*xorpd_emitted) {
        x64_xorpd_rr(a, XMM_SCRATCH_A, XMM_SCRATCH_A);
        *xorpd_emitted = 1;
    }
    if (rem <= 16 || base_reg == R10 || base_reg == R11) {
        for (int s = start; s + 2 <= end; s += 2) {
            x64_movupd_store(a, XMM_SCRATCH_A, base_reg,
                             slots_off + s * 8);
        }
        if ((rem & 1) != 0) {
            x64_movupd_store(a, XMM_SCRATCH_A, base_reg,
                             slots_off + (end - 2) * 8);
        }
        return;
    }
    int cur = start;
    int end_slot = end;
    if (((end_slot - cur) & 1) != 0) {
        x64_movsd_store(a, XMM_SCRATCH_A, base_reg,
                        slots_off + (end_slot - 1) * 8);
        end_slot--;
    }
    if (((end_slot - cur) & 2) != 0) {
        x64_movupd_store(a, XMM_SCRATCH_A, base_reg,
                         slots_off + cur * 8);
        cur += 2;
    }
    x64_lea(a, R11, base_reg, NO_INDEX, 1, slots_off + cur * 8);
    if (r10_is_end && end_slot == end) {
        /* R10 already holds base_reg + slots_off + end * 8. */
    }
    else if (r10_is_end && end_slot < end) {
        x64_sub_imm(a, R10, (int32_t)((end - end_slot) * 8));
    }
    else {
        x64_lea(a, R10, base_reg, NO_INDEX, 1, slots_off + end_slot * 8);
    }
    int loop_lbl = _PyJitAsm_Label(a);
    _PyJitAsm_Bind(a, loop_lbl);
    x64_movupd_store(a, XMM_SCRATCH_A, R11, 0);
    x64_movupd_store(a, XMM_SCRATCH_A, R11, 16);
    x64_add_imm(a, R11, 32);
    x64_cmp_rr(a, R11, R10);
    x64_jcc(a, CC_B, loop_lbl);
}

/* ---- Location-aware _PyJitCodegen * helpers ---- */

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
is_const(_PyJitCodegen *c, _PyJitRef v)
{
    return c->ir->ins[v].op == _PyJIT_OP_trace_Const;
}

static inline void
test_part(_PyJitCodegen *c, const _PyTraceCPart *p)
{
    assert(p->at.where == _PyJIT_LOC_GPR);
    x64_test_r_width(&c->a, p->at.reg, p->width);
}

static inline int
const_pool_label(_PyJitCodegen *c, uint16_t index)
{
    if (c->const_label[index] < 0) {
        c->const_label[index] = _PyJitAsm_Label(&c->a);
    }
    return c->const_label[index];
}

static inline void
x64_movsd_const(_PyJitCodegen *c, int dst_xmm, uint16_t index)
{
    x64_movsd_rip_label(&c->a, dst_xmm, const_pool_label(c, index));
}

static inline void
x64_sd_const(_PyJitCodegen *c, X64SdOp op, int dst_xmm, uint16_t index)
{
    x64_sd_rip_label(&c->a, op, dst_xmm, const_pool_label(c, index));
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
        int64_t val = (int64_t)uval;
        if (c->fused_value == _PyJIT_NO_REF) {
            x64_mov_imm_clobber_flags(&c->a, scratch, val);
        }
        else {
            x64_mov_imm(&c->a, scratch, val);
        }
        return scratch;
    }
    assert(l.where == _PyJIT_LOC_SPILL);
    int32_t disp = _PyJitCodegen_SpillDisp(c, l.spill);
    if (c->scratch_spill_valid &&
        c->scratch_spill_ir == c->ir &&
        c->scratch_spill_in_cold == c->a.in_cold &&
        c->scratch_spill_end_len == c->a.len &&
        c->scratch_spill_disp == disp)
    {
        int cached = (int)c->scratch_spill_reg;
        if (cached == scratch ||
            ((scratch == R10 || scratch == R11) &&
             cached != R10 && cached != R11))
        {
            return cached;
        }
        x64_mov_rr(&c->a, scratch, cached);
        c->scratch_spill_reg = (uint8_t)scratch;
        c->scratch_spill_end_len = c->a.len;
        return scratch;
    }
    x64_load(&c->a, scratch, RSP, NO_INDEX, 1, disp, 8, 0);
    c->scratch_spill_ir = c->ir;
    c->scratch_spill_in_cold = c->a.in_cold;
    c->scratch_spill_end_len = c->a.len;
    c->scratch_spill_disp = disp;
    c->scratch_spill_reg = (uint8_t)scratch;
    c->scratch_spill_valid = 1;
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
        x64_movsd_const(c, scratch, l.spill);
        return scratch;
    }
    assert(l.where == _PyJIT_LOC_SPILL);
    x64_movsd_load(&c->a, scratch, RSP, _PyJitCodegen_SpillDisp(c, l.spill));
    return scratch;
}

static inline int
def_reg(_PyJitCodegen *c, _PyJitRef k)
{
    _PyJitLoc l = c->cur[k];
    if (l.where == _PyJIT_LOC_GPR || l.where == _PyJIT_LOC_FPR) {
        return l.reg;
    }
    return c->ir->ins[k].rep == _PyJIT_REP_F64 ? XMM_SCRATCH_A : R10;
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
        x64_movsd_store(&c->a, reg, RSP, disp);
    }
    else {
        x64_store(&c->a, reg, RSP, NO_INDEX, 1, disp, 8);
        c->scratch_spill_ir = c->ir;
        c->scratch_spill_in_cold = c->a.in_cold;
        c->scratch_spill_end_len = c->a.len;
        c->scratch_spill_disp = disp;
        c->scratch_spill_reg = (uint8_t)reg;
        c->scratch_spill_valid = 1;
    }
}

#endif  /* Py_JIT_TARGET_API_TARGET_H */

#endif  /* _PY_JIT_SUPPORTED */

#endif /* !Py_JIT_X64_ASM_H */
