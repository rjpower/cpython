/*
 * Pure-IR constant folding, algebraic identities, comparison inversion,
 * and generated pattern matching implementing ir/api/jit_simplify.h.
 *
 * Evaluates constant integer/boolean ops (_PyJitFold_Builtin()), pure
 * single-case ops (_PyJitFold_EvalPureOp()), and outcome-table rows
 * (_PyJitFold_CallRow()) while preserving 64-bit wrap, 0..63 shift bounds,
 * and checked tag/untag preconditions. _PyJitSimplify_Pattern() matches
 * rules compiled from lib/rules.rop into generated_jit_patterns.c.h
 * using an optional _PyJitFactQuery oracle.
 *
 * Pass scheduling and IR rewrite application live in method/ and
 * trace/passes/.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_object.h"          // _PyNone_Type
#include "pycore_value.h"           // PyValue_*
#include "jit_simplify.h"

#ifdef _PY_JIT_SUPPORTED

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

int
_PyJitFold_EvalPureOp(uint16_t op, const uint64_t *args, int nargs, int64_t *out)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (!info->pure || info->ncases != 1 || nargs <= 0 || nargs > _PyJIT_MAX_ARGS) {
        return 0;
    }
    if (nargs == 1) {
        /* Precondition-checked constant tag/untag conversions so callers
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
    if (info->nrequires != 0) {
        return 0;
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
    if (other >= ir->nins || ir->ins[other].op != _PyJIT_OP_trace_Const) {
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
    switch (ins->op) {
        case _PyJIT_OP_trace_Const:
            return (_PyJitRep_IsInt(ins->rep) || ins->rep == _PyJIT_REP_SCALED) &&
                   ins->imm >= 0;
        case _PyJIT_OP_mem_Load8:
        case _PyJIT_OP_mem_Load16:
        case _PyJIT_OP_mem_Load32:
            return 1;
        case _PyJIT_OP_obj_LoadField:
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
                if (a[1] < ir->nins && ir->ins[a[1]].op == _PyJIT_OP_trace_Const &&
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
                    if (wi->op == _PyJIT_OP_trace_Const && wi->rep == _PyJIT_REP_WORD) {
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
        else if (r < ir->nins && ir->ins[r].op == _PyJIT_OP_trace_Const) {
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

#endif  /* _PY_JIT_SUPPORTED */
