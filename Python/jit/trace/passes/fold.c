/*
 * Emit-time rule driver (_PyTraceEmit_*) running incrementally as builders
 * append instructions to _PyJitIR. Performs constant folding
 * (_PyTraceEmit_FoldCases), pure-op CSE, fact- and guard-based trace.Guard
 * elision, and loop-invariant load hoisting across peeled trace.Loop headers.
 *
 * Because a trace has at most one loop, every earlier instruction dominates
 * later ones; pure values and facts survive trace.Loop, while heap knowledge
 * survives only for invariant loads hoisted across a peeled header. Load CSE
 * and store-to-load forwarding live in passes/mem.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_object.h"          // _PyNone_Type
#include "jit_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

/* ---- Constant arithmetic ---- */

static int
is_const(const _PyJitIR *ir, _PyJitRef r)
{
    return r < ir->nins && ir->ins[r].op == _PyJIT_OP_core_Const;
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
        v[i] = (uint64_t)_PyJitV_core_Const_of(ir, a).value;
    }
    *index = 0;
    return _PyJitFold_EvalPureCases((uint16_t)op, v, nargs, index, value);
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

/* ---- The rules ---- */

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

typedef struct {
    const _PyJitFacts *facts;
    uint32_t at;
} TraceFactQueryCtx;

static int
trace_fact_query(const void *ctx, uint8_t fact, const void *type,
                 _PyJitRef ref, int *out_from_in)
{
    (void)out_from_in;
    const TraceFactQueryCtx *q = (const TraceFactQueryCtx *)ctx;
    return _PyJitFacts_Decide(q->facts, fact, type, ref, q->at);
}

static _PyJitRef
trace_rewrite_const(void *ctx, uint8_t rep, int64_t val)
{
    return _PyTraceEmit_Const((_PyTraceEmitter *)ctx, rep, val);
}

static _PyJitRef
trace_rewrite_emit(void *ctx, const _PyJitIns *ins, const _PyJitRef *args)
{
    return _PyTraceEmit((_PyTraceEmitter *)ctx, ins, args);
}

static int
trace_rewrite_can_apply(void *ctx, const _PyJitRewrite *rw, uint32_t need_ins)
{
    (void)rw;
    _PyTraceEmitter *em = (_PyTraceEmitter *)ctx;
    if (em->ir->error) {
        return -1;
    }
    if (need_ins > 0 && em->ir->nins + need_ins > _PyJIT_MAX_INS) {
        return 0;
    }
    return 1;
}

static inline _PyJitRef
trace_apply_pattern(_PyTraceEmitter *em, const _PyJitRewrite *rw)
{
    const JitRewriteSink sink = {
        .ctx = em,
        .constant = trace_rewrite_const,
        .emit = trace_rewrite_emit,
        .can_apply = trace_rewrite_can_apply,
    };
    _PyJitRef out = _PyJIT_NO_REF;
    int rc = _PyJitSimplify_ApplyRewriteInline(rw, &sink, &out);
    if (rc == 1) {
        em->stats.folds++;
        return out;
    }
    if (rc == 0) {
        return _PyTRACE_RULE_NEXT;
    }
    return _PyJIT_NO_REF;
}

/* fold: a pure op on constants is the constant, plus declarative pattern
 * rewrites (rules.rop) with fact queries */
_PyJitRef
_PyTraceRule_FoldConst(_PyTraceEmitter *em, _PyJitIns *proto, _PyJitRef *args)
{
    int64_t index, value;
    if (_PyJit_Ops[proto->op].ncases == 1 &&
        fold_const(em->ir, proto->op, args, proto->nargs, &index, &value)) {
        em->stats.folds++;
        return _PyTraceEmit_Const(em, result_rep(em->ir, proto, args), value);
    }
    if (!_PyJitSimplify_OpHasPattern(proto->op)) {
        return _PyTRACE_RULE_NEXT;
    }
    TraceFactQueryCtx qctx = {&em->facts, em->ir->nins};
    _PyJitFactQuery fq = {trace_fact_query, &qctx, NULL};
    _PyJitRewrite rw;
    if (!_PyJitSimplify_Pattern(em->ir, proto, args, &fq, &rw)) {
        return _PyTRACE_RULE_NEXT;
    }
    return trace_apply_pattern(em, &rw);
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

/* Normalize a potentially-NULL loaded word into a Present word where NULL (0)
 * maps to PyValue_None (valid uncounted PyValue, avoiding raw word 1) and
 * every non-null word is unchanged. */
static _PyJitRef
trace_emit_is_null_or_uncounted(_PyTraceEmitter *em, _PyJitRef w)
{
    _PyJitNode pres_n = _PyJitB_val_Present(w);
    pres_n.ins.rep = _PyJIT_REP_BOOL;
    _PyJitRef pres = _PyTraceEmit(em, &pres_n.ins, pres_n.args);
    _PyJitRef zero_b = _PyTraceEmit_Const(em, _PyJIT_REP_BOOL, 0);
    if (pres == _PyJIT_NO_REF || zero_b == _PyJIT_NO_REF) {
        return _PyJIT_NO_REF;
    }
    _PyJitNode eq_n = _PyJitB_arith_Eq(pres, zero_b);
    eq_n.ins.rep = _PyJIT_REP_BOOL;
    _PyJitRef is_null = _PyTraceEmit(em, &eq_n.ins, eq_n.args);
    _PyJitRef zero_i = _PyTraceEmit_Const(em, _PyJIT_REP_I64, 0);
    if (is_null == _PyJIT_NO_REF || zero_i == _PyJIT_NO_REF) {
        return _PyJIT_NO_REF;
    }
    _PyJitNode sub_n = _PyJitB_arith_Sub(zero_i, is_null);
    sub_n.ins.rep = _PyJIT_REP_I64;
    _PyJitRef null_mask = _PyTraceEmit(em, &sub_n.ins, sub_n.args);
    _PyJitRef none_w = _PyTraceEmit_Const(
        em, _PyJIT_REP_I64, (int64_t)_PyValue_Word(PyValue_None));
    if (null_mask == _PyJIT_NO_REF || none_w == _PyJIT_NO_REF) {
        return _PyJIT_NO_REF;
    }
    _PyJitNode and_n = _PyJitB_arith_And(null_mask, none_w);
    and_n.ins.rep = _PyJIT_REP_I64;
    _PyJitRef null_fill = _PyTraceEmit(em, &and_n.ins, and_n.args);
    if (null_fill == _PyJIT_NO_REF) {
        return _PyJIT_NO_REF;
    }
    _PyJitNode or_n = _PyJitB_arith_Or(w, null_fill);
    or_n.ins.rep = _PyJIT_REP_WORD;
    _PyJitRef nonnull = _PyTraceEmit(em, &or_n.ins, or_n.args);
    if (nonnull == _PyJIT_NO_REF) {
        return _PyJIT_NO_REF;
    }
    _PyJitNode u_n = _PyJitB_val_IsUncounted(nonnull);
    u_n.ins.rep = _PyJIT_REP_BOOL;
    return _PyTraceEmit(em, &u_n.ins, u_n.args);
}

/* mandatory: in a trace, obj.EnumerateListStep may bypass recycling
 * en->en_result (and let allocation sinking dissolve the fresh pair) only
 * when neither cached tuple slot holds a counted object AND the fresh pair
 * is dissolved by sink.c (passes/pass.c inserts an obj.PairIdle == 0 guard
 * before any surviving EnumerateListStep pair allocation).  Reading the two
 * slots via mem.Load64 lets loop_invariants hoist the check before trace.Loop
 * whenever the loop body neither writes tuple items nor calls Python. */
_PyJitRef
_PyTraceRule_NoPairRecycling(_PyTraceEmitter *em, _PyJitIns *proto, _PyJitRef *args)
{
    (void)proto;
    _PyJitRef held = args[0];
    _PyJitNode l0 = _PyJitB_mem_Load64(
        held, (int64_t)offsetof(PyTupleObject, ob_item));
    l0.ins.rep = _PyJIT_REP_WORD;
    _PyJitRef h0 = _PyTraceEmit(em, &l0.ins, l0.args);
    if (h0 == _PyJIT_NO_REF) {
        return _PyJIT_NO_REF;
    }
    _PyJitNode l1 = _PyJitB_mem_Load64(
        held, (int64_t)(offsetof(PyTupleObject, ob_item) + sizeof(PyValue)));
    l1.ins.rep = _PyJIT_REP_WORD;
    _PyJitRef h1 = _PyTraceEmit(em, &l1.ins, l1.args);
    if (h1 == _PyJIT_NO_REF) {
        return _PyJIT_NO_REF;
    }
    _PyJitRef un0 = trace_emit_is_null_or_uncounted(em, h0);
    _PyJitRef un1 = trace_emit_is_null_or_uncounted(em, h1);
    if (un0 == _PyJIT_NO_REF || un1 == _PyJIT_NO_REF) {
        return _PyJIT_NO_REF;
    }
    _PyJitNode both = _PyJitB_arith_And(un0, un1);
    both.ins.rep = _PyJIT_REP_BOOL;
    _PyJitRef both_uncounted = _PyTraceEmit(em, &both.ins, both.args);
    _PyJitRef zero = _PyTraceEmit_Const(em, _PyJIT_REP_BOOL, 0);
    if (both_uncounted == _PyJIT_NO_REF || zero == _PyJIT_NO_REF) {
        return _PyJIT_NO_REF;
    }
    _PyJitNode any = _PyJitB_arith_Eq(both_uncounted, zero);
    any.ins.rep = _PyJIT_REP_BOOL;
    return _PyTraceEmit(em, &any.ins, any.args);
}

/* fold: a test row whose operands' facts decide it is the Bool it gives */
_PyJitRef
_PyTraceRule_FoldTest(_PyTraceEmitter *em, _PyJitIns *proto, _PyJitRef *args)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[proto->op];
    TraceFactQueryCtx qctx = {&em->facts, em->ir->nins};
    int known_arg = -1;
    int res = _PyJitFold_TestByFacts(info, args, proto->nargs,
                                     trace_fact_query, &qctx, NULL, &known_arg);
    if (res == 0 || res == 1) {
        em->stats.folds++;
        return _PyTraceEmit_Const(em, _PyJIT_REP_BOOL, res);
    }
    if (known_arg >= 0) {
        /* val.BothInlineInt %w, %x where %w is known an inline int is the
         * test of %x alone: the operand whose facts hold takes the other's
         * place, so a box read only for the test (a home's unboxed value,
         * jit.md 4.6) is dead */
        args[known_arg] = args[1 - known_arg];
        return _PyTRACE_RULE_RETRY;
    }
    return _PyTRACE_RULE_NEXT;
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
        if (is_const(ir, eq.b) && _PyJitV_core_Const_of(ir, eq.b).value == 0 &&
            ir->ins[eq.a].rep == _PyJIT_REP_BOOL &&
            _PyJitFacts_Truth(&em->facts, eq.a, at) == 0) {
            *cond = eq.a;
            *want = 0;
            return 1;
        }
    }
    return _PyJit_Ops[ins->op].ntests && _PyJitFacts_Test(&em->facts, t, at) == 1;
}

static _PyJitRef
cse_find(const _PyTraceEmitter *em, const _PyJitIns *proto, const _PyJitRef *args)
{
    if (em->cse_cap == 0) {
        return _PyJIT_NO_REF;
    }
    uint32_t h = hash_ins(&em->roots, proto, args) & (em->cse_cap - 1);
    while (em->cse[h] != _PyJIT_NO_REF && !same_ins(&em->roots, em->cse[h], proto, args)) {
        h = (h + 1) & (em->cse_cap - 1);
    }
    return em->cse[h];
}

int
_PyTraceEmit_GuardKnown(const _PyTraceEmitter *em, _PyJitRef cond)
{
    if (!(em->passes & _PyTRACE_PASS_GUARDS)) {
        return -1;
    }
    int truth = _PyJitFacts_Truth(&em->facts, cond, em->ir->nins);
    if (truth >= 0) {
        return truth;
    }
    /* Declarative comparison-inversion rules (rules.rop: eq_not_lt/le/eq/ne)
     * rewrite Eq(cmp(a, b), 0) into the inverse integer comparison.  If that
     * inverse comparison already has a known truth value, cond has its
     * logical negation.  (Only integer arith.* ops — never float *Doubles.) */
    const _PyJitIR *ir = em->ir;
    if (cond < ir->nins && em->cse_cap != 0) {
        const _PyJitIns *ins = &ir->ins[cond];
        uint16_t inv_op = 0;
        int swap = 0, comm = 0;
        if (ins->nargs == 2 &&
            _PyJitFold_InvertCompareOp(ins->op, &inv_op, &swap, &comm))
        {
            const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
            _PyJitIns proto = {
                .op = inv_op,
                .rep = _PyJIT_REP_BOOL,
                .nargs = 2,
                .field = _PyJIT_FIELD_COUNT,
            };
            _PyJitRef inv_args[2] = {swap ? a[1] : a[0], swap ? a[0] : a[1]};
            _PyJitRef inv = cse_find(em, &proto, inv_args);
            if (inv == _PyJIT_NO_REF && comm) {
                _PyJitRef rev_args[2] = {inv_args[1], inv_args[0]};
                inv = cse_find(em, &proto, rev_args);
            }
            if (inv != _PyJIT_NO_REF) {
                int inv_truth = _PyJitFacts_Truth(&em->facts, inv, ir->nins);
                if (inv_truth >= 0) {
                    return !inv_truth;
                }
            }
        }
    }
    return -1;
}

/* guards: a guard on a Bool the trace has proven is dropped */
_PyJitRef
_PyTraceRule_Guard(_PyTraceEmitter *em, _PyJitIns *proto, _PyJitRef *args)
{
    _PyJitRef cond;
    int want;
    if (!guard_proven(em, _PyJitV_core_Guard_from(proto, args).cond, &cond, &want)) {
        return _PyTRACE_RULE_NEXT;
    }
    if (_PyJitIR_Elide(em->ir, cond, want) < 0) {
        return _PyJIT_NO_REF;
    }
    em->stats.guards_elided++;
    return _PyTRACE_DROPPED;
}

/* ---- Invariants of a peeled loop ---- */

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
#include "generated_jit_rules.c.h"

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

/* ---- The emitter ---- */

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
#if !defined(NDEBUG) || defined(Py_DEBUG)
            uint32_t before_nins = em->ir->nins;
#endif
            r = rule->fn(em, proto, args);
#if !defined(NDEBUG) || defined(Py_DEBUG)
            if (rule->operands_only) {
                for (uint32_t k = before_nins; k < em->ir->nins; k++) {
                    uint16_t eop = em->ir->ins[k].op;
                    const _PyJitOpInfo *einfo = &_PyJit_Ops[eop];
                    assert(!_PyJitOp_IsMem(eop));
                    assert((einfo->effects &
                            (_PyJIT_EFFECT_reads | _PyJIT_EFFECT_writes |
                             _PyJIT_EFFECT_runs_python)) == 0);
                }
            }
#endif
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
    if (r == _PyTRACE_RULE_NEXT && (em->passes & _PyTRACE_PASS_LOAD_CSE)) {
        r = _PyTraceMem_RawLoadCse(em, &p, a);
        if (r != _PyTRACE_RULE_NEXT && em->inv != NULL && r < em->loop) {
            int takes = loop_takes(em, r);
            if (takes < 0) {
                em->ir->error = 1;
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
     * prove (Python/jit/ir/facts.c) */
    _PyJitNode n = _PyJitB_core_Const(v);
    n.ins.rep = rep;
    n.ins.own = rep == _PyJIT_REP_WORD ? _PyJIT_OWN_UNCOUNTED : _PyJIT_OWN_NONE;
    return _PyTraceEmit(em, &n.ins, n.args);
}

#endif  /* _PY_JIT_SUPPORTED */
