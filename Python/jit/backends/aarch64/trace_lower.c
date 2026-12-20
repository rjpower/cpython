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
#include "pycore_global_objects.h"  // _Py_SINGLETON(strings)
#include "pycore_interpframe.h"
#include "pycore_jit_memory.h"
#include "pycore_list.h"            // _PyList_ReserveOne(), _PyList_TrackFromJit()
#include "pycore_pythonrun.h"       // _PyOS_STACK_MARGIN_BYTES
#include "pycore_runtime.h"         // _PyRuntime
#include "pycore_tstate.h"          // _PyThreadStateImpl
#include "pycore_value.h"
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

static int const_imm32(_PyJitCodegen *c, _PyJitRef v, int32_t *out);
static uint32_t next_non_const(const _PyJitIR *ir, uint32_t p);
static int has_hold_between(const _PyJitCodegen *c, uint32_t p, uint32_t k);
#ifdef _Py_NO_GC_HEAD
static void emit_list_maintain_tracking(_PyJitCodegen *c, _PyJitRef list_ref,
                                        _PyJitRef item_ref);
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
    int cc = neg ? a64_negate_cc(c->fused_cc) : c->fused_cc;
    c->fused_value = _PyJIT_NO_REF;
    test_done(c, k, cc);
    return 1;
}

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
    a64_cset(&c->a, dst, cc);
    def_done(c, k, dst);
}

static void
push_cold_entry(_PyJitCodegen *c, int cold, int done, int arg_reg,
                uint8_t kind, int exit_lbl, uint8_t nodrain,
                uint8_t safe_dealloc, uint8_t typed_hint, const void *fn)
{
    if (_PyJitAsm_Grow(&c->a, (void **)&c->colds, &c->colds_cap, c->ncolds,
                       sizeof(_PyJitColdClose)) == 0)
    {
        _PyJitColdClose cc = {0};
        cc.label = cold;
        cc.back = done;
        cc.reg = (uint8_t)arg_reg;
        cc.kind = kind;
        cc.exit = exit_lbl;
        cc.nodrain = nodrain;
        cc.safe_dealloc = safe_dealloc;
        cc.typed_hint = typed_hint;
        cc.ip_word = -1;
        cc.fn = fn;
        c->colds[c->ncolds++] = cc;
    }
}

static void
trace_push_cold_call1(_PyJitCodegen *c, int cold, int done, int arg_reg,
                      const void *fn, int fail_label)
{
    push_cold_entry(c, cold, done, arg_reg, _PyJIT_COLD_CALL1, fail_label,
                    0, 0, 0, fn);
}

static int
can_fuse_cold_guard(const _PyJitCodegen *c, _PyJitRef k)
{
    if (_PyTrace_IsStress(c->stress) || !c->linear_fuse ||
        c->uses == NULL || c->uses[k] != 1)
    {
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
    a64_mov_imm(&c->a, dst, 1);
    a64_b(&c->a, after);
    _PyJitAsm_Bind(&c->a, fail);
    a64_mov_imm(&c->a, dst, 0);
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

static void
load_into(_PyJitCodegen *c, int dst, _PyJitRef a)
{
    if (c->cur[a].where == _PyJIT_LOC_GPR) {
        a64_mov_rr(&c->a, dst, c->cur[a].reg);
    }
    else {
        use_gpr(c, a, dst);
    }
}

static void
alu_imm_or_reg(_PyJitCodegen *c, A64AluOp op, int dst, int ra, _PyJitRef b)
{
    if (is_const(c, b)) {
        int64_t imm = _PyJitV_trace_Const_of(c->ir, b).value;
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

static void
compare(_PyJitCodegen *c, _PyJitRef k, _PyJitRef a, _PyJitRef b, int cc)
{
    int ra = use_gpr(c, a, A64_SCRATCH0);
    if (is_const(c, b)) {
        int64_t imm = _PyJitV_trace_Const_of(c->ir, b).value;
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

/* Fold a constant array/field element index directly into *disp_io when
 * (disp + idx * scale) does not overflow and fits within +-16 MiB so
 * a64_load/a64_store/a64_add_imm never need an extra scratch register. */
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
        total <= -(1LL << 24) || total >= (1LL << 24))
    {
        return 0;
    }
    *disp_io = (int32_t)total;
    return 1;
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

    int base = use_gpr(c, access->obj, A64_SCRATCH0);
    a64_address addr = {base, NO_INDEX, indexed ? f->size : 1, disp, width, is_signed};
    if (f->shape == _PyJIT_SHAPE_POINTED && !*member) {
        a64_load(&c->a, A64_SCRATCH0, base, f->offset, 8, 0);
        addr.base = A64_SCRATCH0;
        addr.disp = indexed ? 0 : (int32_t)(access->at * f->size);
    }
    if (indexed) {
        if (try_fold_const_index(c, access->index, addr.scale, &addr.disp)) {
            addr.scale = 1;
        }
        else {
            addr.index = use_gpr(c, access->index, A64_SCRATCH1);
        }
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
    emit_effective_addr(a, A64_SCRATCH0, addr);
    a64_load(a, dst, A64_SCRATCH0, 0, addr->width, addr->is_signed);
}

static void
lower_mem_load(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    _PyJitRef base_ref = _PyJitIR_Operands(c->ir, ins)[0];
    int width = _PyJitOp_MemWidth(ins->op);
    int base = use_gpr(c, base_ref, A64_SCRATCH0);
    int32_t disp = (int32_t)ins->imm;
    if (ins->rep == _PyJIT_REP_F64) {
        assert(width == 8);
        int x = def_reg(c, k);
        a64_ldr_d(&c->a, x, base, disp);
        def_done(c, k, x);
        return;
    }
    int dst = def_reg(c, k);
    a64_load(&c->a, dst, base, disp, width, 0);
    def_done(c, k, dst);
}

static inline int
a64_store_fits_imm(int32_t disp, int width)
{
    return (disp >= -256 && disp <= 255) ||
           (disp >= 0 && (disp & (width - 1)) == 0 && (disp / width) < 4096);
}

static void
lower_mem_store(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    (void)k;
    const _PyJitRef *args = _PyJitIR_Operands(c->ir, ins);
    _PyJitRef base_ref = args[0];
    _PyJitRef value = args[1];
    int width = _PyJitOp_MemWidth(ins->op);
    int32_t disp = (int32_t)ins->imm;
    if (c->ir->ins[value].rep == _PyJIT_REP_F64) {
        assert(width == 8);
        /* Materialize FP constant before base because a64_load_f64_const()
         * clobbers A64_SCRATCH0. */
        int x = use_xmm(c, value, A64_FPR_SCRATCH0);
        int base = use_gpr(c, base_ref, A64_SCRATCH0);
        a64_str_d(&c->a, x, base, disp);
        return;
    }
    int base = use_gpr(c, base_ref, A64_SCRATCH0);
    /* Fold large displacements into A64_SCRATCH0 before loading value into
     * A64_SCRATCH1, because a64_add_imm() uses A64_SCRATCH1 as a temporary for
     * displacements outside +-16 MiB. */
    if (!a64_store_fits_imm(disp, width)) {
        a64_add_imm(&c->a, A64_SCRATCH0, base, (int64_t)disp);
        base = A64_SCRATCH0;
        disp = 0;
    }
    int rv = use_gpr(c, value, A64_SCRATCH1);
    a64_store(&c->a, rv, base, disp, width);
}

static void
lower_load_field(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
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
    /* Materialize effective address into A64_SCRATCH0 whenever indexed,
     * large-offset, or aliasing the old-value result register. */
    int need_ea = (addr.index != NO_INDEX);
    if (!need_ea && _PyJitCodegen_HasResult(ins)) {
        int old = def_reg(c, k);
        if (old == addr.base && old != A64_SCRATCH0) {
            need_ea = 1;
        }
    }
    if (!need_ea && !a64_store_fits_imm(addr.disp, addr.width)) {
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
        /* C04: when spilling a displaced result in A64_SCRATCH1 at an
         * out-of-range spill offset (>= 32768), a64_store() uses A64_SCRATCH0
         * as its address temporary and clobbers a live field address in
         * A64_SCRATCH0. Rebuild the effective address from the untouched
         * operands before storing the new value. */
        if (addr.base == A64_SCRATCH0 && old == A64_SCRATCH1 &&
            c->loc[k].where == _PyJIT_LOC_SPILL &&
            !a64_store_fits_imm(_PyJitCodegen_SpillDisp(c, c->loc[k].spill), 8))
        {
            addr = field_address(c, &access, &member);
            if (addr.index != NO_INDEX || !a64_store_fits_imm(addr.disp, addr.width)) {
                emit_effective_addr(&c->a, A64_SCRATCH0, &addr);
                addr.base = A64_SCRATCH0;
                addr.index = NO_INDEX;
                addr.scale = 1;
                addr.disp = 0;
            }
        }
    }
    int untag = _PyJit_Fields[access.field].owned &&
                _PyJit_Fields[access.field].rep == _PyJIT_REP_PTR &&
                c->ir->ins[value].rep == _PyJIT_REP_WORD;
    int rv = use_gpr(c, value, A64_SCRATCH1);
    if (untag) {
        a64_and_imm(&c->a, A64_SCRATCH1, rv, ~(uint64_t)Py_TAG_REFCNT);
        rv = A64_SCRATCH1;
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
        (void)_PyJitCodegen_Call(c, helper, &TRACE_REF_CLOSE_SIG, args, NULL,
                                 &layout);
        return;
    }
    (void)nodrain;
    _PyTraceCallArg arg = value_arg(c->loc[v]);
    if (_PyJitCodegen_Call(c, (const void *)_PyTrace_RefClose, &REF_CLOSE_SIG,
                           &arg, NULL, &layout) < 0)
    {
        return;
    }
    a64_cmp_imm32(&c->a, layout.result[0].at.reg, 0);
    a64_b_cond(&c->a, A64_CC_NE, c->exits[exit].label);
}
#else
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

static int
skip_uncounted_short(_PyJitCodegen *c, count_test t, int r, uint32_t sk[2])
{
    int nsk = 0;
    switch (t) {
        case COUNT_NONE:
        case COUNT_BARE:
            return 0;
        case COUNT_TAG:
            a64_tst_imm(&c->a, r, Py_TAG_REFCNT);
            sk[0] = a64_b_cond_fwd(&c->a, A64_CC_NE);
            return 1;
        case COUNT_PRESENT:
        case COUNT_ANY:
            if (t == COUNT_ANY) {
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
    int nsk = skip_uncounted_short(c, count_test_of(c, v), dst, sk);
    a64_load(&c->a, A64_SCRATCH1, dst, REFCNT_OFFSET, REFCNT_WIDTH, 0);
    a64_add_imm32(&c->a, A64_SCRATCH1, A64_SCRATCH1, 1);
    a64_store(&c->a, A64_SCRATCH1, dst, REFCNT_OFFSET, REFCNT_WIDTH);
    patch_skips(c, sk, nsk);
}

static void
lower_ref_dec(_PyJitCodegen *c, _PyJitRef v, int exit, uint8_t nodrain,
              uint8_t typed)
{
    int r = use_gpr(c, v, A64_SCRATCH0);
    int done = _PyJitAsm_Label(&c->a);
    int cold = _PyJitAsm_Label(&c->a);
    uint32_t sk[2];
    int nsk = skip_uncounted_short(c, count_test_of(c, v), r, sk);
    a64_load(&c->a, A64_SCRATCH1, r, REFCNT_OFFSET, REFCNT_WIDTH, 0);
    a64_sub_imm32(&c->a, A64_SCRATCH1, A64_SCRATCH1, 1);
    a64_store(&c->a, A64_SCRATCH1, r, REFCNT_OFFSET, REFCNT_WIDTH);
    a64_cmp_imm32(&c->a, A64_SCRATCH1, 0);
    a64_b_cond(&c->a, A64_CC_EQ, cold);
    patch_skips(c, sk, nsk);
    _PyJitAsm_Bind(&c->a, done);
    push_cold_entry(c, cold, done, r, _PyJIT_COLD_CLOSE, exit,
                    nodrain, 0, typed, NULL);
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
    count_test ct = count_test_of(c, item_ref);
    if (ct == COUNT_NONE) {
        return;
    }
#endif
    if (is_const(c, item_ref)) {
        PyValueBorrow v = {(uintptr_t)_PyJitV_trace_Const_of(c->ir, item_ref).value};
        if (!_PyList_ValueMayBeTracked(v)) {
            return;
        }
    }
    int rl = use_gpr(c, list_ref, A64_SCRATCH0);
    int rv = use_gpr(c, item_ref, A64_SCRATCH1);
    int done = _PyJitAsm_Label(&c->a);
    int cold = _PyJitAsm_Label(&c->a);
    /* We need a temp register for ob_gc_bits / ob_flags loads without
     * clobbering rl or rv; if rl or rv is a scratch reg, re-load if needed.
     * Actually check: load ob_gc_bits before loading rv! */
    int tmp_flags = (rl == A64_SCRATCH1) ? A64_SCRATCH0 : A64_SCRATCH1;
    /* Recompute cleanly: load rl first, test ob_gc_bits into tmp_flags, then load rv. */
    (void)rv;
    a64_load(&c->a, tmp_flags, rl, (int32_t)offsetof(PyObject, ob_gc_bits), 1, 0);
    a64_tst_imm(&c->a, tmp_flags, (uint64_t)_PyGC_BITS_TRACKED);
    uint32_t sk_tracked = a64_b_cond_fwd(&c->a, A64_CC_NE);

    rv = use_gpr(c, item_ref, A64_SCRATCH1);
    uint32_t sk[2];
    int nsk = 0;
#ifndef Py_REF_DEBUG
    nsk = skip_uncounted_short(c, ct, rv, sk);
#else
    sk[nsk++] = a64_cbz_fwd(&c->a, rv);
    a64_tst_imm(&c->a, rv, (uint64_t)Py_OWNED_MASK);
    sk[nsk++] = a64_b_cond_fwd(&c->a, A64_CC_NE);
#endif
    /* rv is no longer needed after reading ob_flags; use A64_SCRATCH1 to hold
     * ob_flags safely (rl may live in A64_SCRATCH0). */
    a64_load(&c->a, A64_SCRATCH1, rv, (int32_t)offsetof(PyObject, ob_flags), 1, 0);
    a64_tst_imm(&c->a, A64_SCRATCH1, (uint64_t)_Py_OBJ_HAVE_GC);
    a64_b_cond(&c->a, A64_CC_NE, cold);

    a64_patch_fwd(&c->a, sk_tracked);
    for (int i = 0; i < nsk; i++) {
        a64_patch_fwd(&c->a, sk[i]);
    }
    _PyJitAsm_Bind(&c->a, done);
    trace_push_cold_call1(c, cold, done, rl, (const void *)_PyList_TrackFromJit, -1);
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

void
_PyJitTarget_ColdClose(_PyJitCodegen *c, const _PyJitColdClose *cc)
{
    assert(_PyJitA64_CallerSavedBytes() <= sizeof(_PyTraceExitState));
    if (cc->kind == _PyJIT_COLD_CALL1) {
        assert(cc->fn != NULL);
        _PyJitAsm_Bind(&c->a, cc->label);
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
            a64_cmp_imm32(&c->a, A64_SCRATCH1, 0);
            a64_b_cond(&c->a, A64_CC_NE, cc->exit);
        }
        a64_b(&c->a, cc->back);
        return;
    }
    assert(cc->exit >= 0);
    _PyJitAsm_Bind(&c->a, cc->label);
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
    a64_cmp_imm32(&c->a, A64_SCRATCH1, 0);
    a64_b_cond(&c->a, A64_CC_NE, c->exits[cc->exit].label);
    a64_b(&c->a, cc->back);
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
    for (uint32_t i = 0; i < s->nframes; i++) {
        int based = 0;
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
                load_snap_frame(c, s, i);
                based = 1;
            }
            int r = use_gpr(c, home->value, A64_SCRATCH0);
            a64_store(&c->a, r, A64_SCRATCH1,
                      (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                                sizeof(PyValue) * home->slot),
                      8);
        }
    }
    if (window != _PyTRACE_FLUSH_ALL) {
        return;
    }
    load_snap_frame(c, s, s->nframes - 1);
    a64_load(&c->a, A64_SCRATCH0, A64_SCRATCH1,
             (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    a64_add_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0,
                (int64_t)(sizeof(_PyInstr) * s->word));
    a64_store(&c->a, A64_SCRATCH0, A64_SCRATCH1,
              (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
}

static void
lower_slot(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    int64_t size = _PyJitV_trace_Slot_in(c->ir, ins).size;
    int32_t at = (int32_t)(c->slots_off + c->slot_next);
    c->slot_next += (uint32_t)_Py_SIZE_ROUND_UP(size, 16);
    assert(c->slot_next <= c->slots_size);
    uint64_t needs_zero = 0;
    int have_mask = _PyJitCodegen_SlotZeroMask(c->ir, k, size, &needs_zero);
    for (int64_t i = 0; i < size; i += 8) {
        if (have_mask && !(needs_zero & ((uint64_t)1 << (uint32_t)(i / 8)))) {
            continue;
        }
        a64_store(&c->a, A64_ZR, A64_SP, at + (int32_t)i, 8);
    }
    int dst = def_reg(c, k);
    a64_add_imm(&c->a, dst, A64_SP, (int64_t)at);
    def_done(c, k, dst);
}

static void
lower_tpl_load(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    int64_t slot = _PyJitV_trace_TplLoad_in(c->ir, ins).slot;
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
    _PyJitV_trace_TplStore v = _PyJitV_trace_TplStore_in(c->ir, ins);
    int32_t disp = (int32_t)(c->spill_base_off + 8 * v.slot);
    if (c->ir->ins[v.value].rep == _PyJIT_REP_F64) {
        int x = use_xmm(c, v.value, A64_FPR_SCRATCH0);
        a64_str_d(&c->a, x, A64_SP, disp);
        return;
    }
    int rv = use_gpr(c, v.value, A64_SCRATCH0);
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
        case _PyJIT_OP_arith_SameBool: {
            if (try_fuse_bool_cmp(c, k, ins)) {
                return;
            }
            _PyJitV_arith_SameBool v = _PyJitV_arith_SameBool_of(ir, k);
            compare(c, k, v.a, v.b, A64_CC_EQ);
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
            a64_b_cond(&c->a, A64_CC_VS, c->exits[e].label);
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

static void
checked_alu(_PyJitCodegen *c, _PyJitRef k, _PyJitRef a, _PyJitRef b,
            int64_t ncase, int is_sub)
{
    int exit = case_exit(c, k, ncase);
    if (exit < 0) {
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
    if (v.ncase == 0 && is_const(c, v.b)) {
        int64_t bimm = _PyJitV_trace_Const_of(c->ir, v.b).value;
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
    }
    int exit = case_exit(c, k, v.ncase);
    if (exit < 0) {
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
    if (v.ncase == 0 && is_const(c, v.b)) {
        int64_t bimm = _PyJitV_trace_Const_of(c->ir, v.b).value;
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
    }
    int exit = case_exit(c, k, v.ncase);
    if (exit < 0) {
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
    if (v.ncase == 0 && is_const(c, v.b)) {
        int64_t bimm = _PyJitV_trace_Const_of(c->ir, v.b).value;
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
            load_into(c, A64_SCRATCH0, v.a);
            if (cnt >= 64 - Py_INT_SHIFT) {
                a64_cmp_imm(&c->a, A64_SCRATCH0, 0);
                a64_b_cond(&c->a, A64_CC_NE, exit);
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
    }
    int exit = case_exit(c, k, v.ncase);
    if (exit < 0) {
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
            }
            int exit = case_exit(c, k, v.ncase);
            if (exit < 0) {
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
    int exit = case_exit(c, k, v.ncase);
    if (exit < 0) {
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
            int exit = case_exit(c, k, v.ncase);
            if (exit < 0) {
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
            int exit = case_exit(c, k, v.ncase);
            if (exit < 0) {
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
            int r = use_gpr(c, v.v, A64_SCRATCH0);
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
        a64_store(&c->a, use_gpr(c, v.value, A64_SCRATCH0),
                  A64_SCRATCH1, (int32_t)(8 * v.index), 8);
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
    int e = _PyJitCodegen_NewExit(c, ins->snap);
    if (c->a.failed) {
        return;
    }
    _PyJitRef cond = _PyJitV_trace_Guard_of(c->ir, k).cond;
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
        a64_b_cond(&c->a, a64_negate_cc(c->fused_cc), c->exits[e].label);
        return;
    }
    _PyJitTarget_StressCheck(c, e);
    int r = use_gpr(c, cond, A64_SCRATCH1);
    a64_cmp_imm(&c->a, r, 0);
    a64_b_cond(&c->a, A64_CC_EQ, c->exits[e].label);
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
    a64_b_cond(&c->a, A64_CC_NE, c->exits[e].label);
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
    if (op == _PyJIT_OP_trace_Const || op == _PyJIT_OP_trace_Phi) {
        return;
    }
    if (op == _PyJIT_OP_trace_Slot) {
        lower_slot(c, k, ins);
        return;
    }
    if (op == _PyJIT_OP_trace_Guard) {
        lower_trace_guard(c, k, ins);
        return;
    }
    if (op == _PyJIT_OP_trace_TplLoad) {
        lower_tpl_load(c, k, ins);
        return;
    }
    if (op == _PyJIT_OP_trace_PollGuard) {
        lower_trace_poll_guard(c, ins);
        return;
    }
    if (op == _PyJIT_OP_trace_TplStore) {
        lower_tpl_store(c, ins);
        return;
    }
    if (op == _PyJIT_OP_trace_Exit || op == _PyJIT_OP_trace_Link) {
        int e = _PyJitCodegen_NewExit(c, ins->snap);
        if (!c->a.failed) {
            c->exits[e].end = (op == _PyJIT_OP_trace_Link);
            a64_b(&c->a, c->exits[e].label);
        }
        return;
    }
    if (op == _PyJIT_OP_trace_Thread) {
        lower_trace_pinned(c, k, 1);
        return;
    }
    if (op == _PyJIT_OP_trace_Flush) {
        lower_flush(c, k, ins);
        return;
    }
    if (op == _PyJIT_OP_trace_Frame) {
        lower_trace_pinned(c, k, 0);
        return;
    }
    if (op == _PyJIT_OP_trace_CStackOk) {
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
        _PyJitAsm_Bind(&c->a, c->loop_label);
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
            int cold = _PyJitAsm_Label(&c->a);
            int done = _PyJitAsm_Label(&c->a);
            /* Load ob_size into x17; compare with allocated. If r == x16, we
             * cannot clobber x16 because cold stub expects list ptr in r!
             * So use x17 for ob_size, and if r != x16 use x16 for allocated;
             * if r == x16, compare after reloading? Actually just compute
             * allocated - ob_size? Still needs 2 regs! Even cleaner:
             * if r == A64_SCRATCH0 (spilled), load list ptr into A64_SCRATCH0
             * and we can compare: load ob_size -> x17, load allocated -> tmp?
             * No: load ob_size -> x17, save? Wait: why not check: if r == x16,
             * re-load v.l into x16 right inside cold? No, cold only gets `r`!
             * Wait: if r == x16, v.l was spilled (or const), and x16 is NOT
             * preserved across cold if we clobbered it. Instead, load
             * allocated -> x17, subtract ob_size? Still need x16 for list ptr.
             * Wait: if r == x16, load allocated into x17, load ob_size... we
             * can only read ob_size from [x16]! And after reading BOTH, we still
             * need x16 = list ptr for the cold call!
             * Solution: for spilled v.l, put list ptr in x16, load ob_size -> x17,
             * wait: if we use `cold` ONLY when ob_size >= allocated:
             *   ldr x17, [r, #ob_size]
             *   if (r != x16): ldr x16, [r, #allocated]; cmp x17, x16; b.ge cold
             *   else (r == x16):
             *     We can reload v.l into x16 in `cold`? No, ColdClose uses cc->reg.
             *     Instead: `ldr x17, [x16, #allocated]; ldr x16, [x16, #ob_size];
             *     cmp x16, x17; b.lt done; load_into(x16, v.l); b cold`! */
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
            int r = use_gpr(c, v.arg, A64_SCRATCH0);
            int rc = use_gpr(c, v.cond, A64_SCRATCH1);
            int cold = _PyJitAsm_Label(&c->a);
            int done = _PyJitAsm_Label(&c->a);
            a64_cmp_imm(&c->a, rc, 0);
            a64_b_cond(&c->a, A64_CC_EQ, cold);
            _PyJitAsm_Bind(&c->a, done);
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
                a64_store(&c->a, use_gpr(c, v.item, A64_SCRATCH1),
                          A64_SCRATCH0, imm * 8, 8);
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
            if (const_imm32(c, v.i, &imm)) {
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
            _PyJitV_obj_AddressAt v = _PyJitV_obj_AddressAt_of(ir, k);
            int base = use_gpr(c, v.obj, A64_SCRATCH0);
            int dst = def_reg(c, k);
            if (is_const(c, v.offset)) {
                int64_t off = _PyJitV_trace_Const_of(ir, v.offset).value;
                a64_add_imm(&c->a, dst, base, off);
            }
            else {
                int off = use_gpr(c, v.offset, A64_SCRATCH1);
                a64_add_rr(&c->a, dst, base, off);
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
            _PyJitV_arith_Add v = _PyJitV_arith_Add_of(ir, k);
            alu(c, k, v.a, v.b, A64_ALU_ADD);
            return;
        }
        case _PyJIT_OP_arith_Sub: {
            _PyJitV_arith_Sub v = _PyJitV_arith_Sub_of(ir, k);
            alu(c, k, v.a, v.b, A64_ALU_SUB);
            return;
        }
        case _PyJIT_OP_arith_And: {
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
    const _PyJitIR *ir = c->ir;
    switch (ins->op) {
        case _PyJIT_OP_arith_Eq: {
            if (try_fuse_bool_cmp(c, k, ins)) {
                return;
            }
            _PyJitV_arith_Eq v = _PyJitV_arith_Eq_of(ir, k);
            compare(c, k, v.a, v.b, A64_CC_EQ);
            return;
        }
        case _PyJIT_OP_arith_Ne: {
            if (try_fuse_bool_cmp(c, k, ins)) {
                return;
            }
            _PyJitV_arith_Ne v = _PyJitV_arith_Ne_of(ir, k);
            compare(c, k, v.a, v.b, A64_CC_NE);
            return;
        }
        case _PyJIT_OP_arith_Lt: {
            _PyJitV_arith_Lt v = _PyJitV_arith_Lt_of(ir, k);
            compare(c, k, v.a, v.b, A64_CC_LT);
            return;
        }
        case _PyJIT_OP_arith_Le: {
            _PyJitV_arith_Le v = _PyJitV_arith_Le_of(ir, k);
            compare(c, k, v.a, v.b, A64_CC_LE);
            return;
        }
        case _PyJIT_OP_arith_LtU: {
            _PyJitV_arith_LtU v = _PyJitV_arith_LtU_of(ir, k);
            compare(c, k, v.a, v.b, A64_CC_CC);
            return;
        }
        default:
            _PyTRACE_FAIL(c, "%%%u: %s is not an op of its lowering family", k,
                          _PyJit_Ops[ins->op].name);
    }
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
    int exit = case_exit(c, k, ncase);
    if (exit < 0) {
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
            int exit = case_exit(c, k, v.ncase);
            if (exit < 0) {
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

int
_PyJitTarget_TryLowerCall(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    (void)c;
    (void)k;
    (void)ins;
    return 0;
}

void
_PyJitTarget_Lower(_PyJitCodegen *c, _PyJitRef k)
{
    const _PyJitIns *ins = &c->ir->ins[k];
    if (_PyJitTarget_Rows[ins->op].lower == NULL) {
        _PyTRACE_FAIL(c, "%%%u: %s has no machine lowering", k,
                      _PyJit_Ops[ins->op].name);
    }
    _PyJitTarget_Rows[ins->op].lower(c, k, ins);
}

#endif  /* _PY_JIT_SUPPORTED */
