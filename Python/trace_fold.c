/* The emitter (Include/internal/pycore_trace_pass.h): the rule driver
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
#include "pycore_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

/* ---- Constant arithmetic ---------------------------------------------- */

int
_PyTraceFold_Builtin(int op, int64_t a, int64_t b, int64_t *out)
{
    uint64_t ua = (uint64_t)a, ub = (uint64_t)b;
    switch (op) {
        case _PyTRACE_OP_arith_Add: *out = (int64_t)(ua + ub); return 1;
        case _PyTRACE_OP_arith_Sub: *out = (int64_t)(ua - ub); return 1;
        case _PyTRACE_OP_arith_Mul: *out = (int64_t)(ua * ub); return 1;
        case _PyTRACE_OP_arith_And: *out = (int64_t)(ua & ub); return 1;
        case _PyTRACE_OP_arith_Or: *out = (int64_t)(ua | ub); return 1;
        case _PyTRACE_OP_arith_Xor: *out = (int64_t)(ua ^ ub); return 1;
        /* The checker admits only a constant count in 0..63 (rop_layouts.SHIFTS),
         * and Shr only on a signed type */
        case _PyTRACE_OP_arith_Shl:
            if (ub > 63) {
                return 0;
            }
            *out = (int64_t)(ua << ub);
            return 1;
        case _PyTRACE_OP_arith_Shr:
            if (ub > 63) {
                return 0;
            }
            *out = Py_ARITHMETIC_RIGHT_SHIFT(int64_t, a, (int)ub);
            return 1;
        case _PyTRACE_OP_arith_Eq: *out = a == b; return 1;
        case _PyTRACE_OP_arith_Ne: *out = a != b; return 1;
        case _PyTRACE_OP_arith_Lt: *out = a < b; return 1;
        case _PyTRACE_OP_arith_Le: *out = a <= b; return 1;
        case _PyTRACE_OP_arith_LtU: *out = ua < ub; return 1;
    }
    return 0;
}

/* A row called through its evaluation adapter, which converts each operand
 * word to the C function's parameter (rop_trace_ops.adapter_lines), and the
 * case it took, from the parts the call left */
int
_PyTraceFold_CallRow(int op, const uint64_t *args, _PyTraceRet *ret)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op];
    if (info->eval == NULL) {
        return -1;
    }
    uint64_t parts[_PyTRACE_NPARTS] = {0};
    info->eval(args, parts);
    return _PyTrace_CallOutcome(op, parts, ret);
}

static int
is_const(const _PyTraceIR *ir, _PyTraceRef r)
{
    return r < ir->nins && ir->ins[r].op == _PyTRACE_OP_trace_Const;
}

/* A pure op on constants: 1 with *index (the case) and *value, or 0 */
static int
fold_const(const _PyTraceIR *ir, int op, const _PyTraceRef *args, int nargs,
           int64_t *index, int64_t *value)
{
    if (!_PyTrace_Ops[op].pure) {
        return 0;
    }
    uint64_t v[_PyTRACE_MAX_ARGS] = {0};
    for (int i = 0; i < nargs; i++) {
        if (!is_const(ir, args[i])) {
            return 0;
        }
        v[i] = (uint64_t)_PyTraceV_trace_Const_of(ir, args[i]).value;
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
_PyTraceEmit_FoldCases(const _PyTraceEmitter *em, int op, const _PyTraceRef *args,
                       int nargs, int64_t *index, int64_t *value)
{
    if (!(em->passes & _PyTRACE_PASS_FOLD) &&
        _PyTrace_Ops[op].lowering != _PyTRACE_LOWER_NONE) {
        return 0;
    }
    return fold_const(em->ir, op, args, nargs, index, value);
}

/* ---- The rules --------------------------------------------------------- */

/* The rep of a pure op's result: its row's, or its first operand's */
static uint8_t
result_rep(const _PyTraceIR *ir, const _PyTraceIns *proto, const _PyTraceRef *args)
{
    uint8_t rep = _PyTrace_Ops[proto->op].cases[0];
    if (rep == _PyTRACE_REP_ANY) {
        rep = proto->nargs ? ir->ins[args[0]].rep : _PyTRACE_REP_I64;
    }
    return rep;
}

/* fold: a pure op on constants is the constant */
static _PyTraceRef
rule_fold_const(_PyTraceEmitter *em, _PyTraceIns *proto, _PyTraceRef *args)
{
    int64_t index, value;
    if (_PyTrace_Ops[proto->op].ncases != 1 ||
        !fold_const(em->ir, proto->op, args, proto->nargs, &index, &value)) {
        return _PyTRACE_RULE_NEXT;
    }
    em->stats.folds++;
    return _PyTraceEmit_Const(em, result_rep(em->ir, proto, args), value);
}

/* Mandatory: a pure op the backend cannot lower is evaluated */
static _PyTraceRef
rule_evaluate(_PyTraceEmitter *em, _PyTraceIns *proto, _PyTraceRef *args)
{
    if (_PyTrace_Ops[proto->op].lowering != _PyTRACE_LOWER_NONE) {
        return _PyTRACE_RULE_NEXT;
    }
    return rule_fold_const(em, proto, args);
}

/* Whether a test row of two operands declares the same facts of each */
static int
same_tests_of_both(const _PyTraceOpInfo *info)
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
sufficient_holds(const _PyTraceEmitter *em, const _PyTraceOpInfo *info,
                 const _PyTraceRef *args, uint32_t at)
{
    int none = info->nsufficient > 0;
    for (int i = 0; i < info->nsufficient;) {
        int set = info->sufficient[i].set, holds = 1, fails = 0;
        for (; i < info->nsufficient && info->sufficient[i].set == set; i++) {
            for (int b = 0; b < _PyTRACE_FACT_COUNT; b++) {
                if (info->sufficient[i].facts & _PyTRACE_FACT_BIT(b)) {
                    int v = _PyTraceFacts_Decide(&em->facts, b, NULL,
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

/* fold: a test row whose operands' facts decide it is the Bool it gives */
static _PyTraceRef
rule_fold_test(_PyTraceEmitter *em, _PyTraceIns *proto, _PyTraceRef *args)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[proto->op];
    uint32_t at = em->ir->nins;
    int all = 1;
    int known[2] = {1, 1};
    for (int i = 0; i < info->ntests; i++) {
        if (info->tests[i].arg >= proto->nargs) {
            return _PyTRACE_RULE_NEXT;
        }
        int v = _PyTraceFacts_Decide(&em->facts, info->tests[i].fact, info->tests[i].type,
                                     args[info->tests[i].arg], at);
        if (v == 0) {
            em->stats.folds++;
            return _PyTraceEmit_Const(em, _PyTRACE_REP_BOOL, 0);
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
        return _PyTraceEmit_Const(em, _PyTRACE_REP_BOOL, sufficient);
    }
    if (!all || !info->tests_decide) {
        return _PyTRACE_RULE_NEXT;
    }
    em->stats.folds++;
    return _PyTraceEmit_Const(em, _PyTRACE_REP_BOOL, 1);
}

static int
cseable(const _PyTraceIns *ins)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    return info->ncases == 1 &&
           (info->pure || ins->op == _PyTRACE_OP_trace_Const ||
            ins->op == _PyTRACE_OP_trace_Thread || ins->op == _PyTRACE_OP_trace_Frame);
}

/* A pure instruction is keyed by its operands' word roots: an own.Dup is
 * its operand's word with another count, so a pure op of a Dup computes
 * what the same op of its source does (jit.md 6.8, identity).  Part of
 * the table's one query, as the probe is. */
static inline _PyTraceRef
word_root(const _PyTraceRoots *roots, _PyTraceRef v)
{
    return v < roots->n ? roots->word[v] : v;
}

static uint32_t
hash_ins(const _PyTraceRoots *roots, const _PyTraceIns *ins, const _PyTraceRef *args)
{
    uint64_t h = (uint64_t)ins->op * 0x9E3779B97F4A7C15ULL;
    h ^= (uint64_t)ins->imm * 0xC2B2AE3D27D4EB4FULL;
    h ^= ((uint64_t)ins->field << 32) | ((uint64_t)ins->rep << 24) | ins->nargs;
    for (int i = 0; i < ins->nargs; i++) {
        h = (h ^ word_root(roots, args[i])) * 0x100000001B3ULL;
    }
    return (uint32_t)(h ^ (h >> 29));
}

static int
same_ins(const _PyTraceRoots *roots, _PyTraceRef r, const _PyTraceIns *ins,
         const _PyTraceRef *args)
{
    const _PyTraceIR *ir = roots->ir;
    const _PyTraceIns *o = &ir->ins[r];
    if (o->op != ins->op || o->imm != ins->imm || o->field != ins->field ||
        o->nargs != ins->nargs || (ins->rep != _PyTRACE_REP_NONE && o->rep != ins->rep)) {
        return 0;
    }
    const _PyTraceRef *oargs = _PyTraceIR_Operands(ir, o);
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
    _PyTraceRef *table = _PyTraceZone_Alloc(em->ir->zone, cap * sizeof(_PyTraceRef));
    if (table == NULL) {
        return -1;
    }
    memset(table, 0xFF, cap * sizeof(_PyTraceRef));
    for (uint32_t i = 0; i < em->cse_cap; i++) {
        _PyTraceRef r = em->cse[i];
        if (r == _PyTRACE_NO_REF) {
            continue;
        }
        const _PyTraceIns *ins = &em->ir->ins[r];
        uint32_t h = hash_ins(&em->roots, ins, _PyTraceIR_Operands(em->ir, ins)) & (cap - 1);
        while (table[h] != _PyTRACE_NO_REF) {
            h = (h + 1) & (cap - 1);
        }
        table[h] = r;
    }
    em->cse = table;
    em->cse_cap = cap;
    return 0;
}

/* The CSE table's slot for proto: its earlier instruction, or the free slot */
static _PyTraceRef *
cse_slot(_PyTraceEmitter *em, const _PyTraceIns *proto, const _PyTraceRef *args)
{
    uint32_t h = hash_ins(&em->roots, proto, args) & (em->cse_cap - 1);
    while (em->cse[h] != _PyTRACE_NO_REF && !same_ins(&em->roots, em->cse[h], proto, args)) {
        h = (h + 1) & (em->cse_cap - 1);
    }
    return &em->cse[h];
}

/* cse: a pure op is the earlier instruction that computes the same */
static _PyTraceRef
rule_cse(_PyTraceEmitter *em, _PyTraceIns *proto, _PyTraceRef *args)
{
    if (!cseable(proto) || em->cse_cap == 0) {
        return _PyTRACE_RULE_NEXT;
    }
    _PyTrace_Work.queries++;
    _PyTraceRef r = *cse_slot(em, proto, args);
    if (r == _PyTRACE_NO_REF) {
        return _PyTRACE_RULE_NEXT;
    }
    /* A constant's or a frame's repeat is no saving worth a count */
    em->stats.pure_cse += _PyTrace_Ops[proto->op].pure;
    return r;
}

/* Whether the trace has proven Bool t at its end: 1 with the guard
 * record's (*cond, *want), else 0 */
static int
guard_proven(const _PyTraceEmitter *em, _PyTraceRef t, _PyTraceRef *cond, int *want)
{
    const _PyTraceIR *ir = em->ir;
    uint32_t at = ir->nins;
    *cond = t;
    *want = 1;
    if (_PyTraceFacts_Truth(&em->facts, t, at) == 1) {
        return 1;
    }
    const _PyTraceIns *ins = &ir->ins[t];
    if (ins->op == _PyTRACE_OP_arith_Eq) {
        _PyTraceV_arith_Eq eq = _PyTraceV_arith_Eq_of(ir, t);
        if (is_const(ir, eq.b) && _PyTraceV_trace_Const_of(ir, eq.b).value == 0 &&
            ir->ins[eq.a].rep == _PyTRACE_REP_BOOL &&
            _PyTraceFacts_Truth(&em->facts, eq.a, at) == 0) {
            *cond = eq.a;
            *want = 0;
            return 1;
        }
    }
    return _PyTrace_Ops[ins->op].ntests && _PyTraceFacts_Test(&em->facts, t, at) == 1;
}

int
_PyTraceEmit_GuardKnown(const _PyTraceEmitter *em, _PyTraceRef cond)
{
    if (!(em->passes & _PyTRACE_PASS_GUARDS)) {
        return -1;
    }
    return _PyTraceFacts_Truth(&em->facts, cond, em->ir->nins);
}

/* guards: a guard on a Bool the trace has proven is dropped */
static _PyTraceRef
rule_guard(_PyTraceEmitter *em, _PyTraceIns *proto, _PyTraceRef *args)
{
    _PyTraceRef cond;
    int want;
    if (!guard_proven(em, _PyTraceV_trace_Guard_from(proto, args).cond, &cond, &want)) {
        return _PyTRACE_RULE_NEXT;
    }
    if (_PyTraceIR_Elide(em->ir, cond, want) < 0) {
        return _PyTRACE_NO_REF;
    }
    em->stats.guards_elided++;
    return _PyTRACE_DROPPED;
}

/* inverse: a row of one operand that undoes its operand's producer, as the
 * row declares (`inverse(...)`, jit.md 6.10): val.IntScaled of
 * val.FromIntScaled is the scaled int, val.AsDouble of val.FloatWord's hit
 * the double.  A home holds a box's value unboxed and a read boxes it again
 * (trace_compile.c, jit.md 4.6), so the unbox of a read folds here too. */
static _PyTraceRef
rule_inverse(_PyTraceEmitter *em, _PyTraceIns *proto, _PyTraceRef *args)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[proto->op];
    const _PyTraceIns *made = &em->ir->ins[args[0]];
    for (int i = 0; i < info->ninverses; i++) {
        if (made->op != info->inverses[i].of ||
            (info->inverses[i].ncase != 0xFF && made->imm != info->inverses[i].ncase)) {
            continue;
        }
        _PyTraceRef v = _PyTraceIR_Operands(em->ir, made)[0];
        em->stats.folds++;
        uint16_t via = info->inverses[i].via;
        if (via == _PyTRACE_OP_COUNT) {
            return v;
        }
        _PyTraceIns p = {.op = via, .rep = _PyTrace_Ops[via].cases[0],
                         .own = _PyTRACE_OWN_NONE, .nargs = 1, .snap = _PyTRACE_NO_SNAP,
                         .keeper = _PyTRACE_NO_REF};
        return _PyTraceEmit(em, &p, &v);
    }
    return _PyTRACE_RULE_NEXT;
}

/* ---- Invariants of a peeled loop -------------------------------------- */

/* At trace.Loop, which instructions before it are invariant: one walk in
 * order, so each operand is decided before its users */
static int
loop_invariants(_PyTraceEmitter *em)
{
    const _PyTraceIR *ir = em->ir;
    uint32_t loop = em->loop;
    em->inv = _PyTraceZone_Alloc(ir->zone, loop + 1);
    em->stack = _PyTraceZone_Alloc(ir->zone, (loop + 1) * sizeof(_PyTraceRef));
    if (em->inv == NULL || em->stack == NULL) {
        return -1;
    }
    memset(em->inv, 0, loop + 1);
    for (uint32_t k = 0; k < loop; k++) {
        _PyTrace_Work.steps++;
        const _PyTraceIns *ins = &ir->ins[k];
        if (k < em->peel || ins->op == _PyTRACE_OP_trace_Const ||
            ins->op == _PyTRACE_OP_trace_Thread || ins->op == _PyTRACE_OP_trace_Frame) {
            em->inv[k] = _PyTRACE_INV_YES;
            continue;
        }
        int load = ins->op == _PyTRACE_OP_obj_LoadField && ins->own != _PyTRACE_OWN_OWNED;
        if (!load && !_PyTrace_Ops[ins->op].pure) {
            continue;
        }
        const _PyTraceRef *args = _PyTraceIR_Operands(ir, ins);
        int inv = 1;
        for (int i = 0; inv && i < ins->nargs; i++) {
            inv = em->inv[_PyTraceRoots_Word(&em->roots, args[i])] & _PyTRACE_INV_YES;
        }
        if (inv && load) {
            /* The loop's writes are the peeled iteration's */
            _PyTraceAccess a = _PyTraceIR_Access(ir, k);
            inv = _PyTraceWrites_Between(&em->writes, &a, em->peel - 1, loop, UINT32_MAX,
                                         NULL) == UINT32_MAX;
        }
        em->inv[k] = inv ? _PyTRACE_INV_YES : 0;
    }
    return 0;
}

/* Whether the loop may take value r from before trace.Loop: it is
 * invariant.  The loads of the peeled iteration that it reads are noted
 * for _PyTraceEmit_Hoisted, each once; 1, 0, or -1 out of memory */
static int
loop_takes(_PyTraceEmitter *em, _PyTraceRef r)
{
    if (!(em->inv[r] & _PyTRACE_INV_YES)) {
        return 0;
    }
    if (r < em->peel || (em->inv[r] & _PyTRACE_INV_READ)) {
        return 1;
    }
    const _PyTraceIR *ir = em->ir;
    em->inv[r] |= _PyTRACE_INV_READ;
    uint32_t n = 0;
    em->stack[n++] = r;
    while (n > 0) {
        _PyTraceRef x = em->stack[--n];
        const _PyTraceIns *ins = &ir->ins[x];
        _PyTrace_Work.steps++;
        if (ins->op == _PyTRACE_OP_obj_LoadField) {
            if (_PyTraceZone_Reserve(ir->zone, (void **)&em->hoisted, &em->hoisted_cap,
                                     em->nhoisted, 1, sizeof(_PyTraceRef)) < 0) {
                return -1;
            }
            em->hoisted[em->nhoisted++] = x;
        }
        const _PyTraceRef *args = _PyTraceIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            _PyTraceRef a = _PyTraceRoots_Word(&em->roots, args[i]);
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

_PyTraceRef
_PyTraceEmit_Hoisted(const _PyTraceEmitter *em)
{
    for (uint32_t i = 0; i < em->nhoisted; i++) {
        _PyTraceRef x = em->hoisted[i];
        _PyTraceAccess a = _PyTraceIR_Access(em->ir, x);
        if (_PyTraceWrites_Between(&em->writes, &a, em->loop, UINT32_MAX, UINT32_MAX,
                                   NULL) != UINT32_MAX) {
            return x;
        }
    }
    return _PyTRACE_NO_REF;
}

/* In order: mandatory lowering, then the passes as jit.md 6.8 numbers them */
const _PyTraceRule _PyTrace_Rules[] = {
    {_PyTRACE_RULE_ANY_PURE, 0, 1, rule_evaluate, "evaluate"},
    {_PyTRACE_RULE_ANY_PURE, _PyTRACE_PASS_FOLD, 1, rule_fold_const, "fold_const"},
    {_PyTRACE_RULE_ANY_TEST, _PyTRACE_PASS_FOLD, 1, rule_fold_test, "fold_test"},
    {_PyTRACE_RULE_ANY_INVERSE, _PyTRACE_PASS_FOLD, 1, rule_inverse, "inverse"},
    {_PyTRACE_RULE_ANY, _PyTRACE_PASS_CSE, 1, rule_cse, "cse"},
    {_PyTRACE_OP_trace_Guard, _PyTRACE_PASS_GUARDS, 0, rule_guard, "guard"},
    {_PyTRACE_OP_obj_LoadField, _PyTRACE_PASS_FORWARD, 1, _PyTraceRule_InitField,
     "init_field"},
    {_PyTRACE_OP_obj_LoadField, _PyTRACE_PASS_FORWARD, 0, _PyTraceRule_Forward, "forward"},
    {_PyTRACE_OP_obj_LoadField, _PyTRACE_PASS_LOAD_CSE, 0, _PyTraceRule_LoadCse,
     "load_cse"},
};

const int _PyTrace_NRules = (int)Py_ARRAY_LENGTH(_PyTrace_Rules);

/* ---- The emitter ------------------------------------------------------- */

_PyTraceEmitter *
_PyTraceEmit_New(_PyTraceIR *ir, unsigned passes)
{
    _PyTraceEmitter *em = _PyTraceZone_Alloc(ir->zone, sizeof(_PyTraceEmitter));
    if (em == NULL) {
        return NULL;
    }
    em->ir = ir;
    em->passes = passes;
    em->loop = UINT32_MAX;
    em->peel = UINT32_MAX;
    _PyTraceRoots_Begin(&em->roots, ir);
    (void)_PyTraceFacts_Init(&em->facts, ir);
    _PyTraceWrites_Begin(&em->writes, ir, &em->roots, 0);
    return em;
}

static int
rule_applies(const _PyTraceRule *rule, unsigned passes, const _PyTraceIns *proto)
{
    if (rule->pass && !(passes & rule->pass)) {
        return 0;
    }
    switch (rule->op) {
        case _PyTRACE_RULE_ANY:
            return 1;
        case _PyTRACE_RULE_ANY_PURE:
            return _PyTrace_Ops[proto->op].pure;
        case _PyTRACE_RULE_ANY_TEST:
            return _PyTrace_Ops[proto->op].ntests != 0;
        case _PyTRACE_RULE_ANY_INVERSE:
            return _PyTrace_Ops[proto->op].ninverses != 0;
    }
    return rule->op == proto->op;
}

/* The rules on *proto: their answer, or NEXT */
static _PyTraceRef
run_rules(_PyTraceEmitter *em, _PyTraceIns *proto, _PyTraceRef *args, int operands_only)
{
    for (int retry = 0;; retry++) {
        _PyTraceRef r = _PyTRACE_RULE_NEXT;
        for (int i = 0; i < _PyTrace_NRules && r == _PyTRACE_RULE_NEXT; i++) {
            const _PyTraceRule *rule = &_PyTrace_Rules[i];
            if ((operands_only && !rule->operands_only) ||
                !rule_applies(rule, em->passes, proto)) {
                continue;
            }
            em->depth++;
            r = rule->fn(em, proto, args);
            em->depth--;
            /* A peeled loop takes only invariant values from before it */
            if (em->inv != NULL && r < em->loop) {
                int takes = loop_takes(em, r);
                if (takes < 0) {
                    return _PyTRACE_NO_REF;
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
static _PyTraceRef
append(_PyTraceEmitter *em, const _PyTraceIns *proto, const _PyTraceRef *args)
{
    _PyTraceIR *ir = em->ir;
    _PyTraceRef r = _PyTraceIR_Emit(ir, proto, args);
    if (r == _PyTRACE_NO_REF) {
        return r;
    }
    _PyTrace_Work.edits++;
    _PyTraceMem_OldValue(em, r);
    if (_PyTraceRoots_Add(&em->roots, r) < 0 || _PyTraceFacts_Add(&em->facts, r) < 0 ||
        (_PyTraceIR_Writes(ir, r) && _PyTraceWrites_Add(&em->writes, r) < 0) ||
        _PyTraceMem_Note(em, r) < 0) {
        goto nomem;
    }
    if (proto->op == _PyTRACE_OP_trace_Loop && em->peel != UINT32_MAX &&
        loop_invariants(em) < 0) {
        goto nomem;
    }
    if ((em->passes & _PyTRACE_PASS_CSE) && cseable(proto)) {
        if (em->cse_used * 2 >= em->cse_cap && cse_grow(em) < 0) {
            goto nomem;
        }
        /* By the proto, as rule_cse looks it up (its rep may be NONE) */
        _PyTraceRef *slot = cse_slot(em, proto, args);
        if (*slot == _PyTRACE_NO_REF) {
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
    return _PyTRACE_NO_REF;
}

_PyTraceRef
_PyTraceEmit(_PyTraceEmitter *em, const _PyTraceIns *proto, const _PyTraceRef *args)
{
    if (em->ir->error) {
        return _PyTRACE_NO_REF;
    }
    _PyTraceIns p = *proto;
    _PyTraceRef a[_PyTRACE_MAX_ARGS + 2];
    if (p.nargs) {
        memcpy(a, args, p.nargs * sizeof(_PyTraceRef));
    }
    _PyTraceRef r = run_rules(em, &p, a, 0);
    if (r != _PyTRACE_RULE_NEXT) {
        if (r == _PyTRACE_NO_REF) {
            em->ir->error = 1;
        }
        return r;
    }
    return append(em, &p, a);
}

_PyTraceRef
_PyTraceEmit_Try(_PyTraceEmitter *em, const _PyTraceIns *proto, const _PyTraceRef *args)
{
    if (em->ir->error) {
        return _PyTRACE_NO_REF;
    }
    _PyTraceIns p = *proto;
    _PyTraceRef a[_PyTRACE_MAX_ARGS + 2];
    if (p.nargs) {
        memcpy(a, args, p.nargs * sizeof(_PyTraceRef));
    }
    _PyTraceRef r = run_rules(em, &p, a, 1);
    if (r == _PyTRACE_RULE_NEXT) {
        return _PyTRACE_NO_REF;
    }
    if (r == _PyTRACE_NO_REF) {
        em->ir->error = 1;
    }
    return r;
}

_PyTraceRef
_PyTraceEmit_Const(_PyTraceEmitter *em, uint8_t rep, int64_t v)
{
    if (rep == _PyTRACE_REP_NONE || rep == _PyTRACE_REP_ANY) {
        rep = _PyTRACE_REP_I64;
    }
    /* Only a word that owns no count is a constant: NULL, or the result of
     * a pure row (an inline number or an immortal object), which its bits
     * prove (trace_facts.c) */
    _PyTraceNode n = _PyTraceB_trace_Const(v);
    n.ins.rep = rep;
    n.ins.own = rep == _PyTRACE_REP_WORD ? _PyTRACE_OWN_UNCOUNTED : _PyTRACE_OWN_NONE;
    return _PyTraceEmit(em, &n.ins, n.args);
}

#endif  /* _PY_JIT_SUPPORTED */
