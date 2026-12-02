/* The trace backend: linear-scan allocation and x86-64 emission
 * (Include/internal/pycore_trace.h; pyjit/design/jit.md 6.8 pass 8, 6.10).
 *
 * A trace is allocated by a forward linear scan over its SSA order and
 * emitted in one pass into a buffer, which is then placed in the JIT's code
 * memory (Python/jit_memory.c) with its unwind frame after it
 * (Python/jit_unwind.c).
 *
 * Registers.  Values that are doubles live in xmm0-13, every other value in
 * rax, rcx, rdx, rsi, rdi, r8, r9, rbx and r12-r15.  r10, r11, xmm14 and
 * xmm15 are the emitter's scratch; rsp and rbp are reserved (rbp keeps the
 * driver's frame record, jit.md 5.3).  Each value has one location for its
 * whole interval, a register or a spill slot, so an exit reads every value
 * of its snapshot from a fixed place.
 *
 * Frame.  The trace is entered by a tail call, with the stack as at a
 * function's entry.  In the SysV form of the tail-call convention (and in a
 * kernel) the prologue saves rbx and r12-r15; then it reserves
 *
 *     [rsp + 0]       tstate (a kernel: in)
 *     [rsp + 8]       frame (a kernel: out)
 *     [rsp + 16]      the number of the exit being taken
 *     [rsp + 32]      the spill slots
 *     [rsp + SLOTS]   the struct slots (trace.Slot), one region each
 *     [rsp + STATE]   the exit state (_PyTraceExitState)
 *
 * and rsp stays there until an exit's handler or a kernel's return
 * restores it.  The unwind frame states the pushes and the reservation.
 *
 * Exits.  Each guard jumps to a stub that stores its exit number and jumps
 * to the trace's handler, which saves every register in the exit state,
 * calls _PyTrace_Exit() (Python/trace_exit.c) and tail-calls what it
 * returns with the state's outgoing frame, next_instr and word. */

#include "Python.h"
#include "pycore_ceval.h"           // _PY_EVAL_EVENTS_MASK
#include "pycore_code.h"
#include "pycore_interpframe.h"
#include "pycore_jit_memory.h"
#include "pycore_jit_unwind.h"
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "pycore_pythonrun.h"       // _PyOS_STACK_MARGIN_BYTES
#include "pycore_tstate.h"          // _PyThreadStateImpl
#include "pycore_trace.h"
#include "pycore_trace_facts.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "ceval_tail.h"             // _Py_IR_TAIL_FORM

#include <stdarg.h>

/* ---- Registers and condition codes ------------------------------------ */

enum {
    RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15
};
#define XMM_SCRATCH_A 14
#define XMM_SCRATCH_B 15

static const uint8_t GPR_POOL[] = {RAX, RCX, RDX, RSI, RDI, R8, R9, RBX, R12, R13, R14, R15};
#define CALLEE_SAVED(r) ((r) == RBX || (r) >= R12)
#define NXMM_POOL 14
static const uint8_t CALLER_SAVED_GPRS[] = {RAX, RCX, RDX, RSI, RDI, R8, R9};
static const uint8_t PUSHED[] = {RBX, R12, R13, R14, R15};
static const uint8_t SYSV_ARGS[] = {RDI, RSI, RDX, RCX, R8, R9};

#if _Py_IR_TAIL_FORM == _Py_IR_TAIL_PRESERVE_NONE
static const uint8_t TAIL_ARGS[4] = {R12, R13, R14, R15};
#else
static const uint8_t TAIL_ARGS[4] = {RDI, RSI, RDX, RCX};
#endif
#define TAIL_SAVES (_Py_IR_TAIL_FORM == _Py_IR_TAIL_SYSV)

enum {
    CC_O, CC_NO, CC_B, CC_AE, CC_E, CC_NE, CC_BE, CC_A,
    CC_S, CC_NS, CC_P, CC_NP, CC_L, CC_GE, CC_LE, CC_G
};

/* ---- The buffer and its labels ---------------------------------------- */

typedef struct {
    uint32_t at;        // the rel32 field
    int32_t label;      // >= 0: a label; else an absolute target
    uintptr_t target;
} fixup;

/* A row of the unwind frame, at a code offset */
typedef struct {
    uint32_t at;
    uint8_t op;         // CFI_*
    uint8_t reg;
    uint32_t value;
} cfi_row;

enum { CFI_OFFSET_CFA, CFI_SAVED, CFI_REMEMBER, CFI_RESTORE };

/* Deferred cold code: own.Close's zero path */
typedef struct {
    int label;          // the cold code
    int back;           // where it goes back to
    uint8_t reg;        // the object
    int exit;           // the exit taken when the finalizer queue has entries
} cold_close;

typedef struct {
    const _PyTraceIR *ir;
    int kernel;
    int stress;
    char *msg;
    size_t msg_size;
    int failed;
    /* The code */
    uint8_t *code;
    uint32_t len, cap;
    uint32_t *labels;
    int nlabels, labels_cap;
    fixup *fixups;
    int nfixups, fixups_cap;
    cfi_row *cfi;
    int ncfi, cfi_cap;
    cold_close *colds;
    int ncolds, colds_cap;
    /* Allocation */
    _PyTraceLoc *loc;
    uint32_t *end;
    uint16_t *uses;
    uint32_t nspills;
    uint32_t loop;
    int loop_label;
    /* Exits: one per guard, fused guard, close and trace.Exit, with the
     * instruction that takes it */
    struct exit_site { int label; uint16_t snap; uint8_t end; uint32_t at; } *exits;
    int nexits, exits_cap;
    /* The frame */
    int npushes;
    uint32_t frame_size, state_off;
    /* The struct slots' region and the next slot's offset in it */
    uint32_t slots_off, slots_size, slot_next;
    int frame_too_large;
    /* A compare whose flags the next instruction's guard reads */
    _PyTraceRef fused_value;
    int fused_cc;
    _PyCompiledTrace *trace;
    /* The rest of the trace's block, for the exits' arrays, and the exits
     * it has room for (trace_block_size()) */
    char *pool, *pool_end;
    int max_exits;
    /* What is known of each value, and the instruction being lowered */
    _PyTraceFacts facts;
    uint32_t at;
} compiler;

#define SPILL_OFF 32
/* The reservation is one subtraction: a trace whose frame, saved registers
 * included, is over a page is refused (the guard page of the stack is not
 * probed) */
#define MAX_FRAME 4096
#define FAIL(c, ...) do { compile_error((c), __VA_ARGS__); return; } while (0)

static void
compile_error(compiler *c, const char *format, ...)
{
    if (c->failed) {
        return;
    }
    c->failed = 1;
    va_list va;
    va_start(va, format);
    PyOS_vsnprintf(c->msg, c->msg_size, format, va);
    va_end(va);
}

static int
grow_array(compiler *c, void **items, int *cap, int len, size_t size)
{
    if (len < *cap) {
        return 0;
    }
    int want = *cap ? *cap * 2 : 32;
    void *more = _PyTraceZone_Grow(c->ir->zone, *items, (size_t)*cap * size,
                                   (size_t)want * size);
    if (more == NULL) {
        compile_error(c, "out of memory");
        return -1;
    }
    *items = more;
    *cap = want;
    return 0;
}

static void
byte(compiler *c, uint8_t b)
{
    if (c->len == c->cap) {
        uint32_t want = c->cap ? c->cap * 2 : 4096;
        uint8_t *more = _PyTraceZone_Grow(c->ir->zone, c->code, c->cap, want);
        if (more == NULL) {
            compile_error(c, "out of memory");
            c->len = 0;
            return;
        }
        c->code = more;
        c->cap = want;
    }
    c->code[c->len++] = b;
}

static void
bytes(compiler *c, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        byte(c, p[i]);
    }
}

static void
imm32(compiler *c, int32_t v)
{
    uint32_t u = (uint32_t)v;
    for (int i = 0; i < 4; i++) {
        byte(c, (uint8_t)(u >> (8 * i)));
    }
}

static void
imm64(compiler *c, uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        byte(c, (uint8_t)(v >> (8 * i)));
    }
}

static int
new_label(compiler *c)
{
    if (grow_array(c, (void **)&c->labels, &c->labels_cap, c->nlabels, sizeof(uint32_t)) < 0) {
        return 0;
    }
    c->labels[c->nlabels] = UINT32_MAX;
    return c->nlabels++;
}

static void
bind(compiler *c, int label)
{
    c->labels[label] = c->len;
}

static void
rel32_to(compiler *c, int label, uintptr_t target)
{
    if (grow_array(c, (void **)&c->fixups, &c->fixups_cap, c->nfixups, sizeof(fixup)) == 0) {
        c->fixups[c->nfixups++] = (fixup){c->len, label, target};
    }
    imm32(c, 0);
}

static void
cfi(compiler *c, uint8_t op, uint8_t reg, uint32_t value)
{
    if (grow_array(c, (void **)&c->cfi, &c->cfi_cap, c->ncfi, sizeof(cfi_row)) == 0) {
        c->cfi[c->ncfi++] = (cfi_row){c->len, op, reg, value};
    }
}

/* ---- Encoding ----------------------------------------------------------- */

/* REX for an instruction whose ModRM reg field is r and r/m base b, index
 * x.  byte_regs: an 8-bit operand register 4-7 needs a REX to mean spl..dil */
static void
rex(compiler *c, int w, int r, int x, int b, int byte_regs)
{
    uint8_t v = 0x40 | (w ? 8 : 0) | ((r & 8) ? 4 : 0) | ((x & 8) ? 2 : 0) | ((b & 8) ? 1 : 0);
    if (v != 0x40 || byte_regs) {
        byte(c, v);
    }
}

#define NO_INDEX (-1)

/* The C stack a residual call needs before it starts: the margin that
   _Py_ReachedRecursionLimitWithMargin() counts in, four times over */
#define RESIDUAL_STACK (4 * (int32_t)_PyOS_STACK_MARGIN_BYTES)

/* A memory operand [base + index * scale + disp] with ModRM reg field reg */
static void
mem(compiler *c, int reg, int base, int index, int scale, int32_t disp)
{
    int mod = disp == 0 && (base & 7) != RBP ? 0 : disp == (int8_t)disp ? 1 : 2;
    if (index == NO_INDEX && (base & 7) != RSP) {
        byte(c, (uint8_t)((mod << 6) | ((reg & 7) << 3) | (base & 7)));
    }
    else {
        int ss = scale == 8 ? 3 : scale == 4 ? 2 : scale == 2 ? 1 : 0;
        int idx = index == NO_INDEX ? RSP : index;
        byte(c, (uint8_t)((mod << 6) | ((reg & 7) << 3) | 4));
        byte(c, (uint8_t)((ss << 6) | ((idx & 7) << 3) | (base & 7)));
    }
    if (mod == 1) {
        byte(c, (uint8_t)disp);
    }
    else if (mod == 2) {
        imm32(c, disp);
    }
}

static void
modrm_rr(compiler *c, int reg, int rm)
{
    byte(c, (uint8_t)(0xC0 | ((reg & 7) << 3) | (rm & 7)));
}

/* op r/m64, r64 (or op r64, r/m64 for the load-form opcodes) */
static void
rr(compiler *c, uint8_t opcode, int reg, int rm)
{
    rex(c, 1, reg, 0, rm, 0);
    byte(c, opcode);
    modrm_rr(c, reg, rm);
}

static void
mov_rr(compiler *c, int dst, int src)
{
    if (dst != src) {
        rr(c, 0x89, src, dst);
    }
}

/* A load or store of width bytes between reg and [base + index*scale + disp] */
static void
load(compiler *c, int dst, int base, int index, int scale, int32_t disp, int width,
     int is_signed)
{
    int x = index == NO_INDEX ? 0 : index;
    switch (width) {
        case 8:
            rex(c, 1, dst, x, base, 0);
            byte(c, 0x8B);
            break;
        case 4:
            if (is_signed) {
                rex(c, 1, dst, x, base, 0);
                byte(c, 0x63);
            }
            else {
                rex(c, 0, dst, x, base, 0);
                byte(c, 0x8B);
            }
            break;
        case 2:
        case 1:
            rex(c, is_signed, dst, x, base, 0);
            byte(c, 0x0F);
            byte(c, (uint8_t)((is_signed ? 0xBE : 0xB6) | (width == 2)));
            break;
        default:
            Py_UNREACHABLE();
    }
    mem(c, dst, base, index, scale, disp);
}

static void
store(compiler *c, int src, int base, int index, int scale, int32_t disp, int width)
{
    int x = index == NO_INDEX ? 0 : index;
    if (width == 2) {
        byte(c, 0x66);
    }
    rex(c, width == 8, src, x, base, width == 1 && src >= 4);
    byte(c, width == 1 ? 0x88 : 0x89);
    mem(c, src, base, index, scale, disp);
}

static void
lea(compiler *c, int dst, int base, int index, int scale, int32_t disp)
{
    rex(c, 1, dst, index == NO_INDEX ? 0 : index, base, 0);
    byte(c, 0x8D);
    mem(c, dst, base, index, scale, disp);
}

static void
mov_imm(compiler *c, int dst, int64_t v)
{
    if (v >= 0 && v <= UINT32_MAX) {
        rex(c, 0, 0, 0, dst, 0);
        byte(c, (uint8_t)(0xB8 | (dst & 7)));
        imm32(c, (int32_t)(uint32_t)v);
    }
    else if (v == (int32_t)v) {
        rex(c, 1, 0, 0, dst, 0);
        byte(c, 0xC7);
        modrm_rr(c, 0, dst);
        imm32(c, (int32_t)v);
    }
    else {
        rex(c, 1, 0, 0, dst, 0);
        byte(c, (uint8_t)(0xB8 | (dst & 7)));
        imm64(c, (uint64_t)v);
    }
}

/* ALU r/m64, imm: digit 0 add, 1 or, 4 and, 5 sub, 6 xor, 7 cmp */
static void
alu_imm(compiler *c, int digit, int dst, int32_t v)
{
    rex(c, 1, 0, 0, dst, 0);
    if (v == (int8_t)v) {
        byte(c, 0x83);
        modrm_rr(c, digit, dst);
        byte(c, (uint8_t)v);
    }
    else {
        byte(c, 0x81);
        modrm_rr(c, digit, dst);
        imm32(c, v);
    }
}

/* shl (4), shr (5) or sar (7) by n */
static void
shift_imm(compiler *c, int digit, int dst, int n)
{
    rex(c, 1, 0, 0, dst, 0);
    byte(c, 0xC1);
    modrm_rr(c, digit, dst);
    byte(c, (uint8_t)n);
}

static void
setcc(compiler *c, int cc, int dst)
{
    rex(c, 0, 0, 0, dst, dst >= 4);
    byte(c, 0x0F);
    byte(c, (uint8_t)(0x90 | cc));
    modrm_rr(c, 0, dst);
    /* movzx dst32, dst8 */
    rex(c, 0, dst, 0, dst, dst >= 4);
    byte(c, 0x0F);
    byte(c, 0xB6);
    modrm_rr(c, dst, dst);
}

static void
jcc(compiler *c, int cc, int label)
{
    byte(c, 0x0F);
    byte(c, (uint8_t)(0x80 | cc));
    rel32_to(c, label, 0);
}

static void
jmp(compiler *c, int label)
{
    byte(c, 0xE9);
    rel32_to(c, label, 0);
}

static void
call_abs(compiler *c, const void *target)
{
    byte(c, 0xE8);
    rel32_to(c, -1, (uintptr_t)target);
}

static void
push(compiler *c, int r)
{
    rex(c, 0, 0, 0, r, 0);
    byte(c, (uint8_t)(0x50 | (r & 7)));
}

static void
pop(compiler *c, int r)
{
    rex(c, 0, 0, 0, r, 0);
    byte(c, (uint8_t)(0x58 | (r & 7)));
}

/* An SSE instruction: prefix, 0F, opcode, xmm reg and r/m (a register, or
 * memory when base >= 0) */
static void
sse_rr(compiler *c, uint8_t prefix, int w, uint8_t opcode, int reg, int rm)
{
    byte(c, prefix);
    rex(c, w, reg, 0, rm, 0);
    byte(c, 0x0F);
    byte(c, opcode);
    modrm_rr(c, reg, rm);
}

static void
sse_mem(compiler *c, uint8_t prefix, uint8_t opcode, int reg, int base, int32_t disp)
{
    byte(c, prefix);
    rex(c, 0, reg, 0, base, 0);
    byte(c, 0x0F);
    byte(c, opcode);
    mem(c, reg, base, NO_INDEX, 1, disp);
}

#define MOVSD_LOAD(c, x, base, disp) sse_mem((c), 0xF2, 0x10, (x), (base), (disp))
#define MOVSD_STORE(c, x, base, disp) sse_mem((c), 0xF2, 0x11, (x), (base), (disp))

static void
movsd_rr(compiler *c, int dst, int src)
{
    if (dst != src) {
        sse_rr(c, 0xF2, 0, 0x10, dst, src);
    }
}

/* movq xmm, r64 */
static void
movq_to_xmm(compiler *c, int x, int r)
{
    sse_rr(c, 0x66, 1, 0x6E, x, r);
}

/* movq r64, xmm */
static void
movq_from_xmm(compiler *c, int r, int x)
{
    sse_rr(c, 0x66, 1, 0x7E, x, r);
}

/* ---- Locations ----------------------------------------------------------- */

static int32_t
spill_disp(uint32_t slot)
{
    return SPILL_OFF + 8 * (int32_t)slot;
}

static int
is_const(compiler *c, _PyTraceRef v)
{
    return c->ir->ins[v].op == _PyTRACE_OP_trace_Const;
}

/* The register that holds GPR value v: its own, or scratch after a load */
static int
use_gpr(compiler *c, _PyTraceRef v, int scratch)
{
    _PyTraceLoc l = c->loc[v];
    if (l.where == _PyTRACE_LOC_GPR) {
        return l.reg;
    }
    assert(l.where == _PyTRACE_LOC_SPILL);
    load(c, scratch, RSP, NO_INDEX, 1, spill_disp(l.spill), 8, 0);
    return scratch;
}

static int
use_xmm(compiler *c, _PyTraceRef v, int scratch)
{
    _PyTraceLoc l = c->loc[v];
    if (l.where == _PyTRACE_LOC_XMM) {
        return l.reg;
    }
    assert(l.where == _PyTRACE_LOC_SPILL);
    MOVSD_LOAD(c, scratch, RSP, spill_disp(l.spill));
    return scratch;
}

/* The register a result of instruction k is computed in: its own, or r10
 * (xmm14) when it is spilled, which def_done() then stores */
static int
def_reg(compiler *c, _PyTraceRef k)
{
    _PyTraceLoc l = c->loc[k];
    if (l.where == _PyTRACE_LOC_GPR || l.where == _PyTRACE_LOC_XMM) {
        return l.reg;
    }
    return c->ir->ins[k].rep == _PyTRACE_REP_F64 ? XMM_SCRATCH_A : R10;
}

static void
def_done(compiler *c, _PyTraceRef k, int reg)
{
    _PyTraceLoc l = c->loc[k];
    if (l.where != _PyTRACE_LOC_SPILL) {
        return;
    }
    if (c->ir->ins[k].rep == _PyTRACE_REP_F64) {
        MOVSD_STORE(c, reg, RSP, spill_disp(l.spill));
    }
    else {
        store(c, reg, RSP, NO_INDEX, 1, spill_disp(l.spill), 8);
    }
}

static int
loc_equal(_PyTraceLoc a, _PyTraceLoc b)
{
    if (a.where != b.where) {
        return 0;
    }
    return a.where == _PyTRACE_LOC_SPILL ? a.spill == b.spill : a.reg == b.reg;
}

/* Move one value between locations of one class */
static void
move_loc(compiler *c, _PyTraceLoc dst, _PyTraceLoc src, int xmm)
{
    if (loc_equal(dst, src)) {
        return;
    }
    if (xmm) {
        int s = src.where == _PyTRACE_LOC_XMM ? src.reg : XMM_SCRATCH_A;
        if (src.where == _PyTRACE_LOC_SPILL) {
            MOVSD_LOAD(c, s, RSP, spill_disp(src.spill));
        }
        if (dst.where == _PyTRACE_LOC_XMM) {
            movsd_rr(c, dst.reg, s);
        }
        else {
            MOVSD_STORE(c, s, RSP, spill_disp(dst.spill));
        }
        return;
    }
    int s = src.where == _PyTRACE_LOC_GPR ? src.reg : R10;
    if (src.where == _PyTRACE_LOC_SPILL) {
        load(c, s, RSP, NO_INDEX, 1, spill_disp(src.spill), 8, 0);
    }
    if (dst.where == _PyTRACE_LOC_GPR) {
        mov_rr(c, dst.reg, s);
    }
    else {
        store(c, s, RSP, NO_INDEX, 1, spill_disp(dst.spill), 8);
    }
}

typedef struct {
    _PyTraceLoc dst, src;
    int xmm;
} move;

/* A parallel move: every destination gets its source's value as it was
 * before any of them; cycles go through r11 or xmm15 */
static void
parallel_move(compiler *c, move *m, int n)
{
    for (int i = 0; i < n;) {
        if (loc_equal(m[i].dst, m[i].src)) {
            m[i] = m[--n];
            continue;
        }
        i++;
    }
    while (n > 0) {
        int done = 0;
        for (int i = 0; i < n; i++) {
            int blocked = 0;
            for (int j = 0; j < n; j++) {
                if (j != i && loc_equal(m[j].src, m[i].dst)) {
                    blocked = 1;
                    break;
                }
            }
            if (!blocked) {
                move_loc(c, m[i].dst, m[i].src, m[i].xmm);
                m[i] = m[--n];
                done = 1;
                break;
            }
        }
        if (done) {
            continue;
        }
        /* A cycle: park the first move's destination in scratch */
        _PyTraceLoc parked = m[0].dst;
        int xmm = m[0].xmm;
        _PyTraceLoc scratch = {xmm ? _PyTRACE_LOC_XMM : _PyTRACE_LOC_GPR,
                               xmm ? XMM_SCRATCH_B : R11, 0};
        move_loc(c, scratch, parked, xmm);
        for (int j = 0; j < n; j++) {
            if (loc_equal(m[j].src, parked)) {
                m[j].src = scratch;
            }
        }
    }
}

/* ---- Allocation ------------------------------------------------------- */

static int
is_call(const _PyTraceIR *ir, const _PyTraceIns *ins)
{
    if (_PyTrace_Ops[ins->op].lowering == _PyTRACE_LOWER_CALL) {
        return 1;
    }
#ifdef Py_REF_DEBUG
    if (ins->op == _PyTRACE_OP_own_Dup || ins->op == _PyTRACE_OP_own_Close) {
        return 1;
    }
#endif
    (void)ir;
    return 0;
}

static int
has_result(const _PyTraceIns *ins)
{
    return ins->rep != _PyTRACE_REP_NONE;
}

static void
use_at(compiler *c, _PyTraceRef v, uint32_t at)
{
    if (c->end[v] < at) {
        c->end[v] = at;
    }
}

/* A use of v, in an operand or a snapshot, for test_done: whether the Bool
 * has other readers than the guard that follows it (saturating) */
static void
count_use(compiler *c, _PyTraceRef v)
{
    if (c->uses[v] != UINT16_MAX) {
        c->uses[v]++;
    }
}

/* The intervals: from each value's definition to its last use or snapshot
 * reference; a value defined before the loop and used in it, and a phi,
 * live to the backedge (position nins) */
static void
intervals(compiler *c)
{
    const _PyTraceIR *ir = c->ir;
    uint32_t n = ir->nins;
    for (uint32_t k = 0; k < n; k++) {
        c->end[k] = k;
    }
    for (uint32_t k = 0; k < n; k++) {
        _PyTrace_Work.steps++;
        const _PyTraceIns *ins = &ir->ins[k];
        if (ins->op == _PyTRACE_OP_trace_Loop) {
            c->loop = k;
        }
        if (ins->op == _PyTRACE_OP_trace_Phi) {
            use_at(c, (_PyTraceRef)k, n);
        }
        /* A call's guard reads its snapshot after the call */
        uint32_t snap_at = is_call(ir, ins) ? k + 1 : k;
        _PyTraceUses it;
        _PyTraceUse u;
        _PyTraceUses_Ins(&it, ir, k, _PyTRACE_USES_ALL);
        while (_PyTraceUses_Next(&it, &u)) {
            switch (u.role) {
                case _PyTRACE_USE_ARG:
                    /* A phi's entry value moves at the loop, its backedge
                     * value at the backedge */
                    use_at(c, u.value, ins->op != _PyTRACE_OP_trace_Phi ? k
                                       : u.index == 0 ? c->loop : n);
                    break;
                case _PyTRACE_USE_KEEPER:
                    /* A keeper is not read */
                    continue;
                case _PyTRACE_USE_COMMITTED:
                    /* A committed home is not read */
                    continue;
                case _PyTRACE_USE_FRAME:
                    /* The root's pointer is the trace's frame, which the
                     * exit has */
                    if (u.index == 0) {
                        continue;
                    }
                    use_at(c, u.value, snap_at);
                    break;
                default:
                    use_at(c, u.value, snap_at);
                    break;
            }
            /* A snapshot reads a test as any other value: it stays a Bool */
            count_use(c, u.value);
        }
    }
    if (c->loop != UINT32_MAX) {
        for (uint32_t k = 0; k < c->loop; k++) {
            if (c->end[k] > c->loop) {
                c->end[k] = n;
            }
        }
    }
}

/* Forward linear scan (Poletto and Sarkar): each value gets a register or,
 * when none is free, the value whose interval ends last gives up its
 * register for its whole life.  An interval that crosses a call takes a
 * callee-saved register or a spill slot.  Results never share an operand's
 * register: intervals end strictly before the position they are freed at. */
static void
allocate(compiler *c)
{
    const _PyTraceIR *ir = c->ir;
    uint32_t n = ir->nins;
    /* calls[k]: the calls at positions below k */
    _PyTraceZone *zone = ir->zone;
    uint32_t *calls = _PyTraceZone_Alloc(zone, (n + 2) * sizeof(uint32_t));
    _PyTraceRef *active = _PyTraceZone_Alloc(zone, (n + 1) * sizeof(_PyTraceRef));
    /* The spilled intervals by the position they end at, each a list
     * through spill_next, and the slots of those that ended: a slot holds
     * one interval at a time (an exit reads a value from its slot while its
     * interval, extended by the snapshots, lasts).  Each spilled interval
     * is expired once, at its end. */
    _PyTraceRef *spill_head = _PyTraceZone_Alloc(zone, (n + 2) * sizeof(_PyTraceRef));
    _PyTraceRef *spill_next = _PyTraceZone_Alloc(zone, (n + 1) * sizeof(_PyTraceRef));
    uint16_t *free_slots = _PyTraceZone_Alloc(zone, (n + 1) * sizeof(uint16_t));
    uint32_t nfree = 0;
    if (calls == NULL || active == NULL || spill_head == NULL || spill_next == NULL ||
        free_slots == NULL) {
        FAIL(c, "out of memory");
    }
    memset(spill_head, 0xFF, (n + 2) * sizeof(_PyTraceRef));
    for (uint32_t k = 0; k < n; k++) {
        calls[k + 1] = calls[k] + (uint32_t)is_call(ir, &ir->ins[k]);
    }
    calls[n + 1] = calls[n];
    uint32_t nactive = 0;
    int gpr_owner[16], xmm_owner[16];
    for (int r = 0; r < 16; r++) {
        gpr_owner[r] = xmm_owner[r] = -1;
    }
#define SPILL(v) do {                                    \
        uint32_t end_ = c->end[v] < n ? c->end[v] : n;   \
        spill_next[v] = spill_head[end_];                \
        spill_head[end_] = (_PyTraceRef)(v);             \
    } while (0)
    for (uint32_t k = 0; k < n; k++) {
        _PyTrace_Work.steps++;
        /* Expire the intervals that ended before k: those in registers (a
         * bounded set), and the spilled ones that ended at k - 1 */
        for (uint32_t a = 0; a < nactive;) {
            _PyTraceRef v = active[a];
            _PyTrace_Work.queries++;
            if (c->end[v] < k) {
                _PyTraceLoc l = c->loc[v];
                if (l.where == _PyTRACE_LOC_GPR) {
                    gpr_owner[l.reg] = -1;
                }
                else if (l.where == _PyTRACE_LOC_XMM) {
                    xmm_owner[l.reg] = -1;
                }
                active[a] = active[--nactive];
                continue;
            }
            a++;
        }
        if (k > 0) {
            for (_PyTraceRef v = spill_head[k - 1]; v != _PyTRACE_NO_REF; v = spill_next[v]) {
                _PyTrace_Work.queries++;
                free_slots[nfree++] = c->loc[v].spill;
            }
        }
        const _PyTraceIns *ins = &ir->ins[k];
        if (!has_result(ins)) {
            continue;
        }
        /* Calls strictly inside the interval: k < p < end */
        uint32_t last = c->end[k] < n ? c->end[k] : n;
        int crosses = last > k + 1 && calls[last] - calls[k + 1] > 0;
        int xmm = ins->rep == _PyTRACE_REP_F64;
        int reg = -1;
        if (xmm) {
            for (int x = 0; x < NXMM_POOL && !crosses; x++) {
                if (xmm_owner[x] < 0) {
                    reg = x;
                    break;
                }
            }
        }
        else {
            for (size_t i = 0; i < Py_ARRAY_LENGTH(GPR_POOL); i++) {
                int r = GPR_POOL[i];
                if (gpr_owner[r] < 0 && (!crosses || CALLEE_SAVED(r))) {
                    reg = r;
                    break;
                }
            }
        }
        if (reg < 0 && !(xmm && crosses)) {
            /* Take the register of the interval that ends last, if it ends
             * after this one and its register suits this one */
            int victim = -1;
            for (uint32_t a = 0; a < nactive; a++) {
                _PyTraceRef v = active[a];
                _PyTrace_Work.queries++;
                _PyTraceLoc l = c->loc[v];
                int suits = xmm ? l.where == _PyTRACE_LOC_XMM
                                : l.where == _PyTRACE_LOC_GPR &&
                                  (!crosses || CALLEE_SAVED(l.reg));
                if (suits && c->end[v] > c->end[k] &&
                    (victim < 0 || c->end[v] > c->end[active[victim]])) {
                    victim = (int)a;
                }
            }
            if (victim >= 0) {
                _PyTraceRef v = active[victim];
                reg = c->loc[v].reg;
                /* A victim has held a register since its definition: its
                 * slot is new, no free slot is known free that far back */
                c->loc[v] = (_PyTraceLoc){_PyTRACE_LOC_SPILL, 0, (uint16_t)c->nspills++};
                SPILL(v);
                active[victim] = active[--nactive];
            }
        }
        if (reg < 0) {
            uint16_t slot = nfree ? free_slots[--nfree] : (uint16_t)c->nspills++;
            c->loc[k] = (_PyTraceLoc){_PyTRACE_LOC_SPILL, 0, slot};
            SPILL(k);
        }
        else if (xmm) {
            c->loc[k] = (_PyTraceLoc){_PyTRACE_LOC_XMM, (uint8_t)reg, 0};
            xmm_owner[reg] = k;
        }
        else {
            c->loc[k] = (_PyTraceLoc){_PyTRACE_LOC_GPR, (uint8_t)reg, 0};
            gpr_owner[reg] = k;
        }
        if (c->loc[k].where != _PyTRACE_LOC_SPILL) {
            active[nactive++] = (_PyTraceRef)k;
        }
        if (c->nspills > UINT16_MAX) {
            FAIL(c, "too many spill slots");
        }
    }
#undef SPILL
}

/* ---- Exits ------------------------------------------------------------ */

static int
new_exit(compiler *c, uint16_t snap)
{
    if (grow_array(c, (void **)&c->exits, &c->exits_cap, c->nexits,
                   sizeof(struct exit_site)) < 0) {
        return 0;
    }
    if (c->nexits >= c->max_exits) {
        compile_error(c, "more exits than the snapshots of its instructions");
        return 0;
    }
    c->exits[c->nexits] = (struct exit_site){new_label(c), snap, 0, c->at};
    return c->nexits++;
}

static int
returned_cont(const _PyTraceIR *ir, uint16_t snap)
{
    const _PyTraceSnap *s = &ir->snaps[snap];
    return s->kind == _PyTRACE_SNAP_CONT && ir->conts[s->cont].start == _PyTRACE_CONT_RETURNED;
}

/* The stress modes' test before exit e: under exits a countdown, under
 * deopt the exit's byte.  Not before a raise exit, whose exception exists
 * only when the guard really fails, nor before the call of a continuation
 * that reads what the call returned. */
static void
stress_check(compiler *c, int e)
{
    uint16_t snap = c->exits[e].snap;
    if (!_PyTrace_IsStress(c->stress) ||
        c->ir->snaps[snap].kind == _PyTRACE_SNAP_RAISE || returned_cont(c->ir, snap)) {
        return;
    }
    if (c->stress == _PyTRACE_EXITS) {
        mov_imm(c, R11, (int64_t)(uintptr_t)&c->trace->stress_state->countdown);
        /* dec dword [r11] */
        rex(c, 0, 0, 0, R11, 0);
        byte(c, 0xFF);
        mem(c, 1, R11, NO_INDEX, 1, 0);
        jcc(c, CC_E, c->exits[e].label);
    }
    else {
        mov_imm(c, R11, (int64_t)(uintptr_t)&c->trace->stress_state->taken[e]);
        /* cmp byte [r11], 0 */
        rex(c, 0, 0, 0, R11, 0);
        byte(c, 0x80);
        mem(c, 7, R11, NO_INDEX, 1, 0);
        byte(c, 0);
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
test_done(compiler *c, _PyTraceRef k, int cc)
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
const_imm32(compiler *c, _PyTraceRef v, int32_t *out)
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

/* dst = a OP b for the ALU ops (opcode: the r/m64, r64 form; digit: the
 * immediate form's) */
static void
alu(compiler *c, _PyTraceRef k, _PyTraceRef a, _PyTraceRef b, uint8_t opcode, int digit)
{
    int ra = use_gpr(c, a, R10);
    int dst = def_reg(c, k);
    int32_t imm;
    if (digit >= 0 && const_imm32(c, b, &imm)) {
        mov_rr(c, dst, ra);
        alu_imm(c, digit, dst, imm);
    }
    else {
        int rb = use_gpr(c, b, R11);
        mov_rr(c, dst, ra);
        if (opcode == 0xAF) {
            /* imul r64, r/m64 */
            rex(c, 1, dst, 0, rb, 0);
            byte(c, 0x0F);
            byte(c, 0xAF);
            modrm_rr(c, dst, rb);
        }
        else {
            rr(c, opcode, rb, dst);
        }
    }
    def_done(c, k, dst);
}

static void
shift(compiler *c, _PyTraceRef k, _PyTraceRef a, _PyTraceRef b, int digit)
{
    int32_t imm;
    int dst = def_reg(c, k);
    if (const_imm32(c, b, &imm)) {
        mov_rr(c, dst, use_gpr(c, a, R10));
        shift_imm(c, digit, dst, imm & 63);
        def_done(c, k, dst);
        return;
    }
    /* The count goes through cl: r10 = a, r11 = count, swapped with rcx.
     * Each operand loads into its own scratch: move_loc() stages a spilled
     * source through r10, which would overwrite a */
    mov_rr(c, R10, use_gpr(c, a, R10));
    mov_rr(c, R11, use_gpr(c, b, R11));
    rr(c, 0x87, R11, RCX);  // xchg rcx, r11
    rex(c, 1, 0, 0, R10, 0);
    byte(c, 0xD3);
    modrm_rr(c, digit, R10);
    rr(c, 0x87, R11, RCX);
    mov_rr(c, dst, R10);
    def_done(c, k, dst);
}

static void
compare(compiler *c, _PyTraceRef k, _PyTraceRef a, _PyTraceRef b, int cc)
{
    int ra = use_gpr(c, a, R10);
    int32_t imm;
    if (const_imm32(c, b, &imm)) {
        alu_imm(c, 7, ra, imm);
    }
    else {
        rr(c, 0x39, use_gpr(c, b, R11), ra);
    }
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
field_address(compiler *c, const _PyTraceAccess *access, int *member)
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
lower_load_field(compiler *c, _PyTraceRef k, const _PyTraceIns *ins)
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
lower_store_field(compiler *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    _PyTraceAccess access = _PyTraceIR_Access(c->ir, k);
    _PyTraceRef value = _PyTraceIR_StoredValue(c->ir, k);
    int member;
    address a = field_address(c, &access, &member);
    if (member && _PyTrace_Fields[access.field].shape == _PyTRACE_SHAPE_INLINE) {
        FAIL(c, "%%%u: a store to an inline field's address", k);
    }
    /* The address in r10, so that the value can use r11 */
    lea(c, R10, a.base, a.index, a.scale, a.disp);
    if (c->ir->ins[value].rep == _PyTRACE_REP_F64) {
        MOVSD_STORE(c, use_xmm(c, value, XMM_SCRATCH_A), R10, 0);
        return;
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
    if (has_result(ins)) {
        /* The old owner, before the store */
        _PyTraceLoc l = c->loc[k];
        int spilled = l.where != _PyTRACE_LOC_GPR;
        /* r10 and r11 are taken: a spilled result goes through a register
         * other than the value's, parked in the exit state meanwhile */
        int old = !spilled ? l.reg : rv == RAX ? RCX : RAX;
        if (spilled) {
            store(c, old, RSP, NO_INDEX, 1, (int32_t)c->state_off, 8);
        }
        load(c, old, R10, NO_INDEX, 1, 0, 8, 0);
        store(c, rv, R10, NO_INDEX, 1, 0, a.width);
        if (spilled) {
            store(c, old, RSP, NO_INDEX, 1, spill_disp(l.spill), 8);
            load(c, old, RSP, NO_INDEX, 1, (int32_t)c->state_off, 8, 0);
        }
        return;
    }
    store(c, rv, R10, NO_INDEX, 1, 0, a.width);
}

#define REFCNT_OFFSET ((int32_t)offsetof(PyObject, ob_refcnt))
#define REFCNT_WIDTH ((int)sizeof(((PyObject *)0)->ob_refcnt))

/* Whether word v owns no count where it is lowered: what its facts prove
 * there, not its ownership claim (which the verifier checks against them) */
static int
uncounted(compiler *c, _PyTraceRef v)
{
    return _PyTraceFacts_Uncounted(&c->facts, v, c->at);
}

/* inc or dec of the count of the object in r (digit 0 or 1) */
static void
count_op(compiler *c, int digit, int r)
{
    rex(c, REFCNT_WIDTH == 8, 0, 0, r, 0);
    byte(c, 0xFF);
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
count_test_of(compiler *c, _PyTraceRef v)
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
skip_uncounted(compiler *c, count_test t, int r, int label)
{
    switch (t) {
        case COUNT_NONE:
        case COUNT_BARE:
            return;
        case COUNT_TAG:
            /* An object word owns a count unless it has the immortal tag */
            rex(c, 0, 0, 0, r, 1);
            byte(c, 0xF6);                    // test r8, Py_TAG_REFCNT
            modrm_rr(c, 0, r);
            byte(c, Py_TAG_REFCNT);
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

/* Save the caller-saved registers around a cold call, in the exit state */
static void
save_caller_saved(compiler *c, int restore)
{
    int32_t gpr = (int32_t)(c->state_off + offsetof(_PyTraceExitState, gpr));
    int32_t xmm = (int32_t)(c->state_off + offsetof(_PyTraceExitState, xmm));
    for (size_t i = 0; i < Py_ARRAY_LENGTH(CALLER_SAVED_GPRS); i++) {
        int r = CALLER_SAVED_GPRS[i];
        if (restore) {
            load(c, r, RSP, NO_INDEX, 1, gpr + 8 * r, 8, 0);
        }
        else {
            store(c, r, RSP, NO_INDEX, 1, gpr + 8 * r, 8);
        }
    }
    for (int x = 0; x < NXMM_POOL; x++) {
        if (restore) {
            MOVSD_LOAD(c, x, RSP, xmm + 8 * x);
        }
        else {
            MOVSD_STORE(c, x, RSP, xmm + 8 * x);
        }
    }
}

static void
lower_dup(compiler *c, _PyTraceRef k, _PyTraceRef v)
{
    int dst = def_reg(c, k);
    mov_rr(c, dst, use_gpr(c, v, R10));
    if (!uncounted(c, v)) {
#ifdef Py_REF_DEBUG
        /* v's interval may end here, in a register the call clobbers: the
         * call gives the word back */
        mov_rr(c, RDI, dst);
        call_abs(c, (const void *)_PyTrace_RefDup);
        (void)count_op;
        (void)skip_uncounted;
        mov_rr(c, dst, RAX);
#else
        int done = new_label(c);
        skip_uncounted(c, count_test_of(c, v), dst, done);
        count_op(c, 0, dst);
        bind(c, done);
#endif
    }
    def_done(c, k, dst);
}

static void
lower_close(compiler *c, const _PyTraceIns *ins, _PyTraceRef v)
{
    if (uncounted(c, v)) {
        return;
    }
    int e = new_exit(c, ins->snap);
    if (c->failed) {
        return;
    }
#ifdef Py_REF_DEBUG
    mov_rr(c, RDI, use_gpr(c, v, R10));
    call_abs(c, (const void *)_PyTrace_RefClose);
    rr(c, 0x85, RAX, RAX);
    jcc(c, CC_NE, c->exits[e].label);
#else
    int r = use_gpr(c, v, R10);
    int done = new_label(c);
    int cold = new_label(c);
    skip_uncounted(c, count_test_of(c, v), r, done);
    count_op(c, 1, r);
    jcc(c, CC_E, cold);
    bind(c, done);
    if (grow_array(c, (void **)&c->colds, &c->colds_cap, c->ncolds, sizeof(cold_close)) == 0) {
        c->colds[c->ncolds++] = (cold_close){cold, done, (uint8_t)r, e};
    }
#endif
}

/* The zero path of a close, out of line */
static void
emit_cold_close(compiler *c, const cold_close *cc)
{
    bind(c, cc->label);
    if (cc->reg == R10) {
        /* A spilled object, loaded in r10: r10 survives no call */
        mov_rr(c, R11, R10);
    }
    save_caller_saved(c, 0);
    mov_rr(c, RDI, cc->reg == R10 ? R11 : cc->reg);
    call_abs(c, (const void *)_PyTrace_Dealloc);
    mov_rr(c, R11, RAX);
    save_caller_saved(c, 1);
    rex(c, 0, R11, 0, R11, 0);
    byte(c, 0x85);
    modrm_rr(c, R11, R11);                    // test r11d, r11d
    jcc(c, CC_NE, c->exits[cc->exit].label);
    jmp(c, cc->back);
}

/* A row called out of line: its operands in the SysV argument registers,
 * then a guard on the case it follows, then its payload */
static void
lower_call(compiler *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    /* Every row alike: its operands in order, whatever their names */
    const _PyTraceRef *args = _PyTraceIR_Operands(c->ir, ins);
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    move moves[_PyTRACE_MAX_ARGS];
    int ngpr = 0, nxmm = 0;
    for (int i = 0; i < ins->nargs; i++) {
        int xmm = c->ir->ins[args[i]].rep == _PyTRACE_REP_F64;
        if (!xmm && ngpr == (int)Py_ARRAY_LENGTH(SYSV_ARGS)) {
            FAIL(c, "%%%u: %s takes more than six integer operands", k, info->name);
        }
        _PyTraceLoc dst = xmm ? (_PyTraceLoc){_PyTRACE_LOC_XMM, (uint8_t)nxmm++, 0}
                              : (_PyTraceLoc){_PyTRACE_LOC_GPR, SYSV_ARGS[ngpr++], 0};
        moves[i] = (move){dst, c->loc[args[i]], xmm};
    }
    int e = -1;
    if (info->ncases > 1) {
        e = new_exit(c, ins->snap);
        if (c->failed) {
            return;
        }
        stress_check(c, e);
    }
    parallel_move(c, moves, ins->nargs);
    call_abs(c, info->call);
    if (e >= 0) {
        int64_t ncase = _PyTraceIR_Case(ins);
        alu_imm(c, 7, RAX, (int32_t)ncase);  // cmp rax, case
        unsigned int others = info->owned & ~(1u << ncase);
        if (others == 0 || returned_cont(c->ir, ins->snap)) {
            /* A continuation exit reads the case and payload in rax, rdx */
            jcc(c, CC_NE, c->exits[e].label);
        }
        else {
            /* Another case's payload may be an owner, which the exit drops */
            int hit = new_label(c);
            jcc(c, CC_E, hit);
            mov_rr(c, RDI, RAX);
            mov_rr(c, RSI, RDX);
            mov_imm(c, RDX, others);
            call_abs(c, (const void *)_PyTrace_DropPayload);
            jmp(c, c->exits[e].label);
            bind(c, hit);
        }
    }
    if (!has_result(ins)) {
        return;
    }
    int dst = def_reg(c, k);
    if (ins->rep == _PyTRACE_REP_F64) {
        movq_to_xmm(c, dst, RDX);
    }
    else {
        mov_rr(c, dst, RDX);
    }
    def_done(c, k, dst);
}

/* r11 = the pointer of frame i of snapshot s: the root's is the trace's
 * frame, saved at [rsp + 8]; a callee's is its push's result */
static void
load_snap_frame(compiler *c, const _PyTraceSnap *s, uint32_t i)
{
    if (i == 0) {
        load(c, R11, RSP, NO_INDEX, 1, 8, 8, 0);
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
 * stored) */
static void
lower_flush(compiler *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    const _PyTraceIR *ir = c->ir;
    const _PyTraceSnap *s = &ir->snaps[ins->snap];
    /* The homes by frame: at most _PyTrace_MAX_DEPTH + 1 passes */
    for (uint32_t i = 0; i < s->nframes; i++) {
        int based = 0;
        for (uint32_t h = 0; h < s->nhomes; h++) {
            const _PyTraceHome *home = &ir->homes[s->homes + h];
            if (home->frame != i || home->restore == _PyTRACE_RESTORE_KEEP) {
                continue;
            }
            /* A borrowed word that the facts prove uncounted (an inline
             * int a guard of an earlier pass established) is stored as it
             * is: its count is nobody's */
            if (home->restore != _PyTRACE_RESTORE_STORE &&
                !(home->restore == _PyTRACE_RESTORE_DUP && uncounted(c, home->value))) {
                FAIL(c, "%%%u: a flush of slot %u, which holds no owned word", k,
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
     * reads its operands through the word's address: instr_ptr is left */
    if (_PyTraceV_trace_Flush_of(ir, k).window) {
        return;
    }
    load_snap_frame(c, s, s->nframes - 1);
    load(c, R10, R11, NO_INDEX, 1, (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    lea(c, R10, R10, NO_INDEX, 1, (int32_t)(sizeof(_PyInstr) * s->word));
    store(c, R10, R11, NO_INDEX, 1, (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
}

static void
lower_const(compiler *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    int64_t value = _PyTraceV_trace_Const_in(c->ir, ins).value;
    if (ins->rep == _PyTRACE_REP_F64) {
        int x = def_reg(c, k);
        mov_imm(c, R11, value);
        movq_to_xmm(c, x, R11);
        def_done(c, k, x);
        return;
    }
    _PyTraceLoc l = c->loc[k];
    if (l.where == _PyTRACE_LOC_SPILL && value == (int32_t)value) {
        /* mov qword [rsp + slot], simm32 */
        rex(c, 1, 0, 0, RSP, 0);
        byte(c, 0xC7);
        mem(c, 0, RSP, NO_INDEX, 1, spill_disp(l.spill));
        imm32(c, (int32_t)value);
        return;
    }
    int dst = def_reg(c, k);
    mov_imm(c, dst, value);
    def_done(c, k, dst);
}

/* trace.Slot: the next region of the frame's struct slots, zeroed, and
 * its address.  Each slot has its own region: a slot lives until the
 * trace's frame does */
static void
lower_slot(compiler *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    int64_t size = _PyTraceV_trace_Slot_in(c->ir, ins).size;
    int32_t at = (int32_t)(c->slots_off + c->slot_next);
    c->slot_next += (uint32_t)_Py_SIZE_ROUND_UP(size, 16);
    assert(c->slot_next <= c->slots_size);
    for (int64_t i = 0; i < size; i += 8) {
        /* mov qword [rsp + at + i], 0 */
        rex(c, 1, 0, 0, RSP, 0);
        byte(c, 0xC7);
        mem(c, 0, RSP, NO_INDEX, 1, at + (int32_t)i);
        imm32(c, 0);
    }
    int dst = def_reg(c, k);
    lea(c, dst, RSP, NO_INDEX, 1, at);
    def_done(c, k, dst);
}

/* dst = constant word of a 64-bit immediate op: dst OP= imm */
static void
alu_imm64(compiler *c, int digit, int dst, uint64_t v)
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
bool_join(compiler *c, _PyTraceRef k, int no)
{
    int done = new_label(c);
    _PyTraceLoc l = c->loc[k];
    if (l.where == _PyTRACE_LOC_GPR) {
        mov_imm(c, l.reg, 1);
        jmp(c, done);
        bind(c, no);
        mov_imm(c, l.reg, 0);
    }
    else {
        rex(c, 1, 0, 0, RSP, 0);
        byte(c, 0xC7);
        mem(c, 0, RSP, NO_INDEX, 1, spill_disp(l.spill));
        imm32(c, 1);
        jmp(c, done);
        bind(c, no);
        rex(c, 1, 0, 0, RSP, 0);
        byte(c, 0xC7);
        mem(c, 0, RSP, NO_INDEX, 1, spill_disp(l.spill));
        imm32(c, 0);
    }
    bind(c, done);
}

/* Jump to no unless word v is an inline float: v - OFFSET < INT_BASE - OFFSET */
static void
inline_float_test(compiler *c, _PyTraceRef v, int no)
{
    move_loc(c, (_PyTraceLoc){_PyTRACE_LOC_GPR, R10, 0}, c->loc[v], 0);
    alu_imm64(c, 5, R10, Py_DOUBLE_OFFSET);
    alu_imm64(c, 7, R10, Py_INT_BASE - Py_DOUBLE_OFFSET);
    jcc(c, CC_AE, no);
}

static void
lower_val(compiler *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    const _PyTraceIR *ir = c->ir;
    int dst;
    switch (ins->op) {
        case _PyTRACE_OP_val_BothInlineInt: {
            /* (a & b) >= Py_INT_BASE: the top 13 bits all set */
            _PyTraceV_val_BothInlineInt v = _PyTraceV_val_BothInlineInt_of(ir, k);
            move_loc(c, (_PyTraceLoc){_PyTRACE_LOC_GPR, R10, 0}, c->loc[v.a], 0);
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
                move_loc(c, (_PyTraceLoc){_PyTRACE_LOC_GPR, R10, 0}, c->loc[v.a], 0);
                alu_imm64(c, 5, R10, Py_DOUBLE_OFFSET);
                alu_imm64(c, 7, R10, Py_INT_BASE - Py_DOUBLE_OFFSET);
                test_done(c, k, CC_B);
                return;
            }
            int no = new_label(c);
            inline_float_test(c, v.a, no);
            inline_float_test(c, v.b, no);
            bool_join(c, k, no);
            return;
        }
        case _PyTRACE_OP_val_IsObject: {
            /* bits < 2**48 */
            _PyTraceV_val_IsObject v = _PyTraceV_val_IsObject_of(ir, k);
            move_loc(c, (_PyTraceLoc){_PyTRACE_LOC_GPR, R10, 0}, c->loc[v.v], 0);
            shift_imm(c, 5, R10, 48);
            test_done(c, k, CC_E);
            return;
        }
        case _PyTRACE_OP_val_IsTaggedIndex: {
            /* bits - Py_INDEX_BASE < 2**48 */
            _PyTraceV_val_IsTaggedIndex v = _PyTraceV_val_IsTaggedIndex_of(ir, k);
            move_loc(c, (_PyTraceLoc){_PyTRACE_LOC_GPR, R10, 0}, c->loc[v.c], 0);
            alu_imm64(c, 5, R10, Py_INDEX_BASE);
            shift_imm(c, 5, R10, 48);
            test_done(c, k, CC_E);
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
                move_loc(c, (_PyTraceLoc){_PyTRACE_LOC_GPR, R10, 0}, c->loc[v], 0);
                shift_imm(c, 4, R10, Py_INT_SHIFT);
                shift_imm(c, 7, R10, Py_INT_SHIFT);
                sse_rr(c, 0xF2, 1, 0x2A, x, R10);   // cvtsi2sd x, r10
                def_done(c, k, x);
                return;
            }
            int is_int = new_label(c), done = new_label(c);
            move_loc(c, (_PyTraceLoc){_PyTRACE_LOC_GPR, R10, 0},
                     c->loc[_PyTraceV_val_AsDouble_of(ir, k).v], 0);
            mov_imm(c, R11, (int64_t)Py_INT_BASE);
            rr(c, 0x39, R11, R10);
            jcc(c, CC_AE, is_int);
            alu_imm64(c, 5, R10, Py_DOUBLE_OFFSET);
            movq_to_xmm(c, x, R10);
            jmp(c, done);
            bind(c, is_int);
            shift_imm(c, 4, R10, Py_INT_SHIFT);
            shift_imm(c, 7, R10, Py_INT_SHIFT);
            sse_rr(c, 0xF2, 1, 0x2A, x, R10);   // cvtsi2sd x, r10
            bind(c, done);
            def_done(c, k, x);
            return;
        }
        case _PyTRACE_OP_val_FloatWord: {
            /* hit: the double's bits plus the offset; NaN exits */
            _PyTraceV_val_FloatWord v = _PyTraceV_val_FloatWord_of(ir, k);
            if (v.ncase != 0) {
                FAIL(c, "%%%u: val.FloatWord follows its cold case", k);
            }
            int e = new_exit(c, ins->snap);
            if (c->failed) {
                return;
            }
            stress_check(c, e);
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
            FAIL(c, "%%%u: %s has no machine lowering", k, _PyTrace_Ops[ins->op].name);
    }
    def_done(c, k, dst);
}

/* x = a OP b on doubles (opcode: addsd 58, mulsd 59, subsd 5C, divsd 5E) */
static void
lower_doubles(compiler *c, _PyTraceRef k, _PyTraceRef va, _PyTraceRef vb, uint8_t opcode)
{
    int a = use_xmm(c, va, XMM_SCRATCH_A);
    int b = use_xmm(c, vb, XMM_SCRATCH_B);
    int x = def_reg(c, k);
    movsd_rr(c, x, a);
    sse_rr(c, 0xF2, 0, opcode, x, b);
    def_done(c, k, x);
}

/* The exit that a primitive's unfollowed cases take (a fused guard, jit.md
 * 6.4): its label, or -1 after a failure */
static int
case_exit(compiler *c, _PyTraceRef k, int64_t ncase)
{
    if (ncase != 0) {
        compile_error(c, "%%%u: %s follows a cold case", k,
                      _PyTrace_Ops[c->ir->ins[k].op].name);
        return -1;
    }
    int e = new_exit(c, c->ir->ins[k].snap);
    if (c->failed) {
        return -1;
    }
    stress_check(c, e);
    return c->exits[e].label;
}

/* dst = a OP b, leaving through the exit on signed overflow (the fits case
 * of arith.AddChecked and arith.SubChecked) */
static void
checked_alu(compiler *c, _PyTraceRef k, _PyTraceRef a, _PyTraceRef b, int64_t ncase,
            uint8_t opcode, int digit)
{
    int exit = case_exit(c, k, ncase);
    if (exit < 0) {
        return;
    }
    int ra = use_gpr(c, a, R10);
    int dst = def_reg(c, k);
    int32_t imm;
    mov_rr(c, dst, ra);
    if (const_imm32(c, b, &imm)) {
        alu_imm(c, digit, dst, imm);
    }
    else {
        rr(c, opcode, use_gpr(c, b, R11), dst);
    }
    jcc(c, CC_O, exit);
    def_done(c, k, dst);
}

/* cmovcc dst, src */
static void
cmov(compiler *c, int cc, int dst, int src)
{
    rex(c, 1, dst, 0, src, 0);
    byte(c, 0x0F);
    byte(c, (uint8_t)(0x40 | cc));
    modrm_rr(c, dst, src);
}

/* cmp word r, the 64-bit constant w (through r11) */
static void
cmp_word(compiler *c, int r, uint64_t w)
{
    mov_imm(c, R11, (int64_t)w);
    rr(c, 0x39, R11, r);
}

/* r10 = a and r11 = b, each loaded into its own scratch (shift()) */
static void
scratch_pair(compiler *c, _PyTraceRef a, _PyTraceRef b)
{
    mov_rr(c, R10, use_gpr(c, a, R10));
    mov_rr(c, R11, use_gpr(c, b, R11));
}

/* The int51s of r10 and r11, unscaled and divided as C does: r10 the
 * truncated quotient, rdx the remainder, r11 the divisor.  idiv needs rax
 * and rdx: rax is swapped with r10 around it and rdx pushed, so the caller
 * pops rdx before it leaves or exits.  int51 division does not trap. */
static void
divide_scratch(compiler *c)
{
    shift_imm(c, 7, R10, Py_INT_SHIFT);
    shift_imm(c, 7, R11, Py_INT_SHIFT);
    push(c, RDX);
    rr(c, 0x87, R10, RAX);          // xchg rax, r10
    byte(c, 0x48);                  // cqo
    byte(c, 0x99);
    rex(c, 1, 0, 0, R11, 0);        // idiv r11
    byte(c, 0xF7);
    modrm_rr(c, 7, R11);
    rr(c, 0x87, R10, RAX);
}

/* The rows of lib/arith.rop whose C needs idiv or a variable-count shift,
 * arith.FoldFromEnd and val.CursorIsVacant: the instructions of their C
 * definitions, which test_trace_backend compares them with.  Every
 * unfollowed case leaves through the one exit, taken with nothing pushed. */
static void
lower_scaled(compiler *c, _PyTraceRef k, const _PyTraceIns *ins)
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
            int exact = new_label(c);
            rr(c, 0x85, RDX, RDX);
            jcc(c, CC_E, exact);
            rr(c, 0x31, R11, RDX);          // xor rdx, r11
            jcc(c, CC_NS, exact);
            alu_imm(c, 5, R10, 1);
            bind(c, exact);
            pop(c, RDX);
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
            int done = new_label(c);
            rr(c, 0x85, RDX, RDX);
            jcc(c, CC_E, done);
            mov_rr(c, R10, RDX);
            rr(c, 0x31, R11, R10);          // xor r10, r11
            jcc(c, CC_NS, done);
            rr(c, 0x01, R11, RDX);          // add rdx, r11
            bind(c, done);
            mov_rr(c, R10, RDX);
            pop(c, RDX);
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
            int zero = new_label(c);
            rr(c, 0x85, R10, R10);
            jcc(c, CC_E, zero);
            alu_imm(c, 7, R11, 63);
            jcc(c, CC_G, exit);
            /* r10 = (a << count) >> count - a, which is 0 when the shift
             * fits; r11 = a << count */
            push(c, RCX);
            mov_rr(c, RCX, R11);
            mov_rr(c, R11, R10);
            rex(c, 1, 0, 0, R10, 0);        // shl r10, cl
            byte(c, 0xD3);
            modrm_rr(c, 4, R10);
            rex(c, 1, 0, 0, R10, 0);        // sar r10, cl
            byte(c, 0xD3);
            modrm_rr(c, 7, R10);
            rr(c, 0x29, R11, R10);          // sub r10, r11
            rex(c, 1, 0, 0, R11, 0);        // shl r11, cl
            byte(c, 0xD3);
            modrm_rr(c, 4, R11);
            pop(c, RCX);
            rr(c, 0x85, R10, R10);
            jcc(c, CC_NE, exit);
            mov_rr(c, R10, R11);
            bind(c, zero);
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
            int counted = new_label(c);
            alu_imm(c, 7, R11, 63);
            jcc(c, CC_LE, counted);
            mov_imm(c, R11, 63);
            bind(c, counted);
            rr(c, 0x87, R11, RCX);          // xchg rcx, r11
            rex(c, 1, 0, 0, R10, 0);        // sar r10, cl
            byte(c, 0xD3);
            modrm_rr(c, 7, R10);
            rr(c, 0x87, R11, RCX);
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
lower_numeric(compiler *c, _PyTraceRef k, const _PyTraceIns *ins)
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
            rex(c, 1, R11, 0, ra, 0);       // imul r11, ra
            byte(c, 0x0F);
            byte(c, 0xAF);
            modrm_rr(c, R11, ra);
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
            rex(c, 1, 0, 0, dst, 0);        // neg dst
            byte(c, 0xF7);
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
            int no = new_label(c);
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
            int no = new_label(c);
            int ra = use_gpr(c, v.a, R10);
            cmp_word(c, ra, Py_DOUBLE_OFFSET);
            jcc(c, CC_B, no);
            int rb = use_gpr(c, v.b, R10);
            cmp_word(c, rb, Py_DOUBLE_OFFSET);
            jcc(c, CC_B, no);
            move_loc(c, (_PyTraceLoc){_PyTRACE_LOC_GPR, R10, 0}, c->loc[v.a], 0);
            rr(c, 0x21, use_gpr(c, v.b, R11), R10);
            cmp_word(c, R10, Py_INT_BASE);
            jcc(c, CC_AE, no);
            bool_join(c, k, no);
            return;
        }
        case _PyTRACE_OP_val_ExactBool: {
            _PyTraceV_val_ExactBool v = _PyTraceV_val_ExactBool_of(ir, k);
            int yes = new_label(c), no = new_label(c);
            int r = use_gpr(c, v.v, R10);
            cmp_word(c, r, PyValue_True.bits);
            jcc(c, CC_E, yes);
            cmp_word(c, r, PyValue_False.bits);
            jcc(c, CC_NE, no);
            bind(c, yes);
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
            FAIL(c, "%%%u: %s has no machine lowering", k, _PyTrace_Ops[ins->op].name);
    }
}

static void
emit_moves_to_phis(compiler *c, int backedge)
{
    const _PyTraceIR *ir = c->ir;
    move moves[64];
    int n = 0;
    for (uint32_t k = c->loop + 1;
         k < ir->nins && ir->ins[k].op == _PyTRACE_OP_trace_Phi; k++)
    {
        if (n == (int)Py_ARRAY_LENGTH(moves)) {
            FAIL(c, "more than 64 phis");
        }
        _PyTraceV_trace_Phi phi = _PyTraceV_trace_Phi_of(ir, k);
        _PyTraceRef src = backedge ? phi.back : phi.entry;
        moves[n++] = (move){c->loc[k], c->loc[src], ir->ins[k].rep == _PyTRACE_REP_F64};
    }
    parallel_move(c, moves, n);
}

static void epilogue(compiler *c);

/* One pass of a root's loop header: inc dword [rip + iterations] */
static void
count_pass(compiler *c)
{
    if (c->trace->iterations != NULL) {
        byte(c, 0xFF);
        byte(c, 0x05);
        rel32_to(c, -1, (uintptr_t)c->trace->iterations);
    }
}

static void
lower(compiler *c, _PyTraceRef k)
{
    const _PyTraceIR *ir = c->ir;
    const _PyTraceIns *ins = &ir->ins[k];
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    if (info->lowering == _PyTRACE_LOWER_CALL) {
        lower_call(c, k, ins);
        return;
    }
    if (info->lowering != _PyTRACE_LOWER_MACHINE) {
        FAIL(c, "%%%u: %s is not lowered", k, info->name);
    }
    switch (ins->op) {
        case _PyTRACE_OP_trace_Const:
            lower_const(c, k, ins);
            return;
        case _PyTRACE_OP_trace_Slot:
            lower_slot(c, k, ins);
            return;
        case _PyTRACE_OP_trace_Thread:
        case _PyTRACE_OP_trace_Frame: {
            int dst = def_reg(c, k);
            load(c, dst, RSP, NO_INDEX, 1, ins->op == _PyTRACE_OP_trace_Thread ? 0 : 8, 8, 0);
            def_done(c, k, dst);
            return;
        }
        case _PyTRACE_OP_trace_Arg:
            load(c, R11, RSP, NO_INDEX, 1, 0, 8, 0);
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
            load(c, R11, RSP, NO_INDEX, 1, 8, 8, 0);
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
            byte(c, 0x31);
            modrm_rr(c, RAX, RAX);              // xor eax, eax
            epilogue(c);
            byte(c, 0xC3);
            return;
        case _PyTRACE_OP_trace_Loop:
            emit_moves_to_phis(c, 0);
            bind(c, c->loop_label);
            count_pass(c);
            return;
        case _PyTRACE_OP_trace_Phi:
            return;
        case _PyTRACE_OP_trace_Guard: {
            int e = new_exit(c, ins->snap);
            if (c->failed) {
                return;
            }
            _PyTraceRef cond = _PyTraceV_trace_Guard_of(ir, k).cond;
            if (c->fused_value == cond) {
                c->fused_value = _PyTRACE_NO_REF;
                jcc(c, negate(c->fused_cc), c->exits[e].label);
                return;
            }
            stress_check(c, e);
            int r = use_gpr(c, cond, R10);
            rr(c, 0x85, r, r);
            jcc(c, CC_E, c->exits[e].label);
            return;
        }
        case _PyTRACE_OP_trace_PollGuard: {
            int e = new_exit(c, ins->snap);
            if (c->failed) {
                return;
            }
            stress_check(c, e);
            load(c, R11, RSP, NO_INDEX, 1, 0, 8, 0);
            /* test qword [r11 + eval_breaker], events mask */
            rex(c, 1, 0, 0, R11, 0);
            byte(c, 0xF7);
            mem(c, 0, R11, NO_INDEX, 1, (int32_t)offsetof(PyThreadState, eval_breaker));
            imm32(c, (int32_t)_PY_EVAL_EVENTS_MASK);
            jcc(c, CC_NE, c->exits[e].label);
            return;
        }
        case _PyTRACE_OP_trace_Exit:
        case _PyTRACE_OP_trace_Link: {
            /* A link leaves as an exit does; the manager sets the exit's
             * link to its tree's root (jit.md 6.11) */
            int e = new_exit(c, ins->snap);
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
            load(c, R11, RSP, NO_INDEX, 1, 0, 8, 0);
            lea(c, R10, RSP, NO_INDEX, 1, -RESIDUAL_STACK);
            rex(c, 1, R10, 0, R11, 0);
            byte(c, 0x3B);      // cmp r10, [r11 + c_stack_soft_limit]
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

static int
saves_registers(compiler *c)
{
    return c->kernel || TAIL_SAVES;
}

static void
prologue(compiler *c)
{
    static const uint8_t ENDBR64[4] = {0xF3, 0x0F, 0x1E, 0xFA};
    bytes(c, ENDBR64, sizeof(ENDBR64));
    c->npushes = saves_registers(c) ? (int)Py_ARRAY_LENGTH(PUSHED) : 0;
    for (int i = 0; i < c->npushes; i++) {
        push(c, PUSHED[i]);
        cfi(c, CFI_OFFSET_CFA, 0, (uint32_t)(8 + 8 * (i + 1)));
        cfi(c, CFI_SAVED, PUSHED[i], (uint32_t)(i + 2));
    }
    /* sub rsp, frame_size */
    rex(c, 1, 0, 0, RSP, 0);
    byte(c, 0x81);
    modrm_rr(c, 5, RSP);
    imm32(c, (int32_t)c->frame_size);
    cfi(c, CFI_OFFSET_CFA, 0, (uint32_t)(8 + 8 * c->npushes + c->frame_size));
    /* The entry's first two arguments: tstate and frame, or in and out */
    store(c, c->kernel ? RDI : TAIL_ARGS[0], RSP, NO_INDEX, 1, 0, 8);
    store(c, c->kernel ? RSI : TAIL_ARGS[1], RSP, NO_INDEX, 1, 8, 8);
}

/* Restore rsp and the pushed registers; the caller then returns or jumps.
 * The unwind rows around it are remembered and restored, because code
 * that runs on the full frame follows. */
static void
epilogue(compiler *c)
{
    cfi(c, CFI_REMEMBER, 0, 0);
    rex(c, 1, 0, 0, RSP, 0);
    byte(c, 0x81);
    modrm_rr(c, 0, RSP);
    imm32(c, (int32_t)c->frame_size);
    cfi(c, CFI_OFFSET_CFA, 0, (uint32_t)(8 + 8 * c->npushes));
    for (int i = c->npushes - 1; i >= 0; i--) {
        pop(c, PUSHED[i]);
        cfi(c, CFI_OFFSET_CFA, 0, (uint32_t)(8 + 8 * i));
    }
}

static void
emit_exits(compiler *c)
{
    int handler = new_label(c);
    for (int e = 0; e < c->nexits; e++) {
        bind(c, c->exits[e].label);
        /* mov dword [rsp + 16], e */
        byte(c, 0xC7);
        mem(c, 0, RSP, NO_INDEX, 1, 16);
        imm32(c, e);
        jmp(c, handler);
    }
    bind(c, handler);
    if (c->kernel) {
        /* A kernel returns the exit's number + 1 */
        load(c, RAX, RSP, NO_INDEX, 1, 16, 4, 0);
        alu_imm(c, 0, RAX, 1);
        epilogue(c);
        byte(c, 0xC3);
        cfi(c, CFI_RESTORE, 0, 0);
        return;
    }
    int32_t state = (int32_t)c->state_off;
    int32_t gpr = state + (int32_t)offsetof(_PyTraceExitState, gpr);
    int32_t xmm = state + (int32_t)offsetof(_PyTraceExitState, xmm);
    for (int r = 0; r < 16; r++) {
        if (r != RSP) {
            store(c, r, RSP, NO_INDEX, 1, gpr + 8 * r, 8);
        }
    }
    for (int x = 0; x < 16; x++) {
        MOVSD_STORE(c, x, RSP, xmm + 8 * x);
    }
    lea(c, R11, RSP, NO_INDEX, 1, SPILL_OFF);
    store(c, R11, RSP, NO_INDEX, 1, state + (int32_t)offsetof(_PyTraceExitState, spills), 8);
    load(c, RDI, RSP, NO_INDEX, 1, 0, 8, 0);
    load(c, RSI, RSP, NO_INDEX, 1, 8, 8, 0);
    mov_imm(c, RDX, (int64_t)(uintptr_t)c->trace);
    load(c, RCX, RSP, NO_INDEX, 1, 16, 4, 0);
    lea(c, R8, RSP, NO_INDEX, 1, state);
    call_abs(c, (const void *)_PyTrace_Exit);
    load(c, TAIL_ARGS[1], RSP, NO_INDEX, 1,
         state + (int32_t)offsetof(_PyTraceExitState, out_frame), 8, 0);
    load(c, TAIL_ARGS[2], RSP, NO_INDEX, 1,
         state + (int32_t)offsetof(_PyTraceExitState, out_next), 8, 0);
    load(c, TAIL_ARGS[3], RSP, NO_INDEX, 1,
         state + (int32_t)offsetof(_PyTraceExitState, out_word), 8, 0);
    load(c, TAIL_ARGS[0], RSP, NO_INDEX, 1, 0, 8, 0);
    epilogue(c);
    /* jmp rax */
    byte(c, 0xFF);
    modrm_rr(c, 4, RAX);
    cfi(c, CFI_RESTORE, 0, 0);
}

static size_t
write_frame(compiler *c, uint8_t *buffer, size_t code_size)
{
    _PyJitUnwind u;
    _PyJitUnwind_Begin(&u, buffer, code_size);
    uint32_t at = 0;
    for (int i = 0; i < c->ncfi; i++) {
        cfi_row *row = &c->cfi[i];
        _PyJitUnwind_Advance(&u, row->at - at);
        at = row->at;
        switch (row->op) {
            case CFI_OFFSET_CFA:
                _PyJitUnwind_DefCfaOffset(&u, row->value);
                break;
            case CFI_SAVED:
                _PyJitUnwind_Offset(&u, row->reg, row->value);
                break;
            case CFI_REMEMBER:
                _PyJitUnwind_RememberState(&u);
                break;
            case CFI_RESTORE:
                _PyJitUnwind_RestoreState(&u);
                break;
        }
    }
    _PyJitUnwind_End(&u);
    return _PyJitUnwind_Terminate(&u);
}

/* ---- The compiled trace ----------------------------------------------- */

/* The next n items of size bytes in the trace's block, zeroed, or NULL if
 * the block is full (it holds what trace_block_size() counted) */
static void *
take(compiler *c, size_t n, size_t size, size_t align)
{
    uintptr_t at = _Py_SIZE_ROUND_UP((uintptr_t)c->pool, align);
    size_t bytes = n * size;
    if ((uintptr_t)c->pool_end < at || (size_t)((uintptr_t)c->pool_end - at) < bytes) {
        return NULL;
    }
    c->pool = (char *)at + bytes;
    return (void *)at;
}
#define TAKE(c, n, T) ((T *)take((c), (n), sizeof(T), _Alignof(T)))

/* What the exits of ir need beyond the trace's header, in bytes, and how
 * many exits there can be: one per instruction with a snapshot, each with
 * its own copy of the snapshot's frames, homes, releases and continuation */
static size_t
exits_size(const _PyTraceIR *ir, int *max_exits)
{
    size_t bytes = 0;
    int n = 0;
#define NEED(count, T) (bytes += (size_t)(count) * sizeof(T) + _Alignof(T) - 1)
    for (uint32_t k = 0; k < ir->nins; k++) {
        if (ir->ins[k].snap == _PyTRACE_NO_SNAP) {
            continue;
        }
        const _PyTraceSnap *s = &ir->snaps[ir->ins[k].snap];
        n++;
        NEED(s->nframes, _PyTraceLoc);
        NEED(s->nhomes, _PyTraceExitHome);
        NEED(s->nreleases, _PyTraceLoc);
        if (s->kind == _PyTRACE_SNAP_CONT) {
            NEED(1, _PyTraceExitCont);
            NEED(ir->conts[s->cont].nvalues, _PyTraceLoc);
            NEED(ir->conts[s->cont].nvalues, uint16_t);
        }
    }
#undef NEED
    *max_exits = n;
    return bytes;
}

/* A continuation exit's start, with the locations of what it reads */
static int
exit_cont(compiler *c, const _PyTraceSnap *s, _PyTraceExitInfo *x)
{
    if (s->kind != _PyTRACE_SNAP_CONT) {
        return 0;
    }
    const _PyTraceIR *ir = c->ir;
    const _PyTraceCont *cont = &ir->conts[s->cont];
    _PyTraceExitCont *xc = TAKE(c, 1, _PyTraceExitCont);
    if (xc == NULL) {
        return -1;
    }
    x->cont = xc;
    *xc = (_PyTraceExitCont){cont->handler, cont->block, cont->op, cont->start, cont->ncase};
    if (cont->payload != _PyTRACE_NO_REF) {
        xc->payload = c->loc[cont->payload];
    }
    if (cont->out != _PyTRACE_NO_REF) {
        xc->out = c->loc[cont->out];
    }
    xc->values = TAKE(c, cont->nvalues, _PyTraceLoc);
    xc->index = TAKE(c, cont->nvalues, uint16_t);
    if ((xc->index == NULL || xc->values == NULL) && cont->nvalues != 0) {
        return -1;
    }
    xc->nvalues = cont->nvalues;
    for (uint32_t i = 0; i < cont->nvalues; i++) {
        const _PyTraceContValue *v = &ir->cont_values[cont->values + i];
        xc->index[i] = v->index;
        xc->values[i] = c->loc[v->value];
    }
    return 0;
}

/* The kind of the word an exit at instruction at writes for v (home_word()
 * in trace_exit.c): what a side trace from the exit knows of the home at its
 * start.  A double is not NaN (the verifier proves it), so its word is an
 * inline float; an immortal kind includes NULL. */
static uint8_t
written_kind(compiler *c, _PyTraceRef v, uint32_t at)
{
    switch (c->ir->ins[v].rep) {
        case _PyTRACE_REP_SCALED:
            return _PyTRACE_KIND_INT;
        case _PyTRACE_REP_F64:
            return _PyTRACE_KIND_FLOAT;
        case _PyTRACE_REP_SIZE:
            return _PyTRACE_KIND_INDEX;
        case _PyTRACE_REP_BOOL:
            return _PyTRACE_KIND_OBJECT;
        case _PyTRACE_REP_WORD: {
            uint8_t kind = (uint8_t)_PyTraceFacts_Kind(&c->facts, v, at);
            return kind == _PyTRACE_KIND_IMMORTAL ? _PyTRACE_KIND_ANY : kind;
        }
    }
    return _PyTRACE_KIND_ANY;
}

/* Fill the trace's exits (already in its block) from the exit sites */
static int
exit_infos(compiler *c)
{
    const _PyTraceIR *ir = c->ir;
    _PyTraceExitInfo *exits = c->trace->exits;
    for (int e = 0; e < c->nexits; e++) {
        const _PyTraceSnap *s = &ir->snaps[c->exits[e].snap];
        _PyTraceExitInfo *x = &exits[e];
        x->kind = s->kind;
        x->word = s->word;
        x->raise_entry = s->raise_entry;
        x->nreleases = s->nreleases;
        x->end = c->exits[e].end;
        x->nframes = s->nframes;
        x->frames = TAKE(c, s->nframes, _PyTraceLoc);
        x->homes = TAKE(c, s->nhomes, _PyTraceExitHome);
        x->releases = TAKE(c, s->nreleases, _PyTraceLoc);
        if ((x->frames == NULL && s->nframes != 0) ||
            (x->homes == NULL && s->nhomes != 0) ||
            (x->releases == NULL && s->nreleases != 0) || exit_cont(c, s, x) < 0) {
            return -1;
        }
        /* The root's pointer is the trace's frame, which the exit has */
        for (uint32_t i = 1; i < s->nframes; i++) {
            x->frames[i] = c->loc[ir->frames[s->frames + i].frame];
        }
        for (uint32_t h = 0; h < s->nhomes; h++) {
            const _PyTraceHome *home = &ir->homes[s->homes + h];
            if (home->restore == _PyTRACE_RESTORE_KEEP) {
                continue;
            }
            x->homes[x->nhomes++] = (_PyTraceExitHome){
                home->slot, home->frame, home->restore,
                written_kind(c, home->value, c->exits[e].at), c->loc[home->value]};
        }
        for (uint32_t r = 0; r < s->nreleases; r++) {
            x->releases[r] = c->loc[ir->releases[s->releases + r]];
        }
    }
    return 0;
}

void
_PyCompiledTrace_Free(_PyCompiledTrace *trace)
{
    if (trace == NULL) {
        return;
    }
    if (trace->code.start != NULL) {
        /* The unwinder reads the frame to forget it: deregister first */
        _PyJitUnwind_Deregister(&trace->unwind);
        _PyJitMemory_Free(&trace->code);
    }
    if (trace->iterations != NULL) {
        _PyTrace_SlotFree(_PyInterpreterState_GET(), trace->iterations);
    }
    for (uint32_t i = 0; i < trace->ninlined; i++) {
        Py_DECREF(trace->inlined[i]);
    }
    PyMem_RawFree(trace);
}

static void
free_base(_PyTrace *base)
{
    _PyCompiledTrace_Free((_PyCompiledTrace *)base);
}

/* The trace's name for gdb and the perf map */
static void
trace_name(char *name, size_t size, PyCodeObject *root, uint32_t anchor)
{
    PyOS_snprintf(name, size, "py::trace:kernel");
    if (root == NULL) {
        return;
    }
    PyObject *exc = PyErr_GetRaisedException();
    const char *qualname = PyUnicode_AsUTF8(root->co_qualname);
    const char *filename = PyUnicode_AsUTF8(root->co_filename);
    if (qualname != NULL && filename != NULL) {
        PyOS_snprintf(name, size, "py::trace:%s:%s:%u", qualname, filename, anchor);
    }
    PyErr_Clear();
    PyErr_SetRaisedException(exc);
}

/* Place the code and its frame in code memory, and resolve the jumps */
static int
place(compiler *c)
{
    _PyCompiledTrace *t = c->trace;
    size_t frame_offset = _Py_SIZE_ROUND_UP(c->len, 8);
    size_t bound = 128 + (size_t)c->ncfi * 16;
    uint8_t *frame = _PyTraceZone_Alloc(c->ir->zone, bound);
    if (frame == NULL) {
        compile_error(c, "out of memory");
        return -1;
    }
    size_t frame_size = write_frame(c, frame, c->len);
    assert(frame_size <= bound);
    if (_PyJitMemory_Alloc(frame_offset + frame_size, &t->code) < 0) {
        compile_error(c, "no code memory for the trace");
        return -1;
    }
    uint8_t *base = t->code.start;
    memcpy(base, c->code, c->len);
    memset(base + c->len, 0xCC, frame_offset - c->len);
    memcpy(base + frame_offset, frame, frame_size);
    for (int i = 0; i < c->nfixups; i++) {
        fixup *f = &c->fixups[i];
        uintptr_t target = f->label >= 0 ? (uintptr_t)(base + c->labels[f->label]) : f->target;
        int64_t rel = (int64_t)(target - (uintptr_t)(base + f->at + 4));
        if (rel != (int32_t)rel) {
            /* Code memory is placed within reach of libpython's text, where
             * every target of a trace is */
            compile_error(c, "a call does not reach its target");
            return -1;
        }
        int32_t r32 = (int32_t)rel;
        memcpy(base + f->at, &r32, sizeof(r32));
    }
    if (_PyJitMemory_Seal(&t->code) < 0) {
        compile_error(c, "the trace's code memory cannot be sealed");
        return -1;
    }
    t->base.entry = base;
    _PyJitUnwind_Register(&t->unwind, &t->code, frame_offset, t->name);
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (interp->config.perf_profiling == 1) {
        PyUnstable_WritePerfMapEntry(base, (unsigned int)frame_offset, t->name);
    }
    return 0;
}

_PyCompiledTrace *
_PyTrace_Compile(const _PyTraceIR *ir, PyCodeObject *root, uint32_t anchor)
{
    char msg[256] = "";
    if (_PyTraceIR_Verify(ir, msg, sizeof(msg)) < 0) {
        PyErr_Format(PyExc_ValueError, "trace does not verify: %s", msg);
        return NULL;
    }
    if (_PyJitMemory_Init() < 0) {
        PyErr_SetString(PyExc_RuntimeError, "no code memory for traces");
        return NULL;
    }
    char name[512];
    trace_name(name, sizeof(name), root, anchor);
    size_t name_size = strlen(name) + 1;
    uint32_t n = ir->nins;
    uint8_t stress = ir->kernel ? _PyTRACE_OFF : (uint8_t)_PyTrace_RequestedMode();
    /* One block: the header and its name, its codes' words and inlined
     * codes, the exits, the stress state, then the exits' arrays
     * (exits_size()) */
    int max_exits;
    size_t exits_bytes = exits_size(ir, &max_exits);
    size_t stress_bytes = _PyTrace_IsStress(stress) ? sizeof(_PyTraceStress) + n + 1 : 0;
    size_t size = _Py_SIZE_ROUND_UP(sizeof(_PyCompiledTrace) + name_size, 8);
    /* The words of every code its frames run, the root's first, and the
     * codes it inlines (ir->codes past the root), which it holds */
    uint32_t ncodes = ir->ncodes > 1 ? ir->ncodes : 1;
    size_t words_at = size;
    size += ncodes * sizeof(const _PyIRWord *);
    size_t inlined_at = size;
    size += (ncodes - 1) * sizeof(PyCodeObject *);
    size_t exits_at = size;
    size += (size_t)(max_exits ? max_exits : 1) * sizeof(_PyTraceExitInfo);
    size_t stress_at = size;
    size += _Py_SIZE_ROUND_UP(stress_bytes, 8);
    size_t pool_at = size;
    size += exits_bytes;
    _PyCompiledTrace *t = PyMem_RawCalloc(1, size);
    if (t == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    memcpy(t->name, name, name_size);
    t->base.free = free_base;
    t->root = root;
    t->anchor = anchor;
    t->kernel = (uint8_t)ir->kernel;
    t->stress = stress;
    t->exits = (_PyTraceExitInfo *)((char *)t + exits_at);
    if (root != NULL) {
        const _PyIRWord **words = (const _PyIRWord **)((char *)t + words_at);
        t->inlined = (PyCodeObject **)((char *)t + inlined_at);
        assert(ir->ncodes == 0 || ir->codes[0] == root);
        _PyCodeExec *exec = _PyCode_GetExec(root);
        words[0] = exec != NULL ? exec->words : NULL;
        t->base.words = words;
        t->base.nwords = 1;
        for (uint32_t i = 1; i < ir->ncodes; i++) {
            PyCodeObject *code = (PyCodeObject *)ir->codes[i];
            exec = _PyCode_GetExec(code);
            words[t->base.nwords++] = exec != NULL ? exec->words : NULL;
            t->inlined[t->ninlined++] = (PyCodeObject *)Py_NewRef(code);
        }
    }
    compiler c = {.ir = ir, .kernel = ir->kernel, .stress = t->stress, .msg = msg,
                  .msg_size = sizeof(msg), .loop = UINT32_MAX,
                  .fused_value = _PyTRACE_NO_REF, .trace = t,
                  .pool = (char *)t + pool_at, .pool_end = (char *)t + size,
                  .max_exits = max_exits};
    c.loc = _PyTraceZone_Alloc(ir->zone, n * sizeof(_PyTraceLoc));
    c.end = _PyTraceZone_Alloc(ir->zone, n * sizeof(uint32_t));
    c.uses = _PyTraceZone_Alloc(ir->zone, n * sizeof(uint16_t));
    if (c.loc == NULL || c.end == NULL || c.uses == NULL ||
        _PyTraceFacts_Build(&c.facts, ir) < 0) {
        compile_error(&c, "out of memory");
    }
    if (!c.failed) {
        intervals(&c);
        allocate(&c);
    }
    if (!c.failed && c.loop != UINT32_MAX && !ir->kernel) {
        t->iterations = _PyTrace_SlotAlloc(_PyInterpreterState_GET());
        if (t->iterations == NULL) {
            compile_error(&c, "no counter slot for the trace");
        }
        else {
            t->iterations->count = 0;
        }
    }
    if (!c.failed) {
        /* Exits are counted as they are emitted; the stress state's bytes
         * are one per guard, which bounds them */
        if (_PyTrace_IsStress(t->stress)) {
            t->stress_state = (void *)((char *)t + stress_at);
            t->stress_state->taken = (uint8_t *)(t->stress_state + 1);
            t->stress_state->seed = 0x9E3779B9u;
            t->stress_state->countdown = 1 + (anchor % 7);
        }
        uint32_t fixed = SPILL_OFF + 8 * c.nspills;
        c.slots_off = _Py_SIZE_ROUND_UP(fixed, 16);
        for (uint32_t k = 0; k < n; k++) {
            if (ir->ins[k].op == _PyTRACE_OP_trace_Slot) {
                c.slots_size += (uint32_t)_Py_SIZE_ROUND_UP(
                    _PyTraceV_trace_Slot_of(ir, k).size, 16);
            }
        }
        c.state_off = c.slots_off + c.slots_size;
        uint32_t size = c.state_off + (uint32_t)sizeof(_PyTraceExitState);
        int pushes = saves_registers(&c) ? (int)Py_ARRAY_LENGTH(PUSHED) : 0;
        /* rsp is 8 mod 16 at the entry; 16-aligned after the reservation */
        size = _Py_SIZE_ROUND_UP(size, 16);
        if ((8 + 8 * pushes + size) % 16 != 0) {
            size += 8;
        }
        c.frame_size = size;
        if (8 + 8 * pushes + size > MAX_FRAME) {
            c.frame_too_large = 1;
            compile_error(&c, "the frame is %u bytes, over %d", 8 + 8 * pushes + size,
                          MAX_FRAME);
        }
        c.loop_label = new_label(&c);
    }
    if (!c.failed) {
        prologue(&c);
        /* A peeled loop's first pass of the header is its entry */
        if (ir->peeled) {
            count_pass(&c);
        }
        for (uint32_t k = 0; k < n && !c.failed; k++) {
            c.at = k;
            lower(&c, (_PyTraceRef)k);
        }
        c.at = n;
        if (!c.failed && c.loop != UINT32_MAX) {
            emit_moves_to_phis(&c, 1);
            jmp(&c, c.loop_label);
        }
        for (int i = 0; i < c.ncolds && !c.failed; i++) {
            emit_cold_close(&c, &c.colds[i]);
        }
        if (!c.failed) {
            emit_exits(&c);
        }
    }
    if (!c.failed) {
        if (exit_infos(&c) < 0) {
            compile_error(&c, "the exits do not fit the trace's block");
        }
        else {
            t->nexits = (uint32_t)c.nexits;
        }
    }
    if (!c.failed) {
        t->frame_size = c.frame_size;
        place(&c);
    }
    if (c.failed) {
        _PyCompiledTrace_Free(t);
        /* The one refusal the recorder counts apart (_PyTrace_ABORT_FRAME) */
        PyErr_Format(c.frame_too_large ? PyExc_OverflowError : PyExc_ValueError,
                     "trace does not compile: %s", msg);
        return NULL;
    }
    return t;
}

#endif  /* _PY_JIT_SUPPORTED */
