/* The emitter (Include/internal/pycore_jit_pass.h): the rule driver
   that every instruction a builder emits passes through, the analyses it
   keeps as it appends, and the fold, CSE and guard rules (jit.md 6.8).

   A trace is a line with one loop, so every earlier instruction dominates
   a later one, and these rules run as the trace is emitted, as LuaJIT's
   FOLD, CSE and forwarding do:
   - fold: a pure op on constants is the constant it computes (the
     builtin arithmetic as the backend computes it, else the row's
     out-of-line copy); a test row whose operands' facts decide it is the
     Bool it gives;
   - cse: an op the op table declares pure (and a constant) is the earlier
     instruction that computes the same;
   - guards: a trace.Guard on a Bool that the trace has proven (an earlier
     guard on it or on its negation, or its test facts) is dropped and
     recorded for the verifier.  A guard is a compare over loads, so this
     is guard elimination as CSE of compares: a write to a field in a
     fact's definition makes the next load of it new, the compare new, and
     the guard stay;
   - load CSE and forwarding (Python/trace_mem.c).
   Pure values and facts survive trace.Loop; what loads know does not,
   unless the loop is peeled: then the loop takes a value from before
   trace.Loop, pure or loaded, only where it is invariant (below).

   Tracing is compiled out where the JIT is not supported. */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_jit_pass.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

/* ---- Constant arithmetic ---------------------------------------------- */

int
_PyTraceFold_Builtin(int op, int64_t a, int64_t b, int64_t *out)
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

/* A row called through its evaluation adapter, which converts each operand
 * word to the C function's parameter (rop_trace_ops.adapter_lines), and the
 * case it took, from the parts the call left */
int
_PyTraceFold_CallRow(int op, const uint64_t *args, _PyTraceRet *ret)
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
    if (nargs == 2 && _PyTraceFold_Builtin(op, (int64_t)args[0], (int64_t)args[1], out)) {
        return 1;
    }
    if (info->eval != NULL) {
        _PyTraceRet ret;
        if (_PyTraceFold_CallRow(op, args, &ret) == 0 && ret.index == 0) {
            *out = (int64_t)ret.payload;
            return 1;
        }
    }
    return 0;
}

static int
is_const(const _PyJitIR *ir, _PyJitRef r)
{
    return r < ir->nins && ir->ins[r].op == _PyJIT_OP_trace_Const;
}

/* A pure op on constants: 1 with *index (the case) and *value, or 0 */
static int
fold_const(const _PyJitIR *ir, int op, const _PyJitRef *args, int nargs,
           int64_t *index, int64_t *value)
{
    if (!_PyJit_Ops[op].pure) {
        return 0;
    }
    uint64_t v[_PyJIT_MAX_ARGS] = {0};
    int unwrap_dup = _PyJit_Ops[op].cases[0] != _PyJIT_REP_WORD;
    for (int i = 0; i < nargs; i++) {
        _PyJitRef a = args[i];
        if (unwrap_dup) {
            while (a < ir->nins && ir->ins[a].op == _PyJIT_OP_own_Dup) {
                a = _PyJitV_own_Dup_of(ir, a).value;
            }
        }
        if (!is_const(ir, a)) {
            return 0;
        }
        v[i] = (uint64_t)_PyJitV_trace_Const_of(ir, a).value;
    }
    *index = 0;
    if (nargs == 2 && _PyTraceFold_Builtin(op, (int64_t)v[0], (int64_t)v[1], value)) {
        return 1;
    }
    _PyTraceRet ret;
    if (_PyTraceFold_CallRow(op, v, &ret) < 0) {
        return 0;
    }
    *index = ret.index;
    *value = (int64_t)ret.payload;
    return 1;
}

int
_PyTraceEmit_FoldCases(const _PyTraceEmitter *em, int op, const _PyJitRef *args,
                       int nargs, int64_t *index, int64_t *value)
{
    if (!(em->passes & _PyTRACE_PASS_FOLD) &&
        _PyJit_Ops[op].lowering != _PyJIT_LOWER_NONE) {
        return 0;
    }
    return fold_const(em->ir, op, args, nargs, index, value);
}

/* ---- The rules --------------------------------------------------------- */

/* The rep of a pure op's result: its row's, or its first operand's */
static uint8_t
result_rep(const _PyJitIR *ir, const _PyJitIns *proto, const _PyJitRef *args)
{
    uint8_t rep = _PyJit_Ops[proto->op].cases[0];
    if (rep == _PyJIT_REP_ANY) {
        rep = proto->nargs ? ir->ins[args[0]].rep : _PyJIT_REP_I64;
    }
    return rep;
}

static int
rep_compatible(uint8_t want, uint8_t have)
{
    return want == _PyJIT_REP_NONE || _PyJitRep_Accepts(want, have);
}

static int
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
    if (nargs != 2) {
        return 0;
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
    uint8_t rrep = rep != _PyJIT_REP_NONE ? rep : _PyJit_Ops[op].cases[0];
    if (rrep == _PyJIT_REP_ANY) {
        rrep = ir->ins[args[0]].rep;
    }

    switch (op) {
        case _PyJIT_OP_arith_SameBool:
            if (cv != 0 && (!exact_rep || ir->ins[x].rep == _PyJIT_REP_BOOL)) {
                *out_ref = x;
                return 1;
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

/* Algebraic and identity folds for pure binary ops with one constant operand:
 * eliminates arith.Add(x, 0) (obj.ShapeCurrent), arith.SameBool(const, x)
 * (BranchNone / TestBranch), and double boolean negation arith.Eq(arith.Eq(y, 0), 0). */
static _PyJitRef
fold_algebraic(_PyTraceEmitter *em, _PyJitIns *proto, _PyJitRef *args)
{
    if (proto->nargs != 2) {
        return _PyTRACE_RULE_NEXT;
    }
    const _PyJitIR *ir = em->ir;
    /* Canonicalize arith.SameBool(0, x) -> arith.Eq(x, 0) and retry rules. */
    if (proto->op == _PyJIT_OP_arith_SameBool) {
        int c0 = is_const(ir, args[0]);
        int c1 = is_const(ir, args[1]);
        if (c0 != c1) {
            _PyJitRef c_ref = c0 ? args[0] : args[1];
            _PyJitRef x = c0 ? args[1] : args[0];
            if (_PyJitV_trace_Const_of(ir, c_ref).value == 0) {
                proto->op = _PyJIT_OP_arith_Eq;
                args[0] = x;
                args[1] = c_ref;
                return _PyTRACE_RULE_RETRY;
            }
        }
    }
    _PyJitRef out_ref = _PyJIT_NO_REF;
    uint8_t const_rep = _PyJIT_REP_NONE;
    int64_t const_val = 0;
    int rc = _PyJitFold_Algebraic(ir, proto->op, proto->rep, args, proto->nargs,
                                  0, &out_ref, &const_rep, &const_val);
    if (rc == 1) {
        em->stats.folds++;
        return out_ref;
    }
    if (rc == 2) {
        em->stats.folds++;
        return _PyTraceEmit_Const(em, const_rep, const_val);
    }
    return _PyTRACE_RULE_NEXT;
}

/* fold: a pure op on constants is the constant, plus algebraic identities */
_PyJitRef
_PyTraceRule_FoldConst(_PyTraceEmitter *em, _PyJitIns *proto, _PyJitRef *args)
{
    int64_t index, value;
    if (_PyJit_Ops[proto->op].ncases == 1 &&
        fold_const(em->ir, proto->op, args, proto->nargs, &index, &value)) {
        em->stats.folds++;
        return _PyTraceEmit_Const(em, result_rep(em->ir, proto, args), value);
    }
    return fold_algebraic(em, proto, args);
}

/* Mandatory: a pure op the backend cannot lower is evaluated */
_PyJitRef
_PyTraceRule_Evaluate(_PyTraceEmitter *em, _PyJitIns *proto, _PyJitRef *args)
{
    if (_PyJit_Ops[proto->op].lowering != _PyJIT_LOWER_NONE) {
        return _PyTRACE_RULE_NEXT;
    }
    return _PyTraceRule_FoldConst(em, proto, args);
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

/* A test row's sufficient(...) sets on its operands' facts: 1 when one set
 * holds; 0 when every set has a fact that fails; else -1 */
static int
sufficient_holds(const _PyTraceEmitter *em, const _PyJitOpInfo *info,
                 const _PyJitRef *args, uint32_t at)
{
    int none = info->nsufficient > 0;
    for (int i = 0; i < info->nsufficient;) {
        int set = info->sufficient[i].set, holds = 1, fails = 0;
        for (; i < info->nsufficient && info->sufficient[i].set == set; i++) {
            for (int b = 0; b < _PyTRACE_FACT_COUNT; b++) {
                if (info->sufficient[i].facts & _PyTRACE_FACT_BIT(b)) {
                    int v = _PyJitFacts_Decide(&em->facts, b, NULL,
                                                 args[info->sufficient[i].arg], at);
                    holds &= v == 1;
                    fails |= v == 0;
                }
            }
        }
        if (holds) {
            return 1;
        }
        none &= fails;
    }
    return none ? 0 : -1;
}

/* mandatory: obj.PairIdle is false in a trace, which builds the enumerate's
 * pair (obj.EnumerateListStep) */
_PyJitRef
_PyTraceRule_NoPairRecycling(_PyTraceEmitter *em, _PyJitIns *proto, _PyJitRef *args)
{
    (void)proto;
    (void)args;
    return _PyTraceEmit_Const(em, _PyJIT_REP_BOOL, 0);
}

/* fold: a test row whose operands' facts decide it is the Bool it gives */
_PyJitRef
_PyTraceRule_FoldTest(_PyTraceEmitter *em, _PyJitIns *proto, _PyJitRef *args)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[proto->op];
    uint32_t at = em->ir->nins;
    int all = 1;
    int known[2] = {1, 1};
    for (int i = 0; i < info->ntests; i++) {
        if (info->tests[i].arg >= proto->nargs) {
            return _PyTRACE_RULE_NEXT;
        }
        int v = _PyJitFacts_Decide(&em->facts, info->tests[i].fact, info->tests[i].type,
                                     args[info->tests[i].arg], at);
        if (v == 0) {
            em->stats.folds++;
            return _PyTraceEmit_Const(em, _PyJIT_REP_BOOL, 0);
        }
        all &= v == 1;
        if (info->tests[i].arg < 2) {
            known[info->tests[i].arg] &= v == 1;
        }
    }
    if (!all && info->tests_decide && proto->nargs == 2 && args[0] != args[1] &&
        known[0] != known[1] && same_tests_of_both(info)) {
        /* val.BothInlineInt %w, %x where %w is known an inline int is the
         * test of %x alone: the operand whose facts hold takes the other's
         * place, so a box read only for the test (a home's unboxed value,
         * jit.md 4.6) is dead */
        int i = known[0] ? 0 : 1;
        args[i] = args[1 - i];
        return _PyTRACE_RULE_RETRY;
    }
    int sufficient = sufficient_holds(em, info, args, at);
    if (sufficient == 1 || (sufficient == 0 && info->sufficient_decides)) {
        /* One set holds, or the sets decide the row and every one fails */
        em->stats.folds++;
        return _PyTraceEmit_Const(em, _PyJIT_REP_BOOL, sufficient);
    }
    if (!all || !info->tests_decide) {
        return _PyTRACE_RULE_NEXT;
    }
    em->stats.folds++;
    return _PyTraceEmit_Const(em, _PyJIT_REP_BOOL, 1);
}

static int
cseable(const _PyJitIns *ins)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (_PyJitOp_IsConst(ins->op) || _PyJitOp_IsPinned(ins->op)) {
        return 1;
    }
    if (!info->pure || ins->own == _PyJIT_OWN_OWNED ||
        (info->effects & _PyJIT_EFFECT_allocates)) {
        return 0;
    }
    if (info->ncases == 1) {
        return 1;
    }
    int64_t k = _PyJitIR_Case(ins);
    return info->out_size == 0 && k >= 0 && k < info->ncases &&
           info->cases[k] != _PyJIT_REP_NONE;
}

/* A pure instruction is keyed by its operands' word roots: an own.Dup is
 * its operand's word with another count, so a pure op of a Dup computes
 * what the same op of its source does (jit.md 6.8, identity).  Part of
 * the table's one query, as the probe is. */
static inline _PyJitRef
word_root(const _PyTraceRoots *roots, _PyJitRef v)
{
    return v < roots->n ? roots->word[v] : v;
}

static uint32_t
hash_ins(const _PyTraceRoots *roots, const _PyJitIns *ins, const _PyJitRef *args)
{
    uint64_t h = (uint64_t)ins->op * 0x9E3779B97F4A7C15ULL;
    h ^= (uint64_t)ins->imm * 0xC2B2AE3D27D4EB4FULL;
    h ^= ((uint64_t)ins->field << 32) | ins->nargs;
    for (int i = 0; i < ins->nargs; i++) {
        h = (h ^ word_root(roots, args[i])) * 0x100000001B3ULL;
    }
    return (uint32_t)(h ^ (h >> 29));
}

static int
same_ins(const _PyTraceRoots *roots, _PyJitRef r, const _PyJitIns *ins,
         const _PyJitRef *args)
{
    const _PyJitIR *ir = roots->ir;
    const _PyJitIns *o = &ir->ins[r];
    if (o->op != ins->op || o->imm != ins->imm || o->field != ins->field ||
        o->nargs != ins->nargs || (ins->rep != _PyJIT_REP_NONE && o->rep != ins->rep)) {
        return 0;
    }
    const _PyJitRef *oargs = _PyJitIR_Operands(ir, o);
    for (int i = 0; i < ins->nargs; i++) {
        if (word_root(roots, oargs[i]) != word_root(roots, args[i])) {
            return 0;
        }
    }
    return 1;
}

static int
cse_grow(_PyTraceEmitter *em)
{
    uint32_t cap = em->cse_cap ? em->cse_cap * 2 : 1024;
    _PyJitRef *table = _PyJitZone_Alloc(em->ir->zone, cap * sizeof(_PyJitRef));
    if (table == NULL) {
        return -1;
    }
    memset(table, 0xFF, cap * sizeof(_PyJitRef));
    for (uint32_t i = 0; i < em->cse_cap; i++) {
        _PyJitRef r = em->cse[i];
        if (r == _PyJIT_NO_REF) {
            continue;
        }
        const _PyJitIns *ins = &em->ir->ins[r];
        uint32_t h = hash_ins(&em->roots, ins, _PyJitIR_Operands(em->ir, ins)) & (cap - 1);
        while (table[h] != _PyJIT_NO_REF) {
            h = (h + 1) & (cap - 1);
        }
        table[h] = r;
    }
    em->cse = table;
    em->cse_cap = cap;
    return 0;
}

/* The CSE table's slot for proto: its earlier instruction, or the free slot */
static _PyJitRef *
cse_slot(_PyTraceEmitter *em, const _PyJitIns *proto, const _PyJitRef *args)
{
    uint32_t h = hash_ins(&em->roots, proto, args) & (em->cse_cap - 1);
    while (em->cse[h] != _PyJIT_NO_REF && !same_ins(&em->roots, em->cse[h], proto, args)) {
        h = (h + 1) & (em->cse_cap - 1);
    }
    return &em->cse[h];
}

/* cse: a pure op is the earlier instruction that computes the same */
_PyJitRef
_PyTraceRule_Cse(_PyTraceEmitter *em, _PyJitIns *proto, _PyJitRef *args)
{
    if (!cseable(proto) || em->cse_cap == 0) {
        return _PyTRACE_RULE_NEXT;
    }
    _PyTrace_Work.queries++;
    _PyJitRef r = *cse_slot(em, proto, args);
    if (r == _PyJIT_NO_REF && proto->op == _PyJIT_OP_val_DoubleWord &&
        proto->nargs == 1) {
        /* val.FloatWord.hit(%d) already computed the exact inline float word */
        _PyJitIns fw = {
            .op = _PyJIT_OP_val_FloatWord,
            .rep = _PyJIT_REP_WORD,
            .nargs = 1,
            .imm = 0,
        };
        r = *cse_slot(em, &fw, args);
    }
    if (r == _PyJIT_NO_REF) {
        return _PyTRACE_RULE_NEXT;
    }
    /* A constant's or a frame's repeat is no saving worth a count */
    em->stats.pure_cse += _PyJit_Ops[proto->op].pure;
    return r;
}

/* Whether the trace has proven Bool t at its end: 1 with the guard
 * record's (*cond, *want), else 0 */
static int
guard_proven(const _PyTraceEmitter *em, _PyJitRef t, _PyJitRef *cond, int *want)
{
    const _PyJitIR *ir = em->ir;
    uint32_t at = ir->nins;
    *cond = t;
    *want = 1;
    if (_PyJitFacts_Truth(&em->facts, t, at) == 1) {
        return 1;
    }
    const _PyJitIns *ins = &ir->ins[t];
    if (ins->op == _PyJIT_OP_arith_Eq) {
        _PyJitV_arith_Eq eq = _PyJitV_arith_Eq_of(ir, t);
        if (is_const(ir, eq.b) && _PyJitV_trace_Const_of(ir, eq.b).value == 0 &&
            ir->ins[eq.a].rep == _PyJIT_REP_BOOL &&
            _PyJitFacts_Truth(&em->facts, eq.a, at) == 0) {
            *cond = eq.a;
            *want = 0;
            return 1;
        }
    }
    return _PyJit_Ops[ins->op].ntests && _PyJitFacts_Test(&em->facts, t, at) == 1;
}

int
_PyTraceEmit_GuardKnown(const _PyTraceEmitter *em, _PyJitRef cond)
{
    if (!(em->passes & _PyTRACE_PASS_GUARDS)) {
        return -1;
    }
    return _PyJitFacts_Truth(&em->facts, cond, em->ir->nins);
}

/* guards: a guard on a Bool the trace has proven is dropped */
_PyJitRef
_PyTraceRule_Guard(_PyTraceEmitter *em, _PyJitIns *proto, _PyJitRef *args)
{
    _PyJitRef cond;
    int want;
    if (!guard_proven(em, _PyJitV_trace_Guard_from(proto, args).cond, &cond, &want)) {
        return _PyTRACE_RULE_NEXT;
    }
    if (_PyJitIR_Elide(em->ir, cond, want) < 0) {
        return _PyJIT_NO_REF;
    }
    em->stats.guards_elided++;
    return _PyTRACE_DROPPED;
}

/* ---- Invariants of a peeled loop -------------------------------------- */

static int
heap_load_written(const _PyTraceEmitter *em, uint32_t x, uint32_t from, uint32_t to)
{
    _PyJitMemAccess ma;
    if (!_PyJitIR_MemAccess(em->ir, (_PyJitRef)x, &ma) || ma.role != _PyJIT_MEM_LOAD) {
        return 0;
    }
    return _PyTraceWrites_MemBetween(&em->writes, &ma, x, from, to, UINT32_MAX, NULL) != UINT32_MAX;
}

/* At trace.Loop, which instructions before it are invariant: one walk in
 * order, so each operand is decided before its users */
static int
loop_invariants(_PyTraceEmitter *em)
{
    const _PyJitIR *ir = em->ir;
    uint32_t loop = em->loop;
    em->inv = _PyJitZone_Alloc(ir->zone, loop + 1);
    em->stack = _PyJitZone_Alloc(ir->zone, (loop + 1) * sizeof(_PyJitRef));
    if (em->inv == NULL || em->stack == NULL) {
        return -1;
    }
    memset(em->inv, 0, loop + 1);
    for (uint32_t k = 0; k < loop; k++) {
        _PyTrace_Work.steps++;
        const _PyJitIns *ins = &ir->ins[k];
        if (k < em->peel || _PyJitOp_IsConst(ins->op) || _PyJitOp_IsPinned(ins->op)) {
            em->inv[k] = _PyTRACE_INV_YES;
            continue;
        }
        int load = _PyJitOp_IsHeapLoad(ins->op) && ins->own != _PyJIT_OWN_OWNED;
        if (!load && !_PyJit_Ops[ins->op].pure) {
            continue;
        }
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
        int inv = 1;
        for (int i = 0; inv && i < ins->nargs; i++) {
            inv = em->inv[_PyTraceRoots_Word(&em->roots, args[i])] & _PyTRACE_INV_YES;
        }
        if (inv && load) {
            /* The loop's writes are the peeled iteration's */
            inv = !heap_load_written(em, k, em->peel - 1, loop);
        }
        em->inv[k] = inv ? _PyTRACE_INV_YES : 0;
    }
    return 0;
}

/* Whether the loop may take value r from before trace.Loop: it is
 * invariant.  The loads of the peeled iteration that it reads are noted
 * for _PyTraceEmit_Hoisted, each once; 1, 0, or -1 out of memory */
static int
loop_takes(_PyTraceEmitter *em, _PyJitRef r)
{
    if (!(em->inv[r] & _PyTRACE_INV_YES)) {
        return 0;
    }
    if (r < em->peel || (em->inv[r] & _PyTRACE_INV_READ)) {
        return 1;
    }
    const _PyJitIR *ir = em->ir;
    em->inv[r] |= _PyTRACE_INV_READ;
    uint32_t n = 0;
    em->stack[n++] = r;
    while (n > 0) {
        _PyJitRef x = em->stack[--n];
        const _PyJitIns *ins = &ir->ins[x];
        _PyTrace_Work.steps++;
        if (_PyJitOp_IsHeapLoad(ins->op)) {
            if (_PyJitZone_Reserve(ir->zone, (void **)&em->hoisted, &em->hoisted_cap,
                                     em->nhoisted, 1, sizeof(_PyJitRef)) < 0) {
                return -1;
            }
            em->hoisted[em->nhoisted++] = x;
        }
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            _PyJitRef a = _PyTraceRoots_Word(&em->roots, args[i]);
            if (a < em->peel || (em->inv[a] & _PyTRACE_INV_READ)) {
                continue;
            }
            /* Each value is pushed once, so loop entries suffice */
            em->inv[a] |= _PyTRACE_INV_READ;
            em->stack[n++] = a;
        }
    }
    return 1;
}

void
_PyTraceEmit_Peel(_PyTraceEmitter *em)
{
    em->peel = em->ir->nins;
}

_PyJitRef
_PyTraceEmit_Hoisted(const _PyTraceEmitter *em)
{
    for (uint32_t i = 0; i < em->nhoisted; i++) {
        _PyJitRef x = em->hoisted[i];
        if (heap_load_written(em, x, em->loop, UINT32_MAX)) {
            return x;
        }
    }
    return _PyJIT_NO_REF;
}

/* The rule table, in application order, and each op's slice of it
 * (rules.rop) */
#include "generated_trace_rules.c.h"

int
_PyTraceEmit_NRules(int op)
{
    return _PyTrace_RuleStart[op + 1] - _PyTrace_RuleStart[op];
}

const _PyTraceRule *
_PyTraceEmit_Rule(int op, int i)
{
    return &_PyTrace_Rules[_PyTrace_RuleOrder[_PyTrace_RuleStart[op] + i]];
}

/* ---- The emitter ------------------------------------------------------- */

_PyTraceEmitter *
_PyTraceEmit_New(_PyJitIR *ir, unsigned passes)
{
    _PyTraceEmitter *em = _PyJitZone_Alloc(ir->zone, sizeof(_PyTraceEmitter));
    if (em == NULL) {
        return NULL;
    }
    em->ir = ir;
    em->passes = passes;
    em->loop = UINT32_MAX;
    em->peel = UINT32_MAX;
    _PyTraceRoots_Begin(&em->roots, ir);
    (void)_PyJitFacts_Init(&em->facts, ir);
    _PyTraceWrites_Begin(&em->writes, ir, &em->roots, 0);
    return em;
}

/* The rules on *proto: their answer, or NEXT */
static _PyJitRef
run_rules(_PyTraceEmitter *em, _PyJitIns *proto, _PyJitRef *args, int operands_only)
{
    for (int retry = 0;; retry++) {
        _PyJitRef r = _PyTRACE_RULE_NEXT;
        uint16_t end = _PyTrace_RuleStart[proto->op + 1];
        for (uint16_t i = _PyTrace_RuleStart[proto->op]; i < end && r == _PyTRACE_RULE_NEXT;
             i++) {
            const _PyTraceRule *rule = &_PyTrace_Rules[_PyTrace_RuleOrder[i]];
            if ((operands_only && !rule->operands_only) ||
                (rule->pass && !(em->passes & rule->pass))) {
                continue;
            }
            em->depth++;
            r = rule->fn(em, proto, args);
            em->depth--;
            /* A peeled loop takes only invariant values from before it */
            if (em->inv != NULL && r < em->loop) {
                int takes = loop_takes(em, r);
                if (takes < 0) {
                    return _PyJIT_NO_REF;
                }
                if (!takes) {
                    r = _PyTRACE_RULE_NEXT;
                }
                else if (r >= em->peel) {
                    em->stats.hoisted++;
                }
            }
        }
        if (r != _PyTRACE_RULE_RETRY) {
            return r;
        }
        if (retry == _PyTRACE_RULE_DEPTH) {
            return _PyTRACE_RULE_NEXT;
        }
    }
}

/* Append proto: the analyses, the CSE table and the loads' table note it */
static _PyJitRef
append(_PyTraceEmitter *em, const _PyJitIns *proto, const _PyJitRef *args)
{
    _PyJitIR *ir = em->ir;
    _PyJitRef r = _PyJitIR_Emit(ir, proto, args);
    if (r == _PyJIT_NO_REF) {
        return r;
    }
    _PyTrace_Work.edits++;
    _PyTraceMem_OldValue(em, r);
    if (_PyTraceRoots_Add(&em->roots, r) < 0 || _PyJitFacts_Add(&em->facts, r) < 0 ||
        (_PyJitIR_Writes(ir, r) && _PyTraceWrites_Add(&em->writes, r) < 0) ||
        _PyTraceMem_Note(em, r) < 0) {
        goto nomem;
    }
    if (proto->op == _PyJIT_OP_trace_Loop && em->peel != UINT32_MAX &&
        loop_invariants(em) < 0) {
        goto nomem;
    }
    if ((em->passes & _PyTRACE_PASS_CSE) && cseable(proto)) {
        if (em->cse_used * 2 >= em->cse_cap && cse_grow(em) < 0) {
            goto nomem;
        }
        /* By the proto, as rule_cse looks it up (its rep may be NONE) */
        _PyJitRef *slot = cse_slot(em, proto, args);
        if (*slot == _PyJIT_NO_REF) {
            *slot = r;
            em->cse_used++;
        }
        else if (em->inv != NULL && *slot < em->loop) {
            /* The loop did not take the peeled value: its own serves the
             * rest of the loop */
            *slot = r;
        }
    }
    return r;
nomem:
    ir->error = 1;
    return _PyJIT_NO_REF;
}

_PyJitRef
_PyTraceEmit(_PyTraceEmitter *em, const _PyJitIns *proto, const _PyJitRef *args)
{
    if (em->ir->error) {
        return _PyJIT_NO_REF;
    }
    _PyJitIns p = *proto;
    _PyJitRef a[_PyJIT_MAX_ARGS + 2];
    if (p.nargs) {
        memcpy(a, args, p.nargs * sizeof(_PyJitRef));
    }
    _PyJitRef r = run_rules(em, &p, a, 0);
    if (r != _PyTRACE_RULE_NEXT) {
        if (r == _PyJIT_NO_REF) {
            em->ir->error = 1;
        }
        return r;
    }
    return append(em, &p, a);
}

_PyJitRef
_PyTraceEmit_Try(_PyTraceEmitter *em, const _PyJitIns *proto, const _PyJitRef *args)
{
    if (em->ir->error) {
        return _PyJIT_NO_REF;
    }
    _PyJitIns p = *proto;
    _PyJitRef a[_PyJIT_MAX_ARGS + 2];
    if (p.nargs) {
        memcpy(a, args, p.nargs * sizeof(_PyJitRef));
    }
    _PyJitRef r = run_rules(em, &p, a, 1);
    if (r == _PyTRACE_RULE_NEXT) {
        return _PyJIT_NO_REF;
    }
    if (r == _PyJIT_NO_REF) {
        em->ir->error = 1;
    }
    return r;
}

_PyJitRef
_PyTraceEmit_Const(_PyTraceEmitter *em, uint8_t rep, int64_t v)
{
    if (rep == _PyJIT_REP_NONE || rep == _PyJIT_REP_ANY) {
        rep = _PyJIT_REP_I64;
    }
    /* Only a word that owns no count is a constant: NULL, or the result of
     * a pure row (an inline number or an immortal object), which its bits
     * prove (trace_facts.c) */
    _PyJitNode n = _PyJitB_trace_Const(v);
    n.ins.rep = rep;
    n.ins.own = rep == _PyJIT_REP_WORD ? _PyJIT_OWN_UNCOUNTED : _PyJIT_OWN_NONE;
    return _PyTraceEmit(em, &n.ins, n.args);
}

#endif  /* _PY_JIT_SUPPORTED */
