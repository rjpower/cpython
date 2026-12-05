/* The x86-64 byte encoder, register/condition constants and shared location
 * helpers for the x86-64 JIT targets (Python/trace_x64.c,
 * Python/trace_x64_lower.c, Python/method_x64.c). */

#ifndef Py_TRACE_X64_EMIT_H
#define Py_TRACE_X64_EMIT_H

#ifdef _PY_JIT_SUPPORTED

#include "pycore_trace_target.h"

/* ---- Registers and condition codes ------------------------------------- */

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

static inline int
negate(int cc)
{
    return cc ^ 1;
}

static inline _PyTraceCallArg
value_arg(_PyTraceLoc loc)
{
    return (_PyTraceCallArg){_PyTRACE_SRC_VALUE, loc, 0};
}

static inline _PyTraceLoc
gpr_loc(int reg)
{
    return _PyTraceLoc_Reg(_PyTRACE_GPR, reg);
}

/* ---- Encoding ----------------------------------------------------------- */

/* The encoder records each register an instruction writes, for the check
 * of a lowering against its rows (machine.rop, x64.rop; trace_backend.c),
 * and invalidates the per-block R10 constant-base cache on any R10 write. */
static inline void
wrote(_PyTraceCodegen *c, int cls, int r)
{
    if (cls == _PyTRACE_GPR && r == R10) {
        c->target_cache.has_const_base = 0;
    }
#ifndef NDEBUG
    c->written[cls] |= 1u << r;
#endif
}
#define WROTE(c, r) wrote((c), _PyTRACE_GPR, (r))
#define WROTE_X(c, x) wrote((c), _PyTRACE_FPR, (x))

static inline void
bytes(_PyTraceCodegen *c, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        _PyTraceCodegen_Byte(c, p[i]);
    }
}

static inline void
imm32(_PyTraceCodegen *c, int32_t v)
{
    uint32_t u = (uint32_t)v;
    for (int i = 0; i < 4; i++) {
        _PyTraceCodegen_Byte(c, (uint8_t)(u >> (8 * i)));
    }
}

static inline void
imm64(_PyTraceCodegen *c, uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        _PyTraceCodegen_Byte(c, (uint8_t)(v >> (8 * i)));
    }
}

static inline void
rel32_to(_PyTraceCodegen *c, int label, uintptr_t target)
{
    _PyTraceCodegen_Fixup(c, label, target);
    imm32(c, 0);
}

static inline void
cfi(_PyTraceCodegen *c, uint8_t op, uint8_t reg, uint32_t value)
{
    _PyTraceCodegen_Cfi(c, op, _PyTRACE_GPR, reg, value);
}

/* REX for an instruction whose ModRM reg field is r and r/m base b, index
 * x.  byte_regs: an 8-bit operand register 4-7 needs a REX to mean spl..dil */
static inline void
rex(_PyTraceCodegen *c, int w, int r, int x, int b, int byte_regs)
{
    uint8_t v = 0x40 | (w ? 8 : 0) | ((r & 8) ? 4 : 0) | ((x & 8) ? 2 : 0) | ((b & 8) ? 1 : 0);
    if (v != 0x40 || byte_regs) {
        _PyTraceCodegen_Byte(c, v);
    }
}

/* A memory operand [base + index * scale + disp] with ModRM reg field reg */
static inline void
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

static inline void
modrm_rr(_PyTraceCodegen *c, int reg, int rm)
{
    _PyTraceCodegen_Byte(c, (uint8_t)(0xC0 | ((reg & 7) << 3) | (rm & 7)));
}

/* op r/m64, r64 (or op r64, r/m64 for the load-form opcodes) */
static inline void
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

static inline void
mov_rr(_PyTraceCodegen *c, int dst, int src)
{
    if (dst != src) {
        rr(c, 0x89, src, dst);
    }
}

/* A load or store of width bytes between reg and [base + index*scale + disp] */
static inline void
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

static inline void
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

static inline void
lea(_PyTraceCodegen *c, int dst, int base, int index, int scale, int32_t disp)
{
    WROTE(c, dst);
    rex(c, 1, dst, index == NO_INDEX ? 0 : index, base, 0);
    _PyTraceCodegen_Byte(c, 0x8D);
    mem(c, dst, base, index, scale, disp);
}

static inline void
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
static inline void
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

/* dst = constant word of a 64-bit immediate op: dst OP= imm */
static inline void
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

/* cmp word r, the 64-bit constant w (through r11) */
static inline void
cmp_word(_PyTraceCodegen *c, int r, uint64_t w)
{
    mov_imm(c, R11, (int64_t)w);
    rr(c, 0x39, R11, r);
}

/* shl (4), shr (5) or sar (7) by n */
static inline void
shift_imm(_PyTraceCodegen *c, int digit, int dst, int n)
{
    WROTE(c, dst);
    rex(c, 1, 0, 0, dst, 0);
    _PyTraceCodegen_Byte(c, 0xC1);
    modrm_rr(c, digit, dst);
    _PyTraceCodegen_Byte(c, (uint8_t)n);
}

/* shl (4), shr (5) or sar (7) of dst by cl */
static inline void
shift_cl(_PyTraceCodegen *c, int digit, int dst)
{
    WROTE(c, dst);
    rex(c, 1, 0, 0, dst, 0);
    _PyTraceCodegen_Byte(c, 0xD3);
    modrm_rr(c, digit, dst);
}

/* imul dst, src */
static inline void
imul_rr(_PyTraceCodegen *c, int dst, int src)
{
    WROTE(c, dst);
    rex(c, 1, dst, 0, src, 0);
    _PyTraceCodegen_Byte(c, 0x0F);
    _PyTraceCodegen_Byte(c, 0xAF);
    modrm_rr(c, dst, src);
}

/* cmovcc dst, src */
static inline void
cmov(_PyTraceCodegen *c, int cc, int dst, int src)
{
    WROTE(c, dst);
    rex(c, 1, dst, 0, src, 0);
    _PyTraceCodegen_Byte(c, 0x0F);
    _PyTraceCodegen_Byte(c, (uint8_t)(0x40 | cc));
    modrm_rr(c, dst, src);
}

static inline void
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

static inline void
jcc(_PyTraceCodegen *c, int cc, int label)
{
    _PyTraceCodegen_Byte(c, 0x0F);
    _PyTraceCodegen_Byte(c, (uint8_t)(0x80 | cc));
    rel32_to(c, label, 0);
}

static inline void
jmp(_PyTraceCodegen *c, int label)
{
    _PyTraceCodegen_Byte(c, 0xE9);
    rel32_to(c, label, 0);
}

/* Short forward jumps (rel8) for intra-op mini-branches, patched directly in
 * c->code before any cross-op label or fixup is needed. */
static inline uint32_t
jcc_short_fwd(_PyTraceCodegen *c, int cc)
{
    _PyTraceCodegen_Byte(c, (uint8_t)(0x70 | cc));
    uint32_t at = c->len;
    _PyTraceCodegen_Byte(c, 0);
    return at;
}

static inline uint32_t
jmp_short_fwd(_PyTraceCodegen *c)
{
    _PyTraceCodegen_Byte(c, 0xEB);
    uint32_t at = c->len;
    _PyTraceCodegen_Byte(c, 0);
    return at;
}

static inline void
patch_short_fwd(_PyTraceCodegen *c, uint32_t at)
{
    if (c->failed) {
        return;
    }
    int64_t rel = (int64_t)c->len - (int64_t)(at + 1);
    assert(rel >= -128 && rel <= 127);
    if (rel < -128 || rel > 127) {
        _PyTraceCodegen_Error(c, "short forward jump out of rel8 range (%lld)",
                              (long long)rel);
        return;
    }
    c->code[at] = (uint8_t)(int8_t)rel;
}

/* test r, r at the width of a call's result part, whose bits above it are
 * undefined */
static inline void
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

static inline void
call_abs(_PyTraceCodegen *c, const void *target)
{
    c->target_cache.has_const_base = 0;
    _PyTraceCodegen_Byte(c, 0xE8);
    rel32_to(c, -1, (uintptr_t)target);
}

/* ---- Typed x86-64 instruction helpers (no raw bytes outside this file) -- */

static inline void
endbr64(_PyTraceCodegen *c)
{
    static const uint8_t seq[4] = {0xF3, 0x0F, 0x1E, 0xFA};
    bytes(c, seq, sizeof(seq));
}

static inline void
nop1(_PyTraceCodegen *c)
{
    _PyTraceCodegen_Byte(c, 0x90);
}

static inline void
nop5(_PyTraceCodegen *c)
{
    static const uint8_t seq[5] = {0x0F, 0x1F, 0x44, 0x00, 0x00};
    bytes(c, seq, sizeof(seq));
}

static inline void
int3(_PyTraceCodegen *c)
{
    _PyTraceCodegen_Byte(c, 0xCC);
}

static inline void
ret(_PyTraceCodegen *c)
{
    _PyTraceCodegen_Byte(c, 0xC3);
}

static inline void
jmp_abs(_PyTraceCodegen *c, const void *target)
{
    _PyTraceCodegen_Byte(c, 0xE9);
    rel32_to(c, -1, (uintptr_t)target);
}

/* Emit jmp rel32 to target and return the byte offset of the rel32 field. */
static inline uint32_t
jmp_abs_site(_PyTraceCodegen *c, const void *target)
{
    _PyTraceCodegen_Byte(c, 0xE9);
    uint32_t off = c->len;
    rel32_to(c, -1, (uintptr_t)target);
    return off;
}

static inline void
jcc_abs(_PyTraceCodegen *c, int cc, const void *target)
{
    _PyTraceCodegen_Byte(c, 0x0F);
    _PyTraceCodegen_Byte(c, (uint8_t)(0x80 | cc));
    rel32_to(c, -1, (uintptr_t)target);
}

static inline void
jmp_reg(_PyTraceCodegen *c, int reg)
{
    rex(c, 0, 0, 0, reg, 0);
    _PyTraceCodegen_Byte(c, 0xFF);
    modrm_rr(c, 4, reg);
}

/* lea dst, [rip + label] */
static inline void
lea_rip_label(_PyTraceCodegen *c, int dst, int label)
{
    WROTE(c, dst);
    rex(c, 1, dst, 0, 0, 0);
    _PyTraceCodegen_Byte(c, 0x8D);
    _PyTraceCodegen_Byte(c, (uint8_t)(((dst & 7) << 3) | 5));
    rel32_to(c, label, 0);
}

/* xor dst32, src32 (zero-extends to 64-bit dst) */
static inline void
xor_rr32(_PyTraceCodegen *c, int dst, int src)
{
    WROTE(c, dst);
    rex(c, 0, src, 0, dst, 0);
    _PyTraceCodegen_Byte(c, 0x31);
    modrm_rr(c, src, dst);
}

/* mov dst32, src32 (zero-extends to 64-bit dst) */
static inline void
mov_rr32(_PyTraceCodegen *c, int dst, int src)
{
    WROTE(c, dst);
    rex(c, 0, src, 0, dst, 0);
    _PyTraceCodegen_Byte(c, 0x89);
    modrm_rr(c, src, dst);
}

/* movsxd dst64, src32 */
static inline void
movsxd_rr(_PyTraceCodegen *c, int dst, int src)
{
    WROTE(c, dst);
    rex(c, 1, dst, 0, src, 0);
    _PyTraceCodegen_Byte(c, 0x63);
    modrm_rr(c, dst, src);
}

/* movzx / movsx dst, src8/src16 */
static inline void
mov_ext_rr(_PyTraceCodegen *c, int dst, int src, int width, int is_signed)
{
    assert(width == 1 || width == 2);
    WROTE(c, dst);
    rex(c, is_signed, dst, 0, src, width == 1 && src >= 4);
    _PyTraceCodegen_Byte(c, 0x0F);
    _PyTraceCodegen_Byte(c, (uint8_t)((is_signed ? 0xBE : 0xB6) | (width == 2)));
    modrm_rr(c, dst, src);
}

/* ALU r/m64, imm32 (always 32-bit immediate encoding) */
static inline void
alu_imm32(_PyTraceCodegen *c, int digit, int dst, int32_t v)
{
    if (digit != 7) {
        WROTE(c, dst);
    }
    rex(c, 1, 0, 0, dst, 0);
    _PyTraceCodegen_Byte(c, 0x81);
    modrm_rr(c, digit, dst);
    imm32(c, v);
}

/* and dst32, imm32 (zero-extends to 64-bit dst for non-negative imm32) */
static inline void
and_imm32(_PyTraceCodegen *c, int dst, int32_t imm)
{
    WROTE(c, dst);
    rex(c, 0, 0, 0, dst, 0);
    if (dst == RAX) {
        _PyTraceCodegen_Byte(c, 0x25);
    }
    else {
        _PyTraceCodegen_Byte(c, 0x81);
        modrm_rr(c, 4, dst);
    }
    imm32(c, imm);
}

/* op dst64, [base + disp] (opcode: r/m64, r64 form; 0xAF for imul, else +2) */
static inline void
alu_rm_mem(_PyTraceCodegen *c, uint8_t opcode, int dst, int base, int32_t disp)
{
    if (opcode != 0x39) {
        WROTE(c, dst);
    }
    rex(c, 1, dst, 0, base, 0);
    if (opcode == 0xAF) {
        _PyTraceCodegen_Byte(c, 0x0F);
    }
    _PyTraceCodegen_Byte(c, opcode == 0xAF ? 0xAF : (uint8_t)(opcode + 2));
    mem(c, dst, base, NO_INDEX, 1, disp);
}

/* cmp reg64, [base + disp] (0x3B) */
static inline void
cmp_r_mem(_PyTraceCodegen *c, int reg, int base, int32_t disp)
{
    alu_rm_mem(c, 0x39, reg, base, disp);
}

/* cmp r32/r64, imm */
static inline void
cmp_r_imm(_PyTraceCodegen *c, int r, int width, int32_t imm)
{
    assert(width == 4 || width == 8);
    rex(c, width == 8, 0, 0, r, 0);
    if (imm == (int8_t)imm) {
        _PyTraceCodegen_Byte(c, 0x83);
        modrm_rr(c, 7, r);
        _PyTraceCodegen_Byte(c, (uint8_t)imm);
    }
    else {
        _PyTraceCodegen_Byte(c, 0x81);
        modrm_rr(c, 7, r);
        imm32(c, imm);
    }
}

/* not r64 (F7 /2) */
static inline void
not_r(_PyTraceCodegen *c, int r)
{
    WROTE(c, r);
    rex(c, 1, 0, 0, r, 0);
    _PyTraceCodegen_Byte(c, 0xF7);
    modrm_rr(c, 2, r);
}

/* neg r64 (F7 /3) */
static inline void
neg_r(_PyTraceCodegen *c, int r)
{
    WROTE(c, r);
    rex(c, 1, 0, 0, r, 0);
    _PyTraceCodegen_Byte(c, 0xF7);
    modrm_rr(c, 3, r);
}

/* imul dst64, src64, imm32 */
static inline void
imul_rri(_PyTraceCodegen *c, int dst, int src, int32_t imm)
{
    WROTE(c, dst);
    rex(c, 1, dst, 0, src, 0);
    if (imm == (int8_t)imm) {
        _PyTraceCodegen_Byte(c, 0x6B);
        modrm_rr(c, dst, src);
        _PyTraceCodegen_Byte(c, (uint8_t)imm);
    }
    else {
        _PyTraceCodegen_Byte(c, 0x69);
        modrm_rr(c, dst, src);
        imm32(c, imm);
    }
}

/* cqo (sign-extend rax into rdx:rax) */
static inline void
cqo(_PyTraceCodegen *c)
{
    WROTE(c, RDX);
    _PyTraceCodegen_Byte(c, 0x48);
    _PyTraceCodegen_Byte(c, 0x99);
}

/* idiv r64 (divides rdx:rax by r -> quotient rax, remainder rdx) */
static inline void
idiv_r(_PyTraceCodegen *c, int r)
{
    WROTE(c, RAX);
    WROTE(c, RDX);
    rex(c, 1, 0, 0, r, 0);
    _PyTraceCodegen_Byte(c, 0xF7);
    modrm_rr(c, 7, r);
}

/* test r, imm32 (picks shortest valid encoding for 8/32/64-bit imm) */
static inline void
test_imm32(_PyTraceCodegen *c, int r, int32_t imm)
{
    if (imm >= 0 && imm <= 0xFF) {
        if (r == RAX) {
            _PyTraceCodegen_Byte(c, 0xA8);
            _PyTraceCodegen_Byte(c, (uint8_t)imm);
        }
        else {
            rex(c, 0, 0, 0, r, r >= 4);
            _PyTraceCodegen_Byte(c, 0xF6);
            modrm_rr(c, 0, r);
            _PyTraceCodegen_Byte(c, (uint8_t)imm);
        }
        return;
    }
    if (imm >= 0) {
        rex(c, 0, 0, 0, r, 0);
        if (r == RAX) {
            _PyTraceCodegen_Byte(c, 0xA9);
        }
        else {
            _PyTraceCodegen_Byte(c, 0xF7);
            modrm_rr(c, 0, r);
        }
        imm32(c, imm);
        return;
    }
    rex(c, 1, 0, 0, r, 0);
    _PyTraceCodegen_Byte(c, 0xF7);
    modrm_rr(c, 0, r);
    imm32(c, imm);
}

/* setcc dst8 (low byte only, does not zero-extend) */
static inline void
setcc_byte(_PyTraceCodegen *c, int cc, int dst)
{
    WROTE(c, dst);
    rex(c, 0, 0, 0, dst, dst >= 4);
    _PyTraceCodegen_Byte(c, 0x0F);
    _PyTraceCodegen_Byte(c, (uint8_t)(0x90 | cc));
    modrm_rr(c, 0, dst);
}

/* test r8, r8 */
static inline void
test_r8(_PyTraceCodegen *c, int r)
{
    rex(c, 0, r, 0, r, r >= 4);
    _PyTraceCodegen_Byte(c, 0x84);
    modrm_rr(c, r, r);
}

/* mov [base + index*scale + disp], imm (width 1, 2, 4, or 8 sign-extended) */
static inline void
store_imm32(_PyTraceCodegen *c, int32_t imm, int base, int index, int scale,
            int32_t disp, int width)
{
    int x = index == NO_INDEX ? 0 : index;
    if (width == 2) {
        _PyTraceCodegen_Byte(c, 0x66);
    }
    rex(c, width == 8, 0, x, base, 0);
    _PyTraceCodegen_Byte(c, width == 1 ? 0xC6 : 0xC7);
    mem(c, 0, base, index, scale, disp);
    if (width == 1) {
        _PyTraceCodegen_Byte(c, (uint8_t)imm);
    }
    else if (width == 2) {
        _PyTraceCodegen_Byte(c, (uint8_t)imm);
        _PyTraceCodegen_Byte(c, (uint8_t)((uint32_t)imm >> 8));
    }
    else {
        imm32(c, imm);
    }
}

/* inc (digit 0) or dec (digit 1) dword/qword [base + disp] */
static inline void
inc_dec_mem(_PyTraceCodegen *c, int digit, int base, int32_t disp, int width)
{
    assert(width == 4 || width == 8);
    rex(c, width == 8, 0, 0, base, 0);
    _PyTraceCodegen_Byte(c, 0xFF);
    mem(c, digit, base, NO_INDEX, 1, disp);
}

/* inc dword [rip + target] */
static inline void
inc_rip_mem32(_PyTraceCodegen *c, const void *target)
{
    _PyTraceCodegen_Byte(c, 0xFF);
    _PyTraceCodegen_Byte(c, 0x05);
    rel32_to(c, -1, (uintptr_t)target);
}

/* test byte [base + disp], imm8 */
static inline void
test_mem8_imm(_PyTraceCodegen *c, int base, int32_t disp, uint8_t mask)
{
    rex(c, 0, 0, 0, base, 0);
    _PyTraceCodegen_Byte(c, 0xF6);
    mem(c, 0, base, NO_INDEX, 1, disp);
    _PyTraceCodegen_Byte(c, mask);
}

/* test qword [base + disp], imm32 */
static inline void
test_mem64_imm32(_PyTraceCodegen *c, int base, int32_t disp, int32_t imm)
{
    rex(c, 1, 0, 0, base, 0);
    _PyTraceCodegen_Byte(c, 0xF7);
    mem(c, 0, base, NO_INDEX, 1, disp);
    imm32(c, imm);
}

/* cmp byte [base + disp], imm8 */
static inline void
cmp_mem8_imm(_PyTraceCodegen *c, int base, int32_t disp, int8_t imm)
{
    rex(c, 0, 0, 0, base, 0);
    _PyTraceCodegen_Byte(c, 0x80);
    mem(c, 7, base, NO_INDEX, 1, disp);
    _PyTraceCodegen_Byte(c, (uint8_t)imm);
}

/* cmp qword [base + disp], imm8 */
static inline void
cmp_mem64_imm8(_PyTraceCodegen *c, int base, int32_t disp, int8_t imm)
{
    rex(c, 1, 0, 0, base, 0);
    _PyTraceCodegen_Byte(c, 0x83);
    mem(c, 7, base, NO_INDEX, 1, disp);
    _PyTraceCodegen_Byte(c, (uint8_t)imm);
}

/* or qword [base + disp], imm8 (used for stack guard-page probing) */
static inline void
or_mem64_imm8(_PyTraceCodegen *c, int base, int32_t disp, int8_t imm)
{
    rex(c, 1, 0, 0, base, 0);
    _PyTraceCodegen_Byte(c, 0x83);
    mem(c, 1, base, NO_INDEX, 1, disp);
    _PyTraceCodegen_Byte(c, (uint8_t)imm);
}

/* mov dst64, fs:[disp32] */
static inline void
mov_fs_load(_PyTraceCodegen *c, int dst, int32_t disp)
{
    WROTE(c, dst);
    _PyTraceCodegen_Byte(c, 0x64);
    rex(c, 1, dst, 0, 0, 0);
    _PyTraceCodegen_Byte(c, 0x8B);
    _PyTraceCodegen_Byte(c, (uint8_t)(((dst & 7) << 3) | 4));
    _PyTraceCodegen_Byte(c, 0x25);
    imm32(c, disp);
}

/* mov fs:[disp32], src64 */
static inline void
mov_fs_store(_PyTraceCodegen *c, int src, int32_t disp)
{
    _PyTraceCodegen_Byte(c, 0x64);
    rex(c, 1, src, 0, 0, 0);
    _PyTraceCodegen_Byte(c, 0x89);
    _PyTraceCodegen_Byte(c, (uint8_t)(((src & 7) << 3) | 4));
    _PyTraceCodegen_Byte(c, 0x25);
    imm32(c, disp);
}

static inline void
push(_PyTraceCodegen *c, int r)
{
    rex(c, 0, 0, 0, r, 0);
    _PyTraceCodegen_Byte(c, (uint8_t)(0x50 | (r & 7)));
}

static inline void
pop(_PyTraceCodegen *c, int r)
{
    WROTE(c, r);
    rex(c, 0, 0, 0, r, 0);
    _PyTraceCodegen_Byte(c, (uint8_t)(0x58 | (r & 7)));
}

/* An SSE instruction: prefix, 0F, opcode, xmm reg and r/m (a register, or
 * memory when base >= 0) */
static inline void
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

static inline void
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

static inline void
movsd_rr(_PyTraceCodegen *c, int dst, int src)
{
    if (dst != src) {
        sse_rr(c, 0xF2, 0, 0x10, dst, src);
    }
}

/* movq xmm, r64 */
static inline void
movq_to_xmm(_PyTraceCodegen *c, int x, int r)
{
    sse_rr(c, 0x66, 1, 0x6E, x, r);
}

/* movq r64, xmm */
static inline void
movq_from_xmm(_PyTraceCodegen *c, int r, int x)
{
    sse_rr(c, 0x66, 1, 0x7E, x, r);
}

/* An F2 0F SSE op (movsd 10, addsd 58, ...) of x and [rip + the constant's
 * entry in the trace's pool] */
static inline void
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

/* ---- Location helpers -------------------------------------------------- */

static inline int
is_const(_PyTraceCodegen *c, _PyTraceRef v)
{
    return c->ir->ins[v].op == _PyTRACE_OP_trace_Const;
}

/* The register that holds GPR value v now: its own or its hold's, or
 * scratch after a load (a constant: its immediate) */
static inline int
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

static inline int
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
static inline int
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
static inline void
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

/* Shared x86-64 stack allocation & epilogue helpers (Python/trace_x64.c) */
extern void _PyTraceX64_EmitStackAlloc(_PyTraceCodegen *c, uint32_t above,
                                       int force_imm32);
extern void _PyTraceX64_Epilogue(_PyTraceCodegen *c);

#endif  /* _PY_JIT_SUPPORTED */

#endif  /* !Py_TRACE_X64_EMIT_H */
