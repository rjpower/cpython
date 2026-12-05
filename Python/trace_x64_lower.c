/* The trace backend's x86-64 instruction selection for MACHINE ops
 * (Include/internal/pycore_trace_target.h; pyjit/design/jit.md 6.10):
 * the family lowerings referenced by Python/generated_trace_x64.c.h and
 * the cold close helper.  The register file, ABI tables, moves, prologue,
 * exits and patching are in Python/trace_x64.c; the byte encoder is in
 * Python/trace_x64_emit.h. */

#include "Python.h"
#include "pycore_ceval.h"           // _PY_EVAL_EVENTS_MASK
#include "pycore_interpframe.h"
#include "pycore_jit_memory.h"
#include "pycore_method_jit.h"
#include "pycore_pythonrun.h"       // _PyOS_STACK_MARGIN_BYTES
#include "pycore_tstate.h"          // _PyThreadStateImpl
#include "pycore_trace.h"
#include "pycore_trace_facts.h"
#include "pycore_trace_target.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "trace_x64_emit.h"

/* The C stack a residual call needs before it starts: the margin that
   _Py_ReachedRecursionLimitWithMargin() counts in, four times over */
#define RESIDUAL_STACK (4 * (int32_t)_PyOS_STACK_MARGIN_BYTES)

/* The signatures of the count helpers the lowerings call (pycore_trace.h) */
/* int _PyTrace_Dealloc(PyObject *op) */
static const _PyTraceCSig DEALLOC_SIG = {1, 1, {_PyTRACE_CS_INT(4, 1)}, {_PyTRACE_CS_PTR}};
/* void _PyMethodJit_DeallocAndDrain(PyThreadState *tstate, PyObject *op) */
static const _PyTraceCSig M8_DEALLOC_SIG = {2, 0, {{0}}, {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR}};
#ifdef Py_REF_DEBUG
/* uint64_t _PyTrace_RefDup(uint64_t word) */
static const _PyTraceCSig REF_DUP_SIG = {1, 1, {_PyTRACE_CS_INT(8, 0)}, {_PyTRACE_CS_INT(8, 0)}};
/* int _PyTrace_RefClose(uint64_t word) */
static const _PyTraceCSig REF_CLOSE_SIG = {1, 1, {_PyTRACE_CS_INT(4, 1)}, {_PyTRACE_CS_INT(8, 0)}};
/* void _PyMethodJit_RefCloseAndDrain(PyThreadState *tstate, uint64_t word) */
static const _PyTraceCSig M8_REF_CLOSE_SIG = {2, 0, {{0}}, {_PyTRACE_CS_PTR, _PyTRACE_CS_INT(8, 0)}};
#endif

/* ---- Per-block R10 constant-base cache & address folding --------------- */

/* Tracks a 64-bit constant address currently loaded in R10 across a straight
 * sequence of lowered ops in one block.  Invalidated whenever c->len changes
 * outside _PyTraceTarget_Lower (e.g. block boundary, call, allocator hold) or
 * an op outside the R10-preserving whitelist runs. */
typedef struct {
    const _PyTraceCodegen *cg;
    const _PyTraceIR *ir;
    uint32_t end_len;
    uint64_t r10_val;
    int has_r10;
    int r10_set_here;
} X64ScratchCache;

static _Py_thread_local X64ScratchCache x64_cache;

/* ---- Shared lowering helpers ------------------------------------------- */

/* Short forward jumps (rel8) for intra-op mini-branches, patched directly in
 * c->code before any cross-op label or fixup is needed. */
static uint32_t
jcc_short_fwd(_PyTraceCodegen *c, int cc)
{
    _PyTraceCodegen_Byte(c, (uint8_t)(0x70 | cc));
    uint32_t at = c->len;
    _PyTraceCodegen_Byte(c, 0);
    return at;
}

static uint32_t
jmp_short_fwd(_PyTraceCodegen *c)
{
    _PyTraceCodegen_Byte(c, 0xEB);
    uint32_t at = c->len;
    _PyTraceCodegen_Byte(c, 0);
    return at;
}

static void
patch_short_fwd(_PyTraceCodegen *c, uint32_t at)
{
    if (c->failed) {
        return;
    }
    int64_t rel = (int64_t)c->len - (int64_t)(at + 1);
    assert(rel >= -128 && rel <= 127);
    c->code[at] = (uint8_t)(int8_t)rel;
}

/* not r64 (F7 /2) */
static void
not_r(_PyTraceCodegen *c, int r)
{
    WROTE(c, r);
    rex(c, 1, 0, 0, r, 0);
    _PyTraceCodegen_Byte(c, 0xF7);
    modrm_rr(c, 2, r);
}

static int const_imm32(_PyTraceCodegen *c, _PyTraceRef v, int32_t *out);
static uint32_t next_non_const(const _PyTraceIR *ir, uint32_t p);
static int has_hold_between(const _PyTraceCodegen *c, uint32_t p, uint32_t k);

static int
can_fuse_samebool(_PyTraceCodegen *c, _PyTraceRef k)
{
    const _PyTraceIR *ir = c->ir;
    if (c->uses == NULL || c->uses[k] != 1 || c->end[k] >= ir->nins) {
        return 0;
    }
    uint32_t nxt = next_non_const(ir, k);
    if (nxt != c->end[k] || nxt >= ir->nins ||
        ir->ins[nxt].op != _PyTRACE_OP_arith_SameBool ||
        has_hold_between(c, k, nxt)) {
        return 0;
    }
    _PyTraceV_arith_SameBool sb = _PyTraceV_arith_SameBool_of(ir, (_PyTraceRef)nxt);
    int32_t imm;
    return sb.a == k && const_imm32(c, sb.b, &imm) && (imm == 0 || imm == 1);
}

/* The end of a test that leaves cc set: the flags for the guard, CFG branch,
 * or SameBool(cmp, 0/1) that follows, if it is the test's only use, else a Bool */
static void
test_done_flags(_PyTraceCodegen *c, _PyTraceRef k, int cc)
{
    if (_PyTraceCodegen_CanFuseCmp(c, k) || can_fuse_samebool(c, k)) {
        c->fuse_want = _PyTRACE_NO_REF;
        c->fused_value = k;
        c->fused_cc = cc;
        return;
    }
    int dst = def_reg(c, k);
    setcc(c, cc, dst);
    def_done(c, k, dst);
}

static void
test_done(_PyTraceCodegen *c, _PyTraceRef k, int cc)
{
    assert(_PyTrace_Machine[c->ir->ins[k].op].flags & _PyTRACE_CON_FUSES);
    test_done_flags(c, k, cc);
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

static void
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

/* dst OP= b for a two-operand ALU op (opcode: the r/m64, r64 form, 01 add,
 * 09 or, 21 and, 29 sub, 31 xor, 39 cmp, or AF for imul; digit: the
 * immediate form's, or -1): b as an immediate, from its register, or from
 * its slot in place */
static void
alu_operand(_PyTraceCodegen *c, uint8_t opcode, int digit, int dst, _PyTraceRef b)
{
    int32_t imm;
    if (digit >= 0 && const_imm32(c, b, &imm)) {
        if (digit == 4 && imm >= 128) {
            and_imm32(c, dst, imm);
        }
        else {
            alu_imm(c, digit, dst, imm);
        }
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
        load_into(c, dst, a);
        shift_imm(c, digit, dst, imm & 63);
        def_done(c, k, dst);
        return;
    }
    /* The count goes through cl, which the op clobbers (its row): no value
     * that lives across the op is in rcx, and the result is written last.
     * Shift dst directly when it does not alias RCX or b. */
    _PyTraceLoc la = c->cur[a];
    _PyTraceLoc lb = c->cur[b];
    if (dst != RCX &&
        !(la.where == _PyTRACE_LOC_GPR && la.reg == RCX) &&
        !(lb.where == _PyTRACE_LOC_GPR && lb.reg == dst)) {
        load_into(c, dst, a);
        mov_rr(c, RCX, use_gpr(c, b, R11));
        shift_cl(c, digit, dst);
        def_done(c, k, dst);
        return;
    }
    mov_rr(c, R10, use_gpr(c, a, R10));
    mov_rr(c, RCX, use_gpr(c, b, R11));
    shift_cl(c, digit, R10);
    mov_rr(c, dst, R10);
    def_done(c, k, dst);
}

/* True if p is a single-use arith.And(x, imm32) consumed immediately by an
 * arith.Eq/Ne(p, 0), which lowers directly to a single `test x, imm`. */
static int
is_folded_and_zero_test(_PyTraceCodegen *c, _PyTraceRef p)
{
    const _PyTraceIR *ir = c->ir;
    if (c->uses == NULL || p >= ir->nins ||
        ir->ins[p].op != _PyTRACE_OP_arith_And ||
        c->uses[p] != 1 || c->end[p] >= ir->nins) {
        return 0;
    }
    _PyTraceV_arith_And va = _PyTraceV_arith_And_of(ir, p);
    int32_t imm;
    if (!const_imm32(c, va.b, &imm)) {
        return 0;
    }
    uint32_t k = next_non_const(ir, p);
    if (k != c->end[p] || k >= ir->nins || has_hold_between(c, p, k)) {
        return 0;
    }
    uint16_t kop = ir->ins[k].op;
    if (kop != _PyTRACE_OP_arith_Eq && kop != _PyTRACE_OP_arith_Ne) {
        return 0;
    }
    _PyTraceRef ka = (kop == _PyTRACE_OP_arith_Eq)
        ? _PyTraceV_arith_Eq_of(ir, (_PyTraceRef)k).a
        : _PyTraceV_arith_Ne_of(ir, (_PyTraceRef)k).a;
    _PyTraceRef kb = (kop == _PyTRACE_OP_arith_Eq)
        ? _PyTraceV_arith_Eq_of(ir, (_PyTraceRef)k).b
        : _PyTraceV_arith_Ne_of(ir, (_PyTraceRef)k).b;
    int32_t zero;
    return ka == p && const_imm32(c, kb, &zero) && zero == 0;
}

static void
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

static void
compare(_PyTraceCodegen *c, _PyTraceRef k, _PyTraceRef a, _PyTraceRef b, int cc)
{
    int32_t imm;
    if (const_imm32(c, b, &imm) && imm == 0) {
        if ((cc == CC_E || cc == CC_NE) && is_folded_and_zero_test(c, a)) {
            _PyTraceV_arith_And va = _PyTraceV_arith_And_of(c->ir, a);
            int32_t mask = 0;
            (void)const_imm32(c, va.b, &mask);
            int ra = use_gpr(c, va.a, R11);
            test_imm32(c, ra, mask);
            test_done(c, k, cc);
            return;
        }
        int ra = use_gpr(c, a, R11);
        rr(c, 0x85, ra, ra);                // test ra, ra (3 bytes vs cmp ra, 0)
        test_done(c, k, cc);
        return;
    }
    int ra = use_gpr(c, a, R11);
    if (ra == R11) {
        /* alu_operand may use R11 for b; keep a in R10 when a needed scratch */
        mov_rr(c, R10, R11);
        x64_cache.has_r10 = 0;
        ra = R10;
    }
    alu_operand(c, 0x39, 7, ra, b);
    test_done(c, k, cc);
}

/* ---- Memory and counts ------------------------------------------------- */

/* The address of a field op's operand: [base + index * scale + disp] */
typedef struct {
    int base, index, scale;
    int32_t disp;
    int width, is_signed;
} address;

static uint32_t
next_non_const(const _PyTraceIR *ir, uint32_t p)
{
    uint32_t j = p + 1;
    while (j < ir->nins && ir->ins[j].op == _PyTRACE_OP_trace_Const) {
        j++;
    }
    return j;
}

static int
has_hold_between(const _PyTraceCodegen *c, uint32_t p, uint32_t k)
{
    if (c->nholds == 0) {
        return 0;
    }
    for (uint32_t i = 0; i < c->nholds; i++) {
        const _PyTraceHold *h = &c->holds[i];
        if (h->start > k) {
            break;
        }
        if (h->reg >= 0 && h->start > p) {
            return 1;
        }
    }
    return 0;
}

static int
is_field_op(uint16_t op)
{
    return op == _PyTRACE_OP_obj_LoadField ||
           op == _PyTRACE_OP_obj_StoreField ||
           op == _PyTRACE_OP_obj_InitField;
}

/* True if p is an M8 zero-size trace.Slot (tpl_slot base) used solely as the
 * base object of field accesses inside this block. */
static int
is_folded_tpl_slot(const _PyTraceCodegen *c, _PyTraceRef p)
{
    const _PyTraceIR *ir = c->ir;
    if (!c->method_jit || c->uses == NULL || p >= ir->nins ||
        ir->ins[p].op != _PyTRACE_OP_trace_Slot ||
        _PyTraceV_trace_Slot_in(ir, &ir->ins[p]).size != 0 ||
        c->end[p] >= ir->nins) {
        return 0;
    }
    for (uint32_t j = (uint32_t)p + 1; j <= c->end[p]; j++) {
        const _PyTraceIns *ins = &ir->ins[j];
        int found = 0;
        for (uint8_t a = 0; a < ins->nargs; a++) {
            if (ir->operands[ins->args + a] == p) {
                found = 1;
                break;
            }
        }
        if (!found) {
            continue;
        }
        if (!is_field_op(ins->op)) {
            return 0;
        }
        _PyTraceAccess acc = _PyTraceIR_Access(ir, (_PyTraceRef)j);
        if (acc.obj != p || acc.index == p) {
            return 0;
        }
        if (ins->op != _PyTRACE_OP_obj_LoadField &&
            _PyTraceIR_StoredValue(ir, (_PyTraceRef)j) == p) {
            return 0;
        }
    }
    return 1;
}

static int
is_field_consumer_of(const _PyTraceCodegen *c, _PyTraceRef p, uint32_t k,
                     int64_t extra_disp)
{
    const _PyTraceIR *ir = c->ir;
    if (k >= ir->nins || !is_field_op(ir->ins[k].op)) {
        return 0;
    }
    _PyTraceAccess acc = _PyTraceIR_Access(ir, (_PyTraceRef)k);
    if (acc.obj != p || acc.index != _PyTRACE_NO_REF) {
        return 0;
    }
    if (ir->ins[k].op != _PyTRACE_OP_obj_LoadField &&
        _PyTraceIR_StoredValue(ir, (_PyTraceRef)k) == p) {
        return 0;
    }
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[acc.field];
    if (f->shape == _PyTRACE_SHAPE_POINTED) {
        return 0;
    }
    int64_t base_disp = (int64_t)f->offset;
    if (f->shape != _PyTRACE_SHAPE_SCALAR && acc.at >= 0) {
        base_disp += (int64_t)acc.at * f->size;
    }
    int64_t total = base_disp + extra_disp;
    return total >= INT32_MIN && total <= INT32_MAX;
}

/* True if p is a single-use obj.LoadField of an inline member address folded
 * directly into the immediately following field op. */
static int
is_folded_inline_member(const _PyTraceCodegen *c, _PyTraceRef p)
{
    const _PyTraceIR *ir = c->ir;
    if (c->uses == NULL || p >= ir->nins ||
        ir->ins[p].op != _PyTRACE_OP_obj_LoadField ||
        c->uses[p] != 1 || c->end[p] >= ir->nins) {
        return 0;
    }
    _PyTraceAccess acc = _PyTraceIR_Access(ir, p);
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[acc.field];
    if (f->shape != _PyTRACE_SHAPE_INLINE || acc.index != _PyTRACE_NO_REF || acc.at >= 0) {
        return 0;
    }
    uint32_t k = next_non_const(ir, p);
    if (k != c->end[p] || has_hold_between(c, p, k)) {
        return 0;
    }
    return is_field_consumer_of(c, p, k, (int64_t)f->offset);
}

/* True if p is a single-use arith.Add/Sub(x, imm) whose sole consumer is a
 * folded obj.AddressAt(obj, p) feeding a field op (e.g. GetAttr.Shape). */
static int
is_folded_addr_offset_alu(_PyTraceCodegen *c, _PyTraceRef p, int64_t *delta_out)
{
    const _PyTraceIR *ir = c->ir;
    if (c->uses == NULL || p >= ir->nins || c->uses[p] != 1 || c->end[p] >= ir->nins) {
        return 0;
    }
    uint16_t op = ir->ins[p].op;
    if (op != _PyTRACE_OP_arith_Add && op != _PyTRACE_OP_arith_Sub) {
        return 0;
    }
    _PyTraceRef b = (op == _PyTRACE_OP_arith_Add)
        ? _PyTraceV_arith_Add_of(ir, p).b
        : _PyTraceV_arith_Sub_of(ir, p).b;
    int32_t imm;
    if (!const_imm32(c, b, &imm)) {
        return 0;
    }
    int64_t delta = (op == _PyTRACE_OP_arith_Sub) ? -(int64_t)imm : (int64_t)imm;
    uint32_t p2 = next_non_const(ir, p);
    if (p2 != c->end[p] || p2 >= ir->nins ||
        ir->ins[p2].op != _PyTRACE_OP_obj_AddressAt ||
        c->uses[p2] != 1 || c->end[p2] >= ir->nins) {
        return 0;
    }
    _PyTraceV_obj_AddressAt v2 = _PyTraceV_obj_AddressAt_of(ir, (_PyTraceRef)p2);
    if (v2.offset != p || v2.obj == p) {
        return 0;
    }
    uint32_t k = next_non_const(ir, p2);
    if (k != c->end[p2] || has_hold_between(c, p, k)) {
        return 0;
    }
    if (!is_field_consumer_of(c, (_PyTraceRef)p2, k, delta)) {
        return 0;
    }
    if (delta_out != NULL) {
        *delta_out = delta;
    }
    return 1;
}

/* True if p is a single-use obj.AddressAt folded into the following field op
 * (or into a second constant-offset obj.AddressAt feeding a field op). */
static int
is_folded_address_at(_PyTraceCodegen *c, _PyTraceRef p)
{
    const _PyTraceIR *ir = c->ir;
    if (c->uses == NULL || p >= ir->nins ||
        ir->ins[p].op != _PyTRACE_OP_obj_AddressAt ||
        c->uses[p] != 1 || c->end[p] >= ir->nins) {
        return 0;
    }
    _PyTraceV_obj_AddressAt v = _PyTraceV_obj_AddressAt_of(ir, p);
    int64_t extra = 0;
    int32_t imm;
    int off_is_const = const_imm32(c, v.offset, &imm);
    if (off_is_const) {
        extra = (int64_t)imm;
    }
    else if (is_folded_addr_offset_alu(c, v.offset, &extra)) {
        /* inner Add/Sub(x, imm) folds into extra; checked end-to-end below */
        return 1;
    }
    uint32_t k = next_non_const(ir, p);
    if (k != c->end[p] || has_hold_between(c, p, k)) {
        return 0;
    }
    if (is_field_consumer_of(c, p, k, extra)) {
        return 1;
    }
    /* Two-level chain: AddressAt(base, off1) -> AddressAt(prev, imm2) -> Field */
    if (k < ir->nins && ir->ins[k].op == _PyTRACE_OP_obj_AddressAt &&
        c->uses[k] == 1 && c->end[k] < ir->nins) {
        _PyTraceV_obj_AddressAt v2 = _PyTraceV_obj_AddressAt_of(ir, (_PyTraceRef)k);
        int32_t imm2;
        if (v2.obj == p && v2.offset != p && const_imm32(c, v2.offset, &imm2)) {
            uint32_t k2 = next_non_const(ir, k);
            if (k2 == c->end[k] && !has_hold_between(c, p, k2) &&
                is_field_consumer_of(c, (_PyTraceRef)k, k2, extra + (int64_t)imm2)) {
                return 1;
            }
        }
    }
    return 0;
}

static int
load_const_base_r10(_PyTraceCodegen *c, uint64_t addr, int32_t *disp_io)
{
    if (x64_cache.has_r10) {
        int64_t sdiff = (int64_t)(addr - x64_cache.r10_val);
        if (sdiff >= INT32_MIN && sdiff <= INT32_MAX) {
            int64_t total = sdiff + (int64_t)*disp_io;
            if (total >= INT32_MIN && total <= INT32_MAX) {
                *disp_io = (int32_t)total;
                return R10;
            }
        }
    }
    mov_imm(c, R10, (int64_t)addr);
    x64_cache.r10_val = addr;
    x64_cache.has_r10 = 1;
    x64_cache.r10_set_here = 1;
    return R10;
}

/* The address of the memory access a; a pointed array's pointer is loaded
 * into r10.  Uses r10 for the object (reusing R10's cached constant base
 * when within signed 32-bit displacement) and r11 for the index when spilled. */
static address
field_address(_PyTraceCodegen *c, const _PyTraceAccess *access, int *member)
{
    const _PyTraceIR *ir = c->ir;
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[access->field];
    int indexed = access->index != _PyTRACE_NO_REF;
    *member = 0;

    int32_t disp = f->offset;
    int width = f->size;
    int is_signed = f->is_signed;
    if (f->shape != _PyTRACE_SHAPE_SCALAR) {
        if (!indexed && access->at < 0) {
            *member = 1;
            width = 8;
        }
        else if (!indexed && f->shape != _PyTRACE_SHAPE_POINTED) {
            disp += (int32_t)(access->at * f->size);
        }
    }

    _PyTraceRef base_ref = access->obj;
    _PyTraceRef idx_ref = indexed ? access->index : _PyTRACE_NO_REF;
    int scale = indexed ? f->size : 1;

    /* Fold single-use AddressAt / inline-member LoadField / Add|Sub chains
     * directly into [base + index*scale + disp]. */
    if (!indexed && f->shape != _PyTRACE_SHAPE_POINTED) {
        if (is_folded_inline_member(c, base_ref)) {
            _PyTraceAccess inner = _PyTraceIR_Access(ir, base_ref);
            disp += _PyTrace_Fields[inner.field].offset;
            base_ref = inner.obj;
        }
        else if (is_folded_address_at(c, base_ref)) {
            _PyTraceV_obj_AddressAt v = _PyTraceV_obj_AddressAt_of(ir, base_ref);
            int32_t imm;
            if (const_imm32(c, v.offset, &imm)) {
                disp += imm;
                base_ref = v.obj;
                /* Unwrap an inner folded AddressAt if present (2-level chain). */
                if (is_folded_address_at(c, base_ref)) {
                    _PyTraceV_obj_AddressAt v1 = _PyTraceV_obj_AddressAt_of(ir, base_ref);
                    int32_t imm1;
                    if (const_imm32(c, v1.offset, &imm1)) {
                        disp += imm1;
                        base_ref = v1.obj;
                    }
                    else {
                        base_ref = v1.obj;
                        idx_ref = v1.offset;
                        scale = 1;
                    }
                }
            }
            else {
                int64_t alu_delta = 0;
                if (is_folded_addr_offset_alu(c, v.offset, &alu_delta)) {
                    disp += (int32_t)alu_delta;
                    uint16_t aop = ir->ins[v.offset].op;
                    idx_ref = (aop == _PyTRACE_OP_arith_Add)
                        ? _PyTraceV_arith_Add_of(ir, v.offset).a
                        : _PyTraceV_arith_Sub_of(ir, v.offset).a;
                }
                else {
                    idx_ref = v.offset;
                }
                base_ref = v.obj;
                scale = 1;
            }
        }
    }

    int base;
    if (is_folded_tpl_slot(c, base_ref)) {
        base = RSP;
        disp += (int32_t)c->tpl_off -
            (int32_t)_PyTrace_Fields[_PyTRACE_FIELD_InlineValues_values].offset;
    }
    else if (is_const(c, base_ref)) {
        uint64_t addr = (uint64_t)_PyTraceV_trace_Const_of(ir, base_ref).value;
        base = load_const_base_r10(c, addr, &disp);
    }
    else {
        if (c->cur[base_ref].where != _PyTRACE_LOC_GPR) {
            x64_cache.has_r10 = 0;
        }
        base = use_gpr(c, base_ref, R10);
    }

    address a = {base, NO_INDEX, scale, disp, width, is_signed};
    if (f->shape == _PyTRACE_SHAPE_POINTED && !*member) {
        load(c, R10, base, NO_INDEX, 1, f->offset, 8, 0);
        x64_cache.has_r10 = 0;
        a.base = R10;
        a.disp = indexed ? 0 : (int32_t)(access->at * f->size);
    }
    if (idx_ref != _PyTRACE_NO_REF) {
        a.index = use_gpr(c, idx_ref, R11);
    }
    return a;
}

static void
store_imm32(_PyTraceCodegen *c, int32_t imm, int base, int index, int scale, int32_t disp,
            int width)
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

static void
lower_load_field(_PyTraceCodegen *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    if (is_folded_inline_member(c, k)) {
        return;
    }
    _PyTraceAccess access = _PyTraceIR_Access(c->ir, k);
    int member;
    address a = field_address(c, &access, &member);
    if (ins->rep == _PyTRACE_REP_F64) {
        int x = def_reg(c, k);
        if (a.index == NO_INDEX) {
            MOVSD_LOAD(c, x, a.base, a.disp);
        }
        else {
            lea(c, R11, a.base, a.index, a.scale, a.disp);
            MOVSD_LOAD(c, x, R11, 0);
        }
        def_done(c, k, x);
        return;
    }
    int dst = def_reg(c, k);
    if (dst == R10) {
        x64_cache.has_r10 = 0;
    }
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
    if (c->ir->ins[value].rep == _PyTRACE_REP_F64) {
        int x = use_xmm(c, value, XMM_SCRATCH_A);
        if (a.index == NO_INDEX) {
            MOVSD_STORE(c, x, a.base, a.disp);
        }
        else {
            lea(c, R10, a.base, a.index, a.scale, a.disp);
            x64_cache.has_r10 = 0;
            MOVSD_STORE(c, x, R10, 0);
        }
        return;
    }
    /* Materialize the effective address into R10 only when R11 holds a live
     * index (needed below as scratch) or a returning store's result register
     * aliases a.base/a.index.  Otherwise address [a.base + a.index*scale + disp]
     * directly in load/store without an extra lea. */
    int need_lea = (a.index == R11);
    if (!need_lea && _PyTraceCodegen_HasResult(ins)) {
        int old = def_reg(c, k);
        if ((old == a.base || old == a.index) && old != R10) {
            need_lea = 1;
        }
    }
    if (need_lea) {
        lea(c, R10, a.base, a.index, a.scale, a.disp);
        x64_cache.has_r10 = 0;
        a.base = R10;
        a.index = NO_INDEX;
        a.scale = 1;
        a.disp = 0;
    }
    if (_PyTraceCodegen_HasResult(ins)) {
        /* The old owner, before the store: into the result's register, or
         * through r11 to its slot before r11 takes the value */
        int old = def_reg(c, k);
        if (old == R10) {
            old = R11;
        }
        load(c, old, a.base, a.index, a.scale, a.disp, 8, 0);
        def_done(c, k, old);
    }
    int untag = _PyTrace_Fields[access.field].owned &&
                _PyTrace_Fields[access.field].rep == _PyTRACE_REP_PTR &&
                c->ir->ins[value].rep == _PyTRACE_REP_WORD;
    int32_t imm;
    if (const_imm32(c, value, &imm)) {
        if (untag) {
            imm &= ~(int32_t)Py_TAG_REFCNT;
        }
        store_imm32(c, imm, a.base, a.index, a.scale, a.disp, a.width);
        return;
    }
    int rv = use_gpr(c, value, R11);
    if (untag) {
        /* An owner word into an Own<Ptr<...>> field: its object without
         * the immortal tag (_PyValue_ObjectOwnerSteal) */
        if (rv != R11) {
            mov_rr(c, R11, rv);
            rv = R11;
        }
        alu_imm(c, 4, R11, ~(int32_t)Py_TAG_REFCNT);
    }
    store(c, rv, a.base, a.index, a.scale, a.disp, a.width);
}

#define REFCNT_OFFSET ((int32_t)offsetof(PyObject, ob_refcnt))
#define REFCNT_WIDTH ((int)sizeof(((PyObject *)0)->ob_refcnt))

/* Whether word v owns no count where it is lowered: what its facts prove
 * there, not its ownership claim (which the verifier checks against them) */
static int
uncounted(_PyTraceCodegen *c, _PyTraceRef v)
{
    return _PyTraceCodegen_Uncounted(c, v);
}

#ifndef Py_REF_DEBUG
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
    if (_PyTraceCodegen_FactHas(c, v, _PyTRACE_FACT_BIT(_PyTRACE_FACT_COUNTED))) {
        return COUNT_BARE;
    }
    if (_PyTraceCodegen_FactHas(c, v, _PyTRACE_FACT_BIT(_PyTRACE_FACT_OBJECT))) {
        return COUNT_TAG;
    }
    return COUNT_ANY;
}

/* Emit short forward skip jumps unless word r owns a count, returning the
 * number of patch sites recorded in sk[0..1]. */
static int
skip_uncounted_short(_PyTraceCodegen *c, count_test t, int r, uint32_t sk[2])
{
    switch (t) {
        case COUNT_NONE:
        case COUNT_BARE:
            return 0;
        case COUNT_TAG:
            /* An object word owns a count unless it has the immortal tag */
            if (r == RAX) {
                _PyTraceCodegen_Byte(c, 0xA8);                // test al, Py_TAG_REFCNT
                _PyTraceCodegen_Byte(c, Py_TAG_REFCNT);
            }
            else {
                rex(c, 0, 0, 0, r, r >= 4);
                _PyTraceCodegen_Byte(c, 0xF6);                // test r8, Py_TAG_REFCNT
                modrm_rr(c, 0, r);
                _PyTraceCodegen_Byte(c, Py_TAG_REFCNT);
            }
            sk[0] = jcc_short_fwd(c, CC_NE);
            return 1;
        case COUNT_ANY:
            rr(c, 0x85, r, r);                // test r, r
            sk[0] = jcc_short_fwd(c, CC_E);
            mov_imm(c, R11, (int64_t)Py_OWNED_MASK);
            rr(c, 0x85, R11, r);              // test r, r11
            sk[1] = jcc_short_fwd(c, CC_NE);
            return 2;
    }
    Py_UNREACHABLE();
}

static void
patch_skips(_PyTraceCodegen *c, const uint32_t sk[2], int nsk)
{
    for (int i = 0; i < nsk; i++) {
        patch_short_fwd(c, sk[i]);
    }
}
#endif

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
    load_into(c, dst, v);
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
        _PyTraceTarget_Move(c, gpr_loc(dst), layout.result[0].at, _PyTRACE_GPR);
#else
        uint32_t sk[2];
        int nsk = skip_uncounted_short(c, count_test_of(c, v), dst, sk);
        count_op(c, 0, dst);
        patch_skips(c, sk, nsk);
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
    if (c->method_jit) {
#ifdef Py_REF_DEBUG
        int pt = _PyTraceCodegen_PinnedThread(c);
        _PyTraceCallArg args[2] = {
            pt >= 0
                ? value_arg(gpr_loc(pt))
                : (_PyTraceCallArg){_PyTRACE_SRC_STACK, {0},
                                    _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE)},
            value_arg(c->loc[v]),
        };
        _PyTraceCallLayout layout;
        (void)_PyTraceCodegen_Call(c, (const void *)_PyMethodJit_RefCloseAndDrain,
                                   &M8_REF_CLOSE_SIG, args, NULL, &layout);
#else
        int r = use_gpr(c, v, R10);
        int done = _PyTraceCodegen_NewLabel(c);
        int cold = _PyTraceCodegen_NewLabel(c);
        uint32_t sk[2];
        int nsk = skip_uncounted_short(c, count_test_of(c, v), r, sk);
        count_op(c, 1, r);
        jcc(c, CC_E, cold);
        patch_skips(c, sk, nsk);
        _PyTraceCodegen_Bind(c, done);
        if (_PyTraceCodegen_Grow(c, (void **)&c->colds, &c->colds_cap, c->ncolds,
                                 sizeof(_PyTraceColdClose)) == 0) {
            c->colds[c->ncolds++] = (_PyTraceColdClose){cold, done, (uint8_t)r, -1};
        }
#endif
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
    uint32_t sk[2];
    int nsk = skip_uncounted_short(c, count_test_of(c, v), r, sk);
    count_op(c, 1, r);
    jcc(c, CC_E, cold);
    patch_skips(c, sk, nsk);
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
    if (cc->exit < 0) {
        int pt = _PyTraceCodegen_PinnedThread(c);
        _PyTraceCallArg args[2] = {
            pt >= 0
                ? value_arg(gpr_loc(pt))
                : (_PyTraceCallArg){_PyTRACE_SRC_STACK, {0},
                                    _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE)},
            value_arg(gpr_loc(cc->reg)),
        };
        _PyTraceCallLayout layout;
        if (_PyTraceCodegen_Call(c, (const void *)_PyMethodJit_DeallocAndDrain,
                                 &M8_DEALLOC_SIG, args, NULL, &layout) < 0) {
            return;
        }
        save_caller_saved(c, 1);
        jmp(c, cc->back);
        return;
    }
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

/* ---- Flush, slots and value encoding ----------------------------------- */

/* r11 = the pointer of frame i of snapshot s: the root's is the trace's
 * frame, saved at [rsp + FRAME_FRAME]; a callee's is its push's result */
static void
load_snap_frame(_PyTraceCodegen *c, const _PyTraceSnap *s, uint32_t i)
{
    if (i == 0) {
        int pf = _PyTraceCodegen_PinnedFrame(c);
        if (pf >= 0) {
            mov_rr(c, R11, pf);
        }
        else {
            load(c, R11, RSP, NO_INDEX, 1,
                 _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_FRAME), 8, 0);
        }
        return;
    }
    _PyTraceRef f = c->ir->frames[s->frames + i].frame;
    if (f == _PyTRACE_NO_REF) {
        /* A flush is an escape: the placement materialized every frame */
        _PyTRACE_FAIL(c, "a flush into virtual frame %u", (unsigned)i);
    }
    int r = use_gpr(c, f, R11);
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
                load_snap_frame(c, s, i);
                based = 1;
            }
            int r = use_gpr(c, home->value, R10);
            store(c, r, R11, NO_INDEX, 1,
                  (int32_t)(offsetof(_PyInterpreterFrame, slots) + sizeof(PyValue) * home->slot), 8);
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
    if (c->method_jit && size == 0) {
        if (is_folded_tpl_slot(c, k)) {
            return;
        }
        int dst = def_reg(c, k);
        int32_t base = (int32_t)c->tpl_off -
            (int32_t)_PyTrace_Fields[_PyTRACE_FIELD_InlineValues_values].offset;
        lea(c, dst, RSP, NO_INDEX, 1, base);
        def_done(c, k, dst);
        return;
    }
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

/* Compare whether word v is an inline float without any 64-bit immediate:
 * since Py_DOUBLE_OFFSET == 1 << 49 and Py_INT_BASE == 0x7FFC << 49 are both
 * multiples of 2**49, Py_DOUBLE_OFFSET <= v < Py_INT_BASE holds iff
 * (v >> 49) - 1 < (Py_INT_BASE >> 49) - 1 (CC_B). */
static void
inline_float_cmp(_PyTraceCodegen *c, _PyTraceRef v)
{
    static_assert(Py_DOUBLE_OFFSET == ((uintptr_t)1 << 49),
                  "inline_float_cmp assumes Py_DOUBLE_OFFSET == 1 << 49");
    static_assert(Py_INT_BASE == ((uintptr_t)0x7FFC << 49),
                  "inline_float_cmp assumes Py_INT_BASE == 0x7FFC << 49");
    mov_rr(c, R10, use_gpr(c, v, R10));
    shift_imm(c, 5, R10, 49);
    alu_imm(c, 5, R10, 1);
    alu_imm(c, 7, R10, (int32_t)((Py_INT_BASE >> 49) - 1));
}

static void
lower_val(_PyTraceCodegen *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    const _PyTraceIR *ir = c->ir;
    int dst;
    switch (ins->op) {
        case _PyTRACE_OP_val_BothInlineInt: {
            /* (a & b) >= Py_INT_BASE iff (~(a & b)) >> (64 - Py_INT_SHIFT) == 0 */
            _PyTraceV_val_BothInlineInt v = _PyTraceV_val_BothInlineInt_of(ir, k);
            mov_rr(c, R10, use_gpr(c, v.a, R10));
            if (v.a != v.b) {
                rr(c, 0x21, use_gpr(c, v.b, R11), R10);
            }
            not_r(c, R10);
            shift_imm(c, 5, R10, 64 - Py_INT_SHIFT);
            test_done(c, k, CC_E);
            return;
        }
        case _PyTRACE_OP_val_BothInlineFloat: {
            _PyTraceV_val_BothInlineFloat v = _PyTraceV_val_BothInlineFloat_of(ir, k);
            if (v.a == v.b) {
                inline_float_cmp(c, v.a);
                test_done(c, k, CC_B);
                return;
            }
            /* Short-circuit leaving CC_B (CF=1) iff both are inline floats */
            inline_float_cmp(c, v.a);
            uint32_t fail = jcc_short_fwd(c, CC_AE);
            inline_float_cmp(c, v.b);
            patch_short_fwd(c, fail);
            test_done(c, k, CC_B);
            return;
        }
        case _PyTRACE_OP_val_IsObject: {
            /* bits < 2**48; use R11 so R10's cached constant base survives */
            _PyTraceV_val_IsObject v = _PyTraceV_val_IsObject_of(ir, k);
            mov_rr(c, R11, use_gpr(c, v.v, R11));
            shift_imm(c, 5, R11, 48);
            test_done(c, k, CC_E);
            return;
        }
        case _PyTRACE_OP_val_IsTaggedIndex: {
            /* bits - Py_INDEX_BASE < 2**48 iff (bits >> 48) == 1 */
            static_assert(Py_INDEX_BASE == ((uintptr_t)1 << 48),
                          "val.IsTaggedIndex assumes Py_INDEX_BASE == 1 << 48");
            _PyTraceV_val_IsTaggedIndex v = _PyTraceV_val_IsTaggedIndex_of(ir, k);
            mov_rr(c, R10, use_gpr(c, v.c, R10));
            shift_imm(c, 5, R10, 48);
            alu_imm(c, 7, R10, 1);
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
            int r = use_gpr(c, _PyTraceV_val_Present_of(ir, k).m, R11);
            rr(c, 0x85, r, r);
            test_done(c, k, CC_NE);
            return;
        }
        case _PyTRACE_OP_val_OwnerPresent: {
            int r = use_gpr(c, _PyTraceV_val_OwnerPresent_of(ir, k).m, R11);
            rr(c, 0x85, r, r);
            test_done(c, k, CC_NE);
            return;
        }
        case _PyTRACE_OP_val_Same: {
            /* PyValue_Is(a, b): ((a ^ b) & ~(uintptr_t)(a < Py_PTR_LIMIT)) == 0.
             * Bit 0 (Py_TAG_REFCNT) is ignored only in pointer space
             * (a < Py_PTR_LIMIT, i.e., top 16 bits zero), never for inline
             * ints/floats/indices. */
            static_assert(Py_PTR_LIMIT == ((uintptr_t)1 << 48),
                          "val.Same assumes Py_PTR_LIMIT == 1 << 48");
            static_assert(Py_TAG_REFCNT == 1,
                          "val.Same assumes Py_TAG_REFCNT is bit 0");
            _PyTraceV_val_Same v = _PyTraceV_val_Same_of(ir, k);
            load_into(c, R10, v.a);
            load_into(c, R11, v.b);
            rr(c, 0x31, R10, R11);          // xor r11, r10  (r11 = a ^ b)
            shift_imm(c, 5, R10, 48);       // shr r10, 48   (ZF=1 iff a < Py_PTR_LIMIT)
            setcc(c, CC_E, R10);            // r10 = (a < Py_PTR_LIMIT) ? 1 : 0
            alu_imm(c, 6, R10, -1);         // xor r10, -1   (r10 = ~is_pointer_space)
            rr(c, 0x85, R10, R11);          // test r11, r10 (ZF=1 iff masked diff == 0)
            test_done(c, k, CC_E);
            return;
        }
        case _PyTRACE_OP_arith_SameBool: {
            _PyTraceV_arith_SameBool v = _PyTraceV_arith_SameBool_of(ir, k);
            int32_t imm;
            if (c->fused_value == v.a && const_imm32(c, v.b, &imm) &&
                (imm == 0 || imm == 1)) {
                int cc = imm == 0 ? negate(c->fused_cc) : c->fused_cc;
                c->fused_value = _PyTRACE_NO_REF;
                test_done(c, k, cc);
                return;
            }
            compare(c, k, v.a, v.b, CC_E);
            return;
        }
        case _PyTRACE_OP_val_AsObject:
            /* The pointer without the immortal tag */
            dst = def_reg(c, k);
            load_into(c, dst, _PyTraceV_val_AsObject_of(ir, k).v);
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
            if (_PyTraceCodegen_FactHas(c, v, _PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_FLOAT))) {
                mov_imm(c, R11, -(int64_t)Py_DOUBLE_OFFSET);
                rr(c, 0x01, use_gpr(c, v, R10), R11);
                movq_to_xmm(c, x, R11);
                def_done(c, k, x);
                return;
            }
            if (_PyTraceCodegen_FactHas(c, v, _PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_INT))) {
                mov_rr(c, R10, use_gpr(c, v, R10));
                shift_imm(c, 4, R10, Py_INT_SHIFT);
                shift_imm(c, 7, R10, Py_INT_SHIFT);
                sse_rr(c, 0xF2, 1, 0x2A, x, R10);   // cvtsi2sd x, r10
                def_done(c, k, x);
                return;
            }
            mov_rr(c, R10, use_gpr(c, v, R10));
            mov_rr(c, R11, R10);
            not_r(c, R11);
            shift_imm(c, 5, R11, 64 - Py_INT_SHIFT);
            uint32_t is_int = jcc_short_fwd(c, CC_E);
            alu_imm64(c, 5, R10, Py_DOUBLE_OFFSET);
            movq_to_xmm(c, x, R10);
            uint32_t done = jmp_short_fwd(c);
            patch_short_fwd(c, is_int);
            shift_imm(c, 4, R10, Py_INT_SHIFT);
            shift_imm(c, 7, R10, Py_INT_SHIFT);
            sse_rr(c, 0xF2, 1, 0x2A, x, R10);   // cvtsi2sd x, r10
            patch_short_fwd(c, done);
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
            if (c->uses != NULL && c->uses[k] == 0) {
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

/* ---- Arithmetic, numeric and family dispatch --------------------------- */

/* x = a OP b on doubles (opcode: addsd 58, mulsd 59, subsd 5C, divsd 5E) */
static void
binary_doubles(_PyTraceCodegen *c, _PyTraceRef k, _PyTraceRef va, _PyTraceRef vb, uint8_t opcode)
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
            int dst = def_reg(c, k);
            load_into(c, dst, v.i);
            int32_t imm;
            if (const_imm32(c, v.n, &imm)) {
                lea(c, R11, dst, NO_INDEX, 1, imm);
            }
            else {
                int rn = v.n == v.i ? dst : use_gpr(c, v.n, R11);
                lea(c, R11, dst, rn, 1, 0);
            }
            rr(c, 0x85, dst, dst);          // test dst, dst
            cmov(c, CC_S, dst, R11);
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
            rr(c, 0x85, RDX, RDX);
            uint32_t exact1 = jcc_short_fwd(c, CC_E);
            rr(c, 0x31, R11, RDX);          // xor rdx, r11
            uint32_t exact2 = jcc_short_fwd(c, CC_NS);
            alu_imm(c, 5, R10, 1);
            patch_short_fwd(c, exact1);
            patch_short_fwd(c, exact2);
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
            rr(c, 0x85, RDX, RDX);
            uint32_t done1 = jcc_short_fwd(c, CC_E);
            mov_rr(c, R10, RDX);
            rr(c, 0x31, R11, R10);          // xor r10, r11
            uint32_t done2 = jcc_short_fwd(c, CC_NS);
            rr(c, 0x01, R11, RDX);          // add rdx, r11
            patch_short_fwd(c, done1);
            patch_short_fwd(c, done2);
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
            rr(c, 0x85, R10, R10);
            uint32_t zero = jcc_short_fwd(c, CC_E);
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
            patch_short_fwd(c, zero);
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
            alu_imm(c, 7, R11, 63);
            uint32_t counted = jcc_short_fwd(c, CC_LE);
            mov_imm(c, R11, 63);
            patch_short_fwd(c, counted);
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
            binary_doubles(c, k, v.a, v.b, 0x5E);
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
            /* Equal and ordered: ZF set, PF clear.  Short-circuit != (ZF=0),
             * else setp r10b; test r10b, r10b leaves ZF=1 iff PF=0 (CC_E). */
            _PyTraceV_arith_EqDoubles v = _PyTraceV_arith_EqDoubles_of(ir, k);
            int a = use_xmm(c, v.a, XMM_SCRATCH_A);
            int b = use_xmm(c, v.b, XMM_SCRATCH_B);
            sse_rr(c, 0x66, 0, 0x2E, a, b);    // ucomisd a, b
            uint32_t ne = jcc_short_fwd(c, CC_NE);
            WROTE(c, R10);
            rex(c, 0, 0, 0, R10, 1);
            _PyTraceCodegen_Byte(c, 0x0F);
            _PyTraceCodegen_Byte(c, (uint8_t)(0x90 | CC_P));
            modrm_rr(c, 0, R10);               // setp r10b
            rex(c, 0, R10, 0, R10, 1);
            _PyTraceCodegen_Byte(c, 0x84);
            modrm_rr(c, R10, R10);             // test r10b, r10b
            patch_short_fwd(c, ne);
            test_done_flags(c, k, CC_E);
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
             * inline ints ((a & b) >= Py_INT_BASE).  Zero 64-bit immediates;
             * short-circuits into flags so the following guard/branch fuses. */
            static_assert(Py_DOUBLE_OFFSET == ((uintptr_t)1 << 49),
                          "val.FloatOperands assumes Py_DOUBLE_OFFSET == 1 << 49");
            _PyTraceV_val_FloatOperands v = _PyTraceV_val_FloatOperands_of(ir, k);
            if (v.a == v.b) {
                inline_float_cmp(c, v.a);
                test_done_flags(c, k, CC_B);
                return;
            }
            mov_rr(c, R10, use_gpr(c, v.a, R10));
            shift_imm(c, 5, R10, 49);
            uint32_t fail_a = jcc_short_fwd(c, CC_E);
            mov_rr(c, R10, use_gpr(c, v.b, R10));
            shift_imm(c, 5, R10, 49);
            uint32_t fail_b = jcc_short_fwd(c, CC_E);
            mov_rr(c, R10, use_gpr(c, v.a, R10));
            rr(c, 0x21, use_gpr(c, v.b, R11), R10);
            not_r(c, R10);
            shift_imm(c, 5, R10, 64 - Py_INT_SHIFT);
            patch_short_fwd(c, fail_a);
            patch_short_fwd(c, fail_b);
            test_done_flags(c, k, CC_NE);
            return;
        }
        case _PyTRACE_OP_val_ExactBool: {
            _PyTraceV_val_ExactBool v = _PyTraceV_val_ExactBool_of(ir, k);
            uint64_t tbits = PyValue_True.bits;
            uint64_t fbits = PyValue_False.bits;
            uint64_t diff_mask = tbits ^ fbits;
            int r = use_gpr(c, v.v, R10);
            if (diff_mask != 0 && (diff_mask & (diff_mask - 1)) == 0 &&
                diff_mask <= (uint64_t)INT32_MAX) {
                /* True and False differ in a single bit: (v | mask) == (T | mask) */
                mov_rr(c, R10, r);
                alu_imm(c, 1, R10, (int32_t)diff_mask);
                cmp_word(c, R10, tbits | diff_mask);
                test_done_flags(c, k, CC_E);
                return;
            }
            cmp_word(c, r, tbits);
            uint32_t yes = jcc_short_fwd(c, CC_E);
            int64_t delta = (int64_t)(fbits - tbits);
            if (delta >= INT32_MIN && delta <= INT32_MAX) {
                alu_imm(c, 0, R11, (int32_t)delta);
                rr(c, 0x39, R11, r);
            }
            else {
                cmp_word(c, r, fbits);
            }
            patch_short_fwd(c, yes);
            test_done_flags(c, k, CC_E);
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
            int64_t delta = (int64_t)(PyValue_True.bits - PyValue_False.bits);
            if (delta >= INT32_MIN && delta <= INT32_MAX) {
                lea(c, R11, dst, NO_INDEX, 1, (int32_t)delta);
            }
            else {
                mov_imm(c, R11, (int64_t)PyValue_True.bits);
            }
            cmov(c, cc, dst, R11);
            def_done(c, k, dst);
            return;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s has no machine lowering", k, _PyTrace_Ops[ins->op].name);
    }
}

/* The trace's own ops, and frame.MarkDeparture */
static void
lower_trace(_PyTraceCodegen *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    const _PyTraceIR *ir = c->ir;
    switch (ins->op) {
        case _PyTRACE_OP_trace_Const:
            /* No code: a use loads or encodes it (_PyTRACE_LOC_CONST) */
            return;
        case _PyTRACE_OP_trace_Slot:
            lower_slot(c, k, ins);
            return;
        case _PyTRACE_OP_trace_Thread:
        case _PyTRACE_OP_trace_Frame: {
            int pinned = ins->op == _PyTRACE_OP_trace_Thread
                ? _PyTraceCodegen_PinnedThread(c)
                : _PyTraceCodegen_PinnedFrame(c);
            if (pinned >= 0) {
                assert(c->cur[k].where == _PyTRACE_LOC_GPR && c->cur[k].reg == pinned);
                return;
            }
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
            _PyTraceX64_Epilogue(c);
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
            /* IR_MARK_DEPARTURE() marks a baseline/method unit's departure; a
             * trace leaves only by its exits, so it is nothing there */
            if (c->method_jit) {
                int ts = _PyTraceCodegen_PinnedThread(c);
                if (ts < 0) {
                    ts = R11;
                    load(c, R11, RSP, NO_INDEX, 1,
                         _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8, 0);
                }
                /* mov byte [ts + offsetof(_PyThreadStateImpl, jit_departing)], 1 */
                rex(c, 0, 0, 0, ts, 0);
                _PyTraceCodegen_Byte(c, 0xC6);
                mem(c, 0, ts, NO_INDEX, 1,
                    (int32_t)offsetof(_PyThreadStateImpl, jit_departing));
                _PyTraceCodegen_Byte(c, 1);
            }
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
            int r = use_gpr(c, cond, R11);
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
            int ts = _PyTraceCodegen_PinnedThread(c);
            if (ts < 0) {
                ts = R11;
                load(c, R11, RSP, NO_INDEX, 1,
                     _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8, 0);
            }
            /* test qword [ts + eval_breaker], events mask */
            rex(c, 1, 0, 0, ts, 0);
            _PyTraceCodegen_Byte(c, 0xF7);
            mem(c, 0, ts, NO_INDEX, 1, (int32_t)offsetof(PyThreadState, eval_breaker));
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
            int ts = _PyTraceCodegen_PinnedThread(c);
            if (ts < 0) {
                ts = R11;
                load(c, R11, RSP, NO_INDEX, 1,
                     _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8, 0);
            }
            lea(c, R10, RSP, NO_INDEX, 1, -RESIDUAL_STACK);
            rex(c, 1, R10, 0, ts, 0);
            _PyTraceCodegen_Byte(c, 0x3B);      // cmp r10, [ts + c_stack_soft_limit]
            mem(c, R10, ts, NO_INDEX, 1,
                (int32_t)offsetof(_PyThreadStateImpl, c_stack_soft_limit));
            test_done(c, k, CC_A);
            return;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyTrace_Ops[ins->op].name);
    }
}

/* Field loads and stores, and addresses in an object */
static void
lower_memory(_PyTraceCodegen *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    const _PyTraceIR *ir = c->ir;
    switch (ins->op) {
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
            if (is_folded_address_at(c, k)) {
                return;
            }
            _PyTraceV_obj_AddressAt v = _PyTraceV_obj_AddressAt_of(ir, k);
            int32_t imm = 0;
            int has_imm = const_imm32(c, v.offset, &imm);
            int base;
            if (is_const(c, v.obj)) {
                uint64_t addr = (uint64_t)_PyTraceV_trace_Const_of(ir, v.obj).value;
                base = load_const_base_r10(c, addr, &imm);
            }
            else {
                if (c->cur[v.obj].where != _PyTRACE_LOC_GPR) {
                    x64_cache.has_r10 = 0;
                }
                base = use_gpr(c, v.obj, R10);
            }
            int dst = def_reg(c, k);
            if (dst == R10) {
                x64_cache.has_r10 = 0;
            }
            if (has_imm) {
                lea(c, dst, base, NO_INDEX, 1, imm);
            }
            else {
                lea(c, dst, base, use_gpr(c, v.offset, R11), 1, imm);
            }
            def_done(c, k, dst);
            return;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyTrace_Ops[ins->op].name);
    }
}

/* The count operations of a word */
static void
lower_count(_PyTraceCodegen *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    const _PyTraceIR *ir = c->ir;
    switch (ins->op) {
        case _PyTRACE_OP_own_Dup:
            lower_dup(c, k, _PyTraceV_own_Dup_of(ir, k).value);
            return;
        case _PyTRACE_OP_own_Close:
            lower_close(c, ins, _PyTraceV_own_Close_of(ir, k).value);
            return;
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyTrace_Ops[ins->op].name);
    }
}

/* Integer arithmetic and bitwise operations */
static void
lower_alu(_PyTraceCodegen *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    const _PyTraceIR *ir = c->ir;
    switch (ins->op) {
        case _PyTRACE_OP_arith_Add: {
            if (is_folded_addr_offset_alu(c, k, NULL)) {
                return;
            }
            _PyTraceV_arith_Add v = _PyTraceV_arith_Add_of(ir, k);
            alu(c, k, v.a, v.b, 0x01, 0);
            return;
        }
        case _PyTRACE_OP_arith_Sub: {
            if (is_folded_addr_offset_alu(c, k, NULL)) {
                return;
            }
            _PyTraceV_arith_Sub v = _PyTraceV_arith_Sub_of(ir, k);
            alu(c, k, v.a, v.b, 0x29, 5);
            return;
        }
        case _PyTRACE_OP_arith_And: {
            if (is_folded_and_zero_test(c, k)) {
                return;
            }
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
            int32_t imm;
            if (const_imm32(c, v.b, &imm)) {
                int dst = def_reg(c, k);
                if (imm > 0 && (imm & (imm - 1)) == 0) {
                    load_into(c, dst, v.a);
                    int sh = 0;
                    while ((1u << sh) < (unsigned)imm) {
                        sh++;
                    }
                    if (sh > 0) {
                        shift_imm(c, 4, dst, sh);
                    }
                    def_done(c, k, dst);
                    return;
                }
                int ra = use_gpr(c, v.a, R11);
                WROTE(c, dst);
                rex(c, 1, dst, 0, ra, 0);
                if (imm == (int8_t)imm) {
                    _PyTraceCodegen_Byte(c, 0x6B);
                    modrm_rr(c, dst, ra);
                    _PyTraceCodegen_Byte(c, (uint8_t)imm);
                }
                else {
                    _PyTraceCodegen_Byte(c, 0x69);
                    modrm_rr(c, dst, ra);
                    imm32(c, imm);
                }
                def_done(c, k, dst);
                return;
            }
            alu(c, k, v.a, v.b, 0xAF, -1);
            return;
        }
        case _PyTRACE_OP_arith_Xor: {
            _PyTraceV_arith_Xor v = _PyTraceV_arith_Xor_of(ir, k);
            alu(c, k, v.a, v.b, 0x31, 6);
            return;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyTrace_Ops[ins->op].name);
    }
}

/* Integer shifts, whose count is in rcx */
static void
lower_shift(_PyTraceCodegen *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    const _PyTraceIR *ir = c->ir;
    switch (ins->op) {
        case _PyTRACE_OP_arith_Shl: {
            _PyTraceV_arith_Shl v = _PyTraceV_arith_Shl_of(ir, k);
            shift(c, k, v.a, v.b, 4);
            return;
        }
        case _PyTRACE_OP_arith_Shr: {
            /* Arithmetic: the checker admits Shr only on a signed type */
            _PyTraceV_arith_Shr v = _PyTraceV_arith_Shr_of(ir, k);
            shift(c, k, v.a, v.b, 7);
            return;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyTrace_Ops[ins->op].name);
    }
}

/* Integer compares */
static void
lower_compare(_PyTraceCodegen *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    const _PyTraceIR *ir = c->ir;
    switch (ins->op) {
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
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyTrace_Ops[ins->op].name);
    }
}

/* Integer arithmetic whose overflow takes a case */
static void
lower_checked(_PyTraceCodegen *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    const _PyTraceIR *ir = c->ir;
    switch (ins->op) {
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
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyTrace_Ops[ins->op].name);
    }
}

/* Double arithmetic */
static void
lower_doubles(_PyTraceCodegen *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    const _PyTraceIR *ir = c->ir;
    switch (ins->op) {
        case _PyTRACE_OP_arith_AddDoubles: {
            _PyTraceV_arith_AddDoubles v = _PyTraceV_arith_AddDoubles_of(ir, k);
            binary_doubles(c, k, v.a, v.b, 0x58);
            return;
        }
        case _PyTRACE_OP_arith_SubDoubles: {
            _PyTraceV_arith_SubDoubles v = _PyTraceV_arith_SubDoubles_of(ir, k);
            binary_doubles(c, k, v.a, v.b, 0x5C);
            return;
        }
        case _PyTRACE_OP_arith_MulDoubles: {
            _PyTraceV_arith_MulDoubles v = _PyTraceV_arith_MulDoubles_of(ir, k);
            binary_doubles(c, k, v.a, v.b, 0x59);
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
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyTrace_Ops[ins->op].name);
    }
}

/* Each MACHINE op's row of constraints and its family's function, declared
 * in lib/machine.rop and lib/x64.rop */
#include "generated_trace_x64.c.h"

static int
op_preserves_r10(uint16_t op)
{
    switch (op) {
        case _PyTRACE_OP_trace_Const:
        case _PyTRACE_OP_trace_Thread:
        case _PyTRACE_OP_trace_Frame:
        case _PyTRACE_OP_trace_Slot:
        case _PyTRACE_OP_trace_Guard:
        case _PyTRACE_OP_trace_PollGuard:
        case _PyTRACE_OP_frame_MarkDeparture:
        case _PyTRACE_OP_obj_LoadField:
        case _PyTRACE_OP_obj_StoreField:
        case _PyTRACE_OP_obj_InitField:
        case _PyTRACE_OP_obj_AddressAt:
        case _PyTRACE_OP_arith_Add:
        case _PyTRACE_OP_arith_Sub:
        case _PyTRACE_OP_arith_And:
        case _PyTRACE_OP_arith_Or:
        case _PyTRACE_OP_arith_Mul:
        case _PyTRACE_OP_arith_Xor:
        case _PyTRACE_OP_arith_Eq:
        case _PyTRACE_OP_arith_Ne:
        case _PyTRACE_OP_arith_Lt:
        case _PyTRACE_OP_arith_Le:
        case _PyTRACE_OP_arith_LtU:
        case _PyTRACE_OP_arith_SameBool:
        case _PyTRACE_OP_val_IsObject:
        case _PyTRACE_OP_val_AsObject:
        case _PyTRACE_OP_val_Present:
        case _PyTRACE_OP_val_OwnerPresent:
#ifndef Py_REF_DEBUG
        case _PyTRACE_OP_own_Dup:
#endif
            return 1;
        default:
            return 0;
    }
}

void
_PyTraceTarget_Lower(_PyTraceCodegen *c, _PyTraceRef k)
{
    const _PyTraceIns *ins = &c->ir->ins[k];
    if (_PyTraceTarget_Rows[ins->op].lower == NULL) {
        _PyTRACE_FAIL(c, "%%%u: %s has no machine lowering", k, _PyTrace_Ops[ins->op].name);
    }
    if (x64_cache.cg != c || x64_cache.ir != c->ir || x64_cache.end_len != c->len) {
        x64_cache.has_r10 = 0;
    }
    x64_cache.cg = c;
    x64_cache.ir = c->ir;
    x64_cache.r10_set_here = 0;
    if (!op_preserves_r10(ins->op)) {
        x64_cache.has_r10 = 0;
    }
    else if (ins->op != _PyTRACE_OP_obj_LoadField &&
             ins->op != _PyTRACE_OP_obj_StoreField &&
             ins->op != _PyTRACE_OP_obj_InitField &&
             ins->op != _PyTRACE_OP_obj_AddressAt &&
             _PyTraceCodegen_HasResult(ins) &&
             ins->rep != _PyTRACE_REP_F64 &&
             c->cur[k].where == _PyTRACE_LOC_SPILL) {
        x64_cache.has_r10 = 0;
    }
    _PyTraceTarget_Rows[ins->op].lower(c, k, ins);
#ifndef NDEBUG
    if (x64_cache.has_r10 && !x64_cache.r10_set_here) {
        assert(!(c->written[_PyTRACE_GPR] & BIT(R10)));
    }
#endif
    x64_cache.end_len = c->len;
}

#endif  /* _PY_JIT_SUPPORTED */
