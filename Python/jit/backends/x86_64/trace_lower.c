/*
 * x86-64 instruction selection for shared SSA MACHINE ops, deferred cold-close
 * stubs (_PyJitTarget_ColdClose), and direct CValue helper calls over asm.h
 * and masm.h.
 *
 * Every lowering writes only its assigned destination register, target scratch
 * registers (R10, R11, XMM14, XMM15), and the clobber set declared in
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
#include "pycore_list.h"            // _PyList_ReserveOne()
#include "pycore_lock.h"            // PyMutex
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "pycore_pythonrun.h"       // _PyOS_STACK_MARGIN_BYTES
#include "pycore_rop_metadata.h"    // ROP_RELATION_EQ, ROP_RELATION_NE
#include "pycore_runtime.h"         // _PyRuntime
#include "pycore_tstate.h"          // _PyThreadStateImpl
#include "jit_trace_target.h"
#include "jit_facts.h"
#include "jit_target.h"
#include "pycore_unicodeobject.h"   // _PyUnicode_Equal()
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "masm.h"

/* The C stack a residual call needs before it starts: the margin that
   _Py_ReachedRecursionLimitWithMargin() counts in, four times over */
#define RESIDUAL_STACK (4 * (int32_t)_PyOS_STACK_MARGIN_BYTES)

/* Signatures of the count/dealloc helpers the lowerings call (jit_trace_target.h) */
/* int _PyTrace_Dealloc(PyObject *op) */
static const _PyTraceCSig DEALLOC_SIG = {1, 1, {_PyTRACE_CS_INT(4, 1)}, {_PyTRACE_CS_PTR}};

/* ---- Shared lowering helpers ---- */

static int const_imm32(_PyJitCodegen *c, _PyJitRef v, int32_t *out);
static uint32_t next_non_const(const _PyJitIR *ir, uint32_t p);
static int has_hold_between(const _PyJitCodegen *c, uint32_t p, uint32_t k);
static int is_folded_load_cmp(const _PyJitCodegen *c, _PyJitRef p,
                              int *cc_out, int32_t *imm_out);
static void lower_folded_load_cmp(_PyJitCodegen *c, _PyJitRef k,
                                  _PyJitRef load_ref, int cc, int32_t imm);
#ifdef _Py_NO_GC_HEAD
static void emit_list_maintain_tracking(_PyJitCodegen *c, _PyJitRef list_ref, _PyJitRef item_ref);
#endif

static int
can_fuse_samebool(_PyJitCodegen *c, _PyJitRef k)
{
    const _PyJitIR *ir = c->ir;
    if (c->uses == NULL || c->uses[k] != 1 || c->end[k] >= ir->nins) {
        return 0;
    }
    uint32_t nxt = next_non_const(ir, k);
    if (nxt != c->end[k] || nxt >= ir->nins || has_hold_between(c, k, nxt)) {
        return 0;
    }
    return _PyJitCodegen_MatchBoolConstCmp(ir, &ir->ins[nxt], k, NULL);
}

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
    int cc = neg ? x64_negate_cc(c->fused_cc) : c->fused_cc;
    c->fused_value = _PyJIT_NO_REF;
    test_done(c, k, cc);
    return 1;
}

/* The end of a test that leaves cc set: the flags for the guard, CFG branch,
 * or SameBool(cmp, 0/1) that follows, if it is the test's only use, else a Bool */
static void
test_done(_PyJitCodegen *c, _PyJitRef k, int cc)
{
    assert(_PyJit_Machine[c->ir->ins[k].op].flags & _PyJIT_CON_FUSES);
    if (_PyJitCodegen_CanFuseCmp(c, k) || can_fuse_samebool(c, k)) {
        c->fuse_want = _PyJIT_NO_REF;
        c->fused_value = k;
        c->fused_cc = cc;
        return;
    }
    int dst = def_reg(c, k);
    x64_setcc(&c->a, cc, dst);
    def_done(c, k, dst);
}

/* Record a deferred out-of-line _PyJIT_COLD_CALL1 stub calling int (*fn)(void *)
 * with arg_reg, branching to fail_label (>= 0) on non-zero return, and rejoining
 * at done on zero return (or unconditionally when fail_label < 0). */
static void
trace_push_cold_call1(_PyJitCodegen *c, int cold, int done, int arg_reg,
                      const void *fn, int fail_label)
{
    if (_PyJitAsm_Grow(&c->a, (void **)&c->colds, &c->colds_cap, c->ncolds,
                       sizeof(_PyJitColdClose)) == 0) {
        c->colds[c->ncolds++] = (_PyJitColdClose){
            .label = cold,
            .back = done,
            .reg = (uint8_t)arg_reg,
            .kind = _PyJIT_COLD_CALL1,
            .exit = fail_label,
            .nodrain = 0,
            .safe_dealloc = 0,
            .typed_hint = 0,
            .ip_word = -1,
            .fn = fn,
        };
    }
}

/* Whether a cold-call boolean op k is consumed solely by the immediately
 * following trace.Guard (so the hot path needs zero guard branch and the OOM /
 * error branch is hoisted directly into the .cold stub). */
static int
can_fuse_cold_guard(const _PyJitCodegen *c, _PyJitRef k)
{
    if (_PyTrace_IsStress(c->stress) || !c->linear_fuse ||
        c->uses == NULL || c->uses[k] != 1) {
        return 0;
    }
    const _PyJitIR *ir = c->ir;
    return (uint32_t)k + 1 < ir->nins &&
           ir->ins[k + 1].op == _PyJIT_OP_trace_Guard &&
           _PyJitV_trace_Guard_of(ir, k + 1).cond == k;
}

static void
cold_call1_finish(_PyJitCodegen *c, _PyJitRef k, int cold, int done,
                  int arg_reg, const void *fn)
{
    if (can_fuse_cold_guard(c, k)) {
        trace_push_cold_call1(c, cold, done, arg_reg, fn, -1);
        c->fuse_want = _PyJIT_NO_REF;
        c->fused_value = k;
        c->fused_cc = -1;
        return;
    }
    int fail = _PyJitAsm_Label(&c->a);
    int after = _PyJitAsm_Label(&c->a);
    trace_push_cold_call1(c, cold, done, arg_reg, fn, fail);
    int dst = def_reg(c, k);
    x64_mov_imm(&c->a, dst, 1);
    x64_jmp(&c->a, after);
    _PyJitAsm_Bind(&c->a, fail);
    x64_xor_rr(&c->a, dst, dst);
    _PyJitAsm_Bind(&c->a, after);
    def_done(c, k, dst);
}

static int
const_imm32(_PyJitCodegen *c, _PyJitRef v, int32_t *out)
{
    if (!is_const(c, v)) {
        return 0;
    }
    int64_t imm = _PyJitV_trace_Const_of(c->ir, v).value;
    if (imm != (int32_t)imm) {
        return 0;
    }
    *out = (int32_t)imm;
    return 1;
}

/* dst = GPR value a: its register's, its slot's or its constant */
static void
load_into(_PyJitCodegen *c, int dst, _PyJitRef a)
{
    int r = use_gpr(c, a, dst);
    x64_mov_rr(&c->a, dst, r);
}

/* dst OP= b for a two-operand ALU op: b as an immediate, from its register,
 * or from its slot in place */
static void
alu_operand(_PyJitCodegen *c, X64AluOp op, int dst, _PyJitRef b)
{
    int32_t imm;
    if (op != X64_ALU_IMUL && const_imm32(c, b, &imm)) {
        x64_alu_imm_op(&c->a, op, dst, imm);
        return;
    }
    _PyJitLoc l = c->cur[b];
    if (l.where == _PyJIT_LOC_SPILL) {
        x64_alu_rm_mem(&c->a, op, dst, RSP, _PyJitCodegen_SpillDisp(c, l.spill));
        return;
    }
    int rb = use_gpr(c, b, R11);
    x64_alu_rr(&c->a, op, dst, rb);
}

/* dst = a OP b for the ALU ops.  dst is not b's register: a result takes
 * only operand 0's (reuse). */
static void
alu(_PyJitCodegen *c, _PyJitRef k, _PyJitRef a, _PyJitRef b, X64AluOp op)
{
    int dst = def_reg(c, k);
    load_into(c, dst, a);
    alu_operand(c, op, dst, b);
    def_done(c, k, dst);
}

static void
shift(_PyJitCodegen *c, _PyJitRef k, _PyJitRef a, _PyJitRef b, X64ShiftOp op)
{
    int32_t imm;
    int dst = def_reg(c, k);
    if (const_imm32(c, b, &imm)) {
        load_into(c, dst, a);
        x64_shift_imm_op(&c->a, op, dst, imm & 63);
        def_done(c, k, dst);
        return;
    }
    /* The count goes through cl, which the op clobbers (its row): no value
     * that lives across the op is in rcx, and the result is written last.
     * Shift dst directly when it does not alias RCX or b. */
    _PyJitLoc la = c->cur[a];
    _PyJitLoc lb = c->cur[b];
    if (dst != RCX &&
        !(la.where == _PyJIT_LOC_GPR && la.reg == RCX) &&
        !(lb.where == _PyJIT_LOC_GPR && lb.reg == dst)) {
        load_into(c, dst, a);
        x64_mov_rr(&c->a, RCX, use_gpr(c, b, R11));
        x64_shift_cl_op(&c->a, op, dst);
        def_done(c, k, dst);
        return;
    }
    x64_mov_rr(&c->a, R10, use_gpr(c, a, R10));
    x64_mov_rr(&c->a, RCX, use_gpr(c, b, R11));
    x64_shift_cl_op(&c->a, op, R10);
    x64_mov_rr(&c->a, dst, R10);
    def_done(c, k, dst);
}

/* True if p is a single-use arith.And(x, imm32) consumed immediately by an
 * arith.Eq/Ne(p, 0), which lowers directly to a single `test x, imm`. */
static int
is_folded_and_zero_test(_PyJitCodegen *c, _PyJitRef p)
{
    const _PyJitIR *ir = c->ir;
    if (c->uses == NULL || p >= ir->nins ||
        ir->ins[p].op != _PyJIT_OP_arith_And ||
        c->uses[p] != 1 || c->end[p] >= ir->nins) {
        return 0;
    }
    _PyJitV_arith_And va = _PyJitV_arith_And_of(ir, p);
    int32_t imm;
    if (!const_imm32(c, va.b, &imm)) {
        return 0;
    }
    uint32_t k = next_non_const(ir, p);
    if (k != c->end[p] || k >= ir->nins || has_hold_between(c, p, k)) {
        return 0;
    }
    uint16_t kop = ir->ins[k].op;
    if (kop != _PyJIT_OP_arith_Eq && kop != _PyJIT_OP_arith_Ne) {
        return 0;
    }
    _PyJitRef ka = (kop == _PyJIT_OP_arith_Eq)
        ? _PyJitV_arith_Eq_of(ir, (_PyJitRef)k).a
        : _PyJitV_arith_Ne_of(ir, (_PyJitRef)k).a;
    _PyJitRef kb = (kop == _PyJIT_OP_arith_Eq)
        ? _PyJitV_arith_Eq_of(ir, (_PyJitRef)k).b
        : _PyJitV_arith_Ne_of(ir, (_PyJitRef)k).b;
    int32_t zero;
    return (ka == p && const_imm32(c, kb, &zero) && zero == 0) ||
           (kb == p && const_imm32(c, ka, &zero) && zero == 0);
}

static void
compare(_PyJitCodegen *c, _PyJitRef k, _PyJitRef a, _PyJitRef b, int cc)
{
    int mem_cc = 0;
    int32_t mem_imm = 0;
    if (is_folded_load_cmp(c, a, &mem_cc, &mem_imm)) {
        lower_folded_load_cmp(c, k, a, mem_cc, mem_imm);
        return;
    }
    if (is_folded_load_cmp(c, b, &mem_cc, &mem_imm)) {
        lower_folded_load_cmp(c, k, b, mem_cc, mem_imm);
        return;
    }
    int32_t imm, imm_b;
    if (const_imm32(c, a, &imm) && !const_imm32(c, b, &imm_b)) {
        _PyJitRef tmp = a;
        a = b;
        b = tmp;
        cc = x64_reverse_cc(cc);
    }
    if (const_imm32(c, b, &imm) && imm == 0) {
        if ((cc == CC_E || cc == CC_NE) && is_folded_and_zero_test(c, a)) {
            _PyJitV_arith_And va = _PyJitV_arith_And_of(c->ir, a);
            int32_t mask = 0;
            (void)const_imm32(c, va.b, &mask);
            int ra = use_gpr(c, va.a, R10);
            x64_test_imm32(&c->a, ra, mask);
            test_done(c, k, cc);
            return;
        }
        int ra = use_gpr(c, a, R10);
        x64_test_rr(&c->a, ra, ra);
        test_done(c, k, cc);
        return;
    }
    /* Load a into R10 (not R11) when spilled/constant so alu_operand can
     * freely use R11 for b without an intermediate mov r10, r11 copy. */
    int ra = use_gpr(c, a, R10);
    alu_operand(c, X64_ALU_CMP, ra, b);
    test_done(c, k, cc);
}

/* ---- Memory and counts ---- */

/* The address of a field op's operand: [base + index * scale + disp] */
typedef struct {
    int base, index, scale;
    int32_t disp;
    int width, is_signed;
} address;

static uint32_t
next_non_const(const _PyJitIR *ir, uint32_t p)
{
    uint32_t j = p + 1;
    while (j < ir->nins && ir->ins[j].op == _PyJIT_OP_trace_Const) {
        j++;
    }
    return j;
}

static int
has_hold_between(const _PyJitCodegen *c, uint32_t p, uint32_t k)
{
    if (c->nholds == 0) {
        return 0;
    }
    for (uint32_t i = 0; i < c->nholds; i++) {
        const _PyJitHold *h = &c->holds[i];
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
is_mem_consumer_of(const _PyJitCodegen *c, _PyJitRef p, uint32_t k,
                   int64_t extra_disp)
{
    const _PyJitIR *ir = c->ir;
    if (k >= ir->nins) {
        return 0;
    }
    _PyJitMemAccess ma;
    if (!_PyJitIR_MemAccess(ir, (_PyJitRef)k, &ma)) {
        return 0;
    }
    if (ma.base != p || ma.index != _PyJIT_NO_REF || ma.value == p) {
        return 0;
    }
    if (ma.kind == _PyJIT_MEMKIND_FIELD &&
        _PyJit_Fields[ma.field].shape == _PyJIT_SHAPE_POINTED) {
        return 0;
    }
    int64_t total = ma.offset + extra_disp;
    return total >= INT32_MIN && total <= INT32_MAX;
}

/* True if p is a single-use obj.LoadField of an inline member address folded
 * directly into the immediately following field op. */
static int
is_folded_inline_member(const _PyJitCodegen *c, _PyJitRef p)
{
    const _PyJitIR *ir = c->ir;
    if (c->uses == NULL || p >= ir->nins ||
        ir->ins[p].op != _PyJIT_OP_obj_LoadField ||
        c->uses[p] != 1 || c->end[p] >= ir->nins) {
        return 0;
    }
    _PyTraceAccess acc = _PyJitIR_Access(ir, p);
    const _PyJitFieldInfo *f = &_PyJit_Fields[acc.field];
    if (f->shape != _PyJIT_SHAPE_INLINE || acc.index != _PyJIT_NO_REF || acc.at >= 0) {
        return 0;
    }
    uint32_t k = next_non_const(ir, p);
    if (k != c->end[p] || has_hold_between(c, p, k)) {
        return 0;
    }
    return is_mem_consumer_of(c, p, k, (int64_t)f->offset);
}

/* True if p is a single-use arith.Add/Sub(x, imm) whose sole consumer is a
 * folded obj.AddressAt(obj, p) feeding a field op (e.g. GetAttr.Shape). */
static int
is_folded_addr_offset_alu(_PyJitCodegen *c, _PyJitRef p, int64_t *delta_out)
{
    const _PyJitIR *ir = c->ir;
    if (c->uses == NULL || p >= ir->nins || c->uses[p] != 1 || c->end[p] >= ir->nins) {
        return 0;
    }
    uint16_t op = ir->ins[p].op;
    if (op != _PyJIT_OP_arith_Add && op != _PyJIT_OP_arith_Sub) {
        return 0;
    }
    _PyJitRef b = (op == _PyJIT_OP_arith_Add)
        ? _PyJitV_arith_Add_of(ir, p).b
        : _PyJitV_arith_Sub_of(ir, p).b;
    int32_t imm;
    if (!const_imm32(c, b, &imm)) {
        return 0;
    }
    int64_t delta = (op == _PyJIT_OP_arith_Sub) ? -(int64_t)imm : (int64_t)imm;
    uint32_t p2 = next_non_const(ir, p);
    if (p2 != c->end[p] || p2 >= ir->nins ||
        ir->ins[p2].op != _PyJIT_OP_obj_AddressAt ||
        c->uses[p2] != 1 || c->end[p2] >= ir->nins) {
        return 0;
    }
    _PyJitV_obj_AddressAt v2 = _PyJitV_obj_AddressAt_of(ir, (_PyJitRef)p2);
    if (v2.offset != p || v2.obj == p) {
        return 0;
    }
    uint32_t k = next_non_const(ir, p2);
    if (k != c->end[p2] || has_hold_between(c, p, k)) {
        return 0;
    }
    if (!is_mem_consumer_of(c, (_PyJitRef)p2, k, delta)) {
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
is_folded_address_at(_PyJitCodegen *c, _PyJitRef p)
{
    const _PyJitIR *ir = c->ir;
    if (c->uses == NULL || p >= ir->nins ||
        ir->ins[p].op != _PyJIT_OP_obj_AddressAt ||
        c->uses[p] != 1 || c->end[p] >= ir->nins) {
        return 0;
    }
    _PyJitV_obj_AddressAt v = _PyJitV_obj_AddressAt_of(ir, p);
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
    if (is_mem_consumer_of(c, p, k, extra)) {
        return 1;
    }
    /* Two-level chain: AddressAt(base, off1) -> AddressAt(prev, imm2) -> Field/Mem */
    if (k < ir->nins && ir->ins[k].op == _PyJIT_OP_obj_AddressAt &&
        c->uses[k] == 1 && c->end[k] < ir->nins) {
        _PyJitV_obj_AddressAt v2 = _PyJitV_obj_AddressAt_of(ir, (_PyJitRef)k);
        int32_t imm2;
        if (v2.obj == p && v2.offset != p && const_imm32(c, v2.offset, &imm2)) {
            uint32_t k2 = next_non_const(ir, k);
            if (k2 == c->end[k] && !has_hold_between(c, p, k2) &&
                is_mem_consumer_of(c, (_PyJitRef)k, k2, extra + (int64_t)imm2)) {
                return 1;
            }
        }
    }
    return 0;
}

static int
load_const_base_r10(_PyJitCodegen *c, uint64_t addr, int32_t *disp_io)
{
    if (c->a.target_cache.has_const_base && c->a.target_cache.const_ctx == c->ir) {
        int64_t sdiff = (int64_t)(addr - c->a.target_cache.const_base);
        if (sdiff >= INT32_MIN && sdiff <= INT32_MAX) {
            int64_t total = sdiff + (int64_t)*disp_io;
            if (total >= INT32_MIN && total <= INT32_MAX) {
                *disp_io = (int32_t)total;
                return R10;
            }
        }
    }
    x64_mov_imm(&c->a, R10, (int64_t)addr);
    c->a.target_cache.const_base = addr;
    c->a.target_cache.const_ctx = c->ir;
    c->a.target_cache.has_const_base = 1;
    return R10;
}

/* Fold single-use AddressAt / inline-member LoadField / Add|Sub chains
 * directly into [base + index*scale + disp]. */
static void
fold_addr_base(_PyJitCodegen *c, _PyJitRef *base_io, _PyJitRef *idx_io,
               int *scale_io, int32_t *disp_io)
{
    const _PyJitIR *ir = c->ir;
    _PyJitRef base_ref = *base_io;
    if (is_folded_inline_member(c, base_ref)) {
        _PyTraceAccess inner = _PyJitIR_Access(ir, base_ref);
        *disp_io += _PyJit_Fields[inner.field].offset;
        *base_io = inner.obj;
    }
    else if (is_folded_address_at(c, base_ref)) {
        _PyJitV_obj_AddressAt v = _PyJitV_obj_AddressAt_of(ir, base_ref);
        int32_t imm;
        if (const_imm32(c, v.offset, &imm)) {
            *disp_io += imm;
            base_ref = v.obj;
            /* Unwrap an inner folded AddressAt if present (2-level chain). */
            if (is_folded_address_at(c, base_ref)) {
                _PyJitV_obj_AddressAt v1 = _PyJitV_obj_AddressAt_of(ir, base_ref);
                int32_t imm1;
                if (const_imm32(c, v1.offset, &imm1)) {
                    *disp_io += imm1;
                    base_ref = v1.obj;
                }
                else {
                    base_ref = v1.obj;
                    *idx_io = v1.offset;
                    *scale_io = 1;
                }
            }
            *base_io = base_ref;
        }
        else {
            int64_t alu_delta = 0;
            if (is_folded_addr_offset_alu(c, v.offset, &alu_delta)) {
                *disp_io += (int32_t)alu_delta;
                uint16_t aop = ir->ins[v.offset].op;
                *idx_io = (aop == _PyJIT_OP_arith_Add)
                    ? _PyJitV_arith_Add_of(ir, v.offset).a
                    : _PyJitV_arith_Sub_of(ir, v.offset).a;
            }
            else {
                *idx_io = v.offset;
            }
            *base_io = v.obj;
            *scale_io = 1;
        }
    }
}

/* Fold a constant array/field element index directly into *disp_io when
 * (disp + idx * scale) does not overflow and fits in a signed 32-bit
 * displacement, avoiding scratch-register materialization and SIB addressing. */
static int
try_fold_const_index(_PyJitCodegen *c, _PyJitRef idx_ref, int scale,
                     int32_t *disp_io)
{
    if (idx_ref == _PyJIT_NO_REF || !is_const(c, idx_ref)) {
        return 0;
    }
    int64_t idx = _PyJitV_trace_Const_of(c->ir, idx_ref).value;
    int64_t scaled = 0;
    int64_t total = 0;
    if (__builtin_mul_overflow(idx, (int64_t)scale, &scaled) ||
        __builtin_add_overflow((int64_t)*disp_io, scaled, &total) ||
        total < INT32_MIN || total > INT32_MAX)
    {
        return 0;
    }
    *disp_io = (int32_t)total;
    return 1;
}

/* The address of the memory access a; a pointed array's pointer is loaded
 * into r10.  Uses r10 for the object (reusing R10's cached constant base
 * when within signed 32-bit displacement) and r11 for the index when spilled. */
static address
field_address(_PyJitCodegen *c, const _PyTraceAccess *access, int *member)
{
    const _PyJitIR *ir = c->ir;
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

    _PyJitRef base_ref = access->obj;
    _PyJitRef idx_ref = indexed ? access->index : _PyJIT_NO_REF;
    int scale = indexed ? f->size : 1;

    if (!indexed && f->shape != _PyJIT_SHAPE_POINTED) {
        fold_addr_base(c, &base_ref, &idx_ref, &scale, &disp);
    }

    int base;
    if (is_const(c, base_ref)) {
        uint64_t addr = (uint64_t)_PyJitV_trace_Const_of(ir, base_ref).value;
        int creg = _PyJitCodegen_LoopConstReg(c, addr);
        if (creg >= 0) {
            base = creg;
        }
        else {
            base = load_const_base_r10(c, addr, &disp);
        }
    }
    else {
        base = use_gpr(c, base_ref, R10);
    }

    address a = {base, NO_INDEX, scale, disp, width, is_signed};
    if (f->shape == _PyJIT_SHAPE_POINTED && !*member) {
        /* Use disp (not f->offset) because load_const_base_r10 may have
         * folded (addr - const_base) into disp when reusing a cached R10. */
        x64_load(&c->a, R10, base, NO_INDEX, 1, disp, 8, 0);
        a.base = R10;
        a.disp = indexed ? 0 : (int32_t)(access->at * f->size);
    }
    if (idx_ref != _PyJIT_NO_REF) {
        if (try_fold_const_index(c, idx_ref, a.scale, &a.disp)) {
            a.scale = 1;
        }
        else {
            a.index = use_gpr(c, idx_ref, R11);
        }
    }
    return a;
}

static address
raw_mem_address(_PyJitCodegen *c, _PyJitRef base_ref, int64_t offset, int width)
{
    const _PyJitIR *ir = c->ir;
    int32_t disp = (int32_t)offset;
    _PyJitRef idx_ref = _PyJIT_NO_REF;
    int scale = 1;
    fold_addr_base(c, &base_ref, &idx_ref, &scale, &disp);

    int base;
    if (is_const(c, base_ref)) {
        uint64_t addr = (uint64_t)_PyJitV_trace_Const_of(ir, base_ref).value;
        int creg = _PyJitCodegen_LoopConstReg(c, addr);
        if (creg >= 0) {
            base = creg;
        }
        else {
            base = load_const_base_r10(c, addr, &disp);
        }
    }
    else {
        base = use_gpr(c, base_ref, R10);
    }
    address a = {base, NO_INDEX, scale, disp, width, 0};
    if (idx_ref != _PyJIT_NO_REF) {
        if (try_fold_const_index(c, idx_ref, a.scale, &a.disp)) {
            a.scale = 1;
        }
        else {
            a.index = use_gpr(c, idx_ref, R11);
        }
    }
    return a;
}

static int
is_folded_load_cmp(const _PyJitCodegen *c, _PyJitRef p,
                   int *cc_out, int32_t *imm_out)
{
    const _PyJitIR *ir = c->ir;
    if (c->uses == NULL || p >= ir->nins || c->uses[p] != 1 ||
        c->end[p] >= ir->nins || ir->ins[p].rep == _PyJIT_REP_F64)
    {
        return 0;
    }
    uint16_t op = ir->ins[p].op;
    int width = 0;
    int is_signed = 0;
    if (op == _PyJIT_OP_obj_LoadField) {
        _PyTraceAccess acc = _PyJitIR_Access(ir, p);
        const _PyJitFieldInfo *f = &_PyJit_Fields[acc.field];
        if (f->shape != _PyJIT_SHAPE_SCALAR &&
            acc.index == _PyJIT_NO_REF && acc.at < 0)
        {
            return 0;
        }
        /* Method JIT intercepts pinned Frame.slots loads before trace_lower. */
        if (acc.field == _PyJIT_FIELD_Frame_slots) {
            return 0;
        }
        width = f->size;
        is_signed = f->is_signed;
    }
    else if (_PyJitOp_IsRawMem(op) && _PyJitOp_IsLoad(op)) {
        width = _PyJitOp_MemWidth(op);
        is_signed = 0;
    }
    else {
        return 0;
    }
    if (width != 1 && width != 2 && width != 4 && width != 8) {
        return 0;
    }
    uint32_t k = next_non_const(ir, p);
    if (k != c->end[p] || k >= ir->nins || has_hold_between(c, p, k)) {
        return 0;
    }
    /* On x86-64 (Intel & AMD), cmp [mem], imm cannot macro-fuse with a
     * following jcc and consumes extra op-cache entries when both disp and
     * imm are present.  Keep the macro-fusable load + cmp/test + jcc sequence
     * when p already has a GPR and k feeds a guard or block-end branch; fold
     * when p would spill (eliminating stack spill traffic) or when k is not
     * branch-fused (setcc path).  Uses only immutable IR and c->loc[p] so
     * producer (p) and consumer (k) always agree. */
    int likely_branch_fused =
        (k + 1 == ir->nins) ||
        (k + 1 < ir->nins && ir->ins[k + 1].op == _PyJIT_OP_trace_Guard &&
         _PyJitV_trace_Guard_of(ir, k + 1).cond == k);
    if (c->loc != NULL && c->loc[p].where != _PyJIT_LOC_SPILL &&
        likely_branch_fused)
    {
        return 0;
    }
    _PyJitRef ka, kb;
    int cc;
    switch (ir->ins[k].op) {
        case _PyJIT_OP_arith_Eq:
            ka = _PyJitV_arith_Eq_of(ir, (_PyJitRef)k).a;
            kb = _PyJitV_arith_Eq_of(ir, (_PyJitRef)k).b;
            cc = CC_E;
            break;
        case _PyJIT_OP_arith_Ne:
            ka = _PyJitV_arith_Ne_of(ir, (_PyJitRef)k).a;
            kb = _PyJitV_arith_Ne_of(ir, (_PyJitRef)k).b;
            cc = CC_NE;
            break;
        case _PyJIT_OP_arith_Lt:
            ka = _PyJitV_arith_Lt_of(ir, (_PyJitRef)k).a;
            kb = _PyJitV_arith_Lt_of(ir, (_PyJitRef)k).b;
            cc = CC_L;
            break;
        case _PyJIT_OP_arith_Le:
            ka = _PyJitV_arith_Le_of(ir, (_PyJitRef)k).a;
            kb = _PyJitV_arith_Le_of(ir, (_PyJitRef)k).b;
            cc = CC_LE;
            break;
        case _PyJIT_OP_arith_LtU:
            ka = _PyJitV_arith_LtU_of(ir, (_PyJitRef)k).a;
            kb = _PyJitV_arith_LtU_of(ir, (_PyJitRef)k).b;
            cc = CC_B;
            break;
        default:
            return 0;
    }
    _PyJitRef other;
    if (ka == p && kb != p) {
        other = kb;
    }
    else if (kb == p && ka != p) {
        other = ka;
        cc = x64_reverse_cc(cc);
    }
    else {
        return 0;
    }
    if (ir->ins[other].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    int64_t imm64 = _PyJitV_trace_Const_of(ir, other).value;
    int is_signed_cc = (cc == CC_L || cc == CC_LE || cc == CC_G || cc == CC_GE);
    if (width == 8) {
        if (imm64 != (int32_t)imm64) {
            return 0;
        }
    }
    else if (is_signed) {
        int64_t lo = (width == 1) ? INT8_MIN : (width == 2) ? INT16_MIN : INT32_MIN;
        int64_t hi = (width == 1) ? INT8_MAX : (width == 2) ? INT16_MAX : INT32_MAX;
        if (imm64 < lo || imm64 > hi) {
            return 0;
        }
    }
    else {
        /* Zero-extended narrow load compared in 64-bit: signed CCs would
         * misinterpret the narrow sign bit, so only allow equality and
         * unsigned orderings within the unsigned width range. */
        if (is_signed_cc) {
            return 0;
        }
        int64_t uhi = (width == 1) ? (int64_t)UINT8_MAX
                    : (width == 2) ? (int64_t)UINT16_MAX
                                   : (int64_t)UINT32_MAX;
        if (imm64 < 0 || imm64 > uhi) {
            return 0;
        }
    }
    if (cc_out != NULL) {
        *cc_out = cc;
    }
    if (imm_out != NULL) {
        *imm_out = (int32_t)(uint32_t)(uint64_t)imm64;
    }
    return 1;
}

static void
lower_folded_load_cmp(_PyJitCodegen *c, _PyJitRef k, _PyJitRef load_ref,
                      int cc, int32_t imm)
{
    const _PyJitIR *ir = c->ir;
    const _PyJitIns *lins = &ir->ins[load_ref];
    address a;
    if (lins->op == _PyJIT_OP_obj_LoadField) {
        _PyTraceAccess access = _PyJitIR_Access(ir, load_ref);
        int member = 0;
        a = field_address(c, &access, &member);
        assert(!member);
    }
    else {
        _PyJitRef base_ref = _PyJitIR_Operands(ir, lins)[0];
        a = raw_mem_address(c, base_ref, lins->imm, _PyJitOp_MemWidth(lins->op));
    }
    x64_cmp_mem_imm(&c->a, a.base, a.index, a.scale, a.disp, a.width, imm);
    test_done(c, k, cc);
}

static void
lower_mem_load(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    if (is_folded_load_cmp(c, k, NULL, NULL)) {
        return;
    }
    _PyJitRef base_ref = _PyJitIR_Operands(c->ir, ins)[0];
    int width = _PyJitOp_MemWidth(ins->op);
    address a = raw_mem_address(c, base_ref, ins->imm, width);
    if (ins->rep == _PyJIT_REP_F64) {
        assert(width == 8);
        int x = def_reg(c, k);
        if (a.index == NO_INDEX) {
            x64_movsd_load(&c->a, x, a.base, a.disp);
        }
        else {
            x64_lea(&c->a, R11, a.base, a.index, a.scale, a.disp);
            x64_movsd_load(&c->a, x, R11, 0);
        }
        def_done(c, k, x);
        return;
    }
    int dst = def_reg(c, k);
    x64_load(&c->a, dst, a.base, a.index, a.scale, a.disp, a.width, 0);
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
    address a = raw_mem_address(c, base_ref, ins->imm, width);
    if (c->ir->ins[value].rep == _PyJIT_REP_F64) {
        assert(width == 8);
        int x = use_xmm(c, value, XMM_SCRATCH_A);
        if (a.index == NO_INDEX) {
            x64_movsd_store(&c->a, x, a.base, a.disp);
        }
        else {
            x64_lea(&c->a, R10, a.base, a.index, a.scale, a.disp);
            x64_movsd_store(&c->a, x, R10, 0);
        }
        return;
    }
    if (a.index == R11) {
        x64_lea(&c->a, R10, a.base, a.index, a.scale, a.disp);
        a.base = R10;
        a.index = NO_INDEX;
        a.scale = 1;
        a.disp = 0;
    }
    int32_t imm;
    if (const_imm32(c, value, &imm)) {
        x64_store_imm32(&c->a, imm, a.base, a.index, a.scale, a.disp, a.width);
        return;
    }
    int rv = use_gpr(c, value, R11);
    x64_store(&c->a, rv, a.base, a.index, a.scale, a.disp, a.width);
}

static void
lower_load_field(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    if (is_folded_inline_member(c, k) || is_folded_load_cmp(c, k, NULL, NULL)) {
        return;
    }
    _PyTraceAccess access = _PyJitIR_Access(c->ir, k);
    int member;
    address a = field_address(c, &access, &member);
    if (ins->rep == _PyJIT_REP_F64) {
        int x = def_reg(c, k);
        if (a.index == NO_INDEX) {
            x64_movsd_load(&c->a, x, a.base, a.disp);
        }
        else {
            x64_lea(&c->a, R11, a.base, a.index, a.scale, a.disp);
            x64_movsd_load(&c->a, x, R11, 0);
        }
        def_done(c, k, x);
        return;
    }
    int dst = def_reg(c, k);
    if (member && _PyJit_Fields[access.field].shape == _PyJIT_SHAPE_INLINE) {
        x64_lea(&c->a, dst, a.base, a.index, a.scale, a.disp);
    }
    else {
        x64_load(&c->a, dst, a.base, a.index, a.scale, a.disp, a.width, a.is_signed);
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
    int member;
    address a = field_address(c, &access, &member);
    if (member && _PyJit_Fields[access.field].shape == _PyJIT_SHAPE_INLINE) {
        _PyTRACE_FAIL(c, "%%%u: a store to an inline field's address", k);
    }
    if (c->ir->ins[value].rep == _PyJIT_REP_F64) {
        int x = use_xmm(c, value, XMM_SCRATCH_A);
        if (a.index == NO_INDEX) {
            x64_movsd_store(&c->a, x, a.base, a.disp);
        }
        else {
            x64_lea(&c->a, R10, a.base, a.index, a.scale, a.disp);
            x64_movsd_store(&c->a, x, R10, 0);
        }
        return;
    }
    /* Materialize the effective address into R10 only when R11 holds a live
     * index (needed below as scratch) or a returning store's result register
     * aliases a.base/a.index.  Otherwise address [a.base + a.index*scale + disp]
     * directly in load/store without an extra lea. */
    int need_lea = (a.index == R11);
    if (!need_lea && _PyJitCodegen_HasResult(ins)) {
        int old = def_reg(c, k);
        if ((old == a.base || old == a.index) && old != R10) {
            need_lea = 1;
        }
    }
    if (need_lea) {
        x64_lea(&c->a, R10, a.base, a.index, a.scale, a.disp);
        a.base = R10;
        a.index = NO_INDEX;
        a.scale = 1;
        a.disp = 0;
    }
    if (_PyJitCodegen_HasResult(ins)) {
        /* The old owner, before the store: into the result's register, or
         * through r11 to its slot before r11 takes the value */
        int old = def_reg(c, k);
        if (old == R10) {
            old = R11;
        }
        x64_load(&c->a, old, a.base, a.index, a.scale, a.disp, 8, 0);
        def_done(c, k, old);
    }
    int untag = _PyJit_Fields[access.field].owned &&
                _PyJit_Fields[access.field].rep == _PyJIT_REP_PTR &&
                c->ir->ins[value].rep == _PyJIT_REP_WORD;
    int32_t imm;
    if (const_imm32(c, value, &imm)) {
        if (untag) {
            imm &= ~(int32_t)Py_TAG_REFCNT;
        }
        x64_store_imm32(&c->a, imm, a.base, a.index, a.scale, a.disp, a.width);
        return;
    }
    int rv = use_gpr(c, value, R11);
    if (untag) {
        /* An owner word into an Own<Ptr<...>> field: its object without
         * the immortal tag (_PyValue_ObjectOwnerSteal) */
        if (rv != R11) {
            x64_mov_rr(&c->a, R11, rv);
            rv = R11;
        }
        x64_and_imm(&c->a, R11, ~(int32_t)Py_TAG_REFCNT);
    }
    x64_store(&c->a, rv, a.base, a.index, a.scale, a.disp, a.width);
}

#define REFCNT_OFFSET ((int32_t)offsetof(PyObject, ob_refcnt))
#define REFCNT_WIDTH ((int)sizeof(((PyObject *)0)->ob_refcnt))

/* Whether word v owns no count where it is lowered: what its facts prove
 * there, not its ownership claim (which the verifier checks against them) */
static int
uncounted(_PyJitCodegen *c, _PyJitRef v)
{
    return _PyJitCodegen_Uncounted(c, v);
}

#ifdef Py_REF_DEBUG
/* uint64_t _PyTrace_RefDup(uint64_t word) */
static const _PyTraceCSig REF_DUP_SIG = {1, 1, {_PyTRACE_CS_INT(8, 0)}, {_PyTRACE_CS_INT(8, 0)}};
/* int _PyTrace_RefClose(uint64_t word) */
static const _PyTraceCSig REF_CLOSE_SIG = {1, 1, {_PyTRACE_CS_INT(4, 1)}, {_PyTRACE_CS_INT(8, 0)}};
/* void _PyJit_RefCloseAndDrain(PyThreadState *tstate, uint64_t word) */
static const _PyTraceCSig TRACE_REF_CLOSE_SIG = {2, 0, {{0}}, {_PyTRACE_CS_PTR, _PyTRACE_CS_INT(8, 0)}};

static void
lower_ref_inc(_PyJitCodegen *c, int dst, _PyJitRef v)
{
    (void)v;
    /* v's interval may end here, in a register the call clobbers: the
     * call gives the word back */
    _PyTraceCallArg arg = value_arg(gpr_loc(dst));
    _PyTraceCallLayout layout;
    if (_PyJitCodegen_Call(c, (const void *)_PyTrace_RefDup, &REF_DUP_SIG, &arg, NULL,
                             &layout) < 0) {
        return;
    }
    _PyJitTarget_Move(c, gpr_loc(dst), layout.result[0].at, _PyJIT_GPR);
}

static void
lower_ref_dec(_PyJitCodegen *c, _PyJitRef v, int exit, uint8_t nodrain)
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
        const void *helper = nodrain
            ? (const void *)_PyJit_RefCloseNoDrain
            : (const void *)_PyJit_RefCloseAndDrain;
        (void)_PyJitCodegen_Call(c, helper, &TRACE_REF_CLOSE_SIG, args, NULL, &layout);
        return;
    }
    (void)nodrain;
    _PyTraceCallArg arg = value_arg(c->loc[v]);
    if (_PyJitCodegen_Call(c, (const void *)_PyTrace_RefClose, &REF_CLOSE_SIG, &arg, NULL,
                             &layout) < 0) {
        return;
    }
    test_part(c, &layout.result[0]);
    x64_jcc(&c->a, CC_NE, c->exits[exit].label);
}
#else
/* What the lowering of a count of word v tests, by v's facts where it is
 * lowered (jit.md 4.7): nothing to count (uncounted), a bare count (an
 * object word with its tag bits clear), the immortal tag bit (an object),
 * Py_OWNED_MASK alone (a non-NULL word), or NULL and every tag bit (unknown) */
typedef enum {
    COUNT_NONE,
    COUNT_BARE,
    COUNT_TAG,
    COUNT_PRESENT,
    COUNT_ANY,
} count_test;

static count_test
count_test_of(_PyJitCodegen *c, _PyJitRef v)
{
    if (uncounted(c, v)) {
        return COUNT_NONE;
    }
    if (_PyJitCodegen_FactHas(c, v, _PyJIT_FACT_BIT(_PyJIT_FACT_COUNTED))) {
        return COUNT_BARE;
    }
    if (_PyJitCodegen_FactHas(c, v, _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT))) {
        return COUNT_TAG;
    }
    if (_PyJitCodegen_FactHas(c, v, _PyJIT_FACT_BIT(_PyJIT_FACT_PRESENT))) {
        return COUNT_PRESENT;
    }
    return COUNT_ANY;
}

/* Emit short forward skip jumps unless word r owns a count, returning the
 * number of patch sites recorded in sk[0..1]. */
static int
skip_uncounted_short(_PyJitCodegen *c, count_test t, int r, uint32_t sk[2])
{
    int nsk = 0;
    switch (t) {
        case COUNT_NONE:
        case COUNT_BARE:
            return 0;
        case COUNT_TAG:
            /* An object word owns a count unless it has the immortal tag */
            x64_test_imm32(&c->a, r, Py_TAG_REFCNT);
            sk[0] = x64_jcc_short_fwd(&c->a, CC_NE);
            return 1;
        case COUNT_PRESENT:
        case COUNT_ANY:
            if (t == COUNT_ANY) {
                x64_test_rr(&c->a, r, r);
                sk[nsk++] = x64_jcc_short_fwd(&c->a, CC_E);
            }
            int creg = _PyJitCodegen_LoopConstReg(c, (uint64_t)Py_OWNED_MASK);
            if (creg >= 0) {
                x64_test_rr(&c->a, r, creg);
            }
            else {
                if (c->owned_mask_label < 0) {
                    c->owned_mask_label = _PyJitAsm_Label(&c->a);
                }
                x64_test_r64_rip_label(&c->a, r, c->owned_mask_label);
            }
            sk[nsk++] = x64_jcc_short_fwd(&c->a, CC_NE);
            return nsk;
    }
    Py_UNREACHABLE();
}

static void
patch_skips(_PyJitCodegen *c, const uint32_t sk[2], int nsk)
{
    for (int i = 0; i < nsk; i++) {
        x64_patch_short_fwd(&c->a, sk[i]);
    }
}

static void
lower_ref_inc(_PyJitCodegen *c, int dst, _PyJitRef v)
{
    uint32_t sk[2];
    int nsk = skip_uncounted_short(c, count_test_of(c, v), dst, sk);
    x64_inc_mem(&c->a, dst, REFCNT_OFFSET, REFCNT_WIDTH);
    patch_skips(c, sk, nsk);
}
#endif

#ifdef _Py_NO_GC_HEAD
/* Re-track an untracked exact list if item_ref is a mortal heap object with
 * _Py_OBJ_HAVE_GC.  Zero instructions when item_ref is statically uncounted;
 * 1 fused test+jnz when list is already tracked; inline non-GC check (zero
 * calls) when untracked list receives int51/float/bool/None/str; cold
 * rejoining _PyJIT_COLD_CALL1(_PyList_TrackFromJit) only on untracked->tracked. */
static void
emit_list_maintain_tracking(_PyJitCodegen *c, _PyJitRef list_ref, _PyJitRef item_ref)
{
    static_assert(_Py_OBJ_HAVE_GC < 0x100,
                  "emit_list_maintain_tracking expects _Py_OBJ_HAVE_GC in low byte of ob_flags");
#ifndef Py_REF_DEBUG
    count_test ct = count_test_of(c, item_ref);
    if (ct == COUNT_NONE) {
        return;
    }
#endif
    if (is_const(c, item_ref)) {
        PyValueBorrow v = { (uintptr_t)_PyJitV_trace_Const_of(c->ir, item_ref).value };
        if (!_PyList_ValueMayBeTracked(v)) {
            return;
        }
    }
    int rl = use_gpr(c, list_ref, R10);
    int rv = use_gpr(c, item_ref, R11);
    int done = _PyJitAsm_Label(&c->a);
    int cold = _PyJitAsm_Label(&c->a);
    x64_test_mem8_imm(&c->a, rl, (int32_t)offsetof(PyObject, ob_gc_bits),
                      (uint8_t)_PyGC_BITS_TRACKED);
    uint32_t sk_tracked = x64_jcc_short_fwd(&c->a, CC_NE);
    uint32_t sk[2];
    int nsk = 0;
#ifndef Py_REF_DEBUG
    nsk = skip_uncounted_short(c, ct, rv, sk);
#else
    x64_test_rr(&c->a, rv, rv);
    sk[nsk++] = x64_jcc_short_fwd(&c->a, CC_E);
    if (c->owned_mask_label < 0) {
        c->owned_mask_label = _PyJitAsm_Label(&c->a);
    }
    x64_test_r64_rip_label(&c->a, rv, c->owned_mask_label);
    sk[nsk++] = x64_jcc_short_fwd(&c->a, CC_NE);
#endif
    x64_test_mem8_imm(&c->a, rv, (int32_t)offsetof(PyObject, ob_flags),
                      (uint8_t)_Py_OBJ_HAVE_GC);
    x64_jcc(&c->a, CC_NE, cold);
    x64_patch_short_fwd(&c->a, sk_tracked);
    for (int i = 0; i < nsk; i++) {
        x64_patch_short_fwd(&c->a, sk[i]);
    }
    _PyJitAsm_Bind(&c->a, done);
    trace_push_cold_call1(c, cold, done, rl, (const void *)_PyList_TrackFromJit, -1);
}
#endif

#ifndef Py_REF_DEBUG

#if !defined(Py_GIL_DISABLED) && !defined(Py_REF_DEBUG) && \
    !defined(Py_TRACE_REFS) && !defined(Py_DEBUG) && \
    SIZEOF_VOID_P > 4 && _Py_STACK_GROWS_DOWN

/* Process-global leaf r12->freelists push stubs (used by pinned-R12 inline
 * tuple close) and shared Trace-JIT direct r12 tp_dealloc + typed freelist
 * close trampolines, built via shared masm.c helpers.
 *
 * Leaf stub ABI (typed_close_fl_fn[1..2]):
 *   R10 = PyObject *op (ob_refcnt == 0), R12 = PyThreadState *tstate.
 *   Clobbers ONLY R10, R11, flags.  Returns R10 == 0 on hit, R10 == op on miss.
 *
 * Trace dealloc trampoline ABI (trace_dealloc_fn[0..2]):
 *   R10 = PyObject *op (ob_refcnt == 0), R11 = PyThreadState *tstate.
 *   Entered via `call rel32` from 16B-aligned trace body (CFA = rsp + 8).
 *   Preserves all allocatable GPRs (including R12) and all XMMs.
 *   Returns R11 == 0 if no finalizers pending, or non-zero if pending. */
static PyMutex typed_close_fl_lock = {0};
static int typed_close_fl_state = 0; /* 0=uninit, 1=ready, -1=failed */
static _PyJitCode typed_close_fl_code;
static _PyJitUnwindEntry typed_close_fl_unwind;
static const void *typed_close_fl_fn[3]; /* [1]=tuple, [2]=unicode */
static const void *trace_dealloc_fn[3];  /* [0]=generic, [1]=tuple, [2]=unicode */

static int
trace_ensure_close_stubs(void)
{
    int st = _Py_atomic_load_int_acquire(&typed_close_fl_state);
    if (st != 0) {
        return st;
    }

    PyMutex_Lock(&typed_close_fl_lock);
    st = _Py_atomic_load_int_relaxed(&typed_close_fl_state);
    if (st == 0) {
        _PyJitZone zone = {0};
        _PyJitAsm a = {.zone = &zone};

        /* 1. Trace-JIT direct r12 tp_dealloc trampoline (generic entry). */
        uint32_t save_bytes = _PyJitX64_CallerSavedBytes();
        uint32_t cold_frame = (uint32_t)_Py_SIZE_ROUND_UP(save_bytes, 16);
        int generic_lbl = _PyJitAsm_Label(&a);
        int generic_r12_lbl = _PyJitAsm_Label(&a);

        uint32_t off_trace_generic = a.len;
        _PyJitAsm_Bind(&a, generic_lbl);
        x64_cfi(&a, _PyJIT_CFI_REMEMBER, 0, 0);
        x64_push(&a, R12);
        x64_cfi(&a, _PyJIT_CFI_OFFSET_CFA, 0, 16);
        x64_cfi(&a, _PyJIT_CFI_SAVED, R12, 2);
        x64_mov_rr(&a, R12, R11);
        _PyJitAsm_Bind(&a, generic_r12_lbl);
        x64_sub_imm(&a, RSP, (int32_t)cold_frame);
        x64_cfi(&a, _PyJIT_CFI_OFFSET_CFA, 0, 16u + cold_frame);
        _PyJitX64_SaveCallerSavedAt(&a, 0, 0);
        _PyJitX64_EmitDirectDealloc(&a, R10, R12, (const void *)_PyTrace_Dealloc,
                                    0, _PyJIT_X64_DEALLOC_REPORT_PENDING, R11);
        _PyJitX64_SaveCallerSavedAt(&a, 0, 1);
        x64_add_imm(&a, RSP, (int32_t)cold_frame);
        x64_cfi(&a, _PyJIT_CFI_OFFSET_CFA, 0, 16);
        x64_pop(&a, R12);
        x64_cfi(&a, _PyJIT_CFI_OFFSET_CFA, 0, 8);
        x64_ret(&a);
        x64_cfi(&a, _PyJIT_CFI_RESTORE, 0, 0);

        uint32_t off_trace_tuple = off_trace_generic;
        uint32_t off_trace_unicode = off_trace_generic;
        uint32_t off_leaf_tuple = 0;
        uint32_t off_leaf_unicode = 0;
        int have_fl = 0;
#if !defined(Py_STATS) && defined(_Py_NO_GC_HEAD) && defined(_Py_COMPACT_ASCII_OBJECT)
        have_fl = 1;
        /* 2. Trace-JIT typed tuple freelist fast-entry -> generic_r12_lbl on miss. */
        while (a.len & 15u) {
            x64_int3(&a);
        }
        off_trace_tuple = a.len;
        x64_cfi(&a, _PyJIT_CFI_REMEMBER, 0, 0);
        x64_push(&a, R12);
        x64_cfi(&a, _PyJIT_CFI_OFFSET_CFA, 0, 16);
        x64_cfi(&a, _PyJIT_CFI_SAVED, R12, 2);
        x64_mov_rr(&a, R12, R11);
        _PyJitX64_EmitTupleFreelistClose(&a, R12, generic_r12_lbl);
        x64_pop(&a, R12);
        x64_cfi(&a, _PyJIT_CFI_OFFSET_CFA, 0, 8);
        x64_xor_rr32(&a, R11, R11);
        x64_ret(&a);
        x64_cfi(&a, _PyJIT_CFI_RESTORE, 0, 0);

        /* 3. Trace-JIT typed compact-ASCII unicode freelist fast-entry. */
        while (a.len & 15u) {
            x64_int3(&a);
        }
        off_trace_unicode = a.len;
        {
            int u_miss = _PyJitAsm_Label(&a);
            x64_cfi(&a, _PyJIT_CFI_REMEMBER, 0, 0);
            x64_push(&a, RAX);
            x64_cfi(&a, _PyJIT_CFI_OFFSET_CFA, 0, 16);
            x64_push(&a, RDX);
            x64_cfi(&a, _PyJIT_CFI_OFFSET_CFA, 0, 24);
            _PyJitX64_EmitUnicodeFreelistClose(&a, R10, R11, u_miss);
            x64_pop(&a, RDX);
            x64_cfi(&a, _PyJIT_CFI_OFFSET_CFA, 0, 16);
            x64_pop(&a, RAX);
            x64_cfi(&a, _PyJIT_CFI_OFFSET_CFA, 0, 8);
            x64_xor_rr32(&a, R11, R11);
            x64_ret(&a);
            _PyJitAsm_Bind(&a, u_miss);
            x64_cfi(&a, _PyJIT_CFI_OFFSET_CFA, 0, 24);
            x64_pop(&a, RDX);
            x64_cfi(&a, _PyJIT_CFI_OFFSET_CFA, 0, 16);
            x64_pop(&a, RAX);
            x64_cfi(&a, _PyJIT_CFI_OFFSET_CFA, 0, 8);
            x64_jmp(&a, generic_lbl);
            x64_cfi(&a, _PyJIT_CFI_RESTORE, 0, 0);
        }

        /* 4. Pinned-R12 leaf freelist stubs for inline typed close sites. */
        while (a.len & 15u) {
            x64_int3(&a);
        }
        off_leaf_tuple = a.len;
        _PyJitX64_EmitTupleFreelistCloseStub(&a);

        while (a.len & 15u) {
            x64_int3(&a);
        }
        off_leaf_unicode = a.len;
        _PyJitX64_EmitUnicodeFreelistCloseStub(&a);
#endif

        _PyJitPlaceOpts opts = {
            .pool = _PyJIT_MEM_HOT,
            .with_unwind = 1,
        };
        if (!a.failed &&
            _PyJitAsm_Place(&a, &opts, &typed_close_fl_code,
                            &typed_close_fl_unwind) == 0) {
            _PyJitUnwind_Register(&typed_close_fl_unwind,
                                  &typed_close_fl_code, NULL,
                                  "py::jit:__jit_close_stubs");
            trace_dealloc_fn[0] =
                typed_close_fl_code.start + off_trace_generic;
            trace_dealloc_fn[_PyJIT_CLOSE_TYPE_TUPLE] =
                typed_close_fl_code.start + off_trace_tuple;
            trace_dealloc_fn[_PyJIT_CLOSE_TYPE_UNICODE] =
                typed_close_fl_code.start + off_trace_unicode;
            if (have_fl) {
                typed_close_fl_fn[_PyJIT_CLOSE_TYPE_TUPLE] =
                    typed_close_fl_code.start + off_leaf_tuple;
                typed_close_fl_fn[_PyJIT_CLOSE_TYPE_UNICODE] =
                    typed_close_fl_code.start + off_leaf_unicode;
            }
            st = 1;
        }
        else {
            st = -1;
        }
        _PyJitZone_Fini(&zone);
        _Py_atomic_store_int_release(&typed_close_fl_state, st);
    }
    PyMutex_Unlock(&typed_close_fl_lock);
    return st;
}

static const void *
trace_get_typed_close_stub(uint8_t typed)
{
    if (typed != _PyJIT_CLOSE_TYPE_TUPLE && typed != _PyJIT_CLOSE_TYPE_UNICODE) {
        return NULL;
    }
    return trace_ensure_close_stubs() == 1 ? typed_close_fl_fn[typed] : NULL;
}

static const void *
trace_get_dealloc_trampoline(uint8_t typed)
{
    if (typed > _PyJIT_CLOSE_TYPE_UNICODE) {
        typed = 0;
    }
    return trace_ensure_close_stubs() == 1 ? trace_dealloc_fn[typed] : NULL;
}
#else
static const void *
trace_get_typed_close_stub(uint8_t Py_UNUSED(typed))
{
    return NULL;
}

static const void *
trace_get_dealloc_trampoline(uint8_t Py_UNUSED(typed))
{
    return NULL;
}
#endif

static void
lower_ref_dec(_PyJitCodegen *c, _PyJitRef v, int exit, uint8_t nodrain, uint8_t typed)
{
    int r = use_gpr(c, v, R10);
    int done = _PyJitAsm_Label(&c->a);
    int cold = _PyJitAsm_Label(&c->a);
    uint32_t sk[2];
    int nsk = skip_uncounted_short(c, count_test_of(c, v), r, sk);
    const void *fast_fn = (exit < 0 && typed == _PyJIT_CLOSE_TYPE_TUPLE &&
                           _PyJitCodegen_PinnedThread(c) == R12)
        ? trace_get_typed_close_stub(typed) : NULL;
    if (fast_fn != NULL && _PyJitMemory_InRel32Range(fast_fn)) {
        x64_dec_mem(&c->a, r, REFCNT_OFFSET, REFCNT_WIDTH);
        uint32_t skip_zero = x64_jcc_short_fwd(&c->a, CC_NE);
        if (r != R10) {
            x64_mov_rr(&c->a, R10, r);
        }
        x64_call_abs(&c->a, fast_fn);
        x64_test_rr(&c->a, R10, R10);
        x64_jcc(&c->a, CC_NE, cold);
        x64_patch_short_fwd(&c->a, skip_zero);
    }
    else {
        x64_dec_mem(&c->a, r, REFCNT_OFFSET, REFCNT_WIDTH);
        x64_jcc(&c->a, CC_E, cold);
    }
    patch_skips(c, sk, nsk);
    _PyJitAsm_Bind(&c->a, done);
    if (_PyJitAsm_Grow(&c->a, (void **)&c->colds, &c->colds_cap, c->ncolds,
                       sizeof(_PyJitColdClose)) == 0) {
        c->colds[c->ncolds++] = (_PyJitColdClose){
            .label = cold,
            .back = done,
            .reg = (uint8_t)r,
            .kind = _PyJIT_COLD_CLOSE,
            .exit = exit,
            .nodrain = nodrain,
            .safe_dealloc = 0,
            .typed_hint = typed,
            .ip_word = -1,
            .fn = NULL,
        };
    }
}
#endif

static void
lower_dup(_PyJitCodegen *c, _PyJitRef k, _PyJitRef v)
{
    int dst = def_reg(c, k);
    load_into(c, dst, v);
    if (!uncounted(c, v)) {
        lower_ref_inc(c, dst, v);
    }
    def_done(c, k, dst);
}

static void
lower_close(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins, _PyJitRef v)
{
    JitClosePlan plan = _PyJitCodegen_PlanClose(c, k, ins, v);
    if (plan.skip) {
        return;
    }
#if defined(Py_REF_DEBUG) || defined(Py_TRACE_REFS)
    lower_ref_dec(c, v, plan.exit_index, plan.nodrain);
#else
    lower_ref_dec(c, v, plan.exit_index, plan.nodrain, plan.type_hint);
#endif
}

/* Deferred out-of-line cold code: own.Close zero path or rejoining cold C call */
void
_PyJitTarget_ColdClose(_PyJitCodegen *c, const _PyJitColdClose *cc)
{
    if (cc->kind == _PyJIT_COLD_CALL1) {
        assert(cc->fn != NULL);
        assert(_PyJitX64_CallerSavedBytes() <= sizeof(_PyTraceExitState));
        _PyJitAsm_Bind(&c->a, cc->label);
        _PyJitX64_SaveCallerSavedAt(&c->a, (int32_t)c->state_off, 0);
        _PyTraceCallArg arg = value_arg(gpr_loc(cc->reg));
        _PyTraceCallLayout layout;
        if (_PyJitCodegen_Call(c, cc->fn, &DEALLOC_SIG, &arg, NULL, &layout) < 0) {
            return;
        }
        /* Keep int return (0=ok, !=0=fail) in R11 across caller-saved restore;
         * branch directly to the guard/error exit from .cold when != 0 so the
         * hot path needs no duplicate check. */
        _PyJitTarget_Move(c, gpr_loc(R11), layout.result[0].at, _PyJIT_GPR);
        _PyJitX64_SaveCallerSavedAt(&c->a, (int32_t)c->state_off, 1);
        if (cc->exit >= 0) {
            x64_test_r_width(&c->a, R11, 4);
            x64_jcc(&c->a, CC_NE, cc->exit);
        }
        x64_jmp(&c->a, cc->back);
        return;
    }
    assert(cc->exit >= 0);
    assert(_PyJitX64_CallerSavedBytes() <= sizeof(_PyTraceExitState));
    _PyJitAsm_Bind(&c->a, cc->label);
#if !defined(Py_REF_DEBUG) && !defined(Py_TRACE_REFS)
    if (!c->kernel) {
        const void *tramp = trace_get_dealloc_trampoline(cc->typed_hint);
        if (tramp != NULL && _PyJitMemory_InRel32Range(tramp)) {
            if (cc->reg != R10) {
                x64_mov_rr(&c->a, R10, cc->reg);
            }
            int pt = _PyJitCodegen_PinnedThread(c);
            if (pt >= 0) {
                x64_mov_rr(&c->a, R11, pt);
            }
            else {
                x64_load(&c->a, R11, RSP, NO_INDEX, 1,
                         _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8, 0);
            }
            x64_call_abs(&c->a, tramp);
            x64_test_rr(&c->a, R11, R11);
            x64_jcc(&c->a, CC_NE, c->exits[cc->exit].label);
            x64_jmp(&c->a, cc->back);
            return;
        }
    }
#endif
    _PyJitX64_SaveCallerSavedAt(&c->a, (int32_t)c->state_off, 0);
    /* The object is in its register, or in r10 when it is spilled */
    _PyTraceCallArg arg = value_arg(gpr_loc(cc->reg));
    _PyTraceCallLayout layout;
    if (_PyJitCodegen_Call(c, (const void *)_PyTrace_Dealloc, &DEALLOC_SIG, &arg, NULL,
                             &layout) < 0) {
        return;
    }
    /* Whether the finalizer queue has entries, kept in r11 while the
     * registers come back */
    _PyTraceCPart pending = layout.result[0];
    _PyJitTarget_Move(c, gpr_loc(R11), pending.at, _PyJIT_GPR);
    pending.at = gpr_loc(R11);
    _PyJitX64_SaveCallerSavedAt(&c->a, (int32_t)c->state_off, 1);
    test_part(c, &pending);
    x64_jcc(&c->a, CC_NE, c->exits[cc->exit].label);
    x64_jmp(&c->a, cc->back);
}

/* ---- Flush, slots and value encoding ---- */

/* r11 = the pointer of frame i of snapshot s: the root's is the trace's
 * frame, saved at [rsp + FRAME_FRAME]; a callee's is its push's result */
static void
load_snap_frame(_PyJitCodegen *c, const _PyJitSnap *s, uint32_t i)
{
    if (i == 0) {
        int pf = _PyJitCodegen_PinnedFrame(c);
        if (pf >= 0) {
            x64_mov_rr(&c->a, R11, pf);
        }
        else {
            x64_load(&c->a, R11, RSP, NO_INDEX, 1,
                     _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_FRAME), 8, 0);
        }
        return;
    }
    _PyJitRef f = c->ir->frames[s->frames + i].frame;
    if (f == _PyJIT_NO_REF) {
        /* A flush is an escape: the placement materialized every frame */
        _PyTRACE_FAIL(c, "a flush into virtual frame %u", (unsigned)i);
    }
    int r = use_gpr(c, f, R11);
    if (r != R11) {
        x64_mov_rr(&c->a, R11, r);
    }
}

/* trace.Flush: each dirty home of the snapshot stored over its slot in its
 * frame, as an exit stores it, then the innermost frame's instr_ptr set to
 * the snapshot's word (the callers' are their call words, which the enter
 * stored).  A window or frame flush stores only the homes
 * _PyJitIR_FlushStores() names and leaves instr_ptr. */
static void
lower_flush(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitIR *ir = c->ir;
    const _PyJitSnap *s = &ir->snaps[ins->snap];
    int window = _PyJitV_trace_Flush_of(ir, k).window;
    int pf = _PyJitCodegen_PinnedFrame(c);
    int xorpd_emitted = 0;
    const int32_t slots_off = (int32_t)offsetof(_PyInterpreterFrame, slots);
    /* The homes by frame: at most _PyTrace_MAX_DEPTH + 1 passes */
    for (uint32_t i = 0; i < s->nframes; i++) {
        int based = 0;
        int base_reg = (i == 0 && pf >= 0) ? pf : R11;
        int zero_start = -1;
        int zero_end = -1;
        for (uint32_t h = 0; h < s->nhomes; h++) {
            const _PyJitHome *home = &ir->homes[s->homes + h];
            if (home->frame != i || !_PyJitIR_FlushStores(ir, window, s, home)) {
                continue;
            }
            /* A borrowed word that the facts prove uncounted (an inline
             * int a guard of an earlier pass established) is stored as it
             * is: its count is nobody's */
            if (home->restore != _PyJIT_RESTORE_STORE &&
                !(home->restore == _PyJIT_RESTORE_DUP && uncounted(c, home->value))) {
                _PyTRACE_FAIL(c, "%%%u: a flush of slot %u, which holds no owned word", k,
                     (unsigned)home->slot);
            }
            if (!based) {
                if (base_reg == R11) {
                    load_snap_frame(c, s, i);
                }
                based = 1;
            }
            int32_t imm = 0;
            if (const_imm32(c, home->value, &imm) && imm == 0) {
                int slot = (int)home->slot;
                if (zero_start < 0) {
                    zero_start = slot;
                    zero_end = slot + 1;
                }
                else if (slot == zero_end) {
                    zero_end = slot + 1;
                }
                else {
                    x64_emit_zero_slot_range(&c->a, base_reg, slots_off,
                                             zero_start, zero_end, 0,
                                             &xorpd_emitted);
                    zero_start = slot;
                    zero_end = slot + 1;
                }
                continue;
            }
            if (zero_start >= 0) {
                x64_emit_zero_slot_range(&c->a, base_reg, slots_off,
                                         zero_start, zero_end, 0,
                                         &xorpd_emitted);
                zero_start = -1;
                zero_end = -1;
            }
            int32_t off = slots_off + (int32_t)(sizeof(PyValue) * home->slot);
            if (const_imm32(c, home->value, &imm)) {
                x64_store_imm32(&c->a, imm, base_reg, NO_INDEX, 1, off, 8);
            }
            else {
                int r = use_gpr(c, home->value, R10);
                x64_store(&c->a, r, base_reg, NO_INDEX, 1, off, 8);
            }
        }
        if (zero_start >= 0) {
            x64_emit_zero_slot_range(&c->a, base_reg, slots_off,
                                     zero_start, zero_end, 0,
                                     &xorpd_emitted);
        }
    }
    /* A window flush is a frame reader's (_PyJIT_REENTRY_FRAME), which
     * reads its operands through the word's address, and a frame flush's
     * frame retires: instr_ptr is left */
    if (window != _PyTRACE_FLUSH_ALL) {
        return;
    }
    int top_reg = (s->nframes == 1 && pf >= 0) ? pf : R11;
    if (top_reg == R11) {
        load_snap_frame(c, s, s->nframes - 1);
    }
    x64_load(&c->a, R10, top_reg, NO_INDEX, 1, (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    x64_lea(&c->a, R10, R10, NO_INDEX, 1, (int32_t)(sizeof(_PyInstr) * s->word));
    x64_store(&c->a, R10, top_reg, NO_INDEX, 1, (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
}

/* trace.Slot: the next region of the frame's struct slots, zeroed for any
 * bytes not definitely overwritten before first observation, and its address.
 * Each slot has its own region: a slot lives until the trace's frame does */
static void
lower_slot(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    int64_t size = _PyJitV_trace_Slot_in(c->ir, ins).size;
    int32_t at = (int32_t)(c->slots_off + c->slot_next);
    c->slot_next += (uint32_t)_Py_SIZE_ROUND_UP(size, 16);
    assert(c->slot_next <= c->slots_size);
    int nqwords = (int)((size + 7) / 8);
    int xorpd_emitted = 0;
    uint64_t needs_zero = 0;
    if (_PyJitCodegen_SlotZeroMask(c->ir, k, size, &needs_zero)) {
        int w = 0;
        while (w < nqwords) {
            if (!(needs_zero & ((uint64_t)1 << (uint32_t)w))) {
                w++;
                continue;
            }
            int start = w;
            while (w < nqwords && (needs_zero & ((uint64_t)1 << (uint32_t)w))) {
                w++;
            }
            x64_emit_zero_slot_range(&c->a, RSP, at, start, w, 0, &xorpd_emitted);
        }
    }
    else {
        x64_emit_zero_slot_range(&c->a, RSP, at, 0, nqwords, 0, &xorpd_emitted);
    }
    int dst = def_reg(c, k);
    x64_lea(&c->a, dst, RSP, NO_INDEX, 1, at);
    def_done(c, k, dst);
}

static void
lower_tpl_load(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    int64_t slot = _PyJitV_trace_TplLoad_in(c->ir, ins).slot;
    int32_t disp = (int32_t)(c->spill_base_off + 8 * slot);
    if (ins->rep == _PyJIT_REP_F64) {
        int x = def_reg(c, k);
        x64_movsd_load(&c->a, x, RSP, disp);
        def_done(c, k, x);
        return;
    }
    int dst = def_reg(c, k);
    x64_load(&c->a, dst, RSP, NO_INDEX, 1, disp, 8, 0);
    def_done(c, k, dst);
}

static void
lower_tpl_store(_PyJitCodegen *c, const _PyJitIns *ins)
{
    _PyJitV_trace_TplStore v = _PyJitV_trace_TplStore_in(c->ir, ins);
    int32_t disp = (int32_t)(c->spill_base_off + 8 * v.slot);
    _PyJitCodegen_ClearScratchCache(c);
    if (c->ir->ins[v.value].rep == _PyJIT_REP_F64) {
        int x = use_xmm(c, v.value, XMM_SCRATCH_A);
        x64_movsd_store(&c->a, x, RSP, disp);
        return;
    }
    int32_t imm;
    if (const_imm32(c, v.value, &imm)) {
        x64_store_imm32(&c->a, imm, RSP, NO_INDEX, 1, disp, 8);
        return;
    }
    x64_store(&c->a, use_gpr(c, v.value, R11), RSP, NO_INDEX, 1, disp, 8);
}

/* Compare whether word v is an inline float without any 64-bit immediate:
 * since Py_DOUBLE_OFFSET == 1 << 49 and Py_INT_BASE == 0x7FFC << 49 are both
 * multiples of 2**49, Py_DOUBLE_OFFSET <= v < Py_INT_BASE holds iff
 * (v >> 49) - 1 < (Py_INT_BASE >> 49) - 1 (CC_B). */
static void
inline_float_cmp(_PyJitCodegen *c, _PyJitRef v)
{
    static_assert(Py_DOUBLE_OFFSET == ((uintptr_t)1 << 49),
                  "inline_float_cmp assumes Py_DOUBLE_OFFSET == 1 << 49");
    static_assert(Py_INT_BASE == ((uintptr_t)0x7FFC << 49),
                  "inline_float_cmp assumes Py_INT_BASE == 0x7FFC << 49");
    x64_mov_rr(&c->a, R10, use_gpr(c, v, R10));
    x64_shr_imm(&c->a, R10, 49);
    x64_sub_imm(&c->a, R10, 1);
    x64_cmp_imm(&c->a, R10, (int32_t)((Py_INT_BASE >> 49) - 1));
}

static void
lower_val(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitIR *ir = c->ir;
    int dst;
    switch (ins->op) {
        case _PyJIT_OP_val_BothInlineInt: {
            /* (a & b) >= Py_INT_BASE iff (~(a & b)) >> (64 - Py_INT_SHIFT) == 0 */
            _PyJitV_val_BothInlineInt v = _PyJitV_val_BothInlineInt_of(ir, k);
            x64_mov_rr(&c->a, R10, use_gpr(c, v.a, R10));
            if (v.a != v.b) {
                x64_and_rr(&c->a, R10, use_gpr(c, v.b, R11));
            }
            x64_not_r(&c->a, R10);
            x64_shr_imm(&c->a, R10, 64 - Py_INT_SHIFT);
            test_done(c, k, CC_E);
            return;
        }
        case _PyJIT_OP_val_BothInlineFloat: {
            _PyJitV_val_BothInlineFloat v = _PyJitV_val_BothInlineFloat_of(ir, k);
            if (v.a == v.b) {
                inline_float_cmp(c, v.a);
                test_done(c, k, CC_B);
                return;
            }
            /* Short-circuit leaving CC_B (CF=1) iff both are inline floats */
            inline_float_cmp(c, v.a);
            uint32_t fail = x64_jcc_short_fwd(&c->a, CC_AE);
            inline_float_cmp(c, v.b);
            x64_patch_short_fwd(&c->a, fail);
            test_done(c, k, CC_B);
            return;
        }
        case _PyJIT_OP_val_IsObject: {
            /* bits < 2**48; use R11 so R10's cached constant base survives */
            _PyJitV_val_IsObject v = _PyJitV_val_IsObject_of(ir, k);
            x64_mov_rr(&c->a, R11, use_gpr(c, v.v, R11));
            x64_shr_imm(&c->a, R11, 48);
            test_done(c, k, CC_E);
            return;
        }
        case _PyJIT_OP_val_IsTaggedIndex: {
            /* bits - Py_INDEX_BASE < 2**48 iff (bits >> 48) == 1 */
            static_assert(Py_INDEX_BASE == ((uintptr_t)1 << 48),
                          "val.IsTaggedIndex assumes Py_INDEX_BASE == 1 << 48");
            _PyJitV_val_IsTaggedIndex v = _PyJitV_val_IsTaggedIndex_of(ir, k);
            x64_mov_rr(&c->a, R10, use_gpr(c, v.c, R10));
            x64_shr_imm(&c->a, R10, 48);
            x64_cmp_imm(&c->a, R10, 1);
            test_done(c, k, CC_E);
            return;
        }
        case _PyJIT_OP_val_IntOutsideInline: {
            /* The int64 differs from its low 51 bits sign-extended */
            _PyJitV_val_IntOutsideInline v = _PyJitV_val_IntOutsideInline_of(ir, k);
            x64_mov_rr(&c->a, R10, use_gpr(c, v.v, R10));
            x64_mov_rr(&c->a, R11, R10);
            x64_shl_imm(&c->a, R11, Py_INT_SHIFT);
            x64_sar_imm(&c->a, R11, Py_INT_SHIFT);
            x64_cmp_rr(&c->a, R10, R11);
            test_done(c, k, CC_NE);
            return;
        }
        case _PyJIT_OP_val_Present: {
            int r = use_gpr(c, _PyJitV_val_Present_of(ir, k).m, R10);
            x64_test_rr(&c->a, r, r);
            test_done(c, k, CC_NE);
            return;
        }
        case _PyJIT_OP_val_OwnerPresent: {
            int r = use_gpr(c, _PyJitV_val_OwnerPresent_of(ir, k).m, R10);
            x64_test_rr(&c->a, r, r);
            test_done(c, k, CC_NE);
            return;
        }
        case _PyJIT_OP_val_Same: {
            /* PyValue_Is(a, b): ((a ^ b) & ~(uintptr_t)(a < Py_PTR_LIMIT)) == 0.
             * Bit 0 (Py_TAG_REFCNT) is ignored only in pointer space
             * (a < Py_PTR_LIMIT, i.e., top 16 bits zero), never for inline
             * ints/floats/indices. */
            static_assert(Py_PTR_LIMIT == ((uintptr_t)1 << 48),
                          "val.Same assumes Py_PTR_LIMIT == 1 << 48");
            static_assert(Py_TAG_REFCNT == 1,
                          "val.Same assumes Py_TAG_REFCNT is bit 0");
            _PyJitV_val_Same v = _PyJitV_val_Same_of(ir, k);
            int known_ptr = 0;
            int known_nonptr = 0;
            if (c->facts.ir != NULL) {
                const _PyJitFactSet obj_bit = _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT);
                if (_PyJitFacts_Has(&c->facts, v.a, obj_bit, k) ||
                    _PyJitFacts_Has(&c->facts, v.b, obj_bit, k))
                {
                    known_ptr = 1;
                }
                else if (_PyJitFacts_Has(&c->facts, v.a,
                             _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT), k) ||
                         _PyJitFacts_Has(&c->facts, v.a,
                             _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT), k) ||
                         _PyJitFacts_Has(&c->facts, v.a,
                             _PyJIT_FACT_BIT(_PyJIT_FACT_TAGGED_INDEX), k) ||
                         _PyJitFacts_Has(&c->facts, v.b,
                             _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT), k) ||
                         _PyJitFacts_Has(&c->facts, v.b,
                             _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT), k) ||
                         _PyJitFacts_Has(&c->facts, v.b,
                             _PyJIT_FACT_BIT(_PyJIT_FACT_TAGGED_INDEX), k))
                {
                    known_nonptr = 1;
                }
            }
            if (!known_ptr && !known_nonptr) {
                if (is_const(c, v.a)) {
                    uint64_t ca = (uint64_t)_PyJitV_trace_Const_of(ir, v.a).value;
                    known_ptr = ca < Py_PTR_LIMIT;
                    known_nonptr = !known_ptr;
                }
                else if (is_const(c, v.b)) {
                    uint64_t cb = (uint64_t)_PyJitV_trace_Const_of(ir, v.b).value;
                    known_ptr = cb < Py_PTR_LIMIT;
                    known_nonptr = !known_ptr;
                }
            }
            if (known_nonptr) {
                compare(c, k, v.a, v.b, CC_E);
                return;
            }
            if (known_ptr) {
                load_into(c, R11, v.b);
                x64_xor_rr(&c->a, R11, use_gpr(c, v.a, R10));
                x64_and_imm(&c->a, R11, ~(int32_t)Py_TAG_REFCNT);
                test_done(c, k, CC_E);
                return;
            }
            load_into(c, R10, v.a);
            load_into(c, R11, v.b);
            x64_xor_rr(&c->a, R11, R10);    // r11 = a ^ b
            x64_shr_imm(&c->a, R10, 48);    // ZF=1 iff a < Py_PTR_LIMIT
            x64_setcc(&c->a, CC_E, R10);    // r10 = (a < Py_PTR_LIMIT) ? 1 : 0
            x64_xor_imm(&c->a, R10, -1);    // r10 = ~is_pointer_space
            x64_test_rr(&c->a, R11, R10);   // ZF=1 iff masked diff == 0
            test_done(c, k, CC_E);
            return;
        }
        case _PyJIT_OP_arith_SameBool: {
            if (try_fuse_bool_cmp(c, k, ins)) {
                return;
            }
            _PyJitV_arith_SameBool v = _PyJitV_arith_SameBool_of(ir, k);
            compare(c, k, v.a, v.b, CC_E);
            return;
        }
        case _PyJIT_OP_val_AsObject:
            /* The pointer without the immortal tag */
            dst = def_reg(c, k);
            load_into(c, dst, _PyJitV_val_AsObject_of(ir, k).v);
            x64_and_imm(&c->a, dst, ~(int32_t)Py_TAG_REFCNT);
            break;
        case _PyJIT_OP_val_IntScaled:
            dst = def_reg(c, k);
            x64_mov_rr(&c->a, dst, use_gpr(c, _PyJitV_val_IntScaled_of(ir, k).v, R10));
            x64_shl_imm(&c->a, dst, Py_INT_SHIFT);
            break;
        case _PyJIT_OP_val_ScaleInt:
            dst = def_reg(c, k);
            x64_mov_rr(&c->a, dst, use_gpr(c, _PyJitV_val_ScaleInt_of(ir, k).v, R10));
            x64_shl_imm(&c->a, dst, Py_INT_SHIFT);
            break;
        case _PyJIT_OP_val_FromIntScaled: {
            dst = def_reg(c, k);
            x64_mov_rr(&c->a, dst, use_gpr(c, _PyJitV_val_FromIntScaled_of(ir, k).s, R10));
            x64_shr_imm(&c->a, dst, Py_INT_SHIFT);
            int creg = _PyJitCodegen_LoopConstReg(c, (uint64_t)Py_INT_BASE);
            if (creg >= 0) {
                x64_or_rr(&c->a, dst, creg);
            }
            else {
                x64_or_imm64(&c->a, dst, Py_INT_BASE);
            }
            break;
        }
        case _PyJIT_OP_val_FromInlineInt: {
            /* The low 51 bits under the inline int tag */
            dst = def_reg(c, k);
            x64_mov_rr(&c->a, dst, use_gpr(c, _PyJitV_val_FromInlineInt_of(ir, k).v, R10));
            x64_shl_imm(&c->a, dst, Py_INT_SHIFT);
            x64_shr_imm(&c->a, dst, Py_INT_SHIFT);
            int creg = _PyJitCodegen_LoopConstReg(c, (uint64_t)Py_INT_BASE);
            if (creg >= 0) {
                x64_or_rr(&c->a, dst, creg);
            }
            else {
                x64_or_imm64(&c->a, dst, Py_INT_BASE);
            }
            break;
        }
        case _PyJIT_OP_val_IntIndex:
            dst = def_reg(c, k);
            x64_mov_rr(&c->a, dst, use_gpr(c, _PyJitV_val_IntIndex_of(ir, k).k, R10));
            x64_shl_imm(&c->a, dst, Py_INT_SHIFT);
            x64_sar_imm(&c->a, dst, Py_INT_SHIFT);
            break;
        case _PyJIT_OP_val_ScaledIndex:
            dst = def_reg(c, k);
            x64_mov_rr(&c->a, dst, use_gpr(c, _PyJitV_val_ScaledIndex_of(ir, k).s, R10));
            x64_sar_imm(&c->a, dst, Py_INT_SHIFT);
            break;
        case _PyJIT_OP_val_UntagIndex:
            dst = def_reg(c, k);
            x64_mov_rr(&c->a, dst, use_gpr(c, _PyJitV_val_UntagIndex_of(ir, k).c, R10));
            x64_shl_imm(&c->a, dst, 16);
            x64_sar_imm(&c->a, dst, 16);
            break;
        case _PyJIT_OP_val_TagIndex: {
            dst = def_reg(c, k);
            x64_mov_rr(&c->a, dst, use_gpr(c, _PyJitV_val_TagIndex_of(ir, k).i, R10));
            x64_shl_imm(&c->a, dst, 16);
            x64_shr_imm(&c->a, dst, 16);
            int creg = _PyJitCodegen_LoopConstReg(c, (uint64_t)Py_INDEX_BASE);
            if (creg >= 0) {
                x64_or_rr(&c->a, dst, creg);
            }
            else {
                x64_or_imm64(&c->a, dst, Py_INDEX_BASE);
            }
            break;
        }
        case _PyJIT_OP_val_None: {
            dst = def_reg(c, k);
            int creg = _PyJitCodegen_LoopConstReg(c, PyValue_None.bits);
            if (creg >= 0) {
                x64_mov_rr(&c->a, dst, creg);
            }
            else {
                x64_mov_imm(&c->a, dst, (int64_t)PyValue_None.bits);
            }
            break;
        }
        case _PyJIT_OP_val_NullBorrow:
            dst = def_reg(c, k);
            x64_xor_rr32(&c->a, dst, dst);
            break;
        case _PyJIT_OP_val_MaybeBorrow:
            dst = def_reg(c, k);
            load_into(c, dst, _PyJitV_val_MaybeBorrow_of(ir, k).v);
            break;
        case _PyJIT_OP_val_AsDouble: {
            /* An inline float's bits less the offset, or an inline int's
             * value converted: by v's facts where it is lowered, the one
             * case they prove alone (jit.md 4.6) */
            _PyJitRef v = _PyJitV_val_AsDouble_of(ir, k).v;
            int x = def_reg(c, k);
            if (_PyJitCodegen_FactHas(c, v, _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT))) {
                int creg = _PyJitCodegen_LoopConstReg(c, (uint64_t)Py_DOUBLE_OFFSET);
                if (creg >= 0) {
                    x64_mov_rr(&c->a, R11, use_gpr(c, v, R10));
                    x64_sub_rr(&c->a, R11, creg);
                }
                else {
                    x64_mov_imm(&c->a, R11, -(int64_t)Py_DOUBLE_OFFSET);
                    x64_add_rr(&c->a, R11, use_gpr(c, v, R10));
                }
                x64_movq_to_xmm(&c->a, x, R11);
                def_done(c, k, x);
                return;
            }
            if (_PyJitCodegen_FactHas(c, v, _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT))) {
                x64_mov_rr(&c->a, R10, use_gpr(c, v, R10));
                x64_shl_imm(&c->a, R10, Py_INT_SHIFT);
                x64_sar_imm(&c->a, R10, Py_INT_SHIFT);
                x64_cvtsi2sd_rr(&c->a, x, R10);
                def_done(c, k, x);
                return;
            }
            x64_mov_rr(&c->a, R10, use_gpr(c, v, R10));
            x64_mov_rr(&c->a, R11, R10);
            x64_not_r(&c->a, R11);
            x64_shr_imm(&c->a, R11, 64 - Py_INT_SHIFT);
            uint32_t is_int = x64_jcc_short_fwd(&c->a, CC_E);
            int dreg = _PyJitCodegen_LoopConstReg(c, (uint64_t)Py_DOUBLE_OFFSET);
            if (dreg >= 0) {
                x64_sub_rr(&c->a, R10, dreg);
            }
            else {
                x64_sub_imm64(&c->a, R10, Py_DOUBLE_OFFSET);
            }
            x64_movq_to_xmm(&c->a, x, R10);
            uint32_t done = x64_jmp_short_fwd(&c->a);
            x64_patch_short_fwd(&c->a, is_int);
            x64_shl_imm(&c->a, R10, Py_INT_SHIFT);
            x64_sar_imm(&c->a, R10, Py_INT_SHIFT);
            x64_cvtsi2sd_rr(&c->a, x, R10);
            x64_patch_short_fwd(&c->a, done);
            def_done(c, k, x);
            return;
        }
        case _PyJIT_OP_val_FloatWord: {
            /* hit: the double's bits plus the offset; NaN exits */
            _PyJitV_val_FloatWord v = _PyJitV_val_FloatWord_of(ir, k);
            if (v.ncase != 0) {
                _PyTRACE_FAIL(c, "%%%u: val.FloatWord follows its cold case", k);
            }
            int e = _PyJitCodegen_NewExit(c, ins->snap);
            if (c->a.failed) {
                return;
            }
            _PyJitTarget_StressCheck(c, e);
            int x = use_xmm(c, v.z, XMM_SCRATCH_A);
            x64_ucomisd_rr(&c->a, x, x);
            x64_jcc(&c->a, CC_P, c->exits[e].label);
            if (c->uses != NULL && c->uses[k] == 0) {
                /* Only the NaN check: a home holds the double, and an
                 * exit or a flush boxes it (val.DoubleWord) */
                return;
            }
            dst = def_reg(c, k);
            x64_movq_from_xmm(&c->a, dst, x);
            int dreg = _PyJitCodegen_LoopConstReg(c, (uint64_t)Py_DOUBLE_OFFSET);
            if (dreg >= 0) {
                x64_add_rr(&c->a, dst, dreg);
            }
            else {
                x64_add_imm64(&c->a, dst, Py_DOUBLE_OFFSET);
            }
            break;
        }
        case _PyJIT_OP_val_DoubleWord: {
            /* The double's bits plus the offset: it is not NaN */
            int x = use_xmm(c, _PyJitV_val_DoubleWord_of(ir, k).z, XMM_SCRATCH_A);
            dst = def_reg(c, k);
            x64_movq_from_xmm(&c->a, dst, x);
            int dreg = _PyJitCodegen_LoopConstReg(c, (uint64_t)Py_DOUBLE_OFFSET);
            if (dreg >= 0) {
                x64_add_rr(&c->a, dst, dreg);
            }
            else {
                x64_add_imm64(&c->a, dst, Py_DOUBLE_OFFSET);
            }
            break;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s has no machine lowering", k, _PyJit_Ops[ins->op].name);
    }
    def_done(c, k, dst);
}

/* ---- Arithmetic, numeric and family dispatch ---- */

/* x = a OP b on doubles */
static void
binary_doubles(_PyJitCodegen *c, _PyJitRef k, _PyJitRef va, _PyJitRef vb, X64SdOp op)
{
    /* x = a, then x OP= b, each read from its register, its slot or the
     * constants in place.  x is not b's register: a result takes only
     * operand 0's (reuse). */
    int x = def_reg(c, k);
    _PyJitLoc b = c->cur[vb];
    if (b.where == _PyJIT_LOC_FPR && b.reg == x && va != vb) {
        _PyTRACE_FAIL(c, "%%%u: a double's result is in its second operand's register", k);
    }
    if (c->cur[va].where == _PyJIT_LOC_FPR) {
        x64_movsd_rr(&c->a, x, c->cur[va].reg);
    }
    else {
        use_xmm(c, va, x);
    }
    switch (b.where) {
        case _PyJIT_LOC_FPR:
            x64_sd_rr(&c->a, op, x, b.reg);
            break;
        case _PyJIT_LOC_CONST:
            x64_sd_const(c, op, x, b.spill);
            break;
        default:
            x64_sd_mem(&c->a, op, x, RSP, _PyJitCodegen_SpillDisp(c, b.spill));
            break;
    }
    def_done(c, k, x);
}

/* The exit that a primitive's unfollowed cases take (a fused guard, jit.md
 * 6.4): its label, or -1 after a failure */
static int
case_exit(_PyJitCodegen *c, _PyJitRef k, int64_t ncase)
{
    if (ncase != 0) {
        _PyJitAsm_Error(&c->a, "%%%u: %s follows a cold case", k,
                        _PyJit_Ops[c->ir->ins[k].op].name);
        return -1;
    }
    int e = _PyJitCodegen_NewExit(c, c->ir->ins[k].snap);
    if (c->a.failed) {
        return -1;
    }
    _PyJitTarget_StressCheck(c, e);
    return c->exits[e].label;
}

/* dst = a OP b, leaving through the exit on signed overflow (the fits case
 * of arith.AddChecked and arith.SubChecked) */
static void
checked_alu(_PyJitCodegen *c, _PyJitRef k, _PyJitRef a, _PyJitRef b, int64_t ncase,
            X64AluOp op)
{
    int exit = case_exit(c, k, ncase);
    if (exit < 0) {
        return;
    }
    int dst = def_reg(c, k);
    load_into(c, dst, a);
    alu_operand(c, op, dst, b);
    x64_jcc(&c->a, CC_O, exit);
    def_done(c, k, dst);
}

/* r10 = a and r11 = b, each loaded into its own scratch (shift()) */
static void
scratch_pair(_PyJitCodegen *c, _PyJitRef a, _PyJitRef b)
{
    x64_mov_rr(&c->a, R10, use_gpr(c, a, R10));
    x64_mov_rr(&c->a, R11, use_gpr(c, b, R11));
}

/* The int51s of r10 and r11, unscaled and divided as C does: r10 the
 * truncated quotient, rdx the remainder, r11 the divisor.  idiv writes rax
 * and rdx, which the op clobbers (its row): no value that lives across the
 * op is in them.  int51 division does not trap. */
static void
divide_scratch(_PyJitCodegen *c)
{
    x64_sar_imm(&c->a, R10, Py_INT_SHIFT);
    x64_sar_imm(&c->a, R11, Py_INT_SHIFT);
    x64_mov_rr(&c->a, RAX, R10);
    x64_cqo(&c->a);
    x64_idiv_r(&c->a, R11);
    x64_mov_rr(&c->a, R10, RAX);
}

/* The rows of Python/register_ops/lib/arith.rop whose C needs idiv or a variable-count shift,
 * arith.FoldFromEnd and val.CursorIsVacant: the instructions of their C
 * definitions, which test_trace_backend compares them with.  Every
 * unfollowed case leaves through the one exit, taken with nothing pushed. */
static void
lower_scaled(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitIR *ir = c->ir;
    switch (ins->op) {
        case _PyJIT_OP_arith_FoldFromEnd: {
            _PyJitV_arith_FoldFromEnd v = _PyJitV_arith_FoldFromEnd_of(ir, k);
            int dst = def_reg(c, k);
            load_into(c, dst, v.i);
            int32_t imm;
            if (const_imm32(c, v.n, &imm)) {
                x64_lea(&c->a, R11, dst, NO_INDEX, 1, imm);
            }
            else {
                int rn = v.n == v.i ? dst : use_gpr(c, v.n, R11);
                x64_lea(&c->a, R11, dst, rn, 1, 0);
            }
            x64_test_rr(&c->a, dst, dst);
            x64_cmov(&c->a, CC_S, dst, R11);
            def_done(c, k, dst);
            return;
        }
        case _PyJIT_OP_val_CursorIsVacant: {
            _PyJitV_val_CursorIsVacant v = _PyJitV_val_CursorIsVacant_of(ir, k);
            int r = use_gpr(c, v.c, R10);
            x64_test_rr(&c->a, r, r);       // PyValue_NULL_BITS is 0
            test_done(c, k, CC_E);
            return;
        }
        case _PyJIT_OP_arith_FloorDivChecked: {
            /* The quotient less one when the remainder is nonzero and its
             * sign (the dividend's) differs from the divisor's; a zero
             * divisor and the one quotient outside int51 exit */
            _PyJitV_arith_FloorDivChecked v = _PyJitV_arith_FloorDivChecked_of(ir, k);
            if (v.ncase == 0 && is_const(c, v.b)) {
                int64_t bimm = _PyJitV_trace_Const_of(ir, v.b).value;
                int64_t low_mask = ((int64_t)1 << Py_INT_SHIFT) - 1;
                int64_t b_un = bimm >> Py_INT_SHIFT;
                if ((bimm & low_mask) == 0 && b_un > 0 &&
                    ((uint64_t)b_un & ((uint64_t)b_un - 1u)) == 0)
                {
                    if (_PyTrace_IsStress(c->stress)) {
                        if (case_exit(c, k, v.ncase) < 0) {
                            return;
                        }
                    }
                    int shift = __builtin_ctzll((unsigned long long)b_un);
                    int dst = def_reg(c, k);
                    load_into(c, dst, v.a);
                    if (shift > 0) {
                        /* Two's-complement arithmetic right shift of (x << 13)
                         * by shift followed by clearing low 13 bits computes
                         * exact Python floor(x / 2^shift) << 13 for all int51
                         * values (positive, zero, and negative), never overflows. */
                        x64_sar_imm(&c->a, dst, (uint8_t)shift);
                        x64_and_imm(&c->a, dst, -((int32_t)1 << Py_INT_SHIFT));
                    }
                    def_done(c, k, dst);
                    return;
                }
            }
            int exit = case_exit(c, k, v.ncase);
            if (exit < 0) {
                return;
            }
            scratch_pair(c, v.a, v.b);
            x64_test_rr(&c->a, R11, R11);
            x64_jcc(&c->a, CC_E, exit);
            divide_scratch(c);
            x64_test_rr(&c->a, RDX, RDX);
            uint32_t exact1 = x64_jcc_short_fwd(&c->a, CC_E);
            x64_xor_rr(&c->a, RDX, R11);
            uint32_t exact2 = x64_jcc_short_fwd(&c->a, CC_NS);
            x64_sub_imm(&c->a, R10, 1);
            x64_patch_short_fwd(&c->a, exact1);
            x64_patch_short_fwd(&c->a, exact2);
            x64_mov_rr(&c->a, R11, R10);
            x64_shl_imm(&c->a, R11, Py_INT_SHIFT);
            x64_sar_imm(&c->a, R11, Py_INT_SHIFT);
            x64_cmp_rr(&c->a, R11, R10);
            x64_jcc(&c->a, CC_NE, exit);
            break;
        }
        case _PyJIT_OP_arith_ModScaled: {
            /* The remainder plus the divisor when it is nonzero and the
             * signs differ; a zero divisor exits */
            _PyJitV_arith_ModScaled v = _PyJitV_arith_ModScaled_of(ir, k);
            if (v.ncase == 0 && is_const(c, v.b)) {
                int64_t bimm = _PyJitV_trace_Const_of(ir, v.b).value;
                int64_t low_mask = ((int64_t)1 << Py_INT_SHIFT) - 1;
                int64_t b_un = bimm >> Py_INT_SHIFT;
                if ((bimm & low_mask) == 0 && b_un > 0 &&
                    ((uint64_t)b_un & ((uint64_t)b_un - 1u)) == 0)
                {
                    if (_PyTrace_IsStress(c->stress)) {
                        if (case_exit(c, k, v.ncase) < 0) {
                            return;
                        }
                    }
                    int shift = __builtin_ctzll((unsigned long long)b_un);
                    int dst = def_reg(c, k);
                    if (shift == 0) {
                        x64_xor_rr(&c->a, dst, dst);
                    }
                    else {
                        uint64_t mask = (((uint64_t)1 << shift) - 1u) << Py_INT_SHIFT;
                        load_into(c, dst, v.a);
                        if (mask <= (uint64_t)INT32_MAX) {
                            x64_and_imm(&c->a, dst, (int32_t)mask);
                        }
                        else {
                            x64_mov_imm(&c->a, R11, (int64_t)mask);
                            x64_and_rr(&c->a, dst, R11);
                        }
                    }
                    def_done(c, k, dst);
                    return;
                }
            }
            int exit = case_exit(c, k, v.ncase);
            if (exit < 0) {
                return;
            }
            scratch_pair(c, v.a, v.b);
            x64_test_rr(&c->a, R11, R11);
            x64_jcc(&c->a, CC_E, exit);
            divide_scratch(c);
            x64_test_rr(&c->a, RDX, RDX);
            uint32_t done1 = x64_jcc_short_fwd(&c->a, CC_E);
            x64_mov_rr(&c->a, R10, RDX);
            x64_xor_rr(&c->a, R10, R11);
            uint32_t done2 = x64_jcc_short_fwd(&c->a, CC_NS);
            x64_add_rr(&c->a, RDX, R11);
            x64_patch_short_fwd(&c->a, done1);
            x64_patch_short_fwd(&c->a, done2);
            x64_mov_rr(&c->a, R10, RDX);
            break;
        }
        case _PyJIT_OP_arith_LshiftChecked: {
            /* A negative count, a count of 64 or more of a nonzero operand,
             * and a shift that loses bits exit.  The scaled operand shifts
             * as the unscaled one would. */
            _PyJitV_arith_LshiftChecked v = _PyJitV_arith_LshiftChecked_of(ir, k);
            if (v.ncase == 0 && is_const(c, v.b)) {
                int64_t bimm = _PyJitV_trace_Const_of(ir, v.b).value;
                int64_t low_mask = ((int64_t)1 << Py_INT_SHIFT) - 1;
                int64_t cnt = bimm >> Py_INT_SHIFT;
                if ((bimm & low_mask) == 0 && cnt >= 0) {
                    if (cnt == 0) {
                        if (_PyTrace_IsStress(c->stress)) {
                            if (case_exit(c, k, v.ncase) < 0) {
                                return;
                            }
                        }
                        int dst = def_reg(c, k);
                        load_into(c, dst, v.a);
                        def_done(c, k, dst);
                        return;
                    }
                    int exit = case_exit(c, k, v.ncase);
                    if (exit < 0) {
                        return;
                    }
                    load_into(c, R11, v.a);
                    if (cnt >= 64 - Py_INT_SHIFT) {
                        /* Only 0 << cnt fits in int51 when cnt >= 51. */
                        x64_test_rr(&c->a, R11, R11);
                        x64_jcc(&c->a, CC_NE, exit);
                        int dst = def_reg(c, k);
                        x64_xor_rr(&c->a, dst, dst);
                        def_done(c, k, dst);
                        return;
                    }
                    x64_mov_rr(&c->a, R10, R11);
                    x64_shl_imm(&c->a, R10, (uint8_t)cnt);
                    x64_sar_imm(&c->a, R10, (uint8_t)cnt);
                    x64_cmp_rr(&c->a, R10, R11);
                    x64_jcc(&c->a, CC_NE, exit);
                    x64_shl_imm(&c->a, R11, (uint8_t)cnt);
                    int dst = def_reg(c, k);
                    x64_mov_rr(&c->a, dst, R11);
                    def_done(c, k, dst);
                    return;
                }
            }
            int exit = case_exit(c, k, v.ncase);
            if (exit < 0) {
                return;
            }
            scratch_pair(c, v.a, v.b);
            x64_test_rr(&c->a, R11, R11);
            x64_jcc(&c->a, CC_S, exit);
            x64_sar_imm(&c->a, R11, Py_INT_SHIFT);
            x64_test_rr(&c->a, R10, R10);
            uint32_t zero = x64_jcc_short_fwd(&c->a, CC_E);
            x64_cmp_imm(&c->a, R11, 63);
            x64_jcc(&c->a, CC_G, exit);
            /* r10 = (a << count) >> count - a, which is 0 when the shift
             * fits; r11 = a << count.  The count is in cl, which the op
             * clobbers (its row). */
            x64_mov_rr(&c->a, RCX, R11);
            x64_mov_rr(&c->a, R11, R10);
            x64_shl_cl(&c->a, R10);
            x64_sar_cl(&c->a, R10);
            x64_sub_rr(&c->a, R10, R11);
            x64_shl_cl(&c->a, R11);
            x64_test_rr(&c->a, R10, R10);
            x64_jcc(&c->a, CC_NE, exit);
            x64_mov_rr(&c->a, R10, R11);
            x64_patch_short_fwd(&c->a, zero);
            int dst = def_reg(c, k);
            x64_mov_rr(&c->a, dst, R10);
            def_done(c, k, dst);
            return;
        }
        case _PyJIT_OP_arith_RshiftScaled: {
            /* The arithmetic shift by min(count, 63), floored to a scaled
             * int; a negative count exits */
            _PyJitV_arith_RshiftScaled v = _PyJitV_arith_RshiftScaled_of(ir, k);
            if (v.ncase == 0 && is_const(c, v.b)) {
                int64_t bimm = _PyJitV_trace_Const_of(ir, v.b).value;
                int64_t low_mask = ((int64_t)1 << Py_INT_SHIFT) - 1;
                int64_t cnt = bimm >> Py_INT_SHIFT;
                if ((bimm & low_mask) == 0 && cnt >= 0) {
                    if (_PyTrace_IsStress(c->stress)) {
                        if (case_exit(c, k, v.ncase) < 0) {
                            return;
                        }
                    }
                    int sh = cnt > 63 ? 63 : (int)cnt;
                    int dst = def_reg(c, k);
                    load_into(c, dst, v.a);
                    if (sh > 0) {
                        x64_sar_imm(&c->a, dst, (uint8_t)sh);
                        x64_and_imm(&c->a, dst, -((int32_t)1 << Py_INT_SHIFT));
                    }
                    def_done(c, k, dst);
                    return;
                }
            }
            int exit = case_exit(c, k, v.ncase);
            if (exit < 0) {
                return;
            }
            scratch_pair(c, v.a, v.b);
            x64_test_rr(&c->a, R11, R11);
            x64_jcc(&c->a, CC_S, exit);
            x64_sar_imm(&c->a, R11, Py_INT_SHIFT);
            x64_cmp_imm(&c->a, R11, 63);
            uint32_t counted = x64_jcc_short_fwd(&c->a, CC_LE);
            x64_mov_imm(&c->a, R11, 63);
            x64_patch_short_fwd(&c->a, counted);
            x64_mov_rr(&c->a, RCX, R11);
            x64_sar_cl(&c->a, R10);
            x64_and_imm(&c->a, R10, -((int32_t)1 << Py_INT_SHIFT));
            int dst = def_reg(c, k);
            x64_mov_rr(&c->a, dst, R10);
            def_done(c, k, dst);
            return;
        }
        default:
            Py_UNREACHABLE();
    }
    /* FloorDivChecked and ModScaled: r10 is the unscaled result */
    int dst = def_reg(c, k);
    x64_mov_rr(&c->a, dst, R10);
    x64_shl_imm(&c->a, dst, Py_INT_SHIFT);
    def_done(c, k, dst);
}

/* The numeric primitives of Python/register_ops/lib/arith.rop and the truth tests
 * of Python/register_ops/truth.rop on words and Bools */
static void
lower_numeric(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitIR *ir = c->ir;
    switch (ins->op) {
        case _PyJIT_OP_arith_MulChecked: {
            /* The scaled a times the unscaled b, in r11 */
            _PyJitV_arith_MulChecked v = _PyJitV_arith_MulChecked_of(ir, k);
            int exit = case_exit(c, k, v.ncase);
            if (exit < 0) {
                return;
            }
            x64_mov_rr(&c->a, R11, use_gpr(c, v.b, R11));
            x64_sar_imm(&c->a, R11, Py_INT_SHIFT);
            int ra = use_gpr(c, v.a, R10);
            x64_imul_rr(&c->a, R11, ra);
            x64_jcc(&c->a, CC_O, exit);
            int dst = def_reg(c, k);
            x64_mov_rr(&c->a, dst, R11);
            def_done(c, k, dst);
            return;
        }
        case _PyJIT_OP_arith_NegChecked: {
            _PyJitV_arith_NegChecked v = _PyJitV_arith_NegChecked_of(ir, k);
            int exit = case_exit(c, k, v.ncase);
            if (exit < 0) {
                return;
            }
            int dst = def_reg(c, k);
            x64_mov_rr(&c->a, dst, use_gpr(c, v.a, R10));
            x64_neg_r(&c->a, dst);
            x64_jcc(&c->a, CC_O, exit);
            def_done(c, k, dst);
            return;
        }
        case _PyJIT_OP_arith_IntToDouble: {
            _PyJitV_arith_IntToDouble v = _PyJitV_arith_IntToDouble_of(ir, k);
            x64_mov_rr(&c->a, R10, use_gpr(c, v.a, R10));
            x64_sar_imm(&c->a, R10, Py_INT_SHIFT);
            int x = def_reg(c, k);
            x64_cvtsi2sd_rr(&c->a, x, R10);
            def_done(c, k, x);
            return;
        }
        case _PyJIT_OP_arith_DivDoubles: {
            /* A divisor of +-0.0 (its bits but the sign zero) exits */
            _PyJitV_arith_DivDoubles v = _PyJitV_arith_DivDoubles_of(ir, k);
            int exit = case_exit(c, k, v.ncase);
            if (exit < 0) {
                return;
            }
            x64_movq_from_xmm(&c->a, R10, use_xmm(c, v.b, XMM_SCRATCH_B));
            x64_shl_imm(&c->a, R10, 1);
            x64_jcc(&c->a, CC_E, exit);
            binary_doubles(c, k, v.a, v.b, X64_SD_DIV);
            return;
        }
        case _PyJIT_OP_arith_AbsDouble: {
            /* The sign bit cleared: shifted out and back */
            _PyJitV_arith_AbsDouble v = _PyJitV_arith_AbsDouble_of(ir, k);
            x64_movq_from_xmm(&c->a, R10, use_xmm(c, v.a, XMM_SCRATCH_A));
            x64_shl_imm(&c->a, R10, 1);
            x64_shr_imm(&c->a, R10, 1);
            int x = def_reg(c, k);
            x64_movq_to_xmm(&c->a, x, R10);
            def_done(c, k, x);
            return;
        }
        case _PyJIT_OP_arith_NegDouble: {
            /* The sign bit flipped: -0.0 for 0.0 */
            _PyJitV_arith_NegDouble v = _PyJitV_arith_NegDouble_of(ir, k);
            x64_movq_from_xmm(&c->a, R10, use_xmm(c, v.a, XMM_SCRATCH_A));
            x64_mov_imm(&c->a, R11, INT64_MIN);
            x64_xor_rr(&c->a, R10, R11);
            int x = def_reg(c, k);
            x64_movq_to_xmm(&c->a, x, R10);
            def_done(c, k, x);
            return;
        }
        case _PyJIT_OP_arith_EqDoubles: {
            /* Equal and ordered: ZF set, PF clear.  Short-circuit != (ZF=0),
             * else setp r10b; test r10b, r10b leaves ZF=1 iff PF=0 (CC_E). */
            _PyJitV_arith_EqDoubles v = _PyJitV_arith_EqDoubles_of(ir, k);
            int a = use_xmm(c, v.a, XMM_SCRATCH_A);
            int b = use_xmm(c, v.b, XMM_SCRATCH_B);
            x64_ucomisd_rr(&c->a, a, b);
            uint32_t ne = x64_jcc_short_fwd(&c->a, CC_NE);
            x64_setcc_byte(&c->a, CC_P, R10);
            x64_test_r8(&c->a, R10);
            x64_patch_short_fwd(&c->a, ne);
            test_done(c, k, CC_E);
            return;
        }
        case _PyJIT_OP_arith_LtDoubles: {
            /* a < b as b above a: false when unordered (CF set) */
            _PyJitV_arith_LtDoubles v = _PyJitV_arith_LtDoubles_of(ir, k);
            int a = use_xmm(c, v.a, XMM_SCRATCH_A);
            int b = use_xmm(c, v.b, XMM_SCRATCH_B);
            x64_ucomisd_rr(&c->a, b, a);
            test_done(c, k, CC_A);
            return;
        }
        case _PyJIT_OP_arith_LeDoubles: {
            _PyJitV_arith_LeDoubles v = _PyJitV_arith_LeDoubles_of(ir, k);
            int a = use_xmm(c, v.a, XMM_SCRATCH_A);
            int b = use_xmm(c, v.b, XMM_SCRATCH_B);
            x64_ucomisd_rr(&c->a, b, a);
            test_done(c, k, CC_AE);
            return;
        }
        case _PyJIT_OP_arith_DoubleNonzero: {
            /* Any bit but the sign: NaN is true */
            _PyJitV_arith_DoubleNonzero v = _PyJitV_arith_DoubleNonzero_of(ir, k);
            x64_movq_from_xmm(&c->a, R10, use_xmm(c, v.a, XMM_SCRATCH_A));
            x64_shl_imm(&c->a, R10, 1);
            test_done(c, k, CC_NE);
            return;
        }
        case _PyJIT_OP_val_FloatOperands: {
            /* Two inline numbers (bits >= Py_DOUBLE_OFFSET) that are not two
             * inline ints ((a & b) >= Py_INT_BASE).  Zero 64-bit immediates;
             * short-circuits into flags so the following guard/branch fuses. */
            static_assert(Py_DOUBLE_OFFSET == ((uintptr_t)1 << 49),
                          "val.FloatOperands assumes Py_DOUBLE_OFFSET == 1 << 49");
            _PyJitV_val_FloatOperands v = _PyJitV_val_FloatOperands_of(ir, k);
            if (v.a == v.b) {
                inline_float_cmp(c, v.a);
                test_done(c, k, CC_B);
                return;
            }
            x64_mov_rr(&c->a, R10, use_gpr(c, v.a, R10));
            x64_shr_imm(&c->a, R10, 49);
            uint32_t fail_a = x64_jcc_short_fwd(&c->a, CC_E);
            x64_mov_rr(&c->a, R10, use_gpr(c, v.b, R10));
            x64_shr_imm(&c->a, R10, 49);
            uint32_t fail_b = x64_jcc_short_fwd(&c->a, CC_E);
            x64_mov_rr(&c->a, R10, use_gpr(c, v.a, R10));
            x64_and_rr(&c->a, R10, use_gpr(c, v.b, R11));
            x64_not_r(&c->a, R10);
            x64_shr_imm(&c->a, R10, 64 - Py_INT_SHIFT);
            x64_patch_short_fwd(&c->a, fail_a);
            x64_patch_short_fwd(&c->a, fail_b);
            test_done(c, k, CC_NE);
            return;
        }
        case _PyJIT_OP_val_ExactBool: {
            _PyJitV_val_ExactBool v = _PyJitV_val_ExactBool_of(ir, k);
            uint64_t tbits = PyValue_True.bits;
            uint64_t fbits = PyValue_False.bits;
            uint64_t diff_mask = tbits ^ fbits;
            int r = use_gpr(c, v.v, R10);
            if (diff_mask != 0 && (diff_mask & (diff_mask - 1)) == 0 &&
                diff_mask <= (uint64_t)INT32_MAX) {
                /* True and False differ in a single bit: (v | mask) == (T | mask) */
                x64_mov_rr(&c->a, R10, r);
                x64_or_imm(&c->a, R10, (int32_t)diff_mask);
                x64_cmp_word(&c->a, R10, tbits | diff_mask);
                test_done(c, k, CC_E);
                return;
            }
            x64_cmp_word(&c->a, r, tbits);
            uint32_t yes = x64_jcc_short_fwd(&c->a, CC_E);
            int64_t delta = (int64_t)(fbits - tbits);
            if ((int64_t)tbits != (int32_t)(int64_t)tbits &&
                (int64_t)fbits != (int32_t)(int64_t)fbits &&
                delta >= INT32_MIN && delta <= INT32_MAX) {
                x64_add_imm(&c->a, R11, (int32_t)delta);
                x64_cmp_rr(&c->a, r, R11);
            }
            else {
                x64_cmp_word(&c->a, r, fbits);
            }
            x64_patch_short_fwd(&c->a, yes);
            test_done(c, k, CC_E);
            return;
        }
        case _PyJIT_OP_val_BoolIsTrue: {
            _PyJitV_val_BoolIsTrue v = _PyJitV_val_BoolIsTrue_of(ir, k);
            int r = use_gpr(c, v.v, R10);
            int creg = _PyJitCodegen_LoopConstReg(c, PyValue_True.bits);
            if (creg >= 0) {
                x64_cmp_rr(&c->a, r, creg);
            }
            else {
                x64_cmp_word(&c->a, r, PyValue_True.bits);
            }
            test_done(c, k, CC_E);
            return;
        }
        case _PyJIT_OP_val_ExactNone: {
            _PyJitV_val_ExactNone v = _PyJitV_val_ExactNone_of(ir, k);
            int r = use_gpr(c, v.v, R10);
            int creg = _PyJitCodegen_LoopConstReg(c, PyValue_None.bits);
            if (creg >= 0) {
                x64_cmp_rr(&c->a, r, creg);
            }
            else {
                x64_cmp_word(&c->a, r, PyValue_None.bits);
            }
            test_done(c, k, CC_E);
            return;
        }
        case _PyJIT_OP_val_NotNone: {
            _PyJitV_val_NotNone v = _PyJitV_val_NotNone_of(ir, k);
            int r = use_gpr(c, v.v, R10);
            int creg = _PyJitCodegen_LoopConstReg(c, PyValue_None.bits);
            if (creg >= 0) {
                x64_cmp_rr(&c->a, r, creg);
            }
            else {
                x64_cmp_word(&c->a, r, PyValue_None.bits);
            }
            test_done(c, k, CC_NE);
            return;
        }
        case _PyJIT_OP_val_TruthObject: {
            /* True when t differs from invert, else False: the flags first,
             * then the two words, which do not change them */
            _PyJitV_val_TruthObject v = _PyJitV_val_TruthObject_of(ir, k);
            int rt = use_gpr(c, v.t, R10);
            int cc = CC_NE;
            int32_t invert;
            if (const_imm32(c, v.invert, &invert)) {
                x64_test_rr(&c->a, rt, rt);
                cc = invert ? CC_E : CC_NE;
            }
            else {
                x64_mov_rr(&c->a, R10, rt);
                x64_xor_rr(&c->a, R10, use_gpr(c, v.invert, R11));
            }
            int dst = def_reg(c, k);
            x64_mov_imm(&c->a, dst, (int64_t)PyValue_False.bits);
            int64_t delta = (int64_t)(PyValue_True.bits - PyValue_False.bits);
            if (delta >= INT32_MIN && delta <= INT32_MAX) {
                x64_lea(&c->a, R11, dst, NO_INDEX, 1, (int32_t)delta);
            }
            else {
                x64_mov_imm(&c->a, R11, (int64_t)PyValue_True.bits);
            }
            x64_cmov(&c->a, cc, dst, R11);
            def_done(c, k, dst);
            return;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s has no machine lowering", k, _PyJit_Ops[ins->op].name);
    }
}

/* The trace's own ops, and frame.MarkDeparture */
static void
lower_trace(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitIR *ir = c->ir;
    switch (ins->op) {
        case _PyJIT_OP_trace_Const:
            /* No code: a use loads or encodes it (_PyJIT_LOC_CONST) */
            return;
        case _PyJIT_OP_trace_Slot:
            lower_slot(c, k, ins);
            return;
        case _PyJIT_OP_trace_TplLoad:
            lower_tpl_load(c, k, ins);
            return;
        case _PyJIT_OP_trace_TplStore:
            lower_tpl_store(c, ins);
            return;
        case _PyJIT_OP_trace_Thread:
        case _PyJIT_OP_trace_Frame: {
            int pinned = ins->op == _PyJIT_OP_trace_Thread
                ? _PyJitCodegen_PinnedThread(c)
                : _PyJitCodegen_PinnedFrame(c);
            if (pinned >= 0) {
                assert(c->cur[k].where == _PyJIT_LOC_GPR && c->cur[k].reg == pinned);
                return;
            }
            int dst = def_reg(c, k);
            x64_load(&c->a, dst, RSP, NO_INDEX, 1,
                     _PyJitCodegen_FrameDisp(c, ins->op == _PyJIT_OP_trace_Thread
                                                  ? _PyTRACE_FRAME_TSTATE : _PyTRACE_FRAME_FRAME),
                     8, 0);
            def_done(c, k, dst);
            return;
        }
        case _PyJIT_OP_trace_Arg:
            x64_load(&c->a, R11, RSP, NO_INDEX, 1, _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8, 0);
            if (ins->rep == _PyJIT_REP_F64) {
                int x = def_reg(c, k);
                x64_movsd_load(&c->a, x, R11, (int32_t)(8 * _PyJitV_trace_Arg_of(ir, k).index));
                def_done(c, k, x);
            }
            else {
                int dst = def_reg(c, k);
                x64_load(&c->a, dst, R11, NO_INDEX, 1,
                         (int32_t)(8 * _PyJitV_trace_Arg_of(ir, k).index), 8, 0);
                def_done(c, k, dst);
            }
            return;
        case _PyJIT_OP_trace_Result: {
            _PyJitV_trace_Result v = _PyJitV_trace_Result_of(ir, k);
            x64_load(&c->a, R11, RSP, NO_INDEX, 1, _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_FRAME), 8, 0);
            if (ir->ins[v.value].rep == _PyJIT_REP_F64) {
                x64_movsd_store(&c->a, use_xmm(c, v.value, XMM_SCRATCH_A), R11, (int32_t)(8 * v.index));
            }
            else {
                int32_t imm;
                if (const_imm32(c, v.value, &imm)) {
                    x64_store_imm32(&c->a, imm, R11, NO_INDEX, 1, (int32_t)(8 * v.index), 8);
                }
                else {
                    x64_store(&c->a, use_gpr(c, v.value, R10), R11, NO_INDEX, 1,
                              (int32_t)(8 * v.index), 8);
                }
            }
            return;
        }
        case _PyJIT_OP_trace_Return:
            x64_xor_rr32(&c->a, RAX, RAX);
            _PyJitX64_EmitEpilogue(&c->a, _PyJitCodegen_EntryAbi(c),
                                   c->frame_size, c->npushes, 1);
            x64_ret(&c->a);
            _PyJitX64_EmitEpilogueCfiRestore(&c->a, c->frame_size, c->npushes, 1);
            return;
        case _PyJIT_OP_trace_Loop:
            _PyJitCodegen_MovesToPhis(c, 0);
            _PyJitCodegen_EmitLoopConsts(c);
            _PyJitAsm_Bind(&c->a, c->loop_label);
            _PyJitCodegen_ClearScratchCache(c);
            if (ins->imm > 1 && ins->imm <= 127 && c->trace->iterations != NULL) {
                /* Unrolled loop body executes ins->imm logical iterations per
                 * backedge; R10/R11 are scratch registers outside regalloc. */
                x64_mov_imm(&c->a, R10, (int64_t)(uintptr_t)c->trace->iterations);
                x64_load(&c->a, R11, R10, NO_INDEX, 1, 0, 4, 0);
                x64_add_imm32(&c->a, R11, (int32_t)ins->imm);
                x64_store(&c->a, R11, R10, NO_INDEX, 1, 0, 4);
            }
            else {
                _PyJitTarget_CountPass(c);
            }
            return;
        case _PyJIT_OP_trace_Phi:
            return;
        case _PyJIT_OP_frame_MarkDeparture: {
            /* IR_MARK_DEPARTURE(): set tstate->jit_departing = 1 whenever
             * emitted in IR (trace expansion does not emit this op). */
            int ts = _PyJitCodegen_PinnedThread(c);
            if (ts < 0) {
                ts = R11;
                x64_load(&c->a, R11, RSP, NO_INDEX, 1,
                         _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8, 0);
            }
            /* mov byte [ts + offsetof(_PyThreadStateImpl, jit_departing)], 1 */
            x64_store_imm32(&c->a, 1, ts, NO_INDEX, 1,
                            (int32_t)offsetof(_PyThreadStateImpl, jit_departing), 1);
            return;
        }
        case _PyJIT_OP_trace_Guard: {
            int e = _PyJitCodegen_NewExit(c, ins->snap);
            if (c->a.failed) {
                return;
            }
            _PyJitRef cond = _PyJitV_trace_Guard_of(ir, k).cond;
            if (c->fused_value == cond) {
                c->fused_value = _PyJIT_NO_REF;
                if (c->fused_cc < 0) {
                    /* Failure is checked directly inside the preceding
                     * _PyJIT_COLD_CALL1 .cold stub; hot path needs no branch. */
                    if (!c->a.failed) {
                        assert(c->ncolds > 0 &&
                               c->colds[c->ncolds - 1].kind == _PyJIT_COLD_CALL1);
                        c->colds[c->ncolds - 1].exit = c->exits[e].label;
                    }
                    return;
                }
                x64_jcc(&c->a, x64_negate_cc(c->fused_cc), c->exits[e].label);
                return;
            }
            _PyJitTarget_StressCheck(c, e);
            int r = use_gpr(c, cond, R10);
            x64_test_rr(&c->a, r, r);
            x64_jcc(&c->a, CC_E, c->exits[e].label);
            return;
        }
        case _PyJIT_OP_trace_PollGuard: {
            int e = _PyJitCodegen_NewExit(c, ins->snap);
            if (c->a.failed) {
                return;
            }
            _PyJitTarget_StressCheck(c, e);
            int ts = _PyJitCodegen_PinnedThread(c);
            if (ts < 0) {
                ts = R11;
                x64_load(&c->a, R11, RSP, NO_INDEX, 1,
                         _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8, 0);
            }
            /* test qword [ts + eval_breaker], events mask */
            x64_test_mem64_imm32(&c->a, ts, (int32_t)offsetof(PyThreadState, eval_breaker),
                                 (int32_t)_PY_EVAL_EVENTS_MASK);
            x64_jcc(&c->a, CC_NE, c->exits[e].label);
            return;
        }
        case _PyJIT_OP_trace_Exit:
        case _PyJIT_OP_trace_Link: {
            /* A link leaves as an exit does; the manager sets the exit's
             * link to its tree's root (jit.md 6.11) */
            int e = _PyJitCodegen_NewExit(c, ins->snap);
            if (!c->a.failed) {
                c->exits[e].end = ins->op == _PyJIT_OP_trace_Link;
                x64_jmp(&c->a, c->exits[e].label);
            }
            return;
        }
        case _PyJIT_OP_trace_Flush:
            lower_flush(c, k, ins);
            return;
        case _PyJIT_OP_trace_CStackOk: {
            /* rsp - RESIDUAL_STACK > the thread's soft limit: a residual
               call's activation has room (_Py_ReachedRecursionLimit) */
            int ts = _PyJitCodegen_PinnedThread(c);
            if (ts < 0) {
                ts = R11;
                x64_load(&c->a, R11, RSP, NO_INDEX, 1,
                         _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_TSTATE), 8, 0);
            }
            x64_lea(&c->a, R10, RSP, NO_INDEX, 1, -RESIDUAL_STACK);
            x64_cmp_r_mem(&c->a, R10, ts,
                          (int32_t)offsetof(_PyThreadStateImpl, c_stack_soft_limit));
            test_done(c, k, CC_A);
            return;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyJit_Ops[ins->op].name);
    }
}

#ifdef _Py_COMPACT_ASCII_OBJECT
static void emit_ascii_singleton_from_code(_PyJitCodegen *c, int dst);
#endif

/* Field loads and stores, and addresses in an object */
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
        case _PyJIT_OP_mem_Prefetch: {
            _PyJitV_mem_Prefetch v = _PyJitV_mem_Prefetch_of(ir, k);
            int base = use_gpr(c, v.base, R10);
            x64_prefetcht0(&c->a, base, (int32_t)v.offset);
            return;
        }
        case _PyJIT_OP_obj_ListEnsureRoom: {
#ifdef Py_GIL_DISABLED
            x64_xor_rr(&c->a, R11, R11);
            test_done(c, k, CC_NE);
            return;
#else
            _PyJitV_obj_ListEnsureRoom v = _PyJitV_obj_ListEnsureRoom_of(ir, k);
            int r = use_gpr(c, v.l, R10);
            int cold = _PyJitAsm_Label(&c->a);
            int done = _PyJitAsm_Label(&c->a);
            x64_load(&c->a, R11, r, NO_INDEX, 1,
                     (int32_t)offsetof(PyVarObject, ob_size), 8, 0);
            x64_cmp_r_mem(&c->a, R11, r,
                          (int32_t)offsetof(PyListObject, allocated));
            x64_jcc(&c->a, CC_GE, cold);
            _PyJitAsm_Bind(&c->a, done);
            cold_call1_finish(c, k, cold, done, r, (const void *)_PyList_ReserveOne);
            return;
#endif
        }
        case _PyJIT_OP_trace_ColdCallIfFalse: {
            _PyJitV_trace_ColdCallIfFalse v = _PyJitV_trace_ColdCallIfFalse_of(ir, k);
            if (!is_const(c, v.fn)) {
                _PyTRACE_FAIL(c, "%%%u: trace.ColdCallIfFalse requires constant fn", k);
                return;
            }
            const void *fn = (const void *)(uintptr_t)_PyJitV_trace_Const_of(ir, v.fn).value;
            int r = use_gpr(c, v.arg, R10);
            int rc = use_gpr(c, v.cond, R11);
            int cold = _PyJitAsm_Label(&c->a);
            int done = _PyJitAsm_Label(&c->a);
            x64_test_rr(&c->a, rc, rc);
            x64_jcc(&c->a, CC_E, cold);
            _PyJitAsm_Bind(&c->a, done);
            cold_call1_finish(c, k, cold, done, r, fn);
            return;
        }
        case _PyJIT_OP_obj_ListPlaceItem: {
            /* The item into the element at i of the list's array, past the
             * size: it holds no count to release */
            _PyJitV_obj_ListPlaceItem v = _PyJitV_obj_ListPlaceItem_of(ir, k);
            if (ir->ins[v.item].rep != _PyJIT_REP_WORD) {
                _PyTRACE_FAIL(c, "%%%u: obj.ListPlaceItem of an unboxed item", k);
            }
#ifdef _Py_NO_GC_HEAD
            emit_list_maintain_tracking(c, v.l, v.item);
#endif
            int32_t imm, item_imm;
            int list = use_gpr(c, v.l, R10);
            x64_load(&c->a, R10, list, NO_INDEX, 1, (int32_t)offsetof(PyListObject, ob_item), 8, 0);
            if (const_imm32(c, v.i, &imm)) {
                if (const_imm32(c, v.item, &item_imm)) {
                    x64_store_imm32(&c->a, item_imm, R10, NO_INDEX, 1, imm * 8, 8);
                }
                else {
                    x64_store(&c->a, use_gpr(c, v.item, R11), R10, NO_INDEX, 1, imm * 8, 8);
                }
            }
            else if (c->cur[v.i].where == _PyJIT_LOC_GPR) {
                if (const_imm32(c, v.item, &item_imm)) {
                    x64_store_imm32(&c->a, item_imm, R10, c->cur[v.i].reg, 8, 0, 8);
                }
                else {
                    x64_store(&c->a, use_gpr(c, v.item, R11), R10, c->cur[v.i].reg, 8, 0, 8);
                }
            }
            else {
                _PyTRACE_FAIL(c, "%%%u: obj.ListPlaceItem at an index outside a register", k);
            }
            return;
        }
        case _PyJIT_OP_obj_AsciiCharAt: {
#ifdef _Py_COMPACT_ASCII_OBJECT
            _PyJitV_obj_AsciiCharAt v = _PyJitV_obj_AsciiCharAt_of(ir, k);
            int s = use_gpr(c, v.s, R10);
            int dst = def_reg(c, k);
            int32_t imm;
            if (const_imm32(c, v.i, &imm)) {
                x64_load(&c->a, dst, s, NO_INDEX, 1,
                         (int32_t)sizeof(PyASCIIObject) + imm, 1, 0);
            }
            else {
                int idx = use_gpr(c, v.i, R11);
                x64_load(&c->a, dst, s, idx, 1,
                         (int32_t)sizeof(PyASCIIObject), 1, 0);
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
            if (is_folded_address_at(c, k)) {
                return;
            }
            _PyJitV_obj_AddressAt v = _PyJitV_obj_AddressAt_of(ir, k);
            int32_t imm = 0;
            int has_imm = const_imm32(c, v.offset, &imm);
            int base;
            if (is_const(c, v.obj)) {
                uint64_t addr = (uint64_t)_PyJitV_trace_Const_of(ir, v.obj).value;
                base = load_const_base_r10(c, addr, &imm);
            }
            else {
                base = use_gpr(c, v.obj, R10);
            }
            int dst = def_reg(c, k);
            if (has_imm) {
                x64_lea(&c->a, dst, base, NO_INDEX, 1, imm);
            }
            else {
                x64_lea(&c->a, dst, base, use_gpr(c, v.offset, R11), 1, imm);
            }
            def_done(c, k, dst);
            return;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyJit_Ops[ins->op].name);
    }
}

/* The count operations of a word */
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

/* Integer arithmetic and bitwise operations */
static void
lower_alu(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitIR *ir = c->ir;
    switch (ins->op) {
        case _PyJIT_OP_arith_Add: {
            if (is_folded_addr_offset_alu(c, k, NULL)) {
                return;
            }
            _PyJitV_arith_Add v = _PyJitV_arith_Add_of(ir, k);
            alu(c, k, v.a, v.b, X64_ALU_ADD);
            return;
        }
        case _PyJIT_OP_arith_Sub: {
            if (is_folded_addr_offset_alu(c, k, NULL)) {
                return;
            }
            _PyJitV_arith_Sub v = _PyJitV_arith_Sub_of(ir, k);
            alu(c, k, v.a, v.b, X64_ALU_SUB);
            return;
        }
        case _PyJIT_OP_arith_And: {
            if (is_folded_and_zero_test(c, k)) {
                return;
            }
            _PyJitV_arith_And v = _PyJitV_arith_And_of(ir, k);
            alu(c, k, v.a, v.b, X64_ALU_AND);
            return;
        }
        case _PyJIT_OP_arith_Or: {
            _PyJitV_arith_Or v = _PyJitV_arith_Or_of(ir, k);
            alu(c, k, v.a, v.b, X64_ALU_OR);
            return;
        }
        case _PyJIT_OP_arith_Mul: {
            _PyJitV_arith_Mul v = _PyJitV_arith_Mul_of(ir, k);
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
                        x64_shl_imm(&c->a, dst, sh);
                    }
                    def_done(c, k, dst);
                    return;
                }
                int ra = use_gpr(c, v.a, R11);
                x64_imul_rri(&c->a, dst, ra, imm);
                def_done(c, k, dst);
                return;
            }
            alu(c, k, v.a, v.b, X64_ALU_IMUL);
            return;
        }
        case _PyJIT_OP_arith_Xor: {
            _PyJitV_arith_Xor v = _PyJitV_arith_Xor_of(ir, k);
            alu(c, k, v.a, v.b, X64_ALU_XOR);
            return;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyJit_Ops[ins->op].name);
    }
}

/* Integer shifts, whose count is in rcx */
static void
lower_shift(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitIR *ir = c->ir;
    switch (ins->op) {
        case _PyJIT_OP_arith_Shl: {
            _PyJitV_arith_Shl v = _PyJitV_arith_Shl_of(ir, k);
            shift(c, k, v.a, v.b, X64_SHIFT_SHL);
            return;
        }
        case _PyJIT_OP_arith_Shr: {
            /* Arithmetic: the checker admits Shr only on a signed type */
            _PyJitV_arith_Shr v = _PyJitV_arith_Shr_of(ir, k);
            shift(c, k, v.a, v.b, X64_SHIFT_SAR);
            return;
        }
        case _PyJIT_OP_arith_ShrU: {
            _PyJitV_arith_ShrU v = _PyJitV_arith_ShrU_of(ir, k);
            shift(c, k, v.a, v.b, X64_SHIFT_SHR);
            return;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyJit_Ops[ins->op].name);
    }
}

/* Integer compares */
static void
lower_compare(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitIR *ir = c->ir;
    switch (ins->op) {
        case _PyJIT_OP_arith_Eq: {
            if (try_fuse_bool_cmp(c, k, ins)) {
                return;
            }
            _PyJitV_arith_Eq v = _PyJitV_arith_Eq_of(ir, k);
            compare(c, k, v.a, v.b, CC_E);
            return;
        }
        case _PyJIT_OP_arith_Ne: {
            if (try_fuse_bool_cmp(c, k, ins)) {
                return;
            }
            _PyJitV_arith_Ne v = _PyJitV_arith_Ne_of(ir, k);
            compare(c, k, v.a, v.b, CC_NE);
            return;
        }
        case _PyJIT_OP_arith_Lt: {
            _PyJitV_arith_Lt v = _PyJitV_arith_Lt_of(ir, k);
            compare(c, k, v.a, v.b, CC_L);
            return;
        }
        case _PyJIT_OP_arith_Le: {
            _PyJitV_arith_Le v = _PyJitV_arith_Le_of(ir, k);
            compare(c, k, v.a, v.b, CC_LE);
            return;
        }
        case _PyJIT_OP_arith_LtU: {
            _PyJitV_arith_LtU v = _PyJitV_arith_LtU_of(ir, k);
            compare(c, k, v.a, v.b, CC_B);
            return;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyJit_Ops[ins->op].name);
    }
}

/* Integer arithmetic whose overflow takes a case */
static void
lower_checked(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitIR *ir = c->ir;
    switch (ins->op) {
        case _PyJIT_OP_arith_AddChecked: {
            _PyJitV_arith_AddChecked v = _PyJitV_arith_AddChecked_of(ir, k);
            checked_alu(c, k, v.a, v.b, v.ncase, X64_ALU_ADD);
            return;
        }
        case _PyJIT_OP_arith_SubChecked: {
            _PyJitV_arith_SubChecked v = _PyJitV_arith_SubChecked_of(ir, k);
            checked_alu(c, k, v.a, v.b, v.ncase, X64_ALU_SUB);
            return;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyJit_Ops[ins->op].name);
    }
}

/* Round (if round_imm >= 0) and convert double a to Scaled51, exiting on NaN,
 * infinity, or any result outside int51 (cvttsd2si yields INT64_MIN on NaN/Inf/
 * overflow, which fails the sign-extension check alongside out-of-int51 values). */
static void
double_to_scaled51(_PyJitCodegen *c, _PyJitRef k, _PyJitRef a, int64_t ncase,
                   int round_imm)
{
    int exit = case_exit(c, k, ncase);
    if (exit < 0) {
        return;
    }
    int src = use_xmm(c, a, XMM_SCRATCH_A);
    if (round_imm >= 0) {
        PyInterpreterState *interp = _PyInterpreterState_GET();
        if (_PyJitTarget_HasSse41() &&
            (interp == NULL || interp->ceval.jit_config.cpu_has_sse41)) {
            x64_roundsd_rri(&c->a, XMM_SCRATCH_A, src, (uint8_t)round_imm);
            src = XMM_SCRATCH_A;
        }
        else {
            /* Baseline SSE2 fallback when SSE4.1 roundsd is unavailable:
             * truncate first, validate int51 (rejecting NaN/Inf/out-of-range
             * so cvtsi2sd is exact), then adjust by -1 (floor) or +1 (ceil)
             * when a fractional part was truncated away. */
            x64_cvttsd2si_rr(&c->a, R10, src);
            x64_mov_rr(&c->a, R11, R10);
            x64_shl_imm(&c->a, R11, Py_INT_SHIFT);
            x64_sar_imm(&c->a, R11, Py_INT_SHIFT);
            x64_cmp_rr(&c->a, R11, R10);
            x64_jcc(&c->a, CC_NE, exit);
            x64_cvtsi2sd_rr(&c->a, XMM_SCRATCH_B, R10);
            x64_ucomisd_rr(&c->a, src, XMM_SCRATCH_B);
            if (round_imm == X64_ROUNDSD_FLOOR) {
                x64_setcc(&c->a, CC_B, R11);
                x64_alu_rr(&c->a, X64_ALU_SUB, R10, R11);
            }
            else {
                assert(round_imm == X64_ROUNDSD_CEIL);
                x64_setcc(&c->a, CC_A, R11);
                x64_alu_rr(&c->a, X64_ALU_ADD, R10, R11);
            }
            goto check_int51;
        }
    }
    x64_cvttsd2si_rr(&c->a, R10, src);
check_int51:
    x64_mov_rr(&c->a, R11, R10);
    x64_shl_imm(&c->a, R11, Py_INT_SHIFT);
    x64_sar_imm(&c->a, R11, Py_INT_SHIFT);
    x64_cmp_rr(&c->a, R11, R10);
    x64_jcc(&c->a, CC_NE, exit);
    int dst = def_reg(c, k);
    x64_mov_rr(&c->a, dst, R10);
    x64_shl_imm(&c->a, dst, Py_INT_SHIFT);
    def_done(c, k, dst);
}

/* Double arithmetic */
static void
lower_doubles(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    const _PyJitIR *ir = c->ir;
    switch (ins->op) {
        case _PyJIT_OP_arith_AddDoubles: {
            _PyJitV_arith_AddDoubles v = _PyJitV_arith_AddDoubles_of(ir, k);
            binary_doubles(c, k, v.a, v.b, X64_SD_ADD);
            return;
        }
        case _PyJIT_OP_arith_SubDoubles: {
            _PyJitV_arith_SubDoubles v = _PyJitV_arith_SubDoubles_of(ir, k);
            binary_doubles(c, k, v.a, v.b, X64_SD_SUB);
            return;
        }
        case _PyJIT_OP_arith_MulDoubles: {
            _PyJitV_arith_MulDoubles v = _PyJitV_arith_MulDoubles_of(ir, k);
            binary_doubles(c, k, v.a, v.b, X64_SD_MUL);
            return;
        }
        case _PyJIT_OP_arith_SqrtDouble: {
            /* A number below zero exits; a NaN is not below it and keeps its sign
             * and payload through sqrtsd */
            _PyJitV_arith_SqrtDouble v = _PyJitV_arith_SqrtDouble_of(ir, k);
            int exit = case_exit(c, k, v.ncase);
            if (exit < 0) {
                return;
            }
            int a = use_xmm(c, v.a, XMM_SCRATCH_A);
            x64_xorpd_rr(&c->a, XMM_SCRATCH_B, XMM_SCRATCH_B);
            x64_ucomisd_rr(&c->a, XMM_SCRATCH_B, a);
            x64_jcc(&c->a, CC_A, exit);
            int x = def_reg(c, k);
            x64_sqrtsd_rr(&c->a, x, a);
            def_done(c, k, x);
            return;
        }
        case _PyJIT_OP_math_FloorDouble: {
            _PyJitV_math_FloorDouble v = _PyJitV_math_FloorDouble_of(ir, k);
            double_to_scaled51(c, k, v.x, v.ncase, X64_ROUNDSD_FLOOR);
            return;
        }
        case _PyJIT_OP_math_CeilDouble: {
            _PyJitV_math_CeilDouble v = _PyJitV_math_CeilDouble_of(ir, k);
            double_to_scaled51(c, k, v.x, v.ncase, X64_ROUNDSD_CEIL);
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

/* Each MACHINE op's row of constraints and its family's function, declared
 * in Python/register_ops/lib/machine.rop and Python/register_ops/lib/x64.rop */
#include "generated_jit_x64.c.h"

typedef struct {
    uint64_t prev_const;
    uint8_t had_const;
} X64ConstCacheCheck;

static inline X64ConstCacheCheck
x64_snapshot_const_cache(const _PyJitCodegen *c)
{
    X64ConstCacheCheck snap = {
        .prev_const = c->a.target_cache.const_base,
        .had_const = c->a.target_cache.has_const_base,
    };
    return snap;
}

static inline void
x64_verify_const_cache(const _PyJitCodegen *c, X64ConstCacheCheck snap)
{
#ifndef NDEBUG
    if (snap.had_const && c->a.target_cache.has_const_base &&
        c->a.target_cache.const_base == snap.prev_const) {
        assert(!(c->a.written[_PyJIT_GPR] & BIT(R10)));
    }
#else
    (void)c;
    (void)snap;
#endif
}

void
_PyJitTarget_CallIndirect(_PyJitCodegen *c)
{
    x64_call_r64(&c->a, RAX);
}

void
_PyJitTarget_CallDirectOrIndirect(_PyJitCodegen *c, const void *fn)
{
    if (_PyJitMemory_InRel32Range(fn)) {
        x64_call_abs(&c->a, fn);
    }
    else {
        x64_mov_imm(&c->a, RAX, (int64_t)(uintptr_t)fn);
        x64_call_r64(&c->a, RAX);
    }
}

#ifdef _Py_COMPACT_ASCII_OBJECT
static void
emit_ascii_singleton_from_code(_PyJitCodegen *c, int dst)
{
    static_assert(Py_ARRAY_LENGTH(_Py_SINGLETON(strings).ascii) == 128,
                  "inline ASCII char lowering assumes 128 ASCII singletons");
    const size_t stride = sizeof(_Py_SINGLETON(strings).ascii[0]);
    if (stride == 40) {
        x64_lea(&c->a, dst, dst, dst, 4, 0);
        x64_shl_imm(&c->a, dst, 3);
    }
    else {
        x64_imul_rri(&c->a, dst, dst, (int32_t)stride);
    }
    uintptr_t base_tagged = _PyValue_Word(
        _PyValue_FromImmortalNonNumberBorrow(
            (PyObject *)&_Py_SINGLETON(strings).ascii[0]));
    int tmp = (dst == R10) ? R11 : R10;
    x64_mov_imm(&c->a, tmp, (int64_t)base_tagged);
    x64_add_rr(&c->a, dst, tmp);
}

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
    load_into(c, R10, str_ref);
    x64_and_imm(&c->a, R10, ~(int32_t)Py_TAG_REFCNT);
    if (is_const(c, idx_ref)) {
        PyValueBorrow iv = {(uint64_t)_PyJitV_trace_Const_of(c->ir, idx_ref).value};
        int64_t idx = PyValue_InlineInt64(iv);
        x64_mov_imm(&c->a, R11, idx);
        if (idx < 0) {
            x64_load(&c->a, RAX, R10, NO_INDEX, 1,
                     (int32_t)offsetof(PyASCIIObject, length), 8, 0);
            x64_add_rr(&c->a, R11, RAX);
        }
    }
    else {
        load_into(c, R11, idx_ref);
        x64_shl_imm(&c->a, R11, Py_INT_SHIFT);
        x64_sar_imm(&c->a, R11, Py_INT_SHIFT);
        x64_load(&c->a, RAX, R10, NO_INDEX, 1,
                 (int32_t)offsetof(PyASCIIObject, length), 8, 0);
        x64_add_rr(&c->a, RAX, R11);
        x64_test_rr(&c->a, R11, R11);
        x64_cmov(&c->a, CC_S, R11, RAX);
    }

    int dst = c->cur[k].where == _PyJIT_LOC_GPR ? c->cur[k].reg : RAX;
    {
        int cold = _PyJitAsm_Label(&c->a);
        int make_singleton = _PyJitAsm_Label(&c->a);
        int done = _PyJitAsm_Label(&c->a);

        /* Hot fallthrough: compact ASCII. */
        x64_load(&c->a, dst, R10, NO_INDEX, 1,
                 (int32_t)offsetof(PyObject, ob_flags), 2, 0);
        x64_and_imm32(&c->a, dst, (int32_t)_PyUnicode_STATE_COMPACT_ASCII_MASK);
        x64_cmp_imm(&c->a, dst, (int32_t)_PyUnicode_STATE_COMPACT_ASCII_MASK);
        x64_jcc(&c->a, CC_NE, cold);
        x64_load(&c->a, dst, R10, R11, 1, (int32_t)sizeof(PyASCIIObject), 1, 0);
        _PyJitAsm_Bind(&c->a, make_singleton);
        emit_ascii_singleton_from_code(c, dst);
        x64_jmp(&c->a, done);

        /* Local cold path: compact Latin1/UCS2/UCS4 and non-compact strings. */
        _PyJitAsm_Bind(&c->a, cold);
        int non_compact = _PyJitAsm_Label(&c->a);
        int got_data = _PyJitAsm_Label(&c->a);
        int not_1byte = _PyJitAsm_Label(&c->a);
        int is_4byte = _PyJitAsm_Label(&c->a);
        int check_ascii = _PyJitAsm_Label(&c->a);
        x64_load(&c->a, dst, R10, NO_INDEX, 1,
                 (int32_t)offsetof(PyObject, ob_flags), 2, 0);
        x64_test_imm32(&c->a, dst, (int32_t)_PyUnicode_STATE_COMPACT_BIT);
        x64_jcc(&c->a, CC_E, non_compact);
        x64_add_imm(&c->a, R10, (int32_t)sizeof(PyCompactUnicodeObject));
        x64_jmp(&c->a, got_data);
        _PyJitAsm_Bind(&c->a, non_compact);
        x64_load(&c->a, R10, R10, NO_INDEX, 1,
                 (int32_t)offsetof(PyUnicodeObject, data.any), 8, 0);
        _PyJitAsm_Bind(&c->a, got_data);
        x64_shr_imm(&c->a, dst, _PyUnicode_STATE_KIND_SHIFT);
        x64_and_imm32(&c->a, dst, 7);
        x64_cmp_imm(&c->a, dst, PyUnicode_1BYTE_KIND);
        x64_jcc(&c->a, CC_NE, not_1byte);
        x64_load(&c->a, dst, R10, R11, 1, 0, 1, 0);
        x64_jmp(&c->a, check_ascii);
        _PyJitAsm_Bind(&c->a, not_1byte);
        x64_cmp_imm(&c->a, dst, PyUnicode_2BYTE_KIND);
        x64_jcc(&c->a, CC_NE, is_4byte);
        x64_load(&c->a, dst, R10, R11, 2, 0, 2, 0);
        x64_jmp(&c->a, check_ascii);
        _PyJitAsm_Bind(&c->a, is_4byte);
        x64_load(&c->a, dst, R10, R11, 4, 0, 4, 0);
        _PyJitAsm_Bind(&c->a, check_ascii);
        x64_cmp_imm(&c->a, dst, 128);
        x64_jcc(&c->a, CC_B, make_singleton);
        x64_xor_rr32(&c->a, dst, dst);
        _PyJitAsm_Bind(&c->a, done);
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
    int64_t rel = _PyJitV_trace_Const_of(c->ir, args[0]).value;
    if (rel != ROP_RELATION_EQ && rel != ROP_RELATION_NE) {
        return 0;
    }
    int eq_val = (rel == ROP_RELATION_EQ) ? 1 : 0;
    int ne_val = 1 - eq_val;

    /* Read both string operands into scratch registers before touching caller-
     * saved temps (all caller-saved GPRs are dead across a LOWER_CALL op). */
    load_into(c, R10, args[1]);
    x64_and_imm(&c->a, R10, ~(int32_t)Py_TAG_REFCNT);
    load_into(c, R11, args[2]);
    x64_and_imm(&c->a, R11, ~(int32_t)Py_TAG_REFCNT);

    int dst = c->cur[k].where == _PyJIT_LOC_GPR ? c->cur[k].reg : RAX;
    int ret_eq = _PyJitAsm_Label(&c->a);
    int ret_ne = _PyJitAsm_Label(&c->a);
    int slow_call = _PyJitAsm_Label(&c->a);
    int cmp_bytes = _PyJitAsm_Label(&c->a);
    int loop8 = _PyJitAsm_Label(&c->a);
    int tail_bytes = _PyJitAsm_Label(&c->a);
    int loop1 = _PyJitAsm_Label(&c->a);
    int done = _PyJitAsm_Label(&c->a);

    /* Pointer identity: immediate hit for 1-char singletons and interned strs. */
    x64_cmp_rr(&c->a, R10, R11);
    x64_jcc(&c->a, CC_E, ret_eq);

    /* Length comparison. */
    x64_load(&c->a, RCX, R10, NO_INDEX, 1,
             (int32_t)offsetof(PyASCIIObject, length), 8, 0);
    x64_cmp_r_mem(&c->a, RCX, R11, (int32_t)offsetof(PyASCIIObject, length));
    x64_jcc(&c->a, CC_NE, ret_ne);
    x64_test_rr(&c->a, RCX, RCX);
    x64_jcc(&c->a, CC_E, ret_eq);

    /* Require both compact ASCII for inline byte comparison. */
    x64_load(&c->a, RAX, R10, NO_INDEX, 1,
             (int32_t)offsetof(PyObject, ob_flags), 2, 0);
    x64_load(&c->a, RDX, R11, NO_INDEX, 1,
             (int32_t)offsetof(PyObject, ob_flags), 2, 0);
    x64_and_rr(&c->a, RAX, RDX);
    x64_and_imm32(&c->a, RAX, (int32_t)_PyUnicode_STATE_COMPACT_ASCII_MASK);
    x64_cmp_imm(&c->a, RAX, (int32_t)_PyUnicode_STATE_COMPACT_ASCII_MASK);
    x64_jcc(&c->a, CC_NE, slow_call);

    /* First byte compare + len == 1 shortcut. */
    x64_load(&c->a, RAX, R10, NO_INDEX, 1, (int32_t)sizeof(PyASCIIObject), 1, 0);
    x64_load(&c->a, RDX, R11, NO_INDEX, 1, (int32_t)sizeof(PyASCIIObject), 1, 0);
    x64_cmp_rr(&c->a, RAX, RDX);
    x64_jcc(&c->a, CC_NE, ret_ne);
    x64_cmp_imm(&c->a, RCX, 1);
    x64_jcc(&c->a, CC_E, ret_eq);

    /* Cached hash fast-reject when both strings have cached hashes. */
    x64_load(&c->a, RAX, R10, NO_INDEX, 1,
             (int32_t)offsetof(PyASCIIObject, hash), 8, 0);
    x64_cmp_imm(&c->a, RAX, -1);
    x64_jcc(&c->a, CC_E, cmp_bytes);
    x64_load(&c->a, RDX, R11, NO_INDEX, 1,
             (int32_t)offsetof(PyASCIIObject, hash), 8, 0);
    x64_cmp_imm(&c->a, RDX, -1);
    x64_jcc(&c->a, CC_E, cmp_bytes);
    x64_cmp_rr(&c->a, RAX, RDX);
    x64_jcc(&c->a, CC_NE, ret_ne);

    /* Inline compact-ASCII 8-byte word + 1-byte tail compare. */
    _PyJitAsm_Bind(&c->a, cmp_bytes);
    x64_lea(&c->a, RSI, R10, NO_INDEX, 1, (int32_t)sizeof(PyASCIIObject));
    x64_lea(&c->a, RDI, R11, NO_INDEX, 1, (int32_t)sizeof(PyASCIIObject));
    x64_cmp_imm(&c->a, RCX, 8);
    x64_jcc(&c->a, CC_B, tail_bytes);
    _PyJitAsm_Bind(&c->a, loop8);
    x64_load(&c->a, RAX, RSI, NO_INDEX, 1, 0, 8, 0);
    x64_cmp_r_mem(&c->a, RAX, RDI, 0);
    x64_jcc(&c->a, CC_NE, ret_ne);
    x64_add_imm(&c->a, RSI, 8);
    x64_add_imm(&c->a, RDI, 8);
    x64_sub_imm(&c->a, RCX, 8);
    x64_cmp_imm(&c->a, RCX, 8);
    x64_jcc(&c->a, CC_AE, loop8);
    _PyJitAsm_Bind(&c->a, tail_bytes);
    x64_test_rr(&c->a, RCX, RCX);
    x64_jcc(&c->a, CC_E, ret_eq);
    _PyJitAsm_Bind(&c->a, loop1);
    x64_load(&c->a, RAX, RSI, NO_INDEX, 1, 0, 1, 0);
    x64_load(&c->a, RDX, RDI, NO_INDEX, 1, 0, 1, 0);
    x64_cmp_rr(&c->a, RAX, RDX);
    x64_jcc(&c->a, CC_NE, ret_ne);
    x64_add_imm(&c->a, RSI, 1);
    x64_add_imm(&c->a, RDI, 1);
    x64_sub_imm(&c->a, RCX, 1);
    x64_jcc(&c->a, CC_NE, loop1);
    x64_jmp(&c->a, ret_eq);

    /* Cold fallback for non-ASCII / non-compact strings. */
    _PyJitAsm_Bind(&c->a, slow_call);
    x64_mov_rr(&c->a, RDI, R10);
    x64_mov_rr(&c->a, RSI, R11);
    _PyJitTarget_CallDirectOrIndirect(c, (const void *)_PyUnicode_Equal);
    x64_test_r_width(&c->a, RAX, 4);
    x64_jcc(&c->a, CC_NE, ret_eq);

    _PyJitAsm_Bind(&c->a, ret_ne);
    if (ne_val == 0) {
        x64_xor_rr32(&c->a, dst, dst);
    }
    else {
        x64_mov_imm(&c->a, dst, 1);
    }
    x64_jmp(&c->a, done);
    _PyJitAsm_Bind(&c->a, ret_eq);
    if (eq_val == 0) {
        x64_xor_rr32(&c->a, dst, dst);
    }
    else {
        x64_mov_imm(&c->a, dst, 1);
    }
    _PyJitAsm_Bind(&c->a, done);

    if (c->cur[k].where != _PyJIT_LOC_GPR) {
        _PyJitTarget_Move(c, c->cur[k], _PyJitLoc_Reg(_PyJIT_GPR, dst),
                            _PyJIT_GPR);
    }
    _PyJitCodegen_Define(c, k);
    _PyJitAsm_InvalidateCache(&c->a);
    return 1;
}
#endif

int
_PyJitTarget_TryLowerCall(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
#ifdef _Py_COMPACT_ASCII_OBJECT
    switch (ins->op) {
        case _PyJIT_OP_obj_UnicodeAsciiChar:
            return lower_call_unicode_ascii_char(c, k, ins);
        case _PyJIT_OP_obj_EqualStrings:
            return lower_call_equal_strings(c, k, ins);
        default:
            return 0;
    }
#else
    (void)c;
    (void)k;
    (void)ins;
    return 0;
#endif
}

void
_PyJitTarget_Lower(_PyJitCodegen *c, _PyJitRef k)
{
    const _PyJitIns *ins = &c->ir->ins[k];
    if (_PyJitTarget_Rows[ins->op].lower == NULL) {
        _PyTRACE_FAIL(c, "%%%u: %s has no machine lowering", k, _PyJit_Ops[ins->op].name);
    }
    if (c->a.target_cache.const_ctx != c->ir) {
        c->a.target_cache.has_const_base = 0;
        c->a.target_cache.const_ctx = c->ir;
    }
    X64ConstCacheCheck snap = x64_snapshot_const_cache(c);
    _PyJitTarget_Rows[ins->op].lower(c, k, ins);
    x64_verify_const_cache(c, snap);
}

#endif  /* _PY_JIT_SUPPORTED */
