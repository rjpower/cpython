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
   Pure values and facts survive trace.Loop; what loads know does not.

   Tracing is compiled out where the JIT is not supported. */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

/* ---- Constant arithmetic ---------------------------------------------- */

int
_PyTraceFold_Builtin(int op, uint8_t rep, int64_t a, int64_t b, int64_t *out)
{
    uint64_t ua = (uint64_t)a, ub = (uint64_t)b;
    switch (op) {
        case _PyTRACE_OP_arith_Add: *out = (int64_t)(ua + ub); return 1;
        case _PyTRACE_OP_arith_Sub: *out = (int64_t)(ua - ub); return 1;
        case _PyTRACE_OP_arith_Mul: *out = (int64_t)(ua * ub); return 1;
        case _PyTRACE_OP_arith_And: *out = (int64_t)(ua & ub); return 1;
        case _PyTRACE_OP_arith_Or: *out = (int64_t)(ua | ub); return 1;
        case _PyTRACE_OP_arith_Shl: *out = (int64_t)(ua << (ub & 63)); return 1;
        case _PyTRACE_OP_arith_Shr:
            if (rep == _PyTRACE_REP_I64 || rep == _PyTRACE_REP_SCALED) {
                *out = Py_ARITHMETIC_RIGHT_SHIFT(int64_t, a, (int)(ub & 63));
            }
            else {
                *out = (int64_t)(ua >> (ub & 63));
            }
            return 1;
        case _PyTRACE_OP_arith_Eq: *out = a == b; return 1;
        case _PyTRACE_OP_arith_Ne: *out = a != b; return 1;
        case _PyTRACE_OP_arith_Lt: *out = a < b; return 1;
        case _PyTRACE_OP_arith_LtU: *out = ua < ub; return 1;
    }
    return 0;
}

/* A row's out-of-line copy called with its operands: integers in order in
 * the integer registers and doubles in order in the vector registers, as
 * the SysV ABI passes the row's C parameters, whatever their order */
typedef _PyTraceRet (*row_thunk)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                 double, double, double, double,
                                 double, double, double, double);

int
_PyTraceFold_CallRow(int op, const uint64_t *args, int nargs, _PyTraceRet *ret)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op];
    if (info->call == NULL) {
        return -1;
    }
    uint64_t g[6] = {0};
    double x[8] = {0};
    int ng = 0, nx = 0;
    for (int i = 0; i < nargs; i++) {
        if (info->args[i] == _PyTRACE_REP_F64) {
            if (nx == 8) {
                return -1;
            }
            memcpy(&x[nx++], &args[i], sizeof(double));
        }
        else {
            if (ng == 6) {
                return -1;
            }
            g[ng++] = args[i];
        }
    }
    *ret = ((row_thunk)info->call)(g[0], g[1], g[2], g[3], g[4], g[5],
                                   x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7]);
    return 0;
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
    uint64_t v[_PyTRACE_MAX_ARGS];
    for (int i = 0; i < nargs; i++) {
        if (!is_const(ir, args[i])) {
            return 0;
        }
        v[i] = (uint64_t)ir->ins[args[i]].imm;
    }
    *index = 0;
    uint8_t rep = nargs ? ir->ins[args[0]].rep : _PyTRACE_REP_I64;
    if (nargs == 2 && _PyTraceFold_Builtin(op, rep, (int64_t)v[0], (int64_t)v[1], value)) {
        return 1;
    }
    _PyTraceRet ret;
    if (_PyTraceFold_CallRow(op, v, nargs, &ret) < 0) {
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

/* fold: a test row whose operands' facts decide it is the Bool it gives */
static _PyTraceRef
rule_fold_test(_PyTraceEmitter *em, _PyTraceIns *proto, _PyTraceRef *args)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[proto->op];
    uint32_t at = em->ir->nins;
    int all = 1;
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
    }
    if (!all) {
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

static uint32_t
hash_ins(const _PyTraceIns *ins, const _PyTraceRef *args)
{
    uint64_t h = (uint64_t)ins->op * 0x9E3779B97F4A7C15ULL;
    h ^= (uint64_t)ins->imm * 0xC2B2AE3D27D4EB4FULL;
    h ^= ((uint64_t)ins->field << 32) | ((uint64_t)ins->rep << 24) | ins->nargs;
    for (int i = 0; i < ins->nargs; i++) {
        h = (h ^ args[i]) * 0x100000001B3ULL;
    }
    return (uint32_t)(h ^ (h >> 29));
}

static int
same_ins(const _PyTraceIR *ir, _PyTraceRef r, const _PyTraceIns *ins, const _PyTraceRef *args)
{
    const _PyTraceIns *o = &ir->ins[r];
    if (o->op != ins->op || o->imm != ins->imm || o->field != ins->field ||
        o->nargs != ins->nargs || (ins->rep != _PyTRACE_REP_NONE && o->rep != ins->rep)) {
        return 0;
    }
    return memcmp(_PyTraceIR_Args(ir, o), args, ins->nargs * sizeof(_PyTraceRef)) == 0;
}

static int
cse_grow(_PyTraceEmitter *em)
{
    uint32_t cap = em->cse_cap ? em->cse_cap * 2 : 1024;
    _PyTraceRef *table = PyMem_RawMalloc(cap * sizeof(_PyTraceRef));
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
        uint32_t h = hash_ins(ins, _PyTraceIR_Args(em->ir, ins)) & (cap - 1);
        while (table[h] != _PyTRACE_NO_REF) {
            h = (h + 1) & (cap - 1);
        }
        table[h] = r;
    }
    PyMem_RawFree(em->cse);
    em->cse = table;
    em->cse_cap = cap;
    return 0;
}

/* The CSE table's slot for proto: its earlier instruction, or the free slot */
static _PyTraceRef *
cse_slot(_PyTraceEmitter *em, const _PyTraceIns *proto, const _PyTraceRef *args)
{
    uint32_t h = hash_ins(proto, args) & (em->cse_cap - 1);
    while (em->cse[h] != _PyTRACE_NO_REF && !same_ins(em->ir, em->cse[h], proto, args)) {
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
    const _PyTraceRef *args = _PyTraceIR_Args(ir, ins);
    if (ins->op == _PyTRACE_OP_arith_Eq && ins->nargs == 2 && is_const(ir, args[1]) &&
        ir->ins[args[1]].imm == 0 && ir->ins[args[0]].rep == _PyTRACE_REP_BOOL &&
        _PyTraceFacts_Truth(&em->facts, args[0], at) == 0) {
        *cond = args[0];
        *want = 0;
        return 1;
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
    if (!guard_proven(em, args[0], &cond, &want)) {
        return _PyTRACE_RULE_NEXT;
    }
    if (_PyTraceIR_Elide(em->ir, cond, want) < 0) {
        return _PyTRACE_NO_REF;
    }
    em->stats.guards_elided++;
    return _PyTRACE_DROPPED;
}

/* In order: mandatory lowering, then the passes as jit.md 6.8 numbers them */
const _PyTraceRule _PyTrace_Rules[] = {
    {_PyTRACE_RULE_ANY_PURE, 0, 1, rule_evaluate, "evaluate"},
    {_PyTRACE_RULE_ANY_PURE, _PyTRACE_PASS_FOLD, 1, rule_fold_const, "fold_const"},
    {_PyTRACE_RULE_ANY_TEST, _PyTRACE_PASS_FOLD, 1, rule_fold_test, "fold_test"},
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
    _PyTraceEmitter *em = PyMem_RawCalloc(1, sizeof(_PyTraceEmitter));
    if (em == NULL) {
        return NULL;
    }
    em->ir = ir;
    em->passes = passes;
    em->loop = UINT32_MAX;
    _PyTraceRoots_Begin(&em->roots, ir);
    (void)_PyTraceFacts_Init(&em->facts, ir);
    _PyTraceWrites_Begin(&em->writes, ir, &em->roots, 0);
    return em;
}

void
_PyTraceEmit_Free(_PyTraceEmitter *em)
{
    if (em == NULL) {
        return;
    }
    PyMem_RawFree(em->cse);
    _PyTraceMem_Fini(em);
    _PyTraceWrites_Fini(&em->writes);
    _PyTraceFacts_Fini(&em->facts);
    _PyTraceRoots_Fini(&em->roots);
    PyMem_RawFree(em);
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
    if (_PyTraceRoots_Add(&em->roots, r) < 0 || _PyTraceFacts_Add(&em->facts, r) < 0 ||
        (_PyTraceIR_Writes(ir, r) && _PyTraceWrites_Add(&em->writes, r) < 0) ||
        _PyTraceMem_Note(em, r) < 0) {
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
     * a pure row (an inline number or an immortal object) */
    _PyTraceIns proto = {
        .op = _PyTRACE_OP_trace_Const, .rep = rep,
        .kind = rep == _PyTRACE_REP_WORD && v == 0 ? _PyTRACE_KIND_IMMORTAL : _PyTRACE_KIND_ANY,
        .own = rep == _PyTRACE_REP_WORD ? _PyTRACE_OWN_UNCOUNTED : _PyTRACE_OWN_NONE,
        .snap = _PyTRACE_NO_SNAP, .keeper = _PyTRACE_NO_REF, .imm = v};
    return _PyTraceEmit(em, &proto, NULL);
}

#endif  /* _PY_JIT_SUPPORTED */
