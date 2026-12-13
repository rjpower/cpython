/* Shared pure-IR constant folding, algebraic identities, and fact-driven
 * test evaluation (Python/jit/ir/api/jit_simplify.h). */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "jit_simplify.h"

#ifdef _PY_JIT_SUPPORTED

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
    if (!info->pure || info->ncases != 1 || info->nrequires != 0 ||
        nargs <= 0 || nargs > _PyJIT_MAX_ARGS) {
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

static inline int
is_const(const _PyJitIR *ir, _PyJitRef r)
{
    return r < ir->nins && ir->ins[r].op == _PyJIT_OP_trace_Const;
}

static inline int
rep_compatible(uint8_t want, uint8_t have)
{
    return want == _PyJIT_REP_NONE || _PyJitRep_Accepts(want, have);
}

static inline int
rep_matches_fold(uint8_t want, uint8_t have, int exact_rep)
{
    return exact_rep ? (want == _PyJIT_REP_NONE || have == want)
                     : rep_compatible(want, have);
}

int
_PyJitFold_IsCompareOp(uint16_t op)
{
    return op == _PyJIT_OP_arith_Eq ||
           op == _PyJIT_OP_arith_Ne ||
           op == _PyJIT_OP_arith_Lt ||
           op == _PyJIT_OP_arith_Le;
}

int
_PyJitFold_Algebraic(const _PyJitIR *ir, uint16_t op, uint8_t rep,
                     const _PyJitRef *args, int nargs, int exact_rep,
                     _PyJitRef *out_ref, uint8_t *out_const_rep,
                     int64_t *out_const_val)
{
    if (nargs == 1 && op == _PyJIT_OP_val_IntIndex && args[0] < ir->nins &&
        ir->ins[args[0]].op == _PyJIT_OP_val_FromInlineInt) {
        _PyJitRef inner = _PyJitV_val_FromInlineInt_of(ir, args[0]).v;
        if (inner < ir->nins &&
            rep_matches_fold(rep, ir->ins[inner].rep, exact_rep)) {
            *out_ref = inner;
            return 1;
        }
    }
    if (nargs != 2) {
        return 0;
    }
    uint8_t rrep = rep != _PyJIT_REP_NONE ? rep : _PyJit_Ops[op].cases[0];
    if (rrep == _PyJIT_REP_ANY) {
        rrep = ir->ins[args[0]].rep;
    }

    if (args[0] == args[1]) {
        if (op == _PyJIT_OP_arith_Eq) {
            *out_const_rep = _PyJIT_REP_BOOL;
            *out_const_val = 1;
            return 2;
        }
        if (op == _PyJIT_OP_arith_Ne) {
            *out_const_rep = _PyJIT_REP_BOOL;
            *out_const_val = 0;
            return 2;
        }
        if ((op == _PyJIT_OP_arith_Sub || op == _PyJIT_OP_arith_Xor) &&
            _PyJitRep_IsInt(rrep)) {
            *out_const_rep = rrep;
            *out_const_val = 0;
            return 2;
        }
        if ((op == _PyJIT_OP_arith_And || op == _PyJIT_OP_arith_Or) &&
            rep_matches_fold(rep, ir->ins[args[0]].rep, exact_rep)) {
            *out_ref = args[0];
            return 1;
        }
    }
    if (op == _PyJIT_OP_arith_FoldFromEnd && is_const(ir, args[0]) &&
        _PyJitV_trace_Const_of(ir, args[0]).value >= 0) {
        int64_t v = _PyJitV_trace_Const_of(ir, args[0]).value;
        if (rep_matches_fold(rep, ir->ins[args[0]].rep, exact_rep)) {
            *out_ref = args[0];
            return 1;
        }
        *out_const_rep = rep != _PyJIT_REP_NONE ? rep : ir->ins[args[0]].rep;
        *out_const_val = v;
        return 2;
    }

    int c0 = is_const(ir, args[0]);
    int c1 = is_const(ir, args[1]);
    if (c0 == c1) {
        return 0;
    }
    _PyJitRef c_ref = c0 ? args[0] : args[1];
    _PyJitRef x = c0 ? args[1] : args[0];
    int64_t cv = _PyJitV_trace_Const_of(ir, c_ref).value;

    switch (op) {
        case _PyJIT_OP_arith_SameBool:
            if (cv != 0 && (!exact_rep || ir->ins[x].rep == _PyJIT_REP_BOOL)) {
                *out_ref = x;
                return 1;
            }
            if (cv == 0 && ir->ins[x].rep == _PyJIT_REP_BOOL &&
                ir->ins[x].op == _PyJIT_OP_arith_Eq) {
                _PyJitV_arith_Eq inner = _PyJitV_arith_Eq_of(ir, x);
                if (is_const(ir, inner.b) &&
                    _PyJitV_trace_Const_of(ir, inner.b).value == 0 &&
                    ir->ins[inner.a].rep == _PyJIT_REP_BOOL) {
                    *out_ref = inner.a;
                    return 1;
                }
                if (is_const(ir, inner.a) &&
                    _PyJitV_trace_Const_of(ir, inner.a).value == 0 &&
                    ir->ins[inner.b].rep == _PyJIT_REP_BOOL) {
                    *out_ref = inner.b;
                    return 1;
                }
            }
            return 0;
        case _PyJIT_OP_arith_Eq:
            if (ir->ins[x].rep == _PyJIT_REP_BOOL) {
                if (cv == 1) {
                    *out_ref = x;
                    return 1;
                }
                if (cv == 0 && ir->ins[x].op == _PyJIT_OP_arith_Eq) {
                    _PyJitV_arith_Eq inner = _PyJitV_arith_Eq_of(ir, x);
                    if (is_const(ir, inner.b) &&
                        _PyJitV_trace_Const_of(ir, inner.b).value == 0 &&
                        ir->ins[inner.a].rep == _PyJIT_REP_BOOL) {
                        *out_ref = inner.a;
                        return 1;
                    }
                    if (is_const(ir, inner.a) &&
                        _PyJitV_trace_Const_of(ir, inner.a).value == 0 &&
                        ir->ins[inner.b].rep == _PyJIT_REP_BOOL) {
                        *out_ref = inner.b;
                        return 1;
                    }
                }
            }
            return 0;
        case _PyJIT_OP_arith_Ne:
            if (cv == 0 && ir->ins[x].rep == _PyJIT_REP_BOOL) {
                *out_ref = x;
                return 1;
            }
            return 0;
        case _PyJIT_OP_arith_Add:
        case _PyJIT_OP_arith_Or:
        case _PyJIT_OP_arith_Xor:
            if (cv == 0 && rep_matches_fold(rep, ir->ins[x].rep, exact_rep)) {
                *out_ref = x;
                return 1;
            }
            return 0;
        case _PyJIT_OP_arith_Sub:
        case _PyJIT_OP_arith_Shl:
        case _PyJIT_OP_arith_Shr:
            if (c1 && cv == 0 && rep_matches_fold(rep, ir->ins[x].rep, exact_rep)) {
                *out_ref = x;
                return 1;
            }
            return 0;
        case _PyJIT_OP_arith_Mul:
            if (cv == 1 && rep_matches_fold(rep, ir->ins[x].rep, exact_rep)) {
                *out_ref = x;
                return 1;
            }
            if (cv == 0 && _PyJitRep_IsInt(rrep)) {
                *out_const_rep = rrep;
                *out_const_val = 0;
                return 2;
            }
            return 0;
        case _PyJIT_OP_arith_And:
            if (cv == 0 && _PyJitRep_IsInt(rrep)) {
                *out_const_rep = rrep;
                *out_const_val = 0;
                return 2;
            }
            return 0;
    }
    return 0;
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
            for (int b = 0; b < _PyTRACE_FACT_COUNT; b++) {
                if (info->sufficient[i].facts & _PyTRACE_FACT_BIT(b)) {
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
