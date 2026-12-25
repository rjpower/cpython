/*
 * Pure-IR constant folding, algebraic identities, comparison inversion,
 * generated pattern matching, atomic rewrite application, and shared
 * open-addressed pure-op CSE hashing implementing ir/api/jit_simplify.h.
 *
 * Evaluates constant integer/boolean ops (_PyJitFold_Builtin()), pure
 * single-case ops (_PyJitFold_EvalPureOp()), and outcome-table rows
 * (_PyJitFold_CallRow()) while preserving 64-bit wrap, 0..63 shift bounds,
 * and checked tag/untag preconditions. _PyJitSimplify_Pattern() matches
 * rules compiled from lib/rules.rop into generated_jit_patterns.c.h
 * using an optional _PyJitFactQuery oracle, and
 * _PyJitSimplify_ApplyRewrite() validates and materializes _PyJitRewrite
 * descriptors atomically through a consumer-supplied JitRewriteSink.
 *
 * Pass scheduling and frontend sink adapters live in method/ and
 * trace/passes/.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_object.h"          // _PyNone_Type
#include "pycore_value.h"           // PyValue_*
#define PYJIT_ALLOW_IR_IMPL 1
#include "ir_impl.h"
#include "jit_simplify.h"

#ifdef _PY_JIT_SUPPORTED

#include <math.h>
#include <string.h>

#include "generated_jit_patterns.c.h"

int
_PyJitFold_Builtin(int op, int64_t a, int64_t b, int64_t *out)
{
    uint64_t ua = (uint64_t)a, ub = (uint64_t)b;
    switch (op) {
        case _PyJIT_OP_arith_Add: *out = (int64_t)(ua + ub); return 1;
        case _PyJIT_OP_arith_Sub: *out = (int64_t)(ua - ub); return 1;
        case _PyJIT_OP_arith_Mul: *out = (int64_t)(ua * ub); return 1;
        case _PyJIT_OP_arith_And: *out = (int64_t)(ua & ub); return 1;
        case _PyJIT_OP_arith_Or: *out = (int64_t)(ua | ub); return 1;
        case _PyJIT_OP_arith_Xor: *out = (int64_t)(ua ^ ub); return 1;
        /* The checker admits only a constant count in 0..63 (rop_layouts.SHIFTS),
         * and Shr only on a signed type */
        case _PyJIT_OP_arith_Shl:
            if (ub > 63) {
                return 0;
            }
            *out = (int64_t)(ua << ub);
            return 1;
        case _PyJIT_OP_arith_Shr:
            if (ub > 63) {
                return 0;
            }
            *out = Py_ARITHMETIC_RIGHT_SHIFT(int64_t, a, (int)ub);
            return 1;
        case _PyJIT_OP_arith_ShrU:
            if (ub > 63) {
                return 0;
            }
            *out = (int64_t)(ua >> ub);
            return 1;
        case _PyJIT_OP_arith_Eq: *out = a == b; return 1;
        case _PyJIT_OP_arith_Ne: *out = a != b; return 1;
        case _PyJIT_OP_arith_Lt: *out = a < b; return 1;
        case _PyJIT_OP_arith_Le: *out = a <= b; return 1;
        case _PyJIT_OP_arith_LtU: *out = ua < ub; return 1;
        case _PyJIT_OP_arith_SameBool: *out = (a != 0) == (b != 0); return 1;
    }
    return 0;
}

int
_PyJitFold_CallRow(int op, const uint64_t *args, _PyTraceRet *ret)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (info->eval == NULL) {
        return -1;
    }
    uint64_t parts[_PyTRACE_NPARTS] = {0};
    info->eval(args, parts);
    return _PyTrace_CallOutcome(op, parts, ret);
}

/* Verify constant-operand domain preconditions for a pure op before invoking
 * its C row adapter (prevents UB/assert failures on PyValue_NULL, NaN, or
 * unaligned/out-of-range constants).  Returns 1 if safe to call, 0 otherwise. */
static int
fold_check_domain(const _PyJitOpInfo *info, const uint64_t *args, int nargs)
{
    for (int i = 0; i < nargs && i < info->nargs; i++) {
        if (info->args[i] == _PyJIT_REP_WORD && i < 8 &&
            (info->maybe_args & (1u << i)) == 0 && args[i] == 0)
        {
            return 0;
        }
    }
    for (int i = 0; i < info->nrequires; i++) {
        if (info->requires[i].home) {
            return 0;
        }
        uint8_t idx = info->requires[i].arg;
        if (idx >= (uint8_t)nargs) {
            return 0;
        }
        uint64_t raw = args[idx];
        PyValueBorrow cv = {.bits = raw};
        switch (info->requires[i].fact) {
            case _PyJIT_FACT_PRESENT:
                if (PyValue_IsNull(cv)) {
                    return 0;
                }
                break;
            case _PyJIT_FACT_OBJECT:
                if (PyValue_IsNull(cv) || !PyValue_IsObject(cv)) {
                    return 0;
                }
                break;
            case _PyJIT_FACT_INLINE_INT:
                if (!PyValue_IsInlineInt(cv)) {
                    return 0;
                }
                break;
            case _PyJIT_FACT_INLINE_FLOAT:
                if (!PyValue_IsInlineFloat(cv)) {
                    return 0;
                }
                break;
            case _PyJIT_FACT_INLINE_NUMBER:
                if (!PyValue_IsInlineInt(cv) && !PyValue_IsInlineFloat(cv)) {
                    return 0;
                }
                break;
            case _PyJIT_FACT_TAGGED_INDEX:
                if (!PyValue_IsTaggedIndex(cv)) {
                    return 0;
                }
                break;
            case _PyJIT_FACT_NOT_NAN: {
                double d;
                memcpy(&d, &raw, sizeof(d));
                if (isnan(d)) {
                    return 0;
                }
                break;
            }
            default:
                return 0;
        }
    }
    return 1;
}

int
_PyJitFold_EvalPureOp(uint16_t op, const uint64_t *args, int nargs, int64_t *out)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (!info->pure || info->ncases != 1 || nargs < 0 || nargs > _PyJIT_MAX_ARGS) {
        return 0;
    }
    if (!fold_check_domain(info, args, nargs)) {
        return 0;
    }
    if (nargs == 1) {
        /* Precondition-checked constant tag/untag/conversion ops so callers
         * never duplicate these checks or trip debug assertions on out-of-range
         * or wrong-tag constants. */
        switch (op) {
            case _PyJIT_OP_val_FromInlineInt: {
                int64_t v = (int64_t)args[0];
                if (!_PyValue_IntFitsInline(v)) {
                    return 0;
                }
                *out = (int64_t)PyValue_FromInlineInt(v).bits;
                return 1;
            }
            case _PyJIT_OP_val_ScaleInt: {
                int64_t v = (int64_t)args[0];
                if (!_PyValue_IntFitsInline(v)) {
                    return 0;
                }
                *out = (int64_t)((uint64_t)v << Py_INT_SHIFT);
                return 1;
            }
            case _PyJIT_OP_val_FromIntScaled:
            case _PyJIT_OP_val_ScaledIndex: {
                if ((args[0] & (((uint64_t)1 << Py_INT_SHIFT) - 1)) != 0) {
                    return 0;
                }
                break;
            }
            case _PyJIT_OP_val_TagIndex: {
                int64_t i = (int64_t)args[0];
                if (i < -1 || i >= (INT64_C(1) << 47)) {
                    return 0;
                }
                *out = (int64_t)PyValue_TagIndex((Py_ssize_t)i).bits;
                return 1;
            }
            case _PyJIT_OP_val_AsObject: {
                PyValue cv = {.bits = args[0]};
                if (!PyValue_IsObject(cv)) {
                    return 0;
                }
                *out = (int64_t)(uintptr_t)PyValue_AsKnownObjectBorrow(cv);
                return 1;
            }
            case _PyJIT_OP_val_IntScaled: {
                PyValueBorrow cv = {.bits = args[0]};
                if (!PyValue_IsInlineInt(cv)) {
                    return 0;
                }
                *out = (int64_t)((uint64_t)PyValue_InlineInt64(cv) << Py_INT_SHIFT);
                return 1;
            }
            case _PyJIT_OP_val_IntIndex: {
                PyValueBorrow cv = {.bits = args[0]};
                if (!PyValue_IsInlineInt(cv)) {
                    return 0;
                }
                *out = PyValue_InlineInt64(cv);
                return 1;
            }
            case _PyJIT_OP_val_UntagIndex: {
                PyValueBorrow cv = {.bits = args[0]};
                if (!PyValue_IsTaggedIndex(cv)) {
                    return 0;
                }
                *out = (int64_t)PyValue_UntagIndex(cv);
                return 1;
            }
            default:
                break;
        }
    }
    if (nargs == 2 && _PyJitFold_Builtin(op, (int64_t)args[0], (int64_t)args[1], out)) {
        return 1;
    }
    if (info->eval != NULL) {
        _PyTraceRet ret;
        if (_PyJitFold_CallRow(op, args, &ret) == 0 && ret.index == 0) {
            *out = (int64_t)ret.payload;
            return 1;
        }
    }
    return 0;
}

int
_PyJitFold_EvalPureCases(uint16_t op, const uint64_t *args, int nargs,
                         int64_t *out_case, int64_t *out_val)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (!info->pure || nargs < 0 || nargs > _PyJIT_MAX_ARGS) {
        return 0;
    }
    if (info->ncases == 1) {
        if (_PyJitFold_EvalPureOp(op, args, nargs, out_val)) {
            *out_case = 0;
            return 1;
        }
        return 0;
    }
    if (!fold_check_domain(info, args, nargs)) {
        return 0;
    }
    _PyTraceRet ret;
    if (_PyJitFold_CallRow(op, args, &ret) < 0) {
        return 0;
    }
    *out_case = ret.index;
    *out_val = (int64_t)ret.payload;
    return 1;
}

int
_PyJitFold_IsCompareOp(uint16_t op)
{
    uint16_t inv;
    int swap, comm;
    return _PyJitFold_InvertCompareOp(op, &inv, &swap, &comm);
}

int
_PyJitFold_InvertCompareOp(uint16_t op, uint16_t *inv_op, int *swap, int *comm)
{
    *swap = 0;
    *comm = 0;
    switch (op) {
        case _PyJIT_OP_arith_Eq:
            *inv_op = _PyJIT_OP_arith_Ne;
            *comm = 1;
            return 1;
        case _PyJIT_OP_arith_Ne:
            *inv_op = _PyJIT_OP_arith_Eq;
            *comm = 1;
            return 1;
        case _PyJIT_OP_arith_Lt:
            *inv_op = _PyJIT_OP_arith_Le;
            *swap = 1;
            return 1;
        case _PyJIT_OP_arith_Le:
            *inv_op = _PyJIT_OP_arith_Lt;
            *swap = 1;
            return 1;
        default:
            *inv_op = 0;
            return 0;
    }
}

int
_PyJitSimplify_MatchBoolConstCmp(const _PyJitIR *ir, const _PyJitIns *ins,
                                 _PyJitRef bool_ref, int *out_neg)
{
    uint16_t op = ins->op;
    if (op != _PyJIT_OP_arith_SameBool &&
        !(bool_ref < ir->nins && ir->ins[bool_ref].rep == _PyJIT_REP_BOOL &&
          (op == _PyJIT_OP_arith_Eq || op == _PyJIT_OP_arith_Ne)))
    {
        return 0;
    }
    const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
    _PyJitRef other = (a[0] == bool_ref) ? a[1]
                    : (a[1] == bool_ref ? a[0] : _PyJIT_NO_REF);
    if (other >= ir->nins || ir->ins[other].op != _PyJIT_OP_core_Const) {
        return 0;
    }
    int64_t imm = ir->ins[other].imm;
    if (imm != 0 && imm != 1) {
        return 0;
    }
    if (out_neg != NULL) {
        *out_neg = (op == _PyJIT_OP_arith_Ne) ? (imm == 1) : (imm == 0);
    }
    return 1;
}

static int
is_nonneg_depth(const _PyJitIR *ir, _PyJitRef r, int depth)
{
    if (r >= ir->nins || depth > 4) {
        return 0;
    }
    const _PyJitIns *ins = &ir->ins[r];
    if (ins->rep == _PyJIT_REP_BOOL) {
        return 1;
    }
    if (_PyJitOp_IsFieldOp(ins->op) && _PyJitOp_IsLoad(ins->op) &&
        !_PyJitOp_IsFrameSlotLoad(ins->op))
    {
        if (ins->field < _PyJIT_FIELD_COUNT) {
            const _PyJitFieldInfo *fi = &_PyJit_Fields[ins->field];
            if (fi->size < 8 && !fi->is_signed) {
                return 1;
            }
            switch (ins->field) {
                case _PyJIT_FIELD_List_size:
                case _PyJIT_FIELD_Tuple_size:
                case _PyJIT_FIELD_Unicode_length:
                case _PyJIT_FIELD_Dict_used:
                case _PyJIT_FIELD_Set_used:
                case _PyJIT_FIELD_FrozenSet_used:
                    return 1;
                default:
                    break;
            }
        }
        return 0;
    }
    switch (ins->op) {
        case _PyJIT_OP_core_Const:
            return (_PyJitRep_IsInt(ins->rep) || ins->rep == _PyJIT_REP_SCALED) &&
                   ins->imm >= 0;
        case _PyJIT_OP_mem_Load8:
        case _PyJIT_OP_mem_Load16:
        case _PyJIT_OP_mem_Load32:
            return 1;
        case _PyJIT_OP_arith_AbsChecked:
            return ins->imm == 0;
        case _PyJIT_OP_arith_And:
            if (ins->nargs == 2) {
                const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
                return is_nonneg_depth(ir, a[0], depth + 1) ||
                       is_nonneg_depth(ir, a[1], depth + 1);
            }
            return 0;
        case _PyJIT_OP_arith_Or:
        case _PyJIT_OP_arith_Xor:
            if (ins->nargs == 2) {
                const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
                return is_nonneg_depth(ir, a[0], depth + 1) &&
                       is_nonneg_depth(ir, a[1], depth + 1);
            }
            return 0;
        case _PyJIT_OP_arith_Shr:
            if (ins->nargs == 2) {
                const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
                return is_nonneg_depth(ir, a[0], depth + 1);
            }
            return 0;
        case _PyJIT_OP_arith_ShrU:
            if (ins->nargs == 2) {
                const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
                if (a[1] < ir->nins && ir->ins[a[1]].op == _PyJIT_OP_core_Const &&
                    ir->ins[a[1]].imm >= 1 && ir->ins[a[1]].imm <= 63)
                {
                    return 1;
                }
                return is_nonneg_depth(ir, a[0], depth + 1);
            }
            return 0;
        case _PyJIT_OP_val_ScaledIndex:
            if (ins->nargs == 1) {
                return is_nonneg_depth(ir, _PyJitIR_Operands(ir, ins)[0], depth + 1);
            }
            return 0;
        case _PyJIT_OP_val_IntIndex:
        case _PyJIT_OP_val_IntScaled:
            if (ins->nargs == 1) {
                _PyJitRef w = _PyJitIR_Operands(ir, ins)[0];
                if (w < ir->nins) {
                    const _PyJitIns *wi = &ir->ins[w];
                    if (wi->op == _PyJIT_OP_val_FromInlineInt && wi->nargs == 1) {
                        return is_nonneg_depth(ir, _PyJitIR_Operands(ir, wi)[0], depth + 1);
                    }
                    if (wi->op == _PyJIT_OP_core_Const && wi->rep == _PyJIT_REP_WORD) {
                        PyValueBorrow cv = {.bits = (uint64_t)wi->imm};
                        return PyValue_IsInlineInt(cv) && PyValue_InlineInt64(cv) >= 0;
                    }
                }
            }
            return 0;
        default:
            return 0;
    }
}

int
_PyJitSimplify_IsNonNeg(const _PyJitIR *ir, _PyJitRef ref)
{
    return is_nonneg_depth(ir, ref, 0);
}

static int
simplify_eval_rewrite_op(const _PyJitIR *ir, const _PyJitRewriteOp *op,
                         int64_t *out)
{
    if (op->nargs == 0 || op->nargs > 2) {
        return 0;
    }
    uint64_t cv[2] = {0, 0};
    for (int i = 0; i < op->nargs; i++) {
        _PyJitRef r = op->args[i];
        if (r == _PyJIT_REWRITE_IMM) {
            cv[i] = (uint64_t)op->const_val[i];
        }
        else if (r < ir->nins && ir->ins[r].op == _PyJIT_OP_core_Const) {
            cv[i] = (uint64_t)ir->ins[r].imm;
        }
        else {
            return 0;
        }
    }
    return _PyJitFold_EvalPureOp(op->op, cv, op->nargs, out);
}

int
_PyJitSimplify_Pattern(const _PyJitIR *ir, const _PyJitIns *proto,
                       const _PyJitRef *args, const _PyJitFactQuery *fq,
                       _PyJitRewrite *out)
{
    if (!_PyJitSimplify_OpHasPattern(proto->op)) {
        return 0;
    }
    if (!_pyjit_simplify_pattern(ir, proto, args, fq, out)) {
        return 0;
    }
    if (out->kind != _PyJIT_REWRITE_OPS) {
        return 1;
    }
    /* Collapse a 2-op chain whose first op has all-constant operands
     * (e.g. reassociation `Add(x, Add(c1, c2))`) into a single op with an
     * inline constant, then check constant/identity folds on the result. */
    if (out->nops == 2) {
        int64_t c0 = 0;
        if (simplify_eval_rewrite_op(ir, &out->ops[0], &c0)) {
            uint8_t c0_rep = out->ops[0].rep;
            _PyJitRewriteOp op1 = out->ops[1];
            for (int i = 0; i < op1.nargs; i++) {
                if (op1.args[i] == _PyJIT_REWRITE_TEMP0) {
                    op1.args[i] = _PyJIT_REWRITE_IMM;
                    op1.const_rep[i] = c0_rep;
                    op1.const_val[i] = c0;
                }
            }
            out->nops = 1;
            out->ops[0] = op1;
        }
    }
    if (out->nops == 1) {
        int64_t c = 0;
        if (simplify_eval_rewrite_op(ir, &out->ops[0], &c)) {
            out->kind = _PyJIT_REWRITE_CONST;
            out->rep = out->ops[0].rep;
            out->imm = c;
            return 1;
        }
        const _PyJitRewriteOp *o = &out->ops[0];
        if (o->nargs == 2) {
            int i0 = (o->args[0] == _PyJIT_REWRITE_IMM);
            int i1 = (o->args[1] == _PyJIT_REWRITE_IMM);
            if (i0 != i1) {
                int ci = i0 ? 0 : 1;
                _PyJitRef x = o->args[1 - ci];
                int64_t cv = o->const_val[ci];
                int exact_ok = (x < ir->nins &&
                                (proto->rep == _PyJIT_REP_NONE ||
                                 ir->ins[x].rep == proto->rep));
                if (cv == 0) {
                    if ((o->op == _PyJIT_OP_arith_Add ||
                         o->op == _PyJIT_OP_arith_Or ||
                         o->op == _PyJIT_OP_arith_Xor ||
                         (o->op == _PyJIT_OP_arith_Sub && ci == 1)) && exact_ok) {
                        out->kind = _PyJIT_REWRITE_REF;
                        out->ref = x;
                        return 1;
                    }
                    if ((o->op == _PyJIT_OP_arith_Mul ||
                         o->op == _PyJIT_OP_arith_And) &&
                        x < ir->nins &&
                        (_PyJitRep_IsInt(ir->ins[x].rep) ||
                         ir->ins[x].rep == _PyJIT_REP_SCALED)) {
                        out->kind = _PyJIT_REWRITE_CONST;
                        out->rep = o->rep;
                        out->imm = 0;
                        return 1;
                    }
                }
                else if (cv == 1 && o->op == _PyJIT_OP_arith_Mul && exact_ok) {
                    out->kind = _PyJIT_REWRITE_REF;
                    out->ref = x;
                    return 1;
                }
                else if (cv == -1) {
                    if (o->op == _PyJIT_OP_arith_And && exact_ok) {
                        out->kind = _PyJIT_REWRITE_REF;
                        out->ref = x;
                        return 1;
                    }
                    if (o->op == _PyJIT_OP_arith_Or && x < ir->nins &&
                        (ir->ins[x].rep == _PyJIT_REP_I64 ||
                         ir->ins[x].rep == _PyJIT_REP_SIZE)) {
                        out->kind = _PyJIT_REWRITE_CONST;
                        out->rep = o->rep;
                        out->imm = -1;
                        return 1;
                    }
                }
            }
        }
    }
    return 1;
}

int
_PyJitSimplify_ValidateRewrite(const _PyJitRewrite *rw,
                               const JitRewriteSink *sink,
                               uint32_t *out_need_ins)
{
    if (rw == NULL || sink == NULL) {
        return -1;
    }
    int check_limit = ((sink->flags & _PyJIT_REWRITE_F_REF_LIMIT) != 0 ||
                       sink->ref_map != NULL);
    switch (rw->kind) {
        case _PyJIT_REWRITE_NONE:
            return 0;
        case _PyJIT_REWRITE_REF:
            if (rw->ref >= _PyJIT_REWRITE_IMM) {
                return -1;
            }
            if (check_limit && rw->ref >= sink->ref_limit) {
                return 0;
            }
            if (out_need_ins != NULL) {
                *out_need_ins = 0;
            }
            return 1;
        case _PyJIT_REWRITE_CONST:
            if (sink->constant == NULL ||
                !_pyjit_rewrite_op_allowed(_PyJIT_OP_core_Const, sink)) {
                return 0;
            }
            if (out_need_ins != NULL) {
                *out_need_ins = 1;
            }
            return 1;
        case _PyJIT_REWRITE_OPS: {
            if (rw->nops == 0 || rw->nops > 2) {
                return -1;
            }
            if (sink->emit == NULL) {
                return 0;
            }
            uint8_t cap_ops = (sink->max_ops != 0) ? sink->max_ops : 2;
            if (rw->nops > cap_ops) {
                return 0;
            }
            uint32_t need = rw->nops;
            for (uint8_t s = 0; s < rw->nops; s++) {
                const _PyJitRewriteOp *o = &rw->ops[s];
                if (o->nargs > 2 || o->op >= _PyJIT_OP_COUNT) {
                    return -1;
                }
                if (!_pyjit_rewrite_op_allowed(o->op, sink)) {
                    return 0;
                }
                for (uint8_t i = 0; i < o->nargs; i++) {
                    _PyJitRef a = o->args[i];
                    if (a == _PyJIT_REWRITE_TEMP0) {
                        if (s == 0) {
                            return -1;
                        }
                    }
                    else if (a == _PyJIT_REWRITE_IMM) {
                        if ((sink->flags & _PyJIT_REWRITE_F_NO_IMM) != 0 ||
                            sink->constant == NULL ||
                            !_pyjit_rewrite_op_allowed(_PyJIT_OP_core_Const, sink))
                        {
                            return 0;
                        }
                        need++;
                    }
                    else if (a >= _PyJIT_REWRITE_IMM) {
                        return -1;
                    }
                    else if (check_limit && a >= sink->ref_limit) {
                        return 0;
                    }
                }
            }
            if (out_need_ins != NULL) {
                *out_need_ins = need;
            }
            return 1;
        }
        default:
            return -1;
    }
}

int
_PyJitSimplify_ApplyRewrite(const _PyJitRewrite *rw,
                            const JitRewriteSink *sink,
                            _PyJitRef *out_ref)
{
    if (rw == NULL || sink == NULL || out_ref == NULL) {
        return -1;
    }
    uint32_t need_ins = 0;
    int valid = _PyJitSimplify_ValidateRewrite(rw, sink, &need_ins);
    if (valid <= 0) {
        return valid;
    }
    if (sink->can_apply != NULL) {
        int ok = sink->can_apply(sink->ctx, rw, need_ins);
        if (ok <= 0) {
            return ok;
        }
    }
    if (rw->kind == _PyJIT_REWRITE_REF) {
        _PyJitRef mapped = (sink->ref_map != NULL) ? sink->ref_map[rw->ref] : rw->ref;
        if (mapped == _PyJIT_NO_REF) {
            return -1;
        }
        if (sink->replace_ref != NULL) {
            return sink->replace_ref(sink->ctx, mapped, out_ref);
        }
        *out_ref = mapped;
        return 1;
    }
    if (rw->kind == _PyJIT_REWRITE_CONST) {
        _PyJitRef r = sink->constant(sink->ctx, rw->rep, rw->imm);
        if (r == _PyJIT_NO_REF) {
            return -1;
        }
        *out_ref = r;
        return 1;
    }

    int has_rollback = (sink->checkpoint != NULL && sink->rollback != NULL);
    uint32_t mark = has_rollback ? sink->checkpoint(sink->ctx) : 0;
    _PyJitRef prev = _PyJIT_NO_REF;
    for (uint8_t s = 0; s < rw->nops; s++) {
        const _PyJitRewriteOp *o = &rw->ops[s];
        _PyJitRef op_args[2] = {_PyJIT_NO_REF, _PyJIT_NO_REF};
        for (uint8_t i = 0; i < o->nargs; i++) {
            _PyJitRef a = o->args[i];
            if (a == _PyJIT_REWRITE_TEMP0) {
                op_args[i] = prev;
            }
            else if (a == _PyJIT_REWRITE_IMM) {
                op_args[i] = sink->constant(sink->ctx, o->const_rep[i],
                                            o->const_val[i]);
            }
            else {
                op_args[i] = (sink->ref_map != NULL) ? sink->ref_map[a] : a;
            }
            if (op_args[i] == _PyJIT_NO_REF) {
                if (has_rollback) {
                    sink->rollback(sink->ctx, mark);
                }
                return -1;
            }
        }
        _PyJitIns ins = {
            .op = o->op,
            .rep = o->rep,
            .nargs = o->nargs,
            .own = _PyJIT_OWN_NONE,
            .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP,
            .field = _PyJIT_FIELD_COUNT,
        };
        prev = sink->emit(sink->ctx, &ins, op_args);
        if (prev == _PyJIT_NO_REF) {
            if (has_rollback) {
                sink->rollback(sink->ctx, mark);
            }
            return -1;
        }
    }
    *out_ref = prev;
    return 1;
}

typedef struct {
    _PyJitIR *ir;
    uint32_t k;
    int (*replace_ref)(void *ctx, _PyJitRef ref, _PyJitRef *out_ref);
    void *user_ctx;
    int *out_was_same;
} JitInPlaceRewriteCtx;

static int
inplace_rw_can_apply(void *ctx, const _PyJitRewrite *rw, uint32_t need_ins)
{
    (void)need_ins;
    const JitInPlaceRewriteCtx *rc = (const JitInPlaceRewriteCtx *)ctx;
    const _PyJitIR *ir = rc->ir;
    const _PyJitIns *ins = &ir->ins[rc->k];
    if (rw->kind == _PyJIT_REWRITE_REF) {
        return ir->ins[rw->ref].rep == ins->rep;
    }
    if (rw->kind == _PyJIT_REWRITE_CONST) {
        return rw->rep == ins->rep;
    }
    if (rw->kind == _PyJIT_REWRITE_OPS) {
        const _PyJitRewriteOp *o = &rw->ops[0];
        if (o->rep != ins->rep || o->nargs > ins->nargs) {
            return 0;
        }
        const _PyJitRef *dst = &ir->operands[ins->args];
        int same = (ins->op == o->op && ins->nargs == o->nargs &&
                    ins->field == _PyJIT_FIELD_COUNT && ins->imm == 0);
        for (uint8_t j = 0; same && j < o->nargs; j++) {
            if (dst[j] != o->args[j]) {
                same = 0;
            }
        }
        if (same) {
            if (rc->out_was_same != NULL) {
                *rc->out_was_same = 1;
            }
            return 0;
        }
        return 1;
    }
    return 0;
}

static int
inplace_rw_replace_ref(void *ctx, _PyJitRef ref, _PyJitRef *out_ref)
{
    const JitInPlaceRewriteCtx *rc = (const JitInPlaceRewriteCtx *)ctx;
    if (rc->replace_ref == NULL) {
        return 0;
    }
    return rc->replace_ref(rc->user_ctx, ref, out_ref);
}

static _PyJitRef
inplace_rw_const(void *ctx, uint8_t rep, int64_t val)
{
    const JitInPlaceRewriteCtx *rc = (const JitInPlaceRewriteCtx *)ctx;
    rc->ir->ins[rc->k] = (_PyJitIns){
        .op = _PyJIT_OP_core_Const,
        .rep = rep,
        .nargs = 0,
        .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
        .imm = val,
    };
    return (_PyJitRef)rc->k;
}

static _PyJitRef
inplace_rw_emit(void *ctx, const _PyJitIns *o, const _PyJitRef *args)
{
    const JitInPlaceRewriteCtx *rc = (const JitInPlaceRewriteCtx *)ctx;
    _PyJitIns *mins = &rc->ir->ins[rc->k];
    _PyJitRef *dst = &rc->ir->operands[mins->args];
    mins->op = o->op;
    mins->field = o->field;
    mins->imm = o->imm;
    mins->nargs = o->nargs;
    for (uint8_t j = 0; j < o->nargs; j++) {
        dst[j] = args[j];
    }
    return (_PyJitRef)rc->k;
}

int
_PyJitSimplify_ApplyInPlace(_PyJitIR *ir, uint32_t k,
                            const _PyJitRewrite *rw,
                            int (*replace_ref)(void *ctx, _PyJitRef ref,
                                               _PyJitRef *out_ref),
                            void *ctx,
                            int *out_was_same,
                            _PyJitRef *out_ref)
{
    if (out_was_same != NULL) {
        *out_was_same = 0;
    }
    if (ir == NULL || k >= ir->nins || rw == NULL || out_ref == NULL) {
        return -1;
    }
    JitInPlaceRewriteCtx rctx = {ir, k, replace_ref, ctx, out_was_same};
    const JitRewriteSink sink = {
        .ctx = &rctx,
        .constant = inplace_rw_const,
        .emit = inplace_rw_emit,
        .replace_ref = inplace_rw_replace_ref,
        .can_apply = inplace_rw_can_apply,
        .ref_limit = k,
        .max_ops = 1,
        .flags = _PyJIT_REWRITE_F_NO_IMM | _PyJIT_REWRITE_F_REF_LIMIT,
    };
    return _PyJitSimplify_ApplyRewrite(rw, &sink, out_ref);
}

/* Whether a test row of two operands declares the same facts of each */
static int
same_tests_of_both(const _PyJitOpInfo *info)
{
    uint32_t of[2] = {0, 0};
    for (int i = 0; i < info->ntests; i++) {
        if (info->tests[i].arg > 1 || info->tests[i].type != NULL) {
            return 0;
        }
        of[info->tests[i].arg] |= 1u << info->tests[i].fact;
    }
    return of[0] == of[1];
}

int
_PyJitFold_TestByFacts(const _PyJitOpInfo *info, const _PyJitRef *args,
                       int nargs, _PyJitFactQueryFn query, const void *ctx,
                       int *out_from_in, int *out_known_arg)
{
    if (out_from_in != NULL) {
        *out_from_in = 0;
    }
    if (out_known_arg != NULL) {
        *out_known_arg = -1;
    }
    if (info->ntests == 0 && info->nsufficient == 0) {
        return -1;
    }

    int all = (info->ntests > 0);
    int known[2] = {1, 1};
    int any_in = 0;
    for (int i = 0; i < info->ntests; i++) {
        if (info->tests[i].arg >= nargs) {
            return -1;
        }
        int fi = 0;
        int v = query(ctx, info->tests[i].fact, info->tests[i].type,
                      args[info->tests[i].arg], &fi);
        if (v == 0) {
            if (out_from_in != NULL) {
                *out_from_in = fi;
            }
            return 0;
        }
        if (v == 1) {
            any_in |= fi;
        }
        else {
            all = 0;
        }
        if (info->tests[i].arg < 2) {
            known[info->tests[i].arg] &= (v == 1);
        }
    }

    if (out_known_arg != NULL && !all && info->tests_decide && nargs == 2 &&
        args[0] != args[1] && known[0] != known[1] &&
        same_tests_of_both(info)) {
        *out_known_arg = known[0] ? 0 : 1;
        return -1;
    }

    int none = (info->nsufficient > 0);
    int fail_in = 0;
    for (int i = 0; i < info->nsufficient;) {
        int set = info->sufficient[i].set;
        int holds = 1, fails = 0, set_in = 0;
        for (; i < info->nsufficient && info->sufficient[i].set == set; i++) {
            if (info->sufficient[i].arg >= nargs) {
                holds = 0;
                continue;
            }
            for (int b = 0; b < _PyJIT_FACT_COUNT; b++) {
                if (info->sufficient[i].facts & _PyJIT_FACT_BIT(b)) {
                    int fi = 0;
                    int v = query(ctx, (uint8_t)b, NULL,
                                  args[info->sufficient[i].arg], &fi);
                    if (v == 1) {
                        set_in |= fi;
                    }
                    else {
                        holds = 0;
                    }
                    if (v == 0) {
                        fails = 1;
                        fail_in |= fi;
                    }
                }
            }
        }
        if (holds) {
            if (out_from_in != NULL) {
                *out_from_in = set_in;
            }
            return 1;
        }
        none &= fails;
    }
    if (none && info->sufficient_decides) {
        if (out_from_in != NULL) {
            *out_from_in = fail_in;
        }
        return 0;
    }
    if (all && info->tests_decide) {
        if (out_from_in != NULL) {
            *out_from_in = any_in;
        }
        return 1;
    }
    return -1;
}

/* ---- Shared open-addressed pure-op CSE hash table ---- */

static inline _PyJitRef
cse_arg(const _PyJitRef *canon, uint32_t canon_n, _PyJitRef v)
{
    return (canon != NULL && v < canon_n) ? canon[v] : v;
}

static inline int
cse_is_comm(const _PyJitIns *ins, uint8_t flags)
{
    return (flags & _PyJIT_CSE_F_COMMUTATIVE) && ins->nargs == 2 &&
           _PyJitOp_IsCommutative(ins->op);
}

static uint32_t
cse_hash(const _PyJitIns *ins, const _PyJitRef *args,
         const _PyJitRef *canon, uint32_t canon_n, uint8_t flags)
{
    uint64_t h = (uint64_t)ins->op * 0x9E3779B97F4A7C15ULL;
    h ^= (uint64_t)ins->imm * 0xC2B2AE3D27D4EB4FULL;
    h ^= ((uint64_t)ins->field << 32) | ins->nargs;
    if (cse_is_comm(ins, flags)) {
        _PyJitRef a0 = cse_arg(canon, canon_n, args[0]);
        _PyJitRef a1 = cse_arg(canon, canon_n, args[1]);
        if (a0 > a1) {
            _PyJitRef t = a0; a0 = a1; a1 = t;
        }
        h = ((h ^ a0) * 0x100000001B3ULL ^ a1) * 0x100000001B3ULL;
    }
    else {
        for (int i = 0; i < ins->nargs; i++) {
            h = (h ^ cse_arg(canon, canon_n, args[i])) * 0x100000001B3ULL;
        }
    }
    return (uint32_t)(h ^ (h >> 29));
}

static _PyJitRef *
cse_probe(const JitCseTable *t, const _PyJitIR *ir, const _PyJitIns *ins,
          const _PyJitRef *args, const _PyJitRef *canon, uint32_t canon_n,
          uint8_t flags)
{
    uint32_t mask = t->cap - 1;
    uint32_t h = cse_hash(ins, args, canon, canon_n, flags) & mask;
    int comm = cse_is_comm(ins, flags);
    for (;; h = (h + 1) & mask) {
        _PyJitRef r = t->slots[h];
        if (r == _PyJIT_NO_REF) {
            return &t->slots[h];
        }
        const _PyJitIns *o = &ir->ins[r];
        if (o->op != ins->op || o->imm != ins->imm || o->field != ins->field ||
            o->nargs != ins->nargs || (ins->rep != _PyJIT_REP_NONE && o->rep != ins->rep))
        {
            continue;
        }
        const _PyJitRef *oa = _PyJitIR_Operands(ir, o);
        if (comm) {
            _PyJitRef o0 = cse_arg(canon, canon_n, oa[0]);
            _PyJitRef o1 = cse_arg(canon, canon_n, oa[1]);
            _PyJitRef a0 = cse_arg(canon, canon_n, args[0]);
            _PyJitRef a1 = cse_arg(canon, canon_n, args[1]);
            if ((o0 == a0 && o1 == a1) || (o0 == a1 && o1 == a0)) {
                return &t->slots[h];
            }
            continue;
        }
        int same = 1;
        for (int i = 0; same && i < ins->nargs; i++) {
            same = (cse_arg(canon, canon_n, oa[i]) == cse_arg(canon, canon_n, args[i]));
        }
        if (same) {
            return &t->slots[h];
        }
    }
}

_PyJitRef
_PyJitCse_Find(const JitCseTable *t, const _PyJitIR *ir, const _PyJitIns *proto,
               const _PyJitRef *args, const _PyJitRef *canon, uint32_t canon_n,
               uint8_t flags)
{
    return t->cap ? *cse_probe(t, ir, proto, args, canon, canon_n, flags) : _PyJIT_NO_REF;
}

_PyJitRef *
_PyJitCse_Slot(JitCseTable *t, _PyJitZone *zone, const _PyJitIR *ir,
               const _PyJitIns *proto, const _PyJitRef *args,
               const _PyJitRef *canon, uint32_t canon_n, uint8_t flags)
{
    if (t->used * 2 >= t->cap) {
        uint32_t cap = t->cap ? t->cap * 2 : 1024;
        _PyJitRef *table = _PyJitZone_Alloc(zone, (size_t)cap * sizeof(_PyJitRef));
        if (table == NULL) {
            return NULL;
        }
        memset(table, 0xFF, (size_t)cap * sizeof(_PyJitRef));
        for (uint32_t i = 0; i < t->cap; i++) {
            _PyJitRef r = t->slots[i];
            if (r == _PyJIT_NO_REF) {
                continue;
            }
            const _PyJitIns *ins = &ir->ins[r];
            uint32_t h = cse_hash(ins, _PyJitIR_Operands(ir, ins),
                                  canon, canon_n, flags) & (cap - 1);
            while (table[h] != _PyJIT_NO_REF) {
                h = (h + 1) & (cap - 1);
            }
            table[h] = r;
        }
        t->slots = table;
        t->cap = cap;
    }
    return cse_probe(t, ir, proto, args, canon, canon_n, flags);
}

#endif  /* _PY_JIT_SUPPORTED */
