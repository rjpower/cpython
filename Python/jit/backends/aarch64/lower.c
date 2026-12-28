/*
 * AArch64 instruction selection for shared SSA MACHINE ops, deferred cold-close
 * stubs (_PyJitTarget_ColdClose), and direct/indirect C helper calls over asm.h
 * and masm.h.
 *
 * Every lowering writes only its assigned destination register, target scratch
 * registers (x16, x17, d30, d31), and the clobber set declared in
 * _PyJitTarget_Rows so the linear-scan allocator in target/alloc.c stays sound.
 * ABI tables, prologues, exits, and fast-links live in trace.c.
 */

#include "Python.h"
#include "pycore_ceval.h"           // _PY_EVAL_EVENTS_MASK
#include "pycore_freelist_state.h"  // struct _Py_freelists
#include "pycore_global_objects.h"  // _Py_SINGLETON(strings)
#include "pycore_interpframe.h"
#include "pycore_jit_memory.h"
#include "pycore_jit_unwind.h"
#include "pycore_list.h"            // _PyList_ReserveOne(), _PyList_TrackFromJit()
#include "pycore_lock.h"            // PyMutex
#include "pycore_pythonrun.h"       // _PyOS_STACK_MARGIN_BYTES
#include "pycore_range.h"           // PyRangeIter_Type
#include "pycore_rop_metadata.h"    // ROP_RELATION_EQ, ROP_RELATION_NE
#include "pycore_runtime.h"         // _PyRuntime
#include "pycore_tstate.h"          // _PyThreadStateImpl
#include "pycore_typeobject.h"      // _PyType_SlotIter()
#include "pycore_unicodeobject.h"   // _PyUnicode_Equal()
#include "pycore_value.h"
#define PYJIT_ALLOW_IR_IMPL 1
#include "ir_impl.h"
#include "jit_facts.h"
#include "jit_target.h"
#include "jit_trace_target.h"

#ifdef _PY_JIT_SUPPORTED

#include "masm.h"

#define RESIDUAL_STACK (4 * (int32_t)_PyOS_STACK_MARGIN_BYTES)

/* int _PyTrace_Dealloc(PyObject *op) */
static const _PyTraceCSig DEALLOC_SIG = {
    1, 1, {_PyTRACE_CS_INT(4, 1)}, {_PyTRACE_CS_PTR},
};

/* ---- Shared lowering helpers ---- */

static const _PyJitAddrCaps A64_ADDR_CAPS = {
    .min_disp = -(1 << 24) + 1,
    .max_disp = (1 << 24) - 1,
    .allow_scaled_index = 1,
    .allow_const_base = 1,
};

static inline int
const_imm32(const _PyJitCodegen *c, _PyJitRef v, int32_t *out)
{
    return _PyJitCodegen_ConstImm32(c, v, out);
}

#ifdef _Py_NO_GC_HEAD
static void emit_list_maintain_tracking(_PyJitCodegen *c, _PyJitRef list_ref,
                                        _PyJitRef item_ref);
#endif

static void test_done(_PyJitCodegen *c, _PyJitRef k, int cc);

static int
try_fuse_bool_cmp(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    int neg = 0;
    if (c->fused_cc < 0 || c->fused_value == _PyJIT_NO_REF ||
        !_PyJitCodegen_MatchBoolConstCmp(c->ir, ins, c->fused_value, &neg))
    {
        return 0;
    }
    int cc = neg ? a64_negate_cc(c->fused_cc) : c->fused_cc;
    c->fused_value = _PyJIT_NO_REF;
    test_done(c, k, cc);
    return 1;
}

static void
test_done(_PyJitCodegen *c, _PyJitRef k, int cc)
{
    assert(_PyJit_Machine[c->ir->ins[k].op].flags & _PyJIT_CON_FUSES);
    if (_PyJitCodegen_CanFuseCmp(c, k) || _PyJitCodegen_CanFuseSameBool(c, k)) {
        c->fuse_want = _PyJIT_NO_REF;
        c->fused_value = k;
        c->fused_cc = cc;
        return;
    }
    int dst = def_reg(c, k);
    a64_cset(&c->a, dst, cc);
    def_done(c, k, dst);
}

static void
cold_call1_finish(_PyJitCodegen *c, _PyJitRef k, JitLabel cold, JitLabel done,
                  int arg_reg, const void *fn)
{
    if (_PyJitCodegen_CanFuseColdGuard(c, k)) {
        _PyJitCodegen_PushColdCall1(c, cold.id, done.id, arg_reg, fn, -1);
        c->fuse_want = _PyJIT_NO_REF;
        c->fused_value = k;
        c->fused_cc = -1;
        return;
    }
    JitLabel fail = _PyJitAsm_NewLabel(&c->a);
    JitLabel after = _PyJitAsm_NewLabel(&c->a);
    _PyJitCodegen_PushColdCall1(c, cold.id, done.id, arg_reg, fn, fail.id);
    int dst = def_reg(c, k);
    a64_mov_imm(&c->a, dst, 1);
    a64_b(&c->a, after);
    _PyJitAsm_BindLabel(&c->a, fail);
    a64_mov_imm(&c->a, dst, 0);
    _PyJitAsm_BindLabel(&c->a, after);
    def_done(c, k, dst);
}

static void
load_into(_PyJitCodegen *c, int dst, _PyJitRef a)
{
    int r = use_gpr(c, a, dst);
    if (r != dst) {
        a64_mov_rr(&c->a, dst, r);
    }
}

static void
alu_imm_or_reg(_PyJitCodegen *c, A64AluOp op, int dst, int ra, _PyJitRef b)
{
    if (is_const(c, b)) {
        int64_t imm = _PyJitV_core_Const_of(c->ir, b).value;
        int creg = _PyJitCodegen_LoopConstReg(c, (uint64_t)imm);
        if (creg >= 0) {
            a64_alu_rr(&c->a, op, dst, ra, creg);
            return;
        }
        switch (op) {
            case A64_ALU_ADD:
                a64_add_imm(&c->a, dst, ra, imm);
                return;
            case A64_ALU_SUB:
                a64_sub_imm(&c->a, dst, ra, imm);
                return;
            case A64_ALU_AND:
                a64_and_imm(&c->a, dst, ra, (uint64_t)imm);
                return;
            case A64_ALU_OR:
                a64_orr_imm(&c->a, dst, ra, (uint64_t)imm);
                return;
            case A64_ALU_XOR:
                a64_eor_imm(&c->a, dst, ra, (uint64_t)imm);
                return;
            case A64_ALU_MUL:
                break;
        }
    }
    int rb = use_gpr(c, b, A64_SCRATCH1);
    a64_alu_rr(&c->a, op, dst, ra, rb);
}

static void
alu(_PyJitCodegen *c, _PyJitRef k, _PyJitRef a, _PyJitRef b, A64AluOp op)
{
    int dst = def_reg(c, k);
    int ra = use_gpr(c, a, A64_SCRATCH0);
    alu_imm_or_reg(c, op, dst, ra, b);
    def_done(c, k, dst);
}

static void
shift_op(_PyJitCodegen *c, _PyJitRef k, _PyJitRef a, _PyJitRef b, int kind)
{
    int dst = def_reg(c, k);
    int ra = use_gpr(c, a, A64_SCRATCH0);
    int32_t imm;
    if (const_imm32(c, b, &imm)) {
        if (kind == 2) {
            a64_lsr_imm(&c->a, dst, ra, imm & 63);
        }
        else if (kind == 1) {
            a64_asr_imm(&c->a, dst, ra, imm & 63);
        }
        else {
            a64_lsl_imm(&c->a, dst, ra, imm & 63);
        }
        def_done(c, k, dst);
        return;
    }
    int rb = use_gpr(c, b, A64_SCRATCH1);
    if (kind == 2) {
        a64_lsr_rr(&c->a, dst, ra, rb);
    }
    else if (kind == 1) {
        a64_asr_rr(&c->a, dst, ra, rb);
    }
    else {
        a64_lsl_rr(&c->a, dst, ra, rb);
    }
    def_done(c, k, dst);
}

static inline int
a64_cmp_cc(_PyJitCmpOp op)
{
    switch (op) {
        case _PyJIT_CMP_EQ:  return A64_CC_EQ;
        case _PyJIT_CMP_NE:  return A64_CC_NE;
        case _PyJIT_CMP_LT:  return A64_CC_LT;
        case _PyJIT_CMP_LE:  return A64_CC_LE;
        case _PyJIT_CMP_GT:  return A64_CC_GT;
        case _PyJIT_CMP_GE:  return A64_CC_GE;
        case _PyJIT_CMP_LTU: return A64_CC_CC;
        case _PyJIT_CMP_LEU: return A64_CC_LS;
        case _PyJIT_CMP_GTU: return A64_CC_HI;
        case _PyJIT_CMP_GEU: return A64_CC_CS;
    }
    Py_UNREACHABLE();
}

/* Fold arith.And(x, mask) + Eq/Ne(0) into a single TST x, #logical_imm64
 * whenever mask encodes cleanly as an ARMv8-A 64-bit bitmask immediate. */
static int
a64_is_folded_and_zero_test(const _PyJitCodegen *c, _PyJitRef p,
                            _PyJitRef *src_out, uint64_t *mask_out)
{
    _PyJitRef src = _PyJIT_NO_REF;
    uint64_t mask = 0;
    if (!_PyJitCodegen_MatchAndZeroTest(c, p, 0, &src, &mask)) {
        return 0;
    }
    uint32_t enc = 0;
    if (!a64_encode_logical_imm64(mask, &enc)) {
        return 0;
    }
    if (src_out != NULL) {
        *src_out = src;
    }
    if (mask_out != NULL) {
        *mask_out = mask;
    }
    return 1;
}

static void
compare(_PyJitCodegen *c, _PyJitRef k, _PyJitRef a, _PyJitRef b, _PyJitCmpOp op)
{
    _PyJitCodegen_CanonicalizeCmp(c, &a, &b, &op, -4095, 4095);
    int cc = a64_cmp_cc(op);
    if (a64_is_const_zero(c, b)) {
        _PyJitRef src = _PyJIT_NO_REF;
        uint64_t mask = 0;
        if ((op == _PyJIT_CMP_EQ || op == _PyJIT_CMP_NE) &&
            a64_is_folded_and_zero_test(c, a, &src, &mask))
        {
            int ra = use_gpr(c, src, A64_SCRATCH0);
            a64_tst_imm(&c->a, ra, mask);
            test_done(c, k, cc);
            return;
        }
        int ra = use_gpr(c, a, A64_SCRATCH0);
        a64_cmp_imm(&c->a, ra, 0);
        test_done(c, k, cc);
        return;
    }
    int ra = use_gpr(c, a, A64_SCRATCH0);
    if (is_const(c, b)) {
        int64_t imm = _PyJitV_core_Const_of(c->ir, b).value;
        int creg = _PyJitCodegen_LoopConstReg(c, (uint64_t)imm);
        if (creg >= 0) {
            a64_cmp_rr(&c->a, ra, creg);
        }
        else {
            a64_cmp_imm(&c->a, ra, imm);
        }
        test_done(c, k, cc);
        return;
    }
    int rb = use_gpr(c, b, A64_SCRATCH1);
    a64_cmp_rr(&c->a, ra, rb);
    test_done(c, k, cc);
}

/* ---- Memory and counts ---- */

typedef struct {
    int base;
    int index;
    int scale;
    int32_t disp;
    int width;
    int is_signed;
} a64_address;

static int
load_const_base_x16(_PyJitCodegen *c, uint64_t addr, int32_t *disp_io, int width)
{
    if (c->a.target_cache.has_const_base && c->a.target_cache.const_ctx == c->ir) {
        int64_t sdiff = (int64_t)(addr - c->a.target_cache.const_base);
        if (sdiff > -(1LL << 24) && sdiff < (1LL << 24)) {
            int64_t total = sdiff + (int64_t)*disp_io;
            if (a64_offset_fits_mem(total, width)) {
                *disp_io = (int32_t)total;
                return A64_SCRATCH0;
            }
        }
    }
    a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)addr);
    c->a.target_cache.const_base = addr;
    c->a.target_cache.const_ctx = c->ir;
    c->a.target_cache.has_const_base = 1;
    return A64_SCRATCH0;
}

static int
resolve_base_gpr(_PyJitCodegen *c, const _PyJitAddrPlan *plan,
                 int32_t *disp_io, int width)
{
    if (plan->const_base_valid) {
        int creg = _PyJitCodegen_LoopConstReg(c, plan->const_base);
        if (creg >= 0) {
            return creg;
        }
        return load_const_base_x16(c, plan->const_base, disp_io, width);
    }
    return use_gpr(c, plan->base, A64_SCRATCH0);
}

/* Materialize [a->base + a->index * a->scale + a->disp] into dst.
 * When a->index != NO_INDEX, uses A64_SCRATCH0/A64_SCRATCH1 carefully. */
static void
emit_effective_addr(_PyJitAsm *a, int dst, const a64_address *addr)
{
    if (addr->index == NO_INDEX) {
        a64_add_imm(a, dst, addr->base, (int64_t)addr->disp);
        return;
    }
    int sh = -1;
    switch (addr->scale) {
        case 1: sh = 0; break;
        case 2: sh = 1; break;
        case 4: sh = 2; break;
        case 8: sh = 3; break;
        default: break;
    }
    if (sh >= 0) {
        a64_add_rr_sh(a, dst, addr->base, addr->index, A64_SHIFT_LSL, sh);
    }
    else {
        /* Rare non-power-of-two scale (e.g. inline struct array). */
        int tmp = (dst != addr->base && dst != addr->index) ? dst
                  : (addr->base != A64_SCRATCH0 && addr->index != A64_SCRATCH0)
                    ? A64_SCRATCH0 : A64_SCRATCH1;
        assert(tmp != addr->base && tmp != addr->index);
        a64_mov_imm(a, tmp, (int64_t)addr->scale);
        a64_mul_rr(a, tmp, addr->index, tmp);
        a64_add_rr(a, dst, addr->base, tmp);
    }
    if (addr->disp != 0) {
        a64_add_imm(a, dst, dst, (int64_t)addr->disp);
    }
}

static a64_address
field_address(_PyJitCodegen *c, const _PyTraceAccess *access, int *member)
{
    const _PyJitFieldInfo *f = &_PyJit_Fields[access->field];
    int indexed = access->index != _PyJIT_NO_REF;
    *member = 0;

    int32_t disp = f->offset;
    int width = f->size;
    int is_signed = f->is_signed;
    if (f->shape != _PyJIT_SHAPE_SCALAR) {
        if (!indexed && access->at < 0) {
            *member = 1;
            width = 8;
        }
        else if (!indexed && f->shape != _PyJIT_SHAPE_POINTED) {
            disp += (int32_t)(access->at * f->size);
        }
    }

    _PyJitRef idx_ref = indexed ? access->index : _PyJIT_NO_REF;
    int scale = indexed ? f->size : 1;
    _PyJitAddrPlan plan;
    if (f->shape != _PyJIT_SHAPE_POINTED) {
        _PyJitCodegen_FoldAddrBase(c, access->obj, idx_ref, scale, disp,
                                   &A64_ADDR_CAPS, &plan);
    }
    else {
        int is_cb = is_const(c, access->obj);
        plan = (_PyJitAddrPlan){
            .base = is_cb ? _PyJIT_NO_REF : access->obj,
            .index = idx_ref,
            .const_base = is_cb
                ? (uint64_t)_PyJitV_core_Const_of(c->ir, access->obj).value : 0,
            .disp = disp,
            .scale = (uint8_t)scale,
            .const_base_valid = (uint8_t)is_cb,
        };
    }

    disp = plan.disp;
    int base = resolve_base_gpr(c, &plan, &disp,
                                (f->shape == _PyJIT_SHAPE_POINTED && !*member)
                                    ? 8 : width);
    a64_address addr = {base, NO_INDEX, (int)plan.scale, disp, width, is_signed};
    if (f->shape == _PyJIT_SHAPE_POINTED && !*member) {
        a64_load(&c->a, A64_SCRATCH0, base, disp, 8, 0);
        addr.base = A64_SCRATCH0;
        addr.disp = indexed ? 0 : (int32_t)(access->at * f->size);
        if (plan.index != _PyJIT_NO_REF &&
            _PyJitCodegen_TryFoldConstIndex(c, plan.index, addr.scale,
                                            &addr.disp, &A64_ADDR_CAPS))
        {
            addr.scale = 1;
            plan.index = _PyJIT_NO_REF;
        }
    }
    if (plan.index != _PyJIT_NO_REF) {
        addr.index = use_gpr(c, plan.index, A64_SCRATCH1);
    }
    return addr;
}

static a64_address
raw_mem_address(_PyJitCodegen *c, _PyJitRef base_ref, int64_t offset, int width)
{
    _PyJitAddrPlan plan;
    _PyJitCodegen_FoldAddrBase(c, base_ref, _PyJIT_NO_REF, 1, (int32_t)offset,
                               &A64_ADDR_CAPS, &plan);
    int32_t disp = plan.disp;
    int base = resolve_base_gpr(c, &plan, &disp, width);
    a64_address addr = {base, NO_INDEX, (int)plan.scale, disp, width, 0};
    if (plan.index != _PyJIT_NO_REF) {
        addr.index = use_gpr(c, plan.index, A64_SCRATCH1);
    }
    return addr;
}

static void
load_from_addr(_PyJitAsm *a, int dst, const a64_address *addr)
{
    if (addr->index == NO_INDEX) {
        a64_load(a, dst, addr->base, addr->disp, addr->width, addr->is_signed);
        return;
    }
    if (addr->disp == 0) {
        if (addr->width == 8 && (addr->scale == 1 || addr->scale == 8)) {
            a64_ldr64_reg(a, dst, addr->base, addr->index, addr->scale == 8);
            return;
        }
        if (addr->width == 1 && !addr->is_signed && addr->scale == 1) {
            a64_ldrb_reg(a, dst, addr->base, addr->index);
            return;
        }
    }
    emit_effective_addr(a, A64_SCRATCH0, addr);
    a64_load(a, dst, A64_SCRATCH0, 0, addr->width, addr->is_signed);
}

static void
lower_mem_load(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    _PyJitRef base_ref = _PyJitIR_Operands(c->ir, ins)[0];
    int width = _PyJitOp_MemWidth(ins->op);
    a64_address addr = raw_mem_address(c, base_ref, ins->imm, width);
    if (ins->rep == _PyJIT_REP_F64) {
        assert(width == 8);
        int x = def_reg(c, k);
        if (addr.index == NO_INDEX) {
            a64_ldr_d(&c->a, x, addr.base, addr.disp);
        }
        else {
            emit_effective_addr(&c->a, A64_SCRATCH0, &addr);
            a64_ldr_d(&c->a, x, A64_SCRATCH0, 0);
        }
        def_done(c, k, x);
        return;
    }
    int dst = def_reg(c, k);
    load_from_addr(&c->a, dst, &addr);
    def_done(c, k, dst);
}

static void
lower_mem_store(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    (void)k;
    const _PyJitRef *args = _PyJitIR_Operands(c->ir, ins);
    _PyJitRef base_ref = args[0];
    _PyJitRef value = args[1];
    int width = _PyJitOp_MemWidth(ins->op);
    if (c->ir->ins[value].rep == _PyJIT_REP_F64) {
        assert(width == 8);
        /* Materialize FP constant before address because a64_load_f64_const()
         * clobbers A64_SCRATCH0. */
        int x = use_xmm(c, value, A64_FPR_SCRATCH0);
        a64_address addr = raw_mem_address(c, base_ref, ins->imm, width);
        if (addr.index == NO_INDEX) {
            a64_str_d(&c->a, x, addr.base, addr.disp);
        }
        else {
            emit_effective_addr(&c->a, A64_SCRATCH0, &addr);
            a64_str_d(&c->a, x, A64_SCRATCH0, 0);
        }
        return;
    }
    a64_address addr = raw_mem_address(c, base_ref, ins->imm, width);
    if (addr.index != NO_INDEX || !a64_offset_fits_mem(addr.disp, width)) {
        emit_effective_addr(&c->a, A64_SCRATCH0, &addr);
        addr.base = A64_SCRATCH0;
        addr.index = NO_INDEX;
        addr.scale = 1;
        addr.disp = 0;
    }
    int rv = a64_is_const_zero(c, value)
        ? A64_ZR : use_gpr(c, value, A64_SCRATCH1);
    a64_store(&c->a, rv, addr.base, addr.disp, width);
}

static void
lower_load_field(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    if (_PyJitCodegen_IsFoldedInlineMember(c, k, &A64_ADDR_CAPS)) {
        return;
    }
    _PyTraceAccess access = _PyJitIR_Access(c->ir, k);
    int member;
    a64_address addr = field_address(c, &access, &member);
    if (ins->rep == _PyJIT_REP_F64) {
        int x = def_reg(c, k);
        if (addr.index == NO_INDEX) {
            a64_ldr_d(&c->a, x, addr.base, addr.disp);
        }
        else {
            emit_effective_addr(&c->a, A64_SCRATCH0, &addr);
            a64_ldr_d(&c->a, x, A64_SCRATCH0, 0);
        }
        def_done(c, k, x);
        return;
    }
    int dst = def_reg(c, k);
    if (member && _PyJit_Fields[access.field].shape == _PyJIT_SHAPE_INLINE) {
        emit_effective_addr(&c->a, dst, &addr);
    }
    else {
        load_from_addr(&c->a, dst, &addr);
    }
    def_done(c, k, dst);
}

static void
lower_store_field(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    _PyTraceAccess access = _PyJitIR_Access(c->ir, k);
    _PyJitRef value = _PyJitIR_StoredValue(c->ir, k);
#ifdef _Py_NO_GC_HEAD
    if (access.field == _PyJIT_FIELD_List_items && access.index != _PyJIT_NO_REF) {
        emit_list_maintain_tracking(c, access.obj, value);
    }
#endif
    /* Materialize FP value before field_address() because
     * a64_load_f64_const() clobbers A64_SCRATCH0 (which field_address may hold). */
    int fx = -1;
    if (c->ir->ins[value].rep == _PyJIT_REP_F64) {
        fx = use_xmm(c, value, A64_FPR_SCRATCH0);
    }
    int member;
    a64_address addr = field_address(c, &access, &member);
    if (member && _PyJit_Fields[access.field].shape == _PyJIT_SHAPE_INLINE) {
        _PyTRACE_FAIL(c, "%%%u: a store to an inline field's address", k);
    }
    if (fx >= 0) {
        if (addr.index == NO_INDEX) {
            a64_str_d(&c->a, fx, addr.base, addr.disp);
        }
        else {
            emit_effective_addr(&c->a, A64_SCRATCH0, &addr);
            a64_str_d(&c->a, fx, A64_SCRATCH0, 0);
        }
        return;
    }
    int untag = _PyJit_Fields[access.field].owned &&
                _PyJit_Fields[access.field].rep == _PyJIT_REP_PTR &&
                c->ir->ins[value].rep == _PyJIT_REP_WORD;
    if (!untag && !_PyJitCodegen_HasResult(ins) &&
        addr.index != NO_INDEX && addr.disp == 0 && addr.width == 8 &&
        (addr.scale == 1 || addr.scale == 8) &&
        (a64_is_const_zero(c, value) || c->cur[value].where == _PyJIT_LOC_GPR))
    {
        int rv = a64_is_const_zero(c, value) ? A64_ZR : c->cur[value].reg;
        a64_str64_reg(&c->a, rv, addr.base, addr.index, addr.scale == 8);
        return;
    }
    /* Materialize effective address into A64_SCRATCH0 whenever indexed,
     * large-offset, or aliasing the old-value result register. */
    int need_ea = (addr.index != NO_INDEX);
    if (!need_ea && _PyJitCodegen_HasResult(ins)) {
        int old = def_reg(c, k);
        if (old == addr.base && old != A64_SCRATCH0) {
            need_ea = 1;
        }
    }
    if (!need_ea && !a64_offset_fits_mem(addr.disp, addr.width)) {
        need_ea = 1;
    }
    if (need_ea) {
        emit_effective_addr(&c->a, A64_SCRATCH0, &addr);
        addr.base = A64_SCRATCH0;
        addr.index = NO_INDEX;
        addr.scale = 1;
        addr.disp = 0;
    }
    if (_PyJitCodegen_HasResult(ins)) {
        int old = def_reg(c, k);
        if (old == A64_SCRATCH0) {
            old = A64_SCRATCH1;
        }
        a64_load(&c->a, old, addr.base, addr.disp, 8, 0);
        def_done(c, k, old);
        /* When spilling a displaced result in A64_SCRATCH1 at an out-of-range
         * spill offset (>= 32768), a64_store() uses A64_SCRATCH0 as its address
         * temporary and clobbers a live field address in A64_SCRATCH0. Rebuild
         * the effective address before storing the new value. */
        if (addr.base == A64_SCRATCH0 && old == A64_SCRATCH1 &&
            c->loc[k].where == _PyJIT_LOC_SPILL &&
            !a64_offset_fits_mem(_PyJitCodegen_SpillDisp(c, c->loc[k].spill), 8))
        {
            addr = field_address(c, &access, &member);
            if (addr.index != NO_INDEX || !a64_offset_fits_mem(addr.disp, addr.width)) {
                emit_effective_addr(&c->a, A64_SCRATCH0, &addr);
                addr.base = A64_SCRATCH0;
                addr.index = NO_INDEX;
                addr.scale = 1;
                addr.disp = 0;
            }
        }
    }
    int rv;
    if (a64_is_const_zero(c, value)) {
        rv = A64_ZR;
    }
    else {
        rv = use_gpr(c, value, A64_SCRATCH1);
        if (untag) {
            a64_and_imm(&c->a, A64_SCRATCH1, rv, ~(uint64_t)Py_TAG_REFCNT);
            rv = A64_SCRATCH1;
        }
    }
    a64_store(&c->a, rv, addr.base, addr.disp, addr.width);
}

#define REFCNT_OFFSET ((int32_t)offsetof(PyObject, ob_refcnt))
#define REFCNT_WIDTH  ((int)sizeof(((PyObject *)0)->ob_refcnt))

static int
uncounted(_PyJitCodegen *c, _PyJitRef v)
{
    return _PyJitCodegen_Uncounted(c, v);
}

#ifdef Py_REF_DEBUG
static const _PyTraceCSig REF_DUP_SIG = {
    1, 1, {_PyTRACE_CS_INT(8, 0)}, {_PyTRACE_CS_INT(8, 0)},
};
static const _PyTraceCSig REF_CLOSE_SIG = {
    1, 1, {_PyTRACE_CS_INT(4, 1)}, {_PyTRACE_CS_INT(8, 0)},
};
static const _PyTraceCSig TRACE_REF_CLOSE_SIG = {
    2, 0, {{0}}, {_PyTRACE_CS_PTR, _PyTRACE_CS_INT(8, 0)},
};

static void
lower_ref_inc(_PyJitCodegen *c, int dst, _PyJitRef v)
{
    (void)v;
    _PyTraceCallArg arg = value_arg(gpr_loc(dst));
    _PyTraceCallLayout layout;
    if (_PyJitCodegen_Call(c, (const void *)_PyTrace_RefDup, &REF_DUP_SIG,
                           &arg, NULL, &layout) < 0)
    {
        return;
    }
    _PyJitTarget_Move(c, gpr_loc(dst), layout.result[0].at, _PyJIT_GPR);
}

static void
lower_ref_dec(_PyJitCodegen *c, _PyJitRef v, int exit, JitCloseMode close_mode)
{
    _PyTraceCallLayout layout;
    if (exit < 0) {
        int pt = _PyJitCodegen_PinnedThread(c);
        _PyTraceCallArg args[2] = {
            pt >= 0
                ? value_arg(gpr_loc(pt))
                : (_PyTraceCallArg){_PyTRACE_SRC_STACK, {0},
                                    _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE)},
            value_arg(c->loc[v]),
        };
        const void *helper = !_PyJitClose_ModeDrains(close_mode)
            ? (const void *)_PyJit_RefCloseNoDrain
            : (const void *)_PyJit_RefCloseAndDrain;
        (void)_PyJitCodegen_Call(c, helper, &TRACE_REF_CLOSE_SIG, args, NULL,
                                 &layout);
        return;
    }
    (void)close_mode;
    _PyTraceCallArg arg = value_arg(c->loc[v]);
    if (_PyJitCodegen_Call(c, (const void *)_PyTrace_RefClose, &REF_CLOSE_SIG,
                           &arg, NULL, &layout) < 0)
    {
        return;
    }
    a64_cmp_imm32(&c->a, layout.result[0].at.reg, 0);
    a64_b_cond(&c->a, A64_CC_NE, jit_label_from_raw(c->exits[exit].label));
}
#else
static int
skip_uncounted_short(_PyJitCodegen *c, _PyJitCountTest t, int r, uint32_t sk[2])
{
    int nsk = 0;
    switch (t) {
        case _PyJIT_COUNT_NONE:
        case _PyJIT_COUNT_BARE:
            return 0;
        case _PyJIT_COUNT_TAG: {
            static_assert(Py_TAG_REFCNT == 1,
                          "skip_uncounted_short assumes Py_TAG_REFCNT is bit 0");
            sk[0] = a64_tbnz_fwd(&c->a, r, 0);
            return 1;
        }
        case _PyJIT_COUNT_PRESENT:
        case _PyJIT_COUNT_ANY:
            if (t == _PyJIT_COUNT_ANY) {
                sk[nsk++] = a64_cbz_fwd(&c->a, r);
            }
            a64_tst_imm(&c->a, r, (uint64_t)Py_OWNED_MASK);
            sk[nsk++] = a64_b_cond_fwd(&c->a, A64_CC_NE);
            return nsk;
    }
    Py_UNREACHABLE();
}

static void
patch_skips(_PyJitCodegen *c, const uint32_t sk[2], int nsk)
{
    for (int i = 0; i < nsk; i++) {
        a64_patch_fwd(&c->a, sk[i]);
    }
}

static void
lower_ref_inc(_PyJitCodegen *c, int dst, _PyJitRef v)
{
    uint32_t sk[2];
    int nsk = skip_uncounted_short(c, _PyJitCodegen_CountTestOf(c, v), dst, sk);
    a64_load(&c->a, A64_SCRATCH1, dst, REFCNT_OFFSET, REFCNT_WIDTH, 0);
    a64_add_imm32(&c->a, A64_SCRATCH1, A64_SCRATCH1, 1);
    a64_store(&c->a, A64_SCRATCH1, dst, REFCNT_OFFSET, REFCNT_WIDTH);
    patch_skips(c, sk, nsk);
}

#if !defined(Py_GIL_DISABLED) && !defined(Py_REF_DEBUG) && \
    !defined(Py_TRACE_REFS) && !defined(Py_DEBUG) && \
    SIZEOF_VOID_P > 4 && _Py_STACK_GROWS_DOWN

/* Process-global leaf A64_PIN_TSTATE->freelists push stubs and shared
 * Trace-JIT direct tp_dealloc + typed freelist close trampolines.
 *
 * Leaf stub ABI (typed_close_fl_fn[1..2]):
 *   A64_SCRATCH0 = PyObject *op (ob_refcnt == 0), A64_PIN_TSTATE = tstate.
 *   Clobbers only scratch + NZCV. Returns A64_SCRATCH0 == 0 on hit, op on miss.
 *
 * Trace dealloc trampoline ABI (trace_dealloc_fn[0..2]):
 *   A64_SCRATCH0 = PyObject *op (ob_refcnt == 0), A64_SCRATCH1 = tstate.
 *   Entered via BL from 16B-aligned trace body. Preserves all allocatable
 *   GPRs/FPRs and FP/LR. Returns A64_SCRATCH1 == 0 if no finalizers pending. */
void
_PyJitTarget_EmitCloseStubs(_PyJitAsm *a, _PyJitCloseStubOffsets *out)
{
    uint32_t save_bytes = _PyJitCodegen_CallerSavedBytes();
    /* Frame holds caller-saved regs + (FP, LR); (A64_PIN_TSTATE, LR)
     * is pushed separately via stp pre-index before generic_pinned_lbl. */
    uint32_t cold_frame = (uint32_t)_Py_SIZE_ROUND_UP(save_bytes + 16u, 16u);
    int32_t fp_off = (int32_t)(cold_frame - 16u);
    JitLabel generic_lbl = _PyJitAsm_NewLabel(a);
    JitLabel generic_pinned_lbl = _PyJitAsm_NewLabel(a);

    uint32_t off_trace_generic = a->len;
    _PyJitAsm_BindLabel(a, generic_lbl);
    a64_cfi(a, _PyJIT_CFI_REMEMBER, 0, 0);
    a64_stp64_pre(a, A64_PIN_TSTATE, A64_LR, A64_SP, -16);
    a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, 16);
    a64_cfi(a, _PyJIT_CFI_SAVED, A64_PIN_TSTATE, 2);
    a64_cfi(a, _PyJIT_CFI_SAVED, A64_LR, 1);
    a64_mov_rr(a, A64_PIN_TSTATE, A64_SCRATCH1);
    _PyJitAsm_BindLabel(a, generic_pinned_lbl);
    a64_sub_imm(a, A64_SP, A64_SP, (int64_t)cold_frame);
    a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, 16u + cold_frame);
    a64_stp64(a, A64_FP, A64_LR, A64_SP, fp_off);
    _PyJitA64_SaveCallerSavedAt(a, 0, 0);
    a64_mov_rr(a, A64_X3, A64_SCRATCH0);
    _PyJitA64_EmitDirectDealloc(a, A64_X3, A64_PIN_TSTATE,
                                (const void *)_PyTrace_Dealloc, 0,
                                _PyJIT_A64_DEALLOC_REPORT_PENDING,
                                A64_SCRATCH1);
    _PyJitA64_SaveCallerSavedAt(a, 0, 1);
    a64_ldp64(a, A64_FP, A64_LR, A64_SP, fp_off);
    a64_add_imm(a, A64_SP, A64_SP, (int64_t)cold_frame);
    a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, 16);
    a64_ldp64_post(a, A64_PIN_TSTATE, A64_LR, A64_SP, 16);
    a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, 0);
    a64_ret(a);
    a64_cfi(a, _PyJIT_CFI_RESTORE, 0, 0);

    out->off_trace_generic = off_trace_generic;
    out->off_trace_tuple = off_trace_generic;
    out->off_trace_unicode = off_trace_generic;
    out->off_leaf_tuple = 0;
    out->off_leaf_unicode = 0;
    out->have_fl = 0;
#if !defined(Py_STATS) && defined(_Py_NO_GC_HEAD) && defined(_Py_COMPACT_ASCII_OBJECT)
    out->have_fl = 1;
    out->off_trace_tuple = a->len;
    a64_cfi(a, _PyJIT_CFI_REMEMBER, 0, 0);
    a64_stp64_pre(a, A64_PIN_TSTATE, A64_LR, A64_SP, -16);
    a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, 16);
    a64_cfi(a, _PyJIT_CFI_SAVED, A64_PIN_TSTATE, 2);
    a64_cfi(a, _PyJIT_CFI_SAVED, A64_LR, 1);
    a64_mov_rr(a, A64_PIN_TSTATE, A64_SCRATCH1);
    _PyJitA64_EmitTupleFreelistClose(a, A64_PIN_TSTATE, generic_pinned_lbl);
    a64_ldp64_post(a, A64_PIN_TSTATE, A64_LR, A64_SP, 16);
    a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, 0);
    a64_mov_imm(a, A64_SCRATCH1, 0);
    a64_ret(a);
    a64_cfi(a, _PyJIT_CFI_RESTORE, 0, 0);

    out->off_trace_unicode = a->len;
    {
        JitLabel u_miss = _PyJitAsm_NewLabel(a);
        a64_cfi(a, _PyJIT_CFI_REMEMBER, 0, 0);
        a64_stp64_pre(a, A64_PIN_TSTATE, A64_LR, A64_SP, -16);
        a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, 16);
        a64_cfi(a, _PyJIT_CFI_SAVED, A64_PIN_TSTATE, 2);
        a64_cfi(a, _PyJIT_CFI_SAVED, A64_LR, 1);
        a64_mov_rr(a, A64_PIN_TSTATE, A64_SCRATCH1);
        a64_stp64_pre(a, A64_X0, A64_X1, A64_SP, -16);
        a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, 32);
        _PyJitA64_EmitUnicodeFreelistClose(a, A64_SCRATCH0, A64_PIN_TSTATE, u_miss);
        a64_ldp64_post(a, A64_X0, A64_X1, A64_SP, 16);
        a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, 16);
        a64_ldp64_post(a, A64_PIN_TSTATE, A64_LR, A64_SP, 16);
        a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, 0);
        a64_mov_imm(a, A64_SCRATCH1, 0);
        a64_ret(a);
        _PyJitAsm_BindLabel(a, u_miss);
        a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, 32);
        a64_ldp64_post(a, A64_X0, A64_X1, A64_SP, 16);
        a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, 16);
        a64_b(a, generic_pinned_lbl);
        a64_cfi(a, _PyJIT_CFI_RESTORE, 0, 0);
    }

    out->off_leaf_tuple = a->len;
    _PyJitA64_EmitTupleFreelistCloseStub(a);

    out->off_leaf_unicode = a->len;
    _PyJitA64_EmitUnicodeFreelistCloseStub(a);
#endif
}
#endif

static void
lower_ref_dec(_PyJitCodegen *c, _PyJitRef v, int exit, JitCloseMode close_mode,
              uint8_t typed)
{
    int r = use_gpr(c, v, A64_SCRATCH0);
    JitLabel done = _PyJitAsm_NewLabel(&c->a);
    JitLabel cold = _PyJitAsm_NewLabel(&c->a);
    uint32_t sk[2];
    int nsk = skip_uncounted_short(c, _PyJitCodegen_CountTestOf(c, v), r, sk);
    const void *fast_fn = (exit < 0 && typed == _PyJIT_CLOSE_TYPE_TUPLE &&
                           _PyJitCodegen_PinnedThread(c) == A64_PIN_TSTATE)
        ? _PyJitTarget_GetTypedCloseStub(typed) : NULL;
    a64_load(&c->a, A64_SCRATCH1, r, REFCNT_OFFSET, REFCNT_WIDTH, 0);
    a64_sub_imm32(&c->a, A64_SCRATCH1, A64_SCRATCH1, 1);
    a64_store(&c->a, A64_SCRATCH1, r, REFCNT_OFFSET, REFCNT_WIDTH);
    if (fast_fn != NULL && a64_in_branch26_range(fast_fn)) {
        uint32_t skip_zero = a64_cbnz32_fwd(&c->a, A64_SCRATCH1);
        if (r != A64_SCRATCH0) {
            a64_mov_rr(&c->a, A64_SCRATCH0, r);
        }
        a64_call_abs(&c->a, fast_fn);
        a64_cbnz_label(&c->a, A64_SCRATCH0, cold);
        a64_patch_fwd(&c->a, skip_zero);
    }
    else {
        a64_cbz32_label(&c->a, A64_SCRATCH1, cold);
    }
    patch_skips(c, sk, nsk);
    _PyJitAsm_BindLabel(&c->a, done);
    _PyJitColdClose entry = {
        .label = cold.id,
        .back = done.id,
        .reg = (uint8_t)r,
        .kind = _PyJIT_COLD_CLOSE,
        .exit = exit,
        .close_mode = close_mode,
        .typed_hint = typed,
        .ip_word = -1,
        .fn = NULL,
    };
    (void)_PyJitCodegen_PushColdEntry(c, &entry);
}
#endif

#ifdef _Py_NO_GC_HEAD
static void
emit_list_maintain_tracking(_PyJitCodegen *c, _PyJitRef list_ref,
                            _PyJitRef item_ref)
{
    static_assert(_Py_OBJ_HAVE_GC < 0x100,
                  "emit_list_maintain_tracking expects _Py_OBJ_HAVE_GC in low byte of ob_flags");
#ifndef Py_REF_DEBUG
    _PyJitCountTest ct = _PyJitCodegen_CountTestOf(c, item_ref);
    if (ct == _PyJIT_COUNT_NONE) {
        return;
    }
#endif
    if (is_const(c, item_ref)) {
        PyValueBorrow v = {(uintptr_t)_PyJitV_core_Const_of(c->ir, item_ref).value};
        if (!_PyList_ValueMayBeTracked(v)) {
            return;
        }
    }
    int rl = use_gpr(c, list_ref, A64_SCRATCH0);
    JitLabel done = _PyJitAsm_NewLabel(&c->a);
    JitLabel cold = _PyJitAsm_NewLabel(&c->a);
    int tmp_flags = (rl == A64_SCRATCH1) ? A64_SCRATCH0 : A64_SCRATCH1;
    a64_load(&c->a, tmp_flags, rl, (int32_t)offsetof(PyObject, ob_gc_bits), 1, 0);
    a64_tst_imm(&c->a, tmp_flags, (uint64_t)_PyGC_BITS_TRACKED);
    uint32_t sk_tracked = a64_b_cond_fwd(&c->a, A64_CC_NE);

    int rv = use_gpr(c, item_ref, A64_SCRATCH1);
    uint32_t sk[2];
    int nsk = 0;
#ifndef Py_REF_DEBUG
    nsk = skip_uncounted_short(c, ct, rv, sk);
#else
    sk[nsk++] = a64_cbz_fwd(&c->a, rv);
    a64_tst_imm(&c->a, rv, (uint64_t)Py_OWNED_MASK);
    sk[nsk++] = a64_b_cond_fwd(&c->a, A64_CC_NE);
#endif
    a64_load(&c->a, A64_SCRATCH1, rv, (int32_t)offsetof(PyObject, ob_flags), 1, 0);
    a64_tst_imm(&c->a, A64_SCRATCH1, (uint64_t)_Py_OBJ_HAVE_GC);
    a64_b_cond(&c->a, A64_CC_NE, cold);

    a64_patch_fwd(&c->a, sk_tracked);
    for (int i = 0; i < nsk; i++) {
        a64_patch_fwd(&c->a, sk[i]);
    }
    _PyJitAsm_BindLabel(&c->a, done);
    _PyJitCodegen_PushColdCall1(c, cold.id, done.id, rl,
                                (const void *)_PyList_TrackFromJit, -1);
}
#endif

#if !defined(Py_REF_DEBUG) && !defined(Py_TRACE_REFS)
static inline int
a64_is_const_uncounted(const _PyJitCodegen *c, _PyJitRef v)
{
    int cst = is_const(c, v);
    uint64_t bits = cst ? (uint64_t)_PyJitV_core_Const_of(c->ir, v).value : 0;
    return cst && (bits == 0 || (bits & (uint64_t)Py_OWNED_MASK) != 0);
}
#endif

static void
lower_dup(_PyJitCodegen *c, _PyJitRef k, _PyJitRef v)
{
    int dst = def_reg(c, k);
    load_into(c, dst, v);
#if !defined(Py_REF_DEBUG) && !defined(Py_TRACE_REFS)
    if (!uncounted(c, v) && !a64_is_const_uncounted(c, v)) {
        lower_ref_inc(c, dst, v);
    }
#else
    if (!uncounted(c, v)) {
        lower_ref_inc(c, dst, v);
    }
#endif
    def_done(c, k, dst);
}

static void
lower_close(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins, _PyJitRef v)
{
#if !defined(Py_REF_DEBUG) && !defined(Py_TRACE_REFS)
    if (ins->snap == _PyJIT_NO_SNAP && a64_is_const_uncounted(c, v)) {
        return;
    }
#endif
    JitClosePlan plan = _PyJitCodegen_PlanClose(c, k, ins, v);
    if (plan.skip) {
        return;
    }
#if defined(Py_REF_DEBUG) || defined(Py_TRACE_REFS)
    lower_ref_dec(c, v, plan.exit_index, plan.mode);
#else
    lower_ref_dec(c, v, plan.exit_index, plan.mode, plan.type_hint);
#endif
}

void
_PyJitTarget_ColdClose(_PyJitCodegen *c, const _PyJitColdClose *cc)
{
    assert(_PyJitCodegen_CallerSavedBytes() <= sizeof(_PyTraceExitState));
    if (cc->kind == _PyJIT_COLD_CALL1) {
        assert(cc->fn != NULL);
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(cc->label));
        _PyJitA64_SaveCallerSavedAt(&c->a, (int32_t)c->state_off, 0);
        _PyTraceCallArg arg = value_arg(gpr_loc(cc->reg));
        _PyTraceCallLayout layout;
        if (_PyJitCodegen_Call(c, cc->fn, &DEALLOC_SIG, &arg, NULL, &layout) < 0) {
            return;
        }
        _PyJitTarget_Move(c, gpr_loc(A64_SCRATCH1), layout.result[0].at,
                            _PyJIT_GPR);
        _PyJitA64_SaveCallerSavedAt(&c->a, (int32_t)c->state_off, 1);
        if (cc->exit >= 0) {
            a64_cbnz32_label(&c->a, A64_SCRATCH1, jit_label_from_raw(cc->exit));
        }
        a64_b(&c->a, jit_label_from_raw(cc->back));
        return;
    }
    assert(cc->exit >= 0);
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(cc->label));
#if !defined(Py_GIL_DISABLED) && !defined(Py_REF_DEBUG) && \
    !defined(Py_TRACE_REFS) && !defined(Py_DEBUG) && \
    SIZEOF_VOID_P > 4 && _Py_STACK_GROWS_DOWN
    if (!c->kernel) {
        const void *tramp = _PyJitTarget_GetDeallocTrampoline(cc->typed_hint);
        if (tramp != NULL) {
            if (cc->reg != A64_SCRATCH0) {
                a64_mov_rr(&c->a, A64_SCRATCH0, cc->reg);
            }
            int pt = _PyJitCodegen_PinnedThread(c);
            if (pt >= 0) {
                a64_mov_rr(&c->a, A64_SCRATCH1, pt);
            }
            else {
                a64_load(&c->a, A64_SCRATCH1, A64_SP,
                         _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8, 0);
            }
            a64_call_abs(&c->a, tramp);
            a64_cbnz_label(&c->a, A64_SCRATCH1,
                           jit_label_from_raw(c->exits[cc->exit].label));
            a64_b(&c->a, jit_label_from_raw(cc->back));
            return;
        }
    }
#endif
    _PyJitA64_SaveCallerSavedAt(&c->a, (int32_t)c->state_off, 0);
    _PyTraceCallArg arg = value_arg(gpr_loc(cc->reg));
    _PyTraceCallLayout layout;
    if (_PyJitCodegen_Call(c, (const void *)_PyTrace_Dealloc, &DEALLOC_SIG,
                           &arg, NULL, &layout) < 0)
    {
        return;
    }
    _PyJitTarget_Move(c, gpr_loc(A64_SCRATCH1), layout.result[0].at,
                        _PyJIT_GPR);
    _PyJitA64_SaveCallerSavedAt(&c->a, (int32_t)c->state_off, 1);
    a64_cbnz32_label(&c->a, A64_SCRATCH1,
                     jit_label_from_raw(c->exits[cc->exit].label));
    a64_b(&c->a, jit_label_from_raw(cc->back));
}

/* ---- Flush, slots and value encoding ---- */

static void
load_snap_frame(_PyJitCodegen *c, const _PyJitSnap *s, uint32_t i)
{
    if (i == 0) {
        int pf = _PyJitCodegen_PinnedFrame(c);
        if (pf >= 0) {
            a64_mov_rr(&c->a, A64_SCRATCH1, pf);
        }
        else {
            a64_load(&c->a, A64_SCRATCH1, A64_SP,
                     _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_FRAME), 8, 0);
        }
        return;
    }
    _PyJitRef f = c->ir->frames[s->frames + i].frame;
    if (f == _PyJIT_NO_REF) {
        _PyTRACE_FAIL(c, "a flush into virtual frame %u", (unsigned)i);
    }
    int r = use_gpr(c, f, A64_SCRATCH1);
    if (r != A64_SCRATCH1) {
        a64_mov_rr(&c->a, A64_SCRATCH1, r);
    }
}

static void
lower_flush(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitIR *ir = c->ir;
    const _PyJitSnap *s = &ir->snaps[ins->snap];
    int window = _PyJitV_trace_Flush_of(ir, k).window;
    int pf = _PyJitCodegen_PinnedFrame(c);
    const int32_t slots_off = (int32_t)offsetof(_PyInterpreterFrame, slots);
    for (uint32_t i = 0; i < s->nframes; i++) {
        int based = 0;
        int base_reg = (i == 0 && pf >= 0) ? pf : A64_SCRATCH1;
        int zero_start = -1;
        int zero_end = -1;
        for (uint32_t h = 0; h < s->nhomes; h++) {
            const _PyJitHome *home = &ir->homes[s->homes + h];
            if (home->frame != i || !_PyJitIR_FlushStores(ir, window, s, home)) {
                continue;
            }
            if (home->restore != _PyJIT_RESTORE_STORE &&
                !(home->restore == _PyJIT_RESTORE_DUP &&
                  uncounted(c, home->value)))
            {
                _PyTRACE_FAIL(c, "%%%u: a flush of slot %u, which holds no owned word",
                              k, (unsigned)home->slot);
            }
            if (!based) {
                if (base_reg == A64_SCRATCH1) {
                    load_snap_frame(c, s, i);
                }
                based = 1;
            }
            if (a64_is_const_zero(c, home->value)) {
                int slot = (int)home->slot;
                if (zero_start < 0) {
                    zero_start = slot;
                    zero_end = slot + 1;
                }
                else if (slot == zero_end) {
                    zero_end = slot + 1;
                }
                else {
                    a64_emit_zero_slot_range(&c->a, base_reg, slots_off,
                                             zero_start, zero_end);
                    zero_start = slot;
                    zero_end = slot + 1;
                }
                continue;
            }
            if (zero_start >= 0) {
                a64_emit_zero_slot_range(&c->a, base_reg, slots_off,
                                         zero_start, zero_end);
                zero_start = -1;
                zero_end = -1;
            }
            int32_t off = slots_off + (int32_t)(sizeof(PyValue) * home->slot);
            if (base_reg == A64_SCRATCH1 && !a64_offset_fits_mem(off, 8)) {
                /* Pre-adjust scratch base before loading home->value into
                 * A64_SCRATCH0 so a64_store() never collides on scratch regs. */
                a64_add_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, (int64_t)off);
                int r = use_gpr(c, home->value, A64_SCRATCH0);
                a64_store(&c->a, r, A64_SCRATCH1, 0, 8);
                based = 0;
            }
            else {
                int r = use_gpr(c, home->value, A64_SCRATCH0);
                a64_store(&c->a, r, base_reg, off, 8);
            }
        }
        if (zero_start >= 0) {
            a64_emit_zero_slot_range(&c->a, base_reg, slots_off,
                                     zero_start, zero_end);
        }
    }
    if (window != _PyTRACE_FLUSH_ALL) {
        return;
    }
    int top_reg = (s->nframes == 1 && pf >= 0) ? pf : A64_SCRATCH1;
    if (top_reg == A64_SCRATCH1) {
        load_snap_frame(c, s, s->nframes - 1);
    }
    a64_load(&c->a, A64_SCRATCH0, top_reg,
             (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    a64_add_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0,
                (int64_t)(sizeof(_PyInstr) * s->word));
    a64_store(&c->a, A64_SCRATCH0, top_reg,
              (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
}

static void
lower_slot(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    int64_t size = _PyJitV_core_Slot_in(c->ir, ins).size;
    int32_t at = (int32_t)(c->slots_off + c->slot_next);
    c->slot_next += (uint32_t)_Py_SIZE_ROUND_UP(size, 16);
    assert(c->slot_next <= c->slots_size);
    int nqwords = (int)((size + 7) / 8);
    uint64_t needs_zero = 0;
    if (_PyJitCodegen_SlotZeroMask(c->ir, k, size, &needs_zero)) {
        _PyJitZeroRun runs[32];
        int nruns = _PyJitCodegen_PlanBitmaskRuns(needs_zero, nqwords, runs, 32);
        for (int i = 0; i < nruns; i++) {
            int start = (int)runs[i].start_slot;
            int end = start + (int)runs[i].count;
            a64_emit_zero_slot_range(&c->a, A64_SP, at, start, end);
        }
    }
    else {
        a64_emit_zero_slot_range(&c->a, A64_SP, at, 0, nqwords);
    }
    int dst = def_reg(c, k);
    a64_add_imm(&c->a, dst, A64_SP, (int64_t)at);
    def_done(c, k, dst);
}

static void
lower_tpl_load(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    int64_t slot = _PyJitV_tpl_Load_in(c->ir, ins).slot;
    int32_t disp = (int32_t)(c->spill_base_off + 8 * slot);
    if (ins->rep == _PyJIT_REP_F64) {
        int x = def_reg(c, k);
        a64_ldr_d(&c->a, x, A64_SP, disp);
        def_done(c, k, x);
        return;
    }
    int dst = def_reg(c, k);
    a64_load(&c->a, dst, A64_SP, disp, 8, 0);
    def_done(c, k, dst);
}

static void
lower_tpl_store(_PyJitCodegen *c, const _PyJitIns *ins)
{
    _PyJitV_tpl_Store v = _PyJitV_tpl_Store_in(c->ir, ins);
    int32_t disp = (int32_t)(c->spill_base_off + 8 * v.slot);
    _PyJitCodegen_ClearScratchCache(c);
    if (c->ir->ins[v.value].rep == _PyJIT_REP_F64) {
        int x = use_xmm(c, v.value, A64_FPR_SCRATCH0);
        a64_str_d(&c->a, x, A64_SP, disp);
        return;
    }
    int rv = a64_is_const_zero(c, v.value)
        ? A64_ZR : use_gpr(c, v.value, A64_SCRATCH0);
    a64_store(&c->a, rv, A64_SP, disp, 8);
}

/* Sets flags so A64_CC_CC (unsigned <) holds iff v is an inline float. */
static void
inline_float_cmp(_PyJitCodegen *c, _PyJitRef v)
{
    static_assert(Py_DOUBLE_OFFSET == ((uintptr_t)1 << 49),
                  "inline_float_cmp assumes Py_DOUBLE_OFFSET == 1 << 49");
    static_assert(Py_INT_BASE == ((uintptr_t)0x7FFC << 49),
                  "inline_float_cmp assumes Py_INT_BASE == 0x7FFC << 49");
    int r = use_gpr(c, v, A64_SCRATCH0);
    a64_lsr_imm(&c->a, A64_SCRATCH0, r, 49);
    a64_sub_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, 1);
    a64_cmp_imm(&c->a, A64_SCRATCH0, (int64_t)((Py_INT_BASE >> 49) - 1));
}

static void
lower_val_as_double(_PyJitCodegen *c, _PyJitRef k)
{
    _PyJitRef v = _PyJitV_val_AsDouble_of(c->ir, k).v;
    int x = def_reg(c, k);
    if (is_const(c, v)) {
        uint64_t bits = (uint64_t)_PyJitV_core_Const_of(c->ir, v).value;
        if (bits >= (uint64_t)Py_INT_BASE) {
            int64_t iv = ((int64_t)bits << Py_INT_SHIFT) >> Py_INT_SHIFT;
            a64_mov_imm(&c->a, A64_SCRATCH0, iv);
            a64_scvtf(&c->a, x, A64_SCRATCH0);
        }
        else {
            uint64_t dbits = bits - (uint64_t)Py_DOUBLE_OFFSET;
            a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)dbits);
            a64_fmov_x_to_d(&c->a, x, A64_SCRATCH0);
        }
        def_done(c, k, x);
        return;
    }
    if (_PyJitCodegen_FactHas(c, v, _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT))) {
        int rv = use_gpr(c, v, A64_SCRATCH0);
        a64_sub_imm(&c->a, A64_SCRATCH0, rv, (int64_t)Py_DOUBLE_OFFSET);
        a64_fmov_x_to_d(&c->a, x, A64_SCRATCH0);
        def_done(c, k, x);
        return;
    }
    if (_PyJitCodegen_FactHas(c, v, _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT))) {
        int rv = use_gpr(c, v, A64_SCRATCH0);
        a64_sbfx(&c->a, A64_SCRATCH0, rv, 0, 64 - Py_INT_SHIFT);
        a64_scvtf(&c->a, x, A64_SCRATCH0);
        def_done(c, k, x);
        return;
    }
    load_into(c, A64_SCRATCH0, v);
    a64_mvn_rr(&c->a, A64_SCRATCH1, A64_SCRATCH0);
    a64_lsr_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, 64 - Py_INT_SHIFT);
    uint32_t is_int = a64_cbz_fwd(&c->a, A64_SCRATCH1);
    a64_sub_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, (int64_t)Py_DOUBLE_OFFSET);
    a64_fmov_x_to_d(&c->a, x, A64_SCRATCH0);
    uint32_t done = a64_b_fwd(&c->a);
    a64_patch_fwd(&c->a, is_int);
    a64_sbfx(&c->a, A64_SCRATCH0, A64_SCRATCH0, 0, 64 - Py_INT_SHIFT);
    a64_scvtf(&c->a, x, A64_SCRATCH0);
    a64_patch_fwd(&c->a, done);
    def_done(c, k, x);
}

static void
lower_val(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitIR *ir = c->ir;
    int dst;
    switch (ins->op) {
        case _PyJIT_OP_val_BothInlineInt: {
            _PyJitV_val_BothInlineInt v = _PyJitV_val_BothInlineInt_of(ir, k);
            int ra = use_gpr(c, v.a, A64_SCRATCH0);
            if (v.a != v.b) {
                int rb = use_gpr(c, v.b, A64_SCRATCH1);
                a64_and_rr(&c->a, A64_SCRATCH0, ra, rb);
            }
            else {
                a64_mov_rr(&c->a, A64_SCRATCH0, ra);
            }
            a64_mvn_rr(&c->a, A64_SCRATCH0, A64_SCRATCH0);
            a64_lsr_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, 64 - Py_INT_SHIFT);
            a64_cmp_imm(&c->a, A64_SCRATCH0, 0);
            test_done(c, k, A64_CC_EQ);
            return;
        }
        case _PyJIT_OP_val_BothInlineFloat: {
            _PyJitV_val_BothInlineFloat v = _PyJitV_val_BothInlineFloat_of(ir, k);
            if (v.a == v.b) {
                inline_float_cmp(c, v.a);
                test_done(c, k, A64_CC_CC);
                return;
            }
            inline_float_cmp(c, v.a);
            uint32_t fail = a64_b_cond_fwd(&c->a, A64_CC_CS);
            inline_float_cmp(c, v.b);
            a64_patch_fwd(&c->a, fail);
            test_done(c, k, A64_CC_CC);
            return;
        }
        case _PyJIT_OP_val_IsObject: {
            _PyJitV_val_IsObject v = _PyJitV_val_IsObject_of(ir, k);
            a64_lsr_imm(&c->a, A64_SCRATCH1, use_gpr(c, v.v, A64_SCRATCH1), 48);
            a64_cmp_imm(&c->a, A64_SCRATCH1, 0);
            test_done(c, k, A64_CC_EQ);
            return;
        }
        case _PyJIT_OP_val_IsUncounted: {
            /* Non-null B has no heap refcount iff (bits & Py_OWNED_MASK) != 0 */
            _PyJitV_val_IsUncounted v = _PyJitV_val_IsUncounted_of(ir, k);
            int r = use_gpr(c, v.v, A64_SCRATCH0);
            a64_tst_imm(&c->a, r, (uint64_t)Py_OWNED_MASK);
            test_done(c, k, A64_CC_NE);
            return;
        }
        case _PyJIT_OP_val_IsTaggedIndex: {
            static_assert(Py_INDEX_BASE == ((uintptr_t)1 << 48),
                          "val.IsTaggedIndex assumes Py_INDEX_BASE == 1 << 48");
            _PyJitV_val_IsTaggedIndex v = _PyJitV_val_IsTaggedIndex_of(ir, k);
            a64_lsr_imm(&c->a, A64_SCRATCH0, use_gpr(c, v.c, A64_SCRATCH0), 48);
            a64_cmp_imm(&c->a, A64_SCRATCH0, 1);
            test_done(c, k, A64_CC_EQ);
            return;
        }
        case _PyJIT_OP_val_IntOutsideInline: {
            _PyJitV_val_IntOutsideInline v = _PyJitV_val_IntOutsideInline_of(ir, k);
            int rv = use_gpr(c, v.v, A64_SCRATCH0);
            a64_sbfx(&c->a, A64_SCRATCH1, rv, 0, 64 - Py_INT_SHIFT);
            a64_cmp_rr(&c->a, rv, A64_SCRATCH1);
            test_done(c, k, A64_CC_NE);
            return;
        }
        case _PyJIT_OP_val_Present: {
            int r = use_gpr(c, _PyJitV_val_Present_of(ir, k).m, A64_SCRATCH1);
            a64_cmp_imm(&c->a, r, 0);
            test_done(c, k, A64_CC_NE);
            return;
        }
        case _PyJIT_OP_val_OwnerPresent: {
            int r = use_gpr(c, _PyJitV_val_OwnerPresent_of(ir, k).m, A64_SCRATCH1);
            a64_cmp_imm(&c->a, r, 0);
            test_done(c, k, A64_CC_NE);
            return;
        }
        case _PyJIT_OP_val_Same: {
            static_assert(Py_PTR_LIMIT == ((uintptr_t)1 << 48),
                          "val.Same assumes Py_PTR_LIMIT == 1 << 48");
            static_assert(Py_TAG_REFCNT == 1,
                          "val.Same assumes Py_TAG_REFCNT is bit 0");
            _PyJitV_val_Same v = _PyJitV_val_Same_of(ir, k);
            switch (_PyJitCodegen_ClassifyValSame(c, k, v.a, v.b,
                                                  (uint64_t)Py_PTR_LIMIT))
            {
                case _PyJIT_SAME_EXACT:
                    compare(c, k, v.a, v.b, _PyJIT_CMP_EQ);
                    return;
                case _PyJIT_SAME_PTR_MASK: {
                    int ra = use_gpr(c, v.a, A64_SCRATCH0);
                    int rb = use_gpr(c, v.b, A64_SCRATCH1);
                    a64_eor_rr(&c->a, A64_SCRATCH1, ra, rb);
                    a64_tst_imm(&c->a, A64_SCRATCH1, ~(uint64_t)Py_TAG_REFCNT);
                    test_done(c, k, A64_CC_EQ);
                    return;
                }
                case _PyJIT_SAME_GENERIC:
                    load_into(c, A64_SCRATCH0, v.a);
                    load_into(c, A64_SCRATCH1, v.b);
                    a64_eor_rr(&c->a, A64_SCRATCH1, A64_SCRATCH1, A64_SCRATCH0);
                    a64_lsr_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, 48);
                    a64_cmp_imm(&c->a, A64_SCRATCH0, 0);
                    a64_cset(&c->a, A64_SCRATCH0, A64_CC_EQ);
                    a64_bic_rr(&c->a, A64_SCRATCH1, A64_SCRATCH1, A64_SCRATCH0);
                    a64_cmp_imm(&c->a, A64_SCRATCH1, 0);
                    test_done(c, k, A64_CC_EQ);
                    return;
            }
            Py_UNREACHABLE();
        }
        case _PyJIT_OP_arith_SameBool: {
            if (try_fuse_bool_cmp(c, k, ins)) {
                return;
            }
            _PyJitV_arith_SameBool v = _PyJitV_arith_SameBool_of(ir, k);
            compare(c, k, v.a, v.b, _PyJIT_CMP_EQ);
            return;
        }
        case _PyJIT_OP_val_AsObject:
            dst = def_reg(c, k);
            a64_and_imm(&c->a, dst,
                        use_gpr(c, _PyJitV_val_AsObject_of(ir, k).v, A64_SCRATCH0),
                        ~(uint64_t)Py_TAG_REFCNT);
            break;
        case _PyJIT_OP_val_IntScaled:
            dst = def_reg(c, k);
            a64_lsl_imm(&c->a, dst,
                        use_gpr(c, _PyJitV_val_IntScaled_of(ir, k).v, A64_SCRATCH0),
                        Py_INT_SHIFT);
            break;
        case _PyJIT_OP_val_ScaleInt:
            dst = def_reg(c, k);
            a64_lsl_imm(&c->a, dst,
                        use_gpr(c, _PyJitV_val_ScaleInt_of(ir, k).v, A64_SCRATCH0),
                        Py_INT_SHIFT);
            break;
        case _PyJIT_OP_val_FromIntScaled:
            dst = def_reg(c, k);
            a64_lsr_imm(&c->a, dst,
                        use_gpr(c, _PyJitV_val_FromIntScaled_of(ir, k).s, A64_SCRATCH0),
                        Py_INT_SHIFT);
            a64_orr_imm(&c->a, dst, dst, (uint64_t)Py_INT_BASE);
            break;
        case _PyJIT_OP_val_FromInlineInt:
            dst = def_reg(c, k);
            a64_ubfx(&c->a, dst,
                     use_gpr(c, _PyJitV_val_FromInlineInt_of(ir, k).v, A64_SCRATCH0),
                     0, 64 - Py_INT_SHIFT);
            a64_orr_imm(&c->a, dst, dst, (uint64_t)Py_INT_BASE);
            break;
        case _PyJIT_OP_val_IntIndex:
            dst = def_reg(c, k);
            a64_sbfx(&c->a, dst,
                     use_gpr(c, _PyJitV_val_IntIndex_of(ir, k).k, A64_SCRATCH0),
                     0, 64 - Py_INT_SHIFT);
            break;
        case _PyJIT_OP_val_ScaledIndex:
            dst = def_reg(c, k);
            a64_asr_imm(&c->a, dst,
                        use_gpr(c, _PyJitV_val_ScaledIndex_of(ir, k).s, A64_SCRATCH0),
                        Py_INT_SHIFT);
            break;
        case _PyJIT_OP_val_UntagIndex:
            dst = def_reg(c, k);
            a64_sbfx(&c->a, dst,
                     use_gpr(c, _PyJitV_val_UntagIndex_of(ir, k).c, A64_SCRATCH0),
                     0, 48);
            break;
        case _PyJIT_OP_val_TagIndex:
            dst = def_reg(c, k);
            a64_ubfx(&c->a, dst,
                     use_gpr(c, _PyJitV_val_TagIndex_of(ir, k).i, A64_SCRATCH0),
                     0, 48);
            a64_orr_imm(&c->a, dst, dst, (uint64_t)Py_INDEX_BASE);
            break;
        case _PyJIT_OP_val_None: {
            dst = def_reg(c, k);
            int creg = _PyJitCodegen_LoopConstReg(c, PyValue_None.bits);
            if (creg >= 0) {
                a64_mov_rr(&c->a, dst, creg);
            }
            else {
                a64_mov_imm(&c->a, dst, (int64_t)PyValue_None.bits);
            }
            break;
        }
        case _PyJIT_OP_val_NullBorrow:
            dst = def_reg(c, k);
            a64_mov_imm(&c->a, dst, 0);
            break;
        case _PyJIT_OP_val_MaybeBorrow:
            dst = def_reg(c, k);
            load_into(c, dst, _PyJitV_val_MaybeBorrow_of(ir, k).v);
            break;
        case _PyJIT_OP_val_AsDouble:
            lower_val_as_double(c, k);
            return;
        case _PyJIT_OP_val_FloatWord: {
            _PyJitV_val_FloatWord v = _PyJitV_val_FloatWord_of(ir, k);
            if (v.ncase != 0) {
                _PyTRACE_FAIL(c, "%%%u: val.FloatWord follows its cold case", k);
            }
            int e = _PyJitCodegen_NewExit(c, ins->snap);
            if (c->a.failed) {
                return;
            }
            _PyJitTarget_StressCheck(c, e);
            int x = use_xmm(c, v.z, A64_FPR_SCRATCH0);
            a64_fcmp(&c->a, x, x);
            a64_b_cond(&c->a, A64_CC_VS, jit_label_from_raw(c->exits[e].label));
            if (c->uses != NULL && c->uses[k] == 0) {
                return;
            }
            dst = def_reg(c, k);
            a64_fmov_d_to_x(&c->a, dst, x);
            a64_add_imm(&c->a, dst, dst, (int64_t)Py_DOUBLE_OFFSET);
            break;
        }
        case _PyJIT_OP_val_DoubleWord: {
            int x = use_xmm(c, _PyJitV_val_DoubleWord_of(ir, k).z, A64_FPR_SCRATCH0);
            dst = def_reg(c, k);
            a64_fmov_d_to_x(&c->a, dst, x);
            a64_add_imm(&c->a, dst, dst, (int64_t)Py_DOUBLE_OFFSET);
            break;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s has no machine lowering", k,
                          _PyJit_Ops[ins->op].name);
    }
    def_done(c, k, dst);
}

/* ---- Arithmetic, numeric and family dispatch ---- */

static void
binary_doubles(_PyJitCodegen *c, _PyJitRef k, _PyJitRef va, _PyJitRef vb,
               A64FpOp op)
{
    int a = use_xmm(c, va, A64_FPR_SCRATCH0);
    int b = use_xmm(c, vb, A64_FPR_SCRATCH1);
    int x = def_reg(c, k);
    a64_fp_rr(&c->a, op, x, a, b);
    def_done(c, k, x);
}

static inline JitLabel
case_exit(_PyJitCodegen *c, _PyJitRef k, int64_t ncase)
{
    return jit_label_from_raw(_PyJitCodegen_CaseExit(c, k, ncase));
}

static void
checked_alu(_PyJitCodegen *c, _PyJitRef k, _PyJitRef a, _PyJitRef b,
            int64_t ncase, int is_sub)
{
    JitLabel exit = case_exit(c, k, ncase);
    if (!jit_label_is_valid(exit)) {
        return;
    }
    int dst = def_reg(c, k);
    int ra = use_gpr(c, a, A64_SCRATCH0);
    int rb = use_gpr(c, b, A64_SCRATCH1);
    if (is_sub) {
        a64_subs_rr(&c->a, dst, ra, rb);
    }
    else {
        a64_adds_rr(&c->a, dst, ra, rb);
    }
    a64_b_cond(&c->a, A64_CC_VS, exit);
    def_done(c, k, dst);
}

static void
lower_floor_div_checked(_PyJitCodegen *c, _PyJitRef k,
                        _PyJitV_arith_FloorDivChecked v)
{
    int shift = 0;
    if (v.ncase == 0 &&
        _PyJitCodegen_MatchScaledPow2(c, v.b, Py_INT_SHIFT, &shift))
    {
        if (_PyTrace_IsStress(c->stress)) {
            if (!jit_label_is_valid(case_exit(c, k, v.ncase))) {
                return;
            }
        }
        int dst = def_reg(c, k);
        int ra = use_gpr(c, v.a, A64_SCRATCH0);
        if (shift > 0) {
            a64_asr_imm(&c->a, dst, ra, shift);
            a64_and_imm(&c->a, dst, dst,
                        ~(((uint64_t)1 << Py_INT_SHIFT) - 1u));
        }
        else if (dst != ra) {
            a64_mov_rr(&c->a, dst, ra);
        }
        def_done(c, k, dst);
        return;
    }
    JitLabel exit = case_exit(c, k, v.ncase);
    if (!jit_label_is_valid(exit)) {
        return;
    }
    load_into(c, A64_SCRATCH0, v.a);
    load_into(c, A64_SCRATCH1, v.b);
    a64_cmp_imm(&c->a, A64_SCRATCH1, 0);
    a64_b_cond(&c->a, A64_CC_EQ, exit);
    a64_asr_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, Py_INT_SHIFT);
    a64_asr_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, Py_INT_SHIFT);

    if (c->cur[k].where == _PyJIT_LOC_GPR) {
        int dst = c->cur[k].reg;
        a64_sdiv_rr(&c->a, dst, A64_SCRATCH0, A64_SCRATCH1);
        a64_msub(&c->a, A64_SCRATCH0, dst, A64_SCRATCH1, A64_SCRATCH0);
        uint32_t ex1 = a64_cbz_fwd(&c->a, A64_SCRATCH0);
        a64_eor_rr(&c->a, A64_SCRATCH0, A64_SCRATCH0, A64_SCRATCH1);
        a64_cmp_imm(&c->a, A64_SCRATCH0, 0);
        uint32_t ex2 = a64_b_cond_fwd(&c->a, A64_CC_GE);
        a64_sub_imm(&c->a, dst, dst, 1);
        a64_patch_fwd(&c->a, ex1);
        a64_patch_fwd(&c->a, ex2);
        a64_sbfx(&c->a, A64_SCRATCH0, dst, 0, 64 - Py_INT_SHIFT);
        a64_cmp_rr(&c->a, A64_SCRATCH0, dst);
        a64_b_cond(&c->a, A64_CC_NE, exit);
        a64_lsl_imm(&c->a, dst, dst, Py_INT_SHIFT);
        def_done(c, k, dst);
        return;
    }

    int32_t disp_k = _PyJitCodegen_SpillDisp(c, c->cur[k].spill);
    assert(!(c->cur[v.a].where == _PyJIT_LOC_SPILL && c->cur[v.a].spill == c->cur[k].spill));
    assert(!(c->cur[v.b].where == _PyJIT_LOC_SPILL && c->cur[v.b].spill == c->cur[k].spill));
    a64_sdiv_rr(&c->a, A64_SCRATCH0, A64_SCRATCH0, A64_SCRATCH1);
    a64_store(&c->a, A64_SCRATCH0, A64_SP, disp_k, 8);
    /* Large spill offsets (disp_k >= 32768) use A64_SCRATCH1 as address temp inside
     * a64_store; reload v.b before multiplying. */
    if (disp_k >= 32768) {
        load_into(c, A64_SCRATCH1, v.b);
        a64_asr_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, Py_INT_SHIFT);
    }
    a64_mul_rr(&c->a, A64_SCRATCH0, A64_SCRATCH0, A64_SCRATCH1);
    load_into(c, A64_SCRATCH1, v.a);
    a64_asr_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, Py_INT_SHIFT);
    a64_sub_rr(&c->a, A64_SCRATCH0, A64_SCRATCH1, A64_SCRATCH0);
    load_into(c, A64_SCRATCH1, v.b);
    a64_asr_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, Py_INT_SHIFT);
    uint32_t ex1 = a64_cbz_fwd(&c->a, A64_SCRATCH0);
    a64_eor_rr(&c->a, A64_SCRATCH0, A64_SCRATCH0, A64_SCRATCH1);
    a64_cmp_imm(&c->a, A64_SCRATCH0, 0);
    uint32_t ex2 = a64_b_cond_fwd(&c->a, A64_CC_GE);
    a64_load(&c->a, A64_SCRATCH0, A64_SP, disp_k, 8, 0);
    a64_sub_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, 1);
    a64_store(&c->a, A64_SCRATCH0, A64_SP, disp_k, 8);
    a64_patch_fwd(&c->a, ex1);
    a64_patch_fwd(&c->a, ex2);
    a64_load(&c->a, A64_SCRATCH0, A64_SP, disp_k, 8, 0);
    a64_sbfx(&c->a, A64_SCRATCH1, A64_SCRATCH0, 0, 64 - Py_INT_SHIFT);
    a64_cmp_rr(&c->a, A64_SCRATCH1, A64_SCRATCH0);
    a64_b_cond(&c->a, A64_CC_NE, exit);
    a64_lsl_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, Py_INT_SHIFT);
    def_done(c, k, A64_SCRATCH0);
}

static void
lower_mod_scaled(_PyJitCodegen *c, _PyJitRef k, _PyJitV_arith_ModScaled v)
{
    int shift = 0;
    if (v.ncase == 0 &&
        _PyJitCodegen_MatchScaledPow2(c, v.b, Py_INT_SHIFT, &shift))
    {
        if (_PyTrace_IsStress(c->stress)) {
            if (!jit_label_is_valid(case_exit(c, k, v.ncase))) {
                return;
            }
        }
        int dst = def_reg(c, k);
        if (shift == 0) {
            a64_mov_imm(&c->a, dst, 0);
        }
        else {
            uint64_t mask = (((uint64_t)1 << shift) - 1u) << Py_INT_SHIFT;
            int ra = use_gpr(c, v.a, A64_SCRATCH0);
            a64_and_imm(&c->a, dst, ra, mask);
        }
        def_done(c, k, dst);
        return;
    }
    JitLabel exit = case_exit(c, k, v.ncase);
    if (!jit_label_is_valid(exit)) {
        return;
    }
    load_into(c, A64_SCRATCH0, v.a);
    load_into(c, A64_SCRATCH1, v.b);
    a64_cmp_imm(&c->a, A64_SCRATCH1, 0);
    a64_b_cond(&c->a, A64_CC_EQ, exit);
    a64_asr_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, Py_INT_SHIFT);
    a64_asr_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, Py_INT_SHIFT);

    if (c->cur[k].where == _PyJIT_LOC_GPR) {
        int dst = c->cur[k].reg;
        a64_sdiv_rr(&c->a, dst, A64_SCRATCH0, A64_SCRATCH1);
        a64_msub(&c->a, A64_SCRATCH0, dst, A64_SCRATCH1, A64_SCRATCH0);
        uint32_t d1 = a64_cbz_fwd(&c->a, A64_SCRATCH0);
        a64_eor_rr(&c->a, dst, A64_SCRATCH0, A64_SCRATCH1);
        a64_cmp_imm(&c->a, dst, 0);
        uint32_t d2 = a64_b_cond_fwd(&c->a, A64_CC_GE);
        a64_add_rr(&c->a, A64_SCRATCH0, A64_SCRATCH0, A64_SCRATCH1);
        a64_patch_fwd(&c->a, d1);
        a64_patch_fwd(&c->a, d2);
        a64_lsl_imm(&c->a, dst, A64_SCRATCH0, Py_INT_SHIFT);
        def_done(c, k, dst);
        return;
    }

    int32_t disp_k = _PyJitCodegen_SpillDisp(c, c->cur[k].spill);
    assert(!(c->cur[v.a].where == _PyJIT_LOC_SPILL && c->cur[v.a].spill == c->cur[k].spill));
    assert(!(c->cur[v.b].where == _PyJIT_LOC_SPILL && c->cur[v.b].spill == c->cur[k].spill));
    a64_sdiv_rr(&c->a, A64_SCRATCH0, A64_SCRATCH0, A64_SCRATCH1);
    a64_mul_rr(&c->a, A64_SCRATCH0, A64_SCRATCH0, A64_SCRATCH1);
    load_into(c, A64_SCRATCH1, v.a);
    a64_asr_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, Py_INT_SHIFT);
    a64_sub_rr(&c->a, A64_SCRATCH0, A64_SCRATCH1, A64_SCRATCH0);
    load_into(c, A64_SCRATCH1, v.b);
    a64_asr_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, Py_INT_SHIFT);
    uint32_t d1 = a64_cbz_fwd(&c->a, A64_SCRATCH0);
    a64_store(&c->a, A64_SCRATCH0, A64_SP, disp_k, 8);
    if (disp_k >= 32768) {
        load_into(c, A64_SCRATCH1, v.b);
        a64_asr_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, Py_INT_SHIFT);
    }
    a64_eor_rr(&c->a, A64_SCRATCH0, A64_SCRATCH0, A64_SCRATCH1);
    a64_cmp_imm(&c->a, A64_SCRATCH0, 0);
    a64_load(&c->a, A64_SCRATCH0, A64_SP, disp_k, 8, 0);
    uint32_t d2 = a64_b_cond_fwd(&c->a, A64_CC_GE);
    a64_add_rr(&c->a, A64_SCRATCH0, A64_SCRATCH0, A64_SCRATCH1);
    a64_patch_fwd(&c->a, d1);
    a64_patch_fwd(&c->a, d2);
    a64_lsl_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, Py_INT_SHIFT);
    def_done(c, k, A64_SCRATCH0);
}

static void
lower_lshift_checked(_PyJitCodegen *c, _PyJitRef k,
                     _PyJitV_arith_LshiftChecked v)
{
    int64_t cnt = 0;
    if (v.ncase == 0 &&
        _PyJitCodegen_MatchScaledShiftCount(c, v.b, Py_INT_SHIFT, &cnt))
    {
        if (cnt == 0) {
            if (_PyTrace_IsStress(c->stress)) {
                if (!jit_label_is_valid(case_exit(c, k, v.ncase))) {
                    return;
                }
            }
            int dst = def_reg(c, k);
            load_into(c, dst, v.a);
            def_done(c, k, dst);
            return;
        }
        JitLabel exit = case_exit(c, k, v.ncase);
        if (!jit_label_is_valid(exit)) {
            return;
        }
        load_into(c, A64_SCRATCH0, v.a);
        if (cnt >= 64 - Py_INT_SHIFT) {
            a64_cbnz_label(&c->a, A64_SCRATCH0, exit);
            int dst = def_reg(c, k);
            a64_mov_imm(&c->a, dst, 0);
            def_done(c, k, dst);
            return;
        }
        a64_lsl_imm(&c->a, A64_SCRATCH1, A64_SCRATCH0, (int)cnt);
        a64_asr_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, (int)cnt);
        a64_cmp_rr(&c->a, A64_SCRATCH1, A64_SCRATCH0);
        a64_b_cond(&c->a, A64_CC_NE, exit);
        int dst = def_reg(c, k);
        a64_lsl_imm(&c->a, dst, A64_SCRATCH0, (int)cnt);
        def_done(c, k, dst);
        return;
    }
    JitLabel exit = case_exit(c, k, v.ncase);
    if (!jit_label_is_valid(exit)) {
        return;
    }
    load_into(c, A64_SCRATCH0, v.a);
    load_into(c, A64_SCRATCH1, v.b);
    a64_cmp_imm(&c->a, A64_SCRATCH1, 0);
    a64_b_cond(&c->a, A64_CC_LT, exit);
    a64_asr_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, Py_INT_SHIFT);

    if (c->cur[k].where == _PyJIT_LOC_GPR) {
        int dst = c->cur[k].reg;
        uint32_t is_zero = a64_cbz_fwd(&c->a, A64_SCRATCH0);
        a64_cmp_imm(&c->a, A64_SCRATCH1, 63);
        a64_b_cond(&c->a, A64_CC_GT, exit);
        a64_lsl_rr(&c->a, dst, A64_SCRATCH0, A64_SCRATCH1);
        a64_asr_rr(&c->a, A64_SCRATCH1, dst, A64_SCRATCH1);
        a64_cmp_rr(&c->a, A64_SCRATCH1, A64_SCRATCH0);
        a64_b_cond(&c->a, A64_CC_NE, exit);
        uint32_t done = a64_b_fwd(&c->a);
        a64_patch_fwd(&c->a, is_zero);
        a64_mov_imm(&c->a, dst, 0);
        a64_patch_fwd(&c->a, done);
        def_done(c, k, dst);
        return;
    }

    int32_t disp_k = _PyJitCodegen_SpillDisp(c, c->cur[k].spill);
    assert(!(c->cur[v.a].where == _PyJIT_LOC_SPILL && c->cur[v.a].spill == c->cur[k].spill));
    assert(!(c->cur[v.b].where == _PyJIT_LOC_SPILL && c->cur[v.b].spill == c->cur[k].spill));
    uint32_t is_zero = a64_cbz_fwd(&c->a, A64_SCRATCH0);
    a64_cmp_imm(&c->a, A64_SCRATCH1, 63);
    a64_b_cond(&c->a, A64_CC_GT, exit);
    a64_lsl_rr(&c->a, A64_SCRATCH0, A64_SCRATCH0, A64_SCRATCH1);
    a64_store(&c->a, A64_SCRATCH0, A64_SP, disp_k, 8);
    if (disp_k >= 32768) {
        load_into(c, A64_SCRATCH1, v.b);
        a64_asr_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, Py_INT_SHIFT);
    }
    a64_asr_rr(&c->a, A64_SCRATCH1, A64_SCRATCH0, A64_SCRATCH1);
    load_into(c, A64_SCRATCH0, v.a);
    a64_cmp_rr(&c->a, A64_SCRATCH1, A64_SCRATCH0);
    a64_b_cond(&c->a, A64_CC_NE, exit);
    uint32_t done = a64_b_fwd(&c->a);
    a64_patch_fwd(&c->a, is_zero);
    a64_store(&c->a, A64_ZR, A64_SP, disp_k, 8);
    a64_patch_fwd(&c->a, done);
    _PyJitCodegen_Define(c, k);
}

static void
lower_scaled(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitIR *ir = c->ir;
    switch (ins->op) {
        case _PyJIT_OP_arith_FoldFromEnd: {
            _PyJitV_arith_FoldFromEnd v = _PyJitV_arith_FoldFromEnd_of(ir, k);
            int dst = def_reg(c, k);
            int ri = use_gpr(c, v.i, A64_SCRATCH0);
            int rn = v.n == v.i ? ri : use_gpr(c, v.n, A64_SCRATCH1);
            a64_add_rr(&c->a, A64_SCRATCH1, ri, rn);
            a64_cmp_imm(&c->a, ri, 0);
            a64_csel(&c->a, dst, A64_SCRATCH1, ri, A64_CC_LT);
            def_done(c, k, dst);
            return;
        }
        case _PyJIT_OP_val_CursorIsVacant: {
            _PyJitV_val_CursorIsVacant v = _PyJitV_val_CursorIsVacant_of(ir, k);
            int r = use_gpr(c, v.c, A64_SCRATCH0);
            a64_cmp_imm(&c->a, r, 0);
            test_done(c, k, A64_CC_EQ);
            return;
        }
        case _PyJIT_OP_arith_FloorDivChecked:
            lower_floor_div_checked(c, k, _PyJitV_arith_FloorDivChecked_of(ir, k));
            return;
        case _PyJIT_OP_arith_ModScaled:
            lower_mod_scaled(c, k, _PyJitV_arith_ModScaled_of(ir, k));
            return;
        case _PyJIT_OP_arith_LshiftChecked:
            lower_lshift_checked(c, k, _PyJitV_arith_LshiftChecked_of(ir, k));
            return;
        case _PyJIT_OP_arith_RshiftScaled: {
            _PyJitV_arith_RshiftScaled v = _PyJitV_arith_RshiftScaled_of(ir, k);
            int64_t cnt = 0;
            if (v.ncase == 0 &&
                _PyJitCodegen_MatchScaledShiftCount(c, v.b, Py_INT_SHIFT, &cnt))
            {
                if (_PyTrace_IsStress(c->stress)) {
                    if (!jit_label_is_valid(case_exit(c, k, v.ncase))) {
                        return;
                    }
                }
                int sh = cnt > 63 ? 63 : (int)cnt;
                int dst = def_reg(c, k);
                int ra = use_gpr(c, v.a, A64_SCRATCH0);
                if (sh > 0) {
                    a64_asr_imm(&c->a, dst, ra, sh);
                    a64_and_imm(&c->a, dst, dst,
                                ~(((uint64_t)1 << Py_INT_SHIFT) - 1u));
                }
                else if (dst != ra) {
                    a64_mov_rr(&c->a, dst, ra);
                }
                def_done(c, k, dst);
                return;
            }
            JitLabel exit = case_exit(c, k, v.ncase);
            if (!jit_label_is_valid(exit)) {
                return;
            }
            load_into(c, A64_SCRATCH0, v.a);
            load_into(c, A64_SCRATCH1, v.b);
            a64_cmp_imm(&c->a, A64_SCRATCH1, 0);
            a64_b_cond(&c->a, A64_CC_LT, exit);
            a64_asr_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, Py_INT_SHIFT);
            a64_cmp_imm(&c->a, A64_SCRATCH1, 63);
            uint32_t counted = a64_b_cond_fwd(&c->a, A64_CC_LE);
            a64_mov_imm(&c->a, A64_SCRATCH1, 63);
            a64_patch_fwd(&c->a, counted);
            a64_asr_rr(&c->a, A64_SCRATCH0, A64_SCRATCH0, A64_SCRATCH1);
            a64_and_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0,
                        ~(((uint64_t)1 << Py_INT_SHIFT) - 1));
            int dst = def_reg(c, k);
            a64_mov_rr(&c->a, dst, A64_SCRATCH0);
            def_done(c, k, dst);
            return;
        }
        default:
            Py_UNREACHABLE();
    }
}

static void
lower_mul_checked(_PyJitCodegen *c, _PyJitRef k, _PyJitV_arith_MulChecked v)
{
    JitLabel exit = case_exit(c, k, v.ncase);
    if (!jit_label_is_valid(exit)) {
        return;
    }
    int ra = use_gpr(c, v.a, A64_SCRATCH0);
    int rb = use_gpr(c, v.b, A64_SCRATCH1);
    a64_asr_imm(&c->a, A64_SCRATCH1, rb, Py_INT_SHIFT);
    int dst = def_reg(c, k);
    if (dst != ra && dst != A64_SCRATCH0 && dst != A64_SCRATCH1) {
        a64_mul_rr(&c->a, dst, ra, A64_SCRATCH1);
        a64_smulh(&c->a, A64_SCRATCH0, ra, A64_SCRATCH1);
        a64_cmp_rr_sh(&c->a, A64_SCRATCH0, dst, A64_SHIFT_ASR, 63);
        a64_b_cond(&c->a, A64_CC_NE, exit);
        def_done(c, k, dst);
        return;
    }
    if (dst != A64_SCRATCH0) {
        a64_mov_rr(&c->a, A64_SCRATCH0, ra);
        a64_mul_rr(&c->a, dst, A64_SCRATCH0, A64_SCRATCH1);
        a64_smulh(&c->a, A64_SCRATCH0, A64_SCRATCH0, A64_SCRATCH1);
        a64_cmp_rr_sh(&c->a, A64_SCRATCH0, dst, A64_SHIFT_ASR, 63);
        a64_b_cond(&c->a, A64_CC_NE, exit);
        def_done(c, k, dst);
        return;
    }
    if (ra != A64_SCRATCH0) {
        /* C03: spilled destination (dst == A64_SCRATCH0) with register-resident
         * v.a (ra): keep low product in A64_SCRATCH0 and write high product to
         * A64_SCRATCH1 (after consuming it) so smulh never clobbers the low
         * product before the overflow test or spill store. */
        a64_mul_rr(&c->a, A64_SCRATCH0, ra, A64_SCRATCH1);
        a64_smulh(&c->a, A64_SCRATCH1, ra, A64_SCRATCH1);
        a64_cmp_rr_sh(&c->a, A64_SCRATCH1, A64_SCRATCH0, A64_SHIFT_ASR, 63);
        a64_b_cond(&c->a, A64_CC_NE, exit);
        def_done(c, k, A64_SCRATCH0);
        return;
    }
    /* Both k and v.a are non-GPR (spilled/const): stash lo in k's spill slot. */
    int32_t disp_k = _PyJitCodegen_SpillDisp(c, c->cur[k].spill);
    assert(!(c->cur[v.a].where == _PyJIT_LOC_SPILL && c->cur[v.a].spill == c->cur[k].spill));
    assert(!(c->cur[v.b].where == _PyJIT_LOC_SPILL && c->cur[v.b].spill == c->cur[k].spill));
    a64_mul_rr(&c->a, A64_SCRATCH0, A64_SCRATCH0, A64_SCRATCH1);
    a64_store(&c->a, A64_SCRATCH0, A64_SP, disp_k, 8);
    if (disp_k >= 32768) {
        load_into(c, A64_SCRATCH1, v.b);
        a64_asr_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, Py_INT_SHIFT);
    }
    load_into(c, A64_SCRATCH0, v.a);
    a64_smulh(&c->a, A64_SCRATCH0, A64_SCRATCH0, A64_SCRATCH1);
    a64_load(&c->a, A64_SCRATCH1, A64_SP, disp_k, 8, 0);
    a64_cmp_rr_sh(&c->a, A64_SCRATCH0, A64_SCRATCH1, A64_SHIFT_ASR, 63);
    a64_b_cond(&c->a, A64_CC_NE, exit);
    _PyJitCodegen_Define(c, k);
}

static void
lower_numeric(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitIR *ir = c->ir;
    switch (ins->op) {
        case _PyJIT_OP_arith_MulChecked:
            lower_mul_checked(c, k, _PyJitV_arith_MulChecked_of(ir, k));
            return;
        case _PyJIT_OP_arith_NegChecked: {
            _PyJitV_arith_NegChecked v = _PyJitV_arith_NegChecked_of(ir, k);
            JitLabel exit = case_exit(c, k, v.ncase);
            if (!jit_label_is_valid(exit)) {
                return;
            }
            int dst = def_reg(c, k);
            int ra = use_gpr(c, v.a, A64_SCRATCH0);
            a64_negs(&c->a, dst, ra);
            a64_b_cond(&c->a, A64_CC_VS, exit);
            def_done(c, k, dst);
            return;
        }
        case _PyJIT_OP_arith_IntToDouble: {
            _PyJitV_arith_IntToDouble v = _PyJitV_arith_IntToDouble_of(ir, k);
            a64_asr_imm(&c->a, A64_SCRATCH0,
                        use_gpr(c, v.a, A64_SCRATCH0), Py_INT_SHIFT);
            int x = def_reg(c, k);
            a64_scvtf(&c->a, x, A64_SCRATCH0);
            def_done(c, k, x);
            return;
        }
        case _PyJIT_OP_arith_DivDoubles: {
            _PyJitV_arith_DivDoubles v = _PyJitV_arith_DivDoubles_of(ir, k);
            JitLabel exit = case_exit(c, k, v.ncase);
            if (!jit_label_is_valid(exit)) {
                return;
            }
            a64_fmov_d_to_x(&c->a, A64_SCRATCH0,
                            use_xmm(c, v.b, A64_FPR_SCRATCH1));
            a64_lsl_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, 1);
            a64_cmp_imm(&c->a, A64_SCRATCH0, 0);
            a64_b_cond(&c->a, A64_CC_EQ, exit);
            binary_doubles(c, k, v.a, v.b, A64_FP_DIV);
            return;
        }
        case _PyJIT_OP_arith_AbsDouble: {
            _PyJitV_arith_AbsDouble v = _PyJitV_arith_AbsDouble_of(ir, k);
            int a = use_xmm(c, v.a, A64_FPR_SCRATCH0);
            int x = def_reg(c, k);
            a64_fabs(&c->a, x, a);
            def_done(c, k, x);
            return;
        }
        case _PyJIT_OP_arith_NegDouble: {
            _PyJitV_arith_NegDouble v = _PyJitV_arith_NegDouble_of(ir, k);
            int a = use_xmm(c, v.a, A64_FPR_SCRATCH0);
            int x = def_reg(c, k);
            a64_fneg(&c->a, x, a);
            def_done(c, k, x);
            return;
        }
        case _PyJIT_OP_arith_EqDoubles: {
            _PyJitV_arith_EqDoubles v = _PyJitV_arith_EqDoubles_of(ir, k);
            int a = use_xmm(c, v.a, A64_FPR_SCRATCH0);
            int b = use_xmm(c, v.b, A64_FPR_SCRATCH1);
            a64_fcmp(&c->a, a, b);
            test_done(c, k, A64_CC_EQ);
            return;
        }
        case _PyJIT_OP_arith_LtDoubles: {
            _PyJitV_arith_LtDoubles v = _PyJitV_arith_LtDoubles_of(ir, k);
            int a = use_xmm(c, v.a, A64_FPR_SCRATCH0);
            int b = use_xmm(c, v.b, A64_FPR_SCRATCH1);
            a64_fcmp(&c->a, a, b);
            test_done(c, k, A64_CC_MI);
            return;
        }
        case _PyJIT_OP_arith_LeDoubles: {
            _PyJitV_arith_LeDoubles v = _PyJitV_arith_LeDoubles_of(ir, k);
            int a = use_xmm(c, v.a, A64_FPR_SCRATCH0);
            int b = use_xmm(c, v.b, A64_FPR_SCRATCH1);
            a64_fcmp(&c->a, a, b);
            test_done(c, k, A64_CC_LS);
            return;
        }
        case _PyJIT_OP_arith_DoubleNonzero: {
            _PyJitV_arith_DoubleNonzero v = _PyJitV_arith_DoubleNonzero_of(ir, k);
            a64_fmov_d_to_x(&c->a, A64_SCRATCH0,
                            use_xmm(c, v.a, A64_FPR_SCRATCH0));
            a64_lsl_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, 1);
            a64_cmp_imm(&c->a, A64_SCRATCH0, 0);
            test_done(c, k, A64_CC_NE);
            return;
        }
        case _PyJIT_OP_val_FloatOperands: {
            static_assert(Py_DOUBLE_OFFSET == ((uintptr_t)1 << 49),
                          "val.FloatOperands assumes Py_DOUBLE_OFFSET == 1 << 49");
            _PyJitV_val_FloatOperands v = _PyJitV_val_FloatOperands_of(ir, k);
            switch (_PyJitCodegen_PlanFloatOperands(c, v.a, v.b,
                                                    (uint64_t)Py_DOUBLE_OFFSET,
                                                    (uint64_t)Py_INT_BASE))
            {
                case _PyJIT_FLOPS_ALWAYS_TRUE:
                    if (!_PyTrace_IsStress(c->stress) &&
                        _PyJitCodegen_CanFuseCmp(c, k) &&
                        c->uses != NULL && c->uses[k] == 1 &&
                        c->end[k] < ir->nins &&
                        ir->ins[c->end[k]].op == _PyJIT_OP_core_Guard)
                    {
                        c->fuse_want = _PyJIT_NO_REF;
                        c->fused_value = k;
                        c->fused_cc = -2;
                        return;
                    }
                    if (_PyJitCodegen_CanFuseCmp(c, k)) {
                        a64_cmp_rr(&c->a, A64_ZR, A64_ZR);
                        test_done(c, k, A64_CC_EQ);
                        return;
                    }
                    {
                        int dst = def_reg(c, k);
                        a64_mov_imm(&c->a, dst, 1);
                        def_done(c, k, dst);
                    }
                    return;
                case _PyJIT_FLOPS_CHECK_B_NUM: {
                    int rb = use_gpr(c, v.b, A64_SCRATCH0);
                    a64_lsr_imm(&c->a, A64_SCRATCH0, rb, 49);
                    a64_cmp_imm(&c->a, A64_SCRATCH0, 0);
                    test_done(c, k, A64_CC_NE);
                    return;
                }
                case _PyJIT_FLOPS_CHECK_A_NUM: {
                    int ra = use_gpr(c, v.a, A64_SCRATCH0);
                    a64_lsr_imm(&c->a, A64_SCRATCH0, ra, 49);
                    a64_cmp_imm(&c->a, A64_SCRATCH0, 0);
                    test_done(c, k, A64_CC_NE);
                    return;
                }
                case _PyJIT_FLOPS_CHECK_B_FLOAT:
                    inline_float_cmp(c, v.b);
                    test_done(c, k, A64_CC_CC);
                    return;
                case _PyJIT_FLOPS_CHECK_A_FLOAT:
                    inline_float_cmp(c, v.a);
                    test_done(c, k, A64_CC_CC);
                    return;
                case _PyJIT_FLOPS_GENERIC:
                    break;
            }
            if (v.a == v.b) {
                inline_float_cmp(c, v.a);
                test_done(c, k, A64_CC_CC);
                return;
            }
            a64_lsr_imm(&c->a, A64_SCRATCH0, use_gpr(c, v.a, A64_SCRATCH0), 49);
            a64_cmp_imm(&c->a, A64_SCRATCH0, 0);
            uint32_t fail_a = a64_b_cond_fwd(&c->a, A64_CC_EQ);
            a64_lsr_imm(&c->a, A64_SCRATCH0, use_gpr(c, v.b, A64_SCRATCH0), 49);
            a64_cmp_imm(&c->a, A64_SCRATCH0, 0);
            uint32_t fail_b = a64_b_cond_fwd(&c->a, A64_CC_EQ);
            int ra = use_gpr(c, v.a, A64_SCRATCH0);
            int rb = use_gpr(c, v.b, A64_SCRATCH1);
            a64_and_rr(&c->a, A64_SCRATCH0, ra, rb);
            a64_mvn_rr(&c->a, A64_SCRATCH0, A64_SCRATCH0);
            a64_lsr_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, 64 - Py_INT_SHIFT);
            a64_cmp_imm(&c->a, A64_SCRATCH0, 0);
            a64_patch_fwd(&c->a, fail_a);
            a64_patch_fwd(&c->a, fail_b);
            test_done(c, k, A64_CC_NE);
            return;
        }
        case _PyJIT_OP_val_ExactBool: {
            _PyJitV_val_ExactBool v = _PyJitV_val_ExactBool_of(ir, k);
            uint64_t tbits = PyValue_True.bits;
            uint64_t fbits = PyValue_False.bits;
            uint64_t diff_mask = tbits ^ fbits;
            int r = use_gpr(c, v.v, A64_SCRATCH0);
            if (diff_mask != 0 && (diff_mask & (diff_mask - 1u)) == 0) {
                /* True and False differ in a single bit: (v | mask) == (T | mask) */
                a64_orr_imm(&c->a, A64_SCRATCH0, r, diff_mask);
                a64_cmp_imm(&c->a, A64_SCRATCH0, (int64_t)(tbits | diff_mask));
                test_done(c, k, A64_CC_EQ);
                return;
            }
            a64_cmp_imm(&c->a, r, (int64_t)tbits);
            uint32_t yes = a64_b_cond_fwd(&c->a, A64_CC_EQ);
            a64_cmp_imm(&c->a, r, (int64_t)fbits);
            a64_patch_fwd(&c->a, yes);
            test_done(c, k, A64_CC_EQ);
            return;
        }
        case _PyJIT_OP_val_BoolIsTrue: {
            _PyJitV_val_BoolIsTrue v = _PyJitV_val_BoolIsTrue_of(ir, k);
            int r = use_gpr(c, v.v, A64_SCRATCH0);
            int creg = _PyJitCodegen_LoopConstReg(c, PyValue_True.bits);
            if (creg >= 0) {
                a64_cmp_rr(&c->a, r, creg);
            }
            else {
                a64_cmp_imm(&c->a, r, (int64_t)PyValue_True.bits);
            }
            test_done(c, k, A64_CC_EQ);
            return;
        }
        case _PyJIT_OP_val_ExactNone: {
            _PyJitV_val_ExactNone v = _PyJitV_val_ExactNone_of(ir, k);
            int r = use_gpr(c, v.v, A64_SCRATCH0);
            int creg = _PyJitCodegen_LoopConstReg(c, PyValue_None.bits);
            if (creg >= 0) {
                a64_cmp_rr(&c->a, r, creg);
            }
            else {
                a64_cmp_imm(&c->a, r, (int64_t)PyValue_None.bits);
            }
            test_done(c, k, A64_CC_EQ);
            return;
        }
        case _PyJIT_OP_val_NotNone: {
            _PyJitV_val_NotNone v = _PyJitV_val_NotNone_of(ir, k);
            int r = use_gpr(c, v.v, A64_SCRATCH0);
            int creg = _PyJitCodegen_LoopConstReg(c, PyValue_None.bits);
            if (creg >= 0) {
                a64_cmp_rr(&c->a, r, creg);
            }
            else {
                a64_cmp_imm(&c->a, r, (int64_t)PyValue_None.bits);
            }
            test_done(c, k, A64_CC_NE);
            return;
        }
        case _PyJIT_OP_val_TruthObject: {
            _PyJitV_val_TruthObject v = _PyJitV_val_TruthObject_of(ir, k);
            int rt = use_gpr(c, v.t, A64_SCRATCH0);
            int cc = A64_CC_NE;
            int32_t invert;
            if (const_imm32(c, v.invert, &invert)) {
                a64_cmp_imm(&c->a, rt, 0);
                cc = invert ? A64_CC_EQ : A64_CC_NE;
            }
            else {
                int ri = use_gpr(c, v.invert, A64_SCRATCH1);
                a64_eor_rr(&c->a, A64_SCRATCH0, rt, ri);
                a64_cmp_imm(&c->a, A64_SCRATCH0, 0);
            }
            int dst = def_reg(c, k);
            a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)PyValue_False.bits);
            a64_mov_imm(&c->a, A64_SCRATCH1, (int64_t)PyValue_True.bits);
            a64_csel(&c->a, dst, A64_SCRATCH1, A64_SCRATCH0, cc);
            def_done(c, k, dst);
            return;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s has no machine lowering", k,
                          _PyJit_Ops[ins->op].name);
    }
}

static void
lower_trace_pinned(_PyJitCodegen *c, _PyJitRef k, int is_thread)
{
    int pinned = is_thread ? _PyJitCodegen_PinnedThread(c)
                           : _PyJitCodegen_PinnedFrame(c);
    if (pinned >= 0) {
        assert(c->cur[k].where == _PyJIT_LOC_GPR && c->cur[k].reg == pinned);
        return;
    }
    int dst = def_reg(c, k);
    a64_load(&c->a, dst, A64_SP,
             _PyJitCodegen_FrameDisp(
                 c, is_thread ? _PyTRACE_FRAME_TSTATE : _PyTRACE_FRAME_FRAME),
             8, 0);
    def_done(c, k, dst);
}

static void
lower_trace_arg(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    a64_load(&c->a, A64_SCRATCH1, A64_SP,
             _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8, 0);
    int32_t off = (int32_t)(8 * _PyJitV_trace_Arg_of(c->ir, k).index);
    int dst = def_reg(c, k);
    if (ins->rep == _PyJIT_REP_F64) {
        a64_ldr_d(&c->a, dst, A64_SCRATCH1, off);
    }
    else {
        a64_load(&c->a, dst, A64_SCRATCH1, off, 8, 0);
    }
    def_done(c, k, dst);
}

static void
lower_trace_result(_PyJitCodegen *c, _PyJitRef k)
{
    _PyJitV_trace_Result v = _PyJitV_trace_Result_of(c->ir, k);
    a64_load(&c->a, A64_SCRATCH1, A64_SP,
             _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_FRAME), 8, 0);
    if (c->ir->ins[v.value].rep == _PyJIT_REP_F64) {
        a64_str_d(&c->a, use_xmm(c, v.value, A64_FPR_SCRATCH0),
                  A64_SCRATCH1, (int32_t)(8 * v.index));
    }
    else {
        int rv = a64_is_const_zero(c, v.value)
            ? A64_ZR : use_gpr(c, v.value, A64_SCRATCH0);
        a64_store(&c->a, rv, A64_SCRATCH1, (int32_t)(8 * v.index), 8);
    }
}

static void
lower_trace_return(_PyJitCodegen *c)
{
    a64_mov_imm(&c->a, A64_X0, 0);
    _PyJitA64_EmitEpilogue(&c->a, _PyJitCodegen_EntryAbi(c),
                           c->frame_size, c->npushes);
    a64_ret(&c->a);
    _PyJitA64_EmitEpilogueCfiRestore(&c->a, c->frame_size, c->npushes);
}

static void
lower_mark_departure(_PyJitCodegen *c)
{
    int ts = _PyJitCodegen_PinnedThread(c);
    if (ts < 0) {
        ts = A64_SCRATCH1;
        a64_load(&c->a, A64_SCRATCH1, A64_SP,
                 _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8, 0);
    }
    a64_add_imm(&c->a, A64_SCRATCH1, ts,
                (int64_t)offsetof(_PyThreadStateImpl, jit_departing));
    a64_mov_imm(&c->a, A64_SCRATCH0, 1);
    a64_store(&c->a, A64_SCRATCH0, A64_SCRATCH1, 0, 1);
}

static void
lower_trace_guard(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    _PyJitRef cond = _PyJitV_core_Guard_of(c->ir, k).cond;
    if (c->fused_value == cond && c->fused_cc == -2) {
        c->fused_value = _PyJIT_NO_REF;
        return;
    }
    int e = _PyJitCodegen_NewExit(c, ins->snap);
    if (c->a.failed) {
        return;
    }
    if (c->fused_value == cond) {
        c->fused_value = _PyJIT_NO_REF;
        if (c->fused_cc < 0) {
            if (!c->a.failed) {
                assert(c->ncolds > 0 &&
                       c->colds[c->ncolds - 1].kind == _PyJIT_COLD_CALL1);
                c->colds[c->ncolds - 1].exit = c->exits[e].label;
            }
            return;
        }
        a64_b_cond(&c->a, a64_negate_cc(c->fused_cc),
                   jit_label_from_raw(c->exits[e].label));
        return;
    }
    _PyJitTarget_StressCheck(c, e);
    int r = use_gpr(c, cond, A64_SCRATCH1);
    a64_cbz_label(&c->a, r, jit_label_from_raw(c->exits[e].label));
}

static void
lower_trace_poll_guard(_PyJitCodegen *c, const _PyJitIns *ins)
{
    int e = _PyJitCodegen_NewExit(c, ins->snap);
    if (c->a.failed) {
        return;
    }
    _PyJitTarget_StressCheck(c, e);
    int ts = _PyJitCodegen_PinnedThread(c);
    if (ts < 0) {
        ts = A64_SCRATCH1;
        a64_load(&c->a, A64_SCRATCH1, A64_SP,
                 _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8, 0);
    }
    a64_load(&c->a, A64_SCRATCH0, ts,
             (int32_t)offsetof(PyThreadState, eval_breaker), 8, 0);
    a64_tst_imm(&c->a, A64_SCRATCH0, (uint64_t)_PY_EVAL_EVENTS_MASK);
    a64_b_cond(&c->a, A64_CC_NE, jit_label_from_raw(c->exits[e].label));
}

static void
lower_own_drain_fence(_PyJitCodegen *c, const _PyJitIns *ins)
{
    int e = _PyJitCodegen_NewExit(c, ins->snap);
    if (c->a.failed) {
        return;
    }
    _PyJitTarget_StressCheck(c, e);
    int ts = _PyJitCodegen_PinnedThread(c);
    if (ts < 0) {
        ts = A64_SCRATCH1;
        a64_load(&c->a, A64_SCRATCH1, A64_SP,
                 _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8, 0);
    }
    uint64_t mask = (uint64_t)_PY_FINALIZERS_PENDING_BIT;
    if ((ins->imm & _PyJIT_DRAIN_FENCE_SWITCH) != 0) {
        mask |= (uint64_t)_PY_EVAL_LOOP_SWITCH_BIT;
    }
    a64_load(&c->a, A64_SCRATCH0, ts,
             (int32_t)offsetof(PyThreadState, eval_breaker), 8, 0);
    a64_tst_imm(&c->a, A64_SCRATCH0, mask);
    a64_b_cond(&c->a, A64_CC_NE, jit_label_from_raw(c->exits[e].label));
}

static void
lower_trace_cstack_ok(_PyJitCodegen *c, _PyJitRef k)
{
    int ts = _PyJitCodegen_PinnedThread(c);
    if (ts < 0) {
        ts = A64_SCRATCH1;
        a64_load(&c->a, A64_SCRATCH1, A64_SP,
                 _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8, 0);
    }
    a64_sub_imm(&c->a, A64_SCRATCH0, A64_SP, RESIDUAL_STACK);
    a64_load(&c->a, A64_SCRATCH1, ts,
             (int32_t)offsetof(_PyThreadStateImpl, c_stack_soft_limit), 8, 0);
    a64_cmp_rr(&c->a, A64_SCRATCH0, A64_SCRATCH1);
    test_done(c, k, A64_CC_HI);
}

static void
lower_trace(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    uint16_t op = ins->op;
    if (op == _PyJIT_OP_core_Const || op == _PyJIT_OP_core_Phi) {
        return;
    }
    if (op == _PyJIT_OP_core_Slot) {
        lower_slot(c, k, ins);
        return;
    }
    if (op == _PyJIT_OP_core_Guard) {
        lower_trace_guard(c, k, ins);
        return;
    }
    if (op == _PyJIT_OP_tpl_Load) {
        lower_tpl_load(c, k, ins);
        return;
    }
    if (op == _PyJIT_OP_trace_PollGuard) {
        lower_trace_poll_guard(c, ins);
        return;
    }
    if (op == _PyJIT_OP_own_DrainFence) {
        lower_own_drain_fence(c, ins);
        return;
    }
    if (op == _PyJIT_OP_tpl_Store) {
        lower_tpl_store(c, ins);
        return;
    }
    if (op == _PyJIT_OP_trace_Exit || op == _PyJIT_OP_trace_Link) {
        int e = _PyJitCodegen_NewExit(c, ins->snap);
        if (!c->a.failed) {
            c->exits[e].end = (op == _PyJIT_OP_trace_Link);
            a64_b(&c->a, jit_label_from_raw(c->exits[e].label));
        }
        return;
    }
    if (op == _PyJIT_OP_core_Thread) {
        lower_trace_pinned(c, k, 1);
        return;
    }
    if (op == _PyJIT_OP_trace_Flush) {
        lower_flush(c, k, ins);
        return;
    }
    if (op == _PyJIT_OP_core_Frame) {
        lower_trace_pinned(c, k, 0);
        return;
    }
    if (op == _PyJIT_OP_core_CStackOk) {
        lower_trace_cstack_ok(c, k);
        return;
    }
    if (op == _PyJIT_OP_trace_Arg) {
        lower_trace_arg(c, k, ins);
        return;
    }
    if (op == _PyJIT_OP_trace_Loop) {
        _PyJitCodegen_MovesToPhis(c, 0);
        _PyJitCodegen_EmitLoopConsts(c);
        _PyJitAsm_BindLabel(&c->a, c->loop_label);
        if (ins->imm > 1 && ins->imm <= 127 && c->trace->iterations != NULL) {
            a64_mov_imm(&c->a, A64_SCRATCH1,
                        (int64_t)(uintptr_t)c->trace->iterations);
            a64_load(&c->a, A64_SCRATCH0, A64_SCRATCH1, 0, 4, 0);
            a64_add_imm32(&c->a, A64_SCRATCH0, A64_SCRATCH0, (uint32_t)ins->imm);
            a64_store(&c->a, A64_SCRATCH0, A64_SCRATCH1, 0, 4);
        }
        else {
            _PyJitTarget_CountPass(c);
        }
        return;
    }
    if (op == _PyJIT_OP_trace_Result) {
        lower_trace_result(c, k);
        return;
    }
    if (op == _PyJIT_OP_frame_MarkDeparture) {
        lower_mark_departure(c);
        return;
    }
    if (op == _PyJIT_OP_trace_Return) {
        lower_trace_return(c);
        return;
    }
    _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                  _PyJit_Ops[op].name);
}

#ifdef _Py_COMPACT_ASCII_OBJECT
static void
emit_ascii_singleton_from_code(_PyJitCodegen *c, int dst)
{
    static_assert(Py_ARRAY_LENGTH(_Py_SINGLETON(strings).ascii) == 128,
                  "inline ASCII char lowering assumes 128 ASCII singletons");
    const size_t stride = sizeof(_Py_SINGLETON(strings).ascii[0]);
    int tmp = (dst == A64_SCRATCH0) ? A64_SCRATCH1 : A64_SCRATCH0;
    a64_mov_imm(&c->a, tmp, (int64_t)stride);
    a64_mul_rr(&c->a, dst, dst, tmp);
    uintptr_t base_tagged = _PyValue_Word(
        _PyValue_FromImmortalNonNumberBorrow(
            (PyObject *)&_Py_SINGLETON(strings).ascii[0]));
    a64_mov_imm(&c->a, tmp, (int64_t)base_tagged);
    a64_add_rr(&c->a, dst, dst, tmp);
}
#endif

static void
lower_memory(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitIR *ir = c->ir;
    if (_PyJitOp_IsFieldOp(ins->op)) {
        if (_PyJitOp_IsLoad(ins->op)) {
            lower_load_field(c, k, ins);
        }
        else {
            lower_store_field(c, k, ins);
        }
        return;
    }
    if (_PyJitOp_IsRawMem(ins->op)) {
        if (_PyJitOp_IsLoad(ins->op)) {
            lower_mem_load(c, k, ins);
        }
        else {
            lower_mem_store(c, k, ins);
        }
        return;
    }
    switch (ins->op) {
        case _PyJIT_OP_frame_SlotAddr: {
            if (_PyJitCodegen_IsFoldedInlineMember(c, k, &A64_ADDR_CAPS)) {
                return;
            }
            _PyJitV_frame_SlotAddr v = _PyJitV_frame_SlotAddr_of(ir, k);
            int base = use_gpr(c, v.frame, A64_SCRATCH0);
            int dst = def_reg(c, k);
            a64_add_imm(&c->a, dst, base,
                        (uint32_t)_PyJit_Fields[_PyJIT_FIELD_Frame_slots].offset);
            def_done(c, k, dst);
            return;
        }
        case _PyJIT_OP_mem_Prefetch: {
            _PyJitV_mem_Prefetch v = _PyJitV_mem_Prefetch_of(ir, k);
            int base = use_gpr(c, v.base, A64_SCRATCH0);
            a64_prfm(&c->a, base, (int32_t)v.offset);
            return;
        }
        case _PyJIT_OP_obj_ListEnsureRoom: {
#ifdef Py_GIL_DISABLED
            a64_cmp_rr(&c->a, A64_ZR, A64_ZR);
            test_done(c, k, A64_CC_NE);
            return;
#else
            _PyJitV_obj_ListEnsureRoom v = _PyJitV_obj_ListEnsureRoom_of(ir, k);
            int r = use_gpr(c, v.l, A64_SCRATCH0);
            JitLabel cold = _PyJitAsm_NewLabel(&c->a);
            JitLabel done = _PyJitAsm_NewLabel(&c->a);
            /* Compare ob_size against allocated without clobbering the list
             * pointer in r when r == A64_SCRATCH0 (spilled): reload v.l on the
             * cold branch before jumping to cold. */
            if (r != A64_SCRATCH0) {
                a64_load(&c->a, A64_SCRATCH1, r,
                         (int32_t)offsetof(PyVarObject, ob_size), 8, 0);
                a64_load(&c->a, A64_SCRATCH0, r,
                         (int32_t)offsetof(PyListObject, allocated), 8, 0);
                a64_cmp_rr(&c->a, A64_SCRATCH1, A64_SCRATCH0);
                a64_b_cond(&c->a, A64_CC_GE, cold);
            }
            else {
                a64_load(&c->a, A64_SCRATCH1, A64_SCRATCH0,
                         (int32_t)offsetof(PyListObject, allocated), 8, 0);
                a64_load(&c->a, A64_SCRATCH0, A64_SCRATCH0,
                         (int32_t)offsetof(PyVarObject, ob_size), 8, 0);
                a64_cmp_rr(&c->a, A64_SCRATCH0, A64_SCRATCH1);
                uint32_t ok = a64_b_cond_fwd(&c->a, A64_CC_LT);
                load_into(c, A64_SCRATCH0, v.l);
                a64_b(&c->a, cold);
                a64_patch_fwd(&c->a, ok);
            }
            _PyJitAsm_BindLabel(&c->a, done);
            cold_call1_finish(c, k, cold, done, r, (const void *)_PyList_ReserveOne);
            return;
#endif
        }
        case _PyJIT_OP_core_ColdCallIfFalse: {
            _PyJitV_core_ColdCallIfFalse v = _PyJitV_core_ColdCallIfFalse_of(ir, k);
            if (!is_const(c, v.fn)) {
                _PyTRACE_FAIL(c, "%%%u: trace.ColdCallIfFalse requires constant fn", k);
                return;
            }
            const void *fn = (const void *)(uintptr_t)_PyJitV_core_Const_of(ir, v.fn).value;
            int r = use_gpr(c, v.arg, A64_SCRATCH0);
            int rc = use_gpr(c, v.cond, A64_SCRATCH1);
            JitLabel cold = _PyJitAsm_NewLabel(&c->a);
            JitLabel done = _PyJitAsm_NewLabel(&c->a);
            a64_cbz_label(&c->a, rc, cold);
            _PyJitAsm_BindLabel(&c->a, done);
            cold_call1_finish(c, k, cold, done, r, fn);
            return;
        }
        case _PyJIT_OP_obj_ListPlaceItem: {
            _PyJitV_obj_ListPlaceItem v = _PyJitV_obj_ListPlaceItem_of(ir, k);
            if (ir->ins[v.item].rep != _PyJIT_REP_WORD) {
                _PyTRACE_FAIL(c, "%%%u: obj.ListPlaceItem of an unboxed item", k);
            }
#ifdef _Py_NO_GC_HEAD
            emit_list_maintain_tracking(c, v.l, v.item);
#endif
            int list = use_gpr(c, v.l, A64_SCRATCH0);
            a64_load(&c->a, A64_SCRATCH0, list,
                     (int32_t)offsetof(PyListObject, ob_item), 8, 0);
            int32_t imm;
            if (const_imm32(c, v.i, &imm)) {
                int64_t byte_off = (int64_t)imm * 8;
                if (!a64_offset_fits_mem(byte_off, 8)) {
                    a64_add_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, byte_off);
                    byte_off = 0;
                }
                a64_store(&c->a, use_gpr(c, v.item, A64_SCRATCH1),
                          A64_SCRATCH0, (int32_t)byte_off, 8);
            }
            else if (c->cur[v.i].where == _PyJIT_LOC_GPR) {
                a64_str64_reg(&c->a, use_gpr(c, v.item, A64_SCRATCH1),
                              A64_SCRATCH0, c->cur[v.i].reg, 1);
            }
            else {
                a64_load(&c->a, A64_SCRATCH1, A64_SP,
                         _PyJitCodegen_SpillDisp(c, c->cur[v.i].spill), 8, 0);
                a64_add_rr_sh(&c->a, A64_SCRATCH0, A64_SCRATCH0,
                              A64_SCRATCH1, A64_SHIFT_LSL, 3);
                a64_store(&c->a, use_gpr(c, v.item, A64_SCRATCH1),
                          A64_SCRATCH0, 0, 8);
            }
            return;
        }
        case _PyJIT_OP_obj_AsciiCharAt: {
#ifdef _Py_COMPACT_ASCII_OBJECT
            _PyJitV_obj_AsciiCharAt v = _PyJitV_obj_AsciiCharAt_of(ir, k);
            int s = use_gpr(c, v.s, A64_SCRATCH0);
            int dst = def_reg(c, k);
            int32_t imm;
            if (const_imm32(c, v.i, &imm) &&
                imm >= 0 && imm <= INT32_MAX - (int32_t)sizeof(PyASCIIObject))
            {
                a64_load(&c->a, dst, s, (int32_t)sizeof(PyASCIIObject) + imm, 1, 0);
            }
            else {
                int idx = use_gpr(c, v.i, A64_SCRATCH1);
                a64_add_rr(&c->a, A64_SCRATCH0, s, idx);
                a64_load(&c->a, dst, A64_SCRATCH0, (int32_t)sizeof(PyASCIIObject),
                         1, 0);
            }
            emit_ascii_singleton_from_code(c, dst);
            def_done(c, k, dst);
            return;
#else
            _PyTRACE_FAIL(c, "%%%u: obj.AsciiCharAt needs _Py_COMPACT_ASCII_OBJECT", k);
            return;
#endif
        }
        case _PyJIT_OP_obj_AddressAt: {
            if (_PyJitCodegen_IsFoldedAddressAt(c, k, &A64_ADDR_CAPS)) {
                return;
            }
            _PyJitV_obj_AddressAt v = _PyJitV_obj_AddressAt_of(ir, k);
            int32_t imm = 0;
            int has_imm = const_imm32(c, v.offset, &imm);
            int base;
            if (is_const(c, v.obj)) {
                uint64_t addr = (uint64_t)_PyJitV_core_Const_of(ir, v.obj).value;
                base = load_const_base_x16(c, addr, &imm, 8);
            }
            else {
                base = use_gpr(c, v.obj, A64_SCRATCH0);
            }
            int dst = def_reg(c, k);
            if (has_imm) {
                a64_add_imm(&c->a, dst, base, (int64_t)imm);
            }
            else {
                int off = use_gpr(c, v.offset, A64_SCRATCH1);
                a64_add_rr(&c->a, dst, base, off);
                if (imm != 0) {
                    a64_add_imm(&c->a, dst, dst, (int64_t)imm);
                }
            }
            def_done(c, k, dst);
            return;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyJit_Ops[ins->op].name);
    }
}

static void
lower_count(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitIR *ir = c->ir;
    switch (ins->op) {
        case _PyJIT_OP_own_Dup:
            lower_dup(c, k, _PyJitV_own_Dup_of(ir, k).value);
            return;
        case _PyJIT_OP_own_Close:
            lower_close(c, k, ins, _PyJitV_own_Close_of(ir, k).value);
            return;
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyJit_Ops[ins->op].name);
    }
}

static void
lower_alu(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitIR *ir = c->ir;
    switch (ins->op) {
        case _PyJIT_OP_arith_Add: {
            if (_PyJitCodegen_IsFoldedAddrOffsetAlu(c, k, &A64_ADDR_CAPS, NULL)) {
                return;
            }
            _PyJitV_arith_Add v = _PyJitV_arith_Add_of(ir, k);
            alu(c, k, v.a, v.b, A64_ALU_ADD);
            return;
        }
        case _PyJIT_OP_arith_Sub: {
            if (_PyJitCodegen_IsFoldedAddrOffsetAlu(c, k, &A64_ADDR_CAPS, NULL)) {
                return;
            }
            _PyJitV_arith_Sub v = _PyJitV_arith_Sub_of(ir, k);
            alu(c, k, v.a, v.b, A64_ALU_SUB);
            return;
        }
        case _PyJIT_OP_arith_And: {
            if (a64_is_folded_and_zero_test(c, k, NULL, NULL)) {
                return;
            }
            _PyJitV_arith_And v = _PyJitV_arith_And_of(ir, k);
            alu(c, k, v.a, v.b, A64_ALU_AND);
            return;
        }
        case _PyJIT_OP_arith_Or: {
            _PyJitV_arith_Or v = _PyJitV_arith_Or_of(ir, k);
            alu(c, k, v.a, v.b, A64_ALU_OR);
            return;
        }
        case _PyJIT_OP_arith_Mul: {
            _PyJitV_arith_Mul v = _PyJitV_arith_Mul_of(ir, k);
            int32_t imm;
            if (const_imm32(c, v.b, &imm) && imm > 0 && (imm & (imm - 1)) == 0) {
                int dst = def_reg(c, k);
                int ra = use_gpr(c, v.a, A64_SCRATCH0);
                int sh = 0;
                while ((1u << sh) < (unsigned)imm) {
                    sh++;
                }
                a64_lsl_imm(&c->a, dst, ra, sh);
                def_done(c, k, dst);
                return;
            }
            alu(c, k, v.a, v.b, A64_ALU_MUL);
            return;
        }
        case _PyJIT_OP_arith_Xor: {
            _PyJitV_arith_Xor v = _PyJitV_arith_Xor_of(ir, k);
            alu(c, k, v.a, v.b, A64_ALU_XOR);
            return;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyJit_Ops[ins->op].name);
    }
}

static void
lower_shift(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitIR *ir = c->ir;
    switch (ins->op) {
        case _PyJIT_OP_arith_Shl: {
            _PyJitV_arith_Shl v = _PyJitV_arith_Shl_of(ir, k);
            shift_op(c, k, v.a, v.b, 0);
            return;
        }
        case _PyJIT_OP_arith_Shr: {
            _PyJitV_arith_Shr v = _PyJitV_arith_Shr_of(ir, k);
            shift_op(c, k, v.a, v.b, 1);
            return;
        }
        case _PyJIT_OP_arith_ShrU: {
            _PyJitV_arith_ShrU v = _PyJitV_arith_ShrU_of(ir, k);
            shift_op(c, k, v.a, v.b, 2);
            return;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyJit_Ops[ins->op].name);
    }
}

static void
lower_compare(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    _PyJitComparePlan plan;
    if (!_PyJitTarget_PlanCompare(c->ir, k, ins, &plan)) {
        _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                      _PyJit_Ops[ins->op].name);
    }
    if (plan.bool_fusible && try_fuse_bool_cmp(c, k, ins)) {
        return;
    }
    compare(c, k, plan.a, plan.b, plan.cmp);
}

static void
lower_checked(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitIR *ir = c->ir;
    switch (ins->op) {
        case _PyJIT_OP_arith_AddChecked: {
            _PyJitV_arith_AddChecked v = _PyJitV_arith_AddChecked_of(ir, k);
            checked_alu(c, k, v.a, v.b, v.ncase, 0);
            return;
        }
        case _PyJIT_OP_arith_SubChecked: {
            _PyJitV_arith_SubChecked v = _PyJitV_arith_SubChecked_of(ir, k);
            checked_alu(c, k, v.a, v.b, v.ncase, 1);
            return;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyJit_Ops[ins->op].name);
    }
}

/* Convert double a to Scaled51 with round_mode (-1=trunc, 0=floor, 1=ceil),
 * exiting on NaN, infinity, or any result outside int51.
 * ARMv8-A FCVT*S returns 0 on NaN, so check unordered via FCMP first. */
static void
double_to_scaled51(_PyJitCodegen *c, _PyJitRef k, _PyJitRef a, int64_t ncase,
                   int round_mode)
{
    JitLabel exit = case_exit(c, k, ncase);
    if (!jit_label_is_valid(exit)) {
        return;
    }
    int src = use_xmm(c, a, A64_FPR_SCRATCH0);
    a64_fcmp(&c->a, src, src);
    a64_b_cond(&c->a, A64_CC_VS, exit);
    if (round_mode == 0) {
        a64_fcvtms(&c->a, A64_SCRATCH0, src);
    }
    else if (round_mode == 1) {
        a64_fcvtps(&c->a, A64_SCRATCH0, src);
    }
    else {
        a64_fcvtzs(&c->a, A64_SCRATCH0, src);
    }
    a64_sbfx(&c->a, A64_SCRATCH1, A64_SCRATCH0, 0, 64 - Py_INT_SHIFT);
    a64_cmp_rr(&c->a, A64_SCRATCH1, A64_SCRATCH0);
    a64_b_cond(&c->a, A64_CC_NE, exit);
    int dst = def_reg(c, k);
    a64_lsl_imm(&c->a, dst, A64_SCRATCH0, Py_INT_SHIFT);
    def_done(c, k, dst);
}

static void
lower_doubles(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitIR *ir = c->ir;
    switch (ins->op) {
        case _PyJIT_OP_arith_AddDoubles: {
            _PyJitV_arith_AddDoubles v = _PyJitV_arith_AddDoubles_of(ir, k);
            binary_doubles(c, k, v.a, v.b, A64_FP_ADD);
            return;
        }
        case _PyJIT_OP_arith_SubDoubles: {
            _PyJitV_arith_SubDoubles v = _PyJitV_arith_SubDoubles_of(ir, k);
            binary_doubles(c, k, v.a, v.b, A64_FP_SUB);
            return;
        }
        case _PyJIT_OP_arith_MulDoubles: {
            _PyJitV_arith_MulDoubles v = _PyJitV_arith_MulDoubles_of(ir, k);
            binary_doubles(c, k, v.a, v.b, A64_FP_MUL);
            return;
        }
        case _PyJIT_OP_arith_SqrtDouble: {
            _PyJitV_arith_SqrtDouble v = _PyJitV_arith_SqrtDouble_of(ir, k);
            JitLabel exit = case_exit(c, k, v.ncase);
            if (!jit_label_is_valid(exit)) {
                return;
            }
            int a = use_xmm(c, v.a, A64_FPR_SCRATCH0);
            a64_fcmp_zero(&c->a, a);
            a64_b_cond(&c->a, A64_CC_MI, exit);
            int x = def_reg(c, k);
            a64_fsqrt(&c->a, x, a);
            def_done(c, k, x);
            return;
        }
        case _PyJIT_OP_math_FloorDouble: {
            _PyJitV_math_FloorDouble v = _PyJitV_math_FloorDouble_of(ir, k);
            double_to_scaled51(c, k, v.x, v.ncase, 0);
            return;
        }
        case _PyJIT_OP_math_CeilDouble: {
            _PyJitV_math_CeilDouble v = _PyJitV_math_CeilDouble_of(ir, k);
            double_to_scaled51(c, k, v.x, v.ncase, 1);
            return;
        }
        case _PyJIT_OP_arith_TruncDoubleToInt51: {
            _PyJitV_arith_TruncDoubleToInt51 v =
                _PyJitV_arith_TruncDoubleToInt51_of(ir, k);
            double_to_scaled51(c, k, v.x, v.ncase, -1);
            return;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyJit_Ops[ins->op].name);
    }
}

/* Each MACHINE op's constraints and lowering family (Python/register_ops/lib/aarch64.rop). */
#include "generated_jit_aarch64.c.h"

typedef struct {
    uint64_t prev_const;
    uint8_t had_const;
} A64ConstCacheCheck;

static inline A64ConstCacheCheck
a64_snapshot_const_cache(const _PyJitCodegen *c)
{
    return (A64ConstCacheCheck){
        .prev_const = c->a.target_cache.const_base,
        .had_const = c->a.target_cache.has_const_base,
    };
}

static inline void
a64_verify_const_cache(const _PyJitCodegen *c, A64ConstCacheCheck snap)
{
#ifndef NDEBUG
    if (snap.had_const && c->a.target_cache.has_const_base &&
        c->a.target_cache.const_base == snap.prev_const)
    {
        assert(!(c->a.written[_PyJIT_GPR] & BIT(A64_SCRATCH0)));
    }
#else
    (void)c;
    (void)snap;
#endif
}

void
_PyJitTarget_CallIndirect(_PyJitCodegen *c)
{
    a64_blr(&c->a, A64_X9);
}

void
_PyJitTarget_CallDirectOrIndirect(_PyJitCodegen *c, const void *fn)
{
    a64_call_abs(&c->a, fn);
}

#ifdef _Py_COMPACT_ASCII_OBJECT
static int
lower_call_unicode_ascii_char(_PyJitCodegen *c, _PyJitRef k,
                              const _PyJitIns *ins)
{
    static_assert(Py_TAG_REFCNT == 1,
                  "inline UnicodeAsciiChar assumes Py_TAG_REFCNT == 1");
    static_assert(sizeof(((PyObject *)0)->ob_flags) == 2,
                  "inline UnicodeAsciiChar assumes 2-byte ob_flags");
    const _PyJitRef *args = _PyJitIR_Operands(c->ir, ins);
    _PyJitRef str_ref = args[0];
    _PyJitRef idx_ref = args[1];

    /* Read both operands into scratch registers before touching dst. */
    load_into(c, A64_SCRATCH0, str_ref);
    a64_and_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, ~(uint64_t)Py_TAG_REFCNT);
    if (is_const(c, idx_ref)) {
        PyValueBorrow iv = {(uint64_t)_PyJitV_core_Const_of(c->ir, idx_ref).value};
        int64_t idx = PyValue_InlineInt64(iv);
        a64_mov_imm(&c->a, A64_SCRATCH1, idx);
        if (idx < 0) {
            a64_load(&c->a, A64_X0, A64_SCRATCH0,
                     (int32_t)offsetof(PyASCIIObject, length), 8, 0);
            a64_add_rr(&c->a, A64_SCRATCH1, A64_SCRATCH1, A64_X0);
        }
    }
    else {
        load_into(c, A64_SCRATCH1, idx_ref);
        a64_sbfx(&c->a, A64_SCRATCH1, A64_SCRATCH1, 0, 64 - Py_INT_SHIFT);
        a64_load(&c->a, A64_X0, A64_SCRATCH0,
                 (int32_t)offsetof(PyASCIIObject, length), 8, 0);
        a64_add_rr(&c->a, A64_X0, A64_X0, A64_SCRATCH1);
        a64_cmp_imm(&c->a, A64_SCRATCH1, 0);
        a64_csel(&c->a, A64_SCRATCH1, A64_X0, A64_SCRATCH1, A64_CC_LT);
    }

    int dst = c->cur[k].where == _PyJIT_LOC_GPR ? c->cur[k].reg : A64_X0;
    {
        JitLabel cold = _PyJitAsm_NewLabel(&c->a);
        JitLabel make_singleton = _PyJitAsm_NewLabel(&c->a);
        JitLabel done = _PyJitAsm_NewLabel(&c->a);

        /* Hot fallthrough: compact ASCII. */
        a64_load(&c->a, dst, A64_SCRATCH0,
                 (int32_t)offsetof(PyObject, ob_flags), 2, 0);
        a64_and_imm(&c->a, dst, dst, (uint64_t)_PyUnicode_STATE_COMPACT_ASCII_MASK);
        a64_cmp_imm(&c->a, dst, (int64_t)_PyUnicode_STATE_COMPACT_ASCII_MASK);
        a64_b_cond(&c->a, A64_CC_NE, cold);
        a64_add_rr(&c->a, A64_SCRATCH0, A64_SCRATCH0, A64_SCRATCH1);
        a64_load(&c->a, dst, A64_SCRATCH0, (int32_t)sizeof(PyASCIIObject), 1, 0);
        _PyJitAsm_BindLabel(&c->a, make_singleton);
        emit_ascii_singleton_from_code(c, dst);
        a64_b(&c->a, done);

        /* Local cold path: compact Latin1/UCS2/UCS4 and non-compact strings. */
        _PyJitAsm_BindLabel(&c->a, cold);
        JitLabel non_compact = _PyJitAsm_NewLabel(&c->a);
        JitLabel got_data = _PyJitAsm_NewLabel(&c->a);
        JitLabel not_1byte = _PyJitAsm_NewLabel(&c->a);
        JitLabel is_4byte = _PyJitAsm_NewLabel(&c->a);
        JitLabel check_ascii = _PyJitAsm_NewLabel(&c->a);
        a64_load(&c->a, dst, A64_SCRATCH0,
                 (int32_t)offsetof(PyObject, ob_flags), 2, 0);
        a64_tst_imm(&c->a, dst, (uint64_t)_PyUnicode_STATE_COMPACT_BIT);
        a64_b_cond(&c->a, A64_CC_EQ, non_compact);
        a64_add_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0,
                    (int64_t)sizeof(PyCompactUnicodeObject));
        a64_b(&c->a, got_data);
        _PyJitAsm_BindLabel(&c->a, non_compact);
        a64_load(&c->a, A64_SCRATCH0, A64_SCRATCH0,
                 (int32_t)offsetof(PyUnicodeObject, data.any), 8, 0);
        _PyJitAsm_BindLabel(&c->a, got_data);
        a64_ubfx(&c->a, dst, dst, _PyUnicode_STATE_KIND_SHIFT, 3);
        a64_cmp_imm(&c->a, dst, PyUnicode_1BYTE_KIND);
        a64_b_cond(&c->a, A64_CC_NE, not_1byte);
        a64_ldrb_reg(&c->a, dst, A64_SCRATCH0, A64_SCRATCH1);
        a64_b(&c->a, check_ascii);
        _PyJitAsm_BindLabel(&c->a, not_1byte);
        a64_cmp_imm(&c->a, dst, PyUnicode_2BYTE_KIND);
        a64_b_cond(&c->a, A64_CC_NE, is_4byte);
        a64_ldrh_reg(&c->a, dst, A64_SCRATCH0, A64_SCRATCH1, 1);
        a64_b(&c->a, check_ascii);
        _PyJitAsm_BindLabel(&c->a, is_4byte);
        a64_ldr32_reg(&c->a, dst, A64_SCRATCH0, A64_SCRATCH1, 1);
        _PyJitAsm_BindLabel(&c->a, check_ascii);
        a64_cmp_imm(&c->a, dst, 128);
        a64_b_cond(&c->a, A64_CC_CC, make_singleton);
        a64_mov_imm(&c->a, dst, 0);
        _PyJitAsm_BindLabel(&c->a, done);
    }

    if (c->cur[k].where != _PyJIT_LOC_GPR) {
        _PyJitTarget_Move(c, c->cur[k], _PyJitLoc_Reg(_PyJIT_GPR, dst),
                            _PyJIT_GPR);
    }
    _PyJitCodegen_Define(c, k);
    _PyJitAsm_InvalidateCache(&c->a);
    return 1;
}

static int
lower_call_equal_strings(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitRef *args = _PyJitIR_Operands(c->ir, ins);
    if (!is_const(c, args[0])) {
        return 0;
    }
    int64_t rel = _PyJitV_core_Const_of(c->ir, args[0]).value;
    if (rel != ROP_RELATION_EQ && rel != ROP_RELATION_NE) {
        return 0;
    }
    int eq_val = (rel == ROP_RELATION_EQ) ? 1 : 0;
    int ne_val = 1 - eq_val;

    /* Read both string operands into scratch registers before touching caller-
     * saved temps (all caller-saved GPRs are dead across a LOWER_CALL op). */
    load_into(c, A64_SCRATCH0, args[1]);
    a64_and_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, ~(uint64_t)Py_TAG_REFCNT);
    load_into(c, A64_SCRATCH1, args[2]);
    a64_and_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, ~(uint64_t)Py_TAG_REFCNT);

    int dst = c->cur[k].where == _PyJIT_LOC_GPR ? c->cur[k].reg : A64_X0;
    JitLabel ret_eq = _PyJitAsm_NewLabel(&c->a);
    JitLabel ret_ne = _PyJitAsm_NewLabel(&c->a);
    JitLabel slow_call = _PyJitAsm_NewLabel(&c->a);
    JitLabel cmp_bytes = _PyJitAsm_NewLabel(&c->a);
    JitLabel loop8 = _PyJitAsm_NewLabel(&c->a);
    JitLabel tail_bytes = _PyJitAsm_NewLabel(&c->a);
    JitLabel loop1 = _PyJitAsm_NewLabel(&c->a);
    JitLabel done = _PyJitAsm_NewLabel(&c->a);

    /* Pointer identity: immediate hit for 1-char singletons and interned strs. */
    a64_cmp_rr(&c->a, A64_SCRATCH0, A64_SCRATCH1);
    a64_b_cond(&c->a, A64_CC_EQ, ret_eq);

    /* Length comparison (X2 = length). */
    a64_load(&c->a, A64_X2, A64_SCRATCH0,
             (int32_t)offsetof(PyASCIIObject, length), 8, 0);
    a64_load(&c->a, A64_X3, A64_SCRATCH1,
             (int32_t)offsetof(PyASCIIObject, length), 8, 0);
    a64_cmp_rr(&c->a, A64_X2, A64_X3);
    a64_b_cond(&c->a, A64_CC_NE, ret_ne);
    a64_cbz_label(&c->a, A64_X2, ret_eq);

    /* Require both compact ASCII for inline byte comparison. */
    a64_load(&c->a, A64_X0, A64_SCRATCH0,
             (int32_t)offsetof(PyObject, ob_flags), 2, 0);
    a64_load(&c->a, A64_X1, A64_SCRATCH1,
             (int32_t)offsetof(PyObject, ob_flags), 2, 0);
    a64_and_rr(&c->a, A64_X0, A64_X0, A64_X1);
    a64_and_imm(&c->a, A64_X0, A64_X0, (uint64_t)_PyUnicode_STATE_COMPACT_ASCII_MASK);
    a64_cmp_imm(&c->a, A64_X0, (int64_t)_PyUnicode_STATE_COMPACT_ASCII_MASK);
    a64_b_cond(&c->a, A64_CC_NE, slow_call);

    /* First byte compare + len == 1 shortcut. */
    a64_load(&c->a, A64_X0, A64_SCRATCH0, (int32_t)sizeof(PyASCIIObject), 1, 0);
    a64_load(&c->a, A64_X1, A64_SCRATCH1, (int32_t)sizeof(PyASCIIObject), 1, 0);
    a64_cmp_rr(&c->a, A64_X0, A64_X1);
    a64_b_cond(&c->a, A64_CC_NE, ret_ne);
    a64_cmp_imm(&c->a, A64_X2, 1);
    a64_b_cond(&c->a, A64_CC_EQ, ret_eq);

    /* Cached hash fast-reject when both strings have cached hashes. */
    a64_load(&c->a, A64_X0, A64_SCRATCH0,
             (int32_t)offsetof(PyASCIIObject, hash), 8, 0);
    a64_cmp_imm(&c->a, A64_X0, -1);
    a64_b_cond(&c->a, A64_CC_EQ, cmp_bytes);
    a64_load(&c->a, A64_X1, A64_SCRATCH1,
             (int32_t)offsetof(PyASCIIObject, hash), 8, 0);
    a64_cmp_imm(&c->a, A64_X1, -1);
    a64_b_cond(&c->a, A64_CC_EQ, cmp_bytes);
    a64_cmp_rr(&c->a, A64_X0, A64_X1);
    a64_b_cond(&c->a, A64_CC_NE, ret_ne);

    /* Inline compact-ASCII 8-byte word + 1-byte tail compare (X3/X4 ptrs). */
    _PyJitAsm_BindLabel(&c->a, cmp_bytes);
    a64_add_imm(&c->a, A64_X3, A64_SCRATCH0, (int64_t)sizeof(PyASCIIObject));
    a64_add_imm(&c->a, A64_X4, A64_SCRATCH1, (int64_t)sizeof(PyASCIIObject));
    a64_cmp_imm(&c->a, A64_X2, 8);
    a64_b_cond(&c->a, A64_CC_CC, tail_bytes);
    _PyJitAsm_BindLabel(&c->a, loop8);
    a64_load(&c->a, A64_X0, A64_X3, 0, 8, 0);
    a64_load(&c->a, A64_X1, A64_X4, 0, 8, 0);
    a64_cmp_rr(&c->a, A64_X0, A64_X1);
    a64_b_cond(&c->a, A64_CC_NE, ret_ne);
    a64_add_imm12(&c->a, A64_X3, A64_X3, 8, 0);
    a64_add_imm12(&c->a, A64_X4, A64_X4, 8, 0);
    a64_sub_imm12(&c->a, A64_X2, A64_X2, 8, 0);
    a64_cmp_imm(&c->a, A64_X2, 8);
    a64_b_cond_short(&c->a, A64_CC_CS, loop8);
    _PyJitAsm_BindLabel(&c->a, tail_bytes);
    a64_cbz_label(&c->a, A64_X2, ret_eq);
    _PyJitAsm_BindLabel(&c->a, loop1);
    a64_load(&c->a, A64_X0, A64_X3, 0, 1, 0);
    a64_load(&c->a, A64_X1, A64_X4, 0, 1, 0);
    a64_cmp_rr(&c->a, A64_X0, A64_X1);
    a64_b_cond(&c->a, A64_CC_NE, ret_ne);
    a64_add_imm12(&c->a, A64_X3, A64_X3, 1, 0);
    a64_add_imm12(&c->a, A64_X4, A64_X4, 1, 0);
    a64_sub_imm12(&c->a, A64_X2, A64_X2, 1, 0);
    a64_cbnz_label(&c->a, A64_X2, loop1);
    a64_b(&c->a, ret_eq);

    /* Cold fallback for non-ASCII / non-compact strings. */
    _PyJitAsm_BindLabel(&c->a, slow_call);
    a64_mov_rr(&c->a, A64_X0, A64_SCRATCH0);
    a64_mov_rr(&c->a, A64_X1, A64_SCRATCH1);
    _PyJitTarget_CallDirectOrIndirect(c, (const void *)_PyUnicode_Equal);
    a64_cbnz32_label(&c->a, A64_X0, ret_eq);

    _PyJitAsm_BindLabel(&c->a, ret_ne);
    a64_mov_imm(&c->a, dst, ne_val);
    a64_b(&c->a, done);
    _PyJitAsm_BindLabel(&c->a, ret_eq);
    a64_mov_imm(&c->a, dst, eq_val);
    _PyJitAsm_BindLabel(&c->a, done);

    if (c->cur[k].where != _PyJIT_LOC_GPR) {
        _PyJitTarget_Move(c, c->cur[k], _PyJitLoc_Reg(_PyJIT_GPR, dst),
                            _PyJIT_GPR);
    }
    _PyJitCodegen_Define(c, k);
    _PyJitAsm_InvalidateCache(&c->a);
    return 1;
}
#endif

static int
lower_call_iter_by_index(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    static_assert(Py_TAG_REFCNT == 1,
                  "inline IterByIndex assumes Py_TAG_REFCNT == 1");
    static_assert(sizeof(((PyObject *)0)->ob_type) == 8,
                  "inline IterByIndex assumes 8-byte ob_type");
    static_assert(sizeof(((PyTypeObject *)0)->_tp_iteritem) == 8,
                  "inline IterByIndex assumes 8-byte _tp_iteritem");
    static_assert(sizeof(((PyTypeObject *)0)->tp_iter) == 8,
                  "inline IterByIndex assumes 8-byte tp_iter");

    /* obj.IterByIndex requires val.IsObject(v), so args[0] is a non-NULL
     * pointer-space PyValue whose low bit may carry Py_TAG_REFCNT.  Match
     * _PyType_IteratesByIndex:
     *   tp->_tp_iteritem != NULL && tp->tp_iter != _PyType_SlotIter
     * Short-circuit on NULL _tp_iteritem with Z == 1 so both paths join with
     * A64_CC_NE true iff the type iterates by index. */
    const _PyJitRef *args = _PyJitIR_Operands(c->ir, ins);
    load_into(c, A64_SCRATCH0, args[0]);
    a64_and_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, ~(uint64_t)Py_TAG_REFCNT);
    a64_load(&c->a, A64_SCRATCH0, A64_SCRATCH0,
             (int32_t)offsetof(PyObject, ob_type), 8, 0);
    a64_load(&c->a, A64_SCRATCH1, A64_SCRATCH0,
             (int32_t)offsetof(PyTypeObject, _tp_iteritem), 8, 0);
    a64_cmp_imm(&c->a, A64_SCRATCH1, 0);
    uint32_t skip = a64_b_cond_fwd(&c->a, A64_CC_EQ);
    a64_load(&c->a, A64_SCRATCH1, A64_SCRATCH0,
             (int32_t)offsetof(PyTypeObject, tp_iter), 8, 0);
    a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)(uintptr_t)_PyType_SlotIter);
    a64_cmp_rr(&c->a, A64_SCRATCH1, A64_SCRATCH0);
    a64_patch_fwd(&c->a, skip);
    _PyJitAsm_InvalidateCache(&c->a);

    if (_PyJitCodegen_CanFuseCmp(c, k) || _PyJitCodegen_CanFuseSameBool(c, k)) {
        c->fuse_want = _PyJIT_NO_REF;
        c->fused_value = k;
        c->fused_cc = A64_CC_NE;
        return 1;
    }
    int dst = def_reg(c, k);
    a64_cset(&c->a, dst, A64_CC_NE);
    def_done(c, k, dst);
    return 1;
}

static int
lower_call_iter_self(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    static_assert(Py_TAG_REFCNT == 1,
                  "inline IterSelf assumes Py_TAG_REFCNT == 1");
    static_assert(sizeof(((PyObject *)0)->ob_type) == 8,
                  "inline IterSelf assumes 8-byte ob_type");
    static_assert(sizeof(((PyTypeObject *)0)->tp_iter) == 8,
                  "inline IterSelf assumes 8-byte tp_iter");

    const _PyJitRef *args = _PyJitIR_Operands(c->ir, ins);
    load_into(c, A64_SCRATCH0, args[0]);
    a64_and_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, ~(uint64_t)Py_TAG_REFCNT);
    a64_load(&c->a, A64_SCRATCH0, A64_SCRATCH0,
             (int32_t)offsetof(PyObject, ob_type), 8, 0);
    a64_load(&c->a, A64_SCRATCH1, A64_SCRATCH0,
             (int32_t)offsetof(PyTypeObject, tp_iter), 8, 0);
    a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)(uintptr_t)PyObject_SelfIter);
    a64_cmp_rr(&c->a, A64_SCRATCH1, A64_SCRATCH0);
    _PyJitAsm_InvalidateCache(&c->a);

    if (_PyJitCodegen_CanFuseCmp(c, k) || _PyJitCodegen_CanFuseSameBool(c, k)) {
        c->fuse_want = _PyJIT_NO_REF;
        c->fused_value = k;
        c->fused_cc = A64_CC_EQ;
        return 1;
    }
    int dst = def_reg(c, k);
    a64_cset(&c->a, dst, A64_CC_EQ);
    def_done(c, k, dst);
    return 1;
}

#ifndef Py_GIL_DISABLED
static int
lower_call_dict_readable_unlocked(_PyJitCodegen *c, _PyJitRef k)
{
    int dst = def_reg(c, k);
    a64_mov_imm(&c->a, dst, 1);
    def_done(c, k, dst);
    return 1;
}

static int
lower_call_pair_idle(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    static_assert(SIZEOF_VOID_P > 4,
                  "inline PairIdle assumes 64-bit PyObject ob_refcnt");
    static_assert(sizeof(((PyObject *)0)->ob_refcnt) == 4,
                  "inline PairIdle assumes 4-byte ob_refcnt");

    const _PyJitRef *args = _PyJitIR_Operands(c->ir, ins);
    load_into(c, A64_SCRATCH0, args[0]);
    a64_load(&c->a, A64_SCRATCH0, A64_SCRATCH0,
             (int32_t)offsetof(PyObject, ob_refcnt), 4, 0);
    a64_cmp_imm(&c->a, A64_SCRATCH0, 1);
    _PyJitAsm_InvalidateCache(&c->a);

    if (_PyJitCodegen_CanFuseCmp(c, k) || _PyJitCodegen_CanFuseSameBool(c, k)) {
        c->fuse_want = _PyJIT_NO_REF;
        c->fused_value = k;
        c->fused_cc = A64_CC_EQ;
        return 1;
    }
    int dst = def_reg(c, k);
    a64_cset(&c->a, dst, A64_CC_EQ);
    def_done(c, k, dst);
    return 1;
}

static int
lower_call_exact_range_iter(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    static_assert(Py_TAG_REFCNT == 1,
                  "inline ExactRangeIter assumes Py_TAG_REFCNT == 1");
    static_assert(Py_PTR_LIMIT == ((uintptr_t)1 << 48),
                  "inline ExactRangeIter assumes Py_PTR_LIMIT == 1 << 48");
    static_assert(sizeof(((PyObject *)0)->ob_type) == 8,
                  "inline ExactRangeIter assumes 8-byte ob_type");

    /* Exact PyValue_IsObject(v): v > 2 && v < Py_PTR_LIMIT && (v & 2) == 0.
     * Every short-circuit branch leaves Z == 0 so A64_CC_EQ is false. */
    const _PyJitRef *args = _PyJitIR_Operands(c->ir, ins);
    load_into(c, A64_SCRATCH0, args[0]);
    a64_lsr_imm(&c->a, A64_SCRATCH1, A64_SCRATCH0, 48);
    a64_cmp_imm(&c->a, A64_SCRATCH1, 0);
    uint32_t not_obj_hi = a64_b_cond_fwd(&c->a, A64_CC_NE);
    a64_and_imm(&c->a, A64_SCRATCH1, A64_SCRATCH0, 2);
    a64_cmp_imm(&c->a, A64_SCRATCH1, 0);
    uint32_t not_obj_bit1 = a64_b_cond_fwd(&c->a, A64_CC_NE);
    a64_and_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, ~(uint64_t)Py_TAG_REFCNT);
    a64_cmp_imm(&c->a, A64_SCRATCH0, 1);
    uint32_t not_obj_null = a64_b_cond_fwd(&c->a, A64_CC_CC);
    a64_load(&c->a, A64_SCRATCH0, A64_SCRATCH0,
             (int32_t)offsetof(PyObject, ob_type), 8, 0);
    a64_mov_imm(&c->a, A64_SCRATCH1, (int64_t)(uintptr_t)&PyRangeIter_Type);
    a64_cmp_rr(&c->a, A64_SCRATCH0, A64_SCRATCH1);
    a64_patch_fwd(&c->a, not_obj_hi);
    a64_patch_fwd(&c->a, not_obj_bit1);
    a64_patch_fwd(&c->a, not_obj_null);
    _PyJitAsm_InvalidateCache(&c->a);

    if (_PyJitCodegen_CanFuseCmp(c, k) || _PyJitCodegen_CanFuseSameBool(c, k)) {
        c->fuse_want = _PyJIT_NO_REF;
        c->fused_value = k;
        c->fused_cc = A64_CC_EQ;
        return 1;
    }
    int dst = def_reg(c, k);
    a64_cset(&c->a, dst, A64_CC_EQ);
    def_done(c, k, dst);
    return 1;
}

static int
lower_call_val_from_object(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    static_assert(SIZEOF_VOID_P > 4,
                  "inline val.FromObject assumes 64-bit PyObject ob_refcnt");
    static_assert(Py_TAG_REFCNT == 1,
                  "inline val.FromObject assumes Py_TAG_REFCNT == 1");
    static_assert(sizeof(((PyObject *)0)->ob_refcnt) == 4,
                  "inline val.FromObject assumes 4-byte ob_refcnt");
    static_assert(sizeof(((PyObject *)0)->ob_type) == 8,
                  "inline val.FromObject assumes 8-byte ob_type");

    const _PyJitRef *args = _PyJitIR_Operands(c->ir, ins);
    int dst = (c->cur[k].where == _PyJIT_LOC_GPR) ? c->cur[k].reg : A64_X0;
    JitLabel ret_s0 = _PyJitAsm_NewLabel(&c->a);
    JitLabel slow_call = _PyJitAsm_NewLabel(&c->a);
    JitLabel done = _PyJitAsm_NewLabel(&c->a);

    load_into(c, A64_SCRATCH0, args[0]);
    a64_cbz_label(&c->a, A64_SCRATCH0, ret_s0);
    a64_load(&c->a, A64_SCRATCH1, A64_SCRATCH0,
             (int32_t)offsetof(PyObject, ob_type), 8, 0);
    a64_mov_imm(&c->a, A64_X0, (int64_t)(uintptr_t)&PyLong_Type);
    a64_cmp_rr(&c->a, A64_SCRATCH1, A64_X0);
    a64_b_cond(&c->a, A64_CC_EQ, slow_call);
    a64_mov_imm(&c->a, A64_X0, (int64_t)(uintptr_t)&PyFloat_Type);
    a64_cmp_rr(&c->a, A64_SCRATCH1, A64_X0);
    a64_b_cond(&c->a, A64_CC_EQ, slow_call);

    /* Non-int, non-float pointer borrow: tag bit 0 iff (int32_t)ob_refcnt < 0. */
    a64_load(&c->a, A64_SCRATCH1, A64_SCRATCH0,
             (int32_t)offsetof(PyObject, ob_refcnt), 4, 0);
    a64_lsr_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, 31);
    a64_orr_rr(&c->a, A64_SCRATCH0, A64_SCRATCH0, A64_SCRATCH1);

    _PyJitAsm_BindLabel(&c->a, ret_s0);
    a64_mov_rr(&c->a, dst, A64_SCRATCH0);
    a64_b(&c->a, done);

    _PyJitAsm_BindLabel(&c->a, slow_call);
    a64_mov_rr(&c->a, A64_X0, A64_SCRATCH0);
    _PyJitTarget_CallDirectOrIndirect(c, _PyJit_Ops[ins->op].call);
    if (dst != A64_X0) {
        a64_mov_rr(&c->a, dst, A64_X0);
    }

    _PyJitAsm_BindLabel(&c->a, done);
    if (c->cur[k].where != _PyJIT_LOC_GPR) {
        _PyJitTarget_Move(c, c->cur[k], _PyJitLoc_Reg(_PyJIT_GPR, dst),
                            _PyJIT_GPR);
    }
    _PyJitCodegen_Define(c, k);
    _PyJitAsm_InvalidateCache(&c->a);
    return 1;
}
#endif  /* !Py_GIL_DISABLED */

int
_PyJitTarget_TryLowerCall(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins,
                          _PyJitInlineCallKind kind)
{
    switch (kind) {
        case _PyJIT_INLINE_CALL_ITER_BY_INDEX:
            return lower_call_iter_by_index(c, k, ins);
        case _PyJIT_INLINE_CALL_ITER_SELF:
            return lower_call_iter_self(c, k, ins);
#ifdef _Py_COMPACT_ASCII_OBJECT
        case _PyJIT_INLINE_CALL_UNICODE_ASCII_CHAR:
            return lower_call_unicode_ascii_char(c, k, ins);
        case _PyJIT_INLINE_CALL_EQUAL_STRINGS:
            return lower_call_equal_strings(c, k, ins);
#endif
#ifndef Py_GIL_DISABLED
        case _PyJIT_INLINE_CALL_DICT_READABLE_UNLOCKED:
            return lower_call_dict_readable_unlocked(c, k);
        case _PyJIT_INLINE_CALL_PAIR_IDLE:
            return lower_call_pair_idle(c, k, ins);
        case _PyJIT_INLINE_CALL_EXACT_RANGE_ITER:
            return lower_call_exact_range_iter(c, k, ins);
        case _PyJIT_INLINE_CALL_VAL_FROM_OBJECT:
            return lower_call_val_from_object(c, k, ins);
#endif
        default:
            return 0;
    }
}

void
_PyJitTarget_Lower(_PyJitCodegen *c, _PyJitRef k)
{
    const _PyJitIns *ins = &c->ir->ins[k];
    if (_PyJitTarget_Rows[ins->op].lower == NULL) {
        _PyTRACE_FAIL(c, "%%%u: %s has no machine lowering", k,
                      _PyJit_Ops[ins->op].name);
    }
    if (c->a.target_cache.const_ctx != c->ir) {
        c->a.target_cache.has_const_base = 0;
        c->a.target_cache.const_ctx = c->ir;
    }
    A64ConstCacheCheck snap = a64_snapshot_const_cache(c);
    _PyJitTarget_Rows[ins->op].lower(c, k, ins);
    a64_verify_const_cache(c, snap);
}

#endif  /* _PY_JIT_SUPPORTED */
