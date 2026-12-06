/* Calls, continuations and row expansion for the log compiler's template
 * walker (Python/trace_expand.c, Python/trace_build.h; pyjit/design/jit.md §6.3).
 *
 * What a call needs before it is the frame model's (_PyTraceState_BeforeCall(),
 * by its re-entry class); after a row of class DRAINS or PYTHON,
 * _PyTraceExpand_AfterCall() tests the finalizer queue and, for PYTHON,
 * guards each frame, and the edges such a row does not follow leave through
 * continuations, which run the rest of the word's template concretely
 * (_PyTrace_EvalContinuation()). */

#include "Python.h"
#include "pycore_call.h"            // _Py_METH_CALL_FLAGS
#include "pycore_finalizer_queue.h" // _PY_FINALIZERS_PENDING_BIT
#include "pycore_trace.h"           // _Py_TRACE_RECORDING

#if _Py_TRACE_RECORDING

#include "trace_build.h"

/* The most blocks of a template that a continuation walks */
#define MAX_CONT_BLOCKS 512

/* Whether the evaluation mode runs row op: a builtin it computes, or a row
   with an evaluation adapter that _PyTraceFold_CallRow() calls */
static int
runnable_row(const _PyTraceTplOp *op)
{
    int64_t out;
    switch (op->op) {
        case _PyJIT_OP_obj_LoadField:
        case _PyJIT_OP_obj_StoreField:
        case _PyJIT_OP_obj_InitField:
        case _PyJIT_OP_obj_AddressAt:
        case _PyJIT_OP_own_Dup:
        case _PyJIT_OP_own_Close:
            return 1;
    }
    if (op->nargs == 2 && _PyTraceFold_Builtin(op->op, 0, 0, &out)) {
        return 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
    if (info->eval == NULL || info->structs || info->out_size) {
        /* A struct or an out slot: the evaluation mode has no slots */
        return 0;
    }
    /* The evaluation mode has never run a row of more than six integer or
       eight double operands (the super lookups, push_python_ex); they stay
       refused until the mode is shown to run them */
    int ng = 0, nx = 0;
    for (int i = 0; i < op->nargs && i < info->nargs; i++) {
        if (info->args[i] == _PyJIT_REP_F64) {
            nx++;
        }
        else {
            ng++;
        }
    }
    return ng <= 6 && nx <= 8;
}

/* What a continuation reads: the template values used on its paths and
   not defined on them.  known: the values that the word's operands fix
   (word_consts()), which settle a branch on one. */
typedef struct {
    compiler *c;
    uint8_t used[_PyTRACE_TPL_MAX_VALUES];
    uint8_t defined[_PyTRACE_TPL_MAX_VALUES];
    uint8_t seen[MAX_CONT_BLOCKS];
    uint8_t known[_PyTRACE_TPL_MAX_VALUES];
    int64_t kval[_PyTRACE_TPL_MAX_VALUES];
    /* The exit binds an edge's second payload word itself (RETURNED
       with the call's out slot) */
    uint8_t second;
} cont_walk;

/* The value of template argument a if the word fixes it, in *out */
static int
static_arg(const cont_walk *w, const _PyTraceTplArg *a, int64_t *out)
{
    switch (a->kind) {
        case _PyTRACE_TPLARG_CONST:
            *out = w->c->consts[a->index];
            return 1;
        case _PyTRACE_TPLARG_IMM:
            *out = (int64_t)w->c->w.opd[a->index];
            return 1;
        case _PyTRACE_TPLARG_VALUE:
            *out = w->kval[a->index];
            return w->known[a->index];
    }
    return 0;
}

/* The template values that the word's operands fix: builtin arithmetic on
   constants and immediates, and a block parameter that every edge into
   its block passes the same such value.  A fixed point over the whole
   template, reachable or not, so a value it fixes is fixed on every path. */
static void
word_consts(cont_walk *w)
{
    const _PyTraceTpl *t = w->c->w.tpl;
    for (int changed = 1, round = 0; changed && round < t->nvalues + 1; round++) {
        changed = 0;
        for (int bi = 0; bi < t->nblocks; bi++) {
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                int64_t x, y, out;
                if (op->code != _PyTRACE_TPL_OP || op->nargs != 2 ||
                    op->dst == _PyTRACE_TPL_NO_VALUE || w->known[op->dst] ||
                    !static_arg(w, TPL_ARG(t, op, 0), &x) ||
                    !static_arg(w, TPL_ARG(t, op, 1), &y) ||
                    !_PyTraceFold_Builtin(op->op, x, y, &out)) {
                    continue;
                }
                w->known[op->dst] = 1;
                w->kval[op->dst] = out;
                changed = 1;
            }
        }
        for (int bi = 0; bi < t->nblocks; bi++) {
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            for (int p = 0; p < b->nparams; p++) {
                int v = TPL_PARAM(t, b, p);
                if (w->known[v]) {
                    continue;
                }
                int n = 0, same = 1;
                int64_t first = 0;
                for (int from = 0; from < t->nblocks && same; from++) {
                    const _PyTraceTplBlock *fb = TPL_BLOCK(t, from);
                    const _PyTraceTplOp *term = TPL_OP(t, fb->ops + fb->nops - 1);
                    int nedges = term->code == _PyTRACE_TPL_BRANCH ? 2
                               : term->code == _PyTRACE_TPL_CASES ? term->flags
                               : term->code == _PyTRACE_TPL_GOTO ? 1 : 0;
                    for (int j = 0; j < nedges && same; j++) {
                        const _PyTraceTplEdge *e = TPL_EDGE(t, term->aux + j);
                        int64_t x = 0;
                        if (e->block != bi) {
                            continue;
                        }
                        if (p >= e->nargs || !static_arg(w, TPL_EDGE_ARG(t, e, p), &x) ||
                            (n && x != first)) {
                            same = 0;
                        }
                        first = n++ ? first : x;
                    }
                }
                if (same && n) {
                    w->known[v] = 1;
                    w->kval[v] = first;
                    changed = 1;
                }
            }
        }
    }
}

static void
cont_use(cont_walk *w, const _PyTraceTplArg *a)
{
    if (a->kind == _PyTRACE_TPLARG_VALUE) {
        w->used[a->index] = 1;
    }
}

static int cont_block(cont_walk *w, int block, int first);

static int
cont_edge(cont_walk *w, int edge)
{
    const _PyTraceTpl *t = w->c->w.tpl;
    const _PyTraceTplEdge *e = TPL_EDGE(t, edge);
    if (e->block == _PyTRACE_TPL_NO_BLOCK) {
        if (e->implicit) {
            return 0;       // allocation failure in the generic arm: not taken here
        }
        return refuse(w->c, "a continuation reaches the generic arm");
    }
    for (int i = 0; i < e->nargs; i++) {
        cont_use(w, TPL_EDGE_ARG(t, e, i));
    }
    const _PyTraceTplBlock *b = TPL_BLOCK(t, e->block);
    for (int i = 0; i < b->nparams; i++) {
        /* A second payload word is no edge's: the exit reads it from the
         * out slot, or the continuation captures it (expand_cases) */
        if (w->second || !(i == 1 && b->nparams - e->nargs == 2)) {
            w->defined[TPL_PARAM(t, b, i)] = 1;
        }
    }
    if (w->seen[e->block]) {
        return 0;
    }
    w->seen[e->block] = 1;
    return cont_block(w, e->block, 0);
}

static int
cont_block(cont_walk *w, int block, int first)
{
    const _PyTraceTpl *t = w->c->w.tpl;
    const _PyTraceTplBlock *b = TPL_BLOCK(t, block);
    for (int i = first; i < b->nops; i++) {
        const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
        switch (op->code) {
            case _PyTRACE_TPL_UNSUPPORTED:
                return refuse(w->c, "a continuation reaches: %s", _PyTrace_TplStrings[op->aux]);
            case _PyTRACE_TPL_MISS:
                return refuse(w->c, "a continuation reaches the generic arm");
            case _PyTRACE_TPL_CHECK:
                return refuse(w->c, "a continuation reaches a check (a restart after "
                              "the word's effects)");
            case _PyTRACE_TPL_EXIT:
                if (op->aux == 2) {
                    return refuse(w->c, "a continuation reaches %s", _PyTrace_TplStrings[op->flags]);
                }
                break;
            case _PyTRACE_TPL_OP:
            case _PyTRACE_TPL_CASES:
                if (!runnable_row(op)) {
                    return refuse(w->c, "a continuation reaches %s, which the evaluation "
                                  "mode cannot run", _PyJit_Ops[op->op].name);
                }
                break;
        }
        for (int j = 0; j < op->nargs; j++) {
            cont_use(w, TPL_ARG(t, op, j));
        }
        if (op->dst != _PyTRACE_TPL_NO_VALUE) {
            w->defined[op->dst] = 1;
        }
        int status = 0;
        switch (op->code) {
            case _PyTRACE_TPL_BRANCH: {
                int64_t cond;
                if (static_arg(w, TPL_ARG(t, op, 0), &cond)) {
                    return cont_edge(w, op->aux + (cond ? 0 : 1));
                }
                status = cont_edge(w, op->aux) < 0 || cont_edge(w, op->aux + 1) < 0 ? -1 : 0;
                return status;
            }
            case _PyTRACE_TPL_CASES:
                for (int j = 0; j < op->flags && status == 0; j++) {
                    status = cont_edge(w, op->aux + j);
                }
                return status;
            case _PyTRACE_TPL_GOTO:
                return cont_edge(w, op->aux);
            case _PyTRACE_TPL_EXIT:
                return 0;
        }
    }
    return refuse(w->c, "block %d has no terminator", block);
}

/* Whether an edge not followed binds two payload words: its exit has only
 * the first, unless a continuation after a call reads the second from the
 * call's out slot */
int
_PyTraceExpand_SecondUnfollowed(compiler *c, int first, int n, int chosen)
{
    for (int i = 0; i < n; i++) {
        const _PyTraceTplEdge *e = TPL_EDGE(c->w.tpl, first + i);
        if (i != chosen && e->block != _PyTRACE_TPL_NO_BLOCK &&
            TPL_BLOCK(c->w.tpl, e->block)->nparams - e->nargs == 2) {
            return 1;
        }
    }
    return 0;
}

/* A continuation snapshot of the word at template op (block, op): AT runs
   op on, CASE takes edge ncase of CASES op with payload, RETURNED takes the
   edge of the case the call at op returned (every edge but ncase, the one
   the trace follows), whose second payload word is at the call's out slot */
uint16_t
_PyTraceExpand_ContSnapshot(compiler *c, int start, int block, int op, int ncase,
                            _PyJitRef payload)
{
    const _PyTraceTpl *t = c->w.tpl;
    if (t - _PyTrace_Templates >= ROP_NUM_ARMS) {
        /* A continuation names its template by the arm's handler */
        (void)refuse(c, "a continuation in a binding's template");
        return _PyJIT_NO_SNAP;
    }
    if (t->nblocks > MAX_CONT_BLOCKS) {
        (void)refuse(c, "a continuation in a template of %u blocks", (unsigned)t->nblocks);
        return _PyJIT_NO_SNAP;
    }
    cont_walk w;
    memset(&w, 0, sizeof(w));
    w.c = c;
    if (start == _PyTRACE_CONT_RETURNED && c->w.out_slot != _PyJIT_NO_REF) {
        const _PyTraceTplOp *o = TPL_OP(t, TPL_BLOCK(t, block)->ops + op);
        w.second = _PyTraceExpand_SecondUnfollowed(c, o->aux, o->flags, ncase);
    }
    word_consts(&w);
    int status = 0;
    if (start == _PyTRACE_CONT_AT) {
        status = cont_block(&w, block, op);
    }
    else {
        const _PyTraceTplOp *o = TPL_OP(t, TPL_BLOCK(t, block)->ops + op);
        for (int j = 0; j < o->flags && status == 0; j++) {
            if ((start == _PyTRACE_CONT_CASE) == (j == ncase)) {
                status = cont_edge(&w, o->aux + j);
            }
        }
    }
    if (status < 0) {
        return _PyJIT_NO_SNAP;
    }
    _PyTraceContValue values[_PyTRACE_TPL_MAX_VALUES];
    uint32_t nvalues = 0;
    for (int v = 0; v < t->nvalues; v++) {
        if (!w.used[v] || w.defined[v]) {
            continue;
        }
        _PyJitRef r = c->w.val[v];
        if (r == _PyJIT_NO_REF || r >= _PyJIT_MAX_INS) {
            (void)refuse(c, "a continuation reads value %d, which the trace does not have", v);
            return _PyJIT_NO_SNAP;
        }
        values[nvalues++] = (_PyTraceContValue){(uint16_t)v, r};
    }
    uint16_t snap = _PyTraceState_SnapshotOf(c, _PyTRACE_SNAP_AT, c->w.entry->word, 0);
    if (failed(c)) {
        return _PyJIT_NO_SNAP;
    }
    _PyTraceCont cont = {
        .handler = (uint16_t)(ROP_FIRST_HANDLER + (t - _PyTrace_Templates)),
        .block = (uint16_t)block, .op = (uint16_t)op, .start = (uint8_t)start,
        .ncase = (uint8_t)(ncase < 0 ? 0 : ncase), .payload = payload,
        /* The out slot's address: the exit reads a second payload word
         * from it, and it is a struct payload itself */
        .out = start == _PyTRACE_CONT_RETURNED ? c->w.out_slot : _PyJIT_NO_REF,
    };
    if (_PyJitIR_Continue(c->ir, snap, &cont, values, nvalues) < 0) {
        (void)failed(c);
        return _PyJIT_NO_SNAP;
    }
    return snap;
}

/* Emit the _PyFinalizerQueue_Pending() == 0 guard against snapshot snap. */
int
_PyTraceExpand_GuardFinalizersEmpty(compiler *c, uint16_t snap)
{
    /* _PyFinalizerQueue_Pending(): a push sets the bit, a drain clears it */
    _PyJitRef breaker = emit_node(
        c, _PyJitB_obj_LoadField(c->thread, _PyJIT_NO_REF,
                                   _PyJIT_FIELD_Thread_eval_breaker, -1),
        _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c)) {
        return -1;
    }
    uint8_t rep = c->ir->ins[breaker].rep;
    _PyJitRef bit = konst(c, rep, _PY_FINALIZERS_PENDING_BIT);
    _PyJitRef pending = emit_node(c, _PyJitB_arith_And(breaker, bit), _PyJIT_REP_NONE,
                                    0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef empty = emit_node(c, _PyJitB_arith_Eq(pending, konst(c, rep, 0)),
                                  _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    emit_guard(c, empty, snap);
    return failed(c) ? -1 : 0;
}

/* What op's class needs after a call of class DRAINS or PYTHON, whose
   continuation is (start, block, op, ncase, payload): the finalizer queue's
   test, whose exit drains (the interpreter drains where the row returns),
   then for PYTHON the guard per frame that it is not disturbed */
int
_PyTraceExpand_AfterCall(compiler *c, int row, int start, int block, int op, int ncase,
                         _PyJitRef payload)
{
    uint16_t snap = _PyTraceExpand_ContSnapshot(c, start, block, op, ncase, payload);
    if (failed(c)) {
        return -1;
    }
    if (_PyTraceExpand_GuardFinalizersEmpty(c, snap) < 0) {
        return -1;
    }
    if (reentry(row) != _PyJIT_REENTRY_PYTHON) {
        return 0;
    }
    c->w.python = 1;
    return _PyTraceState_AfterPython(c, snap);
}

/* The facts row op requires of its operands (_PyJitOpInfo.requires): a
 * tag class that the trace has not proven is guarded before the word, as
 * the arm's own checks would have established it (a home group's cursor,
 * which the open's guarantee makes a tagged index, has no logged tag); a
 * fact the trace knows to be false refuses */
int
_PyTraceExpand_Require(compiler *c, int op, const _PyJitRef *args, int n)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    for (int i = 0; i < info->nrequires; i++) {
        if (info->requires[i].arg >= n) {
            continue;
        }
        _PyJitRef v = args[info->requires[i].arg];
        int fact = info->requires[i].fact;
        int known = _PyJitFacts_Decide(_PyTraceEmit_Facts(c->em), fact,
                                         info->requires[i].type, v, c->ir->nins);
        if (known == 1) {
            continue;
        }
        if (known == 0) {
            return refuse(c, "%s's operand fails a fact it requires", info->name);
        }
        int kind = fact == _PyTRACE_FACT_INLINE_INT ? _PyTRACE_KIND_INT
                   : fact == _PyTRACE_FACT_INLINE_FLOAT ? _PyTRACE_KIND_FLOAT
                   : fact == _PyTRACE_FACT_TAGGED_INDEX ? _PyTRACE_KIND_INDEX
                   : fact == _PyTRACE_FACT_OBJECT ? _PyTRACE_KIND_OBJECT : _PyTRACE_KIND_ANY;
        if (kind == _PyTRACE_KIND_ANY || c->w.effect) {
            continue;
        }
        if (_PyTraceExpand_KindGuard(c, v, kind, c->w.entry->word) < 0) {
            return -1;
        }
    }
    return 0;
}

/* @release_callable at a bound method's push (call_release_callable): the
 * method, a temporary, leaves its home and is closed with no drain (the
 * child counts its function and receiver, so the close runs no
 * finalizer).  The leaf closes the home's owner in the slot, where the
 * flush before it puts the homes. */
static int
release_callable(compiler *c)
{
    _PyIRWord w = c->act.words[c->w.entry->word];
    if (w & IR_F_LOCAL_B) {
        return 0;
    }
    int slot = (int)IR_B(w);
    _PyJitRef frame = c->act.frame;
    if (_PyTraceState_ReadSlot(c, slot, 0) == _PyJIT_NO_REF ||
        _PyTraceState_BeforeCall(c, _PyJIT_OP_own_ReleaseCallable, &frame, 1) < 0) {
        return -1;
    }
    _PyJitRef base = emit_node(c, _PyJitB_obj_LoadField(c->act.frame, _PyJIT_NO_REF,
                                                            _PyJIT_FIELD_Frame_slots, -1),
                                 _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
                                 _PyJIT_NO_SNAP);
    _PyJitRef home = emit_node(
        c, _PyJitB_obj_AddressAt(base, konst(c, _PyJIT_REP_I64,
                                               (int64_t)(slot * sizeof(PyValue)))),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef site = konst(c, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&c->act.words[c->w.entry->word]);
    emit_node(c, _PyJitB_own_ReleaseCallable(c->act.frame, home, site), _PyJIT_REP_NONE,
              _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyTraceState_SetHome(c, slot, konst(c, _PyJIT_REP_WORD, 0));
    c->w.effect = 1;
    return failed(c) ? -1 : 0;
}

/* Row instruction r, which template op op emitted, depends on the check
 * that establishes each of its witnessed requirements (jit.md 3.2): the
 * template names the Bool and its truth, and the IR records the dependence
 * that pass 7 proves (_PyTraceDep) */
int
_PyTraceExpand_Witness(compiler *c, const _PyTraceTplOp *op, _PyJitRef r)
{
    int need = _PyJit_Ops[op->op].nwitness;
    if (need == 0 || r == _PyJIT_NO_REF || (uint32_t)r + 1 != c->ir->nins ||
        c->ir->ins[r].op != op->op) {
        /* No instruction of the row: nothing depends */
        return 0;
    }
    uint16_t index = (uint16_t)(op - TPL_OP(c->w.tpl, 0));
    int have = 0;
    for (int i = 0; i < c->w.tpl->nwitnesses; i++) {
        const _PyTraceTplWitness *w = TPL_WITNESS(c->w.tpl, i);
        if (w->op != index) {
            continue;
        }
        _PyJitRef by = _PyTraceExpand_ArgRef(c, &w->by, _PyJIT_REP_BOOL);
        if (failed(c) || by == _PyJIT_NO_REF) {
            return refuse(c, "%s's witness has no value", _PyJit_Ops[op->op].name);
        }
        if (_PyJitIR_Depend(c->ir, r, by, w->want) < 0) {
            return -1;
        }
        have++;
    }
    if (have != need) {
        return refuse(c, "%s has %d witnesses of %d", _PyJit_Ops[op->op].name, have, need);
    }
    return 0;
}

/* ---- Inline SSA lowering of native-call and recursion guards ----------
 *
 * Replace out-of-line C predicate helpers (call.IsDescriptor*, call.IsBuiltin*,
 * call.IsBuiltinClass, call.CalleeIs*, frame.RecursionClear) before a cf.Check
 * with pure SSA IR guards.  This eliminates both the C helper call and the
 * preceding trace.Flush #1, and folds constant descriptor/builtin checks away
 * completely when fn comes from a compile-time constant (e.g. GetMethod.NoDict). */

static int
next_is_check_of(compiler *c, int dst)
{
    const _PyTraceTpl *t = c->w.tpl;
    const _PyTraceTplBlock *b = TPL_BLOCK(t, c->w.cur_block);
    if (c->w.cur_op + 1 >= b->nops) {
        return 0;
    }
    const _PyTraceTplOp *next = TPL_OP(t, b->ops + c->w.cur_op + 1);
    if (next->code != _PyTRACE_TPL_CHECK) {
        return 0;
    }
    const _PyTraceTplArg *a = TPL_ARG(t, next, 0);
    return a->kind == _PyTRACE_TPLARG_VALUE && a->index == dst;
}

static int
underlying_const_word(compiler *c, _PyJitRef r, uint64_t *bits_out)
{
    while (r < c->ir->nins && c->ir->ins[r].op == _PyJIT_OP_own_Dup) {
        r = _PyJitV_own_Dup_of(c->ir, r).value;
    }
    if (is_const(c, r) && c->ir->ins[r].rep == _PyJIT_REP_WORD) {
        *bits_out = (uint64_t)const_value(c, r);
        return 1;
    }
    return 0;
}

static int
emit_guard_object(compiler *c, _PyJitRef v, _PyJitRef *obj_out)
{
    _PyJitRef present = emit_node(c, _PyJitB_val_Present(v), _PyJIT_REP_NONE,
                                  0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, present, 1, 0) < 0) {
        return -1;
    }
    _PyJitRef is_obj = emit_node(c, _PyJitB_val_IsObject(v), _PyJIT_REP_NONE,
                                 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, is_obj, 1, 0) < 0) {
        return -1;
    }
    *obj_out = emit_node(c, _PyJitB_val_AsObject(v), _PyJIT_REP_NONE,
                         0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    return failed(c) ? -1 : 0;
}

/* Resolve the first argument index (0 or 1) and effective arg count for a
 * Call.* word at head, emitting a self-presence guard only when needed.
 * Returns 1 if resolved, 0 to fall back to the C predicate helper, or -1 on
 * compilation failure. */
static int
resolve_call_first(compiler *c, const _PyIRWord *head, int expected_n,
                   int require_nonzero, int *first_out, int *n_out)
{
    int total = (int)IR_C(head[0]);
    if (!_PyIR_CallHasSelf(head[0])) {
        if ((expected_n >= 0 && total != expected_n) ||
            (require_nonzero && total == 0))
        {
            return 0;
        }
        *first_out = 0;
        *n_out = total;
        return 1;
    }
    int self_slot = _PyIR_CallOperand(head, 0);
    _PyJitRef self_ref = _PyTraceState_ReadSlot(c, self_slot, 0);
    if (failed(c)) {
        return -1;
    }
    int first = -1;
    int need_guard_present = -1;
    uint64_t self_bits = 0;
    if (underlying_const_word(c, self_ref, &self_bits)) {
        first = (self_bits == 0) ? 1 : 0;
    }
    else if (_PyJitFacts_Decide(_PyTraceEmit_Facts(c->em),
                                _PyTRACE_FACT_PRESENT, NULL, self_ref,
                                c->ir->nins) == 1)
    {
        first = 0;
    }
    else if (expected_n >= 0) {
        if (total == expected_n) {
            first = 0;
            need_guard_present = 1;
        }
        else if (total - 1 == expected_n) {
            first = 1;
            need_guard_present = 0;
        }
        else {
            return 0;
        }
    }
    else if (require_nonzero && total == 1) {
        first = 0;
        need_guard_present = 1;
    }
    else {
        return 0;
    }
    int n = total - first;
    if ((expected_n >= 0 && n != expected_n) ||
        (require_nonzero && n == 0))
    {
        return 0;
    }
    if (need_guard_present >= 0) {
        _PyJitRef pres = emit_node(c, _PyJitB_val_Present(self_ref),
                                   _PyJIT_REP_NONE, 0, _PyJIT_NO_REF,
                                   _PyJIT_NO_SNAP);
        if (failed(c) ||
            _PyTraceExpand_GuardWith(c, pres, need_guard_present, 0) < 0)
        {
            return -1;
        }
    }
    *first_out = first;
    *n_out = n;
    return 1;
}

/* Guard that masked ml_flags satisfies the FASTCALL/VALUE predicate for a
 * builtin (receiver_slot = 0) or descriptor (receiver_slot = 1) with n args. */
static int
emit_guard_fast_flags(compiler *c, _PyJitRef flags, int n, int receiver_slot)
{
    int arg_n = n - receiver_slot;
    _PyJitRef is_fc = emit_node(
        c, _PyJitB_arith_Eq(flags, konst(c, _PyJIT_REP_I64, METH_FASTCALL)),
        _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef val_flags = flags;
    if (arg_n == 0) {
        val_flags = emit_node(
            c, _PyJitB_arith_And(flags, konst(c, _PyJIT_REP_I64, ~METH_NOARGS)),
            _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    }
    else if (arg_n == 1) {
        val_flags = emit_node(
            c, _PyJitB_arith_And(flags, konst(c, _PyJIT_REP_I64, ~METH_O)),
            _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    }
    _PyJitRef is_val = emit_node(
        c, _PyJitB_arith_Eq(val_flags, konst(c, _PyJIT_REP_I64, METH_VALUE)),
        _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef ok = emit_node(c, _PyJitB_arith_Or(is_fc, is_val),
                             _PyJIT_REP_BOOL, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, ok, 1, 0) < 0) {
        return -1;
    }
    return 0;
}

static int
emit_guard_fast_kw_flags(compiler *c, _PyJitRef flags)
{
    _PyJitRef is_fc = emit_node(
        c, _PyJitB_arith_Eq(flags, konst(c, _PyJIT_REP_I64,
                                         METH_FASTCALL | METH_KEYWORDS)),
        _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef is_val = emit_node(
        c, _PyJitB_arith_Eq(flags, konst(c, _PyJIT_REP_I64,
                                         METH_VALUE | METH_KEYWORDS)),
        _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef ok = emit_node(c, _PyJitB_arith_Or(is_fc, is_val),
                             _PyJIT_REP_BOOL, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, ok, 1, 0) < 0) {
        return -1;
    }
    return 0;
}

static int
descriptor_flags_match(int op_id, int flags, int n)
{
    switch (op_id) {
        case _PyJIT_OP_call_IsDescriptorO:
            return flags == METH_O && n == 2;
        case _PyJIT_OP_call_IsDescriptorNoargs:
            return flags == METH_NOARGS && n == 1;
        case _PyJIT_OP_call_IsDescriptorFast:
            return (flags == METH_FASTCALL ||
                    (flags & ~(METH_NOARGS | METH_O)) == METH_VALUE) &&
                   n > 0 &&
                   !((flags & (METH_O | METH_NOARGS)) &&
                     n != ((flags & METH_O) ? 2 : 1));
        case _PyJIT_OP_call_IsDescriptorFastKeywords:
            return (flags == (METH_FASTCALL | METH_KEYWORDS) ||
                    flags == (METH_VALUE | METH_KEYWORDS)) && n > 0;
        default:
            return 0;
    }
}

static int
builtin_flags_match(int op_id, int flags, int n)
{
    switch (op_id) {
        case _PyJIT_OP_call_IsBuiltinO:
            return flags == METH_O && n == 1;
        case _PyJIT_OP_call_IsBuiltinFast:
            return (flags == METH_FASTCALL ||
                    (flags & ~(METH_NOARGS | METH_O)) == METH_VALUE) &&
                   !((flags & (METH_O | METH_NOARGS)) &&
                     n != ((flags & METH_O) ? 1 : 0));
        case _PyJIT_OP_call_IsBuiltinFastKeywords:
            return flags == (METH_FASTCALL | METH_KEYWORDS) ||
                   flags == (METH_VALUE | METH_KEYWORDS);
        default:
            return 0;
    }
}

static int
expand_descriptor_guard(compiler *c, int op_id, _PyJitRef fn_ref)
{
    const _PyIRWord *head = &c->act.words[c->w.entry->word];
    int expected_n = op_id == _PyJIT_OP_call_IsDescriptorO ? 2
                   : op_id == _PyJIT_OP_call_IsDescriptorNoargs ? 1 : -1;
    int first = 0, n = 0;
    int resolved = resolve_call_first(c, head, expected_n, 1, &first, &n);
    if (resolved <= 0) {
        return resolved;
    }
    int recv_slot = _PyIR_CallOperand(head, first);
    _PyJitRef recv_ref = _PyTraceState_ReadSlot(c, recv_slot, 0);
    if (failed(c)) {
        return -1;
    }
    uint64_t fn_bits = 0;
    if (underlying_const_word(c, fn_ref, &fn_bits)) {
        PyValue fv = {fn_bits};
        if (!PyValue_IsObject(fv)) {
            return 0;
        }
        PyObject *fo = PyValue_AsKnownObjectBorrow(fv);
        if (!Py_IS_TYPE(fo, &PyMethodDescr_Type)) {
            return 0;
        }
        PyMethodDescrObject *md = (PyMethodDescrObject *)fo;
        int flags = md->d_method->ml_flags & _Py_METH_CALL_FLAGS;
        if (!descriptor_flags_match(op_id, flags, n)) {
            return 0;
        }
        PyTypeObject *d_type = md->d_common.d_type;
        if (d_type == &PyLong_Type) {
            return kind_of(c, recv_ref) == _PyTRACE_KIND_INT ? 1 : 0;
        }
        if (d_type == &PyFloat_Type) {
            return kind_of(c, recv_ref) == _PyTRACE_KIND_FLOAT ? 1 : 0;
        }
        _PyJitRef recv_obj;
        if (emit_guard_object(c, recv_ref, &recv_obj) < 0) {
            return -1;
        }
        _PyJitRef recv_tp = emit_node(
            c, _PyJitB_obj_LoadField(recv_obj, _PyJIT_NO_REF,
                                     _PyJIT_FIELD_Object_type, -1),
            _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        _PyJitRef same = emit_node(
            c, _PyJitB_arith_Eq(recv_tp, konst(c, _PyJIT_REP_PTR,
                                               (int64_t)(uintptr_t)d_type)),
            _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, same, 1, 0) < 0) {
            return -1;
        }
        return 1;
    }
    /* Dynamic PyMethodDescrObject: fall back if receiver is a known inline
     * int/float (which cannot be guarded with val.IsObject). */
    uint8_t rkind = kind_of(c, recv_ref);
    if (rkind == _PyTRACE_KIND_INT || rkind == _PyTRACE_KIND_FLOAT) {
        return 0;
    }
    _PyJitRef fn_obj;
    if (emit_guard_object(c, fn_ref, &fn_obj) < 0) {
        return -1;
    }
    _PyJitRef fn_tp = emit_node(
        c, _PyJitB_obj_LoadField(fn_obj, _PyJIT_NO_REF,
                                 _PyJIT_FIELD_Object_type, -1),
        _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef is_md = emit_node(
        c, _PyJitB_arith_Eq(fn_tp, konst(c, _PyJIT_REP_PTR,
                                         (int64_t)(uintptr_t)&PyMethodDescr_Type)),
        _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, is_md, 1, 0) < 0) {
        return -1;
    }
    _PyJitRef ml = emit_node(
        c, _PyJitB_mem_Load64(fn_obj,
                              (int64_t)offsetof(PyMethodDescrObject, d_method)),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef raw_flags = emit_node(
        c, _PyJitB_mem_Load32(ml, (int64_t)offsetof(PyMethodDef, ml_flags)),
        _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef flags = emit_node(
        c, _PyJitB_arith_And(raw_flags,
                             konst(c, _PyJIT_REP_I64, _Py_METH_CALL_FLAGS)),
        _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c)) {
        return -1;
    }
    if (op_id == _PyJIT_OP_call_IsDescriptorO ||
        op_id == _PyJIT_OP_call_IsDescriptorNoargs)
    {
        int want = op_id == _PyJIT_OP_call_IsDescriptorO ? METH_O : METH_NOARGS;
        _PyJitRef ok = emit_node(
            c, _PyJitB_arith_Eq(flags, konst(c, _PyJIT_REP_I64, want)),
            _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, ok, 1, 0) < 0) {
            return -1;
        }
    }
    else if (op_id == _PyJIT_OP_call_IsDescriptorFast) {
        if (emit_guard_fast_flags(c, flags, n, 1) < 0) {
            return -1;
        }
    }
    else {
        if (emit_guard_fast_kw_flags(c, flags) < 0) {
            return -1;
        }
    }
    _PyJitRef d_type = emit_node(
        c, _PyJitB_mem_Load64(
               fn_obj, (int64_t)offsetof(PyMethodDescrObject, d_common.d_type)),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef recv_obj;
    if (emit_guard_object(c, recv_ref, &recv_obj) < 0) {
        return -1;
    }
    _PyJitRef recv_tp = emit_node(
        c, _PyJitB_obj_LoadField(recv_obj, _PyJIT_NO_REF,
                                 _PyJIT_FIELD_Object_type, -1),
        _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef same = emit_node(c, _PyJitB_arith_Eq(recv_tp, d_type),
                               _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, same, 1, 0) < 0) {
        return -1;
    }
    return 1;
}

static int
expand_builtin_guard(compiler *c, int op_id, _PyJitRef fn_ref)
{
    int n = 0;
    if (op_id != _PyJIT_OP_call_IsBuiltinFastKeywords) {
        const _PyIRWord *head = &c->act.words[c->w.entry->word];
        int expected_n = op_id == _PyJIT_OP_call_IsBuiltinO ? 1 : -1;
        int first = 0;
        int resolved = resolve_call_first(c, head, expected_n, 0, &first, &n);
        if (resolved <= 0) {
            return resolved;
        }
    }
    uint64_t fn_bits = 0;
    if (underlying_const_word(c, fn_ref, &fn_bits)) {
        PyValue fv = {fn_bits};
        if (!PyValue_IsObject(fv)) {
            return 0;
        }
        PyObject *fo = PyValue_AsKnownObjectBorrow(fv);
        if (!PyCFunction_CheckExact(fo)) {
            return 0;
        }
        int flags = PyCFunction_GET_FLAGS(fo) & _Py_METH_CALL_FLAGS;
        return builtin_flags_match(op_id, flags, n) ? 1 : 0;
    }
    _PyJitRef fn_obj;
    if (emit_guard_object(c, fn_ref, &fn_obj) < 0) {
        return -1;
    }
    _PyJitRef fn_tp = emit_node(
        c, _PyJitB_obj_LoadField(fn_obj, _PyJIT_NO_REF,
                                 _PyJIT_FIELD_Object_type, -1),
        _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef is_cf = emit_node(
        c, _PyJitB_arith_Eq(fn_tp, konst(c, _PyJIT_REP_PTR,
                                         (int64_t)(uintptr_t)&PyCFunction_Type)),
        _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, is_cf, 1, 0) < 0) {
        return -1;
    }
    _PyJitRef ml = emit_node(
        c, _PyJitB_obj_LoadField(fn_obj, _PyJIT_NO_REF,
                                 _PyJIT_FIELD_CFunction_ml, -1),
        _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef raw_flags = emit_node(
        c, _PyJitB_mem_Load32(ml, (int64_t)offsetof(PyMethodDef, ml_flags)),
        _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef flags = emit_node(
        c, _PyJitB_arith_And(raw_flags,
                             konst(c, _PyJIT_REP_I64, _Py_METH_CALL_FLAGS)),
        _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c)) {
        return -1;
    }
    if (op_id == _PyJIT_OP_call_IsBuiltinO) {
        _PyJitRef ok = emit_node(
            c, _PyJitB_arith_Eq(flags, konst(c, _PyJIT_REP_I64, METH_O)),
            _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, ok, 1, 0) < 0) {
            return -1;
        }
    }
    else if (op_id == _PyJIT_OP_call_IsBuiltinFast) {
        if (emit_guard_fast_flags(c, flags, n, 0) < 0) {
            return -1;
        }
    }
    else {
        if (emit_guard_fast_kw_flags(c, flags) < 0) {
            return -1;
        }
    }
    return 1;
}

static int
expand_callee_exact_guard(compiler *c, _PyJitRef fn_ref, PyObject *expected)
{
    uint64_t fn_bits = 0;
    if (underlying_const_word(c, fn_ref, &fn_bits)) {
        return (fn_bits & ~(uint64_t)1) == (uintptr_t)expected ? 1 : 0;
    }
    _PyJitRef fn_obj;
    if (emit_guard_object(c, fn_ref, &fn_obj) < 0) {
        return -1;
    }
    _PyJitRef same = emit_node(
        c, _PyJitB_arith_Eq(fn_obj, konst(c, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)expected)),
        _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, same, 1, 0) < 0) {
        return -1;
    }
    return 1;
}

static int
expand_builtin_class_guard(compiler *c, _PyJitRef fn_ref)
{
    uint64_t fn_bits = 0;
    if (underlying_const_word(c, fn_ref, &fn_bits)) {
        PyValue fv = {fn_bits};
        if (!PyValue_IsObject(fv)) {
            return 0;
        }
        PyObject *fo = PyValue_AsKnownObjectBorrow(fv);
        return (PyType_Check(fo) &&
                ((PyTypeObject *)fo)->tp_vectorcall != NULL) ? 1 : 0;
    }
    _PyJitRef fn_obj;
    if (emit_guard_object(c, fn_ref, &fn_obj) < 0) {
        return -1;
    }
    _PyJitRef tp = emit_node(
        c, _PyJitB_obj_LoadField(fn_obj, _PyJIT_NO_REF,
                                 _PyJIT_FIELD_Object_type, -1),
        _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef tflags = emit_node(
        c, _PyJitB_obj_LoadField(tp, _PyJIT_NO_REF,
                                 _PyJIT_FIELD_Type_flags, -1),
        _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c)) {
        return -1;
    }
    uint8_t frep = c->ir->ins[tflags].rep;
    _PyJitRef is_tp_bit = emit_node(
        c, _PyJitB_arith_And(tflags, konst(c, frep, Py_TPFLAGS_TYPE_SUBCLASS)),
        _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef is_tp = emit_node(
        c, _PyJitB_arith_Ne(is_tp_bit, konst(c, frep, 0)),
        _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, is_tp, 1, 0) < 0) {
        return -1;
    }
    _PyJitRef vc = emit_node(
        c, _PyJitB_mem_Load64(fn_obj,
                              (int64_t)offsetof(PyTypeObject, tp_vectorcall)),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef has_vc = emit_node(
        c, _PyJitB_arith_Ne(vc, konst(c, _PyJIT_REP_PTR, 0)),
        _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, has_vc, 1, 0) < 0) {
        return -1;
    }
    return 1;
}

/* Try to expand a pre-effect native-call or recursion guard into inline SSA IR.
 * Returns 1 if handled (with c->w.val[op->dst] set to constant true), 0 to
 * fall back to the default template op expansion, or -1 on error. */
static int
try_expand_call_guard(compiler *c, const _PyTraceTplOp *op,
                      const _PyJitRef *args, int n)
{
    if (c->w.effect || op->dst == _PyTRACE_TPL_NO_VALUE ||
        !next_is_check_of(c, op->dst))
    {
        return 0;
    }
    int handled = 0;
    switch (op->op) {
        case _PyJIT_OP_frame_RecursionClear: {
            if (c->cstack_guard_ins > 0 && c->cstack_guard_ins <= c->ir->nins &&
                c->ir->ins[c->cstack_guard_ins - 1].op == _PyJIT_OP_trace_CStackOk)
            {
                handled = 1;
                break;
            }
            _PyJitRef ok = emit_node(c, _PyJitB_trace_CStackOk(),
                                     _PyJIT_REP_BOOL, 0, _PyJIT_NO_REF,
                                     _PyJIT_NO_SNAP);
            if (failed(c) || _PyTraceExpand_GuardWith(c, ok, 1, 0) < 0) {
                return -1;
            }
            if (ok < c->ir->nins && c->ir->ins[ok].op == _PyJIT_OP_trace_CStackOk) {
                c->cstack_guard_ins = (uint32_t)ok + 1;
            }
            handled = 1;
            break;
        }
        case _PyJIT_OP_call_IsDescriptorO:
        case _PyJIT_OP_call_IsDescriptorNoargs:
        case _PyJIT_OP_call_IsDescriptorFast:
        case _PyJIT_OP_call_IsDescriptorFastKeywords:
            if (n >= 2) {
                handled = expand_descriptor_guard(c, op->op, args[1]);
            }
            break;
        case _PyJIT_OP_call_IsBuiltinO:
        case _PyJIT_OP_call_IsBuiltinFast:
            if (n >= 2) {
                handled = expand_builtin_guard(c, op->op, args[1]);
            }
            break;
        case _PyJIT_OP_call_IsBuiltinFastKeywords:
            if (n >= 1) {
                handled = expand_builtin_guard(c, op->op, args[0]);
            }
            break;
        case _PyJIT_OP_call_IsBuiltinClass:
            if (n >= 1) {
                handled = expand_builtin_class_guard(c, args[0]);
            }
            break;
        case _PyJIT_OP_call_CalleeIsStr:
            if (n >= 1) {
                handled = expand_callee_exact_guard(
                    c, args[0], (PyObject *)&PyUnicode_Type);
            }
            break;
        case _PyJIT_OP_call_CalleeIsType:
            if (n >= 1) {
                handled = expand_callee_exact_guard(
                    c, args[0], (PyObject *)&PyType_Type);
            }
            break;
        case _PyJIT_OP_call_CalleeIsTuple:
            if (n >= 1) {
                handled = expand_callee_exact_guard(
                    c, args[0], (PyObject *)&PyTuple_Type);
            }
            break;
        default:
            return 0;
    }
    if (handled < 0) {
        return -1;
    }
    if (handled > 0) {
        c->w.val[op->dst] = konst(c, _PyJIT_REP_BOOL, 1);
        return failed(c) ? -1 : 1;
    }
    return 0;
}

int
_PyTraceExpand_Op(compiler *c, const _PyTraceTplOp *op)
{
    if (op->op == _PyJIT_OP_own_ReleaseCallable && c->w.inlining) {
        return release_callable(c);
    }
    _PyJitRef args[_PyJIT_MAX_ARGS + 1];
    int64_t imm;
    int n = _PyTraceExpand_OpArgs(c, op, args, &imm);
    if (n < 0) {
        return -1;
    }
    if (!_PyJitOp_IsFieldOp(op->op) && _PyTraceExpand_Require(c, op->op, args, n) < 0) {
        return -1;
    }
    int guarded = try_expand_call_guard(c, op, args, n);
    if (guarded < 0) {
        return -1;
    }
    if (guarded > 0) {
        return 0;
    }
    _PyJitRef r = _PyJIT_NO_REF;
    int ruled = _PyTraceState_FrameRule(c, op, args, n, imm, &r);
    if (ruled < 0) {
        return -1;
    }
    if (ruled) {
        if (op->dst != _PyTRACE_TPL_NO_VALUE) {
            c->w.val[op->dst] = r;
        }
        return 0;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
    uint8_t rep = info->cases[0];
    if (op->op == _PyJIT_OP_own_Close) {
        return _PyTraceExpand_CloseOwner(c, args[0]);
    }
    if (op->op == _PyJIT_OP_own_Dup) {
        if (uncounted(c, args[0])) {
            r = args[0];
        }
        else {
            r = emit_node(c, _PyJitB_own_Dup(args[0]), _PyJIT_REP_WORD,
                          _PyJIT_OWN_OWNED, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
            pending_add(c, r);
        }
    }
    else {
        if (_PyJitOp_IsFieldOp(op->op)) {
            /* A field op's result has its field's rep (_PyJitIR_Emit) */
            rep = op->rep;
        }
        else if (rep == _PyJIT_REP_ANY) {
            rep = n ? c->ir->ins[args[0]].rep : _PyJIT_REP_I64;
        }
        /* The rules that read only the operands answer an impure op before
         * its preparation (a flush, a snapshot): a test its operands' facts
         * decide, the init field its allocator set */
        _PyJitIns probe = {
            .op = op->op, .rep = _PyJIT_REP_NONE, .nargs = (uint8_t)n,
            .snap = _PyJIT_NO_SNAP, .keeper = _PyJIT_NO_REF,
            .field = _PyJitOp_IsFieldOp(op->op) ? op->aux : 0, .imm = imm};
        if (_PyJit_Ops[op->op].pure && !_PyJitOp_IsFieldOp(op->op)) {
            _PyJitRef keeper;
            uint8_t own = _PyTraceExpand_OwnOf(c, op->dst, rep, &keeper);
            if (own == _PyJIT_OWN_BORROWED && n && c->ir->ins[args[0]].rep == _PyJIT_REP_PTR) {
                /* A pure row's borrowed word (val.FromObject) is the
                 * object's, which may be counted: its keeper is the pointer
                 * it views, so an own.Dup of it takes a count */
                keeper = args[0];
            }
            r = emit(c, op->op, _PyJIT_REP_NONE, own,
                     keeper, _PyJIT_NO_SNAP, 0, 0, args, n);
        }
        else if ((r = _PyTraceEmit_Try(c->em, &probe, args)) != _PyJIT_NO_REF) {
        }
        else if (failed(c)) {
            return -1;
        }
        else {
            if (_PyTraceState_BeforeCall(c, op->op, args, n) < 0) {
                return -1;
            }
            _PyJitRef keeper;
            uint8_t own = _PyTraceExpand_OwnOf(c, op->dst, rep, &keeper);
            if (own == _PyJIT_OWN_BORROWED && op->op == _PyJIT_OP_obj_LoadField &&
                rep == _PyJIT_REP_WORD) {
                keeper = n ? args[0] : _PyTraceState_RealFrame(c);
            }
            uint16_t snap = _PyJIT_NO_SNAP;
            if (info->ncases > 1 && !_PyJitOp_IsFieldOp(op->op)) {
                /* A row whose copy has cases the body does not name (a span
                 * that holds its container): the trace follows case 0, and
                 * the others exit before the word */
                if (c->w.effect) {
                    return refuse(c, "a guard after the word's effects needs an out-of-line "
                                  "path");
                }
                /* The row takes its spent operands on every case, so the
                 * exits of the others do not close them */
                _PyTraceExpand_Consume(c, op, args, n);
                snap = _PyTraceState_Snapshot(c, _PyTRACE_SNAP_BEFORE, c->w.entry->word);
                imm = 0;
            }
            r = emit(c, op->op, _PyJIT_REP_NONE, own, keeper,
                     snap, _PyJitOp_IsFieldOp(op->op) ? op->aux : 0, imm, args, n);
            if (_PyTraceExpand_Witness(c, op, r) < 0) {
                return -1;
            }
            if (own == _PyJIT_OWN_OWNED) {
                pending_add(c, r);
            }
            if (effectful(op->op)) {
                c->w.effect = 1;
            }
        }
        _PyTraceExpand_Consume(c, op, args, n);
    }
    if (info->binds_args && c->w.inlining && r != _PyJIT_NO_REF) {
        /* A direct-operand NewFrame extern (e.g. frame.PushBinary / PushGetitem /
         * PushProperty): its operands are already bound in the callee's first
         * slots, which the callee's reads load, while the caller's homes keep
         * their own counts until completion. */
        _PyTraceState_Bound(c, r);
    }
    if (op->dst != _PyTRACE_TPL_NO_VALUE) {
        c->w.val[op->dst] = r;
        /* A view of a logged operand is that operand for its facts */
        int pos = n ? _PyTraceExpand_RootOf(c, args[0]) : -1;
        if (pos >= 0 && op->op == _PyJIT_OP_val_AsObject) {
            _PyTraceExpand_AddRoot(c, r, pos);
        }
    }
    if (failed(c)) {
        return -1;
    }
    if (python_row(op->op) && !_PyJit_Ops[op->op].pure) {
        return _PyTraceExpand_AfterCall(c, op->op, _PyTRACE_CONT_AT, c->w.cur_block,
                                        c->w.cur_op + 1, -1, _PyJIT_NO_REF);
    }
    return 0;
}

int
_PyTraceExpand_View(compiler *c, const _PyTraceTplOp *op)
{
    _PyJitRef r = _PyTraceExpand_ArgRef(c, TPL_ARG(c->w.tpl, op, 0), _PyJIT_REP_WORD);
    if (r == _PyJIT_NO_REF) {
        return -1;
    }
    if (!is_vframe(r) && op->rep == _PyJIT_REP_PTR && c->ir->ins[r].rep == _PyJIT_REP_WORD) {
        /* A layout's view of an object's word is its pointer */
        int pos = _PyTraceExpand_RootOf(c, r);
        r = emit_node(c, _PyJitB_val_AsObject(r), _PyJIT_REP_NONE, 0, _PyJIT_NO_REF,
                      _PyJIT_NO_SNAP);
        if (pos >= 0) {
            _PyTraceExpand_AddRoot(c, r, pos);
        }
    }
    c->w.val[op->dst] = r;
    return failed(c) ? -1 : 0;
}

/* A guarded word that the trace reads when it compiles: a borrow, kept
 * alive while the guards the arm makes against the same feedback hold (the
 * recipe's "alive while the recipe's guards hold") */
static _PyJitRef
guarded_word(compiler *c, const char *at)
{
    int64_t w = *(const int64_t *)at;
    return emit_node(c, _PyJitB_trace_Const(w), _PyJIT_REP_WORD,
                     w == 0 ? _PyJIT_OWN_UNCOUNTED : _PyJIT_OWN_BORROWED, _PyJIT_NO_REF,
                     _PyJIT_NO_SNAP);
}

int
_PyTraceExpand_FbLoad(compiler *c, const _PyTraceTplOp *op)
{
    const _PyTraceTplArg *a = TPL_ARG(c->w.tpl, op, 0);
    int guarded = op->flags & _PyTRACE_TPL_FB_GUARDED;
    const char *base = NULL;
    if (a->kind == _PyTRACE_TPLARG_FB) {
        base = (const char *)_PyTraceExpand_FbEntry(c);
    }
    else if (a->kind == _PyTRACE_TPLARG_VALUE && is_recipe_ref(c->w.val[a->index])) {
        /* A recipe's field: the value it was made with.  A guarded field
         * holds the address of the entry's guarded word, which is read now,
         * as the feedback is */
        const tpl_recipe *rec = &c->w.recipes[c->w.val[a->index] - REF_RECIPE];
        for (int i = 0; i < rec->n; i++) {
            if (rec->field[i] != op->aux) {
                continue;
            }
            _PyJitRef r = rec->value[i];
            if (guarded) {
                if (!is_const(c, r)) {
                    return refuse(c, "a recipe's guarded %s is not feedback",
                                  _PyJit_Fields[op->aux].name);
                }
                r = guarded_word(c, (const char *)(uintptr_t)const_value(c, r));
            }
            c->w.val[op->dst] = r;
            return failed(c) ? -1 : 0;
        }
        return refuse(c, "a recipe without field %s", _PyJit_Fields[op->aux].name);
    }
    else if (a->kind == _PyTRACE_TPLARG_VALUE && is_const(c, c->w.val[a->index])) {
        base = (const char *)(uintptr_t)const_value(c, c->w.val[a->index]);
    }
    else if (a->kind == _PyTRACE_TPLARG_VALUE && c->w.val[a->index] != _PyJIT_NO_REF &&
             !is_vframe(c->w.val[a->index]) && c->w.val[a->index] < c->ir->nins &&
             c->ir->ins[c->w.val[a->index]].rep == _PyJIT_REP_PTR) {
        /* A recipe that a row wrote to a slot: its field, loaded; a guarded
         * field is the word, borrowed while the recipe's guards hold */
        _PyJitRef slot = c->w.val[a->index];
        const _PyJitFieldInfo *f = &_PyJit_Fields[op->aux];
        uint8_t rep = guarded ? _PyJIT_REP_WORD : op->rep;
        c->w.val[op->dst] = emit_node(
            c, _PyJitB_obj_LoadField(slot, _PyJIT_NO_REF, op->aux,
                                       f->shape == _PyJIT_SHAPE_SCALAR ? 0 : -1),
            rep, rep == _PyJIT_REP_WORD ? _PyJIT_OWN_BORROWED : _PyJIT_OWN_NONE,
            rep == _PyJIT_REP_WORD ? slot : _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        return failed(c) ? -1 : 0;
    }
    if (base == NULL) {
        return refuse(c, "fb.Load of an entry the trace does not know");
    }
    /* Feedback is read once, when the trace compiles: the guards the arm
     * makes against it and the ops that use it see the same values */
    const _PyJitFieldInfo *f = &_PyJit_Fields[op->aux];
    const char *p = base + f->offset;
    if (guarded) {
        c->w.val[op->dst] = guarded_word(c, p);
        return failed(c) ? -1 : 0;
    }
    if (f->shape == _PyJIT_SHAPE_INLINE) {
        /* An inline field is its address */
        c->w.val[op->dst] = konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)p);
        return failed(c) ? -1 : 0;
    }
    int64_t v;
    switch (f->size) {
        case 1: v = f->is_signed ? (int64_t)*(const int8_t *)p
                                 : (int64_t)*(const uint8_t *)p; break;
        case 2: v = f->is_signed ? (int64_t)*(const int16_t *)p
                                 : (int64_t)*(const uint16_t *)p; break;
        case 4: v = f->is_signed ? (int64_t)*(const int32_t *)p
                                 : (int64_t)*(const uint32_t *)p; break;
        case 8: v = *(const int64_t *)p; break;
        default:
            return refuse(c, "fb.Load of %s, %u bytes", f->name, f->size);
    }
    c->w.val[op->dst] = konst(c, op->rep, v);
    return failed(c) ? -1 : 0;
}

int
_PyTraceExpand_Recipe(compiler *c, const _PyTraceTplOp *op)
{
    if (c->w.nrecipes == MAX_RECIPES || op->nargs / 2 > MAX_RECIPE_FIELDS) {
        return refuse(c, "too many recipes in one word");
    }
    tpl_recipe *rec = &c->w.recipes[c->w.nrecipes];
    rec->n = 0;
    for (int i = 0; i + 1 < op->nargs; i += 2) {
        const _PyTraceTplArg *f = TPL_ARG(c->w.tpl, op, i);
        int field = (int)c->consts[f->index];
        _PyJitRef v = _PyTraceExpand_ArgRef(c, TPL_ARG(c->w.tpl, op, i + 1),
                                              _PyJit_Fields[field].rep);
        rec->field[rec->n] = (uint16_t)field;
        rec->value[rec->n++] = v;
    }
    c->w.val[op->dst] = (_PyJitRef)(REF_RECIPE + c->w.nrecipes++);
    return failed(c) ? -1 : 0;
}

#endif
